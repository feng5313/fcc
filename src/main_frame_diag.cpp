// ============================================================================
// fcc — DX11 + DirectComposition 透明窗口入口
// 全 GPU 管线：D3D11 渲染 → SwapChain → DirectComposition → DWM
// 零 CPU 像素回读（测试模式用 staging texture 回读）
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
// (#3114) frameDiagStep: 原 mainImpl 帧时序诊断段(纯搬运, 行为零变更).
// 原行 7683..7850(注释+整块搬运, 缩进原样); static 局部随函数内化;
// s_prevFrameTotal 引用传出(doRender 主链自适应物理步数消费). t* 全部只读传值.
// ============================================================================
void frameDiagStep(double frameStart, double tUI, double tHit, double tVideo, double tPlugin,
                     double tPhysics, double tMesh, double tPart, double t3D, double tPresent,
                     double tPump, double tInput, double tCursor, double tPre, double tPending,
                     double tNav, double tDxBegin, double tImGui, double& s_prevFrameTotal) {
    // (#3114) 原 mainImpl 级 static 搬入(SLOW>50ms 计数, 跨调用保持=原跨帧保持)
    static int s_slowFrameCount = 0;
            // 帧时序诊断 + 记录本帧总耗时供下一帧自适应使用
            {
                double frameEnd = platformGetTime();
                s_prevFrameTotal = frameEnd - frameStart;
                double frameMs = s_prevFrameTotal * 1000.0;

                // 弱GPU自适应画质 — 每帧评估(EMA+冷却, 内部幂等)
                aq::tick(s_prevFrameTotal, frameEnd);

                // (#13768风主令) 帧率事件广播: x=frameMs(μs) y=(render3d+present)
                // (μs) mods=云轨迹本帧stamp数 — lua on("frame_slow",fn,
                // {thresholdMs=3}) 订阅(未订阅时插件侧O(1)返回零成本)
                plugins().broadcastInputEvent(10, 0, (int)(frameMs * 1000.0),
                                              (int)((t3D + tPresent) * 1000.0),
                                              dx11sky::cloudTrailStampCount());

#ifdef _WIN32
                // (#2655) miss 风暴兜底: gen 清单在位但条目冷(升级后源码变更)
                // 或启动判据未触发的场景 — 累计冷编 miss>60 条(大 shader iGPU
                // 上数十秒/条=上屏等待风暴)且无预热在跑 → force 增量续编,
                // 特效暂抑直至编完(已编条目内容寻址 HIT 秒过)。幂等(CAS)。
                if (!aq::warmPending()) {
                    int missN = 0;
                    dx11CompileStats(nullptr, &missN, nullptr);
                    if (missN > 60) selfinst::startupShaderWarm(true);
                }
#endif

                // (#2354) 设备TDR死亡自愈 — 每秒检测GetDeviceRemovedReason;
                // 死设备Present假成功(画面冻结/presentedFps假60), 唯一可靠恢复=
                // 重建全部GPU资源 → 自重启进程(桌面壁纸应用标准做法)。
                // 防风暴: 60s窗口内>3次放弃重启保持运行(由用户/看门狗处理)。
                {
                    static double s_devChkT = 0;
                    if (frameEnd - s_devChkT > 1.0) {
                        s_devChkT = frameEnd;
                        if (g_dx11.device) {
                            HRESULT rrg = g_dx11.device->GetDeviceRemovedReason();
                            if (FAILED(rrg)) {
                                static int s_rsN = 0;
                                static double s_rsT0 = 0;
                                if (frameEnd - s_rsT0 > 60.0) {
                                    s_rsN = 0;
                                    s_rsT0 = frameEnd;
                                }
                                dbgPrint("[deviceGuard] 设备移除 hr=0x%08lX — %s\n",
                                         (unsigned long)rrg,
                                         (s_rsN >= 3) ? "重启风暴保护, 保持运行" : "自动重启进程");
                                if (s_rsN < 3) {
                                    s_rsN++;
                                    const wchar_t* cl = GetCommandLineW();
                                    if (cl && *cl) {
                                        wchar_t clBuf[2048];
                                        size_t clLen = wcslen(cl);
                                        if (clLen >= 2047) clLen = 2046;
                                        memcpy(clBuf, cl, clLen * sizeof(wchar_t));
                                        clBuf[clLen] = 0;
                                        STARTUPINFOW si = {};
                                        si.cb = sizeof(si);
                                        PROCESS_INFORMATION pi = {};
                                        if (CreateProcessW(nullptr, clBuf, nullptr, nullptr, FALSE,
                                                           0, nullptr, nullptr, &si, &pi)) {
                                            CloseHandle(pi.hProcess);
                                            CloseHandle(pi.hThread);
                                            fccForceExitNow(0);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                FramePerfTimings perf = {};
                perf.frameMs = (float)frameMs;
                // Split observer cost out of UI so "UI" reflects app chrome, not the meter.
                float panelMs = getPerfPanelDrawMs();
                float uiAllMs = (float)(tUI * 1000.0);
                perf.perfPanelMs = panelMs;
                perf.uiMs = uiAllMs - panelMs;
                if (perf.uiMs < 0.f) perf.uiMs = 0.f;
                perf.hitMs = (float)(tHit * 1000.0);
                perf.videoMs = (float)(tVideo * 1000.0);
                perf.pluginMs = (float)(tPlugin * 1000.0);
                perf.physMs = (float)(tPhysics * 1000.0);
                perf.meshMs = (float)(tMesh * 1000.0);
                perf.partMs = (float)(tPart * 1000.0);
                perf.imguiMs = (float)(tImGui * 1000.0);
                perf.render3dMs = (float)(t3D * 1000.0);
                perf.presentMs = (float)(tPresent * 1000.0);
                perf.pumpMs = (float)(tPump * 1000.0);
                perf.inputMs = (float)(tInput * 1000.0);
                perf.cursorMs = (float)(tCursor * 1000.0);
                perf.preMs = (float)(tPre * 1000.0);
                perf.pendingMs = (float)(tPending * 1000.0);
                perf.navMs = (float)(tNav * 1000.0);
                perf.dxBeginMs = (float)(tDxBegin * 1000.0);
                updateFramePerfStats(perf);
                // (#3082 P0验收设施) SLOW 阈值 100→50ms: 风主硬指标#15624
                // "开图期任何帧≤50ms" — 稳态帧 4-7ms 零误报, >50ms 即违规帧
                if (frameMs > 50.0) {
                    s_slowFrameCount++;
                    extern const char* g_rfStage;  // renderer.cpp renderFrame 分段标记(#9656)
                    extern const char* g_uiStage;  // ui段细分标记(#9656)
                    dbgPrint(
                        "[帧时序] SLOW %.0fms fno=%d rf=%s ui=%s (ui=%.1f hit=%.1f vid=%.1f plug=%.1f phys=%.1f mesh=%.1f part=%.1f 3d=%.1f pres=%.1f pump=%.1f input=%.1f cur=%.1f pre=%.1f pend=%.1f nav=%.1f dxb=%.1f 其它=%.1f) #%d\n",
                        frameMs, g_frameNo, (g_rfStage && *g_rfStage) ? g_rfStage : "-",
                        (g_uiStage && *g_uiStage) ? g_uiStage : "-", tUI * 1000.0, tHit * 1000.0,
                        tVideo * 1000.0, tPlugin * 1000.0, tPhysics * 1000.0, tMesh * 1000.0,
                        tPart * 1000.0, t3D * 1000.0, tPresent * 1000.0, tPump * 1000.0,
                        tInput * 1000.0, tCursor * 1000.0, tPre * 1000.0, tPending * 1000.0,
                        tNav * 1000.0, tDxBegin * 1000.0,
                        frameMs - (tUI + tHit + tVideo + tPlugin + tPhysics + tMesh + tPart + t3D +
                                   tPresent + tPump + tInput + tCursor + tPre + tPending + tNav +
                                   tDxBegin) *
                                      1000.0,
                        s_slowFrameCount);
                }
                // 3秒窗口累加均值（单帧常因精度显示成 0.0，掩盖音乐路径真实开销）
                static double s_fpsLogTime = 0;
                static double s_sumFrame = 0, s_sumUI = 0, s_sumHit = 0, s_sumVid = 0;
                static double s_sumPlug = 0, s_sumPhys = 0, s_sum3D = 0, s_sumPres = 0;
                static double s_sumMesh = 0, s_sumPart = 0, s_sumImGui = 0;
                static int s_sumN = 0;
                s_sumFrame += s_prevFrameTotal;
                s_sumUI += tUI;
                s_sumHit += tHit;
                s_sumVid += tVideo;
                s_sumPlug += tPlugin;
                s_sumPhys += tPhysics;
                s_sum3D += t3D;
                s_sumPres += tPresent;
                s_sumMesh += tMesh;
                s_sumPart += tPart;
                s_sumImGui += tImGui;
                s_sumN++;
                if ((frameEnd - s_fpsLogTime) > 3.0 && s_sumN > 0) {
                    s_fpsLogTime = frameEnd;
                    double inv = 1000.0 / (double)s_sumN;
                    const char* mode = vacc::isMusic()                               ? "music"
                                       : (vacc::isVideo() || vacc::isAnimatedGif()) ? "video"
                                                                                       : "image";
                     SoftBodyDebugState sb = getSoftBodyDebugState();
                     const char* sbBackend = sb.forceCPU ? "CPU" : (sb.gpuInited ? "GPU" : "NONE");
                     extern double renderVideoShownFps();  // (#2654) 画面真实上屏率(1s窗)
                      // (#3406) dbgPrint→LOGI: 帧率3s均值日志走stdout在daemon/后台
                      // 模式下丢失, 日志文件不可见(4K性能分析盲区)。LOGI进文件
                      // 且非debug模式零开销, 3s一行无日志量风险。
                      LOGI("[帧率] mode=%s fps=%.0f avgMs=%.3f "
                              "(ui=%.3f hit=%.3f vid=%.3f plug=%.3f phys=%.3f "
                              "mesh=%.3f part=%.3f imgui=%.3f 3d=%.3f pres=%.3f n=%d) "
                              "presFps=%.0f shown=%.1f "
                              "sb(backend=%s forceCPU=%d gpuInit=%d cpuSteps=%llu gpuSteps=%llu "
                              "active=%d hybrid=%d div=%d particles=%d forceDis=%d gpuActive=%d) "
                              "wind(br=%.4f/%.4f aw=%.4f/%.4f cl=%.4f/%.4f)\n",
                               mode, vacc::fps(), s_sumFrame * inv, s_sumUI * inv, s_sumHit * inv,
                              s_sumVid * inv, s_sumPlug * inv, s_sumPhys * inv, s_sumMesh * inv,
                              s_sumPart * inv, s_sumImGui * inv, s_sum3D * inv, s_sumPres * inv,
                              s_sumN, dx11GetPresentedFps(), renderVideoShownFps(), sbBackend,
                              (int)sb.forceCPU, (int)sb.gpuInited, (unsigned long long)sb.cpuSteps,
                              (unsigned long long)sb.gpuSteps, (int)sb.active, (int)sb.hybridMode,
                              sb.physDiv, sb.particleCount, (int)sb.clothForceDisable,
                              (int)sb.gpuActive, getBreezeForceX(), getBreezeForceZ(),
                              getDirectWindForceX(), getDirectWindForceZ(), getClothWindForceX(),
                              getClothWindForceZ());
                     s_sumFrame = s_sumUI = s_sumHit = s_sumVid = 0;
                     s_sumPlug = s_sumPhys = s_sum3D = s_sumPres = 0;
                     s_sumMesh = s_sumPart = s_sumImGui = 0;
                     s_sumN = 0;
                }
            }
}
