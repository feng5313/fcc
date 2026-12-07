// ============================================================================
// 闭合曲线并集 → DX11 R8 mask (图片 UV)
// mask语义原则(#10112 风主指示): 每槽mask忠实表达本槽线框几何, 跨槽遮挡
// 关系一律由渲染端shader动态判定(ps_ocean/ps_sky), 不在mask层挖除。
// Slot::Ripple: 水面并集 − 前景物线框(挖除; 天空线框除外 — 天空是水面远景,
//               #10112 水面/海洋优先级高于天空, 重叠带由 ps_ocean 动态全遮盖)
// Slot::Sky:    天空并集 (纯净, 不跨槽挖除)
// ============================================================================

#include "fx_curve_mask.h"
#include "curve.h"
#include "dx11_context.h"
#include "object_kind.h"
#include "softbody.h"
#include "viewer.h"
#include "log.h"
#include "platform_time.h"
#include "image_save.h"      // cliPrint (自测输出)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "main_dispatch.h"

namespace fxcurvemask {
namespace {

// #2233: 后台重栅格化阈值 — ≥此分辨率的栅格化+岸距离场(O(res²)×2)
// 后台线程执行(出图后首帧/切图首用不再有 100~350ms 主线程卡顿);
// 交互编辑期(拖锚点, res=256)与空mask保持同步路径(几ms)。
constexpr int kBgRasterMinRes = 512;

struct SlotState {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    int res = 0;
    bool active = false;
    bool lastEnabled = false;
    std::string lastImage;
    size_t lastCurveSig = 0;
    std::vector<uint8_t> cpu;
    // #10150 岸距离场 (Ripple 槽专用): 有符号米制, 水>0 岸<0
    ID3D11Texture2D* distTex = nullptr;
    ID3D11ShaderResourceView* distSrv = nullptr;
    // bounds 缓存: getBoundsUV 每帧 O(1) 读取, O(res²) 全量扫描仅在
    //   sync() 光栅化时做一次
    bool boundsValid = false;
    float boundsUV[4] = { 0, 0, 0, 0 };

    // (#3123 D) **非零支持域** 缓存 (阈值 >0, 含栅格 AA 柔边低值): getSupportBoundsUV
    //   O(1) 读取 — mask>0 是 blend 可能非零的最保守超集基底 (再外扩 blur 足迹)
    bool supportValid = false;
    float supportUV[4] = { 0, 0, 0, 0 };
    // (#3123 D2) **强支持域** 缓存 (raw>thr8): 模糊后值 ≤ raw 最大值 → blurred>bandLo
    //   的像素必落在 raw>bandLo 域内; scissor 用此域 + blur 半采样盒外扩 = 精确保守。
    int strongThr = -1;
    bool strongValid = false;
    float strongUV[4] = { 0, 0, 0, 0 };
    // #2233 后台重栅格化在飞标志(heavy路径) — CPU段后台线程, GPU上传段
    // 经 mainThreadPost 主线程执行(#2217 设备Create*与Present并发铁律)
    std::atomic<bool> bgBaking{false};
};

// #2233 后台烤产物包: CPU段(栅格化+EDT+bounds)输出, GPU上传段在主线程
struct BgBakeResult {
    int res = 0;
    size_t sig = 0;
    std::string img;
    std::vector<uint8_t> cpu;
    std::vector<float> dist;         // Ripple 槽: 有符号岸距离场(米)
    float boundsUV[4] = { 0, 0, 0, 0 };
    bool boundsValid = false;
    float supportUV[4] = { 0, 0, 0, 0 };   // (#3123 D) 非零支持域 (阈值>0)
    bool supportValid = false;
    double rasterMs = 0;
};

SlotState s_slots[(int)Slot::Count];

bool isObstacleKind(ObjectKind k) {
    return k == ObjectKind::Cloth || k == ObjectKind::Prop ||
           k == ObjectKind::Face || k == ObjectKind::Ornament;
}

bool kindMatchesSlot(ObjectKind k, Slot slot) {
    switch (slot) {
    case Slot::Ripple: return k == ObjectKind::Water;
    case Slot::Ground: return k == ObjectKind::Ground;
    case Slot::Sky: return k == ObjectKind::Sky;
    case Slot::Obstacle: return isObstacleKind(k);
    case Slot::Forest: return k == ObjectKind::Forest;
    case Slot::Grass: return k == ObjectKind::Grass;
    default: return false;
    }
}

/// 曲线在该slot mask中的角色
enum class PolyRole { None, Positive, Exclude };

/// mask语义原则(#10112 风主指示): 每槽mask忠实表达本槽线框几何, 跨槽
/// 遮挡关系由渲染端shader动态判定(ps_ocean 重叠带全遮盖), 不在mask层挖除。
/// - Slot::Ripple: 正相水面线框 = 正片(并集);
///   前景物线框(非Water)正相曲线 = 挖除(如水面内的小船/静物, 水波不得画在其上);
///   天空线框除外 — 天空是水面远景非前景 (#10112: 水面/海洋优先级高于
///   天空, 天空线框不得"顶开"水波/海洋; 重叠带遮挡在 ps_ocean 内判定);
///   反相水面线框(inverted) = 挖除(结构体注释「删除mask区域(挖孔)」语义)
/// - Slot::Sky: 天空线框 = 正片; 纯净不挖除水面 (天空pass先于海洋pass,
///   重叠带被海洋全遮盖, 边缘融合带背景是天空pass输出而非原图)
/// - 反相的其他线框: 其挖孔语义只作用于自身属性mask(未实现), 不影响水面mask
/// - 其余slot维持并集语义
PolyRole classifyCurveRole(const BezierCurve& c, Slot slot) {
    if (c.anchors.size() < 3) return PolyRole::None;
    const bool match = kindMatchesSlot(c.objectKind, slot);
    if (slot == Slot::Ripple) {
        if (c.inverted) return match ? PolyRole::Exclude : PolyRole::None;
        if (match) return PolyRole::Positive;
        if (c.objectKind == ObjectKind::Sky) return PolyRole::None;
        return PolyRole::Exclude;
    }
    return match ? PolyRole::Positive : PolyRole::None;
}

size_t curveSignature(const std::vector<BezierCurve>& curves, Slot slot) {
    size_t h = 0xC0FFEEu ^ ((size_t)slot * 0x9e3779b9u);
    for (size_t ci = 0; ci < curves.size(); ci++) {
        // 挖除相关曲线(如水面内的其他线框)也参与签名 —
        // 增删/移动小船等操作必须触发水面mask重栅格化
        const bool match = kindMatchesSlot(curves[ci].objectKind, slot);
        if (!match && classifyCurveRole(curves[ci], slot) == PolyRole::None) continue;
        const auto& a = curves[ci].anchors;
        h ^= a.size() + 0x9e3779b9;
        h = h * 1315423911u + (size_t)curves[ci].objectKind * 0x85ebca6bu;
        // 反相标志影响角色分类(正片↔挖除), 必须入签
        if (curves[ci].inverted)
            h = h * 1315423911u + 0x1BADB002u;
        // 矩形线框标志影响签名 (矩形vs曲线采样结果不同)
        if (curves[ci].isRect)
            h = h * 1315423911u + 0x5f3759dfu;
        for (const auto& p : a) {
            uint32_t ux, uy;
            memcpy(&ux, &p.x, 4);
            memcpy(&uy, &p.y, 4);
            h = h * 1315423911u + ux + uy * 0x85ebca6b;
        }
    }
    return h;
}

void destroyTex(SlotState& s) {
    SAFE_RELEASE(s.srv);
    SAFE_RELEASE(s.tex);
    SAFE_RELEASE(s.distSrv);
    SAFE_RELEASE(s.distTex);
    s.res = 0;
}

bool ensureTex(SlotState& s, int res) {
    if (s.tex) {
        D3D11_TEXTURE2D_DESC cur;
        s.tex->GetDesc(&cur);
        if (s.res == res && cur.MipLevels > 1) return true;  // 须带 mip 链
    }
    destroyTex(s);
    s.res = res;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = (UINT)res;
    td.MipLevels = 0;               // 全 mip 链 (GPU端融合 blur 用, #10112)
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    // GenerateMips 必需此标志: 缺失时运行时静默忽略调用, mip1+ 保持黑
    // (#10112八轮: skMaskBlur 采高级mip恒0 = 融合调节无作用的根因)
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s.tex))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = (UINT)-1;   // 全链视图
    if (FAILED(g_dx11.device->CreateShaderResourceView(s.tex, &sd, &s.srv))) {
        destroyTex(s);
        return false;
    }
    return true;
}

struct PolyBB {
    std::vector<ImVec2> pts;
    float minU = 0, maxU = 1, minV = 0, maxV = 1;
};

/// 收集slot的正片/挖除两组多边形 (densify 8: 足够平滑, 比 16 少一半边 → PIP 更快)
void collectSlotPolys(const std::vector<BezierCurve>& curves, Slot slot,
                      std::vector<PolyBB>& pos, std::vector<PolyBB>& excl) {
    pos.clear();
    excl.clear();
    for (size_t ci = 0; ci < curves.size(); ci++) {
        PolyRole role = classifyCurveRole(curves[ci], slot);
        if (role == PolyRole::None) continue;
        auto dense = sampleClosedCurve(curves[ci].anchors, 8, curves[ci].isRect);
        if (dense.size() < 3) continue;
        PolyBB p;
        p.minU = p.maxU = dense[0].x;
        p.minV = p.maxV = dense[0].y;
        for (const auto& q : dense) {
            if (q.x < p.minU) p.minU = q.x;
            if (q.x > p.maxU) p.maxU = q.x;
            if (q.y < p.minV) p.minV = q.y;
            if (q.y > p.maxV) p.maxV = q.y;
        }
        p.pts = std::move(dense);
        (role == PolyRole::Positive ? pos : excl).push_back(std::move(p));
    }
}

/// 纯CPU栅格化: 正片并集 − 挖除并集 → R8 (255=mask内); 无模糊纯硬边,
/// 边缘融合/AA统一由GPU消费端(shader)处理 (风主令: 不要CPU端blur流程)
/// 扫描线偶奇填充: 纯硬边二值 (融合/AA全在GPU消费端, 风主令 #10112)
void rasterizePolys(std::vector<uint8_t>& cpu, int res,
                    const std::vector<PolyBB>& pos,
                    const std::vector<PolyBB>& excl) {
    cpu.assign((size_t)res * (size_t)res, 0);
    if (pos.empty()) return;

    std::vector<float> xs;
    xs.reserve(64);
    auto fillSpans = [&](float v, uint8_t* row, uint8_t val) {
        for (const auto& poly : (val ? pos : excl)) {
            if (v < poly.minV || v > poly.maxV) continue;
            const auto& p = poly.pts;
            const int n = (int)p.size();
            xs.clear();
            for (int i = 0, j = n - 1; i < n; j = i++) {
                float yi = p[i].y, yj = p[j].y;
                if ((yi > v) != (yj > v))
                    xs.push_back((p[j].x - p[i].x) * (v - yi) / (yj - yi) +
                                 p[i].x);
            }
            if (xs.size() < 2) continue;
            std::sort(xs.begin(), xs.end());
            for (size_t k = 0; k + 1 < xs.size(); k += 2) {
                float a = xs[k], b = xs[k + 1];
                if (b <= a) continue;
                int x0 = std::clamp((int)std::floor(a * res - 0.5f) + 1, 0, res);
                int x1 = std::clamp((int)std::ceil(b * res - 0.5f), 0, res);
                for (int x = x0; x < x1; x++) row[x] = val;
            }
        }
    };
    for (int y = 0; y < res; y++) {
        float v = ((float)y + 0.5f) / (float)res;
        uint8_t* row = &cpu[(size_t)y * (size_t)res];
        fillSpans(v, row, 255);
        fillSpans(v, row, 0);
    }
}

void rasterizeSlot(SlotState& s, const std::vector<BezierCurve>& curves, Slot slot, int res) {
    std::vector<PolyBB> pos, excl;
    collectSlotPolys(curves, slot, pos, excl);
    // #10112: 统一GPU端 — 栅格化纯硬边无CPU blur, 融合/AA在各消费端shader做
    rasterizePolys(s.cpu, res, pos, excl);
}

// ----------------------------------------------------------------------------
// #10150 岸距离场 — Meijster 精确欧氏距离变换 (2-pass 分离下包络)
// 根治多层硬边界: 旧 PS 逐像素 raymarch 在二值 mask 上插值退化 → 岸距
// 量化成级距环带。CPU 一次算全场 (O(res²)), shader 双线性采样天然连续。
// ----------------------------------------------------------------------------

/// 每像素到 seed 集的平方欧氏距离 (seed(x,y)=true → 0)。
/// Meijster 2-pass: phase1=一维线性距离 G, phase2 抛物线组合 (u-i)²+G²。
/// seed 集为空时输出 ~(res-1)² (消费端 400m 封顶=深水语义)。
void edtSquared(const std::vector<uint8_t>& cpu, int res, bool seedInside,
                std::vector<int>& d2) {
    const int INF = res + 1;
    d2.assign((size_t)res * (size_t)res, INF);
    // phase 1: 逐列一维线性距离 (垂直扫描, 两次)
    for (int x = 0; x < res; x++) {
        bool seedv = ((cpu[(size_t)x] > 127) == seedInside);
        d2[(size_t)x] = seedv ? 0 : INF;
        for (int y = 1; y < res; y++) {
            size_t i = (size_t)y * (size_t)res + (size_t)x;
            seedv = ((cpu[i] > 127) == seedInside);
            d2[i] = seedv ? 0 : 1 + d2[i - (size_t)res];
        }
        for (int y = res - 2; y >= 0; y--) {
            size_t i = (size_t)y * (size_t)res + (size_t)x;
            int dn = d2[i + (size_t)res] + 1;
            if (dn < d2[i]) d2[i] = dn;
        }
    }
    // phase 2: 逐行分离下包络 (Meijster scan; F(i,x)=(x-i)²+G[i]²)
    std::vector<int> s(res), t(res), out((size_t)res);
    for (int y = 0; y < res; y++) {
        const size_t rb = (size_t)y * (size_t)res;
        int q = 0;
        s[0] = 0; t[0] = 0;
        for (int u = 1; u < res; u++) {
            const int gu2 = d2[rb + (size_t)u] * d2[rb + (size_t)u];
            while (q >= 0) {
                const int gs2 = d2[rb + (size_t)s[q]] * d2[rb + (size_t)s[q]];
                const int dt = t[q] - s[q];
                const int du2 = t[q] - u;
                if (dt * dt + gs2 > du2 * du2 + gu2) q--;
                else break;
            }
            if (q < 0) {
                q = 0; s[0] = u; t[0] = 0;
            } else {
                const int gs2 = d2[rb + (size_t)s[q]] * d2[rb + (size_t)s[q]];
                const int num = u * u + gu2 - s[q] * s[q] - gs2;
                const int den = 2 * u - 2 * s[q];   // >0 恒成立
                int wq = num / den;                  // floor (num 可负)
                if (num % den != 0 && num < 0) wq--;
                const int w = 1 + wq;
                if (w < res) {
                    q++; s[q] = u; t[q] = w;
                }
            }
        }
        for (int u = res - 1; u >= 0; u--) {
            const int du = u - s[q];
            const int gs2 = d2[rb + (size_t)s[q]] * d2[rb + (size_t)s[q]];
            out[u] = du * du + gs2;
            if (u == t[q]) q--;
        }
        for (int u = 0; u < res; u++) d2[rb + (size_t)u] = out[u];
    }
}

bool ensureDistTex(SlotState& s, int res) {
    if (s.distTex) {
        D3D11_TEXTURE2D_DESC cur;
        s.distTex->GetDesc(&cur);
        if (s.res == res && cur.Width == (UINT)res) return true;
        SAFE_RELEASE(s.distSrv);
        SAFE_RELEASE(s.distTex);
    }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = (UINT)res;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s.distTex)))
        return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(g_dx11.device->CreateShaderResourceView(s.distTex, &sd,
                                                       &s.distSrv))) {
        SAFE_RELEASE(s.distTex);
        return false;
    }
    return true;
}

/// Ripple mask → 有符号岸距离场 CPU段 (米, 水>0 岸<0)。
/// 横向标定 UV 宽=200m (与海洋取景一致); 距离封顶 ±400m (全水/全岸)。
/// #2233: 纯CPU计算段 — 后台线程可执行(局部缓冲, 无static竞争);
/// GPU上传段见 uploadShoreDistance(主线程)。
static void computeShoreData(const std::vector<uint8_t>& cpu, int res,
                             std::vector<float>& out) {
    std::vector<int> d2w, d2l;   // 局部缓冲: 同步/后台两路径并发安全
    edtSquared(cpu, res, false, d2w);   // seed=岸 → 水内侧距离
    edtSquared(cpu, res, true, d2l);    // seed=水 → 岸内侧距离
    out.resize((size_t)res * (size_t)res);
    const float mpp = 200.0f / (float)res;
    const float cap = 400.0f;
    for (size_t i = 0; i < out.size(); i++) {
        float d = (cpu[i] > 127)
                      ? sqrtf((float)d2w[i]) * mpp
                      : -sqrtf((float)d2l[i]) * mpp;
        out[i] = std::clamp(d, -cap, cap);
    }
}

/// 岸距离场 GPU上传段 (R32F纹理创建+拷贝) — 仅主线程(#2217 铁律)
static void uploadShoreDistance(SlotState& s, const std::vector<float>& out,
                                int res) {
    if (!g_dx11.device || out.empty()) return;
    if (!ensureDistTex(s, res)) return;
    D3D11_BOX box = {};
    box.right = (UINT)res;
    box.bottom = (UINT)res;
    box.back = 1;
    g_dx11.context->UpdateSubresource(s.distTex, 0, &box, out.data(),
                                      (UINT)(res * sizeof(float)), 0);
}

void computeShoreDistance(SlotState& s) {
    const int res = s.res;
    if (res < 2 || s.cpu.empty() || !g_dx11.device) return;
    std::vector<float> out;
    computeShoreData(s.cpu, res, out);
    uploadShoreDistance(s, out, res);
}

bool anyCurvesForSlot(const std::vector<BezierCurve>& curves, Slot slot) {
    for (const auto& c : curves) {
        if (kindMatchesSlot(c.objectKind, slot) && c.anchors.size() >= 3)
            return true;
    }
    return false;
}

bool slotNeedsRasterize(const SlotState& s, const std::vector<BezierCurve>& curves,
                        Slot slot, bool enabled, int res, size_t* outSig) {
    if (!enabled) return false;
    bool any = anyCurvesForSlot(curves, slot);
    size_t sig = curveSignature(curves, slot) ^ (any ? 1u : 0u) ^ 0xB10Bu;
    if (outSig) *outSig = sig;
    if (!any) {
        // 清空也算一次轻量更新; 不算重栅格化
        return false;
    }
    const std::string& img = g_overlay.currentImage;
    if (s.active && s.lastEnabled && s.lastCurveSig == sig &&
        s.lastImage == img && s.res == res && s.srv)
        return false;
    return true;
}

SlotState& slotRef(Slot slot) {
    int i = (int)slot;
    if (i < 0 || i >= (int)Slot::Count) i = 0;
    return s_slots[i];
}

// ----------------------------------------------------------------------------
// #2233 后台重栅格化 — 高分辨率(≥kBgRasterMinRes)栅格化+岸距离场后台
// 线程执行, 主线程只做 GPU 上传换装(mainThreadPost, #2217 设备Create*
// 与 Present 并发的驱动崩溃铁律)。出图后首帧/切图首用不再有主线程
// 100~350ms 卡顿; 烤制期间沿用旧 mask(s.active 保持)渐进切换无闪烁,
// 完成帧 g_viewer.needsUpdate 唤醒渲染。快照期间曲线/图片变化 → 上传
// 段校验 sig 过期即丢弃, 下帧 sync 重新 kick。
// ----------------------------------------------------------------------------
void kickBgBake(Slot slot, const std::vector<BezierCurve>& curves,
                const std::string& img, size_t sig, int res) {
    SlotState& s = slotRef(slot);
    if (s.bgBaking.exchange(true, std::memory_order_acq_rel))
        return;   // 已在飞
    std::vector<BezierCurve> snap = curves;   // 主线程快照(后台不碰共享态)
    std::thread([slot, snap = std::move(snap), img, sig, res]() {
        BgBakeResult r;
        r.res = res;
        r.sig = sig;
        r.img = img;
        double t0 = platformGetTime();
        std::vector<PolyBB> pos, excl;
        collectSlotPolys(snap, slot, pos, excl);
        rasterizePolys(r.cpu, res, pos, excl);
        if (slot == Slot::Ripple) computeShoreData(r.cpu, res, r.dist);
        // bounds O(res²) 扫描 (与 sync 同步路径同款); (#3123 D) 同扫描顺带算非零支持域
        {
            int xMin = res, xMax = -1, yMin = res, yMax = -1;
            int sxMin = res, sxMax = -1, syMin = res, syMax = -1;
            for (int y = 0; y < res; y++) {
                const uint8_t* row = &r.cpu[(size_t)y * (size_t)res];
                for (int x = 0; x < res; x++) {
                    const uint8_t v = row[x];
                    if (v > 127) {
                        if (x < xMin) xMin = x;
                        if (x > xMax) xMax = x;
                        if (y < yMin) yMin = y;
                        if (y > yMax) yMax = y;
                    }
                    if (v > 0) {
                        if (x < sxMin) sxMin = x;
                        if (x > sxMax) sxMax = x;
                        if (y < syMin) syMin = y;
                        if (y > syMax) syMax = y;
                    }
                }
            }
            if (xMax >= 0) {
                r.boundsUV[0] = (float)xMin / (float)(res - 1);
                r.boundsUV[1] = (float)yMin / (float)(res - 1);
                r.boundsUV[2] = (float)xMax / (float)(res - 1);
                r.boundsUV[3] = (float)yMax / (float)(res - 1);
                r.boundsValid = true;
            }
            if (sxMax >= 0) {
                r.supportUV[0] = (float)sxMin / (float)(res - 1);
                r.supportUV[1] = (float)syMin / (float)(res - 1);
                r.supportUV[2] = (float)sxMax / (float)(res - 1);
                r.supportUV[3] = (float)syMax / (float)(res - 1);
                r.supportValid = true;
            }
        }
        r.rasterMs = (platformGetTime() - t0) * 1000.0;
        fcc::mainThreadPost([slot, r = std::move(r)]() mutable {
            SlotState& s = slotRef(slot);
            // 快照期间曲线/图已变(编辑/切图) → 丢弃, 下帧 sync 重新 kick
            const auto& curvesNow = g_overlay.currentCurves();
            size_t sigNow = curveSignature(curvesNow, slot) ^
                            (anyCurvesForSlot(curvesNow, slot) ? 1u : 0u) ^
                            0xB10Bu;
            if (sigNow == r.sig && g_overlay.currentImage == r.img &&
                g_dx11.device && g_dx11.context) {
                double t1 = platformGetTime();
                if (ensureTex(s, r.res)) {
                    s.cpu = std::move(r.cpu);
                    D3D11_BOX box = {};
                    box.right = (UINT)r.res;
                    box.bottom = (UINT)r.res;
                    box.back = 1;
                    g_dx11.context->UpdateSubresource(
                        s.tex, 0, &box, s.cpu.data(), (UINT)r.res, 0);
                    g_dx11.context->GenerateMips(s.srv);
                    if (!r.dist.empty()) uploadShoreDistance(s, r.dist, r.res);
                    s.boundsValid = r.boundsValid;
                    if (r.boundsValid)
                        memcpy(s.boundsUV, r.boundsUV, sizeof(float) * 4);
                    s.supportValid = r.supportValid;   // (#3123 D)
                    if (r.supportValid)
                        memcpy(s.supportUV, r.supportUV, sizeof(float) * 4);
                    s.strongValid = false;             // (#3123 D2) 栅格变→阈值域失效
                    s.strongThr = -1;
                    s.lastEnabled = true;
                    s.lastCurveSig = r.sig;
                    s.lastImage = r.img;
                    s.active = true;
                    dbgPrint("[mask] bg sync slot=%d res=%d: 栅格化%.1fms(后台) 上传%.1fms(主线程)\n",
                             (int)slot, r.res, r.rasterMs,
                             (platformGetTime() - t1) * 1000.0);
                    g_viewer.needsUpdate = true;   // 新mask就绪, 唤醒渲染帧
                } else {
                    s.active = false;
                }
            } else {
                dbgPrint("[mask] bg sync slot=%d res=%d 过期丢弃(编辑/切图中)\n",
                         (int)slot, r.res);
            }
            s.bgBaking.store(false, std::memory_order_release);
        });
    }).detach();
}

} // namespace

bool sync(Slot slot, bool enabled, int resolution) {
    SlotState& s = slotRef(slot);
    if (!g_dx11.device || !g_dx11.context) {
        s.active = false;
        return false;
    }
    if (!enabled || (int)slot < 0 || (int)slot >= (int)Slot::Count) {
        s.active = false;
        s.lastEnabled = false;
        return false;
    }

    const auto& curves = g_overlay.currentCurves();
    bool any = anyCurvesForSlot(curves, slot);
    int res = std::clamp(resolution, 64, 1024);   // #9656八轮: Sky槽1024(锯齿AA)
    size_t sig = curveSignature(curves, slot) ^ (any ? 1u : 0u) ^ 0xB10Bu;
    const std::string& img = g_overlay.currentImage;
    if (s.active && s.lastEnabled && s.lastCurveSig == sig &&
        s.lastImage == img && s.res == res && s.srv) {
        return true;
    }

    // #2233: heavy(高分辨率栅格化+Ripple岸距离场 O(res²))后台线程烤,
    // 主线程零重活; 在飞/完成前本调用沿用旧mask(s.active)渐进过渡。
    // 空mask与交互编辑期低分辨率(res<kBgRasterMinRes, ~几ms)保持同步路径。
    if (any && res >= kBgRasterMinRes) {
        kickBgBake(slot, curves, img, sig, res);
        return s.active;
    }

    if (!ensureTex(s, res)) {
        s.active = false;
        return false;
    }
    if (any)
        rasterizeSlot(s, curves, slot, res);
    else
        s.cpu.assign((size_t)res * (size_t)res, 0);
    D3D11_BOX box = {};
    box.right = (UINT)res;
    box.bottom = (UINT)res;
    box.back = 1;
    g_dx11.context->UpdateSubresource(s.tex, 0, &box, s.cpu.data(), (UINT)res, 0);
    g_dx11.context->GenerateMips(s.srv);   // mip0更新后重建全链 (#10112 GPU端融合)

    // #10150 岸距离场: Ripple 槽 mask 变化时重算 (连续场, 海洋岸坡物理用)
    if (slot == Slot::Ripple) computeShoreDistance(s);

    // bounds 缓存重建 (O(res²) 扫描只在光栅化后做一次); (#3123 D) 同扫描算非零支持域
    s.boundsValid = false;
    s.supportValid = false;
    s.strongValid = false;   // (#3123 D2) 栅格变→阈值域失效
    s.strongThr = -1;
    {
        int xMin = res, xMax = -1, yMin = res, yMax = -1;
        int sxMin = res, sxMax = -1, syMin = res, syMax = -1;
        for (int y = 0; y < res; y++) {
            const uint8_t* row = &s.cpu[(size_t)y * (size_t)res];
            for (int x = 0; x < res; x++) {
                const uint8_t v = row[x];
                if (v > 127) {
                    if (x < xMin) xMin = x;
                    if (x > xMax) xMax = x;
                    if (y < yMin) yMin = y;
                    if (y > yMax) yMax = y;
                }
                if (v > 0) {
                    if (x < sxMin) sxMin = x;
                    if (x > sxMax) sxMax = x;
                    if (y < syMin) syMin = y;
                    if (y > syMax) syMax = y;
                }
            }
        }
        if (xMax >= 0) {
            s.boundsUV[0] = (float)xMin / (float)(res - 1);
            s.boundsUV[1] = (float)yMin / (float)(res - 1);
            s.boundsUV[2] = (float)xMax / (float)(res - 1);
            s.boundsUV[3] = (float)yMax / (float)(res - 1);
            s.boundsValid = true;
        }
        if (sxMax >= 0) {
            s.supportUV[0] = (float)sxMin / (float)(res - 1);
            s.supportUV[1] = (float)syMin / (float)(res - 1);
            s.supportUV[2] = (float)sxMax / (float)(res - 1);
            s.supportUV[3] = (float)syMax / (float)(res - 1);
            s.supportValid = true;
        }
    }

    s.lastEnabled = true;
    s.lastCurveSig = sig;
    s.lastImage = img;
    s.active = true;
    return true;
}

bool wouldRasterize(Slot slot, bool enabled, int resolution) {
    if (!enabled || (int)slot < 0 || (int)slot >= (int)Slot::Count) return false;
    if (!g_dx11.device) return false;
    // #2233: 后台烤在飞 — 本帧 sync 零主线程重活(kickBgBake 幂等跳过,
    // 旧mask服役), 不占主循环 heavy 分帧配额(否则在飞槽会饿住后续槽)
    if (slotRef(slot).bgBaking.load(std::memory_order_acquire)) return false;
    int res = std::clamp(resolution, 64, 1024);   // #9656八轮: Sky槽1024(锯齿AA)
    return slotNeedsRasterize(slotRef(slot), g_overlay.currentCurves(), slot, enabled, res, nullptr);
}

namespace {
int s_prebakeIdx = 0;
struct PrebakeJob { Slot slot; bool en; };
void fillPrebakeJobs(PrebakeJob out[6]) {
    const bool anyWater = hasWaterSurfaceCurves();
    const bool anyGround = hasGroundSurfaceCurves();
    const bool anySky = hasSkySurfaceCurves();
    const bool anyObstacle = !anySky && hasObstacleCurves();
    const bool anyForest = hasForestSwayCurves();
    const bool anyGrass = hasGrassSwayCurves();
    out[0] = { Slot::Ripple, anyWater };
    out[1] = { Slot::Ground, anyGround };
    out[2] = { Slot::Sky, anySky };
    out[3] = { Slot::Obstacle, anyObstacle };
    out[4] = { Slot::Forest, anyForest };
    out[5] = { Slot::Grass, anyGrass };
}
} // namespace

void prebakeResetProgress() { s_prebakeIdx = 0; }

bool prebakeProgressOne(int resolution) {
    PrebakeJob jobs[6];
    fillPrebakeJobs(jobs);
    if (s_prebakeIdx >= 6) return false;
    int i = s_prebakeIdx++;
    double t0 = platformGetTime();
    sync(jobs[i].slot, jobs[i].en, resolution);
    if (jobs[i].en)
        dbgPrint("[mask] prebake slot=%d en=1: %.1fms\n", i,
                 (platformGetTime() - t0) * 1000.0);
    return s_prebakeIdx < 6;
}

void prebakeForCurrentImage(int resolution) {
    prebakeResetProgress();
    double t0 = platformGetTime();
    while (prebakeProgressOne(resolution)) {
    }
    dbgPrint("[mask] prebake 全部完成: %.1fms\n", (platformGetTime() - t0) * 1000.0);
}

bool active(Slot slot) {
    const SlotState& s = slotRef(slot);
    return s.active && s.srv;
}

ID3D11ShaderResourceView* srv(Slot slot) {
    return active(slot) ? slotRef(slot).srv : nullptr;
}

ID3D11ShaderResourceView* shoreDistSrv() {
    const SlotState& s = slotRef(Slot::Ripple);
    return (s.active && s.distSrv) ? s.distSrv : nullptr;
}

ImageMap currentImageMap(Slot slot) {
    ImageMap m;
    if (!active(slot) || !g_viewer.dimsLoaded) return m;
    float sx = (float)g_dx11.width / (float)(g_viewer.screenW > 0 ? g_viewer.screenW : 1);
    float sy = (float)g_dx11.height / (float)(g_viewer.screenH > 0 ? g_viewer.screenH : 1);
    m.centerX = (g_viewer.screenW * 0.5f + g_viewer.offsetX) * sx;
    m.centerY = (g_viewer.screenH * 0.5f + g_viewer.offsetY) * sy;
    m.dispW = (std::max)(1.0f, g_viewer.baseW * g_viewer.scale * sx);
    m.dispH = (std::max)(1.0f, g_viewer.baseH * g_viewer.scale * sy);
    float rad = g_viewer.rotation * 3.14159265f / 180.0f;
    m.cosR = cosf(rad);
    m.sinR = sinf(rad);
    m.useMask = 1.0f;
    return m;
}

bool containsUV(Slot slot, float u, float v) {
    const SlotState& s = slotRef(slot);
    if (!active(slot) || s.cpu.empty() || s.res < 1) return true;
    if (u < 0.0f || v < 0.0f || u > 1.0f || v > 1.0f) return false;
    int x = std::clamp((int)(u * (float)s.res), 0, s.res - 1);
    int y = std::clamp((int)(v * (float)s.res), 0, s.res - 1);
    return s.cpu[(size_t)y * (size_t)s.res + (size_t)x] > 127;
}

bool containsScreenPixel(Slot slot, float screenX, float screenY) {
    if (!active(slot)) return true;
    ImageMap map = currentImageMap(slot);
    if (map.useMask < 0.5f) return true;
    float dx = screenX - map.centerX, dy = screenY - map.centerY;
    float lx = map.cosR * dx + map.sinR * dy;
    float ly = -map.sinR * dx + map.cosR * dy;
    float u = lx / map.dispW + 0.5f;
    float v = ly / map.dispH + 0.5f;
    return containsUV(slot, u, v);
}

// 曲线签名导出 (供 sway 线条检测缓存失效判定)
size_t currentCurveSig(Slot slot) {
    const auto& curves = g_overlay.currentCurves();
    bool any = anyCurvesForSlot(curves, slot);
    return curveSignature(curves, slot) ^ (any ? 1u : 0u) ^ 0xB10Bu;
}

// 栅格版本一致性 — sync() 成功路径把 lastCurveSig 更新为当前
//   sig; heavy 分帧跳过/quiet 期时保持旧值 → 据此判断"该槽 mask 已含 sig"
bool rasterUpToDate(Slot slot, size_t curveSig) {
    const SlotState& s = slotRef(slot);
    return s.active && s.lastEnabled && s.lastCurveSig == curveSig &&
           s.srv != nullptr;
}

const uint8_t* cpuData(Slot slot) {
    const SlotState& s = slotRef(slot);
    if (!active(slot) || s.cpu.empty()) return nullptr;
    return s.cpu.data();
}

int resolution(Slot slot) {
    const SlotState& s = slotRef(slot);
    return active(slot) ? s.res : 0;
}

// 获取mask的UV空间包围盒 (uMin, vMin, uMax, vMax)
// 如果mask未激活或全空, 返回false
// vMin=顶部(高频侧), vMax=底部(低频侧) — 与UV空间一致
// O(1) 读缓存 (扫描在 sync() 光栅化路径做一次)
bool getBoundsUV(Slot slot, float& uMin, float& vMin, float& uMax, float& vMax) {
    const SlotState& s = slotRef(slot);
    if (!active(slot) || s.cpu.empty() || s.res < 1) return false;
    if (s.boundsValid) {
        uMin = s.boundsUV[0];
        vMin = s.boundsUV[1];
        uMax = s.boundsUV[2];
        vMax = s.boundsUV[3];
        return true;
    }
    int res = s.res;
    int xMin = res, xMax = -1, yMin = res, yMax = -1;
    for (int y = 0; y < res; y++) {
        const uint8_t* row = &s.cpu[(size_t)y * (size_t)res];
        for (int x = 0; x < res; x++) {
            if (row[x] > 127) {
                if (x < xMin) xMin = x;
                if (x > xMax) xMax = x;
                if (y < yMin) yMin = y;
                if (y > yMax) yMax = y;
            }
        }
    }
    if (xMax < 0) return false; // 全空mask
    uMin = (float)xMin / (float)(res - 1);
    uMax = (float)xMax / (float)(res - 1);
    vMin = (float)yMin / (float)(res - 1);
    vMax = (float)yMax / (float)(res - 1);
    return true;
}
// (#3123 D) mask 非零支持域包围盒 (阈值 >0): scissor/可见域的最保守基底 —
// getBoundsUV(>127) 不含栅格 AA 柔边低值, 用它裁剪会切到 blend>0 像素。
// (#3123 D2) thr8>0: 强支持域 (raw>thr8)。模糊 (SampleLevel 三线) 输出 ≤ raw 最大值,
//   故 blurred>bandLo 的像素必落在 raw>bandLo 域内 → 该域 + blur 半盒外扩 = 精确保守。
bool getSupportBoundsUV(Slot slot, float& uMin, float& vMin, float& uMax, float& vMax,
                        int thr8) {
    SlotState& s = slotRef(slot);
    if (!active(slot) || s.cpu.empty() || s.res < 1) return false;
    if (thr8 <= 0) {
        if (s.supportValid) {
            uMin = s.supportUV[0];
            vMin = s.supportUV[1];
            uMax = s.supportUV[2];
            vMax = s.supportUV[3];
            return true;
        }
    } else if (s.strongValid && s.strongThr == thr8) {
        uMin = s.strongUV[0];
        vMin = s.strongUV[1];
        uMax = s.strongUV[2];
        vMax = s.strongUV[3];
        return true;
    }
    int res = s.res;
    int xMin = res, xMax = -1, yMin = res, yMax = -1;
    for (int y = 0; y < res; y++) {
        const uint8_t* row = &s.cpu[(size_t)y * (size_t)res];
        for (int x = 0; x < res; x++) {
            if ((int)row[x] > thr8) {
                if (x < xMin) xMin = x;
                if (x > xMax) xMax = x;
                if (y < yMin) yMin = y;
                if (y > yMax) yMax = y;
            }
        }
    }
    if (xMax < 0) return false;   // 该阈值下无内容 (全空 mask / 全域 ≤thr8)
    uMin = (float)xMin / (float)(res - 1);
    uMax = (float)xMax / (float)(res - 1);
    vMin = (float)yMin / (float)(res - 1);
    vMax = (float)yMax / (float)(res - 1);
    if (thr8 <= 0) {
        s.supportUV[0] = uMin; s.supportUV[1] = vMin;
        s.supportUV[2] = uMax; s.supportUV[3] = vMax;
        s.supportValid = true;
    } else {
        s.strongUV[0] = uMin; s.strongUV[1] = vMin;
        s.strongUV[2] = uMax; s.strongUV[3] = vMax;
        s.strongThr = thr8;
        s.strongValid = true;
    }
    return true;
}

void shutdown() {
    for (int i = 0; i < (int)Slot::Count; i++) {
        destroyTex(s_slots[i]);
        s_slots[i].cpu.clear();
        s_slots[i].active = false;
        s_slots[i].lastEnabled = false;
        s_slots[i].lastCurveSig = 0;
        s_slots[i].lastImage.clear();
    }
}


} // namespace fxcurvemask

