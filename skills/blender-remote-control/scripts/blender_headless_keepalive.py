#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""headless 保活驱动：blender --background --python 本文件 [-- --duration N]

Blender background 模式完成启动后即退出（timers 不保活），本脚本在主线程
周期调用 blender_remote_control 服务端的 poll()，等效 GUI 模式下
bpy.app.timers 的调度，使远程控制在 headless 下持续可用。

用法:
  blender --background --python blender_headless_keepalive.py -- --duration 3600
  --duration 0（默认）= 无限运行；退出方式：外部 kill，或远程执行
  bpy.ops.wm.quit_blender()（经本服务发送即可）。
"""
import builtins
import sys
import time

duration = 0.0
if "--" in sys.argv:
    rest = sys.argv[sys.argv.index("--") + 1:]
    if "--duration" in rest:
        try:
            duration = float(rest[rest.index("--duration") + 1])
        except (IndexError, ValueError):
            pass

srv = getattr(builtins, "__blender_remote_server__", None)
if srv is None:
    mod = sys.modules.get("blender_remote_control")
    srv = getattr(mod, "_SERVER", None) if mod else None

if srv is None:
    print("[keepalive] ERROR: blender_remote_control not loaded (install to scripts/startup/)")
    import bpy
    bpy.ops.wm.quit_blender()
else:
    print("[keepalive] driving %s:%s, duration=%ss" % (
        srv.conf["host"], srv.conf["port"], duration or "inf"))
    end = (time.time() + duration) if duration > 0 else None
    try:
        while True:
            try:
                srv.poll()
            except Exception:
                import traceback
                traceback.print_exc()
            if end is not None and time.time() >= end:
                break
            time.sleep(0.02)
    except KeyboardInterrupt:
        pass
    print("[keepalive] done")
