import Darwin
import MetalKit
import OSLog
import os

final class LatestVideoFrame: @unchecked Sendable {
    static let width = 1920
    static let height = 1080
    static let byteCount = width * height * 2

    private let lock = NSLock()
    private var pending = UnsafeMutableRawPointer.allocate(byteCount: byteCount, alignment: 64)
    private var receivedAt: CFTimeInterval?
    private var drawQueued = false
    private var drawHandler: (@MainActor @Sendable () -> Void)?

    func setDrawHandler(_ handler: @escaping @MainActor @Sendable () -> Void) {
        lock.lock()
        drawHandler = handler
        lock.unlock()
    }

    deinit { pending.deallocate() }

    func readFrames(from input: FileHandle) throws {
        var writing = UnsafeMutableRawPointer.allocate(byteCount: Self.byteCount, alignment: 64)
        defer { writing.deallocate() }
        let fd = input.fileDescriptor
        var offset = 0
        while true {
            let count = Darwin.read(fd, writing.advanced(by: offset),
                                    Self.byteCount - offset)
            if count == 0 { return }
            if count < 0 {
                if errno == EINTR { continue }
                throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
            }
            offset += count
            if offset == Self.byteCount {
                lock.lock()
                swap(&pending, &writing)
                receivedAt = CACurrentMediaTime()
                let schedule = !drawQueued && drawHandler != nil
                if schedule { drawQueued = true }
                lock.unlock()
                if schedule {
                    DispatchQueue.main.async { [weak self] in self?.requestDraw() }
                }
                offset = 0
            }
        }
    }

    @MainActor
    private func requestDraw() {
        lock.lock()
        drawQueued = false
        let handler = drawHandler
        lock.unlock()
        handler?()
    }

    func upload(to texture: MTLTexture) -> CFTimeInterval? {
        lock.lock()
        defer { lock.unlock() }
        guard let receivedAt else { return nil }
        texture.replace(region: MTLRegionMake2D(0, 0, texture.width, texture.height),
                        mipmapLevel: 0, withBytes: pending, bytesPerRow: Self.width * 2)
        self.receivedAt = nil
        return receivedAt
    }
}

final class VideoRenderer: NSObject, MTKViewDelegate {
    private let frames: LatestVideoFrame
    private let queue: MTLCommandQueue
    private let pipeline: MTLRenderPipelineState
    private let texture: MTLTexture
    // Reuse the texture only after the previous GPU command finishes.
    private let inFlight = DispatchSemaphore(value: 1)
    private var pendingPresentation: CFTimeInterval?
    private let metrics = OSAllocatedUnfairLock(initialState: PresentationMetrics())

    private struct PresentationMetrics {
        var count = 0
        var first: CFTimeInterval = 0
        var total: CFTimeInterval = 0
        var worst: CFTimeInterval = 0

        mutating func record(received: CFTimeInterval, presented: CFTimeInterval) -> String? {
            guard presented >= received else { return nil }
            if count == 0 { first = presented }
            let latency = (presented - received) * 1_000
            count += 1
            total += latency
            worst = max(worst, latency)
            guard count == 300 else { return nil }
            let fps = Double(count - 1) / max(presented - first, 0.001)
            let line = String(format: "Vídeo: %.1f fps; recepción a presentación: media %.1f ms, máximo %.1f ms.",
                              fps, total / Double(count), worst)
            self = Self()
            return line
        }
    }

    init(view: MTKView, frames: LatestVideoFrame) throws {
        guard let device = view.device, let queue = device.makeCommandQueue() else {
            throw ProbeFailure("Metal no está disponible.")
        }
        self.frames = frames
        self.queue = queue
        let library = try device.makeLibrary(source: Self.shader, options: nil)
        let descriptor = MTLRenderPipelineDescriptor()
        descriptor.vertexFunction = library.makeFunction(name: "videoVertex")
        descriptor.fragmentFunction = library.makeFunction(name: "videoFragment")
        descriptor.colorAttachments[0].pixelFormat = view.colorPixelFormat
        pipeline = try device.makeRenderPipelineState(descriptor: descriptor)
        let textureDescriptor = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm,
                                                width: LatestVideoFrame.width / 2,
                                                height: LatestVideoFrame.height, mipmapped: false)
        textureDescriptor.storageMode = .shared
        textureDescriptor.usage = .shaderRead
        guard let texture = device.makeTexture(descriptor: textureDescriptor) else {
            throw ProbeFailure("No se pudo reservar la textura de vídeo.")
        }
        self.texture = texture
        super.init()
    }

    func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) {}

    func draw(in view: MTKView) {
        autoreleasepool { drawFrame(in: view) }
    }

    private func drawFrame(in view: MTKView) {
        guard inFlight.wait(timeout: .now()) == .success else { return }
        if let received = frames.upload(to: texture) {
            pendingPresentation = received
        }
        guard let received = pendingPresentation, let pass = view.currentRenderPassDescriptor,
              let drawable = view.currentDrawable, let buffer = queue.makeCommandBuffer() else {
            inFlight.signal()
            return
        }
        // Every pixel is written by the full-screen triangle.
        pass.colorAttachments[0].loadAction = .dontCare
        guard let encoder = buffer.makeRenderCommandEncoder(descriptor: pass) else {
            inFlight.signal()
            return
        }
        pendingPresentation = nil
        encoder.setRenderPipelineState(pipeline)
        encoder.setFragmentTexture(texture, index: 0)
        encoder.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
        encoder.endEncoding()

        let semaphore = inFlight
        let statistics = metrics
        drawable.addPresentedHandler { drawable in
            let line = statistics.withLock { $0.record(received: received, presented: drawable.presentedTime) }
            if let line {
                Logger(subsystem: "com.techgallo.recapture.viewer", category: "video")
                    .notice("\(line, privacy: .public)")
            }
        }
        buffer.addCompletedHandler { _ in semaphore.signal() }
        buffer.present(drawable)
        buffer.commit()
    }

    private static let shader = """
    #include <metal_stdlib>
    using namespace metal;

    struct VideoVertex {
        float4 position [[position]];
        float2 uv;
    };

    vertex VideoVertex videoVertex(uint index [[vertex_id]]) {
        float2 uv = float2((index << 1) & 2, index & 2);
        return {float4(uv.x * 2 - 1, 1 - uv.y * 2, 0, 1), uv};
    }

    float sampleLuma(texture2d<float> packed, uint x, uint y) {
        float4 pair = packed.read(uint2(x / 2, y));
        return (x & 1) ? pair.z : pair.x;
    }

    fragment float4 videoFragment(VideoVertex input [[stage_in]],
                                   texture2d<float> packed [[texture(0)]]) {
        uint width = packed.get_width() * 2;
        uint height = packed.get_height();
        uint x = min(uint(input.uv.x * width), width - 1);
        uint y = min(uint(input.uv.y * height), height - 1);
        float center = sampleLuma(packed, x, y);
        float neighbors = (sampleLuma(packed, max(x, 1u) - 1u, y)
                           + sampleLuma(packed, min(x + 1u, width - 1u), y)
                           + sampleLuma(packed, x, max(y, 1u) - 1u)
                           + sampleLuma(packed, x, min(y + 1u, height - 1u))) * 0.25;
        // Restore mild edge contrast without amplifying large transitions.
        float detail = clamp((center - neighbors) * 0.18, -3.0 / 255.0, 3.0 / 255.0);
        constexpr sampler chromaFilter(coord::normalized, address::clamp_to_edge, filter::linear);
        float4 interpolated = packed.sample(chromaFilter, input.uv);
        float luma = saturate(((center + detail) * 255.0 - 16.0) / 219.0);
        // Lift the SDR midtones for the preview while preserving black and white.
        luma += 0.28 * luma * (1.0 - luma);
        float cb = (interpolated.y * 255.0 - 128.0) / 224.0;
        float cr = (interpolated.w * 255.0 - 128.0) / 224.0;
        return float4(saturate(float3(luma + 1.5748 * cr,
                                      luma - 0.1873 * cb - 0.4681 * cr,
                                      luma + 1.8556 * cb)), 1);
    }
    """
}
