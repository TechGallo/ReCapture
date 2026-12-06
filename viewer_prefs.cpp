#include "viewer_prefs.h"

#include <algorithm>
#include <cmath>

namespace {

uint32_t ClampOpacity(uint32_t percent) {
    return std::clamp(percent, kMinClickThroughOpacityPercent, kMaxClickThroughOpacityPercent);
}

AspectRatioMode SanitizeAspectRatioMode(uint32_t raw) {
    if (raw <= static_cast<uint32_t>(AspectRatioMode::Free)) {
        return static_cast<AspectRatioMode>(raw);
    }
    return AspectRatioMode::Auto;
}

CaptureBackendPreference SanitizeCaptureBackendPreference(uint32_t raw) {
    if (raw <= static_cast<uint32_t>(CaptureBackendPreference::WinUsb)) {
        return static_cast<CaptureBackendPreference>(raw);
    }
    return CaptureBackendPreference::Auto;
}

bool ReadRegDword(HKEY key, const wchar_t* name, DWORD& value) {
    DWORD type = 0;
    DWORD size = sizeof(value);
    return RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(&value), &size) == ERROR_SUCCESS
        && type == REG_DWORD && size == sizeof(value);
}

bool ReadRegString(HKEY key, const wchar_t* name, std::wstring& value) {
    DWORD type = 0;
    DWORD bytes = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS
        || (type != REG_SZ && type != REG_EXPAND_SZ) || bytes < sizeof(wchar_t)) {
        return false;
    }
    std::wstring buf(bytes / sizeof(wchar_t), L'\0');
    if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(buf.data()), &bytes) != ERROR_SUCCESS) {
        return false;
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    value = std::move(buf);
    return true;
}

bool ReadRegRect(HKEY key, const wchar_t* name, RECT& outRect) {
    DWORD type = 0;
    DWORD size = sizeof(RECT);
    RECT tmp{};
    if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(&tmp), &size) != ERROR_SUCCESS
        || type != REG_BINARY || size != sizeof(RECT)) {
        return false;
    }
    if ((tmp.right - tmp.left) < 100 || (tmp.bottom - tmp.top) < 100) {
        return false;
    }
    outRect = tmp;
    return true;
}

void WriteRegDword(HKEY key, const wchar_t* name, DWORD value) {
    RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
}

void WriteRegString(HKEY key, const wchar_t* name, const std::wstring& value) {
    const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), bytes);
}

void WriteRegRect(HKEY key, const wchar_t* name, const RECT& rect) {
    RegSetValueExW(key, name, 0, REG_BINARY, reinterpret_cast<const BYTE*>(&rect), sizeof(rect));
}

}  // namespace

int ScaleForDpi(int dip, UINT dpi) {
    const UINT safeDpi = dpi > 0 ? dpi : 96u;
    return MulDiv(dip, static_cast<int>(safeDpi), 96);
}

const wchar_t* AspectRatioModeLabel(AspectRatioMode mode) {
    switch (mode) {
    case AspectRatioMode::Auto: return L"Auto";
    case AspectRatioMode::Ratio16x9: return L"16:9";
    case AspectRatioMode::Ratio4x3: return L"4:3";
    case AspectRatioMode::Ratio16x10: return L"16:10";
    case AspectRatioMode::Ratio21x9: return L"21:9";
    case AspectRatioMode::Free: return L"Libre";
    }
    return L"Auto";
}

bool IsArm64CompileTarget() {
#if defined(_M_ARM64) || defined(__aarch64__)
    return true;
#else
    return false;
#endif
}

bool ResolveUseWinUsbBackend(CaptureBackendPreference pref, bool isArm64Build) {
    switch (pref) {
    case CaptureBackendPreference::DirectShow:
        return false;
    case CaptureBackendPreference::WinUsb:
        return true;
    case CaptureBackendPreference::Auto:
    default:
        return isArm64Build;
    }
}

const wchar_t* CaptureBackendPreferenceLabel(CaptureBackendPreference pref) {
    switch (pref) {
    case CaptureBackendPreference::DirectShow:
        return L"Controlador oficial (CY3014.X64)";
    case CaptureBackendPreference::WinUsb:
        return L"WinUSB (espacio de usuario)";
    case CaptureBackendPreference::Auto:
    default:
        return L"Automático (oficial en x64 / WinUSB en ARM64)";
    }
}

double ResolveAspectRatio(AspectRatioMode mode, int srcAspectNum, int srcAspectDen, int srcW, int srcH) {
    switch (mode) {
    case AspectRatioMode::Auto:
        if (srcAspectNum > 0 && srcAspectDen > 0) {
            return static_cast<double>(srcAspectNum) / static_cast<double>(srcAspectDen);
        }
        if (srcW > 0 && srcH > 0) {
            return static_cast<double>(srcW) / static_cast<double>(srcH);
        }
        return 16.0 / 9.0;
    case AspectRatioMode::Ratio16x9:
        return 16.0 / 9.0;
    case AspectRatioMode::Ratio4x3:
        return 4.0 / 3.0;
    case AspectRatioMode::Ratio16x10:
        return 16.0 / 10.0;
    case AspectRatioMode::Ratio21x9:
        return 21.0 / 9.0;
    case AspectRatioMode::Free:
        return 0.0;
    }
    return 16.0 / 9.0;
}

void ComputeNonClientInsets(DWORD style,
                            DWORD exStyle,
                            UINT dpi,
                            bool borderlessMiniMonitor,
                            int& outNcWidth,
                            int& outNcHeight) {
    if (borderlessMiniMonitor) {
        outNcWidth = 0;
        outNcHeight = 0;
        return;
    }
    RECT rc{0, 0, 0, 0};
    const UINT safeDpi = dpi > 0 ? dpi : 96u;
    if (!AdjustWindowRectExForDpi(&rc, style, FALSE, exStyle, safeDpi)) {
        AdjustWindowRectEx(&rc, style, FALSE, exStyle);
    }
    outNcWidth = rc.right - rc.left;
    outNcHeight = rc.bottom - rc.top;
}

void EnforceAspectRatioOnSizing(WPARAM edge,
                                RECT& windowRect,
                                int ncWidth,
                                int ncHeight,
                                int minClientW,
                                int minClientH,
                                double aspectRatio) {
    const int safeMinW = (std::max)(1, minClientW);
    const int safeMinH = (std::max)(1, minClientH);
    const int safeNcW = (std::max)(0, ncWidth);
    const int safeNcH = (std::max)(0, ncHeight);

    long cw = (std::max)(static_cast<long>(safeMinW), (windowRect.right - windowRect.left) - safeNcW);
    long ch = (std::max)(static_cast<long>(safeMinH), (windowRect.bottom - windowRect.top) - safeNcH);

    if (aspectRatio > 0.0) {
        switch (edge) {
        case WMSZ_LEFT:
        case WMSZ_RIGHT:
            ch = std::lround(static_cast<double>(cw) / aspectRatio);
            if (ch < safeMinH) {
                ch = safeMinH;
                cw = std::lround(static_cast<double>(ch) * aspectRatio);
            }
            break;
        case WMSZ_TOP:
        case WMSZ_BOTTOM:
            cw = std::lround(static_cast<double>(ch) * aspectRatio);
            if (cw < safeMinW) {
                cw = safeMinW;
                ch = std::lround(static_cast<double>(cw) / aspectRatio);
            }
            break;
        case WMSZ_TOPLEFT:
        case WMSZ_TOPRIGHT:
        case WMSZ_BOTTOMLEFT:
        case WMSZ_BOTTOMRIGHT:
        default: {
            const double projectedW = 0.5 * (static_cast<double>(cw) + static_cast<double>(ch) * aspectRatio);
            cw = std::lround(projectedW);
            if (cw < safeMinW) {
                cw = safeMinW;
            }
            ch = std::lround(static_cast<double>(cw) / aspectRatio);
            if (ch < safeMinH) {
                ch = safeMinH;
                cw = std::lround(static_cast<double>(ch) * aspectRatio);
            }
            break;
        }
        }
    }

    const long finalW = cw + safeNcW;
    const long finalH = ch + safeNcH;

    const bool adjustLeft = (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT);
    const bool adjustTop = (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT);

    if (adjustLeft) {
        windowRect.left = windowRect.right - finalW;
    } else {
        windowRect.right = windowRect.left + finalW;
    }

    if (adjustTop) {
        windowRect.top = windowRect.bottom - finalH;
    } else {
        windowRect.bottom = windowRect.top + finalH;
    }
}

SIZE ComputeDpiScaledWindowSize(const RECT& currentWindowRect,
                                UINT oldDpi,
                                UINT newDpi,
                                DWORD style,
                                DWORD exStyle,
                                bool borderlessMiniMonitor,
                                double lockedAspectRatio) {
    const UINT safeOldDpi = oldDpi > 0 ? oldDpi : 96u;
    const UINT safeNewDpi = newDpi > 0 ? newDpi : 96u;

    int oldNcW = 0;
    int oldNcH = 0;
    ComputeNonClientInsets(style, exStyle, safeOldDpi, borderlessMiniMonitor, oldNcW, oldNcH);

    int newNcW = 0;
    int newNcH = 0;
    ComputeNonClientInsets(style, exStyle, safeNewDpi, borderlessMiniMonitor, newNcW, newNcH);

    const int minClientW = ScaleForDpi(kMinClientWidthDip, safeNewDpi);
    const int minClientH = ScaleForDpi(kMinClientHeightDip, safeNewDpi);

    const int oldClientW = (std::max)(1, static_cast<int>((currentWindowRect.right - currentWindowRect.left) - oldNcW));
    const int oldClientH = (std::max)(1, static_cast<int>((currentWindowRect.bottom - currentWindowRect.top) - oldNcH));

    long newClientW = (std::max)(static_cast<long>(minClientW),
                                 static_cast<long>(MulDiv(oldClientW, static_cast<int>(safeNewDpi), static_cast<int>(safeOldDpi))));
    long newClientH = 0;

    if (lockedAspectRatio > 0.0) {
        newClientH = std::lround(static_cast<double>(newClientW) / lockedAspectRatio);
        if (newClientH < minClientH) {
            newClientH = minClientH;
            newClientW = std::lround(static_cast<double>(newClientH) * lockedAspectRatio);
        }
    } else {
        newClientH = (std::max)(static_cast<long>(minClientH),
                                static_cast<long>(MulDiv(oldClientH, static_cast<int>(safeNewDpi), static_cast<int>(safeOldDpi))));
    }

    return SIZE{newClientW + newNcW, newClientH + newNcH};
}

RECT ComputeDefaultMiniMonitorRect(const RECT& workArea, UINT dpi, double aspectRatio) {
    const double safeAspect = aspectRatio > 0.2 ? aspectRatio : (16.0 / 9.0);
    const int minW = ScaleForDpi(kMinClientWidthDip, dpi);
    const int minH = ScaleForDpi(kMinClientHeightDip, dpi);
    const int targetW = (std::max)(minW, ScaleForDpi(kDefaultMiniWidthDip, dpi));
    const int targetH = (std::max)(minH, static_cast<int>(std::lround(static_cast<double>(targetW) / safeAspect)));
    const int margin = ScaleForDpi(kDefaultMiniMarginDip, dpi);

    const int availW = (std::max)(minW, static_cast<int>(workArea.right - workArea.left));
    const int availH = (std::max)(minH, static_cast<int>(workArea.bottom - workArea.top));
    const int w = (std::min)(availW, targetW);
    const int h = (std::min)(availH, targetH);

    RECT raw{};
    raw.right = workArea.right - margin;
    raw.left = raw.right - w;
    raw.bottom = workArea.bottom - margin;
    raw.top = raw.bottom - h;
    return ClampRectToWorkArea(raw, workArea, minW, minH);
}

RECT ClampRectToWorkArea(const RECT& rect, const RECT& workArea, int minWinW, int minWinH) {
    const int workW = (std::max)(1, static_cast<int>(workArea.right - workArea.left));
    const int workH = (std::max)(1, static_cast<int>(workArea.bottom - workArea.top));
    const int reqW = (std::max)(minWinW, static_cast<int>(rect.right - rect.left));
    const int reqH = (std::max)(minWinH, static_cast<int>(rect.bottom - rect.top));
    const int w = (std::min)(workW, reqW);
    const int h = (std::min)(workH, reqH);

    const long maxX = (std::max)(workArea.left, workArea.right - w);
    const long maxY = (std::max)(workArea.top, workArea.bottom - h);
    const long x = std::clamp(rect.left, workArea.left, maxX);
    const long y = std::clamp(rect.top, workArea.top, maxY);
    return RECT{x, y, x + w, y + h};
}

ViewerPreferences LoadViewerPreferences(const wchar_t* regSubKey) {
    ViewerPreferences prefs{};
    if (!regSubKey || !*regSubKey) {
        return prefs;
    }

    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, regSubKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return prefs;
    }

    DWORD dw = 0;
    if (ReadRegDword(key, L"MiniMonitorEnabled", dw)) {
        prefs.miniMonitorEnabled = (dw != 0);
    }
    if (ReadRegDword(key, L"AspectRatioMode", dw)) {
        prefs.aspectRatioMode = SanitizeAspectRatioMode(dw);
    }
    if (ReadRegDword(key, L"HUDVisible", dw)) {
        prefs.hudVisible = (dw != 0);
    }
    if (ReadRegDword(key, L"ViewerVolumeMilli", dw)) {
        prefs.volume = std::clamp(static_cast<float>(dw) / 1000.0f, 0.0f, 1.0f);
    }
    if (ReadRegDword(key, L"ViewerMuted", dw)) {
        prefs.muted = (dw != 0);
    }
    if (ReadRegDword(key, L"ClickThroughOpacityPercent", dw)) {
        prefs.clickThroughOpacityPercent = ClampOpacity(dw);
    }
    ReadRegString(key, L"AudioOutputDeviceId", prefs.audioOutputDeviceId);
    if (ReadRegDword(key, L"AudioExclusiveMode", dw)) {
        prefs.audioExclusiveMode = (dw != 0);
    }
    if (ReadRegDword(key, L"HD60SAudioInput", dw)) {
        prefs.hd60sAudioInput = (dw == 1u) ? 1u : 0u;
    }
    if (ReadRegDword(key, L"CaptureBackendMode", dw)) {
        prefs.captureBackendPreference = SanitizeCaptureBackendPreference(dw);
    }
    if (ReadRegDword(key, L"HD60SWinUsbBulk", dw)) {
        prefs.winUsbBulkTransport = (dw != 0);
    }
    if (ReadRegRect(key, L"StandardWindowRect", prefs.standardWindowRect)) {
        prefs.hasStandardWindowRect = true;
    }
    if (ReadRegRect(key, L"MiniMonitorRect", prefs.miniMonitorRect)) {
        prefs.hasMiniMonitorRect = true;
    }

    RegCloseKey(key);
    return prefs;
}

bool SaveViewerPreferences(const ViewerPreferences& prefs, const wchar_t* regSubKey) {
    if (!regSubKey || !*regSubKey) {
        return false;
    }

    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, regSubKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }

    WriteRegDword(key, L"MiniMonitorEnabled", prefs.miniMonitorEnabled ? 1u : 0u);
    WriteRegDword(key, L"AspectRatioMode", static_cast<DWORD>(prefs.aspectRatioMode));
    WriteRegDword(key, L"HUDVisible", prefs.hudVisible ? 1u : 0u);
    const DWORD volumeMilli = static_cast<DWORD>(std::lround(std::clamp(prefs.volume, 0.0f, 1.0f) * 1000.0f));
    WriteRegDword(key, L"ViewerVolumeMilli", volumeMilli);
    WriteRegDword(key, L"ViewerMuted", prefs.muted ? 1u : 0u);
    WriteRegDword(key, L"ClickThroughOpacityPercent", ClampOpacity(prefs.clickThroughOpacityPercent));
    WriteRegString(key, L"AudioOutputDeviceId", prefs.audioOutputDeviceId);
    WriteRegDword(key, L"AudioExclusiveMode", prefs.audioExclusiveMode ? 1u : 0u);
    WriteRegDword(key, L"HD60SAudioInput", prefs.hd60sAudioInput == 1u ? 1u : 0u);
    WriteRegDword(key, L"CaptureBackendMode", static_cast<DWORD>(prefs.captureBackendPreference));
    WriteRegDword(key, L"HD60SWinUsbBulk", prefs.winUsbBulkTransport ? 1u : 0u);
    if (prefs.hasStandardWindowRect) {
        WriteRegRect(key, L"StandardWindowRect", prefs.standardWindowRect);
    }
    if (prefs.hasMiniMonitorRect) {
        WriteRegRect(key, L"MiniMonitorRect", prefs.miniMonitorRect);
    }

    RegCloseKey(key);
    return true;
}
