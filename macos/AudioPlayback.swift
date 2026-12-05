import AudioToolbox
import CoreAudio
import Darwin
import Dispatch
import OSLog
import os

struct AudioOutputDeviceDescriptor: Sendable, Equatable {
    let uid: String?
    let name: String
}

struct AudioOutputState: Sendable, Equatable {
    let devices: [AudioOutputDeviceDescriptor]
    let preferredUID: String?
    let effectiveSelectedUID: String?
    let activeDeviceName: String?
    let defaultDeviceName: String?
    let isUsingFallback: Bool
    let outputSampleRate: Double
    let bufferFrames: UInt32
}

private struct AudioBuffer {
    static let capacity = 9_600
    static let startupFrames = 2_880
    static let gainRampSeconds: Double = 0.010

    var samples = [Float](repeating: 0, count: capacity * 2)
    var readFrame = 0
    var writeFrame = 0
    var count = 0
    var playing = false
    var fraction = 0.0
    var inputSampleRate: Double = 48_000.0
    var outputSampleRate: Double = 48_000.0
    var outputBufferFrames: Int = 128
    var currentGain: Float = 0.0
    var targetGain: Float = 0.0
    var gainStepPerFrame: Float = 0.0
    var rateLocked = false
    var rateWindowStart: Double = 0
    var rateWindowFrames = 0
    var rateCandidate: Double = 0
    var rateCandidateStreak = 0
    var rendered: UInt64 = 0
    var underruns = 0
    var overruns = 0

    mutating func reset() {
        readFrame = 0
        writeFrame = 0
        count = 0
        playing = false
        fraction = 0
        currentGain = 0.0
        recomputeGainStep()
        rateLocked = false
        rateWindowStart = 0
        rateWindowFrames = 0
        rateCandidate = 0
        rateCandidateStreak = 0
    }

    mutating func setOutputFormat(sampleRate: Double, bufferFrames: Int) {
        outputSampleRate = max(8_000.0, sampleRate)
        outputBufferFrames = max(16, bufferFrames)
        recomputeGainStep()
    }

    mutating func setTargetGain(_ gain: Float) {
        let clamped = min(1.0, max(0.0, gain))
        targetGain = clamped
        recomputeGainStep()
    }

    private mutating func recomputeGainStep() {
        let rampFrames = max(1, Int((max(8_000.0, outputSampleRate) * Self.gainRampSeconds).rounded()))
        gainStepPerFrame = (targetGain - currentGain) / Float(rampFrames)
    }

    private static func quantizeSampleRate(_ rawRate: Double) -> Double {
        let standardRates: [Double] = [8_000, 12_000, 16_000, 22_050, 24_000, 32_000, 44_100, 48_000, 96_000]
        var bestRate: Double?
        var bestDelta = Double.greatestFiniteMagnitude
        for target in standardRates {
            let delta = abs(rawRate - target)
            if delta <= target * 0.05 && delta < bestDelta {
                bestDelta = delta
                bestRate = target
            }
        }
        if let bestRate {
            return bestRate
        }
        return min(96_000.0, max(8_000.0, rawRate.rounded()))
    }

    mutating func append(_ packet: UnsafeRawBufferPointer, receivedAt now: Double) -> Double? {
        let frames = packet.count / 4
        guard frames > 0 else { return nil }
        if count + frames > Self.capacity {
            let discarded = count + frames - Self.capacity
            readFrame = (readFrame + discarded) % Self.capacity
            count -= discarded
            overruns += 1
        }
        for index in 0..<frames {
            for channel in 0..<2 {
                let offset = (index * 2 + channel) * MemoryLayout<Int16>.size
                let sample = packet.loadUnaligned(fromByteOffset: offset, as: Int16.self)
                samples[writeFrame * 2 + channel] = Float(Int16(littleEndian: sample)) / 32768
            }
            writeFrame = (writeFrame + 1) % Self.capacity
        }
        count += frames

        var adoptedRate: Double?
        if rateWindowStart == 0 {
            rateWindowStart = now
            rateWindowFrames = 0
        } else {
            rateWindowFrames += frames
            let elapsed = now - rateWindowStart
            if !rateLocked && rateWindowFrames >= 2_400 && elapsed >= 0.045 {
                let quantized = Self.quantizeSampleRate(Double(rateWindowFrames) / elapsed)
                rateLocked = true
                rateWindowStart = now
                rateWindowFrames = 0
                rateCandidate = 0
                rateCandidateStreak = 0
                if abs(quantized - inputSampleRate) > 100 {
                    inputSampleRate = quantized
                    adoptedRate = quantized
                }
            } else if rateLocked && elapsed >= 0.50 {
                let quantized = Self.quantizeSampleRate(Double(rateWindowFrames) / elapsed)
                rateWindowStart = now
                rateWindowFrames = 0
                if abs(quantized - inputSampleRate) > inputSampleRate * 0.03 {
                    if abs(quantized - rateCandidate) <= max(100.0, quantized * 0.03) {
                        rateCandidateStreak += 1
                    } else {
                        rateCandidate = quantized
                        rateCandidateStreak = 1
                    }
                    if rateCandidateStreak >= 2 {
                        inputSampleRate = quantized
                        rateCandidate = 0
                        rateCandidateStreak = 0
                        adoptedRate = quantized
                    }
                } else {
                    rateCandidate = 0
                    rateCandidateStreak = 0
                }
            }
        }
        return adoptedRate
    }

    mutating func render(_ frames: Int, buffers: UnsafeMutableAudioBufferListPointer) -> Bool {
        guard frames > 0, buffers.count >= 1 else { return false }

        let safeOutRate = max(8_000.0, outputSampleRate)
        let baseRate = inputSampleRate / safeOutRate

        let isStereo: Bool
        let safeFrames: Int
        let leftPtr: UnsafeMutablePointer<Float>
        let rightPtr: UnsafeMutablePointer<Float>?

        if buffers.count >= 2 {
            guard let ptr0 = buffers[0].mData?.assumingMemoryBound(to: Float.self),
                  let ptr1 = buffers[1].mData?.assumingMemoryBound(to: Float.self) else {
                return false
            }
            let cap0 = Int(buffers[0].mDataByteSize) / MemoryLayout<Float>.size
            let cap1 = Int(buffers[1].mDataByteSize) / MemoryLayout<Float>.size
            safeFrames = min(frames, cap0, cap1)
            guard safeFrames > 0 else { return false }
            isStereo = true
            leftPtr = ptr0
            rightPtr = ptr1
        } else {
            guard let ptr0 = buffers[0].mData?.assumingMemoryBound(to: Float.self) else {
                return false
            }
            let cap0 = Int(buffers[0].mDataByteSize) / MemoryLayout<Float>.size
            safeFrames = min(frames, cap0)
            guard safeFrames > 0 else { return false }
            isStereo = false
            leftPtr = ptr0
            rightPtr = nil
        }

        let minRequiredFill = Int(ceil(Double(max(outputBufferFrames, safeFrames)) * baseRate)) * 2
        let nominalFill = Int((0.060 * inputSampleRate).rounded())
        let targetFill = max(512, min(Self.capacity / 2, max(nominalFill, minRequiredFill)))

        if !playing && ((rateLocked && count >= targetFill) || count >= max(targetFill * 2, Self.startupFrames)) {
            playing = true
        }
        // The HDMI clock and output device clock can run at slightly
        // different rates. Keep the fill near the target fill level.
        let deviation = Double(count - targetFill) / Double(targetFill)
        let rate = baseRate * (1.0 + min(0.006, max(-0.006, deviation * 0.015)))
        let needed = Int(ceil(fraction + Double(safeFrames) * rate)) + 2
        if playing && count <= needed {
            underruns += 1
            playing = false
            fraction = 0
            currentGain = 0.0
            recomputeGainStep()
        }
        guard playing else { return false }

        for index in 0..<safeFrames {
            let next = (readFrame + 1) % Self.capacity
            let mix = Float(fraction)
            let leftSample = samples[readFrame * 2]
            let rightSample = samples[readFrame * 2 + 1]
            let interpLeft = leftSample + (samples[next * 2] - leftSample) * mix
            let interpRight = rightSample + (samples[next * 2 + 1] - rightSample) * mix

            if currentGain != targetGain {
                let nextGain = currentGain + gainStepPerFrame
                if (gainStepPerFrame >= 0 && nextGain >= targetGain)
                    || (gainStepPerFrame <= 0 && nextGain <= targetGain) {
                    currentGain = targetGain
                    gainStepPerFrame = 0
                } else {
                    currentGain = nextGain
                }
            }
            let gain = currentGain
            if isStereo, let rightPtr {
                leftPtr[index] = interpLeft * gain
                rightPtr[index] = interpRight * gain
            } else {
                leftPtr[index] = (interpLeft + interpRight) * 0.5 * gain
            }

            fraction += rate
            let consumed = Int(fraction)
            fraction -= Double(consumed)
            readFrame = (readFrame + consumed) % Self.capacity
            count = max(0, count - consumed)
        }

        if safeFrames < frames {
            let writtenBytes = safeFrames * MemoryLayout<Float>.size
            let zeroCount0 = Int(buffers[0].mDataByteSize) - writtenBytes
            if zeroCount0 > 0, let data0 = buffers[0].mData {
                memset(data0.advanced(by: writtenBytes), 0, zeroCount0)
            }
            if isStereo, buffers.count >= 2 {
                let zeroCount1 = Int(buffers[1].mDataByteSize) - writtenBytes
                if zeroCount1 > 0, let data1 = buffers[1].mData {
                    memset(data1.advanced(by: writtenBytes), 0, zeroCount1)
                }
            }
        }
        if buffers.count > (isStereo ? 2 : 1) {
            let startIdx = isStereo ? 2 : 1
            for ch in startIdx..<buffers.count {
                if let data = buffers[ch].mData, buffers[ch].mDataByteSize > 0 {
                    memset(data, 0, Int(buffers[ch].mDataByteSize))
                }
            }
        }

        rendered += UInt64(safeFrames)
        return true
    }
}

private final class AudioRenderContext: @unchecked Sendable {
    let buffer = OSAllocatedUnfairLock(initialState: AudioBuffer())
}

private func auhalRenderCallback(
    inRefCon: UnsafeMutableRawPointer,
    ioActionFlags: UnsafeMutablePointer<AudioUnitRenderActionFlags>,
    inTimeStamp: UnsafePointer<AudioTimeStamp>,
    inBusNumber: UInt32,
    inNumberFrames: UInt32,
    ioData: UnsafeMutablePointer<AudioBufferList>?
) -> OSStatus {
    guard let ioData else { return noErr }
    let context = Unmanaged<AudioRenderContext>.fromOpaque(inRefCon).takeUnretainedValue()
    let buffers = UnsafeMutableAudioBufferListPointer(ioData)
    let rendered = context.buffer.withLockIfAvailable {
        $0.render(Int(inNumberFrames), buffers: buffers)
    } ?? false

    if !rendered {
        ioActionFlags.pointee.insert(.unitRenderAction_OutputIsSilence)
        for channel in buffers {
            if let data = channel.mData, channel.mDataByteSize > 0 {
                memset(data, 0, Int(channel.mDataByteSize))
            }
        }
    }
    return noErr
}

private struct AudioPlaybackError: LocalizedError {
    let errorDescription: String?
    init(_ message: String) { errorDescription = message }
}

private struct CoreAudioDeviceEntry: Equatable {
    let id: AudioDeviceID
    let uid: String
    let name: String
}

private enum CoreAudioHAL {
    static let systemDefaultTitle = "Predeterminado del sistema"

    static func readCFStringProperty(
        objectID: AudioObjectID,
        selector: AudioObjectPropertySelector,
        scope: AudioObjectPropertyScope = kAudioObjectPropertyScopeGlobal,
        element: AudioObjectPropertyElement = kAudioObjectPropertyElementMain
    ) -> String? {
        var address = AudioObjectPropertyAddress(mSelector: selector, mScope: scope, mElement: element)
        guard AudioObjectHasProperty(objectID, &address) else { return nil }
        var rawCF: Unmanaged<CFString>?
        var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        let status = AudioObjectGetPropertyData(objectID, &address, 0, nil, &size, &rawCF)
        guard status == noErr, let cfString = rawCF?.takeRetainedValue() else { return nil }
        return cfString as String
    }

    static func readUInt32Property(
        objectID: AudioObjectID,
        selector: AudioObjectPropertySelector,
        scope: AudioObjectPropertyScope = kAudioObjectPropertyScopeGlobal,
        element: AudioObjectPropertyElement = kAudioObjectPropertyElementMain
    ) -> UInt32? {
        var address = AudioObjectPropertyAddress(mSelector: selector, mScope: scope, mElement: element)
        guard AudioObjectHasProperty(objectID, &address) else { return nil }
        var value: UInt32 = 0
        var size = UInt32(MemoryLayout<UInt32>.size)
        let status = AudioObjectGetPropertyData(objectID, &address, 0, nil, &size, &value)
        return status == noErr ? value : nil
    }

    static func readFloat64Property(
        objectID: AudioObjectID,
        selector: AudioObjectPropertySelector,
        scope: AudioObjectPropertyScope = kAudioObjectPropertyScopeGlobal,
        element: AudioObjectPropertyElement = kAudioObjectPropertyElementMain
    ) -> Double? {
        var address = AudioObjectPropertyAddress(mSelector: selector, mScope: scope, mElement: element)
        guard AudioObjectHasProperty(objectID, &address) else { return nil }
        var value: Float64 = 0
        var size = UInt32(MemoryLayout<Float64>.size)
        let status = AudioObjectGetPropertyData(objectID, &address, 0, nil, &size, &value)
        return status == noErr ? Double(value) : nil
    }

    static func defaultOutputDeviceID() -> AudioDeviceID {
        let id = readUInt32Property(
            objectID: AudioObjectID(kAudioObjectSystemObject),
            selector: kAudioHardwarePropertyDefaultOutputDevice
        ) ?? AudioDeviceID(kAudioObjectUnknown)
        return id
    }

    static func isDeviceAlive(_ deviceID: AudioDeviceID) -> Bool {
        guard deviceID != AudioDeviceID(kAudioObjectUnknown) else { return false }
        return (readUInt32Property(objectID: deviceID, selector: kAudioDevicePropertyDeviceIsAlive) ?? 1) != 0
    }

    static func outputChannelCount(for deviceID: AudioDeviceID) -> UInt32 {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyStreamConfiguration,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        var size: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(deviceID, &address, 0, nil, &size) == noErr,
              size >= UInt32(MemoryLayout<AudioBufferList>.size) else {
            return 0
        }
        let raw = UnsafeMutableRawPointer.allocate(byteCount: Int(size), alignment: MemoryLayout<AudioBufferList>.alignment)
        defer { raw.deallocate() }
        guard AudioObjectGetPropertyData(deviceID, &address, 0, nil, &size, raw) == noErr else {
            return 0
        }
        let list = UnsafeMutableAudioBufferListPointer(raw.assumingMemoryBound(to: AudioBufferList.self))
        var channels: UInt32 = 0
        for buf in list {
            channels += buf.mNumberChannels
        }
        return channels
    }

    static func enumerateOutputDevices() -> [CoreAudioDeviceEntry] {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var size: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(AudioObjectID(kAudioObjectSystemObject), &address, 0, nil, &size) == noErr,
              size > 0 else {
            return []
        }
        let count = Int(size) / MemoryLayout<AudioDeviceID>.size
        guard count > 0 else { return [] }
        var deviceIDs = [AudioDeviceID](repeating: AudioDeviceID(kAudioObjectUnknown), count: count)
        let status = deviceIDs.withUnsafeMutableBytes { bytes -> OSStatus in
            guard let base = bytes.baseAddress else { return -1 }
            return AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &address, 0, nil, &size, base)
        }
        guard status == noErr else { return [] }

        var entries: [CoreAudioDeviceEntry] = []
        entries.reserveCapacity(count)
        for deviceID in deviceIDs where deviceID != AudioDeviceID(kAudioObjectUnknown) {
            guard isDeviceAlive(deviceID), outputChannelCount(for: deviceID) > 0 else { continue }
            guard let uid = readCFStringProperty(objectID: deviceID, selector: kAudioDevicePropertyDeviceUID),
                  !uid.isEmpty else { continue }
            let name = readCFStringProperty(objectID: deviceID, selector: kAudioObjectPropertyName) ?? uid
            entries.append(CoreAudioDeviceEntry(id: deviceID, uid: uid, name: name))
        }
        entries.sort {
            let cmp = $0.name.localizedStandardCompare($1.name)
            if cmp != .orderedSame { return cmp == .orderedAscending }
            return $0.uid < $1.uid
        }
        return entries
    }

    static func nominalSampleRate(for deviceID: AudioDeviceID) -> Double {
        if let rate = readFloat64Property(
            objectID: deviceID,
            selector: kAudioDevicePropertyNominalSampleRate
        ), rate > 0 {
            return rate
        }
        return 48_000.0
    }

    static func negotiateBufferFrameSize(for deviceID: AudioDeviceID, targetFrames: UInt32 = 128) -> UInt32 {
        let currentFrames = readUInt32Property(
            objectID: deviceID,
            selector: kAudioDevicePropertyBufferFrameSize,
            scope: kAudioDevicePropertyScopeOutput
        ) ?? readUInt32Property(
            objectID: deviceID,
            selector: kAudioDevicePropertyBufferFrameSize
        ) ?? targetFrames

        var rangeAddress = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyBufferFrameSizeRange,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        var range = AudioValueRange(mMinimum: Double(targetFrames), mMaximum: Double(max(targetFrames, currentFrames)))
        var rangeSize = UInt32(MemoryLayout<AudioValueRange>.size)
        if AudioObjectHasProperty(deviceID, &rangeAddress) {
            _ = AudioObjectGetPropertyData(deviceID, &rangeAddress, 0, nil, &rangeSize, &range)
        } else {
            rangeAddress.mScope = kAudioObjectPropertyScopeGlobal
            if AudioObjectHasProperty(deviceID, &rangeAddress) {
                _ = AudioObjectGetPropertyData(deviceID, &rangeAddress, 0, nil, &rangeSize, &range)
            }
        }

        let minAllowed = max(16.0, range.mMinimum)
        let maxAllowed = max(minAllowed, range.mMaximum)
        let clampedTarget = UInt32(min(maxAllowed, max(minAllowed, Double(targetFrames))).rounded())

        if currentFrames > clampedTarget {
            var sizeAddress = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyBufferFrameSize,
                mScope: kAudioDevicePropertyScopeOutput,
                mElement: kAudioObjectPropertyElementMain
            )
            if !AudioObjectHasProperty(deviceID, &sizeAddress) {
                sizeAddress.mScope = kAudioObjectPropertyScopeGlobal
            }
            var settable = DarwinBoolean(false)
            if AudioObjectIsPropertySettable(deviceID, &sizeAddress, &settable) == noErr, settable.boolValue {
                var requested = clampedTarget
                _ = AudioObjectSetPropertyData(
                    deviceID,
                    &sizeAddress,
                    0,
                    nil,
                    UInt32(MemoryLayout<UInt32>.size),
                    &requested
                )
            }
        }

        let finalFrames = readUInt32Property(
            objectID: deviceID,
            selector: kAudioDevicePropertyBufferFrameSize,
            scope: kAudioDevicePropertyScopeOutput
        ) ?? readUInt32Property(
            objectID: deviceID,
            selector: kAudioDevicePropertyBufferFrameSize
        ) ?? currentFrames
        return max(16, finalFrames)
    }
}

final class AudioPlayback: @unchecked Sendable {
    static let bytesPerPacket = 480 * 2 * MemoryLayout<Int16>.size

    var onOutputStateChanged: (@Sendable (AudioOutputState) -> Void)?

    private let logger = Logger(subsystem: "com.techgallo.recapture.viewer", category: "audio")
    private let renderContext = AudioRenderContext()
    private let controlQueue = DispatchQueue(label: "com.techgallo.recapture.audio.control", qos: .userInitiated)
    private let controlQueueKey = DispatchSpecificKey<UInt8>()
    private let controlQueueMarker: UInt8 = 1

    private var audioUnit: AudioComponentInstance?
    private var isInitialized = false
    private var isRunning = false
    private var isShutDown = false

    private var currentDeviceID = AudioDeviceID(kAudioObjectUnknown)
    private var currentDeviceName: String?
    private var observedDeviceID = AudioDeviceID(kAudioObjectUnknown)
    private var currentOutputSampleRate: Double = 48_000.0
    private var currentBufferFrames: UInt32 = 128
    private var currentChannelCount: UInt32 = 2

    private var preferredDeviceUID: String?
    private var volume: Float
    private var muted: Bool
    private var signalActive = false
    private var videoFeedActive = true

    private var pendingRefreshWorkItem: DispatchWorkItem?
    private var pendingStopWorkItem: DispatchWorkItem?
    private var pendingForceReconfigure = false
    private var latestState: AudioOutputState

    private var devicesListenerBlock: AudioObjectPropertyListenerBlock?
    private var defaultOutputListenerBlock: AudioObjectPropertyListenerBlock?
    private var deviceSampleRateListenerBlock: AudioObjectPropertyListenerBlock?
    private var deviceStreamFormatListenerBlock: AudioObjectPropertyListenerBlock?
    private var deviceAliveListenerBlock: AudioObjectPropertyListenerBlock?

    private var packets = 0

    init(preferredDeviceUID: String? = nil, initialVolume: Float = 1.0, initialMuted: Bool = false) throws {
        self.preferredDeviceUID = (preferredDeviceUID?.isEmpty == false) ? preferredDeviceUID : nil
        self.volume = min(1.0, max(0.0, initialVolume))
        self.muted = initialMuted
        self.latestState = AudioOutputState(
            devices: [AudioOutputDeviceDescriptor(uid: nil, name: CoreAudioHAL.systemDefaultTitle)],
            preferredUID: self.preferredDeviceUID,
            effectiveSelectedUID: nil,
            activeDeviceName: nil,
            defaultDeviceName: nil,
            isUsingFallback: false,
            outputSampleRate: 48_000.0,
            bufferFrames: 128
        )
        controlQueue.setSpecific(key: controlQueueKey, value: controlQueueMarker)

        try runSyncOnControlQueue {
            try self.setupAudioUnitOnControlQueue()
            self.installSystemListenersOnControlQueue()
            self.refreshTopologyOnControlQueue(forceReconfigure: true, reason: "inicio")
        }
    }

    deinit {
        shutdown()
    }

    func shutdown() {
        runSyncOnControlQueue {
            guard !self.isShutDown else { return }
            self.isShutDown = true
            self.pendingRefreshWorkItem?.cancel()
            self.pendingRefreshWorkItem = nil
            self.pendingStopWorkItem?.cancel()
            self.pendingStopWorkItem = nil
            self.removeDeviceListenersOnControlQueue()
            self.removeSystemListenersOnControlQueue()
            self.teardownAudioUnitOnControlQueue()
        }
    }

    func currentOutputState() -> AudioOutputState {
        runSyncOnControlQueue { latestState }
    }

    func setVolume(_ volume: Float) {
        let clamped = min(1.0, max(0.0, volume))
        controlQueue.async { [weak self] in
            guard let self, !self.isShutDown else { return }
            self.volume = clamped
            self.applyEffectiveGainOnControlQueue()
        }
    }

    func setMuted(_ muted: Bool) {
        controlQueue.async { [weak self] in
            guard let self, !self.isShutDown else { return }
            self.muted = muted
            self.applyEffectiveGainOnControlQueue()
        }
    }

    func setSignalActive(_ active: Bool) {
        controlQueue.async { [weak self] in
            guard let self, !self.isShutDown else { return }
            guard self.signalActive != active else { return }
            self.signalActive = active
            self.updatePlaybackRunStateOnControlQueue(reason: active ? "señal HDMI activa" : "sin señal HDMI")
        }
    }

    func setVideoFeedActive(_ active: Bool) {
        controlQueue.async { [weak self] in
            guard let self, !self.isShutDown else { return }
            guard self.videoFeedActive != active else { return }
            self.videoFeedActive = active
            self.updatePlaybackRunStateOnControlQueue(reason: active ? "vídeo reanudado" : "sin fotogramas de vídeo durante 10 s")
        }
    }

    func selectOutputDevice(uid: String?) {
        let normalized = (uid?.isEmpty == false) ? uid : nil
        controlQueue.async { [weak self] in
            guard let self, !self.isShutDown else { return }
            self.preferredDeviceUID = normalized
            self.pendingRefreshWorkItem?.cancel()
            self.pendingRefreshWorkItem = nil
            self.pendingForceReconfigure = false
            self.refreshTopologyOnControlQueue(forceReconfigure: true, reason: "selección de usuario")
        }
    }

    func resetBuffer() {
        renderContext.buffer.withLockUnchecked { $0.reset() }
    }

    func enqueuePCM(_ bytes: UnsafeRawPointer, count: Int) {
        autoreleasepool {
            let now = Double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) * 1e-9
            let adoptedRate = renderContext.buffer.withLockUnchecked {
                $0.append(UnsafeRawBufferPointer(start: bytes, count: count), receivedAt: now)
            }
            if let adoptedRate {
                logger.notice("Frecuencia PCM de entrada: \(Int(adoptedRate.rounded()), privacy: .public) Hz")
            }
            reportProgress()
        }
    }

    private func reportProgress() {
        packets += 1
        if packets.isMultiple(of: 1_000) {
            let (frames, underruns, overruns, inputRate, outputRate) = renderContext.buffer.withLock {
                (
                    $0.rendered,
                    $0.underruns,
                    $0.overruns,
                    Int($0.inputSampleRate.rounded()),
                    Int($0.outputSampleRate.rounded())
                )
            }
            logger.notice(
                "PCM reproducido: \(frames, privacy: .public) muestras por canal (\(inputRate, privacy: .public) Hz → \(outputRate, privacy: .public) Hz); vaciados: \(underruns, privacy: .public); desbordamientos: \(overruns, privacy: .public)"
            )
        }
    }

    private func runSyncOnControlQueue<T>(_ body: () throws -> T) rethrows -> T {
        if DispatchQueue.getSpecific(key: controlQueueKey) == controlQueueMarker {
            return try body()
        }
        return try controlQueue.sync(execute: body)
    }

    private var shouldRunOnControlQueue: Bool {
        !isShutDown && signalActive && videoFeedActive
    }

    private func applyEffectiveGainOnControlQueue() {
        let target: Float = (shouldRunOnControlQueue && !muted) ? volume : 0.0
        renderContext.buffer.withLockUnchecked { $0.setTargetGain(target) }
    }

    private func updatePlaybackRunStateOnControlQueue(reason: String) {
        if shouldRunOnControlQueue {
            pendingStopWorkItem?.cancel()
            pendingStopWorkItem = nil
            applyEffectiveGainOnControlQueue()
            if !isInitialized {
                refreshTopologyOnControlQueue(forceReconfigure: true, reason: reason)
            }
            startAudioUnitIfNeededOnControlQueue(reason: reason)
        } else {
            renderContext.buffer.withLockUnchecked { $0.setTargetGain(0.0) }
            guard isRunning else {
                resetBuffer()
                return
            }
            pendingStopWorkItem?.cancel()
            let bufferDurationMs = (Double(currentBufferFrames) / max(8_000.0, currentOutputSampleRate)) * 1000.0
            let stopDelayMs = min(60, max(25, Int(ceil(bufferDurationMs * 2.0))))
            let work = DispatchWorkItem { [weak self] in
                guard let self, !self.isShutDown else { return }
                self.pendingStopWorkItem = nil
                guard !self.shouldRunOnControlQueue else { return }
                self.stopAudioUnitIfNeededOnControlQueue(reason: reason)
                self.resetBuffer()
            }
            pendingStopWorkItem = work
            controlQueue.asyncAfter(deadline: .now() + .milliseconds(stopDelayMs), execute: work)
        }
    }

    private func setupAudioUnitOnControlQueue() throws {
        var desc = AudioComponentDescription(
            componentType: kAudioUnitType_Output,
            componentSubType: kAudioUnitSubType_HALOutput,
            componentManufacturer: kAudioUnitManufacturer_Apple,
            componentFlags: 0,
            componentFlagsMask: 0
        )
        guard let component = AudioComponentFindNext(nil, &desc) else {
            throw AudioPlaybackError("No se encontró el componente Core Audio AUHAL.")
        }
        var instance: AudioComponentInstance?
        let createStatus = AudioComponentInstanceNew(component, &instance)
        guard createStatus == noErr, let unit = instance else {
            throw AudioPlaybackError("No se pudo crear la instancia AUHAL (OSStatus \(createStatus)).")
        }

        var enableOutput: UInt32 = 1
        var disableInput: UInt32 = 0
        let outStatus = AudioUnitSetProperty(
            unit,
            kAudioOutputUnitProperty_EnableIO,
            kAudioUnitScope_Output,
            0,
            &enableOutput,
            UInt32(MemoryLayout<UInt32>.size)
        )
        let inStatus = AudioUnitSetProperty(
            unit,
            kAudioOutputUnitProperty_EnableIO,
            kAudioUnitScope_Input,
            1,
            &disableInput,
            UInt32(MemoryLayout<UInt32>.size)
        )
        if outStatus != noErr || inStatus != noErr {
            AudioComponentInstanceDispose(unit)
            throw AudioPlaybackError("Error al habilitar salida AUHAL (\(outStatus)/\(inStatus)).")
        }

        var callbackStruct = AURenderCallbackStruct(
            inputProc: auhalRenderCallback,
            inputProcRefCon: Unmanaged.passUnretained(renderContext).toOpaque()
        )
        let cbStatus = AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_SetRenderCallback,
            kAudioUnitScope_Input,
            0,
            &callbackStruct,
            UInt32(MemoryLayout<AURenderCallbackStruct>.size)
        )
        if cbStatus != noErr {
            AudioComponentInstanceDispose(unit)
            throw AudioPlaybackError("No se pudo registrar el callback AUHAL (OSStatus \(cbStatus)).")
        }

        audioUnit = unit
        isInitialized = false
        isRunning = false
    }

    private func teardownAudioUnitOnControlQueue() {
        guard let unit = audioUnit else {
            isRunning = false
            isInitialized = false
            return
        }
        if isRunning {
            AudioOutputUnitStop(unit)
            isRunning = false
        }
        if isInitialized {
            AudioUnitUninitialize(unit)
            isInitialized = false
        }
        AudioComponentInstanceDispose(unit)
        audioUnit = nil
    }

    private func startAudioUnitIfNeededOnControlQueue(reason: String) {
        guard shouldRunOnControlQueue, let unit = audioUnit, isInitialized, !isRunning else { return }
        applyEffectiveGainOnControlQueue()
        let status = AudioOutputUnitStart(unit)
        if status == noErr {
            isRunning = true
            let deviceName = currentDeviceName ?? latestState.activeDeviceName ?? CoreAudioHAL.systemDefaultTitle
            logger.notice(
                "AUHAL iniciada: \(deviceName, privacy: .public) (\(Int(self.currentOutputSampleRate.rounded()), privacy: .public) Hz, \(self.currentBufferFrames, privacy: .public) muestras; motivo: \(reason, privacy: .public))."
            )
        } else {
            logger.error("Error al iniciar AUHAL (OSStatus \(status, privacy: .public)); reintentando sobre predeterminado.")
            recreateAndRecoverDefaultOnControlQueue(reason: "error AudioOutputUnitStart \(status)")
        }
    }

    private func stopAudioUnitIfNeededOnControlQueue(reason: String) {
        guard isRunning, let unit = audioUnit else { return }
        let status = AudioOutputUnitStop(unit)
        isRunning = false
        if status == noErr {
            logger.notice("AUHAL detenida (motivo: \(reason, privacy: .public)).")
        } else {
            logger.error("AUHAL detenida con OSStatus \(status, privacy: .public) (motivo: \(reason, privacy: .public)).")
        }
    }

    private func installSystemListenersOnControlQueue() {
        let systemObj = AudioObjectID(kAudioObjectSystemObject)

        var devicesAddr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let devBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            self?.scheduleRefreshOnControlQueue(forceReconfigure: false)
        }
        if AudioObjectAddPropertyListenerBlock(systemObj, &devicesAddr, controlQueue, devBlock) == noErr {
            devicesListenerBlock = devBlock
        }

        var defaultAddr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let defBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            self?.scheduleRefreshOnControlQueue(forceReconfigure: false)
        }
        if AudioObjectAddPropertyListenerBlock(systemObj, &defaultAddr, controlQueue, defBlock) == noErr {
            defaultOutputListenerBlock = defBlock
        }
    }

    private func removeSystemListenersOnControlQueue() {
        let systemObj = AudioObjectID(kAudioObjectSystemObject)
        if let block = devicesListenerBlock {
            var addr = AudioObjectPropertyAddress(
                mSelector: kAudioHardwarePropertyDevices,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            removeListenerIgnoringBadObject(objectID: systemObj, address: &addr, block: block)
            devicesListenerBlock = nil
        }
        if let block = defaultOutputListenerBlock {
            var addr = AudioObjectPropertyAddress(
                mSelector: kAudioHardwarePropertyDefaultOutputDevice,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            removeListenerIgnoringBadObject(objectID: systemObj, address: &addr, block: block)
            defaultOutputListenerBlock = nil
        }
    }

    private func installDeviceListenersOnControlQueue(deviceID: AudioDeviceID) {
        removeDeviceListenersOnControlQueue()
        guard deviceID != AudioDeviceID(kAudioObjectUnknown) else { return }
        observedDeviceID = deviceID

        var rateAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyNominalSampleRate,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let rateBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            self?.scheduleRefreshOnControlQueue(forceReconfigure: true)
        }
        if AudioObjectAddPropertyListenerBlock(deviceID, &rateAddr, controlQueue, rateBlock) == noErr {
            deviceSampleRateListenerBlock = rateBlock
        }

        var formatAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyStreamFormat,
            mScope: kAudioDevicePropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        let formatBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            self?.scheduleRefreshOnControlQueue(forceReconfigure: true)
        }
        if AudioObjectAddPropertyListenerBlock(deviceID, &formatAddr, controlQueue, formatBlock) == noErr {
            deviceStreamFormatListenerBlock = formatBlock
        }

        var aliveAddr = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyDeviceIsAlive,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let aliveBlock: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            self?.scheduleRefreshOnControlQueue(forceReconfigure: true)
        }
        if AudioObjectAddPropertyListenerBlock(deviceID, &aliveAddr, controlQueue, aliveBlock) == noErr {
            deviceAliveListenerBlock = aliveBlock
        }
    }

    private func removeDeviceListenersOnControlQueue() {
        let deviceID = observedDeviceID
        observedDeviceID = AudioDeviceID(kAudioObjectUnknown)
        guard deviceID != AudioDeviceID(kAudioObjectUnknown) else {
            deviceSampleRateListenerBlock = nil
            deviceStreamFormatListenerBlock = nil
            deviceAliveListenerBlock = nil
            return
        }
        if let block = deviceSampleRateListenerBlock {
            var addr = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyNominalSampleRate,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            removeListenerIgnoringBadObject(objectID: deviceID, address: &addr, block: block)
            deviceSampleRateListenerBlock = nil
        }
        if let block = deviceStreamFormatListenerBlock {
            var addr = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyStreamFormat,
                mScope: kAudioDevicePropertyScopeOutput,
                mElement: kAudioObjectPropertyElementMain
            )
            removeListenerIgnoringBadObject(objectID: deviceID, address: &addr, block: block)
            deviceStreamFormatListenerBlock = nil
        }
        if let block = deviceAliveListenerBlock {
            var addr = AudioObjectPropertyAddress(
                mSelector: kAudioDevicePropertyDeviceIsAlive,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            removeListenerIgnoringBadObject(objectID: deviceID, address: &addr, block: block)
            deviceAliveListenerBlock = nil
        }
    }

    private func removeListenerIgnoringBadObject(
        objectID: AudioObjectID,
        address: inout AudioObjectPropertyAddress,
        block: @escaping AudioObjectPropertyListenerBlock
    ) {
        let status = AudioObjectRemovePropertyListenerBlock(objectID, &address, controlQueue, block)
        if status != noErr
            && status != OSStatus(kAudioHardwareBadObjectError)
            && status != OSStatus(kAudioHardwareBadDeviceError) {
            logger.debug("AudioObjectRemovePropertyListenerBlock devolvió \(status, privacy: .public)")
        }
    }

    private func scheduleRefreshOnControlQueue(forceReconfigure: Bool) {
        guard !isShutDown else { return }
        pendingForceReconfigure = pendingForceReconfigure || forceReconfigure
        pendingRefreshWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, !self.isShutDown else { return }
            let forced = self.pendingForceReconfigure
            self.pendingForceReconfigure = false
            self.pendingRefreshWorkItem = nil
            self.refreshTopologyOnControlQueue(forceReconfigure: forced, reason: "evento Core Audio")
        }
        pendingRefreshWorkItem = work
        controlQueue.asyncAfter(deadline: .now() + .milliseconds(150), execute: work)
    }

    private func refreshTopologyOnControlQueue(forceReconfigure: Bool, reason: String) {
        guard !isShutDown else { return }

        let entries = CoreAudioHAL.enumerateOutputDevices()
        let defaultID = CoreAudioHAL.defaultOutputDeviceID()
        let defaultEntry = entries.first(where: { $0.id == defaultID }) ?? entries.first

        let preferredEntry = preferredDeviceUID.flatMap { targetUID in
            entries.first(where: { $0.uid == targetUID })
        }
        let targetEntry = preferredEntry ?? defaultEntry
        let isUsingFallback = (preferredDeviceUID != nil && preferredEntry == nil && targetEntry != nil)

        var descriptors = [AudioOutputDeviceDescriptor(uid: nil, name: CoreAudioHAL.systemDefaultTitle)]
        descriptors.append(contentsOf: entries.map { AudioOutputDeviceDescriptor(uid: $0.uid, name: $0.name) })

        guard let resolved = targetEntry else {
            if isRunning { stopAudioUnitIfNeededOnControlQueue(reason: "sin dispositivos de salida") }
            if isInitialized, let unit = audioUnit {
                AudioUnitUninitialize(unit)
                isInitialized = false
            }
            removeDeviceListenersOnControlQueue()
            currentDeviceID = AudioDeviceID(kAudioObjectUnknown)
            currentDeviceName = nil
            emitStateIfChangedOnControlQueue(AudioOutputState(
                devices: descriptors,
                preferredUID: preferredDeviceUID,
                effectiveSelectedUID: nil,
                activeDeviceName: nil,
                defaultDeviceName: nil,
                isUsingFallback: preferredDeviceUID != nil,
                outputSampleRate: currentOutputSampleRate,
                bufferFrames: currentBufferFrames
            ))
            return
        }

        let targetRate = CoreAudioHAL.nominalSampleRate(for: resolved.id)
        let deviceChanged = (resolved.id != currentDeviceID)
        let rateChanged = abs(targetRate - currentOutputSampleRate) > 1.0
        let needsReconfigure = forceReconfigure || !isInitialized || deviceChanged || rateChanged

        if needsReconfigure {
            let previousDeviceName = latestState.activeDeviceName
            let previousRate = currentOutputSampleRate

            if audioUnit == nil {
                try? setupAudioUnitOnControlQueue()
            }
            configureAudioUnitOnControlQueue(
                device: resolved,
                fallbackEntry: defaultEntry,
                deviceChanged: deviceChanged,
                isFallback: isUsingFallback,
                previousDeviceName: previousDeviceName,
                previousRate: previousRate,
                reason: reason
            )
        }

        let updatedState = AudioOutputState(
            devices: descriptors,
            preferredUID: preferredDeviceUID,
            effectiveSelectedUID: isUsingFallback ? nil : preferredDeviceUID,
            activeDeviceName: resolved.name,
            defaultDeviceName: defaultEntry?.name,
            isUsingFallback: isUsingFallback,
            outputSampleRate: currentOutputSampleRate,
            bufferFrames: currentBufferFrames
        )
        emitStateIfChangedOnControlQueue(updatedState)
    }

    private func configureAudioUnitOnControlQueue(
        device: CoreAudioDeviceEntry,
        fallbackEntry: CoreAudioDeviceEntry?,
        deviceChanged: Bool,
        isFallback: Bool,
        previousDeviceName: String?,
        previousRate: Double,
        reason: String
    ) {
        guard let unit = audioUnit else { return }

        if isRunning {
            stopAudioUnitIfNeededOnControlQueue(reason: "reconfiguración (\(reason))")
        }
        if isInitialized {
            AudioUnitUninitialize(unit)
            isInitialized = false
        }
        removeDeviceListenersOnControlQueue()

        var devID = device.id
        let setDevStatus = AudioUnitSetProperty(
            unit,
            kAudioOutputUnitProperty_CurrentDevice,
            kAudioUnitScope_Global,
            0,
            &devID,
            UInt32(MemoryLayout<AudioDeviceID>.size)
        )
        if setDevStatus != noErr {
            logger.error("Error al fijar CurrentDevice \(device.name, privacy: .public) (OSStatus \(setDevStatus, privacy: .public)).")
            if let fallbackEntry, fallbackEntry.id != device.id {
                recreateAndRecoverDefaultOnControlQueue(reason: "CurrentDevice \(setDevStatus)")
            }
            return
        }

        let actualBufferFrames = CoreAudioHAL.negotiateBufferFrameSize(for: device.id, targetFrames: 128)
        var actualSampleRate = CoreAudioHAL.nominalSampleRate(for: device.id)

        if actualSampleRate <= 0 {
            var hwFormat = AudioStreamBasicDescription()
            var hwSize = UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
            if AudioUnitGetProperty(
                unit,
                kAudioUnitProperty_StreamFormat,
                kAudioUnitScope_Output,
                0,
                &hwFormat,
                &hwSize
            ) == noErr, hwFormat.mSampleRate > 0 {
                actualSampleRate = hwFormat.mSampleRate
            } else {
                actualSampleRate = 48_000.0
            }
        }

        var chosenChannels: UInt32 = 2
        var streamFormat = canonicalFloat32ASBD(sampleRate: actualSampleRate, channels: chosenChannels)
        var fmtStatus = AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_StreamFormat,
            kAudioUnitScope_Input,
            0,
            &streamFormat,
            UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
        )
        if fmtStatus != noErr {
            chosenChannels = 1
            streamFormat = canonicalFloat32ASBD(sampleRate: actualSampleRate, channels: chosenChannels)
            fmtStatus = AudioUnitSetProperty(
                unit,
                kAudioUnitProperty_StreamFormat,
                kAudioUnitScope_Input,
                0,
                &streamFormat,
                UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
            )
        }
        guard fmtStatus == noErr else {
            logger.error("Error al fijar StreamFormat Float32 en \(device.name, privacy: .public) (OSStatus \(fmtStatus, privacy: .public)).")
            recreateAndRecoverDefaultOnControlQueue(reason: "StreamFormat \(fmtStatus)")
            return
        }

        var maxFrames = max(UInt32(4096), actualBufferFrames)
        _ = AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_MaximumFramesPerSlice,
            kAudioUnitScope_Global,
            0,
            &maxFrames,
            UInt32(MemoryLayout<UInt32>.size)
        )

        let initStatus = AudioUnitInitialize(unit)
        guard initStatus == noErr else {
            logger.error("Error en AudioUnitInitialize sobre \(device.name, privacy: .public) (OSStatus \(initStatus, privacy: .public)).")
            recreateAndRecoverDefaultOnControlQueue(reason: "AudioUnitInitialize \(initStatus)")
            return
        }

        isInitialized = true
        currentDeviceID = device.id
        currentDeviceName = device.name
        currentOutputSampleRate = actualSampleRate
        currentBufferFrames = actualBufferFrames
        currentChannelCount = chosenChannels

        renderContext.buffer.withLockUnchecked {
            $0.setOutputFormat(sampleRate: actualSampleRate, bufferFrames: Int(actualBufferFrames))
            if deviceChanged {
                $0.reset()
            }
        }

        installDeviceListenersOnControlQueue(deviceID: device.id)

        if isFallback && previousDeviceName != device.name {
            logger.notice("Dispositivo de salida fijado desconectado; fallback al predeterminado del sistema: \(device.name, privacy: .public).")
        } else if !deviceChanged && abs(actualSampleRate - previousRate) > 1.0 {
            logger.notice("Frecuencia de salida dinámica en \(device.name, privacy: .public): \(Int(previousRate.rounded()), privacy: .public) Hz → \(Int(actualSampleRate.rounded()), privacy: .public) Hz.")
        }
        logger.notice(
            "Salida AUHAL configurada: \(device.name, privacy: .public) (\(Int(actualSampleRate.rounded()), privacy: .public) Hz, \(chosenChannels, privacy: .public) ch, búfer \(actualBufferFrames, privacy: .public) muestras; motivo: \(reason, privacy: .public))."
        )

        if shouldRunOnControlQueue {
            startAudioUnitIfNeededOnControlQueue(reason: "tras reconfiguración")
        }
    }

    private func recreateAndRecoverDefaultOnControlQueue(reason: String) {
        removeDeviceListenersOnControlQueue()
        teardownAudioUnitOnControlQueue()
        currentDeviceID = AudioDeviceID(kAudioObjectUnknown)
        currentDeviceName = nil

        do {
            try setupAudioUnitOnControlQueue()
        } catch {
            logger.error("No se pudo reconstruir AUHAL (\(reason, privacy: .public)): \(error.localizedDescription, privacy: .public)")
            return
        }

        let entries = CoreAudioHAL.enumerateOutputDevices()
        let defaultID = CoreAudioHAL.defaultOutputDeviceID()
        guard let fallback = entries.first(where: { $0.id == defaultID }) ?? entries.first,
              let unit = audioUnit else {
            return
        }

        var devID = fallback.id
        guard AudioUnitSetProperty(
            unit,
            kAudioOutputUnitProperty_CurrentDevice,
            kAudioUnitScope_Global,
            0,
            &devID,
            UInt32(MemoryLayout<AudioDeviceID>.size)
        ) == noErr else { return }

        let frames = CoreAudioHAL.negotiateBufferFrameSize(for: fallback.id, targetFrames: 128)
        let rate = CoreAudioHAL.nominalSampleRate(for: fallback.id)
        var asbd = canonicalFloat32ASBD(sampleRate: rate, channels: 2)
        var ch: UInt32 = 2
        if AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_StreamFormat,
            kAudioUnitScope_Input,
            0,
            &asbd,
            UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
        ) != noErr {
            ch = 1
            asbd = canonicalFloat32ASBD(sampleRate: rate, channels: ch)
            guard AudioUnitSetProperty(
                unit,
                kAudioUnitProperty_StreamFormat,
                kAudioUnitScope_Input,
                0,
                &asbd,
                UInt32(MemoryLayout<AudioStreamBasicDescription>.size)
            ) == noErr else { return }
        }
        var maxFrames = max(UInt32(4096), frames)
        _ = AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_MaximumFramesPerSlice,
            kAudioUnitScope_Global,
            0,
            &maxFrames,
            UInt32(MemoryLayout<UInt32>.size)
        )
        guard AudioUnitInitialize(unit) == noErr else { return }

        isInitialized = true
        currentDeviceID = fallback.id
        currentDeviceName = fallback.name
        currentOutputSampleRate = rate
        currentBufferFrames = frames
        currentChannelCount = ch
        renderContext.buffer.withLockUnchecked {
            $0.setOutputFormat(sampleRate: rate, bufferFrames: Int(frames))
            $0.reset()
        }
        installDeviceListenersOnControlQueue(deviceID: fallback.id)
        if shouldRunOnControlQueue {
            applyEffectiveGainOnControlQueue()
            if AudioOutputUnitStart(unit) == noErr {
                isRunning = true
            }
        }
    }

    private func canonicalFloat32ASBD(sampleRate: Double, channels: UInt32) -> AudioStreamBasicDescription {
        let bytesPerSample = UInt32(MemoryLayout<Float>.size)
        return AudioStreamBasicDescription(
            mSampleRate: sampleRate,
            mFormatID: kAudioFormatLinearPCM,
            mFormatFlags: kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved,
            mBytesPerPacket: bytesPerSample,
            mFramesPerPacket: 1,
            mBytesPerFrame: bytesPerSample,
            mChannelsPerFrame: channels,
            mBitsPerChannel: bytesPerSample * 8,
            mReserved: 0
        )
    }

    private func emitStateIfChangedOnControlQueue(_ state: AudioOutputState) {
        guard state != latestState else { return }
        latestState = state
        guard let handler = onOutputStateChanged else { return }
        DispatchQueue.main.async {
            handler(state)
        }
    }
}
