#include "overlay_layout.h"

#include <algorithm>
#include <cmath>

namespace {

int DipToPx(int dip, UINT dpi) {
    const UINT safeDpi = dpi > 0 ? dpi : 96u;
    return MulDiv(dip, static_cast<int>(safeDpi), 96);
}

float DipToPxF(float dip, float scale) {
    return dip * scale;
}

}  // namespace

OverlayLayout ComputeOverlayLayout(uint32_t clientW,
                                   uint32_t clientH,
                                   UINT dpi,
                                   bool hudVisible,
                                   bool audioInputAvailable,
                                   bool usbSpeedWarning) {
    OverlayLayout layout{};
    const UINT safeDpi = dpi > 0 ? dpi : 96u;
    const float scale = static_cast<float>(safeDpi) / 96.0f;
    layout.dpiScale = scale;
    layout.barCornerRadius = DipToPxF(10.0f, scale);
    layout.hudCornerRadius = DipToPxF(7.0f, scale);

    if (clientW == 0 || clientH == 0) {
        return layout;
    }

    const int logicalClientW = MulDiv(static_cast<int>(clientW), 96, static_cast<int>(safeDpi));
    const bool showAudio = (logicalClientW >= 420);
    const bool showAudioInput = audioInputAvailable && (logicalClientW >= 420);
    layout.showAudioOutput = showAudio;
    layout.showAudioInput = showAudioInput;

    constexpr int kPadX = 10;
    constexpr int kGap = 6;
    constexpr int kBtnSize = 28;
    const int kSliderW = showAudioInput ? 78 : 84;
    const int kAudioW = showAudioInput ? 98 : 118;
    constexpr int kBarH = 38;
    constexpr int kBottomMargin = 16;

    const int barDipW = kPadX * 2
        + kBtnSize          // Mute
        + kGap + kSliderW   // Volume slider
        + (showAudio ? (kGap + kAudioW) : 0)
        + (showAudioInput ? (kGap + kBtnSize) : 0)
        + kGap + kBtnSize   // Pin
        + kGap + kBtnSize   // HUD
        + kGap + kBtnSize   // Info
        + kGap + kBtnSize;  // Fullscreen

    const int barW = DipToPx(barDipW, safeDpi);
    const int barH = DipToPx(kBarH, safeDpi);
    const int bottomMarginPx = DipToPx(kBottomMargin, safeDpi);

    if (static_cast<int>(clientW) >= barW + 8 && static_cast<int>(clientH) >= barH + bottomMarginPx + 8) {
        layout.barFits = true;
        const int left = (static_cast<int>(clientW) - barW) / 2;
        const int top = static_cast<int>(clientH) - bottomMarginPx - barH;
        layout.barWindowRect = RECT{left, top, left + barW, top + barH};

        const float padX = DipToPxF(static_cast<float>(kPadX), scale);
        const float gap = DipToPxF(static_cast<float>(kGap), scale);
        const float btnW = DipToPxF(static_cast<float>(kBtnSize), scale);
        const float btnH = DipToPxF(28.0f, scale);
        const float btnTop = (static_cast<float>(barH) - btnH) * 0.5f;
        const float btnBottom = btnTop + btnH;

        float x = padX;
        layout.muteBtn = OverlayRectF{x, btnTop, x + btnW, btnBottom};
        x += btnW + gap;

        const float sliderW = DipToPxF(static_cast<float>(kSliderW), scale);
        layout.sliderHitRect = OverlayRectF{x, btnTop, x + sliderW, btnBottom};
        const float trackPad = DipToPxF(6.0f, scale);
        const float trackH = DipToPxF(4.0f, scale);
        const float trackTop = (static_cast<float>(barH) - trackH) * 0.5f;
        layout.sliderTrackRect = OverlayRectF{x + trackPad, trackTop, x + sliderW - trackPad, trackTop + trackH};
        x += sliderW + gap;

        if (showAudio) {
            const float audioW = DipToPxF(static_cast<float>(kAudioW), scale);
            layout.audioOutputBtn = OverlayRectF{x, btnTop, x + audioW, btnBottom};
            x += audioW + gap;
        }

        if (showAudioInput) {
            layout.audioInputBtn = OverlayRectF{x, btnTop, x + btnW, btnBottom};
            x += btnW + gap;
        }

        layout.pinBtn = OverlayRectF{x, btnTop, x + btnW, btnBottom};
        x += btnW + gap;

        layout.hudBtn = OverlayRectF{x, btnTop, x + btnW, btnBottom};
        x += btnW + gap;

        layout.infoBtn = OverlayRectF{x, btnTop, x + btnW, btnBottom};
        x += btnW + gap;

        layout.fullscreenBtn = OverlayRectF{x, btnTop, x + btnW, btnBottom};
    }

    if (hudVisible || usbSpeedWarning) {
        const int margin = DipToPx(12, safeDpi);
        const int hudH = DipToPx(28, safeDpi);
        const int maxHudW = DipToPx(520, safeDpi);
        const int availW = static_cast<int>(clientW) - margin * 2;
        if (availW >= DipToPx(160, safeDpi) && static_cast<int>(clientH) >= hudH + margin * 2) {
            layout.hudFits = true;
            const int hudW = (std::min)(maxHudW, availW);
            layout.hudWindowRect = RECT{margin, margin, margin + hudW, margin + hudH};
        }
    }

    return layout;
}

OverlayControlId HitTestFloatingBar(const OverlayLayout& layout, int clientX, int clientY) {
    if (!layout.barFits) {
        return OverlayControlId::None;
    }
    if (clientX < layout.barWindowRect.left || clientX >= layout.barWindowRect.right
        || clientY < layout.barWindowRect.top || clientY >= layout.barWindowRect.bottom) {
        return OverlayControlId::None;
    }

    const float lx = static_cast<float>(clientX - layout.barWindowRect.left);
    const float ly = static_cast<float>(clientY - layout.barWindowRect.top);

    if (layout.muteBtn.Contains(lx, ly)) return OverlayControlId::Mute;
    if (layout.sliderHitRect.Contains(lx, ly)) return OverlayControlId::VolumeSlider;
    if (layout.showAudioOutput && layout.audioOutputBtn.Contains(lx, ly)) return OverlayControlId::AudioOutput;
    if (layout.showAudioInput && layout.audioInputBtn.Contains(lx, ly)) return OverlayControlId::AudioInput;
    if (layout.pinBtn.Contains(lx, ly)) return OverlayControlId::PinMiniMonitor;
    if (layout.hudBtn.Contains(lx, ly)) return OverlayControlId::ToggleHud;
    if (layout.infoBtn.Contains(lx, ly)) return OverlayControlId::Info;
    if (layout.fullscreenBtn.Contains(lx, ly)) return OverlayControlId::Fullscreen;
    return OverlayControlId::None;
}

float SliderValueFromClientX(const OverlayLayout& layout, int clientX) {
    const float lx = static_cast<float>(clientX - layout.barWindowRect.left);
    const float trackW = layout.sliderTrackRect.Width();
    if (trackW <= 1.0f) {
        return 1.0f;
    }
    const float normalized = (lx - layout.sliderTrackRect.left) / trackW;
    return std::clamp(normalized, 0.0f, 1.0f);
}
