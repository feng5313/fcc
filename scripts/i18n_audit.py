#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# ============================================================================
# i18n_audit.py — 多语言键完整性审计（防再漂移守门）
#
# 基准 = en_US.json（键全集=代码中 _()/_("中文键") 的中文原文集合，en 译文列）。
# 官方语言 res/i18n/<code>.json 必须覆盖基准全部键；zh_CN 为源语言（键即中文，
# 缺失时 tr() 回退原文，属正常兜底）→ 只报告不计失败。
#
# 用法:
#   python scripts/i18n_audit.py                 # 审计 res/i18n，缺失则退出码1
#   python scripts/i18n_audit.py --root <dir>    # 指定仓库根
#   python scripts/i18n_audit.py --json          # 机器可读输出(CTest/CI)
#   python scripts/i18n_audit.py --strict        # 多余键(基准外)也计失败
#   python scripts/i18n_audit.py --limit 0       # 不打印缺失清单(只计数)
# ============================================================================
import argparse
import json
import os
import sys

try:  # Windows 控制台默认 ACP(GBK)，中文键需 UTF-8 输出
    sys.stdout.reconfigure(encoding="utf-8")
except Exception:
    pass

OFFICIAL = ["en_US", "zh_CN", "ja_JP", "fr_FR", "de_DE", "es_ES"]
SOURCE_LANGS = {"zh_CN"}  # 源语言：缺失回退中文原文，不计失败


def load_lang(path):
    with open(path, encoding="utf-8") as f:
        data = json.load(f)
    tr = data.get("translations")
    if not isinstance(tr, dict):
        raise ValueError(f"{path}: 缺少 translations 对象")
    return data.get("code"), data.get("name"), tr


def audit(root, ref):
    i18n_dir = os.path.join(root, "res", "i18n")
    if not os.path.isdir(i18n_dir):
        raise SystemExit(f"i18n_audit: 目录不存在 {i18n_dir}")
    ref_path = os.path.join(i18n_dir, ref + ".json")
    if not os.path.isfile(ref_path):
        raise SystemExit(f"i18n_audit: 基准语言缺失 {ref_path}")

    _, _, ref_tr = load_lang(ref_path)
    ref_keys = set(ref_tr.keys())

    results = []
    for code in OFFICIAL:
        path = os.path.join(i18n_dir, code + ".json")
        if not os.path.isfile(path):
            results.append({"code": code, "file": path, "keys": 0,
                            "missing": sorted(ref_keys), "extra": [],
                            "empty_values": [], "error": "文件缺失"})
            continue
        _, name, tr = load_lang(path)
        keys = set(tr.keys())
        missing = sorted(ref_keys - keys)
        extra = sorted(keys - ref_keys)
        empty = sorted(k for k, v in tr.items() if not isinstance(v, str) or not v.strip())
        results.append({"code": code, "file": path, "name": name, "keys": len(keys),
                        "missing": missing, "extra": extra, "empty_values": empty,
                        "source": code in SOURCE_LANGS})
    return ref_keys, results


def main():
    ap = argparse.ArgumentParser(description="i18n 键完整性审计")
    ap.add_argument("--root", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    ap.add_argument("--ref", default="en_US")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--strict", action="store_true", help="多余键也计失败")
    ap.add_argument("--limit", type=int, default=20, help="每语言缺失清单打印条数(0=不打印)")
    args = ap.parse_args()

    ref_keys, results = audit(args.root, args.ref)

    failures = []
    for r in results:
        if r.get("error"):
            failures.append(f"{r['code']}: {r['error']}")
            continue
        if not r.get("source") and r["missing"]:
            failures.append(f"{r['code']}: 缺失 {len(r['missing'])} 键")
        if args.strict and r["extra"]:
            failures.append(f"{r['code']}: 多余 {len(r['extra'])} 键")
        if r["empty_values"]:
            failures.append(f"{r['code']}: 空译文 {len(r['empty_values'])} 键")

    if args.json:
        out = {"reference": args.ref, "ref_keys": len(ref_keys),
               "languages": [{k: v for k, v in r.items() if k != "file"} for r in results],
               "failures": failures}
        print(json.dumps(out, ensure_ascii=False, indent=2))
    else:
        print(f"i18n audit — 基准 {args.ref} = {len(ref_keys)} 键")
        for r in results:
            tag = "源语言" if r.get("source") else "官方"
            status = "info" if r.get("source") else (
                "OK" if not r["missing"] and not r["extra"] and not r["empty_values"] else "DRIFT")
            print(f"  {r['code']:6} {tag} keys={r['keys']:5} missing={len(r['missing']):3} extra={len(r['extra']):3} empty={len(r['empty_values']):3} [{status}]")
            if args.limit > 0 and r["missing"]:
                for k in r["missing"][:args.limit]:
                    print(f"      - {k!r}")
                if len(r["missing"]) > args.limit:
                    print(f"      ... 共 {len(r['missing'])} 键（--limit 0 隐藏清单，--json 全量）")
        if failures:
            print("FAIL: " + "; ".join(failures))
        else:
            print("PASS: 各官方语言键完整")

    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
