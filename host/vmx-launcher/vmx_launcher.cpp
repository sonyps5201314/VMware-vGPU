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
// macOS 客体开机时另有三件事：建 vmx 之前，VMware 没解锁（升级、重装之后）就先问用户要不要解锁（UnlockInstead）；
// 发布包更新过而这台虚拟机的引导盘还是旧包做的，就按本包重做（RefreshBootDisk，客体驱动跟上宿主）；vmx 起来之后在后台
// 检查新版本。问、解锁与检查更新都由本程序旁的 vgpu-setup.exe 做（SpawnSetup）。
#include <windows.h>
#include <winternl.h>

#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>

#include <string>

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

// 本程序旁 VERSION 的内容（发布包才有，如 v0.3.0）；构建树里没有，返回 false。
bool PackageVersion(const wchar_t *self_dir, wchar_t *out, size_t n) {
	wchar_t path[MAX_PATH];
	vmxhost::Resolve(path, MAX_PATH, self_dir, L"VERSION");
	FILE *f = nullptr;
	if (!path[0] || _wfopen_s(&f, path, L"r, ccs=UTF-8") != 0 || !f) {
		return false;
	}
	wchar_t line[64] = L"";
	const bool read = fgetws(line, _countof(line), f) != nullptr;
	fclose(f);
	wchar_t *s = line;
	vmxhost::Trim(s);
	if (!read || s[0] != L'v' || wcslen(s) >= n) {
		return false;
	}
	wcscpy_s(out, n, s);
	return true;
}

// 不带窗口地跑一个程序，等它结束（最多 timeout_ms），返回退出码；起不来返回 -1。
// 起 Windows PowerShell 5.1 用：本进程的环境去掉 PSModulePath。从 PowerShell 7 里开的虚拟机（vmrun）带着 7 的
// 模块路径，5.1 照它加载 7 的 Microsoft.PowerShell.Security 会失败；去掉后 5.1 按系统的设置自己算。
std::wstring EnvWithoutModulePath() {
	std::wstring block;
	if (const LPWCH env = GetEnvironmentStringsW()) {
		for (LPWCH p = env; *p; p += wcslen(p) + 1) {
			if (_wcsnicmp(p, L"PSModulePath=", 13) != 0) {
				block.append(p);
				block.push_back(L'\0');
			}
		}
		FreeEnvironmentStringsW(env);
	}
	block.push_back(L'\0');
	return block;
}

long RunHidden(const wchar_t *exe, wchar_t *cmd, const wchar_t *dir, DWORD timeout_ms) {
	STARTUPINFOW si{};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	std::wstring env = EnvWithoutModulePath();
	if (!CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env.data(), dir, &si,
	                    &pi)) {
		return -1;
	}
	CloseHandle(pi.hThread);
	DWORD code = static_cast<DWORD>(-1);
	if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_OBJECT_0) {
		GetExitCodeProcess(pi.hProcess, &code);
	} else {
		TerminateProcess(pi.hProcess, 1);
	}
	CloseHandle(pi.hProcess);
	return static_cast<long>(code);
}

// 客体驱动跟着发布包走：更新程序换了新包后，本项目装的虚拟机的引导盘（OpenCore.vmdk，里面是客体 kext）还是
// 旧包做的。开机前（vmx 还没起、盘没锁）看 OpenCore.stamp 记的包版本，与本包的 VERSION 不同就用
// scripts\refresh-bootdisk.ps1 按本包重做（身份取自 identity.json 不变，约 1 秒）。只管本项目装好的虚拟机：
// 目录里有 identity.json 与 OpenCore.vmdk，且安装盘（usb_xhci:1）已卸下（装机途中由安装脚本自己管引导盘）。
// 做不成照常开机（旧驱动与新后端的版本对不上时客体不用加速，不会出错）。
void RefreshBootDisk(const wchar_t *self_dir, const wchar_t *vmx) {
	wchar_t version[64];
	if (!PackageVersion(self_dir, version, _countof(version))) {
		return;
	}
	wchar_t dir[MAX_PATH];
	wcscpy_s(dir, vmx);
	wchar_t *slash = wcsrchr(dir, L'\\');
	if (!slash) {
		return;
	}
	*slash = 0;
	wchar_t identity[MAX_PATH], disk[MAX_PATH], stamp[MAX_PATH];
	vmxhost::Resolve(identity, MAX_PATH, dir, L"identity.json");
	vmxhost::Resolve(disk, MAX_PATH, dir, L"OpenCore.vmdk");
	vmxhost::Resolve(stamp, MAX_PATH, dir, L"OpenCore.stamp");
	if (!vmxhost::Exists(identity) || !vmxhost::Exists(disk)) {
		return;
	}
	// 安装盘还挂着：装机途中。
	FILE *f = nullptr;
	if (_wfopen_s(&f, vmx, L"r") == 0 && f) {
		char line[1024];
		bool installing = false;
		while (fgets(line, sizeof line, f)) {
			const char *p = line;
			while (*p == ' ' || *p == '\t') {
				++p;
			}
			if (_strnicmp(p, "usb_xhci:1.", 11) == 0) {
				installing = true;
				break;
			}
		}
		fclose(f);
		if (installing) {
			return;
		}
	}
	wchar_t built[64] = L"";
	if (_wfopen_s(&f, stamp, L"r, ccs=UTF-8") == 0 && f) {
		wchar_t line[256];
		while (fgetws(line, _countof(line), f)) {
			wchar_t *s = line;
			vmxhost::Trim(s);
			if (wcsncmp(s, L"version=", 8) == 0) {
				wcscpy_s(built, s + 8);
			}
		}
		fclose(f);
	}
	if (_wcsicmp(built, version) == 0) {
		return;
	}
	wchar_t script[MAX_PATH], shell[MAX_PATH] = L"";
	vmxhost::Resolve(script, MAX_PATH, self_dir, L"scripts\\refresh-bootdisk.ps1");
	if (!vmxhost::Exists(script)) {
		Log(L"引导盘：本包没有 %s，不重做", script);
		return;
	}
	// 系统自带的 Windows PowerShell 5.1（包里给用户的脚本都按 5.1 写，不要求装 PowerShell 7）。
	const UINT n = GetSystemDirectoryW(shell, MAX_PATH);
	if (!n || n >= MAX_PATH - 48) {
		return;
	}
	wcscat_s(shell, L"\\WindowsPowerShell\\v1.0\\powershell.exe");
	if (!vmxhost::Exists(shell)) {
		Log(L"引导盘：%s 由 %s 做、本包是 %s，但没有 %s，不重做", disk, built[0] ? built : L"更早的版本", version, shell);
		return;
	}
	wchar_t cmd[MAX_PATH * 4];
	swprintf_s(cmd, L"\"%s\" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"%s\" -VmDir \"%s\"", shell,
	           script, dir);
	const DWORD t0 = GetTickCount();
	const long code = RunHidden(shell, cmd, self_dir, 120000);
	Log(L"引导盘：%s 由 %s 做，本包是 %s：重做%s（退出码 %ld，%lu ms）", disk, built[0] ? built : L"更早的版本", version,
	    code == 0 ? L"完成" : L"失败，照常开机", code, GetTickCount() - t0);
}

// 起本程序旁的 vgpu-setup.exe，参数是 args；返回它的进程句柄与 pid，起不来返回 nullptr。
HANDLE SpawnSetup(const wchar_t *self_dir, const wchar_t *args, DWORD *pid) {
	wchar_t exe[MAX_PATH];
	vmxhost::Resolve(exe, MAX_PATH, self_dir, L"vgpu-setup.exe");
	if (!exe[0] || !vmxhost::Exists(exe)) {
		return nullptr;
	}
	wchar_t cmd[MAX_PATH * 3];
	swprintf_s(cmd, L"\"%s\" %s", exe, args);
	STARTUPINFOW si{};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	// 脱离启动方可能设的 Job：虚拟机关机、启动方退出时它可能还在忙。
	DWORD flags = CREATE_NEW_PROCESS_GROUP | CREATE_BREAKAWAY_FROM_JOB;
	BOOL ok = CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, flags, nullptr, self_dir, &si, &pi);
	if (!ok && GetLastError() == ERROR_ACCESS_DENIED) {
		flags &= ~static_cast<DWORD>(CREATE_BREAKAWAY_FROM_JOB);
		ok = CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, flags, nullptr, self_dir, &si, &pi);
	}
	if (!ok) {
		Log(L"起不来 %s：%lu", exe, GetLastError());
		return nullptr;
	}
	CloseHandle(pi.hThread);
	*pid = pi.dwProcessId;
	return pi.hProcess;
}

// macOS 虚拟机开机时在后台检查更新（发布包才真的去查），不等它。
void SpawnUpdater(const wchar_t *self_dir, const wchar_t *vmx) {
	wchar_t args[MAX_PATH + 32];
	swprintf_s(args, L"--background \"%s\"", vmx);
	DWORD pid = 0;
	if (HANDLE process = SpawnSetup(self_dir, args, &pid)) {
		Log(L"已在后台拉起更新检查（pid %lu）", pid);
		CloseHandle(process);
	}
}

// VMware 升级或重装以后 unlocker 的补丁就没了，macOS 客体启动不了。app（要启动的 vmware-vmx）没解锁时先问用户：同意解锁
// 就返回 true，这次不建 vmx——vgpu-setup 另起一个窗口关掉 VMware、解锁、再重新启动这台虚拟机；不同意、问不成就返回
// false，照常启动。虚拟机自己不用 VMware 的 SMC（smc.present = FALSE，客体里有 VirtualSMC 之类）时不需要解锁，不问。
// VMware 的窗口等 vmx 约 20 秒就报「cannot connect to the virtual machine」放弃了；那以后才回答不解锁的，也返回 true：
// 再启动的话没有人接管，那个 vmx 一直留着、占着虚拟机。vmrun（命令行里有 vmx.noUIBuildNumberCheck）会一直等。
constexpr ULONGLONG kWindowWaitMs = 18000;
bool UnlockInstead(const wchar_t *self_dir, const wchar_t *app, const wchar_t *vmx, const wchar_t *command) {
	if (vmxhost::VmxUnlocked(app) != 0) {
		return false;
	}
	char smc[8];
	if (vmxhost::VmxValue(vmx, "smc.present", smc, sizeof smc) && _stricmp(smc, "FALSE") == 0) {
		Log(L"VMware 没解锁；这台虚拟机不用 VMware 的 SMC，照常启动");
		return false;
	}
	wchar_t args[MAX_PATH + 64];
	swprintf_s(args, L"--ask-unlock \"%s\" --launcher %lu", vmx, GetCurrentProcessId());
	DWORD pid = 0;
	HANDLE process = SpawnSetup(self_dir, args, &pid);
	if (!process) {
		Log(L"VMware 没解锁，问不了用户（没有 vgpu-setup.exe）：照常启动");
		return false;
	}
	Log(L"VMware 没解锁：问用户要不要先解锁（vgpu-setup pid %lu）", pid);
	const ULONGLONG asked = GetTickCount64();
	WaitForSingleObject(process, INFINITE);
	DWORD code = static_cast<DWORD>(-1);
	GetExitCodeProcess(process, &code);
	CloseHandle(process);
	const bool late = GetTickCount64() - asked > kWindowWaitMs && !wcsstr(command, L"vmx.noUIBuildNumberCheck=TRUE");
	Log(code == 0 ? L"先解锁：这次不启动 vmx，解锁后由 vgpu-setup 重新启动这台虚拟机"
	    : late    ? L"不解锁（%lu），但 VMware 已经不等了：不启动"
	              : L"不解锁（%lu）：照常启动",
	    code);
	return code == 0 || late;
}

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
	// 装在 Program Files 时普通用户的 vmx 写不进本目录：日志改放 %TEMP%（vmx-loader、宿主的日志也是这样）。
	if (g_log[0]) {
		FILE *probe = nullptr;
		if (_wfopen_s(&probe, g_log, L"a") == 0 && probe) {
			fclose(probe);
		} else {
			wchar_t tmp[MAX_PATH];
			const DWORD n = GetTempPathW(MAX_PATH, tmp);
			if (n && n < MAX_PATH - 24) {
				swprintf_s(g_log, L"%svmx-launcher.log", tmp);
			} else {
				g_log[0] = 0;
			}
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
	if (isMac) {
		if (UnlockInstead(self_dir, app, vmx, rest)) {
			return 0;
		}
		RefreshBootDisk(self_dir, vmx);
	}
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
	if (started && isMac) {
		SpawnUpdater(self_dir, vmx);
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
