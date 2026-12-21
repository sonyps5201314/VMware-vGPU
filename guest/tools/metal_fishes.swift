// metal_fishes: which part of a draw like a WebGL scene's of many small meshes costs the GPU most.
// Each frame is one command buffer of `draws` indexed draws of a 138-vertex, 46-triangle mesh (a
// small fish's) with five vertex attributes, depth tested, its fragments sampling a texture, and
// per-draw uniforms from setVertexBytes, its vertex streams and uint16 indices shared buffers (the
// guest's RAM): the base case; each other case changes one thing. Prints each case's GPU time a frame (the command buffer's GPUEndTime less its GPUStartTime) and a draw,
// and the pixels its frame drew, which every case should agree on.
//
//   swiftc -O metal_fishes.swift -o metal_fishes && ./metal_fishes [draws] [frames]
import Foundation
import Metal

let args = CommandLine.arguments
let draws = args.count > 1 ? Int(args[1]) ?? 20000 : 20000
let frames = args.count > 2 ? Int(args[2]) ?? 20 : 20

guard let device = MTLCreateSystemDefaultDevice(), let queue = device.makeCommandQueue() else {
    print("no Metal device")
    exit(1)
}
print("device \(device.name), draws \(draws)")

let source = """
#include <metal_stdlib>
using namespace metal;
struct In {
    float3 position [[attribute(0)]];
    float3 normal [[attribute(1)]];
    float2 uv [[attribute(2)]];
    float3 tangent [[attribute(3)]];
    float3 binormal [[attribute(4)]];
};
struct VOut { float4 pos [[position]]; float2 uv; float3 n; };
struct U { float4 offset; float4 color; };
vertex VOut vs(In in [[stage_in]], constant U &u [[buffer(5)]]) {
    VOut o;
    o.pos = float4(in.position.xy * 0.01 + u.offset.xy, 0.5 + in.position.z * 0.001, 1);
    o.uv = in.uv;
    o.n = in.normal + in.tangent * 0.1 + in.binormal * 0.1;
    return o;
}
struct P { float3 pos [[attribute(0)]]; };
vertex VOut vsPull(uint vid [[vertex_id]], const device float *p [[buffer(0)]], const device float *n [[buffer(1)]],
                   const device float *t [[buffer(2)]], constant U &u [[buffer(5)]]) {
    VOut o;
    o.pos = float4(float2(p[vid * 3], p[vid * 3 + 1]) * 0.01 + u.offset.xy, 0.5 + p[vid * 3 + 2] * 0.001, 1);
    o.uv = float2(t[vid * 2], t[vid * 2 + 1]);
    o.n = float3(n[vid * 3], n[vid * 3 + 1], n[vid * 3 + 2]);
    return o;
}
fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {
    constexpr sampler s(filter::linear, address::repeat);
    return t.sample(s, in.uv) * float4(normalize(in.n) * 0.5 + 0.5, 1);
}
fragment float4 fsPlain(VOut in [[stage_in]]) { return float4(normalize(in.n) * 0.5 + 0.5, 1); }
"""
let library = try! device.makeLibrary(source: source, options: nil)

// The mesh: 138 vertices on a small ring, 46 triangles indexed with uint16.
let vertexCount = 138
var position = [Float](), normal = [Float](), uv = [Float](), tangent = [Float](), binormal = [Float]()
for i in 0..<vertexCount {
    let a = Float(i) * 0.7
    position += [cos(a), sin(a), Float(i % 7)]
    normal += [0, 0, 1]
    uv += [Float(i % 12) / 12, Float(i / 12) / 12]
    tangent += [1, 0, 0]
    binormal += [0, 1, 0]
}
let indices: [UInt16] = (0..<UInt16(vertexCount)).map { $0 }
func buffer<T>(_ a: [T]) -> MTLBuffer {
    a.withUnsafeBytes { device.makeBuffer(bytes: $0.baseAddress!, length: $0.count, options: .storageModeShared)! }
}
let sharedStreams = [buffer(position), buffer(normal), buffer(uv), buffer(tangent), buffer(binormal)]
let indexBuffer = buffer(indices)
func copies(_ mode: MTLResourceOptions) -> [MTLBuffer] {
    let made = sharedStreams.map { device.makeBuffer(length: $0.length, options: mode)! }
    let cb = queue.makeCommandBuffer()!
    let e = cb.makeBlitCommandEncoder()!
    for (from, to) in zip(sharedStreams, made) { e.copy(from: from, sourceOffset: 0, to: to, destinationOffset: 0, size: from.length) }
    e.endEncoding()
    cb.commit()
    cb.waitUntilCompleted()
    return made
}
let privateStreams = copies(.storageModePrivate)
let privateIndices: MTLBuffer = {
    let b = device.makeBuffer(length: indexBuffer.length, options: .storageModePrivate)!
    let cb = queue.makeCommandBuffer()!
    let e = cb.makeBlitCommandEncoder()!
    e.copy(from: indexBuffer, sourceOffset: 0, to: b, destinationOffset: 0, size: indexBuffer.length)
    e.endEncoding()
    cb.commit()
    cb.waitUntilCompleted()
    return b
}()
let managedStreams: [MTLBuffer] = sharedStreams.map { s in
    let b = device.makeBuffer(length: s.length, options: .storageModeManaged)!
    b.contents().copyMemory(from: s.contents(), byteCount: s.length)
    b.didModifyRange(0..<s.length)
    return b
}

let vd = MTLVertexDescriptor()
for (i, (format, stride)) in [(MTLVertexFormat.float3, 12), (.float3, 12), (.float2, 8), (.float3, 12), (.float3, 12)]
    .enumerated()
{
    vd.attributes[i].format = format
    vd.attributes[i].bufferIndex = i
    vd.attributes[i].offset = 0
    vd.layouts[i].stride = stride
}

func pipeline(vertex: String, fragment: String, depth: Bool, descriptor: Bool) -> MTLRenderPipelineState {
    let pd = MTLRenderPipelineDescriptor()
    pd.vertexFunction = library.makeFunction(name: vertex)
    pd.fragmentFunction = library.makeFunction(name: fragment)
    pd.colorAttachments[0].pixelFormat = .bgra8Unorm
    if depth { pd.depthAttachmentPixelFormat = .depth32Float }
    if descriptor { pd.vertexDescriptor = vd }
    return try! device.makeRenderPipelineState(descriptor: pd)
}

func target(_ format: MTLPixelFormat, _ usage: MTLTextureUsage) -> MTLTexture {
    let d = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: format, width: 1024, height: 1024, mipmapped: false)
    d.usage = usage
    d.storageMode = .private
    return device.makeTexture(descriptor: d)!
}
let color = target(.bgra8Unorm, .renderTarget)
let depthTarget = target(.depth32Float, .renderTarget)
let dsd = MTLDepthStencilDescriptor()
dsd.depthCompareFunction = .less
dsd.isDepthWriteEnabled = true
let depthState = device.makeDepthStencilState(descriptor: dsd)!

let td = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm, width: 256, height: 256, mipmapped: false)
td.usage = .shaderRead
let texture = device.makeTexture(descriptor: td)!
let pixels = [UInt32](repeating: 0xff80_40c0, count: 256 * 256)
texture.replace(region: MTLRegionMake2D(0, 0, 256, 256), mipmapLevel: 0, withBytes: pixels, bytesPerRow: 1024)

struct U { var offset: SIMD4<Float>; var color: SIMD4<Float> }

struct Case {
    var name: String
    var depth = true
    var indexed = true
    var pull = false
    var textured = true
    var bytesEachDraw = true
    var fragmentBytes = false
    var rebindEachDraw = false
    var streams = "shared"
    var indicesPrivate = false
}

/// The pixels the frame drew (not the clear color), read back: every case draws the same meshes at
/// the same places, so each should cover as many.
var readback: MTLBuffer?

func frame(_ c: Case, _ state: MTLRenderPipelineState, count: Bool = false) -> Double {
    let rp = MTLRenderPassDescriptor()
    rp.colorAttachments[0].texture = color
    rp.colorAttachments[0].loadAction = .clear
    rp.colorAttachments[0].storeAction = .store
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0)
    if c.depth {
        rp.depthAttachment.texture = depthTarget
        rp.depthAttachment.loadAction = .clear
        rp.depthAttachment.storeAction = .dontCare
        rp.depthAttachment.clearDepth = 1
    }
    let cb = queue.makeCommandBuffer()!
    let e = cb.makeRenderCommandEncoder(descriptor: rp)!
    func bind() {
        e.setRenderPipelineState(state)
        if c.depth { e.setDepthStencilState(depthState) }
        let streams = c.streams == "private" ? privateStreams : c.streams == "managed" ? managedStreams : sharedStreams
        for (i, b) in streams.enumerated() { e.setVertexBuffer(b, offset: 0, index: i) }
        if c.textured { e.setFragmentTexture(texture, index: 0) }
    }
    bind()
    var u = U(offset: .zero, color: .one)
    if !c.bytesEachDraw { e.setVertexBytes(&u, length: MemoryLayout<U>.stride, index: 5) }
    for d in 0..<draws {
        if c.rebindEachDraw { bind() }
        if c.bytesEachDraw {
            let f = Float(d)
            u.offset = SIMD4(sin(f * 0.013) * 0.9, cos(f * 0.007) * 0.9, 0, 0)
            e.setVertexBytes(&u, length: MemoryLayout<U>.stride, index: 5)
            if c.fragmentBytes { e.setFragmentBytes(&u, length: MemoryLayout<U>.stride, index: 0) }
        }
        if c.indexed {
            e.drawIndexedPrimitives(type: .triangle, indexCount: indices.count, indexType: .uint16,
                                    indexBuffer: c.indicesPrivate ? privateIndices : indexBuffer, indexBufferOffset: 0)
        } else {
            e.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: vertexCount)
        }
    }
    e.endEncoding()
    if count {
        let out = device.makeBuffer(length: 1024 * 1024 * 4, options: .storageModeShared)!
        let b = cb.makeBlitCommandEncoder()!
        b.copy(from: color, sourceSlice: 0, sourceLevel: 0, sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0),
               sourceSize: MTLSize(width: 1024, height: 1024, depth: 1), to: out, destinationOffset: 0,
               destinationBytesPerRow: 4096, destinationBytesPerImage: 4096 * 1024)
        b.endEncoding()
        readback = out
    }
    cb.commit()
    cb.waitUntilCompleted()
    if cb.status != .completed {
        print("\(c.name): status \(cb.status.rawValue) \(String(describing: cb.error))")
        exit(1)
    }
    return (cb.gpuEndTime - cb.gpuStartTime) * 1000
}

let cases = [
    Case(name: "base: indexed, 5 attributes, depth, texture, bytes each draw"),
    Case(name: "bytes once", bytesEachDraw: false),
    Case(name: "fragment bytes too", fragmentBytes: true),
    Case(name: "state set again each draw", rebindEachDraw: true),
    Case(name: "not indexed", indexed: false),
    Case(name: "no depth", depth: false),
    Case(name: "no texture", textured: false),
    Case(name: "vertex pulling, no descriptor", pull: true),
    Case(name: "streams private", streams: "private"),
    Case(name: "streams managed", streams: "managed"),
    Case(name: "vertex pulling, streams private", pull: true, streams: "private"),
    Case(name: "indices private", indicesPrivate: true),
    Case(name: "streams and indices private", streams: "private", indicesPrivate: true),
]
for c in cases {
    let state = pipeline(vertex: c.pull ? "vsPull" : "vs", fragment: c.textured ? "fs" : "fsPlain", depth: c.depth,
                         descriptor: !c.pull)
    _ = frame(c, state)
    var t: [Double] = []
    for _ in 0..<frames { t.append(frame(c, state)) }
    t.sort()
    let median = t[t.count / 2]
    _ = frame(c, state, count: true)
    let px = readback!.contents().bindMemory(to: UInt32.self, capacity: 1024 * 1024)
    let covered = (0..<(1024 * 1024)).reduce(0) { $0 + (px[$1] != 0 ? 1 : 0) }
    print(String(format: "%@: GPU %.2f ms a frame (best %.2f), %.2f us a draw, %d pixels drawn", c.name, median,
                 t[0], median * 1000 / Double(draws), covered))
}
