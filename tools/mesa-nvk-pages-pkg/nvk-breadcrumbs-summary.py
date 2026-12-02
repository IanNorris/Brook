#!/usr/bin/env python3
"""Summarize one aq-i GPU trace and optionally compare its submit to Withers."""
import argparse
from collections import defaultdict
import json


def load_trace(path):
    with open(path) as stream:
        for line in stream:
            try:
                record = json.loads(line)
            except json.JSONDecodeError:
                continue
            if "ev" in record and record.get("fmt") == 2 and "t1" in record:
                yield record


def load_windows(path):
    with open(path) as stream:
        for line in stream:
            fields = line.split()
            if len(fields) >= 7 and fields[0].isdigit():
                yield int(fields[0]), (float(fields[2]) * 1000, int(fields[6]))


def coverage(intervals, start, end):
    """Return the union of intervals clipped to the enclosing scope."""
    covered, cursor = 0.0, start
    for left, right in sorted(intervals):
        left, right = max(left, cursor), min(right, end)
        if right > left:
            covered += right - left
            cursor = right
    return covered


def metrics(events, start, end):
    events = [(ev[0], ev[2], ev[2] + ev[3]) for ev in events if ev[3] >= 0]
    elapsed = max(0, end - start)
    measured = coverage([(left, right) for _, left, right in events], start, end)
    values = [elapsed]
    for labels in ({"bar"}, {"wev"}, {"sev"}, {"disp"}):
        values.append(coverage([(left, right) for kind, left, right in events
                                if kind in labels], start, end))
    return (*values, elapsed - measured)



def operations(event):
    closing = event[5] if len(event) > 5 else None
    opening = event[6] if len(event) > 6 else closing
    return opening, closing

def bits(record, previous_end):
    events = [ev for ev in record["ev"] if ev[0] != "cb"]
    cb_end = (record["t1"] - record["t0"]) / 1000
    inter_cb_gap = None if previous_end is None else (record["t0"] - previous_end) / 1000
    yield ("cb", "-", "-", *metrics(events, 0, cb_end), inter_cb_gap)
    for event in events:
        kind, pass_id, start, duration, *_ = event
        if kind != "rp" or duration < 0:
            continue
        begin, close = operations(event)
        children = []
        for other in events:
            if other is event:
                continue
            other_begin, other_close = operations(other)
            if begin and close and other_begin and other_close:
                # Internal rendering can advance the driver's pass label
                # within a single API render pass. Use the API span first.
                if begin <= other_begin <= other_close <= close:
                    children.append(other)
            elif other[1] == pass_id:
                children.append(other)
        op_range = f"{begin}-{close}" if begin and close else "-"
        yield ("rp", pass_id, op_range,
               *metrics(children, start, start + duration), None)


def cell(value):
    if value is None:
        return "-"
    return f"{value:.3f}" if isinstance(value, float) else str(value)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log")
    parser.add_argument("--frame", type=int, help="analyze a single present ordinal")
    parser.add_argument("--queue")
    parser.add_argument("--submit", type=int, help="queue submit ordinal")
    parser.add_argument("--windows", help="Withers.cbsum.txt, requires a single submit")
    parser.add_argument("--windows-first-cb", type=int, default=2,
                        help="Windows CB ID corresponding to Brook submit CB index 0")
    args = parser.parse_args()
    groups = defaultdict(list)
    for rec in load_trace(args.log):
        if args.frame is not None and rec["f"] != args.frame:
            continue
        if args.queue is not None and rec["q"] != args.queue:
            continue
        if args.submit is not None and rec["sub"] != args.submit:
            continue
        groups[rec["q"], rec["f"], rec["sub"]].append(rec)
    if not groups:
        parser.error("no matching GPU records")
    if args.windows and len(groups) != 1:
        parser.error("choose one queue/frame/submit for a positional Windows comparison")
    windows = dict(load_windows(args.windows)) if args.windows else None
    columns = ["queue", "frame", "submit", "s_cb", "scope", "pass", "api_ops", "gpu_us",
               "drain_us", "event_wait_us", "event_set_us", "dispatch_us", "unattributed_us",
               "prev_cb_gap_us"]
    if windows is not None:
        columns += ["win_cb", "win_us", "win_passes", "brook/win"]
    print("\t".join(columns))
    for (queue, frame, submit), records in sorted(groups.items()):
        previous_index, previous_end = None, None
        for record in sorted(records, key=lambda rec: rec.get("s_cb", rec["cb"])):
            index = record.get("s_cb")
            have_predecessor = index is not None and index - 1 == previous_index
            for row in bits(record, previous_end if have_predecessor else None):
                win = []
                if windows is not None:
                    window_id = index + args.windows_first_cb if row[0] == "cb" and index is not None else None
                    duration, passes = windows.get(window_id, (None, None))
                    win = [window_id, duration, passes, row[3] / duration if duration else None]
                print("\t".join(map(cell, [queue, frame, submit, index, *row, *win])))
            previous_index, previous_end = index, record["t1"]


if __name__ == "__main__":
    main()
