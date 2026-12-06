#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <dxgi1_5.h>
#include <dcomp.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

#include "dshow_sink.h"
#include "overlay_layout.h"

class D3D11Renderer {
public:
    struct Stats {
        uint64_t presentedFrames = 0;
        double avgLatencyMs = 0.0;
        double maxLatencyMs = 0.0;
        UINT bufferCount = 0;
        bool tearingSupported = false;
        bool tearingActive = false;
        bool tearingRequested = false;
        bool usingCompositionSwapChain = false;
        float windowOpacity = 1.0f;
        int currentWidth = 0;
        int currentHeight = 0;
        uint64_t textureReallocations = 0;
        uint64_t swapChainCreations = 0;
    };

    D3D11Renderer() = default;
    ~D3D11Renderer();

    D3D11Renderer(const D3D11Renderer&) = delete;
    D3D11Renderer& operator=(const D3D11Renderer&) = delete;

    bool Start(HWND hwnd, LatestFrameMailbox* mailbox, bool initialAllowTearing);
    void Stop();

    void SetActive(bool active);
    void SetWindowSize(uint32_t width, uint32_t height, bool minimized);
    void SetFullscreen(bool fullscreen);
    bool ToggleAllowTearing();
    void SetFrameActivityNotification(UINT message);
    void SetStatusText(const wchar_t* text);
    void SetDpi(UINT dpi);
    void SetWindowOpacity(float opacity);
    void SetOverlaySnapshot(const OverlaySnapshot& snapshot);
    void RearmFrameActivityNotification();
    bool HasRecentPresentedFrame(uint64_t maxAgeMs) const;

    void ResetMetrics();
    uint64_t PresentedFrames() const;
    Stats GetStats() const;

private:
    bool CreateDeviceResources();
    void ReleaseDeviceResources();
    void DrainGpuCommands();
    bool RecreateSwapChain(uint32_t width, uint32_t height, bool useTearing);
    bool ResizeSwapChain(uint32_t width, uint32_t height);
    void DestroySwapChain(bool invalidateWindow);
    void DetachCompositionTree();
    void UpdateOverlayVisuals();
    bool DrawFloatingBarSurface(const OverlaySnapshot& snap, const OverlayLayout& layout);
    bool DrawHudSurface(const OverlaySnapshot& snap, const OverlayLayout& layout);
    bool UploadYuy2Frame(const FrameSlot& slot);
    void DrawAndPresent(int64_t frameReceiveQpc);
    void DrawStatusAndPresent();
    void RenderLoop();

    HWND hwnd_ = nullptr;
    LatestFrameMailbox* mailbox_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    HANDLE wakeEvent_ = nullptr;
    std::thread renderThread_;

    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> active_{false};
    std::atomic<bool> minimized_{false};
    std::atomic<bool> fullscreen_{false};
    std::atomic<bool> tearingRequested_{false};
    std::atomic<bool> tearingSupported_{false};
    std::atomic<uint32_t> desiredWidth_{0};
    std::atomic<uint32_t> desiredHeight_{0};
    std::atomic<UINT> currentDpi_{96};
    std::atomic<float> desiredOpacity_{1.0f};
    std::atomic<bool> overlayDirty_{true};
    std::atomic<bool> opacityDirty_{false};

    // Accessed only on renderThread_
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIFactory2> factory2_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain1_;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> swapChain2_;
    HANDLE waitableObject_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> backBufferRtv_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixelShader_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linearSampler_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizerState_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constantBuffer_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> sourceTexture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sourceSrv_;
    Microsoft::WRL::ComPtr<ID3D11Query> gpuDrainQuery_;

    // Direct2D / DirectWrite / DirectComposition resources (renderThread_ only)
    Microsoft::WRL::ComPtr<ID2D1Factory1> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1Device> d2dDevice_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> d2dContext_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcompDevice_;
    Microsoft::WRL::ComPtr<IDCompositionTarget> dcompTarget_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> rootVisual_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> videoVisual_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> barVisual_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> hudVisual_;
    Microsoft::WRL::ComPtr<IDCompositionSurface> barSurface_;
    Microsoft::WRL::ComPtr<IDCompositionSurface> hudSurface_;
    Microsoft::WRL::ComPtr<IDCompositionEffectGroup> opacityEffectGroup_;

    uint32_t swapChainWidth_ = 0;
    uint32_t swapChainHeight_ = 0;
    UINT activeBufferCount_ = 0;
    UINT activeSwapChainFlags_ = 0;
    bool swapChainUsingTearing_ = false;
    bool swapChainIsComposition_ = false;
    bool videoAttached_ = false;
    bool barAttached_ = false;
    bool hudAttached_ = false;
    uint32_t barSurfW_ = 0;
    uint32_t barSurfH_ = 0;
    uint32_t hudSurfW_ = 0;
    uint32_t hudSurfH_ = 0;
    float appliedOpacity_ = 1.0f;

    int srcWidth_ = 0;
    int srcHeight_ = 0;
    int srcAspectNum_ = 0;
    int srcAspectDen_ = 0;
    bool hasUploadedFrame_ = false;
    bool repaintAfterResize_ = false;

    LARGE_INTEGER qpcFreq_{};
    mutable SRWLOCK metricsLock_ = SRWLOCK_INIT;
    mutable SRWLOCK statusLock_ = SRWLOCK_INIT;
    mutable SRWLOCK overlayLock_ = SRWLOCK_INIT;
    std::wstring statusText_;
    OverlaySnapshot overlaySnapshot_{};
    std::atomic<bool> statusDirty_{true};
    std::atomic<UINT> frameActivityMsg_{0};
    std::atomic<bool> frameActivityNotified_{false};
    std::atomic<int64_t> lastPresentedQpc_{0};
    std::atomic<uint64_t> presentedFrames_{0};
    std::atomic<UINT> statsBufferCount_{0};
    std::atomic<bool> statsTearingActive_{false};
    std::atomic<bool> statsCompositionActive_{false};
    std::atomic<int> statsSrcWidth_{0};
    std::atomic<int> statsSrcHeight_{0};
    std::atomic<uint64_t> textureReallocations_{0};
    std::atomic<uint64_t> swapChainCreations_{0};
    uint64_t latencySamples_ = 0;
    double latencySumMs_ = 0.0;
    double maxLatencyMs_ = 0.0;
};
