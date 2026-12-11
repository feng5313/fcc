// ============================================================================
// fcc — 主循环媒体加载/动画tick/FBX查看器段 拆分 (#3313 refine3项19第6弹, 纯搬运)
// 原 mainImpl 3469..4092(try块内媒体段), 行为零变更;
// include 块与 main_frame_pre.cpp 同源(main_dx11.cpp 原全量包含集).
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
#include "dx11_texture_api.h"  // dx11Create/Destroy/UpdateTexture(媒体纹理重传)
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
// (#3313) frameMediaPendingStep: 原 mainImpl 媒体pending段(纯搬运, 行为零变更).
// 原行 3469..3698: 挂起图像加载(超时同步兜底/死小图跳过)+渐进式/分块上传泵
// +GIF/WebP pending检查; goto pendingImageDone 为函数内局部标签(原样保留);
// s_deadImgHop 等 static 随函数内化; curTime 透传, tPending 引用传出.
// ============================================================================
void frameMediaPendingStep(double curTime, double& tPending) {
            // 挂起的异步图像加载
            // showImage 中 loadTextureSync 失败时设置了 pendingImagePath，
            // 此时 currentIndex/overlay 已经切换，只有 textureId/尺寸是旧的。
            // pending handler 直接更新纹理+尺寸，不重调 showImage（会命中 early-return）。
            if (!vacc::pendingImage().path.empty()) {
                double _tPendingStart = platformGetTime();
                // quickDecode失败不写g_pixelCache(损坏文件/解码失败)时
                // loadTexture永远miss→pendingImagePath永挂→画面冻结旧图("再切一次
                // 才显示"). 超时2s后同步解码兜底: 成功→显示; 失败→标记loadFailed
                // (跳过后续预读)并清pending, 不再永久占住切图管线
                // (#2351) 分块上传在飞=正常等待(不触发同步兜底, 防止误判失败)
                if (curTime - vacc::pendingImage().startTime > 2.0 &&
                    (!quickDecodeInFlight(vacc::pendingImage().path) ||
                     quickDecodeStale(vacc::pendingImage().path, 8.0)) &&
                    (!chunkedUploadInFlight(vacc::pendingImage().path) ||
                     uploadJobStalled(vacc::pendingImage().path, 3.0))) {
                    LOGW("[异步] 挂起加载超时2s, 同步兜底解码: %s\n",
                             vacc::pendingImage().path.c_str());
                    // #2567: 兜底解码与上传路径同口径 — (#2678实测xin再收紧)
                    // uploadCapDim(4096)口径7008x4672 WIC解码实测1.66s主线程
                    // 巨慢帧(编辑器退出重载ui=1660ms铁证) → 兜底改用
                    // displayQuickDim()(屏幕短边×0.8≈1728, DCT 1/4档~300ms)
                    // 先行出图, 清晰度由缓存命中/hi-res升级补齐。
                    // embedded:/decodeFileQuick不支持, 保持全尺寸口径
                    bool _embFallback = vacc::pendingImage().path.rfind(
                                            "embedded:/", 0) == 0;
                    TexCacheEntry tex2 = loadTextureSync(
                        vacc::pendingImage().path,
                        _embFallback ? 0 : displayQuickDim());
                    if (tex2.id ||
                        chunkedUploadInFlight(vacc::pendingImage().path)) {
                        // 兜底成功: 像素已入缓存; 大图(>4MB)分块上传在飞时
                        // tex2.id=0, 由下帧 loadTexture 续传完成, 不算失败
                    } else {
                        LOGW("[异步] 兜底解码也失败, 标记loadFailed: %s\n",
                                 vacc::pendingImage().path.c_str());
                        vacc::images().entry(vacc::images().currentIndex()).loadFailed = true;
                        vacc::clearPendingImage();
                        // 保留旧纹理显示(画面不闪黑), 状态已标记失败
                        tPending = platformGetTime() - _tPendingStart;
                        goto pendingImageDone;
                    }
                }
                double _tLoadStart = platformGetTime();
                TexCacheEntry tex = loadTexture(vacc::pendingImage().path);
                // 内嵌图片：缓存 miss 时从内存同步解码（后备保障）
                if (!tex.id && vacc::pendingImage().path.size() >= 10 &&
                    vacc::pendingImage().path.substr(0, 10) == "embedded:/") {
                    tex = loadTextureSync(vacc::pendingImage().path, 0);
                }
                double _tLoadEnd = platformGetTime();
                if (tex.id) {
                    int idx = vacc::images().currentIndex();
                    vacc::clearPendingImage();
                    vacc::setMedia(false, false, false);
                    vacc::setSource(vacc::images().source(idx));
                    vacc::images().setDimensions(idx, tex.origW, tex.origH);
                    vacc::calcBaseSize(tex.origW, tex.origH);
                    // (#2345) WARP先行期用户拖动/缩放/旋转注入 — 本帧渲染即含用户
                    // 几何, 与屏幕WARP最终视觉一致(NV接管root切换零跳变); 幂等仅首次
                    {
                        float ox = 0, oy = 0, sc = 1, rot = 0;
                        if (warpboot::consumeInteraction(&ox, &oy, &sc, &rot)) {
                            vacc::nudgeOffset(ox, oy);
                            vacc::setScale(vacc::scale() * sc);
                            if (fabsf(rot) > 1e-4f) {
                                vacc::rotateImm(rot);  // 立即到位无动画
                            }
                            vacc::markNeedsUpdate();  // MVP/几何缓存失效
                            LOGD("[warpboot] 交互注入viewer: offset(%.0f,%.0f) "
                                     "scale×%.2f rot=%.0f°\n",
                                     ox, oy, sc, rot);
                        }
                    }
                    vacc::setDimsLoaded(true);
                    // 静态纹理接管 — 旧动画独占纹理销毁(防泄漏/防旧帧残留),
                    // 新纹理归 textureCache 所有, anim-owned 标志清除
                    if (vacc::textureId() && vacc::animOwned()) {
                        destroyAnimOwnedTexture((unsigned int)(intptr_t)vacc::textureId());
                    }
                    vacc::setTexture((ImTextureID)(intptr_t)tex.id, false);
                    vacc::setTexDims(tex.w, tex.h, tex.downsampled);
                    // 死小图检测 — 合法解码但≤8x8(如1x1占位webp层的fcp),
                    // 全屏显示≈不可见 = 用户看到的"切换不显示, 再切才显示".
                    // 标记loadFailed(nextIndex跳过)+沿导航方向自动前进;
                    // 3秒窗口内最多连锁3次(防病态目录连续死小图导致失控)
                    if (tex.origW > 0 && tex.origH > 0 && tex.origW <= 8 && tex.origH <= 8) {
                        static int s_deadImgHop = 0;
                        static double s_deadHopLastT = -100.0;
                        if (vacc::now() - s_deadHopLastT > 3.0) s_deadImgHop = 0;
                        s_deadHopLastT = vacc::now();
                        vacc::images().entry(idx).loadFailed = true;
                        LOGW("[异步] 死小图(%dx%d)标记loadFailed: %s\n", tex.origW, tex.origH,
                                 vacc::currentSource().c_str());
                        if (s_deadImgHop < 3) {
                            s_deadImgHop++;
                            extern void showImageSkipSmall(int direction);
                            extern int imageOpsLastNavDir();
                            int dir = imageOpsLastNavDir();
                            LOGI("[异步] 死小图自动前进(dir=%d, hop=%d)\n", dir, s_deadImgHop);
                            showImageSkipSmall(dir);
                            tPending = platformGetTime() - _tPendingStart;
                            goto pendingImageDone;
                        }
                    }
                    // 异步 quick 出图完成: 记录时刻, 让 pollHiResUpgrade 判断是否紧随 quick
                    markQuickShowTime(vacc::now());
                    // fcp静态图有音频元数据 → 自动播放(异步解码完成路径)
                    imageOpsTryAutoPlayFcpAudio(vacc::currentSource());
                    // 如果当前是降采样过的屏幕缩略图, 后台排队全分辨率升级
                    if (tex.downsampled && (tex.origW > tex.w || tex.origH > tex.h)) {
                        enqueueHiResUpgrade(vacc::currentSource());
                    }
                    // displayMode 尺寸调整（与 showImage 中 skipVideoInit 后的逻辑一致）
                    if (vacc::displayMode() == 1) {
                        float fbw, fbh;
                        vacc::computeFullscreenSize(fbw, fbh);
                        if (fbw > 0) {
                            vacc::setBaseSize(fbw, fbh);
                        }
                        vacc::setScaleBoth(1.0f);
                    } else if (vacc::displayMode() == 2) {
                        float ow, oh;
                        vacc::computeOriginalSize(ow, oh);
                        if (ow > 0) {
                            vacc::setBaseSize(ow, oh);
                        }
                        vacc::setScaleBoth(1.0f);
                    }
                    vacc::syncAnimTargets();
                    vacc::markNeedsUpdate();
                    vacc::showInfoBar();
                    LOGI("[异步] 挂起加载完成: %s %dx%d (loadTexture+upload %.1fms)\n",
                             vacc::currentSource().c_str(), tex.w, tex.h,
                             (_tLoadEnd - _tLoadStart) * 1000.0);
                }
                tPending = platformGetTime() - _tPendingStart;
            }
        pendingImageDone:;

            // 渐进式加载：检查后台全分辨率解码是否完成，完成则替换当前纹理
            // （不会触发布料物理 rebuild，已通过 suppressTextureRebuildFrames 抑制）
            {
                double _tHiResStart = platformGetTime();
                // (#2351 图片交互优先) 拖动/缩放/旋转期间闭闸：Intel 驱动队列归渲染
                // 独占，worker 的大纹理 DMA 排到松手后进行；消费/收养始终 µs 级每帧执行。
                setUploadWorkerGate(vacc::isDragging() || vacc::zoomAnimating() ||
                                    vacc::rotAnimating());
                pollChunkedTextureUploads();
                pollHiResUpgrade();
                tPending += platformGetTime() - _tHiResStart;
            }

            // GIF 异步加载完成检查
            if (vacc::pendingGif().load && !vacc::gifDriver().isLoading()) {
                vacc::pendingGif().load = false;
                // 迟到结果防御 — 加载期间已切到别的文件，丢弃
                if (vacc::pendingGif().path != vacc::currentSource()) {
                    LOGD("[显示图片] GIF 迟到结果丢弃: pending=%s cur=%s\n",
                             vacc::pendingGif().path.c_str(), vacc::currentSource().c_str());
                    vacc::pendingGif().path.clear();
                } else if (vacc::gifDriver().isLoaded()) {
                    const uint8_t* rgba = vacc::gifDriver().getFrameRGBA();
                    int gifW = vacc::gifDriver().getWidth();
                    int gifH = vacc::gifDriver().getHeight();
                    if (rgba && gifW > 0 && gifH > 0) {
                        // 只销毁动画独占纹理；绝不碰 textureCache/视频流式纹理
                        if (vacc::textureId() && vacc::animOwned()) {
                            dx11DestroyTexture((unsigned int)(intptr_t)vacc::textureId());
                        }
                        unsigned int tex = dx11CreateTexture(rgba, gifW, gifH);
                        int idx = vacc::images().currentIndex();
                        vacc::setTexture((ImTextureID)(intptr_t)tex, true);
                        vacc::setTexDims(gifW, gifH, false);
                        vacc::images().setDimensions(idx, gifW, gifH);
                        vacc::calcBaseSize(gifW, gifH);
                        vacc::setDimsLoaded(true);
                        vacc::setGifFrameDirty(false);
                        vacc::markNeedsUpdate();
                        LOGI("[显示图片] GIF 异步加载完成: %dx%d %s\n", gifW, gifH,
                                 vacc::gifDriver().isAnimated() ? "(动画)" : "(静态)");
                    }
                } else {
                    LOGW("[显示图片] GIF 异步加载失败\n");
                    vacc::images().entry(vacc::images().currentIndex()).loadFailed = true;
                }
            }

            // WebP 异步加载完成检查
            if (vacc::pendingWebp().load && !vacc::webpDriver().isLoading()) {
                vacc::pendingWebp().load = false;
                // 迟到结果防御 — 加载期间已切到别的文件，丢弃
                if (vacc::pendingWebp().path != vacc::currentSource()) {
                    LOGD("[显示图片] WebP 迟到结果丢弃: pending=%s cur=%s\n",
                             vacc::pendingWebp().path.c_str(), vacc::currentSource().c_str());
                    vacc::pendingWebp().path.clear();
                } else if (vacc::webpDriver().isLoaded() && vacc::webpDriver().isAnimated()) {
                    // 动画 WebP — 创建纹理开始播放
                    const uint8_t* rgba = vacc::webpDriver().getFrameRGBA();
                    int wpW = vacc::webpDriver().getWidth();
                    int wpH = vacc::webpDriver().getHeight();
                    if (rgba && wpW > 0 && wpH > 0) {
                        // 只销毁动画独占纹理
                        if (vacc::textureId() && vacc::animOwned()) {
                            dx11DestroyTexture((unsigned int)(intptr_t)vacc::textureId());
                        }
                        unsigned int tex = dx11CreateTexture(rgba, wpW, wpH);
                        int idx = vacc::images().currentIndex();
                        vacc::setTexture((ImTextureID)(intptr_t)tex, true);
                        vacc::setTexDims(wpW, wpH, false);
                        vacc::images().setDimensions(idx, wpW, wpH);
                        vacc::calcBaseSize(wpW, wpH);
                        vacc::setDimsLoaded(true);
                        vacc::setWebpFrameDirty(false);
                        vacc::markNeedsUpdate();
                        LOGI("[显示图片] Animated WebP 异步加载完成: %dx%d\n", wpW, wpH);
                    }
                } else {
                    // 非动画 WebP — 理论上不会走到这里（showImage 已用 isAnimatedFile 预判），
                    // 防御性处理：卸载播放器，走静态图片加载
                    std::string savedSrc = vacc::pendingWebp().path;
                    vacc::webpDriver().unload();
                    vacc::pendingWebp().path.clear();
                    // 标记为普通图片，走静态路径
                    vacc::setPendingImage(savedSrc, vacc::now());
                    // texture_cache.h 已声明; 本图=用户指向目标 → 交互优先解码
                    enqueueQuickDecode(savedSrc, 2048, true);
                    LOGD("[显示图片] WebP 非动画回退: 走静态路径 %s\n", savedSrc.c_str());
                }
            }
}

// ============================================================================
// (#3313) frameAnimTickStep: 原 mainImpl 动画tick段(纯搬运, 行为零变更).
// 原行 3700..3978: GIF/SVG/WebP/Cursor/FCP/WebM 动画帧更新与pending消费;
// s_lastGifFrame 等 static 随函数内化; curTime 透传.
// ============================================================================
void frameAnimTickStep(double curTime) {
            // GIF 动画帧更新：基于 dt 推进动画，帧变化时重新上传纹理
            // 必须确保 textureId 是本播放器的独占纹理 — 视频接管后
            // textureId 指向 renderVideoFrame 的流式纹理，此处 dx11UpdateTexture
            // 尺寸不匹配会走重建路径偷换视频纹理 → 串帧/闪烁
            // 帧序跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
            if (vacc::gifDriver().isLoaded() && vacc::gifDriver().isAnimated() &&
                vacc::animOwned() && vacc::textureId()) {
                static int s_lastGifFrame = -1;
                bool frameChanged = false;
                double dt = curTime - vacc::now();
                if (dt > 0 && dt < 1.0) {
                    if (vacc::gifDriver().update(dt)) frameChanged = true;
                }
                if (vacc::gifDriver().currentFrame() != s_lastGifFrame) {
                    s_lastGifFrame = vacc::gifDriver().currentFrame();
                    frameChanged = true;
                }
                if (frameChanged) {
                    // 帧已变化：更新 GPU 纹理内容（不重建 mesh/物理）
                    const uint8_t* rgba = vacc::gifDriver().getFrameRGBA();
                    int gifW = vacc::gifDriver().getWidth();
                    int gifH = vacc::gifDriver().getHeight();
                    if (rgba && gifW > 0 && gifH > 0) {
                        dx11UpdateTexture((unsigned int)(intptr_t)vacc::textureId(), rgba, gifW,
                                          gifH);
                        vacc::markNeedsUpdate();
                    }
                }
            }

            // (#3042 S3) SVG SMIL/CSS 动画看图播放: 文档时钟推进(dt 同 GIF 口径)。
            // active=矢量 overlay 解析发现轨道(drawViewerVectorOverlay 置位);
            // needsUpdate 逐帧=连续渲染(矢量RT按内容签名逐帧重建=动画显示)。
            // 编辑模式有独立播放时钟(editorSvgAnimTick), 看图时钟不推进。
            if (!editor::isEditorActive() && svganim::active()) {
                double dtSvg = curTime - vacc::now();
                svganim::advanceClock(dtSvg);
                vacc::markNeedsUpdate();
            }

            // Animated WebP 帧更新 (同GIF, 需anim-owned保护)
            // 帧序跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
            if (vacc::webpDriver().isLoaded() && vacc::webpDriver().isAnimated() &&
                vacc::animOwned() && vacc::textureId()) {
                static int s_lastWebpFrame = -1;
                bool frameChanged = false;
                double dt = curTime - vacc::now();
                if (dt > 0 && dt < 1.0) {
                    if (vacc::webpDriver().update(dt)) frameChanged = true;
                }
                if (vacc::webpDriver().currentFrame() != s_lastWebpFrame) {
                    s_lastWebpFrame = vacc::webpDriver().currentFrame();
                    frameChanged = true;
                }
                if (frameChanged) {
                    const uint8_t* rgba = vacc::webpDriver().getFrameRGBA();
                    int wpW = vacc::webpDriver().getWidth();
                    int wpH = vacc::webpDriver().getHeight();
                    if (rgba && wpW > 0 && wpH > 0) {
                        dx11UpdateTexture((unsigned int)(intptr_t)vacc::textureId(), rgba, wpW,
                                          wpH);
                        vacc::markNeedsUpdate();
                    }
                }
            }

            // Cursor 异步加载完成检查
            if (vacc::pendingCursor().load && !vacc::cursorDriver().isLoading()) {
                vacc::pendingCursor().load = false;
                // 迟到结果防御 — 加载期间已切到别的文件，丢弃
                if (vacc::pendingCursor().path != vacc::currentSource()) {
                    LOGD("[显示图片] Cursor 迟到结果丢弃: pending=%s cur=%s\n",
                             vacc::pendingCursor().path.c_str(), vacc::currentSource().c_str());
                    vacc::pendingCursor().path.clear();
                } else if (vacc::cursorDriver().isLoaded()) {
                    const uint8_t* rgba = vacc::cursorDriver().getFrameRGBA();
                    int cW = vacc::cursorDriver().getWidth();
                    int cH = vacc::cursorDriver().getHeight();
                    if (rgba && cW > 0 && cH > 0) {
                        // 只销毁动画独占纹理
                        if (vacc::textureId() && vacc::animOwned()) {
                            dx11DestroyTexture((unsigned int)(intptr_t)vacc::textureId());
                        }
                        unsigned int tex = dx11CreateTexture(rgba, cW, cH);
                        int idx = vacc::images().currentIndex();
                        vacc::setTexture((ImTextureID)(intptr_t)tex, true);
                        vacc::setTexDims(cW, cH, false);
                        vacc::images().setDimensions(idx, cW, cH);
                        vacc::calcBaseSize(cW, cH);
                        vacc::setDimsLoaded(true);
                        vacc::setCursorFrameDirty(false);
                        vacc::markNeedsUpdate();
                        LOGI("[显示图片] Cursor 异步加载完成: %dx%d %s\n", cW, cH,
                                 vacc::cursorDriver().isAnimated() ? "(动画)" : "(静态)");
                    }
                } else {
                    LOGW("[显示图片] Cursor 异步加载失败\n");
                    vacc::images().entry(vacc::images().currentIndex()).loadFailed = true;
                }
            }

            // Animated Cursor 帧更新 (需anim-owned保护)
            // 帧序跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
            if (vacc::cursorDriver().isLoaded() && vacc::cursorDriver().isAnimated() &&
                vacc::animOwned() && vacc::textureId()) {
                static int s_lastCurFrame = -1;
                bool frameChanged = false;
                double dt = curTime - vacc::now();
                if (dt > 0 && dt < 1.0) {
                    if (vacc::cursorDriver().update(dt)) frameChanged = true;
                }
                if (vacc::cursorDriver().currentFrame() != s_lastCurFrame) {
                    s_lastCurFrame = vacc::cursorDriver().currentFrame();
                    frameChanged = true;
                }
                if (frameChanged) {
                    const uint8_t* rgba = vacc::cursorDriver().getFrameRGBA();
                    int cW = vacc::cursorDriver().getWidth();
                    int cH = vacc::cursorDriver().getHeight();
                    if (rgba && cW > 0 && cH > 0) {
                        dx11UpdateTexture((unsigned int)(intptr_t)vacc::textureId(), rgba, cW, cH);
                        vacc::markNeedsUpdate();
                    }
                }
            }

            // FCP 动画异步加载完成检查
            if (vacc::pendingFcp().load && !vacc::fcpDriver().isLoading()) {
                vacc::pendingFcp().load = false;
                // 迟到结果防御 — 加载期间已切到别的文件，丢弃
                // (含渐进后台线程仍在跑的场景 — isLoaded 会是 false，安全丢弃)
                if (!vacc::pendingFcp().path.empty() &&
                    vacc::pendingFcp().path != vacc::currentSource()) {
                    LOGD("[显示图片] FCP 迟到结果丢弃: pending=%s cur=%s\n",
                             vacc::pendingFcp().path.c_str(), vacc::currentSource().c_str());
                    vacc::pendingFcp().path.clear();
                } else if (vacc::fcpDriver().isLoaded() && vacc::fcpDriver().isAnimated()) {
                    const uint8_t* rgba = vacc::fcpDriver().getFrameRGBA();
                    int fpW = vacc::fcpDriver().getWidth();
                    int fpH = vacc::fcpDriver().getHeight();
                    if (rgba && fpW > 0 && fpH > 0) {
                        // 只销毁动画独占纹理
                        if (vacc::textureId() && vacc::animOwned()) {
                            dx11DestroyTexture((unsigned int)(intptr_t)vacc::textureId());
                        }
                        unsigned int tex = dx11CreateTexture(rgba, fpW, fpH);
                        int idx = vacc::images().currentIndex();
                        vacc::setTexture((ImTextureID)(intptr_t)tex, true);
                        vacc::setTexDims(fpW, fpH, false);
                        vacc::images().setDimensions(idx, fpW, fpH);
                        vacc::calcBaseSize(fpW, fpH);
                        vacc::setDimsLoaded(true);
                        vacc::setFcpFrameDirty(false);
                        vacc::markNeedsUpdate();
                        // 渐进加载耗时打点: 首帧显示时刻
                        static double s_fcpFirstShowT = -1;
                        if (s_fcpFirstShowT < 0) {
                            extern double g_fcpAnimOpenT0;
                            if (g_fcpAnimOpenT0 > 0)
                                LOGI("[性能] fcp动画首帧显示: %.0fms (渐进=%s)\n",
                                         (curTime - g_fcpAnimOpenT0) * 1000.0,
                                         vacc::fcpDriver().isProgressiveLoading() ? "是"
                                                                                   : "否(缓存)");
                            s_fcpFirstShowT = curTime;
                        }
                        LOGI("[显示图片] FCP 动画异步加载完成: %dx%d %d帧\n", fpW, fpH,
                                 vacc::fcpDriver().getFrameCount());
                        // fcp动画有音频元数据 → 自动播放(动画帧就绪后)
                        imageOpsTryAutoPlayFcpAudio(vacc::currentSource());
                    }
                } else {
                    LOGW("[显示图片] FCP 动画加载失败/非动画, 走静态路径: %s\n",
                             vacc::pendingFcp().path.c_str());
                    std::string savedSrc = vacc::pendingFcp().path;
                    vacc::fcpDriver().unload();
                    vacc::pendingFcp().path.clear();
                    vacc::setPendingImage(savedSrc, vacc::now());
                    // texture_cache.h 已声明; 本图=用户指向目标 → 交互优先解码
                    enqueueQuickDecode(savedSrc, 2048, true);
                }
            }

            // FCP 动画帧更新 (编辑器激活时暂停 — 编辑器接管渲染)
            // 需anim-owned保护(视频接管后禁止偷换视频纹理)
            // 显示帧跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
            if (vacc::fcpDriver().isLoaded() && vacc::fcpDriver().isAnimated() &&
                !editor::isEditorActive() && vacc::animOwned() && vacc::textureId()) {
                // 渐进解码结果应用: 全帧就绪时替换+写缓存(主线程安全)
                vacc::fcpDriver().pollProgressive();
                static int s_lastFcpFrame = -1;
                bool frameChanged = false;
                double dt = curTime - vacc::now();
                if (dt > 0 && dt < 1.0) {
                    if (vacc::fcpDriver().update(dt)) frameChanged = true;
                }
                if (vacc::fcpDriver().currentFrame() != s_lastFcpFrame) {
                    s_lastFcpFrame = vacc::fcpDriver().currentFrame();
                    frameChanged = true;
                }
                if (frameChanged) {
                    const uint8_t* rgba = vacc::fcpDriver().getFrameRGBA();
                    int fpW = vacc::fcpDriver().getWidth();
                    int fpH = vacc::fcpDriver().getHeight();
                    if (rgba && fpW > 0 && fpH > 0) {
                        dx11UpdateTexture((unsigned int)(intptr_t)vacc::textureId(), rgba, fpW,
                                          fpH);
                        vacc::markNeedsUpdate();
                    }
                }
                // 帧级元数据消费 — 帧切换音频换曲(update内置帧检测置入pending)
                if (vacc::fcpDriver().hasFrameMetadata()) {
                    fcp::FcpMetadataItem frameAudio;
                    if (vacc::fcpDriver().takeFrameAudio(frameAudio))
                        imageOpsPlayFrameAudio(frameAudio);
                }
            }

            // WebM(AV1) 异步加载完成检查
            if (vacc::pendingWebm().load && !vacc::webmDriver().isLoading()) {
                vacc::pendingWebm().load = false;
                // 迟到结果防御 — 加载期间已切到别的文件，丢弃
                if (vacc::pendingWebm().path != vacc::currentSource()) {
                    LOGD("[显示图片] WebM 迟到结果丢弃: pending=%s cur=%s\n",
                             vacc::pendingWebm().path.c_str(), vacc::currentSource().c_str());
                    vacc::pendingWebm().path.clear();
                } else if (vacc::webmDriver().isLoaded()) {
                    const uint8_t* rgba = vacc::webmDriver().getFrameRGBA();
                    int wmW = vacc::webmDriver().getWidth();
                    int wmH = vacc::webmDriver().getHeight();
                    if (rgba && wmW > 0 && wmH > 0) {
                        // 只销毁动画独占纹理
                        if (vacc::textureId() && vacc::animOwned()) {
                            dx11DestroyTexture((unsigned int)(intptr_t)vacc::textureId());
                        }
                        unsigned int tex = dx11CreateTexture(rgba, wmW, wmH);
                        int idx = vacc::images().currentIndex();
                        vacc::setTexture((ImTextureID)(intptr_t)tex, true);
                        vacc::setTexDims(wmW, wmH, false);
                        vacc::images().setDimensions(idx, wmW, wmH);
                        vacc::calcBaseSize(wmW, wmH);
                        vacc::setDimsLoaded(true);
                        vacc::setWebmFrameDirty(false);
                        vacc::markNeedsUpdate();
                        LOGI("[显示图片] WebM(AV1) 异步加载完成: %dx%d %d帧\n", wmW, wmH,
                                 vacc::webmDriver().totalFrames());
                    } else {
                        LOGW("[显示图片] WebM 异步加载失败(无有效帧)\n");
                        vacc::images().entry(vacc::images().currentIndex()).loadFailed = true;
                    }
                } else {
                    LOGW("[显示图片] WebM 异步加载失败\n");
                    vacc::images().entry(vacc::images().currentIndex()).loadFailed = true;
                }
            }

            // WebM(AV1) 动画帧更新 (需anim-owned保护)
            if (vacc::webmDriver().isLoaded() && vacc::webmDriver().isAnimated() &&
                vacc::animOwned() && vacc::textureId()) {
                static int s_lastWebmFrame = -1;
                bool frameChanged = false;
                double dt = curTime - vacc::now();
                if (dt > 0 && dt < 1.0) {
                    if (vacc::webmDriver().update(dt)) frameChanged = true;
                }
                if (vacc::webmDriver().currentFrame() != s_lastWebmFrame) {
                    s_lastWebmFrame = vacc::webmDriver().currentFrame();
                    frameChanged = true;
                }
                if (frameChanged) {
                    const uint8_t* rgba = vacc::webmDriver().getFrameRGBA();
                    int wmW = vacc::webmDriver().getWidth();
                    int wmH = vacc::webmDriver().getHeight();
                    if (rgba && wmW > 0 && wmH > 0) {
                        dx11UpdateTexture((unsigned int)(intptr_t)vacc::textureId(), rgba, wmW,
                                          wmH);
                        vacc::markNeedsUpdate();
                    }
                }
            }
}
// ============================================================================
// (#3313) frameFbxViewerStep: 原 mainImpl FBX查看器/编辑器动画/字体段(纯搬运,
// 行为零变更). 原行 3980..4092: FBX pending+mountFbxBg(无捕获lambda随迁)
// +FBX查看器帧驱动+编辑器预览/SVG动画+字体懒注册+busy采样;
// fbW/fbH 供 kickParticleInitAsync(原 [&] 捕获值显式传参); curTime 透传.
// ============================================================================
void frameFbxViewerStep(int fbW, int fbH, double curTime) {
            // FBX 3D 模型异步加载完成检查
            // #2343 粒子系统架构重构: 模型显示=粒子系统静态mesh域注入
            // (register_type+mesh/贴图+钉住粒子), 查看器视图=黑底图(1x1)当图片,
            // 模型粒子层由粒子RT直通叠加 — 原gpuscene直渲/adopt管线已删除。
            // #2343根修: 注入完成后的黑底纹理挂载(textureId唯一消费者) — 两处
            // update()调用点必须消费返回值: 粒子路由已就绪时inject在update(0)内
            // 联调完成并返回true, 丢弃该值=textureId永不挂载→display-gate死锁
            // (fish1热缓存黑屏/卡死根因)。
            auto mountFbxBg = []() {
                unsigned bt = vacc::fbxDriver().backgroundTexId();
                if (!bt) return;
                int fbW = vacc::fbxDriver().getWidth();
                int fbH = vacc::fbxDriver().getHeight();
                // 只销毁动画独占纹理(黑底纹理归player, 双销毁防护)
                if (vacc::textureId() && vacc::animOwned())
                    dx11DestroyTexture((unsigned int)(intptr_t)vacc::textureId());
                vacc::setTexture((ImTextureID)(intptr_t)bt, false);
                vacc::setTexDims(fbW, fbH, false);
                int idx = vacc::images().currentIndex();
                vacc::images().setDimensions(idx, fbW, fbH);
                vacc::calcBaseSize(fbW, fbH);
                vacc::setDimsLoaded(true);
                vacc::markNeedsUpdate();
                // 布gate破环(与普通图showImage路径同构, 幂等)
                prepareFirstFramePhysics();
            };
            if (vacc::pendingFbx().load && !vacc::fbxDriver().isLoading()) {
                vacc::pendingFbx().load = false;
                // 迟到结果防御 — 加载期间已切到别的文件，丢弃
                if (vacc::pendingFbx().path != vacc::currentSource()) {
                    LOGD("[显示图片] FBX 迟到结果丢弃: pending=%s cur=%s\n",
                             vacc::pendingFbx().path.c_str(), vacc::currentSource().c_str());
                    vacc::pendingFbx().path.clear();
                    // (#2559) unload销毁player黑底纹理, 先摘除悬空挂载引用
                    // (同showImage统一清理: 防渲染已销毁纹理=花屏)
                    unsigned fbxBg = vacc::fbxDriver().backgroundTexId();
                    vacc::fbxDriver().unload();  // #2300 迟到场景一并释放(防面板残留)
                    if (fbxBg &&
                        vacc::textureId() == (ImTextureID)(intptr_t)fbxBg) {
                        vacc::setTextureId((ImTextureID)0);
                        vacc::markNeedsUpdate();
                    }
                } else if (vacc::fbxDriver().isLoaded()) {
                    // #2517: WARP低性能机查看器走 gpu_scene 轻量离屏渲染 —
                    // 不 kick 粒子链(粒子管线首帧要付15s+巨型shader WARP JIT,
                    // 与"快速出图/不卡死"直接冲突)。
                    const bool warpScene = vacc::fbxDriver().isWarpSceneMode();
                    if (!warpScene) kickParticleInitAsync(false, false, fbW, fbH);
                    vacc::fbxDriver().update(
                        0);  // 场景消费(WARP=起离屏渲染会话, 首帧异步出图)
                    if (vacc::fbxDriver().backgroundTexId()) mountFbxBg();
                    LOGI("[显示图片] FBX 模型加载完成: 网格=%d 骨骼=%d "
                             "三角形=%d 动画=%d%s\n",
                             vacc::fbxDriver().meshCount(), vacc::fbxDriver().boneCount(),
                             vacc::fbxDriver().triangleCount(), vacc::fbxDriver().animCount(),
                             vacc::fbxDriver().animCount() > 0 ? " GPU骨骼" : "");
                } else {
                    // #2517: 拒绝原因(无GPU环境等)非空时明确告知用户 — 单文件
                    // 打开只标loadFailed=纯黑无提示，用户无从得知原因
                    std::string fbxErr = vacc::fbxDriver().loadErrorMessage();
                    // (#2893) 错误详情动态 → 稳定身份键「FBX加载失败」按类屏蔽
                    if (!fbxErr.empty())
                        vacc::toast(fbxErr, 5.0, kToastColReloadFail,
                                    "FBX加载失败");
                    LOGW("[显示图片] FBX 加载失败%s%s\n",
                             fbxErr.empty() ? "" : " ", fbxErr.c_str());
                    vacc::images().entry(vacc::images().currentIndex()).loadFailed = true;
                }
            }

            // FBX 模型查看器帧驱动 (#2343 粒子架构): update推进自动旋转/相机
            // 并重发钉住粒子姿态(粒子系统统一渲染); 注入完成/背景重建时挂接
            // 黑底纹理(1x1 clearColor, 归player注销 — animOwned=false)。
            if (vacc::fbxDriver().isLoaded()) {
                static double s_lastFbxWallFb = 0;
                double nowFb = platformGetTime();
                double dtFb = s_lastFbxWallFb > 0 ? nowFb - s_lastFbxWallFb : 0;
                s_lastFbxWallFb = nowFb;
                if (dtFb > 0 && dtFb < 1.0) {
                    if (vacc::fbxDriver().update(dtFb)) {
                        mountFbxBg();
                    }
                }
            }

            // 编辑器预览模式动画推进 (帧变化触发重绘, 纹理更新在renderEditorLayers)
            if (editor::isEditorActive() && editor::editorIsPreviewMode()) {
                double dtEd = curTime - vacc::now();
                if (dtEd > 0 && dtEd < 1.0) {
                    if (editor::editorPreviewUpdate(dtEd)) vacc::markNeedsUpdate();
                }
                // 预览模式帧音频消费(帧切换换曲)
                editor::editorPreviewPollFrameAudio();
            }

            // (#3042 S3) SVG SMIL/CSS 动画播放时钟(编辑器独立时钟, 与预览
            // 同 dt 口径): svgAnimTime 前进 → needsUpdate → renderEditorLayers 的
            // ensureSvgAnimVectorDisplay 按新时间求值(动画值变=sig变=RT逐帧
            // 重建)。播放中 needsUpdate 恒真 → 不进编辑空转分支(连续渲染)。
            if (editor::isEditorActive() && editor::editorSvgAnimTick(curTime - vacc::now()))
                vacc::markNeedsUpdate();

            // 将后台扫描到的系统字体注册到选择列表（懒加载模式，不加载字形）
            // 前10帧跳过：让首图+物理先稳定
            static int s_frameCountForFont = 0;
            if (s_frameCountForFont >= 10 && pollFontLoading(0)) {
                // 新字体条目注册完成，强制刷新UI（下拉框显示新字体）
                vacc::markNeedsUpdate();
            }
            s_frameCountForFont++;

            // 后台忙碌提示采样(#2103): 热重载/编译/插件/扩展/预加载/缩略图状态聚合
            busy::tick();
}



