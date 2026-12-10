# fcc 优化计划 refine2

基准：main `bd1b0fc06`（2026-12-09）；行号与计数取 HEAD `04b0915d2`（较基准仅 sky 域 3 文件 +41 行，非 sky 行号不受影响）；§1 基线列 = refine1 基准点 `42e0ae09d`（2026-11-29 提交树）同口径实测值。

统计口径（全文唯一声明）：范围 = src/ 排除 `src/pay/`（LICENSE），后缀 .cpp/.h/.inc；计数 = 字符级剥离注释/字符串（含 raw string）后匹配；dbgPrint、g_viewer 按词边界标识符计；Sleep = `Sleep(` 与 `sleep_for(` 两类合计；空体 catch：strict = 括号内纯空白，loose = 含仅注释体；巨型函数 = 括号配对求跨度（末行−首行+1），括号失配项不计；子域密度 = 大小写不敏感子串；gate 数值 = quality_gate.py 自身口径（.cpp/.h/.hpp/.cc 逐行匹配、豁免 log.h/log.cpp）。

范围：src/、tools/、tests/、scripts/、docs/、CMakeLists.txt、.github。与 refine1（2026-11-29 基准）衔接：序1~6、序12(CI)、序13 已完成；序7~15 部分落地（见 §9）。

## 1. 现状量化（基线 11-29 → 实测 12-09，10 天漂移；行数按 `\n` 计数）

| 指标 | 基线(11-29) | 实测(12-09) | 趋势判读 |
|---|---|---|---|
| src 规模 | 306,285 行/379 文件 | 346,158 行/423 文件 | ⚠ **+39.9K(+13.0%)/10天**，增速远超偿还速度 |
| 最大文件 | — | editor_ui.cpp 14,690、editor.cpp 13,901、settings_ui.cpp 8,708、main_dx11.cpp 8,155、particle_ui.cpp 7,961 | ⚠ photo_editor 域失控膨胀（10 天净 **+17.4K**：+18.9K/−1.6K） |
| 巨型函数 | >500 行 40、>1000 行 16 | >500 行 47、>1000 行 17 | ⚠ 恶化（photo_editor 域 >1000 现存 4 个、净增 2；处置见 #6/#7/#11 榜） |
| 空体 catch | 86 strict / 94 loose | strict 25（.cpp 23 + .inc 2）/ loose 33（含 .inc 5）/ 21 文件 | ✅ 大幅下降（**−71% strict / −65% loose**；gate 双盲区见 P0-2） |
| dbgPrint | 1,729/111 文件 | **1,868/118 文件** | ⚠ **净增 +139(+8.0%)**；gate 现红（1,817 > 基线 1,811，gate 口径见文头） |
| g_viewer 直引 | 2,007/63 文件 | 1,526/64 文件（viewer_access.h 自身 191） | 🔄 **−24%（未过半）**；仍在净新增 → P0-2④ 止损；main 系 811→1 |
| .detach() | 100/49 文件 | 58/25 文件（settings_ui 7、file_association 6） | ✅ 收敛 **−42%**（boilerplate 自身 :55/:72 残留 → #9） |
| Sleep 类 | 144 | 113（Sleep 63 + sleep_for 50） | ✅ 收敛 **−21.5%**（top：mesh_cut_gpu 7、gen_warmup_dx11 5、self_installer_gui.inc 5） |
| /W3 警告 | 286（#2913 序3 时点） | 47（#3134 全量重编实测） | ✅ 降 84% |
| 3rd /GL | 未测 | aom/libaom/lua51/fcc.exe 均无（dumpbin 实测 #3134） | ✅ LTCG 前置数据已取得 |

结论：**质量闸门体系已成熟生效（CI lint 硬门禁+CTest 三项+基线计数制），机械清理类指标全线下行（空体 catch −71%、Sleep −21.5%、detach −42%）；债务增量集中在 photo_editor 域与 dbgPrint 增速（+8.0%），且 g_viewer 直引仍在净新增（P0-2④ 先拦增量）。** 本计划主线：先修闸门盲区与红态（P0），再拆 editor 域（P1），性能改动一律基线先行（P2）。

## 2. P0 — 闸门修复与止损（合计 ~3 人日）

1. **quality_gate 回绿**（0.5h）⌛：当前 gate `dbg_print 1817 > baseline 1811（+6）`，CI push 即红。定位新增 6 处（`python scripts/tests/quality_gate.py --verbose`）迁移 LOGD/LOGI/LOGW；迁 6 处回平 1,811（gate exit 0），当批顺带多迁处再 `--update` 下修基线（P0-2③ 守卫生效后基线只能降）。验收：gate exit 0。
2. **quality_gate 四处补强**（0.5 天）⌛：
   - ① `iter_sources` 后缀加 `.inc`（现仅 .cpp/.h/.hpp/.cc，self_installer_gui.inc 5 处 loose 空 catch 完全在门禁外）；
   - ② `RE_CATCH_EMPTY` 放宽到"仅注释体"（现漏 8 处，loose=33 vs strict=25）；
   - ③ 基线单调守卫：`--update` 拒绝数值上调（只允许下降）；或 CI 增加"基线 json 数值上调即红"检查；
   - ④ **g_viewer 直引计数入 gate**（现 1,526）+ 同款单调基线：10 天增量 editor_ui 130→211（+81）、editor.cpp 43→78（+35）、plugin_host 83→96、settings_ui 81→91——新代码持续违反「新代码禁新增 g_viewer 直引」，存量迁移（#7）追不上增量，闸门先拦增量。
   验收：.inc 与注释体空 catch 计入；手工上调基线被拒；g_viewer 计数上调即红。
3. **测试接线补全**（1~2h，模式现成）⌛：CMakeLists:1749-1786 现仅 i18n_parity/engine_core/i18n_audit 三项。tests/ 下 7 组（compat/crash/crypto/log/selfinst/updater/viewer_geom）均为独立 main、纯 CPU（log 组无 README，其余各组 README 已文档化链接 TU 清单）→ 照抄 :1751-1768 模式补 7× `add_executable+add_test`；`install.bat` 增加安装前置 `ctest --test-dir build -C Release`（置于 build.bat 成功之后、打包之前）。验收：ctest 10 项全绿；install.bat 先测试后安装。此项是 P1 一切拆分工作的回归安全网，**先行**。
4. **空体 catch 清零（33 处含 .inc 5 处）**（1 天）✅：分层处理——`self_installer_gui.inc:1738/:1748` 等带注释的有意容错语义（包内损坏→原样落盘）仅补 `LOGW` 保留语义；`particle_registry`(3)、`particle_import`(3)、`share_program`(3)、`editor`(2) 真漏处修复或分层捕获（`std::exception` → 具体类型，参照 #2912 模式）。完成后基线归 0。验收：gate `catch_empty=0`（P0-2② 补强后）。
5. **isDynamic 死路径整体删除**（0.5 天）⌛：
   - 证据链：`MeshInfo::isDynamic`(render_backend_dx11.cpp:3467) 唯一读取点 :1075；`createDynamicMesh`(:987-997) 内 :996 位置初始化 `true`，但该纯虚接口（render_backend.h:169-176）**全仓零调用者**（editor.cpp:568-573 注释已说明改用 `createQuadMesh()`）→ `m_inputLayoutDyn` 运行期永不绑定；
   - 附带真 bug：两处 lay4f 布局矛盾——创建路径 :3697(R32G32@0+R32G32@8，匹配 4-float stride) vs 热重载路径 :3750(R32G32B32@0+R32G32@8，复制粘贴错误)；死路径内 latent，若复活动态网格+热重载 → position.z=UV 垃圾；
   - 删除范围：render_backend.h:169-176 两纯虚方法、render_backend_dx11.cpp :987-1005/:3467 字段/:3470/:3697-3701/:3738/:3750-3762(newIL4)/:3769/:3774/:305/:1075 引用、editor.cpp:568-573 过时注释。非 sky 文件，与现役 sky 事务 #3144 零冲突。
   验收：build.bat 零错误零新警告；`--exit-sec 5` 冒烟 + 编辑器进出（createQuadMesh 路径）正常。

## 3. P1 — 结构拆分（1~2 周，编辑器域为主战场）

6. **photo_editor 域拆分 · 第一阶段 editor.cpp（13,901 行 → 4 子域文件）**（2~3 天）⌛：
   - 子域密度：stratum 255 处 → 新建 `editor_stratum.cpp`；svgAnim 136 → 并入既有 `src/svg_anim.cpp`(1,466)；crypto 54 → 新建 `fcp_crypto.cpp`（或并入 editor 域）；text 子系统 → 并入既有 `editor_text.cpp`(1,165)；
   - 模式成熟：photo_editor 已有 paint(1,950)/editor_text(1,165)/vector(2,061)/history(619)/code_editor(1,662)/save_dialog(273) 独立文件先例；
   - 前置：建 `editor_internal.h`（EditorState 前置声明 + 内部函数声明，公共符号不动 editor.h）；
   - **严格执行 #3114 规矩**：拆出文件内新功能新建函数/挂分发表，禁止巨型函数尾追加；纯搬运 `git diff --stat` 核验；预期 editor.cpp 降至 10K 行以内。
7. **photo_editor 域拆分 · 第二阶段 editor_ui.cpp（14,690 行）**（3~4 天，紧随 6）⌛：renderLeftPanel@:6764(1,738)/renderRightPanel@:9310(1,691)/handleCanvasInteraction@:11168(1,999) → `editor_ui_panels.cpp` + `editor_ui_canvas.cpp`；**g_viewer 211 处与拆分同批迁 vacc 访问器**（viewer_access.h 分域接口，一次代码移动消除两类债）。验收：拆分纯搬运与 vacc 改写**分批独立提交**——搬运提交 `git diff --stat` 核验、改写提交逐处 diff 核验（改写非纯搬运，不得混提）。
8. **texture_cache 依赖倒挂最小修复**（10 分钟 + build 验证）⌛：:11 softbody_render.h 与 :12 photo_editor/editor.h 在该文件**零符号使用**（全文件 grep 仅 include 行自身）→ 直接删除两个 include；fcp_format.h 保留（:1171/:1255 fcpParseGenBump/GenCurrent 在用）。基础设施层对应用层的依赖倒挂即解，无需"前置声明+窄接口"工程。
9. **dx11_sway 接 shader_build_boilerplate**（0.5 天）⌛：dx11_sway.cpp:1050 手写 kickBgCompile 五件套+detach(:1063) → `Gate+kick` 一行转发；同批把 boilerplate 自身 `.detach()`×2（shader_build_boilerplate.h:55/:72）改 worker_pool 派发（命名线程生命周期，退出可 join）。**dx11_sky(:3437-3653 五件套) 暂缓**——头注释标注 sky/sway 留后续批次迁移，须避让现役事务 #3144 的 sky 域（该域行号随并行提交漂移，动手前重锚定）。
10. **dbgPrint 分批 LOG 宏迁移**（4~5 天，机械两波）⌛：密度榜：**第一梯队 8 文件合计 656**——main_dx11 134、dx11_context 125、editor 108、particle_system_dx11 84、image_decoder 56、video_player 53、image_ops 50、render_backend_dx11 46；**第二梯队 11 文件合计 394**——particle_textures 43、curve 39、avif_hw_mf 37、desktop_wallpaper 37、file_association 37、plugin_host 37、self_installer_gui.inc 35、hot_reload 34、main_startup 34、particle_system_dx11_render 31、shader_manager 30。每文件一批提交+gate 基线下修（P0-2 守卫生效后基线只能降）；非 debug 构建零开销。目标：1,868 → **<900**（需累计迁移 ≥969；两波合计 1,050，完成后余 818）。
11. **巨型函数续拆（>1000 行榜，各 1~2 天）⌛**：#7 已覆盖 editor_ui 域 3 项、#20 覆盖 mainImpl 系；sky frame 1,552@dx11_sky.cpp:4113 暂缓（#3144 热区避让）。剩余 11 项按跨度序：

    | 函数 | 跨度@位置 | 拆法 |
    |---|---|---|
    | renderSettingsWindow | 2,615@settings_ui.cpp:4614 | 按 tab 拆 `renderXxxTab()` |
    | particle_ui::renderUI | 2,328@particle/particle_ui.cpp:3096 | 按类别面板 |
    | processMouse | 2,184@input_handler.cpp:3622 | hover/拖动/水波/粒子交互分函数；`dispatchUIAction` 889@:1694 同批 |
    | ParticleSystem::update | 1,630@particle/particle_system_dx11.cpp:3653 | 按模拟阶段（步进/碰撞/回收/发射） |
    | ParticleSystem::render | 1,620@particle/particle_system_dx11_render.cpp:1638 | 按 pass 拆，pass 列表数据驱动 |
    | renderMusicControlPanel | 1,588@music_control_panel.cpp:282 | 区块函数化 + `media_panel_common.h` |
    | renderFrame | 1,546@renderer.cpp:2809 | 按阶段拆（导航/预加载/覆盖层/上屏） |
    | renderContextMenu | 1,387@settings_ui.cpp:2890 | 菜单项表化 |
    | ensureEditorInitialized | 1,369@photo_editor/editor.cpp:6028 | 按初始化域拆（编辑器子域注册天然分块） |
    | renderVideoControlPanel | 1,065@video_control_panel.cpp:302 | 区块函数化 + `media_panel_common.h` |
    | renderThreadFunc | 1,028@plugins/video_player.cpp:1085 | 状态机小函数（decode→scale→submit） |

    另：env.cpp initBuiltins 586@:251 按域 `registerXxxFields()`+数据表（refine1 §7-2 承接）。参照 #3114 与 mainImpl 已拆模式。
12. **extern "C" 收拢**（0.5h，承接 refine1 序8-5）⌛：main_dx11.cpp:141-150 手写 8 个 dx11 纹理接口声明（dx11GetTextureSRV/dx11CreateTexture/dx11CreateStreamingTexture/dx11CreateColorTexture/dx11CopyTexture/dx11DestroyTexture/dx11UpdateTexture/dx11AdoptExternalSrv）→ 新建 `src/dx11_texture_api.h`（现不存在）与 render_backend_dx11.cpp 同源声明，消手抄漂移面。验收：build 零错+冒烟。

## 4. P2 — 性能（度量先行：基线归档是一切行为改动的准入条件）

13. **四场景基线归档**（0.5 天）⌛：`/perf/{idle,locks,threads,wake,gpu}`（debug_server.cpp:295-310 五端点已就绪）× 四场景（空闲态/翻页浏览/编辑器进出/粒子全开）→ 归档 `docs/`（数值表+采集命令）。设施已齐但零基线数据——先归档，后续每项性能改动附前后对比。
14. **env 读放大修复**（1~2 天，低成本确定收益）⌛：env.cpp:805 get 闭包每次 `envbridge::ConfigToJsonSnapshot()` 全量序列化 500+ 键只为取一个字段；:830 注册期同样。方案：typed 访问器直读 g_config；字段覆盖不足处退快照缓存 + ApplyConfigJson 时 dirty 失效。Lua/RPC/debug-server 高频读路径直接受益。验收：基线前后对比 + env 全字段可读写回归（RPC env.get/env.set 抽查）。
15. **evictTexturesLocked O(1) 化**（1~2 天）⌛：函数 :319-391（循环体 :344-390）每轮全表扫描算 vramBytes(:348-350) + 全表找 victim(:361-365 最大块/:367-374 最旧) + **每轮 getProcessMemory()(:345，Win32 调用)**，上限 1000 轮(:344)，且**全程持 g_textureMutex 契约锁**（:317 注释+:320 assert）——驱逐风暴期阻断一切纹理操作。方案：① 增量维护累计 VRAM 字节（插入/销毁/更新时增减，消两处全表扫描）② 侵入式 LRU 链表（消找最旧扫描）③ **getProcessMemory() 出循环**——驱逐后按释放字节增量估算、每 N 轮/250ms 校准一次（procMem 仅 :354 判定用）。验收：`msEvict>100ms` 告警计数对比 + /perf/locks 前后。
16. **i18n tr() 稳态优化**（1 天）⌛：i18n.cpp:378 每次独占 mutex+ensureLangLoadedLocked+双层 map find，`_()` 2,334 处每帧 UI 高频。**注意：shared_mutex 对无争用路径未必更快**（mutex 快路径 ~20ns）；正确方案 = 当前语言扁平 key 缓存（语言切换时重建 `unordered_map<string,const char*>`）+ COW/原子指针。验收：/perf/idle 前后 + i18n parity 测试全绿。
17. **Sleep/detach 残余事件化 + lock_stats 推广**（渐进）⌛：Sleep 113 处（mesh_cut_gpu 7、gen_warmup_dx11 5、self_installer_gui.inc 5、dx11_context 4）按 wake_registry/`media_api::frameEvent` 区分真等待与退出收尾；detach 58 处（file_association 6、settings_ui 7）worker_pool 化；lock_stats 插桩从 texture_cache+debug_server 推广到 lua_plugin(69)/particle_registry(52)/plugin_host(47)/video_player(43) 热点锁（为 G-6 补数据）。
18. **/W4+/sdl 清量评估**（0.5 天，先评估后决策）⌛：/W3 存量 47 条（C4244×30/C4996×8/C4267×4/C4101×3/C4652×2）可先行清零；/W4 会新增 C4100/C4189/C4456/C4459 等类别——试编译统计新增量定 /wd 白名单，**不可直接升**。
19. **纯逻辑单测扩展**（1~2 天，承接 refine1 序12/§8-4）⌛：image_ops、curve、str_convert/text_encoding、cache_paths、fcp_format、fpk、particle 参数归一化（legacyCloudMistSvToSmoke 等映射表）→ 复用 #3 的 CTest 接线模式分批落 tests/。验收：新增 ctest 项全绿。

## 5. P3 — 长期（渐进，不重写）

20. mainImpl 续拆 ⌛：mainImpl 6,269@main_dx11.cpp:1574 剩余 frame_pre/frame_render 两段（startup/input/diag 已拆）+ **mainImplStartup 1,817@main_startup.cpp:522 同批续拆**；不动 doRender 主链。
21. CMakeLists.txt(1,786 行/102KB) 拆 `cmake/` 模块（targets/tests/3rd 分域）⌛。
22. 嵌入式数据外置 ⌛：sky_star_table.inc(9,071)/sky_named_stars.inc(1,546)/particle/fish_mesh_data.h(2,463) → fpk 二进制资源，保留 gen 期校验，减编译面与 exe 体积。
23. COM 治理 ⌛：src 全域 `ID3D11` 子串 1,901 处/62 文件（基线 1,813/59）、DX11 域 ComPtr=0 → 定封装约定 + 新增接口试点 + AddRef/Release 配对审计（debug-server 暴露资源计数，复用 dx11slot 两道防线）。
24. 2D 播放器轻接口评估 ⌛：gif/webp/webm/fcp_anim/cursor 五者同构（loadAsync/getFrameRGBA/...，接口形状先逐项比对定稿），可抽轻接口收敛 driver 分支；**fbx 本质异构**（完整 3D 场景查看器：相机/PBR/离线渲染，19 个 set/get 族）不入统一接口。
25. 文档同步 ⌛：dev-begin.md 补八项新设施（worker_pool/wake_registry/lock_stats/viewer_access/shader_build_boilerplate/quality_gate/ctest 入口/perf 五端点——八关键词实测零命中；debug-server 已有 7 处覆盖不补）；refine1.md §1/§9 数据按 2026-12-09 实测刷新并标注序7~15 落地状态。
26. **I/O 补判定 + 注释噪声治理**（渐进，承接 refine1 序8-3/8-6）⌛：fopen 族（fopen/_wfopen/fopen_s/_wfopen_s）基线 117 处/39 文件，现余 17 处/9 文件——dx11_context(4)/self_installer_gui.inc(4)/fbx_model/gltf_model/thumb_guard 已带失败判定，crt_safe.h(2) 为安全封装本体，**未判定 3 处**（contour_fit_gpu:597/:661 debug 写、screenshot_tool:798）当轮修复；执行前当轮重扫锚定剩余弱判定点；工单号注释按「新增注释只说明当前含义、每机制块保留一行指令号」逐文件小步清理。
27. **RPC 残余收尾**（低优先，承接 refine1 序14/§7-1）⌛：fcc_rpc.cpp 分发壳收尾 + 插件 ABI 子域分组（append-only 不重排；序14 主体已由 kOps 表驱动达成，见 §9 行14）。

## 6. 合规与不做清单

- 不做：**不重写**；**不开 UNITY_BUILD**（#2913 G-8 实测 683/265 error）；**不开 LTCG**（G-7 实测 3rd 无 /GL + 链接时长 + crash_to_callstack 符号化顾虑，三项对比未过）；**/W4 不直接升**（先清量）；**播放器不强推 fbx 同构**；**dx11_sky 域改动避让 #3144 sky 域热区**。
- 不动：`src/pay/`、`tools/paycrypt`（LICENSE 保护）；`3rd/`、`src/ucl_hash/`（vendored）。
- 规范：临时产物只进 `temp/`、`build_*/`；测试必带 `--exit-sec 5`；禁直接 cmake（build.bat/install.bat）；禁 PowerShell；新代码禁 g_viewer 直引（经 viewer_access.h，P0-2④ gate 强制）；禁往 >500 行函数尾追加（#3114）。

## 7. 验收规范（全局）

纯搬运项 `git diff --stat` 核验（单一提交只含移动）；**改写类（如 #7 的 g_viewer→vacc）独立提交、逐处 diff 核验**；build.bat 零新警告（非主分支）/install.bat（主分支）；`--exit-sec 5` 冒烟回归集（启动出图、切图、粒子开关、编辑器进出）；拆分后 debug-server 端点核验；行为类改动附 /perf 前后对比；每批提交 gate 基线只降不升。

## 8. 执行顺序与进度表

| # | 项 | 级 | 预估 | 前置 | 状态 | 验收 |
|---|---|---|---|---|---|---|
| 1 | gate 回绿：+6 处 dbgPrint 迁 LOG 宏 | P0 | 0.5h | — | ✅ | gate exit 0 |
| 2 | gate 补强：.inc+注释体正则+基线守卫+g_viewer 直引基线 | P0 | 0.5d | 1 | ✅ | 宽判据计入+上调被拒+g_viewer 只降 |
| 3 | 测试接线：7 组单测接 CTest+install.bat 前置 | P0 | 2h | — | ✅ | ctest 10 项全绿 |
| 4 | 空体 catch 33 处清零（区分容错语义） | P0 | 1d | 2,3 | ✅ | catch_empty=0 |
| 5 | isDynamic 死路径整体删除 | P0 | 0.5d | 3 | ✅ | 冒烟+编辑器正常 |
| 6 | editor.cpp 子域拆分（stratum/svgAnim/crypto/text） | P1 | 2~3d | 3 | ✅ | 纯搬运+editor.cpp<10K（实搬2209行→11717，<10K归项11续拆；已合并main 66648a202…267a02243，editor.cpp三方自动合并含#3182+3行无冲突） |
| 7 | editor_ui.cpp 面板拆分+g_viewer 211 处同批 vacc | P1 | 3~4d | 6 | 🔄 | 拆分/改写分批提交+直引数下降（14691→6154，g_viewer −205；就绪待合并，editor_ui.cpp正被并发事务编辑renderRightPanel/vector stroke热区，待其提交后rebase合入） |
| 8 | texture_cache 删 2 冗余 include | P1 | 10min | — | ✅ | build 零错（文档前提有误按依赖倒置修正：noteTextureContentOnlySwap声明迁texture_cache.h） |
| 9 | dx11_sway 接 boilerplate+detach×2 改 worker_pool | P1 | 0.5d | — | ✅ | 冒烟+热重载正常（Gate+kick转发+spawn命名线程退出joinAll；sky避让#3158） |
| 10 | dbgPrint 两波迁移（一梯队 8 文件 656+二梯队 11 文件 394） | P1 | 4~5d | 2 | 🔄 | 基线逐批降至 <900（两波940处完成1868→920；editor批108处待项6合并后） |
| 11 | 巨型函数续拆（>1000 榜 11 项+initBuiltins 586） | P1 | 各1~2d | 3 | 🔄 | 纯搬运+冒烟（settings_ui两函数−95%/−96%+input_handler两函数已拆；其余片待排，sky帧/renderer.cpp避让） |
| 12 | extern "C" 收拢（新建 dx11_texture_api.h） | P1 | 0.5h | — | ✅ | build 零错+冒烟（8接口单一声明源；后续9文件手抄面+8接口留后续批） |
| 13 | 四场景基线归档 | P2 | 0.5d | — | ✅ | docs 数值表落档（docs/perf-baseline.md 四场景×五端点+采集命令+9注记） |
| 14 | env 读放大修复 | P2 | 1~2d | 13 | ✅ | perf 前后+RPC 回归（typed直读O(1)+退快照；simple键79倍/dumpConfig33倍提速，255键EQUIV零回归） |
| 15 | evictTexturesLocked O(1) 化（含 getProcessMemory 出循环） | P2 | 1~2d | 13 | ✅ | msEvict/locks 对比（O(n)→O(1)三方案落地；A/B实测零回归，收益定位复杂度上限改善） |
| 16 | i18n tr() 扁平缓存/COW | P2 | 1d | 13 | ⌛ | perf+i18n parity |
| 17 | Sleep/detach 事件化+lock_stats 推广 | P2 | 渐进 | 13 | ⌛ | 各域前后对比 |
| 18 | /W4+/sdl 清量评估（含 /W3 47 条先行清零） | P2 | 0.5d | — | ⌛ | 新增量清单+决策 |
| 19 | 纯逻辑单测扩展（refine1 序12 承接） | P2 | 1~2d | 3 | ⌛ | 新增 ctest 全绿 |
| 20~25 | mainImpl+mainImplStartup 续拆/CMake 模块/数据外置/COM/播放器/文档 | P3 | 长期 | — | ⌛ | 各项专项验收 |
| 26~27 | I/O 补判定+注释噪声/RPC 壳收尾+ABI 分组 | P3 | 渐进 | — | ⌛ | 候选清零/RPC+ABI 回归 |

状态图例：⌛ 待办 / 🔄 进行中 / ✅ 完成（各项标题同标记；完成后本表更新并在 §10 记录）。

## 9. 与 refine1 序7~15 的衔接（收敛状态，避免重复投资）

| refine1 序 | 项 | 状态（2026-12-09 实测） | 剩余并入本计划 |
|---|---|---|---|
| 7 并发契约 | invalidateTexture 持锁/evictLocked 断言/worker_pool 25 文件接入 | ✅ 大部分 | detach 审计 → #17 |
| 8 样板抽取+I/O+ComPtr+externC+注释 | shader_build_boilerplate 7 文件接入/media_panel_common(325 行，music/video 面板接入)；ComPtr 约定试点 → #23 | 🔄 部分 | **extern "C" 收拢未做**（main_dx11.cpp:141-150 仍 8 个手写声明、src/dx11_texture_api.h 不存在）→ #12；I/O 补判定/注释噪声 → #26 |
| 9 度量基线 | /perf 五端点就绪 | 🔄 设施齐零数据 | → #13 |
| 10 Sleep 事件化 | wake_registry+帧签名门 | ✅ 大部分 | 残余 113 处 → #17 |
| 11 mainImpl 拆分 | 8,004→6,269（startup/input/diag 已拆；mainImplStartup 自身 1,817 待续拆） | 🔄 | → #20 |
| 12 CTest | 3 测试接入 | 🔄 | 7 组接线 → #3；单测扩展 → #19 |
| 13 CI 真实入口 | test job 跑 i18n/engine+boot smoke | ✅ | 7 组纳入后扩 ctest 全量 |
| 14 RPC 分发表 | kOps 58 op 落地（particle_registry.cpp:4741-4801；rpcParticle 2,544→71@:4735 按op族函数化+kOps 表；editor 侧 kOps@editor_rpc.cpp:3210-3257、rpcEditor 1,864→58） | ✅ 表驱动达成（形态：kOps 表+op 族函数，无独立 cpp） | env 表化 → #11；fcc_rpc 壳收尾/ABI 分组 → #27 |
| 15 g_viewer→vacc | 2,007→1,526（−24%；main 系 811→1） | 🔄 | editor_ui 211 处 → #7 同批；增量止损 → P0-2④ |
| 未动项 | env 表化/sky_star_table 外置/renderSettingsWindow 拆分 | ⌛ | → #11/#22/#11 |

## 10. 执行进展

（P0 五项已完成；提交哈希为 cherry-pick 线性化到 main 后的）

| 项 | 提交链 | 验收数据 | 基线变化 |
|---|---|---|---|
| 1 | 4175543b0 | gate exit 0 | dbg_print 1,824→1,811 回平 |
| 2 | ebf49b040 | .inc+注释体计入、--update 单调守卫、g_viewer 上调即红实测 | 基线重锚定 catch_empty 25→33(loose)/dbg_print 1,811→1,858/g_viewer 1,402 |
| 3 | ce527c309、2b3bbeb19、18ef86097 | ctest 10 项全绿；install 路由 CTest 前置门禁 | — |
| 4 | 7d757c6fd | gate exit 0；build.bat 零新警告（仅存量 env C4101×3+particle_ui C4996×2）；ctest 10 全绿；`--exit-sec 5` 冒烟+`--debug-server` 冒烟 exit 0 | catch_empty 33→**0**（--update 归 0）；dbg_print/mpv_raw_try/g_viewer 持平 |
| 5 | fee1776a6 | grep 实证 createDynamicMesh/updateDynamicMesh/renderDynamicMesh 全仓零调用者；3 文件 9+/62−；build.bat 零新警告；ctest 10 全绿；`--exit-sec 5` 冒烟 exit 0；含热重载路径 lay4f 复制粘贴矛盾布局真 bug 删除 | 计数类指标持平（删除无新增计数面）；render_backend_dx11.cpp 4,926→4,889 |
| 6 | 已合并main（66648a202/56369b0de/581c45e7a/4b0ecec2c/267a02243） | editor.cpp 13,926→11,717（−2,209，四子域纯搬运）；build×5零新警告+ctest10绿+冒烟0+gate持平；<10K不可达归项11续拆；三方自动合并含#3182+3行无冲突 | 计数持平（g_viewer注释避字面串恢复1402） |
| 7 | 就绪待合并（refine2/p1f：7e7df3572/5c0b84431） | editor_ui.cpp 14,691→6,154（−8,537，panels/canvas拆分）+vacc迁移202处（g_viewer −205）；build零新警告+ctest10绿+冒烟0 | g_viewer 基线待下修至1,386；合并被 editor_ui.cpp renderRightPanel/vector stroke 并发编辑热区阻塞，待其提交后rebase |
| 8 | 0e1273620 | 文档前提有误（noteTextureContentOnlySwap实际在用）按依赖倒置修正：声明迁texture_cache.h+删editor.h冗余include；build零错零新警告 | — |
| 9 | b85504543 | sway五件套→Gate+kick一行转发；boilerplate detach×2→threads::spawn命名派发退出joinAll实证；force_hot_reload运行时验证；sky避让#3158 | — |
| 10 | 一波 b122cb7dc…452d06170（7提交546处）+二波 5a6f1688f…e18260641（11提交393处） | 两波21文件939处迁移，每批build零新警告+ctest10绿+冒烟0；editor批108处待项6合并 | dbg_print 基线 1,858→**920**（目标<900，editor批后约812） |
| 11 | settings_ui 82c6ef1a5/1999c5d27/63c2b1991/99ee7418c + input_handler 5b5b0f7ff/cc5da125b/9ec38ba2d/8af1d5fb7 | renderSettingsWindow 2,615→131、renderContextMenu 1,387→54、dispatchUIAction 889→137、processMouse 2,184→103（均<500）；纯搬运/改写分离逐处diff核验；RPC驱动核验 | — |
| 12 | 90aeabd3c | dx11_texture_api.h 8接口单一声明源，main_dx11/render_backend_dx11改include经编译器核验；build零错零警告 | — |
| 13 | 7fb69d13b | docs/perf-baseline.md 四场景×五端点基线+采集命令+9注记；NaN零命中+交叉验证；零src改动 | —（度量基线，供项14/15/16准入） |
| 14 | a75c85cfa（+6b54eaa87 /perf/env端点） | env读放大修复：config.* get闭包ConfigToJsonSnapshot全量序列化(255键~55µs)→ConfigFieldToJson单键typed直读O(1)+未覆盖键退快照；settings_ui同源表驱动configFieldGetters零漂移；A/B实测simple键55.3→0.70µs(79x)/dumpConfig14.7→0.44ms(33x)/fallback持平；BEFORE/AFTER 255键dump逐键EQUIV+RPC env.set六类型抽查；/perf/idle零回归；build零新警告+ctest10绿+冒烟0+gate绿 | —（读路径提速，行为绝对等价） |
| 15 | 212c135bd | evictTexturesLocked O(n)→O(1)：s_vramBytes增量+LRU双链/字节索引victim+getProcessMemory出循环(风暴Win32调用1000→≤64)；驱逐语义等价；A/B实测(280张4096×2304逼VRAM驱逐高频)locks全指标持平无回归+msEvict告警前后均0；build零新警告+ctest10绿+冒烟0 | 收益定位复杂度上限改善（本机280条目O(n)仅µs级，差异在噪声内；为缓存增长/弱内存机兜底） |
| 修复 | dcc898703 | settings_ui g_viewer 直引收敛102→1（文件级单别名，拆分集成修复）；gate g_viewer 回绿 | g_viewer 计数 1,424→1,311≤基线1,402 |
