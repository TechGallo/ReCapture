import AVFoundation
import Darwin
import OSLog
import os

private struct AudioBuffer {
    static let capacity = 7_680
    static let startupFrames = 2_880

    var samples = [Float](repeating: 0, count: capacity * 2)
    var readFrame = 0
    var writeFrame = 0
    var count = 0
    var playing = false
    var fraction = 0.0
    var inputSampleRate: Double = 48_000.0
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
        rateLocked = false
        rateWindowStart = 0
        rateWindowFrames = 0
        rateCandidate = 0
        rateCandidateStreak = 0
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
        let targetFill = max(512, min(Self.capacity / 2, Int((0.060 * inputSampleRate).rounded())))
        if !playing && ((rateLocked && count >= targetFill) || count >= max(targetFill * 2, Self.startupFrames)) {
            playing = true
        }
        // The HDMI clock and output device clock can run at slightly
        // different rates. Keep the fill near the target fill level.
        let baseRate = inputSampleRate / 48_000.0
        let deviation = Double(count - targetFill) / Double(targetFill)
        let rate = baseRate * (1.0 + min(0.006, max(-0.006, deviation * 0.015)))
        let needed = Int(ceil(fraction + Double(frames) * rate)) + 1
        if playing && count <= needed {
            underruns += 1
            playing = false
            fraction = 0
        }
        guard playing, buffers.count == 2,
              let left = buffers[0].mData?.assumingMemoryBound(to: Float.self),
              let right = buffers[1].mData?.assumingMemoryBound(to: Float.self) else { return false }

        for index in 0..<frames {
            let next = (readFrame + 1) % Self.capacity
            let mix = Float(fraction)
            let leftSample = samples[readFrame * 2]
            let rightSample = samples[readFrame * 2 + 1]
            left[index] = leftSample + (samples[next * 2] - leftSample) * mix
            right[index] = rightSample + (samples[next * 2 + 1] - rightSample) * mix
            fraction += rate
            let consumed = Int(fraction)
            fraction -= Double(consumed)
            readFrame = (readFrame + consumed) % Self.capacity
            count -= consumed
        }
        rendered += UInt64(frames)
        return true
    }
}

final class AudioPlayback: @unchecked Sendable {
    static let bytesPerPacket = 480 * 2 * MemoryLayout<Int16>.size

    private let engine = AVAudioEngine()
    private let mixer = AVAudioMixerNode()
    private let buffer = OSAllocatedUnfairLock(initialState: AudioBuffer())
    private var packets = 0
    @MainActor private var volume: Float = 1
    @MainActor private var muted = false
    @MainActor private var signalActive = false

    init() throws {
        let format = AVAudioFormat(standardFormatWithSampleRate: 48_000, channels: 2)!
        let source = AVAudioSourceNode(format: format) { [buffer] silence, _, frameCount, list in
            let buffers = UnsafeMutableAudioBufferListPointer(list)
            let rendered = buffer.withLockIfAvailable {
                $0.render(Int(frameCount), buffers: buffers)
            } ?? false
            silence.pointee = ObjCBool(!rendered)
            if !rendered {
                for channel in buffers {
                    if let data = channel.mData { memset(data, 0, Int(channel.mDataByteSize)) }
                }
            }
            return noErr
        }
        engine.attach(source)
        engine.attach(mixer)
        mixer.outputVolume = 0
        engine.connect(source, to: mixer, format: format)
        engine.connect(mixer, to: engine.mainMixerNode, format: format)
        try engine.start()
    }

    deinit { engine.stop() }

    @MainActor
    func setVolume(_ volume: Float) {
        self.volume = min(1, max(0, volume))
        applyEffectiveGain()
    }

    @MainActor
    func setMuted(_ muted: Bool) {
        self.muted = muted
        applyEffectiveGain()
    }

    @MainActor
    func setSignalActive(_ active: Bool) {
        signalActive = active
        applyEffectiveGain()
        if !active {
            resetBuffer()
        }
    }

    @MainActor
    private func applyEffectiveGain() {
        mixer.outputVolume = (signalActive && !muted) ? volume : 0
    }

    func resetBuffer() {
        buffer.withLockUnchecked { $0.reset() }
    }

    func enqueuePCM(_ bytes: UnsafeRawPointer, count: Int) {
        autoreleasepool {
            let now = Double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) * 1e-9
            let adoptedRate = buffer.withLockUnchecked {
                $0.append(UnsafeRawBufferPointer(start: bytes, count: count), receivedAt: now)
            }
            if let adoptedRate {
                Logger(subsystem: "com.techgallo.recapture.viewer", category: "audio")
                    .notice("Frecuencia PCM de entrada: \(Int(adoptedRate.rounded()), privacy: .public) Hz")
            }
            reportProgress()
        }
    }

    private func reportProgress() {
        packets += 1
        if packets.isMultiple(of: 1_000) {
            let (frames, underruns, overruns, inputRate) = buffer.withLock {
                ($0.rendered, $0.underruns, $0.overruns, Int($0.inputSampleRate.rounded()))
            }
            Logger(subsystem: "com.techgallo.recapture.viewer", category: "audio")
                .notice("PCM reproducido: \(frames, privacy: .public) muestras por canal (\(inputRate, privacy: .public) Hz); vaciados: \(underruns, privacy: .public); desbordamientos: \(overruns, privacy: .public)")
        }
    }
}
