#!/usr/bin/env python
"""Convert res/fcc.png to res/fcc.ico (multi-size ICO)"""
from PIL import Image
import sys

png_path = 'D:/work/fcc/res/fcc.png'
ico_path = 'D:/work/fcc/res/fcc.ico'

try:
    img = Image.open(png_path)
    if img.mode != 'RGBA':
        img = img.convert('RGBA')
    SIZES = [512, 256, 128, 64, 48, 32, 16]
    icons = [img.resize((s, s), Image.LANCZOS) for s in SIZES]
    icons[0].save(ico_path, format='ICO', sizes=[(s, s) for s in SIZES])
    print(f'OK: {png_path} -> {ico_path} ({len(SIZES)} sizes)')
except Exception as e:
    print(f'ERROR: {e}', file=sys.stderr)
    sys.exit(1)
