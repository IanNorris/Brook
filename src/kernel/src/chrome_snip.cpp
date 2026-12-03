// Screenshot overlay and toast chrome (see chrome_snip.h). Freestanding.
#include "chrome_snip.h"

namespace brook {

using SN = ChromeSnipMetrics;
using CF = ChromeFont;

namespace {
int Px(const ChromeStyle& s, int base) { return static_cast<int>(s.M(static_cast<uint32_t>(base))); }

// A hairline on a material surface (chrome_shell.cpp's rim colour).
uint32_t Hairline(const ChromeStyle& s, uint32_t surface) {
    return s.MaterialColor(ChromeBlendColor(s.P().text, surface, s.P().chromeDark ? 36 : 61));
}

const char* ButtonLabel(unsigned i) {
    static const char* const labels[] = {"Region", "Window", "Full screen"};
    return i < 3 ? labels[i] : "";
}
ChromeGlyph ButtonGlyph(unsigned i) {
    static const ChromeGlyph glyphs[] = {ChromeGlyph::SnipRegion, ChromeGlyph::SnipWindow, ChromeGlyph::SnipScreen,
                                         ChromeGlyph::Close};
    return glyphs[i < 4 ? i : 3];
}

char* Decimal(char* out, uint32_t value) {
    char digits[12];
    unsigned n = 0;
    do { digits[n++] = char('0' + value % 10); value /= 10; } while (value);
    while (n) *out++ = digits[--n];
    *out = 0;
    return out;
}
} // namespace

ChromeSnipToolbarLayout ChromeSnipToolbarLayoutFor(const ChromeStyle& s, const DesktopRect& head) {
    ChromeSnipToolbarLayout l{};
    const int pad = Px(s, SN::Pad), bh = Px(s, SN::ButtonH), padX = Px(s, SN::ButtonPadX);
    const int icon = Px(s, SN::Icon), gap = Px(s, SN::IconGap), sepGap = Px(s, SN::SeparatorGap);
    int widths[4];
    for (unsigned i = 0; i < 3; ++i) widths[i] = 2 * padX + icon + gap + s.TextWidth(ButtonLabel(i), CF::Body);
    widths[3] = bh;
    const int pillW = pad + widths[0] + widths[1] + widths[2] + 2 * sepGap + 1 + widths[3] + pad;
    const int pillH = Px(s, SN::PillH);
    l.hits.pill = {head.x + (head.w - pillW) / 2, head.y + Px(s, SN::Top), pillW, pillH};
    int x = l.hits.pill.x + pad;
    const int y = l.hits.pill.y + (pillH - bh) / 2;
    for (unsigned i = 0; i < 3; ++i) { l.hits.buttons[i] = {x, y, widths[i], bh}; x += widths[i]; }
    l.separator = {x + sepGap, l.hits.pill.y + (pillH - Px(s, SN::SeparatorH)) / 2, 1, Px(s, SN::SeparatorH)};
    x += 2 * sepGap + 1;
    l.hits.buttons[3] = {x, y, widths[3], bh};
    l.radius = s.glass ? Px(s, SN::ShellRadius) : 0;
    return l;
}

void ChromeBuildSnipToolbar(const ChromeSnipToolbarLayout& l, SnipMode mode, SnipButton hover,
                            const ChromeStyle& s, ChromeDisplayList& dl) {
    const auto& p = s.P();
    const DesktopRect& pill = l.hits.pill;
    dl.Fill(pill.x, pill.y, pill.w, pill.h, s.MaterialColor(p.launcher));
    if (s.glass) dl.MaterialOutline(pill, Hairline(s, p.launcher), unsigned(l.radius));
    else {
        dl.Fill(pill.x, pill.y, pill.w, 1, 0xff000000u | p.launcherBorder);
        dl.Fill(pill.x, pill.y + pill.h - 1, pill.w, 1, 0xff000000u | p.launcherBorder);
        dl.Fill(pill.x, pill.y, 1, pill.h, 0xff000000u | p.launcherBorder);
        dl.Fill(pill.x + pill.w - 1, pill.y, 1, pill.h, 0xff000000u | p.launcherBorder);
    }
    const int icon = Px(s, SN::Icon), radius = Px(s, SN::ButtonRadius);
    for (unsigned i = 0; i < 4; ++i) {
        const DesktopRect& b = l.hits.buttons[i];
        const bool selected = i < 2 && unsigned(mode) == i;
        const bool hovered = unsigned(hover) == i + 1;
        uint32_t ink = p.text;
        if (selected) {
            dl.MaterialRect(b, 0xff000000u | (hovered ? ChromeBlendColor(0xffffff, p.accent, 28) : p.accent), unsigned(radius));
            ink = p.onAccent;
        } else if (hovered && i == 3) {
            dl.MaterialRect(b, 0xff000000u | p.closeHover, unsigned(radius));
            ink = p.closeText;
        } else if (hovered) {
            dl.MaterialRect(b, s.MaterialColor(p.taskHover), unsigned(radius));
        }
        if (i == 3) {
            dl.Glyph(ChromeGlyph::Close, b.x + (b.w - icon) / 2, b.y + (b.h - icon) / 2, ink);
            continue;
        }
        const int left = b.x + Px(s, SN::ButtonPadX);
        dl.Glyph(ButtonGlyph(i), left, b.y + (b.h - icon) / 2, ink);
        dl.Text(CF::Body, left + icon + Px(s, SN::IconGap), b.y + (b.h - s.Line(CF::Body)) / 2, ButtonLabel(i), ink);
    }
    dl.Fill(l.separator.x, l.separator.y, l.separator.w, l.separator.h, s.glass ? Hairline(s, p.launcher)
                                                                               : 0xff000000u | p.separator);
}

ChromeSnipLabel ChromeSnipLabelFor(const ChromeStyle& s, const DesktopRect& head, int32_t mx, int32_t my,
                                   uint32_t width, uint32_t height) {
    ChromeSnipLabel l{};
    char* at = Decimal(l.text, width);
    *at++ = ' ';
    for (const char* t = BROOK_CHROME_TIMES; *t;) *at++ = *t++;
    *at++ = ' ';
    Decimal(at, height);
    const int w = s.TextWidth(l.text, CF::Label) + 2 * Px(s, SN::LabelPadX);
    const int h = s.Line(CF::Label) + 2 * Px(s, SN::LabelPadY);
    const int off = Px(s, SN::LabelOffset);
    int x = mx + off, y = my + off;
    if (x + w > head.x + head.w) x = mx - off - w;
    if (y + h > head.y + head.h) y = my - off - h;
    if (x < head.x) x = head.x;
    if (y < head.y) y = head.y;
    l.rect = {x, y, w, h};
    l.radius = s.glass ? Px(s, SN::LabelRadius) : 0;
    return l;
}

void ChromeBuildSnipLabel(const ChromeSnipLabel& l, const ChromeStyle& s, ChromeDisplayList& dl) {
    const auto& p = s.P();
    dl.Fill(l.rect.x, l.rect.y, l.rect.w, l.rect.h, s.MaterialColor(p.launcher));
    if (s.glass) dl.MaterialOutline(l.rect, Hairline(s, p.launcher), unsigned(l.radius));
    dl.Text(CF::Label, l.rect.x + Px(s, SN::LabelPadX), l.rect.y + Px(s, SN::LabelPadY), l.text, p.text);
}

void ChromeSnipThumbSize(const ChromeStyle& s, uint32_t w, uint32_t h, uint32_t* tw, uint32_t* th) {
    const uint32_t maxW = s.M(SN::ThumbW), maxH = s.M(SN::ThumbH);
    if (!w || !h) { *tw = *th = 1; return; }
    // Fit inside maxW x maxH, never upscaled.
    uint64_t outW = w, outH = h;
    if (outW > maxW) { outH = outH * maxW / outW; outW = maxW; }
    if (outH > maxH) { outW = outW * maxH / outH; outH = maxH; }
    *tw = outW ? uint32_t(outW) : 1;
    *th = outH ? uint32_t(outH) : 1;
}

ChromeSnipToastLayout ChromeSnipToastLayoutFor(const ChromeStyle& s, uint32_t screenW, uint32_t desktopBottom,
                                               uint32_t thumbW, uint32_t thumbH) {
    ChromeSnipToastLayout l{};
    const int pad = Px(s, SN::ToastPad), gap = Px(s, SN::ToastGap), text = Px(s, SN::ToastText);
    const int boxW = Px(s, SN::ThumbW), boxH = Px(s, SN::ThumbH);
    const int textH = s.Line(CF::Strong) + Px(s, 4) + s.Line(CF::Small) + Px(s, 12) + Px(s, SN::ToastButtonH);
    const int inner = boxH > textH ? boxH : textH;
    const int w = pad + boxW + gap + text + pad, h = pad + inner + pad;
    const int margin = Px(s, SN::ToastMargin);
    l.panel = {int(screenW) - w - margin, int(desktopBottom) - h - margin, w, h};
    // The thumbnail is centred in its box.
    const int tw = int(thumbW) < boxW ? int(thumbW) : boxW, th = int(thumbH) < boxH ? int(thumbH) : boxH;
    l.thumb = {l.panel.x + pad + (boxW - tw) / 2, l.panel.y + pad + (inner - th) / 2, tw, th};
    const int tx = l.panel.x + pad + boxW + gap;
    const int bh = Px(s, SN::ToastButtonH), by = l.panel.y + pad + inner - bh, bpad = 2 * Px(s, SN::ToastButtonPadX);
    l.edit = {tx, by, s.TextWidth("Edit", CF::Label) + bpad, bh};
    l.open = {l.edit.x + l.edit.w + Px(s, SN::ToastButtonGap), by, s.TextWidth("Open", CF::Label) + bpad, bh};
    return l;
}

void ChromeBuildSnipToast(const ChromeSnipToastLayout& l, const ChromeSnipToastModel& m, SnipToastPart hover,
                          const ChromeStyle& s, ChromeDisplayList& dl) {
    const auto& p = s.P();
    const DesktopRect& r = l.panel;
    dl.Fill(r.x, r.y, r.w, r.h, s.MaterialColor(p.launcher));
    const uint32_t border = s.glass ? Hairline(s, p.launcher) : 0xff000000u | p.launcherBorder;
    dl.Fill(r.x, r.y, r.w, 1, border);
    dl.Fill(r.x, r.y + r.h - 1, r.w, 1, border);
    dl.Fill(r.x, r.y, 1, r.h, border);
    dl.Fill(r.x + r.w - 1, r.y, 1, r.h, border);
    // The thumbnail's frame (its pixels are blitted inside afterwards); the
    // accent while the thumbnail is hovered, as it is clickable.
    const DesktopRect& t = l.thumb;
    const bool thumbHot = m.openable && hover == SnipToastPart::Thumb;
    const uint32_t frame = 0xff000000u | (thumbHot ? p.accent : ChromeBlendColor(p.text, p.launcher, p.chromeDark ? 48 : 72));
    dl.Fill(t.x - 1, t.y - 1, t.w + 2, 1, frame);
    dl.Fill(t.x - 1, t.y + t.h, t.w + 2, 1, frame);
    dl.Fill(t.x - 1, t.y, 1, t.h, frame);
    dl.Fill(t.x + t.w, t.y, 1, t.h, frame);
    const int pad = Px(s, SN::ToastPad), tx = l.edit.x, width = r.x + r.w - pad - tx;
    // The text (and the actions) centred in the content height.
    const int block = s.Line(CF::Strong) + Px(s, 4) + s.Line(CF::Small) + (m.openable ? Px(s, 12) + l.edit.h : 0);
    int y = r.y + pad + (l.edit.y + l.edit.h - r.y - pad - block) / 2;
    ChromeElidedText(dl, s, CF::Strong, tx, y, m.title, p.text, width);
    y += s.Line(CF::Strong) + Px(s, 4);
    ChromeElidedText(dl, s, CF::Small, tx, y, m.detail, p.mutedText, width);
    if (!m.openable) return;
    const SnipToastPart hot = SnipToastHotButton(hover);
    const unsigned radius = unsigned(Px(s, SN::ToastButtonRadius));
    auto label = [&](const DesktopRect& b, const char* text, uint32_t ink) {
        dl.Text(CF::Label, b.x + (b.w - s.TextWidth(text, CF::Label)) / 2, b.y + (b.h - s.Line(CF::Label)) / 2, text, ink);
    };
    // Edit: the primary action, filled with the accent.
    dl.MaterialRect(l.edit, 0xff000000u | (hot == SnipToastPart::Edit ? ChromeBlendColor(0xffffff, p.accent, 28) : p.accent),
                    radius);
    label(l.edit, "Edit", p.onAccent);
    // Open: secondary, a quiet button on the card (the toolbar's hover fill).
    dl.MaterialRect(l.open, s.MaterialColor(hot == SnipToastPart::Open ? p.taskHover : p.taskButton), radius);
    dl.MaterialOutline(l.open, Hairline(s, p.launcher), radius);
    label(l.open, "Open", p.text);
}

} // namespace brook
