// toast.h：Windows 10/11 的通知（toast），WRL 直接调 Windows.UI.Notifications，不依赖 Windows App SDK。
//
// 踩坑记录（参考 F:\cppExercises\version_Antigravity 的 ChangeFileEncoding.cpp 与微软文档）：
//  - 桌面程序要有 AppUserModelID：本进程 SetCurrentProcessExplicitAppUserModelID，CreateToastNotifierWithId 用同一个；
//    再在 HKCU\Software\Classes\AppUserModelId\<id> 登记显示名，通知上显示"VMware-vGPU"而不是 id 原文。
//  - 折叠时只显示前两行：要紧的放标题与第一行。
//  - 长路径在反斜杠后插零宽空格（U+200B）才会折行，不然被截断。
//  - 按钮的 Activated 只在本进程还活着时收得到（进程退出后再点要 COM 激活器，这里不做）：等用户处理的通知，
//    进程就陪它等到过期，退出前把它撤掉，免得通知中心里留着点了没反应的通知。
//  - 回调在线程池线程上来，这里只把结果交给调用方（调用方自己投递回主线程）。
#pragma once

#include <windows.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace toast {

constexpr wchar_t kAppId[] = L"VMware-vGPU";

// 显示名与图标登记到 HKCU（每次启动都写，便宜），并设本进程的 AUMID。
void RegisterAppId(const std::wstring& displayName, const std::wstring& iconPath);

struct Action {
    std::wstring label;
    std::wstring argument;
};

struct Spec {
    std::wstring title;
    std::wstring body;                 // 可多行
    std::wstring launch;               // 点通知本身时交给 onActivated 的参数
    std::vector<Action> actions;       // 最多 5 个
    bool progress = false;             // 带进度条（值与状态用 Progress 更新）
    std::wstring progressTitle;
    std::wstring tag = L"vgpu";        // 同 tag 的新通知替换旧的
    int expireSeconds = 0;             // 0 = 系统缺省
    bool silent = false;               // 不出声
    bool suppressPopup = false;        // 不弹出，只进通知中心
    bool longDuration = false;         // 横幅停留约 25 秒（缺省约 7 秒）
};

enum class Dismissal { UserCanceled, ApplicationHidden, TimedOut, Failed };

class Toaster {
public:
    Toaster();
    ~Toaster();
    bool Ok() const;
    // 显示；onActivated(参数) 在用户点通知或按钮时调用，onDismissed 在关掉、过期或失败时调用。
    bool Show(const Spec& s, std::function<void(const std::wstring&)> onActivated,
              std::function<void(Dismissal)> onDismissed);
    // 更新带进度条的通知（同 tag）：value 0..1，<0 为不确定进度。
    bool Progress(const std::wstring& tag, double value, const std::wstring& status, const std::wstring& valueText);
    void Hide();  // 撤掉最近一次显示的通知
    std::wstring LastError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

std::wstring WrapPath(const std::wstring& path);  // 反斜杠后插 U+200B

}  // namespace toast
