import SwiftUI
import MetalKit
import XenonRuntime

@main
struct BF3App: App {
    init() {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask).first?.path ?? ""
        let xexPath = Bundle.main.path(forResource: "bf3_main", ofType: "bin")
            ?? (docs as NSString).appendingPathComponent("bf3_main.bin")
        _ = bf3_runtime_init(xexPath, docs)
        bf3_runtime_start()
    }

    var body: some Scene {
        WindowGroup {
            MetalView()
                .ignoresSafeArea()
        }
    }
}

struct MetalView: UIViewRepresentable {
    func makeCoordinator() -> Coordinator {
        Coordinator()
    }

    func makeUIView(context: Context) -> MTKView {
        let view = MTKView()
        view.device = MTLCreateSystemDefaultDevice()
        view.colorPixelFormat = .bgra8Unorm
        view.preferredFramesPerSecond = 30
        view.framebufferOnly = false
        view.delegate = context.coordinator
        return view
    }

    func updateUIView(_ uiView: MTKView, context: Context) {}

    final class Coordinator: NSObject, MTKViewDelegate {
        private var commandQueue: MTLCommandQueue?
        private var fbTexture: MTLTexture?

        func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) {}

        func draw(in view: MTKView) {
            guard let device = view.device else { return }
            if commandQueue == nil {
                commandQueue = device.makeCommandQueue()
            }
            var w: UInt32 = 0
            var h: UInt32 = 0
            guard let fbPtr = bf3_gpu_get_framebuffer(&w, &h), w > 0, h > 0 else { return }

            if fbTexture == nil || fbTexture?.width != Int(w) || fbTexture?.height != Int(h) {
                let desc = MTLTextureDescriptor.texture2DDescriptor(
                    pixelFormat: .bgra8Unorm,
                    width: Int(w),
                    height: Int(h),
                    mipmapped: false
                )
                desc.usage = [.shaderRead]
                fbTexture = device.makeTexture(descriptor: desc)
            }

            if let tex = fbTexture {
                tex.replace(
                    region: MTLRegionMake2D(0, 0, Int(w), Int(h)),
                    mipmapLevel: 0,
                    withBytes: fbPtr,
                    bytesPerRow: Int(w) * 4
                )
            }

            guard let drawable = view.currentDrawable,
                  let commandBuffer = commandQueue?.makeCommandBuffer() else {
                return
            }

            if let tex = fbTexture, let blit = commandBuffer.makeBlitCommandEncoder() {
                let copyW = min(tex.width, drawable.texture.width)
                let copyH = min(tex.height, drawable.texture.height)
                blit.copy(
                    from: tex,
                    sourceSlice: 0,
                    sourceLevel: 0,
                    sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0),
                    sourceSize: MTLSize(width: copyW, height: copyH, depth: 1),
                    to: drawable.texture,
                    destinationSlice: 0,
                    destinationLevel: 0,
                    destinationOrigin: MTLOrigin(x: 0, y: 0, z: 0)
                )
                blit.endEncoding()
            }

            commandBuffer.present(drawable)
            commandBuffer.commit()
        }
    }
}
