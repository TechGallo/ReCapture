import AppKit
import CoreVideo
import Metal
import OSLog
import QuartzCore
#if VIEWER
import IOKit.pwr_mgt
#endif

struct ProbeFailure: LocalizedError {
    let errorDescription: String?
    init(_ message: String) { errorDescription = message }
}

#if VIEWER
private final class StreamCallbackContext: @unchecked Sendable {
    let mailbox: LatestFrameMailbox
    let renderer: VideoRenderer?
    let audio: AudioPlayback?
    let report: @Sendable (String) -> Void
    let onFormatChanged: @Sendable (HD60SVideoFormat) -> Void
    let started: CFTimeInterval

    init(
        mailbox: LatestFrameMailbox,
        renderer: VideoRenderer?,
        audio: AudioPlayback?,
        onFormatChanged: @escaping @Sendable (HD60SVideoFormat) -> Void,
        report: @escaping @Sendable (String) -> Void
    ) {
        self.mailbox = mailbox
        self.renderer = renderer
        self.audio = audio
        self.onFormatChanged = onFormatChanged
        self.report = report
        self.started = ProcessInfo.processInfo.systemUptime
    }
}
#endif

final class CaptureProbe: Operation, @unchecked Sendable {
    private let report: @Sendable (String) -> Void
    private let seconds: Int
    private let video: LatestFrameMailbox?
    private let audio: AudioPlayback?
    private let lock = NSLock()
    private var processes: [Process] = []
    #if VIEWER
    private let renderer: VideoRenderer?
    private let onFormatChanged: @Sendable (HD60SVideoFormat) -> Void
    private var streamSession: OpaquePointer?
    #endif

    #if VIEWER
    init(
        seconds: Int,
        video: LatestFrameMailbox? = nil,
        renderer: VideoRenderer? = nil,
        audio: AudioPlayback? = nil,
        onFormatChanged: @escaping @Sendable (HD60SVideoFormat) -> Void = { _ in },
        report: @escaping @Sendable (String) -> Void
    ) {
        self.seconds = seconds
        self.video = video
        self.renderer = renderer
        self.audio = audio
        self.onFormatChanged = onFormatChanged
        self.report = report
    }
    #else
    init(seconds: Int, video: LatestFrameMailbox? = nil, audio: AudioPlayback? = nil, report: @escaping @Sendable (String) -> Void) {
        self.seconds = seconds
        self.video = video
        self.audio = audio
        self.report = report
    }
    #endif

    override func cancel() {
        lock.lock()
        defer { lock.unlock() }
        super.cancel()
        for process in processes where process.isRunning {
            process.terminate()
        }
        #if VIEWER
        if let session = streamSession {
            hd60s_stream_stop(session)
        }
        #endif
    }

    private func launch(_ process: Process) throws {
        lock.lock()
        defer { lock.unlock() }
        guard !isCancelled else { throw CancellationError() }
        try process.run()
        processes.append(process)
    }

    override func main() {
        do {
            try capture()
        } catch {
            if !isCancelled { report(error.localizedDescription) }
        }
    }

    #if VIEWER
    private func runViewerStream(mailbox: LatestFrameMailbox) throws {
        let ctx = StreamCallbackContext(
            mailbox: mailbox,
            renderer: renderer,
            audio: audio,
            onFormatChanged: onFormatChanged,
            report: report
        )
        var callbacks = HD60SStreamCallbacks()
        callbacks.context = Unmanaged.passUnretained(ctx).toOpaque()
        callbacks.onVideoFrame = { rawCtx, pixelBuffer in
            guard let rawCtx else { return }
            let context = Unmanaged<StreamCallbackContext>.fromOpaque(rawCtx).takeUnretainedValue()
            context.mailbox.publish(pixelBuffer, receivedAt: CACurrentMediaTime())
        }
        callbacks.onAudioPCM = { rawCtx, bytes, byteCount in
            guard let rawCtx else { return }
            let context = Unmanaged<StreamCallbackContext>.fromOpaque(rawCtx).takeUnretainedValue()
            context.audio?.enqueuePCM(bytes, count: byteCount)
        }
        callbacks.onStatus = { rawCtx, cStatus in
            guard let rawCtx else { return }
            let context = Unmanaged<StreamCallbackContext>.fromOpaque(rawCtx).takeUnretainedValue()
            let status = String(cString: cStatus)
            let headline: String
            switch status {
            case "locked": headline = "Señal HDMI activa"
            case "unlocked": headline = "Sin señal HDMI"
            case "missing": headline = "Capturadora no encontrada"
            case "busy": headline = "Capturadora ocupada"
            case "unknown": headline = "Estado HDMI no disponible"
            default: return
            }
            let elapsed = ProcessInfo.processInfo.systemUptime - context.started
            context.report("\(headline) (\(String(format: "%.1f", elapsed)) s).")
        }
        callbacks.onVideoFormatChanged = { rawCtx, format in
            guard let rawCtx else { return }
            let context = Unmanaged<StreamCallbackContext>.fromOpaque(rawCtx).takeUnretainedValue()
            if format.resolutionChanged {
                context.mailbox.resetForFormatChange()
            }
            context.renderer?.reconfigureVideoFormat(
                width: Int(format.width),
                height: Int(format.height),
                nominalFPS: format.nominalFPS,
                resolutionChanged: format.resolutionChanged
            )
            context.onFormatChanged(format)
        }

        guard let session = hd60s_stream_create(callbacks) else {
            throw ProbeFailure("No se pudo iniciar la sesión de captura.")
        }

        lock.lock()
        if isCancelled {
            lock.unlock()
            hd60s_stream_destroy(session)
            throw CancellationError()
        }
        streamSession = session
        lock.unlock()

        defer {
            lock.lock()
            streamSession = nil
            lock.unlock()
            hd60s_stream_destroy(session)
        }

        let result = hd60s_stream_run(session)
        guard !isCancelled else { return }
        switch result {
        case HD60S_STREAM_MISSING:
            throw ProbeFailure("Capturadora no encontrada.")
        case HD60S_STREAM_BUSY:
            throw ProbeFailure("Capturadora ocupada.")
        case HD60S_STREAM_ERROR:
            throw ProbeFailure("No se recibió vídeo y audio de la HD60 S.")
        default:
            break
        }
    }
    #endif

    private func capture() throws {
        guard let resources = Bundle.main.resourceURL else {
            throw ProbeFailure("Faltan los recursos de captura.")
        }
        let tools = resources.appendingPathComponent("hd60s")
        let temporary = FileManager.default.temporaryDirectory
        let lockPath = temporary.appendingPathComponent("com.techgallo.recapture.hd60s.lock").path
        let descriptor = open(lockPath, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0o600)
        guard descriptor >= 0 else {
            throw ProbeFailure("No se pudo abrir el bloqueo de captura.")
        }
        defer { close(descriptor) }
        guard flock(descriptor, LOCK_EX | LOCK_NB) == 0 else {
            throw ProbeFailure("Capturadora ocupada por otra instancia de ReCapture.")
        }

        let scratch = temporary.appendingPathComponent(UUID().uuidString)
        try FileManager.default.createDirectory(at: scratch, withIntermediateDirectories: false)
        defer { try? FileManager.default.removeItem(at: scratch) }

        let logURL = scratch.appendingPathComponent("capture.log")
        FileManager.default.createFile(atPath: logURL.path, contents: nil)
        let log = try FileHandle(forWritingTo: logURL)
        defer { try? log.close() }
        func failureMessage(_ output: String) -> String {
            if output.contains("recapture-status=missing") { return "Capturadora no encontrada." }
            if output.contains("recapture-status=busy") { return "Capturadora ocupada." }
            return "No se puede iniciar la captura."
        }
        func diagnostic() -> String {
            autoreleasepool { (try? String(contentsOf: logURL, encoding: .utf8)) ?? "" }
        }

        let initialize = Process()
        initialize.executableURL = tools.appendingPathComponent("start")
        initialize.currentDirectoryURL = tools
        initialize.arguments = ["bringup", "--exclusive"]
        initialize.standardOutput = log
        initialize.standardError = log
        try launch(initialize)
        if video != nil {
            var waitingForSignal = false
            while initialize.isRunning && !isCancelled {
                if !waitingForSignal && diagnostic().contains("recapture-status=unlocked") {
                    waitingForSignal = true
                    report("Sin señal HDMI")
                }
                Thread.sleep(forTimeInterval: 0.15)
            }
        }
        initialize.waitUntilExit()
        guard !isCancelled else { return }
        guard initialize.terminationStatus == 0 else {
            let output = diagnostic()
            throw ProbeFailure(failureMessage(output) + "\n\n" + output)
        }

        #if VIEWER
        if let video {
            report("Abriendo el vídeo…")
            try runViewerStream(mailbox: video)
            return
        }
        #endif

        report(seconds == 0 ? "Abriendo el vídeo…" : "Capturando vídeo y audio durante \(seconds) s…")
        let raw = Pipe()
        let stream = Process()
        stream.executableURL = tools.appendingPathComponent("start")
        stream.currentDirectoryURL = tools
        // Keep the driver's stdout diagnostics separate from the raw stream.
        stream.arguments = ["stream", String(seconds), "/dev/fd/2", "--exclusive", "--report-hdmi"]
        stream.standardOutput = log
        stream.standardError = raw

        let demux = Process()
        demux.executableURL = tools.appendingPathComponent("demux")
        demux.arguments = ["--video", "/dev/null", "--audio", "/dev/null"]
        demux.standardInput = raw
        demux.standardError = log
        try launch(demux)
        do {
            try launch(stream)
        } catch {
            try? raw.fileHandleForWriting.close()
            demux.waitUntilExit()
            throw error
        }
        let started = ProcessInfo.processInfo.systemUptime
        var statusCount = 0
        var lastStatus = ""
        while stream.isRunning && demux.isRunning && !isCancelled {
            let statuses = diagnostic().split(separator: "\n").filter {
                $0.hasPrefix("recapture-status=")
            }
            for status in statuses.dropFirst(statusCount) {
                switch status {
                case "recapture-status=locked": lastStatus = "Señal HDMI activa"
                case "recapture-status=unlocked": lastStatus = "Sin señal HDMI"
                case "recapture-status=missing": lastStatus = "Capturadora no encontrada"
                case "recapture-status=unknown": lastStatus = "Estado HDMI no disponible"
                default: continue
                }
                if status == "recapture-status=missing" && stream.isRunning {
                    stream.terminate()
                }
                let elapsed = ProcessInfo.processInfo.systemUptime - started
                report("\(lastStatus) (\(String(format: "%.1f", elapsed)) s).")
            }
            statusCount = statuses.count
            Thread.sleep(forTimeInterval: 0.15)
        }
        if !demux.isRunning && stream.isRunning { stream.terminate() }
        stream.waitUntilExit()
        demux.waitUntilExit()
        guard !isCancelled else { return }
        let output = diagnostic()
        let summary = output.split(separator: "\n").first { $0.hasPrefix("demux:") }
        let counts = summary?.split(separator: ",") ?? []
        let frames = counts.dropFirst().first?.split(separator: " ").first.flatMap { Int($0) } ?? 0
        let samples = summary?.firstMatch(of: /\(([0-9]+) samples\)/).flatMap { Int($0.1) } ?? 0
        guard !output.contains("recapture-status=missing"),
              stream.terminationStatus == 0, demux.terminationStatus == 0,
              frames > 0, samples > 0, let summary else {
            let message = output.contains("recapture-status=missing") || stream.terminationStatus != 0
                ? failureMessage(output) : "No se recibió vídeo y audio de la HD60 S."
            throw ProbeFailure(message + "\n\n" + output)
        }
        report("Captura completada.\n\n" + summary + "\n" + lastStatus)
    }
}

#if VIEWER
final class ViewerVideoView: NSView {
    var toggleFullscreen: (() -> Void)?

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override func makeBackingLayer() -> CALayer {
        CAMetalLayer()
    }

    override func mouseDown(with event: NSEvent) {
        if event.clickCount == 2 { toggleFullscreen?() }
        else { super.mouseDown(with: event) }
    }
}

final class PointerTrackingView: NSView {
    var pointerMoved: (() -> Void)?
    var pointerExited: (() -> Void)?
    private var tracking: NSTrackingArea?

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let tracking { removeTrackingArea(tracking) }
        let area = NSTrackingArea(rect: .zero, options: [.mouseMoved, .mouseEnteredAndExited, .inVisibleRect, .activeAlways],
                                  owner: self, userInfo: nil)
        addTrackingArea(area)
        tracking = area
    }

    override func mouseMoved(with event: NSEvent) { pointerMoved?() }
    override func mouseExited(with event: NSEvent) { pointerExited?() }
}

@MainActor
private final class PowerAssertionController {
    private let mailbox: LatestFrameMailbox
    private let logger = Logger(subsystem: "com.techgallo.recapture.viewer", category: "power")
    private let releaseDelaySeconds: CFTimeInterval = 10.0
    private let freshFrameWindowSeconds: CFTimeInterval = 2.0

    private var assertionID = IOPMAssertionID(kIOPMNullAssertionID)
    private var releaseTask: Task<Void, Never>?
    private var watchdogTask: Task<Void, Never>?
    private var signalActive = false
    private var windowVisible = false
    private var stopped = false

    init(mailbox: LatestFrameMailbox) {
        self.mailbox = mailbox
    }

    private var isEligible: Bool {
        !stopped && signalActive && windowVisible
    }

    private var hasAssertion: Bool {
        assertionID != IOPMAssertionID(kIOPMNullAssertionID)
    }

    func update(signalActive: Bool, windowVisible: Bool) {
        guard !stopped else { return }
        self.signalActive = signalActive
        self.windowVisible = windowVisible
        evaluate()
    }

    func handleValidFrameArrived() {
        guard !stopped else { return }
        evaluate()
    }

    func releaseImmediately() {
        stopped = true
        releaseTask?.cancel()
        releaseTask = nil
        watchdogTask?.cancel()
        watchdogTask = nil
        releaseAssertionNow(reason: "cierre de aplicación")
    }

    private func evaluate() {
        guard !stopped else { return }
        let now = CACurrentMediaTime()
        if isEligible && mailbox.hasRecentValidFrame(within: freshFrameWindowSeconds, now: now) {
            if releaseTask != nil {
                releaseTask?.cancel()
                releaseTask = nil
                logger.notice("Temporizador de liberación de energía cancelado al reanudarse vídeo válido.")
            }
            acquireAssertionIfNeeded()
            startWatchdogIfNeeded()
            return
        }

        if hasAssertion {
            let remainingDelay: CFTimeInterval
            if !isEligible {
                remainingDelay = releaseDelaySeconds
            } else if let age = mailbox.lastValidFrameAge(now: now) {
                remainingDelay = max(0, releaseDelaySeconds - age)
                mailbox.armFrameActivityNotification()
            } else {
                remainingDelay = releaseDelaySeconds
                mailbox.armFrameActivityNotification()
            }
            if remainingDelay <= 0.05 {
                releaseTask?.cancel()
                releaseTask = nil
                watchdogTask?.cancel()
                watchdogTask = nil
                releaseAssertionNow(reason: isEligible ? "sin fotogramas válidos durante 10 s" : "señal inactiva o ventana oculta/minimizada durante 10 s")
            } else {
                scheduleRelease(after: remainingDelay)
            }
        } else {
            releaseTask?.cancel()
            releaseTask = nil
            watchdogTask?.cancel()
            watchdogTask = nil
            if isEligible {
                mailbox.armFrameActivityNotification()
            }
        }
    }

    private func acquireAssertionIfNeeded() {
        guard !hasAssertion else { return }
        var createdID = IOPMAssertionID(kIOPMNullAssertionID)
        let result = IOPMAssertionCreateWithName(
            "PreventUserIdleDisplaySleep" as CFString,
            IOPMAssertionLevel(kIOPMAssertionLevelOn),
            "ReCapture está reproduciendo la entrada HDMI" as CFString,
            &createdID
        )
        if result == kIOReturnSuccess {
            assertionID = createdID
            logger.notice("Aserción de energía adquirida (PreventUserIdleDisplaySleep, id=\(createdID, privacy: .public)).")
        } else {
            logger.error("No se pudo adquirir la aserción de energía IOKit (0x\(String(result, radix: 16), privacy: .public)).")
        }
    }

    private func releaseAssertionNow(reason: String) {
        guard hasAssertion else { return }
        let releasedID = assertionID
        let result = IOPMAssertionRelease(releasedID)
        assertionID = IOPMAssertionID(kIOPMNullAssertionID)
        if result == kIOReturnSuccess {
            logger.notice("Aserción de energía liberada (id=\(releasedID, privacy: .public); motivo: \(reason, privacy: .public)).")
        } else {
            logger.error("Error al liberar aserción de energía id=\(releasedID, privacy: .public): 0x\(String(result, radix: 16), privacy: .public)")
        }
        if isEligible {
            mailbox.armFrameActivityNotification()
        }
    }

    private func scheduleRelease(after delay: CFTimeInterval) {
        guard releaseTask == nil else { return }
        let reason = isEligible
            ? "sin fotogramas válidos durante 10 s"
            : "señal inactiva o ventana oculta/minimizada durante 10 s"
        logger.notice("Aserción de energía programada para liberarse en \(String(format: "%.1f", delay), privacy: .public) s (\(reason, privacy: .public)).")
        releaseTask = Task { [weak self] in
            do {
                try await Task.sleep(for: .seconds(delay))
            } catch {
                return
            }
            guard let self else { return }
            self.releaseTask = nil
            self.watchdogTask?.cancel()
            self.watchdogTask = nil
            if !self.isEligible || !self.mailbox.hasRecentValidFrame(within: self.releaseDelaySeconds) {
                self.releaseAssertionNow(reason: self.isEligible ? "sin fotogramas válidos durante 10 s" : "señal inactiva o ventana oculta/minimizada durante 10 s")
            } else {
                self.evaluate()
            }
        }
    }

    private func startWatchdogIfNeeded() {
        guard watchdogTask == nil, hasAssertion else { return }
        watchdogTask = Task { [weak self] in
            while !Task.isCancelled {
                do {
                    try await Task.sleep(for: .seconds(2))
                } catch {
                    return
                }
                guard let self, !self.stopped else { return }
                if !self.hasAssertion {
                    self.watchdogTask = nil
                    return
                }
                if !self.mailbox.hasRecentValidFrame(within: self.freshFrameWindowSeconds) {
                    self.evaluate()
                    return
                }
            }
        }
    }
}
#endif

@MainActor
final class ProbeWindow: NSObject, NSApplicationDelegate, NSWindowDelegate {
    private let queue = OperationQueue()
    private let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 640, height: 360),
                                  styleMask: [.titled, .closable, .miniaturizable, .resizable],
                                  backing: .buffered, defer: false)
    private let output = NSTextView()
    private let retry = NSButton()
    private var quitting = false
#if VIEWER
    private var mailbox: LatestFrameMailbox?
    private var renderer: VideoRenderer?
    private var audio: AudioPlayback?
    private var powerController: PowerAssertionController?
    private weak var volumeControls: NSVisualEffectView?
    private var hideControlsTask: Task<Void, Never>?
    private var cursorHidden = false
    private var retryTask: Task<Void, Never>?
    private var escapeMonitor: Any?
    private weak var videoView: ViewerVideoView?
    private var videoAspectConstraint: NSLayoutConstraint?
    private var currentAspectRatio: CGFloat = 16.0 / 9.0
    private var transitioningFullscreen = false
    private var signalActive = false
    private var pacingMode: DisplayPacingMode = UserDefaults.standard
        .string(forKey: DisplayPacingMode.defaultsKey)
        .flatMap(DisplayPacingMode.init(rawValue:)) ?? .directLowLatency
    private weak var directLowLatencyMenuItem: NSMenuItem?
    private weak var efficiencyMenuItem: NSMenuItem?
    private weak var lowLatencyMenuItem: NSMenuItem?
    private let status = NSTextField(labelWithString: "Inicializando la HD60 S…")
#endif

    func applicationDidFinishLaunching(_ notification: Notification) {
#if VIEWER
        window.title = "ReCapture"
        window.delegate = self
        window.collectionBehavior.insert(.fullScreenPrimary)
        let view = ViewerVideoView(frame: .zero)
        videoView = view
        view.toggleFullscreen = { [weak self] in self?.toggleFullscreen() }
        escapeMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            guard let self, event.window == self.window, event.keyCode == 53,
                  self.window.styleMask.contains(.fullScreen) else { return event }
            if !event.isARepeat { self.toggleFullscreen() }
            return nil
        }

        guard let metalLayer = view.layer as? CAMetalLayer else {
            window.contentView = NSTextField(labelWithString: "No se pudo inicializar CAMetalLayer.")
            window.makeKeyAndOrderFront(nil)
            return
        }
        metalLayer.device = MTLCreateSystemDefaultDevice()
        metalLayer.pixelFormat = .bgra8Unorm
        metalLayer.framebufferOnly = true
        // The shader outputs SDR RGB with Rec. 709 primaries. Declare the
        // display-referred encoding so ColorSync can match the monitor.
        metalLayer.colorspace = CGColorSpace(name: CGColorSpace.sRGB)
        // Double buffering + non-transactional presentation bounds queued GPU latency.
        metalLayer.maximumDrawableCount = pacingMode.maximumDrawableCount
        metalLayer.presentsWithTransaction = false
        metalLayer.displaySyncEnabled = pacingMode.displaySyncEnabled(isFullscreen: false)
        metalLayer.drawableSize = CGSize(width: LatestFrameMailbox.defaultWidth, height: LatestFrameMailbox.defaultHeight)
        metalLayer.minificationFilter = .linear
        metalLayer.magnificationFilter = .linear
        metalLayer.backgroundColor = CGColor(red: 0, green: 0, blue: 0, alpha: 1)

        do {
            let createdMailbox = LatestFrameMailbox()
            self.mailbox = createdMailbox
            let controller = PowerAssertionController(mailbox: createdMailbox)
            self.powerController = controller
            createdMailbox.setValidFrameActivityHandler { [weak controller] in
                DispatchQueue.main.async {
                    controller?.handleValidFrameArrived()
                }
            }
            renderer = try VideoRenderer(
                metalLayer: metalLayer,
                mailbox: createdMailbox,
                pacingMode: pacingMode,
                screenMaxFPS: currentScreenMaxFPS()
            )
        } catch {
            window.contentView = NSTextField(labelWithString: error.localizedDescription)
            window.makeKeyAndOrderFront(nil)
            return
        }

        do {
            audio = try AudioPlayback()
        } catch {
            Logger(subsystem: "com.techgallo.recapture.viewer", category: "audio")
                .error("No se pudo iniciar la salida de audio: \(error.localizedDescription, privacy: .public)")
        }
        let volumeLabel = NSTextField(labelWithString: "Volumen")
        let slider = NSSlider(value: 1, minValue: 0, maxValue: 1,
                              target: self, action: #selector(changeVolume(_:)))
        slider.setAccessibilityLabel("Volumen de ReCapture")
        slider.isEnabled = audio != nil
        let controls = NSVisualEffectView()
        controls.material = .hudWindow
        controls.blendingMode = .withinWindow
        controls.state = .active
        controls.wantsLayer = true
        controls.layer?.cornerRadius = 8
        controls.layer?.masksToBounds = true
        controls.isHidden = true
        volumeControls = controls
        let infoImage = NSImage(systemSymbolName: "info.circle", accessibilityDescription: "Información")
        let info = NSButton(image: infoImage ?? NSImage(), target: self, action: #selector(showInformation))
        info.isBordered = false
        info.toolTip = "Información y atajos"
        info.setAccessibilityLabel("Información y atajos")
        let volumeStack = NSStackView(views: [volumeLabel, slider, info])
        volumeStack.spacing = 8
        volumeStack.translatesAutoresizingMaskIntoConstraints = false
        controls.addSubview(volumeStack)
        NSLayoutConstraint.activate([
            volumeStack.leadingAnchor.constraint(equalTo: controls.leadingAnchor, constant: 10),
            volumeStack.trailingAnchor.constraint(equalTo: controls.trailingAnchor, constant: -10),
            volumeStack.topAnchor.constraint(equalTo: controls.topAnchor, constant: 6),
            volumeStack.bottomAnchor.constraint(equalTo: controls.bottomAnchor, constant: -6)
        ])
        slider.widthAnchor.constraint(equalToConstant: 110).isActive = true
        status.textColor = .white
        status.alignment = .center
        let content = PointerTrackingView()
        content.wantsLayer = true
        content.layer?.backgroundColor = NSColor.black.cgColor
        content.pointerMoved = { [weak self] in self?.showVolumeControls() }
        content.pointerExited = { [weak self] in self?.restoreCursor() }
        window.acceptsMouseMovedEvents = true
        installViewerMenu()
        for child in [view, status, controls] {
            content.addSubview(child)
            child.translatesAutoresizingMaskIntoConstraints = false
        }
        let fillWidth = view.widthAnchor.constraint(equalTo: content.widthAnchor)
        fillWidth.priority = NSLayoutConstraint.Priority(490)
        let aspectConstraint = view.widthAnchor.constraint(equalTo: view.heightAnchor, multiplier: currentAspectRatio)
        videoAspectConstraint = aspectConstraint
        NSLayoutConstraint.activate([
            fillWidth,
            view.centerXAnchor.constraint(equalTo: content.centerXAnchor),
            view.centerYAnchor.constraint(equalTo: content.centerYAnchor),
            view.widthAnchor.constraint(lessThanOrEqualTo: content.widthAnchor),
            view.heightAnchor.constraint(lessThanOrEqualTo: content.heightAnchor),
            aspectConstraint,
            controls.trailingAnchor.constraint(equalTo: content.trailingAnchor, constant: -12),
            controls.bottomAnchor.constraint(equalTo: content.bottomAnchor, constant: -8),
            status.centerXAnchor.constraint(equalTo: content.centerXAnchor),
            status.centerYAnchor.constraint(equalTo: content.centerYAnchor),
            status.leadingAnchor.constraint(greaterThanOrEqualTo: content.leadingAnchor, constant: 12)
        ])
        window.contentView = content
#else
        window.title = "ReCapture · Diagnóstico USB"
        window.center()
        output.isEditable = false
        output.font = .monospacedSystemFont(ofSize: 13, weight: .regular)
        let scroll = NSScrollView()
        scroll.documentView = output
        scroll.hasVerticalScroller = true
        scroll.borderType = .bezelBorder
        retry.title = "Repetir prueba"
        retry.target = self
        retry.action = #selector(runProbe)

        let content = NSView()
        for view in [scroll, retry] {
            content.addSubview(view)
            view.translatesAutoresizingMaskIntoConstraints = false
        }
        NSLayoutConstraint.activate([
            scroll.topAnchor.constraint(equalTo: content.topAnchor, constant: 16),
            scroll.leadingAnchor.constraint(equalTo: content.leadingAnchor, constant: 16),
            scroll.trailingAnchor.constraint(equalTo: content.trailingAnchor, constant: -16),
            scroll.bottomAnchor.constraint(equalTo: retry.topAnchor, constant: -12),
            retry.trailingAnchor.constraint(equalTo: scroll.trailingAnchor),
            retry.bottomAnchor.constraint(equalTo: content.bottomAnchor, constant: -16)
        ])
        window.contentView = content
#endif
        window.center()
        window.isReleasedWhenClosed = false
        window.makeKeyAndOrderFront(nil)
        runProbe()
    }

#if VIEWER
    private func installViewerMenu() {
        let menu = NSMenu()
        let appItem = NSMenuItem()
        let appMenu = NSMenu()
        appMenu.addItem(withTitle: "Salir de ReCapture", action: #selector(NSApplication.terminate(_:)),
                        keyEquivalent: "q")
        appItem.submenu = appMenu
        menu.addItem(appItem)
        let viewItem = NSMenuItem()
        let viewMenu = NSMenu(title: "Visualización")
        let toggle = viewMenu.addItem(withTitle: "Mostrar u ocultar volumen",
                                      action: #selector(toggleVolumeControls), keyEquivalent: "b")
        toggle.target = self
        let fullscreen = viewMenu.addItem(withTitle: "Alternar pantalla completa",
                                          action: #selector(toggleFullscreen), keyEquivalent: "f")
        fullscreen.keyEquivalentModifierMask = [.control]
        fullscreen.target = self
        viewMenu.addItem(.separator())
        let directItem = viewMenu.addItem(withTitle: "Presentación: Baja latencia directa",
                                          action: #selector(selectDirectLowLatencyPacing), keyEquivalent: "")
        directItem.target = self
        directLowLatencyMenuItem = directItem
        let efficiencyItem = viewMenu.addItem(withTitle: "Presentación: ProMotion Eficiencia (60 Hz)",
                                              action: #selector(selectEfficiencyPacing), keyEquivalent: "")
        efficiencyItem.target = self
        efficiencyMenuItem = efficiencyItem
        let lowLatencyItem = viewMenu.addItem(withTitle: "Presentación: ProMotion Latencia mínima (120 Hz)",
                                              action: #selector(selectLowLatencyPacing), keyEquivalent: "")
        lowLatencyItem.target = self
        lowLatencyMenuItem = lowLatencyItem
        updatePacingMenuState()
        viewItem.submenu = viewMenu
        menu.addItem(viewItem)
        NSApp.mainMenu = menu
    }

    private func currentScreenMaxFPS() -> Int {
        window.screen?.maximumFramesPerSecond ?? NSScreen.main?.maximumFramesPerSecond ?? 60
    }

    private func updatePacingMenuState() {
        directLowLatencyMenuItem?.state = pacingMode == .directLowLatency ? .on : .off
        efficiencyMenuItem?.state = pacingMode == .displayLinkEfficiency ? .on : .off
        lowLatencyMenuItem?.state = pacingMode == .displayLinkLowLatency ? .on : .off
    }

    private func setPacingMode(_ mode: DisplayPacingMode) {
        pacingMode = mode
        UserDefaults.standard.set(mode.rawValue, forKey: DisplayPacingMode.defaultsKey)
        updatePacingMenuState()
        updateRenderState()
    }

    @objc private func selectDirectLowLatencyPacing() { setPacingMode(.directLowLatency) }
    @objc private func selectEfficiencyPacing() { setPacingMode(.displayLinkEfficiency) }
    @objc private func selectLowLatencyPacing() { setPacingMode(.displayLinkLowLatency) }

    @objc private func toggleFullscreen() {
        guard !transitioningFullscreen else { return }
        window.toggleFullScreen(nil)
    }

    func windowWillEnterFullScreen(_ notification: Notification) { beginFullscreenTransition() }
    func windowWillExitFullScreen(_ notification: Notification) { beginFullscreenTransition() }
    func windowDidEnterFullScreen(_ notification: Notification) { endFullscreenTransition() }
    func windowDidExitFullScreen(_ notification: Notification) { endFullscreenTransition() }
    func windowDidFailToEnterFullScreen(_ window: NSWindow) { endFullscreenTransition() }
    func windowDidFailToExitFullScreen(_ window: NSWindow) { endFullscreenTransition() }
    func windowDidChangeOcclusionState(_ notification: Notification) { updateRenderState() }
    func windowDidMiniaturize(_ notification: Notification) { updateRenderState() }
    func windowDidDeminiaturize(_ notification: Notification) { updateRenderState() }
    func applicationDidHide(_ notification: Notification) { updateRenderState() }
    func applicationDidUnhide(_ notification: Notification) { updateRenderState() }
    func windowDidChangeScreen(_ notification: Notification) {
        updateRenderState()
    }

    private func beginFullscreenTransition() {
        restoreCursor()
        transitioningFullscreen = true
        updateRenderState()
    }

    private func endFullscreenTransition() {
        transitioningFullscreen = false
        updateRenderState()
    }

    private func updateRenderState() {
        let windowVisible = !window.isMiniaturized
            && window.isVisible
            && !NSApp.isHidden
            && window.occlusionState.contains(.visible)
        let shouldRender = signalActive
            && !transitioningFullscreen
            && !(videoView?.isHidden ?? true)
            && windowVisible
        renderer?.configurePresentation(
            enabled: shouldRender,
            mode: pacingMode,
            screenMaxFPS: currentScreenMaxFPS(),
            isFullscreen: window.styleMask.contains(.fullScreen)
        )
        powerController?.update(signalActive: signalActive, windowVisible: windowVisible)
    }

    private func setViewerSignal(_ visible: Bool) {
        signalActive = visible
        status.isHidden = visible
        videoView?.isHidden = !visible
        audio?.setSignalActive(visible)
        updateRenderState()
    }

    private func applyVideoFormatChange(_ format: HD60SVideoFormat) {
        if format.resolutionChanged {
            audio?.resetBuffer()
        }
        let aspectW = format.aspectWidth > 0 ? CGFloat(format.aspectWidth) : CGFloat(format.width)
        let aspectH = format.aspectHeight > 0 ? CGFloat(format.aspectHeight) : CGFloat(format.height)
        let newRatio = aspectW / max(aspectH, 1)
        if abs(newRatio - currentAspectRatio) > 0.01, let videoView {
            currentAspectRatio = newRatio
            videoAspectConstraint?.isActive = false
            let updated = videoView.widthAnchor.constraint(equalTo: videoView.heightAnchor, multiplier: newRatio)
            updated.isActive = true
            videoAspectConstraint = updated
        }
        let roundedFPS = Int(format.nominalFPS.rounded())
        Logger(subsystem: "com.techgallo.recapture.viewer", category: "video")
            .notice("Formato HDMI: \(format.width, privacy: .public)x\(format.height, privacy: .public) @ \(roundedFPS, privacy: .public) Hz (aspecto \(Int(aspectW), privacy: .public):\(Int(aspectH), privacy: .public)).")
    }

    private func scheduleCaptureRetry() {
        retryTask = Task { [weak self] in
            do { try await Task.sleep(for: .seconds(3)) }
            catch { return }
            self?.runProbe()
        }
    }

    func windowDidResignKey(_ notification: Notification) { restoreCursor() }

    private func restoreCursor() {
        guard cursorHidden else { return }
        NSCursor.unhide()
        cursorHidden = false
    }

    private func hideVolumeControls() {
        volumeControls?.isHidden = true
        guard !cursorHidden, window.isKeyWindow, window.attachedSheet == nil,
              let content = window.contentView else { return }
        let pointer = content.convert(window.mouseLocationOutsideOfEventStream, from: nil)
        guard content.bounds.contains(pointer) else { return }
        NSCursor.hide()
        cursorHidden = true
    }

    private func showVolumeControls() {
        restoreCursor()
        volumeControls?.isHidden = false
        hideControlsTask?.cancel()
        hideControlsTask = Task { [weak self] in
            do { try await Task.sleep(for: .seconds(3)) }
            catch { return }
            self?.hideVolumeControls()
        }
    }

    @objc private func toggleVolumeControls() {
        guard let volumeControls else { return }
        if volumeControls.isHidden {
            showVolumeControls()
        } else {
            hideControlsTask?.cancel()
            hideVolumeControls()
        }
    }

    @objc private func showInformation() {
        guard window.attachedSheet == nil else { return }
        restoreCursor()
        hideControlsTask?.cancel()
        let metadata = Bundle.main
        let name = metadata.object(forInfoDictionaryKey: "CFBundleName") as? String ?? "ReCapture"
        let version = metadata.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? ""
        let copyright = metadata.object(forInfoDictionaryKey: "NSHumanReadableCopyright") as? String ?? ""
        let alert = NSAlert()
        alert.messageText = name
        alert.informativeText = """
        Versión \(version)
        \(copyright)

        Doble clic o ⌃F · Alternar pantalla completa
        Esc · Salir de pantalla completa
        ⌘B · Mostrar u ocultar la barra
        ⌘Q · Salir de ReCapture
        """
        alert.addButton(withTitle: "Cerrar")
        alert.beginSheetModal(for: window) { [weak self] _ in
            self?.showVolumeControls()
        }
    }

    @objc private func changeVolume(_ sender: NSSlider) {
        audio?.setVolume(sender.floatValue)
        showVolumeControls()
    }
#endif

    @objc private func runProbe() {
        retry.isEnabled = false
        output.string = "Inicializando la HD60 S…"
#if VIEWER
        setViewerSignal(false)
        let probe = CaptureProbe(
            seconds: 0,
            video: mailbox,
            renderer: renderer,
            audio: audio,
            onFormatChanged: { [weak self] format in
                DispatchQueue.main.async {
                    self?.applyVideoFormatChange(format)
                }
            }
        ) { [weak self] message in
            DispatchQueue.main.async {
                let headline = message.split(separator: "\n").first.map(String.init) ?? ""
                self?.status.stringValue = headline
                self?.setViewerSignal(headline.hasPrefix("Señal HDMI activa")
                                      || headline.hasPrefix("Estado HDMI no disponible"))
                let logger = Logger(subsystem: "com.techgallo.recapture.probe", category: "capture")
                let logLine = message.split(separator: "\n").prefix(2).joined(separator: " ")
                logger.notice("\(logLine, privacy: .public)")
            }
        }
#else
        let arguments = ProcessInfo.processInfo.arguments
        let duration = min(max(arguments.dropFirst().first.flatMap(Int.init) ?? 4, 2), 120)
        let probe = CaptureProbe(seconds: duration, video: nil, audio: nil) { [weak self] message in
            DispatchQueue.main.async {
                self?.output.string = message
                let logger = Logger(subsystem: "com.techgallo.recapture.probe", category: "capture")
                let logLine = message.split(separator: "\n").prefix(2).joined(separator: " ")
                logger.notice("\(logLine, privacy: .public)")
            }
        }
#endif
        probe.completionBlock = { [weak self] in
            DispatchQueue.main.async {
                guard let self else { return }
                if self.quitting {
                    NSApp.reply(toApplicationShouldTerminate: true)
                } else {
                    self.retry.isEnabled = true
#if VIEWER
                    self.scheduleCaptureRetry()
#endif
                }
            }
        }
        queue.addOperation(probe)
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
#if VIEWER
        retryTask?.cancel()
        hideControlsTask?.cancel()
        renderer?.stop()
        powerController?.releaseImmediately()
        restoreCursor()
        if let escapeMonitor { NSEvent.removeMonitor(escapeMonitor) }
        escapeMonitor = nil
#endif
        guard !retry.isEnabled else { return .terminateNow }
        quitting = true
        queue.cancelAllOperations()
        return .terminateLater
    }
}

@main
struct ReCaptureApplication {
    @MainActor
    static func main() {
        let application = NSApplication.shared
        let delegate = ProbeWindow()
        application.delegate = delegate
        application.setActivationPolicy(.regular)
        application.run()
    }
}
