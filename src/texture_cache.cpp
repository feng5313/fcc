// ============================================================================
// fcc — 纹理 + 像素缓存管理实现
// ============================================================================
#include "texture_cache.h"
#include "render_backend.h"
#include "log.h"
#include "viewer.h"
#include "config.h"
#include "tex_limits.h"  // g_maxTextureSize
#include "stb_image.h"
#include "watchdog.h"  // selfBudget(同步解码不可分片, 预算窗口防误报)
#include "fcp_format.h"  // (#3045④) fcpParseGenBump/fcpParseGenCurrent
#include "lock_stats.h"  // G-6(#3111) 锁竞争度量：锁点计时获取/持有

#include <atomic>   // getMemoryBudget 节流缓存
#include <chrono>
#include <map>      // (#2678) g_quickInFlight 时间戳
#include "platform_time.h"  // (#2678) platformGetTime 超龄判定

#include "dx11_context.h"   // (#2345) dx11AdapterDedicatedVram 轻量VRAM预算取数
extern "C" uint32_t dx11CreateTexture(const uint8_t*, int, int);
extern "C" void dx11DestroyTexture(uint32_t);

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#endif

#include <algorithm>
#include <cassert>
#include <cmath>
#include <list>     // (#3168项15) LRU 双链表
#include <set>
#include <thread>
#include <condition_variable>  // #2351 worker上传队列
#include "worker_pool.h"       // #3115 命名线程生命周期（退出可停可join，防悬垂）


// ============================================================================
// 像素缓存（解码的 RGBA，预加载器和主线程共享）
// ============================================================================
std::unordered_map<std::string, PixelData> g_pixelCache;
std::mutex g_pixelMutex;

// 字节总量记账（refine3 项18c: evictPixelCache 旧实现逐轮全表求和+全表选
// victim ≤1000轮最坏 O(1000×n)→记账 O(1) 读总量）。须持 g_pixelMutex 读写。
// 周期校准防漂移（仿 procMem 快照校准）。
static size_t s_pixelCacheBytes = 0;
static uint64_t s_pixelBytesOps = 0;
static const uint64_t kPixelBytesCalibEvery = 512;
static void pixelBytesNoteErase(const PixelData& pd) {
    if (pd.pixels) s_pixelCacheBytes -= pd.pixels->size();
    if (++s_pixelBytesOps % kPixelBytesCalibEvery == 0) {
        size_t b = 0;
        for (auto& [k, v] : g_pixelCache)
            if (v.pixels) b += v.pixels->size();
        s_pixelCacheBytes = b;
    }
}
// 覆盖写统一入口（旧值扣减+新值加计）。
// ⚠ 按值传参: 内部 move 进表后调用方 pd 不受影响 — 按引用会掏空调用方
// 的 pixels(loadTexture put 后仍要用 pd 上传GPU → pd.pixels->data() AV,
// 实测 plugin.post 阶段崩溃)。
static void pixelCachePutLocked(const std::string& path, PixelData pd) {
    auto it = g_pixelCache.find(path);
    if (it != g_pixelCache.end()) pixelBytesNoteErase(it->second);
    g_pixelCache[path] = std::move(pd);
    if (g_pixelCache[path].pixels)
        s_pixelCacheBytes += g_pixelCache[path].pixels->size();
}
static void pixelCacheEraseLocked(const std::string& path) {
    auto it = g_pixelCache.find(path);
    if (it == g_pixelCache.end()) return;
    pixelBytesNoteErase(it->second);
    g_pixelCache.erase(it);
}
size_t pixelCacheBytesApprox() {
    lockstats::guard lk(g_pixelMutex, lockstats::pixelMutex);
    return s_pixelCacheBytes;
}


// 解码跟踪
std::set<std::string> g_decoding;
std::mutex g_decodingMutex;

// GL 纹理缓存
std::unordered_map<std::string, TexCacheEntry> g_textureCache;
std::mutex g_textureMutex;
size_t g_accessCounter = 0;

// g_textureMutex 持锁所有权跟踪：本文件内该锁一律经 TextureLock 获取，持锁期间
// 登记持有线程；evictTexturesLocked 据此断言调用方已持锁（Debug assert 中止，
// Release 记 dbgPrint）。std::mutex 不可重入，同线程嵌套 TextureLock 会自锁死。
namespace {
bool s_texLockHeld = false;
std::thread::id s_texLockOwner;

struct TextureLock {
    lockstats::guard<std::mutex> lk;   // 经 lockstats 计时获取/持有（#3111 插桩）
    TextureLock() : lk(g_textureMutex, lockstats::texMutex) {
        s_texLockOwner = std::this_thread::get_id();
        s_texLockHeld = true;
    }
    ~TextureLock() { s_texLockHeld = false; s_texLockOwner = std::thread::id{}; }
    TextureLock(const TextureLock&) = delete;
    TextureLock& operator=(const TextureLock&) = delete;
};

bool textureLockHeld() {
    return s_texLockHeld && s_texLockOwner == std::this_thread::get_id();
}

void assertTextureLockHeld(const char* fn) {
    if (!textureLockHeld()) {
        assert(!"调用方未持 g_textureMutex");
        LOGW("[契约违规] %s 调用方未持 g_textureMutex 锁\n", fn);
    }
}
}

// ============================================================================
// (#3168项15) 驱逐辅助索引 — evictTexturesLocked O(n)→O(1) 化
// ① s_vramBytes: 累计 VRAM 字节(w*h*4), 登记/删除时增减, 消驱逐每轮全表求和;
// ② s_lruList/s_lruIndex: lastUsed 序双链表(front=最旧), 命中 touch O(1) 移尾,
//    消驱逐找最旧全表扫描 — 链存 g_textureCache 节点指针(节点地址在 rehash 下
//    稳定, 仅 erase 该元素时失效, 故删除必须先经 texIndexRemove 摘链);
// ③ s_byBytes: 字节升序索引(rbegin=最大块), 消 VRAM 超预算驱逐的最大块扫描。
// 约束: 本文件 g_textureCache 全部写路径(3 登记/2 删除/2 touch)必须经下方
// texIndexRegister/texIndexRemove/texIndexTouch 接线, 否则索引失步。
// ============================================================================
using TexNode = std::pair<const std::string, TexCacheEntry>;
static size_t s_vramBytes = 0;
static std::list<TexNode*> s_lruList;                    // front=最旧, back=最新
static std::unordered_map<std::string, std::list<TexNode*>::iterator> s_lruIndex;
static std::set<std::pair<size_t, TexNode*>> s_byBytes;  // rbegin()=最大块

static size_t texVramBytes(const TexCacheEntry& t) { return (size_t)t.w * t.h * 4; }

// 删除前摘索引并扣减累计（g_textureCache erase 前必须调用, node 悬垂前）
static void texIndexRemove(const std::string& key) {
    auto ii = s_lruIndex.find(key);
    if (ii == s_lruIndex.end()) return;
    TexNode* node = *ii->second;
    s_vramBytes -= texVramBytes(node->second);
    s_byBytes.erase({texVramBytes(node->second), node});
    s_lruList.erase(ii->second);
    s_lruIndex.erase(ii);
}

// 登记后同步索引（operator[] 覆盖语义安全: 先摘旧条目再挂新）
static void texIndexRegister(const std::string& key) {
    auto it = g_textureCache.find(key);
    if (it == g_textureCache.end()) return;
    texIndexRemove(key);
    TexNode* node = &*it;
    const size_t b = texVramBytes(it->second);
    s_vramBytes += b;
    s_lruList.push_back(node);
    s_lruIndex[key] = std::prev(s_lruList.end());
    s_byBytes.emplace(b, node);
}

// 缓存命中 touch: O(1) 移到链尾（最新端, lastUsed 更新在调用点）
static void texIndexTouch(const std::string& key) {
    auto ii = s_lruIndex.find(key);
    if (ii != s_lruIndex.end())
        s_lruList.splice(s_lruList.end(), s_lruList, ii->second);
}


// 3D 渲染后端纹理缓存
std::unordered_map<std::string, render::CachedTex> g_texCache3D;
std::mutex g_texMutex3D;

// 上一张图源（切换过渡期间保护不被驱逐）
std::string g_prevSource;

// (#2345) 上屏路径归因一次性打点（分槽，任意线程安全，仅--debug打印）
void texBootMarkOnce(int slot, const char* what) {
    static std::atomic<bool> done[8];
    if (slot >= 0 && slot < 8 && logDebugEnabled() && !done[slot].exchange(true))
        bootMark(what);
}

// ===== 大纹理延后上传状态（#2351 弱 GPU 主线程防卡顿）=====
// 数据结构定义前置：invalidateTexture(下方)需要取消在飞 job；
// 管线函数（startChunkedUpload/pollChunkedTextureUploads）在 uploadPixelData 附近。
namespace {

constexpr size_t kChunkedTexThreshold = 4 * 1024 * 1024;  // >4MB 走 worker 上传
struct ChunkedTexJob {
    std::string path;
    int w = 0, h = 0;
    int origW = 0, origH = 0;
    bool downsampled = false;
    std::shared_ptr<std::vector<uint8_t>> pixels;  // 与 pixelCache 共享引用（只读）
    std::chrono::steady_clock::time_point tStart;
    void* doneTex = nullptr;   // worker 产出 D3D 纹理裸指针（已 AddRef 移交）
    int state = 0;             // 0=pending 1=done 2=cancelled(main) 3=claimed(worker)
                               // (#2354) 4=failed 5=adopted-once 6=main-thread chunked
    // (#2354) state=6 专用(仅主线程 touch): 主线程有界分块上传 — Intel UM驱动
    // 同进程第二设备无应答(worker 路径铁证), NVIDIA worker 白名单不受影响。
    render::TexHandle handle = 0;   // createEmptyTexture 产物(无初始数据)
    int nextRow = 0;                // 已上传行号
};
std::mutex s_chunkMu;                       // job 表/队列（worker+主线程）
std::vector<std::shared_ptr<ChunkedTexJob>> s_chunkJobs;
std::set<std::string> s_chunkPaths;         // 幂等查重（仅主线程）
// #3115: 唤醒链并入 LoopThread（原独立 s_chunkCv 删除）
bool s_uploadWorkerStarted = false;
// (#2351 图片交互优先) worker 门控：主循环在交互期(拖动/缩放/旋转)不调用
// poll；poll 被恢复调用的第一时间开门唤醒 worker。交互期间 Intel 驱动队列
// 归渲染独占，大纹理 DMA 排到松手后进行（需求原文优先级）。
std::atomic<bool> s_uploadGate{false};
// (#2678) worker 挂死毒化：state3 job 运行超时 = worker 卡死在驱动调用内
// (UpdateSubresource/Flush 无超时保护, 10s EVENT 超时在其后永不触发;
// xin UHD620 铁证: 微基准 probe 通过但真实连切 burst 下永久挂死)。
// 毒化后新 job 一律走主线程有界分块(state6), worker 线程弃置。
std::atomic<bool> s_workerPoisoned{false};

// #3115 上传 worker 生命周期：旧版 for(++) 无退出条件 + detach = 线程永不结束，
// 退出期（静态析构 / backend 释放）仍在 s_chunkMu/s_chunkJobs/g_backend 上访问
// → use-after-free。改用命名 LoopThread：停旗可唤醒 cv 等待、退出屏障有界 join。
fcc::threads::LoopThread s_uploadWorker;

void uploadWorkerLoop(fcc::threads::LoopThread& self) {
    for (;;) {
        std::shared_ptr<ChunkedTexJob> job;
        {
            std::unique_lock<std::mutex> lk(s_chunkMu);
            self.wait(lk, []() {
                if (s_uploadGate.load()) return false;   // 交互期闭闸让路
                for (auto& j : s_chunkJobs) if (j->state == 0) return true;
                return false;
            });
            if (self.stopped()) return;   // 退出：不再认领 job、不再碰 backend
            for (auto& j : s_chunkJobs)
                if (j->state == 0) { job = j; j->state = 3; break; }
        }
        if (!job || !render::g_backend) continue;
        // worker 线程执行大拷贝（runtime multithread 保护, 见 dx11_context）
        void* t = render::g_backend->workerUploadCreate(
            job->pixels->data(), job->w, job->h);
        lockstats::guard lk(s_chunkMu, lockstats::chunkMu);
        if (t) { job->doneTex = t; job->state = 1; }
        else   { job->state = 4; }   // 失败：主线程 poll 回退处理
    }
}

void ensureUploadWorker() {
    if (s_uploadWorkerStarted) return;
    s_uploadWorkerStarted = true;
    s_uploadWorker.start("texture/upload", uploadWorkerLoop);
}
}  // namespace

// (#2354) 诊断访问器(外部链接, env.cpp弱链接声明消费) — 上传卡死判读:
// jobs>0 长期不降+workerStarted=1+"专属设备"日志无声 = worker 线程在
// Intel 驱动层无应答(见 render_backend 门控注释)。
int texUploadDiagActiveJobs() {
    lockstats::guard lk(s_chunkMu, lockstats::chunkMu);
    return (int)s_chunkJobs.size();
}
bool texUploadDiagGateClosed() { return s_uploadGate.load(); }
bool texUploadDiagWorkerStarted() { return s_uploadWorkerStarted; }

// #3115 退出收尾：停上传 worker 并有界 join（进程终止/backend 释放前调用）。
// 超时=worker 卡在驱动层（UpdateSubresource/Flush 无超时保护）→ detach，
// 由 TerminateProcess 兜底；不再让无主线程在已析构对象上继续访问。
void texUploadShutdown(int budgetMs) {   // 默认参数 1500 见 texture_cache.h（防 C2572 重定义）
    s_uploadWorker.requestStop();
    if (!s_uploadWorker.joinBounded(budgetMs))
        LOGW("[纹理上传] worker 未在%dms内退出(疑似驱动挂死)，已detach进程终止兜底\n", budgetMs);
}

// ============================================================================
// 内存管理
// ============================================================================
size_t getMemoryBudget() {
#ifdef _WIN32
    // (#2606#12285) 风主钦定原则: 内存预算 = fcc启动时系统剩余空闲物理内存 × 2/3。
    // 启动时一次性快照(lazy static — 首次调用发生在启动早期, 缓存尚未填充):
    // 1) live avail 会随自身缓存填充而缩水 → 预算自噬 → 驱逐级联(自我限制悖论);
    // 2) 运行中其它进程内存波动导致预算抖动。
    // 旧版 avail/2 + 2秒节流全部废除 — 充分利用硬件, 大内存机器吃满。
    static const size_t s_budget = [] {
        MEMORYSTATUSEX memInfo;
        memInfo.dwLength = sizeof(memInfo);
        GlobalMemoryStatusEx(&memInfo);
        size_t b = (size_t)(memInfo.ullAvailPhys / 3 * 2);   // ×2/3
        const size_t floorBytes = (size_t)256 * 1024 * 1024; // 极小内存机兜底
        b = b > floorBytes ? b : floorBytes;
        dbgPrint("[内存预算] 启动快照: avail=%lluMB → 预算=%lluMB (×2/3)\n",
                 (unsigned long long)(memInfo.ullAvailPhys >> 20),
                 (unsigned long long)(b >> 20));
        return b;
    }();
    return s_budget;
#else
    return (size_t)8 * 1024 * 1024 * 1024; // 非Windows回退值
#endif
}

// (#2606#12285) 邻居预读数量 — 随启动内存预算伸缩, 上限32(解码队列churn与
// 半径收益的平衡点; 字节约束由 getMemoryBudget 废除条数上限后统一兜底)。
int dynPreloadCount() {
    size_t memBudget = getMemoryBudget();
    int n = (int)(memBudget / (80 * 1024 * 1024));
    if (n < 2) n = 2;
    if (n > 32) n = 32;
    return n;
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
    lockstats::guard lk(g_pixelMutex, lockstats::pixelMutex);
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
    return dx11CreateTexture(rgba, w, h);
}

static void gpuDestroyTexture(unsigned int id) {
    if (!id) return;
    dx11DestroyTexture(id);
}

// 销毁动画播放器创建的 viewer 独占纹理（双后端安全）
void destroyAnimOwnedTexture(unsigned int texId) {
    gpuDestroyTexture(texId);
}

// ============================================================================
// LRU 驱逐（契约：调用方必须持 g_textureMutex，本函数不自行加锁）
// ============================================================================
void evictTexturesLocked(const std::string& protectCurrent, const std::string& protectPrev) {
    assertTextureLockHeld("evictTexturesLocked");
    size_t budget = getMemoryBudget();
    // (#2351) VRAM 字节预算 — Intel 核显 dedicated 仅 128MB, 缓存纹理超出
    // 即 WDDM spill, 驱动 Map/创建调用地狱化(实测数百 ms~2s, 看图翻页卡顿
    // 主因)。预算=dedicated*0.9; 独显大显存机器预算远超缓存用量=行为不变。
    // (#2345根修) DX11 取数改轻量口径: DXGI adapter desc + 进程内缓存(µs级)。
    // 出图/翻页主线程路径禁止走 perf 快照 — 其现场采样实测=PDH GPU Engine
    // 计数器首开~350ms + 全系统线程快照 CreateToolhelp32~270ms = 启动白付600ms
    // (8e9198b5c 引入 perf 快照 accessor 后的回退主因, epyc/2080Ti 铁证)。
    size_t vramBudget = 0;
    {
        // (#2606#12285) 风主原则"充分利用硬件": 离散GPU用真实VRAM(dedicated×0.9,
        // 大显存机器远超缓存用量=行为不变); UMA(Intel核显/假dedicated)纹理实际
        // 驻留系统内存 → 按启动空闲×2/3原则(=budget), 不再被128MB假VRAM限死
        // (旧budget=115MB→GPU缓存仅~2张全尺寸图→回访全重上传)。
        static size_t s_vramBudget = 0;
        if (!s_vramBudget) {
            size_t ded = (size_t)dx11AdapterDedicatedVram();
            s_vramBudget = (ded && !dx11AdapterIsUMA())
                               ? (size_t)(ded * 0.9)
                               : budget;
        }
        vramBudget = s_vramBudget;
    }
    // (#3168项15) getProcessMemory 出循环: 入口取一次真值, 驱逐后按释放字节
    // 增量估算, 每 16 轮/250ms 校准一次 — 驱逐风暴(上限1000轮)从 1000 次
    // Win32 调用降为 ≤64 次, 持 g_textureMutex 期内的系统调用大幅减少。
    size_t procMem = getProcessMemory();
    int sinceCalib = 0;
    auto tCalib = std::chrono::steady_clock::now();
    for (int safety = 0; safety < 1000; safety++) {
        // ① 累计 VRAM 字节 O(1)（原每轮全表求和）
        const bool overVram = (vramBudget != 0 && s_vramBytes > vramBudget);
        // (#2606#12285) 废除条数上限500 — 字节预算(vramBudget/procMem)是唯一约束
        if (procMem <= budget && !overVram) break;

        // ② 索引取 victim: VRAM 超预算优先踢"最大块"(快速回到预算内, 驱逐次数
        // =驱动 Release 调用次数最少=风暴最小, #2351)经 s_byBytes rbegin;
        // 否则踢"最旧"经 LRU 链头。跳过保护条目, 均摊 O(保护条数+1)。
        TexNode* victim = nullptr;
        if (overVram) {
            for (auto rit = s_byBytes.rbegin(); rit != s_byBytes.rend(); ++rit) {
                const std::string& k = rit->second->first;
                if (k != protectCurrent && k != protectPrev) { victim = rit->second; break; }
            }
        } else {
            for (TexNode* nd : s_lruList) {
                const std::string& k = nd->first;
                if (k != protectCurrent && k != protectPrev) { victim = nd; break; }
            }
        }
        if (!victim) break;

        const std::string victimKey = victim->first;   // 拷贝: erase 后 node 失效
        const size_t freed = texVramBytes(victim->second);
        gpuDestroyTexture(victim->second.id);

        {
            lockstats::guard lk(g_texMutex3D, lockstats::tex3DMutex);
            g_texCache3D.erase(victimKey);
        }
        {
            lockstats::guard plk(g_pixelMutex, lockstats::pixelMutex);
            pixelCacheEraseLocked(victimKey);
        }
        texIndexRemove(victimKey);   // 摘索引+扣累计（必须在 map erase 前, node 悬垂前）
        g_textureCache.erase(victimKey);

        // ③ procMem 增量估算 + 周期校准
        procMem = (procMem > freed) ? (procMem - freed) : 0;
        if (++sinceCalib >= 16 ||
            std::chrono::steady_clock::now() - tCalib > std::chrono::milliseconds(250)) {
            procMem = getProcessMemory();
            sinceCalib = 0;
            tCalib = std::chrono::steady_clock::now();
        }
    }
}

void evictPixelCache(const std::string& protectCurrent, const std::string& protectPrev) {
    // 未上传/已上传均可踢：GPU 纹理已独立持有像素。
    // (#2606#12285) 风主原则: 字节预算(启动空闲×2/3)是唯一约束 — 废除48条
    // 人为上限(大内存机器48条×44.7MB=2.1GB 远低于预算, 纯属自我限制)。
    // 驱逐严格踢到 bytes<budget, 与 enqueuePreload 的 >=budget 拒绝保持
    // 一致(无等值边界死锁)。
    // (refine3 项18c) 记账改造: 总量 O(1) 读; 超预算时单次收集候选按大小
    // 降序逐个弹出(erase 不触发 rehash, key 指针保持有效), 总 O(n log n)
    // — 旧实现逐轮全表求和+全表选victim 最坏 O(1000×n)。
    const size_t maxBytes = getMemoryBudget();

    lockstats::guard plk(g_pixelMutex, lockstats::pixelMutex);
    if (s_pixelCacheBytes < maxBytes) return;

    std::vector<std::pair<size_t, const std::string*>> cand;
    cand.reserve(g_pixelCache.size());
    for (auto& [k, pd] : g_pixelCache) {
        if (k == protectCurrent || k == protectPrev) continue;
        if (pd.pixels) cand.emplace_back(pd.pixels->size(), &k);
    }
    std::sort(cand.begin(), cand.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    for (auto& [sz, keyPtr] : cand) {
        if (s_pixelCacheBytes < maxBytes) break;
        pixelCacheEraseLocked(*keyPtr);
    }
}

void invalidateTexture(const std::string& path) {
    if (path.empty()) return;
    // 取消在飞 worker 上传 job（poll 负责终结态清理）；已产出未收养的直接释放
    {
        lockstats::guard lk(s_chunkMu, lockstats::chunkMu);
        for (auto& j : s_chunkJobs) {
            if (j->path != path) continue;
            if (j->state == 0 || j->state == 3) {
                j->state = 2;   // pending/claimed → cancelled（worker 完成后释放）
            } else if (j->state == 1) {
                if (j->doneTex && render::g_backend)
                    render::g_backend->releaseWorkerHandle(j->doneTex);
                j->state = 5;   // 已产出未收养 → 本处终结
            } else if (j->state == 6) {
                // (#2354) 主线程分块 job 被 invalidate → 就地终结(纹理已建则销毁)
                if (j->handle && render::g_backend) {
                    render::g_backend->destroyTexture(j->handle);
                    j->handle = 0;
                }
                j->state = 5;   // poll 清理回收表项
            }
        }
        s_chunkPaths.erase(path);
    }
    {
        TextureLock lk;   // g_textureCache 访问持锁（与下方 pixel/3D 缓存一致）
        auto it = g_textureCache.find(path);
        if (it != g_textureCache.end()) {
            gpuDestroyTexture(it->second.id);   // 条目仍在表内时销毁（保持旧语义）
            texIndexRemove(path);   // (#3168项15) 摘索引+扣累计（map erase 前）
            g_textureCache.erase(it);
        }
    }
    {
        lockstats::guard plk(g_pixelMutex, lockstats::pixelMutex);
        pixelCacheEraseLocked(path);
    }
    {
        lockstats::guard lk(g_texMutex3D, lockstats::tex3DMutex);
        g_texCache3D.erase(path);
    }
}

bool textureCacheAlive(unsigned int id) {
    TextureLock lk;   // 统一经 TextureLock 持锁（所有权跟踪；内部经lockstats插桩）
    for (const auto& kv : g_textureCache)
        if (kv.second.id == id)
            return true;
    return false;
}

// ============================================================================
// 像素缓存读写辅助（warpboot 先行图 / 跨子系统共享解码成果用）
// ============================================================================
bool pixelCacheGet(const std::string& path, PixelData& out) {
    lockstats::guard lk(g_pixelMutex, lockstats::pixelMutex);
    auto it = g_pixelCache.find(path);
    if (it == g_pixelCache.end() || !it->second.pixels ||
        it->second.w <= 0 || it->second.h <= 0)
        return false;
    out = it->second;   // pixels 为 shared_ptr, 浅拷贝零复制
    return true;
}

void pixelCachePut(const std::string& path, PixelData pd) {
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) return;
    lockstats::guard lk(g_pixelMutex, lockstats::pixelMutex);
    auto it = g_pixelCache.find(path);
    if (it == g_pixelCache.end() || !it->second.pixels ||
        std::max(it->second.w, it->second.h) < std::max(pd.w, pd.h))
        pixelCachePutLocked(path, pd);
}

// ============================================================================
// 纹理上传辅助（仅主线程）
// ============================================================================
int uploadCapDim() {
    int screenMax = (int)std::max(g_viewer.screenW, g_viewer.screenH);
    if (screenMax <= 0) screenMax = 1920;
    int cap = screenMax * 2;   // 屏幕短边 2 倍, 覆盖放大场景
    if (cap < 1024) cap = 1024;
    if (cap > 4096) cap = 4096;
    return cap;
}

// (#2678) 出图/预载快速档 = 屏幕短边×0.8 — DCT精确档位选择下落进"长边≥该值"
// 的最大缩放档(7008x4672→1/4档≈350ms, 旧uploadCapDim 4096口径撞1/1全量1.66s)。
// 先行图与预加载共用本口径; 最终清晰度由 hi-res 升级(缓存<uploadCapDim触发)补。
int displayQuickDim() {
    int screenMin = (int)std::min(g_viewer.screenW, g_viewer.screenH);
    if (screenMin <= 0) screenMin = 1080;
    int dim = screenMin * 8 / 10;
    if (dim < 512) dim = 512;
    return dim;
}

// (#2678) 预加载暂停门控 — 主循环每帧写pending在飞状态; worker挂起消费。
static std::atomic<bool> s_preloadPaused{false};
void setPreloadPaused(bool paused) { s_preloadPaused.store(paused); }
bool preloadPaused() { return s_preloadPaused.load(); }

// ===== 大纹理延后上传（#2351 弱 GPU 主线程防卡顿）=====
// Intel 核显驱动对带初始数据的 CreateTexture2D / DEFAULT 纹理
// UpdateSubresource 做同步 staging 拷贝，40MB 纹理实测阻塞主线程
// 数百 ms（看 4K 图翻页卡死主因）。
// 延后管线：创建 DYNAMIC 纹理（零拷贝）→ job 排队延到非交互帧 →
// Map(WRITE_DISCARD) 全量写入（视频帧同款路径，40MB≈10ms 单帧）→
// 登记缓存、由调用方统一切换上屏。上传期间旧纹理继续显示
// （内容一致仅分辨率更高），画面零冻结。
// （数据结构 ChunkedTexJob/s_chunkJobs/worker 见文件前部前置定义）

// 启动（或复用在飞的）worker 上传。返回 uploading=true 的 TexCacheEntry；
// 后端不支持 worker 上传时返回 {}（调用方回退同步上传）。仅主线程调用。
TexCacheEntry startChunkedUpload(const std::string& path, const PixelData& pd,
                             int w, int h) {
    for (const auto& j : s_chunkJobs) {
        if (j->path == path) {  // 幂等：pending handler 每帧重查
            return TexCacheEntry{0, w, h, j->origW, j->origH, j->downsampled,
                             true, ++g_accessCounter};
        }
    }
    if (!render::g_backend) return {};
    // (#2354) 双路分叉: worker 白名单(NVIDIA)照旧; 其余 DX11 驱动(Intel)走
    // 主线程有界分块状态机(state=6, 仅主线程 touch) — Intel UM驱动同进程第二
    // 设备无应答铁证(现场日志永不出声+历史igc64崩溃链); 单次全量上传=Intel
    // 驱动同步staging拷贝数百ms尖峰(看4K图翻页/拖动主因)。GL后端两者皆{}。
    bool mainChunk = false;
    mainChunk = !render::g_backend->uploadSupportsWorkerThread();
    // (#2678) worker毒化(驱动层挂死实证)后新job一律主线程分块
    if (!mainChunk && s_workerPoisoned.load()) mainChunk = true;
    if (!mainChunk && !render::g_backend->uploadSupportsWorkerThread()) return {};
    if (!mainChunk) ensureUploadWorker();
    auto j = std::make_shared<ChunkedTexJob>();
    j->path = path;
    j->w = w; j->h = h;
    j->origW = (pd.origW > 0 ? pd.origW : pd.w);
    j->origH = (pd.origH > 0 ? pd.origH : pd.h);
    j->downsampled = pd.downsampled;
    j->pixels = pd.pixels;
    j->tStart = std::chrono::steady_clock::now();
    if (mainChunk) j->state = 6;   // 主线程分块: poll 处理, worker线程不碰
    {
        lockstats::guard lk(s_chunkMu, lockstats::chunkMu);
        s_chunkJobs.push_back(j);
    }
    s_chunkPaths.insert(path);
    s_uploadWorker.notify();   // #3115: worker 等待自身 cv（原 s_chunkCv 已废弃）
    // (#2606) 分块开始日志 — loadTexture 每帧重查幂等不再刷屏, 此处
    // 新 job 创建时打一次, 与完成日志配对可测量上传全程耗时
    dbgPrint("[纹理上传] 开始分块: %s %dx%d (%.1fMB, %s)\n",
             path.c_str(), w, h,
             ((double)w * h * 4) / (1024 * 1024),
             mainChunk ? "主线程" : "worker");
    return TexCacheEntry{0, w, h, j->origW, j->origH, j->downsampled,
                     true, ++g_accessCounter};
}

// (#2351) 交互门控：主循环设置——交互(拖动/缩放/旋转)期间闭闸，松手即开
// （唤醒 worker 补做 DMA）。渲染帧优先占用 Intel 驱动队列（需求原文优先级）。
void setUploadWorkerGate(bool closed) {
    bool was = s_uploadGate.exchange(closed);
    if (was && !closed) s_uploadWorker.notify();   // #3115: 开闸唤醒 LoopThread worker
}

void pollChunkedTextureUploads() {
    // 消费 worker 完成队列 → 主线程收养登记（µs）。观众已切走的未认领
    // job 标 cancelled（worker 跑完直接释放，省显存）。GL 等不支持 worker
    // 上传的后端不会有条目入列（startChunkedUpload 返回 {}），本函数空转。
    std::vector<std::shared_ptr<ChunkedTexJob>> done;
    const bool current = false; (void)current;
    {
        lockstats::guard lk(s_chunkMu, lockstats::chunkMu);
        if (s_chunkJobs.empty()) return;
        for (auto& j : s_chunkJobs) {
            // (#2678) worker挂死看门狗: state3运行>3s=驱动内挂死, 毒化worker
            // 并放弃本job(worker线程可能永不归; 若归来改写state=1, 条目已出表
            // 无消费方, 幂等安全)。挂死后该pending的2s同步兜底闸同步放行。
            if (j->state == 3 &&
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - j->tStart).count() > 3000.0) {
                if (!s_workerPoisoned.exchange(true))
                    dbgPrint("[纹理上传] worker在驱动层挂死(job %s 运行>3s无应答) "
                             "→ 毒化, 后续job转主线程有界分块\n",
                             j->path.c_str());
                j->state = 2;
            }
            if (j->state == 0 &&
                j->path != g_viewer.currentSource &&
                j->path != g_viewer.pendingImagePath) {
                j->state = 2;   // 取消未认领的半成品
            }
            // (#2678) 毒化后积压的state0 job → 主线程分块接力
            if (s_workerPoisoned.load() && j->state == 0) {
                j->state = 6;
                j->handle = 0;
                j->nextRow = 0;
            }
            if (j->state == 4) {
                // (#2354) worker失败 — 落地112行注释宣称的"主线程poll回退
                // 处理"(旧实现state=4被清理段静默删除=成果丢弃, 观众
                // 永pending → loadTexture每帧重查入列 → 无限重传循环,
                // NVIDIA机大图永不显示)。转state6主线程有界分块接力。
                j->state = 6;
                j->handle = 0;
                j->nextRow = 0;
                dbgPrint("[纹理上传] worker失败 → 回退主线程分块: %s %dx%d\n",
                         j->path.c_str(), j->w, j->h);
            }
            if (j->state == 1) done.push_back(j);
        }
        for (auto& j : done) j->state = 5;   // 本帧已处理，移出认领
    }
    for (auto& j : done) {
        render::TexHandle th = render::g_backend->adoptWorkerTexture(j->doneTex);
        if (th == render::INVALID_TEX) {
            // 收养失败: AcquireSync(0,0)零超时=worker DMA队列未排空(瞬态)。
            // 放回 state=1 下帧重收养 — 旧实现留在 state=5 被清理段删除
            // =已产出纹理丢弃+每帧重传死循环(#2354 NVIDIA大图挂死链)。
            j->state = 1;
            continue;
        }
        // 观众已切走：直接释放（不登记）
        if (j->path != g_viewer.currentSource &&
            j->path != g_viewer.pendingImagePath) {
            render::g_backend->destroyTexture(th);
            lockstats::guard lk(s_chunkMu, lockstats::chunkMu);
            s_chunkPaths.erase(j->path);
            continue;
        }
        // 完成：登记缓存（与 uploadPixelData 尾部一致）
        TexCacheEntry t{(unsigned int)th, j->w, j->h, j->origW, j->origH,
                    j->downsampled, false, ++g_accessCounter};
        {
            TextureLock texLock;   // g_textureMutex 持锁（所有权登记，供契约断言；内部经lockstats插桩）
            g_textureCache[j->path] = t;
            texIndexRegister(j->path);   // (#3168项15) 同步驱逐索引
            evictTexturesLocked(g_viewer.currentSource, g_prevSource);
        }
        if (render::g_backend) {
            lockstats::guard lk(g_texMutex3D, lockstats::tex3DMutex);
            render::CachedTex ct;
            ct.handle = th;
            ct.w = t.w; ct.h = t.h;
            g_texCache3D[j->path] = ct;
        }
        double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - j->tStart)
                        .count();
        dbgPrint("[纹理上传] 完成: %s %dx%d (全程%.0fms worker直写+主线程收养)\n",
                 j->path.c_str(), t.w, t.h, ms);
        lockstats::guard lk(s_chunkMu, lockstats::chunkMu);
        s_chunkPaths.erase(j->path);
    }
    // (#2354) 主线程有界分块状态机(state=6, Intel等非白名单DX11驱动);
    // Intel多设备worker无应答铁证, 单次全量CreateTexture2D/UpdateSubresource
    // 全图=Intel驱动同步staging拷贝数百ms尖峰。
    // (#2606) 单块与帧预算改自适应: 旧固定2MB/帧需23+帧传4096x2730(44.7MB),
    // 最好380ms、忙帧实测1713ms(xin UHD620铁证)=切图等全量上传才显示的主因。
    // (#2678风主令·交互优先) 预算按"是否用户最新指向的图"分档：pending 目标
    // 每帧尽力推完(≤32ms, 单帧硬上限40ms) = 指向即出图；已显示图的后台高清
    // 升级仅 4ms/帧让路。首块必传保证进展，快驱动1-2帧出图、慢驱动尖峰有界。
    // 仅主线程 touch 本分支字段(worker线程不认领state6, 无锁竞争)。
    {
        std::vector<std::shared_ptr<ChunkedTexJob>> mine;
        {
            lockstats::guard lk(s_chunkMu, lockstats::chunkMu);
            for (auto& j : s_chunkJobs)
                if (j->state == 6) mine.push_back(j);
        }
        const double kBgChunkMsBudget = 4.0;          // 后台高清升级：每帧让路预算
        const double kTargetChunkMsBudget = 32.0;     // 最新指向图：本帧尽力推完
        const double kFrameChunkHardCap = 40.0;       // 单帧驱动上传总耗时硬上限
        const size_t kMainChunkBytes = 4u * 1024 * 1024;   // 单块上限4MB
        double frameSpent = 0.0;
        for (auto& j : mine) {
            // 观众已切走 → 取消(纹理经retire隔帧释放, 安全)
            if (j->path != g_viewer.currentSource &&
                j->path != g_viewer.pendingImagePath) {
                if (j->handle) render::g_backend->destroyTexture(j->handle);
                j->state = 5;   // 终结 → 下方清理回收
                continue;
            }
            if (!j->handle) {   // 空纹理(无初始数据 = 跳过Intel同步staging拷贝)
                j->handle = render::g_backend->createEmptyTexture(j->w, j->h);
                if (j->handle == render::INVALID_TEX) continue;   // 下帧重试
            }
            const bool isTarget = (j->path == g_viewer.pendingImagePath);
            const double jobBudget = isTarget ? kTargetChunkMsBudget : kBgChunkMsBudget;
            const size_t rowBytes = (size_t)j->w * 4;
            const uint8_t* srcBase = j->pixels->data();
            double jobSpent = 0.0;
            while (j->nextRow < j->h && jobSpent < jobBudget && frameSpent < kFrameChunkHardCap) {
                int rows = (int)(kMainChunkBytes / rowBytes);
                if (rows > j->h - j->nextRow) rows = j->h - j->nextRow;
                if (rows < 1) rows = 1;
                auto tC0 = std::chrono::steady_clock::now();
                render::g_backend->updateTextureSubData(
                    j->handle, srcBase + (size_t)j->nextRow * rowBytes,
                    0, j->nextRow, j->w, rows);
                double ms = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - tC0).count();
                jobSpent += ms;
                frameSpent += ms;
                j->nextRow += rows;
            }
            if (j->nextRow >= j->h) {   // 完成: 登记缓存(与收养路径一致)
                TexCacheEntry t{(unsigned int)j->handle, j->w, j->h, j->origW,
                            j->origH, j->downsampled, false, ++g_accessCounter};
                {
                    TextureLock texLock;   // g_textureMutex 持锁（所有权登记，供契约断言；内部经lockstats插桩）
                    g_textureCache[j->path] = t;
                    texIndexRegister(j->path);   // (#3168项15) 同步驱逐索引
                    evictTexturesLocked(g_viewer.currentSource, g_prevSource);
                }
                {
                    lockstats::guard lk(g_texMutex3D, lockstats::tex3DMutex);
                    render::CachedTex ct;
                    ct.handle = j->handle;
                    ct.w = t.w; ct.h = t.h;
                    g_texCache3D[j->path] = ct;
                }
                double ms = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - j->tStart)
                                .count();
                dbgPrint("[纹理上传/主线程分块] 完成: %s %dx%d 全程%.0fms (单块≤4MB, "
                         "目标帧预算%.0fms/后台%.0fms)\n",
                         j->path.c_str(), t.w, t.h, ms,
                         kTargetChunkMsBudget, kBgChunkMsBudget);
                lockstats::guard lk(s_chunkMu, lockstats::chunkMu);
                s_chunkPaths.erase(j->path);
                j->state = 5;   // 终结 → 下方清理回收(handle 已转入缓存池)
            }
        }
    }
    // 清理已终结的 job（done=5 / cancelled=2且worker未认领 / failed=4）
    {
        lockstats::guard lk(s_chunkMu, lockstats::chunkMu);
        for (size_t i = 0; i < s_chunkJobs.size();) {
            int st = s_chunkJobs[i]->state;
            if (st == 2 || st == 4 || st == 5) {
                // cancelled 但 worker 已产出 → 后端释放共享条目
                if (st == 2 && s_chunkJobs[i]->doneTex && render::g_backend)
                    render::g_backend->releaseWorkerHandle(s_chunkJobs[i]->doneTex);
                // (#2678) 终结必须同步摘路径: 旧实现仅完成路径(628/695)摘,
                // 被573取消的条目出表后 s_chunkPaths 残留 →
                // chunkedUploadInFlight 永true → 回切该图时挂pending无job
                // + 2s兜底被闸死 → 画面永久冻结(隐性冻结路径)。
                s_chunkPaths.erase(s_chunkJobs[i]->path);
                s_chunkJobs.erase(s_chunkJobs.begin() + (long)i);
            } else {
                ++i;
            }
        }
    }
}

bool chunkedUploadInFlight(const std::string& path) {
    return s_chunkPaths.count(path) > 0;
}

// (#2678) 上传job停滞判定 — pending 2s同步兜底的放行条件:
// job存在且处于无进展态(state0积压/state3驱动内挂死)超过staleSec。
// state6主线程分块每帧有界推进(42MB≈180ms), 不算停滞。
bool uploadJobStalled(const std::string& path, double staleSec) {
    lockstats::guard lk(s_chunkMu, lockstats::chunkMu);
    for (auto& j : s_chunkJobs)
        if (j->path == path && (j->state == 0 || j->state == 3))
            return std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now() - j->tStart).count()
                   > staleSec * 1000.0;
    return false;
}

static TexCacheEntry uploadPixelData(const std::string& path, const PixelData& pd) {
    int upW = pd.w;
    int upH = pd.h;
    std::vector<uint8_t> downsampledBuf;
    const uint8_t* upPixels = pd.pixels->data();

    // ====== 尺寸已达标的大纹理 → 分块上传（主线程防卡顿 #2351）======
    // hi-res 解码已按 uploadCapDim() 一次到位（见 enqueueHiResUpgrade），
    // 正常路径不再触发下方主线程 CPU 降采样。
    {
        int uploadCap = uploadCapDim();
        if (upW <= uploadCap && upH <= uploadCap &&
            (size_t)upW * upH * 4 > kChunkedTexThreshold && render::g_backend) {
            TexCacheEntry t = startChunkedUpload(path, pd, upW, upH);
            if (t.uploading) return t;  // 已入队worker；后端不支持则回退同步
        }
    }

    // ====== 大图上传前智能降采样（兜底：解码端超限时主线程降采样）======
    // 超大图(如 5436x7680, 167MB RGBA)直接 glTexSubImage2D/DX11 CreateTexture2D
    // 会卡主线程数百 ms~2 秒. 但屏幕分辨率有限(通常 ≤2560x1440), 超过屏幕 2 倍
    // 的纹理细节肉眼无法分辨, 纯属浪费 PCIe 带宽和 GPU 显存.
    // 策略: 若像素尺寸 > max(screenW, screenH) * 2, 在 CPU 端 box-filter 降采样
    // 到屏幕 2 倍再上传. origW/origH 保留原始尺寸 (mesh/UV 基于原始尺寸, 无视觉差异).
    {
        int uploadCap = uploadCapDim();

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

    // (#2345) 慢哨兵: 驱动创建/上传 vs 缓存登记+驱逐(>100ms才打印)
    auto tG0 = std::chrono::steady_clock::now();
    unsigned int tex = gpuCreateTexture(upPixels, upW, upH);
    auto tG1 = std::chrono::steady_clock::now();

    TexCacheEntry result{tex, upW, upH,
                     (pd.origW > 0 ? pd.origW : pd.w),
                     (pd.origH > 0 ? pd.origH : pd.h),
                     pd.downsampled || (upW != pd.w),
                     false,
                     ++g_accessCounter};
    {
        TextureLock texLock;   // g_textureMutex 持锁（所有权登记，供契约断言；内部经lockstats插桩）
        g_textureCache[path] = result;
        texIndexRegister(path);   // (#3168项15) 同步驱逐索引
        evictTexturesLocked(g_viewer.currentSource, g_prevSource);
    }
    evictPixelCache(g_viewer.currentSource, g_prevSource);
    texBootMarkOnce(1, "首图:GPU纹理就绪");   // (#2345) 上屏路径归因
    auto tG2 = std::chrono::steady_clock::now();
    {
        double msDrv = std::chrono::duration<double, std::milli>(tG1 - tG0).count();
        double msEvict = std::chrono::duration<double, std::milli>(tG2 - tG1).count();
        if (msDrv + msEvict > 100.0)
            dbgPrint("[纹理上传] 同步段慢: %dx%d 驱动Create=%.0fms 登记+驱逐=%.0fms (%s)\n",
                     upW, upH, msDrv, msEvict, path.c_str());
    }
    // 同步 3D 后端纹理缓存
    if (render::g_backend) {
        lockstats::guard lk(g_texMutex3D, lockstats::tex3DMutex);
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
TexCacheEntry loadTextureFromCache(const std::string& path) {
    {
        TextureLock texLock;   // g_textureMutex 持锁（所有权登记，供契约断言；内部经lockstats插桩）
        auto it = g_textureCache.find(path);
        if (it != g_textureCache.end() && it->second.id != 0) {
            it->second.lastUsed = ++g_accessCounter;
            texIndexTouch(path);   // (#3168项15) LRU 链 O(1) 移尾
            return it->second;
        }
    }
    PixelData pd;
    {
        lockstats::guard lock(g_pixelMutex, lockstats::pixelMutex);
        auto it = g_pixelCache.find(path);
        if (it != g_pixelCache.end() && it->second.pixels) {
            pd = it->second;
        }
    }
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) return {0, 0, 0};
    TexCacheEntry t = uploadPixelData(path, pd);
    // 分块上传中：对外视为未就绪（调用方下帧重查，完成帧 texCache 命中）
    if (t.uploading) return {0, 0, 0};
    return t;
}

// ============================================================================
// loadTexture — 缓存 → 像素缓存 → 上传
// ============================================================================
TexCacheEntry loadTexture(const std::string& path) {
    {
        TextureLock texLock;   // g_textureMutex 持锁（所有权登记，供契约断言；内部经lockstats插桩）
        auto it = g_textureCache.find(path);
        if (it != g_textureCache.end() && it->second.id != 0) {
            it->second.lastUsed = ++g_accessCounter;
            texIndexTouch(path);   // (#3168项15) LRU 链 O(1) 移尾
            dbgPrint("[loadTexture] GL纹理缓存命中: %s %dx%d\n", path.c_str(), it->second.w, it->second.h);
            return it->second;
        }
    }
    PixelData pd;
    {
        lockstats::guard lock(g_pixelMutex, lockstats::pixelMutex);
        auto it = g_pixelCache.find(path);
        if (it != g_pixelCache.end() && it->second.pixels) {
            pd = it->second;
        }
    }
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
        dbgPrint("[loadTexture] 完全miss (无GL纹理, 无像素缓存): %s\n", path.c_str());
        return {0, 0, 0, 0, 0, false, 0};
    }
    texBootMarkOnce(0, "首图:像素就绪→上传");   // (#2345) 上屏路径归因
    TexCacheEntry t = uploadPixelData(path, pd);
    // 分块上传中：对外视为未就绪但保留 uploading 标志 —
    // loadTextureSync 等调用方据此短路(#2567: 旧版标志被抹掉, 兜底路径
    // 误判"无缓存"再次全量解码, big.fcc实测主线程第3遍FCP合成卡2.4s)。
    // pending handler/showImage 保持等待路径，每帧重查（startChunkedUpload
    // 幂等），完成帧 g_textureCache 命中返回完整纹理。
    // (#2606) 命中日志仅在上传实际完成时打一次 — 旧版在调用前打印,
    // pending 每帧重查时重复刷屏(xin log_always实测单次切换刷23+行);
    // 分块路径的开始/完成由 startChunkedUpload/主线程分块日志覆盖。
    if (t.uploading) {
        TexCacheEntry r{};
        r.uploading = true;
        return r;
    }
    dbgPrint("[loadTexture] 像素缓存命中, 同步上传完成: %s %dx%d\n",
             path.c_str(), pd.w, pd.h);
    return t;
}

// ============================================================================
// loadTextureSync — cache miss时直接解码（用于首图快速显示）
// ============================================================================
TexCacheEntry loadTextureSync(const std::string& path, int quickMaxDim) {
    // 先查缓存 — uploading=像素已在分块上传在飞(#2567): 直接返回让调用方
    // 走收养等待, 禁止落入下方同步解码(会重复解码同一文件)
    TexCacheEntry cached = loadTexture(path);
    if (cached.id || cached.uploading) return cached;

    // 同步解码为不可分片长操作(stb/WIC 库层无分片 API):
    // 调用线程(通常主线程)开 30s 预算窗口防看门狗误报
    watchdog::selfBudget(30000);

    // quickMaxDim>0: 走快速缩略图路径（渐进式加载首屏）
    // quickMaxDim=0: 走原有全分辨率降采样路径（向后兼容）
    PixelData pd = (quickMaxDim > 0)
                       ? decodeFileQuick(path, quickMaxDim)
                       : decodeFileDownsampled(path, g_maxTextureSize);
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) return {0, 0, 0, 0, 0, false, 0};

    // 存入像素缓存 — 已有更大缓存(他线程先完成, 如warpboot)不覆盖,
    // 防兜底小口径结果降级既有缓存(与enqueueQuickDecode同款保护)
    {
        lockstats::guard lock(g_pixelMutex, lockstats::pixelMutex);
        auto it = g_pixelCache.find(path);
        if (it == g_pixelCache.end() || !it->second.pixels ||
            std::max(it->second.w, it->second.h) <
                std::max(pd.w, pd.h)) {
            pixelCachePutLocked(path, pd);
        }
    }
    // 上传到GPU
    TexCacheEntry t = uploadPixelData(path, pd);
    // 分块上传中：对外视为未就绪（调用方下帧重查；此函数的正常调用点
    // 均为小图/内嵌图不触发分块，此处仅防御大图兜底路径）
    if (t.uploading) return {0, 0, 0, 0, 0, false, 0};
    return t;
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
static std::map<std::string, double> g_quickInFlight;  // path→入队时刻(#2678超时判定)
static std::mutex g_quickInFlightMutex;
static std::atomic<int> g_quickThreadsLive{0}; // (#2678) quick线程并发上限
static constexpr int kQuickMaxThreads = 4;     // 弱核显机器防解码风暴(CPU饱和饿死主线程)

// 记录 quick 出图（屏幕尺寸缩略图）的全局时间戳，
// 用于 pollHiResUpgrade 判断 hi-res 升级是否紧随 quick（决定是否抑制 rebuild）
static double g_lastQuickShowTime = 0.0;
void markQuickShowTime(double t) { g_lastQuickShowTime = t; }

void enqueueQuickDecode(const std::string& path, int maxDim, bool interactive) {
    if (path.empty()) return;
    if (maxDim <= 0) return;
    if (path.substr(0, 10) == "embedded:/") return;

    // 像素缓存已有可用像素 → 无需重复解码（quick 尺寸统一为 uploadCapDim，
    // 旧缓存条目即使略小也交给 hi-res 升级补齐，不再重解 quick）
    {
        lockstats::guard lk(g_pixelMutex, lockstats::pixelMutex);
        auto it = g_pixelCache.find(path);
        if (it != g_pixelCache.end() && it->second.pixels &&
            it->second.w > 0 && it->second.h > 0)
            return;
    }

    {
        lockstats::guard lk(g_quickInFlightMutex, lockstats::quickInFlightMu);
        if (g_quickInFlight.count(path)) return;  // 已在解码
        // (#2678) 并发上限: 快速连切(3868张目录)会为每个跳过的中间图开线程,
        // 全核解码风暴让主线程消息泵饿死=交互卡死。超限时仅"当前查看图"
        // 强制入队(顶掉计数为它腾位由上限检查放行), 其余丢弃 — 预加载器
        // /hi-res 会在用户停留时补齐。
        if (g_quickThreadsLive.load(std::memory_order_relaxed) >= kQuickMaxThreads &&
            path != g_viewer.pendingImagePath)
            return;
        g_quickInFlight[path] = platformGetTime();  // (#2678) 记入队时刻: 超时判定用
    }

    ++g_quickThreadsLive;
    fcc::threads::spawn("tex/quick-decode", [path, maxDim, interactive]() {
        struct QuickLiveDec { ~QuickLiveDec() { --g_quickThreadsLive; } } _liveDec;
#ifdef _WIN32
        // (#2678风主令·交互优先) 用户指向的图按常规优先级解码(与主线程同级,
        // 第一时间吃CPU)；后台邻居预读/被跳过的目标 BELOW_NORMAL 让路。
        SetThreadPriority(GetCurrentThread(),
                          interactive ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_BELOW_NORMAL);
#endif
        // (#2678) 连切抢占: 非交互目标若已被更新的指向取代 → 放弃解码，
        // 陈旧工作不占 CPU/驱动队列（最新内容才是唯一优先级）。
        if (!interactive && g_viewer.pendingImagePath != path &&
            g_viewer.currentSource != path) {
            lockstats::guard lk(g_quickInFlightMutex, lockstats::quickInFlightMu);
            g_quickInFlight.erase(path);
            return;
        }
        double tStart = 0;
#ifdef _WIN32
        LARGE_INTEGER f, c1, c2;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&c1);
        tStart = (double)c1.QuadPart / (double)f.QuadPart;
#endif
        // 异步解码屏幕尺寸缩略图（WIC scaler / stb box-filter）
        // 与预加载器/warpboot交叉去重: g_decoding 在飞(别处正在解)则放弃;
        // 解码期间他人完成并写入缓存则本线程直接丢弃结果。
        {
            lockstats::guard lk(g_decodingMutex, lockstats::decodingMu);
            if (g_decoding.count(path)) {
                lockstats::guard lk2(g_quickInFlightMutex, lockstats::quickInFlightMu);
                g_quickInFlight.erase(path);
                return;
            }
            g_decoding.insert(path);
        }
        PixelData pd = decodeFileQuick(path, maxDim);
        {
            lockstats::guard lk(g_decodingMutex, lockstats::decodingMu);
            g_decoding.erase(path);
        }
#ifdef _WIN32
        QueryPerformanceCounter(&c2);
        double tEnd = (double)c2.QuadPart / (double)f.QuadPart;
#else
        double tEnd = 0;
#endif
        if (pd.pixels && pd.w > 0 && pd.h > 0) {
            // 工作线程只写像素缓存（不能调用 GL）
            // 已有更大缓存(他线程先完成)则不覆盖 — 防小quick降级大缓存
            lockstats::guard lk(g_pixelMutex, lockstats::pixelMutex);
            auto it = g_pixelCache.find(path);
            if (it == g_pixelCache.end() || !it->second.pixels ||
                std::max(it->second.w, it->second.h) <
                    std::max(pd.w, pd.h)) {
                pixelCachePutLocked(path, pd);
            }
            dbgPrint("[渐进加载] quick解码完成: %s %dx%d (orig %dx%d) 耗时%.0fms\n",
                     path.c_str(), pd.w, pd.h, pd.origW, pd.origH,
                     (tEnd - tStart) * 1000.0);
        } else {
            dbgPrint("[渐进加载] quick解码失败: %s 耗时%.0fms\n",
                     path.c_str(), (tEnd - tStart) * 1000.0);
        }
        lockstats::guard lk(g_quickInFlightMutex, lockstats::quickInFlightMu);
        g_quickInFlight.erase(path);
    });
}

bool pollQuickDecode() {
    // 不需要单独 poller: pendingImagePath + loadTexture 已在主循环 pending handler 中
    // 处理 GL 上传 + 切图. 这里保留接口为空操作, 兼容现有调用约定.
    return false;
}

// 查询quick解码是否在飞(主循环超时判定用: 在飞=正常等待, 不在飞=已失败)
// #2567: warpboot/hiRes/preloader解码注册在g_decoding, quick线程遇之会
// 让位并清除自己的inFlight标记 — 超时判定必须把g_decoding也算"在飞",
// 否则warpboot解码大文件(如80MP FCP 2.2s)期间被误判失败, 触发同步兜底
// 重复解码+主线程降采样(big.fcc实测卡2.3s)
bool quickDecodeInFlight(const std::string& path) {
    {
        lockstats::guard lk(g_quickInFlightMutex, lockstats::quickInFlightMu);
        if (g_quickInFlight.count(path)) return true;
    }
    lockstats::guard lk(g_decodingMutex, lockstats::decodingMu);
    return g_decoding.count(path) > 0;
}

// (#2678) quick解码超龄 — pending 2s兜底被 inFlight 无限压制会让"永不
// 显示"固化(quick线程卡在慢盘IO/极端竞争时)。入队超过 maxAgeSec 视同
// 卡死, 调用方(主循环兜底)不再等待, 直接同步兜底解码。
bool quickDecodeStale(const std::string& path, double maxAgeSec) {
    lockstats::guard lk(g_quickInFlightMutex, lockstats::quickInFlightMu);
    auto it = g_quickInFlight.find(path);
    if (it == g_quickInFlight.end()) return false;
    return platformGetTime() - it->second > maxAgeSec;
}

// (#2678风主令·交互优先) 切图作废陈旧在飞工作 — 驱动队列与CPU只服务用户最新
// 指向的图：其余路径的分块上传 job 就地取消(state6 已建纹理销毁)，后台高清
// 升级请求丢弃。quick 解码线程自行按 pending/current 判定放弃(见 enqueue)。
void abortStaleInteractiveLoads(const std::string& targetPath) {
    // (#3045④) 视图切换 → bump fcp解析代数: 在途大档 parseFcp 逐层检查落代即中止
    fcp::fcpParseGenBump();
    {
        lockstats::guard lk(s_chunkMu, lockstats::chunkMu);
        for (auto& j : s_chunkJobs) {
            if (j->path == targetPath) continue;
            if (j->state == 0 || j->state == 3) {
                j->state = 2;   // worker 完成后自行释放产物
            } else if (j->state == 6) {
                if (j->handle && render::g_backend) {
                    render::g_backend->destroyTexture(j->handle);
                    j->handle = 0;
                }
                j->state = 5;   // poll 清理段回收 + 摘 s_chunkPaths
            } else if (j->state == 1) {
                if (j->doneTex && render::g_backend)
                    render::g_backend->releaseWorkerHandle(j->doneTex);
                j->state = 5;
            }
        }
    }
    lockstats::guard lk(g_pendingHiResMutex, lockstats::pendingHiResMu);
    for (auto it = g_pendingHiResUpgrade.begin(); it != g_pendingHiResUpgrade.end();) {
        if (*it == targetPath) ++it;
        else it = g_pendingHiResUpgrade.erase(it);
    }
}

void enqueueHiResUpgrade(const std::string& path) {
    if (path.empty()) return;
    // 内嵌图片不需要升级
    if (path.substr(0, 10) == "embedded:/") return;

    // 解码尺寸一次到位 = uploadCapDim()（与上传路径同口径）：
    // 旧版按 g_maxTextureSize(16384) 解出全尺寸（5120x3200），
    // 上传路径再在主线程 CPU box-filter 降采样到 4096（数百 ms 卡顿，
    // #2351 xin 看 4K 图翻页卡死主因）。解码端直接产出上传尺寸后，
    // 上传路径零二次降采样，且分块上传管线逐帧分摊驱动拷贝。
    int cap = uploadCapDim();

    // 像素缓存已达 cap → quick 解码就是最终尺寸, 升级解码纯属重复劳动
    // (旧版对 80MP 大图 quick(5606→上传4096) 后再全量解一遍 4096 产物
    // 与当前纹理同尺寸被丢弃, 白烧数秒 CPU + 数百 MB 内存)
    {
        lockstats::guard lk(g_pixelMutex, lockstats::pixelMutex);
        auto it = g_pixelCache.find(path);
        if (it != g_pixelCache.end() && it->second.pixels &&
            std::max(it->second.w, it->second.h) >= cap) {
            dbgPrint("[渐进加载] 跳过高清升级(缓存%dx%d已达cap=%d): %s\n",
                     it->second.w, it->second.h, cap, path.c_str());
            return;
        }
    }

    {
        lockstats::guard lk(g_hiResInFlightMutex, lockstats::hiResMu);
        if (g_hiResInFlight.count(path)) return;  // 已在解码
        g_hiResInFlight.insert(path);
    }

    fcc::threads::spawn("tex/hires-decode", [path, cap]() {
#ifdef _WIN32
        // (#2678风主令) 后台全量升级解码 = 最低优先级：交互出图(quick/主线程
        // 上传/消息泵)永远先吃CPU；xin实锤解码风暴饿死主线程(pres 200-460ms丢消息)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
        // (#2678) 用户已切走 → 本次升级纯属陈旧劳动，放弃
        if (g_viewer.currentSource != path && g_viewer.pendingImagePath != path) {
            lockstats::guard lk(g_hiResInFlightMutex, lockstats::hiResMu);
            g_hiResInFlight.erase(path);
            return;
        }
        // 与 quick/preloader 交叉去重(g_decoding): 在飞则本次升级放弃
        {
            lockstats::guard lk(g_decodingMutex, lockstats::decodingMu);
            if (g_decoding.count(path)) {
                lockstats::guard lk2(g_hiResInFlightMutex, lockstats::hiResMu);
                g_hiResInFlight.erase(path);
                return;
            }
            g_decoding.insert(path);
        }
        // 后台升级前再次检查内存预算——如果系统空闲内存不足以容纳全分辨率版本，
        // 跳过本次升级（decodeFileDownsampled 内部也会按预算钳制 maxDim）。
        // (#3045④) 携带解析代数: decode期间再切图(bump)则fcp逐层中止, 大档空转不再占核
        PixelData pd = decodeFileDownsampled(path, cap, false, fcp::fcpParseGenCurrent());
        {
            lockstats::guard lk(g_decodingMutex, lockstats::decodingMu);
            g_decoding.erase(path);
        }
        if (pd.pixels && pd.w > 0 && pd.h > 0) {
            // 覆盖像素缓存（之前是缩略图）
            {
                lockstats::guard lk(g_pixelMutex, lockstats::pixelMutex);
                pixelCachePutLocked(path, pd);
            }
            // 标记待替换
            lockstats::guard lk(g_pendingHiResMutex, lockstats::pendingHiResMu);
            g_pendingHiResUpgrade.insert(path);
            dbgPrint("[渐进加载] 高清解码完成(一次到位 cap=%d): %s %dx%d\n",
                     cap, path.c_str(), pd.w, pd.h);
        } else {
            dbgPrint("[渐进加载] 全分辨率解码失败: %s\n", path.c_str());
        }
        lockstats::guard lk(g_hiResInFlightMutex, lockstats::hiResMu);
        g_hiResInFlight.erase(path);
    });
}

// (#2983-R11) 矢量格式(PDF/SVG)看图放大升档: 风主#15260 "pdf纯文字放大后应该
// 保持清晰"。显示需求超当前纹理分辨率 → 按量化档 M 请求 "path#dM"(插件矢量
// 重光栅化, 磁盘缓存含分辨率维度), 产物以原 path 键覆盖像素缓存(origW=M →
// 默认高清升级链的 downsampled&&orig>w 判定不满足, 防默认 150DPI 档降档覆盖),
// 纹理替换复用 pollHiResUpgrade 既有链(第1步上传+第2步切换)。
// (#2983-R11) 失败档备忘(path → 最高无效档 M): 该档解码产物未超过当前纹理
// (插件不识别/渲染失败等) → 不再对 ≤M 的档重复请求, 防放大检测每帧循环解码
// 风暴; 用户继续放大(需求超 M)仍触发更高档尝试(失败则更新备忘)。
namespace { std::mutex g_zoomFailMx; std::unordered_map<std::string, int> g_zoomFail; }
void enqueueVectorZoomUpgrade(const std::string& path, int targetM) {
    if (path.empty() || targetM <= 0) return;
    if (path.substr(0, 10) == "embedded:/") return;
    // 与默认高清升级共用在飞去重(同 path 单飞; 用户已切走时线程自查放弃)
    {
        lockstats::guard lk(g_hiResInFlightMutex, lockstats::hiResMu);
        if (g_hiResInFlight.count(path)) return;
        g_hiResInFlight.insert(path);
    }
    const std::string reqPath = path + "#d" + std::to_string(targetM);
    fcc::threads::spawn("tex/zoom-decode", [path, reqPath, targetM]() {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
        if (g_viewer.currentSource != path && g_viewer.pendingImagePath != path) {
            lockstats::guard lk(g_hiResInFlightMutex, lockstats::hiResMu);
            g_hiResInFlight.erase(path);
            return;
        }
        {
            lockstats::guard lk(g_decodingMutex, lockstats::decodingMu);
            if (g_decoding.count(reqPath)) {
                lockstats::guard lk2(g_hiResInFlightMutex, lockstats::hiResMu);
                g_hiResInFlight.erase(path);
                return;
            }
            g_decoding.insert(reqPath);
        }
        PixelData pd = decodeFileDownsampled(reqPath, targetM);
        {
            lockstats::guard lk(g_decodingMutex, lockstats::decodingMu);
            g_decoding.erase(reqPath);
        }
        if (pd.pixels && pd.w > 0 && pd.h > 0) {
            // 矢量无固有尺寸: 本档即"当前已解析分辨率"(再放大需求>M 续升档)
            pd.origW = pd.w;
            pd.origH = pd.h;
            pd.downsampled = false;
            // (#2983-R11) 产物未超当前显示纹理 = 该档无效(插件不识别/渲染
            // 失败等): 记失败档并终止 — 防放大检测每帧循环解码风暴。
            if (pd.w <= g_viewer.currentTexW && pd.h <= g_viewer.currentTexH) {
                {
                    lockstats::guard flk(g_zoomFailMx, lockstats::zoomFailMx);
                    int prev = g_zoomFail.count(path) ? g_zoomFail[path] : 0;
                    g_zoomFail[path] = std::max(prev, targetM);
                }
                lockstats::guard lk(g_hiResInFlightMutex, lockstats::hiResMu);
                g_hiResInFlight.erase(path);
                dbgPrint("[渐进加载] 矢量放大升档无提升(M=%d, 产物%dx%d≤纹理%dx%d, 记失败档): %s\n",
                         targetM, pd.w, pd.h, g_viewer.currentTexW, g_viewer.currentTexH,
                         path.c_str());
                return;
            }
            {
                lockstats::guard lk(g_pixelMutex, lockstats::pixelMutex);
                pixelCachePutLocked(path, pd);   // 原 path 键覆盖(替换链按此查找)
            }
            lockstats::guard lk(g_pendingHiResMutex, lockstats::pendingHiResMu);
            g_pendingHiResUpgrade.insert(path);
            dbgPrint("[渐进加载] 矢量放大升档完成(M=%d): %s %dx%d\n",
                     targetM, path.c_str(), pd.w, pd.h);
        } else {
            // (#2983-R11) 解码失败(插件不识别#dM/文件不存在等)同样记失败档 —
            // 否则放大检测每帧重试 = 解码风暴(实测3973条/30s, 还拖垮并行实例)。
            {
                lockstats::guard flk(g_zoomFailMx, lockstats::zoomFailMx);
                int prev = g_zoomFail.count(path) ? g_zoomFail[path] : 0;
                g_zoomFail[path] = std::max(prev, targetM);
            }
            dbgPrint("[渐进加载] 矢量放大升档解码失败(记失败档M=%d): %s\n",
                     targetM, reqPath.c_str());
        }
        lockstats::guard lk(g_hiResInFlightMutex, lockstats::hiResMu);
        g_hiResInFlight.erase(path);
    });
}

void pollHiResUpgrade() {
    // (#2983-R11) 矢量格式放大检测: 显示需求(基准×缩放)超当前纹理 5% → 量化
    // 档 M(256 步进, [2048, uploadCapDim]) 升档重光栅化。升档后 currentTexW=M,
    // 需求再超 M×1.05 才续升(渐进); in-flight 单飞去重; 缩回 fit 不降档。
    if (!g_viewer.textureIsAnimOwned && g_viewer.textureId != 0 &&
        g_viewer.scale > 0.f && g_viewer.baseW > 0.f && g_viewer.currentTexW > 0 &&
        !g_viewer.currentSource.empty() &&
        g_viewer.currentSource.compare(0, 10, "embedded:/") != 0) {
        const std::string& src = g_viewer.currentSource;
        std::string low;
        low.reserve(src.size());
        for (char c : src) low.push_back((char)tolower((unsigned char)c));
        const bool vectorFmt = low.find(".pdf") != std::string::npos;
        // (注: SVG 不在此列 — 宿主 decodeSVG 全尺寸解码+origW 机制走既有 cap
        // 高清升级链, 不支持 "#dM" 段(拼上反而解码失败), R11 档仅 PDF 插件实现)
        if (vectorFmt) {
            const float demand = std::max(g_viewer.baseW, g_viewer.baseH) * g_viewer.scale;
            const int cur = std::max(g_viewer.currentTexW, g_viewer.currentTexH);
            if (demand > (float)cur * 1.05f) {
                int m = ((int)(demand / 256.f) + 1) * 256;
                if (m < 2048) m = 2048;
                const int cap = uploadCapDim();
                if (m > cap) m = cap;
                // (#2983-R11) 失败档过滤: ≤已失败档(该档产物无提升)不再请求
                // — 防循环风暴; 更高档(用户继续放大)仍允许尝试。
                {
                    lockstats::guard flk(g_zoomFailMx, lockstats::zoomFailMx);
                    auto it = g_zoomFail.find(src);
                    if (it != g_zoomFail.end() && m <= it->second) m = 0;
                }
                if (m > cur) enqueueVectorZoomUpgrade(src, m);
            }
        }
    }
    // ── 第 2 步：每帧检查分块上传是否已完成（texCache 有更大且完整的纹理）──
    // 分块完成帧 pollChunkedTextureUploads 已登记 g_textureCache，此处发现后
    // 执行 viewer 切换（旧逻辑的"同步上传+切换"拆成两段，切换帧零拷贝）。
    if (!g_viewer.textureIsAnimOwned) {
        bool upgraded = false;
        TexCacheEntry newTex;
        {
            TextureLock texLock;   // g_textureMutex 持锁（所有权登记，供契约断言；内部经lockstats插桩）
            auto it = g_textureCache.find(g_viewer.currentSource);
            if (it != g_textureCache.end() && it->second.id != 0 &&
                !it->second.uploading &&
                (it->second.w > g_viewer.currentTexW ||
                 it->second.h > g_viewer.currentTexH) &&
                (g_viewer.textureId == 0 ||
                 (unsigned int)(intptr_t)g_viewer.textureId != it->second.id)) {
                newTex = it->second;
                upgraded = true;
            }
        }
        if (upgraded) {
            // 旧预览纹理销毁（走 retire 延迟释放）
            if (g_viewer.textureId) {
                unsigned int oldId = (unsigned int)(intptr_t)g_viewer.textureId;
                gpuDestroyTexture(oldId);
            }
            // 同步 viewer 状态
            g_viewer.textureId = (ImTextureID)(intptr_t)newTex.id;
            g_viewer.textureIsAnimOwned = false;
            g_viewer.currentTexW = newTex.w;
            g_viewer.currentTexH = newTex.h;
            g_viewer.imageDownsampled = newTex.downsampled;
            int idx = g_viewer.images.currentIndex();
            g_viewer.images.setDimensions(idx, newTex.origW, newTex.origH);
            // hi-res 升级 = 同一张图分辨率变化. mesh UV 归一化无需 rebuild.
            noteTextureContentOnlySwap();
            g_viewer.needsUpdate = true;
            dbgPrint("[渐进加载] 纹理升级完成 (仅内容替换, 跳过rebuild+impulse): "
                     "%s -> %dx%d\n",
                     g_viewer.currentSource.c_str(), newTex.w, newTex.h);
            return;
        }
    }

    // ── 第 1 步：解码就绪项 → 启动（分块）上传 ──
    std::string readyPath;
    PixelData pd;
    {
        lockstats::guard lk(g_pendingHiResMutex, lockstats::pendingHiResMu);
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
        lockstats::guard lk(g_pixelMutex, lockstats::pixelMutex);
        auto it = g_pixelCache.find(readyPath);
        if (it == g_pixelCache.end() || !it->second.pixels) return;
        pd = it->second;
    }

    // 同尺寸/更小：无需替换（可能是并发导致的旧数据）
    if (pd.w <= g_viewer.currentTexW && pd.h <= g_viewer.currentTexH) return;

    // 动画独占纹理不参与 hi-res 升级（动画不走 pixelCache；
    // 若此时刻恰为动画纹理，销毁会令播放器纹理悬空 — 跳过）
    if (g_viewer.textureIsAnimOwned) return;

    // 启动分块上传（大纹理）或同步上传（小纹理兜底）。
    // 分块路径本帧立即返回（uploading 中不切画面），完成后由上方第 2 步切换；
    // 旧纹理继续显示，内容一致仅更清晰，全程无冻结。
    TexCacheEntry newTex = uploadPixelData(readyPath, pd);
    if (newTex.uploading) return;  // 分块中：等待完成帧
    // 小纹理同步路径：立即切换（与原实现一致）
    if (newTex.id) {
        if (g_viewer.textureId) {
            unsigned int oldId = (unsigned int)(intptr_t)g_viewer.textureId;
            gpuDestroyTexture(oldId);
        }
        g_viewer.textureId = (ImTextureID)(intptr_t)newTex.id;
        g_viewer.textureIsAnimOwned = false;
        g_viewer.currentTexW = newTex.w;
        g_viewer.currentTexH = newTex.h;
        g_viewer.imageDownsampled = newTex.downsampled;
        int idx = g_viewer.images.currentIndex();
        g_viewer.images.setDimensions(idx, newTex.origW, newTex.origH);
        noteTextureContentOnlySwap();
        g_viewer.needsUpdate = true;
        dbgPrint("[渐进加载] 纹理升级完成 (仅内容替换, 跳过rebuild+impulse): "
                 "%s %dx%d -> %dx%d\n",
                 readyPath.c_str(), newTex.origW, newTex.origH, newTex.w, newTex.h);
    }
}
