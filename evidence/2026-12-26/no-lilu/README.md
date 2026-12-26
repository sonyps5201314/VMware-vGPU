# 去掉 VirtualSMC、RestrictEvents、Lilu（OpenCore 计划第 2、3 步，12-26）

第 1 步的引导盘仍加载三个第三方 kext：Lilu（DrDonk 1.7.3）、VirtualSMC 1.3.7、RestrictEvents（DrDonk 1.1.7，
`revpatch=sbvmm,asset,novmm`、`revblock=pci`）。现在一个都不要了。

## 第 2 步：VMware 自己的 SMC

虚拟机 `smc.present = "TRUE"`：VMware 模拟 SMC，unlocker 补过的 vmware-vmx 回答 OSK；引导盘不再带 VirtualSMC。

主测试机实测：AppleSMC 接在 VMware 的 SMC（ACPI `APP0001`）上，系统信息里 SMC 版本 2.8f0；开机、重启正常，
`log show` 里没有 SMC 的报错。

## 第 3 步：kern.hv_vmm_present 由 nub 经 Graft 回答

RestrictEvents 的 novmm 让 `kern.hv_vmm_present` 对一般进程答 0（Apple ID 的 akd 读到 1 就登录不了，
evidence/2026-12-23/apple-id），对系统更新答 1（苹果服务器给虚拟机型号所有更新、给带 T2 的 iMac20,1 一个
都不给）。上游 reims-util 改的是名字（`hv_vmm_present` 与 `hibernatecount` 对调），在我们的客体上开机到
`mount -P 2` 就失败（同一份证据）。

现在由 nub 做（guest/vmware-pci/ReimsVmPresent.cpp）：

- 该 sysctl 的处理函数在内核符号表里没有名字（xnu-12377，26.7.5），Graft 只能按名字改道。它的代码是
  `call _cpuid_features; shr rax, 63`，即 CPUID.1:ECX 的 hypervisor 位。于是改道有名字的 `_cpuid_features`：
  返回地址正好是处理函数里那次调用的下一条指令时，按进程名决定是否清掉第 63 位；内核里其余调用照旧。
- 处理函数的地址取自 `_sysctl__kern_children` 链表里的那个 oid（oid 本身在只读的 `__DATA_CONST`，改不了它的
  处理函数指针）；调用的返回地址在启动时扫一次处理函数的 `E8 rel32` 求出。
- 进程名用 `proc_best_name`（Graft 查符号），名单用上游 guest/rgfxgate/src/rgfx_vm_present.h 的
  （softwareupdated、com.apple.MobileSoftwareUpdate.UpdateBrainService）。
- 安装器与恢复环境里不改道（和 RestrictEvents 在恢复环境里一样，所有进程看得到虚拟机）；判断同 Lilu：
  /chosen 上有 boot-ramdmg-extents，或 boot-args 里有 rp0、rp、container-dmg、root-dmg、auth-root-dmg。
- nub 链接 Graft 的接口（Info.plist 依赖 ai.aneesiqbal.graft），引导盘里排在 Graft 之后。

RestrictEvents 的另外两项不再需要：asset 是让 hv_vmm_present 为 1 时也能开内容缓存，现在 AssetCache 读到 0
（`AssetCacheManagerUtil canActivate` → "Content caching can be activated."）；revblock pci 只关 MacPro7,1 的
扩展槽提示，iMac20,1 没有。Lilu 只剩下没有插件可服务，连同 boot-arg `-lilubetaall` 一起去掉。

## 主测试机实测（26.7.5，RTX 4060 Laptop）

- 串口日志：`graft: route: _cpuid_features installed`、
  `ReimsVmware: kern.hv_vmm_present answers 1 to macOS's updaters, 0 to the rest`；GraftClient 状态
  `routed: 1 kernel routes installed`。
- `kextstat` 里第三方的只剩 Graft、ReimsVmwarePci、ReimsGraphics、RgfxGate、VoodooHDA。
- `sysctl kern.hv_vmm_present` → 0；把 sysctl 复制成 softwareupdated、com.apple.MobileSoftwareUpdate.UpdateBrainService
  运行 → 1，复制成 akd → 0。`machdep.cpu.features` 照旧有 VMM（CPUID 本身没动）。
- `softwareupdate -l` → "No new software available."（服务器有应答）。
- Metal 3（GeForce RTX 4060 Laptop GPU），2058x1372；有声音输出设备。
- Apple ID 图形界面登录没有重测：akd 读到 0，和 novmm 时一样，那正是登录需要的。

## 完整无人值守重装（12-27，26.7.3 离线安装盘）

用这次的 make-opencore.ps1、vmware.plist、new-vm.ps1（`smc.present = "TRUE"`）和带新 nub 的客体包从零装一台：
恢复环境、安装器的几次重启、首次开机、收尾都正常，VoodooHDA 第一次就批准成、重启后加载，自动登录到桌面，
Metal 3（RTX 4060 Laptop）。恢复环境里 nub 打出 `ReimsVmware: installer or recovery: every process sees the VM`、
不改道；boot-args 没有 `-lilubetaall`。装好的系统里第三方 kext 只有 Graft、ReimsVmwarePci、RgfxGate、
ReimsGraphics、VoodooHDA，`kern.hv_vmm_present` 对 sysctl 0、对 softwareupdated 1、对 akd 0，AppleSMC 接在
`APP0001` 上。
