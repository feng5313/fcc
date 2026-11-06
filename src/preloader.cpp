// ============================================================================
// fcc — 后台图像预加载器实现
// ============================================================================
#include "preloader.h"
#include "image_decoder.h"
#include "image_list.h"
#include "fcp_anim_player.h" // 动画fcp跳过预加载(播放器自管渐进解码)
#include "texture_cache.h"
#include "gl_helpers.h"
#include "viewer.h"
#include "log.h"

#include <algorithm>
#include <chrono>  // 字节快照节流
#include <mutex>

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
static void preloaderWorker() {
    while (true) {
        std::string path;
        {
            std::unique_lock<std::mutex> lock(g_preloadMutex);
            g_preloadCV.wait(lock, [] { return g_preloaderStop.load() || !g_preloadQueue.empty(); });
            // 收到停止信号时立即退出，不处理队列中的剩余项
            if (g_preloaderStop.load()) return;
            if (g_preloadQueue.empty()) continue;
            path = g_preloadQueue.front();
            g_preloadQueue.pop_front();
        }

        // 跳过视频文件 — 预加载器只处理图片
        if (ImageList::isVideoFile(utf8ToPath(path))) continue;
        // 跳过动画fcp: 播放器loadAsync自己做渐进解码;
        // 预加载的静态首帧解码会与播放器抢CPU/IO, 拖慢首帧显示
        {
            auto dot = path.find_last_of('.');
            std::string ext = (dot != std::string::npos) ? path.substr(dot) : "";
            for (auto& c : ext) c = (char)tolower((unsigned char)c);
            if (ext == ".fcc" && FcpAnimPlayer::isAnimatedFile(path)) continue;
            // FBX 3D 模型由 FbxPlayer 异步加载软渲染, 图片解码必失败
            // (白耗线程 + 每次浏览 fbx 目录刷"解码失败"日志噪音);
            // glb/glTF 同理(fastgltf 加载器)
            if (ext == ".fbx" || ext == ".glb" || ext == ".gltf") continue;
        }

        // 如果已缓存则跳过
        {
            std::lock_guard<std::mutex> lk(g_pixelMutex);
            if (g_pixelCache.find(path) != g_pixelCache.end()) continue;
        }
        // 如果正在被其它线程解码则跳过 (避免重复解码阻塞队列)
        {
            std::lock_guard<std::mutex> lk(g_decodingMutex);
            if (g_decoding.count(path)) continue;
            g_decoding.insert(path);
        }

        // 预加载: 只解码到上传上限 (decodeFileQuick).
        // JPEG 走 DCT transform ~10ms/张, 所有邻居快速就绪 → 切图秒切.
        // 全分辨率升级由 enqueueHiResUpgrade 在切图后按需触发 (放大看细节才需要;
        // 全分辨率预加载大图 stb 解码 1-2 秒/张, 邻居来不及就绪 → 切图 miss → 卡顿).
        // quickDim 与上传口径(uploadCapDim)统一: 解码一次到位即最终尺寸,
        // 上传零二次降采样, hi-res 升级直接跳过(缓存已达cap) — 消除
        // 旧版 4800 解码→4096 主线程降采样卡顿+二次全量解码的双重浪费。
        int quickDim = uploadCapDim();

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
