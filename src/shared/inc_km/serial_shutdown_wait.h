#pragma once

#include <stdint.h>

namespace brook {

// Encode at most one UART FIFO. A CR at the end of a FIFO leaves its LF
// pending without advancing the logical ring cursor until the next write.
inline unsigned SerialStageFifo(const char* ring, uint64_t mask, uint64_t& cursor,
                               uint64_t end, bool& pendingLf, uint8_t* bytes, unsigned width)
{
    unsigned count = 0;
    while (count < width && cursor < end) {
        const char c = ring[cursor & mask];
        if (c == '\n' && !pendingLf) {
            bytes[count++] = '\r';
            pendingLf = true;
        } else {
            bytes[count++] = static_cast<uint8_t>(c);
            ++cursor;
            pendingLf = false;
        }
    }
    return count;
}

// Observe enqueue-to-UART completion before sampling the transmitter. THRE
// marks the holding register or FIFO empty. TEMT also requires the shifter idle.
template <typename Port>
bool SerialAwaitDrain(Port& port, uint64_t watermark, uint64_t alreadyWritten, uint32_t pollLimit)
{
    for (uint32_t i = 0; i < pollLimit; ++i) {
        if (port.panic()) return false;
        port.progress();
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
