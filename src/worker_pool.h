#pragma once
// ============================================================================
// fcc — 统一线程生命周期管理（refine1 §4-3 优化13）
//
// 问题：全仓 108 处 std::thread(...).detach() 是"无主线程"——退出期（显式
// teardown：dx11Shutdown 释放 device、FreeLibrary 卸插件 DLL、对象析构）与
// 优雅退出（ExitProcess → DLL_PROCESS_DETACH + 静态析构）时，仍在执行的
// detached 线程会访问已析构对象 = use-after-free。
//
// 方案（三层，按需选用，不强制全量改造）：
//   1) threads::spawn(name, fn, wake)  — 保留 detach 语义（调用方不阻塞），
//      但线程登记进全局命名注册表；退出屏障 joinAll / 域卸载 joinPrefix
//      置 wake + 有界 join，超时才 detach（线程卡在驱动/IO 时进程终止兜底）。
//   2) LoopThread — 命名常驻循环（for(;;)+cv.wait）：stopFlag + cv，
//      body 用 wait/waitMs 可被停止提前唤醒；析构自动 stop+join。
//   3) WorkerPool — 固定 N worker + 任务队列 + 命名生命周期；析构自动
//      stop → 排空在飞 → join（消灭"每请求一线程然后 detach"）。
//
// header-only：注册表用 inline 函数内 static（单实例，ODR 安全），免改 CMake 源清单。
// ============================================================================

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fcc::threads {

// ── 注册表条目：线程 + 完成旗 + 唤醒钩子 ────────────────────────────────────
struct Entry {
    std::string name;                 // "域/用途"，如 "texture/upload"
    std::thread th;
    std::atomic<bool> done{false};    // 线程体自然结束（joinBounded 据此判定）
    std::function<void()> wake;       // 可选：解除阻塞（cv notify / socket shutdown / 停旗）
    // 兜底：持有方未走 joinBounded 就析构（如静态析构序竞态）时 detach，
    // 绝不让 joinable 线程的 ~thread() 触发 std::terminate（退出期崩溃放大器）。
    ~Entry() {
        if (th.joinable()) th.detach();
    }
};
using EntryPtr = std::shared_ptr<Entry>;

inline std::mutex& registryMutex() {
    static std::mutex m;
    return m;
}
inline std::vector<EntryPtr>& registry() {
    static std::vector<EntryPtr> v;
    return v;
}

// 命名 spawn：线程自持 Entry（体结束置 done），返回句柄供后续有界回收。
inline EntryPtr spawn(const std::string& name, std::function<void()> fn,
                      std::function<void()> wake = nullptr) {
    auto e = std::make_shared<Entry>();
    e->name = name;
    e->wake = std::move(wake);
    e->th = std::thread([e, fn = std::move(fn)] {
        fn();
        e->done.store(true);
    });
    std::lock_guard<std::mutex> lk(registryMutex());
    registry().push_back(e);
    return e;
}

// 有界 join：先 wake，轮询 done；超时 detach（调用方接受"线程仍在阻塞中"）。
// 返回 true=已 join（线程确认结束），false=超时后 detach。
inline bool joinBounded(EntryPtr e, int budgetMs) {
    if (!e || !e->th.joinable()) return true;
    if (e->wake) e->wake();
    const int step = 10;
    for (int t = 0; t < budgetMs; t += step) {
        if (e->done.load()) { e->th.join(); return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(step));
    }
    if (e->done.load()) { e->th.join(); return true; }
    e->th.detach();
    return false;
}

// 摘除已结束的条目（注册表不无限增长）
inline void pruneDone() {
    std::lock_guard<std::mutex> lk(registryMutex());
    auto& v = registry();
    for (size_t i = 0; i < v.size();) {
        if (v[i]->done.load()) { v[i]->th.join(); v.erase(v.begin() + i); }
        else ++i;
    }
}

inline int liveCount() {
    std::lock_guard<std::mutex> lk(registryMutex());
    int n = 0;
    for (auto& e : registry()) if (!e->done.load()) ++n;
    return n;
}

// 按前缀回收（域卸载：如 "plugin/" 必须在 FreeLibrary 之前完成）。
// 返回未回收（超时 detach）的条目数。
inline int joinPrefix(const std::string& prefix, int budgetMs) {
    std::vector<EntryPtr> snap;
    {
        std::lock_guard<std::mutex> lk(registryMutex());
        auto& v = registry();
        for (auto& e : v) if (e->name.compare(0, prefix.size(), prefix) == 0) snap.push_back(e);
    }
    int leftover = 0;
    for (auto& e : snap) {
        if (!joinBounded(e, budgetMs)) ++leftover;
        std::lock_guard<std::mutex> lk(registryMutex());
        auto& v = registry();
        for (size_t i = 0; i < v.size(); i++) if (v[i] == e) { v.erase(v.begin() + i); break; }
    }
    return leftover;
}

// 退出屏障：回收全部注册线程（总预算 budgetMs，按条目均分下限 50ms）。
// 返回未回收数（>0 = 有线程卡在驱动/IO，进程终止兜底）。
inline int joinAll(int budgetMs) {
    std::vector<EntryPtr> snap;
    {
        std::lock_guard<std::mutex> lk(registryMutex());
        snap = registry();
        registry().clear();
    }
    if (snap.empty()) return 0;
    int per = budgetMs / (int)snap.size();
    if (per < 50) per = 50;
    int leftover = 0;
    for (auto& e : snap) {
        if (!joinBounded(e, per)) ++leftover;
    }
    return leftover;
}

// ── LoopThread：命名常驻循环，析构自动 stop+join ────────────────────────────
class LoopThread {
public:
    LoopThread() = default;
    ~LoopThread();                       // 析构自动 requestStop + 有界 join

    LoopThread(const LoopThread&) = delete;
    LoopThread& operator=(const LoopThread&) = delete;

    // 幂等启动；body 通过 self.wait()/self.waitMs() 睡眠，可被停止提前唤醒。
    void start(const std::string& name, std::function<void(LoopThread&)> body) {
        if (m_entry) return;
        m_stop.store(false);
        m_entry = spawn(name, [this, body = std::move(body)] { body(*this); },
                        [this] { requestStop(); });
    }
    bool started() const { return m_entry != nullptr; }
    bool stopped() const { return m_stop.load(); }

    void requestStop() {                 // 置停旗 + 唤醒等待（幂等，任意线程）
        m_stop.store(true);
        m_cv.notify_all();
    }
    void notify() { m_cv.notify_all(); } // 新任务到达：提前唤醒 pred 重查

    // body 内：在调用方持有的 unique_lock 上等待 pred 或停止请求。
    template <class Pred>
    void wait(std::unique_lock<std::mutex>& lk, Pred pred) {
        m_cv.wait(lk, [&] { return m_stop.load() || pred(); });
    }
    // body 内：有界睡眠；返回 true=收到停止请求（body 应退出循环）。
    bool waitMs(std::unique_lock<std::mutex>& lk, int ms) {
        if (m_stop.load()) return true;
        m_cv.wait_for(lk, std::chrono::milliseconds(ms),
                      [&] { return m_stop.load(); });
        return m_stop.load();
    }
    // body 内：有界睡眠 + 额外谓词提前唤醒（任务到达）；返回 true=收到停止请求。
    template <class Pred>
    bool waitMs(std::unique_lock<std::mutex>& lk, int ms, Pred pred) {
        if (m_stop.load()) return true;
        m_cv.wait_for(lk, std::chrono::milliseconds(ms),
                      [&] { return m_stop.load() || pred(); });
        return m_stop.load();
    }

    bool joinBounded(int budgetMs) {
        bool ok = threads::joinBounded(m_entry, budgetMs);
        return ok;
    }

private:
    EntryPtr m_entry;
    std::atomic<bool> m_stop{false};
    std::condition_variable m_cv;
};

inline LoopThread::~LoopThread() {
    if (!m_entry) return;
    requestStop();
    // 析构期不允许无限阻塞：有界 join，超时 detach（进程终止兜底语义）
    threads::joinBounded(m_entry, 2000);
}

// ── WorkerPool：固定 N worker + 任务队列；析构自动 stop→排空→join ──────────
class WorkerPool {
public:
    WorkerPool(const std::string& name, int nWorkers) : m_name(name), m_n(nWorkers) {
        if (m_n < 1) m_n = 1;
        for (int i = 0; i < m_n; i++) {
            m_workers.push_back(spawn(m_name + "#" + std::to_string(i),
                                      [this] { workerLoop(); },
                                      [this] { requestStop(); }));
        }
    }
    ~WorkerPool();                       // 析构自动 stop + 排空 + join

    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    void post(std::function<void()> task) {            // stop 后丢弃（不静默吞：置 dropped）
        if (!task) return;
        std::lock_guard<std::mutex> lk(m_mu);
        if (m_stop) { m_dropped++; return; }
        m_queue.push_back(std::move(task));
        m_cv.notify_one();
    }
    void requestStop() {                               // 不再接受新任务 + 唤醒全部 worker
        std::lock_guard<std::mutex> lk(m_mu);
        m_stop = true;
        m_cv.notify_all();
    }
    bool drain(int timeoutMs) {                        // 等待队列排空且无在飞任务
        const int step = 10;
        for (int t = 0; t < timeoutMs; t += step) {
            {
                std::lock_guard<std::mutex> lk(m_mu);
                if (m_queue.empty() && m_running == 0) return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(step));
        }
        std::lock_guard<std::mutex> lk(m_mu);
        return m_queue.empty() && m_running == 0;
    }
    size_t pending() const { std::lock_guard<std::mutex> lk(m_mu); return m_queue.size(); }
    int workerCount() const { return m_n; }

private:
    void workerLoop() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lk(m_mu);
                m_cv.wait(lk, [&] { return m_stop || !m_queue.empty(); });
                if (m_queue.empty()) return;           // stop 且队列空 → worker 退出
                task = std::move(m_queue.front());
                m_queue.pop_front();
                m_running++;
            }
            task();                                    // 锁外执行（任务可长耗时）
            std::lock_guard<std::mutex> lk(m_mu);
            m_running--;
        }
    }

    std::string m_name;
    int m_n = 0;
    std::vector<EntryPtr> m_workers;
    std::deque<std::function<void()>> m_queue;
    mutable std::mutex m_mu;   // mutable: pending() const 只读查询亦需加锁
    std::condition_variable m_cv;
    bool m_stop = false;
    int m_running = 0;
    int m_dropped = 0;
};

inline WorkerPool::~WorkerPool() {
    requestStop();
    drain(2000);                                       // 在飞任务收尾（有界）
    for (auto& e : m_workers) threads::joinBounded(e, 2000);
    m_workers.clear();
}

}  // namespace fcc::threads
