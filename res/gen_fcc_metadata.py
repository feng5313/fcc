#!/usr/bin/env python
"""Convert res/.fcc_cache/fcc.jpg.fcc.json -> fcc_metadata.h (C string for embedding)

Default output is build/fcc_metadata.h (generated, not in git).
Use --output <path> to override.
"""
import sys, os, argparse

_root = os.path.normpath(os.path.join(os.path.dirname(__file__), '..'))
_default_src = os.path.join(_root, 'res', '.fcc_cache', 'fcc.jpg.fcc.json')
_default_dst = os.path.join(_root, 'build', 'fcc_metadata.h')

parser = argparse.ArgumentParser(description='Generate fcc_metadata.h from fcc.jpg.fcc.json')
parser.add_argument('--output', default=_default_dst,
                    help='Output header file path (default: build/fcc_metadata.h)')
args = parser.parse_args()

src = _default_src
dst = os.path.normpath(args.output)

with open(src, 'r', encoding='utf-8') as f:
    raw = f.read()

# Escape for C string literal: backslash, quote, newlines, etc.
def c_escape(s):
    out = []
    for ch in s:
        if ch == '\\':
            out.append('\\\\')
        elif ch == '"':
            out.append('\\"')
        elif ch == '\n':
            out.append('\\n')
        elif ch == '\r':
            out.append('\\r')
        elif ch == '\t':
            out.append('\\t')
        elif ord(ch) < 32:
            out.append(f'\\x{ord(ch):02x}')
        else:
            out.append(ch)
    return ''.join(out)

lines = []
lines.append('#pragma once')
lines.append('// Auto-generated from res/.fcc_cache/fcc.jpg.fcc.json -- DO NOT EDIT')
lines.append(f'// Size: {len(raw)} bytes')
lines.append('static const char fcc_metadata_json[] =')

# Split raw into chunks, then escape each chunk independently.
# This prevents escape sequences from being split across C string literals.
CHUNK = 4000
for i in range(0, len(raw), CHUNK):
    chunk = c_escape(raw[i:i+CHUNK])
    lines.append(f'    "{chunk}"')

lines.append('    ;')
lines.append(f'static constexpr size_t fcc_metadata_json_size = sizeof(fcc_metadata_json) - 1;')

content = '\n'.join(lines) + '\n'

# Only write if content changed (avoids unnecessary rebuilds)
if os.path.exists(dst):
    with open(dst, 'r', encoding='utf-8') as f:
        old = f.read()
    if old == content:
        print(f'OK: {dst} up to date ({len(raw)} bytes)')
        sys.exit(0)

os.makedirs(os.path.dirname(dst) or '.', exist_ok=True)
with open(dst, 'w', newline='\n') as f:
    f.write(content)
print(f'OK: {src} -> {dst} ({len(raw)} bytes)')
