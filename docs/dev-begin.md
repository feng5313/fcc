# fcc 开发新手指引

> 极简图片浏览工具（3D 布料物理、16 类粒子、视频/音乐、照片编辑、壁纸）。C++17 / MSVC / DX11 主平台。

---

## 1. 构建（唯一正确方式）

```bat
install.bat              :: 主分支：编译+打包+静默安装到 %LOCALAPPDATA%\fcc
build.bat                :: 非主分支：仅编译（默认 Release）
build.bat RelWithDebInfo :: 调试推荐（优化+PDB）
build\Release\FanSeeSee.exe <图片或目录>   :: 运行
```

- ⚠️ **禁止直接调用 cmake**，必须走 build.bat / install.bat
- **改 Shader（res/shaders/）和 Lua（lua/）无需编译**，运行期热加载
- 首次构建自动初始化 submodule + 预构建第三方库，耗时几分钟正常
- 首次构建自动下载汇编器 nasm/yasm（`scripts/fetch_nasm.bat`，锁定版本 SHA256 校验，存 `build_tools/`）；libaom 还需要 perl（`rtcd.pl` 生成 RTCD 源），`build.bat` 自动把 Git 自带 perl（`<git>\usr\bin`）加入 PATH；机器 PATH 无 perl 且无 Git 时自行安装
- **产物目录**：Release → `build\Release\FanSeeSee.exe`；RelWithDebInfo → `build_RelWithDebInfo\RelWithDebInfo\FanSeeSee.exe`（独立目录，不是 `build\RelWithDebInfo`）
- **PCH**：`target_precompile_headers(fcc PCH src/fcc_pch.h)`（windows.h/d3d11.h/dxgi.h/wrl/imgui.h/json.hpp + 常用 std），`cmake_minimum_required` 须 ≥3.16。新 `.cpp` 自动吃到 PCH，头里已有的同名 include 冗余无害；miniz 等 C 源已按语言排除
- **警告级别**：主目标 `/W3`；第三方与插件目标由 `fcc_pin_warning_level()` 从继承链剔除 `/Wn` 后钉回 `/W1`（避免 D9025）。**新增/改动代码必须零警告**；存量警告按类别待修（见 `docs/refine1.md` §9 G-5），不得用 `/wd` 大面积静默
- **UNITY_BUILD 默认 OFF**（开关 `FCC_UNITY_BUILD` / `FCC_UNITY_BUILD_FCC`）：实测开启会跨 TU 重定义（第三方 683 error、fcc 侧 265，见 refine1 §9 G-8）；开启前置＝先完成符号/宏隔离改造，逐文件用 `SKIP_UNITY_BUILD_INCLUSION TRUE` 排除

## 2. 关键代码

```
src/main_dx11.cpp        ★ 主入口（DX11+DComp；GL 参考实现 main.cpp 已随 GL 链清除）
src/render_backend.h     ★ 渲染后端抽象（40+ 纯虚方法；实现 render_backend_dx11.cpp）
src/viewer.h  config.h   ★ 全局 g_viewer / g_config（190+ 字段）
src/env.cpp              ★ Env 单例：点分名注册全局状态，供 Lua/debug-server 读写
src/fcc_rpc.cpp          RPC 分发（app/env/ui/overlay/particle/fbx/model）
src/particle/            粒子系统（16 类型 GPU Compute + RPC 注册表）
src/plugins/             插件宿主 + C ABI（fcc_plugin_api.h v37）+ mpv/lua/webm
src/settings_ui.cpp      设置面板 + 配置序列化（configToJson/jsonToConfig 全量桥；写盘已 diff 化）
src/texture_cache.h      纹理/像素缓存（条目类型 TexCacheEntry，原 GLTexture 已改名 #2914序6）
src/tex_limits.h         GPU 上限与共享缓冲符号（g_maxTextureSize / g_fboW / g_fboH / g_pixelBuffer；GL 后端废弃后由 gl_helpers.h 迁入，gl_helpers.cpp/h 已删除）
src/{softbody*,photo_editor/,debug_server.cpp,image_decoder.cpp,...}
3rd/  第三方库    res/  资源（shaders/i18n/模型/音效）    lua/  运行期脚本
AGENTS.md ★ 开发规则必读
```

## 3. 架构要点

- **渲染**：D3D11 → SwapChain → DirectComposition → DWM，零 CPU 回读。所有渲染走 `render::Backend` 抽象（当前唯一实现 = DX11，GL 后端已废弃 #2914序6）。
- **线程**：主线程=渲染线程**禁止阻塞**（长任务异步）；粒子 GPU 提交必须经 `particleRunOnOwner` 路由到 owner 线程；解码池/插件线程不得碰 DX11 设备/立即上下文。
- **插件**（C ABI v37）：DLL 导出唯一函数 `fcc_plugin_get_api()`；生命周期 init(hostApi) → update() → shutdown()；宿主经 `FccHostApi` 回调表（190+ 指针）供配置/纹理/UI/输入/日志能力；加载 `<exe>/plugins/*.dll`。插件可经 `rpc_register_domains` 注册 RPC 域（RPC `plugin.list/rpc_domains/call` 枚举与调用）。
- **全局状态**：`g_viewer` / `g_config` / `g_backend` / `plugins()` / `Env::instance()`。跨线程访问须加锁或原子。

## 4. 调试

**debug-server 首选**（详见 `skills/debug-server/SKILL.md`）：

```bat
FanSeeSee.exe <图片> --debug-server --no-exit        :: 默认端口 8620
curl http://127.0.0.1:8620/health
curl http://127.0.0.1:8620/screenshot?fmt=png -o shot.png
curl -X POST http://127.0.0.1:8620/lua -d "return fcc.env_get('app.version')"
```

端点：`/health` `/actions` `/action/<name>` `/env?prefix=` `/screenshot` `/lua` `/rpc/<域>/<op>`

**日志**：`--debug` 或 `--log` → stderr + `%TEMP%\fcc_log.txt`（5MB 截断）。

**常用参数**：`--exit-sec N`（**测试必加**）、`--no-exit`、`--particle`、`--convert`、`--cpu`、`--desktop-wallpaper`。

## 5. 开发铁律（AGENTS.md 精要）

1. 全面阅读相关代码再改，禁止片断打补丁；debug 需求注释默认不可靠
2. 善用 debug-server 技能拿运行期信息
3. 临时文件只准放 temp/、build_*/；测试必须 `--exit-sec 5` 自动退出
4. 禁止 PowerShell；禁止直接 cmake
5. 不乱杀 FanSeeSee.exe（只杀路径完全一致的）；不在桌面显示测试窗口

### 代码规范（refine1 序1~6 已落地，新代码必须遵守）

- **禁止空体 `catch(...)`**：每处至少 `LOGW("[域] 动作失败\n")` + 调用点标签；关键路径分层捕获 `json::exception` → `std::exception`(带 e.what) → `...`。存量热点（mpv_plugin_impl / settings_ui / curve）已清零。
- **日志走分级宏** `LOGD/LOGI/LOGW`（`log.h`），不要再新增裸 `dbgPrint`；诊断 env 开关集中注册到 Env，稳态路径避免反复 `getenv`。
- **配置保存**：改配置只调 `settingsSave()`（置脏）；落盘由 `settingsTick()`（renderer.cpp 每帧调用）按 ≥500ms 节流合并写，内容与上次快照相同则跳过写盘；退出走 `settingsFlushPending()`；不要每帧直调 `settingsSaveNow()`。
- **CI**：main 的 push/PR 已是硬门禁（`ci.yml`）；`--auto-test/--test-all` 在 src 尚无实现，测试接线（refine1 §11 序12/13）完成前 test job 会红——这是预期，不是新 bug。
- **不要再写 GL 分支**：`FCC_USE_DX11` 恒定义，GL 后端与 `gl_helpers.cpp/h` 已删除；改预处理块时注意极性——`#ifndef FCC_USE_DX11` 的**正文**才是死支（如 `contour_fit_gpu.cpp` 主体是 DX11 活代码）。

## 6. 常见任务

| 任务 | 做法 |
|------|------|
| 加配置项 | config.h 加字段 → settings_ui.cpp 序列化 + 设置面板 UI（Env 桥接自动生效）|
| 加粒子类型 | particle_system.h 枚举 → particle_ui.cpp 面板 → particle_shaders.h → particle_registry.cpp 注册 |
| 写插件 | DLL 导出 `fcc_plugin_get_api()` 实现 FccPluginApi，放 `<exe>/plugins/` |
| 调渲染 | --debug-server 后用 /screenshot + /env?prefix=viewer 对比状态 |

## 7. 机制速查

- **热重载**：Shader 保存即生效（~500ms 轮询）；Lua 重启生效
- **单实例**：默认新实例杀旧实例；壁纸/截屏/忙碌实例受保护
- **持久化**：全局 `<exe>/fcc.json`；每图元数据 `{目录}/.fcc_cache/{文件名}.fcc.json`
- **资源**：开发直读项目 `res/`；安装包为 `fpk/res.fpk`（虚拟路径仍为 `res/...`）
- **i18n**：res/i18n/*.json 六语言，代码用 `_()` 宏

## 8. 参考

`AGENTS.md`（规则必读）· `docs/refine1.md`（优化计划与执行进展：序1~6 已落地 main，序7~15 待做）· `README.md` · `docs/coordinates.md`（粒子坐标系）· `skills/debug-server/SKILL.md`

---
> 最后更新：2026-11-29