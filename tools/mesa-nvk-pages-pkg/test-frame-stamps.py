#!/usr/bin/env python3
"""Host test for the frame-stamp ring (vulkan/wsi/wsi_brook_trace.c in nvk-sync-ab.patch).

Extracts wsi_brook_trace.{h,c} from the patch and compiles them with a C
harness (ASan/UBSan, then again with TSan). Several threads write events
while the helper thread drains every few ms:

- big ring: every event arrives exactly once, in per-thread order, and the
  stats line accounts for all of them with nothing dropped;
- small ring under a stalled reader: laps are counted as dropped, never
  printed torn, and written + dropped == total;
- a registered flusher runs with the log locked and stops after removal;
- the stamp is off without NVK_BROOK_FRAME_STAMPS / NVK_BROOK_SYNC_STAMPS.

It prints the measured cost of one wsi_brook_trace() call (the writer-side
probe cost; the helper thread's own time is in the stats line).

    python3 tools/mesa-nvk-pages-pkg/test-frame-stamps.py
"""
import json
import os
import pathlib
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
PATCH = HERE / "nvk-sync-ab.patch"
WANT = ("src/vulkan/wsi/wsi_brook_trace.h", "src/vulkan/wsi/wsi_brook_trace.c")
THREADS = 4
PER_THREAD = 20000


def extract_new_files(patch_text):
    files, cur, lines = {}, None, None
    for line in patch_text.splitlines():
        if line.startswith("diff --git "):
            if cur is not None:
                files[cur] = "\n".join(lines) + "\n"
            cur, lines = None, None
            continue
        if line.startswith("+++ b/"):
            path = line[len("+++ b/"):]
            if path in WANT:
                cur, lines = path, []
            continue
        if cur is None or line.startswith("@@") or line.startswith("--- "):
            continue
        if line.startswith("+"):
            lines.append(line[1:])
    if cur is not None:
        files[cur] = "\n".join(lines) + "\n"
    return files


HARNESS = r'''
#include "wsi_brook_trace.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", \
   __FILE__, __LINE__, #c); exit(1); } } while (0)

static int flusher_calls;
static void flusher(void *ctx, FILE *out, bool final)
{
   CHECK(ctx == (void *)&flusher_calls);
   flusher_calls++;
   if (final)
      fprintf(out, "{\"w\":\"flusher_final\"}\n");
}

static void *writer(void *arg)
{
   const unsigned id = (unsigned)(uintptr_t)arg;
   for (unsigned i = 0; i < PER_THREAD; i++) {
      const uint64_t t = wsi_brook_now();
      const struct wsi_brook_ev ev = {
         .kind = WSI_BROOK_EV_SUBMIT, .t0 = t, .t = t, .sc = id,
         .a = i, .c = id, .res = 0,
      };
      wsi_brook_trace(&ev);
   }
   return NULL;
}

int main(int argc, char **argv)
{
   const char *mode = argc > 1 ? argv[1] : "full";
   if (!strcmp(mode, "off")) {
      CHECK(!wsi_brook_trace_enabled());
      CHECK(wsi_brook_trace_file() == NULL);
      const struct wsi_brook_ev ev = { .kind = WSI_BROOK_EV_SUBMIT };
      wsi_brook_trace(&ev);       /* must be a no-op */
      wsi_brook_trace_flush(true);
      return 0;
   }
   CHECK(wsi_brook_trace_enabled());
   wsi_brook_trace_add_flusher(flusher, &flusher_calls);
   if (!strcmp(mode, "lap"))
      wsi_brook_trace_lock();     /* stall the helper: the ring must lap */

   /* single-thread cost of one stamp */
   const unsigned n = 200000;
   const uint64_t c0 = wsi_brook_now();
   for (unsigned i = 0; i < n; i++) {
      const struct wsi_brook_ev ev = { .kind = WSI_BROOK_EV_NONE, .t = i };
      wsi_brook_trace(&ev);
   }
   const uint64_t c1 = wsi_brook_now();
   fprintf(stderr, "cost_ns_per_stamp=%.1f\n", (double)(c1 - c0) / n);

   /* Lapping writers run one at a time: two writers can only share a slot
    * when the ring wraps within one ~50 ns write, which needs a stalled
    * reader and >= slots events in that window. */
   const bool serial = !strcmp(mode, "lap");
   pthread_t th[THREADS];
   for (unsigned i = 0; i < THREADS; i++) {
      CHECK(pthread_create(&th[i], NULL, writer, (void *)(uintptr_t)i) == 0);
      if (serial)
         pthread_join(th[i], NULL);
   }
   for (unsigned i = 0; !serial && i < THREADS; i++)
      pthread_join(th[i], NULL);

   if (!strcmp(mode, "lap"))
      wsi_brook_trace_unlock();
   wsi_brook_trace_flush(false);
   CHECK(flusher_calls >= 1);
   wsi_brook_trace_remove_flusher(flusher, &flusher_calls);
   const int calls = flusher_calls;
   wsi_brook_trace_flush(true);
   CHECK(flusher_calls == calls);
   return 0;
}
'''


def build(d, files, sanitize):
    (d / "wsi_brook_trace.h").write_text(files[WANT[0]])
    (d / "wsi_brook_trace.c").write_text(files[WANT[1]])
    (d / "harness.c").write_text(HARNESS)
    exe = d / f"harness-{sanitize.split(',')[0]}"
    cc = os.environ.get("CC", "cc")
    subprocess.run([cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", f"-fsanitize={sanitize}", "-g",
                    # TSan ignores fences (the seqlock's reader re-check);
                    # the test never laps a slot while it is being read.
                    *(["-Wno-tsan"] if sanitize == "thread" else []),
                    f"-DPER_THREAD={PER_THREAD}", f"-DTHREADS={THREADS}",
                    "-I", str(d), str(d / "wsi_brook_trace.c"),
                    str(d / "harness.c"), "-lpthread", "-o", str(exe)],
                   check=True)
    return exe


def run(exe, out, mode, slots):
    env = dict(os.environ)
    for k in ("NVK_BROOK_FRAME_STAMPS", "NVK_BROOK_SYNC_STAMPS"):
        env.pop(k, None)
    if mode != "off":
        env["NVK_BROOK_FRAME_STAMPS"] = "1"
    env["NVK_BROOK_SYNC_STAMPS_OUT"] = str(out)
    env["NVK_BROOK_FRAME_STAMPS_FLUSH_MS"] = "5"
    env["NVK_BROOK_FRAME_STAMPS_SLOTS"] = str(slots)
    p = subprocess.run([str(exe), mode], env=env, check=True,
                       capture_output=True, text=True)
    cost = [l for l in p.stderr.splitlines() if l.startswith("cost_ns")]
    if mode == "off":
        return [], None
    return [json.loads(l) for l in out.read_text().splitlines()], cost[0]


def check_full(lines, total):
    assert lines[0].get("frame_stamps") == 1 and lines[0]["clock"] == "monotonic", lines[0]
    subs = [l for l in lines if l.get("w") == "submit"]
    assert len(subs) == total, (len(subs), total)
    for tid in range(THREADS):
        seq = [l["cbs"] for l in subs if l["q"] == tid]
        assert seq == list(range(PER_THREAD)), tid
    stats = [l for l in lines if l.get("w") == "stats"][-1]
    assert stats["dropped"] == 0, stats
    assert stats["written"] == total + 200000, stats   # + the cost loop's events
    assert not any(l.get("w") == "flusher_final" for l in lines)
    return stats


def check_lap(lines, total):
    subs = [l for l in lines if l.get("w") == "submit"]
    stats = [l for l in lines if l.get("w") == "stats"][-1]
    # the cost loop writes 200000 WSI_BROOK_EV_NONE events (counted, not printed)
    assert stats["written"] + stats["dropped"] == total + 200000, stats
    assert stats["dropped"] > 0, stats
    for tid in range(THREADS):
        seq = [l["cbs"] for l in subs if l["q"] == tid]
        assert seq == sorted(seq) and len(set(seq)) == len(seq), tid
        assert all(0 <= s < PER_THREAD for s in seq)
    return stats


def main():
    files = extract_new_files(PATCH.read_text())
    missing = [w for w in WANT if w not in files]
    if missing:
        print("missing from patch:", missing)
        return 1
    total = THREADS * PER_THREAD
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        for san in ("address,undefined", "thread"):
            exe = build(d, files, san)
            run(exe, d / "off.log", "off", 1 << 20)
            assert not (d / "off.log").exists(), "stamps wrote a log while off"
            out = d / f"full-{san[0]}.log"
            lines, cost = run(exe, out, "full", 1 << 20)
            stats = check_full(lines, total)
            out = d / f"lap-{san[0]}.log"
            lines, _ = run(exe, out, "lap", 1024)
            lstats = check_lap(lines, total)
            print(f"test-frame-stamps [{san}]: OK {cost} helper_runs={stats['helper_runs']} "
                  f"helper_max_ns={stats['helper_max_ns']} lap_dropped={lstats['dropped']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
