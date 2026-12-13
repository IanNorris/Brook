#!/usr/bin/env python3
"""Disposable QEMU proof of reseal options B and C (13 Dec).

Same Lexar-shaped disk, OVMF + swtpm and BRKVOL QEMU script kernel as
qemu_lexar_p4_proof.py (whose helpers this imports). The signed ENCBOOT
proof rides in each set's BROOK.CFG (option B: no ENCBOOT.BIN, no compiled
proof), and loaders are set-independent builds. Stages, one QEMU at a time:

  format    loader L1: format P4 (recovery key), write a file
            (QEMU is powered off without a shutdown sync, so later boots
            mount the ext2 read-only as not clean; the proof only reads)
  recover   L1: no TPM slot yet: prompt, recovery key, loader enrolls TPM-only
  kernel    (1) kernel-only update: new kernel/INITRD pair, same L1: TPM, no prompt
  preseal   L1 boots by TPM; L2 staged as EFI/BOOT/B<sha>.EFI; the kernel's
            promotion pre-seal reads both loaders from the ESP and seals a
            TPM-only slot to the predicted PCR 4. The host then promotes as
            rtx_loader_promotion does (backup B<sha L1>.EFI, L2 as default):
            the script kernel runs before any process exists, so it cannot
            open the private ESP write window the production ioctl uses
  loader    (2) L2 boots: TPM, no prompt; measured PCR 4 equals the
            prediction; stale L1 slot pruned (confirmed root boot)
  fallback  (3) root set invalid, PREV set (previous pair, its own CFG proof)
            boots under L2: TPM, no prompt
  tampered  (4) one byte of L2 changed, written as BOOTX64.EFI without the
            promotion path: TPM refuses, the recovery prompt appears (the key
            is not entered, so no reseal happens)
  restored  L2 back: TPM, no prompt

The host computes each loader's Authenticode SHA-256 independently (Python)
and checks it against the firmware's boot-application digest the kernel
reports, and the pre-seal's predicted PCR 4 against the next boot's PCR 4.
"""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import time
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent))
import qemu_lexar_p4_proof as lexar  # noqa: E402
from qemu_lexar_p4_proof import (MIB, PARTS, SECTOR, P4_OFFSET, PROMPT, DONE, NO_BOOT, FirmwareNoBoot,  # noqa: E402
                                 Qmp, base_initrd,
                                 boot, crc_appended, fat_write, make_signer, prepare_disk, run, sha_bytes,
                                 snapshot, stop, until)

STAGES = ("format", "recover", "kernel", "preseal", "loader", "fallback", "tampered", "restored")
CFG = (b"TARGET=KERNEL\\BROOK.ELF\nDEBUG_TEXT=1\nLOG_MEMORY=0\nUPDATE_SLOTS=0\nRECOVERY_MENU=0\n"
       b"STICK_SETS=1\n")


def authenticode(data):
    """Independent Authenticode SHA-256 (PE/COFF spec, as EDK2 measures it)."""
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    assert data[:2] == b"MZ" and data[pe:pe + 4] == b"PE\0\0"
    sections, optional_bytes = struct.unpack_from("<H", data, pe + 6)[0], struct.unpack_from("<H", data, pe + 20)[0]
    opt = pe + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    count_at, dirs = (opt + 92, opt + 96) if magic == 0x10B else (opt + 108, opt + 112)
    checksum = opt + 64
    headers = struct.unpack_from("<I", data, opt + 60)[0]
    count = struct.unpack_from("<I", data, count_at)[0]
    cert_dir = dirs + 32
    cert_size = struct.unpack_from("<I", data, cert_dir + 4)[0] if count > 4 else 0
    h = hashlib.sha256()
    h.update(data[:checksum])
    if count > 4:
        h.update(data[checksum + 4:cert_dir])
        h.update(data[cert_dir + 8:headers])
    else:
        h.update(data[checksum + 4:headers])
    table = opt + optional_bytes
    rows = []
    for i in range(sections):
        raw, pointer = struct.unpack_from("<II", data, table + 40 * i + 16)
        rows.append((pointer, i, raw))
    hashed = headers
    for pointer, _, raw in sorted(rows):
        if raw:
            h.update(data[pointer:pointer + raw])
            hashed += raw
    if len(data) > hashed:
        h.update(data[hashed:len(data) - cert_size])
    return h.hexdigest()


def pcr_extend(pcr, digest):
    return hashlib.sha256(pcr + digest).digest()


def boot_prompt_only(args, state, raw, stage_dir):
    """Boot until the credential prompt appears, then power off (no key)."""
    serial = stage_dir / "serial.log"
    vars_image = stage_dir / "OVMF_VARS.fd"
    shutil.copyfile(args.ovmf_vars, vars_image)
    import tempfile
    guest = tpm = monitor = None
    with tempfile.TemporaryDirectory(prefix="brkvol-reseal-") as temp:
        temp = Path(temp)
        qmp_path, tpm_path = temp / "qmp", temp / "tpm"
        try:
            tpm = subprocess.Popen([str(args.swtpm), "socket", "--tpm2", "--tpmstate", f"dir={state['tpm_state']}",
                                    "--ctrl", f"type=unixio,path={tpm_path}", "--flags", "not-need-init",
                                    "--log", f"file={stage_dir / 'swtpm.log'},level=1"])
            until(tpm, time.monotonic() + 10, tpm_path.exists, "swtpm socket")
            time.sleep(1)  # let swtpm finish loading its state before firmware probes it
            qemu = [args.qemu, "-machine", "q35", "-accel", "kvm" if args.kvm else "tcg", "-cpu",
                    "host" if args.kvm else "max", "-smp", "2", "-m", "2048",
                    "-nodefaults", "-no-reboot", "-display", "none", "-net", "none", "-monitor", "none",
                    "-serial", f"file:{serial}", "-qmp", f"unix:{qmp_path},server=on,wait=off",
                    "-drive", f"if=pflash,format=raw,readonly=on,file={args.ovmf_code}",
                    "-drive", f"if=pflash,format=raw,file={vars_image}",
                    "-device", "VGA", "-device", "qemu-xhci,id=usb",
                    "-drive", f"if=none,format=raw,id=media,file={raw},cache=writeback,discard=unmap",
                    "-device", "usb-storage,bus=usb.0,port=2,drive=media,bootindex=1",
                    "-device", "usb-kbd,bus=usb.0,port=3",
                    "-chardev", f"socket,id=chrtpm,path={tpm_path}", "-tpmdev",
                    "emulator,id=tpm0,chardev=chrtpm", "-device", "tpm-crb,tpmdev=tpm0"]
            with (stage_dir / "qemu.log").open("wb") as stdout:
                guest = subprocess.Popen(qemu, stdout=stdout, stderr=subprocess.STDOUT)
            deadline = time.monotonic() + args.timeout
            until(guest, deadline, qmp_path.exists, "QMP socket")
            monitor = Qmp(qmp_path)
            log = lambda: serial.read_bytes() if serial.exists() else b""
            until(guest, deadline, lambda: PROMPT in log() or DONE in log() or NO_BOOT in log(), "credential prompt")
            if NO_BOOT in log() and PROMPT not in log():
                raise FirmwareNoBoot("firmware found no bootable device")
        finally:
            if monitor:
                try:
                    monitor.call("quit")
                except (OSError, RuntimeError, ValueError):
                    pass
                monitor.close()
            if guest:
                try:
                    guest.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    stop(guest)
            stop(tpm)
    text = serial.read_bytes().decode("utf-8", "replace")
    return {"prompted": PROMPT.decode() in text, "script_ran": DONE.decode() in text,
            "loader": [line.strip() for line in text.splitlines() if "Brook boot encryption" in line]}


def esp(raw):
    return f"{raw}@@{PARTS[1][1] * SECTOR}"


def esp_read(raw, name):
    return subprocess.check_output(["mtype", "-i", esp(raw), "::/" + name])


def esp_exists(raw, name):
    return subprocess.run(["mdir", "-b", "-i", esp(raw), "::/" + name], stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL).returncode == 0


def pair_files(state, stage_dir, script):
    """A kernel/INITRD pair with its signed proof line in BROOK.CFG."""
    initrd = stage_dir / "INITRD.IMG"
    shutil.copyfile(state["initrd"], initrd)
    fat_write(initrd, "ETC/brkvol-script", script.encode())
    initrd_bytes = initrd.read_bytes()
    kernel_bytes = state["kernel"].read_bytes()
    prefix_path = stage_dir / "encboot.prefix"
    run(sys.executable, state["src"] / "scripts/boot_encryption_signing_bytes.py",
        state["kernel"], initrd, state["floor"], prefix_path)
    prefix = prefix_path.read_bytes()
    proof = prefix + state["sign"](prefix)
    assert len(proof) == 156
    cfg = CFG + b"ENCBOOT=" + proof.hex().encode() + b"\n"
    record = struct.pack("<8sQQ", b"BRKSET01", len(kernel_bytes), len(initrd_bytes))
    record += hashlib.sha256(kernel_bytes).digest() + hashlib.sha256(initrd_bytes).digest()
    setbin = crc_appended(record + b"brkvol-reseal-fixture".ljust(48, b"\0"))
    return {"kernel": kernel_bytes, "initrd": initrd_bytes, "cfg": cfg, "set": setbin,
            "initrd_sha256": sha_bytes(initrd_bytes), "proof_sha256": sha_bytes(proof)}


def install_root(raw, pair, loader=None):
    if loader is not None:
        fat_write(esp(raw), "EFI/BOOT/BOOTX64.EFI", loader)
    fat_write(esp(raw), "KERNEL/BROOK.ELF", pair["kernel"])
    fat_write(esp(raw), "INITRD.IMG", pair["initrd"])
    fat_write(esp(raw), "BROOK.CFG", pair["cfg"])
    fat_write(esp(raw), "SET.BIN", pair["set"])
    if esp_exists(raw, "ENCBOOT.BIN"):
        run("mdel", "-i", esp(raw), "::/ENCBOOT.BIN")


def install_prev(raw, pair):
    if not esp_exists(raw, "PREV"):
        run("mmd", "-i", esp(raw), "::/PREV")
    fat_write(esp(raw), "PREV/BROOK.ELF", pair["kernel"])
    fat_write(esp(raw), "PREV/INITRD.IMG", pair["initrd"])
    fat_write(esp(raw), "PREV/BROOK.CFG", pair["cfg"])
    fat_write(esp(raw), "PREV/SET.BIN", pair["set"])


def script(*lines):
    return "\n".join(lines) + "\n"


def cryptvol_lines(events):
    return [item["cryptvol"] for item in events.get("script", []) if "cryptvol" in item]


def context(events):
    for line in events.get("kernel", []):
        if "tpm context" in line:
            fields = dict(part.split("=", 1) for part in line.split() if "=" in part)
            return fields
    return {}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for arg in ("src", "kernel", "xhci", "lbuild", "ovmf-code", "ovmf-vars", "swtpm", "mkntfs", "output"):
        p.add_argument("--" + arg, required=True, type=lambda value: Path(value).absolute())
    p.add_argument("--qemu", default="qemu-system-x86_64")
    p.add_argument("--kvm", action="store_true")
    p.add_argument("--timeout", type=int, default=900)
    p.add_argument("--stage", action="append", choices=STAGES)
    args = p.parse_args()
    out = args.output
    out.mkdir(mode=0o700, exist_ok=True)
    state_file, verdict_file = out / "state.json", out / "verdict.json"
    verdict = json.loads(verdict_file.read_text()) if verdict_file.exists() else {}
    if not state_file.exists():
        raw, sentinels = prepare_disk(args, out)
        (out / "signer.seed").write_bytes(os.urandom(32))
        state_file.write_text(json.dumps({"volume_uuid": str(uuid.uuid4()), "sentinels": sentinels}, indent=2) + "\n")
        verdict["before"] = snapshot(raw)
        verdict_file.write_text(json.dumps(verdict, indent=2) + "\n")
    persisted = json.loads(state_file.read_text())
    raw = out / "lexar.raw"
    volume_uuid = uuid.UUID(persisted["volume_uuid"])
    public, sign = make_signer(args.src, out, (out / "signer.seed").read_bytes())
    floor = 5
    descriptor = (lexar.DISK_GUID.bytes_le + PARTS[4][4].bytes_le + volume_uuid.bytes_le +
                  struct.pack("<IQQ", 4, PARTS[4][1], PARTS[4][2]))
    loaders = {}
    with open("/tmp/brook-build.lock", "a") as build_lock:
        fcntl.flock(build_lock, fcntl.LOCK_EX)
        for name, extra in (("L1", []),
                            # L2: same authority, key, floor and descriptor; a different
                            # build (adds an unused compressed-payload key).
                            ("L2", ["-DBROOK_BOOT_COMPRESSION_KEY=" + "5a" * 32])):
            directory = out / ("loader-" + name)
            if not (directory / "BOOTX64.efi").exists():
                run(args.lbuild, directory, public.hex(), floor, descriptor.hex(), *extra, stdout=subprocess.DEVNULL)
            loaders[name] = (directory / "BOOTX64.efi").read_bytes()
    assert loaders["L1"] != loaders["L2"]
    tampered = bytearray(loaders["L2"])
    marker = tampered.find("Brook boot encryption: locked".encode("utf-16-le"))
    assert marker > 0
    tampered[marker] = ord("b")  # "brook boot encryption: locked"; same length, still runs
    loaders["tampered"] = bytes(tampered)
    hashes = {name: {"sha256": sha_bytes(data), "authenticode": authenticode(data)} for name, data in loaders.items()}
    tpm_state = out / "swtpm-state"
    tpm_state.mkdir(exist_ok=True)
    state = {"src": args.src, "kernel": args.kernel, "sign": sign, "tpm_state": tpm_state,
             "initrd": out / "initrd-base.img", "recovery": persisted.get("recovery"), "floor": floor}
    if not state["initrd"].exists():
        base_initrd(args, out)
        # Boot-stick module on (promotion path) for every stage.
        fat_write(state["initrd"], "ETC/boot-stick-update", b"1\n")
    verdict["inputs"] = {"kernel_sha256": sha_bytes(args.kernel.read_bytes()), "loaders": hashes,
                         "descriptor_hex": descriptor.hex(), "test_signer_public_key": public.hex(),
                         "volume_uuid": str(volume_uuid)}
    g4 = str(PARTS[4][4])
    first4, n4 = PARTS[4][1], PARTS[4][2]
    l2_staged = "EFI/BOOT/B" + hashes["L2"]["sha256"].upper() + ".EFI"
    plans = {
        "format": dict(loader="L1", script=script(
            "tpm", f"brkvol format 4 {g4} {first4} {n4} {volume_uuid}",
            "write /mnt/crypt/first.bin 16 1", "read /mnt/crypt/first.bin", "unmount", "tpm"),
            recovery=False, prompt=False),
        "recover": dict(loader="L1", script=script("tpm", "read /mnt/crypt/first.bin", "cryptvol", "unmount", "tpm"),
                        recovery=True, prompt=True),
        "kernel": dict(loader="L1", script=script(
            "tpm", "# kernel-only update: a new INITRD (and so a new pair) under the same loader",
            "read /mnt/crypt/first.bin", "cryptvol", "unmount", "tpm"),
            recovery=False, prompt=False),
        "preseal": dict(loader="L1", stage_loader="L2", script=script(
            "tpm", "read /mnt/crypt/first.bin", "cryptvol",
            f"preseal {hashes['L2']['sha256']}", "cryptvol", "unmount", "tpm"),
            recovery=False, prompt=False, promote="L2"),
        "loader": dict(loader=None, script=script(
            "tpm", "read /mnt/crypt/first.bin", "cryptvol", "unmount", "tpm"), recovery=False, prompt=False),
        "fallback": dict(loader=None, fallback=True, script=script(
            "tpm", "read /mnt/crypt/first.bin", "cryptvol", "unmount", "tpm"), recovery=False, prompt=False),
        "tampered": dict(loader="tampered", script=script("tpm", "cryptvol", "unmount", "tpm"),
                         recovery=False, prompt=True, prompt_only=True),
        "restored": dict(loader="L2", script=script(
            "tpm", "read /mnt/crypt/first.bin", "cryptvol", "unmount", "tpm"), recovery=False, prompt=False),
    }
    with open("/tmp/brook-qemu.lock", "a") as lock:
        for stage in args.stage or STAGES:
            plan = plans[stage]
            stage_dir = out / stage
            if stage_dir.exists():
                shutil.rmtree(stage_dir)
            stage_dir.mkdir()
            fcntl.flock(lock, fcntl.LOCK_EX)
            try:
                pair = pair_files(state, stage_dir, plan["script"])
                staged = {"initrd_sha256": pair["initrd_sha256"], "proof_sha256": pair["proof_sha256"],
                          "proof_in": "BROOK.CFG"}
                if plan.get("fallback"):
                    # The previous (confirmed) pair goes to PREV/ with its own CFG
                    # proof; the root SET.BIN is made invalid (CRC).
                    install_prev(raw, pair)
                    install_root(raw, pair)
                    bad = bytearray(pair["set"])
                    bad[-1] ^= 0xFF
                    fat_write(esp(raw), "SET.BIN", bytes(bad))
                    staged["root_set"] = "invalid (CRC)"
                else:
                    install_root(raw, pair, loaders[plan["loader"]] if plan["loader"] else None)
                if plan.get("stage_loader"):
                    fat_write(esp(raw), l2_staged, loaders[plan["stage_loader"]])
                    staged["staged_loader"] = l2_staged
                staged["boot_loader_sha256"] = sha_bytes(esp_read(raw, "EFI/BOOT/BOOTX64.EFI"))
                before = snapshot(raw)
                if plan["recovery"] and not state.get("recovery"):
                    raise RuntimeError("no recovery key captured from the format stage")
                for attempt in range(3):
                    try:
                        if plan.get("prompt_only"):
                            events = boot_prompt_only(args, state, raw, stage_dir)
                        else:
                            events = boot(args, state, raw, stage_dir,
                                          recovery=state["recovery"] if plan["recovery"] else None,
                                          expect_prompt=plan["prompt"])
                        text = (stage_dir / "serial.log").read_bytes()
                        if b"boot authority failed (step 2," in text and attempt < 2:
                            # OVMF reported no usable TCG2 protocol: the loader sent
                            # nothing to the TPM and the volume stayed locked. Count it
                            # (evidence) and boot again.
                            shutil.copyfile(stage_dir / "serial.log", stage_dir / f"serial-tcg2-absent-{attempt}.log")
                            staged["tcg2_absent_retries"] = staged.get("tcg2_absent_retries", 0) + 1
                            continue
                        break
                    except FirmwareNoBoot:
                        # Never reached the loader: nothing on disk or in the TPM changed.
                        staged.setdefault("firmware_no_boot_retries", 0)
                        staged["firmware_no_boot_retries"] += 1
                        if attempt == 2:
                            raise
                if plan.get("prompt_only") and (not events["prompted"] or events["script_ran"]):
                    raise RuntimeError(f"tampered loader: expected the recovery prompt, got {events}")
                if plan.get("promote"):
                    current = esp_read(raw, "EFI/BOOT/BOOTX64.EFI")
                    fat_write(esp(raw), "EFI/BOOT/B" + sha_bytes(current).upper() + ".EFI", current)
                    fat_write(esp(raw), "EFI/BOOT/BOOTX64.EFI", loaders[plan["promote"]])
                    run("mdel", "-i", esp(raw), "::/" + l2_staged)
                    staged["host_promoted"] = plan["promote"]
                after = snapshot(raw)
                result = {"staged": staged, "events": events, "cryptvol": cryptvol_lines(events),
                          "context": context(events),
                          "boot_loader_after_sha256": sha_bytes(esp_read(raw, "EFI/BOOT/BOOTX64.EFI")),
                          "p2_unchanged": before["p2"] == after["p2"], "p3_unchanged": before["p3"] == after["p3"],
                          "outside_unchanged": before["outside_partitions_sha256"] == after["outside_partitions_sha256"]}
            except (OSError, RuntimeError, subprocess.SubprocessError, AssertionError) as error:
                result = {"error": str(error)}
                print(f"{stage}: {error}", file=sys.stderr, flush=True)
            finally:
                fcntl.flock(lock, fcntl.LOCK_UN)
            if state.get("recovery") and not persisted.get("recovery"):
                (out / "recovery-key.txt").write_text(state["recovery"] + "\n")
                persisted["recovery"] = state["recovery"]
                state_file.write_text(json.dumps(persisted, indent=2) + "\n")
            verdict[stage] = result
            verdict_file.write_text(json.dumps(verdict, indent=2) + "\n")
            if "error" in result:
                return 1
    verdict["checks"] = checks(verdict, hashes)
    verdict["after"] = snapshot(raw)
    verdict["host_tpm"] = lexar.host_lockout(args, state, out)
    verdict_file.write_text(json.dumps(verdict, indent=2) + "\n")
    print(json.dumps(verdict["checks"], indent=2))
    return 0 if all(v is True for v in verdict["checks"].values()) else 2


def checks(verdict, hashes):
    def ctx(stage):
        return verdict.get(stage, {}).get("context", {})

    def loader_lines(stage):
        return " ".join(verdict.get(stage, {}).get("events", {}).get("loader", []))

    def cryptvol(stage, prefix):
        return [line for line in verdict.get(stage, {}).get("cryptvol", []) if line.startswith(prefix)]

    preseal = (cryptvol("preseal", "tpm pre-seal") or [""])[-1]  # after the preseal command
    predicted = preseal.split("pcr4=")[-1].split()[0] if "pcr4=" in preseal else None
    c = {}
    c["authenticode_L1_matches_firmware"] = ctx("kernel").get("app") == hashes["L1"]["authenticode"]
    c["authenticode_L2_matches_firmware"] = ctx("loader").get("app") == hashes["L2"]["authenticode"]
    c["recover_prompted"] = verdict.get("recover", {}).get("events", {}).get("prompted") is True
    c["1_kernel_update_tpm_no_prompt"] = (verdict.get("kernel", {}).get("events", {}).get("prompted") is False and
                                          "unlocked by TPM" in loader_lines("kernel"))
    c["preseal_ok"] = preseal.startswith("tpm pre-seal ok")
    c["promoted_L2"] = verdict.get("preseal", {}).get("boot_loader_after_sha256") == hashes["L2"]["sha256"]
    c["2_loader_update_tpm_no_prompt"] = (verdict.get("loader", {}).get("events", {}).get("prompted") is False and
                                          "unlocked by TPM" in loader_lines("loader"))
    c["prediction_equals_measured_pcr4"] = predicted is not None and ctx("loader").get("pcr4") == predicted
    c["stale_slot_pruned"] = any("removed=1" in line for line in cryptvol("loader", "tpm prune"))
    c["3_fallback_tpm_no_prompt"] = (verdict.get("fallback", {}).get("events", {}).get("prompted") is False and
                                     "unlocked by TPM" in loader_lines("fallback"))
    c["fallback_prune_deferred"] = any("deferred" in line for line in cryptvol("fallback", "tpm prune"))
    c["4_tampered_prompts"] = verdict.get("tampered", {}).get("events", {}).get("prompted") is True
    c["restored_tpm_no_prompt"] = (verdict.get("restored", {}).get("events", {}).get("prompted") is False and
                                   "unlocked by TPM" in loader_lines("restored"))
    c["p2_p3_outside_unchanged"] = all(verdict.get(s, {}).get(k, True) for s in STAGES
                                       for k in ("p2_unchanged", "p3_unchanged", "outside_unchanged"))
    return c


if __name__ == "__main__":
    raise SystemExit(main())
