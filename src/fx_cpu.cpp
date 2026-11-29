// ============================================================================
// fx_cpu.cpp — GPU 调色/滤镜/美颜 shader 的 CPU 等价实现 (详见 fx_cpu.h)
// ============================================================================
#include "fx_cpu.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>

#include <nlohmann/json.hpp>  // sidecar "adjust" 解析(#13677)

#include "compat.h"          // P7: migrateImageMeta(sidecar读收口)
#include "str_convert.h"      // fcc::utf8ToPath(Unicode 安全路径)
#include "curve.h"  // sampleClosedCurve (CR采样/isRect直角化, 与编辑/看图同口径)

namespace fxcpu {
namespace {

inline float frac(float v) { return v - std::floor(v); }
inline float sat(float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); }
inline float smoothstep(float a, float b, float x) {
    if (a == b) return x >= b ? 1.f : 0.f;
    float t = sat((x - a) / (b - a));
    return t * t * (3.f - 2.f * t);
}

// 纹理采样(CLAMP, texel中心精确): uv∈[0,1] → 像素坐标
inline void texelAt(int w, int h, float u, float v, int& ix, int& iy) {
    float cu = std::min(std::max(u, 0.f), 1.f);
    float cv = std::min(std::max(v, 0.f), 1.f);
    ix = std::min(std::max((int)(cu * w - 0.5f), 0), w - 1);
    iy = std::min(std::max((int)(cv * h - 0.5f), 0), h - 1);
}

inline void samplePoint(const uint8_t* src, int w, int h, float u, float v, float rgb[3]) {
    int ix, iy; texelAt(w, h, u, v, ix, iy);
    const uint8_t* p = src + ((size_t)iy * w + ix) * 4;
    rgb[0] = p[0] / 255.f; rgb[1] = p[1] / 255.f; rgb[2] = p[2] / 255.f;
}

// 线性采样(CLAMP uv 后双线性插值) — halation 等亚像素偏移用
inline void sampleLinear(const uint8_t* src, int w, int h, float u, float v, float rgb[3]) {
    float cu = std::min(std::max(u, 0.f), 1.f);
    float cv = std::min(std::max(v, 0.f), 1.f);
    float fx = cu * w - 0.5f, fy = cv * h - 0.5f;
    float bx = std::floor(fx), by = std::floor(fy);
    float tx = fx - bx, ty = fy - by;
    int x0 = std::min(std::max((int)bx, 0), w - 1);
    int x1 = std::min(std::max((int)bx + 1, 0), w - 1);
    int y0 = std::min(std::max((int)by, 0), h - 1);
    int y1 = std::min(std::max((int)by + 1, 0), h - 1);
    for (int c = 0; c < 3; c++) {
        float a = src[((size_t)y0 * w + x0) * 4 + c] / 255.f;
        float b = src[((size_t)y0 * w + x1) * 4 + c] / 255.f;
        float cc = src[((size_t)y1 * w + x0) * 4 + c] / 255.f;
        float d = src[((size_t)y1 * w + x1) * 4 + c] / 255.f;
        rgb[c] = (a + (b - a) * tx) + ((cc + (d - cc) * tx) - (a + (b - a) * tx)) * ty;
    }
}

inline uint8_t toU8(float v) {
    return (uint8_t)(std::min(std::max(v, 0.f), 1.f) * 255.f + 0.5f);
}

// RGB → HSL / HSL → RGB (adjust_ps.hlsl / beauty_adjust_ps.hlsl 同实现)
inline float rgb2hslH(float r, float g, float b, float* sOut, float* lOut) {
    float maxc = std::max(r, std::max(g, b));
    float minc = std::min(r, std::min(g, b));
    float l = (maxc + minc) * 0.5f;
    float d = maxc - minc;
    float h = 0.f, s = 0.f;
    if (d > 1e-6f) {
        if (maxc == r) h = std::fmod((g - b) / d, 6.0f);
        else if (maxc == g) h = (b - r) / d + 2.0f;
        else h = (r - g) / d + 4.0f;
        h /= 6.0f;
        s = (l < 0.5f) ? d / (maxc + minc) : d / (2.0f - maxc - minc);
    }
    *sOut = s; *lOut = l;
    return h;
}
inline float hue2rgb(float p, float q, float t) {
    if (t < 0.f) t += 1.f;
    if (t > 1.f) t -= 1.f;
    if (t < 1.f / 6.f) return p + (q - p) * 6.f * t;
    if (t < 1.f / 2.f) return q;
    if (t < 2.f / 3.f) return p + (q - p) * (2.f / 3.f - t) * 6.f;
    return p;
}
inline void hsl2rgb(float h, float s, float l, float rgb[3]) {
    if (s < 1e-6f) { rgb[0] = rgb[1] = rgb[2] = l; return; }
    float q = (l < 0.5f) ? l * (1.f + s) : l + s - l * s;
    float p = 2.f * l - q;
    rgb[0] = hue2rgb(p, q, h + 1.f / 3.f);
    rgb[1] = hue2rgb(p, q, h);
    rgb[2] = hue2rgb(p, q, h - 1.f / 3.f);
}

// 噪声哈希 (iqhash, adjust_ps.hlsl)
inline float iqhash(float x, float y) {
    float px = std::fmod(x, 1024.f), py = std::fmod(y, 1024.f);
    return frac(std::sin(px * 127.1f + py * 311.7f) +
                std::sin(py * 269.5f + px * 183.3f) * 0.5f) * 43758.5453f;
}

// clamp(z,0,1) 的原函数 H(v) (poly_coverage_ps.hlsl)
inline float hInt(float v) {
    if (v <= 0.f) return 0.f;
    if (v >= 1.f) return v - 0.5f;
    return 0.5f * v * v;
}

// blur_ps.hlsl: 可分离高斯单方向 pass (H/V)
void blurPassDir(const uint8_t* src, uint8_t* dst, int w, int h, float radius, int dir) {
    float sigma = std::max(radius * 0.5f, 0.5f);
    int r = (int)std::ceil(radius);
    if (r > 16) r = 16;
    float wt[17]; float wsum = 1.f;
    for (int k = 1; k <= r; k++) {
        wt[k] = std::exp(-(float)(k * k) / (2.f * sigma * sigma));
        wsum += 2.f * wt[k];
    }
    const size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; i++) {
        int x = (int)(i % (size_t)w), y = (int)(i / (size_t)w);
        float acc[4] = {0.f, 0.f, 0.f, 0.f};
        for (int c = 0; c < 4; c++) acc[c] = src[i * 4 + c] / 255.f;   // weight0=exp(0)=1
        for (int k = 1; k <= r; k++) {
            int ox = dir == 0 ? k : 0, oy = dir == 1 ? k : 0;
            int ax = std::min(std::max(x + ox, 0), w - 1);
            int ay = std::min(std::max(y + oy, 0), h - 1);
            int bx = std::min(std::max(x - ox, 0), w - 1);
            int by = std::min(std::max(y - oy, 0), h - 1);
            const uint8_t* pa = src + ((size_t)ay * w + ax) * 4;
            const uint8_t* pb = src + ((size_t)by * w + bx) * 4;
            for (int c = 0; c < 4; c++) acc[c] += (pa[c] + pb[c]) / 255.f * wt[k];
        }
        float inv = 1.f / wsum;
        dst[i * 4 + 0] = (uint8_t)std::min(acc[0] * inv * 255.f + 0.5f, 255.f);
        dst[i * 4 + 1] = (uint8_t)std::min(acc[1] * inv * 255.f + 0.5f, 255.f);
        dst[i * 4 + 2] = (uint8_t)std::min(acc[2] * inv * 255.f + 0.5f, 255.f);
        dst[i * 4 + 3] = (uint8_t)std::min(acc[3] * inv * 255.f + 0.5f, 255.f);
    }
}

// halationGlow (adjust_ps.hlsl): 24点黄金角螺旋采样亮部
void halationGlow(const uint8_t* src, int w, int h, float u, float v, float out[3]) {
    const float GA = 2.39996323f;
    const float R = 0.030f;
    float acc[3] = {0.f, 0.f, 0.f};
    for (int i = 0; i < 24; i++) {
        float fi = (float)i;
        float r = R * std::sqrt((fi + 0.5f) / 24.f);
        float ang = GA * fi;
        float sc[3];
        sampleLinear(src, w, h, u + std::cos(ang) * r, v + std::sin(ang) * r, sc);
        float lum = sc[0] * 0.299f + sc[1] * 0.587f + sc[2] * 0.114f;
        float bp = sat((lum - 0.60f) / 0.40f);
        float k = bp * bp * (1.f - 0.6f * r / R);
        acc[0] += sc[0] * k; acc[1] += sc[1] * k; acc[2] += sc[2] * k;
    }
    out[0] = acc[0] * (4.f / 24.f); out[1] = acc[1] * (4.f / 24.f); out[2] = acc[2] * (4.f / 24.f);
}

// adjust_ps.hlsl: 调光调色 + 滤镜全链(源=src, 结果写dst; alpha直通)
void adjustPass(const uint8_t* src, uint8_t* dst, int w, int h, const fcp::FcpAdjustVals& a) {
    const float imgW = (float)w, imgH = (float)h;
    const size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; i++) {
        int x = (int)(i % (size_t)w), y = (int)(i / (size_t)w);
        float u = ((float)x + 0.5f) / imgW, v = ((float)y + 0.5f) / imgH;
        float rgb[3];
        samplePoint(src, w, h, u, v, rgb);
        float alpha = src[i * 4 + 3] / 255.f;

        if (a.he != 0.f) {
            float k = std::pow(2.f, a.he);
            rgb[0] *= k; rgb[1] *= k; rgb[2] *= k;
        }
        if (a.hh > 0.f) {
            float hlAmt = a.hh / 100.f;
            for (int c = 0; c < 3; c++) {
                if (rgb[c] > 0.5f) rgb[c] *= std::min(std::max(1.f - hlAmt * (rgb[c] - 0.5f) * 1.5f, 0.3f), 1.f);
            }
        }
        if (a.hs > 0.f) {
            float shAmt = a.hs / 100.f;
            for (int c = 0; c < 3; c++) {
                if (rgb[c] < 0.5f) rgb[c] *= std::min(std::max(1.f + shAmt * (0.5f - rgb[c]) * 1.5f, 1.f), 3.f);
            }
        }
        if (a.bb != 0.f) { rgb[0] += a.bb / 100.f; rgb[1] += a.bb / 100.f; rgb[2] += a.bb / 100.f; }
        if (a.bc != 0.f) {
            float cf = (a.bc + 100.f) / 100.f;
            for (int c = 0; c < 3; c++) rgb[c] = (rgb[c] - 0.5f) * cf + 0.5f;
        }
        if (a.sh != 0.f || a.ss != 0.f || a.sl != 0.f) {
            float s, l;
            float h = rgb2hslH(rgb[0], rgb[1], rgb[2], &s, &l);
            h = std::fmod(h + a.sh / 360.f + 1.f, 1.f);
            s = std::min(std::max(s + a.ss / 100.f, 0.f), 1.f);
            l = std::min(std::max(l + a.sl / 100.f, 0.f), 1.f);
            hsl2rgb(h, s, l, rgb);
        }
        float lRange = a.lw - a.lb;
        if (lRange > 1.f) {
            float ig = 1.f / std::max(a.lg, 0.01f);
            for (int c = 0; c < 3; c++) {
                float t = std::min(std::max((rgb[c] * 255.f - a.lb) / lRange, 0.f), 1.f);
                rgb[c] = std::pow(t, ig);
            }
        }
        if (a.ct != 0.f) {
            rgb[0] = std::min(std::max(rgb[0] + a.ct / 255.f, 0.f), 1.f);
            rgb[2] = std::min(std::max(rgb[2] - a.ct / 255.f, 0.f), 1.f);
        }
        if (a.ci != 0.f) rgb[1] = std::min(std::max(rgb[1] + a.ci / 255.f, 0.f), 1.f);

        // 锐化(unsharp mask, 源=原纹理)
        if (a.sa > 0.001f) {
            float c0[3]; samplePoint(src, w, h, u, v, c0);
            float b[3] = {0.f, 0.f, 0.f};
            for (int c = 0; c < 3; c++) {
                float r = src[((size_t)y * w + std::min(x + 1, w - 1)) * 4 + c] / 255.f;
                float l = src[((size_t)y * w + std::max(x - 1, 0)) * 4 + c] / 255.f;
                float dn = src[((size_t)std::min(y + 1, h - 1) * w + x) * 4 + c] / 255.f;
                float up = src[((size_t)std::max(y - 1, 0) * w + x) * 4 + c] / 255.f;
                b[c] = (r + l + dn + up) * 0.25f;
            }
            for (int c = 0; c < 3; c++) rgb[c] += (c0[c] - b[c]) * a.sa * 4.f;
        }

        if (a.fa > 0.001f) {
            float xt[3] = {
                rgb[0] * 0.96f + rgb[1] * 0.10f + rgb[2] * -0.06f,
                rgb[0] * 0.02f + rgb[1] * 0.95f + rgb[2] * 0.03f,
                rgb[0] * 0.02f + rgb[1] * 0.09f + rgb[2] * 0.89f};
            for (int c = 0; c < 3; c++) rgb[c] = rgb[c] + (sat(xt[c]) - rgb[c]) * a.fa;
            for (int c = 0; c < 3; c++) {
                float sc = rgb[c] * rgb[c] * (3.f - 2.f * rgb[c]);
                rgb[c] = rgb[c] + (sc - rgb[c]) * 0.5f * a.fa;
                float toeMask = smoothstep(0.30f, 0.0f, rgb[c]);
                rgb[c] = rgb[c] + ((0.05f + 0.95f * rgb[c]) - rgb[c]) * (toeMask * 0.85f * a.fa);
                float shMask = smoothstep(0.62f, 1.0f, rgb[c]);
                rgb[c] = rgb[c] + ((0.42f + 0.54f * rgb[c]) - rgb[c]) * (shMask * 0.8f * a.fa);
            }
            float lum = rgb[0] * 0.299f + rgb[1] * 0.587f + rgb[2] * 0.114f;
            float shW = smoothstep(0.55f, 0.0f, lum);
            float hlW = smoothstep(0.45f, 1.0f, lum);
            rgb[0] += (0.f * shW + 0.10f * hlW) * a.fa;
            rgb[1] += (0.03f * shW + 0.045f * hlW) * a.fa;
            rgb[2] += (0.07f * shW - 0.02f * hlW) * a.fa;
            float glow[3]; halationGlow(src, w, h, u, v, glow);
            rgb[0] += glow[0] * (a.fa * 1.0f * 0.55f);
            rgb[1] += glow[1] * (a.fa * 0.42f * 0.55f);
            rgb[2] += glow[2] * (a.fa * 0.22f * 0.55f);
        }

        if (a.vk > 0.001f) {
            float mr = rgb[0] * (1.f - rgb[0]) * 4.f;
            float mg = rgb[1] * (1.f - rgb[1]) * 4.f;
            float mb = rgb[2] * (1.f - rgb[2]) * 4.f;
            rgb[0] += (0.06f + 0.05f * mr) * a.vk;
            rgb[1] += (0.03f + 0.04f * mg) * a.vk;
            rgb[2] += (-0.10f * mb - 0.06f * (1.f - mb) * rgb[2]) * a.vk;
            float lum = rgb[0] * 0.299f + rgb[1] * 0.587f + rgb[2] * 0.114f;
            float blackW = 1.f - lum;
            rgb[0] += 0.09f * (blackW * blackW) * a.vk;
            rgb[1] += 0.07f * (blackW * blackW) * a.vk;
            rgb[2] += 0.03f * (blackW * blackW) * a.vk;
            float sep[3] = {
                rgb[0] * 0.393f + rgb[1] * 0.769f + rgb[2] * 0.189f,
                rgb[0] * 0.349f + rgb[1] * 0.686f + rgb[2] * 0.168f,
                rgb[0] * 0.272f + rgb[1] * 0.534f + rgb[2] * 0.131f};
            for (int c = 0; c < 3; c++) rgb[c] = rgb[c] + (sat(sep[c]) - rgb[c]) * 0.65f * a.vk;
            for (int c = 0; c < 3; c++) rgb[c] = rgb[c] * (1.f - 0.28f * a.vk) + 0.10f * a.vk;

            // 随机损伤: 划痕 + 霉斑 (scratchSeed 驱动)
            if (a.sd > 0.f) {
                int nScr = (int)std::floor(sat(a.vk) * 84.f + 0.001f);
                float px = (float)x, py = (float)y;
                for (int si = 0; si < nScr; si++) {
                    float fi = (float)si;
                    float hx = iqhash(a.sd + fi * 17.31f, 3.7f);
                    float hy = iqhash(a.sd + fi * 29.7f, 8.1f);
                    float hl = iqhash(a.sd + fi * 41.9f, 5.3f);
                    float ha = iqhash(a.sd + fi * 57.1f, 9.7f);
                    float hb = iqhash(a.sd + fi * 73.3f, 2.9f);
                    float ax = hx * imgW, ay = hy * imgH;
                    float ang = ha * 6.2832f;
                    float slen = (0.03f + 0.15f * hl) * imgH * sat(a.vk);
                    float bx = ax + std::cos(ang) * slen, by = ay + std::sin(ang) * slen;
                    float bax = bx - ax, bay = by - ay;
                    float baba = std::max(bax * bax + bay * bay, 1.f);   // shader: max(dot(ba,ba),1.0)
                    float dotp = (px - ax) * bax + (py - ay) * bay;
                    float t = sat(dotp / baba);
                    float dx = px - ax - bax * t, dy = py - ay - bay * t;
                    float d = std::sqrt(dx * dx + dy * dy);
                    if (d < 0.5f) {
                        float addv = (0.06f + 0.16f * hb) * (1.f - d / 0.5f) * a.vk;
                        rgb[0] += addv; rgb[1] += addv; rgb[2] += addv;
                    }
                }
                int nSpot = (int)std::floor(sat(a.vk) * 5.f + 0.001f);
                float px2 = (float)x, py2 = (float)y;
                for (int j = 0; j < nSpot; j++) {
                    float fj = (float)j;
                    float cx = iqhash(a.sd * 1.13f + fj * 23.7f, 41.3f) * imgW;
                    float cy = iqhash(a.sd * 1.13f + fj * 37.9f, 47.1f) * imgH;
                    float cr = iqhash(a.sd * 1.13f + fj * 51.1f, 13.9f);
                    float ct = iqhash(a.sd * 1.13f + fj * 67.3f, 19.3f);
                    float rad = 1.5f + 4.5f * cr;
                    float ir = 0.8f + 0.5f * iqhash(px2 * 0.9f + a.sd, py2 * 0.9f);
                    float ddx = px2 - cx, ddy = py2 - cy;
                    float d = std::sqrt(ddx * ddx + ddy * ddy) / (rad * ir);
                    float spot = smoothstep(1.0f, 0.55f, d);
                    if (spot > 0.001f) {
                        float lum2 = rgb[0] * 0.299f + rgb[1] * 0.587f + rgb[2] * 0.114f;
                        float mR, mG, mB;
                        if (ct < 0.5f) { mR = 0.32f * (0.4f + 0.8f * lum2); mG = 0.27f * (0.4f + 0.8f * lum2); mB = 0.19f * (0.4f + 0.8f * lum2); }
                        else { mR = 0.90f * (0.6f + 0.5f * lum2); mG = 0.87f * (0.6f + 0.5f * lum2); mB = 0.80f * (0.6f + 0.5f * lum2); }
                        float kk = spot * 0.6f * a.vk;
                        rgb[0] += (mR - rgb[0]) * kk;
                        rgb[1] += (mG - rgb[1]) * kk;
                        rgb[2] += (mB - rgb[2]) * kk;
                    }
                }
            }
        }

        if (a.na > 0.001f) {
            float lum = rgb[0] * 0.299f + rgb[1] * 0.587f + rgb[2] * 0.114f;
            float darkBoost = 1.f + (1.f - lum) * 0.8f;
            float strength = a.na * darkBoost * 0.35f;
            float px = (float)x, py = (float)y;
            rgb[0] += (iqhash(px + 31.7f, py) + iqhash(px, py + 48.9f) + iqhash(px + 7.3f, py + 22.1f) - 1.5f) * strength;
            rgb[1] += (iqhash(px + 73.2f, py + 5.f) + iqhash(px, py + 91.5f) + iqhash(px + 44.f, py + 33.f) - 1.5f) * strength;
            rgb[2] += (iqhash(px + 12.4f, py + 88.f) + iqhash(px + 99.f, py + 65.8f) + iqhash(px + 55.f, py + 11.f) - 1.5f) * strength;
        }

        if (a.va > 0.001f) {
            float dx = u - 0.5f, dy = v - 0.5f;
            float maxDiag = std::sqrt(0.5f * 0.5f + 0.5f * 0.5f);
            float dist = std::sqrt(dx * dx + dy * dy) / maxDiag;
            float vv = 1.f - smoothstep(std::max(0.001f, 1.f - a.vs), 1.f, dist) * a.va;
            rgb[0] *= vv; rgb[1] *= vv; rgb[2] *= vv;
        }

        dst[i * 4 + 0] = toU8(rgb[0]);
        dst[i * 4 + 1] = toU8(rgb[1]);
        dst[i * 4 + 2] = toU8(rgb[2]);
        dst[i * 4 + 3] = (uint8_t)(alpha * 255.f + 0.5f);
    }
}

// beauty_smooth_ps.hlsl: 双边磨皮(radius=4, 9x9核)
void beautySmoothPass(const uint8_t* src, uint8_t* dst, int w, int h, float strength) {
    const int radius = 4;
    const float imgW = (float)w, imgH = (float)h;
    const size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; i++) {
        int x = (int)(i % (size_t)w), y = (int)(i / (size_t)w);
        float u = ((float)x + 0.5f) / imgW, v = ((float)y + 0.5f) / imgH;
        float center[3]; samplePoint(src, w, h, u, v, center);
        float sum[3] = {center[0], center[1], center[2]};
        float wsum = 1.f;
        for (int dy = -radius; dy <= radius; dy++) {
            for (int dx = -radius; dx <= radius; dx++) {
                if (dx == 0 && dy == 0) continue;
                float sc[3];
                samplePoint(src, w, h, u + dx / imgW, v + dy / imgH, sc);
                float d2 = (float)(dx * dx + dy * dy);
                float sw = std::exp(-d2 * 0.25f);
                float diff2 = (center[0] - sc[0]) * (center[0] - sc[0]) +
                              (center[1] - sc[1]) * (center[1] - sc[1]) +
                              (center[2] - sc[2]) * (center[2] - sc[2]);
                float cw = std::exp(-diff2 / (2.f * 0.3f * 0.3f));
                float ww = sw * cw;
                sum[0] += sc[0] * ww; sum[1] += sc[1] * ww; sum[2] += sc[2] * ww;
                wsum += ww;
            }
        }
        float inv = 1.f / wsum;
        dst[i * 4 + 0] = toU8(center[0] + (sum[0] * inv - center[0]) * strength);
        dst[i * 4 + 1] = toU8(center[1] + (sum[1] * inv - center[1]) * strength);
        dst[i * 4 + 2] = toU8(center[2] + (sum[2] * inv - center[2]) * strength);
        dst[i * 4 + 3] = src[i * 4 + 3];
    }
}

// beauty_adjust_ps.hlsl: 美白/红润/细节锐化/亮眼(肤色mask)
void beautyAdjustPass(const uint8_t* src, uint8_t* dst, int w, int h,
                      const fcp::FcpAdjustVals& a) {
    const float imgW = (float)w, imgH = (float)h;
    const size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; i++) {
        int x = (int)(i % (size_t)w), y = (int)(i / (size_t)w);
        float u = ((float)x + 0.5f) / imgW, v = ((float)y + 0.5f) / imgH;
        float rgb[3]; samplePoint(src, w, h, u, v, rgb);

        float s, l;
        float hue = rgb2hslH(rgb[0], rgb[1], rgb[2], &s, &l);
        float hueMask = 1.f - smoothstep(0.05f, 0.15f, std::fabs(hue - 0.05f));
        float satMask = 1.f - smoothstep(0.3f, 0.6f, s);
        float lumMask = smoothstep(0.15f, 0.3f, l) * (1.f - smoothstep(0.9f, 1.f, l));
        float skin = hueMask * satMask * lumMask;

        if (a.yw > 0.001f) {
            float newL = std::min(std::max(l + a.yw * 0.12f * skin, 0.f), 1.f);
            float newS = std::min(std::max(s * (1.f - a.yw * 0.2f * skin), 0.f), 1.f);
            hsl2rgb(hue, newS, newL, rgb);
        }
        if (a.yr > 0.001f) {
            float s2, l2;
            float h2 = rgb2hslH(rgb[0], rgb[1], rgb[2], &s2, &l2);
            float newS = std::min(std::max(s2 + a.yr * 0.08f * skin, 0.f), 1.f);
            float newH = std::fmod(h2 + a.yr * 0.01f * skin + 1.f, 1.f);
            hsl2rgb(newH, newS, l2, rgb);
        }
        if (a.yp > 0.001f) {
            float b[3] = {0.f, 0.f, 0.f};
            for (int c = 0; c < 3; c++) {
                float r = src[((size_t)y * w + std::min(x + 1, w - 1)) * 4 + c] / 255.f;
                float lft = src[((size_t)y * w + std::max(x - 1, 0)) * 4 + c] / 255.f;
                float dn = src[((size_t)std::min(y + 1, h - 1) * w + x) * 4 + c] / 255.f;
                float up = src[((size_t)std::max(y - 1, 0) * w + x) * 4 + c] / 255.f;
                b[c] = (r + lft + dn + up) * 0.25f;
            }
            for (int c = 0; c < 3; c++) rgb[c] += (rgb[c] - b[c]) * a.yp * 3.f;
        }
        if (a.ye > 0.001f) {
            float lum = rgb[0] * 0.299f + rgb[1] * 0.587f + rgb[2] * 0.114f;
            float hlMask = smoothstep(0.5f, 0.85f, lum);
            for (int c = 0; c < 3; c++) rgb[c] = rgb[c] + (rgb[c] * (1.f + a.ye * 0.3f) - rgb[c]) * hlMask;
            float s3, l3;
            float h3 = rgb2hslH(rgb[0], rgb[1], rgb[2], &s3, &l3);
            s3 = std::min(std::max(s3 + a.ye * 0.05f * hlMask, 0.f), 1.f);
            hsl2rgb(h3, s3, l3, rgb);
        }
        dst[i * 4 + 0] = toU8(rgb[0]);
        dst[i * 4 + 1] = toU8(rgb[1]);
        dst[i * 4 + 2] = toU8(rgb[2]);
        dst[i * 4 + 3] = src[i * 4 + 3];
    }
}

}  // namespace

void applyEffectChain(const uint8_t* src, uint8_t* dst, int w, int h, const fcp::FcpAdjustVals& a) {
    const size_t n = (size_t)w * h * 4;
    if (!src || !dst || w <= 0 || h <= 0) return;
    if (!a.any()) { std::memcpy(dst, src, n); return; }

    std::vector<uint8_t> bufA(n), bufB(n);
    const uint8_t* cur = src;
    if (a.br > 0.5f) {
        blurPassDir(cur, bufA.data(), w, h, a.br, 0);   // 水平
        blurPassDir(bufA.data(), bufB.data(), w, h, a.br, 1);  // 垂直
        cur = bufB.data();
    }
    adjustPass(cur, bufA.data(), w, h, a);
    cur = bufA.data();
    // 与 renderer fcpGpuCompositeLayers 同口径: ys/yw/yr/ye 任一才进美颜链(yp单独不触发)
    bool hasBeauty = a.ys > 0.001f || a.yw > 0.001f || a.yr > 0.001f || a.ye > 0.001f;
    if (hasBeauty) {
        if (a.ys > 0.001f) {
            beautySmoothPass(cur, bufB.data(), w, h, a.ys);
            cur = bufB.data();
        }
        beautyAdjustPass(cur, dst, w, h, a);
    } else {
        std::memcpy(dst, cur, n);
    }
}

void polygonCoverage(const std::vector<float>& pts, int cw, int ch, std::vector<uint8_t>& out) {
    out.assign((size_t)cw * ch, 0);
    int n = (int)pts.size() / 2;
    if (n < 3 || cw <= 0 || ch <= 0) return;

    float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
    for (int i = 0; i < n; i++) {
        minX = std::min(minX, pts[i * 2]); maxX = std::max(maxX, pts[i * 2]);
        minY = std::min(minY, pts[i * 2 + 1]); maxY = std::max(maxY, pts[i * 2 + 1]);
    }
    int bx0 = std::max(0, (int)std::floor(minX));
    int by0 = std::max(0, (int)std::floor(minY));
    int bx1 = std::min(cw - 1, (int)std::ceil(maxX));
    int by1 = std::min(ch - 1, (int)std::ceil(maxY));
    if (bx1 < bx0 || by1 < by0) return;

    // 每行的边段裁剪结果(bucket): {x@rowTop, x@rowBot, d, h}
    struct Seg { float x0, x1, d, h; };
    std::vector<std::vector<Seg>> rows((size_t)by1 - by0 + 1);
    for (int i = 0; i < n; i++) {
        float px = pts[i * 2], py = pts[i * 2 + 1];
        int j = (i + 1) % n;
        float qx = pts[j * 2], qy = pts[j * 2 + 1];
        if (py == qy) continue;
        float segMin = std::min(py, qy), segMax = std::max(py, qy);
        int ry0 = std::max(by0, (int)std::floor(segMin));
        int ry1 = std::min(by1, (int)std::ceil(segMax) - 1);
        float d = (qy > py) ? 1.f : -1.f;
        float invDy = 1.f / (qy - py);
        for (int y = ry0; y <= ry1; y++) {
            float rowTop = (float)y, rowBot = rowTop + 1.f;
            float t0 = std::max(segMin, rowTop), t1 = std::min(segMax, rowBot);
            if (t1 <= t0) continue;
            Seg s;
            s.x0 = px + (qx - px) * (t0 - py) * invDy;
            s.x1 = px + (qx - px) * (t1 - py) * invDy;
            s.d = d; s.h = t1 - t0;
            rows[(size_t)y - by0].push_back(s);
        }
    }

    for (int y = by0; y <= by1; y++) {
        const std::vector<Seg>& rs = rows[(size_t)y - by0];
        if (rs.empty()) continue;
        uint8_t* rowOut = out.data() + (size_t)y * cw;
        for (int k = bx0; k <= bx1; k++) {
            float cov = 0.f;
            for (const Seg& s : rs) {
                float v0 = s.x0 - k, v1 = s.x1 - k;
                float dv = v1 - v0;
                float avg = (std::fabs(dv) < 1e-6f)
                    ? std::min(std::max((v0 + v1) * 0.5f, 0.f), 1.f)
                    : (hInt(v1) - hInt(v0)) / dv;
                cov += s.d * s.h * avg;
            }
            rowOut[k] = (uint8_t)(sat(std::fabs(cov)) * 255.f + 0.5f);
        }
    }
}

bool curveAnchorsCoverage(const std::vector<std::vector<std::pair<float, float>>>& anchors,
                          const std::vector<char>& isRect,
                          const std::vector<char>& isInverted,
                          int canvasW, int canvasH, std::vector<uint8_t>& out) {
    if (canvasW <= 0 || canvasH <= 0) return false;
    struct Info { std::vector<float> flat; bool inv; int area; };
    std::vector<Info> infos;
    for (size_t ci = 0; ci < anchors.size(); ci++) {
        const auto& group = anchors[ci];
        if (group.size() < 3) continue;
        bool r = ci < isRect.size() ? isRect[ci] != 0 : false;
        bool inv = ci < isInverted.size() ? isInverted[ci] != 0 : false;
        std::vector<ImVec2> pts;
        pts.reserve(group.size());
        for (const auto& p : group) pts.push_back({p.first, p.second});
        std::vector<ImVec2> sampled = sampleClosedCurve(pts, 8, r);
        if (sampled.size() < 3) continue;
        std::vector<float> flat;
        flat.reserve(sampled.size() * 2);
        float mnX = 1e9f, mnY = 1e9f, mxX = -1e9f, mxY = -1e9f;
        for (const auto& sp : sampled) {
            flat.push_back(sp.x * canvasW);
            flat.push_back(sp.y * canvasH);
            mnX = std::min(mnX, sp.x); mnY = std::min(mnY, sp.y);
            mxX = std::max(mxX, sp.x); mxY = std::max(mxY, sp.y);
        }
        infos.push_back({std::move(flat), inv, (int)((mxX - mnX) * (mxY - mnY) * canvasW * canvasH)});
    }
    if (infos.empty()) return false;
    std::sort(infos.begin(), infos.end(), [](const Info& a, const Info& b) { return a.area > b.area; });
    out.assign((size_t)canvasW * canvasH, 0);
    std::vector<uint8_t> cov;
    for (const auto& info : infos) {
        polygonCoverage(info.flat, canvasW, canvasH, cov);
        if (!info.inv) {
            for (size_t i = 0; i < cov.size(); i++) out[i] = (uint8_t)std::max(out[i], cov[i]);
        } else {
            for (size_t i = 0; i < cov.size(); i++)
                out[i] = (uint8_t)(out[i] * (255 - cov[i]) / 255);
        }
    }
    return true;
}

bool buildRangeMask(const std::vector<RangeSource>& refs, int canvasW, int canvasH,
                    std::vector<uint8_t>& out) {    if (canvasW <= 0 || canvasH <= 0) return false;
    out.assign((size_t)canvasW * canvasH, 0);
    bool any = false;
    for (const auto& r : refs) {
        std::vector<uint8_t> content;   // 画布空间层内容覆盖
        const bool isMaskL = (r.fccType == "mask");
        if (isMaskL) {
            // 蒙版层=完整RGBA像素(alpha直通=强度), 按放置坐标铺到画布
            if (r.w <= 0 || r.h <= 0 || !r.rgba || r.rgba->size() < (size_t)r.w * r.h * 4) continue;
            content.assign((size_t)canvasW * canvasH, 0);
            int dX0 = std::max(0, r.offX), dY0 = std::max(0, r.offY);
            int dX1 = std::min(canvasW, r.offX + r.w), dY1 = std::min(canvasH, r.offY + r.h);
            for (int cy = dY0; cy < dY1; cy++) {
                const uint8_t* srow = r.rgba->data() + ((size_t)(cy - r.offY) * r.w) * 4;
                uint8_t* drow = content.data() + (size_t)cy * canvasW;
                for (int cx = dX0; cx < dX1; cx++) drow[cx] = srow[(cx - r.offX) * 4 + 3];
            }
        } else if (r.vectorMode) {
            // (#2921) 矢量图线框层: 隐式像素蒙版=保存的矢量渲像素alpha直通
            // (同蒙版层rgba铺画布); 无渲像素回退eraseMask位图(=渲alpha落地副本)
            if (r.rgba && r.rgba->size() >= (size_t)r.w * r.h * 4) {
                content.assign((size_t)canvasW * canvasH, 0);
                int dX0 = std::max(0, r.offX), dY0 = std::max(0, r.offY);
                int dX1 = std::min(canvasW, r.offX + r.w), dY1 = std::min(canvasH, r.offY + r.h);
                for (int cy = dY0; cy < dY1; cy++) {
                    const uint8_t* srow = r.rgba->data() + ((size_t)(cy - r.offY) * r.w) * 4;
                    uint8_t* drow = content.data() + (size_t)cy * canvasW;
                    for (int cx = dX0; cx < dX1; cx++) drow[cx] = srow[(cx - r.offX) * 4 + 3];
                }
            } else {
                if (r.w <= 0 || r.h <= 0 || !r.eraseMask || r.eraseMask->size() < (size_t)r.w * r.h) continue;
                content.assign((size_t)canvasW * canvasH, 0);
                int dX0 = std::max(0, r.offX), dY0 = std::max(0, r.offY);
                int dX1 = std::min(canvasW, r.offX + r.w), dY1 = std::min(canvasH, r.offY + r.h);
                for (int cy = dY0; cy < dY1; cy++) {
                    const uint8_t* srow = r.eraseMask->data() + (size_t)(cy - r.offY) * r.w;
                    uint8_t* drow = content.data() + (size_t)cy * canvasW;
                    for (int cx = dX0; cx < dX1; cx++) drow[cx] = srow[cx - r.offX];
                }
            }
            if (r.inverted) {
                for (size_t i = 0; i < content.size(); i++) content[i] = (uint8_t)(255 - content[i]);
            }
        } else {
            // 线框层: #2778统一口径 — 锚点实时光栅化优先, 无锚点回退持久化位图
            if (!r.curves.empty()) {
                std::vector<std::vector<std::pair<float, float>>> parsedAnchors;
                std::vector<char> parsedRect, parsedInv, parsedOpen;
                fcp::parseFccCurvesAttr(r.curves, parsedAnchors, parsedRect, parsedInv,
                                        &parsedOpen);
                // (#2820/#13998风主令) 非闭合曲线不具限制范围功能: 从范围光栅化中剔除
                for (size_t oi = parsedOpen.size(); oi-- > 0;) {
                    if (!parsedOpen[oi]) continue;
                    parsedOpen.erase(parsedOpen.begin() + oi);
                    if (oi < parsedAnchors.size()) parsedAnchors.erase(parsedAnchors.begin() + oi);
                    if (oi < parsedRect.size()) parsedRect.erase(parsedRect.begin() + oi);
                    if (oi < parsedInv.size()) parsedInv.erase(parsedInv.begin() + oi);
                }
                if (parsedAnchors.empty()) continue;
                if (!curveAnchorsCoverage(parsedAnchors, parsedRect, parsedInv, canvasW, canvasH, content))
                    continue;
            } else {
                if (r.w <= 0 || r.h <= 0 || !r.eraseMask || r.eraseMask->size() < (size_t)r.w * r.h) continue;
                content.assign((size_t)canvasW * canvasH, 0);
                int dX0 = std::max(0, r.offX), dY0 = std::max(0, r.offY);
                int dX1 = std::min(canvasW, r.offX + r.w), dY1 = std::min(canvasH, r.offY + r.h);
                for (int cy = dY0; cy < dY1; cy++) {
                    const uint8_t* srow = r.eraseMask->data() + (size_t)(cy - r.offY) * r.w;
                    uint8_t* drow = content.data() + (size_t)cy * canvasW;
                    for (int cx = dX0; cx < dX1; cx++) drow[cx] = srow[cx - r.offX];
                }
            }
            if (r.inverted) {
                for (size_t i = 0; i < content.size(); i++) content[i] = (uint8_t)(255 - content[i]);
            }
        }
        for (size_t i = 0; i < content.size(); i++)
            if (content[i]) { out[i] = (uint8_t)std::max(out[i], content[i]); any = true; }
    }
    return any;
}

// sidecar 根 JSON: {dir}/.fcc_cache/{文件名}.fcc.json；.fcc 无 sidecar → 内嵌 metadata.json
// P7: 两个读路径都过 migrateImageMeta(与 curve.cpp sidecarJsonAt 同口径)
static nlohmann::json loadSidecarRoot(const std::string& imagePath) {
    size_t slash = imagePath.find_last_of("/\\");
    std::string dir = (slash != std::string::npos) ? imagePath.substr(0, slash) : "";
    std::string fn = (slash != std::string::npos) ? imagePath.substr(slash + 1) : imagePath;
    std::string cachePath = (dir.empty() ? ".fcc_cache" : dir + "/.fcc_cache") + "/" + fn + ".fcc.json";
    {
        std::ifstream jf(fcc::utf8ToPath(cachePath));
        if (jf) {
            try {
                nlohmann::json j;
                jf >> j;
                if (j.is_object()) {
                    compat::migrateImageMeta(j);
                    return j;
                }
            } catch (...) {}
        }
    }
    size_t dotPos = fn.find_last_of('.');
    std::string ext = (dotPos != std::string::npos) ? fn.substr(dotPos + 1) : "";
    for (auto& c : ext) c = (char)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    if (ext == "fcc") {
        std::string meta = fcp::loadFcpMetadata(imagePath);
        if (!meta.empty()) {
            try {
                nlohmann::json j = nlohmann::json::parse(meta);
                if (j.is_object()) {
                    compat::migrateImageMeta(j);
                    return j;
                }
            } catch (...) {}
        }
    }
    return nlohmann::json();
}

// "adjust" 节 → FcpAdjustVals（键表同 editor::adjustDataToJson; 非数值字段取默认）
static void fillAdjFromJson(const nlohmann::json& adj, fcp::FcpAdjustVals& out) {
    auto getF = [&](const char* k, float def) -> float {
        if (!adj.contains(k) || !adj[k].is_number()) return def;
        return adj[k].get<float>();
    };
    auto getI = [&](const char* k, int def) -> int {
        if (!adj.contains(k) || !adj[k].is_number()) return def;
        return (int)adj[k].get<double>();
    };
    out.he = getF("hdr_exposure", 0);
    out.hh = getF("hdr_highlight", 0);
    out.hs = getF("hdr_shadow", 0);
    out.bb = getF("bc_brightness", 0);
    out.bc = getF("bc_contrast", 0);
    out.sh = getF("hsl_hue", 0);
    out.ss = getF("hsl_saturation", 0);
    out.sl = getF("hsl_lightness", 0);
    out.lb = (float)getI("levels_black", 0);
    out.lw = (float)getI("levels_white", 255);
    out.lg = getF("levels_gamma", 1.0f);
    out.ct = getF("cb_temp", 0);
    out.ci = getF("cb_tint", 0);
    out.br = getF("blur_radius", 0);
    out.sa = getF("sharpen_amount", 0);
    out.na = getF("noise_amount", 0);
    out.va = getF("vignette_amount", 0);
    out.vs = getF("vignette_size", 1);
    out.fa = getF("film_amount", 0);
    out.vk = getF("vintage_amount", 0);
    out.sd = getF("scratch_seed", 0);
    out.ys = getF("beauty_smooth", 0);
    out.yw = getF("beauty_whiten", 0);
    out.yr = getF("beauty_redden", 0);
    out.yp = getF("beauty_sharpen", 0);
    out.ye = getF("beauty_eye_brighten", 0);
}

// (#13677) 单文件待起效调色参数: {dir}/.fcc_cache/{文件名}.fcc.json 的 "adjust"
// (键表同 editor::adjustDataToJson); .fcc 无 sidecar 时回退内嵌 metadata.json
bool adjustFromSidecar(const std::string& imagePath, fcp::FcpAdjustVals& out) {
    out = fcp::FcpAdjustVals{};
    if (imagePath.empty()) return false;
    nlohmann::json root = loadSidecarRoot(imagePath);
    if (!root.is_object() || !root.contains("adjust") || !root["adjust"].is_object())
        return false;
    fillAdjFromJson(root["adjust"], out);
    return out.any();
}

// (#13683/#13686) sidecar 决定画面的显示状态全集(调色 + 看图旋转 + 左右翻转)
bool sidecarVisualState(const std::string& imagePath, SidecarVisual& out) {
    out = SidecarVisual{};
    if (imagePath.empty()) return false;
    nlohmann::json root = loadSidecarRoot(imagePath);
    if (!root.is_object()) return false;
    if (root.contains("adjust") && root["adjust"].is_object()) {
        fillAdjFromJson(root["adjust"], out.adj);
        if (out.adj.any()) out.any = true;
    }
    if (root.contains("rotation") && root["rotation"].is_number()) {
        float deg = root["rotation"].get<float>();
        float norm = std::fmod(deg, 360.f);
        if (norm < 0.f) norm += 360.f;
        if (norm > 0.f) {
            out.rotationDeg = norm;   // 正值=屏幕顺时针(同 rotate_right → rotateBy90(+90))
            out.any = true;
        }
    }
    if (root.contains("flipH") && root["flipH"].is_boolean() && root["flipH"].get<bool>()) {
        out.flipH = true;
        out.any = true;
    }
    return out.any;
}

// (#13686) 烘焙看图旋转+水平翻转(语义同 curve.cpp normalizedToScreen/screenToNormalized:
// 先绕中心顺时针 rotDeg，再镜像屏幕 x；y 向下)。画外区域填黑(与看图黑底一致)
bool rotateFlipRGBA(std::vector<uint8_t>& buf, int& w, int& h, float rotDeg, bool flipH) {
    if (w <= 0 || h <= 0) return false;
    float norm = std::fmod(rotDeg, 360.f);
    if (norm < 0.f) norm += 360.f;
    if (!flipH && norm == 0.f) return false;   // 无显示变换

    float rad = norm * 3.14159265358979f / 180.f;
    float rc = cosf(rad), rs = sinf(rad);
    int ow = (int)(std::fabs((float)w * rc) + std::fabs((float)h * rs) + 0.5f);
    int oh = (int)(std::fabs((float)w * rs) + std::fabs((float)h * rc) + 0.5f);
    if (ow <= 0) ow = 1;
    if (oh <= 0) oh = 1;

    std::vector<uint8_t> out((size_t)ow * oh * 4, 0);
    for (int y = 0; y < oh; y++) {
        float dy = (float)y + 0.5f - oh * 0.5f;
        for (int x = 0; x < ow; x++) {
            float dx = (float)x + 0.5f - ow * 0.5f;
            if (flipH) dx = -dx;               // 屏幕水平镜像(图像中心轴)
            float lx = rc * dx + rs * dy;      // 逆旋转 → 源坐标
            float ly = -rs * dx + rc * dy;
            float sx = lx + w * 0.5f;
            float sy = ly + h * 0.5f;
            if (sx < 0.f || sy < 0.f || sx > (float)w || sy > (float)h) continue;
            int x0 = (int)sx, y0 = (int)sy;
            int x1 = std::min(x0 + 1, w - 1);
            int y1 = std::min(y0 + 1, h - 1);
            float tx = sx - (float)x0, ty = sy - (float)y0;
            const uint8_t* p00 = buf.data() + ((size_t)y0 * w + x0) * 4;
            const uint8_t* p10 = buf.data() + ((size_t)y0 * w + x1) * 4;
            const uint8_t* p01 = buf.data() + ((size_t)y1 * w + x0) * 4;
            const uint8_t* p11 = buf.data() + ((size_t)y1 * w + x1) * 4;
            uint8_t* o = out.data() + ((size_t)y * ow + x) * 4;
            for (int c = 0; c < 3; c++) {
                float top = p00[c] * (1.f - tx) + p10[c] * tx;
                float bot = p01[c] * (1.f - tx) + p11[c] * tx;
                o[c] = (uint8_t)(top * (1.f - ty) + bot * ty + 0.5f);
            }
            o[3] = 255;   // 缩略图不透明(JPEG)，画外黑底由初始化 0 提供
        }
    }
    buf = std::move(out);
    w = ow;
    h = oh;
    return true;
}

}  // namespace fxcpu
