// debug_bridge_v3_absent.cpp -- what boot_status and the panic QR see on a
// kernel built without bridge v3 (BROOK_BRIDGE_V3 OFF, e.g. qemu-dev, whose
// legacy debug listener serves port 1234). Weak: the bridge v3 build
// (debug_bridge_v3_status.cpp) overrides both, so callers need no gate.
#include "debug_bridge_v3.h"

namespace brook {
__attribute__((weak)) const char* DebugBridgeV3StatusRefusal() { return nullptr; }
__attribute__((weak)) uint32_t DebugBridgeV3AppendBootIdentity(uint8_t*, uint32_t) { return 0; }
} // namespace brook
