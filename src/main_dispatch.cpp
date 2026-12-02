// main_dispatch.cpp — 主线程任务分发实现(声明见main_dispatch.h)
#include "main_dispatch.h"

#include <deque>

namespace fcc {

namespace {
std::mutex s_mtx;
std::deque<std::function<void()>> s_queue;
std::atomic<bool> s_mainTidSet{false};
std::atomic<std::thread::id> s_mainTid{};
} // namespace

void mainThreadInit() {
    s_mainTid.store(std::this_thread::get_id());
    s_mainTidSet.store(true);
}

bool onMainThread() {
    return s_mainTidSet.load() &&
           std::this_thread::get_id() == s_mainTid.load();
}

void mainThreadPost(std::function<void()> f) {
    if (!f) return;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        s_queue.push_back(std::move(f));
    }
}

void mainThreadPump() {
    // 只允许主线程执行(init前调用视为配置错误, 直接返回保护)
    if (!onMainThread()) return;
    // swap后短临界区执行: 任务内再Post的新任务留到下一帧(天然防重入风暴)
    std::deque<std::function<void()>> jobs;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        jobs.swap(s_queue);
    }
    for (auto& j : jobs) {
        if (j) j();
    }
}

// (#15140) 未消费投递查询(主循环静止跳帧门: 有投递必须醒着执行 pump)
bool mainThreadHasPending() {
    std::lock_guard<std::mutex> lk(s_mtx);
    return !s_queue.empty();
}

} // namespace fcc
