// ============================================================================
// contour_fit_gpu.cpp — 自动匹配轮廓 纯GPU管线 (D3D11 Compute)
//
// 管线(需求#9875, 全像素级工作在GPU上多点并发):
//   1. 线框弧长均匀取N点(8~128, N=clamp(64/粒度))作魔术棒种子上传
//   2. 标签传播(cs_wand_scan×4方向轮转): 每种子持有自身参考色,
//      像素采纳邻居标签前须过该标签容差判定 — 单调传播保持
//      "同色链连通回种子"不变式 → 标签并集 = N个魔术棒区域并集
//   3. 羽化(cs_mask_float→cs_blur×2→cs_mask_build): σ=r/2高斯, 0.5等值线
//   4. 泛洪(cs_flag_init→cs_flag_scan): 外扩=窗口边界经~U可达(外侧);
//      收缩=线框多边形内部~U可达(锚点环GPU射线法, 恒与原线框相关 —
//      全图口袋判定会把远处塔尖/桥墩误当目标使结果跑到线框外)
//   5. 边界(cs_edge_extract): U邻接泛洪区 → append
//   6. 读回边界像素 → CPU Moore追踪成有序闭环(供贝塞尔拟合)
// 专用D3D11设备(独立于渲染线程的immediate context, 无竞争);
// U触及工作窗边(泄漏)→margin×2重试至全图, 整片背景泛洪由环面积守卫拒绝。
// ============================================================================
#include "contour_fit_gpu.h"
#include "log.h"

#ifdef FCC_USE_DX11
#include "dx11_context.h"     // dx11CompileShader (D3DCompile+磁盘缓存, 线程安全)
#include "shader_manager.h"   // shaderMgr::getSource/getSourceCopy
#include "main_dispatch.h"    // #2228 fcc::mainThreadPost (bg初始化→主线程换装)
#include <d3d11.h>
#include <atomic>             // #2228 init/组重建派发闸
#include <memory>             // std::make_shared
#include <thread>             // #2228 后台初始化线程
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace contourGpu {

#ifndef FCC_USE_DX11
// GL参考后端: 无D3D11 compute能力, 显式失败(无静默回退)
bool fitContourGpu(const std::vector<ImVec2> &, const uint8_t *, int, int,
                   const Params &, std::vector<ImVec2> &, float *) {
    static bool s_logged = false;
    if (!s_logged) {
        dbgPrint("[轮廓GPU] 非DX11后端不可用\n");
        s_logged = true;
    }
    return false;
}

#else // FCC_USE_DX11 — 纯GPU实现

namespace {

// 收缩I种子的线框锚点环上限(与kWireframeMaxAnchors一致)
constexpr size_t kPolyCap = 256;

// ---- 阶段耗时剖析 (FCC_FIT_PROF=1 时输出stderr) ----
static const bool s_prof = std::getenv("FCC_FIT_PROF") != nullptr;
struct Prof {
    std::chrono::steady_clock::time_point t0;
    Prof() : t0(std::chrono::steady_clock::now()) {}
    void stage(const char *name) {
        if (!s_prof)
            return;
        auto t1 = std::chrono::steady_clock::now();
        fprintf(stderr, "[fitgpu-prof] %-12s %7.2fms\n", name,
                std::chrono::duration<double, std::milli>(t1 - t0).count());
        t0 = t1;
    }
};

// ---- 专用设备 + 着色器 (#2228: 首次初始化全后台化, 主线程零编译) ----
struct Shaders {
    ID3D11ComputeShader *seed = nullptr, *wand = nullptr, *flagInit = nullptr;
    ID3D11ComputeShader *flagScan = nullptr, *maskFloat = nullptr;
    ID3D11ComputeShader *blur = nullptr, *maskBuild = nullptr, *edge = nullptr;
};
static ID3D11Device *s_dev = nullptr;
static ID3D11DeviceContext *s_ctx = nullptr;
static Shaders s_cs;
static std::atomic<bool> s_gpuOk{false};   // #2228 跨线程读取(bg编译线程跳过判定)
static std::mutex s_mutex;                 // fit全流程串行(含资源复用;
                                            // 声明前置: adoptShaders换装亦持锁)

// #2228 8 CS 源文件表(编译/重建/预编译共用同一顺序)
static const char* const kCsRels[8] = {
    "hlsl/contour/cs_seed_init.hlsl",  "hlsl/contour/cs_wand_scan.hlsl",
    "hlsl/contour/cs_flag_init.hlsl",  "hlsl/contour/cs_flag_scan.hlsl",
    "hlsl/contour/cs_mask_float.hlsl", "hlsl/contour/cs_blur.hlsl",
    "hlsl/contour/cs_mask_build.hlsl", "hlsl/contour/cs_edge_extract.hlsl",
};

// 后台线程: 建专用设备(硬件→WARP回退); 纯设备创建零编译
static bool ensureDeviceBg() {
    if (s_dev && s_ctx)
        return true; // 已建(上次编译失败的失败重试路径): 复用防泄漏
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    dbgPrint("[轮廓GPU] 创建设备(bg)...\n");
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   0, &fl, 1, D3D11_SDK_VERSION, &s_dev,
                                   nullptr, &s_ctx);
    if (FAILED(hr)) { // 无独显/驱动不可用 → WARP软件渲染(CS可用)
        dbgPrint("[轮廓GPU] 硬件设备失败0x%08lX, 转WARP\n", (unsigned long)hr);
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl,
                               1, D3D11_SDK_VERSION, &s_dev, nullptr, &s_ctx);
        if (FAILED(hr)) {
            dbgPrint("[轮廓GPU] 设备创建失败 0x%08lX\n", (unsigned long)hr);
            return false;
        }
        dbgPrint("[轮廓GPU] 使用WARP软件渲染设备\n");
    }
    return true;
}

// ---- #2228 后台初始化/组重建派发闸 ----
static std::atomic<bool> s_initInflight{false};   // kickBgInit 首次init
static std::atomic<bool> s_grpInflight{false};    // contour组重建

}  // namespace(匿名) — 以下公共API定义于 contourGpu 命名空间(与头文件声明同域)

bool tryBeginBgCompile() {
    bool idle = false;
    return s_grpInflight.compare_exchange_strong(idle, true);
}
void endBgCompile() { s_grpInflight.store(false); }

void ContourBuild::release() {
    for (int i = 0; i < 8; i++)
        if (cs[i]) { ((ID3DBlob*)cs[i])->Release(); cs[i] = nullptr; }
}

// 任意线程: 纯 D3DCompile 产 8 CS blob (源码经 getSourceCopy 锁内拷贝)
static bool compileCsBlobs(ContourBuild& b) {
    b.release();
    for (int i = 0; i < 8; i++) {
        std::string src;
        if (!shaderMgr::getSourceCopy(kCsRels[i], "contour", src)) {
            dbgPrint("[轮廓GPU] CS源码缺失: %s\n", kCsRels[i]);
            b.release();
            return false;
        }
        if (!dx11CompileShader(src.c_str(), "main", "cs_5_0",
                               reinterpret_cast<ID3DBlob**>(&b.cs[i])) ||
            !b.cs[i]) {
            dbgPrint("[轮廓GPU] CS编译失败: %s\n", kCsRels[i]);
            b.release();
            return false;
        }
    }
    return true;
}

// contour组热重载编译入口: 功能未初始化(专用设备未建/init在飞)→true空
// build 静默跳过 — 无可重建对象, 下次 kickBgInit 自然读新源码;
// 已就绪→编 8 blob(失败false, hot_reload如实报错保留旧)。
bool compileShadersBg(ContourBuild& b) {
    if (!s_gpuOk.load()) return true;
    return compileCsBlobs(b);
}

// 主线程: blob→设备对象+换装(全成功才替换; under s_mutex 与 fit 串行;
// 首次init路径置 s_gpuOk=true)
void adoptShaders(ContourBuild& b) {
    // #2272 修复: 静默跳过仅限"功能从未初始化"(设备未建 — compileShadersBg
    // 在未初始化时产空build)。旧守卫判 !s_gpuOk 会把 kickBgInit 首次初始化
    // 的编译产物无条件丢弃(s_gpuOk 恰恰要在安装成功后才置true) → 功能永久
    // 失效(编译→丢弃→重试死循环)。设备已建=s_gpuOk未置 → 正是首次init路径,
    // 必须安装。
    if (!s_dev || !s_ctx) {
        b.release();
        return;
    }
    if (!b.cs[0]) { // 空build(热重载静默跳过产物): 静默释放
        b.release();
        return;
    }
    std::lock_guard<std::mutex> lk(s_mutex);
    if (!s_dev || !s_ctx) {
        b.release();
        return;
    }
    bool all = true;
    for (int i = 0; i < 8; i++)
        if (!b.cs[i]) { all = false; break; }
    if (!all) {
        b.release();
        dbgPrint("[轮廓GPU] 换装产物不完整, 保留旧CS\n");
        return;
    }
    ID3D11ComputeShader* n[8] = {};
    for (int i = 0; i < 8; i++) {
        ID3DBlob* bl = (ID3DBlob*)b.cs[i];
        if (FAILED(s_dev->CreateComputeShader(bl->GetBufferPointer(),
                                              bl->GetBufferSize(), nullptr,
                                              &n[i])) ||
            !n[i]) {
            all = false;
            break;
        }
    }
    if (!all) {
        for (int i = 0; i < 8; i++)
            if (n[i]) n[i]->Release();
        b.release();
        dbgPrint("[轮廓GPU] CS对象创建失败, 保留旧CS\n");
        return;
    }
    if (s_cs.seed) s_cs.seed->Release();
    if (s_cs.wand) s_cs.wand->Release();
    if (s_cs.flagInit) s_cs.flagInit->Release();
    if (s_cs.flagScan) s_cs.flagScan->Release();
    if (s_cs.maskFloat) s_cs.maskFloat->Release();
    if (s_cs.blur) s_cs.blur->Release();
    if (s_cs.maskBuild) s_cs.maskBuild->Release();
    if (s_cs.edge) s_cs.edge->Release();
    s_cs.seed = n[0]; s_cs.wand = n[1]; s_cs.flagInit = n[2];
    s_cs.flagScan = n[3]; s_cs.maskFloat = n[4]; s_cs.blur = n[5];
    s_cs.maskBuild = n[6]; s_cs.edge = n[7];
    b.release();
    bool first = !s_gpuOk.load();
    s_gpuOk.store(true);
    dbgPrint("[轮廓GPU] %s (8 CS就绪)\n",
             first ? "后台初始化完成" : "热重载: CS 重建成功");
}

// 首次后台初始化(幂等): 设备+8 CS编译全在后台线程, 主线程只换装。
// 旧路径在主线程(照片编辑首次轮廓)同步建设备+编译=卡UI根因之一。
void kickBgInit() {
    if (s_gpuOk.load()) return;
    if (s_initInflight.exchange(true)) return;
    std::thread([] {
        if (!ensureDeviceBg()) {
            s_initInflight.store(false);
            return;
        }
        auto b = std::make_shared<ContourBuild>();
        bool ok = compileCsBlobs(*b);
        fcc::mainThreadPost([b, ok] {
            if (ok) adoptShaders(*b);
            else b->release();
            s_initInflight.store(false);
        });
    }).detach();
}

namespace {  // 匿名命名空间恢复(工作资源等内部实现)

// ---- 工作资源 (按尺寸懒建复用) ----
struct Work {
    int W = 0, H = 0;
    ID3D11Texture2D *texRgba = nullptr, *texLabel = nullptr, *texMask = nullptr;
    ID3D11Texture2D *texFlag = nullptr, *texFA = nullptr, *texFB = nullptr;
    ID3D11ShaderResourceView *srvRgba = nullptr, *srvLabel = nullptr;
    ID3D11ShaderResourceView *srvMask = nullptr, *srvFlag = nullptr;
    ID3D11ShaderResourceView *srvFA = nullptr, *srvFB = nullptr;
    ID3D11UnorderedAccessView *uavLabel = nullptr, *uavMask = nullptr;
    ID3D11UnorderedAccessView *uavFlag = nullptr, *uavFA = nullptr;
    ID3D11UnorderedAccessView *uavFB = nullptr;
    ID3D11Buffer *bufSeedPos = nullptr, *bufSeedCol = nullptr, *bufCb = nullptr;
    ID3D11Buffer *bufCounter = nullptr, *bufEdge = nullptr;
    ID3D11Buffer *stageCounter = nullptr, *stageEdge = nullptr;
    ID3D11Buffer *bufPoly = nullptr; // 收缩I种子: 线框锚点环(常驻256)
    ID3D11ShaderResourceView *srvSeedPos = nullptr, *srvSeedCol = nullptr;
    ID3D11ShaderResourceView *srvPoly = nullptr;
    ID3D11UnorderedAccessView *uavCounter = nullptr, *uavEdge = nullptr;
    int seedCap = 0;
    size_t edgeCap = 0;
};
static Work s_w;
// s_mutex 声明已前置(#2228 adoptShaders换装亦持该锁)

template <typename T> static void rel(T *&p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

static void releaseWork() {
    rel(s_w.srvRgba); rel(s_w.srvLabel); rel(s_w.srvMask); rel(s_w.srvFlag);
    rel(s_w.srvFA); rel(s_w.srvFB);
    rel(s_w.uavLabel); rel(s_w.uavMask); rel(s_w.uavFlag); rel(s_w.uavFA);
    rel(s_w.uavFB);
    rel(s_w.texRgba); rel(s_w.texLabel); rel(s_w.texMask); rel(s_w.texFlag);
    rel(s_w.texFA); rel(s_w.texFB);
    rel(s_w.srvSeedPos); rel(s_w.srvSeedCol); rel(s_w.uavCounter);
    rel(s_w.uavEdge);
    rel(s_w.bufSeedPos); rel(s_w.bufSeedCol); rel(s_w.bufCb);
    rel(s_w.bufCounter); rel(s_w.bufEdge);
    rel(s_w.bufPoly);
    rel(s_w.stageCounter); rel(s_w.stageEdge);
    s_w.W = s_w.H = 0;
    s_w.seedCap = 0;
    s_w.edgeCap = 0;
}

// 创建可SRV(+可选UAV)的纹理
static bool makeTex(ID3D11Texture2D **tex, ID3D11ShaderResourceView **srv,
                    ID3D11UnorderedAccessView **uav, DXGI_FORMAT fmt, int W,
                    int H) {
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)W;
    td.Height = (UINT)H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE |
                   (uav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
    if (FAILED(s_dev->CreateTexture2D(&td, nullptr, tex)))
        return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = fmt;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(s_dev->CreateShaderResourceView(*tex, &sd, srv)))
        return false;
    if (uav) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = fmt;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        if (FAILED(s_dev->CreateUnorderedAccessView(*tex, &ud, uav)))
            return false;
    }
    return true;
}

// 创建结构化缓冲(可选SRV/UAV)
static bool makeSb(ID3D11Buffer **buf, size_t count, UINT stride, bool wantSrv,
                   ID3D11ShaderResourceView **srv, bool wantUav,
                   ID3D11UnorderedAccessView **uav) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = (UINT)(count * stride);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE |
                   (wantUav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = stride;
    if (FAILED(s_dev->CreateBuffer(&bd, nullptr, buf)))
        return false;
    if (wantSrv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = (UINT)count;
        if (FAILED(s_dev->CreateShaderResourceView(*buf, &sd, srv)))
            return false;
    }
    if (wantUav) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = (UINT)count;
        if (FAILED(s_dev->CreateUnorderedAccessView(*buf, &ud, uav)))
            return false;
    }
    return true;
}

// 按工作窗尺寸(重)建资源
static bool ensureWork(int W, int H, int seedN) {
    size_t edgeCap = (size_t)12 * (W + H) + 65536;
    if (s_w.W == W && s_w.H == H && s_w.seedCap >= seedN)
        return true;
    releaseWork();
    if (!makeTex(&s_w.texRgba, &s_w.srvRgba, nullptr,
                 DXGI_FORMAT_R8G8B8A8_UINT, W, H) ||
        !makeTex(&s_w.texLabel, &s_w.srvLabel, &s_w.uavLabel,
                 DXGI_FORMAT_R32_UINT, W, H) ||
        !makeTex(&s_w.texMask, &s_w.srvMask, &s_w.uavMask, DXGI_FORMAT_R32_UINT,
                 W, H) ||
        !makeTex(&s_w.texFlag, &s_w.srvFlag, &s_w.uavFlag, DXGI_FORMAT_R32_UINT,
                 W, H) ||
        !makeTex(&s_w.texFA, &s_w.srvFA, &s_w.uavFA, DXGI_FORMAT_R32_FLOAT, W,
                 H) ||
        !makeTex(&s_w.texFB, &s_w.srvFB, &s_w.uavFB, DXGI_FORMAT_R32_FLOAT, W,
                 H))
        return false;
    if (!makeSb(&s_w.bufSeedPos, (size_t)seedN, 16, true, &s_w.srvSeedPos,
                false, nullptr) ||
        !makeSb(&s_w.bufSeedCol, (size_t)seedN * 2, 16, true, &s_w.srvSeedCol,
                false, nullptr) ||
        !makeSb(&s_w.bufPoly, kPolyCap, 16, true, &s_w.srvPoly, false,
                nullptr) ||
        !makeSb(&s_w.bufCounter, 2, 4, false, nullptr, true, &s_w.uavCounter) ||
        !makeSb(&s_w.bufEdge, edgeCap, 4, false, nullptr, true, &s_w.uavEdge))
        return false;
    { // 常量缓冲 (DYNAMIC×64B, 所有CS共用同一布局)
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = 64;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(s_dev->CreateBuffer(&bd, nullptr, &s_w.bufCb)))
            return false;
    }
    { // staging回读 (与源缓冲同尺寸, CopyResource要求)
        D3D11_BUFFER_DESC bd = {};
        bd.Usage = D3D11_USAGE_STAGING;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        bd.ByteWidth = 8;
        if (FAILED(s_dev->CreateBuffer(&bd, nullptr, &s_w.stageCounter)))
            return false;
        bd.ByteWidth = (UINT)(edgeCap * 4);
        if (FAILED(s_dev->CreateBuffer(&bd, nullptr, &s_w.stageEdge)))
            return false;
    }
    s_w.W = W;
    s_w.H = H;
    s_w.seedCap = seedN;
    s_w.edgeCap = edgeCap;
    return true;
}

// ---- cbuffer (与HLSL端CB布局一致: 16×uint32/float槽) ----
struct Cb {
    uint32_t w, h, dir, flag;
    float tol2, hueW, satW, valW;
    float hsvSum, sigma2, pad2, pad3;
    uint32_t seedX, seedY, cap, count;
};
static Cb s_cb;

static bool writeCb() {
    D3D11_MAPPED_SUBRESOURCE mp;
    if (FAILED(s_ctx->Map(s_w.bufCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp)))
        return false;
    memcpy(mp.pData, &s_cb, sizeof(s_cb));
    s_ctx->Unmap(s_w.bufCb, 0);
    s_ctx->CSSetConstantBuffers(0, 1, &s_w.bufCb);
    return true;
}

// 单次dispatch: 绑定→发射→全解绑(杜绝跨阶段UAV/SRV残留冲突)
static void dispatchCs(ID3D11ComputeShader *cs, ID3D11ShaderResourceView *const *srvs,
                       UINT srvCount, ID3D11UnorderedAccessView *const *uavs,
                       UINT uavCount, UINT tgx, UINT tgy = 1) {
    s_ctx->CSSetShader(cs, nullptr, 0);
    s_ctx->CSSetShaderResources(0, srvCount, srvs);
    s_ctx->CSSetUnorderedAccessViews(0, uavCount, uavs, nullptr);
    s_ctx->Dispatch(tgx, tgy, 1);
    static ID3D11ShaderResourceView *nullSrv[8] = {};
    static ID3D11UnorderedAccessView *nullUav[8] = {};
    s_ctx->CSSetShaderResources(0, 8, nullSrv);
    s_ctx->CSSetUnorderedAccessViews(0, 8, nullUav, nullptr);
}

static void clearUavUint(ID3D11UnorderedAccessView *uav) {
    const UINT v[4] = {0, 0, 0, 0};
    s_ctx->ClearUnorderedAccessViewUint(uav, v);
}

// 回读: 源缓冲→同尺寸staging→Map拷贝prefix
static bool readbackPrefix(ID3D11Buffer *src, ID3D11Buffer *stage, void *out,
                           size_t bytes) {
    s_ctx->CopyResource(stage, src);
    D3D11_MAPPED_SUBRESOURCE mp;
    if (FAILED(s_ctx->Map(stage, 0, D3D11_MAP_READ, 0, &mp)))
        return false;
    memcpy(out, mp.pData, bytes);
    s_ctx->Unmap(stage, 0);
    return true;
}

// ---- CPU几何/追踪工具 ----
static inline uint32_t packPx(int x, int y) {
    return ((uint32_t)(uint16_t)x << 16) | (uint32_t)(uint16_t)y;
}

// 闭合多边形弧长均匀采样N点
static std::vector<ImVec2> arcSample(const std::vector<ImVec2> &poly, int N) {
    std::vector<ImVec2> out;
    out.reserve((size_t)N);
    const int nc = (int)poly.size();
    float perim = 0;
    for (int i = 0; i < nc; i++) {
        const ImVec2 &a = poly[i];
        const ImVec2 &b = poly[(i + 1) % nc];
        perim += std::sqrt((b.x - a.x) * (b.x - a.x) +
                           (b.y - a.y) * (b.y - a.y));
    }
    if (perim < 1e-3f) {
        out.assign((size_t)N, poly[0]);
        return out;
    }
    float stepArc = perim / (float)N;
    float need = stepArc * 0.5f; // 首点偏移半步: 采样点落在弧段中点更均匀
    int idx = 0;
    ImVec2 cur = poly[0];
    for (int guard = 0; guard < N * 64 && (int)out.size() < N; guard++) {
        ImVec2 nxt = poly[(idx + 1) % nc];
        float segLen = std::sqrt((nxt.x - cur.x) * (nxt.x - cur.x) +
                                 (nxt.y - cur.y) * (nxt.y - cur.y));
        if (segLen < 1e-6f) {
            idx++;
            if (idx >= nc)
                idx = 0;
            cur = poly[idx];
            continue;
        }
        if (segLen >= need) {
            float t = need / segLen;
            cur = ImVec2(cur.x + (nxt.x - cur.x) * t,
                         cur.y + (nxt.y - cur.y) * t);
            out.push_back(cur);
            need = stepArc;
        } else {
            need -= segLen;
            cur = nxt;
            idx++;
        }
    }
    while ((int)out.size() < N)
        out.push_back(poly[0]);
    return out;
}

// 射线法点在多边形内判定
static bool pointInPoly(const ImVec2 &p, const std::vector<ImVec2> &poly) {
    bool inside = false;
    const int n = (int)poly.size();
    for (int i = 0, j = n - 1; i < n; j = i++) {
        const ImVec2 &a = poly[i];
        const ImVec2 &b = poly[j];
        if ((a.y > p.y) != (b.y > p.y)) {
            float t = (p.y - a.y) / (b.y - a.y);
            float x = a.x + t * (b.x - a.x);
            if (p.x < x)
                inside = !inside;
        }
    }
    return inside;
}

// Moore邻域边界追踪 (8连通, Moore-Neighbor经典回溯点法):
// 回溯点b = 上一边界像素; 每步从b相对p的方向顺时针扫描p的8邻域,
// 跳过b自身(已访问) — 首点为最上最左, 其西侧必不在集合(回溯位=西)。
// 闭环于回到起点; 死路(1px毛刺端点)/cap上限终止。
static void mooreTrace(std::unordered_set<uint32_t> &S, uint32_t start,
                       std::vector<uint32_t> &walk) {
    static const int kDx[8] = {1, 1, 0, -1, -1, -1, 0, 1}; // 顺时针(屏幕y向下)
    static const int kDy[8] = {0, 1, 1, 1, 0, -1, -1, -1};
    auto dirOf = [](int dx, int dy) {
        for (int k = 0; k < 8; k++)
            if (kDx[k] == dx && kDy[k] == dy)
                return k;
        return -1;
    };
    int sx = (int)(start >> 16), sy = (int)(start & 0xFFFF);
    walk.push_back(start);
    // 起步扫描: 从西侧顺时针(5,6,7,0..4)找第一个邻接像素
    int fDir = -1;
    for (int k = 1; k <= 8; k++) {
        int d = (4 + k) & 7;
        if (S.count(packPx(sx + kDx[d], sy + kDy[d]))) {
            fDir = d;
            break;
        }
    }
    if (fDir < 0)
        return; // 孤立像素
    int px = sx + kDx[fDir], py = sy + kDy[fDir]; // 当前边界像素
    int bpx = sx, bpy = sy;                       // 回溯点 = 起点
    const size_t cap = 8 * S.size() + 16;
    while ((px != sx || py != sy) && walk.size() < cap) {
        walk.push_back(packPx(px, py));
        int bd = dirOf(bpx - px, bpy - py); // 回溯点相对当前像素的方向
        if (bd < 0)
            break; // 不可能(回溯点必为8邻接), 防御
        int fd = -1;
        for (int k = 1; k <= 8; k++) {
            int d = (bd + k) & 7;
            if (S.count(packPx(px + kDx[d], py + kDy[d]))) {
                fd = d;
                break;
            }
        }
        if (fd < 0)
            break; // 死路端点
        bpx = px;
        bpy = py;
        px += kDx[fd];
        py += kDy[fd];
    }
}

// 全部边界像素 → 最长闭环 (多点/破碎时取主环)
static bool longestLoop(const std::vector<uint32_t> &pts,
                        std::vector<ImVec2> &out) {
    std::unordered_set<uint32_t> S(pts.begin(), pts.end());
    std::vector<uint32_t> best;
    int components = 0;
    while (!S.empty() && components < 4096) {
        components++;
        uint32_t start = 0xffffffff;
        for (uint32_t p : S) { // 最上最左起点(行主序即y后x最小)
            if (start == 0xffffffff ||
                (p & 0xFFFF) < (start & 0xFFFF) ||
                ((p & 0xFFFF) == (start & 0xFFFF) && p < start))
                start = p;
        }
        std::vector<uint32_t> walk;
        mooreTrace(S, start, walk);
        for (uint32_t p : walk)
            S.erase(p);
        if (walk.size() > best.size())
            best = std::move(walk);
    }
    if (best.size() < 16)
        return false;
    out.clear();
    out.reserve(best.size());
    for (uint32_t p : best)
        out.push_back(ImVec2((float)(p >> 16), (float)(p & 0xFFFF)));
    return true;
}

} // namespace

// ---- 主入口: N点并发魔术棒(纯GPU) → 环边界闭环 ----
bool fitContourGpu(const std::vector<ImVec2> &poly, const uint8_t *rgba, int W,
                   int H, const Params &p, std::vector<ImVec2> &outBoundary,
                   float *snapRatio) {
    if (snapRatio)
        *snapRatio = 0;
    outBoundary.clear();
    if (!rgba || W < 8 || H < 8 || poly.size() < 3)
        return false;

    // #2228 主线程零编译: 未就绪(首次init未派发/后台编译中/失败)→kick
    // 后台+本次返回false(调用方操作失败重试, 主线程零阻塞)
    if (!s_gpuOk.load()) {
        kickBgInit();
        return false;
    }
    std::lock_guard<std::mutex> lk(s_mutex);   // fit全流程串行(含资源复用)
    Prof prof;

    // 参数钳制 (语义与旧CPU实现一致)
    const float tol2 = std::max(p.tolerance, 0.0f) * std::max(p.tolerance, 0.0f);
    const float feather = std::clamp(p.feather, 0.0f, 50.0f);
    const float hueW = std::clamp(p.hueWeight, 0.0f, 1.0f);
    const float satW = std::clamp(p.satWeight, 0.0f, 1.0f);
    const float valW = std::clamp(p.valWeight, 0.0f, 1.0f);
    const float hsvSum = hueW + satW + valW;
    const uint32_t useHsv = hsvSum > 0.0f ? 1u : 0u;
    const int mode = p.mode ? 1 : 0; // 1=外扩 0=收缩

    // 线框bbox + 种子数(粒度反比: 0.1→128 0.5→128 1.0→64 3.0→21)
    float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
    for (const auto &q : poly) {
        bx0 = std::min(bx0, q.x);
        bx1 = std::max(bx1, q.x);
        by0 = std::min(by0, q.y);
        by1 = std::max(by1, q.y);
    }
    const float bboxMax = std::max(bx1 - bx0, by1 - by0);
    const int N = std::clamp(
        (int)std::lround(64.0f / std::clamp(p.precision, 0.1f, 3.0f)), 8, 128);

    float margin = std::clamp(bboxMax * 0.35f, 64.0f, 2048.0f);
    std::vector<uint32_t> edgePx;
    bool leak = false;
    int wx0 = 0, wy0 = 0, ww = 0, wh = 0;

    // 泄漏重试: margin → ×2 → 全图
    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt == 2) {
            wx0 = wy0 = 0;
            ww = W;
            wh = H;
        } else {
            float m = margin * (float)(1 << attempt);
            wx0 = std::clamp((int)std::floor(bx0 - m), 0, W - 1);
            wy0 = std::clamp((int)std::floor(by0 - m), 0, H - 1);
            int wx1 = std::clamp((int)std::ceil(bx1 + m), wx0, W - 1);
            int wy1 = std::clamp((int)std::ceil(by1 + m), wy0, H - 1);
            ww = wx1 - wx0 + 1;
            wh = wy1 - wy0 + 1;
        }
        const bool fullCover = (wx0 == 0 && wy0 == 0 && ww == W && wh == H);
        if (!ensureWork(ww, wh, N))
            return false;
        // 图像上传 (源行距=原W×4, 裁剪框拷贝; 2D纹理盒back必须=1否则静默无效)
        {
            D3D11_BOX box = {0, 0, 0, (UINT)ww, (UINT)wh, 1};
            s_ctx->UpdateSubresource(s_w.texRgba, 0, &box,
                                     rgba + ((size_t)wy0 * W + wx0) * 4,
                                     (UINT)(W * 4), 0);
        }
        // 种子: N点弧长均匀(窗口局部坐标) + 各自参考色
        std::vector<uint32_t> seedPos((size_t)N * 4, 0);
        std::vector<float> seedCol((size_t)N * 2 * 4, 0.0f);
        {
            std::vector<ImVec2> lpoly = poly;
            for (auto &q : lpoly) {
                q.x -= (float)wx0;
                q.y -= (float)wy0;
            }
            auto seeds = arcSample(lpoly, N);
            for (int i = 0; i < N; i++) {
                int sx = std::clamp((int)std::lround(seeds[i].x), 0, ww - 1);
                int sy = std::clamp((int)std::lround(seeds[i].y), 0, wh - 1);
                seedPos[(size_t)i * 4] = (uint32_t)sx;
                seedPos[(size_t)i * 4 + 1] = (uint32_t)sy;
                const uint8_t *px =
                    rgba + ((size_t)(sy + wy0) * W + (sx + wx0)) * 4;
                float r = px[0], g = px[1], b = px[2];
                float *ycc = &seedCol[(size_t)i * 8];
                ycc[0] = 0.299f * r + 0.587f * g + 0.114f * b;
                ycc[1] = -0.169f * r - 0.331f * g + 0.5f * b;
                ycc[2] = 0.5f * r - 0.419f * g - 0.081f * b;
                if (useHsv) {
                    float mx = std::max(r, std::max(g, b));
                    float mn = std::min(r, std::min(g, b));
                    float d = mx - mn;
                    float *hsv = &seedCol[(size_t)i * 8 + 4];
                    hsv[2] = mx;
                    hsv[1] = mx > 0.0f ? d / mx : 0.0f;
                    float h = 0.0f;
                    if (d > 1e-6f) {
                        if (mx == r)
                            h = 60.0f * std::fmod((g - b) / d, 6.0f);
                        else if (mx == g)
                            h = 60.0f * ((b - r) / d + 2.0f);
                        else
                            h = 60.0f * ((r - g) / d + 4.0f);
                        if (h < 0.0f)
                            h += 360.0f;
                    }
                    hsv[0] = h;
                }
            }
        }
        // 种子离群剔除: CR圆角过冲等会使个别采样点落出目标区(如线框贴边时
        // 采到背景色), 其参考色会诱导魔术棒泛洪整片背景 → 以逐通道中值色为
        // 参考, 剔除YCbCr距离>(1.5×容差)²的离群种子(多数种子主导匹配区);
        // 保底: 剔后<N/2时保留距离最小的N/2个(中值二义时不空转)。
        uint32_t nSeed = (uint32_t)N;
        {
            std::vector<float> ys((size_t)N), cbs((size_t)N), crs((size_t)N);
            for (int i = 0; i < N; i++) {
                ys[(size_t)i] = seedCol[(size_t)i * 8];
                cbs[(size_t)i] = seedCol[(size_t)i * 8 + 1];
                crs[(size_t)i] = seedCol[(size_t)i * 8 + 2];
            }
            auto med = [](std::vector<float> v) {
                std::nth_element(v.begin(), v.begin() + (long)v.size() / 2,
                                 v.end());
                return v[v.size() / 2];
            };
            const float medY = med(ys), medCb = med(cbs), medCr = med(crs);
            const float thresh = 2.25f * tol2; // (1.5×tol)²
            auto d2Of = [&](int i) {
                float dy = ys[(size_t)i] - medY;
                float dcb = cbs[(size_t)i] - medCb;
                float dcr = crs[(size_t)i] - medCr;
                return dy * dy + (dcb * dcb + dcr * dcr) * 0.0625f;
            };
            std::vector<uint32_t> keep;
            keep.reserve((size_t)N);
            for (int i = 0; i < N; i++)
                if (d2Of(i) <= thresh)
                    keep.push_back((uint32_t)i);
            if ((int)keep.size() < N / 2) { // 保底: 距离最小的N/2个
                std::vector<uint32_t> ord((size_t)N);
                for (int i = 0; i < N; i++)
                    ord[(size_t)i] = (uint32_t)i;
                std::partial_sort(ord.begin(), ord.begin() + N / 2, ord.end(),
                                  [&](uint32_t a, uint32_t b) {
                                      return d2Of((int)a) < d2Of((int)b);
                                  });
                keep.assign(ord.begin(), ord.begin() + N / 2);
                std::sort(keep.begin(), keep.end());
            }
            if ((int)keep.size() < N) {
                nSeed = (uint32_t)keep.size();
                std::vector<uint32_t> pos2((size_t)nSeed * 4, 0);
                std::vector<float> col2((size_t)nSeed * 8, 0.0f);
                for (uint32_t k = 0; k < nSeed; k++) {
                    uint32_t i = keep[k];
                    memcpy(&pos2[(size_t)k * 4], &seedPos[(size_t)i * 4], 16);
                    memcpy(&col2[(size_t)k * 8], &seedCol[(size_t)i * 8], 32);
                }
                seedPos = std::move(pos2);
                seedCol = std::move(col2);
                seedPos.resize((size_t)N * 4, 0);
                seedCol.resize((size_t)N * 8, 0.0f);
                if (s_prof)
                    fprintf(stderr, "[fitgpu] seeds %d->%u (离群剔除)\n", N,
                            nSeed);
            }
        }
        s_ctx->UpdateSubresource(s_w.bufSeedPos, 0, nullptr, seedPos.data(), 0, 0);
        s_ctx->UpdateSubresource(s_w.bufSeedCol, 0, nullptr, seedCol.data(), 0, 0);

        // 标签清零 + 种子写入
        clearUavUint(s_w.uavLabel);
        s_cb = Cb{};
        s_cb.w = (uint32_t)ww;
        s_cb.h = (uint32_t)wh;
        s_cb.count = nSeed;
        if (!writeCb())
            return false;
        {
            ID3D11ShaderResourceView *srvs[1] = {s_w.srvSeedPos};
            ID3D11UnorderedAccessView *uavs[1] = {s_w.uavLabel};
            dispatchCs(s_cs.seed, srvs, 1, uavs, 1, (UINT)((nSeed + 63) / 64));
        }
        prof.stage("seeds");

        // 魔术棒标签传播: 4方向扫描线轮转至收敛
        {
            bool changed = true;
            int rounds = 0;
            while (changed && rounds < 512) {
                clearUavUint(s_w.uavCounter);
                for (int dir = 0; dir < 4; dir++) {
                    s_cb.dir = (uint32_t)dir;
                    s_cb.flag = useHsv;
                    s_cb.tol2 = tol2;
                    s_cb.hueW = hueW;
                    s_cb.satW = satW;
                    s_cb.valW = valW;
                    s_cb.hsvSum = std::max(hsvSum, 1e-9f);
                    if (!writeCb())
                        return false;
                    ID3D11ShaderResourceView *srvs[2] = {s_w.srvRgba,
                                                         s_w.srvSeedCol};
                    ID3D11UnorderedAccessView *uavs[2] = {s_w.uavLabel,
                                                          s_w.uavCounter};
                    UINT tg = (UINT)(((dir <= 1 ? wh : ww) + 63) / 64);
                    dispatchCs(s_cs.wand, srvs, 2, uavs, 2, tg);
                }
                uint32_t cnt[2];
                if (!readbackPrefix(s_w.bufCounter, s_w.stageCounter, cnt, 8))
                    return false;
                changed = cnt[0] != 0;
                rounds++;
            }
        }
        prof.stage("wand");

        // mask: 直接由标签 / 羽化(高斯σ=r/2, 0.5等值线)后阈值
        const UINT gx = (UINT)((ww + 7) / 8), gy = (UINT)((wh + 7) / 8);
        if (feather >= 0.5f) {
            int r = (int)std::ceil(feather);
            float sigma = std::max(feather / 2.0f, 0.5f);
            s_cb = Cb{};
            s_cb.w = (uint32_t)ww;
            s_cb.h = (uint32_t)wh;
            if (!writeCb())
                return false;
            {
                ID3D11ShaderResourceView *srvs[1] = {s_w.srvLabel};
                ID3D11UnorderedAccessView *uavs[1] = {s_w.uavFA};
                dispatchCs(s_cs.maskFloat, srvs, 1, uavs, 1, gx, gy);
            }
            s_cb.flag = (uint32_t)r << 8;
            s_cb.sigma2 = 2.0f * sigma * sigma;
            s_cb.dir = 0;
            if (!writeCb())
                return false;
            {
                ID3D11ShaderResourceView *srvs[1] = {s_w.srvFA};
                ID3D11UnorderedAccessView *uavs[1] = {s_w.uavFB};
                dispatchCs(s_cs.blur, srvs, 1, uavs, 1, gx, gy);
            }
            s_cb.dir = 1;
            if (!writeCb())
                return false;
            {
                ID3D11ShaderResourceView *srvs[1] = {s_w.srvFB};
                ID3D11UnorderedAccessView *uavs[1] = {s_w.uavFA};
                dispatchCs(s_cs.blur, srvs, 1, uavs, 1, gx, gy);
            }
            s_cb = Cb{};
            s_cb.w = (uint32_t)ww;
            s_cb.h = (uint32_t)wh;
            s_cb.dir = 1; // srcMode=1: 羽化浮点
            if (!writeCb())
                return false;
            {
                ID3D11ShaderResourceView *srvs[2] = {s_w.srvLabel, s_w.srvFA};
                ID3D11UnorderedAccessView *uavs[1] = {s_w.uavMask};
                dispatchCs(s_cs.maskBuild, srvs, 2, uavs, 1, gx, gy);
            }
        } else {
            s_cb = Cb{};
            s_cb.w = (uint32_t)ww;
            s_cb.h = (uint32_t)wh;
            s_cb.dir = 0; // srcMode=0: 标签
            if (!writeCb())
                return false;
            {
                ID3D11ShaderResourceView *srvs[2] = {s_w.srvLabel, s_w.srvFA};
                ID3D11UnorderedAccessView *uavs[1] = {s_w.uavMask};
                dispatchCs(s_cs.maskBuild, srvs, 2, uavs, 1, gx, gy);
            }
        }
        prof.stage("mask");

        // 泛洪: 外扩=窗口边界经~U可达; 收缩=线框多边形内部~U可达
        clearUavUint(s_w.uavFlag);
        s_cb = Cb{};
        s_cb.w = (uint32_t)ww;
        s_cb.h = (uint32_t)wh;
        s_cb.dir = mode == 1 ? 0u : 1u;
        if (mode == 0) { // 收缩: 上传线框锚点环(窗口局部坐标, 弧长均匀256)
            auto ring = arcSample(poly, (int)kPolyCap);
            std::vector<float> polyUp(kPolyCap * 4, 0.0f);
            for (size_t i = 0; i < ring.size(); i++) {
                polyUp[i * 4] = ring[i].x - (float)wx0;
                polyUp[i * 4 + 1] = ring[i].y - (float)wy0;
            }
            s_cb.count = (uint32_t)ring.size();
            s_ctx->UpdateSubresource(s_w.bufPoly, 0, nullptr, polyUp.data(),
                                     0, 0);
        }
        if (!writeCb())
            return false;
        {
            ID3D11ShaderResourceView *srvs[2] = {s_w.srvMask, s_w.srvPoly};
            ID3D11UnorderedAccessView *uavs[1] = {s_w.uavFlag};
            dispatchCs(s_cs.flagInit, srvs, 2, uavs, 1, gx, gy);
        }
        {
            bool changed = true;
            int rounds = 0;
            while (changed && rounds < 512) {
                clearUavUint(s_w.uavCounter);
                for (int dir = 0; dir < 4; dir++) {
                    s_cb.dir = (uint32_t)dir;
                    if (!writeCb())
                        return false;
                    ID3D11ShaderResourceView *srvs[1] = {s_w.srvMask};
                    ID3D11UnorderedAccessView *uavs[2] = {s_w.uavFlag,
                                                          s_w.uavCounter};
                    UINT tg = (UINT)(((dir <= 1 ? wh : ww) + 63) / 64);
                    dispatchCs(s_cs.flagScan, srvs, 1, uavs, 2, tg);
                }
                uint32_t cnt[2];
                if (!readbackPrefix(s_w.bufCounter, s_w.stageCounter, cnt, 8))
                    return false;
                changed = cnt[0] != 0;
                rounds++;
            }
        }
        prof.stage("flood");

        // 边界提取 (mode: 1=外扩邻接O / 0=收缩邻接I)
        clearUavUint(s_w.uavCounter);
        s_cb = Cb{};
        s_cb.w = (uint32_t)ww;
        s_cb.h = (uint32_t)wh;
        s_cb.dir = (uint32_t)mode;
        s_cb.cap = (uint32_t)s_w.edgeCap;
        if (!writeCb())
            return false;
        {
            ID3D11ShaderResourceView *srvs[2] = {s_w.srvMask, s_w.srvFlag};
            ID3D11UnorderedAccessView *uavs[2] = {s_w.uavEdge, s_w.uavCounter};
            dispatchCs(s_cs.edge, srvs, 2, uavs, 2, gx, gy);
        }
        uint32_t cnt[2] = {0, 0};
        if (!readbackPrefix(s_w.bufCounter, s_w.stageCounter, cnt, 8))
            return false;
        leak = cnt[1] != 0;
        size_t n = std::min<size_t>(cnt[0], s_w.edgeCap);
        edgePx.assign(n, 0);
        if (n && !readbackPrefix(s_w.bufEdge, s_w.stageEdge, edgePx.data(), n * 4))
            return false;
        prof.stage("edge");
        if (s_prof)
            fprintf(stderr, "[fitgpu] attempt=%d win=(%d,%d,%d,%d) edge=%u leak=%u\n",
                    attempt, wx0, wy0, ww, wh, cnt[0], cnt[1]);

        if (!leak || fullCover)
            break; // 收敛 / 已到全图(继续用本次结果)
        // 泄漏 → margin×2重试
    }

    // 注: 贴边区域(天空/水面/地面)匹配区天然触及图像边 → 泄漏是合法状态,
    // 不据此拒绝; "整片背景泛洪"(环≈全图边框)由下方面积守卫拒绝。
    if (edgePx.size() < 16)
        return false;

    // Moore追踪 → 最长闭环 → 全图坐标
    std::vector<ImVec2> loop;
    if (!longestLoop(edgePx, loop))
        return false;
    if (s_prof)
        fprintf(stderr, "[fitgpu] loop=%zu\n", loop.size());
    for (auto &q : loop) {
        q.x += (float)wx0;
        q.y += (float)wy0;
    }

    // 外扩面积守卫: 环≈全图边框(背景整片泛洪被图像边截断) → 拒绝
    if (mode == 1) {
        double a = 0;
        for (size_t i = 0; i < loop.size(); i++) {
            const ImVec2 &u = loop[i];
            const ImVec2 &v = loop[(i + 1) % loop.size()];
            a += (double)u.x * v.y - (double)v.x * u.y;
        }
        if (std::fabs(a) * 0.5 > 0.9 * (double)W * (double)H)
            return false;
    }

    if (snapRatio) {
        auto samples = arcSample(poly, 256);
        int in = 0;
        for (const auto &q : samples)
            if (pointInPoly(q, loop))
                in++;
        *snapRatio = (float)in / (float)samples.size();
    }
    outBoundary = std::move(loop);
    prof.stage("trace");
    return true;
}

#ifdef FCC_USE_DX11
// 安装期(--gen-shader-cache)预编译全部 8 个 CS(#2126): 轮廓功能首次使用
// 才懒编译 → 首次照片编辑冷编译。仅 D3DCompile+磁盘缓存(内容寻址同键),
// 不创建专用 D3D 设备。GL 参考后端无此函数(条件编译由宿主 gen 分支保证)。
int precompileShaders() {
    int ok = 0;
    for (const char* rel : kCsRels) {
        const char* src = shaderMgr::getSource(rel, "contour");
        if (!src) continue;
        ID3DBlob* blob = nullptr;
        if (dx11CompileShader(src, "main", "cs_5_0", &blob) && blob) {
            ++ok;
            blob->Release();
        }
    }
    return ok;
}
#endif

} // namespace contourGpu
#endif // FCC_USE_DX11
