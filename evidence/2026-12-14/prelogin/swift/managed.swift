import AppKit
import Metal
let dev=MTLCreateSystemDefaultDevice()!
let a=dev.makeBuffer(length:1032,options:.storageModeManaged)!
a.didModifyRange(0..<1032)
let q=dev.makeCommandQueue()!
for length in [196596, 196608, 262140, 196602] {
    let b=dev.makeBuffer(length:length,options:.storageModeManaged)!
    b.didModifyRange(0..<length)
    print("done",length)
}
let cmd=q.makeCommandBuffer()!
cmd.commit()
cmd.waitUntilCompleted()
print("end",cmd.status.rawValue)
