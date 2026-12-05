#pragma once

#include <stdint.h>

namespace brook {

struct Device;
void GenericDataCheckPrepare(Device*, uint64_t inventoryEpoch, uint64_t bytes);
void GenericDataCheckStart();

inline bool GenericDataCheckSucceeded(bool reaped, bool sameChild, bool closed, int code, int status) {
    return reaped && sameChild && closed && code == 1 && status == 0;
}

} // namespace brook
