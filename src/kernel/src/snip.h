#pragma once
// Screenshot saving: a kernel worker encodes captures as PNG and writes them
// atomically to ~/Pictures/Screenshots, off the compositor thread. The
// compositor (compositor_snip.inc) freezes the frame, runs the overlay and
// hands each capture here; results come back for the toast.
#include <stdint.h>
#include "desktop_metrics.h"

namespace brook {

static constexpr const char* SnipDirectory = "/data/home/Pictures/Screenshots";

struct SnipSaveJob {
    uint32_t* pixels;    // 0x00RRGGBB, owned by the worker once submitted
    uint64_t pages;      // the allocation (VmmAllocPages), freed by the worker
    uint32_t stride;     // pixels per row of the frame
    DesktopRect rect;    // the crop inside the frame
    uint64_t sequence;   // identifies the result
    uint64_t localTime;  // capture time, local seconds since the epoch (the file name)
    bool open;           // a launch request instead of a save (pixels null)
    bool folder;         // open: the folder in Files rather than the file in Photos
    bool edit;           // open: Photos' markup mode (brook-photos --edit)
    char openPath[192];
};

struct SnipSaveResult {
    uint64_t sequence;
    int error;           // 0, or a negative errno
    uint32_t width, height;
    uint64_t bytes;
    uint32_t encodeMs, totalMs;
    char name[64];       // "Screenshot ....png"
    char path[192];
};

// Queues a save (taking ownership of the pixels, even on failure, which frees
// them) and wakes the worker. False: the queue is full.
bool SnipSubmit(const SnipSaveJob& job);
// Opens path in Photos (or, folder, the folder in Files) from the worker thread.
bool SnipOpenInPhotos(const char* path, bool folder = false);
// Opens path in Photos' markup mode from the worker thread.
bool SnipEditInPhotos(const char* path);
// The oldest finished save, if any.
bool SnipTakeResult(SnipSaveResult* out);
// The last finished save (for the debug command).
SnipSaveResult SnipLastResult();
uint32_t SnipPendingJobs();

} // namespace brook
