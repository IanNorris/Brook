"""Read actual C++ flight-profile bytes and exercise damaged-file boundaries."""

import importlib.util
import io
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

implementation = Path(__file__).resolve().parents[3] / "scripts" / "read_flight_profile.py"
spec = importlib.util.spec_from_file_location("read_flight_profile", implementation)
reader = importlib.util.module_from_spec(spec)
spec.loader.exec_module(reader)


def rejected(raw):
    try:
        reader.read_profile(io.BytesIO(raw))
    except ValueError:
        return
    raise AssertionError("readback accepted malformed profile")


with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "fixture.prof"
    subprocess.run([sys.argv[1], path], check=True)
    raw = path.read_bytes()

result = reader.read_profile(io.BytesIO(raw))
assert result["cpus"] == 2 and result["uptime_us"] == 110
assert result["catalog_id"] == 50 and result["tasks"] == 2 and result["records"] == 5
assert result["samples"] == 2 and result["context_switches"] == 1 and result["markers"] == 1
assert result["kernel_elf_sha256"] is None and result["stored_kernel_sha256"] == "ff" + "00" * 31
for size in range(len(raw)):
    rejected(raw[:size])
rejected(raw + b"\0")

bad = bytearray(raw)
struct.pack_into("<I", bad, 20, 1)
rejected(bad)  # Stored digest bytes present with its type bit absent.
bad = bytearray(raw)
struct.pack_into("<I", bad, reader.HEADER.size + 4, 0xffffffff)
rejected(bad)  # Attacker length never becomes the read size.
bad = bytearray(raw)
struct.pack_into("<Q", bad, len(raw) - reader.END.size, 999999)
rejected(bad)
