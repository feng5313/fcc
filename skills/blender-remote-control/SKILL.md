---
name: blender-remote-control
description: 通过 TCP 远程控制 Blender（本机或局域网）：执行任意 bpy Python 代码、查询/修改场景数据、远程触发渲染、headless 长驻运行。当需要控制/操作 Blender、向 Blender 发送 Python/bpy 命令、批量自动化 3D 事务、或排查 Blender 远程控制服务（默认端口 5599 未监听、密码错误等）时使用。
---

# Blender 远程控制

服务端为 Blender 用户脚本目录 `scripts/startup/` 下的 `blender_remote_control.py`
（见本技能 `assets/`，Windows 默认安装位置：
`%APPDATA%\Blender Foundation\Blender\<版本>\scripts\startup\`）。
Blender 启动即自动监听 TCP **5599**（0.0.0.0），在主线程执行远程代码（线程安全）。

## 快速使用

1. 确认 Blender 已启动且服务在监听：

```cmd
netstat -ano | findstr :5599
```

2. 用客户端脚本执行代码（纯标准库，任意 Python 3 可运行）：

```bash
python <skill>/scripts/blender_exec.py "bpy.app.version_string"
python <skill>/scripts/blender_exec.py --host 192.168.1.5 "len(bpy.data.objects)"
python <skill>/scripts/blender_exec.py - < script.py        # stdin 送入多行代码
python <skill>/scripts/blender_exec.py --raw "print(bpy.data.scenes[:])"  # 只看文本输出
```

响应 JSON：`{"ok": bool, "result": "末表达式repr", "stdout": "...", "stderr": "..."}`
（`ok=false` 时 `stderr` 含完整 traceback；退出码非 0）。

命名空间与 Blender 内置 Python Console 一致，已预注入（无需 import 直接用）：
`bpy`、`mathutils`、`bmesh` 及快捷别名 `B`(bpy)、`C`(context)、`D`(data)；
变量与 import 在请求间持久保留（REPL 风格）。

## 常用操作

```python
# 查询场景
"[o.name for o in bpy.data.objects]"
# 修改（REPL 风格：变量与 import 跨请求保留）
"import bpy; bpy.ops.mesh.primitive_uv_sphere_add(location=(0,0,2))"
"bpy.context.active_object.scale = (2, 2, 2)"
# 渲染并保存
"import bpy; bpy.ops.render.render(write_still=True)"   # 先设输出路径
"bpy.context.scene.render.filepath = r'D:/work/out.png'; bpy.ops.render.render(write_still=True)"
# 保存文件 / 退出 Blender
"bpy.ops.wm.save_as_mainfile(filepath=r'D:/work/temp.blend')"
"bpy.ops.wm.quit_blender()"
```

注意：远程代码里的 `exit()` 会被捕获为异常，不会杀掉 Blender；
用 `bpy.ops.wm.quit_blender()` 退出。

## headless 长驻（无窗口服务器模式）

`blender --background` 完成启动即退出（timers 不保活），需保活脚本：

```bash
"C:/Program Files/Blender Foundation/Blender 5.2/blender.exe" --background \
  --python <skill>/scripts/blender_headless_keepalive.py -- --duration 3600
# --duration 0（默认）= 无限运行；也可远程发送 quit_blender() 退出
```

## 配置

服务端配置（优先级：环境变量 > 同目录 `blender_remote_control.json` > 默认值）：

| 项 | 默认 | 环境变量 | 说明 |
|---|---|---|---|
| host | 0.0.0.0 | BLENDER_REMOTE_HOST | 改 127.0.0.1 仅限本机 |
| port | 5599 | BLENDER_REMOTE_PORT | |
| password | 空(不校验) | BLENDER_REMOTE_PASSWORD | 非空则客户端须带相同口令 |

客户端对应 `--host/--port/--password`。长时间任务（渲染）用 `--timeout 3600`。

## 部署到其它机器

复制 `assets/blender_remote_control.py` 到目标机 Blender 用户目录
`scripts/startup/`（不存在则创建），重启 Blender 即生效。
局域网访问需放行防火墙入站 TCP 5599：
`netsh advfirewall firewall add rule name="Blender Remote Control 5599" dir=in action=allow protocol=TCP localport=5599`

## 故障排查

- **5599 未监听**：Blender 未启动；或端口被占用（同时开第二个实例时后者打印
  `NOT started` 不监听，属预期防冲突行为）。
- **GUI 正常但连不上**：查防火墙；确认监听地址非 127.0.0.1。
- **返回 bad password**：客户端与服务端口令不一致。
- **协议**：按行收发 UTF-8 JSON（请求 `{"code": "...", "password": "..."}`，
  响应见上）；也接受不以 `{` 开头的纯文本行整行作为代码（便于 telnet/nc）。
- 服务端脚本被 Blender 启动流程 import 两次是正常现象，内置 guard 保证只监听一次。
