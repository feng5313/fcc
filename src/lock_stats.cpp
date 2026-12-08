// lock_stats.h 实现 — 计数器定义与清单(见头文件说明)
#include "lock_stats.h"

namespace lockstats {

Counter texMutex;
Counter tex3DMutex;
Counter pixelMutex;
Counter chunkMu;
Counter decodingMu;
Counter hiResMu;
Counter quickInFlightMu;
Counter pendingHiResMu;
Counter zoomFailMx;
Counter luaRenderMu;

uint64_t nowUs() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

const std::vector<Entry>& entries() {
    static const std::vector<Entry> s_entries = {
        {"texture.g_textureMutex", &texMutex},
        {"texture.g_texMutex3D", &tex3DMutex},
        {"texture.g_pixelMutex", &pixelMutex},
        {"texture.s_chunkMu", &chunkMu},
        {"texture.g_decodingMutex", &decodingMu},
        {"texture.g_hiResInFlightMutex", &hiResMu},
        {"texture.g_quickInFlightMutex", &quickInFlightMu},
        {"texture.g_pendingHiResMutex", &pendingHiResMu},
        {"texture.g_zoomFailMx", &zoomFailMx},
        {"lua.g_luaRenderMutex", &luaRenderMu},
    };
    return s_entries;
}

void resetAll() {
    for (const Entry& e : entries()) {
        e.c->acquires.store(0, std::memory_order_relaxed);
        e.c->blocked.store(0, std::memory_order_relaxed);
        e.c->waitUs.store(0, std::memory_order_relaxed);
        e.c->maxWaitUs.store(0, std::memory_order_relaxed);
        e.c->holdUs.store(0, std::memory_order_relaxed);
        e.c->maxHoldUs.store(0, std::memory_order_relaxed);
        e.c->tryFails.store(0, std::memory_order_relaxed);
    }
}

}  // namespace lockstats
