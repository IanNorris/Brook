# Boot catalog operations

Use a v3 bridge session attached to the current boot. The same host command
manages the RTX boot stick and the guarded Dell ESP.

```sh
catalog() { python3 scripts/boot_catalog.py --platform rtx --session "$SESSION" "$@"; }
catalog --output "$RUN/migrate" migrate
catalog list
catalog --output "$RUN/activate" activate "$SLOT_ID" --restart
catalog --output "$RUN/verify" verify
catalog --output "$RUN/pin" pin "$SLOT_ID"
catalog --output "$RUN/unpin" unpin "$SLOT_ID"
catalog --output "$RUN/remove" remove "$SLOT_ID"
```

Use `--platform dell` for the Dell. Use a new receipt directory for every
mutation. Select a slot by ID or by its unique name. The inventory shows the
active and running IDs, free bytes, space warning, and each set's build time,
verified date, tag, commit and pin. Unknown legacy dates are null. If the
catalog changes while an inventory is in progress, request a new list.

Activation selects an existing set. With `--restart`, it uses Brook's checked
restart and verifies the new running slot and payload. Activation needs zero
restarts when that set is already running. Without `--restart` it leaves
the new selection for the next boot. If the restart prompt is rejected, the
selection remains pending. Use `--operator-key` on activation when the target
slot admits a different v3 key. A missing reply leaves the transaction and power
request IDs in the receipt for inspection.

Verify the running set after its checks pass to mark it eligible for fallback.
On the Dell, the guarded-desktop health gate must also pass before verification.
A trial uses a one-shot ticket. If it restarts before verification, the loader
tries the remaining confirmed slots in the fallback order described below.
It skips pairs whose files fail length, executable or hash checks. A confirmed
kernel that passes those checks and then hangs has no catalog-specific watchdog.

On an RTX catalog trial, **Restart** in the power menu offers **Keep testing
this build** and **Go back**. Keep writes a separate ticket after a successful
checked sync. The loader consumes it for one more boot of the active trial.
The selected catalog entry continues to use the boot stick's feature settings.
A fallback runs with that image's defaults, like a legacy PREV boot.
Pin any long-lived known-good set you intend to retain. Removal is refused for
a pinned, active or running set or for the last verified set. The catalog has
no fixed small slot rotation. Keep space for the next complete set and use the
free-space warning, which appears below 128 MiB, to decide when to remove
unused, unpinned slots.

## Desktop controls on RTX and guarded Dell

Open **Boot generations** beside the Restart button in the launcher. The
list shows the 20 latest unique kernel and initrd pairs. It distinguishes
the running build, the selected next boot, verified builds and trials.
Selecting an entry opens a short confirmation and uses the checked restart
after saving the choice. An unverified build receives a one-use trial.

The taskbar **Build** popup shows the current boot state. During a trial,
**Accept this build** opens a confirmation that makes the running build
eligible for verified fallback. Press Enter locally to confirm either
action, or Esc to cancel. An older prompt is refused if the catalog has
changed. Install the matching wire-22 Clearwater shell with this kernel.

On the Dell, these controls appear after the guarded desktop admits the
boot ESP and verifies the catalog identity handed over by the loader.
Accept also waits for the guarded desktop health check and requires a
consumed trial ticket. If a host upload or catalog action holds the
receiver lock, the popup asks you to try again after it finishes.

Once the current build is verified, **Approve this build** records a second
stamp from the local input device. The catalog list reports both the
verification date and the manual approval date. Approval is bound to the
slot and the exact kernel and initrd digests. On catalog fallback, the loader
tries manually approved, verified builds in approval order, newest first,
then other verified builds in verification order. A torn approval record
is ignored and does not erase the underlying verification. Remote
`verify` sets only the verification stamp.

On a legacy root/PREV stick, the Build popup can also accept a running
root trial. The confirmation clears that pair's trial marker. The
generation list becomes available after catalog migration.

## Ordered boot tests

Run a matrix from one authenticated host session. The runner selects the
existing catalog slots, uses a checked restart for each step, and checks
the new boot and payload before starting the test. A matrix finishes on
the designated verified return slot. The same flow runs on RTX or Dell.
Each restart uses that image's normal prompt and timeout. A local rejection
stops the sequence.

```json
{
  "return": "known-good",
  "steps": [
    {"slot": "candidate-a", "hook": ["/nix/profile/bin/test-app", "--smoke"], "timeout_s": 90},
    {"slot": "candidate-b", "timeout_s": 30},
    {"slot": "candidate-c"}
  ]
}
```

```sh
catalog --output "$RUN/matrix" sequence matrix.json --boot-timeout-s 180
```

Hooks are argument arrays for an absolute executable in the guest. They
run as the desktop user from `/tmp`. The default hook timeout is 60
seconds. A timeout without a hook sets the dwell time after a verified
boot. A step with neither advances as soon as the boot is verified.

A failed or timed-out hook is recorded and the runner continues with a
checked restart. An authenticated firmware fallback to a known verified
pair is recorded as a failed step and never runs that step's hook. The
runner still returns to the designated slot, with a nonzero result for
any failed step. A rejected restart, lost observation or unverifiable
boot stops the run. Keep the host command running during the matrix.
After interruption, inspect the top-level receipt and the individual
activation and hook receipts before making another mutation.

Use the same operator admission across the planned builds, or supply
`--operator-key` for the new boots. A running unverified slot must be
left before it can receive a new trial ticket. Plan a different first
slot if already testing that trial, and place another slot between
repeated boots of an unverified trial.

## Migration and new sets

Start on the existing confirmed, known-good boot with the catalog-aware loader
and updater already installed through the platform's existing loader
provisioning procedure. Keep recovery media available. Record the current
inventory with the legacy platform tool, then run `migrate`. List the imported
slots before uploading or changing the active selection. On media with legacy
RTX ROOT/PREV or Dell A/B/C pairs, the updater imports eligible pairs and their
available metadata. Catalog slots use raw kernel and initrd pairs on both
platforms. Compressed pairs need raw replacements before migration. A Dell with
only a legacy root pair needs the existing guarded A/B bootstrap first.

The loader ignores provisional tables until the first migration has flushed
both mirrors and published `BOOTCAT.OK`. The active ID and all slot rows are
stored together in each checksummed generation. On later boots, the loader uses
the newest intact copy. The RTX signed update and Dell authenticated update
policies still apply. Authorized tooling writes the local catalog through the
platform's boot-partition write gate. Catalog checksums detect torn writes and
payload corruption.

The RTX signed file-set push remains the entry point for uploading new files.
Its signed manifest covers the set's build time and tag. The catalog stores
the kernel and initrd per slot. The EFI loader and its boot configuration are
shared and managed by the loader provisioning procedure. An update receipt
includes the assigned `catalog_slot`. Use the normal checked push and restart
options and verify only after the set passes its checks.

For the Dell, build and run the QEMU gate on the exact raw pair, then use
`dell_deploy.py --catalog` with the usual session, pair and output options.
The name comes from the checked pair's payload ID. The builder's `--tag` is
optional. Its catalog metadata travels with the authenticated update job.

## db.sh and tpush.sh

For migrated media, keep `tpush.sh` as the upload operation for new RTX sets.
Use the returned slot ID as the trial identity. A `db.sh` run can list slots at
the start, activate the trial once, test the attested running slot and verify
that slot only on success. Save the known-good ID before trial, and pin it if it
should remain available indefinitely. Restore it with `activate ID --restart`
and a new receipt directory. The restore uses the existing files and needs only
one restart, or zero if it is already running. On an unexpected boot or a lost
reply, list on the newly attached session and inspect the original receipt
before deciding which step to run.

For legacy media, retain the platform-specific workflows.
[RTX boot slots](rtx-boot-slots.md) · [Dell three boot slots](dell-three-boot-slots.md)

## Deploy a named build from the host

Use a boot-pinned session for the target machine. The wrapper runs the
same signed RTX update or guarded Dell deployment and preserves its
receipt in the new output directory. Confirm only after testing the
running build. A reboot yields a new session in the deployment receipt.

```sh
python3 scripts/brook_deploy.py rtx --session SESSION push files-06a39512-int30a \
    --sets-dir /data/Programming/Brook/rtx-smoke --key KEY --output RECEIPT
python3 scripts/brook_deploy.py rtx --session NEW_SESSION confirm

python3 scripts/brook_deploy.py dell --catalog --session SESSION push PAIR \
    --sets-dir DELL_BUILDS --output RECEIPT
python3 scripts/brook_deploy.py dell --catalog --session NEW_SESSION list
python3 scripts/brook_deploy.py dell --catalog --session NEW_SESSION confirm \
    --output CONFIRM_RECEIPT
python3 scripts/brook_deploy.py dell --catalog --session NEW_SESSION revert SLOT_ID \
    --output REVERT_RECEIPT
```

Use `--catalog` on migrated RTX media to list, confirm and revert catalog
slots. A catalog revert requires a verified slot, identified by its ID or
unique name. On the fixed-slot RTX flow, `revert` defaults to PREV and
requires a three-slot-aware loader. On an older two-slot trial the existing
checked restart falls back to PREV. To revert a Dell without a catalog,
deploy its previous checked pair through the guarded deployment flow.
