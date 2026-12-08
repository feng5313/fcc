#!/usr/bin/env python3
"""g_viewer 直接引用审计(优化15 规矩闸门)。

规矩(AGENTS.md): 新代码禁止新增 g_viewer 直接引用 —— 读写须经 src/viewer_access.h
分域访问器。本工具按文件统计直接引用数并与基线清单比对:
  - 某文件计数高于基线 = 回归(违规新增), 退出码 1
  - 计数低于基线 = 迁移进度, 提示可用 --update 固化新基线
用法:
  python tools/viewer_refs_audit.py            # 审计(相对 tools/viewer_refs_baseline.json)
  python tools/viewer_refs_audit.py --update   # 以当前状态重写基线
  python tools/viewer_refs_audit.py --top 20   # 附带最大消费者排行
"""
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.abspath(__file__)) + "/.."
BASE = os.path.join(ROOT, "tools", "viewer_refs_baseline.json")
SCAN = os.path.join(ROOT, "src")
EXTS = (".cpp", ".h", ".hpp", ".cc")
SKIP_DIRS = {"build", "build_Release", "build_Debug", "3rd", "temp", ".git"}
PAT = re.compile(r"\bg_viewer\b")


def scan(scan_root=SCAN, root=ROOT):
    counts = {}
    for dirpath, dirs, files in os.walk(scan_root):
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS]
        for fn in files:
            if not fn.endswith(EXTS):
                continue
            p = os.path.join(dirpath, fn)
            try:
                txt = open(p, "r", encoding="utf-8", errors="ignore").read()
            except OSError:
                continue
            n = len(PAT.findall(txt))
            if n:
                counts[os.path.relpath(p, root).replace("\\", "/")] = n
    return counts


def main():
    args = sys.argv[1:]
    update = "--update" in args
    root = ROOT
    if "--root" in args:
        try:
            root = os.path.abspath(args[args.index("--root") + 1])
        except IndexError:
            pass
    scan_root = os.path.join(root, "src")
    base_file = os.path.join(root, "tools", "viewer_refs_baseline.json")
    top = 0
    if "--top" in args:
        try:
            top = int(args[args.index("--top") + 1])
        except (IndexError, ValueError):
            top = 20

    cur = scan(scan_root, root)
    total = sum(cur.values())

    if update or not os.path.exists(base_file):
        with open(base_file, "w", encoding="utf-8") as f:
            json.dump({"refs": cur, "total": total}, f, indent=1, sort_keys=True)
        print(f"baseline written: {total} refs / {len(cur)} files")
        return 0

    base = json.load(open(base_file, "r", encoding="utf-8"))["refs"]
    regress = []
    progress = []
    for f, n in cur.items():
        b = base.get(f)
        if b is None:
            regress.append((f, 0, n))
        elif n > b:
            regress.append((f, b, n))
        elif n < b:
            progress.append((f, b, n))

    print(f"current: {total} refs / {len(cur)} files "
          f"(baseline: {sum(base.values())} refs / {len(base)} files)")
    if regress:
        print("REGRESSION (新增 g_viewer 直接引用, 违反 AGENTS.md 规矩):")
        for f, b, n in sorted(regress, key=lambda x: x[2] - x[1], reverse=True):
            print(f"  {f}: {b} -> {n} (+{n - b})")
    if progress:
        print("progress (已迁移减少):")
        for f, b, n in sorted(progress, key=lambda x: x[1] - x[2], reverse=True):
            print(f"  {f}: {b} -> {n} (-{b - n})")
    if top:
        print(f"top consumers:")
        for f, n in sorted(cur.items(), key=lambda x: x[1], reverse=True)[:top]:
            print(f"  {n:5d}  {f}")
    return 1 if regress else 0


if __name__ == "__main__":
    sys.exit(main())
