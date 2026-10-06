// ============================================================================
// dx11_ocean_fft.cpp — FFT 海洋波场 compute 管线 (#2100 GodotOceanWaves 移植)
//
// 资源: spectrum(RGBA32F N²×C) / butterfly(RW float4[log2N·N]) /
//   fftBuffer(RW float2[N²·4谱·2半·C]) / disp+norm(RGBA16F N²×C) /
//   foam(RW float[N²·C], D3D11 RGBA16F 无法 typed-UAV-load 的状态替身)
// Passes: butterfly(一次) → spectrum(参数变) → modulate → fft行 → transpose
//   → fft列 → unpack(泡沫演化) — 每帧 1 个 cascade, 更新率封顶 50Hz。
// 参数映射 (fcc UI → GodotOceanWaves 语义):
//   waveLength=谱峰波长 (auto-fetch 把 JONSWAP 峰放进 tile),
//   waveHeight→displacement_scale, cloudWind→wind_speed/方向,
//   waveDetail→级联1 normal_scale, foamAmount→foam_amount(×4, Godot 0-10),
//   waveSpeed→时间步进乘子
// ============================================================================
#ifdef FCC_USE_DX11

#include "dx11_ocean_fft.h"
#include "dx11_context.h"
#include "weather_system.h"
#include "log.h"
#include "platform_time.h"
#include "shader_manager.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <algorithm>
#include <d3dcompiler.h>

namespace dx11oceanfft {
namespace {

struct F4 {
    float x = 0, y = 0, z = 0, w = 0;
    F4() {}
    F4(float a, float b, float c, float d) : x(a), y(b), z(c), w(d) {}
};
struct I2 { int x, y; };

const int kMapSize = 256;      // FFT 分辨率 (High 档可升 512)
const int kCascades = 2;       // 级联数 (主波 + 细节)
const float kDepth = 20.0f;    // 水深 m (Godot DEPTH)
const float kSwell = 0.8f;     // 涌浪整形
const float kSpread = 0.2f;    // 方向扩展混合
const float kUpdateHz = 50.0f; // 每级联更新率上限 (Godot updates_per_second)
const float kPi = 3.14159265358979f;
const float kG = 9.81f;

// ── 着色器 (6 个 entry, PASS_* 宏选择; MAP_SIZE 编译期注入) ──
struct CsProg { ID3D11ComputeShader* cs = nullptr; };
CsProg s_spectrum, s_modulate, s_butterfly, s_fft, s_transpose, s_unpack;
int s_shaderGen = -1;

ID3D11Buffer* s_cb = nullptr;

ID3D11Texture2D* s_specTex = nullptr;
ID3D11ShaderResourceView* s_specSrv = nullptr;
ID3D11UnorderedAccessView* s_specUav = nullptr;

ID3D11Buffer* s_butterflyBuf = nullptr;
ID3D11ShaderResourceView* s_butterflySrv = nullptr;
ID3D11UnorderedAccessView* s_butterflyUav = nullptr;

ID3D11Buffer* s_fftBuf = nullptr;
ID3D11UnorderedAccessView* s_fftUav = nullptr;

ID3D11Texture2D* s_dispTex = nullptr;
ID3D11ShaderResourceView* s_dispSrv = nullptr;
ID3D11UnorderedAccessView* s_dispUav = nullptr;
ID3D11Texture2D* s_normTex = nullptr;
ID3D11ShaderResourceView* s_normSrv = nullptr;
ID3D11UnorderedAccessView* s_normUav = nullptr;

ID3D11Buffer* s_foamBuf = nullptr;
ID3D11UnorderedAccessView* s_foamUav = nullptr;

bool s_butterflyDone = false;   // 蝴蝶表初始化一次
bool s_unpackedOnce = false;    // 至少一个完整帧场 (ready 判据)

// ── 级联状态 ──
struct Cascade {
    float tile = 0;              // tile 边长 m
    float windSpeed = 10;        // 风速 m/s
    float angle = 0;             // 风向 rad (世界xz)
    float alpha = 0.01f, wp = 1; // JONSWAP α / 峰频
    float whitecap = 0.5f;
    float foamAmount = 5;        // Godot 0-10
    float dispScale = 1, normScale = 1;
    float time = 120.0f;         // 模拟钟 (Godot: 120+π·i 起始错相)
    float acc = 0;               // 更新累计
    bool dirty = true;           // 谱需重算
};
Cascade s_c[kCascades];
const I2 kSeeds[kCascades] = { {0, 0}, {1237, 3719} };
float s_waveSpeedMul = 1.0f;
// FCC_FFT_STAGES 取证截断: 1=仅modulate 2=+FFT行 3=+transpose 4=+FFT列
// 5=+unpack(默认全跑)。NaN首现阶段二分用, 读一次环境变量。
int s_dbgStages = [] {
    const char* e = getenv("FCC_FFT_STAGES");
    if (!e || !*e) return 5;
    int v = atoi(e);
    return (v >= 1 && v <= 5) ? v : 5;
}();
// FCC_FFT_DBG modulate取证: 0=完整 1=常量写 2=纯数学(不读谱)
int s_dbgMode = [] {
    const char* e = getenv("FCC_FFT_DBG");
    if (!e || !*e) return 0;
    int v = atoi(e);
    return (v >= 0 && v <= 2) ? v : 0;
}();

// ── cbuffer (单 256B, 每 dispatch WRITE_DISCARD) ──
struct FftCB { F4 q[16]; };

void setCB(const void* data) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, data, 256);
        g_dx11.context->Unmap(s_cb, 0);
    }
    ID3D11Buffer* cb = s_cb;
    g_dx11.context->CSSetConstantBuffers(0, 1, &cb);
}

void clearCsBindings() {
    ID3D11UnorderedAccessView* nullUav[4] = {};
    g_dx11.context->CSSetUnorderedAccessViews(0, 4, nullUav, nullptr);
    ID3D11ShaderResourceView* nullSrv[1] = {};
    g_dx11.context->CSSetShaderResources(0, 1, nullSrv);
    g_dx11.context->CSSetShader(nullptr, nullptr, 0);
}

bool compileEntry(const char* passDefine, const char* entry,
                  ID3D11ComputeShader** out) {
    const char* src = shaderMgr::getSource("hlsl/ocean/cs_ocean_fft.hlsl", "oceanfft");
    if (!src) return false;
    // 宏注入在源码最前 (#version 无, 直接拼接)
    char buf[64];
    snprintf(buf, sizeof(buf), "#define %s\n#define MAP_SIZE %d\n", passDefine,
             kMapSize);
    std::string full = buf + std::string(src);
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShader(full.c_str(), entry, "cs_5_0", &blob) || !blob)
        return false;
    HRESULT hr = g_dx11.device->CreateComputeShader(
        blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out);
    blob->Release();
    return SUCCEEDED(hr) && *out;
}

bool ensureShaders() {
    if (s_spectrum.cs && s_shaderGen == (int)shaderMgr::version()) return true;
    ID3D11ComputeShader *sp = nullptr, *sm = nullptr, *sb = nullptr, *sf = nullptr,
                        *st = nullptr, *su = nullptr;
    if (!compileEntry("PASS_SPECTRUM", "main", &sp) ||
        !compileEntry("PASS_MODULATE", "main", &sm) ||
        !compileEntry("PASS_BUTTERFLY", "main", &sb) ||
        !compileEntry("PASS_FFT", "main", &sf) ||
        !compileEntry("PASS_TRANSPOSE", "main", &st) ||
        !compileEntry("PASS_UNPACK", "main", &su)) {
        // 部分失败 → 全释放, 下一帧重试
        SAFE_RELEASE(sp); SAFE_RELEASE(sm); SAFE_RELEASE(sb);
        SAFE_RELEASE(sf); SAFE_RELEASE(st); SAFE_RELEASE(su);
        dbgPrint("[oceanfft] shader compile FAIL\n");
        return false;
    }
    SAFE_RELEASE(s_spectrum.cs); SAFE_RELEASE(s_modulate.cs);
    SAFE_RELEASE(s_butterfly.cs); SAFE_RELEASE(s_fft.cs);
    SAFE_RELEASE(s_transpose.cs); SAFE_RELEASE(s_unpack.cs);
    s_spectrum.cs = sp; s_modulate.cs = sm; s_butterfly.cs = sb;
    s_fft.cs = sf; s_transpose.cs = st; s_unpack.cs = su;
    s_shaderGen = (int)shaderMgr::version();
    s_butterflyDone = false;   // 着色器重建 → 蝴蝶表重算 (buffer 若还在也无害)
    return true;
}

bool createTexArray(DXGI_FORMAT fmt, UINT bindUav,
                    ID3D11Texture2D** tex, ID3D11ShaderResourceView** srv,
                    ID3D11UnorderedAccessView** uav) {
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = (UINT)kMapSize;
    td.MipLevels = 1;
    td.ArraySize = kCascades;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE |
                   (bindUav ? D3D11_BIND_UNORDERED_ACCESS : 0);
    HRESULT hr = g_dx11.device->CreateTexture2D(&td, nullptr, tex);
    if (FAILED(hr)) {
        dbgPrint("[oceanfft] CreateTexture2D FAIL hr=0x%08lx fmt=%d\n",
                 (unsigned long)hr, (int)fmt);
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = fmt;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sv.Texture2DArray.MostDetailedMip = 0;
    sv.Texture2DArray.MipLevels = 1;    // 显式 1 mip (MipLevels=0 有驱动差异)
    sv.Texture2DArray.ArraySize = kCascades;
    hr = g_dx11.device->CreateShaderResourceView(*tex, &sv, srv);
    if (FAILED(hr)) {
        dbgPrint("[oceanfft] tex SRV FAIL hr=0x%08lx fmt=%d\n",
                 (unsigned long)hr, (int)fmt);
        return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC uv = {};
    uv.Format = fmt;
    uv.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
    uv.Texture2DArray.ArraySize = kCascades;
    if (bindUav) {
        hr = g_dx11.device->CreateUnorderedAccessView(*tex, &uv, uav);
        if (FAILED(hr)) {
            dbgPrint("[oceanfft] tex UAV FAIL hr=0x%08lx fmt=%d\n",
                     (unsigned long)hr, (int)fmt);
            return false;
        }
    }
    return true;
}

bool createBuffer(UINT byteWidth, UINT bindFlags, UINT cpuAccess, UINT stride,
                  ID3D11Buffer** buf, ID3D11ShaderResourceView** srv,
                  ID3D11UnorderedAccessView** uav) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = byteWidth;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = bindFlags;
    bd.StructureByteStride = stride;
    // 结构化 buffer 必须带 MISC_BUFFER_STRUCTURED, 否则 CreateBuffer
    // 直接 E_INVALIDARG (stride 单独设置不构成结构化语义)
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    HRESULT hr = g_dx11.device->CreateBuffer(&bd, nullptr, buf);
    if (FAILED(hr)) {
        dbgPrint("[oceanfft] CreateBuffer FAIL hr=0x%08lx bytes=%u\n",
                 (unsigned long)hr, byteWidth);
        return false;
    }
    if (srv && (bindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
        sv.Format = DXGI_FORMAT_UNKNOWN;
        sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sv.Buffer.NumElements = stride > 0 ? byteWidth / stride : 0;
        hr = g_dx11.device->CreateShaderResourceView(*buf, &sv, srv);
        if (FAILED(hr)) {
            dbgPrint("[oceanfft] butterfly SRV FAIL hr=0x%08lx\n",
                     (unsigned long)hr);
            return false;
        }
    }
    if (uav && (bindFlags & D3D11_BIND_UNORDERED_ACCESS)) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC uv = {};
        uv.Format = DXGI_FORMAT_UNKNOWN;   // structured buffer: 格式必须 UNKNOWN
        uv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = stride > 0 ? byteWidth / stride : 0;
        hr = g_dx11.device->CreateUnorderedAccessView(*buf, &uv, uav);
        if (FAILED(hr)) {
            dbgPrint("[oceanfft] buffer UAV FAIL hr=0x%08lx\n",
                     (unsigned long)hr);
            return false;
        }
    }
    return true;
}

// 创建失败时释放所有半成品资源 (view 成员残留非空会让
// `s_specTex && s_cb` 快路径跳过重试, 带着空 SRV/UAV 跑出全零波场)
void releaseResources() {
    SAFE_RELEASE(s_specSrv); SAFE_RELEASE(s_specUav); SAFE_RELEASE(s_specTex);
    SAFE_RELEASE(s_butterflySrv); SAFE_RELEASE(s_butterflyUav);
    SAFE_RELEASE(s_butterflyBuf);
    SAFE_RELEASE(s_fftUav); SAFE_RELEASE(s_fftBuf);
    SAFE_RELEASE(s_dispSrv); SAFE_RELEASE(s_dispUav); SAFE_RELEASE(s_dispTex);
    SAFE_RELEASE(s_normSrv); SAFE_RELEASE(s_normUav); SAFE_RELEASE(s_normTex);
    SAFE_RELEASE(s_foamUav); SAFE_RELEASE(s_foamBuf);
}

bool ensureResources() {
    if (s_specTex && s_cb) return true;
    if (!ensureShaders()) return false;
    if (!s_cb) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = 256;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_cb))) {
            dbgPrint("[oceanfft] CB CreateBuffer FAIL\n");
            return false;
        }
    }
    if (!s_specTex) {
        int stages = 0;
        { int n = kMapSize; while (n > 1) { n >>= 1; stages++; } }
        bool ok =
            createTexArray(DXGI_FORMAT_R32G32B32A32_FLOAT, 1, &s_specTex,
                           &s_specSrv, &s_specUav) &&
            createBuffer((UINT)(stages * kMapSize) * 16,
                         D3D11_BIND_SHADER_RESOURCE |
                             D3D11_BIND_UNORDERED_ACCESS,
                         0, 16, &s_butterflyBuf, &s_butterflySrv,
                         &s_butterflyUav) &&
            // N²·4谱·2半·C 个 float2 (8B)
            createBuffer(
                (UINT64)kMapSize * kMapSize * 4 * 2 * kCascades * 8,
                D3D11_BIND_UNORDERED_ACCESS, 0, 8, &s_fftBuf, nullptr,
                &s_fftUav) &&
            createTexArray(DXGI_FORMAT_R16G16B16A16_FLOAT, 1, &s_dispTex,
                           &s_dispSrv, &s_dispUav) &&
            createTexArray(DXGI_FORMAT_R16G16B16A16_FLOAT, 1, &s_normTex,
                           &s_normSrv, &s_normUav) &&
            createBuffer((UINT64)kMapSize * kMapSize * kCascades * 4,
                         D3D11_BIND_UNORDERED_ACCESS, 0, 4, &s_foamBuf,
                         nullptr, &s_foamUav);
        if (!ok) {
            releaseResources();
            return false;   // 下一帧从头干净重试
        }
    }
    return true;
}

void dispatchButterfly() {
    g_dx11.context->CSSetShader(s_butterfly.cs, nullptr, 0);
    ID3D11UnorderedAccessView* uav = s_butterflyUav;
    g_dx11.context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    FftCB cb = {};
    cb.q[0].x = (float)kMapSize;
    setCB(&cb);
    int stages = 0;
    { int n = kMapSize; while (n > 1) { n >>= 1; stages++; } }
    g_dx11.context->Dispatch(kMapSize / 128, stages, 1);
    clearCsBindings();
    s_butterflyDone = true;
}

void updateCascade(int c, float dtStep) {
    const Cascade& C = s_c[c];
    // ① 谱重算 (参数变化)
    if (C.dirty) {
        g_dx11.context->CSSetShader(s_spectrum.cs, nullptr, 0);
        ID3D11UnorderedAccessView* uav = s_specUav;
        g_dx11.context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        FftCB cb = {};
        cb.q[0] = F4((float)kSeeds[c].x, (float)kSeeds[c].y, C.tile, C.tile);
        cb.q[1] = F4(C.alpha, C.wp, C.windSpeed, C.angle);
        cb.q[2] = F4(kDepth, kSwell, 1.0f, kSpread);   // detail=1 (FFT谱自带高频)
        cb.q[3] = F4((float)c, (float)kMapSize, 0, 0);
        setCB(&cb);
        g_dx11.context->Dispatch(kMapSize / 16, kMapSize / 16, 1);
        clearCsBindings();
        s_c[c].dirty = false;
    }
    // ② 时间调制 → fftBuffer 前半
    {
        g_dx11.context->CSSetShader(s_modulate.cs, nullptr, 0);
        ID3D11ShaderResourceView* srv = s_specSrv;
        g_dx11.context->CSSetShaderResources(0, 1, &srv);
        ID3D11UnorderedAccessView* uav = s_fftUav;
        g_dx11.context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        FftCB cb = {};
        cb.q[0] = F4(C.tile, C.tile, kDepth, C.time);
        cb.q[1] = F4((float)c, (float)kMapSize, (float)s_dbgMode, 0);
        setCB(&cb);
        g_dx11.context->Dispatch(kMapSize / 16, kMapSize / 16, 1);
        clearCsBindings();
    }
    // ③④ 行 FFT → 转置 → 列 FFT (FCC_FFT_STAGES 截断取证)
    if (s_dbgStages >= 2) {
        FftCB cb = {};
        cb.q[0] = F4((float)c, (float)kMapSize, 0, 0);
        ID3D11ShaderResourceView* bsrv = s_butterflySrv;
        ID3D11UnorderedAccessView* fuav = s_fftUav;
        g_dx11.context->CSSetShaderResources(0, 1, &bsrv);
        g_dx11.context->CSSetUnorderedAccessViews(0, 1, &fuav, nullptr);
        setCB(&cb);
        g_dx11.context->CSSetShader(s_fft.cs, nullptr, 0);
        g_dx11.context->Dispatch(1, kMapSize, 4);
        if (s_dbgStages >= 3) {
            g_dx11.context->CSSetShader(s_transpose.cs, nullptr, 0);
            g_dx11.context->Dispatch(kMapSize / 32, kMapSize / 32, 4);
        }
        if (s_dbgStages >= 4) {
            g_dx11.context->CSSetShader(s_fft.cs, nullptr, 0);
            g_dx11.context->Dispatch(1, kMapSize, 4);
        }
        clearCsBindings();
    }
    // ⑤ 拆包: 位移/法线/泡沫 (泡沫率 = dt·Godot公式)
    if (s_dbgStages >= 5) {
        g_dx11.context->CSSetShader(s_unpack.cs, nullptr, 0);
        ID3D11UnorderedAccessView* uavs[4] = { s_fftUav, s_dispUav, s_normUav,
                                               s_foamUav };
        g_dx11.context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
        FftCB cb = {};
        float foamGrow = dtStep * C.foamAmount * 7.5f;
        float foamDecay = dtStep * (std::max)(0.5f, 10.0f - C.foamAmount) * 1.15f;
        cb.q[0] = F4((float)c, (float)kMapSize, C.whitecap, 0);
        cb.q[1] = F4(foamGrow, foamDecay, 0, 0);
        setCB(&cb);
        // numthreads(16,16,2): z=0 写位移图, z=1 写法线+泡沫 — dispatch z 组数=1!
        // (Godot wave_generator.gd:49 z=1组×numthreads z=2=2个z线程;
        //  z=2组→4个z线程: tile4[4..7]越界写LDS别名污染tile4[0..3] +
        //  cascade1读layer6/7越界→NaN写进norm/disp + foamBuf竞态)
        g_dx11.context->Dispatch(kMapSize / 16, kMapSize / 16, 1);
        clearCsBindings();
        if (!s_unpackedOnce) {
            s_unpackedOnce = true;
            dbgPrint("[oceanfft] READY N=%d cascades=%d\n", kMapSize,
                     kCascades);
        }
    }
}

} // namespace

// JONSWAP α / 峰频 (GodotOceanWaves wave_generator.gd 同源), F=米
float jonswapAlpha(float u, float fetchM) {
    return 0.076f * powf(u * u / (fetchM * kG), 0.22f);
}
float jonswapPeakOmega(float u, float fetchM) {
    return 22.0f * powf(kG * kG / (u * fetchM), 1.0f / 3.0f);
}

void frameUpdate(bool enabled) {
    if (!enabled) return;
    if (!g_dx11.device || !g_dx11.context) return;
    if (!ensureResources()) return;

    // 参数派生 (fcc UI → 级联谱参数)
    const weather::Params& p = weather::params();
    const weather::State& st = weather::state();
    float wl = sqrtf(st.cloudWindX * st.cloudWindX + st.cloudWindZ * st.cloudWindZ);
    // 静风 (<0.5m/s): 方向未定义, atan2 在 0 附近 ±π 乱跳 → 固定向量
    float ang = 0.0f;
    if (wl > 0.5f) ang = atan2f(st.cloudWindX, st.cloudWindZ);
    else wl = 6.0f;
    wl = (std::min)(wl, 28.0f);

    static double s_lastT = -1.0;
    double now = platformGetTime();
    float dt = (float)(now - (s_lastT > 0 ? s_lastT : now));
    s_lastT = now;
    if (dt < 0.0f || dt > 0.5f) dt = 0.016f;

    for (int c = 0; c < kCascades; ++c) {
        Cascade& C = s_c[c];
        // 级联0: 谱峰=waveLength (UI语义), tile 2.2× 容纳峰+长波尾巴
        // 级联1: tile 0.55×, 峰=waveLength·0.28 (细节带), 风略强(更碎)
        float peakLen = (c == 0) ? (std::max)(p.waveLength, 4.0f)
                                 : (std::max)(p.waveLength * 0.28f, 1.5f);
        float tile = peakLen * ((c == 0) ? 2.2f : 2.0f);
        float wind = (c == 0) ? wl : (std::min)(wl * 1.4f, 34.0f);
        // auto-fetch: 把 JONSWAP 峰放进 tile (k_p=2π/peakLen; ω_p=深水色散)。
        // 系数 266700 → fetch≈550km (Godot 默认域, α≈0.008): 旧 10648 反推
        // fetch≈22km → α=0.017 (2.5× 能量密度), 26m 峰波长带内高能 → 波陡
        // Jacobian 全域折叠 (J<0.5 遍地) → 白帽泡沫饱和铺满全水面 (实测)
        float kp = 2.0f * kPi / peakLen;
        float wp = sqrtf(kG * kp * tanhf(kp * kDepth));
        float fetch = 266700.0f * kG * kG / (std::max)(wind * wp * wp * wp, 1e-3f);
        float alpha = jonswapAlpha(wind, fetch);
        float foamAmtG = (std::min)((std::max)(p.foamAmount, 0.0f) * 4.0f, 10.0f);
        float dispS = p.waveHeight * ((c == 0) ? 0.85f : 0.30f);
        float normS = (c == 0) ? 1.0f
                               : (std::min)((std::max)(p.waveDetail, 0.0f) * 0.6f, 1.2f);
        // 参数变化 → 谱重算 (幅度/泡沫类只影响 modulate/unpack, 不触发)。
        // ε比较: 云风矢量在静风时抖动 (日志 wind=±0.0001) → ang 每帧跳变,
        // 精确比较会每帧重谱+时间重置 = 波冻结 + GPU 满载 (实测 fps 100-300)
        auto eps = [](float a, float b, float e) { return fabsf(a - b) <= e; };
        if (!eps(tile, C.tile, tile * 0.005f) ||
            !eps(wind, C.windSpeed, wind * 0.02f + 0.05f) ||
            !eps(ang, C.angle, 0.03f) ||
            !eps(alpha, C.alpha, alpha * 0.02f + 1e-5f) ||
            !eps(wp, C.wp, wp * 0.005f)) {
            C.dirty = true;
            C.time = 120.0f + kPi * (float)c;   // 换谱重置相位 (避免跳变)
        }
        C.tile = tile; C.windSpeed = wind; C.angle = ang;
        C.alpha = alpha; C.wp = wp;
        C.whitecap = (c == 0) ? 0.5f : 0.4f;
        C.foamAmount = foamAmtG;
        C.dispScale = dispS; C.normScale = normS;
        C.acc += dt;
    }

    if (!s_butterflyDone) dispatchButterfly();

    // 调度: 每帧最多 1 个最久未更的级联 (≥1/50s)
    int best = -1;
    for (int c = 0; c < kCascades; ++c)
        if (s_c[c].acc >= 1.0f / kUpdateHz && (best < 0 || s_c[c].acc > s_c[best].acc))
            best = c;
    if (best >= 0) {
        float step = (std::min)(s_c[best].acc, 0.1f);
        s_c[best].time += step * p.waveSpeed;
        updateCascade(best, step);
        s_c[best].acc = 0.0f;
    }
    // DEBUG-READBACK: 1/s CPU回读位移/法线纹理内容 (动画链路终极取证)
    {
        static ID3D11Texture2D* stage = nullptr;
        static double tRB = 0.0;
        double nowRB = platformGetTime();
        if (nowRB - tRB < 1.0) goto skipRB;
        tRB = nowRB;
        if (!stage) {
            D3D11_TEXTURE2D_DESC sd = {};
            sd.Width = sd.Height = (UINT)kMapSize;
            sd.MipLevels = 1; sd.ArraySize = (UINT)kCascades;
            sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            g_dx11.device->CreateTexture2D(&sd, nullptr, &stage);
        }
        if (stage) {
            auto h2f = [](unsigned short h) {
                unsigned s = (h >> 15) & 1u, e = (h >> 10) & 0x1fu, m = h & 0x3ffu;
                if (e == 0) return (s ? -1.0f : 1.0f) * m * 5.9604645e-08f;
                unsigned bits = (s << 31) | ((e - 15 + 127) << 23) | (m << 13);
                float f; memcpy(&f, &bits, 4); return f;
            };
            auto dumpTex = [&](ID3D11Texture2D* tex, const char* name) {
                if (!tex) return;
                g_dx11.context->CopyResource(stage, tex);
                for (int slice = 0; slice < kCascades; ++slice) {
                    UINT sub = D3D11CalcSubresource(0, (UINT)slice, 1);
                    D3D11_MAPPED_SUBRESOURCE mr = {};
                    if (FAILED(g_dx11.context->Map(stage, sub, D3D11_MAP_READ,
                                                   0, &mr)))
                        continue;
                    auto rd = [&](int x, int y, float o[2]) {
                        const unsigned short* q = (const unsigned short*)
                            ((char*)mr.pData + (size_t)y * mr.RowPitch +
                             (size_t)x * 8);
                        for (int i = 0; i < 2; ++i) o[i] = h2f(q[i]);
                    };
                    float a[2], b[2];
                    rd(128, 128, a); rd(80, 160, b);
                    dbgPrint("[fftRB]%s c%d (128,128)=(%+.4f,%+.4f) "
                             "(80,160)=(%+.4f,%+.4f)\n",
                             name, slice, a[0], a[1], b[0], b[1]);
                    g_dx11.context->Unmap(stage, sub);
                }
            };
            dumpTex(s_dispTex, "disp");
            dumpTex(s_normTex, "norm");
            // h0 谱纹理 (R32G32B32A32) + fftBuf (half0/half1) 阶段取证
            {
                static ID3D11Texture2D* stage32 = nullptr;
                if (!stage32) {
                    D3D11_TEXTURE2D_DESC sd = {};
                    sd.Width = sd.Height = (UINT)kMapSize;
                    sd.MipLevels = 1; sd.ArraySize = (UINT)kCascades;
                    sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                    sd.SampleDesc.Count = 1;
                    sd.Usage = D3D11_USAGE_STAGING;
                    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    g_dx11.device->CreateTexture2D(&sd, nullptr, &stage32);
                }
                if (stage32 && s_specTex) {
                    g_dx11.context->CopyResource(stage32, s_specTex);
                    D3D11_MAPPED_SUBRESOURCE mr = {};
                    UINT sub = D3D11CalcSubresource(0, 0, 1);
                    if (SUCCEEDED(g_dx11.context->Map(stage32, sub,
                                                      D3D11_MAP_READ, 0, &mr))) {
                        // 全量扫描 slice0: NaN/Inf计数+最大幅值位置
                        int nNan = 0, nInf = 0, nBig = 0;
                        float mx = 0; int mxX = 0, mxY = 0;
                        int fnX = -1, fnY = -1;
                        for (int y = 0; y < kMapSize; ++y) {
                            const float* row = (const float*)
                                ((char*)mr.pData + (size_t)y * mr.RowPitch);
                            for (int x = 0; x < kMapSize; ++x) {
                                const float* q = row + x * 4;
                                for (int i = 0; i < 4; ++i) {
                                    float v = q[i];
                                    if (v != v) { nNan++;
                                        if (fnX < 0) { fnX = x; fnY = y; } }
                                    else if (v > 1e30f || v < -1e30f) nInf++;
                                    float a = fabsf(v);
                                    if (a > 1.0f) nBig++;
                                    if (a > mx && a < 1e30f) {
                                        mx = a; mxX = x; mxY = y; }
                                }
                            }
                        }
                        const float* qq = (const float*)
                            ((char*)mr.pData + (size_t)mxY * mr.RowPitch +
                             (size_t)mxX * 16);
                        dbgPrint("[fftRB]h0scan nan=%d inf=%d big>1=%d "
                                 "max=%.4f@(%d,%d)=(%+.3f,%+.3f,%+.3f,%+.3f) "
                                 "firstNaN@(%d,%d)\n",
                                 nNan, nInf, nBig, mx, mxX, mxY,
                                 qq[0], qq[1], qq[2], qq[3], fnX, fnY);
                        g_dx11.context->Unmap(stage32, sub);
                    }
                }
                static ID3D11Buffer* stageBuf = nullptr;
                if (!stageBuf) {
                    D3D11_BUFFER_DESC bd = {};
                    bd.ByteWidth = (UINT64)kMapSize * kMapSize * 4 * 2 *
                                   kCascades * 8;
                    bd.Usage = D3D11_USAGE_STAGING;
                    bd.BindFlags = 0;
                    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
                    bd.StructureByteStride = 8;
                    g_dx11.device->CreateBuffer(&bd, nullptr, &stageBuf);
                }
                if (stageBuf && s_fftBuf) {
                    g_dx11.context->CopyResource(stageBuf, s_fftBuf);
                    D3D11_MAPPED_SUBRESOURCE mr = {};
                    if (SUCCEEDED(g_dx11.context->Map(stageBuf, 0,
                                                      D3D11_MAP_READ, 0, &mr))) {
                        const float* b = (const float*)mr.pData;
                        // idx = (y·N+x), half0 层0/2, half1 层0/2, cascade0
                        size_t NN = (size_t)kMapSize * kMapSize;
                        size_t e = 128 * kMapSize + 128;
                        const float* h0l0 = b + e * 2;
                        const float* h0l2 = b + (NN * 2 + e) * 2;
                        const float* h1l0 = b + (NN * 4 + e) * 2;
                        const float* h1l2 = b + (NN * 4 + NN * 2 + e) * 2;
                        dbgPrint("[fftRB]buf h0c0L0=(%+.4f,%+.4f) L2=(%+.4f,"
                                 "%+.4f) | h1 L0=(%+.4f,%+.4f) L2=(%+.4f,"
                                 "%+.4f)\n",
                                 h0l0[0], h0l0[1], h0l2[0], h0l2[1],
                                 h1l0[0], h1l0[1], h1l2[0], h1l2[1]);
                        // half0/half1 层0 全扫描 NaN 计数+幅值 (截断取证:
                        // half0=modulate(截断在3前)/transpose输出, half1=FFT输出)
                        int n0 = 0, n1 = 0;
                        float m0 = 0, m1 = 0;
                        for (size_t i = 0; i < NN; ++i) {
                            float a = b[i * 2], c = b[i * 2 + 1];
                            if (a != a || c != c) n0++;
                            else {
                                float t = fabsf(a) > fabsf(c) ? fabsf(a) : fabsf(c);
                                if (t > m0) m0 = t;
                            }
                            float d = b[(NN * 4 + i) * 2],
                                  f = b[(NN * 4 + i) * 2 + 1];
                            if (d != d || f != f) n1++;
                            else {
                                float t = fabsf(d) > fabsf(f) ? fabsf(d) : fabsf(f);
                                if (t > m1) m1 = t;
                            }
                        }
                        dbgPrint("[fftRB]scan h0L0 nan=%d/%d max=%.4f | "
                                 "h1L0 nan=%d/%d max=%.4f stages=%d mode=%d\n",
                                 n0, (int)NN, m0, n1, (int)NN, m1, s_dbgStages,
                                 s_dbgMode);
                        g_dx11.context->Unmap(stageBuf, 0);
                    }
                }
                // butterfly 表取证: 索引位 asuint 必须 ∈[0,N), |tw|≈1
                static ID3D11Buffer* stageBf = nullptr;
                int nStg = 0;
                { int n = kMapSize; while (n > 1) { n >>= 1; nStg++; } }
                if (!stageBf) {
                    D3D11_BUFFER_DESC bd = {};
                    bd.ByteWidth = (UINT)(nStg * kMapSize * 16);
                    bd.Usage = D3D11_USAGE_STAGING;
                    bd.BindFlags = 0;
                    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
                    bd.StructureByteStride = 16;
                    g_dx11.device->CreateBuffer(&bd, nullptr, &stageBf);
                }
                if (stageBf && s_butterflyBuf) {
                    g_dx11.context->CopyResource(stageBf, s_butterflyBuf);
                    D3D11_MAPPED_SUBRESOURCE mr = {};
                    if (SUCCEEDED(g_dx11.context->Map(stageBf, 0,
                                                      D3D11_MAP_READ, 0, &mr))) {
                        const float* bf = (const float*)mr.pData;
                        int total = nStg * kMapSize, nBad = 0;
                        float mxTw = 0, mnTw = 1e9f;
                        for (int i = 0; i < total; ++i) {
                            const float* q = bf + i * 4;
                            unsigned rx, ry;
                            memcpy(&rx, q, 4); memcpy(&ry, q + 1, 4);
                            if (rx >= (unsigned)kMapSize ||
                                ry >= (unsigned)kMapSize) nBad++;
                            float tw = sqrtf(q[2] * q[2] + q[3] * q[3]);
                            if (tw > mxTw) mxTw = tw;
                            if (tw < mnTw) mnTw = tw;
                        }
                        const float* q0 = bf;
                        unsigned e0x, e0y;
                        memcpy(&e0x, q0, 4); memcpy(&e0y, q0 + 1, 4);
                        dbgPrint("[fftRB]bf badIdx=%d/%d twRange=[%.4f,%.4f] "
                                 "s0w0=(ri=%u,%u tw=%+.3f,%+.3f)\n",
                                 nBad, total, mnTw, mxTw, e0x, e0y, q0[2],
                                 q0[3]);
                        g_dx11.context->Unmap(stageBf, 0);
                    }
                }
            }
        }
    }
skipRB:
    // 诊断: 1/s 节流打印波场时钟/脏标记/风派生参数 (冻结排查)
    static double s_diagT = 0.0;
    static int s_dirtyCnt[2] = {0, 0};
    static int s_dispCnt = 0;
    for (int c = 0; c < kCascades; ++c) if (s_c[c].dirty) s_dirtyCnt[c]++;
    if (best >= 0) s_dispCnt++;
    double nowD = platformGetTime();
    if (nowD - s_diagT > 1.0) {
        dbgPrint("[fftState] t0=%.3f t1=%.3f dirtyN=%d/%d dispN=%d wl=%.3f "
                 "ang=%.3f w0=%.2f a0=%.6f wp0=%.4f\n",
                 s_c[0].time, s_c[1].time, s_dirtyCnt[0], s_dirtyCnt[1],
                 s_dispCnt, wl, ang, s_c[0].windSpeed, s_c[0].alpha, s_c[0].wp);
        s_diagT = nowD;
        s_dirtyCnt[0] = s_dirtyCnt[1] = s_dispCnt = 0;
    }
}

void* displacementSrv() { return s_dispSrv; }
void* normalSrv() { return s_normSrv; }
bool ready() { return s_unpackedOnce; }

CascadeInfo cascadeInfo(int i) {
    CascadeInfo ci;
    if (i < 0 || i >= kCascades) return ci;
    ci.uvScaleX = ci.uvScaleY = 1.0f / (std::max)(s_c[i].tile, 1e-3f);
    ci.dispScale = s_c[i].dispScale;
    ci.normScale = s_c[i].normScale;
    return ci;
}

void shutdown() {
    SAFE_RELEASE(s_spectrum.cs); SAFE_RELEASE(s_modulate.cs);
    SAFE_RELEASE(s_butterfly.cs); SAFE_RELEASE(s_fft.cs);
    SAFE_RELEASE(s_transpose.cs); SAFE_RELEASE(s_unpack.cs);
    s_shaderGen = -1;
    SAFE_RELEASE(s_cb);
    SAFE_RELEASE(s_specSrv); SAFE_RELEASE(s_specUav); SAFE_RELEASE(s_specTex);
    SAFE_RELEASE(s_butterflySrv); SAFE_RELEASE(s_butterflyUav);
    SAFE_RELEASE(s_butterflyBuf);
    SAFE_RELEASE(s_fftUav); SAFE_RELEASE(s_fftBuf);
    SAFE_RELEASE(s_dispSrv); SAFE_RELEASE(s_dispUav); SAFE_RELEASE(s_dispTex);
    SAFE_RELEASE(s_normSrv); SAFE_RELEASE(s_normUav); SAFE_RELEASE(s_normTex);
    SAFE_RELEASE(s_foamUav); SAFE_RELEASE(s_foamBuf);
    s_butterflyDone = false;
    s_unpackedOnce = false;
    for (auto& c : s_c) { c.acc = 0; c.dirty = true; c.time = 120.0f; }
}

} // namespace dx11oceanfft

#endif
