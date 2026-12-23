// vmx-launcher：vmware-vmx*.exe 的映像劫持（Image File Execution Options）Debugger。
//
// Windows 启动 vmware-vmx.exe 时改为启动本程序，命令行是 `本程序 <原命令行>`。本程序以调试方式建出
// 原 vmx（带调试标志创建的进程 Windows 不会再对它触发映像劫持，避免递归，不必临时删注册表），用调试
// 事件循环驱动它初始化，一旦到初始断点（加载器已把静态依赖都加载完、即将进入 vmx 代码，即“启动成功”）
// 就解除调试附加，让 vmx 照常运行——此后它不处于被调试态，用户之后用 VS 等附加调试它也不受影响。
// 启动 vmx 的一方（vmware.exe、vmrun）手里的进程是本程序，所以本程序陪 vmx 活到底：vmx 放进一个
// “关闭即杀”的 Job，本程序被结束时 vmx 随之结束。
//
// 两种加载方式之一（主）：本方式不污染 VMware 目录（我们的文件装在独立目录），代价是写注册表的映像劫持
// 项、且有些机器会拦截改 Debugger；兜底是 host/vmx-shim 的侧载壳。记录日志到本程序旁的 vmx-launcher.log。
//
// 过渡期（进程内后端做好前）：vmx 跑的是 macOS 客体时，起一个只服务这个 vmx 的 Reims 宿主（host_spawn.h）。
// 宿主跟着 vmx 的进程号，vmx 退出（虚拟机关机，或本程序被结束、Job 带走 vmx）后自己把库静默完再退——随虚拟
// 机自动起停、不常驻；本程序在 vmx 退出时立即返回，不让 vmware.exe 等宿主。别的虚拟机只原样启动 vmx。
#include <windows.h>
#include <winternl.h>

#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>

#include "../vmx-common/host_spawn.h"

namespace {

wchar_t g_log[MAX_PATH];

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

// 命令行里第一段（可带引号）之后的部分，前导空白去掉。
const wchar_t *SkipFirstArg(const wchar_t *p) {
	if (*p == L'"') {
		for (++p; *p && *p != L'"'; ++p) {
		}
		if (*p == L'"') {
			++p;
		}
	} else {
		while (*p && *p != L' ' && *p != L'\t') {
			++p;
		}
	}
	while (*p == L' ' || *p == L'\t') {
		++p;
	}
	return p;
}

// 命令行第一段（去掉引号）。
bool FirstArg(const wchar_t *p, wchar_t *out, size_t n) {
	const wchar_t *end;
	if (*p == L'"') {
		++p;
		end = wcschr(p, L'"');
		if (!end) {
			return false;
		}
	} else {
		end = p;
		while (*end && *end != L' ' && *end != L'\t') {
			++end;
		}
	}
	size_t len = static_cast<size_t>(end - p);
	if (len == 0 || len >= n) {
		return false;
	}
	wmemcpy(out, p, len);
	out[len] = 0;
	return true;
}

using NtQueryInformationProcessFn = NTSTATUS(NTAPI *)(HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);

// 脱离调试后 PEB.BeingDebugged 应已清零；还在就清掉，免得 ntdll 初始化时按被调试给它开调试堆。
void ClearBeingDebugged(HANDLE process) {
	auto query = reinterpret_cast<NtQueryInformationProcessFn>(
	    GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
	PROCESS_BASIC_INFORMATION pbi{};
	if (!query || query(process, ProcessBasicInformation, &pbi, sizeof(pbi), nullptr) < 0) {
		Log(L"查不到 PEB");
		return;
	}
	auto at = reinterpret_cast<BYTE *>(pbi.PebBaseAddress) + offsetof(PEB, BeingDebugged);
	BYTE flag = 0;
	SIZE_T got = 0;
	if (!ReadProcessMemory(process, at, &flag, 1, &got)) {
		Log(L"读 PEB.BeingDebugged 失败：%lu", GetLastError());
		return;
	}
	if (flag) {
		BYTE zero = 0;
		BOOL ok = WriteProcessMemory(process, at, &zero, 1, &got);
		Log(L"PEB.BeingDebugged 仍为 %u，已清零：%d", flag, ok);
	} else {
		Log(L"PEB.BeingDebugged 已为 0");
	}
}

// 驱动被调试的 vmx 完成初始化，直到它的初始断点（加载器已把静态依赖都加载完、即将进入 vmx 代码，即
// “启动成功”）。到了返回 true；vmx 在此之前退出返回 false。期间把 CREATE_PROCESS/LOAD_DLL 带的文件
// 句柄关掉，非断点异常原样交回 vmx 处理。兜底：超过 timeout_ms 仍没到断点也返回 true（解除调试让它自
// 行启动，避免卡住 vmx）。
bool WaitForStartup(DWORD timeout_ms) {
	DWORD start = GetTickCount();
	DEBUG_EVENT ev;
	for (;;) {
		if (!WaitForDebugEvent(&ev, 200)) {
			if (GetTickCount() - start > timeout_ms) {
				Log(L"等 vmx 初始断点超时，仍解除调试让它自行启动");
				return true;
			}
			continue;
		}
		DWORD cont = DBG_CONTINUE;
		switch (ev.dwDebugEventCode) {
		case CREATE_PROCESS_DEBUG_EVENT:
			if (ev.u.CreateProcessInfo.hFile) {
				CloseHandle(ev.u.CreateProcessInfo.hFile);
			}
			break;
		case LOAD_DLL_DEBUG_EVENT:
			if (ev.u.LoadDll.hFile) {
				CloseHandle(ev.u.LoadDll.hFile);
			}
			break;
		case EXCEPTION_DEBUG_EVENT:
			if (ev.u.Exception.ExceptionRecord.ExceptionCode == EXCEPTION_BREAKPOINT) {
				return true; // 初始断点：启动成功
			}
			cont = DBG_EXCEPTION_NOT_HANDLED; // 其他异常交回 vmx 自己处理
			break;
		case EXIT_PROCESS_DEBUG_EVENT:
			Log(L"vmx 在到初始断点前就退出了：%lu", ev.u.ExitProcess.dwExitCode);
			return false;
		default:
			break;
		}
		ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, cont);
		if (GetTickCount() - start > timeout_ms) {
			Log(L"等 vmx 初始断点超时，仍解除调试让它自行启动");
			return true;
		}
	}
}

} // namespace

int wmain() {
	wchar_t self_dir[MAX_PATH] = L"";
	if (GetModuleFileNameW(nullptr, g_log, MAX_PATH)) {
		wchar_t *slash = wcsrchr(g_log, L'\\');
		if (slash && static_cast<size_t>(slash - g_log) + 17 < MAX_PATH) {
			wcsncpy_s(self_dir, g_log, static_cast<size_t>(slash - g_log));
			wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - g_log), L"vmx-launcher.log");
		} else {
			g_log[0] = 0;
		}
	}
	const wchar_t *rest = SkipFirstArg(GetCommandLineW());
	wchar_t app[MAX_PATH];
	if (!*rest || !FirstArg(rest, app, MAX_PATH)) {
		Log(L"命令行里没有要启动的程序：%s", GetCommandLineW());
		return 87; // ERROR_INVALID_PARAMETER
	}
	Log(L"启动：%s", rest);

	size_t len = wcslen(rest) + 1;
	auto *cmd = static_cast<wchar_t *>(HeapAlloc(GetProcessHeap(), 0, len * sizeof(wchar_t)));
	if (!cmd) {
		return 8; // ERROR_NOT_ENOUGH_MEMORY
	}
	wmemcpy(cmd, rest, len);

	// 启动方给本程序的启动信息（标准句柄、窗口显示方式）原样给 vmx；句柄照样继承。
	STARTUPINFOW si;
	GetStartupInfoW(&si);
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	// 以调试方式创建真 vmx（避免映像劫持递归）。不挂起——用调试事件循环驱动它初始化，到初始断点即脱离。
	if (!CreateProcessW(app, cmd, nullptr, nullptr, TRUE, DEBUG_ONLY_THIS_PROCESS, nullptr, nullptr, &si, &pi)) {
		DWORD e = GetLastError();
		Log(L"CreateProcessW 失败：%lu", e);
		return static_cast<int>(e);
	}
	DebugSetProcessKillOnExit(FALSE); // 本程序脱离或退出都不杀 vmx；生命周期交给下面的 Job

	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	if (job) {
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
		limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
		    !AssignProcessToJobObject(job, pi.hProcess)) {
			Log(L"Job 设不上：%lu（本程序被结束时 vmx 不会随之结束）", GetLastError());
		}
	}

	bool started = WaitForStartup(30000);
	if (!DebugActiveProcessStop(pi.dwProcessId)) {
		Log(L"DebugActiveProcessStop 失败：%lu", GetLastError());
	}
	ClearBeingDebugged(pi.hProcess); // 核实脱离后 PEB.BeingDebugged 已清（之后 VS 等可正常附加）
	CloseHandle(pi.hThread);
	if (started) {
		Log(L"vmx pid %lu 启动成功，已解除调试附加", pi.dwProcessId);
	}

	// macOS 客体才起宿主；它跟着 vmx 的进程号自己退出。
	HANDLE host = nullptr;
	wchar_t vmx[MAX_PATH];
	if (started) {
		if (!vmxhost::VmxPath(rest, vmx, MAX_PATH)) {
			Log(L"命令行里没有 .vmx：只启动 vmx");
		} else if (!vmxhost::IsMacGuest(vmx)) {
			Log(L"不是 macOS 客体（%s）：只启动 vmx", vmx);
		} else {
			vmxhost::Config cfg;
			vmxhost::LoadConfig(self_dir, &cfg);
			if (!cfg.start) {
				Log(L"vmx-host.cfg 设了 start=0：不起宿主");
			} else if (!cfg.host[0] || !vmxhost::Exists(cfg.host)) {
				Log(L"找不到 reims-vmware-host.exe（%s；见 vmx-host.cfg）：不起宿主", cfg.host);
			} else {
				host = vmxhost::StartHost(cfg, pi.dwProcessId, vmx, Log);
			}
		}
	}

	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code = 0;
	GetExitCodeProcess(pi.hProcess, &code);
	Log(L"vmx pid %lu 退出：%lu", pi.dwProcessId, code);
	CloseHandle(pi.hProcess);
	if (host) {
		Log(WaitForSingleObject(host, 0) == WAIT_OBJECT_0 ? L"宿主已退出"
		                                                  : L"宿主随后自己退出（库静默最多 10 s）");
		CloseHandle(host);
	}
	return static_cast<int>(code);
}
