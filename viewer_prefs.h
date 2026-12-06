#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

enum class AspectRatioMode : uint32_t {
    Auto = 0,
    Ratio16x9 = 1,
    Ratio4x3 = 2,
    Ratio16x10 = 3,
    Ratio21x9 = 4,
    Free = 5,
};

enum class CaptureBackendPreference : uint32_t {
    Auto = 0,
    DirectShow = 1,
    WinUsb = 2,
};

enum class WinUsbTransportMode : uint32_t {
    Isochronous = 0,
    Bulk = 1,
};

constexpr int kMinClientWidthDip = 320;
constexpr int kMinClientHeightDip = 180;
constexpr int kDefaultStandardClientWidthDip = 960;
constexpr int kDefaultStandardClientHeightDip = 540;
constexpr int kDefaultMiniWidthDip = 480;
constexpr int kDefaultMiniMarginDip = 24;
constexpr uint32_t kMinClickThroughOpacityPercent = 40;
constexpr uint32_t kMaxClickThroughOpacityPercent = 100;
constexpr uint32_t kDefaultClickThroughOpacityPercent = 85;
constexpr const wchar_t* kDefaultPreferencesRegKey = L"Software\\TechGallo\\ReCapture";

struct ViewerPreferences {
    bool miniMonitorEnabled = false;
    AspectRatioMode aspectRatioMode = AspectRatioMode::Auto;
    bool hudVisible = false;
    float volume = 1.0f;
    bool muted = false;
    std::wstring audioOutputDeviceId;
    bool audioExclusiveMode = false;
    uint32_t hd60sAudioInput = 0;  // 0 = Audio HDMI, 1 = Entrada analógica 3,5 mm (Chat Link)
    CaptureBackendPreference captureBackendPreference = CaptureBackendPreference::Auto;
    bool winUsbBulkTransport = false;
    uint32_t clickThroughOpacityPercent = kDefaultClickThroughOpacityPercent;
    bool hasStandardWindowRect = false;
    RECT standardWindowRect{};
    bool hasMiniMonitorRect = false;
    RECT miniMonitorRect{};
};

int ScaleForDpi(int dip, UINT dpi);
const wchar_t* AspectRatioModeLabel(AspectRatioMode mode);
bool IsArm64CompileTarget();
bool ResolveUseWinUsbBackend(CaptureBackendPreference pref, bool isArm64Build);
const wchar_t* CaptureBackendPreferenceLabel(CaptureBackendPreference pref);
double ResolveAspectRatio(AspectRatioMode mode, int srcAspectNum, int srcAspectDen, int srcW, int srcH);

void ComputeNonClientInsets(DWORD style,
                            DWORD exStyle,
                            UINT dpi,
                            bool borderlessMiniMonitor,
                            int& outNcWidth,
                            int& outNcHeight);

void EnforceAspectRatioOnSizing(WPARAM edge,
                                RECT& windowRect,
                                int ncWidth,
                                int ncHeight,
                                int minClientW,
                                int minClientH,
                                double aspectRatio);

SIZE ComputeDpiScaledWindowSize(const RECT& currentWindowRect,
                                UINT oldDpi,
                                UINT newDpi,
                                DWORD style,
                                DWORD exStyle,
                                bool borderlessMiniMonitor,
                                double lockedAspectRatio);

RECT ComputeDefaultMiniMonitorRect(const RECT& workArea, UINT dpi, double aspectRatio);
RECT ClampRectToWorkArea(const RECT& rect, const RECT& workArea, int minWinW, int minWinH);

ViewerPreferences LoadViewerPreferences(const wchar_t* regSubKey = kDefaultPreferencesRegKey);
bool SaveViewerPreferences(const ViewerPreferences& prefs,
                         const wchar_t* regSubKey = kDefaultPreferencesRegKey);
