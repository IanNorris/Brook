#!/usr/bin/env python3
"""Offline signing continuation for the unified Dell release (owner-release.py pattern).

One variant directory holds PLAN.json, release.pub, release.efi and the kit payloads
(KERNEL.ELF, capsule/, files/). This driver boots the disposable rescue guest twice under
KVM over a private qcow2 overlay of the canonical c25d39f1 release chain:
  prepare  --signatures DIR   (DIR/INITRD.sig: detached capsule signature)
  finalize --signatures DIR   (DIR/{INITRD,A,B,RECOVERY}.sig)
It reads detached signatures and public keys only, never a private key.
Run under flock /tmp/brook-qemu.lock.
"""
import argparse
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile

HERE = Path(__file__).resolve().parent
WORKSPACE = Path("/data/Programming/Codex/Brook")
INBOX = WORKSPACE / "build/brook-inbox"
INSTALLER = WORKSPACE / "build/dell-install-remote-debug-intent"
INSTALLER_COMMIT = "dc4469ee0b436ebce78fc9de8b3fb1e86a3bb640"
BASE_TOP = INBOX / "dell-real-desktop-release-c25d39f1-finalize/media/BROOKREL.qcow2"
BASE_RAW = INBOX / "dell-real-desktop-release-c25d39f1/BROOKREL.img"
BASE_CHAIN = (
    (BASE_TOP, "qcow2", "e8c7d09efeb6ec1e203119662d3f133f4070dfff6514326814b91f9a5f4eeeec"),
    (BASE_RAW, "raw", "0afe1660754370a66e83c3aeedfd1c1ee8a1dd9bcbc8ad814272faf027fb82a8"),
)
ELF_CHECK = INBOX / "dell-writable-shadow-0634b44d/input/scripts/update-elf-check"
BASE_FIXTURE_PUBLIC = INBOX / "dell-real-desktop-release-c25d39f1/input/fixture-release.pub"
BASE_RUNNER = INBOX / "dell-real-desktop-overlay.t2r0SJ/prepare-media.py"
# The originally pinned rescue ISO (5185d490...) was garbage-collected from the host store.
# This is a rebuild of nix/dell-installer.nix (generic=true) at dell-generic-release ef971c79;
# it carries the same pinned tool paths and python env zbdai1a2... that the guest scripts use.
ISO = Path("/data/Programming/Brook/dell-smoke/unified-9dec/rescue-iso/result/iso/"
           "nixos-minimal-26.05pre-git-x86_64-linux.iso")
ISO_SHA = "4c12ad2790c2811dbaabaae6e1c2158ec86896e198b890d712c265460910f82b"
MIB = 1024**2


def sha256(path):
    with open(path, "rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def base_runner():
    spec = importlib.util.spec_from_file_location("_private_rescue", BASE_RUNNER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    if sha256(ISO) != ISO_SHA:
        raise ValueError("rescue ISO differs from the rebuilt pin")
    module.ISO = ISO
    return module


def check_chain(top=None):
    expected = list(BASE_CHAIN)
    if top is not None:
        expected.insert(0, (top, "qcow2", None))
    for path, _, digest in expected:
        if digest is not None and sha256(path) != digest:
            raise ValueError(f"backing SHA mismatch: {path}")
    info = json.loads(subprocess.check_output(
        ["qemu-img", "info", "--output=json", "--backing-chain", expected[0][0]]))
    actual = [(Path(item["filename"]).resolve(strict=True), item["format"]) for item in info]
    if actual != [(path, kind) for path, kind, _ in expected]:
        raise ValueError("unexpected backing chain")


def populate(base, variant, phase, phase_directory, signatures):
    source = phase_directory / "input"
    source.mkdir(parents=True)
    shutil.copytree(variant / "kit", source / "kit")
    paths = {"unified-release.py": HERE / "unified-release.py", "run.sh": HERE / "unified-rescue.sh",
             "PLAN.json": variant / "PLAN.json", "release.pub": variant / "release.pub",
             "release.efi": variant / "release.efi", "base-fixture.pub": BASE_FIXTURE_PUBLIC,
             "update-elf-check": ELF_CHECK, "INITRD.sig": signatures / "INITRD.sig"}
    if phase == "finalize":
        paths.update({f"{label}.sig": signatures / f"{label}.sig" for label in ("A", "B", "RECOVERY")})
    for name, path in paths.items():
        base.sha256(path)  # ordinary files only
        shutil.copyfile(path, source / name)
    revision = subprocess.check_output(["git", "-C", INSTALLER, "rev-parse", "HEAD"], text=True).strip()
    if revision != INSTALLER_COMMIT:
        raise ValueError("wrong installer verifier revision")
    archive = subprocess.check_output(["git", "-C", INSTALLER, "archive", INSTALLER_COMMIT,
                                       "scripts", "tools/nix-install"])
    with tarfile.open(fileobj=io.BytesIO(archive)) as snapshot:
        snapshot.extractall(source, filter="data")
    (source / "PHASE").write_text(phase + "\n")
    base.create_ext2(phase_directory / "in.ext2", "BROOKIN", 64 * MIB, source)


def run(args):
    with os.fdopen(os.open("/dev/kvm", os.O_RDWR), "rb"):
        pass
    base = base_runner()
    variant = args.variant.resolve(strict=True)
    output = variant / "media"
    base.require_resources(variant, free_gib=6)
    check_chain()
    top = output / "BROOKREL.qcow2"
    exchange = output / "exchange.ext2"
    phase = output / args.phase
    if args.phase == "prepare":
        output.mkdir(mode=0o700)
        subprocess.run(["qemu-img", "create", "-f", "qcow2", "-F", "qcow2", "-b", BASE_TOP, top], check=True)
        base.create_ext2(exchange, "BROOKSIG", 256 * MIB)
    elif not (output / "pair-messages/INSTALL.INV").is_file() or (output / "RELEASE-MEDIA.json").exists():
        raise ValueError("expected an unpublished prepared release with an exchange receipt")
    check_chain(top)
    populate(base, variant, args.phase, phase, args.signatures.resolve(strict=True))
    original = base.guest_command

    def command(*a, **k):
        argv = original(*a, **k)
        argv[argv.index("-accel") + 1] = "kvm"
        argv[argv.index("-cpu") + 1] = "host"
        argv.extend(("-drive", f"if=none,id=exchange,format=raw,file={exchange}",
                     "-device", "virtio-blk-pci,drive=exchange,serial=BROOKSIG-QA"))
        return argv

    base.guest_command = command
    base.boot(phase, output, timeout=2400, output_format="qcow2", include_source=False)
    if b"BROOK_PRODUCTION_FSCK_PASS" not in (phase / "serial.log").read_bytes():
        raise ValueError("stopped release filesystem check did not pass")
    check_chain(top)

    def extract(remote, local):
        if local.exists():
            raise FileExistsError(local)
        subprocess.run(["debugfs", "-R", f"dump /pairs/{remote} {local}", exchange], check=True)
        if not local.is_file() or not local.stat().st_size:
            raise ValueError(f"missing guest exchange output: {remote}")

    if args.phase == "prepare":
        messages = output / "pair-messages"
        messages.mkdir(mode=0o700)
        for name in ("INSTALL.INV", *(f"{label}.{suffix}" for label in ("A", "B", "RECOVERY")
                                     for suffix in ("header", "signing-message"))):
            extract(name, messages / name)
        print(f"Sign the three detached messages in {messages}")
        return
    receipt = output / "verified-tree.json"
    extract("verified-tree.json", receipt)
    proof = json.loads(receipt.read_bytes())
    if proof["inventory_sha256"] != sha256(output / "pair-messages/INSTALL.INV"):
        raise ValueError("guest verified a different inventory than the one signed")
    chain = [(top, "qcow2", sha256(top)), *BASE_CHAIN]
    proof.update(media=str(top), layers=[{"path": str(p), "format": k, "sha256": s} for p, k, s in chain])
    with (output / "RELEASE-MEDIA.json").open("x") as stream:
        json.dump(proof, stream, indent=2, sort_keys=True)
        stream.write("\n")
    print(top)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("phase", choices=("prepare", "finalize"))
    parser.add_argument("--variant", type=Path, required=True)
    parser.add_argument("--signatures", type=Path, required=True,
                        help="directory of raw detached signatures, never a private key")
    run(parser.parse_args())


if __name__ == "__main__":
    main()
