// The snip overlay renderer over a synthetic desktop: invariants (the clear
// rectangle is untouched, the rest dimmed, partial redraws match a full one)
// and, with SNIP_REVIEW_DIR set, PNGs of each state for design review.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "snip_render.h"
#include "png_encode.h"
using namespace brook;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); std::abort(); } } while (0)

namespace {
constexpr uint32_t W = 1920, H = 1080;
BrookThemePalette palette;

ChromeStyle Style(unsigned material, unsigned mode, const DesktopMetrics& m) {
    BrookHueTokens tokens;
    brook_hue_derive_selection(brook_selection_make(material, mode, BROOK_HUE_BLUE, 0), &tokens);
    brook_theme_build_palette(&tokens, material, brook_theme_chrome_dark(mode), &palette);
    const bool glass = material == BROOK_THEME_GLASS;
    ChromeStyle s{palette, &m, m.percent == 200 ? &g_chromeFonts200 : &g_chromeFonts100, glass, glass ? 200u : 255u, nullptr};
    return s;
}

void Desktop(std::vector<uint32_t>& px) {
    px.assign(size_t(W) * H, 0);
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            const uint32_t r = 30 + x * 60 / W, g = 60 + y * 80 / H, b = 120 + (x + y) * 90 / (W + H);
            px[size_t(y) * W + x] = 0xff000000u | r << 16 | g << 8 | b;
        }
    auto rect = [&](int x, int y, int w, int h, uint32_t c) {
        for (int yy = y; yy < y + h; ++yy) for (int xx = x; xx < x + w; ++xx) px[size_t(yy) * W + xx] = c;
    };
    // Two windows (title bar, body, text-like lines) and a taskbar.
    rect(240, 160, 820, 560, 0xfff3f4f6u); rect(240, 160, 820, 36, 0xffdfe3ea);
    for (int i = 0; i < 18; ++i) rect(270, 220 + i * 26, 200 + (i * 97) % 520, 10, 0xff4a5160u);
    rect(900, 380, 760, 480, 0xff1e2128u); rect(900, 380, 760, 36, 0xff2b2f38u);
    for (int i = 0; i < 14; ++i) rect(930, 440 + i * 28, 150 + (i * 131) % 560, 10, 0xff9fd39au);
    rect(0, H - 48, W, 48, 0xff20242cu);
    for (int i = 0; i < 6; ++i) rect(8 + i * 56, H - 42, 40, 36, 0xff3a404cu);
}

struct Scene {
    std::vector<uint32_t> frozen, out;
    std::vector<uint32_t> layer, blur, temp;
    SnipRenderScratch scratch{};
    Scene() {
        Desktop(frozen);
        out.assign(frozen.size(), 0);
        layer.assign(1 << 20, 0); blur.assign(1 << 20, 0); temp.assign(1 << 20, 0);
        scratch = {layer.data(), blur.data(), temp.data(), 1u << 20};
    }
    SnipImage Frozen() { return {frozen.data(), W, W, H}; }
    SnipImage Out() { return {out.data(), W, W, H}; }
};

bool Append(void* c, const uint8_t* d, uint32_t n) {
    auto* v = static_cast<std::vector<uint8_t>*>(c);
    v->insert(v->end(), d, d + n);
    return true;
}
void Save(const char* name, const uint32_t* px, uint32_t w, uint32_t h, uint32_t stride) {
    const char* dir = std::getenv("SNIP_REVIEW_DIR");
    if (!dir) return;
    static auto enc = std::make_unique<PngEncoder>();
    std::vector<uint8_t> filtered(PngFilteredBytes(w, h)), png;
    CHECK(enc->Encode(px, stride, w, h, filtered.data(), {&png, Append}));
    const std::string path = std::string(dir) + "/" + name + ".png";
    FILE* f = std::fopen(path.c_str(), "wb");
    CHECK(f);
    std::fwrite(png.data(), 1, png.size(), f);
    std::fclose(f);
    std::printf("wrote %s\n", path.c_str());
}

SnipView View(const ChromeStyle& s, const SnipSession& session) {
    SnipView v{};
    v.style = &s; v.fonts = s.fonts;
    v.toolbar = ChromeSnipToolbarLayoutFor(s, session.Head(0));
    v.mode = session.Mode(); v.hover = session.ToolbarHover();
    v.chrome = true; v.overlayAlpha = 255;
    if (session.Dragging()) {
        v.clear = session.Selection(); v.outline = true; v.label = true;
        v.labelBox = ChromeSnipLabelFor(s, session.Head(0), session.PointerX(), session.PointerY(),
                                        uint32_t(v.clear.w), uint32_t(v.clear.h));
    } else if (!SnipRectEmpty(session.Highlight())) { v.clear = session.Highlight(); v.outline = true; }
    return v;
}

void States(const char* theme, unsigned material, unsigned mode, const DesktopMetrics& m) {
    Scene scene;
    const ChromeStyle s = Style(material, mode, m);
    SnipSession session;
    const DesktopRect screen{0, 0, int(W), int(H)};
    session.Begin(screen, &screen, 1, 600, 500);
    session.SetToolbar(ChromeSnipToolbarLayoutFor(s, screen).hits);
    const SnipTarget targets[] = {{{900, 380, 760, 480}, 2}, {{240, 160, 820, 560}, 1}, {{0, int(H) - 48, int(W), 48}, 3}};
    session.SetTargets(targets, 3);
    std::string base = std::string("snip-") + theme + "-" + std::to_string(m.percent) + "-";

    // Idle: everything dimmed except the toolbar.
    SnipView v = View(s, session);
    SnipRender(scene.Frozen(), scene.Out(), screen, v, scene.scratch);
    const uint32_t far = scene.out[size_t(700) * W + 100], src = scene.frozen[size_t(700) * W + 100];
    CHECK(((far >> 16) & 255) < ((src >> 16) & 255) && ((far >> 16) & 255) * 100 / ((src >> 16) & 255) >= 50);
    Save((base + "idle").c_str(), scene.out.data(), W, H, W);

    // A region drag: undimmed inside, outline just outside, the label by the pointer.
    session.PointerDown(0, 300, 240, 0);
    session.PointerMove(780, 600);
    v = View(s, session);
    CHECK(SnipRectEqual(v.clear, DesktopRect{300, 240, 481, 361}));
    SnipRender(scene.Frozen(), scene.Out(), screen, v, scene.scratch);
    for (int y = v.clear.y; y < v.clear.y + v.clear.h; y += 7)
        for (int x = v.clear.x; x < v.clear.x + v.clear.w; x += 7)
            if (!v.labelBox.rect.contains(x, y) && !SnipOutlineBounds(s, {v.clear.x, v.clear.y, 1, 1}).contains(x, y) &&
                !SnipOutlineBounds(s, {v.clear.x + v.clear.w - 1, v.clear.y + v.clear.h - 1, 1, 1}).contains(x, y) &&
                !SnipOutlineBounds(s, {v.clear.x + v.clear.w - 1, v.clear.y, 1, 1}).contains(x, y) &&
                !SnipOutlineBounds(s, {v.clear.x, v.clear.y + v.clear.h - 1, 1, 1}).contains(x, y) &&
                !SnipElementBounds(s, v.labelBox.rect).contains(x, y))
                CHECK((scene.out[size_t(y) * W + x] | 0xff000000u) == (scene.frozen[size_t(y) * W + x] | 0xff000000u));
    CHECK((scene.out[size_t(239) * W + 500] & 0xffffff) == (palette.accent & 0xffffff));
    Save((base + "region-drag").c_str(), scene.out.data(), W, H, W);

    // Partial redraws equal a full redraw.
    {
        std::vector<uint32_t> full = scene.out;
        session.PointerMove(820, 640);
        SnipView moved = View(s, session);
        SnipRender(scene.Frozen(), scene.Out(), screen, moved, scene.scratch);
        full = scene.out;
        session.PointerMove(780, 600);
        SnipView back = View(s, session);
        // Redraw only what changed between the two frames.
        const DesktopRect dirty[] = {SnipOutlineBounds(s, moved.clear), SnipOutlineBounds(s, back.clear),
                                     SnipElementBounds(s, moved.labelBox.rect), SnipElementBounds(s, back.labelBox.rect)};
        for (const auto& d : dirty) SnipRender(scene.Frozen(), scene.Out(), d, back, scene.scratch);
        std::vector<uint32_t> partial = scene.out;
        SnipRender(scene.Frozen(), scene.Out(), screen, back, scene.scratch);
        CHECK(partial == scene.out);
        (void)full;
    }
    session.PointerUp(0, 780, 600, 10);

    // Window mode: hovering the dark window highlights it.
    session.Press(SnipButton::Window);
    session.PointerMove(1200, 700);
    v = View(s, session);
    CHECK(SnipRectEqual(v.clear, DesktopRect{900, 380, 760, 480}));
    SnipRender(scene.Frozen(), scene.Out(), screen, v, scene.scratch);
    Save((base + "window-hover").c_str(), scene.out.data(), W, H, W);

    // The flash, a third of the way in, over the captured window.
    SnipOutro outro;
    outro.Begin(1000);
    v.chrome = true; v.outline = false; v.label = false;
    v.flashAlpha = outro.FlashAlpha(1050);
    v.overlayAlpha = outro.OverlayAlpha(1050);
    SnipRender(scene.Frozen(), scene.Out(), screen, v, scene.scratch);
    Save((base + "flash").c_str(), scene.out.data(), W, H, W);
    // Halfway through the fade.
    v.flashAlpha = outro.FlashAlpha(1225);
    v.overlayAlpha = outro.OverlayAlpha(1225);
    CHECK(v.flashAlpha == 0 && v.overlayAlpha > 0 && v.overlayAlpha < 255);
    SnipRender(scene.Frozen(), scene.Out(), screen, v, scene.scratch);
    Save((base + "fade").c_str(), scene.out.data(), W, H, W);

    // The toast on the desktop (drawn as the shell layer would), idle and with
    // the thumbnail (which lights Edit) and Open hovered.
    uint32_t tw = 0, th = 0;
    ChromeSnipThumbSize(s, 760, 480, &tw, &th);
    std::vector<uint32_t> thumb(size_t(tw) * th);
    SnipDownscale(scene.Frozen(), {900, 380, 760, 480}, thumb.data(), tw, th);
    const auto l = ChromeSnipToastLayoutFor(s, W, H - 48, tw, th);
    const struct { SnipToastPart hover; bool openable; const char* name; } toasts[] = {
        {SnipToastPart::None, true, "toast"}, {SnipToastPart::Thumb, true, "toast-thumb-hover"},
        {SnipToastPart::Open, true, "toast-open-hover"}, {SnipToastPart::None, false, "toast-failed"},
    };
    for (const auto& variant : toasts) {
        std::vector<uint32_t> desk = scene.frozen;
        ChromeListStorage<96, 512> storage;
        auto list = ChromeListOn(storage);
        const ChromeSnipToastModel model = variant.openable
            ? ChromeSnipToastModel{"Screenshot saved", "Screenshot 2026-12-03 10-11-12.png", true}
            : ChromeSnipToastModel{"Screenshot not saved", "The disk is full", false};
        ChromeBuildSnipToast(l, model, variant.hover, s, list);
        std::vector<uint32_t> layer(size_t(l.panel.w) * l.panel.h, 0);
        ChromeTarget t{layer.data(), uint32_t(l.panel.w), uint32_t(l.panel.w), uint32_t(l.panel.h), l.panel.x, l.panel.y};
        ChromeExecute(list, t, *s.fonts);
        for (int y = 0; y < l.panel.h; ++y)
            for (int x = 0; x < l.panel.w; ++x) {
                const int dx = l.panel.x + x, dy = l.panel.y + y;
                uint32_t c = layer[size_t(y) * l.panel.w + x];
                if (l.thumb.contains(dx, dy)) c = thumb[size_t(dy - l.thumb.y) * tw + (dx - l.thumb.x)];
                uint32_t a = c >> 24; if (!a) a = s.glass ? 200 : 255;
                uint32_t& d = desk[size_t(dy) * W + dx];
                d = snip_detail::Mix(d, c & 0xffffff, a);
            }
        // The hovered button differs from the idle one.
        if (variant.hover != SnipToastPart::None) {
            ChromeListStorage<96, 512> idleStorage;
            auto idle = ChromeListOn(idleStorage);
            ChromeBuildSnipToast(l, model, SnipToastPart::None, s, idle);
            std::vector<uint32_t> idleLayer(layer.size(), 0);
            ChromeTarget it{idleLayer.data(), uint32_t(l.panel.w), uint32_t(l.panel.w), uint32_t(l.panel.h), l.panel.x, l.panel.y};
            ChromeExecute(idle, it, *s.fonts);
            const DesktopRect& hot = variant.hover == SnipToastPart::Open ? l.open : l.edit;
            const DesktopRect& cold = variant.hover == SnipToastPart::Open ? l.edit : l.open;
            auto at = [&](const std::vector<uint32_t>& px, int x, int y) {
                return px[size_t(y - l.panel.y) * l.panel.w + (x - l.panel.x)];
            };
            CHECK(at(layer, hot.x + 3, hot.y + hot.h / 2) != at(idleLayer, hot.x + 3, hot.y + hot.h / 2));
            CHECK(at(layer, cold.x + 3, cold.y + cold.h / 2) == at(idleLayer, cold.x + 3, cold.y + cold.h / 2));
        }
        Save((base + variant.name).c_str(), desk.data(), W, H, W);
    }
}

// The toast's layout at each scale: the thumbnail, the text column and both
// actions inside the card without overlapping, and hit tests that land on
// what is drawn.
void ToastLayout(const DesktopMetrics& m) {
    for (unsigned material : {BROOK_THEME_GLASS, BROOK_THEME_OPAQUE}) {
        const ChromeStyle s = Style(material, BROOK_MODE_DARK, m);
        uint32_t tw = 0, th = 0;
        for (const auto& size : {std::pair<uint32_t, uint32_t>{1920, 1080}, {300, 1200}, {2000, 100}}) {
            ChromeSnipThumbSize(s, size.first, size.second, &tw, &th);
            CHECK(tw <= s.M(ChromeSnipMetrics::ThumbW) && th <= s.M(ChromeSnipMetrics::ThumbH));
            const uint32_t sw = m.pixels(1920), bottom = m.pixels(1032);
            const auto l = ChromeSnipToastLayoutFor(s, sw, bottom, tw, th);
            const int pad = int(s.M(ChromeSnipMetrics::ToastPad));
            auto inside = [](const DesktopRect& a, const DesktopRect& b) {
                return a.x >= b.x && a.y >= b.y && a.x + a.w <= b.x + b.w && a.y + a.h <= b.y + b.h;
            };
            const DesktopRect content{l.panel.x + pad, l.panel.y + pad, l.panel.w - 2 * pad, l.panel.h - 2 * pad};
            CHECK(inside(l.thumb, content) && inside(l.edit, content) && inside(l.open, content));
            CHECK(l.panel.x + l.panel.w < int(sw) && l.panel.y + l.panel.h < int(bottom));
            CHECK(l.edit.x > l.thumb.x + l.thumb.w);                       // right of the thumbnail
            CHECK(l.open.x >= l.edit.x + l.edit.w + int(s.M(ChromeSnipMetrics::ToastButtonGap)));
            CHECK(l.open.y == l.edit.y && l.open.h == l.edit.h);
            CHECK(l.edit.w >= s.TextWidth("Edit", ChromeFont::Label) + 2 * int(s.M(8)));
            CHECK(l.open.w >= s.TextWidth("Open", ChromeFont::Label) + 2 * int(s.M(8)));
            CHECK(SnipToastHit(l, l.edit.x + l.edit.w / 2, l.edit.y + l.edit.h / 2, true) == SnipToastPart::Edit);
            CHECK(SnipToastHit(l, l.open.x + l.open.w / 2, l.open.y + l.open.h / 2, true) == SnipToastPart::Open);
            CHECK(SnipToastHit(l, l.thumb.x + l.thumb.w / 2, l.thumb.y + l.thumb.h / 2, true) == SnipToastPart::Thumb);
            CHECK(SnipToastHit(l, l.edit.x + l.edit.w + 1, l.edit.y + 1, true) == SnipToastPart::None);
            CHECK(SnipToastHit(l, l.open.x + 1, l.open.y + 1, false) == SnipToastPart::None);
        }
    }
}
} // namespace


// Two heads side by side (head 1 taller): the frozen desktop holds each head's
// own frame (head 0 from the debug frame over a stale CPU desktop, head 1 from
// its front buffer), and the overlay dims every head alike, never black.
void TwoHeads() {
    constexpr uint32_t W0 = 640, H0 = 360, W1 = 800, H1 = 480, DW = W0 + W1, DH = H1;
    std::vector<uint32_t> stale(size_t(DW) * DH, 0xff123456u), head0(size_t(W0) * H0), head1(size_t(W1) * H1);
    for (uint32_t y = 0; y < H0; ++y) for (uint32_t x = 0; x < W0; ++x) head0[size_t(y) * W0 + x] = 0xffc08040u;
    for (uint32_t y = 0; y < H1; ++y) for (uint32_t x = 0; x < W1; ++x) head1[size_t(y) * W1 + x] = 0xff40a0e0u + (x & 1);
    std::vector<uint32_t> frozen(size_t(DW) * DH, 0);
    const SnipPlacedImage sources[] = {
        {stale.data(), DW, DW, DH, 0, 0},
        {head0.data(), W0, W0, H0, 0, 0},
        {head1.data(), W1, W1, H1, int32_t(W0), 0},
        {head1.data(), W1, W1, H1, int32_t(DW) - 10, int32_t(DH) - 10}, // clipped to the desktop
    };
    SnipComposeFrozen(frozen.data(), DW, DH, sources, 3);
    CHECK(frozen[0] == 0xffc08040u && frozen[size_t(H0 - 1) * DW + W0 - 1] == 0xffc08040u);
    CHECK(frozen[size_t(H0) * DW] == 0xff123456u);                       // below head 0: the CPU desktop
    CHECK(frozen[W0] == 0xff40a0e0u && frozen[size_t(DH - 1) * DW + DW - 1] == (0xff40a0e0u + ((W1 - 1) & 1)));
    std::vector<uint32_t> clipped(size_t(DW) * DH, 0);
    SnipComposeFrozen(clipped.data(), DW, DH, sources + 3, 1);           // off the edge: clipped, rest black
    CHECK(clipped[0] == 0xff000000u && clipped[size_t(DH - 1) * DW + DW - 1] == 0xff40a0e1u); // source (9, 9)

    const ChromeStyle st = Style(BROOK_THEME_GLASS, BROOK_MODE_DARK, DesktopMetric100);
    const DesktopRect heads[] = {{0, 0, int(W0), int(H0)}, {int(W0), 0, int(W1), int(H1)}};
    SnipSession session;
    session.Begin({0, 0, int(DW), int(DH)}, heads, 2, 100, 100);
    SnipView v{};
    v.style = &st; v.fonts = st.fonts; v.overlayAlpha = 255;
    std::vector<uint32_t> out(size_t(DW) * DH, 0), layer(1 << 18), blur(1 << 18), temp(1 << 18);
    const SnipRenderScratch scratch{layer.data(), blur.data(), temp.data(), 1u << 18};
    const SnipImage frozenImage{frozen.data(), DW, DW, DH}, outImage{out.data(), DW, DW, DH};
    SnipRender(frozenImage, outImage, {0, 0, int(DW), int(DH)}, v, scratch);
    const uint32_t keep = 256 - SnipMotion::DimAlpha * 256 / 255;
    CHECK(out[size_t(10) * DW + 10] == snip_detail::Dim(0xffc08040u, keep));
    CHECK(out[size_t(200) * DW + W0 + 300] == snip_detail::Dim(frozen[size_t(200) * DW + W0 + 300], keep));
    CHECK((out[size_t(200) * DW + W0 + 300] & 0xffffffu) != 0);
    // A drag on head 1 stays on it and shows head 1's frame undimmed.
    session.PointerDown(0, int(W0) + 100, 100, 0);
    session.PointerMove(int(W0) + 300, 250);
    v.clear = session.Selection();
    CHECK(SnipRectEqual(v.clear, DesktopRect{int(W0) + 100, 100, 201, 151}));
    SnipRender(frozenImage, outImage, {0, 0, int(DW), int(DH)}, v, scratch);
    CHECK(out[size_t(150) * DW + W0 + 200] == (frozen[size_t(150) * DW + W0 + 200] | 0xff000000u));
    // Full screen from head 1 is head 1.
    CHECK(SnipRectEqual(session.Press(SnipButton::Full).rect, DesktopRect{int(W0), 0, int(W1), int(H1)}));
    Save("snip-two-heads", out.data(), DW, DH, DW);
}

int main() {
    TwoHeads();
    ToastLayout(DesktopMetric100);
    ToastLayout(DesktopMetric200);
    States("glass", BROOK_THEME_GLASS, BROOK_MODE_MIXED, DesktopMetric100);
    States("glass-light", BROOK_THEME_GLASS, BROOK_MODE_LIGHT, DesktopMetric100);
    States("opaque-dark", BROOK_THEME_OPAQUE, BROOK_MODE_DARK, DesktopMetric100);
    States("opaque-light", BROOK_THEME_OPAQUE, BROOK_MODE_LIGHT, DesktopMetric100);
    std::puts("test_snip_render: ok");
    return 0;
}
