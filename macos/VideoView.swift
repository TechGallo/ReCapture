import CoreVideo
import Metal
import OSLog
import QuartzCore
import os

enum DisplayPacingMode: String, Sendable {
    case directLowLatency
    case displayLinkEfficiency
    case displayLinkLowLatency

    static let defaultsKey = "DisplayPacingMode"

    func maximumDrawableCount(isFullscreen: Bool) -> Int {
        switch self {
        case .directLowLatency: return isFullscreen ? 3 : 2
        case .displayLinkEfficiency, .displayLinkLowLatency: return 3
        }
    }

    func displaySyncEnabled(isFullscreen: Bool) -> Bool {
        switch self {
        case .directLowLatency: return isFullscreen
        case .displayLinkEfficiency, .displayLinkLowLatency: return true
        }
    }

    var preferredFrameLatency: Float {
        switch self {
        case .directLowLatency, .displayLinkLowLatency: return 1
        case .displayLinkEfficiency: return 2
        }
    }

    func frameRateRange(screenMaxFPS: Int, sourceFPS: Double = 60) -> CAFrameRateRange {
        let target = Float(max(24, min(60, sourceFPS.rounded())))
        switch self {
        case .directLowLatency, .displayLinkEfficiency:
            return CAFrameRateRange(minimum: target, maximum: target, preferred: target)
        case .displayLinkLowLatency:
            let peak = Float(max(Int(target), screenMaxFPS))
            return CAFrameRateRange(minimum: target, maximum: peak, preferred: peak)
        }
    }
}

struct VideoTelemetrySnapshot: Sendable {
    var width: Int = LatestFrameMailbox.defaultWidth
    var height: Int = LatestFrameMailbox.defaultHeight
    var nominalFPS: Double = 60
    var measuredFPS: Double = 0
    var avgLatencyMs: Double = 0
    var maxLatencyMs: Double = 0
    var droppedFrames: UInt64 = 0
    var pacingMode: DisplayPacingMode = .directLowLatency
}

final class LatestFrameMailbox: @unchecked Sendable {
    static let defaultWidth = 1920
    static let defaultHeight = 1080

    private struct State: @unchecked Sendable {
        var pending: (buffer: CVPixelBuffer, receivedAt: CFTimeInterval)?
        var renderingActive = false
        var droppedSinceReport: UInt64 = 0
        var lastFrameReceivedAt: CFTimeInterval = 0
        var frameActivityNotified = false
        var frameAvailableHandler: (@Sendable () -> Void)?
        var validFrameActivityHandler: (@Sendable () -> Void)?
    }

    private let state = OSAllocatedUnfairLock(initialState: State())

    init() {}

    var hasPendingFrame: Bool {
        state.withLockUnchecked { $0.pending != nil }
    }

    func setFrameAvailableHandler(_ handler: (@Sendable () -> Void)?) {
        state.withLockUnchecked { $0.frameAvailableHandler = handler }
    }

    func setValidFrameActivityHandler(_ handler: (@Sendable () -> Void)?) {
        state.withLockUnchecked { $0.validFrameActivityHandler = handler }
    }

    func armFrameActivityNotification() {
        state.withLockUnchecked { $0.frameActivityNotified = false }
    }

    func hasRecentValidFrame(within window: CFTimeInterval, now: CFTimeInterval = CACurrentMediaTime()) -> Bool {
        state.withLockUnchecked { current in
            current.lastFrameReceivedAt > 0 && (now - current.lastFrameReceivedAt) <= window
        }
    }

    func lastValidFrameAge(now: CFTimeInterval = CACurrentMediaTime()) -> CFTimeInterval? {
        state.withLockUnchecked { current in
            guard current.lastFrameReceivedAt > 0 else { return nil }
            return max(0, now - current.lastFrameReceivedAt)
        }
    }

    func publish(_ buffer: CVPixelBuffer, receivedAt: CFTimeInterval) {
        let (overwritten, renderHandler, activityHandler): (
            CVPixelBuffer?,
            (@Sendable () -> Void)?,
            (@Sendable () -> Void)?
        ) = state.withLockUnchecked { current in
            let previous = current.pending?.buffer
            if previous != nil && current.renderingActive {
                current.droppedSinceReport &+= 1
            }
            current.pending = (buffer, receivedAt)
            current.lastFrameReceivedAt = receivedAt
            var edgeHandler: (@Sendable () -> Void)?
            if !current.frameActivityNotified {
                current.frameActivityNotified = true
                edgeHandler = current.validFrameActivityHandler
            }
            return (previous, current.renderingActive ? current.frameAvailableHandler : nil, edgeHandler)
        }
        _ = overwritten
        activityHandler?()
        renderHandler?()
    }

    func consumeLatest() -> (buffer: CVPixelBuffer, receivedAt: CFTimeInterval, droppedSinceLast: UInt64)? {
        state.withLockUnchecked { current in
            guard let item = current.pending else { return nil }
            current.pending = nil
            let dropped = current.droppedSinceReport
            current.droppedSinceReport = 0
            return (item.buffer, item.receivedAt, dropped)
        }
    }

    func setRenderingActive(_ active: Bool) {
        let discarded: CVPixelBuffer? = state.withLockUnchecked { current in
            current.renderingActive = active
            guard !active else { return nil }
            let previous = current.pending?.buffer
            current.pending = nil
            current.droppedSinceReport = 0
            return previous
        }
        _ = discarded
    }

    func resetForFormatChange() {
        clear()
    }

    func clear() {
        let discarded: CVPixelBuffer? = state.withLockUnchecked { current in
            let previous = current.pending?.buffer
            current.pending = nil
            current.droppedSinceReport = 0
            return previous
        }
        _ = discarded
    }
}

final class VideoRenderer: NSObject, CAMetalDisplayLinkDelegate, @unchecked Sendable {
    private let mailbox: LatestFrameMailbox
    private let metalLayer: CAMetalLayer
    private let queue: MTLCommandQueue
    private let pipeline: MTLRenderPipelineState
    private let textureCache: CVMetalTextureCache
    private let metrics = OSAllocatedUnfairLock(initialState: PresentationMetrics())
    private var frameCounter: UInt64 = 0

    // Accessed only on the dedicated render thread.
    private var directActive = false
    private var displayLink: CAMetalDisplayLink?
    private var frameWakeSource: CFRunLoopSource?
    private var keepAlivePort: Port?
    private var currentWidth = LatestFrameMailbox.defaultWidth
    private var currentHeight = LatestFrameMailbox.defaultHeight
    private var currentSourceFPS: Double = 60
    private var currentPacingMode: DisplayPacingMode
    private var currentScreenMaxFPS: Int

    private let stateLock = NSLock()
    private var renderThread: Thread?
    private var renderLoop: CFRunLoop?
    private var directWakeEnabled = false
    private var stopped = false

    private struct PresentationMetrics {
        var count = 0
        var first: CFTimeInterval = 0
        var total: CFTimeInterval = 0
        var worst: CFTimeInterval = 0
        var dropped: UInt64 = 0

        var hudCount = 0
        var hudFirst: CFTimeInterval = 0
        var hudTotal: CFTimeInterval = 0
        var hudWorst: CFTimeInterval = 0
        var totalDropped: UInt64 = 0
        var snapshot = VideoTelemetrySnapshot()

        mutating func resetInterval() {
            count = 0
            first = 0
            total = 0
            worst = 0
            dropped = 0
            hudCount = 0
            hudFirst = 0
            hudTotal = 0
            hudWorst = 0
        }

        mutating func resetForFormatChange(width: Int, height: Int) {
            resetInterval()
            snapshot.width = width
            snapshot.height = height
            snapshot.measuredFPS = 0
            snapshot.avgLatencyMs = 0
            snapshot.maxLatencyMs = 0
        }

        mutating func record(received: CFTimeInterval, presented: CFTimeInterval, droppedSinceLast: UInt64) -> String? {
            dropped &+= droppedSinceLast
            if droppedSinceLast > 0 {
                totalDropped &+= droppedSinceLast
                snapshot.droppedFrames = totalDropped
            }
            guard presented >= received else { return nil }
            if count == 0 { first = presented }
            let latency = (presented - received) * 1_000
            count += 1
            total += latency
            worst = max(worst, latency)

            if hudCount == 0 { hudFirst = presented }
            hudCount += 1
            hudTotal += latency
            hudWorst = max(hudWorst, latency)
            let hudElapsed = presented - hudFirst
            if hudCount >= 15 && hudElapsed >= 0.8 {
                snapshot.measuredFPS = Double(hudCount - 1) / max(hudElapsed, 0.001)
                snapshot.avgLatencyMs = hudTotal / Double(hudCount)
                snapshot.maxLatencyMs = hudWorst
                snapshot.droppedFrames = totalDropped
                hudCount = 0
                hudFirst = 0
                hudTotal = 0
                hudWorst = 0
            }

            guard count == 300 else { return nil }
            let fps = Double(count - 1) / max(presented - first, 0.001)
            let line = String(
                format: "Vídeo: %.1f fps; recepción a presentación: media %.1f ms, máximo %.1f ms; descartados buzón: %llu.",
                fps, total / Double(count), worst, dropped
            )
            count = 0
            first = 0
            total = 0
            worst = 0
            dropped = 0
            return line
        }
    }

    init(metalLayer: CAMetalLayer, mailbox: LatestFrameMailbox,
         pacingMode: DisplayPacingMode, screenMaxFPS: Int) throws {
        guard let device = metalLayer.device, let queue = device.makeCommandQueue() else {
            throw ProbeFailure("Metal no está disponible.")
        }
        var cache: CVMetalTextureCache?
        let cacheStatus = CVMetalTextureCacheCreate(kCFAllocatorDefault, nil, device, nil, &cache)
        guard cacheStatus == kCVReturnSuccess, let cache else {
            throw ProbeFailure("No se pudo crear CVMetalTextureCache (\(cacheStatus)).")
        }

        let library = try device.makeLibrary(source: Self.shader, options: nil)
        let descriptor = MTLRenderPipelineDescriptor()
        descriptor.vertexFunction = library.makeFunction(name: "videoVertex")
        descriptor.fragmentFunction = library.makeFunction(name: "videoFragment")
        descriptor.colorAttachments[0].pixelFormat = metalLayer.pixelFormat
        let pipeline = try device.makeRenderPipelineState(descriptor: descriptor)

        self.mailbox = mailbox
        self.metalLayer = metalLayer
        self.queue = queue
        self.pipeline = pipeline
        self.textureCache = cache
        self.currentPacingMode = pacingMode
        self.currentScreenMaxFPS = screenMaxFPS
        self.metrics.withLock { $0.snapshot.pacingMode = pacingMode }
        super.init()

        let ready = DispatchSemaphore(value: 0)
        let thread = Thread { [weak self] in
            guard let self else {
                ready.signal()
                return
            }
            let currentLoop = RunLoop.current
            let cfLoop = currentLoop.getCFRunLoop()
            let port = NSMachPort()
            currentLoop.add(port, forMode: .common)

            var wakeCtx = CFRunLoopSourceContext()
            wakeCtx.version = 0
            wakeCtx.info = Unmanaged.passUnretained(self).toOpaque()
            wakeCtx.perform = { info in
                guard let info else { return }
                Unmanaged<VideoRenderer>.fromOpaque(info).takeUnretainedValue().renderDirectFrame()
            }
            let wakeSource = CFRunLoopSourceCreate(kCFAllocatorDefault, 0, &wakeCtx)
            if let wakeSource {
                CFRunLoopAddSource(cfLoop, wakeSource, .commonModes)
            }

            self.frameWakeSource = wakeSource
            self.keepAlivePort = port

            self.stateLock.lock()
            self.renderLoop = cfLoop
            self.stateLock.unlock()

            ready.signal()
            CFRunLoopRun()

            self.stateLock.lock()
            self.renderLoop = nil
            self.stateLock.unlock()
        }
        thread.name = "com.techgallo.recapture.metal-render"
        thread.qualityOfService = .userInteractive
        self.renderThread = thread
        thread.start()
        ready.wait()

        mailbox.setFrameAvailableHandler { [weak self] in
            self?.signalDirectWakeIfNeeded()
        }
    }

    deinit {
        stop()
    }

    @MainActor
    func configurePresentation(enabled: Bool, mode: DisplayPacingMode,
                               screenMaxFPS: Int, isFullscreen: Bool) {
        let targetDrawables = mode.maximumDrawableCount(isFullscreen: isFullscreen)
        if metalLayer.maximumDrawableCount != targetDrawables {
            metalLayer.maximumDrawableCount = targetDrawables
        }
        let targetSync = mode.displaySyncEnabled(isFullscreen: isFullscreen)
        if metalLayer.displaySyncEnabled != targetSync {
            metalLayer.displaySyncEnabled = targetSync
        }

        let useDirect = enabled && (mode == .directLowLatency)
        let useDisplayLink = enabled && (mode != .directLowLatency)
        let latency = mode.preferredFrameLatency

        stateLock.lock()
        directWakeEnabled = useDirect && !stopped
        stateLock.unlock()

        mailbox.setRenderingActive(enabled)
        metrics.withLock { $0.snapshot.pacingMode = mode }
        performOnRenderLoop { [weak self] in
            guard let self else { return }
            self.currentPacingMode = mode
            self.currentScreenMaxFPS = screenMaxFPS
            self.directActive = useDirect
            if useDisplayLink {
                let range = mode.frameRateRange(screenMaxFPS: screenMaxFPS, sourceFPS: self.currentSourceFPS)
                if self.displayLink == nil {
                    let link = CAMetalDisplayLink(metalLayer: self.metalLayer)
                    link.delegate = self
                    link.add(to: .current, forMode: .common)
                    self.displayLink = link
                }
                self.displayLink?.preferredFrameLatency = latency
                self.displayLink?.preferredFrameRateRange = range
                self.displayLink?.isPaused = false
            } else {
                if let link = self.displayLink {
                    link.isPaused = true
                    link.invalidate()
                    self.displayLink = nil
                }
            }
            if !enabled {
                self.drainGPUOnRenderThread()
                CVMetalTextureCacheFlush(self.textureCache, 0)
                self.metrics.withLock { $0.resetInterval() }
            } else if useDirect && self.mailbox.hasPendingFrame {
                self.renderDirectFrame()
            }
        }
    }

    func reconfigureVideoFormat(width: Int, height: Int, nominalFPS: Double, resolutionChanged: Bool) {
        performOnRenderLoop { [weak self] in
            guard let self else { return }
            if width > 0 && height > 0 &&
                (resolutionChanged || width != self.currentWidth || height != self.currentHeight) {
                self.drainAndUpdateDrawableSizeOnRenderThread(width: width, height: height)
            }
            if nominalFPS > 0 {
                self.currentSourceFPS = nominalFPS
                self.metrics.withLock { $0.snapshot.nominalFPS = nominalFPS }
                if let link = self.displayLink {
                    link.preferredFrameRateRange = self.currentPacingMode.frameRateRange(
                        screenMaxFPS: self.currentScreenMaxFPS,
                        sourceFPS: nominalFPS
                    )
                }
            }
        }
    }

    func stop() {
        stateLock.lock()
        if stopped {
            stateLock.unlock()
            return
        }
        stopped = true
        directWakeEnabled = false
        let loop = renderLoop
        stateLock.unlock()

        mailbox.setFrameAvailableHandler(nil)
        mailbox.setValidFrameActivityHandler(nil)
        mailbox.setRenderingActive(false)
        guard let loop else { return }

        let finished = DispatchSemaphore(value: 0)
        CFRunLoopPerformBlock(loop, CFRunLoopMode.commonModes.rawValue) { [weak self] in
            if let self {
                self.directActive = false
                self.displayLink?.isPaused = true
                self.displayLink?.invalidate()
                self.displayLink = nil
                self.drainGPUOnRenderThread()
                if let source = self.frameWakeSource {
                    CFRunLoopRemoveSource(loop, source, .commonModes)
                    CFRunLoopSourceInvalidate(source)
                    self.frameWakeSource = nil
                }
                if let port = self.keepAlivePort {
                    RunLoop.current.remove(port, forMode: .common)
                    self.keepAlivePort = nil
                }
                CVMetalTextureCacheFlush(self.textureCache, 0)
            }
            CFRunLoopStop(CFRunLoopGetCurrent())
            finished.signal()
        }
        CFRunLoopWakeUp(loop)
        _ = finished.wait(timeout: .now() + 1.0)
    }

    private func signalDirectWakeIfNeeded() {
        stateLock.lock()
        let shouldWake = directWakeEnabled && !stopped
        let loop = renderLoop
        let source = frameWakeSource
        stateLock.unlock()
        guard shouldWake, let loop, let source else { return }
        CFRunLoopSourceSignal(source)
        CFRunLoopWakeUp(loop)
    }

    private func performOnRenderLoop(_ body: @escaping @Sendable () -> Void) {
        stateLock.lock()
        let loop = stopped ? nil : renderLoop
        stateLock.unlock()
        guard let loop else { return }
        CFRunLoopPerformBlock(loop, CFRunLoopMode.commonModes.rawValue, body)
        CFRunLoopWakeUp(loop)
    }

    private func renderDirectFrame() {
        autoreleasepool {
            guard directActive, mailbox.hasPendingFrame else { return }
            guard let drawable = metalLayer.nextDrawable() else { return }
            guard let item = mailbox.consumeLatest() else { return }
            encodeAndPresent(item: item, drawable: drawable)
        }
    }

    func metalDisplayLink(_ link: CAMetalDisplayLink, needsUpdate update: CAMetalDisplayLink.Update) {
        autoreleasepool {
            guard !directActive, let item = mailbox.consumeLatest() else { return }
            encodeAndPresent(item: item, drawable: update.drawable)
        }
    }

    private func drainGPUOnRenderThread() {
        if let barrier = queue.makeCommandBuffer() {
            barrier.commit()
            barrier.waitUntilCompleted()
        }
    }

    private func drainAndUpdateDrawableSizeOnRenderThread(width: Int, height: Int) {
        drainGPUOnRenderThread()
        CVMetalTextureCacheFlush(textureCache, 0)
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        metalLayer.drawableSize = CGSize(width: width, height: height)
        CATransaction.commit()
        currentWidth = width
        currentHeight = height
        metrics.withLock { $0.resetForFormatChange(width: width, height: height) }
    }

    func currentTelemetrySnapshot() -> VideoTelemetrySnapshot {
        metrics.withLock { $0.snapshot }
    }

    private func encodeAndPresent(
        item: (buffer: CVPixelBuffer, receivedAt: CFTimeInterval, droppedSinceLast: UInt64),
        drawable: CAMetalDrawable
    ) {
        let bufferWidth = CVPixelBufferGetWidth(item.buffer)
        let bufferHeight = CVPixelBufferGetHeight(item.buffer)
        guard bufferWidth > 0 && bufferHeight > 0 else { return }
        if bufferWidth != currentWidth || bufferHeight != currentHeight {
            drainAndUpdateDrawableSizeOnRenderThread(width: bufferWidth, height: bufferHeight)
        }

        var cvTexture: CVMetalTexture?
        let mapStatus = CVMetalTextureCacheCreateTextureFromImage(
            kCFAllocatorDefault,
            textureCache,
            item.buffer,
            nil,
            .gbgr422,
            bufferWidth,
            bufferHeight,
            0,
            &cvTexture
        )
        guard mapStatus == kCVReturnSuccess, let cvTexture,
              let sourceTexture = CVMetalTextureGetTexture(cvTexture) else {
            return
        }

        let pass = MTLRenderPassDescriptor()
        pass.colorAttachments[0].texture = drawable.texture
        // Every pixel is written by the full-screen triangle.
        pass.colorAttachments[0].loadAction = .dontCare
        pass.colorAttachments[0].storeAction = .store

        guard let commandBuffer = queue.makeCommandBuffer(),
              let encoder = commandBuffer.makeRenderCommandEncoder(descriptor: pass) else {
            return
        }

        encoder.setRenderPipelineState(pipeline)
        encoder.setFragmentTexture(sourceTexture, index: 0)
        encoder.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
        encoder.endEncoding()

        let retainedBuffer = item.buffer
        let retainedTexture = cvTexture
        commandBuffer.addCompletedHandler { _ in
            _ = (retainedBuffer, retainedTexture)
        }

        let statistics = metrics
        let received = item.receivedAt
        let dropped = item.droppedSinceLast
        drawable.addPresentedHandler { presented in
            let line = statistics.withLock {
                $0.record(received: received, presented: presented.presentedTime, droppedSinceLast: dropped)
            }
            if let line {
                Logger(subsystem: "com.techgallo.recapture.viewer", category: "video")
                    .notice("\(line, privacy: .public)")
            }
        }

        commandBuffer.present(drawable)
        commandBuffer.commit()

        frameCounter &+= 1
        if frameCounter.isMultiple(of: 60) {
            CVMetalTextureCacheFlush(textureCache, 0)
        }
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

    float sampleLuma(texture2d<float> yuy2, uint x, uint y) {
        constexpr sampler lumaSampler(coord::pixel, address::clamp_to_edge, filter::nearest);
        return yuy2.sample(lumaSampler, float2(float(x) + 0.5, float(y) + 0.5)).g;
    }

    fragment float4 videoFragment(VideoVertex input [[stage_in]],
                                   texture2d<float> yuy2 [[texture(0)]]) {
        uint width = yuy2.get_width();
        uint height = yuy2.get_height();
        uint x = min(uint(input.uv.x * width), width - 1);
        uint y = min(uint(input.uv.y * height), height - 1);
        float center = sampleLuma(yuy2, x, y);
        float neighbors = (sampleLuma(yuy2, max(x, 1u) - 1u, y)
                           + sampleLuma(yuy2, min(x + 1u, width - 1u), y)
                           + sampleLuma(yuy2, x, max(y, 1u) - 1u)
                           + sampleLuma(yuy2, x, min(y + 1u, height - 1u))) * 0.25;
        // Restore mild edge contrast without amplifying large transitions.
        float detail = clamp((center - neighbors) * 0.18, -3.0 / 255.0, 3.0 / 255.0);
        constexpr sampler chromaSampler(coord::normalized, address::clamp_to_edge, filter::linear);
        float4 interpolated = yuy2.sample(chromaSampler, input.uv);
        float luma = saturate(((center + detail) * 255.0 - 16.0) / 219.0);
        // Lift the SDR midtones for the preview while preserving black and white.
        luma += 0.28 * luma * (1.0 - luma);
        float cb = (interpolated.b * 255.0 - 128.0) / 224.0;
        float cr = (interpolated.r * 255.0 - 128.0) / 224.0;
        return float4(saturate(float3(luma + 1.5748 * cr,
                                      luma - 0.1873 * cb - 0.4681 * cr,
                                      luma + 1.8556 * cb)), 1);
    }
    """
}
