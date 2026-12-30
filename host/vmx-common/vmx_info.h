// vmx_info.h：虚拟机的 .vmx 里写了什么、这份 VMware 跑不跑得了 macOS（启动器、壳与 vgpu-setup 共用）。
#pragma once

#include <windows.h>

#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <functional>
#include <string_view>

namespace vmxhost {

// .vmx 里 key（不分大小写）的值，去掉引号，是文件里原样的字节（编码见它的 .encoding）；太长就截断。
// 文件读不了或没有这个键返回 false。
inline bool VmxValue(const wchar_t *vmx, const char *key, char *out, size_t n) {
	constexpr DWORD kMax = 256 * 1024;
	HANDLE f = CreateFileW(vmx, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
	                       OPEN_EXISTING, 0, nullptr);
	if (f == INVALID_HANDLE_VALUE) {
		return false;
	}
	auto *buf = static_cast<char *>(malloc(kMax + 1));
	DWORD got = 0;
	const BOOL ok = buf && ReadFile(f, buf, kMax, &got, nullptr);
	CloseHandle(f);
	bool found = false;
	if (ok) {
		buf[got] = 0;
		const size_t len = strlen(key);
		for (char *line = buf; line && *line && !found;) {
			char *next = strchr(line, '\n');
			if (next) {
				*next++ = 0;
			}
			while (*line == ' ' || *line == '\t') {
				++line;
			}
			if (_strnicmp(line, key, len) == 0) {
				char *v = line + len;
				while (*v == ' ' || *v == '\t') {
					++v;
				}
				if (*v == '=') { // 不是更长的键（guestOS 与 guestOS.detailed.data）
					++v;
					while (*v == ' ' || *v == '\t') {
						++v;
					}
					char *end = v + strlen(v);
					if (*v == '"') {
						++v;
						char *quote = strrchr(v, '"');
						end = quote ? quote : end;
					}
					while (end > v && (end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) {
						--end;
					}
					*end = 0;
					strncpy_s(out, n, v, _TRUNCATE);
					found = true;
				}
			}
			line = next;
		}
	}
	free(buf);
	return found;
}

// guestOS 的值以 darwin 开头（VMware 给 macOS 客体的写法，如 darwin24-64）。读不出当不是。
inline bool IsMacGuest(const wchar_t *vmx) {
	char v[32];
	return VmxValue(vmx, "guestOS", v, sizeof v) && _strnicmp(v, "darwin", 6) == 0;
}

// 这个 vmware-vmx*.exe 解锁了没有：unlocker 往它的 Apple SMC 键表里补上 OSK 的两半，没补的跑不了 macOS 客体。VMware
// 升级或重装会换掉补过的文件。返回 1 已解锁、0 没解锁、-1 读不了。
inline int VmxUnlocked(const wchar_t *exe) {
	const HANDLE f = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
	                             OPEN_EXISTING, 0, nullptr);
	if (f == INVALID_HANDLE_VALUE) {
		return -1;
	}
	LARGE_INTEGER size{};
	const bool sized = GetFileSizeEx(f, &size) && size.QuadPart > 0;
	const HANDLE m = sized ? CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
	CloseHandle(f);
	const auto *view = m ? static_cast<const char *>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0)) : nullptr;
	if (m) {
		CloseHandle(m);
	}
	if (!view) {
		return -1;
	}
	const std::string_view bytes(view, static_cast<size_t>(size.QuadPart));
	const auto has = [&](std::string_view s) {
		return std::search(bytes.begin(), bytes.end(), std::boyer_moore_horspool_searcher(s.begin(), s.end())) !=
		       bytes.end();
	};
	const bool unlocked = has("ourhardworkbythesewordsguardedpl") && has("easedontsteal(c)AppleComputerInc");
	UnmapViewOfFile(view);
	return unlocked ? 1 : 0;
}

} // namespace vmxhost
