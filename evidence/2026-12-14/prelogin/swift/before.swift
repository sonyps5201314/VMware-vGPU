import AppKit
import SwiftUI

struct Demo: View {
    var body: some View {
        VStack {
            Text("Tahoe").font(.system(size:64))
            Circle().fill(Color.red).frame(width: 70, height: 70)
            Text("Metal").foregroundColor(.blue)
        }.frame(width:350,height:280).background(Color.white).drawingGroup()
    }
}

let app = NSApplication.shared
app.setActivationPolicy(.accessory)
let frame = NSRect(x:50,y:75,width:350,height:280)
let window=NSWindow(contentRect:frame,styleMask:[.titled,.closable],backing:.buffered,defer:false)
window.title="JK Test - SwiftUI"
window.contentView=NSHostingView(rootView:Demo())
window.makeKeyAndOrderFront(nil)
DispatchQueue.main.asyncAfter(deadline:.now()+2) {
    window.orderOut(nil)
    print("SWIFT_UI_FINISH")
    app.terminate(nil)
}
app.run()
