#pragma once
// ============================================================================
// main_dispatch.h — #1815 主线程任务分发
//
// 背景: lua插件有专属worker线程(g_workThread独占Lua state), fcc.rpc在worker
// 线程执行; 而viewer/showImage/FbxPlayer/DX11立即上下文等仅在主线程安全
// (粒子GL另有专属owner线程, 见particle_ui.cpp的setParticleOwnerRoute —
// 粒子owner≠主线程, 二者不可混用! #1815 fbx崩溃根因即误用粒子路由跑showImage)。
//
// 设计:
//   - mainThreadInit():  main()早期调用一次, 标记主线程id(debug-server启动前)
//   - mainThreadPost(f): 任意线程投递任务(互斥队列, 非阻塞)
//   - mainThreadPump():  主循环每帧顶部无条件调用, 执行全部排队任务
//   - mainThreadSync():  投递+等待结果(带超时; 超时任务仍可能在主线程稍后
//                        执行 — promise按值捕获, 调用方栈帧退出无悬挂)
//
// 死锁闭环(配套lua_plugin renderDrawCallback try_lock_for跳帧):
//   lua worker持g_luaRenderMutex执行rpc任务 → mainThreadSync等主线程pump;
//   主线程若在render回调阻塞抢同一互斥锁→互等死锁。render回调已改为
//   try_lock_for(50ms)失败跳帧 → 主线程每帧必达pump → sync必然完成 →
//   worker很快放锁。两方向均无无限等待。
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

// 同步执行: 非主线程时投递并等待; 超时返回failVal
// (超时后任务仍可能在主线程稍后执行一次 — promise按shared_ptr按值捕获,
//  调用方栈帧退出不悬挂; 接受"超时但已计算"的浪费, 换取永不悬挂)
template <typename T>
T mainThreadSync(std::function<T()> f, T failVal, int timeoutMs = 5000) {
    if (onMainThread()) return f();
    auto pr = std::make_shared<std::promise<T>>();
    auto fut = pr->get_future();
    mainThreadPost([pr, mf = std::move(f)] { pr->set_value(mf()); });
    if (fut.wait_for(std::chrono::milliseconds(timeoutMs)) !=
        std::future_status::ready)
        return failVal;
    return fut.get();
}

} // namespace fcc
