// 客体内的 Metal 验收：系统看到的 Metal 设备、各显示器由哪个设备驱动、一次 compute 的结果是否正确。
// 在客体里用 CLT 运行：swift metal_check.swift（经 ssh 也可，显示器部分要求 jk 已登录桌面）。
import CoreGraphics
import Foundation
import Metal

for d in MTLCopyAllDevices() {
	print("device \(d.name) registryID 0x\(String(d.registryID, radix: 16)) lowPower \(d.isLowPower) headless \(d.isHeadless)")
}
guard let device = MTLCreateSystemDefaultDevice() else {
	print("default device: none")
	exit(1)
}
print("default device: \(device.name)")

var ids = [CGDirectDisplayID](repeating: 0, count: 16)
var count: UInt32 = 0
CGGetOnlineDisplayList(UInt32(ids.count), &ids, &count)
for id in ids.prefix(Int(count)) {
	let mode = CGDisplayCopyDisplayMode(id)
	print(String(format: "display %u main %d active %d vendor 0x%x model 0x%x %dx%d metal %@", id,
	             CGDisplayIsMain(id), CGDisplayIsActive(id), CGDisplayVendorNumber(id), CGDisplayModelNumber(id),
	             mode?.width ?? 0, mode?.height ?? 0, CGDirectDisplayCopyCurrentMetalDevice(id)?.name ?? "none"))
}

let source = """
#include <metal_stdlib>
using namespace metal;
kernel void k(device const float *a [[buffer(0)]], device const float *b [[buffer(1)]],
              device float *c [[buffer(2)]], uint i [[thread_position_in_grid]]) { c[i] = a[i] * b[i] + 1.0f; }
"""
let n = 1 << 20
let pipeline = try device.makeComputePipelineState(
	function: try device.makeLibrary(source: source, options: nil).makeFunction(name: "k")!)
let buffers = (0..<3).map { _ in device.makeBuffer(length: n * 4, options: .storageModeShared)! }
let a = buffers[0].contents().bindMemory(to: Float.self, capacity: n)
let b = buffers[1].contents().bindMemory(to: Float.self, capacity: n)
let c = buffers[2].contents().bindMemory(to: Float.self, capacity: n)
for i in 0..<n {
	a[i] = Float(i % 1000)
	b[i] = 0.5
	c[i] = -1
}
let start = Date()
let commands = device.makeCommandQueue()!.makeCommandBuffer()!
let encoder = commands.makeComputeCommandEncoder()!
encoder.setComputePipelineState(pipeline)
for (index, buffer) in buffers.enumerated() {
	encoder.setBuffer(buffer, offset: 0, index: index)
}
encoder.dispatchThreads(MTLSize(width: n, height: 1, depth: 1), threadsPerThreadgroup: MTLSize(width: 256, height: 1, depth: 1))
encoder.endEncoding()
commands.commit()
commands.waitUntilCompleted()
let wrong = (0..<n).filter { c[$0] != Float($0 % 1000) * 0.5 + 1 }.count
print(String(format: "compute: status %d, %d of %d wrong, %.1f ms in all, %.3f ms on the GPU", commands.status.rawValue, wrong, n,
             Date().timeIntervalSince(start) * 1000, (commands.gpuEndTime - commands.gpuStartTime) * 1000))
exit(commands.status == .completed && wrong == 0 ? 0 : 1)
