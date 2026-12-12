#!/usr/bin/env python3
"""KVM rehearsal only: re-sign an extracted fixture install ESP tree for a new disposable key.

The 9 Dec fixture install (13c8efe2-equivalent payloads) is re-pinned so the rehearsal never
needs any pre-existing private key. Payload bytes are unchanged; only the capsule signature
and the three PAIR.SIG records change. Never point this at production media.

  capsule ESP OUT                      write OUT/capsule.signing-message
  pairs   ESP OUT --public-key PUB     check OUT/capsule.sig, write OUT/<slot>.signing-message
  apply   ESP OUT --public-key PUB     check OUT/<slot>.sig, rewrite ESP slot INITRD.IMG + PAIR.SIG
"""
import argparse
import hashlib
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3].parent / "dell-aux-diagnostics-builder-10dec/scripts"))
import boot_compression as compression  # noqa: E402
import signed_boot_pair as pair  # noqa: E402
from nacl.signing import VerifyKey  # noqa: E402

SLOTS = {"A": ("BROOK/SLOTS/A", pair.NORMAL), "B": ("BROOK/SLOTS/B", pair.NORMAL),
         "RECOVERY": ("BROOK/RECOVERY", pair.RECOVERY)}


def capsule_of(esp):
    capsules = {(esp / path / "INITRD.IMG").read_bytes() for path, _ in SLOTS.values()}
    if len(capsules) != 1:
        raise SystemExit("expected one shared capsule in the fresh fixture install")
    old = capsules.pop()
    return old[:compression.HEADER.size], old[compression.PREFIX_SIZE:]


def sig(path, message, key):
    data = path.read_bytes()
    VerifyKey(key).verify(message, data)
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("phase", choices=("capsule", "pairs", "apply"))
    parser.add_argument("esp", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--public-key", type=Path)
    args = parser.parse_args()
    header, body = capsule_of(args.esp)
    message = compression.SIGN_DOMAIN + header
    if args.phase == "capsule":
        args.out.mkdir(mode=0o700)
        (args.out / "capsule.signing-message").write_bytes(message)
        return
    key = args.public_key.read_bytes()
    capsule = header + sig(args.out / "capsule.sig", message, key) + body
    compression.expand(capsule, compression.INITRD, key, pair.INITRD_MAX)
    inventory = (args.esp / "BROOK/INSTALL.INV").read_bytes()
    for name, (path, role) in SLOTS.items():
        kernel = (args.esp / path / "KERNEL.ELF").read_bytes()
        record = pair.HEADER.pack(pair.MAGIC, role, pair.INITRD_LZ4, len(kernel), len(capsule),
                                  hashlib.sha256(kernel).digest(), hashlib.sha256(capsule).digest(),
                                  hashlib.sha256(inventory).digest() if role == pair.NORMAL else pair.ZERO_HASH)
        if args.phase == "pairs":
            (args.out / f"{name}.signing-message").write_bytes(pair.SIGN_DOMAIN + record)
            continue
        manifest = record + sig(args.out / f"{name}.sig", pair.SIGN_DOMAIN + record, key)
        verified = pair.verify_manifest(manifest, key, role)
        verified.verify_payloads(kernel, capsule)
        verified.verify_inventory(inventory if role == pair.NORMAL else None)
        (args.esp / path / "INITRD.IMG").write_bytes(capsule)
        (args.esp / path / "PAIR.SIG").write_bytes(manifest)
    print(args.phase, "ok")


if __name__ == "__main__":
    main()
