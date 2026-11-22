// ============================================================================
// scene_layer_capture.cpp — 进入图片编辑模式时的场景效果图层捕获 (#2826)
// 设计见 scene_layer_capture.h 头注释。
// ============================================================================
#include "scene_layer_capture.h"

#include <algorithm>
#include <utility>

#include "dx11_context.h"         // g_dx11 / dx11Clear / dx11MapStagingToBgra
#include "dx11_ocean.h"           // dx11ocean::shouldRun / frame
#include "dx11_ripples.h"         // dx11ripples::shouldRun / frame / lastFrameParams
#include "dx11_sky.h"             // dx11sky::shouldRun / frame
#include "i18n.h"                 // _()
#include "image_ops.h"            // imageOpsStopFcpAudio(进编辑器停fcp音频)
#include "particle/particle_system.h"  // particles::g_particleSystem(-FS)
#include "particle/particle_ui.h"      // particles::g_particleUI / particleEmitterTypeName
#include "photo_editor/editor.h"  // editor::enterEditor / SceneLayerCapture
#include "renderer.h"             // renderImage3D_Dynamic
#include "viewer.h"               // g_viewer

namespace scenelayer {

namespace {

bool s_pending = false;
std::string s_editorPath;

// ---- staging 回读: sceneTex(16F/R10G10B10A2) → 直通RGBA8 顶行在前 ----
// (debug_server.cpp 快照同款模式: 同格式staging/CopyResource/Flush/Map/
//  dx11MapStagingToBgra格式感知换算→BGRA字节序→B/G交换)
bool readSceneTexToRgba(std::vector<uint8_t>& out, int W, int H) {
    if (!g_dx11.context || !g_dx11.sceneTex || W <= 0 || H <= 0) return false;
    D3D11_TEXTURE2D_DESC d;
    g_dx11.sceneTex->GetDesc(&d);
    static ID3D11Texture2D* sStg = nullptr;
    static int sStgW = 0, sStgH = 0;
    static DXGI_FORMAT sStgFmt = DXGI_FORMAT_UNKNOWN;
    if (!sStg || sStgW != W || sStgH != H || sStgFmt != d.Format) {
        if (sStg) { sStg->Release(); sStg = nullptr; }
        D3D11_TEXTURE2D_DESC sd = d;
        sd.Width = (UINT)W; sd.Height = (UINT)H;
        sd.MipLevels = 1; sd.ArraySize = 1;
        sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        if (FAILED(g_dx11.device->CreateTexture2D(&sd, nullptr, &sStg)) || !sStg)
            return false;
        sStgW = W; sStgH = H; sStgFmt = d.Format;
    }
    g_dx11.context->CopyResource(sStg, g_dx11.sceneTex);
    g_dx11.context->Flush();  // 确保Copy已提交(一次性阻塞Map无需轮询)
    D3D11_MAPPED_SUBRESOURCE mp;
    if (FAILED(g_dx11.context->Map(sStg, 0, D3D11_MAP_READ, 0, &mp)) || !mp.pData)
        return false;
    std::vector<uint8_t> bgra((size_t)W * H * 4);
    bool ok = dx11MapStagingToBgra(sStg, mp, bgra.data(), W, H);
    g_dx11.context->Unmap(sStg, 0);
    if (!ok) return false;
    out.resize((size_t)W * H * 4);
    for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
        out[i + 0] = bgra[i + 2];     // BGRA → RGBA
        out[i + 1] = bgra[i + 1];
        out[i + 2] = bgra[i + 0];
        out[i + 3] = bgra[i + 3];
    }
    return true;
}

// ---- 主RT快照/恢复 (同格式hold纹理, Present前还原完整场景帧避免闪烁) ----
ID3D11Texture2D* sHoldTex = nullptr;

bool snapshotScene() {
    if (!g_dx11.context || !g_dx11.sceneTex) return false;
    D3D11_TEXTURE2D_DESC d;
    g_dx11.sceneTex->GetDesc(&d);
    if (!sHoldTex) {
        if (FAILED(g_dx11.device->CreateTexture2D(&d, nullptr, &sHoldTex)) || !sHoldTex)
            return false;
    }
    g_dx11.context->CopyResource(sHoldTex, g_dx11.sceneTex);
    return true;
}

void restoreScene() {
    if (sHoldTex && g_dx11.context && g_dx11.sceneTex)
        g_dx11.context->CopyResource(g_dx11.sceneTex, sHoldTex);
}

// ---- 基图重画: 绑sceneTex RT + 清透明 + 画当前图片 (渲染循环同款路径) ----
void redrawBaseImage() {
    ID3D11RenderTargetView* rtv = g_dx11.rtv;
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {0.0f, 0.0f, (FLOAT)g_dx11.width, (FLOAT)g_dx11.height,
                         0.0f, 1.0f};
    g_dx11.context->RSSetViewports(1, &vp);
    dx11Clear(0, 0, 0, 0);
    renderImage3D_Dynamic(0, 0, g_dx11.width, g_dx11.height);
}

// ---- 差分提取: 元素帧 vs 纯基线, 变化像素=元素贡献(不透明), 其余透明 ----
// 天空/海洋/水面都是mask区域内替换式渲染 → 差分=该元素直通层(alpha二值)
void diffExtract(const char* name, const std::vector<uint8_t>& base,
                 const std::vector<uint8_t>& shot, int W, int H,
                 editor::SceneLayerCapture& cap) {
    if (base.size() != shot.size() || base.empty()) return;
    editor::SceneLayerInput layer;
    layer.name = name;
    layer.srcW = W; layer.srcH = H;
    layer.rgba.resize(base.size());
    const uint8_t* b = base.data();
    const uint8_t* s = shot.data();
    uint8_t* o = layer.rgba.data();
    bool any = false;
    for (size_t i = 0; i + 3 < base.size(); i += 4) {
        int dr = (int)s[i] - (int)b[i];
        int dg = (int)s[i + 1] - (int)b[i + 1];
        int db = (int)s[i + 2] - (int)b[i + 2];
        if (dr < 0) dr = -dr;
        if (dg < 0) dg = -dg;
        if (db < 0) db = -db;
        if (dr + dg + db > 3) {   // 低阈值保边缘过渡
            o[i] = s[i]; o[i + 1] = s[i + 1]; o[i + 2] = s[i + 2]; o[i + 3] = 255;
            any = true;
        } else {
            o[i] = o[i + 1] = o[i + 2] = o[i + 3] = 0;
        }
    }
    if (!any) return;  // 元素无可见贡献(如空mask)不建层
    cap.layers.push_back(std::move(layer));
}

// ---- 粒子发射器层: 逐发射器分离渲染回读(预乘→直通), posZ降序=远在底层 ----
// 注意 renderToPixels/renderFsToPixels 渲染粒子系统自持RT, 不污染主RT。
// 粒子RT可能被aq档降采样 → 用实际RT尺寸(避免重建), imgBox为归一化域由
// 编辑器侧按各层srcW/H换算。
void captureParticleLayers(editor::SceneLayerCapture& cap, int W, int H) {
    auto* pui = particles::g_particleUI;
    if (!pui) return;

    auto unpremulLayer = [](const std::vector<uint8_t>& px, int w, int h,
                            const char* name,
                            editor::SceneLayerCapture& cap) {
        editor::SceneLayerInput layer;
        layer.name = name;
        layer.srcW = w; layer.srcH = h;
        layer.rgba.resize(px.size());
        bool any = false;
        for (size_t i = 0; i + 3 < px.size(); i += 4) {   // 预乘→直通
            const uint8_t a = px[i + 3];
            if (a == 0) {
                layer.rgba[i] = layer.rgba[i + 1] = layer.rgba[i + 2] = layer.rgba[i + 3] = 0;
                continue;
            }
            if (a == 255) {
                layer.rgba[i] = px[i]; layer.rgba[i + 1] = px[i + 1];
                layer.rgba[i + 2] = px[i + 2]; layer.rgba[i + 3] = 255;
                any = true;
                continue;
            }
            layer.rgba[i]     = (uint8_t)std::min(255, (int)px[i] * 255 / a);
            layer.rgba[i + 1] = (uint8_t)std::min(255, (int)px[i + 1] * 255 / a);
            layer.rgba[i + 2] = (uint8_t)std::min(255, (int)px[i + 2] * 255 / a);
            layer.rgba[i + 3] = a;
            any = true;
        }
        if (any) cap.layers.push_back(std::move(layer));
    };

    // 主系统发射器
    if (particles::g_particleSystem) {
        ID3D11ShaderResourceView* srvM = nullptr;
        ID3D11ShaderResourceView* srvF = nullptr;
        int rtW = W, rtH = H;
        if (!particles::g_particleSystem->queryRenderTargetDX(&srvM, &srvF, &rtW, &rtH) ||
            rtW <= 0 || rtH <= 0) { rtW = W; rtH = H; }
        std::vector<uint8_t> px((size_t)rtW * rtH * 4);
        const int n = particles::g_particleSystem->getEmitterCount();
        std::vector<int> order;
        order.reserve((size_t)n);
        for (int i = 0; i < n; ++i) {
            if (particles::g_particleSystem->getEmitter(i).type < 0) continue;  // 墓碑槽
            order.push_back(i);
        }
        std::stable_sort(order.begin(), order.end(), [](int a, int b) {
            return particles::g_particleSystem->getEmitter(a).posZ >
                   particles::g_particleSystem->getEmitter(b).posZ;
        });
        for (int id : order) {
            const int type = particles::g_particleSystem->getEmitter(id).type;
            if (!pui->renderSingleEmitterToPixels(id, px.data(), rtW, rtH)) continue;
            unpremulLayer(px, rtW, rtH,
                          particles::particleEmitterTypeName(type).c_str(), cap);
        }
    }

    // FS全屏系统发射器(叠加层最上)
    if (particles::g_particleSystemFS) {
        ID3D11ShaderResourceView* srvM = nullptr;
        ID3D11ShaderResourceView* srvF = nullptr;
        int rtW = W, rtH = H;
        if (!particles::g_particleSystemFS->queryRenderTargetDX(&srvM, &srvF, &rtW, &rtH) ||
            rtW <= 0 || rtH <= 0) { rtW = W; rtH = H; }
        std::vector<uint8_t> px((size_t)rtW * rtH * 4);
        const int winW = (int)g_viewer.screenW, winH = (int)g_viewer.screenH;
        const int n = particles::g_particleSystemFS->getEmitterCount();
        std::vector<int> order;
        order.reserve((size_t)n);
        for (int i = 0; i < n; ++i) {
            if (particles::g_particleSystemFS->getEmitter(i).type < 0) continue;
            order.push_back(i);
        }
        std::stable_sort(order.begin(), order.end(), [](int a, int b) {
            return particles::g_particleSystemFS->getEmitter(a).posZ >
                   particles::g_particleSystemFS->getEmitter(b).posZ;
        });
        for (int id : order) {
            const int type = particles::g_particleSystemFS->getEmitter(id).type;
            if (!pui->renderFsSingleEmitterToPixels(id, px.data(), rtW, rtH, winW, winH))
                continue;
            unpremulLayer(px, rtW, rtH,
                          particles::particleEmitterTypeName(type).c_str(), cap);
        }
    }
}

}  // namespace

void requestCapture(const std::string& editorPath) {
    s_pending = true;
    s_editorPath = editorPath;
}

bool hasPendingCapture() { return s_pending; }

void runCaptureIfRequested() {
    if (!s_pending) return;
    s_pending = false;
    std::string path = std::move(s_editorPath);

    // ---- 门控: 各效果 pass 当时是否在跑 ----
    const bool hasSky = dx11sky::shouldRun();
    const bool hasOcean = dx11ocean::shouldRun();
    // 海洋开时2D水面像素渲染被抑制(setRenderSuppressed)→不建水面层
    const bool hasRipples = !hasOcean && dx11ripples::shouldRun();
    const bool hasParticles = particles::g_particleUI != nullptr;

    if (!hasSky && !hasOcean && !hasRipples && !hasParticles) {
        imageOpsStopFcpAudio();   // 进编辑模式停止fcp音频(原消费点行为)
        editor::enterEditor(path);   // 无任何效果: 保持原行为直接进编辑器
        return;
    }

    // ---- 快照主RT + fit视口(进入编辑模式的标准视口, 整图可见无旋转) ----
    const bool snapOk = snapshotScene();
    struct {
        float scale, targetScale;
        float offX, offY, tOffX, tOffY;
        bool offsetAnimating;
        int rotation;
        bool rotAnimating;
        float rotAnimTarget;
    } vb = {g_viewer.scale, g_viewer.targetScale,
            g_viewer.offsetX, g_viewer.offsetY,
            g_viewer.targetOffsetX, g_viewer.targetOffsetY,
            g_viewer.offsetAnimating,
            g_viewer.rotation, g_viewer.rotAnimating, g_viewer.rotAnimTarget};
    g_viewer.scale = 1.0f; g_viewer.targetScale = 1.0f;
    g_viewer.offsetX = 0.0f; g_viewer.offsetY = 0.0f;
    g_viewer.targetOffsetX = 0.0f; g_viewer.targetOffsetY = 0.0f;
    g_viewer.offsetAnimating = false;
    g_viewer.rotation = 0;
    g_viewer.rotAnimating = false;
    g_viewer.rotAnimTarget = 0.0f;

    editor::SceneLayerCapture cap;
    const int W = g_dx11.width, H = g_dx11.height;
    std::vector<uint8_t> basePx, shotPx;

    // ---- 基线: 纯基图(供差分) ----
    redrawBaseImage();
    const bool baseOk = readSceneTexToRgba(basePx, W, H);

    // ---- 天空层 (底) ----
    if (hasSky && baseOk) {
        redrawBaseImage();
        dx11sky::frame();
        if (readSceneTexToRgba(shotPx, W, H))
            diffExtract(_(u8"图层-天空"), basePx, shotPx, W, H, cap);
    }

    // ---- 2D水面层 ----
    if (hasRipples && baseOk) {
        dx11ripples::setRenderSuppressed(false);   // 分离渲染期强制允许水面像素
        redrawBaseImage();
        // 复用最近一帧真实参数(vfx/光照/风微波全量 — dx11_ripples::frame记录)
        const dx11ripples::Params rp = dx11ripples::lastFrameParams();
        dx11ripples::frame(0.0f, 0.0f, false, false, rp);  // 鼠标交互不注入
        if (readSceneTexToRgba(shotPx, W, H))
            diffExtract(_(u8"图层-水面"), basePx, shotPx, W, H, cap);
        dx11ripples::setRenderSuppressed(hasOcean);
    }

    // ---- 海洋层 ----
    if (hasOcean && baseOk) {
        redrawBaseImage();
        dx11ocean::frame();
        if (readSceneTexToRgba(shotPx, W, H))
            diffExtract(_(u8"图层-海洋"), basePx, shotPx, W, H, cap);
    }

    // ---- 粒子发射器层(主系统posZ降序 + FS系统最上) ----
    captureParticleLayers(cap, W, H);

    // ---- 恢复视口 + 主RT(Present完整场景帧, 无闪烁) ----
    g_viewer.scale = vb.scale; g_viewer.targetScale = vb.targetScale;
    g_viewer.offsetX = vb.offX; g_viewer.offsetY = vb.offY;
    g_viewer.targetOffsetX = vb.tOffX; g_viewer.targetOffsetY = vb.tOffY;
    g_viewer.offsetAnimating = vb.offsetAnimating;
    g_viewer.rotation = vb.rotation;
    g_viewer.rotAnimating = vb.rotAnimating;
    g_viewer.rotAnimTarget = vb.rotAnimTarget;
    if (snapOk) restoreScene();

    // ---- 图片屏幕AABB(fit视口, 归一化UV域): 屏幕层→画布映射用(各层srcW/H
    // 可能不同 — 主RT全尺寸 vs 粒子RT aq降采样, 编辑器侧按层域换算) ----
    const float psx = (float)W / (float)g_viewer.screenW;
    const float psy = (float)H / (float)g_viewer.screenH;
    const float halfW = std::max(1.0f, g_viewer.baseW * psx) * 0.5f;
    const float halfH = std::max(1.0f, g_viewer.baseH * psy) * 0.5f;
    cap.imgBox[0] = ((float)W * 0.5f - halfW) / (float)W;   // x0 (归一化)
    cap.imgBox[1] = ((float)H * 0.5f - halfH) / (float)H;   // y0
    cap.imgBox[2] = ((float)W * 0.5f + halfW) / (float)W;   // x1
    cap.imgBox[3] = ((float)H * 0.5f + halfH) / (float)H;   // y1

    editor::setPendingSceneLayers(std::move(cap));
    imageOpsStopFcpAudio();   // 进编辑模式停止fcp音频(看图模式音频不带入编辑)
    editor::enterEditor(path);
}

}  // namespace scenelayer
