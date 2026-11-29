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
    var rendered: UInt64 = 0
    var underruns = 0
    var overruns = 0

    mutating func append(_ packet: UnsafeRawBufferPointer) {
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
    }

    mutating func render(_ frames: Int, buffers: UnsafeMutableAudioBufferListPointer) -> Bool {
        if !playing && count >= Self.startupFrames { playing = true }
        // The HDMI clock and output device clock can run at slightly
        // different rates. Keep the fill near the startup level.
        let deviation = Double(count - Self.startupFrames) / Double(Self.startupFrames)
        let rate = 1 + min(0.006, max(-0.006, deviation * 0.015))
        if playing && count <= Int(fraction + Double(frames) * rate) {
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
        self.volume = volume
        mixer.outputVolume = signalActive ? volume : 0
    }

    @MainActor
    func setSignalActive(_ active: Bool) {
        signalActive = active
        mixer.outputVolume = active ? volume : 0
    }

    func readPackets(from input: FileHandle) throws {
        let fd = input.fileDescriptor
        let packet = UnsafeMutableRawPointer.allocate(byteCount: Self.bytesPerPacket, alignment: 16)
        defer { packet.deallocate() }
        var offset = 0
        while true {
            let count = Darwin.read(fd, packet.advanced(by: offset), Self.bytesPerPacket - offset)
            if count == 0 { return }
            if count < 0 {
                if errno == EINTR { continue }
                throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
            }
            offset += count
            if offset == Self.bytesPerPacket {
                autoreleasepool {
                    buffer.withLockUnchecked {
                        $0.append(UnsafeRawBufferPointer(start: packet, count: Self.bytesPerPacket))
                    }
                    reportProgress()
                }
                offset = 0
            }
        }
    }

    private func reportProgress() {
        packets += 1
        if packets.isMultiple(of: 1_000) {
            let (frames, underruns, overruns) = buffer.withLock {
                ($0.rendered, $0.underruns, $0.overruns)
            }
            Logger(subsystem: "com.techgallo.recapture.viewer", category: "audio")
                .notice("PCM reproducido: \(frames, privacy: .public) muestras por canal; vaciados: \(underruns, privacy: .public); desbordamientos: \(overruns, privacy: .public)")
        }
    }
}
