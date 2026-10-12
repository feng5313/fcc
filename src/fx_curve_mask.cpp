// ============================================================================
// 闭合曲线并集 → DX11 R8 mask (图片 UV)
// Slot::Ripple: 水面并集 − 其他线框内容(挖除; 天空线框除外 — 天空是远景,
//               水面/海洋优先级高于天空 #10112, 重叠区域归水面)
// Slot::Sky:    天空并集 − 水面线框(挖除; #10112 水面/海洋遮挡天空)
// ============================================================================
#ifdef FCC_USE_DX11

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
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace fxcurvemask {
namespace {

struct SlotState {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    int res = 0;
    bool active = false;
    bool lastEnabled = false;
    std::string lastImage;
    size_t lastCurveSig = 0;
    std::vector<uint8_t> cpu;
    // bounds 缓存: getBoundsUV 每帧 O(1) 读取, O(res²) 全量扫描仅在
    //   sync() 光栅化时做一次
    bool boundsValid = false;
    float boundsUV[4] = { 0, 0, 0, 0 };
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

/// 水面线框生成水面mask时, 排除其他线框内容:
/// - Slot::Ripple: 正相水面线框 = 正片(并集);
///   其他线框(非Water)正相曲线 = 挖除(如水面内的小船/静物, 水波不得画在其上);
///   天空线框除外 (#10112: 天空是水面远景, 水面/海洋优先级高于天空,
///   重叠区域归水面, 由 Sky 槽侧挖除, 天空线框不得"顶开"水波/海洋);
///   反相水面线框(inverted) = 挖除(结构体注释「删除mask区域(挖孔)」语义)
/// - Slot::Sky: 天空线框 = 正片; 正相水面线框 = 挖除 (#10112 水面遮挡天空)
/// - 反相的其他线框: 其挖孔语义只作用于自身属性mask(未实现), 不影响水面/天空mask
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
    if (slot == Slot::Sky) {
        // 水面正相线框挖除天空 (#10112): 重叠区域归水面/海洋,
        // 天空pass不绘制, 水波/海洋pass接管
        if (!match && !c.inverted && c.objectKind == ObjectKind::Water)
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
    s.res = 0;
}

bool ensureTex(SlotState& s, int res) {
    if (s.tex && s.res == res) return true;
    destroyTex(s);
    s.res = res;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = (UINT)res;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s.tex))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(g_dx11.device->CreateShaderResourceView(s.tex, &sd, &s.srv))) {
        destroyTex(s);
        return false;
    }
    return true;
}

void boxBlurR8(std::vector<uint8_t>& img, int res, int radius) {
    if (radius < 1 || res < 2) return;
    std::vector<uint8_t> tmp((size_t)res * (size_t)res);
    std::vector<int> pref((size_t)res + 1);

    // 横向
    for (int y = 0; y < res; y++) {
        const uint8_t* row = img.data() + (size_t)y * (size_t)res;
        pref[0] = 0;
        for (int x = 0; x < res; x++)
            pref[x + 1] = pref[x] + (int)row[x];
        uint8_t* out = tmp.data() + (size_t)y * (size_t)res;
        for (int x = 0; x < res; x++) {
            int x0 = x - radius; if (x0 < 0) x0 = 0;
            int x1 = x + radius; if (x1 >= res) x1 = res - 1;
            int sum = pref[x1 + 1] - pref[x0];
            int cnt = x1 - x0 + 1;
            out[x] = (uint8_t)((sum + cnt / 2) / cnt);
        }
    }
    // 纵向
    for (int x = 0; x < res; x++) {
        pref[0] = 0;
        for (int y = 0; y < res; y++)
            pref[y + 1] = pref[y] + (int)tmp[(size_t)y * (size_t)res + (size_t)x];
        for (int y = 0; y < res; y++) {
            int y0 = y - radius; if (y0 < 0) y0 = 0;
            int y1 = y + radius; if (y1 >= res) y1 = res - 1;
            int sum = pref[y1 + 1] - pref[y0];
            int cnt = y1 - y0 + 1;
            img[(size_t)y * (size_t)res + (size_t)x] =
                (uint8_t)((sum + cnt / 2) / cnt);
        }
    }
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

/// 纯CPU栅格化: 正片并集 − 挖除并集 → R8 (255=mask内); 末尾单次盒模糊柔边
/// 扫描线偶奇填充: 每行收集与多边形边的交点(条件与公式和 pointInPolygon
/// 严格同源, 偶奇语义逐像素等价), 排序配对成 span 后整段写入。
/// 复杂度 O(res·E+面积); 1024² 天空槽从逐像素 PIP 的数十ms 降到几ms
/// (拖动线框时每帧重栅格化, 旧算法阻塞主渲染线程致拖动卡顿)。
void rasterizePolys(std::vector<uint8_t>& cpu, int res,
                    const std::vector<PolyBB>& pos,
                    const std::vector<PolyBB>& excl, int blurR = 1) {
    cpu.assign((size_t)res * (size_t)res, 0);
    if (pos.empty()) return;

    std::vector<float> xs;
    xs.reserve(64);
    for (int y = 0; y < res; y++) {
        float v = ((float)y + 0.5f) / (float)res;
        uint8_t* row = &cpu[(size_t)y * (size_t)res];
        // 正片: 逐多边形独立偶奇 span (并集语义, 同逐像素 PIP 的"任一内")
        for (const auto& poly : pos) {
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
            // 像素x中心 u=(x+0.5)/res ∈ (a,b) ⇔ x ∈ (a·res−0.5, b·res−0.5)
            for (size_t k = 0; k + 1 < xs.size(); k += 2) {
                float a = xs[k], b = xs[k + 1];
                if (b <= a) continue;
                int x0 = std::clamp((int)std::floor(a * res - 0.5f) + 1, 0, res);
                int x1 = std::clamp((int)std::ceil(b * res - 0.5f), 0, res);
                for (int x = x0; x < x1; x++) row[x] = 255;
            }
        }
        // 挖除: 逐多边形独立偶奇 span 清零 (挖除优先, 同逐像素"落入任一即0")
        for (const auto& poly : excl) {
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
                for (int x = x0; x < x1; x++) row[x] = 0;
            }
        }
    }

    // 单次盒模糊 + 线性采样即可柔边; blur=1 保持 3 纹素窄柔边 (≈1.2%@256),
    // 避免 128+blur3 时 ~5.5% 图片宽的柔边让水波溢出水面线框 (远超 AA 像素范围)
    if (blurR > 0)
        boxBlurR8(cpu, res, blurR);
}

void rasterizeSlot(SlotState& s, const std::vector<BezierCurve>& curves, Slot slot, int res) {
    std::vector<PolyBB> pos, excl;
    collectSlotPolys(curves, slot, pos, excl);
    // #9656八轮 (风主: 线框有明显锐角mask没有 → blur0后报大锯齿):
    // Sky槽 1024²(锯齿基底1.28px) + blurR=1(3texel≈3.8px AA) — 锐角圆化仅
    // ~4px(塔尖保留) vs 旧512²+双层blur的5-20px磨圆; 对齐精度=PIP精确边界。
    // 水面/地面/障碍等槽 256²+blur1 语义不变
    rasterizePolys(s.cpu, res, pos, excl);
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

    // bounds 缓存重建 (O(res²) 扫描只在光栅化后做一次)
    s.boundsValid = false;
    {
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
        if (xMax >= 0) {
            s.boundsUV[0] = (float)xMin / (float)(res - 1);
            s.boundsUV[1] = (float)yMin / (float)(res - 1);
            s.boundsUV[2] = (float)xMax / (float)(res - 1);
            s.boundsUV[3] = (float)yMax / (float)(res - 1);
            s.boundsValid = true;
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

#endif
