# 原版动态 Metal 窗口与 VIX 对照

客体从 `reims-vgpu` 的 `d06718de7bf23fa45668bd84c056a1ec6045c893` 取出 `guest/bundle/tools/present_probe.m`，原样编译，AppKit 应用通过系统默认设备运行。五轮测试的源码和可执行文件摘要相同。参数均为 `-w 640x480 -t 6 -f 24 -v 2`，使用三缓冲。通过在线 PCI 设备进行这组测试，主屏设备关联见[独立的主屏工作负载](../../primary-queues/verified.json)。

|记录|本机 artifacts 下的服务目录|实测结果|
|---|---|---|
|[初次采样](initial/present.json)|`system-service-20261214-120912-497225`|只保存了采样范围的各通道最值及中心颜色，未通过整个区域的纯色检查。|
|[遮挡](covered/present.json)|`system-service-20261214-121039-610220`|移动到屏幕中部时，窗口与系统设置重叠。上游 [occlusion](covered/present-output.txt) 报告不可见。|
|[移至左侧](edge/present.json)|`system-service-20261214-121204-058682`|系统设置左边界 x=669，测试窗口左上角 (10,260)。六次采样均存在小幅色差。|
|[邻近窗口](near/verified.json)|`system-service-20261214-121313-128309`|第一次启动读到了动画中的 630×504 窗口，放弃该次取样。保留同一轮服务的两个会话。第二个进程 2960 等到连续两次窗口位置相同后采样。每幅 616×456 区域右侧 14 列存在色差，中央 512×384 精确匹配。|
|[移远后](clear/verified.json)|`system-service-20261214-121450-111544`|测试窗口位置保持不变，将系统设置移动到 x=1170。进程 3191 的六幅 616×456 区域均精确匹配。已把[系统设置恢复](clear/settings.json)至原位。|

用 `scripts/verify_present_samples.py` 传入 `near` 或 `clear` 的路径复核。原版应用按时间改变整幅图层的清屏颜色，核验用 VIX 中央区域的 RGB 还原一个完整 640×480 BGRA 纯色帧，要求其 SHA-256 命中对应进程的实际 IOSurface 回读。再按颜色统计较大区域的不同像素。没有对图像做颜色调整。某些回读的颜色重复，保留全部候选并检查是否有严格递增的对应序列。

[最后一次输出](clear/present-output.txt)记录了测量区间 145 次零时间戳。宿主完成 179 次 GPU 清屏，包含预热和等待可见的阶段。六个不同时刻的 VIX 样本共 1,685,376 个精确匹配像素。该数据不能证明每一帧都已上屏，也不能计算实际呈现帧率。WindowServer 仍使用软件合成。
