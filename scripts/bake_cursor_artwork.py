#!/usr/bin/env python3
"""Rasterize Brook's cursor outlines into native-size coverage masks."""
import math
import sys
from pathlib import Path

SIZES = (24, 32, 48, 64, 96, 128)
SAMPLES = 4

# Coordinates use a 24-unit canvas. Outer and inner outlines are authored
# separately to give the white artwork a dark, high-contrast edge.
ARROW = (
    ((2, 1), (18, 14), (11.5, 14.5), (15, 21), (11, 23), (7.5, 16), (2, 20)),
    ((3.3, 3.7), (14.7, 13), (9.5, 13.4), (13.2, 20.4), (11.6, 21.2), (8, 14), (3.3, 17.3)),
)
RESIZE = (
    ((2, 12), (8, 6), (8, 10), (16, 10), (16, 6), (22, 12), (16, 18), (16, 14), (8, 14), (8, 18)),
    ((4, 12), (6.8, 9.2), (6.8, 11.2), (17.2, 11.2), (17.2, 9.2),
     (20, 12), (17.2, 14.8), (17.2, 12.8), (6.8, 12.8), (6.8, 14.8)),
)


def rotate(polygon, angle):
    c, s = math.cos(angle), math.sin(angle)
    return [(12 + (x - 12) * c - (y - 12) * s, 12 + (x - 12) * s + (y - 12) * c)
            for x, y in polygon]


def mask(polygon, side):
    """Count covered subpixels in each pixel with a scanline polygon fill."""
    fine = side * SAMPLES
    points = [(x * fine / 24, y * fine / 24) for x, y in polygon]
    edges = list(zip(points, points[1:] + points[:1]))
    counts = bytearray(side * side)
    for row in range(fine):
        y = row + 0.5
        cuts = sorted(x0 + (y - y0) * (x1 - x0) / (y1 - y0)
                      for (x0, y0), (x1, y1) in edges if min(y0, y1) <= y < max(y0, y1))
        offset = (row // SAMPLES) * side
        for left, right in zip(cuts[::2], cuts[1::2]):
            for x in range(max(0, math.ceil(left - 0.5)), min(fine, math.ceil(right - 0.5))):
                counts[offset + x // SAMPLES] += 1
    return counts


def coverage(samples):
    return (samples * 15 + SAMPLES**2 // 2) // SAMPLES**2


def shape(side, outlines):
    outer, inner = (mask(polygon, side) for polygon in outlines)
    return [(coverage(a) << 4) | coverage(min(a, w)) for a, w in zip(outer, inner)]


def spinner(side):
    pixels = [0] * (side * side)
    for dot in range(8):
        angle = (dot - 2) * math.tau / 8
        cx, cy = 12 + 8 * math.cos(angle), 12 + 8 * math.sin(angle)
        circle = [(cx + 2.25 * math.cos(i * math.tau / 24), cy + 2.25 * math.sin(i * math.tau / 24))
                  for i in range(24)]
        for index, value in enumerate(mask(circle, side)):
            alpha = coverage(value)
            if alpha > pixels[index] >> 4:
                pixels[index] = (alpha << 4) | dot
    return pixels


# Drag-and-drop artwork (shapes 7-11). Built from primitives with boolean
# coverage on the supersampled grid: each row is a Python int bitset.
def rows(polygon, side):
    fine = side * SAMPLES
    points = [(x * fine / 24, y * fine / 24) for x, y in polygon]
    edges = list(zip(points, points[1:] + points[:1]))
    out = [0] * fine
    for row in range(fine):
        y = row + 0.5
        cuts = sorted(x0 + (y - y0) * (x1 - x0) / (y1 - y0)
                      for (x0, y0), (x1, y1) in edges if min(y0, y1) <= y < max(y0, y1))
        bits = 0
        for left, right in zip(cuts[::2], cuts[1::2]):
            a, b = max(0, math.ceil(left - 0.5)), min(fine, math.ceil(right - 0.5))
            if b > a:
                bits |= (1 << b) - (1 << a)
        out[row] = bits
    return out


def union(*layers):
    return [__import__("functools").reduce(lambda a, b: a | b, column, 0) for column in zip(*layers)]


def minus(a, b):
    return [x & ~y for x, y in zip(a, b)]


def counts(layer, side):
    fine = side * SAMPLES
    block = (1 << SAMPLES) - 1
    out = bytearray(side * side)
    for row in range(fine):
        bits = layer[row]
        if not bits:
            continue
        base = (row // SAMPLES) * side
        for x in range(side):
            chunk = (bits >> (x * SAMPLES)) & block
            if chunk:
                out[base + x] += bin(chunk).count("1")
    return out


def encode(outer, inner, side):
    a, w = counts(outer, side), counts(inner, side)
    return [(coverage(x) << 4) | coverage(min(x, y)) for x, y in zip(a, w)]


def circle(cx, cy, r, n=28):
    return [(cx + r * math.cos(i * math.tau / n), cy + r * math.sin(i * math.tau / n)) for i in range(n)]


def capsule(x0, y0, x1, y1, r, n=14):
    angle = math.atan2(y1 - y0, x1 - x0)
    points = [(x1 + r * math.cos(angle - math.pi / 2 + i * math.pi / n), y1 + r * math.sin(angle - math.pi / 2 + i * math.pi / n))
              for i in range(n + 1)]
    points += [(x0 + r * math.cos(angle + math.pi / 2 + i * math.pi / n), y0 + r * math.sin(angle + math.pi / 2 + i * math.pi / n))
               for i in range(n + 1)]
    return points


def rect(x0, y0, x1, y1):
    return [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]


def rounded(x0, y0, x1, y1, r, n=6):
    points = []
    for cx, cy, start in ((x1 - r, y0 + r, -math.pi / 2), (x1 - r, y1 - r, 0),
                          (x0 + r, y1 - r, math.pi / 2), (x0 + r, y0 + r, math.pi)):
        points += [(cx + r * math.cos(start + i * math.pi / 2 / n), cy + r * math.sin(start + i * math.pi / 2 / n))
                   for i in range(n + 1)]
    return points


RIM = 1.1          # dark edge, as the arrow's outer/inner outlines
KNUCKLES = (5.6, 8.1, 10.6, 13.0)
BADGE = (18.5, 18.5)


def hand(side, grow):
    parts = [rounded(4 - grow, 5 - grow, 14 + grow, 14.5 + grow, 2.6 + grow)]
    parts += [circle(x, 5.2, 1.4 + grow) for x in KNUCKLES]
    parts.append(capsule(4.2, 8.6, 2.3, 11.8, 1.4 + grow))
    return union(*(rows(part, side) for part in parts))


def grab(side, with_file):
    outer, inner = hand(side, RIM), hand(side, 0)
    # Curled fingers: short creases down from the valleys between knuckles.
    creases = union(*(rows(rect(x - 0.3, 4.4, x + 0.3, 7.6), side)
                      for x in ((KNUCKLES[i] + KNUCKLES[i + 1]) / 2 for i in range(3))))
    inner = minus(inner, creases)
    if not with_file:
        return encode(outer, inner, side)
    sheet = ((9, 9), (14.5, 9), (17, 11.5), (17, 19.5), (9, 19.5))
    sheet_outer = ((9 - RIM, 9 - RIM), (14.5 + RIM / 2, 9 - RIM), (17 + RIM, 11.5 - RIM / 2),
                   (17 + RIM, 19.5 + RIM), (9 - RIM, 19.5 + RIM))
    paper_outer, paper = rows(sheet_outer, side), rows(sheet, side)
    fold = union(rows(rect(14.2, 9, 14.8, 11.8), side), rows(rect(14.2, 11.2, 17, 11.8), side))
    lines = union(*(rows(rect(10.6, y - 0.4, 15.4, y + 0.4), side) for y in (13.8, 15.8, 17.8)))
    outer = union(outer, paper_outer)
    inner = union(minus(inner, paper_outer), minus(paper, union(fold, lines)))
    return encode(outer, inner, side)


def badge(side):
    """The status disc: outer coverage is the disc, white is its fill."""
    return encode(rows(circle(*BADGE, 4.7, 36), side), rows(circle(*BADGE, 3.7, 36), side), side)


def glyph(side, plus):
    cx, cy = BADGE
    arms = [rect(cx - 2.3, cy - 0.65, cx + 2.3, cy + 0.65)]
    if plus:
        arms.append(rect(cx - 0.65, cy - 2.3, cx + 0.65, cy + 2.3))
    layer = union(*(rows(arm, side) for arm in arms))
    return encode(layer, layer, side)


def main(path):
    outlines = [ARROW] + [tuple(rotate(p, angle) for p in RESIZE)
                          for angle in (0, math.pi / 2, math.pi / 4, -math.pi / 4)]
    outlines.append((
        ((7, 5), (17, 5), (17, 10), (20, 10), (23, 12), (20, 14), (17, 14), (17, 19),
         (7, 19), (7, 14), (4, 14), (1, 12), (4, 10), (7, 10)),
        ((9, 7), (15, 7), (15, 17), (9, 17)),
    ))
    with path.open("w") as out:
        out.write("// Generated by scripts/bake_cursor_artwork.py.\n")
        for side in SIZES:
            dnd = [grab(side, False), grab(side, True), badge(side), glyph(side, True), glyph(side, False)]
            for kind, pixels in enumerate([shape(side, p) for p in outlines] + [spinner(side // 3)] + dnd):
                out.write(f"static constexpr uint8_t cursor_{side}_{kind}[] = {{\n")
                for row in range(0, len(pixels), 32):
                    out.write("    " + ",".join(str(pixel) for pixel in pixels[row:row + 32]) + ",\n")
                out.write("};\n")
        out.write("static constexpr CursorArtwork artwork[] = {\n")
        for side in SIZES:
            out.write(f"    {{{side}, {{" + ", ".join(f"cursor_{side}_{kind}" for kind in range(12)) + "}},\n")
        out.write("};\n")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
