#pragma once

#include <stddef.h>
#include <stdint.h>
#include "desktop_metrics.h"

namespace brook {

inline constexpr unsigned PairingQrMaxVersion = 20;
inline constexpr unsigned PairingQrMaxModules = PairingQrMaxVersion * 4 + 17;
inline constexpr unsigned PairingQrBytes = 1 + (PairingQrMaxModules * PairingQrMaxModules + 7) / 8;
inline constexpr unsigned PairingQrQuietModules = 4;
inline constexpr uint32_t PairingCodeSeconds = 600;

struct PairingSheetLayout {
    DesktopRect panel{}, qr{}, words{}, address{}, countdown{}, progress{}, secondary{}, primary{};
    int module = 0;
};

// Compute one centred sheet at the local compositor scale. The QR gets whole
// pixels per module, with four white modules of padding on all four edges.
inline PairingSheetLayout LayoutPairingSheet(uint32_t width, uint32_t height,
                                             const DesktopMetrics& metrics, unsigned modules)
{
    PairingSheetLayout layout{};
    auto px = [&](int value) { return metrics.pixels(value); };
    if (modules && (modules < 21 || modules > PairingQrMaxModules || (modules - 21) % 4))
        return layout;
    const int pad = px(20);
    const int cells = modules ? int(modules + 2 * PairingQrQuietModules) : 0;
    const int module = cells ? (px(280) + cells - 1) / cells : 0;
    const int qrSize = cells * module;
    const int panelWidth = px(500);
    const int panelHeight = modules ? qrSize + px(204) : px(188);
    if (width < uint32_t(panelWidth) || height < uint32_t(panelHeight))
        return layout;
    layout.module = module;
    layout.panel = {int((width - panelWidth) / 2), int((height - panelHeight) / 2),
                    panelWidth, panelHeight};
    const int innerWidth = panelWidth - 2 * pad;
    const int x = layout.panel.x + pad;
    int y = layout.panel.y + px(58);
    if (modules) {
        layout.qr = {layout.panel.x + (panelWidth - qrSize) / 2, y, qrSize, qrSize};
        y += qrSize + px(10);
        layout.words = {x, y, innerWidth, px(48)};
        y += px(48);
        layout.address = {x, y, innerWidth, px(22)};
    }
    const int bottom = layout.panel.y + panelHeight;
    layout.primary = {layout.panel.x + panelWidth - pad - px(112), bottom - px(46), px(112), px(30)};
    layout.secondary = {layout.primary.x - px(88), layout.primary.y, px(80), layout.primary.h};
    layout.countdown = {x, layout.primary.y + px(7), innerWidth - px(210), px(16)};
    layout.progress = {layout.panel.x, bottom - px(3), panelWidth, px(3)};
    return layout;
}

inline uint32_t PairingCountdownSeconds(uint64_t expiry, uint64_t now)
{
    if (expiry <= now) return 0;
    const uint64_t left = expiry - now;
    if (left >= PairingCodeSeconds * 1000u) return PairingCodeSeconds;
    return static_cast<uint32_t>((left + 999) / 1000);
}

inline void PairingCountdownText(char (&out)[24], uint32_t seconds)
{
    constexpr char prefix[] = "Expires in ";
    unsigned at = 0;
    for (; prefix[at]; ++at) out[at] = prefix[at];
    if (seconds > PairingCodeSeconds) seconds = PairingCodeSeconds;
    if (seconds == PairingCodeSeconds) out[at++] = '1';
    out[at++] = char('0' + seconds / 60 % 10);
    out[at++] = ':';
    out[at++] = char('0' + seconds % 60 / 10);
    out[at++] = char('0' + seconds % 10);
    out[at] = 0;
}

struct PairingQr {
    uint8_t encoded[PairingQrBytes]{};
    unsigned Modules() const;
    bool Encode(const uint8_t* data, size_t size);
    bool Dark(unsigned x, unsigned y) const;
    void Clear();
};

struct ChromeStyle;
struct ChromeTarget;

struct PairingSheetPaint {
    const char* title;
    const char* label;
    const char* words;
    const char* address;
    const char* fingerprint;
    const char* primary;
    const char* secondary;
    uint32_t seconds;
    bool primaryFocused;
};

void DrawPairingSheet(const PairingSheetLayout&, const PairingSheetPaint&, const PairingQr*,
                      const ChromeStyle&, const ChromeTarget&);

} // namespace brook
