# Reims vGPU → VMware 移植计划（reims-upstream-port 分支）

本分支与 Codex 时期的路线做断舍离。核心原则（用户指令）：**直接在上游 Reims 源码上动刀，只替换与虚拟化平台绑定的那一层，不再另起炉灶重写 Metal 设备/命令解析/加速器**，以降低维护成本、避免再造屎山、保持结构清晰。

本文件是 2026-12-21 基于实测的摸底与第一步方案，供审阅纠偏。只写已验证的事实。

## 1. 已拉取到最新的依赖（基于最新版开发）

| 仓库 | 跳转 | 拉取时的 HEAD | 日期 |
|---|---|---|---|
| reims-vgpu | +10034 提交 | `dac3cec19` | 12-21 |
| metal2vulkan | +838 提交 | `97e6de6` | 12-21 |
| reims-util | +7 提交 | `056f53c` | 12-18 |
| open-vm-tools | 无变化 | `ec3aeb7` | 12-01 |
| OC4VM | 无变化 | `d96aa00` | 11-30 |

拉取前确认各仓库无本地改动，均 `--ff-only` 快进。起初按"pin 到最新 nightly"锁定 `nightly-2026-12-17.85d71eb`；
12-17 之后上游再没出 nightly，12-22 改锁 reims-vgpu master `517d9e8e5`（我方改动在其上的 `vmware-port-master`
分支；nightly 上的 `vmware-port` 分支保留），metal2vulkan 取该 master 指定的 `1cffdd8`（我方改动在其上的
`vmware-port` 分支），见 `scripts/bootstrap.ps1`。master 实测可用（`evidence/2026-12-22/perf/vertex-fetch-master.txt`）。
同日上游出了 `nightly-2026-12-22.6f5b0c8`（即当时的 master，metal2vulkan 随之锁 `4e796a71`），两个分支 rebase
上去无冲突，实测与之前一致（`evidence/2026-12-22/upstream-sync/nightly-12-22.txt`）。下文与之前证据里的 fork
提交号是 rebase 前的，旧 head 留在标签 `vmware-port-master-on-517d9e8`、`vmware-port-on-1cffdd8` 上，新旧对照见该文件。
12-23 前三次改为定期把上游 master **merge** 进我方分支（用户要求跟最新 master，免得上游修过的问题我们再修一遍；
merge 不改我方提交号；第四次起改回 rebase，见本节末）：reims-vgpu 合入 master `9b8d18efd`（比 nightly-2026-12-22 多
162 个提交：快照与挂起、显示帧原地读 `rvg_graphics_device_display_frame_at`、托管纹理双副本，metal2vulkan 随之锁
`525908b6`）得 `d3b1a7bbb`；metal2vulkan 合入 `525908b6` 得 `20cdaa62b`。合并前的 head 留在标签
`vmware-port-master-before-merge-9b8d18e`、`vmware-port-before-merge-525908b`。上游最新 tag `2026-12-22.6f5b0c8`
就是之前那个 nightly。冲突、语义冲突与验证见 `evidence/2026-12-23/upstream-sync/master-9b8d18e.txt`。
同日第二次合：reims-vgpu 合入 master `2fb473fcf`（多 48 个提交：上传字节在走查前先拷到 GPU、索引绘制成批交给编码器、
宿主挑 Managed 纹理用几份副本，metal2vulkan 随之锁 `e2951d67`）得 `32cbc06bc`；metal2vulkan 合入 `e2951d67` 得
`db207e9be`。合并前的 head 留在标签 `vmware-port-master-before-merge-2fb473f`、`vmware-port-before-merge-e2951d67`，
见 `evidence/2026-12-23/upstream-sync/master-2fb473f.txt`。
同日第三次合：reims-vgpu 合入 master `01f5bebda`（多 90 个提交：MPS 拿到不带厂商词的设备名、排在欠记录的命令缓冲
后面的 ask 也立刻应答、CPU 编码/重置/复制 ICB 命令、IOFramebuffer 的显存用单独的描述符，metal2vulkan 随之锁
`89fcf9de5`）得 `39b271ab5`；metal2vulkan 合入 `89fcf9de5` 得 `e13bdfdbb`。上游以自己的写法做了我方两处改动
（reims-vgpu 63d42c57a 的 ask 应答、metal2vulkan fadcebf48 的参数缓冲采样器），合并时取上游的。合并前的 head 留在
标签 `vmware-port-master-before-merge-01f5beb`、`vmware-port-before-merge-89fcf9de`，见
`evidence/2026-12-23/upstream-sync/master-01f5beb.txt`。
同日第四次起改用 **rebase**（用户要求：fork 分支上一眼能看出我方提交了什么，也不多出合并提交；变基前用分支备份旧
head，对应之前的开发记录）：reims-vgpu 变基到 master `1b38f5461`（多 163 个提交：slab 清零期间复用等 19 项性能
改进、导入表面页前先就地问形状、设备快照的 read/write，metal2vulkan 随之锁 `5fed5b60f`）得 `0b3222e47`；metal2vulkan
变基到 `5fed5b60f` 得 `1f68aa899`。上游 39b7eaf9d 做了我方 a20365e10 那件事，变基时去掉我方的。旧 head 在备份分支
`backup/vmware-port-master-before-1b38f54`（39b271ab5）、`backup/vmware-port-before-5fed5b60`（e13bdfdbb）上，此前
证据里的提交号在这两个分支和上面的标签上仍可查，新旧对照见 `evidence/2026-12-23/upstream-sync/master-1b38f54.txt`。

## 2. 关键摸底结论（已实测）

- **宿主 Rust 端扛住了大版本跳跃。** 当时（Codex 时期的根 workspace，现已退役）`cargo check --workspace --all-targets` 在新上游下 **0 警告 0 错误**（`artifacts/upstream-bump-check.txt`）。现在的宿主程序 `host/reims-vmware-host` 只走上游库的 C API。
- **wire 协议只有上游一份。** 客体驱动与宿主库都直接用上游的（Codex 时期的客体代码也是 include 上游
  `reims_graphics_wire.h`，已随那批代码退役）。当前 `RGFX_VERSION 3`、`RGFX_MAGIC 1481000786`。
- **PCI 耦合刀口极窄且干净。** 上游 `reims-vgpu/guest/kext/src/ReimsGraphics.{cpp,hpp}`（.cpp 3952 行）里，整条驱动对 PCI 的依赖收敛在 `ReimsGraphics::start()` 约 1981–2327 行，funnel 只有几处：
  - BAR0 寄存器：全部走 `readRegister()`/`writeRegister()` 两个方法 → `rgfxRegisterRead32/Write32(registers + offset)`（.cpp:246-255）。`registers` 来自 `mapDeviceMemoryWithRegister(BaseAddress0)`。
  - BAR2 大共享区：单个 `IODeviceMemory *region` + `regionSize` + `mapRoom(offset,length)`，来自 `getDeviceMemoryWithRegister(BaseAddress2)`。
  - 门铃：一次 `writeRegister(RGFX_REG_DOORBELL, ...)`。
  - 中断：一个 `IOInterruptEventSource`/`IOFilterInterruptEventSource`（MSI-X）。
  - BAR5 scanout：`getDeviceMemoryWithRegister(BaseAddress5)`（可选 feature）。
- **RgfxGate 是走上游的根本理由。** 上游 `guest/rgfxgate`（RgfxGate.kext，约 4300 行）挂接 6 个 XNU MAC 检查点，在 SIP 开启下让 WindowServer 加载未签名的 `reims-graphics.bundle`。设计文档 `reims-vgpu/docs/graphics-kext/design.md` 第 8346–8371、8505–8540 行实测：x86-64 macOS 26.6.1 + SIP 开启，WindowServer 用其 Metal 设备合成桌面、Safari WebGL 正常。**这正是 JK 自研路线一直卡住（Library Validation 拒载 JKIOGPU.bundle）的那道墙。**

## 3. 保留 vs 动刀

**原样保留上游（不改）：**
- `guest/kext/src` 的加速器、显示管线、用户客户端、命令环（除下述刀口外）
- `guest/rgfxgate`（RgfxGate.kext）—— 签名/加载放行
- `guest/graft`（Graft.kext）—— kext 底层接入
- `guest/bundle`（reims-graphics.bundle）—— Metal 用户态驱动
- `crates/reims-vgpu-graphics`（wire/协议）、`metal2vulkan`、`reims-vgpu-vulkan`（Vulkan 后端）

**要动刀（只此一层）：** 在上游 `ReimsGraphics` 的设备访问 funnel 上做平台适配：
- `readRegister`/`writeRegister` → VMware 传输上的寄存器语义
- `region`/`mapRoom`（BAR2）→ 宿主暴露给客体的共享区
- 门铃 → 传输的 notify
- 中断源 → 传输的完成信号

**已退役（2026-12-22）：** 上游栈在 VMware 上验收通过（5c）后，JK 自研的 Metal 设备、wire、JKVgpu* kext、
旧宿主 crate 与配套脚本（约 4 万行）已从本分支删除，main 分支仍保留。客体里 `/Library/Extensions` 的 5 个 JK*.kext
移到 `~/retired-jk-kexts/`，Auxiliary KC 用 `kmutil create -n aux --allow-missing-kdk` 只装 VMware Tools 的
VMwareGfx、vmhgfs 重建（不装 KDK 时 kmutil install 拒绝重建；原 KC 备份在同一目录），重启后 JK* 不再加载，
Reims、两块显示器与 Metal compute 照常。改前拍了冷快照 `Tahoe-26.7.3-Reims-Spin-JK-Moved-Cold-20261222`。

## 4. 分支与上游跟踪策略（针对上游节奏）

上游 reims-vgpu 近 9 天 +10034 提交（~1000/日），**不能跟 master 边改边被冲**。方案：
- `reims-vgpu/` 在父仓库 `.gitignore` 中，是**独立 git 仓库**。对它的修改在它自己的仓库里、自己的分支上提交，基于一个**固定的上游提交**：定期取上游 master 合入（12-22 以前优先 nightly tag `nightly-YYYY-MM-DD.<sha>`），合入后实测可用才算数，而非随时跟着 master HEAD 走。
- 升级上游（12-27 起）：fork 分支已随项目公开，**一律 merge，不再 rebase、不再强推**（改写历史会让拉取过的人
  拉不下来）。把上游的新锁定点 merge 进我方分支，被上游取代的我方改动在合并提交里让给上游；冲突与语义检查同下，
  测完再提交、再推。12-23 第四次到 12-27 用的是 rebase（见第 1 节），12-27 变基到 reims `ce1b4486c` 是最后一次，
  之前发布版锁定的旧 head 留在 fork 的 tag `vmware-vgpu-v0.1.0`、`vmware-vgpu-v0.2.0` 上。刀口集中才能让合并可控。
  metal2vulkan 同样是独立仓库，我方改动在它的 `vmware-port` 分支上，合到 reims-vgpu master 的 Cargo.toml 锁定的提交
  （不是 metal2vulkan 自己的 master）。修 bug 前先看上游 master 修没修。
- 投入边界（12-23 定）：上游常和我们做同一件事（fadcebf48、63d42c57a、a20365e1 都被上游自己的写法取代），所以
  只做 VMware 特有的适配：信箱/PCI 层（guest/vmware-pci、kext 的 RgfxRegisterMailbox 与撤设备）、reims-vmware-host、
  SVGA 镜像显示、OpenCore/vmx 配置、库里为 VMware 加的钩子（region_memory、set_headless_mode），以及只因 VMware
  给不了 Shared pool 才碰到的问题（5c 第 6 条的 slab 地址）。与 VMware 无关的性能和 bug（本机硬件上上游自己也有的
  失败、Metal/WebGPU/GL 的功能缺口）不再在 fork 里修：记进第 6 节，每次合并后复测、等上游；只有挡住 VMware 适配
  的验证时才做最小的本地绕过，上游修好就撤。fork 里已有的通用改动（metal2vulkan 的 e3635098 一组、05ebf61b5、
  b51794b9f）留到上游取代为止，不再追加。VMware 适配没有遗留问题后转入 vmx 进程内后端（第 6 节末），设计和需求
  先与用户重新对齐。
- 合并要查“语义冲突”：两边文本改动相同或互不相交时 git 合得干净，结果却可能是错的。12-23 那次有三处：
  c_harness 的函数个数两边都从 44 改成 45（实际 46），上游给 `sampler::Source` 加的 match 没覆盖我方的
  `SlotSampler`，上游把 `Device::render_pipeline_state` 改成了自由函数而我方的 `for_formats_of` 还在调旧的。
  第三次合并有一处：上游新用例断言 Vulkan 顶点输入取不到的步长每种都做一个拉取 twin，在我方拉取全部属性的设备上
  状态自己的内容已没有顶点输入，一个 twin 也不做（用例改为按设备 profile 断言 0 或 1 个）。第四次变基时 c_harness
  的个数又踩了一次：上游自己已把 44 改成 45，拣选我方提交就丢了我方的 +1，改为 46。
- 12-27 变基之后只往上加提交：reims-vgpu `4c83bcd4c`（12-29）让宿主设的显示器模式在核显上也只取偶数宽，
  VMware 控制台不再留最多 15 列黑边（实测 VMware/Windows 的 Intel 核显上没有一个表面能就地绘制，16 像素步长换不到什么；
  `evidence/2026-12-29/igpu-width/核显黑边.txt`）。
- 父仓库 `VMware-vGPU` 只跟踪：宿主 Rust、客体胶水/脚本、evidence、文档。
- 当前（12-29，改用 merge 后的第一次同步，`evidence/2026-12-29/upstream-sync/master-b61e06a.txt`）：
  - reims-vgpu `vmware-port-master` 合并上游 master `b61e06a02`（合并提交 `428c0628f`），其上 `6020540e4` 修好核显上
    Managed 缓冲区的 gpuAddress：没有 Shared pool 的宿主（VMware）也告诉客体它就在 CPU 副本的地址上；
  - metal2vulkan `vmware-port` 合并 `8c7990d63`（`1adf1baae`），其上 `6766504b6` 只改设备测试的断言；
  - reims-util `vmware-port` 合并上游 master `09b5153`（`4ab747b`，我方 #8 到 #15 都已进上游），其上 `83918d4` 把上游去掉的
    `--connections` 加回来给向导用。
  合并前的 head 在 fork 的标签 `vmware-port-master-before-merge-b61e06a`、`vmware-port-before-merge-8c7990d`、
  `vmware-port-before-merge-09b5153` 上。
- 上一次（12-27，最后一次变基）：reims-vgpu `vmware-port-master` 为变基到上游 master `ce1b4486c` 的 `5e142b414`（我方
  12 个提交：#376、#377 已进上游，变基时去掉；#375 GPU 名去厂商词上游以 `-s ours` 合并、改动没进上游，git 按补丁 ID
  把它当作已应用跳过了，按用户的偏好在末尾补回为 `5e142b414`，“关于本机”仍不带 `AMD - `），metal2vulkan `vmware-port` 为变基到 `a5c16bbef` 的
  `da9fcafd3`（我方 4 个提交：c0d64a359 拉取全部顶点属性、666489c79 运行时测试与文档、943e362d0 API 签名表、
  da9fcafd3 runtime 守卫哈希；#146、#147 已进上游，SEMANTICS_VERSION 回到上游的值），reims-util `vmware-port` 是
  `03cc8f5` 上的 `45d49dd`（v0.3.0 发布测试时加了分段下载在块内接着下；12-28 加了换掉断流的 CDN 节点、认 Windows 系统代理，前者与多连接下载已提上游 #8、#9）；新旧提交号对照见 `evidence/2026-12-27/upstream-sync/master-ce1b448.txt`。
  同日上午那次是 reims `001c9e074` 上的 `5fb144e57`（我方 15 个提交；变基后修了区域 slab 的回归，原为 `cdaacec6a`）、
  metal2vulkan `c9470c0c7` 上的 `d099a212d`（SEMANTICS_VERSION 2621，上游 2620 + 1），见
  `evidence/2026-12-27/upstream-sync/master-001c9e0.txt`。12-25 那次是 reims `fafe4af12` 上的 `b23d85233`（14 个提交）、
  metal2vulkan `aabeb86c1` 上的 `30e7667d8`（`evidence/2026-12-25/upstream-sync/master-fafe4af.txt`）。再上一次（12-23）是 reims `1b38f5461` 上的
  `c4c755ae4`（16 个提交：变基时 13 个到 `0b3222e47`，其后 5d4b4724d（C 测试用 MSVC 工具链）、de1b6b0ea 与 c4c755ae4
  （区域 slab 用宿主地址，第 6 节）），metal2vulkan `5fed5b60f` 上的 `1f68aa899`（SEMANTICS_VERSION 2512）。
  metal2vulkan 上我方 6 个提交（以下是 12-23 的提交号，括号里是再之前变基前的，此前的证据用它们）：210f4e18a（e3635098，非统一内存设备
  拉取全部顶点属性）、369b22091（44d2a6e2，补上前者漏改的运行时测试与文档，含第三次合并对 vertex_strides 新用例的
  改法）、a390a174c（0287a4076，API 签名表补记两个公开项）、3ebb28c4a（a8114f512，validation 的 runtime 守卫哈希）、
  c3517b376（05ebf61b5，two_plane_targets 两例按纹理是否被拷贝判断能否不带 ShaderRead 读）、1f68aa899（b51794b9f，
  object/mesh 入口替所调函数读内建输入，绕开 NVIDIA 的驱动问题）；后两个修的是本机 RTX 4060 上上游自己过不了的
  设备用例，见第 6 节。上游以自己的写法取代了我方三个：fadcebf48（槽位纹理经参数缓冲区的采样器采样，5c 第 10 条）
  → 93c565056；a20365e1（关光栅化的管线在附件不同的 pass 里绘制，5c 第 7 条）→ 39b7eaf9d；reims-vgpu 的
  63d42c57a（5c 第 5 条的 ask 应答）→ cec7c13ea。
- reims-vgpu 的测试：`cargo test` 一个进程里并发，读写进程全局状态的用例会互相干扰而失败（上游用 nextest 一例
  一进程）。用 `scripts/per-process-tests.sh <测试二进制> <日志目录>` 一例一进程跑：12-23 第四次变基后 reims-vgpu（testkit）
  1756、reims-vgpu-graphics 364、reims-vgpu-c 57 全过；区域 slab 修复后 reims-vgpu 1757。wire 头文件的编译测试
  写死调 `cc`，用指向 LLVM clang 的符号链接（`artifacts/tmp/ccshim/cc.exe`）放进 PATH 再跑。客体里没有 Metal 工具链（要完整 Xcode，得登录 Apple ID），
  `make -C guest test` 里要编 .metal 的 15 项跑不了，其余全过。
  reims-vgpu-c 的集成测试里 c_harness_passes、c_harness_null_handle_aborts、the_dylib_exports_every_header_function、
  header_compiles_as_cxx_and_objc 上游按 MSYS2 CLANG64 写（链 `libreims_vgpu_c.dll.a`、调 PATH 上的 clang 和 nm，本机 PATH
  上的 clang 又是 Embarcadero 的旧版），MSVC 构建下跑不了。fork 的 5d4b4724d 给 MSVC 目标加了原生工具链：
  先用 vswhere 找到的 Visual Studio（vcvars64 的环境里的 cl、dumpbin），没有就用面向 MSVC 目标的 LLVM（clang、
  llvm-readobj），都链 DLL 的 `reims_vgpu_c.dll.lib`。两条路都实测过，c_harness 与 exports 共 8 例全过，不再手动做。
  `cargo xtask header --check` 要把 `artifacts/tools/cbindgen/bin` 放进 PATH。
- metal2vulkan 改动提交前跑运行时设备测试：`scripts/m2v-device-tests.sh <过滤串…>`（一例一进程，结果记 ok/ok-dup/
  SKIPPED/FAILED）。本机原先没有 llvm-as（`D:\Program Files\LLVM` 是官方安装版，不带 llvm-as/llvm-dis；msys2
  只装了 gdb），依赖 `.ll` 夹具的用例静默跳过还显示 ok，e3635098 就这样漏了两个被它改变行为的用例；现取固定
  nightly 的 rustup llvm-tools（C: 上 387 MB）。失败要和上游锁定点的 worktree 对照归因
  （`evidence/2026-12-22/m2v-tests/rt-device-suite.txt`：本机上游同样失败的有 12 个，mesh 1 个、核显 11 个；
  12-23 合到 e2951d67 后整套 1607 例，上游同样失败 14 个：RTX 4060 3 个、核显 11 个，见 `master-2fb473f.txt`；
  RTX 4060 的 3 个随后在 fork 里修掉，整套剩核显 11 个和 real_size_overs 的并发超时，见
  `evidence/2026-12-23/m2v-tests/device-fixes.txt`；第三次合并后整套 1643 例，剩核显 9 个（texture_contents 两例
  上游改为拒绝后不再失败）和两个单独跑就过的并发超时，见 `master-01f5beb.txt`；第四次后 1663 例，同样只剩那
  9 个核显失败，见 `master-1b38f54.txt`）。
  上游 worktree 用时再建：`git -C metal2vulkan worktree add --detach artifacts/tmp/m2v-upstream <锁定点>`，
  再 `M2V=artifacts/tmp/m2v-upstream OUT=<日志目录> scripts/m2v-device-tests.sh …`（OUT 要给绝对路径，脚本会先 cd）。
- 翻译器 lib 测试要 spirv-val：`artifacts/tools/spirv-tools/` 放着 Khronos CI 构建的 SPIRV-Tools v2026.5-33
  （只取 spirv-val/as/dis/opt 四个静态链接的 exe），用 `METAL2VULKAN_SPIRV_VAL` 等变量指过去，llvm-as/llvm-dis 取
  固定 nightly 的 llvm-tools。fadcebf48 时全量 2807 过 10 败：金表与 engine 清单待 pin 时 bless（含上游
  3369f2f19 留下的 runtime-floor 双源混合 6 格），另 4 个是全量负载下超时间预算、单跑都过。validation 的 runtime
  守卫测试在 Windows 上不编译（cfg(not(windows))），哈希用 `scripts/m2v-runtime-sources-hash.py <m2v> <rev>`
  按 Linux 的算法另算（正斜杠相对路径、LF 内容）。

## 5. 第一步落点（已完成，结果见 5b、5c）

1. 现场核对：测试机 VMware-vGPU-Tahoe26 的 SIP 状态、已装驱动、SSH/CUA/脚本可用性（会话 1 曾关过 SIP，需实测确认）。
2. 在 reims-vgpu 克隆内建 `vmware-port` 分支并 pin 到选定 nightly tag。
3. 为上游 `ReimsGraphics` 的设备访问 funnel 设计最小传输适配接口（寄存器读写 / 共享区 / 门铃 / 中断四件事），复用现有 Windows 后端与 VMnet 传输作为首个后端实现。先把上游栈在 VMware 下加载并走通离屏，再谈共享内存零拷贝与 vmx 注入优化。

## 5b. VMware 传输设计（2026-12-22，取代 5.3 的 TCP 中转首版）

已实测的前提：宿主进程可读写运行中客体的全部物理内存（vmx 的客体 RAM section，
`evidence/2026-12-22/vmem/`），新版库接受它作为 `memory_map`（`evidence/2026-12-22/guest-ram/`）。
VMware 不能加自定义 PCI 设备，所以设备的四个 BAR 都改由客体 RAM 承载：

| 上游（QEMU） | VMware 端口 |
|---|---|
| BAR2 region（1 GiB，宿主内存） | OpenCore `UEFI/ReservedMemory` 留出的客体物理窗口；宿主经 section 视图把同一块内存交给库（新增 config 字段，`Region::over`） |
| BAR0 寄存器（MMIO，读写有副作用） | 窗口首页的寄存器信箱：客机写请求、自旋等宿主应答；宿主线程轮询，转给 `rvg_graphics_device_mmio_read/write` |
| MSI-X 中断 | 宿主在信箱页置挂起位；客机 nub 的线程取走后调用已注册的中断处理函数，之后自旋宿主给定的时长（页 32 处，缺省 500 us）再回到定时轮询 |
| BAR4 门铃页 | 首版不提供（`doorbell_pages=0`，进程经 kext 的 DOORBELL 寄存器敲门） |
| BAR5 scanouts 尾部 | 首版不提供（`connected_displays=0`） |

客机侧：
- 新增一个小 kext，发布合成的 `IOPCIDevice` 子类 nub（vendor 0x1234 / device 0x5247，配置空间在内存里，
  BAR0/BAR2 的 `IODeviceMemory` 指向保留窗口，重写中断注册与电源相关虚函数），上游
  ReimsGraphics/RgfxAccelerator/RgfxDeviceControl 照原样按 PCI 匹配。Metal 设备发现依赖的
  IOPCIDevice 属性（model、class-code、VRAM）由上游 kext 自己写在 nub 上。
- 上游唯一改动：`ReimsGraphics` 与 `RgfxAccelerator` 的 `readRegister/writeRegister`
  （全部寄存器访问只经这 4 处）在 nub 声明信箱时走信箱。
- 部署照上游 reims-ctl：kext 由 OpenCore `Kernel/Add` 注入（测试机的 OpenCore 在可写 USB 盘上，
  客机内 jk 用户可直接改 `config.plist`，无需 sudo）；客机里用 CLT 的 clang + MacOSX.sdk 编译。

宿主侧：新的 VMware 宿主程序（Rust，走库的 C API，与 QEMU 同一接缝）：取客体 RAM section、
建 `memory_map`（不含保留窗口）、把窗口交给库作 region、跑信箱/中断线程、开库的显示窗口。

待实测的风险：
- NVIDIA 是否接受以 `HOST_ALLOCATION` 导入 `.vmem` 文件映射的视图：**本机 RTX 4060 实测接受**
  （VirtualAlloc、pagefile section、文件 section 三种视图均可导入，GPU 读写与 CPU 互见，对齐 4096，
  `evidence/2026-12-22/vk-import/`）；**vmx 的 section 上已直接复核**：region 就落在 section 视图里，
  客体 Metal compute 结果正确（见 5c）。
- 轮询的延迟与 CPU 占用：**已解决**，见 5c"客体收中断的延迟"（中断取走后自旋，COM2 唤醒试过无效）。
- 合成 IOPCIDevice 在 IOGraphics/IOAccelerator 族里有无依赖真实 IOPCIBridge 的路径：**有一处，已绕开**（见 5c）。

## 5c. 实测进展（2026-12-22，`evidence/2026-12-22/first-light/`）

已打通：客体 `MTLCopyAllDevices()` 与 `MTLCreateSystemDefaultDevice()` 都是 Reims 设备
（"AMD - GeForce RTX 4060 Laptop GPU"，非 headless），1M 元素的 compute 全对（GPU 5.3 ms）；
ReimsGraphics 的显示器（2560x1440）上线，WindowServer 已在用它。验收脚本：`guest/tools/metal_check.swift`。

一路踩到并已固化的结论：
- **宿主先等客体心跳再写。** 未预留窗口时那块是客体在用的 RAM（曾经一次写零直接把客体写挂）。
  nub 启动先清宿主 magic，之后每 250 ms 步进心跳；宿主只读等到心跳在客体 magic 下步进才建设备、开信箱；
  宿主见 magic 消失即视为客体重启：放掉设备、等新心跳再建。nub 另外自查 EFI 内存图（`PE_state.bootArgs`），
  窗口不全在 `EfiReservedMemoryType` 里就不启动（内核里 `sysctlbyname("machdep.memmap.*")` 返回 EPERM，不能用）。
- **AppleGPUWrangler 要求 GPU nub 上面有 IOPCIBridge。** 它从 nub 沿 provider 找第一个 IOPCIBridge，
  不判空就解引用（挂在自建 bridge 下即 panic）。nub 改为挂在真实主桥 AppleACPIPCI 下、bus 0 device 0x10，
  形同核显（主桥的 provider 转成 IOPCIDevice 为空，与核显的情形一致）。VMware bus 0 已占用 0/1/7/0xF/0x11/0x15–0x18。
- **这版内核没有 `IODeviceMemory` 元类。** `IODeviceMemory::withRange` 给的是普通 IOMemoryDescriptor，
  `OSDynamicCast(IODeviceMemory, …)` 引用的 `IODeviceMemory::metaClass` 内核并不定义，而 kmutil 依 KPI
  符号集仍判其可解析，OpenCore 链接后 GOT 是野值。`make check` 现在逐个核对未定义符号都在内核或 IOPCIFamily 里。

**宿主停/死时设备像拔出那样撤下**（`evidence/2026-12-22/hot-unplug/`）。信箱页 24 是客体设备所属纪元，
28 是宿主心跳（100 ms 一步）。宿主撤魔数、换纪元或心跳停 5 s，nub 就 `terminate()` 设备，等驱动全停后在 24
写 SPENT。宿主启动时先接手页（撤掉死去前任留下的魔数、把 BUSY 槽答全 1），见 SPENT 就提示"重启客体后才能再用"，
等客体重启（nub 把 24 清 0）后自动接上。实测：Reims 作主显示器、Chess 在画时停宿主或杀宿主，设备几秒内撤下，
WindowServer 和 Chess 都活着，Metal 立刻报无设备；撤下后再退出 Chess 也不 panic。负载重时（Safari WebGL
Aquarium 5000 条）WindowServer 活不下来：Reims 是客体里唯一的 Metal 设备，WindowServer 不论主显示器是谁都经它
合成，撤下后它第一次建 Metal 对象失败，CoreAnimation（pipeline）或 SkyLight（IOSurface 纹理）就主动 abort，
会话丢失、回到 SVGA 上的登录窗口，和真机拔掉唯一的 GPU 一样。内核和第三方 Metal 程序不受影响：程序拿到
command buffer 错误后正常退出（`hot-unplug/scenarios.txt` F–H）。要不丢会话只能别在客体运行时停宿主。
- **WindowServer 运行中来了 GPU 会断言退出**（`evidence/2026-12-22/hot-add/`）。先登录客体再启动宿主，设备一发布
  WindowServer 就 abort（`gPendingUpdatePresents->display_number == 0`，`WSDisplayPresentUpdateBegin`），会话丢失；
  停在登录窗口时同样。删显示排列、改报非内建、晚 4 分钟、不自旋、粗计时器、恢复 JK kext 都一样崩，QEMU 上设备
  从开机就在，上游从没遇到。nub 现在只在 WindowServer 起来（某个 IOFramebuffer 下有了 IOFramebufferUserClient）
  之前见到宿主才发布设备，否则在信箱页 24 写 LATE（fork 的 `RGFX_MAILBOX_SERVED_LATE`），宿主提示重启客体并等着，
  重启时就接上。
- **撤下时进程的映射交给进程自己。** IOKit 终止用户客户端后会立刻 free 它，进程却还在读写窗口里的
  surface 头、纹理的 shadow；原来 stop/free 时放掉窗口，WindowServer 就在 reims-graphics 里段错误。fork 现在在
  设备撤下的 stop 里用 `exportObjectToClient` 把窗口、池块、门铃页的映射变成任务自己的 send right，进程退出才拆
  （fork 42d380f8c）；设备一次启动只用一次，这些内存不会给别的进程。
- **一次启动只发布一台设备。** 上游客体驱动按"每台客体一台设备、状态活到内核结束"设计：contexts 状态、
  release worker 等 thread call、IOSurface device cache 的控制函数都拿着加速器裸指针，bundle 的注册状态也是
  全局的（第二个加速器永远停在 `!registered`）。同一次启动换第二台设备得把这些都改成按设备管理，
  其中 device cache 会比加速器活得久，代价和风险都大，所以没做。
- **上游的终止路径从未跑过**（QEMU 不会拔设备），fork 里修了四处：IOFramebuffer::stop 在 quiesce 之后
  注销中断仍会 kick 工作循环（空指针 panic）；用户客户端的 completion 等待到 stop 才放，而 IOKit 要等在途调用
  返回才 stop（死锁）；framebuffer 到 stop 前一直 ready，每个 context 关闭都白等 10 s；加速器在驱动停下后
  可能被释放，而上述裸指针还会用到它（现在建 contexts 状态时 retain 自己）。
- **AGPM 拿着 GPU nub 的裸指针不放。** AGPMController 给每个 IOFramebuffer 的 IOPCIDevice 祖先建一个 AGPM，
  存在只增不减的数组里，`AGPM+0xB0` 存 GPU 指针但不 retain；之后每有 AppleGraphicsDeviceControl 发布，
  `DevHandlerAGDC` 就对每个条目调 `getName`。nub 被释放后再发布 AGDC 就会 panic（`hot-unplug/panic-agpm-republish.txt`，
  CR2 0x388、RAX 0：vtable 已被清零）。撤下后的 nub 由 bridge 一直持有。

**客体计时器原本只有 15.6 ms 精度**（`evidence/2026-12-22/perf/`）。客体 `usleep(1000)` 实际睡 15 ms，
Metal 往返 p90 13 ms，WebGL Aquarium 500 条鱼只有 28 fps，两边 CPU 都很闲。原因在 vmware-vmx：它没有窗口，
Windows 11 的电源节流忽略它替客体要的计时器分辨率（VMware 自己只关了执行速度节流，ProcessPowerThrottling
control 0x1）；宿主进程自己 `timeBeginPeriod` 无济于事。reims-vmware-host 启动时把 vmx 的 control 设成
EXECUTION_SPEED | IGNORE_TIMER_RESOLUTION、state 0（两类都不节流），每 5 s 复查（`throttle.rs`），之后
`usleep(1000)` 1.6 ms，Metal 空命令往返 p50 0.49 ms / p99 1 ms，Aquarium 500 条 60 fps、5000 条 57 fps。

**客体收中断的延迟**（`evidence/2026-12-22/wake/`）。往返 0.49 ms 里宿主一侧（客体 commit 到 take、到 rt、GPU 结束到
举中断）合计约 50 us，其余约 0.4 ms 都在 nub 收中断：它的 50 us 定时等待要等客体计时器一跳（约 0.45 ms），客体内线程
互相唤醒只要 10–20 us。试过让宿主经 vmx 的 serial1（命名管道）给客体 COM2 打中断叫醒 nub，vmx 的串口这一路本身也按
约 0.5 ms 节拍投递，没有改善，已撤。现在 nub 每次取走中断后，在宿主写在信箱页 32 处的时长内自旋看待处理字
（fork e6280f095；`reims-vmware-host --spin-us`，缺省 500，运行中可改）：空命令往返 p50 0.49 ms → 51–57 us，blit 4 KiB p50 0.50 ms →
0.14 ms（p99 1.5 → 0.27 ms）；代价在 60 fps 的 Aquarium 5000 条时约 0.2 个客体 CPU（1000 us 约 0.38 个），空闲时为 0。Aquarium 20000 条
14 → 19 fps。另：曾见 Reims 作主显示器时 blit 往返恒为约 17 ms，是登录时自动恢复的 Safari Aquarium 每帧占 GPU 约
13.7 ms、rt 只有一条 VkQueue 所致，不是传输问题。

下一步：
1. ~~主显示器关联~~：`guest/tools/main_display.swift` 把 Reims 显示器放到原点即成主显示器，宿主
   "Reims vGPU" 窗口里是 WindowServer 经 Reims GPU 合成的整个桌面（菜单栏、玻璃效果，
   `first-light/host-window-reims-main.png`）。不带 `--session` 时排列永久保存，宿主先于客体启动时，重启后
   不跑工具 Reims 仍是主显示器（`hot-add/notes.txt`）；宿主不在时客体只有 SVGA，桌面在 SVGA 上。
   是否撤掉 SVGA 显示器待定（它是设备撤下后的退路）。`main_display --show` 只看不改。
   `--mirror` 让 SVGA 镜像 Reims，所有窗口都落到 Reims 上（Reims 随之用 SVGA 的分辨率）。
2. ~~第三方 Metal 应用与 WindowServer 合成的实机验收~~：Chess（SceneKit 3D，
   `first-light/host-window-chess-scenekit.png`）、Safari WebGL Aquarium（`perf/`）都在 Reims 主显示器上正确渲染。
3. ~~宿主重启/客体重启的恢复~~：见上文"宿主停/死时设备像拔出那样撤下"；同一次启动里重新发布设备暂不支持。
4. 性能：Aquarium 5000 条起宿主 GPU 就 100%（显存控制器 1–2%），20000 条 14 fps，约 3.5 us GPU 时间一条鱼。
   `guest/tools/metal_draws.swift` 量过：每次绘制固定开销 0.28 us，managed 纹理与 private 一样快，Metal 往返
   0.49 ms 都不是瓶颈（`perf/bottleneck.txt`）。`REIMS_VGPU_TRACE` 时间线显示多鱼时每帧一个 ~50 ms 的
   command buffer，barrier/pass/over-copy 每帧不变，画布缩到 256² 也不变；`guest/tools/metal_fishes.swift`
   找到原因：**经顶点描述符（Vulkan fixed-function 顶点输入）从导入的客体 RAM 抓顶点，RTX 4060 上每次绘制
   多 3 us**，同一块内存由着色器自己读或放显存只要 0.54 us（`perf/vertex-fetch.txt`）。与 VMware 传输无关，
   属上游 metal2vulkan/Reims，最新 master 一样（`perf/vertex-fetch-master.txt`）。**属性一半已修**（metal2vulkan
   `vmware-port` 分支 310dbb3e）：非统一内存设备（按 Vulkan 设备类型，与 hasUnifiedMemory 同一查询）上所有
   顶点属性都由着色器经地址读取，设备描述/profile 带上这一事实、指纹随之变，旧磁盘记录自然不命中（之前强制
   拉取实验里 WindowServer 管线被拒就是旧记录所致）；每次绘制 2.26 → 0.53 us，Aquarium 20000 条 14 → 40 fps
   （`guest/tools/aquarium_fps.sh` 经 WebDriver 读页面 fps），宿主 GPU 100% → ~60%。**剩下索引**：固定功能从
   宿主内存读索引每次绘制 0.5 us（索引在显存或不带索引 0.03 us），约占 Aquarium 每帧 10 ms GPU；实验（运行时
   首用时把索引拷进显存）显示 GPU 降到 ~20% 而帧率不变，所以先不做。
   客体收中断已改为取走后自旋（见上文"客体收中断的延迟"），Metal 往返 p50 约 0.05 ms。
5. **40 fps 的第二个原因已修**（`perf/scheduled-ask-through.txt`）：WebKit 每帧提交画鱼的 CB（A）后再提交一个空 CB（B）
   并 `waitUntilScheduled` 它；宿主取走 B 时 A 还欠着 CB_SCHEDULED，上游只回答“前面都不欠”的 ask，于是客体要等宿主
   走完 A 的 2 万次绘制（9.4 ms）才能编码下一帧。reims-vgpu fork（27107adb9）改为：排在一串都可回答的 CB 之后的 CB 也可回答，
   它的 ask 按队列顺序先回答前面的（Metal 本就按序、提交后零点几毫秒内置 Scheduled）。Aquarium 20000 条 40 →
   47–51 fps。之后的瓶颈在客体 CPU：WebContent 主线程约 80%（JS 约 10.5 ms/帧，同步等 GPU 进程的 prepareForDisplay
   约 5 ms/帧），GPU 进程的 ANGLE 约 70%；每帧关键路径上还有约 1.3 ms 是信箱轮询延迟（门铃、SurfacePages、中断）。
   让客体一直自旋（20000 us）帧率不升（49.75/50.1 → 48.9 fps，`perf/mailbox-spin-e1.txt`），信箱延迟不再压。
   上游 master 的 cec7c13ea（"Answer an ask behind buffers that owe their record"）做了同一件事，第三次合并取上游的
   （`upstream-sync/master-01f5beb.txt`）。
6. **Shared 缓冲的 gpuAddress 已修**（`gpu-address/notes.txt`）：没有 Shared pool 时，客体把 Shared 缓冲放在自己页面
   上的 slab 堆里，堆地址由客体挑，metal2vulkan-runtime 不在已知 block 里就不保留，堆落在别处；应用经 gpuAddress
   （Metal 3）或 MTLArgumentEncoder 在 GPU 上读它就缺页，整台 rt 设备永久丢失（上游在任何无 pool 的宿主上一样）。
   reims-vgpu fork 37c8b66b5（宿主：地址为 0 的 HEAP_OVER_PAGES 落在 block 视图的地址上，PAGES_BUFFER_ADDRESS
   可问堆）、9e4b98120（客体：slab 堆以 0 建，缓冲第一次读 gpuAddress 时问宿主、按 slab 缓存）。Shared、带偏移、
   3 MiB 独立缓冲、参数编码器四种读法都对，rt-gpu-address-unpinned-pages 19 → 0，Aquarium 20000 条 48–54 fps。
   pages 源拿不到内存时退回的区域 slab 同样问题，12-23 照此修了（de1b6b0ea、c4c755ae4，见第 6 节）。
7. **Safari 的 WebGPU 基本可用**（`webgpu/notes.txt`，`guest/tools/webgpu_check.sh` 经 safaridriver 跑）：自检的
   compute（1M 元素）与渲染回读全对；webgpu-samples 28 个里 25 个正常（MSAA、立方体贴图、阴影、延迟渲染、粒子、
   骨骼动画、3D 纹理、occlusion query 等）。renderBundles、textRenderingMsdf 失败：WebKit 用 ICB 实现 render bundle，
   命令自带管线（inheritPipelineState=NO）、由 CPU 编码、执行前还要在 GPU 上改写，rt 不做这类 ICB
   （IndirectCommandsKind::CommandPipelines，上游写明原因：Vulkan 要靠 indirect execution set，AMD 卡不提供图形管线集合），
   rt 平台也没做 CPU 编码命令。timestampQuery 失败：上游客体 bundle 没做计数器采样。三者都是上游缺口，不在移植层。
   第三次合并（metal2vulkan 89fcf9de5）带来 CPU 编码、命令自带管线、继承缓冲的 ICB（3ad340837、345157917、
   c6a32c1c7）后：textRenderingMsdf 不再报错、立方体画出来，但文字缺失——文字四边形是 triangle-strip，rt 的 ICB
   只做三角形列表（`encoded.rs` 的 `triangles()`）；renderBundles 改为 "Device lost"——WebKit 执行前在 GPU 上改写
   索引绘制的顶点函数 vsUshortICB 要在着色器里编码 ICB 命令，翻译器拒绝（GpuEncodedIndirectCommands），这条 WebKit
   内部管线建不成；timestampQuery 不变（`upstream-sync/master-01f5beb.txt` 第五节）。
   **间接绘制已修**（`webgpu/indirect-draws.txt`）：自检加了 draw/drawIndexed/drawIndirect/drawIndexedIndirect 回读，
   后两者原先什么都不画。WebKit 对 CPU 看不到的索引与间接参数，先在同一个 pass 里用只有顶点函数、无附件、关光栅化
   的管线夹取；rt 要求管线附件与 pass 完全一致而拒绝（Draw-AttachmentFormats，run48 累计 424 次），参数缓冲保持 0。
   上游 master 一样，metal2vulkan fork a20365e1 让这种管线按 pass 的附件格式另编一份内容：四种画法全 0 错，
   宿主不再有 AttachmentFormats 拒绝。
8. **Metal 框架可用**（`frameworks/metal-frameworks.txt`，`guest/tools/metal_frameworks.swift`）：MPS 矩阵乘与
   高斯模糊、MPSGraph（matmul+relu）、Core Image 的 Metal CIContext（对软件渲染器最差 1/255）结果都对。
   但长内积的向量-矩阵乘原先只加了前一半（`guest/tools/mps_check.swift`：1xK 乘 Kx1 全 1，K = 256、768、1024、4096
   得 K/2）：MPS 在设备不报 Apple 家族时按设备名定 SIMD 组宽度，名字里有 "AMD" 就取 64，而 x86-64 客体的设备名是
   "AMD - ..."。上游 d3a5b791b 让 MPS 框架里的调用方拿到不带厂商词的名字，第三次合并后 5 个 K 全对。
9. **OpenGL 可用**（`opengl/gl-check.txt`，`guest/tools/gl_check.c`）：Reims 加速器声明 IOGLBundleName =
   AppleMetalOpenGLRenderer，GL 经 Apple 的 OpenGL-on-Metal 跑在 Reims 上（GL_RENDERER 即 Reims 设备名，
   "4.1 Metal - 90.5"）。core 4.1 与 legacy 2.1 的清屏、绘制、scissor、blit、flat 着色两种约定、点大小、
   glDrawPixels 回读都对，每次绘制约 4.5 us。缺口是线宽，见第 6 节。
10. **Blender 4.5.18 LTS（x64）**（`blender/blender.txt`）：Blender 选中 Reims 作 Metal 设备，Workbench 与 EEVEE Next
   后台渲染都正确。EEVEE 的延迟光照原先被 metal2vulkan 拒绝（槽位纹理经参数缓冲区的采样器采样，
   HeapSamplerOnSlotTexture，上游 master 同样拒绝），立方体全黑；fork fadcebf48 补上后 run51 无拒绝、光照正确，
   出图 3.92 s（原 7.74 s）。Cycles 的 Metal 设备筛选跳过了 Reims（Blender 自己的规则，未到驱动），只能用 CPU。
   上游 metal2vulkan 93c565056 以自己的写法做了同一功能（Source::SlotSampler），第三次合并取上游的。
11. **VMware 窗口直接显示加速桌面**（`evidence/2026-12-23/svga-console/`、`svga-mirror/`）：
   客体 kext 的 ReimsSvgaScanout 以高于 VMwareGfx 的探测分接管 SVGA II，照 Linux vmwgfx 的 Screen Object 2 流程
   定义屏幕。OpenCore 在 BAR 0 之下另预留 126 MiB 镜像区，客体把它整段作一个 GMR。宿主（`svga.rs`）在设备活着时
   以 60 Hz 为上限用上游 C API 取 Reims 显示器的帧，只把变了的行写进两个轮替
   缓冲之一，在信箱页 0x800 的块里发布帧号、尺寸与变动行；客体每 4 ms 看一次，blit 变动行，fence 过了回报。
   Aquarium 500 条在 VMware 窗口里 60 fps（页面计），宿主约 55 帧/s 送到，读回平均约 4.2 ms，宿主进程约 0.12 核。
   12-23 起取帧改用上游 master 新加的 `rvg_graphics_device_display_frame_at`（原为 `read_display`）：库在 GPU 上画好、
   拷进它自己带缓存的内存，宿主原地读；画面没变时库只答没有新帧、不动 GPU。空闲桌面的宿主进程从单核 4.8% 降到
   0.5%、GPU 利用率从 8–9% 降到 2–4%；Aquarium 500 条每帧 1.74 ms、约 57 帧/s 送到（`svga-mirror.txt` 末节）。
   这些是带宿主窗口时量的：窗口的 SDL3 会替宿主要 1 ms 的计时器分辨率。无窗口（`--headless`）时没有，宿主又被
   Windows 当后台进程，镜像线程的等待按 15.6 ms 的滴答走，整屏动画只剩约 30 帧/s。12-23 起宿主自己解节流、要 1 ms，
   整屏动画回到 52–56 帧/s（`evidence/2026-12-23/display-rate/notes.txt`）。
   光标：读回不含硬件光标，宿主接库的 cursor_* 回调把图像写进镜像区末尾、位置写进块，客体驱动发 SVGA 的
   alpha 光标与 CURSOR4，VMware 把它当宿主指针显示（macOS 箭头）。无宿主窗口时（`--headless`，桌面启动器的
   缺省）显示器的模式跟着 VMware 控制台视图的大小（`console.rs`，用 fork 2f94b85ed 加的
   `rvg_graphics_device_set_headless_mode`），如同 Tools 的自动适应客户机；Aquarium 照旧 60 fps。
   不要启动参数：kext 只在本次启动有宿主服务 Reims 设备时接管 SVGA（最多等 4 s，实测 0.95–1.45 s），
   没有宿主就留给 VMwareGfx，VMware 窗口照常有不加速的桌面；`reimssvga=0` 可强制留给 VMwareGfx。
   开机画面：Reims 显示器出现非黑画面之前宿主一帧不发（`svga.rs` 的 `Frames::lit`），VMware 窗口留在固件的
   帧缓冲上（boot-args 的 `-v serial=1` 让内核控制台改走串口，文字停在 0.16 s 左右），WindowServer 画出苹果标志
   和进度条时才切到镜像；原先第一帧（黑）一来就切，窗口黑到进度条前的最后十几秒。
   开机快了 90 多秒（`evidence/2026-12-23/boot/`）：从开机到 WindowServer 建好帧缓冲，原来 101 s，现在 8.5 s；
   vmrun start 后 26 s 画面亮起。原来有两段等待，都与管线编译无关：
   - AppleGPUWrangler 把 class-code 属性为显示类的 PCI 设备都当 GPU，WindowServer 要等每块 GPU 都"发布"，
     最多等 60 s。被 ReimsSvgaScanout 接管的 SVGA 没有帧缓冲、加速器、device control，永远不会发布，
     所以每次都等满 60 s。ReimsSvgaScanout 接管时把 SVGA 的 class-code 属性改为 0x088000，停下时放回；
     配置空间不动。
   - VMware 的 SATA 控制器有 30 个端口，AppleAHCIPort 每个空端口要等约 1.5 s。WindowServer 要等 IOKit 安静，
     这就是 40 s（VMwareGfx 时一样）。vmx 加 `sata0.numPorts = "3"`，只留系统盘和光驱用到的端口。
   GPU 的名字：系统信息只列类名恰为 IOPCIDevice 的 PCI 设备，nub 发布为 `ReimsVmwarePciNub`（答 IOPCIDevice 的
   元类）；SVGA 设 `model` "VMware SVGA II"（接管后它的 class-code 不再是显示类，图形卡/显示器一栏只剩 Reims）；
   fork a042dc34b 让 x86-64 的 `model` 不带厂商词，关于本机的图形卡为
   "GeForce RTX 4060 Laptop GPU 7.8 GB"，Metal 设备名照旧是 "AMD - GeForce RTX 4060 Laptop GPU"（合成器、GL 渲染器、
   应用按它认厂商）。宿主 `--stay` 常驻：等虚拟机开机，每次开机起一个子进程服务，关机后等下一次；桌面启动器
   缺省 `--headless --stay`。
12. **关于本机的处理器**（`evidence/2026-12-23/processor/`）：原先是"4 x 2.42 GHz 未知"。macOS 拿 SMBIOS 处理器
   类型（OpenCore `PlatformInfo` 的 `ProcessorType`，原为 0）和每个插槽的核数，到 AppleSystemInfo 的
   Processors.loctable 里查名字。原来的虚拟机是 4 个单核插槽，而表里的 i9 只有 6、8、10 核。
   OpenCore 的两处 `ProcessorType` 改为 0x1009（Core i9，与上游 reims-ctl `processor.rs` 同值），
   vmx 改为 1 插槽 8 核（`numvcpus` 8、`cpuid.coresPerSocket` 8）。现在显示"2.42 GHz 八核Intel Core i9"。
   **此前的性能数字都是 4 个 vCPU 时量的。**

## 6. 待确认/风险

已了结：上游跟踪（第 1、4 节，12-27 最后一次变基到 master ce1b4486c，此后一律 merge，12-31 合到 80f07abc2）；虚拟机访问改为密钥 ssh、sudo 口令经 stdin 传、不落盘；
BAR2 共享区直接用 vmx 的客体 RAM section 零拷贝（5b，取代 TCP 中转）；JK 自研代码已退役（第 3 节）；
顶点属性经宿主内存抓取慢（5c 第 4 条，已改为着色器拉取）；信箱轮询延迟（5c 第 5 条：客体一直自旋帧率不升，
Aquarium 受客体 CPU 限制，可省的约 1.6% 在噪声内，不做）；Shared 缓冲的 gpuAddress（5c 第 6 条）；
客体登录 Apple ID（`evidence/2026-12-23/apple-id/findings.txt`）：`kern.hv_vmm_present=1` 时 akd 走
AppleVirtualPlatform 的设备身份路径，anisette 报 AKAnisetteError -8008，界面报"发生未知错误"；新版 macOS 才有这条，
所以 10.15 加 unlocker 时没遇到。已部署的 RestrictEvents 1.1.7（DrDonk 版）的 `revpatch=sbvmm,asset,novmm` 只对
用户态置 0，现已写进 OC 配置的 NVRAM Add（原来只在 NVRAM 里）。真实账号输错一次密码，得到"你的Apple账户或密码
不正确"，与真机相同；之前看到的 fetchAuthMode 403 是假账号不存在的正常回应。顺带把 vmx 身份配成 iMac20,1、
DataHub board-id 与之对齐；上游 reims-util 的 hide_vm 内核补丁在本客体开机 panic，未采用。
设备区域里应用能拿到的地址（`evidence/2026-12-23/gpu-address-region/notes.txt`）：没有 Shared pool 时，pages 源拒绝
（内存紧张、kext 给不出 64 KiB 物理连续分块，类 slab 又大于 2 MiB）就立刻退回区域 slab，堆在客体挑的地址上、rt 不保留，
应用经 gpuAddress 读就丢设备；正常负载下 664 MiB 的各类缓冲全在分块页里，一个也没进区域。reims-vgpu fork
de1b6b0ea（宿主：PAGES_BUFFER_ADDRESS 也回答区域堆）、c4c755ae4（客体：区域 slab 的堆以 0 建，首次读时问宿主），
用临时开关把一个进程的缓冲全赶进区域 slab 实测，五种读法全对。指针恰在区域块里的 newBufferWithBytesNoCopy 要先遇到
这个退路、应用再把那种缓冲包成 no-copy 才碰得到，不做。
无窗口宿主的显示帧率（`evidence/2026-12-23/display-rate/notes.txt`）：`--headless` 时整屏动画在 VMware 窗口里只有
约 30 帧/s（客体自己 60 帧/s）。宿主没有窗口，没人替它要 1 ms 的计时器分辨率（带窗口时 SDL3 会要），又被 Windows
当后台进程，SVGA 镜像线程的 park_timeout 按 15.6 ms 的滴答走。现在宿主启动时对自己也解除两项电源节流并
timeBeginPeriod(1)，整屏动画 52–56 帧/s，库读一帧 8.6 → 5–7 ms；A/B 下客体的 Metal 往返不变。

仍待定，VMware 特有（我们做）：
- **VMware 窗口显示的收尾**（5c 第 11 条已通，光标、模式跟随、默认接管也已通）：取帧已改用
  `rvg_graphics_device_display_frame_at`（画面没变时 GPU 不干活、不经 CPU 拷贝读回），帧仍由 CPU 把变动行写进
  客体内存：整帧（2048x1372，11.2 MB）比较加写入 0.7–1.1 ms，55 帧/s 时约占一个核的 5%。让库的 GPU 直接拷进导入的
  客体内存得在库里加 fork 专有的接口（上游 QEMU 原地显示用不着），不做（`evidence/2026-12-23/display-rate/notes.txt`）。
  宿主在客体运行中退出时仍没有退路显示器（SVGA 已被接管，
  VMware 窗口停在最后一帧），宿主不在时重启客体即回到 VMwareGfx。开机时第一帧晚的问题已了结（5c 第 11 条）。
  SVGA 协议的参考在根目录 `mesa/` 和 `linux/`（vmwgfx），由 bootstrap.ps1
  稀疏检出。SVGA 的 IRQ（fence、命令缓冲）只有 vmx 能举，帮不上宿主叫醒客体。
- **同一次启动内重新发布设备**：不支持（5c），宿主停后要重启客体。上游客体驱动一次启动只驱动一台设备，
  分进程宿主的生命周期与虚拟机不同步才碰到，进程内后端可从根上去掉。
- **VMware 挂起/恢复**：不支持，恢复后客体的 WindowServer 重启、没有 Metal 设备，要重启客体
  （`evidence/2026-12-23/suspend-resume/findings.txt`）。设备的映射撑不过挂起：恢复的 vmx 独占打开挂起前的 .vmem
  当内存文件，而文件还有可写的 section 或视图时 Windows 拒绝独占打开（共享冲突），VMware 便另开新的分页文件、
  从检查点懒加载，宿主的旧视图与客体从此不同步；库又要求映射活到进程结束，宿主不能中途放掉。上游为 QEMU 迁移做的
  快照在本机被库拒绝（"their driver can't restore graphics memory"，NVIDIA 581.57 不能把显存还原到原 GPU 地址）；
  何况 VMware 恢复后客体立即运行，没有先加载再放行的时机，建设备还会把客体 RAM 里的 BAR2 清零。要挂起就先关客体；
  进程内后端也救不了（见下面进程内一节）。

通用，与 VMware 无关（第 4 节的投入边界：不在 fork 里修，每次合并后复测、等上游）：
- **bundle 内部的区域缓冲在客体挑的地址上不被保留**（rt-gpu-address-unpinned-region，刚开机约 7 个，随负载到几十个）：
  上传暂存、IOSurface 影子、纹理 CPU 副本、扫描输出的 span。区域在任何平台上都不是 rt 的 block，上游一样（它自己的
  shell_tests 注释里也提到）；bundle 只按对象 id 用它们，应用拿不到地址，无害，只是计数。
- **索引经宿主内存抓取慢**（5c 第 4 条）：段首把绘制读到的宿主内存索引区间拷进显存（复用运行时 overs 的
  段首拷贝与写入跟踪），或对列表拓扑的小绘制用去索引形式；两者都要在 metal2vulkan 运行时动刀。实验表明
  Aquarium 现在不受 GPU 限制，优先级低。（12-30：Chrome 与 Safari 都由客体 bundle 的 Managed 副本解决，顶点索引一起，
  见 evidence/2026-12-30/chrome-angle；不走 ANGLE 的程序仍是这样，与真 Mac 的独显相同，不做。）
- **rt 只有一条 VkQueue**：重负载进程会拖慢其他进程（包括 WindowServer）的往返，属上游设计，先记下。
- **WebGPU 的 render bundle 与 timestamp query**（5c 第 7 条）：第三次合并带来上游 CPU 编码、命令自带管线的 ICB
  （metal2vulkan 3ad340837、345157917）后，textRenderingMsdf 不再报错但缺文字（rt 的 ICB 只画三角形列表，文字是
  triangle-strip），renderBundles 改为设备丢失（WebKit 在 GPU 上改写索引绘制命令的 vsUshortICB 要着色器编码 ICB
  命令，翻译器 NotImplemented）；timestampQuery 是上游客体 bundle 不做计数器采样。让设备报参数缓冲 Tier1 能让
  WebKit 改走命令重放，但会降低所有 Metal 应用的能力，不做。metal2vulkan master 到 5fed5b60f 仍没有这两样，继续等上游，
  随定期合并再测（第四次合并后 msdf 仍缺文字、renderBundles 仍设备丢失）。
- **本机设备用例里剩下的失败**：RTX 4060 上上游自己过不了的三个（`master-2fb473f.txt` 第三节）已在 metal2vulkan
  fork 里修掉（`evidence/2026-12-23/m2v-tests/device-fixes.txt`）：two_plane_targets 两例是用例的预期错了
  （05ebf61b5），mesh_state 的网格是 NVIDIA 581.57 在 TaskEXT/MeshEXT 入口所调函数里把 WorkgroupId/NumWorkgroups
  读成 0（b51794b9f，入口先把内建输入存进 Private 副本，所有设备同一形式）。剩下核显的 9 个（主机内存原地纹理、
  line_bytes 的堆对齐、10 s 超时、存储元素的错误原因，上游同样失败；多重采样深度/模板内容的两个在第三次合并后因上游
  改为拒绝而不再失败）和两个并发超时（单独跑过），不影响客体，等上游。
- **客体的 mesh 着色器**：上游 Reims 的 rt 平台没接 mesh 管线和 mesh 绘制（`rt-unbuilt-mesh-pipeline`、
  `rt-unbuilt-render-command`），客体建 mesh 管线得到 NSError，`guest/tools/metal_mesh.swift` 实测 "the device
  refused the pipeline"；到变基的 master 1b38f5461 仍没有。metal2vulkan 运行时这层在本机 RTX 4060 上已画对；
  等上游接上、随定期合并进来后用 metal_mesh 在客体上验。Intel Mac 上用 mesh 着色器的应用少，不自己接。
- **应用内存导入显卡时停不住客体**：Windows 内核在驱动按指针导入应用内存时，会把每页第一个字节读出再写回，客体
  正好在这中间写的那个字节会丢；核显在这种内存上铺纹理时也有同样的一步。上游 d96b474de（12-24）起库请宿主这时停住
  全部 vCPU（`guest_hold`）。没有找到停住 VMware vCPU 的办法，留空，和之前一样，库在日志里记一次 `guest-not-held`。
  上游没有见过程序因此出错。
- **OpenGL 的粗线**（5c 第 9 条）：GL 报告线宽 1..16，实际只画 1 像素。GL 渲染器经 setLineWidth:（SPI）设线宽，
  Reims 宿主平台不转发，上游 rt 也只画 1 像素宽的线（Vulkan 宽线是 wideLines 特性，上游底线不要求，也不另建形式）。
  要补得在 metal2vulkan fork 里按 wideLines 查询加第二种形式（管线加动态线宽、encoder 设宽度），再让平台转发；
  Metal 本身画平行四边形，Vulkan 的 strictLines 设备画矩形，斜线会有差别，可用 VK_EXT_line_rasterization 的
  Bresenham 模式贴近。影响 legacy 作图/CAD 类应用，等上游。

**vmx 进程内后端**（12-24 做成缺省，未提交）：设备后端跑在 vmware-vmx.exe 进程里，
不再是单独的宿主进程（宿主要赶在 WindowServer 之前起、停了要重启客体、一次启动一台设备，都出自分进程）。
设计对齐见 `evidence/2026-12-23/in-process-backend/design.txt`。要点：
- **注入方式**（两种都保留）：**主**用映像劫持启动器 `host/vmx-launcher`（HKLM 的 vmware-vmx.exe Debugger 指向
  它）——文件装在独立目录、不污染 VMware 目录、编译即用更新方便，代价是污染注册表且有些机器拦截改 Debugger。
  启动器以 DEBUG_ONLY_THIS_PROCESS 建真 vmx（避免映像劫持递归），用调试事件循环驱动它初始化，到初始断点
  （启动成功）即解除调试附加、vmx 照常运行且之后 VS 可附加；vmx 放进 kill-on-close 的 Job 随启动器生灭。
  **兜底**用 DLL 侧载壳 `host/vmx-shim`（vmx 目录放同名 wtsapi32.dll，65 个导出裸 jmp 跳板、全路径 LoadLibrary
  取 System32 真身不拷文件）——在机器拦截改 Debugger 时用，代价是污染 VMware 目录、升级被覆盖。两者都看 vmx
  命令行里 .vmx 的 guestOS，macOS（darwin）才动作、其余透明放行；均已实测（GPU 端到端不受影响）。vmx 缓解策略
  全 OFF，加载未签名 DLL 放行。若某版 vmx 不再导入 wtsapi32，侧载退回改 vmx 导入表。登记/撤销映像劫持：
  `vgpu-setup.exe --register` / `--unregister`（host/setup，要管理员时自己提权；起初是 register.ps1）。
- **为什么进程内：为性能**（12-24 用户更正了此前“为结构、不为快”的说法）。现在数据面已是共享客体内存、零拷贝，
  没有套接字；慢在通知两头靠轮询——客体收中断约 0.4 ms，靠自旋压到 Metal 空往返 p50 51 us，代价是客体与宿主都
  空转。原样搬进 vmx 不会更快；进程内才能用 vmx 才有的同步陷入和真中断注入替掉轮询。
- **通信方式（12-24 用户确认，已实现）**：数据照旧共享内存；客体→宿主用 backdoor 裸命令 0x2A（在 vmx 命令表里
  登记，CPL0 monitor 把所有命令号都交给 vmx 用户态 vCPU 线程，往返约 5 us，在该线程上同步服务；RPCI 开通道 77 us
  不用）；宿主→客体借 SVGA 设备的 MSI（vmx 只给 SVGA3 建 MSI，入口前改两处让 SVGA II 也呈现 MSI，并钩 PCI 复位
  清使能；INTx 投递有计数竞态不用）。客体只改我们的 nub 与 ReimsSvgaScanout，上游客体驱动不动。方案与实测见
  `evidence/2026-12-24/in-process-transport/notes.txt`，逆向与 Phase A–D 见同目录 `vmx-re.txt`，镜像帧率与宿主
  线程（Phase E）见 `mirror-rate.txt`。
- **现状（12-24 晚，未提交）**：启动器用上游 Detours 把 vmx-loader 加进 vmx 导入表，loader 挂 vmx 入口、入口前
  同步打补丁并起后端。Metal 空往返 p50 约 47–78 us（随宿主上别的活动漂移，对照要在同一次开机里交替做），客体收
  中断后不必自旋（自动定为 0）；满屏动画时 VMware 窗口约 59.8 帧/s，与客体帧数持平（独立宿主时 52–56）；关机
  静默 0.2–0.5 s、vmx 退出码 0；空闲时我们在 vmx 里的线程合计每秒约 130 次唤醒。踩过的坑：vmx 给 winmm 的
  timeBeginPeriod/timeEndPeriod 装了包装（第三方再设即 PANIC；关机后锁已释放，NVIDIA 拆设备时调 end 访问违例），
  两个都中和（12-30 起从 kernel32、winmm 入口上的跳转找到包装，不靠写死的地址，VMware 换了构建也有效；其余快路径在
  不认识的构建上停用、退回轮询，`evidence/2026-12-30/unknown-vmx-build`）；backdoor 表项名字须是 UCRT `_strdup` 的（vmx 拆表时逐项 free）；进程内也要解 vmx 的电源节流（否则
  没人碰窗口时计时器按 15.6 ms 走）；vmx 的标准句柄是 NULL（日志一律 say!）。
- **挂起/恢复仍不支持**：VMware 原生 3D 靠句柄间接（guest-backed objects：客体只用 id + 客体 RAM 里的 MOB，
  不碰宿主 GPU 地址）绕开地址还原；Reims 把真实 GPU 地址交给客体，本机 NVIDIA 不能按址还原显存，架构差异，
  进程内后端也救不了。要挂起先关客体。
- **生命周期**：进程内后端天然随 vmx 起停、不常驻，现在是缺省（vmx-host.cfg 的 `backend=inproc`）。**过渡期的
  独立宿主仍保留**（`backend=remote`，12-24 先做的）：启动器（或壳）对 macOS 客体起
  `reims-vmware-host --stay --vmx-pid <pid>`，它只跟这个 vmx，客体重启照常服务、vmx 退出即结束；不放进 Job（库
  静默最多 10 s，不让 vmware.exe 等）。同一 vmx 只一个宿主服务（按进程号的命名互斥体），桌面启动器的常驻宿主
  同时在时只等着。实测：开机、客体重启（纪元 2）、关机、过滤、与常驻宿主共存都对，metal_check 0 错。
- **设备形态、显示**：12-24 用户同意按倾向——沿用预留内存 + 信箱页、上游客体驱动不动；显示先继续 SVGA 镜像；
  客体 RAM 用现在的办法找（进程内也照样映射 section，与 vmx 的视图是同一批物理页），等它建好、在 WindowServer
  之前建设备。都已按此实现。
