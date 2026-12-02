#!/usr/bin/env python3
"""Host test for the NVK_BROOK_SYNC_STAMPS timestamp ring (nvk-sync-ab.patch).

Extracts nvk_brook_stamp_ring.{h,c} (new, self-contained files) from the
patch, compiles them with a C harness and checks slot reservation, token
completion, lap detection, token wrap and the JSON line format.  No device
or Mesa build is needed.

    python3 tools/mesa-nvk-pages-pkg/test-sync-stamps.py
"""
import json
import os
import pathlib
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
PATCH = HERE / "nvk-sync-ab.patch"
WANT = ("src/nouveau/vulkan/nvk_brook_stamp_ring.h",
        "src/nouveau/vulkan/nvk_brook_stamp_ring.c")


def extract_new_files(patch_text):
    files = {}
    cur = None
    lines = None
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
#include "nvk_brook_stamp_ring.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", \
   __FILE__, __LINE__, #c); exit(1); } } while (0)

static struct nvk_brook_stamp_report slots[16];

static void gpu_write(struct nvk_brook_stamp_ring *r, uint64_t abs,
                      uint32_t token, uint64_t ts)
{
   uint32_t s = nvk_brook_stamp_ring_slot(r, abs);
   r->slots[s].timestamp_ns = ts;
   r->slots[s].payload = token;
}

int main(int argc, char **argv)
{
   struct nvk_brook_stamp_ring ring;
   uint64_t a; uint32_t t;
   CHECK(argc == 2);
   memset(slots, 0xab, sizeof(slots));
   nvk_brook_stamp_ring_init(&ring, slots, 16);

   /* init zeroes the ring; tokens start at 1 */
   for (int i = 0; i < 16; i++) CHECK(slots[i].payload == 0);
   CHECK(ring.next_token == 1);

   /* rejects 0 and more than half the ring */
   CHECK(!nvk_brook_stamp_ring_reserve(&ring, 0, &a, &t));
   CHECK(!nvk_brook_stamp_ring_reserve(&ring, 9, &a, &t));

   /* contiguous reservations, tail skipped instead of straddling */
   CHECK(nvk_brook_stamp_ring_reserve(&ring, 6, &a, &t));
   CHECK(a == 0 && t == 1);
   uint64_t rec1_abs = a; uint32_t rec1_tok = t;
   CHECK(nvk_brook_stamp_ring_reserve(&ring, 6, &a, &t));
   CHECK(a == 6 && t == 7);
   uint64_t rec2_abs = a; uint32_t rec2_tok = t;
   CHECK(nvk_brook_stamp_ring_reserve(&ring, 6, &a, &t));
   CHECK(a == 16 && t == 13);            /* skipped slots 12..15 */
   CHECK(nvk_brook_stamp_ring_slot(&ring, a) == 0);
   uint64_t rec3_abs = a; uint32_t rec3_tok = t;

   /* record 1 (6 stamps): cb open, bar open/close, rp open/close, cb close */
   struct nvk_brook_stamp_meta m1[6] = {
      { NVK_BROOK_STAMP_CB, NVK_BROOK_STAMP_ENG_3D, 0, -1, 0 },
      { NVK_BROOK_STAMP_BARRIER, NVK_BROOK_STAMP_ENG_3D, 0, -1, 0 },
      { NVK_BROOK_STAMP_BARRIER, NVK_BROOK_STAMP_ENG_3D, 0, 1, 0 },
      { NVK_BROOK_STAMP_RENDER_PASS, NVK_BROOK_STAMP_ENG_3D, 1, -1, 0 },
      { NVK_BROOK_STAMP_RENDER_PASS, NVK_BROOK_STAMP_ENG_3D, 1, 3, 0 },
      { NVK_BROOK_STAMP_CB, NVK_BROOK_STAMP_ENG_3D, 0, 0, 0 },
   };
   struct nvk_brook_stamp_record r1 = {
      .first_abs = rec1_abs, .count = 6, .first_token = rec1_tok,
      .submit = 7, .frame = 3, .cb = 2, .meta = m1,
   };

   /* Record 1 is lapped already: head (22) > first_abs (0) + 16. */
   CHECK(nvk_brook_stamp_record_status(&ring, &r1) == NVK_BROOK_STAMP_LAPPED);

   /* Record 2 (abs 6..11) is not lapped: 22 <= 6 + 16. */
   struct nvk_brook_stamp_record r2 = r1;
   r2.first_abs = rec2_abs; r2.first_token = rec2_tok;
   CHECK(nvk_brook_stamp_record_status(&ring, &r2) == NVK_BROOK_STAMP_PENDING);

   const uint64_t base = 1000000000ull;
   const uint64_t ts[6] = { base, base + 1000, base + 5500, base + 6000,
                            base + 106000, base + 110250 };
   for (int i = 0; i < 5; i++)
      gpu_write(&ring, rec2_abs + i, rec2_tok + i, ts[i]);
   CHECK(nvk_brook_stamp_record_status(&ring, &r2) == NVK_BROOK_STAMP_PENDING);
   /* a stale token in the last slot keeps it pending */
   gpu_write(&ring, rec2_abs + 5, rec2_tok + 5 - 6, ts[5]);
   CHECK(nvk_brook_stamp_record_status(&ring, &r2) == NVK_BROOK_STAMP_PENDING);
   gpu_write(&ring, rec2_abs + 5, rec2_tok + 5, ts[5]);
   CHECK(nvk_brook_stamp_record_status(&ring, &r2) == NVK_BROOK_STAMP_COMPLETE);

   FILE *out = fopen(argv[1], "w");
   CHECK(out != NULL);
   nvk_brook_stamp_record_print(out, &ring, &r2, "0.0");

   /* record 3 sits at slot 0 after the wrap; one more reservation of 6
    * (abs 22..27) is fine, the next (abs 28..33 -> 32 after skip) laps it */
   struct nvk_brook_stamp_record r3 = r2;
   r3.first_abs = rec3_abs; r3.first_token = rec3_tok;
   CHECK(nvk_brook_stamp_ring_reserve(&ring, 6, &a, &t));
   CHECK(a == 22);
   CHECK(nvk_brook_stamp_record_status(&ring, &r3) != NVK_BROOK_STAMP_LAPPED);
   CHECK(nvk_brook_stamp_ring_reserve(&ring, 6, &a, &t));
   CHECK(a == 32);
   CHECK(nvk_brook_stamp_record_status(&ring, &r3) == NVK_BROOK_STAMP_LAPPED);

   /* token wrap: never 0, never wraps inside a record */
   ring.next_token = UINT32_MAX - 2;
   CHECK(nvk_brook_stamp_ring_reserve(&ring, 4, &a, &t));
   CHECK(t == 1);
   CHECK(ring.next_token == 5);

   /* empty-pair record prints an empty event list; labels are named */
   struct nvk_brook_stamp_meta m4[2] = {
      { NVK_BROOK_STAMP_DISPATCH, NVK_BROOK_STAMP_ENG_COMPUTE, 0, -1, 15 },
      { NVK_BROOK_STAMP_DISPATCH, NVK_BROOK_STAMP_ENG_COMPUTE, 0, 0, 17 },
   };
   CHECK(nvk_brook_stamp_ring_reserve(&ring, 2, &a, &t));
   gpu_write(&ring, a, t, base);
   gpu_write(&ring, a + 1, t + 1, base + 31000);
   struct nvk_brook_stamp_record r4 = {
      .first_abs = a, .count = 2, .first_token = t, .submit = 9,
      .frame = 4, .cb = 0, .submit_cb = 3, .meta = m4, .cpu_ns = 777,
   };
   CHECK(nvk_brook_stamp_record_status(&ring, &r4) == NVK_BROOK_STAMP_COMPLETE);
   nvk_brook_stamp_record_print(out, &ring, &r4, "0.1");
   fclose(out);

   CHECK(strcmp(nvk_brook_stamp_label_name(NVK_BROOK_STAMP_META_COPY_IMAGE),
                "mcopy") == 0);
   CHECK(strcmp(nvk_brook_stamp_label_name(99), "?") == 0);
   printf("ring harness OK\n");
   return 0;
}
'''


def main():
    files = extract_new_files(PATCH.read_text())
    missing = [w for w in WANT if w not in files]
    if missing:
        print("missing from patch:", missing)
        return 1
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        for path, text in files.items():
            target = d / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text)
        subprocess.run(["git", "apply", *["--include=" + path for path in WANT],
                        str(HERE / "nvk-breadcrumbs.patch")], cwd=d, check=True)
        ring_dir = (d / WANT[0]).parent
        (d / "harness.c").write_text(HARNESS)
        cc = os.environ.get("CC", "cc")
        exe = d / "harness"
        subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-g",
                        "-I", str(ring_dir), str(ring_dir / "nvk_brook_stamp_ring.c"),
                        str(d / "harness.c"), "-o", str(exe)], check=True)
        out = d / "out.jsonl"
        subprocess.run([str(exe), str(out)], check=True)
        lines = [json.loads(l) for l in out.read_text().splitlines()]

    assert len(lines) == 2, lines
    a, b = lines
    assert (a["q"], a["f"], a["cb"], a["sub"], a["t0"]) == \
        ("0.0", 3, 2, 7, 1000000000), a
    # closing stamps in record order: bar (pair 1), rp (pair 3), cb (pair 0)
    assert a["ev"] == [
        ["bar", 0, 1.0, 4.5, "3d"],
        ["rp", 1, 6.0, 100.0, "3d"],
        ["cb", 0, 0.0, 110.25, "3d"],
    ], a["ev"]
    # the optional 6th element is the API op index (only printed when set)
    assert b["q"] == "0.1" and b["ev"] == [["disp", 0, 0.0, 31.0, "cs", 17, 15]], b
    assert b["s_cb"] == 3, b
    assert a["fmt"] == 2 and b["fmt"] == 2
    # t1 = the CB's last stamp (GPU ns); cpu_ns = driver submit (CLOCK_MONOTONIC), omitted when unknown
    assert a["t1"] == 1000000000 + 110250 and "cpu_ns" not in a, a
    assert b["t1"] == 1000000000 + 31000 and b["cpu_ns"] == 777, b
    print("test-sync-stamps: OK (C harness + 2 JSON lines)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
