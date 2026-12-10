// ============================================================================
// fcc — 后台图像预加载器实现
// ============================================================================
#include "preloader.h"
#include "image_decoder.h"
#include "image_list.h"
#include "fcp_anim_player.h" // 动画fcp跳过预加载(播放器自管渐进解码)
#include "texture_cache.h"
#include "viewer.h"
#include "log.h"

#include <algorithm>
#include <chrono>  // 字节快照节流
#include <mutex>
#ifdef _WIN32
#include <windows.h>  // (#2678) SetThreadPriority(预加载线程降优先级)
#endif

// ============================================================================
// 预加载器状态
// ============================================================================
static std::deque<std::string> g_preloadQueue;
static std::mutex g_preloadMutex;
static std::condition_variable g_preloadCV;
static std::atomic<bool> g_preloaderStop{false};
static std::vector<std::thread> g_preloaderThreads;

// ============================================================================
// 工作线程
// ============================================================================
// (refine3#3) 单项预处理: 跳过判定 + 解码 + 缓存 + 驱逐。自 preloaderWorker
// 循环体拆出供逐项异常装甲(异常路径见调用处 catch)。
static void preloaderProcessItem(const std::string& path) {
    // 跳过视频文件 — 预加载器只处理图片
    if (ImageList::isVideoFile(utf8ToPath(path))) return;
    // 跳过动画fcp: 播放器loadAsync自己做渐进解码;
    // 预加载的静态首帧解码会与播放器抢CPU/IO, 拖慢首帧显示
    {
        auto dot = path.find_last_of('.');
        std::string ext = (dot != std::string::npos) ? path.substr(dot) : "";
        for (auto& c : ext) c = (char)tolower((unsigned char)c);
        if (ext == ".fcc" && FcpAnimPlayer::isAnimatedFile(path)) return;
        // FBX 3D 模型由 FbxPlayer 异步加载软渲染, 图片解码必失败
        // (白耗线程 + 每次浏览 fbx 目录刷"解码失败"日志噪音);
        // glb/glTF 同理(fastgltf 加载器)
        if (ext == ".fbx" || ext == ".glb" || ext == ".gltf") return;
    }

    // 如果已缓存则跳过
    {
        std::lock_guard<std::mutex> lk(g_pixelMutex);
        if (g_pixelCache.find(path) != g_pixelCache.end()) return;
    }
    // 如果正在被其它线程解码则跳过 (避免重复解码阻塞队列)
    {
        std::lock_guard<std::mutex> lk(g_decodingMutex);
        if (g_decoding.count(path)) return;
        g_decoding.insert(path);
    }

    // 预加载: 只解码到出图快速档 (decodeFileQuick + displayQuickDim)。
    // JPEG 走 DCT 精确档位(屏幕短边×0.8 → 32MP图落1/4档~350ms, 旧4096
    // 口径撞1/1全量1.7s/张 — xin预载24张风暴抢满CPU实锤 #2678)。邻居快速
    // 就绪→切图秒出(短暂糊由hi-res升级补锐, enqueueHiResUpgrade缓存<cap
    // 自动触发); 全分辨率不再是预载目标(切图后才需要放大看细节)。
    int quickDim = displayQuickDim();

    PixelData pd = decodeFileQuick(path, quickDim);
    if (pd.pixels) {
        std::lock_guard<std::mutex> lk(g_pixelMutex);
        g_pixelCache[path] = pd;
        dbgPrint("[预加载] 解码完成: %s %dx%d (orig %dx%d)\n",
                 path.c_str(), pd.w, pd.h, pd.origW, pd.origH);
    } else {
        dbgPrint("[预加载] 解码失败: %s\n", path.c_str());
    }
    evictPixelCache(g_viewer.currentSource, g_prevSource);
    {
        std::lock_guard<std::mutex> lk(g_decodingMutex);
        g_decoding.erase(path);
    }
}

static void preloaderWorkerLoop() {
    while (true) {
        std::string path;
        {
            std::unique_lock<std::mutex> lock(g_preloadMutex);
            // (#2678) pending在飞(首图/切图未落定)时挂起消费 — 让出CPU给主链
            // 出图交互; 落定后照常推进邻居预载(秒切语义不变)。150ms轮询唤醒。
            while (!g_preloaderStop.load() &&
                   (g_preloadQueue.empty() || preloadPaused())) {
                g_preloadCV.wait_for(lock, std::chrono::milliseconds(150));
            }
            // 收到停止信号时立即退出，不处理队列中的剩余项
            if (g_preloaderStop.load()) return;
            if (g_preloadQueue.empty()) continue;
            path = g_preloadQueue.front();
            g_preloadQueue.pop_front();
        }

        // (refine3#3) 逐项异常装甲: 单项失败只丢该项, 线程继续服务;
        // catch 内补清 g_decoding — 异常路径漏清会永久卡死该路径的重试。
        try {
            preloaderProcessItem(path);
        } catch (const std::exception& e) {
            LOGW("[预加载] 作业异常(已拦截, 跳过): %s: %s\n", path.c_str(), e.what());
            std::lock_guard<std::mutex> lk(g_decodingMutex);
            g_decoding.erase(path);
        } catch (...) {
            LOGW("[预加载] 作业未知异常(已拦截, 跳过): %s\n", path.c_str());
            std::lock_guard<std::mutex> lk(g_decodingMutex);
            g_decoding.erase(path);
        }
    }
}

static void preloaderWorker() {
#ifdef _WIN32
    // (#2678) 弱机保护: 后台解码线程低于普通优先级 — 主线程(渲染/输入泵/
    // 分块上传)优先吃CPU; xin(UHD620)解码满载风暴饿死主线程实锤(首帧pre段
    // 12.7s、上传被饿13.3s、pres 200-460ms丢鼠标消息)。
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    // (refine3#3) 顶层异常装甲: std::thread 入口逃逸异常 = terminate 全进程
    // (参照 debug_server handleClient 装甲模式)。逐项失败由内层 catch 拦截
    // (preloaderWorkerLoop), 本层只兜队列段罕见异常, 线程带日志退出。
    try {
        preloaderWorkerLoop();
    } catch (const std::exception& e) {
        LOGW("[预加载] worker 顶层异常(已拦截, 线程退出): %s\n", e.what());
    } catch (...) {
        LOGW("[预加载] worker 顶层未知异常(已拦截, 线程退出)\n");
    }
}

// ============================================================================
// API
// ============================================================================
void startPreloader() {
    if (!g_preloaderThreads.empty()) return;
    g_preloaderStop.store(false);
    // (#2606#12285) 充分利用硬件: 下限2→4(小核机器也够并行), 上限8→16
    // (EPYC等大核机器不再被砍半限死; 解码是后台CPU负载, 渲染线程有独占核)
    int nThreads = std::max(4, std::min(16, (int)std::thread::hardware_concurrency() / 2));
    for (int i = 0; i < nThreads; i++)
        g_preloaderThreads.emplace_back(preloaderWorker);
    dbgPrint("[预加载] 启动 %d 个线程\n", nThreads);
}

void stopPreloader() {
    // 先清空队列，确保正在解码的线程完成后立即退出（不再处理剩余项）
    {
        std::lock_guard<std::mutex> lock(g_preloadMutex);
        g_preloadQueue.clear();
    }
    g_preloaderStop.store(true);
    g_preloadCV.notify_all();
    for (auto& t : g_preloaderThreads)
        if (t.joinable()) t.join();
    g_preloaderThreads.clear();
}

void enqueuePreload(const std::string& path) {
    // 像素缓存已用满内存预算时不再堆积预读，避免预览滚动时解码队列无限涨。
    // 预算基于实际系统空闲内存（不再硬编码 512MB）。
    // 字节总量 100ms 节流快照 — 滚动连发时(一次导航可触发多个邻居
    // enqueue)避免高频锁内 O(n) 遍历求总字节。准入判断是启发式
    // (还有 48 条上限 + evict 兜底), 无需逐次精确。
    auto bytesNow = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    static std::mutex s_snapMutex;
    static size_t s_cachedBytes = 0;
    static int64_t s_cachedAt = 0;
    const int64_t nowMs = bytesNow();
    {
        std::lock_guard<std::mutex> slk(s_snapMutex);
        if (nowMs - s_cachedAt >= 100) {
            std::lock_guard<std::mutex> lk(g_pixelMutex);
            size_t b = 0;
            for (auto& [k, pd] : g_pixelCache)
                if (pd.pixels) b += pd.pixels->size();
            s_cachedBytes = b;
            s_cachedAt = nowMs;
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_pixelMutex);
        if (g_pixelCache.find(path) != g_pixelCache.end()) {
            dbgPrint("[预加载] 跳过(已在像素缓存): %s\n", path.c_str());
            return;
        }
        // (#2606#12285) 废除48条人为上限 — 字节预算(启动空闲×2/3)是唯一约束,
        // 大内存机器满负荷利用(快照≤100ms陈旧, 可容忍)。
        if (s_cachedBytes >= getMemoryBudget()) {
            dbgPrint("[预加载] 拒绝入队(预算满): %s bytes=%.1fMB budget=%.1fMB\n",
                     path.c_str(), (double)s_cachedBytes/(1024*1024),
                     (double)getMemoryBudget()/(1024*1024));
            return;
        }
    }
    std::lock_guard<std::mutex> lock(g_preloadMutex);
    for (auto& p : g_preloadQueue) if (p == path) return;
    // 队列也硬封顶
    if (g_preloadQueue.size() >= 24) {
        dbgPrint("[预加载] 拒绝入队(队列满 %zu): %s\n", g_preloadQueue.size(), path.c_str());
        return;
    }
    g_preloadQueue.push_back(path);
    dbgPrint("[预加载] 入队: %s (队列长度%zu)\n", path.c_str(), g_preloadQueue.size());
    g_preloadCV.notify_one();
}
