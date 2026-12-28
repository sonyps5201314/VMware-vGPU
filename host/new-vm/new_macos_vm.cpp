// new_macos_vm.cpp：新建 macOS 虚拟机向导（开始菜单的「VMware-vGPU 新建 macOS 虚拟机」）与它的后台提醒。
//
// 向导依次问：macOS 从哪儿来（从 Apple 下载、下载工具下好的 InstallAssistant.pkg、已有的离线安装盘，或接着装一台
// 没装完的虚拟机）、虚拟机的设置、macOS 账户；然后运行包里的 scripts\install-macos-vm.ps1——命令行用的同一个脚本，
// 由 Windows 自带的 PowerShell 5.1 运行。向导只拼参数、显示进度：脚本的输出逐行进日志框，另存一份到
// %LOCALAPPDATA%\VMware-vGPU\logs；环境变量 VGPU_PROGRESS=1 时脚本另打 "##vgpu stage <段>"、
// "##vgpu percent <百分比> <说明>"、"##vgpu error <原因>" 的标记行，向导据此显示第几步、进度与失败的原因。
// 密码经标准输入交给脚本（-PasswordStdin），不上命令行、不落盘。
//
// --watch（开机项，安装时可选，见 setup_core.h）：常驻后台。VMware 的「新建虚拟机向导」认出安装镜像里的 macOS 时
// 显示「已检测到 macOS 26。」这样一行字：提醒程序跟着 vmware.exe 的窗口文字的变化（WinEvent 的显示、改名事件，
// 另每 1.5 秒看一眼前台的 VMware 窗口），见到它就提示那样建的虚拟机没有显卡加速，可以改用本向导。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <functional>
#include <initializer_list>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../setup/setup_core.h"
#include "../setup/wizard_ui.h"
#include "../vgpu-update/json.h"
#include "../vgpu-update/update_core.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace {

using wui::Checked;
using wui::Item;
using wui::SetChecked;
using wui::WindowText;

constexpr wchar_t kClass[] = L"VMwareVgpuNewVm";
constexpr wchar_t kFakeClass[] = L"VMwareVgpuFakeWizard";
constexpr wchar_t kNoRemind[] = L"WatchVmwareWizard";  // HKCU\Software\VMware-vGPU：提醒框里点了「不再提醒」时为 "0"
constexpr int kMinMemoryMB = 8192;
constexpr double kGB = 1e9;

bool zh = false;
const wchar_t* Z(const wchar_t* c, const wchar_t* e) { return zh ? c : e; }

// ---------------------------------------------------------------------------------------------
// 小工具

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

std::wstring Num(long long v) { return std::to_wstring(v); }

std::wstring Gb(double bytes) {
    wchar_t b[32];
    swprintf_s(b, L"%.1f GB", bytes / kGB);
    return b;
}

std::wstring Elapsed(ULONGLONG ms) {
    const ULONGLONG s = ms / 1000;
    wchar_t b[32];
    if (s >= 3600) swprintf_s(b, L"%llu:%02llu:%02llu", s / 3600, s / 60 % 60, s % 60);
    else swprintf_s(b, L"%llu:%02llu", s / 60, s % 60);
    return b;
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    wchar_t* p = nullptr;
    std::wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) s = p;
    if (p) CoTaskMemFree(p);
    return s;
}

std::wstring SystemExe(const wchar_t* rel) {
    wchar_t sys[MAX_PATH];
    const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    return upd::Join(n && n < MAX_PATH ? std::wstring(sys) : std::wstring(L"C:\\Windows\\System32"), rel);
}

bool FullPathOk(const std::wstring& p) {
    return (p.size() >= 3 && iswalpha(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/')) || p.rfind(L"\\\\", 0) == 0;
}

bool DirEmptyOrMissing(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(upd::Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return true;
    bool empty = true;
    do {
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) empty = false;
    } while (empty && FindNextFileW(h, &fd));
    FindClose(h);
    return empty;
}

// 目录里的第一个 .vmx（没有为空）
std::wstring FindVmx(const std::wstring& dir) {
    if (dir.empty()) return {};
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(upd::Join(dir, L"*.vmx").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring found;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) found = upd::Join(dir, fd.cFileName);
    } while (found.empty() && FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

std::vector<std::wstring> ReadLines(const std::wstring& path) {
    std::string bytes;
    std::vector<std::wstring> out;
    if (!upd::ReadFileBytes(path, bytes)) return out;
    if (bytes.size() >= 3 && bytes.compare(0, 3, "\xEF\xBB\xBF") == 0) bytes.erase(0, 3);
    const std::wstring text = upd::Widen(bytes);
    size_t at = 0;
    while (at <= text.size()) {
        size_t end = text.find(L'\n', at);
        if (end == std::wstring::npos) end = text.size();
        std::wstring line = text.substr(at, end - at);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        out.push_back(line);
        at = end + 1;
    }
    return out;
}

// vmx、preferences.ini 这类 `键 = "值"` 的文件里取一个值（键不分大小写）
std::wstring ReadKeyValue(const std::wstring& path, const wchar_t* key) {
    for (const std::wstring& raw : ReadLines(path)) {
        const std::wstring line = upd::Trimmed(raw);
        const size_t eq = line.find(L'=');
        if (eq == std::wstring::npos || _wcsicmp(upd::Trimmed(line.substr(0, eq)).c_str(), key) != 0) continue;
        std::wstring v = upd::Trimmed(line.substr(eq + 1));
        if (v.size() >= 2 && v.front() == L'"' && v.back() == L'"') v = v.substr(1, v.size() - 2);
        return v;
    }
    return {};
}

// 剩余空间（字节）：目录还不存在时看它最近的已有上级。
double FreeBytes(std::wstring dir) {
    for (int i = 0; i < 64 && !dir.empty(); ++i) {
        ULARGE_INTEGER avail{};
        if (upd::IsDir(dir) && GetDiskFreeSpaceExW(dir.c_str(), &avail, nullptr, nullptr)) return static_cast<double>(avail.QuadPart);
        const std::wstring up = upd::Parent(dir);
        if (up == dir) break;
        dir = up;
    }
    return -1;
}

// 目录（或它最近的已有上级）是否在 Windows 所在的卷上。
bool OnSystemDrive(std::wstring dir) {
    wchar_t win[MAX_PATH]{}, sys[MAX_PATH]{}, vol[MAX_PATH]{};
    if (!GetWindowsDirectoryW(win, MAX_PATH) || !GetVolumePathNameW(win, sys, MAX_PATH)) return false;
    for (int i = 0; i < 64 && !dir.empty(); ++i) {
        if (upd::IsDir(dir)) return GetVolumePathNameW(dir.c_str(), vol, MAX_PATH) && _wcsicmp(vol, sys) == 0;
        const std::wstring up = upd::Parent(dir);
        if (up == dir) break;
        dir = up;
    }
    return false;
}

// 控制台输出（--self-test）
HANDLE ConsoleOut() {
    static HANDLE h = [] {
        HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
        if (!out || out == INVALID_HANDLE_VALUE) {
            AttachConsole(ATTACH_PARENT_PROCESS);
            out = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        }
        return out;
    }();
    return h;
}

void Out(const std::wstring& line) {
    const HANDLE h = ConsoleOut();
    if (!h || h == INVALID_HANDLE_VALUE) return;
    const std::wstring s = line + L"\r\n";
    DWORD mode = 0, n = 0;
    if (GetConsoleMode(h, &mode)) {
        WriteConsoleW(h, s.c_str(), static_cast<DWORD>(s.size()), &n, nullptr);
    } else {
        const std::string u = upd::Narrow(s);
        WriteFile(h, u.data(), static_cast<DWORD>(u.size()), &n, nullptr);
    }
}

// ---------------------------------------------------------------------------------------------
// 包里的程序与脚本

// 发布包：<包>\scripts\；构建树（target\vmx-launcher）：仓库的 scripts\。
std::wstring ScriptsDir() {
    const std::wstring self = upd::SelfDir();
    const std::wstring packaged = upd::Join(self, L"scripts");
    if (upd::Exists(upd::Join(packaged, L"install-macos-vm.ps1"))) return packaged;
    const std::wstring dev = upd::Join(upd::Parent(upd::Parent(self)), L"scripts");
    return upd::Exists(upd::Join(dev, L"install-macos-vm.ps1")) ? dev : packaged;
}

std::wstring ReimsUtilExe() {
    const std::wstring packaged = upd::Join(ScriptsDir(), L"reims-util.exe");
    if (upd::Exists(packaged)) return packaged;
    const std::wstring dev = upd::Join(upd::Parent(upd::SelfDir()), L"reims-util\\release\\reims-util.exe");
    return upd::Exists(dev) ? dev : packaged;
}

std::wstring SetupExe() { return upd::Join(upd::SelfDir(), L"vgpu-setup.exe"); }
std::wstring PowerShellExe() { return SystemExe(L"WindowsPowerShell\\v1.0\\powershell.exe"); }

std::wstring DefaultInstallerDir() { return upd::Join(KnownFolder(FOLDERID_LocalAppData), L"VMware-vGPU\\installers"); }

// VMware 的「虚拟机的默认位置」（编辑 > 首选项 > 工作区），没设过时同 VMware：文档\Virtual Machines。
std::wstring DefaultVmFolder() {
    const std::wstring pref = ReadKeyValue(upd::Join(KnownFolder(FOLDERID_RoamingAppData), L"VMware\\preferences.ini"), L"prefvmx.defaultVMPath");
    if (FullPathOk(pref)) return pref;
    return upd::Join(KnownFolder(FOLDERID_Documents), L"Virtual Machines");
}

// ---------------------------------------------------------------------------------------------
// 可装的 macOS：reims-util --json offline-installer list 的最后一行 {"event":"done","result":[…]}（新的在前），
// 出错是 {"event":"error","message":…}。

struct Release {
    std::wstring product, title, version, build, posted, url;
    double size = 0;
    int Major() const { return _wtoi(version.c_str()); }
    std::wstring VmName() const { return title + L" " + version; }  // macOS Tahoe 26.7.5
    std::wstring Label() const { return title + L" " + version + L"（" + build + L"，" + posted + L"，" + Gb(size) + L"）"; }
};

// 是结果（done）或错误（error）的一行返回 true。
bool ParseListLine(const std::wstring& line, std::vector<Release>& out, std::wstring& error) {
    const std::string utf8 = upd::Narrow(line);
    json::Value v;
    json::Parser parser(utf8);
    if (!parser.Parse(v) || v.type != json::Value::Type::Object) return false;
    const std::wstring ev = v.Str(L"event");
    if (ev == L"error") {
        error = v.Str(L"message");
        if (error.empty()) error = L"reims-util";
        return true;
    }
    if (ev != L"done") return false;
    const json::Value* r = v.Get(L"result");
    if (!r || r->type != json::Value::Type::Array) {
        error = L"reims-util: no result";
        return true;
    }
    for (const json::Value& e : r->a) {
        Release x;
        x.product = e.Str(L"product");
        x.title = e.Str(L"title");
        x.version = e.Str(L"version");
        x.build = e.Str(L"build");
        x.posted = e.Str(L"posted");
        x.url = e.Str(L"url");
        x.size = e.Num(L"size");
        if (!x.build.empty() && !x.version.empty() && !x.url.empty()) out.push_back(x);
    }
    return true;
}

// macOS 的 build 号：25G342、24H350、20G1443、22A5266r
bool LooksLikeBuild(const std::wstring& t) {
    if (t.size() < 4 || t.size() > 9 || !iswdigit(t[0]) || !iswdigit(t[1]) || !(t[2] >= L'A' && t[2] <= L'Z')) return false;
    size_t i = 3;
    while (i < t.size() && iswdigit(t[i])) ++i;
    return i > 3 && (i == t.size() || (i + 1 == t.size() && t[i] >= L'a' && t[i] <= L'z'));
}

// 离线安装盘的文件名做虚拟机的名称：macOS-Tahoe-26.7.3-25G342-offline-installer.img、Tahoe-26.7.3-25G342.img
// → macOS Tahoe 26.7.3
std::wstring NameFromImage(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    std::wstring leaf = slash == std::wstring::npos ? path : path.substr(slash + 1);
    const size_t dot = leaf.rfind(L'.');
    if (dot != std::wstring::npos) leaf.erase(dot);
    const std::wstring tail = L"-offline-installer";
    if (leaf.size() > tail.size() && _wcsicmp(leaf.c_str() + leaf.size() - tail.size(), tail.c_str()) == 0) leaf.erase(leaf.size() - tail.size());
    const size_t last = leaf.rfind(L'-');
    if (last != std::wstring::npos && LooksLikeBuild(leaf.substr(last + 1))) leaf.erase(last);
    std::replace(leaf.begin(), leaf.end(), L'-', L' ');
    std::replace(leaf.begin(), leaf.end(), L'_', L' ');
    leaf = upd::Trimmed(leaf);
    if (leaf.empty()) return L"macOS";
    if (_wcsnicmp(leaf.c_str(), L"macos", 5) != 0 && _wcsnicmp(leaf.c_str(), L"os x", 4) != 0) leaf = L"macOS " + leaf;
    return leaf;
}

// 安装盘目录里已有的这个 build 的盘（reims-util 的文件名以 -<build>-offline-installer.img 结尾）
std::wstring ExistingImage(const std::wstring& dir, const std::wstring& build) {
    if (dir.empty() || build.empty()) return {};
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(upd::Join(dir, L"*-" + build + L"-offline-installer.img").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    FindClose(h);
    return upd::Join(dir, fd.cFileName);
}

// 上回没下完、留在安装盘目录里的这个 build 的盘（<盘名>.part）已在盘上占的字节：reims-util 一开始就把它设成整个盘的大小，
// 接着下不再要这么多空间。
double PartialImageBytes(const std::wstring& dir, const std::wstring& build) {
    if (dir.empty() || build.empty()) return 0;
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(upd::Join(dir, L"*-" + build + L"-offline-installer.img.part").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    double bytes = 0;
    do {
        DWORD high = 0;
        const DWORD low = GetCompressedFileSizeW(upd::Join(dir, fd.cFileName).c_str(), &high);
        if (low != INVALID_FILE_SIZE || GetLastError() == NO_ERROR) bytes += static_cast<double>((static_cast<ULONGLONG>(high) << 32) | low);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return bytes;
}

// ---------------------------------------------------------------------------------------------
// 输入的规则（与 install-macos-vm.ps1 的一致）

bool ValidUser(const std::wstring& u) {
    if (u.empty() || u.size() > 32) return false;
    if (!((u[0] >= L'a' && u[0] <= L'z') || u[0] == L'_')) return false;
    return std::all_of(u.begin(), u.end(), [](wchar_t c) {
        return (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'_' || c == L'.' || c == L'-';
    });
}

bool PrintableAscii(const std::wstring& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](wchar_t c) { return c >= 0x20 && c <= 0x7e; });
}

// OpenCore 的 prev-lang:kbd，如 zh-Hans:252、en-US:0
bool ValidLanguage(const std::wstring& s) {
    const size_t colon = s.find(L':');
    if (colon == std::wstring::npos || colon < 2 || colon + 1 >= s.size()) return false;
    const bool lang = std::all_of(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(colon), [](wchar_t c) {
        return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || c == L'-' || c == L'_';
    });
    return lang && iswalpha(s[0]) && std::all_of(s.begin() + static_cast<std::ptrdiff_t>(colon) + 1, s.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}

bool ParseInt(const std::wstring& s, int lo, int hi, int& out) {
    const std::wstring t = upd::Trimmed(s);
    if (t.empty() || t.size() > 9 || !std::all_of(t.begin(), t.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; })) return false;
    out = _wtoi(t.c_str());
    return out >= lo && out <= hi;
}

bool BadFileName(const std::wstring& n) {
    return n.empty() || n.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos || n.back() == L'.' || n.back() == L' ' ||
           std::any_of(n.begin(), n.end(), [](wchar_t c) { return c < 0x20; });
}

// Windows 的用户名改成 macOS 的账户名（小写字母、数字、_ . -，字母或 _ 开头）
std::wstring SuggestUser(const std::wstring& win) {
    std::wstring u;
    for (wchar_t c : upd::Lower(win)) {
        if ((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'_' || c == L'.' || c == L'-') u += c;
        else if (c == L' ') u += L'_';
    }
    if (u.size() > 32) u.resize(32);
    return ValidUser(u) ? u : std::wstring(L"user");
}

// ---------------------------------------------------------------------------------------------
// 一次安装：选好的参数 → install-macos-vm.ps1 的命令行

enum class Source { Download, Package, Image, Continue };
enum class From { Install, Stage, Finish };  // 接着装：-Resume、-Stage、-Finish

struct Plan {
    Source source = Source::Download;
    From from = From::Install;
    std::wstring build, package, image, installerDir;
    int connections = 8;
    std::wstring vmDir, name;
    int memory = kMinMemoryMB, cores = 8, disk = 128;
    std::wstring language;
    bool gui = true, keepSerial = false;
    int vnc = 5971;
    bool account = true, autoLogin = true;
    std::wstring user, full, password;
};

std::wstring ScriptArgs(const Plan& p) {
    std::vector<std::wstring> a = {L"-Path", p.vmDir};
    const auto add = [&a](std::initializer_list<std::wstring> v) { a.insert(a.end(), v.begin(), v.end()); };
    switch (p.source) {
        case Source::Download: add({L"-Version", p.build, L"-InstallerDir", p.installerDir, L"-Connections", Num(p.connections)}); break;
        case Source::Package: add({L"-Version", p.build, L"-Package", p.package, L"-InstallerDir", p.installerDir}); break;
        case Source::Image: add({L"-Installer", p.image}); break;
        case Source::Continue: add({p.from == From::Install ? L"-Resume" : p.from == From::Stage ? L"-Stage" : L"-Finish"}); break;
    }
    if (p.source != Source::Continue) add({L"-Name", p.name, L"-MemoryMB", Num(p.memory), L"-Cores", Num(p.cores), L"-DiskGB", Num(p.disk)});
    if (!p.language.empty()) add({L"-Language", p.language});
    add({L"-VncPort", Num(p.vnc)});
    if (!p.gui) add({L"-NoGui"});
    if (p.keepSerial) add({L"-KeepSerial"});
    if (p.account) {
        add({L"-UserName", p.user, L"-FullName", p.full, L"-PasswordStdin"});
        if (p.autoLogin) add({L"-AutoLogin"});
    }
    std::wstring s;
    for (const std::wstring& x : a) s += (s.empty() ? L"" : L" ") + setup::Quote(x);
    return s;
}

// 这次会经过的段（脚本的 ##vgpu stage 依次报这些，最后报 done）
std::vector<std::wstring> StagesOf(const Plan& p) {
    std::vector<std::wstring> s;
    if (p.source == Source::Download || p.source == Source::Package) s.push_back(L"download");
    if (p.source != Source::Continue) s.push_back(L"create");
    const From from = p.source == Source::Continue ? p.from : From::Install;
    if (from == From::Install) s.push_back(L"install");
    if (from == From::Finish) {
        s.push_back(L"finish");
    } else if (p.account) {
        for (const wchar_t* k : {L"stage", L"firstboot", L"finish"}) s.push_back(k);
    }
    return s;
}

std::wstring StageText(const std::wstring& key) {
    if (key == L"download") return Z(L"下载 macOS，做离线安装盘", L"Downloading macOS and making the offline installer");
    if (key == L"create") return Z(L"建虚拟机", L"Creating the virtual machine");
    if (key == L"install") return Z(L"安装 macOS（约半小时到一小时）", L"Installing macOS (half an hour to an hour)");
    if (key == L"stage") return Z(L"放首次开机的配置", L"Preparing the first start");
    if (key == L"firstboot") return Z(L"首次开机：建账户、跳过设置助理", L"First start: creating the account and skipping Setup Assistant");
    if (key == L"finish") return Z(L"收尾：卸下安装盘、核对显卡加速与声卡", L"Finishing: removing the installer, checking GPU acceleration and sound");
    if (key == L"done") return Z(L"完成", L"Done");
    return key;
}

// 失败或停止后从哪儿接着做：按最后开始的那一段。做不了时返回 false，why 说明原因。
bool RetryPlan(Plan& p, const std::wstring& lastStage, std::wstring& why) {
    if (lastStage.empty() || lastStage == L"download") return true;  // 下了一半的安装盘接着下
    if (lastStage == L"create") {
        if (!FindVmx(p.vmDir).empty()) {
            p.source = Source::Continue;
            p.from = From::Install;
            return true;
        }
        if (DirEmptyOrMissing(p.vmDir)) return true;
        why = Fill(Z(L"{} 里留着没建完的文件：删掉这个目录（或换个名称）再新建。", L"{} holds files of an unfinished virtual machine: delete the folder (or pick another name) and start again."),
                   {p.vmDir});
        return false;
    }
    p.source = Source::Continue;
    if (lastStage == L"install") {
        p.from = From::Install;
    } else if (lastStage == L"stage" || lastStage == L"firstboot") {
        p.from = From::Stage;
    } else if (lastStage == L"finish") {
        p.from = From::Finish;
    } else {
        why = Z(L"已经装完了。", L"The installation already finished.");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// 运行子进程：标准输出与标准错误合在一起逐行交出来；放进 job，取消时连它起的程序一起结束。

// 本进程的环境加上 add（"名=值"；"名=" 是去掉这个变量），按名字排好（CreateProcess 要求）。
std::wstring EnvBlock(const std::vector<std::wstring>& add) {
    std::vector<std::wstring> vars;
    if (const LPWCH env = GetEnvironmentStringsW()) {
        for (LPWCH p = env; *p; p += wcslen(p) + 1) vars.emplace_back(p);
        FreeEnvironmentStringsW(env);
    }
    for (const std::wstring& kv : add) {
        const std::wstring name = kv.substr(0, kv.find(L'=') + 1);
        vars.erase(std::remove_if(vars.begin(), vars.end(), [&](const std::wstring& v) { return _wcsnicmp(v.c_str(), name.c_str(), name.size()) == 0; }),
                   vars.end());
        if (kv.size() > name.size()) vars.push_back(kv);
    }
    std::sort(vars.begin(), vars.end(), [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    std::wstring block;
    for (const std::wstring& v : vars) {
        block += v;
        block += L'\0';
    }
    block += L'\0';
    return block;
}

// 返回退出码；起不来返回 -1（line 收到原因）。input 写进标准输入后关上（空：标准输入是 NUL）。
int RunChild(const std::wstring& exe, const std::wstring& args, const std::wstring& dir, const std::vector<std::wstring>& env,
             const std::string& input, HANDLE job, const std::function<void(const std::wstring&)>& line) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE outRead = nullptr, outWrite = nullptr, inRead = nullptr, inWrite = nullptr;
    if (!CreatePipe(&outRead, &outWrite, &sa, 0)) {
        line(exe + L"：" + upd::ErrorText(GetLastError()));
        return -1;
    }
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
    if (!input.empty() && CreatePipe(&inRead, &inWrite, &sa, 0)) {
        SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
    } else {
        inRead = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    }
    // 只让子进程继承这两个句柄（向导里同时可能还有别的管道）。
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> attrBuf(size);
    const auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    HANDLE inherit[2] = {inRead, outWrite};
    const bool listOk = InitializeProcThreadAttributeList(attrs, 1, 0, &size) &&
                        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = inRead;
    si.StartupInfo.hStdOutput = outWrite;
    si.StartupInfo.hStdError = outWrite;
    si.lpAttributeList = listOk ? attrs : nullptr;
    std::wstring block = env.empty() ? std::wstring() : EnvBlock(env);
    std::wstring cmd = setup::Quote(exe) + (args.empty() ? L"" : L" " + args);
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | (listOk ? EXTENDED_STARTUPINFO_PRESENT : 0),
                                        block.empty() ? nullptr : block.data(), dir.empty() ? nullptr : dir.c_str(), &si.StartupInfo, &pi);
    const DWORD startErr = GetLastError();
    if (listOk) DeleteProcThreadAttributeList(attrs);
    CloseHandle(outWrite);
    if (inRead && inRead != INVALID_HANDLE_VALUE) CloseHandle(inRead);
    if (!started) {
        CloseHandle(outRead);
        if (inWrite) CloseHandle(inWrite);
        line(exe + L"：" + upd::ErrorText(startErr));
        return -1;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    if (inWrite) {
        DWORD n = 0;
        WriteFile(inWrite, input.data(), static_cast<DWORD>(input.size()), &n, nullptr);
        CloseHandle(inWrite);
    }

    // 读到子进程退出为止：它起的常驻程序（vmrun 开机时可能起 VMware 的窗口）会继承管道，不能等管道关。
    std::string pending;
    const auto flush = [&](bool all) {
        size_t pos;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string one = pending.substr(0, pos);
            pending.erase(0, pos + 1);
            if (!one.empty() && one.back() == '\r') one.pop_back();
            line(setup::DecodeOutput(one));
        }
        if (all && !pending.empty()) {
            line(setup::DecodeOutput(pending));
            pending.clear();
        }
    };
    char buf[4096];
    bool exited = false;
    while (true) {
        DWORD avail = 0;
        if (!PeekNamedPipe(outRead, nullptr, 0, nullptr, &avail, nullptr)) break;
        if (avail) {
            DWORD got = 0;
            if (!ReadFile(outRead, buf, std::min<DWORD>(avail, sizeof buf), &got, nullptr) || !got) break;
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
    CloseHandle(outRead);
    return static_cast<int>(code);
}

std::wstring ProcessName(DWORD pid) {
    std::wstring name;
    if (const HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        std::wstring path(32768, L'\0');
        DWORD n = static_cast<DWORD>(path.size());
        if (QueryFullProcessImageNameW(p, 0, path.data(), &n)) {
            path.resize(n);
            const size_t slash = path.find_last_of(L'\\');
            name = upd::Lower(slash == std::wstring::npos ? path : path.substr(slash + 1));
        }
        CloseHandle(p);
    }
    return name;
}

// 取消：结束 job 里的进程（脚本、reims-util、ssh、vmrun……），但不动 VMware 的窗口与虚拟机（vmrun 开机时可能由它起）。
// 启动器也不动：它被结束时 vmx 随之结束（它的 Job 设了 KILL_ON_JOB_CLOSE），虚拟机由 Worker 用 vmrun 断电。
void CancelJob(HANDLE job) {
    std::vector<char> buf(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 1024 * sizeof(ULONG_PTR));
    const auto list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buf.data());
    if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, list, static_cast<DWORD>(buf.size()), nullptr)) return;
    for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i) {
        const DWORD pid = static_cast<DWORD>(list->ProcessIdList[i]);
        const std::wstring name = ProcessName(pid);
        if (name == L"vmware.exe" || name == L"vmware-tray.exe" || name.rfind(L"vmware-vmx", 0) == 0 || name == L"vmx-launcher.exe") continue;
        if (const HANDLE p = OpenProcess(PROCESS_TERMINATE, FALSE, pid)) {
            TerminateProcess(p, ERROR_CANCELLED);
            CloseHandle(p);
        }
    }
}

// vmrun list 里有这台虚拟机吗
bool VmIsRunning(const setup::Vmware& vm, const std::wstring& vmx) {
    if (!vm.found || vmx.empty()) return false;
    bool running = false;
    setup::RunCapture(upd::Join(vm.dir, L"vmrun.exe"), L"-T ws list", {}, [&](const std::wstring& l) {
        if (setup::SamePath(upd::Trimmed(l), vmx)) running = true;
    });
    return running;
}

// ---------------------------------------------------------------------------------------------
// 提醒：VMware 的新建虚拟机向导认出了 macOS

// msg.ui.wizard.vm.guestid.recognized 在 VMware 各语言里的说法：zh_CN「已检测到 %1$s。」、英文「%s detected.」、
// ja「%1$s が検出されました。」、fr「%1$s détecté.」、es「Se ha detectado %1$s.」；%s 是客体系统的名字
// （macOS 11～27、OS X 10.x、Mac OS X 10.x）。
bool IsMacDetected(const std::wstring& text) {
    if (text.empty() || text.size() > 200) return false;
    const std::wstring t = upd::Lower(text);
    if (t.find(L"macos") == std::wstring::npos && t.find(L"os x") == std::wstring::npos) return false;
    for (const wchar_t* w : {L"detected", L"检测到", L"検出", L"détecté", L"detectado", L"偵測到"}) {
        if (t.find(w) != std::wstring::npos) return true;
    }
    return false;
}

struct Watcher {
    HWND wnd = nullptr;
    HWINEVENTHOOK foreground = nullptr;
    struct Hooked {
        HANDLE process = nullptr;
        HWINEVENTHOOK show = nullptr, name = nullptr;
    };
    std::map<DWORD, Hooked> hooked;  // vmware.exe 的进程号 → 它的显示、改名事件
    std::set<HWND> prompted;         // 提示过的向导窗口
    bool prompting = false;
    DWORD lastPid = 0;
    bool lastIsVmware = false;
    unsigned ticks = 0;
};
Watcher w;

void CALLBACK OnWinEvent(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG obj, LONG child, DWORD, DWORD);

bool IsVmwarePid(DWORD pid) {
    if (!pid) return false;
    if (pid != w.lastPid) {
        w.lastPid = pid;
        w.lastIsVmware = ProcessName(pid) == L"vmware.exe";
    }
    return w.lastIsVmware;
}

void Sweep() {
    for (auto it = w.hooked.begin(); it != w.hooked.end();) {
        if (WaitForSingleObject(it->second.process, 0) == WAIT_OBJECT_0) {
            UnhookWinEvent(it->second.show);
            UnhookWinEvent(it->second.name);
            CloseHandle(it->second.process);
            it = w.hooked.erase(it);
        } else {
            ++it;
        }
    }
}

void HookProcess(DWORD pid) {
    if (w.hooked.count(pid)) return;
    Watcher::Hooked h;
    h.process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h.process) return;
    h.show = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr, OnWinEvent, pid, 0, WINEVENT_OUTOFCONTEXT);
    h.name = SetWinEventHook(EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE, nullptr, OnWinEvent, pid, 0, WINEVENT_OUTOFCONTEXT);
    w.hooked[pid] = h;
}

// 已开着的 VMware（提醒程序起得比它晚）：挂上它的事件。
void HookExisting() {
    EnumWindows([](HWND h, LPARAM) -> BOOL {
        DWORD pid = 0;
        if (IsWindowVisible(h) && GetWindowThreadProcessId(h, &pid) && pid && !w.hooked.count(pid) && ProcessName(pid) == L"vmware.exe") HookProcess(pid);
        return TRUE;
    }, 0);
}

std::wstring LaunchWizard() {
    const std::wstring self = setup::SelfPath();
    ShellExecuteW(nullptr, L"open", self.c_str(), nullptr, upd::SelfDir().c_str(), SW_SHOWNORMAL);
    return self;
}

HRESULT CALLBACK PromptCallback(HWND h, UINT n, WPARAM, LPARAM, LONG_PTR) {
    if (n == TDN_CREATED) {
        SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(h);
    }
    return S_OK;
}

void Prompt(HWND wizard) {
    w.prompting = true;
    RECT r{};
    GetWindowRect(wizard, &r);
    // 一个不显示的置顶窗口叠在 VMware 的向导上：提示框以它为父窗口，居中在向导上、置顶。
    const HWND anchor = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"STATIC", L"", WS_POPUP, r.left, r.top, r.right - r.left,
                                        r.bottom - r.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    const std::wstring useOurs = Z(L"改用 VMware-vGPU 的向导\n关掉 VMware 的向导，打开「VMware-vGPU 新建 macOS 虚拟机」：下载 macOS、建好虚拟机并全自动装好",
                                   L"Use VMware-vGPU's wizard\nClose VMware's wizard and open VMware-vGPU New macOS VM: it downloads macOS, creates the virtual machine and installs it for you");
    const std::wstring keep = Z(L"继续用 VMware 的向导\n建出的虚拟机没有显卡加速", L"Keep using VMware's wizard\nThe virtual machine it makes has no GPU acceleration");
    const TASKDIALOG_BUTTON buttons[] = {{1001, useOurs.c_str()}, {1002, keep.c_str()}};
    TASKDIALOGCONFIG c{};
    c.cbSize = sizeof c;
    c.hwndParent = anchor;
    c.dwFlags = TDF_USE_COMMAND_LINKS | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_ALLOW_DIALOG_CANCELLATION;
    c.pszWindowTitle = L"VMware-vGPU";
    c.pszMainIcon = TD_INFORMATION_ICON;
    c.pszMainInstruction = Z(L"这样建的 macOS 虚拟机没有显卡加速", L"A macOS virtual machine made this way has no GPU acceleration");
    c.pszContent = Z(L"VMware 自带的「新建虚拟机向导」建的 macOS 虚拟机不经 VMware-vGPU 的引导盘启动，用不了显卡加速，"
                     L"macOS 也要自己一步步装。",
                     L"A macOS virtual machine made by VMware's New Virtual Machine Wizard does not start through VMware-vGPU's boot "
                     L"disk, so it has no GPU acceleration, and you install macOS step by step yourself.");
    c.pButtons = buttons;
    c.cButtons = ARRAYSIZE(buttons);
    c.nDefaultButton = 1001;
    c.pszVerificationText = Z(L"不再提醒", L"Don't remind me again");
    c.pfCallback = PromptCallback;
    int button = 0;
    BOOL never = FALSE;
    const HRESULT hr = TaskDialogIndirect(&c, &button, nullptr, &never);
    if (anchor) DestroyWindow(anchor);
    w.prompting = false;
    if (FAILED(hr)) return;
    if (button == 1001) {
        LaunchWizard();
        // 等于点 VMware 向导的关闭按钮
        PostMessageW(wizard, WM_SYSCOMMAND, SC_CLOSE, 0);
    }
    if (never) {
        upd::WriteString(kNoRemind, L"0");
        DestroyWindow(w.wnd);
    }
}

void Check(HWND h) {
    if (w.prompting || !h || !IsWindowVisible(h)) return;
    wchar_t text[256] = {};
    // 别的进程的窗口：GetWindowText 取窗口自己存着的文字（静态文本的就是显示的那行），不发消息，VMware 卡住也不等。
    if (!GetWindowTextW(h, text, ARRAYSIZE(text)) || !IsMacDetected(text)) return;
    const HWND root = GetAncestor(h, GA_ROOT);
    if (!root || w.prompted.count(root)) return;
    w.prompted.insert(root);
    Prompt(root);
}

void ScanWindow(HWND root) {
    if (!root || w.prompting) return;
    std::vector<HWND> children;
    EnumChildWindows(root, [](HWND h, LPARAM lp) -> BOOL {
        reinterpret_cast<std::vector<HWND>*>(lp)->push_back(h);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&children));
    for (HWND h : children) {
        if (w.prompting) break;
        Check(h);
    }
}

void OnForeground(HWND h) {
    DWORD pid = 0;
    if (!h || !GetWindowThreadProcessId(h, &pid) || !IsVmwarePid(pid)) return;
    Sweep();
    HookProcess(pid);
    ScanWindow(GetAncestor(h, GA_ROOT));
}

void CALLBACK OnWinEvent(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG obj, LONG child, DWORD, DWORD) {
    if (event == EVENT_SYSTEM_FOREGROUND) {
        OnForeground(hwnd);
        return;
    }
    if (obj != OBJID_WINDOW || child != CHILDID_SELF) return;
    Check(hwnd);
}

LRESULT CALLBACK WatchProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TIMER:
            // 事件之外再看一眼前台的窗口：起得比 VMware 的向导晚、文字没触发事件时也能认出。每 30 秒找一遍新开的 VMware。
            if (++w.ticks % 20 == 0) {
                Sweep();
                HookExisting();
            }
            OnForeground(GetForegroundWindow());
            return 0;
        case WM_CLOSE:
            DestroyWindow(wnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

int Watch(HINSTANCE inst) {
    if (upd::ReadString(kNoRemind) == L"0") return 0;
    setup::StopWatcher(L"");  // 只留一份：新起的（更新、重新登记后）替掉旧的
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = WatchProc;
    wc.hInstance = inst;
    wc.lpszClassName = setup::kWatcherClass;
    RegisterClassExW(&wc);
    w.wnd = CreateWindowExW(0, setup::kWatcherClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);
    if (!w.wnd) return 1;
    w.foreground = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, OnWinEvent, 0, 0,
                                   WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    SetTimer(w.wnd, 1, 1500, nullptr);
    HookExisting();
    OnForeground(GetForegroundWindow());
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (w.foreground) UnhookWinEvent(w.foreground);
    for (auto& [pid, h] : w.hooked) {
        UnhookWinEvent(h.show);
        UnhookWinEvent(h.name);
        CloseHandle(h.process);
    }
    return 0;
}

// 只给测试用：把本程序复制成 vmware.exe 再运行 `vmware.exe --test-fake-wizard`，出一个像 VMware 新建虚拟机向导的窗口，
// 3 秒后其中一行字变成「已检测到 macOS 26。」。被关掉（提醒框里选了改用本向导）时退出码 0，2 分钟没人关时 1。
LRESULT CALLBACK FakeProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TIMER:
            if (wp == 1) {
                KillTimer(wnd, 1);
                SetWindowTextW(GetDlgItem(wnd, 100), Z(L"已检测到 macOS 26。", L"macOS 26 detected."));
            } else {
                PostQuitMessage(1);
            }
            return 0;
        case WM_CLOSE:
            DestroyWindow(wnd);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

int FakeWizard(HINSTANCE inst) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = FakeProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(static_cast<INT_PTR>(COLOR_BTNFACE + 1));
    wc.lpszClassName = kFakeClass;
    RegisterClassExW(&wc);
    const HWND wnd = CreateWindowExW(0, kFakeClass, Z(L"新建虚拟机向导（测试）", L"New Virtual Machine Wizard (test)"),
                                     WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, 520, 300, nullptr,
                                     nullptr, inst, nullptr);
    CreateWindowExW(0, L"STATIC", Z(L"安装程序光盘映像文件(iso)(M):", L"Installer disc image file (iso):"), WS_CHILD | WS_VISIBLE, 20, 20,
                    460, 20, wnd, nullptr, inst, nullptr);
    CreateWindowExW(0, L"STATIC", Z(L"正在检测……", L"Detecting…"), WS_CHILD | WS_VISIBLE, 20, 60, 460, 20, wnd,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(100)), inst, nullptr);
    SetTimer(wnd, 1, 3000, nullptr);
    SetTimer(wnd, 2, 120000, nullptr);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return static_cast<int>(m.wParam);
}

// ---------------------------------------------------------------------------------------------
// 向导窗口

enum Page { kSource, kVm, kAccount, kWork, kPageCount };
enum : UINT { kListMsg = WM_APP + 1, kLineMsg, kDoneMsg, kReopenMsg };
enum : int {
    kIdRadio = 200,  // 四个来源
    kIdVersion = 210,
    kIdOlder,
    kIdCopyUrl,
    kIdLink,
    kIdPkgBrowse,
    kIdDirBrowse,
    kIdImgBrowse,
    kIdVmDirBrowse,
    kIdStep,
    kIdName = 230,
    kIdLocation,
    kIdLocBrowse,
    kIdAuto = 250,
    kIdBack = 270,
    kIdOpenVm,
    kIdOpenLog,
    kIdRetry,
    kIdImgEdit,
    kIdVmDirEdit,
};
constexpr UINT_PTR kTimerElapsed = 1;

struct ListResult {
    std::vector<Release> list;
    std::wstring error;
};

struct Ui {
    wui::Form f;
    HWND wnd = nullptr;
    setup::Vmware vm;
    std::wstring scripts;
    // macOS 的版本
    std::vector<Release> list;
    std::vector<size_t> shown;  // 版本下拉框的第 i 项 → list 的下标
    bool listLoading = false, listLoaded = false;
    std::wstring listError, copied;
    std::wstring autoName = L"macOS";  // 上次自动填的名称：名称框里还是它时跟着选的版本变
    // 第一页：来源
    HWND srcHead{}, srcIntro{}, srcWarn{}, srcBox{}, radios[4]{};
    HWND verLabel{}, verCombo{}, copyUrl{}, chkOlder{}, listLink{};
    HWND pkgLabel{}, pkgEdit{}, pkgBrowse{}, dirLabel{}, dirEdit{}, dirBrowse{}, dirNote{};
    HWND imgLabel{}, imgEdit{}, imgBrowse{}, imgNote{};
    HWND vmDirLabel{}, vmDirEdit{}, vmDirBrowse{}, stepLabel{}, stepCombo{}, resumeNote{};
    // 第二页：虚拟机
    HWND vmHead{}, nameLabel{}, nameEdit{}, locLabel{}, locEdit{}, locBrowse{}, pathNote{};
    HWND memLabel{}, memEdit{}, coreLabel{}, coreCombo{}, diskLabel{}, diskEdit{}, hwNote{};
    HWND langLabel{}, langCombo{}, langNote{}, chkGui{}, advBox{}, vncLabel{}, vncEdit{}, connLabel{}, connEdit{}, chkSerial{};
    // 第三页：账户
    HWND accHead{}, chkAuto{}, userLabel{}, userEdit{}, fullLabel{}, fullEdit{}, passLabel{}, passEdit{}, pass2Label{}, pass2Edit{};
    HWND chkAutoLogin{}, accNote{}, noAccNote{};
    // 进度与结果
    HWND workHead{}, status{}, detail{}, bar{}, log{};
    // 按钮
    HWND btnNext1{}, btnBack2{}, btnNext2{}, btnBack3{}, btnStart{}, btnCancel{}, btnOpenVm{}, btnOpenLog{}, btnRetry{}, btnFinish{};
    // 工作
    Plan plan;
    std::vector<std::wstring> stages;
    std::wstring lastStage, error, percentText, logPath;
    std::vector<std::wstring> tail;  // 最后几行输出（没有 ##vgpu error 时取失败原因）
    HANDLE logFile = INVALID_HANDLE_VALUE;
    HANDLE job = nullptr;
    std::mutex m;
    std::deque<std::wstring> lines;
    bool busy = false, closeAfter = false, sawDone = false;
    bool succeeded = false;  // 上一次装完了（停在完成页）
    std::atomic<bool> cancelled{false};  // 界面线程置位，工作线程读
    std::atomic<bool> poweredOff{false};  // 停止时工作线程给正在装的虚拟机断了电
    ULONGLONG started = 0, finished = 0;
};
Ui g;

Page CurrentPage() { return static_cast<Page>(g.f.page); }

Source SelectedSource() {
    for (int i = 0; i < 4; ++i) {
        if (Checked(g.radios[i])) return static_cast<Source>(i);
    }
    return Source::Download;
}

From SelectedFrom() {
    const LRESULT i = SendMessageW(g.stepCombo, CB_GETCURSEL, 0, 0);
    return i == 1 ? From::Stage : i == 2 ? From::Finish : From::Install;
}

const Release* SelectedRelease() {
    const LRESULT i = SendMessageW(g.verCombo, CB_GETCURSEL, 0, 0);
    if (i < 0 || static_cast<size_t>(i) >= g.shown.size()) return nullptr;
    return &g.list[g.shown[static_cast<size_t>(i)]];
}

void Message(const std::wstring& text, UINT icon = MB_ICONWARNING) { MessageBoxW(g.wnd, text.c_str(), WindowText(g.wnd).c_str(), MB_OK | icon); }

int Ask(const std::wstring& text, UINT buttons) {
    return MessageBoxW(g.wnd, text.c_str(), WindowText(g.wnd).c_str(), buttons | MB_ICONQUESTION);
}

void SetText(HWND h, const std::wstring& t) { SetWindowTextW(h, t.c_str()); }

// ---- 第一页 ----

void UpdateListStatus() {
    std::wstring s;
    const Source src = SelectedSource();
    if (g.listLoading) {
        s = Z(L"正在读取 Apple 的 macOS 目录……", L"Reading Apple's macOS catalog…");
    } else if (!g.listError.empty()) {
        s = Fill(Z(L"读不到 Apple 的 macOS 目录：{}。<a>重试</a>", L"Could not read Apple's macOS catalog: {}. <a>Try again</a>"), {g.listError});
    } else if (const Release* r = SelectedRelease()) {
        const std::wstring existing = ExistingImage(upd::Trimmed(WindowText(g.dirEdit)), r->build);
        if (!g.copied.empty()) s = g.copied + L"\n";
        if (!existing.empty()) {
            s += Fill(Z(L"已有这个版本的安装盘，不用再下：{}（开始前逐块校验）", L"This version's installer is already here, so nothing is downloaded: {} (checked block by block first)"),
                      {existing});
        } else if (src == Source::Package) {
            s += Z(L"选与下好的 InstallAssistant.pkg 相同的版本：做安装盘时逐块按 Apple 的清单校验它。「复制下载地址」把这个版本的地址放进剪贴板，"
                   L"交给迅雷、IDM 等下载工具。",
                   L"Pick the version of the InstallAssistant.pkg you downloaded: it is checked block by block against Apple's list. "
                   L"Copy URL puts this version's address on the clipboard for a download manager.");
        } else {
            s += Fill(Z(L"从 Apple 下载约 {}。", L"About {} is downloaded from Apple."), {Gb(r->size)});
        }
    }
    SetText(g.listLink, s);
    g.f.Relayout();
}

void FillVersions() {
    const Release* old = SelectedRelease();
    const std::wstring keep = old ? old->build : std::wstring();
    SendMessageW(g.verCombo, CB_RESETCONTENT, 0, 0);
    g.shown.clear();
    const bool older = Checked(g.chkOlder);
    // 测过显卡加速的是 macOS 26（Tahoe，最后一个支持 Intel 的版本）；没有时列出全部。
    const bool any26 = std::any_of(g.list.begin(), g.list.end(), [](const Release& r) { return r.Major() == 26; });
    int select = 0;
    for (size_t i = 0; i < g.list.size(); ++i) {
        if (!older && any26 && g.list[i].Major() != 26) continue;
        if (g.list[i].build == keep) select = static_cast<int>(g.shown.size());
        g.shown.push_back(i);
        SendMessageW(g.verCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(g.list[i].Label().c_str()));
    }
    SendMessageW(g.verCombo, CB_SETCURSEL, g.shown.empty() ? static_cast<WPARAM>(-1) : static_cast<WPARAM>(select), 0);
    EnableWindow(g.verCombo, !g.shown.empty());
    EnableWindow(g.copyUrl, !g.shown.empty());
}

void LoadList() {
    if (g.listLoading) return;
    g.listLoading = true;
    g.listError.clear();
    UpdateListStatus();
    const HWND wnd = g.wnd;
    const std::wstring exe = ReimsUtilExe();
    std::thread([wnd, exe] {
        auto* res = new ListResult;
        bool done = false;
        std::wstring lastLine;
        if (!upd::Exists(exe)) {
            res->error = Fill(Z(L"没有 {}", L"{} is missing"), {exe});
        } else {
            const int code = setup::RunCapture(exe, L"--json offline-installer list", {}, [&](const std::wstring& line) {
                if (!line.empty()) lastLine = line;
                if (!done) done = ParseListLine(line, res->list, res->error);
            });
            if (!done && res->error.empty()) res->error = lastLine.empty() ? L"reims-util " + Num(code) : lastLine;
            if (res->error.empty() && res->list.empty()) res->error = Z(L"目录里没有可装的 macOS", L"the catalog lists no macOS installers");
        }
        if (!PostMessageW(wnd, kListMsg, 0, reinterpret_cast<LPARAM>(res))) delete res;
    }).detach();
}

std::wstring DefaultName() {
    switch (SelectedSource()) {
        case Source::Image: return NameFromImage(upd::Trimmed(WindowText(g.imgEdit)));
        case Source::Download:
        case Source::Package:
            if (const Release* r = SelectedRelease()) return r->VmName();
            break;
        default: break;
    }
    return L"macOS";
}

void UpdatePathNote() {
    const std::wstring dir = upd::Join(upd::Trimmed(WindowText(g.locEdit)), upd::Trimmed(WindowText(g.nameEdit)));
    SetText(g.pathNote, Fill(Z(L"虚拟机目录：{}", L"Virtual machine folder: {}"), {dir}));
}

void SetDefaultName() {
    if (upd::Trimmed(WindowText(g.nameEdit)) != g.autoName) return;  // 改过了
    g.autoName = DefaultName();
    SetText(g.nameEdit, g.autoName);
    UpdatePathNote();
}

void OnList(ListResult* res) {
    g.listLoading = false;
    g.listLoaded = res->error.empty();
    g.listError = res->error;
    if (g.listLoaded) g.list = res->list;
    delete res;
    FillVersions();
    SetDefaultName();
    UpdateListStatus();
}

void UpdateSource() {
    const Source s = SelectedSource();
    const bool dl = s == Source::Download || s == Source::Package;
    for (HWND h : {g.verCombo, g.chkOlder, g.listLink, g.dirEdit, g.dirNote}) g.f.SetShow(kSource, h, dl);
    g.f.SetShow(kSource, g.pkgEdit, s == Source::Package);
    g.f.SetShow(kSource, g.imgEdit, s == Source::Image);
    g.f.SetShow(kSource, g.imgNote, s == Source::Image);
    for (HWND h : {g.vmDirEdit, g.stepCombo, g.resumeNote}) g.f.SetShow(kSource, h, s == Source::Continue);
    g.f.SetShow(kVm, g.connEdit, s == Source::Download);
    g.copied.clear();
    if (dl) UpdateListStatus();
    SetDefaultName();
    g.f.Relayout();
}

// ---- 浏览 ----

std::wstring PickPath(bool folder, const std::wstring& start, const wchar_t* filterName, const wchar_t* filterSpec) {
    IFileOpenDialog* dlg = nullptr;
    std::wstring out;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return out;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST));
    if (!folder && filterName) {
        const COMDLG_FILTERSPEC spec[] = {{filterName, filterSpec}};
        dlg->SetFileTypes(1, spec);
    }
    std::wstring dir = start;
    if (!folder && !dir.empty() && !upd::IsDir(dir)) dir = upd::Parent(dir);
    IShellItem* at = nullptr;
    if (!dir.empty() && upd::IsDir(dir) && SUCCEEDED(SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&at)))) {
        dlg->SetFolder(at);
        at->Release();
    }
    if (SUCCEEDED(dlg->Show(g.wnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            wchar_t* path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                out = path;
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dlg->Release();
    return out;
}

void Browse(int id) {
    switch (id) {
        case kIdPkgBrowse: {
            const std::wstring p = PickPath(false, upd::Trimmed(WindowText(g.pkgEdit)), L"InstallAssistant.pkg", L"*.pkg");
            if (!p.empty()) SetText(g.pkgEdit, p);
            break;
        }
        case kIdDirBrowse: {
            const std::wstring p = PickPath(true, upd::Trimmed(WindowText(g.dirEdit)), nullptr, nullptr);
            if (!p.empty()) SetText(g.dirEdit, p);
            UpdateListStatus();
            break;
        }
        case kIdImgBrowse: {
            std::wstring start = upd::Trimmed(WindowText(g.imgEdit));
            if (start.empty()) start = upd::Trimmed(WindowText(g.dirEdit));
            const std::wstring p = PickPath(false, start, Z(L"离线安装盘 (*.img)", L"Offline installer (*.img)"), L"*.img");
            if (!p.empty()) SetText(g.imgEdit, p);
            SetDefaultName();
            break;
        }
        case kIdVmDirBrowse: {
            std::wstring start = upd::Trimmed(WindowText(g.vmDirEdit));
            if (start.empty()) start = DefaultVmFolder();
            const std::wstring p = PickPath(true, start, nullptr, nullptr);
            if (!p.empty()) SetText(g.vmDirEdit, p);
            break;
        }
        case kIdLocBrowse: {
            const std::wstring p = PickPath(true, upd::Trimmed(WindowText(g.locEdit)), nullptr, nullptr);
            if (!p.empty()) SetText(g.locEdit, p);
            UpdatePathNote();
            break;
        }
        default: break;
    }
}

void CopyUrl() {
    const Release* r = SelectedRelease();
    if (!r || !OpenClipboard(g.wnd)) return;
    EmptyClipboard();
    const size_t bytes = (r->url.size() + 1) * sizeof(wchar_t);
    if (const HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        if (void* p = GlobalLock(mem)) {
            memcpy(p, r->url.c_str(), bytes);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
    g.copied = Fill(Z(L"已复制 {} 的 InstallAssistant.pkg 的下载地址（{}）。", L"Copied the address of {}'s InstallAssistant.pkg ({})."),
                    {r->VmName(), Gb(r->size)});
    UpdateListStatus();
}

// ---- 各页的「下一步」 ----

bool CheckSource() {
    const Source s = SelectedSource();
    if (s == Source::Download || s == Source::Package) {
        if (!SelectedRelease()) {
            Message(g.listLoading ? Z(L"还在读取 macOS 的版本，稍等一下。", L"The macOS versions are still loading; wait a moment.")
                                  : Z(L"没有可选的 macOS 版本：先点「重试」读 Apple 的目录（要联网）。", L"There is no macOS version to pick: click Try again to read Apple's catalog (needs the internet)."));
            return false;
        }
        if (s == Source::Package) {
            const std::wstring pkg = upd::Trimmed(WindowText(g.pkgEdit));
            if (!upd::Exists(pkg) || upd::IsDir(pkg)) {
                Message(Z(L"选下载工具下好的 InstallAssistant.pkg。", L"Pick the InstallAssistant.pkg your download manager saved."));
                SetFocus(g.pkgEdit);
                return false;
            }
        }
        if (!FullPathOk(upd::Trimmed(WindowText(g.dirEdit)))) {
            Message(Z(L"安装盘的目录要是完整的路径，例如 D:\\macOS 安装盘。", L"The installer folder must be a full path, such as D:\\macOS installers."));
            SetFocus(g.dirEdit);
            return false;
        }
    } else if (s == Source::Image) {
        const std::wstring img = upd::Trimmed(WindowText(g.imgEdit));
        if (!upd::Exists(img) || upd::IsDir(img)) {
            Message(Z(L"选一个离线安装盘（.img）。", L"Pick an offline installer (.img)."));
            SetFocus(g.imgEdit);
            return false;
        }
    } else {
        const std::wstring dir = upd::Trimmed(WindowText(g.vmDirEdit));
        if (FindVmx(dir).empty()) {
            Message(Z(L"选没装完的那台虚拟机的目录（里面有 .vmx）。", L"Pick the folder of the unfinished virtual machine (it holds a .vmx)."));
            SetFocus(g.vmDirEdit);
            return false;
        }
    }
    return true;
}

std::wstring LanguageValue() {
    const LRESULT i = SendMessageW(g.langCombo, CB_GETCURSEL, 0, 0);
    if (i == 0) return L"zh-Hans:252";
    if (i == 1) return L"en-US:0";
    std::wstring t = upd::Trimmed(WindowText(g.langCombo));
    // 「简体中文 — zh-Hans:252」这样的项：取破折号后面的
    const size_t dash = t.rfind(L' ');
    if (dash != std::wstring::npos) t = t.substr(dash + 1);
    return t;
}

bool CheckVm() {
    const std::wstring name = upd::Trimmed(WindowText(g.nameEdit)), loc = upd::Trimmed(WindowText(g.locEdit));
    int v = 0;
    if (BadFileName(name)) {
        Message(Z(L"名称不能为空，也不能有 \\ / : * ? \" < > | 这些字符。", L"The name cannot be empty or contain \\ / : * ? \" < > |."));
        SetFocus(g.nameEdit);
        return false;
    }
    if (!FullPathOk(loc)) {
        Message(Z(L"位置要是完整的路径，例如 D:\\Virtual Machines。", L"The location must be a full path, such as D:\\Virtual Machines."));
        SetFocus(g.locEdit);
        return false;
    }
    const std::wstring dir = upd::Join(loc, name);
    if (!DirEmptyOrMissing(dir)) {
        Message(Fill(Z(L"{} 已经有东西了：换个名称或位置。", L"{} is not empty: pick another name or location."), {dir}));
        SetFocus(g.nameEdit);
        return false;
    }
    if (!ParseInt(WindowText(g.memEdit), kMinMemoryMB, 1 << 20, v)) {
        Message(Fill(Z(L"内存至少 {} MB（显卡加速用到 8 GB 以内的一段内存）。", L"Memory must be at least {} MB (GPU acceleration uses memory below 8 GB)."), {Num(kMinMemoryMB)}));
        SetFocus(g.memEdit);
        return false;
    }
    if (!ParseInt(WindowText(g.diskEdit), 40, 8192, v)) {
        Message(Z(L"磁盘要在 40 到 8192 GB 之间。", L"The disk must be between 40 and 8192 GB."));
        SetFocus(g.diskEdit);
        return false;
    }
    if (!ValidLanguage(LanguageValue())) {
        Message(Z(L"语言要是 OpenCore 的 prev-lang:kbd 格式，例如 zh-Hans:252、en-US:0、de:252。", L"The language must be OpenCore's prev-lang:kbd, such as zh-Hans:252, en-US:0 or de:252."));
        SetFocus(g.langCombo);
        return false;
    }
    if (!ParseInt(WindowText(g.vncEdit), 1024, 65535, v)) {
        Message(Z(L"VNC 端口要在 1024 到 65535 之间。", L"The VNC port must be between 1024 and 65535."));
        SetFocus(g.vncEdit);
        return false;
    }
    if (!ParseInt(WindowText(g.connEdit), 1, 16, v)) {
        Message(Z(L"下载连接数要在 1 到 16 之间。", L"Download connections must be between 1 and 16."));
        SetFocus(g.connEdit);
        return false;
    }
    return true;
}

bool CheckAccount() {
    if (!Checked(g.chkAuto)) return true;
    const std::wstring user = upd::Trimmed(WindowText(g.userEdit)), full = upd::Trimmed(WindowText(g.fullEdit));
    const std::wstring pass = WindowText(g.passEdit), pass2 = WindowText(g.pass2Edit);
    if (!ValidUser(user)) {
        Message(Z(L"账户名只能用小写字母、数字与 _ . -，以字母或 _ 开头，至多 32 个字符。", L"The account name may use lowercase letters, digits, _ . - only, start with a letter or _, and have at most 32 characters."));
        SetFocus(g.userEdit);
        return false;
    }
    if (!full.empty() && (!PrintableAscii(full) || full[0] == L'-')) {
        Message(Z(L"全名只能用英文键盘上的字符（安装时经 VMware 的虚拟键盘输入），不能以 - 开头。", L"The full name may only use characters on an English keyboard (they are typed through VMware's virtual keyboard) and cannot start with -."));
        SetFocus(g.fullEdit);
        return false;
    }
    if (!PrintableAscii(pass)) {
        Message(Z(L"密码不能为空，只能用英文键盘上的字符（安装时经 VMware 的虚拟键盘输入）。", L"The password cannot be empty and may only use characters on an English keyboard (it is typed through VMware's virtual keyboard)."));
        SetFocus(g.passEdit);
        return false;
    }
    if (pass != pass2) {
        Message(Z(L"两次输入的密码不一样。", L"The passwords do not match."));
        SetFocus(g.pass2Edit);
        return false;
    }
    return true;
}

// 接着装：虚拟机目录里记着的设置（VNC 端口、语言），没有时用缺省。
void ContinueDefaults(Plan& p) {
    const std::wstring vmx = FindVmx(p.vmDir);
    int port = 0;
    if (ParseInt(ReadKeyValue(vmx, L"RemoteDisplay.vnc.port"), 1, 65535, port)) p.vnc = port;
    const std::wstring stamp = upd::Join(p.vmDir, L"OpenCore.stamp");
    for (const std::wstring& line : ReadLines(stamp)) {
        if (line.rfind(L"language=", 0) == 0) p.language = upd::Trimmed(line.substr(9));
    }
}

Plan CollectPlan() {
    Plan p;
    p.source = SelectedSource();
    int v = 0;
    if (p.source == Source::Continue) {
        p.from = SelectedFrom();
        p.vmDir = setup::FullPath(upd::Trimmed(WindowText(g.vmDirEdit)));
        p.name = upd::Trimmed(p.vmDir.substr(p.vmDir.find_last_of(L'\\') + 1));
        ContinueDefaults(p);
    } else {
        if (const Release* r = SelectedRelease()) p.build = r->build;
        p.package = upd::Trimmed(WindowText(g.pkgEdit));
        p.image = upd::Trimmed(WindowText(g.imgEdit));
        p.installerDir = upd::Trimmed(WindowText(g.dirEdit));
        if (ParseInt(WindowText(g.connEdit), 1, 16, v)) p.connections = v;
        p.name = upd::Trimmed(WindowText(g.nameEdit));
        p.vmDir = setup::FullPath(upd::Join(upd::Trimmed(WindowText(g.locEdit)), p.name));
        if (ParseInt(WindowText(g.memEdit), kMinMemoryMB, 1 << 20, v)) p.memory = v;
        wchar_t cores[16] = {};
        GetWindowTextW(g.coreCombo, cores, 16);
        p.cores = std::max(1, _wtoi(cores));
        if (ParseInt(WindowText(g.diskEdit), 40, 8192, v)) p.disk = v;
        p.language = LanguageValue();
        if (ParseInt(WindowText(g.vncEdit), 1024, 65535, v)) p.vnc = v;
        p.gui = Checked(g.chkGui);
        p.keepSerial = Checked(g.chkSerial);
    }
    p.account = Checked(g.chkAuto);
    if (p.account) {
        p.user = upd::Trimmed(WindowText(g.userEdit));
        p.full = upd::Trimmed(WindowText(g.fullEdit));
        if (p.full.empty()) p.full = p.user;
        p.password = WindowText(g.passEdit);
        p.autoLogin = Checked(g.chkAutoLogin);
    }
    return p;
}

// ---- 第三页 ----

void UpdateAccount() {
    const bool cont = SelectedSource() == Source::Continue;
    const From from = SelectedFrom();
    // 放首次开机配置时要建账户；收尾时是登录这台虚拟机已有的账户。
    if (cont && from == From::Stage) SetChecked(g.chkAuto, true);
    EnableWindow(g.chkAuto, !(cont && from == From::Stage));
    SetText(g.chkAuto, cont && from == From::Finish
                           ? Z(L"用这台虚拟机的账户登录进去收尾（开自动登录、核对显卡与声卡）", L"Sign in with this virtual machine's account to finish (turn on automatic login, check the GPU and sound)")
                           : Z(L"自动建好账户、跳过设置助理（推荐）", L"Create the account and skip Setup Assistant automatically (recommended)"));
    const bool on = Checked(g.chkAuto);
    for (HWND h : {g.userEdit, g.fullEdit, g.passEdit, g.pass2Edit, g.chkAutoLogin}) EnableWindow(h, on);
    g.f.SetShow(kAccount, g.fullEdit, !(cont && from == From::Finish));
    g.f.SetShow(kAccount, g.noAccNote, !on);
    SetText(g.noAccNote, cont && from == From::Finish
                             ? Z(L"不登录时只卸下安装盘、换上正式的引导盘再开机。",
                                 L"Without signing in, only the installer is removed and the regular boot disk put in before starting.")
                             : Z(L"不建账户时，macOS 装完停在设置助理，在虚拟机窗口里自己完成。之后关机，再运行本向导选「接着装一台没装完的虚拟机」"
                                 L"「只做收尾」，卸下安装盘、换上正式的引导盘。",
                                 L"Without an account, macOS stops at Setup Assistant after installing; finish it in the virtual machine's window. "
                                 L"Then shut it down and run this wizard again with \"Continue an unfinished virtual machine\" and \"Only finish\" to "
                                 L"remove the installer and put in the regular boot disk."));
    g.f.Relayout();
}

// 接着装时取这台虚拟机的账户名（ssh\config 的 User）
void PrefillContinueUser() {
    const std::wstring dir = upd::Trimmed(WindowText(g.vmDirEdit));
    for (const std::wstring& raw : ReadLines(upd::Join(dir, L"ssh\\config"))) {
        const std::wstring line = upd::Trimmed(raw);
        if (_wcsnicmp(line.c_str(), L"User ", 5) == 0) {
            SetText(g.userEdit, upd::Trimmed(line.substr(5)));
            break;
        }
    }
    if (SelectedFrom() == From::Finish) SetChecked(g.chkAuto, upd::Exists(upd::Join(dir, L"ssh\\id_ed25519")));
}

// ---- 工作 ----

void AppendLog(const std::wstring& line) {
    const int n = GetWindowTextLengthW(g.log);
    SendMessageW(g.log, EM_SETSEL, n, n);
    const std::wstring s = (n ? L"\r\n" : L"") + line;
    SendMessageW(g.log, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(s.c_str()));
}

void WriteLogFile(const std::wstring& line) {
    if (g.logFile == INVALID_HANDLE_VALUE) return;
    const std::string u = upd::Narrow(line + L"\r\n");
    DWORD n = 0;
    WriteFile(g.logFile, u.data(), static_cast<DWORD>(u.size()), &n, nullptr);
}

void SetMarquee(bool on) {
    const LONG_PTR style = GetWindowLongPtrW(g.bar, GWL_STYLE);
    if (on == ((style & PBS_MARQUEE) != 0)) return;
    SetWindowLongPtrW(g.bar, GWL_STYLE, on ? (style | PBS_MARQUEE) : (style & ~PBS_MARQUEE));
    SendMessageW(g.bar, PBM_SETMARQUEE, on ? TRUE : FALSE, 30);
}

void UpdateDetail() {
    const ULONGLONG end = g.busy ? GetTickCount64() : g.finished;
    std::wstring s = g.percentText;
    if (g.started) s += (s.empty() ? L"" : L"    ") + Fill(Z(L"已用 {}", L"Elapsed {}"), {Elapsed(end - g.started)});
    SetText(g.detail, s);
}

void PostLine(const std::wstring& line) {
    {
        std::lock_guard<std::mutex> l(g.m);
        g.lines.push_back(line);
    }
    PostMessageW(g.wnd, kLineMsg, 0, 0);
}

void OnStage(const std::wstring& key) {
    g.lastStage = key;
    g.percentText.clear();
    if (key == L"done") {
        g.sawDone = true;
        return;
    }
    auto it = std::find(g.stages.begin(), g.stages.end(), key);
    if (it == g.stages.end()) it = g.stages.insert(g.stages.end(), key);
    const size_t i = static_cast<size_t>(it - g.stages.begin());
    SetText(g.status, Fill(Z(L"第 {} 步（共 {} 步）：{}", L"Step {} of {}: {}"), {Num(static_cast<long long>(i + 1)), Num(static_cast<long long>(g.stages.size())), StageText(key)}));
    SetMarquee(true);
    UpdateDetail();
    g.f.Relayout();
}

void OnLines() {
    std::deque<std::wstring> batch;
    {
        std::lock_guard<std::mutex> l(g.m);
        batch.swap(g.lines);
    }
    for (const std::wstring& line : batch) {
        WriteLogFile(line);
        if (line.rfind(L"##vgpu ", 0) == 0) {
            const std::wstring rest = line.substr(7);
            if (rest.rfind(L"stage ", 0) == 0) {
                OnStage(upd::Trimmed(rest.substr(6)));
            } else if (rest.rfind(L"percent ", 0) == 0) {
                wchar_t* end = nullptr;
                const double v = wcstod(rest.c_str() + 8, &end);
                SetMarquee(false);
                SendMessageW(g.bar, PBM_SETPOS, static_cast<WPARAM>(std::clamp(v, 0.0, 100.0) * 10), 0);
                wchar_t pct[32];
                swprintf_s(pct, L"%.1f%%", v);
                g.percentText = pct;
                const std::wstring what = upd::Trimmed(end ? end : L"");
                if (!what.empty()) g.percentText += L"  " + what;
                UpdateDetail();
            } else if (rest.rfind(L"error ", 0) == 0) {
                g.error = upd::Trimmed(rest.substr(6));
            }
            continue;
        }
        AppendLog(line);
        if (!upd::Trimmed(line).empty()) {
            g.tail.push_back(line);
            if (g.tail.size() > 8) g.tail.erase(g.tail.begin());
        }
    }
}

void ShowWorkButtons(bool working) {
    g.f.SetShow(kWork, g.btnCancel, working);
    g.f.SetShow(kWork, g.btnOpenVm, !working && !FindVmx(g.plan.vmDir).empty());
    g.f.SetShow(kWork, g.btnOpenLog, !working && !g.logPath.empty());
    g.f.SetShow(kWork, g.btnRetry, false);
    g.f.SetShow(kWork, g.btnFinish, !working);
}

struct Pre {
    bool unlock = false, reg = false, powerOff = false;
};

void Worker(Plan plan, Pre pre, HANDLE job, std::wstring scripts, setup::Vmware vm) {
    const auto say = [](const std::wstring& s) { PostLine(s); };
    int code = 0;
    if (pre.unlock) {
        say(Z(L"解锁 VMware 的 macOS 支持（vgpu-setup --unlock）……", L"Unlocking macOS support in VMware (vgpu-setup --unlock)…"));
        code = RunChild(SetupExe(), L"--unlock", upd::SelfDir(), {}, {}, job, say);
        if (code != 0) {
            say(L"##vgpu error " + std::wstring(Z(L"没能解锁 VMware（关掉 VMware 的窗口与所有虚拟机后重试）", L"VMware was not unlocked (close VMware and all virtual machines, then try again)")));
            PostMessageW(g.wnd, kDoneMsg, static_cast<WPARAM>(code ? code : 1), 0);
            return;
        }
    }
    if (pre.reg) {
        say(Z(L"登记 VMware-vGPU（vgpu-setup --register）……", L"Registering VMware-vGPU (vgpu-setup --register)…"));
        if (RunChild(SetupExe(), L"--register", upd::SelfDir(), {}, {}, job, say) != 0) {
            say(Z(L"警告：没能登记，装好的虚拟机开机没有显卡加速；之后在「VMware-vGPU 设置」里点「登记」。",
                  L"Warning: registration failed, so the virtual machine has no GPU acceleration; click Register in VMware-vGPU Settings later."));
        }
    }
    if (pre.powerOff) {
        say(Z(L"虚拟机开着：断电……", L"The virtual machine is running: powering it off…"));
        RunChild(upd::Join(vm.dir, L"vmrun.exe"), L"-T ws stop " + setup::Quote(FindVmx(plan.vmDir)) + L" hard", {}, {}, {}, job, say);
    }
    const std::wstring script = upd::Join(scripts, L"install-macos-vm.ps1");
    const std::wstring args = L"-NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -OutputFormat Text -File " + setup::Quote(script) + L" " +
                              ScriptArgs(plan);
    say(L"> powershell " + args);
    std::string input;
    if (plan.account) input = upd::Narrow(plan.password) + "\r\n";
    // 从 PowerShell 7 里起的向导带着 7 的模块路径，5.1 照它加载 7 的 Microsoft.PowerShell.Security 会失败
    // （「成员 AuditToString 已存在」、找不到 ConvertTo-SecureString）：去掉，让 5.1 按系统的设置自己算。
    code = RunChild(PowerShellExe(), args, scripts, {L"VGPU_PROGRESS=1", L"PSModulePath="}, input, job, say);
    SecureZeroMemory(input.data(), input.size());
    // 停止时把正在装的虚拟机也断电：不在 VMware 窗口里装时它在后台，用户看不到；「重试」从断在的那一步接着做。
    if (g.cancelled) {
        const std::wstring vmx = FindVmx(plan.vmDir);
        if (!vmx.empty() && VmIsRunning(vm, vmx)) {
            say(Z(L"断电正在装的虚拟机……", L"Powering off the virtual machine being installed…"));
            RunChild(upd::Join(vm.dir, L"vmrun.exe"), L"-T ws stop " + setup::Quote(vmx) + L" hard", {}, {}, {}, nullptr, say);
            g.poweredOff = true;
        }
    }
    PostMessageW(g.wnd, kDoneMsg, static_cast<WPARAM>(code), 0);
}

bool Preflight(const Plan& plan, Pre& pre) {
    g.vm = setup::FindVmware();
    if (!g.vm.found) {
        Message(Z(L"没找到 VMware Workstation：先装好它（本项目在 26.5 上测过）。", L"VMware Workstation was not found: install it first (this project is tested with 26.5)."));
        return false;
    }
    if (!upd::Exists(PowerShellExe()) || !upd::Exists(upd::Join(g.scripts, L"install-macos-vm.ps1"))) {
        Message(Fill(Z(L"没有 {}：VMware-vGPU 的包不完整，重新下载、解压或安装。", L"{} is missing: the VMware-vGPU package is incomplete; download, unpack or install it again."),
                     {upd::Join(g.scripts, L"install-macos-vm.ps1")}));
        return false;
    }
    if (plan.account) {
        wchar_t found[MAX_PATH];
        if (!SearchPathW(nullptr, L"ssh.exe", nullptr, MAX_PATH, found, nullptr)) {
            Message(Z(L"这台电脑没有 OpenSSH 客户端（向导经它登录虚拟机）：在「设置 > 系统 > 可选功能」里添加「OpenSSH 客户端」后再试。",
                      L"This computer has no OpenSSH client (the wizard signs in to the virtual machine with it): add \"OpenSSH Client\" in Settings > System > Optional features, then try again."));
            return false;
        }
    }
    std::wstring err;
    if (setup::UnlockState(g.vm, err) == 0) {
        // 解锁时 VMware 的窗口与虚拟机都要关着。
        for (std::wstring busy; !(busy = setup::VmwareBusy()).empty();) {
            if (MessageBoxW(g.wnd,
                            Fill(Z(L"要先解锁 VMware 的 macOS 支持（只做一次）：解锁时 VMware 要关着（{}）。\n\n关掉 VMware Workstation 的窗口与所有虚拟机后点「重试」。",
                                   L"VMware's macOS support must be unlocked first (once): VMware must be closed while it runs ({}).\n\nClose VMware Workstation and all virtual machines, then click Retry."),
                                 {busy})
                                .c_str(),
                            WindowText(g.wnd).c_str(), MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY) {
                return false;
            }
        }
        pre.unlock = true;
    }
    if (setup::RegisteredLauncher().empty()) {
        const int r = Ask(Z(L"VMware-vGPU 还没登记：虚拟机能装好，但开机没有显卡加速。现在登记吗（要管理员权限）？",
                            L"VMware-vGPU is not registered: the virtual machine can be installed, but it starts without GPU acceleration. Register now (needs administrator rights)?"),
                          MB_YESNOCANCEL);
        if (r == IDCANCEL) return false;
        pre.reg = r == IDYES;
    }
    if (plan.source == Source::Continue && plan.from != From::Stage && VmIsRunning(g.vm, FindVmx(plan.vmDir))) {
        const std::wstring q = plan.from == From::Install
                                   ? Z(L"这台虚拟机开着：要断电后从头安装 macOS。断电吗？", L"This virtual machine is running: it is powered off to install macOS from the start. Power it off?")
                                   : Z(L"这台虚拟机开着：收尾要先关机。断电吗？（macOS 空闲时断电一般无碍；也可以先在虚拟机里关机，再点「是」。）",
                                       L"This virtual machine is running: it must be off to finish. Power it off? (Cutting power is usually harmless while macOS is idle; or shut it down inside first, then click Yes.)");
        if (Ask(q, MB_YESNO) != IDYES) return false;
        pre.powerOff = true;
    }
    if (plan.source != Source::Continue) {
        const double vmFree = FreeBytes(plan.vmDir);
        const double need = plan.source == Source::Download || plan.source == Source::Package
                                ? (ExistingImage(plan.installerDir, plan.build).empty()
                                       ? (std::max)(0.0, 20 * kGB - PartialImageBytes(plan.installerDir, plan.build))
                                       : 0)
                                : 0;
        const double dlFree = need > 0 ? FreeBytes(plan.installerDir) : -1;
        std::vector<std::wstring> low;
        if (vmFree >= 0 && vmFree < 60 * kGB) low.push_back(Fill(Z(L"虚拟机的盘只剩 {}（装好的 macOS 约占 40 GB，之后还会增长）", L"the virtual machine's drive has only {} free (macOS takes about 40 GB and grows)"), {Gb(vmFree)}));
        // 系统盘要多留：装满了 Windows 自己会出问题。
        const bool sysDrive = need > 0 && OnSystemDrive(plan.installerDir);
        if (dlFree >= 0 && dlFree < need + (sysDrive ? 10 : 2) * kGB)
            low.push_back(sysDrive ? Fill(Z(L"安装盘的目录在系统盘上，只剩 {}（安装盘还要约 {}，系统盘还要留 10 GB；可以在第一页把安装盘换到别的盘）",
                                            L"the installer folder is on the system drive, which has only {} free (the installer needs about {} more, and the system drive should keep 10 GB; you can pick a folder on another drive on the first page)"),
                                          {Gb(dlFree), Gb(need)})
                                   : Fill(Z(L"安装盘的目录只剩 {}（安装盘还要约 {}）", L"the installer folder's drive has only {} free (the installer needs about {} more)"), {Gb(dlFree), Gb(need)}));
        if (!low.empty()) {
            std::wstring text = Z(L"空间可能不够：", L"There may not be enough space: ");
            for (size_t i = 0; i < low.size(); ++i) text += (i ? Z(L"；", L"; ") : L"") + low[i];
            text += Z(L"。仍然继续吗？", L". Continue anyway?");
            if (Ask(text, MB_YESNO) != IDYES) return false;
        }
    }
    return true;
}

void StartWork(const Plan& plan) {
    Pre pre;
    if (!Preflight(plan, pre)) return;
    g.plan = plan;
    g.stages = StagesOf(plan);
    g.lastStage.clear();
    g.error.clear();
    g.tail.clear();
    g.percentText.clear();
    g.sawDone = false;
    g.cancelled = false;
    g.poweredOff = false;
    g.succeeded = false;
    g.busy = true;
    g.started = GetTickCount64();
    g.finished = 0;
    SetText(g.log, L"");
    SetText(g.workHead, plan.source == Source::Continue ? Fill(Z(L"正在接着装 {}", L"Continuing {}"), {plan.name})
                                                         : Fill(Z(L"正在新建 {}", L"Creating {}"), {plan.name}));
    SetText(g.status, Z(L"准备……", L"Preparing…"));
    SendMessageW(g.bar, PBM_SETPOS, 0, 0);
    SetMarquee(true);
    // 日志：%LOCALAPPDATA%\VMware-vGPU\logs\new-macos-vm-<时间>.log
    if (g.logFile != INVALID_HANDLE_VALUE) CloseHandle(g.logFile);
    const std::wstring logs = upd::Join(KnownFolder(FOLDERID_LocalAppData), L"VMware-vGPU\\logs");
    upd::MakeDirs(logs);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf_s(name, L"new-macos-vm-%04u%02u%02u-%02u%02u%02u.log", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    g.logPath = upd::Join(logs, name);
    g.logFile = CreateFileW(g.logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (g.logFile != INVALID_HANDLE_VALUE) {
        DWORD n = 0;
        WriteFile(g.logFile, "\xEF\xBB\xBF", 3, &n, nullptr);
    }
    WriteLogFile(L"VMware-vGPU " + std::wstring(upd::InstalledVersion(upd::SelfDir()).empty() ? L"dev" : upd::InstalledVersion(upd::SelfDir())) + L"  " +
                 upd::Now() + L"  " + plan.vmDir);
    ShowWorkButtons(true);
    UpdateDetail();  // 先有文字：排版按文字定高度
    g.f.Go(kWork);
    SetTimer(g.wnd, kTimerElapsed, 1000, nullptr);
    if (g.job) CloseHandle(g.job);
    g.job = CreateJobObjectW(nullptr, nullptr);
    std::thread(Worker, plan, pre, g.job, g.scripts, g.vm).detach();
}

void OnDone(int code) {
    OnLines();
    g.busy = false;
    g.finished = GetTickCount64();
    KillTimer(g.wnd, kTimerElapsed);
    SetMarquee(false);
    if (g.job) {
        CloseHandle(g.job);
        g.job = nullptr;
    }
    if (g.logFile != INVALID_HANDLE_VALUE) {
        WriteLogFile(Fill(L"exit {}  {}", {Num(code), upd::Now()}));
        CloseHandle(g.logFile);
        g.logFile = INVALID_HANDLE_VALUE;
    }
    if (g.closeAfter) {
        DestroyWindow(g.wnd);
        return;
    }
    const Plan& p = g.plan;
    const bool ok = code == 0 && !g.cancelled;
    g.succeeded = ok;
    std::wstring head, text;
    if (ok) {
        SendMessageW(g.bar, PBM_SETPOS, 1000, 0);
        if (p.account && g.sawDone) {
            head = Z(L"macOS 虚拟机装好了", L"The macOS virtual machine is ready");
            text = Fill(Z(L"{} 已装好 macOS，账户 {}{}。在 VMware 里开机就有显卡加速。\n宿主机登录它：ssh -F \"{}\\ssh\\config\" vm",
                          L"{} has macOS installed with the account {}{}. It starts in VMware with GPU acceleration.\nSign in from this computer: ssh -F \"{}\\ssh\\config\" vm"),
                        {p.name, p.user, p.autoLogin ? std::wstring(Z(L"（开机自动登录）", L" (signs in automatically)")) : std::wstring(), p.vmDir});
        } else if (!p.account && !(p.source == Source::Continue && p.from == From::Finish)) {
            head = Z(L"macOS 装好了，停在设置助理", L"macOS is installed and waits at Setup Assistant");
            text = Z(L"在 VMware 的窗口里完成设置助理。之后关机，再运行本向导，选「接着装一台没装完的虚拟机」「只做收尾」，卸下安装盘、换上正式的引导盘。",
                     L"Finish Setup Assistant in VMware's window. Then shut the virtual machine down and run this wizard again with \"Continue an "
                     L"unfinished virtual machine\" and \"Only finish\" to remove the installer and put in the regular boot disk.");
        } else {
            head = Z(L"完成", L"Done");
            text = Fill(Z(L"{} 已收尾并开机。", L"{} is finished and started."), {p.name});
        }
        SetText(g.status, text);
    } else {
        std::wstring why = g.error;
        if (why.empty() && !g.tail.empty()) why = g.tail.back();
        if (why.empty()) why = Fill(Z(L"退出码 {}", L"exit code {}"), {Num(code)});
        head = g.cancelled ? Z(L"已停止", L"Stopped") : Z(L"没有装完", L"Not finished");
        if (!g.cancelled) {
            text = Fill(Z(L"失败：{}", L"Failed: {}"), {why});
        } else if (g.poweredOff) {
            text = Z(L"安装已停止，虚拟机已关机。", L"The installation was stopped and the virtual machine was powered off.");
        } else if (g.lastStage.empty() || g.lastStage == L"download") {
            // 还在下安装盘，虚拟机还没建。
            text = Z(L"安装已停止。下了一半的安装盘留着，接着下不用从头来。", L"The installation was stopped. The half-downloaded installer is kept, so the download goes on from where it stopped.");
        } else {
            text = Z(L"安装已停止。", L"The installation was stopped.");
        }
        Plan retry = p;
        std::wstring whyNot;
        const bool canRetry = RetryPlan(retry, g.lastStage, whyNot);
        text += L"\n" + (canRetry ? std::wstring(Z(L"点「重试」从断在的那一步接着做；经过见日志。", L"Click Retry to continue from the step that stopped; the log has the details."))
                                  : whyNot);
        SetText(g.status, text);
        ShowWorkButtons(false);
        g.f.SetShow(kWork, g.btnRetry, canRetry);
        SetText(g.workHead, head);
        UpdateDetail();
        g.f.Relayout();
        return;
    }
    SetText(g.workHead, head);
    ShowWorkButtons(false);
    UpdateDetail();
    g.f.Relayout();
}

void Retry() {
    Plan p = g.plan;
    std::wstring why;
    if (!RetryPlan(p, g.lastStage, why)) {
        Message(why);
        return;
    }
    StartWork(p);
}

void Cancel(bool close) {
    if (!g.busy) {
        DestroyWindow(g.wnd);
        return;
    }
    if (Ask(close ? Z(L"安装还没完成。停止并关闭向导吗？", L"The installation is not finished. Stop it and close the wizard?")
                  : Z(L"停止安装吗？之后可以点「重试」从断在的那一步接着做。", L"Stop the installation? You can click Retry later to continue from that step."),
            MB_YESNO) != IDYES) {
        return;
    }
    g.cancelled = true;
    g.closeAfter = close;
    SetText(g.status, Z(L"正在停止……", L"Stopping…"));
    if (g.job) CancelJob(g.job);
}

// ---- 建各页 ----

HWND Label(const std::wstring& t) { return g.f.Label(t); }
HWND Edit(const std::wstring& t, int id = 0, DWORD style = 0) { return g.f.Edit(t, id, style); }
HWND Button(const std::wstring& t, int id, bool def = false) { return g.f.Button(t, id, def); }

void BuildSource() {
    const Page p = kSource;
    g.srcHead = g.f.Heading(Z(L"新建 macOS 虚拟机", L"New macOS virtual machine"));
    g.srcIntro = Label(Z(L"向导下载 macOS（或用你已有的安装盘）、建好虚拟机并全自动装好：建账户、跳过设置助理、装好声卡驱动，开机就有显卡加速。"
                         L"全程约一小时，中间不用动手。",
                         L"The wizard downloads macOS (or uses an installer you have), creates the virtual machine and installs it for you: it "
                         L"creates the account, skips Setup Assistant and installs the sound driver, and the virtual machine starts with GPU "
                         L"acceleration. It takes about an hour without your help."));
    std::vector<std::wstring> warns;
    std::wstring err;
    if (!g.vm.found) {
        warns.push_back(Z(L"没找到 VMware Workstation：先装好它（本项目在 26.5 上测过）。", L"VMware Workstation was not found: install it first (this project is tested with 26.5)."));
    } else if (setup::UnlockState(g.vm, err) == 0) {
        warns.push_back(Z(L"VMware 还没解锁 macOS 支持：开始时会解锁，那时要关掉 VMware 的窗口与所有虚拟机。",
                          L"VMware's macOS support is not unlocked yet: it is unlocked when you start, and VMware and all virtual machines must be closed then."));
    }
    if (setup::RegisteredLauncher().empty()) {
        warns.push_back(Z(L"VMware-vGPU 还没登记：开始时会问要不要登记（不登记的虚拟机开机没有显卡加速）。",
                          L"VMware-vGPU is not registered: you are asked to register when you start (without it, virtual machines have no GPU acceleration)."));
    }
    std::wstring warnText;
    for (const std::wstring& s : warns) warnText += (warnText.empty() ? L"• " : L"\n• ") + s;
    g.srcWarn = Label(warnText);
    g.srcBox = g.f.GroupBox(Z(L"macOS 从哪儿来", L"Where macOS comes from"));
    const wchar_t* names[4] = {Z(L"从 Apple 下载（推荐）", L"Download from Apple (recommended)"),
                               Z(L"用下载工具下好的 InstallAssistant.pkg", L"Use an InstallAssistant.pkg from a download manager"),
                               Z(L"用已有的离线安装盘（.img）", L"Use an offline installer you have (.img)"),
                               Z(L"接着装一台没装完的虚拟机", L"Continue an unfinished virtual machine")};
    for (int i = 0; i < 4; ++i) g.radios[i] = g.f.RadioButton(names[i], kIdRadio + i, i == 0);
    SetChecked(g.radios[0], true);

    g.verLabel = Label(Z(L"macOS 版本：", L"macOS version:"));
    // 单选框的组到这里为止（方向键只在四个来源间移动）
    SetWindowLongPtrW(g.verLabel, GWL_STYLE, GetWindowLongPtrW(g.verLabel, GWL_STYLE) | WS_GROUP);
    g.verCombo = g.f.ComboBox(kIdVersion);
    g.copyUrl = Button(Z(L"复制下载地址(&C)", L"&Copy URL"), kIdCopyUrl);
    g.chkOlder = g.f.CheckBox(Z(L"显示更早的 macOS（没有测过显卡加速）", L"Show older macOS versions (GPU acceleration not tested)"), kIdOlder);
    g.listLink = g.f.Ctl(WC_LINK, L"", LWS_TRANSPARENT, kIdLink);
    g.pkgLabel = Label(Z(L"下好的 pkg：", L"Downloaded pkg:"));
    g.pkgEdit = Edit(L"");
    g.pkgBrowse = Button(Z(L"浏览(&B)…", L"&Browse…"), kIdPkgBrowse);
    g.dirLabel = Label(Z(L"安装盘放在：", L"Installers go to:"));
    g.dirEdit = Edit(DefaultInstallerDir());
    g.dirBrowse = Button(Z(L"浏览(&R)…", L"B&rowse…"), kIdDirBrowse);
    g.dirNote = Label(L"");
    g.imgLabel = Label(Z(L"离线安装盘：", L"Offline installer:"));
    g.imgEdit = Edit(L"", kIdImgEdit);
    g.imgBrowse = Button(Z(L"浏览(&B)…", L"&Browse…"), kIdImgBrowse);
    g.imgNote = Label(Z(L"reims-util 或本向导做的 macOS-<名字>-<版本>-<build>-offline-installer.img；只读，不会被改动。",
                        L"A macOS-<name>-<version>-<build>-offline-installer.img made by reims-util or this wizard; it is only read, never changed."));
    g.vmDirLabel = Label(Z(L"虚拟机目录：", L"Virtual machine folder:"));
    g.vmDirEdit = Edit(L"", kIdVmDirEdit);
    g.vmDirBrowse = Button(Z(L"浏览(&B)…", L"&Browse…"), kIdVmDirBrowse);
    g.stepLabel = Label(Z(L"从哪一步：", L"Continue from:"));
    g.stepCombo = g.f.ComboBox(kIdStep);
    for (const wchar_t* s : {Z(L"安装 macOS（还没装完 macOS）", L"Installing macOS (macOS is not installed yet)"),
                             Z(L"放首次开机的配置（macOS 已装好，停在设置助理或开过机）", L"Preparing the first start (macOS is installed and waits at Setup Assistant, or has started)"),
                             Z(L"只做收尾（卸下安装盘、换上正式的引导盘）", L"Only finish (remove the installer and put in the regular boot disk)")}) {
        SendMessageW(g.stepCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
    }
    SendMessageW(g.stepCombo, CB_SETCURSEL, 0, 0);
    g.resumeNote = Label(Z(L"断在哪一步就从哪一步接着做；向导的日志与虚拟机目录里的 console.log 记着做到了哪儿。",
                           L"Continue from the step that stopped; the wizard's log and console.log in the virtual machine folder show how far it got."));

    g.f.Add(p, Item::Head, g.srcHead);
    g.f.Add(p, Item::Text, g.srcIntro);
    g.f.Add(p, Item::Text, g.srcWarn, !warns.empty());
    g.f.Add(p, Item::GroupBegin, nullptr);
    for (HWND r : g.radios) g.f.Add(p, Item::Radio, r);
    g.f.Add(p, Item::GroupEnd, g.srcBox);
    g.f.AddRow(p, g.verLabel, g.verCombo, g.copyUrl);
    g.f.Add(p, Item::Check, g.chkOlder);
    g.f.Add(p, Item::Text, g.listLink);
    g.f.AddRow(p, g.pkgLabel, g.pkgEdit, g.pkgBrowse).show = false;
    g.f.AddRow(p, g.dirLabel, g.dirEdit, g.dirBrowse);
    g.f.Add(p, Item::Text, g.dirNote);
    g.f.AddRow(p, g.imgLabel, g.imgEdit, g.imgBrowse).show = false;
    g.f.Add(p, Item::Text, g.imgNote, false);
    g.f.AddRow(p, g.vmDirLabel, g.vmDirEdit, g.vmDirBrowse).show = false;
    g.f.AddRow(p, g.stepLabel, g.stepCombo).show = false;
    g.f.Add(p, Item::Text, g.resumeNote, false);
    g.btnNext1 = Button(Z(L"下一步(&N) >", L"&Next >"), IDOK, true);
    g.f.AddButton(p, g.btnNext1);
    g.f.AddButton(p, Button(Z(L"取消", L"Cancel"), IDCANCEL));
    // 第一页的说明（离线安装盘的目录）
    SetText(g.dirNote, Z(L"做好的离线安装盘约 20 GB，留在这里，下次新建虚拟机直接用。", L"The offline installer takes about 20 GB and stays here for the next virtual machine."));
    // 已有的离线安装盘：缺省取安装盘目录里最新的一个
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(upd::Join(DefaultInstallerDir(), L"*-offline-installer.img").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        std::wstring best;
        FILETIME bestTime{};
        do {
            if (CompareFileTime(&fd.ftLastWriteTime, &bestTime) > 0) {
                bestTime = fd.ftLastWriteTime;
                best = fd.cFileName;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        if (!best.empty()) SetText(g.imgEdit, upd::Join(DefaultInstallerDir(), best));
    }
}

void BuildVm() {
    const Page p = kVm;
    g.vmHead = g.f.Heading(Z(L"虚拟机", L"Virtual machine"));
    g.nameLabel = Label(Z(L"名称：", L"Name:"));
    g.nameEdit = Edit(L"macOS", kIdName);
    g.locLabel = Label(Z(L"位置：", L"Location:"));
    g.locEdit = Edit(DefaultVmFolder(), kIdLocation);
    g.locBrowse = Button(Z(L"浏览(&B)…", L"&Browse…"), kIdLocBrowse);
    g.pathNote = Label(L"");
    g.memLabel = Label(Z(L"内存（MB）：", L"Memory (MB):"));
    g.memEdit = Edit(Num(kMinMemoryMB), 0, ES_NUMBER);
    g.coreLabel = Label(Z(L"处理器核数：", L"Processor cores:"));
    g.coreCombo = g.f.ComboBox(0);
    for (const wchar_t* c : {L"4", L"6", L"8", L"10", L"12", L"16"}) SendMessageW(g.coreCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(c));
    SendMessageW(g.coreCombo, CB_SETCURSEL, 2, 0);
    g.diskLabel = Label(Z(L"磁盘（GB）：", L"Disk (GB):"));
    g.diskEdit = Edit(L"128", 0, ES_NUMBER);
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    const long long hostGb = static_cast<long long>((ms.ullTotalPhys + (1ull << 29)) >> 30);
    const long long cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    g.hwNote = Label(Fill(Z(L"这台电脑有 {} GB 内存、{} 个逻辑处理器。内存至少 8192 MB（显卡加速用到 8 GB 以内的一段内存）；"
                            L"「关于本机」按核数显示处理器名，Apple 的表里只有 6、8、10 核。磁盘按用量增长。",
                            L"This computer has {} GB of memory and {} logical processors. Memory must be at least 8192 MB (GPU acceleration "
                            L"uses memory below 8 GB); About This Mac names the processor by its core count, and Apple's list only has 6, 8 "
                            L"and 10 cores. The disk grows as it is used."),
                          {Num(hostGb), Num(cpus)}));
    g.langLabel = Label(Z(L"macOS 的语言：", L"macOS language:"));
    g.langCombo = g.f.ComboBox(0, true);
    SendMessageW(g.langCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"简体中文 — zh-Hans:252"));
    SendMessageW(g.langCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"English — en-US:0"));
    SendMessageW(g.langCombo, CB_SETCURSEL, zh ? 0 : 1, 0);
    SendMessageW(g.langCombo, CB_SETEDITSEL, 0, MAKELPARAM(-1, 0));
    g.langNote = Label(Z(L"安装器与 macOS 用的语言。别的语言直接填 OpenCore 的 prev-lang:kbd，如 de:252；键盘号保持 252，即 ABC 键盘，"
                         L"安装时要经它输入命令。",
                         L"The language of the installer and of macOS. For another language type OpenCore's prev-lang:kbd, such as de:252; "
                         L"keep keyboard 252 (ABC), which the installation types its commands with."));
    g.chkGui = g.f.CheckBox(Z(L"在 VMware 的窗口里显示安装过程", L"Show the installation in VMware's window"), 0);
    SetChecked(g.chkGui, true);
    g.advBox = g.f.GroupBox(Z(L"高级", L"Advanced"));
    g.vncLabel = Label(Z(L"VNC 端口：", L"VNC port:"));
    g.vncEdit = Edit(L"5971", 0, ES_NUMBER);
    g.connLabel = Label(Z(L"下载连接数：", L"Download connections:"));
    g.connEdit = Edit(L"8", 0, ES_NUMBER);
    g.chkSerial = g.f.CheckBox(Z(L"装好后保留串口日志（console.log，排查问题用）", L"Keep the serial log (console.log) after installing, for troubleshooting"), 0);

    g.f.Add(p, Item::Head, g.vmHead);
    g.f.AddRow(p, g.nameLabel, g.nameEdit);
    g.f.AddRow(p, g.locLabel, g.locEdit, g.locBrowse);
    g.f.Add(p, Item::Text, g.pathNote);
    g.f.AddRow(p, g.memLabel, g.memEdit, nullptr, 120);
    g.f.AddRow(p, g.coreLabel, g.coreCombo, nullptr, 120);
    g.f.AddRow(p, g.diskLabel, g.diskEdit, nullptr, 120);
    g.f.Add(p, Item::Text, g.hwNote);
    g.f.AddRow(p, g.langLabel, g.langCombo, nullptr, 260);
    g.f.Add(p, Item::Text, g.langNote);
    g.f.Add(p, Item::Check, g.chkGui);
    g.f.Add(p, Item::GroupBegin, nullptr);
    g.f.AddRow(p, g.vncLabel, g.vncEdit, nullptr, 120);
    g.f.AddRow(p, g.connLabel, g.connEdit, nullptr, 120);
    g.f.Add(p, Item::Check, g.chkSerial);
    g.f.Add(p, Item::GroupEnd, g.advBox);
    g.btnBack2 = Button(Z(L"< 上一步(&B)", L"< &Back"), kIdBack);
    g.btnNext2 = Button(Z(L"下一步(&N) >", L"&Next >"), IDOK, true);
    g.f.AddButton(p, g.btnBack2);
    g.f.AddButton(p, g.btnNext2);
    g.f.AddButton(p, Button(Z(L"取消", L"Cancel"), IDCANCEL));
    UpdatePathNote();
}

void BuildAccount() {
    const Page p = kAccount;
    g.accHead = g.f.Heading(Z(L"macOS 账户", L"macOS account"));
    g.chkAuto = g.f.CheckBox(L"", kIdAuto);
    SetChecked(g.chkAuto, true);
    wchar_t win[256] = {};
    DWORD n = ARRAYSIZE(win);
    GetUserNameW(win, &n);
    g.userLabel = Label(Z(L"账户名：", L"Account name:"));
    g.userEdit = Edit(SuggestUser(win));
    g.fullLabel = Label(Z(L"全名：", L"Full name:"));
    g.fullEdit = Edit(PrintableAscii(win) ? std::wstring(win) : SuggestUser(win));
    g.passLabel = Label(Z(L"密码：", L"Password:"));
    g.passEdit = Edit(L"", 0, ES_PASSWORD);
    g.pass2Label = Label(Z(L"确认密码：", L"Confirm password:"));
    g.pass2Edit = Edit(L"", 0, ES_PASSWORD);
    g.chkAutoLogin = g.f.CheckBox(Z(L"开机自动登录这个账户", L"Sign in to this account automatically at startup"), 0);
    SetChecked(g.chkAutoLogin, true);
    g.accNote = Label(Z(L"账户名只能用小写字母、数字与 _ . -；全名与密码只能用英文键盘上的字符（安装时经 VMware 的虚拟键盘输入）。"
                        L"密码只交给安装脚本，向导不保存。装好后宿主机可以用虚拟机目录里的 ssh\\config 免密登录它。",
                        L"The account name may use lowercase letters, digits and _ . - only; the full name and password may only use "
                        L"characters on an English keyboard (they are typed through VMware's virtual keyboard). The password is only "
                        L"handed to the install script, never saved. Afterwards this computer can sign in without a password through "
                        L"ssh\\config in the virtual machine folder."));
    g.noAccNote = Label(L"");
    g.f.Add(p, Item::Head, g.accHead);
    g.f.Add(p, Item::Check, g.chkAuto);
    g.f.AddRow(p, g.userLabel, g.userEdit, nullptr, 260);
    g.f.AddRow(p, g.fullLabel, g.fullEdit, nullptr, 260);
    g.f.AddRow(p, g.passLabel, g.passEdit, nullptr, 260);
    g.f.AddRow(p, g.pass2Label, g.pass2Edit, nullptr, 260);
    g.f.Add(p, Item::Check, g.chkAutoLogin);
    g.f.Add(p, Item::Text, g.accNote);
    g.f.Add(p, Item::Text, g.noAccNote, false);
    g.btnBack3 = Button(Z(L"< 上一步(&B)", L"< &Back"), kIdBack);
    g.btnStart = Button(Z(L"开始(&S)", L"&Start"), IDOK, true);
    g.f.AddButton(p, g.btnBack3);
    g.f.AddButton(p, g.btnStart);
    g.f.AddButton(p, Button(Z(L"取消", L"Cancel"), IDCANCEL));
}

void BuildWork() {
    const Page p = kWork;
    g.workHead = g.f.Heading(L"");
    g.status = Label(L"");
    g.detail = Label(L"");
    g.bar = g.f.Ctl(PROGRESS_CLASSW, L"", 0);
    SendMessageW(g.bar, PBM_SETRANGE32, 0, 1000);
    g.log = g.f.Ctl(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP, 0, WS_EX_CLIENTEDGE);
    SendMessageW(g.log, EM_SETLIMITTEXT, 0, 0);
    g.f.Add(p, Item::Head, g.workHead);
    g.f.Add(p, Item::Text, g.status);
    g.f.Add(p, Item::Text, g.detail);
    g.f.Add(p, Item::Bar, g.bar);
    g.f.AddBlock(p, g.log, 230);
    g.btnOpenVm = Button(Z(L"在 VMware 中打开(&O)", L"&Open in VMware"), kIdOpenVm);
    g.btnOpenLog = Button(Z(L"打开日志(&L)", L"Open &log"), kIdOpenLog);
    g.btnRetry = Button(Z(L"重试(&R)", L"&Retry"), kIdRetry);
    g.btnCancel = Button(Z(L"停止", L"Stop"), IDCANCEL);
    g.btnFinish = Button(Z(L"完成(&F)", L"&Finish"), IDOK, true);
    for (HWND b : {g.btnOpenVm, g.btnOpenLog, g.btnRetry, g.btnCancel, g.btnFinish}) g.f.AddButton(p, b, false);
}

void Next() {
    switch (CurrentPage()) {
        case kSource:
            if (!CheckSource()) return;
            if (SelectedSource() == Source::Continue) {
                PrefillContinueUser();
                UpdateAccount();
                g.f.Go(kAccount);
            } else {
                SetDefaultName();
                UpdateAccount();
                g.f.Go(kVm);
            }
            break;
        case kVm:
            if (CheckVm()) g.f.Go(kAccount);
            break;
        case kAccount:
            if (CheckAccount()) StartWork(CollectPlan());
            break;
        case kWork:
            if (!g.busy) DestroyWindow(g.wnd);
            break;
        default: break;
    }
}

void Back() {
    if (CurrentPage() == kVm) g.f.Go(kSource);
    else if (CurrentPage() == kAccount) g.f.Go(SelectedSource() == Source::Continue ? kSource : kVm);
}

void OnCommand(int id, int code, HWND ctl) {
    switch (id) {
        case IDOK: Next(); return;
        case IDCANCEL:
            if (CurrentPage() == kWork) Cancel(false);
            else DestroyWindow(g.wnd);
            return;
        case kIdBack: Back(); return;
        case kIdCopyUrl: CopyUrl(); return;
        case kIdOlder:
            if (code == BN_CLICKED) {
                FillVersions();
                SetDefaultName();
                UpdateListStatus();
            }
            return;
        case kIdVersion:
            if (code == CBN_SELCHANGE) {
                g.copied.clear();
                SetDefaultName();
                UpdateListStatus();
            }
            return;
        case kIdStep:
            if (code == CBN_SELCHANGE) UpdateAccount();
            return;
        case kIdAuto:
            if (code == BN_CLICKED) UpdateAccount();
            return;
        case kIdName:
            if (code == EN_CHANGE) UpdatePathNote();
            return;
        case kIdLocation:
            if (code == EN_CHANGE) UpdatePathNote();
            return;
        case kIdImgEdit:
            if (code == EN_CHANGE) SetDefaultName();
            return;
        case kIdOpenVm: {
            const std::wstring vmx = FindVmx(g.plan.vmDir);
            if (!vmx.empty()) ShellExecuteW(g.wnd, L"open", vmx.c_str(), nullptr, g.plan.vmDir.c_str(), SW_SHOWNORMAL);
            return;
        }
        case kIdOpenLog:
            if (!g.logPath.empty()) ShellExecuteW(g.wnd, L"open", g.logPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return;
        case kIdRetry: Retry(); return;
        case kIdPkgBrowse:
        case kIdDirBrowse:
        case kIdImgBrowse:
        case kIdVmDirBrowse:
        case kIdLocBrowse: Browse(id); return;
        default: break;
    }
    if (id >= kIdRadio && id < kIdRadio + 4 && code == BN_CLICKED) UpdateSource();
    (void)ctl;
}

// 又打开了一次向导（开始菜单、VMware 的提醒）：装完停在完成页的回到第一页，好再建一台；正在装的、停在失败或停止页
// （有「重试」）的照旧。
void OnReopen() {
    if (g.busy || CurrentPage() != kWork || !g.succeeded) return;
    for (HWND h : {g.passEdit, g.pass2Edit}) SetWindowTextW(h, L"");
    SecureZeroMemory(g.plan.password.data(), g.plan.password.size() * sizeof(wchar_t));
    g.plan.password.clear();
    UpdateSource();
    UpdateAccount();
    g.f.Go(kSource);
}

LRESULT CALLBACK WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND: OnCommand(LOWORD(wp), HIWORD(wp), reinterpret_cast<HWND>(lp)); return 0;
        case WM_NOTIFY: {
            const auto* n = reinterpret_cast<const NMHDR*>(lp);
            if (n->idFrom == static_cast<UINT_PTR>(kIdLink) && (n->code == NM_CLICK || n->code == NM_RETURN)) LoadList();
            return 0;
        }
        case WM_TIMER:
            if (wp == kTimerElapsed) UpdateDetail();
            return 0;
        case kListMsg: OnList(reinterpret_cast<ListResult*>(lp)); return 0;
        case kLineMsg: OnLines(); return 0;
        case kDoneMsg: OnDone(static_cast<int>(wp)); return 0;
        case kReopenMsg: OnReopen(); return 0;
        case WM_DPICHANGED: g.f.OnDpiChanged(wp, lp); return 0;
        case WM_CTLCOLORSTATIC:
            if (reinterpret_cast<HWND>(lp) == g.log) {
                SetBkColor(reinterpret_cast<HDC>(wp), GetSysColor(COLOR_WINDOW));
                return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
            }
            break;
        case WM_CLOSE: Cancel(true); return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

int Gui(HINSTANCE inst, int show) {
    const HANDLE one = CreateMutexW(nullptr, FALSE, L"Local\\VMware-vGPU-new-macos-vm");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (const HWND other = FindWindowW(kClass, nullptr)) {
            PostMessageW(other, kReopenMsg, 0, 0);
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS | ICC_LINK_CLASS};
    InitCommonControlsEx(&icc);
    g.vm = setup::FindVmware();
    g.scripts = ScriptsDir();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(static_cast<INT_PTR>(COLOR_BTNFACE + 1));
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    POINT cursor{};
    GetCursorPos(&cursor);
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY), &mi);
    g.wnd = CreateWindowExW(0, kClass, Z(L"VMware-vGPU 新建 macOS 虚拟机", L"VMware-vGPU New macOS VM"), WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                            mi.rcWork.left + 64, mi.rcWork.top + 64, 320, 240, nullptr, nullptr, inst, nullptr);
    if (!g.wnd) return 1;
    g.f.width = 640;
    g.f.Init(g.wnd, kPageCount);
    BuildSource();
    BuildVm();
    BuildAccount();
    BuildWork();
    g.f.UseFontsAndIcon();
    SendMessageW(g.langCombo, CB_SETEDITSEL, 0, MAKELPARAM(-1, 0));  // 换字体后可编辑的下拉框会全选它的文字
    UpdateAccount();
    UpdateSource();
    g.f.page = kSource;
    g.f.Go(kSource);
    ShowWindow(g.wnd, show);
    LoadList();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(g.wnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    // 密码不留在内存里
    for (HWND h : {g.passEdit, g.pass2Edit}) {
        if (IsWindow(h)) SetWindowTextW(h, L"");
    }
    SecureZeroMemory(g.plan.password.data(), g.plan.password.size() * sizeof(wchar_t));
    if (one) CloseHandle(one);
    return static_cast<int>(msg.wParam);
}

// ---------------------------------------------------------------------------------------------
// 自测（scripts\build.ps1 -Test 跑）

int SelfTest() {
    int failed = 0;
    const auto check = [&](bool ok, const std::wstring& what) {
        if (!ok) {
            ++failed;
            Out(L"FAIL " + what);
        }
    };
    // VMware 向导的那行字
    for (const wchar_t* s : {L"已检测到 macOS 26。", L"macOS 26 detected.", L"macOS 15 が検出されました。", L"macOS 14 détecté.",
                             L"Se ha detectado macOS 13.", L"已检测到 Mac OS X 10.7。", L"OS X 10.11 detected."}) {
        check(IsMacDetected(s), std::wstring(L"detect ") + s);
    }
    for (const wchar_t* s : {L"已检测到 Windows 11 x64。", L"macOS 26", L"无法检测映像中的操作系统。您将需要指定要安装的操作系统。", L"该操作系统将使用简易安装。",
                             L"Ubuntu 64-bit detected.", L""}) {
        check(!IsMacDetected(s), std::wstring(L"not detect ") + s);
    }
    // reims-util 的列表
    std::vector<Release> list;
    std::wstring err;
    check(!ParseListLine(L"{\"event\":\"step\",\"message\":\"Reading\"}", list, err), L"list step line");
    check(ParseListLine(L"{\"event\":\"done\",\"result\":[{\"product\":\"142-76409\",\"title\":\"macOS Tahoe\",\"version\":\"26.7.5\",\"build\":\"25G450\","
                        L"\"posted\":\"2026-12-21\",\"size\":18389700804,\"url\":\"https://x/InstallAssistant.pkg\"},{\"product\":\"1\",\"title\":\"macOS Sequoia\","
                        L"\"version\":\"15.8.5\",\"build\":\"24H350\",\"posted\":\"2026-12-21\",\"size\":15653327810,\"url\":\"https://y\"}]}",
                        list, err) &&
              err.empty() && list.size() == 2 && list[0].Major() == 26 && list[1].Major() == 15 && list[0].VmName() == L"macOS Tahoe 26.7.5",
          L"list done line");
    list.clear();
    check(ParseListLine(L"{\"event\":\"error\",\"message\":\"offline\"}", list, err) && err == L"offline" && list.empty(), L"list error line");
    check(NameFromImage(L"D:\\x\\macOS-Tahoe-26.7.3-25G342-offline-installer.img") == L"macOS Tahoe 26.7.3", L"name from image");
    check(NameFromImage(L"Tahoe-26.7.3-25G342.img") == L"macOS Tahoe 26.7.3", L"name from short image");
    check(NameFromImage(L"my-mac.img") == L"macOS my mac" && NameFromImage(L"macOS_Sequoia.img") == L"macOS Sequoia", L"name from other image");
    check(LooksLikeBuild(L"25G342") && LooksLikeBuild(L"20G1443") && LooksLikeBuild(L"22A5266r") && !LooksLikeBuild(L"26.7.3") && !LooksLikeBuild(L"Tahoe"),
          L"build numbers");
    // 输入的规则
    check(ValidUser(L"jk") && ValidUser(L"_a.b-c9") && !ValidUser(L"Jk") && !ValidUser(L"1a") && !ValidUser(L"") && !ValidUser(L"a b"), L"user names");
    check(PrintableAscii(L"Pass word!~") && !PrintableAscii(L"密码") && !PrintableAscii(L""), L"ascii");
    check(ValidLanguage(L"zh-Hans:252") && ValidLanguage(L"en-US:0") && ValidLanguage(L"de:252") && !ValidLanguage(L"zh-Hans") && !ValidLanguage(L":1"),
          L"languages");
    check(SuggestUser(L"JK") == L"jk" && SuggestUser(L"张三") == L"user" && SuggestUser(L"John Smith") == L"john_smith", L"suggest user");
    check(BadFileName(L"a/b") && BadFileName(L"x.") && !BadFileName(L"macOS Tahoe 26.7.5"), L"file names");
    // 命令行：参数原样到脚本，密码不在里面
    Plan p;
    p.build = L"25G450";
    p.installerDir = L"C:\\Users\\a b\\AppData\\Local\\VMware-vGPU\\installers";
    p.vmDir = L"D:\\Virtual Machines\\macOS Tahoe 26.7.5";
    p.name = L"macOS Tahoe 26.7.5";
    p.language = L"zh-Hans:252";
    p.user = L"jk";
    p.full = L"J K";
    p.password = L"s3cret pass";
    const std::wstring args = ScriptArgs(p);
    check(args.find(L"s3cret") == std::wstring::npos && args.find(L"-PasswordStdin") != std::wstring::npos && args.find(L"-AutoLogin") != std::wstring::npos,
          L"args without password");
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW((L"x.ps1 " + args).c_str(), &argc);
    std::map<std::wstring, std::wstring> named;
    for (int i = 1; argv && i + 1 < argc; ++i) {
        if (argv[i][0] == L'-' && argv[i + 1][0] != L'-') named[argv[i]] = argv[i + 1];
    }
    if (argv) LocalFree(argv);
    check(named[L"-Path"] == p.vmDir && named[L"-InstallerDir"] == p.installerDir && named[L"-Version"] == L"25G450" && named[L"-FullName"] == L"J K" &&
              named[L"-Name"] == p.name,
          L"args round trip");
    check(StagesOf(p).size() == 6 && StagesOf(p).front() == L"download", L"stages download");
    Plan c = p;
    c.source = Source::Continue;
    c.from = From::Finish;
    check(StagesOf(c).size() == 1 && ScriptArgs(c).find(L"-Finish") != std::wstring::npos && ScriptArgs(c).find(L"-Version") == std::wstring::npos, L"stages finish");
    c.from = From::Stage;
    check(StagesOf(c).size() == 3 && ScriptArgs(c).find(L"-Stage") != std::wstring::npos, L"stages stage");
    Plan noAcc = p;
    noAcc.account = false;
    noAcc.source = Source::Image;
    check(StagesOf(noAcc).size() == 2 && ScriptArgs(noAcc).find(L"-UserName") == std::wstring::npos, L"stages without account");
    // 重试从哪儿接着做
    std::wstring why;
    Plan r = p;
    check(RetryPlan(r, L"download", why) && r.source == Source::Download, L"retry download");
    r = p;
    check(RetryPlan(r, L"install", why) && r.source == Source::Continue && r.from == From::Install, L"retry install");
    r = p;
    check(RetryPlan(r, L"firstboot", why) && r.from == From::Stage, L"retry firstboot");
    r = p;
    check(RetryPlan(r, L"finish", why) && r.from == From::Finish, L"retry finish");
    r = p;
    check(!RetryPlan(r, L"done", why), L"retry done");
    // 环境：加上 VGPU_PROGRESS=1，只一份，去掉 PSModulePath，按名字排好
    SetEnvironmentVariableW(L"PSModulePath", L"C:\\x");
    const std::wstring block = EnvBlock({L"VGPU_PROGRESS=1", L"PSModulePath="});
    int found = 0;
    std::wstring prev;
    bool sorted = true;
    for (const wchar_t* e = block.c_str(); *e; e += wcslen(e) + 1) {
        if (_wcsnicmp(e, L"VGPU_PROGRESS=", 14) == 0) found += wcscmp(e, L"VGPU_PROGRESS=1") == 0 ? 1 : 100;
        if (_wcsnicmp(e, L"PSModulePath=", 13) == 0) found += 100;
        if (!prev.empty() && CompareStringOrdinal(prev.c_str(), -1, e, -1, TRUE) == CSTR_GREATER_THAN) sorted = false;
        prev = e;
    }
    check(found == 1 && sorted, L"environment block");
    // 子进程的输出与标准输入
    std::vector<std::wstring> lines;
    const int code = RunChild(SystemExe(L"cmd.exe"), L"/d /c \"set /p X= & call echo got %X% & exit /b 7\"", {}, {}, "hello\r\n", nullptr,
                              [&](const std::wstring& l) { lines.push_back(l); });
    check(code == 7 && !lines.empty() && lines.back().find(L"got hello") != std::wstring::npos, L"run child");
    Out(failed ? L"self-test: " + Num(failed) + L" failed" : std::wstring(L"self-test: ok"));
    return failed ? 1 : 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    zh = setup::Chinese();
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> a;
    for (int i = 1; argv && i < argc; ++i) a.push_back(argv[i]);
    if (argv) LocalFree(argv);
    const auto has = [&](const wchar_t* f) { return std::any_of(a.begin(), a.end(), [f](const std::wstring& x) { return _wcsicmp(x.c_str(), f) == 0; }); };
    if (has(L"--self-test")) return SelfTest();
    if (has(L"--watch")) return Watch(inst);
    if (has(L"--test-fake-wizard")) return FakeWizard(inst);
    return Gui(inst, show);
}
