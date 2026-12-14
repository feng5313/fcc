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

/// 纹理缓存条目（DX11 句柄 + 尺寸/上传状态）
struct TexCacheEntry {
    unsigned int id = 0;
    int w = 0, h = 0;
    int origW = 0, origH = 0;   // 原始图像尺寸（降采样前）
    bool downsampled = false;    // 纹理是否被降采样
    bool uploading = false;      // 分块上传进行中（内容不完整，禁止上屏；
                                 // pollChunkedTextureUploads 完成后登记缓存）
    size_t lastUsed = 0;
};

/// 像素缓存（解码的 RGBA 数据，预加载器和主线程共享）
extern std::unordered_map<std::string, PixelData> g_pixelCache;
extern std::mutex g_pixelMutex;

/// 解码跟踪（防止后台重复解码）
extern std::set<std::string> g_decoding;
extern std::mutex g_decodingMutex;

/// 纹理缓存（源路径 → 已上传纹理条目）— 访问必须持 g_textureMutex
extern std::unordered_map<std::string, TexCacheEntry> g_textureCache;
extern std::mutex g_textureMutex;

/// 3D 渲染后端纹理缓存（用于着色器阴影渲染）
extern std::unordered_map<std::string, render::CachedTex> g_texCache3D;
extern std::mutex g_texMutex3D;

/// 上一张图源（在切换过渡期间保护不被驱逐）
extern std::string g_prevSource;

// ---- 内存管理 ----
size_t getMemoryBudget();
/// (#2606#12285) 邻居预读数量: 启动内存预算/80MB, 钳[2,32]
int dynPreloadCount();
size_t getProcessMemory();
size_t estimatePixelCacheSize();

/// 当前可用于加载单张图片的字节数（系统空闲物理内存减去安全裕度）。
/// 加载图片前应据此钳制 maxDim，避免单图撑爆系统内存导致 OOM/交换。
size_t getAvailableImageBudget();

/// 给定图像原始尺寸和字节预算，计算实际可安全解码的最大 maxDim。
/// 若 (origW*origH*4) 已在预算内，原样返回 maxDim；
/// 否则按等比缩小 maxDim 直到 RGBA 字节数 ≤ budgetBytes。
/// origW/origH<=0 时原样返回 maxDim（无法估算）。
int clampMaxDimByBudget(int origW, int origH, int maxDim, size_t budgetBytes);

/// 动态 LRU 驱逐：驱逐直到进程内存保持在预算内。
/// 并发契约：调用方必须已持 g_textureMutex（本函数不自行加锁，内部断言核验）。
void evictTexturesLocked(const std::string& protectCurrent, const std::string& protectPrev);

/// 驱逐未上传的像素缓存（预加载积压的主因）。
/// 上限基于实际系统空闲内存（getMemoryBudget()），不再硬编码。
void evictPixelCache(const std::string& protectCurrent, const std::string& protectPrev);

/// 使指定路径的纹理和像素缓存失效（销毁GPU纹理+删除缓存条目）
/// 用于编辑器退出后强制重新加载图片（应用最新调色参数）
/// 自行持 g_textureMutex / g_pixelMutex / g_texMutex3D（调用方无需持锁）
void invalidateTexture(const std::string& path);

/// (#2825) 纹理句柄是否仍在缓存中存活（未被 invalidateTexture/驱逐销毁）。
/// 编辑器退出时 invalidateTexture 立即销毁GL纹理, 但 g_viewer.textureId
/// 仍保留旧句柄(悬垂); 布料显示门禁(isFullClothDisplayReady)据此识别
/// 重载过渡期, 防止渲染悬垂纹理产出透明帧闪桌面。
bool textureCacheAlive(unsigned int id);

/// 像素缓存读取（命中返回 true, out.pixels 为 shared_ptr 零拷贝共享）
bool pixelCacheGet(const std::string& path, PixelData& out);
/// 像素缓存写入（已有更大条目时不覆盖, 防小图降级大缓存）
void pixelCachePut(const std::string& path, PixelData pd);

/// 像素缓存字节总量（增量记账 O(1) 读, 周期校准; refine3 项18c）
/// 替代逐调用方全表求和（enqueuePreload 准入节流快照等）。
size_t pixelCacheBytesApprox();

/// 销毁动画播放器（GIF/WebP/Cursor/FCP）创建的 viewer 独占纹理。
/// 双后端安全：DX11 走 dx11DestroyTexture，GL 走 glDeleteTextures。
/// 仅用于 g_viewer.textureIsAnimOwned==true 的纹理（绝不可销毁
/// g_textureCache 缓存纹理 / renderVideoFrame 流式纹理 — 那会导致
/// 缓存悬空 → 切回图片黑图 / 视频纹理表被 erase → 切回视频无画面）。
void destroyAnimOwnedTexture(unsigned int texId);

// ---- 纹理加载（仅主线程 — GL 调用）----
/// 尝试缓存 → 像素缓存 → 上传到 GL
TexCacheEntry loadTexture(const std::string& path);
TexCacheEntry loadTextureFromCache(const std::string& path);
/// 同步加载：缓存miss时直接解码→上传（不经过预加载器，用于首图快速显示）
/// quickMaxDim>0 时走 decodeFileQuick 生成屏幕尺寸缩略图（用于渐进式加载）
TexCacheEntry loadTextureSync(const std::string& path, int quickMaxDim = 0);

// ---- 渐进式加载：异步 quick 解码管线 ----
/// 异步解码屏幕尺寸缩略图（避免阻塞主线程，特别是大图解码数百 ms 时）
/// 解码完成后写入 g_pixelCache；主循环 pending handler 检测并切图。
/// interactive=true = 用户当前指向的图：线程取常规优先级且不受"让路"降级，
/// 陈旧目标（已不是 pending/current）解码直接放弃 — 连切时最新内容优先。
void enqueueQuickDecode(const std::string& path, int maxDim, bool interactive = false);
/// 查询某路径是否在quick解码中(在飞=等待; 不在飞+超时=解码失败)
bool quickDecodeInFlight(const std::string& path);
/// (#2678) quick解码是否超龄(入队超过maxAgeSec仍在飞=疑似卡死, 调用方兜底)
bool quickDecodeStale(const std::string& path, double maxAgeSec);
/// (#2678风主令·交互优先) 切图时作废陈旧在飞工作：除 targetPath 外的分块上传
/// job 取消、非目标的后台高清升级请求丢弃 — 驱动队列/CPU 只服务最新指向内容。
void abortStaleInteractiveLoads(const std::string& targetPath);
/// 主循环每帧调用：检查 quick 解码是否就绪，完成则切图并触发物理 rebuild
/// 返回 true 表示本帧切了图
bool pollQuickDecode();

// ---- 渐进式加载：全分辨率升级管线 ----
/// 请求后台全分辨率解码（仅当 quickMaxDim 路径降采样过才有意义）
/// 复用预加载线程池，完成后写入 g_pixelCache 并标记 g_pendingHiResUpgrade。
/// force=调用方担保当前图（warpboot首图 currentSource 未设时绕过 self-check）。
void enqueueHiResUpgrade(const std::string& path, bool force = false);
/// 主循环每帧调用：检查升级是否就绪，替换当前 viewer 纹理
/// 替换后调用 suppressTextureRebuildFrames 防止物理被拍平
void pollHiResUpgrade();
/// hi-res 升级"仅内容替换"通知（实现 softbody_render.cpp）：softbody 下次
/// checkSoftBodyRebuild 同步 textureId 但跳过 rebuild+impulse（一次性消费标记）
void noteTextureContentOnlySwap();
/// (#2983-R11) 矢量格式(PDF/SVG)看图放大升档: 显示需求(base×scale)超过当前
/// 纹理分辨率 5% 时按量化档 M 请求 "path#dM" 高分辨率重光栅化(插件矢量重渲
/// 染, 磁盘缓存含分辨率维度); 产物以原 path 为键覆盖像素缓存(origW=M 终止
/// 默认高清升级链防降档覆盖), 纹理替换复用 pollHiResUpgrade 既有链。
/// 检测内嵌于 pollHiResUpgrade(每帧), 防抖=in-flight 去重+档位比较。
void enqueueVectorZoomUpgrade(const std::string& path, int targetM);
/// quick 路径出图时记录时间戳（g_viewer.currentTime），
/// 让 pollHiResUpgrade 据此判断 hi-res 升级是否紧随 quick
void markQuickShowTime(double t);

// ---- 大纹理分块上传（DX11 弱 GPU 主线程防卡顿 #2351）----
/// 纹理上传尺寸上限：min(screenMax*2, 4096)，下限 1024。
/// 解码端与上传端共用，保证解码一次到位、上传路径零二次降采样。
int uploadCapDim();
/// 主循环每帧调用：推进所有分块上传各 1 块（每块数 MB，单帧 ms 级）；
/// 完成的纹理登记进 g_textureCache（此后 loadTexture 缓存命中返回完整纹理）。
/// 交互期间（拖动/缩放/旋转）由调用方暂停推进，交互优先。
void pollChunkedTextureUploads();
/// 指定路径是否有分块上传在飞（pending handler 防重复入队用）
bool chunkedUploadInFlight(const std::string& path);
/// (#2678) 上传job停滞判定：存在且处于无进展态(state0积压/state3驱动内
/// 挂死)超过 staleSec 秒。pending 2s同步兜底据此放行，防画面永久冻结。
/// state6主线程分块每帧有界推进，不算停滞。
bool uploadJobStalled(const std::string& path, double staleSec);
/// (#2351) 交互门控：交互期(拖动/缩放/旋转)闭闸=true，松手开=false；
/// worker 线程据其让路给渲染（图片交互优先级最高）。
void setUploadWorkerGate(bool closed);

/// (#3115) 退出收尾：停大纹理上传 worker 并有界 join（budgetMs 超时则 detach）。
/// 进程终止链（fccForceExitNow/fccGracefulExitNow）与 backend 释放前调用，
/// 防 detached worker 在已析构对象（缓存静态/D3D backend）上继续访问。
void texUploadShutdown(int budgetMs = 1500);

/// (#2678) 预加载暂停门控：主循环每帧写（切图/首图 pending 在飞=true）。
/// 预加载 worker 据其挂起消费 — 弱机(xin UHD620)解码风暴抢满CPU/内存带宽
/// 饿死主线程(实测 pollAsyncSort时段12.7s、上传被饿13.3s、pres 200-460ms)。
void setPreloadPaused(bool paused);
bool preloadPaused();

/// (#2678) 出图/预载快速档：屏幕短边×0.8（下限512）。DCT精确档位选择下
/// 落进"长边≥该值"的最大缩放档(32MP横图→1/4≈350ms)，先行图/预载共用；
/// 清晰度由 hi-res 升级管线补全。与 uploadCapDim(上传终档)分离。
int displayQuickDim();
