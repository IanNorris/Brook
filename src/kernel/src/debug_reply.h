#pragma once
#include <stdint.h>

namespace brook {
// Build capability only. Each request still needs its own authentication check.
#if defined(BROOK_BRIDGE_V3)
inline constexpr bool DebugChannelSupportsAuthentication = true;
using DebugReplyWriter = int (*)(void*, const char*, uint32_t);
bool DebugChannelSetReplyWriter(DebugReplyWriter writer, void* context, bool authenticated, bool readOnly=false);
void DebugChannelClearReplyWriter();
bool DebugChannelReplyAuthenticated();
#else
inline constexpr bool DebugChannelSupportsAuthentication = false;
// Without bridge v3 no debug reply comes from an authenticated operator.
inline bool DebugChannelReplyAuthenticated() { return false; }
#endif
} // namespace brook
