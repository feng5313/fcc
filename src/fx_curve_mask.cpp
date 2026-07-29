// ============================================================================
// 闭合曲线并集 → DX11 R8 mask (图片 UV)
// Slot::Ripple  — 全部 ObjectKind::Water 并集 (不限 32 条)
// Slot::Particle — bit 位图 (已停用)
// ============================================================================
#ifdef FCC_USE_DX11

#include "fx_curve_mask.h"
#include "curve.h"
#include "dx11_context.h"
#include "softbody.h"
#include "viewer.h"
#include "log.h"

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
    uint32_t lastBits = 0;
    bool lastEnabled = false;
    std::string lastImage;
    size_t lastCurveSig = 0;
    std::vector<uint8_t> cpu;
};

SlotState s_slots[(int)Slot::Count];

// bits 模式: 按 bit 选曲线 (Particle); waterKind 模式: 全部 ObjectKind::Water (Ripple, 不限 32)
size_t curveSignature(const std::vector<BezierCurve>& curves, uint32_t bits,
                      bool waterKind) {
    size_t h = waterKind ? 0xC0FFEEu : ((size_t)bits * 0x9e3779b97f4a7c15ULL);
    const size_t n = waterKind ? curves.size() : (std::min)(curves.size(), (size_t)32);
    for (size_t ci = 0; ci < n; ci++) {
        if (waterKind) {
            if (curves[ci].objectKind != ObjectKind::Water) continue;
        } else if (((bits >> ci) & 1u) == 0) {
            continue;
        }
        const auto& a = curves[ci].anchors;
        h ^= a.size() + 0x9e3779b9;
        h = h * 1315423911u + (size_t)curves[ci].objectKind * 0x85ebca6bu;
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
    g_dx11.device->CreateShaderResourceView(s.tex, nullptr, &s.srv);
    return s.srv != nullptr;
}

void rasterize(SlotState& s, const std::vector<BezierCurve>& curves, uint32_t bits,
               int res, bool waterKind) {
    s.cpu.assign((size_t)res * (size_t)res, 0);
    std::vector<std::vector<ImVec2>> polys;
    polys.reserve(8);
    const size_t n = waterKind ? curves.size() : (std::min)(curves.size(), (size_t)32);
    for (size_t ci = 0; ci < n; ci++) {
        if (waterKind) {
            if (curves[ci].objectKind != ObjectKind::Water) continue;
        } else if (((bits >> ci) & 1u) == 0) {
            continue;
        }
        if (curves[ci].anchors.size() < 3) continue;
        auto dense = sampleClosedCurve(curves[ci].anchors, 16);
        if (dense.size() >= 3)
            polys.push_back(std::move(dense));
    }
    if (polys.empty()) return;

    for (int y = 0; y < res; y++) {
        float v = ((float)y + 0.5f) / (float)res;
        for (int x = 0; x < res; x++) {
            float u = ((float)x + 0.5f) / (float)res;
            bool inside = false;
            for (const auto& poly : polys) {
                if (pointInPolygon(u, v, poly)) {
                    inside = true;
                    break;
                }
            }
            if (inside)
                s.cpu[(size_t)y * (size_t)res + (size_t)x] = 255;
        }
    }
}

SlotState& slotRef(Slot slot) {
    int i = (int)slot;
    if (i < 0 || i >= (int)Slot::Count) i = 0;
    return s_slots[i];
}

} // namespace

bool sync(Slot slot, bool enabled, uint32_t curveBits, int resolution) {
    SlotState& s = slotRef(slot);
    if (!g_dx11.device || !g_dx11.context) {
        s.active = false;
        return false;
    }
    if (!enabled) {
        s.active = false;
        s.lastEnabled = false;
        return false;
    }

    const auto& curves = g_overlay.currentCurves();
    // Ripple: 按「水面」属性收录全部线框 (可 >32 条); Particle: 仍用 bit 位图
    const bool waterKind = (slot == Slot::Ripple);
    uint32_t bits = waterKind ? 0 : curveBits;

    bool any = false;
    if (waterKind) {
        for (const auto& c : curves) {
            if (c.objectKind == ObjectKind::Water && c.anchors.size() >= 3) {
                any = true;
                break;
            }
        }
    } else {
        for (size_t i = 0; i < curves.size() && i < 32; i++) {
            if (((bits >> i) & 1u) && curves[i].anchors.size() >= 3) {
                any = true;
                break;
            }
        }
    }
    int res = std::clamp(resolution, 64, 512);
    size_t sig = curveSignature(curves, bits, waterKind) ^ (any ? 1u : 0u);
    const std::string& img = g_overlay.currentImage;
    if (s.active && s.lastEnabled && s.lastBits == bits && s.lastCurveSig == sig &&
        s.lastImage == img && s.res == res && s.srv) {
        return true;
    }

    if (!ensureTex(s, res)) {
        s.active = false;
        return false;
    }
    if (any)
        rasterize(s, curves, bits, res, waterKind);
    else
        s.cpu.assign((size_t)res * (size_t)res, 0);
    D3D11_BOX box = {};
    box.right = (UINT)res;
    box.bottom = (UINT)res;
    box.back = 1;
    g_dx11.context->UpdateSubresource(s.tex, 0, &box, s.cpu.data(), (UINT)res, 0);

    s.lastBits = bits;
    s.lastEnabled = true;
    s.lastCurveSig = sig;
    s.lastImage = img;
    s.active = true;
    return true;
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

void shutdown() {
    for (int i = 0; i < (int)Slot::Count; i++) {
        destroyTex(s_slots[i]);
        s_slots[i].cpu.clear();
        s_slots[i].active = false;
        s_slots[i].lastEnabled = false;
        s_slots[i].lastBits = 0;
        s_slots[i].lastCurveSig = 0;
        s_slots[i].lastImage.clear();
    }
}

} // namespace fxcurvemask

#endif
