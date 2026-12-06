#include "d3d11_renderer.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace {

constexpr const char kVideoShaderSource[] = R"HLSL(
cbuffer VideoParams : register(b0) {
    float srcWidth;
    float srcHeight;
    float invHalfWidth;
    float invHeight;
};

Texture2D<float4> yuy2Tex : register(t0);
SamplerState linearSampler : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    o.uv = uv;
    return o;
}

float SampleLuma(int x, int y) {
    float4 texel = yuy2Tex.Load(int3(x >> 1, y, 0));
    return (x & 1) == 0 ? texel.r : texel.b;
}

float4 PSMain(VSOut input) : SV_Target {
    int maxX = max((int)srcWidth - 1, 0);
    int maxY = max((int)srcHeight - 1, 0);

    float fx = input.uv.x * srcWidth - 0.5;
    float fy = input.uv.y * srcHeight - 0.5;

    int x0 = clamp((int)floor(fx), 0, maxX);
    int y0 = clamp((int)floor(fy), 0, maxY);
    int x1 = min(x0 + 1, maxX);
    int y1 = min(y0 + 1, maxY);

    float tx = saturate(fx - floor(fx));
    float ty = saturate(fy - floor(fy));

    float l00 = SampleLuma(x0, y0);
    float l10 = SampleLuma(x1, y0);
    float l01 = SampleLuma(x0, y1);
    float l11 = SampleLuma(x1, y1);
    float lumaSample = lerp(lerp(l00, l10, tx), lerp(l01, l11, tx), ty);

    // Co-sited 4:2:2 chroma: even pixel 2p maps to texel center (p + 0.5) in half-width texture.
    float chromaU = ((input.uv.x * srcWidth - 0.5) * 0.5 + 0.5) * invHalfWidth;
    float4 chromaSample = yuy2Tex.Sample(linearSampler, float2(chromaU, input.uv.y));

    float y = saturate((lumaSample * 255.0 - 16.0) / 219.0);
    float cb = (chromaSample.g * 255.0 - 128.0) / 224.0;
    float cr = (chromaSample.a * 255.0 - 128.0) / 224.0;

    // ITU-R BT.709 limited-range YCbCr -> RGB in float32.
    float3 rgb;
    rgb.r = y + 1.574800 * cr;
    rgb.g = y - 0.187324 * cb - 0.468124 * cr;
    rgb.b = y + 1.855600 * cb;

    return float4(saturate(rgb), 1.0);
}
)HLSL";

struct alignas(16) VideoShaderConstants {
    float srcWidth;
    float srcHeight;
    float invHalfWidth;
    float invHeight;
};

bool IsDeviceLostError(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET;
}

}  // namespace

D3D11Renderer::~D3D11Renderer() {
    Stop();
}

bool D3D11Renderer::Start(HWND hwnd, LatestFrameMailbox* mailbox, bool initialAllowTearing) {
    if (!hwnd || !mailbox) {
        return false;
    }
    Stop();

    hwnd_ = hwnd;
    mailbox_ = mailbox;
    stopRequested_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    tearingRequested_.store(initialAllowTearing, std::memory_order_release);
    swapChainCreations_.store(0, std::memory_order_relaxed);
    ResetMetrics();

    RECT rect{};
    GetClientRect(hwnd_, &rect);
    const uint32_t w = rect.right > 0 ? static_cast<uint32_t>(rect.right) : 0;
    const uint32_t h = rect.bottom > 0 ? static_cast<uint32_t>(rect.bottom) : 0;
    desiredWidth_.store(w, std::memory_order_release);
    desiredHeight_.store(h, std::memory_order_release);
    minimized_.store(IsIconic(hwnd_) != FALSE || w == 0 || h == 0, std::memory_order_release);

    QueryPerformanceFrequency(&qpcFreq_);

    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!stopEvent_ || !wakeEvent_) {
        Stop();
        return false;
    }

    HANDLE readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readyEvent) {
        Stop();
        return false;
    }

    mailbox_->SetWakeEvent(wakeEvent_);
    renderThread_ = std::thread([this, readyEvent]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        CreateDeviceResources();
        SetEvent(readyEvent);
        RenderLoop();
    });
    WaitForSingleObject(readyEvent, INFINITE);
    CloseHandle(readyEvent);
    return true;
}

void D3D11Renderer::Stop() {
    stopRequested_.store(true, std::memory_order_release);
    if (stopEvent_) {
        SetEvent(stopEvent_);
    }
    if (wakeEvent_) {
        SetEvent(wakeEvent_);
    }
    if (renderThread_.joinable()) {
        renderThread_.join();
    }
    if (mailbox_) {
        mailbox_->SetWakeEvent(nullptr);
    }
    if (wakeEvent_) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    mailbox_ = nullptr;
    hwnd_ = nullptr;
}

void D3D11Renderer::SetActive(bool active) {
    active_.store(active, std::memory_order_release);
    if (!active) {
        statusDirty_.store(true, std::memory_order_release);
    }
    if (mailbox_) {
        mailbox_->SetRenderingActive(active);
    }
    if (wakeEvent_) {
        SetEvent(wakeEvent_);
    }
}

void D3D11Renderer::SetWindowSize(uint32_t width, uint32_t height, bool minimized) {
    const bool isMin = minimized || width == 0 || height == 0;
    minimized_.store(isMin, std::memory_order_release);
    if (!isMin) {
        desiredWidth_.store(width, std::memory_order_release);
        desiredHeight_.store(height, std::memory_order_release);
    }
    if (wakeEvent_) {
        SetEvent(wakeEvent_);
    }
}

void D3D11Renderer::SetFullscreen(bool fullscreen) {
    fullscreen_.store(fullscreen, std::memory_order_release);
    if (wakeEvent_) {
        SetEvent(wakeEvent_);
    }
}

bool D3D11Renderer::ToggleAllowTearing() {
    const bool next = !tearingRequested_.load(std::memory_order_acquire);
    tearingRequested_.store(next, std::memory_order_release);
    if (wakeEvent_) {
        SetEvent(wakeEvent_);
    }
    return next;
}

void D3D11Renderer::SetFrameActivityNotification(UINT message) {
    frameActivityMsg_.store(message, std::memory_order_relaxed);
    frameActivityNotified_.store(false, std::memory_order_release);
}

void D3D11Renderer::SetStatusText(const wchar_t* text) {
    const std::wstring next = text ? std::wstring(text) : std::wstring();
    AcquireSRWLockExclusive(&statusLock_);
    const bool changed = (statusText_ != next);
    if (changed) {
        statusText_ = next;
    }
    ReleaseSRWLockExclusive(&statusLock_);
    if (changed) {
        statusDirty_.store(true, std::memory_order_release);
        if (wakeEvent_) {
            SetEvent(wakeEvent_);
        }
    }
}

void D3D11Renderer::RearmFrameActivityNotification() {
    frameActivityNotified_.store(false, std::memory_order_release);
}

bool D3D11Renderer::HasRecentPresentedFrame(uint64_t maxAgeMs) const {
    const int64_t lastQpc = lastPresentedQpc_.load(std::memory_order_acquire);
    if (lastQpc <= 0 || qpcFreq_.QuadPart <= 0) {
        return false;
    }
    LARGE_INTEGER nowQpc{};
    QueryPerformanceCounter(&nowQpc);
    if (nowQpc.QuadPart <= lastQpc) {
        return true;
    }
    const uint64_t elapsedMs =
        static_cast<uint64_t>(nowQpc.QuadPart - lastQpc) * 1000ULL
        / static_cast<uint64_t>(qpcFreq_.QuadPart);
    return elapsedMs <= maxAgeMs;
}

void D3D11Renderer::ResetMetrics() {
    presentedFrames_.store(0, std::memory_order_relaxed);
    textureReallocations_.store(0, std::memory_order_relaxed);
    lastPresentedQpc_.store(0, std::memory_order_release);
    frameActivityNotified_.store(false, std::memory_order_release);
    AcquireSRWLockExclusive(&metricsLock_);
    latencySamples_ = 0;
    latencySumMs_ = 0.0;
    maxLatencyMs_ = 0.0;
    ReleaseSRWLockExclusive(&metricsLock_);
}

uint64_t D3D11Renderer::PresentedFrames() const {
    return presentedFrames_.load(std::memory_order_relaxed);
}

D3D11Renderer::Stats D3D11Renderer::GetStats() const {
    Stats stats{};
    stats.presentedFrames = presentedFrames_.load(std::memory_order_relaxed);
    stats.bufferCount = statsBufferCount_.load(std::memory_order_relaxed);
    stats.tearingSupported = tearingSupported_.load(std::memory_order_acquire);
    stats.tearingActive = statsTearingActive_.load(std::memory_order_relaxed);
    stats.tearingRequested = tearingRequested_.load(std::memory_order_acquire);
    stats.currentWidth = statsSrcWidth_.load(std::memory_order_relaxed);
    stats.currentHeight = statsSrcHeight_.load(std::memory_order_relaxed);
    stats.textureReallocations = textureReallocations_.load(std::memory_order_relaxed);
    stats.swapChainCreations = swapChainCreations_.load(std::memory_order_relaxed);

    AcquireSRWLockShared(&metricsLock_);
    if (latencySamples_ > 0) {
        stats.avgLatencyMs = latencySumMs_ / static_cast<double>(latencySamples_);
        stats.maxLatencyMs = maxLatencyMs_;
    }
    ReleaseSRWLockShared(&metricsLock_);
    return stats;
}

bool D3D11Renderer::CreateDeviceResources() {
    ReleaseDeviceResources();

    constexpr D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D_FEATURE_LEVEL achievedLevel = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        featureLevels,
        2,
        D3D11_SDK_VERSION,
        &device_,
        &achievedLevel,
        &context_);
    if (FAILED(hr)) {
        return false;
    }

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(device_.As(&dxgiDevice))
        || FAILED(dxgiDevice->GetAdapter(&adapter))
        || FAILED(adapter->GetParent(IID_PPV_ARGS(&factory2_)))) {
        ReleaseDeviceResources();
        return false;
    }

    factory2_->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);

    BOOL allowTearing = FALSE;
    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory2_.As(&factory5))
        && SUCCEEDED(factory5->CheckFeatureSupport(
            DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing, sizeof(allowTearing)))) {
        tearingSupported_.store(allowTearing != FALSE, std::memory_order_release);
    } else {
        tearingSupported_.store(false, std::memory_order_release);
    }

    ComPtr<ID3DBlob> vsBlob;
    ComPtr<ID3DBlob> psBlob;
    ComPtr<ID3DBlob> errorBlob;
    hr = D3DCompile(kVideoShaderSource, sizeof(kVideoShaderSource) - 1, "video.hlsl", nullptr, nullptr,
                    "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errorBlob);
    if (FAILED(hr)) {
        if (errorBlob) {
            std::fprintf(stderr, "VS compile error: %.*s\n",
                         static_cast<int>(errorBlob->GetBufferSize()),
                         static_cast<const char*>(errorBlob->GetBufferPointer()));
        }
        ReleaseDeviceResources();
        return false;
    }

    errorBlob.Reset();
    hr = D3DCompile(kVideoShaderSource, sizeof(kVideoShaderSource) - 1, "video.hlsl", nullptr, nullptr,
                    "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &errorBlob);
    if (FAILED(hr)) {
        if (errorBlob) {
            std::fprintf(stderr, "PS compile error: %.*s\n",
                         static_cast<int>(errorBlob->GetBufferSize()),
                         static_cast<const char*>(errorBlob->GetBufferPointer()));
        }
        ReleaseDeviceResources();
        return false;
    }

    if (FAILED(device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vertexShader_))
        || FAILED(device_->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &pixelShader_))) {
        ReleaseDeviceResources();
        return false;
    }

    D3D11_SAMPLER_DESC samplerDesc{};
    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&samplerDesc, &linearSampler_))) {
        ReleaseDeviceResources();
        return false;
    }

    D3D11_RASTERIZER_DESC rasterDesc{};
    rasterDesc.FillMode = D3D11_FILL_SOLID;
    rasterDesc.CullMode = D3D11_CULL_NONE;
    rasterDesc.DepthClipEnable = FALSE;
    if (FAILED(device_->CreateRasterizerState(&rasterDesc, &rasterizerState_))) {
        ReleaseDeviceResources();
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(VideoShaderConstants);
    cbDesc.Usage = D3D11_USAGE_DEFAULT;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device_->CreateBuffer(&cbDesc, nullptr, &constantBuffer_))) {
        ReleaseDeviceResources();
        return false;
    }

    D3D11_QUERY_DESC queryDesc{};
    queryDesc.Query = D3D11_QUERY_EVENT;
    device_->CreateQuery(&queryDesc, &gpuDrainQuery_);

    return true;
}

void D3D11Renderer::ReleaseDeviceResources() {
    DestroySwapChain(false);
    gpuDrainQuery_.Reset();
    sourceSrv_.Reset();
    sourceTexture_.Reset();
    constantBuffer_.Reset();
    rasterizerState_.Reset();
    linearSampler_.Reset();
    pixelShader_.Reset();
    vertexShader_.Reset();
    factory2_.Reset();
    context_.Reset();
    device_.Reset();
    srcWidth_ = 0;
    srcHeight_ = 0;
    srcAspectNum_ = 0;
    srcAspectDen_ = 0;
    statsSrcWidth_.store(0, std::memory_order_relaxed);
    statsSrcHeight_.store(0, std::memory_order_relaxed);
    hasUploadedFrame_ = false;
    repaintAfterResize_ = false;
}

void D3D11Renderer::DrainGpuCommands() {
    if (!context_) {
        return;
    }
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context_->PSSetShaderResources(0, 1, &nullSrv);

    if (!gpuDrainQuery_) {
        context_->Flush();
        return;
    }

    context_->End(gpuDrainQuery_.Get());
    context_->Flush();

    BOOL completed = FALSE;
    const ULONGLONG deadline = GetTickCount64() + 100;
    while (!stopRequested_.load(std::memory_order_acquire)) {
        const HRESULT hr = context_->GetData(gpuDrainQuery_.Get(), &completed, sizeof(completed), 0);
        if (hr == S_OK && completed) {
            break;
        }
        if (FAILED(hr)) {
            if (IsDeviceLostError(hr)) {
                ReleaseDeviceResources();
            }
            break;
        }
        if (GetTickCount64() >= deadline) {
            break;
        }
        SwitchToThread();
    }
}

void D3D11Renderer::DestroySwapChain(bool invalidateWindow) {
    if (waitableObject_) {
        CloseHandle(waitableObject_);
        waitableObject_ = nullptr;
    }
    if (context_) {
        context_->OMSetRenderTargets(0, nullptr, nullptr);
    }
    backBufferRtv_.Reset();
    swapChain2_.Reset();
    swapChain1_.Reset();
    if (context_) {
        context_->ClearState();
        context_->Flush();
    }
    swapChainWidth_ = 0;
    swapChainHeight_ = 0;
    activeBufferCount_ = 0;
    activeSwapChainFlags_ = 0;
    swapChainUsingTearing_ = false;
    statsBufferCount_.store(0, std::memory_order_relaxed);
    statsTearingActive_.store(false, std::memory_order_relaxed);
    if (invalidateWindow && hwnd_ && IsWindow(hwnd_)) {
        InvalidateRect(hwnd_, nullptr, TRUE);
    }
}

bool D3D11Renderer::RecreateSwapChain(uint32_t width, uint32_t height, bool useTearing) {
    if (!device_ || !factory2_ || !hwnd_ || width == 0 || height == 0) {
        return false;
    }
    DestroySwapChain(false);

    const UINT bufferCount = useTearing ? 3u : 2u;
    const UINT flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
        | (useTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = bufferCount;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = flags;

    HRESULT hr = factory2_->CreateSwapChainForHwnd(device_.Get(), hwnd_, &desc, nullptr, nullptr, &swapChain1_);
    if (FAILED(hr)) {
        return false;
    }

    factory2_->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);

    if (FAILED(swapChain1_.As(&swapChain2_))) {
        DestroySwapChain(false);
        return false;
    }
    if (FAILED(swapChain2_->SetMaximumFrameLatency(1))) {
        DestroySwapChain(false);
        return false;
    }
    waitableObject_ = swapChain2_->GetFrameLatencyWaitableObject();
    if (!waitableObject_) {
        DestroySwapChain(false);
        return false;
    }

    ComPtr<ID3D11Texture2D> backBuffer;
    hr = swapChain1_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr) || FAILED(device_->CreateRenderTargetView(backBuffer.Get(), nullptr, &backBufferRtv_))) {
        DestroySwapChain(false);
        return false;
    }

    swapChainWidth_ = width;
    swapChainHeight_ = height;
    activeBufferCount_ = bufferCount;
    activeSwapChainFlags_ = flags;
    swapChainUsingTearing_ = useTearing;
    repaintAfterResize_ = hasUploadedFrame_ || !active_.load(std::memory_order_acquire);

    statsBufferCount_.store(bufferCount, std::memory_order_relaxed);
    statsTearingActive_.store(useTearing, std::memory_order_relaxed);
    swapChainCreations_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool D3D11Renderer::ResizeSwapChain(uint32_t width, uint32_t height) {
    if (!swapChain1_ || !device_ || width == 0 || height == 0) {
        return false;
    }
    if (context_) {
        context_->OMSetRenderTargets(0, nullptr, nullptr);
    }
    backBufferRtv_.Reset();

    const HRESULT hr = swapChain1_->ResizeBuffers(
        activeBufferCount_,
        width,
        height,
        DXGI_FORMAT_B8G8R8A8_UNORM,
        activeSwapChainFlags_);
    if (FAILED(hr)) {
        if (IsDeviceLostError(hr)) {
            ReleaseDeviceResources();
        } else {
            DestroySwapChain(false);
        }
        return false;
    }

    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(swapChain1_->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))
        || FAILED(device_->CreateRenderTargetView(backBuffer.Get(), nullptr, &backBufferRtv_))) {
        DestroySwapChain(false);
        return false;
    }

    swapChainWidth_ = width;
    swapChainHeight_ = height;
    repaintAfterResize_ = hasUploadedFrame_ || !active_.load(std::memory_order_acquire);
    return true;
}

bool D3D11Renderer::UploadYuy2Frame(const FrameSlot& slot) {
    if (!device_ || !context_ || slot.width < 2 || slot.height < 2 || (slot.width % 2) != 0) {
        return false;
    }

    const int texW = slot.width / 2;
    const int texH = slot.height;
    if (!sourceTexture_ || srcWidth_ != slot.width || srcHeight_ != slot.height) {
        const bool hadPreviousTexture = (sourceTexture_ != nullptr);
        if (hadPreviousTexture) {
            DrainGpuCommands();
            if (!device_ || !context_) {
                return false;
            }
        }

        sourceSrv_.Reset();
        sourceTexture_.Reset();

        D3D11_TEXTURE2D_DESC texDesc{};
        texDesc.Width = static_cast<UINT>(texW);
        texDesc.Height = static_cast<UINT>(texH);
        texDesc.MipLevels = 1;
        texDesc.ArraySize = 1;
        texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texDesc.SampleDesc.Count = 1;
        texDesc.Usage = D3D11_USAGE_DYNAMIC;
        texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        texDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

        HRESULT createHr = device_->CreateTexture2D(&texDesc, nullptr, &sourceTexture_);
        if (SUCCEEDED(createHr)) {
            createHr = device_->CreateShaderResourceView(sourceTexture_.Get(), nullptr, &sourceSrv_);
        }
        if (FAILED(createHr)) {
            sourceSrv_.Reset();
            sourceTexture_.Reset();
            srcWidth_ = 0;
            srcHeight_ = 0;
            srcAspectNum_ = 0;
            srcAspectDen_ = 0;
            hasUploadedFrame_ = false;
            statsSrcWidth_.store(0, std::memory_order_relaxed);
            statsSrcHeight_.store(0, std::memory_order_relaxed);
            if (IsDeviceLostError(createHr) || IsDeviceLostError(device_->GetDeviceRemovedReason())) {
                ReleaseDeviceResources();
            }
            return false;
        }

        const VideoShaderConstants constants{
            static_cast<float>(slot.width),
            static_cast<float>(slot.height),
            1.0f / static_cast<float>(texW),
            1.0f / static_cast<float>(texH),
        };
        context_->UpdateSubresource(constantBuffer_.Get(), 0, nullptr, &constants, 0, 0);

        srcWidth_ = slot.width;
        srcHeight_ = slot.height;
        statsSrcWidth_.store(slot.width, std::memory_order_relaxed);
        statsSrcHeight_.store(slot.height, std::memory_order_relaxed);
        if (hadPreviousTexture) {
            textureReallocations_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    srcAspectNum_ = slot.aspectNum > 0 ? slot.aspectNum : slot.width;
    srcAspectDen_ = slot.aspectDen > 0 ? slot.aspectDen : slot.height;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = context_->Map(sourceTexture_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr)) {
        if (IsDeviceLostError(hr)) {
            ReleaseDeviceResources();
        }
        return false;
    }

    const size_t copyRowBytes = static_cast<size_t>(slot.width) * 2;
    const auto* srcBytes = slot.data.data();
    auto* dstBytes = static_cast<uint8_t*>(mapped.pData);
    if (mapped.RowPitch == static_cast<UINT>(slot.stride) && copyRowBytes == static_cast<size_t>(slot.stride)) {
        std::memcpy(dstBytes, srcBytes, copyRowBytes * static_cast<size_t>(slot.height));
    } else {
        for (int y = 0; y < slot.height; ++y) {
            std::memcpy(dstBytes + static_cast<size_t>(y) * mapped.RowPitch,
                        srcBytes + static_cast<size_t>(y) * static_cast<size_t>(slot.stride),
                        copyRowBytes);
        }
    }
    context_->Unmap(sourceTexture_.Get(), 0);
    hasUploadedFrame_ = true;
    return true;
}

void D3D11Renderer::DrawAndPresent(int64_t frameReceiveQpc) {
    if (!context_ || !swapChain1_ || !backBufferRtv_) {
        return;
    }

    constexpr float kBlack[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    ID3D11RenderTargetView* rtv = backBufferRtv_.Get();
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->ClearRenderTargetView(rtv, kBlack);

    if (hasUploadedFrame_ && sourceSrv_ && srcWidth_ > 0 && srcHeight_ > 0
        && swapChainWidth_ > 0 && swapChainHeight_ > 0) {
        const float dstW = static_cast<float>(swapChainWidth_);
        const float dstH = static_cast<float>(swapChainHeight_);
        const float srcAspect = (srcAspectNum_ > 0 && srcAspectDen_ > 0)
            ? (static_cast<float>(srcAspectNum_) / static_cast<float>(srcAspectDen_))
            : (static_cast<float>(srcWidth_) / static_cast<float>(srcHeight_));
        const float dstAspect = dstW / dstH;

        D3D11_VIEWPORT viewport{};
        viewport.MinDepth = 0.0f;
        viewport.MaxDepth = 1.0f;
        if (dstAspect > srcAspect) {
            viewport.Height = dstH;
            viewport.Width = dstH * srcAspect;
            viewport.TopLeftX = (dstW - viewport.Width) * 0.5f;
            viewport.TopLeftY = 0.0f;
        } else {
            viewport.Width = dstW;
            viewport.Height = dstW / srcAspect;
            viewport.TopLeftX = 0.0f;
            viewport.TopLeftY = (dstH - viewport.Height) * 0.5f;
        }

        context_->RSSetViewports(1, &viewport);
        context_->RSSetState(rasterizerState_.Get());
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->VSSetShader(vertexShader_.Get(), nullptr, 0);
        context_->PSSetShader(pixelShader_.Get(), nullptr, 0);
        ID3D11Buffer* cb = constantBuffer_.Get();
        context_->PSSetConstantBuffers(0, 1, &cb);
        ID3D11ShaderResourceView* srv = sourceSrv_.Get();
        context_->PSSetShaderResources(0, 1, &srv);
        ID3D11SamplerState* sampler = linearSampler_.Get();
        context_->PSSetSamplers(0, 1, &sampler);
        context_->Draw(3, 0);

        ID3D11ShaderResourceView* nullSrv = nullptr;
        context_->PSSetShaderResources(0, 1, &nullSrv);
    }

    const UINT syncInterval = swapChainUsingTearing_ ? 0u : 1u;
    const UINT presentFlags = swapChainUsingTearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    const HRESULT hr = swapChain1_->Present(syncInterval, presentFlags);
    if (FAILED(hr)) {
        if (IsDeviceLostError(hr)) {
            ReleaseDeviceResources();
        }
        return;
    }

    repaintAfterResize_ = false;
    if (frameReceiveQpc > 0) {
        LARGE_INTEGER endQpc{};
        QueryPerformanceCounter(&endQpc);
        lastPresentedQpc_.store(endQpc.QuadPart, std::memory_order_release);
        presentedFrames_.fetch_add(1, std::memory_order_relaxed);
        if (qpcFreq_.QuadPart > 0 && endQpc.QuadPart >= frameReceiveQpc) {
            const double latencyMs = 1000.0 * static_cast<double>(endQpc.QuadPart - frameReceiveQpc)
                / static_cast<double>(qpcFreq_.QuadPart);
            AcquireSRWLockExclusive(&metricsLock_);
            ++latencySamples_;
            latencySumMs_ += latencyMs;
            maxLatencyMs_ = (std::max)(maxLatencyMs_, latencyMs);
            ReleaseSRWLockExclusive(&metricsLock_);
        }

        const UINT activityMsg = frameActivityMsg_.load(std::memory_order_relaxed);
        if (activityMsg != 0 && hwnd_ && !frameActivityNotified_.load(std::memory_order_relaxed)) {
            if (!frameActivityNotified_.exchange(true, std::memory_order_acq_rel)) {
                PostMessageW(hwnd_, activityMsg, 0, 0);
            }
        }
    }
}

void D3D11Renderer::DrawStatusAndPresent() {
    if (!context_ || !swapChain1_ || swapChainWidth_ == 0 || swapChainHeight_ == 0) {
        return;
    }

    std::wstring text;
    AcquireSRWLockShared(&statusLock_);
    text = statusText_;
    ReleaseSRWLockShared(&statusLock_);

    ComPtr<ID3D11Texture2D> backBuffer;
    HRESULT hr = swapChain1_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr) || !backBuffer) {
        if (IsDeviceLostError(hr)) {
            ReleaseDeviceResources();
        }
        statusDirty_.store(true, std::memory_order_release);
        return;
    }

    const int width = static_cast<int>(swapChainWidth_);
    const int height = static_cast<int>(swapChainHeight_);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dibBits = nullptr;
    HDC memDC = CreateCompatibleDC(nullptr);
    HBITMAP dib = memDC ? CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0) : nullptr;
    if (memDC && dib && dibBits) {
        HGDIOBJ oldBmp = SelectObject(memDC, dib);
        RECT area{0, 0, width, height};
        FillRect(memDC, &area, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        if (!text.empty()) {
            SetBkMode(memDC, TRANSPARENT);
            SetTextColor(memDC, RGB(245, 245, 245));
            HGDIOBJ oldFont = SelectObject(memDC, GetStockObject(DEFAULT_GUI_FONT));
            DrawTextW(memDC, text.c_str(), -1, &area, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(memDC, oldFont);
        }
        GdiFlush();

        context_->OMSetRenderTargets(0, nullptr, nullptr);
        context_->UpdateSubresource(backBuffer.Get(), 0, nullptr, dibBits, swapChainWidth_ * 4u, 0);
        SelectObject(memDC, oldBmp);
    } else if (backBufferRtv_) {
        constexpr float kBlack[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        ID3D11RenderTargetView* rtv = backBufferRtv_.Get();
        context_->OMSetRenderTargets(1, &rtv, nullptr);
        context_->ClearRenderTargetView(rtv, kBlack);
    }

    if (dib) {
        DeleteObject(dib);
    }
    if (memDC) {
        DeleteDC(memDC);
    }

    // Present with standard VSync (valid on both tearing and non-tearing Flip-Discard SwapChains).
    // Do NOT increment presentedFrames_ or lastPresentedQpc_ for status frames.
    hr = swapChain1_->Present(1, 0);
    if (FAILED(hr)) {
        if (IsDeviceLostError(hr)) {
            ReleaseDeviceResources();
        }
        statusDirty_.store(true, std::memory_order_release);
        return;
    }
    repaintAfterResize_ = false;
}

void D3D11Renderer::RenderLoop() {
    while (!stopRequested_.load(std::memory_order_acquire)) {
        const bool isActive = active_.load(std::memory_order_acquire);
        const bool isMinimized = minimized_.load(std::memory_order_acquire);
        const uint32_t targetW = desiredWidth_.load(std::memory_order_acquire);
        const uint32_t targetH = desiredHeight_.load(std::memory_order_acquire);

        if (isMinimized || targetW == 0 || targetH == 0) {
            if (!isActive) {
                hasUploadedFrame_ = false;
                frameActivityNotified_.store(false, std::memory_order_release);
            }
            HANDLE idleHandles[2] = {stopEvent_, wakeEvent_};
            const DWORD waitRes = WaitForMultipleObjects(2, idleHandles, FALSE, INFINITE);
            if (waitRes == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        if (!device_ && !CreateDeviceResources()) {
            WaitForSingleObject(stopEvent_, 200);
            continue;
        }

        const bool wantTearing = fullscreen_.load(std::memory_order_acquire)
            && tearingRequested_.load(std::memory_order_acquire)
            && tearingSupported_.load(std::memory_order_acquire);

        if (!swapChain1_ || swapChainUsingTearing_ != wantTearing) {
            if (!RecreateSwapChain(targetW, targetH, wantTearing)) {
                WaitForSingleObject(stopEvent_, 50);
                continue;
            }
        } else if (swapChainWidth_ != targetW || swapChainHeight_ != targetH) {
            if (!ResizeSwapChain(targetW, targetH)) {
                continue;
            }
        }

        if (!isActive) {
            hasUploadedFrame_ = false;
            frameActivityNotified_.store(false, std::memory_order_release);
            const bool needStatusDraw = statusDirty_.exchange(false, std::memory_order_acq_rel) || repaintAfterResize_;
            if (!needStatusDraw) {
                HANDLE idleHandles[2] = {stopEvent_, wakeEvent_};
                const DWORD waitRes = WaitForMultipleObjects(2, idleHandles, FALSE, INFINITE);
                if (waitRes == WAIT_OBJECT_0) {
                    break;
                }
                continue;
            }

            HANDLE presentHandles[2] = {stopEvent_, waitableObject_};
            const DWORD latencyWait = WaitForMultipleObjectsEx(2, presentHandles, FALSE, 1000, TRUE);
            if (latencyWait == WAIT_OBJECT_0) {
                break;
            }
            if (latencyWait != WAIT_OBJECT_0 + 1) {
                statusDirty_.store(true, std::memory_order_release);
                continue;
            }
            DrawStatusAndPresent();
            continue;
        }

        if (!mailbox_->HasPendingFrame() && !repaintAfterResize_) {
            HANDLE idleHandles[2] = {stopEvent_, wakeEvent_};
            const DWORD waitRes = WaitForMultipleObjects(2, idleHandles, FALSE, INFINITE);
            if (waitRes == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        // Wait on the DXGI frame latency waitable object BEFORE drawing every frame (including the first),
        // paired with stopEvent_ so app teardown never stalls on the 1000 ms timeout.
        HANDLE presentHandles[2] = {stopEvent_, waitableObject_};
        const DWORD latencyWait = WaitForMultipleObjectsEx(2, presentHandles, FALSE, 1000, TRUE);
        if (latencyWait == WAIT_OBJECT_0) {
            break;
        }
        if (latencyWait != WAIT_OBJECT_0 + 1) {
            continue;
        }

        int64_t receiveQpc = 0;
        if (const FrameSlot* frame = mailbox_->AcquireLatest()) {
            receiveQpc = frame->receiveQpc;
            const bool uploaded = UploadYuy2Frame(*frame);
            mailbox_->ReleaseLatest();
            if (!uploaded && !device_) {
                continue;
            }
        }

        DrawAndPresent(receiveQpc);
    }

    ReleaseDeviceResources();
}
