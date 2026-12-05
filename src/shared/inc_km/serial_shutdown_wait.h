#pragma once

#include <stdint.h>

namespace brook {

// Observe enqueue-to-UART completion before sampling the transmitter. THRE
// marks the holding register or FIFO empty. TEMT also requires the shifter idle.
template <typename Port>
bool SerialAwaitDrain(Port& port, uint64_t watermark, uint64_t alreadyWritten, uint32_t pollLimit)
{
    for (uint32_t i = 0; i < pollLimit; ++i) {
        if (port.panic()) return false;
        const uint64_t written = port.written();
        const uint8_t status = port.status();
        if (status == 0xff) return false;
        if (written >= watermark && (status & 0x40))
            return port.droppedThrough() <= alreadyWritten;
        if (port.expired()) return false;
        port.pause();
    }
    return false;
}

} // namespace brook
