// ============================================================================
// toast 提示「不再提示」(#2836) — 实现见 tip_dismiss.h
// ============================================================================
#include "tip_dismiss.h"

#include "settings_ui.h"   // tipsDismissedLoad/Store（fcc.json 持久化）

#include <mutex>
#include <unordered_set>

namespace {

// showToast 可被 lua worker/插件线程调用 → 集合与链接矩形均加锁
std::mutex s_mtx;
std::unordered_set<uint64_t> s_dismissed;   // 已屏蔽提示哈希
bool s_loaded = false;                      // tipDismissInit 是否已快照
TipLinkRect s_toastLink;                    // 当前帧 toast 链接矩形

}  // namespace

uint64_t tipTextHash(const char* s, size_t len) {
    // FNV-1a 64bit：toast 短文本身份哈希足够（非密码学场景）
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void tipDismissInit() {
    std::lock_guard<std::mutex> lk(s_mtx);
    if (s_loaded) return;
    s_loaded = true;
    tipsDismissedLoad(s_dismissed);
}

bool tipDismissed(uint64_t h) {
    std::lock_guard<std::mutex> lk(s_mtx);
    return s_dismissed.count(h) != 0;
}

void tipDismiss(uint64_t h) {
    std::unordered_set<uint64_t> all;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        if (!s_dismissed.insert(h).second) return;   // 已屏蔽，无需落盘
        all = s_dismissed;
    }
    tipsDismissedStore(all);
}

void tipToastLinkRectSet(const TipLinkRect& r) {
    std::lock_guard<std::mutex> lk(s_mtx);
    s_toastLink = r;
}

bool tipToastLinkHovered() {
    std::lock_guard<std::mutex> lk(s_mtx);
    return s_toastLink.valid && s_toastLink.hovered;
}

bool tipToastLinkClickHit(float mx, float my) {
    uint64_t h = 0;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        if (!s_toastLink.valid) return false;
        if (mx < s_toastLink.x1 || mx > s_toastLink.x2 ||
            my < s_toastLink.y1 || my > s_toastLink.y2)
            return false;
        h = s_toastLink.hash;
        s_toastLink.valid = false;   // 即刻失效，防同一点击重复命中
    }
    tipDismiss(h);
    return true;
}
