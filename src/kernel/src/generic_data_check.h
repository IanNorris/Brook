#pragma once

#include <stdint.h>
#include "large_ext2_geometry.h"

namespace brook {

struct Device;
void GenericDataCheckPrepare(Device*, uint64_t inventoryEpoch, uint64_t bytes);
void GenericDataCheckStart();
#if defined(BROOK_GENERIC_WRITABLE_DATA_TEST)
bool GenericWritableDataFixtureRequested();
#endif

inline bool GenericDataCheckPreflight(const uint8_t (&header)[1024], uint64_t bytes,
                                     LargeExt2Geometry& geometry) {
    return LargeExt2ClassifyHeader(header, sizeof(header), bytes, header + 104, geometry) !=
           LargeExt2HeaderState::Invalid;
}

inline bool GenericDataCheckSucceeded(bool reaped, bool sameChild, bool closed, int code, int status) {
    return reaped && sameChild && closed && code == 1 && status == 0;
}

} // namespace brook
