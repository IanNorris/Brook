#!/usr/bin/env python3
"""Build unsigned signing messages using the existing Brook wire codecs."""
import argparse
import ctypes
import hashlib
from pathlib import Path
from types import SimpleNamespace

import boot_compression as compression
import signed_boot_pair as pair
from verify_dell_install_release import INVENTORY, PAIR_DIRECTORIES, inventory_bytes


class SigningInput:
    def __init__(self):
        self.message = None

    def sign(self, message):
        if self.message is not None:
            raise ValueError("expected exactly one canonical signing message")
        self.message = message
        return SimpleNamespace(signature=bytes(64))


def capsule(source, output):
    raw = source.read_bytes()
    recorder = SigningInput()
    staged = compression.compress(raw, compression.INITRD, recorder,
                                  pair.INITRD_MAX, high_compression=True)
    if recorder.message is None:
        raise ValueError("expected the bounded LZ4HC capsule")
    header = staged[:compression.HEADER.size]
    body = staged[compression.PREFIX_SIZE:]
    magic, kind, codec, raw_bytes, stored_bytes, digest = compression.HEADER.unpack(header)
    if (magic, kind, codec, raw_bytes, stored_bytes, digest) != (
            compression.MAGIC, compression.INITRD, 1, len(raw), len(body), hashlib.sha256(body).digest()):
        raise ValueError("invalid unsigned capsule structure")
    decoded = ctypes.create_string_buffer(raw_bytes)
    size = compression.lz4().LZ4_decompress_safe(body, decoded, stored_bytes, raw_bytes)
    if size != raw_bytes or decoded.raw != raw:
        raise ValueError("unsigned compression failed exact readback")
    output.mkdir(mode=0o700, exist_ok=True)
    for name, data in (("INITRD.header", header), ("INITRD.body", body), ("INITRD.signing-message", recorder.message)):
        with (output / name).open("xb") as stream:
            stream.write(data)


def manifests(release, output):
    # This consumes the already prepared canonical tree and the actual final
    # production EFI and signed compression envelopes. It never reads a key.
    inventory = inventory_bytes(release)
    output.mkdir(mode=0o700)
    with (output / Path(INVENTORY).name).open("xb") as stream:
        stream.write(inventory)
    for relative, role in PAIR_DIRECTORIES.items():
        slot = release / "esp" / relative
        recorder = SigningInput()
        record = pair.make_manifest(role, (slot / "KERNEL.ELF").read_bytes(), (slot / "INITRD.IMG").read_bytes(),
                                    inventory if role == pair.NORMAL else None, recorder, initrd_is_compressed=True)
        label = Path(relative).name
        with (output / f"{label}.header").open("xb") as stream:
            stream.write(record[:pair.HEADER.size])
        with (output / f"{label}.signing-message").open("xb") as stream:
            stream.write(recorder.message)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("phase", choices=("capsule", "manifests"))
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    (capsule if args.phase == "capsule" else manifests)(args.source, args.output)
