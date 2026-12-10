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

constexpr int kMaxSlots = 96;      // mark 点上限/帧 (#3191: 重复label多次mark,
                                   // 段按"本mark label"归属累加 — svgcov/svgshd
                                   // 每组各打点, 20组×2+首尾≈42/帧; 槽=帧内
                                   // mark序号, 不再是label固定槽位)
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
    bool issuedSlot[kMaxSlots] = {};   // #3119: 本帧实际发出End()的slot标记 —
                                    // 非粒子帧跳过的mark(query对象跨帧复用)在
                                    // 回读时GetData返回陈旧时间戳 → 段均值跨帧
                                    // 混叠污染(prnd/part假值) → 只读本帧发出位
    int lb[kMaxSlots] = {};        // (#3191) slot→label下标(段归属=本mark label)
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
    // (#3119诊断) FCC_PROFDBG=1: 逐帧原始段打印(非3s均值; 值=相邻mark差,
    // 未执行mark跳过) — 定位prnd/part段混入的非命令GPU时间(空闲/争用)。
    // 仅测量帧打印(1/4采样); env关闭=零影响。
    {
        static bool s_pfInit = false;
        static bool s_pfOn = false;
        if (!s_pfInit) {
            s_pfInit = true;
            const char* e = getenv("FCC_PROFDBG");
            s_pfOn = (e && e[0] == '1');
        }
        if (s_pfOn) {
            std::string o = "[gprofF] n=";
            char b[64];
            snprintf(b, sizeof(b), "%d ", f.n);
            o += b;
            UINT64 prevT = t0;
            for (int i = 1; i < f.n; i++) {
                if (!f.issuedSlot[i]) continue;   // #3119: 非本帧slot
                UINT64 t = 0;
                if (!f.ts[i] ||
                    s_ctx->GetData(f.ts[i], &t, sizeof(UINT64), 0) != S_OK)
                    continue;
                double ms = (double)(__int64)(t - prevT) /
                            (double)dj.Frequency * 1000.0;
                snprintf(b, sizeof(b), "%s=%+.3f ",
                         s_labels[f.lb[i]].c_str(), ms);
                o += b;
                prevT = t;
            }
            LOGD("%s\n", o.c_str());
        }
    }
    // #3119: 整帧原子回读 — dis已S_OK后个别ts仍可能S_FALSE(驱动分批report),
    // 部分累计会使段差分跨slot污染(prnd/part此消彼长漂移) → 先全读暂存,
    // 任一"本帧已发出slot"失败则整帧丢弃(winN不含, 样本数略降换零偏差)
    UINT64 tsAll[kMaxSlots] = {};
    bool frameOk = true;
    for (int i = 1; i < f.n; i++) {
        if (!f.issuedSlot[i]) continue;   // #3119: 只读本帧发出slot
        if (!f.ts[i] ||
            s_ctx->GetData(f.ts[i], &tsAll[i], sizeof(UINT64), 0) != S_OK) {
            frameOk = false;
            break;
        }
    }
    // (#3191) 段归属: seg(i)=t[i]-t[前一发出mark], 归属到本mark的label —
    // 同label多次出现按次累加(svgcov/svgshd每组打点→段和=该类pass总GPU时间线)
    if (frameOk) {
        UINT64 prevT = t0;
        for (int i = 1; i < f.n; i++) {
            if (!f.issuedSlot[i]) continue;
            double dt = (double)(__int64)(tsAll[i] - prevT);
            if (dt < 0) dt = 0;
            s_sumMs[f.lb[i]] += dt / (double)dj.Frequency * 1000.0;
            prevT = tsAll[i];
        }
        s_winN++;
    }

    double now = wallNow();
    if (s_winT < 0) s_winT = now;
    if (now - s_winT >= 3.0 && s_winN > 0) {
        std::string out = "[GPU Prof] gpu=";
        char buf[32];
        int last = s_nLabels;
        // (#3191) 总时长=各label段和(段已按label归属, 不再是末mark累计)
        double total = 0.0;
        for (int i = 1; i <= last; i++) total += s_sumMs[i];
        snprintf(buf, sizeof(buf), "%.2f", total / s_winN);
        out += buf;
        out += "ms";
        // (perf-rpc) 窗口滚动即快照分pass均值(锁保护, RPC线程只读)
        {
            std::lock_guard<std::mutex> lk(s_snapMtx);
            s_snapLabels.clear();
            s_snapAvgMs.clear();
            s_snapHits.clear();
            for (int i = 1; i <= last; i++) {
                double seg = s_sumMs[i] / s_winN;
                s_snapLabels.push_back(s_labels[i]);
                s_snapAvgMs.push_back(seg < 0 ? 0.0 : seg);
                // hits=窗口内该label mark执行次数(含同帧多次; #3191语义)
                s_snapHits.push_back(s_hits[i]);
                snprintf(buf, sizeof(buf), "%.2f", seg < 0 ? 0.0 : seg);
                out += " " + s_labels[i] + "=" + buf;
            }
            s_snapTotalMs = total / s_winN;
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
    // (#3139) skmarch=sky::frame march段起点打点 (img3d→skmarch=天空前段,
    // skmarch→skcomp=纯march GPU, 供块价自标定不被前段污染)
    static const char* const kStaticLabels[] = {
        "img3d", "skmarch", "skcomp", "sky", "ripple", "occap", "ocfft", "ocps",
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
    for (int i = 0; i < kMaxSlots; i++) f.issuedSlot[i] = false;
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
    // (#3191) 槽=帧内mark序号, 同label可多次mark(段各自归属累加); 槽满跳过
    if (f.n < 1 || f.n >= kMaxSlots) return;   // 本帧未测量/槽满
    int li = labelIndex(label);
    if (li < 1) return;
    if (!f.ts[f.n]) f.ts[f.n] = makeQuery(D3D11_QUERY_TIMESTAMP);
    if (!f.ts[f.n]) return;
    f.lb[f.n] = li;
    s_ctx->End(f.ts[f.n]);
    f.issuedSlot[f.n] = true;             // #3119: 记录本帧实际发出位
    f.n++;
    s_hits[li]++;   // 执行计数(#3191语义: 同帧多次按次累计)
}

bool measuredThisFrame() {
    return s_ring[s_cur].n >= 1;   // frameBegin 本帧已开测 (与 mark 的 f.n<1 早退同口径)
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
