// ============================================================================
// fcc — 主循环UI交互/休眠门/导航/ImGui建帧/物理段 拆分 (#3313 refine3项19第6弹, 纯搬运)
// 原 mainImpl 3478..3875, 行为零变更;
// include 块与 main_frame_pre.cpp 同源(+wake_registry.h 休眠门).
// ============================================================================
#include "crt_safe.h"
// vendored 3rd 头噪音隔离(#3086/G-5): backward.hpp 的 getenv/fopen 触发 C4996
#pragma warning(push)
#pragma warning(disable : 4996)
#include "backward.hpp"
#pragma warning(pop)

#include "config.h"
#include "cpu_affinity.h"  // CPU 选核（--cpu-affinity / fcc.json display.cpu_affinity）
#include "curve.h"
#include "adaptive_quality.h"  // 弱GPU自适应画质
#include "dyn_mode.h"          // (#3443) 动态模式门控(静态档粒子冻结→休眠判据)
#include "media_gate.h"        // #2654 媒体前台期(视频/动图)后台物化让路判定
#include "image_list.h"
#include "softbody.h"
#include "softbody_gpu.h"
#include "softbody_render.h"
#include "scene_snapshot.h"  // scenesnap::dirty (#2795 前缀缓存回放标脏)
#include "viewer.h"
#include "viewer_access.h"  // #3131 全局观视态→vacc 分域访问器

#include "file_association.h"
#include "avif_codec.h"
#include "tex_limits.h"  // g_pixelBuffer, g_fboW, g_fboH（回读缓冲状态）
#include "i18n.h"
#include "fcc_version.h"

// stb_image_write 实现体在 image_save.cpp (FB 1/4 导出)
extern "C" int stbi_write_jpg(char const* filename, int w, int h, int comp, const void* data,
                              int quality);
#include "image_ops.h"
#include "image_save.h"
#include "image_transform.h"
#include "input_handler.h"
#include "input_events.h"
#include "pointer_input.h"  // WM_POINTER统一触摸/压感笔输入
#include "input_core.h"     // (#3049) 统一事件系统: WndProc事件入队+帧手势判定+查询
#include "mouse_sampler.h"  // 统一鼠标位置采样/平滑（固定频率, 帧率无关）
#include "keybind_system.h"
#include "log.h"
#include "platform_time.h"
#include "preloader.h"
#include "busy_indicator.h"    // #2103: 后台忙碌提示(图片左下角黑边黄字)
#include "capture_recorder.h"  // #2304: 退出收尾录制/完整帧时点tick
#include "render_backend.h"
#include "renderer.h"
#include "tip_dismiss.h"   // #2836: toast「不再提示」链接点击拦截
#include "ui_theme.h"
#include "settings_ui.h"
#include "sfx_file.h"  // fccaudio::ensure() 启动预热(COM MTA主线程永驻)
#include "file_write_guard.h"
#include "texture_cache.h"
#include "fpk.h"
#include "font_registry.h"
#include "particle/particle_ui.h"
#include "particle/particle_registry.h"  // gen期lua登记数据完成度判定
#include "particle/insect_config.h"
#include "particle/particle_mesh.h"
#include "particle/mesh_cut_gpu.h"  // #2605风主#12343: GPU mesh任意切割模块自测钩子
#include "vendored_stb_write.h"
#include "photo_editor/editor.h"
#include "svg_anim.h"   // (#3042 S3) SVG SMIL/CSS 动画看图时钟推进
#include "photo_editor/editor_ui.h"
#include "fcp_format.h"
#include "fcp_crypto.h"      // (#3036) needsPassword — 加密档gate前移
#include "fcp_password_ui.h"   // (#3038) 加密档待密码输入: 启动期保窗判定
#include "screenshot_tool.h"
#include "self_installer.h"  // 自安装单文件(--installer/安装GUI)
#ifdef FCC_SELF_SEAL
#include "self_seal.h"  // #2413(风主令): Release 运行期 MD5 自校验
#endif
#include "share_program.h"  // #2410: 分享程序(挂载媒体启动重定向/制作)
#include "cache_paths.h"
#include "str_convert.h"  // (#2635) fcc::utf8ToPath: UTF-8 路径必须经其转 fs::path(文件前部 covAnimKindFor 等即需)
#include "gen_warmup.h"     // #2203 安装期全量暖机链(gen CLI 入口调用)
#include "updater.h"        // 自动更新(--update-download 独立下载stage + init)
#include "crash_report.h"   // 崩溃捕获/报告/issue 提交/加星检测(docs/pay.md §4.6)
#include "env.h"            // 全局状态统一单例(远程调试)
#include "engine/engine.h"        // 引擎核心 Object/Node/WorldTree (refine-plan P0)
#include "engine/engine_rpc.h"    // engineBootstrap/JSON RPC 通道
#include "fcc_rpc.h"        // 通用RPC分发(app/env/particle/fbx域)
#include "debug_server.h"   // --debug-server HTTP调试服务 + --host客户端
#include "llm/llm_agent.h"  // AI助手agent(worker线程; 退出时shutdown join)
#include "main_dispatch.h"  // 主线程任务分发(fbx等rpc域的主线程路由)
#include "thumb_gen_cli.h"  // --gen-thumb 无头缩略图生成(资源管理器Shell扩展后端)

#ifdef _WIN32
#include "dx11_context.h"
#include "dx11_texture_api.h"  // dx11Create/Destroy/UpdateTexture
#include "warp_boot.h"  // (#2345) WARP首图先行呈现
#include "dx11_ripples.h"
#include "dx11_sky.h"
#include "dx11_ocean.h"
#include "dx11_ocean_grid.h"  // #2233 adoptGridStep 泵段统一推进
#include "dx11_ocean_fft.h"   // oceanfft precompileShaders (gen)
#include "contour_fit_gpu.h"  // contourGpu precompileShaders (gen)
#include "gpu_profiler.h"     // GPU timestamp query pass级剖析
#include "weather_system.h"   // 动态天空/体积云/海洋 天气状态
#include "dx11_sway.h"
#include "sway_recog_gpu.h"  // kMaskRes (sway 槽识别分辨率)
#include "dx11_ornament.h"
#include "shader_manager.h"    // shader 外部化+热重载
#include "hot_reload.h"        // 资源热重载中心(watcher+后台编译+扩展监视)
#include "hot_reload_error.h"  // 热重载报错窗口休眠门控(isErrorWindowOpen)
#include "fx_curve_mask.h"
#include "platform_win32.h"
#include "desktop_wallpaper.h"
#include <windowsx.h>
#include <tlhelp32.h>
#include <mmsystem.h>  // timeBeginPeriod/timeEndPeriod
#include "watchdog.h"
#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "winmm.lib")
#endif

#include "wake_registry.h"  // 序16: 唤醒源注册表(休眠门聚合判定+即时唤醒事件)

#include "gif_player.h"
#include "webp_player.h"
#include "cursor_player.h"

// 付费体系唯一明文入口（src/pay/pay_stub.h，实现位于 *.cpp.enc 密文模块）。
// 明文侧禁止 include pay_core.h 等密文模块内部头
// （金额/资格语义不得泄漏到密文模块之外，docs/pay.md §3.1 / §4.1.3）。
// P4：通道安装同样以本地声明触发（不 include pay_channel.h——该头引 pay_ui.h，
// decryptset 降级态下 pay_ui.h 为空头会导致 main_dx11 编译断链）。
#include "pay/pay_stub.h"
#include "pay/pay_site.h"     // telemetryActiveAsync (活跃遥测 #12413)
namespace pay {
namespace channel {
void install();
}
}  // namespace pay

#include "main_dx11_internal.h"
#include "imgui_freetype.h"

#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <eh.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <io.h>
#include <iostream>
#include <string>
#include <nlohmann/json.hpp>
#include <mutex>
#include <set>
#include <thread>
#include <condition_variable>  // 粒子GL线程帧邮箱
#include <functional>          // std::function任务队列

#include "argparse.hpp"

namespace fs = std::filesystem;

#include "media_api.h"
#include "plugins/plugin_host.h"
#include "plugins/mpv_fetch.h"  // applyPendingSwaps(启动期dll占位换名)
#include "airwave.h"            // 声浪/声场系统(主体内置)

// ============================================================================
// (#3313) frameUiSleepGateStep: 原 mainImpl UI交互/休眠门段(纯搬运, 行为零变更).
// 原行 3483..3685: 交互拖动判定/静态场景签名门/唤醒快照/edIdle跳帧/主休眠门;
// 返回 true = 跳帧 continue(edIdle或主休眠门命中, 原循环内continue语义);
// frameContentChanged/dirtyWasSet/sceneSigStatic 引用传出(渲染门消费);
// s_prevSig/s_edIdleNextWake 等 static 随函数内化.
// ============================================================================
bool frameUiSleepGateStep(double curTime, bool& frameContentChanged, bool& dirtyWasSet,
                          bool& sceneSigStatic, double& s_widCompNextDueT) {
            {
                bool animating =
                    vacc::zoomAnimating() || vacc::rotAnimating() || vacc::isDragging();
                // (#2678) 编辑器画布交互/反色光标移动同属交互手势期: 拖动/缩放
                // 用外, 画笔/橡皮hover光标跟随鼠标也必须收缩呈现队列(latency=1+
                // 首帧RESTART清积压)。呈现管线恒2帧+DWM合成 = 屏幕显示的光标
                // 滞后硬件鼠标指针2-3帧(60Hz屏≈50ms) = "画笔光标不实时跟随鼠标"
                // 的根因; 收缩后显示端立即吃当前帧, 光标逐鼠标消息跟手。
                bool editorGesture =
                    editor::isEditorActive() &&
                    (editor::editorCanvasInteracting() || editor::editorCursorFollowing());
                dx11SetInteractiveDrag(animating || editorGesture);
                bool overlayActive = g_overlay.isDrawing || g_overlay.isDraggingPoint ||
                                     g_overlay.isDraggingCurve || g_overlay.hoverCurveIdx >= 0;
                bool hasVisibleCurves = hasSoftbodyCurves(g_overlay.currentCurves());
                bool softBodyActive = hasVisibleCurves || g_softbody.active;
                // 树林/草地摆动持续动画 (微风/声浪驱动) — 不可休眠
                // 挂饰摆动同理 — 不可休眠
                bool swayAnimating = hasWindSwayCurves() || dx11orn::shouldRun();
                // (#2665) 合成期动画不逐帧点亮信息栏: showInfoBar逐帧置needsUpdate=dirty恒真
                // (xin左键按住态实锤loopFps 10.7/逐帧渲染); vid窗跟窗独立于宿主渲染,
                // 松手后正常路径(贴顶/hover)补一次点亮。同#2642低性能硬件冻结语义。
                if (animating && !dx11WidCompositionActive()) vacc::showInfoBar();
                bool needsRefresh =
                    vacc::infoBarVisible() ||
                    vacc::toastVisible() ||   // (#2868) 挂起挽留期照常渲染
                    vacc::hoverTipVisible();  // (#2876) hover 提示面板显示期照常渲染
                bool pendingLoad = !vacc::pendingImage().path.empty();
                // (#2678) 预加载暂停门控: 首图/切图在飞期让出CPU给主链出图
                // (弱机解码风暴饿死主线程实锤); 落定后worker自动恢复预载。
                setPreloadPaused(pendingLoad);
                bool videoPlaying = vacc::isVideo() || vacc::isAnimatedGif() || vacc::isMusic();
                bool fbxPlaying = vacc::fbxDriver().isLoaded() &&
                                  vacc::fbxDriver().isAnimated() && !vacc::fbxDriver().isPaused();
                bool uiActive = isSettingsOpen() || isPhysicsParamsOpen() || isCurvePhysicsOpen() ||
                                isAssocPromptOpen() || crashrep::isCrashReportWindowOpen() ||
                                hotreload::isErrorWindowOpen() ||  // 报错窗口打开期间不休眠
                                editor::isEditorActive() ||
                                (particles::g_particleUI &&
                                 (particles::g_particleUI->isPanelOpen() ||
                                  // RPC/扩展发射器/面板slot组在跑 — 数据在场即激活(#10227)
                                  particles::g_particleUI->hasMainEmitters() ||
                                  particles::g_particleUI->hasFsEmitters())) ||
                                plugins().hasDrawCallbacks() ||
                                // (#2220) ImGui 弹窗(右键菜单/下拉框/模态框)或独立
                                // 面板打开期间不休眠 — 弹窗是活动 UI, 其 hover/点击
                                // 依赖渲染帧消费 ImGui 事件队列(消息泵只入队); 休眠
                                // = NewFrame 停 = 事件停滞: 菜单点击无反应/迟一拍
                                // 执行/卡死感(键盘走 keybind 不受影响)。
                                anyPanelOrPopupOpen();
                // (#2678) 静态场景签名门 — UPLW(Intel集显)路径每帧 GPU 渲染+全帧
                // 回读(Map 4K 实测~300ms)+ULW, 信息栏常驻(cursorHideDelay=10=不
                // 隐藏)时 needsRefresh 恒true → 静止画面也逐帧重渲染 = fps 2.6 +
                // 消息泵积压丢鼠标消息(风主"卡死30秒/交互迟钝"真凶)。签名 = 可能
                // 改变下一帧输出的全部 CPU 侧状态(鼠标位置/按键/几何/纹理/信息栏
                // 与 toast 状态及到期/图片隐藏/UI 活动/角钮淡入淡出): 签名未变 +
                // 特效全禁(无连续动画源) + dx11ScreenStatic()(memcmp连续≥3帧零
                // 变化, 零漏检权威) → 屏幕必然与已呈现帧一致, 按休眠路径跳过渲染
                // 与回读; 任一真实变化签名翻转自动唤醒(hover/tooltip由鼠标位置
                // 驱动, 信息栏/toast到期由到期布尔驱动, 缩放/拖动/粒子/水波/摆动
                // 等连续动画由上方 animating/overlay/curves/sway/video 独立放行)。
                // (#2665) 合成期同样走签名门: vid窗自播满帧, 宿主UI按需渲染, 静态期零GPU
                if (dx11UplwActive() || dx11WidCompositionActive()) {
                    static uint64_t s_prevSig = 0;
                    static bool s_prevSigValid = false;
                    // (#2665风主实测) wid合成进入后2s内禁静态门: 装载(340ms)+vid窗SHOW
                    // +DWM首合成链完整建立前, 静态休眠会停主窗帧提交 → DWM不重合成
                    // vid层 = "直通默认无画面需点击"(点击→签名变→新帧→DWM醒)。
                    static double s_widCompEnterT = -1e9;
                    if (dx11WidCompositionActive() && !s_prevSigValid)
                        s_widCompEnterT = curTime;   // 合成期首个签名拍=进入时刻
                    const bool widCompGrace =
                        dx11WidCompositionActive() && curTime - s_widCompEnterT < 2.0;
                    uint64_t sig = 1469598103934665603ull;   // FNV-1a 基数
                    auto mix = [&sig](uint64_t v) {
                        sig ^= v;
                        sig *= 1099511628211ull;
                    };
                    // 鼠标位置用 viewer 侧采样(trackCursor每帧更新, 休眠路径
                    // 照常新鲜); ImGui io.MousePos 仅 NewFrame 才消费事件队列,
                    // 静态跳帧期间停更=不能作唤醒信号。按键/滚轮/点击由各自
                    // handler 置 needsUpdate/isDragging 独立唤醒, 不进签名。
                    mix((uint64_t)(int64_t)vacc::lastMouseX());
                    mix((uint64_t)(int64_t)vacc::lastMouseY());
                    const float geomF[4] = {vacc::offsetX(), vacc::offsetY(),
                                            vacc::scale(),
                                            (float)vacc::rotation()};
                    for (float f : geomF) {
                        uint32_t bits;
                        memcpy(&bits, &f, 4);
                        mix(bits);
                    }
                    mix((uint64_t)(intptr_t)vacc::textureId());
                    mix(std::hash<std::string>{}(vacc::currentSource()));
                    mix(vacc::infoBarVisible() ? 1ull : 0ull);
                    mix(vacc::now() > vacc::infoBarHideTime() ? 1ull : 0ull);
                    mix(vacc::toastVisible() ? 1ull : 0ull);   // (#2868) 含挂起态: 挽留/清理唤醒
                    mix(vacc::hoverTipVisible() ? 1ull : 0ull);   // (#2876) hover 面板状态入签名(显示/挽留/清理唤醒)
                    mix(vacc::toastText().size());
                    mix(vacc::hoverTipText().size());   // (#2876) hover 文本变化驱动唤醒
                    mix(vacc::imageHidden() ? 1ull : 0ull);
                    mix(aq::effectsDisabled() ? 1ull : 0ull);
                    mix(uiActive ? 1ull : 0ull);
                    mix(imgCornerFadeAnimating() ? 1ull : 0ull);
                    if (dx11WidCompositionActive()) {
                        // 合成期无UPLW回读镜像(dx11ScreenStatic恒false): 签名未变+特效全禁
                        // = 屏幕与已呈现帧一致(vid窗自播, UI静止) — 周期进度刷新由
                        // s_widCompNextDueT 驱动(休眠门与doRender两处), 不依赖回读memcmp
                        sceneSigStatic = !widCompGrace && s_prevSigValid && sig == s_prevSig &&
                                         aq::effectsDisabled();
                    } else {
                        sceneSigStatic = s_prevSigValid && sig == s_prevSig &&
                                         aq::effectsDisabled() && dx11ScreenStatic();
                    }
                    s_prevSig = sig;
                    s_prevSigValid = true;
                }
                // 签名静态时 needsRefresh(信息栏常驻)不再强制渲染 — 屏幕已正确
                const bool refreshGate = needsRefresh && !sceneSigStatic;
                // 序16: 唤醒判据快照（每迭代算一次，注册表谓词只读此快照/全局）
                wake::FrameCtx wctx;
                wctx.now = curTime;
                wctx.sceneSigStatic = sceneSigStatic;
                wctx.widCompositionActive = dx11WidCompositionActive();
                wctx.widCompDue = curTime < s_widCompNextDueT;
                wctx.needsUpdate = vacc::needsUpdate();
                wctx.animating = animating;
                wctx.editorGesture = editorGesture;
                wctx.overlayActive = overlayActive;
                wctx.hasVisibleCurves = hasVisibleCurves;
                wctx.softBodyActive = softBodyActive;
                wctx.swayAnimating = swayAnimating;
                wctx.needsRefresh = refreshGate;   // 已含签名门（静态期不强制渲染）
                wctx.pendingLoad = pendingLoad;
                wctx.videoPlaying = videoPlaying;
                wctx.fbxPlaying = fbxPlaying;
                wctx.uiActive = uiActive;
                wctx.imguiInputPending = s_imguiInputPending;
                wake::setLastCtx(wctx);   // 诊断快照(/wake 端点逐源求值)
                // (#15140) 编辑器静止跳帧: editorFrameNeeded(自主判定鼠标/在飞管线/
                // 手势)=false 且无投递任务/截图/采集/待进入 → 跳过整帧(建帧/渲染/
                // present), 迭代率=空转率, 对齐看图静态休眠语义(风主令: 无变化时
                // 应 500+fps)。mainThreadPump 在循环顶先行, 同步rpc投递即醒不挂起;
                // pump 内 Post 的新任务(如 enter 完成回调)下迭代 hasPending 唤醒。
                // 每 0.5s 醒一帧走正常渲染: 刷新信息栏/perf 面板的 fps 数字显示
                // (edIdle 路径已把空转迭代率喂进 updateFramePerfStats, 醒帧把
                // ≈迭代率数字画上屏), 且 renderFrame 的 showInfoBar 刷新编辑器
                // 信息栏"持续显示"语义(翻转才置needsUpdate, 不再自锁)。
                const bool edIdle = editor::isEditorActive() && !editor::editorFrameNeeded();
                static double s_edIdleNextWake = 0;
                // 序16: 跳帧门 = kEdIdleGate 唤醒源聚合（脏/输入/待进入/截图/采集）
                // (#3443/#16790风主令·闪烁根修) 静态/节能档不走跳帧: 跳帧期
                // dx11Present 重画内容与渲染帧不一致(FLIP_DISCARD+ImGui层) =
                // 信息栏/粒子/树林草地疯狂闪烁; 改为每帧完整渲染(特效计算
                // 冻结省算力→帧率高于动态档 = 算力节省证明), 休眠门同步跳过。
                if (edIdle && curTime < s_edIdleNextWake &&
                    !wake::anyWake(wctx, wake::kEdIdleGate)) {
                    // (#15140) 静止空转: 渲染帧率口径统一由 dx11LoopIterationTick
                    // (主循环每迭代计数)供给 loopFps → 渲染帧 v.fps=迭代率; 空转
                    // 迭代间隔喂 perf 统计(perf 面板 frameMs 口径含空转=真实吞吐),
                    // currentTime 推进使 fps bucket 闭合; mainThreadPump 在循环顶
                    // 已消费投递, 跳帧不丢任务(同步 rpc 必达)。
                    static double s_idleLastT = 0.0;
                    double _itNow = platformGetTime();
                    float _idleFrameMs = 0.f;
                    if (s_idleLastT > 0.0) {
                        double d = _itNow - s_idleLastT;
                        if (d > 1e-4)
                            _idleFrameMs = (float)d;   // perf 口径: 空转帧=迭代间隔
                    }
                    s_idleLastT = _itNow;
                    // (#15140) 高精度短睡眠: std::this_thread::sleep_for(500us) 经
                    // MSVC STL → Sleep(1) 实际睡 ~1.7ms(系统 tick 粒度, 实测跳帧
                    // 迭代率被压 415fps), Win10 1803+ HIGH_RESOLUTION waitable
                    // timer 精确百 us 级 — 静止空转达 500+fps(风主令)。
                    // 序14/16: 定时器 + 唤醒事件双等待（notify() 先到即醒，有界兜底）。
                    wake::idleSleepUs(500);
                    vacc::setNow(platformGetTime());
                    FramePerfTimings idlePerf = {};
                    idlePerf.frameMs = _idleFrameMs;
                    updateFramePerfStats(idlePerf);
                    return true;
                }
                // (#15140) 到期醒帧(走正常渲染一帧)后跳帧: 醒帧刷新信息栏与 perf
                // 面板的 fps 数字(≈空转迭代率)上屏。仅"到期"才推进: needsUpdate 驱动
                // 帧不刷(收割完成后剩余跳帧窗口立即生效, 不空转渲染)。
                // (#2983-R7风主令) 编辑器静止跳帧窗口 0.5s → **30ms**: 编辑模式严禁
                // 超过 30ms 的无帧间隔(旧 0.5s 步进使待呈现内容[门控装配/底图补齐/
                // 合成脏]靠醒帧推进=风主实锤"进入编辑延迟数秒、鼠标一动就变快")。
                if (edIdle && curTime >= s_edIdleNextWake)
                    s_edIdleNextWake = curTime + (editor::isEditorActive() ? 0.030 : 0.5);
                // 序16: 主休眠门 = kSleepGate 唤醒源聚合判定（短路求值，命中即醒）。
                // 旧 ~18 项布尔与链逐项映射进注册表（含 #2678 待进入编辑器、#2220
                // 欠屏、#13683 缩略图采集、#2665 wid 合成期到期醒帧等历史漏项修复）；
                // 新子系统在自身模块内 wake::add() 注册条件，不再需要改本处。
                // 漏项由进循环前的类别审计 + debug-server /wake 枚举核对兜住。
                // (#3450修正#3443/#16790) 静态档恢复休眠跳帧:
                //   #3443 曾禁静态/节能档跳帧("跳帧期 dx11Present 重画内容与
                //   渲染帧不一致=闪烁"→改每帧完整渲染, GPU 机每帧~1ms 成本可
                //   忽略, 目标680fps); 但 WARP 软光栅 VM(win10 无显卡虚拟机)
                //   全屏渲染≈100-900ms/帧 → 帧率<10fps(风主令#16841)。
                //   静态档特效钟全冻结, 画面真正静止 → 恢复跳帧: 跳帧帧零渲染
                //   零 Present(渲染段整段跳过, GPU 零写), 屏幕保持上次上屏帧
                //   (#2361 "跳帧帧无新内容"语义, 与 edIdle 门/动态档休眠门同
                //   机制); 触发帧(天气参数变化/缩放静定/昼夜tick)由
                //   consumeRenderTrigger 唤醒渲染一帧。节能档粒子/水波仍逐帧
                //   动画, 维持每帧渲染不跳帧。动态档休眠逻辑不变。
                //   跳帧期昼夜钟由 dayNightStep 推进(防 5s/1s tick 死锁),
                //   缩放静定/参数代数由主循环帧首 note* 推进(#3450 上移至本
                //   休眠门之前)。
                const bool staticIdle = dynmode::isStatic() &&
                                        !dynmode::consumeRenderTrigger();
                if ((staticIdle || !dynmode::oceanSkyGated()) &&
                    !wake::anyWake(wctx, wake::kSleepGate)) {
                    wake::idleSleepUs(500);   // 定时器到点或唤醒事件先到者醒
                    return true;
                }
                dirtyWasSet = vacc::needsUpdate();
                // (#2678) 编辑器光标移动=内容变化: 必须逐帧重绘+上屏, 否则反色光标
                // 停在旧位置(vsync静态门控跳帧 = 风主"画笔光标不实时跟随鼠标")
                // 序16: 内容放行 = kContentChanged 唤醒源聚合（脏/手势/曲线/媒体/采集）
                frameContentChanged = wake::anyWake(wctx, wake::kContentChanged);
                vacc::clearNeedsUpdate();
                return false;
            }
}
// ============================================================================
// (#3313) frameNavActionStep: 原 mainImpl 导航动作段(纯搬运, 行为零变更).
// 原行 3687..3757: 延迟删除/改名/退出清理/桌面壁纸外部变更与Clone持久化/
// 延迟导航消费; s_lastViewSave 等 static 随函数内化; tNav 引用传出.
// ============================================================================
void frameNavActionStep(double curTime, double& tNav) {
            // 消费延迟删除（Del/菜单仅排队；此处再 stop/回收站/导航，避开按键回调撞 mpv）
            processPendingDelete();
            // 消费延迟改名（F2对话框确认后排队；同样避开渲染回调撞 mpv）
            processPendingRename();
            // (#2573自锁根修) 同上: 退出前关设备再清GPU缓存(勾选时)
            if (vacc::shouldExit()) {
                selfinst::flushGpuCacheCleanOnExit();
                fccForceExitNow(0, 200);
            }

#ifdef _WIN32
            // 桌面模式：检测外部壁纸修改 → 自动取消桌面背景并退出
            if (desktopWallpaperConsumeExternalChange()) {
                LOGD("[desktop] external wallpaper change → disable + exit\n");
                desktopWallpaperDisable();
                vacc::requestExit();
            }
            // 桌面 Clone 模式：定期持久化缩放/位移（进程被杀后能恢复）
            if (desktopWallpaperIsActive() && g_config.desktopWallpaperMode == 2) {
                static double s_lastViewSave = 0;
                static float s_savedScale = -1, s_savedOX = 0, s_savedOY = 0;
                if (curTime - s_lastViewSave > 1.0) {
                    if (vacc::scale() != s_savedScale || vacc::offsetX() != s_savedOX ||
                        vacc::offsetY() != s_savedOY) {
                        g_config.desktopWallpaperScale = vacc::scale();
                        g_config.desktopWallpaperOffsetX = vacc::offsetX();
                        g_config.desktopWallpaperOffsetY = vacc::offsetY();
                        settingsSave();
                        s_savedScale = vacc::scale();
                        s_savedOX = vacc::offsetX();
                        s_savedOY = vacc::offsetY();
                    }
                    s_lastViewSave = curTime;
                }
            }
#endif

            // 消费延迟导航请求（由plugin线程通过cb_navigate_file/cb_remove_file_from_list设置）
            // 在renderFrame之前执行，避免同步loadTextureSync阻塞渲染线程
            {
                // deferredNavigateAbs 优先（来自remove_file_from_list等需要绝对索引的场景）
                int absIdx = vacc::navConsumeAbs();
                int delta = 0;
                int navigateTarget = -1;
                if (absIdx >= 0) {
                    int n = (int)vacc::images().size();
                    if (n > 0 && absIdx < n) navigateTarget = absIdx;
                } else {
                    delta = vacc::navConsumeDelta();
                    if (delta != 0) {
                        int n = (int)vacc::images().size();
                        if (n > 0) {
                            int newIdx = vacc::images().currentIndex() + delta;
                            while (newIdx < 0)
                                newIdx += n;
                            while (newIdx >= n)
                                newIdx -= n;
                            navigateTarget = newIdx;
                        }
                    }
                }
                if (navigateTarget >= 0) {
                    double _tNavStart = platformGetTime();
                    showImage(navigateTarget);
                    tNav = platformGetTime() - _tNavStart;
                    double _navMs = tNav * 1000.0;
                    if (_navMs > 20.0)
                        LOGW("[DEFER] showImage(%d) took %.0fms (slow!)\n", navigateTarget,
                                 _navMs);
                }
            }
}

// ============================================================================
// (#3313) frameImGuiBuildStep: 原 mainImpl ImGui建帧段(纯搬运, 行为零变更).
// 原行 3759..3793: 建帧限速(renderFrame/updateViewerFrameLogic分叉)+命中区
// 更新; s_imguiEverBuilt static 随函数内化; tUI 引用传出.
// ============================================================================
void frameImGuiBuildStep(double curTime, double& tUI) {
            double _tUIStart = platformGetTime();
            // 图片/Present 可不限帧；ImGui 建帧单独 ≤120fps 且 ≤主 FPS。
            // 跳过的帧复用上一帧 DrawData 做 Present。
            extern const char* g_uiStage;  // ui段细分标记(#9656卡顿定位,
            g_uiStage = "";                // 每帧重置; SLOW打印在帧尾读最后段值)
            clearPerfPanelDrawMs();
            static bool s_imguiEverBuilt = false;
            // 分段诊断标记
            g_curStageStr = "plugin.render";
            // 编辑器激活时：走正常renderFrame()（编辑器面板在renderFrame内渲染）;
            // 静止降频由上方 edIdle 跳帧门统一承担(跳帧迭代不进本段)。
            if (editor::isEditorActive() || g_pendingEnterEditor || !s_imguiEverBuilt ||
                s_imguiInputPending ||          // (#2665) 输入事件待消费: 绕过建帧
                                                // 限速立即NewFrame(修点击半秒延迟)
                shouldRebuildImGui(curTime)) {
                g_uiStage = "u.renderFrame";
                double _tRFS = platformGetTime();
                renderFrame();
                s_imguiInputPending = false;    // 事件已被本次NewFrame消费
                double _rfMs = (platformGetTime() - _tRFS) * 1000.0;
                if (_rfMs > 30.0) LOGW("[ui探针] renderFrame %.1fms\n", _rfMs);
                s_imguiEverBuilt = true;
                // 渲染完成后立即更新窗口命中区域：
                // 本帧新弹出的ImGui Popup（颜色调色板/下拉菜单等）此时已在g.Windows中，
                // 立即纳入命中区域，防止鼠标点击透穿到图片或桌面导致无法操作
                g_uiStage = "u.hitRegion";
                double _tHRS = platformGetTime();
                updateWindowHitRegion();
                double _hrMs = (platformGetTime() - _tHRS) * 1000.0;
                if (_hrMs > 30.0) LOGW("[ui探针] hitRegion %.1fms\n", _hrMs);
            } else {
                g_uiStage = "u.frameLogic";
                updateViewerFrameLogic();
            }
            tUI = platformGetTime() - _tUIStart;
}

// ============================================================================
// (#3313) framePhysicsStep: 原 mainImpl 布料物理段(纯搬运, 行为零变更).
// 原行 3800..3875: 固定步长累加器+自适应步数+切图冻结; 原 goto
// skipPhysicsFirstFrame(编辑器/视频/动图早退路径)转为函数早退return;
// s_lastFrameTime/s_physicsAccumulator/s_physStepsThisFrame/
// s_firstFrameSkipped static 随函数内化; physicsFixedDt/tPhysics 引用传出.
// ============================================================================
void framePhysicsStep(double curTime, unsigned dbgSkip, double& physicsFixedDt,
                      double s_prevFrameTotal, double& tPhysics) {
            // 布料物理更新 — 固定步长累加器(不受显示帧率影响)
            g_curStageStr = "physics";
            // 编辑器激活时: 暂停物理/粒子效果
            static double s_lastFrameTime = 0;
            static double s_physicsAccumulator = 0;
            static int s_physStepsThisFrame = 3;   // 本帧允许的物理步数
            static bool s_firstFrameSkipped = false;
            if (editor::isEditorActive() || vacc::isVideo() || vacc::isAnimatedGif()) {
                s_lastFrameTime = curTime;
                s_physicsAccumulator = 0;
                tPhysics = 0;
                return;
            }
            // 自适应步数: 根据上一帧总耗时动态限制物理步数
            // GPU管线饱和时(D3D11命令队列满→任何D3D11调用内部同步阻塞CPU)
            // 主动减少GPU负载，打破"帧慢→物理积压→GPU更忙→帧更慢"死亡螺旋
            {
                double _tPhysStart = platformGetTime();
                if (alwaysClothes()) {
                    g_config.clothEnabled = true;  // 设置里关掉也不允许
                    if (g_config.airwaveIdleMult < 1.0f) g_config.airwaveIdleMult = 1.0f;
                }

                // 第一帧: 物理已在主循环前就绪, 继续跑物理;
                // 仅修正 frameDt 避免跳过本帧物理
                if (!s_firstFrameSkipped) {
                    s_firstFrameSkipped = true;
                    s_lastFrameTime = curTime - physicsFixedDt;
                }

                float frameDt =
                    (float)(curTime - (s_lastFrameTime > 0 ? s_lastFrameTime : curTime));
                s_lastFrameTime = curTime;

                // 自适应: 用上一帧总耗时(含Present阻塞)判断GPU是否积压
                // 阈值设计(物理90Hz, dt=11ms):
                //   <22ms(45fps+): 全速3步  — GPU跟得上
                //   22~33ms(30~45fps): 2步  — GPU开始积压，减载
                //   >33ms(慢帧): 1步        — GPU积压，最小负载
                //   >150ms: 0步(跳过)       — GPU饱和，让GPU追赶
                // 梯度说明: >33ms给1步(不给2步) — div=256柔体每步~10ms时
                // 2步=20ms GPU → 帧≥38ms锁死25fps死循环(帧慢→补步多→更慢);
                // 1步: 帧≈12ms回升→稳态70-90fps, 物理频率等效70-90Hz接近满速, 布料观感平滑。
                // 注意: >66ms 区间必须保留 1 步(不能 0) — 冷启动期大量慢帧,
                // 若 0 步则柔体永不步进 → clothReady 永不就绪 → display-gate hold 全黑。
                if (s_prevFrameTotal > 0.150)
                    s_physStepsThisFrame = 0;
                else if (s_prevFrameTotal > 0.033)
                    s_physStepsThisFrame = 1;
                else if (s_prevFrameTotal > 0.022)
                    s_physStepsThisFrame = 2;
                else
                    s_physStepsThisFrame = 3;

                if (frameDt > 0 && frameDt < 0.25f) {
                    s_physicsAccumulator += frameDt;
                    // 切图进行中 (新图纹理未就绪): 冻结物理.
                    // 否则 checkSoftBodyRebuild 可能基于 currentImage 已切但 textureId 还是旧图,
                    // 对旧图 mesh 施加冲击 → "A 抖了2秒才显示B" bug.
                    // 冻结期间 hold frame 显示静止的 A, 等 B 纹理就绪后恢复物理.
                    bool imageTransitioning = !vacc::pendingImage().path.empty();
                    int maxPhysicsSteps = imageTransitioning ? 0 : s_physStepsThisFrame;
                    // (#3446风主令) 节能档局部物理(全图动感/局部物理)与动态档一致 —
                    // 逐帧步进(累积器+maxPhysicsSteps步数上限), 不做30fps节流
                    // (#3444 ecoDrain 30fps节流致节能档物理更新缓慢~1fps)。
                    // 静态档冻结由 updateSoftBody 内 dt=0 门控(仅参数变化放行)。
                    int physStepCap = maxPhysicsSteps;
                    while (s_physicsAccumulator >= physicsFixedDt &&
                           physStepCap-- > 0) {
                        plugins().physicsPreUpdate(curTime, (float)physicsFixedDt);
                        if (!(dbgSkip & 8)) {  // (#2354) FCC_DBG_SKIP bit3: 跳softbody step
                            if (!plugins().customPhysicsStep(curTime, (float)physicsFixedDt)) {
                                updateSoftBody((float)physicsFixedDt);
                            }
                        }
                        plugins().physicsPostUpdate(curTime, (float)physicsFixedDt);
                        s_physicsAccumulator -= physicsFixedDt;
                    }
                    if (imageTransitioning)
                        s_physicsAccumulator = 0;  // 切图期间不累积, 避免恢复后大 dt 冲击
                    else if (s_physicsAccumulator > physicsFixedDt * 3)
                        s_physicsAccumulator = 0;
                }
                physicsFixedDt = 1.0 / g_config.physicsFps;
                tPhysics = platformGetTime() - _tPhysStart;
            }
}


