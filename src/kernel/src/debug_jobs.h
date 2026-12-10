#pragma once
#include <stdint.h>
namespace brook {
// Framed debug command context only; worker output never uses the serial log.
bool DebugJobHandleCommand(const char* command);
void DebugJobsSetLaunchInhibited(bool inhibited);
bool DebugJobsActive();
void DebugJobsSweepUploads();
}

#if defined(BROOK_RTX_PAIRING_RUNTIME)
#include "../../shared/brook_paired_helper.h"
namespace brook {
struct DebugPairedGrant;
struct Process;
enum class ScopedHelperAction : uint8_t;
ScopedHelperAction DebugJobStaticHelperAction(const Process&);
bool DebugJobHelperBindAllowed(const Process&,uint16_t port);
bool DebugJobPairedStickDispatched(const Process&);
bool DebugJobPairedStickStatusGrant(const Process&,DebugPairedGrant&);
// A fixed receiver is bound to the live authorization of its launch job.
bool DebugJobPairedReceiver(Process& process, const BrookPairedHelperRequest& request,
                            DebugPairedGrant& grant, uint32_t phase, bool transition);
}
#endif
