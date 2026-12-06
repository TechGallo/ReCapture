#pragma once

// Clean-room / MIT WinUSB protocol and inline BT.656 YUY2/PCM demuxer for Elgato HD60 S.
// Derived from macos/HD60SStream.cpp and macos/vendor/hd60s-arm64
// (Copyright (c) 2026 adam8113, MIT License).

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "hd60s_device.h"

enum class HD60SControlPolicy {
    Bringup = 0,
    Runtime = 1,
};

struct HD60SColdInitLine {
    bool isRet = false;
    bool isIn = false;
    bool isStandardUsbRequest = false;
    uint8_t bRequest = 0;
    uint16_t wValue = 0;
    uint16_t wIndex = 0;
    uint16_t length = 0;
    uint8_t payload[72]{};
};

struct HD60SReplayStats {
    int executedOps = 0;
    int outOps = 0;
    int inOps = 0;
    int skippedStandardOps = 0;
    int blockedOps = 0;
    int failedOps = 0;
};

struct HD60SCodecAudit {
    uint8_t chipId = 0;
    uint8_t reg04 = 0;
    uint8_t reg07 = 0;
    uint8_t reg0E = 0;
    uint8_t reg0F = 0;
    uint8_t reg10 = 0;
    uint8_t reg11 = 0;
    HD60SAudioInput appliedInput = HD60SAudioInput::Hdmi;
    bool analogSupported = false;
    bool verified = false;
};

class IHD60SControlTransport {
public:
    virtual ~IHD60SControlTransport() = default;

    virtual bool ControlTransfer(HD60SControlPolicy policy,
                                 uint8_t bRequest,
                                 uint16_t wValue,
                                 uint16_t wIndex,
                                 uint8_t* data,
                                 uint16_t len,
                                 bool isIn,
                                 uint32_t timeoutMs,
                                 bool* outDeviceMissing) = 0;
    virtual void SleepMs(uint32_t ms) = 0;
    virtual bool ShouldStop() const = 0;
};

// Hard-blocks Flash/EEPROM writes (0xA0, 0x50A0..0x50AF) and Gen 2 MST3367/TX accesses (0x509C/0x5098).
bool IsHD60SControlTransferAllowed(uint16_t productId,
                                   HD60SControlPolicy policy,
                                   uint8_t bRequest,
                                   uint16_t wValue,
                                   uint16_t wIndex,
                                   const uint8_t* data,
                                   uint16_t len,
                                   bool isIn);

bool ParseColdInitReplayLine(const char* line, size_t lineLen, HD60SColdInitLine& outParsed);

bool ReplayColdInitBuffer(uint16_t productId,
                          IHD60SControlTransport& transport,
                          const char* textData,
                          size_t textLen,
                          int maxVendorOps,
                          HD60SReplayStats& outStats);

bool ExecuteHD60SGen1Bringup(uint16_t productId,
                             IHD60SControlTransport& transport,
                             const char* coldInitData,
                             size_t coldInitLen,
                             int maxVendorOps,
                             HD60SReplayStats* outStats = nullptr);

bool ExecuteHD60SGen2Wake(uint16_t productId, IHD60SControlTransport& transport);

bool PollGen1HdmiState(uint16_t productId,
                       IHD60SControlTransport& transport,
                       bool& outLocked,
                       uint8_t& outAspectCode,
                       bool& outDeviceMissing);

bool ApplyCS42L51AudioInput(uint16_t productId,
                            IHD60SControlTransport& transport,
                            HD60SAudioInput desiredInput,
                            HD60SCodecAudit& outAudit);

class HD60SAudioRateEstimator {
public:
    void Reset();
    uint32_t ObserveFrames(size_t frames, double nowSeconds);
    uint32_t CurrentSampleRateHz() const { return currentRateHz_; }
    static uint32_t QuantizeSampleRate(double rawRateHz);

private:
    uint32_t currentRateHz_ = 48000;
    bool rateLocked_ = false;
    double windowStartSec_ = 0.0;
    size_t windowFrames_ = 0;
    uint32_t candidateRateHz_ = 0;
    int candidateStreak_ = 0;
};

class HD60SStreamDemuxer {
public:
    static constexpr size_t kAudioChunkBytes = (48000 / 100) * 4;  // 1920 B = 10 ms stereo s16le @ 48 kHz
    static constexpr size_t kResidualCapacity = 32768;

    using VideoFrameCallback = std::function<void(const uint8_t* yuy2Data,
                                                  size_t byteCount,
                                                  int width,
                                                  int height,
                                                  int stride,
                                                  int aspectNum,
                                                  int aspectDen,
                                                  int64_t frameTime100ns,
                                                  int64_t receiveQpc)>;
    using AudioPcmCallback = std::function<void(const uint8_t* pcmBytes,
                                                size_t byteCount,
                                                uint32_t sampleRateHz,
                                                bool isDiscontinuity)>;
    using FormatChangedCallback = std::function<void(int width,
                                                     int height,
                                                     double nominalFps,
                                                     int aspectNum,
                                                     int aspectDen,
                                                     bool resolutionChanged)>;
    using ClockNowCallback = std::function<int64_t()>;

    HD60SStreamDemuxer();

    void SetCallbacks(VideoFrameCallback onVideo,
                      AudioPcmCallback onAudio,
                      FormatChangedCallback onFormat = {},
                      ClockNowCallback nowQpc = {});
    void Reset();
    void SetAviAspectCode(uint8_t code);

    void ProcessBytes(const uint8_t* data, size_t len);

    int CurrentWidth() const { return static_cast<int>(currentWidth_); }
    int CurrentHeight() const { return static_cast<int>(currentHeight_); }
    double ReportedFps() const { return reportedFps_; }
    uint32_t AudioSampleRateHz() const { return audioRateEstimator_.CurrentSampleRateHz(); }
    int64_t LastValidFrameQpc() const { return lastValidFrameQpc_; }

    static double QuantizeHdmiFrameRate(double rawFps);

private:
    enum class ParseState {
        Sync,
        ProbeWidth,
        Mark,
        Video,
    };

    int64_t QueryNowQpc() const;
    double QpcToSeconds(int64_t qpc) const;
    void ResolveAspectRatio(int& outNum, int& outDen) const;
    void NotifyFormatChanged(bool resolutionChanged);
    void UpdateFrameRateEstimate(int64_t nowQpc);
    void AbortCurrentFrame();
    void BeginFrame();
    void FinishFrameOnBlanking();
    void PutLine(const uint8_t* linePtr, bool blanking);
    void PutAudio(const uint8_t* eightBytes);
    int ValidateFullMarker(const uint8_t* buf,
                           size_t pos,
                           size_t have,
                           size_t* outEnd,
                           bool* outBlanking,
                           bool emitAudio);
    size_t ParseBuffer(const uint8_t* buf, size_t have);

    VideoFrameCallback onVideo_;
    AudioPcmCallback onAudio_;
    FormatChangedCallback onFormat_;
    ClockNowCallback nowQpc_;
    int64_t qpcFreq_ = 10000000;

    ParseState state_ = ParseState::Sync;
    bool pendingBlank_ = false;
    int activeRun_ = 0;
    bool droppingFrame_ = false;
    bool writingFrame_ = false;

    size_t currentWidth_ = 1920;
    size_t currentHeight_ = 1080;
    size_t currentLineBytes_ = 1920 * 2;
    size_t allocWidth_ = 1920;
    size_t allocHeight_ = 1080;
    std::vector<uint8_t> frameBuf_;

    int lineMismatchCount_ = 0;
    size_t probeLineBytes_ = 0;
    int probeLineStreak_ = 0;
    bool awaitingHeightLock_ = false;
    size_t heightCand_ = 0;
    int heightCandStreak_ = 0;
    uint8_t aviAspectCode_ = 0;

    int64_t fpsWindowStartQpc_ = 0;
    int fpsWindowFrames_ = 0;
    double reportedFps_ = 60.0;
    double fpsCand_ = 0.0;
    int fpsCandStreak_ = 0;
    int64_t lastValidFrameQpc_ = 0;

    uint8_t audioBuf_[kAudioChunkBytes]{};
    size_t audioGot_ = 0;
    bool firstAudioChunk_ = true;
    HD60SAudioRateEstimator audioRateEstimator_;

    uint8_t residual_[kResidualCapacity]{};
    size_t residualLen_ = 0;
};
