#pragma once

#include <stdint.h>
#include "boot_protocol/boot_protocol.h"

// Kernel TTY — renders text to the UEFI framebuffer using a pre-baked glyph atlas.
//
// Features:
//   - Baked anti-aliased glyphs, scaled up on high-resolution displays
//   - Automatic word-wrap and newline handling
//   - Scrolling: when the cursor hits the bottom, all rows scroll up by one line
//   - Configurable foreground/background colour
//
// Lifecycle:
//   TtyInit() must be called after VmmInit() + HeapInit() + PmmEnableTracking().
//   After that, TtyPrintf/TtyPuts/TtyPutChar are safe to call from any kernel context
//   that is NOT inside an interrupt handler (framebuffer writes are not re-entrant).

namespace brook {
volatile uint32_t* TtyGetFramebufferMmio();
bool TtyGetFramebufferDimensions(uint32_t* width, uint32_t* height, uint32_t* strideBytes);

// The callback may access pixels only during this call. It must not sleep,
// log to serial, or acquire display locks. Admission can fail during resize.
using TtyFramebufferDrawer = void (*)(uint32_t* pixels, uint32_t width, uint32_t height,
                                      uint32_t stridePixels, void* context);
bool TtyTryDrawFramebuffer(TtyFramebufferDrawer draw, void* context);

// The display owner closes admission, drains in process context, and
// publishes the complete tuple before the destructor reopens admission.
// None of these methods waits. The first transition must also exclude and
// drain legacy raw-pointer consumers and serialize legacy TTY remaps.
bool TtyCloseFramebufferReaders();
void TtyOpenFramebufferReaders();
bool TtyFramebufferReadersDrained();
bool TtyPublishManagedFramebuffer(uint64_t physical, volatile uint32_t* mmio,
                                  uint32_t* backbuffer, uint32_t width,
                                  uint32_t height, uint32_t stridePixels);

// Initialise the TTY: maps the framebuffer into virtual address space,
// clears it to the default background colour, and resets the cursor.
// Returns true on success; false if the VMM cannot map the framebuffer.
bool TtyInit(const Framebuffer& fb);
uint32_t TtyLineHeight();

// Output a single character.  Handles \n, \r, \t.  Word-wraps at screen edge.
void TtyPutChar(char c);

// Output a null-terminated string.
void TtyPuts(const char* str);

// printf-style formatted output.  Supports the same specifiers as SerialPrintf:
// %s %d %u %x %lu %lx %ld %p %c %%  (no width/precision modifiers except %p)
void TtyPrintf(const char* fmt, ...);
void TtyVPrintf(const char* fmt, __builtin_va_list args);

// Set foreground and background colours (0x00RRGGBB — top byte ignored).
void TtySetColors(uint32_t fg, uint32_t bg);

// Move cursor to the top-left and clear the screen.
void TtyClear();

// Constrain TTY output to a rectangular region of the framebuffer.
// All rendering and scrolling is limited to this region.  Passing all-zero
// resets to the full framebuffer.  The region is specified in pixels.
void TtySetRegion(uint32_t x, uint32_t y, uint32_t w, uint32_t h);

// Return true if TtyInit() has completed successfully.
bool TtyReady();

// Suppress framebuffer rendering.  While suppressed, TtyPutChar/TtyPuts/TtyPrintf
// still output to the serial console but skip all framebuffer writes.
// Used during boot-logo display to prevent TTY from overwriting the logo.
void TtySuppressDisplay(bool suppress);
bool TtyDisplaySuppressed();

// Early legacy raw pointer, unavailable after the managed display handoff.
// Legacy callers require external lifetime serialization. For drawing with
// runtime replacement, use TtyTryDrawFramebuffer.
extern "C" bool TtyGetFramebuffer(uint32_t** outPixels, uint32_t* outWidth,
                       uint32_t* outHeight, uint32_t* outStride);

// Retrieve physical framebuffer info for user-mode mmap.
extern "C" bool TtyGetFramebufferPhys(uint64_t* outPhysBase, uint32_t* outWidth,
                           uint32_t* outHeight, uint32_t* outStride);

// Hot-swap the framebuffer to a new physical address and dimensions.
// Called by PCI display drivers (e.g. bochs_display) when they take over.
// stridePixels is the row stride in pixels (not bytes).
extern "C" void TtyRemap(uint64_t newPhysBase, uint32_t w, uint32_t h,
                          uint32_t stridePixels);

// Redirect TTY rendering to a compositor backbuffer.
// After this call, TtyPutChar/TtyPuts/TtyPrintf render into the backbuffer
// instead of the MMIO framebuffer, eliminating the double-write problem.
// Pass nullptr to revert to the MMIO framebuffer.
void TtyRedirectToBackbuffer(uint32_t* backbuffer);
// Once-only late boot handoff from the unchanged GOP target. Failure leaves
// the live framebuffer untouched, including when a reader still uses it.
bool TtyTryAdoptBootBackbuffer(uint32_t* backbuffer, uint64_t physical, uint32_t width,
                              uint32_t height, uint32_t stridePixels);

} // namespace brook
