// ============================================================================
// dx11_ocean.cpp — 3A 海洋/湖泊水体 DX11 后处理 pass 实现
//
// 波面: Gerstner 多向倍频 (风向黄金角展开, 距离LOD) + 程序化细节法线
//       + 交互波 (dx11ripples 高度场: 鼠标划水/雨滴/声浪冲击)。
// 光照: 屏幕空间平面反射 (绕地平线镜像采样已渲染天空+景物)
//       + 折射 (原图水底 + 水深吸收) + Schlick Fresnel + GGX 日/月耀斑
//       + 浪尖/岸边/雨滴泡沫 + 大气透视。
// ============================================================================

#include "dx11_ocean.h"
#include "fov_util.h"   // (#3307) fovH 公共 util
#include "dx11_context.h"
#include "dyn_mode.h"        // (#3443) 动态模式门控(静态/节能水流平流冻结)
#include "dx11_ocean_fft.h"   // #2100 FFT 波场 (GodotOceanWaves 移植)
#include "dx11_ocean_grid.h"  // #2180 3D 网格几何 pass (风主钦定方案B)
#include "dx11_worley.h"   // #9656二轮: 泡沫worley图集
#include "adaptive_quality.h"
#include "scene_snapshot.h"   // (#2563) 共享场景快照 — 替代私有 s_sceneTex
#include "dx11_ripples.h"
#include "dx11_sky.h"   // #2100 morphPhase (云影演化同步)
#include "fx_curve_mask.h"
#include "weather_system.h"
#include "viewer.h"
#include "viewer_access.h"   // (#3443) vacc::lastMouseX — 静帧缓存指纹(经分域访问器)
#include "log.h"
#include "platform_time.h"
#include "shader_manager.h"
#include "softbody_render.h"   // getDeformFieldForPostFX (#2191 布料跟随)
#include "main_dispatch.h"   // fcc::mainThreadPost (后台编译完成主线程换装)
#include "gpu_profiler.h"    // #2281 细分计时 (occap/ocfft/ocps)
#include "shader_build_boilerplate.h"   // #3112 五件套样板

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <fstream>
#include <vector>
#include <d3dcompiler.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

extern ViewerState g_viewer;

namespace dx11ocean {
namespace {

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

const char* kVS() { return shaderMgr::getSource("hlsl/sky/vs_full.hlsl", "ocean"); }
const char* kPSOcean() { return shaderMgr::getSource("hlsl/ocean/ps_ocean.hlsl", "ocean"); }
const char* kPSOceanSurface() { return shaderMgr::getSource("hlsl/ocean/ps_ocean_surface.hlsl", "ocean"); }
const char* kPSOceanUp() { return shaderMgr::getSource("hlsl/ocean/ps_ocean_up.hlsl", "ocean"); }

// ── cbuffer 布局 (与 ps_ocean.hlsl 严格一致, 27×float4=432B) ──
struct CBOcean {
    float imageCenter[2], imageDisp[2];                  // r0
    float cosSin[2], horizonV, fovV;                     // r1
    float aspect, time, camHeight, exposure;             // r2
    float windXZ[2], waveHeight, waveLength;             // r3
    float choppy, waveDetail, waveSpeed, reflStr;        // r4
    float refrStr, clarity, foamAmt, sunGlitter;         // r5
    float shallowCol[3], deepMixBias;                    // r6
    float deepCol[3], shoreSlope;                       // r7 (岸边坡度 tan)
    float sunDir[3], dayF;                               // r8
    float moonDir[3], moonI;                             // r9
    float sunColor[3], turbidity;                        // r10
    float moonColor[3], edgeFade;                        // r11
    float screenSize[2], rippleRes, rippleStr;           // r12
    float rippleOn, fogDensity, waveLayers, cloudCover;   // r13
    float flash, obstacleOn, histOn, partFlip;           // r14 (#9632/#9634/#9642-5/#9657)
    float partOrig[2], partSize[2];                      // r15 (#9657 overlay绘制矩形, 窗口像素)
    float casc0[4];                                      // r16 (#2100 FFT: uvScale.xy, dispScale, normScale)
    float casc1[4];                                      // r17 (级联1)
    float fftOn, rainIntensity, skyOn, wireOn;          // r18
    float cloudShadow, cloudBase, cloudThick, cloudEvolve; // r19 (云影: 对齐 dx11_sky 云CB同名参数)
    float windVX, windVZ, cloudDens, morphPhase;      // r20 (云风m/s·10 世界xz + 云密度 + 演化相位)
    float oceanHorizon, ohPad[3];                     // r21 (#10112 水面线框bbox顶边=海洋几何地平线;
                                                      // y=#2564 hdrOut: 1=主RT线性光)
    float camGridX, camGridZ, gridOn, gridRadius;     // r22 (#2180 网格pass: 虚拟眼正下方世界xz / grid开关 / 覆盖半径m)
    float deformOn, deformDiv, ohPad2[2];             // r23 (#2191 布料变形场跟随)
    float flowVX, flowVZ;                     // r24.xy #2209 流速向量(m/s 世界xz)
    float rippleAdvU, rippleAdvV;             // r24.zw #10288 涟漪HF累计平流偏移
                                              // (HF UV; 消费端 -offset 采样=零扩散)
    float horizGain[2], hgPad[2];             // r25 #2218 v5: x=级联0水平位移增益
                                              // (作用于物理场, choppy滑条), y=级联1
                                              // (×0.35 #2215细节比例)
    float sunDiskDeg, moonDiskDeg, pad26[2];  // r26 #3028: 太阳/月亮视直径(度) —
                                              // 耀斑瓣宽与天体盘角尺寸卷积
};
static_assert(sizeof(CBOcean) == kCBOceanBytes,
              "CBOcean size must match dx11ocean::kCBOceanBytes (r0~r26)");

// #2218 r23.zw 水流平流累计偏移 (CPU 每帧积分; frame() 更新,
// grid_export 诊断链同源消费 — 匿名 ns 内部链接, 访问器见 ns 外)
static float s_flowOffX = 0.0f, s_flowOffZ = 0.0f;

// ── #2218 逐帧突发采集: 连续 N 渲染帧快照 CB+位移mips (真实GPU字节) ──
struct BurstRec {
    double tWall = 0;
    float fftTime = 0;
    float cb[108] = {};
    std::vector<float> mips;   // [cascade][mip][y][x][RGBA] float
};
static std::mutex s_burstMu;
struct BurstReq { bool pending = false; int frames = 0; int firstMip = 2;
                  std::string dir; };
static BurstReq s_burstReq;
static bool s_burstRun = false;      // 主线程采集进行中
static int s_burstCap = 0, s_burstTarget = 0, s_burstM0 = 2;
static std::string s_burstDir, s_burstErr;
static std::vector<BurstRec> s_burstRecs;
static float s_cbSnap[108] = {};     // 每帧 CB 快照 (cbSnapshot 访问器)

// #2218 burst 落盘: bNNN_cb.f32(432B) + bNNN_mips.f32 + burst.json (布局/参数)
static void burstWriteFiles() {
    if (s_burstDir.empty()) return;
    CreateDirectoryA(s_burstDir.c_str(), nullptr);
    char path[1024];
    std::string js = "[";
    for (size_t i = 0; i < s_burstRecs.size(); ++i) {
        const BurstRec& r = s_burstRecs[i];
        snprintf(path, sizeof(path), "%s\\b%03d_cb.f32",
                 s_burstDir.c_str(), (int)i);
        {
            std::ofstream f(path, std::ios::binary);
            if (!f) { s_burstErr = "cb write fail"; return; }
            f.write((const char*)r.cb, sizeof(r.cb));
        }
        snprintf(path, sizeof(path), "%s\\b%03d_mips.f32",
                 s_burstDir.c_str(), (int)i);
        {
            std::ofstream f(path, std::ios::binary);
            if (!f) { s_burstErr = "mips write fail"; return; }
            f.write((const char*)r.mips.data(),
                    (std::streamsize)(r.mips.size() * sizeof(float)));
        }
        char row[160];
        snprintf(row, sizeof(row),
                 "%s{\"i\":%d,\"tWall\":%.6f,\"fftTime\":%.6f}",
                 i ? "," : "", (int)i, r.tWall, r.fftTime);
        js += row;
    }
    js += "]";
    dx11oceanfft::CascadeDebug c0, c1;
    dx11oceanfft::cascadeDebug(0, c0);
    dx11oceanfft::cascadeDebug(1, c1);
    dx11oceangrid::MeshInfo mi = dx11oceangrid::meshInfo();
    char hdr[1536];
    snprintf(hdr, sizeof(hdr),
        "{\"frames\":%d,\"firstMip\":%d,\"mapSize\":%d,"
        "\"mipLayout\":\"cascade-major, mip firstMip..9, then y,x,RGBA; "
        "per-mip size=(512>>m) squared\","
        "\"cascade0\":{\"tile\":%.4f,\"dispScale\":%.4f,\"normScale\":%.4f},"
        "\"cascade1\":{\"tile\":%.4f,\"dispScale\":%.4f,\"normScale\":%.4f},"
        "\"mesh\":{\"cell\":[%.4f,%.4f,%.4f],\"half\":[%.1f,%.1f,%.1f],"
        "\"meshMul\":%.3f},"
        "\"framesData\":",
        (int)s_burstRecs.size(), s_burstM0, 512 >> s_burstM0,
        c0.tile, c0.dispScale, c0.normScale,
        c1.tile, c1.dispScale, c1.normScale,
        mi.cell[0], mi.cell[1], mi.cell[2],
        mi.half[0], mi.half[1], mi.half[2], mi.meshMul);
    snprintf(path, sizeof(path), "%s\\burst.json", s_burstDir.c_str());
    std::ofstream f(path, std::ios::binary);
    if (f) f << hdr << js << "}";
}

ID3D11VertexShader* s_vs = nullptr;
ID3D11PixelShader* s_ps = nullptr;
// #10284 波面信息图 (RGBA16F 512² 图片UV域; 粒子物理消费)
ID3D11PixelShader* s_psSurface = nullptr;
ID3D11Texture2D* s_surfTex = nullptr;
ID3D11RenderTargetView* s_surfRtv = nullptr;
ID3D11ShaderResourceView* s_surfSrv = nullptr;
constexpr int kSurfMapRes = 512;
static bool s_surfWanted = false;   // #2795 粒子浮力空载门控 (main 每帧注入)
ID3D11Buffer* s_cb = nullptr;
float s_oceanHorizonCur = -1.0f;   // #10287 本帧海洋几何地平线 (浮叶锚定)
float s_oceanAspectCur = 1.0f;     // (保留变量: oceanHorizon 同帧语义导出备用)
ID3D11SamplerState* s_samp = nullptr;
ID3D11SamplerState* s_sampMask = nullptr;
ID3D11RasterizerState* s_rs = nullptr;
ID3D11RasterizerState* s_rsScissor = nullptr;   // #2281 P6: 水域bbox scissor
ID3D11DepthStencilState* s_dss = nullptr;
ID3D11BlendState* s_bs = nullptr;
int s_shaderGen = -1;

// #2281 I4: 中档1/4分辨率海洋 (风主#10737 长宽各半=面积1/4) —
// 海洋pass(全屏+网格)渲染到低RT, ps_ocean_up 上采样回主RT
ID3D11PixelShader* s_psUp = nullptr;
ID3D11Texture2D* s_lowTex = nullptr;
ID3D11RenderTargetView* s_lowRtv = nullptr;
ID3D11ShaderResourceView* s_lowSrv = nullptr;
int s_lowW = 0, s_lowH = 0;

// #2795 水线 LUT (R32F W×1): 每帧预计算每列水线 y — OceanBSDFCore SSR 段
// 原每像素 8 次 mask 二分 → 1 次查表。LUT pass 本身 W×8 采样成本可忽略。
ID3D11PixelShader* s_psWaterLut = nullptr;
ID3D11Texture2D* s_waterLutTex = nullptr;
ID3D11RenderTargetView* s_waterLutRtv = nullptr;
ID3D11ShaderResourceView* s_waterLutSrv = nullptr;
constexpr int kWaterLutW = 1024;

// #2795 云影 LUT (R16F 256², 域=海面采样域 [-1600,1600]²): lightCloudShadow
// 是 xz 慢变函数 — 原海面每像素 oceanCloudDensity (7×skFbm2+trail 采样)
// → 1 次查表。笔迹交互活跃期每帧重烘 (带体云影即时), 否则低频节流
// (morph 演化慢)。
ID3D11PixelShader* s_psCloudShadLut = nullptr;
ID3D11Texture2D* s_cloudShadTex = nullptr;
ID3D11RenderTargetView* s_cloudShadRtv = nullptr;
ID3D11ShaderResourceView* s_cloudShadSrv = nullptr;
constexpr int kCloudShadRes = 256;

// #2795 天空辐射 LUT (RGBA16F 257×129): 海面反射 skSkyRadiance 每像素解析
// 链 (瑞利+米氏+月夜 ~300 ALU ×2 调用) + skHorizonColor (视线无关的每帧
// 常量) → 1 次查表。行 0..127 = pitch域[-1,π/2]×yaw域[-π,π] (256列 + 重复
// 首列防 CLAMP 缝), 行 128 = 地平线色复制; A=1 有效 (null/未建=全0回退解析)。
// 重建成本 ~0.001ms/帧 (32K texel × 同式) — 每帧重建零陈旧 (太阳/月亮连续动)。
ID3D11PixelShader* s_psRadLut = nullptr;
ID3D11Texture2D* s_radLutTex = nullptr;
ID3D11RenderTargetView* s_radLutRtv = nullptr;
ID3D11ShaderResourceView* s_radLutSrv = nullptr;
constexpr int kRadLutW = 257;
constexpr int kRadLutH = 129;

bool ensureLowRT() {
    // #10737 风主令: 中档海洋长宽各半=面积1/4 (4K=1080p)。
    // (#2354 曾为 xin Intel UHD620@4K 砍到每轴1/4(540p), 8×上采样画质糊烂
    // 且帧率基本无收益(瓶颈不在着色像素量) — #2417 风主令恢复每轴1/2。
    // #2406: 档位倍率只准改这里 — CB像素量/scissor换算一律按实际尺寸比值
    // (lowRTScale)派生, 任意倍率自洽。
    int w = (std::max)(1, (g_dx11.width + 1) / 2);
    int h = (std::max)(1, (g_dx11.height + 1) / 2);
    if (s_lowTex && s_lowW == w && s_lowH == h) return true;
    // (#2564) 格式跟主 RT (sceneTex): HDR 线性光可 >1 — 8bit 低RT 会截断
    // 高光并引入量化; LDR 恒 B8G8R8A8 (与旧行为一致)
    DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (g_dx11.sceneTex) {
        D3D11_TEXTURE2D_DESC sd = {};
        g_dx11.sceneTex->GetDesc(&sd);
        fmt = sd.Format;
    }
    SAFE_RELEASE(s_lowSrv);
    SAFE_RELEASE(s_lowRtv);
    SAFE_RELEASE(s_lowTex);
    s_lowW = w;
    s_lowH = h;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;   // 与主RT同格式(上采样纯透传)
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_lowTex)))
        return false;
    g_dx11.device->CreateRenderTargetView(s_lowTex, nullptr, &s_lowRtv);
    g_dx11.device->CreateShaderResourceView(s_lowTex, nullptr, &s_lowSrv);
    return s_lowRtv != nullptr && s_lowSrv != nullptr;
}

// #2406: 低RT像素↔主RT像素比例 — CB像素量/scissor 的唯一换算源 (每轴独立;
// ps_ocean_up 按归一化UV采样, CB像素量必须与本RT尺寸自洽)
void lowRTScale(float& sx, float& sy) {
    sx = (g_dx11.width > 0 && s_lowW > 0) ? (float)s_lowW / (float)g_dx11.width
                                          : 1.0f;
    sy = (g_dx11.height > 0 && s_lowH > 0) ? (float)s_lowH / (float)g_dx11.height
                                           : 1.0f;
}

// (#2563) 场景快照私有 s_sceneTex 族已删 — 共享 scenesnap 服务承载
// (captureScene 壳保留, 内部 srv(); 协议见 scene_snapshot.h)

// SSR 历史帧 (#9642-5): 上一帧最终画面 (含全部动态特效), Present 前更新
ID3D11Texture2D* s_histTex = nullptr;
ID3D11ShaderResourceView* s_histSrv = nullptr;

// 粒子overlay (#9657 折射底部水下粒子) — 主循环每帧注入, 不持有引用
ID3D11ShaderResourceView* s_partSrv = nullptr;
bool s_partFlip = false;
int s_partOX = 0, s_partOY = 0, s_partOW = 0, s_partOH = 0;
int s_histW = 0, s_histH = 0;

// (#2281 I6 风主令#10743) 低/中档禁 SSR: 历史帧复制(4K 全屏
// CopyResource)停更+反射退化 scene 近似采样(ps_ocean 既有 histOn=0
// 回退路径, 视觉=静态图反射而非动态世界反射)。高/自动保留完整 SSR。
// (#2316) effectiveMode: 自动降级到 Mid/Low 等效档时同样禁 SSR。
static bool ssrEnabled() {
    int m = aq::effectiveMode();
    return m == (int)aq::Mode::High;
}

bool ensureShaders() {
    // #10138 热重载查询化: 主线程永不做 D3DCompile(冷编译实测可达5s=UI卡死
    // 根因; 报错时每帧重试失败编译更糟)。有可用shader→直接渲染(后台重建
    // 期间旧版继续出图); 无→派发后台首编, 完成前跳过海洋pass。
    if (s_vs && s_ps) return true;
    kickBgCompile();
    return false;
}

bool captureScene() {
    int w = g_dx11.width, h = g_dx11.height;
    if (w < 1 || h < 1) return false;
    if (!g_dx11.device || !g_dx11.context) return false;
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    // (#2563) 共享场景快照: SYNCED 时零拷贝复用 (前序 pass 已按区域同步),
    // STALE 时全屏重建 — 内容等价原私有 s_sceneTex 全屏拷贝
    return scenesnap::srv() != nullptr;
}

void drawQuad(ID3D11RenderTargetView* rtv, int vpW, int vpH,
              ID3D11PixelShader* ps,
              ID3D11ShaderResourceView* const* srvs, int nSrv,
              const void* cbData, size_t cbSize,
              int scX = -1, int scY = -1, int scW = -1, int scH = -1) {
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)vpW;
    vp.Height = (float)vpH;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    g_dx11.context->OMSetBlendState(s_bs, nullptr, 0xffffffff);
    g_dx11.context->OMSetDepthStencilState(s_dss, 0);
    // #2281 P6: 传 scW>0 时启用水域bbox scissor (全屏quad只在mask bbox内
    // 着色 — psUp 4K 全屏quad主要成本在 mask 外的丢弃像素)
    if (scW > 0 && scH > 0 && s_rsScissor) {
        D3D11_RECT rc = {scX, scY, scX + scW, scY + scH};
        g_dx11.context->RSSetScissorRects(1, &rc);
        g_dx11.context->RSSetState(s_rsScissor);
    } else {
        g_dx11.context->RSSetState(s_rs);
    }
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_dx11.context->VSSetShader(s_vs, nullptr, 0);
    g_dx11.context->PSSetShader(ps, nullptr, 0);
    ID3D11SamplerState* samps[2] = { s_samp, s_sampMask ? s_sampMask : s_samp };
    g_dx11.context->PSSetSamplers(0, 2, samps);
    if (cbData && cbSize > 0) {
        D3D11_MAPPED_SUBRESOURCE mapped;
        if (SUCCEEDED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            memcpy(mapped.pData, cbData, cbSize);
            g_dx11.context->Unmap(s_cb, 0);
        }
    }
    g_dx11.context->PSSetConstantBuffers(0, 1, &s_cb);
    // t6~t10 进入时保存 — #9656十六轮驱动崩溃修复: pass 末尾清 SRV 若清到
    // 主管线依赖的残留绑定 → 黑屏/驱动异常 (t6 worley + t7/t8 FFT 位移/法线)
    ID3D11ShaderResourceView* sv610[5] = {};
    g_dx11.context->PSGetShaderResources(6, 5, sv610);
    ID3D11ShaderResourceView* srv[18] = {};   // #2795 t12=低RT上采样源; t13=#2663
                                              // 云轨迹场; t14=#2730 笔迹半径场;
                                              // t15/t16/t17=#2795 水线/云影/天空辐射LUT
    for (int i = 0; i < nSrv && i < 18; i++) srv[i] = srvs[i];
    g_dx11.context->PSSetShaderResources(0, 18, srv);
    g_dx11.context->Draw(4, 0);
    ID3D11ShaderResourceView* nullSrv[18] = {};
    g_dx11.context->PSSetShaderResources(0, 18, nullSrv);
    g_dx11.context->PSSetShaderResources(6, 5, sv610);     // 恢复主管线绑定
    for (int i = 0; i < 5; i++) if (sv610[i]) sv610[i]->Release();
}

} // namespace
void flowOffset(float& x, float& z) {   // #2218 r23.zw 积分偏移 (诊断同源)
    x = s_flowOffX;
    z = s_flowOffZ;
}

void startBurst(int frames, int firstMip, const char* dir) {   // #2218
    std::lock_guard<std::mutex> lk(s_burstMu);
    s_burstReq.pending = true;
    s_burstReq.frames = frames < 1 ? 1 : (frames > 600 ? 600 : frames);
    s_burstReq.firstMip = firstMip < 0 ? 0 : (firstMip > 9 ? 9 : firstMip);
    s_burstReq.dir = dir ? dir : "";
}

BurstStatus burstStatus() {   // #2218
    std::lock_guard<std::mutex> lk(s_burstMu);
    BurstStatus st;
    st.running = s_burstRun;
    st.captured = s_burstCap;
    st.target = s_burstTarget;
    st.dir = s_burstDir;
    st.error = s_burstErr;
    return st;
}

void cbSnapshot(float out[108]) {   // #2218 最近一帧 CB 真实字节 (r0~r26)
    memcpy(out, s_cbSnap, sizeof(s_cbSnap));
}

// ---- 资源热重载: 后台编译 + 主线程换装 (#10138) ----
static fcc::shaderbg::Gate s_bgGate;   // #3112 五件套样板闸
static int s_bgTriedGen = -1;   // 已派发过的版本(失败后不再每帧重派, 等版本前进)

bool tryBeginBgCompile() { return s_bgGate.tryBegin(); }
void endBgCompile() { s_bgGate.end(); }

void ShaderBuild::release() {
    if (vs) vs->Release();
    if (ps) ps->Release();
    if (psSurface) psSurface->Release();
    if (psUp) psUp->Release();
    if (psWaterLut) psWaterLut->Release();       // #2795 修: LUT blob 曾漏释放
    if (psCloudShadLut) psCloudShadLut->Release();
    if (psRadLut) psRadLut->Release();
    *this = ShaderBuild{};
}

// 任意线程: 纯 D3DCompile 产 blob (#2180 崩溃根修推广 — bg 零设备调用:
// 设备 Create* 与主线程 Present 并发在 NVIDIA 驱动有崩溃路径);
// 源码经 getSourceCopy 锁内拷贝(并发热重载无指针悬挂)。失败保留旧shader。
// (#2349) 4条并行编译(原逐条串行)。
bool compileShadersBg(ShaderBuild& b) {
    std::string vsSrc, psSrc, surfSrc, upSrc;
    if (!shaderMgr::getSourceCopy("hlsl/sky/vs_full.hlsl", "ocean", vsSrc) ||
        !shaderMgr::getSourceCopy("hlsl/ocean/ps_ocean.hlsl", "ocean", psSrc)) {
        dbgPrint("[ocean] 热重载bg: shader 源文件缺失\n");
        return false;
    }
    // 可选族: 源缺失/编译失败留空各自回退(浮叶贴波面停用/中档退全分辨率)
    const bool hasSurf = shaderMgr::getSourceCopy(
        "hlsl/ocean/ps_ocean_surface.hlsl", "ocean", surfSrc);
    if (!hasSurf)
        dbgPrint("[ocean] 波面信息图 PS 源缺失 (浮叶贴波面停用)\n");
    const bool hasUp = shaderMgr::getSourceCopy("hlsl/ocean/ps_ocean_up.hlsl",
                                                 "ocean", upSrc);
    if (!hasUp)
        dbgPrint("[ocean] 上采样 PS 源缺失 (中档退全分辨率)\n");
    // #2795 水线 LUT PS (可选: 失败回退逐像素二分)
    std::string wlSrc;
    const bool hasWl = shaderMgr::getSourceCopy(
        "hlsl/ocean/ps_waterline_lut.hlsl", "ocean", wlSrc);
    // #2795 云影 LUT PS (可选: 失败回退实时计算)
    std::string csSrc;
    const bool hasCs = shaderMgr::getSourceCopy(
        "hlsl/ocean/ps_cloud_shadow_lut.hlsl", "ocean", csSrc);
    // #2795 天空辐射 LUT PS (可选: 失败回退解析链)
    std::string rlSrc;
    const bool hasRl = shaderMgr::getSourceCopy(
        "hlsl/ocean/ps_sky_rad_lut.hlsl", "ocean", rlSrc);
    std::vector<Dx11ShTask> tasks;
    std::vector<ID3DBlob**> dst;
    std::vector<const char*> names;
    tasks.reserve(5); dst.reserve(5); names.reserve(5);
    auto add = [&](const char* src, ID3DBlob** out, const char* name) {
        Dx11ShTask t;
        t.src = src; t.entry = "main";
        t.target = (out == &b.vs) ? "vs_5_0" : "ps_5_0"; t.flags = 0;
        dst.push_back(out); names.push_back(name);
        tasks.push_back(std::move(t));
    };
    add(vsSrc.c_str(), &b.vs, "vs_full");
    add(psSrc.c_str(), &b.ps, "ps_ocean");
    if (hasSurf) add(surfSrc.c_str(), &b.psSurface, "ps_ocean_surface");
    if (hasUp) add(upSrc.c_str(), &b.psUp, "ps_ocean_up");
    if (hasWl) add(wlSrc.c_str(), &b.psWaterLut, "ps_waterline_lut");
    if (hasCs) add(csSrc.c_str(), &b.psCloudShadLut, "ps_cloud_shadow_lut");
    if (hasRl) add(rlSrc.c_str(), &b.psRadLut, "ps_sky_rad_lut");
    std::vector<ID3DBlob*> blobs;
    dx11CompileShadersParallel(tasks, blobs);
    if (!blobs[0] || !blobs[1]) {
        dbgPrint("[ocean] 热重载bg: 主 shader 编译失败, 保留旧shader\n");
        for (auto* p : blobs) if (p) p->Release();
        return false;
    }
    b.release();
    for (size_t i = 0; i < tasks.size(); i++) {
        if (blobs[i])
            *dst[i] = blobs[i];
        else
            dbgPrint("[ocean] %s bg 编译失败 (可选族回退)\n", names[i]);
    }
    // #2180 网格 pass shader 同链编译 (blob 模式; grid 模块自持;
    // 失败不阻 ocean 主换装 — 网格懒回退全屏)
    if (!dx11oceangrid::compileGridBg())
        dbgPrint("[ocean] grid shader bg 编译失败 (网格pass停用)\n");
    return true;
}

// 主线程: blob → 设备对象 + 换装(全成功才替换旧对象+建CB/sampler;
// 失败/不完整自清保留旧)
void adoptShaders(ShaderBuild& b) {
    if (!g_dx11.device || !b.vs || !b.ps) {
        dbgPrint("[ocean] 热重载: 换装产物不完整, 保留旧shader\n");
        b.release();
        return;
    }
    ID3D11VertexShader* vs = nullptr;
    if (FAILED(g_dx11.device->CreateVertexShader(b.vs->GetBufferPointer(),
                                                 b.vs->GetBufferSize(),
                                                 nullptr, &vs)) || !vs) {
        b.release();
        dbgPrint("[ocean] 主线程 VS Create 失败, 保留旧shader\n");
        return;
    }
    ID3D11PixelShader* ps = nullptr;
    if (FAILED(g_dx11.device->CreatePixelShader(b.ps->GetBufferPointer(),
                                                b.ps->GetBufferSize(),
                                                nullptr, &ps)) || !ps) {
        vs->Release();
        b.release();
        dbgPrint("[ocean] 主线程 PS Create 失败, 保留旧shader\n");
        return;
    }
    SAFE_RELEASE(s_vs); SAFE_RELEASE(s_ps);
    s_vs = vs; s_ps = ps;
    // #10284 波面信息图 PS (可选链: 失败保留旧/无)
    if (b.psSurface) {
        ID3D11PixelShader* psS = nullptr;
        if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                b.psSurface->GetBufferPointer(), b.psSurface->GetBufferSize(),
                nullptr, &psS)) && psS) {
            SAFE_RELEASE(s_psSurface);
            s_psSurface = psS;
        }
    }
    // #2281 I4 上采样 PS (可选链: 失败保留旧/无 → 中档退全分辨率)
    if (b.psUp) {
        ID3D11PixelShader* psU = nullptr;
        if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                b.psUp->GetBufferPointer(), b.psUp->GetBufferSize(),
                nullptr, &psU)) && psU) {
            SAFE_RELEASE(s_psUp);
            s_psUp = psU;
        }
    }
    // #2795 水线 LUT PS + RT (可选链: 失败回退逐像素二分)
    if (b.psWaterLut) {
        ID3D11PixelShader* psW = nullptr;
        if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                b.psWaterLut->GetBufferPointer(), b.psWaterLut->GetBufferSize(),
                nullptr, &psW)) && psW) {
            SAFE_RELEASE(s_psWaterLut);
            s_psWaterLut = psW;
        }
    }
    if (s_psWaterLut && !s_waterLutTex) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = kWaterLutW;
        td.Height = 1;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, nullptr,
                                                     &s_waterLutTex)) &&
            s_waterLutTex) {
            g_dx11.device->CreateRenderTargetView(s_waterLutTex, nullptr,
                                                  &s_waterLutRtv);
            g_dx11.device->CreateShaderResourceView(s_waterLutTex, nullptr,
                                                    &s_waterLutSrv);
            // 创建即清零: LUT 值 0 = shader 端视为未就绪回退二分, 首帧安全
            if (s_waterLutRtv) {
                const float z[4] = {0.f, 0.f, 0.f, 0.f};
                g_dx11.context->ClearRenderTargetView(s_waterLutRtv, z);
            }
        }
    }
    // #2795 云影 LUT PS + RT (可选链: 失败回退实时 oceanCloudDensity)
    if (b.psCloudShadLut) {
        ID3D11PixelShader* psC = nullptr;
        if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                b.psCloudShadLut->GetBufferPointer(),
                b.psCloudShadLut->GetBufferSize(), nullptr, &psC)) && psC) {
            SAFE_RELEASE(s_psCloudShadLut);
            s_psCloudShadLut = psC;
        }
    }
    if (s_psCloudShadLut && !s_cloudShadTex) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = td.Height = kCloudShadRes;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, nullptr,
                                                      &s_cloudShadTex)) &&
            s_cloudShadTex) {
            g_dx11.device->CreateRenderTargetView(s_cloudShadTex, nullptr,
                                                   &s_cloudShadRtv);
            g_dx11.device->CreateShaderResourceView(s_cloudShadTex, nullptr,
                                                     &s_cloudShadSrv);
            // 创建即清零: 0 = shader 端视为未就绪回退实时路径, 首帧安全
            if (s_cloudShadRtv) {
                const float z[4] = {0.f, 0.f, 0.f, 0.f};
                g_dx11.context->ClearRenderTargetView(s_cloudShadRtv, z);
            }
        }
    }
    // #2795 天空辐射 LUT PS + RT (可选链: 失败回退解析链)
    if (b.psRadLut) {
        ID3D11PixelShader* psR = nullptr;
        if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                b.psRadLut->GetBufferPointer(), b.psRadLut->GetBufferSize(),
                nullptr, &psR)) && psR) {
            SAFE_RELEASE(s_psRadLut);
            s_psRadLut = psR;
        }
    }
    if (s_psRadLut && !s_radLutTex) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = kRadLutW;
        td.Height = kRadLutH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, nullptr,
                                                      &s_radLutTex)) &&
            s_radLutTex) {
            g_dx11.device->CreateRenderTargetView(s_radLutTex, nullptr,
                                                   &s_radLutRtv);
            g_dx11.device->CreateShaderResourceView(s_radLutTex, nullptr,
                                                     &s_radLutSrv);
            // 创建即清零: A=0 = 消费端视为未就绪回退解析链, 首帧安全
            if (s_radLutRtv) {
                const float z[4] = {0.f, 0.f, 0.f, 0.f};
                g_dx11.context->ClearRenderTargetView(s_radLutRtv, z);
            }
        }
    }
    s_shaderGen = (int)shaderMgr::version();
    b.release();   // blob 消费完毕释放

    if (!s_cb) {
        D3D11_BUFFER_DESC d = {};
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        d.ByteWidth = sizeof(CBOcean);
        g_dx11.device->CreateBuffer(&d, nullptr, &s_cb);
    }
    // #10284 波面信息图 RT (512² RGBA16F, 图片UV域)
    if (!s_surfTex) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = td.Height = kSurfMapRes;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_surfTex))) {
            g_dx11.device->CreateRenderTargetView(s_surfTex, nullptr, &s_surfRtv);
            g_dx11.device->CreateShaderResourceView(s_surfTex, nullptr, &s_surfSrv);
        }
    }
    if (!s_samp) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;   // 零初始化MaxLOD=0会钳死SampleLevel的mip (#2192)
        g_dx11.device->CreateSamplerState(&sd, &s_samp);
    }
    if (!s_sampMask) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;   // #2192: 旧MaxLOD=0把skMaskBlur的mip级
                                         // 全钳回mip0=水面线框边缘融合无效果根因
        g_dx11.device->CreateSamplerState(&sd, &s_sampMask);
    }
    if (!s_rs) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        g_dx11.device->CreateRasterizerState(&rd, &s_rs);
        rd.ScissorEnable = TRUE;   // #2281 P6: 水域bbox裁剪 (psUp全屏quad→bbox)
        g_dx11.device->CreateRasterizerState(&rd, &s_rsScissor);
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
    // #2233: grid 换装不再此处理(SAS一次全链挤一帧=冻结) — frame() 每帧
    // adoptGridStep 分帧推进 (VS→PS→mesh+states 各一帧, blob 到达沿重置)
    dbgPrint("[ocean] 热重载: shader 重建成功\n");
}

// 首编后台派发: 主线程 ensureShaders/warmUp 发现无可用 shader 时调用。
void kickBgCompile() {
    fcc::shaderbg::kick<ShaderBuild>(s_bgGate, s_bgTriedGen, compileShadersBg,
                                     adoptShaders);
}


int precompileShaders() {
    // (#2424) 组内并行: 串行收集任务→并行编译。源码经 getSourceCopy 锁内
    // 拷贝(getSource 裸指针跨调用可被并发热重载悬挂)。vs_full 属 sky 文件
    // 但按 ocean 组登记(与运行期 getter 同组)。标签=rel 路径。
    struct Item { const char* rel; const char* target; const char* group; };
    static const Item items[] = {
        {"hlsl/sky/vs_full.hlsl", "vs_5_0", "ocean"},
        {"hlsl/ocean/ps_ocean.hlsl", "ps_5_0", "ocean"},
        // #2180 网格几何 pass (风主钦定方案B) — grid 模块运行期热重载链编译,
        // 安装期同批预编磁盘缓存 (同键命中)
        {"hlsl/ocean/vs_ocean_grid.hlsl", "vs_5_0", "ocean"},
        {"hlsl/ocean/ps_ocean_grid.hlsl", "ps_5_0", "ocean"},
        // #10284 波面信息图
        {"hlsl/ocean/ps_ocean_surface.hlsl", "ps_5_0", "ocean"},
        // #2281 I4 中档1/4分辨率上采样
        {"hlsl/ocean/ps_ocean_up.hlsl", "ps_5_0", "ocean"},
        // (#3928) #2795 三条 LUT pass — compileShadersBg 运行期编译但本清单
        // 曾缺席 → 安装版首启现场冷编(实测 87KB 级 ×3 MISS)。清单必须与
        // compileShadersBg 同集(同键同 flags)。
        {"hlsl/ocean/ps_waterline_lut.hlsl", "ps_5_0", "ocean"},
        {"hlsl/ocean/ps_cloud_shadow_lut.hlsl", "ps_5_0", "ocean"},
        {"hlsl/ocean/ps_sky_rad_lut.hlsl", "ps_5_0", "ocean"},
    };
    std::vector<Dx11ShTask> tasks;
    tasks.reserve(9);
    for (const auto& it : items) {
        Dx11ShTask t;
        if (!shaderMgr::getSourceCopy(it.rel, it.group, t.src)) continue;
        t.entry = "main";
        t.target = it.target;
        t.label = it.rel;
        tasks.push_back(std::move(t));
    }
    return dx11PrecompileTasksParallel(tasks);
}

void warmUpForFirstFrame() {
    if (!g_dx11.device || !g_dx11.context) return;
    double t0 = platformGetTime();
    kickBgCompile();   // #10138 首编后台派发(主线程不再同步编译)
    if (g_dx11.width > 0 && g_dx11.height > 0)
        scenesnap::srv();   // (#2563) 共享快照预热 (幂等)
    dbgPrint("[ocean] warmUp(编译后台派发): %.1fms\n",
             (platformGetTime() - t0) * 1000.0);
}

// SSR 历史帧更新 (#9642-5): Present 前由主循环调用。 复制本帧最终画面
// (含天空/云/海洋/粒子全部动态特效) 到历史纹理 — 下一帧 SSR 反射采到
// 完整动态世界而非静态图片。 #9656: 离屏 sceneTex 直拷 (MSAA 已移除)。
void updateHistory() {
    // 海洋未启用零开销早退 (主循环每帧无条件调用)
    if (!weather::params().oceanEnabled) return;
    // (#2281 I6) 低/中档禁 SSR — 历史帧不更新不创建
    if (!ssrEnabled()) return;
    if (!g_dx11.device || !g_dx11.context || !g_dx11.swapChain) return;
    ID3D11Texture2D* src = nullptr;
    bool owned = false;
    if (g_dx11.sceneTex) {
        src = g_dx11.sceneTex;
    } else {
        if (FAILED(g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                               (void**)&src)) || !src)
            return;
        owned = true;
    }
    D3D11_TEXTURE2D_DESC sd = {};
    src->GetDesc(&sd);
    static unsigned s_histSeq = 0;   // (#2795) 0=创建帧/每32帧全量拷贝
    if (!s_histTex || s_histW != (int)sd.Width || s_histH != (int)sd.Height) {
        SAFE_RELEASE(s_histSrv);
        SAFE_RELEASE(s_histTex);
        D3D11_TEXTURE2D_DESC hd = sd;
        hd.SampleDesc.Count = 1;
        hd.SampleDesc.Quality = 0;
        hd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        hd.MiscFlags = 0;
        hd.CPUAccessFlags = 0;
        hd.Usage = D3D11_USAGE_DEFAULT;
        if (FAILED(g_dx11.device->CreateTexture2D(&hd, nullptr, &s_histTex))) {
            if (owned) src->Release();
            return;
        }
        g_dx11.device->CreateShaderResourceView(s_histTex, nullptr, &s_histSrv);
        s_histW = (int)sd.Width;
        s_histH = (int)sd.Height;
        s_histSeq = 0;   // (#2795) 创建帧强制全量 (外圈初始化)
    }
    // (#2727帧率) 隔帧复制: 4K全屏CopyResource(21MB带宽)摊薄一半 — SSR
    // 反射源滞后2帧(反射本身低频模糊, 视觉不可分辨); 220fps时历史帧仍以
    // 110Hz更新, 远超反射内容变化率
    static bool s_histTick = false;
    s_histTick = !s_histTick;
    if (s_histTick) {
        // (#2795) bbox 拷贝: 图片占窗口 ~58%(76%²), 只拷图片 AABB+32px 边距
        // 省 >40% 带宽; 外圈保留上次全量内容(letterbox 不变); 创建帧与每
        // 32 帧全量 heal (用户拖图 bbox 移动时外圈自愈)
        bool full = (s_histSeq++ % 32) == 0;
        ImageXform xf = makeImageXform();
        if (full || !xf.ok) {
            g_dx11.context->CopyResource(s_histTex, src);
        } else {
            float hw = xf.dw * 0.5f + 32.0f, hh = xf.dh * 0.5f + 32.0f;
            float ex[4] = { xf.cosR * hw - xf.sinR * hh,  xf.cosR * hw + xf.sinR * hh,
                           -xf.cosR * hw - xf.sinR * hh, -xf.cosR * hw + xf.sinR * hh };
            float ey[4] = { xf.sinR * hw + xf.cosR * hh,  xf.sinR * hw - xf.cosR * hh,
                           -xf.sinR * hw + xf.cosR * hh, -xf.sinR * hw - xf.cosR * hh };
            float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
            for (int i = 0; i < 4; i++) {
                x0 = (std::min)(x0, xf.cx + ex[i]); x1 = (std::max)(x1, xf.cx + ex[i]);
                y0 = (std::min)(y0, xf.cy + ey[i]); y1 = (std::max)(y1, xf.cy + ey[i]);
            }
            D3D11_BOX box = {};
            box.left = (UINT)(std::max)(0.0f, std::floor(x0));
            box.top = (UINT)(std::max)(0.0f, std::floor(y0));
            box.right = (UINT)(std::min)((float)sd.Width, std::ceil(x1));
            box.bottom = (UINT)(std::min)((float)sd.Height, std::ceil(y1));
            box.front = 0; box.back = 1;
            if (box.right > box.left && box.bottom > box.top)
                g_dx11.context->CopySubresourceRegion(s_histTex, 0, box.left,
                                                      box.top, 0, src, 0, &box);
        }
    }
    if (owned) src->Release();   // GetBuffer 增加的引用
}

bool shouldRun() {
    if (aq::effectsDisabled()) return false;
    if (!weather::params().oceanEnabled) return false;
    // 低档(#10722): 3D海洋(FFT波场+海面pass+水面粒子overlay注入)整体禁用,
    // 水面线框区域保留 ripples 的 2D 水波输出(本pass在ripples之后替换水面,
    // 不跑即不替换)。天空不受影响(sky shouldRun独立判断, 低档1/4分辨率RT)。
    if (aq::effectiveMode() == (int)aq::Mode::Low) return false;
    return fxcurvemask::active(fxcurvemask::Slot::Ripple);
}

// ── (#3443) 静态/节能档静帧区域缓存 ─────────────────────────────────────
// 非触发帧: 海洋整链(场景捕获/FFT compute/海面PS/网格/LUT)全部跳过,
// [水mask bbox±128px]区域缓存拷回主RT — FFT海面效果恒显示(#16786: 不动态
// 更新≠不画), 波形/水流/光照冻结; 触发帧(参数变化/缩放静定/昼夜tick,
// dynmode::consumeRenderTrigger)全链重渲染+重捕获。
// 指纹: 视图6元组+鼠标(天空视差经反射入海面)+RT尺寸+mask签名+区域矩形;
// 布料变形场在场(底图逐帧变化)不回放。动态档恒全渲染。
static ID3D11Texture2D* s_ocTex = nullptr;
static int s_ocW = 0, s_ocH = 0;
static bool s_ocValid = false;
static int s_ocRect[4] = {0, 0, 0, 0};        // 主RT像素 {x, y, w, h}
static float s_ocV[6] = {0, 0, 0, 0, 0, 0};  // xf: cx cy dw dh cosR sinR
static unsigned long long s_ocMaskSig = 0;

// 主RT像素水bbox: 图像UV→屏幕(与 frame() 内 sb 计算同源)
static bool ocMaskBBox(const ImageXform& xf, int& x, int& y, int& w, int& h) {
    float uMin, vMin, uMax, vMax;
    if (!fxcurvemask::getBoundsUV(fxcurvemask::Slot::Ripple, uMin, vMin,
                                  uMax, vMax))
        return false;
    auto uvPx = [&](float u, float v, float& ox, float& oy) {
        float px = (u - 0.5f) * xf.dw, py = (v - 0.5f) * xf.dh;
        ox = xf.cx + px * xf.cosR - py * xf.sinR;
        oy = xf.cy + px * xf.sinR + py * xf.cosR;
    };
    float px[4], py[4];
    uvPx(uMin, vMin, px[0], py[0]);
    uvPx(uMax, vMin, px[1], py[1]);
    uvPx(uMin, vMax, px[2], py[2]);
    uvPx(uMax, vMax, px[3], py[3]);
    float minX = px[0], maxX = px[0], minY = py[0], maxY = py[0];
    for (int i = 1; i < 4; i++) {
        minX = (std::min)(minX, px[i]); maxX = (std::max)(maxX, px[i]);
        minY = (std::min)(minY, py[i]); maxY = (std::max)(maxY, py[i]);
    }
    minX -= 2.0f; minY -= 2.0f; maxX += 2.0f; maxY += 2.0f;   // mask边缘半像素余量
    int cx0 = (std::max)(0, (int)floorf(minX));
    int cy0 = (std::max)(0, (int)floorf(minY));
    int cx1 = (std::min)(g_dx11.width, (int)ceilf(maxX));
    int cy1 = (std::min)(g_dx11.height, (int)ceilf(maxY));
    if (cx1 <= cx0 || cy1 <= cy0) return false;
    x = cx0; y = cy0; w = cx1 - cx0; h = cy1 - cy0;
    return true;
}

// 区域矩形(±128px 余量, 与 scenesnap::dirty 同域: 网格位移/浪峰外溢)
static void ocRegionRect(const ImageXform& xf, int rect[4]) {
    int bx, by, bw, bh;
    if (ocMaskBBox(xf, bx, by, bw, bh)) {
        const int m = 128;
        rect[0] = (std::max)(0, bx - m);
        rect[1] = (std::max)(0, by - m);
        rect[2] = (std::min)(g_dx11.width, bx + bw + m) - rect[0];
        rect[3] = (std::min)(g_dx11.height, by + bh + m) - rect[1];
    } else {
        rect[0] = 0; rect[1] = 0;   // 无bbox → 全屏scissor路径, 缓存全幅
        rect[2] = g_dx11.width;
        rect[3] = g_dx11.height;
    }
}

// 冻结帧缓存命中判定(指纹核对)
static bool ocFrozenHit(const ImageXform& xf) {
    if (!s_ocValid || !s_ocTex || !g_dx11.sceneTex || !g_dx11.context) return false;
    if (s_ocW != g_dx11.width || s_ocH != g_dx11.height) return false;
    // 静态档布料冻结(updateSoftBody dt=0, deform场恒定) — 海面输出恒定可回放;
    // 节能档布料逐帧演化, 拖动惯性/冲量余动不产生任何renderTrigger、视图6元组
    // 容差0.05+帧尾重捕获下缓慢拖动恒命中 — 旧假设"布料活动期走全渲染"已证伪
    // (#3447续: 活动期由 frame() 入口 sbClothMotionActive() 拦截走全渲染)。
    // (#3443/#16817) 移除鼠标失配检查: 静态/节能档海洋须冻结, 鼠标移动(天空视差→
    // 海面反射)不得触发重渲染(#16771/#16817风主实锤: 鼠标动即海洋更新)。反射随视差
    // 的微小错位可接受(冻结优先); 视图6元组/mask/rect 仍校验。
    if (std::fabs(xf.cx - s_ocV[0]) > 0.05f ||
        std::fabs(xf.cy - s_ocV[1]) > 0.05f ||
        std::fabs(xf.dw - s_ocV[2]) > 0.05f ||
        std::fabs(xf.dh - s_ocV[3]) > 0.05f ||
        std::fabs(xf.cosR - s_ocV[4]) > 1e-4f ||
        std::fabs(xf.sinR - s_ocV[5]) > 1e-4f)
        return false;
    // mask签名(线框编辑→重栅格) + 区域矩形
    if (fxcurvemask::rasterSig(fxcurvemask::Slot::Ripple) != s_ocMaskSig)
        return false;
    int rect[4];
    ocRegionRect(xf, rect);
    for (int i = 0; i < 4; i++)
        if (rect[i] != s_ocRect[i]) return false;
    return true;
}

// 冻结帧回放: 区域拷回主RT + scenesnap 脏标记(下游 sway/orn 消费)
// (#3443c根修) box 用绝对坐标 {rect0,rect1,rect0+w,rect1+h} + Dst偏移同值:
// 源区域[R]→目的[R]同坐标拷贝。旧版 box={0,0,w,h}+Dst(rect0,rect1) 读源左上角
// [0..w]而非[R] — 捕获写s_ocTex[R]、回放读s_ocTex[0..]错位, 水域在底部(rect1>0)
// 时回放灌入顶部陈旧/未初始化内容 = 两条带狗屎(#16811风主实锤)。
static void ocFrozenReplay() {
    D3D11_BOX box = {};
    box.left = (UINT)s_ocRect[0];
    box.top = (UINT)s_ocRect[1];
    box.right = (UINT)(s_ocRect[0] + s_ocRect[2]);
    box.bottom = (UINT)(s_ocRect[1] + s_ocRect[3]);
    box.back = 1;
    g_dx11.context->CopySubresourceRegion(g_dx11.sceneTex, 0, s_ocRect[0],
                                          s_ocRect[1], 0, s_ocTex, 0, &box);
    int rect[4] = {s_ocRect[0], s_ocRect[1], s_ocRect[0] + s_ocRect[2],
                   s_ocRect[1] + s_ocRect[3]};   // scenesnap 协议 {x0,y0,x1,y1}
    scenesnap::dirty(rect);
}

// 全渲染帧尾捕获(仅静态/节能档启用期 — 动态档无需缓存)
static void ocFrozenCapture(const ImageXform& xf) {
    int rect[4];
    ocRegionRect(xf, rect);
    if (rect[2] <= 0 || rect[3] <= 0 || !g_dx11.sceneTex || !g_dx11.context) {
        s_ocValid = false;
        return;
    }
    if (!s_ocTex || s_ocW != g_dx11.width || s_ocH != g_dx11.height) {
        if (s_ocTex) { s_ocTex->Release(); s_ocTex = nullptr; }
        s_ocW = 0; s_ocH = 0;
        D3D11_TEXTURE2D_DESC td = {};
        g_dx11.sceneTex->GetDesc(&td);   // 格式与主RT一致(同pfx缓存)
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.SampleDesc.Count = 1;
        td.BindFlags = 0;
        td.MiscFlags = 0;
        td.CPUAccessFlags = 0;
        td.Usage = D3D11_USAGE_DEFAULT;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_ocTex))) {
            s_ocTex = nullptr;
            s_ocValid = false;
            return;
        }
        s_ocW = g_dx11.width;
        s_ocH = g_dx11.height;
    }
    // (#3443c根修) box 绝对坐标 {rect0,rect1,rect0+w,rect1+h} + Dst偏移同值:
    // sceneTex[R]→s_ocTex[R]同坐标捕获(与 ocFrozenReplay 对称)。旧版读sceneTex
    // 左上角[0..w]写入s_ocTex[R] — 与回放读取错位 = 水域底部狗屎根因。
    D3D11_BOX box = {};
    box.left = (UINT)rect[0];
    box.top = (UINT)rect[1];
    box.right = (UINT)(rect[0] + rect[2]);
    box.bottom = (UINT)(rect[1] + rect[3]);
    box.back = 1;
    g_dx11.context->CopySubresourceRegion(s_ocTex, 0, rect[0], rect[1], 0,
                                          g_dx11.sceneTex, 0, &box);
    memcpy(s_ocRect, rect, sizeof(s_ocRect));
    s_ocV[0] = xf.cx; s_ocV[1] = xf.cy; s_ocV[2] = xf.dw; s_ocV[3] = xf.dh;
    s_ocV[4] = xf.cosR; s_ocV[5] = xf.sinR;
    s_ocMaskSig = (unsigned long long)fxcurvemask::rasterSig(
        fxcurvemask::Slot::Ripple);
    s_ocValid = true;
}


// (#3499) 节能档水流UV动画启用条件: 仅节能档(静态档全冻结)、开关开、流速非零。
static bool ecoFlowAnimOn() {
    if (!dynmode::isEco()) return false;
    const weather::Params& p = weather::params();
    return p.oceanFlowAnim && p.flowSpeed != 0.0f;
}
// 水流帧抽帧周期: 60Hz 下 20 次/s — 泡沫/细节波纹样步长 ≈ 流速×50ms(1.5m/s→7.5cm)
// 远小于纹样尺度(级联0 tile 22m), 肉眼连续; 海面PS/LUT/捕获开销降为 1/3。
constexpr unsigned kEcoFlowDecim = 3;
// 水流帧平流步长上限: 长间隔(开关刚开/拖动缩放后)首帧防跳变, 常规间隔(≤50ms)不受影响。
constexpr float kEcoFlowDtMax = 0.1f;

void frame(float rainIntensity) {
    if (!g_dx11.device || !g_dx11.context || !g_dx11.swapChain) return;
    if (!ensureShaders()) return;
    ImageXform xf = makeImageXform();
    if (!xf.ok) return;
    // (#3443) 静态/节能档非触发帧: 静帧区域缓存回放 — 场景捕获/FFT compute/
    // 海面PS/网格/LUT 整链跳过(仿真相位冻结, 恢复帧 dt 由既有 0.5s 钳幅收敛
    // 到单帧步长=无跳变), [水bbox±128]缓存拷回主RT: FFT海面效果恒显示,
    // 波形/光照冻结(水流平流例外见 #3499); 触发帧(参数变化/缩放静定/昼夜tick)走全渲染+重捕获。
    // (#3447续) 布料/柔体形变活动期禁冻结: 节能档布料逐帧演化(拖动惯性/
    // 交互/冲量余动/风), 冻结回放=陈旧快照盖住水域活体画面 → 上下不同帧
    // =撕裂(#3446/#16843实锤)。活动期走全渲染(同动态档), 静止后恢复冻结。
    // (#3499) 节能档水流UV动画: 开关开且流速>0 时非触发帧每 kEcoFlowDecim 帧
    // 渲染一次"水流帧" — FFT compute/timeSec 仍冻结(波场纹样不变), 仅 r23.zw
    // 平流实时积分 = 泡沫/细节波链采样域沿流向滑动(低消耗动态); 其余非触发帧
    // 照旧缓存回放。ocFrozenHit 失配(拖动/缩放)帧不算水流帧, 平流仍冻结(#3445)。
    const bool gated = dynmode::oceanSkyGated();
    const bool trig = dynmode::consumeRenderTrigger();
    // 节能档仅刷新接触波、雨波和水流，FFT 仍按原触发条件推进。
    static unsigned s_ecoFlowTick = 0;
    static bool hadRain = false;
    const bool rainChanged = hadRain != (rainIntensity > 0.0f);
    hadRain = rainIntensity > 0.0f;
    static bool hadWaves = false;
    const bool waves = dx11ripples::oceanWavesActive();
    const bool wavesChanged = waves != hadWaves;
    hadWaves = waves;
    const bool liveWater = ecoFlowAnimOn() || hadRain || waves;
    const bool ecoWaterFrame = dynmode::isEco() && !trig && ocFrozenHit(xf) &&
        (rainChanged || wavesChanged || (liveWater && (++s_ecoFlowTick % kEcoFlowDecim) == 0));
    const bool ecoFlowFrame = ecoWaterFrame && ecoFlowAnimOn();
    if (gated && !trig && !ecoWaterFrame && ocFrozenHit(xf) && !sbClothMotionActive()) {
        ocFrozenReplay();
        return;
    }
    gpuDbgRegister(kGpuDbgAtmosComp, "atmos_comp");
    GPU_DBG_SCOPE(kGpuDbgAtmosComp);   // (#2354) 海洋帧全段: 捕获+FFT sim+海面PS+大气透视
    if (!captureScene()) return;
    gpuprof::mark("occap");   // #2281 细分: 场景捕获(4K拷)

    const weather::Params& p = weather::params();
    const weather::State& st = weather::state();

    // ── #2100 FFT 波场更新 (compute 管线: 谱→调制→IFFT→拆包, 每帧1级联) ──
    // (#2727帧率) 1/3帧率推进: 波浪时间轴按真实dt累计(跳帧dt=3帧间隔, 波形
    // 演化轨迹连续不跳变), FFT compute(海洋链GPU实测最大单项)摊薄2/3;
    // 330fps时波场更新110Hz, 波速~1.8m/s×9ms≈1.6cm位移/更新 肉眼不可分辨。
    // SRV保留上帧, 海面PS照常全速渲染。
    static unsigned s_fftTick = 0;
    // (#3443) 静态/节能触发帧强制推进: 参数变化须即时重烘谱(不等1/3轮次);
    // FFT未就绪亦强制推进(冻结前烘成波场); 动态档维持 1/3 节流。
    // (#3445根修) 旧式两子句 OR: 门控档第二子句 `++s_fftTick%3==0` 仍每3帧
    // 推进 FFT — 拖动/缩放期 ocFrozenHit 失配走全渲染(不早退), 波场随帧率
    // 持续演化 = 特效在拖动/缩放时更新(风主#16820①)。门控档 FFT 只在触发帧
    // (或FFT未就绪)推进, 1/3 节流仅动态档。
    bool fftAdvance = dynmode::oceanSkyGated()
        ? (dynmode::consumeRenderTrigger() || !dx11oceanfft::ready())
        : ((++s_fftTick % 3u) == 0u);
    dx11oceanfft::frameUpdate(fftAdvance);
    gpuprof::mark("ocfft");   // #2281 细分: FFT级联compute
    auto fftDisp = (ID3D11ShaderResourceView*)dx11oceanfft::displacementSrv();
    auto fftNorm = (ID3D11ShaderResourceView*)dx11oceanfft::normalSrv();
    bool fftOn = dx11oceanfft::ready() && fftDisp && fftNorm;
    // (#3443/#16810/#16811) 静态/节能档泡沫快进: FFT就绪后一次性大step连跑级联,
    // 泡沫瞬时成熟(免实时暖机数秒持续更新), 海洋渲染完整即冻结。仅一次。
    static bool s_ocFoamWarm = false;
    if (dynmode::oceanSkyGated() && fftOn && !s_ocFoamWarm) {
        dx11oceanfft::warmupFoam(25);
        s_ocFoamWarm = true;
    }
    auto ci0 = dx11oceanfft::cascadeInfo(0);
    auto ci1 = dx11oceanfft::cascadeInfo(1);

    CBOcean cb = {};
    cb.imageCenter[0] = xf.cx; cb.imageCenter[1] = xf.cy;
    cb.imageDisp[0] = xf.dw; cb.imageDisp[1] = xf.dh;
    cb.cosSin[0] = xf.cosR; cb.cosSin[1] = xf.sinR;
    cb.horizonV = st.horizonV;
    cb.fovV = p.fovVRad();   // #2412 相机视角滑条(全链同源, 旧62°硬编码)
    cb.aspect = xf.dw / (std::max)(xf.dh, 1e-4f);
    s_oceanAspectCur = cb.aspect;   // 同帧快照导出(诊断/下游备用)
    cb.time = st.timeSec;
    // 视高下限2m: <2 近场水面距离<波长 → 波场采样走样
    cb.camHeight = (std::max)(p.camHeight, weather::Params::kCamHeightMin);
    cb.exposure = p.exposure;
    // #2293 风主令: 波场主向 = 水流方向 flowDir (0°=+Z画面深处 90°=+X右,
    // 与 FFT 谱主向同源); 全屏 Gerstner 回退波列 windAng / 泡沫噪声平流 /
    // 细节毛细波方向全部消费本向量, 单点改动全链生效。
    // wl (云风) 仅供谱能量类系数, 下文 horizGain 封顶仍用
    float wl = sqrtf(st.cloudWindX * st.cloudWindX + st.cloudWindZ * st.cloudWindZ);
    float fdirW = p.flowDir * 3.14159265f / 180.0f;
    cb.windXZ[0] = sinf(fdirW);
    cb.windXZ[1] = cosf(fdirW);
    // #2218: 几何波高已按 Hs=4σ=waveHeight 精确标定 (fft dispScale 归一化,
    // 与风无关) — CB 波高锚点 (岸坡 cap/d0/泡沫/SSS/破碎带) 必须同值, 旧
    // 风增益 ×(0.55+wl/34) 是谱幅度随风漂移时代的补偿, 如今双重计入风
    // (w25 时锚 6.43m vs 实际显示 5.0m), 已删。
    cb.waveHeight = p.waveHeight;
    // #2218 v5 水平位移增益 (r25): y=dispScale(波高滑条) × xz=horizGain
    // (choppy滑条作用于物理场) — #2201v5"波高与陡度解耦"意图的正解。
    // 旧链 dispScale 同乘 xz → 大波高(6.2m→5.3×) QkA 超物理 → knee/gMax
    // 饱和 (91.7% 范数钉死) → 果冻晃动 (w3 风主实锤), 全钳制栈已删。
    // 封顶 2.06/factor: 风联动谱幅值锚定 (w25→1.60 实测 fold 0.03%,
    // w40→1.19); 低风 factor<1.28 不封 (小波 QkA 天然安全)。
    {
        float gch = ((p.waveChoppy < 1.0f)
                         ? 0.4f + (std::max)(p.waveChoppy, 0.0f) * 2.0f
                         : 2.4f + ((std::min)(p.waveChoppy, 2.0f) - 1.0f) * 0.8f)
                    * 0.669f;
        float gCap = 2.06f / (std::max)(0.55f + (std::min)(wl, 40.0f) / 34.0f, 1.0f);
        cb.horizGain[0] = (std::min)(gch, gCap);
        cb.horizGain[1] = cb.horizGain[0] * 0.35f;   // 细节级联比例
        cb.hgPad[0] = dx11oceangrid::meshInfo().cell[0];   // r25.z: ring0 cell (VS位移LOD)
    }
    cb.waveLength = p.waveLength;
    cb.choppy = p.waveChoppy;
    cb.waveDetail = p.waveDetail;
    cb.waveSpeed = p.waveSpeed;
    cb.reflStr = p.reflectionStr;
    cb.refrStr = p.refractionStr;
    cb.clarity = p.clarity;
    cb.foamAmt = p.foamAmount;
    cb.sunGlitter = p.sunGlitter;
    cb.shallowCol[0] = p.waterShallowR;
    cb.shallowCol[1] = p.waterShallowG;
    cb.shallowCol[2] = p.waterShallowB;
    cb.deepMixBias = 0.0f;
    cb.deepCol[0] = p.waterDeepR;
    cb.deepCol[1] = p.waterDeepG;
    cb.deepCol[2] = p.waterDeepB;
    cb.shoreSlope = (std::max)(p.shoreSlope, 0.02f);   // #10150 岸坡(下限防除0)
    // #2209 水流平流: 方向语义同云风 (0°=+Z画面深处, 90°=+X右);
    // #2293 波场主向(上)与平流方向同 = flowDir → 波形不变形整体输运
    // #10288 涟漪HF平流=采样域偏移(r24.zw, CPU积分与注入端严格同源)
    {
        float fdir = p.flowDir * 3.14159265f / 180.0f;
        cb.flowVX = sinf(fdir) * p.flowSpeed;
        cb.flowVZ = cosf(fdir) * p.flowSpeed;
        float adv[2] = {0.0f, 0.0f};
        if (dx11ripples::worldSpaceActive()) {
            dx11ripples::getWorldAdv(adv);
            float boxC[2] = {0, 0}, boxS[2] = {0, 0};
            dx11ripples::getWorldBox(boxC, boxS);
            cb.rippleAdvU = adv[0];
            cb.rippleAdvV = adv[1];
            cb.hgPad[1] = boxS[0];
            cb.pad26[0] = boxC[0];
            cb.pad26[1] = boxC[1];
        } else {
            dx11ripples::getAdvUV(adv);
            cb.rippleAdvU = adv[0];
            cb.rippleAdvV = adv[1];
            cb.hgPad[1] = 0.0f;
            cb.pad26[0] = 0.0f;
            cb.pad26[1] = 0.0f;
        }
    }
    // r23.zw: 水流平流累计偏移 (CPU 每帧积分 u·dt)。wrap 周期=7×tile0
    // (=25×tile1, 两级联均为整数周期) — wrap 瞬间纹样无缝; 非 tile 整数倍
    // 的 wrap 会让全场跳非整数残余位移。fmodf 负数不回卷 (旧 bug: 负向
    // 流速下偏移越过 -wp 后永不回卷无界漂移) — 显式负修正。
    {
        static double s_flowLastT = -1.0;
        double fnow = platformGetTime();
        float fdt = (float)(s_flowLastT > 0 ? fnow - s_flowLastT : 0.016);
        s_flowLastT = fnow;
        // (#3443) 冻结帧经 frame() 入口早退不达此处; 触发帧恢复时 dt>0.5s
        // 钳到单帧步长(下方既有钳幅) = 平流相位冻结无跳变。
        // (#3499) 节能水流帧: fdt=距上一推进帧(水流帧/触发帧)的真实间隔, 抽帧
        // 不减速; 另钳 kEcoFlowDtMax 防长间隔后首个水流帧跳变。
        if (ecoFlowFrame && fdt > kEcoFlowDtMax) fdt = kEcoFlowDtMax;
        if (fdt < 0.0f || fdt > 0.5f) fdt = 0.016f;
        // (#3445根修) 门控档拖动/缩放期 ocFrozenHit 失配走全渲染(不早退),
        // 平流须显式冻结: 非触发非水流帧 fdt=0, 否则水流随帧率推进 = 特效在
        // 拖动/缩放时更新(风主#16820①)。触发帧(参数/缩放静定/昼夜tick)与节能
        // 水流帧(#3499)照常推进; 开关关 = 各档平流冻结(#3499 风主令)。
        if ((gated && !trig && !ecoFlowFrame) || !p.oceanFlowAnim)
            fdt = 0.0f;
        dx11oceanfft::CascadeDebug cd;
        dx11oceanfft::cascadeDebug(0, cd);
        float wp = 7.0f * (cd.tile > 1.0f ? cd.tile : 22.0f);
        auto wrapHalf = [wp](float v) {
            v = fmodf(v + wp, 2.0f * wp);
            if (v < 0.0f) v += 2.0f * wp;
            return v - wp;
        };
        s_flowOffX = wrapHalf(s_flowOffX + cb.flowVX * fdt);
        s_flowOffZ = wrapHalf(s_flowOffZ + cb.flowVZ * fdt);
        cb.ohPad2[0] = s_flowOffX;
        cb.ohPad2[1] = s_flowOffZ;
    }
    memcpy(cb.sunDir, st.sunDir, sizeof(cb.sunDir));
    cb.dayF = st.dayF;
    memcpy(cb.moonDir, st.moonDir, sizeof(cb.moonDir));
    cb.moonI = st.moonI;
    memcpy(cb.sunColor, st.sunColor, sizeof(cb.sunColor));
    cb.turbidity = p.turbidity;
    memcpy(cb.moonColor, st.moonColor, sizeof(cb.moonColor));
    // #3028 天体盘视直径 (度, 面板滑条/滚轮悬停缩放): 耀斑 GGX 主瓣与天体角
    // 尺寸卷积 — 拖动日盘大小/浑浊度/时刻时海面耀斑实时同步变化
    cb.sunDiskDeg = p.sunDiskSize;
    cb.moonDiskDeg = p.moonDiskSize;
    cb.edgeFade = p.edgeFadeWater;   // #10112: 水面线框独立边缘融合
    cb.screenSize[0] = (float)g_dx11.width;
    cb.screenSize[1] = (float)g_dx11.height;

    // 交互波 (水波高度场): 采样源 + 分辨率 + 强度
    ID3D11ShaderResourceView* rippleSrv = dx11ripples::heightFieldSrv();
    cb.rippleRes = (float)dx11ripples::heightFieldRes();
    cb.rippleStr = p.rippleStr > 0.001f ? p.rippleStr : 0.0f;
    // 强度只控制常规交互波；粒子波在强度为零时仍参与着色和浮力。
    cb.rippleOn = (rippleSrv && cb.rippleRes > 8.0f) ? 1.0f : 0.0f;

    cb.fogDensity = p.fogDensity;
    // (#2865) 云影/云遮挡同源参数包: sky 的 show 冻结快照 (与可见云同一参数域、
    // 同一平流标度) — 旧直读实时滑条且风速 ×10 (影子漂速与云差 16 倍、拖滑条时
    // 影子先于云变化)
    const dx11sky::CloudShowParams csp = dx11sky::cloudShowParams();
    cb.cloudCover = csp.coverage;   // 云遮挡: 衰减直射耀斑/月光
    cb.flash = st.flashScene;          // #9632/#9656 全图打光(云内闪仅轻微)
    // 波列层数: 特效级别联动。中档=7层(#10737 面积1/4语义下细节可辨,
    // #2354 曾砍5层依附于被否决的1/4RT, #2417 恢复); 低档整个 ocean 禁用
    // (#10722), 覆盖值仅为防御性兜底。
    cb.waveLayers = 8.0f;
    if (aq::effectiveMode() == (int)aq::Mode::Low) cb.waveLayers = 5.0f;
    else if (aq::effectiveMode() == (int)aq::Mode::Mid) cb.waveLayers = 7.0f;

    // #9634 前景遮挡: 障碍线框(船桥/岸景) mask 绑 t3; 未启用时绑水面 mask
    // 占位 (obstacleOn=0, shader 不采样), 避免未绑定资源采样 UB
    const bool obstActive = fxcurvemask::active(fxcurvemask::Slot::Obstacle);
    cb.obstacleOn = obstActive ? 1.0f : 0.0f;
    // #10112 水面/海洋优先级高于天空 — 遮挡关系shader内动态判定(mask不跨槽
    // 挖除): 天空mask绑 t9 (未激活绑水面mask占位, skyOn=0 不采样),
    // ps_ocean 在天空mask覆盖处(天空线框∩水面线框重叠带)全遮盖
    const bool skyActive = fxcurvemask::active(fxcurvemask::Slot::Sky);
    cb.skyOn = skyActive ? 1.0f : 0.0f;
    // #10112三轮 / #10150二轮: 海洋几何地平线锚点 (oceanHorizon) —
    // 全链消费 (全屏rd / 网格VS投影 / SSR逆投影)。物理判据: 无限海面的
    // 像素必然在相机水平线之下; mask 顶缘悬于天际线上方 = 局部抬升水面
    // (高山天池/人工水面) — 有限水面, 无海平线语义:
    //   ① 无天空线框: 无天际线 — 锚点上移 7% 图高, mask 顶缘像素 t≈600m
    //      有限 (不再雾成假海平线; 顶缘由岸坡水深透明过渡接管=岸)
    //   ② 有天空但 mask 顶缘 > 天际线上方 (天池): 同①有限水面
    //   ③ 海景 (mask 顶缘 ≈/低于 天际线): 锚=mask 顶缘 = 真海平线 (原语义)
    {
        float uMin, vMin, uMax, vMax;
        bool has = fxcurvemask::active(fxcurvemask::Slot::Ripple) &&
                   fxcurvemask::getBoundsUV(fxcurvemask::Slot::Ripple, uMin,
                                            vMin, uMax, vMax);
        if (!has) {
            cb.oceanHorizon = 0.6f;
        } else if (!skyActive || vMin < st.horizonV - 0.02f) {
            cb.oceanHorizon = (std::max)(vMin - 0.07f, 0.005f);   // 天池/无天空
        } else {
            cb.oceanHorizon = (vMin < 0.15f) ? 0.15f
                             : (vMin > 0.97f) ? 0.97f : vMin;      // 海景
        }
        s_oceanHorizonCur = cb.oceanHorizon;   // #10287 浮叶贴面锚导出
        // (#2564) r21.y hdrOut: 1=主RT线性光 — ocean 输出写线性·exposure
        // (跳过 skTonemap/dither), scene 采样跳过 pow2.2 解码; 默认0=
        // 显示空间, 与旧 8bit 行为完全一致
        cb.ohPad[0] = dx11HdrOut() ? 1.0f : 0.0f;
        // #2663 r21.z 云轨迹交互: 云影与天空云同步 (t13=dx11_sky 轨迹场)
        cb.ohPad[1] = dx11sky::cloudTrailOn();
        // 雨丝随粒子更新；节能档的海浪相位钟是冻结的。
        cb.ohPad[2] = dynmode::isStatic() ? st.timeSec : (float)fmod(platformGetTime(), 4096.0);
    }
    // #9642-5 SSR 历史帧: 有历史纹理时反射采样上一帧全特效画面
    // (#2281 I6) 低/中档禁 SSR — histOn=0 走 shader 既有 scene 回退
    cb.histOn = (s_histSrv && ssrEnabled()) ? 1.0f : 0.0f;

    ID3D11ShaderResourceView* wsrv = dx11worley::srv();   // t6 (#9656二轮)
    if (ID3D11SamplerState* ws = dx11worley::wrapSamp())
        g_dx11.context->PSSetSamplers(2, 1, &ws);   // s2 WRAP (drawQuad只设s0/s1)
    ID3D11ShaderResourceView* shoreSrv = fxcurvemask::shoreDistSrv();
    // #2191 布料变形场: 全图布料激活帧启用海面 UV 校正 (跟随晃动);
    // deformOn=0 时 shader 不访问 t11, null 绑定安全
    int deformDiv = 0;
    ID3D11ShaderResourceView* deformSrv =
        (ID3D11ShaderResourceView*)getDeformFieldForPostFX(deformDiv);
    cb.deformOn = (deformSrv && deformDiv >= 2) ? 1.0f : 0.0f;
    cb.deformDiv = (float)deformDiv;
    ID3D11ShaderResourceView* srvs[18] = { scenesnap::srv(),
                                          fxcurvemask::srv(fxcurvemask::Slot::Ripple),
                                          rippleSrv,
                                          obstActive ? fxcurvemask::srv(fxcurvemask::Slot::Obstacle)
                                                     : fxcurvemask::srv(fxcurvemask::Slot::Ripple),
                                          (s_histSrv && ssrEnabled()) ? s_histSrv : scenesnap::srv(),
                                          s_partSrv,   // t5 粒子overlay (#9657)
                                          wsrv ? wsrv : scenesnap::srv(),  // t6 worley(占位同mask惯例)
                                          fftOn ? fftDisp
                                                : (ID3D11ShaderResourceView*)fxcurvemask::srv(fxcurvemask::Slot::Ripple),  // t7 FFT位移(占位mask)
                                          fftOn ? fftNorm
                                                : (ID3D11ShaderResourceView*)fxcurvemask::srv(fxcurvemask::Slot::Ripple),  // t8 FFT法线(占位)
                                          skyActive ? fxcurvemask::srv(fxcurvemask::Slot::Sky)
                                                    : fxcurvemask::srv(fxcurvemask::Slot::Ripple),  // t9 天空mask(#10112, 占位mask)
                                          shoreSrv ? shoreSrv
                                                   : fxcurvemask::srv(fxcurvemask::Slot::Ripple),   // t10 岸距离场 (#10150; 极端缺失时mask占位=近岸保守降级)
                                          deformSrv,   // t11 布料变形场 (#2191)
                                          nullptr,     // t12 保留 (ps_ocean_up 专用槽)
                                           dx11sky::cloudTrailSrv(),   // t13 云轨迹交互场 (#2663)
                                           nullptr,     // t14 保留 (原#2990接触沫环已删)
                                             s_waterLutSrv,   // t15 水线LUT (#2795)
                                            s_cloudShadSrv,   // t16 云影LUT (#2795)
                                            s_radLutSrv };    // t17 天空辐射LUT (#2795)
    cb.partFlip = s_partFlip ? 1.0f : 0.0f;   // r14.w: interop纹理翻转标记
    // (#2804) 无粒子overlay(折射底部鱼层t5)时矩形置(0,0) — shader 端
    // partSize.x<=0.5 uniform 分支跳过 partTex 采样(空载=透明,数学等价)
    if (s_partSrv && s_partOW > 0 && s_partOH > 0) {
        cb.partOrig[0] = (float)s_partOX;          // r15: overlay矩形 (#9657)
        cb.partOrig[1] = (float)s_partOY;
        cb.partSize[0] = (float)s_partOW;
        cb.partSize[1] = (float)s_partOH;
    } else {
        cb.partOrig[0] = cb.partOrig[1] = 0.0f;
        cb.partSize[0] = cb.partSize[1] = 0.0f;
    }
    // r16~r18: FFT 级联 (#2100)
    cb.casc0[0] = ci0.uvScaleX; cb.casc0[1] = ci0.uvScaleY;
    cb.casc0[2] = ci0.dispScale; cb.casc0[3] = ci0.normScale;
    cb.casc1[0] = ci1.uvScaleX; cb.casc1[1] = ci1.uvScaleY;
    cb.casc1[2] = ci1.dispScale; cb.casc1[3] = ci1.normScale;
    cb.fftOn = fftOn ? 1.0f : 0.0f;
    cb.rainIntensity = rainIntensity;
    // 云影 (#2100/#2865/#2908): 云场参数与 dx11_sky **show 冻结快照**同源
    // (noiseScale=1/900 在 shader 端硬编码) — 影子密度场与可见云逐点对齐、
    // 漂速同标度、演化相位为 prev/show 冻结值按 crossfade 揭示进度的插值
    // (与天空云同节奏连续演化, 拖滑条期间影子不抢跑)
    cb.cloudShadow = p.cloudShadow;
    cb.cloudBase = csp.altitude;
    cb.cloudThick = csp.thickness;
    cb.cloudEvolve = csp.evolve;
    cb.windVX = st.cloudWindX * csp.advectK;   // (#2865) 与云 march/场平流同源常量
    cb.windVZ = st.cloudWindZ * csp.advectK;   // (旧 ×10 = 影子漂速 16× 于云)
    cb.cloudDens = csp.density;
    cb.morphPhase = csp.morphEff;   // (#2908) 插值相位: 与天空 crossfade 同节奏
                                     // 连续推进 (旧 show 冻结相位在轮换时刻阶跃;
                                     // 更旧实时 s_morphPhase 与云不同步抢跑)
    // r22 (#2180): 网格几何 pass — 虚拟眼固定 (0,camH,0) → 网格原点=世界(0,0);
    // gridOn=网格实际绘制 (全屏入口据此在内圈早退防双算)
    cb.camGridX = 0.0f; cb.camGridZ = 0.0f;
    // #2180 自愈 + #2233 分帧: 每帧推一步换装 (ready 失败幂等重试原语义
    // 并入 — Create 失败停当前步下帧重试); VS/PS Create 各 ~200ms 驱动
    // JIT 分摊到不同帧, 出图后不再单帧 800ms+ 冻结; 未 ready 帧 gridDraw
    // 走全屏版语义; adoptGridStep 推进点已挪主循环泵段(main_dx11.cpp,
    // #2233: 出图前的泵帧也推进 — blob就绪后 step1(VS+IL ~110ms Create)
    // 落进不Present的泵帧, 出图帧免这笔)
    const bool gridDraw = fftOn && dx11oceangrid::ready();
    cb.gridOn = gridDraw ? 1.0f : 0.0f;
    cb.gridRadius = dx11oceangrid::kGridRadius;

    ID3D11RenderTargetView* rtv = g_dx11.rtv;

    // ── #2795 水线 LUT 预计算 (每帧; W×1 R32F, W×8 mask 采样成本可忽略) ──
    // 海面 PS (全屏+网格+波面图) SSR 段每像素 8 次 mask 二分 → 1 次查表。
    if (s_psWaterLut && s_waterLutRtv) {
        ID3D11ShaderResourceView* wlSrvs[17] = {};
        wlSrvs[1] = srvs[1];   // t1 = 水面 mask
        drawQuad(s_waterLutRtv, kWaterLutW, 1, s_psWaterLut, wlSrvs, 17,
                 nullptr, 0);
    }

    // ── #2795 云影 LUT 预计算 (256²; 慢变函数低频节流) ──
    // 笔迹交互活跃 (场能量>0, 带体云影需即时) = 每帧; 否则每 8 帧
    // (morph 演化速率 e≤1 时 0.13s 内相位变化 <2%)。t13/t14 绑 trail 场
    // → LUT 含笔迹云影 (与消费端原路径同链)。
    // (#2865) 门控补 trail 分支: 覆盖率≈0 时划出的交互云同样必须在水面投出
    // 影子 (旧 cov>0.003 一刀切 = 晴空笔迹无云影, 与天空侧不同源)
    if (s_psCloudShadLut && s_cloudShadRtv &&
        p.cloudShadow > 0.001f &&
        (csp.coverage > 0.003f || dx11sky::cloudTrailOn() > 0.5f)) {
        static unsigned s_shadTick = 0;
        const bool shadLive = dx11sky::cloudTrailOn() > 0.5f;
        if (shadLive || (++s_shadTick & 7u) == 0u) {
            // t16=自身 LUT: 写读同纹理 hazard — 临时摘除 (shader 端
            // cloudShadLutTex 恒 null 采样=0, 不参与本 pass 计算)
            ID3D11ShaderResourceView* csSrvs[17];
            memcpy(csSrvs, srvs, sizeof(csSrvs));
            csSrvs[16] = nullptr;
            drawQuad(s_cloudShadRtv, kCloudShadRes, kCloudShadRes,
                     s_psCloudShadLut, csSrvs, 17, &cb, sizeof(cb));
        }
    }

    // ── #2795 天空辐射 LUT (每帧; 257×129 RGBA16F, ~0.001ms): 反射链
    // skSkyRadiance×2 (~300 ALU/次) + skHorizonColor (视线无关每帧常量)
    // → 1 次查表。A=0 (未建/失败) 消费端回退解析链。纯解析 pass 不采样
    // 任何纹理 (null srvs); RTV 与 t17 的 SRV hazard 由运行时写时自动解绑。 ──
    if (s_psRadLut && s_radLutRtv)
        drawQuad(s_radLutRtv, kRadLutW, kRadLutH, s_psRadLut, nullptr, 0,
                 &cb, sizeof(cb));

    // ── #2218 逐帧突发采集: 本帧网格 draw 前的真实状态 (CB+GPU mips+钟) ──
    memcpy(s_cbSnap, &cb, sizeof(cb));
    {
        std::lock_guard<std::mutex> lk(s_burstMu);
        if (s_burstReq.pending) {
            s_burstReq.pending = false;
            s_burstRun = true;
            s_burstCap = 0;
            s_burstTarget = s_burstReq.frames;
            s_burstM0 = s_burstReq.firstMip;
            s_burstDir = s_burstReq.dir;
            s_burstErr.clear();
            s_burstRecs.clear();
            s_burstRecs.reserve((size_t)(std::max)(s_burstTarget, 0));
        }
    }
    if (s_burstRun) {
        BurstRec r;
        r.tWall = platformGetTime();
        dx11oceanfft::CascadeDebug cd;
        dx11oceanfft::cascadeDebug(0, cd);
        r.fftTime = cd.time;
        memcpy(r.cb, &cb, sizeof(cb));
        int mapSize = 0;
        if (!dx11oceanfft::readbackDispMips(s_burstM0, 9, r.mips, mapSize)) {
            s_burstRun = false;
            s_burstErr = "readbackDispMips failed (fft not ready?)";
            s_burstRecs.clear();
        } else {
            s_burstRecs.push_back(std::move(r));
            if (++s_burstCap >= s_burstTarget) {
                // 完成: 落盘 (主线程一次性, ~85MB/120帧)
                s_burstRun = false;
                burstWriteFiles();
            }
        }
    }

    // ── #2281 I4: 中档1/4分辨率 (风主#10737 长宽各半) — 海洋pass(全屏+
    // 网格)渲染到低RT后上采样回主RT。CB像素单位量(imageCenter/imageDisp/
    // screenSize)同步×0.5: pos.xy低RT坐标系下 pixelToImageUV/BSDF LOD/dither
    // 全链自洽; 归一化量(uv/iuv)与全分辨率纹理采样(scene/mask/hist按uv)不变。
    // 波面信息图(512²图片UV域)与SSR历史帧(全分辨率)不受影响。
    // #2281 P5 (风主#10874): 高档=全分辨率着色, 半分只作中档降级 — High 档位
    // 语义=全开(原始值, adaptive_quality applyModeProfile), 上采样软细节损失不
    // 可接受(同粒子RT恢复全分辨率 #10813 先例); FFT波场(512)/SSR历史帧本就全
    // 分辨率。P6 bbox scissor 两路径均保留。
    // (#3082 风主红线#15577/#15595裁定: 降画质换帧率=弄虚作假) 撤销
    // #3074(8840efd2) 的锁存触发慢帧临时半分 — High 档海面恒全分辨率
    // (#10874 全分语义恢复)。dx11SlowGpuAdapt 锁存参数(dx11_context.cpp)
    // 保留供 severe(EMA<30) 判定与诊断, 不再触发任何渲染降分。
    const bool midLowRes =
        s_psUp && ensureLowRT() && aq::effectiveMode() == (int)aq::Mode::Mid;
    // #2281 P6: 水面mask bbox (图像UV) → 屏幕像素矩形 — psUp/ps 全屏quad
    // 的 scissor (mask外像素纯丢弃, 4K下占quad像素40-70%)。
    int sbX = -1, sbY = -1, sbW = -1, sbH = -1;   // 主RT像素 bbox (scissor用)
    int lbX = -1, lbY = -1, lbW = -1, lbH = -1;   // #2406 低RT像素 bbox (中档scissor)
    {
        float uMin, vMin, uMax, vMax;
        if (fxcurvemask::getBoundsUV(fxcurvemask::Slot::Ripple, uMin, vMin,
                                     uMax, vMax)) {
            // 图像UV→屏幕像素 (与 shader pixelToImageUV 同源的逆变换)
            auto uvPx = [&](float u, float v, float& ox, float& oy) {
                float x = (u - 0.5f) * xf.dw, y = (v - 0.5f) * xf.dh;
                ox = xf.cx + x * xf.cosR - y * xf.sinR;
                oy = xf.cy + x * xf.sinR + y * xf.cosR;
            };
            float px[4], py[4];
            uvPx(uMin, vMin, px[0], py[0]);
            uvPx(uMax, vMin, px[1], py[1]);
            uvPx(uMin, vMax, px[2], py[2]);
            uvPx(uMax, vMax, px[3], py[3]);
            float minX = px[0], maxX = px[0], minY = py[0], maxY = py[0];
            for (int i = 1; i < 4; i++) {
                minX = (std::min)(minX, px[i]); maxX = (std::max)(maxX, px[i]);
                minY = (std::min)(minY, py[i]); maxY = (std::max)(maxY, py[i]);
            }
            // mask边缘半像素余量 (线性采样外扩1px) + clamp 到屏幕
            minX -= 2.0f; minY -= 2.0f; maxX += 2.0f; maxY += 2.0f;
            int cx0 = (std::max)(0, (int)floorf(minX));
            int cy0 = (std::max)(0, (int)floorf(minY));
            int cx1 = (std::min)(g_dx11.width, (int)ceilf(maxX));
            int cy1 = (std::min)(g_dx11.height, (int)ceilf(maxY));
            if (cx1 > cx0 && cy1 > cy0) {
                sbX = cx0; sbY = cy0; sbW = cx1 - cx0; sbH = cy1 - cy0;
            }
            // #2406: 低RT矩形=本bbox按实际比例换算, 余量≥1低RT texel
            // (ps_ocean_up 线性采样邻域须落在被着色区内, 否则采到未写入texel)
            if (midLowRes) {
                float lsx, lsy;
                lowRTScale(lsx, lsy);
                float rx0 = ((std::min)(px[0], (std::min)(px[1], (std::min)(px[2], px[3]))));
                float rx1 = ((std::max)(px[0], (std::max)(px[1], (std::max)(px[2], px[3]))));
                float ry0 = ((std::min)(py[0], (std::min)(py[1], (std::min)(py[2], py[3]))));
                float ry1 = ((std::max)(py[0], (std::max)(py[1], (std::max)(py[2], py[3]))));
                float lx0 = rx0 * lsx - 1.0f, lx1 = rx1 * lsx + 1.0f;
                float ly0 = ry0 * lsy - 1.0f, ly1 = ry1 * lsy + 1.0f;
                int ax0 = (std::max)(0, (int)floorf(lx0));
                int ay0 = (std::max)(0, (int)floorf(ly0));
                int ax1 = (std::min)(s_lowW, (int)ceilf(lx1));
                int ay1 = (std::min)(s_lowH, (int)ceilf(ly1));
                if (ax1 > ax0 && ay1 > ay0) {
                    lbX = ax0; lbY = ay0; lbW = ax1 - ax0; lbH = ay1 - ay0;
                }
            }
        }
    }
    if (midLowRes) {
        // #2406: CB像素量按低RT↔主RT实际比例换算 (1/4档≠写死的×0.5, 根因)
        float lsx, lsy;
        lowRTScale(lsx, lsy);
        CBOcean cbLow = cb;
        cbLow.imageCenter[0] *= lsx;
        cbLow.imageCenter[1] *= lsy;
        cbLow.imageDisp[0] *= lsx;
        cbLow.imageDisp[1] *= lsy;
        cbLow.screenSize[0] = (float)s_lowW;
        cbLow.screenSize[1] = (float)s_lowH;
        drawQuad(s_lowRtv, s_lowW, s_lowH, s_ps, srvs, 18, &cbLow, sizeof(cbLow),
                 lbW > 0 ? lbX : -1, lbW > 0 ? lbY : -1,
                 lbW > 0 ? lbW : -1, lbH > 0 ? lbH : -1);
        if (gridDraw) {
            dx11oceangrid::DrawCtx gc;
            gc.cbData = &cbLow; gc.cbSize = sizeof(cbLow);
            gc.sceneSrv = srvs[0]; gc.maskSrv = srvs[1]; gc.rippleSrv = srvs[2];
            gc.obstSrv = srvs[3]; gc.histSrv = srvs[4]; gc.partSrv = srvs[5];
            gc.worleySrv = srvs[6]; gc.dispSrv = srvs[7]; gc.normSrv = srvs[8];
            gc.skyMaskSrv = srvs[9];
            gc.shoreSrv = srvs[10]; gc.deformSrv = srvs[11];
            gc.trailSrv = srvs[13];   // t13 云轨迹场 (#2663)
            gc.trailRadSrv = srvs[14];   // t14 笔迹半径记录场 (#2730)
            gc.waterLutSrv = srvs[15];   // t15 水线LUT (#2795)
            gc.cloudShadSrv = srvs[16];   // t16 云影LUT (#2795)
            gc.radLutSrv = srvs[17];      // t17 天空辐射LUT (#2795)
            gc.sampClamp = s_samp; gc.sampWrap = dx11worley::wrapSamp();
            gc.w = s_lowW; gc.h = s_lowH;   // 低RT (draw用当前绑定=低RTV)
            gc.rtv = s_lowRtv;              // #2406 目标RT=低RT (DSV随gc.w/h匹配)
            gc.wireframe = p.oceanWireframe;
            dx11oceangrid::draw(gc);
        }
        // 上采样回主RT: CB=主RT像素单位(i.pos.xy主RT坐标→mask判定),
        // t1=mask t11=deform t12=低RT输出 (deformOn>0.5时t11被采样须实绑)
        ID3D11ShaderResourceView* upSrvs[13] = {};
        upSrvs[1] = srvs[1];
        upSrvs[11] = srvs[11];
        upSrvs[12] = s_lowSrv;
        drawQuad(rtv, g_dx11.width, g_dx11.height, s_psUp, upSrvs, 13,
                 &cb, sizeof(cb), sbX, sbY, sbW, sbH);
    } else {
        // (#2804) 全屏 quad 早退域差集 scissor: 网格在场时, ps_ocean 在内缩
        // 方形 [-r+60kW, r-60kW]² 内全部早退(输出=原图采样, 主RT已=pfx恢复
        // 的底图 → 不写=同输出, 数学等价)。该域投影屏幕 AABB 从绘制域差除,
        // 早退像素的 mask/双采样+ray ALU (~40%屏) 整段跳过。
        // 物理xz→屏幕px: 虚拟相机(0,camH,0) 正向投影 (skImageUVToRay 逆)
        // + 图片UV→屏幕 (uvPx 同式)。
        int psRects[4][4];   // 差集矩形(x,y,w,h)
        int psRectN = 1;
        psRects[0][0] = sbX; psRects[0][1] = sbY;
        psRects[0][2] = sbW; psRects[0][3] = sbH;
        if (gridDraw && sbW > 0) {
            const float kW = cb.camHeight / 4.5f;   // 与 shader 同源 (camH已下限钳)
            const float rIn = cb.gridRadius - 60.0f * kW;
            if (rIn > 1.0f) {
                const float fovH = proj::fovFromVFov(cb.fovV, cb.aspect);
                // 物理角点 → 图片UV → 屏幕px
                auto xzPx = [&](float x, float z, float& ox, float& oy) {
                    float dx = x, dy = -cb.camHeight, dz = z;   // P - C
                    float L = sqrtf(dx * dx + dy * dy + dz * dz);
                    dx /= L; dy /= L; dz /= L;
                    float yaw = atan2f(dx, dz);
                    float pitch = asinf((std::max)(-1.0f, (std::min)(1.0f, dy)));
                    float u = 0.5f + yaw / fovH;
                    float v = cb.horizonV - pitch / cb.fovV;
                    // 图片UV → 屏幕px (与 ps_ocean pixelToImageUV/bbox uvPx 同式)
                    float mx = (u - 0.5f) * xf.dw, my = (v - 0.5f) * xf.dh;
                    ox = xf.cx + mx * xf.cosR - my * xf.sinR;
                    oy = xf.cy + mx * xf.sinR + my * xf.cosR;
                };
                // 内缩方形8采样点(4角+4边中点, 曲线投影凸包保守)求AABB
                float ax0 = 1e30f, ax1 = -1e30f, ay0 = 1e30f, ay1 = -1e30f;
                const float kSmp[8][2] = {
                    { -1, -1 }, { 1, -1 }, { -1, 1 }, { 1, 1 },
                    { 0, -1 }, { 0, 1 }, { -1, 0 }, { 1, 0 } };
                for (auto& s : kSmp) {
                    float px2, py2;
                    xzPx(s[0] * rIn, s[1] * rIn, px2, py2);
                    ax0 = (std::min)(ax0, px2); ax1 = (std::max)(ax1, px2);
                    ay0 = (std::min)(ay0, py2); ay1 = (std::max)(ay1, py2);
                }
                // 外扩8px余量(投影二次曲线凸包/AABB比真实域大, 只多不少方向安全:
                // 差除域偏小=多画早退像素无害; 偏大会裁掉外圈过渡带=gFade黑带)
                // — AABB ⊇ 投影域(凸性), 外扩后仍 ⊇, 裁掉的必是早退像素
                int gx0 = (std::max)((int)floorf(ax0) - 8, 0);
                int gy0 = (std::max)((int)floorf(ay0) - 8, 0);
                int gx1 = (std::min)((int)ceilf(ax1) + 8, (int)g_dx11.width);
                int gy1 = (std::min)((int)ceilf(ay1) + 8, (int)g_dx11.height);
                // bbox − gridAABB 差集 (≤4矩形: 上/下/左/右环)
                int bx0 = sbX, by0 = sbY, bx1 = sbX + sbW, by1 = sbY + sbH;
                int hx0 = (std::max)(gx0, bx0), hy0 = (std::max)(gy0, by0);
                int hx1 = (std::min)(gx1, bx1), hy1 = (std::min)(gy1, by1);
                if (hx1 > hx0 && hy1 > hy0) {
                    psRectN = 0;
                    const int ring[4][4] = {
                        { bx0, by0, bx1, hy0 }, { bx0, hy1, bx1, by1 },
                        { bx0, hy0, hx0, hy1 }, { hx1, hy0, bx1, hy1 } };
                    for (auto& r : ring) {
                        if (r[2] > r[0] && r[3] > r[1]) {
                            psRects[psRectN][0] = r[0];
                            psRects[psRectN][1] = r[1];
                            psRects[psRectN][2] = r[2] - r[0];
                            psRects[psRectN][3] = r[3] - r[1];
                            psRectN++;
                        }
                    }
                    if (psRectN == 0) psRectN = 0;   // 差集空=全早退(不画)
                }
            }
        }
        // 差集矩形逐块绘制 (quad VS 三角便宜; 空差集=整pass跳过)
        for (int r = 0; r < psRectN; r++) {
            drawQuad(rtv, g_dx11.width, g_dx11.height, s_ps, srvs, 18, &cb,
                     sizeof(cb), psRects[r][0], psRects[r][1],
                     psRects[r][2], psRects[r][3]);
        }

        // ── #2180 3D 网格几何 pass (风主钦定方案B): 真·顶点位移波面 ──
        // 全屏 pass 先画 (内圈 gridOn 像素早退写底图), 网格后画 alpha blend
        // 覆盖上去 (srvs/cb 此刻全为实际资源, draw 内部自绑全槽+恢复入态)
        if (gridDraw) {
            dx11oceangrid::DrawCtx gc;
            gc.cbData = &cb; gc.cbSize = sizeof(cb);
            gc.sceneSrv = srvs[0]; gc.maskSrv = srvs[1]; gc.rippleSrv = srvs[2];
            gc.obstSrv = srvs[3]; gc.histSrv = srvs[4]; gc.partSrv = srvs[5];
            gc.worleySrv = srvs[6]; gc.dispSrv = srvs[7]; gc.normSrv = srvs[8];
            gc.skyMaskSrv = srvs[9];
            gc.shoreSrv = srvs[10];   // t10 岸距离场 (#10150 岸坡物理)
            gc.deformSrv = srvs[11];  // t11 布料变形场 (#2191)
            gc.trailSrv = srvs[13];   // t13 云轨迹场 (#2663)
            gc.trailRadSrv = srvs[14];   // t14 笔迹半径记录场 (#2730)
            gc.waterLutSrv = srvs[15];   // t15 水线LUT (#2795)
            gc.cloudShadSrv = srvs[16];   // t16 云影LUT (#2795)
            gc.radLutSrv = srvs[17];      // t17 天空辐射LUT (#2795)
            gc.sampClamp = s_samp; gc.sampWrap = dx11worley::wrapSamp();
            gc.w = g_dx11.width; gc.h = g_dx11.height;
            gc.wireframe = p.oceanWireframe;   // #2180 风主令: mesh线框叠加
            dx11oceangrid::draw(gc);
        }
    }

    // ── #10284 波面信息图 (图片UV域任意2D点→真实波高/浮力方向/流速) ──
    // 复用本帧 CB/srvs 全链; 失败静默 (消费端见 null 回退)
    // #2795 空载门控: 消费者=粒子浮力(#10284), 无存活粒子时跳过
    // (main 每帧注入 s_surfWanted; surfmap 保留旧内容无害——无采样者)
    gpuprof::mark("ocps");    // #2281 细分: 海面PS+网格+上采样
    if (s_surfWanted && s_psSurface && s_surfRtv && s_surfSrv)
        drawQuad(s_surfRtv, kSurfMapRes, kSurfMapRes, s_psSurface, srvs, 18,
                 &cb, sizeof(cb));

    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width;
    vp.Height = (float)g_dx11.height;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    // (#2563) 海面(psUp scissor/全分辨率 quad/网格 gridDraw)写主 RT —
    // (#2795) 原 dirtyAll→下一消费者 srv() 全屏 4K CopyResource 重建
    // (~0.1ms+/帧, sway/orn 每帧消费)。海面绘制域=水 mask bbox (scissor
    // 同源) + 64px 边距 (网格位移/浪峰外溢余量) — 立即 bbox 拷贝, 后续
    // srv() 零重建。midLowRes 低RT路径写低RT非主RT, 保守维持全屏失效。
    if (!midLowRes && sbW > 0 && sbH > 0) {
        const int m = 128;   // 网格位移/浪峰/线框外溢余量
        int dx0 = (std::max)(0, sbX - m), dy0 = (std::max)(0, sbY - m);
        int dx1 = (std::min)(g_dx11.width, sbX + sbW + m);
        int dy1 = (std::min)(g_dx11.height, sbY + sbH + m);
        int rect[4] = {dx0, dy0, dx1, dy1};   // scenesnap 协议 {x0,y0,x1,y1}
        scenesnap::dirty(rect);
    } else {
        scenesnap::dirtyAll();
    }
    // (#3443) 静态/节能档启用期: 帧尾捕获区域缓存(供后续非触发帧回放)。
    // FFT就绪(fftOn)即捕获(泡沫已warmupFoam快进成熟), 海洋渲染完整即冻结。
    if (dynmode::oceanSkyGated() && fftOn) ocFrozenCapture(xf);
}

void setParticleOverlay(void* srv, bool flipY,
                        int ox, int oy, int ow, int oh) {   // #9657
    s_partSrv = (ID3D11ShaderResourceView*)srv;
    s_partFlip = flipY;
    s_partOX = ox; s_partOY = oy; s_partOW = ow; s_partOH = oh;
}

void setSurfaceInfoWanted(bool wanted) {   // #2795 粒子浮力空载门控
    s_surfWanted = wanted;
}

void* surfaceInfoSrv() {   // #10284 波面信息图
    return (s_psSurface && s_surfSrv) ? s_surfSrv : nullptr;
}

float oceanHorizonV() {   // #10287 浮叶贴面锚 (与渲染水面同源)
    return s_oceanHorizonCur;
}

void* radLutSrv() {   // #2795 天空辐射LUT (ps_sky 大气基底查表)
    return s_radLutSrv;
}

void shutdown() {
    dx11oceanfft::shutdown();   // #2100 FFT 波场资源
    dx11oceangrid::shutdown();  // #2180 网格几何 pass 资源
    SAFE_RELEASE(s_histSrv);
    SAFE_RELEASE(s_histTex);
    s_histW = s_histH = 0;
    SAFE_RELEASE(s_vs);
    SAFE_RELEASE(s_ps);
    SAFE_RELEASE(s_psUp);
    SAFE_RELEASE(s_lowSrv);
    SAFE_RELEASE(s_lowRtv);
    SAFE_RELEASE(s_lowTex);
    s_lowW = s_lowH = 0;
    SAFE_RELEASE(s_psWaterLut);   // #2795 水线LUT
    SAFE_RELEASE(s_waterLutSrv);
    SAFE_RELEASE(s_waterLutRtv);
    SAFE_RELEASE(s_waterLutTex);
    SAFE_RELEASE(s_psCloudShadLut);   // #2795 云影LUT
    SAFE_RELEASE(s_cloudShadSrv);
    SAFE_RELEASE(s_cloudShadRtv);
    SAFE_RELEASE(s_cloudShadTex);
    SAFE_RELEASE(s_psSurface);
    SAFE_RELEASE(s_surfSrv);
    SAFE_RELEASE(s_surfRtv);
    SAFE_RELEASE(s_surfTex);
    SAFE_RELEASE(s_cb);
    SAFE_RELEASE(s_samp);
    SAFE_RELEASE(s_sampMask);
    SAFE_RELEASE(s_rs);
    SAFE_RELEASE(s_rsScissor);   // #2281 P6
    SAFE_RELEASE(s_ocTex);   // (#3443) 静帧区域缓存
    s_ocW = s_ocH = 0;
    s_ocValid = false;
    s_ocMaskSig = 0;
    SAFE_RELEASE(s_dss);
    SAFE_RELEASE(s_bs);
    s_shaderGen = -1;
}

} // namespace dx11ocean

