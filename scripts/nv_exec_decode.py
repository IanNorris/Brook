#!/usr/bin/env python3
"""Decode Brook BROOKEXEC1 EXEC captures using the pinned NVK method ABI."""
import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
from dataclasses import dataclass, field
import json
from pathlib import Path
import struct
import sys

import nv_exec_methods as m

# Matches src/kernel/src/nv_exec_dump.h. Offsets are relative to the
# binary payload, immediately after the newline terminating the JSON.
JOB = struct.Struct("<4Q8I")
PUSH = struct.Struct("<2Q4I")
MAP = struct.Struct("<5Q4I")
OBJECT = struct.Struct("<Q4I")
WORD = struct.Struct("<I")
DESCRIPTOR = struct.Struct("<2Q2I")
LIMITS = {"jobs": (JOB, 256), "pushes": (PUSH, 256 * 512),
          "words": (WORD, (64 << 20) // 4),
          "mappings_start": (MAP, 131072), "mappings_end": (MAP, 131072),
          "objects": (OBJECT, 256 * 8)}
DOMAINS = {1: "GART", 2: "VRAM"}
REASONS = ("captured", "unmapped", "vram", "invalid_length", "budget", "unreadable")
THREED = (m.CLASS_9097, m.CLASS_A097, m.CLASS_B097, m.CLASS_B197, m.CLASS_C097,
          m.CLASS_C397, m.CLASS_C597, m.CLASS_C797, m.CLASS_CB97, m.CLASS_CD97)
COMPUTE = (m.CLASS_90C0, m.CLASS_A0C0, m.CLASS_B0C0, m.CLASS_B1C0, m.CLASS_C0C0,
           m.CLASS_C3C0, m.CLASS_C5C0, m.CLASS_C6C0, m.CLASS_C7C0)
CE = (m.CLASS_90B5, m.CLASS_C1B5, m.CLASS_C5B5)
# NVK class-specific push aliases: headers/nv_push.h:68–97.
FALLBACK = {0: THREED, 1: COMPUTE, 2: (m.CLASS_9039,), 3: (m.CLASS_902D,), 4: CE}
HOST = {m.NVC36F_NOP: "nop", m.NVC36F_WFI: "wfi", m.NVC36F_SET_REFERENCE: "reference",
        m.NVC36F_NON_STALL_INTERRUPT: "nonstall_interrupt", m.NVC36F_FB_FLUSH: "fb_flush",
        m.NVC36F_MEM_OP_A: "memory_a", m.NVC36F_MEM_OP_B: "memory_b",
        m.NVC36F_MEM_OP_C: "memory_c", m.NVC36F_MEM_OP_D: "memory_operation",
        m.NVC36F_SEMAPHOREA: "semaphore_address", m.NVC36F_SEMAPHOREB: "semaphore_address",
        m.NVC36F_SEMAPHOREC: "semaphore_payload", m.NVC36F_SEMAPHORED: "semaphore_legacy",
        m.NVC36F_SEM_ADDR_LO: "semaphore_address", m.NVC36F_SEM_ADDR_HI: "semaphore_address",
        m.NVC36F_SEM_PAYLOAD_LO: "semaphore_payload", m.NVC36F_SEM_PAYLOAD_HI: "semaphore_payload",
        m.NVC36F_SEM_EXECUTE: "semaphore_operation"}
DRAWS = {"DRAW": "direct", "DRAW_INDEXED": "indexed",
         "DRAW_INDIRECT": "indirect", "DRAW_INDEXED_INDIRECT": "indexed_indirect",
         "DRAW_INDIRECT_COUNT": "indirect_count", "DRAW_INDEXED_INDIRECT_COUNT": "indexed_indirect_count",
         "XFB_DRAW_INDIRECT": "transform_feedback"}


class DecodeError(ValueError):
    pass


def bits(value, field):
    shift, width = field
    return (value >> shift) & ((1 << width) - 1)


def indexed(method, definition, limit):
    start, stride = definition
    offset = method - start
    if 0 <= offset < stride * limit and offset % stride == 0:
        return offset // stride
    return None


def load_capture(path):
    try:
        with Path(path).open("rb") as stream:
            line = stream.readline(8192)
            if not line.endswith(b"\n"):
                raise DecodeError("missing or oversized capture header")
            header = json.loads(line)
            if not isinstance(header, dict) or header.get("magic") != "BROOKEXEC1" or header.get("version") != 1:
                raise DecodeError("unsupported capture header")
            if header.get("time_unit") != "us":
                raise DecodeError("unsupported timestamp unit")
            sections = header.get("sections")
            if not isinstance(sections, dict) or set(sections) - {"descriptors"} != set(LIMITS):
                raise DecodeError("invalid section directory")
            cursor, result = 0, {}
            layout = LIMITS
            if "descriptors" in sections:
                if header.get("descriptor_encoding") != "nvk_turing_bindless":
                    raise DecodeError("unsupported constant-buffer descriptor encoding")
                layout = {**LIMITS, "descriptors": (DESCRIPTOR, 16384)}
            for name, (record, limit) in layout.items():
                section = sections[name]
                length, offset = section["length"], section["offset"]
                if type(length) is not int or type(offset) is not int or offset != cursor:
                    raise DecodeError(f"invalid {name} section offset or length")
                if not 0 <= length <= record.size * limit or length % record.size:
                    raise DecodeError(f"invalid {name} section length")
                raw = stream.read(length)
                if len(raw) != length:
                    raise DecodeError(f"truncated {name} section")
                result[name] = raw if name == "words" else list(record.iter_unpack(raw))
                cursor += length
            if stream.read(1):
                raise DecodeError("unexpected data after sections")
            if len(result["jobs"]) != header.get("jobs") or len(result["pushes"]) != header.get("pushes"):
                raise DecodeError("header and record counts disagree")
            return header, result
    except (KeyError, TypeError, UnicodeError, json.JSONDecodeError) as error:
        raise DecodeError("malformed capture header") from error


class Mappings:
    def __init__(self, start, end):
        self.endpoint = [self.index(records) for records in (start, end)]

    @staticmethod
    def index(records):
        grouped = defaultdict(list)
        for file, va, size, bo_size, offset, bo, domain, kind, flags in records:
            if flags & 1 or domain == 0:
                continue
            if (domain not in DOMAINS or not size or va + size > 1 << 64
                    or offset + size > bo_size or not bo):
                raise DecodeError("invalid mapped interval")
            grouped[file].append((va, va + size, bo, DOMAINS[domain], bo_size, offset, kind))
        result = {}
        for file, maps in grouped.items():
            maps.sort()
            if any(left[1] > right[0] for left, right in zip(maps, maps[1:])):
                raise DecodeError("overlapping backed intervals")
            result[file] = [item[0] for item in maps], maps
        return result

    def at(self, file, va):
        if va is None:
            return {"address": None, "domain": "unresolved", "reason": "not_in_push"}
        matches = []
        for endpoint in self.endpoint:
            starts, maps = endpoint.get(file, ([], []))
            index = bisect_right(starts, va) - 1
            if index >= 0 and va < maps[index][1]:
                start, _, bo, domain, size, offset, kind = maps[index]
                matches.append((bo, domain, size, offset + va - start, kind))
        if not matches or len(matches) == 2 and matches[0] != matches[1]:
            return {"address": va, "domain": "unresolved",
                    "reason": "mapping_changed" if matches else "unmapped"}
        bo, domain, size, offset, kind = matches[0]
        return {"address": va, "domain": domain, "bo": bo, "bo_size": size, "bo_offset": offset,
                "pte_kind": kind, "page_bytes": 4096 if domain == "GART" else None,
                "mapping_evidence": "both_endpoints" if len(matches) == 2 else "one_endpoint"}


@dataclass
class Channel:
    objects: dict
    classes: dict = field(default_factory=dict)
    registers: dict = field(default_factory=dict)
    bindings: dict = field(default_factory=dict)
    vertex_enabled: dict = field(default_factory=dict)

    def invalidate(self):
        self.classes.clear()
        self.registers.clear()
        self.bindings.clear()
        self.vertex_enabled.clear()

    def set_object(self, sub, value, report):
        cls = self.objects.get(value)
        declared = bits(value, m.NVC36F_SET_OBJECT_NVCLASS)
        if cls is None and declared in self.objects.values():
            cls = declared
        if cls is None:
            report.counts["unverified_set_object"] += 1
            if declared in THREED + COMPUTE + CE + (m.CLASS_902D, m.CLASS_9039):
                cls = declared
        if self.classes.get(sub) != cls:
            self.registers.pop(sub, None)
            self.vertex_enabled.pop(sub, None)
            self.bindings = {key: va for key, va in self.bindings.items() if key[0] != sub}
        self.classes[sub] = cls

    def klass(self, sub, report):
        if sub in self.classes:
            return self.classes[sub]
        candidates = [cls for cls in FALLBACK.get(sub, ()) if cls in self.objects.values()]
        if len(candidates) == 1:
            report.assumed = True
            return candidates[0]
        if not self.objects and sub in FALLBACK:
            report.assumed = True
            report.counts["assumed_without_object_inventory"] += 1
            return (m.CLASS_C597, m.CLASS_C5C0, m.CLASS_9039, m.CLASS_902D, m.CLASS_C5B5)[sub]
        return None


class Report:
    def __init__(self, file, maps, channel, descriptors):
        self.file, self.maps, self.channel = file, maps, channel
        self.descriptors = descriptors
        self.assumed = False
        self.counts, self.macros, self.state = Counter(), Counter(), Counter()
        self.resources, self.copies, self.gart = {}, [], {}
        self.copy_bytes = Counter()

    def resource(self, key, address, engine=None):
        _, kind, slot = key
        hold = (key, address)
        if hold not in self.resources:
            resolved = self.maps.at(self.file, address)
            self.resources[hold] = {"kind": kind, "slot": slot, **resolved}
            if engine in ("3D", "compute") and resolved["domain"] == "GART":
                self.gart[resolved["bo"]] = resolved["bo_size"]
        return self.resources[hold]

    def bind(self, sub, kind, number, address, engine, valid=True):
        key = (sub, kind, number)
        self.counts[f"{kind}_binds"] += 1
        if not valid:
            self.channel.bindings.pop(key, None)
            return
        previous = self.channel.bindings.get(key)
        if kind in ("render_target", "depth_target") and previous != (address, engine):
            self.counts["render_target_address_changes"] += 1
        self.channel.bindings[key] = (address, engine)
        self.resource(key, address, engine)

    def draw(self, sub, indexed_draw, kind, count=None, draws=1):
        if draws is None:
            self.counts["indirect_calls_with_unknown_draw_count"] += 1
            return
        self.counts[f"draw_{kind}"] += draws
        self.counts["draws_with_known_count"] += draws
        if count is not None:
            self.counts["indices" if indexed_draw else "vertices"] += count
        domains = set()
        for key, (address, engine) in self.channel.bindings.items():
            owner, resource, slot = key
            if engine != "3D" or owner != sub or (resource == "index" and not indexed_draw):
                continue
            if resource == "vertex" and not self.channel.vertex_enabled.get(sub, 0) & (1 << slot):
                continue
            item = self.resource(key, address, engine)
            if item["domain"] == "GART":
                domains.add(resource)
        for resource in ("vertex", "index", "constant"):
            if resource in domains:
                self.counts[f"draws_with_gart_{resource}"] += draws
        if "vertex" in domains or "index" in domains:
            self.counts["draws_with_gart_vertex_or_index"] += draws

    def copy(self, engine, src, dst, size, inline=False):
        source, dest = self.maps.at(self.file, src), self.maps.at(self.file, dst)
        direction = f"{'inline' if inline else source['domain']}->{dest['domain']}"
        self.copies.append({"engine": engine, "bytes": size, "direction": direction,
                            "source": source, "destination": dest})
        self.counts[f"{engine}_launches"] += 1
        if size is None:
            self.counts[f"{engine}_size_unknown"] += 1
        else:
            self.copy_bytes[direction] += size


def address(registers, upper, lower, high_mask=0x1ffff):
    if upper not in registers or lower not in registers:
        return None
    return ((registers[upper] & high_mask) << 32) | registers[lower]


def macro(report, cls, sub, method, data):
    index = indexed(method, m.NVC597_CALL_MME_MACRO, len(m.MME))
    if index is None:
        return False
    name = m.MME[index]
    for selector in (m.NVC597_SET_CONSTANT_BUFFER_SELECTOR_A,
                     m.NVC597_SET_CONSTANT_BUFFER_SELECTOR_B,
                     m.NVC597_SET_CONSTANT_BUFFER_SELECTOR_C):
        report.channel.registers.get(sub, {}).pop(selector, None)
    report.macros[name] += 1
    if any(word is None for word in data):
        report.counts["macro_with_uncaptured_data"] += 1
    if name in DRAWS:
        indexed_draw = "INDEXED" in name
        # nvk_cmd_draw.c:4247–4275,4396–4429. Emit one MME call per multi-draw
        # element. Only nonzero draw_index distinguishes continuation calls.
        direct = name in ("DRAW", "DRAW_INDEXED")
        count = data[1] if direct and len(data) > 1 else None
        if direct and data and data[0]:
            report.counts["multi_indexed_continuations" if indexed_draw else "multi_direct_continuations"] += 1
        draws = 1
        if not direct and cls >= m.CLASS_C597 and name != "XFB_DRAW_INDIRECT":
            # nvk_cmd_draw.c:4506–4510,4606–4610,4685–4693,4747–4755.
            report.resource((sub, "indirect_draw_parameters", 0), pair(data, 0), "3D")
            if name.endswith("_COUNT"):
                report.resource((sub, "indirect_draw_count", 0), pair(data, 2), "3D")
                report.counts["indirect_count_draw_upper_bound"] += (data[4] or 0) if len(data) > 4 else 0
                draws = None
            else:
                draws = data[2] if len(data) > 2 else None
        elif name in ("DRAW_INDIRECT", "DRAW_INDEXED_INDIRECT"):
            draws = data[0] if data else None
        if name == "XFB_DRAW_INDIRECT" and cls >= m.CLASS_C597:
            # nvk_cmd_draw.c:4859–4864.
            report.resource((sub, "transform_feedback_counter", 0), pair(data, 2), "3D")
        report.draw(sub, indexed_draw, DRAWS[name], count, draws)
    elif name == "CLEAR":
        report.counts["clears"] += 1
    elif name == "BIND_IB":
        # nvk_cmd_draw.c:3891–3896.
        va = pair(data, 0)
        report.bind(sub, "index", 0, va, "3D", va != 0)
    elif name == "BIND_VB" and data:
        # nvk_cmd_draw.c:4012–4017.
        va = pair(data, 1)
        report.bind(sub, "vertex", data[0], va, "3D", va != 0)
    elif name == "SET_VB_ENABLES" and data and data[0] is not None:
        # nvk_cmd_draw.c:1792–1813
        report.channel.vertex_enabled[sub] = data[0]
    elif name == "BIND_CBUF_DESC" and data and data[0] is not None:
        slot = (data[0] & 15) * 32 + (data[0] >> 4)
        # nvk_cmd_draw.c:3600–3635,3751–3770. Turing fetches the actual
        # buffer address from a descriptor in GPU memory; legacy inlines it.
        if cls >= m.CLASS_C597:
            report.counts["mme_dma_constant_binds"] += 1
            descriptor = pair(data, 1)
            item = report.resource((sub, "constant_descriptor", slot), descriptor, "3D")
            value, reason = report.descriptors.get(descriptor, (0, None))
            if reason is not None:
                item["descriptor_status"] = REASONS[reason]
            if reason == 0 and cls == m.CLASS_C597:
                # nvk_descriptor_types.h:74–83, nvk_cmd_draw.c:3627–3632
                va, size = (value & ((1 << 45) - 1)) << 4, (value >> 45) << 4
                report.bind(sub, "constant", slot, va, "3D", size != 0)
            else:
                report.bind(sub, "constant", slot, None, "3D")
        elif len(data) >= 4:
            va = pair(data, 1, low_first=True)
            report.bind(sub, "constant", slot, va, "3D", data[3] != 0)
    elif name == "DISPATCH_INDIRECT":
        # The dispatch macro can be called on the 3D subchannel as well.
        report.counts["dispatch_indirect"] += 1
    return True


def pair(words, index, low_first=False):
    if len(words) <= index + 1 or None in words[index:index + 2]:
        return None
    upper, lower = words[index:index + 2]
    if low_first:
        lower, upper = upper, lower
    return (upper << 32) | lower


def resource_method(report, cls, sub, method, value, previous, registers):
    engine = "3D" if cls in THREED else "compute"
    for kind, high, low in (
        ("texture_pool", m.NVC597_SET_TEX_HEADER_POOL_A, m.NVC597_SET_TEX_HEADER_POOL_B),
        ("sampler_pool", m.NVC597_SET_TEX_SAMPLER_POOL_A, m.NVC597_SET_TEX_SAMPLER_POOL_B),
    ):
        if method == low:
            report.bind(sub, kind, 0, address(registers, high, low), engine)
            return True
        if method == high:
            return True
    if cls in COMPUTE:
        if method == m.NVC5C0_SEND_PCAS_A:
            return True
        scheduled = method == m.NVC5C0_SEND_SIGNALING_PCAS_B and bits(value, m.NVC5C0_SEND_SIGNALING_PCAS_B_SCHEDULE)
        if method == m.NVC6C0_SEND_SIGNALING_PCAS2_B:
            scheduled = bits(value, m.NVC6C0_SEND_SIGNALING_PCAS2_B_PCAS_ACTION) in (
                m.NVC6C0_SEND_SIGNALING_PCAS2_B_PCAS_ACTION_SCHEDULE,
                m.NVC6C0_SEND_SIGNALING_PCAS2_B_PCAS_ACTION_INVALIDATE_COPY_SCHEDULE)
        if scheduled:
            report.counts["dispatch"] += 1
            qmd = registers.get(m.NVC5C0_SEND_PCAS_A)
            report.resource((sub, "compute_qmd", 0), qmd << 8 if qmd is not None else None, engine)
            for key, (va, owner) in report.channel.bindings.items():
                if key[0] == sub:
                    report.resource(key, va, owner)
            return True
        return False
    for bank, fmt in enumerate((m.NVC597_SET_VERTEX_STREAM_A_FORMAT, m.NVC597_SET_VERTEX_STREAM_B_FORMAT)):
        slot = indexed(method, fmt, 16)
        if slot is not None:
            enabled = report.channel.vertex_enabled.get(sub, 0) & ~(1 << (bank * 16 + slot))
            if bits(value, m.NVC597_SET_VERTEX_STREAM_FORMAT_ENABLE):
                enabled |= 1 << (bank * 16 + slot)
            report.channel.vertex_enabled[sub] = enabled
            return True
    for bank, (upper, lower) in enumerate((
        (m.NVC597_SET_VERTEX_STREAM_A_LOCATION_A, m.NVC597_SET_VERTEX_STREAM_A_LOCATION_B),
        (m.NVC597_SET_VERTEX_STREAM_B_LOCATION_A, m.NVC597_SET_VERTEX_STREAM_B_LOCATION_B),
    )):
        slot = indexed(method, lower, 16)
        if slot is not None:
            va = address(registers, upper[0] + slot * upper[1], method)
            report.bind(sub, "vertex", bank * 16 + slot, va, engine, va != 0)
            return True
    if method == m.NVC597_SET_VERTEX_STREAM_SUBSTITUTE_B:
        va = address(registers, m.NVC597_SET_VERTEX_STREAM_SUBSTITUTE_A, method)
        report.bind(sub, "vertex_substitute", 0, va, engine, va != 0)
        return True
    if method == m.NVC597_SET_INDEX_BUFFER_B:
        va = address(registers, m.NVC597_SET_INDEX_BUFFER_A, method)
        report.bind(sub, "index", 0, va, engine, va != 0)
        return True
    group = indexed(method, m.NVC597_BIND_GROUP_CONSTANT_BUFFER, 5)
    if group is not None:
        shader_slot = bits(value, m.NVC597_BIND_GROUP_CONSTANT_BUFFER_SHADER_SLOT)
        va = address(registers, m.NVC597_SET_CONSTANT_BUFFER_SELECTOR_B, m.NVC597_SET_CONSTANT_BUFFER_SELECTOR_C)
        report.bind(sub, "constant", group * 32 + shader_slot, va, engine,
                    bool(bits(value, m.NVC597_BIND_GROUP_CONSTANT_BUFFER_VALID)))
        return True
    target = indexed(method, m.NVC597_SET_COLOR_TARGET_B, 8)
    if target is not None:
        high, stride = m.NVC597_SET_COLOR_TARGET_A
        report.bind(sub, "render_target", target, address(registers, high + target * stride, method), engine)
        return True
    if method == m.NVC597_SET_ZT_B:
        report.bind(sub, "depth_target", 0, address(registers, m.NVC597_SET_ZT_A, method), engine)
        return True
    if method in (m.NVC597_SET_CT_SELECT, m.NVC597_SET_ZT_FORMAT) or indexed(method, m.NVC597_SET_COLOR_TARGET_FORMAT, 8) is not None:
        if previous != value:
            report.counts["render_target_state_changes"] += 1
        return True
    if method == m.NVC597_CLEAR_SURFACE:
        report.counts["clears"] += 1
        return True
    if method in (m.NVC597_DRAW_VERTEX_ARRAY, m.NVC597_DRAW_VERTEX_ARRAY_BEGIN_END_B):
        report.draw(sub, False, "direct", value)
        return True
    if method in (m.NVC597_DRAW_INDEX_BUFFER, m.NVC597_DRAW_INDEX_BUFFER_BEGIN_END_B):
        report.draw(sub, True, "indexed", value)
        return True
    return False


def transfer_method(report, cls, method, value, reg):
    if cls in CE and method == m.NVC5B5_LAUNCH_DMA:
        if not bits(value, m.NVC5B5_LAUNCH_DMA_DATA_TRANSFER_TYPE):
            report.counts["ce_barriers"] += 1
            return True
        src = address(reg, m.NVC5B5_OFFSET_IN_UPPER, m.NVC5B5_OFFSET_IN_LOWER)
        dst = address(reg, m.NVC5B5_OFFSET_OUT_UPPER, m.NVC5B5_OFFSET_OUT_LOWER)
        if cls == m.CLASS_C5B5:
            if bits(value, m.NVC5B5_LAUNCH_DMA_SRC_TYPE):
                src = None
            if bits(value, m.NVC5B5_LAUNCH_DMA_DST_TYPE):
                dst = None
        width = reg.get(m.NVC5B5_LINE_LENGTH_IN)
        rows = reg.get(m.NVC5B5_LINE_COUNT) if bits(value, m.NVC5B5_LAUNCH_DMA_MULTI_LINE_ENABLE) else 1
        size = width * rows if width is not None and rows is not None else None
        constant_fill = False
        if bits(value, m.NVC5B5_LAUNCH_DMA_REMAP_ENABLE):
            remap = reg.get(m.NVC5B5_SET_REMAP_COMPONENTS)
            if remap is None:
                size = None
            else:
                field_count = 1 + bits(remap, m.NVC5B5_SET_REMAP_COMPONENTS_NUM_DST_COMPONENTS)
                fields = (m.NVC5B5_SET_REMAP_COMPONENTS_DST_X, m.NVC5B5_SET_REMAP_COMPONENTS_DST_Y,
                          m.NVC5B5_SET_REMAP_COMPONENTS_DST_Z, m.NVC5B5_SET_REMAP_COMPONENTS_DST_W)
                selectors = [bits(remap, field) for field in fields[:field_count]]
                # NVK fills with CONST_A and leaves OFFSET_IN alone.
                # vulkan/nvk_cmd_copy.c:915–963.
                constant_fill = all(selector >= m.NVC5B5_SET_REMAP_COMPONENTS_DST_X_CONST_A
                                    for selector in selectors)
                if size is not None:
                    size *= (1 + bits(remap, m.NVC5B5_SET_REMAP_COMPONENTS_COMPONENT_SIZE)) * sum(
                        selector != m.NVC5B5_SET_REMAP_COMPONENTS_DST_X_NO_WRITE for selector in selectors)
        report.copy("ce", None if constant_fill else src, dst, size, constant_fill)
        return True
    if cls == m.CLASS_902D and method == m.NV902D_PIXELS_FROM_MEMORY_SRC_Y0_INT:
        src = address(reg, m.NV902D_SET_SRC_OFFSET_UPPER, m.NV902D_SET_SRC_OFFSET_LOWER)
        dst = address(reg, m.NV902D_SET_DST_OFFSET_UPPER, m.NV902D_SET_DST_OFFSET_LOWER)
        width, height = (reg.get(m.NV902D_SET_PIXELS_FROM_MEMORY_DST_WIDTH),
                         reg.get(m.NV902D_SET_PIXELS_FROM_MEMORY_DST_HEIGHT))
        fmt = bits(reg.get(m.NV902D_SET_DST_FORMAT, 0), m.NV902D_SET_DST_FORMAT_V)
        rgba = fmt in (m.NV902D_SET_DST_FORMAT_V_A8R8G8B8, m.NV902D_SET_DST_FORMAT_V_A8B8G8R8,
                       m.NV902D_SET_DST_FORMAT_V_X8R8G8B8)
        report.copy("2d", src, dst, width * height * 4 if rgba and width is not None and height is not None else None)
        return True
    if cls == m.CLASS_9039 and method == m.NV9039_LAUNCH_DMA:
        inline = bool(bits(value, m.NV9039_LAUNCH_DMA_SRC_INLINE))
        src = None if inline else address(reg, m.NV9039_OFFSET_IN_UPPER, m.NV9039_OFFSET_IN)
        dst = address(reg, m.NV9039_OFFSET_OUT_UPPER, m.NV9039_OFFSET_OUT)
        width, height = reg.get(m.NV9039_LINE_LENGTH_IN), reg.get(m.NV9039_LINE_COUNT)
        report.copy("m2mf", src, dst, width * height if width is not None and height is not None else None, inline)
        return True
    if cls in COMPUTE and method == m.NVC5C0_LAUNCH_DMA:
        dst = address(reg, m.NVC5C0_OFFSET_OUT_UPPER, m.NVC5C0_OFFSET_OUT)
        width, height = reg.get(m.NVC5C0_LINE_LENGTH_IN), reg.get(m.NVC5C0_LINE_COUNT)
        report.copy("compute_inline", None, dst, width * height if width is not None and height is not None else None, True)
        return True
    return False


def packet(report, sub, first, opcode, data):
    channel = report.channel
    if first == m.NVC36F_SET_OBJECT and data and data[0] is not None:
        channel.set_object(sub, data[0], report)
        report.counts["set_object"] += 1
        # Incrementing packets can include methods following SET_OBJECT.
        if opcode in (m.NVC36F_DMA_INCR_OPCODE_VALUE, m.NVC36F_DMA_ONEINCR_OPCODE_VALUE):
            first += WORD.size
        if opcode == m.NVC36F_DMA_ONEINCR_OPCODE_VALUE:
            opcode = m.NVC36F_DMA_NONINCR_OPCODE_VALUE
        data = data[1:]
    cls = channel.klass(sub, report) if first not in HOST else channel.classes.get(sub)
    if opcode == m.NVC36F_DMA_ONEINCR_OPCODE_VALUE and cls in THREED + COMPUTE:
        if macro(report, cls, sub, first, data):
            return
    registers = channel.registers.setdefault(sub, {})
    inline_constant = False
    for i, value in enumerate(data):
        step = i if opcode == m.NVC36F_DMA_INCR_OPCODE_VALUE else min(i, 1) if opcode == m.NVC36F_DMA_ONEINCR_OPCODE_VALUE else 0
        method = first + WORD.size * step
        if value is None:
            registers.pop(method, None)
            continue
        if method in HOST:
            report.counts[f"host_{HOST[method]}"] += 1
            if method == m.NVC36F_SEM_EXECUTE:
                report.counts[f"host_semaphore_op_{bits(value, m.NVC36F_SEM_EXECUTE_OPERATION)}"] += 1
            if method == m.NVC36F_SEMAPHORED:
                report.counts[f"host_legacy_semaphore_op_{bits(value, m.NVC36F_SEMAPHORED_OPERATION)}"] += 1
            if method == m.NVC36F_MEM_OP_D:
                report.counts[f"host_memory_op_{bits(value, m.NVC36F_MEM_OP_D_OPERATION)}"] += 1
            continue
        if cls is None:
            cls = channel.klass(sub, report)
        previous = registers.get(method)
        registers[method] = value
        if cls in THREED and indexed(method, m.NVC597_LOAD_CONSTANT_BUFFER, 16) is not None:
            if not inline_constant:
                report.counts["inline_constant_updates"] += 1
                inline_constant = True
            report.counts["inline_constant_bytes"] += WORD.size
            va = address(registers, m.NVC597_SET_CONSTANT_BUFFER_SELECTOR_B, m.NVC597_SET_CONSTANT_BUFFER_SELECTOR_C)
            report.resource((sub, "inline_constant_destination", 0), va, "3D")
        elif (cls == m.CLASS_9039 and method == m.NV9039_LOAD_INLINE_DATA
              or cls in COMPUTE and method == m.NVC5C0_LOAD_INLINE_DATA):
            report.counts["inline_dma_words"] += 1
        elif cls in THREED + COMPUTE and resource_method(report, cls, sub, method, value, previous, registers):
            pass
        elif transfer_method(report, cls, method, value, registers):
            pass
        else:
            report.state[(cls or 0, method)] += 1
            report.counts["state_words"] += 1
            if i == 0 or opcode == m.NVC36F_DMA_INCR_OPCODE_VALUE or (
                    i == 1 and opcode == m.NVC36F_DMA_ONEINCR_OPCODE_VALUE):
                report.counts["state_methods"] += 1


def decode_pushes(report, pushes, words):
    pending = None
    for va, offset, length, flags, reason, reserved in pushes:
        if reserved or reason >= len(REASONS):
            raise DecodeError("invalid push metadata")
        if reason:
            report.counts[f"push_{REASONS[reason]}"] += 1
            # An indirect GPFIFO can carry the remainder of an open packet.
            # Retain the packet shape, but invalidate GPU state once the
            # uncaptured entry exceeds that known payload.
            if pending is not None and length % WORD.size == 0:
                sub, method, op, count, data = pending
                consumed = min(count - len(data), length // WORD.size)
                data.extend([None] * consumed)
                if len(data) == count:
                    packet(report, sub, method, op, data)
                    pending = None
                if consumed * WORD.size == length:
                    continue
            report.channel.invalidate()
            pending = None
            continue
        if length == 0 or length % WORD.size or offset % WORD.size or offset + length > len(words):
            raise DecodeError(f"truncated or unaligned push at {va:#x}")
        for (word,) in WORD.iter_unpack(memoryview(words)[offset:offset + length]):
            if pending is not None:
                sub, method, op, count, data = pending
                data.append(word)
                if len(data) == count:
                    packet(report, sub, method, op, data)
                    pending = None
                continue
            if word == m.NVC36F_DMA_NOP:
                report.counts["host_dma_nop"] += 1
                continue
            op = bits(word, m.NVC36F_DMA_INCR_OPCODE)
            sub = bits(word, m.NVC36F_DMA_INCR_SUBCHANNEL)
            method = bits(word, m.NVC36F_DMA_INCR_ADDRESS) * WORD.size
            count = bits(word, m.NVC36F_DMA_INCR_COUNT)
            if op == m.NVC36F_DMA_IMMD_OPCODE_VALUE:
                packet(report, sub, method, op, [count])
            elif op in (m.NVC36F_DMA_INCR_OPCODE_VALUE, m.NVC36F_DMA_NONINCR_OPCODE_VALUE,
                        m.NVC36F_DMA_ONEINCR_OPCODE_VALUE):
                if count:
                    pending = (sub, method, op, count, [])
                else:
                    report.counts["empty_packets"] += 1
            elif op == m.NVC36F_DMA_ENDSEG_OPCODE_VALUE:
                break
            else:
                report.counts["unsupported_packet_headers"] += 1
                report.channel.invalidate()
                break
    if pending is not None:
        raise DecodeError("truncated method payload at end of job")


def top_methods(state):
    return [{"class": f"{cls:#06x}" if cls else "unknown", "method": f"{method:#06x}", "words": count}
            for (cls, method), count in sorted(state.items(), key=lambda item: (-item[1], item[0]))[:30]]


def bind_rate(counts):
    draws = counts["draws_with_known_count"]
    if not draws or counts["indirect_calls_with_unknown_draw_count"]:
        return None
    return counts["mme_dma_constant_binds"] / draws


def decode(path, width=None, height=None):
    header, data = load_capture(path)
    maps = Mappings(data["mappings_start"], data["mappings_end"])
    inventory = defaultdict(dict)
    for file, channel, handle, cls, _ in data["objects"]:
        inventory[file, channel][handle] = cls
    descriptors = defaultdict(dict)
    for va, value, job, reason in data.get("descriptors", ()):
        if job >= len(data["jobs"]) or reason >= len(REASONS):
            raise DecodeError("invalid descriptor record")
        descriptors[job].setdefault(va, (value, reason))
    channels = {}
    counts, macros, state, bytes_by_direction = Counter(), Counter(), Counter(), Counter()
    by_resource, gart, jobs, readbacks = defaultdict(Counter), {}, [], []
    expected = 0
    frame_start = 0
    frame_counts, frame_copy_bytes = Counter(), Counter()
    frame_queue_us = frame_gpu_us = 0
    known_sizes = [width * height * 4] if width and height else [
        x * y * 4 for x, y in ((1280, 720), (1920, 1080), (2560, 1440), (3840, 2160))]
    for file, queued, submitted, completed, pid, channel, slot, seq, start, count, waits, signals in data["jobs"]:
        if start != expected or count > 512 or start + count > len(data["pushes"]):
            raise DecodeError("invalid job push range")
        expected += count
        if submitted and submitted < queued or completed and (not submitted or completed < submitted):
            raise DecodeError("non-monotonic timestamps")
        key = (file, channel)
        if key not in channels:
            channels[key] = Channel(inventory[key])
        report = Report(file, maps, channels[key], descriptors.get(len(jobs), {}))
        pushes = data["pushes"][start:start + count]
        decode_pushes(report, pushes, data["words"])
        counts.update(report.counts)
        macros.update(report.macros)
        state.update(report.state)
        bytes_by_direction.update(report.copy_bytes)
        frame_counts.update(report.counts)
        frame_copy_bytes.update(report.copy_bytes)
        resource_summary = defaultdict(Counter)
        for resource in report.resources.values():
            resource_summary[resource["kind"]][resource["domain"]] += 1
        for kind, summary in resource_summary.items():
            by_resource[kind].update(summary)
        for bo, size in report.gart.items():
            item = gart.setdefault((file, bo), {"file": file, "bo": bo, "size": size, "jobs": 0})
            item["jobs"] += 1
        readback_sizes = [copy["bytes"] or 0 for copy in report.copies
                          if copy["destination"]["domain"] == "GART" and copy["engine"] in ("ce", "2d")]
        readback_bytes = sum(readback_sizes)
        candidate_sizes = [readback_bytes, *readback_sizes]
        frame_queue_us += submitted - queued if submitted else 0
        frame_gpu_us += completed - submitted if completed else 0
        readback = any(size * 85 <= candidate * 100 <= size * 115
                       for size in known_sizes for candidate in candidate_sizes)
        jobs.append({"file": file, "pid": pid, "channel": channel, "hardware_slot": slot, "sequence": seq,
                     "push_count": count, "push_bytes": sum(push[2] for push in pushes),
                     "captured_bytes": sum(push[2] for push in pushes if not push[4]),
                     "waits": waits, "signals": signals, "queued_us": queued, "submitted_us": submitted,
                     "completed_us": completed, "queue_us": submitted - queued if submitted else None,
                     "gpu_us": completed - submitted if completed else None,
                     "assumed_subchannels": report.assumed, "counts": report.counts,
                     "macros": report.macros, "bindless_binds_per_draw": bind_rate(report.counts), "other_top30": top_methods(report.state),
                     "resource_counts": dict(resource_summary), "resources": list(report.resources.values()),
                     "copies": report.copies, "copy_bytes_by_direction": report.copy_bytes,
                     "full_frame_readback_candidate": readback, "readback_bytes": readback_bytes})
        if readback:
            readbacks.append({"first_job": frame_start, "last_job": len(jobs) - 1, "counts": dict(frame_counts),
                              "bindless_binds_per_draw": bind_rate(frame_counts),
                              "copy_bytes_by_direction": dict(frame_copy_bytes),
                              "summed_observed_gpu_us": frame_gpu_us, "summed_observed_queue_us": frame_queue_us})
            frame_queue_us = frame_gpu_us = 0
            frame_counts.clear()
            frame_copy_bytes.clear()
            frame_start = len(jobs)
    if expected != len(data["pushes"]):
        raise DecodeError("orphaned push records")
    return {"capture": header, "assumed_subchannels": any(job["assumed_subchannels"] for job in jobs),
            "jobs": jobs, "totals": {"counts": counts, "macros": macros, "bindless_binds_per_draw": bind_rate(counts), "other_top30": top_methods(state),
                                      "resource_counts": dict(by_resource), "copy_bytes_by_direction": bytes_by_direction},
            "gart_engine_bos": list(gart.values()), "per_readback": readbacks,
            "trailing_jobs_without_readback": len(jobs) - frame_start}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("--output", "-o", type=Path, help="write JSON here instead of stdout")
    parser.add_argument("--width", type=int)
    parser.add_argument("--height", type=int)
    args = parser.parse_args()
    if args.width is not None or args.height is not None:
        if not args.width or not args.height or args.width < 1 or args.height < 1:
            parser.error("--width and --height must both be positive")
    try:
        report = decode(args.capture, args.width, args.height)
        if args.output:
            with args.output.open("w") as stream:
                json.dump(report, stream, indent=2)
                stream.write("\n")
        else:
            json.dump(report, sys.stdout, indent=2)
            print()
    except (DecodeError, OSError) as error:
        print(f"nv_exec_decode: {error}", file=sys.stderr)
        return 1
    counts = report["totals"]["counts"]
    print(f"{len(report['jobs'])} jobs, {sum(v for k, v in counts.items() if k.startswith('draw_'))} draw calls, "
          f"{counts['dispatch'] + counts['dispatch_indirect']} dispatches, {len(report['per_readback'])} readback candidates", file=sys.stderr)
    for kind, domains in sorted(report["totals"]["resource_counts"].items()):
        print(f"{kind}  VRAM {domains['VRAM']}  GART {domains['GART']}  unresolved {domains['unresolved']}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
