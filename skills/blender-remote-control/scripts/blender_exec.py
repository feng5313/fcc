#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Blender 远程控制客户端 CLI（纯标准库）

用法:
  blender_exec.py "code"                       执行单段代码
  blender_exec.py --host 192.168.1.5 "code"    控制局域网 Blender
  blender_exec.py - < script.py                从 stdin 读多行代码
  blender_exec.py --raw "print(...)"           仅输出文本(stdout/result)

响应 JSON: {"ok": bool, "result": "末表达式repr", "stdout": "...", "stderr": "..."}
ok=false 时退出码 1（stderr 含完整 traceback）。
长时间任务（渲染等）用 --timeout 调大，如 --timeout 3600。
"""
import argparse
import json
import socket
import sys


def main():
    ap = argparse.ArgumentParser(description="Blender remote control client")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=5599)
    ap.add_argument("--password", default="")
    ap.add_argument("--timeout", type=float, default=30.0,
                    help="socket 超时秒数，长任务(渲染)请调大")
    ap.add_argument("--raw", action="store_true",
                    help="仅输出文本：stdout + result（stderr 走标准错误）")
    ap.add_argument("code", nargs="*",
                    help="Python 代码；'-' 或缺省表示从 stdin 读取")
    args = ap.parse_args()

    if not args.code or args.code == ["-"]:
        code = sys.stdin.read()
    else:
        code = " ".join(args.code)
    if not code.strip():
        ap.error("empty code")

    req = {"code": code}
    if args.password:
        req["password"] = args.password

    try:
        s = socket.create_connection((args.host, args.port), timeout=args.timeout)
    except OSError as e:
        sys.stderr.write("connect %s:%d failed: %s\n" % (args.host, args.port, e))
        return 2
    try:
        s.settimeout(args.timeout)
        s.sendall((json.dumps(req) + "\n").encode("utf-8"))
        buf = b""
        while b"\n" not in buf:
            chunk = s.recv(65536)
            if not chunk:
                break
            buf += chunk
    finally:
        s.close()

    if b"\n" not in buf:
        sys.stderr.write("no/Incomplete response from server\n")
        return 2
    resp = json.loads(buf.split(b"\n", 1)[0].decode("utf-8"))

    if args.raw:
        out = resp.get("stdout") or ""
        if out:
            sys.stdout.write(out)
        result = resp.get("result")
        if result is not None:
            print(result)
        err = resp.get("stderr") or ""
        if err:
            sys.stderr.write(err)
    else:
        print(json.dumps(resp, ensure_ascii=False, indent=2))
    return 0 if resp.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
