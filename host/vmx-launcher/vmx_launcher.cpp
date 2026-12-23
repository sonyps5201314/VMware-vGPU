// vmx-launcher：vmware-vmx*.exe 的映像劫持（Image File Execution Options）Debugger。
//
// Windows 启动 vmware-vmx.exe 时改为启动本程序，命令行是 `本程序 <原命令行>`。本程序以调试标志
// 建出原 vmx（带调试标志时不再走映像劫持），挂起中立即脱离调试，再恢复运行；等 vmx 退出后以它的
// 退出码退出。启动 vmx 的一方（vmware.exe、vmrun）手里的进程是本程序，所以本程序陪 vmx 活到底：
// vmx 放进一个"关闭即杀"的 Job，本程序被结束时 vmx 随之结束。
//
// 原型阶段：只转发，不注入；记录日志到本程序旁的 vmx-launcher.log。
#include <windows.h>
#include <winternl.h>

#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>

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

} // namespace

int wmain() {
	if (GetModuleFileNameW(nullptr, g_log, MAX_PATH)) {
		wchar_t *slash = wcsrchr(g_log, L'\\');
		if (slash && static_cast<size_t>(slash - g_log) + 17 < MAX_PATH) {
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
	DWORD flags = DEBUG_ONLY_THIS_PROCESS | CREATE_SUSPENDED;
	if (!CreateProcessW(app, cmd, nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si, &pi)) {
		DWORD e = GetLastError();
		Log(L"CreateProcessW 失败：%lu", e);
		return static_cast<int>(e);
	}
	DebugSetProcessKillOnExit(FALSE);
	if (!DebugActiveProcessStop(pi.dwProcessId)) {
		Log(L"DebugActiveProcessStop 失败：%lu", GetLastError());
	}
	ClearBeingDebugged(pi.hProcess);

	HANDLE job = CreateJobObjectW(nullptr, nullptr);
	if (job) {
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
		limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
		    !AssignProcessToJobObject(job, pi.hProcess)) {
			Log(L"Job 设不上：%lu（本程序被结束时 vmx 不会随之结束）", GetLastError());
		}
	}
	ResumeThread(pi.hThread);
	CloseHandle(pi.hThread);
	Log(L"vmx pid %lu 已运行", pi.dwProcessId);

	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code = 0;
	GetExitCodeProcess(pi.hProcess, &code);
	Log(L"vmx pid %lu 退出：%lu", pi.dwProcessId, code);
	CloseHandle(pi.hProcess);
	return static_cast<int>(code);
}
