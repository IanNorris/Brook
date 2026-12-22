#pragma once
#include "chrome_tray.h"
#include "chrome_media.h"

namespace brook {
using TrayPublish = bool (*)(const ChromeTrayState&);
using TrayReadInput = int (*)(TrayInput&);
// Reports how many MPRIS players are on the session bus, on change, so the
// kernel routes media keys here only while one can take them.
using MediaPlayersPublish = void (*)(unsigned players);
// Runs in the desktop user's process. Poll callbacks return -1 to stop.
struct MediaPanelCallbacks {
    bool (*enabled)() = nullptr;
    bool (*publish)(const MediaPanelSnapshot&) = nullptr;
    void (*clear)() = nullptr;
};
int RunSessionServices(TrayPublish, TrayReadInput, int parent, MediaPlayersPublish = nullptr,
                       MediaPanelCallbacks = {});
}
