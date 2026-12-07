#!/usr/bin/env python3
# ============================================================================
# config_field_audit.py — config.h ↔ settings_ui.cpp 序列化覆盖审计 (#3112)
#
# 目的: 消除"config.h 加字段忘写序列化"类 bug。
#   1. 解析 src/config.h 的 FccConfig 全部成员(名/类型/默认值;
#      static constexpr 常量自动排除)
#   2. 解析 src/settings_ui.cpp 的 configToJson()/jsonToConfig() 函数体 +
#      FCC_CFG_TABLE 字段表, 收集已覆盖字段(写侧/读侧分别)
#   3. diff: 两侧都缺 = MISSING(加字段忘同步, 报警); 单侧缺 = 只写/只读
#      (人工确认); 白名单 = 故意不持久化。
# 退出码: 有 MISSING 时非零(CI 可接)。
# 用法: python tools/config_field_audit.py [--config src/config.h] [--ui src/settings_ui.cpp]
# ============================================================================
import argparse
import re
import sys

# 故意不持久化的字段(字段名: 理由) — config.h 注释与序列化代码共同佐证
WHITELIST = {
    "vsync":              "由 fpsMode 派生, 不独立持久化(读侧仅旧键兼容)",
    "maxFps":             "由 fpsMode 派生, 不独立持久化(读侧仅旧键兼容)",
    "airwavePanelOpen":   "运行时状态, 不持久化",
    "debug":              "fcc.json 的 debug 字段不控制日志输出(注释明示)",
    "gravityFactor":      "全局换算常量(sbGravity×此值), 非用户配置",
    "forceFactor":        "全局换算常量(力度系数基准), 非用户配置",
}

TYPE_RE = re.compile(
    r"^\s*((?:static\s+)?(?:const\s+)?(?:unsigned\s+|long\s+long\s+|std::)?"
    r"[A-Za-z_][A-Za-z0-9_]*(?:\s*<[^;=]+>)?(?:\s*\[[^\]]*\])?)\s*"
    r"([A-Za-z_][A-Za-z0-9_]*)\s*(=([^;]*))?;")

FIELD_DEF_RE = re.compile(
    r"^\s*((?:static\s+)?(?:unsigned\s+)?(?:long\s+long\s+)?(?:std::)?"
    r"[A-Za-z_][A-Za-z0-9_]*(?:\s*<[^;=]+>)?(?:\s*\[[^\]]*\])?)\s+"
    r"([^;]+);")

DECL_RE = re.compile(
    r"^\s*(static\s+)?((?:unsigned\s+|long\s+long\s+|std::)?[A-Za-z_][A-Za-z0-9_]*"
    r"(?:\s*<[^;=]+>)?(?:\s*\[[^\]]*\])?)\s+(.+?)(?:\s*=\s*(.+?))?\s*;\s*(//.*)?$")


def parse_config_fields(path):
    """解析 FccConfig struct 成员: [(type, name, default, is_static_const)]."""
    text = open(path, encoding="utf-8").read()
    m = re.search(r"struct\s+FccConfig\s*\{", text)
    if not m:
        sys.exit(f"[audit] 未找到 struct FccConfig: {path}")
    # struct 体 = 首个 { 到配对 }
    depth, i = 0, m.end() - 1
    start = i
    while i < len(text):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                break
        i += 1
    body = text[start:i]

    # 去注释(保留行结构), 按行拼接续行(以 = 或 , 结尾的声明跨行)
    lines = []
    for raw in body.splitlines():
        code = raw
        # 去行注释(粗糙但够用: 字符串里 // 极少)
        p = code.find("//")
        if p >= 0:
            code = code[:p]
        code = code.rstrip()
        if code:
            lines.append(code)
    # 拼接: 声明以 ; 结束; 若行不以 ; 结尾且不是 { 或 } 则与下一行拼
    joined, buf = [], []
    for ln in lines:
        buf.append(ln)
        if ln.endswith(";"):
            joined.append(" ".join(buf))
            buf = []
    if buf:
        joined.append(" ".join(buf))

    fields = []
    for decl in joined:
        dm = DECL_RE.match(decl)
        if not dm:
            continue
        is_static = bool(dm.group(1))
        ftype = (dm.group(2) or "").strip()
        rest = dm.group(3) or ""
        default = (dm.group(4) or "").strip() or "(默认构造)"
        comment = (dm.group(5) or "").strip()
        if is_static:   # static constexpr 常量(kWind* 等)非配置字段
            continue
        # 多变量: "float a = 0, b = 0" → 拆分(默认值按各自 = 后)
        # 先切掉整体默认值: 最后一组 = 前的变量列表可能含多个
        eq = rest.find("=")
        if eq >= 0:
            names_part, default_part = rest[:eq], rest[eq + 1:]
            if "," in names_part:
                # "float x = 0, y = 0" 的 rest 形如 "x = 0, y = 0"
                # DECL_RE 的 group(3) 捕到 "x", group(4) 捕 "0, y = 0" 之类
                pass
        # 直接按顶层逗号拆(小括号/花括号内逗号不切)
        parts, depth2, cur = [], 0, ""
        for ch in rest:
            if ch in "(<[{":
                depth2 += 1
            elif ch in ")>]}":
                depth2 -= 1
            if ch == "," and depth2 == 0:
                parts.append(cur)
                cur = ""
            else:
                cur += ch
        parts.append(cur)
        for part in parts:
            pm = re.match(r"\s*([A-Za-z_][A-Za-z0-9_]*)\s*(?:=\s*(.+))?\s*$", part)
            if pm:
                name = pm.group(1)
                dflt = (pm.group(2) or "").strip()
                fields.append((ftype, name, dflt, comment))
    return fields


def extract_function_body(text, sig):
    """定位函数定义, 返回配对花括号内的函数体文本。"""
    m = re.search(sig, text)
    if not m:
        sys.exit(f"[audit] 未找到函数: {sig}")
    depth, i = 0, m.end() - 1
    start = i
    while i < len(text):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                break
        i += 1
    return text[start:i]


def parse_ui_coverage(path):
    """返回 (write_fields, read_fields, table_fields, table_cat_key)。"""
    text = open(path, encoding="utf-8").read()
    # 函数体(匹配 static json configToJson() { 与 static void jsonToConfig(const json &j) {)
    w_body = extract_function_body(text, r"static\s+json\s+configToJson\s*\(\s*\)\s*\{")
    r_body = extract_function_body(text, r"static\s+void\s+jsonToConfig\s*\(\s*const\s+json\s*&\w*\s*\)\s*\{")

    def refs(body):
        s = set()
        for m in re.finditer(r"\bg_config\.([A-Za-z_][A-Za-z0-9_]*)", body):
            s.add(m.group(1))
        # PhysicsParams 开关字段名与 FccConfig 不同名(写侧用 gp.swSb 等)
        gp_alias = {"swSb": "sbEnabled", "swCloth": "clothEnabled",
                    "swAirwave": "airwaveEnabled"}
        for m in re.finditer(r"\bgp\.([A-Za-z_][A-Za-z0-9_]*)", body):
            s.add(gp_alias.get(m.group(1), m.group(1)))
        return s

    w_fields, r_fields = refs(w_body), refs(r_body)

    # FCC_CFG_TABLE 表条目: F("cat", "key", field) — 逐行收集续行块
    # (#define 行起, 每行以 \ 续行, 直到首个不以 \ 结尾的行=表尾)
    table_fields, table_cat_key = set(), set()
    in_table = False
    for ln in text.splitlines():
        if not in_table:
            if re.match(r"#define\s+FCC_CFG_TABLE\s*\(F\)\s*\\?\s*$", ln):
                in_table = True
            continue
        for m in re.finditer(
                r"\bF\(\s*\"([^\"]+)\"\s*,\s*\"([^\"]+)\"\s*,\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)", ln):
            table_fields.add(m.group(3))
            table_cat_key.add((m.group(1), m.group(2)))
        if not ln.rstrip().endswith("\\"):
            break   # 表最后一行(无续行符)
    w_fields |= table_fields
    r_fields |= table_fields
    return w_fields, r_fields, table_fields, table_cat_key


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", default="src/config.h")
    ap.add_argument("--ui", default="src/settings_ui.cpp")
    ap.add_argument("--verbose", action="store_true", help="列出全部字段状态")
    args = ap.parse_args()

    fields = parse_config_fields(args.config)
    w_fields, r_fields, table_fields, _ = parse_ui_coverage(args.ui)

    missing, write_only, read_only, ok, wl = [], [], [], [], []
    for ftype, name, dflt, comment in fields:
        in_w, in_r = name in w_fields, name in r_fields
        if name in WHITELIST:
            wl.append((ftype, name, dflt, WHITELIST[name]))
        elif in_w and in_r:
            ok.append((ftype, name, dflt))
        elif in_w:
            write_only.append((ftype, name, dflt))
        elif in_r:
            read_only.append((ftype, name, dflt))
        else:
            missing.append((ftype, name, dflt, comment))

    print(f"config.h FccConfig 成员: {len(fields)} (白名单 {len(wl)})")
    print(f"settings_ui.cpp: 写侧覆盖 {len(w_fields)} / 读侧覆盖 {len(r_fields)}"
          f" / 表驱动 {len(table_fields)}")
    print(f"  双侧覆盖 OK : {len(ok)}")
    print(f"  只写(写侧有/读侧无): {len(write_only)}  {sorted(n for _,n,_ in write_only) if write_only else ''}")
    print(f"  只读(读侧有/写侧无): {len(read_only)}  {sorted(n for _,n,_ in read_only) if read_only else ''}")
    print(f"  MISSING(双侧都无): {len(missing)}")
    for ftype, name, dflt, comment in missing:
        print(f"    !! {name}  ({ftype} = {dflt})  {comment[:60]}")
    if wl and args.verbose:
        print(f"  白名单: {sorted(n for _,n,_,_ in wl)}")
    if args.verbose:
        print(f"  双侧覆盖字段: {sorted(n for _,n,_ in ok)}")

    if missing:
        print("\n[audit] FAIL: config.h 有字段未序列化(加字段忘同步?) — 补序列化或加白名单(附理由)")
        sys.exit(1)
    print("\n[audit] PASS: config.h 全部字段序列化覆盖完整")
    sys.exit(0)


if __name__ == "__main__":
    main()
