// Native WinUSB user-space capture backend for Elgato HD60 S (Windows 11 x64 / ARM64).
// Uses native OS WinUSB (winusb.dll) with our clean-room MIT protocol & BT.656 demuxer.

#include "hd60s_winusb_backend.h"

#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <winioctl.h>
#include <usbiodef.h>
#include <usbioctl.h>

// Include <winusb.h> LAST among Windows headers because mingw-w64's <winusbio.h> includes <initguid.h>.
#include <winusb.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio_ring_buffer.h"
#include "d3d11_renderer.h"
#include "dshow_sink.h"
#include "hd60s_winusb_protocol.h"
#include "resource.h"
#include "wasapi_audio.h"

namespace {

constexpr GUID kWinUsbGuidDevInterfaceUsbDevice = {
    0xA5DCBF10, 0x6530, 0x11D2, {0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED}};

constexpr int kWinUsbTransfersInFlight = 8;
constexpr ULONG kIsochPacketsPerTransfer = 64;
constexpr ULONG kBulkTransferBytes = 262144;  // 256 KiB = 16x SuperSpeed 16 KiB bursts
constexpr int kColdInitDefaultOps = 3000;
constexpr ULONGLONG kGen2FrameFreshWindowMs = 750;
constexpr ULONGLONG kStreamStallTimeoutMs = 2000;

bool IsDisconnectWin32Error(DWORD err) {
    return err == ERROR_DEVICE_NOT_CONNECTED
        || err == ERROR_NO_SUCH_DEVICE
        || err == ERROR_BAD_COMMAND
        || err == ERROR_FILE_NOT_FOUND
        || err == ERROR_PATH_NOT_FOUND
        || err == ERROR_INVALID_HANDLE;
}

bool IsBusyWin32Error(DWORD err) {
    return err == ERROR_ACCESS_DENIED
        || err == ERROR_SHARING_VIOLATION
        || err == ERROR_BUSY;
}

std::wstring QueryDeviceInterfacePathForGuid(const GUID& interfaceGuid, const std::wstring& instanceId) {
    HDEVINFO devs = SetupDiGetClassDevsW(
        &interfaceGuid,
        instanceId.empty() ? nullptr : instanceId.c_str(),
        nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devs == INVALID_HANDLE_VALUE) {
        return {};
    }

    SP_DEVICE_INTERFACE_DATA ifData{};
    ifData.cbSize = sizeof(ifData);
    std::wstring resolvedPath;
    for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(devs, nullptr, &interfaceGuid, idx, &ifData); ++idx) {
        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailW(devs, &ifData, nullptr, 0, &needed, nullptr);
        if (needed < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
            continue;
        }
        std::vector<BYTE> buf(needed, 0);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(devs, &ifData, detail, needed, nullptr, nullptr)) {
            resolvedPath = detail->DevicePath;
            break;
        }
    }
    SetupDiDestroyDeviceInfoList(devs);
    return resolvedPath;
}

std::wstring ResolveWinUsbDeviceInterfacePath(const std::wstring& instanceId) {
    if (instanceId.empty()) {
        return {};
    }

    HDEVINFO devs = SetupDiGetClassDevsW(
        nullptr, instanceId.c_str(), nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (devs != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA devInfo{};
        devInfo.cbSize = sizeof(devInfo);
        if (SetupDiEnumDeviceInfo(devs, 0, &devInfo)) {
            HKEY hwKey = SetupDiOpenDevRegKey(devs, &devInfo, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
            if (hwKey != INVALID_HANDLE_VALUE) {
                const wchar_t* valueNames[] = {L"DeviceInterfaceGUIDs", L"DeviceInterfaceGUID"};
                for (const wchar_t* valName : valueNames) {
                    DWORD type = 0;
                    DWORD bytes = 0;
                    if (RegQueryValueExW(hwKey, valName, nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS
                        && bytes >= sizeof(wchar_t) * 38
                        && (type == REG_MULTI_SZ || type == REG_SZ)) {
                        std::wstring raw(bytes / sizeof(wchar_t), L'\0');
                        if (RegQueryValueExW(hwKey, valName, nullptr, &type,
                                             reinterpret_cast<BYTE*>(raw.data()), &bytes) == ERROR_SUCCESS) {
                            const size_t firstEnd = raw.find(L'\0');
                            std::wstring guidStr = (firstEnd == std::wstring::npos) ? raw : raw.substr(0, firstEnd);
                            GUID parsedGuid{};
                            if (!guidStr.empty() && SUCCEEDED(CLSIDFromString(guidStr.c_str(), &parsedGuid))) {
                                std::wstring found = QueryDeviceInterfacePathForGuid(parsedGuid, instanceId);
                                if (!found.empty()) {
                                    RegCloseKey(hwKey);
                                    SetupDiDestroyDeviceInfoList(devs);
                                    return found;
                                }
                            }
                        }
                    }
                }
                RegCloseKey(hwKey);
            }
        }
        SetupDiDestroyDeviceInfoList(devs);
    }

    return QueryDeviceInterfacePathForGuid(kWinUsbGuidDevInterfaceUsbDevice, instanceId);
}

bool LoadExternalColdInitFile(std::string& outText) {
    wchar_t exePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return false;
    }
    std::wstring dir(exePath, len);
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return false;
    }
    dir.resize(slash + 1);
    const std::wstring candidate = dir + L"cold-init-replay.txt";
    HANDLE hFile = CreateFileW(candidate.c_str(), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(hFile, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 8 * 1024 * 1024) {
        CloseHandle(hFile);
        return false;
    }
    outText.resize(static_cast<size_t>(sz.QuadPart));
    DWORD readBytes = 0;
    const BOOL ok = ReadFile(hFile, outText.data(), static_cast<DWORD>(outText.size()), &readBytes, nullptr);
    CloseHandle(hFile);
    if (!ok || readBytes == 0) {
        outText.clear();
        return false;
    }
    outText.resize(readBytes);
    return true;
}

class WinUsbCaptureBackend final : public ICaptureBackend, public IHD60SControlTransport {
public:
    WinUsbCaptureBackend() = default;
    ~WinUsbCaptureBackend() override {
        StopInternal();
    }

    CaptureStartResult Start(const CaptureStartOptions& opts,
                               LatestFrameMailbox& mailbox,
                               D3D11Renderer& renderer,
                               WasapiAudioEngine& audioController) override {
        Stop(audioController);

        CaptureStartResult res{};
        HD60SUsbDiagnostics diag = QueryHD60SUsbDiagnostics();
        {
            std::lock_guard<std::mutex> lock(diagMutex_);
            usbDiagnostics_ = diag;
        }

        if (!diag.connected) {
            res.failureState = CaptureSignalState::Missing;
            res.errorCode = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            res.operation = L"Game Capture HD60 S (WinUSB)";
            return res;
        }

        if (!diag.isWinUsbDriver) {
            res.failureState = CaptureSignalState::WinUsbDriverRequired;
            res.errorCode = HRESULT_FROM_WIN32(ERROR_INVALID_FUNCTION);
            res.operation = L"Se requiere controlador WinUSB (actual: "
                + (diag.driverService.empty() ? L"desconocido" : diag.driverService) + L")";
            return res;
        }

        if (diag.IsSpeedBelowSuperSpeed()) {
            res.failureState = CaptureSignalState::Usb2Limited;
            res.errorCode = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
            res.operation = L"Enlace USB 2.0 detectado (requiere USB 3.0 SuperSpeed)";
            return res;
        }

        const std::wstring interfacePath = ResolveWinUsbDeviceInterfacePath(diag.instanceId);
        if (interfacePath.empty()) {
            res.failureState = CaptureSignalState::WinUsbDriverRequired;
            res.errorCode = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            res.operation = L"Interfaz WinUSB no publicada para VID 0x0FD9";
            return res;
        }

        HANDLE devHandle = CreateFileW(interfacePath.c_str(),
                                       GENERIC_READ | GENERIC_WRITE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       nullptr,
                                       OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                                       nullptr);
        if (devHandle == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            res.errorCode = HRESULT_FROM_WIN32(err);
            if (IsBusyWin32Error(err)) {
                res.failureState = CaptureSignalState::Busy;
                res.operation = L"Capturadora ocupada por otro proceso";
            } else if (IsDisconnectWin32Error(err)) {
                res.failureState = CaptureSignalState::Missing;
                res.operation = L"Game Capture HD60 S";
            } else {
                res.failureState = CaptureSignalState::Failed;
                res.operation = L"Abrir dispositivo WinUSB";
            }
            return res;
        }

        WINUSB_INTERFACE_HANDLE winusbHandle = nullptr;
        if (!WinUsb_Initialize(devHandle, &winusbHandle)) {
            const DWORD err = GetLastError();
            CloseHandle(devHandle);
            res.errorCode = HRESULT_FROM_WIN32(err);
            res.failureState = IsBusyWin32Error(err) ? CaptureSignalState::Busy : CaptureSignalState::Failed;
            res.operation = L"WinUsb_Initialize";
            return res;
        }

        deviceHandle_ = devHandle;
        winusbHandle_ = winusbHandle;
        productId_ = diag.productId;
        notifyWindow_ = opts.window;
        backendStateMessage_ = opts.backendStateMessage;
        mailbox_ = &mailbox;
        audioRing_ = audioController.RingBuffer();
        useBulk_ = (opts.winUsbTransport == WinUsbTransportMode::Bulk);
        altInterface_ = useBulk_ ? 4 : 2;
        desiredAudioInput_.store(static_cast<uint8_t>(opts.desiredAudioInput), std::memory_order_relaxed);
        activeAudioInput_.store(static_cast<uint8_t>(HD60SAudioInput::Hdmi), std::memory_order_relaxed);
        audioInputDirty_.store(opts.applyPersistedAudioInput, std::memory_order_relaxed);
        stopping_.store(false, std::memory_order_release);
        deviceMissing_.store(false, std::memory_order_release);
        hdmiLocked_.store(false, std::memory_order_release);
        transferCount_.store(0, std::memory_order_relaxed);
        errorCount_.store(0, std::memory_order_relaxed);

        // Run Gen 1 cold-init / warm-check or Gen 2 lightweight FX3 wake before switching alt interface.
        bool bringupOk = false;
        if (productId_ == kHD60SPidGen2Rev4) {
            bringupOk = ExecuteHD60SGen2Wake(productId_, *this);
        } else {
            const char* replayPtr = nullptr;
            size_t replayLen = 0;
            std::string fallbackFile;
            if (!LoadEmbeddedColdInitReplay(replayPtr, replayLen)) {
                if (LoadExternalColdInitFile(fallbackFile)) {
                    replayPtr = fallbackFile.data();
                    replayLen = fallbackFile.size();
                }
            }
            HD60SReplayStats replayStats{};
            bringupOk = ExecuteHD60SGen1Bringup(productId_, *this, replayPtr, replayLen,
                                               kColdInitDefaultOps, &replayStats);
            std::printf("WinUSB Gen 1 bringup: ops=%d (OUT=%d IN=%d stdSkip=%d blocked=%d failed=%d)\n",
                        replayStats.executedOps, replayStats.outOps, replayStats.inOps,
                        replayStats.skippedStandardOps, replayStats.blockedOps, replayStats.failedOps);
        }

        if (!bringupOk || deviceMissing_.load(std::memory_order_acquire)) {
            const bool missing = deviceMissing_.load(std::memory_order_acquire);
            CloseWinUsbHandles();
            res.failureState = missing ? CaptureSignalState::Missing : CaptureSignalState::Failed;
            res.errorCode = HRESULT_FROM_WIN32(missing ? ERROR_DEVICE_NOT_CONNECTED : ERROR_GEN_FAILURE);
            res.operation = L"Inicializacion de protocolo HD60 S (WinUSB)";
            return res;
        }

        if (!WinUsb_SetCurrentAlternateSetting(winusbHandle_, altInterface_)) {
            const DWORD err = GetLastError();
            CloseWinUsbHandles();
            res.failureState = IsDisconnectWin32Error(err) ? CaptureSignalState::Missing : CaptureSignalState::Failed;
            res.errorCode = HRESULT_FROM_WIN32(err);
            res.operation = L"WinUsb_SetCurrentAlternateSetting";
            return res;
        }

        if (!LocateStreamPipe(useBulk_)) {
            WinUsb_SetCurrentAlternateSetting(winusbHandle_, 0);
            CloseWinUsbHandles();
            res.failureState = CaptureSignalState::Failed;
            res.errorCode = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            res.operation = L"Localizar endpoint WinUSB";
            return res;
        }

        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stopEvent_) {
            WinUsb_SetCurrentAlternateSetting(winusbHandle_, 0);
            CloseWinUsbHandles();
            res.failureState = CaptureSignalState::Failed;
            res.errorCode = E_OUTOFMEMORY;
            res.operation = L"Crear evento de parada WinUSB";
            return res;
        }

        SetupDemuxerCallbacks();

        // Apply initial CS42L51 audio input configuration before streaming starts.
        HD60SCodecAudit initAudit{};
        const HD60SAudioInput initInput = opts.applyPersistedAudioInput
            ? opts.desiredAudioInput
            : HD60SAudioInput::Hdmi;
        if (ApplyCS42L51AudioInput(productId_, *this, initInput, initAudit)) {
            analogSupported_.store(initAudit.analogSupported, std::memory_order_relaxed);
            analogVerified_.store(initAudit.verified, std::memory_order_relaxed);
            activeAudioInput_.store(static_cast<uint8_t>(initAudit.appliedInput), std::memory_order_relaxed);
        } else {
            analogSupported_.store(initAudit.analogSupported, std::memory_order_relaxed);
            analogVerified_.store(initAudit.verified, std::memory_order_relaxed);
        }
        audioInputDirty_.store(false, std::memory_order_relaxed);

        {
            std::lock_guard<std::mutex> lock(diagMutex_);
            usbDiagnostics_.usingWinUsbBackend = true;
            usbDiagnostics_.winUsbBulkActive = useBulk_;
            usbDiagnostics_.winUsbAltInterface = altInterface_;
            usbDiagnostics_.analogAudioSupported = analogSupported_.load(std::memory_order_relaxed);
            usbDiagnostics_.analogAudioVerified = analogVerified_.load(std::memory_order_relaxed);
            usbDiagnostics_.activeAudioInput = static_cast<HD60SAudioInput>(
                activeAudioInput_.load(std::memory_order_relaxed));
        }

        mailbox.ResetMetrics();
        renderer.ResetMetrics();
        audioController.ResetTelemetry();

        std::printf("WinUSB HD60 S: VID=0x%04X PID=0x%04X (%ls), velocidad=%ls, transporte=%s (alt %u), entrada=%ls (CS42L51=%d)\n",
                    diag.vendorId,
                    diag.productId,
                    HD60SGenerationLabel(diag.generation),
                    HD60SUsbSpeedLabel(diag.usbSpeed),
                    useBulk_ ? "Bulk" : "Isocrono",
                    altInterface_,
                    HD60SAudioInputLabel(static_cast<HD60SAudioInput>(activeAudioInput_.load(std::memory_order_relaxed))),
                    analogSupported_.load(std::memory_order_relaxed) ? 1 : 0);

        running_.store(true, std::memory_order_release);
        streamThread_ = std::thread(&WinUsbCaptureBackend::StreamThreadMain, this);
        controlThread_ = std::thread(&WinUsbCaptureBackend::ControlThreadMain, this);

        res.started = true;
        return res;
    }

    void Stop(WasapiAudioEngine& audioController) override {
        audioController.SetPlaybackActive(false);
        StopInternal();
    }

    bool IsRunning() const override {
        return running_.load(std::memory_order_acquire);
    }

    CapturePollResult PollSignal(const LatestFrameMailbox& mailbox,
                                 uint64_t& lastObservedFrames,
                                 ULONGLONG& lastFrameTick,
                                 CaptureSignalState currentState) override {
        CapturePollResult out{};
        if (!running_.load(std::memory_order_acquire) || deviceMissing_.load(std::memory_order_acquire)) {
            out.shouldDisconnect = true;
            out.disconnectReason = CaptureSignalState::Missing;
            return out;
        }
        if (!IsDevicePresent()) {
            out.shouldDisconnect = true;
            out.disconnectReason = CaptureSignalState::Missing;
            return out;
        }

        const ULONGLONG now = GetTickCount64();
        const uint64_t received = mailbox.ReceivedFrames();
        if (received != lastObservedFrames) {
            lastObservedFrames = received;
            lastFrameTick = now;
        }
        const bool framesStalled = (now - lastFrameTick) >= kStreamStallTimeoutMs;

        const bool locked = hdmiLocked_.load(std::memory_order_acquire);
        if (!locked || framesStalled) {
            out.nextState = CaptureSignalState::NoSignal;
        } else {
            out.nextState = CaptureSignalState::Playing;
        }
        if (currentState == CaptureSignalState::Connecting && !locked) {
            out.nextState = CaptureSignalState::NoSignal;
        }
        return out;
    }

    bool HandleBackendMessage(UINT message, CaptureSignalState& outDisconnectReason) override {
        if (message == 0 || message != backendStateMessage_) {
            return false;
        }
        if (deviceMissing_.load(std::memory_order_acquire)) {
            outDisconnectReason = CaptureSignalState::Missing;
            return true;
        }
        return false;
    }

    bool IsDevicePresent() const override {
        const HD60SUsbDiagnostics diag = QueryHD60SUsbDiagnostics();
        return diag.connected && diag.isWinUsbDriver;
    }

    bool SetAudioInput(HD60SAudioInput mode) override {
        if (!running_.load(std::memory_order_acquire) || !analogSupported_.load(std::memory_order_relaxed)) {
            return false;
        }
        desiredAudioInput_.store(static_cast<uint8_t>(mode), std::memory_order_release);
        audioInputDirty_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(diagMutex_);
            usbDiagnostics_.activeAudioInput = mode;
        }
        return true;
    }

    void RefreshUsbDiagnostics(const std::wstring& preferredDevicePath) override {
        HD60SUsbDiagnostics diag = QueryHD60SUsbDiagnostics(preferredDevicePath);
        diag.usingWinUsbBackend = true;
        diag.winUsbBulkActive = useBulk_;
        diag.winUsbAltInterface = altInterface_;
        diag.usbTransferCount = transferCount_.load(std::memory_order_relaxed);
        diag.usbErrorCount = errorCount_.load(std::memory_order_relaxed);
        diag.analogAudioSupported = analogSupported_.load(std::memory_order_relaxed);
        diag.analogAudioVerified = analogVerified_.load(std::memory_order_relaxed);
        diag.activeAudioInput = static_cast<HD60SAudioInput>(activeAudioInput_.load(std::memory_order_relaxed));
        std::lock_guard<std::mutex> lock(diagMutex_);
        usbDiagnostics_ = std::move(diag);
    }

    HD60SUsbDiagnostics GetUsbDiagnostics() const override {
        std::lock_guard<std::mutex> lock(diagMutex_);
        HD60SUsbDiagnostics copy = usbDiagnostics_;
        copy.usingWinUsbBackend = true;
        copy.winUsbBulkActive = useBulk_;
        copy.winUsbAltInterface = altInterface_;
        copy.usbTransferCount = transferCount_.load(std::memory_order_relaxed);
        copy.usbErrorCount = errorCount_.load(std::memory_order_relaxed);
        copy.analogAudioSupported = analogSupported_.load(std::memory_order_relaxed);
        copy.analogAudioVerified = analogVerified_.load(std::memory_order_relaxed);
        copy.activeAudioInput = static_cast<HD60SAudioInput>(activeAudioInput_.load(std::memory_order_relaxed));
        return copy;
    }

    bool IsWinUsbBackend() const override {
        return true;
    }

    const wchar_t* BackendName() const override {
        return useBulk_ ? L"WinUSB (Bulk alt 4)" : L"WinUSB (Isócrono alt 2)";
    }

    // IHD60SControlTransport
    bool ControlTransfer(HD60SControlPolicy policy,
                         uint8_t bRequest,
                         uint16_t wValue,
                         uint16_t wIndex,
                         uint8_t* data,
                         uint16_t len,
                         bool isIn,
                         uint32_t timeoutMs,
                         bool* outDeviceMissing) override {
        if (outDeviceMissing) {
            *outDeviceMissing = false;
        }
        if (!IsHD60SControlTransferAllowed(productId_, policy, bRequest, wValue, wIndex, data, len, isIn)) {
            return false;
        }

        std::lock_guard<std::mutex> lock(ep0Mutex_);
        if (!winusbHandle_ || stopping_.load(std::memory_order_acquire)) {
            return false;
        }

        ULONG effectiveTimeout = (timeoutMs > 0) ? timeoutMs : 250u;
        WinUsb_SetPipePolicy(winusbHandle_, 0x00, PIPE_TRANSFER_TIMEOUT,
                             sizeof(effectiveTimeout), &effectiveTimeout);

        WINUSB_SETUP_PACKET setup{};
        setup.RequestType = static_cast<UCHAR>((isIn ? 0x80u : 0x00u) | (0x02u << 5) | 0x00u);
        setup.Request = bRequest;
        setup.Value = wValue;
        setup.Index = wIndex;
        setup.Length = len;

        ULONG transferred = 0;
        const BOOL ok = WinUsb_ControlTransfer(
            winusbHandle_, setup, data, len, &transferred, nullptr);
        if (!ok) {
            const DWORD err = GetLastError();
            if (IsDisconnectWin32Error(err)) {
                deviceMissing_.store(true, std::memory_order_release);
                if (outDeviceMissing) {
                    *outDeviceMissing = true;
                }
            }
            return false;
        }
        return true;
    }

    void SleepMs(uint32_t ms) override {
        if (ms == 0) {
            return;
        }
        if (stopEvent_) {
            WaitForSingleObject(stopEvent_, ms);
        } else {
            Sleep(ms);
        }
    }

    bool ShouldStop() const override {
        return stopping_.load(std::memory_order_acquire) || deviceMissing_.load(std::memory_order_acquire);
    }

private:
    void StopInternal() {
        stopping_.store(true, std::memory_order_release);
        if (stopEvent_) {
            SetEvent(stopEvent_);
        }
        if (winusbHandle_ && pipeId_ != 0) {
            WinUsb_AbortPipe(winusbHandle_, pipeId_);
        }
        if (controlThread_.joinable()) {
            controlThread_.join();
        }
        if (streamThread_.joinable()) {
            streamThread_.join();
        }
        if (winusbHandle_) {
            WinUsb_SetCurrentAlternateSetting(winusbHandle_, 0);
        }
        CloseWinUsbHandles();
        if (stopEvent_) {
            CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
        }
        running_.store(false, std::memory_order_release);
        mailbox_ = nullptr;
        audioRing_ = nullptr;
        pipeId_ = 0;
        bytesPerInterval_ = 0;
        maxPacketSize_ = 0;
    }

    void CloseWinUsbHandles() {
        std::lock_guard<std::mutex> lock(ep0Mutex_);
        if (winusbHandle_) {
            WinUsb_Free(winusbHandle_);
            winusbHandle_ = nullptr;
        }
        if (deviceHandle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(deviceHandle_);
            deviceHandle_ = INVALID_HANDLE_VALUE;
        }
    }

    bool LocateStreamPipe(bool wantBulk) {
        USB_INTERFACE_DESCRIPTOR ifaceDesc{};
        if (!WinUsb_QueryInterfaceSettings(winusbHandle_, altInterface_, &ifaceDesc)) {
            return false;
        }
        const USBD_PIPE_TYPE targetType = wantBulk ? UsbdPipeTypeBulk : UsbdPipeTypeIsochronous;
        for (UCHAR i = 0; i < ifaceDesc.bNumEndpoints; ++i) {
            WINUSB_PIPE_INFORMATION_EX pipeEx{};
            if (!WinUsb_QueryPipeEx(winusbHandle_, altInterface_, i, &pipeEx)) {
                continue;
            }
            if (USB_ENDPOINT_DIRECTION_IN(pipeEx.PipeId) && pipeEx.PipeType == targetType) {
                pipeId_ = pipeEx.PipeId;
                maxPacketSize_ = pipeEx.MaximumPacketSize;
                bytesPerInterval_ = pipeEx.MaximumBytesPerInterval != 0
                    ? pipeEx.MaximumBytesPerInterval
                    : pipeEx.MaximumPacketSize;
                return (pipeId_ != 0) && (wantBulk || bytesPerInterval_ > 0);
            }
        }
        return false;
    }

    void SetupDemuxerCallbacks() {
        demuxer_.Reset();
        demuxer_.SetCallbacks(
            [this](const uint8_t* yuy2Data,
                   size_t byteCount,
                   int width,
                   int height,
                   int stride,
                   int aspectNum,
                   int aspectDen,
                   int64_t frameTime100ns,
                   int64_t receiveQpc) {
                (void)receiveQpc;
                lastValidFrameTick_.store(GetTickCount64(), std::memory_order_release);
                if (mailbox_) {
                    LARGE_INTEGER qpc{};
                    QueryPerformanceCounter(&qpc);
                    mailbox_->Publish(yuy2Data, byteCount, width, height, stride,
                                      aspectNum, aspectDen, frameTime100ns, qpc.QuadPart);
                }
            },
            [this](const uint8_t* pcmBytes, size_t byteCount, uint32_t sampleRateHz, bool isDiscontinuity) {
                if (audioRing_) {
                    AudioInputFormat fmt{};
                    fmt.sampleRate = sampleRateHz;
                    fmt.channels = 2;
                    fmt.bitsPerSample = 16;
                    fmt.isFloat = false;
                    audioRing_->PushPcm(pcmBytes, byteCount, fmt, isDiscontinuity);
                }
            });
    }

    void PostBackendDisconnect() {
        if (notifyWindow_ && backendStateMessage_ != 0 && IsWindow(notifyWindow_)) {
            PostMessageW(notifyWindow_, backendStateMessage_, 0, 0);
        }
    }

    void StreamThreadMain() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        if (useBulk_) {
            RunBulkStreamLoop();
        } else {
            RunIsochronousStreamLoop();
        }
        running_.store(false, std::memory_order_release);
    }

    void RunIsochronousStreamLoop() {
        struct IsoSlot {
            uint8_t* buffer = nullptr;
            WINUSB_ISOCH_BUFFER_HANDLE isochHandle = nullptr;
            std::vector<USBD_ISO_PACKET_DESCRIPTOR> packets;
            OVERLAPPED overlapped{};
            bool inFlight = false;
            bool completedSync = false;
            DWORD syncError = ERROR_SUCCESS;
        };

        const ULONG slotBytes = kIsochPacketsPerTransfer * bytesPerInterval_;
        std::vector<IsoSlot> slots(kWinUsbTransfersInFlight);
        bool initOk = (slotBytes > 0);

        for (int i = 0; i < kWinUsbTransfersInFlight && initOk; ++i) {
            auto& slot = slots[i];
            slot.buffer = static_cast<uint8_t*>(_aligned_malloc(slotBytes, 4096));
            slot.packets.resize(kIsochPacketsPerTransfer);
            slot.overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!slot.buffer || !slot.overlapped.hEvent) {
                initOk = false;
                break;
            }
            if (!WinUsb_RegisterIsochBuffer(winusbHandle_, pipeId_, slot.buffer, slotBytes, &slot.isochHandle)
                || !slot.isochHandle) {
                initOk = false;
                break;
            }
        }

        bool continueStream = false;  // Safeguard: FALSE on first transfer and after any error recovery.
        auto submitSlot = [&](IsoSlot& slot) -> bool {
            if (ShouldStop()) {
                return false;
            }
            HANDLE ev = slot.overlapped.hEvent;
            ResetEvent(ev);
            std::memset(&slot.overlapped, 0, sizeof(slot.overlapped));
            slot.overlapped.hEvent = ev;
            std::memset(slot.packets.data(), 0,
                        slot.packets.size() * sizeof(USBD_ISO_PACKET_DESCRIPTOR));
            slot.completedSync = false;
            slot.syncError = ERROR_SUCCESS;

            const BOOL ok = WinUsb_ReadIsochPipeAsap(
                slot.isochHandle,
                0,
                slotBytes,
                continueStream ? TRUE : FALSE,
                kIsochPacketsPerTransfer,
                slot.packets.data(),
                &slot.overlapped);
            continueStream = true;
            if (ok) {
                slot.inFlight = true;
                slot.completedSync = true;
                SetEvent(ev);
                return true;
            }
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                slot.inFlight = true;
                return true;
            }
            continueStream = false;
            if (IsDisconnectWin32Error(err)) {
                deviceMissing_.store(true, std::memory_order_release);
                PostBackendDisconnect();
            } else if (err != ERROR_OPERATION_ABORTED) {
                errorCount_.fetch_add(1, std::memory_order_relaxed);
            }
            return false;
        };

        if (initOk) {
            for (int i = 0; i < kWinUsbTransfersInFlight; ++i) {
                if (!submitSlot(slots[i])) {
                    break;
                }
            }

            int head = 0;
            while (!ShouldStop()) {
                IsoSlot& slot = slots[head];
                if (!slot.inFlight) {
                    if (!submitSlot(slot)) {
                        break;
                    }
                    head = (head + 1) % kWinUsbTransfersInFlight;
                    continue;
                }

                HANDLE waitHandles[2] = {stopEvent_, slot.overlapped.hEvent};
                const DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, 1000);
                if (waitRes == WAIT_OBJECT_0) {
                    break;
                }
                if (waitRes == WAIT_TIMEOUT) {
                    continue;
                }
                if (waitRes != WAIT_OBJECT_0 + 1) {
                    break;
                }

                DWORD bytesTransferred = 0;
                const BOOL got = WinUsb_GetOverlappedResult(winusbHandle_, &slot.overlapped, &bytesTransferred, FALSE);
                slot.inFlight = false;
                if (!got) {
                    const DWORD err = GetLastError();
                    if (err == ERROR_OPERATION_ABORTED || ShouldStop()) {
                        break;
                    }
                    if (IsDisconnectWin32Error(err)) {
                        deviceMissing_.store(true, std::memory_order_release);
                        PostBackendDisconnect();
                        break;
                    }
                    errorCount_.fetch_add(1, std::memory_order_relaxed);
                    continueStream = false;
                    WinUsb_ResetPipe(winusbHandle_, pipeId_);
                    if (!submitSlot(slot)) {
                        break;
                    }
                    head = (head + 1) % kWinUsbTransfersInFlight;
                    continue;
                }

                transferCount_.fetch_add(1, std::memory_order_relaxed);
                for (ULONG pktIdx = 0; pktIdx < kIsochPacketsPerTransfer; ++pktIdx) {
                    const auto& pkt = slot.packets[pktIdx];
                    if (pkt.Status != 0 && static_cast<uint32_t>(pkt.Status) != 0xC0030000u) {
                        errorCount_.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (pkt.Length > 0 && pkt.Offset + pkt.Length <= slotBytes) {
                        demuxer_.ProcessBytes(slot.buffer + pkt.Offset, pkt.Length);
                    }
                }

                if (!submitSlot(slot)) {
                    break;
                }
                head = (head + 1) % kWinUsbTransfersInFlight;
            }
        }

        // Safeguard #1: AbortPipe + drain ALL in-flight overlapped slots BEFORE UnregisterIsochBuffer.
        if (winusbHandle_ && pipeId_ != 0) {
            WinUsb_AbortPipe(winusbHandle_, pipeId_);
        }
        for (auto& slot : slots) {
            if (slot.inFlight && winusbHandle_) {
                DWORD dummy = 0;
                WinUsb_GetOverlappedResult(winusbHandle_, &slot.overlapped, &dummy, TRUE);
                slot.inFlight = false;
            }
        }
        for (auto& slot : slots) {
            if (slot.isochHandle) {
                WinUsb_UnregisterIsochBuffer(slot.isochHandle);
                slot.isochHandle = nullptr;
            }
            if (slot.overlapped.hEvent) {
                CloseHandle(slot.overlapped.hEvent);
                slot.overlapped.hEvent = nullptr;
            }
            if (slot.buffer) {
                _aligned_free(slot.buffer);
                slot.buffer = nullptr;
            }
        }
    }

    void RunBulkStreamLoop() {
        BOOL rawIo = TRUE;
        WinUsb_SetPipePolicy(winusbHandle_, pipeId_, RAW_IO, sizeof(rawIo), &rawIo);
        BOOL autoClearStall = TRUE;
        WinUsb_SetPipePolicy(winusbHandle_, pipeId_, AUTO_CLEAR_STALL, sizeof(autoClearStall), &autoClearStall);
        ULONG timeoutMs = 500;
        WinUsb_SetPipePolicy(winusbHandle_, pipeId_, PIPE_TRANSFER_TIMEOUT, sizeof(timeoutMs), &timeoutMs);

        struct BulkSlot {
            uint8_t* buffer = nullptr;
            OVERLAPPED overlapped{};
            bool inFlight = false;
        };

        std::vector<BulkSlot> slots(kWinUsbTransfersInFlight);
        bool initOk = true;
        for (int i = 0; i < kWinUsbTransfersInFlight; ++i) {
            slots[i].buffer = static_cast<uint8_t*>(_aligned_malloc(kBulkTransferBytes, 4096));
            slots[i].overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!slots[i].buffer || !slots[i].overlapped.hEvent) {
                initOk = false;
                break;
            }
        }

        auto submitSlot = [&](BulkSlot& slot) -> bool {
            if (ShouldStop()) {
                return false;
            }
            HANDLE ev = slot.overlapped.hEvent;
            ResetEvent(ev);
            std::memset(&slot.overlapped, 0, sizeof(slot.overlapped));
            slot.overlapped.hEvent = ev;

            ULONG bytesRead = 0;
            const BOOL ok = WinUsb_ReadPipe(
                winusbHandle_, pipeId_, slot.buffer, kBulkTransferBytes, &bytesRead, &slot.overlapped);
            if (ok) {
                slot.inFlight = true;
                SetEvent(ev);
                return true;
            }
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                slot.inFlight = true;
                return true;
            }
            if (IsDisconnectWin32Error(err)) {
                deviceMissing_.store(true, std::memory_order_release);
                PostBackendDisconnect();
            } else if (err != ERROR_OPERATION_ABORTED && err != ERROR_SEM_TIMEOUT) {
                errorCount_.fetch_add(1, std::memory_order_relaxed);
            }
            return false;
        };

        if (initOk) {
            for (int i = 0; i < kWinUsbTransfersInFlight; ++i) {
                if (!submitSlot(slots[i])) {
                    break;
                }
            }

            int head = 0;
            while (!ShouldStop()) {
                BulkSlot& slot = slots[head];
                if (!slot.inFlight) {
                    if (!submitSlot(slot)) {
                        break;
                    }
                    head = (head + 1) % kWinUsbTransfersInFlight;
                    continue;
                }

                HANDLE waitHandles[2] = {stopEvent_, slot.overlapped.hEvent};
                const DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, 1000);
                if (waitRes == WAIT_OBJECT_0) {
                    break;
                }
                if (waitRes == WAIT_TIMEOUT) {
                    continue;
                }
                if (waitRes != WAIT_OBJECT_0 + 1) {
                    break;
                }

                DWORD bytesTransferred = 0;
                const BOOL got = WinUsb_GetOverlappedResult(winusbHandle_, &slot.overlapped, &bytesTransferred, FALSE);
                slot.inFlight = false;
                if (!got) {
                    const DWORD err = GetLastError();
                    if (err == ERROR_OPERATION_ABORTED || ShouldStop()) {
                        break;
                    }
                    if (err == ERROR_SEM_TIMEOUT) {
                        // Idle bus timeouts without HDMI signal are NOT USB transport errors.
                        if (!submitSlot(slot)) {
                            break;
                        }
                        head = (head + 1) % kWinUsbTransfersInFlight;
                        continue;
                    }
                    if (IsDisconnectWin32Error(err) || !IsDevicePresent()) {
                        deviceMissing_.store(true, std::memory_order_release);
                        PostBackendDisconnect();
                        break;
                    }
                    errorCount_.fetch_add(1, std::memory_order_relaxed);
                    WinUsb_ResetPipe(winusbHandle_, pipeId_);
                    if (!submitSlot(slot)) {
                        break;
                    }
                    head = (head + 1) % kWinUsbTransfersInFlight;
                    continue;
                }

                transferCount_.fetch_add(1, std::memory_order_relaxed);
                if (bytesTransferred > 0 && bytesTransferred <= kBulkTransferBytes) {
                    demuxer_.ProcessBytes(slot.buffer, bytesTransferred);
                }

                if (!submitSlot(slot)) {
                    break;
                }
                head = (head + 1) % kWinUsbTransfersInFlight;
            }
        }

        if (winusbHandle_ && pipeId_ != 0) {
            WinUsb_AbortPipe(winusbHandle_, pipeId_);
        }
        for (auto& slot : slots) {
            if (slot.inFlight && winusbHandle_) {
                DWORD dummy = 0;
                WinUsb_GetOverlappedResult(winusbHandle_, &slot.overlapped, &dummy, TRUE);
                slot.inFlight = false;
            }
            if (slot.overlapped.hEvent) {
                CloseHandle(slot.overlapped.hEvent);
                slot.overlapped.hEvent = nullptr;
            }
            if (slot.buffer) {
                _aligned_free(slot.buffer);
                slot.buffer = nullptr;
            }
        }
    }

    void ControlThreadMain() {
        const bool isGen2 = (productId_ == kHD60SPidGen2Rev4);
        while (!ShouldStop()) {
            if (isGen2) {
                const ULONGLONG lastTick = lastValidFrameTick_.load(std::memory_order_acquire);
                const ULONGLONG now = GetTickCount64();
                const bool fresh = (lastTick != 0 && now >= lastTick && (now - lastTick) < kGen2FrameFreshWindowMs);
                hdmiLocked_.store(fresh, std::memory_order_release);
            } else {
                bool locked = false;
                uint8_t aspectCode = 0;
                bool missing = false;
                if (PollGen1HdmiState(productId_, *this, locked, aspectCode, missing)) {
                    hdmiLocked_.store(locked, std::memory_order_release);
                    demuxer_.SetAviAspectCode(locked ? aspectCode : 0);
                } else if (missing) {
                    deviceMissing_.store(true, std::memory_order_release);
                    PostBackendDisconnect();
                    break;
                }
            }

            for (int i = 0; i < 10 && !ShouldStop(); ++i) {
                if (audioInputDirty_.exchange(false, std::memory_order_acq_rel)) {
                    const auto desired = static_cast<HD60SAudioInput>(
                        desiredAudioInput_.load(std::memory_order_acquire));
                    HD60SCodecAudit audit{};
                    if (ApplyCS42L51AudioInput(productId_, *this, desired, audit)) {
                        analogSupported_.store(audit.analogSupported, std::memory_order_relaxed);
                        analogVerified_.store(audit.verified, std::memory_order_relaxed);
                        activeAudioInput_.store(static_cast<uint8_t>(audit.appliedInput),
                                                std::memory_order_relaxed);
                    }
                }
                if (WaitForSingleObject(stopEvent_, 50) == WAIT_OBJECT_0) {
                    break;
                }
            }
        }
    }

    mutable std::mutex diagMutex_;
    HD60SUsbDiagnostics usbDiagnostics_{};

    std::mutex ep0Mutex_;
    HANDLE deviceHandle_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE winusbHandle_ = nullptr;
    uint16_t productId_ = 0;
    UCHAR pipeId_ = 0;
    USHORT maxPacketSize_ = 0;
    ULONG bytesPerInterval_ = 0;
    bool useBulk_ = false;
    uint8_t altInterface_ = 2;

    HWND notifyWindow_ = nullptr;
    UINT backendStateMessage_ = 0;
    LatestFrameMailbox* mailbox_ = nullptr;
    AudioRingBuffer* audioRing_ = nullptr;

    HANDLE stopEvent_ = nullptr;
    std::thread streamThread_;
    std::thread controlThread_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> deviceMissing_{false};
    std::atomic<bool> hdmiLocked_{false};
    std::atomic<ULONGLONG> lastValidFrameTick_{0};
    std::atomic<uint64_t> transferCount_{0};
    std::atomic<uint64_t> errorCount_{0};

    std::atomic<bool> analogSupported_{false};
    std::atomic<bool> analogVerified_{false};
    std::atomic<uint8_t> desiredAudioInput_{static_cast<uint8_t>(HD60SAudioInput::Hdmi)};
    std::atomic<uint8_t> activeAudioInput_{static_cast<uint8_t>(HD60SAudioInput::Hdmi)};
    std::atomic<bool> audioInputDirty_{false};

    HD60SStreamDemuxer demuxer_;
};

}  // namespace

std::unique_ptr<ICaptureBackend> CreateWinUsbCaptureBackend() {
    return std::make_unique<WinUsbCaptureBackend>();
}

bool LoadEmbeddedColdInitReplay(const char*& outData, size_t& outLen) {
    outData = nullptr;
    outLen = 0;
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(IDR_HD60S_COLD_INIT), RT_RCDATA);
    if (!res) {
        return false;
    }
    const DWORD size = SizeofResource(mod, res);
    if (size == 0) {
        return false;
    }
    HGLOBAL loaded = LoadResource(mod, res);
    if (!loaded) {
        return false;
    }
    const void* ptr = LockResource(loaded);
    if (!ptr) {
        return false;
    }
    outData = static_cast<const char*>(ptr);
    outLen = static_cast<size_t>(size);
    return true;
}
