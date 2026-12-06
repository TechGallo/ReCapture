#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "audio_output_contract.h"
#include "audio_ring_buffer.h"

struct WasapiEngineStatus {
    std::wstring deviceName;
    std::wstring deviceId;
    bool initialized = false;
    bool running = false;
    bool usingFallback = false;
    bool exclusiveRequested = false;
    bool exclusiveActive = false;
    bool usingLowLatencyShared = false;
    bool usingRtwq = false;
    uint32_t sampleRate = 0;
    uint16_t channels = 0;
    uint16_t bitsPerSample = 0;
    uint16_t validBitsPerSample = 0;
    bool isFloat = false;
    uint32_t enginePeriodFrames = 0;
    uint32_t bufferFrames = 0;
};

class WasapiAudioEngine final : public IAudioOutputController {
public:
    WasapiAudioEngine();
    ~WasapiAudioEngine() override;

    WasapiAudioEngine(const WasapiAudioEngine&) = delete;
    WasapiAudioEngine& operator=(const WasapiAudioEngine&) = delete;

    bool Initialize(HWND notifyHwnd,
                    UINT stateChangedMsg,
                    const std::wstring& preferredDeviceId,
                    bool exclusiveMode);
    void Shutdown();

    void SetPlaybackActive(bool active);
    void ResetTelemetry();

    AudioRingBuffer* RingBuffer() { return &ringBuffer_; }
    const AudioRingBuffer& RingBufferConst() const { return ringBuffer_; }

    AudioTelemetrySnapshot GetTelemetry() const;
    WasapiEngineStatus GetStatus() const;

    // IAudioOutputController
    std::vector<AudioOutputDeviceInfo> ListOutputDevices() const override;
    std::wstring SelectedDeviceId() const override;
    std::wstring ActiveDeviceName() const override;
    bool IsSelectionSupported() const override { return true; }
    bool SelectDevice(const std::wstring& deviceId) override;
    void SetVolumeAndMute(float normalizedVolume, bool muted) override;
    bool IsExclusiveModeEnabled() const override;
    bool IsExclusiveModeActive() const override;
    bool SetExclusiveMode(bool enabled) override;
    bool IsUsingFallbackDevice() const override;

    struct Impl;

private:
    AudioRingBuffer ringBuffer_;
    std::unique_ptr<Impl> impl_;
};
