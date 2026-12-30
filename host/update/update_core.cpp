// update_core.cpp：见 update_core.h。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "update_core.h"

#include <bcrypt.h>
#include <shlobj.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cwctype>
#include <vector>

#include "json.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")

namespace upd {

namespace {
std::wstring g_log;
}  // namespace

// ---- 文件小工具（安装程序也用） ----------------------------------------------------------------

std::wstring Lower(std::wstring s) {
    for (wchar_t& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

std::wstring Trimmed(std::wstring s) {
    const auto space = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == 0xFEFF; };
    while (!s.empty() && space(s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && space(s[i])) ++i;
    return s.substr(i);
}

bool ReadFileBytes(const std::wstring& path, std::string& out) {
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(f, &size) || size.QuadPart > (64ll << 20)) {
        CloseHandle(f);
        return false;
    }
    out.resize(static_cast<size_t>(size.QuadPart));
    DWORD got = 0;
    const BOOL ok = out.empty() || ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr);
    CloseHandle(f);
    if (!ok || got != out.size()) return false;
    return true;
}

bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

bool IsDir(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring Parent(const std::wstring& p) {
    const size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? std::wstring() : p.substr(0, s);
}

std::wstring Join(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    return a.back() == L'\\' ? a + b : a + L"\\" + b;
}

bool MakeDirs(const std::wstring& dir) {
    if (dir.empty() || IsDir(dir)) return true;
    if (!MakeDirs(Parent(dir))) return false;
    return CreateDirectoryW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

std::wstring ErrorText(DWORD e) {
    wchar_t* buf = nullptr;
    const HMODULE winhttp = GetModuleHandleW(L"winhttp.dll");
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS |
                                 (winhttp && e >= 12000 && e < 13000 ? FORMAT_MESSAGE_FROM_HMODULE : 0),
                             winhttp && e >= 12000 && e < 13000 ? winhttp : nullptr, e, 0, reinterpret_cast<LPWSTR>(&buf), 0,
                             nullptr);
    std::wstring s = n && buf ? Trimmed(buf) : std::wstring();
    if (buf) LocalFree(buf);
    wchar_t code[32];
    swprintf_s(code, L"%lu", e);
    return s.empty() ? std::wstring(L"error ") + code : s + L" (" + code + L")";
}

// SHA256SUMS 的一行："<64 位十六进制>  <路径>"（路径前可带 * 或 ./）。
bool ParseSums(const std::string& text, const std::wstring& prefix, std::map<std::wstring, Entry>& out) {
    size_t pos = 0;
    bool any = false;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF) line.erase(0, 3);  // BOM
        if (line.size() < 67) continue;
        std::string sha = line.substr(0, 64);
        bool hex = true;
        for (char& c : sha) {
            if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) hex = false;
        }
        if (!hex || line[64] != ' ') continue;
        std::string path = line.substr(65);
        if (!path.empty() && (path[0] == ' ' || path[0] == '*')) path.erase(0, 1);
        if (path.rfind("./", 0) == 0) path.erase(0, 2);
        if (path.empty() || path.find("..") != std::string::npos || path[0] == '/' || path.find(':') != std::string::npos) {
            continue;  // 不认往上走或绝对的路径
        }
        std::wstring rel = prefix + Widen(path);
        std::replace(rel.begin(), rel.end(), L'/', L'\\');
        out[Lower(rel)] = Entry{rel, sha};
        any = true;
    }
    return any;
}

DWORD RunHidden(const std::wstring& exe, const std::wstring& args, DWORD timeoutMs) {
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return GetLastError() | 0x80000000u;
    }
    CloseHandle(pi.hThread);
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, timeoutMs) == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &code);
    } else {
        TerminateProcess(pi.hProcess, 1);
        code = WAIT_TIMEOUT | 0x80000000u;
    }
    CloseHandle(pi.hProcess);
    return code;
}

namespace {

bool CopyInto(const std::wstring& from, const std::wstring& to, std::wstring& err) {
    if (!MakeDirs(Parent(to))) {
        err = L"建不了目录 " + Parent(to) + L"：" + ErrorText(GetLastError());
        return false;
    }
    SetFileAttributesW(to.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!CopyFileW(from.c_str(), to.c_str(), FALSE)) {
        err = L"写不了 " + to + L"：" + ErrorText(GetLastError());
        return false;
    }
    return true;
}

std::wstring Stamp() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[64];
    swprintf_s(b, L"%04u%02u%02u%02u%02u%02u-%04lx", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
               GetCurrentProcessId() & 0xffff);
    return b;
}

void CleanupIn(const std::wstring& dir, int depth) {
    if (depth > 16) return;
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring full = Join(dir, name);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) CleanupIn(full, depth + 1);
            continue;
        }
        if (name.find(L".vgpu-old-") != std::wstring::npos ||
            (name.size() > 9 && _wcsicmp(name.c_str() + name.size() - 9, L".vgpu-new") == 0)) {
            SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
            if (DeleteFileW(full.c_str())) Log(L"删掉挪开的旧文件 %s", full.c_str());
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

}  // namespace

// ---- 杂项 -----------------------------------------------------------------------------------

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(std::max(n, 0)), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Now() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[32];
    swprintf_s(b, L"%04u-%02u-%02u %02u:%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    return b;
}

void SetLogFile(const std::wstring& path) { g_log = path; }

void Log(const wchar_t* fmt, ...) {
    if (g_log.empty()) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_log.c_str(), L"a, ccs=UTF-8") != 0 || !f) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fwprintf(f, L"%04u-%02u-%02u %02u:%02u:%02u [%lu] ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
             GetCurrentProcessId());
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(f, fmt, ap);
    va_end(ap);
    fputwc(L'\n', f);
    fclose(f);
}

bool IsElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    const bool ok = GetTokenInformation(token, TokenElevation, &e, sizeof e, &n) && e.TokenIsElevated;
    CloseHandle(token);
    return ok;
}

// ---- 版本 -----------------------------------------------------------------------------------

Version ParseVersion(const std::wstring& tag) {
    Version v;
    std::wstring s = Trimmed(tag);
    if (!s.empty() && (s[0] == L'v' || s[0] == L'V')) s.erase(0, 1);
    int parts[3] = {};
    size_t i = 0;
    for (int k = 0; k < 3; ++k) {
        if (i >= s.size() || !iswdigit(s[i])) return v;
        long n = 0;
        while (i < s.size() && iswdigit(s[i])) {
            n = n * 10 + (s[i] - L'0');
            if (n > 1000000) return v;
            ++i;
        }
        parts[k] = static_cast<int>(n);
        if (k < 2) {
            if (i >= s.size() || s[i] != L'.') return v;
            ++i;
        }
    }
    if (i < s.size()) {
        if (s[i] != L'-' || i + 1 >= s.size()) return v;
        v.pre = s.substr(i + 1);
    }
    v.ok = true;
    v.major = parts[0];
    v.minor = parts[1];
    v.patch = parts[2];
    return v;
}

int Compare(const Version& a, const Version& b) {
    if (a.major != b.major) return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
    if (a.pre.empty() != b.pre.empty()) return a.pre.empty() ? 1 : -1;
    const int c = a.pre.compare(b.pre);
    return c < 0 ? -1 : (c > 0 ? 1 : 0);
}

// ---- 策略与记录 ------------------------------------------------------------------------------

std::wstring ReadString(const wchar_t* name) {
    wchar_t buf[2048] = {};
    DWORD bytes = sizeof buf - sizeof(wchar_t);
    if (RegGetValueW(HKEY_CURRENT_USER, kKey, name, RRF_RT_REG_SZ, nullptr, buf, &bytes) != ERROR_SUCCESS) return {};
    return buf;
}

void WriteString(const wchar_t* name, const std::wstring& value) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kKey, name, REG_SZ, value.c_str(), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
}

const wchar_t* PolicyName(Policy p) {
    switch (p) {
        case Policy::Auto: return L"auto";
        case Policy::Off: return L"off";
        default: return L"prompt";
    }
}

bool ParsePolicy(const std::wstring& s, Policy& p) {
    const std::wstring v = Lower(Trimmed(s));
    if (v == L"prompt" || v == L"1") p = Policy::Prompt;
    else if (v == L"auto" || v == L"2") p = Policy::Auto;
    else if (v == L"off" || v == L"3") p = Policy::Off;
    else return false;
    return true;
}

Policy ReadPolicy() {
    Policy p = Policy::Prompt;
    const std::wstring s = ReadString(L"UpdatePolicy");
    if (!s.empty() && ParsePolicy(s, p)) return p;
    return Policy::Prompt;
}

bool SavePolicy(Policy p) {
    const std::wstring v = PolicyName(p);
    return RegSetKeyValueW(HKEY_CURRENT_USER, kKey, L"UpdatePolicy", REG_SZ, v.c_str(),
                           static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

std::wstring Feed() {
    const std::wstring f = Trimmed(ReadString(L"UpdateFeed"));
    return f.empty() ? kDefaultFeed : f;
}

// ---- 本包 -----------------------------------------------------------------------------------

std::wstring SelfDir() {
    std::wstring p(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, p.data(), static_cast<DWORD>(p.size()));
    p.resize(n);
    return Parent(p);
}

std::wstring InstalledVersion(const std::wstring& dir) {
    std::string bytes;
    if (!ReadFileBytes(Join(dir, L"VERSION"), bytes)) return {};
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF) bytes.erase(0, 3);
    return Trimmed(Widen(bytes));
}

bool IsReleasePackage(const std::wstring& dir) {
    const Version v = ParseVersion(InstalledVersion(dir));
    return v.ok && v.pre.empty() && Exists(Join(dir, L"SHA256SUMS"));
}

bool CanWrite(const std::wstring& dir) {
    const std::wstring probe = Join(dir, L".vgpu-write-test-" + Stamp());
    const HANDLE f = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                 FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    CloseHandle(f);
    return true;
}

// ---- 网络 -----------------------------------------------------------------------------------

bool HttpGet(const std::wstring& url, std::string* body, const std::wstring* file, const Progress* p, std::wstring& err,
             std::wstring* location) {
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof uc;
    wchar_t host[256] = {}, path[4096] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = ARRAYSIZE(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = ARRAYSIZE(path);
    wchar_t extra[4096] = {};
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = ARRAYSIZE(extra);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || (uc.nScheme != INTERNET_SCHEME_HTTPS && uc.nScheme != INTERNET_SCHEME_HTTP)) {
        err = L"网址不对：" + url;
        return false;
    }
    const std::wstring object = std::wstring(path) + extra;

    std::wstring agent = L"VMware-vGPU-Updater/";
    const std::wstring ver = InstalledVersion(SelfDir());
    agent += ver.empty() ? L"dev" : ver;
    // 8.1 起有自动代理（系统代理设置与 WPAD）；更早的系统退回缺省代理。
    HINTERNET session = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) session = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        err = L"WinHttpOpen：" + ErrorText(GetLastError());
        return false;
    }
    WinHttpSetTimeouts(session, 30000, 30000, 30000, 60000);
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof protocols)) {
        protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof protocols);
    }
    bool ok = false;
    HINTERNET connect = WinHttpConnect(session, host, uc.nPort, 0);
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                     WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                     uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                                : nullptr;
    HANDLE out = INVALID_HANDLE_VALUE;
    do {
        if (!request) {
            err = L"连不上 " + std::wstring(host) + L"：" + ErrorText(GetLastError());
            break;
        }
        if (location) {
            DWORD noRedirects = WINHTTP_DISABLE_REDIRECTS;
            WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &noRedirects, sizeof noRedirects);
        }
        const wchar_t* headers = L"Accept: application/vnd.github+json, application/octet-stream, */*\r\n";
        if (!WinHttpSendRequest(request, headers, static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(request, nullptr)) {
            err = L"请求 " + std::wstring(host) + L" 失败：" + ErrorText(GetLastError());
            break;
        }
        DWORD status = 0, len = sizeof status;
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status,
                            &len, WINHTTP_NO_HEADER_INDEX);
        if (location) {
            wchar_t b[64];
            swprintf_s(b, L"HTTP %lu", status);
            if (status < 300 || status >= 400) {
                err = std::wstring(b) + L"，不是跳转（" + url + L"）";
                break;
            }
            DWORD size = 0;
            WinHttpQueryHeaders(request, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER, &size,
                                WINHTTP_NO_HEADER_INDEX);
            std::wstring to(size / sizeof(wchar_t) + 1, L'\0');
            if (!size || !WinHttpQueryHeaders(request, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, to.data(), &size,
                                              WINHTTP_NO_HEADER_INDEX)) {
                err = std::wstring(b) + L"，没有跳转地址（" + url + L"）";
                break;
            }
            to.resize(size / sizeof(wchar_t));
            *location = to;
            ok = true;
            break;
        }
        if (status != 200) {
            wchar_t b[64];
            swprintf_s(b, L"HTTP %lu", status);
            err = std::wstring(b) + L"（" + url + L"）";
            break;
        }
        uint64_t total = 0;
        wchar_t clen[32] = {};
        len = sizeof clen;
        if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, clen, &len, WINHTTP_NO_HEADER_INDEX)) {
            total = _wcstoui64(clen, nullptr, 10);
        }
        if (file) {
            MakeDirs(Parent(*file));
            out = CreateFileW(file->c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (out == INVALID_HANDLE_VALUE) {
                err = L"写不了 " + *file + L"：" + ErrorText(GetLastError());
                break;
            }
        }
        std::vector<char> buf(256 * 1024);
        uint64_t done = 0;
        bool failed = false;
        while (true) {
            if (p && p->cancelled && p->cancelled()) {
                err = L"已取消";
                failed = true;
                break;
            }
            DWORD got = 0;
            if (!WinHttpReadData(request, buf.data(), static_cast<DWORD>(buf.size()), &got)) {
                err = L"下载中断：" + ErrorText(GetLastError());
                failed = true;
                break;
            }
            if (!got) break;
            if (body) {
                if (body->size() + got > (16u << 20)) {
                    err = L"应答太大";
                    failed = true;
                    break;
                }
                body->append(buf.data(), got);
            }
            if (out != INVALID_HANDLE_VALUE) {
                DWORD w = 0;
                if (!WriteFile(out, buf.data(), got, &w, nullptr) || w != got) {
                    err = L"写文件失败：" + ErrorText(GetLastError());
                    failed = true;
                    break;
                }
            }
            done += got;
            if (p && p->report) p->report(L"download", done, total);
        }
        if (failed) break;
        if (total && done != total) {
            err = L"下载不完整";
            break;
        }
        ok = true;
    } while (false);
    if (out != INVALID_HANDLE_VALUE) {
        CloseHandle(out);
        if (!ok && file) DeleteFileW(file->c_str());
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok;
}

bool FetchLatest(const std::wstring& feed, Release& out, std::wstring& err) {
    std::string body;
    if (HttpGet(feed, &body, nullptr, nullptr, err)) return ParseRelease(body, out, err);
    // API 不成（多半是出口 IP 的额度用完了，403）：退到发布页的跳转。测试用的源（UpdateFeed）不是 API 的，不退。
    const std::wstring web = WebLatestUrl(feed);
    if (web.empty()) return false;
    std::wstring location, err2;
    if (HttpGet(web, nullptr, nullptr, nullptr, err2, &location) && ReleaseFromTagUrl(location, out, err2)) {
        Log(L"API 不成（%s），改经发布页取到 %s", err.c_str(), out.tag.c_str());
        return true;
    }
    err += L"；发布页也不成：" + err2;
    return false;
}

std::wstring WebLatestUrl(const std::wstring& feed) {
    const std::wstring api = L"https://api.github.com/repos/", tail = L"/releases/latest";
    if (feed.size() <= api.size() + tail.size() || _wcsnicmp(feed.c_str(), api.c_str(), api.size()) != 0 ||
        _wcsicmp(feed.c_str() + feed.size() - tail.size(), tail.c_str()) != 0) {
        return {};
    }
    const std::wstring repo = feed.substr(api.size(), feed.size() - api.size() - tail.size());  // <主人>/<仓库>
    if (std::count(repo.begin(), repo.end(), L'/') != 1 || repo.front() == L'/' || repo.back() == L'/') return {};
    return L"https://github.com/" + repo + tail;
}

bool ReleaseFromTagUrl(const std::wstring& location, Release& out, std::wstring& err) {
    // https://github.com/<主人>/<仓库>/releases/tag/<标签>；没有发布时跳到 .../releases，不是这个形状。
    const std::wstring marker = L"/releases/tag/";
    const size_t at = location.find(marker);
    if (location.rfind(L"https://", 0) != 0 || at == std::wstring::npos) {
        err = L"发布页没有跳到某个版本：" + location;
        return false;
    }
    Release r;
    r.tag = location.substr(at + marker.size());
    if (const size_t end = r.tag.find_first_of(L"/?#"); end != std::wstring::npos) r.tag.resize(end);
    if (!ParseVersion(r.tag).ok) {
        err = L"发布的标签不是版本号：" + r.tag;
        return false;
    }
    // 资源按 CI 的固定命名（.github/workflows/ci.yml 的 release）；发布日期、大小这里不知道，留空。
    const std::wstring base = location.substr(0, at);
    r.page = base + marker + r.tag;
    r.zipName = L"VMware-vGPU-" + r.tag + L"-windows-x64.zip";
    r.zipUrl = base + L"/releases/download/" + r.tag + L"/" + r.zipName;
    r.sumsUrl = base + L"/releases/download/" + r.tag + L"/SHA256SUMS";
    out = std::move(r);
    return true;
}

bool ParseRelease(const std::string& body, Release& out, std::wstring& err) {
    json::Value root;
    json::Parser parser(body);
    if (!parser.Parse(root) || root.type != json::Value::Type::Object) {
        err = L"看不懂发布信息（JSON 第 " + std::to_wstring(parser.ErrorAt()) + L" 字节）";
        return false;
    }
    Release r;
    r.tag = root.Str(L"tag_name");
    r.page = root.Str(L"html_url");
    r.published = root.Str(L"published_at");
    if (root.Bool(L"draft") || root.Bool(L"prerelease")) {
        err = L"最新的发布是草稿或预发布";
        return false;
    }
    if (!ParseVersion(r.tag).ok) {
        err = L"发布的标签不是版本号：" + r.tag;
        return false;
    }
    r.zipName = L"VMware-vGPU-" + r.tag + L"-windows-x64.zip";
    if (const json::Value* assets = root.Get(L"assets"); assets && assets->type == json::Value::Type::Array) {
        for (const json::Value& a : assets->a) {
            const std::wstring name = a.Str(L"name"), link = a.Str(L"browser_download_url");
            if (name == r.zipName) {
                r.zipUrl = link;
                r.zipSize = static_cast<uint64_t>(a.Num(L"size"));
            } else if (name == L"SHA256SUMS") {
                r.sumsUrl = link;
            }
        }
    }
    if (r.zipUrl.empty() || r.sumsUrl.empty()) {
        err = L"发布 " + r.tag + L" 里没有 " + r.zipName + L" 或 SHA256SUMS";
        return false;
    }
    out = std::move(r);
    return true;
}

// ---- 清单与哈希 ------------------------------------------------------------------------------

std::string Sha256File(const std::wstring& path) {
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::string hex;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
        BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
        std::vector<unsigned char> buf(1 << 20);
        bool ok = true;
        while (true) {
            DWORD got = 0;
            if (!ReadFile(f, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
                ok = false;
                break;
            }
            if (!got) break;
            if (BCryptHashData(hash, buf.data(), got, 0) != 0) {
                ok = false;
                break;
            }
        }
        unsigned char digest[32];
        if (ok && BCryptFinishHash(hash, digest, sizeof digest, 0) == 0) {
            static const char* const kHex = "0123456789abcdef";
            for (unsigned char b : digest) {
                hex += kHex[b >> 4];
                hex += kHex[b & 15];
            }
        }
    }
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    return hex;
}

bool ReadManifest(const std::wstring& dir, std::map<std::wstring, Entry>& out, std::wstring& err) {
    out.clear();
    std::string text;
    if (!ReadFileBytes(Join(dir, L"SHA256SUMS"), text) || !ParseSums(text, L"", out)) {
        err = dir + L" 里没有可用的 SHA256SUMS";
        return false;
    }
    std::string guest;
    if (ReadFileBytes(Join(dir, L"guest\\SHA256SUMS"), guest)) ParseSums(guest, L"guest\\", out);
    return true;
}

bool VerifyTree(const std::wstring& dir, std::wstring& err) {
    std::map<std::wstring, Entry> m;
    if (!ReadManifest(dir, m, err)) return false;
    if (!Exists(Join(dir, L"guest\\SHA256SUMS"))) {
        err = L"包里没有 guest\\SHA256SUMS";
        return false;
    }
    for (const auto& [key, e] : m) {
        const std::string got = Sha256File(Join(dir, e.rel));
        if (got != e.sha) {
            err = (got.empty() ? L"包里缺 " : L"校验不符：") + e.rel;
            return false;
        }
    }
    if (!ParseVersion(InstalledVersion(dir)).ok) {
        err = L"包里没有 VERSION";
        return false;
    }
    return true;
}

// ---- 下载、解开、替换 --------------------------------------------------------------------------

std::wstring WorkDir(const std::wstring& tag) {
    wchar_t* local = nullptr;
    std::wstring base;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) base = local;
    if (local) CoTaskMemFree(local);
    if (base.empty()) {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        base = tmp;
    }
    return Join(Join(base, L"VMware-vGPU\\updates"), tag);
}

void RemoveTree(const std::wstring& dir) {
    if (dir.size() < 4) return;
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            const std::wstring full = Join(dir, name);
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                RemoveTree(full);
            } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                RemoveDirectoryW(full.c_str());
            } else {
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

bool Stage(const Release& r, std::wstring& staged, const Progress* p, std::wstring& err) {
    const std::wstring work = WorkDir(r.tag);
    RemoveTree(work);
    if (!MakeDirs(work)) {
        err = L"建不了 " + work + L"：" + ErrorText(GetLastError());
        return false;
    }
    const std::wstring zip = Join(work, r.zipName), sums = Join(work, L"SHA256SUMS");
    std::string sumsText;
    if (!HttpGet(r.sumsUrl, &sumsText, nullptr, nullptr, err)) return false;
    std::map<std::wstring, Entry> outer;
    ParseSums(sumsText, L"", outer);
    const auto want = outer.find(Lower(r.zipName));
    if (want == outer.end()) {
        err = L"发布的 SHA256SUMS 里没有 " + r.zipName;
        return false;
    }
    if (!HttpGet(r.zipUrl, nullptr, &zip, p, err)) return false;
    if (p && p->report) p->report(L"verify", 0, 0);
    if (Sha256File(zip) != want->second.sha) {
        err = L"下载的包与 SHA256SUMS 不符";
        return false;
    }
    if (p && p->report) p->report(L"extract", 0, 0);
    std::wstring top;
    if (!Extract(zip, Join(work, L"x"), top, err)) return false;
    DeleteFileW(zip.c_str());
    if (p && p->report) p->report(L"verify", 0, 0);
    if (!VerifyTree(top, err)) return false;
    if (_wcsicmp(InstalledVersion(top).c_str(), r.tag.c_str()) != 0) {
        err = L"包里的 VERSION（" + InstalledVersion(top) + L"）与发布的标签 " + r.tag + L" 不一致";
        return false;
    }
    staged = top;
    return true;
}

bool Extract(const std::wstring& zip, const std::wstring& into, std::wstring& top, std::wstring& err) {
    RemoveTree(into);
    if (!MakeDirs(into)) {
        err = L"建不了 " + into + L"：" + ErrorText(GetLastError());
        return false;
    }
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring tar = Join(sys, L"tar.exe");
    if (!Exists(tar)) {
        err = L"系统里没有 tar.exe（Windows 10 1803 起自带）";
        return false;
    }
    const DWORD code = RunHidden(tar, L"-xf \"" + zip + L"\" -C \"" + into + L"\"", 10 * 60 * 1000);
    if (code != 0) {
        wchar_t b[32];
        swprintf_s(b, L"0x%lx", code);
        err = std::wstring(L"tar.exe 解包失败（") + b + L"）";
        return false;
    }
    // 包里有一层顶层目录（VMware-vGPU-<标签>-windows-x64\）：解开后只有它一个目录时就取它。
    top = into;
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(Join(into, L"*").c_str(), &fd);
    int dirs = 0, files = 0;
    std::wstring only;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                ++dirs;
                only = name;
            } else {
                ++files;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (dirs == 1 && files == 0) top = Join(into, only);
    return true;
}

void CleanupOld(const std::wstring& dir) { CleanupIn(dir, 0); }

bool Apply(const std::wstring& staged, const std::wstring& dir, ApplyResult& res, const Progress* p, std::wstring& err) {
    res = ApplyResult{};
    std::map<std::wstring, Entry> next, prev;
    if (!ReadManifest(staged, next, err)) return false;
    std::wstring ignored;
    ReadManifest(dir, prev, ignored);  // 本包读不到清单就只加不删

    // 要换的文件：两份清单里的，加上清单文件本身；VERSION 排最后。
    struct Item {
        std::wstring rel;
        bool add;
    };
    std::vector<Item> items;
    const auto same = [&](const std::wstring& rel, const std::string& sha) { return Sha256File(Join(dir, rel)) == sha; };
    for (const auto& [key, e] : next) {
        // 清单文件与 VERSION 在下面单独排（VERSION 最后换）；清单里万一列了它们也不重复。
        if (key == L"version" || key == L"sha256sums" || key == L"guest\\sha256sums") continue;
        if (same(e.rel, e.sha)) {
            ++res.unchanged;
            continue;
        }
        items.push_back({e.rel, !Exists(Join(dir, e.rel))});
        if (key.rfind(L"guest\\", 0) == 0 && key.rfind(L"guest\\vmware-setup\\", 0) != 0) res.guestChanged = true;
    }
    for (const auto& [key, e] : prev) {
        if (next.count(key)) continue;
        if (key.rfind(L"guest\\", 0) == 0 && key.rfind(L"guest\\vmware-setup\\", 0) != 0) res.guestChanged = true;
    }
    items.push_back({L"SHA256SUMS", false});
    items.push_back({L"guest\\SHA256SUMS", !Exists(Join(dir, L"guest\\SHA256SUMS"))});
    items.push_back({L"VERSION", !Exists(Join(dir, L"VERSION"))});

    // 1. 全部先写成 .vgpu-new（失败就删掉这些，本包不变）。
    std::vector<std::wstring> written;
    const auto dropNew = [&] {
        for (const std::wstring& w : written) DeleteFileW(w.c_str());
    };
    size_t n = 0;
    for (const Item& it : items) {
        const std::wstring to = Join(dir, it.rel) + L".vgpu-new";
        if (!CopyInto(Join(staged, it.rel), to, err)) {
            dropNew();
            return false;
        }
        written.push_back(to);
        if (p && p->report) p->report(L"copy", ++n, items.size());
    }

    // 2. 逐个换上：旧的改名挪开，新的改回原名；失败倒回已换的。
    struct Swap {
        std::wstring target, aside;  // aside 为空 = 原来没有
    };
    std::vector<Swap> swaps;
    const std::wstring stamp = Stamp();
    const auto rollback = [&] {
        for (auto s = swaps.rbegin(); s != swaps.rend(); ++s) {
            MoveFileExW(s->target.c_str(), (s->target + L".vgpu-new").c_str(), MOVEFILE_REPLACE_EXISTING);
            if (!s->aside.empty()) MoveFileExW(s->aside.c_str(), s->target.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        dropNew();
    };
    for (const Item& it : items) {
        const std::wstring target = Join(dir, it.rel);
        Swap s{target, {}};
        if (Exists(target)) {
            s.aside = target + L".vgpu-old-" + stamp;
            SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_NORMAL);
            if (!MoveFileExW(target.c_str(), s.aside.c_str(), 0)) {
                err = L"挪不开 " + target + L"：" + ErrorText(GetLastError());
                rollback();
                return false;
            }
        }
        if (!MoveFileExW((target + L".vgpu-new").c_str(), target.c_str(), 0)) {
            err = L"换不上 " + target + L"：" + ErrorText(GetLastError());
            if (!s.aside.empty()) MoveFileExW(s.aside.c_str(), target.c_str(), 0);
            rollback();
            return false;
        }
        swaps.push_back(s);
        if (it.add) ++res.added;
        else if (it.rel != L"SHA256SUMS" && it.rel != L"guest\\SHA256SUMS" && it.rel != L"VERSION") ++res.replaced;
    }

    // 3. 新版不再有的文件挪开（挪不开也不算失败）。
    for (const auto& [key, e] : prev) {
        if (next.count(key)) continue;
        const std::wstring target = Join(dir, e.rel);
        if (!Exists(target)) continue;
        SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (MoveFileExW(target.c_str(), (target + L".vgpu-old-" + stamp).c_str(), 0)) ++res.removed;
    }
    CleanupOld(dir);
    return true;
}

}  // namespace upd
