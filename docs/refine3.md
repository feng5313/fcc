# fcc 优化计划 refine3

基准：HEAD `8ab6cec75`（2026-12-11）；输入 = 事务#3220《全项目代码优化建议总报告》（47 个只读研读子事务、~700 条建议，明细见各子事务 report）；本计划 = 事务#3273 对报告关键声称逐项源码核查后的修订实施版；#3283 二轮对抗审核（40+ 处独立重锚：6 条事实性修正+8 条遗漏建议）后由 #3284 按其结果二次修订——修正 §2.7/§4.18/§6 三处归属错挂与过时描述、补文头文件定位表与工时口径注记、补收 §2 四条/§4 六条/§3.12 两条遗漏（补收条目行号均经 #3284 锚点复核）。与 refine2（结构/闸门主线）衔接：refine2 §8 已完成项（env 读放大、evictTexturesLocked O(1)、settings_ui/input_handler 拆分、extern "C" 收拢，均经 #3277 复核✅）排除，不重复投资；另有四项 #3277 复核实为🔄进行中/部分完成、不整项排除（剩余量由 refine2 续作）：dbgPrint 两波（1868→920，余 editor 批 108 处）、shader boilerplate 推广（dx11_sway 单点已接，全量未尽）、媒体面板 common（music/video 已接入 325 行，样板续推）、测试接线（7 组已接 CTest，单测扩展=refine2 项19）。

统计口径：核查 = 事务#3273 read/grep 源码逐条验证（成立/夸大/证伪三态，§1）；巨型函数 = 括号配对求跨度（同 refine2 口径）；条目编号沿用 #3220 总报告分类便于回溯子事务明细。行号未标注「核查」者沿用报告原值，实施时以当轮 grep 重锚定。

文件定位表（#3283 发现正文 8+ 处裸文件名缺目录前缀，#3284 实测定位；下表未列出的文件位于 src/ 根——texture_cache、dx11_ripples、dx11_ocean、dx11_ocean_grid、svg_anim、softbody_render、softbody_gpu_dx11、hot_reload、screenshot_tool、settings_ui、curve、editor_rpc、updater、webp_player、cursor_format 等——或 res/shaders/hlsl/ 各域子目录，实施时 glob 重锚）：

| 目录 | 该目录下的正文裸文件名 |
|---|---|
| src/particle/ | firework_sfx、particle_system_dx11、particle_system_dx11_render、particle_mesh、particle_ui、particle_registry、mesh_cut_gpu |
| src/photo_editor/ | editor、editor_ui、editor_text_ui、editor_stratum、editor_crypto、editor_history |
| src/llm/ | llm_agent、llm_ui |
| src/net/ | net_http |
| src/plugins/ | music_cover、lua_plugin |
| src/plugins/videoenc/ | offline_encode |

## 1. 审核结论：#3220 报告可信度评估

**总体判定：可信度高，可直接作为开发依据**。抽查 26 项：巨型函数行数 6/6 精确吻合（renderFrame 1546@renderer.cpp:2862、renderUI 2328@particle_ui.cpp:3096、update 1630@particle_system_dx11.cpp:3653、render 1620@particle_system_dx11_render.cpp:1638、frame 1545@dx11_sky.cpp:3930、renderMusicControlPanel 1591@music_control_panel.cpp:282）；激活集断链、b64 重复（实测 15 个定义/11 文件，报告 7 份=低估）、ornament O(n²)、softbody Map 风暴、field.hlsl O(N) 全扫均获源码铁证。

**夸大/需修正条目（移出或降级，防重复投资）**：
| 报告声称 | 核查结果 |
|---|---|
| GetAsyncKeyState 风暴 ~2.6万次/秒 | input_events.cpp:89-115 实测 ≤256键×60fps≈0.77ms/s≈0.08% CPU，功能必要（#2493 IME 补采），非热路径债 |
| wasapi_capture.cpp:298 PCM16 设备全噪音 | :211 GetMixFormat() 共享模式恒 float32，与解释一致；仅罕见 EXTENSIBLE-PCM16 理论风险→防御性加固 |
| weather autoSave 0.5s 全量 JSON×2 | :1400 节流+缓存后 µs 级/次，非热路径；顺手用 Params::operator==(:347) 替代字符串比较 |
| editor_text_ui/stratum joinable 线程赋值=terminate | 单飞协议完整（3 赋值点均有 pageBgReqPage<0 防护，收割先 join）；真缺陷=worker lambda 无 try/catch |
| editor_crypto.cpp:84-102 空 vector memcpy UB | :51/:54/:57/:85/:97 防护链完整，弱风险降级 |
| particle_mesh.cpp:2651 整库全量重传 30ms | 已过时：#3082 两阶段+ #2654 按需（0 发射器不传）+媒体让路+合并已落地；残余=增量上传（低收益） |
| debug_server env 端点明文回显 api_key | env 端点有防护（:1136；:1135 为防护说明注释行）；真路径=llm configJson(:1870) 经 llm RPC 回显 |

**证伪/降级条目**：api_key env 端点（见上）；joinable 赋值（见上）。

## 2. P0 — 正确性批次（数据竞争/UAF/静默失效，~4.5~5.5 人日）

> 工时口径（#3283 二轮注记）：细项 1~8 定量合计约 3.5~4.5d，标题与 §9 分组值的差额为项 9「渐进」组与逐条复核缓冲预留；#3284 补收条目（mainThreadSync/svg_anim/blur_ps/softbody_render）并入对应细项不单列工时。
>
> **完成状态总注记（#3291 10:53）**：下方条目行的 ⌛ 为立项时历史标注，**实际完成状态以 §9 进度表为准——项 1~22 已全部完成**（第一批 P0~P3 #3292~#3314、第二批遗留 #3319~#3323、第三批 #3338~#3343，提交链与验收见 §9/§10/§11）。条目行保留 ⌛ 仅作原始需求记录，勿据此误判待办（史鉴：Z1 曾因此误派项18重复单，实际已由 K#3305 落地）。

1. **粒子激活集断链修复**（0.5d）⌛：particle_system_dx11.cpp:5888-5929 typeFilesFor() 中 bb_call 族仅注册 efield/rain/vol——case10 火焰 bb_fn_fire/bb_call_fire 均缺、case7 雨缺 bb_call_splash/bb_call_ripple（注释自认"call 片段无连带"）、case12 烟雾注册 bb_fn_fire 却缺 bb_call_fire → 与 res/shaders/README.md:124「同生共死」矛盾：纯火焰场景 vType==10 走 fs_particle.hlsl:262 分支无调用→a=0 全透明输出（:276 对 vType==10u 豁免 discard、:282 fragSet×a）=火焰 billboard 不可见+VS 白烧顶点。方案：补齐三 case 注册缺口（case10 需补 bb_fn_fire+bb_call_fire）+ 编译期同生共死校验（bb_fn_x 激活⇔bb_call_x 激活断言；firework 路径豁免：宿主 fs_particle.hlsl:254-255 恒全量 include bb_call_firework、不走激活集，不豁免则误报）。验收：纯火焰发射器场景截图可见火焰；校验断言零触发。
2. **s_thumbRetry string 跨线程无锁**（10min）⌛：capture_recorder.cpp:453-455 worker 无锁 swap vs :575 主线程赋值=std::string UB。方案：并入既有 s_thumbMtx。验收：build+冒烟。
3. **worker 异常装甲补全**（0.5d）⌛：preloader.cpp:31-104 preloaderWorker、editor_text_ui.cpp:52/editor_stratum.cpp:57/:361 pageBgThread lambda、firework_sfx asyncInitWorker——std::thread 逃逸=terminate。方案：顶层 try/catch+LOGW（参照 debug_server handleClient:1774 装甲模式）。验收：冒烟。
4. **ocean_grid blob 交接同步**（0.5d）⌛：dx11_ocean_grid.cpp:316-317 bg 线程 SAFE_RELEASE+赋值 vs 主线程 adoptGrid/adoptGridStep 无锁读=窄窗口 UAF。方案：mainThreadPost 交接或 ComPtr+原子交换；同批核查 ripples/sway/ornament adoptShaders「Create 失败裸 return→s_inited 恒 false→每帧 kickBgCompile 风暴」三处同病（报告声称，实施时复核）。验收：热重载风暴日志计数归零。
5. **plugin_host m_pluginsMutex 处置**（10min）⌛：plugin_host.h:532 声明后全仓零使用。方案：删声明（单线程约定注释化）或补容器锁；同批显式化 poll_thumbnail 线程约定（:2180 dx11CreateTexture 写纹理表，Lua 插件线程调用=潜在竞争）。验收：build。
6. **debug_server 默认回环 + api_key 掩码**（0.5d）⌛：:1808 INADDR_ANY→默认 127.0.0.1（--host 显式才外网）；llm_agent.cpp:1870 configJson api_key 输出掩码（末4位）。验收：RPC llm config 抽查+跨机 --host 冒烟。
7. **静默损坏组**（1~2d，实施时逐条复核行号）⌛：webp_player.cpp:413 seek 增量帧叠加=花屏；cursor_format.cpp:440 ANI rate 16×（倍率未独立证实：/60.0 对规范 jiffie 正确，rate 单位歧义，实施时复核）；offline_encode.cpp:360 WebM 固定 48k 未重采样；updater.cpp:1405 安装失败不回滚程序文件；粒子序列化字段审计（#3283 修正：曾三份重复，#2480 已单源化=curve.cpp:2315 particleSettingsToJson 全仓唯一定义、列表项与 ripple 独立节共用；剩余工作=读/写两端字段对称性审计，防写多读少/漏字段）；mainThreadSync 空响应未检（#3283 补收：editor_rpc.cpp:1801 等约 26 处结果检查只查 contains("error") 不查 is_null()——实测该文件 28 处 contains("error") 仅 5 处配 is_null() 防护，忙碌/超时返回 null 被误判成功=静默失效）→补空响应判定+统一超时错误码；svg_anim paced dists[64] 越界读 UB（#3283 补收：svg_anim.cpp:919-929 填充循环有 i<64 上限、消费循环无上限，键数>65 时读未初始化栈内存，#3226-H3 崩溃级）→消费循环补界或动态数组；firework_sfx MFShutdown 双调（:250/:293）。验收：各条专项冒烟/截图。
8. **着色器正确性规范化**（0.5d，热重载组毫秒级回滚）⌛：降序 smoothstep 3 处（fs_fish_skin.hlsl:59、vs_type_deform.hlsl:295/:433）改 `1.0-smoothstep(升序)` 语义等价；fs_fullscreen_rain.hlsl:325 分支内 ddx/ddy→bodyW 移出分支；blur_ps.hlsl:41 采样核循环硬上限 16（radius>16 时 sigma 与实际采样窗失配、核静默截断畸变，#3283 补收）→入参 clamp 或分段两 pass 扩核。验收：fxc 编译+截图对照。
9. **其余竞争/泄漏组**（渐进）⌛：weather g_params env setter 跨线程写→Params 快照原子交换；softbody_render.cpp:1590-1736 插件声浪/音频线程经 setDirectWind 等多 setter 非原子多字段写、渲染线程并发读（与 weather 同型→快照原子交换，#3283 补收）；getTypeMeta/panelParamsOf 锁外指针逃逸（particle_registry.cpp:99/:102/:172）；llm_agent.cpp:1486 pipe 死锁（待复核）；editor.cpp:9599 异步保存丢用户修改（待复核）。验收：/perf/locks+冒烟。

## 3. P1 — 零风险去重批次（~2~3 人日，纯搬运+工具头）

10. **b64 统一 util**（0.5d）⌛：15 个重复定义跨 11 文件（particle_registry:992/:1019、lua_plugin:1225、editor_text:30/:46、model_rpc:190、llm_ui:207、llm_agent:456/:485、file_meta:1088/:1102、file_association:709、editor_rpc:346/:362、debug_server:141、music_cover:263；image_decoder:926 svgB64Decode 为 URL-safe 特化可豁免）→ 新建 `src/b64_util.h`。验收：build+各调用方冒烟。
11. **风状态机三份合一**（0.5d）⌛：dx11_sway.cpp:236/dx11_ornament.cpp:565/dx11_ripples.cpp:259 同构（windPhase/gustAmp/平滑链）→ 公共 `wind_state.h`，τ 参数化保留各域配置。验收：三域视觉对照。
12. **其余重复家族**（1~1.5d）⌛：LayerSnap↔Layer ~45 字段镜像单源化（editor_history.h:41 Snapshot::LayerSnap 与 Layer 逐字段手工双向拷贝，#3283 补收；史鉴 #2951/#2952 多次真实漏拷=「已产生 bug 的重复」典型→提取公共字段结构/成员访客消重+字段计数编译期断言）；媒体 EQ 弹窗 ~200×2、六格式动画 ~400×6、三播放器骨架 ~400×3、box-filter 降采样 5 处、整文件读取 4 份（上限 1GB/100MB/64MB 不一致统一）、CRC32/Sha256 双实现（CRC32 实测 6 份表生成器：photo_editor/editor.cpp:113、image_meta.cpp:233、fpk.cpp:1050、file_meta.cpp:670、fcp_format.cpp:112、self_installer.cpp:144；合并时顺修懒 init 竞态——`static bool init` 无锁双查模式，双线程首帧并发可读半初始化表得出错 CRC，#3283 补收）、rebuild 三胞胎 ~500、tag rebuild ID3 ~120×2、fovH ×10、octUV ×4、rgba↔hsl 多份。验收：git diff --stat 纯搬运核验。

## 4. P2 — 性能热路径（度量先行，基线=docs/perf-baseline.md）

13. **dx11_ornament O(n²) 羽化**（0.5d）⌛：:496-526 每对 (k,j) 重复计算层 j 盒模糊+拷贝。方案：层羽化预计算一次 O(n×layerSz×9)+并集掩码增量清零。收益 ~8×（64 挂饰 48 亿→~6 亿采样；模糊部分理论 32×，掩码清零残余后总量级 8×）。验收：s_detect.lastMs 前后对比。
14. **softbody PBD Map/Dispatch 合并**（0.5d）⌛：src/softbody_gpu_dx11.cpp:778-814 每 (iter×color) 一次 Map+numthreads=64。方案：CB 批量化（StructuredBuffer/数组 cbuffer）+numthreads 128/256。收益 数十~260 Map/帧→个位数（口径注记 #3283：Map/帧=substeps 自适应 1~16×(1+iterations 默认 4×colors≤16)，如 8×(1+4×8)=264；#3220 的「128」与初版「~260」均为特定场景假设，以实测帧统计为准）。验收：物理帧时对比。
15. **field.hlsl 电场索引表**（0.5d）⌛：:88-112 每电场粒子全扫 O(N_f×N)≈100+MB/帧。方案：预收集电场槽位列表。收益带宽 -99%。验收：GPU Prof 对比。
16. **shader ALU 组**（渐进）⌛：b3_forces 每粒子 21×perlin3D、f0_wp_lib pd[256] 动态索引 VGPR、adjust_ps.hlsl:241 uniform 哈希、halationGlow 24 采样+24 sin/cos（实为 CPU 版 fx_cpu.cpp:149，非 shader ALU）、warp_ps.hlsl:38 编辑期全 RT、flood_fill_cs CPU ping-pong 回读。验收：逐条 GPU Prof。
17. **i18n tr() 扁平缓存**（承接 refine2 项16）✅：现状核验（#3291 23:30 复查）——i18n.h:100 `m_flatCache` + i18n.cpp:330 语言切换 COW 拷贝+tr() 单次查找(:393)已落地，无需实施。验收：/perf/idle+i18n parity（既有 CTest i18n_parity 覆盖）。
18. **杂项 IO/帧级开销补遗**（渐进）⌛：net_http 每请求 WinHttpOpen 新建 session→会话复用；image_save.cpp:622 lzwEncode std::map→数组；evictPixelCache 字节增量记账（#3283 重锚+修正：真身=texture_cache.cpp:448，:457-477 safety 循环 ≤1000 轮、逐轮全表求和(:458-461)+全表选最大 victim(:467-474)，最坏 O(1000×n)；preloader.cpp:98 每次解码完成直调驱逐无节流，:152 的 100ms 节流仅护 enqueuePreload 准入不护驱逐——旧文「节流已缓解」张冠李戴）→维护插入/驱逐字节增量使每轮求和 O(1)（接续 refine2 项 15 texture 端同型改造，pixel 端为漏网之鱼）；hot_reload.cpp:1450 watchLoop 150ms 全树轮询（pollEvents/extScan/fpk::scan，常驻 ~1~3% CPU，#3283 补收）→ReadDirectoryChangesW 事件驱动；editor.cpp:2430 editorInheritSync 每帧对账（editor.h:319 自述；无继承层零开销，有则每层双向 inheritLayerContentSig(:2329/:2467-2468) FNV 全幅哈希 ~48MB/层）→脏标记低频对账，同源：纹理上传后无条件 markSceneDirtyFull 全屏重画(:664，局部笔刷亦全屏)→脏区传播；screenshot_tool.cpp:2783 提示窗存活期每帧全屏 BGRA 上传 4K≈66MB→静态帧跳过/按需上传；mesh_cut_gpu.cpp:423 输出缓冲 cellCount×(tri×27)×2 常驻 69MB（容量不变不复原）→按需 compact（~90%↓）；粒子帧首多次独立 UAV 清零/范围清（#3220 计 5 次：counters 4 段分清@particle_system_dx11.cpp:3854-3856、逐发射器:3320、bioGrid:4585、waterEvents:4593、smokeAcc×2@particle_system_dx11_render.cpp:2888-2889；Intel 驱动 ClearUAV 疑插全队列同步点=upd-slow ~500ms 头号嫌疑，:4588 注释自认）→同缓冲合并/单清零 CS（与项 14 同族，#3283 补收）；settings_ui.cpp:8611 renderExtCheckboxFlow 逐扩展名 isExtAssociatedWithFcc(:8629) 注册表查询、设置页可见期每帧 IO→进页快照缓存。验收：对应场景对比。

## 5. P3 — 巨型函数拆分（#3114 规矩，按域/段拆+分发表）

19. **剩余 >1000 行榜**（各 1~2d）⌛：renderUI 2328、render 1620、renderFrame 1546、frame(sky) 1545（避让 sky 活跃域）、renderMusicControlPanel 1591、ensureEditorInitialized 1369、renderVideoControlPanel 1065、renderThreadFunc(video_player) 1028、rpcParticle_model_to_particle ~720@registry:2628、f2_waypoint_school.hlsl 1466；update 1630/mainImplStartup 1820/renderLeftPanel+RightPanel 已由 #3320 拆分(见§10,左/右面板主体仍>1000行)。验收：纯搬运+冒烟。
20. **editor_ui.cpp 合并热区**（承接 refine2 项7）⌛：handleCanvasInteraction 约 2000 行@:11202（#3277 实测 1999，#3207 并发编辑漂移，实施时重锚定）拆分就绪待合并——**当前被事务#3207 并发编辑（renderRightPanel/vector stroke 热区），合并前 rebase**。验收：同 refine2。

## 6. P4 — 内存/显存与现代化（渐进）

21. **内存组**（需 A/B，两项需风主批准）⌛：editor.cpp:7895 三处快照+CPU alpha-over 100 帧 4K≈9.6GB→GPU 合成+流式 readback；undo 无上限→预算物化；sky trail 6×2048²RGBA16F≈201MB（**需批准**）；ripples 高度场 RG32F 双缓冲 268MB→R16G16F（**需批准**；#3283 重锚修正：真身=dx11_ripples.cpp:765/:780 s_heightTex[2]（r=height,g=velocity）+s_heightStaging 同格式，4K 1:1 档 2×4096²×8B≈268MB；海洋路径 dx11_ocean.cpp:647/:682 实为 RGBA16F 且经 oceanResCap 封顶 1024（dx11_ripples.cpp:421，仅 16MB）——按「ocean」找不到 RG32F，实施者勿走错门）；g_pixelBuffer 4K 常驻懒分配。验收：/perf+截图对照。
22. **现代化组**（渐进）⌛：strict aliasing UB（dx11_sky.cpp:2780）、rand()→mt19937/xorshift、逐像素 powf/exp→LUT/AVX2、sRGB SRV 硬件解码、clock()→steady_clock、atof/substr→from_chars/string_view、结构化错误码、__DATE__ 可复现构建。验收：逐项专项。

## 7. 合规与不做清单

- 不做：不重写；不开 UNITY_BUILD/LTCG（refine2 §6 结论沿用）；播放器不强推 fbx 同构；sky 域改动避让活跃事务热区。
- 不动：`src/pay/`、`tools/paycrypt`（LICENSE）；`3rd/`、`src/ucl_hash/`（vendored）。
- 规范：临时产物只进 `temp/`、`build_*/`；测试必带 `--exit-sec 5`；禁直接 cmake（build.bat/install.bat）；禁 PowerShell；新代码禁 g_viewer 直引（经 viewer_access.h）；禁往 >500 行函数尾追加（#3114）。

## 8. 验收规范（全局）

纯搬运项 `git diff --stat` 核验；改写类独立提交逐处 diff 核验；build.bat 零新警告/install.bat（主分支）；`--exit-sec 5` 冒烟回归集（启动出图、切图、粒子开关、编辑器进出）；行为类改动附 /perf 前后对比；gate 基线只降不升；着色器改动热重载组毫秒级回滚。

## 9. 执行顺序与进度表

| # | 项 | 级 | 预估 | 前置 | 状态 |
|---|---|---|---|---|---|
| 1 | 激活集断链修复+同生共死校验 | P0 | 0.5d | — | ✅ #3292(288dfdf57) |
| 2~6 | s_thumbRetry/worker装甲/ocean_grid同步/mutex处置/debug_server回环 | P0 | ~2d | — | ✅ #3293(640570224)/#3294(dcb1719ad)/#3295(dbcd032a8)；**证伪**：三域kickBgCompile风暴不成立(s_bgTriedGen去重已存在) |
| 7~9 | 静默损坏组/着色器规范化/竞争泄漏组 | P0 | 2~3d | — | ✅ #3296(0d61c8b35/c4295f84a/26bd5a828)/#3303(4b86b7f7d+a6af37984)/#3311(4f79cac91+adc2d39ff)；**证伪**：ANI rate /60.0正确(jiffie)仅修注释 |
| 10~12 | b64/风状态机/重复家族去重 | P1 | 2~3d | — | ✅ #3301(7b37bb462)/#3300(00e15cf53)/#3307(7eac07109)；第二批 #3321 完成 LayerSnap 单源化+EQ弹窗公共化(d92ecf8,§10)；第三批 #3341 完成 octUV×4→octDirToDomeUV 单源化(72ef8db23,§11)；六格式动画/播放器骨架/rebuild三胞胎评估跳过维持(§7/API互异/重锚不到) |
| 13~18 | ornament/softbody/field/shader ALU/i18n/IO | P2 | 渐进 | perf基线✅ | ✅ #3300(29.7×)/#3298(05e7511)/#3304(aa886cf3f)/#3305(8commits)/#3323(f56b9e34a项18ab编辑器继承脏门+上传脏区传播、项18c粒子UAV清零合并、WebM端到端AV1硬编+44.1k→48k重采样FFT验证440/880Hz保真)；遗留：项16b/e/f经#3323复核跳过仍成立(f0_wp_lib事件门控/warp_ps已scissor bbox/flood_fill一次性操作) |
| 19~20 | 巨型函数续拆+editor_ui合并 | P3 | 各1~2d | 项20需#3207提交后rebase | ✅ #3306(219f4d6a1)/#3308(e0650356e+0a957c0d9)/#3309(697b2aa37+0ec6803c6)/#3310(dd023c1ef+844c4f4a6)/#3312(6e6372e55)/#3313(10commits)/#3314(beaa76824)；第三批 #3339/#3340 完成剩余（update/mainImplStartup/renderLeftPanel/RightPanel/handleCanvasInteraction/ensureEditorInitialized/renderMusicControlPanel/renderVideoControlPanel/renderThreadFunc/renderFrame/frame(sky)，见§11）；遗留：renderUI已由#3306拆、rpcParticle已由#3311拆 |
| 21~22 | 内存组(需批准)/现代化组 | P4 | 渐进 | — | ✅ #3319(2f0033762 项22: strict-aliasing修复/rand→mt19937(新src/rand_util.h,8文件)/exp→LUT(fx_cpu beautySmooth)/steady_clock/from_chars/SOURCE_DATE_EPOCH可复现构建; sRGB SRV与错误码评估跳过—16F无sRGB视图既定结论/bool+string错误面广收益有限)；#3322(8d681fcf1 项21: 帧组GPU合成editorGpuCompositeFrameGroup+undo 512MB预算物化(m_baseOff绝对号+滞回逐出+hist.bytes观测)+sky trail 2048²→1024²写-only场降分辨率-100MB+ripples RG32F→R16G16F -134MB(4K 1:1档268→134MB)+g_pixelBuffer 66MB懒分配(ensurePixelBuffer)；/perf idle无回归(单核0.82%)+截图对照+undo/redo冒烟) |

状态图例：⌛ 待办 / 🔄 进行中 / ✅ 完成（完成后本表更新并记录提交链）。

## 10. 第二批（遗留事项，5子事务 #3319~#3323）合并记录

worktree fcc-wtU~Y（分支 refine3/p4a~p4e，基于 4f91d0186），全部 --no-ff 合并入 main：
- U#3319 p4a-modernize → 项22 现代化组（提交链见 §9 行 21~22）
- V#3320 p4b-mega-split4 → 项19/20 剩余拆分（656b8425 update 1630→435 行拆 9 Pass 函数+4dc11b7d mainImplStartup 1820→1180 拆 4 函数+df04ecba editor_ui 左右面板拆 3 函数，纯搬运增删均衡）
- W#3321 p4c-dedup-big → 项12 剩余大件（d92ecf8 LayerSnap↔Layer 49 字段 EDITOR_LAYER_MIRROR_FIELDS 单源宏+mirrorLayerFields 模板双向+static_assert 计数断言，顺带补齐 restore 侧历史漏拷 pageBgStratum(#2951/#2952 同型防御生效)；EQ 弹窗 200×2→renderEqPopup 公共化；六格式动画/播放器骨架/rebuild 三胞胎评估跳过——各格式 API 互异+§7 不做清单+当轮 grep 重锚不到）
- X#3322 p4d-memory → 项21 内存组（见 §9）
- Y#3323 p4e-misc → 项18ab/c+项16 复核+WebM 端到端（f56b9e34+484c7f55；inheritSync contentGen 脏门+200ms 节流(静止期零哈希/编辑期≥12×降低)+纹理上传脏区传播(局部笔刷重画≈1.7%像素)+粒子帧首 UAV 清零合并(kCSClearRangesSrc≤4 段单dispatch,3+N→1)+项16 三跳过复核维持+AV1 硬编端到端 44.1k→48k 重采样 FFT 440/880Hz 精确保真(旧 bug 客观证伪)）

合并冲突 2 文件手工语义合并（59e340f18）：editor.cpp editorInheritSync 融合 #3318 bool+synced 返回(overlay 重建依赖) 与 #3323 contentGen 门控+200ms 节流；particle_system_dx11.cpp physDefragPass 拆分形态与清零合并融合(anyFishBio 判定提前帧首+带参传递)。

合并后验收（#3291 主工作区）：install.bat exit0 零新警告(仅存量 getenv×3)+CTest 10/10+安装器 0.50.442 生成签名；冒烟纯色图 --exit-sec 5 exit0+粒子链路(active 423/kill_type/面板)+编辑器进出+new_canvas→layer.inherit→set_pixels 物化跟随 3600/3600 红px+undo 反向跟随归零+redo+perf idle 单核 0.92% 无回归。

遗留（已全部于第三批消化，见§11）：renderLeftPanel/renderRightPanel 主体已由 #3340 拆分至 173/480 行；sky trail gen/rad 写-only 场已由 #3341 整体移除（实测-31.8MiB/-2pass/帧）；animMode 帧组 GPU 合成路径触发口已由 #3318 解决+#3343 端到端验证。

后续补录：merge 59e340f18 含 anyFishBio 重复定义（编译失败修复未及时 commit），由风主 192868deb(18:43) 落库；V#3320 纯搬运丢色板 csActual（矩形高度 0→预设色板变线条+#2951 热区失效），由 #3327(69be20301) 修复——纯搬运拆分仍须 diff 逐块核对教训。

## 11. 第三批（剩余遗留，5子事务 #3338~#3343）完成记录

基于 main d07cbba34，worktree fcc-wtZ1~Z5，全部 --no-ff 合并入 main（零冲突）：
- Z1#3338 p5a-misc18 → **核验结案**：项18剩余7件已由第一批K#3305落地于基线祖先链（§9:92有载但:62条目行未打勾致误派单），Z1转逐条代码核验+复测收益数据（watch 0.0%CPU/screenshot 8201×/evictPixelCache 100×等），520fde0ec文档更正。教训：派单须查§9表+git log防重复劳动。
- Z2#3339 p5b-media-split → 项19媒体/player域拆分（b3d6f506f music 1394→8域+6b4384fda video 873→6域+a8075b0ae video_player renderThreadFunc 1028→12域，multiset/strip核验+冒烟三场景；renderUI跳过——#3306已拆<1000行）
- Z3#3340 p5c-editor-split → 项19/20 editor域续拆（668f877f7 renderLeftPanel 1385→173+1f75fe09a renderRightPanel 1541→480+35021c8a0/a044b95/6a49ef18d/f4004ca6c handleCanvasInteraction 1999→477拆11函数+d4c1e1a56/b9114b78b/d5f6ca7dc/c0f9e2e08 ensureEditorInitialized 1400→360拆6函数(子事务#3354实施)；rpcParticle跳过——#3311已拆主函数仅33行；verify_move lost=0~5全为控制流等价转换）
- Z4#3341 p5d-sky-final → sky域收尾（706284011 trail写-only场整体移除实测-31.8MiB/-2pass/帧(保留trailTanD+足迹环两活链)+72ef8db23 octUV×4→octDirToDomeUV单源化13调用点委托+256a4afa7 frame 1545→151行薄分发表5域函数，verify_split 483行比对全同）
- Z5#3343 p5e-shader-misc → shader/renderFrame杂项（f534ae2c6 f2_waypoint_school 1466→壳+10子域include拼接零差异+b64c3ed37 adjust_ps uniform哈希~670ALU/像素+11355b389 renderFrame 1546拆分cherry-pick#3308已验证成果；animMode RPC验证口——#3318已解决触发口，端到端GIF冒烟PASS）

合并后验收（#3291 主工作区）：install.bat exit0 **零新警告**+CTest 10/10+安装器0.50.453生成签名安装；冒烟纯色图--exit-sec 5 exit0+编辑器进出RPC(active:true/layers:1)+粒子面板+发射器添加。

遗留：ensureEditorInitialized commit3 已由 #3356 完成（43a96b00e SVG矢量+blit尾段149行→editorInitSvgBlitTail + 2459eb3aa ora doc setup 112行→editorInitOraDocSetup，主函数355→89行调度器化，verify LOST=0+字节级自校验+冒烟全过，合并后 install.bat 0.50.456 零新警告+CTest 10/10+编辑器进出RPC验证）；worktree fcc-wtZ1~Z6及分支refine3/p5a~p6已合并可清理（连同第一批fcc-wtA~T/第二批fcc-wtU~Y）。

工时口径注记（#3283 二轮）：分组预估值与行内细项加总存在 0.3~0.5d 级舍入偏差（「2~6 ~2d」细项定量 ~1.6d；「7~9 2~3d」细项定量 1.5~2.5d+项 9 渐进），冲突时以细项为准；#3284 补收条目并入对应细项，本表预估值不变。