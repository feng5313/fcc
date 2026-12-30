# fcc 优化计划 refine4

基准：HEAD `0fbe9d474`（2026-12-29）；输入 = 事务后的增量源码研读（refine3 二十二项完成后余量盘点）。与 refine3 衔接：§9 进度表所列项 1~22 已完成（三批 #3292~#3343），refine2 §8 完成项亦排除；本文只收 **refine 三批未覆盖/复核未修的存量**，不重复投资。派单纪律沿用 Z1 教训（refine3 §11）：先查本文 §9 表 + git log 防重复劳动。

统计口径：行数为 `\n` 计数；引用数为 grep 实测（排除 src/pay 付费体系）。

## 1. 复核发现：refine3 声称完成但代码复核未修的残留

refine3 §10/§11 进度表自述项 1~22 全部完成，但以下三处逐行复核与进度表不符——列此防后续误判「已修复」：

1. **svg_anim paced dists[64] 消费循环越界仍在**（refine3 §2 项7 补收条目声称已收）：`src/svg_anim.cpp:1181-1185` 填充循环有 `i < segs && i < 64` 上限，消费循环 `for (int i = 0; i < segs; i++)` 无上限——键数 >65 时读 `dists[64..segs)` 未初始化栈内存，**崩溃级 UB**。且附带静默缺陷：`segs > 64` 时 `total` 只累加前 64 段距离，paced 插值语义本身失真（不崩也错）。修法二选一但两端必须一致：填充/消费统一 clamp 到 64（键数 >65 的 paced 轨道降级为前 64 段等速），或 `std::vector<float> dists(segs)` 动态化。验收：单测补 >65 键 paced 用例（tests/svg_anim 已有目标可扩展）。
2. **mainThreadSync 空响应防护缺口**（refine3 §2 项7 补收条目声称已补）：`src/editor_rpc.cpp` 实测 `contains("error")` 30 处、`is_null()` 防护 33 处，但两者非一一对应（防护含 info 路径等）——须逐点配对审计而非按计数判断。同型分布：particle_artifacts.cpp 10 处、particle_import.cpp 3 处、overlay_rpc.cpp 2 处。方案：抽公共 `rpcCheckMainThreadResult(json&)`（busy/超时返回 null 统一转错误码），全域替换。验收：注入 busy 场景 RPC 不再误判成功。
3. **sky 未接入 shader_build_boilerplate**（refine3 §3 项12 备注「sky 留后续批次 #3158」）：`dx11_sky.cpp:3450 kickBgCompile` 为组内自实现，未用 `shader_build_boilerplate.h` 的 Gate/triedGen 样板（grep 全文件无 shaderbg 引用）。sky 为活跃热区（#4198 OCPS 事务进行中），**本项挂起，等 #4198 收敛后随域迁移批次执行**，防止行号漂移与热区冲突。

## 2. P0 — 正确性批次（~1~1.5 人日）

1. **svg_anim paced 越界**（0.5d）：见 §1.1。崩溃级，最高优先。验收：>65 键 paced 单测 + 冒烟。
2. **插件回调直写 g_viewer 跨线程裸写**（0.5d）：`src/plugins/plugin_host.cpp:344-412` 共 14 个 `cb_viewer_*` 回调裸读/裸写 `g_viewer`（set_scale:345、set_scale_direct:346、set_rotation:407、get_screen_size:408、get_current_source:411 返回 `c_str()` 指针逃逸等），而同文件输入回调（:693 起）全部经 `fcc::mainThreadPost` 路由。线程现实：lua_plugin 采用 worker 线程独占 g_L 模型（lua_plugin.cpp:188-192 注释自述），worker 上下文执行任务时 lua 脚本调 `viewer_set_scale/offset/rotation` 即非主线程裸写非原子字段；`viewer_get_current_source` 返回的 `const char*` 指向 `g_viewer.currentSource` 内部，主线程翻页换图即悬垂。**方案分两类**：(a) 纯 setter 类（set_scale/scale_direct/offset/rotation/dragging/navigate）→ 回调体改 `mainThreadPost` 转发；(b) getter 类（get_scale/get_offset/get_screen_size/get_image_size/get_current_source）→ 无法异步返回，改为回调内即时读 + 在 fcc_plugin_api.h 注释显式声明「仅主线程调用」（与 refine3 项5 poll_thumbnail 线程约定显式化同批思路），lua 绑定层若从 worker 调用则加线程断言/日志。同批：`fcc_plugin_api.h` viewer 段补线程约定注释块（当前 :288-300 零注释）。验收：build 零新警告 + lua 脚本 worker 内调 viewer_set_scale 冒烟（日志确认经主线程落地）。
3. **s_fsPwPx 只扩不缩**（10min）：`src/main_dx11.cpp:1680,1902-1905` `new uint8_t[fsNeed]` 峰值常驻全程不释放。改 `std::vector<uint8_t>` 尺寸不变不复配。验收：build。

## 3. P1 — 常量与诊断收敛（零风险机械批次，~1~1.5 人日）

4. **PI 常量单源化**（0.5d）：`3.14159265f`/`3.1415926` 全仓实测 **184 处**（dx11_sky/dx11_ripples/dx11_ocean/svg_anim/renderer 等）。`src/fbx_math.h:15` 已有 `kPi = 3.14159265358979f`，但 fbx_math.h 语义域不符（FBX 数学）。方案：新建 `src/math_const.h`（constexpr kPi/kInvPi/kTwoPi/kHalfPi/kDeg2Rad + radians/degrees inline，值与 fbx_math.h 一致；fbx_math.h 改 include 或保持独立注明单源）。**精度注记**：现有字面量 3.14159265f(float) 与 kPi(float 截断) 相同，替换零数值差异；纯搬运可 diff 核验。实施用 clang-tidy 或脚本分批替换 + grep 归零验收。
5. **诊断 getenv 集中注册**（0.5d）：实测 19 处 `getenv`（particle_system_dx11 FCC_UPDPDBG/CSFORCE/PHYS_SKIP、particle_ui FCC_UPDGPU/UPDGPUF、gpu_profiler FCC_PROFDBG、dx11_ripples trace 等），形态均已是 `static const bool = []{getenv()}()` 一次性，非热路径债——但违反 refine1「诊断 env 开关集中注册到 Env」规矩。方案：新建 `src/diag_flags.h`（或收编进 Env）统一声明/求值，各 TU 改 include；顺带为全部诊断开关提供一次性总关断 env。验收：build + 各诊断 env 打开后行为不变。
6. **atof→from_chars 渐进**（0.5d 起步，余量随文件维护）：实测 `atof` **92 处**（renderer 20、compat 18、image_decoder 16、svg_anim 11、editor 9、fcp_format 7）。svg_anim 为每帧解析路径优先；`.substr()` 674 处量太大不整批动，只在 touched 文件顺手换 string_view。验收：数值对拍（from_chars 尾指针 vs atof）。

## 4. P2 — 性能（度量先行，基线=docs/perf-baseline.md）

7. **sRGB 硬件 SRV 评估**（0.5d，**仅评估**）：全仓 `UNORM_SRGB` = 0，但色彩管线为**有意手工 pow(2.2)/pow(1/2.2) 设计**（ps.hlsl:123 显示域→线性、composite_exit_ps.hlsl HDR/LDR 双模式、dx11_context.cpp:5814 hdrLinToDisp01 回读侧）——不是遗漏而是架构选择，硬件 sRGB 改造牵动面 = 所有图片 SRV 创建点 + shader 内解码分支 + 回读标定三处联动。**结论：本轮不做改造**，仅在 perf-baseline 框架下实测手工 pow 的成本占比（gpuprof 采样段归因），若 <0.5ms/帧则永久关闭此项，把结论记回本节防后人重提。验收：评估报告（数据）归档，无代码改动。
8. **editor_ui g_viewer 域迁移**（1~2d，避让并发编辑）：g_viewer 全仓 1314 处引用（84 文件），头部：editor_ui.cpp 207、image_ops.cpp 92、plugin_host.cpp 78、platform_win32.cpp 73、editor.cpp 73。按域渐进经 `viewer_access.h` 分域访问器迁入（试点 cursor_cross → /world/ui/cross 模式）。**顺序：image_ops → platform_win32 → editor 域**；editor_ui.cpp 放最后（refine2 项7 曾受 #3207 并发编辑教训，合并前必须 rebase 重锚）。新代码零新增直引由 CI/评审守门。验收：逐域迁移 diff 纯搬运核验 + 冒烟。

## 5. P3 — 结构（避让活跃热区）

9. **sky/weather 域 viewer_access 迁移 + shaderbg 接入**（1~2d，**挂起等 #4198 收敛**）：裸 `extern ViewerState` 8 文件（dx11_sky/ripples/sway/ornament + weather_panel/weather_system + env.cpp 注释）；dx11_sky.cpp:85-95 每帧从 g_viewer 现读 9 字段拼 ImageXform = 域访问器标准形态。sky 活跃（#4198 OCPS）期间只做 weather 域先行。shaderbg 接入见 §1.3。验收：ImageXform 快照一致性 + 视觉对照。
10. **巨型函数余量榜**（渐进）：editor_ui.cpp 15085 行、editor.cpp 12183、settings_ui.cpp 9194、particle_ui.cpp 8094、main_dx11.cpp 7535、dx11_context.cpp 7362、renderer.cpp 7269、video_player.cpp 7025。renderUI/update/renderFrame/frame(sky) 四大件已拆（refine3 §9-19），本榜为文件级余量——拆分粒度按 refine3 惯例「域函数 + 纯搬运 + verify diff」。#3114 规矩（>500 行函数禁尾追加）继续守门。

## 6. 合规与不做清单

- 不做：不重写；不开 UNITY_BUILD/LTCG（refine2 §6 结论沿用）；sky 域改动避让 #4198 活跃事务。
- 不动：`src/pay/`、`tools/paycrypt`（LICENSE 保护，AI 协作协议见 src/pay/pay_stub.h 文件头）；`3rd/`、`src/ucl_hash/`（vendored）。
- sRGB 硬件 SRV：本轮仅评估（§4.7），无数据不改造。
- 规范：临时产物只进 temp/、build_*/；测试必带 --exit-sec 5；禁直接 cmake（build.bat/install.bat）；禁 PowerShell；禁新增 g_viewer 直引（viewer_access.h）；禁往 >500 行函数尾追加（#3114）。

## 7. 验收规范（全局）

沿用 refine3 §8：每子事务独立分支 --no-ff 合并；合并后 install.bat 零新警告 + CTest 全绿 + 冒烟（纯色图 --exit-sec 5 exit0 + 对应域 RPC 验证）；纯搬运项附 diff 逐块核对（#3327 丢色板教训）；性能项附 perf-baseline 同口径前后对比。

## 8. 执行顺序

P0（项1~3，1.5d）→ P1（项4~6，1.5d）→ P2 项7 评估（0.5d）→ P2 项8 域迁移（2d，可并行准备）→ P3（挂起项等 #4198）。合计 ~5.5 人日（不含挂起项）。

## 9. 执行进度表

| 项 | 内容 | 工时 | 状态 |
|---|---|---|---|
| 1 | svg_anim paced dists 越界修复+单测 | 0.5d | ✅ 填充/消费统一 clamp 到 64 段（>65 键降级为前 64 段等速）；tests/svg_anim 补 70 键 paced 用例（32 项全绿） |
| 2 | 插件 cb_viewer 回调线程路由改造 | 0.5d | ✅ 9 个 set_*/navigate/inject 写路径经 fcc::mainThreadPost 编组主线程；getter 保持即时读并在 fcc_plugin_api.h viewer 段注释「仅主线程调用」约定与 get_current_source 悬垂风险 |
| 3 | s_fsPwPx → vector | 10min | ✅ std::vector<uint8_t> + assign，保留只扩不缩语义（尺寸不变不复配） |
| 4 | PI 常量单源化（math_const.h） | 0.5d | ✅ 新建 math_const.h（kPi/kInvPi/kTwoPi/kHalfPi/kDeg2Rad + radians/degrees + 顶层别名）；184 处字面量替换完毕，src（除 pay/3rd 与 3 处 M_PI shim 宏）grep 归零，数值零差异 |
| 5 | 诊断 getenv 集中（diag_flags.h/Env） | 0.5d | ✅ 新建 diag_flags.h 集中 6 个诊断开关（UPDPDBG/CSFORCE/PHYS_SKIP/UPDGPU/UPDGPUF/PROFDBG），一次性 static 求值语义不变；附 FCC_DIAG_OFF 总关断；全仓裸 getenv 归零（诊断类） |
| 6 | atof→from_chars（svg_anim 先行） | 0.5d | ✅ svg_anim.cpp 11 处 atof 改 std::from_chars（numOr0 helper，回退=0 与 atof 对齐）；MSVC 数值对拍 26 例全 MATCH |
| 7 | sRGB 硬件 SRV 成本评估（仅数据） | 0.5d | ⌛ |
| 8 | g_viewer 域迁移（image_ops→platform_win32→editor→editor_ui） | 2d | ⌛ |
| 9 | sky/weather 域迁移+shaderbg（等 #4198） | 1~2d | ⏸挂起 |
| 10 | 文件级余量榜渐进拆分 | 渐进 | ⌛ |