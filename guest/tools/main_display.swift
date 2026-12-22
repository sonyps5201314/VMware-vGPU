// 把 Reims 显示器（model 0x5247）设为主显示器：放到原点，其余显示器依次排在它右边。
// 在客体里运行：swift main_display.swift [--session] [--mirror] [--show]
//   --session  只在本次登录有效（默认永久保存排列）
//   --mirror   其余显示器改为镜像 Reims，所有窗口都落在 Reims 上（不再镜像：不带 --mirror 再跑一次）
//   --show     只列出各显示器现状，不改；Reims 是主显示器时退出码 0
import CoreGraphics
import Foundation

let reimsModel: UInt32 = 0x5247
var ids = [CGDirectDisplayID](repeating: 0, count: 16)
var count: UInt32 = 0
CGGetOnlineDisplayList(UInt32(ids.count), &ids, &count)
let online = Array(ids.prefix(Int(count)))

func show() {
	for id in online {
		let bounds = CGDisplayBounds(id)
		print(String(format: "display %u model 0x%x main %d mirrors %u at (%.0f, %.0f) %.0fx%.0f", id,
		             CGDisplayModelNumber(id), CGDisplayIsMain(id), CGDisplayMirrorsDisplay(id), bounds.origin.x,
		             bounds.origin.y, bounds.width, bounds.height))
	}
}

guard let reims = online.first(where: { CGDisplayModelNumber($0) == reimsModel }) else {
	show()
	print("no online Reims display")
	exit(1)
}
if CommandLine.arguments.contains("--show") {
	show()
	exit(CGDisplayIsMain(reims) != 0 ? 0 : 1)
}

var config: CGDisplayConfigRef?
guard CGBeginDisplayConfiguration(&config) == .success, let config else {
	print("CGBeginDisplayConfiguration failed")
	exit(1)
}
let mirror = CommandLine.arguments.contains("--mirror")
var x = Int32(CGDisplayPixelsWide(reims))
CGConfigureDisplayMirrorOfDisplay(config, reims, kCGNullDirectDisplay)
CGConfigureDisplayOrigin(config, reims, 0, 0)
for id in online where id != reims {
	if mirror {
		CGConfigureDisplayMirrorOfDisplay(config, id, reims)
	} else {
		CGConfigureDisplayMirrorOfDisplay(config, id, kCGNullDirectDisplay)
		CGConfigureDisplayOrigin(config, id, x, 0)
		x += Int32(CGDisplayPixelsWide(id))
	}
}
let option: CGConfigureOption = CommandLine.arguments.contains("--session") ? .forSession : .permanently
let result = CGCompleteDisplayConfiguration(config, option)
print("configure: \(result.rawValue)")
show()
exit(result == .success && CGDisplayIsMain(reims) != 0 ? 0 : 1)
