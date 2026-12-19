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
#include "worker_pool.h"  // #3115: 命名线程注册表（boot-warmup spawn）
#include "wake_registry.h"  // #3116: 唤醒事件（pending须醒着消费）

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
#include "dyn_mode.h"  // 动态模式 init(#3443)/启动期vsync强制(#16890)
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
#include "autostart.h"          // (#16627) 登录自启动(--autostart-elevate UAC提权子进程)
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
// #3114: 以下 include 块与 main_dx11.cpp 238-266/384-387 保持同源(startup 段符号闭包)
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

// fs::path → UTF-8 string：由 str_convert.h 提供
#include "str_convert.h"
using namespace fcc;

// ============================================================================
// 内建 CLI 子命令: convert / resize / rotate
// fcc convert <in> <out> [--quality N]
// fcc resize  <in> <out> <WxH|N%|Wx|xH>
// fcc rotate  <in> <out> <deg> [--bg #RRGGBB]
// (.fcc = FCC多层动画格式)
// 返回进程退出码（0=成功）
// ============================================================================
// base: 子命令词在 argv 中的下标(代理前置 --allow-multi 等选项时 ≠1)
static int runBuiltinSubcommand(int argc, char** argv, int base) {
    const char* cmd = argv[base];

    auto usage = [&]() {
        if (!strcmp(cmd, "convert")) {
            cliPrint(_("用法: fcc convert <输入> <输出> [--quality N]\n"));
        } else if (!strcmp(cmd, "resize")) {
            cliPrint(_("用法: fcc resize <输入> <输出> <WxH|N%%|Wx|xH>\n"));
        } else {
            cliPrint(_("用法: fcc rotate <输入> <输出> <角度> [--bg #RRGGBB]\n"));
        }
    };

    if (argc < base + 3) {
        cliPrint(_("错误: 参数不足\n"));
        usage();
        return 1;
    }
    std::string src = argv[base + 1];
    std::string dst = argv[base + 2];

    // 相对路径解析: 代理 fcc.exe 把子进程 cwd 设为 exe 目录(丢失用户 shell cwd),
    // 经 FCC_CLI_CWD(调用者cwd)还原。src 须存在(进程cwd优先, 再FCC_CLI_CWD);
    // dst 为输出(相对路径一律落调用者cwd)。直跑主程序时无 FCC_CLI_CWD, 原样保留。
    const char* cliCwd = fcc::envGet("FCC_CLI_CWD");
    auto resolveSrc = [&](const std::string& p) -> std::string {
        fs::path fp = utf8ToPath(p);
        if (fp.is_absolute()) return p;
        std::error_code ec;
        if (fs::exists(fp, ec)) return p;
        if (!cliCwd || !*cliCwd) return p;
        return pathToUtf8(fs::path(utf8ToPath(cliCwd)) / fp);
    };
    auto resolveDst = [&](const std::string& p) -> std::string {
        fs::path fp = utf8ToPath(p);
        if (fp.is_absolute()) return p;
        if (!cliCwd || !*cliCwd) return p;
        return pathToUtf8(fs::path(utf8ToPath(cliCwd)) / fp);
    };
    src = resolveSrc(src);
    dst = resolveDst(dst);

    // 公共选项解析: --quality N
    int quality = 0;
    for (int i = base + 3; i < argc - 1; i++) {
        if (!strcmp(argv[i], "--quality")) {
            quality = std::atoi(argv[i + 1]);
            if (quality < 1 || quality > 100) {
                cliPrint(_("错误: --quality 取值范围 1-100\n"));
                return 1;
            }
            i++;
        }
    }

    // ---- convert: 纯格式转换 ----
    if (!strcmp(cmd, "convert")) {
        // CLI路径不经过GUI启动序列 — 硬件检测从未运行(hwEncodeAvail()=Unknown
        // → AVIF/WebM永远走软编)。转换前同步检测一次(耗时~2s, CLI无首显延迟约束)
        avifc::hwDetectRefresh();
        bool ok = convertImageEx(src, dst, quality, nullptr);
        return ok ? 0 : 1;
    }

    // ---- resize: 解析尺寸规格 ----
    if (!strcmp(cmd, "resize")) {
        if (argc < base + 4) {
            cliPrint(_("错误: 缺少尺寸参数\n"));
            usage();
            return 1;
        }
        std::string spec = argv[base + 3];

        // 逐帧变换lambda: 由首帧源尺寸计算目标, 后续帧缓存复用
        // (动画源所有帧尺寸一致, 变换确定)
        int cachedW = 0, cachedH = 0, cachedSrcW = 0, cachedSrcH = 0;
        bool cacheValid = false;
        FrameTransformFn tf = [&](const uint8_t* rgba, int w, int h, std::vector<uint8_t>& out,
                                  int& outW, int& outH) -> bool {
            if (cacheValid && w == cachedSrcW && h == cachedSrcH) {
                outW = cachedW;
                outH = cachedH;
            } else {
                // 解析规格:
                //   N%     → 等比缩放N%
                //   WxH    → 精确尺寸
                //   Wx     → 宽=W, 高按比
                //   xH     → 高=H, 宽按比
                int tw = -1, th = -1;
                double pct = -1.0;
                bool okSpec = false;
                if (!spec.empty() && spec.back() == '%') {
                    pct = std::atof(spec.c_str());
                    if (pct > 0) okSpec = true;
                } else {
                    const char* s = spec.c_str();
                    char* endp = nullptr;
                    long v = std::strtol(s, &endp, 10);
                    if (endp != s && *endp == 'x' && endp[1] == '\0' && v > 0) {
                        tw = (int)v;
                        okSpec = true;  // Wx
                    } else if (endp != s && *endp == '\0' && v > 0) {
                        // 纯数字不允许(歧义), 走默认失败
                        okSpec = false;
                    } else if (s[0] == 'x' && s[1] != '\0') {
                        long h2 = std::strtol(s + 1, &endp, 10);
                        if (endp && *endp == '\0' && h2 > 0) {
                            th = (int)h2;
                            okSpec = true;  // xH
                        }
                    } else {
                        // WxH
                        long w2 = std::strtol(s, &endp, 10);
                        if (endp && *endp == 'x' && endp[1] != '\0') {
                            char* endp2 = nullptr;
                            long h3 = std::strtol(endp + 1, &endp2, 10);
                            if (endp2 && *endp2 == '\0' && w2 > 0 && h3 > 0) {
                                tw = (int)w2;
                                th = (int)h3;
                                okSpec = true;
                            }
                        }
                    }
                }
                if (!okSpec) {
                    cliPrint(_("错误: 无效尺寸规格: %s\n"), spec.c_str());
                    return false;
                }
                if (pct > 0) {
                    outW = (int)(w * pct / 100.0 + 0.5);
                    outH = (int)(h * pct / 100.0 + 0.5);
                } else if (tw > 0 && th > 0) {
                    outW = tw;
                    outH = th;
                } else if (tw > 0) {
                    outW = tw;
                    outH = (int)((double)h * tw / w + 0.5);
                } else {
                    outH = th;
                    outW = (int)((double)w * th / h + 0.5);
                }
                if (outW < 1) outW = 1;
                if (outH < 1) outH = 1;
                cachedW = outW;
                cachedH = outH;
                cachedSrcW = w;
                cachedSrcH = h;
                cacheValid = true;
            }
            if (outW == w && outH == h) return true;  // 恒等
            out = resizeRGBA(rgba, w, h, outW, outH);
            return !out.empty();
        };

        cliPrint(_("缩放: %s\n"), spec.c_str());
        avifc::hwDetectRefresh();
        bool ok = convertImageEx(src, dst, quality, tf);
        return ok ? 0 : 1;
    }

    // ---- rotate: 解析角度与背景色 ----
    {
        // 缺角度参数时 argv[base+3] 越界 — strtod(NULL) 未定义行为,
        // 必须先按缺参数报错(usage), 不能直接解析
        if (argc < base + 4) {
            cliPrint(_("错误: 缺少角度参数\n"));
            usage();
            return 1;
        }
        double deg = 0.0;
        char* endp = nullptr;
        deg = std::strtod(argv[base + 3], &endp);
        if (endp == argv[base + 3] || *endp != '\0') {
            cliPrint(_("错误: 无效角度: %s\n"), argv[base + 3]);
            usage();
            return 1;
        }
        uint8_t bg[3] = {0, 0, 0};
        for (int i = base + 4; i < argc - 1; i++) {
            if (!strcmp(argv[i], "--bg")) {
                std::string c = argv[i + 1];
                if (c.size() == 7 && c[0] == '#') {
                    unsigned v = 0;
                    if (sscanf_s(c.c_str(), "#%06x", &v) == 1) {
                        bg[0] = (uint8_t)((v >> 16) & 0xFF);
                        bg[1] = (uint8_t)((v >> 8) & 0xFF);
                        bg[2] = (uint8_t)(v & 0xFF);
                    }
                }
                if (c.size() != 7 || c[0] != '#') {
                    cliPrint(_("错误: 无效颜色(需 #RRGGBB): %s\n"), c.c_str());
                    return 1;
                }
                i++;
            }
        }

        // 角度规范化
        double norm = std::fmod(deg, 360.0);
        if (norm < 0) norm += 360.0;
        if (norm == 0.0) {
            cliPrint(_("错误: 旋转角度不能为0\n"));
            return 1;
        }

        FrameTransformFn tf = [&](const uint8_t* rgba, int w, int h, std::vector<uint8_t>& out,
                                  int& outW, int& outH) -> bool {
            // 90整数倍 → 无损重排; 任意角度 → 双线性+画布扩大
            double quarter = norm / 90.0;
            if (std::fabs(quarter - std::round(quarter)) < 1e-9) {
                int q = (int)std::lround(quarter) % 4;
                out = rotateRGBAQuarters(rgba, w, h, q);
                outW = (q == 1 || q == 3) ? h : w;
                outH = (q == 1 || q == 3) ? w : h;
            } else {
                out = rotateRGBAAny(rgba, w, h, norm, bg, outW, outH);
            }
            return !out.empty();
        };

        cliPrint(_("旋转: %.2f° (背景 #%02X%02X%02X)\n"), norm, bg[0], bg[1], bg[2]);
        avifc::hwDetectRefresh();
        bool ok = convertImageEx(src, dst, quality, tf);
        return ok ? 0 : 1;
    }
}

// 退出前最后一次排水 — 主循环退出检查(帧首/输入后处理)先于 pump
// 执行; worker 侧 fcc.exit()(置 shouldExit)与结果入队是两步, 中间可隔帧
// → 结果来不及打印。退出前同步等待本任务结果 ≤2s 并打印, 之后调用方退出。
static void fccLuaPumpDrainOnExit() {
    if (s_luaCode.empty() || s_luaTaskId <= 0 || s_luaDone) return;
    const double t0 = platformGetTime();
    while (platformGetTime() - t0 < 2.0) {
        char rbuf[65536];
        int64_t rid = plugins().luaPoll(rbuf, sizeof(rbuf));
        if (rid == s_luaTaskId) {
            fccLuaPrintResult(std::string(rbuf));
            s_luaDone = true;
            LOGD("[fcc] --lua 结果已退出前排水打印\n");
            return;
        }
        if (rid > 0) debugServerStashLuaResult(rid, rbuf);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    LOGW("[fcc] --lua 排水2s仍无结果(脚本可能仍在执行/挂起)\n");
}

// ============================================================================
// F#2173 DX粒子域预热 — 纯D3DCompile批量预热(dx11CompileShaderEx带FNV-1a
// 磁盘缓存; 无GL上下文/无窗口/无D3D设备需求), 供 --gen-shader-cache 调用。
// 覆盖两类键(与运行期编译路径同键, 首跑全HIT):
//   ① 基础版(=运行期init同键): buildBaseProgramSet(getSourceCopyBase) —
//      (#2613) 枚举=粒子组文件全集自动扫描(groupSourcePaths×前缀形态
//      推导, 与运行期 buildReloadProgs 同构), 新增 shader 文件自动纳入;
//      此处(暖机链前)为种子集, 暖机链 jit_dispatch 后 group_sweep 段
//      以懒登记全集再兜底补齐。
//   ② 磁盘snippet注入版(=热重载buildReloadProgs同键): loadInjectSnippets
//      预应用后getSourceCopy注入拼接(通用机制; 当前顶层inject为空)
// 运行期lua自定义注入(fish子目录等)的注入版键由暖机链 inject_full/
// group_sweep 段以终态预编; 装载批量屏障(#2613)保证运行期只见
// base/终态两版键, 无半注册中间态漂移。atlas/perlin/mesh cache 与驱动
// JIT 由 gen 暖机链(genwarm, #2203)在安装期收取并落盘, 首跑零生成。
// 返回: 0=成功 | 3=HLSL编译错误(构建/安装阻断)。
// ============================================================================
static int fccPrecompileParticleHlsl(bool coreOnly = false, bool parallel = false,
                                     bool injected = true) {
    int nInj = shaderMgr::loadInjectSnippets();
    bool okBase = particles::ParticleSystem::buildBaseProgramSet(coreOnly, parallel,
                                                                 /*fullSet=*/true);
    // (#2349) injected=false: gen 预热跳过注入版 — 泵期注入代数演进
    // (papers/fish/block-ai 分批提交)期间此处的注入态非最终态, 编了也会被
    // particleChain settle 后的最终态重建覆盖(同源大 shader 白编 107s);
    // 最终注入版由 genwarm::particleChain 收敛后统一编译一次。
    bool okInj = !injected || particles::ParticleSystem::precompileInjectedSet(coreOnly, parallel,
                                                                               /*fullSet=*/true);
    if (!okBase || !okInj) {
        cliPrint("Particle HLSL FAILED: base=%d injected=%d (snippets=%d)\n"
                 "last error: %s\n",
                 (int)okBase, (int)okInj, nInj, dx11LastShaderError());
        return 3;
    }
    cliPrint("Particle HLSL precompiled (base%s, snippets=%d%s)\n",
             injected ? "+injected" : "-only", nInj, coreOnly ? ", core-only" : "");
    return 0;
}

// (#2219/#2424) gen 编译通知: ①计数进度→GENPROG 行(安装器轮询解析映射
// 进度) ②文件级耗时→GENFILE 行(安装器记录耗时+UI 显示正在处理的文件)。
// phase 0=HLSL组(0.06..0.42) 1=粒子域(0.42..0.52)。回调 n 为进程累计 —
// 按段基线换算段内计数; 泵期额外计数被 genProgress 单调保护丢弃(无害),
// GENFILE 持续上报(注入版 settle 重建也文件可见)。
// 段内总数随集模式变化: 全量(默认)=53/38, 核心子集(=core)=23/34。
static int s_genHlslPhase = 0;
static int s_genHlslBase = 0;
static int s_genHlslTotalHlsl = 53;  // 9组段(最小集23: core7+soft6+rip5+sway3+orn2)
static int s_genHlslTotalPart = 38;  // 粒子段(最小集34: 无mesh对×2版本)
// (#2494) GENFILE 行输出互斥 — 与 genProgress 的 GENPROG 共用 genwarm::printMx
// (并行编译线程 GENFILE 与泵/主线程 GENPROG 并发 cliPrint 撕裂行 → 安装器
// timing 解析出残缺 stage 名, 耗时记录污染)
static void genCompileNotify(int n, const char* label, const char* entry, const char* target,
                             double ms, bool hit) {
    // (#2494) START 事件(n<0): 编译开始通知 — 大 shader 冷编译数十秒期间
    // 完成事件未到, 安装 UI 文件路径停在上一条; 开始即上报让安装器实时
    // 显示正在编译的文件(ms=-1 START 行, 安装器解析后驱动耗时计时)。
    // 不计数不推进度(frac 仍由完成计数驱动)。
    if (n < 0) {
        std::lock_guard<std::mutex> lk(genwarm::printMx());
        const char* id = (label && label[0]) ? label : ((entry && entry[0]) ? entry : "unknown");
        cliPrint("GENFILE %s %s -1 START\n", id, target ? target : "");
        return;
    }
    const bool ph = s_genHlslPhase != 0;
    const double base = ph ? 0.42 : 0.06;
    const double span = ph ? 0.10 : 0.36;
    const int total = ph ? s_genHlslTotalPart : s_genHlslTotalHlsl;
    int seg = n - s_genHlslBase;
    if (seg < 0) seg = 0;
    if (seg > total) seg = total;
    genwarm::genProgress(base + span * (double)seg / (double)total, ph ? "particle_hlsl" : "hlsl",
                         seg, total);
    // (#2424) label 优先(源文件 rel / embed 合成标签), 空=entry 合成
    {
        std::lock_guard<std::mutex> lk(genwarm::printMx());
        const char* id = (label && label[0]) ? label : ((entry && entry[0]) ? entry : "unknown");
        cliPrint("GENFILE %s %s %.1f %s\n", id, target ? target : "", ms > 0.0 ? ms : 0.0,
                 hit ? "HIT" : "MISS");
    }
}

// (#2560) WARP先行图尺寸**唯一来源** = 主链 fbW/fbH (GetSystemMetrics, 但那时
// enableDpiAwareness 已执行 → 物理像素)。本 kick 早于 awareness 切换, 此处
// GetSystemMetrics 返回 DPI 虚拟化值(xin 175%: DIP 2194x1234 vs 主链物理
// 3840x2160) — 两套尺寸语义打架正是先行图偏大/未居中/ULW只取左上的根因。
// EnumDisplaySettingsExW 不受 virtualization 影响, 恒真实面板分辨率 = 与主链一致。
static void bootPrimaryPhysSize(int* outW, int* outH) {
    int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsExW(nullptr, ENUM_CURRENT_SETTINGS, &dm, 0) &&
        dm.dmPelsWidth > 0 && dm.dmPelsHeight > 0) {
        w = (int)dm.dmPelsWidth;
        h = (int)dm.dmPelsHeight;
    }
    *outW = w;
    *outH = h;
}


// ============================================================================
// (#3320 refine3项19) mainImplStartup按启动管线域拆分 — 纯搬运, 行为零变更
// ============================================================================

// 早期启动域: AppX剥离/自校验/D3D早期创建/WARP先行/媒体early-kick
static void startupEarlyBoot(int& argc, char** argv) {
    // #2523: AppX(MSIX)/COM 激活的进程命令行被系统注入 "-ServerName:
    // App.AppX...mca" 宿主参数(非用户意图) — 最早期从 argv 剥离, 否则
    // 参数解析报 Unknown argument 直接退出(向导无法弹出)。
    {
        int keep = 1;
        for (int i = 1; i < argc; i++) {
            if (_strnicmp(argv[i], "-ServerName:", 12) == 0) continue;
            argv[keep++] = argv[i];
        }
        argc = keep;
    }
#ifdef FCC_SELF_SEAL
    // #2413(风主令): Release 运行期自校验 — 基础 exe 代码段 MD5 封印比对
    // (构建期 selfseal 工具追加) + 安装/分享尾部 CRC 严格化(尾部 magic 命中
    // 但校验失败=篡改)。先于一切初始化执行; 仅哈希基础 exe(尾部数据由
    // trailer CRC 覆盖) → 分享程序带大尾部仍恒定 ≤30ms。
    {
        const char* why = nullptr;
        double sealMs = 0.0;
        const bool sealOk = selfseal::verifySelfPath(nullptr, &why, &sealMs);
        const bool tailOk = !selfinst::tailInvalid();
        if (!sealOk || !tailOk) {
            const char* reason =
                !sealOk ? (why ? why : "seal verify failed") : "installer tail corrupt";
            wchar_t msg[512];
            _snwprintf_s(msg, 512, _TRUNCATE,
                         L"程序文件校验失败: 文件已损坏或被篡改, 请从官方渠道重新"
                         L"下载安装。\nIntegrity check failed (%hs): file corrupted "
                         L"or tampered.\nPlease re-download from the official source.",
                         reason);
            if (AttachConsole(ATTACH_PARENT_PROCESS)) {  // CLI 场景尽力输出
                HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
                DWORD w = 0;
                if (err && err != INVALID_HANDLE_VALUE)
                    WriteConsoleW(err, msg, (DWORD)wcslen(msg), &w, nullptr);
            }
            // MB_TOPMOST: 其他fcc实例顶置时本消息框不被盖住(本进程尚无窗口)
            MessageBoxW(nullptr, msg, L"fcc", MB_ICONERROR | MB_OK | MB_TOPMOST);
            ExitProcess(1);
        }
        LOGI("[selfseal] 自校验通过 %.1fms\n", sealMs);
    }
#endif
    // #2233五轮根修: D3D设备创建在 main 第一行同步执行 — 探针A/B铁证:
    // 此位(一切初始化前) 421~447ms, tStart后(+installFilter/pay::init/
    // cpuaff) 1400ms, 后台线程 1400ms(线程/时机身份根因, HIGHEST/VEH/UEF/
    // IO/负载/窗口/precompile并发逐项排除)。同步阻塞无窗口期main无泵需求
    // (crash filter未装, 421ms窗口内崩溃无报告—可接受); 幂等, 后续前置点
    // 调用跳过。gen离线模式预扫跳过(不需要设备, 免白付421ms+占GPU)。
    {
        bool skipDevEarly = false;
        for (int i = 1; i < argc; i++)
            if (!strcmp(argv[i], "--gen-shader-cache") ||
                !strcmp(argv[i], "--gen-gl-shader-cache") ||
                // #2343: 无头缩略图不建主设备 — 3D走gpu_scene worker专用设备,
                // 图像走CPU解码, 视频走mpv独立管线(cb_get_dx11_device=null时
                // mpv自行回退), 均不依赖g_dx11主设备。跳过后进程内只有worker
                // 单D3D设备, 消除双设备+双驱动线程池(实测145线程/1.1GB)及
                // NV驱动在双设备并发下贴图上传异常逃逸引发的整进程fastfail。
                !strcmp(argv[i], "--gen-thumb") || !strncmp(argv[i], "--gen-thumb=", 12)) {
                skipDevEarly = true;
                break;
            }
        // (#2431) 媒体先行early-kick — argv扫描后立刻起线程(不等主线程后续
        // 启动段; 消除主线程启动波动传导: 实测插件段302ms轮先行晚175ms→出图
        // 1235ms)。线程内部自等插件就绪+守恒点放行; 守卫(壁纸/嵌入/设备已建)
        // 在原判定点评估后经事件放行/拒绝。
        // (#2608) warmPath 必须 UTF-8: 此处先于2439 getUtf8Argv重建argv, 直接
        // 调用转换(纯CommandLineToArgvW无依赖); 原ANSI(GBK)路径会让中文名/
        // 特殊字符文件的预热loadfile失败(mpv按UTF-8打开)→promote永远miss,
        // 预读池对非ASCII文件名整体失效(实测中文名反而因祸躲过promote冻结bug,
        // ASCII名test.mp4吃到首帧后437ms冻结=专属卡顿根因)。
        // (#2819) 本段所有媒体/首图路径一律 UTF-8: argv 此刻仍是 ANSI(GBK, 2625行
        // 才重建), 中文文件名按 UTF-8 解释会解出错误路径 → warpboot 首图解码失败
        // (实测 "哈尔兹堡.JPG" 无先行图, DX图延迟全暴露) + 预热 loadfile miss。
        // 与 #2608 warmPath 同源, 统一取 getUtf8Argv()。
        auto utf8Args = getUtf8Argv();
        std::string warmUtf8;
        const char* warmPath = nullptr;   // 首个非-参数(UTF-8)=启动媒体, null=无文件参数
        bool warmMusic = false;
        if (!skipDevEarly) {
            {
                for (size_t i = 1; i < utf8Args.size(); i++) {
                    if (!utf8Args[i].empty() && utf8Args[i][0] == '-') continue;
                    warmUtf8 = utf8Args[i];
                    // (#2635) warmUtf8 是 UTF-8 — 严禁 char* 隐式构造 fs::path
                    // (MSVC 按 ACP/GBK 解释 UTF-8 字节, 非法序列 → filesystem
                    // 抛 std::system_error → main 未捕获 → 0xE06D7363 崩溃;
                    // GBK 系统上打开中文路径视频必现)。必须经 utf8ToPath 中转。
                    const fs::path warmFs = fcc::utf8ToPath(warmUtf8);
                    if (ImageList::isVideoFile(warmFs) ||
                        ImageList::isMusicFile(warmFs))
                        warmMusic = true;  // 音乐或视频首文件
                    break;                 // 首个文件参数即启动媒体
                }
                if (!warmUtf8.empty()) warmPath = warmUtf8.c_str();
            }
            if (warmPath && warmMusic) {
                g_bootWarmupGate = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                bootMediaWarmupSetGate(g_bootWarmupGate, &g_bootWarmupAllow);
                std::string wp(warmPath);
                fcc::threads::spawn("media/boot-warmup", [wp]() { bootMediaWarmup(wp, -1.0); });  // #3115: 命名注册（进程终止兜底）
                bootMark("#2431 媒体先行early-kick");
            }
        }
        if (!skipDevEarly) {
            // (#2345) WARP首图先行·阶段1(后台): 解码+建WARP设备+CPU合成(~50ms,
            // 与主链并行), 完成后由其kick NV设备创建(并发D3D创建互阻塞须串行
            // 发起)。图片路径=首个非--开头的静态图片参数; 无图/嵌入/gen场景不
            // 发起(NV kick归3463/3780兜底)。FCC_DEVCREATE_MODE=sync 诊断逃生门
            // 走旧main线程同步路径。
            const char* devMode = fcc::envGet("FCC_DEVCREATE_MODE");
            const char* warpImg = nullptr;
            // (#2345) VM/BasicRenderDriver(win10无GPU虚拟机等)不走WARP先行:
            // 其主设备本就是WARP(创建~10-20ms, 先行无收益)且先行会引入
            // 双WARP设备的串行创建时序 — 直接后台创建主设备即可。
            // (#2545) wine 同样不走: DXVK 无 D3D_DRIVER_TYPE_WARP(WARP 设备
            // 创建必败, 先行无收益), 纯 wined3d(GL) 亦然 — 直接后台创建主设备。
            const bool vmMachine = dx11IsBasicRenderDriver() || fccRunningUnderWine();
            // (#2345) WARP先行可显示的静态图(stbi可解) — 与文件级
            // kWarpStaticImgExt同源, 首图判断与WARP期换图共用
            if (!vmMachine)
                for (size_t i = 1; i < utf8Args.size() && !warpImg; i++) {
                    const std::string& a = utf8Args[i];
                    if (a.empty() || a[0] == '-') continue;
                    const char* dot = strrchr(a.c_str(), '.');
                    if (!dot) continue;
                    if (isWarpStaticImagePath(a.c_str())) warpImg = a.c_str();
                }
            if (devMode && !strcmp(devMode, "sync")) {
                dx11CreateDeviceSync();  // 诊断逃生门: 旧行为
            } else if (warpImg) {
                int sw, sh;                    // (#2560) 与主链fbW/fbH同源(物理分辨率)
                bootPrimaryPhysSize(&sw, &sh);
                warpboot::prepareAsyncKick(warpImg, sw, sh, sw, sh);
            } else if (argc == 1 && !vmMachine && !selfinst::isInstallerMode()) {
                // (#2560任务2) 无参双击启动出厂图 WARP 先行 — 显示内容=
                // embedded://fcc.jpg(出厂特效图), 原路径无先行: 出图=主设备
                // 创建(驱动级数百ms, UHD620 弱机更久)+首帧渲染, 远超 0.5s。
                // 参考带图参数启动的 WARP 首图先行(#2345, epyc 实证 0.2s):
                // factoryImagePath 幂等提取包内原图到 %TEMP% 磁盘路径后走
                // 同款先行(CPU合成~50ms)。fpk::init 幂等(1788 再调直接跳过);
                // 安装器已写 fpk_index → 有缓存快速路径, 无缓存极端场景的
                // ≤3s 扫描等待在此提前发生(总时线不变, 先行更早 kick)。
                // 判据维持 argc==1: AppX(MSIX)注入的 -ServerName 参数已在
                // mainImpl 开头从 argv/argc 剥离(#2523), 不会误判; 而 utf8Args
                // 含未剥离的全部 token(如 "--exit-sec 4" 的值 "4"), 用它判
                // "无文件参数"会把带参数启动误当无参启动(#2819实测)。
                // 排除: 安装程序版自身(argc==1=安装向导, 2779)/VM/分享程序
                // (isInstallerMode 分享程序恒 true)。
                fpk::init();
                std::string fp = fpk::factoryImagePath();
                std::error_code fpEc;
                bool fpOk = !fp.empty() && fs::exists(utf8ToPath(fp), fpEc);
                if (fpOk) {
                    int sw, sh;                // (#2560) 与主链fbW/fbH同源(物理分辨率)
                    bootPrimaryPhysSize(&sw, &sh);
                    LOGI("[fcc] #2560 无参启动出厂图WARP先行: %s\n", fp.c_str());
                    warpboot::prepareAsyncKick(fp.c_str(), sw, sh, sw, sh, true);
                } else {
                    dx11CreateDeviceAsync();  // 出厂图不可得: 原无图路径
                }
            } else {
                dx11CreateDeviceAsync();  // VM/无图场景直接kick(3463/3780幂等兜底)
            }
        }
    }
}


// shader缓存生成域: --gen-shader-cache/--shader_cache 全量/核心子集预编译
static void startupGenShaderCache(int argc, char** argv) {
    // 安装/构建: 预编译全部 HLSL → DXBC 磁盘缓存（无需窗口/设备）
    // --shader_cache 是 --gen-shader-cache 的无参数别名（生成到 exe 旁 shader_cache）
    // (#2260-R2 修正) 安装期 gen 恒全量(57+38条) — 保证安装后首跑零编译
    // (含 sky/ocean/oceanfft/contour/照片编辑器/mesh粒子对); 安装程序预览
    // 运行期的"只编所需"由运行时域裁剪实现(见 main 预热段), 与 gen 无关。
    // `=core` 后缀=核心子集(7+34条, 调试/特殊裁剪用; 非安装默认)。
    for (int i = 1; i < argc; i++) {
        bool isAlias = false;
        bool genCore = false;
        if (strcmp(argv[i], "--gen-shader-cache") == 0) {
            // 下一参数为可选输出目录; `--gen-shader-cache core` / `=core`=核心子集
            if (i + 1 < argc && strcmp(argv[i + 1], "core") == 0) {
                genCore = true;
                i++;  // 消费掉 "core" (其后仍可跟输出目录)
            }
        } else if (strcmp(argv[i], "--gen-shader-cache=core") == 0) {
            genCore = true;
        } else if (strcmp(argv[i], "--gen-shader-cache=all") == 0) {
            // 兼容历史R1参数: 现默认即全量, no-op
        } else if (strcmp(argv[i], "--shader_cache") == 0) {
            isAlias = true;
        } else {
            continue;
        }
        const char* outDir = nullptr;
        if (!isAlias && i + 1 < argc && argv[i + 1][0] != '-') outDir = argv[i + 1];

        char bundled[MAX_PATH] = {};
        if (!outDir && dx11GetBundledShaderCacheDir(bundled, sizeof(bundled))) outDir = bundled;

        if (outDir && outDir[0]) dx11SetShaderCacheWriteDir(outDir);

        if (!dx11EnsureShaderCompiler()) {
            // ASCII-only CLI diagnostics: these messages flow through
            // MSBuild POST_BUILD pipes where the decoding code page is not
            // controllable — localized text renders as mojibake (same policy as
            // VSLANG=1033 / ASCII-only COMMENT in CMakeLists).
            cliPrint("Error: cannot load d3dcompiler (d3dcompiler_47.dll required)\n");
            fccForceExitNow(1);
        }

        // #2203 安装期全量暖机装载(settingsInit/shaderMgr/插件/无窗口设备+编译JIT
        // 钩子) — 先于编译段, 使全部条目建对象时收驱动 DXBC→ISA JIT 账;
        // 无 GPU = 返回2, 容错跳暖机(维持纯编译现状, #1708)。
        int warmRv = genwarm::setup(argc, argv);

        cliPrint("Building shader cache (%s set) -> %s\n", genCore ? "core" : "full",
                 outDir && outDir[0] ? outDir : ".cache\\shader_cache (next to exe)");
        double t0 = platformGetTime();
        // (#2424) 组内并行化: 各组 precompileShaders 内部经
        // dx11PrecompileTasksParallel 并行(单池≤min(hw-1,8)线程满载)。旧版
        // "9组各1线程、组内串行循环"的组间并行已无收益且线程超订(9×池),
        // 改为顺序派发 — 每组串行收集+并行编译, 冷编译临界路径从"最慢组
        // 串行总时长"降为"单条最慢编译"。
        dx11SetCompileNotifyHook(genCompileNotify);  // (#2219/#2424) 编译段+泵期全程
        s_genHlslPhase = 0;
        // 默认全量(安装期必须全量预热, 安装后首跑零编译); =core 裁剪惰性集
        // (sky/ocean/oceanfft/contour — 仅调试用)。
        int nRender = 0, nSoft = 0, nRipple = 0, nSway = 0, nOrn = 0;
        int nSky = 0, nOcean = 0, nFft = 0, nContour = 0;
        {
            nRender = dx11PrecompileRenderShaders(genCore);
            nSoft = sbgpu::precompileShaders();
            nRipple = dx11ripples::precompileShaders();
            nSway = dx11sway::precompileShaders();
            nOrn = dx11orn::precompileShaders();
            if (!genCore) {
                nSky = dx11sky::precompileShaders();
                nOcean = dx11ocean::precompileShaders();
                nFft = dx11oceanfft::precompileShaders();
                nContour = contourGpu::precompileShaders();
            }
        }
        double ms = (platformGetTime() - t0) * 1000.0;
        // (#2613) expect 硬编码计数退役 — 清单各域演进后静态期望必然漂移
        // (79/77 WARNING 即此类误报)。改为结构性校验: 全量模式编译总数为 0
        // 才是异常(组清单/源目录部署错误)。
        const int expect = 0;
        int got = nRender + nSoft + nRipple + nSway + nOrn + nSky + nOcean + nFft + nContour;
        cliPrint(
            "Done: render %d, softbody %d, ripples %d, sway %d, ornament %d, sky %d, ocean %d, oceanfft %d, contour %d  (total %d, %.0f ms)\n",
            nRender, nSoft, nRipple, nSway, nOrn, nSky, nOcean, nFft, nContour, got, ms);
        // (#3133) 编译事实显式化 — "Done"只报条目数(命中与新编不分), 曾被误读
        // 为"源内容变了却没编译"; hits/misses 直接给出 D3DCompile 实编数
        int shHits = 0, shMisses = 0, shErrs = 0;
        dx11CompileStats(&shHits, &shMisses, &shErrs);
        cliPrint("Compile facts (hlsl groups): cache-hit %d, D3DCompile %d, errors %d\n",
                 shHits, shMisses, shErrs);

        // 粒子域 HLSL 预热 — 纯D3DCompile批量(dx11CompileShader FNV-1a磁盘
        // 缓存; F#2173: GL程序缓存已随GL链移除)
        // (#2613) 枚举=组文件自动扫描(种子集; mesh对等懒登记文件由暖机链
        // 末尾 group_sweep 全集兜底); 进度计数自动钳制无硬编码依赖。
        // (#2260) parallel: 函数内部多线程编译(大文件并行收益显著)。
        s_genHlslPhase = 1;  // (#2219) 粒子域段
        s_genHlslTotalHlsl = genCore ? 23 : 53;   // (#2613) 仅进度显示基数(单调钳制), 非清单期望
        s_genHlslTotalPart = genCore ? 34 : 38;
        s_genHlslBase = dx11CompileProgressCount();  // 段内计数基线
        genwarm::genProgress(0.42, "particle_hlsl", 0, s_genHlslTotalPart);
        int partRv = fccPrecompileParticleHlsl(genCore, /*parallel=*/true,
                                               /*injected=*/false);  // (#2349)
        // gen编译段结束: 串行收取挂起的驱动 JIT(#2217: 并发建对象有NV驱动锁
        // 互踢风险)。编译通知钩子保持注册 — 泵期注入重建的 GENFILE 照常上报
        // (计数型 GENPROG 被 genProgress 单调保护丢弃, 无害)。
        int nPendingJit = dx11FlushParallelJit();
        if (nPendingJit > 0)
            cliPrint("Parallel compile done, driver JIT flushed: %d entries\n", nPendingJit);
        // #2203 粒子域暖机链: 设备上 init(建 GPU 对象=驱动 JIT) + lua 注入收敛泵 +
        // atlas/perlin/mesh 落盘 + LKG 快照推进; 无设备(warmRv=2)=容错跳过。
        int chainRv = genwarm::particleChain();
        genwarm::finish();
        // (#2235) 缓存自校验: 逐条核对本次落盘文件仍在(防并发安装清目录/写
        // 失败的"日志完成但文件缺失"半热缓存)。缺失=不打印终态done行+退出码4
        // → 安装器/build.bat 按不完备增量重试(缓存内容寻址, 已编条目秒级HIT)。
        int cacheMissing = dx11VerifyCacheFiles();
        dx11WriteCacheManifest();   // (#11678) 键清单: 安装器GC区分陈旧键/运行期变体键
        if (cacheMissing == 0) {
            genwarm::genProgress(1.0, "done");  // (#2219) 无设备/容错路径补终点(单调保护)
        } else {
            cliPrint("WARNING: %d shader cache file(s) missing after gen "
                     "(concurrent cache wipe or write failure)\n",
                     cacheMissing);
        }
        if (partRv == 3 || chainRv == 3) fccGracefulExitNow(3);  // 真实HLSL错误 → 阻断构建/安装
        // (#2613) 全自动发现 sweep — 各域 precompileShaders 的形态表是
        // "编译形态知识"(entry 约定/宏变体)但文件覆盖靠人肉清单必漂移。
        // fpk VFS 全量枚举 res/shaders/hlsl 下 .hlsl(磁盘优先+包内兜底):
        // 粒子组由组扫描全覆盖(跳过), 其余文件逐个先 peek 探测(已编键
        // 零成本跳过), MISS 才按前缀候选 entry 序尝试编译 — 新增 shader
        // 文件自动纳入安装缓存; 无入口的 include 片段/纯宏变体源(如
        // cs_ocean_fft 无宏版)全候选失败按正常跳过。零硬编码清单, 与域
        // 函数正交(域表条目此处必 HIT)。
        // 位置注意: 必须在暖机链 chainRv 判定之后 — 宏变体源的预期编译
        // 失败会计入全局 err 统计, 先于此处会让暖机链 errors>0 误判 rv=3。
        if (!genCore) {
            // 两阶段: ①forEachFile+peek探测(轻量)收集MISS任务 ②并行编译 —
            // 大CS的D3DCompile深递归须64MB编译线程(#2595), 主线程直编必栈
            // 溢出(8MB)。entry候选序[Main,main]两轮。
            int swCovered = 0, swNoEntry = 0, swSrcFail = 0, swCompiled = 0;
            struct SwItem { std::string rel, src; const char* target; };
            std::vector<SwItem> swItems;
            fpk::forEachFile([&](const fpk::FileInfo& fi) {
                if (fi.virt.size() < 23 ||
                    fi.virt.compare(fi.virt.size() - 5, 5, ".hlsl") != 0 ||
                    fi.virt.compare(0, 17, "res/shaders/hlsl/") != 0)
                    return;
                std::string rel = fi.virt.substr(11);   // "hlsl/..."
                // 规范化: virt 可能携带中缀双斜杠(vfsListDir 磁盘/包合并
                // 拼接产物) — 去前导杠+折叠双杠, 否则前缀排除失效会把
                // type/ 等纯 include 片段当独立 shader 编译(巨展开风险)
                while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
                for (size_t dd; (dd = rel.find("//")) != std::string::npos;)
                    rel.erase(dd, 1);
                if (rel.compare(0, 13, "hlsl/particle") == 0 &&
                    (rel.size() == 13 || rel[13] == '/'))
                    return;   // 粒子组全域(F4 组扫描全覆盖)
                size_t sl = rel.find_last_of('/');
                std::string base = (sl == std::string::npos) ? rel : rel.substr(sl + 1);
                const char *e1, *t1;
                if (base.rfind("vs_", 0) == 0) { e1 = "VSMain"; t1 = "vs_5_0"; }
                else if (base.rfind("fs_", 0) == 0 || base.rfind("ps_", 0) == 0) { e1 = "PSMain"; t1 = "ps_5_0"; }
                else if (base.rfind("cs_", 0) == 0) { e1 = "CSMain"; t1 = "cs_5_0"; }
                else { swNoEntry++; return; }   // 非 shader 形态命名(脚本/数据)
                // 组名=hlsl 一级子目录(backend/sky/...; 根下散文件统一
                // "gen-sweep") — 防把非粒子域文件拉进 particles 热重载组
                std::string grp = "gen-sweep";
                {
                    size_t g0 = rel.find('/');
                    size_t g1 = (g0 == std::string::npos)
                                    ? std::string::npos
                                    : rel.find('/', g0 + 1);
                    if (g1 != std::string::npos) grp = rel.substr(g0 + 1, g1 - g0 - 1);
                }
                std::string src;
                if (!shaderMgr::getSourceCopyBase(rel.c_str(), src, grp.c_str())) {
                    swSrcFail++;
                    return;
                }
                // 候选 entry 逐个探测: 命中即已覆盖; 全 MISS 收集待编
                const char* entries[2] = { e1, "main" };   // 粒子族 Main, render/backend 族 main
                for (int ei = 0; ei < 2; ei++) {
                    if (dx11ShaderCachePeek(src.c_str(), entries[ei], t1, 0)) {
                        swCovered++; return;   // 域函数已编/上轮已落盘
                    }
                }
                swItems.push_back({std::move(rel), std::move(src), t1});
            });
            // 两轮编译: 主候选失败再试副候选(main) — 并行(64MB栈线程)
            // (#3451) swProbeFail=盲试探测失败计数: include片段/宏变体源
            // (如 cs_ocean_fft 无宏版)必败属预期(#2661 预编尝试语义),
            // 非程序集真错误 — 循环出口回滚, 防 "Compile facts: errors N"
            // 恒定底噪掩盖真错误(域表/主路径才是真错误暴露口)。
            int swProbeFail = 0;
            for (int round = 0; round < 2 && !swItems.empty(); round++) {
                std::vector<Dx11ShTask> swTasks;
                std::vector<SwItem> retry;
                for (auto& it : swItems) {
                    const char* entry =
                        (it.target[0] == 'v') ? (round == 0 ? "VSMain" : "main")
                        : (it.target[0] == 'p') ? (round == 0 ? "PSMain" : "main")
                                                : (round == 0 ? "CSMain" : "main");
                    Dx11ShTask t;
                    t.src = it.src;
                    t.entry = entry;
                    t.target = it.target;
                    t.flags = 0;
                    t.label = it.rel;   // (#2424) GENFILE 文件级标签
                    swTasks.push_back(std::move(t));
                }
                std::vector<ID3DBlob*> blobs;
                dx11CompileShadersParallel(swTasks, blobs);
                for (size_t i = 0; i < blobs.size(); i++) {
                    if (blobs[i]) { blobs[i]->Release(); swCompiled++; }
                    else {
                        // (#3451) 盲试探测失败: sweep 按文件名规则猜入口,
                        // include 片段/宏变体源(如 cs_ocean_fft 无宏版)
                        // 必败属预期(#2661 预编尝试语义), 非程序集真错误
                        // ——计数出口回滚, 防 "Compile facts: errors N"
                        // 恒定底噪掩盖真错误(域表/主路径才是真错误暴露口)。
                        swProbeFail++;
                        if (round == 0) retry.push_back(swItems[i]);   // 主候选败→副候选轮
                    }
                }
                swItems = std::move(retry);
            }
            // (#3451) sweep 盲试失败全属探测预期 — 回滚 err 底噪。
            while (swProbeFail-- > 0) dx11CompileErrRetract();
            cliPrint("Auto sweep fallback: %d covered (already compiled by domain "
                     "tables/earlier passes), %d newly compiled, %d non-shader, %d srcfail\n",
                     swCovered, swCompiled, swNoEntry, swSrcFail);
            // (#2661) sweep 条目补录清单 — dx11WriteCacheManifest 在 Auto sweep
            // 之前执行(main 出口顺序), sweep 搬运/新编落盘条目漏出 gen_keys.txt
            // (xin 实测 scene 组 3 条) → 安装器 GC 的"上次清单"判据失准 + 下次
            // 升级增量判定看不到。幂等重写(含全部 s_cachePathsWritten)。
            dx11WriteCacheManifest();
        }
        // (#3133) 终态编译事实(含粒子段/收敛泵/sweep) — 判定本轮是否真有新内容编译
        dx11CompileStats(&shHits, &shMisses, &shErrs);
        cliPrint("Compile facts (total incl. particles/pump/sweep): cache-hit %d, D3DCompile %d, errors %d\n",
                 shHits, shMisses, shErrs);
        if (got == expect)   // (#2613) expect=0: 全量模式零编译=部署/组清单异常
            cliPrint("WARNING: precompile count 0 (shader source dirs missing?)\n");
        // 退出码: 0=成功 | 2=容错(设备在但粒子 init 失败, 运行期按需现编, #1708)
        //          4=缓存不完备(#2235, 调用方应增量重试)
        fccGracefulExitNow(cacheMissing > 0 ? 4 : ((warmRv == 0 && chainRv == 2) ? 2 : 0));
    }
}

// 文件关联CLI域: --associate_file_types/--pay-uninstall-event/--unassociate/--set-auto-associate
static void startupAssocCli(int argc, char** argv) {
    // 安装时使用: 注册媒体文件类型关联，然后退出
    // 支持 --associate_file_types（全部）或 --associate_file_types=jpg,png,...（指定）
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--associate_file_types", 22) != 0) continue;
        // 检查是否有 =ext1,ext2,... 参数
        const char* eq = strchr(argv[i], '=');
        std::string exePath = getFccExePath();
        cliPrint(_("注册文件类型关联...\n"));
        std::vector<std::string> regd;  // 本轮注册的扩展名(带点)
        if (eq) {
            // 选择性注册：解析逗号分隔的扩展名列表
            std::string extList(eq + 1);
            std::string cur;
            for (size_t j = 0; j <= extList.size(); j++) {
                if (j == extList.size() || extList[j] == ',') {
                    if (!cur.empty())
                        regd.push_back((cur[0] != '.') ? ("." + cur) : cur);
                    cur.clear();
                } else {
                    cur += extList[j];
                }
            }
        } else {
            // 全部注册
            regd.insert(regd.end(), getImageExts().begin(), getImageExts().end());
            regd.insert(regd.end(), getVideoExts().begin(), getVideoExts().end());
            regd.insert(regd.end(), getMusicExts().begin(), getMusicExts().end());
        }
        // 整批一次性写入 + 整批一次壳广播 + 闭环重写重试(修掉被系统自愈回系统默认
        // 的项)。旧逐项写入/逐项广播让 Explorer 关联监视器的自愈撞上我们的写入窗口，
        // 每次安装都有若干项被判为未生效 → 弹「系统设置→默认应用」页(根因)。
        // (#13455 复发根修) CLI 子进程是无人值守场景: 即使闭环后仍有真残余
        // (并发安装/多 fcc 实例活动时的竞态残余, 21:37 实测 pending=1)也
        // **绝不拉起系统设置页** — 无用户交互的进程不应弹系统窗口。残余交由
        // ①首启 ensureFileAssociations(非交互闭环)自动补全 ②设置面板关联区块
        // 显示状态并由用户主动引导(registerOneExtension interactive 路保留)。
        int pending = registerExtensionsForInstall(exePath, regd);
        // ASCII 观测行(安装器把本子进程 stdout 重定向到 assoc.log，供事后诊断)
        cliPrint("assoc: total=%u pending=%u guided=0\n",
                 (unsigned)regd.size(), (unsigned)pending);
        cliPrint(_("文件类型关联完成\n"));
        fccForceExitNow(0);
    }

    // 付费卸载事件（fcc_uninstaller RunCmd 触发；无 UI 无输出）：由 pay_core
    // （P2 起 *.cpp.enc 密文入库）写 unl=now、counter++ 并同步三副本后立即退出。
    // 明文侧仅此触发点，不含任何金额/资格语义（docs/pay.md §4.1.3）。
    // 注：声明而非 include pay_core.h —— 明文模块禁止触碰密文模块内部头（§3.1）。
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--pay-uninstall-event") != 0) continue;
        pay::notifyUninstallEvent();
        fccForceExitNow(0);
    }

    // 卸载时使用: 取消所有支持的媒体文件类型关联，然后退出
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--unassociate_file_types") != 0) continue;
        cliPrint(_("取消文件类型关联...\n"));
        for (const auto& ext : getImageExts())
            unregisterOneExtension(ext);
        for (const auto& ext : getVideoExts())
            unregisterOneExtension(ext);
        for (const auto& ext : getMusicExts())
            unregisterOneExtension(ext);
        cliPrint(_("文件类型关联已取消\n"));
        fccForceExitNow(0);
    }

#ifdef _WIN32
    // 安装器使用: 写 fcc.json 的 association.auto_associate 后退出。
    // --set-auto-associate=0 → 安装时未勾选"关联文件类型": 关闭自动关联并
    // 清 associate_* 标志(首启 ensureFileAssociations 不再补全);
    // =1 → 恢复自动关联。
    // 经 fcc 自身 settingsInit/settingsSaveNow 处理: 与 fcc.json 键名/合并
    // 语义完全一致, 既有其他用户设置无损保留。
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--set-auto-associate=", 21) != 0) continue;
        bool enable = atoi(argv[i] + 21) != 0;
        wchar_t exePathBufW[MAX_PATH];
        if (GetModuleFileNameW(nullptr, exePathBufW, MAX_PATH) > 0) {
            fs::path exeDirPathW(exePathBufW);
            exeDirPathW = exeDirPathW.parent_path();
            std::wstring ws = exeDirPathW.wstring();
            int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (len > 0) {
                std::string exeDir(len - 1, '\0');
                WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, exeDir.data(), len, nullptr,
                                    nullptr);
                settingsInit(exeDir);
                g_config.autoAssociate = enable;
                if (!enable) {
                    g_config.associateImages = false;
                    g_config.associateVideos = false;
                    g_config.associateMusic = false;
                }
                settingsSaveNow();
            }
        }
        fccForceExitNow(0);
    }

    // (#16627) UAC提升权限子进程: 写/删 HKLM 登录自启动值后立即退出。
    // --autostart-elevate=<0|1> [附加参数...] (ShellExecute runas 拉起, 已提权)
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--autostart-elevate=", 20) != 0) continue;
        bool enable = argv[i][20] == '1';
        std::string rest;
        for (int j = i + 1; j < argc; j++) { rest += argv[j]; rest += " "; }
        if (!rest.empty() && rest.back() == ' ') rest.pop_back();
        int r = autostartElevateWrite(enable, rest.c_str());
        cliPrint("autostart-elevate: enabled=%d result=%d\n", enable ? 1 : 0, r);
        fccForceExitNow(r == 0 ? 0 : 1);
    }

    // (#16629) 卸载清理: 删除 HKCU+HKLM(尽力) Run "fcc" 自启动值后退出。
    // uninstall.exe DoUninstall 经 RunCmd(exe, "--autostart-off") 调用。
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--autostart-off") != 0) continue;
        autostartClearAll();
        cliPrint("autostart-off: cleared\n");
        fccForceExitNow(0);
    }
    // (#3494) 改名迁移: 登录自启 Run 值引用旧主程序名(同目录 fcc.exe)→改写为当前路径
    autostartMigrateLegacyExePaths();
#endif
}

// 图像列表域: MPV可用性检查/always-clothes门控/目录扫描/插件格式同步/空列表回退
static void startupImageList(std::string& pathArg, bool alwaysClothesCli, bool& inputIsMusicOut) {
    if (pathArg.empty() || pathArg == "embedded://fcc.jpg" || pathArg == "__embedded__") {
        vacc::setEmbeddedStartup();
        pathArg = fpk::factoryImagePath();
        LOGI("[fcc] 显示 %s\n", pathArg.c_str());
    }

    // ---- MPV插件可用性检查（用于决定视频是否进入图片列表） ----
    bool mpvPluginAvailable = false;
    if (g_config.mpvPluginEnabled) {
        // 安装程序版: fcc_mpv_plugin.dll 在 exe 尾部文件表中(插件扫描时
        // 提取到 %TEMP%\fcc_self\plugins 加载), exe 同目录必然不存在 →
        // 先查尾部文件表, 命中即视为可用(否则视频/音乐被误判不可播放直接退出,
        // 右键菜单"打开"媒体文件失败!)
        if (selfinst::g_installerMode && selfinst::hasTailFile("plugins/fcc_mpv_plugin.dll")) {
            mpvPluginAvailable = true;
        } else {
            wchar_t exeDirBufW[MAX_PATH];
            if (GetModuleFileNameW(nullptr, exeDirBufW, MAX_PATH) > 0) {
                fs::path exeDirW(exeDirBufW);
                exeDirW = exeDirW.parent_path();
                fs::path dllPath1 = exeDirW / "fcc_mpv_plugin.dll";
                fs::path dllPath2 = exeDirW / "plugins" / "fcc_mpv_plugin.dll";
                mpvPluginAvailable =
                    (GetFileAttributesW(dllPath1.wstring().c_str()) != INVALID_FILE_ATTRIBUTES ||
                     GetFileAttributesW(dllPath2.wstring().c_str()) != INVALID_FILE_ATTRIBUTES);
            }
        }
    }
    // --always-clothes: 必须在目录扫描前生效
    if (alwaysClothesCli) {
        setAlwaysClothes(true);
        ImageList::setClothOnlyImages(true);
        g_config.clothEnabled = true;
        if (g_config.airwaveIdleMult < 1.0f) g_config.airwaveIdleMult = 1.0f;
        LOGD("[--always-clothes] 仅静止图 + 强制全图布料; "
                 "布料未就绪绝不 Present 平面图\n");
    }

    ImageList::setIncludeVideos(alwaysClothesCli ? false : mpvPluginAvailable);
    // 音乐文件：仅当命令行参数是音乐文件时才加入列表
    bool inputIsMusic = ImageList::isMusicFile(utf8ToPath(pathArg));
    inputIsMusicOut = inputIsMusic;
    if (alwaysClothesCli && inputIsMusic) {
        cliPrint(_("错误: --always-clothes 不支持音乐文件: %s\n"), pathArg.c_str());
        fccForceExitNow(1);
    }
    ImageList::setIncludeMusic(mpvPluginAvailable && inputIsMusic && !alwaysClothesCli);
    // 音乐独占模式：不添加图片/视频到列表
    // 仅当MPV可用时才启用音乐独占模式，否则会导致音乐文件无法播放却卡死
    ImageList::setMusicOnly(inputIsMusic && mpvPluginAvailable && !alwaysClothesCli);

    if (alwaysClothesCli && ImageList::isVideoFile(utf8ToPath(pathArg))) {
        cliPrint(_("错误: --always-clothes 不支持视频文件: %s\n"), pathArg.c_str());
        fccForceExitNow(1);
    }
    {
        std::string ext = utf8ToPath(pathArg).extension().string();
        for (char& c : ext)
            c = (char)tolower((unsigned char)c);
        if (alwaysClothesCli && ext == ".gif") {
            cliPrint(_("错误: --always-clothes 不支持动图 GIF: %s\n"), pathArg.c_str());
            fccForceExitNow(1);
        }
    }

    // 如果输入是媒体文件但MPV不可用，直接退出
    if (!mpvPluginAvailable && (ImageList::isVideoFile(utf8ToPath(pathArg)) || inputIsMusic)) {
        cliPrint(_("MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"
                   "请在设置中启用MPV插件后重启程序。\n"),
                 pathArg.c_str());
        fccForceExitNow(1);
    }

    // (#2930) 插件格式启动准入同步（通用机制，零格式硬编码）：
    // PluginHost::load() 的后台扫描线程对插件自声明格式(register_format →
    // isPluginImageFormat 运行期动态查询)的注册可能晚于 build() 的目录扫描，
    // 命令行/文件关联打开插件格式文件会被漏掉 → 列表空，误报"未找到图片"
    // 提前退出（主循环 addPluginFiles 补扫已到不了）。仅当列表为空且插件
    // 扫描仍在进行时同步等待（有界超时防插件装载挂死），注册完成后用同一
    // 输入重建列表；常规启动（列表非空/扫描已完/未请求装载）零等待。
    // 主体对格式的知识完全来自插件运行时自声明，任何插件格式通用受益。
    auto syncPluginFormatsForStartup = [](auto&& rebuild) {
        if (!vacc::images().empty() || vacc::embeddedDisplay())
            return;
        if (!plugins().isScanning())
            return;
        const double tSync = platformGetTime();
        plugins().waitForScanDone(10000);   // 序14(#3116): 条件变量等扫描完成（即时醒），超时兜底不变
        if (plugins().pluginsScanned() && plugins().hasCustomFormats() &&
            vacc::images().empty()) {
            LOGI("[Startup] plugin formats registered (+%.0fms), rebuild image list\n",
                     (platformGetTime() - tSync) * 1000.0);
            rebuild();
        }
    };

    // ---- 图像列表 ----
    double tDirStart = platformGetTime();
#ifdef _WIN32
    {
        // 直接用宽字符API构造path，确保中文路径正确
        int wlen = MultiByteToWideChar(CP_UTF8, 0, pathArg.c_str(), -1, nullptr, 0);
        std::wstring wpath(wlen, 0);
        MultiByteToWideChar(CP_UTF8, 0, pathArg.c_str(), -1, wpath.data(), wlen);
        if (wlen > 0 && wpath.back() == L'\0') wpath.pop_back();
        // 无参数启动（内嵌图片）只加载单文件，不扫描临时目录
        if (vacc::embeddedDisplay())
            vacc::images().buildSingle(fs::path(wpath));
        else {
            vacc::images().build(fs::path(wpath));
            syncPluginFormatsForStartup(
                [&] { vacc::images().build(fs::path(wpath)); });
        }
    }
#else
    if (vacc::embeddedDisplay())
        vacc::images().buildSingle(utf8ToPath(pathArg));
    else {
        vacc::images().build(utf8ToPath(pathArg));
        syncPluginFormatsForStartup(
            [&] { vacc::images().build(utf8ToPath(pathArg)); });
    }
#endif
    double tDirEnd = platformGetTime();
    if (vacc::images().empty()) {
        // 如果输入是视频文件且MPV不可用，给出明确提示
        if (!mpvPluginAvailable && (ImageList::isVideoFile(utf8ToPath(pathArg)) ||
                                    ImageList::isMusicFile(utf8ToPath(pathArg))))
            cliPrint(_("MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"), pathArg.c_str());
        else if (alwaysClothesCli)
            cliPrint(_("错误: --always-clothes 未找到可做全图布料的静止图 "
                       "(已排除视频/音乐/GIF): %s\n"),
                     pathArg.c_str());
        else if (!s_luaCode.empty()) {
            // --lua 模式图片列表为空(路径无效/目录无图) → 回退内嵌图
            // 继续执行 lua(与无图启动一致, 显示 fcc.jpg), 不再静默退出
            cliPrint(_("[fcc] 未找到图片: %s — 回退内嵌图继续执行 --lua\n"), pathArg.c_str());
            vacc::setEmbeddedDisplay(true);
            pathArg = fpk::factoryImagePath();
            vacc::images().buildSingle(utf8ToPath(pathArg));
        } else {
            LOGW("未找到图片\n");
            fccForceExitNow(1);
        }
    }
    LOGI("[fcc] 输入=%s 索引=%d 来源=%s\n", pathArg.c_str(), vacc::images().currentIndex(),
             vacc::images().empty()
                 ? "(无图)"
                 : vacc::images().source(vacc::images().currentIndex()).c_str());
    LOGI("[启动] 首图就绪: %.0fms (列表后台扫描中, 当前 %zu 项)\n",
             (tDirEnd - tDirStart) * 1000, vacc::images().size());
}

// ============================================================================
// (#2635/#3114) mainImplStartup: 原 mainImpl 启动段(纯搬运, 行为零变更)。
// 覆盖: AppX剥离/自校验/D3D早期创建/WARP先行/崩溃捕获/CLI子命令/参数解析/
// 安装预热/单实例/debug-server/截屏热键/MPV检查/目录扫描/图像列表。
// 返回后 mainImpl 继续"屏幕尺寸"段(原3621行)。
// ============================================================================
void mainImplStartup(int argc, char** argv, MainStartupState& st) {
    startupEarlyBoot(argc, argv);
    backward::SignalHandling sh;
    // 注册退出前置钩子 — 所有 fccForceExitNow 退出路径(WM_CLOSE/
    // WM_QUIT/shouldExit检查/错误退出)统一先排干待打印的 --lua 结果
    g_fccPreExitHook = fccLuaPumpDrainOnExit;

    // ---- P6 崩溃捕获（docs/pay.md §4.6）：UEF 后装者生效 → 必须在
    // backward::SignalHandling 之后安装；filter 内零 CRT/零堆/零锁，写失败放弃。
    // 覆盖范围：全部线程的未处理异常（含 CLI 子命令/插件阶段）；
    // 诚实声明：堆损坏 __fastfail 等绕过 SEH 的致命错误无法捕获。----
    crashrep::installFilter();

    s_appArgc = argc;
    s_appArgv = argv;
    g_fccBootT0 = platformGetTime();  // 启动计时基准(诊断/measure消费)
    // 设置 C locale 为 UTF-8，防止 fs::path::string() 等 codecvt 操作
    // 对中文路径抛 "No mapping for the Unicode character" 异常（每帧卡死UI）
    // MSVC 扩展: ".UTF-8" = C locale + code page 65001 (UTF-8)
#ifdef _WIN32
    setlocale(LC_ALL, ".UTF-8");
#endif

#ifdef _WIN32
    // 请求 1ms 系统定时器分辨率。
    // 帧率上限(fpsMode=1, customFpsCap)依赖 sleep_for 粗等待 + QPC 自旋精补；
    // 不提高定时器分辨率时 sleep 粒度默认 15.6ms（即便其他进程请求过 1ms，
    // 也仅是全局共享值），粗等待阶段会过长 → 自旋阶段不足/失衡。
    // timeBeginPeriod 与 timeEndPeriod 必须配对；进程终止时系统自动回收，
    // fccForceExitNow(TerminateProcess) 路径无需显式恢复。
    timeBeginPeriod(1);
#endif

    // Windows 高 DPI：须在任何窗口创建 / GetSystemMetrics 之前启用
#ifdef _WIN32
    enableDpiAwareness();
#endif

#ifdef _WIN32
    // --screenshot: 独立截屏模式 — 不加载图片/窗口/DX11/插件等重资源
    // 热键由主 fcc 进程注册，触发后启动主程序自身 --screenshot 子进程
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--screenshot") == 0) {
            int ret = runScreenshotMode();
            fccForceExitNow(ret);
        }
    }
#endif

    // === 全局随机数种子: 高精度时间初始化 ===
    // 确保每次启动FCC时，所有用到rand()的地方（粒子系统、微风、声浪等）
    // 都产生不同的随机序列，避免每次效果完全相同
    {
        auto now = std::chrono::high_resolution_clock::now();
        auto ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
        srand((unsigned int)(ns & 0xFFFFFFFFu));
        // #2595 Phase3金标准harness: FCC_PARTICLE_SEED钉定全局随机种子(跨进程逐帧可比);
        // 未设置=零影响。粒子域消费点见particles::particleRngSeedPin(纹理/发射种子)
        if (const char* ps = fcc::envGet("FCC_PARTICLE_SEED")) {
            long long v = atoll(ps);
            if (v) {
                srand((unsigned int)(unsigned long long)v);
                printf("[harness] FCC_PARTICLE_SEED=%lld 钉定全局随机种子\n", v);
            }
        }
    }

    // === D3D11设备异步创建 ===
    // 历史设计曾为"GL worker先拿锁建窗, D3D随后"避免互踢; #9640 起改为
    // D3D先行/GL排队(worker等d3dCreateDone事件), #2131 进一步把启动点
    // 提前到 tStart 后(多语言/配置初始化之前, 见该处注释),
    // 3535/4185两处幂等调用仅兜底。

    // Vectored Exception Handler: 捕获所有线程的崩溃（包括 mpv 内部线程）
    // 在崩溃时立即写入崩溃日志（backward 的 SetUnhandledExceptionFilter
    // 只截获主线程）
    // #3108 VEH风暴治理（实测 %TEMP%\fcc_crash.txt 49.5MB/31.17万条）:
    // (a) 过滤非致命异常族: COM/RPC 0x8001xxxx(RPC_S_CALLPENDING等套间
    //     投递)、单步 0x80000004;
    // (b) 全局时间限流: 同窗异常只计数不落盘 — SEH 吞掉驱动AV后上游
    //     0.5s重试环逐帧重抛(31.17万条中31.1687万条=0xC0000005), 每条
    //     open/write/flush/close 磁盘IO不可持续; 500ms窗口+suppressed
    //     聚合计数把IO上界压到≤2次/秒, 计数随下次落盘不丢信息;
    // (c) 落盘改Win32原生句柄(VEH可在任意线程任意锁持有中触发, CRT
    //     FILE锁/堆锁有死锁与二次异常风险), 分段WriteFile;
    // (d) 按大小轮转: >4MB 转 fcc_crash.old 防无限膨胀。
    static auto s_vehHandler = [](PEXCEPTION_POINTERS ep) -> LONG {
        DWORD code = ep ? ep->ExceptionRecord->ExceptionCode : 0;
        // 只处理真正的致命异常（忽略 C++ 异常、断点等）
        if (code == 0xE06D7363 ||                 // C++ exception — 已有 try-catch
            code == 0x80000003 ||                 // breakpoint
            code == 0x80000004 ||                 // single-step(调试/采样, 非崩溃)
            code == 0x406D1388 ||                 // SetThreadName (MSVC线程命名，正常行为)
            code == DBG_PRINTEXCEPTION_C ||       // OutputDebugString
            (code & 0xFFFFFF00u) == 0xE24C4A00u ||// LuaJIT LJ_EXCODE(lua
                                                  // error()/运行时错误的SEH投递,
                                                  // lua_pcall一阶即捕获, 非崩溃)
            (code & 0xFFFF0000u) == 0x80010000u ||  // RPC/COM 0x8001xxxx族
                                                   // (0x80010108 RPC_S_CALLPENDING
                                                   // 等套间跨线程, 非崩溃投递)
            code < 0x10000u)                        // 低位Win32错误码族(RPC_S_*如
                                                   // 0x6BA经KERNELBASE!RaiseException
                                                   // 传播, RpcTryExcept/RPC运行时
                                                   // 内部捕获的正常控制流, 非崩溃)
            return EXCEPTION_CONTINUE_SEARCH;

        // 限流: 500ms 窗口内重复异常(任意码)只计数, 不碰磁盘
        static std::atomic<ULONGLONG> s_nextWrite{0};
        static std::atomic<ULONGLONG> s_suppressed{0};
        ULONGLONG now = GetTickCount64();
        if (now < s_nextWrite.load(std::memory_order_relaxed)) {
            s_suppressed.fetch_add(1, std::memory_order_relaxed);
            return EXCEPTION_CONTINUE_SEARCH;
        }
        char tmp[512];
        DWORD len = GetTempPathA(sizeof(tmp), tmp);
        if (len > 0) {
            char path[MAX_PATH];
            snprintf(path, sizeof(path), "%sfcc_crash.txt", tmp);
            HANDLE f = CreateFileA(path, GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_ALWAYS, 0, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                // >4MB 轮转 .old (轮转后重开)
                LARGE_INTEGER sz{};
                if (GetFileSizeEx(f, &sz) && sz.QuadPart > 4ll * 1024 * 1024) {
                    CloseHandle(f);
                    char old[MAX_PATH];
                    snprintf(old, sizeof(old), "%sfcc_crash.old", tmp);
                    MoveFileExA(path, old, MOVEFILE_REPLACE_EXISTING);
                    f = CreateFileA(path, GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_ALWAYS, 0, nullptr);
                }
            }
            if (f != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER zero{};
                SetFilePointerEx(f, zero, nullptr, FILE_END);
                char line[448];
                int n = snprintf(line, sizeof(line),
                                 "\n!!! VEH CAUGHT CRASH !!!\n"
                                 "ExceptionCode: 0x%08X\n"
                                 "ExceptionAddress: 0x%016llX\n",
                                 code,
                                 (unsigned long long)(ep ? (uintptr_t)ep->ExceptionRecord->ExceptionAddress
                                                         : 0));
                if (n < 0) n = 0;
                if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
                DWORD wrote = 0;
                WriteFile(f, line, (DWORD)n, &wrote, nullptr);
                if (code == 0xC0000005 && ep && ep->ExceptionRecord->NumberParameters >= 2) {
                    n = snprintf(line, sizeof(line),
                                 "Access type: %s, Address: 0x%016llX\n",
                                 ep->ExceptionRecord->ExceptionInformation[0] == 0   ? "READ"
                                 : ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "WRITE"
                                                                                     : "EXECUTE",
                                 (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
                    if (n > 0) {
                        if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
                        WriteFile(f, line, (DWORD)n, &wrote, nullptr);
                    }
                }
                ULONGLONG supp = s_suppressed.exchange(0, std::memory_order_relaxed);
                if (supp > 0) {
                    n = snprintf(line, sizeof(line), "(%llu repeats suppressed)\n",
                                 (unsigned long long)supp);
                    if (n > 0) {
                        if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
                        WriteFile(f, line, (DWORD)n, &wrote, nullptr);
                    }
                }
                n = snprintf(line, sizeof(line), "Thread ID: %lu\n",
                             GetCurrentThreadId());
                if (n > 0) {
                    if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
                    WriteFile(f, line, (DWORD)n, &wrote, nullptr);
                }
                CloseHandle(f);
            }
            s_nextWrite.store(now + 500, std::memory_order_relaxed);
        }
        return EXCEPTION_CONTINUE_SEARCH;  // 让 backward/WER 继续处理
    };
    AddVectoredExceptionHandler(1, (PVECTORED_EXCEPTION_HANDLER)s_vehHandler);

    // 安装 GUI: 以主程序映像名拉起, 命中已有 NV GLCache(按进程名分区)。
#ifdef _WIN32
    {
        int child = 0;
        if (selfinst::relaunchGuiAsFccExe(argc, argv, &child)) fccForceExitNow(child);
    }
#endif

    // CLI i18n: 尽早初始化I18n(系统UI语言检测+自定义翻译加载),
    // 随后若 fcc.json 中保存了用户语言则覆盖 → 所有CLI输出遵循用户选择。
    // GUI模式稍后 settingsInit/I18n::init 会再次设置, 互不影响。
    // FPK 必须先于 I18n 单例构造(initDefaults 读 res/i18n)。
    // --update-download 在 %TEMP% 副本运行, 禁止扫盘/等缓存。
    {
        bool skipFpk = false;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--update-download")) {
                skipFpk = true;
                break;
            }
        }
        if (!skipFpk) fpk::init();
    }
    I18n::instance().init();

    // ---- --i18n-dump <path> 导出运行期完整翻译表后退出 ----
    // (官方 res/i18n/*.json + 运行期注册合并结果; 外置化等价
    // 验证与翻译编辑工具用; 无参数默认输出 i18n_dump.json 到 cwd)
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--i18n-dump") != 0) continue;
        const char* out = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[i + 1] : "i18n_dump.json";
        bool ok = I18n::instance().dumpAll(out);
        cliPrint(ok ? "i18n dump -> %s\n" : "i18n dump FAILED: %s\n", out);
        fccForceExitNow(ok ? 0 : 1);
    }

#ifdef _WIN32
    // ---- P5 自动更新: --update-download / --update-install <plan> 独立 stage 进程 ----
    // 更新发起进程复制自身到 %TEMP% 并以本参数拉起（见 updater.h 文件头）。
    // 必须极早拦截：stage 以 %TEMP% 副本运行，无插件/shader/i18n 环境，仅做
    // 纯 Win32 编排（下载→校验→ready / 等父退出→备份→/S 静默安装→结果标记），
    // 不进任何 UI（父进程退出不影响下载，#13830；静默安装不重启，#3550）。
    // (#3476) stage 无 console 且日志未开(setDebugEnabled 在下方 CLI 段) —
    // 先开启使 runUpdateStage/net 诊断落 %TEMP%\fcc_log.txt；退出前同步排干
    // (TerminateProcess 不跑静态析构, LogShutdownGuard 失效)。
    for (int i = 1; i < argc; i++) {
        bool dlStage = strcmp(argv[i], "--update-download") == 0;
        bool insStage = strcmp(argv[i], "--update-install") == 0;
        if (!dlStage && !insStage) continue;
        setDebugEnabled(true);
        const char* plan = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[i + 1] : nullptr;
        if (!plan) {
            cliPrint("%s", _("错误: --update-download 需要计划文件路径\n"));
            logFlushSync();
            fccForceExitNow(1);
        }
        int rc = upd::runUpdateStage(plan, insStage);
        logFlushSync();
        fccForceExitNow(rc);
    }

    // ---- 自安装: --installer <target> 生成安装程序版 ----
    // exe 尾部 ZIP 压缩附加需安装文件 + 文件表 + 标记, 再套自解压外壳; 生成后退出。
    // 安装版/已安装版均可执行(安装版会先剥离旧尾部取基础 exe)。
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--installer") != 0) continue;
        const char* target = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[i + 1] : nullptr;
        if (!target) {
            // 管道(MSBuild 捕获)下 UTF-8 中文按 ACP 回打必乱码 → 英文
            cliPrint("%s", cliIsRealConsole() ? _("错误: --installer 需要指定目标路径\n")
                                              : "ERROR: --installer requires a target path\n");
            fccForceExitNow(1);
        }
        std::string err = selfinst::makeInstaller(target, {}, true);
        if (!err.empty()) {
            cliPrint("%s", err.c_str());
            fccForceExitNow(1);
        }
        fccForceExitNow(0);
    }

    // ---- 自安装: 安装程序版标志(主界面右下角叠加"安装"入口) ----
    // 安装版功能与普通版完全一致: 正常显示 fcc.jpg + 全部
    // 粒子/物理/水波/声浪特效, 仅在主界面右下角多一个"安装"悬浮按钮
    // (renderer.cpp renderFrame 内绘制, 点击进入独立安装向导窗口)。
    // 插件/shader/lua 由尾部文件表提取加载(单 exe 全功能运行)。
    selfinst::g_installerMode = selfinst::isInstallerMode();
#ifdef _WIN32
    // (#11317风主令) 安装/分享程序版非安装阶段仅在临时目录写文件:
    // shader 缓存写目录固定 %TEMP%\fcc_installer\.cache\shader_cache
    // (读取目录链仍含已安装预热缓存 — 读写分离, dx11 collectSearchDirs)。
    if (selfinst::g_installerMode) {
        std::string troot = selfinst::installerTempRoot();
        if (!troot.empty()) dx11SetShaderCacheWriteDir((troot + "\\.cache\\shader_cache").c_str());
    }
#endif

    // ---- 自安装: /S 静默安装(兼容旧安装器参数, install.bat 用) ----
    // 安装程序版: 无 UI 同步安装到 %LOCALAPPDATA%\fcc(默认全选项), 退出码=结果。
    // 处理点在下方 isCli AttachConsole 之后 — 保证静默安装的失败详情
    // (shader编译错误等)经cliPrint输出时console已挂接, build.bat 能看到原因。
    bool g_silentInstallRequested = false;
    bool g_fxUnlockRequested = false;
    if (selfinst::g_installerMode) {
        for (int i = 1; i < argc; i++) {
            if (_stricmp(argv[i], "/S") == 0 || _stricmp(argv[i], "-S") == 0) {
                g_silentInstallRequested = true;
            }
            // (#2354风主令) /FX = 等效向导"硬件性能不足"框勾选"开启特效":
            // 安装UI规则不变, 仅命令行注入同一选择(默认档无+解锁运行期切换权)
            if (_stricmp(argv[i], "/FX") == 0 || _stricmp(argv[i], "-FX") == 0) {
                g_fxUnlockRequested = true;
            }
        }
    }

    // 尽早加载配置（CLI i18n 语言）。日志默认关闭：
    // 仅当命令行带 --debug/--log 时启用日志输出；
    // fcc.json 的 debug 字段不再控制日志。
    {
        bool cliLog = false;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--debug") || !strcmp(argv[i], "--log")) {
                cliLog = true;
                break;
            }
        }
        wchar_t exePathW[MAX_PATH];
        if (GetModuleFileNameW(nullptr, exePathW, MAX_PATH) > 0) {
            fs::path exeDirPath(exePathW);
            exeDirPath = exeDirPath.parent_path();
            fs::path jsonPath = exeDirPath / "fcc.json";
            // (#11317) 安装/分享程序版: exe 旁无配置(不写非临时目录) —
            // 回退 %TEMP%\fcc_installer(演示会话) 与已安装 %LOCALAPPDATA%\fcc
            std::error_code fecc;
            if (!std::filesystem::exists(jsonPath, fecc) && selfinst::g_installerMode) {
                std::string troot = selfinst::installerTempRoot();
                fs::path tmpJson = troot.empty() ? fs::path() : utf8ToPath(troot) / "fcc.json";
                if (!tmpJson.empty() && std::filesystem::exists(tmpJson, fecc)) {
                    jsonPath = tmpJson;
                } else {
                    wchar_t la[MAX_PATH] = {};
                    if (GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH) > 0)
                        jsonPath = fs::path(la) / L"FanSeeSee" / L"fcc.json";
                }
            }
            try {
                if (std::filesystem::exists(jsonPath)) {
                    std::ifstream ifs(jsonPath);
                    nlohmann::json j;
                    ifs >> j;
                    // CLI i18n: 提前读取用户在设置中保存的语言, 使所有CLI命令输出
                    // (--help/--convert/--associate等)遵循用户选择而非仅系统语言
                    if (j.contains("language") && j["language"].is_string())
                        I18n::instance().setLanguage(j["language"].get<std::string>());
                }
            } catch (const std::exception& e) {
                LOGW("[cli] 预读fcc.json语言设置失败(默认语言): %s\n", e.what());
            } catch (...) {
                LOGW("[cli] 预读fcc.json语言设置未知异常(默认语言)\n");
            }
        }
        g_config.debug = cliLog;
        setDebugEnabled(cliLog, "");
        LOGD("[fcc] main 入口, argc=%d\n", argc);
        for (int i = 0; i < argc; i++)
            LOGD("[fcc] argv[%d]=%s\n", i, argv[i]);
    }

    // (#2345) 设备创建耗时补打印 — main 首行的同步创建早于 logger 就绪，那条
    // dbgPrint 被 --debug 开关丢弃(历史实测无争用本底421ms, 他进程满载时
    // 1.4~9.1s)，导致"启动2秒"类投诉无据可查。logger 就绪后补一行。
    {
        extern double g_fccDevCreateMs, g_fccDevLockWaitMs, g_fccDevPickMs;
        if (g_fccDevCreateMs >= 0)
            LOGD("[启动] 设备创建(main首行): %.0fms (GPU锁等待%.0fms, 枚举%.0fms)\n",
                     g_fccDevCreateMs, g_fccDevLockWaitMs, g_fccDevPickMs);
    }

    // D3D11设备异步创建已在前方启动（srand之后），此处无需重复调用

#if defined(NDEBUG) && defined(_DEBUG)
#define FCC_DEBUG_INFO "Debug"
#elif defined(NDEBUG)
#define FCC_DEBUG_INFO "无调试信息"
#else
#define FCC_DEBUG_INFO "带调试信息"
#endif

    // 全局启动时间戳（从main入口开始计时）
    static LARGE_INTEGER s_freq = {};
    static LARGE_INTEGER s_mainEntry = {};
    QueryPerformanceFrequency(&s_freq);
    QueryPerformanceCounter(&s_mainEntry);
    auto msSinceMainEntry = []() -> double {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return (double)(now.QuadPart - s_mainEntry.QuadPart) * 1000.0 / (double)s_freq.QuadPart;
    };

#ifdef _WIN32
    // -mwindows (GUI 子系统)：无控制台窗口，Explorer 打开图片不闪黑窗。
    // CLI 模式时手动 AttachConsole 挂接父进程(cmd)的控制台使 WriteFile 可用。
    {
        bool isCli = false;
        for (int i = 1; i < argc && !isCli; i++) {
            if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") ||
                !strncmp(argv[i], "--convert", 9) || !strcmp(argv[i], "--gen-shader-cache") ||
                !strcmp(argv[i], "--gen-gl-shader-cache") || !strcmp(argv[i], "--shader_cache") ||
                !strncmp(argv[i], "--associate_file_types", 22) ||
                !strcmp(argv[i], "--unassociate_file_types") || !strcmp(argv[i], "--screenshot") ||
                !strcmp(argv[i], "--installer") ||           // 生成安装程序(CLI)
                !strcmp(argv[i], "--i18n-dump") ||           // 导出翻译表(CLI)
                !strcmp(argv[i], "--update-download") ||    // 更新下载stage(CLI)
                !_stricmp(argv[i], "/S") ||                  // 静默安装 — 失败详情
                !_stricmp(argv[i], "-S") ||                  //   (shader编译错误等)必须打到
                                                             //   build.bat 控制台(AttachConsole)
                !strcmp(argv[i], "--log") || !strcmp(argv[i], "--debug") ||
                !strcmp(argv[i], "--lua") ||   // lua脚本执行(打印结果)
                !strcmp(argv[i], "--host")) {  // 远程调试客户端
                isCli = true;
            }
        }
        // CLI子命令模式: fcc convert/resize/rotate ... (argv[1]为内建子命令词,
        // 无路径分隔符/点 → 与下方插件子命令判定同一规则)
        if (argc >= 2 && argv[1][0] != '-' && !strchr(argv[1], '\\') && !strchr(argv[1], '/') &&
            !strchr(argv[1], '.')) {
            isCli = true;
        }
        if (isCli) {
            // -mwindows 程序无控制台：AttachConsole 挂接父进程(cmd)控制台
            // But only if stdout/stderr are not already valid (e.g. piped or redirected)
            HANDLE hStdOut = GetStdHandle(STD_OUTPUT_HANDLE);
            DWORD ft = hStdOut ? GetFileType(hStdOut) : FILE_TYPE_UNKNOWN;
            bool stdoutValid =
                (ft == FILE_TYPE_CHAR || ft == FILE_TYPE_PIPE || ft == FILE_TYPE_DISK);
            if (!stdoutValid) {
                // Try to attach to parent process console (cmd.exe).
                // NEVER AllocConsole — that would pop up an ugly window for GUI usage.
                BOOL ac = AttachConsole(ATTACH_PARENT_PROCESS);
                if (ac) {
                    SetConsoleOutputCP(CP_UTF8);
                    HANDLE hCon = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                              OPEN_EXISTING, 0, nullptr);
                    if (hCon && hCon != INVALID_HANDLE_VALUE) {
                        SetStdHandle(STD_OUTPUT_HANDLE, hCon);
                        SetStdHandle(STD_ERROR_HANDLE, hCon);
                        int fdCon = _open_osfhandle((intptr_t)hCon, _O_TEXT);
                        if (fdCon >= 0) {
                            _dup2(fdCon, 1);
                            _dup2(fdCon, 2);
                            setCliOutput((void*)(intptr_t)fdCon);
                        }
                    }
                }
            }
        }
    }
#endif
    // ---- /S 静默安装实际执行点(isCli AttachConsole之后) —
    // silentInstall的cliPrint失败详情可正常打到build.bat控制台
    if (g_silentInstallRequested) {
        fccForceExitNow(selfinst::silentInstall(g_fxUnlockRequested));
    }
#endif
    // 手动拦截 -h/--help
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            // CLI帮助文本整体作为一个i18n键("CLI_HELP"), 各语言版本含%s占位符(版本/构建类型)
            cliPrint(_("CLI_HELP"), FCC_VERSION_STR, FCC_BUILD_TYPE);
            fccForceExitNow(0);
        }
    }

    startupGenShaderCache(argc, argv);

    // --gen-gl-shader-cache [目录]: 仅预编译粒子域 shader
    // (与 --gen-shader-cache 中的粒子段等价, 但跳过其它HLSL组, 用于单独刷新
    //  粒子缓存; F#2173 DX域: GL程序缓存已移除, 本开关语义=仅粒子HLSL预热)
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--gen-gl-shader-cache") != 0) continue;
        const char* outDir = nullptr;
        if (i + 1 < argc && argv[i + 1][0] != '-') outDir = argv[i + 1];
        char bundled[MAX_PATH] = {};
        if (!outDir && dx11GetBundledShaderCacheDir(bundled, sizeof(bundled))) outDir = bundled;
        if (outDir && outDir[0]) dx11SetShaderCacheWriteDir(outDir);
        if (!dx11EnsureShaderCompiler()) {
            cliPrint("Error: cannot load d3dcompiler (d3dcompiler_47.dll required)\n");
            fccForceExitNow(1);
        }
        // #2203 暖机链(装载→粒子HLSL→设备/JIT/泵/落盘/快照) — 与 --gen-shader-cache
        // 同款, 仅跳过其它 HLSL 组(本开关语义=只刷新粒子域)
        int warmRv = genwarm::setup(argc, argv);
        s_genHlslPhase = 1;                          // (#2219) 本开关=仅粒子域段
        s_genHlslBase = dx11CompileProgressCount();  // 段内计数基线
        genwarm::genProgress(0.42, "particle_hlsl", 0, 38);
        dx11SetCompileNotifyHook(genCompileNotify);
        int partRv = fccPrecompileParticleHlsl(false, true,
                                               /*injected=*/false);  // (#2349)
        int chainRv = genwarm::particleChain();
        genwarm::finish();
        // (#2235) 同 --gen-shader-cache: 自校验+不完备不打done+退出码4(增量重试语义)
        int cacheMissing = dx11VerifyCacheFiles();
        dx11WriteCacheManifest();   // (#11678) 键清单: 安装器GC区分陈旧键/运行期变体键
        if (cacheMissing == 0) {
            genwarm::genProgress(1.0, "done");  // (#2219) 容错路径补终点(单调保护)
        } else {
            cliPrint("WARNING: %d shader cache file(s) missing after gen\n", cacheMissing);
        }
        // 退出码: 3=HLSL错误(阻断) | 2=容错(设备在但粒子init失败) | 4=缓存不完备
        //          (#2235) | 0=成功
        fccGracefulExitNow(
            partRv == 3 ? 3 : (cacheMissing > 0 ? 4 : ((warmRv == 0 && chainRv == 2) ? 2 : 0)));
    }

    startupAssocCli(argc, argv);

#ifdef _WIN32
    // --gen-thumb 无头缩略图生成（资源管理器 FccThumb.dll Shell 扩展
    // 的缓存 miss 后端）。位于单实例检查之前 — 生成进程绝不参与实例互杀；
    // settingsInit 由 thumb_gen_cli 内部自行完成。
    {
        int rc = 0;
        if (thumbgen::tryGenThumbCli(argc, argv, &rc)) fccForceExitNow(rc);
    }
#endif

#ifdef _WIN32
    // --thumb-ext-register/--thumb-ext-unregister — UAC 提升副本分发。
    // 注册/注销触发方(安装向导/设置窗口)经 shellThumbExtRegUnreg 以 runas
    // 启动自身副本(UAC 显示本应用), 副本内已提升在此分发后调 regsvr32
    // (无二次 UAC)。位于单实例检查之前(同 --gen-thumb)。
    {
        int rc = 0;
        if (tryThumbExtCli(argc, argv, &rc)) fccForceExitNow(rc);
    }
#endif

#ifdef _WIN32
    // 卸载时使用: 恢复原系统壁纸并关闭桌面背景模式（卸载器调用，无 UI）
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--desktop-wallpaper-off") != 0) continue;
        // 先加载配置（desktopWallpaperDisableForUninstall 依赖 fcc.json 中的 prev_* 字段）
        {
            wchar_t exePathBufW[MAX_PATH];
            if (GetModuleFileNameW(nullptr, exePathBufW, MAX_PATH) > 0) {
                fs::path exeDirW(exePathBufW);
                exeDirW = exeDirW.parent_path();
                std::wstring ws = exeDirW.wstring();
                int len =
                    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
                if (len > 0) {
                    std::string exeDir(len - 1, '\0');
                    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, exeDir.data(), len, nullptr,
                                        nullptr);
                    settingsInit(exeDir);
                }
            }
        }
        cliPrint(_("关闭桌面背景模式...\n"));
        desktopWallpaperDisableForUninstall();
        cliPrint(_("桌面背景模式已关闭\n"));
        fccForceExitNow(0);
    }
#endif

#ifdef _WIN32
    // --debug / --log 是诊断场景，需要独占运行，
    // 不做单实例互杀（避免被驻留实例挡住或把命令行转发给老实例）
    // --host(远程调试客户端)与 --lua(脚本执行)同属诊断场景 —
    // 客户端实例尤其不能误杀正在运行 debug-server 的目标实例
    // 实际 kill 延后到 settingsInit 之后执行（需读取 fcc.json 的
    // "允许多开"配置决定是否跳过；见下方单实例强制块）
    bool diagMode = false;
    {
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--debug") || !strcmp(argv[i], "--log") ||
                !strcmp(argv[i], "--host") || !strcmp(argv[i], "--lua")) {
                diagMode = true;
                break;
            }
        }
    }
    auto utf8Argv = getUtf8Argv();
    // (#2545) wine: unix 路径参数转换 — Linux 下 `wine FanSeeSee.exe ~/图.jpg` 传来
    // 的 "/home/u/图.jpg" Windows 文件 API 无法识别(wine 不做 argv 路径映射)。
    // 仅 wine 激活; 对以 '/' 开头的参数: ntdll!wine_get_dos_file_name 精确
    // 转换(UTF-8, 盘符路径形式, 返回缓冲为 wine 堆分配 — 进程启动一次性
    // 微量不释放, 避免 wine 堆/CRT 堆互访风险); 探测失败退化 "Z:"+斜杠翻转;
    // 再以 GetFileAttributesW 存在性验证, 不存在保留原样(防误伤非路径参数)。
    if (fccRunningUnderWine()) {
        LOGD("[fcc] Wine 环境: %s (dcomp 不可用, 呈现降级见 [DX11] 日志)\n",
                 fccWineVersion() ? fccWineVersion() : "(版本未知)");
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        typedef char* (CDECL *PFN_wine_get_dos_file_name)(const char*);
        PFN_wine_get_dos_file_name pDosName = ntdll
            ? (PFN_wine_get_dos_file_name)GetProcAddress(
                  ntdll, "wine_get_dos_file_name")
            : nullptr;
        for (auto& a : utf8Argv) {
            if (a.size() < 2 || a[0] != '/' || a[1] == '/') continue;
            std::string dos;
            if (pDosName) {
                char* p = pDosName(a.c_str());
                if (p && *p) dos = p;
            }
            if (dos.empty()) {
                dos = "Z:" + a;
                for (char& c : dos)
                    if (c == '/') c = '\\';
            }
            int wl = MultiByteToWideChar(CP_UTF8, 0, dos.c_str(), -1,
                                         nullptr, 0);
            if (wl <= 0) continue;
            std::wstring wd(wl - 1, 0);
            MultiByteToWideChar(CP_UTF8, 0, dos.c_str(), -1, wd.data(), wl);
            if (GetFileAttributesW(wd.c_str()) != INVALID_FILE_ATTRIBUTES) {
                LOGD("[fcc] wine 路径转换: %s -> %s\n", a.c_str(), dos.c_str());
                a = dos;
            }
        }
    }
    int realArgc = (int)utf8Argv.size();
    std::vector<char*> argvPtrs;
    for (auto& s : utf8Argv)
        argvPtrs.push_back(s.data());
    argvPtrs.push_back(nullptr);
    argv = argvPtrs.data();
    argc = realArgc;
#endif

    // ==== 远程调试参数预扫(--debug-server / --lua / --host) ====
    // 手动解析并从 argv 移除后再走 argparse — 规避两类歧义:
    //   1) --debug-server [port] 的可选端口值会被位置参数 "path" 误吞;
    //   2) --lua <str> 的代码字符串任意开头, argparse 无法区分。
    // 语法:
    //   --debug-server [port] | --debug-server=port   默认端口 8620
    //   --lua <lua代码字符串|脚本文件路径>
    //   --host <addr[:port]>   与 --lua 配合=把代码发往远程 debug-server 执行
    static int s_dbgSrvPort = 0;  // >0 = 本进程开 debug-server
    // s_luaCode/s_luaIsFile 为文件级(pump/drain 函数共享)
    static std::string s_hostAddr;  // --host 目标(空=本地执行)
    static int s_hostPort = 8620;
    static std::string s_cudaDevicesOverride;  // --cuda-visible-devices(空=用 fcc.json 配置)
    {
        std::vector<std::string> kept;
        for (int i = 0; i < argc; i++) {
            std::string a = argv[i] ? argv[i] : "";
            if (a == "--debug-server") {
                s_dbgSrvPort = 8620;
                if (i + 1 < argc) {  // 可选端口(纯数字才算)
                    std::string nx = argv[i + 1] ? argv[i + 1] : "";
                    bool num = !nx.empty() && nx.size() <= 5;
                    for (char c : nx)
                        if (!isdigit((unsigned char)c)) {
                            num = false;
                            break;
                        }
                    if (num) {
                        s_dbgSrvPort = atoi(nx.c_str());
                        i++;
                    }
                }
            } else if (a.rfind("--debug-server=", 0) == 0) {
                s_dbgSrvPort = atoi(a.c_str() + 15);  // "--debug-server=" 恰 15 字符
                if (s_dbgSrvPort <= 0) s_dbgSrvPort = 8620;
            } else if (a == "--dx-debug") {
                // (#2354) D3D11 debug层诊断: 设备创建加DEBUG旗标+InfoQueue消息→dbgPrint
                extern bool g_dxDebugLayer;
                g_dxDebugLayer = true;
            } else if (a == "--lua" && i + 1 < argc) {
                s_luaCode = argv[++i] ? argv[i] : "";
            } else if (a == "--run" && i + 1 < argc) {
                // lua扩展注册的游戏/功能入口(--run <name>)
                s_runName = argv[++i] ? argv[i] : "";
            } else if (a == "--cpu-affinity" && i + 1 < argc) {
                // CPU 选核（预扫层剥离：值格式任意，不进 argparse 注册表）
                cpuaff::setOverride(argv[++i] ? argv[i] : "");
            } else if (a.rfind("--cpu-affinity=", 0) == 0) {
                cpuaff::setOverride(a.c_str() + 15);
            } else if (a == "--cuda-visible-devices" && i + 1 < argc) {
                // CUDA 可见设备（预扫层剥离，同 --cpu-affinity 模式）
                s_cudaDevicesOverride = argv[++i] ? argv[i] : "";
            } else if (a.rfind("--cuda-visible-devices=", 0) == 0) {
                s_cudaDevicesOverride = a.c_str() + 23;  // "--cuda-visible-devices=" 恰 23 字符
            } else if (a == "--host" && i + 1 < argc) {
                std::string hp = argv[++i] ? argv[i] : "";
                size_t colon = hp.rfind(':');
                if (colon != std::string::npos && colon > 0) {
                    s_hostAddr = hp.substr(0, colon);
                    s_hostPort = atoi(hp.c_str() + colon + 1);
                    if (s_hostPort <= 0) s_hostPort = 8620;
                } else {
                    s_hostAddr = hp;
                }
            } else if (i > 0) {
                kept.push_back(a);
            } else {
                kept.push_back(a);  // argv[0]
            }
        }
        // 重建 argv(静态存储保活 — utf8Argv 生命周期不可靠)
        static std::vector<std::string> s_keptStrs;
        static std::vector<char*> s_keptArgv;
        s_keptStrs = kept;
        s_keptArgv.clear();
        for (auto& s : s_keptStrs)
            s_keptArgv.push_back(s.data());
        s_keptArgv.push_back(nullptr);
        argv = s_keptArgv.data();
        argc = (int)s_keptArgv.size() - 1;
    }

    // ---- --host + --lua = 纯客户端模式(无窗口/无GL/无单实例交互) ----
    // POST http://host:port/lua → 打印远程结果 → 退出
    // --lua 文件路径解析助手 — 先按原样(进程cwd)探测; 相对路径未命中
    // 再探测 FCC_CLI_CWD(命令行代理 fcc.exe 透传的调用者cwd — 代理会把子进程
    // cwd 设为 exe 目录, 丢失用户 shell cwd, 此处还原)。命中则把参数重写为
    // 绝对路径并返回 true; 未命中=false(参数作为 lua 代码字符串执行)。
    auto luaArgResolveFile = [](std::string& code) -> bool {
        fs::path p = utf8ToPath(code);
        std::error_code ec;
        if (!code.empty() && fs::is_regular_file(p, ec)) return true;
        if (code.empty() || p.is_absolute()) return false;
        const char* cliCwd = fcc::envGet("FCC_CLI_CWD");
        if (!cliCwd || !*cliCwd) return false;
        std::error_code ec2;
        fs::path alt = fs::path(utf8ToPath(cliCwd)) / p;
        if (!fs::is_regular_file(alt, ec2)) return false;
        code = pathToUtf8(alt);
        return true;
    };
    if (!s_hostAddr.empty()) {
        if (s_luaCode.empty()) {
            cliPrint(_("错误: --host 需要与 --lua 配合使用\n"));
            fccForceExitNow(1);
        }
        // --lua 是文件路径且存在 → 读入; 否则原样作为代码(含调用者cwd解析)
        std::string code = s_luaCode;
        if (luaArgResolveFile(code)) {
            std::ifstream f(utf8ToPath(code).wstring().c_str(), std::ios::binary);
            if (f) {
                code.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                s_luaIsFile = true;
            } else {
                cliPrint(_("错误: 无法读取 lua 文件: %s\n"), code.c_str());
                fccForceExitNow(1);
            }
        }
        std::string resp, err;
        cliPrint("[fcc] 远程执行: http://%s:%d/lua (%zu 字节)\n", s_hostAddr.c_str(), s_hostPort,
                 code.size());
        if (!debugServerHttpPost(s_hostAddr, s_hostPort, "/lua", code, 60000, resp, err)) {
            cliPrint(_("错误: 连接 %s:%d 失败: %s\n"), s_hostAddr.c_str(), s_hostPort, err.c_str());
            fccForceExitNow(1);
        }
        // 解析 {"ok":bool,"output":str,"error":str?}
        int rc = 0;
        try {
            auto j = nlohmann::json::parse(resp, nullptr, false);
            if (j.is_discarded()) {
                cliPrint("%s\n", resp.c_str());
                rc = 1;
            } else if (j.value("ok", false)) {
                std::string output = j.value("output", "");
                if (!output.empty()) cliPrint("%s", output.c_str());
                if (output.empty() || output.back() != '\n') cliPrint("\n");
            } else {
                cliPrint("%s", j.value("output", "").c_str());
                cliPrint(_("Lua错误: %s\n"), j.value("error", "?").c_str());
                rc = 1;
            }
        } catch (...) {
            cliPrint("%s\n", resp.c_str());
            rc = 1;
        }
        fccForceExitNow(rc);
    }

    // ---- --lua(本地) = 文件路径读入; 否则原样作为代码 ----
    // 文件探测含 FCC_CLI_CWD(调用者cwd)相对路径解析
    if (!s_luaCode.empty()) {
        if (luaArgResolveFile(s_luaCode)) {
            std::ifstream f(utf8ToPath(s_luaCode).wstring().c_str(), std::ios::binary);
            if (f) {
                s_luaCode.assign((std::istreambuf_iterator<char>(f)),
                                 std::istreambuf_iterator<char>());
                s_luaIsFile = true;
            } else {
                cliPrint(_("错误: 无法读取 lua 文件: %s\n"), s_luaCode.c_str());
                fccForceExitNow(1);
            }
        }
        LOGD("[fcc] --lua 待执行(%s, %zu 字节), 应用启动后经 lua 插件运行\n",
                 s_luaIsFile ? "文件" : "代码串", s_luaCode.size());
    }

    // ---- 内建 CLI 子命令分发: convert / resize / rotate ----
    // 语法: fcc convert <in> <out> [--quality N]
    //       fcc resize <in> <out> <WxH|N%|Wx|xH>
    //       fcc rotate <in> <out> <deg> [--bg #RRGGBB]
    // 位置: 在插件子命令(lua等)之前 — 内建词优先。
    // 代理 fcc.exe 恒前置 --allow-multi, 子命令词未必在 argv[1]; 扫描全部
    // 参数取首个精确匹配词为子命令(base 索引), 直跑主程序时 base=1。
    int subBase = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "convert") || !strcmp(argv[i], "resize") ||
            !strcmp(argv[i], "rotate")) { subBase = i; break; }
    }
    if (subBase >= 0) {
        // 插件格式自动识别: 转换前加载配置+插件并等扫描完成 — 输入/输出格式
        // 由内置 ∪ 插件登记决定(PDF 等插件格式可作输入, encode_image 插件可作输出)
        {
            wchar_t exePathBufW[MAX_PATH];
            GetModuleFileNameW(nullptr, exePathBufW, MAX_PATH);
            fs::path exeDirPathW(exePathBufW);
            exeDirPathW = exeDirPathW.parent_path();
            settingsInit(pathToUtf8(exeDirPathW));
        }
        plugins().setCommandLine(argc, argv);
        plugins().load(g_config.mpvPluginEnabled);
        plugins().waitForScanDone(5000);
        int rc = runBuiltinSubcommand(argc, argv, subBase);
        fccForceExitNow(rc);
    }

    // ---- Plugin subcommand dispatch ----
    // e.g. "fcc lua script.lua" → lua plugin handles it
    // #3110: 透传插件命令退出码(原恒 exit 0, 插件侧失败对 CI/脚本不可见)
    int cmdRc = plugins().tryCommand(argc, argv);
    if (cmdRc >= 0) fccForceExitNow(cmdRc);

    // ---- argparse 命令行解析 ----
    argparse::ArgumentParser ap("fcc", "1.0", argparse::default_arguments::none);

    ap.add_argument("path").help("图片路径或目录").nargs('?').default_value(std::string{});

    ap.add_argument("--no-exit").flag().help("不自动退出");
    // 强制允许多开 — 单实例检查整体跳过(不杀已有实例)。
    //   调试/多实例测试场景: 代理透传本参数 → 主程序跳过killExistingInstance,
    //   新旧实例并存(端口须显式区分, --debug-server默认8620会撞端口)。
    ap.add_argument("--allow-multi").flag().help("强制允许多开(跳过单实例检查, 不杀已有实例)");
    ap.add_argument("--particle").flag().help("启动时自动打开粒子面板");
    ap.add_argument("--always-clothes")
        .flag()
        .help("严格全图布料: 排除视频/音乐/GIF; 布料未就绪禁止显示平面图");
    ap.add_argument("--aq-stress")
        .flag()
        .help("自适应画质压测: 阶段1(前20s)强制逐档降至无, 阶段2强制逐档升至高, 验证档位切换全链");
#ifdef _WIN32
    ap.add_argument("--desktop-wallpaper").flag().help("以 桌面背景模式启动（登录恢复）");
#endif

    // 格式转换模式
    ap.add_argument("--convert").help("格式转换目标路径（无 UI，扩展名决定格式）");
    ap.add_argument("--quality").help("JPEG/WebP 质量 (1-100)").scan<'i', int>().default_value(0);
    ap.add_argument("--debug").help("强制开启调试日志").default_value(false).implicit_value(true);
    ap.add_argument("--log")
        .help("开启日志输出（console+文件，同 --debug）")
        .default_value(false)
        .implicit_value(true);
    ap.add_argument("--exit-sec").help("N秒后自动退出（调试用）").scan<'i', int>().default_value(0);
    ap.add_argument("--foreground").flag().help("前台启动(激活窗口; 供更新完成重启/看门狗重启/分享自重启等用户主动语义的间接启动显式请求)");
    ap.add_argument("--test-crash")
        .flag()
        .help("崩溃演练: 3个触发点(工作线程/渲染帧/主循环)轮流强制崩溃");

    try {
        ap.parse_args(argc, argv);
    } catch (const std::exception& e) {
        cliPrint(_("错误: %s\n"), e.what());
        fccForceExitNow(1);
    }

    std::string pathArg = ap.get<std::string>("path");
    LOGI("[fcc] 版本: %s 构建类型: %s 调试信息: %s 编译时间: %s %s\n", FCC_VERSION_STR,
             FCC_BUILD_TYPE, FCC_DEBUG_INFO, FCC_BUILD_DATE, FCC_BUILD_TIME);

    LOGD("[fcc] 输入=%s 索引=%d 来源=%s\n", pathArg.c_str(), 0, pathArg.c_str());
    bool noExit = ap.get<bool>("--no-exit");
    g_noExit = noExit;
    // 强制多开标志(单实例检查前消费, 见下方单实例块)
    bool allowMultiCli = ap.get<bool>("--allow-multi");
    // (#17066) 代理实例标记: 窗口创建后置 fcc_cli_proxy 属性, killExistingInstance 据此跳过(不杀也不被杀)
    { extern bool g_cliProxyInstance; g_cliProxyInstance = allowMultiCli; }
    int exitSec = ap.get<int>("--exit-sec");
    g_debugExitSec = exitSec;  // 调试/自动测试模式: input_handler驻留门旁路(允许后台键盘注入)
    // (#2925) 启动前台激活策略解析(STARTUPINFO/--foreground, 见 platform_win32.h)
    fccResolveLaunchShowCmd(ap.get<bool>("--foreground"));
    crashrep::setTestCrashEnabled(ap.get<bool>("--test-crash"));
    bool openParticle = ap.get<bool>("--particle");
    bool alwaysClothesCli = ap.get<bool>("--always-clothes");
#ifdef _WIN32
    bool desktopWallpaperCli = ap.get<bool>("--desktop-wallpaper");
#else
    bool desktopWallpaperCli = false;
#endif
    // ---- #2410 分享程序: 安装版无参数启动且尾部含 share/ 挂载数据 →
    // 提取到 %TEMP% 并重定向启动媒体(图片/音乐+特效照常加载)。
    // 须在 aq::init/插件加载门卫之前(g_shareMode/g_shareMusic 就绪)。----
    if (pathArg.empty() && selfinst::g_installerMode) {
        std::string shareMedia = shareprog::startupDetect();
        if (!shareMedia.empty()) {
            pathArg = shareMedia;
            LOGI("[share] 分享程序启动, 媒体重定向: %s\n", pathArg.c_str());
        }
    }
    // 弱GPU自适应画质 — 安装程序模式自动档从"低"起步(安装默认值检测,#2344);
    // 分享程序模式有明确演示意图, 同普通版高档试探(弱机由aq自动降级)
    aq::init(ap.get<bool>("--aq-stress"), selfinst::g_installerMode && !selfinst::g_shareMode);

#ifdef _WIN32
    // (#2655) GUI 冷缓存启动 → 后台 gen 子进程全量 shader 预热 + 特效抑制门
    // (aq::warmPending, 图片+UI先出, 编完特效自动渐现) — 根治 Intel/iGPU 老驱动
    // 冷编译大 shader 数十秒/条期间主线程每帧上屏等待 GPU 队列的启动卡死。
    // CLI(含 gen/screenshot/installer 打包等)不预热: 它们自管编译或早退。
    if ((selfinst::g_installerMode || pathArg.empty()) &&
        !selfinst::hasCliLikeArgs(argc, argv))
        selfinst::startupShaderWarm();
#endif

    // ---- 配置已由 settingsInit 从 fcc.json 加载 ----

    // ---- 命令行转换模式：无 UI，直接转换后退出 ----
    if (ap.is_used("--convert")) {
        std::string dstPath = ap.get<std::string>("--convert");
        int quality = ap.get<int>("--quality");
        if (pathArg.empty()) {
            cliPrint(_("错误: --convert 需要指定源图片路径\n"));
            fccForceExitNow(1);
        }
        // CLI路径不经过GUI启动序列 — 硬件检测从未运行(hwEncodeAvail()=Unknown
        // → AVIF/WebM永远走软编)。转换前同步检测一次(耗时~2s, CLI无首显延迟约束)
        avifc::hwDetectRefresh();
        bool ok = convertImage(pathArg, dstPath, quality);
        fccForceExitNow(ok ? 0 : 1);
    }

    if (pathArg.empty()) {
        vacc::setEmbeddedStartup();
        LOGD("[fcc] 无参数启动，显示 res/fcc.jpg\n");
    }

    // ---- 付费体系启动接线（docs/pay.md §8 P2）：参数解析后、UI 前，明文侧仅触发 ----
    // 三副本仲裁/删除期折算/落账重算由密文内核（src/pay/*.cpp.enc）完成；
    // 早于全部窗口创建与渲染循环（此处之后才是 I18n/设置/UI 初始化）。
    pay::init();
    // P4：注册支付通道传输与取消钩子（alipay 当面付 / PayPal Orders；
    // 通道网络仅在 worker 线程执行，凭据/签名逻辑全在密文侧）。
    pay::channel::install();

    // ---- 启动计时 ----
    double tStart = platformGetTime();

    // ---- D3D11设备异步创建·最前置 (#2131 启动提速) ----
    // D3D11CreateDevice 是启动关键路径(驱动级200~800ms, 双峰由驱动状态决定),
    // 越早启动出图越早(实测前置110ms: 总计1020→~910ms)。与配置/I18n/CUDA env
    // 全无关(pickDisplayAdapter只读注册表GPU preference), 可在全部初始化前跑。
    // 线程先于cpuaff::apply创建 → 被其"钉全部现有线程"一并钉住, 与原行为一致。
    // 顺序保证: 粒子GL worker等d3dCreateDone事件后才取GPU锁(#9640 D3D先行),
    // 提前D3D只会更早放行GL; 此处到3535之间无进程退出路径(killExistingInstance
    // 只杀旧不退新), 无浪费设备工作。3535/4185调用幂等跳过。
    // --gen-shader-cache / --gen-gl-shader-cache 不需要 DX11 设备;
    // --screenshot 已在上方独立模式提前退出, 不经过此处。
    {
        bool skipDeviceEarly = false;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--gen-shader-cache") ||
                !strcmp(argv[i], "--gen-gl-shader-cache")) {
                skipDeviceEarly = true;
                break;
            }
        }
        if (!skipDeviceEarly) {
            // (#2345) 设备创建发起权已移交: 图片输入=warpboot阶段1线程(WARP建好
            // 后kick, 并发D3D创建互阻塞须串行); 无图/嵌入=3463/3780的Async兜底。
            // 此处禁止任何Sync等待(等待会把后台并行变回串行阻塞)。
        }
        // #2233 物理GPU链预热·最前置 — precompileShaders 纯D3DCompile(内容
        // 寻址磁盘缓存), 无设备/无shaderMgr依赖 → 与 D3D 设备创建(驱动级
        // 200~1400ms窗口)完全并行, 热缓存下~30ms完成; initGPU 经
        // mainThreadPost 投递, 由启动等待循环的泵(或主循环帧首泵)执行,
        // 届时设备必已就绪。出图等待物理从"必超时500ms"恢复到历史~30ms。
        if (!skipDeviceEarly) initSoftBodyRender();
    }

    // ---- 多语言 + 设置初始化（必须尽早执行，mpvPluginEnabled 等配置在此加载） ----
    I18n::instance().init();
    {
        wchar_t exePathBufW[MAX_PATH];
        GetModuleFileNameW(nullptr, exePathBufW, MAX_PATH);
        fs::path exeDirPathW(exePathBufW);
        exeDirPathW = exeDirPathW.parent_path();
        settingsInit(pathToUtf8(exeDirPathW));
    }
    // ---- CPU 选核：settingsInit 之后、worker 线程创建之前。
    // fcc.json display.cpu_affinity 或 --cpu-affinity（预扫已 setOverride，优先）。
    // 钉全部现有线程 + 守护线程接管新线程；worker 数按该集合收缩。----
    cpuaff::apply(g_config.cpuAffinity);
    // ---- CUDA 可见设备：settingsInit 之后、一切 CUDA 上下文创建之前
    // (mpv 装载的解码器探测/插件加载/特效初始化都在后面)。非空值导出为
    // CUDA_VISIBLE_DEVICES，把 fcc 进程内全部 CUDA 消费者(nvdec 硬解、DLSS 等)
    // 固定到指定卡 — 与计算服务(如 Strata 推理)共卡时避免 CUDA 上下文抢 SM。----
    {
        const std::string cvd =
            s_cudaDevicesOverride.empty() ? g_config.cudaVisibleDevices : s_cudaDevicesOverride;
        if (!cvd.empty()) {
            SetEnvironmentVariableA("CUDA_VISIBLE_DEVICES", cvd.c_str());
            LOGD("[CUDA设备] CUDA_VISIBLE_DEVICES=%s (%s)\n", cvd.c_str(),
                     s_cudaDevicesOverride.empty() ? "fcc.json display.cuda_visible_devices"
                                                   : "--cuda-visible-devices");
        }
    }
    // (#2283 C1) 无 NVIDIA CUDA 设备机器: SR 引擎(onnxruntime)默认锁 CUDA EP, 纯
    // Intel/AMD 上回退驱动路径实测随机崩溃(Intel UHD620 igc64.dll shader 编译器
    // 0xC0000005)+内存/VA 天量暴涨 → 启动强制禁 SR, 插件加载前生效(非功能倒退:
    // 该类机器 SR 默认锁 RTX2080Ti 本就无法用 CUDA)。
    if (!dx11HasNvidiaAdapter() && g_config.srEnabled) {
        g_config.srEnabled = false;
        LOGW("[启动] 无NVIDIA设备: 强制禁SR(防onnxruntime在非NVIDIA驱动上回退崩溃)\n");
    }
    // ---- audio域预热(主线程; #2077): XAudio2 首次创建所在线程决定 COM MTA
    // 生命周期 — 若惰性到 RPC/HTTP 线程创建, 该连接线程退出时隐式
    // CoUninitialize 拆 MTA → XAudio2 内部线程随后崩溃(0xC0000005
    // xaudio2_9.dll, 实测 audio.pos 后数秒必崩)。主线程启动即预热并永驻。
    // (#2233 A/B实测: XAudio2Create的audiodg握手无论窗口前kick还是
    //  ShowWindow后kick都会拖慢DWM窗口显示~900ms — 必须同步等它在窗口
    //  创建前完整结束, 26ms成本换窗口速度。)
    fccaudio::ensure();
    // (#3443) 特效级别固定为高 — aq::init 已强制高档, 不再从持久化 fxQuality
    // 应用(任何逻辑不得再更改特效级别)。动态模式(dyn_mode)接管原设置位。
    // (#16890) init: 启动即静态/节能档时立即运行时强制vsync(不持久化)。
    dynmode::init();
    LOGD("[自适应画质] 特效级别固定=高 (动态模式=%d)\n", g_config.dynamicMode);

    // 统一日志: 配置要求始终记录 → 直接开启(%TEMP%\fcc_log.txt)
    if (g_config.debugLogAlways && !logDebugEnabled()) setDebugEnabled(true);

    // ---- #11852(风主令): 安装程序启动直接进入安装向导(用户协议页) ----
    // 不停留在 fcc.jpg 主界面等待点击右下角"安装"入口; 分享程序模式
    // (#2410, 有明确演示意图)与带参启动(用户已指定打开内容)不自动弹。
    // (位于统一日志开启后 — installerAutoOpenWizard 的运行日志可落盘)
    if (selfinst::g_installerMode && !selfinst::g_shareMode && pathArg.empty())
        selfinst::installerAutoOpenWizard();

    // ---- (#12413 风主令) 活跃遥测: 正常播放器模式启动上报 active 事件 ----
    // 排除: 安装器模式(install/install_ok 由 installThread 埋点)、分享程序
    // (演示程序非安装存量)、VM/Wine(测试机污染统计)。detach 线程执行——
    // 注册表检查+网络超时全程离开主线程, 严禁拖慢主界面体验(风主令)。
    if (!selfinst::g_installerMode && !selfinst::g_shareMode &&
        !dx11IsBasicRenderDriver() && !fccRunningUnderWine()) {
        std::string langCode = I18n::instance().currentLanguageCode();
        pay::site::telemetryActiveAsync(FCC_VERSION_STR, langCode.c_str());
        // ---- (#13745 风主令) 愿望星/愿望树独立同步: 启动即拉取合并汇总（订单/分享/
        // uid/星数+树增量），与 GitHub 版本检查互不依赖——两个流程独立跑通。
        // detach 线程执行，不拖慢启动。
        pay::site::fetchSummaryAsync();
    }
    // ---- 加载插件 DLL（#2269 提前: 原在 DX11后端+shader预热后(~0.42s),
    // mpv函数表 ~0.5s 才就绪, 音乐封面先行管线被插件加载串行拖住 →
    // 出图慢。settingsInit 后立即启动异步扫描线程, DLL加载(含40MB
    // libmpv-2.dll)与窗口/DX11/shader初始化完全并行; shaderMgr::init()
    // 幂等(首次getSource/setLuaInject自动触发,线程安全), lua插件加载期
    // 的LUA_INJECT无需DX11 — 函数表可最早发布。(#2260-R2)安装程序模式
    // 跳过插件(预览纯内置特效, 零lua注入, 消灭inject-only重建风暴) ----
    double tPluginStart = platformGetTime();
    bootMark("插件段起点(load之前)");  // (#2345) 打点
    // #2410: 分享内容为音乐(g_shareMusic)时需 mpv 插件播放 — 正常加载
    if (selfinst::g_installerMode && !selfinst::g_shareMusic) {
        LOGD("[fcc] 安装程序模式: 跳过插件加载(预览纯内置特效, 零lua注入)\n");
    } else {
        plugins().setCommandLine(argc, argv);
        // #2410 音乐分享: %TEMP%\fcc_self\plugins(安装版插件提取目录)内
        // libmpv-2.dll.new 占位换名(下载时被占场景; 须在插件 DLL 加载前)
        if (selfinst::g_shareMusic) {
            wchar_t wt[MAX_PATH];
            DWORD tn = GetTempPathW(MAX_PATH, wt);
            if (tn > 0 && tn < MAX_PATH) {
                std::string dirUtf8 =
                    fcc::pathToUtf8(std::filesystem::path(wt) / L"fcc_self" / L"plugins");
                if (int nSw = mpvfetch::applyPendingSwaps(dirUtf8))
                    LOGI("[share] applied %d pending swap(s) in fcc_self\\plugins\n", nSw);
            }
        }
        // 运行中重下载的 dll 占位换名(插件加载前 dll 未被占用, 此刻必成功);
        // libmpv 一键下载与插件市场下载的 *.dll.new 共用本机制
        if (int nSw = mpvfetch::applyPendingSwaps(mpvfetch::exePluginsDirUtf8()))
            LOGI("[mpv_fetch] applied %d pending *.dll.new swap(s)\n", nSw);
        // 清理「扩展」页删除被加载插件时的 *.dll.deleted 改名占位
        if (int nDl = mpvfetch::cleanDeletedPlugins(mpvfetch::exePluginsDirUtf8()))
            LOGD("[mpv_fetch] cleaned %d *.dll.deleted placeholder(s)\n", nDl);
        // 清理被占用扩展删除时的 extensions/*.deleted 占位目录
        if (int nEd = mpvfetch::cleanDeletedExtensions())
            LOGD("[mpv_fetch] cleaned %d *.deleted extension dir(s)\n", nEd);
        plugins().load(g_config.mpvPluginEnabled);
        bootMark("plugins.load已返回(应为µs级异步)");  // (#2345)
    }

    // ---- P5 自动更新接线：settingsInit 之后（读 update 配置与 last_check）、
    // 窗口创建之前；worker 事件驱动（用户打开文件异步检查/关于页手动按钮 +
    // 更新失败定时重试 #3550），全部网络在 worker 线程，失败静默。
    // uiProcess：壁纸工作进程等后台形态=false（不消费安装结果标记、退出时
    // 不触发静默安装，交由 UI 主进程）。----
    upd::init(!desktopWallpaperCli);

    // ---- P6 崩溃报告接线（docs/pay.md §4.6）：崩溃标记检测（有则 Toast +
    // 定位关于页反馈区块）/ MAP 符号化 / Env 注册 / 加星检测 worker（+5min 首检
    // 此后每 24h，有 token 才做）/ FCC_CRASH_TEST 与 FCC_CRASH_MOCK_ISSUE 演练钩子。
    // 全部网络在 worker 线程，无网/无 token 全静默。----
    crashrep::startup();
    bootMark("upd::init+crashrep::startup完成");  // (#2345) 打点

#ifdef _WIN32
    // ---- 单实例强制（在 settingsInit 之后） ----
    // 须在配置加载后：读取"允许多开"(interaction.allow_multi_instance)决定
    // 是否跳过；须在 debug-server 启动/截屏热键注册之前：替换旧实例后
    // 端口/全局热键才能注册成功。
    // (#3509) 音乐模式不共享单实例判定：音乐启动跳过通用互杀，仅由
    // killMusicInstances(窗口创建后)终止其他音乐实例，与非音乐实例并存；
    // 非音乐启动的 killExistingInstance 亦跳过 fcc_music_mode 实例。
    // 未勾选"允许多开"=严格单实例：保留新的关闭老的 — 连驻留实例一并替换
    // (killResident=true)；壁纸模式/截屏/插件忙碌实例仍受保护不受影响。
    // 勾选"允许多开"：本实例以驻留(速退关)模式启动 → 不杀已有实例（多开）；
    // 本实例速退启动 → 仅替换旧速退实例（速退模式只允许单实例）。
    // 驻留判定与下方 applyResidentMode 启动逻辑一致：无参数启动(embeddedDisplay)
    // 固定驻留、否则由 defaultResidentMode 决定（音乐恒驻留已单独分支）。
    if (diagMode) {
        LOGD("[fcc] 诊断模式(--debug/--log/--host/--lua): 跳过单实例检查\n");
    } else if (allowMultiCli) {
        // --allow-multi 强制多开 — fcc_cli代理恒附加本参数,
        //   调试/多实例场景并存(不杀已有实例, 端口须显式区分防8620撞车)
        LOGD("[fcc] --allow-multi: 强制跳过单实例检查(多开并存)\n");
    } else if (ImageList::isMusicFile(utf8ToPath(pathArg))) {
        // (#3509) 音乐模式：跳过通用单实例互杀，仅与其他音乐实例互杀
        LOGD("[fcc] 音乐模式: 跳过通用单实例检查(仅与音乐实例互杀)\n");
    } else {
        bool startupResident = vacc::embeddedDisplay() ||
                               !g_config.defaultResidentMode;
        if (g_config.allowMultiInstance && startupResident) {
            LOGD("[fcc] 允许多开: 跳过单实例检查(驻留模式启动)\n");
        } else {
            killExistingInstance(!g_config.allowMultiInstance);
        }
    }
#endif

    // ---- --debug-server [port] HTTP 远程调试服务 ----
    // Env 单例在首次访问时注册 config.*(依赖 settingsInit 已加载 fcc.json)。
    fcc::mainThreadInit();  // 标记主线程id(须先于debug-server收rpc请求)
    // 引擎自举(refine-plan P0): ClassDB内建注册 + emit观察者(env桥/事件队列)
    // + 世界树root桥注册。在debug-server启动前——/env 即可见 node.* 字段。
    engine::engineBootstrap();
    if (s_dbgSrvPort > 0) {
        // --host 显式指定 → 绑定全部接口(跨机); 默认仅回环 127.0.0.1
        if (!s_hostAddr.empty()) debugServerSetBindAll(true);
        Env::instance().debugServerPort = s_dbgSrvPort;
        int got = debugServerStart(s_dbgSrvPort);
        bootMark("debug-server accept线程已kick");  // (#2345) 上屏路径归因
        if (got > 0) {
            Env::instance().debugServerPort = got;
            cliPrint("[fcc] debug-server: http://127.0.0.1:%d "
                     "(/health /env /lua /rpc)\n",
                     got);
        } else {
            cliPrint(_("错误: debug-server 启动失败(端口 %d 可能被占用)\n"), s_dbgSrvPort);
        }
    }

#ifdef _WIN32
    // ---- 截屏全局热键注册（配置已加载） ----
    registerScreenshotHotkeyFromConfig();
    bootMark("截屏热键注册完成");  // (#2345) 打点
#endif

#ifdef _WIN32
    // 登录恢复：注入桌面背景媒体路径（须在目录扫描之前）
    if (desktopWallpaperPrepareStartup(desktopWallpaperCli, pathArg)) {
        LOGI("[fcc] 桌面背景模式启动\n");
    }
#endif

    bool inputIsMusic = false;
    startupImageList(pathArg, alwaysClothesCli, inputIsMusic);

    // ---- (#3044) 打开的图片文件为0字节(如"新建..."未保存产物/外部空文件)
    // → 直接进入编辑模式(ensureEditorInitialized 新建 1920x1080 白画布);
    // 视频/音乐(即使0字节)非图片编辑对象, 不拦截 ----
    if (!vacc::embeddedDisplay() && !vacc::images().empty()) {
        std::string src0 = vacc::images().source(vacc::images().currentIndex());
        std::error_code szEc;
        if (!src0.empty() && fs::is_regular_file(utf8ToPath(src0), szEc) && !szEc &&
            fs::file_size(utf8ToPath(src0), szEc) == 0 && !szEc &&
            !ImageList::isVideoFile(utf8ToPath(src0)) &&
            !ImageList::isMusicFile(utf8ToPath(src0))) {
            g_pendingEnterEditor = true;
            g_pendingEditorPath = src0;
            wake::notify();   // 序14/16(#3116): pending须醒着消费(#2678)
            LOGD("[fcc] 0字节图片文件, 进入编辑模式: %s\n", src0.c_str());
        }
    }

    // ---- (#12500 风主令) 用户打开文件 → 异步触发更新检查 ----
    // 仅真实用户文件打开（双击关联/打开对话框新实例/带参启动；无参数启动的
    // 内嵌图 embeddedDisplay 不算）；后台进程（--desktop-wallpaper 登录自启
    // 壁纸工作进程等）不触发；--gen-thumb 等更早退出永不至此。worker 线程
    // 异步执行 + 24h 节流（一天最多一次，链接等失败不重试），不阻塞首帧。
    if (!vacc::embeddedDisplay() && !desktopWallpaperCli && !vacc::images().empty())
        upd::notifyUserFileOpen();


    // #3114 拆分回填: 原局部变量经结构体传回 mainImpl(纯数据传递)
    st.pathArg = pathArg;
    st.exitSec = exitSec;
    st.openParticle = openParticle;
    st.tStart = tStart;
    st.tPluginStart = tPluginStart;
    st.inputIsMusic = inputIsMusic;
}
