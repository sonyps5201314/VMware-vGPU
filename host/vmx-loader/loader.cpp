// vmx-loader：映像劫持启动器（host/vmx-launcher）用 Detours 的 DetourCreateProcessWithDllsW 建 vmware-vmx 时
// 注入的 DLL——Detours 在 vmx 挂起时改写它的导入表、加一项"按序号 1 从本 DLL 导入"，于是 Windows 加载器在
// vmx 初始化时随静态依赖把本 DLL 加载进 vmx，DllMain 先于 vmx 入口执行。本 DLL 是 Reims 进程内后端的加载点。
//
// 为什么要单独一个加载器 DLL：进程内后端是 reims_vmx.dll（Rust cdylib），它又依赖 reims_vgpu_c.dll，
// 两者都在构建树里、不在 vmx 的搜索路径上，不能直接作为 vmx 的导入项交给加载器按基名找。于是注入这个
// 只依赖 kernel32 与 CRT 的小 DLL：DllMain 里先 DetourRestoreAfterWith 还原 Detours 改过的 vmx PE 头，再挂
// vmx 的入口点（../vmx-common/entry_hook.h）；入口被调时（主线程上、加载器锁已放开、vmx 自己的代码还一行
// 没跑）用全路径把那两个 DLL 加载进来、调 reims_vmx_start（host/vmx-common/host_spawn.h 的 StartBackend）。
// 补丁打完、服务线程起好才进 vmx 原入口，不与 vmx 主线程赛跑。
//
// 序号 1 导出 Detours 的 DetourFinishHelperProcess（见 vmx-loader.def）：Detours 写进导入表的就是"按序号 1
// 导入"，须有此序号可绑；跨位数注入时 Detours 还会经 rundll32 调它（同为 x64 时用不到）。
//
// 按虚拟机过滤：只在 vmware-vmx*.exe 里、且命令行的 .vmx 是 macOS 客体（guestOS 以 darwin 开头）时动作。
// backend=remote 时退回起独立进程宿主（同启动器旧行为）。日志到本 DLL 旁的 vmx-loader.log，写不进放 %TEMP%。
#include <windows.h>

#include <stdio.h>
#include <wchar.h>

#include "../vmx-common/entry_hook.h"
#include "../vmx-common/host_spawn.h"

namespace {

wchar_t g_dir[MAX_PATH]; // 本 DLL 所在目录（构建树 target\vmx-launcher\ 或安装目录），cfg 放这里
wchar_t g_log[MAX_PATH]; // 本 DLL 的日志
wchar_t g_vmx[MAX_PATH]; // 本 vmx 跑的 .vmx

void Log(const wchar_t *fmt, ...) {
	if (!g_log[0]) {
		return;
	}
	FILE *f = nullptr;
	if (_wfopen_s(&f, g_log, L"a, ccs=UTF-8") != 0 || !f) {
		return;
	}
	SYSTEMTIME t;
	GetLocalTime(&t);
	fwprintf(f, L"%02u:%02u:%02u.%03u [%lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId());
	va_list ap;
	va_start(ap, fmt);
	vfwprintf(f, fmt, ap);
	va_end(ap);
	fputwc(L'\n', f);
	fclose(f);
}

// 起服务本 vmx 的后端。正常在 vmx 入口钩子里跑（主线程、加载器锁已放开、vmx 代码未跑）；挂不上入口时
// 退而在线程里跑。
void StartNow() {
	DWORD t0 = GetTickCount();
	vmxhost::Config cfg;
	vmxhost::LoadConfig(g_dir, &cfg);
	if (!cfg.start) {
		Log(L"vmx-host.cfg 设了 start=0：不起后端");
		return;
	}
	if (cfg.backend == vmxhost::Backend::Remote) {
		if (!cfg.host[0] || !vmxhost::Exists(cfg.host)) {
			Log(L"backend=remote 但找不到 reims-vmware-host.exe（%s）：不起后端", cfg.host);
		} else if (HANDLE host = vmxhost::StartHost(cfg, GetCurrentProcessId(), g_vmx, Log)) {
			CloseHandle(host); // 宿主跟着本 vmx 的进程号，自己随它退出
		}
	} else {
		vmxhost::StartBackend(cfg, g_vmx, Log);
	}
	Log(L"起后端用时 %lu ms", GetTickCount() - t0);
}

// vmx 入口钩子：先起后端，再进 vmx 原入口（entry_hook.h 负责后者）。
void BeforeVmxEntry() {
	Log(L"vmx 入口钩子：在 vmx 代码跑之前起后端");
	StartNow();
}

DWORD WINAPI StartThread(void *) {
	StartNow();
	return 0;
}

// 日志放本 DLL 旁；那里写不进就放 %TEMP%。
void PickLog() {
	if (g_dir[0]) {
		swprintf_s(g_log, L"%s\\vmx-loader.log", g_dir);
		FILE *f = nullptr;
		if (_wfopen_s(&f, g_log, L"a") == 0 && f) {
			fclose(f);
			return;
		}
	}
	wchar_t tmp[MAX_PATH];
	DWORD n = GetTempPathW(MAX_PATH, tmp);
	if (n && n < MAX_PATH - 16) {
		swprintf_s(g_log, L"%svmx-loader.log", tmp);
	} else {
		g_log[0] = 0;
	}
}

// at_init：本 DLL 是随进程初始化静态加载的（DllMain 的 lpReserved 非空），vmx 入口还没跑、可挂。
void OnAttach(HMODULE self, bool at_init) {
	if (GetModuleFileNameW(self, g_dir, MAX_PATH)) {
		wchar_t *slash = wcsrchr(g_dir, L'\\');
		if (slash) {
			*slash = 0;
		} else {
			g_dir[0] = 0;
		}
	}
	PickLog();
	// 还原 Detours 为注入改过的主映像 PE 头（导入目录等，原样存在它写进本进程的载荷里），之后 vmx 与我们
	// 自己（reims_vmx.dll 的映像核对、导入表遍历）看到的都是原样。不是经 Detours 注入的则没有载荷、不动。
	BOOL restored = DetourRestoreAfterWith();
	wchar_t exe[MAX_PATH] = L"";
	GetModuleFileNameW(nullptr, exe, MAX_PATH);
	const wchar_t *base = wcsrchr(exe, L'\\');
	base = base ? base + 1 : exe;
	if (_wcsnicmp(base, L"vmware-vmx", 10) != 0) {
		Log(L"不在 vmware-vmx 里（%s）：不动作", base);
	} else if (!vmxhost::VmxPath(GetCommandLineW(), g_vmx, MAX_PATH)) {
		Log(L"命令行里没有 .vmx：不动作");
	} else if (!vmxhost::IsMacGuest(g_vmx)) {
		Log(L"不是 macOS 客体（%s）：不动作", g_vmx);
	} else {
		Log(L"macOS 客体（%s）：起进程内后端（PE 头%s）", g_vmx, restored ? L"已还原" : L"无须还原");
		LONG e = at_init ? vmxhost::HookExeEntry(BeforeVmxEntry) : ERROR_INVALID_FUNCTION;
		if (e == NO_ERROR) {
			Log(L"已挂 vmx 入口：进 vmx 代码之前先在主线程上起后端");
		} else {
			if (at_init) {
				Log(L"挂 vmx 入口失败：%ld，退而交给线程（与 vmx 主线程并行）", e);
			} else {
				Log(L"本 DLL 不是随 vmx 初始化加载的（入口早已跑过）：交给线程");
			}
			if (HANDLE t = CreateThread(nullptr, 0, StartThread, nullptr, 0, nullptr)) {
				CloseHandle(t);
			} else {
				Log(L"建线程失败：%lu", GetLastError());
			}
		}
	}
}

} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
	// Detours 跨位数注入时会让 rundll32 加载本 DLL 来跑 DetourFinishHelperProcess：那时什么都不做。
	if (reason == DLL_PROCESS_ATTACH && !DetourIsHelperProcess()) {
		DisableThreadLibraryCalls(module);
		OnAttach(module, reserved != nullptr);
	}
	return TRUE;
}
