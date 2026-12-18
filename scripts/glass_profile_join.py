#!/usr/bin/env python3
"""Split each Glass job into its passes.

usage: join.py TIMELINE.json RSTATS.json
TIMELINE: `bridge hardware nv-gsp glass timeline` output (rows [channel, seq, cpu_submit, begin, end], PTIMER ns).
RSTATS:   /tmp/brook-desktop-stats.json from the same moment (needs the glass_frames key, claude/glass-profile).
A renderer frame belongs to the kernel row whose [begin, end] contains its first and last GPU timestamps
(same clock). Per job: pre = begin -> first timestamp (front end reached the job until the command buffer's
TOP_OF_PIPE stamp: semaphore waits, channel switch, contention), the four renderer phases, and
post = last timestamp -> end (the WFI and the semaphore release)."""
import json, sys

def pct(v, q):
    v = sorted(v); return v[min(len(v) - 1, int(q * len(v)))] if v else 0

tl = json.load(open(sys.argv[1])); st = json.load(open(sys.argv[2]))
frames = (st.get('glass_frames') or {}).get('rows') or []
out = []
for ch, seq, sub, begin, end in tl['rows']:
    f = next((f for f in frames if begin <= f[1] and f[2] <= end), None)
    if not f: continue
    _, start, stop, up, at, dr, outp, px, regions = f
    out.append(dict(seq=seq, queue=(begin - sub) // 1000, dur=(end - begin) // 1000, pre=(start - begin) // 1000,
                    upload=up, atlas=at, draw=dr, output=outp, post=(end - stop) // 1000, mpix=px / 1e6,
                    regions=regions, out_gbs=round(px * 8 / outp / 1000, 1) if outp else 0))
print(f"joined {len(out)} of {len(tl['rows'])} timeline rows with {len(frames)} renderer frames")
cols = ['queue', 'dur', 'pre', 'upload', 'atlas', 'draw', 'output', 'post', 'mpix', 'out_gbs']
for name, sel in (('all', out), ('uncontended (queue<50us)', [r for r in out if r['queue'] < 50]),
                  ('contended (queue>=50us)', [r for r in out if r['queue'] >= 50])):
    if not sel: continue
    print(f"{name}: n={len(sel)}  " + '  '.join(f"{c} p50={pct([r[c] for r in sel], .5)} p95={pct([r[c] for r in sel], .95)}" for c in cols))
for r in out[:12]: print(r)
