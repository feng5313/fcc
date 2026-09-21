#!/usr/bin/env python
"""Convert res/fcc.png (fallback res/images.png) to res/fcc.ico (multi-size ICO)."""
from PIL import Image
import os
import sys

_root = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
_res = os.path.join(_root, "res")
png_path = os.path.join(_res, "fcc.png")
if not os.path.isfile(png_path):
    png_path = os.path.join(_res, "images.png")
ico_path = os.path.join(_res, "fcc.ico")

try:
    img = Image.open(png_path)
    if img.mode != "RGBA":
        img = img.convert("RGBA")
    SIZES = [512, 256, 128, 64, 48, 32, 16]
    icons = [img.resize((s, s), Image.LANCZOS) for s in SIZES]
    icons[0].save(ico_path, format="ICO", sizes=[(s, s) for s in SIZES])
    print("OK: %s -> %s (%d sizes)" % (png_path, ico_path, len(SIZES)))
except Exception as e:
    print("ERROR: %s" % e, file=sys.stderr)
    sys.exit(1)
