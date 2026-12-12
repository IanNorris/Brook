// debug_bridge_v3_status.cpp -- bridge v3 boot_status refusal, shared by the
// RTX and generic bridges (linked only into bridge v3 kernels; overrides the
// weak default in debug_bridge_v3_absent.cpp).
#include "debug_bridge_v3.h"

namespace brook {
const char* DebugBridgeV3StatusRefusal() {
    return DebugBridgeV3Available() ? nullptr
                                    : "disabled by boot operator policy or unavailable boot identity";
}
} // namespace brook
