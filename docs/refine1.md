# fcc 优化计划

基准：main `42e0ae09d`（ahead origin/main 93，behind 0）。数字为实测值，执行时按当轮工作区重跑脚本复核（并行未提交改动会造成 ±10 行漂移）。统计口径：行数按 `\n`；src 排除 `src/pay/`（LICENSE）；标识符计数先剥离注释与字符串常量；函数跨度 = 末行 − 首行 + 1（括号配对，保留全部预处理分支）。复现脚本与审查档案：`temp/adversarial/`。

范围：src/（engine、particle、plugins、photo_editor、llm、net、gpu_scene、shellext）、tools/、tests/、lua/、res/shaders、CMakeLists.txt、.github。

## 1. 现状量化

| 指标 | 实测 |
|---|---|
| C++ 规模 | src 306,785 行 / 381 文件（cpp 255,531/189 + h 33,128/183 + inc 18,126/9）；含 tools+tests 314,381 / 391 |
| 巨型函数 | >250 行 107 个、>500 行 36 个、>1000 行 14 个（总函数 8,323）→ §6 |
| `catch(...)` | 全量 209 / 41 文件，其中**空体静默吞异常 86**（同行 54/9 + 跨行 32/14）；热点 mpv_plugin_impl 33、settings_ui 18、curve 9（≈70%） |
| 日志 | `dbgPrint` src 1,729 / 111 文件；既有分级宏 LOGD/LOGI/LOGW（log.h:73-75）仅 4/24/24 处使用 |
| 环境变量诊断开关 | getenv/GetEnvironmentVariable 129 处 / 35 文件（video_player 24、dx11_context 19、main_dx11 15） |
| i18n `_()` | 2,013 / 43 文件（六语言覆盖良好） |
| 全局耦合 | `g_viewer` 2,068 / 74 文件（main_dx11 独占 813、editor_ui 133、platform_win32 101）；`g_*` 声明行 799/642 唯一名（排除 const/constexpr/enum/extern 后 642/609，精确可变集合需 AST） |
| 线程 | `std::thread(` 133 / 63；`.detach()` **101 / 50**（texture_cache uploadWorkerLoop@134、解码@1122/1262） |
| 锁 | lock_guard/unique_lock/shared_lock 1,011 / 84；热点 lua_plugin 68、texture_cache 57、particle_registry 52、video_player 43、plugin_host 40 |
| GL 遗留死体 | ~~`FCC_USE_DX11` 恒定义（CMakeLists:179 + :817）→ 三态极性栈实测可判定条件 249 处、**死体 ≈983 行 / 29 文件**~~ **已清零(#2914 序6)**：当轮复算可判定条件 250 / 死体 1219 行（含空行与注释行口径），删除共 1810 行（指令行与空支折叠一并移除），复扫死体=0；`gl_helpers.cpp/h` 出构建并删除，存活符号迁 `src/tex_limits.h` |
| CI | `.github/workflows/ci.yml`：`branches:[master]`@L15/L17（仓库无 master → main 永不触发）；test job `continue-on-error:true`@L76；`--auto-test`@L105 / `--test-all`@L113 **src 无实现**；GL4.3 陈旧文本 L8/L76 |
| 构建 | CMakeLists 无 `target_precompile_headers`、无 `UNITY_BUILD`；`cmake_minimum_required(VERSION 3.15)`@:1（项目内仅此一处命令，`:318` 是注释行 — #2913 实测更正）；include 膨胀 main_dx11 126、settings_ui 80、renderer 74、plugin_host 73（189 TU）；Release `/O2 /Ob2`，无 `/GL` |
| COM | `ComPtr<>` 40 / 8 文件（image_bgm、webm/audio_codec、videoenc×5、firework_sfx）；**DX11 渲染域 ComPtr = 0**；裸 `ID3D11*` 声明 1,553~1,697 / 53~55（render_backend_dx11 275、particle_system.h 147、dx11_context 124、dx11_sky 108） |
| 轮询 | `Sleep/sleep_for/sleep_until/this_thread::sleep` 146 / 47（video_player 25、main_dx11 12、model_rpc 9、plugin_host 9） |
| I/O | `fopen/_wfopen/_open/_s` 122 / 42；打开后无失败判定候选下界 24 / 13（lua_plugin 5、editor 4、log 3）；按密度：image_save 13、lua_plugin 12、dx11_context 8、editor 8 |
| 工单号注释 | `^\s*//.*#?\d{4}` 4,811 行 / 254 文件 |
| 着色器 | `.hlsl/.hlsli` 244 文件 / 36,952 行；particle 域 140（顶层 60 + type/ 46 + physics×22 + inject/fish 5 + common 1） |
| tests | compat/crash/engine/i18n/log/pay/selfinst/updater，独立 main 手工 `cl`；install.bat(14) 与 build.bat(811) 无测试步骤；CMakeLists 无 `enable_testing/add_test` |

结论：工程主体成熟（GPU 全管线、零 CPU 回读、双预算 LRU、插件 ABI append-only、热重载、debug-server、静态门控）。优先级应为：**先让质量闸门生效（CI / 警告 / 吞异常 / PCH）→ 机械清理 → 并发正确性 → 有基准的性能优化 → 结构拆分与架构演进**。禁止无基准的性能改动。

## 2. P0 — 闸门生效（成本低、立刻止损）

1. **CI**（`ci.yml`，纯 yml，可立即做）：`L15/L17` → `branches: [main]`；push/PR 升硬门禁，仅 `workflow_dispatch` 允许软失败；删除 L8/L76 的 GL4.3 陈旧注释。test job 改跑真实入口属 §8，须先完成测试接线。
2. **吞异常补日志**：按热点顺序 mpv_plugin_impl(33) → settings_ui(18) → curve(9)。每处 `LOGW` + 调用点标签；关键路径（`settingsSaveNow` @settings_ui.cpp:2179-2200 外层空 catch@2198、解码、插件加载）改为分层捕获（`std::exception` → 具体类型）。目标：空体 catch 归零。
3. **警告升级 `/W1 → /W3`（顺序不可颠倒）**：`CMakeLists.txt:141 add_compile_options(...)` 位于所有 `add_subdirectory` 之前，会被每个目标继承（libavif 已被此坑过，见 :340-349 的 `REMOVE_ITEM` 补救）。
   - ① 先给全部 3rd/工具目标显式钉回 `/W1`：已有显式项 animated_gif:372、libwebm:397、psd_sdk:433、clipper2:447、libraw:544、ufbx:553、fastgltf:575、imgui:623；需补 `target_compile_options(... PRIVATE /W1)` 的纯继承目标 nlohmann_json(:186)、libwebp(:207)、libavif(:320)、opus(:593)、freetype(:635)。
   - ② 再升全局 `:141`。
   - ③ `/W4 + /sdl` 为长期目标，存量规模需一次全量编译清点（§9 G-5）。
4. **PCH**：`target_precompile_headers(fcc ...)`，覆盖 windows.h/d3d11.h/imgui/json 等重头（189 TU，main_dx11 include 126）。前置：`cmake_minimum_required` `:1` 抬到 **3.16**（项目内仅此一处命令；本机 CMake 4.3.3 在 min 3.15 实测亦可 configure+build，抬版是稳妥语义要求）。收益以全量编译时长前后对比衡量。
   - **#2913 序4 实测：已落地**（commit `338160982`）。`src/fcc_pch.h` = windows.h(含 WIN32_LEAN_AND_MEAN/_WIN32_WINNT 0x0A00/NOMINMAX)+shellapi.h+d3d11.h/dxgi.h+wrl/client.h+std 9件+imgui.h+json.hpp（依据直含计数 windows.h 122/imgui.h 42/json.hpp 43/d3d11.h 18）；miniz `.c` 用 genex 排除。同口径全量重编：**无 PCH 83.9~84.8s → 有 PCH 79.7~81.0s（均值 −3.6s / −4.3%）**，BUILD OK、冒烟出图正常。三处必要修正：PCH 路径须绝对（相对→C1083）、LEAN_AND_MEAN 不拉 shellapi（wish_ui ShellExecuteW C3861）、`IMGUI_DEFINE_MATH_OPERATORS` 须先于 imgui.h（imgui_internal C2065）。副作用：per-source `/GS-` 与 PCH 共存新增 2 条 C4652（命令行覆盖 PCH，编译语义不变）。
5. **UNITY_BUILD 单独评估**（不与 PCH 捆绑）：全仓 4 文件共 10 处 `#include "*.cpp/.inc"`（dx11_sky.cpp:711/840/844/849/853/858、dx11_ocean_fft.cpp:38+46 同一 .inc 两次、self_installer.cpp:1795、ucl_hash/HashTables.cpp:3），gl_helpers.cpp 亦为多文件 include → 这些目标须显式 `UNITY_BUILD FALSE`，否则重定义。dx11_sky/dx11_ocean_fft 属并行事务热区。
   - **#2913 序5 实测结论：不开**。合并 TU 后第三方即大量冲突（unity ON、fcc 目标级排除：683 error — LibRaw `utils_libraw.cpp`/`open.cpp` 跨 TU 宏与成员访问崩坏 C2059/C2039、avif_obj 的 libyuv `Abs(int)` C2084 重定义），收益无从谈起；且与 PCH 同口径时长对比为负（见 §9 G-8）。开关与 fcc 排除面已落 CMakeLists（`FCC_UNITY_BUILD`/`FCC_UNITY_BUILD_FCC`，默认 OFF），逐文件 `SKIP_UNITY_BUILD_INCLUSION` 就位；开启前置＝先做符号/宏隔离改造（§3-2 样板抽取 + 3rd vendored 源逐库验证）。
6. **push 积压**：main ahead 93 commits，按功能批次 push。

## 3. P1 — 机械清理

1. **GL 死代码删除（本项目最高风险项：预处理极性）** — ✅ **已完成(#2914 序6)**：极性栈脚本 `temp/gl_dead_scan.py`（三态 Kleene，可判定条件 250 / 死体 1219 行 / 有死体文件 29）→ `--apply` 删除 1810 行；`temp/gl_delete_verify.py` 证 65 文件与「HEAD−计划区间」逐字节一致、`contour_fit_gpu.cpp` DX11 主体 1741 行 md5 未变；复扫死体=0。存活符号 `g_maxTextureSize/g_pixelBuffer/g_fboW/g_fboH` → `src/tex_limits.h`（C++17 inline；`ensureFBO/initFBOFuncs/g_fbo/myGl*` 随死支消失，零活引用），10 个 include 点改头或移除，`gl_helpers.cpp/h` 出构建删除；`struct GLTexture` → `TexCacheEntry`（5 文件 30 处）；文档同步 `render_backend.h:5`、本文 §1/§3-1、`docs/dev-begin.md`、`docs/dx11-glsl2hlsl-spec.md`。
   - `#ifdef/#if defined(FCC_USE_DX11)` → `#else` 体是死支；`#ifndef/#if !defined(FCC_USE_DX11)` → **正文**是死支。
   - **禁删区**：`contour_fit_gpu.cpp:55-1801` 是 `#else // FCC_USE_DX11` 的 DX11 活体（该文件只有 :43-54 的 9 行 GL stub）；不可判定条件（`_WIN32`、`FCC_HAS_FASTGLTF`、`FCC_HAS_LIBRAW`）的 `#else` 不是死支（gltf_model.cpp 916 行属此类）。执行前必须先跑极性栈脚本取当轮清单。
   - 删除前置：`gl_helpers.h` 被 10 个源 include（main_dx11:22、overlay_rpc:58、platform_win32:9、preloader:9、renderer:16、screenshot_tool:17、settings_ui:100、texture_cache.cpp:9、particle/particle_ui:13、plugins/plugin_host:12）；其中存活符号 `g_maxTextureSize`(9/6 真在用)、`g_pixelBuffer`(13/5)、`g_fboW/g_fboH`(16/6)、`g_fbo`(10/3)、`ensureFBO`(5/3)、`initFBOFuncs`(4/2) → 先迁到非 GL 头（如 `tex_limits.h`），再删 include，最后从 `CMakeLists.txt:1107-1108` 移除并删 gl_helpers.cpp(180)/h(68)。
   - `texture_cache.h:18-26/:37 struct GLTexture` 是运行时真实类型（texture_cache.cpp:860）→ **改名** `TexCacheEntry` 并同步引用（改名，非删除）。
   - 文档同步：`render_backend.h:5`、`ci.yml:8`+`:76`、`docs/dev-begin.md:24/39/40`、`docs/dx11-glsl2hlsl-spec.md:12`。
2. **重复样板抽取**：后台编译五件套 `tryBeginBgCompile/endBgCompile/compileShadersBg/adoptShaders/precompileShaders` 在 8~9 文件对称重复（dx11_sky/ocean/ornament/sway/ripples/ocean_fft(+_impl.inc)/contour_fit_gpu/softbody_gpu_dx11）→ `shader_build_boilerplate.h`；music/video 面板 9 个 helper（setPanelResident/fmtTime/cIc/cIcHi/cHov/cAct/iconBtn/seekBar/volTri）→ `media_panel_common.h`。
3. **I/O 返回值**：先补候选下界 24/13（lua_plugin 5、editor 4、log 3、dx11_context 2、fpk 2），精确候选需 AST。
4. **COM 治理（约定 + 试点，不搞全量改造）**：DX11 渲染域 ComPtr=0，无既有约定与 include。① 定封装规范（`Microsoft::WRL::ComPtr` 或自建）与 include 位置；② 新增接口局部试点；③ 对裸 `ID3D11*` top 文件只做 AddRef/Release **配对审计**，并在 debug-server 暴露资源计数。
5. **extern "C" 收拢**：`main_dx11.cpp:127-143` 手工声明的 8 个 dx11 纹理接口 → `dx11_texture_api.h`，与 render_backend_dx11.cpp 同源。
6. **注释噪声**：4,811 行含工单号。`#NNNN` 是溯源惯例不可全删；规则改为新增注释只说明当前含义、每机制块保留一行指令号；清理只在无未提交改动的文件逐文件小步提交。
7. **仓库卫生**：根目录游离 `6度阈/`（未被 .gitignore 覆盖）删除并补 ignore；`temp/` 加保留最近 N 天的清理脚本。

## 4. P2 — 并发正确性（先于性能）

1. **锁层级表落地**：实测嵌套为 `g_textureMutex → g_texMutex3D → g_pixelMutex`（texture_cache.cpp :644→:370/:374、:291-379 体内）。全仓文档化顺序（texture → tex3D → pixel → plugin → particle）并逐点核对反向嵌套防 ABBA。lua renderDrawCallback `try_lock_for` 防互等保留（lua_plugin try_lock 6 处；全仓 try_lock* 8/3）。
2. **契约固化优于新增机制**：`evictTextures`(texture_cache.cpp:291-379) 依赖调用方持锁（:644→:646、:719→:721、:867→:869）但无文档无断言 → 改名 `evictTexturesLocked` + assert/debug-server 断言。**真实竞态**：`invalidateTexture`(:413-450) 在 :437-440 find/erase `g_textureCache` 未持锁，唯一外部调用者 `photo_editor/editor.cpp:3080`（退出编辑器）不持锁，与后台上传/驱逐线程构成竞态窗口 → 补锁。
3. **detach 生命周期审计**：101 处逐点判定"退出期是否访问已析构对象"，优先 plugin/media/texture 三域；随后抽 `worker_pool.h`（固定 N worker + 队列 + 命名生命周期 + 退出 join），先消灭 detach 再谈并池。
4. **主线程禁阻塞守护**：debug-server watchdog 增加"主线程同步等待超阈值告警"语义（设施已有）。
5. `g_texMutex3D` / `g_texCache3D` 需核实是否零消费者死设施（§9）。

## 5. P2 — 性能（度量先行）

1. **配置序列化 diff 化**：机制为 `settingsSave()`(:2171-2176) 置脏 → `settingsTick()`(:2323-2336，由 renderer.cpp:3603 每帧调用) 距上次 ≥500ms(:2330) 才调 `settingsSaveNow()`(:2179-2200)：`updateGlobalPhysicsDefaults()` + `settingsCollectPresetsAndKeybinds()` + `configToJson()` 全量 merge(500+ key) + `dump(2)` 同步写盘(:2197)。`settingsFlushPending()`(:2471-2492) 是退出专用快写(:2489 `dump(-1)`)。优化：`settingsSaveNow` 维护上次快照做 diff，无变化跳过 dump（与 §2-2 同改动点）。验收计数：`settingsTick()` 返回 true 即"本帧写盘"。
2. **空闲：审计与度量，不是新建机制**——三层门控已存在：`main_dx11.cpp:6376-6381 sceneSigStatic`（帧签名 + `aq::effectsDisabled()` + `dx11ScreenStatic()`）→ :6388-6405 休眠（唤醒清单含 pendingEnterEditor、`dx11FastPresentOwed()`、缩略图 pending、slideshow、deferredNavigate、截图请求）→ `sleep_for(500µs)+continue`；`:6660-6667 doRender = dx11RenderDue(frameContentChanged) && !desktopWallpaperFullyCovered()`；wid 合成期 1ms 醒帧；`aq::setContentCapFps()`。待办：①唤醒条件完备性审计（新功能是否都进清单）；②空闲态 CPU% / gpuprof pass 基线（G-6）。
3. **Sleep → 事件化（依赖上一项基线）**：146/47，top video_player 25、main_dx11 12、model_rpc 9、plugin_host 9。已有事件链 `media_api.h:275 frameEvent()` ← `mpv_plugin_impl.cpp:1855` ← `video_player.h:91`，消费点 `main_dx11.cpp:9680`、`env.cpp:608`；全仓 condition_variable 23 文件。做法：区分"真等待外部事件"（改 handle/event）与"退出收尾固定延时"（保留）；推广到 plugin_host/model_rpc 宿主-插件等待路径。
4. **纹理锁优化**：先按 §4-2 度量真实竞争（复用 `gpuprof` 与 texture_cache.cpp:877 `msEvict>100ms` 告警），再评估分片锁；seqlock 不适用 map 原地 erase。
5. **嵌入式数据外置**：sky_star_table.inc 9,071、sky_named_stars.inc 1,546、particle/fish_mesh_data.h 2,463 → 二进制资源（fpk/运行时加载），保留 gen 期校验。
6. **gpuprof 暴露既有数据**：接入点已在 main_dx11.cpp:6707 `gpuprof::frameBegin()`；在 debug-server 增加 pass 级聚合端点（默认关闭零开销），供 §5-2/§5-4 决策。
7. **着色器同名文件不可合并**：根与 `type/` 同名 6 个（cs_emit_bird/fire/fish/fw/snow/spark.hlsl）是互补结构——根版本 17-23 行宿主壳（`#define EMIT_HOST` + `numthreads` + include base/gate/mid/post + `type/cs_emit_X.hlsl`），`type/` 版本是被包含的实现体且无入口；src 只加载根路径（particle_system_dx11.cpp:563-568、:4778-4783）。约定：新增类型走 include 复用，不复制壳。

## 6. P1 — 结构拆分（实测榜，等并行事务收敛后分批）

跨度 = 末行−首行+1。拆分前先重新锚定唯一收尾行（并行改动会使行号漂移）。

| 位置 | 跨度 | 拆分 |
|---|---|---|
| `main_dx11.cpp:1744 mainImpl` | 8004（收尾行 :9747；文件 10,060 行） | `startup.cpp`（参数/安装/预热/WARP 先行）、`frame_pre.cpp`、`frame_render.cpp`、`frame_input.cpp`、`frame_diag.cpp`；主循环保留调度骨架，**不动 doRender 主链**（静态门控全在此链） |
| `particle/particle_registry.cpp:1340 rpcParticle` | 2,544 | 按 op 族拆出 `particle_rpc.cpp` + 数据驱动分发表（与 §7-1 同批） |
| `settings_ui.cpp:4652 renderSettingsWindow` | 2,473 | 各设置页 `renderXxxTab()`；`configToJson/jsonToConfig`(jsonToConfig@1296, 652) → `config_serialize.cpp` |
| `particle/particle_ui.cpp:2886 renderUI` | 2,334 | 按类别面板拆，并与 registry 元数据合并（§7-4） |
| `input_handler.cpp:3306 processMouse` | 2,116 | hover/拖动/水波/粒子交互各成函数；`dispatchUIAction@1464`(853) 同批；键位归 keybind_system |
| `editor_rpc.cpp:332 rpcEditor` | 1,864 | 按图层/曲线/导出/画笔子域分文件 |
| `photo_editor/editor_ui.cpp:7484 handleCanvasInteraction` | 1,643 | UI 区块函数化（`renderLeftPanel@5337` 1,132、`renderRightPanel@6778` 616）；工具下沉 `editor_ui_util.h` |
| `particle/particle_system_dx11_render.cpp:1630 render` | 1,625 | 按 pass 拆（emit/phys/draw/post），pass 列表数据驱动 |
| `renderer.cpp:2307 renderFrame` | 1,450 | 按阶段拆（导航/预加载/覆盖层/上屏）；`exifReadBackground@1855` 仅 174，不必拆 |
| `particle/particle_system_dx11.cpp:3294 update` | 1,440 | 按模拟阶段拆（步进/碰撞/回收/发射） |
| `settings_ui.cpp:2990 renderContextMenu` | 1,340 | 菜单项表化 |
| `dx11_sky.cpp:3443 frame` | 1,290 | 按 sky pass 拆（等 #2899/#2908 收敛） |
| `music_control_panel.cpp:549` / `video_control_panel.cpp:449` | 1,570 / 1,043 | 区块函数化 + `media_panel_common.h`（§3-2） |
| `plugins/video_player.cpp:1055 renderThreadFunc` | 1,028 | 拆状态机小函数（decode→scale→submit），便于单测 |
| `dx11_context.cpp:4519 dx11Present` / `dx11Init@1949` | 663 / 364 | Present 拆合成 / DComp 提交 / 诊断计时 |

验收：纯搬运 `git diff --stat`；`build.bat`（非主分支）或 `install.bat`（主分支）；debug-server 冒烟 + `--exit-sec 5` 固定回归集（启动出图、切图、粒子开关、编辑器进出）；gpuprof pass 计数一致。

## 7. P3 — 架构演进（渐进，不重写）

1. **RPC**：已按域拆分（editor_rpc 2,197 / model_rpc 1,621 / overlay_rpc 1,067 / net_rpc 881 / fbx_rpc 809 / engine/engine_rpc 389 / video_rpc 247 / media_rpc 154），剩 `fcc_rpc.cpp` 2,391 分发壳；配合 §6 把 rpcParticle 拆出。
2. **env**：`env.cpp:250 initBuiltins`（579）按域 `registerXxxFields()` + 数据驱动表。
3. **插件 ABI**：`FccHostApi`(fcc_plugin_api.h:160) 262 函数指针 + 23 非指针字段；`FccVideoPluginFuncs@1027` 45、`FccImageProc@1089` 16、`FccFileFormat@1127` 12、`FccDisplay@1174` 3、`FccPhysics@1188` 4。沿已有 struct 边界按子域分组（config/ui/input/media…），保持 append-only，v38+ 只追加不重排。
4. **particle_ui 数据驱动**：面板由 registry 元数据生成（枚举含已删除的 CloudMist/Splash/Bubble 兼容槽）。
5. **g_viewer → engine WorldTree**（src/engine 14 文件 / 1,878 行：object/class_db/node/world_tree/ui_node/engine_rpc + tests/engine）：① main_dx11 帧内引用改局部快照/访问器；② editor_ui(133)/platform_win32(101) 分域；③ plugins/particle 迁入 WorldTree。每域迁移附单测与冒烟清单；新代码禁止新增 `g_viewer` 直接引用。

## 8. 测试与 CI 接线

- tests/* 为独立 main，依赖闭包只有各自头 + STL，**无 d3d11/imgui/render_backend/dx11_ 依赖**（compat.c→compat.h/fcp_str.h/image_meta.h；engine_tests.cpp→engine.h；i18n_tests.cpp→i18n.h；log_tests.cpp→log.h；updater.c→updater.h；selfinst→gen_seg_drive.h；crash.c→crash_report.h）→ 可脱离 GPU/主程序编译（engine tests 与 i18n key parity 3,656 keys×6 语言已实测直编通过）。
- 新增 `fcc_tests` CMake target（`enable_testing/add_test`），优先纳入 i18n parity 与 engine tests；install.bat 加前置全量测试。
- `tests/pay/` 属付费域（LICENSE 保护），不纳入重构与 CI 建议。
- 纯逻辑单测扩展：image_ops、curve、str_convert/text_encoding、cache_paths、fcp_format、fpk、particle 参数归一化（legacyCloudMistSvToSmoke 等映射表）。
- 冒烟回归集：debug-server + `--exit-sec 5`（启动出图、切图、粒子开关、编辑器进出），供 CI 与拆分验收复用。

## 9. 待实测项与前置条件

| 项 | 内容 | 前置 |
|---|---|---|
| G-5 | `/W3`/`/W4` 存量警告规模清点（定 `/wd` 白名单） | 需一次全量编译，且 §2-3① 已把 3rd 钉回 /W1。**#2913 序3 已清 /W3**：/W1 唯一实例 3 → /W3 唯一实例 286（+283）；类别 C4996×187(CRT POSIX 弃用)、C4244×76/C4267×9/C4305×6/C4309×2(窄化转换)、C4101×3/C4102×1；3rd 桶 17 = vendored 头随主目标 TU 编译(nanosvg.h/nanosvgrast.h/backward.hpp/stb_image_write.h) + C4005×2(level-1，升档前已有)；钉回目标自身零 /W3 噪声。/W4 与豁免白名单决策仍待做 |
| G-6 | 空闲态 CPU% / gpuprof pass 基线、唤醒延迟 | debug-server + `--exit-sec 5`；是 §5-3 事件化的验收基准 |
| G-7 | 3rd 预编译库 COFF 是否含 `/GL`（`dumpbin /directives`） | LTCG 前置之一；另需 crash_to_callstack Release 符号化回归 + exe 体积/链接时长对比，三项全过才开 `/GL+/LTCG` |
| G-8 | UNITY_BUILD 实测（#2913 序5，PCH 已开，同口径全量重编）：unity OFF+PCH 均值 80.4s(79.7/81.0)；unity ON + fcc 目标级排除 → **errC=683**（LibRaw `utils_libraw.cpp/open.cpp/init_close_utils.cpp` 跨 TU 宏与成员访问 C2059/C2143/C2039、avif_obj 的 libyuv `Abs(int)` C2084）；unity ON + 仅 fcc 参与（第三方/工具全排除）→ **errC=265** 全在 fcc（`ptex::makeTex` ×procedural_textures3/4/5、`particles::PI/pushTri/clampf01`、匿名 ns `uploadCb/updSub/readRangeDX/createCb/psrcCopy/fireWindFactorFromEmitters`、music/video 面板 file-scope `s_alpha/s_lastMX/s_pX/s_loopMode…`）。两次均无时长可比；探针证实 VS18+CMake4.3.3 确实合并 TU（`CMakeFiles/<t>.dir/Unity/unity_0_cxx.cxx`+C2084） | 开启前置：§3-2 样板抽取 + fcc file-scope/匿名 ns 重名清理 + 3rd 逐库符号隔离；重测按「PCH 轮 vs PCH+unity 轮」分开计量（开关 `FCC_UNITY_BUILD`/`FCC_UNITY_BUILD_FCC`，默认 OFF） |
| — | `g_texMutex3D`/`g_texCache3D` 是否零消费者死设施 | 静态引用清点即可 |
| — | `g_*` 可变集合、fopen 无判定精确候选 | 需 AST 级脚本 |

编译错峰：并行事务在改 sky/ocean/particle（#2899/#2905/#2908），编译前检查 `build\Release` 文件锁（LNK1104）；开工先 `git status --short` 核对冲突面。

## 10. 合规与不改动项

- `src/pay/`、`tools/paycrypt`：*.enc 密文模块受《用户协议》保护，不审查、不重构；明文侧 pay_stub.h 契约保持现状。
- `3rd/` 与 `src/ucl_hash/`（VENDOR 上游）不重构。
- 临时产物只进 `temp/`、`build_*/`；测试必带 `--exit-sec 5`；禁止直接调用 cmake（用 build.bat / install.bat）；禁止 PowerShell。

## 11. 执行顺序

| # | 项 | 引用 | 验收 |
|---|---|---|---|
| 1 | CI yml：`branches:[main]` + 硬门禁 + GL4.3 注释清理 | §2-1 | **已完成(#2912 `eea41c79f`)**：main push 自动出红/绿；注入失败必须红 |
| 2 | `catch(...)` 补日志（mpv→settings_ui→curve）+ settingsSaveNow 分层捕获与 diff 化 | §2-2、§5-1 | **已完成(#2912 `7a9d03730`)**：热点空体归零 60 处；同值置脏跳过写盘（mtime/md5 不变）、异值必写 |
| 3 | 3rd 钉 `/W1` → 全局 `/W3` | §2-3 | **已完成(#2913 `2a2635798`)**：`fcc_pin_warning_level()` 剔继承再钉唯一级别（D9025=0）；3rd/插件实测 Level1；偏差＝nlohmann_json INTERFACE 无 TU 不钉 |
| 4 | PCH（`CMakeLists:1` min→3.16） | §2-4 | **已完成(#2913 `338160982`)**：同口径全量重编 83.9~84.8s → 79.7~81.0s（−4.3%）；冒烟出图正常 |
| 5 | UNITY_BUILD 单独试跑（4 文件显式 FALSE） | §2-5 | **已完成(#2913)=不开**：unity ON 两种形态分别 683/265 error（3rd 与 fcc 符号冲突，见 §9 G-8），无收益可测；开关+4 文件排除面已落 CMakeLists，默认 OFF |
| 6 | GL 死代码清理（先跑极性栈脚本 + 存活符号迁移 + 文档同步） | §3-1 | **已完成(#2914)**：死体 1219 行清零、共删 1810 行、`contour_fit_gpu.cpp` DX11 主体 md5 未变；gl_helpers 出构建、GLTexture→TexCacheEntry、文档同步 |
| 7 | 并发契约：invalidateTexture 补锁、`*Locked`+断言、锁序表、detach 审计 | §4 | debug-server 断言零触发；新增并发单测 |
| 8 | 样板抽取 + I/O 补判定 + ComPtr 约定试点 + extern C 收拢 + 注释与仓库卫生 | §3-2~7 | 纯搬运 diff；行数下降可量化；冒烟一致 |
| 9 | **度量基线先行**：空闲 CPU/pass、锁竞争、gpuprof 端点、唤醒完备性审计 | §5-2/4/6、G-6 | 取得前后对比数据（后续行为改动的准入条件） |
| 10 | Sleep→事件化（依序 9 基线） | §5-3 | 空闲 CPU% 与唤醒延迟对比；固定收尾延时不误改 |
| 11 | mainImpl 等巨型函数拆分（先 startup/frame_diag/frame_input，不动 doRender） | §6 | 纯搬运 + `--exit-sec 5` 回归集 + pass 计数一致 |
| 12 | 测试接线：CTest target + install.bat 前置 + 单测扩展 | §8 | install.bat 前置测试全绿 |
| 13 | CI test job 改跑真实入口（依赖序 12） | §2-1、§8 | test job 跑真实存在的入口且失败即红 |
| 14 | 架构演进：fcc_rpc 壳收尾、particle_rpc 拆出、env 表化、ABI 分组、particle_ui 数据驱动 | §7 | RPC 回归（plugin.list / env 全字段可读写）；ABI 只追加 |
| 15 | g_viewer → WorldTree 渐进迁移（长期） | §7-5 | 每域迁移附单测与冒烟清单 |

---

## 12. 执行进展（截至 2026-11-29）

- **分支与合并**：序1~序6 在 worktree `D:/work/worktrees/refine1`（分支 refine1，从 `c84087178` 分出）执行；已 `git merge --no-ff refine1` 回 main = **merge commit `caada2045`**（80 files，+396/−2002；`particle_system_dx11.cpp` / `particle_ui.cpp` 由 ort 自动合并，无冲突）。
- **落地提交链**：`eea41c79f` 序1 CI → `7a9d03730` 序2 吞异常补日志 + settingsSaveNow diff 化 → `2a2635798` 序3 全局 /W3 + 第三方钉回 /W1 → `338160982` 序4 PCH（`src/fcc_pch.h`，min→3.16）→ `496148a14` 序5 UNITY_BUILD 结论=不开 → `629908ec3` 序6 GL 死代码清理（新建 `src/tex_limits.h`、删 `gl_helpers.cpp/h`、`GLTexture→TexCacheEntry`）→ `0fbff3e9e` 文档校正。
- **合并后 main 验收**：`install.bat` exit 0 —— configure 9.5s、PCH 生效（cmake_pch.cxx）、**无 error**、警告仅 /W3 存量类别（C4996/C4244/C4267/C4305/C4309/C4101/C4102）+ C4652×2（`/GS-` 源与 PCH 共存，预期内）；res.fpk 重打包、`fcc-setup-0.38.472-x64.exe` 签名并静默安装。运行 `build\Release\fcc.exe --debug-server --exit-sec 20`：`[帧率] mode=image fps=250 avgMs≈4.07 pres≈3.27`、粒子 `initDone=1 stage=4`、`[GPU Prof] gpu≈3.91ms part≈3.01 composite≈0.20`、正常到期退出 exitCode=0。
- **指导文档同步**：`docs/dev-begin.md` 已补入产物目录事实（RelWithDebInfo → `build_RelWithDebInfo\RelWithDebInfo\`）、PCH、警告级别规范、UNITY_BUILD 默认 OFF、`tex_limits.h`/`TexCacheEntry` 位置，以及编码规范（禁空体 `catch(...)`、日志走 `LOGD/LOGI/LOGW`、配置写盘机制与 diff 化、CI 硬门禁预期、不再写 GL 分支及预处理极性陷阱）。
- **待做**：序7~15（并发契约、样板抽取 + I/O + ComPtr 约定、度量基线 G-6、Sleep 事件化、mainImpl 等拆分、测试接线 CTest、CI 真实入口、架构演进、g_viewer→WorldTree）；实测遗留 G-5（/W3 存量修复与 /W4+/sdl 清点）、G-7（`dumpbin` 查 3rd 是否含 `/GL`，LTCG 前置三项之一）。

