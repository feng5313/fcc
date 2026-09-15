# -*- coding: utf-8 -*-
"""Blender 远程控制服务（startup 模块，随 Blender 自动启动）

机制：本文件放在 Blender 用户脚本目录 scripts/startup/ 下，
Blender 每次启动（GUI 或 --background）都会自动 import 本模块，
在主线程通过 bpy.app.timers 非阻塞轮询 TCP 连接（线程安全，
可直接操作 bpy），从而实现默认开启的远程控制。

配置：
  1. 同目录 blender_remote_control.json（可选）：
     {"host": "0.0.0.0", "port": 5599, "password": ""}
  2. 环境变量（优先级最高）：
     BLENDER_REMOTE_HOST / BLENDER_REMOTE_PORT / BLENDER_REMOTE_PASSWORD

协议（TCP，按行收发 UTF-8 JSON）：
  请求：{"code": "<python代码>", "password": "<口令(仅设置了password时需要)>"}
  响应：{"ok": true/false, "result": "最后表达式repr", "stdout": "...", "stderr": "..."}

  为便于手工调试，也接受不以 '{' 开头的纯文本行，整行作为 Python 代码执行。

示例（本机或远程机器）：
  python -c "import socket,json;s=socket.create_connection(('127.0.0.1',5599));s.sendall((json.dumps({'code':'bpy.app.version_string'})+'\n').encode());print(s.recv(65536).decode())"

  命令行示例：
  blender 远程退出: code 传 "import bpy; bpy.ops.wm.quit_blender()"

备注：
  - Blender 5.2 实测会把 startup 模块 import 两次，本脚本用进程级 guard
    保证只监听一次。
  - GUI 模式下由 bpy.app.timers 驱动；--background 模式下 Blender 完成启动
    后即退出（timers 不保活），如需 headless 长驻，用 --python 保活脚本
    周期调用本模块 _SERVER.poll() 即可。
"""
import ast
import builtins
import io
import json
import os
import select
import socket
import sys
import traceback

import bpy

# 进程级单例标志：Blender 启动流程可能把 startup 模块 import 多次
# （实测 5.2 会加载两次），builtins 上的属性跨模块实例持久，
# 用于保证整个进程内只启动一个监听实例。
_GUARD_ATTR = "__blender_remote_started__"
# server 实例同样持久化到 builtins：即使本模块被 Blender 重新加载
# （模块级代码重新执行、模块级变量被重置），外部脚本仍能取到活实例。
_SERVER_ATTR = "__blender_remote_server__"

MODULE_DIR = os.path.dirname(os.path.abspath(__file__))
CONF_PATH = os.path.join(MODULE_DIR, "blender_remote_control.json")

DEFAULTS = {
    "host": "0.0.0.0",   # 监听所有网卡；仅本机使用可改为 127.0.0.1
    "port": 5599,
    "password": "",      # 非空时客户端必须提供相同 password
    "tick": 0.05,        # 轮询间隔（秒）
}

# 所有连接共享的持久命名空间（REPL 风格：变量跨请求保留）。
# 预注入常用模块，对齐 Blender 内置 Python Console 体验：无需 import 直接用。
# 注意 C(context)/D(data) 不能在此静态捕获：startup 阶段它们是受限代理
# (_RestrictData)，且加载新 .blend 后 bpy.data 引用会更换——
# 由 _exec_code 每次执行前动态刷新。
_NS = {
    "__name__": "__blender_remote__",
    "bpy": bpy,
    "B": bpy,
}
try:
    import mathutils
    _NS["mathutils"] = mathutils
except ImportError:
    pass
try:
    import bmesh
    _NS["bmesh"] = bmesh
except ImportError:
    pass


def _load_conf():
    conf = dict(DEFAULTS)
    try:
        with open(CONF_PATH, "r", encoding="utf-8") as f:
            file_conf = json.load(f)
        if isinstance(file_conf, dict):
            for k in ("host", "port", "password", "tick"):
                if k in file_conf:
                    conf[k] = file_conf[k]
    except OSError:
        pass
    except Exception:
        print("[blender-remote] warning: bad config json ignored: %s" % CONF_PATH)
    conf["host"] = os.environ.get("BLENDER_REMOTE_HOST", conf["host"])
    try:
        conf["port"] = int(os.environ.get("BLENDER_REMOTE_PORT", conf["port"]))
    except ValueError:
        pass
    conf["password"] = os.environ.get("BLENDER_REMOTE_PASSWORD", conf["password"])
    try:
        conf["tick"] = float(conf["tick"])
    except (TypeError, ValueError):
        conf["tick"] = DEFAULTS["tick"]
    conf["tick"] = max(0.001, conf["tick"])  # 0 会使 timer 停止
    return conf


def _exec_code(code):
    """在 bpy 主线程命名空间执行代码，返回 (ok, result_repr, stdout, stderr)。"""
    # C/D 动态刷新：startup 阶段的 bpy.data/context 是受限代理，
    # 且加载新 .blend 后引用会更换
    _NS["C"] = bpy.context
    _NS["D"] = bpy.data
    out, err = io.StringIO(), io.StringIO()
    old_out, old_err = sys.stdout, sys.stderr
    sys.stdout, sys.stderr = out, err
    result = None
    has_result = False
    ok = True
    try:
        tree = ast.parse(code, "<remote>", "exec")
        # 末尾若是表达式，单独 eval 以返回其值（REPL 风格）
        if tree.body and isinstance(tree.body[-1], ast.Expr):
            last = tree.body.pop()
            if tree.body:
                exec(compile(tree, "<remote>", "exec"), _NS)
            result = eval(compile(ast.Expression(last.value), "<remote>", "eval"), _NS)
            has_result = True
        else:
            exec(compile(tree, "<remote>", "exec"), _NS)
    except BaseException:
        ok = False
        err.write(traceback.format_exc())
    finally:
        sys.stdout, sys.stderr = old_out, old_err
    return ok, (repr(result) if has_result else None), out.getvalue(), err.getvalue()


class _RemoteServer(object):
    def __init__(self, conf):
        self.conf = conf
        self.clients = {}  # conn -> {"buf": bytes, "addr": str}
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        # 注意：Windows 下 SO_REUSEADDR 是端口劫持语义，可造成同进程重复绑定，
        # 因此不设置；端口已被占用时 bind 抛异常，由 register() 捕获降级。
        self.sock.bind((conf["host"], int(conf["port"])))
        self.sock.listen(8)
        self.sock.setblocking(False)

    def close(self):
        for conn in list(self.clients):
            try:
                conn.close()
            except OSError:
                pass
        self.clients.clear()
        try:
            self.sock.close()
        except OSError:
            pass

    def poll(self):
        # 1) 接受新连接
        while True:
            try:
                conn, addr = self.sock.accept()
            except (BlockingIOError, InterruptedError):
                break
            except OSError:
                break
            conn.setblocking(False)
            self.clients[conn] = {"buf": b"", "addr": "%s:%d" % addr}
        if not self.clients:
            return
        # 2) 读/异常
        try:
            readable, _, exceptional = select.select(list(self.clients), [], list(self.clients), 0)
        except OSError:
            return
        for conn in readable:
            state = self.clients.get(conn)
            if state is None:
                continue
            try:
                data = conn.recv(65536)
            except (BlockingIOError, InterruptedError):
                continue
            except OSError:
                data = b""
            if not data:
                self._drop(conn)
                continue
            state["buf"] += data
            while b"\n" in state["buf"]:
                line, _, rest = state["buf"].partition(b"\n")
                state["buf"] = rest
                try:
                    self._handle_line(conn, line.decode("utf-8", "replace"))
                except Exception:
                    traceback.print_exc()
                    self._drop(conn)
                    break
        for conn in exceptional:
            self._drop(conn)

    def _drop(self, conn):
        try:
            conn.close()
        except OSError:
            pass
        self.clients.pop(conn, None)

    def _send(self, conn, obj):
        data = (json.dumps(obj, ensure_ascii=True) + "\n").encode("utf-8")
        conn.setblocking(True)   # 响应一般很小，短暂阻塞可接受
        try:
            conn.sendall(data)
        finally:
            try:
                conn.setblocking(False)
            except OSError:
                pass

    def _handle_line(self, conn, text):
        s = text.strip()
        req = None
        if s.startswith("{"):
            try:
                obj = json.loads(s)
                if isinstance(obj, dict):
                    req = obj
            except ValueError:
                req = None
        if req is None:
            # 纯文本协议（s 已 strip，兼容 telnet/nc 的 CRLF）
            req = {"code": s}
        password = self.conf.get("password") or ""
        if password and req.get("password") != password:
            self._send(conn, {"ok": False, "error": "bad password"})
            return
        code = req.get("code")
        if not isinstance(code, str):
            self._send(conn, {"ok": False, "error": "field 'code' must be a string"})
            return
        ok, result, out, err = _exec_code(code)
        self._send(conn, {"ok": ok, "result": result, "stdout": out, "stderr": err})


# 当前进程内已启动的 server 实例（供测试/外部脚本手动驱动 poll()）；
# 跨模块重载的稳定引用请用 getattr(builtins, "__blender_remote_server__")
_SERVER = None


def register():
    if getattr(builtins, _GUARD_ATTR, False):
        # 模块被 Blender 再次 import：跳过，保持单实例
        return
    try:
        conf = _load_conf()
        server = _RemoteServer(conf)
    except OSError as e:
        # 端口被占用等：不阻断 Blender 启动（例如同时开了第二个实例）
        print("[blender-remote] NOT started: %s" % e)
        return
    except Exception:
        print("[blender-remote] init failed:")
        traceback.print_exc()
        return

    setattr(builtins, _GUARD_ATTR, True)
    setattr(builtins, _SERVER_ATTR, server)
    global _SERVER
    _SERVER = server

    def _tick():
        try:
            server.poll()
        except Exception:
            traceback.print_exc()
        return conf["tick"]

    bpy.app.timers.register(_tick, first_interval=0.1, persistent=True)
    print("[blender-remote] listening on %s:%s (password %s)" % (
        conf["host"], conf["port"], "on" if conf["password"] else "off"))


register()
