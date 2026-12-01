#!/usr/bin/env python3
"""Verify three signed RTX boot sets on disposable FAT32 USB disks in KVM.

Use a raw kconsole set built with synthetic update/operator credentials.
This fixture derives three payload IDs from that set, signs each update
through the public host tool, and uses only loopback network forwarding.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

from test_rtx_smoke_update_qemu import Vm, builder, fat_files, make_fixture_disks, sha, tool


def copy_set(files, destination, payload_id):
    """Create a new boot payload while keeping the exact loader and kernel."""
    blobs, manifest = tool.load_set(files)
    destination.mkdir()
    for name, data in zip(tool.NAMES, blobs):
        path = destination / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    initrd = destination / "INITRD.IMG"
    builder.fat_write(initrd, "ETC/hardware-payload-id", (payload_id + "\n").encode())
    records = destination / "SET.BIN"
    records.write_bytes(builder.stick_set(
        (destination / "KERNEL/BROOK.ELF").read_bytes(), initrd.read_bytes(), payload_id))
    manifest["payload_id"] = payload_id
    for name in ("INITRD.IMG", "SET.BIN"):
        path = destination / name
        manifest["files"][name] = {"bytes": path.stat().st_size, "sha256": sha(path)}
    (destination / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    tool.load_set(destination)
    return destination


def slot_map(status):
    return {row["payload_id"]: row for row in status["slots"] if row["payload_id"]}


def physical_names(slot):
    return {name: name if slot == "root" else f"{slot}/{name.rsplit('/', 1)[-1]}"
            for name in tool.NAMES}


def partition_extent(image):
    table = json.loads(subprocess.check_output(["sfdisk", "--json", str(image)]))["partitiontable"]
    assert table["label"] == "gpt" and len(table["partitions"]) == 1, table
    part = table["partitions"][0]
    start, size = (part[field] * table["sectorsize"] for field in ("start", "size"))
    # The reused Vm and FAT hash helpers assume the builder's 1 MiB ESP offset.
    assert start == 1048576 and size > 0 and start + size < image.stat().st_size, table
    return start, size


def outside_partition(image, extent):
    start, size = extent
    with image.open("rb") as raw:
        digest = hashlib.sha256(raw.read(start))
        raw.seek(start + size)
        for block in iter(lambda: raw.read(1048576), b""):
            digest.update(block)
    return digest.hexdigest()


def fat_free_bytes(image, offset):
    listing = subprocess.check_output(["mdir", "-i", f"{image}@@{offset}", "::/"],
                                      env=dict(os.environ, LC_ALL="C"), text=True)
    entries = [line.strip()[:-len("bytes free")] for line in listing.splitlines()
               if line.endswith("bytes free")]
    assert len(entries) == 1, listing
    return int("".join(entries[0].split()))


def attach(vm, bridge, seed):
    vm.wait_for("DEBUG_TCP: listening on port 1234")
    vm.wait_for("BRIDGE endpoint tcp 10.0.2.15:1234", 90)
    return bridge.attach("127.0.0.1", vm.port, auth_mode="v3",
                         operator_key_file=seed)["session"]


def scenario(args):
    from hardware import Hardware

    base = args.output.absolute()
    base.mkdir(parents=True, mode=0o700)
    _, manifest = tool.load_set(args.files)
    paths = {"a": args.files}
    identities = {"a": manifest["payload_id"]}
    by_id = {identities["a"]: args.files}
    for tag in ("b", "c", "d"):
        identities[tag] = f"brook-rtx-bf-{tag}"
        paths[tag] = copy_set(args.files, base / f"files-{tag}", identities[tag])
        by_id[identities[tag]] = paths[tag]
    stick = base / "stick.raw"
    other = base / "other.raw"
    shutil.copyfile(args.image, stick)
    extent = partition_extent(stick)
    protected_stick = outside_partition(stick, extent)
    builder.build_image(args.files, manifest["files"], other)
    protected = {"other_stick": other, **make_fixture_disks(base)}
    canary = {key: sha(path) for key, path in protected.items()}
    seed = str(args.operator_seed.absolute())
    recordings = []
    bridge = Hardware(registry=base / "hardware-registry")

    def inspect(session, expected_running, stage):
        run = tool.Run(bridge, None)
        status = run.list_slots(session)
        by_payload = slot_map(status)
        assert run.payload_id(session) == identities[expected_running], status
        assert by_payload[identities[expected_running]]["slot"] == status["running"], status
        assert 0 < status["free_bytes"], status
        recordings.append({"stage": stage, **status})
        (base / "slots.json").write_text(json.dumps(recordings, indent=2) + "\n")
        return by_payload

    def push(session, vm, name, confirm):
        run = tool.Run(bridge, base / f"push-{name}")
        receipt = run.push(session, paths[name], args.key, vm.upload, True, confirm, 240)
        assert receipt["state"] == ("confirmed" if confirm else "new_boot_verified"), receipt
        assert receipt["new_payload_id"] == identities[name], receipt
        return receipt["new_session"]

    first_boot = base / "update-boots"
    first_boot.mkdir()
    vm = Vm(first_boot, stick, other, protected)
    try:
        session = attach(vm, bridge, seed)
        initial = inspect(session, "a", "legacy-root")
        assert set(initial) == {identities["a"]} and initial[identities["a"]]["confirmed"], initial
        run = tool.Run(bridge, None)
        original = run.list_slots(session)
        refused = tool.Run(bridge, base / "bad-signature").push(
            session, paths["b"], args.key, vm.upload, False, False, 240, tamper="signature")
        assert refused["state"] == "refused" and refused["job"]["exit"]["code"] == 41, refused
        assert run.list_slots(session) == original, refused
        session = push(session, vm, "b", True)
        session = push(session, vm, "c", True)
        confirmed = inspect(session, "c", "three-confirmed")
        assert set(confirmed) == {identities[tag] for tag in "abc"}, confirmed
        assert all(row["confirmed"] for row in confirmed.values()), confirmed
        assert all(not row["pinned"] for row in confirmed.values()), confirmed
        assert confirmed[identities["c"]]["rank"] < confirmed[identities["b"]]["rank"], confirmed
        assert confirmed[identities["b"]]["rank"] < confirmed[identities["a"]]["rank"], confirmed

        pin = tool.Run(bridge, base / "pin-a").pin(session, confirmed[identities["a"]]["slot"])
        assert pin["state"] == "pinned", pin
        session = push(session, vm, "d", False)
        trial = inspect(session, "d", "pinned-old-set-survived")
        for tag in "ac":
            assert trial[identities[tag]]["confirmed"], trial
        assert set(trial) == {identities[tag] for tag in "acd"}, trial
        assert trial[identities["a"]]["pinned"], trial
        assert not trial[identities["d"]]["confirmed"] and trial[identities["d"]]["rank"] == 0, trial
        assert trial[identities["d"]]["slot"] == "root", trial
        before_refusal = run.list_slots(session)
        _, refusal = run.job(session, ["/boot/HWRTXUP.ELF", "--promote", "root"], name="refuse-trial")
        assert refusal["exit"]["code"] != 0, refusal
        assert run.list_slots(session) == before_refusal, refusal

        data = bridge.load_session(session)
        first = tool.Run(bridge, None).restart(session, data, seed, data["guest_boot_id"], 240)
        session = first["session"]
        rolled_back = inspect(session, "c", "unconfirmed-root-fell-back-to-newest")
        assert rolled_back[identities["a"]]["pinned"], rolled_back
        target = rolled_back[identities["a"]]["slot"]
        promoted = tool.Run(bridge, base / "promote-a").promote(session, target, True, 240)
        assert promoted["state"] == "new_boot_verified", promoted
        session = promoted["new_session"]
        chosen = inspect(session, "a", "older-set-promoted")
        assert chosen[identities["a"]]["slot"] == target and chosen[identities["a"]]["pinned"], chosen
        assert chosen[identities["a"]]["rank"] < chosen[identities["c"]]["rank"], chosen
        for payload, row in chosen.items():
            assert rolled_back[payload]["slot"] == row["slot"], (rolled_back, chosen)

        boot = bridge.load_session(session)["guest_boot_id"]
        repeated = tool.Run(bridge, base / "promote-already-running").promote(session, target, True, 240)
        assert repeated["state"] == "already_running", repeated
        assert "new_session" not in repeated, repeated
        assert bridge.doctor(session).get("identity_matches"), repeated
        assert bridge.load_session(session)["guest_boot_id"] == boot
        inspect(session, "a", "already-running-required-no-restart")
    finally:
        vm.close()

    # These reads run against the disposable image after QEMU releases it.
    # The three locations must still contain the exact signed bytes.
    free = fat_free_bytes(stick, extent[0])
    assert free == recordings[-1]["free_bytes"], (free, recordings[-1])
    for payload, row in rolled_back.items():
        names = physical_names(row["slot"])
        expected = {target: sha(by_id[payload] / name) for name, target in names.items()}
        assert fat_files(stick, names.values()) == expected, (payload, names)

    # Damage only the chosen archive's descriptor. Real UEFI must reject the
    # preferred pair and verify the remaining confirmed archive.
    bad = physical_names(target)["SET.BIN"]
    builder.fat_write(f"{stick}@@{extent[0]}", bad, b"broken descriptor\n")
    second_boot = base / "corrupt-preferred-boot"
    second_boot.mkdir()
    vm = Vm(second_boot, stick, other, protected)
    try:
        session = attach(vm, bridge, seed)
        inspect(session, "c", "corrupt-preferred-fell-back-to-second-confirmed")
    finally:
        vm.close()

    unchanged = {key: sha(path) == canary[key] for key, path in protected.items()}
    assert all(unchanged.values()), unchanged
    assert outside_partition(stick, extent) == protected_stick, "sectors outside the ESP changed"
    part = base / "stick-part.img"
    with stick.open("rb") as raw, part.open("xb") as out:
        raw.seek(extent[0])
        length = extent[1]
        while length:
            block = raw.read(min(length, 1048576))
            assert block, "short read of test ESP"
            out.write(block)
            length -= len(block)
    fsck = subprocess.run(["fsck.fat", "-n", str(part)], capture_output=True, text=True)
    (base / "fsck.log").write_text(fsck.stdout + fsck.stderr)
    part.unlink()
    assert fsck.returncode == 0, fsck.stdout + fsck.stderr
    (base / "verdict.json").write_text(json.dumps(
        {"verdict": "pass", "stages": recordings, "unrelated_disks_unchanged": unchanged,
         "outside_esp_unchanged": True, "esp_bytes": extent[1],
         "offline_free_bytes": free,
         "fsck_exit": fsck.returncode}, indent=2) + "\n")
    print("RTX_THREE_SLOTS_QEMU_PASS")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("files", "image", "operator-seed", "key", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    if subprocess.run(["pgrep", "-x", "vmware-vmx"], stdout=subprocess.DEVNULL).returncode == 0:
        parser.error("A VMware guest is active")
    if not args.image.is_file():
        parser.error("--image must be a regular disposable image file")
    if not os.access("/dev/kvm", os.R_OK | os.W_OK):
        parser.error("KVM access is required")
    scenario(args)


if __name__ == "__main__":
    main()
