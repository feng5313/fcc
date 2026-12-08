// ============================================================================
// lock_stats.h — 锁竞争度量(G-6 基线设施, refine1 §5-4)
//
// 目标: 量化"真实竞争"(获取等待时长/持锁时长/try_lock失败), 而不是猜。
// 开销: 每次获取 2 次 steady_clock 读 + relaxed atomic 累加(~百ns),
//       无锁无分配; 计数器为固定全局对象, 调用点零查表。
// 线程: Counter 全 atomic, 任意线程可记; snapshot/reset 供 debug-server
//       HTTP 线程读取。
// ============================================================================
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <vector>

namespace lockstats {

struct Counter {
    std::atomic<uint64_t> acquires{0};   // 获取次数(成功)
    std::atomic<uint64_t> blocked{0};    // 获取时实际等待>0 的次数 = 竞争次数
    std::atomic<uint64_t> waitUs{0};     // 累计等待微秒
    std::atomic<uint64_t> maxWaitUs{0};  // 单次最长等待微秒
    std::atomic<uint64_t> holdUs{0};     // 累计持锁微秒
    std::atomic<uint64_t> maxHoldUs{0};  // 单次最长持有微秒
    std::atomic<uint64_t> tryFails{0};   // try_lock/try_lock_for 超时失败次数
};

// 固定计数器(与 src 各域互斥锁一一对应; 新增锁在此追加)
extern Counter texMutex;         // texture_cache g_textureMutex
extern Counter tex3DMutex;       // texture_cache g_texMutex3D
extern Counter pixelMutex;       // texture_cache g_pixelMutex
extern Counter chunkMu;          // texture_cache s_chunkMu(worker+主线程握手)
extern Counter decodingMu;       // texture_cache g_decodingMutex
extern Counter hiResMu;          // texture_cache g_hiResInFlightMutex
extern Counter quickInFlightMu;  // texture_cache g_quickInFlightMutex
extern Counter pendingHiResMu;   // texture_cache g_pendingHiResMutex
extern Counter zoomFailMx;       // texture_cache g_zoomFailMx
extern Counter luaRenderMu;      // lua_plugin g_luaRenderMutex(渲染/worker互等)

struct Entry {
    const char* name;
    Counter* c;
};

const std::vector<Entry>& entries();
void resetAll();

uint64_t nowUs();

// 峰值累加(CAS循环; MSVC std::atomic 无 fetch_max)
inline void noteMax(std::atomic<uint64_t>& v, uint64_t x) {
    uint64_t cur = v.load(std::memory_order_relaxed);
    while (x > cur && !v.compare_exchange_weak(cur, x, std::memory_order_relaxed)) {
    }
}

// RAII 获取+持有计时(语义同 std::lock_guard, 兼容任意 lockable 类型)
template <class M>
class guard {
public:
    guard(M& m, Counter& c) : m_(m), c_(c) {
        const uint64_t t0 = nowUs();
        m_.lock();
        const uint64_t t1 = nowUs();
        c_.acquires.fetch_add(1, std::memory_order_relaxed);
        if (t1 > t0) {
            c_.blocked.fetch_add(1, std::memory_order_relaxed);
            c_.waitUs.fetch_add(t1 - t0, std::memory_order_relaxed);
            noteMax(c_.maxWaitUs, t1 - t0);
        }
        holdT0_ = t1;
    }
    ~guard() {
        const uint64_t t1 = nowUs();
        c_.holdUs.fetch_add(t1 - holdT0_, std::memory_order_relaxed);
        noteMax(c_.maxHoldUs, t1 - holdT0_);
        m_.unlock();
    }
    guard(const guard&) = delete;
    guard& operator=(const guard&) = delete;

private:
    M& m_;
    Counter& c_;
    uint64_t holdT0_;
};

// try_lock_for 计时包装: 成功记 acquires(+等待), 失败记 tryFails。
template <class M>
bool tryLockFor(M& m, Counter& c, int ms) {
    const uint64_t t0 = nowUs();
    if (!m.try_lock_for(std::chrono::milliseconds(ms))) {
        // 失败=放弃等待: 记次数 + 已付出的尝试时长(竞争造成的白等成本)
        c.tryFails.fetch_add(1, std::memory_order_relaxed);
        c.waitUs.fetch_add(nowUs() - t0, std::memory_order_relaxed);
        return false;
    }
    const uint64_t t1 = nowUs();
    c.acquires.fetch_add(1, std::memory_order_relaxed);
    if (t1 > t0) {
        c.blocked.fetch_add(1, std::memory_order_relaxed);
        c.waitUs.fetch_add(t1 - t0, std::memory_order_relaxed);
        noteMax(c.maxWaitUs, t1 - t0);
    }
    return true;
}

// 持锁时长记录(defer_lock/unique_lock 等不便用 guard 时手动配对)
class holdScope {
public:
    explicit holdScope(Counter& c) : c_(c), t0_(nowUs()) {}
    ~holdScope() {
        const uint64_t t1 = nowUs();
        c_.holdUs.fetch_add(t1 - t0_, std::memory_order_relaxed);
        noteMax(c_.maxHoldUs, t1 - t0_);
    }

private:
    Counter& c_;
    uint64_t t0_;
};

}  // namespace lockstats
