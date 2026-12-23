// 整屏每帧都变的负载：盖满主显示器（连菜单栏）的无边框窗口按 60 Hz 换颜色，跑 N 秒后退出，
// 报自己画了多少帧。用来量宿主 SVGA 镜像的最坏情况：每帧整屏都变，宿主每帧都把整帧写进客体内存。
// 在客体编译：swiftc -O -o ~/m2vtools/display_flood display_flood.swift
// 要在图形会话里跑（经 ssh 直接跑连不上 WindowServer）：
//   echo "$P" | sudo -S -p '' launchctl asuser $(id -u jk) sudo -u jk ~/m2vtools/display_flood [秒数，缺省 30]
import AppKit

let seconds = CommandLine.arguments.count > 1 ? Double(CommandLine.arguments[1]) ?? 30 : 30
let app = NSApplication.shared
app.setActivationPolicy(.regular)
guard let screen = NSScreen.main else {
	print("没有主显示器")
	exit(1)
}
let window = NSWindow(contentRect: screen.frame, styleMask: .borderless, backing: .buffered, defer: false,
                      screen: screen)
window.level = .screenSaver
window.isOpaque = true
// 视图自己的层：改颜色不带隐式动画，每帧一次提交。
let view = NSView(frame: NSRect(origin: .zero, size: screen.frame.size))
view.wantsLayer = true
window.contentView = view
window.makeKeyAndOrderFront(nil)
app.activate(ignoringOtherApps: true)

var frames = 0
let start = Date()
let timer = Timer(timeInterval: 1.0 / 60.0, repeats: true) { t in
	frames += 1
	view.layer?.backgroundColor = NSColor(hue: CGFloat(frames % 360) / 360, saturation: 0.8, brightness: 0.9,
	                                      alpha: 1).cgColor
	let elapsed = Date().timeIntervalSince(start)
	if elapsed >= seconds {
		t.invalidate()
		print(String(format: "%.0fx%.0f 的窗口画了 %d 帧，%.1f 帧/秒", screen.frame.width, screen.frame.height,
		             frames, Double(frames) / elapsed))
		exit(0)
	}
}
RunLoop.main.add(timer, forMode: .common)
app.run()
