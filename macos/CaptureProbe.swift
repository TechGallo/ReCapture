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
    let onDiagnosticsChanged: @Sendable (HD60SUSBDiagnostics) -> Void
    let onCodecAudit: @Sendable (HD60SCodecAudit) -> Void
    let started: CFTimeInterval

    init(
        mailbox: LatestFrameMailbox,
        renderer: VideoRenderer?,
        audio: AudioPlayback?,
        onFormatChanged: @escaping @Sendable (HD60SVideoFormat) -> Void,
        onDiagnosticsChanged: @escaping @Sendable (HD60SUSBDiagnostics) -> Void,
        onCodecAudit: @escaping @Sendable (HD60SCodecAudit) -> Void,
        report: @escaping @Sendable (String) -> Void
    ) {
        self.mailbox = mailbox
        self.renderer = renderer
        self.audio = audio
        self.onFormatChanged = onFormatChanged
        self.onDiagnosticsChanged = onDiagnosticsChanged
        self.onCodecAudit = onCodecAudit
        self.report = report
        self.started = ProcessInfo.processInfo.systemUptime
    }
}
#endif

private struct ParsedUSBDeviceInfo {
    var vendorId: UInt16 = 0x0FD9
    var productId: UInt16 = 0
    var generation: Int = 0
    var rxChip: String = ""
    var speed: Int = -1

    var generationLabel: String {
        switch generation {
        case 1: return "Gen 1 MST3367"
        case 2: return "Gen 2 IT6802E"
        default: return rxChip.isEmpty ? "Desconocida" : rxChip
        }
    }

    var speedLabel: String {
        switch speed {
        case 0: return "Low Speed (USB 1.0)"
        case 1: return "Full Speed (USB 1.1)"
        case 2: return "High Speed (USB 2.0)"
        case 3: return "SuperSpeed (USB 3.0)"
        case 4: return "SuperSpeed+ (USB 3.1/3.2)"
        default: return "Desconocida"
        }
    }

    var isSuperSpeed: Bool { speed >= 3 }
}

private struct ParsedUSBStats {
    var mode: String = ""
    var alt: Int = 2
    var transfers: UInt64 = 0
    var errors: UInt64 = 0
    var bytes: UInt64 = 0
}

final class CaptureProbe: Operation, @unchecked Sendable {
    private let report: @Sendable (String) -> Void
    private let seconds: Int
    private let useUSBBulk: Bool
    private let video: LatestFrameMailbox?
    private let audio: AudioPlayback?
    private let lock = NSLock()
    private var processes: [Process] = []
    #if VIEWER
    private let renderer: VideoRenderer?
    private let initialAudioInput: HD60SAudioInputMode
    private let skipBringupIfAwake: Bool
    private let onFormatChanged: @Sendable (HD60SVideoFormat) -> Void
    private let onDiagnosticsChanged: @Sendable (HD60SUSBDiagnostics) -> Void
    private let onCodecAudit: @Sendable (HD60SCodecAudit) -> Void
    private var streamSession: OpaquePointer?
    #endif

    #if VIEWER
    init(
        seconds: Int,
        useUSBBulk: Bool = false,
        initialAudioInput: HD60SAudioInputMode = .hdmi,
        skipBringupIfAwake: Bool = false,
        video: LatestFrameMailbox? = nil,
        renderer: VideoRenderer? = nil,
        audio: AudioPlayback? = nil,
        onFormatChanged: @escaping @Sendable (HD60SVideoFormat) -> Void = { _ in },
        onDiagnosticsChanged: @escaping @Sendable (HD60SUSBDiagnostics) -> Void = { _ in },
        onCodecAudit: @escaping @Sendable (HD60SCodecAudit) -> Void = { _ in },
        report: @escaping @Sendable (String) -> Void
    ) {
        self.seconds = seconds
        self.useUSBBulk = useUSBBulk
        self.initialAudioInput = initialAudioInput
        self.skipBringupIfAwake = skipBringupIfAwake
        self.video = video
        self.renderer = renderer
        self.audio = audio
        self.onFormatChanged = onFormatChanged
        self.onDiagnosticsChanged = onDiagnosticsChanged
        self.onCodecAudit = onCodecAudit
        self.report = report
    }

    func setAudioInput(_ mode: HD60SAudioInputMode) {
        lock.lock()
        let session = streamSession
        lock.unlock()
        if let session {
            hd60s_stream_set_audio_input(session, mode.cValue)
        }
    }

    func currentDiagnostics() -> HD60SUSBDiagnostics? {
        lock.lock()
        let session = streamSession
        lock.unlock()
        guard let session else { return nil }
        var diag = HD60SUSBDiagnostics()
        return hd60s_stream_get_diagnostics(session, &diag) ? diag : nil
    }
    #else
    init(
        seconds: Int,
        useUSBBulk: Bool = false,
        video: LatestFrameMailbox? = nil,
        audio: AudioPlayback? = nil,
        report: @escaping @Sendable (String) -> Void
    ) {
        self.seconds = seconds
        self.useUSBBulk = useUSBBulk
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
            onDiagnosticsChanged: onDiagnosticsChanged,
            onCodecAudit: onCodecAudit,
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
            case "usb2": headline = "⚠️ Enlace USB 2.0 detectado: usa un cable y puerto USB 3.0 SuperSpeed"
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
        callbacks.onDiagnosticsChanged = { rawCtx, diag in
            guard let rawCtx else { return }
            let context = Unmanaged<StreamCallbackContext>.fromOpaque(rawCtx).takeUnretainedValue()
            context.onDiagnosticsChanged(diag)
        }
        callbacks.onCodecAudit = { rawCtx, audit in
            guard let rawCtx else { return }
            let context = Unmanaged<StreamCallbackContext>.fromOpaque(rawCtx).takeUnretainedValue()
            context.onCodecAudit(audit)
        }

        let config = HD60SStreamConfig(
            transportMode: useUSBBulk ? HD60S_TRANSPORT_BULK : HD60S_TRANSPORT_ISOC,
            audioInput: initialAudioInput.cValue
        )
        guard let session = hd60s_stream_create_with_config(callbacks, config) else {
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
        case HD60S_STREAM_USB2_LIMITED:
            throw ProbeFailure("⚠️ Enlace USB 2.0 detectado: la HD60 S requiere un puerto y cable USB 3.0 SuperSpeed.")
        case HD60S_STREAM_ERROR:
            throw ProbeFailure("No se recibió vídeo y audio de la HD60 S.")
        default:
            break
        }
    }
    #endif

    private static func parseDeviceInfo(from output: String) -> ParsedUSBDeviceInfo? {
        guard let line = output.split(separator: "\n").last(where: { $0.hasPrefix("recapture-device=") }) else {
            return nil
        }
        let payload = line.dropFirst("recapture-device=".count)
        var info = ParsedUSBDeviceInfo()
        for pair in payload.split(separator: ",") {
            let kv = pair.split(separator: ":", maxSplits: 1)
            guard kv.count == 2 else { continue }
            let key = kv[0]
            let val = String(kv[1])
            switch key {
            case "vid": info.vendorId = UInt16(val.replacingOccurrences(of: "0x", with: ""), radix: 16) ?? 0x0FD9
            case "pid": info.productId = UInt16(val.replacingOccurrences(of: "0x", with: ""), radix: 16) ?? 0
            case "gen": info.generation = Int(val) ?? 0
            case "rx": info.rxChip = val
            case "speed": info.speed = Int(val) ?? -1
            default: break
            }
        }
        return info
    }

    private static func parseUSBStats(from output: String) -> ParsedUSBStats? {
        guard let line = output.split(separator: "\n").last(where: { $0.hasPrefix("recapture-usb-stats=") }) else {
            return nil
        }
        let payload = line.dropFirst("recapture-usb-stats=".count)
        var stats = ParsedUSBStats()
        for pair in payload.split(separator: ",") {
            let kv = pair.split(separator: ":", maxSplits: 1)
            guard kv.count == 2 else { continue }
            let key = kv[0]
            let val = String(kv[1])
            switch key {
            case "mode": stats.mode = val
            case "alt": stats.alt = Int(val) ?? 2
            case "transfers": stats.transfers = UInt64(val) ?? 0
            case "errors": stats.errors = UInt64(val) ?? 0
            case "bytes": stats.bytes = UInt64(val) ?? 0
            default: break
            }
        }
        return stats
    }

    private static func formatProbeUSBDiagnostic(device: ParsedUSBDeviceInfo?, stats: ParsedUSBStats?, useBulk: Bool) -> String {
        var lines: [String] = []
        if let device, device.productId != 0 {
            let vidHex = String(format: "0x%04X", device.vendorId)
            let pidHex = String(format: "0x%04X", device.productId)
            lines.append("Dispositivo: Elgato HD60 S (VID \(vidHex) · PID \(pidHex))")
            lines.append("Generación: \(device.generationLabel)")
            if device.speed >= 0 && !device.isSuperSpeed {
                lines.append("⚠️ ALERTA USB 2.0: Velocidad negociada \(device.speedLabel). Usa un cable y puerto USB 3.0 SuperSpeed.")
            } else {
                lines.append("Velocidad física USB: \(device.speedLabel)")
            }
        } else {
            lines.append("Dispositivo: Elgato HD60 S (VID 0x0FD9)")
        }

        if let stats {
            let modeLabel = (stats.mode == "bulk" || stats.alt == 4)
                ? "Bulk (interfaz alt 4 · corrección de errores)"
                : "Isócrono (interfaz alt \(stats.alt))"
            lines.append("Transporte activo: \(modeLabel)")
            lines.append("Transferencias USB: \(stats.transfers) · Errores USB: \(stats.errors)")
        } else {
            let modeLabel = useBulk
                ? "Bulk (interfaz alt 4 · corrección de errores)"
                : "Isócrono (interfaz alt 2)"
            lines.append("Transporte configurado: \(modeLabel)")
        }
        return lines.joined(separator: "\n")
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
            if output.contains("recapture-status=usb2") {
                return "⚠️ Enlace USB 2.0 detectado: la HD60 S requiere un cable y puerto USB 3.0 SuperSpeed."
            }
            return "No se puede iniciar la captura."
        }
        func diagnostic() -> String {
            autoreleasepool { (try? String(contentsOf: logURL, encoding: .utf8)) ?? "" }
        }

        #if VIEWER
        if skipBringupIfAwake, let video {
            report("Conmutando transporte USB…")
            do {
                try runViewerStream(mailbox: video)
                return
            } catch let failure as ProbeFailure where
                failure.errorDescription == "No se recibió vídeo y audio de la HD60 S." {
                guard !isCancelled else { return }
                report("Inicializando la HD60 S…")
            }
        }
        #endif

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
        let initOutput = diagnostic()
        let parsedInitDevice = Self.parseDeviceInfo(from: initOutput)
        if let parsedInitDevice, parsedInitDevice.speed >= 0 && !parsedInitDevice.isSuperSpeed {
            let usbHeader = Self.formatProbeUSBDiagnostic(device: parsedInitDevice, stats: nil, useBulk: useUSBBulk)
            throw ProbeFailure("⚠️ Enlace USB 2.0 detectado: conecta la HD60 S a un puerto USB 3.0 SuperSpeed.\n\n" + usbHeader)
        }
        guard initialize.terminationStatus == 0 else {
            throw ProbeFailure(failureMessage(initOutput) + "\n\n" + initOutput)
        }

        #if VIEWER
        if let video {
            report("Abriendo el vídeo…")
            try runViewerStream(mailbox: video)
            return
        }
        #endif

        let transportTitle = useUSBBulk ? "Bulk" : "Isócrono"
        report(seconds == 0 ? "Abriendo el vídeo (\(transportTitle))…" : "Capturando vídeo y audio (\(transportTitle)) durante \(seconds) s…")
        let raw = Pipe()
        let stream = Process()
        stream.executableURL = tools.appendingPathComponent("start")
        stream.currentDirectoryURL = tools
        // Keep the driver's stdout diagnostics separate from the raw stream.
        stream.arguments = ["stream", String(seconds), "/dev/fd/2", "--exclusive", "--report-hdmi", "--alt", useUSBBulk ? "4" : "2"]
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
                case "recapture-status=usb2": lastStatus = "⚠️ Enlace USB 2.0 detectado (se requiere USB 3.0 SuperSpeed)"
                case "recapture-status=unknown": lastStatus = "Estado HDMI no disponible"
                default: continue
                }
                if (status == "recapture-status=missing" || status == "recapture-status=usb2") && stream.isRunning {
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
        let parsedDevice = Self.parseDeviceInfo(from: output) ?? parsedInitDevice
        let parsedStats = Self.parseUSBStats(from: output)
        let usbSummary = Self.formatProbeUSBDiagnostic(device: parsedDevice, stats: parsedStats, useBulk: useUSBBulk)
        let summary = output.split(separator: "\n").first { $0.hasPrefix("demux:") }
        let counts = summary?.split(separator: ",") ?? []
        let frames = counts.dropFirst().first?.split(separator: " ").first.flatMap { Int($0) } ?? 0
        let samples = summary?.firstMatch(of: /\(([0-9]+) samples\)/).flatMap { Int($0.1) } ?? 0
        guard !output.contains("recapture-status=missing"),
              !output.contains("recapture-status=usb2"),
              stream.terminationStatus == 0, demux.terminationStatus == 0,
              frames > 0, samples > 0, let summary else {
            let message = output.contains("recapture-status=missing") || output.contains("recapture-status=usb2") || stream.terminationStatus != 0
                ? failureMessage(output) : "No se recibió vídeo y audio de la HD60 S."
            throw ProbeFailure(message + "\n\n" + usbSummary + "\n\n" + output)
        }
        report("Captura completada.\n\n" + usbSummary + "\n\n" + summary + "\n" + lastStatus)
    }
}

#if VIEWER
final class ViewerVideoView: NSView {
    var toggleFullscreen: (() -> Void)?
    var contextMenuProvider: (() -> NSMenu?)?
    var handleEdgeResize: ((NSEvent) -> Bool)?
    var handleInteriorDrag: ((NSEvent) -> Void)?

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override var mouseDownCanMoveWindow: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override func makeBackingLayer() -> CALayer {
        CAMetalLayer()
    }

    override func menu(for event: NSEvent) -> NSMenu? {
        contextMenuProvider?()
    }

    override func mouseDown(with event: NSEvent) {
        if !NSApp.isActive {
            NSApp.activate()
        }
        if let window, !window.isKeyWindow {
            window.makeKeyAndOrderFront(nil)
        }
        if event.clickCount == 1, handleEdgeResize?(event) == true {
            return
        }
        if event.clickCount == 2 {
            toggleFullscreen?()
        } else if let window, !window.styleMask.contains(.fullScreen) {
            handleInteriorDrag?(event)
        } else {
            super.mouseDown(with: event)
        }
    }
}

final class PointerTrackingView: NSView {
    var pointerMoved: (() -> Void)?
    var pointerExited: (() -> Void)?
    var toggleFullscreen: (() -> Void)?
    var contextMenuProvider: (() -> NSMenu?)?
    var onBoundsWidthChanged: ((CGFloat) -> Void)?
    var updateHoverCursor: ((NSPoint) -> Void)?
    var handleEdgeResize: ((NSEvent) -> Bool)?
    var handleInteriorDrag: ((NSEvent) -> Void)?
    private var tracking: NSTrackingArea?
    private var lastReportedWidth: CGFloat = -1

    override var mouseDownCanMoveWindow: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override func layout() {
        super.layout()
        let width = bounds.width
        if abs(width - lastReportedWidth) > 0.5 {
            lastReportedWidth = width
            onBoundsWidthChanged?(width)
        }
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let tracking { removeTrackingArea(tracking) }
        let area = NSTrackingArea(rect: .zero, options: [.mouseMoved, .mouseEnteredAndExited, .cursorUpdate, .inVisibleRect, .activeAlways],
                                  owner: self, userInfo: nil)
        addTrackingArea(area)
        tracking = area
    }

    override func menu(for event: NSEvent) -> NSMenu? {
        contextMenuProvider?()
    }

    override func mouseDown(with event: NSEvent) {
        if !NSApp.isActive {
            NSApp.activate()
        }
        if let window, !window.isKeyWindow {
            window.makeKeyAndOrderFront(nil)
        }
        if event.clickCount == 1, handleEdgeResize?(event) == true {
            return
        }
        if event.clickCount == 2 {
            toggleFullscreen?()
        } else if let window, !window.styleMask.contains(.fullScreen) {
            handleInteriorDrag?(event)
        } else {
            super.mouseDown(with: event)
        }
    }

    override func cursorUpdate(with event: NSEvent) {
        updateHoverCursor?(event.locationInWindow)
    }

    override func mouseMoved(with event: NSEvent) {
        pointerMoved?()
        updateHoverCursor?(event.locationInWindow)
    }

    override func mouseExited(with event: NSEvent) {
        NSCursor.arrow.set()
        pointerExited?()
    }
}

@MainActor
private final class PowerAssertionController {
    var onVideoFeedActiveChanged: ((Bool) -> Void)?

    private let mailbox: LatestFrameMailbox
    private let logger = Logger(subsystem: "com.techgallo.recapture.viewer", category: "power")
    private let releaseDelaySeconds: CFTimeInterval = 10.0
    private let freshFrameWindowSeconds: CFTimeInterval = 2.0

    private var assertionID = IOPMAssertionID(kIOPMNullAssertionID)
    private var releaseTask: Task<Void, Never>?
    private var watchdogTask: Task<Void, Never>?
    private var videoTimeoutWatchdogTask: Task<Void, Never>?
    private var signalActive = false
    private var windowVisible = false
    private var videoFeedActive = false
    private var signalActivatedAt: CFTimeInterval = 0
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
        let signalChanged = self.signalActive != signalActive
        self.signalActive = signalActive
        self.windowVisible = windowVisible
        if signalChanged {
            if signalActive {
                signalActivatedAt = CACurrentMediaTime()
                setVideoFeedActive(true)
                startVideoTimeoutWatchdog()
            } else {
                videoTimeoutWatchdogTask?.cancel()
                videoTimeoutWatchdogTask = nil
                setVideoFeedActive(false)
            }
        }
        evaluate()
    }

    func handleValidFrameArrived() {
        guard !stopped else { return }
        if signalActive && !videoFeedActive {
            setVideoFeedActive(true)
            startVideoTimeoutWatchdog()
        }
        evaluate()
    }

    func releaseImmediately() {
        stopped = true
        releaseTask?.cancel()
        releaseTask = nil
        watchdogTask?.cancel()
        watchdogTask = nil
        videoTimeoutWatchdogTask?.cancel()
        videoTimeoutWatchdogTask = nil
        videoFeedActive = false
        onVideoFeedActiveChanged = nil
        releaseAssertionNow(reason: "cierre de aplicación")
    }

    private func setVideoFeedActive(_ active: Bool) {
        guard videoFeedActive != active else { return }
        videoFeedActive = active
        onVideoFeedActiveChanged?(active)
    }

    private func startVideoTimeoutWatchdog() {
        videoTimeoutWatchdogTask?.cancel()
        videoTimeoutWatchdogTask = Task { [weak self] in
            while !Task.isCancelled {
                do {
                    try await Task.sleep(for: .seconds(2))
                } catch {
                    return
                }
                guard let self, !self.stopped, self.signalActive, self.videoFeedActive else { return }
                let now = CACurrentMediaTime()
                if !self.mailbox.hasRecentValidFrame(within: self.releaseDelaySeconds, now: now)
                    && (now - self.signalActivatedAt) >= self.releaseDelaySeconds {
                    self.mailbox.armFrameActivityNotification()
                    self.videoTimeoutWatchdogTask = nil
                    self.setVideoFeedActive(false)
                    return
                }
            }
        }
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
    private let miniMonitorPanel = MiniMonitorPanel(contentRect: NSRect(x: 0, y: 0, width: 480, height: 270))
    private var mailbox: LatestFrameMailbox?
    private var renderer: VideoRenderer?
    private var audio: AudioPlayback?
    private var powerController: PowerAssertionController?
    private var rootContentView: PointerTrackingView?
    private var floatingBar: FloatingControlsBar?
    private var hudView: TechnicalHUDView?
    private weak var metalLayerRef: CAMetalLayer?
    private var hideControlsTask: Task<Void, Never>?
    private var hudRefreshTask: Task<Void, Never>?
    private var saveGeometryTask: Task<Void, Never>?
    private var cursorHidden = false
    private var isFloatingBarMenuOpen = false
    private var trackedMenuIDs = Set<ObjectIdentifier>()
    private var isAnyMenuOpen: Bool { isFloatingBarMenuOpen || !trackedMenuIDs.isEmpty }
    private var retryTask: Task<Void, Never>?
    private var keyEventMonitor: Any?
    private weak var videoView: ViewerVideoView?
    private var videoAspectConstraint: NSLayoutConstraint?
    private var nativeSignalAspectSize = NSSize(width: 16, height: 9)
    private var isMiniMonitorMode = ViewerPreferences.isMiniMonitorEnabled
    private var miniMonitorOverFullscreen = ViewerPreferences.isMiniMonitorOverFullscreen
    private var aspectRatioMode = ViewerPreferences.aspectRatioMode
    private var hudVisible = ViewerPreferences.isHUDVisible
    private var volume = ViewerPreferences.volume
    private var isMuted = ViewerPreferences.isMuted
    private var preferredAudioOutputUID = ViewerPreferences.audioOutputDeviceUID
    private var isUSBBulkEnabled: Bool = {
        let args = ProcessInfo.processInfo.arguments
        if args.contains("--usb-bulk") { return true }
        if args.contains("--usb-isoc") { return false }
        return ViewerPreferences.isUSBBulkEnabled
    }()
    private var hd60sAudioInput = ViewerPreferences.hd60sAudioInput
    private var latestDiagnostics = HD60SUSBDiagnostics()
    private weak var activeProbe: CaptureProbe?
    private var transitioningFullscreen = false
    private var transitioningWindowMode = false
    private var pendingMiniMonitorAfterFullscreenExit = false
    private var signalActive = false
    private var pacingMode: DisplayPacingMode = UserDefaults.standard
        .string(forKey: DisplayPacingMode.defaultsKey)
        .flatMap(DisplayPacingMode.init(rawValue:)) ?? .directLowLatency
    private weak var miniMonitorMenuItem: NSMenuItem?
    private weak var floatOverFullscreenMenuItem: NSMenuItem?
    private var aspectRatioMenuItems: [AspectRatioMode: NSMenuItem] = [:]
    private weak var hudMenuItem: NSMenuItem?
    private weak var muteMenuItem: NSMenuItem?
    private weak var audioOutputSubmenu: NSMenu?
    private weak var audioInputHDMIMenuItem: NSMenuItem?
    private weak var audioInputAnalogMenuItem: NSMenuItem?
    private weak var usbBulkMenuItem: NSMenuItem?
    private weak var directLowLatencyMenuItem: NSMenuItem?
    private weak var efficiencyMenuItem: NSMenuItem?
    private weak var lowLatencyMenuItem: NSMenuItem?
    private let status = NSTextField(labelWithString: "Inicializando la HD60 S…")

    private var activeWindow: NSWindow {
        isMiniMonitorMode ? miniMonitorPanel : window
    }
#endif

    func applicationDidFinishLaunching(_ notification: Notification) {
        queue.maxConcurrentOperationCount = 1
#if VIEWER
        window.title = "ReCapture"
        window.delegate = self
        window.collectionBehavior.insert(.fullScreenPrimary)
        window.contentMinSize = ViewerPreferences.minimumContentSize
        window.isMovableByWindowBackground = true
        window.acceptsMouseMovedEvents = true
        window.isReleasedWhenClosed = false

        miniMonitorPanel.delegate = self
        miniMonitorPanel.applyFloatingLevel(overFullscreen: miniMonitorOverFullscreen)

        let view = ViewerVideoView(frame: .zero)
        videoView = view
        view.toggleFullscreen = { [weak self] in self?.toggleFullscreen() }
        view.contextMenuProvider = { [weak self] in self?.buildContextMenu() }
        view.handleEdgeResize = { [weak self] event in self?.tryMiniMonitorEdgeResize(with: event) ?? false }
        view.handleInteriorDrag = { [weak self] event in self?.performInteriorDrag(with: event) }

        keyEventMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            guard let self else { return event }
            if NSApp.modalWindow != nil || self.activeWindow.attachedSheet != nil || event.isARepeat || event.window !== self.activeWindow {
                return event
            }
            let mods = event.modifierFlags
                .intersection(.deviceIndependentFlagsMask)
                .subtracting([.capsLock, .numericPad, .function])
            let key = event.charactersIgnoringModifiers?.lowercased() ?? ""
            if event.keyCode == 53 && mods.isEmpty && self.window.styleMask.contains(.fullScreen) {
                self.toggleFullscreen()
                return nil
            }
            if mods == [.command, .shift] && key == "p" {
                self.toggleMiniMonitor()
                return nil
            }
            if mods.isEmpty && key == "m" {
                self.toggleMute()
                return nil
            }
            return event
        }

        guard let metalLayer = view.layer as? CAMetalLayer else {
            window.contentView = NSTextField(labelWithString: "No se pudo inicializar CAMetalLayer.")
            window.makeKeyAndOrderFront(nil)
            return
        }
        metalLayerRef = metalLayer
        metalLayer.device = MTLCreateSystemDefaultDevice()
        metalLayer.pixelFormat = .bgra8Unorm
        metalLayer.framebufferOnly = true
        metalLayer.isOpaque = true
        // The shader outputs SDR RGB with Rec. 709 primaries. Declare the
        // display-referred encoding so ColorSync can match the monitor.
        metalLayer.colorspace = CGColorSpace(name: CGColorSpace.sRGB)
        // Double buffering + non-transactional presentation bounds queued GPU latency.
        metalLayer.maximumDrawableCount = pacingMode.maximumDrawableCount(isFullscreen: false)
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
            controller.onVideoFeedActiveChanged = { [weak self] active in
                self?.audio?.setVideoFeedActive(active)
            }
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
            let playback = try AudioPlayback(
                preferredDeviceUID: preferredAudioOutputUID,
                initialVolume: volume,
                initialMuted: isMuted
            )
            playback.onOutputStateChanged = { [weak self] state in
                DispatchQueue.main.async {
                    self?.applyAudioOutputState(state)
                }
            }
            audio = playback
        } catch {
            Logger(subsystem: "com.techgallo.recapture.viewer", category: "audio")
                .error("No se pudo iniciar la salida de audio: \(error.localizedDescription, privacy: .public)")
        }

        let controls = FloatingControlsBar()
        controls.isHidden = true
        controls.setVolume(volume, muted: isMuted, audioEnabled: audio != nil)
        controls.setMiniMonitorActive(isMiniMonitorMode)
        controls.setHUDActive(hudVisible)
        controls.updateHD60SAudioInput(available: false, mode: hd60sAudioInput)
        controls.onToggleMute = { [weak self] in self?.toggleMute() }
        controls.onVolumeChanged = { [weak self] newValue in self?.applyVolumeFromSlider(newValue) }
        controls.onSelectAudioOutputDevice = { [weak self] uid in self?.selectAudioOutputDevice(uid: uid) }
        controls.onToggleHD60SAudioInput = { [weak self] in self?.toggleHD60SAudioInput() }
        controls.onMenuTrackingChanged = { [weak self] open in self?.setFloatingBarMenuOpen(open) }
        controls.onToggleMiniMonitor = { [weak self] in self?.toggleMiniMonitor() }
        controls.onToggleHUD = { [weak self] in self?.toggleHUD() }
        controls.onShowInfo = { [weak self] in self?.showInformation() }
        floatingBar = controls

        let hud = TechnicalHUDView()
        hud.isHidden = !hudVisible
        hudView = hud

        status.textColor = .white
        status.alignment = .center

        let content = PointerTrackingView()
        content.wantsLayer = true
        content.layer?.backgroundColor = NSColor.black.cgColor
        content.pointerMoved = { [weak self] in self?.showVolumeControls() }
        content.pointerExited = { [weak self] in self?.restoreCursor() }
        content.toggleFullscreen = { [weak self] in self?.toggleFullscreen() }
        content.contextMenuProvider = { [weak self] in self?.buildContextMenu() }
        content.onBoundsWidthChanged = { [weak self] width in
            self?.floatingBar?.updateLayout(forContainerWidth: width)
        }
        content.updateHoverCursor = { [weak self] windowPoint in
            self?.updateMiniMonitorHoverCursor(at: windowPoint)
        }
        content.handleEdgeResize = { [weak self] event in
            self?.tryMiniMonitorEdgeResize(with: event) ?? false
        }
        content.handleInteriorDrag = { [weak self] event in
            self?.performInteriorDrag(with: event)
        }
        rootContentView = content

        installViewerMenu()
        if let initialAudioState = audio?.currentOutputState() {
            applyAudioOutputState(initialAudioState)
        }
        for child in [view, status, hud, controls] as [NSView] {
            content.addSubview(child)
            child.translatesAutoresizingMaskIntoConstraints = false
        }
        let fillWidth = view.widthAnchor.constraint(equalTo: content.widthAnchor)
        fillWidth.priority = NSLayoutConstraint.Priority(490)
        let aspectConstraint = view.widthAnchor.constraint(equalTo: view.heightAnchor, multiplier: effectiveVideoAspectRatio)
        videoAspectConstraint = aspectConstraint
        let barLeadingGuard = controls.leadingAnchor.constraint(greaterThanOrEqualTo: content.leadingAnchor, constant: 12)
        barLeadingGuard.priority = NSLayoutConstraint.Priority(999)
        let hudTrailingGuard = hud.trailingAnchor.constraint(lessThanOrEqualTo: content.trailingAnchor, constant: -12)
        hudTrailingGuard.priority = NSLayoutConstraint.Priority(999)
        NSLayoutConstraint.activate([
            fillWidth,
            view.centerXAnchor.constraint(equalTo: content.centerXAnchor),
            view.centerYAnchor.constraint(equalTo: content.centerYAnchor),
            view.widthAnchor.constraint(lessThanOrEqualTo: content.widthAnchor),
            view.heightAnchor.constraint(lessThanOrEqualTo: content.heightAnchor),
            aspectConstraint,
            controls.trailingAnchor.constraint(equalTo: content.trailingAnchor, constant: -12),
            controls.bottomAnchor.constraint(equalTo: content.bottomAnchor, constant: -10),
            barLeadingGuard,
            hud.leadingAnchor.constraint(equalTo: content.leadingAnchor, constant: 12),
            hud.topAnchor.constraint(equalTo: content.topAnchor, constant: 12),
            hudTrailingGuard,
            status.centerXAnchor.constraint(equalTo: content.centerXAnchor),
            status.centerYAnchor.constraint(equalTo: content.centerYAnchor),
            status.leadingAnchor.constraint(greaterThanOrEqualTo: content.leadingAnchor, constant: 12)
        ])

        if let restoredStandard = ViewerPreferences.restoredFrame(miniMonitor: false, referenceScreen: window.screen) {
            window.setFrame(restoredStandard, display: false)
        } else {
            window.center()
        }
        if let restoredMini = ViewerPreferences.restoredFrame(miniMonitor: true, referenceScreen: window.screen) {
            miniMonitorPanel.setFrame(restoredMini, display: false)
        } else {
            let defaultMini = ViewerPreferences.defaultMiniMonitorFrame(
                aspectRatio: effectiveVideoAspectRatio,
                on: window.screen ?? NSScreen.main
            )
            miniMonitorPanel.setFrame(defaultMini, display: false)
        }

        let targetWindow = activeWindow
        targetWindow.contentView = content
        applyRootContainerStyling(miniMonitor: isMiniMonitorMode)
        syncLayerBackingScale(for: targetWindow)
        applyAspectRatioToActiveWindow(adjustFrame: false)
        controls.updateLayout(forContainerWidth: content.bounds.width)
        targetWindow.makeKeyAndOrderFront(nil)
        if isMiniMonitorMode {
            miniMonitorPanel.invalidateShadow()
        }
        updateViewerMenuStates()
        updateHUDRefreshLoop()
        NotificationCenter.default.addObserver(self,
                                               selector: #selector(menuDidBeginTracking(_:)),
                                               name: NSMenu.didBeginTrackingNotification,
                                               object: nil)
        NotificationCenter.default.addObserver(self,
                                               selector: #selector(menuDidEndTracking(_:)),
                                               name: NSMenu.didEndTrackingNotification,
                                               object: nil)
        runProbe()
        return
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
        window.center()
        window.isReleasedWhenClosed = false
        window.makeKeyAndOrderFront(nil)
        runProbe()
#endif
    }

#if VIEWER
    private var effectiveVideoAspectRatio: CGFloat {
        if let fixed = aspectRatioMode.fixedSize {
            return fixed.width / max(fixed.height, 1)
        }
        return nativeSignalAspectSize.width / max(nativeSignalAspectSize.height, 1)
    }

    private func applyRootContainerStyling(miniMonitor: Bool) {
        guard let layer = rootContentView?.layer else { return }
        if miniMonitor {
            layer.cornerRadius = 10
            layer.masksToBounds = true
            layer.borderWidth = 1
            layer.borderColor = NSColor.white.withAlphaComponent(0.16).cgColor
        } else {
            layer.cornerRadius = 0
            layer.masksToBounds = false
            layer.borderWidth = 0
            layer.borderColor = nil
        }
        metalLayerRef?.isOpaque = true
    }

    private func syncLayerBackingScale(for hostWindow: NSWindow) {
        let scale = hostWindow.backingScaleFactor
        metalLayerRef?.contentsScale = scale
        rootContentView?.layer?.contentsScale = scale
    }

    private func installViewerMenu() {
        let menu = NSMenu()

        let appItem = NSMenuItem()
        let appMenu = NSMenu()
        let infoItem = appMenu.addItem(withTitle: "Información y atajos…", action: #selector(showInformation), keyEquivalent: "")
        infoItem.target = self
        appMenu.addItem(.separator())
        appMenu.addItem(withTitle: "Salir de ReCapture", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appItem.submenu = appMenu
        menu.addItem(appItem)

        let viewItem = NSMenuItem()
        let viewMenu = NSMenu(title: "Visualización")

        let miniItem = viewMenu.addItem(withTitle: "Minimonitor flotante", action: #selector(toggleMiniMonitor), keyEquivalent: "t")
        miniItem.target = self
        miniMonitorMenuItem = miniItem

        let levelItem = viewMenu.addItem(withTitle: "Flotar sobre pantalla completa (nivel Menú)",
                                         action: #selector(toggleFloatOverFullscreen), keyEquivalent: "")
        levelItem.target = self
        floatOverFullscreenMenuItem = levelItem

        let aspectParent = NSMenuItem(title: "Relación de aspecto", action: nil, keyEquivalent: "")
        let aspectMenu = NSMenu(title: "Relación de aspecto")
        aspectRatioMenuItems.removeAll()
        for mode in AspectRatioMode.allCases {
            let item = aspectMenu.addItem(withTitle: mode.title, action: #selector(selectAspectRatio(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = mode.rawValue
            aspectRatioMenuItems[mode] = item
        }
        aspectParent.submenu = aspectMenu
        viewMenu.addItem(aspectParent)

        viewMenu.addItem(.separator())

        let barItem = viewMenu.addItem(withTitle: "Mostrar u ocultar barra", action: #selector(toggleVolumeControls), keyEquivalent: "b")
        barItem.target = self

        let hudItem = viewMenu.addItem(withTitle: "Mostrar HUD técnico", action: #selector(toggleHUD), keyEquivalent: "i")
        hudItem.target = self
        hudMenuItem = hudItem

        let fullscreenItem = viewMenu.addItem(withTitle: "Alternar pantalla completa", action: #selector(toggleFullscreen), keyEquivalent: "f")
        fullscreenItem.keyEquivalentModifierMask = [.command]
        fullscreenItem.target = self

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

        viewMenu.addItem(.separator())
        let advParent = NSMenuItem(title: "Avanzado (HD60 S)", action: nil, keyEquivalent: "")
        let advMenu = NSMenu(title: "Avanzado (HD60 S)")
        let bulkItem = advMenu.addItem(withTitle: "Modo USB Bulk (corrección de errores)",
                                       action: #selector(toggleUSBBulkMode), keyEquivalent: "")
        bulkItem.target = self
        usbBulkMenuItem = bulkItem
        advParent.submenu = advMenu
        viewMenu.addItem(advParent)

        viewItem.submenu = viewMenu
        menu.addItem(viewItem)

        let audioItem = NSMenuItem()
        let audioMenu = NSMenu(title: "Audio")
        let muteItem = audioMenu.addItem(withTitle: "Silenciar audio", action: #selector(toggleMute), keyEquivalent: "m")
        muteItem.keyEquivalentModifierMask = []
        muteItem.target = self
        muteMenuItem = muteItem

        let upChar = String(UnicodeScalar(NSUpArrowFunctionKey)!)
        let volUpItem = audioMenu.addItem(withTitle: "Subir volumen", action: #selector(increaseVolume), keyEquivalent: upChar)
        volUpItem.keyEquivalentModifierMask = [.command]
        volUpItem.target = self

        let downChar = String(UnicodeScalar(NSDownArrowFunctionKey)!)
        let volDownItem = audioMenu.addItem(withTitle: "Bajar volumen", action: #selector(decreaseVolume), keyEquivalent: downChar)
        volDownItem.keyEquivalentModifierMask = [.command]
        volDownItem.target = self

        audioMenu.addItem(.separator())
        let outputParent = NSMenuItem(title: "Salida de audio", action: nil, keyEquivalent: "")
        let outputMenu = NSMenu(title: "Salida de audio")
        outputParent.submenu = outputMenu
        audioMenu.addItem(outputParent)
        audioOutputSubmenu = outputMenu

        let inputParent = NSMenuItem(title: "Entrada de audio (HD60 S)", action: nil, keyEquivalent: "")
        let inputMenu = NSMenu(title: "Entrada de audio (HD60 S)")
        let hdmiInputItem = inputMenu.addItem(
            withTitle: HD60SAudioInputMode.hdmi.title,
            action: #selector(selectHD60SAudioInputFromMenu(_:)),
            keyEquivalent: ""
        )
        hdmiInputItem.target = self
        hdmiInputItem.representedObject = HD60SAudioInputMode.hdmi.rawValue
        audioInputHDMIMenuItem = hdmiInputItem

        let analogInputItem = inputMenu.addItem(
            withTitle: HD60SAudioInputMode.analog35mm.title,
            action: #selector(selectHD60SAudioInputFromMenu(_:)),
            keyEquivalent: ""
        )
        analogInputItem.target = self
        analogInputItem.representedObject = HD60SAudioInputMode.analog35mm.rawValue
        audioInputAnalogMenuItem = analogInputItem

        inputParent.submenu = inputMenu
        audioMenu.addItem(inputParent)

        audioItem.submenu = audioMenu
        menu.addItem(audioItem)

        let windowItem = NSMenuItem()
        let windowMenu = NSMenu(title: "Ventana")
        let minimizeItem = windowMenu.addItem(withTitle: "Minimizar", action: #selector(minimizeActiveWindow), keyEquivalent: "m")
        minimizeItem.target = self
        let closeItem = windowMenu.addItem(withTitle: "Cerrar ventana", action: #selector(closeActiveWindow), keyEquivalent: "w")
        closeItem.target = self
        windowItem.submenu = windowMenu
        menu.addItem(windowItem)

        NSApp.mainMenu = menu
        updateViewerMenuStates()
    }

    private func buildContextMenu() -> NSMenu {
        let menu = NSMenu()
        let mini = menu.addItem(withTitle: "Minimonitor flotante", action: #selector(toggleMiniMonitor), keyEquivalent: "")
        mini.target = self
        mini.state = isMiniMonitorMode ? .on : .off

        let overFS = menu.addItem(withTitle: "Flotar sobre pantalla completa (nivel Menú)",
                                  action: #selector(toggleFloatOverFullscreen), keyEquivalent: "")
        overFS.target = self
        overFS.state = miniMonitorOverFullscreen ? .on : .off

        let aspectParent = NSMenuItem(title: "Relación de aspecto", action: nil, keyEquivalent: "")
        let aspectMenu = NSMenu()
        for mode in AspectRatioMode.allCases {
            let item = aspectMenu.addItem(withTitle: mode.title, action: #selector(selectAspectRatio(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = mode.rawValue
            item.state = (mode == aspectRatioMode) ? .on : .off
        }
        aspectParent.submenu = aspectMenu
        menu.addItem(aspectParent)

        menu.addItem(.separator())

        let mute = menu.addItem(withTitle: "Silenciar audio", action: #selector(toggleMute), keyEquivalent: "")
        mute.target = self
        mute.state = isMuted ? .on : .off

        let inputParent = NSMenuItem(title: "Entrada de audio (HD60 S)", action: nil, keyEquivalent: "")
        let inputMenu = NSMenu()
        let inputAvailable = latestDiagnostics.connected && latestDiagnostics.analogSupported
        for mode in HD60SAudioInputMode.allCases {
            let item = inputMenu.addItem(
                withTitle: mode.title,
                action: #selector(selectHD60SAudioInputFromMenu(_:)),
                keyEquivalent: ""
            )
            item.target = self
            item.representedObject = mode.rawValue
            item.state = (mode == hd60sAudioInput) ? .on : .off
            item.isEnabled = inputAvailable
        }
        inputParent.submenu = inputMenu
        menu.addItem(inputParent)

        let bulk = menu.addItem(withTitle: "Modo USB Bulk (corrección de errores)",
                                action: #selector(toggleUSBBulkMode), keyEquivalent: "")
        bulk.target = self
        bulk.state = isUSBBulkEnabled ? .on : .off

        let hud = menu.addItem(withTitle: "Mostrar HUD técnico", action: #selector(toggleHUD), keyEquivalent: "")
        hud.target = self
        hud.state = hudVisible ? .on : .off

        let barTitle = (floatingBar?.isHidden ?? true) ? "Mostrar barra de controles" : "Ocultar barra de controles"
        let bar = menu.addItem(withTitle: barTitle, action: #selector(toggleVolumeControls), keyEquivalent: "")
        bar.target = self

        let fs = menu.addItem(withTitle: "Alternar pantalla completa", action: #selector(toggleFullscreen), keyEquivalent: "")
        fs.target = self
        return menu
    }

    private func updateViewerMenuStates() {
        miniMonitorMenuItem?.state = isMiniMonitorMode ? .on : .off
        floatOverFullscreenMenuItem?.state = miniMonitorOverFullscreen ? .on : .off
        for (mode, item) in aspectRatioMenuItems {
            item.state = (mode == aspectRatioMode) ? .on : .off
        }
        hudMenuItem?.state = hudVisible ? .on : .off
        muteMenuItem?.state = isMuted ? .on : .off
        usbBulkMenuItem?.state = isUSBBulkEnabled ? .on : .off
        let inputAvailable = latestDiagnostics.connected && latestDiagnostics.analogSupported
        audioInputHDMIMenuItem?.isEnabled = inputAvailable
        audioInputAnalogMenuItem?.isEnabled = inputAvailable
        audioInputHDMIMenuItem?.state = (hd60sAudioInput == .hdmi) ? .on : .off
        audioInputAnalogMenuItem?.state = (hd60sAudioInput == .analog35mm) ? .on : .off
        floatingBar?.updateHD60SAudioInput(available: inputAvailable, mode: hd60sAudioInput)
        updatePacingMenuState()
    }

    private func currentScreenMaxFPS() -> Int {
        activeWindow.screen?.maximumFramesPerSecond ?? NSScreen.main?.maximumFramesPerSecond ?? 60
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

    @objc private func toggleMiniMonitor() {
        setMiniMonitorMode(!isMiniMonitorMode)
    }

    @objc private func toggleFloatOverFullscreen() {
        miniMonitorOverFullscreen.toggle()
        ViewerPreferences.isMiniMonitorOverFullscreen = miniMonitorOverFullscreen
        miniMonitorPanel.applyFloatingLevel(overFullscreen: miniMonitorOverFullscreen)
        updateViewerMenuStates()
    }

    @objc private func selectAspectRatio(_ sender: NSMenuItem) {
        guard let raw = sender.representedObject as? String,
              let mode = AspectRatioMode(rawValue: raw) else { return }
        aspectRatioMode = mode
        ViewerPreferences.aspectRatioMode = mode
        applyAspectRatioToActiveWindow(adjustFrame: true)
        updateViewerMenuStates()
    }

    @objc private func toggleHUD() {
        hudVisible.toggle()
        ViewerPreferences.isHUDVisible = hudVisible
        hudView?.isHidden = !hudVisible
        floatingBar?.setHUDActive(hudVisible)
        updateViewerMenuStates()
        updateHUDRefreshLoop()
    }

    @objc private func toggleUSBBulkMode() {
        isUSBBulkEnabled.toggle()
        ViewerPreferences.isUSBBulkEnabled = isUSBBulkEnabled
        updateViewerMenuStates()
        Logger(subsystem: "com.techgallo.recapture.viewer", category: "usb")
            .notice("Transporte HD60 S seleccionado: \(self.isUSBBulkEnabled ? "Bulk (alt 4)" : "Isócrono (alt 2)", privacy: .public).")
        restartCaptureForTransportChange()
    }

    private func restartCaptureForTransportChange() {
        retryTask?.cancel()
        retryTask = nil
        activeProbe?.cancel()
        activeProbe = nil
        mailbox?.clear()
        startProbeSession(skipBringupIfAwake: true)
    }

    private func setHD60SAudioInput(_ mode: HD60SAudioInputMode) {
        hd60sAudioInput = mode
        ViewerPreferences.hd60sAudioInput = mode
        activeProbe?.setAudioInput(mode)
        updateViewerMenuStates()
    }

    private func toggleHD60SAudioInput() {
        setHD60SAudioInput(hd60sAudioInput == .hdmi ? .analog35mm : .hdmi)
        showVolumeControls()
    }

    @objc private func selectHD60SAudioInputFromMenu(_ sender: NSMenuItem) {
        guard let raw = sender.representedObject as? String,
              let mode = HD60SAudioInputMode(rawValue: raw) else { return }
        setHD60SAudioInput(mode)
    }

    private func applyDiagnosticsUpdate(_ diagnostics: HD60SUSBDiagnostics) {
        latestDiagnostics = diagnostics
        updateViewerMenuStates()
    }

    private func handleCodecAudit(_ audit: HD60SCodecAudit) {
        let modeName = (audit.appliedInput == UInt8(HD60S_AUDIO_INPUT_ANALOG_35MM.rawValue))
            ? "Analógica 3,5 mm (Chat Link)"
            : "Audio HDMI"
        let chipHex = String(format: "0x%02X", audit.chipId)
        let r04 = String(format: "0x%02X", audit.reg04)
        let r07 = String(format: "0x%02X", audit.reg07)
        let r0E = String(format: "0x%02X", audit.reg0E)
        let r0F = String(format: "0x%02X", audit.reg0F)
        let r10 = String(format: "0x%02X", audit.reg10)
        let r11 = String(format: "0x%02X", audit.reg11)
        Logger(subsystem: "com.techgallo.recapture.viewer", category: "audio")
            .notice("CS42L51 Chip_ID=\(chipHex, privacy: .public) entrada=\(modeName, privacy: .public) verificado=\(audit.verified, privacy: .public) lectura[04=\(r04, privacy: .public) 07=\(r07, privacy: .public) 0E=\(r0E, privacy: .public) 0F=\(r0F, privacy: .public) 10=\(r10, privacy: .public) 11=\(r11, privacy: .public)]")
    }

    private func applyAudioOutputState(_ state: AudioOutputState) {
        floatingBar?.updateAudioOutputDevices(
            state.devices,
            selectedUID: state.effectiveSelectedUID,
            activeDeviceName: state.activeDeviceName,
            isUsingFallback: state.isUsingFallback
        )
        rebuildAudioOutputMenu(for: state)
    }

    private func rebuildAudioOutputMenu(for state: AudioOutputState) {
        guard let menu = audioOutputSubmenu else { return }
        menu.removeAllItems()

        let defaultSuffix = state.defaultDeviceName.map { " (\($0))" } ?? ""
        let defaultItem = menu.addItem(
            withTitle: "Predeterminado del sistema\(defaultSuffix)",
            action: #selector(selectAudioOutputFromMenu(_:)),
            keyEquivalent: ""
        )
        defaultItem.target = self
        defaultItem.representedObject = ""
        defaultItem.state = (state.preferredUID == nil) ? .on : .off

        let physicalDevices = state.devices.filter { $0.uid != nil }
        if !physicalDevices.isEmpty {
            menu.addItem(.separator())
            for device in physicalDevices {
                guard let uid = device.uid else { continue }
                let item = menu.addItem(
                    withTitle: device.name,
                    action: #selector(selectAudioOutputFromMenu(_:)),
                    keyEquivalent: ""
                )
                item.target = self
                item.representedObject = uid
                item.state = (state.preferredUID == uid) ? .on : .off
            }
        }

        if state.isUsingFallback {
            menu.addItem(.separator())
            let note = menu.addItem(
                withTitle: "Dispositivo fijado desconectado · usando predeterminado",
                action: nil,
                keyEquivalent: ""
            )
            note.isEnabled = false
        }
    }

    private func selectAudioOutputDevice(uid: String?) {
        let normalized = (uid?.isEmpty == false) ? uid : nil
        preferredAudioOutputUID = normalized
        ViewerPreferences.audioOutputDeviceUID = normalized
        audio?.selectOutputDevice(uid: normalized)
        showVolumeControls()
    }

    @objc private func selectAudioOutputFromMenu(_ sender: NSMenuItem) {
        let rawUID = sender.representedObject as? String
        selectAudioOutputDevice(uid: rawUID)
    }

    @objc private func toggleMute() {
        isMuted.toggle()
        ViewerPreferences.isMuted = isMuted
        audio?.setMuted(isMuted)
        floatingBar?.setVolume(volume, muted: isMuted, audioEnabled: audio != nil)
        updateViewerMenuStates()
        showVolumeControls()
    }

    @objc private func increaseVolume() {
        adjustVolume(by: 0.05)
    }

    @objc private func decreaseVolume() {
        adjustVolume(by: -0.05)
    }

    private func adjustVolume(by delta: Float) {
        volume = min(1.0, max(0.0, volume + delta))
        ViewerPreferences.volume = volume
        if delta > 0 && isMuted {
            isMuted = false
            ViewerPreferences.isMuted = false
            audio?.setMuted(false)
        }
        audio?.setVolume(volume)
        floatingBar?.setVolume(volume, muted: isMuted, audioEnabled: audio != nil)
        updateViewerMenuStates()
        showVolumeControls()
    }

    private func applyVolumeFromSlider(_ newValue: Float) {
        volume = min(1.0, max(0.0, newValue))
        ViewerPreferences.volume = volume
        if volume > 0 && isMuted {
            isMuted = false
            ViewerPreferences.isMuted = false
            audio?.setMuted(false)
        }
        audio?.setVolume(volume)
        floatingBar?.setVolume(volume, muted: isMuted, audioEnabled: audio != nil)
        updateViewerMenuStates()
        showVolumeControls()
    }

    @objc private func minimizeActiveWindow() {
        if isMiniMonitorMode {
            setMiniMonitorMode(false)
            window.miniaturize(nil)
        } else {
            window.performMiniaturize(nil)
        }
    }

    @objc private func closeActiveWindow() {
        if isMiniMonitorMode {
            saveActiveWindowGeometryNow()
            NSApp.terminate(nil)
        } else {
            window.performClose(nil)
        }
    }

    private func setMiniMonitorMode(_ enabled: Bool, persistPreference: Bool = true) {
        guard enabled != isMiniMonitorMode, !transitioningWindowMode else { return }
        if enabled && window.styleMask.contains(.fullScreen) {
            pendingMiniMonitorAfterFullscreenExit = true
            window.toggleFullScreen(nil)
            return
        }
        guard let rootContentView else { return }

        restoreCursor()
        saveActiveWindowGeometryNow()

        let outgoingWindow = activeWindow
        let incomingWindow: NSWindow = enabled ? miniMonitorPanel : window
        let anchorScreen = outgoingWindow.screen

        transitioningWindowMode = true
        updateRenderState()

        outgoingWindow.contentView = NSView()
        incomingWindow.contentView = rootContentView

        isMiniMonitorMode = enabled
        if persistPreference {
            ViewerPreferences.isMiniMonitorEnabled = enabled
        }

        applyRootContainerStyling(miniMonitor: enabled)
        if let restored = ViewerPreferences.restoredFrame(miniMonitor: enabled, referenceScreen: anchorScreen) {
            incomingWindow.setFrame(restored, display: false)
        } else if enabled {
            let fallback = ViewerPreferences.defaultMiniMonitorFrame(
                aspectRatio: effectiveVideoAspectRatio,
                on: anchorScreen
            )
            incomingWindow.setFrame(fallback, display: false)
        }

        syncLayerBackingScale(for: incomingWindow)
        applyAspectRatioToActiveWindow(adjustFrame: false)
        floatingBar?.setMiniMonitorActive(enabled)
        floatingBar?.updateLayout(forContainerWidth: rootContentView.bounds.width)
        updateViewerMenuStates()

        if NSApp.isActive {
            incomingWindow.makeKeyAndOrderFront(nil)
        } else {
            incomingWindow.orderFront(nil)
        }
        outgoingWindow.orderOut(nil)
        if enabled {
            miniMonitorPanel.applyFloatingLevel(overFullscreen: miniMonitorOverFullscreen)
        }

        transitioningWindowMode = false
        updateRenderState()
    }

    private func isPointInVisibleFloatingBar(_ windowPoint: NSPoint) -> Bool {
        guard let floatingBar, !floatingBar.isHidden, let rootContentView else { return false }
        let localPoint = rootContentView.convert(windowPoint, from: nil)
        return floatingBar.frame.contains(localPoint)
    }

    private func updateMiniMonitorHoverCursor(at windowPoint: NSPoint) {
        guard isMiniMonitorMode, !cursorHidden, !isPointInVisibleFloatingBar(windowPoint) else {
            if !cursorHidden { NSCursor.arrow.set() }
            return
        }
        let edge = miniMonitorPanel.resizeEdge(at: windowPoint)
        if edge.isEmpty {
            NSCursor.arrow.set()
        } else {
            miniMonitorPanel.resizeCursor(for: edge).set()
        }
    }

    private func tryMiniMonitorEdgeResize(with event: NSEvent) -> Bool {
        guard isMiniMonitorMode, !isPointInVisibleFloatingBar(event.locationInWindow) else { return false }
        let edge = miniMonitorPanel.resizeEdge(at: event.locationInWindow)
        guard !edge.isEmpty else { return false }
        let lockedAspect: CGFloat? = (aspectRatioMode == .free) ? nil : effectiveVideoAspectRatio
        miniMonitorPanel.performEdgeResize(
            with: event,
            edge: edge,
            aspectRatio: lockedAspect,
            onDidResize: { [weak self] width in
                self?.floatingBar?.updateLayout(forContainerWidth: width)
            },
            onFinished: { [weak self] in
                guard let self else { return }
                self.saveActiveWindowGeometryNow()
                let point = self.miniMonitorPanel.mouseLocationOutsideOfEventStream
                self.updateMiniMonitorHoverCursor(at: point)
            }
        )
        return true
    }

    private func performInteriorDrag(with event: NSEvent) {
        let host = activeWindow
        guard !host.styleMask.contains(.fullScreen),
              !isPointInVisibleFloatingBar(event.locationInWindow) else { return }
        let startOrigin = host.frame.origin
        let startMouse = NSEvent.mouseLocation
        var moved = false

        host.trackEvents(matching: [.leftMouseDragged, .leftMouseUp], timeout: NSEvent.foreverDuration, mode: .eventTracking) { trackedEvent, stop in
            guard let trackedEvent else { return }
            if trackedEvent.type == .leftMouseUp {
                stop.pointee = true
                if moved {
                    if self.isMiniMonitorMode {
                        self.miniMonitorPanel.invalidateShadow()
                    }
                    self.saveActiveWindowGeometryNow()
                }
                return
            }

            let currentMouse = NSEvent.mouseLocation
            let dx = currentMouse.x - startMouse.x
            let dy = currentMouse.y - startMouse.y
            if !moved && hypot(dx, dy) >= 2 {
                moved = true
            }
            if moved {
                host.setFrameOrigin(NSPoint(
                    x: (startOrigin.x + dx).rounded(),
                    y: (startOrigin.y + dy).rounded()
                ))
            }
        }
    }

    private func applyAspectRatioToActiveWindow(adjustFrame: Bool) {
        let ratio = effectiveVideoAspectRatio
        if let videoView {
            videoAspectConstraint?.isActive = false
            let updated = videoView.widthAnchor.constraint(equalTo: videoView.heightAnchor, multiplier: ratio)
            updated.isActive = true
            videoAspectConstraint = updated
        }

        let host = activeWindow
        let isFullscreen = host.styleMask.contains(.fullScreen)
        if isFullscreen || aspectRatioMode == .free {
            host.resizeIncrements = NSSize(width: 1, height: 1)
            return
        }

        let targetAspectSize = aspectRatioMode.fixedSize ?? nativeSignalAspectSize
        host.contentAspectRatio = targetAspectSize

        guard adjustFrame else { return }
        let currentFrame = host.frame
        let currentContent = host.contentRect(forFrameRect: currentFrame)
        let desiredContentWidth = max(ViewerPreferences.minimumContentSize.width, currentContent.width)
        let desiredContentHeight = max(ViewerPreferences.minimumContentSize.height, (desiredContentWidth / max(ratio, 0.25)).rounded())
        var nextFrame = host.frameRect(forContentRect: NSRect(
            x: currentContent.origin.x,
            y: currentContent.origin.y,
            width: desiredContentWidth,
            height: desiredContentHeight
        ))
        nextFrame.origin.x = currentFrame.midX - nextFrame.width / 2
        nextFrame.origin.y = currentFrame.midY - nextFrame.height / 2
        if let visible = (host.screen ?? NSScreen.main)?.visibleFrame {
            nextFrame = ViewerPreferences.clampFrame(nextFrame, toVisibleFrame: visible)
        }
        host.setFrame(nextFrame, display: true)
        if isMiniMonitorMode {
            miniMonitorPanel.invalidateShadow()
        }
        saveActiveWindowGeometryNow()
    }

    private func saveActiveWindowGeometryNow() {
        let host = activeWindow
        guard !host.styleMask.contains(.fullScreen), !transitioningFullscreen else { return }
        ViewerPreferences.saveWindowFrame(host.frame, screen: host.screen, miniMonitor: isMiniMonitorMode)
    }

    private func scheduleGeometrySave() {
        saveGeometryTask?.cancel()
        saveGeometryTask = Task { [weak self] in
            do { try await Task.sleep(for: .milliseconds(300)) }
            catch { return }
            self?.saveActiveWindowGeometryNow()
        }
    }

    private func updateHUDRefreshLoop() {
        hudRefreshTask?.cancel()
        hudRefreshTask = nil
        guard hudVisible else { return }
        refreshHUDNow()
        hudRefreshTask = Task { [weak self] in
            while !Task.isCancelled {
                do { try await Task.sleep(for: .seconds(1)) }
                catch { return }
                self?.refreshHUDNow()
            }
        }
    }

    private func refreshHUDNow() {
        guard hudVisible, let hudView else { return }
        let snapshot = renderer?.currentTelemetrySnapshot() ?? VideoTelemetrySnapshot()
        hudView.update(snapshot: snapshot, signalActive: signalActive)
    }

    @objc private func toggleFullscreen() {
        guard !transitioningFullscreen && !transitioningWindowMode else { return }
        if isMiniMonitorMode {
            setMiniMonitorMode(false, persistPreference: true)
            DispatchQueue.main.async { [weak self] in
                guard let self, !self.transitioningFullscreen else { return }
                self.window.toggleFullScreen(nil)
            }
            return
        }
        window.toggleFullScreen(nil)
    }

    func windowWillEnterFullScreen(_ notification: Notification) { beginFullscreenTransition() }
    func windowWillExitFullScreen(_ notification: Notification) { beginFullscreenTransition() }
    func windowDidEnterFullScreen(_ notification: Notification) { endFullscreenTransition() }
    func windowDidExitFullScreen(_ notification: Notification) { endFullscreenTransition() }
    func windowDidFailToEnterFullScreen(_ window: NSWindow) { endFullscreenTransition() }
    func windowDidFailToExitFullScreen(_ window: NSWindow) { endFullscreenTransition() }

    func windowDidChangeOcclusionState(_ notification: Notification) {
        guard (notification.object as? NSWindow) === activeWindow else { return }
        updateRenderState()
    }

    func windowDidMiniaturize(_ notification: Notification) {
        guard (notification.object as? NSWindow) === activeWindow else { return }
        updateRenderState()
    }

    func windowDidDeminiaturize(_ notification: Notification) {
        guard (notification.object as? NSWindow) === activeWindow else { return }
        updateRenderState()
    }

    func windowDidChangeScreen(_ notification: Notification) {
        guard let sender = notification.object as? NSWindow, sender === activeWindow else { return }
        syncLayerBackingScale(for: sender)
        updateRenderState()
        scheduleGeometrySave()
    }

    func windowDidChangeBackingProperties(_ notification: Notification) {
        guard let sender = notification.object as? NSWindow, sender === activeWindow else { return }
        syncLayerBackingScale(for: sender)
    }

    func windowDidMove(_ notification: Notification) {
        guard (notification.object as? NSWindow) === activeWindow, !transitioningWindowMode else { return }
        scheduleGeometrySave()
    }

    func windowDidResize(_ notification: Notification) {
        guard (notification.object as? NSWindow) === activeWindow, !transitioningWindowMode else { return }
        if isMiniMonitorMode {
            miniMonitorPanel.invalidateShadow()
        }
        if let width = rootContentView?.bounds.width {
            floatingBar?.updateLayout(forContainerWidth: width)
        }
        scheduleGeometrySave()
    }

    func windowDidEndLiveResize(_ notification: Notification) {
        guard (notification.object as? NSWindow) === activeWindow, !transitioningWindowMode else { return }
        if isMiniMonitorMode {
            miniMonitorPanel.invalidateShadow()
        }
        saveActiveWindowGeometryNow()
    }

    func windowWillClose(_ notification: Notification) {
        guard (notification.object as? NSWindow) === activeWindow,
              !transitioningWindowMode, !quitting else { return }
        saveActiveWindowGeometryNow()
        NSApp.terminate(nil)
    }

    private func beginFullscreenTransition() {
        restoreCursor()
        if !window.styleMask.contains(.fullScreen) {
            ViewerPreferences.saveWindowFrame(window.frame, screen: window.screen, miniMonitor: false)
        }
        transitioningFullscreen = true
        window.resizeIncrements = NSSize(width: 1, height: 1)
        updateRenderState()
    }

    private func endFullscreenTransition() {
        transitioningFullscreen = false
        if !window.styleMask.contains(.fullScreen) {
            applyAspectRatioToActiveWindow(adjustFrame: false)
        }
        updateRenderState()
        if pendingMiniMonitorAfterFullscreenExit && !window.styleMask.contains(.fullScreen) {
            pendingMiniMonitorAfterFullscreenExit = false
            DispatchQueue.main.async { [weak self] in
                self?.setMiniMonitorMode(true)
            }
        }
    }

    private func updateRenderState() {
        let host = activeWindow
        let windowVisible = !host.isMiniaturized
            && host.isVisible
            && !NSApp.isHidden
            && host.occlusionState.contains(.visible)
        let shouldRender = signalActive
            && !transitioningFullscreen
            && !transitioningWindowMode
            && !(videoView?.isHidden ?? true)
            && windowVisible
        renderer?.configurePresentation(
            enabled: shouldRender,
            mode: pacingMode,
            screenMaxFPS: currentScreenMaxFPS(),
            isFullscreen: host.styleMask.contains(.fullScreen)
        )
        powerController?.update(signalActive: signalActive, windowVisible: windowVisible)
    }

    private func setViewerSignal(_ visible: Bool) {
        signalActive = visible
        status.isHidden = visible
        videoView?.isHidden = !visible
        audio?.setSignalActive(visible)
        updateRenderState()
        refreshHUDNow()
    }

    private func applyVideoFormatChange(_ format: HD60SVideoFormat) {
        if format.resolutionChanged {
            audio?.resetBuffer()
        }
        let aspectW = format.aspectWidth > 0 ? CGFloat(format.aspectWidth) : CGFloat(format.width)
        let aspectH = format.aspectHeight > 0 ? CGFloat(format.aspectHeight) : CGFloat(format.height)
        let nextAspectSize = NSSize(width: max(aspectW, 1), height: max(aspectH, 1))
        let previousRatio = nativeSignalAspectSize.width / max(nativeSignalAspectSize.height, 1)
        let newRatio = nextAspectSize.width / max(nextAspectSize.height, 1)
        nativeSignalAspectSize = nextAspectSize
        if abs(newRatio - previousRatio) > 0.01 {
            applyAspectRatioToActiveWindow(adjustFrame: aspectRatioMode == .auto)
        }
        refreshHUDNow()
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

    func windowDidResignKey(_ notification: Notification) {
        guard (notification.object as? NSWindow) === activeWindow else { return }
        restoreCursor()
    }

    private func restoreCursor() {
        guard cursorHidden else { return }
        NSCursor.unhide()
        cursorHidden = false
    }

    private func setFloatingBarMenuOpen(_ open: Bool) {
        isFloatingBarMenuOpen = open
        if open {
            restoreCursor()
            hideControlsTask?.cancel()
            hideControlsTask = nil
            floatingBar?.isHidden = false
        } else {
            showVolumeControls()
        }
    }

    @objc private func menuDidBeginTracking(_ notification: Notification) {
        if let menu = notification.object as? NSMenu {
            trackedMenuIDs.insert(ObjectIdentifier(menu))
        }
        restoreCursor()
        hideControlsTask?.cancel()
        hideControlsTask = nil
    }

    @objc private func menuDidEndTracking(_ notification: Notification) {
        if let menu = notification.object as? NSMenu {
            trackedMenuIDs.remove(ObjectIdentifier(menu))
        }
        if !isAnyMenuOpen && floatingBar?.isHidden == false {
            showVolumeControls()
        }
    }

    private func hideVolumeControls(force: Bool = false) {
        guard force || !isAnyMenuOpen else { return }
        floatingBar?.isHidden = true
        guard !isAnyMenuOpen else { return }
        let host = activeWindow
        guard !cursorHidden, host.isKeyWindow, host.attachedSheet == nil,
              NSApp.modalWindow == nil,
              let content = host.contentView else { return }
        let pointer = content.convert(host.mouseLocationOutsideOfEventStream, from: nil)
        guard content.bounds.contains(pointer) else { return }
        NSCursor.hide()
        cursorHidden = true
    }

    private func showVolumeControls() {
        restoreCursor()
        floatingBar?.isHidden = false
        hideControlsTask?.cancel()
        hideControlsTask = nil
        guard !isAnyMenuOpen else { return }
        hideControlsTask = Task { [weak self] in
            do { try await Task.sleep(for: .seconds(3)) }
            catch { return }
            self?.hideVolumeControls()
        }
    }

    @objc private func toggleVolumeControls() {
        guard let floatingBar else { return }
        if floatingBar.isHidden {
            showVolumeControls()
        } else {
            hideControlsTask?.cancel()
            hideVolumeControls(force: true)
        }
    }

    private func formattedUSBDiagnosticsText(_ diag: HD60SUSBDiagnostics) -> String {
        guard diag.connected && diag.productId != 0 else {
            let configuredMode = isUSBBulkEnabled ? "Bulk (alt 4)" : "Isócrono (alt 2)"
            return "Diagnóstico USB (HD60 S)\n• Estado: no conectada (transporte configurado: \(configuredMode))"
        }
        let vidHex = String(format: "0x%04X", diag.vendorId)
        let pidHex = String(format: "0x%04X", diag.productId)
        let genText = (diag.generation == 2) ? "Gen 2 IT6802E" : "Gen 1 MST3367"
        let speedText: String
        switch diag.usbSpeed {
        case 0: speedText = "Low Speed (USB 1.0)"
        case 1: speedText = "Full Speed (USB 1.1)"
        case 2: speedText = "High Speed (USB 2.0)"
        case 3: speedText = "SuperSpeed (USB 3.0)"
        case 4: speedText = "SuperSpeed+ (USB 3.1/3.2)"
        default: speedText = "Desconocida"
        }
        let speedAlert = diag.usbSpeed < 3 ? " ⚠️ ALERTA: enlace USB 2.0 (se requiere USB 3.0 SuperSpeed)" : ""
        let modeText = (diag.transportMode == UInt8(HD60S_TRANSPORT_BULK.rawValue))
            ? "Bulk (interfaz alt \(diag.altInterface))"
            : "Isócrono (interfaz alt \(diag.altInterface))"
        let audioInText = diag.analogSupported
            ? HD60SAudioInputMode(cValue: diag.audioInput).title
            : "Audio HDMI (códec 3,5 mm no detectado)"
        return """
        Diagnóstico USB (HD60 S)
        • Dispositivo: VID \(vidHex) · PID \(pidHex) (\(genText))
        • Velocidad USB: \(speedText)\(speedAlert)
        • Transporte activo: \(modeText)
        • Entrada de audio: \(audioInText)
        • Transferencias USB: \(diag.transferCount) · Errores: \(diag.errorCount)
        """
    }

    @objc private func showInformation() {
        guard activeWindow.attachedSheet == nil, NSApp.modalWindow == nil else { return }
        restoreCursor()
        hideControlsTask?.cancel()
        let metadata = Bundle.main
        let name = metadata.object(forInfoDictionaryKey: "CFBundleName") as? String ?? "ReCapture"
        let version = metadata.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? ""
        let copyright = metadata.object(forInfoDictionaryKey: "NSHumanReadableCopyright") as? String ?? ""
        let diagnostics = activeProbe?.currentDiagnostics() ?? latestDiagnostics
        let usbBlock = formattedUSBDiagnosticsText(diagnostics)
        let alert = NSAlert()
        if diagnostics.connected && diagnostics.usbSpeed < 3 {
            alert.alertStyle = .warning
        }
        alert.messageText = name
        alert.informativeText = """
        Versión \(version)
        \(copyright)

        \(usbBlock)

        ⌘T / ⌘⇧P · Alternar minimonitor flotante
        ⌘F / Doble clic · Alternar pantalla completa
        Esc · Salir de pantalla completa
        M · Silenciar o reactivar audio
        ⌘↑ / ⌘↓ · Subir o bajar volumen
        ⌘I · Mostrar u ocultar HUD técnico
        ⌘B · Mostrar u ocultar la barra flotante
        ⌘Q · Salir de ReCapture
        """
        alert.addButton(withTitle: "Cerrar")
        if isMiniMonitorMode {
            NSApp.activate()
            _ = alert.runModal()
            miniMonitorPanel.orderFront(nil)
            showVolumeControls()
        } else {
            alert.beginSheetModal(for: window) { [weak self] _ in
                self?.showVolumeControls()
            }
        }
    }
#endif

    @objc private func runProbe() {
        startProbeSession(skipBringupIfAwake: false)
    }

    private func startProbeSession(skipBringupIfAwake: Bool) {
        retry.isEnabled = false
        output.string = "Inicializando la HD60 S…"
#if VIEWER
        setViewerSignal(false)
        let probe = CaptureProbe(
            seconds: 0,
            useUSBBulk: isUSBBulkEnabled,
            initialAudioInput: hd60sAudioInput,
            skipBringupIfAwake: skipBringupIfAwake,
            video: mailbox,
            renderer: renderer,
            audio: audio,
            onFormatChanged: { [weak self] format in
                DispatchQueue.main.async {
                    self?.applyVideoFormatChange(format)
                }
            },
            onDiagnosticsChanged: { [weak self] diagnostics in
                DispatchQueue.main.async {
                    self?.applyDiagnosticsUpdate(diagnostics)
                }
            },
            onCodecAudit: { [weak self] audit in
                DispatchQueue.main.async {
                    self?.handleCodecAudit(audit)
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
        activeProbe = probe
#else
        let arguments = ProcessInfo.processInfo.arguments.dropFirst()
        let useBulk = arguments.contains("--usb-bulk")
        let durationArg = arguments.first(where: { !$0.hasPrefix("-") }).flatMap(Int.init) ?? 4
        let duration = min(max(durationArg, 2), 120)
        let probe = CaptureProbe(seconds: duration, useUSBBulk: useBulk, video: nil, audio: nil) { [weak self] message in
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
                    if self.activeProbe === probe {
                        self.activeProbe = nil
                        self.scheduleCaptureRetry()
                    }
#endif
                }
            }
        }
        queue.addOperation(probe)
    }

#if VIEWER
    func applicationDidBecomeActive(_ notification: Notification) {
        guard !transitioningWindowMode else { return }
        activeWindow.makeKeyAndOrderFront(nil)
    }
#endif

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
#if VIEWER
        return false
#else
        return true
#endif
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
#if VIEWER
        saveActiveWindowGeometryNow()
        retryTask?.cancel()
        hideControlsTask?.cancel()
        hudRefreshTask?.cancel()
        saveGeometryTask?.cancel()
        renderer?.stop()
        audio?.shutdown()
        powerController?.releaseImmediately()
        restoreCursor()
        if let keyEventMonitor { NSEvent.removeMonitor(keyEventMonitor) }
        keyEventMonitor = nil
        NotificationCenter.default.removeObserver(self, name: NSMenu.didBeginTrackingNotification, object: nil)
        NotificationCenter.default.removeObserver(self, name: NSMenu.didEndTrackingNotification, object: nil)
        trackedMenuIDs.removeAll()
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
