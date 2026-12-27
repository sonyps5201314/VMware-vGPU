// update_core.h：更新的核心，与界面无关（vgpu_update.cpp 的界面、后台与命令行都用它）。
//
// 发布包里有 VERSION（标签，如 v0.3.0）、SHA256SUMS（宿主文件，scripts\build.ps1 -Dist 生成）与
// guest\SHA256SUMS（客体 kext，CI 的 macOS 作业生成，路径带 "./"、相对 guest\）。有 VERSION 且是 vX.Y.Z 的才算
// 发布包；构建树（target\vmx-launcher）没有 VERSION，不更新。
//
// 一次更新：
//   1. 问 GitHub 最新的正式版（releases/latest：不含草稿与预发布），比本包新才往下走；
//   2. 下 VMware-vGPU-<标签>-windows-x64.zip 与 SHA256SUMS 到 %LOCALAPPDATA%\VMware-vGPU\updates\<标签>\，
//      按 SHA256SUMS 核对 zip，用 System32 的 tar.exe 解开，再按包里两份清单逐个核对；
//   3. 就地替换本包目录里的文件：哈希没变的不动；变了的先写成 <名>.vgpu-new，全部写好后逐个把旧文件改名为
//      <名>.vgpu-old-<时间>（虚拟机开着时 vmx 映射着的 dll、在跑的 exe 不能覆盖也不能删，但能改名）、新文件
//      改回原名，VERSION 最后换；中途失败按记录倒回。新版不再有的文件同样改名挪开。挪开的旧文件之后每次运行
//      顺手删（没人占用了才删得掉）。日志等清单外的文件不碰。
// 目录名里的旧版本号不改（映像劫持指向这个目录）。
#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace upd {

constexpr wchar_t kRepo[] = L"sonyps5201314/VMware-vGPU";
constexpr wchar_t kDefaultFeed[] = L"https://api.github.com/repos/sonyps5201314/VMware-vGPU/releases/latest";
constexpr wchar_t kKey[] = L"Software\\VMware-vGPU";

// ---- 版本 -----------------------------------------------------------------------------------
struct Version {
    bool ok = false;
    int major = 0, minor = 0, patch = 0;
    std::wstring pre;  // -rc.1 之类；有它的比同号正式版旧
};
Version ParseVersion(const std::wstring& tag);  // "v1.2.3"、"1.2.3"、"v1.2.3-rc.1"
int Compare(const Version& a, const Version& b);  // <0、0、>0

// ---- 策略与记录（HKCU\Software\VMware-vGPU） --------------------------------------------------
enum class Policy { Prompt, Auto, Off };
Policy ReadPolicy();                 // UpdatePolicy：prompt（缺省）、auto、off
bool SavePolicy(Policy p);
const wchar_t* PolicyName(Policy p);
bool ParsePolicy(const std::wstring& s, Policy& p);
std::wstring ReadString(const wchar_t* name);
void WriteString(const wchar_t* name, const std::wstring& value);
std::wstring Feed();                 // UpdateFeed（测试用）或 GitHub 的 releases/latest

// ---- 本包 -----------------------------------------------------------------------------------
std::wstring SelfDir();                         // 本程序所在目录
std::wstring InstalledVersion(const std::wstring& dir);  // VERSION 的内容（去空白），没有为空
bool IsReleasePackage(const std::wstring& dir);  // VERSION 是 vX.Y.Z 且有 SHA256SUMS
bool CanWrite(const std::wstring& dir);          // 能在目录里建、删文件（否则要管理员）

// ---- 网络 -----------------------------------------------------------------------------------
struct Progress {
    std::function<void(const wchar_t* stage, uint64_t done, uint64_t total)> report;  // total 0 = 不知道
    std::function<bool()> cancelled;
};

struct Release {
    std::wstring tag;        // v0.3.0
    std::wstring page;       // 发布页
    std::wstring published;  // 2026-12-27T22:32:46Z
    std::wstring zipName, zipUrl, sumsUrl;
    uint64_t zipSize = 0;
};
bool FetchLatest(const std::wstring& feed, Release& out, std::wstring& err);
bool ParseRelease(const std::string& body, Release& out, std::wstring& err);  // releases/latest 的 JSON
// API 不成时的退路：GitHub 的 REST API 对未登录的请求按出口 IP 每小时限 60 次，同一个出口 IP 后面的人（公司、学校、
// 运营商的 NAT）共用，用完了回 403；发布页 github.com/<仓库>/releases/latest 不算在内，它 302 到最新发布的标签页。
std::wstring WebLatestUrl(const std::wstring& feed);  // api.github.com/repos/<仓库>/releases/latest → 发布页的；别的为空
bool ReleaseFromTagUrl(const std::wstring& location, Release& out, std::wstring& err);  // .../releases/tag/<标签> → 发布信息
// location 不为空时不跟跳转：要 3xx，把 Location 放进 *location。
bool HttpGet(const std::wstring& url, std::string* body, const std::wstring* file, const Progress* p, std::wstring& err,
             std::wstring* location = nullptr);

// ---- 清单与哈希 ------------------------------------------------------------------------------
std::string Sha256File(const std::wstring& path);  // 小写十六进制；读不了为空
struct Entry {
    std::wstring rel;  // 相对包目录，反斜杠
    std::string sha;   // 小写十六进制
};
// SHA256SUMS 的文本加进 out（键是小写的相对路径，前面加 prefix）；一行也没认出返回 false。
bool ParseSums(const std::string& text, const std::wstring& prefix, std::map<std::wstring, Entry>& out);
// 两份清单合起来，键是小写的相对路径。读不到顶层的 SHA256SUMS 返回 false。
bool ReadManifest(const std::wstring& dir, std::map<std::wstring, Entry>& out, std::wstring& err);

// ---- 下载、解开、替换 --------------------------------------------------------------------------
std::wstring WorkDir(const std::wstring& tag);  // %LOCALAPPDATA%\VMware-vGPU\updates\<标签>
// 用 System32 的 tar.exe 把 zip 解到 into（先清空），返回包的顶层目录（解开后只有一个目录时取它）。
bool Extract(const std::wstring& zip, const std::wstring& into, std::wstring& top, std::wstring& err);
// 下载并核对，解开到 WorkDir\x\，返回包的顶层目录。
bool Stage(const Release& r, std::wstring& staged, const Progress* p, std::wstring& err);
// 核对一个已解开的包（两份清单里的每个文件）。
bool VerifyTree(const std::wstring& dir, std::wstring& err);

struct ApplyResult {
    int replaced = 0, added = 0, removed = 0, unchanged = 0;
    bool guestChanged = false;  // 客体 kext 或 OpenCore 配置变了：虚拟机的引导盘要重做
};
bool Apply(const std::wstring& staged, const std::wstring& dir, ApplyResult& res, const Progress* p, std::wstring& err);
void CleanupOld(const std::wstring& dir);  // 删 *.vgpu-old-*、残留的 *.vgpu-new
void RemoveTree(const std::wstring& dir);

// ---- 文件小工具 ---------------------------------------------------------------------------------
std::wstring Lower(std::wstring s);
std::wstring Trimmed(std::wstring s);
bool ReadFileBytes(const std::wstring& path, std::string& out);  // 至多 64 MiB
bool Exists(const std::wstring& p);
bool IsDir(const std::wstring& p);
std::wstring Parent(const std::wstring& p);
std::wstring Join(const std::wstring& a, const std::wstring& b);
bool MakeDirs(const std::wstring& dir);
std::wstring ErrorText(DWORD e);

// ---- 杂项 -----------------------------------------------------------------------------------
std::wstring Widen(const std::string& s);
std::string Narrow(const std::wstring& w);
std::wstring Now();  // 本地时间 yyyy-mm-dd hh:mm
void Log(const wchar_t* fmt, ...);
void SetLogFile(const std::wstring& path);
bool IsElevated();
// 不开窗口地运行 exe 并等它退出，返回退出码；起不来或超时（被结束）时返回值的最高位是 1。
DWORD RunHidden(const std::wstring& exe, const std::wstring& args, DWORD timeoutMs);

}  // namespace upd
