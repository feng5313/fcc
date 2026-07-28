#!/usr/bin/env python
"""Embed res/sounds/firework/*.mp3 → build/firework_mp3.h (MP3 only, like fcc.jpg).

PCM is decoded asynchronously at runtime — do NOT bake PCM into the binary.
"""
import argparse
import os
import re
import sys

_root = os.path.normpath(os.path.join(os.path.dirname(__file__), ".."))
_default_src = os.path.join(_root, "res", "sounds", "firework")
_default_dst = os.path.join(_root, "build", "firework_mp3.h")

BANKS = [
    ("up", 3),
    ("light_boom", 3),
    ("heavy_boom", 2),
    ("crackle", 2),
]


def c_ident(name: str) -> str:
    return re.sub(r"[^A-Za-z0-9_]", "_", name)


def emit_bytes(ident: str, data: bytes, lines: list) -> None:
    lines.append(f"static const unsigned char {ident}[{len(data)}] = {{")
    for i in range(0, len(data), 16):
        chunk = data[i : i + 16]
        hex_vals = ", ".join(f"0x{b:02x}" for b in chunk)
        lines.append(f"    {hex_vals},")
    if lines[-1].endswith(","):
        lines[-1] = lines[-1][:-1]
    lines.append("};")
    lines.append(f"static constexpr size_t {ident}_len = sizeof({ident});")
    lines.append("")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--src", default=_default_src)
    parser.add_argument("--output", default=_default_dst)
    args = parser.parse_args()

    src_dir = os.path.normpath(args.src)
    dst = os.path.normpath(args.output)
    if not os.path.isdir(src_dir):
        print(f"FAIL: missing {src_dir}", file=sys.stderr)
        return 1

    entries = []
    total = 0
    for prefix, count in BANKS:
        for i in range(1, count + 1):
            fname = f"{prefix}{i}.mp3"
            path = os.path.join(src_dir, fname)
            if not os.path.isfile(path):
                print(f"FAIL: missing {path}", file=sys.stderr)
                return 1
            data = open(path, "rb").read()
            if len(data) < 64:
                print(f"FAIL: too small {path}", file=sys.stderr)
                return 1
            entries.append((prefix, i, fname, data))
            total += len(data)

    lines = []
    lines.append("#pragma once")
    lines.append("// Auto-generated from res/sounds/firework/*.mp3 — DO NOT EDIT")
    lines.append(f"// Clips: {len(entries)}, mp3-only total {total} bytes (no PCM bake)")
    lines.append("#include <cstddef>")
    lines.append("")
    lines.append("struct FireworkEmbeddedMp3 {")
    lines.append("    const char* name;")
    lines.append("    const char* bank;   // up / light_boom / heavy_boom / crackle")
    lines.append("    int index;")
    lines.append("    const unsigned char* mp3;")
    lines.append("    size_t mp3Size;")
    lines.append("};")
    lines.append("")

    for prefix, i, fname, data in entries:
        emit_bytes(c_ident(f"fw_mp3_{prefix}{i}"), data, lines)

    lines.append(f"static const FireworkEmbeddedMp3 g_firework_mp3_table[{len(entries)}] = {{")
    for prefix, i, fname, data in entries:
        ident = c_ident(f"fw_mp3_{prefix}{i}")
        lines.append(
            f'    {{ "{fname}", "{prefix}", {i}, {ident}, {ident}_len }},'
        )
    if lines[-1].endswith(","):
        lines[-1] = lines[-1][:-1]
    lines.append("};")
    lines.append(
        "static constexpr size_t g_firework_mp3_count = "
        "sizeof(g_firework_mp3_table) / sizeof(g_firework_mp3_table[0]);"
    )
    lines.append("")

    content = "\n".join(lines) + "\n"
    if os.path.exists(dst):
        with open(dst, "r", encoding="utf-8") as f:
            if f.read() == content:
                print(f"OK: {dst} up to date ({total} bytes, {len(entries)} mp3)")
                return 0
    os.makedirs(os.path.dirname(dst) or ".", exist_ok=True)
    with open(dst, "w", newline="\n", encoding="utf-8") as f:
        f.write(content)
    print(f"OK: {src_dir} -> {dst} ({total} bytes, {len(entries)} mp3)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
