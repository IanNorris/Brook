#pragma once

// WM_CREATE_WINDOW opts a window into uncaptured fine scroll. In a fine
// WM_POP_INPUT scroll event, bytes 4..5 are vertical v120 (up positive) and
// bytes 6..7 are horizontal v120 (right positive). Bytes 8..11 preserve the
// local pointer position as int16 x then y. Legacy scroll keeps x/y at 4..7
// and the optional capture token at 8..11.
#define BROOK_WM_CREATE_FLAG_FINE_SCROLL 8u
#define BROOK_SYS_WM_POINTER_TIMELINE 0xB29
#define BROOK_POINTER_TIMELINE_SEAT 0u
#define BROOK_POINTER_TIMELINE_DELIVERY 1u
#define BROOK_WM_CREATE_FLAG_CAPTURE_EXCLUDED 16u
#define BROOK_SYS_WM_EXCLUDE_CAPTURE 0xB28
// WM_SET_CONTENT_PROCESS(wmId, pid): the provider names the process whose
// content an owned window shows; used only to match launch feedback.
#define BROOK_SYS_WM_SET_CONTENT_PROCESS 0xB2C
#define BROOK_WM_POLICY_TITLE_BYTES 4096
#define BROOK_WM_SCROLL_FINE    0x20u
#define BROOK_WM_SCROLL_FINGER  0x40u
#define BROOK_WM_SCROLL_END     0x80u

// An opted-in window gets an exact routed primary-press token in reserved
// when ascii is this marker. Ordinary and locked-pointer events are unchanged.
#define BROOK_WM_CREATE_FLAG_DRAG_ROUTE 32u
// A non-focusable visual can remain above windows without receiving pointer hits.
#define BROOK_WM_CREATE_FLAG_POINTER_TRANSPARENT 64u
#define BROOK_WM_INPUT_DRAG_PRESS 0xffu
#define BROOK_WM_DRAG_BEGIN 5u
#define BROOK_WM_DRAG_SAMPLE 6u
#define BROOK_WM_DRAG_END 7u
#define BROOK_WM_DRAG_HELD 1u
#define BROOK_WM_DRAG_RELEASED 2u
#include <stdint.h>
typedef struct BrookWmDragSample {
    uint64_t target_incarnation;
    uint64_t revision;
    uint32_t target;
    uint32_t state;
    int32_t local_x, local_y;
} BrookWmDragSample;
