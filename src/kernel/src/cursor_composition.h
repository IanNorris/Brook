#pragma once
#include <stdint.h>
#include "../../shared/brook_theme.h"
#include "../../shared/input_preferences.h"
#include "cursor_shapes.h"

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

inline bool PackHardwareCursor(const CursorImage& image, HardwareCursorImage& packed)
{
    if (image.width > HardwareCursorCapacity || image.height > HardwareCursorCapacity)
        return false;
    packed.width=image.width;
    packed.height=image.height;
    packed.hotX=image.hotX;
    packed.hotY=image.hotY;
    for (uint32_t row=0; row<packed.height; ++row)
        __builtin_memcpy(packed.pixels + row*HardwareCursorCapacity,
                         image.pixels + row*CursorCapacity, packed.width*sizeof(uint32_t));
    return true;
}

struct CursorLocator {
    static constexpr uint64_t IdleMs = 10000;
    static constexpr uint32_t DurationMs = 460;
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

// Compose an expanding ring below the current image without moving its tip.
inline void AddCursorLocator(CursorImage& frame, uint32_t phase, uint32_t accent)
{
    if (!phase || phase>CursorLocator::DurationMs || frame.hotX<0 || frame.hotY<0 ||
        static_cast<uint32_t>(frame.hotX)>=frame.width || static_cast<uint32_t>(frame.hotY)>=frame.height)
        return;
    const int32_t radius=12+static_cast<int32_t>(24*phase/CursorLocator::DurationMs);
    const int32_t pad=radius+2;
    const int32_t shiftX=frame.hotX<pad?pad-frame.hotX:0;
    const int32_t shiftY=frame.hotY<pad?pad-frame.hotY:0;
    const int32_t hotX=frame.hotX+shiftX,hotY=frame.hotY+shiftY;
    const uint32_t priorWidth=frame.width,priorHeight=frame.height;
    const uint32_t extentX=static_cast<uint32_t>(hotX+pad+1),extentY=static_cast<uint32_t>(hotY+pad+1);
    const uint32_t width=priorWidth+shiftX>extentX?priorWidth+shiftX:extentX;
    const uint32_t height=priorHeight+shiftY>extentY?priorHeight+shiftY:extentY;
    if (width>CursorCapacity || height>CursorCapacity) return;
    const uint32_t alpha=220u*(CursorLocator::DurationMs+1u-phase)/CursorLocator::DurationMs;
    for (int32_t y=static_cast<int32_t>(height)-1; y>=0; --y)
        for (int32_t x=static_cast<int32_t>(width)-1; x>=0; --x) {
            const int32_t sx=x-shiftX,sy=y-shiftY;
            uint32_t pixel=0;
            if (sx>=0 && sy>=0 && static_cast<uint32_t>(sx)<priorWidth && static_cast<uint32_t>(sy)<priorHeight)
                pixel=frame.pixels[sy*CursorCapacity+sx];
            if (!(pixel>>24)) {
                const int32_t dx=x-hotX,dy=y-hotY,distance=dx*dx+dy*dy;
                if (distance>=(radius-1)*(radius-1) && distance<=(radius+1)*(radius+1))
                    pixel=(alpha<<24)|(accent&0xffffffu);
            }
            frame.pixels[y*CursorCapacity+x]=pixel;
        }
    frame.width=width; frame.height=height; frame.hotX=hotX; frame.hotY=hotY;
}

inline bool CursorPixelsHaveAlpha(const uint32_t* pixels, uint32_t width, uint32_t height)
{
    for (uint32_t row = 0; row < height; ++row)
        for (uint32_t col = 0; col < width; ++col)
            if (pixels[row * CursorCapacity + col] >> 24)
                return true;
    return false;
}

// Built-in shapes the compositor shows away from client areas: the arrow,
// and the resize arrows over WM frame edges and the side dock's grip.
enum class CursorShape : uint8_t { Arrow, ResizeH, ResizeV, ResizeNwse, ResizeNesw };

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

// Fill a resize shape (not the arrow, which has its own bitmap). False for Arrow.
inline bool CursorFillShape(CursorShape shape, CursorImage& image)
{
    const char* const* rows = shape == CursorShape::ResizeH ? CursorBitmapResizeH :
                              shape == CursorShape::ResizeV ? CursorBitmapResizeV :
                              shape == CursorShape::ResizeNwse ? CursorBitmapResizeNwse :
                              shape == CursorShape::ResizeNesw ? CursorBitmapResizeNesw : nullptr;
    if (!rows) return false;
    image.width = image.height = CursorShapeSize;
    image.hotX = image.hotY = static_cast<int32_t>(CursorShapeSize / 2);
    for (uint32_t i = 0; i < CursorCapacity * CursorCapacity; ++i) image.pixels[i] = 0;
    for (uint32_t y = 0; y < CursorShapeSize; ++y)
        for (uint32_t x = 0; x < CursorShapeSize; ++x)
            image.pixels[y * CursorCapacity + x] = rows[y][x] == 'o' ? 0xffffffffu : rows[y][x] == '#' ? 0xff000000u : 0;
    return true;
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

inline constexpr uint32_t CursorPreferencePercent(uint32_t desktopScale, uint32_t size)
{
    return (desktopScale * size + BROOK_CURSOR_SIZE_DEFAULT / 2) / BROOK_CURSOR_SIZE_DEFAULT;
}

inline constexpr uint32_t ClientCursorPreferencePercent(uint32_t size,uint32_t original)
{
    return (size*100 + original/2)/original;
}

// Scale a cursor image without moving the click-point relative to the shape.
inline void ScaleCursor(const CursorImage& source,CursorImage& frame,uint32_t percent)
{
    if (!percent) percent=100;
    const uint32_t side = source.width > source.height ? source.width : source.height;
    if (side && uint64_t(side) * percent > CursorCapacity * 100)
        percent = CursorCapacity * 100 / side;
    frame={};
    frame.width=(source.width*percent+99)/100;
    frame.height=(source.height*percent+99)/100;
    if(frame.width>CursorCapacity)frame.width=CursorCapacity;
    if(frame.height>CursorCapacity)frame.height=CursorCapacity;
    frame.hotX=static_cast<int32_t>(static_cast<int64_t>(source.hotX)*percent/100);
    frame.hotY=static_cast<int32_t>(static_cast<int64_t>(source.hotY)*percent/100);
    for(uint32_t y=0;y<frame.height;++y)
        for(uint32_t x=0;x<frame.width;++x)
            frame.pixels[y*CursorCapacity+x]=source.pixels[(y*100/percent)*CursorCapacity+x*100/percent];
}

// Compose into a separate frame: client cursor pixels/hotspot survive busy
// animation and are restored verbatim when the last pending launch resolves.
inline void AddCursorBusy(CursorImage& frame,uint64_t nowMs,uint32_t accent)
{
    constexpr int dx[8] = {0, 3, 4, 3, 0, -3, -4, -3};
    constexpr int dy[8] = {-4, -3, 0, 3, 4, 3, 0, -3};
    // Keep the busy dots beside the image. An image already consuming the
    // whole width cannot carry the indicator without covering its shape.
    if (frame.width > CursorCapacity - 10) return;
    const uint32_t cx = frame.width + 4;
    const uint32_t cy = frame.height / 2 + 4 < CursorCapacity - 6 ? frame.height / 2 + 4 : CursorCapacity - 6;
    if (frame.width < cx + 6) frame.width = cx + 6;
    if (frame.height < cy + 6) frame.height = cy + 6;
    const unsigned phase = (nowMs / 100) % 8;
    for (unsigned dot = 0; dot < 8; ++dot) {
        const uint32_t x = static_cast<uint32_t>(static_cast<int>(cx) + dx[dot]);
        const uint32_t y = static_cast<uint32_t>(static_cast<int>(cy) + dy[dot]);
        const uint32_t color = dot == phase ? (accent | 0xff000000u) : (BROOK_CURSOR_BUSY_IDLE | 0xff000000u);
        for (uint32_t yy = 0; yy < 2; ++yy)
            for (uint32_t xx = 0; xx < 2; ++xx)
                frame.pixels[(y + yy) * CursorCapacity + x + xx] = color;
    }
}
inline void ComposeCursor(const CursorImage& source,CursorImage& frame,
                          bool busy,uint64_t nowMs,uint32_t accent)
{
    frame = source;
    if (busy) AddCursorBusy(frame, nowMs, accent);
}
}
