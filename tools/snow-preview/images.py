#!/usr/bin/env python3
"""Helpers for run-snow-preview.sh (host only).

  images.py wallpaper SRC.png OUT.rgb WIDTH HEIGHT   cover-fit, Lanczos, raw RGB
  images.py png DIR                                  convert DIR/*.ppm to PNG, delete the PPMs
"""
import sys
from pathlib import Path
from PIL import Image


def wallpaper(src, out, width, height):
    image = Image.open(src).convert("RGB")
    scale = max(width / image.width, height / image.height)
    size = (round(image.width * scale), round(image.height * scale))
    image = image.resize(size, Image.LANCZOS)
    left, top = (size[0] - width) // 2, (size[1] - height) // 2
    image = image.crop((left, top, left + width, top + height))
    Path(out).write_bytes(image.tobytes())


def to_png(directory):
    for ppm in sorted(Path(directory).glob("*.ppm")):
        Image.open(ppm).save(ppm.with_suffix(".png"), optimize=False, compress_level=6)
        ppm.unlink()


if __name__ == "__main__":
    if sys.argv[1] == "wallpaper":
        wallpaper(sys.argv[2], sys.argv[3], int(sys.argv[4]), int(sys.argv[5]))
    elif sys.argv[1] == "png":
        to_png(sys.argv[2])
    else:
        sys.exit(__doc__)
