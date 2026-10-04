// ============================================================================
// dx11_worley.cpp — 可平铺 worley 图集实现 (#9656二轮)
// CPU 一次性生成 256x256 RGBA8 (约 3ms), 懒创建; 纹理不可变共享只读。
// ============================================================================
#include "dx11_worley.h"

#ifdef FCC_USE_DX11

#include "dx11_context.h"
#include <cmath>
#include <cstdint>
#include <vector>
#include <algorithm>

namespace dx11worley {

namespace {

ID3D11Texture2D* s_tex = nullptr;
ID3D11ShaderResourceView* s_srv = nullptr;
ID3D11SamplerState* s_samp = nullptr;

// 32bit 整数 hash (xorshift 混合) — cell 特征点
inline uint32_t hash3(uint32_t x, uint32_t y, uint32_t s) {
    uint32_t h = x * 374761393u + y * 668265263u + s * 1274126177u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

// 可平铺 worley 距离 — n x n cell 周期域, 返回最近特征点距离 [0, ~0.9]
// 坐标 x,y ∈ [0,n) cell 空间; wrap 用周期 cell index hash (特征点在连续
// 坐标系, 周期重复处距离一致 → 平铺无缝)
float worleyTile(float x, float y, int n, uint32_t seed) {
    int cx = (int)floorf(x), cy = (int)floorf(y);
    float best = 1e9f;
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            int gx = cx + dx, gy = cy + dy;
            int wx = ((gx % n) + n) % n, wy = ((gy % n) + n) % n;
            uint32_t h = hash3((uint32_t)wx, (uint32_t)wy, seed);
            float px = gx + (h & 1023u) * (1.0f / 1023.0f);
            float py = gy + ((h >> 10) & 1023u) * (1.0f / 1023.0f);
            float ddx = px - x, ddy = py - y;
            float d = ddx * ddx + ddy * ddy;
            if (d < best) best = d;
        }
    }
    return sqrtf(best);
}

void generate() {
    const int SZ = 256;
    std::vector<uint8_t> px((size_t)SZ * SZ * 4);
    // 每通道独立收集 → 均值/方差归一 (值=1-d, 均值调到 ~0.50)
    struct Chan { int cells; uint32_t seed; std::vector<float> v; };
    Chan ch[4] = {
        {4,  0x9E3779B9u, {}},   // R 低频
        {8,  0x85EBCA6Bu, {}},   // G 中频
        {16, 0xC2B2AE35u, {}},   // B 高频
        {5,  0x27D4EB2Fu, {}},   // A 相位2 (seed 去相关)
    };
    for (int c = 0; c < 4; c++) ch[c].v.resize((size_t)SZ * SZ);
    for (int y = 0; y < SZ; y++) {
        for (int x = 0; x < SZ; x++) {
            for (int c = 0; c < 4; c++) {
                float wx = worleyTile(x * (float)ch[c].cells / SZ,
                                      y * (float)ch[c].cells / SZ,
                                      ch[c].cells, ch[c].seed);
                ch[c].v[(size_t)y * SZ + x] = 1.0f - wx;   // 细胞中心亮
            }
        }
    }
    // 归一: 每通道 min→0 / max→1 后线性校正均值 0.50 (thr 公式复用)
    for (int c = 0; c < 4; c++) {
        float mn = 1e9f, mx = -1e9f, sum = 0.0f;
        for (float v : ch[c].v) {
            mn = std::min(mn, v); mx = std::max(mx, v); sum += v;
        }
        float mean = sum / ch[c].v.size();
        float k = 0.50f / std::max(mean - mn, 1e-4f);   // 拉伸均值到 0.5
        for (size_t i = 0; i < ch[c].v.size(); i++) {
            float v = (ch[c].v[i] - mn) * k;
            ch[c].v[i] = std::min(v, 1.0f);
        }
    }
    for (size_t i = 0; i < (size_t)SZ * SZ; i++) {
        px[i * 4 + 0] = (uint8_t)(ch[0].v[i] * 255.0f + 0.5f);
        px[i * 4 + 1] = (uint8_t)(ch[1].v[i] * 255.0f + 0.5f);
        px[i * 4 + 2] = (uint8_t)(ch[2].v[i] * 255.0f + 0.5f);
        px[i * 4 + 3] = (uint8_t)(ch[3].v[i] * 255.0f + 0.5f);
    }

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = SZ; td.Height = SZ;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA srd = {};
    srd.pSysMem = px.data();
    srd.SysMemPitch = SZ * 4;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, &srd, &s_tex))) return;

    D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = td.Format;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    if (FAILED(g_dx11.device->CreateShaderResourceView(s_tex, &sv, &s_srv))) {
        s_tex->Release(); s_tex = nullptr;
        return;
    }
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MinLOD = 0; sd.MaxLOD = 0;
    g_dx11.device->CreateSamplerState(&sd, &s_samp);
}

} // namespace

ID3D11ShaderResourceView* srv() {
    if (!s_srv && g_dx11.device) generate();
    return s_srv;
}

ID3D11SamplerState* wrapSamp() {
    if (!s_samp && g_dx11.device) generate();
    return s_samp;
}

void shutdown() {
    if (s_tex) s_tex->Release();
    if (s_srv) s_srv->Release();
    if (s_samp) s_samp->Release();
    s_tex = nullptr; s_srv = nullptr; s_samp = nullptr;
}

} // namespace dx11worley

#endif // FCC_USE_DX11
