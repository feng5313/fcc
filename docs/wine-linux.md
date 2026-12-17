# FCC 在 Linux/Wine 运行可行性分析与兼容性修复方案

> 分析基线（2026-11）：FCC 0.34.24（DX11 唯一后端，#10086 GL 链已清除）；
> Wine 11.0 稳定（2026-01-13）/ 11.21 开发（2026-10-30）；DXVK 3.1.1（2026-09-15）。
> **实施状态（2026-11-03，事务#2545）**：P0/P1 已全部落地（见 §5 各节"已实施"标记与
> env 清单 §5.8），P2 脚本/桌面文件已交付（tools/linux/）。默认呈现修订为 **UPLW 逐像素**
> （原方案 blt 不透明被否，理由见 §5.2 修订说明）。

---

## 1. 结论速览

| 维度 | 结论 |
|------|------|
| **可行性** | **可行**。P0 阻断点（主呈现依赖 DirectComposition，Wine 11 的 dcomp.dll 纯 stub，`DCompositionCreateDevice*` 全部 `E_NOTIMPL`）**已修复（#2545）**：wine 检测 + 呈现降级（默认 UPLW 逐像素，见 §5.2）+ DComp 不可用门控全链落地。 |
| **Wayland** | **两条路径**：① XWayland（Wine X11 driver）——**完全可用，推荐默认**；② Wine 原生 Wayland driver（wine 11 仍需 winecfg 手动启用）——功能面已完整（分数缩放/触控/IME/剪贴板/WGL/Vulkan），但成熟度中等：无屏幕捕获、分层窗口性能待实测。降级呈现（UPLW）对两种 driver 通用（X11 ARGB 窗口 / wayland ARGB subsurface）。 |
| **性能损益** | 纯看图（解码+渲染+呈现）：**约 95–100% 原生**；特效全开（粒子/布料 CS）：约 90–100%（首载 shader 编译慢 2–3×，管线缓存后无感）；视频：1080p 正常，4K 高码率受 GL-DX interop 缺失拖累（已短路探测直达 SW+硬解 copy，有三级回退不崩溃）；启动 +0.5–2s；常驻内存 +200–400MB。**FCC 不会复现"3A 超原生"**——原因见 §6.4。 |
| **工作量** | **已完成（#2545）**：P0（启动）+P1（体验）代码全部落地 ≈200 行；P2 脚本/桌面文件交付。无需构建系统改动（跑 Windows exe，不交叉编译）。 |

---

## 2. 运行环境基线

### 2.1 Wine 版本选择
- **Wine 11.0**（稳定）：ARM64X/高 DPI 改进、MF 增强、基于 FFmpeg 的多媒体后端选项、X11 触摸/多点触控。
- **Wine 11.21**（开发）：无 fcc 相关的决定性新特性；追求稳定选 11.0。
- dcomp/directcomposition 状态（源码实证 `dlls/dcomp/device.c`，wine-11.0）：

```c
HRESULT WINAPI DCompositionCreateDevice(IDXGIDevice *dxgi_device, REFIID iid, void **device)
{
    FIXME("%p, %s, %p.\n", ...);
    return E_NOTIMPL;   // CreateDevice2/3 同样 E_NOTIMPL
}
```

### 2.2 D3D11 实现选择
- **推荐 DXVK 3.1.1**（`d3d11.dll`+`dxgi.dll` 替换）：FL 11_x / CS 5.0 / UAV / StructuredBuffer /
  FLIP_DISCARD / blt(DISCARD) 交换链 / `IDXGISwapChain2` waitable object / D3D11 Video API(→VA-API/NVDEC)
  全部支持；3.x 新增 DXGI incremental present（VK_KHR_incremental_present，脏区直通合成器——
  对 fcc 全屏窗口+SetWindowRgn 小脏区呈现是正中靶心的优化）。
- **纯 Wine 内置（wined3d/GL）**：FL11+CS5.0 基本支持，可作最低要求兜底，性能显著低于 DXVK，不推荐。
- **WARP 不可用**（DXVK 不支持 `D3D_DRIVER_TYPE_WARP`，除非 lavapipe）→ `warp_boot` 首图先行失效
  （失败路径已有，不阻断启动，仅失去首图 0.5–2s 先行呈现体验）。

### 2.3 Wine 内 d3dcompiler_47
- Wine 内置版基于 **vkd3d-shader 的 HLSL 前端**（sm4 成熟、sm5 持续完善中）。
  FCC 运行期 `D3DCompile` 数百个复杂 shader（CS 5.0/结构化缓冲/BCn 编码 CS），存在编译失败或性能劣化风险。
- **关键利好**（`dlls/d3dcompiler_43/Makefile.in` 实证 `EXTRADLLFLAGS = -Wb,--prefer-native`）：
  只要把**原生 `d3dcompiler_47.dll`**（VC++ 可再分发文件）放进 FanSeeSee.exe 同目录，Wine 自动优先加载原生版，
  无需改注册表。这是 Proton 验证多年的标准做法，等效消除全部 HLSL 编译差异。

---

## 3. Windows API 依赖面与 Wine 支持矩阵

### 3.1 渲染核心（P0 关键）

fcc 呈现三分叉（`dx11_context.cpp` dx11Init、`platform_win32.cpp` createLayeredWindow）。
> **#2545 实施后**：新增第四门控 `dx11DCompUnavailable()`（wine→恒真）+ wine 默认 UPLW
> （`dx11UplwActive()` 链末锁存）→ wine 真GPU 走 UPLW 行，DComp 行仅在原生 Windows 可达。

| 路径 | 触发条件 | Wine 11 状态 |
|------|---------|--------------|
| **DComp 合成交换链**（`CreateSwapChainForComposition`+`DCompositionCreateDevice`+`CreateTargetForHwnd`，PREMULTIPLIED alpha，FLIP_DISCARD×4，waitable object） | 真 GPU 默认 | wine 下**不进入**（#2545 门控跳过；未修复版本在此必败退出——dcomp stub E_NOTIMPL） |
| **HWND blt 交换链**（`CreateSwapChainForHwnd`，DISCARD×1，不透明） | `dx11IsBasicRenderDriver()`（VM/无硬件）/ FL<11_0 / **wine `FCC_UPLW=0` 对照档** | DXVK 支持；wined3d 可用 |
| **UPLW**（GPU 回读+`UpdateLayeredWindow`，逐像素 alpha） | WARP VM / Intel+`FCC_INTEL_UPLW` 默认 / **wine 默认(#2545)** | Wine X11 分层窗口支持良好（ARGB X 窗口）；静态看图零回读，特效动画每帧回读 |

其余 D3D11 层（`render_backend_dx11.cpp` 130KB、粒子 16 类 GPU Compute、海洋 FFT、布料、轮廓拟合、
sway 识别、warmup 预编译磁盘缓存）——**DXVK 3.x 全兼容**；shader 热重载 blob 缓存机制
（纯 `D3DCompile` 零设备调用）在原生 d3dcompiler 下行为等价。

DWM 交互（`DwmFlush` 等）：项目未使用（合成交给 DComp/UPLW），无风险。

### 3.2 媒体

| 子系统 | 依赖 | Wine 状态 |
|--------|------|-----------|
| 视频播放（`plugins/video_player.cpp`） | libmpv-2.dll（Windows 版）+ WGL GL ctx + `wglDXOpenDeviceNV`（WGL_NV_dx_interop 零拷贝） | **NV_dx_interop 不存在**（wine WGL 直通 Mesa，无此扩展）→ 代码已有三级回退：interop 探测失败 → lite-GL（`glReadPixels` 回读）→ `MPV_RENDER_API_TYPE_SW` 软渲染。1080p 可用；4K 高码率性能降级。mpv 音频输出 wasapi→winepulse 正常 |
| mpv 硬解 | d3d11va（libmpv 内部） | DXVK 3.x 实现 D3D11 Video API→VA-API(AMD/Intel)/NVDEC(NVIDIA)，`d3d11va-copy` 模式与 GL 管线解耦，推荐 wine 下显式配置 |
| AVIF 编解码（`avif_hw_mf.cpp`） | MF `MFTEnumEx` 硬件 MFT | Wine 无硬件 MFT → 枚举失败 → **自动回退 libaom 软解/软编**（代码已实现"检测→硬解→失败回退软解"）。损失：AV1 硬件编解码 10× 速度优势；普通 JPEG/PNG/WebP/GIF（CPU 解码）零损失 |
| 系统音频捕获（`system_audio_capture.cpp`） | WASAPI `AUDCLNT_STREAMFLAGS_LOOPBACK` | winepulse 后端基础完备；loopback 模式待实测（P1 验证项，airwave/律动特性依赖） |

### 3.3 Shell/系统集成

| 子系统 | 依赖 | Wine 状态 |
|--------|------|-----------|
| 桌面壁纸模式（`desktop_wallpaper.cpp`） | `Progman`+`0x052C`+`WorkerW`+`SetParent` | Wine explorer 无 WorkerW 层级 → `findDesktopWorkerW` 失败 → 回退 `HWND_BOTTOM`（已实现）。效果：窗口置底但不在图标层下。`SPI_SETDESKWALLPAPER` 对 wine 虚拟桌面生效（无 Linux 桌面意义） |
| 文件关联（`file_association.cpp` 78KB）/shellext/缩略图 | 注册表 `DefaultIcon`/`Assoc`/IThumbnailProvider | 写入 wine 注册表成功但**对 Linux 桌面无效果**（预期降级）；Linux 端用 .desktop+xdg-mime 方案（P2） |
| 剪贴板/拖放 | Win32 clipboard + OLE IDropTarget | X11 完整支持；wayland driver 用 data_device + wlr-data-control（GNOME 无 wlr 扩展时回落 data_device，仍可用） |
| 截屏工具（`screenshot_tool.cpp`） | GDI `BitBlt`/`PrintWindow(PW_RENDERFULLCONTENT)` | X11/XWayland：只能抓到 X 域窗口内容（XWayland 下=所有 X 应用）；**wayland driver：无屏幕捕获 API → 失败**（无 PipeWire portal 集成）。截屏模式自身的 DX11 呈现（`CreateSwapChainForHwnd` 不依赖 DComp）可用 |
| 录屏/AV1 硬编（`capture_recorder.cpp`） | 经 `avif_hw_mf` 抽象 | 同 §3.2：硬件枚举失败→软编回退，可用但慢 |
| 自更新/安装器（`updater.cpp`/`self_installer.cpp`） | WinHTTP + 注册表 + .lnk | WinHTTP 完整支持；.lnk/开始菜单写入 wine 虚拟开始菜单；Linux 下建议目录解压运行（绿色化，P2 文档） |
| 崩溃报告（`crash_report.cpp`） | `MiniDumpWriteDump`(dbghelp) + 向量异常 | wine dbghelp 有 minidump 实现，可用性一般但不崩溃 |
| 许可/付费（`pay/`） | `MachineGuid` 注册表 + C:\ 卷序列号 | wine prefix 自动生成 MachineGuid、GetVolumeInformation 可用 → 授权机制在 wine 下工作。**LICENSE 约束：不修改付费逻辑** |
| UI 自动化（`ui_automation.cpp`） | UI Automation | wine 无 UIA → 自动化测试接口失效（仅测试用途，不影响用户功能） |
| 网络（`net/net_http.cpp`） | WinHTTP/WinINET | 完整支持 |

### 3.4 窗口/输入

- `WS_POPUP` 全屏无边框窗口、`SetWindowRgn`、`WS_EX_LAYERED`/`SetLayeredWindowAttributes`：X11 支持；
  wayland driver 有 `pSetLayeredWindowAttributes`/window_surface（ARGB subsurface），基础可用。
- `ImmAssociateContextEx` 断 IME、键盘/鼠标消息、滚轮：支持（X11 触摸/多点触控 wine 10 已加）。
- Raw input（`mouse_sampler.cpp`）/WM_POINTER：X11 基本支持。
- 高 DPI：wine 10+ per-monitor DPI 感知改进；X11 下 96→192 整数倍为主；**wayland driver 原生分数缩放**
  （viewporter）。
- 多显示器 `EnumDisplayMonitors`/`GetMonitorInfoW`：支持。
- `QueryPerformanceCounter`/`timeBeginPeriod`/线程亲和：支持。

### 3.5 构建与分发

- **无需改动构建系统**：Wine 运行的是 Windows x64 exe（MSVC 产物直接兼容）。
- nasm/yasm/SIMD（仅 5 处 intrinsics）：与 wine 无关（x86 代码直跑）。
- LuaJIT/libmpv/LibRaw/libavif 等均为自带 Windows 二进制/源码，无 wine 特有问题。

---

## 4. 兼容性问题清单（分级）

### P0 — 阻断启动
| # | 问题 | 位置 | 证据 | 状态 |
|---|------|------|------|------|
| P0-1 | DComp 全链失败→`dx11Init` return false→`fccForceExitNow(-1)` 直接退出，**无降级** | `dx11_context.cpp`（交换链+DComp 创建）、`main_dx11.cpp`（失败即退出） | wine-11.0 `dcomp/device.c` E_NOTIMPL | ✅ 已修（#2545）：`dx11DCompUnavailable()` 门控 hwndSwapChain，DComp 分支整体跳过 |
| P0-2 | 窗口 exstyle 联动：DComp 模式窗口带 `WS_EX_NOREDIRECTIONBITMAP`，若降级到 HWND blt 交换链则**无重定向表面、内容不上屏** | `platform_win32.cpp createLayeredWindow` | 同 Windows VM 行为（注释自述） | ✅ 已修（#2545）：DComp 不可用且未走 UPLW（FCC_UPLW=0 对照档）时不打该标志；wine 默认 UPLW 路径窗口本就无该标志 |

### P1 — 功能降级/体验损失
| # | 问题 | 位置 | 说明 | 状态 |
|---|------|------|------|------|
| P1-1 | wine 内置 d3dcompiler_47 编译数百复杂 HLSL 风险 | `dx11_context.cpp loadDLLs` | 缓解：随包附带原生 DLL（--prefer-native 自动生效）或启动检测提示 | ✅ 已实施：加载路径检测+日志建议（原生放入 exe 目录自动生效） |
| P1-2 | 命令行 unix 路径（`/home/u/x.jpg`）不识别 | `main_dx11.cpp` 参数解析 | Linux 用户 `wine FanSeeSee.exe ~/图.jpg` 直接失败；需 unix→dos（`Z:\`）转换 | ✅ 已实施：wine 下 `wine_get_dos_file_name` 精确转换+存在性验证 |
| P1-3 | mpv GL interop 缺失→视频回退慢路径 | `video_player.cpp tryEnableGpuInterop` | 已有三级回退；探测恒失败可短路 | ✅ 已实施：wine 短路直达 SW（`FCC_FORCE_GLRENDER=1` 逃生门），d3d11va-copy 硬解仍可用 |
| P1-4 | warp_boot 失效（DXVK 无 WARP）→首图先行呈现丢失 | `warp_boot.cpp`/`main_dx11.cpp` | 失败路径安全，仅体验退化（首图晚 0.5–2s） | ✅ 已实施：wine 跳过阶段1/阶段2（WARP 创建必败，省探测）；体验损失保留 |
| P1-5 | WASAPI loopback 待验证 | `system_audio_capture.cpp` | winepulse 支持面待实测；失败仅影响 airwave 音频感知 | ⏳ Linux 实测项（§8） |

### P2 — 打磨
| # | 问题 | 说明 |
|---|------|------|
| P2-1 | wayland driver 下截屏工具失败 | 无 portal 集成；输出明确错误提示即可 |
| P2-2 | 文件关联/桌面壁纸/自更新对 Linux 无意义 | 检测 wine → UI 隐藏或提示改用 .desktop 方案；附 xdg 集成脚本 |
| P2-3 | 字体：wine prefix 默认字体少 | 检测 `Z:\usr\share\fonts` 兜底或文档说明（fc 与 freetype 枚举 C:\Windows\Fonts） |
| P2-4 | UIA 自动化失效 | 测试基础设施，wine 下跳过 |

---

## 5. 修复优化方案

### 5.1 P0-0：Wine 环境检测（基础设施）— ✅ 已实施（#2545）
**位置**：`platform_win32.h/.cpp`（`fccRunningUnderWine()` / `fccWineVersion()`）。

实现：`GetModuleHandleW(L"ntdll.dll")` + `GetProcAddress("wine_get_version")`，命中即 wine，
版本串缓存（wine 内部静态缓冲）。**插件 DLL（fcc_mpv_plugin）不链接宿主对象**，
`video_player.cpp` 内自包含同款探测（`vpRunningUnderWine()`）。启动日志：
`[fcc] Wine 环境: wine-11.0 (dcomp 不可用, 呈现降级见 [DX11] 日志)`。

### 5.2 P0-1/P0-2：呈现路径降级（核心）— ✅ 已实施（#2545，方案修订）

> **修订说明**：原方案 wine 默认走 blt+SLWA(255) 不透明。实施评审时否决——
> ① 不透明 blt 在旋转图/阴影/顶栏触发条上产生黑角/黑晕（DComp 桌面透出语义丢失）；
> ② #2354 风主令已明确否定"真GPU走不透明 HWND"（"带GPU的电脑不如无GPU虚拟机"怒斥事件，
> iGPU blt 门控因此被删）；③ 项目已有成熟先例：**Intel 真GPU默认即 UPLW 逐像素路径**
> （#2428/#11424，特效保留+拖动冻结帧零回读直呈）。**最终方案：wine 默认 UPLW**
> （`dx11UplwActive()` 增加 wine 锁存），全套窗口样式/命中区域/FS overlay/自适应画质
> 门控已按 `dx11UplwActive()` 谓词收敛，wine 档零新增分叉代码。

1. **新判定**（`dx11_context.cpp/.h`，粘滞缓存，窗口创建前可用）：
   - `dx11DCompUnavailable()` = `fccRunningUnderWine()`（wine dcomp stub 恒真）；
     env `FCC_DCOMP_UNAVAILABLE=1` 诊断逃生门（Windows 模拟 wine 回归测试）。
   - `dx11UplwActive()` 增补：`FCC_UPLW=1` 任意硬件强制 / `=0` 任意硬件禁用（优先级最高）；
     否则沿用 WARP/Intel 默认链；链末 **wine → 默认 UPLW**。
2. **`createLayeredWindow`**：UPLW 档窗口走既有 `uplwWin` 分支（WS_EX_LAYERED、无
   NOREDIRECTIONBITMAP、无 SLWA，逐像素 alpha）；`FCC_UPLW=0` blt 对照档新增
   `noDcompBlt` 分支不打 `WS_EX_NOREDIRECTIONBITMAP`（保 DWM 重定向表面）+ SLWA(255) 不透明载体。
3. **`dx11Init`**：`hwndSwapChain` 判定追加 `|| dx11DCompUnavailable()`（防 FCC_UPLW=0
   漏网进 DComp 死路）；`fastRenderMode` 增加 `keepEffects = dcompUnavailable && FL≥11_0`
   例外——**wine 真GPU（DXVK）特效引擎保留**，仅 WARP/FL<11_0 维持原禁特效语义。
   DComp 分支（composition 交换链/DCompDevice/Target/Visual）整体跳过（wine dcomp stub
   下创建必败且无可降级恢复——窗口已带 NOREDIRECTIONBITMAP，运行时回退需重建窗口）。
4. **透明度取舍**：wine 默认 UPLW 逐像素透明（桌面透出，与 Windows DComp 观感一致）；
   `FCC_UPLW=0` 提供 blt+SLWA(255) 不透明对照（性能对照/诊断，阴影黑晕可接受）。
5. **FS 全屏粒子 overlay**：`dx11FsOverlayEnsure` 门控于 `g_dx11.dcompDevice`（UPLW/降级
   档为 null）→ 自动安全降级，零改动。Hit region：UPLW 档 `updateWindowHitRegion` 跳过
   SetWindowRgn（1025 行谓词），blt 档照常裁剪——均自动生效，零改动。

### 5.3 P1-1：原生 d3dcompiler — ✅ 已实施（#2545）
- `loadDLLs()` 内：wine 下 `GetModuleFileNameW` 比对加载的 d3dcompiler 与 exe 目录——
  命中即日志"原生 d3dcompiler 已加载"；否则提示"建议将原生 d3dcompiler_47.dll(VC++ 可再
  发行文件)复制到 exe 目录（--prefer-native 自动优先加载）"。
- 分发：Linux 启动脚本 `tools/linux/fcc.sh` 启动时检测缺失并提示。

### 5.4 P1-2：unix 路径参数转换 — ✅ 已实施（#2545）
**位置**：`main_dx11.cpp` `getUtf8Argv()` 之后（argvPtrs 构建前，指针稳定性保证）。
- 仅 wine 激活；对每个 `/` 开头参数：`ntdll!wine_get_dos_file_name` 精确转换
  （wine 堆缓冲，进程启动一次性不释放——避免 wine 堆/CRT 堆互访）；
  探测失败退化 `Z:`+斜杠翻转；再以 `GetFileAttributesW` 存在性验证，不存在保留原样
  （防误伤非路径参数）。原生 Windows 零影响。
- 收益：`wine FanSeeSee.exe ~/Pictures/a.jpg`、文件管理器脚本直传 unix 路径均可用。

### 5.5 P1-3/P1-4：媒体与 warpboot — ✅ 已实施（#2545）
- **mpv**：`tryEnableGpuInterop` 入口 wine 短路（WGL_NV_dx_interop 在 wine WGL 恒缺失，
  免每次开播探测开销；`FCC_FORCE_GLRENDER=1` 逃生门）。SW 渲染 + mpv `d3d11va-copy`
  硬解仍可用（DXVK 实现 D3D11 Video API→VA-API/NVDEC）。
- **warpboot**：阶段1 `vmMachine` 判定加 `|| fccRunningUnderWine()`（DXVK 无 WARP，先行
  必败省探测）；阶段2 呈现门控经 `dx11UplwActive()` 自动跳过。首图先行呈现体验损失保留
  （P1-4：首图晚 0.5–2s）。

### 5.6 P2：Linux 集成 — ✅ 脚本/桌面文件已交付（#2545）
- `tools/linux/fcc.sh`：prefix 初始化（win10 模式）、DXVK 检测（exe 目录 d3d11/dxgi
  自动 `WINEDLLOVERRIDES=d3d11,dxgi=n,b`）、原生 d3dcompiler 缺失提示、`FCC_DIR`/
  `WINE`/`FCC_UPLW`/`FCC_NO_DXVK` 环境变量。
- `tools/linux/fcc.desktop`：xdg 应用入口 + 图片 MimeType 关联（安装说明内嵌）。
- UI 层 wine 检测隐藏"文件关联/桌面壁纸/检查更新"入口：**未实施**（低优先，wine 下这些
  功能写入 wine 注册表无害，仅对 Linux 桌面无效果；留待 Linux 实测反馈后按需做）。

### 5.7 实施状态总览
| 步骤 | 内容 | 状态 |
|------|------|------|
| 1 | 5.1 wine 检测 | ✅ |
| 2 | 5.2 呈现降级（P0 核心，UPLW 默认） | ✅ |
| 3 | 5.4 unix 路径 | ✅ |
| 4 | 5.3+5.5 编译器提示/mpv 短路/warpboot 跳过 | ✅ |
| 5 | 5.6 Linux 包装脚本+桌面文件 | ✅ |
| 6 | §8 Linux 实测轮 | ⏳ 需 Linux 机器（wine 上跑一遍验收清单） |

### 5.8 环境变量清单（#2545 新增/扩展）
| 变量 | 语义 | 默认 |
|------|------|------|
| `FCC_UPLW` | 通用呈现开关：`=1` 强制 UPLW 逐像素立即呈现；`=0` 禁用（压制 Intel/wine 默认） | 未设=按硬件/Wine 链 |
| `FCC_DCOMP_UNAVAILABLE` | `=1` 强制 DComp 不可用（Windows 模拟 wine 降级，回归测试） | 未设=wine 判定 |
| `FCC_FORCE_GLRENDER` | `=1` 强制尝试 mpv GL interop（wine 下默认短路） | 未设=wine 短路 |

---

## 6. 性能损益评估

### 6.1 机制：D3D11 在 wine 上的实际路径
`D3D11 调用 → DXVK(D3D11→Vulkan 转译层) → Mesa RADV/ANV/NVIDIA 驱动 → GPU`。
CPU 侧转译为纯用户态薄层（syscall 无关，DXVK 自实现提交）；GPU 侧 shader 一次编译 DXBC→SPIR-V 后
管线缓存复用。静态 workload 下稳态开销≈0。

### 6.2 FCC 各环节定量估计
| 环节 | Windows 原生 | Wine11+DXVK 3.1.1 | 说明 |
|------|-------------|--------------------|------|
| JPEG/PNG/WebP/GIF/Raw 解码（CPU） | 基准 | **≈100%** | 同一代码同 CPU，无转译参与 |
| 特效渲染（粒子 CS/布料/海洋 FFT/sway） | 基准 | **90–100%** | DXVK compute 映射成熟；radv 下 CS 调度优秀 |
| 首次 shader 加载/热重载 | 基准 | 慢 2–3× | DXBC→SPIR-V+DXVK 管线编译；磁盘 blob 缓存后仅首次 |
| 呈现（Present→合成器） | DComp/DWM 直通 | WM 合成器 +1 帧 | X11/XWayland/wayland 无 direct flip 语义；pmode2 waitable object 在 DXVK 下有效，帧节奏可控 |
| 视频播放 1080p | interop 零拷贝 | 回读/SW 回退 | 可用；4K60 高码率可能降帧 |
| AVIF 打开（硬解档） | NV AV1 10× | libaom 软解 | 8K AVIF 从亚秒→数秒 |
| 启动 | 基准 | **+0.5–2s** | wine prefix+DXVK 初始化；warp_boot 首图先行失效（DXVK 无 WARP） |
| 常驻内存 | 基准 | **+200–400MB** | wine 运行时+DXVK 结构 |
| 单实例/看门狗/配置/日志/RPC(debug-server) | 基准 | ≈100% | 纯 Win32 语义，wine 完整 |

### 6.3 结论
日常看图（解码+轻特效）用户无感差距；重特效场景接近原生；视频与 AVIF 是两个明确的性能洼地。

### 6.4 为什么 FCC 难以复现"3A 超 Windows"
用户提示的前提成立：部分 3A（如 DX11 老游戏、或 vkd3d-proton 跑 D3D12 新作）在 Proton 上可达
105–120% 原生帧率。机制：
1. **DXVK 更好的驱动级调度**——多线程命令流提交比 Windows D3D11 运行时更激进（老 D3D11 游戏原生单线程提交瓶颈被解除）；
2. **Mesa RADV 激进优化**（ACO 编译器、shader 缓存、无驱动层叠验证）；
3. **Linux 图形栈开销更低**（无 DWM 强制合成/无 Defender 实时扫描/调度差异）；
4. 游戏是 **GPU-bound**：转译层稳态开销≈0，以上三点直接放大帧率。

FCC 画像不同：**呈现合成敏感 + CPU 解码主导 + GPU 负载轻**（一图+若干 CS）。短板在
① 无 DWM Independent Flip 等价物（合成器 +1 帧延迟，帧率上限仍在刷新率）、
② mpv interop 缺失、③ AV1 硬件编解码缺失——这些是功能映射缺口而非可优化项；
而 DXVK 在 GPU-bound 上的"反超红利"fcc 吃不到多少（GPU 本来就不是瓶颈）。
**合理预期：达到原生的 90–100%，不超原生**；若未来 Wine 实现 dcomp 或 fcc 增加 Vulkan 后端，
呈现层差距可再缩小。

---

## 7. Wayland 支持评估

### 7.1 路径 A：XWayland（推荐默认）
- Wine X11 driver 连接 XWayland：**功能 100%**（与 X11 会话等价）。
- 缺点：HiDPI 分数缩放下模糊（依赖合成器，整数倍缩放正常）、多显示器混合 DPI 不理想、
  XWayland 合成多一跳、无原生 wayland 触控板手势。
- 结论：**首发支持目标，零额外工作**。

### 7.2 路径 B：Wine 原生 Wayland driver（wine 11）
- 启用：`winecfg → 显示 → Wayland`（默认仍 X11 优先）或无 X11 环境。
- 源码实证（`dlls/winewayland.drv/`）已具备：xdg-shell 窗口、viewporter **分数缩放/混合 DPI**、
  cursor-shape-v1、pointer-constraints/relative-pointer、text-input-v3（fcitx5 等 IME）、
  wlr-data-control + data_device（剪贴板/拖放，GNOME 走后者）、opengl.c（WGL on EGL）、vulkan.c。
- 对 fcc 的缺口：**屏幕捕获无实现**（§4 P2-1）；`UpdateLayeredWindow` 走 ARGB subsurface
  （fcc 默认 UPLW 呈现即此路径，透明度/分数缩放语义正确，性能待实测）。
- 成熟度：wine 官方仍按"持续完善中的新驱动"对待，个别应用有边角问题。
- 结论：**可用性中等；作为进阶选项**（文档给出启用方法），核心场景以 XWayland 保底。

### 7.3 建议
首发以 XWayland 为支持基线；wayland driver 列为实验特性（文档+启动日志提示当前 driver）；
两者都不阻塞 P0 修复方案（降级路径对两种 driver 通用）。

---

## 8. 测试验证指引

### 8.1 Windows 模拟回归（✅ #2545 已完成，epyc RTX 2080Ti / 0.34.28）
| 档位 | env | 结果 |
|------|-----|------|
| 默认路径回归 | （无） | ✅ DComp 接管正常、零回归 |
| wine UPLW 默认档模拟 | `FCC_UPLW=1 FCC_DCOMP_UNAVAILABLE=1` | ✅ UPLW 逐像素呈现、特效保留、/screenshot 像素正确（蝴蝶图透明背景无黑角） |
| wine blt 对照档模拟 | `FCC_DCOMP_UNAVAILABLE=1` | ✅ blt+SLWA 不透明直呈、特效保留 |
| FCC_UPLW=0 回退验证 | `FCC_UPLW=0` | ✅ 完全恢复默认 DComp |
（统一 `--exit-sec 5 --debug` 自动退出；判定链日志：`[DX11] FCC_UPLW=…` →
`[DX11] DComp不可用(…)` → `[DX11] …: HWND交换链…`）

### 8.2 Linux 实测轮（修复后）
```bash
# 环境：Ubuntu 24.04+/Arch，NVIDIA 565+/RADV 24.x+ 驱动
# 推荐直接用 tools/linux/fcc.sh（自动 prefix/DXVK/编译器提示）
cd tools/linux && ./fcc.sh ~/Pictures/test.jpg --exit-sec 5 --debug

# 或手动：
sudo apt install wine wine64   # 或 winehq-stable 11.0
export WINEPREFIX=~/.wine-fcc
winecfg -v win10               # Windows 10 模式

# DXVK 3.1.1（dxgi.dll d3d11.dll 覆盖进 exe 目录）
unzip dxvk-3.1.1.tar.gz && cp x64/d3d11.dll x64/dxgi.dll <exe目录>/
# 可选：原生编译器（关键！）
cp /mnt/windows/System32/d3dcompiler_47.dll <exe目录>/   # --prefer-native 自动生效

wine FanSeeSee.exe Z:\\home\\user\\Pictures\\test.jpg --exit-sec 5 --debug
# 验收：日志含 "[fcc] Wine 环境" + "[DX11] wine UPLW立即呈现默认启用" +
#       "[DX11] DComp不可用(wine dcomp stub)" + 无 DComp 失败退出
wine FanSeeSee.exe --debug-server --no-exit &   # debug-server 全链路自检
curl http://127.0.0.1:8620/screenshot -o shot.png   # 呈现正确性
```

验收要点：`wine FanSeeSee.exe ~/图.jpg`（unix 路径直传，日志 `[fcc] wine 路径转换`）；
视频播放（日志 `[视频] #2545 wine: WGL_NV_dx_interop不可用…SW渲染`）；
特效全开帧率（粒子/布料 CS）；FCC_UPLW=0 对照；`FCC_INTEL_UPLW`/WARP 组合回归；
**X11 / XWayland / Wayland-driver 三会话**各跑一轮；音频 loopback（airwave，P1-5）。

测试矩阵：NVIDIA/AMD/Intel × 三会话 × {默认 UPLW, FCC_UPLW=0} ×
{JPG/PNG/GIF/视频/粒子特效/布料}；重点观察首帧、拖动延迟、热重载、内存。

---

## 9. 后续路线（非本轮范围）
1. **原生 Linux 版**（长期）：DX11 唯一后端是根本约束。可选路线：
   a) render_backend 抽象恢复第二实现（Vulkan/GL4）——40+ 纯虚接口，工作量以月计；
   b) 保持 wine 路线深耕（本文档方案）。
   结论：除非 Linux 用户量证明，优先 wine 路线。
2. 视频 interop 替代：mpv `MPV_RENDER_PARAM_D3D11_DEVICE`（libmpv 1.109+ D3D11 render API）
   可与 DXVK 设备直通，绕开 GL interop——待 libmpv 能力确认。
3. wine dcomp 动向跟踪：wine 官方或 CrossOver 若实现 dcomp（CrossOver 曾为 Adobe 做过部分），
   届时恢复透明 DComp 路径。

---
> 分析：事务#2545（2026-11-01 分析，2026-11-03 实施落地）。
> 证据：wine-11.0/dxvk-3.1.1 源码与发布说明、fcc 0.34.24→0.34.28 全量代码审读、
> Windows 模拟回归实测（§8.1，epyc RTX 2080Ti）。
