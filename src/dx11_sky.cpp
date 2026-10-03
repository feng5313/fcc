// ============================================================================
// dx11_sky.cpp — 动态天空/体积云 DX11 后处理 pass 实现
//
// 帧结构 (与 ripples 同族的后处理管线):
//   1. captureScene: RT → sceneTex (合成 pass 保留非天空像素 + 边缘融合)
//   2. cloud pass (节流 maxHz): 低分辨率 raymarch → cloudRT
//   3. sky pass (每帧): 解析大气+日月+星空+云合成 → mask 内替换写回 RT
// 合成 pass 每帧执行 (廉价), 仅重的云 raymarch 节流 — 无跳帧闪烁问题。
// ============================================================================
#ifdef FCC_USE_DX11

#include "dx11_sky.h"
#include "dx11_context.h"
#include "adaptive_quality.h"
#include "fx_curve_mask.h"
#include "weather_system.h"
#include "viewer.h"
#include "log.h"
#include "platform_time.h"
#include "shader_manager.h"

#include <cmath>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <d3dcompiler.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

extern ViewerState g_viewer;

namespace dx11sky {
namespace {

// ── 图片显示矩形 (DX 像素) — 与 fxcurvemask/ripples 同一公式 ──
struct ImageXform {
    float cx = 0, cy = 0, dw = 1, dh = 1, cosR = 1, sinR = 0;
    bool ok = false;
};

ImageXform makeImageXform() {
    ImageXform m;
    if (!g_viewer.dimsLoaded || g_viewer.baseW < 1.0f || g_viewer.baseH < 1.0f)
        return m;
    float sx = (float)g_dx11.width /
               (float)(g_viewer.screenW > 0 ? g_viewer.screenW : 1);
    float sy = (float)g_dx11.height /
               (float)(g_viewer.screenH > 0 ? g_viewer.screenH : 1);
    m.cx = (g_viewer.screenW * 0.5f + g_viewer.offsetX) * sx;
    m.cy = (g_viewer.screenH * 0.5f + g_viewer.offsetY) * sy;
    m.dw = (std::max)(1.0f, g_viewer.baseW * g_viewer.scale * sx);
    m.dh = (std::max)(1.0f, g_viewer.baseH * g_viewer.scale * sy);
    float rad = g_viewer.rotation * 3.14159265f / 180.0f;
    m.cosR = cosf(rad);
    m.sinR = sinf(rad);
    m.ok = true;
    return m;
}

// ── shader 源 (shaderMgr 外部化 + 热重载) ──
const char* kVS() { return shaderMgr::getSource("hlsl/sky/vs_full.hlsl", "sky"); }
const char* kPSClouds() { return shaderMgr::getSource("hlsl/sky/ps_clouds.hlsl", "sky"); }
const char* kPSSky() { return shaderMgr::getSource("hlsl/sky/ps_sky.hlsl", "sky"); }

// ── cbuffer 布局 (与 HLSL 严格一致) ──
struct CBClouds {                 // 160B
    float imageCenter[2], imageDisp[2];          // r0
    float cosSin[2], horizonV, fovV;             // r1
    float aspect, time, cloudBase, cloudThick;   // r2
    float coverage, density, detailAmp, steps;   // r3
    float windX, windZ, lightSteps, noiseScale;  // r4
    float sunDir[3], dayF;                       // r5
    float moonDir[3], moonI;                     // r6
    float sunColor[3], turbidity;                // r7
    float moonColor[3], distFadeKm;              // r8
    float screenSize[2], frameId, farKm;         // r9
};
struct CBSky {                    // 144B
    float imageCenter[2], imageDisp[2];          // r0
    float cosSin[2], horizonV, fovV;             // r1
    float aspect, time, exposure, edgeFade;      // r2
    float sunDir[3], sunDiskSize;                // r3
    float moonDir[3], moonI;                     // r4
    float sunColor[3], turbidity;                // r5
    float moonColor[3], moonPhase;               // r6
    float starInt, fogDensity, dayF, cloudOn;    // r7
    float screenSize[2], cloudCoverage, pad;   // r8 (coverage: 风暴压暗)
};

ID3D11VertexShader* s_vs = nullptr;
ID3D11PixelShader* s_psClouds = nullptr;
ID3D11PixelShader* s_psSky = nullptr;
ID3D11Buffer* s_cbClouds = nullptr;
ID3D11Buffer* s_cbSky = nullptr;
ID3D11SamplerState* s_samp = nullptr;
ID3D11SamplerState* s_sampMask = nullptr;
ID3D11RasterizerState* s_rs = nullptr;
ID3D11DepthStencilState* s_dss = nullptr;
ID3D11BlendState* s_bs = nullptr;
int s_shaderGen = -1;

// 场景快照 (合成 pass 基底)
ID3D11Texture2D* s_sceneTex = nullptr;
ID3D11ShaderResourceView* s_sceneSrv = nullptr;
int s_sceneW = 0, s_sceneH = 0;

// 体积云 RT (低分辨率, RGBA16F: rgb=L, a=遮挡)
ID3D11Texture2D* s_cloudTex = nullptr;
ID3D11RenderTargetView* s_cloudRtv = nullptr;
ID3D11ShaderResourceView* s_cloudSrv = nullptr;
int s_cloudW = 0, s_cloudH = 0;
int s_cloudScalePct = -1;   // 建RT时的分辨率百分比 (变更重建)

bool ensureShaders() {
    if (s_vs && s_psClouds && s_psSky && s_shaderGen == (int)shaderMgr::version())
        return true;
    // 版本变化或未建: 释放重建 (失败保留旧 → 先编译后释放)
    ID3DBlob* vsBlob = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* psC = nullptr;
    ID3D11PixelShader* psS = nullptr;
    if (!dx11CompileShader(kVS(), "main", "vs_5_0", &vsBlob) || !vsBlob) return false;
    HRESULT hr = g_dx11.device->CreateVertexShader(vsBlob->GetBufferPointer(),
                                                   vsBlob->GetBufferSize(), nullptr, &vs);
    vsBlob->Release();
    if (FAILED(hr) || !vs) return false;
    auto mkPS = [&](const char* src, ID3D11PixelShader** out) {
        ID3DBlob* b = nullptr;
        if (!dx11CompileShader(src, "main", "ps_5_0", &b) || !b) return false;
        hr = g_dx11.device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(),
                                              nullptr, out);
        b->Release();
        return SUCCEEDED(hr) && *out;
    };
    if (!mkPS(kPSClouds(), &psC) || !mkPS(kPSSky(), &psS)) return false;

    // 编译全部成功 → 换装
    SAFE_RELEASE(s_vs); SAFE_RELEASE(s_psClouds); SAFE_RELEASE(s_psSky);
    s_vs = vs; s_psClouds = psC; s_psSky = psS;
    s_shaderGen = (int)shaderMgr::version();

    if (!s_cbClouds) {
        D3D11_BUFFER_DESC d = {};
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        d.ByteWidth = sizeof(CBClouds);
        g_dx11.device->CreateBuffer(&d, nullptr, &s_cbClouds);
    }
    if (!s_cbSky) {
        D3D11_BUFFER_DESC d = {};
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        d.ByteWidth = sizeof(CBSky);
        g_dx11.device->CreateBuffer(&d, nullptr, &s_cbSky);
    }
    if (!s_samp) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        g_dx11.device->CreateSamplerState(&sd, &s_samp);
    }
    if (!s_sampMask) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        g_dx11.device->CreateSamplerState(&sd, &s_sampMask);
    }
    if (!s_rs) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        g_dx11.device->CreateRasterizerState(&rd, &s_rs);
    }
    if (!s_dss) {
        D3D11_DEPTH_STENCIL_DESC dd = {};
        dd.DepthEnable = FALSE;
        g_dx11.device->CreateDepthStencilState(&dd, &s_dss);
    }
    if (!s_bs) {
        D3D11_BLEND_DESC bd = {};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&bd, &s_bs);
    }
    return true;
}

void destroyScene() {
    SAFE_RELEASE(s_sceneSrv);
    SAFE_RELEASE(s_sceneTex);
    s_sceneW = s_sceneH = 0;
}

bool ensureScene(int w, int h) {
    if (s_sceneTex && s_sceneW == w && s_sceneH == h) return true;
    destroyScene();
    s_sceneW = w;
    s_sceneH = h;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_sceneTex))) return false;
    g_dx11.device->CreateShaderResourceView(s_sceneTex, nullptr, &s_sceneSrv);
    return s_sceneSrv != nullptr;
}

bool captureScene() {
    int w = g_dx11.width, h = g_dx11.height;
    if (w < 1 || h < 1) return false;
    if (!ensureScene(w, h)) return false;
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    if (g_dx11.msaaTex) {
        if (g_dx11.msaaCount > 1)
            g_dx11.context->ResolveSubresource(s_sceneTex, 0, g_dx11.msaaTex, 0,
                                               DXGI_FORMAT_B8G8R8A8_UNORM);
        else
            g_dx11.context->CopyResource(s_sceneTex, g_dx11.msaaTex);
    } else {
        ID3D11Texture2D* backBuf = nullptr;
        g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuf);
        if (!backBuf) return false;
        g_dx11.context->CopyResource(s_sceneTex, backBuf);
        backBuf->Release();
    }
    return true;
}

void destroyCloudRT() {
    SAFE_RELEASE(s_cloudSrv);
    SAFE_RELEASE(s_cloudRtv);
    SAFE_RELEASE(s_cloudTex);
    s_cloudW = s_cloudH = 0;
    s_cloudScalePct = -1;
}

bool ensureCloudRT(int w, int h, int scalePct) {
    if (s_cloudTex && s_cloudScalePct == scalePct && s_cloudW == w && s_cloudH == h)
        return true;
    destroyCloudRT();
    s_cloudScalePct = scalePct;
    s_cloudW = (std::max)(8, w * scalePct / 100);
    s_cloudH = (std::max)(8, h * scalePct / 100);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)s_cloudW;
    td.Height = (UINT)s_cloudH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_cloudTex))) return false;
    g_dx11.device->CreateRenderTargetView(s_cloudTex, nullptr, &s_cloudRtv);
    g_dx11.device->CreateShaderResourceView(s_cloudTex, nullptr, &s_cloudSrv);
    return s_cloudRtv && s_cloudSrv;
}

// 全屏 quad 绘制 (ripples drawQuadTo 同族; 本模块自持状态对象)
void drawQuad(ID3D11RenderTargetView* rtv, int vpW, int vpH,
              ID3D11PixelShader* ps,
              ID3D11ShaderResourceView* const* srvs, int nSrv,
              ID3D11Buffer* cb, const void* cbData, size_t cbSize) {
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)vpW;
    vp.Height = (float)vpH;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    g_dx11.context->OMSetBlendState(s_bs, nullptr, 0xffffffff);
    g_dx11.context->OMSetDepthStencilState(s_dss, 0);
    g_dx11.context->RSSetState(s_rs);
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_dx11.context->VSSetShader(s_vs, nullptr, 0);
    g_dx11.context->PSSetShader(ps, nullptr, 0);
    ID3D11SamplerState* samps[2] = { s_samp, s_sampMask ? s_sampMask : s_samp };
    g_dx11.context->PSSetSamplers(0, 2, samps);
    if (cbData && cbSize > 0 && cb) {
        D3D11_MAPPED_SUBRESOURCE mapped;
        if (SUCCEEDED(g_dx11.context->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            memcpy(mapped.pData, cbData, cbSize);
            g_dx11.context->Unmap(cb, 0);
        }
    }
    if (cb) g_dx11.context->PSSetConstantBuffers(0, 1, &cb);
    ID3D11ShaderResourceView* srv[3] = { nullptr, nullptr, nullptr };
    for (int i = 0; i < nSrv && i < 3; i++) srv[i] = srvs[i];
    g_dx11.context->PSSetShaderResources(0, 3, srv);
    g_dx11.context->Draw(4, 0);
    ID3D11ShaderResourceView* nullSrv[3] = {};
    g_dx11.context->PSSetShaderResources(0, 3, nullSrv);
}

// 质量档: 云RT分辨率% / 主步数 / 向光步数
void qualityFor(int quality, int& scalePct, float& steps, float& lightSteps) {
    // 特效级别低/中 → 降一档 (aq 联动)
    int q = quality;
    if (aq::mode() == (int)aq::Mode::Low) q = 0;
    else if (aq::mode() == (int)aq::Mode::Mid) q = (std::min)(q, 1);
    switch (q) {
        case 0:  scalePct = 25; steps = 24; lightSteps = 3; break;
        case 1:  scalePct = 50; steps = 40; lightSteps = 4; break;
        case 2:  scalePct = 75; steps = 56; lightSteps = 5; break;
        default: scalePct = 100; steps = 72; lightSteps = 6; break;
    }
}

unsigned s_frameId = 0;        // 帧计数 (raymarch 起始抖动去相关)
double s_lastCloudT = -1.0;

} // namespace

int precompileShaders() {
    struct Item { const char* src; const char* target; };
    const Item items[] = {
        {kVS(), "vs_5_0"},
        {kPSClouds(), "ps_5_0"},
        {kPSSky(), "ps_5_0"},
    };
    int ok = 0;
    for (const auto& it : items) {
        ID3DBlob* blob = nullptr;
        if (dx11CompileShader(it.src, "main", it.target, &blob) && blob) {
            ++ok;
            blob->Release();
        }
    }
    return ok;
}

void warmUpForFirstFrame() {
    if (!g_dx11.device || !g_dx11.context) return;
    double t0 = platformGetTime();
    if (!ensureShaders()) return;
    if (g_dx11.width > 0 && g_dx11.height > 0) {
        ensureScene(g_dx11.width, g_dx11.height);
        int sp; float st, ls;
        qualityFor(weather::params().cloudQuality, sp, st, ls);
        ensureCloudRT(g_dx11.width, g_dx11.height, sp);
    }
    dbgPrint("[sky] warmUp: %.1fms\n", (platformGetTime() - t0) * 1000.0);
}

bool shouldRun() {
    if (aq::effectsDisabled()) return false;
    if (!weather::params().skyEnabled) return false;
    return fxcurvemask::active(fxcurvemask::Slot::Sky);
}

void frame() {
    if (!g_dx11.device || !g_dx11.context || !g_dx11.swapChain) return;
    if (!ensureShaders()) return;
    ImageXform xf = makeImageXform();
    if (!xf.ok) return;
    if (!captureScene()) return;

    const weather::Params& p = weather::params();
    const weather::State& st = weather::state();
    s_frameId++;

    // ── pass A: 体积云 raymarch (节流: 云演化慢, 30~60Hz 足够) ──
    float cloudMaxHz = 60.0f;
    {
        static float s_envHz = -1.0f;
        if (s_envHz < 0.0f) {
            s_envHz = 60.0f;
            const char* e = getenv("FCC_SKY_CLOUD_HZ");
            if (e && e[0]) s_envHz = (float)atof(e);
        }
        cloudMaxHz = s_envHz;
    }
    const bool cloudsOn = p.cloudCoverage > 0.003f && cloudMaxHz > 0.0f;
    double now = platformGetTime();
    bool runClouds = false;
    if (cloudsOn) {
        if (s_lastCloudT < 0.0 ||
            (now - s_lastCloudT) >= 1.0 / (double)cloudMaxHz) {
            s_lastCloudT = now;
            runClouds = true;
        }
    }

    if (runClouds) {
        int sp; float steps, ls;
        qualityFor(p.cloudQuality, sp, steps, ls);
        if (!ensureCloudRT(g_dx11.width, g_dx11.height, sp)) {
            // RT 建失败 → 云禁用, 合成走无云
        } else {
            CBClouds cb = {};
            // 云 RT 为低分辨率 viewport — 图像映射坐标同比例缩放
            // (pixelToImageUV 以本pass像素坐标除以 imageDisp, 必须同空间)
            float scx = (float)s_cloudW / (float)g_dx11.width;
            float scy = (float)s_cloudH / (float)g_dx11.height;
            cb.imageCenter[0] = xf.cx * scx; cb.imageCenter[1] = xf.cy * scy;
            cb.imageDisp[0] = xf.dw * scx; cb.imageDisp[1] = xf.dh * scy;
            cb.cosSin[0] = xf.cosR; cb.cosSin[1] = xf.sinR;
            cb.horizonV = st.horizonV;
            cb.fovV = 62.0f * 3.14159265f / 180.0f;
            cb.aspect = xf.dw / (std::max)(xf.dh, 1e-4f);
            cb.time = st.timeSec;
            cb.cloudBase = p.cloudAltitude;
            cb.cloudThick = p.cloudThickness;
            cb.coverage = p.cloudCoverage;
            cb.density = p.cloudDensity;
            cb.detailAmp = p.cloudDetail;
            cb.steps = steps;
            cb.windX = st.cloudWindX;
            cb.windZ = st.cloudWindZ;
            cb.lightSteps = ls;
            // 噪声尺度: 世界米 → 噪声域 (典型积云单体 ~900m)
            cb.noiseScale = 1.0f / 900.0f;
            memcpy(cb.sunDir, st.sunDir, sizeof(cb.sunDir));
            cb.dayF = st.dayF;
            memcpy(cb.moonDir, st.moonDir, sizeof(cb.moonDir));
            cb.moonI = st.moonI;
            memcpy(cb.sunColor, st.sunColor, sizeof(cb.sunColor));
            cb.turbidity = p.turbidity;
            memcpy(cb.moonColor, st.moonColor, sizeof(cb.moonColor));
            cb.distFadeKm = 26.0f;
            cb.screenSize[0] = (float)g_dx11.width;
            cb.screenSize[1] = (float)g_dx11.height;
            cb.frameId = (float)(s_frameId % 1024);
            cb.farKm = 40.0f;
            ID3D11ShaderResourceView* srvs[1] = { nullptr };
            drawQuad(s_cloudRtv, s_cloudW, s_cloudH, s_psClouds, srvs, 0,
                     s_cbClouds, &cb, sizeof(cb));
        }
    }

    // ── pass B: 天空合成 (每帧, 廉价) ──
    CBSky cb = {};
    cb.imageCenter[0] = xf.cx; cb.imageCenter[1] = xf.cy;
    cb.imageDisp[0] = xf.dw; cb.imageDisp[1] = xf.dh;
    cb.cosSin[0] = xf.cosR; cb.cosSin[1] = xf.sinR;
    cb.horizonV = st.horizonV;
    cb.fovV = 62.0f * 3.14159265f / 180.0f;
    cb.aspect = xf.dw / (std::max)(xf.dh, 1e-4f);
    cb.time = st.timeSec;
    cb.exposure = p.exposure;
    cb.edgeFade = p.edgeFade;
    memcpy(cb.sunDir, st.sunDir, sizeof(cb.sunDir));
    cb.sunDiskSize = 1.35f;
    memcpy(cb.moonDir, st.moonDir, sizeof(cb.moonDir));
    cb.moonI = st.moonI;
    memcpy(cb.sunColor, st.sunColor, sizeof(cb.sunColor));
    cb.turbidity = p.turbidity;
    memcpy(cb.moonColor, st.moonColor, sizeof(cb.moonColor));
    cb.moonPhase = p.moonPhase;
    cb.starInt = p.starIntensity;
    cb.fogDensity = p.fogDensity;
    cb.dayF = st.dayF;
    cb.cloudOn = (s_cloudSrv && p.cloudCoverage > 0.003f) ? 1.0f : 0.0f;
    cb.screenSize[0] = (float)g_dx11.width;
    cb.screenSize[1] = (float)g_dx11.height;
    cb.cloudCoverage = p.cloudCoverage;   // 风暴整幕压暗因子输入

    ID3D11ShaderResourceView* srvs[3] = { s_sceneSrv, s_cloudSrv,
                                          fxcurvemask::srv(fxcurvemask::Slot::Sky) };
    ID3D11RenderTargetView* rtv = g_dx11.msaaRtv ? g_dx11.msaaRtv : g_dx11.rtv;
    drawQuad(rtv, g_dx11.width, g_dx11.height, s_psSky, srvs, 3,
             s_cbSky, &cb, sizeof(cb));

    // 恢复主 RT 绑定 (后续 stage 依赖)
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width;
    vp.Height = (float)g_dx11.height;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
}

void shutdown() {
    destroyScene();
    destroyCloudRT();
    SAFE_RELEASE(s_vs);
    SAFE_RELEASE(s_psClouds);
    SAFE_RELEASE(s_psSky);
    SAFE_RELEASE(s_cbClouds);
    SAFE_RELEASE(s_cbSky);
    SAFE_RELEASE(s_samp);
    SAFE_RELEASE(s_sampMask);
    SAFE_RELEASE(s_rs);
    SAFE_RELEASE(s_dss);
    SAFE_RELEASE(s_bs);
    s_shaderGen = -1;
    s_frameId = 0;
    s_lastCloudT = -1.0;
}

} // namespace dx11sky

#endif
