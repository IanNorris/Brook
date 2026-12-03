#pragma once
#include <stdint.h>

namespace brook {
struct Process;
struct WmShellSurface;
struct ChromeTrayState;
struct RobotWorkerView;
struct RobotRequest;
enum class RobotAction : uint8_t;
struct TrayInput;
const ChromeTrayState& ShellServiceTrayState();
const RobotWorkerView& ShellServiceRobot();
bool ShellServiceSendRobot(RobotRequest&);
bool ShellServiceRobotAction(RobotAction, const char* argument);
void ShellServiceQueueTrayInput(const TrayInput&);
// Media key press for the session's MPRIS route; false (deliver the key to the
// focused client instead) without a tray session that reported a player.
bool ShellServiceQueueMediaKey(uint8_t code);
bool ShellServiceHasSession();
bool ShellServiceTaskbarReady();
bool ShellServiceAllowsWindowCapture(const Process&);

void ShellServiceBeginFrame(uint64_t now);
uint64_t ShellServiceCapture(const WmShellSurface&, uint32_t width, uint32_t height,
                             uint64_t now, int32_t mx, int32_t my);
bool ShellServiceWarmLauncher(uint32_t width, uint32_t height, uint64_t now);
void ShellServiceEndCapture(uint32_t kindMask);
void ShellServiceDraw(const WmShellSurface&, uint32_t* pixels, uint32_t stride,
                      uint32_t width, uint32_t height);
// Taskbars without a current shell service list (shell_output_layout.h).
// The service publishes one list per surface kind, which the shell output
// uses, so these are built and rasterised in the kernel from the same model
// builder. The slot is the output index.
// Capture returns the content key, or 0 when unavailable (draw a fallback).
// Compositor thread only.
// Without BROOK_MULTI_OUTPUT there are no extra outputs: no detached slots.
#if !defined(BROOK_MULTI_OUTPUT) || BROOK_MULTI_OUTPUT
inline constexpr uint32_t ShellServiceDetachedLimit = 4;
uint64_t ShellServiceCaptureDetached(uint32_t slot, const WmShellSurface&, uint32_t width, uint32_t height,
                                     uint64_t now, int32_t mx, int32_t my);
void ShellServiceDrawDetached(uint32_t slot, const WmShellSurface&, uint32_t* pixels, uint32_t stride,
                              uint32_t width, uint32_t height);
#else
inline constexpr uint32_t ShellServiceDetachedLimit = 0;
inline uint64_t ShellServiceCaptureDetached(uint32_t, const WmShellSurface&, uint32_t, uint32_t, uint64_t, int32_t,
                                            int32_t) { return 0; }
inline void ShellServiceDrawDetached(uint32_t, const WmShellSurface&, uint32_t*, uint32_t, uint32_t, uint32_t) {}
#endif
int64_t ShellServiceSyscallInvoke(uint64_t op, uint64_t exchange, uint64_t payload,
                                  uint64_t bytes, uint64_t reserved1, uint64_t reserved2);
}
