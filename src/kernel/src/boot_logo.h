#pragma once

#include <stdint.h>

// Boot logo and progress bar display.
//
// Renders the Brook logo centered on screen with a progress bar below it.
// Called during kernel initialization to show boot progress.
//
// The logo is baked at build time from data/branding/brook-mark.png into a C header.
// The serial log retains stage names; fatal boot errors restore text output.

namespace brook {

// Initialise the boot logo display. Clears the screen to black and renders
// the logo centered horizontally, vertically offset above center.
// Must be called after TtyInit().
void BootLogoInit();

// Update the progress bar (0–100).
// Text is a short stage label recorded in the serial log; known labels also
// set the user-facing status line under the bar (boot_status_text.h).
void BootLogoProgress(uint8_t percent, const char* text);

// Set the status line shown under the bar (and advance the bar) without a
// serial record, e.g. a long copy reporting "Loading system image 512 / 5415 MB".
void BootLogoStatus(uint8_t percent, const char* status);

// Long boot work (disk checks): shown on the detail line under the status
// line with its running time; a recovery activity also switches the headline
// to "Recovering after unexpected restart" (boot_activity.h). Begin returns an
// id for Update/End, or -1 when no slot is free (nothing is shown then).
int BootLogoActivityBegin(const char* text, bool recovery);
void BootLogoActivityUpdate(int id, const char* text);
void BootLogoActivityEnd(int id);

// Compositor side: the splash on every output of its back buffer. The key
// changes whenever the splash text or bar would change (each second while a
// running time is shown). Render draws one output (full = logo and clear;
// otherwise only the bar and the text rows) and returns the rows it wrote.
struct BootLogoRows { uint32_t first = 0, end = 0; };
uint64_t BootLogoDisplayKey(uint64_t nowMs);
BootLogoRows BootLogoRender(uint32_t* pixels, uint32_t width, uint32_t height, uint32_t stride,
                            bool full, uint64_t nowMs);

// Restore text output and record the boot error.
void BootLogoError(uint8_t percentAtError, const char* errorText);

// Clear the boot logo and restore normal TTY mode.
void BootLogoClear();
// Relinquish framebuffer ownership without clearing the completed desktop.
void BootLogoFinish();
bool BootLogoActive();
#if defined(BROOK_GENERIC_INSTALL)
void BootLogoStartRecoveryLog();
#endif

} // namespace brook
