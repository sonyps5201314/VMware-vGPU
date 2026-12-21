// 把 Reims 显示器（model 0x5247）设为主显示器：放到原点，其余显示器依次排在它右边。
// 在客体里运行：swift main_display.swift [--session]（默认永久保存排列，--session 只在本次登录有效）。
import CoreGraphics
import Foundation

let reimsModel: UInt32 = 0x5247
var ids = [CGDirectDisplayID](repeating: 0, count: 16)
var count: UInt32 = 0
CGGetOnlineDisplayList(UInt32(ids.count), &ids, &count)
let online = Array(ids.prefix(Int(count)))
guard let reims = online.first(where: { CGDisplayModelNumber($0) == reimsModel }) else {
	print("no online Reims display")
	exit(1)
}

var config: CGDisplayConfigRef?
guard CGBeginDisplayConfiguration(&config) == .success, let config else {
	print("CGBeginDisplayConfiguration failed")
	exit(1)
}
var x = Int32(CGDisplayPixelsWide(reims))
CGConfigureDisplayOrigin(config, reims, 0, 0)
for id in online where id != reims && CGDisplayMirrorsDisplay(id) == kCGNullDirectDisplay {
	CGConfigureDisplayOrigin(config, id, x, 0)
	x += Int32(CGDisplayPixelsWide(id))
}
let option: CGConfigureOption = CommandLine.arguments.contains("--session") ? .forSession : .permanently
let result = CGCompleteDisplayConfiguration(config, option)
print("configure: \(result.rawValue)")

for id in online {
	let bounds = CGDisplayBounds(id)
	print(String(format: "display %u model 0x%x main %d at (%.0f, %.0f) %.0fx%.0f", id, CGDisplayModelNumber(id),
	             CGDisplayIsMain(id), bounds.origin.x, bounds.origin.y, bounds.width, bounds.height))
}
exit(result == .success && CGDisplayIsMain(reims) != 0 ? 0 : 1)
