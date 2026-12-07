#pragma once
// ============================================================================
// main_dispatch.h — 主线程任务分发
//
// 背景: lua插件有专属worker线程(g_workThread独占Lua state), fcc.rpc在worker
// 线程执行; 而viewer/showImage/FbxPlayer/DX11立即上下文等仅在主线程安全
// (粒子GL另有专属owner线程, 见particle_ui.cpp的setParticleOwnerRoute —
// 粒子owner≠主线程, 二者不可混用!)。
//
// 设计:
//   - mainThreadInit():  main()早期调用一次, 标记主线程id(debug-server启动前)
//   - mainThreadPost(f): 任意线程投递任务(互斥队列, 非阻塞)
//   - mainThreadPump():  主循环每帧顶部无条件调用, 执行全部排队任务
//   - mainThreadSync():  投递+等待结果(带超时; 超时未执行的任务被取消,
//                        已开始执行的任务等其完成 — 不会超时后延迟执行,
//                        按引用捕获调用方栈对象不再悬挂)
//
// 死锁闭环防护(配套lua_plugin renderDrawCallback try_lock_for跳帧):
//   lua worker持g_luaRenderMutex执行rpc任务 → mainThreadSync等主线程pump;
//   主线程在render回调以try_lock_for(50ms)抢同一互斥锁, 失败跳帧 →
//   主线程每帧必达pump → sync必然完成 → worker很快放锁。
//   两方向均无无限等待。
// ============================================================================
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace fcc {

void mainThreadInit();               // main()早期一次, 标记主线程
void mainThreadPost(std::function<void()> f);  // 任意线程投递
void mainThreadPump();               // 主线程每帧调用
bool onMainThread();                 // 当前线程是否主线程(init前恒false)
// (#3111 G-6) 主线程 Win32 tid(诊断归因: debug-server /perf/threads 标注主线程;
// std::thread::id 无法跨库取原生句柄, init 时记 GetCurrentThreadId)
unsigned long mainThreadWinId();     // 0=未init
// (#15140) 队列有未消费投递(主循环静止跳帧门引用: 有投递=必须醒着 pump)
bool mainThreadHasPending();

// 同步执行: 非主线程时投递并等待; 超时返回failVal。
// 超时安全(取消式): 任务常按引用捕获调用方栈上对象(如 ui.trigger_sync 的
// [&action]) — 旧实现超时后任务仍留在主线程队列稍后执行, 调用方栈帧退出
// 后延迟执行=悬挂引用UAF(20261014-15 ui.trigger_sync三次C0000005根因)。
// 现超时路径原子摘除未执行的任务(永不执行); 恰在超时瞬间已被主线程摘走
// 开始执行的任务, 本线程等它执行完毕再返回(引用全程有效; 执行通常<100ms,
// 极端卡死由watchdog接管) — 两条路径都无悬挂。
template <typename T>
T mainThreadSync(std::function<T()> f, T failVal, int timeoutMs = 5000) {
    if (onMainThread()) return f();
    struct SyncTask {
        std::mutex mu;
        std::function<T()> f;   // 空表示已被摘走(执行中)或已被取消
        std::promise<T> pr;
        bool taken = false;
    };
    auto s = std::make_shared<SyncTask>();
    s->f = std::move(f);
    auto fut = s->pr.get_future();
    mainThreadPost([s] {
        std::function<T()> job;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            if (!s->f) return;          // 调用方已超时取消
            job = std::move(s->f);      // 摘走(锁内不执行)
            s->taken = true;
        }
        s->pr.set_value(job());         // 执行在锁外
    });
    if (fut.wait_for(std::chrono::milliseconds(timeoutMs)) !=
        std::future_status::ready) {
        bool taken = false;
        {
            std::lock_guard<std::mutex> lk(s->mu);
            if (s->f) s->f = nullptr;   // 未摘走 → 取消, 永不执行
            else taken = s->taken;      // 已摘走, 正在执行
        }
        if (taken)
            fut.get();                  // 等执行完成再退出栈帧(引用有效)
        return failVal;
    }
    return fut.get();
}

} // namespace fcc
