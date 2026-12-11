#!/usr/bin/env python3
"""Write the unsigned ENCBOOT.BIN v2 prefix for one raw kernel/initrd pair."""

import argparse
import hashlib
import struct
from pathlib import Path

from kernel_capabilities import kernel_capabilities_from_bytes, require_kernel_capabilities


def signing_bytes(kernel, initrd, security_version):
    if type(security_version) is not int or not 1 <= security_version <= 0xFFFFFFFF:
        raise ValueError("security version must be in 1..4294967295")
    if not initrd or initrd.startswith(b"BRKCMP01"):
        raise ValueError("expected an exact nonempty raw initrd")
    caps = kernel_capabilities_from_bytes(kernel)
    require_kernel_capabilities(caps, {"brkvol-key-handoff": 1})
    return (
        struct.pack("<16sIII", b"BROOK-ENC-BOOT2", 1, security_version, 1)
        + bytes.fromhex(caps["kernel_sha256"])
        + hashlib.sha256(initrd).digest()
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("initrd", type=Path)
    parser.add_argument("security_version", type=int)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        payload = signing_bytes(args.kernel.read_bytes(), args.initrd.read_bytes(), args.security_version)
        with args.output.open("xb") as output:
            output.write(payload)
    except (OSError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
