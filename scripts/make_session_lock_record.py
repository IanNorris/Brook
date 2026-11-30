#!/usr/bin/env python3
"""Make a boot-provisioned Brook lock verifier. Requires argon2-cffi."""
import argparse
import getpass
import os
from pathlib import Path
import secrets
import warnings

from argon2.low_level import Type, hash_secret_raw

MAGIC = b"BRKLCK\x01\x00"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    with warnings.catch_warnings():
        warnings.simplefilter("error", getpass.GetPassWarning)
        password = getpass.getpass("Session lock password: ")
        if not 8 <= len(password) <= 96 or any(not (" " <= c <= "~") for c in password):
            parser.error("use 8–96 printable ASCII characters")
        if password != getpass.getpass("Repeat password: "):
            parser.error("the passwords differ")
    salt = secrets.token_bytes(16)
    if not any(salt):
        parser.error("could not generate a salt")
    digest = hash_secret_raw(password.encode("ascii"), salt, 3, 65536, 1, 32, Type.ID)
    fd = os.open(args.output, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        with os.fdopen(fd, "wb") as file:
            file.write(MAGIC + salt + digest)
            file.flush()
            os.fsync(file.fileno())
    except BaseException:
        args.output.unlink(missing_ok=True)
        raise


if __name__ == "__main__":
    main()
