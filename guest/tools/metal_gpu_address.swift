// Metal 3 的 gpuAddress 是否在 Reims 设备上成立：把各类缓冲的 gpuAddress 写进参数缓冲，compute 经这个指针读，
// 结果对即宿主把对象放在了客体以为的地址（或替它改写了指针）。
// 用法（客体）：swiftc -O metal_gpu_address.swift -o metal_gpu_address && ./metal_gpu_address [情形…]
// 情形：private heap-private managed encoder-private nocopy shared shared-offset shared-large encoder-shared；
// 缺省全部，按此顺序（encoder-* 的参数缓冲由 MTLArgumentEncoder 写）。另有 probe（只列各类对象的 gpuAddress，
// 不跑 GPU）、where 与 slab-sources（几个或成批的缓冲，按 contents 所在的映射看落在 pages 源还是区域 slab，不跑
// GPU；slab-sources 可设 HOLD=秒数 拿着缓冲停一会儿，好用 vmmap 看）和 heap-shared（Shared 堆：本设备上 Metal 断言
// "Shared storage mode disallowed"，不在缺省里）。
// 指针不成立时 GPU 读到的是别处（多半是 0 或缺页），宿主设备可能因此丢失：先跑不带风险的情形。
import Foundation
import Metal

guard let device = MTLCreateSystemDefaultDevice() else {
	print("没有 Metal 设备")
	exit(1)
}
print("device \(device.name) argumentBuffersSupport tier \(device.argumentBuffersSupport.rawValue + 1)")

let source = """
#include <metal_stdlib>
using namespace metal;
struct Args { device const float *src; };
kernel void k(constant Args &args [[buffer(0)]], device float *out [[buffer(1)]],
              uint i [[thread_position_in_grid]]) { out[i] = args.src[i] * 2.0f + 1.0f; }
"""
let n = 4096
let bytes = n * 4
let pipeline = try device.makeComputePipelineState(
	function: try device.makeLibrary(source: source, options: nil).makeFunction(name: "k")!)
let queue = device.makeCommandQueue()!

func fill(_ p: UnsafeMutableRawPointer) {
	let f = p.bindMemory(to: Float.self, capacity: n)
	for i in 0..<n { f[i] = Float(i) }
}

/// 经 blit 从 Shared 暂存缓冲填 `dst`（Private、堆里的缓冲）。
func blitFill(_ dst: MTLBuffer, offset: Int = 0) {
	let staging = device.makeBuffer(length: bytes, options: .storageModeShared)!
	fill(staging.contents())
	let cb = queue.makeCommandBuffer()!
	let b = cb.makeBlitCommandEncoder()!
	b.copy(from: staging, sourceOffset: 0, to: dst, destinationOffset: offset, size: bytes)
	b.endEncoding()
	cb.commit()
	cb.waitUntilCompleted()
}

// 同一个读法，参数缓冲由 MTLArgumentEncoder 写（tier 2：编码器把缓冲的 GPU 地址写进参数缓冲）。
let encodedSource = """
#include <metal_stdlib>
using namespace metal;
struct Args { device const float *src [[id(0)]]; };
kernel void k2(device const Args &args [[buffer(0)]], device float *out [[buffer(1)]],
               uint i [[thread_position_in_grid]]) { out[i] = args.src[i] * 2.0f + 1.0f; }
"""
let encodedFunction = try device.makeLibrary(source: encodedSource, options: nil).makeFunction(name: "k2")!
let encodedPipeline = try device.makeComputePipelineState(function: encodedFunction)

/// 读 `src` 的 gpuAddress + `offset` 处的 n 个 float，答错的个数；`encoded` 时参数缓冲由 MTLArgumentEncoder 写。
func check(_ name: String, _ src: MTLBuffer, offset: Int = 0, heaps: [MTLHeap] = [], encoded: Bool = false) -> Bool {
	let args: MTLBuffer
	if encoded {
		let encoder = encodedFunction.makeArgumentEncoder(bufferIndex: 0)
		args = device.makeBuffer(length: max(encoder.encodedLength, 16), options: .storageModeShared)!
		encoder.setArgumentBuffer(args, offset: 0)
		encoder.setBuffer(src, offset: offset, index: 0)
		print(String(format: "  编码器写下的地址 0x%llx（缓冲 gpuAddress 0x%llx）", args.contents().load(as: UInt64.self), src.gpuAddress))
	} else {
		args = device.makeBuffer(length: 16, options: .storageModeShared)!
		args.contents().storeBytes(of: src.gpuAddress + UInt64(offset), as: UInt64.self)
	}
	let out = device.makeBuffer(length: bytes, options: .storageModeShared)!
	memset(out.contents(), 0xff, bytes)
	let cb = queue.makeCommandBuffer()!
	let e = cb.makeComputeCommandEncoder()!
	e.setComputePipelineState(encoded ? encodedPipeline : pipeline)
	e.setBuffer(args, offset: 0, index: 0)
	e.setBuffer(out, offset: 0, index: 1)
	e.useResource(src, usage: .read)
	for h in heaps { e.useHeap(h) }
	e.dispatchThreads(MTLSize(width: n, height: 1, depth: 1), threadsPerThreadgroup: MTLSize(width: 64, height: 1, depth: 1))
	e.endEncoding()
	cb.commit()
	cb.waitUntilCompleted()
	let o = out.contents().bindMemory(to: Float.self, capacity: n)
	let wrong = (0..<n).filter { o[$0] != Float($0) * 2 + 1 }.count
	print(String(format: "%-13@ gpuAddress 0x%llx status %d wrong %d of %d (out[0..2] %g %g %g)%@", name, src.gpuAddress,
	             cb.status.rawValue, wrong, n, o[0], o[1], o[2],
	             cb.error.map { " error: \($0.localizedDescription)" } ?? ""))
	return cb.status == .completed && wrong == 0
}

/// `p` 所在的虚拟内存区：大小与 user_tag。设备区域是 1 GiB 的只读映射，进程拿到的区域块在其中各占一段可写映射（大小同块，
/// 如区域 slab 的 128 KiB、3 MiB）；kext 的分块页一段 64 KiB（都是 IOKit 的 tag 21）。
func mapping(_ p: UnsafeMutableRawPointer) -> String {
	var address = mach_vm_address_t(UInt(bitPattern: p))
	var size: mach_vm_size_t = 0
	var depth: natural_t = 0
	var info = vm_region_submap_info_data_64_t()
	var count = mach_msg_type_number_t(
		MemoryLayout<vm_region_submap_info_data_64_t>.size / MemoryLayout<natural_t>.size)
	let kr = withUnsafeMutablePointer(to: &info) {
		$0.withMemoryRebound(to: Int32.self, capacity: Int(count)) {
			mach_vm_region_recurse(mach_task_self_, &address, &size, &depth, $0, &count)
		}
	}
	let at = UInt64(UInt(bitPattern: p))
	if kr != KERN_SUCCESS || at < address || at >= address + size { return "无映射" }
	return String(format: "%llu KiB 映射 tag %u", size >> 10, info.user_tag)
}

func run(_ name: String) -> Bool {
	switch name {
	case "shared":
		let b = device.makeBuffer(length: bytes, options: .storageModeShared)!
		fill(b.contents())
		return check(name, b)
	case "encoder-private":
		let b = device.makeBuffer(length: bytes, options: .storageModePrivate)!
		blitFill(b)
		return check(name, b, encoded: true)
	case "encoder-shared":
		let b = device.makeBuffer(length: bytes, options: .storageModeShared)!
		fill(b.contents())
		return check(name, b, encoded: true)
	case "probe":
		// 不跑 GPU，只看各类对象的 gpuAddress：≥ 2^46（RGFX_CONTEXT_VA_BASE）是客体自己挑的地址，宿主只在它认识的
		// block 里兑现（Private block、Shared pool），别处的对象 GPU 经这个地址读写就缺页。
		// 对象都留到最后才放：放掉的地址会被后来的对象再用，列出来的就不是各自的了。
		let base: UInt64 = 1 << 46
		var kept: [AnyObject] = []
		func show(_ what: String, _ b: MTLBuffer) {
			kept.append(b)
			print(String(format: "  %-30@ 0x%llx %@", what, b.gpuAddress, b.gpuAddress >= base ? "客体挑的" : "宿主的"))
		}
		show("Shared 4 KiB", device.makeBuffer(length: 4096, options: .storageModeShared)!)
		show("Shared 1 MiB", device.makeBuffer(length: 1 << 20, options: .storageModeShared)!)
		show("Shared 64 MiB", device.makeBuffer(length: 64 << 20, options: .storageModeShared)!)
		show("Shared write-combined 64 KiB",
		     device.makeBuffer(length: 64 << 10, options: [.storageModeShared, .cpuCacheModeWriteCombined])!)
		show("Managed 64 KiB", device.makeBuffer(length: 64 << 10, options: .storageModeManaged)!)
		show("Private 64 KiB", device.makeBuffer(length: 64 << 10, options: .storageModePrivate)!)
		// 只建 Private 堆：Shared 堆在本设备上触发 Metal 的断言（见文件头）。
		let d = MTLHeapDescriptor()
		d.size = 4 << 20
		d.storageMode = .private
		let heap = device.makeHeap(descriptor: d)!
		kept.append(heap)
		show("Private 堆里 64 KiB", heap.makeBuffer(length: 64 << 10, options: .storageModePrivate)!)
		var p: UnsafeMutableRawPointer?
		posix_memalign(&p, Int(getpagesize()), 1 << 20)
		show("no-copy 1 MiB", device.makeBuffer(bytesNoCopy: p!, length: 1 << 20, options: .storageModeShared, deallocator: nil)!)
		withExtendedLifetime(kept) {}
		return true
	case "where":
		// 不跑 GPU：几个 Shared 缓冲的 contents 落在哪个映射里（区域 slab 在设备区域的大映射里，pages 源在 64 KiB 分块里）。
		var kept: [MTLBuffer] = []
		for length in [4 << 10, 64 << 10, 3 << 20] {
			let b = device.makeBuffer(length: length, options: .storageModeShared)!
			kept.append(b)
			print(String(format: "  Shared %8d：%@，gpuAddress 0x%llx", length, mapping(b.contents()), b.gpuAddress))
		}
		withExtendedLifetime(kept) {}
		return true
	case "slab-sources":
		// 不跑 GPU：成批建 Shared / Managed 缓冲，按 contents 所在的虚拟内存区数各落在哪个源（mapping）：区域 slab
		// （pages 源拒绝时的退路）的缓冲在区域块里，pages 源的在进程自己的页或 kext 的分块里。区域 slab 的堆原先在客体挑的
		// 地址上、宿主不保留，GPU 经 gpuAddress 读就缺页；reims-vgpu c4c755ae4 起和 pages 的一样问宿主。每批都留到最后才放，
		// 类 slab 才会一路长大。
		var kept: [MTLBuffer] = []
		func batch(_ what: String, count: Int, length: Int, options: MTLResourceOptions) {
			var places: [String: Int] = [:]
			var nilCount = 0
			for _ in 0..<count {
				guard let b = device.makeBuffer(length: length, options: options) else {
					nilCount += 1
					continue
				}
				kept.append(b)
				places[mapping(b.contents()), default: 0] += 1
				_ = b.gpuAddress
			}
			let line = places.sorted { $0.value > $1.value }.prefix(4).map { "\($0.key) ×\($0.value)" }
			print(String(format: "  %-20@ %5d 个，nil %d：%@", what, count, nilCount, line.joined(separator: "；")))
		}
		batch("Shared 4 KiB", count: 4096, length: 4 << 10, options: .storageModeShared)
		batch("Shared 64 KiB", count: 2048, length: 64 << 10, options: .storageModeShared)
		batch("Shared 768 KiB", count: 256, length: 768 << 10, options: .storageModeShared)
		batch("Shared 3 MiB", count: 32, length: 3 << 20, options: .storageModeShared)
		batch("Shared 24 MiB", count: 4, length: 24 << 20, options: .storageModeShared)
		batch("Shared WC 256 KiB", count: 256, length: 256 << 10,
		      options: [.storageModeShared, .cpuCacheModeWriteCombined])
		batch("Managed 64 KiB", count: 512, length: 64 << 10, options: .storageModeManaged)
		batch("Managed 5 MiB", count: 8, length: 5 << 20, options: .storageModeManaged)
		let total = kept.reduce(0) { $0 + $1.length }
		print(String(format: "  共 %d 个缓冲，%.1f MiB", kept.count, Double(total) / 1048576))
		// HOLD=秒数：拿着这些缓冲停一会儿，好用 vmmap 看进程的映射。
		if let hold = ProcessInfo.processInfo.environment["HOLD"].flatMap(UInt32.init) {
			fflush(stdout)
			sleep(hold)
		}
		withExtendedLifetime(kept) {}
		return true
	case "shared-large":
		// 大于 2 MiB 的 Shared 缓冲不进 slab 的堆，单独建在 pages block 上；读它靠后的一段。
		let length = 3 << 20
		let offset = length - bytes - 4096
		let b = device.makeBuffer(length: length, options: .storageModeShared)!
		fill(b.contents() + offset)
		return check(name, b, offset: offset)
	case "shared-offset":
		let b = device.makeBuffer(length: bytes + 256, options: .storageModeShared)!
		fill(b.contents() + 256)
		return check(name, b, offset: 256)
	case "private":
		let b = device.makeBuffer(length: bytes, options: .storageModePrivate)!
		blitFill(b)
		return check(name, b)
	case "managed":
		let b = device.makeBuffer(length: bytes, options: .storageModeManaged)!
		fill(b.contents())
		b.didModifyRange(0..<bytes)
		return check(name, b)
	case "heap-private", "heap-shared":
		let d = MTLHeapDescriptor()
		d.size = 1 << 20
		d.storageMode = name == "heap-private" ? .private : .shared
		guard let heap = device.makeHeap(descriptor: d) else {
			print("\(name): makeHeap 失败")
			return false
		}
		// 先占一块，测的缓冲不在堆首。
		let pad = heap.makeBuffer(length: 64 << 10, options: d.storageMode == .private ? .storageModePrivate : .storageModeShared)!
		let b = heap.makeBuffer(length: bytes, options: d.storageMode == .private ? .storageModePrivate : .storageModeShared)!
		if d.storageMode == .private { blitFill(b) } else { fill(b.contents()) }
		print(String(format: "  堆首的占位缓冲 gpuAddress 0x%llx", pad.gpuAddress))
		return check(name, b, heaps: [heap])
	case "nocopy":
		let page = Int(getpagesize())
		let length = (bytes + page - 1) / page * page
		var p: UnsafeMutableRawPointer?
		posix_memalign(&p, page, length)
		fill(p!)
		let b = device.makeBuffer(bytesNoCopy: p!, length: length, options: .storageModeShared, deallocator: nil)!
		return check(name, b)
	default:
		print("未知情形 \(name)")
		return false
	}
}

let all = ["private", "heap-private", "managed", "encoder-private", "nocopy", "shared", "shared-offset", "shared-large",
           "encoder-shared"]
let names = CommandLine.arguments.count > 1 ? Array(CommandLine.arguments.dropFirst()) : all
var ok = true
for name in names { ok = run(name) && ok }
exit(ok ? 0 : 1)
