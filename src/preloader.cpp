// ============================================================================
// icc — 后台图像预加载器实现
// ============================================================================
#include "preloader.h"
#include "image_decoder.h"
#include "texture_cache.h"
#include "gl_helpers.h"
#include "log.h"

#include "stb_image.h"  // 用于 stbi_info_from_memory

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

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
            if (g_preloaderStop.load() && g_preloadQueue.empty()) return;
            if (g_preloadQueue.empty()) continue;
            path = g_preloadQueue.front();
            g_preloadQueue.pop_front();
        }

        // 如果已解码或正在解码则跳过
        {
            std::lock_guard<std::mutex> lk(g_pixelMutex);
            if (g_pixelCache.find(path) != g_pixelCache.end()) continue;
        }
        {
            std::lock_guard<std::mutex> lk(g_decodingMutex);
            if (g_decoding.count(path)) continue;
            g_decoding.insert(path);
        }

        // 探测文件头获取尺寸信息
        {
            FILE* pf = nullptr;
#ifdef _WIN32
            int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
            if (wlen > 0) {
                std::wstring wp(wlen, 0);
                MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wp.data(), wlen);
                pf = _wfopen(wp.c_str(), L"rb");
            }
#else
            pf = fopen(path.c_str(), "rb");
#endif
            if (pf) {
                unsigned char hdr[65536];
                size_t hdrSize = fread(hdr, 1, sizeof(hdr), pf);
                fclose(pf);
                int pw = 0, ph = 0, pch = 0;
                if (stbi_info_from_memory(hdr, (int)hdrSize, &pw, &ph, &pch)) {
                    if (pw > g_maxTextureSize || ph > g_maxTextureSize) {
                        dbgPrint("[预加载] 大图 %dx%d -> 降采样到 GPU 上限 %d\n", pw, ph, g_maxTextureSize);
                    }
                }
            }
        }

        PixelData pd = decodeFileDownsampled(path, g_maxTextureSize);

        {
            std::lock_guard<std::mutex> lk(g_pixelMutex);
            if (pd.pixels) g_pixelCache[path] = pd;
        }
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
    g_preloaderStop.store(true);
    g_preloadCV.notify_all();
    for (auto& t : g_preloaderThreads)
        if (t.joinable()) t.join();
    g_preloaderThreads.clear();
}

void enqueuePreload(const std::string& path) {
    std::lock_guard<std::mutex> lock(g_preloadMutex);
    for (auto& p : g_preloadQueue) if (p == path) return;
    g_preloadQueue.push_back(path);
    g_preloadCV.notify_one();
}
