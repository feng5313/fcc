# fcc 跨平台兼容性审查报告

> 审查基线：0.35.x（2026-12-11，事务#3299）。审查范围：`src/`（全量结构与平台热点）、
> `res/shaders/`（244 个 HLSL）、`CMakeLists.txt` / `build.bat` / `3rd/` / `.github/workflows/`。
> 关联文档：`docs/wine-linux.md`（Wine/Linux 兼容，#2545 已落地）、`docs/data-compatibility-refine.md`
> （数据格式兼容）、`res/shaders/README.md`（shader 树架构）。

---

## 1. 执行摘要

| 维度 | 结论 |
|------|------|
| 当前平台 | **Windows x64 唯一平台**（MSVC + DX11 + DComp/UPLW 呈现，GL 链已清除 #2914序6） |
| 可移植资产 | **架构地基良好**：`render::Backend` 40+ 纯虚渲染抽象（唯一实现 DX11）、C ABI 插件宿主、数据格式迁移层 `compat`、资源/i18n/Lua 热脚本、绝大多数第三方库为跨平台源码 |
| 最大耦合面 | ① **呈现/窗口**（DComp 合成交换链、UpdateLayeredWindow、分层窗口、SetWindowRgn 命中区域、壁纸 WorkerW）② **244 个 HLSL**（运行期 D3DCompile，CS 5.0/结构化缓冲/BCn）③ 136 个文件直接 `#include <windows.h>` |
| 已有兼容成果 | Wine 兼容全链落地（#2545：UPLW 降级、unix 路径、mpv 短路、warpboot 跳过、Linux 包装脚本）；`mmap_file.h` 双平台实现；DX11 侧渲染调用已收敛到 `render_backend_dx11.cpp` 一处 |
| 移植排序建议 | **Linux 原生 → macOS → Android → iOS**（按工作量/生态依赖/收益递增排序，理由见 §8） |
| 核心前置工程 | **平台抽象层（PAL）+ 第二渲染后端（Vulkan 或 Metal）+ 着色器跨平台编译管线（DXC HLSL→SPIR-V）**——三者是所有四平台移植的共同地基 |
| 风险最高项 | LuaJIT 在 iOS 无 JIT（解释器模式性能降级）；移动端 GPU 对 CS 5.0 特性子集的支持差异；mpv 在 iOS 上的构建与审核约束 |

---

## 2. 现状总览：平台绑定面盘点

### 2.1 语言、编译器与构建系统

| 项 | 现状 | 可移植性影响 |
|----|------|-------------|
| 语言标准 | C++17（`CMAKE_CXX_STANDARD 17`） | ✅ 无阻碍 |
| 编译器 | MSVC 专属（`build.bat` 调 `vcvarsall.bat x64`；`/utf-8 /W3 /bigobj /Zc:__cplusplus /MP /EHa`） | ⚠️ `/EHa`（异步 SEH 异常）与 `crash_report.cpp` 的向量异常链耦合；GCC/Clang 无 `/EHa` 等价物，崩溃捕获层需按平台重做（§7.6） |
| PCH | `fcc_pch.h` 预含 `windows.h/d3d11.h/dxgi.h/wrl` | ⚠️ 所有 TU 隐式依赖 Win32 头，移植期需把 PCH 拆为"通用层/平台层"两份 |
| 构建入口 | `build.bat` / `install.bat`（禁止直接 cmake） | ⚠️ 仅 Windows 批处理；跨平台需补 CMake preset / shell 脚本层 |
| 版本注入 | `fcc_version_gen.cpp.in` + rc 资源（VS_VERSION_INFO） | rc 是 Windows 专属，各平台需替换为 Info.plist / APK versionCode 等 |
| CI | 仅 `windows-latest`（MSVC/DX11/WARP 软渲 + ctest + 启动冒烟） | ⚠️ 未来每新增平台需补对应 runner 的编译/测试 job |
| 第三方预构建 | libaom 预构建缓存（nasm/yasm 汇编 + perl RTCD，SHA256 锁版）、LuaJIT `lua51.lib`、mpv 经 `fetch_libmpv.bat` 下载 `libmpv-2.dll` | ⚠️ 预构建链路全部是 Windows 产物；非 x86 平台（ARM）汇编源与下载二进制均需重建 |

### 2.2 渲染层（最大的耦合面）

**现状架构**：

- 抽象：`src/render_backend.h`（688 行，40+ 纯虚：纹理/网格/CS/RT/FBO/呈现等），注释明确预留
  "GLES 3.0 / Vulkan（将来）"。**唯一实现 `render_backend_dx11.cpp`（259KB）**。
- 设备与呈现：`src/dx11_context.cpp`（372KB）——D3D11 设备 + 交换链三分叉呈现：
  1. **DComp 合成交换链**（`CreateSwapChainForComposition` + DCompositionDevice/Target/Visual，
     PREMULTIPLIED alpha、FLIP_DISCARD、waitable object）——真 GPU 默认；
  2. **HWND blt 交换链**（VM/软渲/FL<11 降级）；
  3. **UPLW**（GPU 回读 + `UpdateLayeredWindow` 逐像素 alpha）——WARP/Intel/wine 默认（#2545）。
- 先行呈现：`warp_boot.cpp`（WARP 软渲首图 0.2s 先行，DComp visual 原子切换接管）。
- 呈现窗口：分层窗口（`WS_EX_LAYERED`/`WS_EX_NOREDIRECTIONBITMAP`）、`SetWindowRgn` 精确命中
  区域、FS 全屏粒子穿透 overlay 窗口——全部是 Windows 窗口合成器语义。
- 运行期着色器：`shader_manager.cpp`（91KB）——`D3DCompile` 编译 HLSL，150ms 轮询热重载、
  后台分帧 adopt、内容寻址缓存（FNV-1a）、last-good 快照（LKG）。**着色器编译器本身是平台耦合**。

**着色器资产**：`res/shaders/hlsl/` 共 **244 个 .hlsl**，分 12 域（backend/render/ripples/
softbody/ornament/sway/ocean/common/scene/sky/particle+type/physics/inject）。特性面：
SM 5.0 Compute（16 类粒子物理、海洋 FFT、涟漪高度场、软体布料 PBD）、StructuredBuffer/
AppendConsumeBuffer、UAV 计数、BCn 编码 CS、`#include` 文本展开 + Lua 注入体系
（`@LUA_INJECT`）。**全部为 HLSL，未做任何后端无关化**。

**评价**：渲染调用点已相对收敛（`render::Backend` + 各 `dx11_*.cpp` 特效文件），抽象层
接口语义（纹理句柄 uint32、F16 合成 RT、R32F 覆盖 RT、worker 线程上传等）都是 Vulkan/Metal
可表达的概念；但特效实现文件（dx11_sway/dx11_ocean/dx11_ripples/dx11_sky/softbody_gpu_dx11/
contour_fit_gpu/particle/*，合计约 1.5MB C++）直接持有 `ID3D11*` 裸指针，**属于"DX11 细节
泄漏到功能层"**，是第二后端的最大工作量来源。

### 2.3 平台层（Win32 直依赖热点）

`src/platform_win32.{h,cpp}`（100KB）：分层窗口创建/UPLW 呈现、Per-Monitor DPI、启动前台
策略、单实例互斥（命名 Mutex）、GPU 初始化串行锁、IME（`ImmAssociateContextEx` +
`WM_IME_COMPOSITION` 直编）、剪贴板（CF_HDROP/CF_UNICODETEXT）、会话音量（WASAPI）、
FS overlay 窗口。已有 `#ifndef _WIN32` 的 DPI stub —— 说明代码已具备条件编译意识。

全仓 **136 个 .h/.cpp 直接 `#include <windows.h>`**（含 PCH 传递，实际触碰 Win32 符号的
文件远多于 136）。功能域热点：

| 功能域 | 代表文件 | Win32 依赖核心 API |
|--------|---------|-------------------|
| 窗口/呈现 | platform_win32、dx11_context、main_dx11(483KB) | HWND/WS_EX_*/DComp/UPLW/DwmFlush |
| 桌面壁纸 | desktop_wallpaper.cpp(54KB) | Progman+WorkerW+SetParent、SPI_SETDESKWALLPAPER |
| 文件关联 | file_association.cpp(98KB) | 注册表 Assoc、IQueryAssociations |
| Shell 扩展 | shellext/fcc_thumb_ext.cpp | COM IThumbnailProvider（FccThumb.dll） |
| 截屏 | screenshot_tool.cpp(125KB) | GDI BitBlt、PrintWindow(PW_RENDERFULLCONTENT) |
| 录制/硬编 | capture_recorder.cpp(42KB)、avif_hw_mf.cpp(109KB) | MF SinkWriter、NVENC/QSV/AMF 经 MFT 枚举 |
| 安装/更新 | self_installer(87KB+gui 187KB)、installer_stub、updater(69KB)、fcc_uninstaller(39KB)、setup_zip | 服务/注册表/快捷方式/.lnk、WinHTTP |
| 崩溃报告 | crash_report.cpp(98KB) | dbghelp MiniDumpWriteDump、SEH 向量异常 |
| 诊断服务 | debug_server.cpp(133KB) | WinSock（WSAStartup/socket/accept）、防火墙语义 |
| 网络 | net/net_http.cpp | WinHTTP（GET/POST/SSE 流式/IP 直连绕 DNS/代理探测） |
| 音频播放 | sfx_file.cpp(39KB) | waveOut（winmm） |
| 音频捕获 | system_audio_capture.cpp(17KB) | WASAPI loopback |
| 文件 I/O | 21 个文件直接 CreateFileW 族 | Win32 文件句柄语义（FILE_SHARE_* 等） |
| 文本编码 | text_encoding.cpp | MultiByteToWideChar/代码页（GBK/CP1252 探测） |
| 字体枚举 | font_registry.cpp | GDI EnumFontFamiliesExW + 硬编码 `C:\Windows\Fonts\simsun.ttc` |
| 图像解码 | image_decoder.cpp(262KB) | WIC（ICO/TIFF/HEIF 系统编解码器、JPEG DCT 级缩放 IWICBitmapSourceTransform） |
| SIMD | dx11_context.cpp、softbody.cpp | x86 intrinsics（`__m128i` 等仅 2 文件） |
| 驱动/超分 | cuda_device.cpp、plugins/dlss | CUDA/DLSS（NVIDIA Windows 专属） |
| UI 自动化 | ui_automation.cpp | UI Automation（测试用） |

### 2.4 插件与媒体

- **插件宿主**（`plugins/plugin_host.cpp` 233KB，C ABI v37）：`LoadLibrary/GetProcAddress`
  加载 `<exe>/plugins/*.dll`。抽象本身（回调表 + 生命周期）跨平台等价于 `dlopen/dlsym`，
  **ABI 约定（`FccHostApi` 190+ 指针表）可原样移植**。
- **视频**：`libmpv-2.dll`（117MB，`fetch_libmpv.bat` 下载；3rd/mpv 为 fork 仓库）。
  GL interop（`wglDXOpenDeviceNV`）在 wine 已短路，三级回退（interop→lite-GL→SW）设计
  本身跨平台友好。**libmpv 官方支持 Linux/macOS/Android/iOS 构建**。
- **Lua**：LuaJIT 静态链接（`lua51.lib`）。LuaJIT 平台支持面：x86/x64 全平台、ARM64
  在 macOS/Linux/Android 可用；**iOS 因禁 JIT 只能解释器模式**（性能降级 2–5×）。
- **音频播放（音乐/背景乐）**：mpv 内部输出；音效走 waveOut；捕获走 WASAPI loopback。

### 2.5 数据与资源（已平台无关 ✅）

- `compat.{h,cpp}`：fcc.json / .fcc.json / FCP 容器 / Lua API 四条版本迁移链——纯 JSON
  逻辑，零平台依赖。
- 资源系统：开发直读 `res/`，安装形态 `fpk/res.fpk`（虚拟路径 `res/...`）+ 热重载——
  路径约定与 VFS 设计平台无关。
- i18n：`res/i18n/*.json` 六语言 + `_()` 宏，平台无关。
- 持久化：全局 `<exe>/fcc.json`、sidecar `{目录}/.fcc_cache/`——语义平台无关（仅路径
  分隔符等细节）。
- Lua 运行期脚本 `lua/`：经 `fcc-api: >=N` 版本声明（compat 层管理），平台无关。

---

## 3. 兼容性分级清单

**A 级（已良好隔离，可直接复用）**

| 项 | 证据 |
|----|------|
| 渲染抽象接口 | `render_backend.h` 40+ 纯虚，DX11 实现集中单文件 |
| 数据版本迁移 | `compat` 迁移链 + 单测 |
| 资源/i18n/Lua/fpk | 平台无关设计 |
| mmap 文件 | `mmap_file.h` 已有 `#ifdef _WIN32 / #else POSIX` 双实现 |
| 第三方库（源码型） | imgui、nlohmann/json、clipper2、libwebp、libavif、LibRaw、psd_sdk、ufbx、fastgltf、argon2、freetype、miniz、stb 系列、nanosvg、AnimatedGIF、libwebm、opus、backward-cpp（全平台栈回溯） |
| 插件 C ABI | 回调表设计可经 dlopen 移植 |
| 视频回退链 | mpv interop→lite-GL→SW 三级回退（wine 实战验证） |

**B 级（部分隔离，需中等改造）**

| 项 | 现状 | 缺口 |
|----|------|------|
| 平台窗口/DPI/IME | 集中 `platform_win32`，有非 Win stub 先例 | 需抽象出 `platform_window.h` 接口 + 各平台实现 |
| 文件 I/O | `cache_paths`/`shader_manager`/`fpk` 等直调 CreateFileW 族（21 文件） | 需 PAL `fs` 模块（std::filesystem 已可用但 UTF-8 路径语义需封装） |
| 崩溃捕获 | dbghelp+SEH | 换 crashpad/breakpad（跨平台）或 backward-cpp 收口 |
| debug_server | WinSock 直用 | Berkeley socket 语义基本一致，小改 |
| 音频 | waveOut + WASAPI 两套 | 统一到跨平台输出层（miniaudio/SDL audio/PipeWire） |
| 字体 | GDI 枚举 + 硬编码 simsun 路径；FreeType 渲染已跨平台 | 枚举层按平台实现（fontconfig/CoreText/Android fonts） |
| 文本编码 | Win32 代码页转换 | 移植 GBK/CP1252 转换表或引入 ICU 子集 |
| SIMD | 仅 2 文件 x86 intrinsics | 加 NEON 等价实现或标量回退 |

**C 级（强耦合，移植需重设计或明确降级）**

| 项 | 说明 |
|----|------|
| DComp/UPLW/分层窗口/命中区域/WARP 先行呈现 | Windows 窗口合成器专属；其它平台需用对应语义重表达（Linux ARGB 窗口/wayland subsurface；macOS CAMetalLayer+NSVisualEffectView；移动端全屏 Surface） |
| 244 HLSL + D3DCompile | 需 DXC→SPIR-V（Vulkan）或 →MSL（Metal）编译管线 + 特性差异适配（§4） |
| 壁纸模式（WorkerW reparent） | Windows 概念；Linux 无统一协议（等离子/GNOME 扩展或放弃）；macOS 无；移动端用动态壁纸类形态重新定义 |
| 文件关联/Shell 缩略图/安装器/自更新 | Windows 专属分发形态；各平台换等价物（.desktop+xdg-mime / QuickLook 插件 / APK·IPA / 应用商店+sparkle 类更新器） |
| WIC 解码路径 | JPEG DCT 缩放与 ICO/TIFF/HEIF 依赖系统编解码器；其它平台：JPEG/PNG/WebP/TIFF 已有自备解码器（stb/libwebp/LibRaw），TIFF/HEIF 需补 libtiff/libheif 或走平台编解码（ImageIO/MediaCodec） |
| AVIF/AV1 硬编解（MF/NVENC/QSV/AMF） | 已有 libaom 软解回退 ✅；硬件路径按平台桥接（VideoToolbox/MediaCodec/VAAPI）或先只保留软编解 |
| DLSS/CUDA 超分插件 | NVIDIA Windows 专属；移植版直接禁用该插件（插件机制天然可裁剪） |
| WASAPI 会话音量/系统音频捕获 | 平台概念不同：Linux 用 PulseAudio/PipeWire；macOS 用 CoreAudio；移动端通常禁止系统音频捕获（airwave 特性降级） |
---

## 4. 着色器跨平台方案（244 HLSL）

**现状**：运行期 `D3DCompile`（HLSL→DXBC），热重载/缓存/LKG 机制成熟。

**跨平台编译管线选型**：

| 方案 | 路径 | 评价 |
|------|------|------|
| **推荐：DXC（微软官方跨平台编译器）** | HLSL → SPIR-V（Vulkan：Linux/Android/Windows）；HLSL → MSL（Metal：macOS/iOS，经 DXC 的 MSL 后端或 MoltenVK 转译） | DXC 原生支持 Win/Linux/macOS，与 D3DCompile 同源语法，**244 个 HLSL 零改写**；`shader_manager` 的缓存键/热重载/LKG 机制可原样保留（换编译器即可） |
| glslang | HLSL→GLSL→SPIR-V | 多一跳，语义损耗风险（glslang 的 HLSL 前端成熟度低于 DXC） |
| 手写 GLSL/MSL 双份 | 244×2 维护 | 维护成本最高，不推荐 |

**特性差异风险**：CS 5.0（粒子物理/海洋 FFT/涟漪/软体）在 Vulkan/Metal 下需确认
StructuredBuffer、Append/ConsumeBuffer、UAV 计数、字节地址寻址等特性映射；移动端 GPU
（GLES/Vulkan Android、Metal iOS）对大线程组/共享内存的限制需实测。`decl_structs.hlsl`
布局探针机制（CPU static_assert 双侧锁定）在跨后端下同样适用。

---

## 5. 第三方依赖可移植性矩阵

| 库 | 用途 | 跨平台性 | 备注 |
|----|------|---------|------|
| imgui / nlohmann json / argparse / backward-cpp / nanosvg / stb 系列 | UI/JSON/CLI/回溯/SVG/图像 | ✅ 全平台 | header-only 或纯 C/C++ |
| freetype | 字体渲染 | ✅ 全平台 | FTL/GPL 双许可，FTL 可商用静态链接 |
| libwebp / libavif(+libaom) / LibRaw / psd_sdk / ufbx / fastgltf / clipper2 / argon2 / miniz / opus / AnimatedGIF / libwebm | 编解码/模型/几何/加密 | ✅ 全平台源码 | aom 需汇编器（nasm/yasm→ARM 用 clang 汇编或 C 回退）；opus 纯 C |
| LuaJIT | Lua 脚本 | ⚠️ iOS 无 JIT（解释器模式）；ARM64 macOS/Linux/Android 可用 | iOS 备选：Lua 5.4（但需迁移 API） |
| libmpv | 视频播放 | ✅ 官方支持 Linux/macOS/Android/iOS 构建 | fork 仓库需为各平台出包；Windows DLL 已打包 |
| glfw（submodule 在仓） | （GL 链已删，可复用为窗口层） | ✅ Win32/Cocoa/X11/Wayland | 移动端由 App 外壳桥接 |
| WIC / MF / dbghelp / WinHTTP / WASAPI / waveOut / GDI | 系统服务 | ❌ Windows 专属 | §7 各平台替换方案 |
| DLSS/CUDA 插件 | NVIDIA 超分 | ❌ Windows x64 专属 | 移植版禁用插件即可（插件机制天然可裁剪） |

---

## 6. 通用改进计划（四平台共同地基，不分平台先行）

| # | 事项 | 内容 | 优先级 |
|---|------|------|--------|
| G1 | **PAL 平台抽象层** | `src/pal/`：fs（UTF-8 路径/文件句柄）、thread/mutex/semaphore、dynlib（LoadLibrary/dlopen）、clipboard、dialog、path、time | P0 |
| G2 | **呈现抽象** | `render_backend.h` 扩展呈现语义（swapchain 类型/alpha 模式/命中区域），把 DComp/UPLW/blt 三分叉收敛为后端内实现细节 | P0 |
| G3 | **着色器编译管线** | shader_manager 支持 DXC（HLSL→SPIR-V/MSL）+ 缓存键含目标后端；保留热重载/LKG | P0 |
| G4 | **网络抽象** | net_http WinHTTP → libcurl（或 WinHTTP 保留 Windows、curl 其它平台，接口不变） | P1 |
| G5 | **音频抽象** | waveOut/WASAPI → miniaudio（或 SDL audio）统一输出+捕获接口 | P1 |
| G6 | **字体枚举抽象** | GDI EnumFontFamiliesExW → 平台实现（fontconfig/CoreText/Android）；FreeType 渲染不变；默认字体按平台探测 | P1 |
| G7 | **崩溃报告抽象** | dbghelp+SEH → crashpad/breakpad（或 backward-cpp 收口）；`/EHa` 依赖面收敛 | P1 |
| G8 | **文本编码** | Win32 代码页转换 → 自实现 GBK/CP1252 表或 ICU 子集 | P2 |
| G9 | **构建系统** | CMake preset + 各平台脚本（替代 build.bat/install.bat 的 Windows 专属部分）；CI 增平台 job | P0（随各平台启动） |
| G10 | **SIMD 回退** | `__m128i` intrinsics（dx11_context/softbody）加 NEON/标量路径 | P2 |

---

## 7. 各平台移植开发计划

### 7.1 Linux（难度最低，建议首发）

**现状承接**：Wine 路线已全链落地（`docs/wine-linux.md` #2545，DXVK 达原生 90–100%），
原生版是长期路线（§9 结论：除非用户量证明，优先 wine）。

**原生路线方案**：
- 渲染：**Vulkan 后端**（render_backend 第二实现）+ DXC HLSL→SPIR-V；呈现用 X11/Wayland
  ARGB 窗口（UPLW 语义等价物），命中区域用输入事件过滤替代 SetWindowRgn。
- 窗口/输入：GLFW（submodule 已在仓，X11/Wayland 支持）或 Wayland 直写；IME 走 text-input-v3。
- 音频：PipeWire/PulseAudio（G5）；字体：fontconfig（G6）；网络：libcurl（G4）。
- 编解码：TIFF/HEIF 补 libtiff/libheif（或先降级）；AVIF 软编解已有 ✅。
- 分发：.deb/.rpm/AppImage；文件关联 .desktop+xdg-mime；壁纸模式降级为可选（无统一协议）。
- 里程碑：M1 PAL+Vulkan 后端骨架（看图主链）→ M2 特效引擎移植（粒子/布料/海洋）→
  M3 视频/音频/编辑器 → M4 打包与分发打磨。
- 风险：特效文件 DX11 细节泄漏（约 1.5MB C++）是主要工作量；呈现语义差异（无 DComp）。
- 工作量估算：**2–4 人月**（含 PAL/G2/G3）。

### 7.2 macOS（难度次低）

- 渲染：**Metal 后端**（或 MoltenVK 跑 SPIR-V 复用 Vulkan 后端成果）+ DXC→MSL；
  呈现 CAMetalLayer + NSVisualEffectView（透明/阴影语义等价 DComp）。
- 窗口：AppKit/NSWindow（GLFW Cocoa 亦可）；IME/剪贴板走系统 API。
- 字体：CoreText 枚举（G6）；音频：CoreAudio（G5）；网络：libcurl。
- 分发：.dmg/.app + 公证签名；文件关联 UTI；壁纸模式降级。
- LuaJIT：macOS ARM64 官方支持 ✅。
- 里程碑与 Linux 同构（可共享 PAL/Vulkan 或 Metal 后端成果）。
- 工作量估算：**2–3 人月**（若复用 Vulkan+MoltenVK 则更低）。

### 7.3 Android（难度高）

- 渲染：**Vulkan**（API 24+ 普及度高）+ NDK；呈现 SurfaceView/ANativeWindow。
- 外壳：Gradle + JNI；生命周期（pause/resume）、触摸输入映射、SAF/Storage Access
  Framework 文件访问。
- 音频：AAudio/OpenSL ES；字体：系统字体 API；网络：libcurl。
- 视频：libmpv Android 构建 ✅；编解码走系统 MediaCodec（或 mpv 内部）。
- LuaJIT ARM64 NDK 构建可行；壁纸概念用动态壁纸类形态重新定义。
- 风险：移动 GPU 对 CS 5.0 特性子集支持差异（需实测矩阵）；性能/功耗调优。
- 工作量估算：**3–5 人月**。

### 7.4 iOS（难度最高）

- 渲染：**Metal**（或 MoltenVK）+ DXC→MSL；UIKit/SwiftUI 外壳。
- 沙盒文件模型（Files app/Share Extension 集成）；触摸手势替代鼠标/键盘。
- **LuaJIT 无 JIT**：解释器模式性能降级 2–5×（备选 Lua 5.4，需 API 迁移评估）。
- App Store 审核约束（PolyForm Noncommercial 许可兼容、无后台常驻——壁纸/音乐模式重新定义）。
- 工作量估算：**4–6 人月**（含 iOS 特有适配与审核打磨）。

---

## 8. 路线图汇总

```
M0 地基（不分平台）：PAL(G1) + 呈现抽象(G2) + DXC着色器管线(G3) + CMake preset(G9)
M1 Linux 原生：Vulkan 后端 → 看图主链 → 特效引擎 → 打包分发
M2 macOS：Metal/MoltenVK 后端（复用 M1 成果）→ AppKit → 公证分发
M3 Android：NDK+Vulkan → Gradle 外壳 → 触摸/生命周期 → MediaCodec
M4 iOS：Metal → UIKit/SwiftUI → LuaJIT 无 JIT 适配 → App Store
```

优先级依据：Linux 复用 wine 实战经验与 Vulkan 生态；macOS 与 Linux 共享后端成果；
Android/iOS 需外壳重写与移动特性适配，成本最高。

---

## 9. 风险登记表

| # | 风险 | 影响 | 缓解 |
|---|------|------|------|
| R1 | 特效文件 DX11 细节泄漏（dx11_* / softbody_gpu_dx11 / particle/*） | 第二后端工作量被低估 | M0 先做接口审计，逐域迁移到 Backend 抽象 |
| R2 | HLSL 特性在 Vulkan/Metal 的映射差异（CS/UAV/结构化缓冲） | 编译失败或性能劣化 | DXC 同源语法 + 特性矩阵实测（decl_structs 布局探针机制复用） |
| R3 | LuaJIT iOS 无 JIT | Lua 脚本性能降级 | 解释器模式实测；备选 Lua 5.4 |
| R4 | `/EHa` SEH 异常链与 crash_report 耦合 | GCC/Clang 下崩溃捕获失效 | G7 crashpad/breakpad 收口 |
| R5 | mpv fork 仓库各平台出包维护 | 视频功能移植滞后 | libmpv 官方构建 + CI 矩阵 |
| R6 | 壁纸/Shell/安装器等 Windows 概念无等价物 | 功能面缩水 | §7 各平台降级策略明确化，UI 按平台隐藏入口 |
| R7 | WIC/MF 系统编解码器缺口（TIFF/HEIF/AV1 硬编） | 格式覆盖缩水 | libtiff/libheif 补位；硬件路径按平台桥接或先软编解 |

---

## 10. 审查口径附录

- `src/`：303 个条目全量目录审查 + 平台热点 grep（windows.h 136 文件、WASAPI/MF/WinHTTP
  33 文件、CreateFileW 族 21 文件、LoadLibrary 族 24 文件、intrinsics 2 文件）。
- `res/shaders/`：244 个 .hlsl + README.md（架构/热重载/注入体系）。
- 构建：CMakeLists.txt（1841 行）关键段、build.bat、.gitmodules（14 submodule）、
  .github/workflows/ci.yml。
- 关联文档：docs/wine-linux.md（Wine/Linux）、docs/data-compatibility-refine.md（数据兼容）、
  res/shaders/README.md（shader 树）。

> 撰写：事务#3299（2026-12-11）。审查为只读，未改动任何源码。
