// metal_latency: how long a command buffer takes from commit to completion on the system's
// default Metal device, for an empty one and for one with a small blit, each `rounds` times in a
// row (each waits for the last). Prints the distribution in microseconds.
//
//   swiftc -O metal_latency.swift -o metal_latency && ./metal_latency [rounds]
import Foundation
import Metal

func micros(_ ns: UInt64) -> Double { Double(ns) / 1000 }

func report(_ name: String, _ samples: [UInt64]) {
    let s = samples.sorted()
    func p(_ q: Double) -> Double { micros(s[min(s.count - 1, Int(Double(s.count) * q))]) }
    let mean = micros(s.reduce(0, +) / UInt64(s.count))
    print(String(format: "%@: n %d, mean %.0f us, p50 %.0f, p90 %.0f, p99 %.0f, min %.0f, max %.0f",
                 name, s.count, mean, p(0.5), p(0.9), p(0.99), micros(s.first!), micros(s.last!)))
}

let rounds = CommandLine.arguments.count > 1 ? Int(CommandLine.arguments[1]) ?? 200 : 200
guard let device = MTLCreateSystemDefaultDevice(), let queue = device.makeCommandQueue() else {
    print("no Metal device")
    exit(1)
}
print("device \(device.name)")
let a = device.makeBuffer(length: 4096, options: .storageModeShared)!
let b = device.makeBuffer(length: 4096, options: .storageModePrivate)!

func run(_ name: String, _ encode: (MTLCommandBuffer) -> Void) {
    var samples: [UInt64] = []
    for i in 0..<(rounds + 10) {
        let cb = queue.makeCommandBuffer()!
        encode(cb)
        let t0 = DispatchTime.now().uptimeNanoseconds
        cb.commit()
        cb.waitUntilCompleted()
        let t1 = DispatchTime.now().uptimeNanoseconds
        if cb.status != .completed {
            print("\(name): status \(cb.status.rawValue) \(String(describing: cb.error))")
            exit(1)
        }
        if i >= 10 { samples.append(t1 - t0) }
    }
    report(name, samples)
}

run("empty") { _ in }
run("blit 4 KiB") { cb in
    let e = cb.makeBlitCommandEncoder()!
    e.copy(from: a, sourceOffset: 0, to: b, destinationOffset: 0, size: 4096)
    e.endEncoding()
}
