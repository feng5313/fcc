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

    bool create(void* hostD3dDevice);
    void destroy();

    bool makeCurrent() const;
    void unbind() const;

    bool ready() const { return m_ok; }
    const char* interopName() const;
    bool nvLockMode() const { return m_mode == Mode::NvHost; }

    bool ensureSize(int w, int h);
    bool begin(int slot);
    bool end(int slot); // false：NV lock/blit 失败，调用方不得 publish 该槽
    void noteSeek(); // 循环/seek 后跳过若干帧 lock，避免解码器重置时楔死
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
    bool m_ok = false;
    Mode m_mode = Mode::None;
};

#endif
