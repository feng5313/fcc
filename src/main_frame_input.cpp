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
// (#3114) frameInputStep: 原 mainImpl Win32 消息泵+输入核心 段(纯搬运, 行为零变更).
// 原行 3500..3584; static 局部随函数内化(每帧调用=原循环语义); t*/引用传出.
// curTimeOut = 段内 curTime 透传(pre 段/渲染链消费, 保持原取值时刻).
// ============================================================================
// (#16858) 鼠标交互帧标记: 本帧消息泵见到鼠标消息(hover/点击/滚轮)。
// 帧级布尔(非时间窗): 慢帧(600-1000ms)下帧末 gate 判定时相对时间窗
// 必已过期, 帧级"本帧泵见过"才是可靠信号。frameInputStep 帧首重置,
// 泵内置位, frameRenderGateStep 消费(交互帧冻结重渲染段, UI 照常刷新)。
static bool s_frameSawMouse = false;
bool inputFrameSawMouse() { return s_frameSawMouse; }

void frameInputStep(double& tPump, double& tHit, double& tInput, double& tCursor,
                    double& curTimeOut) {
        // Win32 消息泵
        double _tPumpStart = platformGetTime();
        s_frameSawMouse = false;   // (#16858) 新帧重置, 泵内见鼠标消息置位
        processRawInput();
        MSG msg;
        // (#3423/#3452) hung自踢: IsHungAppWindow按"线程取走消息"计时, 队列空时
        // PeekMessage空转不刷新计时器, 播放期无输入5s后窗口被判Not Responding→
        // ghost接管输入(鼠标转圈/点击丢失/右键菜单不弹/面板唤起死)。空闲>2s投
        // WM_NULL自踢(2s<5s阈值, 无输入语义, 每2s一条零成本)保持hung恒0。
        static double s_lastMsgTaken = 0;
        bool gotAny = false;
        // 泵慢时输出本泵处理的消息序列(定位DWM同步阻塞消息)
        static bool s_msgDiagOn = false;
        static unsigned s_msgDiagList[64];
        static int s_msgDiagN = 0;
        while (PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            gotAny = true;
            // (#16858) 鼠标活动记录: 帧级布尔供 frameRenderGateStep 判
            // 交互活跃帧(WARP 软渲染帧率低时 hover/点击期间冻结重渲染
            // 段, UI 照常刷新)。
            if (msg.message >= WM_MOUSEFIRST && msg.message <= WM_MOUSELAST)
                s_frameSawMouse = true;
            if (s_msgDiagN < 64) s_msgDiagList[s_msgDiagN++] = msg.message;
            // RegisterHotKey(nullptr,...) 投递的 WM_HOTKEY 消息 hwnd 为 NULL，
            // DispatchMessageW 不会将其路由到窗口过程。
            // 必须在消息泵中直接拦截处理。
            if (msg.message == WM_HOTKEY) {
                handleScreenshotHotkey(msg.wParam, msg.lParam);
                continue;
            }
            // (#2560) WARP先行图持有期(接管前) — 主循环泵也须把鼠标/键盘喂给
            // warpboot轻量交互: #2345该设施只挂在dx11WaitDevice泵上, 设备就绪后
            // 那个泵就退出了, 而先行图此时仍在屏上(xin实测先行~0.5s上屏, 主循环
            // 起来时无接管), 期间拖动/滚轮/按键全丢=风主反馈"完全无效"。
            // 返回true=已消费不再dispatch(防ImGui/键位二次处理跳变)。
            if (warpboot::holdsPresentation() && warpboot::pumpMessage(&msg))
                continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) {
                dbgPrint("[窗口] 收到WM_QUIT → 强制退出\n");
                fccForceExitNow(0, 200);
            }
        }
        tPump = platformGetTime() - _tPumpStart;
        // (#3423/#3452) hung自踢(声明注释见上): 本泵取到消息→刷新计时器; 队列空
        // (gotAny=false)且空闲>2s→投WM_NULL刷新IsHungAppWindow计时器防ghost接管。
        double nowPump = _tPumpStart + tPump;
        if (gotAny) {
            s_lastMsgTaken = nowPump;
        } else if (g_hwnd && nowPump - s_lastMsgTaken > 2.0) {
            PostMessageW(g_hwnd, WM_NULL, 0, 0);
        }
        if (tPump > 0.5) {
            dbgPrint("[帧时序诊断] 消息泵%.0fms 处理%d条: ", tPump * 1000.0, s_msgDiagN);
            for (int i = 0; i < s_msgDiagN && i < 24; i++)
                dbgPrint("%s0x%X", i ? "," : "", s_msgDiagList[i]);
            dbgPrint("\n");
        }
        s_msgDiagN = 0;
        (void)s_msgDiagOn;
        // 此处退出由 g_fccPreExitHook 统一排水(fccForceExitNow内)
        // (#2573自锁根修) 安装向导勾选了清理→先关D3D设备再清(设备在世时
        // 驱动持有本映像名DXCache条目, 直接删必失败); 非向导场景秒回
        if (vacc::shouldExit()) {
            selfinst::flushGpuCacheCleanOnExit();
            fccForceExitNow(0, 200);
        }

        double curTime = platformGetTime();

        // (#3049) 统一事件系统帧驱动: 电平对账(消息丢失兜底, 单向补抬起沿) →
        // frameBegin(待处理边沿转入本帧快照 + 点击/双击/长按/拖动/键敲击等手势
        // 判定 + 订阅分发)。之后整帧内 inputcore:: 查询恒一致。
        inputcore::reconcileMouseLevels(curTime);
        inputcore::frameBegin(curTime);

        // WM_POINTER手势帧驱动: 延迟按钮释放(tap点击边沿)/长按计时
        ptrinput::frameTick(curTime);

        // (#2703统一采样) 统一鼠标采样/平滑 — 固定频率(mouseFps,默认90Hz,
        // 每步直接GetCursorPos=真采样率)帧率无关推进。必须在 processWin32Input
        // (trackCursor) 之前: trackCursor 消费统一采样点(不再独立GetCursorPos),
        // 拖动offset/区域判定/水波轨迹/粒子交互/lastMouseX 全部同源同时刻。
        // (#3049) 光标真值由 mousesample 每个固定步喂入 input_core(同频同源),
        // 此处不再 pollCursor 重复采样。
        mousesample::update(curTime);

        // 更新窗口交互区域(在processWin32Input之前,确保WindowFromPoint使用当前区域)
        double _tHitStart = platformGetTime();
        updateWindowHitRegion();
        tHit = platformGetTime() - _tHitStart;

        Win32InputBreakdown inputBreak;
        processWin32Input(curTime, &inputBreak);
        tInput = inputBreak.kbMouseSec;
        tCursor = inputBreak.cursorSec;
        // Esc/菜单退出：绝不能再跑本帧物理/视频/Present（可卡数秒）
        // 此处退出由 g_fccPreExitHook 统一排水(fccForceExitNow内)
        // (#2573自锁根修) 安装向导勾选了清理→先关D3D设备再清(设备在世时
        // 驱动持有本映像名DXCache条目, 直接删必失败); 非向导场景秒回
        if (vacc::shouldExit()) {
            selfinst::flushGpuCacheCleanOnExit();
            fccForceExitNow(0, 200);
        }

    // (#3114) curTime 透传: 原 mainImpl 局部(pre 段/渲染链消费), 取值时刻不变
    curTimeOut = curTime;
}
