import AppKit
import MetalKit
import OSLog

struct ProbeFailure: LocalizedError {
    let errorDescription: String?
    init(_ message: String) { errorDescription = message }
}

final class CaptureProbe: Operation, @unchecked Sendable {
    private let report: @Sendable (String) -> Void
    private let seconds: Int
    private let video: LatestVideoFrame?
    private let audio: AudioPlayback?
    private let lock = NSLock()
    private var processes: [Process] = []

    init(seconds: Int, video: LatestVideoFrame? = nil, audio: AudioPlayback? = nil, report: @escaping @Sendable (String) -> Void) {
        self.seconds = seconds
        self.video = video
        self.audio = audio
        self.report = report
    }

    override func cancel() {
        lock.lock()
        defer { lock.unlock() }
        super.cancel()
        for process in processes where process.isRunning {
            process.terminate()
        }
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
        let decoded = Pipe()
        let pcmPath = scratch.appendingPathComponent("audio.pcm").path
        var pcmAnchor: Int32 = -1
        var pcmReader: FileHandle?
        defer { if pcmAnchor >= 0 { close(pcmAnchor) } }
        if audio != nil {
            guard mkfifo(pcmPath, 0o600) == 0 else {
                throw ProbeFailure("No se pudo crear la tubería de audio.")
            }
            // Keep a writer open until demux exits so startup cannot produce EOF.
            pcmAnchor = open(pcmPath, O_RDWR | O_CLOEXEC)
            guard pcmAnchor >= 0 else {
                throw ProbeFailure("No se pudo preparar la tubería de audio.")
            }
            let input = open(pcmPath, O_RDONLY | O_CLOEXEC)
            guard input >= 0 else {
                throw ProbeFailure("No se pudo abrir la tubería de audio.")
            }
            pcmReader = FileHandle(fileDescriptor: input, closeOnDealloc: true)
        }
        demux.arguments = ["--video", video == nil ? "/dev/null" : "-",
                           "--audio", audio == nil ? "/dev/null" : pcmPath]
        if audio != nil { demux.arguments?.append("--live-pcm") }
        if video != nil {
            demux.arguments?.append("--latest-video")
            demux.standardOutput = decoded
        }
        demux.standardInput = raw
        demux.standardError = log
        try launch(demux)
        let reader = DispatchGroup()
        if let video {
            reader.enter()
            DispatchQueue.global(qos: .userInitiated).async {
                defer { reader.leave() }
                do {
                    try video.readFrames(from: decoded.fileHandleForReading)
                } catch {
                    Logger(subsystem: "com.techgallo.recapture.viewer", category: "video")
                        .error("Se interrumpió la lectura de vídeo.")
                }
            }
        }
        if let pcmReader, let audio {
            reader.enter()
            DispatchQueue.global(qos: .userInitiated).async {
                defer { reader.leave() }
                do {
                    try audio.readPackets(from: pcmReader)
                } catch {
                    Logger(subsystem: "com.techgallo.recapture.viewer", category: "audio")
                        .error("Se interrumpió la lectura de audio.")
                }
            }
        }
        defer {
            if pcmAnchor >= 0 {
                close(pcmAnchor)
                pcmAnchor = -1
            }
            reader.wait()
        }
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
final class ViewerVideoView: MTKView {
    var toggleFullscreen: (() -> Void)?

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
    private let frames = LatestVideoFrame()
    private var renderer: VideoRenderer?
    private var audio: AudioPlayback?
    private weak var volumeControls: NSVisualEffectView?
    private var hideControlsTask: Task<Void, Never>?
    private var cursorHidden = false
    private var playbackActivity: NSObjectProtocol?
    private var retryTask: Task<Void, Never>?
    private var escapeMonitor: Any?
    private weak var videoView: MTKView?
    private var transitioningFullscreen = false
    private let status = NSTextField(labelWithString: "Inicializando la HD60 S…")
#endif

    func applicationDidFinishLaunching(_ notification: Notification) {
#if VIEWER
        window.title = "ReCapture"
        window.delegate = self
        window.collectionBehavior.insert(.fullScreenPrimary)
        let view = ViewerVideoView(frame: .zero, device: MTLCreateSystemDefaultDevice())
        videoView = view
        view.toggleFullscreen = { [weak self] in self?.toggleFullscreen() }
        escapeMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            guard let self, event.window == self.window, event.keyCode == 53,
                  self.window.styleMask.contains(.fullScreen) else { return event }
            if !event.isARepeat { self.toggleFullscreen() }
            return nil
        }
        view.clearColor = MTLClearColorMake(0, 0, 0, 1)
        view.isPaused = true
        view.enableSetNeedsDisplay = false
        if let layer = view.layer as? CAMetalLayer {
            // The shader outputs SDR RGB with Rec. 709 primaries. Declare the
            // display-referred encoding so ColorSync can match the monitor.
            layer.colorspace = CGColorSpace(name: CGColorSpace.sRGB)
            // Give the compositor a spare drawable while keeping one GPU
            // submission and the newest captured frame in the viewer.
            layer.maximumDrawableCount = 3
            layer.minificationFilter = .linear
            layer.magnificationFilter = .linear
        }
        frames.setDrawHandler { [weak self, weak view] in
            guard let self, let view, !self.transitioningFullscreen, !view.isHidden,
                  !self.window.isMiniaturized, self.window.occlusionState.contains(.visible) else { return }
            self.setPlaybackAwake(true)
            view.draw()
        }
        view.autoResizeDrawable = false
        view.drawableSize = CGSize(width: LatestVideoFrame.width, height: LatestVideoFrame.height)
        do {
            renderer = try VideoRenderer(view: view, frames: frames)
        } catch {
            window.contentView = NSTextField(labelWithString: error.localizedDescription)
            window.makeKeyAndOrderFront(nil)
            return
        }
        view.delegate = renderer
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
        fillWidth.priority = .defaultHigh
        NSLayoutConstraint.activate([
            fillWidth,
            view.centerXAnchor.constraint(equalTo: content.centerXAnchor),
            view.centerYAnchor.constraint(equalTo: content.centerYAnchor),
            view.widthAnchor.constraint(lessThanOrEqualTo: content.widthAnchor),
            view.heightAnchor.constraint(lessThanOrEqualTo: content.heightAnchor),
            view.widthAnchor.constraint(equalTo: view.heightAnchor, multiplier: 16.0 / 9.0),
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
        viewItem.submenu = viewMenu
        menu.addItem(viewItem)
        NSApp.mainMenu = menu
    }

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

    private func beginFullscreenTransition() {
        restoreCursor()
        transitioningFullscreen = true
    }

    private func endFullscreenTransition() {
        transitioningFullscreen = false
    }

    private func setViewerSignal(_ visible: Bool) {
        status.isHidden = visible
        videoView?.isHidden = !visible
        audio?.setSignalActive(visible)
        if !visible { setPlaybackAwake(false) }
    }

    private func setPlaybackAwake(_ awake: Bool) {
        if awake {
            guard playbackActivity == nil else { return }
            playbackActivity = ProcessInfo.processInfo.beginActivity(
                options: [.idleSystemSleepDisabled, .idleDisplaySleepDisabled],
                reason: "ReCapture está reproduciendo la entrada HDMI"
            )
        } else if let playbackActivity {
            ProcessInfo.processInfo.endActivity(playbackActivity)
            self.playbackActivity = nil
        }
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
        let video: LatestVideoFrame? = frames
        let duration = 0
        let playback = audio
#else
        let video: LatestVideoFrame? = nil
        let playback: AudioPlayback? = nil
        let arguments = ProcessInfo.processInfo.arguments
        let duration = min(max(arguments.dropFirst().first.flatMap(Int.init) ?? 4, 2), 120)
#endif
        let probe = CaptureProbe(seconds: duration, video: video, audio: playback) { [weak self] message in
            DispatchQueue.main.async {
#if VIEWER
                let headline = message.split(separator: "\n").first.map(String.init) ?? ""
                self?.status.stringValue = headline
                self?.setViewerSignal(headline.hasPrefix("Señal HDMI activa")
                                      || headline.hasPrefix("Estado HDMI no disponible"))
#else
                self?.output.string = message
#endif
                let logger = Logger(subsystem: "com.techgallo.recapture.probe", category: "capture")
                let logLine = message.split(separator: "\n").prefix(2).joined(separator: " ")
                logger.notice("\(logLine, privacy: .public)")
            }
        }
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
        setPlaybackAwake(false)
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
