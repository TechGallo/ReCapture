#include "dshow_sink.h"

#include <dvdmedia.h>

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

bool ParseYuy2Format(const AM_MEDIA_TYPE& mt, int& width, int& height, int& stride) {
    if (mt.majortype != MEDIATYPE_Video || mt.subtype != MEDIASUBTYPE_YUY2 || !mt.pbFormat) {
        return false;
    }
    const BITMAPINFOHEADER* bih = nullptr;
    if (mt.formattype == FORMAT_VideoInfo && mt.cbFormat >= sizeof(VIDEOINFOHEADER)) {
        bih = &reinterpret_cast<const VIDEOINFOHEADER*>(mt.pbFormat)->bmiHeader;
    } else if (mt.formattype == FORMAT_VideoInfo2 && mt.cbFormat >= sizeof(VIDEOINFOHEADER2)) {
        bih = &reinterpret_cast<const VIDEOINFOHEADER2*>(mt.pbFormat)->bmiHeader;
    } else {
        return false;
    }

    const int w = bih->biWidth;
    const int h = bih->biHeight < 0 ? -bih->biHeight : bih->biHeight;
    if (w <= 0 || (w % 2) != 0 || h <= 0) {
        return false;
    }

    const int minStride = w * 2;
    int computedStride = minStride;
    if (bih->biSizeImage >= static_cast<DWORD>(minStride) * static_cast<DWORD>(h)
        && (bih->biSizeImage % static_cast<DWORD>(h)) == 0) {
        const int candidate = static_cast<int>(bih->biSizeImage / static_cast<DWORD>(h));
        if (candidate >= minStride) {
            computedStride = candidate;
        }
    }

    width = w;
    height = h;
    stride = computedStride;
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

class D3D11VideoSinkPin final : public IPin, public IMemInputPin {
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
        if (connectedPin_) {
            return VFW_E_ALREADY_CONNECTED;
        }
        int w = 0;
        int h = 0;
        int s = 0;
        if (!ParseYuy2Format(*pmt, w, h, s)) {
            return VFW_E_TYPE_NOT_ACCEPTED;
        }
        AM_MEDIA_TYPE copy{};
        const HRESULT hr = CopyMediaTypeFields(copy, *pmt);
        if (FAILED(hr)) {
            return hr;
        }
        FreeMediaTypeFields(connectedMediaType_);
        connectedMediaType_ = copy;
        connectedPin_ = pConnector;
        width_ = w;
        height_ = h;
        stride_ = s;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Disconnect() override {
        if (!connectedPin_) {
            return S_FALSE;
        }
        connectedPin_.Reset();
        allocator_.Reset();
        FreeMediaTypeFields(connectedMediaType_);
        width_ = 0;
        height_ = 0;
        stride_ = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ConnectedTo(IPin** pPin) override {
        if (!pPin) {
            return E_POINTER;
        }
        if (!connectedPin_) {
            *pPin = nullptr;
            return VFW_E_NOT_CONNECTED;
        }
        *pPin = connectedPin_.Get();
        (*pPin)->AddRef();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ConnectionMediaType(AM_MEDIA_TYPE* pmt) override {
        if (!pmt) {
            return E_POINTER;
        }
        if (!connectedPin_) {
            std::memset(pmt, 0, sizeof(*pmt));
            return VFW_E_NOT_CONNECTED;
        }
        return CopyMediaTypeFields(*pmt, connectedMediaType_);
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
        int w = 0;
        int h = 0;
        int s = 0;
        return ParseYuy2Format(*pmt, w, h, s) ? S_OK : S_FALSE;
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
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE BeginFlush() override {
        flushing_.store(true, std::memory_order_release);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EndFlush() override {
        flushing_.store(false, std::memory_order_release);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override {
        return S_OK;
    }

    // IMemInputPin
    HRESULT STDMETHODCALLTYPE GetAllocator(IMemAllocator** ppAllocator) override {
        if (ppAllocator) {
            *ppAllocator = nullptr;
        }
        return VFW_E_NO_ALLOCATOR;
    }

    HRESULT STDMETHODCALLTYPE NotifyAllocator(IMemAllocator* pAllocator, BOOL) override {
        allocator_ = pAllocator;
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
            int w = 0;
            int h = 0;
            int s = 0;
            if (ParseYuy2Format(*dynamicMt, w, h, s)) {
                FreeMediaTypeFields(connectedMediaType_);
                CopyMediaTypeFields(connectedMediaType_, *dynamicMt);
                width_ = w;
                height_ = h;
                stride_ = s;
            }
            FreeMediaTypeFields(*dynamicMt);
            CoTaskMemFree(dynamicMt);
        }

        if (width_ <= 0 || height_ <= 0) {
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

        int rowStride = stride_;
        if ((actualLen % height_) == 0) {
            const int candidate = static_cast<int>(actualLen / height_);
            if (candidate >= width_ * 2) {
                rowStride = candidate;
            }
        }

        if (mailbox_) {
            mailbox_->Publish(bytes, static_cast<size_t>(actualLen), width_, height_, rowStride, qpc.QuadPart);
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
    Microsoft::WRL::ComPtr<IPin> connectedPin_;
    Microsoft::WRL::ComPtr<IMemAllocator> allocator_;
    AM_MEDIA_TYPE connectedMediaType_{};
    int width_ = 0;
    int height_ = 0;
    int stride_ = 0;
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

void LatestFrameMailbox::ResetMetrics() {
    receivedFrames_.store(0, std::memory_order_relaxed);
    droppedFrames_.store(0, std::memory_order_relaxed);
}

void LatestFrameMailbox::Publish(const uint8_t* src, size_t dataLen, int width, int height, int stride, int64_t receiveQpc) {
    if (!src || width <= 0 || height <= 0 || stride < width * 2) {
        return;
    }
    const size_t frameBytes = static_cast<size_t>(stride) * static_cast<size_t>(height);
    if (dataLen < frameBytes) {
        return;
    }

    FrameSlot& target = slots_[producerSlot_];
    if (target.data.size() < frameBytes) {
        target.data.resize(frameBytes);
    }
    std::memcpy(target.data.data(), src, frameBytes);
    target.width = width;
    target.height = height;
    target.stride = stride;
    target.receiveQpc = receiveQpc;

    AcquireSRWLockExclusive(&lock_);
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
