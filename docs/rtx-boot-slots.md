# RTX boot slot operations

The RTX boot partition holds `root`, `PREV`, and `PREV2`. A push still
installs a signed file set as a one-shot root trial. If the trial is never
confirmed, the loader tries the newest confirmed set first. Confirming a
successful trial makes it the newest confirmed set. The two archive slots
keep confirmed sets available for rollback. One confirmed set can be pinned.
An older pin occupies one archive slot, so it takes precedence over an
unpinned set that would otherwise be retained.

Slot control uses the authenticated v3 operator session and the existing
boot-partition write gate. Promotion selects a retained confirmed set through
boot metadata. The loader checks the selected set against its own file
record before booting it. Uploading a new set still requires the existing
signed manifest and file verification.

```sh
python3 scripts/rtx_smoke_update.py list --session "$SESSION"
python3 scripts/rtx_smoke_update.py pin PREV2 --session "$SESSION" --output "$RECEIPTS/known-good-pin"
python3 scripts/rtx_smoke_update.py promote PREV2 --session "$SESSION" --restart --output "$RECEIPTS/restore"
python3 scripts/rtx_smoke_update.py unpin --session "$SESSION" --output "$RECEIPTS/known-good-unpin"
```

Use the payload ID in `list` to find the actual slot for a named build.
`rank=1` is the preferred confirmed set and `rank=0` means unconfirmed or
empty. A damaged set can appear as pinned with no payload ID and rank zero.
It still occupies its reserved slot until the operator unpins it. `list`
also reports the free bytes on this FAT partition. Three
88 MB sets use about 264 MB before FAT allocation overhead and temporary
staging space. The update preflight accounts for the space it needs before
starting replacement writes. Read the live free-byte count for the
selected boot disk before planning a trial.
New stick images budget five set-sized allocations plus 64 MiB of slack.
An 88 MiB set therefore yields a 512 MiB ESP, including space for the
incoming files and a temporary archive during replacement.

`promote` clears trial selection and records the confirmed target as the
next boot. Add `--restart` to run the existing checked restart workflow.
The helper returns `already_running` when the booted set matches the target,
even when `--restart` was supplied. Otherwise an explicit restart switches
to the selected set once. A verified restart receipt includes the new session,
running payload ID, and reported slot. The host verifies the initrd digest
from the authenticated bridge. A legacy guest with matching payload and
initrd may return `new_boot_legacy` if it cannot report the slot. Further
remote slot management requires the BF-aware guest tools and kernel.
On a managed boot, the EFI handoff disables the old two-slot update gate
even if the retained kernel predates BF. The system-volume identity is
still passed to that kernel. The common EFI loader and its configuration
remain in place during promotion.
Changing the EFI loader in a signed push still uses the existing FAT
unlink and rename sequence. A power cut between those two calls can
remove the firmware's default loader path and require recovery media.

## Desktop helpers

- `tpush.sh FILES TAG` is for a new trial. Keep its desktop runner lock,
  signed `push --restart`, and check for `new_boot_verified` with the
  expected payload. It leaves the trial unconfirmed.
- `db.sh FILES TAG` can resume the already-running trial identified by the
  pinned boot and payload. Keep the existing test and confirmation checks.
  A failed or unconfirmed trial should return to the newest retained
  confirmed set through the checked restart path. Read `list` to see which
  confirmed set will be tried first. Its slot can be either archive slot.
- To restore an older pinned build, use `list` and then `promote` under the
  same runner lock. Update the shared session file only when the receipt
  carries a verified new session. For `already_running`, retain the current
  session. Inspect the receipt on a rejected restart or an uncertain job
  result. The selection may already have changed, so a second push or
  promotion would be a new operation.
