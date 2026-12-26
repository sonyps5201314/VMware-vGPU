// gpu_select.cpp：开始菜单的「VMware-vGPU 显卡切换」，选 macOS 虚拟机用哪块 GPU 加速。
//
// 选择存在 HKCU\Software\VMware-vGPU 的 Gpu 值（auto，或 vendor:device：十六进制、小写、各 4 位）。后端
// （host/reims-vmware-host/src/gpu.rs）每次客体启动建设备前读它，设好上游库挑 GPU 用的 MESA_VK_DEVICE_SELECT，
// 所以改选后重启 macOS 即换卡，不必关虚拟机电源。运行中的 macOS 当场换不了：客体的 Metal 对象都在设备上，
// 换卡等于显卡拔出再插入，WindowServer 运行中不认。
//
// 列出的 GPU 即上游库的候选（reims-vgpu-vulkan 的 device_choice.rs）：Vulkan 1.2 及以上、有同时做图形与计算的
// 队列族、带 VK_KHR_swapchain；同一 vendor:device 只列第一块（库按 ID 也只认第一块；有的驱动会重复枚举）。
// CPU 实现（llvmpipe 之类）不供选。「自动」是库的缺省：只有一块 GPU 就用它，否则先独显，再核显、虚拟 GPU、
// CPU 实现，同类按加载器的顺序。
//
// 正在运行的虚拟机：后端在 HKCU\Software\VMware-vGPU\Running（易失键）下以 .vmx 路径为值名记「pid|选择」，
// 进程还在且是 vmware-vmx 的才列；它用的卡与此刻的选择不同，就标出要重启 macOS。
//
// 命令行（脚本与测试用，UTF-8 写到标准输出，与界面语言无关）：
//   gpu-select --list         每行一项：gpu <id> <类型> <名字>、auto <id>、choice <选择>、running <pid> <选择> <.vmx>
//   gpu-select --set <选择>    auto 或 vendor:device；不合格退出码 2，写不进 1

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "comctl32.lib")

#define VKAPI __stdcall

namespace {

constexpr wchar_t kKey[] = L"Software\\VMware-vGPU";
constexpr wchar_t kValue[] = L"Gpu";
constexpr wchar_t kRunningKey[] = L"Software\\VMware-vGPU\\Running";
constexpr wchar_t kAuto[] = L"auto";
constexpr wchar_t kClass[] = L"VMwareVgpuGpuSelect";

// ---------------------------------------------------------------------------------------------
// Vulkan：只声明用到的结构与入口（不依赖 Vulkan SDK），vulkan-1.dll 运行时从 System32 加载。

namespace vk {
struct Instance_T;
struct PhysicalDevice_T;
using Instance = Instance_T*;
using PhysicalDevice = PhysicalDevice_T*;
using Result = int32_t;
constexpr Result kSuccess = 0;
constexpr Result kIncomplete = 5;
constexpr uint32_t kApi10 = 1u << 22;
constexpr uint32_t kApi12 = (1u << 22) | (2u << 12);
constexpr int32_t kOther = 0, kIntegrated = 1, kDiscrete = 2, kVirtual = 3, kCpu = 4;
constexpr uint32_t kGraphics = 1, kCompute = 2;

struct ApplicationInfo {
    int32_t sType;  // VK_STRUCTURE_TYPE_APPLICATION_INFO = 0
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};
struct InstanceCreateInfo {
    int32_t sType;  // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1
    const void* pNext;
    uint32_t flags;
    const ApplicationInfo* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};
// VkPhysicalDeviceProperties 的开头（整个结构 800 多字节：读进更大的缓冲再取这一段）。
struct PropertiesHead {
    uint32_t apiVersion, driverVersion, vendorID, deviceID;
    int32_t deviceType;
    char deviceName[256];
};
struct QueueFamilyProperties {
    uint32_t queueFlags, queueCount, timestampValidBits;
    uint32_t minImageTransferGranularity[3];
};
struct ExtensionProperties {
    char extensionName[256];
    uint32_t specVersion;
};

using VoidFunction = void(VKAPI*)();
using GetInstanceProcAddr = VoidFunction(VKAPI*)(Instance, const char*);
using CreateInstance = Result(VKAPI*)(const InstanceCreateInfo*, const void*, Instance*);
using DestroyInstance = void(VKAPI*)(Instance, const void*);
using EnumeratePhysicalDevices = Result(VKAPI*)(Instance, uint32_t*, PhysicalDevice*);
using GetPhysicalDeviceProperties = void(VKAPI*)(PhysicalDevice, void*);
using GetPhysicalDeviceQueueFamilyProperties = void(VKAPI*)(PhysicalDevice, uint32_t*, QueueFamilyProperties*);
using EnumerateDeviceExtensionProperties = Result(VKAPI*)(PhysicalDevice, const char*, uint32_t*, ExtensionProperties*);
}  // namespace vk

struct Gpu {
    std::wstring id;  // vvvv:dddd
    std::wstring name;
    int32_t type;
    bool selectable;  // 不是 CPU 实现，且两个 ID 都在 16 位内（后端只认这种写法）
};

struct Probe {
    bool vulkan = false;          // 有 vulkan-1.dll 且建得了实例
    std::vector<Gpu> candidates;  // 库的候选，加载器的顺序，同 ID 只留第一块
};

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

std::wstring Id(uint32_t vendor, uint32_t device) {
    wchar_t b[32];
    swprintf_s(b, L"%04x:%04x", vendor, device);
    return b;
}

Probe ProbeGpus() {
    Probe p;
    // 不卸载 vulkan-1.dll：有的驱动在进程里留着线程。
    const HMODULE lib = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib) return p;
    const auto gipa = reinterpret_cast<vk::GetInstanceProcAddr>(GetProcAddress(lib, "vkGetInstanceProcAddr"));
    if (!gipa) return p;
    const auto create = reinterpret_cast<vk::CreateInstance>(gipa(nullptr, "vkCreateInstance"));
    const vk::ApplicationInfo app{0, nullptr, "VMware-vGPU gpu-select", 1, nullptr, 0, vk::kApi10};
    const vk::InstanceCreateInfo info{1, nullptr, 0, &app, 0, nullptr, 0, nullptr};
    vk::Instance inst = nullptr;
    if (!create || create(&info, nullptr, &inst) != vk::kSuccess) return p;
    const auto proc = [&](const char* name) { return gipa(inst, name); };
    const auto destroy = reinterpret_cast<vk::DestroyInstance>(proc("vkDestroyInstance"));
    const auto enumerate = reinterpret_cast<vk::EnumeratePhysicalDevices>(proc("vkEnumeratePhysicalDevices"));
    const auto properties = reinterpret_cast<vk::GetPhysicalDeviceProperties>(proc("vkGetPhysicalDeviceProperties"));
    const auto queues =
        reinterpret_cast<vk::GetPhysicalDeviceQueueFamilyProperties>(proc("vkGetPhysicalDeviceQueueFamilyProperties"));
    const auto extensions =
        reinterpret_cast<vk::EnumerateDeviceExtensionProperties>(proc("vkEnumerateDeviceExtensionProperties"));
    if (!destroy || !enumerate || !properties || !queues || !extensions) return p;
    p.vulkan = true;

    std::vector<vk::PhysicalDevice> devices;
    uint32_t n = 0;
    if (enumerate(inst, &n, nullptr) == vk::kSuccess && n) {
        devices.resize(n);
        const vk::Result r = enumerate(inst, &n, devices.data());
        devices.resize(r == vk::kSuccess || r == vk::kIncomplete ? n : 0);
    }
    for (const vk::PhysicalDevice d : devices) {
        alignas(16) static unsigned char raw[4096];
        memset(raw, 0, sizeof raw);
        properties(d, raw);
        vk::PropertiesHead h;
        memcpy(&h, raw, sizeof h);
        h.deviceName[sizeof h.deviceName - 1] = 0;
        if (h.apiVersion < vk::kApi12) continue;

        uint32_t qn = 0;
        queues(d, &qn, nullptr);
        std::vector<vk::QueueFamilyProperties> q(qn);
        if (qn) queues(d, &qn, q.data());
        const bool works = std::any_of(q.begin(), q.begin() + qn, [](const auto& f) {
            return (f.queueFlags & (vk::kGraphics | vk::kCompute)) == (vk::kGraphics | vk::kCompute);
        });
        if (!works) continue;

        uint32_t en = 0;
        std::vector<vk::ExtensionProperties> e;
        if (extensions(d, nullptr, &en, nullptr) == vk::kSuccess && en) {
            e.resize(en);
            if (extensions(d, nullptr, &en, e.data()) < 0) en = 0;
            e.resize(en);
        }
        const bool presents = std::any_of(e.begin(), e.end(), [](auto& x) {
            x.extensionName[sizeof x.extensionName - 1] = 0;
            return strcmp(x.extensionName, "VK_KHR_swapchain") == 0;
        });
        if (!presents) continue;

        Gpu g{Id(h.vendorID, h.deviceID), Widen(h.deviceName), h.deviceType,
              h.deviceType != vk::kCpu && h.vendorID <= 0xffff && h.deviceID <= 0xffff};
        const bool seen = std::any_of(p.candidates.begin(), p.candidates.end(), [&](const Gpu& c) { return c.id == g.id; });
        if (!seen) p.candidates.push_back(std::move(g));
    }
    destroy(inst, nullptr);
    return p;
}

// 库的缺省（device_choice.rs 的 chosen 在没人点名时）：只有一块 GPU（CPU 实现以外）就用它，否则按类型
// （独显、核显、虚拟、CPU 实现、其他）取第一块，同类按加载器的顺序。
const Gpu* AutoPick(const Probe& p) {
    const Gpu* only = nullptr;
    int gpus = 0;
    for (const Gpu& g : p.candidates) {
        if (g.type != vk::kCpu) {
            ++gpus;
            only = &g;
        }
    }
    if (gpus == 1) return only;
    const auto rank = [](int32_t t) {
        switch (t) {
            case vk::kDiscrete: return 0;
            case vk::kIntegrated: return 1;
            case vk::kVirtual: return 2;
            case vk::kCpu: return 3;
            default: return 4;
        }
    };
    const Gpu* best = nullptr;
    for (const Gpu& g : p.candidates) {
        if (!best || rank(g.type) < rank(best->type)) best = &g;
    }
    return best;
}

const Gpu* Find(const Probe& p, const std::wstring& id) {
    for (const Gpu& g : p.candidates) {
        if (g.id == id) return &g;
    }
    return nullptr;
}

// 选择实际落到哪块：auto 或找不到的 ID 都按缺省（库找不到点名的 GPU 时也退回缺省）。
const Gpu* Resolve(const Probe& p, const std::wstring& choice) {
    const Gpu* g = choice == kAuto ? nullptr : Find(p, choice);
    return g ? g : AutoPick(p);
}

// ---------------------------------------------------------------------------------------------
// 选择与注册表（与 gpu.rs 的 Choice::parse 同一规则）

// 空或 auto（不分大小写）为 auto；vendor:device（各 1 到 4 位十六进制）规范成小写各 4 位；不合格返回空串。
std::wstring Normalize(std::wstring s) {
    const auto space = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; };
    while (!s.empty() && space(s.back())) s.pop_back();
    size_t start = 0;
    while (start < s.size() && space(s[start])) ++start;
    s.erase(0, start);
    if (s.empty() || _wcsicmp(s.c_str(), kAuto) == 0) return kAuto;
    const size_t colon = s.find(L':');
    if (colon == std::wstring::npos) return {};
    const auto hex = [](const std::wstring& x, uint32_t& v) {
        if (x.empty() || x.size() > 4) return false;
        v = 0;
        for (const wchar_t c : x) {
            int d = -1;
            if (c >= L'0' && c <= L'9') d = c - L'0';
            else if (c >= L'a' && c <= L'f') d = c - L'a' + 10;
            else if (c >= L'A' && c <= L'F') d = c - L'A' + 10;
            if (d < 0) return false;
            v = v * 16 + static_cast<uint32_t>(d);
        }
        return true;
    };
    uint32_t vendor = 0, device = 0;
    if (!hex(s.substr(0, colon), vendor) || !hex(s.substr(colon + 1), device)) return {};
    return Id(vendor, device);
}

// 此刻的选择：没有这个值、读不出来或不合格都按 auto（后端同样处理）。
std::wstring ReadSaved() {
    wchar_t buf[128] = {};
    DWORD bytes = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, kKey, kValue, RRF_RT_REG_SZ, nullptr, buf, &bytes) != ERROR_SUCCESS) return kAuto;
    const std::wstring n = Normalize(buf);
    return n.empty() ? kAuto : n;
}

LSTATUS Save(const std::wstring& choice) {
    return RegSetKeyValueW(HKEY_CURRENT_USER, kKey, kValue, REG_SZ, choice.c_str(),
                           static_cast<DWORD>((choice.size() + 1) * sizeof(wchar_t)));
}

struct Vm {
    std::wstring vmx;
    std::wstring title;
    std::wstring choice;
    DWORD pid;
};

// pid 还活着且是 vmware-vmx（防 pid 复用）。
bool IsVmx(DWORD pid) {
    const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD code = 0;
    wchar_t path[1024];
    DWORD len = ARRAYSIZE(path);
    const bool ok = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE && QueryFullProcessImageNameW(h, 0, path, &len);
    CloseHandle(h);
    if (!ok) return false;
    const wchar_t* base = wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    return _wcsnicmp(base, L"vmware-vmx", 10) == 0;
}

// .vmx 里的 displayName（VMware 库里显示的名字）；值里的特殊字符写成 |XX（十六进制）。读不到用文件名。
std::wstring VmTitle(const std::wstring& vmx) {
    const size_t slash = vmx.find_last_of(L"\\/");
    const std::wstring fallback = slash == std::wstring::npos ? vmx : vmx.substr(slash + 1);
    const HANDLE f = CreateFileW(vmx.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return fallback;
    std::string text(256 * 1024, '\0');
    DWORD got = 0;
    const BOOL read = ReadFile(f, text.data(), static_cast<DWORD>(text.size()), &got, nullptr);
    CloseHandle(f);
    if (!read) return fallback;
    text.resize(got);
    const auto hexdigit = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); };
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        const size_t first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        line.erase(0, first);
        if (_strnicmp(line.c_str(), "displayName", 11) != 0) continue;
        const size_t eq = line.find_first_not_of(" \t", 11);
        if (eq == std::string::npos || line[eq] != '=') continue;
        const size_t q1 = line.find('"', eq), q2 = line.rfind('"');
        if (q1 == std::string::npos || q2 <= q1) continue;
        const std::string v = line.substr(q1 + 1, q2 - q1 - 1);
        std::string out;
        for (size_t i = 0; i < v.size(); ++i) {
            if (v[i] == '|' && i + 2 < v.size() && hexdigit(v[i + 1]) && hexdigit(v[i + 2])) {
                out += static_cast<char>(std::stoi(v.substr(i + 1, 2), nullptr, 16));
                i += 2;
            } else {
                out += v[i];
            }
        }
        const std::wstring w = Widen(out);
        return w.empty() ? fallback : w;
    }
    return fallback;
}

std::vector<Vm> ReadRunning() {
    std::vector<Vm> vms;
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunningKey, 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return vms;
    std::vector<wchar_t> name(16384);
    for (DWORD i = 0;; ++i) {
        DWORD nameLen = static_cast<DWORD>(name.size()), type = 0;
        wchar_t data[128] = {};
        DWORD bytes = sizeof data - sizeof(wchar_t);
        const LSTATUS r = RegEnumValueW(k, i, name.data(), &nameLen, nullptr, &type, reinterpret_cast<BYTE*>(data), &bytes);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r != ERROR_SUCCESS || type != REG_SZ) continue;
        const std::wstring d(data);
        const size_t bar = d.find(L'|');
        if (bar == std::wstring::npos) continue;
        const DWORD pid = wcstoul(d.c_str(), nullptr, 10);
        if (!pid || !IsVmx(pid)) continue;
        std::wstring choice = Normalize(d.substr(bar + 1));
        if (choice.empty()) choice = kAuto;
        vms.push_back({std::wstring(name.data(), nameLen), {}, std::move(choice), pid});
    }
    RegCloseKey(k);
    std::sort(vms.begin(), vms.end(), [](const Vm& a, const Vm& b) { return a.vmx < b.vmx; });
    return vms;
}

// ---------------------------------------------------------------------------------------------
// 界面文字（中文界面用中文，其余英文）

struct Text {
    const wchar_t* title;
    const wchar_t* intro;
    const wchar_t* gpus;
    const wchar_t* autoNow;      // {} = 缺省此刻落到的 GPU
    const wchar_t* autoNothing;  // 没有候选时
    const wchar_t* kinds[5];     // 按 VkPhysicalDeviceType：其他、核显、独显、虚拟、CPU 实现
    const wchar_t* item;         // 名字、类型、ID
    const wchar_t* missing;      // 选过的 ID 现在不在
    const wchar_t* noVulkan;
    const wchar_t* vms;
    const wchar_t* noVms;
    const wchar_t* uses;     // 虚拟机、在用的卡
    const wchar_t* pending;  // 虚拟机、在用的卡、重启后的卡
    const wchar_t* apply;
    const wchar_t* close;
    const wchar_t* saved;         // 重启后的卡
    const wchar_t* savedRestart;  // 有在跑的虚拟机要重启 macOS
    const wchar_t* saveFailed;    // 错误码
};

const Text kChinese = {
    L"VMware-vGPU 显卡切换",
    L"选择 macOS 虚拟机用哪块显卡加速图形。改选后重启 macOS（苹果菜单 > 重新启动）即生效，不必关闭虚拟机电源；"
    L"正在运行的 macOS 不能当场换卡。",
    L"显卡",
    L"自动：先独显，再核显（现为 {}）",
    L"自动：先独显，再核显",
    {L"其他", L"集成显卡", L"独立显卡", L"虚拟 GPU", L"CPU 实现"},
    L"{}（{}，{}）",
    L"{}（现在找不到，按自动挑）",
    L"没找到 Vulkan（vulkan-1.dll）或启动不了：请先装好显卡驱动。",
    L"正在运行的 macOS 虚拟机",
    L"没有。",
    L"{}：在用 {}",
    L"{}：在用 {}，重启 macOS 后换成 {}",
    L"应用(&A)",
    L"关闭",
    L"已保存：以后启动 macOS 都用 {}。",
    L"已保存：上面标了要换卡的虚拟机，重启 macOS 后换成 {}。",
    L"保存失败（错误 {}）。",
};

const Text kEnglish = {
    L"VMware-vGPU GPU Selection",
    L"Choose the GPU that accelerates graphics in macOS virtual machines. A change takes effect when macOS restarts "
    L"(Apple menu > Restart); the virtual machine does not need to be powered off. A running macOS cannot switch GPUs "
    L"on the fly.",
    L"GPU",
    L"Automatic: discrete first, then integrated (now {})",
    L"Automatic: discrete first, then integrated",
    {L"other", L"integrated", L"discrete", L"virtual", L"CPU"},
    L"{} ({}, {})",
    L"{} (not found now: chosen automatically)",
    L"Vulkan (vulkan-1.dll) was not found or could not start: install the GPU driver first.",
    L"Running macOS virtual machines",
    L"None.",
    L"{}: using {}",
    L"{}: using {}; switches to {} when macOS restarts",
    L"&Apply",
    L"Close",
    L"Saved: macOS uses {} from its next start.",
    L"Saved: the virtual machines marked above switch to {} when macOS restarts.",
    L"Could not save (error {}).",
};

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

const wchar_t* Kind(const Text& t, int32_t type) { return t.kinds[type >= 0 && type <= 4 ? type : 0]; }

// ---------------------------------------------------------------------------------------------
// 命令行

void Out(const std::wstring& line) {
    static HANDLE h = [] {
        HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
        if ((!out || out == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS)) {
            out = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        }
        return out;
    }();
    if (!h || h == INVALID_HANDLE_VALUE) return;
    const std::wstring s = line + L"\n";
    DWORD mode = 0, n = 0;
    if (GetConsoleMode(h, &mode)) {
        WriteConsoleW(h, s.c_str(), static_cast<DWORD>(s.size()), &n, nullptr);
    } else {
        const std::string u = Narrow(s);
        WriteFile(h, u.data(), static_cast<DWORD>(u.size()), &n, nullptr);
    }
}

int Cli(int argc, wchar_t** argv) {
    const std::wstring cmd = argv[1];
    if (cmd == L"--list") {
        static const wchar_t* const kinds[] = {L"other", L"integrated", L"discrete", L"virtual", L"cpu"};
        const Probe p = ProbeGpus();
        if (!p.vulkan) Out(L"novulkan");
        for (const Gpu& g : p.candidates) Out(L"gpu " + g.id + L" " + kinds[g.type >= 0 && g.type <= 4 ? g.type : 0] + L" " + g.name);
        const Gpu* a = AutoPick(p);
        Out(L"auto " + (a ? a->id : L"-"));
        Out(L"choice " + ReadSaved());
        for (const Vm& v : ReadRunning()) Out(L"running " + std::to_wstring(v.pid) + L" " + v.choice + L" " + v.vmx);
        return 0;
    }
    if (cmd == L"--set" && argc == 3) {
        const std::wstring c = Normalize(argv[2]);
        if (c.empty()) {
            Out(L"error: not auto or vendor:device (hex): " + std::wstring(argv[2]));
            return 2;
        }
        const LSTATUS r = Save(c);
        if (r != ERROR_SUCCESS) {
            Out(L"error: could not write HKCU\\Software\\VMware-vGPU Gpu: " + std::to_wstring(r));
            return 1;
        }
        Out(L"choice " + c);
        return 0;
    }
    Out(L"usage: gpu-select [--list | --set auto|vendor:device]");
    return 2;
}

// ---------------------------------------------------------------------------------------------
// 窗口

enum : int { kIntro = 100, kGpuBox, kVmBox, kVmList, kStatus, kTimer = 1, kRadio = 200 };

struct Ui {
    const Text* t = &kEnglish;
    Probe probe;
    std::wstring saved;                 // 注册表里此刻的选择
    std::vector<std::wstring> options;  // 每个单选项对应的选择
    std::vector<std::pair<std::wstring, std::wstring>> titles;  // .vmx → 显示名（缓存）
    HWND wnd = nullptr, intro = nullptr, gpuBox = nullptr, vmBox = nullptr, vmList = nullptr, status = nullptr;
    HWND apply = nullptr, close = nullptr;
    std::vector<HWND> radios;
    HFONT font = nullptr;
    HICON bigIcon = nullptr, smallIcon = nullptr;
    UINT dpi = 96;
    bool placed = false;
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

std::wstring GpuName(const std::wstring& choice) {
    const Gpu* r = Resolve(g.probe, choice);
    return r ? r->name : (choice == kAuto ? std::wstring(g.t->autoNothing) : choice);
}

std::wstring Title(const std::wstring& vmx) {
    for (const auto& [path, title] : g.titles) {
        if (path == vmx) return title;
    }
    g.titles.emplace_back(vmx, VmTitle(vmx));
    return g.titles.back().second;
}

// 正在运行的虚拟机一栏；返回有没有要重启 macOS 才换卡的。
bool VmText(std::wstring& text) {
    const std::vector<Vm> vms = ReadRunning();
    const Gpu* next = Resolve(g.probe, g.saved);
    bool pending = false;
    text.clear();
    for (const Vm& v : vms) {
        const Gpu* now = Resolve(g.probe, v.choice);
        if (!text.empty()) text += L"\n";
        if (now != next) {
            pending = true;
            text += Fill(g.t->pending, {Title(v.vmx), GpuName(v.choice), GpuName(g.saved)});
        } else {
            text += Fill(g.t->uses, {Title(v.vmx), GpuName(v.choice)});
        }
    }
    if (text.empty()) text = g.t->noVms;
    return pending;
}

void Layout() {
    const int clientW = Px(520), m = Px(12), gap = Px(10), pad = Px(10);
    const int inner = clientW - 2 * m;
    const HDC dc = GetDC(g.wnd);
    const HGDIOBJ old = SelectObject(dc, g.font);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    const int line = tm.tmHeight;
    const auto place = [](HWND h, int x, int y, int w, int hh) {
        SetWindowPos(h, nullptr, x, y, w, hh, SWP_NOZORDER | SWP_NOACTIVATE);
    };
    int y = m;
    int h = TextHeight(dc, WindowText(g.intro), inner);
    place(g.intro, m, y, inner, h);
    y += h + gap;

    // 显卡：分组框里一列单选项（长名字自动折行）。
    const int gpuTop = y;
    y += line + Px(4);
    const int check = GetSystemMetricsForDpi(SM_CXMENUCHECK, g.dpi) + Px(6);
    const int radioW = inner - 2 * pad;
    for (const HWND r : g.radios) {
        const int rh = std::max(TextHeight(dc, WindowText(r), radioW - check), line) + Px(8);
        place(r, m + pad, y, radioW, rh);
        y += rh;
    }
    y += pad - Px(2);
    place(g.gpuBox, m, gpuTop, inner, y - gpuTop);
    y += gap;

    // 正在运行的虚拟机。
    const int vmTop = y;
    y += line + Px(6);
    h = TextHeight(dc, WindowText(g.vmList), inner - 2 * pad);
    place(g.vmList, m + pad, y, inner - 2 * pad, h);
    y += h + pad;
    place(g.vmBox, m, vmTop, inner, y - vmTop);
    y += gap;

    // 状态（至少留两行，保存后窗口不跳）与按钮。
    h = std::max(TextHeight(dc, WindowText(g.status), inner), 2 * line);
    place(g.status, m, y, inner, h);
    y += h + gap;
    const int bw = Px(88), bh = Px(26);
    place(g.apply, clientW - m - 2 * bw - Px(8), y, bw, bh);
    place(g.close, clientW - m - bw, y, bw, bh);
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
        const RECT& w = mi.rcWork;
        SetWindowPos(g.wnd, nullptr, w.left + std::max(0L, (w.right - w.left - ww) / 2),
                     w.top + std::max(0L, (w.bottom - w.top - wh) / 2), ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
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

    // 设备管理器里「显示适配器」的图标（setupapi.dll 的 1 号图标资源，开始菜单的快捷方式也用它）。
    static const HMODULE res = [] {
        wchar_t path[MAX_PATH];
        const UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (!n || n >= MAX_PATH - 16) return HMODULE{};
        wcscat_s(path, L"\\setupapi.dll");
        return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    }();
    if (!res) return;
    const int big = GetSystemMetricsForDpi(SM_CXICON, g.dpi), small = GetSystemMetricsForDpi(SM_CXSMICON, g.dpi);
    const auto bigIcon = static_cast<HICON>(LoadImageW(res, MAKEINTRESOURCEW(1), IMAGE_ICON, big, big, 0));
    const auto smallIcon = static_cast<HICON>(LoadImageW(res, MAKEINTRESOURCEW(1), IMAGE_ICON, small, small, 0));
    SendMessageW(g.wnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(bigIcon));
    SendMessageW(g.wnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
    if (g.bigIcon) DestroyIcon(g.bigIcon);
    if (g.smallIcon) DestroyIcon(g.smallIcon);
    g.bigIcon = bigIcon;
    g.smallIcon = smallIcon;
}

int Checked() {
    for (size_t i = 0; i < g.radios.size(); ++i) {
        if (SendMessageW(g.radios[i], BM_GETCHECK, 0, 0) == BST_CHECKED) return static_cast<int>(i);
    }
    return -1;
}

void UpdateApply() {
    const int i = Checked();
    EnableWindow(g.apply, i >= 0 && g.options[static_cast<size_t>(i)] != g.saved);
}

void RefreshVms() {
    std::wstring text;
    VmText(text);
    if (text != WindowText(g.vmList)) {
        SetWindowTextW(g.vmList, text.c_str());
        Layout();
    }
}

void OnApply() {
    const int i = Checked();
    if (i < 0 || !IsWindowEnabled(g.apply)) return;
    const std::wstring choice = g.options[static_cast<size_t>(i)];
    const LSTATUS r = Save(choice);
    std::wstring status;
    if (r != ERROR_SUCCESS) {
        status = Fill(g.t->saveFailed, {std::to_wstring(r)});
    } else {
        g.saved = choice;
        std::wstring text;
        const bool pending = VmText(text);
        SetWindowTextW(g.vmList, text.c_str());
        status = Fill(pending ? g.t->savedRestart : g.t->saved, {GpuName(choice)});
    }
    SetWindowTextW(g.status, status.c_str());
    UpdateApply();
    Layout();
    if (i < static_cast<int>(g.radios.size())) SetFocus(g.radios[static_cast<size_t>(i)]);
}

HWND Child(const wchar_t* cls, const std::wstring& text, DWORD style, int id) {
    return CreateWindowExW(0, cls, text.c_str(), WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g.wnd,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
}

void Build() {
    const Text& t = *g.t;
    g.intro = Child(L"STATIC", t.intro, SS_LEFT | SS_NOPREFIX, kIntro);
    g.gpuBox = Child(L"BUTTON", t.gpus, BS_GROUPBOX, kGpuBox);

    // 单选项：自动、每块可选的 GPU，以及选过但现在找不到的那块（让用户看到并能改掉）。
    std::vector<std::wstring> labels;
    const Gpu* a = AutoPick(g.probe);
    g.options.push_back(kAuto);
    labels.push_back(a ? Fill(t.autoNow, {a->name}) : std::wstring(t.autoNothing));
    for (const Gpu& gpu : g.probe.candidates) {
        if (!gpu.selectable) continue;
        g.options.push_back(gpu.id);
        labels.push_back(Fill(t.item, {gpu.name, Kind(t, gpu.type), gpu.id}));
    }
    if (std::find(g.options.begin(), g.options.end(), g.saved) == g.options.end()) {
        g.options.push_back(g.saved);
        labels.push_back(Fill(t.missing, {g.saved}));
    }
    for (size_t i = 0; i < labels.size(); ++i) {
        const DWORD style = BS_AUTORADIOBUTTON | BS_MULTILINE | WS_TABSTOP | (i == 0 ? WS_GROUP : 0);
        g.radios.push_back(Child(L"BUTTON", labels[i], style, kRadio + static_cast<int>(i)));
        if (g.options[i] == g.saved) SendMessageW(g.radios.back(), BM_SETCHECK, BST_CHECKED, 0);
    }

    g.vmBox = Child(L"BUTTON", t.vms, BS_GROUPBOX | WS_GROUP, kVmBox);
    std::wstring text;
    VmText(text);
    g.vmList = Child(L"STATIC", text, SS_LEFT | SS_NOPREFIX, kVmList);
    g.status = Child(L"STATIC", g.probe.vulkan ? L"" : t.noVulkan, SS_LEFT | SS_NOPREFIX, kStatus);
    g.apply = Child(L"BUTTON", t.apply, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_GROUP, IDOK);
    g.close = Child(L"BUTTON", t.close, BS_PUSHBUTTON | WS_TABSTOP, IDCANCEL);
    UpdateApply();
}

LRESULT CALLBACK WndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == IDOK) {
                OnApply();
            } else if (id == IDCANCEL) {
                DestroyWindow(wnd);
            } else if (id >= kRadio && id < kRadio + static_cast<int>(g.radios.size()) && HIWORD(wp) == BN_CLICKED) {
                UpdateApply();
            }
            return 0;
        }
        case WM_TIMER:
            if (wp == kTimer) RefreshVms();
            return 0;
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
            KillTimer(wnd, kTimer);
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(wnd, msg, wp, lp);
    }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 1) return Cli(argc, argv);

    // 只开一个：再点开始菜单就把已开的窗口提到前面。
    CreateMutexW(nullptr, FALSE, L"Local\\VMware-vGPU-gpu-select");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (const HWND other = FindWindowW(kClass, nullptr)) {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }

    const INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    g.t = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE ? &kChinese : &kEnglish;
    g.probe = ProbeGpus();
    g.saved = ReadSaved();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(static_cast<INT_PTR>(COLOR_BTNFACE + 1));
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);

    // 先在光标所在的显示器上建（隐藏），按它的 DPI 排好版、居中后再显示。
    POINT cursor{};
    GetCursorPos(&cursor);
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY), &mi);
    // 不带 WS_CLIPCHILDREN：组框不画自己的内部，要靠父窗口的底色。
    g.wnd = CreateWindowExW(0, kClass, g.t->title, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                            mi.rcWork.left + 64, mi.rcWork.top + 64, 320, 240, nullptr, nullptr, instance, nullptr);
    if (!g.wnd) return 1;
    g.dpi = GetDpiForWindow(g.wnd);
    Build();
    UseFontAndIcons();
    Layout();
    ShowWindow(g.wnd, show);
    if (Checked() >= 0) SetFocus(g.radios[static_cast<size_t>(Checked())]);
    SetTimer(g.wnd, kTimer, 2000, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(g.wnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return static_cast<int>(msg.wParam);
}
