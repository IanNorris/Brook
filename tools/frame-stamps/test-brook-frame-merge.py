#!/usr/bin/env python3
"""Synthetic-log test for brook-frame-merge.py.

Builds a session with a 4-image FIFO swapchain at a steady 20 ms cadence and
three 80 ms gaps of known cause, then checks the classification, the joins
(inode -> waylandd commit/offer -> Glass latch/present/flip/SAFE -> release ->
Idle), the GPU clock mapping and the drift table.

    python3 tools/frame-stamps/test-brook-frame-merge.py
"""
import importlib.util
import json
import pathlib
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
TOOL = HERE / "brook-frame-merge.py"
MS = 1_000_000
SC = 0x5555
INOS = [101, 102, 103, 104]
GPU_OFF = 7_000_000_000  # GPU timer = CPU + this


def make(tmp):
    nvk, way, gl = [], [], []
    nvk.append({"frame_stamps": 1, "pid": 1, "clock": "monotonic", "t": 0})
    nvk.append({"w": "swapchain", "t": 1, "sc": SC, "mode": "VK_PRESENT_MODE_FIFO_KHR",
                "requested_mode": "VK_PRESENT_MODE_FIFO_KHR", "images": 4, "min_requested": 3,
                "explicit_sync": 0, "xwayland": 1, "sw": 0, "modifiers": 1, "width": 1920,
                "height": 1080, "window": 7, "ino": INOS, "pixmap": [1, 2, 3, 4]})
    way.append({"ev": "hdr", "src": "waylandd", "pid": 2, "t": 0, "frame_mode": "early",
                "frame_min_us": 15000, "period_us": 16667})
    gl.append({"ev": "hdr", "src": "glass", "pid": 3, "t": 0, "latch_ready": 1, "fast_release": 0})
    gl.append({"ev": "latch_mode", "t": 0, "on": 1})
    for k in range(0, 200):
        cpu = 1_000 * MS + k * 100 * MS
        nvk.append({"w": "cal", "cpu0": cpu, "gpu": cpu + 5000 + GPU_OFF, "cpu1": cpu + 10000})

    t = 1_000 * MS
    serial = 0
    commit = 0
    glass_frame = 0
    bad = {10: "starvation", 20: "fifo", 30: "app"}
    img = 0
    for f in range(1, 41):
        gap = 80 * MS if f in bad else 20 * MS
        kind = bad.get(f)
        # present of frame f-1 happened at t; now acquire for frame f
        acq0 = t + 1 * MS
        block = 60 * MS if kind in ("starvation", "fifo") else 0
        acq1 = acq0 + block + 50_000
        img = f % 4
        nvk.append({"w": "acq", "t0": acq0, "t": acq1, "sc": SC, "img": img, "res": 0, "timeout": -1})
        nvk.append({"w": "acq_wait", "t0": acq0 + 10_000, "t": acq1 - 10_000, "sc": SC, "img": img,
                    "how": "pull", "res": 0})
        if kind == "fifo":
            nvk.append({"w": "fifo_wait", "t0": acq0 - 2 * MS, "t": acq1 - 1 * MS, "sc": SC, "img": (f - 1) % 4,
                        "serial": serial})
        if kind in ("starvation", "fifo"):
            nvk.append({"w": "idle", "t": acq1 - 20_000, "sc": SC, "img": img, "serial": max(1, serial - 3), "sent": 3})
        sub = acq1 + 1 * MS if kind != "app" else acq1 + 55 * MS
        nvk.append({"w": "submit", "t0": sub, "t": sub + 100_000, "q": 9, "subs": 1, "cbs": 3, "res": 0})
        g0 = sub + 200_000
        nvk.append({"q": "0.0", "f": f, "cb": 0, "sub": f, "t0": g0 + GPU_OFF, "cpu_ns": sub + 50_000,
                    "t1": g0 + 15 * MS + GPU_OFF, "ev": []})
        pres = t + gap
        nvk.append({"w": "pres", "t0": pres, "t": pres + 300_000, "sc": SC, "img": img, "present_id": 0,
                    "res": 0, "frame": f, "probe_ns": 0})
        serial += 1
        nvk.append({"w": "q_pull", "t": pres + 100_000, "sc": SC, "img": img})
        nvk.append({"w": "send", "t": pres + 200_000, "sc": SC, "img": img, "serial": serial, "msc": serial,
                    "opt": 0, "sent": 3})
        nvk.append({"w": "complete", "t": pres + 16 * MS, "sc": SC, "serial": serial, "msc": serial,
                    "ust": 0, "mode": 1, "kind": 0})
        # waylandd: Xwayland commits the image ~1 ms after the send
        commit += 1
        way.append({"ev": "commit", "t": pres + 1 * MS, "surf": 5, "wm": 42, "xw": 1, "buf": 900 + img,
                    "dev": 1, "ino": INOS[img], "tree_commit": commit, "es": 0, "acq": 0, "rel": 0})
        way.append({"ev": "offer", "t": pres + 1 * MS + 100_000, "wm": 42, "commit": commit, "dev": 1,
                    "ino": INOS[img], "tree_commit": commit})
        glass_frame += 1
        gl.append({"ev": "latch", "t": pres + 3 * MS, "frame": glass_frame, "wm": 42, "commit": commit,
                   "state": "ready", "pending": 0, "dev": 1, "ino": INOS[img]})
        gl.append({"ev": "present", "t0": pres + 8 * MS, "t": pres + 9 * MS, "frame": glass_frame,
                   "serial": glass_frame, "err": 0, "retries": 0})
        gl.append({"ev": "flip", "t": pres + 12 * MS, "arm_t": pres + 9 * MS, "head": 0, "line": 100,
                   "vtotal": 1125, "frame_us": 16667, "lat_us": 3000, "serial": glass_frame, "seq": glass_frame})
        if commit > 1:
            gl.append({"ev": "safe", "t": pres + 12 * MS + 100_000, "frame": glass_frame, "wm": 42,
                       "commit": commit - 1})
            way.append({"ev": "safe", "t": pres + 12 * MS + 200_000, "wm": 42, "commit": commit - 1})
            way.append({"ev": "release", "t": pres + 12 * MS + 300_000, "surf": 5, "buf": 900 + (f - 1) % 4,
                        "dev": 1, "ino": INOS[(f - 1) % 4], "kind": "wl_buffer", "pt": 0})
        t = pres
    # ticks: 16.667 ms free-running clock against 16.6667 ms flips, slight drift
    tk = 1_000 * MS
    while tk < t:
        way.append({"ev": "tick", "t": tk, "due": tk})
        tk += 16_700_000
    nvk.append({"w": "stats", "t": t, "written": 1, "dropped": 0, "helper_runs": 10, "helper_ns": 1000,
                "helper_max_ns": 500, "probe_acq": [40, 4000, 300], "probe_pres": [40, 8000, 400],
                "probe_submit": [40, 2000, 100], "probe_wsi": [100, 5000, 200], "probe_sync_dump": [0, 0, 0]})
    paths = []
    for name, lines in (("nvk.log", nvk), ("way.jsonl", way), ("glass.jsonl", gl)):
        p = tmp / name
        p.write_text("".join(json.dumps(l) + "\n" for l in lines) + '{"torn": ')
        paths.append(p)
    return paths


def main():
    spec = importlib.util.spec_from_file_location("merge", TOOL)
    merge = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(merge)
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        nvk, way, gl = make(d)
        s = merge.Session(merge.load_jsonl(nvk), merge.load_jsonl(way), merge.load_jsonl(gl))
        assert s.sc == SC and s.wm == 42, (s.sc, s.wm)
        assert s.clock.kind == "cal"
        # GPU stamps map back to CPU within the cal bracket
        assert abs(s.clock.to_cpu(2_000 * MS + GPU_OFF) - 2_000 * MS) < 20_000
        gaps = s.gaps(60 * MS)
        assert len(gaps) == 3, len(gaps)
        res = [s.classify(a, b) for a, b in gaps]
        assert [r["class"] for r in res] == ["starvation", "fifo", "app_cpu"], [r["class"] for r in res]
        assert all(r["gpu_idle_ms"] > 50 for r in res), [r["gpu_idle_ms"] for r in res]
        chain = s.release_chain(res[0]["acqs"][0])
        names = [c[0] for c in chain]
        for want in ("wsi idle", "wsi send", "wl commit", "wl offer", "glass latch", "glass present",
                     "glass flip", "glass SAFE", "wl release"):
            assert any(n.startswith(want) for n in names), (want, names)
        drift = s.drift()
        assert len(drift) > 30 and all(0 <= p < 1 for _, p, _ in drift)
        out = d / "out.txt"
        js = d / "gaps.jsonl"
        csv = d / "drift.csv"
        r = subprocess.run([sys.executable, str(TOOL), "--nvk", str(nvk), "--wayland", str(way), "--glass", str(gl),
                            "--json", str(js), "--drift-csv", str(csv)], capture_output=True, text=True, check=True)
        txt = r.stdout
        assert "classes: app_cpu 1, fifo 1, starvation 1" in txt, txt[:2000]
        assert "release chain of img" in txt and "tick phase" in txt
        assert "probe cost: acq n=40 mean 0.10 us" in txt, txt[:800]
        assert len(js.read_text().splitlines()) == 3
        assert csv.read_text().startswith("t_s,phase,period_us")
    print("test-brook-frame-merge: OK (3 gaps classified, release chain joined, drift table)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
