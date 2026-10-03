// cpu_affinity.h - CPU 选核：把 fcc 全部线程钉到指定 LP 集合（跨处理器组）。
// 用途：与钉核计算池（Strata 等）共存的机器上，fcc 避开被占用的物理核；
//       worker 数按亲和集合收缩（softbody 等的 hardware_concurrency 源头）。
#pragma once

#include <string>

namespace cpuaff {

// CLI 覆盖（--cpu-affinity 48-63）；非空时优先于 fcc.json 的 "display.cpu_affinity"
void setOverride(const std::string& spec);

// 应用选核：spec="48-63,70" / "all" / ""(=不限制，no-op)。
// 钉当前进程全部线程，守护线程每 2s 给新线程补钉；幂等（生效一次）。
// 返回受控 LP 数（0=不限制）。
int apply(const std::string& jsonSpec);

// worker 数收缩：不限制时原样返回；限制时 min(n, 亲和LP数)
int limit(int n);

}  // namespace cpuaff
