<div align="center">

# Fan See See (fcc) 🐣

**风吹吹 —— 极简而强大的多媒体查看器 / 图片浏览器**（Windows 为主）

一个把「看图」做到极致的桌面应用：无边框透明窗口、GPU 粒子与软体物理、
照片编辑器、视频/音乐播放，全部封装进一个可单文件分发的 `fcc.exe`。

[![License: PolyForm-NC 1.0.0](https://img.shields.io/badge/License-PolyForm--NC%201.0.0-blue.svg)](./LICENSE)
[![Language: C++17](https://img.shields.io/badge/C%2B%2B-17-00599C.svg)](https://isocpp.org/)
[![Build: CMake](https://img.shields.io/badge/Build-CMake%20%E2%89%A5%203.15-064F8C.svg)](https://cmake.org/)
[![Platform: Windows x64](https://img.shields.io/badge/Platform-Windows%20x64-0078D6.svg)](https://github.com/nicengi/fcc)
[![Version](https://img.shields.io/badge/Version-1.x-green.svg)](./VERSION)

**📖 [功能特性](#-功能特性) · 🛠️ [快速开始](#-快速开始) · 🧩 [插件系统](#-插件系统) · ⚖️ [许可与商业授权](#-许可与商业授权)**

</div>

---

## ⚖️ 许可与商业授权

**本软件对非商业用途永久免费，商业使用需购买商业授权。**

| 用途 | 是否免费 |
|---|---|
| 个人学习 / 爱好 / 娱乐 / 科研 / 教育 / 慈善 / 公共机构 | ✅ 免费（含修改与再分发权利） |
| 公司使用 / 商业目的 / 以营利为目的的任何使用 | ❌ 需购买 [商业授权](#商业授权) |

- **非商业许可**：[PolyForm Noncommercial License 1.0.0](./LICENSE)（SPDX: `PolyForm-Noncommercial-1.0.0`）
  —— 允许任何人出于非商业目的自由使用、学习、修改源码并再分发（须附本许可条款与版权声明）。
- **商业授权**：如需在公司环境或商业产品/服务中使用、集成或再分发本软件，
  请联系版权所有者获取商业授权（授权方式、价格与条款协商确定）：
  ** Feng **。
- 第三方组件许可见 [THIRD_PARTY_LICENSES.md](./THIRD_PARTY_LICENSES.md)。

<details>
<summary>📖 中文用户快速理解许可边界（点击展开）</summary>

**免费（无需授权）**：个人在个人电脑上查看图片、视频、音乐；个人爱好项目；
学生与教师的教学；科研机构研究；慈善组织与政府机构内部使用；
出于学习目的修改源码并按本许可分享。

**需要商业授权**：公司内部日常办公使用；将本软件集成进商业产品或服务；
用本软件直接或间接创造收入（如付费图片服务、广告展示、商业修图业务）；
在公司设备上安装使用。

</details>

---

## ✨ 功能特性

### 图像查看
- **无边框透明窗口**：Windows 下使用 `UpdateLayeredWindow`（DX11 模式走 DirectComposition），逐像素 Alpha，图片悬浮于桌面之上。
- **高性能查看**：后台异步解码、预加载（默认 20 张）、GPU 纹理缓存、大图自动降采样、平滑缩放/平移/旋转动画。
- **超分辨率放大**：EDSR（ONNX，x4）分块推理 + LRU 缓存，放大时自动触发。
- **交互**：滚轮缩放 / Ctrl+滚轮切图 / Shift+滚轮音量 / Alt+滚轮视频拖动；双击三态切换（当前尺寸 / 全屏 / 原始尺寸）。

### 物理与特效（GPU Compute Shader）
- **软体物理（PBD）**：全图布料 + 线框局部柔体两套独立参数；支持戳刺、拖拽、右键冲量、布料间碰撞。
- **微风（Wind）**：随机方向/频率的持续力场，模拟微风拂面。
- **声浪（AirWave）**：WASAPI Loopback 实时捕获系统音频，驱动布料与粒子律动，支持空间声场冲击。
- **粒子系统**：纯 GPU Compute Shader + 程序化贴图（Perlin/Worley 噪声），内置昆虫（蝶/蜂/甲虫/蜻蜓等，含翅膀扇动、banking、俯视/平视/仰视视角）、烟花、星尘等类型，鼠标可吸引/驱散。
- **着色**：UE5 风格 PBR（GGX 高光、菲涅耳、各向异性、程序化法线贴图）。

### 照片编辑器
- **图层模型**：普通层 / 橡皮擦 mask / 曲线 / 曲线文字；支持可见性、锁定、不透明度。
- **工具**：画笔、橡皮擦、填充、渐变、吸管、魔棒、移动、抓手；控制点增删移纳入 Undo/Redo。
- **撤销/重做**：笔划级脏矩形增量 + COW 共享快照（未修改图层零拷贝）。
- **FCC 格式**：fcc 自研多层格式 `.fcc`（参照 OpenRaster `.ora` 容器结构，图层用 AVIF/WebP 压缩），可无损转码 `.ora ↔ .fcc`，另存为全格式。
- **元数据**（#7407）：编辑器工具面板"元数据"类别，添加/编辑/删除不限个数不限长度的文本/二进制/音频条目，保存时随 fcp 写入（`metadata/manifest.json` + `metadata/data/N`）；`.fcc.json` 数据自动内嵌到文件元数据；含音频条目的 fcp 在看图/预览模式自动循环播放，空格键暂停/恢复；退出编辑时以工具面板路径（空则原始路径）检测文件是否被外部改变。

### 媒体播放（mpv 插件）
- **视频**：播放控制、字幕、音轨/字幕轨切换、倍速、循环、逐帧、视频截帧保存。
- **音乐**：封面解码显示、LRC 歌词、10 段 ISO 均衡器、声道平衡；MIDI 解析。

### 系统集成
- **桌面壁纸模式**：进程受保护，注销后自动恢复；Fit/Stretch/Clone 三种铺贴。
- **截屏工具**：全局热键（默认 `Ctrl+Alt+X`）触发子进程截屏。
- **文件关联**：图片/视频/音乐类型注册与补全（HKCU，免管理员）。
- **单实例**：重复启动时聚焦已有实例并传递文件。
- **多语言 i18n**：`zh_CN` `en_US` `ja_JP` `fr_FR` `de_DE` `es_ES`。

---

## 🛠️ 快速开始

### 安装（最终用户）

1. 从 [Releases](https://github.com/nicengi/fcc/releases) 下载 `fcc-setup-<version>-x64.exe`。
2. 运行安装器：无需管理员权限，安装到 `%LOCALAPPDATA%\fcc`，
   可选文件关联、桌面快捷方式、截屏热键与着色器缓存预热。
3. 安装完成后双击任意图片即可体验。

> 静默安装：`fcc-setup-<version>-x64.exe /S`
>
> 卸载：设置 → 应用 → "风吹吹 / Fan See See"，个人设置与用户文件将被保留。

**个人与非商业用途可免费安装使用本软件；商业用途请先取得[商业授权](#-许可与商业授权)。**

### 从源码构建（开发者）

<details>
<summary>🔧 展开构建指南</summary>

#### 前置条件（Windows）
- **Visual Studio**（build.bat/build_dbg.bat 默认调用 VS Community x64 `vcvarsall.bat x64`）+ C++ 工作负载
- **CMake ≥ 3.15**、**Git**（含 submodule）、**Python3**（生成内嵌资源头文件）
- DX11 后端需 DirectX SDK / Windows SDK 头文件

> `build.bat` 会自动完成：初始化 git submodule → 由 `.def` 生成 `mpv.lib` → 编译 LuaJIT → CMake configure → `cmake --build -- /m` → 生成 shader cache。子模块缺失时会检查关键头文件并给出明确报错。

#### 一键构建脚本
```bat
build.bat                :: RelWithDebInfo（默认，优化+PDB）
build.bat Release        :: Release（无 PDB）
build.bat Debug          :: Debug
build.bat install        :: Release + 打包独立安装器 EXE + 静默安装到 %LOCALAPPDATA%\fcc
build_dbg.bat            :: RelWithDebInfo（独立 build_dbg\ 目录）
```

#### CMake Options
| Option | Default | 说明 |
|--------|---------|------|
| `FCC_USE_DX11` | `OFF` | DX11 + DirectComposition 后端（仅 Windows）。build.bat/installer 默认 `ON` |
| `FCC_BUILD_INSTALLER` | `OFF` | 额外构建独立安装器 EXE（内嵌所有文件为 RCDATA） |
| `FCC_AOM_PREBUILT` | `ON` | libaom 一次性预构建缓存，日常构建零重编第三方 |

#### 手动 CMake（等价于 build.bat）
```bash
cmake -S . -B build -G "<你的 VS Generator>" -A x64 -DFCC_USE_DX11=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build --config RelWithDebInfo -- /m

# OpenGL/GLFW 后端（跨平台脚手架，MinGW/GCC）：去掉 -DFCC_USE_DX11=ON（默认 OFF）即可
```

> **资源自动嵌入**：configure/build 阶段由 `res/gen_*.py`（Python3）生成 `fcc_jpg.h`、`fcc_metadata.h`、`firework_mp3.h`、`insect_wing_data.h`。缺失 mp3/PNG 源文件时会生成占位头保证可编译（对应功能静音/无贴图）。

</details>

> ⚠️ 构建与修改源码本身不受限制，但你依据本仓库构建、修改后的程序仍按
> [PolyForm-NC 1.0.0](./LICENSE) 授权——商业使用同样需要商业授权。

---

## 🎨 渲染与图形管线

```
入口 main.cpp / main_dx11.cpp
   └─ FBO 离屏渲染 → UpdateLayeredWindow / DirectComposition 呈现
        ├─ ImGui (FreeType)          UI / 右键菜单 / 设置窗
        ├─ renderer.cpp              图像纹理上传 + FBO 合成
        ├─ softbody(_gpu).cpp        PBD 软体物理 (CPU/GPU)
        ├─ particle_system*.cpp      GPU Compute Shader 粒子
        └─ render_backend_{opengl,dx11}.cpp   双渲染后端抽象
```

- **双渲染后端**：默认 `OpenGL + GLFW + UpdateLayeredWindow`；`FCC_USE_DX11=ON` 时切换为 `DX11 + DirectComposition`（粒子仍用隐藏的 OpenGL 上下文渲染）。
- **Shader Cache**：构建后自动运行 `--gen-shader-cache`，预编译 shader/atlas/worley/perlin/mesh 到 `.cache/`，避免首帧卡顿。

---

## 🧩 架构与目录结构

```
fcc/
├─ CMakeLists.txt            # 顶层构建脚本（版本自增 + 资源生成 + DX11/GLFW 后端切换）
├─ VERSION                   # major.minor.build，构建时自动递增
├─ LICENSE                   # PolyForm Noncommercial 1.0.0（非商业免费，商业需授权）
├─ THIRD_PARTY_LICENSES.md   # 第三方组件许可汇总
├─ build.bat                 # Release|RelWithDebInfo|Debug|install
├─ build_dbg.bat             # Debug(RelWithDebInfo) 快速构建
├─ src/                      # 主程序源码
│   ├─ main.cpp              # GLFW/OpenGL 入口
│   ├─ main_dx11.cpp         # DX11/DirectComposition 入口
│   ├─ renderer.cpp          # FBO 渲染管线
│   ├─ softbody*.cpp         # PBD 软体物理
│   ├─ curve.cpp             # 贝塞尔曲线覆盖层
│   ├─ image_*.cpp           # 解码/保存/元数据/列表
│   ├─ fcp_format.cpp        # .fcc/.ora 多层容器读写
│   ├─ config.cpp            # fcc.json 配置
│   ├─ settings_ui.cpp       # 右键菜单 + 设置窗
│   ├─ keybind_system.cpp    # 可重绑定键鼠系统
│   ├─ i18n.cpp              # 多语言
│   ├─ desktop_wallpaper.cpp # 桌面壁纸模式 (Win)
│   ├─ screenshot_tool.cpp   # 全局热键截屏 (Win)
│   ├─ particle/             # GPU 粒子系统 + 程序化贴图
│   ├─ photo_editor/         # 照片编辑器 (editor/paint/history/ui)
│   └─ plugins/              # 插件宿主 + mpv/OpenCV/Lua/Python/AirWave/MIDI...
├─ lua/                      # LuaJIT 脚本: explorer.lua(浏览器) lrc_download.lua(歌词下载)
├─ res/                      # fcc.jpg(内嵌图) fcc.ico sounds/firework/*.mp3 textures/*.png gen_*.py
├─ installer/                # 安装器/卸载器 C++ 源码 + WiX(.wxs) MSI 方案 + License.rtf
├─ docs/                     # coordinates.md(粒子坐标系推导)
└─ 3rd/                      # git submodule: glfw imgui json luajit freetype AnimatedGIF libwebp libavif libwebm mpv
                             # + header-only: stb_image stb_image_write nanosvg argparse zip_reader
```

---

## 📦 支持的媒体格式

| 类别 | 格式 | 解码来源 |
|------|------|----------|
| 静态图像 | `.jpg .jpeg .png .bmp .tga .tif .tiff .ico .svg .pcx .webp` | stb_image / libwebp / nanosvg |
| 动画 | `.gif` · 动画 `.webp` · `.cur .ani .xcur` | AnimatedGIF(bitbank2) / libwebp / 内置光标解码 |
| 多层 | `.ora .fcc` | OpenRaster / fcc FCP（WebP） |
| 视频 | `.mp4 .mkv .avi .mov .wmv .flv .webm .m4v .mpg .mpeg .ts .m2ts .3gp .vob .ogv .mts` | mpv 插件 |
| 音频 | `.mp3 .flac .wav .ogg .oga .m4a .aac .opus .wma .ape .mka .aiff .aif .amr .mid .midi .ac3 .dts .alac .caf .cue` | mpv 插件 |

---

## ⌨️ 命令行参数

用法：`fcc <图片路径|目录> [选项]`，或 `fcc python <command>`（Python 脚本 / pip 管理）。无参数则显示内嵌 `fcc.jpg`。运行 `fcc --help` / `-h` 查看完整帮助。

| 参数 | 说明 |
|------|------|
| `--convert <输出路径>` | 无 UI 格式转换（扩展名决定目标格式） |
| `--quality <N>` | JPEG/WebP 质量 1–100（默认 95） |
| `--gen-shader-cache [目录]` | 预编译本机 HLSL 缓存后退出（安装/构建用） |
| `--gen-gl-shader-cache [目录]` | 预编译 GL 粒子 shader 缓存后退出 |
| `--shader_cache` | 生成着色器缓存到 exe 旁 `.cache\shader_cache`（`--gen-shader-cache` 无参别名） |
| `--associate_file_types[=ext1,ext2,...]` | 关联媒体文件类型并退出（无参数=全部） |
| `--unassociate_file_types` | 取消所有媒体文件类型关联并退出 |
| `--desktop-wallpaper-off` | 关闭桌面背景模式并恢复原系统壁纸后退出（卸载器用） |
| `--shot <输出.png>` / `--screenshot` | 截图模式 / 屏幕截屏（全局热键触发子进程） |
| `--auto-test` / `--test-all` | 自动化测试（昆虫粒子渲染验证）/ 全量测试 |
| `--log-positions` / `--no-exit` | 记录物理位置日志 / 鼠标移出窗口不退出 |
| `--cpu` / `--always-clothes` | 强制 CPU 柔体 / 仅静止图+强制全图布料（调试用） |

> OpenGL/GLFW 后端入口（`main.cpp`）另支持：`--debug`（调试日志）、`--test-drag`、`--desktop-wallpaper`（桌面壁纸模式启动）。DX11 后端为默认构建目标。
>
> 子命令：`fcc convert <in> <out> [--quality N]` · `fcc resize <in> <out> <WxH\|N%\|Wx\|xH>` · `fcc rotate <in> <out> <angle> [--bg #RRGGBB]`

---

## ⌨️ 默认快捷键（可在 F1「键鼠设置」中重绑定）

| 功能 | 快捷键 |
|------|--------|
| 上一张 / 下一张 | `←` / `→` · `Ctrl+滚轮上/下` |
| 首张 / 末张 · 翻页 | `Home` / `End` · `PgUp` / `PgDn` |
| 放大 / 缩小 | `↑` / `↓` · `滚轮上/下` |
| 微移画面 | `Alt+方向键` |
| 旋转右 / 左 · 微调旋转 | `R` / `Shift+R` · `Ctrl+Alt+←→` · `Ctrl+←→` |
| 保存图像 / 存入元数据 | `Ctrl+S` / `Ctrl+Shift+S` |
| Undo / Redo / 删除曲线 | `Ctrl+Z` / `Ctrl+Y` / `Shift+D` |
| 曲线 复制 / 剪切 / 粘贴 | `Ctrl+C` / `Ctrl+X` / `Ctrl+V` |
| 删除当前文件 | `Del` |
| 线框物理参数 / 整图物理参数 | `E` / `T` |
| 打开照片编辑器 | `Ctrl+E` |
| 叠加层 / 微风 / 全屏 / 暂停 | `B` / `W` / `F` / `Space` |
| 粒子面板 / 性能面板 / 截屏 | `P` / `Ctrl+P` / `F11` |
| 驻留模式(速退) / 退出 | `S` / `Q` / `Esc` |
| 整条线框拖拽 / 柔体冲量 / 拖拽粒子 | `Alt+左键拖` / `Shift+右键` / `右键拖` |
| 倍速 / 快进快退 / 视频拖动 | `Shift+↑↓` / `Shift+←→` / `Alt+滚轮上/下` |
| **固定键**：设置窗 / 键鼠设置窗（不可重绑定） | `F10` / `F1` |

---

## 🔌 插件系统

基于稳定 C ABI（见 `src/plugins/fcc_plugin_api.h`，当前 API v5+）。插件导出单一入口 `fcc_plugin_get_api()`，宿主注入 `FccHostApi*`；主程序**不直接链接 libmpv**，运行时按类别加载 DLL。

**插件类别**：video / image_processing(SR) / ui / input / softbody / renderer / python / file_format / audio / physics / custom。宿主提供配置读写、视图控制、纹理/FBO、UI(ImGui)、输入注入、文件系统、剪贴板、i18n、缩略图管线等回调。

**内置插件**：
- **mpv** —— 视频/音频播放核心 (`fcc_mpv_plugin.dll`)。
- **OpenCV SR** —— EDSR ONNX 超分（可选外部 DLL）。
- **Lua (LuaJIT)** —— `lua/explorer.lua`(文件浏览器)、`lua/lrc_download.lua`(歌词下载)。
- **Python** —— Python bridge。
- **AirWave** —— WASAPI Loopback → MIDI/音频驱动物理。

---

## ⚙️ 配置与数据文件

| 文件/目录 | 位置 | 说明 |
|-----------|------|------|
| `fcc.json` | exe 同目录 | 全局设置持久化（缩放/FPS模式/主题/EQ/键位/粒子预设等） |
| `<图片目录>/.fcc_cache/` | 媒体所在目录 | per-file `.fcc.json`(曲线/物理/旋转/音量)、视频封面缓存、缩略图缓存 |
| `<exe>/.cache/shader_cache/` | exe 同目录 | GPU shader/atlas/worley/perlin/mesh 预编译缓存 |

> i18n key = UI key text；翻译缺失时回退到中文原文。粒子自定义预设以 JSON 字符串存于 `fcc.json.particleCustomPresets`。

---

## 🗺️ Roadmap

- [ ] GPU 加速照片编辑器笔刷
- [ ] AVIF 序列 / APNG 原生支持
- [ ] 更多 i18n 语言（欢迎 PR）
- [ ] 跨平台（Linux/macOS）GLFW 后端完善

---

## 🤝 贡献

欢迎通过 Issue / Pull Request 参与贡献！提交 PR 即表示你同意将贡献内容
按 [PolyForm Noncommercial 1.0.0](./LICENSE) 与商业双许可授权给本项目
（不改名、不附加额外条款）。详细信息见 [THIRD_PARTY_LICENSES.md](./THIRD_PARTY_LICENSES.md)。

### 代码风格（#1631 Q4）

仓库以 `.clang-format`（4 空格缩进 / 100 列 / `{` 同行）与 `.editorconfig` 为准：

- **新代码必须过格式化**：`clang-format -i <file>`（VS 自带 LLVM 工具链）；
- **存量文件不做一次性全仓格式化**（巨石文件 diff 风暴），用
  `git clang-format <base>` 只格式化你改动过的行，增量迁移；
- 批处理脚本（`.bat`）必须保持 CRLF 行尾（cmd 解析多行括号块依赖）。

---

## 📄 License

Copyright © 2024–2026 Feng — **Fan See See (fcc / 风吹吹)**

- **非商业用途**：[PolyForm Noncommercial License 1.0.0](./LICENSE) —— 免费使用、修改、再分发
- **商业用途**：需购买商业授权 ——  Feng
- 第三方组件：[THIRD_PARTY_LICENSES.md](./THIRD_PARTY_LICENSES.md)
