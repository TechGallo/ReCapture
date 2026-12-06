#include "d3d11_renderer.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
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

D2D1_RECT_F ToD2DRect(const OverlayRectF& r) {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

D2D1_ROUNDED_RECT ToRounded(const OverlayRectF& r, float radius) {
    return D2D1::RoundedRect(ToD2DRect(r), radius, radius);
}

void DrawButtonBackdrop(ID2D1DeviceContext* ctx,
                        ID2D1SolidColorBrush* brush,
                        const OverlayRectF& rect,
                        float radius,
                        OverlayControlId id,
                        OverlayControlId hovered,
                        OverlayControlId pressed) {
    if (pressed == id) {
        brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f));
        ctx->FillRoundedRectangle(ToRounded(rect, radius), brush);
    } else if (hovered == id) {
        brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f));
        ctx->FillRoundedRectangle(ToRounded(rect, radius), brush);
    }
}

void DrawSpeakerIcon(ID2D1DeviceContext* ctx,
                     ID2D1SolidColorBrush* brush,
                     const OverlayRectF& box,
                     float scale,
                     float volume,
                     bool muted) {
    const float cx = (box.left + box.right) * 0.5f;
    const float cy = (box.top + box.bottom) * 0.5f;
    const float stroke = 1.6f * scale;

    if (muted) {
        brush->SetColor(D2D1::ColorF(1.0f, 0.62f, 0.04f, 1.0f));
    } else {
        brush->SetColor(D2D1::ColorF(0.95f, 0.96f, 0.98f, 1.0f));
    }

    // Speaker body + horn
    const float bodyW = 3.5f * scale;
    const float bodyH = 5.0f * scale;
    const float x0 = cx - 7.0f * scale;
    ctx->FillRectangle(D2D1::RectF(x0, cy - bodyH * 0.5f, x0 + bodyW, cy + bodyH * 0.5f), brush);

    ctx->DrawLine(D2D1::Point2F(x0 + bodyW, cy - bodyH * 0.5f),
                  D2D1::Point2F(x0 + bodyW + 4.5f * scale, cy - 5.5f * scale),
                  brush, stroke);
    ctx->DrawLine(D2D1::Point2F(x0 + bodyW + 4.5f * scale, cy - 5.5f * scale),
                  D2D1::Point2F(x0 + bodyW + 4.5f * scale, cy + 5.5f * scale),
                  brush, stroke);
    ctx->DrawLine(D2D1::Point2F(x0 + bodyW + 4.5f * scale, cy + 5.5f * scale),
                  D2D1::Point2F(x0 + bodyW, cy + bodyH * 0.5f),
                  brush, stroke);

    if (muted || volume <= 0.001f) {
        ctx->DrawLine(D2D1::Point2F(cx + 2.5f * scale, cy - 3.5f * scale),
                      D2D1::Point2F(cx + 7.5f * scale, cy + 3.5f * scale),
                      brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx + 7.5f * scale, cy - 3.5f * scale),
                      D2D1::Point2F(cx + 2.5f * scale, cy + 3.5f * scale),
                      brush, stroke);
    } else {
        // Sound waves
        const float wx1 = cx + 3.2f * scale;
        ctx->DrawLine(D2D1::Point2F(wx1, cy - 2.6f * scale),
                      D2D1::Point2F(wx1 + 1.4f * scale, cy),
                      brush, stroke);
        ctx->DrawLine(D2D1::Point2F(wx1 + 1.4f * scale, cy),
                      D2D1::Point2F(wx1, cy + 2.6f * scale),
                      brush, stroke);
        if (volume >= 0.45f) {
            const float wx2 = cx + 6.2f * scale;
            ctx->DrawLine(D2D1::Point2F(wx2, cy - 4.6f * scale),
                          D2D1::Point2F(wx2 + 1.8f * scale, cy),
                          brush, stroke);
            ctx->DrawLine(D2D1::Point2F(wx2 + 1.8f * scale, cy),
                          D2D1::Point2F(wx2, cy + 4.6f * scale),
                          brush, stroke);
        }
    }
}

void DrawPinIcon(ID2D1DeviceContext* ctx,
                 ID2D1SolidColorBrush* brush,
                 const OverlayRectF& box,
                 float scale,
                 bool active);

void DrawAudioInputIcon(ID2D1DeviceContext* ctx,
                        ID2D1SolidColorBrush* brush,
                        const OverlayRectF& box,
                        float scale,
                        bool analogActive) {
    const float cx = (box.left + box.right) * 0.5f;
    const float cy = (box.top + box.bottom) * 0.5f;
    const float stroke = 1.6f * scale;

    if (analogActive) {
        // 3.5 mm Chat Link headset / analog line-in glyph in accent cyan
        brush->SetColor(D2D1::ColorF(0.30f, 0.76f, 1.0f, 1.0f));
        const float arcW = 5.6f * scale;
        const float topY = cy - 5.2f * scale;
        const float midY = cy - 0.5f * scale;
        const float botY = cy + 4.8f * scale;
        // Headband top & sides
        ctx->DrawLine(D2D1::Point2F(cx - arcW * 0.65f, topY),
                      D2D1::Point2F(cx + arcW * 0.65f, topY), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx - arcW, midY),
                      D2D1::Point2F(cx - arcW * 0.65f, topY), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx + arcW, midY),
                      D2D1::Point2F(cx + arcW * 0.65f, topY), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx - arcW, midY),
                      D2D1::Point2F(cx - arcW, botY), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx + arcW, midY),
                      D2D1::Point2F(cx + arcW, botY), brush, stroke);
        // Earcups
        ctx->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(cx - arcW - 1.2f * scale, cy + 0.5f * scale, cx - arcW + 2.4f * scale, botY + 1.0f * scale),
                1.0f * scale, 1.0f * scale),
            brush);
        ctx->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(cx + arcW - 2.4f * scale, cy + 0.5f * scale, cx + arcW + 1.2f * scale, botY + 1.0f * scale),
                1.0f * scale, 1.0f * scale),
            brush);
    } else {
        // HDMI connector glyph in neutral white
        brush->SetColor(D2D1::ColorF(0.95f, 0.96f, 0.98f, 1.0f));
        const float topW = 6.5f * scale;
        const float botW = 4.6f * scale;
        const float topY = cy - 3.6f * scale;
        const float midY = cy + 0.8f * scale;
        const float botY = cy + 3.6f * scale;
        ctx->DrawLine(D2D1::Point2F(cx - topW, topY), D2D1::Point2F(cx + topW, topY), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx - topW, topY), D2D1::Point2F(cx - topW, midY), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx + topW, topY), D2D1::Point2F(cx + topW, midY), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx - topW, midY), D2D1::Point2F(cx - botW, botY), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx + topW, midY), D2D1::Point2F(cx + botW, botY), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx - botW, botY), D2D1::Point2F(cx + botW, botY), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx - 3.2f * scale, cy), D2D1::Point2F(cx + 3.2f * scale, cy), brush, stroke * 0.9f);
    }
}

void DrawPinIcon(ID2D1DeviceContext* ctx,
                 ID2D1SolidColorBrush* brush,
                 const OverlayRectF& box,
                 float scale,
                 bool active) {
    const float cx = (box.left + box.right) * 0.5f;
    const float cy = (box.top + box.bottom) * 0.5f;
    const float stroke = 1.6f * scale;

    if (active) {
        brush->SetColor(D2D1::ColorF(0.30f, 0.76f, 1.0f, 1.0f));
    } else {
        brush->SetColor(D2D1::ColorF(0.95f, 0.96f, 0.98f, 1.0f));
    }

    const D2D1_RECT_F head = D2D1::RectF(cx - 4.0f * scale, cy - 6.0f * scale, cx + 4.0f * scale, cy - 3.5f * scale);
    const D2D1_RECT_F neck = D2D1::RectF(cx - 2.5f * scale, cy - 3.5f * scale, cx + 2.5f * scale, cy + 0.5f * scale);
    const D2D1_RECT_F base = D2D1::RectF(cx - 5.5f * scale, cy + 0.5f * scale, cx + 5.5f * scale, cy + 2.3f * scale);
    if (active) {
        ctx->FillRectangle(head, brush);
        ctx->FillRectangle(neck, brush);
        ctx->FillRectangle(base, brush);
    } else {
        ctx->DrawRectangle(head, brush, stroke * 0.85f);
        ctx->DrawRectangle(neck, brush, stroke * 0.85f);
        ctx->DrawLine(D2D1::Point2F(base.left, base.bottom), D2D1::Point2F(base.right, base.bottom), brush, stroke);
    }
    ctx->DrawLine(D2D1::Point2F(cx, cy + 2.3f * scale), D2D1::Point2F(cx, cy + 7.2f * scale), brush, stroke);
}

void DrawHudGaugeIcon(ID2D1DeviceContext* ctx,
                      ID2D1SolidColorBrush* brush,
                      const OverlayRectF& box,
                      float scale,
                      bool active) {
    const float cx = (box.left + box.right) * 0.5f;
    const float cy = (box.top + box.bottom) * 0.5f;
    const float stroke = 1.6f * scale;

    if (active) {
        brush->SetColor(D2D1::ColorF(0.30f, 0.76f, 1.0f, 1.0f));
    } else {
        brush->SetColor(D2D1::ColorF(0.95f, 0.96f, 0.98f, 1.0f));
    }

    const D2D1_ELLIPSE ring = D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.5f * scale, 6.5f * scale);
    ctx->DrawEllipse(ring, brush, stroke);
    ctx->DrawLine(D2D1::Point2F(cx, cy + 1.0f * scale),
                  D2D1::Point2F(cx + 3.8f * scale, cy - 3.2f * scale),
                  brush, stroke);
    ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 1.0f * scale), 1.4f * scale, 1.4f * scale), brush);
}

void DrawInfoIcon(ID2D1DeviceContext* ctx,
                  ID2D1SolidColorBrush* brush,
                  const OverlayRectF& box,
                  float scale) {
    const float cx = (box.left + box.right) * 0.5f;
    const float cy = (box.top + box.bottom) * 0.5f;
    const float stroke = 1.6f * scale;

    brush->SetColor(D2D1::ColorF(0.95f, 0.96f, 0.98f, 1.0f));
    ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.5f * scale, 6.5f * scale), brush, stroke);
    ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 3.0f * scale), 1.05f * scale, 1.05f * scale), brush);
    ctx->DrawLine(D2D1::Point2F(cx, cy - 0.5f * scale), D2D1::Point2F(cx, cy + 4.0f * scale), brush, stroke);
}

void DrawFullscreenIcon(ID2D1DeviceContext* ctx,
                        ID2D1SolidColorBrush* brush,
                        const OverlayRectF& box,
                        float scale,
                        bool fullscreen) {
    const float cx = (box.left + box.right) * 0.5f;
    const float cy = (box.top + box.bottom) * 0.5f;
    const float stroke = 1.6f * scale;
    const float d = 5.5f * scale;
    const float arm = 3.2f * scale;

    brush->SetColor(fullscreen ? D2D1::ColorF(0.30f, 0.76f, 1.0f, 1.0f)
                               : D2D1::ColorF(0.95f, 0.96f, 0.98f, 1.0f));

    if (!fullscreen) {
        // Outward corner brackets
        ctx->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx - d + arm, cy - d), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx - d, cy - d + arm), brush, stroke);

        ctx->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx + d - arm, cy - d), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx + d, cy - d + arm), brush, stroke);

        ctx->DrawLine(D2D1::Point2F(cx - d, cy + d), D2D1::Point2F(cx - d + arm, cy + d), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx - d, cy + d), D2D1::Point2F(cx - d, cy + d - arm), brush, stroke);

        ctx->DrawLine(D2D1::Point2F(cx + d, cy + d), D2D1::Point2F(cx + d - arm, cy + d), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx + d, cy + d), D2D1::Point2F(cx + d, cy + d - arm), brush, stroke);
    } else {
        // Inward corner brackets
        const float in = 2.0f * scale;
        ctx->DrawLine(D2D1::Point2F(cx - in, cy - in), D2D1::Point2F(cx - in - arm, cy - in), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx - in, cy - in), D2D1::Point2F(cx - in, cy - in - arm), brush, stroke);

        ctx->DrawLine(D2D1::Point2F(cx + in, cy - in), D2D1::Point2F(cx + in + arm, cy - in), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx + in, cy - in), D2D1::Point2F(cx + in, cy - in - arm), brush, stroke);

        ctx->DrawLine(D2D1::Point2F(cx - in, cy + in), D2D1::Point2F(cx - in - arm, cy + in), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx - in, cy + in), D2D1::Point2F(cx - in, cy + in + arm), brush, stroke);

        ctx->DrawLine(D2D1::Point2F(cx + in, cy + in), D2D1::Point2F(cx + in + arm, cy + in), brush, stroke);
        ctx->DrawLine(D2D1::Point2F(cx + in, cy + in), D2D1::Point2F(cx + in, cy + in + arm), brush, stroke);
    }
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
    overlayDirty_.store(true, std::memory_order_release);
    opacityDirty_.store(false, std::memory_order_release);
    ResetMetrics();

    RECT rect{};
    GetClientRect(hwnd_, &rect);
    const uint32_t w = rect.right > 0 ? static_cast<uint32_t>(rect.right) : 0;
    const uint32_t h = rect.bottom > 0 ? static_cast<uint32_t>(rect.bottom) : 0;
    desiredWidth_.store(w, std::memory_order_release);
    desiredHeight_.store(h, std::memory_order_release);
    minimized_.store(IsIconic(hwnd_) != FALSE || w == 0 || h == 0, std::memory_order_release);

    const UINT dpi = GetDpiForWindow(hwnd_);
    currentDpi_.store(dpi > 0 ? dpi : 96u, std::memory_order_release);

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
        overlayDirty_.store(true, std::memory_order_release);
    }
    if (wakeEvent_) {
        SetEvent(wakeEvent_);
    }
}

void D3D11Renderer::SetFullscreen(bool fullscreen) {
    fullscreen_.store(fullscreen, std::memory_order_release);
    overlayDirty_.store(true, std::memory_order_release);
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

void D3D11Renderer::SetDpi(UINT dpi) {
    const UINT safeDpi = dpi > 0 ? dpi : 96u;
    if (currentDpi_.exchange(safeDpi, std::memory_order_acq_rel) != safeDpi) {
        statusDirty_.store(true, std::memory_order_release);
        overlayDirty_.store(true, std::memory_order_release);
        if (wakeEvent_) {
            SetEvent(wakeEvent_);
        }
    }
}

void D3D11Renderer::SetWindowOpacity(float opacity) {
    const float clamped = std::clamp(opacity, 0.1f, 1.0f);
    desiredOpacity_.store(clamped, std::memory_order_release);
    opacityDirty_.store(true, std::memory_order_release);
    if (wakeEvent_) {
        SetEvent(wakeEvent_);
    }
}

void D3D11Renderer::SetOverlaySnapshot(const OverlaySnapshot& snapshot) {
    AcquireSRWLockExclusive(&overlayLock_);
    overlaySnapshot_ = snapshot;
    ReleaseSRWLockExclusive(&overlayLock_);
    overlayDirty_.store(true, std::memory_order_release);
    if (wakeEvent_) {
        SetEvent(wakeEvent_);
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
    stats.usingCompositionSwapChain = statsCompositionActive_.load(std::memory_order_relaxed);
    stats.windowOpacity = desiredOpacity_.load(std::memory_order_acquire);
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

    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(device_.As(&multithread))) {
        multithread->SetMultithreadProtected(TRUE);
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

    // Direct2D + DirectWrite + DirectComposition initialization on renderThread_
    if (SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2dFactory_)))) {
        if (SUCCEEDED(d2dFactory_->CreateDevice(dxgiDevice.Get(), &d2dDevice_))) {
            d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dContext_);
        }
    }
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf()));

    if (SUCCEEDED(DCompositionCreateDevice(dxgiDevice.Get(), IID_PPV_ARGS(&dcompDevice_)))) {
        dcompDevice_->CreateVisual(&rootVisual_);
        dcompDevice_->CreateVisual(&videoVisual_);
        dcompDevice_->CreateVisual(&barVisual_);
        dcompDevice_->CreateVisual(&hudVisual_);
    }

    overlayDirty_.store(true, std::memory_order_release);
    opacityDirty_.store(true, std::memory_order_release);
    return true;
}

void D3D11Renderer::DetachCompositionTree() {
    if (videoVisual_) {
        videoVisual_->SetContent(nullptr);
    }
    if (barVisual_) {
        barVisual_->SetContent(nullptr);
    }
    if (hudVisual_) {
        hudVisual_->SetContent(nullptr);
    }
    if (rootVisual_) {
        rootVisual_->RemoveAllVisuals();
        rootVisual_->SetEffect(nullptr);
    }
    if (dcompTarget_) {
        dcompTarget_->SetRoot(nullptr);
    }
    if (dcompDevice_) {
        dcompDevice_->Commit();
    }
    dcompTarget_.Reset();
    barSurface_.Reset();
    hudSurface_.Reset();
    opacityEffectGroup_.Reset();
    videoAttached_ = false;
    barAttached_ = false;
    hudAttached_ = false;
    barSurfW_ = 0;
    barSurfH_ = 0;
    hudSurfW_ = 0;
    hudSurfH_ = 0;
    appliedOpacity_ = 1.0f;
}

void D3D11Renderer::ReleaseDeviceResources() {
    DestroySwapChain(false);
    hudVisual_.Reset();
    barVisual_.Reset();
    videoVisual_.Reset();
    rootVisual_.Reset();
    dcompTarget_.Reset();
    dcompDevice_.Reset();
    dwriteFactory_.Reset();
    d2dContext_.Reset();
    d2dDevice_.Reset();
    d2dFactory_.Reset();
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
    DetachCompositionTree();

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
    swapChainIsComposition_ = false;
    statsBufferCount_.store(0, std::memory_order_relaxed);
    statsTearingActive_.store(false, std::memory_order_relaxed);
    statsCompositionActive_.store(false, std::memory_order_relaxed);
    if (invalidateWindow && hwnd_ && IsWindow(hwnd_)) {
        InvalidateRect(hwnd_, nullptr, TRUE);
    }
}

bool D3D11Renderer::RecreateSwapChain(uint32_t width, uint32_t height, bool useTearing) {
    if (!device_ || !factory2_ || !hwnd_ || width == 0 || height == 0) {
        return false;
    }
    DestroySwapChain(false);

    const bool useComposition = !useTearing && dcompDevice_ && rootVisual_ && videoVisual_;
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

    HRESULT hr = E_FAIL;
    if (useComposition) {
        hr = factory2_->CreateSwapChainForComposition(device_.Get(), &desc, nullptr, &swapChain1_);
        if (FAILED(hr)) {
            return false;
        }
        hr = dcompDevice_->CreateTargetForHwnd(hwnd_, TRUE, &dcompTarget_);
        if (FAILED(hr)
            || FAILED(videoVisual_->SetContent(swapChain1_.Get()))
            || FAILED(rootVisual_->AddVisual(videoVisual_.Get(), FALSE, nullptr))
            || FAILED(dcompTarget_->SetRoot(rootVisual_.Get()))
            || FAILED(dcompDevice_->Commit())) {
            DestroySwapChain(false);
            return false;
        }
        videoAttached_ = true;
    } else {
        hr = factory2_->CreateSwapChainForHwnd(device_.Get(), hwnd_, &desc, nullptr, nullptr, &swapChain1_);
        if (FAILED(hr)) {
            return false;
        }
        factory2_->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);
    }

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
    swapChainIsComposition_ = useComposition;
    repaintAfterResize_ = hasUploadedFrame_ || !active_.load(std::memory_order_acquire);
    overlayDirty_.store(true, std::memory_order_release);
    opacityDirty_.store(true, std::memory_order_release);

    statsBufferCount_.store(bufferCount, std::memory_order_relaxed);
    statsTearingActive_.store(useTearing, std::memory_order_relaxed);
    statsCompositionActive_.store(useComposition, std::memory_order_relaxed);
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
    overlayDirty_.store(true, std::memory_order_release);
    return true;
}

bool D3D11Renderer::DrawFloatingBarSurface(const OverlaySnapshot& snap, const OverlayLayout& layout) {
    if (!dcompDevice_ || !d2dContext_ || !dwriteFactory_ || !barVisual_) {
        return false;
    }
    const uint32_t w = static_cast<uint32_t>(layout.barWindowRect.right - layout.barWindowRect.left);
    const uint32_t h = static_cast<uint32_t>(layout.barWindowRect.bottom - layout.barWindowRect.top);
    if (w == 0 || h == 0) {
        return false;
    }

    if (!barSurface_ || barSurfW_ != w || barSurfH_ != h) {
        barVisual_->SetContent(nullptr);
        barSurface_.Reset();
        if (FAILED(dcompDevice_->CreateSurface(w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                                               DXGI_ALPHA_MODE_PREMULTIPLIED, &barSurface_))) {
            barSurfW_ = 0;
            barSurfH_ = 0;
            return false;
        }
        barSurfW_ = w;
        barSurfH_ = h;
        barVisual_->SetContent(barSurface_.Get());
    }

    ComPtr<IDXGISurface> dxgiSurface;
    POINT offset{};
    HRESULT hr = barSurface_->BeginDraw(nullptr, IID_PPV_ARGS(&dxgiSurface), &offset);
    if (FAILED(hr) || !dxgiSurface) {
        return false;
    }

    D2D1_BITMAP_PROPERTIES1 bp{};
    bp.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bp.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    bp.dpiX = 96.0f;
    bp.dpiY = 96.0f;
    bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;

    ComPtr<ID2D1Bitmap1> targetBitmap;
    hr = d2dContext_->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &bp, &targetBitmap);
    if (FAILED(hr) || !targetBitmap) {
        barSurface_->EndDraw();
        return false;
    }

    d2dContext_->SetTarget(targetBitmap.Get());
    d2dContext_->SetDpi(96.0f, 96.0f);
    d2dContext_->BeginDraw();

    const float ox = static_cast<float>(offset.x);
    const float oy = static_cast<float>(offset.y);
    const float fw = static_cast<float>(w);
    const float fh = static_cast<float>(h);
    d2dContext_->PushAxisAlignedClip(D2D1::RectF(ox, oy, ox + fw, oy + fh), D2D1_ANTIALIAS_MODE_ALIASED);
    d2dContext_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    d2dContext_->SetTransform(D2D1::Matrix3x2F::Translation(ox, oy));

    ComPtr<ID2D1SolidColorBrush> brush;
    if (SUCCEEDED(d2dContext_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &brush))) {
        const float scale = layout.dpiScale;

        // Pill background & crisp border
        brush->SetColor(D2D1::ColorF(0.11f, 0.11f, 0.13f, 0.88f));
        const D2D1_ROUNDED_RECT bg = D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, fw - 0.5f, fh - 0.5f),
                                                       layout.barCornerRadius, layout.barCornerRadius);
        d2dContext_->FillRoundedRectangle(bg, brush.Get());
        brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f));
        d2dContext_->DrawRoundedRectangle(bg, brush.Get(), 1.0f * scale);

        const float btnRadius = 6.0f * scale;
        DrawButtonBackdrop(d2dContext_.Get(), brush.Get(), layout.muteBtn, btnRadius,
                           OverlayControlId::Mute, snap.hoveredControl, snap.pressedControl);
        DrawSpeakerIcon(d2dContext_.Get(), brush.Get(), layout.muteBtn, scale, snap.volume, snap.muted);

        // Logarithmic volume slider track + active fill + thumb
        const float trackRadius = layout.sliderTrackRect.Height() * 0.5f;
        brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f));
        d2dContext_->FillRoundedRectangle(ToRounded(layout.sliderTrackRect, trackRadius), brush.Get());

        const float clampedVol = std::clamp(snap.volume, 0.0f, 1.0f);
        const float fillWidth = layout.sliderTrackRect.Width() * clampedVol;
        if (fillWidth > 0.5f) {
            const OverlayRectF fillRect{
                layout.sliderTrackRect.left,
                layout.sliderTrackRect.top,
                layout.sliderTrackRect.left + fillWidth,
                layout.sliderTrackRect.bottom,
            };
            brush->SetColor(snap.muted ? D2D1::ColorF(0.65f, 0.65f, 0.68f, 0.70f)
                                       : D2D1::ColorF(0.30f, 0.76f, 1.0f, 1.0f));
            d2dContext_->FillRoundedRectangle(ToRounded(fillRect, trackRadius), brush.Get());
        }

        const float thumbX = layout.sliderTrackRect.left + fillWidth;
        const float thumbY = (layout.sliderTrackRect.top + layout.sliderTrackRect.bottom) * 0.5f;
        const float thumbR = (snap.hoveredControl == OverlayControlId::VolumeSlider
                              || snap.pressedControl == OverlayControlId::VolumeSlider)
            ? 6.0f * scale : 5.0f * scale;
        brush->SetColor(D2D1::ColorF(0.98f, 0.98f, 1.0f, 1.0f));
        d2dContext_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, thumbY), thumbR, thumbR), brush.Get());

        // Audio output selector pill
        if (layout.showAudioOutput) {
            if (snap.pressedControl == OverlayControlId::AudioOutput) {
                brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f));
            } else if (snap.hoveredControl == OverlayControlId::AudioOutput) {
                brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f));
            } else {
                brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f));
            }
            d2dContext_->FillRoundedRectangle(ToRounded(layout.audioOutputBtn, btnRadius), brush.Get());

            ComPtr<IDWriteTextFormat> textFormat;
            if (SUCCEEDED(dwriteFactory_->CreateTextFormat(
                    L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL, 11.5f * scale, L"", &textFormat))) {
                textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                textFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                ComPtr<IDWriteInlineObject> ellipsis;
                if (SUCCEEDED(dwriteFactory_->CreateEllipsisTrimmingSign(textFormat.Get(), &ellipsis))) {
                    textFormat->SetTrimming(&trimming, ellipsis.Get());
                }
                const std::wstring& label = snap.audioDeviceLabel.empty() ? L"Sistema" : snap.audioDeviceLabel;
                brush->SetColor(D2D1::ColorF(0.95f, 0.96f, 0.98f, 0.95f));
                const D2D1_RECT_F textRect = D2D1::RectF(
                    layout.audioOutputBtn.left + 8.0f * scale,
                    layout.audioOutputBtn.top,
                    layout.audioOutputBtn.right - 18.0f * scale,
                    layout.audioOutputBtn.bottom);
                d2dContext_->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()),
                                       textFormat.Get(), textRect, brush.Get());
            }

            // Downward chevron
            const float chevX = layout.audioOutputBtn.right - 11.0f * scale;
            const float chevY = (layout.audioOutputBtn.top + layout.audioOutputBtn.bottom) * 0.5f;
            brush->SetColor(D2D1::ColorF(0.85f, 0.87f, 0.92f, 0.9f));
            d2dContext_->DrawLine(D2D1::Point2F(chevX - 3.0f * scale, chevY - 1.5f * scale),
                                  D2D1::Point2F(chevX, chevY + 1.8f * scale),
                                  brush.Get(), 1.4f * scale);
            d2dContext_->DrawLine(D2D1::Point2F(chevX, chevY + 1.8f * scale),
                                  D2D1::Point2F(chevX + 3.0f * scale, chevY - 1.5f * scale),
                                  brush.Get(), 1.4f * scale);
        }

        // HD60 S Audio input selector (HDMI vs 3.5 mm Chat Link)
        if (layout.showAudioInput) {
            DrawButtonBackdrop(d2dContext_.Get(), brush.Get(), layout.audioInputBtn, btnRadius,
                               OverlayControlId::AudioInput, snap.hoveredControl, snap.pressedControl);
            DrawAudioInputIcon(d2dContext_.Get(), brush.Get(), layout.audioInputBtn, scale, snap.hd60sAnalogAudioActive);
        }

        // Pin (Always-on-Top mini-monitor), HUD, Info, Fullscreen
        DrawButtonBackdrop(d2dContext_.Get(), brush.Get(), layout.pinBtn, btnRadius,
                           OverlayControlId::PinMiniMonitor, snap.hoveredControl, snap.pressedControl);
        DrawPinIcon(d2dContext_.Get(), brush.Get(), layout.pinBtn, scale, snap.miniMonitorActive);

        DrawButtonBackdrop(d2dContext_.Get(), brush.Get(), layout.hudBtn, btnRadius,
                           OverlayControlId::ToggleHud, snap.hoveredControl, snap.pressedControl);
        DrawHudGaugeIcon(d2dContext_.Get(), brush.Get(), layout.hudBtn, scale, snap.hudVisible);

        DrawButtonBackdrop(d2dContext_.Get(), brush.Get(), layout.infoBtn, btnRadius,
                           OverlayControlId::Info, snap.hoveredControl, snap.pressedControl);
        DrawInfoIcon(d2dContext_.Get(), brush.Get(), layout.infoBtn, scale);

        DrawButtonBackdrop(d2dContext_.Get(), brush.Get(), layout.fullscreenBtn, btnRadius,
                           OverlayControlId::Fullscreen, snap.hoveredControl, snap.pressedControl);
        DrawFullscreenIcon(d2dContext_.Get(), brush.Get(), layout.fullscreenBtn, scale, snap.fullscreenActive);
    }

    d2dContext_->SetTransform(D2D1::Matrix3x2F::Identity());
    d2dContext_->PopAxisAlignedClip();
    const HRESULT endHr = d2dContext_->EndDraw();
    d2dContext_->SetTarget(nullptr);
    barSurface_->EndDraw();

    if (SUCCEEDED(endHr)) {
        barVisual_->SetOffsetX(static_cast<float>(layout.barWindowRect.left));
        barVisual_->SetOffsetY(static_cast<float>(layout.barWindowRect.top));
        return true;
    }
    return false;
}

bool D3D11Renderer::DrawHudSurface(const OverlaySnapshot& snap, const OverlayLayout& layout) {
    if (!dcompDevice_ || !d2dContext_ || !dwriteFactory_ || !hudVisual_) {
        return false;
    }
    const uint32_t w = static_cast<uint32_t>(layout.hudWindowRect.right - layout.hudWindowRect.left);
    const uint32_t h = static_cast<uint32_t>(layout.hudWindowRect.bottom - layout.hudWindowRect.top);
    if (w == 0 || h == 0) {
        return false;
    }

    if (!hudSurface_ || hudSurfW_ != w || hudSurfH_ != h) {
        hudVisual_->SetContent(nullptr);
        hudSurface_.Reset();
        if (FAILED(dcompDevice_->CreateSurface(w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                                               DXGI_ALPHA_MODE_PREMULTIPLIED, &hudSurface_))) {
            hudSurfW_ = 0;
            hudSurfH_ = 0;
            return false;
        }
        hudSurfW_ = w;
        hudSurfH_ = h;
        hudVisual_->SetContent(hudSurface_.Get());
    }

    ComPtr<IDXGISurface> dxgiSurface;
    POINT offset{};
    HRESULT hr = hudSurface_->BeginDraw(nullptr, IID_PPV_ARGS(&dxgiSurface), &offset);
    if (FAILED(hr) || !dxgiSurface) {
        return false;
    }

    D2D1_BITMAP_PROPERTIES1 bp{};
    bp.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bp.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    bp.dpiX = 96.0f;
    bp.dpiY = 96.0f;
    bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;

    ComPtr<ID2D1Bitmap1> targetBitmap;
    hr = d2dContext_->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &bp, &targetBitmap);
    if (FAILED(hr) || !targetBitmap) {
        hudSurface_->EndDraw();
        return false;
    }

    d2dContext_->SetTarget(targetBitmap.Get());
    d2dContext_->SetDpi(96.0f, 96.0f);
    d2dContext_->BeginDraw();

    const float ox = static_cast<float>(offset.x);
    const float oy = static_cast<float>(offset.y);
    const float fw = static_cast<float>(w);
    const float fh = static_cast<float>(h);
    d2dContext_->PushAxisAlignedClip(D2D1::RectF(ox, oy, ox + fw, oy + fh), D2D1_ANTIALIAS_MODE_ALIASED);
    d2dContext_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    d2dContext_->SetTransform(D2D1::Matrix3x2F::Translation(ox, oy));

    const std::wstring& displayText = snap.hudVisible ? snap.hudText : snap.usbWarningText;
    ComPtr<ID2D1SolidColorBrush> brush;
    if (SUCCEEDED(d2dContext_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &brush))) {
        const float scale = layout.dpiScale;
        if (snap.usbSpeedWarning) {
            brush->SetColor(D2D1::ColorF(0.22f, 0.13f, 0.03f, 0.92f));
        } else {
            brush->SetColor(D2D1::ColorF(0.09f, 0.09f, 0.10f, 0.85f));
        }
        const D2D1_ROUNDED_RECT bg = D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, fw - 0.5f, fh - 0.5f),
                                                       layout.hudCornerRadius, layout.hudCornerRadius);
        d2dContext_->FillRoundedRectangle(bg, brush.Get());
        if (snap.usbSpeedWarning) {
            brush->SetColor(D2D1::ColorF(0.98f, 0.65f, 0.08f, 0.88f));
        } else {
            brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f));
        }
        d2dContext_->DrawRoundedRectangle(bg, brush.Get(), 1.0f * scale);

        ComPtr<IDWriteTextFormat> textFormat;
        if (SUCCEEDED(dwriteFactory_->CreateTextFormat(
                L"Consolas", nullptr, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, 11.5f * scale, L"", &textFormat))) {
            textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            textFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(dwriteFactory_->CreateEllipsisTrimmingSign(textFormat.Get(), &ellipsis))) {
                textFormat->SetTrimming(&trimming, ellipsis.Get());
            }
            brush->SetColor(snap.usbSpeedWarning ? D2D1::ColorF(1.0f, 0.94f, 0.80f, 0.98f)
                                                 : D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.96f));
            const D2D1_RECT_F textRect = D2D1::RectF(10.0f * scale, 0.0f, fw - 10.0f * scale, fh);
            d2dContext_->DrawTextW(displayText.c_str(), static_cast<UINT32>(displayText.size()),
                                   textFormat.Get(), textRect, brush.Get());
        }
    }

    d2dContext_->SetTransform(D2D1::Matrix3x2F::Identity());
    d2dContext_->PopAxisAlignedClip();
    const HRESULT endHr = d2dContext_->EndDraw();
    d2dContext_->SetTarget(nullptr);
    hudSurface_->EndDraw();

    if (SUCCEEDED(endHr)) {
        hudVisual_->SetOffsetX(static_cast<float>(layout.hudWindowRect.left));
        hudVisual_->SetOffsetY(static_cast<float>(layout.hudWindowRect.top));
        return true;
    }
    return false;
}

void D3D11Renderer::UpdateOverlayVisuals() {
    if (!dcompDevice_ || !rootVisual_) {
        return;
    }

    OverlaySnapshot snap{};
    AcquireSRWLockShared(&overlayLock_);
    snap = overlaySnapshot_;
    ReleaseSRWLockShared(&overlayLock_);

    const UINT dpi = currentDpi_.load(std::memory_order_acquire);
    const OverlayLayout layout = ComputeOverlayLayout(
        swapChainWidth_, swapChainHeight_, dpi, snap.hudVisible,
        snap.hd60sAudioInputAvailable, snap.usbSpeedWarning);
    const bool wantBar = snap.barVisible && layout.barFits;
    const bool wantAlertOnly = !snap.hudVisible && snap.usbSpeedWarning && !snap.usbWarningText.empty() && layout.hudFits;
    const bool wantHud = (snap.hudVisible && layout.hudFits && !snap.hudText.empty()) || wantAlertOnly;

    bool needCommit = false;

    // GPU opacity via IDCompositionEffectGroup on rootVisual_ when using Composition SwapChain
    const float targetOpacity = swapChainIsComposition_ ? desiredOpacity_.load(std::memory_order_acquire) : 1.0f;
    if (std::fabs(targetOpacity - appliedOpacity_) > 0.001f) {
        if (targetOpacity < 0.999f) {
            if (!opacityEffectGroup_) {
                dcompDevice_->CreateEffectGroup(&opacityEffectGroup_);
            }
            if (opacityEffectGroup_) {
                opacityEffectGroup_->SetOpacity(targetOpacity);
                rootVisual_->SetEffect(opacityEffectGroup_.Get());
                appliedOpacity_ = targetOpacity;
                needCommit = true;
            }
        } else {
            rootVisual_->SetEffect(nullptr);
            opacityEffectGroup_.Reset();
            appliedOpacity_ = 1.0f;
            needCommit = true;
        }
    }

    // In tearing HWND mode, bind dcompTarget_ ONLY when an overlay visual is active;
    // release it completely when overlays are hidden so DWM keeps pure Independent Flip.
    if (!swapChainIsComposition_) {
        if ((wantBar || wantHud) && !dcompTarget_ && hwnd_) {
            if (SUCCEEDED(dcompDevice_->CreateTargetForHwnd(hwnd_, TRUE, &dcompTarget_))) {
                dcompTarget_->SetRoot(rootVisual_.Get());
                needCommit = true;
            }
        }
    }

    if (wantBar && (dcompTarget_ != nullptr)) {
        if (DrawFloatingBarSurface(snap, layout)) {
            if (!barAttached_ && barVisual_) {
                rootVisual_->AddVisual(barVisual_.Get(), FALSE, nullptr);
                barAttached_ = true;
            }
            needCommit = true;
        }
    } else {
        if (barAttached_ && barVisual_) {
            rootVisual_->RemoveVisual(barVisual_.Get());
            barAttached_ = false;
            needCommit = true;
        }
        if (barVisual_) {
            barVisual_->SetContent(nullptr);
        }
        if (barSurface_) {
            barSurface_.Reset();
            barSurfW_ = 0;
            barSurfH_ = 0;
            needCommit = true;
        }
    }

    if (wantHud && (dcompTarget_ != nullptr)) {
        if (DrawHudSurface(snap, layout)) {
            if (!hudAttached_ && hudVisual_) {
                rootVisual_->AddVisual(hudVisual_.Get(), FALSE, nullptr);
                hudAttached_ = true;
            }
            needCommit = true;
        }
    } else {
        if (hudAttached_ && hudVisual_) {
            rootVisual_->RemoveVisual(hudVisual_.Get());
            hudAttached_ = false;
            needCommit = true;
        }
        if (hudVisual_) {
            hudVisual_->SetContent(nullptr);
        }
        if (hudSurface_) {
            hudSurface_.Reset();
            hudSurfW_ = 0;
            hudSurfH_ = 0;
            needCommit = true;
        }
    }

    if (!swapChainIsComposition_ && !barAttached_ && !hudAttached_ && dcompTarget_) {
        dcompTarget_->SetRoot(nullptr);
        dcompDevice_->Commit();
        dcompTarget_.Reset();
        needCommit = false;
    }

    if (needCommit) {
        dcompDevice_->Commit();
    }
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

    bool drewD2D = false;
    if (d2dContext_ && dwriteFactory_) {
        ComPtr<IDXGISurface> dxgiBackBuffer;
        if (SUCCEEDED(backBuffer.As(&dxgiBackBuffer))) {
            D2D1_BITMAP_PROPERTIES1 bp{};
            bp.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
            bp.pixelFormat.alphaMode = D2D1_ALPHA_MODE_IGNORE;
            bp.dpiX = 96.0f;
            bp.dpiY = 96.0f;
            bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;

            ComPtr<ID2D1Bitmap1> targetBitmap;
            if (SUCCEEDED(d2dContext_->CreateBitmapFromDxgiSurface(dxgiBackBuffer.Get(), &bp, &targetBitmap))) {
                context_->OMSetRenderTargets(0, nullptr, nullptr);
                d2dContext_->SetTarget(targetBitmap.Get());
                d2dContext_->SetDpi(96.0f, 96.0f);
                d2dContext_->SetTransform(D2D1::Matrix3x2F::Identity());
                d2dContext_->BeginDraw();
                d2dContext_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));

                if (!text.empty()) {
                    const UINT dpi = currentDpi_.load(std::memory_order_acquire);
                    const float fontSize = 16.0f * static_cast<float>(dpi > 0 ? dpi : 96u) / 96.0f;
                    ComPtr<IDWriteTextFormat> textFormat;
                    ComPtr<ID2D1SolidColorBrush> textBrush;
                    if (SUCCEEDED(dwriteFactory_->CreateTextFormat(
                            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                            DWRITE_FONT_STRETCH_NORMAL, fontSize, L"", &textFormat))
                        && SUCCEEDED(d2dContext_->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.95f, 0.96f, 1.0f), &textBrush))) {
                        textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        const D2D1_RECT_F layoutRect = D2D1::RectF(
                            16.0f, 0.0f,
                            static_cast<float>(swapChainWidth_) - 16.0f,
                            static_cast<float>(swapChainHeight_));
                        d2dContext_->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()),
                                               textFormat.Get(), layoutRect, textBrush.Get());
                    }
                }
                drewD2D = SUCCEEDED(d2dContext_->EndDraw());
                d2dContext_->SetTarget(nullptr);
            }
        }
    }

    if (!drewD2D && backBufferRtv_) {
        constexpr float kBlack[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        ID3D11RenderTargetView* rtv = backBufferRtv_.Get();
        context_->OMSetRenderTargets(1, &rtv, nullptr);
        context_->ClearRenderTargetView(rtv, kBlack);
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

        const bool needOverlayUpdate = overlayDirty_.exchange(false, std::memory_order_acq_rel)
            || opacityDirty_.exchange(false, std::memory_order_acq_rel);
        if (needOverlayUpdate) {
            UpdateOverlayVisuals();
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
