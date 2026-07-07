#!/usr/bin/env python
"""Convert res/icc.png to res/icc.ico (multi-size ICO)"""
from PIL import Image
import sys

png_path = 'D:/work/icc/res/images.png'
ico_path = 'D:/work/icc/res/icc.ico'

try:
    img = Image.open(png_path)
    if img.mode != 'RGBA':
        img = img.convert('RGBA')
    SIZES = [256, 128, 64, 48, 32, 16]
    icons = [img.resize((s, s), Image.LANCZOS) for s in SIZES]
    icons[0].save(ico_path, format='ICO', sizes=[(s, s) for s in SIZES])
    print(f'OK: {png_path} -> {ico_path} ({len(SIZES)} sizes)')
except Exception as e:
    print(f'ERROR: {e}', file=sys.stderr)
    sys.exit(1)
