#!/usr/bin/env python3
# ============================================================================
# fcc 质量闸门 (#3107 优化2/11) — CI build job 硬门禁 + 本地 pre-commit 自检
#
# 三条门禁（基线计数制：基线记录当前存量，新增即红；存量下降用 --update 收紧）:
#   catch_empty   空体 catch(...) —— 静默吞异常，禁止新增
#   dbg_print     裸 dbgPrint —— 新代码走分级 LOGD/LOGI/LOGW（非 debug 零开销）
#   mpv_raw_try   mpv_plugin_impl 的显式 try/catch —— C ABI 包装样板须经 MPV_GUARD
#
# 增量模式 --diff <ref>：只审 <ref>..HEAD 新增行（本地用；CI 浅克隆走基线制）。
# ============================================================================
import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

SCAN_DIRS = ["src", "tools", "tests"]
EXCLUDE_PARTS = {"3rd", "build", ".cache", "__pycache__", ".git"}

# 裸 dbgPrint 的合法定义/声明位置（闸门豁免）
DBGPRINT_EXEMPT = {"src/log.h", "src/log.cpp"}

RE_CATCH_EMPTY = re.compile(r"catch\s*\([^)]*\)\s*\{\s*\}")
RE_DBGPRINT = re.compile(r"\bdbgPrint\s*\(")
RE_RAW_TRY = re.compile(r"\btry\s*\{")
RE_DECL = re.compile(r"^\s*(void|inline)\s+dbgPrint\b")

MPV_IMPL = "src/plugins/mpv_plugin_impl.cpp"


def repo_root() -> Path:
    out = subprocess.run(["git", "rev-parse", "--show-toplevel"],
                         capture_output=True, text=True, encoding="utf-8", errors="replace")
    if out.returncode != 0:
        sys.exit("quality_gate: not inside a git repo")
    return Path(out.stdout.strip())


def iter_sources(root: Path):
    for d in SCAN_DIRS:
        base = root / d
        if not base.is_dir():
            continue
        for p in base.rglob("*"):
            if p.is_dir():
                continue
            if any(part in EXCLUDE_PARTS for part in p.parts):
                continue
            if p.suffix not in (".cpp", ".h", ".hpp", ".cc"):
                continue
            yield p


def rel(root: Path, p: Path) -> str:
    return p.relative_to(root).as_posix()


def scan(root: Path):
    catch_empty = []
    dbg_print = []
    raw_try_mpv = []
    for p in iter_sources(root):
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        r = rel(root, p)
        lines = text.splitlines()

        for m in RE_CATCH_EMPTY.finditer(text):
            ln = text[:m.start()].count("\n") + 1
            catch_empty.append((r, ln, lines[ln - 1].strip()))
        if r not in DBGPRINT_EXEMPT:
            for i, line in enumerate(lines, 1):
                if RE_DBGPRINT.search(line) and not RE_DECL.match(line):
                    dbg_print.append((r, i, line.strip()))
        if r == MPV_IMPL:
            for i, line in enumerate(lines, 1):
                if RE_RAW_TRY.search(line):
                    raw_try_mpv.append((r, i, line.strip()))
    return catch_empty, dbg_print, raw_try_mpv


def diff_added(root: Path, ref: str):
    """<ref>..HEAD 的新增行（增量模式）。返回 {file: [(lineno, text)]}"""
    out = subprocess.run(["git", "diff", "--unified=0", ref, "--"] + SCAN_DIRS,
                         capture_output=True, text=True, cwd=str(root),
                         encoding="utf-8", errors="replace")
    added = {}
    cur = None
    cur_line = 0
    for line in out.stdout.splitlines():
        if line.startswith("+++ b/"):
            cur = line[6:]
            cur_line = 0
        elif line.startswith("@@"):
            m = re.search(r"\+(\d+)", line)
            cur_line = int(m.group(1)) if m else 0
        elif line.startswith("+") and not line.startswith("+++"):
            if cur:
                added.setdefault(cur, []).append((cur_line, line[1:].strip()))
            cur_line += 1
    return added


def main():
    ap = argparse.ArgumentParser(description="fcc quality gates")
    ap.add_argument("--diff", metavar="REF", help="增量模式：只审 REF..HEAD 新增行")
    ap.add_argument("--update", action="store_true", help="把当前存量写回基线（收紧）")
    ap.add_argument("--verbose", action="store_true", help="打印全部命中位置")
    args = ap.parse_args()

    root = repo_root()
    baseline_path = root / "scripts" / "tests" / "quality_baseline.json"
    catch_empty, dbg_print, raw_try_mpv = scan(root)

    counts = {
        "catch_empty": len(catch_empty),
        "dbg_print": len(dbg_print),
        "mpv_raw_try": len(raw_try_mpv),
    }

    if args.update:
        baseline_path.write_text(json.dumps(counts, indent=2) + "\n", encoding="utf-8")
        print("baseline updated: " + json.dumps(counts))
        return 0

    if not baseline_path.is_file():
        print("ERROR: baseline missing (scripts/tests/quality_baseline.json)")
        print("current: " + json.dumps(counts))
        return 1

    base = json.loads(baseline_path.read_text(encoding="utf-8"))
    failures = []

    for key in ("catch_empty", "dbg_print", "mpv_raw_try"):
        cur, lim = counts[key], int(base.get(key, 0))
        if cur > lim:
            failures.append(f"{key}: {cur} > baseline {lim} (+{cur - lim})")

    hits = {"catch_empty": catch_empty, "dbg_print": dbg_print, "mpv_raw_try": raw_try_mpv}

    if args.diff:
        added = diff_added(root, args.diff)
        for f, rows in added.items():
            for ln, txt in rows:
                if RE_DBGPRINT.search(txt) and not RE_DECL.match(txt) and f not in DBGPRINT_EXEMPT:
                    failures.append(f"dbg_print(new): {f}:{ln} 用 LOGD/LOGI/LOGW 替代裸 dbgPrint")
                if RE_CATCH_EMPTY.search(txt):
                    failures.append(f"catch_empty(new): {f}:{ln} 空体 catch(...) 静默吞异常")

    print("quality gate: " + json.dumps(counts) + " baseline: " + json.dumps(base))
    if args.verbose:
        for key, items in hits.items():
            for it in items:
                print(f"  [{key}] {it[0]}:{it[1]}")

    for f in failures:
        print("FAIL " + f)

    if failures:
        print("quality gate FAILED")
        return 1
    print("quality gate OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
