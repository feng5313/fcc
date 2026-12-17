#pragma once
// ============================================================================
// fcc VideoPlayer — Plugin DLL implementation (compiled into fcc_mpv_plugin.dll)
//
// 支持两种播放模式:
//   1. mpv 模式: 常规音视频文件 (通过 libmpv)
//   2. MIDI 模式: MIDI 文件 (通过 Windows MCI Sequencer, 使用系统波表合成器)
// ============================================================================
#include <string>
#include <cstdint>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <vector>
#include <memory>

typedef struct mpv_handle mpv_handle;
typedef struct mpv_render_context mpv_render_context;

/// #3115: 插件卸载/退出前回收 DLL 内后台线程（mpv 退役销毁池串行 terminate_destroy）。
/// 必须先于 FreeLibrary — 否则线程仍在 libmpv/DLL 代码中执行 = use-after-free。
void vpJoinBackgroundThreads(int budgetMs = 3000);

#ifdef _WIN32
class VideoGpuDx11;
#endif

class VideoPlayer {
public:
    VideoPlayer();
    ~VideoPlayer();

    // useDx11=true: create SW render context (for DX11 backend)
    // useDx11=false: create OpenGL render context (for GL backend)
    // standby=true: lighter demuxer + normal-priority render thread (prefetch slot)
    bool init(bool useDx11 = false, bool standby = false);
    void shutdown();

    // #9640 两阶段init — mpv_initialize 在 GPU 高负载(AI推理占满)下可达
    // 18s(声卡枚举/核心初始化被驱动拖), 原单阶段 init 在主线程同步执行 =
    // tryCompletePendingVideo 单帧卡 18s → 窗口忙碌无法操作。拆分:
    //   initBegin  (主线程): 锁+mpv_create+lite-GL ctx+全部options(全部快操作,
    //                        GL ctx 约束部分) + 启动后台线程跑 mpv_initialize
    //   initCoreDone/Failed   : 后台核心状态查询(帧间轮询, 主循环泵消息)
    //   initFinish(主线程): render_context_create(GL current 约束)+observe+
    //                        渲染线程+IMM监听(全快操作)
    // 原 init() = initBegin+等核心+initFinish 的同步包装(预读worker等
    // 后台调用者不受影响; 罕见主线程同步路径同样受益于锁语义)。
    bool initBegin(bool useDx11, bool standby);
    bool initCoreDone() const { return m_coreState.load(std::memory_order_acquire) == 2; }
    bool initCoreFailed() const { return m_coreState.load(std::memory_order_acquire) == 3; }
    bool initFinish();
    /// (#2665) 直通重建慢段统一出口: initFinish所有成功return前消费
    /// m_rebuildPending → loadFile保位置重载(DX11早退路径曾遗漏=切换后永不装载)
    void finishRebuildReload();
    /// #9640 lazy rc创建(渲染线程执行, initFinish DX11路径移交): rc_create的
    /// GL探测在GPU高负载下可达60s, 主线程执行=单帧卡死忙碌; 渲染线程拥有
    /// GL ctx与mpv事件循环, 此处执行主线程零卡顿(首帧自然延后)。
    void createRenderContextInThread();
    /// #9640: rc进行中挂起的加载请求(rc完成后主线程 flush 补发)
    bool hasPendingLoadAfterRc() const { return m_hasPendingLoad; }
    bool rcCreateInFlight() const { return m_rcCreateInRenderThread.load(std::memory_order_acquire); }
    void flushPendingLoadAfterRc();
    // #9640续: 挂起路径校验/过期丢弃 — 补发前校验仍是当前文件, 已切走丢弃
    bool pendingLoadMatches(const char* path) const {
        return m_hasPendingLoad && m_pendingLoadPath == path;
    }
    void dropPendingLoad();
    /// #9652: 纯音频文件判定(扩展名镜像宿主 ImageList::isMusicFile 的
    /// musicExtensions — 插件DLL不链接宿主符号, 增删音频格式须两处同步)。
    /// 纯音频槽 rc 走 SW 纯CPU路径: 零GL零GPU驱动(免lite-GL窗口/gpuInitLock
    /// 排队/GL风暴/rc GL探测), AI满载下音乐照常秒响。
    static bool isAudioOnlyPath(const std::string& path);

    bool loadFile(const std::string& path, double startTime = -1.0,
                  bool startPaused = false, bool hotReload = false);
    bool renderToFBO(unsigned int fbo, int w, int h);
    bool renderToSW(uint8_t* outPixels, int w, int h);
    /// DX11 GPU 硬解直出：渲染线程把帧写进 D3D11 共享纹理，主线程直接采样。
    bool gpuInteropActive() const;
    bool acquireGpuFrame(void** outD3dTex, int* outW, int* outH);
    void releaseGpuFrame();
    /// 零拷贝路径: 返回渲染线程槽位像素指针(不 memcpy)。
    /// 会把调用方传入的 *outW/*outH 作为目标渲染尺寸存给渲染线程, 但成功时
    /// 写回槽位实际宽高(可能因 SW 自适应缩放更小)。须以返回尺寸上传。
    /// 成功后调用方用完像素必须调 releaseSWFrame()。
    /// 指针受 m_mainReading 保护, 渲染线程避让本槽位不会覆写。
    bool acquireNewSWFrame(const uint8_t** outPixels, int* outW, int* outH);
    /// 释放 acquireNewSWFrame 拿到的槽位(归还 m_mainReading)。
    void releaseSWFrame();
    /// (#2654) 新帧发布事件句柄(Windows auto-reset event, 渲染线程 publish 时置位)。
    /// 主循环节流等待它 —— 解码帧一到即醒，不再被固定 sleep 的定时器超调错过帧
    /// (实测 loop=58.2 < 内容到达 60 → shown=59.2 不满帧率)。未初始化返回 nullptr。
    void* frameEventHandle() const { return m_frameEvt; }
    /// (#2654) 是否有已发布但未被主线程消费的帧(与 acquireNewSWFrame/acquireGpuFrame
    /// 的版本门同语义)。主循环据此「有货即渲染、无货才睡」——彻底消除节拍错位漏帧。
    bool hasUnconsumedFrame() const {
        return m_frameVersion.load(std::memory_order_acquire) !=
               m_consumedVersion.load(std::memory_order_acquire);
    }
    /// 复制最新已就绪 SW 帧（不要求“未消费新帧”，暂停时也可用）。
    /// outPixels==nullptr 时只填写 *outW/*outH。
    /// outPixels!=nullptr 时要求 *outW/*outH 与缓冲一致并写入像素。
    /// GPU interop 模式（SW 像素为空）时按需请求渲染线程回读当前
    /// 画目标帧，成功后从回读缓冲拷出（同样做出生证比对）。
    bool copyLatestSW(uint8_t* outPixels, int* outW, int* outH);

    /// promote 秒切校验：主动询问 mpv 当前实际播放的 filename，
    /// 与 m_currentPath 的 basename 比对。不一致说明该实例在待命/降级期间
    /// 内部状态已被别的文件污染（demote 后 keep-on 解码、迟到的 loadfile 等），
    /// 直接放行会把别的文件的帧当作当前文件 publish → 串帧。
    /// 调用方（promoteSlot）据此决定是否强制 reload。
    bool mpvFileMatchesCurrent() const;
    /// 清除实例层的路径状态（promote 校验失败时作废不可信的 path）。
    void clearPathState();

    bool isReady() const {
        if (m_isMidi) return m_midiOutHandle != nullptr;
        // (#2665) wid嵌入模式: 无rc(mpv独立d3d11呈现), 就绪=mpv在
        return m_widEmbed ? (m_mpv != nullptr) : (m_mpvGl != nullptr);
    }
    /// (#2665) wid嵌入模式状态 — 宿主尺寸链路/呈现归属判定用(vp_wid_embed导出)
    bool widEmbed() const { return m_widEmbed; }
    /// (#2665无缝切换) wid呈现接管状态 = 嵌入且画面真上屏 — 宿主呈现链
    /// 交接(DComp/挖洞)据此门控: 旧GL帧冻结显示到vid窗真出帧才交接。
    /// 锚=estimated-vf-fps>0(FILE_LOADED后mpv还要0.3-0.8s渲染链预热+首帧
    /// present, 锚FILE_LOADED=透出黑vid窗=半秒空窗实测铁证d9907行232→399);
    /// 暂停=vf估计保持上次值直接放行; 2s兜底防首次装载即暂停的死锁。
    /// 实现在.cpp(用GetTickCount, 本头文件不依赖windows.h)
    bool widReady() const;
    /// (#2665风主令) 硬件直通进程级默认 — 宿主config(右键菜单·视频控制)经
    /// vp_set_direct_default下发: 1=开 0=关 -1=未下发(回落集显启发式)。
    /// initBegin据此裁定是否wid嵌入; 切换后需重载播放实例(vo/hwdec链不同)才生效。
    static void setDirectDefault(bool on);
    /// (#2665根修) 直通切换=重建播放器走首航路径(异步两阶段: 快段shutdown+
    /// initBegin, 慢段initFinish由宿主主循环状态机续, 完成钩子保位置重载)
    void rebuildPlayerForDirect(bool on);
    /// (#2665无缝切换) 退役=shutdown减销毁 — 保留mpv实例(wid模式vo=gpu继续
    /// 自渲染呈现vid窗=画面持续, GL模式实例休眠), 新实例画面就绪后独立线程
    /// 销毁(make-before-break零空窗零黑帧)
    void retireForRebuild();
    /// (#2665 P1b) wid模式旋转/翻转直通mpv(GPU shader渲染零帧率代价):
    /// video-rotate=用户角度+元数据自动叠加(支持任意角, mpv着色器原生),
    /// video-flip-horizontal=左右翻转。宿主在isVideo&&widEmbed时经
    /// vp_set_transform下达; 新文件装载后自动重发。
    void applyWidTransform(double deg, bool flipH);
    bool hasVideo() const { return m_isMidi ? false : m_hasVideo; }
    bool hasAudio() const { return m_isMidi ? true : m_hasAudio; }
    bool fileChanged() const { return m_fileChanged; }
    bool firstFrameReady() const { return m_isMidi ? false : m_firstFrameReady; }
    /// (#2635) 装载请求在途(已受理未出首帧) — loadfile 受理时置位, 装载完成
    /// (首帧出屏/FILE_LOADED 无视频轨)/失败/stop 时清零。宿主缩略图并发调度
    /// 据此区分「主媒体装载期(让路)」与「无主媒体(CLI --gen-thumb / 看图模式,
    /// 全速)」— 旧判据 available()&&!firstFrameReady() 把后者也判成装载期,
    /// 并发恒 0 导致视频缩略图管线死锁(#2635)。
    bool loadReqPending() const {
        return m_loadReqPending.load(std::memory_order_relaxed) && !m_firstFrameReady;
    }
    /// (#2608) 预热软解→硬解切换是否尚未完成 — promote 抢在此窗口内 unpause
    /// 会被 mpv core 的解码器重建阻塞 ~400ms(首帧后冻结)。宿主据此放弃本次
    /// promote 降级冷加载(实测无冻结)。
    bool warmupHwdecPending() const { return m_warmupHwdecPending.load(std::memory_order_acquire); }
    /// (#2608) 软解切换下发后的解码器重建窗口内(实测360-900ms) — 期间即使
    /// pending 已清(属性已下发) mpv 仍无新帧, promote 秒切同样冻结;
    /// 宿主据此放弃 promote 降级冷加载(整装载, 硬解首帧直出, 实测无冻结)。
    /// 实现见 video_player.cpp(依赖 GetTickCount)。
    bool hwdecSwitchRecent() const;
    /// (#2608) 播放意图 — 外部已要求起播(setPaused(false) / loadFile(startPaused=false))。
    /// 起播后绝不再切 hwdec: mpv 重建解码器期间零新帧 = 用户可见的首帧后冻结。
    bool playIntent() const { return m_playIntent.load(std::memory_order_acquire); }
    bool fileLoaded() const { return m_isMidi ? (m_midiOutHandle != nullptr) : m_fileLoaded; }
    const std::string& currentPath() const { return m_currentPath; }
    /// After promote-from-prefetch: force renderer to pick up new dims/frame.
    /// Does not drop SW frames that were published for the current path (秒切).
    void markFileChanged() { m_fileChanged = true; }
    /// Drop published SW frames so main never blits another file's pixels.
    void invalidatePublishedSW();
    /// Stop the render thread (joins) without issuing mpv stop — used on demote
    /// so a standby slot can no longer publish frames into its triple buffer.
    /// The mpv handle/render ctx stay alive for later loadFile()/restart.
    void pauseRenderThread();
    /// Restart the render thread if it was paused (e.g. re-promote of a previously
    /// demoted slot without reloading). No-op if already running.
    void resumeRenderThread();
    /// Demote-time belt: synchronously issue mpv pause + volume 0 while we hold
    /// m_mpvGate (after pauseRenderThread joins the render thread). The pending
    /// control queue is only drained by the render thread; once it is joined the
    /// queued setPaused(true) never reaches mpv, so the demoted slot's AO keeps
    /// playing the previous file's audio in the background. This directly issues
    /// the pause/mute on the mpv handle to stop audio immediately.
    void applyDemotePauseMute();
    // ── 主线程零阻塞 promote/demote ──
    /// 请求渲染线程在本线程升级 GPU interop（lite→full；GL 上下文属于渲染线程）。
    /// 主线程只置原子请求，零 GL/mpv 操作。升级期间 lite 锁存帧继续经 SW 管线
    /// 显示（无缝），完成后 GPU 帧自动接管。含 vd-lavc-threads 恢复 auto
    /// 与秒切看门狗武装（从 enableHardwareDecode 迁移）。
    void requestGpuUpgrade();
    /// 请求渲染线程在本线程降级 GPU interop（full→lite，关 NV 设备）并自停靠。
    /// 全局 NV 设备时序（video_gpu_dx11）保证「先关后开」。
    void requestGpuDemote();
    /// Ready 预读槽自停靠请求：首帧锁存完成后渲染线程自行退出循环（保留已
    /// 发布帧），主线程后续 parkRenderThreadKeepFrames/promote 的 join≈0。
    void requestRenderPark();
    /// 清除自停靠请求（promote/loadFile 重新拉起线程前由 startRenderThread 自动做）。
    void clearRenderPark() { m_parkReq.store(false, std::memory_order_release); }
    /// 停渲染线程（若仍在跑）但**不作废已发布 SW 帧** — promote 秒切时
    /// 主线程立即显示锁存首帧，GPU 升级在渲染线程后台完成后无缝接管。
    /// Ready 槽通常已自停靠（join≈0）。
    void parkRenderThreadKeepFrames();
    /// 渲染线程当前是否在跑（自停靠后为 false）。
    bool renderThreadRunning() const { return m_renderThreadRunning.load(std::memory_order_acquire); }
    /// Playback vs prefetch demuxer budget (applies to the next opened file).
    void setDemuxerProfile(bool playback);
    /// Promote/demote between playback and prefetch slot (priority + demuxer).
    /// adjustDemuxer=false：仅改线程优先级（一般应同时缩 demux，避免多槽堆内存）。
    void setStandbyMode(bool standby, bool adjustDemuxer = true);
    bool standbyMode() const { return m_standby; }
    /// (#2608) 预读槽视频装载钉 ao=null（池槽永不碰 wasapi——慢音频机上预读
    /// AO 与活跃播放 AO 并发争用会饿死播放时钟）；on=false 恢复原 AO 值。
    /// 幂等；音乐预读勿钉（晋升即有声）。
    void setStandbyAudioNull(bool on);
    /// (#2608) 当前是否处于钉null状态（worker据此登记延迟预恢复）
    bool audioNulled() const { return m_aoNulled; }
    /// (#2608) IMM声卡监听延迟启动 — 本机 IMM 初始化实测 ~427ms，promote/
    /// 冷加载主线程同步跑卡帧；置pending由 prefetch worker 后台执行。
    void deferAudioWatchStart() {
        m_watchStartPending.store(true, std::memory_order_release);
    }
    bool audioWatchStartPending() const {
        return m_watchStartPending.load(std::memory_order_acquire);
    }
    void tryStartDeferredAudioWatch() {
        if (!m_watchStartPending.exchange(false, std::memory_order_acq_rel)) return;
        if (m_standby || m_devEnum || !m_mpv) return;
        startAudioDeviceWatch();
    }
    /// 播放槽切回硬件解码（standby 创建时无 GPU/hwdec=no；晋升后调用）。
    void enableHardwareDecode();
    /// 按当前渲染模式设置 video-rotate —— SW 渲染上下文（预读槽/互操作
    /// 失败回退）强制 no（libmpv SW 渲染 ±90° 旋转视频会崩溃）；GL 互操作设 0
    /// （叠加语义 0 = 等价 mpv 默认"跟随元数据"，旋转方向正确）。
    void applyRotateForPlayback();
#ifdef _WIN32
    void destroyGpuInterop();
    /// NV-DX interop GL 队列楔死检测（渲染线程置位，主线程消费）。
    /// 触发条件：end() 连续 20 次"双 fence 超时"（12+40ms 全败）= GL 上下文
    /// 命令队列被驱动永久楔死（4K 实测：围栏永不信号，画面冻在第1帧，
    /// watchdog frame-step/loadfile replace 均无法自救）。
    bool gpuWedgeTripped() const { return m_gpuWedgeTripped.load(std::memory_order_acquire); }
    /// 主线程执行的自恢复：停渲染线程 → 拆 interop（销毁楔死 GL 上下文）
    /// → 重建 SW 渲染上下文 → 武装发布看门狗 → 拉起渲染线程。mpv 通常直接
    /// 续播（位置连续）；若 ctx 重建后不推帧（已知行为），看门狗
    /// frame-step/loadfile replace 兜底（位置回 0 重播）。
    /// NV-DX 模式楔死时同时毒化本会话（g_nvDxPoisoned），后续不再尝试 NV-DX。
    void recoverFromGpuWedge();
#endif

    /// 估算本实例占用（不调用 mpv API，避免与渲染线程死锁）
    size_t estimateMemoryBytes() const;
    /// 由渲染线程刷新解码器/缓存占用缓存（可调 mpv）
    void refreshMemoryEstimateFromMpv();
    /// 初始化时测得的空实例基线（含 libmpv/render）
    size_t baseOverheadBytes() const { return m_baseOverheadBytes; }

    /// 显示尺寸：元数据旋转 90/270 时宽高对调。
    /// 主程序窗口尺寸/显示/截帧逻辑应使用此尺寸；GPU 路径共享纹理与发布帧
    /// 尺寸一致采用显示尺寸（mpv GL 渲染把转正内容完整填充目标 FBO）。
    int frameW() const;
    int frameH() const;

    void setVolume(int vol);
    int volume() const { return m_volume; }
    /// 清除加载静音/输出静音并排队写入 mpv（渲染线程执行，避免跨线程崩/丢声）
    void applyVolumeNow(int vol);
    /// 降级槽静音但不改用户音量记忆（勿 setVolume(0)）
    void setOutputMuted(bool muted);

    void seek(double seconds);
    void seekRelative(double delta);

    void setSpeed(double speed);
    double speed() const { return m_speed; }

    void togglePause();
    void setPaused(bool paused);
    bool isPaused() const { return m_paused; }

    /// 停止播放并释放当前文件 (mpv "stop" 或 MCI "close")
    void stop();

    /// 当前是否 MIDI 播放模式 (MCI)
    bool isMidiMode() const { return m_isMidi; }

    /// MIDI 模式周期性状态轮询: 处理EOF检测+循环重播
    /// 由插件 update 回调调用 (每帧)
    void pollMidiState();

    double duration() const { return m_duration; }
    double position() const;

    /// mpv estimated-vf-fps：视频实际渲染帧率估计（含掉帧影响的真实显示节奏）。
    /// 0 = 尚无估计（文件未加载/纯音频）。暂停时保持上次估计值。
    double estimatedVfFps() const { return m_estVfFps.load(std::memory_order_relaxed); }

    /// mpv container-fps：容器标称帧率（稳定，不含解码掉帧）。0 = 未知。
    /// 主循环mediaMode节流封顶取值源(#2654) — 用稳定内容帧率封顶，
    /// 解码抖动期不再把显示帧率锁到解码低谷。
    double containerFps() const { return m_containerFps.load(std::memory_order_relaxed); }

    void setLoop(bool loop);
    bool loop() const { return m_loop; }
    // eofReached: MIDI模式下使用缓存状态(由pollMidiState更新), 不直接查MCI避免阻塞
    bool eofReached() const {
        if (m_isMidi) return m_eofReached;
        return m_eofReached;
    }

    bool open(const std::string& path) { if (!init()) return false; return loadFile(path); }
    void close() { }
    bool isOpen() const { return m_widEmbed ? (m_mpv != nullptr) : (m_mpvGl != nullptr); }
    void resize(int, int, int, int) {}
    // (#2665) wid嵌入模式启用 — 请求mpv以vo=gpu(d3d11)+wid独立呈现到指定
    // 窗口(全GPU零拷贝)。仅置原子标志(任意线程安全), wid/vo/gpu-api/hwdec
    // 属性由渲染线程wid事件泵首航下发(该线程=mpv独占线程, 免锁竞争)。
    // 须在loadFile前调用。幂等。
    void enableWidEmbed(void* hwnd);
    // (#2665) wid属性一次性下发 — 渲染线程wid事件泵消费m_widHwndReq
    void widApplyPending();
    // (#3491) 软件首帧升级gpu硬解 — vo=csw首帧早出图后宿主设备就绪切gpu(一次性)
    void widUpgradeToGpu();
    // (#2665) wid失败回退GL管线(vo=libmpv+rc重建+保位置补发) — 下发失败/装载看门狗共用
    void widFallbackToGl(const char* why);
    // (#2665) wid模式每秒性能诊断(time-pos/vf-fps/hwdec), 渲染线程事件泵调用
    void widDiagTick();
    // (#2665) wid视频窗跟随主窗视频区域(节流50ms+矩形去抖), 渲染线程事件泵调用
    void widSyncWindow();

    // Track list
    int trackCount();
    bool trackInfo(int idx, char* type, int type_sz, int* id,
                   char* title, int title_sz, char* lang, int lang_sz, bool* selected);

    void setSid(int id);
    int  getSid();
    void setAid(int id);
    int  getAid();

    // 音乐封面走 display override 时关闭视频轨，停止 album-art 解码/SW 渲染抢 GPU
    void setVideoEnabled(bool enabled);
    bool videoEnabled() const { return m_videoEnabled; }

    // Audio channels
    int getAudioChannels();
    void setAudioChannels(const char* mode);
    std::string getAudioChannelMode();

    // Audio balance (stereo pan): -1.0 (full left) ~ +1.0 (full right), 0.0 = center
    void setAudioBalance(float balance);
    float getAudioBalance();

    // Equalizer: set firequalizer filter with bands (freqs Hz, gains dB, count bands)
    // count=0 clears the filter
    void setEqualizer(const float* freqs, const float* gains, int count);

    // VR stereo mode: 把 VR 分屏视频还原为单眼正常2D画面（mpv vf 滤镜链）
    // mode: 0=关 1/3/5=SBS平面/鱼眼/全景 2/4/6=TB — 立体分离在此, 反畸变+视角
    // 旋转在 fcc 渲染端 GPU shader(正规VR眼镜管线), 插件不涉及视角。
    void setStereoMode(int mode);
    int stereoMode() const { return m_stereoMode; }

    // Internal: queue an af filter chain update for the render thread
    void queueAfFilter(const std::string& filter);

    // Metadata: get lyrics from embedded metadata tags
    std::string getLyricsMetadata();

    // Probe duration via temporary demux-only libmpv (no external processes).
    // Safe to call from worker threads; does not touch any VideoPlayer instance.
    static double probeDuration(const std::string& path);
    // Extract one video frame via pooled SW libmpv (reused instances; no ffmpeg)
    static bool extractVideoThumb(const std::string& path, int maxDim,
                                  std::vector<uint8_t>& outRgba,
                                  int& outW, int& outH, int& outOrigW, int& outOrigH,
                                  double seekTime = -1.0);

    // IMMNotificationClient 回调入口（任意线程）
    void notifyAudioDeviceChanged();

    // ---- MIDI 播放模式 (midiOut API, 完全替代 MCI Sequencer) ----
    // 使用 midiOutOpen + midiOutShortMsg 播放，不依赖 MCI，不阻塞
    bool m_isMidi = false;
    bool m_midiPaused = false;
    double m_midiPausePos = 0;
    bool m_midiLoop = false;
    double m_midiDuration = 0;         // MIDI 时长（秒）

    // midiOut 播放器状态
    void* m_midiOutHandle = nullptr;   // HMIDIOUT (void* 避免头文件依赖)
    std::vector<uint32_t> m_midiEvents; // 预编码的MIDI事件（时间戳+消息交替存储）
    // 格式: [time_ms_lo, time_ms_hi, midi_msg_lo, midi_msg_hi, ...]
    // 实际用 double timeSec + DWORD msg 对
    struct PlayEvent { double timeSec; uint32_t msg; };
    std::vector<PlayEvent> m_midiPlayEvents;
    size_t m_midiPlayIdx = 0;          // 当前播放位置（事件索引）
    double m_midiStartTime = 0;        // 播放开始的时间戳（用于计算position）
    double m_midiSeekOffset = 0;       // seek偏移量
    int m_midiVolume = 30;             // MIDI音量 (0-100, 映射到所有通道)

    // MIDI 工作线程（播放线程）
    std::thread m_midiThread;
    std::mutex m_midiMutex;
    std::condition_variable m_midiCv;
    bool m_midiThreadRun = true;
    std::atomic<bool> m_midiPlaying{false};
    std::atomic<double> m_midiResultPos{0};
    std::atomic<bool> m_midiStopReq{false};
    std::atomic<bool> m_midiPauseReq{false};
    std::atomic<bool> m_midiStopped{true}; // 播放线程已确认停止
    std::atomic<uint32_t> m_midiEpoch{0};  // 每次 playFrom/seek 递增，用于中断旧播放循环

    // MIDI 操作接口
    void midiThreadFunc();
    bool midiOpenDevice(const std::string& path, double startTime, bool startPaused);
    void midiCloseDevice();
    void midiPlayEventsFrom(double startTime);
    void midiApplyVolume(int volPct);
    double midiQueryPos() const;

private:
    bool m_hasVideo = false;
    bool m_hasAudio = false;
    bool m_videoEnabled = true;
    bool m_loop = false;
    bool m_fileChanged = false;
    bool m_fileLoaded = false;
    bool m_firstFrameReady = false;
    bool m_videoReconfigured = false;
    bool m_useDx11 = false;
    bool m_gpuInterop = false;
    bool m_hwdecLogged = false;
    // (#2665) wid嵌入模式 — mpv以vo=gpu(d3d11)+wid独立呈现到指定窗口,
    // 全GPU零拷贝(硬解d3d11va), 绕开GL interop(Intel楔死)与SW渲染(CPU瓶颈)
    // 两条渲染管线。渲染线程退化为事件泵(无rc无渲染)。
    bool m_widEmbed = false;
    std::atomic<void*> m_widHwndReq{ nullptr };   // 待下发的wid窗口(渲染线程消费后清零)
    uint32_t m_widDiagLastMs = 0;                 // (#2665) wid诊断节流
    int32_t m_widRectLast[4] = { 0, 0, 0, 0 };    // (#2665) 上次同步的屏幕矩形(x,y,w,h)，去抖(int32_t=LONG, 免windows.h依赖); 动画期每拍跟随(禁时间节流,见widSyncWindow)
    double m_widRotDeg = 0.0;                     // (#2665 P1b) 宿主用户旋转角(度,支持任意角), FILE_LOADED后重发mpv
    bool m_widFlipH = false;                      // (#2665 P1b) 宿主左右翻转状态
    bool m_widTransPending = false;               // (#2665) 旋转在途: mpv未应用前vid窗不动(一步到位门)
    unsigned long m_widTransT0 = 0;               // (#2665) 旋转命令时刻(GetTickCount, DWORD同义), 300ms超时兜底放行; 本头文件不依赖windows.h故用unsigned long
    unsigned long m_widLoadT0 = 0;                 // (#2665) wid装载看门狗: loadfile发出时刻(渲染线程), FILE_LOADED清零; 超时=vo死锁, 回退GL管线
    bool m_widHidePending = false;                 // (#2665) 关直通延迟隐藏vid窗: 等宿主首帧(m_firstFrameReady)再SW_HIDE, 3s兜底
    unsigned long m_widHideT0 = 0;                 // (#2665) 延迟隐藏计时起点
    bool m_rebuildPending = false;                 // (#2665) 直通重建异步慢段待办: initFinish尾部loadFile保位置
    std::string m_rebuildPath;                     // (#2665) 重建保位置重载路径
    double m_rebuildPos = 0.0;                     // (#2665) 重建保存的播放位置
    bool m_rebuildPaused = false;                  // (#2665) 重建保存的暂停态
    unsigned long m_widLoadDoneMs = 0;             // (#2665无缝) FILE_LOADED时刻(widReady 2s兜底用), loadFile清零
    unsigned long m_firstReadyMs = 0;              // (#2665无缝) GL首帧ready时刻(退役销毁/vid窗退场等场景上屏后执行)
    unsigned long m_widSettleT0 = 0;               // (#3491) widReady起1s沉降窗起点(GetTickCount): 窗内每帧重assert vid窗位置+FRAMECHANGED, 治DWM对新SHOW窗惰性合成致偶发无画面(缩放才出图); loadFile/enableWidEmbed清零
    bool m_widSoftFirst = false;                   // (#3491) wid软件首帧态: vo=csw+hwdec=no免mpv建D3D设备首帧快出, 宿主设备就绪后widUpgradeToGpu切gpu硬解(压掉Intel D3D11CreateDevice~2.7s对首帧阻塞)

#ifdef _WIN32
    std::unique_ptr<VideoGpuDx11> m_gpu;
#endif
    // 防「被跳过的视频帧后插在另外两个视频之间」：mpv 的渲染上下文在 loadfile 之后
    // 仍可能短暂持有上一文件 B 的解码帧纹理。FILE_LOADED + filename 检查都通过，
    // 但 mpv_render_context_render 返回的 RGBA 实际是 B 的像素 → 渲染线程用 D 的
    // epoch 把 B 像素 publish 出去 → D→E 切换时 B 帧闪现。
    // 真正可靠的硬门是「新文件的首个 VIDEO_RECONFIG 事件」：B 的 keep-open teardown
    // reconfig 在 loadFile 的 stopRenderThread 前已发生（或被 pre-loadfile drain
    // 吃掉），新渲染线程随后接收到的 VIDEO_RECONFIG 必然属于新文件。
    // std::atomic 必须：loadFile 在主线程（持 m_mpvGate）写 false，渲染线程在
    // processMpvEvents 写 true、在 publish 前置条件读。即便 gate 已 join 渲染线程，
    // C++ 内存模型下 plain bool 跨线程读写是 UB，编译器/CPU 可重排或缓存旧值，
    // 导致 gate 在部分交错下失效 → 串帧残留。acq/rel 序保证可见性与顺序。
    std::atomic<bool> m_sawFirstReconfigAfterLoad{false};

    // (#2635) 装载请求在途标志 — loadfile 受理(含 lazy-rc 挂起受理)时置位;
    // 装载完成(首帧出屏 / FILE_LOADED 判定无视频帧产出=纯音乐)/loadfile 失败/
    // END_FILE(ERROR)/stop/挂起丢弃时清零。atomic 必须: 主线程(持 gate)写,
    // 宿主 thumbWorker 线程无锁读(并发档位调度)。见 loadReqPending()。
    std::atomic<bool> m_loadReqPending{false};

    // 当前已写入 mpv 的 video-rotate 属性值（-1=no 不旋转，0=跟随元数据）。
    // SW 渲染上下文（预读槽/GPU互操作失败回退）必须恒为 no —— libmpv 0.41-dev
    // 的 SW 渲染路径渲染"需要旋转"的帧（±90° 元数据或显式角度）会读无效地址
    // 崩溃（多解码线程连环 AV，实测 H264/HEVC 8/10bit 全崩）。GL 渲染无此问题，
    // video-rotate=0 与 mpv 默认行为等价（旋转方向正确）。
    // 初始 -1 与 init() 中无条件设置的 video-rotate=no 保持一致。
    std::atomic<int> m_appliedRotate{-1};
    // mpv estimated-vf-fps 缓存（信息栏在视频模式显示视频实际帧率，
    // 而非主循环迭代率 —— 主循环无新帧时快速空转，5000+fps 对用户无意义）。
    std::atomic<double> m_estVfFps{0.0};

    // promote 秒切（SW→GL 上下文热切换，不 loadfile replace）看门狗。
    // tryEnableGpuInterop 切 GL 时记录基线；渲染线程监测 GPU 帧发布：
    //   350ms 无发布 → frame-step 强制一帧（暂停态 mpv 可能不推 UPDATE_FRAME）；
    //   1000ms 仍无 → 回退旧 loadfile replace 行为兜底（防 4K 黑屏回归）。
    std::atomic<uint32_t> m_glSwitchT0Ms{0};     // GL 切换时刻 tick(0=无监视)
    std::atomic<uint32_t> m_glAssertUntilMs{0};  // frame-step 步进断言窗口截止tick(0=关)
    std::atomic<uint64_t> m_gpuPubCount{0};      // GPU 帧发布计数(渲染线程递增)
    std::atomic<uint64_t> m_glPubAtSwitch{0};    // 切换时的发布计数基线
    std::atomic<int> m_glKickStage{0};           // 0=未踢 1=已frame-step 2=已回退replace

    // (#2608) 第一帧卡顿逐帧追踪: FILE_LOADED 重开窗口, 发布点逐帧记录150帧
    // (dt=距上帧间隔, tp=time-pos, 缓冲暂停=paused-for-cache); 卡顿=dt>50ms 直接可见
    std::atomic<int> m_tlTraceN{-1};             // -1=未启用/已结束, 0..149=记录窗口
    std::atomic<uint32_t> m_tlTraceLastMs{0};    // 上一记录帧tick
    // (#2608) 软解→硬解切换下发时刻(0=从未切换): 解码器重建窗口内 promote 冻结
    std::atomic<uint32_t> m_hwdecSwitchTickMs{0};
    // (#2608) 播放意图 — loadFile(startPaused=false)/setPaused(false) 置位,
    // 每次 loadFile 按暂停意图重置。起播后渲染线程放弃硬解切换(免重建冻结),
    // 推迟到换文件时(无文件无播放)前置切换。
    std::atomic<bool> m_playIntent{false};
    // (#2608) 设备就绪时刻(延迟切换窗口起点, 0=未武装): 窗口内等起播意图
    std::atomic<uint32_t> m_hwdecSwitchArmMs{0};
    // (#2608) 本实例当前以"预热软解"跑(启动预热降级 SW rc 时置位): 换文件时
    // 无播放状态下前置切回硬解, 之后清位; AV1 无硬解能力时同样清位(保持软解)
    std::atomic<bool> m_hwdecWarmupSoft{false};
    // (#2635) 起播等首帧: 预热软解槽起播时已切回硬解+seek冲洗, unpause 延迟
    // 到 decoder 定型后的第一个新帧发布(渲染线程放行) — 首帧出现即流畅播放,
    // 消灭"第一帧显示后隔几百 ms 才开始播"的 decoder 重建停顿。deadline 兜底。
    std::atomic<bool> m_holdUnpauseTillFirstFrame{false};
    std::atomic<uint32_t> m_holdUnpauseDeadlineMs{0};

    // #9668 首帧看门狗 — 视频轨"硬解假死"运行期自适应。根因: hwdec 为显式
    // 列表(nvdec-copy,d3d11va-copy)时，若该 codec 在本机无可用 hwdevice
    // (NVDEC 无 AV1 / mpv d3d11 hwdevice init 失败)，lavc 逐帧 decode 报错
    // 且永不产出帧 → 视频轨零发布(pos=0/无画面)，而音频时钟独立照播。
    // 策略: 仅当"播放意图 + 视频参数就绪"连续 8s 零帧发布时，实测判定该
    // codec 硬解假死 → hwdec=no + replace 重载(软解)。
    // (#2573 注: hwdec-codec 选项在本 libmpv 不存在, 旧"排除表"从未生效)
    // 硬解健康的机器首帧秒出即解除武装、配置零改动 → 不影响通用性。
    std::atomic<uint32_t> m_firstFrameT0Ms{0};   // 武装起点tick(0=未武装)
    std::atomic<uint64_t> m_firstFramePubAt{0};  // 武装时发布计数基线
    std::atomic<bool> m_firstFrameDone{false};   // 本文件已做过自适应(防循环)

    // #9668 首帧看门狗接口（渲染线程调用；武装条件在 tick 内自判）
    void firstFrameWatchTick(uint32_t nowMs);

    // GL 队列楔死检测 — 渲染线程连续 20 次双 fence 超时后置位并停靠
    // （Sleep 等待），主线程 vp_acquire_gpu_frame 每帧检查并执行
    // recoverFromGpuWedge()（拆 interop 换 SW 渲染上下文）。
    std::atomic<bool> m_gpuWedgeTripped{false};
    // #2540 GL render 性能自适应 — EMA 持续超 30fps 预算(25ms)时主动降级
    // SW(复用楔死恢复通道, 干净重建非异常路径): Intel GL 驱动 4K 渲染实测
    // 55-87ms = 帧发布退化 1-3fps 幻灯片; SW 路径(硬解 copy+CPU 转换+
    // 1080p 封顶 GPU 放大)同机 28-30fps 流畅。EMA 判定避免单帧抖动误触发。
    double m_glRenderMsEma = -1.0;
    int m_glRenderN = 0;
    // SW 自恢复后首帧发布确认日志一次性标志（recoverFromGpuWedge 置位，
    // 公共发布点消费并打日志，证明渲染管线真正恢复）。
    std::atomic<bool> m_swRecoveryArmed{false};

    int m_frameW = 0;
    int m_frameH = 0;
    // 视频元数据旋转角度（video-params/rotate，0/90/180/270；无视频轨=0）。
    // 仅在渲染线程 VIDEO_RECONFIG 时读取（只读属性，无写反馈循环）。
    // frameW()/frameH() 据此返回显示尺寸（90/270 时对调宽高）。
    std::atomic<int> m_displayRotate{0};
    // (#2665) 元数据旋转=mpv总rotate-用户video-rotate: wid期宿主几何互换只认它
    std::atomic<int> m_metaRotate{0};
    double m_duration = 0;
    double m_position = 0;
    double m_speed = 1.0;
    int m_volume = 30;
    double m_pendingSeek = -1.0;
    bool m_paused = false;
    bool m_pendingPause = false;
    bool m_eofReached = false;
    // loadFile 期间临时把 volume 置 0，避免 keep-open 旧文件解暂停 / AO 重配时爆音
    bool m_volumeMutedForLoad = false;
    bool m_outputMuted = false; // 降级待命：输出静音，保留 m_volume
    bool m_standby = false;
    bool m_aoNulled = false;         // (#2608) 预读钉 ao=null 生效中
    std::string m_aoRestore;         // 钉 null 前的原 ao 值(""=auto)
    std::atomic<bool> m_watchStartPending{false};  // (#2608) IMM延迟启动待办
    size_t m_demuxBudgetBytes = 0; // 由 setDemuxerProfile / init 按空闲内存动态填
    // 待应用到 mpv 的 demux 档（避免 promote 时 stop/join 渲染线程）
    std::atomic<int> m_pendingDemuxPlayback{-1}; // -1=无；0=待命；1=播放
    std::atomic<size_t> m_pendingDemuxMax{0};
    std::atomic<size_t> m_pendingDemuxBack{0};
    std::string m_currentPath;
    // 由渲染线程在 FILE_LOADED 中写入，与 m_currentPath 一同作为 publish 前最后一道
    // belt-and-suspenders 校验。mpv 的 START_FILE/END_FILE/FILE_LOADED 均为
    // notification（reply_userdata 恒为 0），不能用 tag 区分新旧文件；防邻居帧
    // 的真正屏障是 loadFile 中 stopRenderThread+invalidatePublishedSW（bump
    // pathEpoch）+ renderer 纹理按 currentSource 作废。
    std::string m_loadedPath;
    size_t m_baseOverheadBytes = 0; // init 前后工作集差值
    // 由渲染线程更新；主线程只读，禁止在此路径调 mpv_get_property（会死锁）
    std::atomic<size_t> m_cachedDecMem{0};
    std::atomic<size_t> m_cachedDemuxBytes{0};
    // 跨线程控制：仅渲染线程（或已停渲染线程时）写 mpv
    std::atomic<int> m_pendingVolume{-1};   // -1=无；0..100=写入 mpv
    std::atomic<int> m_pendingPauseCmd{-1}; // -1=无；0=播；1=暂停
    // (#2431) 外部暂停意图序列号 — setPaused 每次递增; loadFile 受理挂起时
    // 快照, 补发(hotReload)时对比: 不一致=受理~补发窗口内外部已介入
    // (如启动先行预热的 tryPromote setPaused(false) 起播), 补发不得用
    // 受理时的旧暂停意图覆盖外部最新意图(m_pendingPauseCmd 会被渲染线程
    // 消费归-1, 不能作判据)。
    std::atomic<uint64_t> m_pauseReqSeq{0};
    uint64_t m_pendingLoadPauseSeq = 0;
    std::atomic<bool> m_pendingStop{false};
    std::atomic<int> m_pendingLoop{-1};         // -1=无；0=no；1=inf
    std::atomic<int> m_pendingSpeedMilli{-1};   // -1=无；否则 speed*1000
    std::atomic<int> m_pendingSeekAbsMs{-1};    // -1=无；>=0 绝对毫秒
    std::atomic<int> m_pendingSeekRelMs{0};
    std::atomic<bool> m_hasPendingSeekRel{false};
    // EQ + pan 滤镜：通过渲染线程安全应用 af 滤镜链
    // 注意：该 mpv 版本不支持 af-add/af-remove 命令，必须用 mpv_set_property("af") 
    // 设置整个滤镜链。pan 和 eq 组合在同一个 lavfi 图中（逗号分隔）。
    std::mutex m_eqMutex;
    std::string m_pendingAfFilter;  // 待应用的完整 af 滤镜链字符串（空=无pending）
    bool m_afPending = false;
    float m_balance = 0.0f;  // 缓存当前 balance 值供 getAudioBalance 返回
    bool m_eqActive = false;  // 当前是否有 EQ 增益非零（决定是否加 firequalizer）
    std::string m_lastEqGains;  // 最后设置的 EQ gains（用于文件加载后重新应用，格式 "31,3;62,2;..."）
    // VR 立体模式: 视频滤镜链(vf)与 af 同模式 — pending + 渲染线程安全应用
    // 该 mpv 版本同样只支持 mpv_set_property("vf") 整链设置。
    std::string m_pendingVfFilter;  // 待应用的完整 vf 滤镜链字符串（空=无pending）
    bool m_vfPending = false;
    int m_stereoMode = 0;  // 当前VR立体模式（0=关, 1..6 见 setStereoMode）
    // 滤镜输出尺寸（mpv dwidth/dheight, 0=未知; VR模式 frameW/H 用它覆写源尺寸,
    // 否则单眼镜像帧被按源比例拉进显示矩形 → 画面横向拉伸）
    std::atomic<int> m_vfOutW{0};
    std::atomic<int> m_vfOutH{0};

    void flushPendingControls();
    void flushPendingDemuxer();
    void reapplyAudioFilters();
    void reapplyVideoFilters();
    /// #9652: rc类型相关的mpv options(hwdec/gpu-api/video-rotate/SW轻量缩放族)
    /// — 从initBegin移至rc创建点下发(此前由lite-GL是否建成决定分支, 现由
    /// 媒体类型裁定)。profile: 2=GL(nvdec-copy+opengl) 1=SW完整(auto-copy+
    /// 轻量缩放, 音频/强制SW对照) 0=SW最小(rc GL失败回退: 仅hwdec+rotate,
    /// 保持旧回退观感)。调用点恒在rc_create之前、loadfile之前(挂起补发
    /// 机制保证loadfile晚于rc, video-rotate须先于任何首帧渲染)。
    void applyMpvOptionsForRc(int profile);
    /// #9652: rc创建公共尾(update callback+BLOCK_FOR_TARGET_TIME+observes+
    /// 日志订阅+播放槽IMM监听+m_rcCreateInRenderThread落闸) — SW/GL两路共用。
    void finishRcCommon();
    void queueVfFilter(const std::string& filter);
    void queueMpvVolume(int mpvVol);
    /// 渲染线程未跑时立即 flush；否则等渲染线程消费
    void kickPendingControls();
    /// 构建完整 af 滤镜链（pan + firequalizer 组合），空串=无滤镜
    std::string buildAfFilterString();
    /// 构建 VR 立体 vf 滤镜链（stereo3d 立体分离 + v360 投影重映射），空串=无滤镜
    std::string buildVfFilterString();
    /// 停渲染线程期间独占 mpv（防主线程/预读/插件线程并发 join）
    std::mutex m_mpvGate;
    /// init 互斥：异步 media::init（后台线程）与罕见同步路径
    /// （imageOpsPlayFrameAudio / tryAutoPlayFcpAudio）并发调用 init() 时，
    /// 串行化 mpv_create + option 批设置 + mpv_initialize（无此锁则双 mpv 实例
    /// 泄漏 + h->inited 状态错乱）。锁内初始化耗时 ~330ms，罕见路径阻塞可接受。
    std::mutex m_initMu;
    // #9640 两阶段init状态: 0=未启动 1=后台mpv_initialize进行 2=成功 3=失败
    // (后台线程仅 mpv_initialize 一项; 失败清理/收尾全在主线程 initFinish)
    std::atomic<int> m_coreState{0};
    std::thread m_coreThread;      // 后台 mpv_initialize 线程(shutdown join)
    int m_coreInitErr = 0;         // 后台 mpv_initialize 错误码(state==3有效)
    bool m_finishCalled = false;   // initFinish 已成功(幂等保护)
    size_t m_wsBeforeInit = 0;     // initBegin 时工作集(overhead 跨两阶段计算)
    bool m_aoDeadAtLoad = false;   // #9640 FILE_LOADED时AO死快照(音频链挂null, 恢复后须强制reload+aid cycle)
    std::atomic<bool> m_rcCreateInRenderThread{false};  // #9640 lazy rc移交标志(渲染线程消费)
    std::atomic<bool> m_rcFailed{false};                // lazy rc创建失败(诊断)
    // #9652: rc类型需求 — 0=未决(等首个loadFile按媒体类型裁定), 1=SW(纯音频/
    // 强制SW对照, 零GL零驱动), 2=GL(视频)。loadFile(持gate主线程)写,
    // 渲染线程createRenderContextInThread读。音频全程不碰GPU驱动: 免锁排队/
    // 免GL风暴/免lite-GL窗口/rc_create纯CPU毫秒级 → 秒响, 且不再与粒子worker
    // 的shader编译在NV驱动全局锁上互踩(双卡实测GL全落AI满载4090D, 显示器
    // 路由无效, 驱动616.92无WGL选卡API, 唯一出路=按需绕开GL)。
    std::atomic<int> m_rcModeReq{0};
    // 当前rc实际类型(false=SW, true=GL)。渲染线程在rc创建/重建完成点写入;
    // loadFile用它判断是否需要类型变更重建(SW↔GL, 槽复用载不同媒体时)。
    std::atomic<bool> m_rcIsGl{false};
    // GL rc可达性(粘滞): lite-GL不可建(平台/env/驱动失败)或GL rc_create失败
    // 后置false, 本槽永走SW(loadFile裁定want时塌缩为SW, 防GL不可达下
    // 「want=GL≠rcIsGl=SW」重建死循环)。等价旧「init时lite建不成→槽恒SW」。
    std::atomic<bool> m_rcGlAttainable{true};
    // #9640: rc进行中的挂起加载 — loadfile命令会被 rc_create 的 mpv 内部锁
    // 阻塞(实测28s), 挂起请求由主线程(tryCompletePendingVideo轮询)在rc完成后补发
    bool m_hasPendingLoad = false;
    std::string m_pendingLoadPath;
    double m_pendingLoadStart = -1.0;
    bool m_pendingLoadPaused = false;

    mpv_handle* m_mpv = nullptr;
    mpv_render_context* m_mpvGl = nullptr;
    std::atomic<bool> m_needRender{false};

    // ── Async SW rendering (DX11 path) ──
    // Dedicated render thread owns mpv_render_context for SW rendering.
    // Triple-buffered: render thread → ready buffer → main thread upload.
    // Main thread never blocks on mpv_render_context_render.
    struct FrameBuf {
        std::vector<uint8_t> pixels;
        int w = 0, h = 0;
        // 帧出生证：render 线程在 publish 时写入「本像素已通过全部闸门、
        // 与 mpv filename 一致」的那个路径。主线程读出后直接与期望路径比对，
        // 不匹配则丢弃。这是 epoch / loadedPath / sawFirstReconfig 等多重
        // 间接推断之后的最终硬门：像素自身记录它属于哪个文件。
        // 空 = 未渲染过 / 已 invalidate。
        std::string path;
    };
    FrameBuf m_frames[3];                          // Triple buffer
    std::atomic<int> m_latestReady{-1};             // Index of latest ready frame (-1=none)
    std::atomic<int> m_mainReading{-1};             // Buffer index main thread is reading
    std::atomic<int> m_renderIdx{0};                // Buffer index render thread writes to
    std::atomic<uint64_t> m_frameVersion{0};        // Incremented each time a new frame is published
    std::atomic<uint64_t> m_consumedVersion{0};     // Last version consumed by main thread
    // pathEpoch bumps on path change/stop; only frames published under the same epoch are blit-able
    std::atomic<uint64_t> m_pathEpoch{1};
    std::atomic<uint64_t> m_readyEpoch{0};          // Epoch of frame at m_latestReady (0=none)
    std::atomic<int> m_asyncRenderW{0};             // Desired render width
    std::atomic<int> m_asyncRenderH{0};             // Desired render height
    std::atomic<double> m_containerFps{0.0};        // container-fps(0=未知)
    // (#2560 清晰度优先) SW渲染缩放因子恒 100% — 原为发布率驱动的自适应
    // 降分辨率(0.75^n 速降至 35%, 4K 播放几秒后自动变模糊), 风主令移除:
    // SW 渲染能力不足时以跳帧保清晰度。成员保留供诊断打印, 值不再变更。
    float m_swScale = 1.0f;                         // 当前渲染缩放因子(恒1.0)
    bool m_swRateArmed = false;                     // 热身完成
    double m_swRateStartT = 0.0;                    // 热身起点
    double m_swRateT0 = 0.0;                        // 本评估窗口起点
    uint64_t m_swRateFrames0 = 0;                   // 窗口起始版本号
    // 诊断: 单帧 SW 渲染耗时累计(仅渲染线程)
    double m_swRenderMsSum = 0.0;
    uint64_t m_swRenderCount = 0;
    double m_swLastRenderT = 0.0;                  // 上次render结束时刻(ms)
    double m_swGapMsSum = 0.0;                     // render间隔(空闲)累计ms
    uint64_t m_swGapCount = 0;
    bool m_swCapHinted = false;                    // 已提示过硬件能力不足(每文件一次)
    // #9708: seek/暂停期发布率骤降是管线flush固有现象而非渲染能力不足 —
    // 主线程 seek()/seekRelative() 置位, 渲染线程评估块消费(重置热身重新评估),
    // 防seek风暴快速误降档(0.75×/秒)且回升门槛97%过严卡死低档。
    std::atomic<bool> m_swEvalResetReq{false};
    std::atomic<bool> m_renderThreadRunning{false};
    std::thread m_renderThread;
    // (#2654) 帧发布唤醒事件(auto-reset HANDLE): initBegin 创建、shutdown 关闭,
    // 发布点 SetEvent。void* 存储避免头文件引入 windows.h。
    void* m_frameEvt = nullptr;
    void ensureFrameEvent();
    void closeFrameEvent();
    void signalFramePublished();

    // 序14: 渲染线程专用唤醒事件(auto-reset) — mpv新帧/主线程尺寸与请求沿置位，
    // 循环内节流等待改双等待（事件先到即醒，超时兜底保持原重试节奏）。
    void* m_rtWakeEvt = nullptr;
    void ensureRtWakeEvent();
    void closeRtWakeEvent();
    void signalRtWake();
    bool waitRtWake(unsigned ms);   // true=事件置位被唤醒，false=超时
    // GPU interop 升/降级请求（渲染线程消费）与预读槽自停靠请求
    std::atomic<int> m_gpuModeReq{0};   // 0=无 1=升级 2=降级
    std::atomic<bool> m_parkReq{false}; // Ready 预读槽首帧锁存后自停靠
    // (#2573出图根修) 升级请求让路首帧的计时起点(GetTickCount秒, 0=未让路):
    // 首帧未发布期间 GPU interop 升级(D3D设备+WGL探测实测~720ms)阻塞渲染
    // 线程的首次渲染/发布; 让路至首帧发布后再消费, 2s超时护栏兜底。
    double m_gpuReqDeferT0 = 0.0;
    // (#2431) 预热软解: SW rc先行(宿主设备未就绪)期间 hwdec=no — mpv 的
    // auto-copy 首帧解码器init会创建内部D3D设备(~300-450ms)与宿主设备创建
    // 在NV驱动上串行(双倍设备创建=首帧尾部440~900ms主因)。首帧已发布且
    // 宿主设备就绪后, 渲染线程切回 auto-copy(解码器后台重init, 画面已上屏)。
    std::atomic<bool> m_warmupHwdecPending{false};
    // (#2573出图根修) 武装式seek0冲洗截止tick(0=未武装, 仅渲染线程+loadFile
    // 复位访问): 预热切回时首帧不在渲染队列才武装, 120ms内首帧仍未发布(软解
    // 真慢)才冲洗; 首帧先到则作废 — 免丢弃已解好frame0再硬解重解(+~500ms)。
    std::atomic<uint32_t> m_warmupSeek0DeadlineMs{0};
    // 升级时 NV 设备被占的短超时重试期限(仅渲染线程访问, 0=无重试)。
    // 设备忙期间渲染线程回渲染循环继续发布 lite 锁存帧(画面不冻结),
    // 期限到达仍拿不到设备才放弃本轮(等下次晋升再试)。
    uint64_t m_gpuUpgradeDeadlineMs = 0;

    // ── GPU interop 按需 SW 回读 ──
    // 完整 interop 模式渲染线程清空 fb.pixels（零拷贝语义），截帧/设为封面/
    // 桌面壁纸的 copyLatestSW 三级取帧全部失败。按需回读：主线程置 m_swLatchReq，
    // 渲染线程从当前画目标 FBO glReadPixels 一帧进 m_latchPixels（暂停时 FBO
    // 仍保留最后帧，暂停选帧正是设封面的主要场景），seq 前进唤醒等待方。
    // 平时零开销（渲染线程每帧一次原子 load）；回读缓冲仅用户触发时填充。
    std::atomic<bool> m_swLatchReq{false};
    std::atomic<uint64_t> m_swLatchSeq{0};   // 每次回读完成（含失败）+1
    std::mutex m_latchMutex;                 // 保护 m_latch* 三字段
    std::vector<uint8_t> m_latchPixels;      // 渲染线程写入，主线程/插件线程读取
    int m_latchW = 0;
    int m_latchH = 0;
    std::string m_latchPath;                 // 出生证：回读帧所属片源路径

    void startRenderThread();
    void stopRenderThread();
    void renderThreadFunc();
    // ── refine3项19 Z2拆分: renderThreadFunc 巨函数按域拆出的私有成员函数
    // (纯搬运, 返回true=渲染循环本轮continue) ──
    bool renderThreadWidPump();                 // (#2665) wid嵌入事件泵
    bool renderThreadRcRebuildReq(int wdSlot);  // (#2431) rc类型重建请求消费
    void renderThreadGpuModeReq(int wdSlot);    // GPU interop 升/降级请求消费+首帧让路
    void renderThreadWarmupHwdec();             // (#2608/#2431) 预热软解→硬解切换
    void renderThreadHeartbeat();               // 渲染线程心跳诊断(每~5s)
    void renderThreadGlWatchdogs();             // frame-step断言+GPU秒切+首帧看门狗
    bool renderThreadRenderGatesOk();           // 三道渲染闸门(loaded/reconfig/path)
    bool renderThreadResolveRenderSize(int& w, int& h);  // 渲染尺寸裁定(GPU显示矩形/SW)
    bool renderThreadRenderFrame(int w, int h, FrameBuf& fb, int writeIdx);  // 三路渲染分派(GPU/lite/SW)
    bool renderThreadPublishGateOk(std::string& curPath);  // 发布前路径/basename闸门(输出curPath)
    void renderThreadPublishFrame(int w, int h, FrameBuf& fb, int writeIdx,
                                  const std::string& curPath);  // 帧发布+追踪+GPU率
    void renderThreadSwDiag();                  // SW渲染1s评估窗口诊断
    // ── 渲染线程内执行的 GPU interop 升/降级（GL 上下文与 mpv 均由
    // 渲染线程独占，主线程只发原子请求不碰 GL/mpv — promote 在主线程
    // 同步执行 upgradeNv/downgrade（首次 probe 含 D3D 设备创建+OpenDevice，
    // 实测 19-290ms）会造成切换卡顿与 NV 设备抖动楔死）。
    void handleGpuUpgradeInThread();
    void handleGpuDemoteInThread();
    /// 渲染线程侧：处理 m_swLatchReq（读画目标 FBO → m_latch*）。
    /// glBound=渲染线程当前是否持有 GL 上下文（完整 interop 模式才有意义）。
    void tryGpuSwLatch(bool glBound);
    /// 消费者侧：请求渲染线程回读并自旋等待完成（≤100ms）。
    /// 返回 false=超时/不可用（非 GPU interop 模式、无已发布帧等）。
    bool requestGpuSwLatch();

    // 声卡热插拔恢复：Windows IMM 通知 + mpv audio-device-list → 防抖 ao-reload
    void updateCurrentAo(const char* aoName);
    void scheduleAoReload(const char* reason);
    void flushPendingAoReload();
    bool startAudioDeviceWatch();
    void stopAudioDeviceWatch();

    static void processMpvEvents(VideoPlayer* self, mpv_handle* mpv,
        bool& fileLoaded, bool& videoReconfigured, bool& firstFrameReady,
        bool& pendingPause, double& pendingSeek, double& duration,
        double& position, double& speed, int& frameW, int& frameH,
        bool& hasVideo, bool& hasAudio, bool& paused, bool& eofReached,
        bool loop);

    std::string m_currentAo;
    bool m_aoReloadPending = false;
    // pending 的 ao-reload 是否允许在健康 AO 上执行。
    // imm-device(IMM默认设备变化→跟随新设备) = true；
    // 死AO恢复类(device-list/null-retry) = false — flush 时 AO 已恢复则丢弃
    // (预读槽加载期调度的恢复 pending 常在晋升后才 flush，彼时 AO 已健康，
    //  执行会销毁重建正常发声的 wasapi → 开头可闻卡顿/漏音)。
    bool m_aoReloadAllowHealthy = false;
    bool m_aoNeedsRecovery = false; // current-ao 为 null/空且已加载文件
    uint64_t m_aoReloadDueMs = 0;
    uint64_t m_lastAoRecoveryAttemptMs = 0;
    int m_audioDevCount = -1;       // (#2512) mpv audio-device-list 条数缓存(-1=未知, 0=无设备)
    uint64_t m_aoNoDevLogMs = 0;    // (#2512) 无设备跳过 ao-reload 日志限流时间戳
    bool m_aoReloadAidCyclePending = false; // (#2512) ao-reload(async)完成后补 aid cycle
    int m_aoReloadFailStreak = 0;   // (#2512) ao-reload 后 AO 仍死的连续次数(指数退避)
    // (#2512) 系统无音频设备(IMM端点数0)时钉 ao=null — mpv 直接用 null AO,
    // 免 wasapi init 的 1.4s+ 无设备枚举失败(audio-wait-open=1 期间视频帧
    // 被压, 首帧出图被拖的主因之一); IMM 设备插入信号触发恢复(flush 脏段)。
    std::atomic<bool> m_aoForcedNull{false};
    std::atomic<bool> m_audioDeviceDirty{false};

    void* m_devEnum = nullptr;   // IMMDeviceEnumerator*
    void* m_devNotify = nullptr; // AudioEndpointNotify*

#ifdef _WIN32
    bool tryEnableGpuInterop();
    void applyGpuHwdec();
#endif

    static void* s_getProcAddress(void* ctx, const char* name);
    static void s_updateCallback(void* ctx);
};
