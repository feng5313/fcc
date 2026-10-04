#pragma once
// DX11：mpv 画进普通 GL FBO；NV 仅在短 blit 进 DXGI 共享纹理时 lock。
// 主线程在 NV mutex 下 CopyResource 到稳定展示纹理（禁止直接采 interop 共享纹理）。
// NVIDIA：私有 D3D11 设备 + WGL_NV_DX_interop2（OpenDevice 不碰主机 Present 设备）。
// 主机 OpenSharedResource 后 Copy 到展示纹理。
// lock/blit 必须与 mpv_render 在同一 GL 上下文：共享 list 的第二上下文无序，
// 会闪烁，4K 上驱动隐式同步会把 wglDXLockObjectsNV 楔死。
// 其它：GL_EXT_memory_object_win32（无需 NV lock，mpv 直画共享 FBO）。
#ifdef _WIN32

void videoGpuLog(const char* fmt, ...);

class VideoGpuDx11 {
public:
    VideoGpuDx11() = default;
    ~VideoGpuDx11() { destroy(); }
    VideoGpuDx11(const VideoGpuDx11&) = delete;
    VideoGpuDx11& operator=(const VideoGpuDx11&) = delete;

    // lite=true: 只建窗口/HDC/WGL 上下文（不探测 NV/memory_object、不开设备）—
    // 预读槽从出生即持有 GL render context；晋升时 upgradeNv() 只补 interop，
    // render context 永不重建（重建后 mpv 不推帧，只能 loadfile replace
    // 重载 → 切换延迟 300ms+）。
    bool create(void* hostD3dDevice, bool lite = false);
    void destroy();
    /// lite → 完整 interop（memory_object 优先，NV 私有设备兜底）。已升级=幂等true。
    /// keepCurrent=true: 由渲染线程调用（GL 上下文已 current 且须保持），结尾不 unbind；
    /// false: 主线程/外部线程调用，结尾 unbind 释放上下文。
    /// NV 设备打开受进程级时序约束（同一时刻仅一设备，见 .cpp）。
    /// 等待仅 60ms（跑在渲染线程，长等=画面冻结）；被占时返回 false 并
    /// 置 lastAcquireBusy，由渲染线程升级重试机制短间隔重试（lite 帧续播）。
    bool upgradeNv(bool keepCurrent = false);
    /// 上次 upgradeNv 是否因 NV 设备被其它实例占用而失败（区别于探测失败）。
    /// 调用方（渲染线程升级重试）据此决定短间隔重试而非放弃。
    bool lastAcquireBusy() const { return m_lastAcquireBusy; }
    /// 完整 → lite：释放共享槽/画目标/NV 设备，保留 GL 上下文与主机设备引用。
    void downgrade(bool keepCurrent = false);
    bool lite() const { return m_lite; }

    bool makeCurrent() const;
    void unbind() const;

    /// #9621b 跨卡判定：GL_RENDERER 与宿主 D3D 设备适配器是否同一物理 GPU。
    /// 与 probe() 的跨卡保护段同源（不走完整 interop 探测）。要求调用线程
    /// 已 makeCurrent（create(lite) 尾部保持绑定）。
    bool isCrossCard() const;

    bool ready() const { return m_ok; }
    const char* interopName() const;
    bool nvLockMode() const { return m_mode == Mode::NvHost; }

    bool ensureSize(int w, int h);
    bool begin(int slot);
    bool end(int slot); // false：NV lock/blit 失败，调用方不得 publish 该槽
    /// end() 中"双 fence 超时"(waitGlDone 12+40ms 全败)的连续次数。
    /// 持续增长 = 本 GL 上下文的命令队列被驱动楔死（围栏永不信号），任何
    /// 后续命令只能排在楔死命令之后 — 唯一出路是销毁整个 GL 上下文。
    /// 任何一次成功 end() 归零。
    int wedgeStreak() const { return m_wedgeStreak; }
    void noteSeek(); // 循环/seek 后跳过若干帧 lock，避免解码器重置时楔死
    /// lite-GL 首帧锁存：mpv 画进普通 GL FBO（复用画目标），glReadPixels
    /// 回读 RGBA 到 SW 三缓冲 — 预读槽 firstFrameReady 锁存路径（无 interop）。
    bool ensureLatchTarget(int w, int h);
    unsigned latchFbo() const { return m_drawFbo; }
    bool latchRead(int w, int h, void* outRgba);
    /// GPU interop 按需 SW 回读：完整 interop 模式下截帧/设为封面/桌面
    /// 壁纸取帧（copyLatestSW 消费）。读取当前画目标现存内容（NvHost=普通
    /// 画目标 FBO；MemoryObject=槽共享 FBO），暂停时也保留最后帧。
    /// 与 SW 分支同朝向（mpv 默认 FLIP_Y=0），glReadPixels 直读=SW 帧语义，
    /// 不做行序翻转（实测翻转反而颠倒）。仅限渲染线程调用（GL 上下文属于它）。
    bool readFrameRgba(int slot, int w, int h, void* outRgba);
    void* d3dTex(int slot) const; // 主设备上的共享视图，供 CopyResource
    unsigned fbo(int slot) const;
    unsigned drawFbo() const; // mpv_render 目标（NV：普通 GL FBO；其它：槽 FBO）
    int width() const { return m_w; }
    int height() const { return m_h; }
    void tickRetire();

private:
    enum class Mode { None, NvHost, MemoryObject };

    struct Slot {
        void* videoD3d = nullptr;
        void* hostD3d = nullptr;  // 主设备共享纹理，mutex 下 CopyResource 到展示纹理
        void* nvObj = nullptr;
        void* ntHandle = nullptr;
        unsigned glTex = 0;
        unsigned glFbo = 0;
        unsigned glMem = 0;
        int w = 0, h = 0;
        int age = 0;
    };

    void freeSlot(Slot& s);
    bool allocSlot(Slot& s, int w, int h);
    bool allocNv(Slot& s, int w, int h);
    bool allocMemoryObject(Slot& s, int w, int h);
    bool allocDrawTarget(int w, int h);
    void freeDrawTarget();
    bool ensureVideoDevice();
    void loadGlFuncs();
    bool probe();

    void* m_hostDev = nullptr;
    void* m_hostDev1 = nullptr;
    void* m_videoDev = nullptr;
    void* m_videoCtx = nullptr;
    void* m_hwnd = nullptr;
    void* m_hdc = nullptr;
    void* m_hglrc = nullptr; // mpv_render + NV lock/blit（同一上下文）
    void* m_nvDxDev = nullptr;
    unsigned m_drawTex = 0;
    unsigned m_drawFbo = 0;
    Slot m_slots[3]{};
    Slot m_retire[6]{};
    int m_retireN = 0;
    int m_w = 0, m_h = 0;
    int m_skipBlit = 0;
    int m_wedgeStreak = 0; // 连续"双fence超时"计数（成功end()归零）
    bool m_lastAcquireBusy = false; // 上次upgradeNv因设备被占失败
    bool m_ok = false;
    bool m_lite = false;   // true=仅 GL 上下文（无 interop 设备/槽）
    int m_knownMode = 0;   // 探测成功模式缓存：0=未知 1=MemoryObject 2=NvHost（downgrade 保留）
    Mode m_mode = Mode::None;
};

#endif
