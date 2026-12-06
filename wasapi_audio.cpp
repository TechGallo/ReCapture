#include "wasapi_audio.h"

#include <audioclient.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propsys.h>
#include <rtworkq.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr DWORD kHotplugDebounceMs = 150;
constexpr DWORD kFadeOutStopDelayMs = 25;

constexpr GUID kKsSubTypePcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
constexpr GUID kKsSubTypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
constexpr PROPERTYKEY kPkeyAudioEngineDeviceFormat = {
    {0xf19f064d, 0x082c, 0x4e27, {0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c}},
    0
};

struct OutputFormatSpec {
    AudioOutputSampleFormat sampleFormat = AudioOutputSampleFormat::Float32;
    uint32_t sampleRate = 48000;
    uint16_t channels = 2;
    uint16_t bitsPerSample = 32;
    uint16_t validBitsPerSample = 32;
    bool isFloat = true;
};

bool ParseWaveFormatToOutputSpec(const WAVEFORMATEX* wf, OutputFormatSpec& out) {
    if (!wf || wf->nChannels == 0 || wf->nSamplesPerSec < 8000 || wf->nSamplesPerSec > 192000) {
        return false;
    }

    out = OutputFormatSpec{};
    out.sampleRate = wf->nSamplesPerSec;
    out.channels = wf->nChannels;
    out.bitsPerSample = wf->wBitsPerSample;

    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        if (wf->wBitsPerSample != 32) {
            return false;
        }
        out.sampleFormat = AudioOutputSampleFormat::Float32;
        out.validBitsPerSample = 32;
        out.isFloat = true;
        return true;
    }

    if (wf->wFormatTag == WAVE_FORMAT_PCM) {
        out.isFloat = false;
        if (wf->wBitsPerSample == 16) {
            out.sampleFormat = AudioOutputSampleFormat::Int16;
            out.validBitsPerSample = 16;
            return true;
        }
        if (wf->wBitsPerSample == 24) {
            out.sampleFormat = AudioOutputSampleFormat::Int24Packed;
            out.validBitsPerSample = 24;
            return true;
        }
        if (wf->wBitsPerSample == 32) {
            out.sampleFormat = AudioOutputSampleFormat::Int32;
            out.validBitsPerSample = 32;
            return true;
        }
        return false;
    }

    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        const WORD validBits = wfe->Samples.wValidBitsPerSample;
        if (IsEqualGUID(wfe->SubFormat, kKsSubTypeIeeeFloat)) {
            if (wf->wBitsPerSample != 32) {
                return false;
            }
            out.sampleFormat = AudioOutputSampleFormat::Float32;
            out.validBitsPerSample = validBits > 0 ? validBits : 32;
            out.isFloat = true;
            return true;
        }
        if (IsEqualGUID(wfe->SubFormat, kKsSubTypePcm)) {
            out.isFloat = false;
            if (wf->wBitsPerSample == 16) {
                out.sampleFormat = AudioOutputSampleFormat::Int16;
                out.validBitsPerSample = validBits > 0 ? validBits : 16;
                return true;
            }
            if (wf->wBitsPerSample == 24) {
                out.sampleFormat = AudioOutputSampleFormat::Int24Packed;
                out.validBitsPerSample = validBits > 0 ? validBits : 24;
                return true;
            }
            if (wf->wBitsPerSample == 32) {
                if (validBits == 24) {
                    out.sampleFormat = AudioOutputSampleFormat::Int24In32;
                    out.validBitsPerSample = 24;
                    return true;
                }
                if (validBits == 32 || validBits == 0) {
                    out.sampleFormat = AudioOutputSampleFormat::Int32;
                    out.validBitsPerSample = 32;
                    return true;
                }
            }
        }
    }

    return false;
}

WAVEFORMATEXTENSIBLE MakeExtensibleFormat(uint32_t sampleRate,
                                          uint16_t channels,
                                          uint16_t containerBits,
                                          uint16_t validBits,
                                          bool isFloat) {
    WAVEFORMATEXTENSIBLE wfe{};
    wfe.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wfe.Format.nChannels = channels;
    wfe.Format.nSamplesPerSec = sampleRate;
    wfe.Format.wBitsPerSample = containerBits;
    wfe.Format.nBlockAlign = static_cast<WORD>(channels * (containerBits / 8));
    wfe.Format.nAvgBytesPerSec = sampleRate * wfe.Format.nBlockAlign;
    wfe.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wfe.Samples.wValidBitsPerSample = validBits;
    wfe.dwChannelMask = (channels == 1) ? SPEAKER_FRONT_CENTER : (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
    wfe.SubFormat = isFloat ? kKsSubTypeIeeeFloat : kKsSubTypePcm;
    return wfe;
}

struct CoTaskWaveFormatGuard {
    WAVEFORMATEX* ptr = nullptr;
    ~CoTaskWaveFormatGuard() {
        if (ptr) {
            CoTaskMemFree(ptr);
        }
    }
};

struct CoTaskStrGuard {
    LPWSTR ptr = nullptr;
    ~CoTaskStrGuard() {
        if (ptr) {
            CoTaskMemFree(ptr);
        }
    }
};

struct PropVariantGuard {
    PROPVARIANT value{};
    PropVariantGuard() { PropVariantInit(&value); }
    ~PropVariantGuard() { PropVariantClear(&value); }
};

class RtwqRuntime {
public:
    bool Startup() {
        if (initialized_) {
            return true;
        }
        module_ = LoadLibraryW(L"rtworkq.dll");
        if (!module_) {
            return false;
        }

        startupFn_ = reinterpret_cast<StartupFn>(GetProcAddress(module_, "RtwqStartup"));
        shutdownFn_ = reinterpret_cast<ShutdownFn>(GetProcAddress(module_, "RtwqShutdown"));
        lockSharedFn_ = reinterpret_cast<LockSharedFn>(GetProcAddress(module_, "RtwqLockSharedWorkQueue"));
        unlockFn_ = reinterpret_cast<UnlockFn>(GetProcAddress(module_, "RtwqUnlockWorkQueue"));
        createResultFn_ = reinterpret_cast<CreateResultFn>(GetProcAddress(module_, "RtwqCreateAsyncResult"));
        putWaitingFn_ = reinterpret_cast<PutWaitingFn>(GetProcAddress(module_, "RtwqPutWaitingWorkItem"));
        cancelFn_ = reinterpret_cast<CancelFn>(GetProcAddress(module_, "RtwqCancelWorkItem"));

        if (!startupFn_ || !shutdownFn_ || !lockSharedFn_ || !unlockFn_
            || !createResultFn_ || !putWaitingFn_ || !cancelFn_) {
            CleanupLibrary();
            return false;
        }

        if (FAILED(startupFn_())) {
            CleanupLibrary();
            return false;
        }
        platformStarted_ = true;

        taskId_ = 0;
        workQueueId_ = 0;
        if (FAILED(lockSharedFn_(L"Pro Audio", 0, &taskId_, &workQueueId_))) {
            shutdownFn_();
            platformStarted_ = false;
            CleanupLibrary();
            return false;
        }

        queueLocked_ = true;
        initialized_ = true;
        return true;
    }

    void Shutdown() {
        if (queueLocked_ && unlockFn_) {
            unlockFn_(workQueueId_);
            queueLocked_ = false;
        }
        if (platformStarted_ && shutdownFn_) {
            shutdownFn_();
            platformStarted_ = false;
        }
        initialized_ = false;
        workQueueId_ = 0;
        taskId_ = 0;
        CleanupLibrary();
    }

    bool IsAvailable() const { return initialized_; }
    DWORD WorkQueueId() const { return workQueueId_; }

    HRESULT CreateAsyncResult(IUnknown* obj,
                              IRtwqAsyncCallback* callback,
                              IUnknown* state,
                              IRtwqAsyncResult** outResult) const {
        return createResultFn_ ? createResultFn_(obj, callback, state, outResult) : E_FAIL;
    }

    HRESULT PutWaitingWorkItem(HANDLE eventHandle,
                               LONG priority,
                               IRtwqAsyncResult* result,
                               RTWQWORKITEM_KEY* outKey) const {
        return putWaitingFn_ ? putWaitingFn_(eventHandle, priority, result, outKey) : E_FAIL;
    }

    HRESULT CancelWorkItem(RTWQWORKITEM_KEY key) const {
        return cancelFn_ ? cancelFn_(key) : E_FAIL;
    }

private:
    using StartupFn = HRESULT(WINAPI*)();
    using ShutdownFn = HRESULT(WINAPI*)();
    using LockSharedFn = HRESULT(WINAPI*)(const WCHAR*, LONG, DWORD*, DWORD*);
    using UnlockFn = HRESULT(WINAPI*)(DWORD);
    using CreateResultFn = HRESULT(WINAPI*)(IUnknown*, IRtwqAsyncCallback*, IUnknown*, IRtwqAsyncResult**);
    using PutWaitingFn = HRESULT(WINAPI*)(HANDLE, LONG, IRtwqAsyncResult*, RTWQWORKITEM_KEY*);
    using CancelFn = HRESULT(WINAPI*)(RTWQWORKITEM_KEY);

    void CleanupLibrary() {
        startupFn_ = nullptr;
        shutdownFn_ = nullptr;
        lockSharedFn_ = nullptr;
        unlockFn_ = nullptr;
        createResultFn_ = nullptr;
        putWaitingFn_ = nullptr;
        cancelFn_ = nullptr;
        if (module_) {
            FreeLibrary(module_);
            module_ = nullptr;
        }
    }

    HMODULE module_ = nullptr;
    StartupFn startupFn_ = nullptr;
    ShutdownFn shutdownFn_ = nullptr;
    LockSharedFn lockSharedFn_ = nullptr;
    UnlockFn unlockFn_ = nullptr;
    CreateResultFn createResultFn_ = nullptr;
    PutWaitingFn putWaitingFn_ = nullptr;
    CancelFn cancelFn_ = nullptr;
    bool platformStarted_ = false;
    bool queueLocked_ = false;
    bool initialized_ = false;
    DWORD taskId_ = 0;
    DWORD workQueueId_ = 0;
};

struct StreamPumpState {
    mutable SRWLOCK lock = SRWLOCK_INIT;
    std::atomic<bool> stopping{false};
    std::atomic<RTWQWORKITEM_KEY> workItemKey{0};
    WasapiAudioEngine::Impl* impl = nullptr;
};

}  // namespace

struct WasapiAudioEngine::Impl {
    explicit Impl(AudioRingBuffer* ringBuffer)
        : ringBuffer_(ringBuffer) {}

    bool Initialize(HWND notifyHwnd,
                    UINT stateChangedMsg,
                    const std::wstring& preferredDeviceId,
                    bool exclusiveMode);
    void Shutdown();

    void SetPlaybackActive(bool active);
    void SetVolumeAndMute(float normalizedVolume, bool muted);
    bool SelectDevice(const std::wstring& deviceId);
    bool SetExclusiveMode(bool enabled);

    std::vector<AudioOutputDeviceInfo> ListOutputDevices() const;
    std::wstring SelectedDeviceId() const;
    std::wstring ActiveDeviceName() const;
    bool IsExclusiveModeEnabled() const;
    bool IsExclusiveModeActive() const;
    bool IsUsingFallbackDevice() const;
    WasapiEngineStatus GetStatus() const;

    void OnHotplugNotification(bool forceReconfigure);
    void OnRtwqInvoke(StreamPumpState* state);

private:
    void ControlThreadMain(HANDLE readyEvent, bool* initSucceeded);
    void RefreshTopologyOnControlThread(bool forceReconfigure, const wchar_t* reason);
    bool OpenStreamForDeviceOnControlThread(const ComPtr<IMMDevice>& device,
                                            const std::wstring& deviceId,
                                            const std::wstring& deviceName,
                                            bool usingFallback);
    bool TryOpenExclusiveStream(const ComPtr<IMMDevice>& device,
                                const WAVEFORMATEX* mixFormat,
                                ComPtr<IAudioClient>& outClient,
                                OutputFormatSpec& outSpec,
                                uint32_t& outBufferFrames,
                                uint32_t& outPeriodFrames);
    bool TryOpenSharedStream(const ComPtr<IMMDevice>& device,
                             const WAVEFORMATEX* mixFormat,
                             ComPtr<IAudioClient>& outClient,
                             ComPtr<IAudioClient3>& outClient3,
                             OutputFormatSpec& outSpec,
                             uint32_t& outBufferFrames,
                             uint32_t& outPeriodFrames,
                             bool& outLowLatencyShared);
    void StartStreamPumpOnControlThread();
    void StopStreamOnControlThread();
    void MmcssPumpThreadMain();
    HRESULT PumpAudioBuffer();
    void NotifyHostStateChanged();

    AudioRingBuffer* ringBuffer_ = nullptr;
    HWND notifyHwnd_ = nullptr;
    UINT stateChangedMsg_ = 0;

    mutable SRWLOCK stateLock_ = SRWLOCK_INIT;
    std::vector<AudioOutputDeviceInfo> cachedDevices_;
    std::wstring preferredDeviceId_;
    WasapiEngineStatus status_{};
    bool exclusiveRequested_ = false;
    float volume_ = 1.0f;
    bool muted_ = false;
    bool shutdownRequested_ = false;

    std::atomic<bool> playbackDesired_{false};
    std::atomic<bool> playbackActive_{false};
    std::atomic<bool> hotplugPending_{false};
    std::atomic<bool> hotplugForceReconfigure_{false};
    std::atomic<ULONGLONG> hotplugDeadlineTick_{0};
    std::atomic<bool> pendingTopologyCommand_{false};
    std::atomic<bool> pendingRecovery_{false};
    std::atomic<bool> pendingFadeStop_{false};
    std::atomic<ULONGLONG> fadeStopDeadlineTick_{0};

    HANDLE controlWakeEvent_ = nullptr;
    std::thread controlThread_;

    // MTA control thread state only
    ComPtr<IMMDeviceEnumerator> enumerator_;
    ComPtr<IMMNotificationClient> notificationClient_;
    RtwqRuntime rtwq_;

    ComPtr<IAudioClient> audioClient_;
    ComPtr<IAudioClient3> audioClient3_;
    ComPtr<IAudioRenderClient> renderClient_;
    HANDLE sampleReadyEvent_ = nullptr;
    OutputFormatSpec outputSpec_{};
    uint32_t bufferFrameCount_ = 0;
    uint32_t enginePeriodFrames_ = 0;
    bool streamRunning_ = false;
    bool exclusiveActive_ = false;
    bool lowLatencyShared_ = false;
    std::vector<float> scratchStereo_;

    std::shared_ptr<StreamPumpState> activePumpState_;
    ComPtr<IRtwqAsyncCallback> rtwqCallback_;
    ComPtr<IRtwqAsyncResult> asyncResult_;

    HANDLE mmcssStopEvent_ = nullptr;
    std::thread mmcssThread_;
};

namespace {

class AudioEndpointNotificationClient final : public IMMNotificationClient {
public:
    explicit AudioEndpointNotificationClient(WasapiAudioEngine::Impl* impl)
        : impl_(impl) {}

    void Detach() {
        AcquireSRWLockExclusive(&lock_);
        impl_ = nullptr;
        ReleaseSRWLockExclusive(&lock_);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualGUID(riid, IID_IUnknown) || IsEqualGUID(riid, __uuidof(IMMNotificationClient))) {
            *ppvObject = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG next = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0) {
            delete this;
        }
        return next;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        Signal(false);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        Signal(false);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        Signal(false);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) {
            Signal(false);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY key) override {
        const bool isFriendlyName = IsEqualGUID(key.fmtid, PKEY_Device_FriendlyName.fmtid)
            && key.pid == PKEY_Device_FriendlyName.pid;
        const bool isEngineFormat = IsEqualGUID(key.fmtid, kPkeyAudioEngineDeviceFormat.fmtid)
            && key.pid == kPkeyAudioEngineDeviceFormat.pid;
        if (isFriendlyName || isEngineFormat) {
            Signal(isEngineFormat);
        }
        return S_OK;
    }

private:
    void Signal(bool forceReconfigure) {
        AcquireSRWLockShared(&lock_);
        if (impl_) {
            impl_->OnHotplugNotification(forceReconfigure);
        }
        ReleaseSRWLockShared(&lock_);
    }

    std::atomic<ULONG> refCount_{1};
    SRWLOCK lock_ = SRWLOCK_INIT;
    WasapiAudioEngine::Impl* impl_ = nullptr;
};

class WasapiRtwqCallback final : public IRtwqAsyncCallback {
public:
    WasapiRtwqCallback(std::shared_ptr<StreamPumpState> state, DWORD workQueueId)
        : state_(std::move(state)), workQueueId_(workQueueId) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualGUID(riid, IID_IUnknown) || IsEqualGUID(riid, __uuidof(IRtwqAsyncCallback))) {
            *ppvObject = static_cast<IRtwqAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG next = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (next == 0) {
            delete this;
        }
        return next;
    }

    HRESULT STDMETHODCALLTYPE GetParameters(DWORD* flags, DWORD* queue) override {
        if (flags) {
            *flags = 0;
        }
        if (queue) {
            *queue = workQueueId_;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Invoke(IRtwqAsyncResult*) override {
        if (!state_) {
            return S_OK;
        }
        AcquireSRWLockShared(&state_->lock);
        if (!state_->stopping.load(std::memory_order_acquire) && state_->impl != nullptr) {
            state_->impl->OnRtwqInvoke(state_.get());
        }
        ReleaseSRWLockShared(&state_->lock);
        return S_OK;
    }

private:
    std::atomic<ULONG> refCount_{1};
    std::shared_ptr<StreamPumpState> state_;
    DWORD workQueueId_ = 0;
};

std::wstring ReadDeviceFriendlyName(IMMDevice* device, const std::wstring& fallbackId) {
    if (!device) {
        return fallbackId;
    }
    ComPtr<IPropertyStore> props;
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props)) && props) {
        PropVariantGuard pv;
        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv.value))
            && pv.value.vt == VT_LPWSTR && pv.value.pwszVal && pv.value.pwszVal[0] != L'\0') {
            return pv.value.pwszVal;
        }
    }
    return fallbackId;
}

std::wstring ReadDeviceId(IMMDevice* device) {
    if (!device) {
        return L"";
    }
    CoTaskStrGuard raw;
    if (SUCCEEDED(device->GetId(&raw.ptr)) && raw.ptr) {
        return raw.ptr;
    }
    return L"";
}

struct EnumeratedEndpoint {
    std::wstring id;
    std::wstring name;
    ComPtr<IMMDevice> device;
};

std::vector<EnumeratedEndpoint> EnumerateActiveRenderEndpoints(IMMDeviceEnumerator* enumerator) {
    std::vector<EnumeratedEndpoint> result;
    if (!enumerator) {
        return result;
    }
    ComPtr<IMMDeviceCollection> collection;
    if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) || !collection) {
        return result;
    }
    UINT count = 0;
    if (FAILED(collection->GetCount(&count))) {
        return result;
    }
    result.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(collection->Item(i, &dev)) || !dev) {
            continue;
        }
        std::wstring id = ReadDeviceId(dev.Get());
        if (id.empty()) {
            continue;
        }
        std::wstring name = ReadDeviceFriendlyName(dev.Get(), id);
        result.push_back(EnumeratedEndpoint{std::move(id), std::move(name), std::move(dev)});
    }
    std::sort(result.begin(), result.end(), [](const EnumeratedEndpoint& a, const EnumeratedEndpoint& b) {
        const int cmp = CompareStringOrdinal(a.name.c_str(), -1, b.name.c_str(), -1, TRUE);
        if (cmp != CSTR_EQUAL) {
            return cmp == CSTR_LESS_THAN;
        }
        return a.id < b.id;
    });
    return result;
}

}  // namespace

bool WasapiAudioEngine::Impl::Initialize(HWND notifyHwnd,
                                         UINT stateChangedMsg,
                                         const std::wstring& preferredDeviceId,
                                         bool exclusiveMode) {
    AcquireSRWLockExclusive(&stateLock_);
    notifyHwnd_ = notifyHwnd;
    stateChangedMsg_ = stateChangedMsg;
    preferredDeviceId_ = preferredDeviceId;
    exclusiveRequested_ = exclusiveMode;
    shutdownRequested_ = false;
    cachedDevices_ = {AudioOutputDeviceInfo{L"", L"Predeterminado del sistema", true}};
    status_.exclusiveRequested = exclusiveMode;
    ReleaseSRWLockExclusive(&stateLock_);

    controlWakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!controlWakeEvent_ || !readyEvent) {
        if (controlWakeEvent_) {
            CloseHandle(controlWakeEvent_);
            controlWakeEvent_ = nullptr;
        }
        if (readyEvent) {
            CloseHandle(readyEvent);
        }
        return false;
    }

    bool initOk = false;
    controlThread_ = std::thread(&Impl::ControlThreadMain, this, readyEvent, &initOk);
    WaitForSingleObject(readyEvent, INFINITE);
    CloseHandle(readyEvent);
    return initOk;
}

void WasapiAudioEngine::Impl::Shutdown() {
    AcquireSRWLockExclusive(&stateLock_);
    const bool alreadyStopping = shutdownRequested_;
    shutdownRequested_ = true;
    ReleaseSRWLockExclusive(&stateLock_);

    if (!alreadyStopping && controlWakeEvent_) {
        SetEvent(controlWakeEvent_);
    }
    if (controlThread_.joinable()) {
        controlThread_.join();
    }
    if (controlWakeEvent_) {
        CloseHandle(controlWakeEvent_);
        controlWakeEvent_ = nullptr;
    }
}

void WasapiAudioEngine::Impl::SetPlaybackActive(bool active) {
    playbackDesired_.store(active, std::memory_order_release);
    if (active) {
        pendingFadeStop_.store(false, std::memory_order_release);
        AcquireSRWLockShared(&stateLock_);
        const float gain = NormalizedVolumeToLinearGain(volume_, muted_);
        ReleaseSRWLockShared(&stateLock_);
        ringBuffer_->SetTargetGain(gain);
        playbackActive_.store(true, std::memory_order_release);
        if (controlWakeEvent_) {
            SetEvent(controlWakeEvent_);
        }
    } else {
        ringBuffer_->SetTargetGain(0.0f);
        fadeStopDeadlineTick_.store(GetTickCount64() + kFadeOutStopDelayMs, std::memory_order_release);
        pendingFadeStop_.store(true, std::memory_order_release);
        if (controlWakeEvent_) {
            SetEvent(controlWakeEvent_);
        }
    }
}

void WasapiAudioEngine::Impl::SetVolumeAndMute(float normalizedVolume, bool muted) {
    const float clamped = std::clamp(normalizedVolume, 0.0f, 1.0f);
    AcquireSRWLockExclusive(&stateLock_);
    volume_ = clamped;
    muted_ = muted;
    ReleaseSRWLockExclusive(&stateLock_);

    const float target = playbackDesired_.load(std::memory_order_acquire)
        ? NormalizedVolumeToLinearGain(clamped, muted)
        : 0.0f;
    ringBuffer_->SetTargetGain(target);
}

bool WasapiAudioEngine::Impl::SelectDevice(const std::wstring& deviceId) {
    AcquireSRWLockExclusive(&stateLock_);
    if (shutdownRequested_) {
        ReleaseSRWLockExclusive(&stateLock_);
        return false;
    }
    preferredDeviceId_ = deviceId;
    ReleaseSRWLockExclusive(&stateLock_);

    pendingTopologyCommand_.store(true, std::memory_order_release);
    if (controlWakeEvent_) {
        SetEvent(controlWakeEvent_);
    }
    return true;
}

bool WasapiAudioEngine::Impl::SetExclusiveMode(bool enabled) {
    AcquireSRWLockExclusive(&stateLock_);
    if (shutdownRequested_) {
        ReleaseSRWLockExclusive(&stateLock_);
        return false;
    }
    if (exclusiveRequested_ == enabled) {
        ReleaseSRWLockExclusive(&stateLock_);
        return true;
    }
    exclusiveRequested_ = enabled;
    status_.exclusiveRequested = enabled;
    ReleaseSRWLockExclusive(&stateLock_);

    pendingTopologyCommand_.store(true, std::memory_order_release);
    if (controlWakeEvent_) {
        SetEvent(controlWakeEvent_);
    }
    return true;
}

std::vector<AudioOutputDeviceInfo> WasapiAudioEngine::Impl::ListOutputDevices() const {
    AcquireSRWLockShared(&stateLock_);
    auto copy = cachedDevices_;
    ReleaseSRWLockShared(&stateLock_);
    return copy;
}

std::wstring WasapiAudioEngine::Impl::SelectedDeviceId() const {
    AcquireSRWLockShared(&stateLock_);
    auto copy = preferredDeviceId_;
    ReleaseSRWLockShared(&stateLock_);
    return copy;
}

std::wstring WasapiAudioEngine::Impl::ActiveDeviceName() const {
    AcquireSRWLockShared(&stateLock_);
    std::wstring name = status_.deviceName.empty() ? L"Sistema" : status_.deviceName;
    ReleaseSRWLockShared(&stateLock_);
    return name;
}

bool WasapiAudioEngine::Impl::IsExclusiveModeEnabled() const {
    AcquireSRWLockShared(&stateLock_);
    const bool enabled = exclusiveRequested_;
    ReleaseSRWLockShared(&stateLock_);
    return enabled;
}

bool WasapiAudioEngine::Impl::IsExclusiveModeActive() const {
    AcquireSRWLockShared(&stateLock_);
    const bool active = status_.exclusiveActive;
    ReleaseSRWLockShared(&stateLock_);
    return active;
}

bool WasapiAudioEngine::Impl::IsUsingFallbackDevice() const {
    AcquireSRWLockShared(&stateLock_);
    const bool fb = status_.usingFallback;
    ReleaseSRWLockShared(&stateLock_);
    return fb;
}

WasapiEngineStatus WasapiAudioEngine::Impl::GetStatus() const {
    AcquireSRWLockShared(&stateLock_);
    auto copy = status_;
    ReleaseSRWLockShared(&stateLock_);
    return copy;
}

void WasapiAudioEngine::Impl::OnHotplugNotification(bool forceReconfigure) {
    if (forceReconfigure) {
        hotplugForceReconfigure_.store(true, std::memory_order_release);
    }
    hotplugDeadlineTick_.store(GetTickCount64() + kHotplugDebounceMs, std::memory_order_release);
    hotplugPending_.store(true, std::memory_order_release);
    if (controlWakeEvent_) {
        SetEvent(controlWakeEvent_);
    }
}

void WasapiAudioEngine::Impl::NotifyHostStateChanged() {
    AcquireSRWLockShared(&stateLock_);
    HWND hwnd = notifyHwnd_;
    UINT msg = stateChangedMsg_;
    ReleaseSRWLockShared(&stateLock_);
    if (hwnd && msg != 0 && IsWindow(hwnd)) {
        PostMessageW(hwnd, msg, 0, 0);
    }
}

void WasapiAudioEngine::Impl::ControlThreadMain(HANDLE readyEvent, bool* initSucceeded) {
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInitialized = SUCCEEDED(comHr);

    bool ok = false;
    if (comInitialized) {
        const HRESULT enumHr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator_));
        if (SUCCEEDED(enumHr) && enumerator_) {
            auto* client = new (std::nothrow) AudioEndpointNotificationClient(this);
            if (client) {
                notificationClient_.Attach(client);
                if (FAILED(enumerator_->RegisterEndpointNotificationCallback(notificationClient_.Get()))) {
                    client->Detach();
                    notificationClient_.Reset();
                }
            }
            if (!rtwq_.Startup()) {
                std::fputs("Audio: rtworkq.dll no disponible; usando respaldo MMCSS Pro Audio.\n", stderr);
            }
            RefreshTopologyOnControlThread(true, L"inicio");
            ok = true;
        }
    }

    *initSucceeded = ok;
    SetEvent(readyEvent);

    for (;;) {
        AcquireSRWLockShared(&stateLock_);
        const bool stopping = shutdownRequested_;
        ReleaseSRWLockShared(&stateLock_);
        if (stopping) {
            break;
        }

        if (pendingRecovery_.exchange(false, std::memory_order_acq_rel)) {
            RefreshTopologyOnControlThread(true, L"recuperacion de flujo");
        }

        if (pendingTopologyCommand_.exchange(false, std::memory_order_acq_rel)) {
            RefreshTopologyOnControlThread(true, L"seleccion de usuario");
        }

        if (hotplugPending_.load(std::memory_order_acquire)) {
            const ULONGLONG now = GetTickCount64();
            const ULONGLONG deadline = hotplugDeadlineTick_.load(std::memory_order_acquire);
            if (now >= deadline) {
                hotplugPending_.store(false, std::memory_order_release);
                const bool forced = hotplugForceReconfigure_.exchange(false, std::memory_order_acq_rel);
                RefreshTopologyOnControlThread(forced, L"cambio de dispositivos");
            }
        }

        if (pendingFadeStop_.load(std::memory_order_acquire)) {
            const ULONGLONG now = GetTickCount64();
            const ULONGLONG deadline = fadeStopDeadlineTick_.load(std::memory_order_acquire);
            if (now >= deadline && !playbackDesired_.load(std::memory_order_acquire)) {
                pendingFadeStop_.store(false, std::memory_order_release);
                playbackActive_.store(false, std::memory_order_release);
                if (streamRunning_ && audioClient_) {
                    StopStreamOnControlThread();
                    ringBuffer_->Reset(false);
                } else {
                    ringBuffer_->Reset(false);
                }
            }
        }

        if (playbackDesired_.load(std::memory_order_acquire) && !streamRunning_) {
            if (!audioClient_) {
                RefreshTopologyOnControlThread(true, L"reanudar reproduccion");
            } else {
                StartStreamPumpOnControlThread();
            }
        }

        DWORD waitMs = INFINITE;
        const ULONGLONG now = GetTickCount64();
        if (hotplugPending_.load(std::memory_order_acquire)) {
            const ULONGLONG deadline = hotplugDeadlineTick_.load(std::memory_order_acquire);
            waitMs = (deadline > now) ? static_cast<DWORD>((std::min<ULONGLONG>)(waitMs, deadline - now)) : 0;
        }
        if (pendingFadeStop_.load(std::memory_order_acquire)) {
            const ULONGLONG deadline = fadeStopDeadlineTick_.load(std::memory_order_acquire);
            waitMs = (deadline > now) ? static_cast<DWORD>((std::min<ULONGLONG>)(waitMs, deadline - now)) : 0;
        }

        if (waitMs > 0) {
            WaitForSingleObject(controlWakeEvent_, waitMs);
        }
    }

    StopStreamOnControlThread();
    rtwq_.Shutdown();

    if (notificationClient_) {
        auto* rawClient = static_cast<AudioEndpointNotificationClient*>(notificationClient_.Get());
        rawClient->Detach();
        if (enumerator_) {
            enumerator_->UnregisterEndpointNotificationCallback(notificationClient_.Get());
        }
        notificationClient_.Reset();
    }
    enumerator_.Reset();

    if (comInitialized) {
        CoUninitialize();
    }
}

void WasapiAudioEngine::Impl::RefreshTopologyOnControlThread(bool forceReconfigure, const wchar_t* reason) {
    if (!enumerator_) {
        return;
    }

    auto endpoints = EnumerateActiveRenderEndpoints(enumerator_.Get());

    ComPtr<IMMDevice> defaultDevice;
    std::wstring defaultId;
    if (SUCCEEDED(enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &defaultDevice)) && defaultDevice) {
        defaultId = ReadDeviceId(defaultDevice.Get());
    }

    std::vector<AudioOutputDeviceInfo> list;
    list.reserve(endpoints.size() + 1);
    list.push_back(AudioOutputDeviceInfo{L"", L"Predeterminado del sistema", true});
    for (const auto& ep : endpoints) {
        list.push_back(AudioOutputDeviceInfo{ep.id, ep.name, false});
    }

    AcquireSRWLockShared(&stateLock_);
    const std::wstring preferredId = preferredDeviceId_;
    const bool wantExclusive = exclusiveRequested_;
    const std::wstring currentId = status_.deviceId;
    const bool currentlyUsingFallback = status_.usingFallback;
    const bool currentlyExclusiveReq = status_.exclusiveRequested;
    ReleaseSRWLockShared(&stateLock_);

    const EnumeratedEndpoint* chosen = nullptr;
    bool usingFallback = false;

    if (!preferredId.empty()) {
        for (const auto& ep : endpoints) {
            if (ep.id == preferredId) {
                chosen = &ep;
                break;
            }
        }
        if (!chosen) {
            usingFallback = true;
        }
    }

    if (!chosen && !defaultId.empty()) {
        for (const auto& ep : endpoints) {
            if (ep.id == defaultId) {
                chosen = &ep;
                break;
            }
        }
    }
    if (!chosen && !endpoints.empty()) {
        chosen = &endpoints.front();
    }

    if (!chosen) {
        StopStreamOnControlThread();
        AcquireSRWLockExclusive(&stateLock_);
        cachedDevices_ = std::move(list);
        status_ = WasapiEngineStatus{};
        status_.exclusiveRequested = wantExclusive;
        status_.usingFallback = !preferredId.empty();
        status_.usingRtwq = rtwq_.IsAvailable();
        ReleaseSRWLockExclusive(&stateLock_);
        NotifyHostStateChanged();
        return;
    }

    const bool targetChanged = (chosen->id != currentId);
    const bool fallbackChanged = (usingFallback != currentlyUsingFallback);
    const bool exclusiveChanged = (wantExclusive != currentlyExclusiveReq);
    const bool needOpen = forceReconfigure || !audioClient_ || targetChanged || exclusiveChanged;

    if (needOpen) {
        const std::wstring prevName = ActiveDeviceName();
        StopStreamOnControlThread();
        if (OpenStreamForDeviceOnControlThread(chosen->device, chosen->id, chosen->name, usingFallback)) {
            if (usingFallback && prevName != chosen->name) {
                std::fwprintf(stderr,
                              L"Audio WASAPI: dispositivo fijado desconectado; fallback al predeterminado: %ls.\n",
                              chosen->name.c_str());
            } else if (!preferredId.empty() && !usingFallback && currentlyUsingFallback) {
                std::fwprintf(stderr,
                              L"Audio WASAPI: dispositivo fijado reconectado automaticamente: %ls.\n",
                              chosen->name.c_str());
            } else {
                std::fwprintf(stderr,
                              L"Audio WASAPI (%ls): %ls (%ls, %u Hz, %u ch, %u bits, periodo %u/%u muestras, %ls).\n",
                              reason,
                              chosen->name.c_str(),
                              exclusiveActive_ ? L"Exclusivo" : (lowLatencyShared_ ? L"IAudioClient3" : L"Compartido"),
                              outputSpec_.sampleRate,
                              outputSpec_.channels,
                              outputSpec_.validBitsPerSample,
                              enginePeriodFrames_,
                              bufferFrameCount_,
                              rtwq_.IsAvailable() ? L"RTWQ Pro Audio" : L"MMCSS Pro Audio");
            }
            if (playbackDesired_.load(std::memory_order_acquire)) {
                StartStreamPumpOnControlThread();
            }
        }
    } else if (fallbackChanged) {
        AcquireSRWLockExclusive(&stateLock_);
        status_.usingFallback = usingFallback;
        ReleaseSRWLockExclusive(&stateLock_);
    }

    AcquireSRWLockExclusive(&stateLock_);
    cachedDevices_ = std::move(list);
    ReleaseSRWLockExclusive(&stateLock_);
    NotifyHostStateChanged();
}

bool WasapiAudioEngine::Impl::TryOpenExclusiveStream(const ComPtr<IMMDevice>& device,
                                                     const WAVEFORMATEX* mixFormat,
                                                     ComPtr<IAudioClient>& outClient,
                                                     OutputFormatSpec& outSpec,
                                                     uint32_t& outBufferFrames,
                                                     uint32_t& outPeriodFrames) {
    if (!device) {
        return false;
    }

    std::vector<WAVEFORMATEXTENSIBLE> candidates;
    candidates.push_back(MakeExtensibleFormat(48000, 2, 32, 32, true));
    candidates.push_back(MakeExtensibleFormat(48000, 2, 32, 24, false));
    candidates.push_back(MakeExtensibleFormat(48000, 2, 16, 16, false));
    if (mixFormat && mixFormat->nSamplesPerSec != 48000 && mixFormat->nSamplesPerSec >= 8000) {
        candidates.push_back(MakeExtensibleFormat(mixFormat->nSamplesPerSec, 2, 32, 32, true));
        candidates.push_back(MakeExtensibleFormat(mixFormat->nSamplesPerSec, 2, 32, 24, false));
        candidates.push_back(MakeExtensibleFormat(mixFormat->nSamplesPerSec, 2, 16, 16, false));
    }

    ComPtr<IAudioClient> probeClient;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(probeClient.GetAddressOf())))
        || !probeClient) {
        return false;
    }

    const WAVEFORMATEX* selectedFmt = nullptr;
    WAVEFORMATEXTENSIBLE chosenCandidate{};
    for (const auto& cand : candidates) {
        if (probeClient->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &cand.Format, nullptr) == S_OK) {
            chosenCandidate = cand;
            selectedFmt = &chosenCandidate.Format;
            break;
        }
    }
    if (!selectedFmt && mixFormat
        && probeClient->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, mixFormat, nullptr) == S_OK) {
        selectedFmt = mixFormat;
    }
    if (!selectedFmt) {
        return false;
    }

    OutputFormatSpec spec{};
    if (!ParseWaveFormatToOutputSpec(selectedFmt, spec)) {
        return false;
    }

    REFERENCE_TIME defaultPeriodHns = 100000;
    REFERENCE_TIME minPeriodHns = 100000;
    if (FAILED(probeClient->GetDevicePeriod(&defaultPeriodHns, &minPeriodHns)) || minPeriodHns <= 0) {
        minPeriodHns = defaultPeriodHns > 0 ? defaultPeriodHns : 100000;
    }

    HRESULT hr = probeClient->Initialize(
        AUDCLNT_SHAREMODE_EXCLUSIVE,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        minPeriodHns,
        minPeriodHns,
        selectedFmt,
        nullptr);

    if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
        UINT32 alignedFrames = 0;
        if (SUCCEEDED(probeClient->GetBufferSize(&alignedFrames)) && alignedFrames > 0) {
            const REFERENCE_TIME alignedHns = static_cast<REFERENCE_TIME>(
                (10000.0 * 1000.0 / static_cast<double>(selectedFmt->nSamplesPerSec)
                 * static_cast<double>(alignedFrames)) + 0.5);
            probeClient.Reset();
            if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                           reinterpret_cast<void**>(probeClient.GetAddressOf())))
                && probeClient) {
                hr = probeClient->Initialize(
                    AUDCLNT_SHAREMODE_EXCLUSIVE,
                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                    alignedHns,
                    alignedHns,
                    selectedFmt,
                    nullptr);
            }
        }
    }

    if (FAILED(hr)) {
        return false;
    }

    UINT32 bufFrames = 0;
    if (FAILED(probeClient->GetBufferSize(&bufFrames)) || bufFrames == 0) {
        return false;
    }

    outClient = std::move(probeClient);
    outSpec = spec;
    outBufferFrames = bufFrames;
    outPeriodFrames = bufFrames;
    return true;
}

bool WasapiAudioEngine::Impl::TryOpenSharedStream(const ComPtr<IMMDevice>& device,
                                                  const WAVEFORMATEX* mixFormat,
                                                  ComPtr<IAudioClient>& outClient,
                                                  ComPtr<IAudioClient3>& outClient3,
                                                  OutputFormatSpec& outSpec,
                                                  uint32_t& outBufferFrames,
                                                  uint32_t& outPeriodFrames,
                                                  bool& outLowLatencyShared) {
    if (!device || !mixFormat) {
        return false;
    }

    OutputFormatSpec spec{};
    if (!ParseWaveFormatToOutputSpec(mixFormat, spec)) {
        return false;
    }

    outLowLatencyShared = false;
    ComPtr<IAudioClient3> client3;
    HRESULT hr = device->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(client3.GetAddressOf()));
    if (SUCCEEDED(hr) && client3) {
        UINT32 defaultPeriod = 0;
        UINT32 fundamentalPeriod = 0;
        UINT32 minPeriod = 0;
        UINT32 maxPeriod = 0;
        if (SUCCEEDED(client3->GetSharedModeEnginePeriod(
                mixFormat, &defaultPeriod, &fundamentalPeriod, &minPeriod, &maxPeriod))
            && defaultPeriod > 0) {
            const UINT32 chosenMin = (minPeriod > 0) ? minPeriod : defaultPeriod;
            hr = client3->InitializeSharedAudioStream(
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK, chosenMin, mixFormat, nullptr);

            if (FAILED(hr)
                && (hr == AUDCLNT_E_INVALID_DEVICE_PERIOD || hr == AUDCLNT_E_UNSUPPORTED_FORMAT
                    || chosenMin < defaultPeriod)) {
                client3.Reset();
                if (SUCCEEDED(device->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr,
                                               reinterpret_cast<void**>(client3.GetAddressOf())))
                    && client3) {
                    hr = client3->InitializeSharedAudioStream(
                        AUDCLNT_STREAMFLAGS_EVENTCALLBACK, defaultPeriod, mixFormat, nullptr);
                    if (SUCCEEDED(hr)) {
                        outPeriodFrames = defaultPeriod;
                    }
                }
            } else if (SUCCEEDED(hr)) {
                outPeriodFrames = chosenMin;
            }

            if (SUCCEEDED(hr) && client3) {
                ComPtr<IAudioClient> baseClient;
                if (SUCCEEDED(client3.As(&baseClient)) && baseClient) {
                    UINT32 bufFrames = 0;
                    if (SUCCEEDED(baseClient->GetBufferSize(&bufFrames)) && bufFrames > 0) {
                        outClient = std::move(baseClient);
                        outClient3 = std::move(client3);
                        outSpec = spec;
                        outBufferFrames = bufFrames;
                        if (outPeriodFrames == 0) {
                            outPeriodFrames = bufFrames;
                        }
                        outLowLatencyShared = true;
                        return true;
                    }
                }
            }
        }
    }

    // Fallback to standard IAudioClient shared event-driven stream.
    ComPtr<IAudioClient> client;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(client.GetAddressOf())))
        || !client) {
        return false;
    }

    hr = client->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        0,
        0,
        mixFormat,
        nullptr);
    if (FAILED(hr)) {
        return false;
    }

    UINT32 bufFrames = 0;
    if (FAILED(client->GetBufferSize(&bufFrames)) || bufFrames == 0) {
        return false;
    }

    REFERENCE_TIME defaultPeriodHns = 100000;
    REFERENCE_TIME minPeriodHns = 100000;
    uint32_t periodFrames = bufFrames;
    if (SUCCEEDED(client->GetDevicePeriod(&defaultPeriodHns, &minPeriodHns)) && defaultPeriodHns > 0) {
        periodFrames = static_cast<uint32_t>(
            std::max<long>(16L, std::lround(static_cast<double>(defaultPeriodHns) * spec.sampleRate / 10000000.0)));
    }

    outClient = std::move(client);
    outClient3.Reset();
    outSpec = spec;
    outBufferFrames = bufFrames;
    outPeriodFrames = periodFrames;
    outLowLatencyShared = false;
    return true;
}

bool WasapiAudioEngine::Impl::OpenStreamForDeviceOnControlThread(const ComPtr<IMMDevice>& device,
                                                                 const std::wstring& deviceId,
                                                                 const std::wstring& deviceName,
                                                                 bool usingFallback) {
    if (!device) {
        return false;
    }

    ComPtr<IAudioClient> tempClient;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(tempClient.GetAddressOf())))
        || !tempClient) {
        return false;
    }

    CoTaskWaveFormatGuard mixFmt;
    if (FAILED(tempClient->GetMixFormat(&mixFmt.ptr)) || !mixFmt.ptr) {
        return false;
    }
    tempClient.Reset();

    AcquireSRWLockShared(&stateLock_);
    const bool wantExclusive = exclusiveRequested_;
    ReleaseSRWLockShared(&stateLock_);

    ComPtr<IAudioClient> client;
    ComPtr<IAudioClient3> client3;
    OutputFormatSpec spec{};
    uint32_t bufFrames = 0;
    uint32_t periodFrames = 0;
    bool exclActive = false;
    bool lowLatShared = false;

    if (wantExclusive) {
        if (TryOpenExclusiveStream(device, mixFmt.ptr, client, spec, bufFrames, periodFrames)) {
            exclActive = true;
        } else {
            std::fwprintf(stderr,
                          L"Audio WASAPI: modo exclusivo rechazado en '%ls'; fallback silencioso a modo compartido.\n",
                          deviceName.c_str());
        }
    }

    if (!client) {
        if (!TryOpenSharedStream(
                device, mixFmt.ptr, client, client3, spec, bufFrames, periodFrames, lowLatShared)) {
            return false;
        }
    }

    HANDLE readyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!readyEvent) {
        return false;
    }
    if (FAILED(client->SetEventHandle(readyEvent))) {
        CloseHandle(readyEvent);
        return false;
    }

    ComPtr<IAudioRenderClient> renderClient;
    if (FAILED(client->GetService(IID_PPV_ARGS(&renderClient))) || !renderClient) {
        CloseHandle(readyEvent);
        return false;
    }

    audioClient_ = std::move(client);
    audioClient3_ = std::move(client3);
    renderClient_ = std::move(renderClient);
    sampleReadyEvent_ = readyEvent;
    outputSpec_ = spec;
    bufferFrameCount_ = bufFrames;
    enginePeriodFrames_ = periodFrames;
    exclusiveActive_ = exclActive;
    lowLatencyShared_ = lowLatShared;
    scratchStereo_.assign(static_cast<size_t>(bufFrames) * 2u, 0.0f);

    ringBuffer_->SetOutputFormat(spec.sampleRate, periodFrames);

    AcquireSRWLockExclusive(&stateLock_);
    status_.deviceId = deviceId;
    status_.deviceName = deviceName;
    status_.initialized = true;
    status_.running = false;
    status_.usingFallback = usingFallback;
    status_.exclusiveRequested = wantExclusive;
    status_.exclusiveActive = exclActive;
    status_.usingLowLatencyShared = lowLatShared;
    status_.usingRtwq = rtwq_.IsAvailable();
    status_.sampleRate = spec.sampleRate;
    status_.channels = spec.channels;
    status_.bitsPerSample = spec.bitsPerSample;
    status_.validBitsPerSample = spec.validBitsPerSample;
    status_.isFloat = spec.isFloat;
    status_.enginePeriodFrames = periodFrames;
    status_.bufferFrames = bufFrames;
    ReleaseSRWLockExclusive(&stateLock_);
    return true;
}

void WasapiAudioEngine::Impl::StartStreamPumpOnControlThread() {
    if (streamRunning_ || !audioClient_ || !renderClient_ || !sampleReadyEvent_) {
        return;
    }

    // Pre-fill initial buffer with silence so Start() begins cleanly with zero glitches.
    BYTE* initData = nullptr;
    if (SUCCEEDED(renderClient_->GetBuffer(bufferFrameCount_, &initData))) {
        renderClient_->ReleaseBuffer(bufferFrameCount_, AUDCLNT_BUFFERFLAGS_SILENT);
    }

    if (rtwq_.IsAvailable()) {
        auto state = std::make_shared<StreamPumpState>();
        state->impl = this;

        auto* cb = new (std::nothrow) WasapiRtwqCallback(state, rtwq_.WorkQueueId());
        if (!cb) {
            return;
        }
        ComPtr<IRtwqAsyncCallback> cbPtr;
        cbPtr.Attach(cb);

        ComPtr<IRtwqAsyncResult> asyncRes;
        if (SUCCEEDED(rtwq_.CreateAsyncResult(nullptr, cbPtr.Get(), nullptr, &asyncRes)) && asyncRes) {
            activePumpState_ = std::move(state);
            rtwqCallback_ = std::move(cbPtr);
            asyncResult_ = std::move(asyncRes);

            RTWQWORKITEM_KEY key = 0;
            if (SUCCEEDED(rtwq_.PutWaitingWorkItem(sampleReadyEvent_, 0, asyncResult_.Get(), &key))) {
                activePumpState_->workItemKey.store(key, std::memory_order_release);
                if (SUCCEEDED(audioClient_->Start())) {
                    streamRunning_ = true;
                    AcquireSRWLockExclusive(&stateLock_);
                    status_.running = true;
                    status_.usingRtwq = true;
                    ReleaseSRWLockExclusive(&stateLock_);
                    return;
                }
            }
            StopStreamOnControlThread();
            return;
        }
    }

    // Fallback: dedicated MMCSS Pro Audio thread.
    mmcssStopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!mmcssStopEvent_) {
        return;
    }
    if (FAILED(audioClient_->Start())) {
        CloseHandle(mmcssStopEvent_);
        mmcssStopEvent_ = nullptr;
        return;
    }
    streamRunning_ = true;
    mmcssThread_ = std::thread(&Impl::MmcssPumpThreadMain, this);
    AcquireSRWLockExclusive(&stateLock_);
    status_.running = true;
    status_.usingRtwq = false;
    ReleaseSRWLockExclusive(&stateLock_);
}

void WasapiAudioEngine::Impl::StopStreamOnControlThread() {
    // Safeguard #1: Signal stopping, cancel queued RTWQ item, and drain in-flight callbacks
    // under exclusive pump lock BEFORE stopping audioClient_ or releasing COM interfaces.
    if (activePumpState_) {
        activePumpState_->stopping.store(true, std::memory_order_release);
        const RTWQWORKITEM_KEY key = activePumpState_->workItemKey.exchange(0, std::memory_order_acq_rel);
        if (key != 0 && rtwq_.IsAvailable()) {
            rtwq_.CancelWorkItem(key);
        }
        AcquireSRWLockExclusive(&activePumpState_->lock);
        activePumpState_->impl = nullptr;
        ReleaseSRWLockExclusive(&activePumpState_->lock);
        const RTWQWORKITEM_KEY leftoverKey = activePumpState_->workItemKey.exchange(0, std::memory_order_acq_rel);
        if (leftoverKey != 0 && rtwq_.IsAvailable()) {
            rtwq_.CancelWorkItem(leftoverKey);
        }
    }

    if (mmcssStopEvent_) {
        SetEvent(mmcssStopEvent_);
    }
    if (mmcssThread_.joinable()) {
        mmcssThread_.join();
    }
    if (mmcssStopEvent_) {
        CloseHandle(mmcssStopEvent_);
        mmcssStopEvent_ = nullptr;
    }

    if (audioClient_) {
        if (streamRunning_) {
            audioClient_->Stop();
        }
        audioClient_->Reset();
    }
    streamRunning_ = false;

    asyncResult_.Reset();
    rtwqCallback_.Reset();
    activePumpState_.reset();

    renderClient_.Reset();
    audioClient3_.Reset();
    audioClient_.Reset();

    if (sampleReadyEvent_) {
        CloseHandle(sampleReadyEvent_);
        sampleReadyEvent_ = nullptr;
    }

    exclusiveActive_ = false;
    lowLatencyShared_ = false;

    AcquireSRWLockExclusive(&stateLock_);
    status_.running = false;
    ReleaseSRWLockExclusive(&stateLock_);
}

void WasapiAudioEngine::Impl::OnRtwqInvoke(StreamPumpState* state) {
    state->workItemKey.store(0, std::memory_order_release);
    if (state->stopping.load(std::memory_order_acquire)) {
        return;
    }

    const HRESULT hr = PumpAudioBuffer();
    if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING || FAILED(hr)) {
        pendingRecovery_.store(true, std::memory_order_release);
        if (controlWakeEvent_) {
            SetEvent(controlWakeEvent_);
        }
        return;
    }

    if (state->stopping.load(std::memory_order_acquire)) {
        return;
    }

    RTWQWORKITEM_KEY nextKey = 0;
    const HRESULT armHr = rtwq_.PutWaitingWorkItem(sampleReadyEvent_, 0, asyncResult_.Get(), &nextKey);
    if (SUCCEEDED(armHr)) {
        state->workItemKey.store(nextKey, std::memory_order_release);
    }
}

void WasapiAudioEngine::Impl::MmcssPumpThreadMain() {
    DWORD taskIndex = 0;
    HANDLE avrtHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    if (avrtHandle) {
        AvSetMmThreadPriority(avrtHandle, AVRT_PRIORITY_CRITICAL);
    }

    const HANDLE handles[2] = {mmcssStopEvent_, sampleReadyEvent_};
    for (;;) {
        const DWORD waitRes = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (waitRes == WAIT_OBJECT_0 || waitRes == WAIT_FAILED) {
            break;
        }
        if (waitRes == WAIT_OBJECT_0 + 1) {
            const HRESULT hr = PumpAudioBuffer();
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING || FAILED(hr)) {
                pendingRecovery_.store(true, std::memory_order_release);
                if (controlWakeEvent_) {
                    SetEvent(controlWakeEvent_);
                }
                break;
            }
        }
    }

    if (avrtHandle) {
        AvRevertMmThreadCharacteristics(avrtHandle);
    }
}

HRESULT WasapiAudioEngine::Impl::PumpAudioBuffer() {
    if (!audioClient_ || !renderClient_ || bufferFrameCount_ == 0) {
        return E_FAIL;
    }

    // Safeguard #2: In event-driven exclusive mode, write full bufferFrameCount_ per event
    // instead of subtracting GetCurrentPadding() (which fails or glitches on many drivers).
    UINT32 framesToWrite = bufferFrameCount_;
    if (!exclusiveActive_) {
        UINT32 paddingFrames = 0;
        const HRESULT padHr = audioClient_->GetCurrentPadding(&paddingFrames);
        if (FAILED(padHr)) {
            return padHr;
        }
        if (paddingFrames >= bufferFrameCount_) {
            return S_OK;
        }
        framesToWrite = bufferFrameCount_ - paddingFrames;
    }

    BYTE* dstData = nullptr;
    const HRESULT bufHr = renderClient_->GetBuffer(framesToWrite, &dstData);
    if (FAILED(bufHr)) {
        return bufHr;
    }

    if (!playbackActive_.load(std::memory_order_acquire)) {
        return renderClient_->ReleaseBuffer(framesToWrite, AUDCLNT_BUFFERFLAGS_SILENT);
    }

    const bool hasAudio = ringBuffer_->RenderStereoFloat(scratchStereo_.data(), framesToWrite);
    if (!hasAudio) {
        return renderClient_->ReleaseBuffer(framesToWrite, AUDCLNT_BUFFERFLAGS_SILENT);
    }

    PackStereoFloatToOutput(
        scratchStereo_.data(), framesToWrite, dstData, outputSpec_.channels, outputSpec_.sampleFormat);
    return renderClient_->ReleaseBuffer(framesToWrite, 0);
}

WasapiAudioEngine::WasapiAudioEngine() = default;

WasapiAudioEngine::~WasapiAudioEngine() {
    Shutdown();
}

bool WasapiAudioEngine::Initialize(HWND notifyHwnd,
                                   UINT stateChangedMsg,
                                   const std::wstring& preferredDeviceId,
                                   bool exclusiveMode) {
    Shutdown();
    impl_ = std::make_unique<Impl>(&ringBuffer_);
    return impl_->Initialize(notifyHwnd, stateChangedMsg, preferredDeviceId, exclusiveMode);
}

void WasapiAudioEngine::Shutdown() {
    if (impl_) {
        impl_->Shutdown();
        impl_.reset();
    }
}

void WasapiAudioEngine::SetPlaybackActive(bool active) {
    if (impl_) {
        impl_->SetPlaybackActive(active);
    }
}

void WasapiAudioEngine::ResetTelemetry() {
    ringBuffer_.ResetTelemetry();
}

AudioTelemetrySnapshot WasapiAudioEngine::GetTelemetry() const {
    return ringBuffer_.GetTelemetry();
}

WasapiEngineStatus WasapiAudioEngine::GetStatus() const {
    return impl_ ? impl_->GetStatus() : WasapiEngineStatus{};
}

std::vector<AudioOutputDeviceInfo> WasapiAudioEngine::ListOutputDevices() const {
    if (impl_) {
        return impl_->ListOutputDevices();
    }
    return {AudioOutputDeviceInfo{L"", L"Predeterminado del sistema", true}};
}

std::wstring WasapiAudioEngine::SelectedDeviceId() const {
    return impl_ ? impl_->SelectedDeviceId() : L"";
}

std::wstring WasapiAudioEngine::ActiveDeviceName() const {
    return impl_ ? impl_->ActiveDeviceName() : L"Sistema";
}

bool WasapiAudioEngine::SelectDevice(const std::wstring& deviceId) {
    return impl_ ? impl_->SelectDevice(deviceId) : false;
}

void WasapiAudioEngine::SetVolumeAndMute(float normalizedVolume, bool muted) {
    if (impl_) {
        impl_->SetVolumeAndMute(normalizedVolume, muted);
    } else {
        ringBuffer_.SetTargetGain(NormalizedVolumeToLinearGain(normalizedVolume, muted));
    }
}

bool WasapiAudioEngine::IsExclusiveModeEnabled() const {
    return impl_ ? impl_->IsExclusiveModeEnabled() : false;
}

bool WasapiAudioEngine::IsExclusiveModeActive() const {
    return impl_ ? impl_->IsExclusiveModeActive() : false;
}

bool WasapiAudioEngine::SetExclusiveMode(bool enabled) {
    return impl_ ? impl_->SetExclusiveMode(enabled) : false;
}

bool WasapiAudioEngine::IsUsingFallbackDevice() const {
    return impl_ ? impl_->IsUsingFallbackDevice() : false;
}
