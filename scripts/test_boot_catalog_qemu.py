#!/usr/bin/env python3
"""Exercise live RTX migration, >3 slots and the catalog boot and torn-write paths."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess

from test_rtx_three_slots_qemu import (
    attach, builder, copy_set, outside_partition, partition_extent, sha, tool,
)
from test_rtx_smoke_update_qemu import Vm, make_fixture_disks
from hardware import Hardware


def read_fat(fs, path):
    return subprocess.check_output(["mtype", "-i", fs, "::" + path])


def directory(fs, path):
    subprocess.run(["mmd", "-i", fs, "::" + path], check=True)


def encode(generation, active, trial, rows):
    header = struct.pack("<8sQQQQI20x", b"BRKCAT01", generation, len(rows), active, trial, 1)
    blob = header + b"".join(rows)
    return blob + hashlib.sha256(blob).digest()


def staged_pair(fs, source, slot, verified):
    ident = source.name
    kernel = (source / "KERNEL/BROOK.ELF").read_bytes()
    initrd = (source / "INITRD.IMG").read_bytes()
    directory(fs, f"SETS/{slot:016x}")
    builder.fat_write(fs, f"SETS/{slot:016x}/KERNEL.ELF", kernel)
    builder.fat_write(fs, f"SETS/{slot:016x}/INITRD.IMG", initrd)
    return struct.pack("<7Q32s32s48s32s48s8x", slot, 1700000000 if verified else 0,
                       verified, 1690000000, len(kernel), len(initrd), 0,
                       hashlib.sha256(kernel).digest(), hashlib.sha256(initrd).digest(),
                       ident.encode(), b"proof", b"")


def action(bridge, session, *args, prefix="BOOT_CATALOG_ACTION "):
    _, result = tool.Run(bridge, None).job(
        session, ["/boot/HWRTXUP.ELF", "--catalog", *args],
        predicate=lambda report: report.get("state") in ("completed", "failed", "rejected"),
        name="catalog_test")
    assert result["exit"]["code"] == 0, result
    return next(json.loads(line[len(prefix):]) for line in result["stdout"]["text"].splitlines()
                if line.startswith(prefix))


def scenario(args):
    out = args.output.resolve()
    out.mkdir(mode=0o700, parents=True)
    disk, other = out / "stick.raw", out / "other.raw"
    shutil.copyfile(args.image, disk)
    _, manifest = tool.load_set(args.files)
    builder.build_image(args.files, manifest["files"], other)
    extent = partition_extent(disk)
    offset, _ = extent
    outside = outside_partition(disk, extent)
    fs = f"{disk}@@{offset}"
    prior = copy_set(args.files, out / "legacy-prev", "legacy-prev")
    directory(fs, "PREV")
    for name in ("SET.BIN", "INITRD.IMG", "KERNEL/BROOK.ELF"):
        builder.fat_write(fs, f"PREV/{Path(name).name}", (prior / name).read_bytes())
    # An interruption while first provisioning a mirror must leave the
    # existing loader path working until the catalog is explicitly enabled.
    builder.fat_write(fs, "BOOT0.TBL", b"interrupted first publication")
    old_bytes = {name: read_fat(fs, name) for name in ("SET.BIN", "PREV/SET.BIN")}
    protected = {"other_stick": other, **make_fixture_disks(out)}
    canaries = {name: sha(path) for name, path in protected.items()}
    bridge = Hardware(registry=out / "reg")
    stages = []

    def boot(label, expected=None, migrate=False, confirm=False):
        folder = out / label
        folder.mkdir()
        vm = Vm(folder, disk, other, protected)
        try:
            session = attach(vm, bridge, str(args.operator_seed.resolve()))
            if migrate:
                assert action(bridge, session, "migrate")["action"] == "migrate"
            if confirm:
                assert action(bridge, session, "verify")["action"] == "verify"
            listing = action(bridge, session, "list", "0", "0", prefix="BOOT_CATALOG ")
            if expected is not None:
                assert listing["running"] == f"{expected:016x}", listing
            stages.append({"phase": label, **listing})
        finally:
            vm.close()
        return listing

    migrated = boot("m", migrate=True)
    assert len(migrated["slots"]) == 2 and migrated["running"] == migrated["active"], migrated
    assert all(read_fat(fs, name) == expected for name, expected in old_bytes.items())
    original = read_fat(fs, "BOOT0.TBL")
    generation, count, original_active = struct.unpack_from("<QQQ", original, 8)
    rows = [original[64 + i * 256:64 + (i + 1) * 256] for i in range(count)]
    last_id = struct.unpack_from("<Q", rows[-1])[0]
    for index in range(1, 4):
        name = f"extra-{index}"
        extra = copy_set(args.files, out / name, name)
        rows.append(staged_pair(fs, extra, last_id + index,
                                generation + index if index < 3 else 0))
    active, token = last_id + 3, generation + 3
    builder.fat_write(fs, "BOOT1.TBL", encode(token, active, token, rows))
    builder.fat_write(fs, f"SETS/{active:016x}/TRY{token:016x}.BIN", struct.pack("<QQ", token, active))
    trial = boot("t", active)
    assert len(trial["slots"]) == 5 and trial["slots"][-1]["verified_date"] is None
    assert read_fat(fs, f"SETS/{active:016x}/TRY{token:016x}.RUN") == struct.pack("<QQ", token, active)
    boot("f", active - 1)
    builder.fat_write(fs, "BOOT1.TBL", read_fat(fs, "BOOT1.TBL")[:97])
    boot("r", original_active)

    if args.key:
        upload = copy_set(args.files, out / "signed-update", "signed-update")
        folder = out / "u"
        folder.mkdir()
        vm = Vm(folder, disk, other, protected)
        try:
            session = attach(vm, bridge, str(args.operator_seed.resolve()))
            before = action(bridge, session, "list", "0", "0", prefix="BOOT_CATALOG ")
            refused = tool.Run(bridge, out / "bad-signature").push(
                session, upload, args.key, vm.upload, False, False, 240, tamper="signature")
            assert refused["state"] == "refused" and refused["job"]["exit"]["code"] == 41, refused
            assert action(bridge, session, "list", "0", "0", prefix="BOOT_CATALOG ") == before
            receipt = tool.Run(bridge, out / "upload-receipt").push(
                session, upload, args.key, vm.upload, True, True, 240)
            assert receipt["state"] == "confirmed", receipt
            assert receipt["catalog_slot"] == receipt["new_catalog_slot"], receipt
            listing = action(bridge, receipt["new_session"], "list", "0", "0",
                             prefix="BOOT_CATALOG ")
            verified = next(slot for slot in listing["slots"] if slot["id"] == listing["running"])
            assert verified["name"] == "signed-update" and verified["verified_date"] is not None
            stages.append({"phase": "signed-update", **listing})
        finally:
            vm.close()

    assert outside_partition(disk, extent) == outside
    assert {name: sha(path) for name, path in protected.items()} == canaries
    (out / "verdict.json").write_text(json.dumps({"passed": True, "stages": stages}, indent=2) + "\n")
    print("BOOT_CATALOG_QEMU_PASS")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("files", "image", "operator-seed", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--key", type=Path, help="synthetic signer for the signed update check")
    args = parser.parse_args()
    if not args.image.is_file() or not os.access("/dev/kvm", os.R_OK | os.W_OK):
        parser.error("a regular disposable image and KVM access are required")
    if subprocess.run(["pgrep", "-x", "vmware-vmx"], stdout=subprocess.DEVNULL).returncode == 0:
        parser.error("a VMware guest is running")
    scenario(args)
