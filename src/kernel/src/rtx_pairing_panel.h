#pragma once

#include <stdint.h>
#include "debug_pairing_sheet.h"
#include "desktop_metrics.h"

namespace brook {

// The protected RTX pairing panel: stage 1 (consent) and stage 2 (code).
// Every size and colour that the runtime, the native hit areas and the
// painter use is here, so the final look can be tuned in one place.
// Sizes are logical pixels at 100% and follow the desktop scale.
enum class RtxPairingPanelKind : uint8_t { Consent, Code };

struct RtxPairingPanelStyle {
    // Fixed protected-panel colours, matching the inert fixture: a static
    // blue panel with an amber stripe. They are deliberately not themeable,
    // so the panel never looks like an ordinary app sheet.
    static constexpr uint32_t Background = 0xff25344au;
    static constexpr uint32_t Stripe = 0xffdfae59u;
    static constexpr uint32_t Text = 0xfff3f5f8u;
    static constexpr uint32_t Secondary = 0xffb7c3d3u;
    static constexpr uint32_t ButtonEdge = 0xff53688au;
    static constexpr uint32_t ButtonFocus = 0xffdfae59u;
    static constexpr uint32_t QrLight = 0xffffffffu;
    static constexpr uint32_t QrDark = 0xff000000u;

    static constexpr int Width = 560;
    static constexpr int StripeHeight = 6;
    static constexpr int Pad = 24;
    static constexpr int TitleTop = 20;      // below the stripe
    static constexpr int TitleHeight = 32;
    static constexpr int Gap = 12;
    static constexpr int BodyLine = 24;      // consent text, three lines
    static constexpr int QrTarget = 360;     // QR box including its quiet zone
    static constexpr int WordsLine = 32;     // two lines of words
    static constexpr int AddressHeight = 22;
    static constexpr int FooterHeight = 64;
    static constexpr int ButtonWidth = 136;
    static constexpr int ButtonHeight = 34;
    static constexpr int ButtonGap = 12;
    static constexpr int ButtonRadius = 6;
    static constexpr int OutputMargin = 32;  // minimum gap to the output edge
    static constexpr unsigned MinModulePixels = 2;
    static constexpr uint64_t MaxRasterBytes = 8ull * 1024 * 1024;

    static constexpr const char* ConsentTitle = "Pair this PC with Mission Control?";
    static constexpr const char* ConsentLine1 = "A pairing code will appear on this screen.";
    static constexpr const char* ConsentLine2 = "Screen capture is paused while it is shown.";
    static constexpr const char* ConsentPersistent = "Super+Enter: allow forever (including after reboot)";
    static constexpr const char* ConsentConfirm = "This boot   Enter";
    static constexpr const char* ConsentDecline = "Cancel   Esc";
    static constexpr const char* CodeTitle = "Pair with Mission Control";
    static constexpr const char* CodeDecline = "Cancel   Esc";
};

struct RtxPairingPanelLayout {
    int width = 0, height = 0;
    DesktopRect title{}, body{}, qr{}, words{}, address{}, countdown{}, primary{}, secondary{};
    int module = 0;  // QR pixels per module; 0 for consent
};

namespace rtx_pairing_panel {
// Pixel sizes are summed from individually scaled parts, exactly as the
// layout places them, so extent and layout never disagree by rounding.
inline int HeaderPixels(const DesktopMetrics& m)
{
    using S = RtxPairingPanelStyle;
    return m.pixels(S::StripeHeight) + m.pixels(S::TitleTop) + m.pixels(S::TitleHeight) + m.pixels(S::Gap);
}
inline int CodeFooterPixels(const DesktopMetrics& m)
{
    using S = RtxPairingPanelStyle;
    return m.pixels(S::Gap) + 2 * m.pixels(S::WordsLine) + m.pixels(S::AddressHeight) + m.pixels(S::FooterHeight);
}
inline int ConsentPixels(const DesktopMetrics& m)
{
    using S = RtxPairingPanelStyle;
    return HeaderPixels(m) + 3 * m.pixels(S::BodyLine) + m.pixels(S::FooterHeight);
}
inline constexpr int SmallestQrBox()
{
    return int((21 + 2 * PairingQrQuietModules) * RtxPairingPanelStyle::MinModulePixels);
}
} // namespace rtx_pairing_panel

// The raster extent of one stage's panel on an output of the given size.
// Returns false when the output cannot show it legibly.
inline bool RtxPairingPanelExtent(RtxPairingPanelKind kind, uint32_t outputWidth, uint32_t outputHeight,
                                  const DesktopMetrics& metrics, uint32_t& width, uint32_t& height)
{
    using S = RtxPairingPanelStyle;
    width = height = 0;
    if (!outputWidth || !outputHeight || outputWidth > 16384 || outputHeight > 16384) return false;
    const auto px = [&](int value) { return metrics.pixels(value); };
    const int margin = px(S::OutputMargin);
    const int maxWidth = int(outputWidth) - 2 * margin, maxHeight = int(outputHeight) - 2 * margin;
    int w = px(S::Width) < maxWidth ? px(S::Width) : maxWidth;
    int h = 0;
    if (kind == RtxPairingPanelKind::Consent) {
        h = rtx_pairing_panel::ConsentPixels(metrics);
    } else {
        const int fixed = rtx_pairing_panel::HeaderPixels(metrics) + rtx_pairing_panel::CodeFooterPixels(metrics);
        int box = px(S::QrTarget);
        if (box > w - 2 * px(S::Pad)) box = w - 2 * px(S::Pad);
        if (fixed + box > maxHeight) box = maxHeight - fixed;
        // The protected CE layer is bounded. Shrink only the QR to fit.
        const uint64_t rowBytes = uint64_t(w > 0 ? w : 0) * 4;
        if (rowBytes && uint64_t(fixed + box) * rowBytes > S::MaxRasterBytes)
            box = int(S::MaxRasterBytes / rowBytes) - fixed;
        if (box < rtx_pairing_panel::SmallestQrBox()) return false;
        h = fixed + box;
    }
    if (w < px(320) || h <= 0 || h > maxHeight || uint64_t(w) * uint64_t(h) * 4 > S::MaxRasterBytes)
        return false;
    width = uint32_t(w);
    height = uint32_t(h);
    return true;
}

// Positions inside a raster of any size. For the code stage the QR takes
// whole pixels per module and keeps its four-module quiet zone.
inline RtxPairingPanelLayout RtxPairingLayoutPanel(RtxPairingPanelKind kind, uint32_t width, uint32_t height,
                                                   const DesktopMetrics& metrics, unsigned modules)
{
    using S = RtxPairingPanelStyle;
    RtxPairingPanelLayout layout{};
    const auto px = [&](int value) { return metrics.pixels(value); };
    if (width < 64 || height < 64 || width > 8192 || height > 8192) return layout;
    const int w = int(width), h = int(height), pad = px(S::Pad);
    const int inner = w - 2 * pad;
    if (inner <= 0) return layout;
    const int titleY = px(S::StripeHeight) + px(S::TitleTop);
    layout.title = {pad, titleY, inner, px(S::TitleHeight)};
    const int contentY = rtx_pairing_panel::HeaderPixels(metrics);
    const int footerY = h - px(S::FooterHeight);
    const int buttonY = footerY + (px(S::FooterHeight) - px(S::ButtonHeight)) / 2;
    const int buttonW = px(S::ButtonWidth), buttonH = px(S::ButtonHeight);
    layout.secondary = {w - pad - buttonW, buttonY, buttonW, buttonH};
    if (kind == RtxPairingPanelKind::Consent) {
        if (modules) return {};
        layout.body = {pad, contentY, inner, 3 * px(S::BodyLine)};
        layout.primary = layout.secondary;
        layout.secondary.x = layout.primary.x - px(S::ButtonGap) - buttonW;
        if (layout.secondary.x < pad || layout.body.y + layout.body.h > footerY) return {};
    } else {
        if (modules < 21 || modules > PairingQrMaxModules || (modules - 21) % 4) return {};
        const int wordsY = footerY - px(S::AddressHeight) - 2 * px(S::WordsLine);
        int box = wordsY - px(S::Gap) - contentY;
        if (box > inner) box = inner;
        if (box > px(S::QrTarget)) box = px(S::QrTarget);
        const int cells = int(modules + 2 * PairingQrQuietModules);
        const int module = box > 0 ? box / cells : 0;
        if (module < int(S::MinModulePixels)) return {};
        const int size = module * cells;
        layout.module = module;
        layout.qr = {(w - size) / 2, contentY + (box - size) / 2, size, size};
        layout.words = {pad, wordsY, inner, 2 * px(S::WordsLine)};
        layout.address = {pad, wordsY + 2 * px(S::WordsLine), inner, px(S::AddressHeight)};
        layout.countdown = {pad, footerY, layout.secondary.x - pad - px(S::ButtonGap), px(S::FooterHeight)};
    }
    layout.width = w;
    layout.height = h;
    return layout;
}

} // namespace brook
