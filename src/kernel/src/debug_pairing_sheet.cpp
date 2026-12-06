#include "debug_pairing_sheet.h"
#include "qrcodegen.h"
#include "chrome_style.h"

namespace brook {

static_assert(PairingQrBytes == qrcodegen_BUFFER_LEN_FOR_VERSION(PairingQrMaxVersion));

static void ClearPairingBytes(uint8_t* bytes, size_t size)
{
    volatile uint8_t* out = bytes;
    while (size--) *out++ = 0;
}

bool PairingQr::Encode(const uint8_t* data, size_t size)
{
    Clear();
    if (!data || !size || size > PairingQrBytes) return false;
    uint8_t temporary[PairingQrBytes]{};
    __builtin_memcpy(temporary, data, size);
    const bool ok = qrcodegen_encodeBinary(temporary, size, encoded, qrcodegen_Ecc_MEDIUM,
        1, PairingQrMaxVersion, qrcodegen_Mask_AUTO, true);
    ClearPairingBytes(temporary, sizeof(temporary));
    if (!ok) Clear();
    return ok;
}

unsigned PairingQr::Modules() const
{
    return encoded[0] ? qrcodegen_getSize(encoded) : 0;
}

bool PairingQr::Dark(unsigned x, unsigned y) const
{
    const auto size = Modules();
    return x < size && y < size && qrcodegen_getModule(encoded, int(x), int(y));
}

void PairingQr::Clear()
{
    ClearPairingBytes(encoded, sizeof(encoded));
}

void DrawPairingSheet(const PairingSheetLayout& layout, const PairingSheetPaint& model,
                      const PairingQr* qr, const ChromeStyle& style, const ChromeTarget& target)
{
    if (!layout.panel.w) return;
    const auto& palette = style.P();
    const auto px = [&](int value) { return style.metrics->pixels(value); };
    const auto& panel = layout.panel;
    using Font = ChromeFont;
    ChromeListStorage<36, 1024> storage{};
    auto dl = ChromeListOn(storage);
    dl.Fill(panel.x, panel.y, panel.w, panel.h, palette.launcher | 0xff000000u);
    dl.Fill(panel.x, panel.y, panel.w, 1, palette.launcherBorder | 0xff000000u);
    dl.Text(Font::Hero, panel.x + px(20), panel.y + px(16), model.title, palette.text, panel.w - px(40));

    const auto centered = [&](DesktopRect r, const char* text, Font font, uint32_t color) {
        if (!text || !*text) return;
        int x = r.x;
        const int width = style.TextWidth(text, font);
        if (width < r.w) x += (r.w - width) / 2;
        dl.Text(font, x, r.y, text, color, r.x + r.w - x);
    };

    char first[97]{}, second[97]{}, endpoint[38]{}, countdown[24]{};
    if (qr && layout.qr.w) {
        size_t length = 0;
        while (length < sizeof(first)-1 && model.words[length]) ++length;
        size_t split = length;
        if (style.TextWidth(model.words, Font::Hero) > layout.words.w) {
            size_t best = length;
            for (size_t i = 1; i < length; ++i) {
                if (model.words[i] != ' ') continue;
                const size_t distance = i > length/2 ? i - length/2 : length/2 - i;
                if (distance < best) { best = distance; split = i; }
            }
        }
        __builtin_memcpy(first, model.words, split);
        if (split < length) __builtin_memcpy(second, model.words + split + 1, length - split - 1);
        auto words = layout.words;
        centered(words, first, Font::Hero, palette.text);
        words.y += px(23);
        centered(words, second, Font::Hero, palette.text);
        unsigned n = 0;
        while (n < 22 && model.address[n]) { endpoint[n] = model.address[n]; ++n; }
        endpoint[n++] = ' '; endpoint[n++] = ' ';
        for (unsigned i = 0; i < 8 && model.fingerprint[i]; ++i) {
            if (i == 4) endpoint[n++] = '-';
            endpoint[n++] = model.fingerprint[i];
        }
        centered(layout.address, endpoint, Font::Label, palette.secondaryText);
        PairingCountdownText(countdown,model.seconds);
        dl.Text(Font::Label, layout.countdown.x, layout.countdown.y, countdown,
                palette.secondaryText, layout.countdown.w);
        dl.Fill(layout.progress.x, layout.progress.y, layout.progress.w, layout.progress.h,
                palette.launcherBorder | 0xff000000u);
        const auto left = model.seconds <= PairingCodeSeconds ? model.seconds : PairingCodeSeconds;
        dl.Fill(layout.progress.x, layout.progress.y, layout.progress.w * int(left) / int(PairingCodeSeconds),
                layout.progress.h, palette.accent | 0xff000000u);
    } else if (model.label && *model.label) {
        dl.Text(Font::Body, panel.x + px(20), panel.y + px(75), model.label, palette.text, panel.w - px(40));
    }

    const auto button = [&](DesktopRect r, const char* text, bool focused) {
        if (!text || !*text) return;
        dl.MaterialRect(r, (focused ? palette.accent : palette.launcherBorder) | 0xff000000u, px(4));
        dl.MaterialRect({r.x+1, r.y+1, r.w-2, r.h-2}, palette.launcher | 0xff000000u, px(3));
        r.y += (r.h - style.Line(Font::Label)) / 2;
        centered(r, text, Font::Label, palette.text);
    };
    button(layout.secondary, model.secondary, !model.primaryFocused);
    button(layout.primary, model.primary, model.primaryFocused);
    ChromeExecute(dl, target, *style.fonts);
    if (qr && layout.qr.w) {
        const int margin = layout.module * int(PairingQrQuietModules);
        const int x = layout.qr.x + margin, y = layout.qr.y + margin;
        ChromeFillRect(target, layout.qr.x, layout.qr.y, layout.qr.w, layout.qr.h, 0xffffffffu);
        for (unsigned row = 0; row < qr->Modules(); ++row) {
            unsigned col = 0;
            while (col < qr->Modules()) {
                if (!qr->Dark(col,row)) { ++col; continue; }
                const unsigned start = col++;
                while (qr->Dark(col,row)) ++col;
                ChromeFillRect(target, x + int(start) * layout.module, y + int(row) * layout.module,
                               int(col-start) * layout.module, layout.module, 0xff000000u);
            }
        }
    }
    ClearPairingBytes(reinterpret_cast<uint8_t*>(storage.text), sizeof(storage.text));
    ClearPairingBytes(reinterpret_cast<uint8_t*>(first), sizeof(first));
    ClearPairingBytes(reinterpret_cast<uint8_t*>(second), sizeof(second));
    ClearPairingBytes(reinterpret_cast<uint8_t*>(endpoint), sizeof(endpoint));
    ClearPairingBytes(reinterpret_cast<uint8_t*>(countdown), sizeof(countdown));
}

} // namespace brook
