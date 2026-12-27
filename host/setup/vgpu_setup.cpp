// vgpu_setup.cpp：VMware-vGPU 的安装程序与设置。
//
// 同一个程序三种身份：
//  - setup.exe（vgpu-setup.exe 后面接着发布包，见 setup_core.h）：不带参数是安装向导。
//  - 包目录里的 vgpu-setup.exe（开始菜单的「VMware-vGPU 设置」）：不带参数是设置窗口——登记启动器、解锁 VMware、开始菜单、
//    开机项、核心停放与更新方式；安装版还能卸载（「应用和功能」里的卸载也调它：`vgpu-setup.exe --uninstall`）。
//  - 命令行：绿色版（zip）、脚本（scripts\new-vm.ps1 用 --unlock）与更新程序（--register、--status）用，见 Usage。
//
// 安装、登记、解锁、卸载只有命令行这一套做法：向导与设置窗口只收集选择、显示进度，真正的工作交给本程序的命令行——
// 以管理员身份再起自己（不是管理员时弹一次 UAC），经一个日志文件逐行取回它的输出、警告与错误（--log，见 Rec）。
// 命令行在普通权限下遇到要管理员的命令时也这样再起自己，把取回的输出转到控制台。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "setup_core.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace {

using setup::Level;

constexpr int kExitOk = 0, kExitFail = 1, kExitUsage = 2, kExitNotCurrent = 3;
constexpr int kExitCancelled = ERROR_CANCELLED;  // 1223：UAC 没同意
constexpr wchar_t kClass[] = L"VMwareVgpuSetup";

// ---------------------------------------------------------------------------------------------
// 文字（中文界面用中文，其余英文）

struct Text {
    const wchar_t* setupTitle;
    const wchar_t* configTitle;
    const wchar_t* uninstallTitle;
    const wchar_t* back;
    const wchar_t* next;
    const wchar_t* install;
    const wchar_t* cancel;
    const wchar_t* close;
    const wchar_t* finish;
    const wchar_t* uninstall;
    const wchar_t* browse;
    // 欢迎
    const wchar_t* welcomeHead;    // {} 版本
    const wchar_t* welcomeIntro;
    const wchar_t* vmwareFound;    // {} 版本、{} 目录
    const wchar_t* vmwareMissing;
    const wchar_t* upgrade;        // {} 已装、{} 目录、{} 新版本
    const wchar_t* reinstall;      // {} 版本、{} 目录
    const wchar_t* downgrade;      // {} 已装、{} 目录、{} 本程序的
    const wchar_t* otherLauncher;  // {} 现在登记的启动器
    const wchar_t* needAdmin;
    const wchar_t* license;
    // 选项
    const wchar_t* optionsHead;
    const wchar_t* location;
    const wchar_t* locationFixed;
    const wchar_t* optUnlock;
    const wchar_t* optUnlockDesc;
    const wchar_t* optUnlocked;
    const wchar_t* optNoVmware;
    const wchar_t* optUnpark;
    const wchar_t* optUnparkDesc;
    const wchar_t* optUnparked;
    const wchar_t* optShortcuts;
    const wchar_t* optShortcutsDesc;     // 没有「新建 macOS 虚拟机」时
    const wchar_t* optShortcutsDescNew;  // 有时
    const wchar_t* optWatcher;
    const wchar_t* optWatcherDesc;
    const wchar_t* policyBox;
    const wchar_t* policies[3];
    const wchar_t* closeVmware;  // {} 说明
    const wchar_t* badDir;
    // 进度
    const wchar_t* installingHead;
    const wchar_t* uninstallingHead;
    const wchar_t* workingHead;
    const wchar_t* elevating;
    const wchar_t* cancelledUac;
    const wchar_t* failed;  // {} 原因
    const wchar_t* exitCode;  // {} 退出码
    const wchar_t* warnPrefix;
    const wchar_t* errorPrefix;
    const wchar_t* stCopy;
    // 完成
    const wchar_t* doneHead;
    const wchar_t* doneBody;  // {} 版本、{} 目录
    const wchar_t* doneWarnings;
    const wchar_t* launchNewVm;
    // 设置
    const wchar_t* configHead;
    const wchar_t* cfgVersion;  // {} 版本、{} 目录
    const wchar_t* cfgDev;
    const wchar_t* cfgInstalled;
    const wchar_t* cfgPortable;
    const wchar_t* regOk;
    const wchar_t* regNone;
    const wchar_t* regOther;  // {} 路径
    const wchar_t* regStale;  // {} 差异
    const wchar_t* vmwareUnlocked;  // {} 版本
    const wchar_t* vmwareLocked;    // {} 版本
    const wchar_t* cfgNoVmware;
    const wchar_t* btnRegister;
    const wchar_t* btnUnlock;
    const wchar_t* btnUnregister;
    const wchar_t* btnUninstall;
    const wchar_t* saved;  // {} 策略
    const wchar_t* actionDone;
    const wchar_t* parkedByOther;
    // 卸载
    const wchar_t* uninstHead;  // {} 版本
    const wchar_t* uninstBody;  // {} 目录
    const wchar_t* vmsRunning;
    const wchar_t* optRemoveSettings;
    const wchar_t* optRestoreParking;
    const wchar_t* optRelock;
    const wchar_t* optRelockDesc;
    const wchar_t* uninstDoneHead;
    const wchar_t* uninstDone;
    const wchar_t* nothingToUninstall;  // {} 目录
    // 命令行
    const wchar_t* usage;
    const wchar_t* needPayload;
    const wchar_t* installedTo;  // {} 版本、{} 目录
    const wchar_t* unlockLater;
    const wchar_t* uninstalled;
};

const Text kChinese = {
    L"VMware-vGPU 安装程序",
    L"VMware-vGPU 设置",
    L"卸载 VMware-vGPU",
    L"< 上一步(&B)",
    L"下一步(&N) >",
    L"安装(&I)",
    L"取消",
    L"关闭",
    L"完成(&F)",
    L"卸载(&U)",
    L"浏览(&R)…",
    L"安装 VMware-vGPU {}",
    L"VMware-vGPU 让 VMware Workstation 里的 Intel 版 macOS 虚拟机用这台电脑的显卡绘制：桌面、浏览器、视频与游戏都有"
    L"硬件加速。只有本项目建的 macOS 虚拟机用它，别的虚拟机照常运行。",
    L"VMware Workstation {}：{}",
    L"没找到 VMware Workstation。可以先装本程序，但要装好 VMware Workstation（本项目在 26.5 上测过）才能新建、运行 "
    L"macOS 虚拟机。",
    L"已安装 {}（{}）：将升级到 {}，设置不变。",
    L"已安装 {}（{}）：将重新安装。",
    L"已安装 {}（{}），比本安装程序的 {} 新：继续会换成旧版。",
    L"现在 macOS 虚拟机经 {} 启动；安装后改用安装目录里的。",
    L"安装要管理员权限：点「安装」后 Windows 会请求一次。",
    L"VMware-vGPU 是自由软件（GPL-2.0-or-later 或 LGPL-3.0-or-later），不提供任何担保。它让 vmware-vmx 经本程序的启动器"
    L"启动，并按下一页的选择解锁 VMware、改电源设置。",
    L"选项",
    L"安装位置：",
    L"升级时位置不变；要换位置，先在「设置 > 应用」里卸载。",
    L"解锁 VMware 的 macOS 支持",
    L"用 unlocker 给 VMware 打补丁，macOS 虚拟机才能启动。解锁时 VMware 的窗口与所有虚拟机都要关着，它的服务会短暂"
    L"停止。VMware 升级后要重新解锁（新建 macOS 虚拟机时也会自动解锁）。",
    L"VMware 已解锁",
    L"没找到 VMware Workstation，装好它后再解锁（新建 macOS 虚拟机时会自动解锁）。",
    L"插着电源时不停放 CPU 核心（推荐）",
    L"Windows 停放 CPU 核心时，虚拟机的 vCPU 挤在剩下的少数核心上，macOS 的声音会卡顿、撕裂。只改当前电源计划「接通"
    L"电源」时的设置，耗电略多；卸载时可以还原。",
    L"插着电源时已不停放 CPU 核心",
    L"在开始菜单放快捷方式",
    L"开始菜单的 VMware-vGPU 文件夹：显卡切换（选 macOS 虚拟机用哪块显卡）、更新、设置（登记、解锁与卸载）。",
    L"开始菜单的 VMware-vGPU 文件夹：新建 macOS 虚拟机、显卡切换（选 macOS 虚拟机用哪块显卡）、更新、设置（登记、解锁与"
    L"卸载）。",
    L"用 VMware 自带的向导装 macOS 时提醒我",
    L"登录后在后台运行一个小程序：你在 VMware 的「新建虚拟机向导」里选了 macOS 的安装镜像时，它提示那样建的虚拟机"
    L"没有显卡加速，可以改用本项目的向导。",
    L"更新方式（每次启动 macOS 虚拟机时在后台检查）",
    {L"检查到新版本时通知我，我同意后再安装（推荐）", L"自动安装新版本，安装时通知我", L"不检查更新"},
    L"解锁前要关掉 VMware：{}。\n\n关掉 VMware Workstation 的窗口与所有虚拟机后点「重试」；或点「取消」回去，不勾选"
    L"「解锁」。",
    L"安装位置要是一个完整的路径，例如 C:\\Program Files\\VMware-vGPU。",
    L"正在安装",
    L"正在卸载",
    L"正在执行",
    L"等待管理员权限……",
    L"没有得到管理员权限，什么也没改。",
    L"失败：{}",
    L"退出码 {}",
    L"警告：",
    L"错误：",
    L"正在复制文件",
    L"安装完成",
    L"VMware-vGPU {} 已安装到 {}。本项目建的 macOS 虚拟机开机时用显卡加速；正在运行的虚拟机下次开机生效。",
    L"注意：",
    L"现在新建一台 macOS 虚拟机",
    L"VMware-vGPU 设置",
    L"版本 {}　位置 {}",
    L"开发构建",
    L"（安装版）",
    L"（绿色版）",
    L"登记：macOS 虚拟机经这里的启动器启动。",
    L"登记：还没登记，macOS 虚拟机没有显卡加速。点「登记」。",
    L"登记：macOS 虚拟机现在经 {} 启动。点「登记」改用这里的。",
    L"登记：与这个版本应有的不一致（{}）。点「登记」更新。",
    L"VMware Workstation {}：已解锁。",
    L"VMware Workstation {}：没解锁，macOS 虚拟机启动不了。点「解锁 VMware」。",
    L"没找到 VMware Workstation。",
    L"登记(&G)",
    L"解锁 VMware(&K)",
    L"撤销登记(&D)",
    L"卸载(&U)…",
    L"已保存：{}",
    L"完成。",
    L"插着电源时已不停放 CPU 核心（不是本程序改的）",
    L"卸载 VMware-vGPU {}",
    L"将删除 {} 里本程序的文件，撤销启动器的登记、开始菜单与开机项。你建的虚拟机不会被删除，但之后开机不再有显卡"
    L"加速。",
    L"有虚拟机开着：最好先关掉。不关也能卸载，正在用的文件在重启 Windows 后删除。",
    L"同时删除我的设置（更新方式、显卡选择）",
    L"还原 CPU 核心停放（安装时改过）",
    L"还原 VMware 的 macOS 解锁（去掉 unlocker 的补丁）",
    L"之后 VMware 里所有 macOS 虚拟机都启动不了。还要用 macOS 虚拟机（包括别的工具建的）时不要选。VMware 的窗口与所有"
    L"虚拟机要先关掉。",
    L"卸载完成",
    L"VMware-vGPU 已卸载。",
    L"这里没有可卸载的 VMware-vGPU：{}",
    L"用法：vgpu-setup.exe [命令] [选项]\n"
    L"  （不带参数）       setup.exe 是安装向导；包里的 vgpu-setup.exe 是设置窗口\n"
    L"  --install [--dir <目录>] [--policy prompt|auto|off] [--no-unlock] [--no-unpark] [--no-shortcuts] [--no-watcher]\n"
    L"                     （setup.exe）安装或升级到 <目录>（缺省是已装的位置或 %ProgramFiles%\\VMware-vGPU），再登记、\n"
    L"                     解锁 VMware、让插电时不停放 CPU 核心\n"
    L"  --register [--shortcuts|--no-shortcuts] [--watcher|--no-watcher] [--unpark|--restore-parking]\n"
    L"                     登记本目录的启动器（映像劫持 vmware-vmx）、开始菜单与开机项；没给的选项沿用上次的\n"
    L"  --unregister       撤销指向本目录的登记\n"
    L"  --unlock           VMware 没解锁就解锁（unlocker）；VMware 的窗口与所有虚拟机要先关掉\n"
    L"  --check-unlock     已解锁返回 0，没解锁返回 3\n"
    L"  --relock           去掉 unlocker 的补丁\n"
    L"  --unpark           插电时不停放 CPU 核心（防止虚拟机的声音撕裂）\n"
    L"  --restore-parking  还原本程序改过的核心停放设置\n"
    L"  --uninstall [--quiet] [--dir <目录>] [--relock] [--remove-settings] [--keep-parking]\n"
    L"                     卸载（不带 --quiet 是确认窗口）\n"
    L"  --status           版本、登记、VMware 与核心停放；登记与本包应有的一致返回 0，否则 3\n"
    L"要管理员的命令在普通权限下会请求一次 UAC。本程序是窗口程序：cmd 里用 start /wait 运行，PowerShell 里在命令后加\n"
    L"| Out-Host，才会等它结束。",
    L"只有 setup.exe 能 --install（它带着安装包）",
    L"已安装 {} 到 {}",
    L"没能解锁 VMware：新建 macOS 虚拟机时会再试；也可以关掉 VMware 后在「VMware-vGPU 设置」里点「解锁 VMware」。",
    L"已卸载",
};

const Text kEnglish = {
    L"VMware-vGPU Setup",
    L"VMware-vGPU Settings",
    L"Uninstall VMware-vGPU",
    L"< &Back",
    L"&Next >",
    L"&Install",
    L"Cancel",
    L"Close",
    L"&Finish",
    L"&Uninstall",
    L"B&rowse…",
    L"Install VMware-vGPU {}",
    L"VMware-vGPU lets Intel macOS virtual machines in VMware Workstation draw with this computer's graphics card: the "
    L"desktop, browsers, video and games are hardware accelerated. Only macOS virtual machines made by this project use "
    L"it; other virtual machines run as before.",
    L"VMware Workstation {}: {}",
    L"VMware Workstation was not found. You can install VMware-vGPU first, but macOS virtual machines need VMware "
    L"Workstation (tested with 26.5) to be created and run.",
    L"{} is installed in {}: it is upgraded to {}, keeping your settings.",
    L"{} is installed in {}: it is installed again.",
    L"{} is installed in {}, which is newer than this setup's {}: continuing replaces it with the older version.",
    L"macOS virtual machines now start through {}; after setup they use the one in the install folder.",
    L"Setup needs administrator rights: Windows asks once after you click Install.",
    L"VMware-vGPU is free software (GPL-2.0-or-later or LGPL-3.0-or-later) and comes with no warranty. It makes "
    L"vmware-vmx start through its launcher, and unlocks VMware and changes power settings as chosen on the next page.",
    L"Options",
    L"Install to:",
    L"An upgrade keeps the folder. To move it, uninstall first in Settings > Apps.",
    L"Unlock macOS support in VMware",
    L"unlocker patches VMware so that macOS virtual machines can start. VMware's window and all virtual machines must be "
    L"closed while it runs, and VMware's services stop briefly. After a VMware upgrade, unlock again (creating a macOS "
    L"virtual machine also does it).",
    L"VMware is unlocked",
    L"VMware Workstation was not found: unlock after installing it (creating a macOS virtual machine also does it).",
    L"Keep CPU cores unparked on AC power (recommended)",
    L"When Windows parks CPU cores, the virtual machine's vCPUs crowd onto the few cores left, and macOS sound stutters and "
    L"tears. Only the plugged-in setting of the current power plan changes, using slightly more power; uninstalling can "
    L"restore it.",
    L"CPU cores are already kept unparked on AC power",
    L"Add Start menu shortcuts",
    L"A VMware-vGPU folder in the Start menu: GPU Selection (which GPU macOS virtual machines use), Updates, and Setup "
    L"(registration, unlocking, uninstalling).",
    L"A VMware-vGPU folder in the Start menu: New macOS VM, GPU Selection (which GPU macOS virtual machines use), Updates, "
    L"and Setup (registration, unlocking, uninstalling).",
    L"Remind me when VMware's own wizard installs macOS",
    L"A small program runs in the background after you sign in. When you pick a macOS installer image in VMware's New "
    L"Virtual Machine Wizard, it tells you that such a virtual machine has no GPU acceleration and offers this project's "
    L"wizard instead.",
    L"Updates (checked in the background each time a macOS virtual machine starts)",
    {L"Tell me when there is a new version, and install it when I agree (recommended)",
     L"Install new versions automatically, and tell me while installing", L"Don't check for updates"},
    L"VMware must be closed before unlocking: {}.\n\nClose VMware Workstation and all virtual machines, then click "
    L"Retry; or click Cancel to go back and clear \"Unlock\".",
    L"The install folder must be a full path, such as C:\\Program Files\\VMware-vGPU.",
    L"Installing",
    L"Uninstalling",
    L"Working",
    L"Waiting for administrator rights…",
    L"Administrator rights were not granted; nothing was changed.",
    L"Failed: {}",
    L"exit code {}",
    L"Warning: ",
    L"Error: ",
    L"Copying files",
    L"Setup complete",
    L"VMware-vGPU {} is installed in {}. macOS virtual machines made by this project use GPU acceleration when they start; "
    L"running ones use it from their next start.",
    L"Note:",
    L"Create a macOS virtual machine now",
    L"VMware-vGPU Settings",
    L"Version {}   Folder {}",
    L"development build",
    L" (installed)",
    L" (portable)",
    L"Registration: macOS virtual machines start through the launcher here.",
    L"Registration: not registered, so macOS virtual machines have no GPU acceleration. Click Register.",
    L"Registration: macOS virtual machines now start through {}. Click Register to use the one here.",
    L"Registration: differs from what this version needs ({}). Click Register to update it.",
    L"VMware Workstation {}: unlocked.",
    L"VMware Workstation {}: not unlocked, so macOS virtual machines cannot start. Click Unlock VMware.",
    L"VMware Workstation was not found.",
    L"Re&gister",
    L"Unloc&k VMware",
    L"Unregister (&D)",
    L"&Uninstall…",
    L"Saved: {}",
    L"Done.",
    L"CPU cores are kept unparked on AC power (not changed by VMware-vGPU)",
    L"Uninstall VMware-vGPU {}",
    L"VMware-vGPU's files in {} are removed, and its launcher registration, Start menu entries and startup entry are "
    L"undone. Your virtual machines are kept, but they no longer start with GPU acceleration.",
    L"A virtual machine is running: better shut it down first. You can still uninstall; files in use are removed when "
    L"Windows restarts.",
    L"Also remove my settings (update policy, GPU choice)",
    L"Restore CPU core parking (changed during setup)",
    L"Undo VMware's macOS unlock (remove the unlocker patches)",
    L"Afterwards no macOS virtual machine starts in VMware. Leave this cleared if you still use macOS virtual machines, "
    L"including ones made by other tools. VMware's window and all virtual machines must be closed first.",
    L"Uninstall complete",
    L"VMware-vGPU has been uninstalled.",
    L"There is no VMware-vGPU to uninstall here: {}",
    L"Usage: vgpu-setup.exe [command] [options]\n"
    L"  (no arguments)     setup.exe opens the setup wizard; vgpu-setup.exe in a package opens the settings window\n"
    L"  --install [--dir <folder>] [--policy prompt|auto|off] [--no-unlock] [--no-unpark] [--no-shortcuts] [--no-watcher]\n"
    L"                     (setup.exe) install or upgrade into <folder> (default: the installed one, or\n"
    L"                     %ProgramFiles%\\VMware-vGPU), then register, unlock VMware and keep CPU cores unparked on AC power\n"
    L"  --register [--shortcuts|--no-shortcuts] [--watcher|--no-watcher] [--unpark|--restore-parking]\n"
    L"                     register this folder's launcher (image hijack of vmware-vmx), Start menu and startup entries;\n"
    L"                     options not given keep their last values\n"
    L"  --unregister       undo the registration that points to this folder\n"
    L"  --unlock           unlock VMware (unlocker) if needed; close VMware's window and all virtual machines first\n"
    L"  --check-unlock     exit code 0 if VMware is unlocked, 3 if not\n"
    L"  --relock           remove the unlocker patches\n"
    L"  --unpark           keep CPU cores unparked on AC power (stops sound tearing in virtual machines)\n"
    L"  --restore-parking  restore the core parking settings VMware-vGPU changed\n"
    L"  --uninstall [--quiet] [--dir <folder>] [--relock] [--remove-settings] [--keep-parking]\n"
    L"                     uninstall (without --quiet, a confirmation window opens)\n"
    L"  --status           version, registration, VMware and core parking; exit code 0 if the registration is what\n"
    L"                     this package needs, 3 if not\n"
    L"Commands that need administrator rights ask once through UAC. This is a windowed program: in cmd run it with\n"
    L"start /wait, and in PowerShell append | Out-Host, to wait for it.",
    L"Only setup.exe can --install (it carries the package)",
    L"Installed {} in {}",
    L"VMware was not unlocked: creating a macOS virtual machine tries again, or close VMware and click Unlock VMware in "
    L"VMware-vGPU Setup.",
    L"Uninstalled",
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

std::wstring Join(const std::vector<std::wstring>& v, const wchar_t* sep) {
    std::wstring s;
    for (const std::wstring& x : v) s += (s.empty() ? L"" : sep) + x;
    return s;
}

// ---------------------------------------------------------------------------------------------
// 命令行与输出记录
//
// 管理员身份的子进程用 --log <文件> 把输出一行一条记录地写进文件（UTF-8）：`I 文字`（信息）、`S 文字`（步骤）、
// `W 文字`（警告）、`E 文字`（错误）、`P <已做> <总数> <阶段>`（进度）。起它的一方（界面或普通权限的命令行）边读边显示。

struct Rec {
    wchar_t kind = L'I';
    std::wstring text;
    uint64_t done = 0, total = 0;
};

wchar_t KindOf(Level l) {
    switch (l) {
        case Level::Step: return L'S';
        case Level::Warn: return L'W';
        case Level::Error: return L'E';
        default: return L'I';
    }
}

std::wstring Encode(const Rec& r) {
    std::wstring t = r.text;
    std::replace(t.begin(), t.end(), L'\r', L' ');
    std::replace(t.begin(), t.end(), L'\n', L' ');
    if (r.kind == L'P') return L"P " + std::to_wstring(r.done) + L" " + std::to_wstring(r.total) + L" " + t;
    return std::wstring(1, r.kind) + L" " + t;
}

Rec Decode(const std::wstring& line) {
    Rec r;
    if (line.size() < 2 || line[1] != L' ' || !wcschr(L"ISWEP", line[0])) {
        r.text = line;
        return r;
    }
    r.kind = line[0];
    r.text = line.substr(2);
    if (r.kind == L'P') {
        wchar_t* end = nullptr;
        r.done = wcstoull(r.text.c_str(), &end, 10);
        r.total = wcstoull(end, &end, 10);
        r.text = upd::Trimmed(end);
    }
    return r;
}

std::wstring StageText(const std::wstring& stage) { return stage == L"copy" ? T->stCopy : stage; }

std::wstring Human(const Rec& r) {
    switch (r.kind) {
        case L'W': return T->warnPrefix + r.text;
        case L'E': return T->errorPrefix + r.text;
        case L'P':
            return L"  " + StageText(r.text) + (r.total ? L" " + std::to_wstring(r.done * 100 / r.total) + L"%" : std::wstring());
        default: return r.text;
    }
}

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
    std::wstring s = line + L"\n";
    DWORD mode = 0, n = 0;
    if (GetConsoleMode(h, &mode)) {
        WriteConsoleW(h, s.c_str(), static_cast<DWORD>(s.size()), &n, nullptr);
    } else {
        // 重定向（管道、文件）：UTF-8，换行用 CRLF。
        size_t at = 0;
        while ((at = s.find(L'\n', at)) != std::wstring::npos) {
            if (at == 0 || s[at - 1] != L'\r') s.insert(at++, 1, L'\r');
            ++at;
        }
        const std::string u = upd::Narrow(s);
        WriteFile(h, u.data(), static_cast<DWORD>(u.size()), &n, nullptr);
    }
}

// 命令行的输出：有 --log 时写记录（给起它的一方读），否则写控制台。
struct Sink {
    HANDLE log = INVALID_HANDLE_VALUE;
    int warnings = 0, errors = 0;
    int lastPct = -1;

    void Emit(const Rec& r) {
        if (r.kind == L'W') ++warnings;
        if (r.kind == L'E') ++errors;
        if (log != INVALID_HANDLE_VALUE) {
            const std::string u = upd::Narrow(Encode(r) + L"\n");
            DWORD n = 0;
            WriteFile(log, u.data(), static_cast<DWORD>(u.size()), &n, nullptr);
            return;
        }
        Out(Human(r));
    }
    void Say(wchar_t kind, const std::wstring& text) { Emit(Rec{kind, text}); }
    setup::Reporter Reporter() {
        return [this](Level l, const std::wstring& t) { Say(KindOf(l), t); };
    }
    // 出错只算警告的步骤（安装时的解锁、核心停放）
    setup::Reporter Soft() {
        return [this](Level l, const std::wstring& t) { Say(l == Level::Error ? L'W' : KindOf(l), t); };
    }
    upd::Progress Progress() {
        upd::Progress p;
        p.report = [this](const wchar_t* stage, uint64_t done, uint64_t total) {
            if (!total) return;
            const int pct = static_cast<int>(done * 100 / total);
            // 记录给界面的进度条：每个百分点一条；控制台每 10%。
            if (pct == lastPct || (log == INVALID_HANDLE_VALUE && pct % 10 != 0)) return;
            lastPct = pct;
            Emit(Rec{L'P', stage, done, total});
        };
        return p;
    }
};

struct Args {
    std::vector<std::wstring> v;
    bool Has(const wchar_t* f) const {
        return std::any_of(v.begin(), v.end(), [f](const std::wstring& a) { return _wcsicmp(a.c_str(), f) == 0; });
    }
    std::wstring Value(const wchar_t* f) const {
        for (size_t i = 0; i + 1 < v.size(); ++i) {
            if (_wcsicmp(v[i].c_str(), f) == 0) return v[i + 1];
        }
        return {};
    }
    // 除去 --log 与它的值，重新拼成命令行
    std::wstring Line() const {
        std::wstring s;
        for (size_t i = 0; i < v.size(); ++i) {
            if (_wcsicmp(v[i].c_str(), L"--log") == 0) {
                ++i;
                continue;
            }
            s += (s.empty() ? L"" : L" ") + setup::Quote(v[i]);
        }
        return s;
    }
};

// 以管理员身份（已是管理员就直接）起 exe 的命令行 args，逐条把它的记录交给 sink；返回它的退出码。
int Relay(const std::wstring& exe, const std::wstring& args, HWND owner, const std::function<void(const Rec&)>& sink) {
    const std::wstring logPath = setup::TempWork(L"log") + L"-" + std::to_wstring(GetTickCount64()) + L".log";
    const HANDLE create = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                      CREATE_ALWAYS, 0, nullptr);
    if (create == INVALID_HANDLE_VALUE) {
        sink(Rec{L'E', logPath + L"：" + upd::ErrorText(GetLastError())});
        return kExitFail;
    }
    CloseHandle(create);
    const bool elevated = upd::IsElevated();
    if (!elevated) sink(Rec{L'S', T->elevating});
    const std::wstring params = args + L" --log " + setup::Quote(logPath);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.hwnd = owner;
    sei.lpVerb = elevated ? L"open" : L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        const DWORD e = GetLastError();
        DeleteFileW(logPath.c_str());
        if (e == ERROR_CANCELLED) return kExitCancelled;
        sink(Rec{L'E', exe + L"：" + upd::ErrorText(e)});
        return kExitFail;
    }
    const HANDLE f = CreateFileW(logPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, 0, nullptr);
    std::string pending;
    const auto drain = [&] {
        if (f == INVALID_HANDLE_VALUE) return;
        char buf[8192];
        DWORD got = 0;
        while (ReadFile(f, buf, sizeof buf, &got, nullptr) && got) pending.append(buf, got);
        size_t pos;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string one = pending.substr(0, pos);
            pending.erase(0, pos + 1);
            if (!one.empty() && one.back() == '\r') one.pop_back();
            sink(Decode(upd::Widen(one)));
        }
    };
    while (WaitForSingleObject(sei.hProcess, 100) == WAIT_TIMEOUT) drain();
    drain();
    if (!pending.empty()) sink(Decode(upd::Widen(pending)));
    DWORD code = kExitFail;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    DeleteFileW(logPath.c_str());
    return static_cast<int>(code);
}

// ---------------------------------------------------------------------------------------------
// 命令

std::wstring VersionOr(const std::wstring& dir, const wchar_t* dev) {
    const std::wstring v = upd::InstalledVersion(dir);
    return v.empty() ? std::wstring(dev) : v;
}

bool IsInstalledCopy(const std::wstring& pkg) {
    const setup::Installed inst = setup::FindInstalled();
    return inst.found && setup::SamePath(inst.dir, pkg);
}

int Status(Sink& out) {
    const bool zh = setup::Chinese();
    const std::wstring pkg = upd::SelfDir();
    out.Say(L'I', Fill(T->cfgVersion, {VersionOr(pkg, T->cfgDev), pkg}) +
                      (IsInstalledCopy(pkg) ? T->cfgInstalled : (upd::IsReleasePackage(pkg) ? T->cfgPortable : L"")));
    std::vector<std::wstring> diffs;
    const bool current = setup::RegistrationCurrent(pkg, diffs);
    if (current) {
        out.Say(L'I', T->regOk);
    } else {
        out.Say(L'I', Fill(T->regStale, {Join(diffs, zh ? L"；" : L"; ")}));
    }
    const setup::Vmware vm = setup::FindVmware();
    std::wstring err;
    const int unlock = setup::UnlockState(vm, err);
    out.Say(L'I', !vm.found ? std::wstring(T->cfgNoVmware)
                            : Fill(unlock == 1 ? T->vmwareUnlocked : T->vmwareLocked, {vm.version + L"（" + vm.dir + L"）"}));
    const int parking = setup::ParkingState();
    out.Say(L'I', parking == 1 ? (zh ? L"核心停放：插着电源时不停放" : L"Core parking: cores stay unparked on AC power")
                               : (zh ? L"核心停放：插着电源时也会停放（虚拟机的声音可能撕裂）"
                                     : L"Core parking: cores are parked on AC power too (sound in virtual machines may tear)"));
    out.Say(L'I', (zh ? L"更新方式：" : L"Update policy: ") + std::wstring(upd::PolicyName(upd::ReadPolicy())));
    return current ? kExitOk : kExitNotCurrent;
}

int SelfTest(Sink& out);

int Cli(const Args& a, Sink& out) {
    if (a.Has(L"--help") || a.Has(L"-h") || a.Has(L"/?")) {
        Out(T->usage);
        return kExitOk;
    }
    if (a.Has(L"--self-test")) return SelfTest(out);
    if (a.Has(L"--status")) return Status(out);
    if (a.Has(L"--make-setup")) {
        std::wstring err;
        if (!setup::MakeSetup(setup::SelfPath(), a.Value(L"--zip"), a.Value(L"--version"), a.Value(L"--out"), err)) {
            out.Say(L'E', err);
            return kExitFail;
        }
        out.Say(L'I', a.Value(L"--out"));
        return kExitOk;
    }
    const setup::Vmware vm = setup::FindVmware();
    std::wstring err;
    if (a.Has(L"--check-unlock")) {
        const int s = setup::UnlockState(vm, err);
        out.Say(s < 0 ? L'E' : L'I', s < 0 ? err : Fill(s == 1 ? T->vmwareUnlocked : T->vmwareLocked, {vm.version}));
        return s == 1 ? kExitOk : (s == 0 ? kExitNotCurrent : kExitFail);
    }

    const bool install = a.Has(L"--install"), reg = a.Has(L"--register"), unreg = a.Has(L"--unregister");
    const bool uninstall = a.Has(L"--uninstall"), unlock = a.Has(L"--unlock"), relock = a.Has(L"--relock");
    const bool unpark = a.Has(L"--unpark"), restore = a.Has(L"--restore-parking");
    if (!install && !reg && !unreg && !uninstall && !unlock && !relock && !unpark && !restore) {
        Out(T->usage);
        return kExitUsage;
    }
    // 只是解锁且已经解锁了：不必提权。
    const bool onlyUnlock = unlock && !install && !reg && !unreg && !uninstall && !relock && !unpark && !restore;
    if (onlyUnlock && setup::UnlockState(vm, err) == 1) {
        out.Say(L'I', Fill(T->vmwareUnlocked, {vm.version}));
        return kExitOk;
    }
    if (!upd::IsElevated() && out.log == INVALID_HANDLE_VALUE) {
        return Relay(setup::SelfPath(), a.Line(), nullptr, [&](const Rec& r) { out.Emit(r); });
    }
    const setup::Reporter r = out.Reporter();
    const bool zh = setup::Chinese();

    if (install) {
        if (!setup::HasPayload()) {
            out.Say(L'E', T->needPayload);
            return kExitFail;
        }
        const setup::Installed inst = setup::FindInstalled();
        std::wstring dir = a.Value(L"--dir");
        if (dir.empty()) dir = inst.found ? inst.dir : setup::DefaultInstallDir();
        dir = setup::FullPath(dir);
        const upd::Progress p = out.Progress();
        if (!setup::InstallFiles(dir, r, &p)) return kExitFail;
        if (!setup::WriteUninstallEntry(dir, r)) return kExitFail;
        setup::Options o = setup::ReadOptions();
        if (a.Has(L"--no-shortcuts")) o.shortcuts = false;
        if (a.Has(L"--shortcuts")) o.shortcuts = true;
        if (a.Has(L"--no-watcher")) o.watcher = false;
        if (a.Has(L"--watcher")) o.watcher = true;
        if (!setup::Register(dir, o, r)) return kExitFail;
        if (const std::wstring pol = a.Value(L"--policy"); !pol.empty()) {
            upd::Policy policy;
            if (upd::ParsePolicy(pol, policy) && upd::SavePolicy(policy)) {
                out.Say(L'I', (zh ? L"更新方式：" : L"Update policy: ") + std::wstring(upd::PolicyName(policy)));
            }
        }
        if (!a.Has(L"--no-unpark")) setup::Unpark(out.Soft());
        if (!a.Has(L"--no-unlock") && vm.found && !setup::Unlock(dir, out.Soft())) out.Say(L'W', T->unlockLater);
        out.Say(L'S', Fill(T->installedTo, {upd::InstalledVersion(dir), dir}));
        return kExitOk;
    }

    if (uninstall) {
        const setup::Installed inst = setup::FindInstalled();
        std::wstring dir = a.Value(L"--dir");
        if (dir.empty()) dir = inst.found ? inst.dir : upd::SelfDir();
        dir = setup::FullPath(dir);
        if (!upd::Exists(upd::Join(dir, L"vmx-launcher.exe")) && !upd::Exists(upd::Join(dir, L"SHA256SUMS"))) {
            out.Say(L'E', Fill(T->nothingToUninstall, {dir}));
            return kExitFail;
        }
        bool ok = setup::Unregister(dir, r);
        if (!a.Has(L"--keep-parking") && setup::ParkingSaved()) ok = setup::RestoreParking(r) && ok;
        if (a.Has(L"--relock") && !setup::Relock(dir, r)) ok = false;
        ok = setup::RemoveFiles(dir, r) && ok;
        if (inst.found && setup::SamePath(inst.dir, dir)) setup::RemoveUninstallEntry();
        // 选项（开始菜单、开机项）只对装着的那一份有用。
        RegDeleteKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\VMware-vGPU", KEY_WOW64_64KEY, 0);
        if (a.Has(L"--remove-settings")) setup::RemoveUserData(r);
        out.Say(L'S', T->uninstalled);
        return ok ? kExitOk : kExitFail;
    }

    bool ok = true;
    const std::wstring pkg = upd::SelfDir();
    if (unreg) ok = setup::Unregister(pkg, r) && ok;
    if (reg) {
        setup::Options o = setup::ReadOptions();
        if (a.Has(L"--no-shortcuts")) o.shortcuts = false;
        if (a.Has(L"--shortcuts")) o.shortcuts = true;
        if (a.Has(L"--no-watcher")) o.watcher = false;
        if (a.Has(L"--watcher")) o.watcher = true;
        ok = setup::Register(pkg, o, r) && ok;
    }
    if (unpark) ok = setup::Unpark(r) && ok;
    if (restore) ok = setup::RestoreParking(r) && ok;
    if (relock) ok = setup::Relock(pkg, r) && ok;
    if (unlock) ok = setup::Unlock(pkg, r) && ok;
    return ok ? kExitOk : kExitFail;
}

// ---------------------------------------------------------------------------------------------
// 自测（scripts\build.ps1 -Test 跑）：引号、记录、附带的包（拼 setup、读目录、解开并核对）。

int SelfTest(Sink& out) {
    int failed = 0;
    const auto check = [&](bool ok, const wchar_t* what) {
        if (!ok) {
            ++failed;
            Out(std::wstring(L"FAIL ") + what);
        }
    };
    for (const wchar_t* s : {L"plain", L"", L"with space", L"quote\"inside", L"trail\\", L"trail space\\", L"a\\\\\"b", L"中文 路径", L"tab\there"}) {
        const std::wstring cmd = L"x.exe " + setup::Quote(s) + L" end";
        int argc = 0;
        wchar_t** argv = CommandLineToArgvW(cmd.c_str(), &argc);
        check(argv && argc == 3 && std::wstring(argv[1]) == s && std::wstring(argv[2]) == L"end", s);
        if (argv) LocalFree(argv);
    }
    const Rec p = Decode(Encode(Rec{L'P', L"copy", 5, 10}));
    check(p.kind == L'P' && p.done == 5 && p.total == 10 && p.text == L"copy", L"progress record");
    const Rec w = Decode(Encode(Rec{L'W', L"two\nlines"}));
    check(w.kind == L'W' && w.text == L"two lines", L"warning record");
    check(Decode(L"no kind").text == L"no kind", L"plain line");

    // 附带的包：一个小发布包（VERSION、文件、两份清单）打成 zip，拼在本程序后面，再读出来、解开、核对。
    const std::wstring root = setup::TempWork(L"selftest");
    upd::RemoveTree(root);
    const std::wstring pkg = root + L"\\VMware-vGPU-v9.9.9-windows-x64";
    const auto write = [](const std::wstring& path, const std::string& data) {
        upd::MakeDirs(upd::Parent(path));
        const HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD n = 0;
        if (f != INVALID_HANDLE_VALUE) {
            WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &n, nullptr);
            CloseHandle(f);
        }
    };
    write(pkg + L"\\VERSION", "v9.9.9\r\n");
    write(pkg + L"\\vmx-launcher.exe", "launcher");
    write(pkg + L"\\new-macos-vm.exe", "wizard");
    write(pkg + L"\\guest\\k.kext\\Info.plist", "kext");
    write(pkg + L"\\guest\\SHA256SUMS", upd::Sha256File(pkg + L"\\guest\\k.kext\\Info.plist") + "  ./k.kext/Info.plist\n");
    std::string sums;
    for (const wchar_t* f : {L"VERSION", L"vmx-launcher.exe", L"new-macos-vm.exe", L"guest\\k.kext\\Info.plist", L"guest\\SHA256SUMS"}) {
        std::string rel = upd::Narrow(f);
        std::replace(rel.begin(), rel.end(), '\\', '/');
        sums += upd::Sha256File(pkg + L"\\" + f) + "  " + rel + "\n";
    }
    write(pkg + L"\\SHA256SUMS", sums);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring zip = root + L"\\pkg.zip", exe = root + L"\\setup.exe";
    const int tar = setup::RunCapture(upd::Join(sys, L"tar.exe"),
                                      L"-a -c -f " + setup::Quote(zip) + L" -C " + setup::Quote(root) + L" VMware-vGPU-v9.9.9-windows-x64", {},
                                      nullptr);
    check(tar == 0, L"tar zip");
    std::wstring err;
    check(setup::MakeSetup(setup::SelfPath(), zip, L"v9.9.9", exe, err), L"make setup");
    const setup::PayloadInfo info = setup::ReadPayload(exe);
    check(info.ok && info.version == L"v9.9.9" && info.Has(L"new-macos-vm.exe") && info.Has(L"guest\\k.kext\\info.plist") &&
              !info.Has(L"VMware-vGPU-v9.9.9-windows-x64\\VERSION"),
          L"read payload");
    check(!setup::ReadPayload(setup::SelfPath()).ok || setup::HasPayload(), L"plain exe has no payload");
    std::wstring top, version;
    check(setup::ExtractPayload(exe, root + L"\\work", top, version, err) && version == L"v9.9.9", L"extract payload");
    if (!err.empty()) Out(L"  " + err);
    upd::RemoveTree(root);
    out.Say(L'I', failed ? L"self-test: " + std::to_wstring(failed) + L" failed" : L"self-test: ok");
    return failed ? kExitFail : kExitOk;
}

// ---------------------------------------------------------------------------------------------
// 窗口：安装向导、设置、卸载

enum Page { kWelcome, kOptions, kWork, kDone, kConfig, kConfirm, kPageCount };
enum class Mode { Install, Configure, Uninstall };
enum class Action { None, Install, Uninstall, Config };
enum : UINT { kRecMsg = WM_APP + 1, kRunDone };
enum : int { kIdBrowse = 300, kIdBack, kIdRegister, kIdUnlock, kIdUnregister, kIdUninstall, kIdChecks = 400, kIdRadio = 500 };

struct Item {
    enum Kind { Head, Text, Check, Desc, DirRow, GroupBegin, Radio, GroupEnd, Bar, Log } kind;
    HWND h = nullptr;
    bool show = true;
};

struct Ui {
    HWND wnd = nullptr;
    HFONT font = nullptr, bold = nullptr;
    HICON bigIcon = nullptr, smallIcon = nullptr;
    UINT dpi = 96;
    bool placed = false;
    int clientH = 0;
    Mode mode = Mode::Install;
    Page page = kWelcome;
    std::vector<Item> items[kPageCount];
    std::vector<Item> buttons[kPageCount];
    std::vector<HWND> all;
    // 状况
    setup::Vmware vm;
    int unlock = -1, parking = -1;
    setup::Installed inst;
    setup::PayloadInfo payload;
    std::wstring pkg;  // 设置：本包；卸载：要卸的目录；安装：装到的目录
    bool fromTemp = false;
    bool launchUninstall = false;
    bool hasNewVm = false, hasWatcher = false;
    // 控件
    HWND welcomeHead{}, welcomeText{}, welcomeInfo{}, welcomeLicense{};
    HWND optHead{}, dirLabel{}, dirEdit{}, dirBrowse{}, dirNote{};
    HWND chkUnlock{}, descUnlock{}, chkUnpark{}, descUnpark{}, chkShortcuts{}, descShortcuts{}, chkWatcher{}, descWatcher{};
    HWND policyBox{}, radios[3]{};
    HWND workHead{}, status{}, bar{}, log{};
    HWND doneHead{}, doneText{}, chkNewVm{};
    HWND cfgHead{}, cfgInfo{}, cfgStatus{};
    HWND confHead{}, confText{}, confWarn{}, chkRestoreParking{}, chkRemoveSettings{}, chkRelock{}, descRelock{};
    HWND sep{};
    HWND btnBack{}, btnNext{}, btnCancel{}, btnWorkBack{}, btnWorkClose{}, btnFinish{};
    HWND btnRegister{}, btnUnlock{}, btnUnregister{}, btnUninstall{}, btnCfgClose{}, btnConfirm{}, btnConfirmCancel{};
    // 工作
    std::mutex m;
    std::deque<Rec> queue;
    bool busy = false;
    Action action = Action::None;
    std::vector<std::wstring> warns, errors;
    bool barKnown = false;
};
Ui g;

int Px(int v) { return MulDiv(v, static_cast<int>(g.dpi), 96); }

std::wstring WindowText(HWND h) {
    const int n = GetWindowTextLengthW(h);
    std::wstring s(static_cast<size_t>(n), L'\0');
    if (n) GetWindowTextW(h, s.data(), n + 1);
    return s;
}

bool Checked(HWND h) { return SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED; }
void SetChecked(HWND h, bool on) { SendMessageW(h, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0); }

int TextHeight(HDC dc, const std::wstring& s, int width) {
    if (s.empty()) return 0;
    RECT r{0, 0, width, 0};
    DrawTextW(dc, s.c_str(), static_cast<int>(s.size()), &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL);
    return r.bottom - r.top;
}

int ButtonWidth(HDC dc, HWND b) {
    const std::wstring t = WindowText(b);
    SIZE sz{};
    GetTextExtentPoint32W(dc, t.c_str(), static_cast<int>(t.size()), &sz);
    return std::max(Px(92), static_cast<int>(sz.cx) + Px(28));
}

std::vector<Page> PagesOf(Mode m) {
    switch (m) {
        case Mode::Install: return {kWelcome, kOptions, kWork, kDone};
        case Mode::Configure: return {kConfig};
        default: return {kConfirm, kWork, kDone};
    }
}

// 排一页：apply 为 false 时只量高度。返回整个客户区要的高度。
int LayoutPage(Page p, bool apply) {
    const int W = Px(600), m = Px(18), inner = W - 2 * m;
    const HDC dc = GetDC(g.wnd);
    const HGDIOBJ old = SelectObject(dc, g.font);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    const int line = tm.tmHeight;
    const int check = GetSystemMetricsForDpi(SM_CXMENUCHECK, g.dpi) + Px(6);
    const auto place = [&](HWND h, int x, int y, int w, int hh) {
        if (apply) SetWindowPos(h, nullptr, x, y, w, hh, SWP_NOZORDER | SWP_NOACTIVATE);
    };
    int x = m, w = inner, y = m, groupTop = 0;
    for (const Item& it : g.items[p]) {
        if (!it.show) continue;
        switch (it.kind) {
            case Item::Head: {
                SelectObject(dc, g.bold);
                const int h = TextHeight(dc, WindowText(it.h), w);
                SelectObject(dc, g.font);
                place(it.h, x, y, w, h);
                y += h + Px(12);
                break;
            }
            case Item::Text: {
                const int h = TextHeight(dc, WindowText(it.h), w);
                place(it.h, x, y, w, h);
                if (h) y += h + Px(10);
                break;
            }
            case Item::Check: {
                const int h = std::max(line, TextHeight(dc, WindowText(it.h), w - check)) + Px(4);
                place(it.h, x, y, w, h);
                y += h + Px(2);
                break;
            }
            case Item::Desc: {
                const int h = TextHeight(dc, WindowText(it.h), w - check);
                place(it.h, x + check, y, w - check, h);
                y += h + Px(10);
                break;
            }
            case Item::DirRow: {
                const int bw = ButtonWidth(dc, g.dirBrowse), eh = line + Px(10);
                place(it.h, x, y, w - bw - Px(8), eh);
                place(g.dirBrowse, x + w - bw, y - Px(1), bw, eh + Px(2));
                y += eh + Px(8);
                break;
            }
            case Item::GroupBegin:
                groupTop = y;
                y += line + Px(6);
                x += Px(12);
                w -= Px(24);
                break;
            case Item::Radio: {
                const int h = std::max(line, TextHeight(dc, WindowText(it.h), w - check)) + Px(6);
                place(it.h, x, y, w, h);
                y += h;
                break;
            }
            case Item::GroupEnd:
                x -= Px(12);
                w += Px(24);
                y += Px(8);
                place(it.h, x, groupTop, w, y - groupTop);
                y += Px(10);
                break;
            case Item::Bar:
                place(it.h, x, y, w, Px(16));
                y += Px(26);
                break;
            case Item::Log:
                place(it.h, x, y, w, Px(230));
                y += Px(240);
                break;
        }
    }
    const int bh = Px(28);
    const int need = y + Px(14) + bh + m;
    if (apply) {
        const int bottom = std::max(need, g.clientH) - m - bh;
        place(g.sep, 0, bottom - Px(14), W, Px(2));
        int bx = W - m;
        for (auto it = g.buttons[p].rbegin(); it != g.buttons[p].rend(); ++it) {
            if (!it->show) continue;
            const int bw = ButtonWidth(dc, it->h);
            bx -= bw;
            place(it->h, bx, bottom, bw, bh);
            bx -= Px(8);
        }
    }
    SelectObject(dc, old);
    ReleaseDC(g.wnd, dc);
    return need;
}

void Relayout() {
    int need = 0;
    for (Page p : PagesOf(g.mode)) need = std::max(need, LayoutPage(p, false));
    g.clientH = std::max(g.clientH, need);
    // 只显示这一页的控件
    std::vector<HWND> shown;
    for (const Item& it : g.items[g.page]) {
        if (!it.show) continue;
        shown.push_back(it.h);
        if (it.kind == Item::DirRow) shown.push_back(g.dirBrowse);
    }
    for (const Item& it : g.buttons[g.page]) {
        if (it.show) shown.push_back(it.h);
    }
    shown.push_back(g.sep);
    for (HWND h : g.all) ShowWindow(h, std::find(shown.begin(), shown.end(), h) != shown.end() ? SW_SHOWNA : SW_HIDE);
    LayoutPage(g.page, true);

    RECT rc{0, 0, Px(600), g.clientH};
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

void SetShow(Page p, HWND h, bool show) {
    for (Item& it : g.items[p]) {
        if (it.h == h) it.show = show;
    }
    for (Item& it : g.buttons[p]) {
        if (it.h == h) it.show = show;
    }
}

void Go(Page p) {
    g.page = p;
    Relayout();
    // 焦点给这一页的默认按钮
    for (const Item& b : g.buttons[p]) {
        if (b.show && (GetWindowLongPtrW(b.h, GWL_STYLE) & BS_DEFPUSHBUTTON) && IsWindowEnabled(b.h)) {
            SetFocus(b.h);
            break;
        }
    }
}

void UseFontAndIcons() {
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof ncm;
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, g.dpi);
    const HFONT font = CreateFontIndirectW(&ncm.lfMessageFont);
    LOGFONTW lf = ncm.lfMessageFont;
    lf.lfHeight = lf.lfHeight * 13 / 10;
    lf.lfWeight = FW_SEMIBOLD;
    const HFONT bold = CreateFontIndirectW(&lf);
    for (HWND h : g.all) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    for (HWND h : {g.welcomeHead, g.optHead, g.workHead, g.doneHead, g.cfgHead, g.confHead}) {
        if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(bold), TRUE);
    }
    if (g.font) DeleteObject(g.font);
    if (g.bold) DeleteObject(g.bold);
    g.font = font;
    g.bold = bold;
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

HWND Ctl(const wchar_t* cls, const std::wstring& text, DWORD style, int id = 0, DWORD ex = 0) {
    const HWND h = CreateWindowExW(ex, cls, text.c_str(), WS_CHILD | style, 0, 0, 0, 0, g.wnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    g.all.push_back(h);
    return h;
}
HWND Label(const std::wstring& t) { return Ctl(L"STATIC", t, SS_LEFT | SS_NOPREFIX); }
HWND CheckBox(const std::wstring& t, int id) { return Ctl(L"BUTTON", t, BS_AUTOCHECKBOX | BS_MULTILINE | WS_TABSTOP, id); }
HWND Button(const std::wstring& t, int id, bool def = false) {
    return Ctl(L"BUTTON", t, (def ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON) | WS_TABSTOP, id);
}

void AppendLog(const std::wstring& line) {
    const int n = GetWindowTextLengthW(g.log);
    SendMessageW(g.log, EM_SETSEL, n, n);
    const std::wstring s = (n ? L"\r\n" : L"") + line;
    SendMessageW(g.log, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(s.c_str()));
}

void SetMarquee(bool on) {
    const LONG_PTR style = GetWindowLongPtrW(g.bar, GWL_STYLE);
    if (on == ((style & PBS_MARQUEE) != 0)) return;
    SetWindowLongPtrW(g.bar, GWL_STYLE, on ? (style | PBS_MARQUEE) : (style & ~PBS_MARQUEE));
    SendMessageW(g.bar, PBM_SETMARQUEE, on ? TRUE : FALSE, 30);
}

int SelectedPolicy() {
    for (int i = 0; i < 3; ++i) {
        if (Checked(g.radios[i])) return i;
    }
    return 0;
}

// ---- 状况 ----

void Probe() {
    g.vm = setup::FindVmware();
    std::wstring err;
    g.unlock = setup::UnlockState(g.vm, err);
    g.parking = setup::ParkingState();
    g.inst = setup::FindInstalled();
}

std::wstring ConfigInfo() {
    const bool zh = setup::Chinese();
    std::vector<std::wstring> lines;
    const bool installed = IsInstalledCopy(g.pkg);
    lines.push_back(Fill(T->cfgVersion, {VersionOr(g.pkg, T->cfgDev), g.pkg}) +
                    (installed ? T->cfgInstalled : (upd::IsReleasePackage(g.pkg) ? T->cfgPortable : L"")));
    std::vector<std::wstring> diffs;
    const std::wstring launcher = setup::RegisteredLauncher();
    if (setup::RegistrationCurrent(g.pkg, diffs)) {
        lines.push_back(T->regOk);
    } else if (launcher.empty()) {
        lines.push_back(T->regNone);
    } else if (!setup::SamePath(upd::Parent(launcher), g.pkg)) {
        lines.push_back(Fill(T->regOther, {launcher}));
    } else {
        lines.push_back(Fill(T->regStale, {Join(diffs, zh ? L"；" : L"; ")}));
    }
    lines.push_back(!g.vm.found ? std::wstring(T->cfgNoVmware) : Fill(g.unlock == 1 ? T->vmwareUnlocked : T->vmwareLocked, {g.vm.version}));
    return Join(lines, L"\n");
}

void RefreshConfig() {
    Probe();
    SetWindowTextW(g.cfgInfo, ConfigInfo().c_str());
    const bool installed = IsInstalledCopy(g.pkg);
    const std::wstring launcher = setup::RegisteredLauncher();
    SetShow(kConfig, g.btnUnlock, g.vm.found && g.unlock == 0);
    SetShow(kConfig, g.btnUninstall, installed);
    SetShow(kConfig, g.btnUnregister, !installed && !launcher.empty() && setup::SamePath(upd::Parent(launcher), g.pkg));
    // 核心停放：勾着 = 插电时不停放。不是本程序改的不让取消（还原只还原本程序记下的值）。
    const bool saved = setup::ParkingSaved();
    SetChecked(g.chkUnpark, g.parking == 1);
    EnableWindow(g.chkUnpark, g.parking != 1 || saved);
    SetWindowTextW(g.chkUnpark, g.parking == 1 && !saved ? T->parkedByOther : T->optUnpark);
    Relayout();
}

// ---- 工作 ----

void Enqueue(const Rec& r) {
    {
        std::lock_guard<std::mutex> l(g.m);
        g.queue.push_back(r);
    }
    PostMessageW(g.wnd, kRecMsg, 0, 0);
}

void EnableButtons(bool on) {
    for (HWND b : {g.btnRegister, g.btnUnlock, g.btnUnregister, g.btnUninstall, g.btnCfgClose, g.btnWorkClose, g.btnWorkBack}) {
        if (b) EnableWindow(b, on);
    }
}

void Run(Action action, const std::wstring& args) {
    g.busy = true;
    g.action = action;
    g.warns.clear();
    g.errors.clear();
    if (action != Action::Config) SetWindowTextW(g.log, L"");
    SetWindowTextW(g.status, L"");
    SetMarquee(true);
    EnableButtons(false);
    SetShow(kWork, g.btnWorkBack, false);
    Relayout();
    const HWND owner = g.wnd;
    const std::wstring exe = setup::SelfPath();
    std::thread([exe, args, owner] {
        const int code = Relay(exe, args, owner, [](const Rec& r) { Enqueue(r); });
        PostMessageW(owner, kRunDone, static_cast<WPARAM>(code), 0);
    }).detach();
}

void OnRecords() {
    std::deque<Rec> batch;
    {
        std::lock_guard<std::mutex> l(g.m);
        batch.swap(g.queue);
    }
    const HWND status = g.mode == Mode::Configure ? g.cfgStatus : g.status;
    for (const Rec& r : batch) {
        switch (r.kind) {
            case L'P':
                if (r.total) {
                    SetMarquee(false);
                    SendMessageW(g.bar, PBM_SETPOS, static_cast<WPARAM>(r.done * 1000 / r.total), 0);
                    SetWindowTextW(status, (StageText(r.text) + L" " + std::to_wstring(r.done) + L" / " + std::to_wstring(r.total)).c_str());
                }
                break;
            case L'S':
                SetMarquee(true);
                SetWindowTextW(status, r.text.c_str());
                AppendLog(r.text);
                break;
            case L'W':
                g.warns.push_back(r.text);
                AppendLog(T->warnPrefix + r.text);
                break;
            case L'E':
                g.errors.push_back(r.text);
                AppendLog(T->errorPrefix + r.text);
                break;
            default:
                AppendLog(r.text);
        }
    }
}

std::wstring FailureText(int code) {
    if (code == kExitCancelled) return T->cancelledUac;
    return Fill(T->failed, {g.errors.empty() ? Fill(T->exitCode, {std::to_wstring(code)}) : g.errors.back()});
}

void StartWatcher(const std::wstring& dir) {
    const std::wstring exe = upd::Join(dir, L"new-macos-vm.exe");
    if (!upd::Exists(exe)) return;
    ShellExecuteW(nullptr, L"open", exe.c_str(), L"--watch", dir.c_str(), SW_HIDE);
}

void OnRunDone(int code) {
    OnRecords();
    g.busy = false;
    SetMarquee(false);
    EnableButtons(true);
    const bool ok = code == kExitOk;
    if (ok) SendMessageW(g.bar, PBM_SETPOS, 1000, 0);
    std::wstring notes;
    if (!g.warns.empty()) notes = L"\n\n" + std::wstring(T->doneWarnings) + L"\n• " + Join(g.warns, L"\n• ");
    switch (g.action) {
        case Action::Install:
            if (ok) {
                SetWindowTextW(g.doneText, (Fill(T->doneBody, {upd::InstalledVersion(g.pkg), g.pkg}) + notes).c_str());
                g.hasNewVm = upd::Exists(upd::Join(g.pkg, L"new-macos-vm.exe"));
                SetShow(kDone, g.chkNewVm, g.hasNewVm);
                SetChecked(g.chkNewVm, g.hasNewVm);
                if (g.hasWatcher && Checked(g.chkWatcher)) StartWatcher(g.pkg);
                Go(kDone);
            } else {
                SetWindowTextW(g.status, FailureText(code).c_str());
                SetShow(kWork, g.btnWorkBack, true);
                Relayout();
            }
            break;
        case Action::Uninstall:
            if (ok) {
                SetWindowTextW(g.doneHead, T->uninstDoneHead);
                SetWindowTextW(g.doneText, (std::wstring(T->uninstDone) + notes).c_str());
                SetShow(kDone, g.chkNewVm, false);
                Go(kDone);
            } else {
                SetWindowTextW(g.status, FailureText(code).c_str());
                Relayout();
            }
            break;
        case Action::Config:
            RefreshConfig();
            SetWindowTextW(g.cfgStatus, (ok ? std::wstring(T->actionDone) : FailureText(code)).c_str());
            Relayout();
            break;
        default:
            break;
    }
}

// 解锁、还原解锁前 VMware 要关着；返回 false = 用户不等了。
bool WaitVmwareClosed() {
    while (true) {
        const std::wstring busy = setup::VmwareBusy();
        if (busy.empty()) return true;
        if (MessageBoxW(g.wnd, Fill(T->closeVmware, {busy}).c_str(), WindowText(g.wnd).c_str(), MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY) {
            return false;
        }
    }
}

void StartInstall() {
    std::wstring dir = upd::Trimmed(WindowText(g.dirEdit));
    const bool full = (dir.size() >= 3 && dir[1] == L':' && (dir[2] == L'\\' || dir[2] == L'/')) || dir.rfind(L"\\\\", 0) == 0;
    if (!full) {
        MessageBoxW(g.wnd, T->badDir, WindowText(g.wnd).c_str(), MB_OK | MB_ICONWARNING);
        SetFocus(g.dirEdit);
        return;
    }
    const bool unlock = IsWindowEnabled(g.chkUnlock) && Checked(g.chkUnlock);
    if (unlock && !WaitVmwareClosed()) return;
    upd::SavePolicy(static_cast<upd::Policy>(SelectedPolicy()));
    g.pkg = setup::FullPath(dir);
    const bool unpark = IsWindowEnabled(g.chkUnpark) && Checked(g.chkUnpark);
    std::wstring args = L"--install --dir " + setup::Quote(g.pkg);
    if (!unlock) args += L" --no-unlock";
    if (!unpark) args += L" --no-unpark";
    args += Checked(g.chkShortcuts) ? L" --shortcuts" : L" --no-shortcuts";
    args += g.hasWatcher && Checked(g.chkWatcher) ? L" --watcher" : L" --no-watcher";
    SetWindowTextW(g.workHead, T->installingHead);
    Go(kWork);
    Run(Action::Install, args);
}

void StartUninstall() {
    const bool relock = Checked(g.chkRelock);
    if (relock && !WaitVmwareClosed()) return;
    std::wstring args = L"--uninstall --quiet --dir " + setup::Quote(g.pkg);
    if (relock) args += L" --relock";
    if (Checked(g.chkRemoveSettings)) args += L" --remove-settings";
    if (!Checked(g.chkRestoreParking)) args += L" --keep-parking";
    SetWindowTextW(g.workHead, T->uninstallingHead);
    Go(kWork);
    Run(Action::Uninstall, args);
}

void StartConfig(const std::wstring& args) {
    SetShow(kConfig, g.log, true);
    Relayout();
    Run(Action::Config, args);
}

void Browse() {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    if (SUCCEEDED(dlg->Show(g.wnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            wchar_t* path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                std::wstring dir = path;
                // 选的是放程序的上级目录（如 D:\Tools）时，装进它下面的 VMware-vGPU。
                const size_t slash = dir.find_last_of(L'\\');
                const std::wstring leaf = slash == std::wstring::npos ? dir : dir.substr(slash + 1);
                if (_wcsicmp(leaf.c_str(), setup::kProduct) != 0) dir = upd::Join(dir, setup::kProduct);
                SetWindowTextW(g.dirEdit, dir.c_str());
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dlg->Release();
}

void Finish() {
    if (g.mode == Mode::Install && g.hasNewVm && Checked(g.chkNewVm)) {
        const std::wstring exe = upd::Join(g.pkg, L"new-macos-vm.exe");
        ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, g.pkg.c_str(), SW_SHOWNORMAL);
    }
    DestroyWindow(g.wnd);
}

// ---- 建各页 ----

void AddItem(Page p, Item::Kind k, HWND h, bool show = true) { g.items[p].push_back(Item{k, h, show}); }
void AddButton(Page p, HWND h, bool show = true) { g.buttons[p].push_back(Item{Item::Text, h, show}); }

void BuildShared() {
    g.sep = Ctl(L"STATIC", L"", SS_ETCHEDHORZ);
    // 选项（安装的第二页与设置页共用）
    g.chkUnlock = CheckBox(T->optUnlock, kIdChecks);
    g.descUnlock = Label(T->optUnlockDesc);
    g.chkUnpark = CheckBox(T->optUnpark, kIdChecks + 1);
    g.descUnpark = Label(T->optUnparkDesc);
    g.chkShortcuts = CheckBox(T->optShortcuts, kIdChecks + 2);
    g.descShortcuts = Label(g.hasNewVm ? T->optShortcutsDescNew : T->optShortcutsDesc);
    g.chkWatcher = CheckBox(T->optWatcher, kIdChecks + 3);
    g.descWatcher = Label(T->optWatcherDesc);
    g.policyBox = Ctl(L"BUTTON", T->policyBox, BS_GROUPBOX);
    const int policy = static_cast<int>(upd::ReadPolicy());
    for (int i = 0; i < 3; ++i) {
        g.radios[i] = Ctl(L"BUTTON", T->policies[i], BS_AUTORADIOBUTTON | BS_MULTILINE | WS_TABSTOP | (i == 0 ? WS_GROUP : 0), kIdRadio + i);
        SetChecked(g.radios[i], i == policy);
    }
    const setup::Options o = setup::ReadOptions();
    SetChecked(g.chkShortcuts, o.shortcuts);
    SetChecked(g.chkWatcher, o.watcher);
    // 进度（安装、卸载共用）
    g.workHead = Label(T->installingHead);
    g.status = Label(L"");
    g.bar = Ctl(PROGRESS_CLASSW, L"", 0);
    SendMessageW(g.bar, PBM_SETRANGE32, 0, 1000);
    g.log = Ctl(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP, 0, WS_EX_CLIENTEDGE);
    g.doneHead = Label(T->doneHead);
    g.doneText = Label(L"");
    g.chkNewVm = CheckBox(T->launchNewVm, kIdChecks + 4);
}

void BuildInstall() {
    const bool zh = setup::Chinese();
    // 欢迎
    g.welcomeHead = Label(Fill(T->welcomeHead, {g.payload.version}));
    g.welcomeText = Label(T->welcomeIntro);
    std::vector<std::wstring> info;
    info.push_back(g.vm.found ? Fill(T->vmwareFound, {g.vm.version, g.vm.dir}) : std::wstring(T->vmwareMissing));
    if (g.inst.found) {
        const int c = upd::Compare(upd::ParseVersion(g.inst.version), upd::ParseVersion(g.payload.version));
        info.push_back(c < 0 ? Fill(T->upgrade, {g.inst.version, g.inst.dir, g.payload.version})
                             : c == 0 ? Fill(T->reinstall, {g.inst.version, g.inst.dir})
                                      : Fill(T->downgrade, {g.inst.version, g.inst.dir, g.payload.version}));
    }
    const std::wstring launcher = setup::RegisteredLauncher();
    if (!launcher.empty() && !(g.inst.found && setup::SamePath(upd::Parent(launcher), g.inst.dir))) {
        info.push_back(Fill(T->otherLauncher, {launcher}));
    }
    if (!upd::IsElevated()) info.push_back(T->needAdmin);
    g.welcomeInfo = Label(L"• " + Join(info, L"\n• "));
    g.welcomeLicense = Label(T->license);
    AddItem(kWelcome, Item::Head, g.welcomeHead);
    AddItem(kWelcome, Item::Text, g.welcomeText);
    AddItem(kWelcome, Item::Text, g.welcomeInfo);
    AddItem(kWelcome, Item::Text, g.welcomeLicense);
    g.btnNext = Button(T->next, IDOK, true);
    g.btnCancel = Button(T->cancel, IDCANCEL);
    AddButton(kWelcome, g.btnNext);
    AddButton(kWelcome, g.btnCancel);

    // 选项
    g.optHead = Label(T->optionsHead);
    g.dirLabel = Label(T->location);
    g.dirEdit = Ctl(L"EDIT", g.inst.found ? g.inst.dir : setup::DefaultInstallDir(), ES_AUTOHSCROLL | WS_TABSTOP | WS_GROUP, 0, WS_EX_CLIENTEDGE);
    g.dirBrowse = Button(T->browse, kIdBrowse);
    g.dirNote = Label(T->locationFixed);
    if (g.inst.found) {
        SendMessageW(g.dirEdit, EM_SETREADONLY, TRUE, 0);
        EnableWindow(g.dirBrowse, FALSE);
    }
    // 解锁
    if (g.unlock == 1) {
        SetWindowTextW(g.chkUnlock, T->optUnlocked);
        EnableWindow(g.chkUnlock, FALSE);
        SetChecked(g.chkUnlock, true);
    } else if (!g.vm.found) {
        SetWindowTextW(g.descUnlock, T->optNoVmware);
        EnableWindow(g.chkUnlock, FALSE);
    } else {
        SetChecked(g.chkUnlock, true);
    }
    if (g.parking == 1) {
        SetWindowTextW(g.chkUnpark, T->optUnparked);
        EnableWindow(g.chkUnpark, FALSE);
        SetChecked(g.chkUnpark, true);
    } else {
        SetChecked(g.chkUnpark, g.parking == 0);
        EnableWindow(g.chkUnpark, g.parking == 0);
    }
    AddItem(kOptions, Item::Head, g.optHead);
    AddItem(kOptions, Item::Text, g.dirLabel);
    AddItem(kOptions, Item::DirRow, g.dirEdit);
    AddItem(kOptions, Item::Text, g.dirNote, g.inst.found);
    AddItem(kOptions, Item::Check, g.chkUnlock);
    AddItem(kOptions, Item::Desc, g.descUnlock, g.unlock != 1);
    AddItem(kOptions, Item::Check, g.chkUnpark);
    AddItem(kOptions, Item::Desc, g.descUnpark, g.parking != 1);
    AddItem(kOptions, Item::Check, g.chkShortcuts);
    AddItem(kOptions, Item::Desc, g.descShortcuts);
    AddItem(kOptions, Item::Check, g.chkWatcher, g.hasWatcher);
    AddItem(kOptions, Item::Desc, g.descWatcher, g.hasWatcher);
    AddItem(kOptions, Item::GroupBegin, nullptr);
    for (HWND r : g.radios) AddItem(kOptions, Item::Radio, r);
    AddItem(kOptions, Item::GroupEnd, g.policyBox);
    g.btnBack = Button(T->back, kIdBack);
    const HWND installBtn = Button(T->install, IDOK, true);
    const HWND cancel2 = Button(T->cancel, IDCANCEL);
    AddButton(kOptions, g.btnBack);
    AddButton(kOptions, installBtn);
    AddButton(kOptions, cancel2);
    (void)zh;
}

void BuildWorkAndDone() {
    AddItem(kWork, Item::Head, g.workHead);
    AddItem(kWork, Item::Text, g.status);
    AddItem(kWork, Item::Bar, g.bar);
    AddItem(kWork, Item::Log, g.log);
    g.btnWorkBack = Button(T->back, kIdBack);
    g.btnWorkClose = Button(T->close, IDCANCEL);
    AddButton(kWork, g.btnWorkBack, false);
    AddButton(kWork, g.btnWorkClose);
    AddItem(kDone, Item::Head, g.doneHead);
    AddItem(kDone, Item::Text, g.doneText);
    AddItem(kDone, Item::Check, g.chkNewVm, false);
    g.btnFinish = Button(T->finish, IDOK, true);
    AddButton(kDone, g.btnFinish);
}

void BuildConfig() {
    g.cfgHead = Label(T->configHead);
    g.cfgInfo = Label(L"");
    g.cfgStatus = Label(L"");
    AddItem(kConfig, Item::Head, g.cfgHead);
    AddItem(kConfig, Item::Text, g.cfgInfo);
    AddItem(kConfig, Item::Check, g.chkUnpark);
    AddItem(kConfig, Item::Desc, g.descUnpark);
    AddItem(kConfig, Item::Check, g.chkShortcuts);
    AddItem(kConfig, Item::Desc, g.descShortcuts);
    AddItem(kConfig, Item::Check, g.chkWatcher, g.hasWatcher);
    AddItem(kConfig, Item::Desc, g.descWatcher, g.hasWatcher);
    AddItem(kConfig, Item::GroupBegin, nullptr);
    for (HWND r : g.radios) AddItem(kConfig, Item::Radio, r);
    AddItem(kConfig, Item::GroupEnd, g.policyBox);
    AddItem(kConfig, Item::Text, g.cfgStatus);
    AddItem(kConfig, Item::Log, g.log, false);
    g.btnUninstall = Button(T->btnUninstall, kIdUninstall);
    g.btnUnregister = Button(T->btnUnregister, kIdUnregister);
    g.btnUnlock = Button(T->btnUnlock, kIdUnlock);
    g.btnRegister = Button(T->btnRegister, kIdRegister, true);
    g.btnCfgClose = Button(T->close, IDCANCEL);
    AddButton(kConfig, g.btnUninstall, false);
    AddButton(kConfig, g.btnUnregister, false);
    AddButton(kConfig, g.btnUnlock, false);
    AddButton(kConfig, g.btnRegister);
    AddButton(kConfig, g.btnCfgClose);
}

void BuildConfirm() {
    g.confHead = Label(Fill(T->uninstHead, {VersionOr(g.pkg, L"")}));
    g.confText = Label(Fill(T->uninstBody, {g.pkg}));
    g.confWarn = Label(T->vmsRunning);
    g.chkRestoreParking = CheckBox(T->optRestoreParking, kIdChecks + 5);
    g.chkRemoveSettings = CheckBox(T->optRemoveSettings, kIdChecks + 6);
    g.chkRelock = CheckBox(T->optRelock, kIdChecks + 7);
    g.descRelock = Label(T->optRelockDesc);
    const bool saved = setup::ParkingSaved();
    SetChecked(g.chkRestoreParking, saved);
    const bool vmRunning = setup::VmRunning();
    AddItem(kConfirm, Item::Head, g.confHead);
    AddItem(kConfirm, Item::Text, g.confText);
    AddItem(kConfirm, Item::Text, g.confWarn, vmRunning);
    AddItem(kConfirm, Item::Check, g.chkRestoreParking, saved);
    AddItem(kConfirm, Item::Check, g.chkRemoveSettings);
    AddItem(kConfirm, Item::Check, g.chkRelock, g.unlock == 1);
    AddItem(kConfirm, Item::Desc, g.descRelock, g.unlock == 1);
    g.btnConfirm = Button(T->uninstall, IDOK, true);
    g.btnConfirmCancel = Button(T->cancel, IDCANCEL);
    AddButton(kConfirm, g.btnConfirm);
    AddButton(kConfirm, g.btnConfirmCancel);
}

void OnCommand(int id, int code) {
    if (id == IDCANCEL) {
        if (g.busy) return;
        if (g.page == kDone) Finish();
        else DestroyWindow(g.wnd);
        return;
    }
    if (g.busy) return;
    switch (id) {
        case IDOK:
            if (g.page == kWelcome) Go(kOptions);
            else if (g.page == kOptions) StartInstall();
            else if (g.page == kDone) Finish();
            else if (g.page == kConfirm) StartUninstall();
            else if (g.page == kConfig) StartConfig(L"--register");  // 回车 = 登记
            break;
        case kIdBack:
            if (g.page == kOptions) Go(kWelcome);
            else if (g.page == kWork && g.mode == Mode::Install) Go(kOptions);
            break;
        case kIdBrowse: Browse(); break;
        case kIdRegister: {
            std::wstring args = L"--register";
            args += Checked(g.chkShortcuts) ? L" --shortcuts" : L" --no-shortcuts";
            if (g.hasWatcher) args += Checked(g.chkWatcher) ? L" --watcher" : L" --no-watcher";
            if (IsWindowEnabled(g.chkUnpark)) {
                if (Checked(g.chkUnpark) && g.parking != 1) args += L" --unpark";
                if (!Checked(g.chkUnpark) && g.parking == 1 && setup::ParkingSaved()) args += L" --restore-parking";
            }
            StartConfig(args);
            break;
        }
        case kIdUnlock:
            if (WaitVmwareClosed()) StartConfig(L"--unlock");
            break;
        case kIdUnregister: StartConfig(L"--unregister"); break;
        case kIdUninstall:
            // 窗口关了、单实例的互斥量放了之后再起卸载（见 Gui 的结尾）。
            g.launchUninstall = true;
            DestroyWindow(g.wnd);
            break;
        default:
            if (id >= kIdRadio && id < kIdRadio + 3 && code == BN_CLICKED && g.mode == Mode::Configure) {
                const auto p = static_cast<upd::Policy>(id - kIdRadio);
                if (p != upd::ReadPolicy() && upd::SavePolicy(p)) {
                    SetWindowTextW(g.cfgStatus, Fill(T->saved, {T->policies[id - kIdRadio]}).c_str());
                    Relayout();
                }
            }
    }
}

LRESULT CALLBACK WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND: OnCommand(LOWORD(wp), HIWORD(wp)); return 0;
        case kRecMsg: OnRecords(); return 0;
        case kRunDone: OnRunDone(static_cast<int>(wp)); return 0;
        case WM_DPICHANGED: {
            g.dpi = HIWORD(wp);
            UseFontAndIcons();
            const RECT* s = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(wnd, nullptr, s->left, s->top, s->right - s->left, s->bottom - s->top, SWP_NOZORDER | SWP_NOACTIVATE);
            g.clientH = 0;
            Relayout();
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            // 只读的日志框用白底
            if (reinterpret_cast<HWND>(lp) == g.log) {
                SetBkColor(reinterpret_cast<HDC>(wp), GetSysColor(COLOR_WINDOW));
                return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
            }
            break;
        }
        case WM_CLOSE:
            if (!g.busy) DestroyWindow(wnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

int Gui(Mode mode, HINSTANCE instance, int show) {
    const HANDLE one = CreateMutexW(nullptr, FALSE, L"Local\\VMware-vGPU-setup-ui");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (const HWND other = FindWindowW(kClass, nullptr)) {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);
    g.mode = mode;
    Probe();
    if (mode == Mode::Install) {
        g.payload = setup::ReadPayload(setup::SelfPath());
        g.hasNewVm = g.payload.Has(L"new-macos-vm.exe");
        g.hasWatcher = g.hasNewVm;
    } else {
        g.hasNewVm = upd::Exists(upd::Join(g.pkg, L"new-macos-vm.exe"));
        g.hasWatcher = g.hasNewVm;
    }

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
    const wchar_t* title = mode == Mode::Install ? T->setupTitle : mode == Mode::Configure ? T->configTitle : T->uninstallTitle;
    g.wnd = CreateWindowExW(0, kClass, title, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, mi.rcWork.left + 64,
                            mi.rcWork.top + 64, 320, 240, nullptr, nullptr, instance, nullptr);
    if (!g.wnd) return kExitFail;
    g.dpi = GetDpiForWindow(g.wnd);
    BuildShared();
    switch (mode) {
        case Mode::Install:
            BuildInstall();
            BuildWorkAndDone();
            g.page = kWelcome;
            break;
        case Mode::Configure:
            BuildConfig();
            g.page = kConfig;
            break;
        case Mode::Uninstall:
            BuildConfirm();
            BuildWorkAndDone();
            g.page = kConfirm;
            break;
    }
    UseFontAndIcons();
    if (mode == Mode::Configure) RefreshConfig();
    Go(g.page);
    ShowWindow(g.wnd, show);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(g.wnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (one) CloseHandle(one);
    if (g.launchUninstall) ShellExecuteW(nullptr, L"open", setup::SelfPath().c_str(), L"--uninstall", nullptr, SW_SHOWNORMAL);
    // 从临时目录起的卸载窗口：退出后删掉那份临时的拷贝。
    if (g.fromTemp) {
        const std::wstring dir = upd::SelfDir();
        wchar_t sys[MAX_PATH];
        GetSystemDirectoryW(sys, MAX_PATH);
        std::wstring cmd = L"\"" + upd::Join(sys, L"cmd.exe") + L"\" /c ping -n 3 127.0.0.1 >nul & rmdir /s /q \"" + dir + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, sys, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    return static_cast<int>(msg.wParam);
}

// 卸载窗口：本程序在要卸的目录里时，先拷到临时目录再从那里起（不然自己删不掉自己）。
int UninstallGui(const Args& a, HINSTANCE instance, int show) {
    std::wstring dir = a.Value(L"--dir");
    if (dir.empty()) {
        const setup::Installed inst = setup::FindInstalled();
        dir = inst.found ? inst.dir : upd::SelfDir();
    }
    dir = setup::FullPath(dir);
    if (!a.Has(L"--from-temp") && setup::SamePath(upd::SelfDir(), dir)) {
        const std::wstring tmp = setup::TempWork(L"uninstall");
        upd::RemoveTree(tmp);
        upd::MakeDirs(tmp);
        const std::wstring copy = upd::Join(tmp, L"vgpu-setup.exe");
        if (CopyFileW(setup::SelfPath().c_str(), copy.c_str(), FALSE)) {
            const std::wstring args = L"--uninstall --dir " + setup::Quote(dir) + L" --from-temp";
            if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", copy.c_str(), args.c_str(), tmp.c_str(), SW_SHOWNORMAL)) > 32) {
                return kExitOk;
            }
        }
        // 拷不了就在原地卸：自己这个文件重启后删。
    }
    g.fromTemp = a.Has(L"--from-temp");
    g.pkg = dir;
    return Gui(Mode::Uninstall, instance, show);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    T = setup::Chinese() ? &kChinese : &kEnglish;
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    Args a;
    for (int i = 1; argv && i < argc; ++i) a.v.push_back(argv[i]);
    if (argv) LocalFree(argv);
    if (a.v.empty()) {
        if (setup::HasPayload()) return Gui(Mode::Install, instance, show);
        g.pkg = upd::SelfDir();
        return Gui(Mode::Configure, instance, show);
    }
    if (a.Has(L"--uninstall") && !a.Has(L"--quiet")) return UninstallGui(a, instance, show);
    Sink out;
    if (const std::wstring log = a.Value(L"--log"); !log.empty()) {
        out.log = CreateFileW(log.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, 0,
                              nullptr);
    }
    const int code = Cli(a, out);
    if (out.log != INVALID_HANDLE_VALUE) CloseHandle(out.log);
    return code;
}
