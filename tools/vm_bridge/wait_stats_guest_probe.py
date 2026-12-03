#!/usr/bin/env python3
"""Bounded x86-64 verification of one scoped wait-stats collection."""
import ctypes as c
import errno
import json
import mmap
import os
from pathlib import Path
import select
import signal
import sys
import time


class Pair(c.Structure):
    _fields_ = [("sec", c.c_long), ("fraction", c.c_long)]


class PollFd(c.Structure):
    _fields_ = [("fd", c.c_int), ("events", c.c_short), ("revents", c.c_short)]


class EpollEvent(c.Structure):
    _pack_ = 1
    _fields_ = [("events", c.c_uint32), ("data", c.c_uint64)]


libc = c.CDLL(None, use_errno=True)
libc.syscall.restype = c.c_long
null = c.c_void_p()


def invoke(nr, *args):
    result = libc.syscall(nr, *args)
    return -c.get_errno() if result < 0 else result


def verify_probe(gate):
    # Gate without a measured syscall so the broker can select the live
    # thread incarnation first. This runs only in the disposable fixture.
    end = time.monotonic() + 12
    while not gate.exists():
        if time.monotonic() >= end:
            raise TimeoutError("observer did not open the test gate")
        os.sched_yield()

    observed = {}

    def check(name, actual, expected):
        observed[name] = actual
        if actual != expected:
            raise RuntimeError(f"{name}: returned {actual}, expected {expected}")

    def timeout(ns):
        return c.byref(Pair(0, ns))

    check("sleep_lt100us", invoke(35, timeout(10_000), null), 0)
    check("clock_sleep_rel", invoke(230, 1, 0, timeout(100_000), null), 0)
    check("clock_sleep_expired", invoke(230, 1, 1, timeout(0), null), 0)
    check("sleep_invalid", invoke(35, timeout(1_000_000_000), null), -errno.EINVAL)

    word = c.c_uint32(7)
    check("futex_time", invoke(202, c.byref(word), 128, 7, timeout(500_000), null, 0), -errno.ETIMEDOUT)
    check("futex_mismatch", invoke(202, c.byref(word), 128, 6, null, null, 0), -errno.EAGAIN)
    check("waitv_invalid", invoke(449, null, 0, 0, null, 0), -errno.EINVAL)

    signal.signal(signal.SIGUSR1, lambda *_: None)
    parent = os.getpid()
    fd = os.memfd_create("wait-stats-probe")
    try:
        os.ftruncate(fd, mmap.PAGESIZE)
        with mmap.mmap(fd, mmap.PAGESIZE, flags=mmap.MAP_SHARED) as shared:
            shared_word = c.c_uint32.from_buffer(shared)
            try:
                shared_word.value = 7
                child = os.fork()
                if not child:
                    # The watch is for the parent TID, so this sleep is excluded.
                    time.sleep(0.04)
                    shared_word.value = 8
                    woken = invoke(202, c.byref(shared_word), 1, 1, null, null, 0)
                    if woken != 1:
                        os.kill(parent, signal.SIGUSR1)
                    os._exit(0 if woken == 1 else 1)
                try:
                    check("futex_indefinite", invoke(202, c.byref(shared_word), 0, 7, null, null, 0), 0)
                finally:
                    assert os.waitpid(child, 0)[1] == 0
            finally:
                del shared_word
    finally:
        os.close(fd)
    check("futex_wake_excluded", invoke(202, c.byref(word), 129, 1, null, null, 0), 0)

    reader, writer = os.pipe()
    try:
        pollfd = PollFd(reader, select.POLLIN, 0)
        check("poll_zero", invoke(7, c.byref(pollfd), 1, 0), 0)
        check("ppoll_raw", invoke(271, c.byref(pollfd), 1, timeout(99_999), null, 8), 0)
        fdset = (c.c_ulong * 16)()
        fdset[reader // 64] = 1 << (reader % 64)
        check("select_raw", invoke(23, reader + 1, c.byref(fdset), null, null, timeout(500)), 0)

        with select.epoll() as epoll:
            epoll.register(reader, select.EPOLLIN)
            result = EpollEvent()
            check("epoll_pwait_once", invoke(281, epoll.fileno(), c.byref(result), 1, 1, null, 8), 0)
            check("epoll_invalid", invoke(232, -1, c.byref(result), 1, 2), -errno.EBADF)
            check("epoll_pwait2_raw", invoke(441, epoll.fileno(), c.byref(result), 1,
                  timeout(150_000), null, 8), 0)
            check("epoll_pwait2_zero", invoke(441, epoll.fileno(), c.byref(result), 1,
                  timeout(0), null, 8), 0)
            check("epoll_pwait2_invalid", invoke(441, epoll.fileno(), c.byref(result), 1,
                  timeout(1_000_000_000), null, 8), -errno.EINVAL)
            os.write(writer, b"x")
            check("epoll_pwait2_indefinite", invoke(441, epoll.fileno(), c.byref(result), 1,
                  null, null, 8), 1)
            check("poll_indefinite_ready", invoke(7, c.byref(pollfd), 1, -1), 1)
            assert os.read(reader, 1) == b"x"

            child = os.fork()
            if not child:
                time.sleep(0.04)
                os.kill(parent, signal.SIGUSR1)
                os._exit(0)
            try:
                check("epoll_interrupted",
                      invoke(232, epoll.fileno(), c.byref(result), 1, 500), -errno.EINTR)
            finally:
                assert os.waitpid(child, 0)[1] == 0
    finally:
        os.close(reader)
        os.close(writer)

    print(json.dumps(observed), flush=True)


def verify_snapshot(snapshot):
    expected = {
        ("sleep", "lt_100us", "expired"),
        ("sleep", "100us_lt_500us", "expired"),
        ("sleep", "zero", "expired"),
        ("sleep", "unknown", "error"),
        ("futex", "500us_lt_1ms", "expired"),
        ("futex", "indefinite", "woken"),
        ("futex", "indefinite", "immediate"),
        ("futex", "unknown", "error"),
        ("poll_select", "zero", "expired"),
        ("poll_select", "lt_100us", "expired"),
        ("poll_select", "500us_lt_1ms", "expired"),
        ("poll_select", "indefinite", "woken"),
        ("epoll", "1ms_lt_2ms", "expired"),
        ("epoll", "2ms_lt_10ms", "error"),
        ("epoll", "ge_100ms", "interrupted"),
        ("epoll", "100us_lt_500us", "expired"),
        ("epoll", "zero", "expired"),
        ("epoll", "unknown", "error"),
        ("epoll", "indefinite", "woken"),
    }
    assert snapshot["wait_stats_api"] == 1 and snapshot["scope"] == "tid"
    assert not snapshot["enabled"] and not snapshot["saturated"]
    actual = {
        (family, bucket, outcome): count
        for family, rows in snapshot["counts"].items()
        for bucket, row in zip(snapshot["buckets"], rows)
        for outcome, count in zip(snapshot["outcomes"], row)
        if count
    }
    assert actual == dict.fromkeys(expected, 1), actual
    print(f"{len(actual)} expected cells, each counted exactly once")


if __name__ == "__main__":
    if sys.argv[1] == "--verify-snapshot":
        verify_snapshot(json.loads(Path(sys.argv[2]).read_text())["frozen"])
    else:
        verify_probe(Path(sys.argv[1]))
