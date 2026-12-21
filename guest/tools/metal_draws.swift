// metal_draws: how long the system's default Metal device takes for a frame of many small draws,
// with the vertex data in a shared buffer (guest RAM) and in a private one, and with per-draw
// uniforms from setVertexBytes. Each frame is one command buffer rendering `draws` draws of
// `vertices` vertices each (the same mesh every draw, as a scene of many alike objects does) into a
// 1024x1024 target; then `draws` textured quads of about 32x32 pixels sampling a managed texture
// and a private one. Prints the mean and best frame time (commit to completion) per case.
//
//   swiftc -O metal_draws.swift -o metal_draws && ./metal_draws [draws] [vertices] [frames]
import Foundation
import Metal

let args = CommandLine.arguments
let draws = args.count > 1 ? Int(args[1]) ?? 20000 : 20000
let vertices = args.count > 2 ? Int(args[2]) ?? 1500 : 1500
let frames = args.count > 3 ? Int(args[3]) ?? 20 : 20

guard let device = MTLCreateSystemDefaultDevice(), let queue = device.makeCommandQueue() else {
    print("no Metal device")
    exit(1)
}
print("device \(device.name), unified memory \(device.hasUnifiedMemory), draws \(draws), vertices \(vertices)")

let source = """
#include <metal_stdlib>
using namespace metal;
struct VOut { float4 pos [[position]]; float4 color; };
struct U { float4 offset; float4 color; };
vertex VOut vs(uint vid [[vertex_id]], const device float4 *verts [[buffer(0)]], constant U &u [[buffer(1)]]) {
    VOut o;
    o.pos = float4(verts[vid].xy * 0.002 + u.offset.xy, 0, 1);
    o.color = u.color;
    return o;
}
fragment float4 fs(VOut in [[stage_in]]) { return in.color; }
"""
let library = try! device.makeLibrary(source: source, options: nil)
let pd = MTLRenderPipelineDescriptor()
pd.vertexFunction = library.makeFunction(name: "vs")
pd.fragmentFunction = library.makeFunction(name: "fs")
pd.colorAttachments[0].pixelFormat = .bgra8Unorm
let pipeline = try! device.makeRenderPipelineState(descriptor: pd)

let td = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: 1024, height: 1024, mipmapped: false)
td.usage = .renderTarget
td.storageMode = .private
let target = device.makeTexture(descriptor: td)!

// A ring of small triangles: every vertex is touched, few pixels drawn.
let length = vertices * MemoryLayout<SIMD4<Float>>.stride
let shared = device.makeBuffer(length: length, options: .storageModeShared)!
let v = shared.contents().bindMemory(to: SIMD4<Float>.self, capacity: vertices)
for i in 0..<vertices {
    let a = Float(i / 3) * 0.37 + Float(i % 3) * 2.1
    v[i] = SIMD4(cos(a), sin(a), 0, 1)
}
let privateBuffer = device.makeBuffer(length: length, options: .storageModePrivate)!
do {
    let cb = queue.makeCommandBuffer()!
    let e = cb.makeBlitCommandEncoder()!
    e.copy(from: shared, sourceOffset: 0, to: privateBuffer, destinationOffset: 0, size: length)
    e.endEncoding()
    cb.commit()
    cb.waitUntilCompleted()
}

struct U { var offset: SIMD4<Float>; var color: SIMD4<Float> }

func frame(_ buffer: MTLBuffer, _ vertexCount: Int) -> UInt64 {
    let rp = MTLRenderPassDescriptor()
    rp.colorAttachments[0].texture = target
    rp.colorAttachments[0].loadAction = .clear
    rp.colorAttachments[0].storeAction = .store
    let cb = queue.makeCommandBuffer()!
    let e = cb.makeRenderCommandEncoder(descriptor: rp)!
    e.setRenderPipelineState(pipeline)
    e.setVertexBuffer(buffer, offset: 0, index: 0)
    for d in 0..<draws {
        let f = Float(d)
        var u = U(offset: SIMD4(sin(f * 0.013) * 0.9, cos(f * 0.007) * 0.9, 0, 0),
                  color: SIMD4(f.truncatingRemainder(dividingBy: 7) / 7, 0.5, 0.5, 1))
        e.setVertexBytes(&u, length: MemoryLayout<U>.stride, index: 1)
        e.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: vertexCount)
    }
    e.endEncoding()
    let t0 = DispatchTime.now().uptimeNanoseconds
    cb.commit()
    cb.waitUntilCompleted()
    let t1 = DispatchTime.now().uptimeNanoseconds
    if cb.status != .completed {
        print("status \(cb.status.rawValue) \(String(describing: cb.error))")
        exit(1)
    }
    return t1 - t0
}

func run(_ name: String, _ buffer: MTLBuffer, _ vertexCount: Int) {
    _ = frame(buffer, vertexCount)
    var t: [UInt64] = []
    for _ in 0..<frames { t.append(frame(buffer, vertexCount)) }
    let mean = Double(t.reduce(0, +)) / Double(t.count) / 1e6
    let best = Double(t.min()!) / 1e6
    print(String(format: "%@: mean %.2f ms, best %.2f ms, %.2f us a draw", name, mean, best, best * 1000 / Double(draws)))
}

run("shared, \(vertices) vertices", shared, vertices)
run("private, \(vertices) vertices", privateBuffer, vertices)
run("shared, 3 vertices", shared, 3)
run("private, 3 vertices", privateBuffer, 3)

// Textured quads of about 32x32 pixels, each sampling a 1024x1024 texture somewhere else: the
// texture managed (its pages the guest's) and private.
let textured = """
#include <metal_stdlib>
using namespace metal;
struct VOut { float4 pos [[position]]; float2 uv; };
struct U { float4 offset; float4 color; };
vertex VOut tvs(uint vid [[vertex_id]], constant U &u [[buffer(1)]]) {
    const float2 corner[6] = { {0, 0}, {1, 0}, {0, 1}, {1, 0}, {1, 1}, {0, 1} };
    VOut o;
    o.pos = float4(corner[vid] * 0.0625 + u.offset.xy, 0, 1);
    o.uv = corner[vid] * 0.03125 + u.color.xy;
    return o;
}
fragment float4 tfs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {
    constexpr sampler s(filter::linear, address::repeat);
    return t.sample(s, in.uv);
}
"""
let tl = try! device.makeLibrary(source: textured, options: nil)
pd.vertexFunction = tl.makeFunction(name: "tvs")
pd.fragmentFunction = tl.makeFunction(name: "tfs")
let tpipeline = try! device.makeRenderPipelineState(descriptor: pd)

func texture(_ mode: MTLStorageMode) -> MTLTexture {
    let d = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm, width: 1024, height: 1024, mipmapped: false)
    d.usage = .shaderRead
    d.storageMode = mode
    return device.makeTexture(descriptor: d)!
}
let managedTexture = texture(.managed)
var pixels = [UInt32](repeating: 0, count: 1024 * 1024)
for i in pixels.indices { pixels[i] = UInt32(truncatingIfNeeded: i &* 2654435761) | 0xff00_0000 }
managedTexture.replace(region: MTLRegionMake2D(0, 0, 1024, 1024), mipmapLevel: 0, withBytes: pixels, bytesPerRow: 4096)
let privateTexture = texture(.private)
do {
    let cb = queue.makeCommandBuffer()!
    let e = cb.makeBlitCommandEncoder()!
    e.copy(from: managedTexture, to: privateTexture)
    e.endEncoding()
    cb.commit()
    cb.waitUntilCompleted()
}

func texturedFrame(_ t: MTLTexture) -> UInt64 {
    let rp = MTLRenderPassDescriptor()
    rp.colorAttachments[0].texture = target
    rp.colorAttachments[0].loadAction = .clear
    rp.colorAttachments[0].storeAction = .store
    let cb = queue.makeCommandBuffer()!
    let e = cb.makeRenderCommandEncoder(descriptor: rp)!
    e.setRenderPipelineState(tpipeline)
    e.setFragmentTexture(t, index: 0)
    for d in 0..<draws {
        let f = Float(d)
        var u = U(offset: SIMD4(sin(f * 0.013) * 0.9, cos(f * 0.007) * 0.9, 0, 0),
                  color: SIMD4(f * 0.0173, f * 0.0091, 0, 0))
        e.setVertexBytes(&u, length: MemoryLayout<U>.stride, index: 1)
        e.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6)
    }
    e.endEncoding()
    let t0 = DispatchTime.now().uptimeNanoseconds
    cb.commit()
    cb.waitUntilCompleted()
    let t1 = DispatchTime.now().uptimeNanoseconds
    if cb.status != .completed {
        print("status \(cb.status.rawValue) \(String(describing: cb.error))")
        exit(1)
    }
    return t1 - t0
}

for (name, t) in [("managed texture", managedTexture), ("private texture", privateTexture)] {
    _ = texturedFrame(t)
    var s: [UInt64] = []
    for _ in 0..<frames { s.append(texturedFrame(t)) }
    let mean = Double(s.reduce(0, +)) / Double(s.count) / 1e6
    let best = Double(s.min()!) / 1e6
    print(String(format: "%@, 32x32 quads: mean %.2f ms, best %.2f ms", name, mean, best))
}
