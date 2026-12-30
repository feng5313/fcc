#pragma once
// ============================================================================
// diag_flags.h — 诊断 env 开关集中注册 (refine4 P1-5)
//
// 全仓诊断用环境变量开关的唯一声明/求值点 (refine1 规矩: 诊断 env 开关
// 集中注册, 稳态路径避免反复 getenv)。约定:
//   * 每个开关 = 一个 inline constexpr bool 访问器, 首次调用求值一次并
//     缓存 (magic static 线程安全; 原各 TU `static const bool = []{getenv()}()`
//     一次性语义逐一对应, 行为不变);
//   * 取值语义: 开关类要求 env 值首字符恰为 '1'; 数值类 atoi 后 clamp >=0,
//     env 未设置 = 0 (关闭);
//   * 总关断: FCC_DIAG_OFF 置位后 diagAllOff()=true, 各开关访问器在其后
//     首次求值一律返回 false (诊断全静默, 一次判定)。
// 新增诊断开关一律加在本文件, 禁止各 TU 散读 getenv。
// ============================================================================
#include "crt_safe.h"   // fcc::envGet (C4996 收口, #3086)

#include <algorithm>
#include <cstdlib>   // std::atoi

namespace diag {

// 总关断: FCC_DIAG_OFF 非空 = 全部诊断开关强制关闭
inline bool diagAllOff() {
    static const bool v = [] {
        const char* e = fcc::envGet("FCC_DIAG_OFF");
        return e && e[0] != 0;
    }();
    return v;
}

// env 值首字符 == '1' 的开关类 (原 (e && e[0] == '1') 语义)
inline bool flag1(const char* name) {
    const char* e = fcc::envGet(name);
    return e && e[0] == '1';
}

// 数值类: atoi 后 clamp >=0, 未设置/非法 = 0 (原 e ? max(atoi(e),0) : 0 语义)
inline int flagInt(const char* name) {
    const char* e = fcc::envGet(name);
    return e ? std::max(std::atoi(e), 0) : 0;
}

// ── 粒子 update 阶段诊断 ──
// FCC_UPDPDBG=1: update() CPU 耗时分解每30帧打印 (particle_system_dx11.cpp)
inline bool updpdbg()   { static const bool v = !diagAllOff() && flag1("FCC_UPDPDBG");   return v; }
// FCC_UPDGPU=1: 2s窗口 [segGPU] avg/max/min/n (particle_ui.cpp)
inline bool updgpu()    { static const bool v = !diagAllOff() && flag1("FCC_UPDGPU");    return v; }
// FCC_UPDGPUF=1: 逐帧raw打印 upd段GPU ms + 队列深度 (particle_ui.cpp)
inline bool updgpuf()   { static const bool v = !diagAllOff() && flag1("FCC_UPDGPUF");   return v; }
// FCC_PROFDBG=1: GPU profiler 逐帧原始段打印 (gpu_profiler.cpp)
inline bool profdbg()   { static const bool v = !diagAllOff() && flag1("FCC_PROFDBG");   return v; }

// ── 物理 A/B 诊断 ──
// FCC_CSFORCE=<n>: 强制物理CS窗口 (particle_system_dx11.cpp)
inline int  csforce()   { static const int v = diagAllOff() ? 0 : flagInt("FCC_CSFORCE");   return v; }
// FCC_PHYS_SKIP=<bitmask>: 跳过对应物理单元dispatch (particle_system_dx11.cpp)
inline int  physskip()  { static const int v = diagAllOff() ? 0 : flagInt("FCC_PHYS_SKIP");  return v; }

} // namespace diag