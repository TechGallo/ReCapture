#include "hd60s_device.h"

#include <winioctl.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <usbiodef.h>
#include <usbioctl.h>
#include <ks.h>
#include <ksproxy.h>

#include <algorithm>
#include <cwctype>
#include <vector>

namespace {

constexpr GUID kLocalGuidDevInterfaceUsbDevice = {
    0xA5DCBF10, 0x6530, 0x11D2, {0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED}};
constexpr GUID kLocalGuidDevInterfaceUsbHub = {
    0xF18A0E88, 0xC30C, 0x11D0, {0x88, 0x15, 0x00, 0xA0, 0xC9, 0x06, 0xBE, 0xD8}};
constexpr DEVPROPKEY kLocalDevPkeyDeviceDriverVersion = {
    {0xA8B865DD, 0x2E3D, 0x4094, {0xAD, 0x97, 0xE5, 0x93, 0xA7, 0x0C, 0x75, 0xD6}}, 3};

std::wstring ToUpperCopy(std::wstring text) {
    for (wchar_t& ch : text) {
        ch = static_cast<wchar_t>(std::towupper(ch));
    }
    return text;
}

bool ParseHex4(const wchar_t* ptr, uint16_t& outVal) {
    uint16_t acc = 0;
    for (int i = 0; i < 4; ++i) {
        const wchar_t c = ptr[i];
        uint16_t digit = 0;
        if (c >= L'0' && c <= L'9') {
            digit = static_cast<uint16_t>(c - L'0');
        } else if (c >= L'A' && c <= L'F') {
            digit = static_cast<uint16_t>(10 + (c - L'A'));
        } else if (c >= L'a' && c <= L'f') {
            digit = static_cast<uint16_t>(10 + (c - L'a'));
        } else {
            return false;
        }
        acc = static_cast<uint16_t>((acc << 4) | digit);
    }
    outVal = acc;
    return true;
}

bool MapRawAudioInputValue(uint32_t raw, HD60SAudioInput& outMode) {
    if (raw == kElgatoAudioInputValueAnalog35mm) {
        outMode = HD60SAudioInput::Analog35mm;
        return true;
    }
    if (raw == kElgatoAudioInputValueHdmi) {
        outMode = HD60SAudioInput::Hdmi;
        return true;
    }
    return false;
}

std::wstring ReadSetupRegistryString(HDEVINFO devs, SP_DEVINFO_DATA& devInfo, DWORD property) {
    DWORD regType = 0;
    DWORD bytes = 0;
    SetupDiGetDeviceRegistryPropertyW(devs, &devInfo, property, &regType, nullptr, 0, &bytes);
    if (bytes < sizeof(wchar_t)) {
        return {};
    }
    std::wstring buf(bytes / sizeof(wchar_t), L'\0');
    if (!SetupDiGetDeviceRegistryPropertyW(devs, &devInfo, property, &regType,
                                           reinterpret_cast<BYTE*>(buf.data()), bytes, nullptr)) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return buf;
}

std::wstring ReadDriverVersionString(HDEVINFO devs, SP_DEVINFO_DATA& devInfo) {
    DEVPROPTYPE propType = 0;
    DWORD bytes = 0;
    SetupDiGetDevicePropertyW(devs, &devInfo, &kLocalDevPkeyDeviceDriverVersion,
                              &propType, nullptr, 0, &bytes, 0);
    if (bytes < sizeof(wchar_t)) {
        return {};
    }
    std::wstring buf(bytes / sizeof(wchar_t), L'\0');
    if (!SetupDiGetDevicePropertyW(devs, &devInfo, &kLocalDevPkeyDeviceDriverVersion,
                                   &propType, reinterpret_cast<BYTE*>(buf.data()), bytes, nullptr, 0)) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return buf;
}

void QueryParentHubSpeed(DEVINST devInst, uint32_t portNumber, HD60SUsbDiagnostics& diag) {
    if (portNumber == 0) {
        return;
    }

    DEVINST parentInst = 0;
    if (CM_Get_Parent(&parentInst, devInst, 0) != CR_SUCCESS) {
        return;
    }

    wchar_t parentId[512]{};
    if (CM_Get_Device_IDW(parentInst, parentId, 512, 0) != CR_SUCCESS) {
        return;
    }

    ULONG listSize = 0;
    if (CM_Get_Device_Interface_List_SizeW(
            &listSize, const_cast<LPGUID>(&kLocalGuidDevInterfaceUsbHub),
            parentId, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS
        || listSize <= 1) {
        return;
    }

    std::vector<wchar_t> hubPath(listSize, L'\0');
    if (CM_Get_Device_Interface_ListW(
            const_cast<LPGUID>(&kLocalGuidDevInterfaceUsbHub), parentId,
            hubPath.data(), listSize, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) {
        return;
    }

    // Standard read-only hub query: access 0 works without Administrator privileges,
    // with GENERIC_READ fallback if needed.
    HANDLE hubHandle = CreateFileW(
        hubPath.data(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hubHandle == INVALID_HANDLE_VALUE) {
        hubHandle = CreateFileW(
            hubPath.data(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    }
    if (hubHandle == INVALID_HANDLE_VALUE) {
        return;
    }

    std::vector<BYTE> exBuf(sizeof(USB_NODE_CONNECTION_INFORMATION_EX) + 32 * sizeof(USB_PIPE_INFO), 0);
    auto* ex = reinterpret_cast<USB_NODE_CONNECTION_INFORMATION_EX*>(exBuf.data());
    ex->ConnectionIndex = portNumber;
    DWORD bytesReturned = 0;
    const bool hasEx = DeviceIoControl(
        hubHandle, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX,
        exBuf.data(), static_cast<DWORD>(exBuf.size()),
        exBuf.data(), static_cast<DWORD>(exBuf.size()), &bytesReturned, nullptr) != FALSE;

    if (hasEx) {
        if (ex->DeviceDescriptor.idVendor != 0) {
            diag.vendorId = ex->DeviceDescriptor.idVendor;
        }
        if (ex->DeviceDescriptor.idProduct != 0) {
            diag.productId = ex->DeviceDescriptor.idProduct;
        }
        diag.bcdUsb = ex->DeviceDescriptor.bcdUSB;
        diag.bcdDevice = ex->DeviceDescriptor.bcdDevice;
        diag.generation = ClassifyHD60SGeneration(diag.vendorId, diag.productId);
    }

    USB_NODE_CONNECTION_INFORMATION_EX_V2 v2{};
    v2.ConnectionIndex = portNumber;
    v2.Length = sizeof(v2);
    v2.SupportedUsbProtocols.Usb110 = 1;
    v2.SupportedUsbProtocols.Usb200 = 1;
    v2.SupportedUsbProtocols.Usb300 = 1;
    bytesReturned = 0;
    const bool hasV2 = DeviceIoControl(
        hubHandle, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2,
        &v2, sizeof(v2), &v2, sizeof(v2), &bytesReturned, nullptr) != FALSE;

    if (hasEx || hasV2) {
        diag.usbSpeed = ResolveNegotiatedUsbSpeed(
            hasEx ? ex->Speed : static_cast<uint8_t>(0xFF),
            hasV2,
            hasV2 && (v2.Flags.DeviceIsOperatingAtSuperSpeedOrHigher != 0),
            hasV2 && (v2.Flags.DeviceIsOperatingAtSuperSpeedPlusOrHigher != 0));
    }

    CloseHandle(hubHandle);
}

}  // namespace

HD60SGeneration ClassifyHD60SGeneration(uint16_t vid, uint16_t pid) {
    if (vid != kElgatoVendorId) {
        return HD60SGeneration::Unknown;
    }
    switch (pid) {
    case kHD60SPidGen1Rev1:
    case kHD60SPidGen1Rev2:
    case kHD60SPidGen1Rev3:
        return HD60SGeneration::Gen1Mst3367;
    case kHD60SPidGen2Rev4:
        return HD60SGeneration::Gen2It6802e;
    default:
        return HD60SGeneration::Unknown;
    }
}

bool ParseUsbVidPidFromPath(const std::wstring& text, uint16_t& outVid, uint16_t& outPid) {
    if (text.empty()) {
        return false;
    }
    const std::wstring upper = ToUpperCopy(text);
    const size_t vidPos = upper.find(L"VID_");
    const size_t pidPos = upper.find(L"PID_");
    if (vidPos == std::wstring::npos || pidPos == std::wstring::npos) {
        return false;
    }
    if (vidPos + 8 > upper.size() || pidPos + 8 > upper.size()) {
        return false;
    }
    uint16_t vid = 0;
    uint16_t pid = 0;
    if (!ParseHex4(upper.c_str() + vidPos + 4, vid) || !ParseHex4(upper.c_str() + pidPos + 4, pid)) {
        return false;
    }
    outVid = vid;
    outPid = pid;
    return true;
}

std::wstring ExtractUsbInstanceIdFromDevicePath(const std::wstring& devicePath) {
    if (devicePath.empty()) {
        return {};
    }
    const std::wstring upper = ToUpperCopy(devicePath);
    const size_t prefixPos = upper.find(L"USB#");
    if (prefixPos == std::wstring::npos) {
        return {};
    }
    const size_t guidPos = upper.find(L"#{", prefixPos);
    std::wstring body = (guidPos == std::wstring::npos)
        ? upper.substr(prefixPos)
        : upper.substr(prefixPos, guidPos - prefixPos);
    std::replace(body.begin(), body.end(), L'#', L'\\');
    return body;
}

HD60SUsbSpeed ResolveNegotiatedUsbSpeed(uint8_t exSpeed,
                                        bool hasV2,
                                        bool opAtSuperSpeedOrHigher,
                                        bool opAtSuperSpeedPlusOrHigher) {
    // Windows 11 xHCI hubs cap IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX::Speed
    // at UsbHighSpeed (2) even on USB 3.0 SuperSpeed links; EX_V2 must take precedence.
    if (hasV2) {
        if (opAtSuperSpeedPlusOrHigher) {
            return HD60SUsbSpeed::SuperSpeedPlus;
        }
        if (opAtSuperSpeedOrHigher) {
            return HD60SUsbSpeed::SuperSpeed;
        }
    }
    switch (exSpeed) {
    case UsbLowSpeed:
        return HD60SUsbSpeed::LowSpeed;
    case UsbFullSpeed:
        return HD60SUsbSpeed::FullSpeed;
    case UsbHighSpeed:
        return HD60SUsbSpeed::HighSpeed;
    case UsbSuperSpeed:
        return HD60SUsbSpeed::SuperSpeed;
    default:
        return HD60SUsbSpeed::Unknown;
    }
}

const wchar_t* HD60SGenerationLabel(HD60SGeneration generation) {
    switch (generation) {
    case HD60SGeneration::Gen1Mst3367:
        return L"Gen 1 MST3367";
    case HD60SGeneration::Gen2It6802e:
        return L"Gen 2 IT6802E";
    case HD60SGeneration::Unknown:
    default:
        return L"Desconocida";
    }
}

const wchar_t* HD60SUsbSpeedLabel(HD60SUsbSpeed speed) {
    switch (speed) {
    case HD60SUsbSpeed::LowSpeed:
        return L"Low Speed (USB 1.0)";
    case HD60SUsbSpeed::FullSpeed:
        return L"Full Speed (USB 1.1)";
    case HD60SUsbSpeed::HighSpeed:
        return L"High Speed (USB 2.0)";
    case HD60SUsbSpeed::SuperSpeed:
        return L"SuperSpeed (USB 3.0)";
    case HD60SUsbSpeed::SuperSpeedPlus:
        return L"SuperSpeed+ (USB 3.1/3.2)";
    case HD60SUsbSpeed::Unknown:
    default:
        return L"Desconocida";
    }
}

const wchar_t* HD60SAudioInputLabel(HD60SAudioInput input) {
    return (input == HD60SAudioInput::Analog35mm)
        ? L"Entrada analógica 3,5 mm (Chat Link)"
        : L"Audio HDMI";
}

const wchar_t* HD60SAudioInputShortLabel(HD60SAudioInput input) {
    return (input == HD60SAudioInput::Analog35mm)
        ? L"3,5 mm (Chat Link)"
        : L"HDMI";
}

HD60SUsbDiagnostics QueryHD60SUsbDiagnostics(const std::wstring& preferredDirectShowDevicePath) {
    HD60SUsbDiagnostics result{};
    const std::wstring preferredInstance = ExtractUsbInstanceIdFromDevicePath(preferredDirectShowDevicePath);

    HDEVINFO devs = SetupDiGetClassDevsW(
        &kLocalGuidDevInterfaceUsbDevice, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devs == INVALID_HANDLE_VALUE) {
        return result;
    }

    SP_DEVINFO_DATA devInfo{};
    devInfo.cbSize = sizeof(devInfo);

    SP_DEVINFO_DATA bestInfo{};
    bool foundBest = false;
    std::wstring bestInstanceId;
    uint16_t bestVid = 0;
    uint16_t bestPid = 0;

    for (DWORD i = 0; SetupDiEnumDeviceInfo(devs, i, &devInfo); ++i) {
        wchar_t instIdBuf[512]{};
        if (!SetupDiGetDeviceInstanceIdW(devs, &devInfo, instIdBuf, 512, nullptr)) {
            continue;
        }
        const std::wstring instId = instIdBuf;
        uint16_t vid = 0;
        uint16_t pid = 0;
        if (!ParseUsbVidPidFromPath(instId, vid, pid)) {
            continue;
        }
        if (ClassifyHD60SGeneration(vid, pid) == HD60SGeneration::Unknown) {
            continue;
        }

        const bool exactMatch = !preferredInstance.empty() && ToUpperCopy(instId) == preferredInstance;
        if (!foundBest || exactMatch) {
            bestInfo = devInfo;
            bestInstanceId = instId;
            bestVid = vid;
            bestPid = pid;
            foundBest = true;
            if (exactMatch) {
                break;
            }
        }
    }

    if (foundBest) {
        result.connected = true;
        result.vendorId = bestVid;
        result.productId = bestPid;
        result.generation = ClassifyHD60SGeneration(bestVid, bestPid);
        result.instanceId = bestInstanceId;
        result.locationInfo = ReadSetupRegistryString(devs, bestInfo, SPDRP_LOCATION_INFORMATION);
        result.driverVersion = ReadDriverVersionString(devs, bestInfo);
        result.driverService = ReadSetupRegistryString(devs, bestInfo, SPDRP_SERVICE);
        result.isWinUsbDriver = (_wcsicmp(result.driverService.c_str(), L"WinUSB") == 0);

        DWORD portAddr = 0;
        DWORD regType = 0;
        if (SetupDiGetDeviceRegistryPropertyW(
                devs, &bestInfo, SPDRP_ADDRESS, &regType,
                reinterpret_cast<BYTE*>(&portAddr), sizeof(portAddr), nullptr)) {
            result.portNumber = portAddr;
        }

        QueryParentHubSpeed(bestInfo.DevInst, result.portNumber, result);
    }

    SetupDiDestroyDeviceInfoList(devs);
    return result;
}

bool HD60SAudioInputController::Attach(IBaseFilter* captureFilter) {
    Detach();
    if (!captureFilter) {
        return false;
    }

    Microsoft::WRL::ComPtr<IKsPropertySet> ks;
    if (FAILED(captureFilter->QueryInterface(IID_PPV_ARGS(&ks))) || !ks) {
        return false;
    }

    DWORD support = 0;
    if (FAILED(ks->QuerySupported(kElgatoCustomPropertySet, kElgatoAudioInputPropertyId, &support))) {
        return false;
    }
    constexpr DWORD kRequiredSupport = KSPROPERTY_SUPPORT_GET | KSPROPERTY_SUPPORT_SET;
    if ((support & kRequiredSupport) != kRequiredSupport) {
        return false;
    }

    uint32_t raw = 0;
    DWORD returned = 0;
    if (FAILED(ks->Get(kElgatoCustomPropertySet, kElgatoAudioInputPropertyId,
                       nullptr, 0, &raw, sizeof(raw), &returned))
        || returned != sizeof(raw)) {
        return false;
    }

    HD60SAudioInput initialMode = HD60SAudioInput::Hdmi;
    if (!MapRawAudioInputValue(raw, initialMode)) {
        return false;
    }

    ksProp_ = std::move(ks);
    supported_ = true;
    verified_ = true;
    current_ = initialMode;
    return true;
}

void HD60SAudioInputController::Detach() {
    ksProp_.Reset();
    supported_ = false;
    verified_ = false;
    current_ = HD60SAudioInput::Hdmi;
}

bool HD60SAudioInputController::ReadCurrent(HD60SAudioInput& outMode) const {
    if (!ksProp_ || !supported_) {
        return false;
    }
    uint32_t raw = 0;
    DWORD returned = 0;
    if (FAILED(ksProp_->Get(kElgatoCustomPropertySet, kElgatoAudioInputPropertyId,
                            nullptr, 0, &raw, sizeof(raw), &returned))
        || returned != sizeof(raw)) {
        return false;
    }
    return MapRawAudioInputValue(raw, outMode);
}

bool HD60SAudioInputController::SetInput(HD60SAudioInput desired) {
    if (!ksProp_ || !supported_) {
        return false;
    }
    uint32_t raw = (desired == HD60SAudioInput::Analog35mm)
        ? kElgatoAudioInputValueAnalog35mm
        : kElgatoAudioInputValueHdmi;
    if (FAILED(ksProp_->Set(kElgatoCustomPropertySet, kElgatoAudioInputPropertyId,
                            nullptr, 0, &raw, sizeof(raw)))) {
        return false;
    }

    // Mandatory read-back verification after every write.
    HD60SAudioInput readback = HD60SAudioInput::Hdmi;
    if (!ReadCurrent(readback) || readback != desired) {
        verified_ = false;
        return false;
    }
    verified_ = true;
    current_ = readback;
    return true;
}
