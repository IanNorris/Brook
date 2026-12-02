# RTX boot-stick loader updates

The default UEFI entry on BROOK_RTX remains `\EFI\BOOT\BOOTX64.EFI`.
Ordinary signed set updates preserve that file. Root/PREV and confirmation
continue to select the kernel and initrd. EFI loader selection is independent
of set confirmation.

Stage a loader from a checked build directory with the authenticated bridge
session and the host-side RTX update key.

```sh
python3 scripts/rtx_smoke_update.py stage-loader \
    --session "$session" --files "$set_dir" --key "$update_key" \
    --output "$new_receipt_dir"
```

This command requires a running set that contains the new HWRTXUP helper.
Boot and confirm that set under the old loader first. The helper accepts the
loader manifest only under the dedicated loader signature domain. It checks
the exact byte count and SHA-256 before requesting write access to the
running stick. It writes and syncs a temporary file, reads it back, and
publishes it under `EFI/BOOT/B<uppercase SHA-256>.EFI`. It then verifies
the file again through a fresh read-only mount. A second stage of the same
bytes verifies the candidate already on disk. Existing different bytes at
that candidate path are refused.

Use the exact EFI path in `receipt.json` (`update.loader_path`) to select
the candidate once in firmware's **Boot From File** menu, if available. The
candidate reads the same root configuration and uses the same root/PREV
selection. A return to firmware, or a reset after a hang, leaves the normal
USB boot entry available. Firmware that supports adding a separate named EFI
entry can pin the candidate by path after successful testing and retain the
normal USB entry for recovery. HWRTXUP does not change EFI variables or boot
order. If the firmware has no file picker and no independent EFI entry can be
configured, loader activation remains a separate maintenance operation.

If the connection drops, inspect the receipt and guest job before reissuing
anything. The default loader and root/PREV markers remain available during
an incomplete loader transfer. Candidate names can accumulate with distinct
versions. A candidate already referenced by firmware must remain on disk.

A file set built with a different `BOOTX64.EFI` can still be pushed with
the current receiver. The push updates the kernel and initrd as a normal
trial and preserves the default EFI file. Use `stage-loader` for the
candidate itself.

## Attended default promotion

On a confirmed, accessible Brook session, stage both the current default
image and the desired replacement with `stage-loader`. The exact content
hashes are in the staging receipts. With the operator present and prepared
to restore the old default from the backup if needed, run:

```sh
python3 scripts/rtx_smoke_update.py promote-loader \
    --session "$session" --current "$current_sha256" --candidate "$candidate_sha256" \
    --key "$update_key" --output "$new_receipt_dir"
```

The terminal asks for the full candidate hash. Proceed only after the
receipt says `loader_promoted` and reports a verified default, backup and
staged candidate. Promotion leaves a running userspace session in place.
An attended restart separately checks the new default. To undo a
successful promotion on a reachable session, reverse the two hashes in
a new signed request. Both content-addressed copies remain available.
If the new loader cannot boot, restore the old default on the stick
through the operator's recovery environment.

Authorize promotion with its own signed request. Include the staged
candidate SHA-256, the expected current default SHA-256, and the authenticated
boot and transaction identities in the signed record. Verify the candidate
and the backup at their content-addressed paths on the admitted stick.
Refuse when their contents, the expected current default, or the attached
boot identity differ. The current default must have an independently
allocated backup with verified bytes before any write to the default.

Copy the candidate into a private temporary file and flush it and its
directory entry before publication. Publish by changing the active file
entry in one directory-sector write. The generic FAT rename path is
unsuitable because it refuses an existing target or removes it before
renaming. When the two entries are in the same sector, exchanging the
allocation and size metadata keeps both complete files reachable throughout
the operation. The original default remains reachable at the immutable
backup path after temporary-file cleanup.

A full default directory sector can place the temporary in a different
sector. In this case, detach its directory entry and flush, publish the
default with one directory-sector write and flush, then give the old
allocation to the temporary entry again. No committed intermediate state
has two active references to the same allocation. A reset at an
intermediate step can leave one orphan FAT chain, which requires
filesystem maintenance to recover the space. The complete old or new
default and the separately allocated backup remain readable.

A failed device write or flush makes the result uncertain. Read back the
active loader and backup from a fresh read-only mount and report their
hashes before any retry or restart. A sector write depends on the
device's sector durability and tear behavior, so the recovery plan keeps
the original loader bytes available independently.
