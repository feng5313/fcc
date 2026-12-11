// ============================================================================
// toast 提示「不再提示」(#2836) — 实现见 tip_dismiss.h
// ============================================================================
#include "tip_dismiss.h"

#include "settings_ui.h"   // tipsDismissedLoad/Store + tipsKnownLoad/Store（fcc.json 持久化）

#include <cstring>       // strlen: known 登记文本截断 (#2893)
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// showToast 可被 lua worker/插件线程调用 → 集合与链接矩形均加锁
std::mutex s_mtx;
std::unordered_set<uint64_t> s_dismissed;   // 已屏蔽提示哈希
bool s_loaded = false;                      // tipDismissInit 是否已快照
TipLinkRect s_toastLink;                    // 当前帧 toast 链接矩形

// (#2860) 已知 toast 清单（设置面板「提示引导」数据源，保序）
constexpr size_t kKnownMaxEntries = 500;    // json 体积上限：溢出丢最老
constexpr size_t kKnownMaxText = 200;       // 动态文本（拼接文件名等）截断
std::vector<TipKnownEntry> s_known;
std::unordered_map<uint64_t, size_t> s_knownIndex;   // hash → 下标（去重）
bool s_knownDirty = false;

// (#3316) 已显示提示的显示信息缓存（点击「不再提示」时登记进已知清单用）
std::unordered_map<uint64_t, TipKnownEntry> s_tipInfo;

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
    // (#2860) 已知 toast 清单随启动加载（tipKnownFlush 置脏前先有旧数据）
    tipsKnownLoad(s_known);
    for (size_t i = 0; i < s_known.size(); ++i)
        s_knownIndex.emplace(s_known[i].hash, i);
}

void tipShownInfo(uint64_t identity, const char* displayText, bool i18nKey) {
    if (!displayText || !*displayText) return;
    std::lock_guard<std::mutex> lk(s_mtx);
    if (s_tipInfo.count(identity)) return;   // 已缓存，不重复
    std::string text(displayText,
                     strlen(displayText) > kKnownMaxText ? kKnownMaxText
                                                          : strlen(displayText));
    if (s_tipInfo.size() >= kKnownMaxEntries)
        s_tipInfo.clear();   // 溢出整体清空（极罕见，后续重新缓存）
    s_tipInfo.emplace(identity, TipKnownEntry{identity, std::move(text), i18nKey});
}

void tipKnownFlush() {
    std::vector<TipKnownEntry> snap;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        if (!s_knownDirty) return;
        s_knownDirty = false;   // 先复位：落盘期间新登记 → 下轮 tick 再写
        snap = s_known;
    }
    tipsKnownStore(snap);   // 主线程：写 s_userSettings["knownTips"] + 置脏
}

std::vector<TipKnownEntry> tipKnownList() {
    std::lock_guard<std::mutex> lk(s_mtx);
    std::vector<TipKnownEntry> out;
    out.reserve(s_known.size() + 8);
    for (const auto& k : s_known) out.push_back(k);
    // #2836 时代屏蔽的遗留哈希无文本记录 → 追加占位条目（text 空），
    // 供设置面板显示并重新勾选启用。
    for (uint64_t h : s_dismissed)
        if (!s_knownIndex.count(h)) out.push_back({h, std::string()});
    return out;
}

void tipUndismiss(uint64_t h) {
    std::unordered_set<uint64_t> all;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        if (!s_dismissed.erase(h)) return;   // 未屏蔽，无需落盘
        all = s_dismissed;
    }
    tipsDismissedStore(all);
}

void tipUndismissAll() {
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        if (s_dismissed.empty()) return;
        s_dismissed.clear();
    }
    tipsDismissedStore({});   // 全选：全部恢复弹出
}

void tipToggleAll() {
    std::unordered_set<uint64_t> next;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        if (s_known.empty() && s_dismissed.empty()) return;
        // 全集 = 已知清单 + 遗留屏蔽哈希；反选后屏蔽 = 全集 − 原屏蔽
        std::unordered_set<uint64_t> all;
        for (const auto& k : s_known) all.insert(k.hash);
        for (uint64_t h : s_dismissed) all.insert(h);
        for (uint64_t h : all)
            if (!s_dismissed.count(h)) next.insert(h);
    }
    tipsDismissedStore(next);
}

void tipKnownClear() {
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        s_known.clear();
        s_knownIndex.clear();
        s_dismissed.clear();
        s_knownDirty = false;   // 空态与即将写出的空 json 一致
    }
    tipsDismissedStore({});   // 清除：全部恢复显示
    tipsKnownStore({});       // 清空已知清单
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
    // (#3316) 点击「不再提示」才登记进已知清单（显示信息缓存 → 清单）
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        auto it = s_tipInfo.find(h);
        if (it != s_tipInfo.end() && !s_knownIndex.count(h)) {
            if (s_known.size() >= kKnownMaxEntries) {
                // 溢出丢最老；下标整体平移 → 索引重建（500 条一次 O(n)，极罕见）
                s_known.erase(s_known.begin());
                s_knownIndex.clear();
                for (size_t i = 0; i < s_known.size(); ++i)
                    s_knownIndex.emplace(s_known[i].hash, i);
            }
            s_knownIndex.emplace(h, s_known.size());
            s_known.push_back(it->second);
            s_knownDirty = true;
        }
    }
    tipDismiss(h);
    return true;
}

// ---- (#2998) toast/hover 提示面板右上角红叉关闭按钮(单槽, 同链接范式) ----
static TipCloseRect s_toastClose;    // 当前帧提示面板红叉矩形

void tipToastCloseRectSet(const TipCloseRect& r) {
    std::lock_guard<std::mutex> lk(s_mtx);
    s_toastClose = r;
}

bool tipToastCloseHovered() {
    std::lock_guard<std::mutex> lk(s_mtx);
    return s_toastClose.valid && s_toastClose.hovered;
}

bool tipToastCloseClickHit(float mx, float my) {
    std::lock_guard<std::mutex> lk(s_mtx);
    if (!s_toastClose.valid) return false;
    if (mx < s_toastClose.x1 || mx > s_toastClose.x2 ||
        my < s_toastClose.y1 || my > s_toastClose.y2)
        return false;
    s_toastClose.valid = false;   // 即刻失效，防同一点击重复命中
    return true;
}
