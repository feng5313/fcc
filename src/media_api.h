#pragma once
// ============================================================================
// fcc — Media playback API
//
// Thin accessor layer over PluginHost's video function table.
// Replaces direct g_viewer.videoPlayer access.
// Used by control panels, input handler, test runner, etc.
//
// The main body does NOT have a VideoPlayer class. All video/music playback
// is handled by the plugin DLL. This header provides a clean C++ interface
// to the plugin's video functions.
// ============================================================================
#include "plugins/plugin_host.h"
#include "plugins/fcc_plugin_api.h"
#include "plugins/mpv_plugin_api.h"
#include "config.h"
#include "log.h"
#include <cctype>
#include <string>
#include <vector>
#include <cstdint>
#include <atomic>
#include <chrono>
#include <thread>

namespace media {

// ---- Availability ----
inline bool available() {
    return plugins().videoFuncs() != nullptr && plugins().videoHandle() != nullptr;
}

// ---- Lifecycle ----
inline bool init(bool useDx11) {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    return vf && vh && vf->init ? vf->init(vh, useDx11) : false;
}

// ---- #9640 两阶段 init（mpv核心后台 + GL收尾主线程）----
// mpv_initialize 在 GPU 高负载(AI推理占满)下可达 18~30s(实测 tryComplete
// PendingVideo 单帧卡 18378ms/风主体感30s): 原同步 init 在主线程执行 =
// 窗口忙碌无法操作+无画面无声音体感。两阶段: begin(主线程快: lite-GL ctx
// +mpv_create+options) → core(mpv_initialize 后台线程, 帧间轮询) →
// finish(主线程快: render_context_create+observe+渲染线程)。
// 调用方状态机: tryCompletePendingVideo 每帧轮询 core_done, 主循环泵消息。
// 表无两阶段函数(老路径)时返回 false, 调用方回退同步 init()。
inline bool initBeginTwoPhase(bool useDx11) {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    return vf && vh && vf->init_begin ? vf->init_begin(vh, useDx11) : false;
}
inline bool initCoreDone() {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    return vf && vh && vf->init_core_done ? vf->init_core_done(vh) : false;
}
inline bool initCoreFailed() {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    return vf && vh && vf->init_core_failed ? vf->init_core_failed(vh) : false;
}
inline bool initFinishTwoPhase() {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    return vf && vh && vf->init_finish ? vf->init_finish(vh) : false;
}
// #9640: rc进行中挂起的加载(tryCompletePendingVideo每帧轮询, rc完成后补发)
inline bool videoHasPendingLoadAfterRc() {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    return vf && vh && vf->has_pending_load ? vf->has_pending_load(vh) : false;
}
inline void videoFlushPendingLoadAfterRc() {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    if (vf && vh && vf->flush_pending_load) vf->flush_pending_load(vh);
}
// 挂起路径是否仍是指定文件(过期挂起不该补发); 老插件无此函数视为匹配
inline bool videoPendingLoadMatches(const char* path) {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    return !(vf && vh && vf->pending_load_matches)
               ? true
               : vf->pending_load_matches(vh, path);
}
// 丢弃过期挂起(用户已切走)
inline void videoDropPendingLoad() {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    if (vf && vh && vf->drop_pending_load) vf->drop_pending_load(vh);
}

// ---- 异步 init 基础设施（当前未启用 — GL ctx 跨线程创建在 NVIDIA
// 驱动失效: 临时线程创建 lite-GL ctx 后退出, 驱动把 ctx 永久绑定死线程,
// 渲染线程 makeCurrent 永久 ERROR_INVALID_HANDLE(gle=6) → 黑屏/帧错位/
// 双音频。media::init 目前保持主线程同步（330ms 启动一次性）。正确异步化
// 需 "mpv 部分(mpv_create+options+mpv_initialize, 线程池) + GL ctx 部分
// (渲染线程)" 拆分后再启用本设施。joinInitAsync 保留在 PluginHost::unload
// 调用（幂等，防未来启用时遗漏退出防御）。----
// 状态机: 0=idle 1=running 2=done 3=failed；inline 函数的函数级 static
// 跨编译单元唯一（单模块 fcc.exe 内成立）。
// stereo/volume/eq 等轻量属性由主线程在 done 收尾时统一设置
// （setStereoMode 只是 vf 属性入队，µs 级；且主线程能拿到最新的
//  vrStereoModeFor(currentSource)，避免后台 capture 过期值）。
// ⚠ 线程非 detached：进程退出必须先 joinInitAsync() 再销毁 video handle
//  （PluginHost::unload 已接入；否则单实例杀旧实例的 330ms 窗口内
//   delete VideoPlayer / FreeLibrary 会与后台 init 线程竞态崩溃）。
inline std::atomic<int>& initAsyncState() {
    static std::atomic<int> s_state{0};
    return s_state;
}
inline std::thread& initAsyncThread() {
    static std::thread s_thread;
    return s_thread;
}
inline void ensureInitAsync(bool useDx11) {
    auto& st = initAsyncState();
    int cur = st.load(std::memory_order_acquire);
    if (cur == 1 || cur == 2) return;  // 已在跑 / 已成功
    // idle(0) 或 failed(3) → 尝试启动（并发下 CAS 只有一个赢家）
    if (!st.compare_exchange_strong(cur, 1)) return;
    auto& th = initAsyncThread();
    if (th.joinable()) th.join();  // 上一轮 failed 线程此时必然已结束
    th = std::thread([useDx11]() {
        auto t0 = std::chrono::steady_clock::now();
        bool ok = init(useDx11);
        double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();
        dbgPrint("[视频] #1918 media::init 异步完成: ok=%d 耗时%.0fms\n",
                 (int)ok, ms);
        initAsyncState().store(ok ? 2 : 3, std::memory_order_release);
    });
}
inline bool initAsyncDone() {
    return initAsyncState().load(std::memory_order_acquire) == 2;
}
inline bool initAsyncFailed() {
    return initAsyncState().load(std::memory_order_acquire) == 3;
}
/// 退出路径专用：join 异步 init 线程（必须在销毁 video handle / 卸载 DLL 前）。
inline void joinInitAsync() {
    if (initAsyncThread().joinable())
        initAsyncThread().join();
}

inline void shutdown() {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    if (vf && vh && vf->shutdown) vf->shutdown(vh);
}

// ---- File loading ----
inline bool loadFile(const std::string& path, double startTime = -1.0, bool startPaused = false) {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    return vf && vh && vf->load_file ? vf->load_file(vh, path.c_str(), startTime, startPaused) : false;
}

/// 仅 Ready 预读槽秒切；失败则返回 false（调用方应 prefetch + 异步等待，勿在 UI 线程 cold load）
inline bool tryPromote(const std::string& path, double startTime = -1.0, bool startPaused = false) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->try_promote || path.empty()) return false;
    return mpv->try_promote((VideoPluginHandle*)vh, path.c_str(), startTime, startPaused);
}

/// Warm standby mpv instance(s) with neighbor media (paused, resume pos).
/// Pool is hard-capped; each slot only demuxes a small window around resume.
inline void prefetch(const std::string& path, double startTime = -1.0) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->prefetch || path.empty()) return;
    mpv->prefetch((VideoPluginHandle*)vh, path.c_str(), startTime);
}

/// (#2608) 池内是否有 Loading 槽正在装载 path（含挂起未提交）。
/// 供宿主在预读在途时延长耐心——杜绝冷加载与预读双核并发装载同一文件。
inline bool isPrefetching(const std::string& path) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->is_prefetching || path.empty()) return false;
    return mpv->is_prefetching((VideoPluginHandle*)vh, path.c_str());
}

inline void prefetchClear() {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->prefetch_clear) return;
    // Soft: clears pending queue only (in-flight Loading / Ready kept)
    mpv->prefetch_clear((VideoPluginHandle*)vh);
}

/// 切换当前视频后调用：原子地清空预读队列 + 更新焦点集合。
/// 焦点集合（current ±1 等）告诉 prefetch worker：当前正在 Loading 但
/// 已不在焦点内的路径完成后应丢弃（标 Idle 而不是 Ready），
/// 这样胶片条远跳或快速 ←→ 时，新的 ±1 邻居加载结果会立即被采纳。
inline void prefetchFocus(const std::vector<std::string>& keepPaths) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->prefetch_focus) {
        // 旧插件：退化为只清队列
        if (mpv && vh && mpv->prefetch_clear)
            mpv->prefetch_clear((VideoPluginHandle*)vh);
        return;
    }
    std::vector<const char*> ptrs;
    ptrs.reserve(keepPaths.size());
    for (const auto& p : keepPaths) ptrs.push_back(p.c_str());
    mpv->prefetch_focus((VideoPluginHandle*)vh,
                        ptrs.empty() ? nullptr : ptrs.data(),
                        (int)ptrs.size());
}

/// 删除文件前释放仍占用该路径的 mpv 实例（含预读槽）
inline void releasePath(const std::string& path) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || path.empty()) return;
    if (mpv->release_path)
        mpv->release_path((VideoPluginHandle*)vh, path.c_str());
    else if (mpv->stop)
        mpv->stop((VideoPluginHandle*)vh);
}

// ---- Rendering ----
inline bool renderToFBO(unsigned int fbo, int w, int hgt) {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    return vf && vh && vf->render_to_fbo ? vf->render_to_fbo(vh, fbo, w, hgt) : false;
}

inline bool renderToSW(uint8_t* outPixels, int w, int hgt) {
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    return vf && vh && vf->render_to_sw ? vf->render_to_sw(vh, outPixels, w, hgt) : false;
}

// ---- 零拷贝渲染路径 ----
// acquireNewSWFrame 返回渲染线程槽位像素指针(无 memcpy)。成功后调用方
// 持有槽位直到调用 releaseSWFrame; 期间渲染线程避让该槽不会覆写。
inline bool acquireNewSWFrame(const uint8_t** outPixels, int& w, int& h) {
    auto* mpv = plugins().mpv();
    auto* vh = (VideoPluginHandle*)plugins().videoHandle();
    if (!mpv || !vh || !mpv->acquire_new_sw) return false;
    return mpv->acquire_new_sw(vh, outPixels, &w, &h);
}
inline void releaseSWFrame() {
    auto* mpv = plugins().mpv();
    auto* vh = (VideoPluginHandle*)plugins().videoHandle();
    if (mpv && vh && mpv->release_sw) mpv->release_sw(vh);
}

inline bool gpuPathActive() {
    auto* mpv = plugins().mpv();
    auto* vh = (VideoPluginHandle*)plugins().videoHandle();
    if (!mpv || !vh || !mpv->gpu_path_active) return false;
    return mpv->gpu_path_active(vh);
}
inline bool acquireGpuFrame(void** outD3dTex, int& w, int& h) {
    auto* mpv = plugins().mpv();
    auto* vh = (VideoPluginHandle*)plugins().videoHandle();
    if (!mpv || !vh || !mpv->acquire_gpu_frame) return false;
    return mpv->acquire_gpu_frame(vh, outD3dTex, &w, &h);
}
inline void releaseGpuFrame() {
    auto* mpv = plugins().mpv();
    auto* vh = (VideoPluginHandle*)plugins().videoHandle();
    if (mpv && vh && mpv->release_gpu_frame) mpv->release_gpu_frame(vh);
}

/// (#2654) 当前播放实例的「新帧已发布」唤醒事件句柄(Windows HANDLE, auto-reset)。
/// 主循环节流等待它：解码帧一到即醒 → 每个内容帧都被消费上屏(满帧率根修)。
/// 老插件DLL无导出/未初始化 → nullptr，节流自动回落纯 deadline 睡眠。
inline void* frameEvent() {
    auto* mpv = plugins().mpv();
    auto* vh = (VideoPluginHandle*)plugins().videoHandle();
    if (!mpv || !vh || !mpv->frame_event) return nullptr;
    return mpv->frame_event(vh);
}

/// (#2654) 是否有已发布但未被主线程消费的帧(与 acquireNewSWFrame/acquireGpuFrame
/// 的版本门同语义)。true = 主循环本轮必须渲染(有货即渲染，杜绝节拍错位漏帧)。
inline bool hasNewFrame() {
    auto* mpv = plugins().mpv();
    auto* vh = (VideoPluginHandle*)plugins().videoHandle();
    if (!mpv || !vh || !mpv->has_new_frame) return false;
    return mpv->has_new_frame(vh);
}

/// 复制最新已就绪 SW 帧到 pixels（暂停/已消费后仍可用）。成功时填写 w/h。
inline bool copyLatestSW(std::vector<uint8_t>& pixels, int& w, int& h) {
    auto* mpv = plugins().mpv();
    auto* vh = (VideoPluginHandle*)plugins().videoHandle();
    if (!mpv || !vh || !mpv->copy_latest_sw) return false;
    w = 0; h = 0;
    if (!mpv->copy_latest_sw(vh, nullptr, &w, &h) || w <= 0 || h <= 0) return false;
    pixels.resize((size_t)w * (size_t)h * 4);
    return mpv->copy_latest_sw(vh, pixels.data(), &w, &h);
}

// ---- State queries ----
inline bool isReady() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->is_ready ? vf->is_ready(vh) : false;
}
inline bool hasVideo() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->has_video ? vf->has_video(vh) : false;
}
inline bool hasAudio() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->has_audio ? vf->has_audio(vh) : false;
}
inline bool fileChanged() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->file_changed ? vf->file_changed(vh) : false;
}
inline bool firstFrameReady() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->first_frame_ready ? vf->first_frame_ready(vh) : false;
}
// (#2635) 装载请求在途(已受理未出首帧) — 缩略图并发调度区分「主媒体装载期
// (让路)」与「无主媒体(CLI --gen-thumb / 看图模式, 全速)」。老插件无导出时
// 回退 false(按无装载处理): 宁可抽帧全速, 不可并发归零死锁。
inline bool loadInFlight() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->has_load_in_flight ? vf->has_load_in_flight(vh) : false;
}
inline int frameW() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->frame_w ? vf->frame_w(vh) : 0;
}
inline int frameH() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->frame_h ? vf->frame_h(vh) : 0;
}
// (#2665) wid嵌入模式 — mpv自呈现到插件视频窗, 宿主无帧可取(frameRendered
// 恒 false); 宿主据此按 frame_w/frame_h 直接更新视频显示矩形(baseW)。
// 老插件无导出时 false(原纹理驱动路径)。
inline bool widEmbed() {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    return mpv && vh && mpv->wid_embed ? mpv->wid_embed((VideoPluginHandle*)vh) : false;
}
// (#2665无缝切换) wid呈现接管 = 嵌入且装载完成(FILE_LOADED) — 宿主呈现链
// 交接(DComp/挖洞)据此门控: 重建期旧GL帧冻结显示, wid窗SHOW同帧原子切换,
// 消除切换空窗。无导出(老DLL)时回落widEmbed语义。
inline bool widReady() {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh) return false;
    if (mpv->wid_ready) return mpv->wid_ready((VideoPluginHandle*)vh);
    return mpv->wid_embed ? mpv->wid_embed((VideoPluginHandle*)vh) : false;
}
// (#2665 P1b) wid旋转/翻转直通 — 宿主旋转/翻转动作在 isVideo&&widEmbed 时
// 调用(mpv GPU着色器实现, 任意角, 零帧率代价); 非wid/老插件 no-op(原纹理路径)。
inline void setVideoTransform(double deg, bool flipH) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (mpv && vh && mpv->set_transform)
        mpv->set_transform((VideoPluginHandle*)vh, deg, flipH);
}
// (#2665根修) wid视频窗跟随 — 主线程每帧Present后调用(插件内矩形去抖+层序维护),
// 消除旧插件泵线程移动vid窗的跨线程序列化(xin拖动实测迭代掉3Hz)。老DLL无导出=no-op。
inline void widSyncWindow() {
    auto* mpv = plugins().mpv();
    auto* vh = (VideoPluginHandle*)plugins().videoHandle();
    if (mpv && vh && mpv->wid_sync) mpv->wid_sync(vh);
}
// (#2665风主令) 硬件直通开关下发 — config.hwDirect(右键菜单·视频控制最后一项,
// 低性能硬件默认开)给插件进程级默认; 下次 video init(initBegin)生效。老DLL无导出=no-op。
inline void setDirectDefault(bool on) {
    auto* mpv = plugins().mpv();
    if (mpv && mpv->set_direct_default) mpv->set_direct_default(on);
}
// (#2665根修) 直通切换=重建播放器走首航路径(主线程) — 运行时libmpv↔gpu切换
// 输出链中毒(只出首帧冻结)已废弃; shutdown+init+保位置重载(1-2s画面100%正确)
inline void rebuildPlayer(bool on) {
    auto* mpv = plugins().mpv();
    auto* vh = (VideoPluginHandle*)plugins().videoHandle();
    if (mpv && vh && mpv->rebuild_player) mpv->rebuild_player(vh, on);
}
// 视频实际渲染帧率估计（mpv estimated-vf-fps，含掉帧影响的真实显示节奏）。
// 0 = 尚无估计。信息栏在视频模式显示此值（主循环空转率对用户无意义）。
inline double estimatedFps() {
    auto* mpv = plugins().mpv();
    auto* vh = (VideoPluginHandle*)plugins().videoHandle();
    if (!mpv || !vh || !mpv->estimated_vf_fps) return 0.0;
    return mpv->estimated_vf_fps((VideoPluginHandle*)vh);
}

// 内容帧率(#2654): container-fps优先(标称帧率, 稳定不含解码掉帧),
// 容器未知/异常回落estimated-vf-fps。主循环mediaMode节流封顶专用 —
// 解码抖动期显示帧率不再被锁到解码低谷; 老DLL无导出时回落estimatedFps。
inline double contentFps() {
    auto* mpv = plugins().mpv();
    auto* vh = (VideoPluginHandle*)plugins().videoHandle();
    if (mpv && vh && mpv->content_fps) return mpv->content_fps((VideoPluginHandle*)vh);
    return estimatedFps();
}

// ---- Controls ----
inline void setVolume(int vol) {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    if (vf && vh && vf->set_volume) vf->set_volume(vh, vol);
}
inline int volume() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->volume ? vf->volume(vh) : 0;
}
inline void seek(double seconds) {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    if (vf && vh && vf->seek) vf->seek(vh, seconds);
}
inline void seekRelative(double delta) {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    if (vf && vh && vf->seek_relative) vf->seek_relative(vh, delta);
}
inline void setSpeed(double spd) {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    if (vf && vh && vf->set_speed) vf->set_speed(vh, spd);
}
inline double speed() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->speed ? vf->speed(vh) : 1.0;
}
inline void togglePause() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    if (vf && vh && vf->toggle_pause) vf->toggle_pause(vh);
}
inline void setPaused(bool paused) {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    if (vf && vh && vf->set_paused) vf->set_paused(vh, paused);
}
inline bool isPaused() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->is_paused ? vf->is_paused(vh) : false;
}
/// 停止播放并释放当前文件（mpv stop）；切到静止图时关闭 AO，避免再切回视频时爆音
inline void stop() {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (mpv && vh && mpv->stop) mpv->stop((VideoPluginHandle*)vh);
}
inline double duration() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->duration ? vf->duration(vh) : 0;
}
inline double position() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->position ? vf->position(vh) : 0;
}
inline void setLoop(bool lp) {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    if (vf && vh && vf->set_loop) vf->set_loop(vh, lp);
}
inline bool loop() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->loop ? vf->loop(vh) : false;
}
inline bool eofReached() {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->eof_reached) return false;
    return mpv->eof_reached((VideoPluginHandle*)vh);
}
inline void frameStep(bool forward) {
    setPaused(true);
    seekRelative(forward ? (1.0/30.0) : (-1.0/30.0));
}

// ---- Track list ----
struct TrackInfo {
    char type[8]{};
    int id = 0;
    char title[64]{};
    char lang[16]{};
    bool selected = false;
};
inline std::vector<TrackInfo> getTracks() {
    std::vector<TrackInfo> result;
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    if (!vf || !vh || !vf->track_count) return result;
    int cnt = vf->track_count(vh);
    for (int i = 0; i < cnt; i++) {
        TrackInfo ti;
        if (vf->track_info(vh, i, ti.type, sizeof(ti.type), &ti.id,
                           ti.title, sizeof(ti.title), ti.lang, sizeof(ti.lang), &ti.selected))
            result.push_back(ti);
    }
    return result;
}
inline void setSid(int id) {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    if (vf && vh && vf->set_sid) vf->set_sid(vh, id);
}
inline int getSid() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->get_sid ? vf->get_sid(vh) : 0;
}
inline void setAid(int id) {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    if (vf && vh && vf->set_aid) vf->set_aid(vh, id);
}
inline int getAid() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->get_aid ? vf->get_aid(vh) : 0;
}

// ---- Audio channels ----
inline int getAudioChannels() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    return vf && vh && vf->audio_channels ? vf->audio_channels(vh) : 2;
}
inline void setAudioChannels(const char* mode) {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    if (vf && vh && vf->set_audio_channels) vf->set_audio_channels(vh, mode);
}
inline std::string getAudioChannelMode() {
    auto* vf = plugins().videoFuncs(); auto* vh = plugins().videoHandle();
    if (!vf || !vh || !vf->audio_channel_mode) return "stereo";
    char buf[32];
    vf->audio_channel_mode(vh, buf, sizeof(buf));
    return buf;
}

// ---- Audio balance (stereo pan) ----
inline void setAudioBalance(float balance) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->set_audio_balance) return;
    mpv->set_audio_balance((VideoPluginHandle*)vh, balance);
}
inline float getAudioBalance() {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->get_audio_balance) return 0.0f;
    return mpv->get_audio_balance((VideoPluginHandle*)vh);
}

// ---- Equalizer (multi-band) ----
// Set firequalizer with given frequency bands and gains.
// freqs: center frequencies in Hz, gains: dB values (-20~+20, 0=flat)
// count: number of bands. count=0 clears the filter.
inline void setEqualizer(const float* freqs, const float* gains, int count) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->set_equalizer) return;
    mpv->set_equalizer((VideoPluginHandle*)vh, freqs, gains, count);
}
inline void clearEqualizer() {
    setEqualizer(nullptr, nullptr, 0);
}

// ---- VR stereo mode (video filter chain) ----
// VR 分屏视频立体分离（mpv vf stereo3d）。mode: 0=关 1/3/5=SBS 2/4/6=TB。
// 反畸变重映射与视角旋转在 fcc 渲染端 GPU shader(正规VR眼镜管线)。
inline void setStereoMode(int mode) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->set_stereo_mode) return;
    mpv->set_stereo_mode((VideoPluginHandle*)vh, mode);
}

// ---- VR 分屏视频识别 ----
// 判据(任一命中即认为是VR视频, 显示右键"VR"菜单):
//   a) 源分辨率启发式(业界通用规则, 宽高比+高度下限):
//      AR≈2.0 且 高≥1440 → VR180 SBS / 360 TB   [8192×4096, 3840×1920...]
//      AR≈4.0 且 高≥1080 → 360° 全景 SBS         [8192×2048...]
//      AR≈1.0 且 高≥2048 → 360° 全景 TB          [4096×4096...]
//      AR≈0.5 且 高≥1080 → VR180 TB              [4096×8192...]
//   b) 文件名含 "VR" 或 "3D"(大小写不敏感) — 普通分辨率但
//      命名标注的源也能手动选VR模式。只查basename, 目录名不算。
// 普通视频(16:9=1.78 / 2.35电影 / 方形1080p)且文件名无标注均不命中。
// stereoMode: 当前已启用的立体模式(1/3/5=SBS 2/4/6=TB) — frame_w/h 在立体
// 模式下返回单眼推算尺寸, 此处先还原源分辨率再判定。
// srcPathUtf8: 当前源路径(可选; 用于文件名判定)。
inline bool isVrVideo(int stereoMode, const char* srcPathUtf8 = nullptr) {
    // b) 文件名标注判定(优先, 不依赖已就绪的视频插件)
    if (srcPathUtf8 && *srcPathUtf8) {
        const char* base = srcPathUtf8;
        for (const char* p = srcPathUtf8; *p; ++p)
            if (*p == '/' || *p == '\\') base = p + 1;   // basename
        std::string low(base);
        for (auto& c : low) c = (char)tolower((unsigned char)c);
        if (low.find("vr") != std::string::npos ||
            low.find("3d") != std::string::npos)
            return true;
    }
    auto* vf = plugins().videoFuncs();
    auto* vh = plugins().videoHandle();
    if (!vf || !vh || !vf->frame_w || !vf->frame_h) return false;
    int w = vf->frame_w(vh);
    int h = vf->frame_h(vh);
    if (w <= 0 || h <= 0) return false;
    // 还原源分辨率(立体模式下单眼推算 → 源)
    if (stereoMode == 1 || stereoMode == 3 || stereoMode == 5) w *= 2;
    else if (stereoMode == 2 || stereoMode == 4 || stereoMode == 6) h *= 2;
    float ar = (float)w / (float)h;
    if (ar >= 1.9f && ar <= 2.1f && h >= 1440) return true;
    if (ar >= 3.5f && ar <= 4.5f && h >= 1080) return true;
    if (ar >= 0.9f && ar <= 1.1f && h >= 2048) return true;
    if (ar >= 0.45f && ar <= 0.55f && h >= 1080) return true;
    return false;
}

// ---- Music cover browsing (delegates to plugin legacy API) ----
// Legacy mpv() funcs use VideoPluginHandle*, which is ABI-compatible with void*
// music_cover_* 是纯文件 I/O，不依赖 VideoPlayer；只要插件已加载即可调用。
inline bool musicCoverAvailable() {
    auto* mpv = plugins().mpv();
    return mpv && mpv->music_cover_build;
}
inline int musicCoverBuild(const std::string& musicPath) {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_build) return 0;
    // vh 可为 null：vp_music_cover_build 不使用 handle
    auto* vh = plugins().videoHandle();
    return mpv->music_cover_build((VideoPluginHandle*)vh, musicPath.c_str());
}
inline int musicCoverNavigate(int direction) {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_navigate) return 0;
    return mpv->music_cover_navigate((VideoPluginHandle*)plugins().videoHandle(), direction);
}
inline bool musicCoverGetPixels(const uint8_t** outPx, int* outW, int* outH) {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_get_pixels) return false;
    return mpv->music_cover_get_pixels((VideoPluginHandle*)plugins().videoHandle(), outPx, outW, outH);
}
inline int musicCoverIndex() {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_index) return 0;
    return mpv->music_cover_index((VideoPluginHandle*)plugins().videoHandle());
}
inline int musicCoverCount() {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_count) return 0;
    return mpv->music_cover_count((VideoPluginHandle*)plugins().videoHandle());
}
inline std::string musicCoverLabel() {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_label) return "";
    char buf[128];
    mpv->music_cover_label((VideoPluginHandle*)plugins().videoHandle(), buf, sizeof(buf));
    return buf;
}
inline void musicCoverReset() {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_reset) return;
    mpv->music_cover_reset((VideoPluginHandle*)plugins().videoHandle());
}
inline std::string musicCoverSourcePath() {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_source_path) return "";
    char buf[1024];
    if (mpv->music_cover_source_path((VideoPluginHandle*)plugins().videoHandle(), buf, sizeof(buf)))
        return buf;
    return "";
}

// 音乐模式封面起始显示宽度（像素）。
// 当前封面为程序内嵌 fcc.jpg（含"无"模式/兜底默认）时使用无参数启动
// 的内嵌图片起始宽度 embeddedDisplayWidth（默认1000，可在设置窗口"显示"类别
// 「风吹吹默认显示宽度」滑条自定义），其余封面沿用 musicCoverWidth。
// 宽度只决定起始显示尺寸，高度始终按封面宽高比自适应（applyMusicCoverSize）。
inline int musicCoverDisplayWidth() {
    std::string label = musicCoverLabel();
    if (label == "fcc.jpg" || label == "fcc.png")
        return g_config.embeddedDisplayWidth;
    return g_config.musicCoverWidth;
}

// ---- Music cover popup API ----
inline void musicCoverSelect(int idx) {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_select) return;
    mpv->music_cover_select((VideoPluginHandle*)plugins().videoHandle(), idx);
}
inline int musicCoverItemSource(int idx) {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_item_source) return 0;
    return mpv->music_cover_item_source((VideoPluginHandle*)plugins().videoHandle(), idx);
}
inline std::string musicCoverItemLabel(int idx) {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_item_label) return "";
    char buf[128];
    mpv->music_cover_item_label((VideoPluginHandle*)plugins().videoHandle(), idx, buf, sizeof(buf));
    return buf;
}
inline bool musicCoverLoadFile(const std::string& path) {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_load_file) return false;
    return mpv->music_cover_load_file((VideoPluginHandle*)plugins().videoHandle(), path.c_str());
}
inline void musicCoverSetNoneMode(bool enabled) {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_set_none_mode) return;
    mpv->music_cover_set_none_mode((VideoPluginHandle*)plugins().videoHandle(), enabled);
}
inline bool musicCoverGetNoneMode() {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_get_none_mode) return false;
    return mpv->music_cover_get_none_mode((VideoPluginHandle*)plugins().videoHandle());
}

// ---- Music lyrics ----
inline bool musicLyricsBuild(const std::string& musicPath) {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_lyrics_build) return false;
    // #2269 同路径幂等短路: 启动期 media-init完成块/插件恢复/面板/Z6c收尾
    // 会多次调用(每次全量重建~12ms); 歌词文件未变时跳过。
    // 强制重建(歌词下载完成等)走 musicLyricsBuildForce。
    static std::string s_lastPath;
    static bool s_lastOk = false;
    if (s_lastOk && s_lastPath == musicPath) return true;
    auto* vh = plugins().videoHandle();
    bool ok = mpv->music_lyrics_build((VideoPluginHandle*)vh, musicPath.c_str());
    s_lastOk = ok;
    s_lastPath = musicPath;
    return ok;
}
inline void musicLyricsBuildForce(const std::string& musicPath) {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_lyrics_build) return;
    auto* vh = plugins().videoHandle();
    mpv->music_lyrics_build((VideoPluginHandle*)vh, musicPath.c_str());
}
inline bool musicLyricsHas() {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->music_lyrics_has) return false;
    return mpv->music_lyrics_has((VideoPluginHandle*)vh);
}
inline bool musicLyricsSynced() {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->music_lyrics_synced) return false;
    return mpv->music_lyrics_synced((VideoPluginHandle*)vh);
}
inline int musicLyricsCount() {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->music_lyrics_count) return 0;
    return mpv->music_lyrics_count((VideoPluginHandle*)vh);
}
inline std::string musicLyricsCurrentLine(double pos) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->music_lyrics_current_line) return "";
    char buf[1024];
    mpv->music_lyrics_current_line((VideoPluginHandle*)vh, pos, buf, sizeof(buf));
    return buf;
}
inline std::string musicLyricsLineAtOffset(double pos, int offset) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->music_lyrics_line_at_offset) return "";
    char buf[1024];
    mpv->music_lyrics_line_at_offset((VideoPluginHandle*)vh, pos, offset, buf, sizeof(buf));
    return buf;
}

// ---- Music lyrics multi-source ----
inline int musicLyricsSourceCount() {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->music_lyrics_source_count) return 1;
    return mpv->music_lyrics_source_count((VideoPluginHandle*)vh);
}
inline std::string musicLyricsSourceLabel(int idx) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->music_lyrics_source_label) return idx == 0 ? "No Lyrics" : "";
    char buf[128];
    mpv->music_lyrics_source_label((VideoPluginHandle*)vh, idx, buf, sizeof(buf));
    return buf;
}
inline int musicLyricsSelectedSource() {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->music_lyrics_selected_source) return 0;
    return mpv->music_lyrics_selected_source((VideoPluginHandle*)vh);
}
inline void musicLyricsSelectSource(int idx) {
    auto* mpv = plugins().mpv();
    auto* vh = plugins().videoHandle();
    if (!mpv || !vh || !mpv->music_lyrics_select_source) return;
    mpv->music_lyrics_select_source((VideoPluginHandle*)vh, idx);
}

// Save lyrics text into the music file as embedded tag (ID3v2 USLT / FLAC LYRICS)
inline bool musicLyricsSaveEmbedded(const std::string& musicPath, const std::string& lrcText) {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_lyrics_save_embedded) return false;
    return mpv->music_lyrics_save_embedded(musicPath.c_str(), lrcText.c_str());
}

// Save current cover image (with .fcc.json metadata) into music file tag
inline bool musicCoverSaveEmbedded(const std::string& musicPath) {
    auto* mpv = plugins().mpv();
    if (!mpv || !mpv->music_cover_save_embedded) return false;
    return mpv->music_cover_save_embedded(musicPath.c_str());
}

} // namespace media
