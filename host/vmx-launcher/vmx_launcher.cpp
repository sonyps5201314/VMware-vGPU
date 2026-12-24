// vmx-launcher：vmware-vmx*.exe 的映像劫持（Image File Execution Options）Debugger。
//
// Windows 启动 vmware-vmx.exe 时改为启动本程序，命令行是 `本程序 <原命令行>`。本程序以调试方式建出
// 原 vmx（带调试标志创建的进程 Windows 不会再对它触发映像劫持，避免递归，不必临时删注册表），用调试
// 事件循环驱动它初始化，一旦到初始断点（加载器已把静态依赖都映射好、即将跑它们的初始化与 vmx 代码，即
// "启动成功"）就解除调试附加，让 vmx 照常运行——此后它不处于被调试态，用户之后用 VS 等附加调试它也不受影响。
// 启动 vmx 的一方（vmware.exe、vmrun）手里的进程是本程序，所以本程序陪 vmx 活到底：vmx 放进一个
// "关闭即杀"的 Job，本程序被结束时 vmx 随之结束。
//
// 两种加载方式之一（主）：本方式不污染 VMware 目录（我们的文件装在独立目录），代价是写注册表的映像劫持
// 项、且有些机器会拦截改 Debugger；兜底是 host/vmx-shim 的侧载壳。记录日志到本程序旁的 vmx-launcher.log。
//
// vmx 跑的是 macOS 客体时起 Reims 后端：
//  - 进程内（backend=inproc，默认）：用 Detours 的 DetourCreateProcessWithDllsW 建 vmx——它挂起建进程、改写
//    vmx 的导入表加进本程序旁的 vmx-loader.dll（全路径、按序号 1）再放行，于是加载器初始化 vmx 时随静态依赖
//    把它加载进来，其 DllMain 先于 vmx 入口执行；vmx-loader 再挂 vmx 的入口，在 vmx 自己的代码跑之前把 Reims
//    库加载进 vmx 进程内起服务。注入不成（Detours 会结束那个 vmx）就不注入重建一次，退回独立进程宿主。
//  - 独立进程（backend=remote）：解除调试后起一个只服务这个 vmx 的 reims-vmware-host.exe（host_spawn.h）。
// 两种都随 vmx 退出（虚拟机关机）而收尾；别的虚拟机只原样启动 vmx。
#include <windows.h>
#include <winternl.h>

#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>

#include "detours.h"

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

// 驱动被调试的 vmx（pid）完成初始化，直到它的初始断点（加载器已把静态依赖都映射好、即将跑它们的初始化与
// vmx 代码，即"启动成功"）。到了返回 true；vmx 在此之前退出返回 false。期间把 CREATE_PROCESS/LOAD_DLL 带的
// 文件句柄关掉，非断点异常原样交回 vmx；别的进程的事件（Detours 注入不成时结束掉的那个 vmx 可能留下）照常
// 放行、不算数。兜底：超过 timeout_ms 仍没到断点也返回 true。
bool WaitForStartup(DWORD pid, DWORD timeout_ms) {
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
		bool ours = ev.dwProcessId == pid;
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
				if (ours) {
					return true; // 初始断点：启动成功
				}
			} else {
				cont = DBG_EXCEPTION_NOT_HANDLED; // 其他异常交回 vmx 自己处理
			}
			break;
		case EXIT_PROCESS_DEBUG_EVENT:
			if (ours) {
				Log(L"vmx 在到初始断点前就退出了：%lu", ev.u.ExitProcess.dwExitCode);
				return false;
			}
			break;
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

	// macOS 客体才起后端。进程内（默认）要在建 vmx 时就用 Detours 注入 vmx-loader，所以先把决定下好。
	vmxhost::Config cfg;
	vmxhost::LoadConfig(self_dir, &cfg);
	wchar_t vmx[MAX_PATH] = L"";
	bool isMac = vmxhost::VmxPath(rest, vmx, MAX_PATH) && vmxhost::IsMacGuest(vmx);
	bool wantInproc = isMac && cfg.start && cfg.backend == vmxhost::Backend::InProcess;
	char loaderA[MAX_PATH * 2] = "";
	if (wantInproc) {
		wchar_t loaderW[MAX_PATH];
		vmxhost::Resolve(loaderW, MAX_PATH, self_dir, L"vmx-loader.dll");
		if (!loaderW[0] || !vmxhost::Exists(loaderW)) {
			Log(L"进程内：找不到 %s：退回独立进程宿主", loaderW);
			wantInproc = false;
		} else {
			WideCharToMultiByte(CP_ACP, 0, loaderW, -1, loaderA, sizeof loaderA, nullptr, nullptr);
		}
	}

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
	// 以调试方式创建真 vmx（避免映像劫持递归）。建好即放行——用调试事件循环驱动它初始化，到初始断点即脱离。
	// 进程内：DetourCreateProcessWithDllsW 挂起建进程、改写导入表加进 vmx-loader、再放行（调试标志原样带上）。
	bool injected = false;
	if (wantInproc) {
		LPCSTR dlls[] = {loaderA};
		if (DetourCreateProcessWithDllsW(app, cmd, nullptr, nullptr, TRUE, DEBUG_ONLY_THIS_PROCESS, nullptr, nullptr,
		                                 &si, &pi, 1, dlls, nullptr)) {
			injected = true;
			Log(L"进程内：已用 Detours 把 %hs 加进 vmx pid %lu 的导入表", loaderA, pi.dwProcessId);
		} else {
			Log(L"进程内：DetourCreateProcessWithDllsW 失败：%lu，不注入重建 vmx", GetLastError());
			wmemcpy(cmd, rest, len);
			pi = PROCESS_INFORMATION{};
		}
	}
	if (!injected &&
	    !CreateProcessW(app, cmd, nullptr, nullptr, TRUE, DEBUG_ONLY_THIS_PROCESS, nullptr, nullptr, &si, &pi)) {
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

	bool started = WaitForStartup(pi.dwProcessId, 30000);
	if (!DebugActiveProcessStop(pi.dwProcessId)) {
		Log(L"DebugActiveProcessStop 失败：%lu", GetLastError());
	}
	ClearBeingDebugged(pi.hProcess); // 核实脱离后 PEB.BeingDebugged 已清（之后 VS 等可正常附加）
	CloseHandle(pi.hThread);
	if (started) {
		Log(L"vmx pid %lu 启动成功，已解除调试附加", pi.dwProcessId);
	}

	// 后端：进程内已随 vmx-loader 注入，vmx 里自会起；否则（不是 macOS、start=0、backend=remote 或注入失败）
	// 按需起独立进程宿主。
	HANDLE host = nullptr;
	if (started) {
		if (!isMac) {
			Log(L"不是 macOS 客体（%s）：只启动 vmx", vmx[0] ? vmx : L"无 .vmx");
		} else if (!cfg.start) {
			Log(L"vmx-host.cfg 设了 start=0：不起后端");
		} else if (wantInproc && injected) {
			Log(L"进程内后端已注入 vmx pid %lu（vmx-loader），由它在 vmx 入口前起服务", pi.dwProcessId);
		} else if (!cfg.host[0] || !vmxhost::Exists(cfg.host)) {
			Log(L"起不了独立进程宿主：找不到 reims-vmware-host.exe（%s）", cfg.host);
		} else {
			if (wantInproc && !injected) {
				Log(L"进程内注入失败：退回独立进程宿主");
			}
			host = vmxhost::StartHost(cfg, pi.dwProcessId, vmx, Log);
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
