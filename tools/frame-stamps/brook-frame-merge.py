#!/usr/bin/env python3
"""Join BG3 (NVK/X11 WSI), waylandd and Glass stamp logs on one clock.

All three logs carry CLOCK_MONOTONIC ns ("t"). GPU command-buffer stamps
(NVK_BROOK_SYNC_STAMPS) are on the GPU timer and are mapped to CLOCK_MONOTONIC
with the ICD's "cal" samples (Brook GETPARAM 0x42524f4f4b000003), or, without
them, with the lower envelope of (GPU start - CPU submit).

Joins: WSI image -> dma-buf inode (swapchain line) -> waylandd commit/offer
(same inode) -> Glass commit id (offer "commit") -> Glass latch/present/flip;
X Present serial joins WSI send/complete/idle.

For every BG3 present-to-present gap longer than --gap-ms it prints the merged
timeline and classifies the gap:

  starvation   vkAcquireNextImage blocked waiting for an Idle (implicit) or
               a release point (explicit sync) for most of the gap; the
               release chain of the awaited image is printed;
  fifo         the acquire was blocked while the WSI present thread waited
               for a Present CompleteNotify (FIFO) for most of the block;
  app_cpu      neither: the game thread was outside acquire/present
               (app/CPU side; GPU busy share shown, "app_gpu" if the GPU
               was busy for most of the gap).

It also tabulates waylandd's frame-clock tick phase against Glass's head-0
flip raster reference over the session (Fable's drift hypothesis), per
second, and optionally plots it.

usage:
  brook-frame-merge.py --nvk nvk-sync-PID.log [--wayland waylandd.jsonl]
                       [--glass glass.jsonl] [--gap-ms 60] [--limit 10]
                       [--sc HANDLE] [--wm ID] [--drift-csv out.csv]
                       [--plot out.png] [--json out.json] [--summary-only]
"""
import argparse
import bisect
import collections
import json
import math
import sys

NOMINAL_NS = 16_666_667


# --------------------------------------------------------------------------
# loading

def load_jsonl(path):
    out = []
    if not path:
        return out
    with open(path, "r", errors="replace") as f:
        for n, line in enumerate(f, 1):
            line = line.strip()
            if not line or line[0] != "{":
                continue
            try:
                out.append(json.loads(line))
            except json.JSONDecodeError:
                # a log cut mid-line by a kill: skip the torn line
                continue
    return out


class GpuClock:
    """GPU timer ns -> CLOCK_MONOTONIC ns."""

    def __init__(self, cals, cbs):
        self.kind = "none"
        self.pts = []  # (gpu, offset = gpu - cpu_mid)
        for c in cals:
            if c.get("gpu") and c.get("cpu0") and c.get("cpu1"):
                mid = (c["cpu0"] + c["cpu1"]) // 2
                self.pts.append((c["gpu"], c["gpu"] - mid, c["cpu1"] - c["cpu0"]))
        self.pts.sort()
        if self.pts:
            self.kind = "cal"
            self.gpus = [p[0] for p in self.pts]
            self.err_ns = max(p[2] for p in self.pts) // 2
            return
        # lower envelope: a CB cannot start on the GPU before its submit
        offs = [cb["t0"] - cb["cpu_ns"] for cb in cbs if cb.get("cpu_ns") and cb.get("t0")]
        if offs:
            self.kind = "envelope"
            self.off = min(offs)
            self.err_ns = None

    def to_cpu(self, g):
        if self.kind == "cal":
            i = bisect.bisect_left(self.gpus, g)
            if i <= 0:
                off = self.pts[0][1]
            elif i >= len(self.pts):
                off = self.pts[-1][1]
            else:
                (g0, o0, _), (g1, o1, _) = self.pts[i - 1], self.pts[i]
                off = o0 + (o1 - o0) * (g - g0) / max(1, g1 - g0)
            return int(g - off)
        if self.kind == "envelope":
            return int(g - self.off)
        return None


def union_intervals(iv):
    iv = sorted(iv)
    out = []
    for a, b in iv:
        if out and a <= out[-1][1]:
            out[-1][1] = max(out[-1][1], b)
        else:
            out.append([a, b])
    return out


def overlap(iv_sorted, a, b):
    """Total overlap of sorted disjoint intervals with [a, b]."""
    tot = 0
    i = bisect.bisect_left([x[1] for x in iv_sorted], a) if iv_sorted else 0
    while i < len(iv_sorted) and iv_sorted[i][0] < b:
        lo, hi = max(a, iv_sorted[i][0]), min(b, iv_sorted[i][1])
        if hi > lo:
            tot += hi - lo
        i += 1
    return tot


class Session:
    def __init__(self, nvk, way, glass, sc=None, wm=None):
        self.nvk_lines = nvk
        self.way = way
        self.glass = glass
        self.ev = collections.defaultdict(list)  # "w" kind -> list
        self.cbs = []
        self.swapchains = []
        for l in nvk:
            w = l.get("w")
            if w == "swapchain":
                self.swapchains.append(l)
            elif w:
                self.ev[w].append(l)
            elif "q" in l and "t0" in l and "ev" in l:
                self.cbs.append(l)
        for k in self.ev:
            self.ev[k].sort(key=lambda e: e.get("t", 0))
        self.clock = GpuClock(self.ev.get("cal", []), self.cbs)
        busy = []
        for cb in self.cbs:
            t1 = cb.get("t1", cb["t0"])
            a, b = self.clock.to_cpu(cb["t0"]), self.clock.to_cpu(t1)
            if a is not None and b is not None and b >= a:
                busy.append((a, b))
        self.gpu_busy = union_intervals(busy)

        # chosen swapchain: most presents
        pres_by_sc = collections.Counter(e["sc"] for e in self.ev.get("pres", []))
        self.sc = sc if sc is not None else (pres_by_sc.most_common(1)[0][0] if pres_by_sc else None)
        self.sc_info = None
        for s in self.swapchains:
            if s["sc"] == self.sc:
                self.sc_info = s
        self.pres = [e for e in self.ev.get("pres", []) if e["sc"] == self.sc]
        self.acq = [e for e in self.ev.get("acq", []) if e["sc"] == self.sc]
        self.acq_wait = [e for e in self.ev.get("acq_wait", []) if e["sc"] == self.sc]
        self.fifo = [e for e in self.ev.get("fifo_wait", []) if e["sc"] == self.sc]
        self.fifo_iv = union_intervals([(e["t0"], e["t"]) for e in self.fifo])
        self.send = [e for e in self.ev.get("send", []) if e["sc"] == self.sc]
        self.complete = [e for e in self.ev.get("complete", []) if e["sc"] == self.sc]
        self.idle = [e for e in self.ev.get("idle", []) if e["sc"] == self.sc]
        self.submits = self.ev.get("submit", [])
        self.send_by_serial = {e["serial"]: e for e in self.send}
        self.complete_by_serial = {e["serial"]: e for e in self.complete}
        self.ino = {}
        if self.sc_info:
            for i, ino in enumerate(self.sc_info.get("ino", [])):
                if ino:
                    self.ino[i] = ino
        inos = set(self.ino.values())

        # waylandd
        self.w = collections.defaultdict(list)
        for l in way:
            if "ev" in l:
                self.w[l["ev"]].append(l)
        for k in self.w:
            self.w[k].sort(key=lambda e: e.get("t", 0))
        # BG3's window: the wm whose commits carry the swapchain's inodes
        self.wm = wm
        if self.wm is None and inos:
            c = collections.Counter(e.get("wm") for e in self.w.get("commit", []) + self.w.get("offer", [])
                                    if e.get("ino") in inos and e.get("wm"))
            if c:
                self.wm = c.most_common(1)[0][0]
        if self.wm is None:
            c = collections.Counter(e.get("wm") for e in self.w.get("offer", []) if e.get("wm"))
            if c:
                self.wm = c.most_common(1)[0][0]
        self.commits = [e for e in self.w.get("commit", []) if self._mine(e, inos)]
        self.offers = [e for e in self.w.get("offer", []) if self._mine(e, inos)]
        self.wl_release = [e for e in self.w.get("release", []) if self._mine(e, inos)]
        self.ticks = self.w.get("tick", [])
        self.cbsent = [e for e in self.w.get("cb", []) if self.wm is None or e.get("wm") in (self.wm, None, 0)]
        self.w_safe = [e for e in self.w.get("safe", []) if self.wm is None or e.get("wm") == self.wm]
        self.w_pres = [e for e in self.w.get("presented", []) if self.wm is None or e.get("wm") == self.wm]

        # Glass
        self.g = collections.defaultdict(list)
        for l in glass:
            if "ev" in l:
                self.g[l["ev"]].append(l)
        for k in self.g:
            self.g[k].sort(key=lambda e: e.get("t", 0))
        self.latch = [e for e in self.g.get("latch", []) if self.wm is None or e.get("wm") == self.wm]
        self.gpresent = self.g.get("present", [])
        self.flips = [e for e in self.g.get("flip", []) if e.get("head", 0) == 0]
        self.g_safe = [e for e in self.g.get("safe", []) if self.wm is None or e.get("wm") == self.wm]
        self.g_presented = [e for e in self.g.get("presented", []) if self.wm is None or e.get("wm") == self.wm]
        self.latch_mode = self.g.get("latch_mode", [])

    def _mine(self, e, inos):
        if self.wm is not None and e.get("wm") not in (None, 0):
            return e.get("wm") == self.wm
        return not inos or e.get("ino") in inos

    # ----------------------------------------------------------------------
    def latch_on_at(self, t):
        on = None
        for e in self.latch_mode:
            if e["t"] <= t:
                on = e.get("on")
            else:
                break
        return on

    def gaps(self, gap_ns):
        out = []
        for i in range(1, len(self.pres)):
            a, b = self.pres[i - 1], self.pres[i]
            if b["t0"] - a["t0"] > gap_ns:
                out.append((a, b))
        return out

    def first_after(self, lst, t, pred=lambda e: True, key="t", limit_ns=None):
        for e in lst:
            if e.get(key, 0) >= t and pred(e):
                if limit_ns is not None and e[key] - t > limit_ns:
                    return None
                return e
        return None

    def last_before(self, lst, t, pred=lambda e: True, key="t"):
        best = None
        for e in lst:
            if e.get(key, 0) > t:
                break
            if pred(e):
                best = e
        return best

    def classify(self, a, b):
        """Gap between presents a and b (entry times)."""
        g0, g1 = a["t0"], b["t0"]
        gap = g1 - g0
        acqs = [e for e in self.acq if e["t"] > g0 and e["t0"] < g1]
        acq_block = sum(min(e["t"], g1) - max(e["t0"], g0) for e in acqs)
        pres_block = min(a["t"], g1) - g0
        fifo_ov = sum(overlap(self.fifo_iv, max(e["t0"], g0), min(e["t"], g1)) for e in acqs)
        gpu = overlap(self.gpu_busy, g0, g1) if self.gpu_busy else None
        subs = [e for e in self.submits if g0 <= e["t0"] < g1]
        if acq_block >= 0.5 * gap:
            cls = "fifo" if fifo_ov >= 0.5 * acq_block else "starvation"
        elif gpu is not None and gpu >= 0.5 * gap:
            cls = "app_gpu"
        else:
            cls = "app_cpu"
        return {
            "t": g0, "gap_ms": gap / 1e6, "class": cls,
            "acq_block_ms": acq_block / 1e6, "fifo_overlap_ms": fifo_ov / 1e6,
            "present_call_ms": pres_block / 1e6,
            "gpu_busy_ms": None if gpu is None else gpu / 1e6,
            "gpu_idle_ms": None if gpu is None else (gap - gpu) / 1e6,
            "submits": len(subs), "frame": b.get("frame"),
            "latch_on": self.latch_on_at(g0), "acqs": acqs,
        }

    def release_chain(self, acq):
        """Why the image returned by a blocking acquire was late."""
        img = acq.get("img", -1)
        if img is None or img < 0:
            return []
        chain = []
        idle = self.last_before(self.idle, acq["t"] + 1, lambda e: e.get("img") == img)
        if idle and idle["t"] < acq["t0"] - 5 * NOMINAL_NS:
            idle = None   # an old Idle: not what this acquire waited for
        if idle:
            chain.append(("wsi idle img%d serial %d" % (img, idle["serial"]), idle["t"]))
            snd = self.send_by_serial.get(idle["serial"])
        else:
            snd = self.last_before(self.send, acq["t0"], lambda e: e.get("img") == img)
        if not snd:
            return chain
        chain.append(("wsi send img%d serial %d" % (img, snd["serial"]), snd["t"]))
        comp = self.complete_by_serial.get(snd["serial"])
        if comp:
            chain.append(("wsi complete serial %d msc %d" % (snd["serial"], comp["msc"]), comp["t"]))
        ino = self.ino.get(img)
        lim = 500_000_000
        cm = self.first_after(self.commits, snd["t"], lambda e: e.get("ino") == ino, limit_ns=lim) if ino else None
        if cm:
            chain.append(("wl commit ino %s (this image)" % ino, cm["t"]))
            nxt = self.first_after(self.commits, cm["t"] + 1, lambda e: e.get("ino") != ino, limit_ns=lim)
            of = self.first_after(self.offers, cm["t"], lambda e: e.get("ino") == ino, limit_ns=lim)
            if of:
                chain.append(("wl offer commit %s" % of.get("commit"), of["t"]))
            if nxt:
                chain.append(("wl commit ino %s (superseding)" % nxt.get("ino"), nxt["t"]))
                ofn = self.first_after(self.offers, nxt["t"], lambda e: e.get("ino") == nxt.get("ino"), limit_ns=lim)
                if ofn:
                    chain.append(("wl offer commit %s (superseding)" % ofn.get("commit"), ofn["t"]))
                    ln = self.first_after(self.latch, ofn["t"], lambda e: e.get("commit") == ofn.get("commit")
                                          and e.get("state") in ("ready", "current", "inflight", "unready_first", "unready_selected"),
                                          limit_ns=lim)
                    if ln:
                        chain.append(("glass latch %s frame %s" % (ln.get("state"), ln.get("frame")), ln["t"]))
                        gp = self.first_after(self.gpresent, ln["t"], lambda e: e.get("frame") == ln.get("frame"), limit_ns=lim)
                        if gp:
                            chain.append(("glass present frame %s serial %s" % (gp.get("frame"), gp.get("serial")), gp["t"]))
                            fl = None
                            if gp.get("serial"):
                                fl = self.first_after(self.flips, gp["t0"], lambda e: e.get("serial") == gp["serial"], limit_ns=lim)
                            if not fl:
                                fl = self.first_after(self.flips, gp["t"], limit_ns=lim)
                            if fl:
                                chain.append(("glass flip head0 line %s" % fl.get("line"), fl["t"]))
            if of:
                sf = self.first_after(self.g_safe, cm["t"], lambda e: e.get("commit") == of.get("commit"), limit_ns=lim)
                if sf:
                    chain.append(("glass SAFE commit %s" % of.get("commit"), sf["t"]))
                wsf = self.first_after(self.w_safe, cm["t"], lambda e: e.get("commit") == of.get("commit"), limit_ns=lim)
                if wsf:
                    chain.append(("wl got SAFE commit %s" % of.get("commit"), wsf["t"]))
            rl = self.first_after(self.wl_release, cm["t"], lambda e: e.get("ino") == ino, limit_ns=lim)
            if rl:
                chain.append(("wl release %s ino %s" % (rl.get("kind"), ino), rl["t"]))
        chain.sort(key=lambda x: x[1])
        return chain

    def timeline(self, a, b, margin_ns=5_000_000):
        lo, hi = a["t0"] - margin_ns, b["t"] + margin_ns
        rows = []

        def add(t, src, text):
            if t is not None and lo <= t <= hi:
                rows.append((t, src, text))

        for e in self.pres:
            add(e["t0"], "bg3", "present img%d enter (frame %s)" % (e["img"], e.get("frame")))
            add(e["t"], "bg3", "present img%d return res %d" % (e["img"], e["res"]))
        for e in self.acq:
            add(e["t0"], "bg3", "acquire enter")
            add(e["t"], "bg3", "acquire -> img%d after %.2f ms" % (e["img"], (e["t"] - e["t0"]) / 1e6))
        for e in self.acq_wait:
            if e["t"] - e["t0"] > 200_000:
                add(e["t"], "wsi", "acquire waited %.2f ms on %s" % ((e["t"] - e["t0"]) / 1e6, e["how"]))
        for e in self.submits:
            add(e["t0"], "bg3", "submit %d cbs" % e.get("cbs", 0))
        for e in self.ev.get("q_pull", []):
            if e["sc"] == self.sc:
                add(e["t"], "wsi", "present thread took img%d" % e["img"])
        for e in self.ev.get("q_fence", []):
            if e["sc"] == self.sc:
                add(e["t"], "wsi", "present thread fence wait %.2f ms img%d" % ((e["t"] - e["t0"]) / 1e6, e["img"]))
        for e in self.send:
            add(e["t"], "wsi", "PresentPixmap img%d serial %d msc %d" % (e["img"], e["serial"], e["msc"]))
        for e in self.fifo:
            add(e["t"], "wsi", "FIFO waited %.2f ms for Complete (serial %d)" % ((e["t"] - e["t0"]) / 1e6, e["serial"]))
        for e in self.complete:
            add(e["t"], "x", "CompleteNotify serial %d msc %d mode %d" % (e["serial"], e["msc"], e["mode"]))
        for e in self.idle:
            add(e["t"], "x", "IdleNotify img%d serial %d" % (e["img"], e["serial"]))
        for e in self.commits:
            add(e["t"], "wl", "commit ino %s buf %s" % (e.get("ino"), e.get("buf")))
        for e in self.offers:
            add(e["t"], "wl", "offer commit %s ino %s" % (e.get("commit"), e.get("ino")))
        for e in self.cbsent:
            add(e["t"], "wl", "frame callback (%s)" % e.get("reason"))
        for e in self.ticks:
            add(e["t"], "wl", "tick")
        for e in self.wl_release:
            add(e["t"], "wl", "release %s ino %s" % (e.get("kind"), e.get("ino")))
        for e in self.latch:
            add(e["t"], "glass", "latch %s commit %s (pending %s) frame %s" %
                (e.get("state"), e.get("commit"), e.get("pending"), e.get("frame")))
        for e in self.g.get("fence", []):
            add(e["t"], "glass", "fence done frame %s (waited %s us)" % (e.get("frame"), e.get("wait_us")))
        for e in self.gpresent:
            add(e["t"], "glass", "present frame %s serial %s retries %s" % (e.get("frame"), e.get("serial"), e.get("retries")))
        for e in self.flips:
            add(e["t"], "disp", "head0 flip done line %s lat %s us serial %s" % (e.get("line"), e.get("lat_us"), e.get("serial")))
        for e in self.g_safe:
            add(e["t"], "glass", "SAFE commit %s" % e.get("commit"))
        for e in self.g_presented:
            add(e["t"], "glass", "PRESENTED commit %s" % e.get("commit"))
        for a2, b2 in self.gpu_busy:
            if b2 >= lo and a2 <= hi:
                add(max(a2, lo), "gpu", "busy %.2f ms" % ((b2 - a2) / 1e6))
        rows.sort(key=lambda r: r[0])
        return rows

    # ----------------------------------------------------------------------
    def drift(self):
        """waylandd tick phase against the head-0 raster (flip line -> frame start)."""
        refs = []
        for f in self.flips:
            fu, vt, line = f.get("frame_us"), f.get("vtotal"), f.get("line")
            if fu and vt and line is not None:
                refs.append((f["t"] - int(line * fu * 1000 / vt), fu * 1000))
            elif fu:
                refs.append((f["t"], fu * 1000))
        refs.sort()
        rows = []
        if not refs or not self.ticks:
            return rows
        rts = [r[0] for r in refs]
        for tk in self.ticks:
            t = tk["t"]
            i = bisect.bisect_right(rts, t) - 1
            if i < 0:
                i = 0
            ref, per = refs[i]
            if abs(t - ref) > 2_000_000_000:
                continue
            ph = ((t - ref) % per) / per   # 0..1 of a frame after the raster start
            rows.append((t, ph, per))
        return rows


def circ_mean(phs):
    s = sum(math.sin(2 * math.pi * p) for p in phs)
    c = sum(math.cos(2 * math.pi * p) for p in phs)
    return (math.atan2(s, c) / (2 * math.pi)) % 1.0, math.hypot(s, c) / max(1, len(phs))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--nvk", required=True, help="NVK stamp log (NVK_BROOK_SYNC_STAMPS_OUT)")
    ap.add_argument("--wayland", help="waylandd stamp log (/tmp/brook-stamps-waylandd-*.jsonl)")
    ap.add_argument("--glass", help="Glass stamp log (/tmp/brook-stamps-glass-*.jsonl)")
    ap.add_argument("--gap-ms", type=float, default=60.0)
    ap.add_argument("--limit", type=int, default=10, help="gaps to print in full (0 = all)")
    ap.add_argument("--sc", type=int, help="swapchain handle (default: most presents)")
    ap.add_argument("--wm", type=int, help="BG3 window wm id (default: joined by inode)")
    ap.add_argument("--from-s", type=float, help="only gaps after this many s from the first present")
    ap.add_argument("--to-s", type=float)
    ap.add_argument("--drift-csv")
    ap.add_argument("--plot")
    ap.add_argument("--json", help="write per-gap classification JSON lines")
    ap.add_argument("--summary-only", action="store_true")
    args = ap.parse_args(argv)

    s = Session(load_jsonl(args.nvk), load_jsonl(args.wayland), load_jsonl(args.glass), args.sc, args.wm)
    out = sys.stdout
    if not s.pres:
        print("no vkQueuePresentKHR stamps (NVK_BROOK_FRAME_STAMPS/SYNC_STAMPS off?)", file=out)
        return 1
    t_first = s.pres[0]["t0"]
    info = s.sc_info or {}
    print("swapchain %s: mode %s (requested %s) images %s (min requested %s) explicit_sync %s xwayland %s %sx%s inodes %s" % (
        s.sc, info.get("mode"), info.get("requested_mode"), info.get("images"), info.get("min_requested"),
        info.get("explicit_sync"), info.get("xwayland"), info.get("width"), info.get("height"), info.get("ino")), file=out)
    for m in s.ev.get("mode_change", []):
        print("  present mode change at %.3f s: %s -> %s" % ((m["t"] - t_first) / 1e9, m["from"], m["to"]), file=out)
    print("gpu clock: %s%s; %d CB records, %d presents, %d acquires; waylandd wm %s (%d commits, %d ticks); glass %d frames, %d flips" % (
        s.clock.kind, "" if s.clock.err_ns is None else " (+-%.1f us)" % (s.clock.err_ns / 1e3),
        len(s.cbs), len(s.pres), len(s.acq), s.wm, len(s.commits), len(s.ticks),
        len(s.gpresent), len(s.flips)), file=out)
    stats = s.ev.get("stats", [])
    if stats:
        st = stats[-1]
        def pc(name):
            v = st.get("probe_" + name)
            return "%s n=%d mean %.2f us max %.1f us" % (name, v[0], v[1] / max(1, v[0]) / 1e3, v[2] / 1e3) if v and v[0] else name + " -"
        print("probe cost: %s; %s; %s; %s; %s; helper %d runs mean %.2f ms max %.2f ms; dropped %d" % (
            pc("acq"), pc("pres"), pc("submit"), pc("wsi"), pc("sync_dump"), st["helper_runs"],
            st["helper_ns"] / max(1, st["helper_runs"]) / 1e6, st["helper_max_ns"] / 1e6, st["dropped"]), file=out)

    gaps = s.gaps(int(args.gap_ms * 1e6))
    if args.from_s is not None:
        gaps = [g for g in gaps if (g[0]["t0"] - t_first) / 1e9 >= args.from_s]
    if args.to_s is not None:
        gaps = [g for g in gaps if (g[0]["t0"] - t_first) / 1e9 <= args.to_s]
    session_s = (s.pres[-1]["t0"] - t_first) / 1e9
    print("\n%d presents over %.1f s (%.1f fps); %d gaps > %.0f ms" % (
        len(s.pres), session_s, len(s.pres) / max(1e-9, session_s), len(gaps), args.gap_ms), file=out)

    results = [s.classify(a, b) for a, b in gaps]
    by = collections.Counter(r["class"] for r in results)
    by_latch = collections.Counter((r["latch_on"], r["class"]) for r in results)
    print("classes: " + ", ".join("%s %d" % kv for kv in sorted(by.items())), file=out)
    if any(k[0] is not None for k in by_latch):
        print("by latch mode: " + ", ".join("latch=%s %s %d" % (k[0], k[1], v) for k, v in sorted(by_latch.items(), key=str)), file=out)
    if results and results[0]["gpu_idle_ms"] is not None:
        idle = [r["gpu_idle_ms"] for r in results]
        print("gpu idle in long gaps: mean %.1f ms, max %.1f ms" % (sum(idle) / len(idle), max(idle)), file=out)

    if args.json:
        with open(args.json, "w") as f:
            for r in results:
                d = {k: v for k, v in r.items() if k != "acqs"}
                d["t_s"] = (r["t"] - t_first) / 1e9
                f.write(json.dumps(d) + "\n")

    if not args.summary_only:
        shown = results if args.limit == 0 else results[:args.limit]
        for (a, b), r in zip(gaps, shown):
            print("\n=== gap %.1f ms at %.3f s (frame %s, latch %s): %s ===" % (
                r["gap_ms"], (a["t0"] - t_first) / 1e9, r["frame"], r["latch_on"], r["class"].upper()), file=out)
            print("    acquire blocked %.1f ms (fifo overlap %.1f ms), present call %.1f ms, gpu busy %s ms, idle %s ms, submits %d" % (
                r["acq_block_ms"], r["fifo_overlap_ms"], r["present_call_ms"],
                "?" if r["gpu_busy_ms"] is None else "%.1f" % r["gpu_busy_ms"],
                "?" if r["gpu_idle_ms"] is None else "%.1f" % r["gpu_idle_ms"], r["submits"]), file=out)
            for t, src, text in s.timeline(a, b):
                print("  %+9.2f  %-5s %s" % ((t - a["t0"]) / 1e6, src, text), file=out)
            for acq in r["acqs"]:
                if acq["t"] - acq["t0"] < 2_000_000:
                    continue
                chain = s.release_chain(acq)
                if chain:
                    print("  release chain of img%d (acquire %.1f ms):" % (acq["img"], (acq["t"] - acq["t0"]) / 1e6), file=out)
                    for text, t in chain:
                        print("    %+9.2f  %s" % ((t - a["t0"]) / 1e6, text), file=out)

    # drift: tick phase vs head-0 raster
    rows = s.drift()
    if rows:
        print("\nwaylandd tick phase against head-0 raster start (0 = frame start, per second):", file=out)
        print("  %6s %7s %6s %8s %6s %6s %5s" % ("t_s", "ticks", "phase", "spread", "flips", "gaps", "latch"), file=out)
        gap_s = collections.Counter(int((r["t"] - t_first) / 1e9) for r in results)
        flip_s = collections.Counter(int((f["t"] - t_first) / 1e9) for f in s.flips)
        per = collections.defaultdict(list)
        for t, ph, _ in rows:
            per[int((t - t_first) / 1e9)].append(ph)
        for sec in sorted(per):
            m, r = circ_mean(per[sec])
            print("  %6d %7d %6.3f %8.3f %6d %6d %5s" % (sec, len(per[sec]), m, 1 - r, flip_s.get(sec, 0),
                                                       gap_s.get(sec, 0), s.latch_on_at(t_first + sec * 1_000_000_000)), file=out)
        if args.drift_csv:
            with open(args.drift_csv, "w") as f:
                f.write("t_s,phase,period_us\n")
                for t, ph, per_ns in rows:
                    f.write("%.6f,%.4f,%.1f\n" % ((t - t_first) / 1e9, ph, per_ns / 1e3))
        if args.plot:
            try:
                import matplotlib
                matplotlib.use("Agg")
                import matplotlib.pyplot as plt
            except ImportError:
                print("(matplotlib not available: no plot)", file=out)
            else:
                fig, ax = plt.subplots(2, 1, figsize=(12, 6), sharex=True)
                ax[0].plot([(t - t_first) / 1e9 for t, _, _ in rows], [p for _, p, _ in rows], ",", alpha=0.6)
                ax[0].set_ylabel("tick phase (frames)")
                ax[0].set_ylim(0, 1)
                ax[1].plot([(p["t0"] - t_first) / 1e9 for p in s.pres[1:]],
                           [(b["t0"] - a["t0"]) / 1e6 for a, b in zip(s.pres, s.pres[1:])], ",")
                ax[1].axhline(args.gap_ms, color="grey", lw=0.5)
                ax[1].set_ylabel("BG3 present interval (ms)")
                ax[1].set_xlabel("s from first present")
                for m in s.latch_mode:
                    for a_ in ax:
                        a_.axvline((m["t"] - t_first) / 1e9, color="red" if m.get("on") else "black", lw=0.8)
                fig.tight_layout()
                fig.savefig(args.plot, dpi=110)
                print("plot -> %s" % args.plot, file=out)
    elif s.ticks or s.flips:
        print("\n(no drift table: need both waylandd ticks and Glass flips with frame_us)", file=out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
