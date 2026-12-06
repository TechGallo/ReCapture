#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

#include "hd60s_device.h"
#include "viewer_prefs.h"

class D3D11Renderer;
class LatestFrameMailbox;
class WasapiAudioEngine;

enum class CaptureSignalState {
    Connecting = 0,
    Playing,
    NoSignal,
    Missing,
    Busy,
    Usb2Limited,
    WinUsbDriverRequired,
    Failed,
};

struct CaptureStartOptions {
    HWND window = nullptr;
    UINT graphMessage = 0;
    UINT backendStateMessage = 0;
    bool previewVideo = true;
    bool applyPersistedAudioInput = false;
    HD60SAudioInput desiredAudioInput = HD60SAudioInput::Hdmi;
    WinUsbTransportMode winUsbTransport = WinUsbTransportMode::Isochronous;
};

struct CaptureStartResult {
    bool started = false;
    CaptureSignalState failureState = CaptureSignalState::Failed;
    HRESULT errorCode = S_OK;
    std::wstring operation;
};

struct CapturePollResult {
    CaptureSignalState nextState = CaptureSignalState::Playing;
    bool shouldDisconnect = false;
    CaptureSignalState disconnectReason = CaptureSignalState::Missing;
};

class ICaptureBackend {
public:
    virtual ~ICaptureBackend() = default;

    virtual CaptureStartResult Start(const CaptureStartOptions& opts,
                                       LatestFrameMailbox& mailbox,
                                       D3D11Renderer& renderer,
                                       WasapiAudioEngine& audioController) = 0;
    virtual void Stop(WasapiAudioEngine& audioController) = 0;
    virtual bool IsRunning() const = 0;

    virtual CapturePollResult PollSignal(const LatestFrameMailbox& mailbox,
                                         uint64_t& lastObservedFrames,
                                         ULONGLONG& lastFrameTick,
                                         CaptureSignalState currentState) = 0;
    virtual bool HandleBackendMessage(UINT message, CaptureSignalState& outDisconnectReason) = 0;

    virtual bool IsDevicePresent() const = 0;
    virtual bool SetAudioInput(HD60SAudioInput mode) = 0;
    virtual void RefreshUsbDiagnostics(const std::wstring& preferredDevicePath = L"") = 0;
    virtual HD60SUsbDiagnostics GetUsbDiagnostics() const = 0;

    virtual bool IsWinUsbBackend() const = 0;
    virtual const wchar_t* BackendName() const = 0;
};
