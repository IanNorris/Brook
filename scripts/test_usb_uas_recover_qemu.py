#!/usr/bin/env python3
"""Boot the QEMU UAS fixture under a sustained multi-GB write plus concurrent
verifying reads, optionally with injected incomplete UAS flights, and check
recovery, byte-exact data, and every byte outside the system partition."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import time
import uuid

import test_usb_system_fsck_qemu as store_fixture
import test_usb_system_qemu as usb
from build_rtx_smoke_files import fat_write, loader_config, stick_set

ROOT = Path(__file__).resolve().parents[1]
MIB = 1 << 20
KNOWN_FAULTS = ("submit", "command-iu", "timeout", "status-completion", "status-iu", "data-completion",
                "data-with-good-status", "event-queue", "retire", "gone", "injected-unsent", "injected-lost")


def run(*args, **kwargs):
    return subprocess.run([str(a) for a in args], check=True, **kwargs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--build", type=Path, default=ROOT / "build/release")
    parser.add_argument("--accel", choices=("kvm", "tcg"), default="kvm")
    parser.add_argument("--memory-mib", type=int, default=2048)
    parser.add_argument("--assets-mib", type=int, default=1024)
    parser.add_argument("--capture-mib", type=int, default=3072)
    parser.add_argument("--fault-period", type=int, default=0,
                        help="inject an incomplete UAS flight every N flights (0: none)")
    parser.add_argument("--min-recoveries", type=int, default=0)
    parser.add_argument("--timeout", type=int, default=1800)
    parser.add_argument("--keep-disks", action="store_true")
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True)
    probe = out / "probe"
    run("python3", ROOT / "scripts/make_uefi_probe.py", "--build", args.build, "--driver", "xhci",
        "--output", probe, "--display-width", "800", "--display-height", "600",
        env=dict(os.environ, BROOK_INITRD_KIB="8192"))
    files = probe / "payload"
    binary = out / "UASLOAD.ELF"
    run(os.environ["MUSL_CC"], "-static", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
        ROOT / "scripts/workloads/uas_recover_load.c", "-o", binary)
    initrd = files / "INITRD.IMG"
    fat_write(initrd, "BOOT/UASLOAD.ELF", binary.read_bytes())
    fat_write(initrd, "ETC/volatile-desktop", b"1\n")
    mount = "/data/home"
    fat_write(initrd, "BOOT/INIT.RC",
              f"set wm\nset vfb none\nkconsole\nrun --console --uid 0 /boot/UASLOAD.ELF {mount} "
              f"{args.assets_mib} {args.capture_mib}\n".encode())

    store_bytes = ((args.assets_mib + args.capture_mib) * MIB * 3 // 2 + 512 * MIB) // (64 * MIB) * (64 * MIB)
    usb.STORE_BYTES = store_bytes
    usb.STORE_SECTORS = usb.STORE_BYTES // usb.SECTOR
    usb.BACKUP_FIRST = usb.STORE_FIRST + usb.STORE_SECTORS
    fs_uuid = uuid.uuid4()
    part_uuid = uuid.uuid4()
    usb.PREBUILT = f"BRKUSB1\n{part_uuid.bytes_le.hex()}\n{usb.STORE_FIRST},{usb.STORE_SECTORS}\n{fs_uuid.hex}\n"
    run("mmd", "-i", initrd, "::NIX", "::DATA")
    fat_write(initrd, "ETC/usb-system", usb.PREBUILT.encode())
    (files / "BROOK.CFG").write_bytes(loader_config(800, 600))
    fat_write(initrd, "ETC/usb-uas", b"1\n")
    fat_write(initrd, "ETC/usb-uas-fixture", b"1\n")
    if args.fault_period:
        fat_write(initrd, "ETC/usb-uas-fault-test", f"{args.fault_period}\n".encode())
    (files / "SET.BIN").write_bytes(stick_set((files / "KERNEL/BROOK.ELF").read_bytes(),
                                            initrd.read_bytes(), "usb-uas-recover-fixture"))
    (files / "manifest.json").write_text("{}\n")
    args.files, args.store, args.output = files, None, out
    system, fallback, store = store_fixture.make_disks(args, out)
    disk = out / "store.raw"
    disposable = [system, fallback, store, disk, out / "system.esp", out / "fallback.esp"]
    protected = usb.digest_outside_system(system), usb.sha(fallback)
    firmware = usb.uas_boot_carrier(out, system, fallback)
    disposable.append(firmware)

    variables = out / "vars.fd"
    shutil.copyfile(os.environ["OVMF_VARS"], variables)
    serial = out / "serial.log"
    command = ["qemu-system-x86_64", "-machine", "q35", "-accel", args.accel,
               "-cpu", "host" if args.accel == "kvm" else "max", "-smp", "4", "-m", str(args.memory_mib),
               "-nodefaults", "-display", "none", "-nic", "none", "-no-reboot",
               "-drive", f'if=pflash,format=raw,readonly=on,file={os.environ["OVMF_CODE"]}',
               "-drive", f"if=pflash,format=raw,file={variables}", "-device", "VGA",
               "-device", "qemu-xhci,id=usb", "-serial", f"file:{serial}",
               "-drive", f"if=none,id=boot,format=raw,readonly=on,file={firmware}",
               "-device", "virtio-blk-pci,drive=boot,bootindex=1",
               "-drive", f"if=none,id=data,format=raw,cache=none,file={system}",
               "-device", "usb-uas,id=target,bus=usb.0,port=2",
               "-device", "scsi-hd,bus=target.0,drive=data"]
    started = time.monotonic()
    try:
        with (out / "qemu.log").open("wb") as log:
            vm = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)
            try:
                deadline = time.monotonic() + args.timeout
                lines = ""
                while vm.poll() is None and time.monotonic() < deadline:
                    lines = serial.read_text(errors="replace") if serial.exists() else ""
                    if "UAS_LOAD_FAIL" in lines or "transport quarantined" in lines:
                        raise RuntimeError(f"guest load failed, see {serial}")
                    if "UAS_LOAD_DONE" in lines:
                        break
                    time.sleep(.5)
                else:
                    raise RuntimeError(f"guest load did not finish, see {serial}")
            finally:
                if vm.poll() is None:
                    vm.kill()
                vm.wait()
        elapsed = time.monotonic() - started
        assert "USB_SYSTEM_READY" in lines and "xhci: UAS ready" in lines
        # The serial console drops lines under this much logging, so count
        # with the kernel's own running total, not with matched lines.
        recovered = re.findall(r"xhci: UAS flight recovered via (\S+)", lines)
        faults = re.findall(r"xhci: UAS flight incomplete fault=(\S+)", lines)
        totals = [int(n) for n in re.findall(r"UAS flight recovered via \S+ .*? recovered=(\d+)", lines)]
        recovered_total = max(totals, default=0)
        if args.fault_period:
            assert f"fault injection every {args.fault_period} flights" in lines
        assert "UAS recovery refused" not in lines and "UAS replay failed" not in lines
        assert recovered_total >= args.min_recoveries, recovered_total
        assert "USB system write window closed" not in lines
        assert (usb.digest_outside_system(system), usb.sha(fallback)) == protected, "outside p2 changed"
        store_fixture.extract_store(system, usb.STORE_FIRST * usb.SECTOR, usb.STORE_BYTES, disk)
        with (out / "e2fsck.log").open("wb") as log:
            run("e2fsck", "-fn", disk, stdout=log, stderr=subprocess.STDOUT)
        verified = {}
        for name, mib in (("assets", args.assets_mib), ("capture", args.capture_mib)):
            cat = subprocess.Popen(["debugfs", "-R", f"cat /home/brook/{name}.bin", disk],
                                   stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            check = subprocess.run([binary, "--verify", name, str(mib * MIB)], stdin=cat.stdout,
                                   capture_output=True, text=True)
            cat.stdout.close()
            cat.wait()
            assert check.returncode == 0 and "VERIFY_OK" in check.stdout, check.stdout
            verified[name] = check.stdout.strip()
        done = lines.split("UAS_LOAD_DONE ", 1)[1].split("\n", 1)[0]
        stats = {}
        for prefix in ("UAS_LOAD_DISKSTATS_ASSETS", "UAS_LOAD_DISKSTATS_END"):
            rows = [line.split(prefix + " ", 1)[1].split() for line in lines.splitlines() if prefix + " " in line]
            stats[prefix] = rows
        verdict = {"fault_period": args.fault_period, "recoveries": recovered_total,
                   "recovery_lines_seen": len(recovered), "fault_lines_seen": len(faults),
                   "recovery_actions": sorted({a for a in recovered if a in ("bot", "uas-reset")}),
                   "fault_lines": {f: faults.count(f) for f in set(faults) if f in KNOWN_FAULTS},
                   "load": done, "verified": verified, "e2fsck": "clean", "outside_p2_unchanged": True,
                   "diskstats": stats, "elapsed_s": round(elapsed, 1),
                   "kernel_sha256": usb.sha(files / "KERNEL/BROOK.ELF"),
                   "xhci_mod_sha256": usb.sha(args.build / "kernel/drivers/xhci.mod")}
        (out / "verdict.json").write_text(json.dumps(verdict, indent=2) + "\n")
        print(json.dumps(verdict, indent=2))
    finally:
        if not args.keep_disks:
            for path in disposable:
                path.unlink(missing_ok=True)


if __name__ == "__main__":
    main()
