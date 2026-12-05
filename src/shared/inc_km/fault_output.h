#pragma once
#include <stdint.h>

namespace brook {

// Where exception-handler diagnostics go.
//
// A recoverable user-mode fault (the kernel survives; the process gets a signal
// or is killed) must never wait for the UART: at 115200 baud a character is
// ~87 us and the handler runs with interrupts off, so a forensic dump held one
// CPU without timer ticks or TLB-shootdown acks for 200-480 ms. Its output is
// only appended to the in-memory serial tail, which the boot CPU's timer
// drains to the UART a FIFO at a time.
//
// The polled UART path is kept for a declared panic, where every other
// producer is silenced, the machine is going down and the tail will never be
// drained again.
enum class FaultOutputRoute : uint8_t { Tail, PanicPolled };

constexpr FaultOutputRoute FaultOutputSelect(bool panicInProgress)
{
    return panicInProgress ? FaultOutputRoute::PanicPolled : FaultOutputRoute::Tail;
}

// Port: bool panicInProgress(); void tail(char); void polled(char).
template<class Port>
inline FaultOutputRoute FaultOutputPutChar(Port& port, char c)
{
    const auto route = FaultOutputSelect(port.panicInProgress());
    if (route == FaultOutputRoute::PanicPolled) port.polled(c);
    else port.tail(c);
    return route;
}

} // namespace brook
