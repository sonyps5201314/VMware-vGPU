// updater.cpp：见 updater.h。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "updater.h"

#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>

#include <algorithm>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "../update/toast.h"
#include "setup_core.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace updater {

using setup::Fill;

namespace {

const wchar_t* Z(const wchar_t* zh, const wchar_t* en) { return setup::Chinese() ? zh : en; }

std::wstring Mb(uint64_t bytes) {
    wchar_t b[32];
    swprintf_s(b, L"%.1f", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return b;
}

void Record(const std::wstring& result) {
    upd::WriteString(L"UpdateLastCheck", upd::Now());
    upd::WriteString(L"UpdateLastResult", result);
}

// 起本程序（安装更新后是换进来的新版）：不带参数是设置窗口。
bool StartSelf(const wchar_t* verb, const std::wstring& args) {
    const std::wstring self = setup::SelfPath();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOASYNC;
    sei.lpVerb = verb;
    sei.lpFile = self.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&sei) != FALSE;
}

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

// ---- 通知 ----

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

}  // namespace

void OpenLog() {
    const std::wstring dir = upd::SelfDir();
    if (upd::CanWrite(dir)) {
        upd::SetLogFile(upd::Join(dir, L"vgpu-update.log"));
        return;
    }
    wchar_t* local = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
        const std::wstring d = upd::Join(local, setup::kProduct);
        upd::MakeDirs(d);
        upd::SetLogFile(upd::Join(d, L"vgpu-update.log"));
    }
    if (local) CoTaskMemFree(local);
}

void OpenUrl(const std::wstring& url) {
    if (url.rfind(L"https://", 0) == 0) ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

std::wstring StageText(const std::wstring& stage) {
    if (stage == L"download") return Z(L"正在下载", L"Downloading");
    if (stage == L"verify") return Z(L"正在校验", L"Verifying");
    if (stage == L"extract") return Z(L"正在解包", L"Extracting");
    if (stage == L"copy") return Z(L"正在复制文件", L"Copying files");
    return stage;
}

std::wstring StageAmount(const std::wstring& stage, uint64_t done, uint64_t total) {
    if (stage == L"download") return Mb(done) + (total ? L" / " + Mb(total) : std::wstring()) + L" MB";
    return std::to_wstring(done) + L" / " + std::to_wstring(total);
}

std::wstring LastCheckText() {
    const std::wstring when = upd::ReadString(L"UpdateLastCheck"), what = upd::ReadString(L"UpdateLastResult");
    if (when.empty()) return {};
    // 记的是 "available v0.3.0"、"latest …"、"error <原因>"、"installed …"、"failed v0.3.0: <原因>"（见 Check 与 Install）。
    const size_t sp = what.find(L' ');
    const std::wstring kind = what.substr(0, sp), rest = sp == std::wstring::npos ? std::wstring() : what.substr(sp + 1);
    const wchar_t* fmt = kind == L"available"   ? Z(L"有新版本 {}", L"{} is available")
                         : kind == L"latest"    ? Z(L"已是最新（{}）", L"up to date ({})")
                         : kind == L"error"     ? Z(L"检查失败：{}", L"check failed: {}")
                         : kind == L"installed" ? Z(L"已更新到 {}", L"updated to {}")
                         : kind == L"failed"    ? Z(L"更新失败：{}", L"update failed: {}")
                                                : nullptr;
    return Fill(Z(L"上次检查：{}，{}", L"Last check: {}, {}"), {when, fmt ? Fill(fmt, {rest}) : what});
}

Latest Check(const std::wstring& dir) {
    Latest l;
    l.ok = upd::FetchLatest(upd::Feed(), l.release, l.err);
    if (!l.ok) {
        Record(L"error " + l.err);
        return l;
    }
    l.newer = upd::IsReleasePackage(dir) &&
              upd::Compare(upd::ParseVersion(l.release.tag), upd::ParseVersion(upd::InstalledVersion(dir))) > 0;
    Record((l.newer ? L"available " : L"latest ") + l.release.tag);
    return l;
}

bool Reregister(std::wstring& err) {
    const std::wstring exe = setup::SelfPath();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = upd::IsElevated() ? L"open" : L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = L"--register";
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        err = exe + L"：" + upd::ErrorText(GetLastError());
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

// 别的副本登记着时，更新本包不去抢登记。退出码 3：映像劫持、开始菜单、开机项，或安装版卸载项里的版本与新版应有的不一致。
bool NeedsRegister(const std::wstring& dir) {
    if (!setup::SamePath(setup::RegisteredLauncher(), upd::Join(dir, L"vmx-launcher.exe"))) return false;
    const DWORD code = upd::RunHidden(setup::SelfPath(), L"--status", 60 * 1000);
    upd::Log(L"vgpu-setup --status 退出码 %lu", code);
    return code == 3;
}

bool Install(const upd::Release& r, const upd::Progress* p, upd::ApplyResult& res, std::wstring& err) {
    const std::wstring dir = upd::SelfDir();
    // 通知等人点的时候本包可能已经卸载了：不把它又装回来。
    if (!upd::IsReleasePackage(dir)) {
        err = Z(L"VMware-vGPU 已经卸载", L"VMware-vGPU has been uninstalled");
        return false;
    }
    const HANDLE m = CreateMutexW(nullptr, FALSE, L"Local\\VMware-vGPU-update-install");
    if (m && WaitForSingleObject(m, 0) == WAIT_TIMEOUT) {
        CloseHandle(m);
        err = Z(L"另一个更新正在进行", L"another update is in progress");
        return false;
    }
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

namespace {

// 通知里带进度地安装，装完通知结果（有按钮时等一会儿让用户点）。
bool InstallAndTell(toast::Toaster& t, const upd::Release& r) {
    toast::Spec s;
    s.title = Z(L"正在更新 VMware-vGPU", L"Updating VMware-vGPU");
    s.body = upd::InstalledVersion(upd::SelfDir()) + L" → " + r.tag;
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
        const bool counted = st == L"download" || st == L"copy";
        t.Progress(L"install", counted && total ? static_cast<double>(done) / static_cast<double>(total) : -1, StageText(st),
                   counted ? StageAmount(st, done, total) : std::wstring());
    };
    upd::ApplyResult res;
    std::wstring err;
    const bool ok = Install(r, &p, res, err);

    // 进度通知还在屏幕上时，同标签的替换只会悄悄进通知中心、不弹横幅：先收掉它，结果另起一条。
    t.Hide();
    toast::Spec done;
    done.tag = L"result";
    if (!ok) {
        done.title = Z(L"VMware-vGPU 更新失败", L"VMware-vGPU update failed");
        done.body = toast::WrapPath(err);
        done.launch = L"settings";
        done.actions.push_back({Z(L"打开 VMware-vGPU 设置", L"Open VMware-vGPU Settings"), L"settings"});
        const std::wstring a = WaitFor(t, done, 10 * 60 * 1000);
        if (a == L"settings" || a == L"open") StartSelf(L"open", L"");
        return false;
    }
    done.title = Fill(Z(L"VMware-vGPU 已更新到 {}", L"VMware-vGPU updated to {}"), {r.tag});
    done.body = Z(L"下次启动虚拟机时生效。", L"Virtual machines use it from their next start.");
    if (res.guestChanged) {
        done.body += Z(L"\nmacOS 的驱动也更新了：每台用本项目装的虚拟机下次开机前会自动重做引导盘。",
                       L"\nThe macOS drivers changed too: each virtual machine installed by this project gets a new boot disk before "
                       L"it next starts.");
    }
    std::wstring regErr;
    bool needRegister = false;
    if (NeedsRegister(upd::SelfDir())) {
        if (upd::IsElevated()) {
            if (!Reregister(regErr)) {
                done.body += L"\n" + Fill(Z(L"重新登记失败：{}", L"Registering again failed: {}"), {regErr});
            }
        } else {
            needRegister = true;
            done.body += Z(L"\n新版要更新登记的内容（映像劫持、开始菜单等），要以管理员身份重新登记。",
                           L"\nThe new version changes what VMware-vGPU registers (the launcher, Start menu entries); registering "
                           L"again needs administrator rights.");
        }
    }
    done.launch = L"notes";
    done.actions.push_back({Z(L"更新内容", L"What's new"), L"notes"});
    if (needRegister) done.actions.push_back({Z(L"重新登记", L"Register again"), L"register"});
    const std::wstring a = WaitFor(t, done, needRegister ? 60 * 60 * 1000 : 5 * 60 * 1000);
    if (a == L"notes" || a == L"open") OpenUrl(r.page);
    if (a == L"register" && !Reregister(regErr)) upd::Log(L"重新登记失败：%s", regErr.c_str());
    return true;
}

}  // namespace

int InstallWithToast(const upd::Release& r) {
    toast::RegisterAppId(setup::kProduct, EnsureIcon());
    toast::Toaster t;
    return InstallAndTell(t, r) ? 0 : 1;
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

    const Latest l = Check(dir);
    const upd::Release& r = l.release;
    const std::wstring current = upd::InstalledVersion(dir);
    if (!l.ok) {
        upd::Log(L"检查失败：%s", l.err.c_str());
        return 0;
    }
    if (!l.newer) {
        upd::Log(L"已是最新（本包 %s，最新 %s）", current.c_str(), r.tag.c_str());
        return 0;
    }
    if (policy == upd::Policy::Prompt && upd::ReadString(L"UpdateSkip") == r.tag) {
        upd::Log(L"有新版本 %s，用户选过跳过", r.tag.c_str());
        return 0;
    }
    upd::Log(L"有新版本 %s（本包 %s）", r.tag.c_str(), current.c_str());

    toast::RegisterAppId(setup::kProduct, EnsureIcon());
    toast::Toaster t;
    if (!t.Ok()) {
        upd::Log(L"通知不可用：%s", t.LastError().c_str());
        return 0;
    }
    const bool writable = upd::CanWrite(dir);
    if (policy == upd::Policy::Auto && writable) return InstallAndTell(t, r) ? 0 : 1;

    // 提示：等用户在通知上选（最多一小时，通知同时过期）。
    toast::Spec s;
    s.title = Fill(Z(L"VMware-vGPU {} 可以更新了", L"VMware-vGPU {} is available"), {r.tag});
    s.body = Fill(writable ? Z(L"当前 {}。更新只替换本程序的文件，下次启动虚拟机时生效。",
                               L"You have {}. The update replaces only this program's files and is used from the next virtual machine "
                               L"start.")
                           : Z(L"当前 {}。本程序装在需要管理员权限的位置，更新时会请求管理员权限。",
                               L"You have {}. This program is in a folder that needs administrator rights, so updating asks for them."),
                  {current});
    s.launch = L"settings";
    s.longDuration = true;
    s.expireSeconds = 3600;
    s.tag = L"available";
    s.actions.push_back({Z(L"立即更新", L"Update now"), L"install"});
    if (policy == upd::Policy::Prompt) s.actions.push_back({Z(L"跳过此版本", L"Skip this version"), L"skip"});
    s.actions.push_back({Z(L"以后再说", L"Later"), L"later"});
    const std::wstring a = WaitFor(t, s, 3600 * 1000);
    upd::Log(L"通知上的选择：%s", a.empty() ? L"（没有，过期）" : a.c_str());
    if (a == L"install") {
        if (!writable) return StartSelf(L"runas", L"--update " + r.tag + L" --toast") ? 0 : 1;
        return InstallAndTell(t, r) ? 0 : 1;
    }
    if (a == L"skip") upd::WriteString(L"UpdateSkip", r.tag);
    if (a == L"settings" || a == L"open") StartSelf(L"open", L"");
    return 0;
}

// ---------------------------------------------------------------------------------------------
// 自测

void SelfTest(const std::function<void(bool ok, const wchar_t* what)>& check) {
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

    // 不是发布包的目录（卸载以后就是这样）不装。
    if (!upd::IsReleasePackage(upd::SelfDir())) {
        upd::ApplyResult none;
        err.clear();
        check(!Install(r, nullptr, none, err) && !err.empty(), L"no install into a folder that is not a package");
    }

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
    const std::wstring root = setup::TempWork(L"update-selftest");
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
    write(pkg + L"\\VERSION", "v0.0.1\r\n");
    write(pkg + L"\\a.txt", "old a");
    write(pkg + L"\\gone.txt", "removed in next");
    write(pkg + L"\\same.txt", "unchanged");
    write(pkg + L"\\keep.log", "log is not in the manifest");
    CopyFileW(setup::SelfPath().c_str(), (pkg + L"\\lib.dll").c_str(), FALSE);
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
    check(upd::Apply(next, pkg, res, nullptr, err), (L"apply: " + err).c_str());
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
}

}  // namespace updater
