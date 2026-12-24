// host_spawn.h：vmx-launcher（映像劫持，主）/ vmx-loader（它注入 vmx 的 DLL）与 vmx-shim（侧载，兜底）共用的
// 后端自动启停。
//
// 判断一个 vmware-vmx 跑的是不是 macOS 客体（命令行最后的 .vmx 里 guestOS 以 darwin 开头），是就起 Reims
// 后端，随虚拟机自动起停、不常驻：
//  - 进程内（默认）：vmx-loader 或壳在 vmx 入口之前、于 vmx 进程里加载 reims_vmx.dll 起服务（[`StartBackend`]）。
//  - 独立进程：起宿主 `reims-vmware-host --stay --vmx-pid <pid> --vmx "<.vmx>" <args>`（[`StartHost`]）：它只跟
//    这一个 vmx，客体重启照常服务，vmx 退出（虚拟机关机）即结束。
//
// 宿主在哪由 vmx-host.cfg 给（放在启动器或壳旁边；UTF-8，每行 键=值，# 起注释；相对路径相对 cfg 所在目录）：
//   host=  reims-vmware-host.exe
//   path=  放进宿主 PATH 最前的目录（reims_vgpu_c.dll 所在）
//   dir=   宿主的工作目录（它的 artifacts\ 停止文件、spin 文件相对它）
//   log=   宿主输出追加写入的文件（写不进时改写 %TEMP%\reims-vmware-host.log）
//   args=  追加给宿主的参数，缺省 --headless
//   env=   NAME=VALUE，宿主环境里没有才补；可多行，给了就替换缺省的 REIMS_VGPU_LOG=warn
//   start= 0 即不起宿主
//   backend= inproc（默认，reims_vmx.dll 进本进程/注入 vmx）或 remote（独立进程 reims-vmware-host.exe）
// 没有 cfg 或没给 host= 时按位置推：旁边有 reims-vmware-host.exe（装在一个独立目录）就全在本目录；本程序在
// 构建树的 <根>\target\vmx-launcher\ 里就取 <根>\target\vmware-host\release 的宿主、<根>\target\reims\release
// 的 DLL，工作目录 <根>，日志 <根>\artifacts\vmware-host-auto.log。
#pragma once

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

namespace vmxhost {

using LogFn = void (*)(const wchar_t *fmt, ...);

constexpr int kMaxEnv = 8;

// 后端落法：InProcess（进程内，reims_vmx.dll 注入 vmx，默认）或 Remote（独立进程 reims-vmware-host.exe）。
enum class Backend { InProcess, Remote };

struct Config {
	wchar_t host[MAX_PATH];
	wchar_t path[MAX_PATH];
	wchar_t dir[MAX_PATH];
	wchar_t log[MAX_PATH];
	wchar_t args[1024];
	wchar_t env[kMaxEnv][256];
	int envs;
	bool start;
	Backend backend;
};

// 命令行里最后一个以 .vmx 结尾的参数（去掉引号）：vmware-vmx 的命令行以它收尾。
inline bool VmxPath(const wchar_t *cmd, wchar_t *out, size_t n) {
	bool found = false;
	const wchar_t *p = cmd;
	while (*p) {
		while (*p == L' ' || *p == L'\t') {
			++p;
		}
		if (!*p) {
			break;
		}
		wchar_t tok[1024];
		size_t len = 0;
		bool quoted = false;
		for (; *p && (quoted || (*p != L' ' && *p != L'\t')); ++p) {
			if (*p == L'"') {
				quoted = !quoted;
				continue;
			}
			if (len + 1 < _countof(tok)) {
				tok[len++] = *p;
			}
		}
		tok[len] = 0;
		if (len > 4 && len < n && _wcsicmp(tok + len - 4, L".vmx") == 0) {
			wcscpy_s(out, n, tok);
			found = true;
		}
	}
	return found;
}

// .vmx 里 guestOS 的值以 darwin 开头（VMware 给 macOS 客体的写法，如 darwin24-64）。读不出当不是。
inline bool IsMacGuest(const wchar_t *vmx) {
	HANDLE f = CreateFileW(vmx, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
	                       OPEN_EXISTING, 0, nullptr);
	if (f == INVALID_HANDLE_VALUE) {
		return false;
	}
	static char buf[256 * 1024];
	DWORD got = 0;
	BOOL ok = ReadFile(f, buf, sizeof(buf) - 1, &got, nullptr);
	CloseHandle(f);
	if (!ok) {
		return false;
	}
	buf[got] = 0;
	for (char *line = buf; line && *line;) {
		char *next = strchr(line, '\n');
		if (next) {
			*next++ = 0;
		}
		while (*line == ' ' || *line == '\t') {
			++line;
		}
		if (_strnicmp(line, "guestOS", 7) == 0) {
			char *v = line + 7;
			while (*v == ' ' || *v == '\t') {
				++v;
			}
			if (*v == '=') { // 不是 guestOS.detailed.data 之类
				++v;
				while (*v == ' ' || *v == '\t' || *v == '"') {
					++v;
				}
				return _strnicmp(v, "darwin", 6) == 0;
			}
		}
		line = next;
	}
	return false;
}

inline bool Exists(const wchar_t *p) {
	return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

// base\rel 规整成全路径；rel 已是绝对路径（盘符或 \\ 开头）就只规整它。
inline void Resolve(wchar_t *out, size_t n, const wchar_t *base, const wchar_t *rel) {
	wchar_t tmp[MAX_PATH * 2];
	bool absolute = (rel[0] && rel[1] == L':') || (rel[0] == L'\\' && rel[1] == L'\\');
	if (absolute) {
		wcscpy_s(tmp, rel);
	} else {
		swprintf_s(tmp, L"%s\\%s", base, rel);
	}
	DWORD len = GetFullPathNameW(tmp, static_cast<DWORD>(n), out, nullptr);
	if (len == 0 || len >= n) {
		out[0] = 0;
	}
}

inline void Trim(wchar_t *&s) {
	while (*s == L' ' || *s == L'\t' || *s == 0xFEFF) {
		++s;
	}
	size_t len = wcslen(s);
	while (len && (s[len - 1] == L'\r' || s[len - 1] == L'\n' || s[len - 1] == L' ' || s[len - 1] == L'\t')) {
		s[--len] = 0;
	}
}

// self_dir（启动器或壳所在目录）旁的 vmx-host.cfg，以及按位置推的缺省（见文件头）。
inline void LoadConfig(const wchar_t *self_dir, Config *c) {
	*c = Config{};
	c->start = true;
	c->backend = Backend::InProcess;
	wcscpy_s(c->args, L"--headless");
	wcscpy_s(c->env[0], L"REIMS_VGPU_LOG=warn");
	c->envs = 1;

	wchar_t probe[MAX_PATH];
	Resolve(probe, MAX_PATH, self_dir, L"reims-vmware-host.exe");
	if (probe[0] && Exists(probe)) { // 装在一个独立目录：全在本目录
		wcscpy_s(c->host, probe);
		wcscpy_s(c->path, self_dir);
		wcscpy_s(c->dir, self_dir);
		Resolve(c->log, MAX_PATH, self_dir, L"reims-vmware-host.log");
	} else {
		wchar_t root[MAX_PATH];
		Resolve(root, MAX_PATH, self_dir, L"..\\..");
		Resolve(probe, MAX_PATH, root, L"target\\vmware-host\\release\\reims-vmware-host.exe");
		if (root[0] && probe[0] && Exists(probe)) { // 构建树
			wcscpy_s(c->host, probe);
			Resolve(c->path, MAX_PATH, root, L"target\\reims\\release");
			wcscpy_s(c->dir, root);
			Resolve(c->log, MAX_PATH, root, L"artifacts\\vmware-host-auto.log");
		}
	}

	wchar_t cfg[MAX_PATH];
	Resolve(cfg, MAX_PATH, self_dir, L"vmx-host.cfg");
	FILE *f = nullptr;
	if (!cfg[0] || _wfopen_s(&f, cfg, L"r, ccs=UTF-8") != 0 || !f) {
		return;
	}
	bool env_given = false;
	wchar_t line[1024];
	while (fgetws(line, _countof(line), f)) {
		wchar_t *s = line;
		Trim(s);
		if (!*s || *s == L'#') {
			continue;
		}
		wchar_t *eq = wcschr(s, L'=');
		if (!eq) {
			continue;
		}
		*eq = 0;
		wchar_t *key = s;
		wchar_t *v = eq + 1;
		Trim(key);
		Trim(v);
		if (!_wcsicmp(key, L"host")) {
			Resolve(c->host, MAX_PATH, self_dir, v);
		} else if (!_wcsicmp(key, L"path")) {
			Resolve(c->path, MAX_PATH, self_dir, v);
		} else if (!_wcsicmp(key, L"dir")) {
			Resolve(c->dir, MAX_PATH, self_dir, v);
		} else if (!_wcsicmp(key, L"log")) {
			Resolve(c->log, MAX_PATH, self_dir, v);
		} else if (!_wcsicmp(key, L"args")) {
			wcscpy_s(c->args, v);
		} else if (!_wcsicmp(key, L"env")) {
			if (!env_given) {
				c->envs = 0;
				env_given = true;
			}
			if (c->envs < kMaxEnv && wcschr(v, L'=')) {
				wcscpy_s(c->env[c->envs++], v);
			}
		} else if (!_wcsicmp(key, L"start")) {
			c->start = wcscmp(v, L"0") != 0;
		} else if (!_wcsicmp(key, L"backend")) {
			c->backend = !_wcsicmp(v, L"remote") ? Backend::Remote : Backend::InProcess;
		}
	}
	fclose(f);
}

// 本进程环境块中有没有名为 name（到 '=' 为止，不分大小写）的项。
inline bool HasVar(const wchar_t *block, const wchar_t *name, size_t name_len) {
	for (const wchar_t *p = block; *p; p += wcslen(p) + 1) {
		if (_wcsnicmp(p, name, name_len) == 0 && p[name_len] == L'=') {
			return true;
		}
	}
	return false;
}

// 宿主的环境：本进程环境的副本，PATH 前面加 c.path，c.env 里本进程没有的补上。用 HeapFree 释放。
inline wchar_t *BuildEnv(const Config &c) {
	wchar_t *cur = GetEnvironmentStringsW();
	if (!cur) {
		return nullptr;
	}
	size_t total = 1;
	for (const wchar_t *p = cur; *p; p += wcslen(p) + 1) {
		total += wcslen(p) + 1;
	}
	total += wcslen(c.path) + 8;
	for (int i = 0; i < c.envs; ++i) {
		total += wcslen(c.env[i]) + 1;
	}
	auto *out = static_cast<wchar_t *>(HeapAlloc(GetProcessHeap(), 0, total * sizeof(wchar_t)));
	if (!out) {
		FreeEnvironmentStringsW(cur);
		return nullptr;
	}
	wchar_t *w = out;
	size_t left = total;
	bool path_done = false;
	for (const wchar_t *p = cur; *p; p += wcslen(p) + 1) {
		int k;
		if (c.path[0] && _wcsnicmp(p, L"PATH=", 5) == 0) {
			k = swprintf_s(w, left, L"PATH=%s;%s", c.path, p + 5);
			path_done = true;
		} else {
			k = swprintf_s(w, left, L"%s", p);
		}
		w += k + 1;
		left -= static_cast<size_t>(k) + 1;
	}
	if (c.path[0] && !path_done) {
		int k = swprintf_s(w, left, L"PATH=%s", c.path);
		w += k + 1;
		left -= static_cast<size_t>(k) + 1;
	}
	for (int i = 0; i < c.envs; ++i) {
		const wchar_t *eq = wcschr(c.env[i], L'=');
		if (eq && !HasVar(cur, c.env[i], static_cast<size_t>(eq - c.env[i]))) {
			int k = swprintf_s(w, left, L"%s", c.env[i]);
			w += k + 1;
			left -= static_cast<size_t>(k) + 1;
		}
	}
	*w = 0;
	FreeEnvironmentStringsW(cur);
	return out;
}

// 宿主输出的文件（追加、可被宿主继承）；写不进 c.log 就改写 %TEMP%\reims-vmware-host.log。
inline HANDLE OpenHostLog(const Config &c, LogFn log) {
	SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
	HANDLE h = INVALID_HANDLE_VALUE;
	if (c.log[0]) {
		h = CreateFileW(c.log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
		                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	}
	if (h == INVALID_HANDLE_VALUE) {
		wchar_t tmp[MAX_PATH];
		DWORD n = GetTempPathW(MAX_PATH, tmp);
		if (n && n < MAX_PATH - 32) {
			wcscat_s(tmp, L"reims-vmware-host.log");
			log(L"写不进宿主日志 %s（%lu），改写 %s", c.log, GetLastError(), tmp);
			h = CreateFileW(tmp, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
			                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		}
	}
	return h == INVALID_HANDLE_VALUE ? nullptr : h;
}

// 起宿主：`"<host>" --stay --vmx-pid <pid> --vmx "<vmx>" <args>`，工作目录 c.dir，输出追加进日志，只继承日志
// 这一个句柄（壳在 vmx 进程里起它，不能让它继承 vmx 的管道等句柄）。宿主不放进 vmx 的 Job：vmx 退出后它要
// 自己把库静默完（最多 10 s，超时自行结束）再退，不该被启动器拖着、也不该让 vmware.exe 等它。返回宿主的进程
// 句柄，失败 nullptr。
inline HANDLE StartHost(const Config &c, DWORD pid, const wchar_t *vmx, LogFn log) {
	HANDLE out = OpenHostLog(c, log);
	if (!out) {
		log(L"打不开宿主日志：不起宿主");
		return nullptr;
	}
	SYSTEMTIME t;
	GetLocalTime(&t);
	wchar_t head[MAX_PATH * 2];
	int hn = swprintf_s(head, L"\r\n==== %04u-%02u-%02u %02u:%02u:%02u vmx %lu：%s\r\n", t.wYear, t.wMonth, t.wDay,
	                    t.wHour, t.wMinute, t.wSecond, pid, vmx);
	char u8[MAX_PATH * 8];
	int bn = hn > 0 ? WideCharToMultiByte(CP_UTF8, 0, head, hn, u8, sizeof(u8), nullptr, nullptr) : 0;
	DWORD wrote = 0;
	if (bn > 0) {
		WriteFile(out, u8, static_cast<DWORD>(bn), &wrote, nullptr);
	}

	wchar_t cmd[4096];
	swprintf_s(cmd, L"\"%s\" --stay --vmx-pid %lu --vmx \"%s\" %s", c.host, pid, vmx, c.args);
	wchar_t *env = BuildEnv(c);

	SIZE_T size = 0;
	InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
	auto *attrs = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, size));
	HANDLE inherit[1] = {out};
	bool attrs_ok = attrs && InitializeProcThreadAttributeList(attrs, 1, 0, &size);
	bool listed = attrs_ok && UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
	                                                    sizeof(inherit), nullptr, nullptr);
	HANDLE process = nullptr;
	if (!env || !listed) {
		log(L"备不好宿主的环境或句柄表：%lu", GetLastError());
	} else {
		STARTUPINFOEXW si{};
		si.StartupInfo.cb = sizeof(si);
		si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		si.StartupInfo.hStdOutput = out;
		si.StartupInfo.hStdError = out;
		si.lpAttributeList = attrs;
		DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
		PROCESS_INFORMATION pi{};
		if (!CreateProcessW(c.host, cmd, nullptr, nullptr, TRUE, flags, env, c.dir[0] ? c.dir : nullptr,
		                    &si.StartupInfo, &pi)) {
			log(L"起宿主失败：%lu（%s）", GetLastError(), cmd);
		} else {
			CloseHandle(pi.hThread);
			process = pi.hProcess;
			log(L"已起宿主 pid %lu：%s", pi.dwProcessId, cmd);
		}
	}
	if (attrs_ok) {
		DeleteProcThreadAttributeList(attrs);
	}
	if (attrs) {
		HeapFree(GetProcessHeap(), 0, attrs);
	}
	if (env) {
		HeapFree(GetProcessHeap(), 0, env);
	}
	CloseHandle(out);
	return process;
}

// reims_vmx.dll 的进程内入口（见 host/reims-vmware-host/src/inproc.rs，签名须一致；两边同在构建树里、一同部署）。
// dir：控制文件（artifacts\reims-vmware-host.{stop,spin}）相对的目录，即 c.dir。
using ReimsVmxStartFn = unsigned(__cdecl *)(const wchar_t *vmx, const wchar_t *log, const wchar_t *dir,
                                            unsigned spin_us);

// args 里的 --spin-us 值（只给进程内后端用；远程模式的宿主自己解析 args，缺省 500）。
// 没给 --spin-us 时返回 kSpinAuto：进程内后端自动定（借到 SVGA 的 MSI 时 0，否则 500）。
constexpr unsigned kSpinAuto = 0xFFFFFFFFu;
inline unsigned SpinUs(const wchar_t *args) {
	const wchar_t *p = wcsstr(args, L"--spin-us");
	if (!p) {
		return kSpinAuto;
	}
	p += 9;
	while (*p == L' ' || *p == L'\t') {
		++p;
	}
	int v = _wtoi(p);
	return v >= 0 ? static_cast<unsigned>(v) : 500;
}

// 进程内后端：在本进程（已是 vmware-vmx）里加载 reims_vgpu_c.dll 与 reims_vmx.dll，调 reims_vmx_start
// 起一条服务线程把客体 RAM 交给 Reims 库当设备。reims_vmx.dll 与宿主 exe 同目录（c.host 旁），
// reims_vgpu_c.dll 在 c.path；两者都用全路径 + LOAD_WITH_ALTERED_SEARCH_PATH 加载（依赖按各自目录找，
// 且 reims_vmx.dll 对 reims_vgpu_c.dll 的导入按基名命中先加载的那个）。成功返回 true。
inline bool StartBackend(const Config &c, const wchar_t *vmx, LogFn log) {
	// 设环境变量（reims_vgpu_c.dll 读 REIMS_VGPU_LOG 等）：本进程里没有的才补。
	wchar_t *block = GetEnvironmentStringsW();
	for (int i = 0; i < c.envs; ++i) {
		const wchar_t *eq = wcschr(c.env[i], L'=');
		if (!eq) {
			continue;
		}
		size_t nl = static_cast<size_t>(eq - c.env[i]);
		wchar_t name[256];
		if (nl == 0 || nl >= _countof(name)) {
			continue;
		}
		wmemcpy(name, c.env[i], nl);
		name[nl] = 0;
		if (!block || !HasVar(block, c.env[i], nl)) {
			SetEnvironmentVariableW(name, eq + 1);
		}
	}
	if (block) {
		FreeEnvironmentStringsW(block);
	}

	wchar_t vgpu[MAX_PATH];
	wchar_t vmxdll[MAX_PATH];
	wchar_t hostdir[MAX_PATH];
	wcscpy_s(hostdir, c.host);
	wchar_t *slash = wcsrchr(hostdir, L'\\');
	if (slash) {
		*slash = 0;
	} else {
		hostdir[0] = 0;
	}
	Resolve(vmxdll, MAX_PATH, hostdir, L"reims_vmx.dll");
	Resolve(vgpu, MAX_PATH, c.path[0] ? c.path : hostdir, L"reims_vgpu_c.dll");
	if (!vgpu[0] || !Exists(vgpu)) {
		log(L"找不到 %s：不起进程内后端", vgpu);
		return false;
	}
	if (!vmxdll[0] || !Exists(vmxdll)) {
		log(L"找不到 %s：不起进程内后端", vmxdll);
		return false;
	}
	// 先加载库 DLL，reims_vmx.dll 对它的导入才按基名命中这一个。
	HMODULE mv = LoadLibraryExW(vgpu, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!mv) {
		log(L"加载 %s 失败：%lu", vgpu, GetLastError());
		return false;
	}
	HMODULE mx = LoadLibraryExW(vmxdll, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!mx) {
		log(L"加载 %s 失败：%lu", vmxdll, GetLastError());
		return false;
	}
	auto start = reinterpret_cast<ReimsVmxStartFn>(GetProcAddress(mx, "reims_vmx_start"));
	if (!start) {
		log(L"reims_vmx.dll 里没有 reims_vmx_start：%lu", GetLastError());
		return false;
	}
	unsigned r = start(vmx, c.log[0] ? c.log : nullptr, c.dir[0] ? c.dir : nullptr, SpinUs(c.args));
	log(L"reims_vmx_start → %u（0 即已起服务线程；日志 %s）", r, c.log[0] ? c.log : L"(stdout)");
	return r == 0;
}

} // namespace vmxhost
