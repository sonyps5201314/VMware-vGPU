// setup_core.cpp：见 setup_core.h。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "setup_core.h"

#include <objbase.h>
#include <powrprof.h>
#include <restartmanager.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cwchar>
#include <map>

#include "../vmx-common/vmx_info.h"

#pragma comment(lib, "version.lib")
#pragma comment(lib, "powrprof.lib")
#pragma comment(lib, "rstrtmgr.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "user32.lib")

namespace setup {

using upd::Exists;
using upd::IsDir;
using upd::Join;
using upd::Parent;

namespace {

constexpr wchar_t kIfeo[] = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options\\";
constexpr const wchar_t* kVmxNames[] = {L"vmware-vmx.exe", L"vmware-vmx-debug.exe", L"vmware-vmx-stats.exe"};
constexpr wchar_t kOptionsKey[] = L"SOFTWARE\\VMware-vGPU";
constexpr wchar_t kRunKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kUninstallKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\VMware-vGPU";
constexpr char kMagic[8] = {'V', 'G', 'P', 'U', 'P', 'A', 'Y', '1'};

// 开始菜单的快捷方式：包里有这个程序才建。
struct Shortcut {
    const wchar_t* exe;
    const wchar_t* zh;
    const wchar_t* en;
    const wchar_t* zhTip;
    const wchar_t* enTip;
};
constexpr Shortcut kShortcuts[] = {
    {L"new-macos-vm.exe", L"VMware-vGPU 新建 macOS 虚拟机", L"VMware-vGPU New macOS VM",
     L"下载 macOS，新建一台用显卡加速的虚拟机并自动装好", L"Download macOS and set up a GPU-accelerated virtual machine"},
    {L"gpu-select.exe", L"VMware-vGPU 显卡切换", L"VMware-vGPU GPU Selection", L"选 macOS 虚拟机用哪块显卡加速",
     L"Choose the GPU that accelerates macOS virtual machines"},
    {L"vgpu-setup.exe", L"VMware-vGPU 设置", L"VMware-vGPU Settings", L"更新、登记、解锁 VMware、开始菜单与开机项，卸载",
     L"Updates, registration, VMware unlocking, Start menu and startup entries, uninstall"},
};

std::wstring ReadReg(HKEY root, const wchar_t* key, const wchar_t* name, DWORD flags = 0) {
    wchar_t buf[4096] = {};
    DWORD bytes = sizeof buf - sizeof(wchar_t);
    if (RegGetValueW(root, key, name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND | flags, nullptr, buf, &bytes) !=
        ERROR_SUCCESS) {
        return {};
    }
    return buf;
}

bool ReadDword(HKEY root, const wchar_t* key, const wchar_t* name, DWORD& out) {
    DWORD bytes = sizeof out;
    return RegGetValueW(root, key, name, RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &out, &bytes) == ERROR_SUCCESS;
}

LSTATUS WriteSz(HKEY k, const wchar_t* name, const std::wstring& v) {
    return RegSetValueExW(k, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
}

LSTATUS WriteDword(HKEY k, const wchar_t* name, DWORD v) {
    return RegSetValueExW(k, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof v);
}

std::wstring RegError(LSTATUS s) {
    return s == ERROR_ACCESS_DENIED ? std::wstring(Chinese() ? L"拒绝访问（要管理员权限）" : L"access denied (needs administrator rights)")
                                    : upd::ErrorText(static_cast<DWORD>(s));
}

std::wstring Unquote(std::wstring s) {
    s = upd::Trimmed(s);
    if (s.size() >= 2 && s.front() == L'"') {
        const size_t end = s.find(L'"', 1);
        return end == std::wstring::npos ? s.substr(1) : s.substr(1, end - 1);
    }
    const size_t sp = s.find(L' ');
    return sp == std::wstring::npos ? s : s.substr(0, sp);
}

}  // namespace

// 完整路径（长文件名、不带末尾的反斜杠）
std::wstring FullPath(const std::wstring& p) {
    if (p.empty()) return {};
    std::wstring full(32768, L'\0');
    DWORD n = GetFullPathNameW(p.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (!n || n >= full.size()) return p;
    full.resize(n);
    std::wstring longer(32768, L'\0');
    n = GetLongPathNameW(full.c_str(), longer.data(), static_cast<DWORD>(longer.size()));
    if (n && n < longer.size()) {
        longer.resize(n);
        full = longer;
    }
    while (full.size() > 3 && (full.back() == L'\\' || full.back() == L'/')) full.pop_back();
    return full;
}

namespace {

std::wstring Normalize(const std::wstring& p) { return upd::Lower(FullPath(p)); }

bool Inside(const std::wstring& path, const std::wstring& dir) {
    const std::wstring p = Normalize(path), d = Normalize(dir);
    return !d.empty() && p.size() > d.size() && p.compare(0, d.size(), d) == 0 && p[d.size()] == L'\\';
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    wchar_t* p = nullptr;
    std::wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) s = p;
    if (p) CoTaskMemFree(p);
    return s;
}

std::wstring MenuDir() {
    const std::wstring programs = KnownFolder(FOLDERID_CommonPrograms);
    return programs.empty() ? std::wstring() : Join(programs, kProduct);
}

std::wstring SetupApiIcon() {
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    return Join(sys, L"setupapi.dll");
}

std::wstring ShortcutName(const Shortcut& s) { return std::wstring(Chinese() ? s.zh : s.en) + L".lnk"; }

struct Com {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ~Com() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
};

bool MakeShortcut(const std::wstring& lnk, const std::wstring& target, const std::wstring& tip, std::wstring& err) {
    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
    if (SUCCEEDED(hr)) {
        link->SetPath(target.c_str());
        link->SetWorkingDirectory(Parent(target).c_str());
        link->SetDescription(tip.c_str());
        link->SetIconLocation(SetupApiIcon().c_str(), -1);  // 设备管理器「显示适配器」的图标（各程序的窗口也用它）
        IPersistFile* file = nullptr;
        hr = link->QueryInterface(IID_PPV_ARGS(&file));
        if (SUCCEEDED(hr)) {
            hr = file->Save(lnk.c_str(), TRUE);
            file->Release();
        }
        link->Release();
    }
    if (FAILED(hr)) err = upd::ErrorText(static_cast<DWORD>(hr));
    return SUCCEEDED(hr);
}

std::wstring ShortcutTarget(const std::wstring& lnk) {
    IShellLinkW* link = nullptr;
    std::wstring target;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
        IPersistFile* file = nullptr;
        if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file)))) {
            if (SUCCEEDED(file->Load(lnk.c_str(), STGM_READ))) {
                wchar_t buf[MAX_PATH] = {};
                if (SUCCEEDED(link->GetPath(buf, MAX_PATH, nullptr, SLGP_RAWPATH))) target = buf;
            }
            file->Release();
        }
        link->Release();
    }
    return target;
}

std::vector<std::wstring> ListFiles(const std::wstring& dir, const wchar_t* pattern) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(Join(dir, pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(Join(dir, fd.cFileName));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

bool DirEmpty(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return true;
    bool empty = true;
    do {
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) empty = false;
    } while (empty && FindNextFileW(h, &fd));
    FindClose(h);
    return empty;
}

std::wstring Stamp() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[64];
    swprintf_s(b, L"%04u%02u%02u%02u%02u%02u-%04lx", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
               GetCurrentProcessId() & 0xffff);
    return b;
}

// 开机项的值：`"<包>\new-macos-vm.exe" --watch`
std::wstring WatcherCommand(const std::wstring& pkg) { return L"\"" + Join(pkg, L"new-macos-vm.exe") + L"\" --watch"; }

// 字节到文字：UTF-8 不合法时按 OEM 代码页（控制台程序的缺省输出）。
std::wstring Decode(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (n <= 0) {
        cp = GetOEMCP();
        flags = 0;
        n = MultiByteToWideChar(cp, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    }
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

}  // namespace

bool Chinese() { return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE; }

// ---- 杂项 -------------------------------------------------------------------------------------

std::wstring SelfPath() {
    std::wstring p(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, p.data(), static_cast<DWORD>(p.size()));
    p.resize(n);
    return p;
}

std::wstring TempWork(const wchar_t* what) {
    wchar_t tmp[MAX_PATH];
    const DWORD n = GetTempPathW(MAX_PATH, tmp);
    std::wstring base = n && n < MAX_PATH ? std::wstring(tmp) : std::wstring(L"C:\\Windows\\Temp\\");
    return Join(base, std::wstring(kProduct) + L"-" + what + L"-" + std::to_wstring(GetCurrentProcessId()));
}

std::wstring Quote(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    for (size_t i = 0;; ++i) {
        size_t slashes = 0;
        while (i < arg.size() && arg[i] == L'\\') {
            ++i;
            ++slashes;
        }
        if (i == arg.size()) {
            out.append(slashes * 2, L'\\');
            break;
        }
        if (arg[i] == L'"') {
            out.append(slashes * 2 + 1, L'\\');
            out += L'"';
        } else {
            out.append(slashes, L'\\');
            out += arg[i];
        }
    }
    out += L'"';
    return out;
}

std::wstring Fill(const wchar_t* fmt, std::initializer_list<std::wstring> args) {
    std::wstring out;
    auto it = args.begin();
    for (const wchar_t* p = fmt; *p; ++p) {
        if (p[0] == L'{' && p[1] == L'}' && it != args.end()) {
            out += *it++;
            ++p;
        } else {
            out += *p;
        }
    }
    return out;
}

int RunCapture(const std::wstring& exe, const std::wstring& args, const std::vector<std::wstring>& env,
               const std::function<void(const std::wstring&)>& line) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE readEnd = nullptr, writeEnd = nullptr;
    if (!CreatePipe(&readEnd, &writeEnd, &sa, 0)) return -1;
    SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
    const HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

    // 环境：本进程的加上 env（子进程继承）。
    std::vector<std::pair<std::wstring, std::wstring>> saved;
    for (const std::wstring& kv : env) {
        const size_t eq = kv.find(L'=');
        if (eq == std::wstring::npos || eq == 0) continue;
        const std::wstring name = kv.substr(0, eq);
        wchar_t old[4096];
        const DWORD n = GetEnvironmentVariableW(name.c_str(), old, ARRAYSIZE(old));
        saved.emplace_back(name, n && n < ARRAYSIZE(old) ? std::wstring(old) : std::wstring(1, L'\x01'));
        SetEnvironmentVariableW(name.c_str(), kv.substr(eq + 1).c_str());
    }

    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = writeEnd;
    si.hStdError = writeEnd;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = Quote(exe) + (args.empty() ? L"" : L" " + args);
    const BOOL started = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                                        nullptr, Parent(exe).c_str(), &si, &pi);
    const DWORD startErr = GetLastError();
    for (const auto& [name, value] : saved) SetEnvironmentVariableW(name.c_str(), value == L"\x01" ? nullptr : value.c_str());
    CloseHandle(writeEnd);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
        CloseHandle(readEnd);
        if (line) line(exe + L"：" + upd::ErrorText(startErr));
        return -1;
    }
    CloseHandle(pi.hThread);

    // 读到子进程退出为止：它拉起的常驻程序（unlock 会重启 vmware-tray）可能继承了管道，不能等管道关。
    std::string pending;
    const auto flush = [&](bool all) {
        size_t pos;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string one = pending.substr(0, pos);
            pending.erase(0, pos + 1);
            if (!one.empty() && one.back() == '\r') one.pop_back();
            if (line) line(Decode(one));
        }
        if (all && !pending.empty()) {
            if (line) line(Decode(pending));
            pending.clear();
        }
    };
    char buf[4096];
    bool exited = false;
    while (true) {
        DWORD avail = 0;
        if (!PeekNamedPipe(readEnd, nullptr, 0, nullptr, &avail, nullptr)) break;  // 管道关了
        if (avail) {
            DWORD got = 0;
            if (!ReadFile(readEnd, buf, std::min<DWORD>(avail, sizeof buf), &got, nullptr) || !got) break;
            pending.append(buf, got);
            flush(false);
            continue;
        }
        if (exited) break;
        exited = WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0;
    }
    flush(true);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = static_cast<DWORD>(-1);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(readEnd);
    return static_cast<int>(code);
}

std::wstring DecodeOutput(const std::string& bytes) { return Decode(bytes); }

// ---- VMware Workstation ------------------------------------------------------------------------

Vmware FindVmware() {
    Vmware v;
    const wchar_t* key = L"SOFTWARE\\VMware, Inc.\\VMware Workstation";
    std::wstring dir = ReadReg(HKEY_LOCAL_MACHINE, key, L"InstallPath", RRF_SUBKEY_WOW6464KEY);
    if (dir.empty()) dir = ReadReg(HKEY_LOCAL_MACHINE, key, L"InstallPath", RRF_SUBKEY_WOW6432KEY);
    if (dir.empty()) {
        for (REFKNOWNFOLDERID id : {FOLDERID_ProgramFilesX86, FOLDERID_ProgramFilesX64}) {
            const std::wstring guess = Join(KnownFolder(id), L"VMware\\VMware Workstation");
            if (Exists(Join(guess, L"x64\\vmware-vmx.exe"))) {
                dir = guess;
                break;
            }
        }
    }
    while (dir.size() > 3 && dir.back() == L'\\') dir.pop_back();
    if (dir.empty() || !Exists(Join(dir, L"x64\\vmware-vmx.exe"))) return v;
    v.found = true;
    v.dir = dir;
    // 产品版本是 "26.5.0 build-25993741"：取空格前。
    const std::wstring exe = Join(dir, L"vmware.exe");
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(exe.c_str(), &ignored);
    if (size) {
        std::vector<BYTE> data(size);
        struct Lang {
            WORD lang, cp;
        }* langs = nullptr;
        UINT n = 0;
        if (GetFileVersionInfoW(exe.c_str(), 0, size, data.data()) &&
            VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&langs), &n) && n >= sizeof(Lang)) {
            wchar_t q[64];
            swprintf_s(q, L"\\StringFileInfo\\%04x%04x\\ProductVersion", langs[0].lang, langs[0].cp);
            wchar_t* s = nullptr;
            UINT len = 0;
            if (VerQueryValueW(data.data(), q, reinterpret_cast<void**>(&s), &len) && s && len) {
                std::wstring ver(s);
                const size_t sp = ver.find(L' ');
                v.version = upd::Trimmed(sp == std::wstring::npos ? ver : ver.substr(0, sp));
            }
        }
    }
    return v;
}

int UnlockState(const Vmware& v, std::wstring& err) {
    if (!v.found) {
        err = Chinese() ? L"没找到 VMware Workstation" : L"VMware Workstation was not found";
        return -1;
    }
    const std::wstring vmx = Join(v.dir, L"x64\\vmware-vmx.exe");
    const int state = vmxhost::VmxUnlocked(vmx.c_str());
    if (state < 0) err = (Chinese() ? L"读不了 " : L"Cannot read ") + vmx;
    return state;
}

std::wstring VmwareBusy() {
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return {};
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof pe;
    std::wstring found;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && found.empty(); ok = Process32NextW(snap, &pe)) {
        const std::wstring name = upd::Lower(pe.szExeFile);
        if (name == L"vmware.exe") found = Chinese() ? L"VMware Workstation 的窗口开着" : L"VMware Workstation is open";
        else if (name == L"vmplayer.exe") found = Chinese() ? L"VMware Player 开着" : L"VMware Player is open";
        else if (name == L"vmware-kvm.exe" || name == L"vmrest.exe") found = name + (Chinese() ? L" 在运行" : L" is running");
        else if (name.rfind(L"vmware-vmx", 0) == 0) found = Chinese() ? L"有虚拟机开着" : L"a virtual machine is running";
    }
    CloseHandle(snap);
    return found;
}

bool VmRunning() {
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof pe;
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe))
        found = upd::Lower(pe.szExeFile).rfind(L"vmware-vmx", 0) == 0;
    CloseHandle(snap);
    return found;
}

std::vector<std::wstring> RunningVms(const Vmware& v) {
    std::vector<std::wstring> vms;
    RunCapture(Join(v.dir, L"vmrun.exe"), L"-T ws list", {}, [&](const std::wstring& l) {
        const std::wstring p = upd::Trimmed(l);
        if (p.size() > 4 && _wcsicmp(p.c_str() + p.size() - 4, L".vmx") == 0) vms.push_back(p);
    });
    return vms;
}

std::wstring VmName(const std::wstring& vmx) {
    char name[512];
    if (vmxhost::VmxValue(vmx.c_str(), "displayName", name, sizeof name) && name[0]) return Decode(name);
    const size_t slash = vmx.find_last_of(L'\\'), from = slash == std::wstring::npos ? 0 : slash + 1;
    return vmx.substr(from, vmx.find_last_of(L'.') - from);
}

namespace {

// vmware.exe 的顶层窗口里有标题、能点的（开着模态对话框时只有那个对话框能点）
std::vector<HWND> VmwareWindows() {
    std::vector<DWORD> pids;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return {};
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof pe;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, L"vmware.exe") == 0) pids.push_back(pe.th32ProcessID);
    }
    CloseHandle(snap);
    struct Find {
        const std::vector<DWORD>& pids;
        std::vector<HWND> windows;
    } find{pids, {}};
    EnumWindows(
        [](HWND w, LPARAM p) -> BOOL {
            Find& f = *reinterpret_cast<Find*>(p);
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            if (std::find(f.pids.begin(), f.pids.end(), pid) != f.pids.end() && IsWindowVisible(w) && IsWindowEnabled(w) &&
                GetWindowTextLengthW(w) > 0) {
                f.windows.push_back(w);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&find));
    return find.windows;
}

}  // namespace

bool VmwareWindowOpen() { return !VmwareWindows().empty(); }

bool CloseVmwareWindow() {
    const std::vector<HWND> windows = VmwareWindows();
    for (const HWND w : windows) PostMessageW(w, WM_CLOSE, 0, 0);
    return !windows.empty();
}

bool StartVm(const Vmware& v, const std::wstring& vmx, bool window, const Reporter& r) {
    if (window) {
        const std::wstring exe = Join(v.dir, L"vmware.exe"), args = L"-x " + Quote(vmx);
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", exe.c_str(), args.c_str(), v.dir.c_str(), SW_SHOWNORMAL)) > 32) return true;
        r(Level::Error, exe + L"：" + upd::ErrorText(GetLastError()));
        return false;
    }
    std::wstring last;
    const int code = RunCapture(Join(v.dir, L"vmrun.exe"), L"-T ws start " + Quote(vmx) + L" nogui", {}, [&](const std::wstring& l) {
        if (!upd::Trimmed(l).empty()) last = upd::Trimmed(l);
    });
    if (code == 0) return true;
    r(Level::Error, L"vmrun start：" + (last.empty() ? std::to_wstring(code) : last));
    return false;
}

std::wstring UnlockerDir(const std::wstring& pkg) {
    const std::wstring packaged = Join(pkg, L"scripts\\unlocker");
    if (Exists(Join(packaged, L"windows\\unlock.exe"))) return packaged;
    // 构建树：<仓库>\target\vmx-launcher → <仓库>\target\unlocker（scripts\unlocker.ps1 -Build 编的）
    const std::wstring dev = Join(Parent(pkg), L"unlocker");
    if (Exists(Join(dev, L"windows\\unlock.exe"))) return dev;
    return packaged;
}

namespace {

// unlocker 要改的文件（相对 VMware 的安装目录）；老版本没有的不算。
constexpr const wchar_t* kPatched[] = {L"vmwarebase.dll", L"vmwarecui.dll", L"x64\\vmware-vmx.exe", L"x64\\vmware-vmx-debug.exe",
                                       L"x64\\vmware-vmx-stats.exe", L"Resources\\storePwd.exe", L"Resources\\unattend.txt",
                                       L"Resources\\unattend.cmd"};

// 正被别的程序占着、写不了的第一个文件；都空着时为空。
std::wstring BusyFile(const Vmware& v) {
    for (const wchar_t* name : kPatched) {
        const std::wstring path = Join(v.dir, name);
        const HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        else if (GetLastError() == ERROR_SHARING_VIOLATION) return path;
    }
    return {};
}

// 占着 path 的程序的名字（重启管理器查的）。
std::wstring Holders(const std::wstring& path) {
    DWORD session = 0;
    wchar_t key[CCH_RM_SESSION_KEY + 1]{};
    if (RmStartSession(&session, 0, key) != ERROR_SUCCESS) return {};
    std::wstring names;
    LPCWSTR file = path.c_str();
    RM_PROCESS_INFO info[16];
    UINT need = 0, n = ARRAYSIZE(info);
    DWORD reasons = 0;
    if (RmRegisterResources(session, 1, &file, 0, nullptr, 0, nullptr) == ERROR_SUCCESS &&
        RmGetList(session, &need, &n, info, &reasons) == ERROR_SUCCESS) {
        for (UINT i = 0; i < n; ++i) {
            names += (names.empty() ? L"" : Chinese() ? L"、" : L", ") + std::wstring(info[i].strAppName) + L" (" +
                     std::to_wstring(info[i].Process.dwProcessId) + L")";
        }
    }
    RmEndSession(session);
    return names;
}

// 打补丁时停掉 VMware 的服务与托盘程序（它们都加载着 vmwarebase.dll），析构时把原来开着的再开起来。unlocker 自己也停、也开，
// 但它停服务只等 3 秒，中途失败就退出、不再开回来。
class VmwarePause {
public:
    explicit VmwarePause(const Vmware& v) : vm(v), scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        for (const wchar_t* name : {L"VMwareHostd", L"VMUSBArbService", L"VMAuthdService", L"VmwareAutostartService"}) {
            const SC_HANDLE s = scm ? OpenServiceW(scm, name, SERVICE_QUERY_STATUS | SERVICE_START | SERVICE_STOP) : nullptr;
            if (!s) continue;
            SERVICE_STATUS_PROCESS st{};
            SERVICE_STATUS ignored{};
            if (Query(s, st) && st.dwCurrentState == SERVICE_RUNNING) {
                // 服务报告停了以后进程还要一会儿才退出，等的是进程。
                const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, st.dwProcessId);
                if (ControlService(s, SERVICE_CONTROL_STOP, &ignored)) {
                    if (process) WaitForSingleObject(process, 15000);
                    services.push_back(s);
                }
                if (process) CloseHandle(process);
            }
            if (services.empty() || services.back() != s) CloseServiceHandle(s);
        }
        for (const wchar_t* name : {L"vmware-tray.exe", L"vmware-shell-ext-thunker.exe"}) {
            if (KillAll(name) && _wcsicmp(name, L"vmware-tray.exe") == 0) tray = true;
        }
    }
    ~VmwarePause() {
        for (auto s = services.rbegin(); s != services.rend(); ++s) {
            SERVICE_STATUS_PROCESS st{};
            if (Query(*s, st) && st.dwCurrentState == SERVICE_STOPPED) StartServiceW(*s, 0, nullptr);
            CloseServiceHandle(*s);
        }
        if (scm) CloseServiceHandle(scm);
        if (tray && !Running(L"vmware-tray.exe")) {
            ShellExecuteW(nullptr, L"open", Join(vm.dir, L"vmware-tray.exe").c_str(), nullptr, vm.dir.c_str(), SW_SHOWNORMAL);
        }
    }
    VmwarePause(const VmwarePause&) = delete;
    VmwarePause& operator=(const VmwarePause&) = delete;

private:
    static bool Query(SC_HANDLE s, SERVICE_STATUS_PROCESS& st) {
        DWORD need = 0;
        return QueryServiceStatusEx(s, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&st), sizeof st, &need) != FALSE;
    }
    static std::vector<DWORD> Find(const wchar_t* exe) {
        std::vector<DWORD> pids;
        const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return pids;
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof pe;
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
            if (_wcsicmp(pe.szExeFile, exe) == 0) pids.push_back(pe.th32ProcessID);
        }
        CloseHandle(snap);
        return pids;
    }
    static bool Running(const wchar_t* exe) { return !Find(exe).empty(); }
    static bool KillAll(const wchar_t* exe) {
        const std::vector<DWORD> pids = Find(exe);
        for (const DWORD pid : pids) {
            const HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
            if (!process) continue;
            TerminateProcess(process, 0);
            WaitForSingleObject(process, 5000);
            CloseHandle(process);
        }
        return !pids.empty();
    }

    const Vmware& vm;
    SC_HANDLE scm;
    std::vector<SC_HANDLE> services;  // 停掉的，按停的次序
    bool tray = false;
};

// 等 unlocker 要改的文件都空出来（最多 30 秒）。VMware 的窗口关掉以后，它带起来的 COM Surrogate（dllhost.exe）还要占着
// vmwarebase.dll 几秒；刚换过的文件也可能正被杀毒软件扫描。
bool WaitFilesFree(const Vmware& v, const Reporter& r) {
    const bool zh = Chinese();
    const ULONGLONG start = GetTickCount64();
    std::wstring told;
    while (true) {
        const std::wstring busy = BusyFile(v);
        if (busy.empty()) return true;
        const std::wstring who = Holders(busy);
        const ULONGLONG waited = GetTickCount64() - start;
        if (waited >= 30000) {
            r(Level::Error, busy + (zh ? L" 一直被占用" : L" stays in use") + (who.empty() ? L"" : (zh ? L"：" : L" by ") + who));
            return false;
        }
        if (waited >= 500 && who != told) {
            r(Level::Info, (zh ? L"  等 " : L"  Waiting for ") + (who.empty() ? (zh ? L"别的程序" : L"another program") : who) +
                               (zh ? L" 放开 " : L" to release ") + busy);
            told = who;
        }
        Sleep(250);
    }
}

bool RunUnlocker(const std::wstring& pkg, const wchar_t* tool, bool wantUnlocked, const Reporter& r) {
    const bool zh = Chinese();
    const Vmware v = FindVmware();
    std::wstring err;
    const int state = UnlockState(v, err);
    if (state < 0) {
        r(Level::Error, err + (zh ? L"：先装 VMware Workstation" : L": install VMware Workstation first"));
        return false;
    }
    if ((state == 1) == wantUnlocked) {
        r(Level::Info, wantUnlocked ? (zh ? L"VMware 已解锁" : L"VMware is already unlocked")
                                    : (zh ? L"VMware 没有解锁补丁，不用还原" : L"VMware is not unlocked: nothing to restore"));
        return true;
    }
    if (!upd::IsElevated()) {
        r(Level::Error, zh ? L"要管理员权限" : L"administrator rights are needed");
        return false;
    }
    if (const std::wstring busy = VmwareBusy(); !busy.empty()) {
        r(Level::Error, busy + (zh ? L"：先关掉 VMware Workstation 与所有虚拟机（unlocker 要停 VMware 的服务、改它的文件）"
                                   : L": close VMware Workstation and all virtual machines first (unlocker stops VMware's "
                                     L"services and patches its files)"));
        return false;
    }
    const std::wstring exe = Join(Join(UnlockerDir(pkg), L"windows"), tool);
    if (!Exists(exe)) {
        r(Level::Error, (zh ? L"没有 " : L"Missing ") + exe);
        return false;
    }
    r(Level::Step, wantUnlocked ? (zh ? L"解锁 VMware 的 macOS 支持（unlocker）……" : L"Unlocking macOS support in VMware (unlocker)…")
                                : (zh ? L"还原 VMware（去掉 unlocker 的补丁）……" : L"Restoring VMware (removing the unlocker patches)…"));
    // UNLOCK_NO_DOWNLOAD：缺 winPreVista.iso、windows-x86.iso（给旧版 Windows 客体的 VMware Tools，共 126 MB）时 unlocker 会去下载，
    // macOS 用不着，不为它们等。
    int code = -1, after = state;
    {
        const VmwarePause pause(v);
        // 改到一半遇上文件又被占用时再来一次：改过的 unlock 会跳过。
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!WaitFilesFree(v, r)) return false;
            code = RunCapture(exe, L"", {L"UNLOCK_QUIET=1", L"UNLOCK_NO_DOWNLOAD=1"}, [&](const std::wstring& l) {
                if (!upd::Trimmed(l).empty() && l.find_first_not_of(L"=") != std::wstring::npos) r(Level::Info, L"  " + l);
            });
            after = UnlockState(v, err);
            if ((after == 1) == wantUnlocked && (code == 0 || !wantUnlocked)) break;
        }
    }
    if ((after == 1) != wantUnlocked) {
        r(Level::Error, std::wstring(tool) + (zh ? L" 没做成（退出码 " : L" did not finish (exit code ") + std::to_wstring(code) +
                            (zh ? L"）：看它的输出" : L"): see its output"));
        return false;
    }
    r(Level::Info, wantUnlocked ? (zh ? L"VMware 已解锁" : L"VMware is unlocked") : (zh ? L"VMware 已还原" : L"VMware is restored"));
    return true;
}

}  // namespace

bool Unlock(const std::wstring& pkg, const Reporter& r) { return RunUnlocker(pkg, L"unlock.exe", true, r); }
bool Relock(const std::wstring& pkg, const Reporter& r) { return RunUnlocker(pkg, L"relock.exe", false, r); }

// ---- CPU 核心停放 --------------------------------------------------------------------------------

namespace {

// powercfg 的 SUB_PROCESSOR、CPMINCORES、CPMINCORES1
constexpr GUID kSubProcessor = {0x54533251, 0x82be, 0x4824, {0x96, 0xc1, 0x47, 0xb6, 0x0b, 0x74, 0x0d, 0x00}};
constexpr GUID kMinCores[2] = {{0x0cc5b647, 0xc1df, 0x4637, {0x89, 0x1a, 0xde, 0xc3, 0x5c, 0x31, 0x85, 0x83}},
                               {0x0cc5b647, 0xc1df, 0x4637, {0x89, 0x1a, 0xde, 0xc3, 0x5c, 0x31, 0x85, 0x84}}};

bool ReadMinCores(DWORD out[2]) {
    GUID* scheme = nullptr;
    if (PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS || !scheme) return false;
    bool ok = true;
    for (int i = 0; i < 2; ++i) {
        if (PowerReadACValueIndex(nullptr, scheme, &kSubProcessor, &kMinCores[i], &out[i]) != ERROR_SUCCESS) ok = false;
    }
    LocalFree(scheme);
    return ok;
}

bool WriteMinCores(const DWORD v[2], std::wstring& err) {
    GUID* scheme = nullptr;
    DWORD s = PowerGetActiveScheme(nullptr, &scheme);
    if (s != ERROR_SUCCESS || !scheme) {
        err = upd::ErrorText(s);
        return false;
    }
    for (int i = 0; i < 2 && s == ERROR_SUCCESS; ++i) s = PowerWriteACValueIndex(nullptr, scheme, &kSubProcessor, &kMinCores[i], v[i]);
    if (s == ERROR_SUCCESS) s = PowerSetActiveScheme(nullptr, scheme);
    LocalFree(scheme);
    if (s != ERROR_SUCCESS) err = RegError(static_cast<LSTATUS>(s));
    return s == ERROR_SUCCESS;
}

}  // namespace

int ParkingState() {
    DWORD v[2] = {};
    if (!ReadMinCores(v)) return -1;
    return v[0] >= 100 && v[1] >= 100 ? 1 : 0;
}

bool ParkingSaved() { return !ReadReg(HKEY_LOCAL_MACHINE, kOptionsKey, L"ParkingBefore", RRF_SUBKEY_WOW6464KEY).empty(); }

bool Unpark(const Reporter& r) {
    const bool zh = Chinese();
    DWORD before[2] = {};
    if (!ReadMinCores(before)) {
        r(Level::Error, zh ? L"读不了电源计划的核心停放设置" : L"Cannot read the core parking settings of the power plan");
        return false;
    }
    if (before[0] >= 100 && before[1] >= 100) {
        r(Level::Info, zh ? L"插电时本来就不停放 CPU 核心" : L"CPU cores are already kept unparked on AC power");
        return true;
    }
    if (!ParkingSaved()) {
        HKEY k = nullptr;
        if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kOptionsKey, 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k, nullptr) == ERROR_SUCCESS) {
            WriteSz(k, L"ParkingBefore", std::to_wstring(before[0]) + L"," + std::to_wstring(before[1]));
            RegCloseKey(k);
        }
    }
    const DWORD all[2] = {100, 100};
    std::wstring err;
    if (!WriteMinCores(all, err)) {
        r(Level::Error, (zh ? L"改不了核心停放：" : L"Cannot change core parking: ") + err);
        return false;
    }
    r(Level::Info, (zh ? L"插电时不再停放 CPU 核心（原来最少 " : L"CPU cores stay unparked on AC power (was at least ") +
                       std::to_wstring(before[0]) + L"% / " + std::to_wstring(before[1]) + (zh ? L"% 不停放）" : L"% unparked)"));
    return true;
}

bool RestoreParking(const Reporter& r) {
    const bool zh = Chinese();
    const std::wstring saved = ReadReg(HKEY_LOCAL_MACHINE, kOptionsKey, L"ParkingBefore", RRF_SUBKEY_WOW6464KEY);
    if (saved.empty()) {
        r(Level::Info, zh ? L"核心停放不是本程序改的，不动" : L"Core parking was not changed by VMware-vGPU: left alone");
        return true;
    }
    DWORD v[2] = {};
    if (swscanf_s(saved.c_str(), L"%lu,%lu", &v[0], &v[1]) != 2 || v[0] > 100 || v[1] > 100) {
        r(Level::Error, (zh ? L"记下的核心停放设置不对：" : L"The saved core parking settings are invalid: ") + saved);
        return false;
    }
    std::wstring err;
    if (!WriteMinCores(v, err)) {
        r(Level::Error, (zh ? L"还原不了核心停放：" : L"Cannot restore core parking: ") + err);
        return false;
    }
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kOptionsKey, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &k) == ERROR_SUCCESS) {
        RegDeleteValueW(k, L"ParkingBefore");
        RegCloseKey(k);
    }
    r(Level::Info, (zh ? L"核心停放已还原（插电时最少 " : L"Core parking restored (at least ") + std::to_wstring(v[0]) + L"% / " +
                       std::to_wstring(v[1]) + (zh ? L"% 不停放）" : L"% unparked on AC power)"));
    return true;
}

// ---- 登记 -------------------------------------------------------------------------------------

bool SamePath(const std::wstring& a, const std::wstring& b) { return !a.empty() && Normalize(a) == Normalize(b); }

Options ReadOptions() {
    Options o;
    DWORD v = 0;
    if (ReadDword(HKEY_LOCAL_MACHINE, kOptionsKey, L"Shortcuts", v)) o.shortcuts = v != 0;
    if (ReadDword(HKEY_LOCAL_MACHINE, kOptionsKey, L"Watcher", v)) o.watcher = v != 0;
    return o;
}

std::wstring RegisteredLauncher() {
    return Unquote(ReadReg(HKEY_LOCAL_MACHINE, (std::wstring(kIfeo) + kVmxNames[0]).c_str(), L"Debugger", RRF_SUBKEY_WOW6464KEY));
}

int StopWatcher(const std::wstring& pkg) {
    std::vector<HANDLE> procs;
    for (HWND h = nullptr; (h = FindWindowExW(HWND_MESSAGE, h, kWatcherClass, nullptr)) != nullptr;) {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (!pid || pid == GetCurrentProcessId()) continue;
        const HANDLE p = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!pkg.empty()) {
            std::wstring path(32768, L'\0');
            DWORD n = static_cast<DWORD>(path.size());
            if (!p || !QueryFullProcessImageNameW(p, 0, path.data(), &n) || !Inside(path.substr(0, n), pkg)) {
                if (p) CloseHandle(p);
                continue;
            }
        }
        PostMessageW(h, WM_CLOSE, 0, 0);
        if (p) procs.push_back(p);
    }
    // 等它们退出：卸载要删它们的程序文件。
    if (!procs.empty()) WaitForMultipleObjects(static_cast<DWORD>(std::min<size_t>(procs.size(), MAXIMUM_WAIT_OBJECTS)), procs.data(), TRUE, 3000);
    for (HANDLE p : procs) CloseHandle(p);
    return static_cast<int>(procs.size());
}

bool Register(const std::wstring& pkgIn, const Options& o, const Reporter& r) {
    const bool zh = Chinese();
    const std::wstring pkg = FullPath(pkgIn);
    const std::wstring launcher = Join(pkg, L"vmx-launcher.exe");
    if (!Exists(launcher)) {
        r(Level::Error, (zh ? L"没有 " : L"Missing ") + launcher);
        return false;
    }
    bool ok = true;

    // 1. 映像劫持
    r(Level::Step, zh ? L"登记启动器（映像劫持 vmware-vmx）……" : L"Registering the launcher (image hijack of vmware-vmx)…");
    for (const wchar_t* name : kVmxNames) {
        HKEY k = nullptr;
        LSTATUS s = RegCreateKeyExW(HKEY_LOCAL_MACHINE, (std::wstring(kIfeo) + name).c_str(), 0, nullptr, 0,
                                    KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k, nullptr);
        if (s == ERROR_SUCCESS) {
            s = WriteSz(k, L"Debugger", L"\"" + launcher + L"\"");
            RegCloseKey(k);
        }
        if (s != ERROR_SUCCESS) {
            r(Level::Error, std::wstring(name) + L"：" + RegError(s));
            return false;
        }
        r(Level::Info, std::wstring(L"  ") + name + L" → " + launcher);
    }

    // 2. 选项
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kOptionsKey, 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k, nullptr) ==
        ERROR_SUCCESS) {
        WriteDword(k, L"Shortcuts", o.shortcuts ? 1 : 0);
        WriteDword(k, L"Watcher", o.watcher ? 1 : 0);
        RegCloseKey(k);
    }

    // 3. 开始菜单：先删本文件夹里旧的（换了语言或位置不留两份；这个文件夹是本项目的）。
    {
        Com com;
        const std::wstring menu = MenuDir();
        if (!menu.empty()) {
            for (const std::wstring& lnk : ListFiles(menu, L"*.lnk")) DeleteFileW(lnk.c_str());
            if (o.shortcuts) {
                r(Level::Step, zh ? L"开始菜单……" : L"Start menu…");
                upd::MakeDirs(menu);
                for (const Shortcut& s : kShortcuts) {
                    const std::wstring exe = Join(pkg, s.exe);
                    if (!Exists(exe)) continue;
                    const std::wstring lnk = Join(menu, ShortcutName(s));
                    std::wstring err;
                    if (MakeShortcut(lnk, exe, zh ? s.zhTip : s.enTip, err)) {
                        r(Level::Info, L"  " + lnk);
                    } else {
                        r(Level::Warn, lnk + L"：" + err);
                        ok = false;
                    }
                }
            } else if (IsDir(menu) && DirEmpty(menu)) {
                RemoveDirectoryW(menu.c_str());
            }
        }
    }

    // 4. 开机项
    {
        const std::wstring watcher = Join(pkg, L"new-macos-vm.exe");
        HKEY run = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kRunKey, 0, KEY_SET_VALUE | KEY_QUERY_VALUE | KEY_WOW64_64KEY, &run) == ERROR_SUCCESS) {
            if (o.watcher && Exists(watcher)) {
                WriteSz(run, kProduct, WatcherCommand(pkg));
                r(Level::Info, zh ? L"开机项：登录后在后台提醒（用 VMware 自带的向导装 macOS 时）"
                                  : L"Startup entry: a background reminder when VMware's own wizard installs macOS");
            } else {
                RegDeleteValueW(run, kProduct);
            }
            RegCloseKey(run);
        }
        // 不要提醒了：在运行的也关掉（要提醒时由界面以普通权限起它，见 vgpu_setup.cpp 的 StartWatcher）。
        if (!o.watcher && StopWatcher(L"")) r(Level::Info, zh ? L"已关掉后台提醒" : L"Stopped the background reminder");
    }

    // 5. 安装版：卸载项的版本跟着包走。
    const Installed inst = FindInstalled();
    if (inst.found && SamePath(inst.dir, pkg)) ok = WriteUninstallEntry(pkg, r) && ok;
    return ok;
}

bool Unregister(const std::wstring& pkg, const Reporter& r) {
    const bool zh = Chinese();
    bool ok = true;
    const auto ours = [&](const std::wstring& path) { return pkg.empty() || Inside(path, pkg); };
    for (const wchar_t* name : kVmxNames) {
        const std::wstring key = std::wstring(kIfeo) + name;
        HKEY k = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key.c_str(), 0, KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) {
            continue;
        }
        const std::wstring target = Unquote(ReadReg(HKEY_LOCAL_MACHINE, key.c_str(), L"Debugger", RRF_SUBKEY_WOW6464KEY));
        if (!target.empty() && upd::Lower(target).find(L"vmx-launcher.exe") != std::wstring::npos && ours(target)) {
            const LSTATUS s = RegDeleteValueW(k, L"Debugger");
            if (s == ERROR_SUCCESS) {
                r(Level::Info, (zh ? L"撤销映像劫持 " : L"Removed the image hijack of ") + std::wstring(name));
            } else {
                r(Level::Error, std::wstring(name) + L"：" + RegError(s));
                ok = false;
            }
            DWORD values = 0, subkeys = 0;
            if (RegQueryInfoKeyW(k, nullptr, nullptr, nullptr, &subkeys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr) ==
                    ERROR_SUCCESS &&
                !values && !subkeys) {
                RegCloseKey(k);
                k = nullptr;
                RegDeleteKeyExW(HKEY_LOCAL_MACHINE, key.c_str(), KEY_WOW64_64KEY, 0);
            }
        } else if (!target.empty() && pkg.empty()) {
            r(Level::Info, (zh ? L"跳过 " : L"Skipped ") + std::wstring(name) + (zh ? L"：Debugger 不是 vmx-launcher（" : L": its Debugger is not vmx-launcher (") +
                               target + (zh ? L"）" : L")"));
        }
        if (k) RegCloseKey(k);
    }
    {
        Com com;
        const std::wstring menu = MenuDir();
        if (!menu.empty() && IsDir(menu)) {
            int removed = 0;
            for (const std::wstring& lnk : ListFiles(menu, L"*.lnk")) {
                const std::wstring target = ShortcutTarget(lnk);
                if ((target.empty() || ours(target)) && DeleteFileW(lnk.c_str())) ++removed;
            }
            if (DirEmpty(menu)) RemoveDirectoryW(menu.c_str());
            if (removed) r(Level::Info, (zh ? L"删了开始菜单的 " : L"Removed ") + std::to_wstring(removed) + (zh ? L" 个快捷方式" : L" Start menu shortcuts"));
        }
    }
    {
        const std::wstring cmd = ReadReg(HKEY_LOCAL_MACHINE, kRunKey, kProduct, RRF_SUBKEY_WOW6464KEY);
        if (!cmd.empty() && ours(Unquote(cmd))) {
            HKEY run = nullptr;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kRunKey, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &run) == ERROR_SUCCESS) {
                if (RegDeleteValueW(run, kProduct) == ERROR_SUCCESS) r(Level::Info, zh ? L"删了开机项" : L"Removed the startup entry");
                RegCloseKey(run);
            }
        }
        // 在运行的提醒程序占着 new-macos-vm.exe：卸载前关掉。
        if (StopWatcher(pkg)) r(Level::Info, zh ? L"已关掉后台提醒" : L"Stopped the background reminder");
    }
    return ok;
}

bool RegistrationCurrent(const std::wstring& pkg, std::vector<std::wstring>& diffs) {
    const bool zh = Chinese();
    diffs.clear();
    const std::wstring launcher = Join(pkg, L"vmx-launcher.exe");
    for (const wchar_t* name : kVmxNames) {
        const std::wstring target = Unquote(ReadReg(HKEY_LOCAL_MACHINE, (std::wstring(kIfeo) + name).c_str(), L"Debugger", RRF_SUBKEY_WOW6464KEY));
        if (!SamePath(target, launcher)) {
            diffs.push_back((zh ? L"映像劫持 " : L"image hijack of ") + std::wstring(name) + L"：" +
                            (target.empty() ? std::wstring(zh ? L"没登记" : L"not registered") : target));
        }
    }
    const Options o = ReadOptions();
    {
        Com com;
        const std::wstring menu = MenuDir();
        std::vector<std::wstring> want;
        for (const Shortcut& s : kShortcuts) {
            const std::wstring exe = Join(pkg, s.exe);
            if (!o.shortcuts || !Exists(exe)) continue;
            const std::wstring lnk = Join(menu, ShortcutName(s));
            want.push_back(upd::Lower(lnk));
            if (!Exists(lnk) || !SamePath(ShortcutTarget(lnk), exe)) diffs.push_back((zh ? L"开始菜单：" : L"Start menu: ") + lnk);
        }
        // 不该有的：旧版有、这版没有的程序（v0.4.1 及以前的「VMware-vGPU 更新」），或另一种语言的名字。
        if (!menu.empty()) {
            for (const std::wstring& lnk : ListFiles(menu, L"*.lnk")) {
                if (std::find(want.begin(), want.end(), upd::Lower(lnk)) == want.end()) {
                    diffs.push_back((zh ? L"开始菜单多出：" : L"extra in the Start menu: ") + lnk);
                }
            }
        }
    }
    const std::wstring run = ReadReg(HKEY_LOCAL_MACHINE, kRunKey, kProduct, RRF_SUBKEY_WOW6464KEY);
    const bool wantRun = o.watcher && Exists(Join(pkg, L"new-macos-vm.exe"));
    if (wantRun ? !SamePath(Unquote(run), Join(pkg, L"new-macos-vm.exe")) : (!run.empty() && Inside(Unquote(run), pkg))) {
        diffs.push_back(zh ? L"开机项" : L"startup entry");
    }
    const Installed inst = FindInstalled();
    if (inst.found && SamePath(inst.dir, pkg)) {
        std::wstring want = upd::InstalledVersion(pkg);
        if (!want.empty() && (want[0] == L'v' || want[0] == L'V')) want.erase(0, 1);
        const std::wstring have = ReadReg(HKEY_LOCAL_MACHINE, kUninstallKey, L"DisplayVersion", RRF_SUBKEY_WOW6464KEY);
        if (!want.empty() && have != want) diffs.push_back((zh ? L"卸载项的版本：" : L"uninstall entry version: ") + have);
    }
    return diffs.empty();
}

// ---- 安装版 -----------------------------------------------------------------------------------

std::wstring DefaultInstallDir() {
    std::wstring pf = KnownFolder(FOLDERID_ProgramFilesX64);
    if (pf.empty()) pf = KnownFolder(FOLDERID_ProgramFiles);
    if (pf.empty()) pf = L"C:\\Program Files";
    return Join(pf, kProduct);
}

Installed FindInstalled() {
    Installed i;
    std::wstring dir = ReadReg(HKEY_LOCAL_MACHINE, kUninstallKey, L"InstallLocation", RRF_SUBKEY_WOW6464KEY);
    while (dir.size() > 3 && dir.back() == L'\\') dir.pop_back();
    if (dir.empty() || !IsDir(dir)) return i;
    i.found = true;
    i.dir = dir;
    i.version = upd::InstalledVersion(dir);
    if (i.version.empty()) i.version = ReadReg(HKEY_LOCAL_MACHINE, kUninstallKey, L"DisplayVersion", RRF_SUBKEY_WOW6464KEY);
    return i;
}

bool WriteUninstallEntry(const std::wstring& dir, const Reporter& r) {
    const bool zh = Chinese();
    std::wstring version = upd::InstalledVersion(dir);
    if (!version.empty() && (version[0] == L'v' || version[0] == L'V')) version.erase(0, 1);
    const std::wstring setupExe = Join(dir, L"vgpu-setup.exe");
    HKEY k = nullptr;
    LSTATUS s = RegCreateKeyExW(HKEY_LOCAL_MACHINE, kUninstallKey, 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k, nullptr);
    if (s != ERROR_SUCCESS) {
        r(Level::Error, (zh ? L"写不了卸载项：" : L"Cannot write the uninstall entry: ") + RegError(s));
        return false;
    }
    uint64_t bytes = 0;
    std::map<std::wstring, upd::Entry> m;
    std::wstring err;
    if (upd::ReadManifest(dir, m, err)) {
        for (const auto& [key, e] : m) {
            WIN32_FILE_ATTRIBUTE_DATA a{};
            if (GetFileAttributesExW(Join(dir, e.rel).c_str(), GetFileExInfoStandard, &a)) {
                bytes += (static_cast<uint64_t>(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
            }
        }
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t date[16];
    swprintf_s(date, L"%04u%02u%02u", t.wYear, t.wMonth, t.wDay);
    WriteSz(k, L"DisplayName", kProduct);
    WriteSz(k, L"DisplayVersion", version);
    WriteSz(k, L"Publisher", kProduct);
    WriteSz(k, L"InstallLocation", dir);
    WriteSz(k, L"DisplayIcon", SetupApiIcon() + L",-1");
    WriteSz(k, L"UninstallString", L"\"" + setupExe + L"\" --uninstall");
    WriteSz(k, L"QuietUninstallString", L"\"" + setupExe + L"\" --uninstall --quiet");
    WriteSz(k, L"ModifyPath", L"\"" + setupExe + L"\"");
    WriteSz(k, L"URLInfoAbout", kRepoUrl);
    WriteSz(k, L"HelpLink", std::wstring(kRepoUrl) + L"/issues");
    WriteSz(k, L"InstallDate", date);
    WriteDword(k, L"EstimatedSize", static_cast<DWORD>(bytes / 1024));
    WriteDword(k, L"NoRepair", 1);
    RegCloseKey(k);
    r(Level::Info, (zh ? L"「应用和功能」里登记了卸载项（" : L"Registered in Apps & features (") + version + (zh ? L"）" : L")"));
    return true;
}

void RemoveUninstallEntry() {
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, kUninstallKey);
    RegDeleteKeyExW(HKEY_LOCAL_MACHINE, kUninstallKey, KEY_WOW64_64KEY, 0);
}

namespace {

// 本程序退出后删掉 self，再删 dir（空了才删得掉）：隐藏的 cmd 每秒试一次，最多试一小时（卸载窗口一直开着的话）。
// 不登记重启时删：那会让别的安装程序以为系统在等重启。
void DeleteAfterExit(const std::wstring& self, const std::wstring& dir) {
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = L"\"" + Join(sys, L"cmd.exe") + L"\" /d /c for /l %i in (1,1,3600) do @(ping -n 2 127.0.0.1 >nul & del /f /q \"" + self +
                       L"\" >nul 2>&1 & if not exist \"" + self + L"\" (rd \"" + dir + L"\" >nul 2>&1 & exit))";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, sys, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

// dir 里除了 name 没有别的文件或目录。
bool OnlyHolds(const std::wstring& dir, const std::wstring& name) {
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return true;
    bool only = true;
    do {
        const std::wstring n = fd.cFileName;
        if (n != L"." && n != L".." && _wcsicmp(n.c_str(), name.c_str()) != 0) only = false;
    } while (only && FindNextFileW(h, &fd));
    FindClose(h);
    return only;
}

}  // namespace

bool RemoveFiles(const std::wstring& dir, const Reporter& r, const std::wstring& selfPath) {
    const bool zh = Chinese();
    const std::wstring self = selfPath.empty() ? SelfPath() : selfPath;
    std::wstring selfLeft;  // 本程序在要删的文件里时，它现在的名字
    std::map<std::wstring, upd::Entry> m;
    std::wstring err;
    if (!upd::ReadManifest(dir, m, err)) {
        r(Level::Error, err + (zh ? L"：不知道哪些文件是本程序的，没删文件" : L": cannot tell which files belong to VMware-vGPU, so no files were removed"));
        return false;
    }
    std::vector<std::wstring> files;
    for (const auto& [key, e] : m) files.push_back(Join(dir, e.rel));
    for (const wchar_t* f : {L"SHA256SUMS", L"guest\\SHA256SUMS", L"VERSION", L"vgpu-update.log", L"vmx-launcher.log",
                             L"reims-vmware-host.log", L"vmx-loader.log"}) {
        files.push_back(Join(dir, f));
    }
    // 更新留下的 *.vgpu-old-*、*.vgpu-new
    std::vector<std::wstring> dirs;
    std::function<void(const std::wstring&, int)> walk = [&](const std::wstring& d, int depth) {
        if (depth > 16) return;
        dirs.push_back(d);
        WIN32_FIND_DATAW fd;
        const HANDLE h = FindFirstFileW(Join(d, L"*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            const std::wstring full = Join(d, name);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) walk(full, depth + 1);
            } else if (name.find(L".vgpu-old-") != std::wstring::npos || name.find(L".vgpu-new") != std::wstring::npos) {
                files.push_back(full);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    };
    walk(dir, 0);

    int removed = 0, later = 0;
    const std::wstring stamp = Stamp();
    for (const std::wstring& f : files) {
        if (!Exists(f)) continue;
        if (SamePath(f, self)) {
            // 正在运行的本程序删不掉，但能改名：原名空出来（马上重装也不受影响），改名后的退出后删。
            const std::wstring aside = f + L".vgpu-old-" + stamp;
            selfLeft = MoveFileExW(f.c_str(), aside.c_str(), 0) ? aside : f;
            continue;
        }
        SetFileAttributesW(f.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileW(f.c_str())) {
            ++removed;
            continue;
        }
        // 在用（虚拟机开着时 vmx 映射着的 dll）：改名挪开再在重启时删，原名空出来（重启前重装也不会被删掉）。
        const std::wstring aside = f.find(L".vgpu-old-") != std::wstring::npos ? f : f + L".vgpu-old-" + stamp;
        const std::wstring& victim = (aside == f || MoveFileExW(f.c_str(), aside.c_str(), 0)) ? aside : f;
        if (MoveFileExW(victim.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT)) ++later;
        else r(Level::Warn, (zh ? L"删不掉 " : L"Cannot remove ") + f + L"：" + upd::ErrorText(GetLastError()));
    }
    // 空目录从深到浅删；还有重启才删的文件时目录也在重启时删（在那些文件之后）。
    std::sort(dirs.begin(), dirs.end(), [](const std::wstring& a, const std::wstring& b) { return a.size() > b.size(); });
    bool leftovers = false;
    for (const std::wstring& d : dirs) {
        if (RemoveDirectoryW(d.c_str())) continue;
        if (later) MoveFileExW(d.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        if (SamePath(d, dir) && !(SamePath(Parent(selfLeft), dir) && OnlyHolds(dir, selfLeft.substr(selfLeft.find_last_of(L'\\') + 1)))) {
            leftovers = true;
        }
    }
    if (!selfLeft.empty()) {
        DeleteAfterExit(selfLeft, dir);
        ++removed;
    }
    r(Level::Info, (zh ? L"删了 " : L"Removed ") + std::to_wstring(removed) + (zh ? L" 个文件" : L" files") +
                       (selfLeft.empty() ? L"" : (zh ? L"（本程序自己在退出后删）" : L" (this program itself once it exits)")));
    if (later) {
        r(Level::Warn, std::to_wstring(later) + (zh ? L" 个文件正被占用（有虚拟机开着？），重启后删除" : L" files are in use (is a virtual machine running?) and are removed when Windows restarts"));
    } else if (leftovers) {
        r(Level::Info, (zh ? L"目录里还有不属于本程序的文件，留着：" : L"The folder still has files that are not VMware-vGPU's, left in place: ") + dir);
    }
    return true;
}

void RemoveUserData(const Reporter& r) {
    const bool zh = Chinese();
    RegDeleteTreeW(HKEY_CURRENT_USER, upd::kKey);
    RegDeleteKeyW(HKEY_CURRENT_USER, upd::kKey);
    const std::wstring aumid = L"Software\\Classes\\AppUserModelId\\VMware-vGPU";
    RegDeleteTreeW(HKEY_CURRENT_USER, aumid.c_str());
    RegDeleteKeyW(HKEY_CURRENT_USER, aumid.c_str());
    const std::wstring local = KnownFolder(FOLDERID_LocalAppData);
    if (!local.empty()) upd::RemoveTree(Join(local, kProduct));
    r(Level::Info, zh ? L"删了设置（更新方式、显卡选择）" : L"Removed the settings (update policy, GPU choice)");
}

// ---- 附带的发布包 ------------------------------------------------------------------------------

namespace {

#pragma pack(push, 1)
struct Trailer {
    uint64_t offset;
    uint64_t size;
    char version[32];
    char magic[8];
};
#pragma pack(pop)
static_assert(sizeof(Trailer) == 56, "trailer layout");

bool ReadAt(HANDLE f, uint64_t at, void* buf, DWORD n) {
    LARGE_INTEGER p;
    p.QuadPart = static_cast<LONGLONG>(at);
    DWORD got = 0;
    return SetFilePointerEx(f, p, nullptr, FILE_BEGIN) && ReadFile(f, buf, n, &got, nullptr) && got == n;
}

bool FindTrailer(HANDLE f, Trailer& t) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(f, &size) || size.QuadPart < static_cast<LONGLONG>(sizeof t) + 64) return false;
    if (!ReadAt(f, static_cast<uint64_t>(size.QuadPart) - sizeof t, &t, sizeof t)) return false;
    if (memcmp(t.magic, kMagic, sizeof kMagic) != 0) return false;
    return t.offset != 0 && t.size != 0 && t.offset + t.size + sizeof t == static_cast<uint64_t>(size.QuadPart);
}

uint16_t U16(const unsigned char* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t U32(const unsigned char* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24); }

// zip 的中央目录：文件名（'/' 分隔）。
bool ZipNames(HANDLE f, uint64_t zipAt, uint64_t zipSize, std::vector<std::string>& names) {
    const DWORD tailLen = static_cast<DWORD>(std::min<uint64_t>(zipSize, 65557));
    std::vector<unsigned char> tail(tailLen);
    if (!ReadAt(f, zipAt + zipSize - tailLen, tail.data(), tailLen)) return false;
    size_t eocd = std::string::npos;
    for (size_t i = tailLen >= 22 ? tailLen - 22 : 0;; --i) {
        if (U32(&tail[i]) == 0x06054b50) {
            eocd = i;
            break;
        }
        if (i == 0) break;
    }
    if (eocd == std::string::npos) return false;
    const uint32_t cdSize = U32(&tail[eocd + 12]), cdOff = U32(&tail[eocd + 16]);
    if (cdSize > (16u << 20) || static_cast<uint64_t>(cdOff) + cdSize > zipSize) return false;
    std::vector<unsigned char> cd(cdSize);
    if (cdSize && !ReadAt(f, zipAt + cdOff, cd.data(), cdSize)) return false;
    for (size_t i = 0; i + 46 <= cd.size();) {
        if (U32(&cd[i]) != 0x02014b50) return false;
        const size_t nameLen = U16(&cd[i + 28]), extra = U16(&cd[i + 30]), comment = U16(&cd[i + 32]);
        if (i + 46 + nameLen > cd.size()) return false;
        names.emplace_back(reinterpret_cast<const char*>(&cd[i + 46]), nameLen);
        i += 46 + nameLen + extra + comment;
    }
    return true;
}

}  // namespace

bool PayloadInfo::Has(const wchar_t* rel) const {
    const std::wstring want = upd::Lower(rel);
    return std::find(names.begin(), names.end(), want) != names.end();
}

PayloadInfo ReadPayload(const std::wstring& exe) {
    PayloadInfo info;
    const HANDLE f = CreateFileW(exe.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return info;
    Trailer t{};
    std::vector<std::string> raw;
    if (FindTrailer(f, t) && ZipNames(f, t.offset, t.size, raw)) {
        info.version = upd::Widen(std::string(t.version, strnlen(t.version, sizeof t.version)));
        // 包有一层顶层目录（VMware-vGPU-<标签>-windows-x64/）时去掉它。
        std::string prefix;
        if (!raw.empty()) {
            const size_t slash = raw[0].find('/');
            if (slash != std::string::npos) prefix = raw[0].substr(0, slash + 1);
            for (const std::string& n : raw) {
                if (n.compare(0, prefix.size(), prefix) != 0) {
                    prefix.clear();
                    break;
                }
            }
        }
        for (const std::string& n : raw) {
            if (n.empty() || n.back() == '/') continue;
            std::wstring w = upd::Lower(upd::Widen(n.substr(prefix.size())));
            std::replace(w.begin(), w.end(), L'/', L'\\');
            info.names.push_back(w);
        }
        info.ok = !info.names.empty();
    }
    CloseHandle(f);
    return info;
}

bool HasPayload() {
    const HANDLE f = CreateFileW(SelfPath().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    Trailer t{};
    const bool ok = FindTrailer(f, t);
    CloseHandle(f);
    return ok;
}

bool ExtractPayload(const std::wstring& exe, const std::wstring& work, std::wstring& top, std::wstring& version, std::wstring& err) {
    const bool zh = Chinese();
    const HANDLE f = CreateFileW(exe.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        err = exe + L"：" + upd::ErrorText(GetLastError());
        return false;
    }
    Trailer t{};
    if (!FindTrailer(f, t)) {
        CloseHandle(f);
        err = zh ? L"本程序没有附带安装包（只有 setup.exe 带着）" : L"This program carries no package (only setup.exe does)";
        return false;
    }
    upd::RemoveTree(work);
    if (!upd::MakeDirs(work)) {
        CloseHandle(f);
        err = (zh ? L"建不了 " : L"Cannot create ") + work + L"：" + upd::ErrorText(GetLastError());
        return false;
    }
    const std::wstring zip = Join(work, L"package.zip");
    const HANDLE out = CreateFileW(zip.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    bool ok = out != INVALID_HANDLE_VALUE;
    if (!ok) err = (zh ? L"写不了 " : L"Cannot write ") + zip + L"：" + upd::ErrorText(GetLastError());
    LARGE_INTEGER at;
    at.QuadPart = static_cast<LONGLONG>(t.offset);
    if (ok && !SetFilePointerEx(f, at, nullptr, FILE_BEGIN)) ok = false;
    std::vector<char> buf(1 << 20);
    for (uint64_t left = t.size; ok && left;) {
        DWORD got = 0, wrote = 0;
        const DWORD want = static_cast<DWORD>(std::min<uint64_t>(left, buf.size()));
        if (!ReadFile(f, buf.data(), want, &got, nullptr) || got != want || !WriteFile(out, buf.data(), got, &wrote, nullptr) || wrote != got) {
            err = (zh ? L"解出安装包失败：" : L"Extracting the package failed: ") + upd::ErrorText(GetLastError());
            ok = false;
        }
        left -= got;
    }
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    CloseHandle(f);
    if (!ok) return false;
    if (!upd::Extract(zip, Join(work, L"x"), top, err)) return false;
    DeleteFileW(zip.c_str());
    if (!upd::VerifyTree(top, err)) return false;
    version = upd::InstalledVersion(top);
    return true;
}

bool MakeSetup(const std::wstring& stub, const std::wstring& zip, const std::wstring& version, const std::wstring& out, std::wstring& err) {
    const std::string v = upd::Narrow(version);
    if (v.empty() || v.size() >= 32) {
        err = L"version: " + version;
        return false;
    }
    if (!CopyFileW(stub.c_str(), out.c_str(), FALSE)) {
        err = out + L"：" + upd::ErrorText(GetLastError());
        return false;
    }
    const HANDLE o = CreateFileW(out.c_str(), FILE_APPEND_DATA, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    const HANDLE z = CreateFileW(zip.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    LARGE_INTEGER stubSize{}, zipSize{};
    bool ok = o != INVALID_HANDLE_VALUE && z != INVALID_HANDLE_VALUE && GetFileSizeEx(o, &stubSize) && GetFileSizeEx(z, &zipSize);
    if (!ok) err = upd::ErrorText(GetLastError());
    std::vector<char> buf(1 << 20);
    while (ok) {
        DWORD got = 0, wrote = 0;
        if (!ReadFile(z, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) ok = false;
        if (!got) break;
        if (ok && (!WriteFile(o, buf.data(), got, &wrote, nullptr) || wrote != got)) ok = false;
        if (!ok) err = upd::ErrorText(GetLastError());
    }
    if (ok) {
        Trailer t{};
        t.offset = static_cast<uint64_t>(stubSize.QuadPart);
        t.size = static_cast<uint64_t>(zipSize.QuadPart);
        memcpy(t.version, v.data(), v.size());
        memcpy(t.magic, kMagic, sizeof kMagic);
        DWORD wrote = 0;
        ok = WriteFile(o, &t, sizeof t, &wrote, nullptr) && wrote == sizeof t;
        if (!ok) err = upd::ErrorText(GetLastError());
    }
    if (o != INVALID_HANDLE_VALUE) CloseHandle(o);
    if (z != INVALID_HANDLE_VALUE) CloseHandle(z);
    if (!ok) DeleteFileW(out.c_str());
    return ok;
}

bool InstallFiles(const std::wstring& dir, const Reporter& r, const upd::Progress* p) {
    const bool zh = Chinese();
    const std::wstring work = TempWork(L"install");
    std::wstring top, version, err;
    r(Level::Step, zh ? L"解开并核对安装包……" : L"Extracting and verifying the package…");
    if (!ExtractPayload(SelfPath(), work, top, version, err)) {
        r(Level::Error, err);
        upd::RemoveTree(work);
        return false;
    }
    const std::wstring before = upd::InstalledVersion(dir);
    r(Level::Step, before.empty() ? (zh ? L"安装 " : L"Installing ") + version + (zh ? L" 到 " : L" to ") + dir
                                  : (zh ? L"把 " : L"Replacing ") + before + (zh ? L" 换成 " : L" with ") + version + (zh ? L"（" : L" (") + dir +
                                        (zh ? L"）" : L")"));
    if (!upd::MakeDirs(dir)) {
        r(Level::Error, (zh ? L"建不了 " : L"Cannot create ") + dir + L"：" + upd::ErrorText(GetLastError()));
        upd::RemoveTree(work);
        return false;
    }
    upd::ApplyResult res;
    const bool ok = upd::Apply(top, dir, res, p, err);
    upd::RemoveTree(work);
    if (!ok) {
        r(Level::Error, err);
        return false;
    }
    r(Level::Info, zh ? L"  新增 " + std::to_wstring(res.added) + L"、替换 " + std::to_wstring(res.replaced) + L"、移除 " +
                            std::to_wstring(res.removed) + L"、未变 " + std::to_wstring(res.unchanged) + L" 个文件"
                      : L"  " + std::to_wstring(res.added) + L" added, " + std::to_wstring(res.replaced) + L" replaced, " +
                            std::to_wstring(res.removed) + L" removed, " + std::to_wstring(res.unchanged) + L" unchanged");
    if (res.guestChanged && !before.empty()) {
        r(Level::Info, zh ? L"  macOS 的驱动也变了：本项目装的虚拟机下次开机前会自动重做引导盘"
                          : L"  The macOS drivers changed too: virtual machines installed by this project get a new boot disk "
                            L"before they next start");
    }
    return true;
}

}  // namespace setup
