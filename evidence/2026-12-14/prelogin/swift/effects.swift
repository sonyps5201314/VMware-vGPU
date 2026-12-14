import AppKit
import SwiftUI

struct Demo: View {
    var body: some View {
        VStack {
            Text("Tahoe").glassEffect().font(.system(size:64))
            Canvas { ctx,rect in ctx.fill(Path(ellipseIn: CGRect(origin:.zero,size:rect)),with:.color(.red)) }.blur(radius:2).frame(width: 70, height: 70)
            Text("Metal").foregroundColor(.blue).shadow(radius:8)
        }.frame(width:350,height:280).background(Color.white).compositingGroup().blur(radius:0.5)
    }
}

let app = NSApplication.shared
app.setActivationPolicy(.accessory)
let frame = NSRect(x:50,y:75,width:350,height:280)
let window=NSWindow(contentRect:frame,styleMask:[.titled,.closable],backing:.buffered,defer:false)
window.title="JK Test - SwiftUI"
let host=NSHostingView(rootView:Demo())
host.wantsLayer=true
window.contentView=host
window.makeKeyAndOrderFront(nil)
DispatchQueue.main.asyncAfter(deadline:.now()+2) {
    window.orderOut(nil)
    print("SWIFT_UI_FINISH")
    app.terminate(nil)
}
app.run()
