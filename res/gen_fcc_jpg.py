#!/usr/bin/env python
"""Convert res/fcc.jpg -> src/fcc_jpg.h (C byte array for embedding)"""
import sys, os

src = os.path.normpath(os.path.join(os.path.dirname(__file__), '..', 'res', 'fcc.jpg'))
dst = os.path.normpath(os.path.join(os.path.dirname(__file__), '..', 'src', 'fcc_jpg.h'))

with open(src, 'rb') as f:
    data = f.read()

lines = []
lines.append('#pragma once')
lines.append('// Auto-generated from res/fcc.jpg -- DO NOT EDIT')
lines.append(f'// Size: {len(data)} bytes')
lines.append(f'static const unsigned char fcc_jpg_data[{len(data)}] = {{')

for i in range(0, len(data), 16):
    chunk = data[i:i+16]
    hex_vals = ', '.join(f'0x{b:02x}' for b in chunk)
    lines.append(f'    {hex_vals},')

# Remove trailing comma on last data line
if lines[-1].endswith(','):
    lines[-1] = lines[-1][:-1]

lines.append('};')
lines.append(f'static constexpr size_t fcc_jpg_size = sizeof(fcc_jpg_data);')

content = '\n'.join(lines) + '\n'

# Only write if content changed (avoids unnecessary rebuilds)
if os.path.exists(dst):
    with open(dst, 'r') as f:
        old = f.read()
    if old == content:
        print(f'OK: {dst} up to date ({len(data)} bytes)')
        sys.exit(0)

with open(dst, 'w', newline='\n') as f:
    f.write(content)
print(f'OK: {src} -> {dst} ({len(data)} bytes, {len(lines)} lines)')
