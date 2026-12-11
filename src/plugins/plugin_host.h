// ============================================================================
// fcc Plugin Manager — loads standard third-party plugins
//
// Features:
// 1. Scans plugin directory for *.dll files
// 2. Each DLL exports fcc_plugin_get_api()
// 3. Plugin receives FccHostApi callbacks for full control
// ============================================================================
#pragma once
#include "fcc_plugin_api.h"
#include "mpv_plugin_api.h"   // backward compat
#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include <thread>
#include <functional>
#include <unordered_map>
#include <mutex>
#include "../worker_pool.h"   // #3115 命名线程生命周期（插件卸载/退出前有界回收，防 DLL 代码悬垂）

// ============================================================================
// Loaded plugin info
// ============================================================================
struct LoadedPlugin {
    std::string dllPath;
    std::string name;
    std::string description;
    FccPluginCategory category;
    const FccPluginApi* api = nullptr;
    void* dllHandle = nullptr;
    bool initialized = false;
};

// ============================================================================
// Host API builder — creates the callback table that plugins receive
// ============================================================================
class PluginHost {
public:
    static PluginHost& instance();

    // Load all plugins from plugin directory (beside exe)
    // Also loads legacy mpv/sr plugins for backward compatibility
    bool load(bool mpvEnabled);
    void unload();

    // ---- Standard plugin access ----
    // (refine3#5) 已加载插件快照(m_pluginsMutex 锁内拷贝): 扫描线程(spawn
    // "plugin/scan")异步 push 期间任意线程安全读。原直引用访问器已删 —
    // 锁外裸读容器=与 push_back 重分配竞争(std::vector UB)。
    std::vector<LoadedPlugin> pluginsSnapshot() const;

    // Find plugin by category
    const LoadedPlugin* findByCategory(FccPluginCategory cat) const;

    // Get video plugin funcs (from standard API or legacy)
    const FccVideoPluginFuncs* videoFuncs() const;
    void* videoHandle() const { return m_videoHandle; }
    // 视频插件是否完全就绪(funcs+handle均已发布)。
    // mpvAvailable() 在加载线程设置 funcs 后立即为 true, 但 handle 稍后才设置,
    // 主线程在窗口期内调用 media::init 会静默失败。调用方(延迟视频初始化)
    // 必须用本方法判断就绪, 避免竞态。
    bool videoReady() const {
        return m_videoFuncs != nullptr && m_videoHandle != nullptr;
    }

    // Get image proc plugin funcs
    const FccImageProcPluginFuncs* imageProcFuncs() const;

    // ---- v4: New plugin type accessors ----
    // Get file format plugin funcs
    const FccFileFormatPluginFuncs* fileFormatFuncs() const;
    // Get display plugin funcs
    const FccDisplayPluginFuncs* displayFuncs() const;
    // Get physics plugin funcs
    const FccPhysicsPluginFuncs* physicsFuncs() const;
    // Find file format plugin that can handle a given extension
    const FccFileFormatPluginFuncs* findFileFormatPlugin(const char* ext) const;
    // ---- v47: 通用编辑提供者协议(零插件格式知识) ----
    // 请求插件把源文件转为可编辑 .fcc 工程; 返回 malloc 路径(调用方 free),
    // nullptr=无插件支持/失败
    char* makeEditProjectForPath(const char* path);
    // 编辑保存后写回源文件(由宿主从工程 metadata fcc_edit_source 键取源路径)
    bool saveBackToSource(const char* srcPath, const char* projPath);
    // ---- 插件"可写回源格式"清单 ----
    // save_back_to_source 非空的插件所登记的扩展名(小写带点): 编辑器保存对话框
    // 据此追加文件类型(PDF 等) — 宿主零格式知识, 插件未加载/只读解码器不出现。
    struct EditProviderFormat { std::string ext; std::string pluginName; };
    std::vector<EditProviderFormat> editProviderFormats() const;
    bool isEditProviderExt(const std::string& ext) const;  // ".pdf" / "pdf" 均可
    // 多页格式页数查询(通用, 零插件格式知识): 返回 page_count, <1=单文件/
    // 无插件支持。列表层据此把多页文件展开为逐页虚拟条目。
    int getPageCountForPath(const char* path);
    // 提取多页文件指定页(0-based)像素(通用): 走插件 extract_page。
    bool extractPageForPath(const char* path, int pageIndex,
                            uint8_t** outPixels, int* outW, int* outH);
    // Check if any plugin supports a given file extension
    bool isExtensionSupported(const std::string& ext) const;
    // All plugin-registered extensions — 锁内拷贝快照: 登记发生在插件加载
    // (register_format push写入, 扫描线程), 消费方持快照, 消除并发遍历竞态
    std::vector<std::string> registeredExtensions() const;
    // 登记版本号(push登记+1, 清空+1): 消费方失效标记 — 每帧O(1)比对, 版本
    // 变化即重建快照 → 已打开的UI下一帧自动刷新(无需渲染时重查插件状态)
    uint64_t registeredExtensionsVersion() const {
        return m_registeredExtensionsVersion.load(std::memory_order_acquire);
    }
    // Register a file extension (called by host API callback)
    void registerExtension(const std::string& ext);
    // Set command line arguments (called once at startup)
    void setCommandLine(int argc, char** argv);

    // ---- Host API (for building callback table) ----
    const FccHostApi* hostApi() const { return m_hostApi.get(); }

    // ---- Update all plugins (called each frame) ----
    void update(double curTime);

    // ---- Check if any plugin has registered UI draw callbacks ----
    // Used by main loop to keep rendering when plugin UI may be active
    bool hasDrawCallbacks() const {
        for (const auto& cb : m_uiDrawCallbacks)
            if (cb.active) return true;
        return false;
    }

    // ---- Legacy compatibility (for existing code) ----
    bool mpvAvailable() const;
    bool mpvLoading() const;
    bool mpvFailed() const;
    bool waitForMPV(int timeoutMs = 10000);
    // 序14: 等插件扫描结束（格式注册完成）— 条件变量即时醒，超时兜底。
    bool waitForScanDone(int timeoutMs = 10000);

    // lua worker 忙碌(#2103): 扩展加载在飞判定。解析 lua_bridge 的
    // fcc_lua_busy (未消费任务数 + 执行标志)。无插件/无导出返回0。
    int luaBusy() const;

    // lua 启动脚本(lua/+scripts.txt+extensions/localDirs 的 loadAutoScripts)
    // 是否全部执行完成。gen-shader-cache 等它判定"所有扩展注入已提交"。
    // 无插件/无导出(老dll)返回 true(等不到信号, 调用方超时兜底)。
    bool luaBootDone() const;

    // ---- Runtime enable/disable (called by settings UI) ----
    void toggleMpv(bool enabled);

    // Legacy MPV funcs struct — defined here for backward compat
    struct MpvPluginFuncsLegacy {
        VideoPluginHandle* (*create)();
        void  (*destroy)(VideoPluginHandle*);
        bool  (*init)(VideoPluginHandle*, bool);
        void  (*shutdown)(VideoPluginHandle*);
        bool  (*load_file)(VideoPluginHandle*, const char*, double, bool);
        // Optional: multi-instance video prefetch pool (GetProcAddress)
        bool  (*try_promote)(VideoPluginHandle*, const char*, double, bool) = nullptr;
        void  (*prefetch)(VideoPluginHandle*, const char*, double);
        void  (*prefetch_clear)(VideoPluginHandle*);
        void  (*prefetch_focus)(VideoPluginHandle*, const char* const*, int) = nullptr;
        bool  (*is_prefetching)(VideoPluginHandle*, const char*) = nullptr;
        void  (*release_path)(VideoPluginHandle*, const char*);
        bool  (*render_to_fbo)(VideoPluginHandle*, unsigned int, int, int);
        bool  (*render_to_sw)(VideoPluginHandle*, uint8_t*, int, int);
        // 零拷贝路径(可选, GetProcAddress): 直接取渲染线程槽位像素
        bool  (*acquire_new_sw)(VideoPluginHandle*, const uint8_t**, int*, int*) = nullptr;
        void  (*release_sw)(VideoPluginHandle*) = nullptr;
        bool  (*copy_latest_sw)(VideoPluginHandle*, uint8_t*, int*, int*);
        bool  (*gpu_path_active)(VideoPluginHandle*) = nullptr;
        bool  (*acquire_gpu_frame)(VideoPluginHandle*, void**, int*, int*) = nullptr;
        void  (*release_gpu_frame)(VideoPluginHandle*) = nullptr;
        // (#2654) 新帧发布唤醒事件句柄(可选, GetProcAddress): 主循环节流等待用
        void* (*frame_event)(VideoPluginHandle*) = nullptr;
        // (#2654) 有已发布未被消费的帧(可选): 主循环"有货即渲染"判定
        bool  (*has_new_frame)(VideoPluginHandle*) = nullptr;
        bool  (*is_ready)(VideoPluginHandle*);
        bool  (*has_video)(VideoPluginHandle*);
        bool  (*has_audio)(VideoPluginHandle*);
        bool  (*first_frame_ready)(VideoPluginHandle*);
        bool  (*file_changed)(VideoPluginHandle*);
        int   (*frame_w)(VideoPluginHandle*);
        int   (*frame_h)(VideoPluginHandle*);
        // 可选(GetProcAddress): mpv estimated-vf-fps 视频实际渲染帧率
        double (*estimated_vf_fps)(VideoPluginHandle*) = nullptr;
        // 可选(GetProcAddress, #2654): 内容帧率(container-fps优先, 稳定
        // 不含掉帧; 回落estimated-vf-fps) — 主循环mediaMode节流封顶用
        double (*content_fps)(VideoPluginHandle*) = nullptr;
        // 可选(GetProcAddress, #2665): wid嵌入模式 — mpv独立呈现到视频窗,
        // 宿主无帧可取; 宿主据此按插件上报尺寸更新baseW(视频显示矩形源)
        bool  (*wid_embed)(VideoPluginHandle*) = nullptr;
        // 可选(GetProcAddress, #2665无缝切换): wid呈现接管(嵌入且装载完成) —
        // 宿主呈现链交接(DComp/挖洞)门控; null=按wid_embed旧语义
        bool  (*wid_ready)(VideoPluginHandle*) = nullptr;
        // 可选(GetProcAddress, #2665 P1b): wid旋转/翻转直通(GPU着色器零代价, 任意角)
        void  (*set_transform)(VideoPluginHandle*, double deg, bool flipH) = nullptr;
        // 可选(GetProcAddress, #2665根修): wid视频窗跟随 — 主线程每帧Present后
        // 调用(插件内去抖+层序维护); 老DLL=nullptr → 窗不随面板移动(降级)
        void  (*wid_sync)(VideoPluginHandle*) = nullptr;
        // 可选(GetProcAddress, #2665风主令): 硬件直通开关(进程级默认, 无handle)
        // — config.hwDirect下发, 插件initBegin裁定是否wid嵌入
        void  (*set_direct_default)(bool on) = nullptr;
        // 可选(GetProcAddress, #2665根修): 直通切换=重建播放器走首航路径
        // (运行时vo切换输出链中毒已废弃) — 主线程shutdown+init+保位置重载
        void  (*rebuild_player)(VideoPluginHandle*, bool on) = nullptr;
        void  (*set_volume)(VideoPluginHandle*, int);
        int   (*volume)(VideoPluginHandle*);
        void  (*seek)(VideoPluginHandle*, double);
        void  (*seek_relative)(VideoPluginHandle*, double);
        void  (*set_speed)(VideoPluginHandle*, double);
        double (*speed)(VideoPluginHandle*);
        void  (*toggle_pause)(VideoPluginHandle*);
        void  (*set_paused)(VideoPluginHandle*, bool);
        bool  (*is_paused)(VideoPluginHandle*);
        double (*duration)(VideoPluginHandle*);
        double (*position)(VideoPluginHandle*);
        void   (*set_loop)(VideoPluginHandle*, bool);
        bool   (*loop)(VideoPluginHandle*);
        bool   (*eof_reached)(VideoPluginHandle*);
        void   (*stop)(VideoPluginHandle*);
        int    (*track_count)(VideoPluginHandle*);
        bool   (*track_info)(VideoPluginHandle*, int, char*, int, int*, char*, int, char*, int, bool*);
        void   (*set_sid)(VideoPluginHandle*, int);
        int    (*get_sid)(VideoPluginHandle*);
        void   (*set_aid)(VideoPluginHandle*, int);
        int    (*get_aid)(VideoPluginHandle*);
        int    (*audio_channels)(VideoPluginHandle*);
        void   (*set_audio_channels)(VideoPluginHandle*, const char*);
        void   (*audio_channel_mode)(VideoPluginHandle*, char*, int);
        // Audio balance (stereo pan)
        void   (*set_audio_balance)(VideoPluginHandle*, float);
        float  (*get_audio_balance)(VideoPluginHandle*);
        // Equalizer (multi-band firequalizer)
        void   (*set_equalizer)(VideoPluginHandle*, const float*, const float*, int);
        // VR stereo mode (video filter chain): 0=off 1/3/5=SBS 2/4/6=TB
        void   (*set_stereo_mode)(VideoPluginHandle*, int);
        // Music cover browsing
        int    (*music_cover_build)(VideoPluginHandle*, const char*);
        int    (*music_cover_navigate)(VideoPluginHandle*, int);
        bool   (*music_cover_get_pixels)(VideoPluginHandle*, const uint8_t**, int*, int*);
        int    (*music_cover_index)(VideoPluginHandle*);
        int    (*music_cover_count)(VideoPluginHandle*);
        void   (*music_cover_label)(VideoPluginHandle*, char*, int);
        bool   (*music_cover_source_path)(VideoPluginHandle*, char*, int);
        void   (*music_cover_reset)(VideoPluginHandle*);
        bool   (*music_cover_raw_data)(VideoPluginHandle*, const uint8_t**, int*);
        void   (*music_cover_select)(VideoPluginHandle*, int);
        int    (*music_cover_item_source)(VideoPluginHandle*, int);
        void   (*music_cover_item_label)(VideoPluginHandle*, int, char*, int);
        bool   (*music_cover_load_file)(VideoPluginHandle*, const char*);
        void   (*music_cover_set_none_mode)(VideoPluginHandle*, bool);
        bool   (*music_cover_get_none_mode)(VideoPluginHandle*);
        // Stateless music cover thumbnail (does not touch playback singleton)
        bool   (*music_cover_thumbnail)(const char*, const char*, int,
                                        uint8_t**, int*, int*, int*, int*);
        // Independent libmpv duration probe (does not touch playback instance)
        double (*probe_duration)(const char*);
        // Video frame thumb via libmpv SW (no external ffmpeg)
        bool   (*video_thumbnail)(const char*, int, uint8_t**, int*, int*, int*, int*);
        // Video frame thumb at specific seek time (seconds); -1 = default (3.0s)
        bool   (*video_thumbnail_at)(const char*, int, double seekSec, uint8_t**, int*, int*, int*, int*);
        // Music lyrics
        bool   (*music_lyrics_build)(VideoPluginHandle*, const char*);
        bool   (*music_lyrics_has)(VideoPluginHandle*);
        bool   (*music_lyrics_synced)(VideoPluginHandle*);
        int    (*music_lyrics_count)(VideoPluginHandle*);
        void   (*music_lyrics_current_line)(VideoPluginHandle*, double, char*, int);
        void   (*music_lyrics_line_at_offset)(VideoPluginHandle*, double, int, char*, int);
        // Music lyrics multi-source
        int    (*music_lyrics_source_count)(VideoPluginHandle*);
        void   (*music_lyrics_source_label)(VideoPluginHandle*, int, char*, int);
        int    (*music_lyrics_selected_source)(VideoPluginHandle*);
        void   (*music_lyrics_select_source)(VideoPluginHandle*, int);
        // Save embedded lyrics into music file
        bool   (*music_lyrics_save_embedded)(const char*, const char*);
        // Save embedded cover art into music file
        bool   (*music_cover_save_embedded)(const char*);
    };


    // Legacy accessors (backward compat with existing code)
    const MpvPluginFuncsLegacy* mpv() const {
        return m_mpvLoaded.load(std::memory_order_acquire) ? &m_mpvFuncs : nullptr;
    }

    // ---- Input event broadcast to plugins ----
    // 返回true=有插件消费该事件(键盘捕获/滚轮拦截; 调用方可跳过默认处理)
    bool broadcastInputEvent(int eventType, int key, int x, int y, int modifiers);
    // 捕获状态查询(eventType=100, 无副作用不分发): keybind长按repeat
    // 循环判定捕获键(消费宿主输入)
    bool queryInputCaptured(int key);
    // 鼠标键位置捕获查询(eventType=101, 无副作用不分发): button在(x,y)处的
    // 按下是否会被capture订阅消费(#10830 — 带rect的capture只在其矩形内消费,
    // 宿主据此在棋盘矩形内禁用图片拖拽)。button: 0=左 1=中 2=右。
    bool queryMouseCapturedAt(int button, int x, int y);

    // ---- UI draw callback broadcast ----
    void broadcastUIDraw();

    // ---- Menu item registration ----
    struct MenuItem {
        std::string label;
        std::function<void()> callback;
        std::function<bool()> visible;   // optional: return false to hide
        std::string afterLabel;          // if set, render after this built-in label
    };
    std::vector<MenuItem>& menuItems() { return m_menuItems; }

    // ---- Plugin callback registration (called from host API callbacks) ----
    void registerUIDraw(void(*callback)(void*), void* userdata);
    void setDrawActive(bool active);   // v33: 回调内报告本帧绘制活跃度
    void notifyUIDrawActivity() { m_drawActivityCount++; }  // v33: 绘制类宿主API计数
    void registerInput(bool(*callback)(int,int,int,int,int,void*), void* userdata);

    // ---- v4: Display override support ----
    bool setDisplayOverride(const uint8_t* rgba, int w, int h);
    // v25: variant that also records the content's source file path (UTF-8).
    // The host uses it to decide presentation (e.g. play animated files itself).
    bool setDisplayOverrideSrc(const uint8_t* rgba, int w, int h, const char* sourcePath);
    void clearDisplayOverride();
    bool isDisplayOverridden() const { return m_displayOverrideActive; }
    const uint8_t* displayOverridePixels(int* w, int* h) const;
    uint64_t displayOverrideVersion() const { return m_displayOverrideVersion; }
    // v25: source path pushed with the override pixels (empty if not provided)
    const std::string& displayOverrideSource() const { return m_displayOverrideSource; }
    void setDisplayTextureHandle(unsigned int handle, int w, int h);
    void getDisplayTextureHandle(unsigned int* handle, int* w, int* h) const;

    // ---- Bass-burst drive (airwave → particles / ripples) ----
    void setBassBurstDrive(float intensity01, float remainSec);
    float bassBurstIntensity() const { return m_bassBurstIntensity; }
    float bassBurstRemain() const { return m_bassBurstRemain; }
    // 1 when idle; 6..32 while bass-burst window active
    float bassBurstEmitMult() const;

    // ---- v29: Lyrics rebuild requests ----
    // Drain pending rebuild_lyrics() requests enqueued by plugins (thread-safe).
    // MUST be called from the MAIN thread only (MusicLyrics is not thread-safe);
    // caller then invokes media::musicLyricsBuild(path) for each returned path.
    std::vector<std::string> consumeRebuildLyrics();

    // ---- SoundField impacts (airwave soundfield mode → ripples/particles/softbody) ----
    void addSoundFieldImpact(float x, float y, float force);
    // Consume all pending impacts (thread-safe, called from main thread)
    std::vector<std::tuple<float, float, float>> consumeSoundFieldImpacts();

    // ---- v4: Physics plugin hooks ----
    bool hasCustomPhysics() const;
    bool customPhysicsStep(double curTime, float dt);
    void physicsPreUpdate(double curTime, float dt);
    void physicsPostUpdate(double curTime, float dt);

    // ---- v4: Command line access ----
    int getArgc() const;
    const char* getArgv(int index) const;
    bool hasArg(const char* name) const;
    const char* getArgValue(const char* key) const;

    // ---- v4: Plugin scan completion detection ----
    // Returns true when async plugin scanning has finished (all DLLs loaded)
    bool pluginsScanned() const { return m_pluginsScanned.load(std::memory_order_acquire); }
    // True while the async plugin scan (load() → scan thread) is in progress;
    // load() sets it synchronously, the scan thread clears it on completion.
    // Startup admission may wait on this (bounded) so plugin-registered
    // formats are visible to the image list before "no images" is declared.
    bool isScanning() const { return m_pluginsScanning.load(std::memory_order_acquire); }
    // Returns true if any file format plugin registered custom extensions
    bool hasCustomFormats() const {
        std::lock_guard<std::mutex> lk(m_registeredExtensionsMutex);
        return !m_registeredExtensions.empty();
    }
    // Get all discovered plugin DLL filenames (including disabled ones)
    const std::vector<std::string>& discoveredPluginDLLs() const { return m_discoveredDLLs; }
    // Discovery-only refresh (no loading): 市场下载插件落盘后由设置页调用,
    // 新 dll 即时入列(加载仍需重启); 启动扫描进行中则跳过(下帧重试)。
    void refreshDiscoveredDLLs();

    // ---- v5: Plugin keybind registration ----
    // Called from host API callbacks, forwards to KeyBindSystem
    void registerPluginKeybindAction(const char* actionId, const char* label,
                                     const char* category,
                                     void (*callback)(const char*, void*),
                                     void* userdata);
    void registerPluginKeybindBinding(const char* actionId, int inputType,
                                      int key, int mods, const char* display);


    // ---- v6: Command dispatch ----
    // Check if argv[1] is a plugin subcommand (e.g. "lua", "mpv").
    // 返回插件命令退出码(>=0=已处理, 调用方应以其退出; #3110: 原恒返回true丢失
    // 插件侧错误码, CI/脚本无法判定失败), -1=非子命令/无人处理(正常启动流程)。
    int tryCommand(int argc, char** argv);
    // Direct dispatch to plugins (low-level, for advanced use)
    int dispatchCommand(int argc, char** argv);

    // ---- Auto-test: get thumbnail pipeline raw pixels (no GPU upload) ----
    // Requests thumbnail via the same pipeline used by the filmstrip Lua plugin,
    // waits for completion, and returns the raw RGBA pixel data.
    // This allows auto-test to verify the actual pixels shown in the filmstrip.
    bool getThumbnailRaw(const char* path, int maxDim,
                         std::vector<uint8_t>& outRgba, int& outW, int& outH,
                         int timeoutMs = 5000);

    // ---- Auto-test: FULL filmstrip display path (request → poll → GPU texture) ----
    // Exercises the EXACT functions the Lua filmstrip uses:
    //   cb_request_thumbnail_pri (Lua request_thumbnail)
    //   cb_poll_thumbnail        (Lua poll_thumbnail → dx11CreateTexture)
    // outPixels (optional): copies the ready cache pixels BEFORE polling (for
    //   non-black verification without consuming the GPU-texture path).
    bool requestAndPollThumbnail(const char* path, int maxDim,
                                 unsigned int* outTexId, int* outW, int* outH,
                                 std::vector<uint8_t>* outPixels = nullptr,
                                 int timeoutMs = 4000);

    // ---- Auto-test: fire-and-forget thumbnail request (no wait) ----
    // Same entry point as Lua request_thumbnail. Used to request multiple
    // videos concurrently so the worker pool extracts them in parallel
    // (reproducing the real filmstrip multi-video scenario).
    void requestThumbnailRaw(const char* path, int maxDim);

    // ---- Auto-test: fire-and-forget with explicit priority ----
    void requestThumbnailPri(const char* path, int maxDim, int priority);

    // ---- Auto-test: query thumbnail cache statistics ----
    // Returns counts of entries in various states across cache + queue.
    struct ThumbCacheStats {
        int totalInCache = 0;  // entries in s_thumbCache
        int ready = 0;         // ready (decoded, awaiting poll)
        int processing = 0;    // being decoded by worker
        int failed = 0;        // decode failed
        int queueSize = 0;     // pending in queue
        uint64_t cumulativeReady = 0;   // total completed ever (never decreases)
        uint64_t cumulativeFailed = 0;  // total failed ever
    };
    ThumbCacheStats getThumbCacheStats();

    // ---- Auto-test: sample ready thumbnails for pixel verification ----
    // Returns up to maxCount ready thumbnail paths (for non-black pixel check).
    std::vector<std::string> sampleReadyThumbPaths(int maxCount);

    // ---- Auto-test: get raw pixels of a ready thumbnail (no GPU upload) ----
    // Returns false if not ready. Does NOT consume the cache entry.
    bool peekThumbnailPixels(const char* path,
                             std::vector<uint8_t>& outRgba, int& outW, int& outH);

    // ---- Auto-test: get list of all paths that were ever completed (ready or polled) ----
    // Returns paths sorted by completion order (earliest first).
    std::vector<std::string> getCompletedThumbPaths();

    // ---- Lua exec bridge (for end-to-end filmstrip test) ----
    // Resolves fcc_lua_exec/fcc_lua_poll from the loaded lua_bridge plugin DLL.
    // luaExec enqueues code on the Lua worker thread (async), returns task_id.
    // luaPoll pops one completed result (non-blocking), returns task_id or 0.
    int64_t luaExec(const char* code);
    int64_t luaPoll(char* buf, int bufSize);
    // (refine3#5) lua_bridge 模块定位(m_pluginsMutex 锁内); 导出查询/调用
    // 在调用方锁外。nullptr=插件未加载。
    void* luaBridgeModule() const;

    // (#15387) lua 语法检查(编译不执行, 插件内 scratch state)。返回:
    // 0=语法OK, 1=有错(errBuf="行N: 消息"), -1=插件缺席/不可用。UI线程调用。
    int luaCheckSyntax(const char* code, char* errBuf, int errSize);

    // ---- v34: 扩展自注册RPC域桥 ----
    // Lua插件注册桥函数; fccRpcDispatch未知域时调用(结果为JSON字符串或
    // nullptr=未注册)。静态原子指针(插件加载线程写一次, RPC线程读)。
    using ExtRpcBridgeFn = const char* (*)(const char*, const char*, const char*);
    static void setExtRpcBridge(ExtRpcBridgeFn fn);
    static ExtRpcBridgeFn extRpcBridge();

    // ---- v37: 多插件RPC域注册表(plugin.list/rpc_domains/call数据源) ----
    struct ExtRpcDomainReg {
        std::string pluginName;   // 注册者插件名
        std::string domainsCsv;   // 声明的域(逗号分隔; 空=未声明)
        ExtRpcBridgeFn bridge;    // 桥(非空)
    };
    // 注册/按名刷新全量域清单; bridge=nullptr=按 plugin_name 注销
    static void registerExtRpcDomains(const char* pluginName,
                                      const char* domainsCsv,
                                      ExtRpcBridgeFn bridge);
    // 注册表快照(拷贝, RPC枚举/分发用)
    static std::vector<ExtRpcDomainReg> extRpcDomainRegs();
    // 域→桥查找: 返回注册表内 domainsCsv 声明了该域的首个桥;
    // outPlugin(可空)回填注册者名。未匹配返回 nullptr。
    static ExtRpcBridgeFn findExtRpcDomainBridge(const char* domain,
                                                 std::string* outPlugin = nullptr);

private:
    PluginHost();
    ~PluginHost();

    // Scan and load standard plugins (single directory, DLLs only)
    void scanPlugins(const std::string& dir);
    // Scan directory tree recursively (maxDepth levels of subdirectories)
    void scanPluginsRecursive(const std::string& dir, int maxDepth);
    // Discovery-only: append fcc_*.dll names in dir to m_discoveredDLLs
    void discoverDLLsIn(const std::string& dir);
    bool loadStandardPlugin(const std::string& path);

    // Legacy loaders (backward compat)

    // Build host API table
    void buildHostApi();

    std::vector<LoadedPlugin> m_plugins;
    std::unique_ptr<FccHostApi> m_hostApi;

    // Video plugin state (standard or legacy)
    void* m_videoHandle = nullptr;
    std::unique_ptr<FccVideoPluginFuncs> m_videoFuncs;

    // Image proc plugin state
    std::unique_ptr<FccImageProcPluginFuncs> m_imgProcFuncs;

    // v4: New plugin type states
    std::unique_ptr<FccFileFormatPluginFuncs> m_fileFormatFuncs;
    std::unique_ptr<FccDisplayPluginFuncs> m_displayFuncs;
    std::unique_ptr<FccPhysicsPluginFuncs> m_physicsFuncs;

    // Plugin-registered file extensions — 扫描线程push登记(插件加载/
    // register_format), 任意线程快照读: mutex互斥 + 版本号失效通知
    std::vector<std::string> m_registeredExtensions;
    mutable std::mutex m_registeredExtensionsMutex;
    std::atomic<uint64_t> m_registeredExtensionsVersion{0};
    // Extension → plugin index mapping (for file format plugins)
    std::unordered_map<std::string, int> m_extToPluginIdx;

    // Command line arguments (stored at startup for plugin access)
    std::vector<std::string> m_cmdLineArgs;
    std::vector<const char*> m_cmdLineArgPtrs;

    // Legacy state
    std::atomic<bool> m_mpvLoaded{false};
    std::atomic<bool> m_mpvLoading{false};
    std::atomic<bool> m_mpvFailed{false};
    std::atomic<bool> m_pluginsScanning{false};
    std::atomic<bool> m_pluginsScanned{false};  // v4: all DLL scanning complete
    std::thread m_mpvThread;
    // #3115: 扫描线程纳入命名注册表（旧版 detach = 无主线程，unload 只等标志，
    // 超时后 FreeLibrary → 线程仍在 DLL 内执行 = use-after-free）
    fcc::threads::EntryPtr m_scanEntry;
    // (refine3#5) 插件容器锁: m_plugins/m_extToPluginIdx 容器完整性保护 —
    // 写方: 扫描线程(异步 push/扩展名登记)与 toggleMpv/unload(erase/clear);
    // 读方: 主线程 update 每帧快照、编辑器 pageBg 线程与插件线程索引查。
    // 铁律: 锁内禁止调用任何插件代码(init/update/handle_command/shutdown/
    // GetProcAddress 全部锁外) — 插件回调可能重入本类方法, 同线程重锁死锁。
    // 元素指针逃逸生命周期(返回后容器继续增长)归 refine3 项9 渐进组。
    mutable std::mutex m_pluginsMutex;

    // Legacy MPV funcs
    MpvPluginFuncsLegacy m_mpvFuncs{};

    // Input callbacks from plugins
    struct InputCallback {
        bool (*callback)(int, int, int, int, int, void*);
        void* userdata;
    };
    std::vector<InputCallback> m_inputCallbacks;

    // UI draw callbacks (active: v33 ui_draw_set_active — false=本回调
    // 近期无绘制内容, hasDrawCallbacks() 不计入 → 空闲休眠可生效)
    struct UIDrawCallback {
        void (*callback)(void*);
        void* userdata;
        bool active = true;
    };
    std::vector<UIDrawCallback> m_uiDrawCallbacks;
    // v33: 本广播回调内的绘制活动计数(ui_begin/屏幕绘制调用次数)与显式声明
    int m_drawActivityCount = 0;
    int m_drawActiveExplicit = -1;   // -1=未显式声明, 0/1=ui_draw_set_active值

    // Menu items from plugins
    std::vector<MenuItem> m_menuItems;

    // v4: Display override state
    bool m_displayOverrideActive = false;
    std::vector<uint8_t> m_displayOverridePixels;
    int m_displayOverrideW = 0;
    int m_displayOverrideH = 0;
    uint64_t m_displayOverrideVersion = 0;  // incremented on each set/clear
    std::string m_displayOverrideSource;    // v25: source path pushed with pixels (may be empty)
    unsigned int m_displayTexHandle = 0;
    int m_displayTexW = 0;
    int m_displayTexH = 0;

    // Bass-burst drive from airwave (for particle emit boost / ripple impacts)
    float m_bassBurstIntensity = 0;
    float m_bassBurstRemain = 0;

    // v29: pending lyrics rebuild paths (guarded by s_rebuildLyricsMutex in .cpp)
    // Note: queue itself lives in plugin_host.cpp static; here only for docs.

    // SoundField impacts from airwave (for ripples/particles/softbody)
    std::vector<std::tuple<float, float, float>> m_soundFieldImpacts;
    std::mutex m_soundFieldMutex;

    std::string m_lastError;

    // Discovered plugin DLL filenames (for settings UI)
    std::vector<std::string> m_discoveredDLLs;

#ifdef _WIN32
    void* m_mpvDll = nullptr;
#endif
};

// Global accessor
inline PluginHost& plugins() { return PluginHost::instance(); }

// (#13677) 丢弃应用内缩略图缓存条目并重新入队请求：图片保存/持久化后调用，
// 使预览条(filmstrip)立即反映最新画面（含未烘焙特效）。UTF-8 路径与 Lua 侧一致。
void pluginsDropThumbnailCache(const std::string& pathUtf8);
