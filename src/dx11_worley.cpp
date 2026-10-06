// ============================================================================
// dx11_worley.cpp — 可平铺程序化噪声图集 (#9656二轮 海洋worley / #9712 云形态)
// CPU 一次性生成 256x256 RGBA8 (各约 3ms), 懒创建; 纹理不可变共享只读。
// 通道布局见 dx11_worley.h 头注释。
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
ID3D11Texture2D* s_ctex = nullptr;      // 云形态图集 (#9712)
ID3D11ShaderResourceView* s_csrv = nullptr;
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

// 周期梯度噪声 (Perlin, quintic 缓动, 8 向梯度) — lattice 坐标取模 n → 可平铺
float perlinTile(float x, float y, int n, uint32_t seed) {
    static const float G[8][2] = { {1,0},{-1,0},{0,1},{0,-1},
                                   {0.7071f,0.7071f},{-0.7071f,0.7071f},
                                   {0.7071f,-0.7071f},{-0.7071f,-0.7071f} };
    int xi = (int)floorf(x), yi = (int)floorf(y);
    float fx = x - xi, fy = y - yi;
    float u = fx * fx * fx * (fx * (fx * 6.0f - 15.0f) + 10.0f);
    float v = fy * fy * fy * (fy * (fy * 6.0f - 15.0f) + 10.0f);
    int x0 = ((xi % n) + n) % n, y0 = ((yi % n) + n) % n;
    int x1 = (x0 + 1) % n, y1 = (y0 + 1) % n;
    float n0 = G[hash3((uint32_t)x0, (uint32_t)y0, seed) & 7][0] * fx
             + G[hash3((uint32_t)x0, (uint32_t)y0, seed) & 7][1] * fy;
    float n1 = G[hash3((uint32_t)x1, (uint32_t)y0, seed) & 7][0] * (fx - 1.0f)
             + G[hash3((uint32_t)x1, (uint32_t)y0, seed) & 7][1] * fy;
    float n2 = G[hash3((uint32_t)x0, (uint32_t)y1, seed) & 7][0] * fx
             + G[hash3((uint32_t)x0, (uint32_t)y1, seed) & 7][1] * (fy - 1.0f);
    float n3 = G[hash3((uint32_t)x1, (uint32_t)y1, seed) & 7][0] * (fx - 1.0f)
             + G[hash3((uint32_t)x1, (uint32_t)y1, seed) & 7][1] * (fy - 1.0f);
    float a = n0 + u * (n1 - n0), b = n2 + u * (n3 - n2);
    return a + v * (b - a);
}

// 可平铺 fbm: 倍频程频率×2^k 且周期同步×2^k (整数格 → 每级均可平铺)
float fbmTile(float x, float y, int baseCells, uint32_t seed, int oct) {
    float s = 0.0f, a = 0.5f, tot = 0.0f;
    for (int i = 0; i < oct; i++) {
        float m = (float)(1 << i);
        s += a * perlinTile(x * m, y * m, baseCells << i, seed + (uint32_t)i * 1013u);
        tot += a;
        a *= 0.5f;
    }
    return s / tot;
}

// 线性校正均值到 0.5 + 上界钳制 (perlin 近对称分布无削顶; worley 略有平台,
// 仅用于减性侵蚀通道, 影响可忽略)
void normalizeMean(std::vector<float>& v) {
    float mn = 1e9f, mx = -1e9f, sum = 0.0f;
    for (float x : v) { mn = std::min(mn, x); mx = std::max(mx, x); sum += x; }
    float mean = sum / v.size();
    float k = 0.50f / std::max(mean - mn, 1e-4f);        // 均值先线性校正到 0.5
    for (float& x : v) x = (x - mn) * k;
    for (float& x : v) x = std::min(x, 1.0f);            // 离群点上界钳制
}

void uploadTex(const std::vector<uint8_t>& px, int sz,
               ID3D11Texture2D** outTex, ID3D11ShaderResourceView** outSrv) {
    // #9656十六轮: 生成 mipmap 链 — 云/泡沫在掠射角(minification)采样
    // 无 mip 时高频 worley/perlin 混叠 = 白色细丝条纹 (风主: 严重倒退)
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = sz; td.Height = sz;
    td.MipLevels = 0;                    // 自动全链
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, outTex))) return;
    g_dx11.device->CreateShaderResourceView(*outTex, nullptr, outSrv);
    if (!*outSrv) { (*outTex)->Release(); *outTex = nullptr; return; }
    // 初始数据经 staging 上传 mip0, 再 GPU 生成 mips
    D3D11_TEXTURE2D_DESC st = td;
    st.MipLevels = 1;
    st.BindFlags = 0;
    st.Usage = D3D11_USAGE_STAGING;
    st.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    st.MiscFlags = 0;
    ID3D11Texture2D* stage = nullptr;
    if (FAILED(g_dx11.device->CreateTexture2D(&st, nullptr, &stage))) {
        (*outTex)->Release(); *outTex = nullptr;
        (*outSrv)->Release(); *outSrv = nullptr;
        return;
    }
    D3D11_MAPPED_SUBRESOURCE mp;
    if (SUCCEEDED(g_dx11.context->Map(stage, 0, D3D11_MAP_WRITE, 0, &mp))) {
        memcpy(mp.pData, px.data(), (size_t)sz * sz * 4);
        g_dx11.context->Unmap(stage, 0);
        // 只拷 mip0: CopyResource 要求两资源 mip 级数一致 (dst 自动全链
        // 9级 vs src staging 1级 → 静默 E_INVALIDARG → 纹理永久全黑,
        // 泡沫 worley 采样恒 0 = 岸沫/白帽全灭的根因), GenerateMips
        // 会从 mip0 生成整条链
        g_dx11.context->CopySubresourceRegion(*outTex, 0, 0, 0, 0, stage, 0,
                                              nullptr);
        g_dx11.context->GenerateMips(*outSrv);
    }
    stage->Release();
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

    uploadTex(px, SZ, &s_tex, &s_srv);
    if (!s_srv) return;

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MinLOD = 0;
    sd.MaxLOD = D3D11_FLOAT32_MAX;   // #9656十六轮: mip链可用 (旧0禁用)
    sd.MipLODBias = 0.0f;
    g_dx11.device->CreateSamplerState(&sd, &s_samp);
}

// 云形态图集 (#9712 洋葱纹/羽毛根治): Perlin 主导质量场 + 平滑扭曲场,
// worley 只保留 B 通道做减性边缘消蚀 — 通道布局见 dx11_worley.h 头注释
void generateCloud() {
    const int SZ = 256;
    std::vector<uint8_t> px((size_t)SZ * SZ * 4);
    std::vector<float> pr((size_t)SZ * SZ), pg((size_t)SZ * SZ),
                       pb((size_t)SZ * SZ), pa((size_t)SZ * SZ);
    const float worR = 0.30f;   // worley 结构占比 (perlin 0.70 主导 → 有机团块)
    for (int y = 0; y < SZ; y++) {
        for (int x = 0; x < SZ; x++) {
            float u = (float)x / SZ, v = (float)y / SZ;
            size_t i = (size_t)y * SZ + x;
            float per = fbmTile(u * 4.0f, v * 4.0f, 4, 0x51ED270Bu, 4);
            per = per * 1.25f + 0.5f;                       // [-0.7,0.7]→[0,1]
            float wl = 1.0f - worleyTile(u * 4.0f, v * 4.0f, 4, 0x9E3779B9u);
            pr[i] = per * (1.0f - worR) + std::min(wl, 1.0f) * worR;   // R: PW 质量场
            float g = fbmTile(u * 8.0f, v * 8.0f, 8, 0x2545F491u, 4);
            pg[i] = g * 1.25f + 0.5f;                       // G: 扭曲副/错相
            pb[i] = 1.0f - worleyTile(u * 16.0f, v * 16.0f, 16, 0xC2B2AE35u); // B: 侵蚀
            float a = fbmTile(u * 5.0f, v * 5.0f, 5, 0x27D4EB2Fu, 3);
            pa[i] = a * 1.25f + 0.5f;                       // A: 扭曲主 (平滑)
        }
    }
    std::vector<float>* chans[4] = { &pr, &pg, &pb, &pa };
    for (auto* c : chans) normalizeMean(*c);
    for (size_t i = 0; i < (size_t)SZ * SZ; i++) {
        px[i * 4 + 0] = (uint8_t)(pr[i] * 255.0f + 0.5f);
        px[i * 4 + 1] = (uint8_t)(pg[i] * 255.0f + 0.5f);
        px[i * 4 + 2] = (uint8_t)(pb[i] * 255.0f + 0.5f);
        px[i * 4 + 3] = (uint8_t)(pa[i] * 255.0f + 0.5f);
    }
    uploadTex(px, SZ, &s_ctex, &s_csrv);
}

} // namespace

ID3D11ShaderResourceView* srv() {
    if (!s_srv && g_dx11.device) generate();
    return s_srv;
}

ID3D11ShaderResourceView* srvCloud() {
    if (!s_csrv && g_dx11.device) generateCloud();
    return s_csrv;
}

ID3D11SamplerState* wrapSamp() {
    if (!s_samp && g_dx11.device) generate();
    return s_samp;
}

void shutdown() {
    if (s_tex) s_tex->Release();
    if (s_srv) s_srv->Release();
    if (s_ctex) s_ctex->Release();
    if (s_csrv) s_csrv->Release();
    if (s_samp) s_samp->Release();
    s_tex = nullptr; s_srv = nullptr;
    s_ctex = nullptr; s_csrv = nullptr;
    s_samp = nullptr;
}
} // namespace dx11worley

#endif // FCC_USE_DX11
