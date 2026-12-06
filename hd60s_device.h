#pragma once

#include <windows.h>
#include <dshow.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

constexpr uint16_t kElgatoVendorId = 0x0FD9;
constexpr uint16_t kHD60SPidGen1Rev1 = 0x004F;
constexpr uint16_t kHD60SPidGen1Rev2 = 0x005E;
constexpr uint16_t kHD60SPidGen1Rev3 = 0x0074;
constexpr uint16_t kHD60SPidGen2Rev4 = 0x0076;

// Verified Elgato CY3014.X64.SYS ICustomProperty KS property set & audio input property ID
// ({D1E5209F-68FD-4529-BEE0-5E7A1F47921F}, ID 967: 20 = Audio HDMI, 0 = 3.5 mm Analog).
constexpr GUID kElgatoCustomPropertySet = {
    0xD1E5209F, 0x68FD, 0x4529, {0xBE, 0xE0, 0x5E, 0x7A, 0x1F, 0x47, 0x92, 0x1F}};
constexpr DWORD kElgatoAudioInputPropertyId = 967u;
constexpr uint32_t kElgatoAudioInputValueAnalog35mm = 0u;
constexpr uint32_t kElgatoAudioInputValueHdmi = 20u;

enum class HD60SGeneration : uint32_t {
    Unknown = 0,
    Gen1Mst3367 = 1,
    Gen2It6802e = 2,
};

enum class HD60SUsbSpeed : uint32_t {
    Unknown = 0,
    LowSpeed = 1,
    FullSpeed = 2,
    HighSpeed = 3,
    SuperSpeed = 4,
    SuperSpeedPlus = 5,
};

enum class HD60SAudioInput : uint32_t {
    Hdmi = 0,
    Analog35mm = 1,
};

struct HD60SUsbDiagnostics {
    bool connected = false;
    uint16_t vendorId = 0;
    uint16_t productId = 0;
    uint16_t bcdUsb = 0;
    uint16_t bcdDevice = 0;
    HD60SGeneration generation = HD60SGeneration::Unknown;
    HD60SUsbSpeed usbSpeed = HD60SUsbSpeed::Unknown;
    uint32_t portNumber = 0;
    std::wstring instanceId;
    std::wstring locationInfo;
    std::wstring driverVersion;
    std::wstring driverService;
    bool isWinUsbDriver = false;
    bool usingWinUsbBackend = false;
    bool winUsbBulkActive = false;
    uint8_t winUsbAltInterface = 0;
    uint64_t usbTransferCount = 0;
    uint64_t usbErrorCount = 0;
    bool analogAudioSupported = false;
    bool analogAudioVerified = false;
    HD60SAudioInput activeAudioInput = HD60SAudioInput::Hdmi;

    bool IsSpeedBelowSuperSpeed() const {
        return connected && usbSpeed != HD60SUsbSpeed::Unknown
            && static_cast<uint32_t>(usbSpeed) < static_cast<uint32_t>(HD60SUsbSpeed::SuperSpeed);
    }
};

HD60SGeneration ClassifyHD60SGeneration(uint16_t vid, uint16_t pid);
bool ParseUsbVidPidFromPath(const std::wstring& text, uint16_t& outVid, uint16_t& outPid);
std::wstring ExtractUsbInstanceIdFromDevicePath(const std::wstring& devicePath);
HD60SUsbSpeed ResolveNegotiatedUsbSpeed(uint8_t exSpeed,
                                        bool hasV2,
                                        bool opAtSuperSpeedOrHigher,
                                        bool opAtSuperSpeedPlusOrHigher);

const wchar_t* HD60SGenerationLabel(HD60SGeneration generation);
const wchar_t* HD60SUsbSpeedLabel(HD60SUsbSpeed speed);
const wchar_t* HD60SAudioInputLabel(HD60SAudioInput input);
const wchar_t* HD60SAudioInputShortLabel(HD60SAudioInput input);

HD60SUsbDiagnostics QueryHD60SUsbDiagnostics(const std::wstring& preferredDirectShowDevicePath = L"");

class HD60SAudioInputController {
public:
    bool Attach(IBaseFilter* captureFilter);
    void Detach();

    bool ReadCurrent(HD60SAudioInput& outMode) const;
    bool SetInput(HD60SAudioInput desired);

    bool IsSupported() const { return supported_; }
    bool IsVerified() const { return verified_; }
    HD60SAudioInput CurrentInput() const { return current_; }

private:
    Microsoft::WRL::ComPtr<IKsPropertySet> ksProp_;
    bool supported_ = false;
    bool verified_ = false;
    HD60SAudioInput current_ = HD60SAudioInput::Hdmi;
};
