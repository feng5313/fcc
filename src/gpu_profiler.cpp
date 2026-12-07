// GPU timestamp query 实现 — 见 gpu_profiler.h
#include "gpu_profiler.h"
#include "log.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>    // (perf-rpc) 快照锁
#include <string>

namespace gpuprof {

namespace {

constexpr int kMaxSlots = 16;      // mark 点上限 (slot0=帧首, label 从 1 起;
                                   // #2316: 满溢出致错位; #2527: 12满→16
                                   // (pupd/prnd粒子update/render细分))
constexpr int kRingN = 4;          // 回读延迟帧数 (GPU 滞后 >1 帧时 1 帧回读恒 S_FALSE)

double wallNow() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 每帧一组 query — ring 轮换, 帧 N 写入, 帧 N+kRingN 内回读
struct FrameQ {
    ID3D11Query* ts[kMaxSlots] = {};
    ID3D11Query* dis = nullptr;
    int n = 0;                     // 已用 slot 数 (含首点)
    bool issued = false;
};

ID3D11Device* s_dev = nullptr;
ID3D11DeviceContext* s_ctx = nullptr;
FrameQ s_ring[kRingN];
int s_cur = 0;                     // 当前写入槽
std::string s_labels[kMaxSlots];   // slot 1.. → label (帧间一致)
int s_nLabels = 0;                 // 最大占用 label 下标 (从 1 起)

// 回读累计 (3s 窗口)
double s_winT = -1e9;
int s_winN = 0;
double s_sumMs[kMaxSlots] = {};
int s_hits[kMaxSlots] = {};        // pass 打点成功帧数(G-6 计数口径)

// (perf-rpc #2247) 最近完整窗口快照 — 窗口关闭时存储, RPC线程加锁读
std::mutex s_snapMtx;
std::vector<std::string> s_snapLabels;
std::vector<double> s_snapAvgMs;   // 与labels对齐(段=相邻mark差,同日志行)
std::vector<int> s_snapHits;       // 与labels对齐(pass 执行帧数)
double s_snapTotalMs = -1.0;
int s_snapWinN = 0;
double s_snapWinSec = 0.0;         // 窗口时长(首回读→窗口关闭)
double s_snapCloseT = -1e9;        // 最近一次窗口关闭时刻(新鲜度判定)

int labelIndex(const char* label) {
    for (int i = 1; i <= s_nLabels; i++)
        if (s_labels[i] == label)
            return i;
    if (s_nLabels + 1 < kMaxSlots)
        s_labels[++s_nLabels] = label;
    return s_nLabels;
}

void releaseFrameQ(FrameQ& f) {
    for (int i = 0; i < kMaxSlots; i++) {
        if (f.ts[i]) { f.ts[i]->Release(); f.ts[i] = nullptr; }
    }
    if (f.dis) { f.dis->Release(); f.dis = nullptr; }
    f.n = 0;
    f.issued = false;
}

// 回读 issued 帧 — 就绪则累计并释放, 未就绪保留下一帧再试
void readbackFrame(FrameQ& f) {
    if (!s_ctx || !f.issued || !f.dis) return;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
    HRESULT hr = s_ctx->GetData(f.dis, &dj, sizeof(dj), 0);
    if (hr != S_OK) return;
    f.issued = false;
    if (dj.Disjoint || dj.Frequency == 0) return;

    UINT64 t0 = 0;
    if (!f.ts[0] || s_ctx->GetData(f.ts[0], &t0, sizeof(UINT64), 0) != S_OK)
        return;
    for (int i = 1; i < f.n; i++) {
        UINT64 t = 0;
        if (!f.ts[i] ||
            s_ctx->GetData(f.ts[i], &t, sizeof(UINT64), 0) != S_OK)
            continue;
        // (#2316) 有符号差: 乱序mark时uint64相减下溢→巨值, 原dt<0防御失效
        double dt = (double)(__int64)(t - t0);
        if (dt < 0) dt = 0;
        s_sumMs[i] += dt / (double)dj.Frequency * 1000.0;
    }
    s_winN++;

    double now = wallNow();
    if (s_winT < 0) s_winT = now;
    if (now - s_winT >= 3.0 && s_winN > 0) {
        std::string out = "[GPU Prof] gpu=";
        char buf[32];
        int last = s_nLabels;
        snprintf(buf, sizeof(buf), "%.2f", s_sumMs[last] / s_winN);
        out += buf;
        out += "ms";
        // (perf-rpc) 窗口滚动即快照分pass均值(锁保护, RPC线程只读)
        {
            std::lock_guard<std::mutex> lk(s_snapMtx);
            s_snapLabels.clear();
            s_snapAvgMs.clear();
            s_snapHits.clear();
            for (int i = 1; i <= last; i++) {
                double seg = (s_sumMs[i] - s_sumMs[i - 1]) / s_winN;
                s_snapLabels.push_back(s_labels[i]);
                s_snapAvgMs.push_back(seg < 0 ? 0.0 : seg);
                s_snapHits.push_back(s_hits[i]);
                snprintf(buf, sizeof(buf), "%.2f", seg < 0 ? 0.0 : seg);
                out += " " + s_labels[i] + "=" + buf;
            }
            s_snapTotalMs = s_sumMs[last] / s_winN;
            s_snapWinN = s_winN;
            s_snapWinSec = now - s_winT;
            s_snapCloseT = now;
        }
        snprintf(buf, sizeof(buf), " (n=%d)", s_winN);
        out += buf;
        dbgPrint("%s\n", out.c_str());
        for (int i = 0; i < kMaxSlots; i++) {
            s_sumMs[i] = 0.0;
            s_hits[i] = 0;
        }
        s_winN = 0;
        s_winT = now;
    }
}

ID3D11Query* makeQuery(D3D11_QUERY type) {
    D3D11_QUERY_DESC qd = {};
    qd.Query = type;
    ID3D11Query* q = nullptr;
    if (s_dev && SUCCEEDED(s_dev->CreateQuery(&qd, &q)))
        return q;
    return nullptr;
}

} // namespace

void init(ID3D11Device* dev) {
    shutdown();
    s_dev = dev;
    if (dev) dev->GetImmediateContext(&s_ctx);
    // (#2316) 标签静态预注册 (稳态执行顺序): 动态注册顺序=首现顺序,
    // 运行期 pass 错峰激活会致 slot 表与执行顺序错位 → 段差分乱序(负钳0)
    // (#2527) pupd/prnd=粒子update/render细分, 时序在 swayorn→part 之间
    static const char* const kStaticLabels[] = {
        "img3d", "skcomp", "sky", "ripple", "occap", "ocfft", "ocps",
        "ocean", "swayorn", "pupd", "prnd", "part", "composite", "ui",
    };
    for (const char* l : kStaticLabels) labelIndex(l);
}

void shutdown() {
    for (int i = 0; i < kRingN; i++) releaseFrameQ(s_ring[i]);
    for (int i = 0; i < kMaxSlots; i++) {
        s_labels[i].clear();
        s_sumMs[i] = 0.0;
        s_hits[i] = 0;
    }
    s_nLabels = 0;
    s_winN = 0;
    s_winT = -1e9;
    {
        std::lock_guard<std::mutex> lk(s_snapMtx);
        s_snapLabels.clear();
        s_snapAvgMs.clear();
        s_snapHits.clear();
        s_snapTotalMs = -1.0;
        s_snapWinN = 0;
        s_snapWinSec = 0.0;
        s_snapCloseT = -1e9;
    }
    if (s_ctx) { s_ctx->Release(); s_ctx = nullptr; }
    s_dev = nullptr;
}

void frameBegin(ID3D11DeviceContext* ctx) {
    if (!s_dev || !ctx) return;
    // (#2727帧率) 低频采样: 每帧 14+ 个 timestamp/DISJOINT query 指令在
    // GPU 命令流引入驱动穿插开销(密集呈现时穿插惩罚放大) — 每 4 帧测
    // 1 次: mark() 的 f.n<1 早退天然兼容, 3s 窗均值语义不变(样本数÷4,
    // windowFrames 同步缩水, 消费方均为均值口径)。非测量帧仍收割旧帧
    // (readbackFrame 零成本查询, 就绪即收防窗口漏采)。
    static unsigned s_profFrame = 0;
    if ((s_profFrame++ & 3u) != 0u) {
        for (int i = 0; i < kRingN; i++) readbackFrame(s_ring[i]);
        s_ring[s_cur].n = 0;   // 本帧不测量, mark/frameEnd 全早退
        return;
    }
    s_ctx = ctx;
    for (int i = 0; i < kRingN; i++)
        readbackFrame(s_ring[i]);  // 就绪帧累计, 在途帧保留

    FrameQ& f = s_ring[s_cur];
    if (f.issued) { f.n = 0; return; }   // 槽在途: 本帧跳过测量
    f.n = 0;
    if (!f.dis) f.dis = makeQuery(D3D11_QUERY_TIMESTAMP_DISJOINT);
    if (!f.ts[0]) f.ts[0] = makeQuery(D3D11_QUERY_TIMESTAMP);
    if (!f.dis || !f.ts[0]) return;
    ctx->Begin(f.dis);
    ctx->End(f.ts[0]);
    f.n = 1;
}

void mark(const char* label) {
    if (!s_dev || !s_ctx || !label || !label[0]) return;
    FrameQ& f = s_ring[s_cur];
    if (f.n < 1) return;                  // 本帧未测量
    int li = labelIndex(label);
    if (li < 1 || li < f.n) return;       // 乱序保护: slot 须严格递增
    if (!f.ts[li]) f.ts[li] = makeQuery(D3D11_QUERY_TIMESTAMP);
    if (!f.ts[li]) return;
    s_ctx->End(f.ts[li]);
    f.n = li + 1;
    s_hits[li]++;   // G-6: pass 在本采样帧实际执行(计数口径=采样帧)
}

void frameEnd() {
    if (!s_dev || !s_ctx) return;
    FrameQ& f = s_ring[s_cur];
    if (f.n < 1) return;
    if (f.dis) s_ctx->End(f.dis);
    f.issued = true;
    s_cur = (s_cur + 1) % kRingN;
}

void getLastWindowSnapshot(std::vector<std::string>& labels,
                           std::vector<double>& avgMs, double& totalMs,
                           int& windowFrames) {
    labels.clear();
    avgMs.clear();
    totalMs = -1.0;
    windowFrames = 0;
    std::lock_guard<std::mutex> lk(s_snapMtx);
    labels = s_snapLabels;
    avgMs = s_snapAvgMs;
    totalMs = s_snapTotalMs;
    windowFrames = s_snapWinN;
}

void getWindowSnapshot(WindowSnapshot& out) {
    out = WindowSnapshot{};
    std::lock_guard<std::mutex> lk(s_snapMtx);
    for (size_t i = 0; i < s_snapLabels.size(); i++) {
        PassStat ps;
        ps.label = s_snapLabels[i];
        ps.avgMs = i < s_snapAvgMs.size() ? s_snapAvgMs[i] : 0.0;
        ps.hits = i < s_snapHits.size() ? s_snapHits[i] : 0;
        out.passes.push_back(std::move(ps));
    }
    out.totalMs = s_snapTotalMs;
    out.frames = s_snapWinN;
    out.windowSec = s_snapWinSec;
    out.ageSec = s_snapCloseT < -1e8 ? 1e9 : wallNow() - s_snapCloseT;
}

} // namespace gpuprof
