// 第三方应用常经由的 Metal 框架在 Reims 设备上是否算对：MPS 的矩阵乘与高斯模糊、MPSGraph、Core Image。
// 每项都与 CPU 算的结果比对（Core Image 与它自己的软件渲染器比），打印误差与耗时。
// 用法（客体）：swiftc -O metal_frameworks.swift -o metal_frameworks && ./metal_frameworks [情形…]
// 情形：mps-matmul mps-blur graph core-image；缺省全部，按此顺序。
import CoreImage
import Foundation
import Metal
import MetalPerformanceShaders
import MetalPerformanceShadersGraph

guard let device = MTLCreateSystemDefaultDevice() else {
	print("没有 Metal 设备")
	exit(1)
}
print("device \(device.name) MPSSupportsMTLDevice \(MPSSupportsMTLDevice(device))")
let queue = device.makeCommandQueue()!

func ms(since t: Date) -> String { String(format: "%.1f ms", Date().timeIntervalSince(t) * 1000) }

/// 可复现的伪随机数（-1..1），两边用同一组输入。
var seed: UInt64 = 0x9E37_79B9_7F4A_7C15
func rnd() -> Float {
	seed = seed &* 6_364_136_223_846_793_005 &+ 1_442_695_040_888_963_407
	return Float(Int64(bitPattern: seed >> 11) % 2_000_001 - 1_000_000) / 1_000_000
}

let M = 256, N = 192, K = 320
let a = (0..<M * K).map { _ in rnd() }
let b = (0..<K * N).map { _ in rnd() }
/// CPU 上的 A·B（行主序），双精度累加。
func cpuMatmul() -> [Float] {
	var c = [Float](repeating: 0, count: M * N)
	for i in 0..<M {
		for j in 0..<N {
			var s = 0.0
			for k in 0..<K { s += Double(a[i * K + k]) * Double(b[k * N + j]) }
			c[i * N + j] = Float(s)
		}
	}
	return c
}
let reference = cpuMatmul()

func report(_ name: String, _ worst: Float, _ limit: Float, _ t: Date, _ extra: String = "") {
	let verdict = worst <= limit ? "ok" : "FAIL"
	print("\(name): \(verdict) worst \(worst) (limit \(limit)) \(ms(since: t))\(extra.isEmpty ? "" : " " + extra)")
}

func mpsMatmul() {
	let t = Date()
	func matrix(_ v: [Float], _ rows: Int, _ cols: Int) -> MPSMatrix {
		let buf = device.makeBuffer(bytes: v, length: v.count * 4, options: .storageModeShared)!
		let d = MPSMatrixDescriptor(rows: rows, columns: cols, rowBytes: cols * 4, dataType: .float32)
		return MPSMatrix(buffer: buf, descriptor: d)
	}
	let ma = matrix(a, M, K), mb = matrix(b, K, N)
	let mc = matrix([Float](repeating: -7, count: M * N), M, N)
	let mm = MPSMatrixMultiplication(device: device, transposeLeft: false, transposeRight: false,
	                                 resultRows: M, resultColumns: N, interiorColumns: K,
	                                 alpha: 1, beta: 0)
	let cb = queue.makeCommandBuffer()!
	mm.encode(commandBuffer: cb, leftMatrix: ma, rightMatrix: mb, resultMatrix: mc)
	cb.commit()
	cb.waitUntilCompleted()
	let out = mc.data.contents().bindMemory(to: Float.self, capacity: M * N)
	var worst: Float = 0
	for i in 0..<M * N { worst = max(worst, abs(out[i] - reference[i])) }
	report("mps-matmul \(M)x\(K)·\(K)x\(N)", worst, 1e-3, t, "status \(cb.status.rawValue)")
}

func mpsBlur() {
	let t = Date()
	let w = 128, h = 96, background: Float = 0.25
	var pixels = [Float](repeating: background, count: w * h * 4)
	// 中心一个亮点，四个通道各不相同。
	let (cx, cy) = (w / 2, h / 2)
	for c in 0..<4 { pixels[(cy * w + cx) * 4 + c] = 1 + Float(c) }
	let td = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba32Float, width: w, height: h,
	                                                  mipmapped: false)
	td.usage = [.shaderRead, .shaderWrite]
	td.storageMode = .managed
	let src = device.makeTexture(descriptor: td)!, dst = device.makeTexture(descriptor: td)!
	src.replace(region: MTLRegionMake2D(0, 0, w, h), mipmapLevel: 0, withBytes: pixels,
	            bytesPerRow: w * 16)
	let blur = MPSImageGaussianBlur(device: device, sigma: 2)
	blur.edgeMode = .clamp
	let cb = queue.makeCommandBuffer()!
	blur.encode(commandBuffer: cb, sourceTexture: src, destinationTexture: dst)
	let blit = cb.makeBlitCommandEncoder()!
	blit.synchronize(resource: dst)
	blit.endEncoding()
	cb.commit()
	cb.waitUntilCompleted()
	var out = [Float](repeating: -1, count: w * h * 4)
	dst.getBytes(&out, bytesPerRow: w * 16, from: MTLRegionMake2D(0, 0, w, h), mipmapLevel: 0)
	// 模糊保持总量（亮点离边远，clamp 不影响）；远处仍是底色；亮点被摊开（峰值低于原值、高于底色）；左右对称。
	var worst: Float = 0
	var detail = ""
	for c in 0..<4 {
		var sumIn = 0.0, sumOut = 0.0
		for i in 0..<w * h { sumIn += Double(pixels[i * 4 + c]); sumOut += Double(out[i * 4 + c]) }
		worst = max(worst, Float(abs(sumOut - sumIn) / sumIn))
		let peak = out[(cy * w + cx) * 4 + c]
		if !(peak > background && peak < pixels[(cy * w + cx) * 4 + c]) { worst = .infinity }
		let far = out[(5 * w + 5) * 4 + c]
		worst = max(worst, abs(far - background))
		let left = out[(cy * w + cx - 2) * 4 + c], right = out[(cy * w + cx + 2) * 4 + c]
		worst = max(worst, abs(left - right))
		detail += String(format: " c%d peak %.4f", c, peak)
	}
	report("mps-blur \(w)x\(h) sigma 2", worst, 1e-3, t, "status \(cb.status.rawValue)" + detail)
}

func graphMatmul() {
	let t = Date()
	let graph = MPSGraph()
	let ta = graph.placeholder(shape: [M as NSNumber, K as NSNumber], dataType: .float32, name: "a")
	let tb = graph.placeholder(shape: [K as NSNumber, N as NSNumber], dataType: .float32, name: "b")
	let product = graph.matrixMultiplication(primary: ta, secondary: tb, name: nil)
	let relu = graph.reLU(with: product, name: nil)
	let gd = MPSGraphDevice(mtlDevice: device)
	let da = MPSGraphTensorData(device: gd, data: Data(bytes: a, count: a.count * 4),
	                            shape: [M as NSNumber, K as NSNumber], dataType: .float32)
	let db = MPSGraphTensorData(device: gd, data: Data(bytes: b, count: b.count * 4),
	                            shape: [K as NSNumber, N as NSNumber], dataType: .float32)
	let results = graph.run(with: queue, feeds: [ta: da, tb: db], targetTensors: [relu],
	                        targetOperations: nil)
	var out = [Float](repeating: -7, count: M * N)
	results[relu]!.mpsndarray().readBytes(&out, strideBytes: nil)
	var worst: Float = 0
	for i in 0..<M * N { worst = max(worst, abs(out[i] - max(reference[i], 0))) }
	report("graph matmul+relu", worst, 1e-3, t)
}

func coreImage() {
	let t = Date()
	let rect = CGRect(x: 0, y: 0, width: 256, height: 192)
	let checker = CIFilter(name: "CICheckerboardGenerator", parameters: [
		"inputColor0": CIColor(red: 0.9, green: 0.2, blue: 0.1),
		"inputColor1": CIColor(red: 0.1, green: 0.3, blue: 0.8),
		"inputWidth": 16,
		"inputCenter": CIVector(x: 0, y: 0),
	])!.outputImage!
	let image = checker.applyingGaussianBlur(sigma: 3)
		.applyingFilter("CIColorControls", parameters: [
			kCIInputSaturationKey: 0.6, kCIInputBrightnessKey: 0.05, kCIInputContrastKey: 1.3,
		])
		.applyingFilter("CIVignette", parameters: [kCIInputIntensityKey: 0.8, kCIInputRadiusKey: 2])
		.cropped(to: rect)
	let options: [CIContextOption: Any] = [.workingColorSpace: NSNull(), .outputColorSpace: NSNull()]
	let gpu = CIContext(mtlDevice: device, options: options)
	var softwareOptions = options
	softwareOptions[.useSoftwareRenderer] = true
	let cpu = CIContext(options: softwareOptions)
	let count = Int(rect.width * rect.height) * 4
	var g = [UInt8](repeating: 0, count: count), c = [UInt8](repeating: 0, count: count)
	gpu.render(image, toBitmap: &g, rowBytes: Int(rect.width) * 4, bounds: rect, format: .RGBA8,
	           colorSpace: nil)
	cpu.render(image, toBitmap: &c, rowBytes: Int(rect.width) * 4, bounds: rect, format: .RGBA8,
	           colorSpace: nil)
	var worst = 0, over = 0, sum = 0
	for i in 0..<count {
		let d = abs(Int(g[i]) - Int(c[i]))
		worst = max(worst, d)
		if d > 2 { over += 1 }
		sum += Int(g[i])
	}
	report("core-image blur+colorcontrols+vignette vs software", Float(worst), 3, t,
	       "(\(over) of \(count) channels differ by more than 2; gpu mean \(sum / count))")
}

let all = ["mps-matmul", "mps-blur", "graph", "core-image"]
let asked = CommandLine.arguments.count > 1 ? Array(CommandLine.arguments.dropFirst()) : all
for name in asked {
	switch name {
	case "mps-matmul": mpsMatmul()
	case "mps-blur": mpsBlur()
	case "graph": graphMatmul()
	case "core-image": coreImage()
	default: print("不认识的情形 \(name)；可用：\(all.joined(separator: " "))")
	}
}
