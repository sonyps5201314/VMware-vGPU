// setup_core.h：VMware-vGPU 的安装、配置与卸载（与界面无关）。vgpu_setup.cpp 的安装向导与命令行都只调这里；
// 更新（updater.h）装完新版后经 `vgpu-setup --register` 重新登记，scripts\new-vm.ps1 经 `vgpu-setup --unlock` 解锁。
//
// 「一个包目录」指放着 vmx-launcher.exe 等程序的目录：安装版是安装目录（缺省 %ProgramFiles%\VMware-vGPU），
// 绿色版是解开 zip 的目录，开发时是构建树的 target\vmx-launcher。
//
// 登记（要管理员）：
//   - 映像劫持：vmware-vmx.exe、vmware-vmx-debug.exe、vmware-vmx-stats.exe 的 Debugger 指向包目录的 vmx-launcher.exe；
//   - 开始菜单（所有用户）的 VMware-vGPU 文件夹：包目录里有的几个程序的快捷方式；
//   - 开机项（HKLM Run）：包里有 new-macos-vm.exe 且选了时，登录后常驻它的 --watch（用 VMware 自带的向导装 macOS 时提醒）；
//   - 安装版另在「应用和功能」里登记卸载项。
// 选项（要不要开始菜单、开机项）记在 HKLM\SOFTWARE\VMware-vGPU，更新后重新登记时沿用。
#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

#include "../update/update_core.h"

namespace setup {

enum class Level { Info, Step, Warn, Error };
using Reporter = std::function<void(Level, const std::wstring&)>;

constexpr wchar_t kProduct[] = L"VMware-vGPU";
constexpr wchar_t kRepoUrl[] = L"https://github.com/sonyps5201314/VMware-vGPU";

bool Chinese();  // 界面语言是中文

// ---- VMware Workstation ------------------------------------------------------------------------
struct Vmware {
    bool found = false;
    std::wstring dir;      // 安装目录（不带末尾的反斜杠）
    std::wstring version;  // vmware.exe 的产品版本，如 26.5.0
};
Vmware FindVmware();
// 解锁状态：1 已解锁（vmware-vmx 带 Apple SMC 的 OSK）、0 没解锁、-1 查不了（err 说明，如没装 VMware）
int UnlockState(const Vmware& v, std::wstring& err);
// unlocker 要求 VMware 的窗口（vmware.exe）、Player、虚拟机都没开：开着的返回它的说明，都没开返回空。
std::wstring VmwareBusy();
// 有没有虚拟机在运行（vmware-vmx*.exe），与 VMware 的窗口开没开无关。
bool VmRunning();
std::vector<std::wstring> RunningVms(const Vmware& v);  // 在运行的虚拟机的 .vmx（vmrun list）
std::wstring VmName(const std::wstring& vmx);            // 虚拟机的名字（displayName，没有就用文件名）
// 请 VMware Workstation 关掉它的窗口（WM_CLOSE，等于点右上角的 ×，不强行结束）；没有窗口开着返回 false。
bool CloseVmwareWindow();
bool VmwareWindowOpen();  // VMware Workstation 的窗口开着（最小化的也算）
// 启动虚拟机：window 为真时在 VMware Workstation 的窗口里（vmware.exe -x），否则在后台（vmrun start … nogui，等它开起来）。
bool StartVm(const Vmware& v, const std::wstring& vmx, bool window, const Reporter& r);
// unlock.exe、relock.exe 所在的目录（<dir>\windows\unlock.exe、<dir>\iso\）：包里的 scripts\unlocker，源码树里 target\unlocker
std::wstring UnlockerDir(const std::wstring& pkg);
bool Unlock(const std::wstring& pkg, const Reporter& r);  // 没解锁才运行 unlock.exe；要管理员
bool Relock(const std::wstring& pkg, const Reporter& r);  // 运行 relock.exe，去掉补丁；要管理员

// ---- CPU 核心停放 --------------------------------------------------------------------------------
// Windows 停放核心时，虚拟机空转的 vCPU 挤在剩下的少数核心上，等它们的 vCPU 要排队 10～40 ms，客体的声音撕裂。
// 只改当前电源计划「接通电源」时的最少不停放核心数（两类核心都设 100%）；改前的值记在 HKLM\SOFTWARE\VMware-vGPU，还原用它。
int ParkingState();      // 1 插电时不停放（两类都是 100%）、0 会停放、-1 查不了
bool ParkingSaved();     // 记着改前的值（是本程序改的）
bool Unpark(const Reporter& r);          // 要管理员
bool RestoreParking(const Reporter& r);  // 按记下的值还原；要管理员

// ---- 登记 -------------------------------------------------------------------------------------
struct Options {
    bool shortcuts = true;
    bool watcher = true;
};
Options ReadOptions();  // 上次登记时的选项（没有记录时都是 true）
bool Register(const std::wstring& pkg, const Options& o, const Reporter& r);
// 撤销指向 pkg 的映像劫持、开始菜单快捷方式与开机项（pkg 为空：撤销所有指向 vmx-launcher 的）。别的程序登记的不碰。
bool Unregister(const std::wstring& pkg, const Reporter& r);
std::wstring RegisteredLauncher();  // vmware-vmx.exe 的映像劫持现在指向的程序（没有为空）
// 开机项起的提醒程序（new-macos-vm.exe --watch）用这个类名建一个消息窗口；新起的一份先关掉旧的。
constexpr wchar_t kWatcherClass[] = L"VMwareVgpuWatcher";
// 关掉本会话里在运行的提醒程序（pkg 不为空：只关程序在 pkg 里的），等它们退出；返回关了几个。
// Unregister 撤销开机项时、Register 不要开机项时调用。
int StopWatcher(const std::wstring& pkg);
// 登记与本包应有的一致吗：映像劫持指向本包、开始菜单与开机项与选项相符、卸载项的版本对。不一致的写进 diffs。
bool RegistrationCurrent(const std::wstring& pkg, std::vector<std::wstring>& diffs);
bool SamePath(const std::wstring& a, const std::wstring& b);  // 规范化后不分大小写地比较

// ---- 安装版 -----------------------------------------------------------------------------------
std::wstring DefaultInstallDir();  // %ProgramFiles%\VMware-vGPU
struct Installed {
    bool found = false;
    std::wstring dir, version;
};
Installed FindInstalled();  // 「应用和功能」里登记的安装
bool WriteUninstallEntry(const std::wstring& dir, const Reporter& r);
void RemoveUninstallEntry();
// 按包里的清单删文件（另删日志与更新留下的 *.vgpu-old-*），再删空了的目录；清单外的文件不动。删不掉的（在用）重启后删。
// self（缺省本程序）在要删的文件里时（从安装目录起的卸载）不算在用：本程序退出后由隐藏的 cmd 删掉它和空了的目录。
bool RemoveFiles(const std::wstring& dir, const Reporter& r, const std::wstring& self = {});
void RemoveUserData(const Reporter& r);  // HKCU\Software\VMware-vGPU（更新方式、显卡选择）与 %LOCALAPPDATA%\VMware-vGPU

// ---- 附带的发布包 --------------------------------------------------------------------------------
// setup.exe = vgpu-setup.exe + 发布包 zip + 56 字节的尾巴：zip 的偏移（u64）、长度（u64）、版本（UTF-8，补 0 到 32 字节）、
// "VGPUPAY1"。构建（scripts\build.ps1 -Dist 用 --make-setup）与 CI 的发布作业（python 写同样的尾巴）拼出它。
struct PayloadInfo {
    bool ok = false;
    std::wstring version;             // v0.3.0
    std::vector<std::wstring> names;  // 包里的文件，小写、反斜杠、相对包的顶层目录
    bool Has(const wchar_t* rel) const;
};
PayloadInfo ReadPayload(const std::wstring& exe);
bool HasPayload();  // 本程序带着发布包（是 setup.exe）
// 把 exe 附带的包解到 work，核对清单，返回包的顶层目录与其中的 VERSION
bool ExtractPayload(const std::wstring& exe, const std::wstring& work, std::wstring& top, std::wstring& version, std::wstring& err);
// 从本程序附带的包装到 dir（就地替换：已装的旧版被换掉，在用的文件改名挪开）
bool InstallFiles(const std::wstring& dir, const Reporter& r, const upd::Progress* p);
bool MakeSetup(const std::wstring& stub, const std::wstring& zip, const std::wstring& version, const std::wstring& out, std::wstring& err);

// ---- 杂项 -------------------------------------------------------------------------------------
std::wstring SelfPath();                      // 本程序的完整路径
std::wstring FullPath(const std::wstring& p);  // 完整路径（长文件名、不带末尾的反斜杠）
std::wstring TempWork(const wchar_t* what);  // %TEMP%\VMware-vGPU-<what>-<pid>
// 运行程序，等它结束，把标准输出与标准错误（按 UTF-8，不是 UTF-8 时按 OEM 代码页）逐行交给 line；返回退出码（起不来为 -1）。
// env 是 "名=值" 的列表，只加给这个子进程。
int RunCapture(const std::wstring& exe, const std::wstring& args, const std::vector<std::wstring>& env,
               const std::function<void(const std::wstring&)>& line);
std::wstring DecodeOutput(const std::string& bytes);  // 程序输出的一行：按 UTF-8，不是 UTF-8 时按 OEM 代码页
std::wstring Quote(const std::wstring& arg);  // 按 CommandLineToArgvW 的规则加引号
std::wstring Fill(const wchar_t* fmt, std::initializer_list<std::wstring> args);  // 把 fmt 里的 {} 依次换成 args

}  // namespace setup
