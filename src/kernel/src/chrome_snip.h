#pragma once
// Screenshot ("snip") chrome: the overlay's toolbar and size label and the
// "Screenshot saved" toast. Layouts and display list builders only, like
// chrome_shell.h; the overlay composites them over the frozen frame
// (snip_render.h) and the toast is a kernel-drawn shell surface.
// Freestanding.
#include <stdint.h>
#include "chrome_style.h"
#include "snip_state.h"

namespace brook {

// "W x H" uses the multiplication sign baked after the dashes (0xd7).
#define BROOK_CHROME_TIMES "\x83"

struct ChromeSnipMetrics {
    static constexpr int Top = 16, PillH = 44, Pad = 6, ButtonH = 32, ButtonPadX = 12, Icon = 16, IconGap = 8;
    static constexpr int SeparatorH = 20, SeparatorGap = 6, ButtonRadius = 8, ShellRadius = 12, LabelRadius = 6;
    static constexpr int LabelPadX = 8, LabelPadY = 4, LabelOffset = 18;
    static constexpr int ToastPad = 12, ToastGap = 12, ToastText = 224, ToastMargin = 16, ToastButtonH = 28;
    static constexpr int ToastButtonGap = 8, ToastButtonPadX = 16, ToastButtonRadius = 6;
    static constexpr int ThumbW = 160, ThumbH = 90;
};

struct ChromeSnipToolbarLayout {
    SnipToolbarHits hits;
    DesktopRect separator;
    int radius;      // the pill's corner radius (0: square, the Opaque theme)
};
// Centred at the top of head.
ChromeSnipToolbarLayout ChromeSnipToolbarLayoutFor(const ChromeStyle& s, const DesktopRect& head);
// The pill, filled and outlined, with its buttons. Drawn into a cleared
// layer; the caller clips it to the rounded pill and composites it.
void ChromeBuildSnipToolbar(const ChromeSnipToolbarLayout& l, SnipMode mode, SnipButton hover,
                            const ChromeStyle& s, ChromeDisplayList& dl);

// The "W x H" label beside the pointer (below right, flipped to stay on head).
struct ChromeSnipLabel {
    DesktopRect rect;
    int radius;
    char text[32];
};
ChromeSnipLabel ChromeSnipLabelFor(const ChromeStyle& s, const DesktopRect& head, int32_t mx, int32_t my,
                                   uint32_t width, uint32_t height);
void ChromeBuildSnipLabel(const ChromeSnipLabel& l, const ChromeStyle& s, ChromeDisplayList& dl);

// The toast: a thumbnail on the left, "Screenshot saved", the file name and
// two actions, Edit (primary: markup in Photos, like a thumbnail click) and
// Open. thumbW x thumbH is the thumbnail (at most ThumbW x ThumbH, scaled by
// the metrics); the caller blits its pixels into `thumb`.
using ChromeSnipToastLayout = SnipToastHits;
ChromeSnipToastLayout ChromeSnipToastLayoutFor(const ChromeStyle& s, uint32_t screenW, uint32_t desktopBottom,
                                               uint32_t thumbW, uint32_t thumbH);
struct ChromeSnipToastModel {
    const char* title;   // "Screenshot saved", or a failure
    const char* detail;  // the file name, or why it failed
    bool openable;       // the Edit and Open actions (a saved file)
};
// hover: the part under the pointer (SnipToastHit); the thumbnail lights Edit.
void ChromeBuildSnipToast(const ChromeSnipToastLayout& l, const ChromeSnipToastModel& m, SnipToastPart hover,
                          const ChromeStyle& s, ChromeDisplayList& dl);
// The thumbnail size for a capture of w x h at the style's scale.
void ChromeSnipThumbSize(const ChromeStyle& s, uint32_t w, uint32_t h, uint32_t* tw, uint32_t* th);

} // namespace brook
