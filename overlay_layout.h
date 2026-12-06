#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

enum class OverlayControlId {
    None = 0,
    Mute,
    VolumeSlider,
    AudioOutput,
    AudioInput,
    PinMiniMonitor,
    ToggleHud,
    Info,
    Fullscreen,
};

struct OverlayRectF {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    float Width() const { return right - left; }
    float Height() const { return bottom - top; }
    bool Contains(float x, float y) const {
        return x >= left && x < right && y >= top && y < bottom;
    }
};

struct OverlaySnapshot {
    bool barVisible = false;
    bool hudVisible = false;
    UINT dpi = 96;
    float volume = 1.0f;
    bool muted = false;
    bool audioAvailable = true;
    std::wstring audioDeviceLabel = L"Sistema";
    bool hd60sAudioInputAvailable = false;
    bool hd60sAnalogAudioActive = false;
    bool usbSpeedWarning = false;
    std::wstring usbWarningText;
    bool miniMonitorActive = false;
    bool fullscreenActive = false;
    OverlayControlId hoveredControl = OverlayControlId::None;
    OverlayControlId pressedControl = OverlayControlId::None;
    std::wstring hudText;
};

struct OverlayLayout {
    bool barFits = false;
    bool showAudioOutput = false;
    bool showAudioInput = false;
    RECT barWindowRect{};
    OverlayRectF muteBtn{};
    OverlayRectF sliderHitRect{};
    OverlayRectF sliderTrackRect{};
    OverlayRectF audioOutputBtn{};
    OverlayRectF audioInputBtn{};
    OverlayRectF pinBtn{};
    OverlayRectF hudBtn{};
    OverlayRectF infoBtn{};
    OverlayRectF fullscreenBtn{};
    float barCornerRadius = 10.0f;
    float dpiScale = 1.0f;

    bool hudFits = false;
    RECT hudWindowRect{};
    float hudCornerRadius = 7.0f;
};

OverlayLayout ComputeOverlayLayout(uint32_t clientW,
                                   uint32_t clientH,
                                   UINT dpi,
                                   bool hudVisible,
                                   bool audioInputAvailable = false,
                                   bool usbSpeedWarning = false);
OverlayControlId HitTestFloatingBar(const OverlayLayout& layout, int clientX, int clientY);
float SliderValueFromClientX(const OverlayLayout& layout, int clientX);
