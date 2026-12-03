#!/usr/bin/env python3
"""Check result retention and request-ID replay on a fresh disposable test VM."""
import argparse
import secrets
import struct
import time

from test_portable_guest import Guest


def run(guest, *fields):
    return guest.query("bridge job " + " ".join(map(str, (*fields, guest.boot))))


def expect_error(message, guest, *fields):
    try:
        run(guest, *fields)
    except RuntimeError as error:
        assert str(error) == message, error
    else:
        raise AssertionError(f"expected {message!r} from {fields[0]}")


def execute(guest, executable, number):
    ident = secrets.token_hex(16)
    argv = [executable, str(number)]
    payload = b"BJ01" + struct.pack("<III", 1000, len(argv), 0)
    payload += b"".join(x.encode() + b"\0" for x in (*argv, "/tmp"))
    run(guest, "begin", ident, len(payload))
    for offset in range(0, len(payload), 64):
        run(guest, "put", ident, offset, payload[offset:offset + 64].hex())
    status = run(guest, "commit", ident)
    deadline = time.monotonic() + 10
    while status["state"] not in ("completed", "failed") and time.monotonic() < deadline:
        time.sleep(.03)
        status = run(guest, "status", ident)
    assert status["state"] == "completed" and status["wait_status"] == 0, status
    assert status["live_tasks"] == 0 and status["stdout_eof"] and status["stderr_eof"], status
    return ident, payload, status


def get_output(guest, ident, stream, offset=0):
    reply = run(guest, "read", ident, stream, offset, 1024)
    assert reply["eof"] is True, reply
    return bytes.fromhex(reply["hex"])


def check_upload_controls(guest, caps):
    assert caps["upload_control_api"] == 1, caps
    limit = caps["max_active"]
    uploads = [secrets.token_hex(16) for _ in range(limit)]
    for ident in uploads:
        run(guest, "begin", ident, 128)
        run(guest, "put", ident, 0, "ab" * 64)
    expect_error("Job capacity exceeded", guest, "begin", secrets.token_hex(16), 128)
    rows = run(guest, "uploads")["uploads"]
    assert {row["job_id"] for row in rows} == set(uploads), rows
    assert all(row["received"] == 64 for row in rows), rows
    cancelled = uploads.pop()
    assert run(guest, "cancel-upload", cancelled)["state"] == "cancelled"
    expect_error("Job result expired", guest, "begin", cancelled, 128)
    replacement = secrets.token_hex(16)
    assert run(guest, "begin", replacement, 128)["state"] == "uploading"
    stale = "bridge job uploads " + "0" * 32
    try:
        guest.query(stale)
    except RuntimeError as error:
        assert str(error) == "Stale guest boot", error
    else:
        raise AssertionError("accepted stale upload list")

    lease = caps["upload_idle_ms"] / 1000
    time.sleep(lease / 2)
    run(guest, "put", uploads[0], 0, "ab" * 64)
    run(guest, "put", uploads[1], 64, "cd" * 64)
    deadline = time.monotonic() + lease * .75
    while time.monotonic() < deadline:
        live = {row["job_id"] for row in run(guest, "uploads")["uploads"]}
        if live == {uploads[1]}:
            break
        time.sleep(1)
    else:
        raise AssertionError(f"unexpected uploads after lease expired: {live}")
    expect_error("Job result expired", guest, "commit", uploads[0])
    assert run(guest, "status", uploads[1])["received"] == 128
    assert run(guest, "cancel-upload", uploads[1])["state"] == "cancelled"
    print("DEBUG_JOB_UPLOAD_PASS cancellation, stale boot, expiry, progress and replay")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--executable", required=True,
                        help="guest fixture writes its first argument to stdout and stderr")
    parser.add_argument("--upload-controls", action="store_true")
    args = parser.parse_args()
    guest = Guest(args.port)
    caps = guest.query("bridge job caps")
    assert caps["dedup_retention"] == "recent", caps
    count = caps["max_jobs"]
    assert count == 256, caps
    if args.upload_controls:
        check_upload_controls(guest, caps)

    protected, _, _ = execute(guest, args.executable, 101)
    assert get_output(guest, protected, "out", 1) == b"01"
    assert get_output(guest, protected, "err") == b"101"

    unfetched, _, _ = execute(guest, args.executable, 202)
    assert get_output(guest, unfetched, "out") == b"202"

    previous = []
    for index in range(2, count):
        ident, _, _ = execute(guest, args.executable, index)
        assert get_output(guest, ident, "out") == str(index).encode()
        assert get_output(guest, ident, "err") == str(index).encode()
        previous.append(ident)

    # Touch what would otherwise be the oldest fetched result. The first
    # overflow must remove the next fetched result, not this one.
    assert run(guest, "status", previous[0])["state"] == "completed"
    for index in range(count, count + 20):
        ident, payload, status = execute(guest, args.executable, index)
        assert get_output(guest, ident, "out") == str(index).encode()
        assert get_output(guest, ident, "err") == str(index).encode()
        if index == count:
            assert run(guest, "status", previous[0])["state"] == "completed"
            expect_error("Job result expired", guest, "status", previous[1])
            expect_error("Job result expired", guest, "begin", previous[1], len(payload))

    begun = run(guest, "begin", ident, len(payload))
    assert begun["state"] == "completed" and begun["received"] == len(payload), begun
    replay = run(guest, "commit", ident)
    assert replay["incarnation"] == status["incarnation"], replay
    if args.upload_controls:
        expect_error("Job is not uploading", guest, "cancel-upload", ident)
    assert get_output(guest, ident, "out") == str(count + 19).encode()
    expect_error("Request ID data mismatch", guest, "put", ident, 0, "ff")
    assert get_output(guest, protected, "out") == b"101"
    assert get_output(guest, unfetched, "err") == b"202"
    print(f"DEBUG_JOB_CAPACITY_PASS {count + 20} unique jobs, LRU, partial reads and replay")


if __name__ == "__main__":
    main()
