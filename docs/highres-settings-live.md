# High-resolution timer in Settings

The High-resolution deadline row keeps its existing boot value, default, and provisional reboot flow. With `BROOK_HIGHRES_TRANSIENT=ON` and a matching kernel, Settings also offers a separate, reversible action for the running boot. Its request and effective labels describe the transient LAPIC mode. They have no effect on the boot journal or its history.

The shared Settings API uses operations 16–18 for typed status, request, and confirmation result. It keeps the same registry row, array count, and Clearwater shell layout. Status accepts only the highres row index. Requests use the existing desktop UID, initial namespaces, safe/root feature gate, and a visible confirmation requiring a subsequent local-device keypress. The timer controller compares the epoch under the scheduler ready lock and returns the exact admitted epoch. The acknowledgement probe reads each owning LAPIC's checked mode reports for that epoch. Bridge requests and Settings requests use the same controller. An earlier successful confirmation cannot act as proof of a later bridge request's mode.

Settings polls while the Features page is visible. An admission shows Pending until the checked mode acknowledgements arrive. A fallback or revoked clock reports unavailable and still permits returning to periodic mode when the timer controller is present. An unrelated newer epoch is identified as superseding the local request. On older kernels the regular reboot action remains available.

## Scoped acceptance

The already accepted four-vCPU transient timer proof on `6e6c3d5a` measured actual LVT transitions independently of the typed UI. Its scheduler, clock-event, coarse housekeeping, deadline heap, and wake behavior are unchanged. Repeat only the new path in a matched private guest with the compile switch enabled:

- Open Features in exact Settings and verify the durable boot value and live value are separately labeled. Use local keyboard Enter for the live action and wait for the admitted generation and all CPU mode acknowledgements. Record one bounded timer probe for each direction and the final checked flush.
- Press Escape in a second confirmation and verify the mode and generation are unchanged. While a confirmation is visible, use the authorized bridge to change the timer mode. The stale local Enter must refuse or show superseded without overwriting the newer generation.
- Check that a boot edit retains its existing distinct wording and semantics. Compare the unchanged feature journal before and after the live-only sequence. The prior boot-only Settings fixture and guarded kernel compatibility evidence remain applicable.
- Use the same exact Settings package with the transient option disabled to verify the existing reboot control and absence of a live button. Real timer clock withdrawal need not be forced on a device. The focused host test already exercises the returned fallback and unavailable states.
