#pragma once
/* One marker for the kernel <-> Glass renderer (VKRENDER.ELF) desktop wires:
 * the desktop layer/focus/surface/caps/body ops (desktop_layers_abi.h), the
 * output list (brook_outputs.h) and the Glass body version. (The GPU window
 * channel, gpu_window_channel.h, is renderer <-> waylandd, both userland.)
 *
 * The kernel and the renderer both print BROOK_DESKTOP_WIRE_MARKER, so a build
 * can compare the two binaries without running them
 * (scripts/check_wire_schema.py, wire "desktop"). The marker carries every op
 * version and the struct sizes those headers pin; the asserts below fail when
 * a struct changes size, and updating the matching number here changes the
 * marker, so a renderer built before the change is refused at build time.
 * Edit the numbers together with the struct. */
#include "desktop_layers_abi.h"
#include "brook_outputs.h"
#include "brook_glass_body.h"

#define BROOK_DESKTOP_WIRE_STR2(x) #x
#define BROOK_DESKTOP_WIRE_STR(x) BROOK_DESKTOP_WIRE_STR2(x)

#define BROOK_DESKTOP_WIRE_LAYER_BYTES 80
#define BROOK_DESKTOP_WIRE_LAYERS_BYTES 2576
#define BROOK_DESKTOP_WIRE_BODY_BYTES 48
#define BROOK_DESKTOP_WIRE_BODIES_BYTES 1568
#define BROOK_DESKTOP_WIRE_FOCUS_BYTES 48
#define BROOK_DESKTOP_WIRE_SURFACE_BYTES 96
#define BROOK_DESKTOP_WIRE_OUTPUTS_HEADER_BYTES 16
#define BROOK_DESKTOP_WIRE_OUTPUT_BYTES 48

#define BROOK_DESKTOP_WIRE_MARKER "BROOK_DESKTOP_WIRE" \
    " layers=" BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_LAYERS_VERSION) \
    " focus=" BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_FOCUS_VERSION_POINTER) \
    " surfaces=" BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_SURFACES_VERSION_LOAD) \
    " caps=" BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_CAPS_VERSION) \
    " bodies=" BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_BODIES_VERSION) \
    " glass_body=" BROOK_DESKTOP_WIRE_STR(BROOK_GLASS_BODY_VERSION) \
    " sizes=" BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_WIRE_LAYER_BYTES) \
    "." BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_WIRE_LAYERS_BYTES) \
    "." BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_WIRE_BODY_BYTES) \
    "." BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_WIRE_BODIES_BYTES) \
    "." BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_WIRE_FOCUS_BYTES) \
    "." BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_WIRE_SURFACE_BYTES) \
    "." BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_WIRE_OUTPUTS_HEADER_BYTES) \
    "." BROOK_DESKTOP_WIRE_STR(BROOK_DESKTOP_WIRE_OUTPUT_BYTES)

#ifdef __cplusplus
#define BROOK_DESKTOP_WIRE_ASSERT(c, m) static_assert(c, m)
#define BROOK_DESKTOP_WIRE_STRUCT(t) t
#else
#define BROOK_DESKTOP_WIRE_ASSERT(c, m) _Static_assert(c, m)
#define BROOK_DESKTOP_WIRE_STRUCT(t) struct t
#endif
BROOK_DESKTOP_WIRE_ASSERT(sizeof(BROOK_DESKTOP_WIRE_STRUCT(BrookDesktopLayer)) == BROOK_DESKTOP_WIRE_LAYER_BYTES &&
                          sizeof(BROOK_DESKTOP_WIRE_STRUCT(BrookDesktopLayers)) == BROOK_DESKTOP_WIRE_LAYERS_BYTES &&
                          sizeof(BROOK_DESKTOP_WIRE_STRUCT(BrookDesktopBody)) == BROOK_DESKTOP_WIRE_BODY_BYTES &&
                          sizeof(BROOK_DESKTOP_WIRE_STRUCT(BrookDesktopBodies)) == BROOK_DESKTOP_WIRE_BODIES_BYTES &&
                          sizeof(BROOK_DESKTOP_WIRE_STRUCT(BrookDesktopFocus)) == BROOK_DESKTOP_WIRE_FOCUS_BYTES &&
                          sizeof(BROOK_DESKTOP_WIRE_STRUCT(BrookDesktopSurface)) == BROOK_DESKTOP_WIRE_SURFACE_BYTES &&
                          sizeof(BROOK_DESKTOP_WIRE_STRUCT(brook_outputs_header)) == BROOK_DESKTOP_WIRE_OUTPUTS_HEADER_BYTES &&
                          sizeof(BROOK_DESKTOP_WIRE_STRUCT(brook_output_desc)) == BROOK_DESKTOP_WIRE_OUTPUT_BYTES,
                          "desktop wire struct changed: update the size in brook_desktop_wire.h (changes the marker)");
