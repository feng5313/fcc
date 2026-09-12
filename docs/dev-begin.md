# fcc 开发新手指引

> 本文档面向新加入 fcc 项目的开发者，简明扼要介绍项目架构与开发要点。
> 项目定位：极简图片浏览工具（带 3D 变形、粒子特效、视频/音乐播放、照片编辑等扩展功能）。

---

## 1. 项目概览

| 项目 | 说明 |
|------|------|
| 名称 | 风吹吹（FCC, Fan See See） |
| 版本 | 见 `VERSION` 文件（每次构建自动递增） |
| 语言 | C++17（MSVC 为主，兼容 MinGW/GCC） |
| 平台 | Windows（主平台，DX11 后端），跨平台代码预留（GL 后端） |
| 构建 | CMake ≥ 3.15 + Visual Studio 2022+（C++ 工作负载） |
| 许可 | 源码开放、不得分发（见 LICENSE） |

**核心特性**：
- 图片浏览（透明窗口、3D 布料物理变形、缩放/旋转动画）
- 视频/音乐播放（MPV 插件）
- 粒子特效系统（16 类型，GPU Compute Shader）
- 照片编辑器（多层、画笔、调色、美颜）
- 桌面壁纸模式、截屏工具、文件关联
- Lua/Python 脚本插件、HTTP 远程调试服务

---

## 2. 目录结构

```
fcc/
├── src/                    # 主程序源码
│   ├── main_dx11.cpp       # ★ 主入口（DX11 模式，Windows 实际运行入口）
│   ├── main.cpp            # GL 模式入口（跨平台参考实现）
│   ├── main_dispatch.cpp   # 主线程任务分发（RPC 路由）
│   ├── render_backend.h    # ★ 渲染后端抽象接口（40+ 纯虚方法）
│   ├── render_backend_dx11.cpp    # DX11 后端实现
│   ├── render_backend_opengl.cpp  # OpenGL 后端实现
│   ├── dx11_context.cpp    # D3D11 设备/交换链/DComp 管理
│   ├── viewer.h            # ★ 全局查看器状态 g_viewer
│   ├── config.h            # ★ 全局配置 g_config（190+ 字段）
│   ├── renderer.cpp        # 渲染管线（MVP/ImGui/视频帧）
│   ├── image_decoder.cpp   # 图像解码（stb/libwebp/WIC/SVG/ICO/PCX）
│   ├── image_list.cpp      # 图像列表管理
│   ├── input_handler.cpp   # 输入处理（鼠标/键盘/滚轮）
│   ├── keybind_system.cpp  # 按键绑定系统（可自定义）
│   ├── curve.cpp           # 贝塞尔曲线覆盖层
│   ├── softbody.cpp        # CPU 布料物理引擎
│   ├── softbody_gpu_dx11.cpp # GPU 布料物理（HLSL Compute）
│   ├── particle/           # 粒子系统（GPU Compute + 程序化贴图）
│   │   ├── particle_system.cpp
│   │   ├── particle_ui.cpp
│   │   ├── particle_shaders.h  # GLSL 430 Compute Shader
│   │   └── procedural_textures*.cpp  # 程序化纹理生成
│   ├── plugins/            # 插件系统
│   │   ├── plugin_host.cpp # 插件宿主（加载/管理 DLL）
│   │   ├── fcc_plugin_api.h # ★ 插件 C ABI 接口（v30）
│   │   ├── mpv_plugin_impl.cpp # MPV 视频插件
│   │   ├── lua_plugin.cpp  # LuaJIT 脚本插件
│   │   └── webm/           # WebM(AV1)+AVIF 编解码插件
│   ├── photo_editor/       # 照片编辑器（多层/画笔/调色）
│   ├── gpu_scene/          # 通用 GPU 场景渲染（粒子+FBX 统一）
│   ├── debug_server.cpp    # ★ HTTP 远程调试服务（--debug-server）
│   ├── env.cpp             # ★ 全局状态单例 Env（反射注册表）
│   ├── fcc_rpc.cpp         # 通用 RPC 分发器
│   ├── shader_manager.cpp  # Shader 外部化 + 热重载
│   ├── fcp_format.cpp      # FCP 自研多层图片格式（.fcc/.ora）
│   ├── i18n.cpp            # 多语言支持（6 语言 + 自定义）
│   ├── platform_win32.cpp  # Windows 平台层（ULW/DPI/单实例/IME）
│   ├── desktop_wallpaper.cpp # 桌面壁纸模式
│   ├── screenshot_tool.cpp # 截屏工具
│   ├── self_installer.cpp  # 自安装单文件（--installer）
│   └── ...
├── 3rd/                    # 第三方库（git submodule + 手动克隆）
│   ├── glfw/               # GLFW 窗口库
│   ├── imgui/              # Dear ImGui UI 库
│   ├── json/               # nlohmann/json
│   ├── luajit/             # LuaJIT 2.1
│   ├── freetype/           # FreeType 字体渲染
│   ├── libwebp/            # WebP 编解码
│   ├── libavif/            # AVIF 编解码
│   ├── libaom (ext/aom)    # AV1 编解码（libaom）
│   ├── libwebm/            # WebM(Matroska) 容器
│   ├── opus/               # Opus 音频编码
│   ├── AnimatedGIF/        # GIF 动画解码
│   ├── clipper2/           # 多边形布尔运算
│   ├── ufbx/               # FBX 解析
│   ├── mpv/                # libmpv 运行时
│   └── stb_image.h / stb_image_write.h / nanosvg.h / ...
├── res/                    # 资源文件
│   ├── shaders/            # ★ Shader 源码（GLSL/HLSL，运行期加载+热重载）
│   ├── i18n/               # 翻译 JSON（6 语言）
│   ├── models/             # 3D 模型（EDSR ONNX 等）
│   ├── sounds/             # 音效（烟花等）
│   ├── textures/           # 纹理（昆虫翅膀等）
│   └── fcc.jpg / fcc.ico   # 内嵌图片/图标
├── lua/                    # Lua 脚本（运行期加载）
│   ├── explorer.lua        # 文件浏览器
│   ├── lrc_download.lua    # 歌词下载
│   └── particle-papers.lua # 纸片粒子
├── docs/                   # 文档
├── scripts/                # 构建脚本
├── CMakeLists.txt          # ★ 主 CMake 配置
├── build.bat               # ★ 一键构建脚本（开发者入口）
├── install.bat             # 构建 + 打包安装器 + 静默安装
├── VERSION                 # 版本号（自动递增）
└── AGENTS.md               # ★ 开发规则（必读）
```

---

## 3. 构建系统

### 3.1 一键构建（推荐）

```bat
:: 主分支：构建 + 打包安装器 + 静默安装到 %LOCALAPPDATA%\fcc
install.bat

:: 非主分支：仅编译（Release 默认，优化无 PDB）
build.bat

:: 指定配置
build.bat RelWithDebInfo :: 优化 + PDB（调试推荐）
build.bat Debug          :: Debug
build.bat install        :: Release + 打包独立安装器 + 静默安装
```

**输出位置**：
- `build/Release/fcc.exe`（Release/install）
- `build_RelWithDebInfo/fcc.exe`（RelWithDebInfo）
- `build_Debug/fcc.exe`（Debug）

### 3.2 前置条件

- **Visual Studio 2022+**（C++ 工作负载）
- **CMake ≥ 3.15**
- **Git**（含 submodule 支持）
- **Python3**（生成内嵌资源头文件）
- **DirectX SDK / Windows SDK**（DX11 后端）

### 3.3 构建流程（build.bat 自动处理）

1. 初始化 git submodule（glfw/imgui/json/luajit/freetype/libwebp/libavif/libwebm/AnimatedGIF）
2. 克隆 libaom（AV1 编解码）
3. 克隆 libopus（WebM 音频）
4. 预构建 libaom（一次性，~2-4 分钟）
5. 生成 libmpv 导入库
6. 构建 LuaJIT 静态库
7. CMake configure（首次或配置变更时）
8. CMake build（增量编译）

### 3.4 重要规则

> ⚠️ **禁止直接调用 cmake！** 必须使用 `build.bat` 或 `install.bat`。
> 修改 Shader 和 Lua 脚本**不需要编译**（运行期热重载）。

### 3.5 版本自动递增

- `VERSION` 文件格式：`major.minor.build`
- 每次构建 build+1，build 达到 99 时归 1 并 minor+1
- 由 CMakeLists.txt 自动处理，无需手动维护

---

## 4. 架构总览

### 4.1 入口点

| 入口文件 | 模式 | 说明 |
|----------|------|------|
| `src/main_dx11.cpp` | **DX11（主）** | Windows 实际运行入口，全 GPU 管线 |
| `src/main.cpp` | GL（参考） | 跨平台参考实现，FBO + UpdateLayeredWindow |

**DX11 模式渲染管线**：
```
D3D11 渲染 → SwapChain → DirectComposition → DWM
零 CPU 像素回读（全 GPU 合成）
```

**GL 模式渲染管线**：
```
ImGui + GLFW/OpenGL 渲染到 FBO → 逐像素合成 → UpdateLayeredWindow
```

### 4.2 渲染后端抽象

`render::Backend`（`src/render_backend.h`）是核心抽象接口，40+ 纯虚方法：

- 生命周期：`init/shutdown/resize`
- 帧控制：`beginFrame/endFrame/clear`
- 纹理：`createTexture/createStreamingTexture/updateTextureData`
- 网格：`createMesh/createDynamicMesh/updateMeshVertices`
- 渲染：`renderMesh/renderDynamicMesh`
- 布料物理：`setSoftBodyCurves/setDeformBuffer`
- 编辑器：`beginPaintTarget/paintDabs/applyAdjustments`
- VR：`setVrViewParams`（立体重投影）

**实现**：
- `render_backend_dx11.cpp`（DX11 + DirectComposition）
- `render_backend_opengl.cpp`（OpenGL 3.3）

### 4.3 线程模型

| 线程 | 职责 | 注意事项 |
|------|------|----------|
| **主线程** | 渲染循环、UI、输入、窗口 | 唯一可调用 GL/DX11 渲染 API 的线程 |
| 粒子 worker | 粒子系统 GL 初始化/渲染 | 专用 GL 上下文，通过 owner 路由 |
| 解码线程池 | 后台图像解码 | 无 GL 调用，线程安全 |
| 插件线程 | MPV/Lua 插件异步加载 | 通过回调与主线程通信 |
| debug-server | HTTP 请求处理 | 独立 accept 线程 + 每连接线程 |

**关键约束**：
- 主线程 = 渲染线程，**禁止阻塞**（长操作必须异步）
- 跨线程状态访问必须加锁或使用原子操作
- 粒子系统 GL 调用必须路由到 owner 线程（`particleRunOnOwner`）

### 4.4 插件系统

**C ABI 接口**（`src/plugins/fcc_plugin_api.h`，v30）：

```c
// 插件导出唯一函数
const FccPluginApi* fcc_plugin_get_api();

// 宿主提供回调表（190+ 回调函数指针）
struct FccHostApi {
    uint32_t version;
    // 配置访问: config_get_string/float/int/bool, config_set_*
    // 查看器状态: viewer_get_scale, viewer_navigate, ...
    // 纹理访问: get_texture_pixels, upload_texture, free_texture
    // 渲染钩子: get_render_fbo, get_fbo_size
    // UI 钩子: ui_register_menu, ui_show_toast, ui_register_draw
    // 输入钩子: input_register, input_inject_key/mouse/wheel
    // 日志: log(fmt, ...)
    // 窗口控制: window_set_always_on_top, window_set_opacity
    // ... 更多回调（详见头文件）
};
```

**插件生命周期**：
1. Host `LoadLibrary(plugin.dll)`
2. Host 调用 `fcc_plugin_get_api()` 获取 `FccPluginApi` 结构体
3. Host 调用 `api->init(hostApi)` 传递回调表
4. Host 每帧调用 `api->update()`（可选）
5. Host 卸载时调用 `api->shutdown()`

**内置插件**：
| 插件 DLL | 功能 |
|----------|------|
| `fcc_mpv_plugin.dll` | 视频/音乐播放（libmpv） |
| `fcc_lua_plugin.dll` | LuaJIT 脚本桥接 |
| `fcc_webm_plugin.dll` | WebM(AV1)+AVIF 编解码 |
| `fcc_python_plugin.dll` | Python 脚本桥接（可选） |

**插件加载**：
- 扫描 `<exe>/plugins/*.dll`
- 异步加载（不阻塞启动）
- 支持运行时启用/禁用

### 4.5 全局状态

| 全局对象 | 头文件 | 说明 |
|----------|--------|------|
| `g_viewer` | `viewer.h` | 查看器状态（缩放/旋转/拖拽/纹理/视频） |
| `g_config` | `config.h` | 配置（190+ 字段，持久化到 fcc.json） |
| `g_backend` | `render_backend.h` | 渲染后端实例 |
| `plugins()` | `plugin_host.h` | 插件宿主单例 |
| `Env::instance()` | `env.h` | 全局状态单例（反射注册表） |

**Env 单例**（`src/env.cpp`）：
- 统一聚合分散的全局状态
- 按点分名字注册字段（`config.clothEnabled` / `viewer.scale`）
- 供 Lua/debug-server 实时访问修改

---

## 5. 调试方法

### 5.1 debug-server（推荐）

**启动**：
```bat
:: 服务端（被调试方）
fcc.exe <图片或目录> --debug-server [port] --no-exit

:: 客户端（跨机远程执行 lua）
fcc_cli.exe --host 127.0.0.1:8620 --lua "print('hi'); return fcc.env_get('app.version')"
```

**HTTP 端点**：
| 端点 | 说明 |
|------|------|
| `GET /health` | 存活/版本/uptime |
| `GET /actions` | 全部可调用 UI 动作清单 |
| `POST /action/<name>` | 同步触发 UI 动作 |
| `GET /env?prefix=` | Env 全量读取 |
| `POST /env/<name>` | 写字段（热改） |
| `POST /lua` | 异步执行 lua |
| `POST /rpc/<domain>/<op>` | 通用 RPC |
| `GET /screenshot` | 渲染帧截图 |

**RPC 域**：
- `app`：info / exit / screenshot / i18n
- `env`：get / set / list / dump
- `ui`：actions / trigger / trigger_sync
- `overlay`：属性线框（kinds / add / remove / set_physics）
- `particle`：粒子系统（emitters.add / set_params / world_info）
- `fbx`：FBX 模型（load / anim / mesh_snapshot）
- `model`：模型浏览/渲染（fbx_load / render）

**Lua API**：
```lua
fcc.action('toggle_particle_panel')        -- UI 动作
fcc.rpc('overlay','add',{kind='cloth'})    -- 通用 RPC
fcc.env_set('config.cloth.enabled', false) -- 配置读写
fcc.exit()                                 -- 安全退出
```

### 5.2 调试日志

```bat
:: 启用调试日志
fcc.exe <图片> --debug

:: 或
fcc.exe <图片> --log
```

日志输出：
- 控制台 stderr
- `%TEMP%\fcc_log.txt`（自动截断 5MB，UTF-8 BOM）
- OutputDebugString

### 5.3 测试与验证

> **注意**：`--auto-test` 和 `--test-all` 参数已在 #1797 中移除（删除全部自动测试代码+过时调试代码）。
> 当前验证方式：
> - 使用 debug-server + lua 脚本进行功能验证
> - 使用 `--exit-sec N` 参数控制自动退出（调试/验证场景必须加）
> - 使用环境变量钩子（如 `FCC_FISHSCENE`）注入特定场景

```bat
:: 验证场景示例（5 秒自动退出）
fcc.exe <图片> --debug --exit-sec 5

:: 注入鱼群场景
set FCC_FISHSCENE=1
fcc.exe <图片> --log --no-exit --exit-sec 20
```

### 5.4 命令行参数

| 参数 | 说明 |
|------|------|
| `--debug` / `--log` | 启用调试日志 |
| `--no-exit` | 不自动退出 |
| `--exit-sec N` | N 秒后自动退出 |
| `--debug-server [port]` | 启动 HTTP 调试服务（默认 8620） |
| `--host <addr>` | 远程调试客户端模式 |
| `--lua <code\|file>` | 执行 Lua 脚本 |
| `--particle` | 启动时自动打开粒子面板 |
| `--convert <path>` | 格式转换（无 UI，扩展名决定格式） |
| `--quality N` | JPEG/WebP 质量 (1-100) |
| `--installer <path>` | 生成安装程序 |
| `--gen-shader-cache` | 预生成 shader 缓存 |
| `--screenshot` | 独立截屏模式 |
| `--cpu` | 强制 CPU 软体物理 |
| `--desktop-wallpaper` | 桌面壁纸模式 |

---

## 6. 开发规则（必读）

> 来自 `AGENTS.md`，**必须严格遵守**：

1. **全面阅读代码**：必须全面阅读和需求相关的代码，充分分析后才能修改，禁止根据代码片断打狗屎补丁！
2. **注释不可靠**：对于 debug 类需求，注释默认不可靠，严禁面向注释编程！
3. **利用 debug-server**：必要时充分利用 debug-server 技能调试，控制/获取 fcc.exe 运行期信息。
4. **保持目录整洁**：保持项目目录整洁，禁止在除了 temp、build_* 目录以外的地方生成临时文件！
5. **自动测试**：运行测试/验证场景必须加 `--exit-sec 5` 参数 5 秒自动退出，防止进程挂起！
6. **禁止 PowerShell**：禁止使用 PowerShell！
7. **构建规则**：主分支运行 install.bat 编译安装，非主分支运行 build.bat 编译，**禁止直接调用 cmake！** 修改 Shader 和 lua 脚本不需要编译！
8. **进程管理**：不要乱杀 fcc.exe 进程！只能杀和目标 fcc.exe 路径完全一样的进程！
9. **窗口管理**：禁止在桌面区域显示测试窗口，以免打扰机主工作！

---

## 7. 重要机制

### 7.1 Shader 热重载

- Shader 源码外部化（`res/shaders/`）
- 运行期热重载（主线程每帧 pollHotReload，500ms 节流）
- 内容寻址缓存（FNV-1a / SHA-1）
- **修改 Shader 无需编译**，保存文件即生效

### 7.2 Lua 脚本热加载

- Lua 脚本从 `<exe>/lua/*.lua` 自动加载
- **修改 Lua 脚本无需编译**，重启 fcc 即生效
- 支持事件回调：`on_update(time)` / `on_image_loaded(source, w, h)`

### 7.3 单实例管理

- 默认严格单实例（新实例杀死旧实例）
- 可配置允许多开（`g_config.allowMultiInstance`）
- 壁纸模式/截屏/插件忙碌实例受保护

### 7.4 速退模式

- `residentMode = true`：驻留模式（鼠标移出不清除）
- `residentMode = false`：速退模式（鼠标移出即退出）
- 音乐文件始终驻留
- 可配置默认模式（`g_config.defaultResidentMode`）

### 7.5 桌面壁纸模式

- 进程受保护（不被杀死）
- 登录后自动恢复
- 支持 Fit/Stretch/Clone 三种模式

### 7.6 配置持久化

- 全局配置：`<exe>/fcc.json`（190+ 字段）
- 每图片元数据：`{dir}/.fcc_cache/{filename}.fcc.json`
- 翻译：`<exe>/language.json`（用户自定义）
- 语言选择：仅存 fcc.json（不存 language.json）

### 7.7 内嵌资源

- `fcc.jpg`：内嵌图片（无参数运行时显示）
- `firework_mp3.h`：烟花音效
- `insect_wing_data.h`：昆虫翅膀纹理
- 由 CMake 自动生成，**不要手动修改**

### 7.8 i18n 多语言

- 6 种官方语言（en_US/zh_CN/ja_JP/fr_FR/de_DE/es_ES）
- 翻译 JSON 外置（`res/i18n/*.json`）
- 支持用户自定义翻译（`language.json`）
- 代码中使用 `_()` 宏标记翻译键

---

## 8. 常见问题

### Q1: 如何添加新的配置项？

1. 在 `config.h` 的 `FccConfig` 结构体添加字段（含默认值）
2. 在 `settings_ui.cpp` 的 `configToJson()/jsonToConfig()` 添加序列化（190+ 字段全量桥）
3. 在 `settings_ui.cpp` 添加设置面板 UI 控件
4. 如需运行时热改（Env/debug-server），config.* 字段自动经 envbridge 桥接，无需单独注册

### Q2: 如何添加新的粒子类型？

1. 在 `particle_system.h` 添加类型枚举
2. 在 `particle_ui.cpp` 添加 UI 面板
3. 在 `particle_shaders.h` 添加 Compute Shader
4. 在 `particle_registry.cpp` 注册变体
5. 如需 Lua 控制，在 `particle/particle_registry.cpp` 的 particle RPC 域添加操作

### Q3: 如何添加新的插件？

1. 创建 C/C++ DLL，导出 `fcc_plugin_get_api()`
2. 实现 `FccPluginApi` 结构体
3. 在 `init()` 中接收 `FccHostApi` 回调表
4. 将 DLL 放入 `<exe>/plugins/` 目录
5. 参考 `src/plugins/fcc_plugin_api.h` 接口文档

### Q4: 如何调试渲染问题？

1. 启动 debug-server：`fcc.exe <图片> --debug-server --no-exit`
2. 截图：`curl http://127.0.0.1:8620/screenshot?fmt=png -o shot.png`
3. 查看 Env：`curl http://127.0.0.1:8620/env?prefix=viewer`
4. 执行 Lua：`curl -X POST http://127.0.0.1:8620/lua -d "return fcc.env_get('app.version')"`

### Q5: 如何调试性能问题？

1. 启用调试日志：`fcc.exe <图片> --debug`
2. 查看帧率：信息栏 FPS 显示
3. 使用 Windows Performance Analyzer 或 Visual Studio 分析器
4. 粒子系统性能：`curl http://127.0.0.1:8620/rpc/particle/world_info`

---

## 9. 参考文档

- `README.md`：项目介绍与用户协议
- `AGENTS.md`：开发规则（必读）
- `LICENSE`：用户协议
- `3rd/THIRD_PARTY_LICENSES.md`：第三方组件许可
- `docs/coordinates.md`：昆虫粒子系统坐标系全链路
- `docs/macos.md`：macOS 移植工作计划
- `skills/debug-server/SKILL.md`：debug-server 调试技能

---

## 10. 快速开始

### 10.1 克隆项目

```bash
git clone <repo-url> fcc
cd fcc
git submodule update --init --recursive
```

### 10.2 构建

```bat
:: 首次构建（自动初始化 submodule + 预构建第三方库）
build.bat

:: 或主分支构建安装
install.bat
```

### 10.3 运行

```bat
:: 开发树直接运行
build\Release\fcc.exe <图片或目录>

:: 或安装后运行
%LOCALAPPDATA%\fcc\fcc.exe <图片或目录>
```

### 10.4 调试

```bat
:: 启用 debug-server
build\Release\fcc.exe <图片> --debug-server --no-exit

:: 另开终端测试
curl http://127.0.0.1:8620/health
curl http://127.0.0.1:8620/screenshot?fmt=png -o shot.png
```

---

> **最后更新**：2026-09-12
> **维护者**：Feng（风吹吹）
