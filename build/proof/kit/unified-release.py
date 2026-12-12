#!/usr/bin/env python3
"""Prepare or finalize the unified Dell release in a private copy-on-write release tree.

Runs only inside the disposable rescue guest. Generalises the d7880da5 complete-release.py:
the canonical c25d39f1 release tree is verified with its original fixture key, then a fixed,
plan-listed set of files is replaced or added, the full inventory is rederived, and the delta
is checked to be exactly the plan. Prepare emits the three unsigned pair headers/messages;
finalize joins detached signatures only after all three verify. No private key is read here.
"""
import argparse
import hashlib
import json
from pathlib import Path
import os
import stat
import subprocess

import boot_compression as compression
from build_dell_generic_initrd import verify_initrd
from nacl.signing import VerifyKey
import signed_boot_pair as pair
from verify_dell_install_release import INVENTORY, PAIR_DIRECTORIES, inventory_bytes, verify_release

EFI = "EFI/BOOT/BOOTX64.EFI"
BASE_INVENTORY_SHA = "859d39252f0dc921aaf3f99c885be237c148f559e3b52f7d23fda0336f8436c5"
BASE_PUBLIC_SHA = "56475aa75463474c0285df5dbf2bcab73da651358839e9b77481b2eab107708c"


def sha(contents):
    return hashlib.sha256(contents).hexdigest()


def exact_file(path, expected=None, size=None):
    if not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError(f"expected an ordinary file: {path}")
    contents = path.read_bytes()
    if (size is not None and len(contents) != size) or (expected and sha(contents) != expected):
        raise ValueError(f"unexpected size or SHA-256: {path}")
    return contents


def checked_inputs(args, plan, key):
    kit = args.kit
    kernel = exact_file(kit / "KERNEL.ELF", plan["kernel_sha256"])
    header = exact_file(kit / "capsule/INITRD.header", plan["capsule_header_sha256"])
    body = exact_file(kit / "capsule/INITRD.body", plan["capsule_body_sha256"])
    message = exact_file(kit / "capsule/INITRD.signing-message", plan["capsule_message_sha256"])
    efi = exact_file(args.efi, plan["efi_sha256"])
    base_key = exact_file(args.base_public, BASE_PUBLIC_SHA, 32)
    if efi.count(key) != 2 or base_key in efi:
        raise ValueError("EFI does not pin exactly the signing key for pairs and compression")
    if message != compression.SIGN_DOMAIN + header:
        raise ValueError("unsigned capsule signing message drifted")
    signature = exact_file(args.capsule_signature, size=64)
    capsule = header + signature + body
    decoded = compression.expand(capsule, compression.INITRD, key, pair.INITRD_MAX)
    if sha(decoded) != plan["initrd_raw_sha256"]:
        raise ValueError("capsule did not expand to the planned INITRD")
    verify_initrd(decoded, profile="default")
    subprocess.run([args.elf_validator], input=kernel, check=True)
    files = []  # (tree, path, data, mode or None for an existing row)
    files.append(("esp", EFI, efi, None))
    for relative in PAIR_DIRECTORIES:
        files.append(("esp", relative + "/KERNEL.ELF", kernel, None))
        files.append(("esp", relative + "/INITRD.IMG", capsule, None))
    if any(row["tree"] != "root" for row in plan["replace"] + plan["add"]):
        raise ValueError("only root-tree replacements and additions are planned")
    for row in plan["replace"]:
        data = exact_file(kit / "files" / row["tree"] / row["path"], row["sha256"])
        files.append((row["tree"], row["path"], data, None))
    for row in plan["add"]:
        data = exact_file(kit / "files" / row["tree"] / row["path"], row["sha256"])
        files.append((row["tree"], row["path"], data, int(row["mode"], 8)))
    return kernel, capsule, files


def rows(inventory):
    return {(entry["tree"], entry["path"]): entry for entry in json.loads(inventory)["entries"]}


def verify_delta(baseline, inventory, files):
    expected = rows(baseline)
    for tree, path, data, mode in files:
        if mode is None:
            row = expected[tree, path]
            if row["type"] != "file":
                raise ValueError(f"expected a regular inventory row at {tree}/{path}")
            row.update(bytes=len(data), sha256=sha(data))
        else:
            if (tree, path) in expected:
                raise ValueError(f"planned addition already exists: {tree}/{path}")
            expected[tree, path] = {"bytes": len(data), "gid": 0, "mode": mode, "path": path,
                                    "sha256": sha(data), "tree": tree, "type": "file", "uid": 0}
    if rows(inventory) != expected:
        actual = rows(inventory)
        extra = sorted(set(actual) ^ set(expected))[:8]
        changed = sorted(k for k in set(actual) & set(expected) if actual[k] != expected[k])[:8]
        raise ValueError(f"inventory differs outside the plan: symmetric={extra} changed={changed}")


class UnsignedHeader:
    def sign(self, message):
        if not message.startswith(pair.SIGN_DOMAIN):
            raise ValueError("wrong signing domain")
        self.message = message
        return self

    signature = bytes(64)


def pair_messages(inventory, kernel, capsule):
    for relative, role in PAIR_DIRECTORIES.items():
        recorder = UnsignedHeader()
        preliminary = pair.make_manifest(role, kernel, capsule, inventory if role == pair.NORMAL else None,
                                         recorder, initrd_is_compressed=True)
        yield relative, role, preliminary[:pair.HEADER.size], recorder.message


def put_new(path, data):
    with path.open("xb") as out:
        out.write(data)


def prepare(args, kernel, capsule, files):
    verified = verify_release(args.release, args.base_public, args.elf_validator, "default")
    if verified != BASE_INVENTORY_SHA:
        raise ValueError("input must be the exact verified c25d39f1 release tree")
    baseline = exact_file(args.release / "esp" / INVENTORY, BASE_INVENTORY_SHA)
    args.exchange.mkdir(mode=0o700)
    for tree, path, data, mode in files:
        target = args.release / tree / path
        if mode is None:
            info = target.lstat()
            if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
                raise ValueError(f"refusing to replace non-private regular file: {target}")
            target.write_bytes(data)  # Existing inode retains canonical metadata.
        else:
            parent = target.parent.lstat()
            if not stat.S_ISDIR(parent.st_mode) or parent.st_uid != 0 or parent.st_gid != 0:
                raise ValueError(f"planned addition needs a root-owned directory: {target.parent}")
            with target.open("xb") as out:
                out.write(data)
            os.chown(target, 0, 0)
            os.chmod(target, mode)
    inventory = inventory_bytes(args.release)
    verify_delta(baseline, inventory, files)
    put_new(args.exchange / "INSTALL.INV", inventory)
    for relative, _, header, message in pair_messages(inventory, kernel, capsule):
        label = Path(relative).name
        put_new(args.exchange / f"{label}.header", header)
        put_new(args.exchange / f"{label}.signing-message", message)
    print(f"UNPUBLISHED pair signing inputs ready, inventory SHA-256 {sha(inventory)}")


def finalize(args, plan, kernel, capsule, files, key):
    baseline = exact_file(args.release / "esp" / INVENTORY, BASE_INVENTORY_SHA)
    inventory = inventory_bytes(args.release)
    verify_delta(baseline, inventory, files)
    if exact_file(args.exchange / "INSTALL.INV") != inventory:
        raise ValueError("inventory changed after pair signing inputs were prepared")
    for tree, path, data, _ in files:
        if exact_file(args.release / tree / path, sha(data), len(data)) != data:
            raise ValueError(f"input drift: {tree}/{path}")
    records = []
    for relative, role, header, message in pair_messages(inventory, kernel, capsule):
        label = Path(relative).name
        if exact_file(args.exchange / f"{label}.header") != header or \
                exact_file(args.exchange / f"{label}.signing-message") != message:
            raise ValueError(f"pair signing inputs drifted: {label}")
        signature = exact_file(args.exchange / f"{label}.sig", size=64)
        VerifyKey(key).verify(message, signature)
        record = header + signature
        manifest = pair.verify_manifest(record, key, role)
        manifest.verify_payloads(kernel, capsule)
        manifest.verify_inventory(inventory if role == pair.NORMAL else None)
        records.append((relative, record))
    for relative, record in records:
        (args.release / "esp" / relative / "PAIR.SIG").write_bytes(record)
    (args.release / "esp" / INVENTORY).write_bytes(inventory)
    if verify_release(args.release, args.public, args.elf_validator, "default") != sha(inventory):
        raise ValueError("final installer-verifier inventory readback mismatch")
    proof = {"installer_commit": plan["installer_commit"], "kernel_sha256": plan["kernel_sha256"],
             "public_key_sha256": plan["public_key_sha256"], "efi_sha256": plan["efi_sha256"],
             "initrd_sha256": sha(capsule), "inventory_sha256": sha(inventory), "variant": plan["variant"]}
    put_new(args.exchange / "verified-tree.json", (json.dumps(proof, sort_keys=True, indent=2) + "\n").encode())
    print(f"Signed unified release tree verified, inventory SHA-256 {sha(inventory)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("phase", choices=("prepare", "finalize"))
    for option in ("release", "exchange", "kit", "plan", "efi", "public", "base-public",
                   "capsule-signature", "elf-validator"):
        parser.add_argument("--" + option, type=Path, required=True)
    args = parser.parse_args()
    root = args.release.resolve(strict=True)
    for outside in (args.exchange, args.kit, args.plan, args.efi, args.public, args.base_public,
                    args.capsule_signature, args.elf_validator):
        if outside.resolve().is_relative_to(root):
            parser.error(f"all tools, keys and exchanges must be outside the staged release tree: {outside}")
    plan = json.loads(args.plan.read_text())
    key = exact_file(args.public, plan["public_key_sha256"], 32)
    kernel, capsule, files = checked_inputs(args, plan, key)
    if args.phase == "prepare":
        prepare(args, kernel, capsule, files)
    else:
        finalize(args, plan, kernel, capsule, files, key)


if __name__ == "__main__":
    main()
