"""Wait for a manually requested live core without resubmitting its write."""

import time


ACTIVE_STATES = {"capturing", "queued", "writing"}
CORE_LIMIT = 1 << 30


def core_session_identity(guest):
    return guest["guest_boot_id"], guest["generation"]


def await_core_receipt(initial, query_status, *, pid, mode, deadline,
                       clock=time.monotonic, sleep=time.sleep):
    if not isinstance(initial, dict) or initial.get("error"):
        raise RuntimeError(f"Core request refused: {initial}")
    if "ticket" not in initial:
        return completed_core(initial)

    ticket = initial["ticket"]
    if type(ticket) is not int or not 0 < ticket <= 0xffffffff or initial.get("mode") != mode:
        raise RuntimeError("Core request returned an invalid ticket or mode")
    incarnation = None
    while True:
        remaining = deadline - clock()
        if remaining <= 0:
            raise RuntimeError(f"Core ticket {ticket} is unresolved at the deadline")
        result = query_status(ticket, min(8, remaining))
        if not isinstance(result, dict) or result.get("error"):
            raise RuntimeError(f"Core ticket {ticket} could not be observed: {result}")
        observed = result.get("incarnation")
        if (type(result.get("ticket")) is not int or result["ticket"] != ticket
                or type(result.get("pid")) is not int or result["pid"] != pid or result.get("mode") != mode
                or type(observed) is not int or observed <= 0
                or (incarnation is not None and observed != incarnation)):
            raise RuntimeError(f"Core ticket {ticket} status changed identity")
        incarnation = observed
        state = result.get("state")
        if state == "complete":
            return completed_core(result)
        if state not in ACTIVE_STATES:
            raise RuntimeError(f"Core ticket {ticket} ended without a complete core: {result}")
        sleep(min(0.25, max(0, deadline - clock())))


def completed_core(result):
    size = result.get("bytes")
    threads = result.get("threads")
    if (type(size) is not int or not 0 < size <= CORE_LIMIT
            or type(threads) is not int or threads <= 0 or result.get("errno", 0) != 0
            or result.get("state", "complete") != "complete"):
        raise RuntimeError(f"Unexpected core completion: {result}")
    return result
