#include "audio_ring_buffer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace {

float DecodeSample(const uint8_t* ptr, uint16_t bitsPerSample, bool isFloat) {
    if (isFloat && bitsPerSample == 32) {
        float v = 0.0f;
        std::memcpy(&v, ptr, sizeof(v));
        if (!std::isfinite(v)) {
            return 0.0f;
        }
        return std::clamp(v, -1.0f, 1.0f);
    }
    if (!isFloat && bitsPerSample == 16) {
        int16_t v = 0;
        std::memcpy(&v, ptr, sizeof(v));
        return static_cast<float>(v) / 32768.0f;
    }
    if (!isFloat && bitsPerSample == 24) {
        const uint32_t low = static_cast<uint32_t>(ptr[0]);
        const uint32_t mid = static_cast<uint32_t>(ptr[1]) << 8;
        const int32_t high = static_cast<int32_t>(static_cast<int8_t>(ptr[2])) << 16;
        const int32_t v = static_cast<int32_t>(low | mid) | high;
        return static_cast<float>(v) / 8388608.0f;
    }
    if (!isFloat && bitsPerSample == 32) {
        int32_t v = 0;
        std::memcpy(&v, ptr, sizeof(v));
        return static_cast<float>(static_cast<double>(v) / 2147483648.0);
    }
    return 0.0f;
}

void WriteSample(uint8_t* dst, float sample, AudioOutputSampleFormat format) {
    const float clamped = std::clamp(sample, -1.0f, 1.0f);
    switch (format) {
    case AudioOutputSampleFormat::Float32: {
        std::memcpy(dst, &clamped, sizeof(clamped));
        break;
    }
    case AudioOutputSampleFormat::Int16: {
        const long q = std::lround(static_cast<double>(clamped) * 32767.0);
        const int16_t v = static_cast<int16_t>(std::clamp(q, -32768L, 32767L));
        std::memcpy(dst, &v, sizeof(v));
        break;
    }
    case AudioOutputSampleFormat::Int24Packed: {
        const int64_t q = std::clamp<int64_t>(
            std::llround(static_cast<double>(clamped) * 8388607.0),
            -8388608LL,
            8388607LL);
        const uint32_t u = static_cast<uint32_t>(static_cast<int32_t>(q));
        dst[0] = static_cast<uint8_t>(u & 0xFFu);
        dst[1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
        dst[2] = static_cast<uint8_t>((u >> 16) & 0xFFu);
        break;
    }
    case AudioOutputSampleFormat::Int24In32: {
        const int64_t q = std::clamp<int64_t>(
            std::llround(static_cast<double>(clamped) * 8388607.0),
            -8388608LL,
            8388607LL);
        const int32_t shifted = static_cast<int32_t>(static_cast<uint32_t>(static_cast<int32_t>(q)) << 8);
        std::memcpy(dst, &shifted, sizeof(shifted));
        break;
    }
    case AudioOutputSampleFormat::Int32: {
        const int64_t q = std::clamp<int64_t>(
            std::llround(static_cast<double>(clamped) * 2147483647.0),
            static_cast<int64_t>((std::numeric_limits<int32_t>::min)()),
            static_cast<int64_t>((std::numeric_limits<int32_t>::max)()));
        const int32_t v = static_cast<int32_t>(q);
        std::memcpy(dst, &v, sizeof(v));
        break;
    }
    }
}

size_t BytesPerOutputSample(AudioOutputSampleFormat format) {
    switch (format) {
    case AudioOutputSampleFormat::Float32:
        return 4;
    case AudioOutputSampleFormat::Int16:
        return 2;
    case AudioOutputSampleFormat::Int24Packed:
        return 3;
    case AudioOutputSampleFormat::Int24In32:
    case AudioOutputSampleFormat::Int32:
        return 4;
    }
    return 4;
}

}  // namespace

AudioRingBuffer::AudioRingBuffer()
    : samples_(kCapacityFrames * 2, 0.0f) {
    RecomputeGainStepLocked();
}

void AudioRingBuffer::Reset(bool resetTelemetry) {
    AcquireSRWLockExclusive(&lock_);
    readFrame_ = 0;
    writeFrame_ = 0;
    count_ = 0;
    playing_ = false;
    hasStartedPlayback_ = false;
    fraction_ = 0.0;
    currentGain_ = 0.0f;
    effectiveRateHz_ = inputFormat_.sampleRate;
    RecomputeGainStepLocked();
    if (resetTelemetry) {
        ResetTelemetryLocked();
    }
    ReleaseSRWLockExclusive(&lock_);
}

void AudioRingBuffer::ResetTelemetry() {
    AcquireSRWLockExclusive(&lock_);
    ResetTelemetryLocked();
    hasStartedPlayback_ = playing_;
    ReleaseSRWLockExclusive(&lock_);
}

void AudioRingBuffer::ResetTelemetryLocked() {
    underrunBreaks_ = 0;
    silenceFrames_ = 0;
    inputDiscontinuities_ = 0;
    overruns_ = 0;
    lastBlockDurationMs_ = 0;
    renderedFrames_ = 0;
}

void AudioRingBuffer::SetInputFormat(uint32_t sampleRate, uint16_t channels, uint16_t bitsPerSample, bool isFloat) {
    if (sampleRate < 8000 || sampleRate > 192000 || channels == 0 || channels > 8) {
        return;
    }
    if (bitsPerSample != 16 && bitsPerSample != 24 && bitsPerSample != 32) {
        return;
    }
    AcquireSRWLockExclusive(&lock_);
    inputFormat_.sampleRate = sampleRate;
    inputFormat_.channels = channels;
    inputFormat_.bitsPerSample = bitsPerSample;
    inputFormat_.isFloat = isFloat;
    effectiveRateHz_ = sampleRate;
    ReleaseSRWLockExclusive(&lock_);
}

void AudioRingBuffer::SetOutputFormat(uint32_t sampleRate, uint32_t periodFrames) {
    AcquireSRWLockExclusive(&lock_);
    outputSampleRate_ = (std::max)(8000u, sampleRate);
    outputPeriodFrames_ = (std::max)(16u, periodFrames);
    RecomputeGainStepLocked();
    ReleaseSRWLockExclusive(&lock_);
}

void AudioRingBuffer::SetTargetGain(float linearGain) {
    const float clamped = std::clamp(linearGain, 0.0f, 1.0f);
    AcquireSRWLockExclusive(&lock_);
    targetGain_ = clamped;
    RecomputeGainStepLocked();
    ReleaseSRWLockExclusive(&lock_);
}

void AudioRingBuffer::RecomputeGainStepLocked() {
    const double safeOutRate = static_cast<double>((std::max)(8000u, outputSampleRate_));
    const long rampFrames = (std::max)(1L, std::lround(safeOutRate * kGainRampSeconds));
    gainStepPerFrame_ = (targetGain_ - currentGain_) / static_cast<float>(rampFrames);
}

void AudioRingBuffer::PushPcm(const uint8_t* data,
                              size_t byteCount,
                              const AudioInputFormat& fmt,
                              bool isDiscontinuity) {
    if (!data || fmt.sampleRate < 8000 || fmt.sampleRate > 192000 || fmt.channels == 0 || fmt.channels > 8) {
        return;
    }
    if (fmt.bitsPerSample != 16 && fmt.bitsPerSample != 24 && fmt.bitsPerSample != 32) {
        return;
    }
    const size_t bytesPerSample = fmt.bitsPerSample / 8u;
    const size_t frameStride = static_cast<size_t>(fmt.channels) * bytesPerSample;
    if (frameStride == 0 || byteCount < frameStride) {
        return;
    }
    const size_t totalFrames = byteCount / frameStride;
    const uint32_t blockMs = static_cast<uint32_t>(
        std::lround(static_cast<double>(totalFrames) * 1000.0 / static_cast<double>(fmt.sampleRate)));

    size_t startFrame = 0;
    size_t framesToWrite = totalFrames;
    if (framesToWrite > kCapacityFrames) {
        startFrame = framesToWrite - kCapacityFrames;
        framesToWrite = kCapacityFrames;
    }

    AcquireSRWLockExclusive(&lock_);
    inputFormat_ = fmt;
    lastBlockDurationMs_ = blockMs;
    if (isDiscontinuity) {
        ++inputDiscontinuities_;
    }

    if (totalFrames > kCapacityFrames) {
        readFrame_ = 0;
        writeFrame_ = 0;
        count_ = 0;
        ++overruns_;
    } else if (count_ + framesToWrite > kCapacityFrames) {
        const size_t discarded = count_ + framesToWrite - kCapacityFrames;
        readFrame_ = (readFrame_ + discarded) % kCapacityFrames;
        count_ -= discarded;
        ++overruns_;
    }

    for (size_t i = 0; i < framesToWrite; ++i) {
        const uint8_t* framePtr = data + (startFrame + i) * frameStride;
        const float left = DecodeSample(framePtr, fmt.bitsPerSample, fmt.isFloat);
        const float right = (fmt.channels >= 2)
            ? DecodeSample(framePtr + bytesPerSample, fmt.bitsPerSample, fmt.isFloat)
            : left;
        samples_[writeFrame_ * 2] = left;
        samples_[writeFrame_ * 2 + 1] = right;
        writeFrame_ = (writeFrame_ + 1) % kCapacityFrames;
    }
    count_ += framesToWrite;
    ReleaseSRWLockExclusive(&lock_);
}

bool AudioRingBuffer::RenderStereoFloat(float* outInterleavedStereo, uint32_t framesRequested) {
    if (!outInterleavedStereo || framesRequested == 0) {
        return false;
    }

    AcquireSRWLockExclusive(&lock_);
    const double inputRate = static_cast<double>((std::max)(8000u, inputFormat_.sampleRate));
    const double outputRate = static_cast<double>((std::max)(8000u, outputSampleRate_));
    const double baseRate = inputRate / outputRate;

    const size_t nominalFill = static_cast<size_t>(std::lround(0.040 * inputRate));
    const size_t minRequiredFill = static_cast<size_t>(
        std::ceil(static_cast<double>((std::max)(outputPeriodFrames_, framesRequested)) * baseRate)) * 2u;
    const size_t targetFill = std::clamp((std::max)(nominalFill, minRequiredFill), size_t{512}, kCapacityFrames / 2u);

    if (!playing_) {
        if (count_ >= targetFill) {
            playing_ = true;
            hasStartedPlayback_ = true;
            currentGain_ = 0.0f;
            RecomputeGainStepLocked();
        } else {
            if (hasStartedPlayback_) {
                silenceFrames_ += framesRequested;
            }
            ReleaseSRWLockExclusive(&lock_);
            return false;
        }
    }

    // Smoothly compensate crystal clock drift between capture device and DAC.
    const double deviation = static_cast<double>(static_cast<ptrdiff_t>(count_) - static_cast<ptrdiff_t>(targetFill))
        / static_cast<double>(targetFill);
    const double rate = baseRate * (1.0 + std::clamp(deviation * 0.015, -0.006, 0.006));
    effectiveRateHz_ = static_cast<uint32_t>(std::lround(inputRate * (rate / baseRate)));

    const size_t needed = static_cast<size_t>(std::ceil(fraction_ + static_cast<double>(framesRequested) * rate)) + 2u;
    if (count_ <= needed) {
        ++underrunBreaks_;
        silenceFrames_ += framesRequested;
        playing_ = false;
        fraction_ = 0.0;
        currentGain_ = 0.0f;
        RecomputeGainStepLocked();
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    for (uint32_t i = 0; i < framesRequested; ++i) {
        const size_t next = (readFrame_ + 1) % kCapacityFrames;
        const float mix = static_cast<float>(fraction_);
        const float l0 = samples_[readFrame_ * 2];
        const float r0 = samples_[readFrame_ * 2 + 1];
        const float l1 = samples_[next * 2];
        const float r1 = samples_[next * 2 + 1];
        const float interpL = l0 + (l1 - l0) * mix;
        const float interpR = r0 + (r1 - r0) * mix;

        if (currentGain_ != targetGain_) {
            const float nextGain = currentGain_ + gainStepPerFrame_;
            if ((gainStepPerFrame_ >= 0.0f && nextGain >= targetGain_)
                || (gainStepPerFrame_ <= 0.0f && nextGain <= targetGain_)) {
                currentGain_ = targetGain_;
                gainStepPerFrame_ = 0.0f;
            } else {
                currentGain_ = nextGain;
            }
        }

        outInterleavedStereo[i * 2] = interpL * currentGain_;
        outInterleavedStereo[i * 2 + 1] = interpR * currentGain_;

        fraction_ += rate;
        const size_t consumed = static_cast<size_t>(fraction_);
        fraction_ -= static_cast<double>(consumed);
        readFrame_ = (readFrame_ + consumed) % kCapacityFrames;
        count_ = (consumed <= count_) ? (count_ - consumed) : 0;
    }

    renderedFrames_ += framesRequested;
    ReleaseSRWLockExclusive(&lock_);
    return true;
}

AudioTelemetrySnapshot AudioRingBuffer::GetTelemetry() const {
    AudioTelemetrySnapshot snap{};
    AcquireSRWLockShared(&lock_);
    snap.underrunBreaks = underrunBreaks_;
    snap.silenceInsertedMs = outputSampleRate_ > 0 ? (silenceFrames_ * 1000ULL) / outputSampleRate_ : 0ULL;
    snap.inputDiscontinuities = inputDiscontinuities_;
    snap.overruns = overruns_;
    snap.lastBlockDurationMs = lastBlockDurationMs_;
    snap.clockAdjustMode = 1;
    snap.effectiveRateHz = effectiveRateHz_;
    snap.bufferFullnessPercent = static_cast<uint32_t>((count_ * 100ULL) / kCapacityFrames);
    snap.inputSampleRate = inputFormat_.sampleRate;
    snap.inputChannels = inputFormat_.channels;
    snap.inputBitsPerSample = inputFormat_.bitsPerSample;
    snap.renderedFrames = renderedFrames_;
    ReleaseSRWLockShared(&lock_);
    return snap;
}

void PackStereoFloatToOutput(const float* srcStereo,
                             uint32_t frames,
                             uint8_t* dstBytes,
                             uint16_t dstChannels,
                             AudioOutputSampleFormat format) {
    if (!srcStereo || !dstBytes || frames == 0 || dstChannels == 0) {
        return;
    }
    const size_t sampleBytes = BytesPerOutputSample(format);
    const size_t frameBytes = static_cast<size_t>(dstChannels) * sampleBytes;

    for (uint32_t i = 0; i < frames; ++i) {
        const float left = srcStereo[i * 2];
        const float right = srcStereo[i * 2 + 1];
        uint8_t* frameDst = dstBytes + static_cast<size_t>(i) * frameBytes;

        if (dstChannels == 1) {
            WriteSample(frameDst, (left + right) * 0.5f, format);
        } else {
            WriteSample(frameDst, left, format);
            WriteSample(frameDst + sampleBytes, right, format);
            if (dstChannels > 2) {
                std::memset(frameDst + sampleBytes * 2, 0, static_cast<size_t>(dstChannels - 2) * sampleBytes);
            }
        }
    }
}
