#pragma once
#include "cursor_composition.h"

namespace brook {
constexpr uint32_t CursorArtworkPixels(uint32_t preference, uint32_t desktopScale)
{
    const uint64_t pixels = (uint64_t(preference) * desktopScale + 99) / 100;
    return pixels > CursorCapacity ? CursorCapacity : pixels ? static_cast<uint32_t>(pixels) : 1;
}
uint32_t CursorArtworkVariant(uint32_t pixels);
void FillCursorArtwork(CursorShape shape, uint32_t pixels, CursorImage& image);
void PaintCursorBusy(CursorImage& image, uint32_t pixels, uint64_t nowMs, uint32_t accent);
}
