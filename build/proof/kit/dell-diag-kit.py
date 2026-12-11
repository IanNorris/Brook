#!/usr/bin/env python3
"""Two-phase owner signing kit for the Dell input diagnostic arms (slot B one-shot trial).

Each arm (normal, skip) gets one signed LZ4HC INITRD capsule and one normal-role BRKPAIR1
manifest for BROOK/SLOTS/B. The manifest binds the arm kernel, the signed capsule and the
SHA-256 of the installed BROOK/INSTALL.INV (production 13c8efe2: f5a5f869...). Slot A,
Recovery, the EFI and the installed root are not changed. This script never reads a private
key: it writes signing messages and checks detached 64-byte Ed25519 signatures against the
pinned public key.

  messages SET KIT [--inventory-sha256 HEX] [--arm NAME=PROFILE ...]   capsule messages (phase 1)
  pairs    KIT --public-key PUB --signatures DIR    check capsule sigs, write pair messages (phase 2)
  finalize KIT --public-key PUB --signatures DIR    check pair sigs, write PAIR.SIG + MEDIA.json
  verify-slot KIT ARM SLOT_DIR INSTALL_INV --public-key PUB   check a staged slot B copy

Signature files: DIR/<arm>-INITRD.sig (phase 1) and DIR/<arm>-B.sig (phase 2).
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import sys

HERE = Path(__file__).resolve().parent
BUILDER = Path(os.environ.get("BROOK_DIAG_BUILDER",
                              HERE.parents[2].parent / "dell-aux-diagnostics-builder-10dec")) / "scripts"
sys.path.insert(0, str(BUILDER))
import boot_compression as compression  # noqa: E402
import signed_boot_pair as pair  # noqa: E402
from build_dell_generic_initrd import DIAGNOSTIC_PROFILE, XHCI_SKIP_PROFILE, verify_initrd  # noqa: E402
from nacl.signing import VerifyKey  # noqa: E402

PRODUCTION_INVENTORY = "f5a5f86955fa97c036e9ecbc77024c8c082bfd7b8f855b3343c96fd881968b62"
PROFILES = (DIAGNOSTIC_PROFILE, XHCI_SKIP_PROFILE)
DEFAULT_ARMS = ("normal=" + DIAGNOSTIC_PROFILE,)
KERNEL_MAX = 16 * 1024 * 1024


def sha(data):
    return hashlib.sha256(data).hexdigest()


def write_new(path, data):
    with path.open("xb") as stream:
        stream.write(data)


def public_key(path):
    key = Path(path).read_bytes()
    if len(key) != 32:
        raise SystemExit("public key must be 32 raw bytes")
    return key


def signature(directory, name, message, key):
    sig = (Path(directory) / name).read_bytes()
    if len(sig) != 64:
        raise SystemExit(f"{name}: expected a 64-byte detached Ed25519 signature")
    VerifyKey(key).verify(message, sig)
    return sig


def capsule_parts(raw):
    class Recorder:
        message = None

        def sign(self, message):
            if self.message is not None:
                raise ValueError("expected one capsule signing message")
            self.message = message
            return type("S", (), {"signature": bytes(64)})()

    recorder = Recorder()
    staged = compression.compress(raw, compression.INITRD, recorder, pair.INITRD_MAX, high_compression=True)
    if recorder.message is None or not staged.startswith(compression.MAGIC):
        raise ValueError("expected a bounded LZ4HC capsule")
    header = staged[:compression.HEADER.size]
    body = staged[compression.PREFIX_SIZE:]
    if recorder.message != compression.SIGN_DOMAIN + header:
        raise ValueError("unexpected capsule signing message")
    return header, body, recorder.message


def messages(args):
    source, kit = args.set.resolve(strict=True), args.kit
    (source / "SHA256SUMS").exists() or sys.exit("set lacks SHA256SUMS")
    kernel = (source / "BROOK.elf").read_bytes()
    if len(kernel) > KERNEL_MAX:
        raise SystemExit("kernel exceeds the loader's 16 MiB limit")
    inventory = bytes.fromhex(args.inventory_sha256)
    if len(inventory) != 32:
        raise SystemExit("inventory digest must be 32 bytes")
    kit.mkdir(mode=0o700)
    write_new(kit / "KERNEL.ELF", kernel)
    plan = {"format": "brook-dell-diag-kit-v1", "slot": "BROOK/SLOTS/B", "set": str(source),
            "set_sha256sums": sha((source / "SHA256SUMS").read_bytes()),
            "kernel_sha256": sha(kernel), "kernel_bytes": len(kernel),
            "inventory_sha256": args.inventory_sha256, "arms": {}}
    arms = dict(value.split("=", 1) for value in args.arm)
    if not arms or any(profile not in PROFILES or not arm.isalnum() for arm, profile in arms.items()):
        raise SystemExit("--arm takes NAME=PROFILE with a Dell diagnostic profile")
    for arm, profile in arms.items():
        raw = (source / arm / "INITRD.IMG").read_bytes()
        verify_initrd(raw, profile=profile)
        header, body, message = capsule_parts(raw)
        directory = kit / arm
        directory.mkdir(mode=0o700)
        for name, data in (("INITRD.raw", raw), ("INITRD.header", header), ("INITRD.body", body),
                           ("INITRD.signing-message", message)):
            write_new(directory / name, data)
        plan["arms"][arm] = {"profile": profile, "raw_initrd_sha256": sha(raw),
                             "capsule_message_sha256": sha(message), "signature": f"{arm}-INITRD.sig"}
    write_new(kit / "PLAN.json", (json.dumps(plan, indent=2, sort_keys=True) + "\n").encode())
    print(json.dumps(plan, indent=2, sort_keys=True))


def load_plan(kit):
    plan = json.loads((kit / "PLAN.json").read_text())
    if plan.get("format") != "brook-dell-diag-kit-v1" or sha((kit / "KERNEL.ELF").read_bytes()) != plan["kernel_sha256"]:
        raise SystemExit("kit plan or kernel differs")
    return plan


def signed_capsule(kit, arm, key, signatures):
    directory = kit / arm
    header = (directory / "INITRD.header").read_bytes()
    body = (directory / "INITRD.body").read_bytes()
    message = (directory / "INITRD.signing-message").read_bytes()
    sig = signature(signatures, f"{arm}-INITRD.sig", message, key)
    capsule = header + sig + body
    raw = (directory / "INITRD.raw").read_bytes()
    if compression.expand(capsule, compression.INITRD, key, pair.INITRD_MAX) != raw:
        raise SystemExit(f"{arm}: signed capsule does not expand to the planned raw INITRD")
    return capsule


def pair_header(kernel, capsule, inventory):
    return pair.HEADER.pack(pair.MAGIC, pair.NORMAL, pair.INITRD_LZ4, len(kernel), len(capsule),
                            hashlib.sha256(kernel).digest(), hashlib.sha256(capsule).digest(), inventory)


def pairs(args):
    kit, key = args.kit, public_key(args.public_key)
    plan = load_plan(kit)
    kernel = (kit / "KERNEL.ELF").read_bytes()
    inventory = bytes.fromhex(plan["inventory_sha256"])
    for arm in plan["arms"]:
        capsule = signed_capsule(kit, arm, key, args.signatures)
        header = pair_header(kernel, capsule, inventory)
        write_new(kit / arm / "INITRD.IMG", capsule)
        write_new(kit / arm / "B.header", header)
        write_new(kit / arm / "B.signing-message", pair.SIGN_DOMAIN + header)
        print(f"{arm}: capsule {sha(capsule)}  B.signing-message {sha(pair.SIGN_DOMAIN + header)}")


def check_slot(kernel, capsule, record, key, inventory, profile, raw_sha):
    manifest = pair.verify_manifest(record, key, pair.NORMAL)
    manifest.verify_payloads(kernel, capsule)
    if manifest.inventory_hash != inventory or not manifest.initrd_is_compressed:
        raise SystemExit("PAIR.SIG binds a different inventory or an uncompressed INITRD")
    raw = compression.expand(capsule, compression.INITRD, key, pair.INITRD_MAX)
    if sha(raw) != raw_sha:
        raise SystemExit("slot INITRD is not the planned arm")
    verify_initrd(raw, profile=profile)


def finalize(args):
    kit, key = args.kit, public_key(args.public_key)
    plan = load_plan(kit)
    kernel = (kit / "KERNEL.ELF").read_bytes()
    inventory = bytes.fromhex(plan["inventory_sha256"])
    media = {"format": "brook-dell-diag-media-v1", "public_key_sha256": sha(key),
             "inventory_sha256": plan["inventory_sha256"], "kernel_sha256": plan["kernel_sha256"], "arms": {}}
    for arm, entry in plan["arms"].items():
        profile = entry["profile"]
        capsule = (kit / arm / "INITRD.IMG").read_bytes()
        header = (kit / arm / "B.header").read_bytes()
        if header != pair_header(kernel, capsule, inventory):
            raise SystemExit(f"{arm}: pair header does not match the kit payloads")
        sig = signature(args.signatures, f"{arm}-B.sig", pair.SIGN_DOMAIN + header, key)
        record = header + sig
        check_slot(kernel, capsule, record, key, inventory, profile, plan["arms"][arm]["raw_initrd_sha256"])
        slot = kit / arm / "SLOTS-B"
        slot.mkdir(mode=0o700)
        shutil.copyfile(kit / "KERNEL.ELF", slot / "KERNEL.ELF")
        write_new(slot / "INITRD.IMG", capsule)
        write_new(slot / "PAIR.SIG", record)
        media["arms"][arm] = {"profile": profile, "files": {
            name: sha((slot / name).read_bytes()) for name in ("KERNEL.ELF", "INITRD.IMG", "PAIR.SIG")},
            "raw_initrd_sha256": plan["arms"][arm]["raw_initrd_sha256"]}
    write_new(kit / "MEDIA.json", (json.dumps(media, indent=2, sort_keys=True) + "\n").encode())
    print(json.dumps(media, indent=2, sort_keys=True))


def verify_slot(args):
    kit, key = args.kit, public_key(args.public_key)
    plan = load_plan(kit)
    media = json.loads((kit / "MEDIA.json").read_text())
    if media["public_key_sha256"] != sha(key):
        raise SystemExit("kit was finalized for a different public key")
    inventory = args.install_inv.read_bytes()
    if sha(inventory) != plan["inventory_sha256"]:
        raise SystemExit("installed BROOK/INSTALL.INV differs from the kit's bound inventory")
    files = {name: (args.slot_dir / name).read_bytes() for name in ("KERNEL.ELF", "INITRD.IMG", "PAIR.SIG")}
    if {name: sha(data) for name, data in files.items()} != media["arms"][args.arm]["files"]:
        raise SystemExit("staged slot files differ from the finalized arm")
    check_slot(files["KERNEL.ELF"], files["INITRD.IMG"], files["PAIR.SIG"], key,
               bytes.fromhex(plan["inventory_sha256"]), plan["arms"][args.arm]["profile"],
               plan["arms"][args.arm]["raw_initrd_sha256"])
    print(f"slot B verified: arm={args.arm} {json.dumps(media['arms'][args.arm]['files'], sort_keys=True)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="phase", required=True)
    m = sub.add_parser("messages")
    m.add_argument("set", type=Path)
    m.add_argument("kit", type=Path)
    m.add_argument("--inventory-sha256", default=PRODUCTION_INVENTORY)
    m.add_argument("--arm", action="append", default=None, help="NAME=PROFILE; default normal=dell-diagnostic")
    for name in ("pairs", "finalize"):
        p = sub.add_parser(name)
        p.add_argument("kit", type=Path)
        p.add_argument("--public-key", required=True, type=Path)
        p.add_argument("--signatures", required=True, type=Path)
    v = sub.add_parser("verify-slot")
    v.add_argument("kit", type=Path)
    v.add_argument("arm")
    v.add_argument("slot_dir", type=Path)
    v.add_argument("install_inv", type=Path)
    v.add_argument("--public-key", required=True, type=Path)
    args = parser.parse_args()
    if args.phase == "messages" and args.arm is None:
        args.arm = list(DEFAULT_ARMS)
    {"messages": messages, "pairs": pairs, "finalize": finalize, "verify-slot": verify_slot}[args.phase](args)


if __name__ == "__main__":
    main()
