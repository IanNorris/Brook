#pragma once
#include "../../shared/update/boot_catalog_desktop_policy.h"

namespace brook {
constexpr unsigned BootCatalogDesktopRows = 20;
struct BootCatalogDesktopSnapshot {
    uint64_t revision, running, active, trial;
    uint64_t approvedDate, approvedRows[BootCatalogDesktopRows];
    unsigned count;
    bool runningVerified;
    BrookBootCatalogEntry rows[BootCatalogDesktopRows];
};

// Reads both records from the identified boot volume on a worker thread.
bool BootStickCatalogDesktopAvailable();
bool BootStickCatalogCanSwitch();
int BootStickReadCatalogDesktop(BootCatalogDesktopSnapshot& snapshot);
// A desktop worker calls this after a fresh local confirmation of request.
int BootStickChangeCatalogDesktop(const BootCatalogDesktopRequest& request, bool& restart);
}
