#pragma once
// ============================================================================
// shader_build_boilerplate.h — 特效组后台编译样板 (header-only, #3112 抽取)
//
// 背景: ocean/oceanfft/ripples/ornament/contour/hold/render 各组 .cpp/.inc
// 内对称重复五件套 — s_bgInflight 原子闸(CAS 抢编译权) + s_bgTriedGen 版本
// 去重(失败后等版本前进) + tryBeginBgCompile/endBgCompile(hot_reload
// dispatchFxGroup 协议) + kickBgCompile(命名 spawn 线程纯 D3DCompile 产 blob,
// mainThreadPost 主线程换装/回退/开闸)。本头收敛该样板。
//
// 用法: 组 TU 内 `static fcc::shaderbg::Gate s_bgGate;` + `static int
// s_bgTriedGen = -1;`, 同名包装函数一行转发; 组特有部分留在组 .cpp:
//   compileShadersBg(Build&)  任意线程纯编译(产 blob, 零设备 Create*)
//   adoptShaders(Build&)      主线程 blob → 设备对象 + 换装
//   Build::release()          失败/换装后产物自清
// sway 已接入(#3177); sky 留后续批次迁移(#3158 sky 域热区, 行号漂移)。
// ============================================================================
#include <atomic>
#include <memory>
#include <string>

#include "dx11_context.h"    // dx11ApplyBgCompilePriority(bg 线程降优先级)
#include "main_dispatch.h"   // fcc::mainThreadPost
#include "shader_manager.h"  // shaderMgr::version
#include "worker_pool.h"     // fcc::threads::spawn(命名线程生命周期, 退出可 join)

namespace fcc::shaderbg {

// 组级后台编译原子闸 (true=获得编译权, 调用方结束须 end)
struct Gate {
    std::string name;   // 线程命名前缀(注册表/joinPrefix 用), 默认 "shaderbg"
    std::atomic<bool> inflight{false};
    explicit Gate(std::string n = "shaderbg") : name(std::move(n)) {}
    bool tryBegin() {
        bool idle = false;
        return inflight.compare_exchange_strong(idle, true);
    }
    void end() { inflight.store(false); }
};

// 首编后台派发: 同版本只派一次(含失败, 等版本前进) → 闸 CAS → 命名 spawn
// 线程纯编译 → 主线程换装/回退/开闸(end 在 adopt 后 = 连续周期不乱序)。
// #3177: detach → threads::spawn(注册表命名, joinAll/joinPrefix 退出可 join)。
template <typename Build, typename CompileFn, typename AdoptFn>
inline void kick(Gate& gate, int& triedGen, CompileFn compile, AdoptFn adopt) {
    unsigned v = shaderMgr::version();
    if (triedGen == (int)v) return;
    if (!gate.tryBegin()) return;
    triedGen = (int)v;
    fcc::threads::spawn(gate.name + "/kick", [&gate, compile, adopt] {
        dx11ApplyBgCompilePriority();   // bg 线程降优先级(#11678后续令)
        auto b = std::make_shared<Build>();
        bool ok = compile(*b);
        fcc::mainThreadPost([&gate, b, ok, compile, adopt] {
            if (ok) adopt(*b);
            else b->release();   // 失败产物自清(旧 shader 保留继续渲染)
            gate.end();
        });
    });
}

// 无版本去重变体(render 组: 帧路径 ensure* 每次发现对象缺失即派, 成功后
// 对象存在自然去重; 闸仅防重叠派发)。
template <typename Build, typename CompileFn, typename AdoptFn>
inline void kickOnDemand(Gate& gate, CompileFn compile, AdoptFn adopt) {
    if (!gate.tryBegin()) return;
    fcc::threads::spawn(gate.name + "/ondemand", [&gate, compile, adopt] {
        dx11ApplyBgCompilePriority();
        auto b = std::make_shared<Build>();
        bool ok = compile(*b);
        fcc::mainThreadPost([&gate, b, ok, compile, adopt] {
            if (ok) adopt(*b);
            else b->release();
            gate.end();
        });
    });
}

} // namespace fcc::shaderbg
