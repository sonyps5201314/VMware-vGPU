// vgpu_update.cpp：VMware-vGPU 的更新。
//
// 三种用法：
//  - 开始菜单的「VMware-vGPU 更新」（不带参数）：设置窗口，选更新方式、看当前与最新版本、立即检查或安装。
//  - 启动器在 macOS 虚拟机开机时拉起 `vgpu-update --background <.vmx>`（不等它）：按用户选的方式在后台检查——
//      prompt（缺省）  有新版本就弹通知，按「立即更新」才装；「跳过此版本」记下这个版本以后不再提示；
//      auto            直接下载安装，通知里显示进度，装完再通知结果；
//      off             什么也不做。
//    更新只替换本包目录里的文件（update_core.h），正在运行的虚拟机不受影响，下次开机用新版。
//  - 命令行（脚本与测试用，UTF-8 写到标准输出）：
//      --check                 当前、最新版本与策略
//      --install [标签]        现在下载并安装最新版（给了标签就要求最新版正是它）
//      --policy prompt|auto|off
//      --apply <解开的包> [--to <包目录>]   不联网，把一个已解开的发布包换进来（测试就地替换）
//      --self-test             内部自测，失败退出码 1
// 设置存在 HKCU\Software\VMware-vGPU：UpdatePolicy、UpdateSkip、UpdateLastCheck、UpdateLastResult；
// UpdateFeed 可把 releases/latest 换成别的地址（测试用）。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "toast.h"
#include "update_core.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace {

constexpr wchar_t kClass[] = L"VMwareVgpuUpdate";

// ---------------------------------------------------------------------------------------------
// 界面与通知的文字（中文界面用中文，其余英文）

struct Text {
    const wchar_t* title;
    const wchar_t* intro;
    const wchar_t* policyBox;
    const wchar_t* policies[3];
    const wchar_t* versionBox;
    const wchar_t* current;        // {} 版本
    const wchar_t* location;       // {} 目录
    const wchar_t* dev;            // 不是发布包
    const wchar_t* notChecked;
    const wchar_t* checking;
    const wchar_t* upToDate;       // {} 最新版本
    const wchar_t* available;      // {} 新版本、{} 发布日期
    const wchar_t* checkFailed;    // {} 原因
    const wchar_t* lastCheck;      // {} 时间、{} 结果
    const wchar_t* resAvailable;   // 上次检查的结果：{} 版本
    const wchar_t* resLatest;      // {} 版本
    const wchar_t* resError;       // {} 原因
    const wchar_t* resInstalled;   // {} 版本
    const wchar_t* resFailed;      // {} 版本与原因
    const wchar_t* check;
    const wchar_t* install;        // {} 版本
    const wchar_t* notes;
    const wchar_t* close;
    const wchar_t* saved;          // {} 策略
    const wchar_t* stDownload;     // 下载中
    const wchar_t* stVerify;
    const wchar_t* stExtract;
    const wchar_t* stCopy;
    const wchar_t* installed;      // {} 版本
    const wchar_t* installFailed;  // {} 原因
    const wchar_t* elevating;
    const wchar_t* guestChanged;
    const wchar_t* registerAsk;
    const wchar_t* registered;
    const wchar_t* registerFailed;  // {} 原因
    const wchar_t* reopen;
    // 通知
    const wchar_t* tAvailable;     // {} 新版本
    const wchar_t* tAvailableBody; // {} 当前版本
    const wchar_t* tAdminBody;     // {} 当前版本
    const wchar_t* tInstall;
    const wchar_t* tSkip;
    const wchar_t* tLater;
    const wchar_t* tInstalling;
    const wchar_t* tInstalled;     // {} 版本
    const wchar_t* tInstalledBody;
    const wchar_t* tFailed;
    const wchar_t* tOpenSettings;
    const wchar_t* tRegister;
    const wchar_t* tNotes;
};

const Text kChinese = {
    L"VMware-vGPU 更新",
    L"每次启动 macOS 虚拟机时，在后台检查 GitHub 上有没有新版本。更新只替换本程序目录里的文件，正在运行的虚拟机"
    L"不受影响，下次启动虚拟机时用新版。",
    L"更新方式",
    {L"检查到新版本时通知我，我同意后再安装（推荐）", L"自动安装新版本，安装时通知我", L"不检查更新"},
    L"版本",
    L"当前版本：{}",
    L"位置：{}",
    L"这是开发构建（没有发布包的 VERSION 文件），不检查更新。",
    L"最新版本：还没有检查。",
    L"正在检查……",
    L"已是最新版本（{}）。",
    L"有新版本：{}（{} 发布）。",
    L"检查失败：{}",
    L"上次检查：{}，{}",
    L"有新版本 {}",
    L"已是最新（{}）",
    L"检查失败：{}",
    L"已更新到 {}",
    L"更新失败：{}",
    L"检查更新(&C)",
    L"安装 {}(&I)",
    L"更新内容(&N)",
    L"关闭",
    L"已保存：{}",
    L"正在下载",
    L"正在校验",
    L"正在解包",
    L"正在替换文件",
    L"已更新到 {}，下次启动虚拟机时生效。关闭本窗口再打开即用新版。",
    L"更新失败：{}",
    L"本程序装在需要管理员权限的位置，已用管理员身份开始更新，完成后会有通知。",
    L"macOS 的驱动也更新了：每台用本项目装的虚拟机下次开机前会自动重做引导盘。",
    L"新版要更新登记的内容（映像劫持、开始菜单等），要以管理员身份重新登记。现在登记吗？",
    L"已重新登记。",
    L"重新登记失败：{}",
    L"",
    L"VMware-vGPU {} 可以更新了",
    L"当前 {}。更新只替换本程序的文件，下次启动虚拟机时生效。",
    L"当前 {}。本程序装在需要管理员权限的位置，更新时会请求管理员权限。",
    L"立即更新",
    L"跳过此版本",
    L"以后再说",
    L"正在更新 VMware-vGPU",
    L"VMware-vGPU 已更新到 {}",
    L"下次启动虚拟机时生效。",
    L"VMware-vGPU 更新失败",
    L"打开更新设置",
    L"重新登记",
    L"更新内容",
};

const Text kEnglish = {
    L"VMware-vGPU Updates",
    L"Each time a macOS virtual machine starts, VMware-vGPU checks GitHub for a new version in the background. An update "
    L"replaces only the files in this program's folder: running virtual machines carry on, and the new version is used "
    L"from their next start.",
    L"How to update",
    {L"Tell me when there is a new version, and install it when I agree (recommended)",
     L"Install new versions automatically, and tell me while installing", L"Don't check for updates"},
    L"Version",
    L"Installed: {}",
    L"Folder: {}",
    L"This is a development build (it has no VERSION file from a release), so it is not updated.",
    L"Latest: not checked yet.",
    L"Checking…",
    L"Up to date ({}).",
    L"New version: {} (released {}).",
    L"Check failed: {}",
    L"Last check: {}, {}",
    L"{} is available",
    L"up to date ({})",
    L"failed: {}",
    L"updated to {}",
    L"update failed: {}",
    L"&Check now",
    L"&Install {}",
    L"What's &new",
    L"Close",
    L"Saved: {}",
    L"Downloading",
    L"Verifying",
    L"Extracting",
    L"Replacing files",
    L"Updated to {}. Virtual machines use it from their next start. Close and reopen this window to use the new version.",
    L"Update failed: {}",
    L"This program is in a folder that needs administrator rights, so the update started as administrator. A notification "
    L"follows when it is done.",
    L"The macOS drivers changed too: each virtual machine installed by this project gets a new boot disk before it next "
    L"starts.",
    L"The new version changes what VMware-vGPU registers (the launcher, Start menu entries); registering again needs "
    L"administrator rights. Register again now?",
    L"Registered again.",
    L"Registering again failed: {}",
    L"",
    L"VMware-vGPU {} is available",
    L"You have {}. The update replaces only this program's files and is used from the next virtual machine start.",
    L"You have {}. This program is in a folder that needs administrator rights, so updating asks for them.",
    L"Update now",
    L"Skip this version",
    L"Later",
    L"Updating VMware-vGPU",
    L"VMware-vGPU updated to {}",
    L"Virtual machines use it from their next start.",
    L"VMware-vGPU update failed",
    L"Open update settings",
    L"Register again",
    L"What's new",
};

const Text* T = &kEnglish;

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

std::wstring Date(const std::wstring& iso) { return iso.size() >= 10 ? iso.substr(0, 10) : iso; }

std::wstring Mb(uint64_t bytes) {
    wchar_t b[32];
    swprintf_s(b, L"%.1f", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return b;
}

// ---------------------------------------------------------------------------------------------
// 命令行输出（从终端起时接到父进程的控制台；从开始菜单、通知或管理员提权起来时没有控制台）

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

bool HasConsole() {
    const HANDLE h = ConsoleOut();
    return h && h != INVALID_HANDLE_VALUE;
}

void Out(const std::wstring& line) {
    const HANDLE h = ConsoleOut();
    if (!h || h == INVALID_HANDLE_VALUE) return;
    const std::wstring s = line + L"\n";
    DWORD mode = 0, n = 0;
    if (GetConsoleMode(h, &mode)) {
        WriteConsoleW(h, s.c_str(), static_cast<DWORD>(s.size()), &n, nullptr);
    } else {
        const std::string u = upd::Narrow(s);
        WriteFile(h, u.data(), static_cast<DWORD>(u.size()), &n, nullptr);
    }
}

// ---------------------------------------------------------------------------------------------
// 共用的动作

std::wstring Path(const std::wstring& dir, const wchar_t* name) { return dir + L"\\" + name; }

// 设备管理器「显示适配器」的图标存成 PNG，给通知的应用图标用（%LOCALAPPDATA%\VMware-vGPU\vgpu.png）。
std::wstring EnsureIcon() {
    wchar_t* local = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) dir = std::wstring(local) + L"\\VMware-vGPU";
    if (local) CoTaskMemFree(local);
    if (dir.empty()) return {};
    const std::wstring png = dir + L"\\vgpu.png";
    if (GetFileAttributesW(png.c_str()) != INVALID_FILE_ATTRIBUTES) return png;
    CreateDirectoryW(dir.c_str(), nullptr);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    const HMODULE res = LoadLibraryExW((std::wstring(sys) + L"\\setupapi.dll").c_str(), nullptr,
                                       LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    if (!res) return {};
    const auto icon = static_cast<HICON>(LoadImageW(res, MAKEINTRESOURCEW(1), IMAGE_ICON, 64, 64, 0));
    FreeLibrary(res);
    if (!icon) return {};
    bool ok = false;
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* factory = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
        IWICBitmap* bitmap = nullptr;
        IWICStream* stream = nullptr;
        IWICBitmapEncoder* encoder = nullptr;
        IWICBitmapFrameEncode* frame = nullptr;
        if (SUCCEEDED(factory->CreateBitmapFromHICON(icon, &bitmap)) && SUCCEEDED(factory->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromFilename((png + L".tmp").c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
            SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache)) &&
            SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr))) {
            UINT w = 0, h = 0;
            bitmap->GetSize(&w, &h);
            WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
            ok = SUCCEEDED(frame->SetSize(w, h)) && SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
                 SUCCEEDED(frame->WriteSource(bitmap, nullptr)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
        }
        if (frame) frame->Release();
        if (encoder) encoder->Release();
        if (stream) stream->Release();
        if (bitmap) bitmap->Release();
        factory->Release();
    }
    if (SUCCEEDED(init)) CoUninitialize();
    DestroyIcon(icon);
    if (ok && MoveFileExW((png + L".tmp").c_str(), png.c_str(), MOVEFILE_REPLACE_EXISTING)) return png;
    DeleteFileW((png + L".tmp").c_str());
    return {};
}

void OpenUrl(const std::wstring& url) {
    if (url.rfind(L"https://", 0) == 0) ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void OpenSettings() {
    const std::wstring self = upd::SelfDir() + L"\\vgpu-update.exe";
    ShellExecuteW(nullptr, L"open", self.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// 以管理员身份再起本程序（UAC）；不等它。
bool Elevate(const std::wstring& args) {
    const std::wstring self = upd::SelfDir() + L"\\vgpu-update.exe";
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = self.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&sei) != FALSE;
}

// 新版的 vgpu-setup --register 重新登记映像劫持、开始菜单等（要管理员：不是就请求提权）。
bool Reregister(std::wstring& err) {
    const std::wstring setup = upd::SelfDir() + L"\\vgpu-setup.exe";
    const std::wstring args = L"--register";
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = upd::IsElevated() ? L"open" : L"runas";
    sei.lpFile = setup.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        err = L"vgpu-setup.exe：" + upd::ErrorText(GetLastError());
        return false;
    }
    WaitForSingleObject(sei.hProcess, 5 * 60 * 1000);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    upd::Log(L"重新登记：vgpu-setup --register 退出码 %lu", code);
    if (code != 0) {
        err = L"vgpu-setup --register " + std::to_wstring(code);
        return false;
    }
    return true;
}

// 本包是不是登记着的那份：vmware-vmx.exe 的映像劫持指向本包的启动器。别的副本登记着时，更新本包不去抢登记。
bool RegisteredHere(const std::wstring& dir) {
    wchar_t buf[1024];
    DWORD cb = sizeof buf;
    if (RegGetValueW(HKEY_LOCAL_MACHINE,
                     L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options\\vmware-vmx.exe", L"Debugger",
                     RRF_RT_REG_SZ, nullptr, buf, &cb) != ERROR_SUCCESS) {
        return false;
    }
    std::wstring v = upd::Trimmed(buf);
    if (v.size() >= 2 && v.front() == L'"') v = v.substr(1, v.find(L'"', 1) - 1);
    return upd::Lower(v) == upd::Lower(dir + L"\\vmx-launcher.exe");
}

// 装完新版后要不要重新登记：本包登记着，而新版的 vgpu-setup --status 说登记与本包应有的不一致
// （退出码 3：映像劫持、开始菜单、开机项，或安装版卸载项里的版本）。
bool NeedsRegister(const std::wstring& dir) {
    const std::wstring setup = dir + L"\\vgpu-setup.exe";
    if (!RegisteredHere(dir) || !upd::Exists(setup)) return false;
    const DWORD code = upd::RunHidden(setup, L"--status", 60 * 1000);
    upd::Log(L"vgpu-setup --status 退出码 %lu", code);
    return code == 3;
}

// 下载、核对、换进本包；同一时间只一个。
bool DoInstall(const upd::Release& r, const upd::Progress* p, upd::ApplyResult& res, std::wstring& err) {
    const HANDLE m = CreateMutexW(nullptr, FALSE, L"Local\\VMware-vGPU-update-install");
    if (m && WaitForSingleObject(m, 0) == WAIT_TIMEOUT) {
        CloseHandle(m);
        err = L"另一个更新正在进行";
        return false;
    }
    const std::wstring dir = upd::SelfDir();
    upd::Log(L"更新 %s → %s（%s）", upd::InstalledVersion(dir).c_str(), r.tag.c_str(), dir.c_str());
    std::wstring staged;
    const bool ok = upd::Stage(r, staged, p, err) && upd::Apply(staged, dir, res, p, err);
    upd::RemoveTree(upd::WorkDir(r.tag));
    if (ok) {
        upd::Log(L"已更新到 %s：替换 %d、新增 %d、移除 %d、未变 %d%s", r.tag.c_str(), res.replaced, res.added, res.removed,
                 res.unchanged, res.guestChanged ? L"，客体驱动变了" : L"");
        upd::WriteString(L"UpdateLastResult", L"installed " + r.tag);
    } else {
        upd::Log(L"更新失败：%s", err.c_str());
        upd::WriteString(L"UpdateLastResult", L"failed " + r.tag + L": " + err);
    }
    if (m) {
        ReleaseMutex(m);
        CloseHandle(m);
    }
    return ok;
}

void Record(const std::wstring& result) {
    upd::WriteString(L"UpdateLastCheck", upd::Now());
    upd::WriteString(L"UpdateLastResult", result);
}

// ---------------------------------------------------------------------------------------------
// 通知与后台

// 等通知上的操作：参数（按钮或点通知本身），或 "dismissed"（用户关掉）/"failed"。
struct Wait {
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::mutex m;
    std::wstring arg;
    ~Wait() { CloseHandle(event); }
    void Set(const std::wstring& a) {
        std::lock_guard<std::mutex> g(m);
        if (arg.empty()) arg = a;
        SetEvent(event);
    }
    std::wstring Get() {
        std::lock_guard<std::mutex> g(m);
        return arg;
    }
};

std::wstring WaitFor(toast::Toaster& t, const toast::Spec& s, DWORD ms) {
    auto w = std::make_shared<Wait>();
    if (!t.Show(
            s, [w](const std::wstring& a) { w->Set(a.empty() ? L"open" : a); },
            [w](toast::Dismissal d) {
                // 横幅超时只是收进通知中心，仍可在那里点：接着等。
                if (d == toast::Dismissal::UserCanceled) w->Set(L"dismissed");
                else if (d == toast::Dismissal::Failed) w->Set(L"failed");
            })) {
        upd::Log(L"通知显示不了：%s", t.LastError().c_str());
        return L"failed";
    }
    WaitForSingleObject(w->event, ms);
    const std::wstring a = w->Get();
    if (a.empty() || a == L"dismissed") t.Hide();
    return a;
}

// 通知里带进度地安装，装完通知结果（有按钮时等一会儿让用户点）。
bool InstallWithToast(toast::Toaster& t, const upd::Release& r) {
    const std::wstring current = upd::InstalledVersion(upd::SelfDir());
    toast::Spec s;
    s.title = T->tInstalling;
    s.body = current + L" → " + r.tag;
    s.progress = true;
    s.tag = L"install";
    t.Show(s, nullptr, nullptr);

    DWORD last = 0;
    upd::Progress p;
    p.report = [&](const wchar_t* stage, uint64_t done, uint64_t total) {
        const DWORD now = GetTickCount();
        if (now - last < 300 && !(total && done == total)) return;
        last = now;
        const std::wstring st = stage;
        if (st == L"download") {
            t.Progress(L"install", total ? static_cast<double>(done) / static_cast<double>(total) : -1, T->stDownload,
                       total ? Mb(done) + L" / " + Mb(total) + L" MB" : Mb(done) + L" MB");
        } else if (st == L"copy") {
            t.Progress(L"install", total ? static_cast<double>(done) / static_cast<double>(total) : -1, T->stCopy,
                       std::to_wstring(done) + L" / " + std::to_wstring(total));
        } else {
            t.Progress(L"install", -1, st == L"verify" ? T->stVerify : T->stExtract, L"");
        }
    };
    upd::ApplyResult res;
    std::wstring err;
    const bool ok = DoInstall(r, &p, res, err);

    // 进度通知还在屏幕上时，同标签的替换只会悄悄进通知中心、不弹横幅：先收掉它，结果另起一条。
    t.Hide();
    toast::Spec done;
    done.tag = L"result";
    if (!ok) {
        done.title = T->tFailed;
        done.body = toast::WrapPath(err);
        done.launch = L"settings";
        done.actions.push_back({T->tOpenSettings, L"settings"});
        const std::wstring a = WaitFor(t, done, 10 * 60 * 1000);
        if (a == L"settings" || a == L"open") OpenSettings();
        return false;
    }
    done.title = Fill(T->tInstalled, {r.tag});
    done.body = T->tInstalledBody;
    if (res.guestChanged) done.body += std::wstring(L"\n") + T->guestChanged;
    std::wstring regErr;
    bool needRegister = false;
    if (NeedsRegister(upd::SelfDir())) {
        if (upd::IsElevated()) {
            if (!Reregister(regErr)) done.body += L"\n" + Fill(T->registerFailed, {regErr});
        } else {
            needRegister = true;
            done.body += std::wstring(L"\n") + T->registerAsk;
        }
    }
    done.launch = L"notes";
    done.actions.push_back({T->tNotes, L"notes"});
    if (needRegister) done.actions.push_back({T->tRegister, L"register"});
    const std::wstring a = WaitFor(t, done, needRegister ? 60 * 60 * 1000 : 5 * 60 * 1000);
    if (a == L"notes" || a == L"open") OpenUrl(r.page);
    if (a == L"register") {
        if (!Reregister(regErr)) upd::Log(L"重新登记失败：%s", regErr.c_str());
    }
    return true;
}

int Background(const std::wstring& vmx, DWORD delayMs) {
    const std::wstring dir = upd::SelfDir();
    upd::CleanupOld(dir);
    if (!upd::IsReleasePackage(dir)) return 0;
    const upd::Policy policy = upd::ReadPolicy();
    if (policy == upd::Policy::Off) return 0;
    // 两台虚拟机一起开时只查一次。
    const HANDLE one = CreateMutexW(nullptr, FALSE, L"Local\\VMware-vGPU-update-background");
    if (one && GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    upd::Log(L"后台检查（%s，策略 %s）", vmx.empty() ? L"无 .vmx" : vmx.c_str(), upd::PolicyName(policy));
    Sleep(delayMs);  // 让虚拟机先起来

    upd::Release r;
    std::wstring err;
    if (!upd::FetchLatest(upd::Feed(), r, err)) {
        upd::Log(L"检查失败：%s", err.c_str());
        Record(L"error " + err);
        return 0;
    }
    const std::wstring current = upd::InstalledVersion(dir);
    if (upd::Compare(upd::ParseVersion(r.tag), upd::ParseVersion(current)) <= 0) {
        upd::Log(L"已是最新（本包 %s，最新 %s）", current.c_str(), r.tag.c_str());
        Record(L"latest " + r.tag);
        return 0;
    }
    Record(L"available " + r.tag);
    if (policy == upd::Policy::Prompt && upd::ReadString(L"UpdateSkip") == r.tag) {
        upd::Log(L"有新版本 %s，用户选过跳过", r.tag.c_str());
        return 0;
    }
    upd::Log(L"有新版本 %s（本包 %s）", r.tag.c_str(), current.c_str());

    toast::RegisterAppId(L"VMware-vGPU", EnsureIcon());
    toast::Toaster t;
    if (!t.Ok()) {
        upd::Log(L"通知不可用：%s", t.LastError().c_str());
        return 0;
    }
    const bool writable = upd::CanWrite(dir);
    if (policy == upd::Policy::Auto && writable) return InstallWithToast(t, r) ? 0 : 1;

    // 提示：等用户在通知上选（最多一小时，通知同时过期）。
    toast::Spec s;
    s.title = Fill(T->tAvailable, {r.tag});
    s.body = Fill(writable ? T->tAvailableBody : T->tAdminBody, {current});
    s.launch = L"settings";
    s.longDuration = true;
    s.expireSeconds = 3600;
    s.tag = L"available";
    s.actions.push_back({T->tInstall, L"install"});
    if (policy == upd::Policy::Prompt) s.actions.push_back({T->tSkip, L"skip"});
    s.actions.push_back({T->tLater, L"later"});
    const std::wstring a = WaitFor(t, s, 3600 * 1000);
    upd::Log(L"通知上的选择：%s", a.empty() ? L"（没有，过期）" : a.c_str());
    if (a == L"install") {
        if (!writable) return Elevate(L"--install " + r.tag) ? 0 : 1;
        return InstallWithToast(t, r) ? 0 : 1;
    }
    if (a == L"skip") upd::WriteString(L"UpdateSkip", r.tag);
    if (a == L"settings" || a == L"open") OpenSettings();
    return 0;
}

// ---------------------------------------------------------------------------------------------
// 自测

int SelfTest() {
    int failed = 0;
    const auto check = [&](bool ok, const wchar_t* what) {
        if (!ok) {
            ++failed;
            Out(std::wstring(L"FAIL ") + what);
        }
    };
    // 版本
    check(upd::ParseVersion(L"v0.3.0").ok && upd::ParseVersion(L"0.3.0").ok, L"parse v0.3.0");
    check(!upd::ParseVersion(L"v0.3").ok && !upd::ParseVersion(L"dev").ok && !upd::ParseVersion(L"v0.2.0-3-gabc").pre.empty(),
          L"parse bad");
    check(upd::Compare(upd::ParseVersion(L"v0.10.0"), upd::ParseVersion(L"v0.9.9")) > 0, L"compare minor");
    check(upd::Compare(upd::ParseVersion(L"v1.0.0"), upd::ParseVersion(L"v1.0.0-rc.1")) > 0, L"compare pre");
    check(upd::Compare(upd::ParseVersion(L"v0.2.0"), upd::ParseVersion(L"V0.2.0")) == 0, L"compare equal");

    // 发布信息
    const std::string body =
        "{\"tag_name\":\"v0.3.0\",\"html_url\":\"https://github.com/x/y/releases/tag/v0.3.0\",\"draft\":false,"
        "\"prerelease\":false,\"published_at\":\"2026-12-28T01:02:03Z\",\"name\":\"\\u7248\\u672c \\ud83d\\ude00\","
        "\"assets\":[{\"name\":\"SHA256SUMS\",\"size\":101,\"browser_download_url\":\"https://e/SHA256SUMS\"},"
        "{\"name\":\"VMware-vGPU-v0.3.0-windows-x64.zip\",\"size\":36038661,\"browser_download_url\":\"https://e/z.zip\"}]}";
    upd::Release r;
    std::wstring err;
    check(upd::ParseRelease(body, r, err) && r.tag == L"v0.3.0" && r.zipUrl == L"https://e/z.zip" &&
              r.sumsUrl == L"https://e/SHA256SUMS" && r.zipSize == 36038661,
          L"parse release");
    check(!upd::ParseRelease("{\"tag_name\":\"v0.3.0\",\"assets\":[]}", r, err), L"release without assets");
    check(!upd::ParseRelease("{\"tag_name\":\"v0.3.0\",\"prerelease\":true}", r, err), L"prerelease");
    check(!upd::ParseRelease("{\"tag_name\":", r, err), L"truncated json");

    // API 不成时退到发布页的跳转
    check(upd::WebLatestUrl(upd::kDefaultFeed) == L"https://github.com/sonyps5201314/VMware-vGPU/releases/latest", L"web latest url");
    check(upd::WebLatestUrl(L"http://127.0.0.1:8771/latest.json").empty() &&
              upd::WebLatestUrl(L"https://api.github.com/repos/x/releases/latest").empty(),
          L"web latest url only for the api");
    check(upd::ReleaseFromTagUrl(L"https://github.com/x/y/releases/tag/v0.3.1", r, err) && r.tag == L"v0.3.1" &&
              r.page == L"https://github.com/x/y/releases/tag/v0.3.1" &&
              r.zipUrl == L"https://github.com/x/y/releases/download/v0.3.1/VMware-vGPU-v0.3.1-windows-x64.zip" &&
              r.sumsUrl == L"https://github.com/x/y/releases/download/v0.3.1/SHA256SUMS" && r.published.empty(),
          L"release from tag url");
    check(!upd::ReleaseFromTagUrl(L"https://github.com/x/y/releases", r, err) &&
              !upd::ReleaseFromTagUrl(L"https://github.com/x/y/releases/tag/nightly", r, err),
          L"tag url without a version");

    // 清单
    std::map<std::wstring, upd::Entry> m;
    const std::string sums =
        "E33F5AD4A3295ED034A12005ECB7B5A60CAA583CCB401E8DFEE93B29763BEB6E  gpu-select.exe\r\n"
        "1ed78d8cff755977e5488162b42897c6dfce021f0e40d5a578e784ad942121b3  ./reims-set/Graft.kext/Contents/Info.plist\n"
        "1ed78d8cff755977e5488162b42897c6dfce021f0e40d5a578e784ad942121b3  ../evil\n"
        "1ed78d8cff755977e5488162b42897c6dfce021f0e40d5a578e784ad942121b3  C:/evil\n";
    check(upd::ParseSums(sums, L"guest\\", m) && m.size() == 2 && m.count(L"guest\\gpu-select.exe") &&
              m[L"guest\\gpu-select.exe"].sha[0] == 'e' &&
              m.count(L"guest\\reims-set\\graft.kext\\contents\\info.plist"),
          L"parse sums");

    // 就地替换：旧包里有被映射着的 dll、新包里有改了的、新加的与去掉的文件；再测失败时倒回。
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring root = std::wstring(tmp) + L"vgpu-update-selftest-" + std::to_wstring(GetCurrentProcessId());
    upd::RemoveTree(root);
    const std::wstring pkg = root + L"\\pkg", next = root + L"\\next";
    CreateDirectoryW(root.c_str(), nullptr);
    const auto write = [](const std::wstring& path, const std::string& data) {
        const size_t s = path.find_last_of(L'\\');
        SHCreateDirectoryExW(nullptr, path.substr(0, s).c_str(), nullptr);
        const HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD n = 0;
        if (f != INVALID_HANDLE_VALUE) {
            WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &n, nullptr);
            CloseHandle(f);
        }
    };
    const auto read = [](const std::wstring& path) {
        std::string s;
        const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return std::string("<missing>");
        char b[4096];
        DWORD n = 0;
        while (ReadFile(f, b, sizeof b, &n, nullptr) && n) s.append(b, n);
        CloseHandle(f);
        return s;
    };
    const auto sumsOf = [&](const std::wstring& dir, std::initializer_list<const wchar_t*> files) {
        std::string text;
        for (const wchar_t* f : files) text += upd::Sha256File(dir + L"\\" + f) + "  " + upd::Narrow(f) + "\r\n";
        std::replace(text.begin(), text.end(), '\\', '/');
        return text;
    };
    // 一个真的映像：本程序拷成 lib.dll 并按映像映射（这样它能改名、不能覆盖，与 vmx 映射着的 dll 一样）。
    wchar_t selfPath[MAX_PATH];
    GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
    write(pkg + L"\\VERSION", "v0.0.1\r\n");
    write(pkg + L"\\a.txt", "old a");
    write(pkg + L"\\gone.txt", "removed in next");
    write(pkg + L"\\same.txt", "unchanged");
    write(pkg + L"\\keep.log", "log is not in the manifest");
    CopyFileW(selfPath, (pkg + L"\\lib.dll").c_str(), FALSE);
    write(pkg + L"\\guest\\k.kext\\Info.plist", "old kext");
    write(pkg + L"\\SHA256SUMS", sumsOf(pkg, {L"VERSION", L"a.txt", L"gone.txt", L"same.txt", L"lib.dll"}));
    write(pkg + L"\\guest\\SHA256SUMS", "");
    {
        std::string g = upd::Sha256File(pkg + L"\\guest\\k.kext\\Info.plist") + "  ./k.kext/Info.plist\n";
        write(pkg + L"\\guest\\SHA256SUMS", g);
    }
    write(next + L"\\VERSION", "v0.0.2\r\n");
    write(next + L"\\a.txt", "new a");
    write(next + L"\\same.txt", "unchanged");
    write(next + L"\\lib.dll", "new lib");
    write(next + L"\\sub\\added.txt", "added");
    write(next + L"\\vgpu-setup.exe", "changed registrar");
    write(next + L"\\guest\\k.kext\\Info.plist", "new kext");
    write(next + L"\\SHA256SUMS", sumsOf(next, {L"VERSION", L"a.txt", L"same.txt", L"lib.dll", L"sub\\added.txt", L"vgpu-setup.exe"}));
    write(next + L"\\guest\\SHA256SUMS", upd::Sha256File(next + L"\\guest\\k.kext\\Info.plist") + "  ./k.kext/Info.plist\n");
    check(upd::VerifyTree(next, err), L"verify next");

    const HMODULE mapped = LoadLibraryExW((pkg + L"\\lib.dll").c_str(), nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    check(mapped != nullptr, L"map lib.dll");
    // 失败倒回：a.txt 被别人以不许删除/改名的方式打开着。
    const HANDLE pin = CreateFileW((pkg + L"\\a.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    upd::ApplyResult res;
    check(!upd::Apply(next, pkg, res, nullptr, err), L"apply fails while a.txt is pinned");
    check(read(pkg + L"\\VERSION") == "v0.0.1\r\n" && read(pkg + L"\\a.txt") == "old a" && read(pkg + L"\\gone.txt") == "removed in next" &&
              read(pkg + L"\\guest\\k.kext\\Info.plist") == "old kext",
          L"rolled back");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((pkg + L"\\*.vgpu-new").c_str(), &fd);
    check(h == INVALID_HANDLE_VALUE, L"no .vgpu-new left after rollback");
    if (h != INVALID_HANDLE_VALUE) FindClose(h);
    CloseHandle(pin);

    err.clear();
    check(upd::Apply(next, pkg, res, nullptr, err), L"apply");
    if (!err.empty()) Out(L"  " + err);
    check(read(pkg + L"\\VERSION") == "v0.0.2\r\n" && read(pkg + L"\\a.txt") == "new a" && read(pkg + L"\\lib.dll") == "new lib" &&
              read(pkg + L"\\sub\\added.txt") == "added" && read(pkg + L"\\gone.txt") == "<missing>" &&
              read(pkg + L"\\keep.log") == "log is not in the manifest" && read(pkg + L"\\guest\\k.kext\\Info.plist") == "new kext",
          L"applied");
    check(res.replaced == 3 && res.added == 2 && res.removed == 1 && res.unchanged == 1, L"counts");
    check(res.guestChanged, L"flags");
    check(upd::InstalledVersion(pkg) == L"v0.0.2" && upd::IsReleasePackage(pkg), L"installed version");
    // 映射着的旧 lib.dll 还在（改名挪开了），放掉后清理即删。
    h = FindFirstFileW((pkg + L"\\lib.dll.vgpu-old-*").c_str(), &fd);
    check(h != INVALID_HANDLE_VALUE, L"mapped lib.dll moved aside");
    if (h != INVALID_HANDLE_VALUE) FindClose(h);
    if (mapped) FreeLibrary(mapped);
    upd::CleanupOld(pkg);
    h = FindFirstFileW((pkg + L"\\*.vgpu-old-*").c_str(), &fd);
    check(h == INVALID_HANDLE_VALUE, L"cleanup");
    if (h != INVALID_HANDLE_VALUE) FindClose(h);
    // 再换一次：全都没变。
    check(upd::Apply(next, pkg, res, nullptr, err) && res.replaced == 0 && res.added == 0 && res.unchanged == 6, L"idempotent");
    upd::RemoveTree(root);

    Out(failed ? L"self-test: " + std::to_wstring(failed) + L" failed" : L"self-test: ok");
    return failed ? 1 : 0;
}

// ---------------------------------------------------------------------------------------------
// 命令行

int Cli(int argc, wchar_t** argv) {
    const std::wstring cmd = argv[1];
    const std::wstring dir = upd::SelfDir();
    if (cmd == L"--self-test") return SelfTest();
    if (cmd == L"--policy" && argc == 3) {
        upd::Policy p;
        if (!upd::ParsePolicy(argv[2], p)) {
            Out(L"error: policy is prompt, auto or off");
            return 2;
        }
        if (!upd::SavePolicy(p)) return 1;
        Out(std::wstring(L"policy ") + upd::PolicyName(p));
        return 0;
    }
    if (cmd == L"--check") {
        Out(L"current " + (upd::InstalledVersion(dir).empty() ? std::wstring(L"dev") : upd::InstalledVersion(dir)));
        Out(std::wstring(L"policy ") + upd::PolicyName(upd::ReadPolicy()));
        upd::Release r;
        std::wstring err;
        if (!upd::FetchLatest(upd::Feed(), r, err)) {
            Out(L"error " + err);
            Record(L"error " + err);
            return 1;
        }
        Out(L"latest " + r.tag + L" " + r.page);
        const bool release = upd::IsReleasePackage(dir);
        const bool newer = release && upd::Compare(upd::ParseVersion(r.tag), upd::ParseVersion(upd::InstalledVersion(dir))) > 0;
        Record((newer ? L"available " : L"latest ") + r.tag);
        Out(!release ? L"development build: not updated" : newer ? L"update available" : L"up to date");
        return 0;
    }
    if (cmd == L"--install") {
        if (!upd::IsReleasePackage(dir)) {
            Out(L"error: not a release package (no VERSION)");
            return 1;
        }
        upd::Release r;
        std::wstring err;
        if (!upd::FetchLatest(upd::Feed(), r, err)) {
            Out(L"error " + err);
            return 1;
        }
        if (argc >= 3 && _wcsicmp(argv[2], r.tag.c_str()) != 0) {
            Out(L"error: the latest release is " + r.tag + L", not " + argv[2]);
            return 1;
        }
        if (upd::Compare(upd::ParseVersion(r.tag), upd::ParseVersion(upd::InstalledVersion(dir))) <= 0) {
            Out(L"up to date " + r.tag);
            return 0;
        }
        // 从通知或界面以管理员身份起来时没有控制台：在通知里显示进度。
        if (!HasConsole()) {
            toast::RegisterAppId(L"VMware-vGPU", EnsureIcon());
            toast::Toaster t;
            return InstallWithToast(t, r) ? 0 : 1;
        }
        upd::Progress p;
        int lastPct = -1;
        p.report = [&](const wchar_t* stage, uint64_t done, uint64_t total) {
            const int pct = total ? static_cast<int>(done * 100 / total) : -1;
            if (pct == lastPct) return;
            lastPct = pct;
            if (pct % 10 == 0 || pct < 0) Out(std::wstring(stage) + (pct >= 0 ? L" " + std::to_wstring(pct) + L"%" : L""));
        };
        upd::ApplyResult res;
        if (!DoInstall(r, &p, res, err)) {
            Out(L"error " + err);
            return 1;
        }
        Out(L"installed " + r.tag + L" replaced " + std::to_wstring(res.replaced) + L" added " + std::to_wstring(res.added) +
            L" removed " + std::to_wstring(res.removed) + (res.guestChanged ? L" guest-changed" : L""));
        if (NeedsRegister(dir)) {
            if (!upd::IsElevated()) {
                Out(L"register needed: run vgpu-setup --register");
            } else if (Reregister(err)) {
                Out(L"registered");
            } else {
                Out(L"error registering: " + err);
                return 1;
            }
        }
        return 0;
    }
    if (cmd == L"--apply" && argc >= 3) {
        std::wstring to = dir;
        if (argc >= 5 && std::wstring(argv[3]) == L"--to") to = argv[4];
        std::wstring err;
        if (!upd::VerifyTree(argv[2], err)) {
            Out(L"error " + err);
            return 1;
        }
        upd::ApplyResult res;
        if (!upd::Apply(argv[2], to, res, nullptr, err)) {
            Out(L"error " + err);
            return 1;
        }
        Out(L"applied " + upd::InstalledVersion(to) + L" replaced " + std::to_wstring(res.replaced) + L" added " +
            std::to_wstring(res.added) + L" removed " + std::to_wstring(res.removed) + L" unchanged " + std::to_wstring(res.unchanged) +
            (res.guestChanged ? L" guest-changed" : L""));
        return 0;
    }
    Out(L"usage: vgpu-update [--background <vmx> | --check | --install [tag] | --policy prompt|auto|off | --apply <dir> [--to <dir>] | --self-test]");
    return 2;
}

// ---------------------------------------------------------------------------------------------
// 设置窗口

enum : int { kIntro = 100, kPolicyBox, kVersionBox, kCurrent, kLocation, kLatest, kProgress, kStatus, kCheck, kInstall, kNotes,
             kRadio = 200 };
enum : UINT { kChecked = WM_APP + 1, kProgressMsg, kInstalled };

struct Ui {
    HWND wnd = nullptr, intro = nullptr, policyBox = nullptr, versionBox = nullptr, current = nullptr, location = nullptr;
    HWND latest = nullptr, progress = nullptr, status = nullptr, check = nullptr, install = nullptr, notes = nullptr, close = nullptr;
    HWND radios[3] = {};
    HFONT font = nullptr;
    HICON bigIcon = nullptr, smallIcon = nullptr;
    UINT dpi = 96;
    bool placed = false;
    bool release = false;
    std::wstring dir, version;
    std::mutex m;
    bool busy = false;
    bool haveRelease = false;
    upd::Release rel;
    std::wstring checkErr;
    std::wstring stage;
    uint64_t done = 0, total = 0;
    bool installOk = false;
    std::wstring installErr;
    upd::ApplyResult res;
};
Ui g;

int Px(int v) { return MulDiv(v, static_cast<int>(g.dpi), 96); }

std::wstring WindowText(HWND h) {
    const int n = GetWindowTextLengthW(h);
    std::wstring s(static_cast<size_t>(n), L'\0');
    if (n) GetWindowTextW(h, s.data(), n + 1);
    return s;
}

int TextHeight(HDC dc, const std::wstring& s, int width) {
    if (s.empty()) return 0;
    RECT r{0, 0, width, 0};
    DrawTextW(dc, s.c_str(), static_cast<int>(s.size()), &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL);
    return r.bottom - r.top;
}

void Layout() {
    const int clientW = Px(540), m = Px(12), gap = Px(10), pad = Px(10);
    const int inner = clientW - 2 * m;
    const HDC dc = GetDC(g.wnd);
    const HGDIOBJ old = SelectObject(dc, g.font);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    const int line = tm.tmHeight;
    const auto place = [](HWND h, int x, int y, int w, int hh) { SetWindowPos(h, nullptr, x, y, w, hh, SWP_NOZORDER | SWP_NOACTIVATE); };
    int y = m;
    int h = TextHeight(dc, WindowText(g.intro), inner);
    place(g.intro, m, y, inner, h);
    y += h + gap;

    const int top1 = y;
    y += line + Px(4);
    const int check = GetSystemMetricsForDpi(SM_CXMENUCHECK, g.dpi) + Px(6);
    const int radioW = inner - 2 * pad;
    for (const HWND r : g.radios) {
        const int rh = std::max(TextHeight(dc, WindowText(r), radioW - check), line) + Px(8);
        place(r, m + pad, y, radioW, rh);
        y += rh;
    }
    y += pad - Px(2);
    place(g.policyBox, m, top1, inner, y - top1);
    y += gap;

    const int top2 = y;
    y += line + Px(6);
    const int w = inner - 2 * pad;
    for (const HWND s : {g.current, g.location, g.latest}) {
        h = std::max(TextHeight(dc, WindowText(s), w), line);
        place(s, m + pad, y, w, h);
        y += h + Px(4);
    }
    place(g.progress, m + pad, y + Px(2), w, Px(14));
    ShowWindow(g.progress, g.busy ? SW_SHOWNA : SW_HIDE);
    y += Px(20);
    h = std::max(TextHeight(dc, WindowText(g.status), w), 2 * line);
    place(g.status, m + pad, y, w, h);
    y += h + pad;
    place(g.versionBox, m, top2, inner, y - top2);
    y += gap;

    const int bh = Px(26), bgap = Px(8);
    int bx = clientW - m;
    for (const HWND b : {g.close, g.install, g.notes, g.check}) {
        if (!(GetWindowLongPtrW(b, GWL_STYLE) & WS_VISIBLE)) continue;
        const std::wstring t = WindowText(b);
        SIZE sz{};
        GetTextExtentPoint32W(dc, t.c_str(), static_cast<int>(t.size()), &sz);
        const int bw = std::max(Px(88), static_cast<int>(sz.cx) + Px(24));
        bx -= bw;
        place(b, bx, y, bw, bh);
        bx -= bgap;
    }
    y += bh + m;
    SelectObject(dc, old);
    ReleaseDC(g.wnd, dc);

    RECT rc{0, 0, clientW, y};
    AdjustWindowRectExForDpi(&rc, static_cast<DWORD>(GetWindowLongPtrW(g.wnd, GWL_STYLE)), FALSE,
                             static_cast<DWORD>(GetWindowLongPtrW(g.wnd, GWL_EXSTYLE)), g.dpi);
    const int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
    if (!g.placed) {
        MONITORINFO mi{};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromWindow(g.wnd, MONITOR_DEFAULTTOPRIMARY), &mi);
        const RECT& wa = mi.rcWork;
        SetWindowPos(g.wnd, nullptr, wa.left + std::max(0L, (wa.right - wa.left - ww) / 2),
                     wa.top + std::max(0L, (wa.bottom - wa.top - wh) / 2), ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
        g.placed = true;
    } else {
        SetWindowPos(g.wnd, nullptr, 0, 0, ww, wh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    InvalidateRect(g.wnd, nullptr, TRUE);
}

void UseFontAndIcons() {
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof ncm;
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, g.dpi);
    const HFONT font = CreateFontIndirectW(&ncm.lfMessageFont);
    EnumChildWindows(
        g.wnd,
        [](HWND child, LPARAM f) -> BOOL {
            SendMessageW(child, WM_SETFONT, static_cast<WPARAM>(f), TRUE);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(font));
    if (g.font) DeleteObject(g.font);
    g.font = font;
    static const HMODULE res = [] {
        wchar_t path[MAX_PATH];
        const UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (!n || n >= MAX_PATH - 16) return HMODULE{};
        wcscat_s(path, L"\\setupapi.dll");
        return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    }();
    if (!res) return;
    const int big = GetSystemMetricsForDpi(SM_CXICON, g.dpi), smallPx = GetSystemMetricsForDpi(SM_CXSMICON, g.dpi);
    const auto bigIcon = static_cast<HICON>(LoadImageW(res, MAKEINTRESOURCEW(1), IMAGE_ICON, big, big, 0));
    const auto smallIcon = static_cast<HICON>(LoadImageW(res, MAKEINTRESOURCEW(1), IMAGE_ICON, smallPx, smallPx, 0));
    SendMessageW(g.wnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(bigIcon));
    SendMessageW(g.wnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
    if (g.bigIcon) DestroyIcon(g.bigIcon);
    if (g.smallIcon) DestroyIcon(g.smallIcon);
    g.bigIcon = bigIcon;
    g.smallIcon = smallIcon;
}

std::wstring LastCheckText() {
    const std::wstring when = upd::ReadString(L"UpdateLastCheck"), what = upd::ReadString(L"UpdateLastResult");
    if (when.empty()) return {};
    // 记的是 "available v0.3.0"、"latest …"、"error <原因>"、"installed …"、"failed v0.3.0: <原因>"（见 Record 与 DoInstall）。
    const size_t sp = what.find(L' ');
    const std::wstring kind = what.substr(0, sp), rest = sp == std::wstring::npos ? std::wstring() : what.substr(sp + 1);
    const wchar_t* fmt = kind == L"available" ? T->resAvailable : kind == L"latest" ? T->resLatest : kind == L"error" ? T->resError
                         : kind == L"installed" ? T->resInstalled : kind == L"failed" ? T->resFailed : nullptr;
    return Fill(T->lastCheck, {when, fmt ? Fill(fmt, {rest}) : what});
}

void SetStatus(const std::wstring& s) {
    SetWindowTextW(g.status, s.c_str());
    Layout();
}

void UpdateButtons() {
    std::lock_guard<std::mutex> l(g.m);
    const bool newer = g.haveRelease && upd::Compare(upd::ParseVersion(g.rel.tag), upd::ParseVersion(g.version)) > 0;
    EnableWindow(g.check, g.release && !g.busy);
    EnableWindow(g.install, g.release && !g.busy && newer);
    EnableWindow(g.notes, g.haveRelease && !g.rel.page.empty());
    // 没有更新的版本时不显示「安装」（Layout 跳过隐藏的按钮）；正在安装时照旧显示、只是变灰。
    const bool show = newer || (g.busy && g.haveRelease);
    if (show) SetWindowTextW(g.install, Fill(T->install, {g.rel.tag}).c_str());
    ShowWindow(g.install, show ? SW_SHOWNA : SW_HIDE);
}

void StartCheck() {
    {
        std::lock_guard<std::mutex> l(g.m);
        if (g.busy || !g.release) return;
        g.busy = true;
    }
    SetWindowTextW(g.latest, T->checking);
    UpdateButtons();
    std::thread([] {
        upd::Release r;
        std::wstring err;
        const bool ok = upd::FetchLatest(upd::Feed(), r, err);
        {
            std::lock_guard<std::mutex> l(g.m);
            g.haveRelease = ok;
            if (ok) g.rel = r;
            g.checkErr = err;
            g.busy = false;
        }
        if (ok) {
            const bool newer = upd::Compare(upd::ParseVersion(r.tag), upd::ParseVersion(g.version)) > 0;
            Record((newer ? L"available " : L"latest ") + r.tag);
        } else {
            Record(L"error " + err);
        }
        PostMessageW(g.wnd, kChecked, 0, 0);
    }).detach();
}

void OnChecked() {
    std::wstring latest;
    {
        std::lock_guard<std::mutex> l(g.m);
        if (g.haveRelease) {
            const bool newer = upd::Compare(upd::ParseVersion(g.rel.tag), upd::ParseVersion(g.version)) > 0;
            // 经发布页的跳转取到的（API 不成时）没有发布日期。
            latest = !newer                    ? Fill(T->upToDate, {g.rel.tag})
                     : g.rel.published.empty() ? Fill(T->resAvailable, {g.rel.tag})
                                               : Fill(T->available, {g.rel.tag, Date(g.rel.published)});
        } else {
            latest = Fill(T->checkFailed, {g.checkErr});
        }
    }
    SetWindowTextW(g.latest, latest.c_str());
    SetWindowTextW(g.status, LastCheckText().c_str());
    UpdateButtons();
    Layout();
}

void StartInstall() {
    upd::Release r;
    {
        std::lock_guard<std::mutex> l(g.m);
        if (g.busy || !g.haveRelease) return;
        r = g.rel;
    }
    if (!upd::CanWrite(g.dir)) {
        if (Elevate(L"--install " + r.tag)) SetStatus(T->elevating);
        return;
    }
    {
        std::lock_guard<std::mutex> l(g.m);
        g.busy = true;
        g.stage.clear();
    }
    SendMessageW(g.progress, PBM_SETPOS, 0, 0);
    UpdateButtons();
    Layout();
    std::thread([r] {
        upd::Progress p;
        DWORD last = 0;
        p.report = [&last](const wchar_t* stage, uint64_t done, uint64_t total) {
            const DWORD now = GetTickCount();
            if (now - last < 100 && !(total && done == total)) return;
            last = now;
            {
                std::lock_guard<std::mutex> l(g.m);
                g.stage = stage;
                g.done = done;
                g.total = total;
            }
            PostMessageW(g.wnd, kProgressMsg, 0, 0);
        };
        upd::ApplyResult res;
        std::wstring err;
        const bool ok = DoInstall(r, &p, res, err);
        {
            std::lock_guard<std::mutex> l(g.m);
            g.installOk = ok;
            g.installErr = err;
            g.res = res;
            g.busy = false;
        }
        PostMessageW(g.wnd, kInstalled, 0, 0);
    }).detach();
}

void OnProgress() {
    std::wstring stage;
    uint64_t done, total;
    {
        std::lock_guard<std::mutex> l(g.m);
        stage = g.stage;
        done = g.done;
        total = g.total;
    }
    const bool known = total > 0 && (stage == L"download" || stage == L"copy");
    LONG_PTR style = GetWindowLongPtrW(g.progress, GWL_STYLE);
    if (known == ((style & PBS_MARQUEE) != 0)) {
        SetWindowLongPtrW(g.progress, GWL_STYLE, known ? (style & ~PBS_MARQUEE) : (style | PBS_MARQUEE));
        SendMessageW(g.progress, PBM_SETMARQUEE, known ? FALSE : TRUE, 30);
    }
    if (known) SendMessageW(g.progress, PBM_SETPOS, static_cast<WPARAM>(done * 1000 / total), 0);
    std::wstring s = stage == L"download" ? T->stDownload : stage == L"copy" ? T->stCopy : stage == L"verify" ? T->stVerify : T->stExtract;
    if (stage == L"download") s += L" " + Mb(done) + (total ? L" / " + Mb(total) : std::wstring()) + L" MB";
    SetWindowTextW(g.status, s.c_str());
}

void OnInstalled() {
    bool ok;
    std::wstring err, tag;
    upd::ApplyResult res;
    {
        std::lock_guard<std::mutex> l(g.m);
        ok = g.installOk;
        err = g.installErr;
        res = g.res;
        tag = g.rel.tag;
    }
    if (!ok) {
        UpdateButtons();
        SetStatus(Fill(T->installFailed, {err}));
        return;
    }
    g.version = upd::InstalledVersion(g.dir);
    SetWindowTextW(g.current, Fill(T->current, {g.version}).c_str());
    SetWindowTextW(g.latest, Fill(T->upToDate, {tag}).c_str());
    UpdateButtons();  // 先按新版本收起「安装」，SetStatus 里再排版
    std::wstring s = Fill(T->installed, {tag});
    if (res.guestChanged) s += std::wstring(L"\n") + T->guestChanged;
    SetStatus(s);
    if (NeedsRegister(g.dir) &&
        (upd::IsElevated() || MessageBoxW(g.wnd, T->registerAsk, T->title, MB_YESNO | MB_ICONQUESTION) == IDYES)) {
        std::wstring regErr;
        SetStatus(s + L"\n" + (Reregister(regErr) ? std::wstring(T->registered) : Fill(T->registerFailed, {regErr})));
    }
}

HWND Child(const wchar_t* cls, const std::wstring& text, DWORD style, int id) {
    return CreateWindowExW(0, cls, text.c_str(), WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g.wnd,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
}

void Build() {
    g.intro = Child(L"STATIC", T->intro, SS_LEFT | SS_NOPREFIX, kIntro);
    g.policyBox = Child(L"BUTTON", T->policyBox, BS_GROUPBOX, kPolicyBox);
    const upd::Policy p = upd::ReadPolicy();
    for (int i = 0; i < 3; ++i) {
        g.radios[i] = Child(L"BUTTON", T->policies[i], BS_AUTORADIOBUTTON | BS_MULTILINE | WS_TABSTOP | (i == 0 ? WS_GROUP : 0), kRadio + i);
        if (static_cast<int>(p) == i) SendMessageW(g.radios[i], BM_SETCHECK, BST_CHECKED, 0);
    }
    g.versionBox = Child(L"BUTTON", T->versionBox, BS_GROUPBOX | WS_GROUP, kVersionBox);
    g.current = Child(L"STATIC", Fill(T->current, {g.version.empty() ? std::wstring(L"—") : g.version}), SS_LEFT | SS_NOPREFIX, kCurrent);
    g.location = Child(L"STATIC", Fill(T->location, {g.dir}), SS_LEFT | SS_NOPREFIX | SS_PATHELLIPSIS, kLocation);
    g.latest = Child(L"STATIC", g.release ? T->notChecked : T->dev, SS_LEFT | SS_NOPREFIX, kLatest);
    g.progress = Child(PROGRESS_CLASSW, L"", 0, kProgress);
    SendMessageW(g.progress, PBM_SETRANGE32, 0, 1000);
    g.status = Child(L"STATIC", LastCheckText(), SS_LEFT | SS_NOPREFIX, kStatus);
    g.check = Child(L"BUTTON", T->check, BS_PUSHBUTTON | WS_TABSTOP | WS_GROUP, kCheck);
    g.notes = Child(L"BUTTON", T->notes, BS_PUSHBUTTON | WS_TABSTOP, kNotes);
    g.install = Child(L"BUTTON", Fill(T->install, {L""}), BS_DEFPUSHBUTTON | WS_TABSTOP, kInstall);
    g.close = Child(L"BUTTON", T->close, BS_PUSHBUTTON | WS_TABSTOP, IDCANCEL);
}

LRESULT CALLBACK WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == IDCANCEL) {
                DestroyWindow(wnd);
            } else if (id == kCheck) {
                StartCheck();
            } else if (id == kInstall) {
                StartInstall();
            } else if (id == kNotes) {
                std::wstring page;
                {
                    std::lock_guard<std::mutex> l(g.m);
                    page = g.rel.page;
                }
                OpenUrl(page);
            } else if (id >= kRadio && id < kRadio + 3 && HIWORD(wp) == BN_CLICKED) {
                const auto p = static_cast<upd::Policy>(id - kRadio);
                if (p != upd::ReadPolicy()) {
                    if (upd::SavePolicy(p)) SetStatus(Fill(T->saved, {T->policies[id - kRadio]}));
                }
            }
            return 0;
        }
        case kChecked: OnChecked(); return 0;
        case kProgressMsg: OnProgress(); return 0;
        case kInstalled: OnInstalled(); return 0;
        case WM_DPICHANGED: {
            g.dpi = HIWORD(wp);
            UseFontAndIcons();
            const RECT* s = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(wnd, nullptr, s->left, s->top, s->right - s->left, s->bottom - s->top, SWP_NOZORDER | SWP_NOACTIVATE);
            Layout();
            return 0;
        }
        case WM_CLOSE:
            DestroyWindow(wnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(wnd, msg, wp, lp);
    }
}

int Settings(HINSTANCE instance, int show) {
    CreateMutexW(nullptr, FALSE, L"Local\\VMware-vGPU-update-ui");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (const HWND other = FindWindowW(kClass, nullptr)) {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }
    const INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);
    g.dir = upd::SelfDir();
    g.version = upd::InstalledVersion(g.dir);
    g.release = upd::IsReleasePackage(g.dir);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(static_cast<INT_PTR>(COLOR_BTNFACE + 1));
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    POINT cursor{};
    GetCursorPos(&cursor);
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY), &mi);
    g.wnd = CreateWindowExW(0, kClass, T->title, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, mi.rcWork.left + 64,
                            mi.rcWork.top + 64, 320, 240, nullptr, nullptr, instance, nullptr);
    if (!g.wnd) return 1;
    g.dpi = GetDpiForWindow(g.wnd);
    Build();
    UseFontAndIcons();
    UpdateButtons();
    Layout();
    ShowWindow(g.wnd, show);
    if (g.release) StartCheck();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(g.wnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return static_cast<int>(msg.wParam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    T = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE ? &kChinese : &kEnglish;
    // 日志放本包目录（清单外，更新不碰）；写不了就放 %LOCALAPPDATA%\VMware-vGPU。
    const std::wstring dir = upd::SelfDir();
    if (upd::CanWrite(dir)) {
        upd::SetLogFile(dir + L"\\vgpu-update.log");
    } else {
        wchar_t* local = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
            const std::wstring d = std::wstring(local) + L"\\VMware-vGPU";
            CreateDirectoryW(d.c_str(), nullptr);
            upd::SetLogFile(d + L"\\vgpu-update.log");
        }
        if (local) CoTaskMemFree(local);
    }
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 1) {
        if (std::wstring(argv[1]) == L"--background") {
            DWORD delay = 10000;
            std::wstring vmx;
            for (int i = 2; i < argc; ++i) {
                if (std::wstring(argv[i]) == L"--delay" && i + 1 < argc) delay = static_cast<DWORD>(_wtoi(argv[++i])) * 1000;
                else vmx = argv[i];
            }
            return Background(vmx, delay);
        }
        return Cli(argc, argv);
    }
    return Settings(instance, show);
}
