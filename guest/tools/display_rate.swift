// 主显示器的刷新率与客体实际呈现得多快。在客体编译：swiftc -O -o ~/m2vtools/display_rate display_rate.swift
//   display_rate                列出当前大小下各档刷新率
//   display_rate <Hz> [秒数]    切到这一档（退出后还原），整屏每次刷新换一种颜色，报刷新与 Metal 呈现的速率
// 切换与呈现都要在图形会话里跑（launchctl asuser，见 display_flood.swift）。
import AppKit
import Metal
import QuartzCore

let display = CGMainDisplayID()
let current = CGDisplayCopyDisplayMode(display)!
let all = CGDisplayCopyAllDisplayModes(display, [kCGDisplayShowDuplicateLowResolutionModes: true] as CFDictionary) as! [CGDisplayMode]
let same = all.filter { $0.pixelWidth == current.pixelWidth && $0.pixelHeight == current.pixelHeight && $0.width == current.width }
print("现在 \(current.pixelWidth)x\(current.pixelHeight) \(current.refreshRate) Hz；可选：" +
	Set(same.map { $0.refreshRate }).sorted(by: >).map { "\($0)" }.joined(separator: " "))
guard CommandLine.arguments.count > 1, let hz = Double(CommandLine.arguments[1]) else { exit(0) }
let seconds = CommandLine.arguments.count > 2 ? Double(CommandLine.arguments[2])! : 15
let rate = hz
guard let mode = same.first(where: { abs($0.refreshRate - hz) < 1 }) else { print("没有 \(hz) Hz"); exit(1) }
let status = CGDisplaySetDisplayMode(display, mode, nil)
guard status == .success else { print("切换失败 \(status.rawValue)"); exit(1) }
Thread.sleep(forTimeInterval: 1.5)

let app = NSApplication.shared
app.setActivationPolicy(.regular)
let screen = NSScreen.main!
let window = NSWindow(contentRect: screen.frame, styleMask: .borderless, backing: .buffered, defer: false, screen: screen)
window.level = .screenSaver
let device = MTLCreateSystemDefaultDevice()!
let queue = device.makeCommandQueue()!
let layer = CAMetalLayer()
layer.device = device
layer.pixelFormat = .bgra8Unorm
layer.framebufferOnly = true
layer.drawableSize = CGSize(width: mode.pixelWidth, height: mode.pixelHeight)
let view = NSView(frame: NSRect(origin: .zero, size: screen.frame.size))
view.layer = layer
view.wantsLayer = true
window.contentView = view
window.makeKeyAndOrderFront(nil)
app.activate(ignoringOtherApps: true)

final class Flood: NSObject {
	var frames = 0, ticks = 0, start = 0.0, last = 0.0, longest = 0.0
	@objc func tick(_ link: CADisplayLink) {
		let now = CACurrentMediaTime()
		if start == 0 { start = now; last = now }
		longest = max(longest, now - last)
		last = now
		ticks += 1
		autoreleasepool {
			if let drawable = layer.nextDrawable(), let buffer = queue.makeCommandBuffer() {
				let pass = MTLRenderPassDescriptor()
				pass.colorAttachments[0].texture = drawable.texture
				pass.colorAttachments[0].loadAction = .clear
				pass.colorAttachments[0].storeAction = .store
				let h = Double(ticks % 200) / 200
				pass.colorAttachments[0].clearColor = MTLClearColor(red: h, green: 1 - h, blue: 0.5, alpha: 1)
				buffer.makeRenderCommandEncoder(descriptor: pass)!.endEncoding()
				buffer.present(drawable)
				buffer.commit()
				frames += 1
			}
		}
		if now - start >= seconds {
			let t = now - start
			print(String(format: "%.0f Hz 档：刷新 %.1f 次/秒，呈现 %.1f 帧/秒，两次刷新最长隔 %.1f ms",
			             rate, Double(ticks) / t, Double(frames) / t, longest * 1000))
			CGDisplaySetDisplayMode(display, current, nil)
			exit(0)
		}
	}
}
let flood = Flood()
let link = view.displayLink(target: flood, selector: #selector(Flood.tick(_:)))
link.preferredFrameRateRange = CAFrameRateRange(minimum: Float(hz), maximum: Float(hz), preferred: Float(hz))
link.add(to: .main, forMode: .common)
app.run()
