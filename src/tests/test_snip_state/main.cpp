// Snip overlay state: region drags, the double-click window capture, window
// hover, the toolbar, keys, head clamping, the flash/fade/toast timing and
// the toast's hit targets and launches.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "snip_state.h"
using namespace brook;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); std::abort(); } } while (0)

static bool Eq(const DesktopRect& r, int x, int y, int w, int h) { return r.x == x && r.y == y && r.w == w && r.h == h; }

static SnipSession Opened() {
    SnipSession s;
    const DesktopRect screen{0, 0, 1920, 1080};
    s.Begin(screen, &screen, 1, 100, 100);
    SnipToolbarHits hits{};
    hits.pill = {700, 16, 520, 44};
    for (int i = 0; i < 4; ++i) hits.buttons[i] = {704 + i * 128, 20, 120, 36};
    s.SetToolbar(hits);
    const SnipTarget targets[] = {{{300, 200, 400, 300}, 7}, {{0, 1032, 1920, 48}, 1}, {{200, 100, 900, 700}, 9}};
    s.SetTargets(targets, 3);
    return s;
}

static void regionDrag() {
    auto s = Opened();
    CHECK(s.Open() && s.Mode() == SnipMode::Region && s.Crosshair());
    CHECK(SnipRectEmpty(s.Selection()) && SnipRectEmpty(s.Highlight()));
    auto r = s.PointerDown(0, 500, 400, 1000);
    CHECK(r.action == SnipAction::None && !s.Dragging());
    r = s.PointerMove(502, 401);           // inside the slop: still a click
    CHECK(!s.Dragging());
    r = s.PointerMove(700, 600);
    CHECK(s.Dragging() && r.redraw && Eq(s.Selection(), 500, 400, 201, 201));
    r = s.PointerMove(450, 350);           // dragging up-left normalises
    CHECK(Eq(s.Selection(), 450, 350, 51, 51));
    r = s.PointerMove(-50, -20);           // clamped to the head
    CHECK(Eq(s.Selection(), 0, 0, 501, 401));
    r = s.PointerUp(0, 900, 700, 1200);
    CHECK(r.action == SnipAction::Capture && Eq(r.rect, 500, 400, 401, 301) && !s.Dragging());
    // Escape abandons a drag first, then closes.
    s.PointerDown(0, 10, 10, 2000); s.PointerMove(100, 100);
    CHECK(s.Dragging());
    r = s.Key(SnipSession::ScEscape);
    CHECK(r.action == SnipAction::None && r.redraw && !s.Dragging());
    CHECK(s.PointerUp(0, 100, 100, 2100).action == SnipAction::None);
    CHECK(s.Key(SnipSession::ScEscape).action == SnipAction::Cancel);
    // Secondary button: abandons the drag, then cancels.
    auto t = Opened();
    t.PointerDown(0, 10, 10, 0); t.PointerMove(80, 80);
    CHECK(t.PointerDown(1, 80, 80, 10).action == SnipAction::None && !t.Dragging());
    CHECK(t.PointerUp(0, 80, 80, 20).action == SnipAction::None);
    CHECK(t.PointerDown(1, 80, 80, 30).action == SnipAction::Cancel);
}

static void doubleClick() {
    auto s = Opened();
    // A click alone does nothing; a quick second press captures the target under it.
    CHECK(s.PointerDown(0, 350, 250, 1000).action == SnipAction::None);
    CHECK(s.PointerUp(0, 350, 250, 1050).action == SnipAction::None);
    auto r = s.PointerDown(0, 351, 251, 1300);
    CHECK(r.action == SnipAction::Capture && Eq(r.rect, 300, 200, 400, 300));
    CHECK(s.PointerUp(0, 351, 251, 1350).action == SnipAction::None);
    // Too slow, or too far: no capture.
    s.PointerDown(0, 350, 250, 5000); s.PointerUp(0, 350, 250, 5010);
    CHECK(s.PointerDown(0, 350, 250, 5500).action == SnipAction::None);
    s.PointerUp(0, 350, 250, 5510);
    CHECK(s.PointerDown(0, 360, 260, 5600).action == SnipAction::None);
    s.PointerUp(0, 360, 260, 5610);
    // A double-click on the desktop (no target) does nothing.
    s.PointerDown(0, 1800, 50, 9000); s.PointerUp(0, 1800, 50, 9010);
    CHECK(s.PointerDown(0, 1800, 50, 9100).action == SnipAction::None);
    // A drag between clicks disarms it.
    auto t = Opened();
    t.PointerDown(0, 350, 250, 0); t.PointerUp(0, 350, 250, 10);
    t.PointerDown(0, 380, 280, 100); t.PointerMove(450, 350);   // away from the click: a new drag
    CHECK(t.PointerUp(0, 450, 350, 150).action == SnipAction::Capture);
    CHECK(t.PointerDown(0, 450, 350, 200).action == SnipAction::None);
}

static void windowMode() {
    auto s = Opened();
    CHECK(s.Key(SnipSession::ScW).redraw && s.Mode() == SnipMode::Window && !s.Crosshair());
    s.PointerMove(350, 250);
    CHECK(Eq(s.Highlight(), 300, 200, 400, 300));       // the front target
    s.PointerMove(1000, 600);
    CHECK(Eq(s.Highlight(), 200, 100, 900, 700));       // the one behind
    s.PointerMove(1800, 50);
    CHECK(SnipRectEmpty(s.Highlight()));                 // bare desktop
    CHECK(s.PointerDown(0, 1800, 50, 0).action == SnipAction::None);
    CHECK(s.PointerUp(0, 1800, 50, 10).action == SnipAction::None);
    s.PointerDown(0, 100, 1050, 100);
    auto r = s.PointerUp(0, 100, 1050, 110);
    CHECK(r.action == SnipAction::Capture && Eq(r.rect, 0, 1032, 1920, 48)); // the taskbar
    // No drag in Window mode.
    s.PointerDown(0, 350, 250, 200); s.PointerMove(600, 600);
    CHECK(!s.Dragging());
    // Over the toolbar nothing is highlighted.
    s.PointerUp(0, 600, 600, 210);
    s.PointerMove(800, 30);
    CHECK(SnipRectEmpty(s.Highlight()) && s.ToolbarHover() == SnipButton::Region);
    CHECK(s.Key(SnipSession::ScR).redraw && s.Mode() == SnipMode::Region);
}

static void toolbar() {
    auto s = Opened();
    s.PointerMove(704 + 128 + 10, 30);
    CHECK(s.ToolbarHover() == SnipButton::Window && s.OverToolbar() && !s.Crosshair());
    // Press and release on the same button switches mode; no drag starts.
    CHECK(s.PointerDown(0, 842, 30, 0).action == SnipAction::None);
    s.PointerMove(842, 50);
    CHECK(!s.Dragging());
    CHECK(s.PointerUp(0, 842, 50, 10).action == SnipAction::None && s.Mode() == SnipMode::Window);
    // Released elsewhere: nothing.
    s.PointerDown(0, 704 + 10, 30, 20);
    CHECK(s.PointerUp(0, 1300, 500, 30).action == SnipAction::None && s.Mode() == SnipMode::Window);
    // Full screen and close.
    s.PointerDown(0, 704 + 256 + 5, 30, 40);
    auto r = s.PointerUp(0, 704 + 256 + 5, 30, 50);
    CHECK(r.action == SnipAction::Capture && Eq(r.rect, 0, 0, 1920, 1080));
    s.PointerDown(0, 704 + 384 + 5, 30, 60);
    CHECK(s.PointerUp(0, 704 + 384 + 5, 30, 70).action == SnipAction::Cancel);
    // Keys: Enter and F capture the full screen, other keys are swallowed.
    CHECK(s.Key(SnipSession::ScEnter).action == SnipAction::Capture);
    r = s.Key(SnipSession::ScF);
    CHECK(r.action == SnipAction::Capture && Eq(r.rect, 0, 0, 1920, 1080));
    CHECK(s.Key(0x1E).action == SnipAction::None);
    s.End();
    CHECK(!s.Open() && s.Key(SnipSession::ScEscape).action == SnipAction::None);
}

static void heads() {
    SnipSession s;
    const DesktopRect heads[] = {{0, 0, 1920, 1080}, {1920, 0, 2560, 1440}};
    s.Begin({0, 0, 4480, 1440}, heads, 2, 0, 0);
    // A drag from the left head stays on it.
    s.PointerDown(0, 1800, 500, 0); s.PointerMove(2500, 1300);
    CHECK(Eq(s.Selection(), 1800, 500, 120, 580));
    auto r = s.PointerUp(0, 2500, 1300, 10);
    CHECK(r.action == SnipAction::Capture && Eq(r.rect, 1800, 500, 120, 580));
    // Starting on the right head clamps to it.
    s.PointerDown(0, 2000, 100, 100); s.PointerMove(100, 1400);
    CHECK(Eq(s.Selection(), 1920, 100, 81, 1301));
    s.PointerUp(0, 100, 1400, 110);
    // A target spanning both heads is cut to the one under the pointer.
    const SnipTarget t{{1500, 100, 1000, 500}, 3};
    s.SetTargets(&t, 1);
    s.SetMode(SnipMode::Window);
    s.PointerMove(2100, 200);
    CHECK(Eq(s.Highlight(), 1920, 100, 580, 500));
    s.PointerDown(0, 1600, 200, 200);
    r = s.PointerUp(0, 1600, 200, 210);
    CHECK(r.action == SnipAction::Capture && Eq(r.rect, 1500, 100, 420, 500));
    // Full screen is the head under the pointer, never both.
    s.PointerMove(2100, 200);
    CHECK(Eq(s.Press(SnipButton::Full).rect, 1920, 0, 2560, 1440));
    s.PointerMove(100, 900);
    CHECK(Eq(s.Key(SnipSession::ScEnter).rect, 0, 0, 1920, 1080));
    // The debug drag.
    s.SetDrag(10, 20, 110, 70);
    CHECK(s.Mode() == SnipMode::Region && Eq(s.Selection(), 10, 20, 101, 51));
}

static void motion() {
    SnipOutro o;
    CHECK(o.FlashAlpha(0) == 0 && o.OverlayAlpha(0) == 255);
    o.Begin(1000);
    CHECK(o.FlashAlpha(1000) == SnipMotion::FlashAlpha);
    CHECK(o.FlashAlpha(1075) < SnipMotion::FlashAlpha / 2 && o.FlashAlpha(1075) > 0);
    CHECK(o.FlashAlpha(1150) == 0 && o.OverlayAlpha(1100) == 255 && o.OverlayAlpha(1150) == 255);
    uint32_t last = 255;
    for (uint64_t t = 1150; t <= 1300; t += 10) { CHECK(o.OverlayAlpha(t) <= last); last = o.OverlayAlpha(t); }
    CHECK(o.OverlayAlpha(1300) == 0 && o.Done(1300) && !o.Done(1299));
    // PrtScn: a 20% flash and no fade.
    SnipOutro quick;
    quick.Begin(500, true);
    CHECK(quick.FlashAlpha(500) == SnipOutro::QuickFlashAlpha && quick.FlashAlpha(650) == 0);
    CHECK(!quick.Done(649) && quick.Done(650));
    // Ease-out: faster at the start.
    CHECK(SnipMotion::EaseOut256(0, 100) == 0 && SnipMotion::EaseOut256(100, 100) == 256);
    CHECK(SnipMotion::EaseOut256(50, 100) > 192);

    SnipToastTimer t;
    CHECK(!t.Expired(0) && t.Alpha(0) == 0);
    t.Show(1000);
    CHECK(t.Alpha(1000) == 0 && t.Alpha(1080) > 128 && t.Alpha(1200) == 255);
    CHECK(!t.Expired(10999) && t.Expired(11000));
    t.Show(10000);
    t.Hover(true, 12000);                 // paused at 2 s elapsed
    CHECK(t.Elapsed(20000) == 2000 && !t.Expired(20000) && t.Alpha(20000) == 255);
    t.Hover(false, 20000);
    CHECK(!t.Expired(27999) && t.Expired(28000));
    CHECK(t.Alpha(27900) < 255 && t.Alpha(27900) > 0 && t.Alpha(28000) == 0);
    t.Hide();
    CHECK(!t.Expired(40000) && t.Alpha(40000) == 0);
}

static void toast() {
    // Lifetime: 10 s, the countdown paused while hovered and resumed on leave.
    {
        SnipToastTimer t;
        t.Show(1000);
        CHECK(!t.Expired(1000 + 9999) && t.Alpha(1000 + 5000) == 255);
        CHECK(t.Expired(1000 + 10000) && t.Alpha(1000 + 10000) == 0);
        t.Show(1000);
        t.Hover(true, 1000 + 4000);               // 4 s counted
        CHECK(!t.Expired(1000 + 60000) && t.Alpha(1000 + 60000) == 255);
        t.Hover(false, 1000 + 60000);             // resumes: 6 s left
        CHECK(t.Elapsed(1000 + 60000) == 4000);
        CHECK(!t.Expired(1000 + 65999) && t.Expired(1000 + 66000));
        t.Hide();
        CHECK(!t.Expired(1000 + 70000) && !t.visible);
    }
    // Thumbnail on the left, Edit then Open under the text.
    SnipToastHits h{};
    h.panel = {1000, 600, 420, 120};
    h.thumb = {1012, 615, 160, 90};
    h.edit = {1184, 680, 54, 28};
    h.open = {1246, 680, 62, 28};
    CHECK(SnipToastHit(h, 1100, 650, true) == SnipToastPart::Thumb);
    CHECK(SnipToastHit(h, 1190, 690, true) == SnipToastPart::Edit);
    CHECK(SnipToastHit(h, 1237, 707, true) == SnipToastPart::Edit);
    CHECK(SnipToastHit(h, 1238, 690, true) == SnipToastPart::None);   // the gap between them
    CHECK(SnipToastHit(h, 1246, 680, true) == SnipToastPart::Open);
    CHECK(SnipToastHit(h, 1307, 707, true) == SnipToastPart::Open);
    CHECK(SnipToastHit(h, 1308, 690, true) == SnipToastPart::None);
    CHECK(SnipToastHit(h, 1300, 620, true) == SnipToastPart::None);   // the text
    CHECK(SnipToastHit(h, 999, 650, true) == SnipToastPart::None);    // off the card
    // A failed save: no actions anywhere.
    CHECK(SnipToastHit(h, 1100, 650, false) == SnipToastPart::None);
    CHECK(SnipToastHit(h, 1190, 690, false) == SnipToastPart::None);
    CHECK(SnipToastHit(h, 1250, 690, false) == SnipToastPart::None);
    // With Photos: Edit and the thumbnail edit, Open views.
    CHECK(SnipToastLaunchFor(SnipToastPart::Edit, true, true) == SnipToastLaunch::EditFile);
    CHECK(SnipToastLaunchFor(SnipToastPart::Thumb, true, false) == SnipToastLaunch::EditFile);
    CHECK(SnipToastLaunchFor(SnipToastPart::Open, true, false) == SnipToastLaunch::ViewFile);
    CHECK(SnipToastLaunchFor(SnipToastPart::None, true, true) == SnipToastLaunch::None);
    // Without Photos: every action opens the folder in Files, or nothing.
    CHECK(SnipToastLaunchFor(SnipToastPart::Edit, false, true) == SnipToastLaunch::OpenFolder);
    CHECK(SnipToastLaunchFor(SnipToastPart::Thumb, false, true) == SnipToastLaunch::OpenFolder);
    CHECK(SnipToastLaunchFor(SnipToastPart::Open, false, true) == SnipToastLaunch::OpenFolder);
    CHECK(SnipToastLaunchFor(SnipToastPart::Edit, false, false) == SnipToastLaunch::None);
    CHECK(SnipToastLaunchFor(SnipToastPart::Open, false, false) == SnipToastLaunch::None);
    // Hovering the thumbnail lights Edit, its action.
    CHECK(SnipToastHotButton(SnipToastPart::Thumb) == SnipToastPart::Edit);
    CHECK(SnipToastHotButton(SnipToastPart::Open) == SnipToastPart::Open);
    CHECK(SnipToastHotButton(SnipToastPart::None) == SnipToastPart::None);
}

static void names() {
    char name[48];
    auto t = SnipCivil(0);
    CHECK(t.year == 1970 && t.month == 1 && t.day == 1 && t.hour == 0);
    t = SnipCivil(1796292672);  // 2026-12-03 10:11:12 UTC
    CHECK(t.year == 2026 && t.month == 12 && t.day == 3 && t.hour == 10 && t.minute == 11 && t.second == 12);
    t = SnipCivil(951782400);   // 2000-02-29
    CHECK(t.year == 2000 && t.month == 2 && t.day == 29);
    SnipFileName(name, 2026, 12, 3, 9, 5, 7);
    CHECK(!std::strcmp(name, "Screenshot 2026-12-03 09-05-07.png"));
    SnipFileName(name, 2026, 12, 3, 23, 59, 59, 2);
    CHECK(!std::strcmp(name, "Screenshot 2026-12-03 23-59-59 (2).png"));
    SnipFileName(name, 2026, 1, 1, 0, 0, 0, 12);
    CHECK(!std::strcmp(name, "Screenshot 2026-01-01 00-00-00 (12).png"));
}

int main() {
    regionDrag();
    doubleClick();
    windowMode();
    toolbar();
    heads();
    motion();
    toast();
    names();
    std::puts("test_snip_state: ok");
    return 0;
}
