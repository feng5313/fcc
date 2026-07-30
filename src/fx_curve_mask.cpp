// ============================================================================
// 闭合曲线并集 → DX11 R8 mask (图片 UV)
// ============================================================================
#ifdef FCC_USE_DX11

#include "fx_curve_mask.h"
#include "curve.h"
#include "dx11_context.h"
#include "object_kind.h"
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
    bool lastEnabled = false;
    std::string lastImage;
    size_t lastCurveSig = 0;
    std::vector<uint8_t> cpu;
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
    default: return false;
    }
}

size_t curveSignature(const std::vector<BezierCurve>& curves, Slot slot) {
    size_t h = 0xC0FFEEu ^ ((size_t)slot * 0x9e3779b9u);
    for (size_t ci = 0; ci < curves.size(); ci++) {
        if (!kindMatchesSlot(curves[ci].objectKind, slot)) continue;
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

void rasterizeSlot(SlotState& s, const std::vector<BezierCurve>& curves, Slot slot, int res) {
    s.cpu.assign((size_t)res * (size_t)res, 0);
    std::vector<std::vector<ImVec2>> polys;
    polys.reserve(8);
    for (size_t ci = 0; ci < curves.size(); ci++) {
        if (!kindMatchesSlot(curves[ci].objectKind, slot)) continue;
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

bool anyCurvesForSlot(const std::vector<BezierCurve>& curves, Slot slot) {
    for (const auto& c : curves) {
        if (kindMatchesSlot(c.objectKind, slot) && c.anchors.size() >= 3)
            return true;
    }
    return false;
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
    size_t sig = curveSignature(curves, slot) ^ (any ? 1u : 0u);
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

const uint8_t* cpuData(Slot slot) {
    const SlotState& s = slotRef(slot);
    if (!active(slot) || s.cpu.empty()) return nullptr;
    return s.cpu.data();
}

int resolution(Slot slot) {
    const SlotState& s = slotRef(slot);
    return active(slot) ? s.res : 0;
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
