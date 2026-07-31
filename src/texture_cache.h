#pragma once
// ============================================================================
// fcc — 纹理 + 像素缓存管理
// 两级缓存：解码后像素（线程间共享）→ GL 纹理（主线程）
// LRU 驱逐策略，动态内存预算
// ============================================================================

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <set>

#include "image_decoder.h"
#include "render_backend.h"

/// GL 纹理缓存条目
struct GLTexture {
    unsigned int id = 0;
    int w = 0, h = 0;
    int origW = 0, origH = 0;   // 原始图像尺寸（降采样前）
    bool downsampled = false;    // 纹理是否被降采样
    size_t lastUsed = 0;
};

/// 像素缓存（解码的 RGBA 数据，预加载器和主线程共享）
extern std::unordered_map<std::string, PixelData> g_pixelCache;
extern std::mutex g_pixelMutex;

/// 解码跟踪（防止后台重复解码）
extern std::set<std::string> g_decoding;
extern std::mutex g_decodingMutex;

/// GL 纹理缓存
extern std::unordered_map<std::string, GLTexture> g_textureCache;
extern std::mutex g_textureMutex;

/// 3D 渲染后端纹理缓存（用于着色器阴影渲染）
extern std::unordered_map<std::string, render::CachedTex> g_texCache3D;
extern std::mutex g_texMutex3D;

/// 上一张图源（在切换过渡期间保护不被驱逐）
extern std::string g_prevSource;

// ---- 内存管理 ----
size_t getMemoryBudget();
size_t getProcessMemory();
size_t estimatePixelCacheSize();

/// 动态 LRU 驱逐：驱逐直到进程内存保持在预算内
void evictTextures(const std::string& protectCurrent, const std::string& protectPrev);

/// 驱逐未上传的像素缓存（预加载积压的主因）。硬上限约 512MB / 48 条。
void evictPixelCache(const std::string& protectCurrent, const std::string& protectPrev);

// ---- 纹理加载（仅主线程 — GL 调用）----
/// 尝试缓存 → 像素缓存 → 上传到 GL
GLTexture loadTexture(const std::string& path);
GLTexture loadTextureFromCache(const std::string& path);
/// 同步加载：缓存miss时直接解码→上传（不经过预加载器，用于首图快速显示）
GLTexture loadTextureSync(const std::string& path);
