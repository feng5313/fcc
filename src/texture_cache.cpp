// ============================================================================
// fcc — 纹理 + 像素缓存管理实现
// ============================================================================
#include "texture_cache.h"
#include "render_backend.h"
#include "log.h"
#include "viewer.h"
#include "config.h"
#include "gl_helpers.h"  // g_maxTextureSize
#include "stb_image.h"
#include "fcc_jpg.h"
#include "softbody_render.h"  // suppressTextureRebuildFrames
#include "photo_editor/editor.h"

#include <atomic>   // #1797 B3: getMemoryBudget 节流缓存
#include <chrono>   // #1797 B3

#ifdef FCC_USE_DX11
extern "C" uint32_t dx11CreateTexture(const uint8_t*, int, int);
extern "C" void dx11DestroyTexture(uint32_t);
#else
#include "imgui_impl_opengl3_loader.h"
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#endif

#include <algorithm>
#include <cmath>
#include <set>
#include <thread>

// ============================================================================
// 像素缓存（解码的 RGBA，预加载器和主线程共享）
// ============================================================================
std::unordered_map<std::string, PixelData> g_pixelCache;
std::mutex g_pixelMutex;

// 解码跟踪
std::set<std::string> g_decoding;
std::mutex g_decodingMutex;

// GL 纹理缓存
std::unordered_map<std::string, GLTexture> g_textureCache;
std::mutex g_textureMutex;
size_t g_accessCounter = 0;

// 3D 渲染后端纹理缓存
std::unordered_map<std::string, render::CachedTex> g_texCache3D;
std::mutex g_texMutex3D;

// 上一张图源（切换过渡期间保护不被驱逐）
std::string g_prevSource;

// ============================================================================
// 内存管理
// ============================================================================
size_t getMemoryBudget() {
#ifdef _WIN32
    // #1797 B3: 2秒节流缓存 — 预算是慢变量(系统空闲内存/2), 原每次调用
    // GlobalMemoryStatusEx 系统调用, enqueuePreload 滚动连发时重复开销大。
    // 无锁快路径: 原子读缓存; 过期时单线程刷新(CAS 失败者直接复用旧值)。
    static std::atomic<int64_t> s_lastMs{0};
    static std::atomic<size_t> s_cached{0};
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t last = s_lastMs.load(std::memory_order_relaxed);
    if (nowMs - last >= 2000) {
        if (s_lastMs.compare_exchange_strong(last, nowMs, std::memory_order_relaxed)) {
            MEMORYSTATUSEX memInfo;
            memInfo.dwLength = sizeof(memInfo);
            GlobalMemoryStatusEx(&memInfo);
            // 完全以系统实际可用物理内存为准（取一半，保留给系统/其它进程）。
            // 不再硬封顶：大内存机器可充分利用全部空闲内存。
            s_cached.store((size_t)memInfo.ullAvailPhys / 2, std::memory_order_relaxed);
        }
    }
    return s_cached.load(std::memory_order_relaxed);
#else
    return (size_t)4 * 1024 * 1024 * 1024; // 4GB 回退值
#endif
}

size_t getProcessMemory() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        return pmc.WorkingSetSize;
    return 0;
#else
    return 0;
#endif
}

size_t estimatePixelCacheSize() {
    size_t total = 0;
    std::lock_guard<std::mutex> lk(g_pixelMutex);
    for (auto& [k, pd] : g_pixelCache) {
        if (pd.pixels) total += pd.pixels->size();
    }
    return total;
}

// 当前可用于加载单张图片的字节数。
// 思路：GlobalMemoryStatusEx 返回的 ullAvailPhys 已经是"系统级"实际空闲物理内存
// （已扣除当前进程和其它进程的物理内存占用），所以无需再减 pixelCache 占用。
// 只需保留 256MB 安全裕度（防止逼近 OOM 时系统开始交换/杀进程）。
// 下限保证至少能加载一张 64x64 的最小图（避免极端情况返回 0 导致无法显示任何东西）。
size_t getAvailableImageBudget() {
#ifdef _WIN32
    MEMORYSTATUSEX memInfo;
    memInfo.dwLength = sizeof(memInfo);
    GlobalMemoryStatusEx(&memInfo);
    const size_t sysAvail = (size_t)memInfo.ullAvailPhys;
    const size_t safetyMargin = (size_t)256 * 1024 * 1024;
    size_t avail = (sysAvail > safetyMargin) ? (sysAvail - safetyMargin) : 0;
    // 下限：保证最小可显示
    const size_t minFloor = (size_t)64 * 64 * 4;
    return avail < minFloor ? minFloor : avail;
#else
    return (size_t)4 * 1024 * 1024 * 1024;
#endif
}

// 给定图像原始尺寸和字节预算，计算实际可安全解码的最大 maxDim。
// 若 (origW*origH*4) 已在预算内，原样返回 maxDim；
// 否则按等比缩小 maxDim 直到 RGBA 字节数 ≤ budgetBytes。
// origW/origH<=0 时原样返回 maxDim（无法估算）。
int clampMaxDimByBudget(int origW, int origH, int maxDim, size_t budgetBytes) {
    if (origW <= 0 || origH <= 0) return maxDim;
    if (maxDim <= 0) return maxDim;
    if (budgetBytes == 0) return maxDim;  // 无法判断，保守返回原值

    // 等比缩放后的目标尺寸不超过 maxDim；估算 RGBA 字节数
    double scale = std::min((double)maxDim / origW, (double)maxDim / origH);
    if (scale > 1.0) scale = 1.0;  // 不放大
    double tW = origW * scale;
    double tH = origH * scale;
    double neededBytes = tW * tH * 4.0;

    if (neededBytes <= (double)budgetBytes) return maxDim;

    // 需要进一步缩小：求新的 scale 使 (origW*s)*(origH*s)*4 <= budget
    // s² <= budget / (origW*origH*4)
    double s = sqrt((double)budgetBytes / ((double)origW * (double)origH * 4.0));
    int newMax = (int)std::floor((double)std::max(origW, origH) * s);
    if (newMax < 16) newMax = 16;  // 极端情况也保证最小 16x16
    if (newMax > maxDim) newMax = maxDim;
    return newMax;
}

// ============================================================================
// 跨后端纹理创建/销毁
// ============================================================================
static unsigned int gpuCreateTexture(const uint8_t* rgba, int w, int h) {
#ifdef FCC_USE_DX11
    return dx11CreateTexture(rgba, w, h);
#else
    unsigned int tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812F);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x812F);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
#endif
}

static void gpuDestroyTexture(unsigned int id) {
    if (!id) return;
#ifdef FCC_USE_DX11
    dx11DestroyTexture(id);
#else
    glDeleteTextures(1, &id);
#endif
}

// #1550: 销毁动画播放器创建的 viewer 独占纹理（双后端安全）
void destroyAnimOwnedTexture(unsigned int texId) {
    gpuDestroyTexture(texId);
}

// ============================================================================
// LRU 驱逐
// ============================================================================
void evictTextures(const std::string& protectCurrent, const std::string& protectPrev) {
    size_t budget = getMemoryBudget();
    for (int safety = 0; safety < 1000; safety++) {
        size_t procMem = getProcessMemory();
        if (procMem <= budget && g_textureCache.size() <= 500) break;

        // 找到最旧的条目
        std::string oldestKey;
        size_t oldestTime = SIZE_MAX;
        for (auto& [k, t] : g_textureCache) {
            if (k == protectCurrent || k == protectPrev) continue;
            if (t.lastUsed < oldestTime) {
                oldestTime = t.lastUsed;
                oldestKey = k;
            }
        }
        if (oldestKey.empty()) break;

        auto& t = g_textureCache[oldestKey];
        gpuDestroyTexture(t.id);

        {
            std::lock_guard<std::mutex> lk(g_texMutex3D);
            g_texCache3D.erase(oldestKey);
        }
        {
            std::lock_guard<std::mutex> plk(g_pixelMutex);
            g_pixelCache.erase(oldestKey);
        }
        g_textureCache.erase(oldestKey);
    }
}

void evictPixelCache(const std::string& protectCurrent, const std::string& protectPrev) {
    // 未上传/已上传均可踢：GPU 纹理已独立持有像素。
    // 预算基于实际系统空闲内存（不再硬编码 512MB）。
    // 大内存机器可充分利用全部空闲内存。
    const size_t maxBytes = getMemoryBudget();
    const size_t maxEntries = 48;

    std::lock_guard<std::mutex> plk(g_pixelMutex);
    for (int safety = 0; safety < 1000; safety++) {
        size_t bytes = 0;
        for (auto& [k, pd] : g_pixelCache) {
            if (pd.pixels) bytes += pd.pixels->size();
        }
        if (bytes <= maxBytes && g_pixelCache.size() <= maxEntries)
            break;

        std::string victim;
        size_t victimBytes = 0;
        for (auto& [k, pd] : g_pixelCache) {
            if (k == protectCurrent || k == protectPrev) continue;
            size_t sz = pd.pixels ? pd.pixels->size() : 0;
            if (victim.empty() || sz > victimBytes) {
                victim = k;
                victimBytes = sz;
            }
        }
        if (victim.empty()) break;
        g_pixelCache.erase(victim);
    }
}

void invalidateTexture(const std::string& path) {
    if (path.empty()) return;
    auto it = g_textureCache.find(path);
    if (it != g_textureCache.end()) {
        gpuDestroyTexture(it->second.id);
        g_textureCache.erase(it);
    }
    {
        std::lock_guard<std::mutex> plk(g_pixelMutex);
        g_pixelCache.erase(path);
    }
    {
        std::lock_guard<std::mutex> lk(g_texMutex3D);
        g_texCache3D.erase(path);
    }
}

// ============================================================================
// 纹理上传辅助（仅主线程）
// ============================================================================
static GLTexture uploadPixelData(const std::string& path, const PixelData& pd) {
    int upW = pd.w;
    int upH = pd.h;
    std::vector<uint8_t> downsampledBuf;
    const uint8_t* upPixels = pd.pixels->data();

    // ====== 大图上传前智能降采样 ======
    // 超大图(如 5436x7680, 167MB RGBA)直接 glTexSubImage2D/DX11 CreateTexture2D
    // 会卡主线程数百 ms~2 秒. 但屏幕分辨率有限(通常 ≤2560x1440), 超过屏幕 2 倍
    // 的纹理细节肉眼无法分辨, 纯属浪费 PCIe 带宽和 GPU 显存.
    // 策略: 若像素尺寸 > max(screenW, screenH) * 2, 在 CPU 端 box-filter 降采样
    // 到屏幕 2 倍再上传. origW/origH 保留原始尺寸 (mesh/UV 基于原始尺寸, 无视觉差异).
    {
        int screenMax = (int)std::max(g_viewer.screenW, g_viewer.screenH);
        if (screenMax <= 0) screenMax = 1920;
        int uploadCap = screenMax * 2;  // 屏幕短边 2 倍, 覆盖放大场景
        if (uploadCap < 1024) uploadCap = 1024;
        if (uploadCap > 4096) uploadCap = 4096;

        if (upW > uploadCap || upH > uploadCap) {
            double scale = std::min((double)uploadCap / upW, (double)uploadCap / upH);
            int tW = (int)(upW * scale);
            int tH = (int)(upH * scale);
            if (tW < 1) tW = 1;
            if (tH < 1) tH = 1;
            downsampledBuf.resize((size_t)tW * tH * 4);
            // box-filter 区域平均降采样
            for (int dy = 0; dy < tH; dy++) {
                int srcY0 = (int)((double)dy / scale);
                int srcY1 = (int)((double)(dy + 1) / scale);
                if (srcY1 <= srcY0) srcY1 = srcY0 + 1;
                if (srcY1 > upH) srcY1 = upH;
                for (int dx = 0; dx < tW; dx++) {
                    int srcX0 = (int)((double)dx / scale);
                    int srcX1 = (int)((double)(dx + 1) / scale);
                    if (srcX1 <= srcX0) srcX1 = srcX0 + 1;
                    if (srcX1 > upW) srcX1 = upW;
                    int r = 0, g = 0, b = 0, a = 0, cnt = 0;
                    for (int sy = srcY0; sy < srcY1; sy++) {
                        const uint8_t* row = upPixels + ((size_t)sy * upW + srcX0) * 4;
                        for (int sx = srcX0; sx < srcX1; sx++) {
                            r += row[0]; g += row[1]; b += row[2]; a += row[3];
                            row += 4; cnt++;
                        }
                    }
                    if (cnt <= 0) cnt = 1;
                    uint8_t* dst = downsampledBuf.data() + ((size_t)dy * tW + dx) * 4;
                    dst[0] = (uint8_t)(r / cnt);
                    dst[1] = (uint8_t)(g / cnt);
                    dst[2] = (uint8_t)(b / cnt);
                    dst[3] = (uint8_t)(a / cnt);
                }
            }
            dbgPrint("[纹理上传] 大图降采样: %dx%d -> %dx%d (屏幕上限 %d, 省 %.1fMB) (%s)\n",
                     upW, upH, tW, tH, uploadCap,
                     ((double)(upW * upH - tW * tH) * 4) / (1024.0 * 1024.0),
                     path.c_str());
            upPixels = downsampledBuf.data();
            upW = tW;
            upH = tH;
        }
    }

    unsigned int tex = gpuCreateTexture(upPixels, upW, upH);

    GLTexture result{tex, upW, upH,
                     (pd.origW > 0 ? pd.origW : pd.w),
                     (pd.origH > 0 ? pd.origH : pd.h),
                     pd.downsampled || (upW != pd.w),
                     ++g_accessCounter};
    {
        std::lock_guard<std::mutex> lock(g_textureMutex);
        g_textureCache[path] = result;
        evictTextures(g_viewer.currentSource, g_prevSource);
    }
    evictPixelCache(g_viewer.currentSource, g_prevSource);
    // 同步 3D 后端纹理缓存
    if (render::g_backend) {
        std::lock_guard<std::mutex> lk(g_texMutex3D);
        render::CachedTex ct;
        ct.handle = (render::TexHandle)tex;
        ct.w = upW; ct.h = upH;
        g_texCache3D[path] = ct;
    }
    return result;
}

// ============================================================================
// loadTextureFromCache — 仅检查缓存（无文件 I/O）
// ============================================================================
GLTexture loadTextureFromCache(const std::string& path) {
    {
        std::lock_guard<std::mutex> lock(g_textureMutex);
        auto it = g_textureCache.find(path);
        if (it != g_textureCache.end() && it->second.id != 0) {
            it->second.lastUsed = ++g_accessCounter;
            return it->second;
        }
    }
    PixelData pd;
    {
        std::lock_guard<std::mutex> lock(g_pixelMutex);
        auto it = g_pixelCache.find(path);
        if (it != g_pixelCache.end() && it->second.pixels) {
            pd = it->second;
        }
    }
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) return {0, 0, 0};
    return uploadPixelData(path, pd);
}

// ============================================================================
// loadTexture — 缓存 → 像素缓存 → 上传
// ============================================================================
GLTexture loadTexture(const std::string& path) {
    {
        std::lock_guard<std::mutex> lock(g_textureMutex);
        auto it = g_textureCache.find(path);
        if (it != g_textureCache.end() && it->second.id != 0) {
            it->second.lastUsed = ++g_accessCounter;
            dbgPrint("[loadTexture] GL纹理缓存命中: %s %dx%d\n", path.c_str(), it->second.w, it->second.h);
            return it->second;
        }
    }
    PixelData pd;
    {
        std::lock_guard<std::mutex> lock(g_pixelMutex);
        auto it = g_pixelCache.find(path);
        if (it != g_pixelCache.end() && it->second.pixels) {
            pd = it->second;
        }
    }
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
        dbgPrint("[loadTexture] 完全miss (无GL纹理, 无像素缓存): %s\n", path.c_str());
        return {0, 0, 0, 0, 0, false, 0};
    }
    dbgPrint("[loadTexture] 像素缓存命中, 上传GPU: %s %dx%d\n", path.c_str(), pd.w, pd.h);
    return uploadPixelData(path, pd);
}

// 从内存解码内嵌图片
static PixelData decodeEmbedded() {
    int w, h, ch;
    stbi_uc* px = stbi_load_from_memory(fcc_jpg_data, (int)::fcc_jpg_size, &w, &h, &ch, 4);
    if (!px) return {};
    auto buf = std::make_shared<std::vector<uint8_t>>(
        px, px + (size_t)w * h * 4);
    stbi_image_free(px);
    PixelData pd;
    pd.pixels = buf;
    pd.w = w;
    pd.h = h;
    pd.origW = w;
    pd.origH = h;
    pd.downsampled = false;
    return pd;
}

// ============================================================================
// loadTextureSync — cache miss时直接解码（用于首图快速显示）
// ============================================================================
GLTexture loadTextureSync(const std::string& path, int quickMaxDim) {
    // 先查缓存
    GLTexture cached = loadTexture(path);
    if (cached.id) return cached;

    // 内嵌图片：直接从内存解码
    if (path == "embedded://fcc.jpg") {
        PixelData pd = decodeEmbedded();
        if (!pd.pixels || pd.w <= 0 || pd.h <= 0)
            return {0, 0, 0, 0, 0, false, 0};
        // 先写入像素缓存（短暂加锁），不能持有锁调用 uploadPixelData（其内部 evictTextures/evictPixelCache 会重入 g_pixelMutex → 死锁）
        {
            std::lock_guard<std::mutex> lock(g_pixelMutex);
            g_pixelCache[path] = pd;
        }
        return uploadPixelData(path, pd);
    }

    // quickMaxDim>0: 走快速缩略图路径（渐进式加载首屏）
    // quickMaxDim=0: 走原有全分辨率降采样路径（向后兼容）
    PixelData pd = (quickMaxDim > 0)
                       ? decodeFileQuick(path, quickMaxDim)
                       : decodeFileDownsampled(path, g_maxTextureSize);
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) return {0, 0, 0, 0, 0, false, 0};

    // 存入像素缓存
    {
        std::lock_guard<std::mutex> lock(g_pixelMutex);
        g_pixelCache[path] = pd;
    }
    // 上传到GPU
    return uploadPixelData(path, pd);
}

// ============================================================================
// 渐进式加载：全分辨率升级管线
// 思路：当前 g_pixelCache[path] 已是屏幕尺寸缩略图；预加载器会因
// "已在缓存" 跳过它。这里用独立线程解码全分辨率，覆盖缓存并标记 pending，
// 主循环 pollHiResUpgrade() 检测并替换当前 viewer 纹理。
// ============================================================================
static std::set<std::string> g_pendingHiResUpgrade;
static std::mutex g_pendingHiResMutex;
static std::set<std::string> g_hiResInFlight;  // 防止重复入队
static std::mutex g_hiResInFlightMutex;

// ====== 异步 quick 解码管线 ======
// 工作线程: decodeFileQuick 解码屏幕尺寸缩略图 → 写入 g_pixelCache
// 主线程: pending handler 调用 loadTexture(pendingImagePath) 触发 GL 上传 + 切图
// (loadTexture 内部 uploadPixelData 是 GL 调用, 必须在主线程)
static std::set<std::string> g_quickInFlight;  // 防止重复入队
static std::mutex g_quickInFlightMutex;

// 记录 quick 出图（屏幕尺寸缩略图）的全局时间戳，
// 用于 pollHiResUpgrade 判断 hi-res 升级是否紧随 quick（决定是否抑制 rebuild）
static double g_lastQuickShowTime = 0.0;
void markQuickShowTime(double t) { g_lastQuickShowTime = t; }

void enqueueQuickDecode(const std::string& path, int maxDim) {
    if (path.empty()) return;
    if (maxDim <= 0) return;
    if (path.substr(0, 10) == "embedded:/") return;

    {
        std::lock_guard<std::mutex> lk(g_quickInFlightMutex);
        if (g_quickInFlight.count(path)) return;  // 已在解码
        g_quickInFlight.insert(path);
    }

    std::thread([path, maxDim]() {
        double tStart = 0;
#ifdef _WIN32
        LARGE_INTEGER f, c1, c2;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&c1);
        tStart = (double)c1.QuadPart / (double)f.QuadPart;
#endif
        // 异步解码屏幕尺寸缩略图（WIC scaler / stb box-filter）
        PixelData pd = decodeFileQuick(path, maxDim);
#ifdef _WIN32
        QueryPerformanceCounter(&c2);
        double tEnd = (double)c2.QuadPart / (double)f.QuadPart;
#else
        double tEnd = 0;
#endif
        if (pd.pixels && pd.w > 0 && pd.h > 0) {
            // 工作线程只写像素缓存（不能调用 GL）
            std::lock_guard<std::mutex> lk(g_pixelMutex);
            g_pixelCache[path] = pd;
            dbgPrint("[渐进加载] quick解码完成: %s %dx%d (orig %dx%d) 耗时%.0fms\n",
                     path.c_str(), pd.w, pd.h, pd.origW, pd.origH,
                     (tEnd - tStart) * 1000.0);
        } else {
            dbgPrint("[渐进加载] quick解码失败: %s 耗时%.0fms\n",
                     path.c_str(), (tEnd - tStart) * 1000.0);
        }
        std::lock_guard<std::mutex> lk(g_quickInFlightMutex);
        g_quickInFlight.erase(path);
    }).detach();
}

bool pollQuickDecode() {
    // 不需要单独 poller: pendingImagePath + loadTexture 已在主循环 pending handler 中
    // 处理 GL 上传 + 切图. 这里保留接口为空操作, 兼容现有调用约定.
    return false;
}

// #7293: 查询quick解码是否在飞(主循环超时判定用: 在飞=正常等待, 不在飞=已失败)
bool quickDecodeInFlight(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_quickInFlightMutex);
    return g_quickInFlight.count(path) > 0;
}

void enqueueHiResUpgrade(const std::string& path) {
    if (path.empty()) return;
    // 内嵌图片不需要升级
    if (path.substr(0, 10) == "embedded:/") return;

    {
        std::lock_guard<std::mutex> lk(g_hiResInFlightMutex);
        if (g_hiResInFlight.count(path)) return;  // 已在解码
        g_hiResInFlight.insert(path);
    }

    std::thread([path]() {
        // 后台升级前再次检查内存预算——如果系统空闲内存不足以容纳全分辨率版本，
        // 跳过本次升级（decodeFileDownsampled 内部也会按预算钳制 maxDim）。
        PixelData pd = decodeFileDownsampled(path, g_maxTextureSize);
        if (pd.pixels && pd.w > 0 && pd.h > 0) {
            // 覆盖像素缓存（之前是缩略图）
            {
                std::lock_guard<std::mutex> lk(g_pixelMutex);
                g_pixelCache[path] = pd;
            }
            // 标记待替换
            std::lock_guard<std::mutex> lk(g_pendingHiResMutex);
            g_pendingHiResUpgrade.insert(path);
            dbgPrint("[渐进加载] 全分辨率解码完成: %s %dx%d\n",
                     path.c_str(), pd.w, pd.h);
        } else {
            dbgPrint("[渐进加载] 全分辨率解码失败: %s\n", path.c_str());
        }
        std::lock_guard<std::mutex> lk(g_hiResInFlightMutex);
        g_hiResInFlight.erase(path);
    }).detach();
}

void pollHiResUpgrade() {
    std::string readyPath;
    PixelData pd;
    // 取出第一个就绪项（通常只有当前 viewer 在显示的那张）
    {
        std::lock_guard<std::mutex> lk(g_pendingHiResMutex);
        if (g_pendingHiResUpgrade.empty()) return;
        // 优先匹配 currentSource
        auto it = g_pendingHiResUpgrade.find(g_viewer.currentSource);
        if (it == g_pendingHiResUpgrade.end()) {
            // currentSource 没有待升级项，丢弃其它过期请求（用户已切走）
            g_pendingHiResUpgrade.clear();
            return;
        }
        readyPath = *it;
        g_pendingHiResUpgrade.erase(it);
    }

    // 仅替换当前显示的图（避免后台替换一张没人看的图）
    if (readyPath != g_viewer.currentSource) return;

    {
        std::lock_guard<std::mutex> lk(g_pixelMutex);
        auto it = g_pixelCache.find(readyPath);
        if (it == g_pixelCache.end() || !it->second.pixels) return;
        pd = it->second;
    }

    // 同尺寸/更小：无需替换（可能是并发导致的旧数据）
    if (pd.w <= g_viewer.currentTexW && pd.h <= g_viewer.currentTexH) return;

    // #1550: 动画独占纹理不参与 hi-res 升级（动画不走 pixelCache；
    // 若此时刻恰为动画纹理，销毁会令播放器纹理悬空 — 跳过）
    if (g_viewer.textureIsAnimOwned) return;

    // 销毁旧预览纹理
    if (g_viewer.textureId) {
        unsigned int oldId = (unsigned int)(intptr_t)g_viewer.textureId;
        gpuDestroyTexture(oldId);
    }

    // 上传全分辨率纹理（复用 uploadPixelData，更新 g_textureCache）
    GLTexture newTex = uploadPixelData(readyPath, pd);

    // 同步 viewer 状态
    g_viewer.textureId = (ImTextureID)(intptr_t)newTex.id;
    g_viewer.textureIsAnimOwned = false;
    g_viewer.currentTexW = newTex.w;
    g_viewer.currentTexH = newTex.h;
    g_viewer.imageDownsampled = newTex.downsampled;
    // 更新原始尺寸（避免后续 fit-to-screen 计算用错尺寸）
    int idx = g_viewer.images.currentIndex();
    g_viewer.images.setDimensions(idx, newTex.origW, newTex.origH);

    // ============================================================
    // 条件性抑制 rebuild：
    // - 若 quick 出图到 hi-res 升级间隔 < 0.5s，说明物理还没机会展开，
    //   不抑制——让 textureChanged 正常触发 rebuild + applyImpulse，
    //   物理效果基于正确的全分辨率像素重新启动冲量。
    // - 若间隔 ≥ 0.5s，说明布料已经在动，按原逻辑抑制 4 帧防止拍平。
    // ============================================================
    // ============================================================
    // hi-res 升级 = 同一张图分辨率变化. mesh UV 是归一化的, 分辨率变化无需 rebuild.
    // 统一标记为"仅内容替换":
    //   - 同步 s_lastTextureId (允许直接渲染新纹理, 不 hold frame)
    //   - 跳过 rebuild (mesh 不变)
    //   - 跳过 applyImpulse (避免对同一张图二次冲击, 用户已反馈过"抖2次")
    // 旧的"间隔<0.5s 触发 rebuild+impulse"逻辑是错误的, 已移除.
    // ============================================================
    noteTextureContentOnlySwap();
    dbgPrint("[渐进加载] 纹理升级完成 (仅内容替换, 跳过rebuild+impulse): %s %dx%d -> %dx%d\n",
             readyPath.c_str(), newTex.origW, newTex.origH, newTex.w, newTex.h);
}
