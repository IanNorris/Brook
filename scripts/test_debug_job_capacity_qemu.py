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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--executable", required=True,
                        help="guest fixture writes its first argument to stdout and stderr")
    args = parser.parse_args()
    guest = Guest(args.port)
    caps = guest.query("bridge job caps")
    assert caps["dedup_retention"] == "recent", caps
    count = caps["max_jobs"]
    assert count == 256, caps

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
    assert get_output(guest, ident, "out") == str(count + 19).encode()
    expect_error("Request ID data mismatch", guest, "put", ident, 0, "ff")
    assert get_output(guest, protected, "out") == b"101"
    assert get_output(guest, unfetched, "err") == b"202"
    print(f"DEBUG_JOB_CAPACITY_PASS {count + 20} unique jobs, LRU, partial reads and replay")


if __name__ == "__main__":
    main()
