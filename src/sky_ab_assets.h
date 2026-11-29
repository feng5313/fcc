// ============================================================================
// sky_ab_assets.h — (#2865 Phase9⑤父令) 参考体积云三资产**临时**装载器 + 统计
//
// 用途 = A/B 决定性对照: 把参考项目 D:\work\ref\godot-volumetric-cloud-demo-v2\
// cloud_sky\ 的 perlworlnoise.tga / worlnoise.bmp / weather.bmp 直接装进
// t7(形状噪声3D)/t10(detail 3D)/t9(天气瓦片) 三槽, 跑同一条 march, 由风主截图
// 判形态。形态定案后本文件整体撤除 (诊断件, 不进正式链路)。
//
// 只读解析器 (零依赖): TGA type2/type10 32bpp + BMP BI_RGB 24bpp; 输出统一
// top-down RGBA8, 通道保序 (BMP 存储 BGR → 输出 R/G/B 与参考加载后一致)。
// ============================================================================
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <vector>
#include <cmath>
#include <algorithm>   // (std::max) 防 windows 宏

namespace skyab {

struct Img {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;   // top-down, 4 字节/像素
};

static inline bool readWhole(const char* path, std::vector<uint8_t>& out) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return false; }
    out.resize((size_t)sz);
    size_t got = fread(out.data(), 1, (size_t)sz, f);
    fclose(f);
    return got == (size_t)sz;
}

// TGA: imageType 2 (stored 32bpp) / 10 (RLE 32bpp); descriptor bit5=1 ⇒ top-left
static inline bool loadTgaRgba(const char* path, Img& out, const char** why) {
    std::vector<uint8_t> b;
    if (!readWhole(path, b)) { *why = "open/fail"; return false; }
    if (b.size() < 18) { *why = "short hdr"; return false; }
    int idLen = b[0];
    int type = b[2];
    int w = (int)*(const uint16_t*)(b.data() + 12);
    int h = (int)*(const uint16_t*)(b.data() + 14);
    int bpp = b[16];
    int desc = b[17];
    if ((bpp != 32) || (type != 10 && type != 2) || w <= 0 || h <= 0) {
        *why = "not 32bpp tga type2/10";
        return false;
    }
    size_t pos = (size_t)18 + (size_t)idLen;
    out.w = w; out.h = h;
    out.rgba.assign((size_t)w * h * 4, 0);
    bool topLeft = (desc & 0x20) != 0;
    if (type == 2) {
        for (int y = 0; y < h; y++) {
            int sy = topLeft ? y : (h - 1 - y);          // 源行 → 目标行(top-down)
            for (int x = 0; x < w; x++) {
                size_t sp = pos + ((size_t)sy * w + x) * 4;
                size_t dp = ((size_t)y * w + x) * 4;
                out.rgba[dp + 0] = b[sp + 2];   // BGRA → RGBA
                out.rgba[dp + 1] = b[sp + 1];
                out.rgba[dp + 2] = b[sp + 0];
                out.rgba[dp + 3] = b[sp + 3];
            }
        }
        return true;
    }
    // RLE (type 10): 包头 bit7=run(同一像素重复 n 次, 后跟 1 个像素) / literal(后跟
    // n 个像素); **低7位 = packet_size - 1** ⇒ n = (c & 0x7f) + 1。旧写法 n = c & 0x7f
    // (且 n==0 continue) 每包少写 1 像素 ⇒ 尾部颜色字节被当成下一个包头, 高位为 1 的
    // 像素被误读成 run 包重复上百次 ⇒ 像素数溢出 → "too many pixels"/越界崩溃
    // (#2865 04:57 ACCESS_VIOLATION 真根因; python 独立解码同口径复现)。
    int x = 0, y = 0;
    while (y < h && pos < b.size()) {
        uint8_t cnt = b[pos++];
        bool run = (cnt & 0x80) != 0;
        int n = (cnt & 0x7f) + 1;
        size_t need = run ? 4 : (size_t)n * 4;
        if (pos + need > b.size()) { *why = "rle overflow"; return false; }
        for (int i = 0; i < n; i++) {
            // 越界防 (崩溃根因: y 递增到 h 时 h-1-y=-1 → size_t 天文数 → 越界写)
            if (y >= h || x >= w) { *why = "rle too many pixels"; return false; }
            const uint8_t* src = b.data() + pos + (run ? 0 : (size_t)i * 4);
            size_t ty = topLeft ? (size_t)y : (size_t)(h - 1 - y);
            size_t dp = (ty * (size_t)w + (size_t)x) * 4;
            out.rgba[dp + 0] = src[2];   // BGRA → RGBA
            out.rgba[dp + 1] = src[1];
            out.rgba[dp + 2] = src[0];
            out.rgba[dp + 3] = src[3];
            if (++x == w) { x = 0; y++; }
        }
        pos += need;
    }
    if (y != h || x != 0) { *why = "rle incomplete (pixel count mismatch)"; return false; }
    return true;
}

// BMP: BI_RGB 24bpp, bottom-up rows, stride 4 对齐
static inline bool loadBmpRgb24(const char* path, Img& out, const char** why) {
    std::vector<uint8_t> b;
    if (!readWhole(path, b)) { *why = "open/fail"; return false; }
    if (b.size() < 54 || b[0] != 'B' || b[1] != 'M') { *why = "not BMP"; return false; }
    uint32_t off = *(const uint32_t*)(b.data() + 10);
    int32_t w = *(const int32_t*)(b.data() + 18);
    int32_t h = *(const int32_t*)(b.data() + 22);
    uint32_t bpp = *(const uint32_t*)(b.data() + 28);
    uint32_t comp = *(const uint32_t*)(b.data() + 32);
    if (bpp != 24 || comp != 0 || w <= 0 || h <= 0) { *why = "not BI_RGB 24bpp"; return false; }
    out.w = w; out.h = h;
    out.rgba.assign((size_t)w * h * 4, 0);
    int stride = (w * 3 + 3) & ~3;
    for (int y = 0; y < h; y++) {
        size_t sp = off + (size_t)(h - 1 - y) * stride;   // BMP bottom-up → top-down
        for (int x = 0; x < w; x++) {
            size_t dp = ((size_t)y * w + x) * 4;
            out.rgba[dp + 0] = b[sp + (size_t)x * 3 + 2];   // BGR → RGB
            out.rgba[dp + 1] = b[sp + (size_t)x * 3 + 1];
            out.rgba[dp + 2] = b[sp + (size_t)x * 3 + 0];
            out.rgba[dp + 3] = 255;
        }
    }
    return true;
}

// ── RGBA 统计: 每通道 mean / std / grad(相邻差均值) + **分位阶梯** p10..p99 +
//    frac>0.85 / frac<0.35 + 每行 >0.7 连续段长度中位数 (团块尺度口径, 父令 05:29) ──
struct Stats {
    float mean[4] = {0, 0, 0, 0};
    float sd[4] = {0, 0, 0, 0};
    float grad[4] = {0, 0, 0, 0};
    float p[4][7] = {};   // p10/p25/p50/p75/p90/p95/p99
    float hi85[4] = {0, 0, 0, 0};
    float lo35[4] = {0, 0, 0, 0};
    float runMed[4] = {0, 0, 0, 0};   // >0.7 row-run median (px)
    float zc[4] = {0, 0, 0, 0};       // (#2865父令08:34) (v-μ) 沿 x 每行符号翻转次数均值
                                      //   = 特征频率代理; 3D 资产铺平后行宽=切片宽 ⇒
                                      //   与 CPU 烘焙 bakeLog 的 zc **同口径**可直接判等
    int n = 0;
};

// 分位阶梯的单一实现 — u8(参考资产) 与 16F(自烘回读) 同口径可比
static inline void statsFinish(int w, int h, const float* rgba, Stats& s) {
    const int n = w * h;
    if (n < 4) return;
    double sum[4] = {0, 0, 0, 0}, sq[4] = {0, 0, 0, 0}, gd[4] = {0, 0, 0, 0};
    long gcount = 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const float* p = rgba + ((size_t)y * w + x) * 4;
            for (int c = 0; c < 4; c++) { sum[c] += p[c]; sq[c] += p[c] * p[c]; }
            if (x + 1 < w) { const float* q = p + 4;
                for (int c = 0; c < 4; c++) gd[c] += fabs(p[c] - q[c]); gcount++; }
            if (y + 1 < h) { const float* q = p + (size_t)w * 4;
                for (int c = 0; c < 4; c++) gd[c] += fabs(p[c] - q[c]); gcount++; }
        }
    }
    s.n = n;
    std::vector<float> col(n);
    std::vector<int> runs;
    const int kPct[7] = {10, 25, 50, 75, 90, 95, 99};
    for (int c = 0; c < 4; c++) {
        double m = sum[c] / n;
        s.mean[c] = (float)m;
        s.sd[c] = (float)sqrt((std::max)(0.0, sq[c] / n - m * m));
        s.grad[c] = gcount ? (float)(gd[c] / gcount) : 0.0f;
        for (int i = 0; i < n; i++) col[i] = rgba[(size_t)i * 4 + c];
        std::sort(col.begin(), col.end());
        for (int k = 0; k < 7; k++) {
            size_t idx = (size_t)((double)kPct[k] / 100.0 * (double)(n - 1));
            s.p[c][k] = col[idx];
        }
        double hi = 0, lo = 0;
        for (int i = 0; i < n; i++) { if (col[i] > 0.85f) hi++; if (col[i] < 0.35f) lo++; }
        s.hi85[c] = (float)(hi / n);
        s.lo35[c] = (float)(lo / n);
        runs.clear();
        for (int y = 0; y < h; y++) {
            const float* row = rgba + (size_t)y * w * 4 + c;
            int len = 0;
            for (int x = 0; x < w; x++) {
                if (row[(size_t)x * 4] > 0.7f) len++;
                else if (len > 0) { runs.push_back(len); len = 0; }
            }
            if (len > 0) runs.push_back(len);
        }
        std::sort(runs.begin(), runs.end());
        s.runMed[c] = runs.empty() ? 0.0f
            : (float)runs[runs.size() / 2];   // >0.7 连续段长度中位数
        // zc: (v-μ) 沿 x 每行的符号翻转次数均值 (#2865父令08:34 频率判据)
        long long flips = 0;
        for (int y = 0; y < h; y++) {
            const float* row = rgba + (size_t)y * w * 4 + c;
            float prev = row[0] - (float)m;
            for (int x = 1; x < w; x++) {
                float d = row[(size_t)x * 4] - (float)m;
                if ((prev < 0.0f) != (d < 0.0f)) flips++;
                prev = d;
            }
        }
        s.zc[c] = h ? (float)((double)flips / (double)h) : 0.0f;
    }
}

static inline Stats statsU8(const Img& im) {
    Stats s;
    if (im.w < 2 || im.h < 2) return s;
    std::vector<float> f((size_t)im.w * im.h * 4);
    for (size_t i = 0; i < f.size(); i++) f[i] = (float)im.rgba[i] / 255.0f;
    statsFinish(im.w, im.h, f.data(), s);
    return s;
}

// RGBA16F 缓冲统计 (与 bakeHToF 同解码口径), 逐层/逐片可选由调用方铺平后传入
static inline float htof(uint16_t h) {
    unsigned sign = (h >> 15) & 1u, exp = (h >> 10) & 0x1fu, man = h & 0x3ffu;
    float v;
    if (exp == 0) v = ldexpf((float)man, -24);
    else if (exp == 31) v = man ? NAN : INFINITY;
    else v = ldexpf((float)(man | 0x400u), (int)exp - 25);
    return sign ? -v : v;
}

// ── GPU 资源创建 ────────────────────────────────────────────────────────────
// TEXTURE3D 不在本头创建: 本机驱动对 3D 纹理有前科 (#2100 typed UAV 全格式
// E_INVALIDARG), 参考片条走 dx11_sky.cpp::abMake3D —— 与自烘同一条已验证上传
// 路径 (CPU bakeMipChain 全链 + IMMUTABLE + 逐级 pitch), 不依赖驱动 GenerateMips。

static inline ID3D11Texture2D* makeTex2D(ID3D11Device* dev, const Img& im,
                                         ID3D11ShaderResourceView** srvOut,
                                         HRESULT* hrTexOut = nullptr,
                                         HRESULT* hrSrvOut = nullptr) {
    if (hrTexOut) *hrTexOut = S_OK;
    if (hrSrvOut) *hrSrvOut = S_OK;
    if (!dev || im.w <= 0 || im.h <= 0) { if (hrTexOut) *hrTexOut = E_POINTER; return nullptr; }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)im.w; td.Height = (UINT)im.h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA d = {};
    d.pSysMem = im.rgba.data();
    d.SysMemPitch = (UINT)im.w * 4;
    ID3D11Texture2D* tex = nullptr;
    HRESULT hrT = dev->CreateTexture2D(&td, &d, &tex);
    if (hrTexOut) *hrTexOut = hrT;
    if (FAILED(hrT) || !tex) return nullptr;
    *srvOut = nullptr;
    HRESULT hrS = dev->CreateShaderResourceView(tex, nullptr, srvOut);
    if (hrSrvOut) *hrSrvOut = hrS;   // (#2864 v-R4①) 旧版返回值被忽略 ⇒ 失败无凭
    if (FAILED(hrS) || !*srvOut) { tex->Release(); return nullptr; }
    return tex;
}

} // namespace skyab
