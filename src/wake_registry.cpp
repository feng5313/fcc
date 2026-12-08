#include "wake_registry.h"
#include "log.h"
#include <mutex>

namespace wake {

static std::vector<Source>& table() {
    static std::vector<Source> t;
    return t;
}
static std::mutex& mtx() {
    static std::mutex m;
    return m;
}

void add(const char* name, unsigned category, unsigned consumers, Pred pred) {
    if (!name || !pred) return;
    std::lock_guard<std::mutex> lk(mtx());
    table().push_back(Source{name, category, consumers, pred, 0});
}

bool anyWake(const FrameCtx& ctx, unsigned consumerMask, const char** reason) {
    std::lock_guard<std::mutex> lk(mtx());
    for (auto& s : table()) {
        if (!(s.consumers & consumerMask)) continue;
        if (s.pred(ctx)) {
            s.hits++;
            if (reason) *reason = s.name;
            return true;
        }
    }
    return false;
}

unsigned registeredCategories() {
    std::lock_guard<std::mutex> lk(mtx());
    unsigned m = 0;
    for (const auto& s : table()) m |= s.category;
    return m;
}

const std::vector<Source>& sources() { return table(); }

void resetHits() {
    std::lock_guard<std::mutex> lk(mtx());
    for (auto& s : table()) s.hits = 0;
}

static FrameCtx& lastCtxSlot() {
    static FrameCtx c;
    return c;
}

void setLastCtx(const FrameCtx& ctx) { lastCtxSlot() = ctx; }
const FrameCtx& lastCtx() { return lastCtxSlot(); }

#ifdef _WIN32
HANDLE event() {
    static HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return h;
}

void notify() {
    HANDLE h = event();
    if (h) SetEvent(h);
}

bool waitMs(unsigned ms) {
    HANDLE h = event();
    if (!h) return false;
    return WaitForSingleObject(h, (DWORD)ms) == WAIT_OBJECT_0;
}

void idleSleepUs(int us) {
    // 高精度短睡 + 唤醒事件双等待：定时器到点或 notify() 先到者醒。
    // 等待必须有界（#2354 教训：睡眠/恢复后定时器不再信号，INFINITE=冻结）。
    static HANDLE hTimer = [] {
        return CreateWaitableTimerExW(nullptr, nullptr,
                                      CREATE_WAITABLE_TIMER_MANUAL_RESET |
                                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                      TIMER_ALL_ACCESS);
    }();
    DWORD waitMs = (DWORD)((us + 999) / 1000);
    if (waitMs < 1) waitMs = 1;
    if (waitMs > 50) waitMs = 50;   // 门控轮询粒度上限（兜底不超 50ms）
    HANDLE hEvt = event();
    if (hTimer) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)us * 10;   // 100ns 单位，负数=相对时限
        if (SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE)) {
            HANDLE objs[2] = {hTimer, hEvt};
            DWORD wr = hEvt ? WaitForMultipleObjects(2, objs, FALSE, waitMs)
                            : WaitForSingleObject(hTimer, waitMs);
            if (wr == WAIT_FAILED) {
                // 定时器句柄失效（罕见）→ 回退事件有界等待，绝不裸 Sleep 无限期
                if (hEvt) WaitForSingleObject(hEvt, waitMs);
            }
            return;
        }
    }
    if (hEvt) WaitForSingleObject(hEvt, waitMs);
}
#endif
}
