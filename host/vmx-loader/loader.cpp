// vmx-loader：被映像劫持启动器（host/vmx-launcher）改写 vmware-vmx 的导入表、按序号 1 引用后，由
// Windows 加载器在 vmx 初始化时随之加载进 vmx 进程，充当 Reims 进程内后端的加载点。
//
// 为什么要单独一个加载器 DLL：进程内后端是 reims_vmx.dll（Rust cdylib），它又依赖 reims_vgpu_c.dll，
// 两者都在构建树里、不在 vmx 的搜索路径上，不能直接作为 vmx 的导入项交给加载器按基名找。于是注入这个
// 只依赖 kernel32 的小 DLL：它在自己的 DllMain 起一条线程，用全路径把那两个 DLL 加载进来、调
// reims_vmx_start（host/vmx-common/host_spawn.h 的 StartBackend）。DllMain 里不能加载别的 DLL，所以
// 交给线程——它要等加载器锁放开（vmx 初始化完）才真正跑起来。
//
// 导出序号 1 的空函数 ReimsLoaderMark：启动器把"按序号 1 从本 DLL 导入"写进 vmx 的导入表，须有此序号
// 可绑；vmx 从不调它。
//
// 按虚拟机过滤：只在 vmware-vmx*.exe 里、且命令行的 .vmx 是 macOS 客体（guestOS 以 darwin 开头）时动作。
// backend=remote 时退回起独立进程宿主（同启动器旧行为）。日志到本 DLL 旁的 vmx-loader.log，写不进放 %TEMP%。
#include <windows.h>

#include <stdio.h>
#include <wchar.h>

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

// 加载器锁放开后才跑到这里：此时可安全加载 DLL、建设备。
DWORD WINAPI StartThread(void *) {
	vmxhost::Config cfg;
	vmxhost::LoadConfig(g_dir, &cfg);
	if (!cfg.start) {
		Log(L"vmx-host.cfg 设了 start=0：不起后端");
		return 0;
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

void OnAttach(HMODULE self) {
	if (GetModuleFileNameW(self, g_dir, MAX_PATH)) {
		wchar_t *slash = wcsrchr(g_dir, L'\\');
		if (slash) {
			*slash = 0;
		} else {
			g_dir[0] = 0;
		}
	}
	PickLog();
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
		Log(L"macOS 客体（%s）：起进程内后端", g_vmx);
		if (HANDLE t = CreateThread(nullptr, 0, StartThread, nullptr, 0, nullptr)) {
			CloseHandle(t);
		} else {
			Log(L"建线程失败：%lu", GetLastError());
		}
	}
}

} // namespace

// 启动器写进 vmx 导入表的"按序号 1 导入"的目标；从不被调用。
extern "C" __declspec(dllexport) void ReimsLoaderMark(void) {}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
	if (reason == DLL_PROCESS_ATTACH) {
		DisableThreadLibraryCalls(module);
		OnAttach(module);
	}
	return TRUE;
}
