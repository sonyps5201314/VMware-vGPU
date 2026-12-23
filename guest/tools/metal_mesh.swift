// metal_mesh: 默认 Metal 设备上的 mesh 绘制是否按 Metal 的网格画。在 8x8 的 R32Uint 目标上画两次，
// 每个 mesh 线程组只画一个盖住一个像素中心的三角形，像素值记下它读到的内建量：
// - 没有 object 函数，8x4 个 mesh 线程组：线程组 (x, y) 盖像素 (x, y)，值是 1 + x + 16y + 网格宽 << 8 + 网格高 << 12；
// - 有 object 函数，4 个 object 线程组：第 i 个在 payload 里记 i，发 i + 1 个 mesh 线程组；mesh 线程组 j
//   盖像素 (j, 4 + i)，值是 0x10000 + i + 16j + mesh 网格宽 << 8。
// 打印目标的 8 行和错的像素数，全对退出 0。
//
//   swiftc -O metal_mesh.swift -o metal_mesh && ./metal_mesh
import Foundation
import Metal

guard let device = MTLCreateSystemDefaultDevice(), let queue = device.makeCommandQueue() else {
	print("no Metal device")
	exit(1)
}
print("device \(device.name), metal3 \(device.supportsFamily(.metal3))")

let source = """
#include <metal_stdlib>
using namespace metal;

struct V { float4 position [[position]]; };
struct P { uint value [[flat]]; };
using M = metal::mesh<V, P, 3, 1, topology::triangle>;

// One triangle over the centre of pixel (x, y) of the 8x8 target (row 0 at the top), and no other
// pixel's centre, carrying `value`.
static void cover(M out, uint x, uint y, uint value) {
    float q = 0.0625;
    float2 c = float2((float(x) + 0.5) / 4.0 - 1.0, 1.0 - (float(y) + 0.5) / 4.0);
    V v;
    v.position = float4(c.x - q, c.y - q, 0.5, 1.0);
    out.set_vertex(0, v);
    v.position = float4(c.x + 3.0 * q, c.y - q, 0.5, 1.0);
    out.set_vertex(1, v);
    v.position = float4(c.x - q, c.y + 3.0 * q, 0.5, 1.0);
    out.set_vertex(2, v);
    out.set_index(0, 0);
    out.set_index(1, 1);
    out.set_index(2, 2);
    P p;
    p.value = value;
    out.set_primitive(0, p);
    out.set_primitive_count(1);
}

[[mesh]] void grid_mesh(M out, uint tid [[thread_index_in_threadgroup]],
                        uint3 group [[threadgroup_position_in_grid]],
                        uint3 groups [[threadgroups_per_grid]]) {
    if (tid == 0) {
        cover(out, group.x, group.y, 1 + group.x + (group.y << 4) + (groups.x << 8) + (groups.y << 12));
    }
}

struct Payload { uint object; };

[[object]] void launch(object_data Payload &payload [[payload]], mesh_grid_properties grid,
                       uint tid [[thread_index_in_threadgroup]],
                       uint3 group [[threadgroup_position_in_grid]]) {
    if (tid == 0) {
        payload.object = group.x;
        grid.set_threadgroups_per_grid(uint3(group.x + 1, 1, 1));
    }
}

[[mesh]] void launched_mesh(M out, const object_data Payload &payload [[payload]],
                            uint tid [[thread_index_in_threadgroup]],
                            uint3 group [[threadgroup_position_in_grid]],
                            uint3 groups [[threadgroups_per_grid]]) {
    if (tid == 0) {
        cover(out, group.x, 4 + payload.object,
              0x10000 + payload.object + (group.x << 4) + (groups.x << 8));
    }
}

struct In { V v; P p; };
fragment uint4 shade(In in [[stage_in]]) { return uint4(in.p.value, 0, 0, 0); }
"""

let library: MTLLibrary
do {
	library = try device.makeLibrary(source: source, options: nil)
} catch {
	print("library: \(error)")
	exit(1)
}

func state(object: String?, mesh: String) -> MTLRenderPipelineState {
	let d = MTLMeshRenderPipelineDescriptor()
	if let object { d.objectFunction = library.makeFunction(name: object) }
	d.meshFunction = library.makeFunction(name: mesh)
	d.fragmentFunction = library.makeFunction(name: "shade")
	d.colorAttachments[0].pixelFormat = .r32Uint
	do {
		return try device.makeRenderPipelineState(descriptor: d, options: []).0
	} catch {
		print("state \(object ?? "-")/\(mesh): \(error)")
		exit(1)
	}
}
let gridState = state(object: nil, mesh: "grid_mesh")
let objectState = state(object: "launch", mesh: "launched_mesh")

let td = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .r32Uint, width: 8, height: 8, mipmapped: false)
td.usage = .renderTarget
td.storageMode = .private
let target = device.makeTexture(descriptor: td)!
let readback = device.makeBuffer(length: 8 * 8 * 4, options: .storageModeShared)!

let rp = MTLRenderPassDescriptor()
rp.colorAttachments[0].texture = target
rp.colorAttachments[0].loadAction = .clear
rp.colorAttachments[0].clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 0)
rp.colorAttachments[0].storeAction = .store
let cb = queue.makeCommandBuffer()!
let e = cb.makeRenderCommandEncoder(descriptor: rp)!
let one = MTLSize(width: 1, height: 1, depth: 1)
let four = MTLSize(width: 4, height: 1, depth: 1)
e.setRenderPipelineState(gridState)
e.drawMeshThreadgroups(MTLSize(width: 8, height: 4, depth: 1), threadsPerObjectThreadgroup: one,
                       threadsPerMeshThreadgroup: four)
e.setRenderPipelineState(objectState)
e.drawMeshThreadgroups(MTLSize(width: 4, height: 1, depth: 1), threadsPerObjectThreadgroup: one,
                       threadsPerMeshThreadgroup: four)
e.endEncoding()
let b = cb.makeBlitCommandEncoder()!
b.copy(from: target, sourceSlice: 0, sourceLevel: 0, sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0),
       sourceSize: MTLSize(width: 8, height: 8, depth: 1), to: readback, destinationOffset: 0,
       destinationBytesPerRow: 32, destinationBytesPerImage: 256)
b.endEncoding()
cb.commit()
cb.waitUntilCompleted()
if cb.status != .completed {
	print("status \(cb.status.rawValue) \(String(describing: cb.error))")
	exit(1)
}

let got = readback.contents().bindMemory(to: UInt32.self, capacity: 64)
var wrong = 0
for y in 0..<8 {
	var row: [String] = []
	for x in 0..<8 {
		var want: UInt32 = 0
		if y < 4 {
			want = UInt32(1 + x + (y << 4) + (8 << 8) + (4 << 12))
		} else if x <= y - 4 {
			let i = y - 4
			want = UInt32(0x10000 + i + (x << 4) + ((i + 1) << 8))
		}
		let have = got[y * 8 + x]
		if have != want { wrong += 1 }
		row.append(String(format: have == want ? "%05x" : "%05x!", have))
	}
	print("row \(y): " + row.joined(separator: " "))
}
print("mesh: status \(cb.status.rawValue), \(wrong) of 64 pixels wrong")
exit(wrong == 0 ? 0 : 1)
