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
    MEMORYSTATUSEX memInfo;
    memInfo.dwLength = sizeof(memInfo);
    GlobalMemoryStatusEx(&memInfo);
    // 取可用物理内存一半，但硬封顶 2GB，避免大内存机器把预加载/纹理撑到几十 GB
    size_t half = (size_t)memInfo.ullAvailPhys / 2;
    const size_t hardCap = (size_t)2 * 1024 * 1024 * 1024;
    return half < hardCap ? half : hardCap;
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
    for (auto& [k, pd] : g_pixelCache) {
        if (pd.pixels) total += pd.pixels->size();
    }
    return total;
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
    // 未上传/已上传均可踢：GPU 纹理已独立持有像素。硬上限防止预览条把 RGBA 堆到几十 GB。
    const size_t maxBytes = (size_t)512 * 1024 * 1024;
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

// ============================================================================
// 纹理上传辅助（仅主线程）
// ============================================================================
static GLTexture uploadPixelData(const std::string& path, const PixelData& pd) {
    unsigned int tex = gpuCreateTexture(pd.pixels->data(), pd.w, pd.h);

    GLTexture result{tex, pd.w, pd.h,
                     (pd.origW > 0 ? pd.origW : pd.w),
                     (pd.origH > 0 ? pd.origH : pd.h),
                     pd.downsampled,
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
        ct.w = pd.w; ct.h = pd.h;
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
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) return {0, 0, 0, 0, 0, false, 0};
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
GLTexture loadTextureSync(const std::string& path) {
    // 先查缓存
    GLTexture cached = loadTexture(path);
    if (cached.id) return cached;

    // 内嵌图片：直接从内存解码
    if (path == "embedded://fcc.jpg") {
        PixelData pd = decodeEmbedded();
        if (!pd.pixels || pd.w <= 0 || pd.h <= 0) return {0, 0, 0, 0, 0, false, 0};
        std::lock_guard<std::mutex> lock(g_pixelMutex);
        g_pixelCache[path] = pd;
        return uploadPixelData(path, pd);
    }

    // 同步解码
    PixelData pd = decodeFileDownsampled(path, g_maxTextureSize);
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) return {0, 0, 0, 0, 0, false, 0};

    // 存入像素缓存
    {
        std::lock_guard<std::mutex> lock(g_pixelMutex);
        g_pixelCache[path] = pd;
    }
    // 上传到GPU
    return uploadPixelData(path, pd);
}
