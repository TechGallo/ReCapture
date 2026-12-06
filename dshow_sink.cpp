#include "dshow_sink.h"
#include "audio_ring_buffer.h"

#include <dvdmedia.h>
#include <mmreg.h>

#include <cstring>
#include <cwchar>
#include <new>

namespace {

void FreeMediaTypeFields(AM_MEDIA_TYPE& mt) {
    if (mt.cbFormat != 0 && mt.pbFormat != nullptr) {
        CoTaskMemFree(mt.pbFormat);
        mt.cbFormat = 0;
        mt.pbFormat = nullptr;
    }
    if (mt.pUnk != nullptr) {
        mt.pUnk->Release();
        mt.pUnk = nullptr;
    }
}

HRESULT CopyMediaTypeFields(AM_MEDIA_TYPE& dst, const AM_MEDIA_TYPE& src) {
    dst = src;
    dst.pbFormat = nullptr;
    dst.pUnk = nullptr;
    if (src.cbFormat > 0 && src.pbFormat != nullptr) {
        dst.pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(src.cbFormat));
        if (!dst.pbFormat) {
            dst.cbFormat = 0;
            return E_OUTOFMEMORY;
        }
        std::memcpy(dst.pbFormat, src.pbFormat, src.cbFormat);
    } else {
        dst.cbFormat = 0;
    }
    if (src.pUnk != nullptr) {
        dst.pUnk = src.pUnk;
        dst.pUnk->AddRef();
    }
    return S_OK;
}

struct ParsedYuy2Format {
    int width = 0;
    int height = 0;
    int bufferWidth = 0;
    int bufferHeight = 0;
    int stride = 0;
    int srcLeft = 0;
    int srcTop = 0;
    int aspectNum = 0;
    int aspectDen = 0;
    int64_t frameTime = 0;
};

bool AreSameComObject(IUnknown* a, IUnknown* b) {
    if (a == b) {
        return a != nullptr;
    }
    if (!a || !b) {
        return false;
    }
    Microsoft::WRL::ComPtr<IUnknown> unkA;
    Microsoft::WRL::ComPtr<IUnknown> unkB;
    if (FAILED(a->QueryInterface(IID_PPV_ARGS(&unkA)))
        || FAILED(b->QueryInterface(IID_PPV_ARGS(&unkB)))) {
        return false;
    }
    return unkA.Get() == unkB.Get();
}

bool ParseYuy2Format(const AM_MEDIA_TYPE& mt, ParsedYuy2Format& out) {
    if (mt.majortype != MEDIATYPE_Video || mt.subtype != MEDIASUBTYPE_YUY2 || !mt.pbFormat) {
        return false;
    }

    const BITMAPINFOHEADER* bih = nullptr;
    RECT rcSource{};
    int64_t avgTimePerFrame = 0;
    DWORD pictAspectX = 0;
    DWORD pictAspectY = 0;

    if (mt.formattype == FORMAT_VideoInfo && mt.cbFormat >= sizeof(VIDEOINFOHEADER)) {
        const auto& vih = *reinterpret_cast<const VIDEOINFOHEADER*>(mt.pbFormat);
        bih = &vih.bmiHeader;
        rcSource = vih.rcSource;
        avgTimePerFrame = vih.AvgTimePerFrame;
    } else if (mt.formattype == FORMAT_VideoInfo2 && mt.cbFormat >= sizeof(VIDEOINFOHEADER2)) {
        const auto& vih2 = *reinterpret_cast<const VIDEOINFOHEADER2*>(mt.pbFormat);
        bih = &vih2.bmiHeader;
        rcSource = vih2.rcSource;
        avgTimePerFrame = vih2.AvgTimePerFrame;
        pictAspectX = vih2.dwPictAspectRatioX;
        pictAspectY = vih2.dwPictAspectRatioY;
    } else {
        return false;
    }

    const int surfW = bih->biWidth < 0 ? -bih->biWidth : bih->biWidth;
    const int surfH = bih->biHeight < 0 ? -bih->biHeight : bih->biHeight;
    if (surfW < 2 || (surfW % 2) != 0 || surfH < 2) {
        return false;
    }

    // Separate surface row stride from visible rcSource dimensions so downscaling within a
    // larger allocator never miscalculates YUY2 row pitch.
    const int minSurfStride = surfW * 2;
    int surfStride = minSurfStride;
    if (bih->biSizeImage >= static_cast<DWORD>(minSurfStride) * static_cast<DWORD>(surfH)
        && (bih->biSizeImage % static_cast<DWORD>(surfH)) == 0) {
        const int candidate = static_cast<int>(bih->biSizeImage / static_cast<DWORD>(surfH));
        if (candidate >= minSurfStride) {
            surfStride = candidate;
        }
    }

    int visLeft = 0;
    int visTop = 0;
    int visW = surfW;
    int visH = surfH;
    if (rcSource.right > rcSource.left && rcSource.bottom > rcSource.top) {
        if (rcSource.left < 0 || rcSource.top < 0 || rcSource.right > surfW || rcSource.bottom > surfH) {
            return false;
        }
        visLeft = rcSource.left & ~1;
        visTop = rcSource.top;
        visW = (rcSource.right - visLeft) & ~1;
        visH = rcSource.bottom - visTop;
        if (visW < 2 || visH < 2) {
            return false;
        }
    }

    int aspectNum = visW;
    int aspectDen = visH;
    if (mt.formattype == FORMAT_VideoInfo2 && pictAspectX > 0 && pictAspectY > 0) {
        aspectNum = static_cast<int>(pictAspectX);
        aspectDen = static_cast<int>(pictAspectY);
    }

    out.width = visW;
    out.height = visH;
    out.bufferWidth = surfW;
    out.bufferHeight = surfH;
    out.stride = surfStride;
    out.srcLeft = visLeft;
    out.srcTop = visTop;
    out.aspectNum = aspectNum;
    out.aspectDen = aspectDen;
    out.frameTime = avgTimePerFrame;
    return true;
}

class EmptyMediaTypeEnum final : public IEnumMediaTypes {
public:
    EmptyMediaTypeEnum() = default;
    ~EmptyMediaTypeEnum() = default;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualGUID(riid, IID_IUnknown) || IsEqualGUID(riid, IID_IEnumMediaTypes)) {
            *ppvObject = static_cast<IEnumMediaTypes*>(this);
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

    HRESULT STDMETHODCALLTYPE Next(ULONG, AM_MEDIA_TYPE**, ULONG* pcFetched) override {
        if (pcFetched) {
            *pcFetched = 0;
        }
        return S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Skip(ULONG cMediaTypes) override {
        return cMediaTypes == 0 ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Reset() override {
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Clone(IEnumMediaTypes** ppEnum) override {
        if (!ppEnum) {
            return E_POINTER;
        }
        *ppEnum = new (std::nothrow) EmptyMediaTypeEnum();
        return *ppEnum ? S_OK : E_OUTOFMEMORY;
    }

private:
    std::atomic<ULONG> refCount_{1};
};

class SinglePinEnum final : public IEnumPins {
public:
    explicit SinglePinEnum(IPin* pin, bool returned = false)
        : pin_(pin), returned_(returned) {
        if (pin_) {
            pin_->AddRef();
        }
    }

    ~SinglePinEnum() {
        if (pin_) {
            pin_->Release();
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualGUID(riid, IID_IUnknown) || IsEqualGUID(riid, IID_IEnumPins)) {
            *ppvObject = static_cast<IEnumPins*>(this);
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

    HRESULT STDMETHODCALLTYPE Next(ULONG cPins, IPin** ppPins, ULONG* pcFetched) override {
        if (!ppPins) {
            return E_POINTER;
        }
        if (cPins == 0) {
            if (pcFetched) {
                *pcFetched = 0;
            }
            return S_OK;
        }
        ULONG fetched = 0;
        if (!returned_ && pin_) {
            ppPins[0] = pin_;
            pin_->AddRef();
            returned_ = true;
            fetched = 1;
        }
        if (pcFetched) {
            *pcFetched = fetched;
        }
        return fetched == cPins ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Skip(ULONG cPins) override {
        if (cPins == 0) {
            return S_OK;
        }
        if (!returned_) {
            returned_ = true;
            return cPins == 1 ? S_OK : S_FALSE;
        }
        return S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Reset() override {
        returned_ = false;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Clone(IEnumPins** ppEnum) override {
        if (!ppEnum) {
            return E_POINTER;
        }
        *ppEnum = new (std::nothrow) SinglePinEnum(pin_, returned_);
        return *ppEnum ? S_OK : E_OUTOFMEMORY;
    }

private:
    std::atomic<ULONG> refCount_{1};
    IPin* pin_ = nullptr;
    bool returned_ = false;
};

class D3D11VideoSinkFilter;

class D3D11VideoSinkPin final : public IPin, public IMemInputPin, public IPinConnection {
public:
    D3D11VideoSinkPin(D3D11VideoSinkFilter* filter, LatestFrameMailbox* mailbox)
        : filter_(filter), mailbox_(mailbox) {}

    ~D3D11VideoSinkPin() {
        FreeMediaTypeFields(connectedMediaType_);
    }

    void SetActive(bool active) {
        active_.store(active, std::memory_order_release);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IPin
    HRESULT STDMETHODCALLTYPE Connect(IPin*, const AM_MEDIA_TYPE*) override {
        return E_UNEXPECTED;
    }

    HRESULT STDMETHODCALLTYPE ReceiveConnection(IPin* pConnector, const AM_MEDIA_TYPE* pmt) override {
        if (!pConnector || !pmt) {
            return E_POINTER;
        }
        ParsedYuy2Format parsed{};
        if (!ParseYuy2Format(*pmt, parsed)) {
            return VFW_E_TYPE_NOT_ACCEPTED;
        }

        AM_MEDIA_TYPE copy{};
        const HRESULT hr = CopyMediaTypeFields(copy, *pmt);
        if (FAILED(hr)) {
            return hr;
        }

        Microsoft::WRL::ComPtr<IPin> existingPin;
        AcquireSRWLockShared(&pinLock_);
        existingPin = connectedPin_;
        ReleaseSRWLockShared(&pinLock_);

        if (existingPin && !AreSameComObject(existingPin.Get(), pConnector)) {
            FreeMediaTypeFields(copy);
            return VFW_E_ALREADY_CONNECTED;
        }

        AM_MEDIA_TYPE oldMt{};
        Microsoft::WRL::ComPtr<IPin> oldPin;
        AcquireSRWLockExclusive(&pinLock_);
        if (connectedPin_ && connectedPin_.Get() != existingPin.Get() && connectedPin_.Get() != pConnector) {
            ReleaseSRWLockExclusive(&pinLock_);
            FreeMediaTypeFields(copy);
            return VFW_E_ALREADY_CONNECTED;
        }
        oldMt = connectedMediaType_;
        connectedMediaType_ = copy;
        oldPin = std::move(connectedPin_);
        connectedPin_ = pConnector;
        format_ = parsed;
        ReleaseSRWLockExclusive(&pinLock_);

        FreeMediaTypeFields(oldMt);
        oldPin.Reset();
        existingPin.Reset();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Disconnect() override {
        Microsoft::WRL::ComPtr<IPin> oldPin;
        Microsoft::WRL::ComPtr<IMemAllocator> oldAllocator;
        AM_MEDIA_TYPE oldMt{};

        AcquireSRWLockExclusive(&pinLock_);
        if (!connectedPin_) {
            ReleaseSRWLockExclusive(&pinLock_);
            return S_FALSE;
        }
        oldPin = std::move(connectedPin_);
        oldAllocator = std::move(allocator_);
        oldMt = connectedMediaType_;
        std::memset(&connectedMediaType_, 0, sizeof(connectedMediaType_));
        format_ = {};
        ReleaseSRWLockExclusive(&pinLock_);

        FreeMediaTypeFields(oldMt);
        oldAllocator.Reset();
        oldPin.Reset();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ConnectedTo(IPin** pPin) override {
        if (!pPin) {
            return E_POINTER;
        }
        Microsoft::WRL::ComPtr<IPin> pin;
        AcquireSRWLockShared(&pinLock_);
        pin = connectedPin_;
        ReleaseSRWLockShared(&pinLock_);
        if (!pin) {
            *pPin = nullptr;
            return VFW_E_NOT_CONNECTED;
        }
        *pPin = pin.Detach();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ConnectionMediaType(AM_MEDIA_TYPE* pmt) override {
        if (!pmt) {
            return E_POINTER;
        }
        AcquireSRWLockShared(&pinLock_);
        if (!connectedPin_) {
            ReleaseSRWLockShared(&pinLock_);
            std::memset(pmt, 0, sizeof(*pmt));
            return VFW_E_NOT_CONNECTED;
        }
        const HRESULT hr = CopyMediaTypeFields(*pmt, connectedMediaType_);
        ReleaseSRWLockShared(&pinLock_);
        return hr;
    }

    HRESULT STDMETHODCALLTYPE QueryPinInfo(PIN_INFO* pInfo) override;

    HRESULT STDMETHODCALLTYPE QueryDirection(PIN_DIRECTION* pPinDir) override {
        if (!pPinDir) {
            return E_POINTER;
        }
        *pPinDir = PINDIR_INPUT;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryId(LPWSTR* Id) override {
        if (!Id) {
            return E_POINTER;
        }
        constexpr wchar_t kPinId[] = L"In";
        *Id = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(kPinId)));
        if (!*Id) {
            return E_OUTOFMEMORY;
        }
        std::memcpy(*Id, kPinId, sizeof(kPinId));
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryAccept(const AM_MEDIA_TYPE* pmt) override {
        if (!pmt) {
            return E_POINTER;
        }
        ParsedYuy2Format parsed{};
        return ParseYuy2Format(*pmt, parsed) ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE EnumMediaTypes(IEnumMediaTypes** ppEnum) override {
        if (!ppEnum) {
            return E_POINTER;
        }
        *ppEnum = new (std::nothrow) EmptyMediaTypeEnum();
        return *ppEnum ? S_OK : E_OUTOFMEMORY;
    }

    HRESULT STDMETHODCALLTYPE QueryInternalConnections(IPin**, ULONG*) override {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE EndOfStream() override {
        AcquireSRWLockExclusive(&pinLock_);
        HANDLE ev = eosEvent_;
        eosEvent_ = nullptr;
        ReleaseSRWLockExclusive(&pinLock_);
        if (ev) {
            SetEvent(ev);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE BeginFlush() override {
        flushing_.store(true, std::memory_order_release);
        if (mailbox_) {
            mailbox_->ClearPending();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EndFlush() override {
        flushing_.store(false, std::memory_order_release);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override {
        return S_OK;
    }

    // IPinConnection
    HRESULT STDMETHODCALLTYPE DynamicQueryAccept(const AM_MEDIA_TYPE* pmt) override {
        if (!pmt) {
            return E_POINTER;
        }
        ParsedYuy2Format parsed{};
        return ParseYuy2Format(*pmt, parsed) ? S_OK : VFW_E_TYPE_NOT_ACCEPTED;
    }

    HRESULT STDMETHODCALLTYPE NotifyEndOfStream(HANDLE hNotifyEvent) override {
        AcquireSRWLockExclusive(&pinLock_);
        eosEvent_ = hNotifyEvent;
        ReleaseSRWLockExclusive(&pinLock_);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE IsEndPin() override {
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DynamicDisconnect() override {
        return Disconnect();
    }

    // IMemInputPin
    HRESULT STDMETHODCALLTYPE GetAllocator(IMemAllocator** ppAllocator) override {
        if (ppAllocator) {
            *ppAllocator = nullptr;
        }
        return VFW_E_NO_ALLOCATOR;
    }

    HRESULT STDMETHODCALLTYPE NotifyAllocator(IMemAllocator* pAllocator, BOOL) override {
        Microsoft::WRL::ComPtr<IMemAllocator> oldAllocator;
        AcquireSRWLockExclusive(&pinLock_);
        oldAllocator = std::move(allocator_);
        allocator_ = pAllocator;
        ReleaseSRWLockExclusive(&pinLock_);
        oldAllocator.Reset();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetAllocatorRequirements(ALLOCATOR_PROPERTIES*) override {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE Receive(IMediaSample* pSample) override {
        if (!pSample) {
            return E_POINTER;
        }
        if (flushing_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) {
            return S_FALSE;
        }

        AM_MEDIA_TYPE* dynamicMt = nullptr;
        if (pSample->GetMediaType(&dynamicMt) == S_OK && dynamicMt != nullptr) {
            ParsedYuy2Format parsed{};
            const bool valid = ParseYuy2Format(*dynamicMt, parsed);
            AM_MEDIA_TYPE copy{};
            HRESULT copyHr = S_OK;
            if (valid) {
                copyHr = CopyMediaTypeFields(copy, *dynamicMt);
            }
            FreeMediaTypeFields(*dynamicMt);
            CoTaskMemFree(dynamicMt);

            if (!valid) {
                return VFW_E_TYPE_NOT_ACCEPTED;
            }
            if (FAILED(copyHr)) {
                return copyHr;
            }

            AM_MEDIA_TYPE oldMt{};
            AcquireSRWLockExclusive(&pinLock_);
            oldMt = connectedMediaType_;
            connectedMediaType_ = copy;
            format_ = parsed;
            ReleaseSRWLockExclusive(&pinLock_);
            FreeMediaTypeFields(oldMt);
        }

        ParsedYuy2Format fmt{};
        AcquireSRWLockShared(&pinLock_);
        fmt = format_;
        ReleaseSRWLockShared(&pinLock_);

        if (fmt.width < 2 || fmt.height < 2) {
            return S_FALSE;
        }

        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);

        BYTE* bytes = nullptr;
        const HRESULT hr = pSample->GetPointer(&bytes);
        if (FAILED(hr) || !bytes) {
            return FAILED(hr) ? hr : E_FAIL;
        }

        const long actualLen = pSample->GetActualDataLength();
        if (actualLen <= 0) {
            return S_OK;
        }

        int rowStride = fmt.stride;
        const size_t expectedSurfaceBytes = static_cast<size_t>(rowStride) * static_cast<size_t>(fmt.bufferHeight);
        if (fmt.srcLeft == 0 && fmt.srcTop == 0 && static_cast<size_t>(actualLen) < expectedSurfaceBytes
            && (actualLen % fmt.height) == 0) {
            const int candidate = static_cast<int>(actualLen / fmt.height);
            if (candidate >= fmt.width * 2) {
                rowStride = candidate;
            }
        }

        const size_t startOffset = static_cast<size_t>(fmt.srcTop) * static_cast<size_t>(rowStride)
            + static_cast<size_t>(fmt.srcLeft) * 2;
        const size_t neededBytes =
            static_cast<size_t>(fmt.height - 1) * static_cast<size_t>(rowStride)
            + static_cast<size_t>(fmt.width) * 2;
        const size_t totalBytes = static_cast<size_t>(actualLen);
        if (startOffset > totalBytes || neededBytes > totalBytes - startOffset) {
            return S_OK;
        }

        if (mailbox_) {
            mailbox_->Publish(bytes + startOffset,
                              totalBytes - startOffset,
                              fmt.width,
                              fmt.height,
                              rowStride,
                              fmt.aspectNum,
                              fmt.aspectDen,
                              fmt.frameTime,
                              qpc.QuadPart);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ReceiveMultiple(IMediaSample** pSamples, long nSamples, long* nSamplesProcessed) override {
        if (nSamplesProcessed) {
            *nSamplesProcessed = 0;
        }
        if (!pSamples) {
            return E_POINTER;
        }
        long processed = 0;
        for (long i = 0; i < nSamples; ++i) {
            const HRESULT hr = Receive(pSamples[i]);
            if (FAILED(hr)) {
                if (nSamplesProcessed) {
                    *nSamplesProcessed = processed;
                }
                return hr;
            }
            ++processed;
            if (hr == S_FALSE) {
                break;
            }
        }
        if (nSamplesProcessed) {
            *nSamplesProcessed = processed;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ReceiveCanBlock() override {
        return S_FALSE;
    }

private:
    D3D11VideoSinkFilter* filter_ = nullptr;
    LatestFrameMailbox* mailbox_ = nullptr;
    mutable SRWLOCK pinLock_ = SRWLOCK_INIT;
    Microsoft::WRL::ComPtr<IPin> connectedPin_;
    Microsoft::WRL::ComPtr<IMemAllocator> allocator_;
    AM_MEDIA_TYPE connectedMediaType_{};
    ParsedYuy2Format format_{};
    HANDLE eosEvent_ = nullptr;
    std::atomic<bool> active_{false};
    std::atomic<bool> flushing_{false};
};

// {6E7C3A1D-8B4F-4E9B-9E32-2F1A7B5D8C12}
constexpr GUID CLSID_ReCaptureD3D11Sink = {
    0x6e7c3a1d, 0x8b4f, 0x4e9b, {0x9e, 0x32, 0x2f, 0x1a, 0x7b, 0x5d, 0x8c, 0x12}
};

class D3D11VideoSinkFilter final : public IBaseFilter {
public:
    explicit D3D11VideoSinkFilter(LatestFrameMailbox* mailbox)
        : pin_(this, mailbox) {}

    ~D3D11VideoSinkFilter() = default;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualGUID(riid, IID_IUnknown) || IsEqualGUID(riid, IID_IPersist)
            || IsEqualGUID(riid, IID_IMediaFilter) || IsEqualGUID(riid, IID_IBaseFilter)) {
            *ppvObject = static_cast<IBaseFilter*>(this);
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

    // IPersist
    HRESULT STDMETHODCALLTYPE GetClassID(CLSID* pClassID) override {
        if (!pClassID) {
            return E_POINTER;
        }
        *pClassID = CLSID_ReCaptureD3D11Sink;
        return S_OK;
    }

    // IMediaFilter
    HRESULT STDMETHODCALLTYPE Stop() override {
        state_ = State_Stopped;
        pin_.SetActive(false);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Pause() override {
        state_ = State_Paused;
        pin_.SetActive(true);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Run(REFERENCE_TIME) override {
        state_ = State_Running;
        pin_.SetActive(true);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetState(DWORD, FILTER_STATE* State) override {
        if (!State) {
            return E_POINTER;
        }
        *State = state_;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetSyncSource(IReferenceClock* pClock) override {
        clock_ = pClock;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSyncSource(IReferenceClock** pClock) override {
        if (!pClock) {
            return E_POINTER;
        }
        *pClock = clock_.Get();
        if (*pClock) {
            (*pClock)->AddRef();
        }
        return S_OK;
    }

    // IBaseFilter
    HRESULT STDMETHODCALLTYPE EnumPins(IEnumPins** ppEnum) override {
        if (!ppEnum) {
            return E_POINTER;
        }
        *ppEnum = new (std::nothrow) SinglePinEnum(&pin_);
        return *ppEnum ? S_OK : E_OUTOFMEMORY;
    }

    HRESULT STDMETHODCALLTYPE FindPin(LPCWSTR Id, IPin** ppPin) override {
        if (!ppPin) {
            return E_POINTER;
        }
        if (Id && wcscmp(Id, L"In") == 0) {
            *ppPin = static_cast<IPin*>(&pin_);
            (*ppPin)->AddRef();
            return S_OK;
        }
        *ppPin = nullptr;
        return VFW_E_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE QueryFilterInfo(FILTER_INFO* pInfo) override {
        if (!pInfo) {
            return E_POINTER;
        }
        std::wcsncpy(pInfo->achName, name_, MAX_FILTER_NAME - 1);
        pInfo->achName[MAX_FILTER_NAME - 1] = L'\0';
        pInfo->pGraph = graph_;
        if (pInfo->pGraph) {
            pInfo->pGraph->AddRef();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName) override {
        graph_ = pGraph;
        if (pName) {
            std::wcsncpy(name_, pName, MAX_FILTER_NAME - 1);
            name_[MAX_FILTER_NAME - 1] = L'\0';
        } else {
            name_[0] = L'\0';
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryVendorInfo(LPWSTR* pVendorInfo) override {
        if (pVendorInfo) {
            *pVendorInfo = nullptr;
        }
        return E_NOTIMPL;
    }

private:
    std::atomic<ULONG> refCount_{1};
    FILTER_STATE state_ = State_Stopped;
    IFilterGraph* graph_ = nullptr;  // Non-owning pointer per DirectShow COM rules
    Microsoft::WRL::ComPtr<IReferenceClock> clock_;
    wchar_t name_[MAX_FILTER_NAME]{};
    D3D11VideoSinkPin pin_;
};

HRESULT STDMETHODCALLTYPE D3D11VideoSinkPin::QueryInterface(REFIID riid, void** ppvObject) {
    if (!ppvObject) {
        return E_POINTER;
    }
    if (IsEqualGUID(riid, IID_IUnknown) || IsEqualGUID(riid, IID_IPin)) {
        *ppvObject = static_cast<IPin*>(this);
        AddRef();
        return S_OK;
    }
    if (IsEqualGUID(riid, IID_IMemInputPin)) {
        *ppvObject = static_cast<IMemInputPin*>(this);
        AddRef();
        return S_OK;
    }
    if (IsEqualGUID(riid, IID_IPinConnection)) {
        *ppvObject = static_cast<IPinConnection*>(this);
        AddRef();
        return S_OK;
    }
    *ppvObject = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D3D11VideoSinkPin::AddRef() {
    return filter_->AddRef();
}

ULONG STDMETHODCALLTYPE D3D11VideoSinkPin::Release() {
    return filter_->Release();
}

HRESULT STDMETHODCALLTYPE D3D11VideoSinkPin::QueryPinInfo(PIN_INFO* pInfo) {
    if (!pInfo) {
        return E_POINTER;
    }
    pInfo->pFilter = filter_;
    pInfo->pFilter->AddRef();
    pInfo->dir = PINDIR_INPUT;
    std::wcsncpy(pInfo->achName, L"In", MAX_PIN_NAME - 1);
    pInfo->achName[MAX_PIN_NAME - 1] = L'\0';
    return S_OK;
}

constexpr GUID kKsSubTypePcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
constexpr GUID kKsSubTypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};

bool ParsePcmAudioFormat(const AM_MEDIA_TYPE& mt, AudioInputFormat& out) {
    if (mt.majortype != MEDIATYPE_Audio || mt.formattype != FORMAT_WaveFormatEx
        || !mt.pbFormat || mt.cbFormat < sizeof(PCMWAVEFORMAT)) {
        return false;
    }
    if (!IsEqualGUID(mt.subtype, kKsSubTypePcm) && !IsEqualGUID(mt.subtype, kKsSubTypeIeeeFloat)) {
        return false;
    }

    const auto& pcm = *reinterpret_cast<const PCMWAVEFORMAT*>(mt.pbFormat);
    const WORD tag = pcm.wf.wFormatTag;
    const WORD channels = pcm.wf.nChannels;
    const DWORD sampleRate = pcm.wf.nSamplesPerSec;
    const WORD blockAlign = pcm.wf.nBlockAlign;
    const WORD bitsPerSample = pcm.wBitsPerSample;

    bool isFloat = false;
    if (tag == WAVE_FORMAT_PCM) {
        if (bitsPerSample != 16 && bitsPerSample != 24 && bitsPerSample != 32) {
            return false;
        }
        isFloat = false;
    } else if (tag == WAVE_FORMAT_IEEE_FLOAT) {
        if (bitsPerSample != 32) {
            return false;
        }
        isFloat = true;
    } else if (tag == WAVE_FORMAT_EXTENSIBLE) {
        if (mt.cbFormat < sizeof(WAVEFORMATEXTENSIBLE)) {
            return false;
        }
        const auto& wfe = *reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mt.pbFormat);
        if (wfe.Format.cbSize < 22) {
            return false;
        }
        if (IsEqualGUID(wfe.SubFormat, kKsSubTypePcm)) {
            if (bitsPerSample != 16 && bitsPerSample != 24 && bitsPerSample != 32) {
                return false;
            }
            isFloat = false;
        } else if (IsEqualGUID(wfe.SubFormat, kKsSubTypeIeeeFloat)) {
            if (bitsPerSample != 32) {
                return false;
            }
            isFloat = true;
        } else {
            return false;
        }
    } else {
        return false;
    }

    if (channels == 0 || channels > 8 || sampleRate < 8000 || sampleRate > 192000) {
        return false;
    }
    if (blockAlign != channels * (bitsPerSample / 8)) {
        return false;
    }

    out.sampleRate = sampleRate;
    out.channels = channels;
    out.bitsPerSample = bitsPerSample;
    out.isFloat = isFloat;
    return true;
}

class PcmAudioSinkFilter;

class PcmAudioSinkPin final : public IPin, public IMemInputPin, public IPinConnection {
public:
    PcmAudioSinkPin(PcmAudioSinkFilter* filter, AudioRingBuffer* ringBuffer)
        : filter_(filter), ringBuffer_(ringBuffer) {}

    ~PcmAudioSinkPin() {
        FreeMediaTypeFields(connectedMediaType_);
    }

    void SetActive(bool active) {
        active_.store(active, std::memory_order_release);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IPin
    HRESULT STDMETHODCALLTYPE Connect(IPin*, const AM_MEDIA_TYPE*) override {
        return E_UNEXPECTED;
    }

    HRESULT STDMETHODCALLTYPE ReceiveConnection(IPin* pConnector, const AM_MEDIA_TYPE* pmt) override {
        if (!pConnector || !pmt) {
            return E_POINTER;
        }
        AudioInputFormat parsed{};
        if (!ParsePcmAudioFormat(*pmt, parsed)) {
            return VFW_E_TYPE_NOT_ACCEPTED;
        }

        AM_MEDIA_TYPE copy{};
        const HRESULT hr = CopyMediaTypeFields(copy, *pmt);
        if (FAILED(hr)) {
            return hr;
        }

        Microsoft::WRL::ComPtr<IPin> existingPin;
        AcquireSRWLockShared(&pinLock_);
        existingPin = connectedPin_;
        ReleaseSRWLockShared(&pinLock_);

        if (existingPin && !AreSameComObject(existingPin.Get(), pConnector)) {
            FreeMediaTypeFields(copy);
            return VFW_E_ALREADY_CONNECTED;
        }

        AM_MEDIA_TYPE oldMt{};
        Microsoft::WRL::ComPtr<IPin> oldPin;
        AcquireSRWLockExclusive(&pinLock_);
        if (connectedPin_ && connectedPin_.Get() != existingPin.Get() && connectedPin_.Get() != pConnector) {
            ReleaseSRWLockExclusive(&pinLock_);
            FreeMediaTypeFields(copy);
            return VFW_E_ALREADY_CONNECTED;
        }
        oldMt = connectedMediaType_;
        connectedMediaType_ = copy;
        oldPin = std::move(connectedPin_);
        connectedPin_ = pConnector;
        format_ = parsed;
        ReleaseSRWLockExclusive(&pinLock_);

        if (ringBuffer_) {
            ringBuffer_->SetInputFormat(parsed.sampleRate, parsed.channels, parsed.bitsPerSample, parsed.isFloat);
        }

        FreeMediaTypeFields(oldMt);
        oldPin.Reset();
        existingPin.Reset();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Disconnect() override {
        Microsoft::WRL::ComPtr<IPin> oldPin;
        Microsoft::WRL::ComPtr<IMemAllocator> oldAllocator;
        AM_MEDIA_TYPE oldMt{};

        AcquireSRWLockExclusive(&pinLock_);
        if (!connectedPin_) {
            ReleaseSRWLockExclusive(&pinLock_);
            return S_FALSE;
        }
        oldPin = std::move(connectedPin_);
        oldAllocator = std::move(allocator_);
        oldMt = connectedMediaType_;
        std::memset(&connectedMediaType_, 0, sizeof(connectedMediaType_));
        format_ = {};
        ReleaseSRWLockExclusive(&pinLock_);

        FreeMediaTypeFields(oldMt);
        oldAllocator.Reset();
        oldPin.Reset();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ConnectedTo(IPin** pPin) override {
        if (!pPin) {
            return E_POINTER;
        }
        Microsoft::WRL::ComPtr<IPin> pin;
        AcquireSRWLockShared(&pinLock_);
        pin = connectedPin_;
        ReleaseSRWLockShared(&pinLock_);
        if (!pin) {
            *pPin = nullptr;
            return VFW_E_NOT_CONNECTED;
        }
        *pPin = pin.Detach();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ConnectionMediaType(AM_MEDIA_TYPE* pmt) override {
        if (!pmt) {
            return E_POINTER;
        }
        AcquireSRWLockShared(&pinLock_);
        if (!connectedPin_) {
            ReleaseSRWLockShared(&pinLock_);
            std::memset(pmt, 0, sizeof(*pmt));
            return VFW_E_NOT_CONNECTED;
        }
        const HRESULT hr = CopyMediaTypeFields(*pmt, connectedMediaType_);
        ReleaseSRWLockShared(&pinLock_);
        return hr;
    }

    HRESULT STDMETHODCALLTYPE QueryPinInfo(PIN_INFO* pInfo) override;

    HRESULT STDMETHODCALLTYPE QueryDirection(PIN_DIRECTION* pPinDir) override {
        if (!pPinDir) {
            return E_POINTER;
        }
        *pPinDir = PINDIR_INPUT;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryId(LPWSTR* Id) override {
        if (!Id) {
            return E_POINTER;
        }
        constexpr wchar_t kPinId[] = L"In";
        *Id = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(kPinId)));
        if (!*Id) {
            return E_OUTOFMEMORY;
        }
        std::memcpy(*Id, kPinId, sizeof(kPinId));
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryAccept(const AM_MEDIA_TYPE* pmt) override {
        if (!pmt) {
            return E_POINTER;
        }
        AudioInputFormat parsed{};
        return ParsePcmAudioFormat(*pmt, parsed) ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE EnumMediaTypes(IEnumMediaTypes** ppEnum) override {
        if (!ppEnum) {
            return E_POINTER;
        }
        *ppEnum = new (std::nothrow) EmptyMediaTypeEnum();
        return *ppEnum ? S_OK : E_OUTOFMEMORY;
    }

    HRESULT STDMETHODCALLTYPE QueryInternalConnections(IPin**, ULONG*) override {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE EndOfStream() override {
        AcquireSRWLockExclusive(&pinLock_);
        HANDLE ev = eosEvent_;
        eosEvent_ = nullptr;
        ReleaseSRWLockExclusive(&pinLock_);
        if (ev) {
            SetEvent(ev);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE BeginFlush() override {
        flushing_.store(true, std::memory_order_release);
        if (ringBuffer_) {
            ringBuffer_->Reset(false);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EndFlush() override {
        flushing_.store(false, std::memory_order_release);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override {
        return S_OK;
    }

    // IPinConnection
    HRESULT STDMETHODCALLTYPE DynamicQueryAccept(const AM_MEDIA_TYPE* pmt) override {
        if (!pmt) {
            return E_POINTER;
        }
        AudioInputFormat parsed{};
        return ParsePcmAudioFormat(*pmt, parsed) ? S_OK : VFW_E_TYPE_NOT_ACCEPTED;
    }

    HRESULT STDMETHODCALLTYPE NotifyEndOfStream(HANDLE hNotifyEvent) override {
        AcquireSRWLockExclusive(&pinLock_);
        eosEvent_ = hNotifyEvent;
        ReleaseSRWLockExclusive(&pinLock_);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE IsEndPin() override {
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DynamicDisconnect() override {
        return Disconnect();
    }

    // IMemInputPin
    HRESULT STDMETHODCALLTYPE GetAllocator(IMemAllocator** ppAllocator) override {
        if (ppAllocator) {
            *ppAllocator = nullptr;
        }
        return VFW_E_NO_ALLOCATOR;
    }

    HRESULT STDMETHODCALLTYPE NotifyAllocator(IMemAllocator* pAllocator, BOOL) override {
        Microsoft::WRL::ComPtr<IMemAllocator> oldAllocator;
        AcquireSRWLockExclusive(&pinLock_);
        oldAllocator = std::move(allocator_);
        allocator_ = pAllocator;
        ReleaseSRWLockExclusive(&pinLock_);
        oldAllocator.Reset();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetAllocatorRequirements(ALLOCATOR_PROPERTIES*) override {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE Receive(IMediaSample* pSample) override {
        if (!pSample) {
            return E_POINTER;
        }
        if (flushing_.load(std::memory_order_acquire) || !active_.load(std::memory_order_acquire)) {
            return S_FALSE;
        }

        AM_MEDIA_TYPE* dynamicMt = nullptr;
        if (pSample->GetMediaType(&dynamicMt) == S_OK && dynamicMt != nullptr) {
            AudioInputFormat parsed{};
            const bool valid = ParsePcmAudioFormat(*dynamicMt, parsed);
            AM_MEDIA_TYPE copy{};
            HRESULT copyHr = S_OK;
            if (valid) {
                copyHr = CopyMediaTypeFields(copy, *dynamicMt);
            }
            FreeMediaTypeFields(*dynamicMt);
            CoTaskMemFree(dynamicMt);

            if (!valid) {
                return VFW_E_TYPE_NOT_ACCEPTED;
            }
            if (FAILED(copyHr)) {
                return copyHr;
            }

            AM_MEDIA_TYPE oldMt{};
            AcquireSRWLockExclusive(&pinLock_);
            oldMt = connectedMediaType_;
            connectedMediaType_ = copy;
            format_ = parsed;
            ReleaseSRWLockExclusive(&pinLock_);
            FreeMediaTypeFields(oldMt);

            if (ringBuffer_) {
                ringBuffer_->SetInputFormat(parsed.sampleRate, parsed.channels, parsed.bitsPerSample, parsed.isFloat);
            }
        }

        AudioInputFormat fmt{};
        AcquireSRWLockShared(&pinLock_);
        fmt = format_;
        ReleaseSRWLockShared(&pinLock_);

        BYTE* bytes = nullptr;
        const HRESULT hr = pSample->GetPointer(&bytes);
        if (FAILED(hr) || !bytes) {
            return FAILED(hr) ? hr : E_FAIL;
        }

        const long actualLen = pSample->GetActualDataLength();
        if (actualLen <= 0) {
            return S_OK;
        }

        if (ringBuffer_) {
            const bool isDiscontinuity = (pSample->IsDiscontinuity() == S_OK);
            ringBuffer_->PushPcm(bytes, static_cast<size_t>(actualLen), fmt, isDiscontinuity);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ReceiveMultiple(IMediaSample** pSamples, long nSamples, long* nSamplesProcessed) override {
        if (nSamplesProcessed) {
            *nSamplesProcessed = 0;
        }
        if (!pSamples) {
            return E_POINTER;
        }
        long processed = 0;
        for (long i = 0; i < nSamples; ++i) {
            const HRESULT hr = Receive(pSamples[i]);
            if (FAILED(hr)) {
                if (nSamplesProcessed) {
                    *nSamplesProcessed = processed;
                }
                return hr;
            }
            ++processed;
            if (hr == S_FALSE) {
                break;
            }
        }
        if (nSamplesProcessed) {
            *nSamplesProcessed = processed;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ReceiveCanBlock() override {
        return S_FALSE;
    }

private:
    PcmAudioSinkFilter* filter_ = nullptr;
    AudioRingBuffer* ringBuffer_ = nullptr;
    mutable SRWLOCK pinLock_ = SRWLOCK_INIT;
    Microsoft::WRL::ComPtr<IPin> connectedPin_;
    Microsoft::WRL::ComPtr<IMemAllocator> allocator_;
    AM_MEDIA_TYPE connectedMediaType_{};
    AudioInputFormat format_{};
    HANDLE eosEvent_ = nullptr;
    std::atomic<bool> active_{false};
    std::atomic<bool> flushing_{false};
};

// {4A2D8E6B-5D39-4A6A-B2A7-9C3E1F4D8B20}
constexpr GUID CLSID_ReCapturePcmAudioSink = {
    0x4a2d8e6b, 0x5d39, 0x4a6a, {0xb2, 0xa7, 0x9c, 0x3e, 0x1f, 0x4d, 0x8b, 0x20}
};

class PcmAudioSinkFilter final : public IBaseFilter {
public:
    explicit PcmAudioSinkFilter(AudioRingBuffer* ringBuffer)
        : pin_(this, ringBuffer) {}

    ~PcmAudioSinkFilter() = default;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualGUID(riid, IID_IUnknown) || IsEqualGUID(riid, IID_IPersist)
            || IsEqualGUID(riid, IID_IMediaFilter) || IsEqualGUID(riid, IID_IBaseFilter)) {
            *ppvObject = static_cast<IBaseFilter*>(this);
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

    // IPersist
    HRESULT STDMETHODCALLTYPE GetClassID(CLSID* pClassID) override {
        if (!pClassID) {
            return E_POINTER;
        }
        *pClassID = CLSID_ReCapturePcmAudioSink;
        return S_OK;
    }

    // IMediaFilter
    HRESULT STDMETHODCALLTYPE Stop() override {
        state_ = State_Stopped;
        pin_.SetActive(false);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Pause() override {
        state_ = State_Paused;
        pin_.SetActive(true);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Run(REFERENCE_TIME) override {
        state_ = State_Running;
        pin_.SetActive(true);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetState(DWORD, FILTER_STATE* State) override {
        if (!State) {
            return E_POINTER;
        }
        *State = state_;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetSyncSource(IReferenceClock* pClock) override {
        clock_ = pClock;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSyncSource(IReferenceClock** pClock) override {
        if (!pClock) {
            return E_POINTER;
        }
        *pClock = clock_.Get();
        if (*pClock) {
            (*pClock)->AddRef();
        }
        return S_OK;
    }

    // IBaseFilter
    HRESULT STDMETHODCALLTYPE EnumPins(IEnumPins** ppEnum) override {
        if (!ppEnum) {
            return E_POINTER;
        }
        *ppEnum = new (std::nothrow) SinglePinEnum(&pin_);
        return *ppEnum ? S_OK : E_OUTOFMEMORY;
    }

    HRESULT STDMETHODCALLTYPE FindPin(LPCWSTR Id, IPin** ppPin) override {
        if (!ppPin) {
            return E_POINTER;
        }
        if (Id && wcscmp(Id, L"In") == 0) {
            *ppPin = static_cast<IPin*>(&pin_);
            (*ppPin)->AddRef();
            return S_OK;
        }
        *ppPin = nullptr;
        return VFW_E_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE QueryFilterInfo(FILTER_INFO* pInfo) override {
        if (!pInfo) {
            return E_POINTER;
        }
        std::wcsncpy(pInfo->achName, name_, MAX_FILTER_NAME - 1);
        pInfo->achName[MAX_FILTER_NAME - 1] = L'\0';
        pInfo->pGraph = graph_;
        if (pInfo->pGraph) {
            pInfo->pGraph->AddRef();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName) override {
        graph_ = pGraph;
        if (pName) {
            std::wcsncpy(name_, pName, MAX_FILTER_NAME - 1);
            name_[MAX_FILTER_NAME - 1] = L'\0';
        } else {
            name_[0] = L'\0';
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryVendorInfo(LPWSTR* pVendorInfo) override {
        if (pVendorInfo) {
            *pVendorInfo = nullptr;
        }
        return E_NOTIMPL;
    }

private:
    std::atomic<ULONG> refCount_{1};
    FILTER_STATE state_ = State_Stopped;
    IFilterGraph* graph_ = nullptr;  // Non-owning pointer per DirectShow COM rules
    Microsoft::WRL::ComPtr<IReferenceClock> clock_;
    wchar_t name_[MAX_FILTER_NAME]{};
    PcmAudioSinkPin pin_;
};

HRESULT STDMETHODCALLTYPE PcmAudioSinkPin::QueryInterface(REFIID riid, void** ppvObject) {
    if (!ppvObject) {
        return E_POINTER;
    }
    if (IsEqualGUID(riid, IID_IUnknown) || IsEqualGUID(riid, IID_IPin)) {
        *ppvObject = static_cast<IPin*>(this);
        AddRef();
        return S_OK;
    }
    if (IsEqualGUID(riid, IID_IMemInputPin)) {
        *ppvObject = static_cast<IMemInputPin*>(this);
        AddRef();
        return S_OK;
    }
    if (IsEqualGUID(riid, IID_IPinConnection)) {
        *ppvObject = static_cast<IPinConnection*>(this);
        AddRef();
        return S_OK;
    }
    *ppvObject = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE PcmAudioSinkPin::AddRef() {
    return filter_->AddRef();
}

ULONG STDMETHODCALLTYPE PcmAudioSinkPin::Release() {
    return filter_->Release();
}

HRESULT STDMETHODCALLTYPE PcmAudioSinkPin::QueryPinInfo(PIN_INFO* pInfo) {
    if (!pInfo) {
        return E_POINTER;
    }
    pInfo->pFilter = filter_;
    pInfo->pFilter->AddRef();
    pInfo->dir = PINDIR_INPUT;
    std::wcsncpy(pInfo->achName, L"In", MAX_PIN_NAME - 1);
    pInfo->achName[MAX_PIN_NAME - 1] = L'\0';
    return S_OK;
}

}  // namespace

void LatestFrameMailbox::SetWakeEvent(HANDLE eventHandle) {
    AcquireSRWLockExclusive(&lock_);
    wakeEvent_ = eventHandle;
    const bool signal = renderingActive_ && pendingSlot_ != -1 && wakeEvent_ != nullptr;
    ReleaseSRWLockExclusive(&lock_);
    if (signal) {
        SetEvent(eventHandle);
    }
}

void LatestFrameMailbox::SetFormatNotification(HWND hwnd, UINT message) {
    AcquireSRWLockExclusive(&lock_);
    formatNotifyHwnd_ = hwnd;
    formatNotifyMessage_ = message;
    ReleaseSRWLockExclusive(&lock_);
}

void LatestFrameMailbox::SetRenderingActive(bool active) {
    AcquireSRWLockExclusive(&lock_);
    renderingActive_ = active;
    if (!active) {
        pendingSlot_ = -1;
    }
    HANDLE eventToSignal = (active && pendingSlot_ != -1) ? wakeEvent_ : nullptr;
    ReleaseSRWLockExclusive(&lock_);
    if (eventToSignal) {
        SetEvent(eventToSignal);
    }
}

void LatestFrameMailbox::ClearPending() {
    AcquireSRWLockExclusive(&lock_);
    pendingSlot_ = -1;
    ReleaseSRWLockExclusive(&lock_);
}

void LatestFrameMailbox::ResetMetrics() {
    receivedFrames_.store(0, std::memory_order_relaxed);
    droppedFrames_.store(0, std::memory_order_relaxed);
    formatChanges_.store(0, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&lock_);
    currentFormat_ = {};
    ReleaseSRWLockExclusive(&lock_);
}

void LatestFrameMailbox::Publish(const uint8_t* src,
                                 size_t dataLen,
                                 int width,
                                 int height,
                                 int stride,
                                 int aspectNum,
                                 int aspectDen,
                                 int64_t frameTime,
                                 int64_t receiveQpc) {
    if (!src || width < 2 || (width % 2) != 0 || height < 2 || stride < width * 2) {
        return;
    }
    const size_t packedStride = static_cast<size_t>(width) * 2;
    const size_t neededBytes = static_cast<size_t>(height - 1) * static_cast<size_t>(stride) + packedStride;
    if (dataLen < neededBytes) {
        return;
    }

    const size_t packedBytes = packedStride * static_cast<size_t>(height);
    FrameSlot& target = slots_[producerSlot_];
    if (target.data.size() != packedBytes) {
        if (target.data.capacity() > packedBytes * 2) {
            std::vector<uint8_t>(packedBytes).swap(target.data);
        } else {
            target.data.resize(packedBytes);
        }
    }

    if (static_cast<size_t>(stride) == packedStride) {
        std::memcpy(target.data.data(), src, packedBytes);
    } else {
        auto* dstBytes = target.data.data();
        for (int y = 0; y < height; ++y) {
            std::memcpy(dstBytes + static_cast<size_t>(y) * packedStride,
                        src + static_cast<size_t>(y) * static_cast<size_t>(stride),
                        packedStride);
        }
    }

    const int effAspectNum = aspectNum > 0 ? aspectNum : width;
    const int effAspectDen = aspectDen > 0 ? aspectDen : height;

    target.width = width;
    target.height = height;
    target.stride = static_cast<int>(packedStride);
    target.aspectNum = effAspectNum;
    target.aspectDen = effAspectDen;
    target.frameTime = frameTime;
    target.receiveQpc = receiveQpc;

    HWND notifyHwnd = nullptr;
    UINT notifyMsg = 0;

    AcquireSRWLockExclusive(&lock_);
    if (currentFormat_.width != width
        || currentFormat_.height != height
        || currentFormat_.aspectNum != effAspectNum
        || currentFormat_.aspectDen != effAspectDen
        || currentFormat_.frameTime != frameTime) {
        if (currentFormat_.generation > 0) {
            formatChanges_.fetch_add(1, std::memory_order_relaxed);
        }
        ++currentFormat_.generation;
        currentFormat_.width = width;
        currentFormat_.height = height;
        currentFormat_.aspectNum = effAspectNum;
        currentFormat_.aspectDen = effAspectDen;
        currentFormat_.frameTime = frameTime;
        notifyHwnd = formatNotifyHwnd_;
        notifyMsg = formatNotifyMessage_;
    }
    target.formatGeneration = currentFormat_.generation;

    receivedFrames_.fetch_add(1, std::memory_order_relaxed);
    if (pendingSlot_ != -1) {
        if (renderingActive_) {
            droppedFrames_.fetch_add(1, std::memory_order_relaxed);
        }
        const int oldPending = pendingSlot_;
        pendingSlot_ = producerSlot_;
        producerSlot_ = oldPending;
    } else {
        int nextWrite = 0;
        for (int i = 0; i < 3; ++i) {
            if (i != producerSlot_ && i != readSlot_) {
                nextWrite = i;
                break;
            }
        }
        pendingSlot_ = producerSlot_;
        producerSlot_ = nextWrite;
    }
    HANDLE eventToSignal = renderingActive_ ? wakeEvent_ : nullptr;
    ReleaseSRWLockExclusive(&lock_);

    if (eventToSignal) {
        SetEvent(eventToSignal);
    }
    if (notifyHwnd && notifyMsg != 0) {
        PostMessageW(notifyHwnd, notifyMsg, 0, 0);
    }
}

const FrameSlot* LatestFrameMailbox::AcquireLatest() {
    AcquireSRWLockExclusive(&lock_);
    if (pendingSlot_ == -1) {
        ReleaseSRWLockExclusive(&lock_);
        return nullptr;
    }
    readSlot_ = pendingSlot_;
    pendingSlot_ = -1;
    const FrameSlot* result = &slots_[readSlot_];
    ReleaseSRWLockExclusive(&lock_);
    return result;
}

void LatestFrameMailbox::ReleaseLatest() {
    AcquireSRWLockExclusive(&lock_);
    readSlot_ = -1;
    ReleaseSRWLockExclusive(&lock_);
}

bool LatestFrameMailbox::HasPendingFrame() const {
    AcquireSRWLockShared(&lock_);
    const bool hasPending = pendingSlot_ != -1;
    ReleaseSRWLockShared(&lock_);
    return hasPending;
}

StreamFormat LatestFrameMailbox::CurrentFormat() const {
    AcquireSRWLockShared(&lock_);
    const StreamFormat fmt = currentFormat_;
    ReleaseSRWLockShared(&lock_);
    return fmt;
}

uint64_t LatestFrameMailbox::FormatChanges() const {
    return formatChanges_.load(std::memory_order_relaxed);
}

uint64_t LatestFrameMailbox::ReceivedFrames() const {
    return receivedFrames_.load(std::memory_order_relaxed);
}

uint64_t LatestFrameMailbox::DroppedFrames() const {
    return droppedFrames_.load(std::memory_order_relaxed);
}

Microsoft::WRL::ComPtr<IBaseFilter> CreateD3D11VideoSinkFilter(LatestFrameMailbox* mailbox) {
    Microsoft::WRL::ComPtr<IBaseFilter> filter;
    filter.Attach(new (std::nothrow) D3D11VideoSinkFilter(mailbox));
    return filter;
}

Microsoft::WRL::ComPtr<IBaseFilter> CreatePcmAudioSinkFilter(AudioRingBuffer* ringBuffer) {
    Microsoft::WRL::ComPtr<IBaseFilter> filter;
    filter.Attach(new (std::nothrow) PcmAudioSinkFilter(ringBuffer));
    return filter;
}
