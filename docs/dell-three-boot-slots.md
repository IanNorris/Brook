# Dell guarded three-slot updates

A Dell installation has a guarded system ESP and fixed kernel/initrd pairs
in `UPDATES/A` and `UPDATES/B`. The third online pair is `UPDATES/C`.
The existing firmware entry and the root and dedicated recovery payloads
retain their roles. Each selector retains the existing CRC, per-file lengths
and SHA-256 hashes. The updater retains its authenticated activation protocol,
and firmware still verifies each selected payload and the disk guard.

An opt-in installation keeps the original two-sector `RECOVERY/BOOTSTAT.BIN`
for A/B. It stores C's health separately in `RECOVERY/BOOTST3.BIN`.
That preserves the journal format old A/B kernels know. The newest selector
gets the existing guarded attempt budget. Once exhausted or invalid,
rollback tries the newest earlier recorded healthy selector whose payload
still verifies. A completed health check or eligible checked shutdown
supplies the existing zero-strike health record.

## Add capacity to an admitted ESP

First verify and install a guarded EFI loader built with this feature using
the existing Dell loader migration procedure. Keep the recovery USB and
independent recovery payload available. From a live guarded Dell pair with
the new updater, at least one A/B health-confirmed selector, and the matching
maintenance markers, run the trusted slot initializer:

```sh
/boot/SSDSLOT.ELF --extend-third <verified-guarded-bootx64-sha256>
```

The standalone initializer is built from `tools/hardware_ssd_slots.c` with
the pinned static guest C toolchain, as for A/B provisioning. The standard
pair includes the new `HWUPSYS.ELF`. Stage the reviewed initializer explicitly
before invoking it. The extension reserves a 64 MiB initrd and 8 MiB kernel
plus small routing records and journal, and refuses before writes if
`fstatvfs` reports less than 73 MiB free. The Dell's nominal 256 MiB ESP does
not establish its free space. The existing payloads, selectors and A/B
journal are preserved. A successful extension publishes `SELECT2.BIN` last.
After an interrupted mutation, inspect the original job and files before
retrying.

## Trial, promote and pin

Run the following host commands with the authenticated boot-pinned session.
Use a new output directory for each command so its receipt survives a
disconnect.

```sh
python3 scripts/dell_slots.py --session "$session" --output "$out/list" list
python3 scripts/dell_slots.py --session "$session" --output "$out/pin" pin A
python3 scripts/dell_slots.py --session "$session" --output "$out/promote" promote B
python3 scripts/dell_slots.py --session "$session" --output "$out/rollback" rollback
```

`list` reports free bytes, confirmation, running/preferred state and the pin.
There is one pin. A new pin replaces it and `unpin` releases it. An update
preserves the running confirmed pair and the pin, reuses an empty or failed
slot first, then displaces the oldest remaining pair. When the pin is older
than both recent confirmed pairs, the pin occupies one of the two retained
positions. A trial upload can begin after the live pair becomes confirmed.

Use `dell_deploy.py --three-slots` for migrated disks. This requires the new
receiver and provisioned ESP before activation. Older A/B kernels can still
boot, but use the checked three-slot workflow for subsequent writes so their
legacy updater cannot ignore the pin. The legacy two-slot promotion tool
retains its purpose on unconverted disks.

Promotion verifies the payload and writes one redundant route record. It
returns `restart_required` and never rewrites payloads. A checked restart
applies a different target. Selecting the currently running pair requires
no restart. A newer uploaded trial supersedes the route preference without
changing the pin.

If all three slots reject the shared profile, recovery remains available.
The old automatic retry of both rejected A/B slots still applies when C is
unused. After a three-slot shared-profile failure, finish the validated
repair through maintenance before reselecting a confirmed set.

## Verification

`test_update_slots` exercises corrupt selectors and route records, recorded
health and fallback from C through B to A. The guarded QEMU fixture
`scripts/test_dell_three_slots_qemu.py` uses disposable images and observes
C boot selection, B fallback and A promotion. The real receiver host fixture
checks pin retention and identical payloads after pointer-only promotion.
