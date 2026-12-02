#!/usr/bin/env python3
"""Exercise the real NVK recording state machine with a host-only emitter.

Pass the patched Mesa sources. The benchmark includes the wrapper's API
state tracking and host metadata writes. It has no GPU or Vulkan loader.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

HARNESS = r'''
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

enum nvk_brook_stamp_label {
   NVK_BROOK_STAMP_CB, NVK_BROOK_STAMP_DISPATCH,
   NVK_BROOK_STAMP_BLIT, NVK_BROOK_STAMP_CLEAR, NVK_BROOK_STAMP_COPY,
};
enum nvk_brook_api_kind {
   NVK_BROOK_API_OTHER, NVK_BROOK_API_DISPATCH,
   NVK_BROOK_API_BLIT, NVK_BROOK_API_CLEAR, NVK_BROOK_API_COPY,
};
enum { SUBC_NV90C0 = 1, COMMAND_COUNT = 4000, FRAMES = 10000 };
struct nvk_brook_cmd_state {
   bool breadcrumbs, stamps;
   unsigned api_depth;
   uint32_t api_op;
   int32_t dispatch_open, api_open, cb_open;
   uint8_t api_label;
};
struct nvk_brook_stamp_meta {
   uint32_t op;
   enum nvk_brook_stamp_label label;
   int32_t pair;
};
struct nvk_cmd_buffer {
   struct nvk_brook_cmd_state brook;
   unsigned count;
   struct nvk_brook_stamp_meta samples[COMMAND_COUNT * 2 + 2];
};

static int32_t
nvk_brook_stamp(struct nvk_cmd_buffer *cmd, enum nvk_brook_stamp_label label,
                int32_t pair, bool end, int subchannel)
{
   (void)end;
   (void)subchannel;
   unsigned i = cmd->count++;
   assert(i < sizeof(cmd->samples) / sizeof(*cmd->samples));
   cmd->samples[i] = (struct nvk_brook_stamp_meta){cmd->brook.api_op, label, pair};
   return i;
}

#include "recording.inc"

static void
reset(struct nvk_cmd_buffer *cmd, bool enabled)
{
   cmd->brook = (struct nvk_brook_cmd_state) {
      .breadcrumbs = enabled, .stamps = enabled,
      .dispatch_open = -1, .api_open = -1, .cb_open = -1,
   };
   cmd->count = 0;
}

static void
api(struct nvk_cmd_buffer *cmd, enum nvk_brook_api_kind kind)
{
   nvk_brook_api_enter(cmd, kind);
   nvk_brook_api_leave(cmd);
}

static void
check(void)
{
   struct nvk_cmd_buffer cmd;
   reset(&cmd, true);
   api(&cmd, NVK_BROOK_API_OTHER);
   nvk_brook_api_enter(&cmd, NVK_BROOK_API_DISPATCH);
   api(&cmd, NVK_BROOK_API_DISPATCH); /* nested core forwarding */
   nvk_brook_api_leave(&cmd);
   api(&cmd, NVK_BROOK_API_DISPATCH);
   api(&cmd, NVK_BROOK_API_CLEAR); /* closes the dispatch run */
   api(&cmd, NVK_BROOK_API_DISPATCH);
   nvk_brook_cmd_end(&cmd); /* closes a final run */
   assert(cmd.brook.api_op == 5 && cmd.brook.api_depth == 0);
   assert(cmd.count == 6);
   assert(cmd.samples[0].op == 2 && cmd.samples[1].op == 3);
   assert(cmd.samples[1].pair == 0);
   assert(cmd.samples[2].op == 4 && cmd.samples[3].op == 4);
   assert(cmd.samples[3].label == NVK_BROOK_STAMP_CLEAR && cmd.samples[3].pair == 2);
   assert(cmd.samples[4].op == 5 && cmd.samples[5].op == 5);
   assert(cmd.samples[5].pair == 4);
}

static double
now(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (double)ts.tv_sec + (double)ts.tv_nsec / 1.0e9;
}

/* Prevent the baseline recording loop and the simulated metadata from being
 * optimized away. Both time the same mix of stub API calls. */
static volatile unsigned sink;
static volatile bool toggle;

static void
benchmark(bool enabled)
{
   struct nvk_cmd_buffer cmd;
   static const enum nvk_brook_api_kind ops[] = {
      NVK_BROOK_API_OTHER, NVK_BROOK_API_DISPATCH, NVK_BROOK_API_DISPATCH,
      NVK_BROOK_API_OTHER, NVK_BROOK_API_CLEAR,
   };
   toggle = enabled;
   double start = now();
   for (unsigned i = 0; i < FRAMES; ++i) {
      reset(&cmd, toggle);
      for (unsigned j = 0; j < COMMAND_COUNT; ++j) {
         api(&cmd, ops[j % 5]);
         sink = j;
      }
      nvk_brook_cmd_end(&cmd);
      if (cmd.count)
         sink = cmd.samples[cmd.count - 1].op;
   }
   double elapsed = now() - start;
   printf("host recording %s: %.1f synthetic frames/s, %.2f ns/API command (%u cmd/frame)\n",
          enabled ? "on" : "off", FRAMES / elapsed,
          elapsed * 1.0e9 / FRAMES / COMMAND_COUNT, COMMAND_COUNT);
}

int
main(void)
{
   check();
   for (unsigned i = 0; i < 3; i++) {
      benchmark(i % 2 != 0);
      benchmark(i % 2 == 0);
   }
   return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mesa", type=Path, help="root of the patched Mesa tree")
    args = parser.parse_args()
    source = args.mesa / "src/nouveau/vulkan/nvk_brook_sync.c"
    text = source.read_text()
    start = text.index("static void\nbrook_end_dispatch_run(")
    end = text.index("\nvoid\nnvk_brook_rp_begin(", start)
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "recording.inc").write_text(text[start:end])
        (root / "test.c").write_text(HARNESS)
        exe = root / "test"
        subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror",
                        root / "test.c", "-o", exe], check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
