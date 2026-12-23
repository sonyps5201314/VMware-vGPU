// mps_check: Metal Performance Shaders 在默认 Metal 设备上的向量矩阵乘是否算对。MPS 在设备不报 Apple
// 家族时按设备名猜 SIMD 组宽度（名字含 "AMD" 按 64），x86-64 客体的设备名是 "AMD - ..."，而 Reims 的
// SIMD 组是 32 宽，上游 Reims d3a5b791b 之前长内积只加了前一半。这里用 MPSGraph 算 1xK 个 1 乘 Kx1 个 1，
// 应得 K。全对退出 0。
//
//   swiftc -O mps_check.swift -o mps_check && ./mps_check
import Foundation
import Metal
import MetalPerformanceShadersGraph

guard let device = MTLCreateSystemDefaultDevice(), let queue = device.makeCommandQueue() else {
	print("no Metal device")
	exit(1)
}
print("device \(device.name)")
var wrong = 0
for k in [64, 256, 768, 1024, 4096] {
	let graph = MPSGraph()
	let n = NSNumber(value: k)
	let a = graph.placeholder(shape: [1, n], dataType: .float32, name: "a")
	let b = graph.placeholder(shape: [n, 1], dataType: .float32, name: "b")
	let c = graph.matrixMultiplication(primary: a, secondary: b, name: "c")
	let ones = [Float](repeating: 1, count: k)
	let data = ones.withUnsafeBufferPointer { Data(buffer: $0) }
	let gd = MPSGraphDevice(mtlDevice: device)
	let ad = MPSGraphTensorData(device: gd, data: data, shape: [1, n], dataType: .float32)
	let bd = MPSGraphTensorData(device: gd, data: data, shape: [n, 1], dataType: .float32)
	let results = graph.run(with: queue, feeds: [a: ad, b: bd], targetTensors: [c], targetOperations: nil)
	var out: Float = 0
	results[c]!.mpsndarray().readBytes(&out, strideBytes: nil)
	let right = out == Float(k)
	if !right { wrong += 1 }
	print("MPSGraph: 1x\(k) ones times \(k)x1 ones = \(out)\(right ? "" : " (want \(k))")")
}
print("mps: \(wrong) of 5 wrong")
exit(wrong == 0 ? 0 : 1)
