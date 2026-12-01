#pragma once

#include <stddef.h>
#include <stdint.h>

namespace brook {

// Read the CMOS RTC and initialise the wall-clock epoch.
// Call after KvmClockInit, before AP/application readers; source fixed at boot.
void RtcInit();

// Fallback CMOS-based timer-frequency discipline. Never rebase elapsed time.
// The stable-pvclock timer path does not call this routine.
void RtcRecalibrateLapic();

// Nanoseconds since Unix epoch, advanced from one boot CMOS/elapsed anchor.
// CMOS precision is one second. No runtime wall-clock setting is implemented.
// Non-KVM fallback uses raw delivered timer ticks, subject to calibration/drift.
uint64_t RtcNowNs();

// Get current wall-clock time as Unix timestamp (UTC).
uint64_t RtcNow();

// Get current wall-clock time adjusted by timezone offset.
uint64_t RtcNowLocal();

// Broken-down local time from the same wall clock and timezone.
struct CalendarClock;
CalendarClock RtcReadTaskbarClock();

// Configure the desktop zone before applications and the compositor start.
void RtcConfigureBootTimezone();
// Boot-time schedule of pairs of little-endian u64 UTC epoch and i32 offset.
constexpr size_t RtcMaxTimezoneScheduleBytes = 1024 * 12;
bool RtcInstallTimezoneSchedule(const uint8_t* data, size_t size);

// Set timezone offset in seconds east of UTC (e.g. +3600 for UTC+1).
void RtcSetTimezoneOffset(int32_t offsetSec);

// Get current timezone offset.
int32_t RtcGetTimezoneOffset();

// Format a Unix timestamp into "HH:MM" or "HH:MM:SS" (local time).
// Returns buf. If showSeconds is false, buf needs at least 6 bytes.
// If showSeconds is true, buf needs at least 9 bytes.
char* RtcFormatTime(char* buf, uint64_t epochSec, bool showSeconds);

// Format a Unix timestamp into "YYYY-MM-DD" (local time). buf needs 11 bytes.
char* RtcFormatDate(char* buf, uint64_t epochSec);

// Format as "HH:MM  DD Mon YYYY" for taskbar. buf needs 24 bytes.
char* RtcFormatTaskbar(char* buf, uint64_t epochSec, bool showSeconds);

} // namespace brook
