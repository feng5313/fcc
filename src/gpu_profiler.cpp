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
// (#2727) 段值口径修正: pass 按帧条件执行(FFT 1/3率推进/粒子路由门控/
// 特效开关), 旧"累计cumulative差分÷窗口帧数"把不同帧集的slot混算
// (例: part段在prnd缺失帧横跨两个间隙) → 段求和≠total、部分段虚胖。
// 改为逐帧读全部slot时间戳, 段i仅在本帧slot i与i-1都在时累计,
// 每段独立计数 s_segCnt[i]; total 独立累计(帧首→本帧最后一个mark)。
double s_winT = -1e9;
int s_winN = 0;
double s_segSum[kMaxSlots] = {};
int s_segCnt[kMaxSlots] = {};
double s_totSum = 0.0;
int s_totCnt = 0;

// (perf-rpc #2247) 最近完整窗口快照 — 窗口关闭时存储, RPC线程加锁读
std::mutex s_snapMtx;
std::vector<std::string> s_snapLabels;
std::vector<double> s_snapAvgMs;   // 与labels对齐(段=相邻mark差,同日志行)
double s_snapTotalMs = -1.0;
int s_snapWinN = 0;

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

    // 逐帧读全部slot时间戳(dis End在全部ts End之后, dis就绪⇒ts均就绪;
    // ok[]兜底防御个别驱动乱序回读)
    UINT64 ts[kMaxSlots] = {};
    bool ok[kMaxSlots] = {};
    if (!f.ts[0]) return;
    ok[0] = s_ctx->GetData(f.ts[0], &ts[0], sizeof(UINT64), 0) == S_OK;
    if (!ok[0]) return;
    for (int i = 1; i < f.n; i++) {
        if (!f.ts[i]) continue;
        ok[i] = s_ctx->GetData(f.ts[i], &ts[i], sizeof(UINT64), 0) == S_OK;
    }
    // (#2316) 有符号差: 乱序mark时uint64相减下溢→巨值, 负值丢弃
    double freq = (double)dj.Frequency;
    for (int i = 1; i < f.n; i++) {
        if (!ok[i] || !ok[i - 1]) continue;
        double dt = (double)(__int64)(ts[i] - ts[i - 1]);
        if (dt < 0) continue;
        s_segSum[i] += dt / freq * 1000.0;
        s_segCnt[i]++;
    }
    // total = 帧首→本帧最后一个成功mark
    int lastOk = f.n - 1;
    while (lastOk > 0 && !ok[lastOk]) lastOk--;
    if (lastOk > 0) {
        double dt = (double)(__int64)(ts[lastOk] - ts[0]);
        if (dt >= 0) {
            s_totSum += dt / freq * 1000.0;
            s_totCnt++;
        }
    }
    s_winN++;

    double now = wallNow();
    if (s_winT < 0) s_winT = now;
    if (now - s_winT >= 3.0 && s_totCnt > 0) {
        double totAvg = s_totSum / s_totCnt;
        std::string out = "[GPU Prof] gpu=";
        char buf[32];
        snprintf(buf, sizeof(buf), "%.2f", totAvg);
        out += buf;
        out += "ms";
        // (perf-rpc) 窗口滚动即快照分pass均值(锁保护, RPC线程只读)
        {
            std::lock_guard<std::mutex> lk(s_snapMtx);
            s_snapLabels.clear();
            s_snapAvgMs.clear();
            for (int i = 1; i <= s_nLabels; i++) {
                double seg =
                    s_segCnt[i] > 0 ? s_segSum[i] / s_segCnt[i] : 0.0;
                s_snapLabels.push_back(s_labels[i]);
                s_snapAvgMs.push_back(seg);
                snprintf(buf, sizeof(buf), "%.2f", seg);
                out += " " + s_labels[i] + "=" + buf;
            }
            s_snapTotalMs = totAvg;
            s_snapWinN = s_totCnt;
        }
        snprintf(buf, sizeof(buf), " (n=%d)", s_totCnt);
        out += buf;
        dbgPrint("%s\n", out.c_str());
        for (int i = 0; i < kMaxSlots; i++) {
            s_segSum[i] = 0.0;
            s_segCnt[i] = 0;
        }
        s_totSum = 0.0;
        s_totCnt = 0;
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
    for (int i = 0; i < kMaxSlots; i++) s_labels[i].clear();
    s_nLabels = 0;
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

} // namespace gpuprof
