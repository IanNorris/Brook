#!/usr/bin/env python3
import json
from pathlib import Path
import struct
import tempfile
import unittest

import nv_exec_decode as d
import nv_exec_methods as m


def head(method, sub, count, op=1):
    return (op << 29) | (count << 16) | (sub << 13) | (method // 4)


def packet(method, sub, *words, op=1):
    return [head(method, sub, len(words), op), *words]


def immediate(method, sub, value):
    return [head(method, sub, value, 4)]


def macro(name, *words):
    offset, stride = m.NVC597_CALL_MME_MACRO
    return packet(offset + stride * m.MME.index(name), 0, *words, op=5)


def capture(streams, *, remap=False, descriptors=None):
    pushes, words, jobs = b"", b"", b""
    push_count = 0
    for index, pushes_in_job in enumerate(streams):
        jobs += d.JOB.pack(1, 10 + index * 30, 12 + index * 30, 30 + index * 30,
                           42, 1, 100, index + 1, push_count, len(pushes_in_job), 0, 1)
        for raw in pushes_in_job:
            length = 4 * len(raw)
            pushes += d.PUSH.pack(0x700000, len(words), length, 0, 0, 0)
            words += struct.pack(f"<{len(raw)}I", *raw)
            push_count += 1
    start = d.MAP.pack(1, 0x10000, 0x10000, 0x10000, 0, 1, 2, 0, 0)
    start += d.MAP.pack(1, 0x20000, 0x10000, 0x10000, 0, 2, 1, 0, 0)
    end = start if not remap else start[:d.MAP.size] + d.MAP.pack(1, 0x20000, 0x10000, 0x10000, 0, 3, 2, 0, 0)
    objects = b"".join(d.OBJECT.pack(1, 1, 10 + i, cls, 0) for i, cls in
                       enumerate((m.CLASS_C597, m.CLASS_C5C0, m.CLASS_9039, m.CLASS_902D, m.CLASS_C5B5)))
    sections, payload = {}, b""
    for name, raw in zip(d.LIMITS, (jobs, pushes, words, start, end, objects)):
        sections[name] = {"offset": len(payload), "length": len(raw)}
        payload += raw
    extra = {}
    if descriptors is not None:
        packed = b"".join(d.DESCRIPTOR.pack(*record) for record in descriptors)
        sections["descriptors"] = {"offset": len(payload), "length": len(packed)}
        payload += packed
        extra["descriptor_encoding"] = "nvk_turing_bindless"
    return json.dumps({"magic": "BROOKEXEC1", "version": 1, "pid": 42, "time_unit": "us",
                       "jobs": len(streams), "pushes": push_count,
                       "truncated": False, "sections": sections, **extra}).encode() + b"\n" + payload


class DecoderTest(unittest.TestCase):
    def decode(self, blob):
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / "exec.bin"
            path.write_bytes(blob)
            return d.decode(path, 4, 3)

    def test_engines_and_residency(self):
        first = packet(m.NVC36F_SET_OBJECT, 0, 10) + macro("BIND_VB", 1, 0, 0x20100, 256)
        first += macro("SET_VB_ENABLES", 2)
        first += macro("BIND_IB", 0, 0x10100, 64, 0)
        first += packet(m.NVC597_SET_CONSTANT_BUFFER_SELECTOR_A, 0, 64, 0, 0x20200)
        first += immediate(m.NVC597_BIND_GROUP_CONSTANT_BUFFER[0], 0, 1)
        first += packet(m.NVC597_LOAD_CONSTANT_BUFFER[0], 0, 0x1234, 0x5678, op=3)
        first += packet(m.NVC597_SET_TEX_HEADER_POOL_A, 0, 0, 0x10200)
        first += packet(m.NVC597_SET_TEX_SAMPLER_POOL_A, 0, 0, 0x20300)
        first += packet(m.NVC597_SET_COLOR_TARGET_A[0], 0, 0, 0x10400)
        first += immediate(m.NVC597_CLEAR_SURFACE, 0, 1)
        first += immediate(m.NVC36F_WFI, 0, 0)
        first += packet(m.NVC36F_SEM_EXECUTE, 0, 1)
        draw = macro("DRAW_INDEXED", 0, 42, 1, 0, 0, 0)
        second = draw[2:] + packet(m.NVC5C0_SEND_PCAS_A, 1, 0x103)
        second += immediate(m.NVC5C0_SEND_SIGNALING_PCAS_B, 1, 2)
        second += packet(m.NV9039_OFFSET_OUT_UPPER, 2, 0, 0x20800)
        second += packet(m.NV9039_LINE_LENGTH_IN, 2, 4, 1)
        second += immediate(m.NV9039_LAUNCH_DMA, 2, 1)
        second += packet(m.NV9039_LOAD_INLINE_DATA, 2, 0x12345678, op=3)
        second += packet(m.NV902D_SET_DST_FORMAT, 3, m.NV902D_SET_DST_FORMAT_V_A8B8G8R8)
        second += packet(m.NV902D_SET_DST_OFFSET_UPPER, 3, 0, 0x10200)
        second += packet(m.NV902D_SET_SRC_OFFSET_UPPER, 3, 0, 0x10100)
        second += packet(m.NV902D_SET_PIXELS_FROM_MEMORY_DST_WIDTH, 3, 1, 2)
        second += immediate(m.NV902D_PIXELS_FROM_MEMORY_SRC_Y0_INT, 3, 0)
        second += packet(m.NVC5B5_OFFSET_IN_UPPER, 4, 0, 0x10000, 0, 0x20000)
        second += packet(m.NVC5B5_LINE_LENGTH_IN, 4, 16, 3)
        second += immediate(m.NVC5B5_LAUNCH_DMA, 4, 1 | (1 << 9))
        second += packet(0x400, 0, 17)
        report = self.decode(capture([[first + draw[:2], second], [macro("DRAW", 0, 10, 1, 0, 0)]]))
        totals = report["totals"]
        counts = totals["counts"]
        for name, value in {"draw_indexed": 1, "draw_direct": 1, "indices": 42, "vertices": 10,
                            "dispatch": 1, "clears": 1, "host_wfi": 1, "host_semaphore_operation": 1,
                            "ce_launches": 1, "2d_launches": 1, "m2mf_launches": 1,
                            "inline_dma_words": 1, "inline_constant_bytes": 8,
                            "draws_with_gart_vertex_or_index": 2, "draws_with_gart_constant": 2}.items():
            self.assertEqual(counts[name], value, name)
        self.assertEqual(totals["copy_bytes_by_direction"], {"VRAM->GART": 48, "VRAM->VRAM": 8, "inline->GART": 4})
        self.assertEqual(totals["resource_counts"]["vertex"], {"GART": 2})
        self.assertEqual(totals["resource_counts"]["index"], {"VRAM": 1})
        self.assertEqual(totals["resource_counts"]["constant"], {"GART": 2})
        self.assertEqual(totals["resource_counts"]["texture_pool"], {"VRAM": 2})
        self.assertEqual(report["gart_engine_bos"], [{"file": 1, "bo": 2, "size": 65536, "jobs": 2}])
        self.assertTrue(report["assumed_subchannels"])
        self.assertTrue(report["jobs"][0]["full_frame_readback_candidate"])
        self.assertEqual(report["jobs"][0]["gpu_us"], 18)
        self.assertEqual(len(report["per_readback"]), 1)
        self.assertEqual(report["trailing_jobs_without_readback"], 1)

    def test_descriptor_reads_and_active_draw_bindings(self):
        words = macro("BIND_VB", 1, 0, 0x20100, 64)
        words += macro("BIND_IB", 0, 0x20200, 64, 0)
        words += macro("SET_VB_ENABLES", 0)
        words += packet(m.NVC597_SET_CONSTANT_BUFFER_SELECTOR_A, 0, 64, 0, 0x20300)
        words += macro("BIND_CBUF_DESC", 0x20, 0, 0x20400)
        words += immediate(m.NVC597_BIND_GROUP_CONSTANT_BUFFER[0], 0, 1)
        words += macro("DRAW_INDIRECT", 0, 0x10100, 3, 16)
        words += macro("DRAW_INDEXED_INDIRECT", 0, 0x10100, 2, 20)
        desc = (4 << 45) | (0x20500 >> 4)
        report = self.decode(capture([[words]], descriptors=[(0x20400, desc, 0, 0)]))
        job = report["jobs"][0]
        self.assertEqual(job["counts"]["draw_indirect"], 3)
        self.assertEqual(job["counts"]["draw_indexed_indirect"], 2)
        self.assertEqual(job["counts"]["draws_with_gart_vertex_or_index"], 2)
        self.assertNotIn("draws_with_gart_vertex", job["counts"])
        self.assertEqual(job["counts"]["draws_with_gart_constant"], 5)
        self.assertEqual(job["bindless_binds_per_draw"], 0.2)
        constants = {item["slot"]: item["address"] for item in job["resources"] if item["kind"] == "constant"}
        self.assertEqual(constants, {2: 0x20500, 0: None})

    def test_indirect_count_reports_a_bound(self):
        words = macro("DRAW_INDEXED_INDIRECT_COUNT", 0, 0x10100, 0, 0x20100, 10, 20)
        job = self.decode(capture([[words]]))["jobs"][0]
        self.assertEqual(job["counts"]["indirect_calls_with_unknown_draw_count"], 1)
        self.assertEqual(job["counts"]["indirect_count_draw_upper_bound"], 10)
        self.assertIsNone(job["bindless_binds_per_draw"])

    def test_ce_constant_fill_does_not_reuse_old_source_address(self):
        words = packet(m.NVC5B5_OFFSET_IN_UPPER, 4, 0, 0x20000, 0, 0x10000)
        words += packet(m.NVC5B5_SET_REMAP_COMPONENTS, 4, 4 | (3 << 16))
        words += packet(m.NVC5B5_LINE_LENGTH_IN, 4, 8, 1)
        words += immediate(m.NVC5B5_LAUNCH_DMA, 4, 1 | (1 << 10))
        report = self.decode(capture([[words]]))
        self.assertEqual(report["totals"]["copy_bytes_by_direction"], {"inline->VRAM": 32})

    def test_remapped_address_is_unresolved(self):
        blob = capture([[macro("BIND_VB", 0, 0, 0x20000, 64)]], remap=True)
        self.assertEqual(self.decode(blob)["totals"]["resource_counts"]["vertex"], {"unresolved": 1})

    def test_input_errors(self):
        good = capture([[immediate(m.NVC36F_WFI, 0, 0)]])
        for bad in (good[:-1], b"not JSON\n" + good, b'{"magic":"wrong"}\n',
                    capture([[packet(0x100, 0, 1, 2)[:-1]]])):
            with self.assertRaises(d.DecodeError):
                self.decode(bad)


if __name__ == "__main__":
    unittest.main()
