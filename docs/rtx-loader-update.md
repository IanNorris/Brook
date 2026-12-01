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
