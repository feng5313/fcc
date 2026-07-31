// ============================================================================
// fcc — 后台图像预加载器实现
// ============================================================================
#include "preloader.h"
#include "image_decoder.h"
#include "image_list.h"
#include "texture_cache.h"
#include "gl_helpers.h"
#include "viewer.h"
#include "log.h"

#include <algorithm>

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

        // 如果已缓存或正在解码则跳过
        {
            std::lock_guard<std::mutex> lk(g_pixelMutex);
            if (g_pixelCache.find(path) != g_pixelCache.end()) continue;
        }
        {
            std::lock_guard<std::mutex> lk(g_decodingMutex);
            if (g_decoding.count(path)) continue;
            g_decoding.insert(path);
        }

        // 两阶段预加载:
        // 1. 先 decodeFileQuick (屏幕尺寸, JPEG 走 DCT transform 极快 ~10ms)
        //    → 用户切图时立即命中缓存秒切, 无需等全分辨率解码.
        // 2. 再 decodeFileDownsampled (全分辨率, 慢) 覆盖缓存, 为放大查看准备.
        //    仅当 quick 是降采样的 (原图大于屏幕) 才升级, 否则跳过省 CPU.
        int screenMax = (int)std::max(g_viewer.screenW, g_viewer.screenH);
        if (screenMax <= 0) screenMax = 1920;
        int quickDim = screenMax + screenMax / 4;  // 屏幕 1.25 倍

        PixelData quickPd = decodeFileQuick(path, quickDim);
        if (quickPd.pixels) {
            std::lock_guard<std::mutex> lk(g_pixelMutex);
            g_pixelCache[path] = quickPd;
        }
        // 全分辨率升级 (仅当 quick 降采样过, 即原图大于屏幕)
        if (quickPd.pixels && quickPd.downsampled &&
            (quickPd.origW > quickPd.w || quickPd.origH > quickPd.h)) {
            PixelData fullPd = decodeFileDownsampled(path, g_maxTextureSize);
            if (fullPd.pixels) {
                std::lock_guard<std::mutex> lk(g_pixelMutex);
                g_pixelCache[path] = fullPd;
            }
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
    int nThreads = std::max(2, std::min(8, (int)std::thread::hardware_concurrency() / 2));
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
    {
        std::lock_guard<std::mutex> lk(g_pixelMutex);
        size_t bytes = 0;
        for (auto& [k, pd] : g_pixelCache) {
            if (pd.pixels) bytes += pd.pixels->size();
        }
        if (g_pixelCache.size() >= 48 || bytes >= getMemoryBudget())
            return;
    }
    std::lock_guard<std::mutex> lock(g_preloadMutex);
    for (auto& p : g_preloadQueue) if (p == path) return;
    // 队列也硬封顶
    if (g_preloadQueue.size() >= 24) return;
    g_preloadQueue.push_back(path);
    g_preloadCV.notify_one();
}
