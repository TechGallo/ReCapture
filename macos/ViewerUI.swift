#if VIEWER
import AppKit

enum AspectRatioMode: String, CaseIterable, Sendable {
    case auto
    case ratio16x9
    case ratio4x3
    case ratio16x10
    case ratio21x9
    case free

    var title: String {
        switch self {
        case .auto: return "Auto"
        case .ratio16x9: return "16:9"
        case .ratio4x3: return "4:3"
        case .ratio16x10: return "16:10"
        case .ratio21x9: return "21:9"
        case .free: return "Libre"
        }
    }

    var fixedSize: NSSize? {
        switch self {
        case .auto, .free: return nil
        case .ratio16x9: return NSSize(width: 16, height: 9)
        case .ratio4x3: return NSSize(width: 4, height: 3)
        case .ratio16x10: return NSSize(width: 16, height: 10)
        case .ratio21x9: return NSSize(width: 21, height: 9)
        }
    }
}

enum HD60SAudioInputMode: String, CaseIterable, Sendable {
    case hdmi
    case analog35mm

    var title: String {
        switch self {
        case .hdmi: return "Audio HDMI"
        case .analog35mm: return "Entrada analógica 3,5 mm (Chat Link)"
        }
    }

    var shortTitle: String {
        switch self {
        case .hdmi: return "HDMI"
        case .analog35mm: return "3,5 mm (Chat Link)"
        }
    }

    var cValue: HD60SAudioInput {
        switch self {
        case .hdmi: return HD60S_AUDIO_INPUT_HDMI
        case .analog35mm: return HD60S_AUDIO_INPUT_ANALOG_35MM
        }
    }

    init(cValue: UInt8) {
        self = (cValue == UInt8(HD60S_AUDIO_INPUT_ANALOG_35MM.rawValue)) ? .analog35mm : .hdmi
    }
}

@MainActor
enum ViewerPreferences {
    private static let defaults = UserDefaults.standard

    private enum Key {
        static let miniMonitorEnabled = "MiniMonitorEnabled"
        static let miniMonitorOverFullscreen = "MiniMonitorOverFullscreen"
        static let aspectRatioMode = "AspectRatioMode"
        static let hudVisible = "HUDVisible"
        static let viewerVolume = "ViewerVolume"
        static let viewerMuted = "ViewerMuted"
        static let audioOutputDeviceUID = "AudioOutputDeviceUID"
        static let standardWindowFrame = "StandardWindowFrame"
        static let standardWindowDisplayID = "StandardWindowDisplayID"
        static let miniMonitorFrame = "MiniMonitorFrame"
        static let miniMonitorDisplayID = "MiniMonitorDisplayID"
        static let usbBulkEnabled = "HD60SUSBBulkEnabled"
        static let hd60sAudioInput = "HD60SAudioInput"
    }

    static let minimumContentSize = NSSize(width: 320, height: 180)

    static var isMiniMonitorEnabled: Bool {
        get { defaults.bool(forKey: Key.miniMonitorEnabled) }
        set { defaults.set(newValue, forKey: Key.miniMonitorEnabled) }
    }

    static var isMiniMonitorOverFullscreen: Bool {
        get { defaults.bool(forKey: Key.miniMonitorOverFullscreen) }
        set { defaults.set(newValue, forKey: Key.miniMonitorOverFullscreen) }
    }

    static var aspectRatioMode: AspectRatioMode {
        get {
            defaults.string(forKey: Key.aspectRatioMode)
                .flatMap(AspectRatioMode.init(rawValue:)) ?? .auto
        }
        set { defaults.set(newValue.rawValue, forKey: Key.aspectRatioMode) }
    }

    static var isHUDVisible: Bool {
        get { defaults.bool(forKey: Key.hudVisible) }
        set { defaults.set(newValue, forKey: Key.hudVisible) }
    }

    static var isUSBBulkEnabled: Bool {
        get { defaults.bool(forKey: Key.usbBulkEnabled) }
        set { defaults.set(newValue, forKey: Key.usbBulkEnabled) }
    }

    static var hd60sAudioInput: HD60SAudioInputMode {
        get {
            defaults.string(forKey: Key.hd60sAudioInput)
                .flatMap(HD60SAudioInputMode.init(rawValue:)) ?? .hdmi
        }
        set { defaults.set(newValue.rawValue, forKey: Key.hd60sAudioInput) }
    }

    static var volume: Float {
        get {
            guard defaults.object(forKey: Key.viewerVolume) != nil else { return 1.0 }
            return min(1.0, max(0.0, defaults.float(forKey: Key.viewerVolume)))
        }
        set { defaults.set(min(1.0, max(0.0, newValue)), forKey: Key.viewerVolume) }
    }

    static var isMuted: Bool {
        get { defaults.bool(forKey: Key.viewerMuted) }
        set { defaults.set(newValue, forKey: Key.viewerMuted) }
    }

    static var audioOutputDeviceUID: String? {
        get {
            guard let value = defaults.string(forKey: Key.audioOutputDeviceUID), !value.isEmpty else {
                return nil
            }
            return value
        }
        set {
            if let newValue, !newValue.isEmpty {
                defaults.set(newValue, forKey: Key.audioOutputDeviceUID)
            } else {
                defaults.removeObject(forKey: Key.audioOutputDeviceUID)
            }
        }
    }

    static func screenDisplayID(for screen: NSScreen?) -> UInt32? {
        guard let number = screen?.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber else {
            return nil
        }
        return number.uint32Value
    }

    static func screen(forDisplayID id: UInt32?) -> NSScreen? {
        guard let id else { return nil }
        return NSScreen.screens.first { screenDisplayID(for: $0) == id }
    }

    static func saveWindowFrame(_ frame: NSRect, screen: NSScreen?, miniMonitor: Bool) {
        let frameKey = miniMonitor ? Key.miniMonitorFrame : Key.standardWindowFrame
        let displayKey = miniMonitor ? Key.miniMonitorDisplayID : Key.standardWindowDisplayID
        defaults.set(NSStringFromRect(frame), forKey: frameKey)
        if let displayID = screenDisplayID(for: screen) {
            defaults.set(Int(displayID), forKey: displayKey)
        }
    }

    static func restoredFrame(miniMonitor: Bool, referenceScreen: NSScreen?) -> NSRect? {
        let frameKey = miniMonitor ? Key.miniMonitorFrame : Key.standardWindowFrame
        let displayKey = miniMonitor ? Key.miniMonitorDisplayID : Key.standardWindowDisplayID
        guard let serialized = defaults.string(forKey: frameKey) else { return nil }
        let parsed = NSRectFromString(serialized)
        guard parsed.width >= 100 && parsed.height >= 100 else { return nil }

        let savedDisplayID = (defaults.object(forKey: displayKey) as? NSNumber)?.uint32Value
        let targetScreen = screen(forDisplayID: savedDisplayID)
            ?? screenContaining(rect: parsed)
            ?? referenceScreen
            ?? NSScreen.main
            ?? NSScreen.screens.first
        guard let visible = targetScreen?.visibleFrame else { return parsed }
        return clampFrame(parsed, toVisibleFrame: visible)
    }

    static func defaultMiniMonitorFrame(aspectRatio: CGFloat, on screen: NSScreen?) -> NSRect {
        let targetScreen = screen ?? NSScreen.main ?? NSScreen.screens.first
        let safeAspect = max(0.5, aspectRatio)
        let width: CGFloat = 480
        let height = max(minimumContentSize.height, (width / safeAspect).rounded())
        guard let visible = targetScreen?.visibleFrame else {
            return NSRect(x: 100, y: 100, width: width, height: height)
        }
        let margin: CGFloat = 24
        let clampedW = min(width, visible.width)
        let clampedH = min(height, visible.height)
        let originX = visible.maxX - clampedW - margin
        let originY = visible.minY + margin
        return clampFrame(
            NSRect(x: originX, y: originY, width: clampedW, height: clampedH),
            toVisibleFrame: visible
        )
    }

    static func clampFrame(_ rect: NSRect, toVisibleFrame visible: NSRect) -> NSRect {
        let width = min(visible.width, max(minimumContentSize.width, rect.width))
        let height = min(visible.height, max(minimumContentSize.height, rect.height))
        let maxX = max(visible.minX, visible.maxX - width)
        let maxY = max(visible.minY, visible.maxY - height)
        let x = min(max(rect.origin.x, visible.minX), maxX)
        let y = min(max(rect.origin.y, visible.minY), maxY)
        return NSRect(x: x.rounded(), y: y.rounded(), width: width.rounded(), height: height.rounded())
    }

    private static func screenContaining(rect: NSRect) -> NSScreen? {
        let center = NSPoint(x: rect.midX, y: rect.midY)
        if let exact = NSScreen.screens.first(where: { $0.frame.contains(center) }) {
            return exact
        }
        return NSScreen.screens.first(where: { $0.frame.intersects(rect) })
    }
}

final class MiniMonitorPanel: NSPanel {
    struct ResizeEdge: OptionSet {
        let rawValue: Int
        static let left   = ResizeEdge(rawValue: 1 << 0)
        static let right  = ResizeEdge(rawValue: 1 << 1)
        static let top    = ResizeEdge(rawValue: 1 << 2)
        static let bottom = ResizeEdge(rawValue: 1 << 3)
    }

    init(contentRect: NSRect) {
        super.init(
            contentRect: contentRect,
            styleMask: [.borderless, .resizable],
            backing: .buffered,
            defer: false
        )
        isFloatingPanel = true
        becomesKeyOnlyIfNeeded = false
        hidesOnDeactivate = false
        collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
        isMovableByWindowBackground = true
        isReleasedWhenClosed = false
        acceptsMouseMovedEvents = true
        isOpaque = false
        backgroundColor = .clear
        hasShadow = true
        contentMinSize = ViewerPreferences.minimumContentSize
    }

    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }

    func applyFloatingLevel(overFullscreen: Bool) {
        level = overFullscreen ? .mainMenu : .floating
        invalidateShadow()
    }

    func resizeEdge(at windowPoint: NSPoint) -> ResizeEdge {
        guard let contentBounds = contentView?.bounds else { return [] }
        let edgeMargin: CGFloat = 8
        let cornerMargin: CGFloat = 14
        let nearLeft = windowPoint.x <= contentBounds.minX + edgeMargin
        let nearRight = windowPoint.x >= contentBounds.maxX - edgeMargin
        let nearBottom = windowPoint.y <= contentBounds.minY + edgeMargin
        let nearTop = windowPoint.y >= contentBounds.maxY - edgeMargin

        var edge: ResizeEdge = []
        if nearLeft { edge.insert(.left) }
        if nearRight { edge.insert(.right) }
        if nearBottom { edge.insert(.bottom) }
        if nearTop { edge.insert(.top) }

        if nearLeft || nearRight {
            if windowPoint.y <= contentBounds.minY + cornerMargin { edge.insert(.bottom) }
            else if windowPoint.y >= contentBounds.maxY - cornerMargin { edge.insert(.top) }
        }
        if nearTop || nearBottom {
            if windowPoint.x <= contentBounds.minX + cornerMargin { edge.insert(.left) }
            else if windowPoint.x >= contentBounds.maxX - cornerMargin { edge.insert(.right) }
        }
        return edge
    }

    func resizeCursor(for edge: ResizeEdge) -> NSCursor {
        if #available(macOS 15.0, *) {
            let position: NSCursor.FrameResizePosition
            switch (edge.contains(.left), edge.contains(.right), edge.contains(.top), edge.contains(.bottom)) {
            case (true, false, true, false): position = .topLeft
            case (false, true, true, false): position = .topRight
            case (true, false, false, true): position = .bottomLeft
            case (false, true, false, true): position = .bottomRight
            case (true, false, false, false): position = .left
            case (false, true, false, false): position = .right
            case (false, false, true, false): position = .top
            case (false, false, false, true): position = .bottom
            default: return .arrow
            }
            return NSCursor.frameResize(position: position, directions: .all)
        } else {
            if edge.contains(.left) || edge.contains(.right) {
                return .resizeLeftRight
            }
            if edge.contains(.top) || edge.contains(.bottom) {
                return .resizeUpDown
            }
            return .arrow
        }
    }

    func performEdgeResize(
        with startEvent: NSEvent,
        edge: ResizeEdge,
        aspectRatio: CGFloat?,
        onDidResize: @escaping (CGFloat) -> Void,
        onFinished: @escaping () -> Void
    ) {
        let startFrame = frame
        let startMouse = NSEvent.mouseLocation
        let minSize = ViewerPreferences.minimumContentSize
        let visibleSize = (screen ?? NSScreen.main)?.visibleFrame.size ?? NSSize(width: 7680, height: 4320)
        let maxWidth = max(minSize.width, visibleSize.width)
        let maxHeight = max(minSize.height, visibleSize.height)
        let cursor = resizeCursor(for: edge)
        cursor.set()

        let hasH = edge.contains(.left) || edge.contains(.right)
        let hasV = edge.contains(.top) || edge.contains(.bottom)

        trackEvents(matching: [.leftMouseDragged, .leftMouseUp], timeout: NSEvent.foreverDuration, mode: .eventTracking) { event, stop in
            guard let event else { return }
            if event.type == .leftMouseUp {
                stop.pointee = true
                onFinished()
                return
            }

            cursor.set()
            let currentMouse = NSEvent.mouseLocation
            let dx = currentMouse.x - startMouse.x
            let dy = currentMouse.y - startMouse.y

            var rawWidth = startFrame.width
            if edge.contains(.right) { rawWidth += dx }
            else if edge.contains(.left) { rawWidth -= dx }

            var rawHeight = startFrame.height
            if edge.contains(.top) { rawHeight += dy }
            else if edge.contains(.bottom) { rawHeight -= dy }

            var width = min(maxWidth, max(minSize.width, rawWidth))
            var height = min(maxHeight, max(minSize.height, rawHeight))

            if let aspect = aspectRatio, aspect > 0 {
                let useHorizontal: Bool
                if hasH && !hasV {
                    useHorizontal = true
                } else if hasV && !hasH {
                    useHorizontal = false
                } else {
                    let normW = abs(rawWidth - startFrame.width) / max(startFrame.width, 1)
                    let normH = abs(rawHeight - startFrame.height) / max(startFrame.height, 1)
                    useHorizontal = normW >= normH
                }

                if useHorizontal {
                    height = (width / aspect).rounded()
                    if height < minSize.height {
                        height = minSize.height
                        width = min(maxWidth, (height * aspect).rounded())
                    } else if height > maxHeight {
                        height = maxHeight
                        width = max(minSize.width, (height * aspect).rounded())
                    }
                } else {
                    width = (height * aspect).rounded()
                    if width < minSize.width {
                        width = minSize.width
                        height = min(maxHeight, (width / aspect).rounded())
                    } else if width > maxWidth {
                        width = maxWidth
                        height = max(minSize.height, (width / aspect).rounded())
                    }
                }
            }

            let newX = edge.contains(.left) ? (startFrame.maxX - width) : startFrame.minX
            let newY: CGFloat
            if edge.contains(.bottom) {
                newY = startFrame.maxY - height
            } else if edge.contains(.top) {
                newY = startFrame.minY
            } else {
                newY = startFrame.maxY - height
            }

            let nextFrame = NSRect(x: newX.rounded(), y: newY.rounded(), width: width.rounded(), height: height.rounded())
            self.setFrame(nextFrame, display: true)
            self.invalidateShadow()
            onDidResize(nextFrame.width)
        }
    }
}

final class FloatingControlsBar: NSVisualEffectView, NSMenuDelegate {
    var onToggleMute: (() -> Void)?
    var onVolumeChanged: ((Float) -> Void)?
    var onSelectAudioOutputDevice: ((String?) -> Void)?
    var onToggleHD60SAudioInput: (() -> Void)?
    var onMenuTrackingChanged: ((Bool) -> Void)?
    var onToggleMiniMonitor: (() -> Void)?
    var onToggleHUD: (() -> Void)?
    var onShowInfo: (() -> Void)?

    private let stack = NSStackView()
    private let muteButton = NSButton()
    private let volumeSlider = NSSlider(value: 1, minValue: 0, maxValue: 1, target: nil, action: nil)
    private let audioOutputPopup = NSPopUpButton(frame: .zero, pullsDown: false)
    private let audioInputButton = NSButton()
    private let pinButton = NSButton()
    private let hudButton = NSButton()
    private let infoButton = NSButton()

    private var audioDevices: [AudioOutputDeviceDescriptor] = [
        AudioOutputDeviceDescriptor(uid: nil, name: "Sistema")
    ]
    private var currentVolume: Float = 1
    private var isMuted = false
    private var audioAvailable = false
    private var hd60sAudioInputAvailable = false
    private var lastContainerWidth: CGFloat = 640

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        appearance = NSAppearance(named: .darkAqua)
        material = .hudWindow
        blendingMode = .withinWindow
        state = .active
        wantsLayer = true
        layer?.cornerRadius = 8
        layer?.masksToBounds = true

        configureControls()
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override var mouseDownCanMoveWindow: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    private func configureControls() {
        configureIconButton(
            muteButton,
            symbolName: "speaker.wave.2.fill",
            accessibilityLabel: "Silenciar audio",
            toolTip: "Silenciar audio (M)",
            action: #selector(handleMuteClicked)
        )

        volumeSlider.target = self
        volumeSlider.action = #selector(handleSliderChanged(_:))
        volumeSlider.controlSize = .small
        volumeSlider.setAccessibilityLabel("Volumen de ReCapture")
        volumeSlider.toolTip = "Volumen (⌘↑ / ⌘↓)"
        let sliderWidth = volumeSlider.widthAnchor.constraint(equalToConstant: 80)
        sliderWidth.priority = NSLayoutConstraint.Priority(999)
        sliderWidth.isActive = true

        audioOutputPopup.controlSize = .small
        audioOutputPopup.font = .systemFont(ofSize: 11)
        audioOutputPopup.target = self
        audioOutputPopup.action = #selector(handleAudioOutputSelected(_:))
        audioOutputPopup.menu?.delegate = self
        audioOutputPopup.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        audioOutputPopup.setContentHuggingPriority(.defaultLow, for: .horizontal)
        let popupMaxWidth = audioOutputPopup.widthAnchor.constraint(lessThanOrEqualToConstant: 108)
        popupMaxWidth.priority = NSLayoutConstraint.Priority(999)
        popupMaxWidth.isActive = true
        updateAudioOutputDevices([], selectedUID: nil)

        configureIconButton(
            audioInputButton,
            symbolName: "cable.connector",
            accessibilityLabel: "Entrada de audio HD60 S",
            toolTip: "Entrada HD60 S: Audio HDMI",
            action: #selector(handleAudioInputClicked)
        )
        audioInputButton.isHidden = true

        configureIconButton(
            pinButton,
            symbolName: "pin",
            accessibilityLabel: "Minimonitor flotante",
            toolTip: "Minimonitor flotante (⌘T / ⌘⇧P)",
            action: #selector(handlePinClicked)
        )

        configureIconButton(
            hudButton,
            symbolName: "speedometer",
            accessibilityLabel: "HUD técnico",
            toolTip: "HUD técnico (⌘I)",
            action: #selector(handleHUDClicked)
        )

        configureIconButton(
            infoButton,
            symbolName: "info.circle",
            accessibilityLabel: "Información y atajos",
            toolTip: "Información y atajos",
            action: #selector(handleInfoClicked)
        )

        stack.orientation = .horizontal
        stack.alignment = .centerY
        stack.spacing = 6
        stack.detachesHiddenViews = true
        stack.translatesAutoresizingMaskIntoConstraints = false
        for view in [muteButton, volumeSlider, audioOutputPopup, audioInputButton, pinButton, hudButton, infoButton] {
            stack.addArrangedSubview(view)
        }
        addSubview(stack)
        NSLayoutConstraint.activate([
            stack.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 10),
            stack.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -10),
            stack.topAnchor.constraint(equalTo: topAnchor, constant: 6),
            stack.bottomAnchor.constraint(equalTo: bottomAnchor, constant: -6),
        ])
    }

    private func configureIconButton(
        _ button: NSButton,
        symbolName: String,
        accessibilityLabel: String,
        toolTip: String,
        action: Selector
    ) {
        button.isBordered = false
        button.bezelStyle = .inline
        button.imagePosition = .imageOnly
        button.target = self
        button.action = action
        button.toolTip = toolTip
        button.setAccessibilityLabel(accessibilityLabel)
        button.image = NSImage(systemSymbolName: symbolName, accessibilityDescription: accessibilityLabel)
        button.contentTintColor = .labelColor
        button.setContentHuggingPriority(.required, for: .horizontal)
        button.setContentCompressionResistancePriority(.required, for: .horizontal)
        button.widthAnchor.constraint(greaterThanOrEqualToConstant: 20).isActive = true
        button.heightAnchor.constraint(greaterThanOrEqualToConstant: 20).isActive = true
    }

    func updateLayout(forContainerWidth width: CGFloat) {
        lastContainerWidth = width
        let shouldHidePopup = width < 380
        if audioOutputPopup.isHidden != shouldHidePopup {
            audioOutputPopup.isHidden = shouldHidePopup
        }
        let shouldHideInput = !hd60sAudioInputAvailable || width < 420
        if audioInputButton.isHidden != shouldHideInput {
            audioInputButton.isHidden = shouldHideInput
        }
    }

    func updateHD60SAudioInput(available: Bool, mode: HD60SAudioInputMode) {
        hd60sAudioInputAvailable = available
        let isAnalog = (mode == .analog35mm)
        let symbol = isAnalog ? "headphones" : "cable.connector"
        audioInputButton.image = NSImage(systemSymbolName: symbol, accessibilityDescription: "Entrada de audio HD60 S")
        audioInputButton.contentTintColor = isAnalog ? .controlAccentColor : .labelColor
        audioInputButton.toolTip = isAnalog
            ? "Entrada HD60 S: Analógica 3,5 mm (Chat Link) · clic para cambiar a HDMI"
            : "Entrada HD60 S: Audio HDMI · clic para cambiar a 3,5 mm (Chat Link)"
        let shouldHideInput = !available || lastContainerWidth < 420
        if audioInputButton.isHidden != shouldHideInput {
            audioInputButton.isHidden = shouldHideInput
        }
    }

    func setVolume(_ volume: Float, muted: Bool, audioEnabled: Bool) {
        currentVolume = min(1, max(0, volume))
        isMuted = muted
        audioAvailable = audioEnabled
        volumeSlider.floatValue = currentVolume
        volumeSlider.isEnabled = audioEnabled
        muteButton.isEnabled = audioEnabled

        let symbolName: String
        if muted || currentVolume <= 0.001 {
            symbolName = "speaker.slash.fill"
        } else if currentVolume < 0.34 {
            symbolName = "speaker.wave.1.fill"
        } else if currentVolume < 0.68 {
            symbolName = "speaker.wave.2.fill"
        } else {
            symbolName = "speaker.wave.3.fill"
        }
        muteButton.image = NSImage(systemSymbolName: symbolName, accessibilityDescription: "Silenciar audio")
        muteButton.contentTintColor = muted ? .systemOrange : .labelColor
    }

    func setMiniMonitorActive(_ active: Bool) {
        let symbol = active ? "pin.fill" : "pin"
        pinButton.image = NSImage(systemSymbolName: symbol, accessibilityDescription: "Minimonitor flotante")
        pinButton.contentTintColor = active ? .controlAccentColor : .labelColor
    }

    func setHUDActive(_ active: Bool) {
        hudButton.contentTintColor = active ? .controlAccentColor : .labelColor
    }

    func updateAudioOutputDevices(
        _ devices: [AudioOutputDeviceDescriptor],
        selectedUID: String?,
        activeDeviceName: String? = nil,
        isUsingFallback: Bool = false
    ) {
        audioOutputPopup.removeAllItems()
        if devices.isEmpty {
            audioDevices = [AudioOutputDeviceDescriptor(uid: nil, name: "Predeterminado del sistema")]
            audioOutputPopup.addItem(withTitle: "Predeterminado del sistema")
            audioOutputPopup.isEnabled = false
            audioOutputPopup.toolTip = "Sin dispositivos de salida de audio disponibles"
            return
        }

        audioDevices = devices
        for device in devices {
            let item = NSMenuItem(title: device.name, action: nil, keyEquivalent: "")
            audioOutputPopup.menu?.addItem(item)
        }
        if let selectedUID, let index = devices.firstIndex(where: { $0.uid == selectedUID }) {
            audioOutputPopup.selectItem(at: index)
        } else {
            audioOutputPopup.selectItem(at: 0)
        }
        audioOutputPopup.isEnabled = true
        if isUsingFallback, let activeDeviceName {
            audioOutputPopup.toolTip = "Dispositivo fijado desconectado · usando \(activeDeviceName)"
        } else if let activeDeviceName {
            audioOutputPopup.toolTip = "Salida de audio: \(activeDeviceName)"
        } else {
            audioOutputPopup.toolTip = "Dispositivo de salida de audio"
        }
    }

    @objc private func handleMuteClicked() { onToggleMute?() }

    @objc private func handleSliderChanged(_ sender: NSSlider) {
        onVolumeChanged?(sender.floatValue)
    }

    @objc private func handleAudioOutputSelected(_ sender: NSPopUpButton) {
        let index = sender.indexOfSelectedItem
        guard index >= 0 && index < audioDevices.count else { return }
        onSelectAudioOutputDevice?(audioDevices[index].uid)
    }

    @objc private func handlePinClicked() { onToggleMiniMonitor?() }
    @objc private func handleAudioInputClicked() { onToggleHD60SAudioInput?() }
    @objc private func handleHUDClicked() { onToggleHUD?() }
    @objc private func handleInfoClicked() { onShowInfo?() }

    func menuWillOpen(_ menu: NSMenu) {
        onMenuTrackingChanged?(true)
    }

    func menuDidClose(_ menu: NSMenu) {
        onMenuTrackingChanged?(false)
    }
}

final class TechnicalHUDView: NSVisualEffectView {
    private let label = NSTextField(labelWithString: "")

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        appearance = NSAppearance(named: .darkAqua)
        material = .hudWindow
        blendingMode = .withinWindow
        state = .active
        wantsLayer = true
        layer?.cornerRadius = 7
        layer?.masksToBounds = true

        label.font = .monospacedDigitSystemFont(ofSize: 11, weight: .medium)
        label.textColor = .white
        label.lineBreakMode = .byTruncatingTail
        label.translatesAutoresizingMaskIntoConstraints = false
        addSubview(label)
        NSLayoutConstraint.activate([
            label.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 8),
            label.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -8),
            label.topAnchor.constraint(equalTo: topAnchor, constant: 5),
            label.bottomAnchor.constraint(equalTo: bottomAnchor, constant: -5),
        ])
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    func update(snapshot: VideoTelemetrySnapshot, signalActive: Bool) {
        guard signalActive else {
            label.stringValue = "Sin señal HDMI"
            return
        }
        let fpsValue = snapshot.measuredFPS > 0 ? snapshot.measuredFPS : snapshot.nominalFPS
        let fpsText = String(format: "%.1f fps", fpsValue)
        let latencyText: String
        if snapshot.avgLatencyMs > 0 {
            latencyText = String(format: "%.1f ms (máx %.1f)", snapshot.avgLatencyMs, snapshot.maxLatencyMs)
        } else {
            latencyText = "-- ms"
        }
        label.stringValue = "\(snapshot.width)×\(snapshot.height) · \(fpsText) · \(latencyText) · desc \(snapshot.droppedFrames)"
    }
}
#endif
