// GPU timestamp query 性能剖析 — pass级GPU真实耗时
// 双缓冲 query: 帧N写入, 帧N+1回读(避免GetData强制GPU flush);
// 单点 mark 相邻差=区间GPU时间; 3s窗口均值输出 [GPU Prof] 日志行
#pragma once

#include <d3d11.h>
#include <string>   // (perf-rpc) 快照接口所需
#include <vector>

namespace gpuprof {

void init(ID3D11Device* dev);
void shutdown();
// 帧首: 本帧 disjoint Begin + 首点 mark; 回读上帧结果并累计
void frameBegin(ID3D11DeviceContext* ctx);
// 无条件打点 — pass 被跳过时相邻 mark 差自然归 0
void mark(const char* label);
// 帧尾: 末点 mark + disjoint End; 3s 窗口满输出日志
void frameEnd();

// (#2247/perf-rpc) 最近一个完整3s窗口的分pass均值(ms): labels=各label(含首点
// 之后的分段), avgMs=并行数组(段GPU时间均值), totalMs=首→末全程均值。
// 线程安全: 读锁快照(窗口滚动在GL/主线程)。窗口未满(启动<3s)时输出空数组+
// windowFrames。
void getLastWindowSnapshot(std::vector<std::string>& labels,
                           std::vector<double>& avgMs, double& totalMs,
                           int& windowFrames);

} // namespace gpuprof
