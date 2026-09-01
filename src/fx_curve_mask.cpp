// ============================================================================
// 闭合曲线并集 → DX11 R8 mask (图片 UV)
// Slot::Ripple: 水面并集 − 其他线框内容(挖除) — #1717(#8125)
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
#include "selftest_runner.h" // fxMaskSelftestMain 声明 (签名一致性校验)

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
    // #1742 bounds 缓存: getBoundsUV 原 O(res²) 全量扫描被 sway 每帧 2 槽
    //   各调一次 (512²×2 ≈ 52 万迭代/帧 ≈ 0.5-1ms CPU) — 改为 sync() 光栅化
    //   时算一次缓存, 每帧 O(1) 读取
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

/// #1717(#8125) 水面线框生成水面mask时, 排除其他线框内容:
/// - Slot::Ripple: 正相水面线框 = 正片(并集);
///   其他线框(非Water)正相曲线 = 挖除(如水面内的小船/静物, 水波不得画在其上);
///   反相水面线框(inverted) = 挖除(结构体注释「删除mask区域(挖孔)」语义,
///   修复旧版反相水面反而填充mask的问题)
/// - 反相的其他线框: 其挖孔语义只作用于自身属性mask(未实现), 不影响水面mask
/// - 其余slot维持旧并集语义(需求仅针对水面mask)
PolyRole classifyCurveRole(const BezierCurve& c, Slot slot) {
    if (c.anchors.size() < 3) return PolyRole::None;
    const bool match = kindMatchesSlot(c.objectKind, slot);
    if (slot == Slot::Ripple) {
        if (c.inverted) return match ? PolyRole::Exclude : PolyRole::None;
        return match ? PolyRole::Positive : PolyRole::Exclude;
    }
    return match ? PolyRole::Positive : PolyRole::None;
}

size_t curveSignature(const std::vector<BezierCurve>& curves, Slot slot) {
    size_t h = 0xC0FFEEu ^ ((size_t)slot * 0x9e3779b9u);
    for (size_t ci = 0; ci < curves.size(); ci++) {
        // #1717(#8125): 挖除相关曲线(如水面内的其他线框)也参与签名 —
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
void rasterizePolys(std::vector<uint8_t>& cpu, int res,
                    const std::vector<PolyBB>& pos,
                    const std::vector<PolyBB>& excl) {
    cpu.assign((size_t)res * (size_t)res, 0);
    if (pos.empty()) return;

    const int blurR = 1; // 窄柔边: 水波/雨花不溢出水面线框 (blur3@128 曾致 ~5.5% 宽溢出)
    const float pad = ((float)blurR + 1.0f) / (float)res;

    for (int y = 0; y < res; y++) {
        float v = ((float)y + 0.5f) / (float)res;
        for (int x = 0; x < res; x++) {
            float u = ((float)x + 0.5f) / (float)res;
            // 正片: 任一正片多边形内
            bool inPos = false;
            for (const auto& poly : pos) {
                if (u < poly.minU - pad || u > poly.maxU + pad ||
                    v < poly.minV - pad || v > poly.maxV + pad)
                    continue;
                if (pointInPolygon(u, v, poly.pts)) {
                    inPos = true;
                    break;
                }
            }
            if (!inPos) continue;
            // #1717(#8125) 挖除: 落入任一挖除多边形(其他线框内容) → 保持0
            bool inExcl = false;
            for (const auto& poly : excl) {
                if (u < poly.minU - pad || u > poly.maxU + pad ||
                    v < poly.minV - pad || v > poly.maxV + pad)
                    continue;
                if (pointInPolygon(u, v, poly.pts)) {
                    inExcl = true;
                    break;
                }
            }
            if (!inExcl)
                cpu[(size_t)y * (size_t)res + (size_t)x] = 255;
        }
    }

    // 单次盒模糊 + 线性采样即可柔边; blur=1 保持 3 纹素窄柔边 (≈1.2%@256),
    // 避免 128+blur3 时 ~5.5% 图片宽的柔边让水波溢出水面线框 (远超 AA 像素范围)
    boxBlurR8(cpu, res, blurR);
}

void rasterizeSlot(SlotState& s, const std::vector<BezierCurve>& curves, Slot slot, int res) {
    std::vector<PolyBB> pos, excl;
    collectSlotPolys(curves, slot, pos, excl);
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
    int res = std::clamp(resolution, 64, 512);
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

    // #1742: bounds 缓存重建 (O(res²) 扫描只在光栅化后做一次)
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
    int res = std::clamp(resolution, 64, 512);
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

// #1694: 曲线签名导出 (供 sway 线条检测缓存失效判定)
size_t currentCurveSig(Slot slot) {
    const auto& curves = g_overlay.currentCurves();
    bool any = anyCurvesForSlot(curves, slot);
    return curveSignature(curves, slot) ^ (any ? 1u : 0u) ^ 0xB10Bu;
}

// r29d #1694: 栅格版本一致性 — sync() 成功路径把 lastCurveSig 更新为当前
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
// #1742: O(1) 读缓存 (扫描已移至 sync() 光栅化路径; 原全量扫描被 sway
//   每帧调用 2 次 = 52 万迭代/帧)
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

// ============================================================================
// #1717(#8125) 自测: 水面mask排除其他线框 (纯CPU, 无GPU依赖)
// 由 main_dx11.cpp --fx-mask-selftest 调用; 复用与 sync() 完全相同的
// collectSlotPolys/rasterizePolys 路径 (仅跳过 DX11 纹理上传)
// ============================================================================
int fxMaskSelftestMain(const std::string& workDir) {
    (void)workDir;
    int fails = 0;
    auto pass = [&](const char* name) {
        cliPrint("[fx-mask-selftest] PASS: %s\n", name);
    };
    auto fail = [&](const char* name, const char* why) {
        fails++;
        cliPrint("[fx-mask-selftest] FAIL: %s — %s\n", name, why);
    };

    auto rectCurve = [](float x0, float y0, float x1, float y1,
                        ObjectKind kind = ObjectKind::Cloth,
                        bool inverted = false) {
        BezierCurve c = makeRectCurve({{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}});
        c.objectKind = kind;
        c.inverted = inverted;
        return c;
    };
    // 采样像素中心值 (res=64); 选取点均距多边形边界≥5px, 盒模糊(radius=1)不影响
    auto at = [](const std::vector<uint8_t>& cpu, int res, int x, int y) {
        return cpu[(size_t)y * (size_t)res + (size_t)x];
    };
    const int res = 64;

    // ---- 1. 正片并集(回归): 两个重叠水面矩形 → 并集内全255 ----
    {
        std::vector<BezierCurve> curves;
        curves.push_back(rectCurve(0.08f, 0.10f, 0.80f, 0.70f, ObjectKind::Water));
        curves.push_back(rectCurve(0.60f, 0.50f, 0.95f, 0.90f, ObjectKind::Water));
        std::vector<PolyBB> pos, excl;
        collectSlotPolys(curves, Slot::Ripple, pos, excl);
        if (pos.size() == 2 && excl.empty())
            pass("union-collect");
        else
            fail("union-collect", "expect pos=2 excl=0");
        std::vector<uint8_t> cpu;
        rasterizePolys(cpu, res, pos, excl);
        // A独占(0.133,0.164) / B独占(0.914,0.852) / 重叠(0.711,0.586) / 外部(0.945,0.055)
        if (at(cpu, res, 8, 10) == 255 && at(cpu, res, 58, 54) == 255 &&
            at(cpu, res, 45, 37) == 255 && at(cpu, res, 60, 3) == 0)
            pass("union-raster");
        else
            fail("union-raster", "expect A/B/overlap=255 outside=0");
    }

    // ---- 2. (#8125) 挖除其他线框: 水面内的小船(Prop)区域=0 ----
    {
        std::vector<BezierCurve> curves;
        curves.push_back(rectCurve(0.08f, 0.10f, 0.80f, 0.70f, ObjectKind::Water));
        curves.push_back(rectCurve(0.30f, 0.25f, 0.55f, 0.50f, ObjectKind::Prop));
        std::vector<PolyBB> pos, excl;
        collectSlotPolys(curves, Slot::Ripple, pos, excl);
        if (pos.size() == 1 && excl.size() == 1)
            pass("boat-collect");
        else
            fail("boat-collect", "expect pos=1 excl=1");
        std::vector<uint8_t> cpu;
        rasterizePolys(cpu, res, pos, excl);
        // 船中心(0.414,0.367)=0; 水面独占(0.133,0.164)=255; 船外水内(0.711,0.586)=255;
        // 全图外部(0.945,0.945)=0
        if (at(cpu, res, 26, 23) == 0 && at(cpu, res, 8, 10) == 255 &&
            at(cpu, res, 45, 37) == 255 && at(cpu, res, 60, 60) == 0)
            pass("boat-excluded");
        else
            fail("boat-excluded", "expect boat=0 water=255 outside=0");
    }

    // ---- 3. 反相水面=挖孔(修复旧版反相反而填充): 孔内0, 孔外水面255 ----
    {
        std::vector<BezierCurve> curves;
        curves.push_back(rectCurve(0.08f, 0.10f, 0.80f, 0.70f, ObjectKind::Water));
        curves.push_back(rectCurve(0.30f, 0.25f, 0.55f, 0.50f, ObjectKind::Water, true));
        std::vector<PolyBB> pos, excl;
        collectSlotPolys(curves, Slot::Ripple, pos, excl);
        std::vector<uint8_t> cpu;
        rasterizePolys(cpu, res, pos, excl);
        if (pos.size() == 1 && excl.size() == 1 && at(cpu, res, 26, 23) == 0 &&
            at(cpu, res, 8, 10) == 255)
            pass("inverted-water-hole");
        else
            fail("inverted-water-hole", "expect hole=0 water=255");
    }

    // ---- 4. 反相其他线框不挖水面(其挖孔语义仅作用于自身属性mask) ----
    {
        std::vector<BezierCurve> curves;
        curves.push_back(rectCurve(0.08f, 0.10f, 0.80f, 0.70f, ObjectKind::Water));
        curves.push_back(rectCurve(0.30f, 0.25f, 0.55f, 0.50f, ObjectKind::Cloth, true));
        std::vector<PolyBB> pos, excl;
        collectSlotPolys(curves, Slot::Ripple, pos, excl);
        std::vector<uint8_t> cpu;
        rasterizePolys(cpu, res, pos, excl);
        if (pos.size() == 1 && excl.empty() && at(cpu, res, 26, 23) == 255)
            pass("inverted-other-ignored");
        else
            fail("inverted-other-ignored", "expect no excl, boat area=255");
    }

    // ---- 5. 其他slot语义不变(回归): Ground mask仅本类并集; 其他线框不挖除 ----
    {
        std::vector<BezierCurve> curves;
        curves.push_back(rectCurve(0.08f, 0.10f, 0.80f, 0.70f, ObjectKind::Ground));
        curves.push_back(rectCurve(0.30f, 0.25f, 0.55f, 0.50f, ObjectKind::Prop));
        std::vector<PolyBB> pos, excl;
        collectSlotPolys(curves, Slot::Ground, pos, excl);
        std::vector<uint8_t> cpu;
        rasterizePolys(cpu, res, pos, excl);
        // Prop对Ground槽为None角色: 不参与(mask无洞)也不挖除 — 与旧版一致
        if (pos.size() == 1 && excl.empty() && at(cpu, res, 26, 23) == 255)
            pass("ground-union-unchanged");
        else
            fail("ground-union-unchanged", "expect pos=1 excl=0, prop area=255");
        // Water曲线不参与Ground/Sky槽
        std::vector<BezierCurve> wOnly;
        wOnly.push_back(rectCurve(0.08f, 0.10f, 0.80f, 0.70f, ObjectKind::Water));
        std::vector<PolyBB> pos2, excl2;
        collectSlotPolys(wOnly, Slot::Ground, pos2, excl2);
        if (pos2.empty() && excl2.empty())
            pass("kind-filter-unchanged");
        else
            fail("kind-filter-unchanged", "water must not leak into Ground slot");
    }

    // ---- 6. 只有其他线框(无水面)不产出正片; anyCurvesForSlot 仍按本类判定 ----
    {
        std::vector<BezierCurve> curves;
        curves.push_back(rectCurve(0.30f, 0.25f, 0.55f, 0.50f, ObjectKind::Prop));
        std::vector<PolyBB> pos, excl;
        collectSlotPolys(curves, Slot::Ripple, pos, excl);
        std::vector<uint8_t> cpu;
        rasterizePolys(cpu, res, pos, excl);
        bool allZero = true;
        for (uint8_t v : cpu)
            if (v != 0) { allZero = false; break; }
        if (pos.empty() && allZero && !anyCurvesForSlot(curves, Slot::Ripple))
            pass("boat-alone-no-water");
        else
            fail("boat-alone-no-water", "expect all-zero + any=false");
    }

    // ---- 7. 签名失效判定: 增删/移动/反相挖除曲线必须改变水面签名 ----
    {
        auto waterOnly = [&] {
            std::vector<BezierCurve> v;
            v.push_back(rectCurve(0.08f, 0.10f, 0.80f, 0.70f, ObjectKind::Water));
            return v;
        };
        std::vector<BezierCurve> a = waterOnly();
        size_t s0 = curveSignature(a, Slot::Ripple);
        size_t s0b = curveSignature(a, Slot::Ripple);
        if (s0 == s0b) pass("sig-stable"); else fail("sig-stable", "unstable");

        std::vector<BezierCurve> b = waterOnly();
        b.push_back(rectCurve(0.30f, 0.25f, 0.55f, 0.50f, ObjectKind::Prop));
        size_t s1 = curveSignature(b, Slot::Ripple);
        if (s1 != s0) pass("sig-boat-added"); else fail("sig-boat-added", "add boat no sig change");

        std::vector<BezierCurve> c = waterOnly();
        c.push_back(rectCurve(0.35f, 0.30f, 0.60f, 0.55f, ObjectKind::Prop));
        if (curveSignature(c, Slot::Ripple) != s1)
            pass("sig-boat-moved");
        else
            fail("sig-boat-moved", "move boat no sig change");

        std::vector<BezierCurve> d = waterOnly();
        d.push_back(rectCurve(0.30f, 0.25f, 0.55f, 0.50f, ObjectKind::Water, true));
        if (curveSignature(d, Slot::Ripple) != s1 && curveSignature(d, Slot::Ripple) != s0)
            pass("sig-inverted-hole");
        else
            fail("sig-inverted-hole", "invert toggles no sig change");

        // 挖除曲线不影响其他slot签名 (Ground槽: Prop仍参与但Water反相不影响)
        std::vector<BezierCurve> g;
        g.push_back(rectCurve(0.08f, 0.10f, 0.80f, 0.70f, ObjectKind::Ground));
        size_t sg0 = curveSignature(g, Slot::Ground);
        g.push_back(rectCurve(0.30f, 0.25f, 0.55f, 0.50f, ObjectKind::Water, true));
        if (curveSignature(g, Slot::Ground) == sg0)
            pass("sig-slot-isolation");
        else
            fail("sig-slot-isolation", "inverted water must not affect Ground sig");
    }

    cliPrint("[fx-mask-selftest] %s (%d fails)\n", fails == 0 ? "ALL PASS" : "FAILED",
             fails);
    return fails;
}

} // namespace fxcurvemask

#endif
