// vmx-shim：放进 VMware 的 vmx 目录、冒用 wtsapi32.dll 这个名字，让 vmware-vmx.exe 启动时
// 顺带把我们的 GPU 后端加载进它自己的进程（进程内后端的加载点）。
//
// 为什么这样做：vmware-vmx.exe 静态依赖 wtsapi32.dll，而 wtsapi32 不在 KnownDLLs 里，所以放在 vmx
// 目录的同名 DLL 会被按搜索顺序优先加载。本 DLL 的 65 个 wtsapi32 导出是 stubs.asm 里的裸 jmp 跳板，
// 加载时从 System32 的真 wtsapi32 取到各函数真地址填进 g_real，跳板跳向它们，对 vmx 完全透明；本文件
// 只决定要不要为这个 vmx 初始化后端。不改注册表、不需要运行时管理员权限（安装时往 vmx 目录放文件要一次
// 管理员）。取真身不拷文件：用全路径 LoadLibraryExW 加载 System32\wtsapi32.dll（Win10+ 加载器按全路径
// 给出独立模块、不会和本模块的基名撞、DllMain 里也不死锁）；注意不能用基名 L"wtsapi32.dll" 加载——那会
// 按基名命中已加载的本模块自身、跳板跳回自己无限自旋。
//
// 按虚拟机过滤：vmx 目录是所有虚拟机共用的，本 DLL 会被每个 vmware-vmx 进程加载。只有命令行里的 .vmx
// 是 macOS 客体（guestOS 以 darwin 开头）时才动作；其余 vmx 进程里本 DLL 只透明转发、零副作用。
//
// 起后端（../vmx-common/host_spawn.h）：进程内（默认）在本进程里加载 Reims 库建设备；backend=remote 时起一个
// 只服务本 vmx 的 Reims 宿主（位置由本 DLL 旁的 vmx-host.cfg 给），它随本 vmx 退出而结束。DllMain 里不能
// 加载别的 DLL、建进程，所以挂 vmx 的入口点（../vmx-common/entry_hook.h）：入口被调时（主线程上、加载器锁
// 已放开、vmx 自己的代码还一行没跑）同步起好后端再进原入口，不与 vmx 主线程赛跑。
#include <windows.h>

#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "../vmx-common/entry_hook.h"
#include "../vmx-common/host_spawn.h"
#include "exports.gen.h"

// stubs.asm 的 65 个跳板各 jmp qword ptr [g_real + 8*i]；OnAttach 里按 kExportNames 的同序填好真地址。
extern "C" void *g_real[VMX_SHIM_EXPORT_COUNT];
void *g_real[VMX_SHIM_EXPORT_COUNT];

namespace {

wchar_t g_dir[MAX_PATH];   // 本 DLL 所在目录（vmx 目录），cfg 放这里
wchar_t g_log[MAX_PATH];   // 本 DLL 的日志：vmx 目录写不进（Program Files）就放 %TEMP%
wchar_t g_vmx[MAX_PATH];   // 本 vmx 跑的 .vmx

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
	fwprintf(f, L"%02u:%02u:%02u.%03u [%lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
	         GetCurrentProcessId());
	va_list ap;
	va_start(ap, fmt);
	vfwprintf(f, fmt, ap);
	va_end(ap);
	fputwc(L'\n', f);
	fclose(f);
}

// 加载 System32 里真正的 wtsapi32（用全路径，不走基名搜索），把 65 个真地址填进 g_real。
// 基名冲突检测：若加载器因已有同基名模块（我们自己）而把自身句柄返回，判出并记录。
bool ResolveReal(HMODULE self) {
	wchar_t sys[MAX_PATH];
	UINT n = GetSystemDirectoryW(sys, MAX_PATH);
	if (n == 0 || n >= MAX_PATH) {
		Log(L"取 System32 目录失败：%lu", GetLastError());
		return false;
	}
	wchar_t path[MAX_PATH];
	if (swprintf_s(path, L"%s\\wtsapi32.dll", sys) < 0) {
		return false;
	}
	HMODULE real = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!real) {
		Log(L"加载 %s 失败：%lu", path, GetLastError());
		return false;
	}
	wchar_t got[MAX_PATH] = L"";
	GetModuleFileNameW(real, got, MAX_PATH);
	if (real == self) {
		Log(L"基名冲突：LoadLibraryExW 返回了本模块自身（%s），真 wtsapi32 没加载到", got);
		return false;
	}
	Log(L"真 wtsapi32 = %s（句柄 %p，自己 %p）", got, (void *)real, (void *)self);
	int missing = 0;
	for (int i = 0; i < VMX_SHIM_EXPORT_COUNT; ++i) {
		g_real[i] = reinterpret_cast<void *>(GetProcAddress(real, kExportNames[i]));
		if (!g_real[i]) {
			++missing;
		}
	}
	if (missing) {
		Log(L"wtsapi32 有 %d 个导出没解析到", missing);
		return false;
	}
	return true;
}

// 起服务本 vmx 的后端。正常在 vmx 入口钩子里跑（主线程、加载器锁已放开、vmx 代码未跑）；挂不上入口时
// 退而在线程里跑。进程内（默认）直接在本进程里加载库建设备；backend=remote 时退回起独立进程宿主。
void StartBackendNow() {
	DWORD t0 = GetTickCount();
	vmxhost::Config cfg;
	vmxhost::LoadConfig(g_dir, &cfg);
	if (!cfg.start) {
		Log(L"vmx-host.cfg 设了 start=0：不起后端");
	} else if (cfg.backend == vmxhost::Backend::Remote) {
		if (!cfg.host[0] || !vmxhost::Exists(cfg.host)) {
			Log(L"backend=remote 但找不到 reims-vmware-host.exe（%s；见 %s\\vmx-host.cfg）：不起后端", cfg.host, g_dir);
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
	StartBackendNow();
}

DWORD WINAPI StartBackendThread(void *) {
	StartBackendNow();
	return 0;
}

// 日志放本 DLL 旁；那里写不进（装在 Program Files 时）就放 %TEMP%。
void PickLog() {
	if (g_dir[0]) {
		swprintf_s(g_log, L"%s\\vmx-shim.log", g_dir);
		FILE *f = nullptr;
		if (_wfopen_s(&f, g_log, L"a") == 0 && f) {
			fclose(f);
			return;
		}
	}
	wchar_t tmp[MAX_PATH];
	DWORD n = GetTempPathW(MAX_PATH, tmp);
	if (n && n < MAX_PATH - 16) {
		swprintf_s(g_log, L"%svmx-shim.log", tmp);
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
	// 先把转发接通（否则本 vmx 一调 wtsapi32 就跳空）。
	if (!ResolveReal(self)) {
		return;
	}
	// vmx 目录里别的程序也可能加载本 DLL：只在 vmware-vmx*.exe 里动作。
	wchar_t exe[MAX_PATH] = L"";
	GetModuleFileNameW(nullptr, exe, MAX_PATH);
	const wchar_t *base = wcsrchr(exe, L'\\');
	base = base ? base + 1 : exe;
	if (_wcsnicmp(base, L"vmware-vmx", 10) != 0) {
		Log(L"不在 vmware-vmx 里（%s）：只透明转发 wtsapi32", base);
	} else if (!vmxhost::VmxPath(GetCommandLineW(), g_vmx, MAX_PATH)) {
		Log(L"命令行里没有 .vmx：只透明转发 wtsapi32");
	} else if (!vmxhost::IsMacGuest(g_vmx)) {
		Log(L"不是 macOS 客体（%s）：只透明转发 wtsapi32", g_vmx);
	} else {
		Log(L"macOS 客体（%s）：起服务它的后端", g_vmx);
		LONG e = at_init ? vmxhost::HookExeEntry(BeforeVmxEntry) : ERROR_INVALID_FUNCTION;
		if (e == NO_ERROR) {
			Log(L"已挂 vmx 入口：进 vmx 代码之前先在主线程上起后端");
		} else {
			if (at_init) {
				Log(L"挂 vmx 入口失败：%ld，退而交给线程（与 vmx 主线程并行）", e);
			} else {
				Log(L"本 DLL 不是随 vmx 初始化加载的（入口早已跑过）：交给线程");
			}
			if (HANDLE t = CreateThread(nullptr, 0, StartBackendThread, nullptr, 0, nullptr)) {
				CloseHandle(t);
			} else {
				Log(L"建线程失败：%lu", GetLastError());
			}
		}
	}
}

} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
	if (reason == DLL_PROCESS_ATTACH) {
		DisableThreadLibraryCalls(module);
		OnAttach(module, reserved != nullptr);
	}
	return TRUE;
}
