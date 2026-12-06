#pragma once

// profiler.h — Sampling profiler with stack trace capture + context-switch tracing
//
// Each LAPIC timer tick (~1ms per CPU), the profiler records the interrupted
// RIP, walks the RBP frame chain for a stack trace, captures the current PID,
// CPU index, and privilege ring into a per-CPU lock-free ring buffer.
// Additionally, every scheduler context switch emits a CS event so the drain
// thread can reconstruct per-process run/block timelines alongside the samples.
// A background kernel thread continuously drains events to serial output.
// A host-side script (profiler_to_speedscope.py) converts the text dump
// to Speedscope JSON for visualization.
//
// Serial format:
//   P  <tick_dec> <pid_hex> <cpu> <flags> <rip0_hex>;<rip1_hex>;...
//   CS <tick_dec> <cpu>     <old_pid_hex> <new_pid_hex>

#include <stdint.h>

namespace brook {
struct Process;

// Capture only the selected application and its graphics infrastructure.
enum FrameGpuStage : unsigned {
    FrameQueued, FrameTaken, FramePrepBegin, FrameDeviceSyncBegin,
    FrameDeviceSyncEnd, FrameDeviceBegin, FrameDeviceEnd, FrameCpuSyncBegin,
    FrameCpuSyncEnd, FrameRetired, FrameObject, FrameFenceSignal,
    FrameFenceWait, FrameBlitBegin, FrameBlitIssue, FrameBlitEnd,
    FrameBatch, FrameFenceDependency,
    FrameRenderIssue, FrameRenderBreadcrumb, FrameRenderContextRetired,
    FrameRenderFrequency, FrameRenderFrequencyRequest, FrameRenderPowerControl,
    FrameRenderFrequencyCaps, FrameRenderFrequencyTrial,
    FrameDesktopBegin, FrameDesktopCadence, FrameDesktopEnd,
};
// The text format reserves trace kinds 5–15 for client waits.
enum FrameWaitStage : unsigned {
    FrameWaitBegin = 5, FrameWaitEnd = 6, FrameFenceObserved = 7,
    FrameFutexWake = 8, FrameGpuWake = 9, FrameFencePublished = 10,
    FrameHighresWakeLatency = 11, // id = IRQ to ready (ns), value = ready to dispatch (ns)
};
enum FrameWaitSource : uint64_t {
    FrameWaitSyncFilePoll = 1, FrameWaitSyncFileEpoll = 2,
    FrameWaitFutex = 3, FrameWaitIntelIoctlBase = 0x100,
};
bool ProfilerFrameTraceActive();
int ProfilerStartFrameTrace(uint32_t durationMs, const Process* application);
int ProfilerStartFrameTrace(uint32_t durationMs, uint16_t group, uint64_t incarnation,
                            const char* outputDir);
bool ProfilerFrameTraceWatchesClient();
void ProfilerTraceClientWait(const Process* task, FrameWaitStage stage,
                             uint64_t id, uint64_t value = 0);
void ProfilerTraceCurrentWait(FrameWaitStage stage, uint64_t id, uint64_t value = 0);
void ProfilerTraceFencePublished(uint64_t id, uint32_t state);
void ProfilerTraceReady(const Process* process);
void ProfilerTraceMutex(const Process* waiter, const Process* holder,
                        const void* mutex, bool granted);
void ProfilerTraceGpu(uint16_t origin, unsigned stage, uint64_t id,
                      uint64_t value = 0, uint64_t timestamp = 0);

// Initialise profiler subsystem (creates kernel thread, does NOT start sampling).
void ProfilerInit();

// Start profiling for 'durationMs' milliseconds (0 = until ProfilerStop).
// Defaults to the checked writable /data/home. For an explicit absolute
// directory, create the final component if necessary and its parent exists.
int ProfilerStart(uint32_t durationMs, const char* outputDir = nullptr);

// Stop profiling early and flush remaining samples.
void ProfilerStop();

// Is the profiler currently sampling?
bool ProfilerIsRunning();
// First output error for the most recently started capture, or zero.
int ProfilerLastError();

// One sample taken when this exact thread executes on a LAPIC tick.
// User mode exposes only the interrupted IP. Kernel frames are bounded to
// the local current stack and executable kernel/module text.
struct ProfilerThreadSample {
    static constexpr uint8_t MaxFrames = 8;
    uint64_t tick;
    uint64_t frames[MaxFrames];
    uint32_t cpu;
    uint8_t depth;
    bool userMode;
};
// First request arms for up to 250 ms; -EAGAIN means retry, -ETIMEDOUT
// means it did not run at a sampling tick. Success consumes the sample.
int ProfilerPollThreadSample(uint16_t tid, uint64_t incarnation, ProfilerThreadSample& out);

// Called from the LAPIC timer ISR on every CPU.
// interruptedRip: the RIP from the interrupt frame.
// interruptedCs:  the CS from the interrupt frame (to determine ring).
// interruptedRbp: the RBP at interrupt time (for frame pointer walking).
// Must be safe for ISR context: no locks, no memory allocation.
void ProfilerSample(uint64_t interruptedRip, uint64_t interruptedCs, uint64_t interruptedRbp);

// Called from the scheduler immediately before each context_switch().
// oldPid: PID of the process being switched away from (0xFFFF = idle).
// newPid: PID of the process being switched to.
// Must be safe for scheduler context: no locks, no memory allocation.
// Explicit outgoing bounds: ProcessCurrent already names the incoming task.
void ProfilerContextSwitch(const Process* outgoing, const Process* incoming);

} // namespace brook
