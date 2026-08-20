// ============================================================================
// DX11 图片区域水波 — jquery.ripples 算法 (MIT)
// https://github.com/sirxemic/jquery.ripples
//
// 坐标约定 (D3D 原生, 禁止混用 WebGL 底左):
//   高度场 = 图片 UV [0,1]² (与线框 / 水面 mask 同一空间)
//   屏幕像素经 ImageMap ↔ 图片 UV; 平移缩放不破坏波纹相对图片位置
// ============================================================================
#ifdef FCC_USE_DX11

#include "dx11_ripples.h"
#include "dx11_context.h"
#include "fx_curve_mask.h"
#include "particle_system.h"
#include "particle_ui.h"
#include "platform_time.h"
#include "viewer.h"
#include "log.h"

#include <cmath>
#include <cstring>
#include <cstddef>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <vector>
#include <algorithm>
#include <d3dcompiler.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

extern HWND g_hwnd;
extern ViewerState g_viewer;

namespace dx11ripples {
namespace {

// #1591: %TEMP%\fcc_ripple_trace.txt 仅在日志开启时写（--debug/--log/--test-all/--auto-test），
// 用于对照鼠标 vs 落点。默认不创建任何文件。
FILE* diagFile() {
    static FILE* f = nullptr;
    static bool tried = false;
    if (tried) return f;
    tried = true;
    if (!logDebugEnabled()) return nullptr; // 默认关闭: 不写任何诊断文件
    char tmp[MAX_PATH] = {};
    DWORD n = GetTempPathA(sizeof(tmp), tmp);
    if (n == 0 || n >= sizeof(tmp)) return nullptr;
    char path[MAX_PATH] = {};
    snprintf(path, sizeof(path), "%sfcc_ripple_trace.txt", tmp);
    f = fopen(path, "w"); // 每次进程覆盖, 方便看本轮
    if (f) {
        fprintf(f,
            "# fcc ripple coord trace\n"
            "# mouse: screen/client/dx/lastMouse\n"
            "# drop:  inputPx -> dropUV -> backPx (UV反算像素) | renderUV@mouse (采样点)\n"
            "# 若 inputPx≈backPx 且 dropUV≈renderUV 则落点数学自洽, 视觉错位在别处\n"
            "# path=%s\n", path);
        fflush(f);
        OutputDebugStringA(path);
        OutputDebugStringA("\n");
    }
    return f;
}

void diagLog(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    FILE* f = diagFile();
    if (f) {
        fputs(buf, f);
        fflush(f);
    }
    OutputDebugStringA(buf);
    dbgPrint("%s", buf);
}

// 图片显示矩形 (DX 像素) — 与 fxcurvemask / 线框 overlay 同一公式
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

bool screenToImageUV(const ImageXform& m, float px, float py, float& u, float& v) {
    float dx = px - m.cx, dy = py - m.cy;
    float lx = m.cosR * dx + m.sinR * dy;
    float ly = -m.sinR * dx + m.cosR * dy;
    u = lx / m.dw + 0.5f;
    v = ly / m.dh + 0.5f;
    return u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f;
}

// 图片 UV → 高度场 UV: 各向异性映射, 波纹在HF纹理空间圆形传播→屏幕圆形
// 竖图(dw<dh): hu=u*aspect, hv=v (压缩U, HF用[0,aspect]×[0,1])
// 横图(dw>dh): hu=u, hv=v/aspect (压缩V, HF用[0,1]×[0,1/aspect])
// aspect=dw/dh, 始终≤1的因子乘到较短方向
void imageUVToHf(float iu, float iv, float dw, float dh, float persp,
                 float& u, float& v) {
    (void)persp;
    float asp = (std::max)(dw, 1e-4f) / (std::max)(dh, 1e-4f);
    if (asp < 1.0f) { u = iu * asp; v = iv; }
    else            { u = iu;       v = iv / asp; }
}

// 高度场/全屏 quad: UV(0,0)=左上 (= D3D 纹理 V=0)
static const char* kVSTopLeft = R"(
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VS_OUT main(uint vid : SV_VertexID) {
    VS_OUT o;
    float2 p[4] = { float2(-1,-1), float2(+1,-1), float2(-1,+1), float2(+1,+1) };
    float2 u[4] = { float2(0,1), float2(1,1), float2(0,0), float2(1,0) };
    o.pos = float4(p[vid], 0, 1);
    o.uv = u[vid];
    return o;
}
)";

// dropUV/radiusXY 已是高度场 UV; 椭圆半径实现透视扁波 (禁止再 center*0.5+0.5)
static const char* kPSDrop = R"(
cbuffer CB : register(b0) {
    float2 dropUV;
    float radiusX;
    float radiusY;
    float strength;
    float3 _pad;
};
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    float4 info = tex.Sample(samp, i.uv);
    float2 r = max(float2(radiusX, radiusY), float2(1e-5, 1e-5));
    // 负高斯凹陷: 模拟水滴冲击产生的瞬时凹陷 (而非驻波圆顶)
    // 消除驻波振荡: cos_dome振荡36次→多环; gauss(sigma=1.0)振荡=1→单环
    // 消除模糊: sigma=0.5在nd=3处仍有1.1%残留→全图微折射→模糊; sigma=1.0在nd=3处仅0.01%→自然衰减→不模糊
    // sigma必须=1.0: sigma≥2在R_texel=2时avg/h<0.56→过冲→驻波振荡回归; sigma<1远处残留→模糊
    // 数值仿真: avg/h>0.72时不产生过冲振荡 (sigma=1.0→avg/h=0.744)
    float nd = length((dropUV - i.uv) / r);   // 归一化距离 (0=中心, 1=名义半径)
    float drop = -exp(-1.0 * nd * nd);         // 负高斯(sigma=1.0): 中心=-1, nd=3处≈0
    info.r += drop * strength;
    return info;
}
)";

static const char* kPSUpdate = R"(
cbuffer CB : register(b0) {
    float2 delta;       // delta.x=X步长, delta.y=Y步长 (各向异性: p=1时 deltaY=8*deltaX → 波纹8:1)
    float damp;
    float _pad;
};
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    float4 info = tex.Sample(samp, i.uv);
    float2 dx = float2(delta.x, 0);
    float2 dy = float2(0, delta.y);

    // 9-point isotropic stencil (Mehrstellenverfahren):
    //   cardinal(N,S,E,W) weight 4/20=0.20 each; diagonal(NE,NW,SE,SW) weight 1/20=0.05 each
    //   总和 4×0.20 + 4×0.05 = 1.0 → 正确归一化
    //   对角采样打破方形网格各向异性 → 点脉冲也呈圆形扩散 (非菱形/棋盘)
    float cardinal = (
        tex.Sample(samp, i.uv - dx).r +
        tex.Sample(samp, i.uv - dy).r +
        tex.Sample(samp, i.uv + dx).r +
        tex.Sample(samp, i.uv + dy).r
    );
    float diagonal = (
        tex.Sample(samp, i.uv - dx - dy).r +
        tex.Sample(samp, i.uv + dx - dy).r +
        tex.Sample(samp, i.uv - dx + dy).r +
        tex.Sample(samp, i.uv + dx + dy).r
    );
    float average = (4.0 * cardinal + diagonal) / 20.0;

    info.g += (average - info.r) * 2.0;
    info.g *= damp;
    info.r += info.g;
    return info;
}
)";

// 高度场 = 图片 UV; 屏幕像素 → 图片 UV 后采样/折射
static const char* kPSRender = R"(
cbuffer CB : register(b0) {
    float2 delta;
    float2 containerRatio;
    float perturbance;
    float useMask;
    float2 imageCenter;
    float2 imageDisp;
    float2 cosSin;
    float perspective;
    float aspect;
    float2 screenSize;
    // 光照参数
    float2 lightDir;    // 光源 2D 方向 (已归一化), 来自 roll/pitch
    float lightStr;     // 光照强度 0~2
    float ambientCoef;  // 环境光系数 0~2
    float ambientLum;   // 全图平均亮度 0~1
    float3 _lightPad;
};
Texture2D sceneTex : register(t0);
Texture2D ripplesTex : register(t1);
Texture2D maskTex : register(t2);
SamplerState samp : register(s0);
SamplerState sampMask : register(s1);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
static const float PI = 3.141592653589793;

// 图片UV → 高度场UV: 各向异性映射, HF圆形传播→屏幕圆形
// asp<1(竖图): hu=u*asp, hv=v; asp>1(横图): hu=u, hv=v/asp
// dHyDsy = 1/stretch: 透视Y方向法线采样步长
float2 imageToHf(float2 s, float p, float asp,
                 out float tNear, out float rowHalf, out float dHyDsy, out float xMap) {
    float stretch = lerp(1.0, 8.0, p);
    tNear = s.y; rowHalf = 0.5; dHyDsy = 1.0 / stretch;
    if (asp < 1.0) { xMap = asp; return float2(s.x * asp, s.y); }
    else           { xMap = 1.0; dHyDsy /= asp; return float2(s.x, s.y / asp); }
}

float2 pixelToImageUV(float2 px) {
    float2 d = px - imageCenter;
    float lx = cosSin.x * d.x + cosSin.y * d.y;
    float ly = -cosSin.y * d.x + cosSin.x * d.y;
    return float2(lx / max(imageDisp.x, 1e-3) + 0.5,
                  ly / max(imageDisp.y, 1e-3) + 0.5);
}

float2 imageUVToScreenUV(float2 iuv) {
    float2 local = (iuv - 0.5) * imageDisp;
    float2 sp = imageCenter + float2(
        cosSin.x * local.x - cosSin.y * local.y,
        cosSin.y * local.x + cosSin.x * local.y);
    return sp / max(screenSize, float2(1, 1));
}

float4 main(PS_IN i) : SV_Target {
    float4 plain = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return plain;

    float m = 1.0;
    if (useMask > 0.5) {
        m = maskTex.Sample(sampMask, iuv).r;
        if (m < 0.25) return plain;
    }

    float p = saturate(perspective);
    float asp = max(aspect, 1e-4);
    float tNear = iuv.y, rowHalf = 0.5, dHyDsy = 1.0, xMap = 1.0;
    float2 hf = imageToHf(iuv, p, asp, tNear, rowHalf, dHyDsy, xMap);

    float2 ripplesCoord = saturate(hf);
    float2 dUx = float2(delta.x * xMap, 0);
    float2 dUy = float2(0, delta.y * max(dHyDsy, 1e-4));
    float height = ripplesTex.Sample(samp, ripplesCoord).r;
    float heightX = ripplesTex.Sample(samp, ripplesCoord + dUx).r;
    float heightY = ripplesTex.Sample(samp, ripplesCoord + dUy).r;
    float3 dxv = float3(delta.x * xMap, heightX - height, 0);
    float3 dyv = float3(0, heightY - height, delta.y * max(dHyDsy, 1e-4));
    float3 nrm = cross(dyv, dxv);
    float nlen = length(nrm);
    float2 offset = (nlen > 1e-8) ? (-nrm.xz / nlen) : float2(0, 0);
    // offset 在高度场空间, 转回图片UV空间
    if (asp < 1.0) offset.x /= max(asp, 1e-4);   // 竖图: hu=u*asp → du=dhu/asp
    else           offset.y *= asp;                // 横图: hv=v/asp → dv=dhv*asp
    offset *= lerp(1.0, lerp(0.30, 1.25, tNear), p);
    // 高度衰减: 触发点越高(顶部 iuv.y→1) 折射位移越弱
    // 系数 = 1 - (透视 * 高度), 高度 = 1 - iuv.y ∈ [0,1]
    // 必须在渲染着色器中衰减: dropAtImageUV 衰减 strength 无效(法线归一化抹掉强度差异)
    {
        float ht = 1.0 - iuv.y;  // 图片空间高度: 0=底部, 1=顶部
        float hCoef = 1.0 - p * ht;
        hCoef = max(hCoef, 0.1);  // 不完全归零
        offset *= hCoef;
    }
    // 高光: 受光照方向/强度/环境光系数/全图亮度综合影响
    // 基准标定: lightStr=1, ambientCoef=1, ambientLum=0.5 → specScale=1.0 (当前效果)
    // 光照方向: 使用 lightDir (来自 roll/pitch), offset 是水面法线偏移
    float specDot = max(0.0, dot(offset, lightDir));
    float specular = pow(specDot, 4.0) * lerp(1.0, 0.40, p);
    // 高光强度 = 光照强度 × 环境抑制系数
    // 环境越亮(ambientCoef高、全图亮度高)→高光对比度低→高光减弱
    // 基准: lightStr=1, ambientCoef=1, ambientLum=0.5 → scale=1.0
    // ambientFactor = 1 / (1 + ambientCoef*ambientLum): 基准时=1/(1+0.5)=0.667
    // 补偿: ×1.5 使基准=1.0; ambientCoef=0或ambientLum=0时→1.5(增强); 两者都高时→减弱
    float ambientFactor = 1.5f / (1.0f + ambientCoef * ambientLum);
    specular *= lightStr * ambientFactor;

    float2 iuv2 = iuv + offset * perturbance;
    float4 bg = plain;
    bool sampleOk = all(iuv2 >= 0.0) && all(iuv2 <= 1.0);
    float m2 = 1.0;
    if (sampleOk && useMask > 0.5) {
        m2 = maskTex.Sample(sampMask, iuv2).r;
        sampleOk = m2 >= 0.25;
    }
    if (sampleOk)
        bg = sceneTex.Sample(samp, saturate(imageUVToScreenUV(iuv2)));

    float4 warped = float4(bg.rgb + specular * bg.a, bg.a);
    return lerp(plain, warped, m);
}
)";

struct CBDrop {
    float dropUV[2];
    float radiusX;
    float radiusY;
    float strength;
    float pad[3];
};
struct CBUpdate { float delta[2]; float damp; float pad; };
struct CBRender {
    float delta[2];
    float containerRatio[2];
    float perturbance;
    float useMask;
    float imageCenter[2];
    float imageDisp[2];
    float cosSin[2];
    float perspective; // offset 48 — 须与 HLSL cb0[3].x 一致
    float aspect;      // offset 52
    float screenSize[2]; // offset 56 — DX 背板宽高
    // 光照参数 (offset 64)
    float lightDirX;   // 光源方向 X 分量 (已在 CPU 端从 roll/pitch 计算)
    float lightDirY;   // 光源方向 Y 分量
    float lightStr;    // 光照强度 0~2
    float ambientCoef; // 环境光系数 0~2
    float ambientLum;  // 全图平均亮度 0~1
    float _pad[3];     // 对齐到 16 字节边界
};
static_assert(sizeof(CBRender) == 96, "CBRender must be 96 bytes for DX11 cbuffer");
static_assert(offsetof(CBRender, perspective) == 48, "perspective @48");
static_assert(offsetof(CBRender, aspect) == 52, "aspect @52");
static_assert(offsetof(CBRender, screenSize) == 56, "screenSize @56");

ID3D11VertexShader* s_vs = nullptr;
ID3D11PixelShader* s_psDrop = nullptr;
ID3D11PixelShader* s_psUpdate = nullptr;
ID3D11PixelShader* s_psRender = nullptr;
ID3D11Buffer* s_cb = nullptr;
ID3D11SamplerState* s_samp = nullptr;
ID3D11SamplerState* s_sampMask = nullptr;
ID3D11RasterizerState* s_rs = nullptr;
ID3D11DepthStencilState* s_dss = nullptr;
ID3D11BlendState* s_bsOpaque = nullptr;

ID3D11Texture2D* s_heightTex[2] = {};
ID3D11RenderTargetView* s_heightRtv[2] = {};
ID3D11ShaderResourceView* s_heightSrv[2] = {};
ID3D11Texture2D* s_heightStaging = nullptr;
int s_write = 0, s_read = 1;
int s_res = 256;
int s_dropDiagLeft = 30; // 前 N 次落点做 GPU 峰值回读

ID3D11Texture2D* s_sceneTex = nullptr;
ID3D11ShaderResourceView* s_sceneSrv = nullptr;
int s_sceneW = 0, s_sceneH = 0;

float s_prevX = -1, s_prevY = -1;
bool s_prevDown = false;
bool s_inited = false;
int s_shaderGen = 0;
static constexpr int kShaderGen = 32;

// 轨迹平滑 / 落点 — 图片 UV 空间
float s_smU = -1, s_smV = -1;
bool s_smValid = false;
float s_dropU = -1, s_dropV = -1;

struct PendingDrop {
    float u, v, radiusPx, strength;
    int maskSlot; // (int)fxcurvemask::Slot; 采样时的 mask, 用于落点复核
    double triggerTime = 0.0; // 绝对时间戳: 到此时刻才触发 (0=立即)
    bool skipPerspFade = false; // 声场模式: 跳过透视高度衰减
};
std::vector<PendingDrop> s_pendingDrops;

double s_simAccum = 0.0;
double s_simLastTime = 0.0;
float s_subStepFrac = 0.0f; // waveSpeed>1 子步分数累加 (时间平均精确控速)
static constexpr double kSimHz = 60.0;
static constexpr double kSimDt = 1.0 / kSimHz;
static constexpr float kMoveStrength = 0.02f;
static constexpr float kClickStrength = 0.14f;

float s_perspective = 0.0f;
float s_waveSpeed = 1.0f;

// ── 软重置状态 ──
// 切歌等场景: 临时强制 damp 衰减以快速消散水波高度场
bool s_softResetActive = false;
double s_softResetDeadline = 0.0;   // 平台时间戳: 超过则停止
float s_softResetDamp = 0.92f;      // 软重置期间使用的 damp 值

bool compilePS(const char* src, ID3D11PixelShader** out) {
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShader(src, "main", "ps_5_0", &blob) || !blob) return false;
    HRESULT hr = g_dx11.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out);
    blob->Release();
    return SUCCEEDED(hr) && *out;
}

void releaseShaders() {
    SAFE_RELEASE(s_psRender);
    SAFE_RELEASE(s_psUpdate);
    SAFE_RELEASE(s_psDrop);
    SAFE_RELEASE(s_vs);
    SAFE_RELEASE(s_cb);
    SAFE_RELEASE(s_sampMask);
    SAFE_RELEASE(s_samp);
    SAFE_RELEASE(s_rs);
    SAFE_RELEASE(s_dss);
    SAFE_RELEASE(s_bsOpaque);
    s_inited = false;
}

int precompileShadersImpl() {
    struct Item { const char* src; const char* target; };
    const Item items[] = {
        {kVSTopLeft, "vs_5_0"},
        {kPSDrop, "ps_5_0"},
        {kPSUpdate, "ps_5_0"},
        {kPSRender, "ps_5_0"},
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

bool ensureShaders() {
    if (s_vs && s_psRender && s_psDrop && s_psUpdate && s_shaderGen == kShaderGen)
        return true;
    releaseShaders();
    s_shaderGen = kShaderGen;

    ID3DBlob* vsBlob = nullptr;
    if (!dx11CompileShader(kVSTopLeft, "main", "vs_5_0", &vsBlob) || !vsBlob) return false;
    g_dx11.device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &s_vs);
    vsBlob->Release();
    if (!s_vs) return false;
    if (!compilePS(kPSDrop, &s_psDrop)) return false;
    if (!compilePS(kPSUpdate, &s_psUpdate)) return false;
    if (!compilePS(kPSRender, &s_psRender)) return false;

    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 96; // CBRender (含光照参数)
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(g_dx11.device->CreateBuffer(&cbd, nullptr, &s_cb))) return false;

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    g_dx11.device->CreateSamplerState(&sd, &s_samp);

    D3D11_SAMPLER_DESC sdMask = {};
    sdMask.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; // 柔边 mask 需线性采样
    sdMask.AddressU = sdMask.AddressV = sdMask.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    g_dx11.device->CreateSamplerState(&sdMask, &s_sampMask);

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    g_dx11.device->CreateRasterizerState(&rd, &s_rs);

    D3D11_DEPTH_STENCIL_DESC dd = {};
    dd.DepthEnable = FALSE;
    g_dx11.device->CreateDepthStencilState(&dd, &s_dss);

    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    g_dx11.device->CreateBlendState(&bd, &s_bsOpaque);

    s_inited = true;
    return true;
}

void destroyHeight() {
    for (int i = 0; i < 2; i++) {
        SAFE_RELEASE(s_heightSrv[i]);
        SAFE_RELEASE(s_heightRtv[i]);
        SAFE_RELEASE(s_heightTex[i]);
    }
    SAFE_RELEASE(s_heightStaging);
}

bool ensureHeight(int res) {
    if (s_heightTex[0] && s_res == res) return true;
    destroyHeight();
    s_res = res;
    for (int i = 0; i < 2; i++) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = td.Height = (UINT)res;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_heightTex[i]))) return false;
        g_dx11.device->CreateRenderTargetView(s_heightTex[i], nullptr, &s_heightRtv[i]);
        g_dx11.device->CreateShaderResourceView(s_heightTex[i], nullptr, &s_heightSrv[i]);
        float clear[4] = {0, 0, 0, 0};
        g_dx11.context->ClearRenderTargetView(s_heightRtv[i], clear);
    }
    {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = td.Height = (UINT)res;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        g_dx11.device->CreateTexture2D(&td, nullptr, &s_heightStaging);
    }
    s_write = 0;
    s_read = 1;
    return s_heightRtv[0] && s_heightSrv[0];
}

// 回读高度场峰值 → 屏幕像素, 验证 GPU 落点是否跟鼠标一致
void logGpuPeak(float expectX, float expectY, float elW, float elH, float expectU, float expectV) {
    if (!s_heightStaging || !s_heightTex[s_read]) return;
    g_dx11.context->CopyResource(s_heightStaging, s_heightTex[s_read]);
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(g_dx11.context->Map(s_heightStaging, 0, D3D11_MAP_READ, 0, &mapped))) return;
    const float* row0 = (const float*)mapped.pData;
    (void)row0;
    int bestX = 0, bestY = 0;
    float best = -1e30f;
    for (int y = 0; y < s_res; y++) {
        const float* row = (const float*)((const char*)mapped.pData + y * mapped.RowPitch);
        for (int x = 0; x < s_res; x++) {
            float h = row[x * 4]; // R = height
            if (h > best) { best = h; bestX = x; bestY = y; }
        }
    }
    g_dx11.context->Unmap(s_heightStaging, 0);
    float gpuU = ((float)bestX + 0.5f) / (float)s_res;
    float gpuV = ((float)bestY + 0.5f) / (float)s_res;
    (void)elW; (void)elH; (void)expectX; (void)expectY;
    diagLog(
        "GPUPEAK texel=(%d,%d) h=%.5f gpuUV=(%.4f,%.4f) expectUV=(%.4f,%.4f) "
        "duv=(%.4f,%.4f)\n",
        bestX, bestY, best, gpuU, gpuV, expectU, expectV,
        gpuU - expectU, gpuV - expectV);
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
            g_dx11.context->ResolveSubresource(s_sceneTex, 0, g_dx11.msaaTex, 0, DXGI_FORMAT_B8G8R8A8_UNORM);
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

void drawQuadTo(ID3D11RenderTargetView* rtv, int vpW, int vpH,
                ID3D11PixelShader* ps,
                ID3D11ShaderResourceView* srv0,
                ID3D11ShaderResourceView* srv1,
                ID3D11ShaderResourceView* srv2,
                const void* cbData, size_t cbSize) {
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)vpW;
    vp.Height = (float)vpH;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    g_dx11.context->OMSetBlendState(s_bsOpaque, nullptr, 0xffffffff);
    g_dx11.context->OMSetDepthStencilState(s_dss, 0);
    g_dx11.context->RSSetState(s_rs);
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_dx11.context->VSSetShader(s_vs, nullptr, 0);
    g_dx11.context->PSSetShader(ps, nullptr, 0);
    ID3D11SamplerState* samps[2] = { s_samp, s_sampMask ? s_sampMask : s_samp };
    g_dx11.context->PSSetSamplers(0, 2, samps);

    D3D11_MAPPED_SUBRESOURCE mapped;
    if (SUCCEEDED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        memcpy(mapped.pData, cbData, cbSize);
        g_dx11.context->Unmap(s_cb, 0);
    }
    g_dx11.context->PSSetConstantBuffers(0, 1, &s_cb);

    ID3D11ShaderResourceView* srvs[3] = { srv0, srv1, srv2 };
    g_dx11.context->PSSetShaderResources(0, 3, srvs);
    g_dx11.context->Draw(4, 0);

    ID3D11ShaderResourceView* nullSrv[3] = {};
    g_dx11.context->PSSetShaderResources(0, 3, nullSrv);
}

void dropAtImageUV(float iu, float iv, float dw, float dh,
                     float radiusPx, float strength, const char* kind,
                     bool skipPerspFade) {
    if (dw < 1.0f || dh < 1.0f) return;
    if (iu < 0.0f || iu > 1.0f || iv < 0.0f || iv > 1.0f) return;
    const bool quiet = (kind && kind[0] == 'b' && kind[1] == 'a' &&
                        kind[2] == 's' && kind[3] == 's');

    // 透视高度衰减: 触发点越高(顶部 v→0) 半径和强度越小
    // 系数 = 1 - (透视特效 * 高度), 高度 = 1 - v ∈ [0,1]
    // 声场模式 (skipPerspFade) 跳过此衰减: 中高频定位在水面顶部不应被削弱
    const float p = (std::max)(0.0f, (std::min)(1.0f, s_perspective));
    const float height = 1.0f - iv;
    float hCoef = skipPerspFade ? 1.0f : (1.0f - p * height);
    if (hCoef < 0.1f) hCoef = 0.1f;  // 不完全归零: 避免视觉断层
    radiusPx *= hCoef;
    strength *= hCoef;

    float L = (std::max)(dw, dh);
    float radiusUV = radiusPx / L;
    CBDrop cb = {};
    imageUVToHf(iu, iv, dw, dh, s_perspective, cb.dropUV[0], cb.dropUV[1]);
    // 高度场纹理空间圆形落点: 波纹在HF中各向同性传播→映射回屏幕为圆形
    // perspective扁椭圆由渲染层dHyDsy=1/stretch实现, 不影响HF传播
    // 最小texel半径: 防止亚像素点脉冲 (音乐/雨丝小落点 < 1 texel → 棋盘纹)
    // 保证初始波形覆盖≥2 texel → 平滑圆形而非单texel激活
    const float minRadiusUV = 2.0f / (float)s_res;
    if (radiusUV < minRadiusUV) radiusUV = minRadiusUV;
    cb.radiusX = radiusUV;
    cb.radiusY = radiusUV;
    cb.strength = strength;

    if (!quiet) {
        diagLog(
            "DROP %s iuv=(%.4f,%.4f) hf=(%.4f,%.4f) "
            "rXY=(%.5f,%.5f) "
            "rPx=%.1f str=%.4f\n",
            kind ? kind : "?",
            iu, iv, cb.dropUV[0], cb.dropUV[1],
            cb.radiusX, cb.radiusY,
            radiusPx, strength);
    }
    drawQuadTo(s_heightRtv[s_write], s_res, s_res, s_psDrop,
               s_heightSrv[s_read], nullptr, nullptr, &cb, sizeof(cb));
    std::swap(s_write, s_read);

    if (!quiet && s_dropDiagLeft > 0) {
        s_dropDiagLeft--;
        logGpuPeak(iu * dw, iv * dh, dw, dh, cb.dropUV[0], cb.dropUV[1]);
    }
}

void updateSim(float damp) {
    CBUpdate cb = {};
    float d = 1.0f / (float)s_res;
    float speedScale = (std::min)(s_waveSpeed, 1.0f);
    cb.delta[0] = d * speedScale;
    // delta只控制采样平滑度不改变传播速度(数值验证确认), perspective扁椭圆由渲染层dHyDsy实现
    float stretch = 1.0f + 7.0f * (std::max)(0.0f, (std::min)(1.0f, s_perspective));
    cb.delta[1] = (d / stretch) * speedScale;
    cb.damp = damp;
    drawQuadTo(s_heightRtv[s_write], s_res, s_res, s_psUpdate,
               s_heightSrv[s_read], nullptr, nullptr, &cb, sizeof(cb));
    std::swap(s_write, s_read);
}

void applyRender(float perturbance, float perspective, const ImageXform& xf,
                 const Params& p) {
    CBRender cb = {};
    float d = 1.0f / (float)s_res;
    cb.delta[0] = d;
    cb.delta[1] = d;
    // 高度场已是图片 UV, letterbox 比例恒为 1
    cb.containerRatio[0] = 1.0f;
    cb.containerRatio[1] = 1.0f;
    cb.perturbance = perturbance;
    // 渲染裁剪: 水面优先 (鼠标/水波发射器); 仅地面时用地面
    const bool waterOn = fxcurvemask::active(fxcurvemask::Slot::Ripple);
    const bool groundOn = fxcurvemask::active(fxcurvemask::Slot::Ground);
    const fxcurvemask::Slot renderSlot =
        waterOn ? fxcurvemask::Slot::Ripple : fxcurvemask::Slot::Ground;
    const bool maskOn = waterOn || groundOn;
    cb.useMask = maskOn ? 1.0f : 0.0f;
    cb.imageCenter[0] = xf.cx;
    cb.imageCenter[1] = xf.cy;
    cb.imageDisp[0] = xf.dw;
    cb.imageDisp[1] = xf.dh;
    cb.cosSin[0] = xf.cosR;
    cb.cosSin[1] = xf.sinR;
    cb.perspective = perspective;
    if (cb.perspective < 0.0f) cb.perspective = 0.0f;
    if (cb.perspective > 1.0f) cb.perspective = 1.0f;
    cb.aspect = xf.dw / (std::max)(xf.dh, 1e-4f);
    cb.screenSize[0] = (float)g_dx11.width;
    cb.screenSize[1] = (float)g_dx11.height;

    // 光照参数: 从 roll/pitch 计算 2D 光源方向
    {
        float rollRad = p.lightRoll * 3.14159265358979f / 180.0f;
        float pitchRad = p.lightPitch * 3.14159265358979f / 180.0f;
        // 水平方向投影: cos(roll) 决定 X, sin(roll) 决定 Y
        // 俯仰角影响光源高度: pitch=90°为水平光(最强高光), pitch=0°为顶光(弱高光)
        float pitchFactor = sin(pitchRad);
        cb.lightDirX = cos(rollRad) * pitchFactor;
        cb.lightDirY = sin(rollRad) * pitchFactor;
        // 归一化
        float dlen = sqrt(cb.lightDirX * cb.lightDirX + cb.lightDirY * cb.lightDirY);
        if (dlen > 1e-6f) { cb.lightDirX /= dlen; cb.lightDirY /= dlen; }
        else { cb.lightDirX = -0.6f; cb.lightDirY = 1.0f; } // 回退到原默认
        // 光照强度: 用 lightStr 的平方根做柔和过渡 (避免 lightStr=0 时硬切)
        cb.lightStr = p.lightStr;
        cb.ambientCoef = p.ambientCoef;
        cb.ambientLum = p.ambientLum;
    }

    static float s_loggedPersp = -1.0f;
    static int s_loggedMask = -1;
    if (std::fabs(cb.perspective - s_loggedPersp) > 0.01f ||
        (int)cb.useMask != s_loggedMask) {
        s_loggedPersp = cb.perspective;
        s_loggedMask = (int)cb.useMask;
        diagLog("PERSP applyRender=%.3f aspect=%.3f mask=%.0f center=(%.1f,%.1f) disp=(%.1f,%.1f) %dx%d\n",
                cb.perspective, cb.aspect, cb.useMask,
                cb.imageCenter[0], cb.imageCenter[1],
                cb.imageDisp[0], cb.imageDisp[1],
                g_dx11.width, g_dx11.height);
    }

    ID3D11RenderTargetView* rtv = g_dx11.msaaRtv ? g_dx11.msaaRtv : g_dx11.rtv;
    drawQuadTo(rtv, g_dx11.width, g_dx11.height, s_psRender,
               s_sceneSrv, s_heightSrv[s_read],
               maskOn ? fxcurvemask::srv(renderSlot) : nullptr,
               &cb, sizeof(cb));
}

} // namespace

int precompileShaders() {
    return precompileShadersImpl();
}

void warmUpForFirstFrame() {
    if (!g_dx11.device || !g_dx11.context) return;
    double t0 = platformGetTime();
    if (!ensureShaders()) return;

    // 必须与 frame() 同一套分辨率启发式, 否则首帧会从 256 升到 512/1024 重建纹理 → 出图后巨卡
    // UI 默认 vfxA≈0.30 → dropRadius≈8.6px; 若按 20px 预热会严重低估 res
    ImageXform xf = makeImageXform();
    float L = 1.0f;
    if (xf.ok)
        L = (std::max)(xf.dw, xf.dh);
    else if (g_dx11.width > 0 && g_dx11.height > 0)
        L = (float)(std::max)(g_dx11.width, g_dx11.height);

    float radiusPx = 20.0f;
    bool gotR = false;
    if (particles::g_particleSystem) {
        for (int i = 0; i < particles::g_particleSystem->getEmitterCount(); i++) {
            const auto& e = particles::g_particleSystem->getEmitter(i);
            if (e.emitRate <= 0.0f) continue;
            if (e.type != particles::ParticleType::Ripple &&
                e.type != particles::ParticleType::Splash)
                continue;
            float r = 6.8f * e.vfxA;
            if (!gotR || r < radiusPx) {
                radiusPx = r;
                gotR = true;
            }
        }
    }
    if (particles::g_particleUI) {
        int st = particles::g_particleUI->selectedType();
        if (st == (int)particles::ParticleType::Ripple ||
            st == (int)particles::ParticleType::Splash) {
            float a = 0.f, b = 0.f, c = 0.f, d = 0.f, e = 0.f, f = 0.f;
            particles::g_particleUI->ripplePanelVfx(a, b, c, d, e, f);
            radiusPx = 6.8f * a;
        }
    }
    if (!gotR)
        radiusPx = 5.0f; // 无 emitter 时保守小半径 → 预热到真实升档 res, 避免出图后重建
    if (radiusPx < 0.5f) radiusPx = 0.5f;

    // 分辨率选择: 双准则取最大值
    // 1) 涟漪采样质量: need = L*7/radiusPx (原始jquery.ripples启发式)
    // 2) 像素密度: 每 texel ≤2px → 否则法线粗糙、折射呈块状
    float need = L * 7.0f / radiusPx;
    float needPx = L / 2.0f;  // 像素密度准则: L/2
    float needMax = (std::max)(need, needPx);
    int res = 256;
    if (needMax >= 1500.0f) res = 2048;       // 4K全屏: L≥3000→needPx≥1500
    else if (needMax >= 800.0f) res = 1024;    // 2K/1440p: L≥1600
    else if (needMax >= 400.0f) res = 512;
    ensureHeight((std::max)(64, res));

    // 全屏场景拷贝目标也要预先建好 (captureScene 首调同样会卡)
    if (g_dx11.width > 0 && g_dx11.height > 0)
        ensureScene(g_dx11.width, g_dx11.height);

    dbgPrint("[ripples] warmUp: %.1fms res=%d rad=%.1f scene=%dx%d L=%.0f\n",
             (platformGetTime() - t0) * 1000.0, res, radiusPx,
             g_dx11.width, g_dx11.height, L);
}

bool shouldRun() {
    // 多 slot: 不以当前编辑槽 active_ 为准 (水面自动补的水波可能在其它槽)
    if (!particles::g_particleUI || !particles::g_particleSystem) return false;
    bool hasWeather = false;
    for (int i = 0; i < particles::g_particleSystem->getEmitterCount(); i++) {
        const auto& e = particles::g_particleSystem->getEmitter(i);
        if (e.emitRate <= 0.0f) continue;
        if (e.type == particles::ParticleType::Ripple ||
            e.type == particles::ParticleType::Splash)
            return true;
        // 雨丝/冰雹冲击: 水面或地面 mask 任一即可驱动高度场
        if (e.type == particles::ParticleType::Rain ||
            e.type == particles::ParticleType::Hail)
            hasWeather = true;
    }
    return hasWeather &&
           (fxcurvemask::active(fxcurvemask::Slot::Ripple) ||
            fxcurvemask::active(fxcurvemask::Slot::Ground));
}

void frame(float mouseX, float mouseY, bool inside, bool buttonDown, const Params& p) {
    if (!g_dx11.device || !g_dx11.context || !g_dx11.swapChain) return;
    if (!ensureShaders()) return;

    ImageXform xf = makeImageXform();
    if (!xf.ok) return;

    const float L = (std::max)(xf.dw, xf.dh);

    float radiusPx = p.dropRadiusPx >= 0.0f ? p.dropRadiusPx : 20.0f;
    int res = p.resolution > 0 ? p.resolution : 256;
    if (res <= 256) {
        // 双准则取最大值 (与 warmUpForFirstFrame 一致)
        float need = L * 7.0f / (std::max)(radiusPx, 0.5f);
        float needPx = L / 2.0f;
        float needMax = (std::max)(need, needPx);
        if (needMax >= 1500.0f) res = 2048;
        else if (needMax >= 800.0f) res = 1024;
        else if (needMax >= 400.0f) res = 512;
        else res = 256;
    }
    if (!ensureHeight((std::max)(64, res))) return;
    if (!captureScene()) return;

    s_perspective = p.perspective;
    if (s_perspective < 0.0f) s_perspective = 0.0f;
    if (s_perspective > 1.0f) s_perspective = 1.0f;
    s_waveSpeed = (std::max)(0.01f, p.waveSpeed);

    {
        static int s_prevMaskOn = -1;
        int maskOn = (fxcurvemask::active(fxcurvemask::Slot::Ripple) ||
                      fxcurvemask::active(fxcurvemask::Slot::Ground))
                         ? 1
                         : 0;
        if (s_prevMaskOn >= 0 && maskOn != s_prevMaskOn) {
            float clear[4] = {0, 0, 0, 0};
            if (s_heightRtv[0]) g_dx11.context->ClearRenderTargetView(s_heightRtv[0], clear);
            if (s_heightRtv[1]) g_dx11.context->ClearRenderTargetView(s_heightRtv[1], clear);
            diagLog("WATER-MASK clearHF %d -> %d\n", s_prevMaskOn, maskOn);
        }
        s_prevMaskOn = maskOn;
    }

    {
        static float s_prevPersp = -1.0f;
        if (s_prevPersp < 0.0f)
            s_prevPersp = s_perspective;
        if (std::fabs(s_perspective - s_prevPersp) > 0.04f) {
            float clear[4] = {0, 0, 0, 0};
            if (s_heightRtv[0]) g_dx11.context->ClearRenderTargetView(s_heightRtv[0], clear);
            if (s_heightRtv[1]) g_dx11.context->ClearRenderTargetView(s_heightRtv[1], clear);
            diagLog("PERSP clearHF %.3f -> %.3f\n", s_prevPersp, s_perspective);
            s_prevPersp = s_perspective;
        }
    }

    // strengthScale=0 → 无涟漪 (禁止回退成 1.0)
    float strengthMul = p.strengthScale >= 0.0f ? p.strengthScale : 1.0f;
    const float moveStr = kMoveStrength * strengthMul;
    const float clickStr = kClickStrength * strengthMul;
    float damp = p.damp;
    if (damp < 0.90f) damp = 0.90f;
    if (damp > 1.0f) damp = 1.0f;
    const float dropSpacingUV = (std::max)((std::max)(radiusPx, 0.5f) * 1.5f, 12.0f) / L;

    float mu = 0, mv = 0;
    const bool onImage = inside && screenToImageUV(xf, mouseX, mouseY, mu, mv);
    // 半径/强度≈0: 仍推进仿真与折射, 但不写新落点
    const bool allowNewDrops = (radiusPx >= 0.05f && strengthMul >= 1e-4f);

    double now = platformGetTime();
    if (s_simLastTime <= 0.0) s_simLastTime = now;
    double frameDt = now - s_simLastTime;
    s_simLastTime = now;
    if (frameDt < 0.0) frameDt = 0.0;

    // 软重置: 在持续期内用强制 damp 值覆盖（快速消散水波高度场）
    if (s_softResetActive) {
        if (now >= s_softResetDeadline) {
            s_softResetActive = false;
        } else {
            damp = s_softResetDamp;
        }
    }
    if (frameDt > 0.25) frameDt = 0.25;

    float smU = mu, smV = mv;
    if (!onImage) {
        s_smValid = false;
        s_dropU = s_dropV = -1.0f;
        s_prevX = s_prevY = -1.0f;
    } else {
        if (!s_smValid) {
            s_smU = mu;
            s_smV = mv;
            s_smValid = true;
        } else {
            float jump = std::sqrt((mu - s_smU) * (mu - s_smU) +
                                   (mv - s_smV) * (mv - s_smV)) * L;
            if (jump > 120.0f) {
                s_smU = mu;
                s_smV = mv;
            } else {
                const float tau = 0.018f;
                float a = 1.0f - std::exp((float)(-frameDt / tau));
                if (a < 0.12f) a = 0.12f;
                if (a > 0.85f) a = 0.85f;
                s_smU += (mu - s_smU) * a;
                s_smV += (mv - s_smV) * a;
            }
        }
        smU = s_smU;
        smV = s_smV;
    }

    // 待处理落点 (声浪/雨丝/冰雹): 只处理 triggerTime<=now 的落点
    // 未到时的保留 (声浪冲击按风向延迟: 入口→出口 0~360ms)
    if (!s_pendingDrops.empty()) {
        int n = (int)s_pendingDrops.size();
        for (int i = 0; i < n; i++) {
            auto& d = s_pendingDrops[i];
            if (d.triggerTime > now) continue; // 还没到触发时刻
            // maskSlot=-1: 精确位置注入 (声场模式), 跳过mask复核
            if (d.maskSlot >= 0) {
                auto slot = (fxcurvemask::Slot)d.maskSlot;
                if (fxcurvemask::active(slot) &&
                    !fxcurvemask::containsUV(slot, d.u, d.v))
                    continue;
            }
            dropAtImageUV(d.u, d.v, xf.dw, xf.dh, d.radiusPx, d.strength, "bass", d.skipPerspFade);
            d.triggerTime = -1.0; // 标记已处理
        }
        // 移除已处理的落点
        s_pendingDrops.erase(
            std::remove_if(s_pendingDrops.begin(), s_pendingDrops.end(),
                           [](const PendingDrop& d) { return d.triggerTime < 0.0; }),
            s_pendingDrops.end());
    }

    // 鼠标交互: 点击=边沿触发1个落点 (独立); 移动=按距离间距触发轨迹落点 (仅未按下时)
    // 点击水波和轨迹水波完全独立: 按住鼠标不产生轨迹水波
    if (onImage && allowNewDrops) {
        if (buttonDown && !s_prevDown) {
            // 点击: 上升沿触发单个水波
            s_smU = mu;
            s_smV = mv;
            smU = mu;
            smV = mv;
            dropAtImageUV(smU, smV, xf.dw, xf.dh, radiusPx * 0.75f, clickStr, "click", false);
            s_dropU = smU;
            s_dropV = smV;
        } else if (!buttonDown) {
            // 轨迹: 仅鼠标未按下时, 按距离间距触发
            if (s_dropU < 0.0f) {
                dropAtImageUV(smU, smV, xf.dw, xf.dh, radiusPx * 2.0f, moveStr, "move", false);
                s_dropU = smU;
                s_dropV = smV;
            } else {
                // 累积距离: 只在实际触发落点时才更新基准点
                // 否则慢速移动每帧位移 < dropSpacingUV, 基准点每帧重置 → 永远触发不了
                float du = smU - s_dropU;
                float dv = smV - s_dropV;
                float dist = std::sqrt(du * du + dv * dv);
                if (dist >= dropSpacingUV) {
                    dropAtImageUV(smU, smV, xf.dw, xf.dh, radiusPx * 2.0f, moveStr, "move", false);
                    s_dropU = smU;
                    s_dropV = smV;
                }
            }
        }
        s_prevX = smU;
        s_prevY = smV;
    } else if (onImage) {
        s_prevX = smU;
        s_prevY = smV;
    }
    s_prevDown = buttonDown;

    s_simAccum += frameDt;
    int steps = 0;
    const int kMaxSteps = 3;
    const int kMaxSubSteps = 9; // 3 base × max waveSpeed 3.0
    while (s_simAccum >= kSimDt && steps < kMaxSteps) {
        if (s_waveSpeed <= 1.0f) {
            // waveSpeed ≤ 1: delta < 1 texel, CFL 安全, 直接步进
            updateSim(damp);
        } else {
            // waveSpeed > 1: delta 已钳为 1 texel (CFL 安全), 用子步加速
            // 分数累加器保证非整数 waveSpeed (如 1.5) 时间平均精确
            s_subStepFrac += s_waveSpeed;
            int subSteps = (int)s_subStepFrac;
            s_subStepFrac -= (float)subSteps;
            if (subSteps < 1) subSteps = 1;
            if (subSteps > kMaxSubSteps) subSteps = kMaxSubSteps;
            // 阻尼补偿: subDamp^n = damp → 每个 base step 总阻尼不变
            float subDamp = std::pow(damp, 1.0f / (float)subSteps);
            for (int i = 0; i < subSteps; i++)
                updateSim(subDamp);
        }
        s_simAccum -= kSimDt;
        steps++;
    }
    if (steps >= kMaxSteps) s_simAccum = 0.0;

    applyRender(p.perturbance >= 0.0f ? p.perturbance : 0.03f, p.perspective, xf, p);

    ID3D11RenderTargetView* rtv = g_dx11.msaaRtv ? g_dx11.msaaRtv : g_dx11.rtv;
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width;
    vp.Height = (float)g_dx11.height;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
}

void injectRandomDrops(int count, float radiusPx, float strength,
                       fxcurvemask::Slot maskSlot, bool avoidObstacle) {
    if (count <= 0) return;
    if (!g_dx11.device || g_dx11.width < 2 || g_dx11.height < 2) return;
    if (radiusPx < 0.05f) radiusPx = 0.05f;
    if (strength < 0.0f) strength = 0.0f;
    if (strength < 1e-6f) return; // 涟漪强度≈0: 不排队

    const bool maskOn = fxcurvemask::active(maskSlot);
    const bool obstOn = avoidObstacle && fxcurvemask::active(fxcurvemask::Slot::Obstacle);
    s_pendingDrops.reserve(s_pendingDrops.size() + (size_t)count);
    for (int i = 0; i < count; i++) {
        float u = 0.5f, v = 0.5f;
        bool ok = false;
        for (int attempt = 0; attempt < ((maskOn || obstOn) ? 64 : 1); attempt++) {
            u = (float)(rand() % 10000) / 9999.0f;
            v = (float)(rand() % 10000) / 9999.0f;
            if (maskOn && !fxcurvemask::containsUV(maskSlot, u, v)) continue;
            if (obstOn && fxcurvemask::containsUV(fxcurvemask::Slot::Obstacle, u, v)) continue;
            ok = true;
            break;
        }
        if (!ok) continue;
        s_pendingDrops.push_back({u, v, radiusPx, strength, (int)maskSlot, 0.0});
    }
}

void injectDropAt(float u, float v, float radiusPx, float strength) {
    if (!g_dx11.device || g_dx11.width < 2 || g_dx11.height < 2) return;
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return;
    if (radiusPx < 0.05f) radiusPx = 0.05f;
    if (strength < 0.0f) strength = 0.0f;
    if (strength < 1e-6f) return;
    // maskSlot=-1 表示不做mask复核 (精确位置注入)
    // skipPerspFade=true: 声场模式跳过透视高度衰减, 中高频力度不被削弱
    s_pendingDrops.push_back({u, v, radiusPx, strength, -1, 0.0, true});
}

void injectDelayedDrops(int count, float radiusPx, float strength,
                        float windDirU, float windDirV, float maxDelaySec,
                        fxcurvemask::Slot maskSlot) {
    if (count <= 0) return;
    if (!g_dx11.device || g_dx11.width < 2 || g_dx11.height < 2) return;
    if (radiusPx < 0.05f) radiusPx = 0.05f;
    if (strength < 0.0f) strength = 0.0f;
    if (strength < 1e-6f) return;

    const bool maskOn = fxcurvemask::active(maskSlot);
    // 风向投影范围: u,v ∈ [0,1]
    // proj = u*windDirU + v*windDirV, 范围 [min, max]
    // 归一化: 投影最小(风入口) → delay=0, 投影最大(风出口) → delay=maxDelaySec
    float projMin = (windDirU < 0.0f ? windDirU : 0.0f) + (windDirV < 0.0f ? windDirV : 0.0f);
    float projMax = (windDirU > 0.0f ? windDirU : 0.0f) + (windDirV > 0.0f ? windDirV : 0.0f);
    float projRange = projMax - projMin;
    if (projRange < 1e-4f) projRange = 1.0f; // 无方向时不延迟

    double now = platformGetTime();
    s_pendingDrops.reserve(s_pendingDrops.size() + (size_t)count);
    for (int i = 0; i < count; i++) {
        float u = 0.5f, v = 0.5f;
        bool ok = false;
        for (int attempt = 0; attempt < (maskOn ? 64 : 1); attempt++) {
            u = (float)(rand() % 10000) / 9999.0f;
            v = (float)(rand() % 10000) / 9999.0f;
            if (maskOn && !fxcurvemask::containsUV(maskSlot, u, v)) continue;
            ok = true;
            break;
        }
        if (!ok) continue;
        // 按落点在风向上的投影计算延迟: 入口→出口 线性映射
        float proj = u * windDirU + v * windDirV;
        // 归一化到 [0,1]
        float delayFrac = (proj - projMin) / projRange;
        if (delayFrac < 0.0f) delayFrac = 0.0f;
        if (delayFrac > 1.0f) delayFrac = 1.0f;
        double delay = delayFrac * maxDelaySec;
        s_pendingDrops.push_back({u, v, radiusPx, strength, (int)maskSlot, now + delay});
    }
}

void requestSoftReset(float durationSec, float decayVfxD) {
    if (durationSec <= 0.0f) return;
    // vfxD → damp 映射（与 main_dx11.cpp frame() 中一致）
    float x = decayVfxD;
    if (x < 0.0f) x = 0.0f;
    if (x > 1.5f) x = 1.5f;
    float damp;
    if (x <= 0.60f) {
        float t = x / 0.60f;
        damp = 1.0f + (0.995f - 1.0f) * t;
    } else {
        float t = (x - 0.60f) / (1.5f - 0.60f);
        damp = 0.995f + (0.92f - 0.995f) * t;
    }
    if (damp < 0.90f) damp = 0.90f;
    if (damp > 1.0f) damp = 1.0f;

    double now = platformGetTime();
    s_softResetActive = true;
    s_softResetDeadline = now + (double)durationSec;
    s_softResetDamp = damp;
    dbgPrint("[ripples] softReset: duration=%.3fs decayVfxD=%.2f damp=%.4f deadline=%.3f\n",
             durationSec, decayVfxD, damp, s_softResetDeadline);
}

void clearHeightField() {
    if (!g_dx11.context) return;
    // 清零双高度场 RTV (ping-pong 两块都要清, 否则读/写块残留)
    float clear[4] = {0, 0, 0, 0};
    for (int i = 0; i < 2; i++) {
        if (s_heightRtv[i]) g_dx11.context->ClearRenderTargetView(s_heightRtv[i], clear);
    }
    // 清空待处理落点 + 取消进行中的软重置 (已整体清零, 无需再走衰减)
    s_pendingDrops.clear();
    s_softResetActive = false;
}

void shutdown() {
    destroyHeight();
    destroyScene();
    releaseShaders();
    s_shaderGen = 0;
    s_prevX = s_prevY = -1;
    s_prevDown = false;
    s_smValid = false;
    s_smU = s_smV = -1;
    s_dropU = s_dropV = -1;
    s_pendingDrops.clear();
    s_simAccum = 0.0;
    s_simLastTime = 0.0;
    s_subStepFrac = 0.0f;
    s_dropDiagLeft = 30;
    s_softResetActive = false;
}

} // namespace dx11ripples

#endif
