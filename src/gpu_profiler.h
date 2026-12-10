// GPU timestamp query 性能剖析 — pass级GPU真实耗时
// 双缓冲 query: 帧N写入, 帧N+1回读(避免GetData强制GPU flush);
// 单点 mark 相邻差=区间GPU时间; 3s窗口均值输出 [GPU Prof] 日志行
// (#3191) 同帧同label可重复mark(如每组cov/shade后各打点): 段=相邻mark差,
// 归属到本mark的label按次累加 — 窗口输出该label段总和+执行次数(hits)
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
// (#3139) 本帧是否被 gpuprof 实际测量 (每4帧采1次) — 消费方须按测量帧累计,
// 否则"采样帧均值 ÷ 全帧均值"在稀疏执行时高估 ~4×
bool measuredThisFrame();
// 帧尾: 末点 mark + disjoint End; 3s 窗口满输出日志
void frameEnd();

// (#2247/perf-rpc) 最近一个完整3s窗口的分pass均值(ms): labels=各label(含首点
// 之后的分段), avgMs=并行数组(段GPU时间均值), totalMs=首→末全程均值。
// 线程安全: 读锁快照(窗口滚动在GL/主线程)。窗口未满(启动<3s)时输出空数组+
// windowFrames。
void getLastWindowSnapshot(std::vector<std::string>& labels,
                           std::vector<double>& avgMs, double& totalMs,
                           int& windowFrames);

// (G-6 度量基线 #3111) pass 级聚合快照 — 在均值之外补"pass 计数"(该 pass 在
// 窗口内实际执行的采样帧次数)与窗口时长/新鲜度, 供 debug-server /perf/gpu
// 判定空闲态是否真的零 GPU pass(静止场景 frameBegin 不被调用→窗口不滚动)。
struct PassStat {
    std::string label;
    double avgMs = 0.0;   // 段 GPU 时间均值(相邻 mark 差)
    int hits = 0;         // 窗口内该 pass 打点成功的帧数
};
struct WindowSnapshot {
    std::vector<PassStat> passes;
    double totalMs = -1.0;   // 首→末全程均值(ms); <0=无数据
    int frames = 0;          // 窗口内已回读的测量帧数(每4帧采1次)
    double windowSec = 0.0;  // 窗口实际时长
    double ageSec = 1e9;     // 距最近一次窗口关闭的秒数(判定"当前无渲染")
};
void getWindowSnapshot(WindowSnapshot& out);

} // namespace gpuprof
