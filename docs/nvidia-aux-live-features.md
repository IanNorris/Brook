# NVIDIA AUX live features

Settings and `bridge features list` identify **nv-aux-frame-unlock** and
**nv-glass-import-cache** as live on provisioned NVIDIA Glass boots. The
existing checked feature transaction persists changes, compares the Settings
preview against the actual policy before a local change, and verifies the
policy after application. Reset restores the boot image value. Frame unlock
defaults off. Import cache follows the image's `/etc/nv-glass-import-cache`
marker.

The existing `bridge hardware nv-aux frame-unlock on|off|status` and
`bridge hardware nv-aux import-cache on|off|status` are transient. They use
the same policy lock and never write the feature journal. A caller can get
busy during another runtime transaction. Unsupported devices and unprovisioned
or RM-owned displays report unavailable. Restore the initial effective value
at the end of an A/B run. Use a fresh renderer observation for the sample
boundary. Applied means the live kernel policy changed. A copy already in
flight finishes under the path it entered, and Glass picks up the cache value
on its next frame loop. Its DESKTOP_NV_IMPORT_CACHE line records the import
policy transition and trims shared imports when disabling.

## Existing records

BRKFEAT2 stores names and values, so the same authenticated records remain
valid. Boot initialization now consumes these two values as runtime initial
policy from the record the loader actually selected. A pending record stays
pending until provisioning of the original trial boot. On committed trial
boot, both options follow that record. If the trial fails, both follow the
previous good record on the next boot. An unrelated boot feature keeps its
existing admission and health requirements. Runtime commits cannot replace
or acknowledge a pending or booting generation.

## Other Glass and timer controls

Blur and latch-ready have renderer-local runtime controls and need checked
requested/applied reporting when moved into the common registry. Rain tuning
already reloads at runtime. Its boot kill switch remains separate. The
vblank clock needs an explicit temporary-Off result so Wayland keeps probing
after it clears the phase baseline. Regional draw needs a fresh full baseline.
Glass priority is selected when the renderer creates its channel. Glass
backend choice and extra slots rely on boot provisioning. Xwayland DRI3
requires service recreation.

Keep true direct scanout on its separate prototype. It needs boot-installed
client DMA contexts, a live admission gate, full composited replacement on
affected heads and verified hold retirement while Off is pending. Keep high
resolution deadlines on their separate prototype. True live disable needs to
close precise admission, drain or migrate each CPU's waits, and confirm each
LAPIC returned to periodic service without double accounting.
