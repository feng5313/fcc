# fcc macOS 版工作计划

> 目标：将 fcc（Windows 为主的多媒体查看器/图片浏览器）完整移植到 macOS（Apple Silicon 优先，Intel 可选）。
> **渲染路线已确认：Vulkan（MoltenVK）**（风主 #7684）。
> 本文档基于对代码库 v1.28.99（commit 478a3924b）的全量分析。

---

## 1. 现状分析

### 1.1 代码资产盘点

| 模块 | 代码位置 | 可移植性 | 备注 |
|------|----------|----------|------|
| 核心解码 | `image_decoder / avif_codec / webp_player / gif_player / cursor_format / webm_codec / audio_codec` | ✅ 高 | stb/libwebp/libavif/AnimatedGIF/libwebm/opus/aom 全部跨平台 C/C++ |
| 多层格式 | `fcp_format.cpp (.fcc/.ora)` | ✅ 高 | zip_reader + libwebp 压缩，无平台依赖 |
| 渲染后端抽象 | `render_backend.h`（Backend 纯虚接口 40+ 方法） | ✅ 高 | 已完成后端无关抽象，是移植的核心切入点 |
| OpenGL 后端 | `render_backend_opengl.cpp` | ⚠️ 中 | 可编译，但 macOS GL 上限 4.1；仅可作渐进参考实现 |
| DX11 后端 | `render_backend_dx11.cpp / dx11_context.cpp / dx11_ripples.cpp` | ❌ | Windows 专有，需 Vulkan 等价实现 |
| 粒子系统 | `particle/particle_shaders.h`（**GLSL #version 430 compute**） | ❌ 需转写 | macOS GL 无 4.3 → **必须走 Vulkan compute（MoltenVK）**，GLSL→SPIR-V 几乎零改动 |
| GPU 软体物理 | `softbody_gpu_dx11.cpp`（HLSL CS，4 色图着色 PBD） | ❌ 需转写 | HLSL → GLSL 430 → SPIR-V（与 DX11 版逻辑 1:1 对应） |
| FBO 渲染管线 | `renderer.cpp` | ✅ 高 | GL 3.3 core，macOS 支持 |
| 输入/键鼠系统 | `input_handler / keybind_system / mouse_sampler / input_events` | ⚠️ 中 | GLFW 事件 + Win32 钩子混杂，需接 macOS 事件 |
| 照片编辑器 | `photo_editor/*`（9 文件） | ✅ 高 | 渲染走 Backend 抽象，自绘 UI |
| 插件宿主 | `plugin_host.cpp`（3882 行） | ⚠️ 中 | C ABI 良好；加载器 `LoadLibraryW` → 需加 `dlopen` 分支 |
| mpv 插件 | `fcc_mpv_plugin` | ⚠️ 中 | libmpv 官方支持 macOS；WIC/MF/WASAPI 需条件编译替换 |
| 系统集成 | `desktop_wallpaper / screenshot_tool / file_association / font_registry` | ❌ | Win32 API，需 macOS 等价（见 §2.4） |
| 平台层 | `platform_win32.{h,cpp}` | ❌ | ULW 分层窗口/DPI/argv/单实例/剪贴板/IME/驻留 |
| 安装/分发 | `installer/`（WiX + C++ EXE + fcc_cli） | ❌ | 需 .app bundle + DMG/notarization 方案 |
| i18n | `i18n.cpp`（6 语言） | ✅ 高 | 无平台依赖 |

**统计**：`src/**` 共约 174 个 .cpp/.h；其中直接包含 `windows.h` 的约 60 个文件（另有少量仅用 `_WIN32` 宏分支），是移植需要逐个处理的平台耦合面。

### 1.2 macOS 平台硬约束（决策依据）

| 约束 | 影响 |
|------|------|
| OpenGL 永久停留在 4.1（无 compute shader） | 粒子系统 GLSL 430 CS、GPU 软体物理在 GL 路线**完全不可行** → Vulkan/MoltenVK 是唯一能同时保留 GPU compute 特性的现代路线 |
| MoltenVK 支持 Vulkan 1.2 core（SPIR-V compute/graphics） | GLSL 430 → SPIR-V（glslang）后 compute/SSBO 全部可用 |
| Metal 不支持逐像素 alpha 的 layer-backed NSWindow 之外的旧式 ULW | 呈现方案需走 NSVisualEffectView 之外的自绘合成路线 |
| 无全局热键/全局鼠标钩子公开 API | 截屏热键需 CGEventTap（需辅助功能权限）或改快捷键方式 |
| 沙盒/公证（Hardened Runtime + notarization） | 分发必须签名公证；系统音频捕获（AirWave 的 WASAPI 等价）需 Core Audio Tap（macOS 14.4+ 的 CoreAudioTap，或 ScreenCaptureKit + 虚拟音频设备路线） |
| 文件关联无注册表 | LaunchServices（`LSRegisterURL`）+ Info.plist CFBundleDocumentTypes |

### 1.3 Vulkan/MoltenVK 路线结论（已确认 #7684）

- **新建 `render_backend_vulkan.cpp`**：实现 `render::Backend` 全部纯虚接口（纹理/网格/FBO/paintDabs/applyAdjustments/applyBlurPass/applyBeauty*/drawInvertCursor…），对应 DX11 后端能力 1:1。
- **新建 `src/vulkan_context.{h,cpp}`**：对应 `dx11_context`，负责 instance/device/queue/swapchain/同步。
- **粒子系统**：`particle_shaders.h` 的 GLSL 430 保持不变，构建期经 **glslangValidator/glslang → SPIR-V** 加载；运行时直接 `vkCmdDispatch`。参照现有 `gl_shader_cache` 机制做 SPIR-V 磁盘缓存。
- **GPU 软体**：`softbody_gpu_dx11.cpp` 的 HLSL CS 转写为 GLSL 430 → SPIR-V（与 DX11 版逻辑 1:1 对应），封装为 `softbody_gpu_vulkan.cpp`；`render::Backend::setDeformBuffer(void* srv,…)` 在 Vulkan 侧传 `VkBuffer`+`VkDescriptorSet`。
- **DX11↔GL 互操作（particle_dx_interop）**：Vulkan 路线下不再需要互操作，粒子直接在 Vulkan 内完成 compute+graphics，架构更干净。
- **Windows 后续统一红利**：Vulkan 后端成熟后可反哺 Windows（三后端并存：D3D11/Vulkan/OpenGL），也验证抽象层完备性。

### 1.4 已有的跨平台资产（好消息）

1. `main.cpp`（GLFW 入口）已有 `#else` 分支：非 Windows 走 `GLFW_TRANSPARENT_FRAMEBUFFER` 原生透明窗口——即**最初的跨平台脚手架已预留**。
2. CMake 已区分 `WIN32 / MSVC / MinGW` 分支，`if(WIN32)` 包裹了全部 Windows 专属源文件/链接库/RC 资源。
3. 3rd 全部子模块（glfw/imgui/json/freetype/AnimatedGIF/libwebp/libavif/libwebm/luajit/opus/aom）在 macOS 均有官方支持。
4. 插件 C ABI（`fcc_plugin_api.h` v5+）本身平台无关，只需把加载器补 `dlopen` 分支。
5. 配置/缓存/元数据（fcc.json、.fcc_cache、shader cache）全是纯文件，无注册表依赖（文件关联除外）。

---

## 2. 平台差异矩阵与对应方案

### 2.1 渲染与呈现

| 能力 | Windows 现状 | macOS 方案 |
|------|--------------|------------|
| 逐像素 Alpha 悬浮窗 | UpdateLayeredWindow / DirectComposition | NSWindow（`NSWindowStyleMaskBorderless` + 透明 `NSOpenGLContext`/Metal layer）→ Vulkan swapchain 经 MoltenVK 直接渲染到 CAMetalLayer |
| GPU compute（粒子/软体） | DX11 CS + 隐藏 GL 上下文 | MoltenVK compute queue（GLSL 430 → SPIR-V） |
| 双渲染后端抽象 | render_backend_opengl / render_backend_dx11 | **render_backend_vulkan（新）** |
| Shader 预编译缓存 | `--gen-shader-cache`（HLSL/DXBC） | `--gen-shader-cache` 离线 glslang→SPIR-V 编译缓存（构建期用 glslang 目标编译，运行时 vkCreateShaderModule 零编译） |
| FBO→backbuffer 合成 | GL FBO / DX11 RTV | VkRenderPass + dynamic rendering (VK_KHR_dynamic_rendering，MoltenVK 支持) |
| 高 DPI/Retina | Per-Monitor DPI (Win32) | NSWindow backingScaleFactor（GLFW `glfwGetWindowContentScale`），DPI 抽象函数已存在（platform 层补 macOS 实现即可） |

### 2.2 窗口/输入

| 能力 | Windows | macOS |
|------|---------|-------|
| 无边框悬浮/置顶 | WS_EX_LAYERED\|TOOLWINDOW | NSBorderlessWindow + `NSFloatingWindowLevel`；注意 nonactivating panel（`NSPanel` + `styleMask(.nonactivatingPanel)`）防止抢焦点 |
| 鼠标穿透交互区域 | HRGN hit-test (`updateWindowHitRegion`) | `NSWindow ignoresMouseEvents` 动态切换 + `contentView` 重写 `hitTest`（可返回 nil 实现穿透） |
| 全局热键（Ctrl+Alt+X 截屏） | RegisterHotKey | Carbon RegisterEventHotKey（仍可用）或 CGEventTap；需在设置中引导用户授权辅助功能 |
| IME | setupFccImeHandling（Win32 IMM32） | GLFW/NSWindow 输入法由系统处理；ImGui 侧用 imgui_impl_glfw macOS 分支 |
| 单实例+文件传参 | killExistingInstance + WM_COPYDATA | NSDistributedNotificationCenter 或文件锁 + `open file` AppleEvent（`application:openFiles:`） |
| UTF-8 argv | getUtf8Argv | macOS argv 天然 UTF-8（NOP） |
| 拖放文件 | Win32 drop | 基于 NSDraggingDestination（GLFW 的 drop 回调在 macOS 可用） |

### 2.3 音频

| 能力 | Windows | macOS |
|------|---------|-------|
| 烟花音效 | XAudio2（firework_sfx） | XAudio2→ **miniaudio** 或 AVAudioEngine/Core Audio（推荐 miniaudio：单头文件、解码走 mpv 插件已有链路，避免引入两套） |
| 系统音频捕获（AirWave 声浪） | WASAPI Loopback | **Core Audio Tap**（macOS 14.4+ `CoreAudioTap`/`CATap` 私有转公开）或 ScreenCaptureKit 音频流（13.0+，需屏幕录制权限）；降级：仅捕获自身播放音频 |
| 音乐 EQ/声道 | mpv 插件内 | libmpv macOS 原生支持，EQ 参数不变 |

### 2.4 系统集成

| 能力 | Windows | macOS |
|------|---------|-------|
| 桌面壁纸模式（进程受保护/注销恢复） | SetParent 到 Progman/WorkerW | NSWindow置于桌面层（`CGWindowLevelForKey(.desktopWindow)`-1 级）+ 常驻 agent；“进程受保护”无直接等价，用 LaunchAgent 保活 |
| 文件关联 | HKCU 注册表 | LaunchServices：Info.plist `CFBundleDocumentTypes` 声明 + `LSSetDefaultRoleHandlerForContentType`；提供设置页按钮触发 |
| 截屏工具 | GDI/DXGI | ScreenCaptureKit（13.0+，需屏幕录制权限）或 CGWindowListCreateImage（已弃用但可用） |
| 剪贴板文件 | CF_HDROP | NSPasteboard `writeObjects:`（NSURL），`copyFileToClipboard` 补 macOS 分支 |
| 字体 | font_registry（GDI 枚举） | CoreText 枚举 + 字体集；ImGui 加载 `/System/Library/Fonts/PingFang.ttc`（回退 Hiragino/系统字体），中文字形范围逻辑复用 |
| 崩溃转储 | backward-cpp + dbghelp | backward-cpp 原生支持 macOS（dsym）；或 Crashpad（后续） |
| 安装器 | WiX EXE | .app bundle + DMG（`create-dmg` 或 `hdiutil`）；或轻量 pkg。签名+公证（Developer ID） |
| 卸载器 | fcc_uninstaller.exe | 拖入废纸篓即可（可选残留清理脚本：`~/Library/Application Support/fcc`） |

### 2.5 第三方库构建

| 库 | macOS 获取方式 |
|----|----------------|
| glfw / imgui / json / freetype / AnimatedGIF / libwebp / libavif / libwebm / opus / aom | 子模块源码 + CMake 直接构建（全部支持 AppleClang；aom 注意 `-DCONFIG_PIC=1` 已有） |
| LuaJIT | macOS 官方支持（`make -C src` / CMakeLists.txt 均可）；Apple Silicon 需 LuaJIT ≥2.1（已支持 arm64） |
| libmpv | 官方预编译 macOS 包（mpv.io）或 Homebrew `brew install mpv`（提供 `libmpv.dylib` + header）；无 DLL 概念 → 链接 `.dylib` 或运行时 `dlopen` |
| MoltenVK | 官方预编译 tarball（MoltenVK on GitHub Releases）或 Swift Package Manager / Homebrew `brew install molten-vk`；引入方式：vcpkg / FetchContent 固定版本 + 子模块化 |
| glslang | 构建期依赖（GLSL→SPIR-V 离线编译）；Homebrew 或 CMake ExternalProject；产物只分发 SPIR-V |

---

## 3. 目标架构（macOS）

```
fcc.app
├─ Contents/
│  ├─ MacOS/fcc              ← 单可执行入口（main.cpp macOS 分支）
│  ├─ Frameworks/            ← MoltenVK (MoltenVK.dylib), libmpv.dylib, LuaJIT (静态进插件)
│  ├─ Plugins/               ← fcc_mpv_plugin.dylib / fcc_lua_plugin.dylib (…plugins/)
│  ├─ Resources/
│  │  ├─ Assets.car / fcc.icns / res 资源
│  │  ├─ lua/                ← explorer.lua lrc.lua
│  │  ├─ shaders/            ← 预编译 SPIR-V 缓存
│  │  └─ Info.plist          ← CFBundleDocumentTypes / LSMinimumSystemVersion 13.0
│  └─ _CodeSignature         ← Developer ID + notarization ticket
└─ （可选）embedded JRE 式 Python 运行时 → 沿用 python plugin 打包思路（Python.framework）
```

进程模型保持与 Windows 一致：主 exe + 插件 dylib + 独立截屏子进程（`--shot`）。

---

## 3.x 渲染架构决策记录（Vulkan 路线）

| 决策点 | 结论 | 理由 |
|--------|------|------|
| 图形 API | Vulkan 1.2（MoltenVK 落地到 Metal 3） | 风主确认；OpenGL 4.1 无 compute；Metal C API 可行但引入 ObjC 与 Windows 共码成本高 |
| Compute 路径 | 全部 GPU compute（粒子 + 软体 + 程序化纹理 Perlin/Worley）统一走 Vulkan | 单一 API 栈，杜绝 DX11↔GL 互操作的复杂性（Windows 的 particle_dx_interop 在 macOS 不复存在） |
| Shader 语言策略 | 源码保持 GLSL 430（粒子/软体/图像效果），构建期 glslang→SPIR-V，运行时零编译 | 1) 粒子 6591 行 GLSL 零转写；2) 软体 HLSL 一次性转 GLSL；3) SPIR-V 缓存机制与现有 shader_cache 对齐 |
| 与 Windows D3D11 关系 | 并行保留三后端（D3D11 / Vulkan / OpenGL），`FCC_USE_VULKAN` CMake option | Vulkan 后端反哺 Windows，最终可收敛为双后端（D3D11 传统 + Vulkan 现代） |
| MoltenVK 引入 | git submodule + 预编译 dylib 落库（或 CMake ExternalProject 拉取固定 Release） | 与项目"submodule 优先、避免 FetchContent 联网"策略一致 |
| 兼容层 | 无（纯 Vulkan），不引 GLFW-Vulkan 之外的封装 | 保持与 dx11_context 同级的薄层自研（vulkan_context），架构对齐 |

---

## 4. 分阶段工作计划

> 原则：每阶段结束必须达到"可构建、可运行、可演示"状态；先纵切核心体验（看图+物理+粒子），再补全生态（插件/系统集成/分发）。
> 工作量估算单位：人日（pd）。总量约 68~83 pd。

### M0：交叉分析与地基（~5 pd）

| # | 任务 | 产出 | 验收 |
|---|------|------|------|
| 0.1 | 建立 `feature/macos` 分支与 `docs/macos.md`（本文档）评审 | 分支+文档 | 风主评审通过 |
| 0.2 | CMake 平台矩阵重构：`APPLE` 分支顶层结构（compiler flags、`-framework` 链接、bundle 化） | CMakeLists.txt 可在 macOS configure | `cmake -S . -B build-mac` 无 FATAL |
| 0.3 | 三级平台宏约定：`FCC_PLATFORM_WIN/MAC/LINUX` + 现有 `_WIN32` 分支审计 | platform.h | 全库 grep `_WIN32` 输出清单归档 |
| 0.4 | CI：GitHub Actions `macos-14`（arm64）runner 最小构建矩阵 | .github/workflows/macos.yml | 空壳构建绿灯（允许功能缺省） |

### M1：核心可编译（Vulkan 后端骨架）（~12 pd）

| # | 任务 | 产出 | 验收 |
|---|------|------|------|
| 1.1 | `src/vulkan_context.{h,cpp}`：instance/device/queue/swapchain/sync（对齐 dx11_context 职责） | 300~500 行新代码 | vkcube 式清屏 demo 窗口 |
| 1.2 | `render_backend_vulkan.cpp`：Backend 接口逐方法实现（纹理/网格/renderMesh/begin-endFrame/clear） | 接口 100% 编译通过 | 显示 fcc.jpg 内嵌图（无特效） |
| 1.3 | 构建：MoltenVK/glslang 子模块或 ExternalProject + `FCC_USE_VULKAN` option | CMake 无 WARN | macOS 构建产物能加载 MoltenVK |
| 1.4 | main.cpp macOS 入口：`GLFW_TRANSPARENT_FRAMEBUFFER` 路径激活 + borderless+floating NSWindow 验证 | 窗口出现且透明 | 桌面可见悬浮图片 |
| 1.5 | 字体：PingFang.ttc 加载 + 中文 GlyphRanges（复用现有逻辑，路径表按平台） | 中文 UI | 菜单中文正常渲染 |

### M2：完整图像管线（~10 pd）

| # | 任务 | 产出 | 验收 |
|---|------|------|------|
| 2.1 | render 后端补齐：paintDabs/readbackTexture/applyAdjustments/applyBlurPass/applyBeautySmooth/applyBeautyAdjust/copyTexture（GLSL 430 移植或新写） | 编辑器 GPU 功能全 | 照片编辑器可打开、画笔可画 |
| 2.2 | drawInvertCursor + 混合模式（EraseMultiply）+ 棋盘格背景 shader | 反色光标 | 编辑器反相光标可见 |
| 2.3 | 解码链全量：stb/webp/avif(aom)/gif/webm/opus 编译通过并跑通 `--test-all` | 自测绿灯 | `./fcc --test-all` PASS |
| 2.4 | FBO 合成与纹理缓存（texture_cache/preloader 预加载 20 张） | 大图流畅 | 4K 图缩放/平移 60fps |
| 2.5 | 保存链路 image_save（无 WIC 分支） | Ctrl+S | PNG/JPG/WebP/AVIF 落盘正确 |

### M3：物理与粒子（Vulkan compute 落地）（~14 pd）

| # | 任务 | 产出 | 验收 |
|---|------|------|------|
| 3.1 | SPIR-V 构建管线：glslang 离线编译 `particle_shaders.h` 全部 12 个 shader（约 6922 行） → `shaders/*.spv` + 运行时加载 + 磁盘缓存（对齐 gl_shader_cache） | build 脚本 + 加载器 | SPIR-V 生成并加载成功 |
| 3.2 | `particle_system_vulkan.cpp`（对应 particle_system_opengl.cpp）：descriptor set/buffer 管线、dispatch、draw | 粒子上屏 | 星尘/烟花/昆虫可见 |
| 3.3 | 程序化纹理（procedural_textures1~5）compute 移植（Perlin/Worley 已删除 per #7658） | 贴图生成 | 昆虫翅膀纹理正确 |
| 3.3b | softbody GPU：HLSL CS→GLSL 430→SPIR-V 转写 + `softbody_gpu_vulkan.cpp` | 布料可交互 | 戳刺/拖拽/右键冲量全可用 |
| 3.4 | setDeformBuffer(VkBuffer SRV 等价) + VS 读取变形缓冲渲染 | 网格跟随变形 | 布料波动可见 |
| 3.5 | CPU 软体回退（softbody.cpp 已跨平台）作为 macOS 初期保底 | 开关 `--cpu` | 无 GPU 时可降级 |

### M4：平台层与系统集成（~12 pd）

| # | 任务 | 产出 | 验收 |
|---|------|------|------|
| 4.1 | `platform_macos.mm`：DPI(backingScaleFactor)/argv/单实例(NSDistributedNotificationCenter)/剪贴板(NSPasteboard)/驻留模式 | 对齐 platform_win32.h 接口 | 接口对齐编译 |
| 4.2 | 窗口行为：nonactivating panel、hit-test 穿透、任务栏 Dock 图标隐藏（LSUIElement） | 交互手感与 Win 一致 | 鼠标穿透/不抢焦点 |
| 4.3 | 截屏：ScreenCaptureKit 子进程（`--shot`）+ 权限引导 UI | 截屏可用 | 热键→文件落盘 |
| 4.4 | 全局热键：Carbon RegisterEventHotKey 或 CGEventTap（权限引导） | Ctrl+Alt+X 等价物 | 热键触发 |
| 4.5 | 文件关联：Info.plist CFBundleDocumentTypes + 设置页"设为默认"按钮（LaunchServices API） | 双击图片可用 | 打开方式列表出现 fcc |
| 4.6 | 音效：miniaudio 替换 XAudio2（firework_sfx 平台抽象） | 烟花有声 | 播放 mp3 内嵌音效 |
| 4.7 | 崩溃报告：backward-cpp macOS 路径（dsym 符号化脚本） | 崩溃日志 | 强杀产生可读栈 |

### M5：插件系统（~10 pd）

| # | 任务 | 产出 | 验收 |
|---|------|------|------|
| 5.1 | plugin_host 加载器：`#ifdef __APPLE__` dlopen/dlsym 分支（对齐 LoadLibraryW 语义与错误码映射） | dylib 加载 | 加载 fcc_mpv_plugin 成功 |
| 5.2 | mpv 插件 macOS 移植：libmpv.dylib 获取（Homebrew/官方）、WIC 贴图→宿主 API、音频走 Core Audio（libmpv 内建） | 视频/音乐播放 | mp4 播放+字幕+EQ |
| 5.3 | AirWave：CoreAudioTap / ScreenCaptureKit 音频捕获 → 现有频谱→物理桥接 | 声浪驱动布料 | 播放音乐布料律动 |
| 5.4 | Lua 插件：LuaJIT arm64 构建 + explorer/lrc 脚本适配（路径分隔符/HTTP：WinINet→URLSession 或 libcurl） | 脚本可用 | explorer.lua 浏览正常 |
| 5.5 | Python 插件（可选后置）：Python.framework embed（python.org 官方 installer 或 python-build-standalone） | 可选构建 | fcc python 命令可用 |
| 5.6 | 插件 CMake：plugin_cmake.cmake 增加 APPLE 分支（MODULE library、@rpath install name） | 构建产物正确 | otool -L 无绝对路径 |

### M6：打包、签名、分发（~8 pd）

| # | 任务 | 产出 | 验收 |
|---|------|------|------|
| 6.1 | .app bundle 组装（CMake install + BundleUtilities 修正 @rpath） | fcc.app | 双击运行 |
| 6.2 | fcc.icns 生成（res/images.png → iconutil）+ Info.plist 全量（DocumentTypes/LSUIElement/NSHighResolutionCapable） | 图标与关联声明 | Finder 图标正确 |
| 6.3 | DMG：create-dmg 脚本（Applications 快捷方式+背景图） | fcc-{ver}-arm64.dmg | 拖入安装可用 |
| 6.4 | 签名公证：Developer ID 签名 + Hardened Runtime（libmpv/MoltenVK 嵌入例外豁免）+ notarytool 公证 + Staple | 公证通过 | Gatekeeper 直接打开 |
| 6.5 | Homebrew cask / 官网下载页 | 分发渠道 | 用户可下载 |

### M7：打磨与长期维护（~7 pd，持续）

| # | 任务 | 产出 | 验收 |
|---|------|------|------|
| 7.1 | 性能：Instruments（Metal System Trace）分析粒子/软体 dispatch 开销；Retina 全分辨率渲染帧率 | 报告+优化 | M 系列芯片 60fps 满帧 |
| 7.2 | 体验细节：触摸板双指缩放/平移（GLFW 在 macOS 的事件）、自然滚动方向、菜单栏图标（可选） | 手感对齐 | 与 Win 手感一致 |
| 7.3 | i18n：zh/en/ja/fr/de/es 全语言回归 + macOS 特有文案（权限引导） | 翻译表 | 六语言 UI 完整 |
| 7.4 | CI 矩阵：macOS arm64+x86_64、Win 三配置、（可选 Linux）统一工作流 | CI 全绿 | PR 自动构建 DMG artifact |
| 7.5 | 文档：README macOS 章节、BUILDING-macos.md、快捷键差异表 | 文档 | 风主验收 |
| 7.6 | 回归测试：--auto-test/--test-all 在 macOS 全绿 + 自动化截屏对比（可选 perceptual diff） | 测试报告 | 每日构建跑通 |

### 依赖关系图

```
M0 ──→ M1 ──→ M2 ──→ M3 ──→ M5(插件依赖渲染/输入) ──→ M6 ──→ M7
        │                    ↑
        └──→ M4(平台层，与 M2/M3 并行) ─┘
```

---

## 5. 里程碑与时间线（单序列估算，1 人）

| 里程碑 | 内容 | 估时 | 累计 |
|--------|------|------|------|
| **MS1 可见** | M0+M1：macOS 上透明窗口+Vulkan 显示一张图 | 17 pd | 17 pd |
| **MS2 可用** | +M2+M4：完整看图+编辑器+系统集成 | 22 pd | 39 pd |
| **MS3 完整体验** | +M3+M5：粒子/软体/声浪/视频音乐插件 | 24 pd | 63 pd |
| **MS4 可分发** | +M6：DMG+公证+官网 | 8 pd | 71 pd |
| **MS5 可维护** | +M7：CI/性能/i18n/文档 | 7 pd | 78 pd（约 4 个月） |

> 若 2 人并行（渲染/物理一人 + 平台/插件一人），MS3 可压缩到 ~6 周。

---

## 6. 风险与对策

| 风险 | 等级 | 对策 |
|------|------|------|
| MoltenVK 与 Vulkan 扩展差异（如 timeline semaphore、部分 storage image 格式） | 中 | M1.1 早期锁定扩展子集（instance/device extension 列表白名单化）；CI 加 vkcube 冒烟 |
| GLSL 430→SPIR-V 语义差异（原子操作、共享内存同步 barrier 细节） | 中 | M3.1 先跑 compute 单元测试（Buffer<->Image roundtrip），逐 shader 验证 |
| HLSL 软体 CS 转写出错（4 色图着色 PBD 收敛性对 barrier 顺序敏感） | 高 | 与 DX11 版并排运行数值对比（同参数同初始状态，位移误差 < 1e-4）；保留 CPU 回退 |
| ScreenCaptureKit/CoreAudioTap 权限门槛（用户不授权则截屏/声浪不可用） | 中 | 设置页权限状态检测+一键跳转系统偏好；功能可关闭降级 |
| 系统音频捕获 API 变动（CATap 历史 API 反复） | 高 | 抽象 `SystemAudioCapture` 接口多后端实现（ScreenCaptureKit 优先，CATap 备用，自身播放捕获兜底） |
| LuaJIT arm64 兼容细节（2.1 分支已支持但需最新 commit） | 低 | 固定 submodule 到最新 2.1；CI 覆盖 |
| 公证/签名流程卡壳（无 Apple 开发者账号或证书问题） | 中 | M6 前期准备账号（$99/年）；无账号阶段可发 ad-hoc 签名+用户手动放行说明 |
| mpv 插件 dylib 的 rpath/依赖地狱 | 中 | otool 依赖审计脚本进 CI；bundle 内自带全部 dylib |
| 单实例/文件传参在 macOS 沙盒外多开行为差异 | 低 | 用 NSDistributedNotificationCenter 而非文件锁，双保险 |
| 工作量超预期（74+ pd） | 中 | 严格按里程碑交付；MS2 即可发 beta 收集反馈；粒子/软体（M3）后置不阻塞主线 |

---

## 7. 立即可做的第一步（Next Actions）

1. `git checkout -b feature/macos-vulkan`（基于当前 fix 分支 478a3924b）
2. CMakeLists.txt 增加 `APPLE` 顶层分支（0.2），跑通 macOS configure
3. 引入 MoltenVK submodule + `vulkan_context.cpp` 骨架（1.1）——这是整条路线的技术验证点（spike），建议 3 天内出清屏窗口
4. 同步开 GitHub Actions macos-14 空矩阵（0.4）

---

*文档生成：事务 #1613 · 2026-08-21 · 基于 v1.28.99 代码库全量分析*
