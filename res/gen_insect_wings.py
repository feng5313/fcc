#!/usr/bin/env python
"""Convert res/textures/翅膀PNG -> insect_wing_data.h (C byte arrays for embedding)
Scans res/textures for known wing PNG files by listing directory.
NO hardcoded Chinese filenames in Python — uses os.listdir + pattern matching.
"""
import sys, os, struct, argparse

_root = os.path.normpath(os.path.join(os.path.dirname(__file__), '..'))
_src_dir = os.path.join(_root, 'res', 'textures')
_default_dst = os.path.join(_root, 'build', 'insect_wing_data.h')

parser = argparse.ArgumentParser(description='Generate insect_wing_data.h from res/textures/*.png')
parser.add_argument('--output', default=_default_dst,
                    help='Output header file path (default: build/insect_wing_data.h)')
args = parser.parse_args()
_dst = os.path.normpath(args.output)

# Species mapping: (variant_index, species_key, fore_keyword, hind_keyword)
# Keywords are ASCII-safe substrings to match against directory listing
# After copying, files are: 凤蝶上翅.png, 凤蝶下翅.png, etc.
# We match by byte pattern: 上翅=fore, 下翅=hind
# species: 凤蝶=swallow(v1), 粉蝶=pierid(v2), 斑蝶=monarch(v3)
SPECIES_MAP = [
    (1, 'swallow', b'\xe5\x87\xa4\xe8\x9d\xb6', b'\xe4\xb8\x8a\xe7\xbf\x85', b'\xe4\xb8\x8b\xe7\xbf\x85'),  # 凤蝶 上翅 下翅
    (2, 'pierid',  b'\xe7\xb2\x89\xe8\x9d\xb6', b'\xe4\xb8\x8a\xe7\xbf\x85', b'\xe4\xb8\x8b\xe7\xbf\x85'),  # 粉蝶 上翅 下翅
    (3, 'monarch', b'\xe6\x96\x91\xe8\x9d\xb6', b'\xe4\xb8\x8a\xe7\xbf\x85', b'\xe4\xb8\x8b\xe7\xbf\x85'),  # 斑蝶 上翅 下翅
]

# Scan directory
all_files = {}
if os.path.isdir(_src_dir):
    for fname in os.listdir(_src_dir):
        if fname.lower().endswith('.png'):
            fpath = os.path.join(_src_dir, fname)
            fname_bytes = fname.encode('utf-8')
            all_files[fname_bytes] = fpath

lines = []
lines.append('#pragma once')
lines.append('// Auto-generated from res/textures wing PNGs -- DO NOT EDIT')
lines.append('// Embedded butterfly wing PNGs with alpha channel')
lines.append('#include <cstdint>')
lines.append('')

total_bytes = 0
found_count = 0

for var_idx, species, sp_bytes, fore_bytes, hind_bytes in SPECIES_MAP:
    fore_path = None
    hind_path = None
    for fb, fp in all_files.items():
        if sp_bytes in fb and fore_bytes in fb:
            fore_path = fp
        elif sp_bytes in fb and hind_bytes in fb:
            hind_path = fp

    for wing_type, wpath in [('fore', fore_path), ('hind', hind_path)]:
        if not wpath:
            print(f'WARNING: {species} {wing_type} wing PNG not found')
            # Write empty placeholder
            lines.append(f'static const unsigned char insect_wing_{species}_{wing_type}_data[1] = {{0}};')
            lines.append(f'static constexpr size_t insect_wing_{species}_{wing_type}_size = 0;')
            lines.append('')
            continue
        with open(wpath, 'rb') as f:
            data = f.read()
        total_bytes += len(data)
        var_name = f'insect_wing_{species}_{wing_type}'
        lines.append(f'// {species}_{wing_type}: {len(data)} bytes')
        lines.append(f'static const unsigned char {var_name}_data[{len(data)}] = {{')
        for i in range(0, len(data), 16):
            chunk = data[i:i+16]
            hex_vals = ', '.join(f'0x{b:02x}' for b in chunk)
            lines.append(f'    {hex_vals},')
        if lines[-1].endswith(','):
            lines[-1] = lines[-1][:-1]
        lines.append('};')
        lines.append(f'static constexpr size_t {var_name}_size = sizeof({var_name}_data);')
        lines.append('')
        found_count += 1

content = '\n'.join(lines) + '\n'
os.makedirs(os.path.dirname(_dst) or '.', exist_ok=True)
with open(_dst, 'w', newline='\n') as f:
    f.write(content)
print(f'OK: {found_count} wings, {total_bytes} bytes total -> {_dst}')
