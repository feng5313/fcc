# pack_fpk.py — 把目录打成非压缩 zip(.fpk), 保留目录名与文件时间戳
# 用法: python scripts/pack_fpk.py <src_dir> <out.fpk>
# 例: python scripts/pack_fpk.py res fpk/res.fpk  → 包内为 res/...
# 默认排除源/中间文件(fcc.ora, fcc.png, images.png, *.py, *.rc 等), 保留 .fcc_cache
from __future__ import print_function
import os
import sys
import time
import zipfile

SKIP_DIRS = {".cache", ".git", "__pycache__"}
SKIP_NAMES = {
    "fcc.ora",
    "fcc.png",
    "images.png",
    "fcc.ico",
    "resource_msvc.rc",
    "resource.rc.in",
}
SKIP_EXTS = {".py", ".ora", ".rc"}


def skip_file(name):
    n = name.lower()
    if n in SKIP_NAMES:
        return True
    if n.startswith("."):
        return True
    # (#2558) undo/redo 历史不入安装包(用户运行时数据, 体积大)
    if n.endswith(".fcc.history.json"):
        return True
    _, ext = os.path.splitext(n)
    if ext in SKIP_EXTS:
        return True
    if n.endswith(".rc.in"):
        return True
    return False


def pack(src, dst):
    src = os.path.abspath(src)
    if not os.path.isdir(src):
        raise SystemExit("not a directory: " + src)
    parent = os.path.dirname(src)
    out_dir = os.path.dirname(os.path.abspath(dst))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    nfile = 0
    with zipfile.ZipFile(dst, "w", compression=zipfile.ZIP_STORED, allowZip64=True) as z:
        for dirpath, dirnames, filenames in os.walk(src):
            dirnames[:] = [d for d in dirnames if d.lower() not in SKIP_DIRS]
            rel_dir = os.path.relpath(dirpath, parent)
            for fn in filenames:
                if skip_file(fn):
                    continue
                full = os.path.join(dirpath, fn)
                arc = os.path.join(rel_dir, fn).replace("\\", "/")
                st = os.stat(full)
                zi = zipfile.ZipInfo(arc)
                zi.date_time = time.localtime(st.st_mtime)[:6]
                zi.compress_type = zipfile.ZIP_STORED
                with open(full, "rb") as f:
                    z.writestr(zi, f.read())
                nfile += 1
    print("wrote", dst, "files", nfile)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        print("usage: python scripts/pack_fpk.py <src_dir> <out.fpk>")
        sys.exit(2)
    pack(sys.argv[1], sys.argv[2])
