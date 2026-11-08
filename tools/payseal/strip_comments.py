# build_pay_tests/strip_comments.py — 生成 secrets/plaintext/ 密封明文主档
# 规则（语义保持）：
#   * // 行注释 → 删除（保留行尾换行）；/* */ 块注释 → 等价空白替换（内部换行保留，
#     起止至少留一个空格，防 token 粘连）
#   * 字符串/字符/原始串字面量原样保留；若其中含 "//" 或 "/*"（会触发 paycrypt
#     encrypt 明文门禁），用相邻字面量拼接法拆开（C++ 相邻字面量连接，语义不变）
#   * 输出文件不得残留 // 或 /*；打印审计（每文件删除/拆分统计）
import io, os, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SECRETS = os.path.join(ROOT, "secrets", "plaintext")

# 明文薄壳（不加密，原样同步供离线主档编译/链接视图）
SHELLS = ["pay_stub.h", "pay_channel.h", "pay_site.h"]

SET10 = ["pay_core.cpp", "pay_crypto.cpp", "pay_channel.cpp", "pay_core.h",
         "pay_crypto.h", "pay_state_fmt.h", "pay_ui.cpp", "pay_ui.h",
         "pay_creds_master.cpp", "pay_site.cpp"]


def split_lit(body, quote):
    """字面量内容拆掉 // 和 /* （相邻拼接）。返回新 token 文本。"""
    if "//" not in body and "/*" not in body:
        return None
    out = []
    cur = []
    i = 0
    def flush(split_at):
        s = "".join(cur)
        if split_at == "//":
            # 前段 + "/" + "*"… 不对——按出现内容拆：// -> "/"+"/"
            out.append(quote + s + "/")
            out.append(quote + "/" + quote)  # 第二个 // 拆成 "/"+"/"
        # 统一在下面主循环处理，这里不用
    # 简化：逐字符扫描，遇 "//" 或 "/*" 时结束当前字面量段，把这两个字符各自
    # 放入独立段（相邻拼接），继续扫描
    segs = []
    while i < len(body):
        if body.startswith("//", i) or body.startswith("/*", i):
            tok = body[i:i + 2]
            if cur:
                segs.append("".join(cur)); cur = []
            segs.append(tok[0]); segs.append(tok[1])
            i += 2
        else:
            ch = body[i]
            # 字面量内部的转义符（\" \\ \n 等）成对搬运，防止把 \" 误判结尾——
            # 本函数只在“整段字面量内容”上运行，转义已在 tokenizer 处理
            cur.append(ch)
            i += 1
    if cur:
        segs.append("".join(cur))
    return [quote + s + quote for s in segs if s != ""] or [quote + quote]


def tok_scan(text):
    """扫描源码，返回 (out_text, stats)。正确处理字符串/字符/原始串。"""
    out = []
    n = len(text)
    i = 0
    stats = {"line": 0, "block": 0, "litsplit": 0}
    def emit_lit(start):
        # 处理普通字符串字面量（含 u8/u/UR/L 前缀由调用处保证从引号开始）
        j = start + 1
        buf = [text[start]]
        while j < n:
            c = text[j]
            if c == "\\" and j + 1 < n:
                buf.append(text[j:j + 2]); j += 2; continue
            buf.append(c); j += 1
            if c == '"':
                break
        lit = "".join(buf)
        inner = lit[1:-1]
        pieces = split_lit(inner, '"') if ('//' in inner or '/*' in inner) else None
        if pieces:
            stats["litsplit"] += 1
            out.append(" ".join(pieces))
        else:
            out.append(lit)
        return j
    def emit_chrlit(start):
        j = start + 1
        buf = [text[start]]
        while j < n:
            c = text[j]
            if c == "\\" and j + 1 < n:
                buf.append(text[j:j + 2]); j += 2; continue
            buf.append(c); j += 1
            if c == "'":
                break
        lit = "".join(buf)
        inner = lit[1:-1]
        pieces = split_lit(inner, "'") if ('//' in inner or '/*' in inner) else None
        if pieces:
            stats["litsplit"] += 1
            out.append(" ".join(pieces))
        else:
            out.append(lit)
        return j
    while i < n:
        c = text[i]
        two = text[i:i + 2]
        if two == "//":
            j = text.find("\n", i)
            stats["line"] += 1
            if j == -1:
                break  # 文件尾注释，直接丢
            i = j  # 保留换行（下面正常处理）
            continue
        if two == "/*":
            j = text.find("*/", i + 2)
            j = n if j == -1 else j + 2
            span = text[i:j]
            stats["block"] += 1
            # 等价空白：内部换行保留，其余用空格
            out.append("".join("\n" if ch in "\r\n" else " " for ch in span))
            i = j
            continue
        if c == '"':
            i = emit_lit(i); continue
        if c == "'":
            i = emit_chrlit(i); continue
        out.append(c)
        i += 1
    return "".join(out), stats


def main():
    os.makedirs(SECRETS, exist_ok=True)
    total = {"line": 0, "block": 0, "litsplit": 0}
    for name in SET10:
        src = os.path.join(ROOT, "src", "pay", name)
        if not os.path.exists(src):
            # 密封后（步骤②已删明文）：secrets/plaintext 主档即权威源，原样保留
            m = os.path.join(SECRETS, name)
            if os.path.exists(m):
                print("%-22s (master-authoritative, kept as-is)" % name)
                continue
            print("MISSING:", src); sys.exit(1)
        text = io.open(src, encoding="utf-8", newline="").read()
        outtext, stats = tok_scan(text)
        assert "//" not in outtext and "/*" not in outtext, name + ": residue"
        with io.open(os.path.join(SECRETS, name), "w", encoding="utf-8", newline="") as f:
            f.write(outtext)
        for k in total: total[k] += stats[k]
        print("%-22s line=%-4d block=%-4d litsplit=%-3d -> %d bytes" %
              (name, stats["line"], stats["block"], stats["litsplit"], len(outtext)))
    print("TOTAL", total)
    # 明文薄壳原样同步（secrets/plaintext = 完整离线主档编译视图）
    import shutil
    for name in SHELLS:
        src = os.path.join(ROOT, "src", "pay", name)
        if os.path.exists(src):
            shutil.copyfile(src, os.path.join(SECRETS, name))
            print("shell  %-22s -> byte-identical copy" % name)
    # 逐字节门禁自检
    for name in SET10:
        d = open(os.path.join(SECRETS, name), "rb").read()
        assert b"//" not in d and b"/*" not in d, name


if __name__ == "__main__":
    main()
