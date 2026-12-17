#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
crash_to_callstack.py — fcc 崩溃报告(.txt) → 真实函数名调用栈

把 crashrep 落盘的崩溃报告（exe 目录 crash 子目录，如 build\\Release\\crash\\
*.txt，格式见 src/crash_report.cpp buildReportText）中的 `模块+RVA` 栈帧，用
Release 构建产出的 MSVC 链接器 MAP 文件（build\\Release\\FanSeeSee.map，/MAP 生成，
与 exe 同目录；#3494 主程序 fcc.exe 已改名 FanSeeSee.exe，map 名随之）符号化为
真实函数名（dbghelp UnDecorateSymbolName 反修饰）。

报告 map_hash 行(exe 旁 map.hash 的指纹, 构建期 scripts/gen_map_hash.cmake
生成)与本脚本计算的 FanSeeSee.map SHA-256 比对 → 确定 MAP 文件正确(同一次链接
产物)，不符则醒目告警(符号可能全错)。

map 来源: 开发树 build\\Release\\FanSeeSee.map(默认)；安装目录报告
(%LOCALAPPDATA%\\FanSeeSee\\crash 等)自动改用报告旁 FanSeeSee.map(安装包以
FanSeeSee.map.lz 压缩携带, 安装时解压还原, #9662)。

用法:
  python scripts/crash_to_callstack.py                          # 默认目录最新一份
  python scripts/crash_to_callstack.py 20260917_051041_C0000005.txt
  python scripts/crash_to_callstack.py --crash r.txt --map m.map  # 显式参数
  python scripts/crash_to_callstack.py build\\Release\\crash     # 目录=取最新
  python scripts/crash_to_callstack.py report.txt -m my.map     # 指定 map
  python scripts/crash_to_callstack.py --compact --raw report.txt

符号化逻辑与 app 内符号化（crashrep::parseMapSymbols/lookupSymbol）同源:
  RVA = "Publics by Value" 行的 Rva+Base 列 - Preferred load address，
  命中 = 最近 rva <= 查找值的符号，输出 name+0xoff。
额外能力: 多模块自动匹配同名 .map、$LN 编译器标签过滤(--raw 关闭)、
一键调用链。只读取 crash 报告与 .map 两个文件族，不触碰 exe/其他文件。

依赖: 仅标准库 + 系统 dbghelp.dll（demangle 失败时回退原始修饰名）。
"""
from __future__ import annotations

import argparse
import bisect
import ctypes
import hashlib
import os
import re
import sys
from pathlib import Path

# ---------------------------------------------------------------------------
# MSVC 常见异常码（展示用；报告本体见 exc_code 行）
# ---------------------------------------------------------------------------
EXC_NAMES = {
    0xC0000005: "ACCESS_VIOLATION",
    0xC000001D: "ILLEGAL_INSTRUCTION",
    0xC0000025: "NONCONTINUABLE_EXCEPTION",
    0xC000008C: "ARRAY_BOUNDS_EXCEEDED",
    0xC0000094: "INT_DIVIDE_BY_ZERO",
    0xC0000095: "INT_OVERFLOW",
    0xC00000FD: "STACK_OVERFLOW",
    0xC0000409: "FAIL_FAST_EXCEPTION (stack buffer overrun / __fastfail)",
    0xC0000374: "HEAP_CORRUPTION",
    0xC0000135: "DLL_NOT_FOUND",
    0xC0000142: "DLL_INIT_FAILED",
    0x80000003: "BREAKPOINT",
    0xE06D7363: "MSVC C++ EXCEPTION",
}

# MAP 行: ` sect:off  name  Rva+Base  [flags]  obj`（Rva+Base 为 8~16 位 hex）
RE_MAP_SYM = re.compile(
    r'^ ([0-9a-f]{4}):([0-9a-f]{8})\s+(\S+)\s+([0-9a-f]{8,16})\b')
RE_PREF_BASE = re.compile(r'Preferred load address is ([0-9a-fA-F]+)')
RE_TIMESTAMP = re.compile(r'Timestamp is ([0-9a-fA-F]+)')
# 报告帧行: 可选前导空格 + 1~3位帧号 + ": " + token（与 C++ parseStackLineToken 同源）
# #2236: token 允许尾随 " -> 符号"（启动写回后的 txt 重跑本脚本 → 取 mod+rva 段）
RE_FRAME = re.compile(r'^\s*(\d{1,3}): (\S+?)(?: -> .*)?$')
RE_MOD_RVA = re.compile(r'^([^+]+)\+([0-9a-fA-F]+)$')
RE_HEX16 = re.compile(r'^[0-9a-fA-F]{16}$')

# 编译器生成标签（switch 分支/展开表等），默认过滤以免遮蔽真实函数符号
RE_COMPILER_LABEL = re.compile(r'^\$')


# ---------------------------------------------------------------------------
# demangle: dbghelp.UnDecorateSymbolName
# ---------------------------------------------------------------------------
UNDNAME_COMPLETE = 0x0000
UNDNAME_NAME_ONLY = 0x1000

_demangle_cache: dict[str, str] = {}


def demangle(name: str, flags: int) -> str:
    """MSVC 修饰名 -> 可读名；非修饰名/失败时原样返回。结果缓存。"""
    key = name if flags == UNDNAME_COMPLETE else name + '|c'
    if key in _demangle_cache:
        return _demangle_cache[key]
    out = name
    if name.startswith('?'):
        try:
            dbghelp = ctypes.WinDLL('dbghelp')
            buf = ctypes.create_string_buffer(2048)
            n = dbghelp.UnDecorateSymbolName(
                name.encode('ascii', 'replace'), buf, len(buf), flags)
            if n > 0:
                out = buf.value.decode('ascii', 'replace')
        except OSError:
            pass
    _demangle_cache[key] = out
    return out


# ---------------------------------------------------------------------------
# MAP 文件解析（与 crashrep::parseMapSymbols 同源 + 标签过滤）
# ---------------------------------------------------------------------------
class MapFile:
    def __init__(self, path: Path, raw: bool = False):
        self.path = path
        self.raw = raw                # True=保留 $ 开头编译器标签
        self.preferred_base = 0
        self.timestamp = None          # map 头 "Timestamp is xxxxxxxx"
        self.hash16 = ''               # SHA-256 前 8 字节 hex16（与 map.hash 同源）
        self.rvas: list[int] = []      # 升序
        self.names: list[str] = []
        self._load()

    def _load(self) -> None:
        syms: list[tuple[int, str]] = []
        data = self.path.read_bytes()
        self.hash16 = hashlib.sha256(data).hexdigest()[:16]
        in_publics = False
        for line in data.decode('utf-8', 'replace').splitlines():
            if self.preferred_base == 0:
                m = RE_PREF_BASE.search(line)
                if m:
                    self.preferred_base = int(m.group(1), 16)
            if self.timestamp is None:
                m = RE_TIMESTAMP.search(line)
                if m:
                    self.timestamp = int(m.group(1), 16)
            if 'Publics by Value' in line:
                in_publics = True
                continue
            if not in_publics:
                continue
            m = RE_MAP_SYM.match(line)
            if not m:
                continue
            name = m.group(3)
            va = int(m.group(4), 16)
            rva = va - self.preferred_base
            # 与 C++ 侧一致: 丢弃 <absolute>(va=0) 与 __ImageBase(rva=0)
            if va < self.preferred_base or rva < 0x1000:
                continue
            if not self.raw and RE_COMPILER_LABEL.match(name):
                continue        # $LN12/$T1/$pdata$... 编译器标签
            syms.append((rva, name))
        if not syms:
            raise ValueError('no symbols parsed (not a MSVC /MAP file?)')
        syms.sort(key=lambda s: s[0])
        self.rvas = [s[0] for s in syms]
        self.names = [s[1] for s in syms]

    def lookup(self, rva: int) -> tuple[str, int] | None:
        """最近 rva <= 查找值的符号 -> (name, offset)；无则 None。"""
        i = bisect.bisect_right(self.rvas, rva) - 1
        if i < 0:
            return None
        return self.names[i], rva - self.rvas[i]

    def timestamp_text(self) -> str:
        """map 头自带链接时间戳（供人工比对崩溃报告 time 行）。"""
        if self.timestamp is None:
            return 'no timestamp in map'
        return 'linked %08x' % self.timestamp


# ---------------------------------------------------------------------------
# 崩溃报告解析
# ---------------------------------------------------------------------------
class CrashReport:
    def __init__(self, path: Path):
        self.path = path
        self.header: dict[str, str] = {}     # 首部键值行
        self.frames: list[tuple[str, str]] = []   # (mod, rvaHex) / (absAddr, '')
        self.exc_module: tuple[str, str] | None = None
        self._parse()

    def _parse(self) -> None:
        with open(self.path, 'r', encoding='utf-8', errors='replace') as f:
            text = f.read()
        in_stack = False
        for line in text.splitlines():
            s = line.rstrip('\r')
            if s.startswith('stack:'):
                in_stack = True
                continue
            if s.startswith('=== end'):
                break
            if in_stack:
                m = RE_FRAME.match(s)
                if not m:
                    continue
                tok = m.group(2)
                mm = RE_MOD_RVA.match(tok)
                if mm and mm.group(1) and RE_HEX16.match(tok) is None:
                    self.frames.append((mm.group(1), mm.group(2)))
                else:
                    self.frames.append((tok, ''))    # 未知模块绝对地址
            elif ': ' in s:
                k, v = s.split(': ', 1)
                if k == 'exc_module':
                    # #2236: 已符号化报告的 exc_module 行带 " -> 符号" 尾注 → 取前段
                    v = v.split(' -> ', 1)[0]
                    mm = RE_MOD_RVA.match(v)
                    if mm:
                        self.exc_module = (mm.group(1), mm.group(2))
                elif k not in self.header and ' ' not in k:
                    self.header[k] = v
        if not self.frames:
            raise ValueError('no stack frames found (not a crash report?)')


# ---------------------------------------------------------------------------
# 符号化引擎
# ---------------------------------------------------------------------------
class Symbolizer:
    def __init__(self, map_dir: Path, compact: bool, raw: bool,
                 force: bool = False):
        self.map_dir = map_dir
        self.compact = compact
        self.raw = raw
        self.force = force      # True=指纹不符仍符号化（诊断用，默认拒绝）
        self.maps: dict[str, MapFile | None] = {}     # 模块stem小写 -> map/None
        self.map_stems: dict[str, Path] = {}          # 目录内 *.map stem 索引
        self.notes: list[str] = []
        self._index_maps()

    def _index_maps(self) -> None:
        if not self.map_dir.is_dir():
            raise FileNotFoundError('map directory not found: %s' % self.map_dir)
        for p in sorted(self.map_dir.glob('*.map')):
            self.map_stems[p.stem.lower()] = p

    def map_for(self, module: str) -> MapFile | None:
        """模块名(如 FanSeeSee.exe / KERNELBASE.dll) -> 对应 MapFile（惰性加载）。"""
        stem = Path(module).stem.lower()
        if stem in self.maps:
            return self.maps[stem]
        result = None
        path = self.map_stems.get(stem)
        if path is not None:
            try:
                result = MapFile(path, self.raw)
            except (OSError, ValueError) as e:
                self.notes.append('failed to load %s: %s' % (path.name, e))
        self.maps[stem] = result
        return result

    def resolve(self, module: str, rva_hex: str, und_flags: int
                ) -> tuple[str, MapFile | None]:
        """单帧符号化 -> (展示文本, 命中的 MapFile)。"""
        m = self.map_for(module)
        if m is None:
            return '', None
        hit = m.lookup(int(rva_hex, 16))
        if hit is None:
            return '(below first symbol)', m
        name, off = hit
        return '%s+0x%x' % (demangle(name, und_flags), off), m


def resolve_report(report: CrashReport, sym: Symbolizer,
                   with_chain: bool = True) -> int:
    """打印符号化结果；返回 0 成功 / 1 有帧未能符号化。"""
    flags = UNDNAME_NAME_ONLY if sym.compact else UNDNAME_COMPLETE
    h = report.header
    exc_code = h.get('exc_code', '?')
    code_name = ''
    if re.fullmatch('[0-9a-fA-F]+', exc_code):
        code_name = EXC_NAMES.get(int(exc_code, 16), '')
    print('=== fcc crash report: %s ===' % report.path.name)
    print('  time: %s   version: %s   build: %s' % (
        h.get('time', '?'), h.get('version', '?'), h.get('build', '?')))
    print('  os: %s   thread: %s' % (h.get('os', '?'), h.get('thread', '?')))
    print('  exc_code: %s%s   exc_addr: %s' % (
        exc_code, ' (%s)' % code_name if code_name else '',
        h.get('exc_addr', '?')))
    if h.get('file_raw') or h.get('file_hash'):
        print('  file: %s (hash %s)' % (
            h.get('file_raw', '?'), h.get('file_hash', '?')))

    # 栈中出现的自有模块 map 预加载（校验信息独立成行，不依赖 exc_module）
    own_stems = ('fanseesee', 'fcc')   # 主程序 + 命令行代理(旧报告的 fcc 主程序帧亦按 fcc map 兜底)
    for stem in own_stems:
        sym.map_for(stem + '.exe')

    # 异常点符号化
    if report.exc_module:
        mod, rva = report.exc_module
        txt, m = sym.resolve(mod, rva, flags)
        if m is not None:
            print('  exc: %s+%s  ->  %s' % (mod, rva, txt))
        else:
            print('  exc: %s+%s   [no map]' % (mod, rva))

    # 已加载 map 概览 + 指纹校验。报告 map_hash 语义 = 崩溃实例 exe 旁
    # map.hash（主程序 FanSeeSee.map 指纹，构建期 gen_map_hash.cmake 生成）→ 只与
    # 主程序 map 比对；其余 map 仅展示指纹供人工核对。
    # (#3494) 模块 stem: 主程序 fanseesee(原 fcc), 命令行代理 fcc(原 fcc_cli)。
    # 指纹不符（开发目录并行构建高频重链）→ 优先取构建期归档的崩溃构建
    # 专属 map（crash/maps/<hash>.map，gen_map_hash.cmake 每次重链自动
    # 留存，#2198）精确符号化；无归档才拒绝（宁缺毋错）；--force 可强行
    # 符号化（诊断用）。
    MAIN, CLI = 'fanseesee', 'fcc'
    hash_ok = True
    for stem in (MAIN, CLI):
        m = sym.maps.get(stem)
        if not isinstance(m, MapFile):
            continue
        rh = h.get('map_hash', '')
        if stem != MAIN or not rh:
            if stem == MAIN:
                verdict = ('report has no map_hash (crash exe had no map.hash; '
                           'map timestamp %08x)' % (m.timestamp or 0))
            else:
                verdict = 'hash %s (info only)' % m.hash16
        elif m.hash16 == rh:
            verdict = 'map hash MATCHES report (%s)' % rh
        else:
            arch = sym.map_dir / 'crash' / 'maps' / ('%s.map' % rh)
            am = None
            if arch.is_file():
                try:
                    am = MapFile(arch, sym.raw)
                except (OSError, ValueError) as e:
                    sym.notes.append('archived map load failed: %s (%s)'
                                     % (arch.name, e))
            if am is not None and am.hash16 == rh:
                sym.maps[MAIN] = am   # 崩溃构建专属 map 精确符号化
                verdict = ('map hash %s != report %s - DIFFERENT build, '
                           'using ARCHIVED map of crashed build: %s'
                           % (m.hash16, rh, arch))
            else:
                hash_ok = False
                verdict = ('WARNING: map hash %s != report map_hash %s - '
                           'DIFFERENT build and no archived map, main exe frames '
                           'NOT symbolized (%sforce to override)'
                           % (m.hash16, rh,
                              '--' if sym.force else 'use --'))
        print('  map: %s [%d syms]  %s' % (m.path, len(m.names), verdict))
    if not hash_ok and sym.force:
        hash_ok = True   # --force：明知不符仍要求符号化
        print('  NOTE: --force in effect - symbolizing with mismatched map')

    # 栈帧符号化。unresolved 仅统计异常：自有模块缺 map / 命中失败；
    # 系统 DLL 无 map 与栈底绝对地址帧属正常形态不计（exit code 不受影响）。
    print('stack:')
    unresolved = 0
    chain: list[str] = []
    own_stems_set = set(own_stems)
    for i, (mod, rva) in enumerate(report.frames):
        raw_tok = ('%s+%s' % (mod, rva)) if rva else mod
        if not rva:
            print('  %3d: %s   [module not identified]' % (i, mod))
            continue
        stem = Path(mod).stem.lower()
        if stem == 'fanseesee' and not hash_ok:
            print('  %3d: %s   [map hash mismatch - not symbolized]'
                  % (i, raw_tok))
            unresolved += 1
            continue
        txt, m = sym.resolve(mod, rva, flags)
        if m is None:
            if stem in own_stems_set:
                print('  %3d: %s   [own module has no map]' % (i, raw_tok))
                unresolved += 1
            else:
                print('  %3d: %s   [no map]' % (i, raw_tok))
            continue
        print('  %3d: %s  ->  %s' % (i, raw_tok, txt))
        if txt.startswith('(below first symbol)'):
            unresolved += 1
        if with_chain and stem in own_stems_set:
            hit = m.lookup(int(rva, 16))
            if hit:
                name = demangle(hit[0], UNDNAME_NAME_ONLY)
                if not chain or chain[-1] != name:
                    chain.append(name)

    for note in sym.notes:
        print('  NOTE: %s' % note)

    if with_chain and chain:
        print('call chain (fcc frames only):')
        print('  ' + ' <- '.join(chain))

    print('=== %d frames, %d own/unresolved ===' % (
        len(report.frames), unresolved))
    return 0 if unresolved == 0 else 1


# ---------------------------------------------------------------------------
# 输入定位：报告文件 / 崩溃目录(取最新) / 默认 %LOCALAPPDATA%\fcc\crash
# ---------------------------------------------------------------------------
def find_reports(args_paths: list[str]) -> list[Path]:
    if not args_paths:
        # 默认目录：开发树 exe 目录 crash 子目录优先；%LOCALAPPDATA%\FanSeeSee\crash
        # 仅作默认安装位置的回退（安装目录可自定义 → 自定义安装请显式传路径）。
        bases = [Path(__file__).resolve().parent.parent / 'build' / 'Release' / 'crash']
        la = os.environ.get('LOCALAPPDATA', '')
        if la:
            bases.append(Path(la) / 'FanSeeSee' / 'crash')
        newest: tuple[float, Path] | None = None
        for d in bases:
            if not d.is_dir():
                continue
            txts = sorted(d.glob('*.txt'), reverse=True)
            if txts:
                mt = txts[0].stat().st_mtime
                if newest is None or mt > newest[0]:
                    newest = (mt, txts[0])
        if newest is None:
            raise FileNotFoundError(
                'no report given and no crash dir has .txt '
                '(tried: %s)' % '; '.join(str(b) for b in bases))
        print('newest report: %s' % newest[1])
        return [newest[1]]
    out: list[Path] = []
    for a in args_paths:
        p = Path(a)
        if p.is_dir():
            txts = sorted(p.glob('*.txt'), reverse=True)
            if not txts:
                raise FileNotFoundError('no .txt reports in %s' % p)
            out.append(txts[0])
            print('newest report in %s: %s' % (p, txts[0].name))
        elif p.is_file():
            out.append(p)
        else:
            raise FileNotFoundError('report not found: %s' % p)
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description='fcc crash report (.txt) -> demangled call stack '
                    'via MSVC linker .map file')
    ap.add_argument('reports', nargs='*',
                    help='crash report .txt file(s) or crash dir '
                         '(default: newest in build\\Release\\crash)')
    ap.add_argument('--crash', default=None,
                    help='crash report .txt file or dir (explicit alias of '
                         'the positional argument)')
    ap.add_argument('-m', '--map', default=None,
                    help='.map file or directory containing maps '
                         '(default: <script>/../build/Release)')
    ap.add_argument('--compact', action='store_true',
                    help='demangle names only (no signatures)')
    ap.add_argument('--raw', action='store_true',
                    help='keep compiler-generated $ labels in lookup')
    ap.add_argument('--no-chain', action='store_true',
                    help='omit the one-line call chain summary')
    ap.add_argument('--force', action='store_true',
                    help='symbolize fcc frames even when map hash mismatches '
                         'the report (diagnostics only)')
    args = ap.parse_args(argv)

    if sys.stdout.encoding and sys.stdout.encoding.lower() != 'utf-8':
        try:
            sys.stdout.reconfigure(encoding='utf-8', errors='replace')
        except (AttributeError, OSError):
            pass

    # 报告定位（先于 map 定位 — 安装目录报告可用旁边的 FanSeeSee.map）
    rc = 0
    report_args = list(args.reports)
    if args.crash:
        report_args.append(args.crash)
    try:
        reports = find_reports(report_args)
    except FileNotFoundError as e:
        print('ERROR: %s' % e)
        return 2

    # map 目录/文件定位
    default_dir = Path(__file__).resolve().parent.parent / 'build' / 'Release'
    mp = Path(args.map) if args.map else None
    if mp is not None and mp.is_file():
        map_dir = mp.parent
    elif mp is not None:
        map_dir = mp
    else:
        # 安装版报告（<安装目录>\crash\*.txt）：安装包带 FanSeeSee.map（安装时由
        # FanSeeSee.map.lz 解压还原），优先用报告旁的 map；否则回退开发树
        # build\Release。
        map_dir = default_dir
        for rp in reports:
            parent = rp.parent
            if parent.name.lower() == 'crash' and \
                    ((parent.parent / 'FanSeeSee.map').is_file() or
                     (parent.parent / 'fcc.map').is_file()):   # 旧版安装(fcc.map)
                map_dir = parent.parent
                print('map dir: %s (next to crash reports)' % map_dir)
                break

    try:
        sym = Symbolizer(map_dir, args.compact, args.raw, args.force)
    except FileNotFoundError as e:
        print('ERROR: %s' % e)
        return 2
    if mp is not None and mp.is_file():
        sym.map_stems.setdefault(mp.stem.lower(), mp)

    if not sym.map_stems:
        print('ERROR: no .map files in %s - build Release first '
              '(build.bat emits FanSeeSee.map)' % map_dir)
        return 2
    for rp in reports:
        try:
            rep = CrashReport(rp)
        except (OSError, ValueError) as e:
            print('ERROR: %s: %s' % (rp, e))
            rc = 2
            continue
        if resolve_report(rep, sym, with_chain=not args.no_chain):
            rc = max(rc, 1)
    return rc


if __name__ == '__main__':
    sys.exit(main())
