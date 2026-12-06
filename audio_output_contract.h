#pragma once

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

struct AudioOutputDeviceInfo {
    std::wstring id;
    std::wstring name;
    bool isDefault = false;
};

class IAudioOutputController {
public:
    virtual ~IAudioOutputController() = default;

    virtual std::vector<AudioOutputDeviceInfo> ListOutputDevices() const = 0;
    virtual std::wstring SelectedDeviceId() const = 0;
    virtual std::wstring ActiveDeviceName() const = 0;
    virtual bool IsSelectionSupported() const = 0;
    virtual bool SelectDevice(const std::wstring& deviceId) = 0;
    virtual void SetVolumeAndMute(float normalizedVolume, bool muted) = 0;
};

inline long NormalizedVolumeToDirectShowDb(float volume, bool muted) {
    const float clamped = std::clamp(volume, 0.0f, 1.0f);
    if (muted || clamped <= 0.001f) {
        return -10000L;
    }
    const long db = std::lround(4000.0 * std::log10(static_cast<double>(clamped)));
    return std::clamp(db, -10000L, 0L);
}
