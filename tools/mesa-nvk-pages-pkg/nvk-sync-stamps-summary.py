#!/usr/bin/env python3
"""Summarise an NVK_BROOK_SYNC_STAMPS log (nvk-sync-ab trial ICD).

    python3 -I nvk-sync-stamps-summary.py LOG [--skip-frames N]
        [--windows .../windows-nsight-bg3-tools/Withers.cbsum.txt]

Per command-buffer ordinal within a frame (1-based, like the Windows cbN
numbering) it prints medians over frames of:
  cb_ms    begin -> end-of-pipe of the whole command buffer
  rp_ms    sum of render passes (begin at front end -> end of pipe)
  bar_ms   sum of pipeline-barrier front-end stalls (WFI drain cost)
  wev_ms   sum of vkCmdWaitEvents stalls (acquire + invalidates)
  ce_ms    sum of copy-engine copies (CE-timed)
  mcopy_ms sum of NVK_BROOK_META_COPY 3D copies
  n_rp / n_bar / n_wev / n_ce
and a per-frame total.  Stamps on the compute subchannel are end-of-pipe,
so a barrier issued right after a dispatch reads as ~0 there; the dispatch
time shows up as the gap before it instead.
"""
import argparse
import collections
import json
import statistics
import sys

KINDS = ("rp", "bar", "wev", "ce", "mcopy")


def kind_of(label):
    if label.startswith("ce_"):
        return "ce"
    return label


def load(path):
    recs = []
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line.startswith("{"):
                continue
            try:
                j = json.loads(line)
            except json.JSONDecodeError:
                continue
            if "ev" in j:
                recs.append(j)
    return recs


def summarise(recs, skip):
    frames = sorted({r["f"] for r in recs})
    keep = set(frames[skip:])
    per = collections.defaultdict(lambda: collections.defaultdict(list))
    frame_tot = collections.defaultdict(lambda: collections.Counter())
    for r in recs:
        if r["f"] not in keep:
            continue
        key = (r["q"], r["cb"] + 1)
        sums = collections.Counter()
        counts = collections.Counter()
        cb_ms = 0.0
        for label, _pass, _start, dt, _eng, *_ in r["ev"]:
            k = kind_of(label)
            if k == "cb":
                cb_ms = dt / 1000.0
                continue
            # rp includes NVK-internal passes (meta clears, resolves and the
            # META_COPY draw, which is also counted under mcopy).
            sums[k] += dt / 1000.0
            counts[k] += 1
        per[key]["cb"].append(cb_ms)
        for k in KINDS:
            per[key][k].append(sums[k])
            per[key]["n_" + k].append(counts[k])
        ft = frame_tot[r["f"]]
        ft["cb"] += cb_ms
        for k in KINDS:
            ft[k] += sums[k]
            ft["n_" + k] += counts[k]
    return per, frame_tot, len(keep)


def load_windows(path):
    out = {}
    with open(path) as f:
        next(f)
        for line in f:
            parts = line.split()
            if len(parts) >= 7 and parts[0].isdigit():
                out[int(parts[0])] = (float(parts[2]), int(parts[6]))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--skip-frames", type=int, default=5)
    ap.add_argument("--windows")
    a = ap.parse_args()

    recs = load(a.log)
    if not recs:
        print("no stamp records in", a.log)
        return 1
    per, frame_tot, nframes = summarise(recs, a.skip_frames)
    win = load_windows(a.windows) if a.windows else {}

    med = lambda v: statistics.median(v) if v else 0.0
    hdr = ("q", "cb", "frames", "cb_ms", "rp_ms", "bar_ms", "wev_ms", "ce_ms",
           "mcopy_ms", "n_rp", "n_bar", "n_wev", "n_ce")
    if win:
        hdr += ("win_ms", "win_rps", "x_win")
    print("frames used: %d (skipped first %d)" % (nframes, a.skip_frames))
    print(" ".join("%8s" % h for h in hdr))
    for key in sorted(per):
        d = per[key]
        row = [key[0], key[1], len(d["cb"]), med(d["cb"]), med(d["rp"]),
               med(d["bar"]), med(d["wev"]), med(d["ce"]), med(d["mcopy"]),
               med(d["n_rp"]), med(d["n_bar"]), med(d["n_wev"]),
               med(d["n_ce"])]
        if win:
            w = win.get(key[1])
            if w:
                row += [w[0], w[1], (row[3] / w[0]) if w[0] else 0.0]
            else:
                row += ["-", "-", "-"]
        out = []
        for v in row:
            if isinstance(v, float):
                out.append("%8.3f" % v)
            else:
                out.append("%8s" % v)
        print(" ".join(out))

    print("\nper-frame medians (ms): ", end="")
    tots = list(frame_tot.values())[-nframes:] if nframes else []
    fields = ["cb"] + list(KINDS) + ["n_" + k for k in KINDS]
    print(", ".join("%s=%.3f" % (k, med([t[k] for t in tots])) for k in fields))
    return 0


if __name__ == "__main__":
    sys.exit(main())
