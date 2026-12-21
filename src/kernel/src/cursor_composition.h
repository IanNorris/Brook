#pragma once
#include <stdint.h>
#include "../../shared/brook_theme.h"
#include "../../shared/input_preferences.h"

namespace brook {
constexpr uint32_t CursorCapacity = BROOK_CURSOR_PHYSICAL_MAX;
constexpr uint32_t HardwareCursorCapacity = 64;
template<uint32_t Side>
struct CursorImageStorage {
    uint32_t width = 12, height = 16;
    int32_t hotX = 0, hotY = 0;
    uint32_t pixels[Side * Side]{};
};
using CursorImage = CursorImageStorage<CursorCapacity>;
using HardwareCursorImage = CursorImageStorage<HardwareCursorCapacity>;
// The locator ring's outer edge reaches this far from the hotspot, at every
// cursor size (ComposeCursorFrame).
constexpr uint32_t CursorLocatorReach = (CursorCapacity - 1) / 2;
// The composed frame the compositor shows: a cursor image plus the locator
// ring. The hotspot may be any image pixel, so the ring can need up to
// CursorLocatorReach px on each side of the image's extent; with the image's
// tip at its top-left only one side is ever needed per axis.
constexpr uint32_t CursorFrameCapacity = CursorCapacity + CursorLocatorReach + 1;
static_assert(CursorLocatorReach + CursorCapacity <= CursorFrameCapacity,
              "ring left of a hotspot at column 0 plus the whole image");
static_assert((CursorCapacity - 1) + CursorLocatorReach + 1 <= CursorFrameCapacity,
              "ring right of a hotspot at the image's last column");
using CursorFrame = CursorImageStorage<CursorFrameCapacity>;

// Cursor surfaces reach the compositor in output pixels, after Wayland
// buffer scale and viewport processing. Use the current preferred canvas
// size for every surface while preserving its aspect ratio and hotspot.
inline void ResizeClientCursor(const CursorImage& source, uint32_t side, CursorImage& result)
{
    const uint32_t largest = source.width > source.height ? source.width : source.height;
    if (!source.width || !source.height || !side || largest == side ||
        (largest == 1 && !(source.pixels[0] >> 24))) {
        result = source;
        return;
    }
    __builtin_memset(result.pixels, 0, sizeof(result.pixels));
    const auto extent = [&](uint32_t size) {
        const uint32_t scaled = (size * side + largest / 2) / largest;
        return scaled ? scaled : 1u;
    };
    result.width = extent(source.width);
    result.height = extent(source.height);
    result.hotX = int64_t(source.hotX) * result.width / source.width;
    result.hotY = int64_t(source.hotY) * result.height / source.height;
    uint8_t columns[CursorCapacity];
    for (uint32_t x = 0; x < result.width; ++x)
        columns[x] = ((2 * x + 1) * source.width) / (2 * result.width);
    for (uint32_t y = 0; y < result.height; ++y) {
        const uint32_t sy = ((2 * y + 1) * source.height) / (2 * result.height);
        for (uint32_t x = 0; x < result.width; ++x)
            result.pixels[y * CursorCapacity + x] = source.pixels[sy * CursorCapacity + columns[x]];
    }
}

template<uint32_t Side>
inline bool PackHardwareCursor(const CursorImageStorage<Side>& image, HardwareCursorImage& packed)
{
    if (image.width > HardwareCursorCapacity || image.height > HardwareCursorCapacity)
        return false;
    packed.width=image.width;
    packed.height=image.height;
    packed.hotX=image.hotX;
    packed.hotY=image.hotY;
    for (uint32_t row=0; row<packed.height; ++row)
        __builtin_memcpy(packed.pixels + row*HardwareCursorCapacity,
                         image.pixels + row*Side, packed.width*sizeof(uint32_t));
    return true;
}

struct CursorLocator {
    static constexpr uint64_t IdleMs = 10000;
    static constexpr uint32_t PulseMs = 350;
    static constexpr uint32_t DurationMs = 2 * PulseMs;
    uint64_t lastMotion=0, start=0;
    int32_t x=0, y=0;
    bool tracking=false;

    uint32_t Phase(bool enabled, int32_t mx, int32_t my, uint64_t now)
    {
        if (!enabled || !tracking) {
            tracking=enabled;
            x=mx; y=my; lastMotion=now; start=0;
            return 0;
        }
        if (x!=mx || y!=my) {
            if (now-lastMotion>=IdleMs) start=now;
            lastMotion=now; x=mx; y=my;
        }
        if (!start || now-start>=DurationMs) return 0;
        return static_cast<uint32_t>(now-start)+1;
    }
};

// Compose the shown frame: the cursor image, and below it the locator's
// expanding ring around the hotspot while a pulse runs (phase 1..DurationMs;
// 0 shows the plain image). The ring's outer edge reaches CursorLocatorReach
// px from the hotspot at every cursor size, and the image is shifted right
// and down by however much the ring needs above and left of its tip; the
// frame canvas holds that at the largest image, so the ring is never cut by
// the image's bounds (Ian, 19 Dec: at 128 px the widest ring was clipped).
// Pixels outside the frame's width x height are left zero, so whole-frame
// comparisons see only real changes.
inline void ComposeCursorFrame(const CursorImage& image, uint32_t phase, uint32_t side, CursorFrame& frame)
{
    const uint32_t priorWidth = image.width < CursorCapacity ? image.width : CursorCapacity;
    const uint32_t priorHeight = image.height < CursorCapacity ? image.height : CursorCapacity;
    const bool ring = phase && phase <= CursorLocator::DurationMs && image.hotX >= 0 && image.hotY >= 0 &&
        static_cast<uint32_t>(image.hotX) < priorWidth && static_cast<uint32_t>(image.hotY) < priorHeight;
    const uint32_t elapsed = ring ? (phase - 1) % CursorLocator::PulseMs : 0;
    const int32_t halfWidth = side >= 48 ? 5 : 4;
    const int32_t limit = static_cast<int32_t>(CursorLocatorReach) - halfWidth;
    const int32_t desiredStart = 25 + static_cast<int32_t>(side / 4);
    const int32_t start = desiredStart < limit - 12 ? desiredStart : limit - 12;
    const int32_t radius = start + (limit - start) * static_cast<int32_t>(elapsed) / CursorLocator::PulseMs;
    const int32_t pad = ring ? radius + halfWidth : 0;
    const int32_t outer = pad * pad;
    const int32_t inner = (radius - halfWidth) * (radius - halfWidth);
    const int32_t whiteInner = (radius - halfWidth + 2) * (radius - halfWidth + 2);
    const int32_t whiteOuter = (radius + halfWidth - 2) * (radius + halfWidth - 2);
    // Room left of and above the tip, then the union of the shifted image and
    // the ring; both always fit (static_asserts at CursorFrameCapacity), and
    // the clamps only guard the canvas.
    const auto shift=[&](int32_t hotspot) { return ring && hotspot<pad ? pad-hotspot : 0; };
    const int32_t shiftX=shift(image.hotX),shiftY=shift(image.hotY);
    const int32_t hotX=image.hotX+shiftX,hotY=image.hotY+shiftY;
    const auto extent=[&](int32_t hotspot,uint32_t shifted) {
        const uint32_t desired=ring?static_cast<uint32_t>(hotspot+pad+1):0;
        const uint32_t unionWidth=desired>shifted?desired:shifted;
        return unionWidth<CursorFrameCapacity?unionWidth:CursorFrameCapacity;
    };
    const uint32_t width=extent(hotX,priorWidth+shiftX),height=extent(hotY,priorHeight+shiftY);
    // Clear what the previous frame used outside the new one.
    const uint32_t oldWidth=frame.width<CursorFrameCapacity?frame.width:CursorFrameCapacity;
    const uint32_t oldHeight=frame.height<CursorFrameCapacity?frame.height:CursorFrameCapacity;
    for (uint32_t y=0; y<oldHeight; ++y)
        for (uint32_t x=y<height?width:0; x<oldWidth; ++x)
            frame.pixels[y*CursorFrameCapacity+x]=0;
    const uint32_t alpha = 255u - (elapsed > 210 ? 255u * (elapsed - 210) / 140u : 0u);
    for (uint32_t y=0; y<height; ++y)
        for (uint32_t x=0; x<width; ++x) {
            const int32_t sx=static_cast<int32_t>(x)-shiftX,sy=static_cast<int32_t>(y)-shiftY;
            uint32_t pixel=0;
            if (sx>=0 && sy>=0 && static_cast<uint32_t>(sx)<priorWidth && static_cast<uint32_t>(sy)<priorHeight)
                pixel=image.pixels[sy*CursorCapacity+sx];
            if (ring && !(pixel>>24)) {
                const int32_t dx=static_cast<int32_t>(x)-hotX,dy=static_cast<int32_t>(y)-hotY,distance=dx*dx+dy*dy;
                if (distance >= inner && distance <= outer)
                    pixel = (alpha << 24) | (distance >= whiteInner && distance <= whiteOuter ? 0xffffffu : 0u);
            }
            frame.pixels[y*CursorFrameCapacity+x]=pixel;
        }
    frame.width=width; frame.height=height; frame.hotX=hotX; frame.hotY=hotY;
}

// Whole-frame equality for frames from ComposeCursorFrame (zero outside
// width x height), reading only the rows the frames use.
inline bool CursorFramesEqual(const CursorFrame& a, const CursorFrame& b)
{
    if (a.width != b.width || a.height != b.height || a.hotX != b.hotX || a.hotY != b.hotY)
        return false;
    const uint32_t width = a.width < CursorFrameCapacity ? a.width : CursorFrameCapacity;
    const uint32_t height = a.height < CursorFrameCapacity ? a.height : CursorFrameCapacity;
    for (uint32_t row = 0; row < height; ++row)
        if (__builtin_memcmp(a.pixels + row * CursorFrameCapacity, b.pixels + row * CursorFrameCapacity,
                             width * sizeof(uint32_t)))
            return false;
    return true;
}

inline bool CursorPixelsHaveAlpha(const uint32_t* pixels, uint32_t width, uint32_t height,
                                  uint32_t stride = CursorCapacity)
{
    for (uint32_t row = 0; row < height; ++row)
        for (uint32_t col = 0; col < width; ++col)
            if (pixels[row * stride + col] >> 24)
                return true;
    return false;
}

// Built-in shapes the compositor shows away from client areas: the arrow,
// and the resize arrows over WM frame edges and the side dock's grip.
enum class CursorShape : uint8_t { Arrow, ResizeH, ResizeV, ResizeNwse, ResizeNesw, DockGrip, Crosshair,
                                   // A client drag in progress (wm_input_abi.h BROOK_WM_DRAG_CURSOR_*):
                                   // the grabbing hand, holding a sheet for files, with a
                                   // copy (+) or no-drop (-) badge.
                                   DragMove, DragCopy, DragNone, DragFileMove, DragFileCopy, DragFileNone };

inline constexpr bool CursorShapeIsDrag(CursorShape shape) { return shape >= CursorShape::DragMove; }

// The drag cursor for the provider's feedback bits: 1 files, 2 move accepted,
// 4 copy accepted, 8 reported. Before the first report the plain hand shows.
inline constexpr CursorShape CursorShapeForDrag(uint32_t feedback)
{
    const bool file = feedback & 1u, known = feedback & 8u;
    if (known && (feedback & 4u)) return file ? CursorShape::DragFileCopy : CursorShape::DragCopy;
    if (known && !(feedback & 2u)) return file ? CursorShape::DragFileNone : CursorShape::DragNone;
    return file ? CursorShape::DragFileMove : CursorShape::DragMove;
}

// Theme-style names, for traces.
inline constexpr const char* CursorShapeName(CursorShape shape)
{
    switch (shape) {
    case CursorShape::DragMove: return "grabbing";
    case CursorShape::DragCopy: return "dnd-copy";
    case CursorShape::DragNone: return "dnd-none";
    case CursorShape::DragFileMove: return "dnd-move-file";
    case CursorShape::DragFileCopy: return "dnd-copy-file";
    case CursorShape::DragFileNone: return "dnd-none-file";
    case CursorShape::Crosshair: return "crosshair";
    case CursorShape::DockGrip: return "grip";
    case CursorShape::Arrow: return "default";
    default: return "resize";
    }
}

// The shape for resize edges (chrome_layout.h ChromeEdge* bits: 1 left,
// 2 top, 4 right, 8 bottom).
inline constexpr CursorShape CursorShapeForEdges(uint8_t edges)
{
    const bool l = edges & 1, t = edges & 2, r = edges & 4, b = edges & 8;
    if ((l || r) && (t || b)) return (l && t) || (r && b) ? CursorShape::ResizeNwse : CursorShape::ResizeNesw;
    if (l || r) return CursorShape::ResizeH;
    if (t || b) return CursorShape::ResizeV;
    return CursorShape::Arrow;
}

// Whether a client cursor image is shown. It belongs to the window it was
// set for (its creation identity) and is shown only while
// pointer input goes to that window's client area (`hover`, 0 over shell
// surfaces, WM chrome and the desktop); elsewhere the built-in arrow is
// shown. While a button is held the choice is kept, so a drag (a selection,
// a WM resize from the client's edge) keeps the cursor it started with.
// Owner 0 (no window: an image set while the pointer was over the desktop,
// the shell or a window of another process) is never shown. It used to mean
// "everywhere", which put Xwayland's root "X" cursor, set after
// wl_pointer.leave, over the taskbar, the desktop and kernel windows.
struct CursorOwnership {
    uint64_t owner = 0;
    bool showClient = false;
    // A new image from the same owner during a drag keeps the current choice.
    void Set(uint64_t window, uint64_t hover, bool buttonsHeld)
    {
        const bool same = owner == window;
        owner = window;
        if (!buttonsHeld || !same) showClient = owner && owner == hover;
    }
    bool Update(uint64_t hover, bool buttonsHeld)
    {
        if (!buttonsHeld) showClient = owner && owner == hover;
        return showClient;
    }
};

}
