#pragma once
#include <stdint.h>
#include "bridge_presence.h"
#include "named_bridge_presence.h"

namespace brook {
// Kernel owner of the debug-bridge agent presence (see bridge_presence.h).
// The TCP debug listener brackets each framed request; the compositor samples
// a snapshot at most once per second for the taskbar indicator.
void DebugPresenceRequestBegin(uint32_t peer);
void DebugPresenceRequestEnd();
// IPv4 peer of the bridge request being dispatched (0 outside one).
uint32_t DebugPresenceCurrentPeer();
BridgePresenceView DebugPresenceSnapshot(uint64_t now);
void DebugNamedPresenceSnapshot(uint64_t now, NamedPresenceSnapshot& view);
// "bridge presence", "bridge presence beat SECONDS", "bridge presence detach".
bool DebugPresenceHandleCommand(const char* command);
}
