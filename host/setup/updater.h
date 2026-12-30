// updater.h：检查、下载并安装新版本（vgpu-setup 的一部分）。核对与替换文件在 update\update_core，通知在 update\toast。
//
//  - 启动器在 macOS 虚拟机开机时拉起 `vgpu-setup --background <.vmx>`（不等它）：按用户选的方式在后台检查——
//      prompt（缺省）  有新版本就弹通知，按「立即更新」才装；「跳过此版本」记下这个版本以后不再提示；
//      auto            直接下载安装，通知里显示进度，装完再通知结果；
//      off             什么也不做。
//    更新只替换本包目录里的文件（update_core.h），正在运行的虚拟机不受影响，下次开机用新版。
//  - 设置窗口的「检查更新」「安装」与命令行的 --check-update、--update 用同一套（vgpu_setup.cpp）。
// 设置存在 HKCU\Software\VMware-vGPU：UpdatePolicy、UpdateSkip、UpdateLastCheck、UpdateLastResult；
// UpdateFeed 可把 releases/latest 换成别的地址（测试用）。日志是本包目录（写不了时 %LOCALAPPDATA%\VMware-vGPU）的
// vgpu-update.log。
#pragma once

#include <functional>
#include <string>

#include "../update/update_core.h"

namespace updater {

void OpenLog();  // 之后的 upd::Log 写进 vgpu-update.log

struct Latest {
    bool ok = false;
    bool newer = false;  // 比 dir 里的包新
    upd::Release release;
    std::wstring err;
};
// 问最新的正式版，结果记进 UpdateLastCheck、UpdateLastResult。
Latest Check(const std::wstring& dir);

// 下载、核对、换进本包（同一时间只一个），结果记进 UpdateLastResult 与日志。
bool Install(const upd::Release& r, const upd::Progress* p, upd::ApplyResult& res, std::wstring& err);
// 装完新版后要不要重新登记：本包登记着，而新版的 vgpu-setup --status 说登记与它应有的不一致。
bool NeedsRegister(const std::wstring& dir);
// 运行（换进来的）vgpu-setup --register，不是管理员就请求提权。
bool Reregister(std::wstring& err);

// 启动器拉起的后台检查；delayMs 是让虚拟机先起来的时间。
int Background(const std::wstring& vmx, DWORD delayMs);
// 在通知里显示进度地安装，装完通知结果（通知上按「立即更新」、要管理员权限时以管理员身份起来的那一份）。
int InstallWithToast(const upd::Release& r);

std::wstring LastCheckText();  // 「上次检查：…」，没查过为空
// Progress 报的阶段（download、verify、extract、copy）的说法，与 download、copy 做了多少。
std::wstring StageText(const std::wstring& stage);
std::wstring StageAmount(const std::wstring& stage, uint64_t done, uint64_t total);
void OpenUrl(const std::wstring& url);

// 自测：版本比较、发布信息与清单的解析、就地替换与失败倒回。
void SelfTest(const std::function<void(bool ok, const wchar_t* what)>& check);

}  // namespace updater
