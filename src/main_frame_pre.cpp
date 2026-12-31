// ============================================================================
// fcc — 主循环帧头/pre段/plugin段 拆分 (#3313 refine3项19第6弹, 纯搬运)
// 原 mainImpl 3433..3715(帧头/try块首两段), 行为零变更;
// include 块与 main_frame_input.cpp 同源(main_dx11.cpp 原全量包含集).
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

#include "gif_player.h"
#include "webp_player.h"
#include "cursor_player.h"

// 捐赠体系唯一明文入口（src/pay/pay_stub.h，实现位于 *.cpp.enc 密文模块）。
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
// (#3313) frameLoopHeadStep: 原 mainImpl 主循环帧头段(纯搬运, 行为零变更).
// 原行 3433..3546(while体内 try 前); 返回 true = --exit-sec 到期应退出主循环
// (原 break); frameStart/dbgSkip/t* 引用传出(后续段消费); s_exitSecStart 等
// static 随函数内化(每帧调用=原循环语义).
// ============================================================================
bool frameLoopHeadStep(int exitSec, bool& running, double& frameStart, unsigned& dbgSkip,
                       double& tPump, double& tHit, double& tInput, double& tCursor,
                       double& tPre, double& tPending, double& tNav, double& tDxBegin,
                       double& tPlugin, double& tPhysics, double& t3D, double& tPresent,
                       double& tVideo, double& tUI, double& tMesh, double& tPart,
                       double& tImGui) {
    static double s_exitSecStart = 0;  // --exit-sec: N秒后自动退出（调试用）
        frameStart = platformGetTime();
        // (#3082) 帧墙钟锚点: 开图冷启动期特效首draw的PSO/JIT与GPU积压
        // 探针回读在同帧堆叠→SLOW 50-60ms(前台卡顿)。供sky/粒子冷启动
        // 闸查询"本帧已耗墙钟", 帧首即设, 后段超22ms则顺延首批draw。
        dx11SetFrameWallStart(frameStart);
        g_frameNo++;                   // 主循环帧号(文件级定义见上方)
        // (#15140) 主循环迭代率喂入(每迭代, 含编辑器静止跳帧/看图休眠迭代)
        // — loopFps 口径从"渲染帧率"改为"主循环吞吐"(信息栏/日志/诊断同源)
        dx11LoopIterationTick();
        watchdog::beat(s_wdMainSlot);  // #9707 心跳(relaxed原子, 零成本)
        // (#2354) FCC_DBG_SKIP 调试跳段位掩码(仅诊断, 默认0=零行为变化; 120帧
        // 重读): 1=跳sky帧 2=跳ripples 4=跳sway 8=跳softbody step 16=跳ocean帧
        // — Intel单overlay地板22ms代码级二分定位用(三GPU对照实锤驱动特有)
        static unsigned s_dbgSkipBits = 0;
        static int s_dbgSkipFrame = -999999;
        if (g_frameNo - s_dbgSkipFrame >= 120) {
            s_dbgSkipFrame = g_frameNo;
            const char* e = fcc::envGet("FCC_DBG_SKIP");
            s_dbgSkipBits = e && *e ? (unsigned)strtoul(e, nullptr, 0) : 0;
        }
        dbgSkip = s_dbgSkipBits;
        // --test-crash: 主循环触发点（每帧计数, 180帧≈3秒后强制崩溃）
        crashrep::testCrashMainTick();
        // %TEMP% 日志总量预算(500MB)定期清理(风主令#11045; 内部60s节流,
        // 与日志开关无关 — 旧会话/插件日志也要清理)
        logHousekeepingTick();
        if (exitSec > 0) {
            if (s_exitSecStart == 0) s_exitSecStart = frameStart;
            if (frameStart - s_exitSecStart >= (double)exitSec) {
                LOGI("[fcc] --exit-sec %d 到期, 自动退出\n", exitSec);
                vacc::requestExit();
                running = false;
                return true;
            }
        }
        // 卡顿诊断：相邻帧间隔 >30ms 即打印（不受异常 short-circuit 影响）
        {
            static double s_lastFrameStart = 0;
            // (#2654诊断) FCC_STALL_SNAP_MS env覆盖快照阈值(默认2000): 启动波
            // 100ms级尖峰也抓全线程RIP现场+打印上一帧段归属, 数据锁定阻塞源
            static double s_snapMs = [] {
                const char* e = fcc::envGet("FCC_STALL_SNAP_MS");
                return e ? atof(e) : 2000.0;
            }();
            if (s_lastFrameStart > 0) {
                double dtMs = (frameStart - s_lastFrameStart) * 1000.0;
                if (dtMs > 30.0) {
                    extern const char* g_uiStage;
                    LOGD("[帧间隔] dt=%.1fms stage=%s ui=%s prev(pre=%.1f pump=%.1f nav=%.1f "
                             "ui=%.1f hit=%.1f vid=%.1f plug=%.1f phys=%.1f mesh=%.1f part=%.1f "
                             "3d=%.1f pres=%.1f dxb=%.1f)\n",
                             dtMs, g_curStageStr.c_str(), g_uiStage,
                             tPre * 1000.0, tPump * 1000.0, tNav * 1000.0, tUI * 1000.0,
                             tHit * 1000.0, tVideo * 1000.0, tPlugin * 1000.0, tPhysics * 1000.0,
                             tMesh * 1000.0, tPart * 1000.0, t3D * 1000.0, tPresent * 1000.0,
                             tDxBegin * 1000.0);
                    if (dtMs > s_snapMs)
                        dumpStallThreadSnapshot(dtMs, s_snapMs < 1000.0);
                }
            }
            s_lastFrameStart = frameStart;
        }

        tPlugin = tPhysics = t3D = tPresent = tVideo = tUI = tHit = 0;
        tMesh = tPart = tImGui = 0;
        tPump = tInput = tCursor = tPre = tPending = tNav = tDxBegin = 0;

        // (#2557) DX域窗口阶段已随dx11Init结束; 无特效图不kick粒子init时
        // 该事件无人标记 → glStormActive恒真 → SetWindowRgn被永久跳过。
        {
            static bool s_winPhaseMarked = false;
            if (!s_winPhaseMarked) {
                s_winPhaseMarked = true;
                glWindowPhaseMarkDone();
            }
        }

        // 主线程任务泵 — 每帧顶部无条件执行(mainThreadSync等待者在此
        // 完成; 配套lua renderDrawCallback try_lock_for防互等死锁, 详见
        // main_dispatch.h)。必须在消息泵/插件/渲染等一切可能阻塞的阶段之前。
        fcc::mainThreadPump();
        g_overlay.pumpSidecarAsync();  // (#2345) 后台解析的sidecar结果在主线程落地

        // 引擎世界树步进(refine-plan P0): deferred应用→tick遍历→deferred应用。
        // dt 首帧 0; 异常不逃逸主循环(节点脚本回调异常仅记日志)。
        {
            static double s_engLastT = frameStart;
            float engDt = (float)(frameStart - s_engLastT);
            s_engLastT = frameStart;
            if (engDt < 0 || engDt > 10.f) engDt = 0.f;   // 时钟回拨/挂起保护
            try {
                engine::WorldTree::get().stepFrame(engDt, (int64_t)g_frameNo);
            } catch (const std::exception& e) {
                LOGW("engine stepFrame exc: %s\n", e.what());
            } catch (...) {
                LOGW("engine stepFrame unknown exc\n");
            }
        }

        // (#2354/#2361) gpuDbg 帧界+收割: 关上一帧 DISJOINT 窗, 收割最老
        // 已完成 entry (非阻塞) — 必须在本帧任何 gpuDbgBegin 之前
        gpuDbgPoll();

        // #2012变体补复活帧检查点(deadline到期restore, 零开销轮询) —
        // owner=主线程(DX域), 与粒子owner任务同泵次序消费; GL worker帧循环
        // 移植DX时此调用丢失(64c56ed88), 扩展变体注册晚于part1-apply时
        // variantDomainCount=0早退无发射器且永不重建(#2365)
        particles::varRevivePollStep();
        return false;
}

// ============================================================================
// (#3313) framePreStep: 原 mainImpl pre 段(纯搬运, 行为零变更).
// 原行 3553..3666(try块内首段): 目录排序/粒子泵/视频补装/MPV关联/插件格式;
// s_mpvAssocState/s_pluginFormatsChecked static 随函数内化; tPre 引用传出.
// ============================================================================
void framePreStep(int fbW, int fbH, const std::string& pathArg, double& tPre) {
            g_curStageStr = "pre";
            double _tPreStart = platformGetTime();
            // pre阶段子段计时(SLOW定位)
            double _tSeg = platformGetTime();
            auto preSeg = [&](const char* tag) {
                double n = platformGetTime();
                if (n - _tSeg > 0.1)  // >100ms (platformGetTime单位=秒)
                    LOGD("[帧时序诊断] pre.%s %.0fms\n", tag, (n - _tSeg) * 1000.0);
                _tSeg = n;
            };
            // 目录列表后台排序完成：按路径保持当前项并刷新胶片条等
            if (vacc::images().pollAsyncSort()) {
                vacc::markNeedsUpdate();
                // 关键: 异步扫描刚发现新文件 (如启动时只传入 A.jpg, 扫描后才发现 B.jpg).
                // showImage(A) 在扫描完成前执行, 当时列表只有 A, 无法预加载 B.
                // 这里列表刚更新, 立即预加载当前图的邻居 → 用户切到 B 时命中缓存秒切.
                // (#2606#12285) dynPreloadCount(): 随启动内存预算伸缩, 钳[2,32]
                auto preload = vacc::images().preloadOrder(dynPreloadCount());
                for (int pidx : preload)
                    enqueuePreload(vacc::images().source(pidx));
                // (#3742) 同理补邻居视频预读: 首视频启动期提前装载后 showImage 可能早于
                // 列表就绪, 其尾部 prefetchNeighborMedia 因列表空而落空 → 下一视频永不预读
                prefetchVideoNeighbors();
            }
            preSeg("pollAsyncSort");
            // 粒子: 请求只 kick 异步线程；主线程每帧最多推进一档收尾 (禁同步阻塞)
            {
                bool openPanel;
                if (vacc::consumeParticleRequest(openPanel)) {
                    bool wantWater = hasWaterSurfaceCurves();
                    kickParticleInitAsync(openPanel, wantWater, fbW, fbH);
                }
            }
            g_curStageStr = "pumpParticle";
            // 仅视频/动图停粒子(解码抢 CPU)。音乐封面必须保留粒子特效。
            // (#2550) fbx查看器豁免 — 查看器粒子化渲染是显示本体(非特效
            // 装饰): fx=0时泵被拦 → s_partFinishStage 恒0 → 
            // particlesReadyFlag()=false → 粒子块门死锁 → 查看器粒子永
            // 不出场(3D黑屏, yun UHD630 fx=0直启glb实测stage=0恒定)。
            // 与粒子块门/清场块(#2550)同款豁免。
            if ((!aq::effectsDisabled() || vacc::fbxDriver().isLoaded() ||
                 vacc::pendingFbx().load) &&
                !vacc::isVideo() && !vacc::isAnimatedGif())
                pumpParticleAsync();
            preSeg("pumpParticleAsync");
            // #2233 grid分帧换装统一推进点(原dx11ocean::frame()内): 每帧恰好
            // 一次(主循环全帧覆盖, 含泵帧) — blob在帧顶mainThreadPump就绪后,
            // step1(VS+IL ~110ms Create)落进不Present的泵帧, 出图帧免这笔;
            // 无blob/已完成时零成本早退; 主线程且泵帧无Present=#2228铁律更稳
            dx11oceangrid::adoptGridStep();
            preSeg("gridAdoptStep");
            g_curStageStr = "pre2";

            // 延迟视频初始化（等待MPV插件异步加载完成）
            tryCompletePendingVideo();
            preSeg("tryCompletePendingVideo");
            // mpv就绪后重试挂起的fcp音频自动播放(首图秒开时序)
            imageOpsPollFcpAudio();
            preSeg("imageOpsPollFcpAudio");

            // MPV加载状态检测：MPV失败时自动取消视频/音乐关联
            static int s_mpvAssocState = 0;  // 0=未检测, 1=可用, 2=失败
            if (s_mpvAssocState == 0) {
                if (plugins().mpvAvailable()) {
                    s_mpvAssocState = 1;
                } else if (plugins().mpvFailed()) {
                    s_mpvAssocState = 2;
                    // MPV加载失败：自动取消视频关联
                    if (g_config.associateVideos) {
                        g_config.associateVideos = false;
                        unregisterVideoFileAssociationsAsync();
                        settingsSave();
                        LOGW("[关联] MPV插件加载失败，已自动取消视频关联\n");
                    }
                    if (g_config.associateMusic) {
                        g_config.associateMusic = false;
                        unregisterMusicFileAssociationsAsync();
                        settingsSave();
                        LOGW("[关联] MPV插件加载失败，已自动取消音乐关联\n");
                    }
                    // MPV加载失败且当前文件是媒体（视频/音乐）→ 无法播放，直接退出
                    // GIF 不再依赖 MPV（使用内置 AnimatedGIF 播放器）
                    if (vacc::isVideo() || vacc::isMusic()) {
                        LOGW("[fcc] MPV插件加载失败，无法播放媒体文件，退出程序\n");
                        vacc::requestExit();
                    }
                }
            }

            // v4: Plugin file format integration — after plugins finish loading,
            // scan directory for plugin-supported formats and add to image list
            static bool s_pluginFormatsChecked = false;
            if (!s_pluginFormatsChecked && plugins().pluginsScanned()) {
                s_pluginFormatsChecked = true;
                // 插件扫描完成后再检查关联提示（此时 MPV 状态已确定）
                if (vacc::embeddedDisplay() && !isAssocPromptOpen()) checkAssocPromptOnStartup();
                if (plugins().hasCustomFormats()) {
                    auto registeredExts = plugins().registeredExtensions();  // 锁内快照
                    // Determine the directory to scan (same dir as the input file)
                    fs::path inputPath(pathArg);
                    fs::path scanDir;
                    if (fs::is_directory(inputPath)) {
                        scanDir = inputPath;
                    } else {
                        scanDir = inputPath.parent_path();
                    }
                    if (fs::is_directory(scanDir)) {
                        int added = vacc::images().addPluginFiles(scanDir, registeredExts);
                        if (added > 0) {
                            LOGI("[fcc] Plugin formats: added %d files from %s\n", added,
                                     scanDir.string().c_str());
                        }
                    }
                }
            }
            tPre = platformGetTime() - _tPreStart;
            preSeg("mpvAssoc+pluginFormats");
}

// ============================================================================
// (#3313) framePluginUpdateStep: 原 mainImpl plugin 段(纯搬运, 行为零变更).
// 原行 3668..3715: 插件update回调(异常rethrow交外层try)/lua pump/声浪声场;
// s_pluginErrPrinted/s_airwaveErrPrinted static 随函数内化; tPlugin 引用传出.
// ============================================================================
void framePluginUpdateStep(double curTime, double& tPlugin) {
            // 插件 update 回调
            double _tPlugStart = platformGetTime();
            g_curStageStr = "plugin.update";
            // plugin阶段分段捕获, 精确定位异常源
            {
                static int s_pluginErrPrinted = 0;  // 只打印前5次(避免刷屏)
                try {
                    plugins().update(curTime);
                } catch (const std::exception& e) {
                    if (s_pluginErrPrinted < 5) {
                        s_pluginErrPrinted++;
                        LOGW("[fcc#7433] plugin.update异常#%d: %s\n", s_pluginErrPrinted,
                                 e.what());
                    }
                    throw;  // 继续抛给外层统一处理
                }
            }
            tPlugin = platformGetTime() - _tPlugStart;

            // ---- --lua 本地启动脚本 pump (文件级函数, 见 main 前) ----
            fccLuaPumpTick(curTime);
            // ---- --run <name> 扩展入口 pump(fcc.register_run/fcc.run) ----
            fccRunPumpTick(curTime);

            // 声浪/声场系统更新(主体内置) — 参数同步 + 固定60Hz步进 + 声场冲击分发
            // (不依赖mpv插件)
            {
                static int s_airwaveErrPrinted = 0;
                try {
                    airwave::frameUpdateAirwave();
                } catch (const std::exception& e) {
                    if (s_airwaveErrPrinted < 5) {
                        s_airwaveErrPrinted++;
                        LOGW("[fcc#1626] airwave.update异常#%d: %s\n", s_airwaveErrPrinted,
                                 e.what());
                    }
                    throw;
                } catch (...) {
                    if (s_airwaveErrPrinted < 5) {
                        s_airwaveErrPrinted++;
                        LOGW("[fcc#1626] airwave.update未知异常\n");
                    }
                    throw;
                }
            }

            // plugin阶段后续子段诊断标记
            g_curStageStr = "plugin.post";
}

