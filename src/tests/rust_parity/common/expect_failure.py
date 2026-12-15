#!/usr/bin/env python3
"""Run a command that must FAIL with a recognisable message.

The parity harness's negative controls (a wrong twin, a damaged golden, a bad
case count) are registered through this script:

  expect_failure.py --expect REGEX [--env NAME=VALUE ...]
                    [--damage SOURCE OUTPUT KIND] -- COMMAND ...

--damage writes a damaged copy of a golden first (KIND: truncate, badmagic, trailing
or flipbyte). The control passes only when COMMAND exits non-zero AND its output
matches REGEX, so a crash or an unrelated error does not count.
"""
import argparse
import os
import re
import subprocess
import sys

# Bytes kept by "truncate": inside the first record of any golden (header is 56 bytes).
TruncatedGoldenBytes = 60
TrailingGarbage = b"\x00\x01"
# A byte inside the first record: framing stays valid, only the digest can notice.
FlippedByteOffset = 60


def damage(source, output, kind):
    data = open(source, "rb").read()
    if kind == "truncate":
        data = data[:TruncatedGoldenBytes]
    elif kind == "badmagic":
        data = b"NOTGOLD!" + data[8:]
    elif kind == "trailing":
        data = data + TrailingGarbage
    elif kind == "flipbyte":
        data = data[:FlippedByteOffset] + bytes([data[FlippedByteOffset] ^ 1]) + data[FlippedByteOffset + 1:]
    else:
        sys.exit("expect_failure: unknown damage kind " + kind)
    with open(output, "wb") as stream:
        stream.write(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--expect", required=True)
    parser.add_argument("--env", action="append", default=[])
    parser.add_argument("--damage", nargs=3, metavar=("SOURCE", "OUTPUT", "KIND"))
    parser.add_argument("command", nargs=argparse.REMAINDER)
    arguments = parser.parse_args()
    command = arguments.command[1:] if arguments.command[:1] == ["--"] else arguments.command
    if not command:
        sys.exit("expect_failure: no command")
    if arguments.damage:
        damage(*arguments.damage)
    environment = dict(os.environ)
    for entry in arguments.env:
        name, _, value = entry.partition("=")
        environment[name] = value
    result = subprocess.run(command, env=environment, capture_output=True, text=True)
    output = result.stdout + result.stderr
    sys.stdout.write(output)
    if result.returncode == 0:
        print("expect_failure: control did not fail (exit 0)")
        return 1
    if result.returncode < 0:
        print("expect_failure: control crashed (signal %d)" % -result.returncode)
        return 1
    if not re.search(arguments.expect, output):
        print("expect_failure: control failed (exit %d) but output does not match %r" % (result.returncode, arguments.expect))
        return 1
    print("expect_failure: control failed as expected (exit %d)" % result.returncode)
    return 0


if __name__ == "__main__":
    sys.exit(main())
