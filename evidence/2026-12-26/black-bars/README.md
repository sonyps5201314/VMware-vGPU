# VMware 窗口里 macOS 左右的黑边（12-26）

用户报告：VMware 窗口里 macOS 桌面左右各有一条黑边，同时开着的 XP（VMware Tools 自动适应客户机）没有。

## 原因

分辨率本来就跟着控制台视图走（host/reims-vmware-host/src/console.rs 量 MKSEmbedded 的祖父窗口，调
`rvg_graphics_device_set_headless_mode`）。宿主日志：

```
VMware 控制台 2059x1372：显示器从它起步
SVGA：显示器 2048x1372
```

库把宽度向下取到 16 的倍数（上游 `geometry::offered_mode`，MODE_WIDTH_STEP = 16），2059 → 2048；客体按 2048 定义
SVGA 屏幕，VMware 把它居中放进 2059 宽的视图，左右各约 5 px 黑。

上游取 16 的理由（geometry.rs 的模块文档）：客体桌面表面每行要落在整 64 字节的 GPU 内存行上，才能在客体页上
就地绘制；ANV 上做不到就要拷贝（Iris Xe 上每帧 2.54–3.94 ms GPU）。但就地绘制只在统一内存的设备上开
（`RtPlatform::shapes_in_place` = `has_unified_memory()`），独显 RTX 4060 上每个表面本来就是拷贝，取整只白丢像素。

## 修法

- reims-vgpu e582ab8ce（我方钩子 `set_headless_mode`）：设备就地绘制时宽取 16 的倍数，否则宽高都只取偶数
  （HiDPI 模式要能减半）。`a_headless_display_offers_the_mode_the_host_sets` 加了 2059x1373 → 2058x1372。
- 宿主：设备创建后、开放信箱页之前按钩子的取法再设一次起步模式（配置里的起步模式走上游取法）。视图宽或高是
  奇数、显示器正好少一个像素时，svga.rs 发布前把帧补一列 / 一行（重复最后一列 / 一行），客体按发布的尺寸定义
  SVGA 屏幕，和视图一样大。客体驱动不用改（ReimsSvgaScanout 照块里的宽、高、行跨度定义屏幕和 blit）。

## 实测（主测试机，进程内后端）

```
VMware 控制台 2059x1372：显示器从它起步
SVGA：显示器 2058x1372，补齐到 VMware 控制台的 2059x1372
```

vmware.log：`SWBScreen: Screen 1 Defined: xywh(0, 0, 2059, 1372)`。EnumChildWindows 量得 MKSEmbedded、
VMware.GuestWindow、控制台视图都是 2059x1372。按物理像素截屏（SetProcessDPIAware + CopyFromScreen），视图第 0 到
2058 列在 y = 50..1382 每 4 行取样都没有近黑像素，左右紧挨 VMware 窗框（灰 100）；第 2057、2058 列相同（补的那列）。

核显（统一内存）宿主上仍按 16 取整，最多留 15 列黑边，换就地绘制省下的 GPU 时间。
