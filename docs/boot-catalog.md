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
tries confirmed slots from newest verification to oldest. It also skips
confirmed pairs whose files fail length, executable or hash checks. A confirmed
kernel that passes those checks and then hangs has no catalog-specific watchdog.
Pin any long-lived known-good set you intend to retain. Removal is refused for
a pinned, active or running set or for the last verified set. The catalog has
no fixed small slot rotation. Keep space for the next complete set and use the
free-space warning, which appears below 128 MiB, to decide when to remove
unused, unpinned slots.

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
