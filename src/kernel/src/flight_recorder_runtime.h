#pragma once

#include <stdint.h>

namespace brook {
struct Process;

extern bool g_flightRecorderEnabled;

inline bool FlightRecorderActive()
{
    return __atomic_load_n(&g_flightRecorderEnabled, __ATOMIC_ACQUIRE);
}

void FlightRecorderInit();
void FlightRecorderSample(uint64_t rip, bool userspace);
void FlightRecorderSwitch(const Process* outgoing, const Process* incoming);
void FlightRecorderNameTask(Process* process);
void FlightRecorderForgetTask(Process* process);
void FlightRecorderRequestSave();
void FlightRecorderPrintStatus();
}
