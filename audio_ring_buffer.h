#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <vector>

enum class AudioOutputSampleFormat {
    Float32 = 0,
    Int16,
    Int24Packed,
    Int24In32,
    Int32,
};

struct AudioInputFormat {
    uint32_t sampleRate = 48000;
    uint16_t channels = 2;
    uint16_t bitsPerSample = 16;
    bool isFloat = false;
};

struct AudioTelemetrySnapshot {
    uint64_t underrunBreaks = 0;
    uint64_t silenceInsertedMs = 0;
    uint64_t inputDiscontinuities = 0;
    uint64_t overruns = 0;
    uint32_t lastBlockDurationMs = 0;
    uint32_t clockAdjustMode = 1;
    uint32_t effectiveRateHz = 48000;
    uint32_t bufferFullnessPercent = 0;
    uint32_t inputSampleRate = 48000;
    uint16_t inputChannels = 2;
    uint16_t inputBitsPerSample = 16;
    uint64_t renderedFrames = 0;
};

class AudioRingBuffer {
public:
    static constexpr size_t kCapacityFrames = 9600;  // 200 ms @ 48 kHz
    static constexpr double kGainRampSeconds = 0.010;

    AudioRingBuffer();
    ~AudioRingBuffer() = default;

    AudioRingBuffer(const AudioRingBuffer&) = delete;
    AudioRingBuffer& operator=(const AudioRingBuffer&) = delete;

    void Reset(bool resetTelemetry = false);
    void ResetTelemetry();
    void SetInputFormat(uint32_t sampleRate, uint16_t channels, uint16_t bitsPerSample, bool isFloat);
    void SetOutputFormat(uint32_t sampleRate, uint32_t periodFrames);
    void SetTargetGain(float linearGain);

    void PushPcm(const uint8_t* data, size_t byteCount, const AudioInputFormat& fmt, bool isDiscontinuity);
    bool RenderStereoFloat(float* outInterleavedStereo, uint32_t framesRequested);

    AudioTelemetrySnapshot GetTelemetry() const;

private:
    void RecomputeGainStepLocked();
    void ResetTelemetryLocked();

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::vector<float> samples_;
    size_t readFrame_ = 0;
    size_t writeFrame_ = 0;
    size_t count_ = 0;
    bool playing_ = false;
    bool hasStartedPlayback_ = false;
    double fraction_ = 0.0;

    AudioInputFormat inputFormat_{};
    uint32_t outputSampleRate_ = 48000;
    uint32_t outputPeriodFrames_ = 480;
    uint32_t effectiveRateHz_ = 48000;

    float currentGain_ = 0.0f;
    float targetGain_ = 1.0f;
    float gainStepPerFrame_ = 0.0f;

    uint64_t underrunBreaks_ = 0;
    uint64_t silenceFrames_ = 0;
    uint64_t inputDiscontinuities_ = 0;
    uint64_t overruns_ = 0;
    uint32_t lastBlockDurationMs_ = 0;
    uint64_t renderedFrames_ = 0;
};

void PackStereoFloatToOutput(const float* srcStereo,
                             uint32_t frames,
                             uint8_t* dstBytes,
                             uint16_t dstChannels,
                             AudioOutputSampleFormat format);
