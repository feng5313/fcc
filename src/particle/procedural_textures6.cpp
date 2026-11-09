// ============================================================================
// procedural_textures6.cpp — 器物家族(#2605) 10种程序化纹理 256×256
//
// 行序约定: 数据行 y=0 ↔ mesh UV v=0(物体底部) — revsurf/sphere v=t
// 直接映射(行号=v·255, 无翻转)。u=经度[0,1], 接缝在u=0 — 噪声经
// 周期value noise(格点mod)保证经度无缝。
//
// 0 啤酒瓶: 棕玻璃+纸标(徽章/条码纹)+金箔颈+皇冠盖锯齿
// 1 易拉罐: 拉丝铝+红彩印白飘带+顶盖拉环面板
// 2 瓷花瓶: 白釉开片+青花(浪纹/缠枝/莲瓣/回纹口沿)
// 3 瓦罐:   陶土斑驳+拉坯轮纹+窑变斑点+深色口沿内腔
// 4 木箱:   立方体亮橙松木板条箱+框木钉列(#2662重做)
// 5 宝箱:   横橡木板+铁箍铆钉窄条+铜锁牌钥匙孔
// 6 油桶:   铁红漆+双筋高光+白警示标(火焰图腾)+锈斑
// 7 橡木桶: 立拼桶板+烙印椭圆标+镀锌箍铆钉
// 8 足球:   截角二十面体黑白纹(12五角+20六角Voronoi缝线)
// 9 网球:   荧光黄绒毛+白色球缝曲线(φ=1.05·sin2θ)
// ============================================================================
#include "procedural_textures.h"
#include "noise_engine.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ptex {
namespace {

const float PI6 = 3.14159265f;

// 周期value noise: 格点坐标按 period 取模 — u经度方向无缝
inline float vnoisePeriodic(float x, float y, int period) {
    int xi = (int)floorf(x), yi = (int)floorf(y);
    float xf = x - (float)xi, yf = y - (float)yi;
    auto h = [period](int a, int b) {
        a = ((a % period) + period) % period;
        return ptex::hash01(a * 73856093 + b * 19349663);
    };
    float u = smootherstep(xf), v = smootherstep(yf);
    return lerp(lerp(h(xi, yi), h(xi + 1, yi), u),
                lerp(h(xi, yi + 1), h(xi + 1, yi + 1), u), v);
}
// fbm(周期方向x): 3oct
inline float fbmP(float x, float y, int period, uint32_t seedShift) {
    float sum = 0.0f, amp = 0.5f;
    for (int o = 0; o < 3; o++) {
        sum += vnoisePeriodic(x, y + (float)seedShift * 0.017f, period << o)
               * amp;
        amp *= 0.5f;
        x *= 2.0f;
    }
    return sum;   // ≈[0,1]
}

struct ArtTex {
    Texture tex;
    int w, h;
    PerlinNoise2D pn;
    ArtTex(int size, uint32_t seed) : pn(seed) {
        tex.width = tex.height = size;
        tex.data.assign((size_t)size * size * 4, 0);
        w = h = size;
    }
    void put(int x, int y, int r, int g, int b) {
        if (x < 0 || x >= w || y < 0 || y >= h) return;
        uint8_t* p = &tex.data[((size_t)y * w + x) * 4];
        p[0] = (uint8_t)std::clamp(r, 0, 255);
        p[1] = (uint8_t)std::clamp(g, 0, 255);
        p[2] = (uint8_t)std::clamp(b, 0, 255);
        p[3] = 255;
    }
    void fill(int r, int g, int b) {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) put(x, y, r, g, b);
    }
    // 圆盘
    void disc(float cu, float cv, float ru, float rv, int r, int g, int b) {
        int x0 = std::max(0, (int)((cu - ru) * w)), x1 = std::min(w - 1, (int)((cu + ru) * w));
        int y0 = std::max(0, (int)((cv - rv) * h)), y1 = std::min(h - 1, (int)((cv + rv) * h));
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++) {
                float dx = ((float)x + 0.5f) / w - cu, dy = ((float)y + 0.5f) / h - cv;
                if (dx * dx / (ru * ru + 1e-9f) + dy * dy / (rv * rv + 1e-9f) <= 1.0f)
                    put(x, y, r, g, b);
            }
    }
    // 圆环描边(thick=归一化厚度分数0..1, 靠外缘)
    void ring(float cu, float cv, float ru, float rv, float thick, int r, int g, int b) {
        int x0 = std::max(0, (int)((cu - ru) * w)), x1 = std::min(w - 1, (int)((cu + ru) * w));
        int y0 = std::max(0, (int)((cv - rv) * h)), y1 = std::min(h - 1, (int)((cv + rv) * h));
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++) {
                float dx = ((float)x + 0.5f) / w - cu, dy = ((float)y + 0.5f) / h - cv;
                float d = dx * dx / (ru * ru + 1e-9f) + dy * dy / (rv * rv + 1e-9f);
                if (d <= 1.0f && d >= 1.0f - thick)
                    put(x, y, r, g, b);
            }
    }
};

// 拉丝金属: 横向细纹(周期方向)
static void brushedMetal(ArtTex& t, int y0, int y1, int br, int bg, int bb,
                         float amp) {
    for (int y = y0; y <= y1; y++) {
        float v = (float)y / t.h;
        for (int x = 0; x < t.w; x++) {
            float u = (float)x / t.w;
            float n = vnoisePeriodic(u * 48.0f, v * 220.0f, 48);
            float n2 = vnoisePeriodic(u * 140.0f, v * 700.0f, 140);
            int d = (int)((n - 0.5f) * 2.0f * amp + (n2 - 0.5f) * amp * 0.6f);
            t.put(x, y, br + d, bg + d, bb + d);
        }
    }
}

// 木板条竖纹(板条沿v): planks条数, grain噪声暗线
static void planksVertical(ArtTex& t, int x0, int x1, int y0, int y1,
                           int planks, int br, int bg, int bb,
                           int gr, int gg, int gb, int gapR, int gapG, int gapB,
                           uint32_t seed) {
    float pw = (float)(x1 - x0) / planks;
    for (int y = y0; y <= y1; y++) {
        float v = (float)y / t.h;
        for (int x = x0; x <= x1; x++) {
            float u = (float)x / t.w;
            float fu = ((float)x - x0) / pw;
            int pi = (int)fu;
            float inPlank = fu - pi;
            if (inPlank > 0.96f) {   // 板缝
                t.put(x, y, gapR, gapG, gapB);
                continue;
            }
            PerlinNoise2D pnp(seed + (uint32_t)pi * 131u);
            float g1 = pnp.noise(inPlank * 9.0f, v * 6.0f + pi * 3.7f);
            float g2 = pnp.noise(inPlank * 26.0f, v * 20.0f);
            float tone = 1.0f + (hash01((int)(pi * 97 + seed)) - 0.5f) * 0.14f
                       + g1 * 0.10f;
            // 木纹暗线: 噪声带状
            float line = (g2 > 0.42f) ? (g2 - 0.42f) * 2.2f : 0.0f;
            int r = (int)(br * tone - line * 26);
            int gg2 = (int)(bg * tone - line * 22);
            int b = (int)(bb * tone - line * 16);
            t.put(x, y, r, gg2, b);
        }
    }
}

}  // namespace (匿名辅助)
}  // namespace ptex

namespace ptex {
namespace art6 {

// 前向声明(实现于本文件后续段)
Texture makeBeerBottle(uint32_t seed);
Texture makeCan(uint32_t seed);
Texture makeVase(uint32_t seed);
Texture makeClayPot(uint32_t seed);
Texture makeCrate(uint32_t seed);
Texture makeChest(uint32_t seed);
Texture makeOilDrum(uint32_t seed);
Texture makeOakBarrel(uint32_t seed);
Texture makeSoccer(uint32_t seed);
Texture makeTennis(uint32_t seed);
Texture makeShard(int mat, uint32_t seed);

}  // namespace art6
}  // namespace ptex

namespace ptex {
// 公共入口 — kind 0..9器物 / 10..15碎片材质(木/金属/玻璃/瓷/陶/球皮)
Texture generateArtifactTexture(int kind, uint32_t seed) {
    using namespace art6;
    switch (kind) {
    case 0: return makeBeerBottle(seed);
    case 1: return makeCan(seed);
    case 2: return makeVase(seed);
    case 3: return makeClayPot(seed);
    case 4: return makeCrate(seed);
    case 5: return makeChest(seed);
    case 6: return makeOilDrum(seed);
    case 7: return makeOakBarrel(seed);
    case 8: return makeSoccer(seed);
    case 9: return makeTennis(seed);
    case 10: case 11: case 12: case 13: case 14: case 15:
        return makeShard(kind - 10, seed);
    default: return makeTennis(seed);
    }
}
}  // namespace ptex

// ============================================================================
// 器物纹理实现 — namespace art6
// ============================================================================
namespace ptex {
namespace art6 {

// ── 0 啤酒瓶: 棕玻璃瓶身+纸标+金箔颈+皇冠盖 ──
Texture makeBeerBottle(uint32_t seed) {
    ArtTex t(256, seed);
    for (int y = 0; y < 256; y++) {
        float v = (float)y / 255.0f;
        for (int x = 0; x < 256; x++) {
            float u = (float)x / 255.0f;
            int r, g, b;
            if (v < 0.02f) {                       // 底环
                r = 48; g = 20; b = 10;
            } else if (v < 0.83f) {                // 玻璃体
                // 纵向条纹+斑驳
                float n = vnoisePeriodic(u * 24.0f, v * 6.0f, 24);
                float n2 = fbmP(u * 5.0f, v * 4.0f, 5, seed);
                int d = (int)((n - 0.5f) * 14 + (n2 - 0.5f) * 10);
                float dk = (v > 0.40f && v < 0.52f) ? 8.0f : 0.0f;  // 肩部暗
                r = (int)(74 - dk + d); g = (int)(30 - dk * 0.5f + d * 0.6f);
                b = (int)(15 - dk * 0.3f + d * 0.4f);
            } else if (v < 0.855f) {               // 盖下沿锯齿(24瓣)
                float ph = u * 24.0f * 2.0f * PI6;
                float saw = 0.5f + 0.5f * sinf(ph);
                r = (int)(150 - saw * 55); g = (int)(146 - saw * 52);
                b = (int)(134 - saw * 46);
            } else if (v < 1.0f) {                 // 盖顶
                float n = fbmP(u * 8.0f, v * 14.0f, 8, seed + 7);
                int d = (int)((n - 0.5f) * 16);
                r = 172 + d; g = 167 + d; b = 152 + d;
            } else {
                r = 160; g = 155; b = 140;
            }
            // ── 金箔颈带(0.72–0.83)覆盖玻璃 ──
            if (v >= 0.72f && v < 0.83f) {
                float n = fbmP(u * 9.0f, v * 30.0f, 9, seed + 3);
                int d = (int)((n - 0.5f) * 46);
                r = 190 + d; g = 152 + (int)(d * 0.8f); b = 70 + (int)(d * 0.4f);
                if (v > 0.745f && v < 0.768f) {    // 红颈环
                    r = 168; g = 40; b = 30;
                }
            }
            t.put(x, y, r, g, b);
        }
    }
    // 瓶身压纹点环
    for (int i = 0; i < 18; i++)
        t.disc((float)i / 18.0f + 1.0f / 36.0f, 0.052f, 0.012f, 0.008f, 52, 20, 9);
    // ── 纸标(0.10–0.38) ──
    for (int y = 0; y < 256; y++) {
        float v = (float)y / 255.0f;
        if (v < 0.10f || v > 0.38f) continue;
        for (int x = 0; x < 256; x++) {
            float u = (float)x / 255.0f;
            float n = fbmP(u * 10.0f, v * 10.0f, 10, seed + 11);
            int d = (int)((n - 0.5f) * 10);
            int r = 240 + d, g = 231 + d, b = 208 + d;
            // 纸边暗角
            if (v < 0.115f || v > 0.365f) { r -= 26; g -= 24; b -= 20; }
            // 上金线/下红线
            if (v > 0.105f && v < 0.116f) { r = 196; g = 160; b = 84; }
            if (v > 0.352f && v < 0.362f) { r = 120; g = 30; b = 24; }
            t.put(x, y, r, g, b);
        }
    }
    // 红飘带横幅(v 0.28-0.34, 波浪边)
    for (int x = 0; x < 256; x++) {
        float u = (float)x / 255.0f;
        float wob = 0.012f * sinf(u * 2.0f * PI6 * 2.0f + 0.7f);
        for (int y = 0; y < 256; y++) {
            float v = (float)y / 255.0f;
            if (v > 0.285f + wob && v < 0.335f + wob) {
                float n = fbmP(u * 6.0f, v * 6.0f, 6, seed + 5);
                int d = (int)((n - 0.5f) * 12);
                t.put(x, y, 168 + d, 32 + (int)(d * 0.5f), 26 + (int)(d * 0.4f));
            }
        }
    }
    // 中央徽章: 金环+红心
    t.ring(0.5f, 0.308f, 0.085f, 0.055f, 0.30f, 200, 164, 88);
    t.disc(0.5f, 0.308f, 0.055f, 0.036f, 150, 35, 28);
    t.disc(0.5f, 0.308f, 0.020f, 0.013f, 216, 182, 110);
    // 文字条(抽象): 两行
    for (int x = 0; x < 256; x++) {
        float u = (float)x / 255.0f;
        for (int y = 0; y < 256; y++) {
            float v = (float)y / 255.0f;
            if (v > 0.205f && v < 0.218f) {
                float seg = fmodf(u * 6.0f + 0.13f * sinf(u * 20.0f), 1.0f);
                if (seg > 0.12f && seg < 0.86f) t.put(x, y, 72, 52, 40);
            }
            if (v > 0.235f && v < 0.248f) {
                float seg = fmodf(u * 4.4f + 0.1f, 1.0f);
                if (seg > 0.18f && seg < 0.74f) t.put(x, y, 72, 52, 40);
            }
            // 小字基线(v 0.16-0.18): 点状排
            if (v > 0.162f && v < 0.172f) {
                float seg = fmodf(u * 26.0f, 1.0f);
                if (seg > 0.3f && seg < 0.62f) t.put(x, y, 88, 64, 48);
            }
        }
    }
    return t.tex;
}

// ── 1 易拉罐: 拉丝铝+红彩印+顶盖 ──
Texture makeCan(uint32_t seed) {
    ArtTex t(256, seed);
    // 底环+下铝带+颈+盖
    brushedMetal(t, 0, 8, 95, 96, 98, 20);          // 底环
    brushedMetal(t, 9, 70, 186, 188, 192, 14);      // 下铝带 v~0.035-0.28
    brushedMetal(t, 200, 212, 196, 198, 202, 12);   // 颈 v~0.78-0.83
    // 盖 v>0.83
    for (int y = 213; y < 256; y++) {
        float v = (float)y / 255.0f;
        for (int x = 0; x < 256; x++) {
            float u = (float)x / 255.0f;
            float n = vnoisePeriodic(u * 30.0f, v * 60.0f, 30);
            int d = (int)((n - 0.5f) * 10);
            int r = 203 + d, g = 205 + d, b = 208 + d;
            if (v < 0.855f) { r = 222; g = 224; b = 227; }   // 翻缘亮环
            t.put(x, y, r, g, b);
        }
    }
    // 印刷带 v 0.30–0.78: 深红底
    for (int y = 71; y <= 199; y++) {
        float v = (float)y / 255.0f;
        for (int x = 0; x < 256; x++) {
            float u = (float)x / 255.0f;
            float n = fbmP(u * 6.0f, v * 5.0f, 6, seed);
            int d = (int)((n - 0.5f) * 10);
            t.put(x, y, 170 + d, 26 + (int)(d * 0.5f), 30 + (int)(d * 0.4f));
        }
    }
    // 白飘带双曲线+边框竖条+白盘logo
    for (int x = 0; x < 256; x++) {
        float u = (float)x / 255.0f;
        float c1 = 0.52f + 0.085f * sinf(u * 2.0f * PI6 + 1.2f);
        float c2 = 0.42f + 0.085f * sinf(u * 2.0f * PI6 + 3.9f);
        for (int y = 71; y <= 199; y++) {
            float v = (float)y / 255.0f;
            float n = vnoisePeriodic(u * 20.0f, v * 20.0f, 20);
            int d = (int)((n - 0.5f) * 8);
            if (fabsf(v - c1) < 0.013f) t.put(x, y, 238 + d, 236 + d, 232 + d);
            if (fabsf(v - c2) < 0.008f) t.put(x, y, 238 + d, 236 + d, 232 + d);
            if (u > 0.065f && u < 0.085f) t.put(x, y, 236 + d, 234 + d, 230 + d);
            if (u > 0.915f && u < 0.935f) t.put(x, y, 236 + d, 234 + d, 230 + d);
        }
    }
    // 白盘+红环+红条
    t.disc(0.44f, 0.545f, 0.105f, 0.155f, 238, 236, 232);
    t.ring(0.44f, 0.545f, 0.082f, 0.122f, 0.30f, 170, 26, 30);
    for (int y = 0; y < 256; y++) {
        float v = (float)y / 255.0f;
        if (v > 0.485f && v < 0.605f)
            for (int x = 0; x < 256; x++) {
                float u = (float)x / 255.0f;
                if (u > 0.415f && u < 0.465f) t.put(x, y, 170, 26, 30);
            }
    }
    // 小字点行
    for (int x = 0; x < 256; x++) {
        float u = (float)x / 255.0f;
        float seg = fmodf(u * 20.0f, 1.0f);
        if (seg > 0.2f && seg < 0.66f) t.put(x, 92, 236, 234, 230);
    }
    // 拉环面板(v0.90-0.97): 暗环+铆钉
    t.ring(0.5f, 0.933f, 0.145f, 0.036f, 0.5f, 168, 170, 174);
    t.disc(0.5f, 0.933f, 0.022f, 0.022f, 148, 150, 154);
    return t.tex;
}

// ── 2 瓷花瓶: 白釉开片+青花 ──
Texture makeVase(uint32_t seed) {
    ArtTex t(256, seed);
    PerlinNoise2D crackle(seed + 9);   // 开片噪声(提到循环外, 防逐像素构造)
    for (int y = 0; y < 256; y++) {
        float v = (float)y / 255.0f;
        for (int x = 0; x < 256; x++) {
            float u = (float)x / 255.0f;
            // 白釉
            float n = fbmP(u * 6.0f, v * 6.0f, 6, seed);
            int d = (int)((n - 0.5f) * 6);
            int r = 243 + d, g = 245 + d, b = 249 + d;
            // 开片纹: ridged noise细线
            float cn = crackle.noise(u * 11.0f, v * 11.0f);
            if (fabsf(cn) < 0.028f) { r = 208; g = 214; b = 224; }
            if (v > 0.935f) { r = 216; g = 221; b = 229; }   // 内腔
            t.put(x, y, r, g, b);
        }
    }
    const int CR = 30, CG = 56, CB = 138;   // 青花钴蓝
    // 足部双环
    for (int x = 0; x < 256; x++) {
        t.put(x, 9, CR, CG, CB); t.put(x, 10, CR, CG, CB);
        t.put(x, 14, CR, CG, CB); t.put(x, 15, CR, CG, CB);
    }
    // 浪纹带(v 0.10-0.20): 连续拱形
    for (int x = 0; x < 256; x++) {
        float u = (float)x / 255.0f;
        float arch = 0.5f + 0.5f * fabsf(sinf(u * PI6 * 12.0f));
        for (int y = 26; y <= 51; y++) {
            float v = (float)y / 255.0f;
            if (v < 0.10f + arch * 0.095f) t.put(x, y, CR, CG, CB);
        }
    }
    // 腹部缠枝云纹(0.24-0.52): 7个卷云单元
    for (int m = 0; m < 7; m++) {
        float cu = fmodf((float)m / 7.0f + 0.07f, 1.0f);
        float cv = 0.30f + 0.12f * hash01((int)(m * 31 + seed));
        for (int y = 0; y < 256; y++) {
            float v = (float)y / 255.0f;
            for (int x = 0; x < 256; x++) {
                float u = (float)x / 255.0f;
                float dx = u - cu;
                if (dx > 0.5f) dx -= 1.0f;
                if (dx < -0.5f) dx += 1.0f;
                float dy = v - cv;
                float d = sqrtf(dx * dx + dy * dy);
                float th = atan2f(dy, dx);
                float arm = 0.030f + 0.014f * (0.5f + 0.5f * sinf(th * 2.0f + m));
                if (fabsf(d - arm) < 0.007f) t.put(x, y, CR, CG, CB);
                if (d < 0.008f) t.put(x, y, CR, CG, CB);
                // 枝条: 相邻单元连线弧
                float nb = fmodf(cu + 1.0f / 7.0f, 1.0f);
                float mx = (cu + nb) * 0.5f;
                float dvx = nb - cu;
                if (dvx > 0.5f) dvx -= 1.0f;
                if (dvx < -0.5f) dvx += 1.0f;
                float dvy = (0.30f + 0.12f * hash01((int)(((m + 1) % 7) * 31 + seed))) - cv;
                float ln = sqrtf(dvx * dvx + dvy * dvy);
                float px = dx + (mx - cu), py = dy;
                float tt = (px * dvx + py * dvy) / (ln * ln + 1e-6f);
                if (tt > 0.1f && tt < 0.9f) {
                    float cxp = px - tt * dvx, cyp = py - tt * dvy;
                    if (sqrtf(cxp * cxp + cyp * cyp) < 0.0045f)
                        t.put(x, y, CR, CG, CB);
                }
            }
        }
    }
    // 莲瓣带(v 0.52-0.60): 下垂莲瓣描边
    for (int x = 0; x < 256; x++) {
        float u = (float)x / 255.0f;
        float fu = fmodf(u * 10.0f, 1.0f);          // 瓣内横坐标
        float half = 0.5f * (1.0f - fabsf(fu - 0.5f) * 2.0f * 0.8f);
        for (int y = 130; y <= 155; y++) {
            float v = (float)y / 255.0f;
            float petal = 1.0f - (v - 0.52f) / 0.08f;   // 1顶0底
            if (petal < 0.0f) continue;
            float wdt = half * petal;
            float dd = fabsf(fu - 0.5f);
            if (fabsf(dd - wdt) < 0.03f) t.put(x, y, CR, CG, CB);
        }
    }
    // 肩部双细线+颈小花+口沿回纹
    for (int x = 0; x < 256; x++) {
        t.put(x, 158, CR, CG, CB); t.put(x, 165, CR, CG, CB);
        t.put(x, 240, CR, CG, CB); t.put(x, 241, CR, CG, CB);
        // 回纹带(v0.915-0.935): 方波纹
        float u = (float)x / 255.0f;
        float sq = fmodf(u * 14.0f, 1.0f);
        bool on = (sq < 0.35f);
        if (on) { t.put(x, 233, CR, CG, CB); t.put(x, 234, CR, CG, CB); }
    }
    for (int m = 0; m < 5; m++) {
        float cu = fmodf((float)m / 5.0f + 0.1f, 1.0f);
        t.disc(cu, 0.76f, 0.014f, 0.020f, CR, CG, CB);
        t.ring(cu, 0.80f, 0.020f, 0.014f, 0.5f, CR, CG, CB);
    }
    return t.tex;
}

// ── 3 瓦罐(水缸): 陶土+全器轮纹+窑斑 ──
Texture makeClayPot(uint32_t seed) {
    ArtTex t(256, seed);
    for (int y = 0; y < 256; y++) {
        float v = (float)y / 255.0f;
        for (int x = 0; x < 256; x++) {
            float u = (float)x / 255.0f;
            float n = fbmP(u * 7.0f, v * 5.0f, 7, seed);
            int d = (int)((n - 0.5f) * 26);
            int r = 174 + d, g = 100 + (int)(d * 0.66f), b = 60 + (int)(d * 0.45f);
            // 拉坯轮纹(全器身v0.04~0.90, 水缸通体水平轮纹)
            float ringm = (v > 0.04f && v < 0.90f) ? 1.0f : 0.3f;
            d -= (int)(6.0f * ringm * (0.5f + 0.5f * sinf(v * 255.0f * 0.42f)));
            r = 174 + d; g = 100 + (int)(d * 0.66f); b = 60 + (int)(d * 0.45f);
            if (v < 0.025f) { r -= 18; g -= 14; b -= 10; }           // 底面/底沿火痕
            if (v > 0.955f && v < 0.978f) { r -= 42; g -= 26; b -= 14; } // 厚口沿暗釉
            if (v >= 0.978f) { r = 66; g = 38; b = 24; }              // 内壁(敞口暗)
            t.put(x, y, r, g, b);
        }
    }
    // 拉坯脊线两条(浅浮雕横棱, 替代旧绳压纹 — 水缸无绳纹)
    for (int x = 0; x < 256; x++) {
        float u = (float)x / 255.0f;
        int y0 = (int)(0.42f * 255.0f + sinf(u * 2.0f * PI6 * 2.0f) * 2.0f);
        int y1 = (int)(0.60f * 255.0f + sinf(u * 2.0f * PI6 * 2.0f) * 2.0f);
        for (int dy = 0; dy < 2; dy++) {
            t.put(x, y0 + dy, 142, 80, 46);
            t.put(x, y1 + dy, 142, 80, 46);
        }
    }
    // 窑变斑点
    for (int i = 0; i < 34; i++) {
        float hu = hash01((int)(i * 57 + seed));
        float hv = hash01((int)(i * 91 + seed + 5));
        float hv2 = hash01((int)(i * 131 + seed + 9));
        int r, g, b;
        if (hv2 > 0.7f) { r = 202; g = 150; b = 110; }   // 浅斑
        else { r = 110; g = 60; b = 34; }                // 深斑
        t.disc(hu, 0.08f + hv * 0.68f, 0.004f + hv2 * 0.006f,
               0.004f + hv2 * 0.006f, r, g, b);
    }
    return t.tex;
}

// ── 4 木箱(#2662重做, 参考Wooden_Crate.png): 立方体亮橙松木板条箱 ──
// 分区(与mesh kind4 UV矩形一致): FACE u[0.03,0.97]v[0.03,0.50] 5竖板 /
// SIDE v[0.53,0.72] 5竖板 / TOP v[0.75,0.90] 4横板 / FRAME v[0.93,0.995]
// 素木竖纹+中央钉列
Texture makeCrate(uint32_t seed) {
    ArtTex t(256, seed);
    t.fill(96, 70, 44);
    // 前後大区(y 8-127): 5竖板条(亮橙松木+竖木纹+中棕细缝, 参考图Wooden_Crate.png)
    planksVertical(t, 8, 247, 8, 127, 5, 204, 160, 108, 150, 114, 70,
                   92, 62, 36, seed);
    // 侧区(y 135-184): 5竖板条(稍暗一档=侧面受光差)
    planksVertical(t, 8, 247, 135, 184, 5, 192, 150, 100, 140, 106, 64,
                   92, 62, 36, seed + 3);
    // 顶底区(y 191-230): 4横板条(板沿u延伸, 缝沿v均布, 木纹沿u横线)
    for (int y = 191; y <= 230; y++) {
        float fv = ((float)y - 191.0f) / 39.0f;   // 区内v归一
        float fy = fv * 4.0f;
        int pi = (int)fy;
        float inP = fy - pi;
        if (pi > 3) { pi = 3; inP = 1.0f; }
        for (int x = 8; x <= 247; x++) {
            float u = (float)x / 255.0f;
            if (inP > 0.94f) { t.put(x, y, 88, 60, 34); continue; }
            PerlinNoise2D pnp(seed + 7 + (uint32_t)pi * 53u);
            float g1 = pnp.noise(u * 6.0f, inP * 24.0f);
            float g2 = pnp.noise(u * 3.0f, inP * 46.0f);
            float tone = 1.0f + (hash01((int)(pi * 41 + seed + 7)) - 0.5f)
                                * 0.12f + g1 * 0.08f;
            float line = (g2 > 0.42f) ? (g2 - 0.42f) * 2.0f : 0.0f;
            t.put(x, y, (int)(202 * tone - line * 24),
                      (int)(158 * tone - line * 20),
                      (int)(106 * tone - line * 14));
        }
    }
    // 框木条(y 237-254): 素木竖纹(u高频v低频=竖直纹线)
    for (int y = 237; y <= 254; y++) {
        float v = (float)y / 255.0f;
        for (int x = 8; x <= 247; x++) {
            float u = (float)x / 255.0f;
            PerlinNoise2D pnp(seed + 21);
            float g1 = pnp.noise(u * 42.0f, v * 5.0f);
            float g2 = pnp.noise(u * 90.0f, v * 11.0f);
            int d = (int)(g1 * 14 + g2 * 8);
            t.put(x, y, 188 + d, 148 + d, 98 + d);
        }
    }
    // 框钉列(中央v行, u均布8颗: 深坑+亮心高光)
    for (int i = 0; i < 8; i++) {
        float cu = 0.03f + ((float)i + 0.5f) / 8.0f * 0.94f;
        t.disc(cu, 0.9625f, 0.010f, 0.010f, 46, 34, 22);
        t.disc(cu, 0.9625f, 0.0045f, 0.0045f, 172, 162, 144);
    }
    return t.tex;
}

// ── 5 宝箱: 横橡木板+铁箍条+铜锁牌 ──
// 分区: face v[0.03,0.38] / lid v[0.40,0.70] / side v[0.72,0.86] /
// strap u[0.04-0.12]v[0.88-0.995] / lock u[0.40-0.60]v[0.88-0.995]
Texture makeChest(uint32_t seed) {
    ArtTex t(256, seed);
    t.fill(64, 42, 24);
    // 横橡木板三个区(face/lid/side共用风格): 板条沿u
    auto planksH = [&](int y0, int y1, int rows, uint32_t sd) {
        float ph = (float)(y1 - y0) / rows;
        for (int y = y0; y <= y1; y++) {
            float v = (float)y / 255.0f;
            for (int x = 5; x <= 250; x++) {
                float u = (float)x / 255.0f;
                float fy = ((float)y - y0) / ph;
                int pi = (int)fy;
                float inP = fy - pi;
                if (inP > 0.93f) { t.put(x, y, 44, 28, 16); continue; }
                PerlinNoise2D pnp(sd + (uint32_t)pi * 211u);
                float g1 = pnp.noise(u * 7.0f, inP * 22.0f);
                float g2 = pnp.noise(u * 20.0f, inP * 8.0f);
                float tone = 1.0f + (hash01((int)(pi * 41 + sd)) - 0.5f) * 0.16f + g1 * 0.08f;
                float line = (g2 > 0.40f) ? (g2 - 0.40f) * 2.0f : 0.0f;
                t.put(x, y, (int)(102 * tone - line * 24),
                         (int)(68 * tone - line * 20),
                         (int)(40 * tone - line * 14));
            }
        }
    };
    planksH(8, 97, 3, seed);          // face v0.03-0.38
    planksH(102, 179, 3, seed + 1);   // lid v0.40-0.70
    planksH(184, 219, 2, seed + 2);   // side v0.72-0.86
    // 铁箍窄条(u 10-31, y 225-254): 铁+铆钉
    for (int y = 225; y <= 254; y++)
        for (int x = 10; x <= 31; x++) {
            float v = (float)y / 255.0f, u = (float)x / 255.0f;
            float n = vnoisePeriodic(u * 8.0f, v * 40.0f, 8);
            int d = (int)((n - 0.5f) * 18);
            t.put(x, y, 56 + d, 58 + d, 63 + d);
        }
    for (int k = 0; k < 3; k++) {
        float cy = 0.895f + k * 0.045f;
        t.disc(0.08f, cy, 0.006f, 0.006f, 30, 31, 34);
        t.disc(0.08f, cy, 0.0025f, 0.0025f, 150, 152, 158);
    }
    // 铜锁牌(u 102-154, y 225-254): 黄铜+钥匙孔
    for (int y = 225; y <= 254; y++)
        for (int x = 102; x <= 154; x++) {
            float v = (float)y / 255.0f, u = (float)x / 255.0f;
            float n = vnoisePeriodic(u * 10.0f, v * 26.0f, 10);
            int d = (int)((n - 0.5f) * 14);
            int r = 150 + d, g = 124 + (int)(d * 0.8f), b = 70 + (int)(d * 0.5f);
            // 边框暗一圈
            if (x < 106 || x > 150 || y < 229 || y > 250) { r -= 30; g -= 26; b -= 18; }
            t.put(x, y, r, g, b);
        }
    // 钥匙孔: 圆+下槽
    t.disc(0.5f, 0.925f, 0.014f, 0.016f, 26, 22, 18);
    for (int y = 236; y <= 246; y++)
        for (int x = 124; x <= 131; x++) t.put(x, y, 26, 22, 18);
    // 锁牌顶部锁梁豁口(暗槽, y 225-231)
    for (int y = 225; y <= 231; y++)
        for (int x = 118; x <= 137; x++) t.put(x, y, 40, 30, 20);
    return t.tex;
}

// ── 6 油桶: 铁红漆+双筋+警示标+锈斑 ──
// 筋位(profile t 0.175-0.262 / 0.738-0.825)在v同域; 顶盘v>0.965
Texture makeOilDrum(uint32_t seed) {
    ArtTex t(256, seed);
    for (int y = 0; y < 256; y++) {
        float v = (float)y / 255.0f;
        for (int x = 0; x < 256; x++) {
            float u = (float)x / 255.0f;
            float n = fbmP(u * 6.0f, v * 5.0f, 6, seed);
            float n2 = vnoisePeriodic(u * 30.0f, v * 90.0f, 30);
            int d = (int)((n - 0.5f) * 18 + (n2 - 0.5f) * 10);
            int r = 156 + d, g = 34 + (int)(d * 0.5f), b = 28 + (int)(d * 0.4f);
            // 筋位高光带(crest v≈0.218/0.782) + 下阴影
            for (float cv : {0.218f, 0.782f}) {
                float dv = fabsf(v - cv);
                if (dv < 0.012f) { r += 26; g += 12; b += 6; }
                else if (dv < 0.030f && v > cv) { r -= 22; g -= 10; b -= 8; }
            }
            if (v > 0.965f) { r = 118; g = 26; b = 22; }   // 顶盘
            if (v < 0.035f) { r -= 30; g -= 10; b -= 8; }  // 底缘暗
            // 焊缝(u≈0)
            if (u < 0.012f || u > 0.994f) { r -= 24; g -= 8; b -= 6; }
            t.put(x, y, r, g, b);
        }
    }
    // (风主#12306: 删除白色警示标/符号图案 — 素铁红漆桶身+锈斑)
    // 锈斑(近底/近顶环带)
    for (int i = 0; i < 40; i++) {
        float hu = hash01((int)(i * 63 + seed));
        float hv = hash01((int)(i * 117 + seed + 3));
        float vv = (hv < 0.5f) ? 0.02f + hv * 0.16f : 0.86f + (hv - 0.5f) * 0.12f;
        t.disc(hu, vv, 0.008f + hv * 0.010f, 0.006f + hv * 0.008f,
               138, 78, 40);
    }
    return t.tex;
}

// ── 7 橡木桶: 立拼桶板+烙印标+镀锌箍 ──
// 分区: 板条全域 / hoop u[0.30-0.40]v[0.90-0.99] / bung u[0.44-0.52]v[0.90-0.99]
Texture makeOakBarrel(uint32_t seed) {
    ArtTex t(256, seed);
    for (int y = 0; y < 256; y++) {
        float v = (float)y / 255.0f;
        for (int x = 0; x < 256; x++) {
            float u = (float)x / 255.0f;
            int stave = std::min(15, (int)(u * 16.0f));
            float fu = u * 16.0f - stave;
            PerlinNoise2D pnp(seed + (uint32_t)stave * 173u);
            float g1 = pnp.noise(fu * 6.0f, v * 5.0f + stave);
            float g2 = pnp.noise(fu * 30.0f, v * 16.0f);
            float tone = 1.0f + (hash01((int)(stave * 53 + seed)) - 0.5f) * 0.12f
                       + g1 * 0.09f;
            float line = (g2 > 0.42f) ? (g2 - 0.42f) * 2.2f : 0.0f;
            int r = (int)(162 * tone - line * 26);
            int g = (int)(122 * tone - line * 22);
            int b = (int)(74 * tone - line * 15);
            if (fu > 0.955f) { r = 70; g = 48; b = 30; }     // 板缝
            if (v < 0.02f || v > 0.98f) { r = 122; g = 88; b = 52; } // 端面
            t.put(x, y, r, g, b);
        }
    }
    // 镀锌箍窄条(u 77-102, y 230-253): 钢+铆钉行
    for (int y = 230; y <= 253; y++)
        for (int x = 77; x <= 102; x++) {
            float v = (float)y / 255.0f, u = (float)x / 255.0f;
            float n = vnoisePeriodic(u * 10.0f, v * 60.0f, 10);
            int d = (int)((n - 0.5f) * 16);
            t.put(x, y, 60 + d, 62 + d, 66 + d);
        }
    for (int k = 0; k < 3; k++) {
        float cx = 0.315f + k * 0.035f;
        t.disc(cx, 0.942f, 0.004f, 0.004f, 34, 35, 38);
        t.disc(cx, 0.942f, 0.0018f, 0.0018f, 150, 152, 156);
    }
    // 木塞区(u 112-133, y 230-253): 素木
    for (int y = 230; y <= 253; y++)
        for (int x = 112; x <= 133; x++) {
            float v = (float)y / 255.0f, u = (float)x / 255.0f;
            float n = vnoisePeriodic(u * 12.0f, v * 8.0f, 12);
            int d = (int)((n - 0.5f) * 12);
            t.put(x, y, 150 + d, 110 + d, 64 + (int)(d * 0.6f));
        }
    // (风主#12306: 删除烙印符号图案+旧纸标签 — 素桶板+箍+塞)
    return t.tex;
}

// ── 8 足球: 截角二十面体黑白纹 ──
Texture makeSoccer(uint32_t seed) {
    ArtTex t(256, seed);
    const float PHI6 = 1.618034f;
    // 12 顶点单位向量
    float V[12][3] = {};
    {
        int n = 0;
        float base[6][3] = {
            {0, 1, PHI6}, {0, -1, PHI6}, {0, 1, -PHI6}, {0, -1, -PHI6},
            {1, PHI6, 0}, {-1, PHI6, 0},
        };
        // 用循环生成全部12: (0,±1,±φ),(±1,±φ,0),(±φ,0,±1)
        float cand[12][3];
        int k = 0;
        for (int sy = -1; sy <= 1; sy += 2) for (int sz = -1; sz <= 1; sz += 2) {
            cand[k][0] = 0; cand[k][1] = (float)sy; cand[k][2] = PHI6 * sz; k++;
        }
        for (int sx = -1; sx <= 1; sx += 2) for (int sy = -1; sy <= 1; sy += 2) {
            cand[k][0] = (float)sx; cand[k][1] = PHI6 * sy; cand[k][2] = 0; k++;
        }
        for (int sx = -1; sx <= 1; sx += 2) for (int sz = -1; sz <= 1; sz += 2) {
            cand[k][0] = PHI6 * sx; cand[k][1] = 0; cand[k][2] = (float)sz; k++;
        }
        for (int i = 0; i < 12; i++) {
            float l = sqrtf(cand[i][0] * cand[i][0] + cand[i][1] * cand[i][1]
                          + cand[i][2] * cand[i][2]);
            V[i][0] = cand[i][0] / l; V[i][1] = cand[i][1] / l; V[i][2] = cand[i][2] / l;
        }
        (void)base; (void)n;
    }
    // 20 面中心: 三顶点两两最小边距的三元组
    float F[20][3];
    {
        float dmin = 1e9f;
        for (int i = 0; i < 12; i++)
            for (int j = i + 1; j < 12; j++) {
                float dx = V[i][0] - V[j][0], dy = V[i][1] - V[j][1],
                      dz = V[i][2] - V[j][2];
                float d = dx * dx + dy * dy + dz * dz;
                if (d < dmin) dmin = d;
            }
        float d2 = dmin * 1.10f;
        int f = 0;
        for (int i = 0; i < 12 && f < 20; i++)
            for (int j = i + 1; j < 12 && f < 20; j++)
                for (int k = j + 1; k < 12 && f < 20; k++) {
                    auto dist2 = [&](int a, int b) {
                        float dx = V[a][0] - V[b][0], dy = V[a][1] - V[b][1],
                              dz = V[a][2] - V[b][2];
                        return dx * dx + dy * dy + dz * dz;
                    };
                    if (dist2(i, j) < d2 && dist2(j, k) < d2 && dist2(i, k) < d2) {
                        float sx = V[i][0] + V[j][0] + V[k][0];
                        float sy = V[i][1] + V[j][1] + V[k][1];
                        float sz = V[i][2] + V[j][2] + V[k][2];
                        float l = sqrtf(sx * sx + sy * sy + sz * sz);
                        F[f][0] = sx / l; F[f][1] = sy / l; F[f][2] = sz / l;
                        f++;
                    }
                }
    }
    auto dotp = [](const float* a, float bx, float by, float bz) {
        return a[0] * bx + a[1] * by + a[2] * bz;
    };
    // 最近32站距离
    auto nearest2 = [&](float dx, float dy, float dz, float& d1, float& d2,
                        bool& isVert) {
        d1 = 1e9f; d2 = 1e9f; isVert = false;
        for (int i = 0; i < 12; i++) {
            float d = acosf(std::clamp(dotp(V[i], dx, dy, dz), -1.0f, 1.0f));
            if (d < d1) { d2 = d1; d1 = d; isVert = true; }
            else if (d < d2) d2 = d;
        }
        for (int i = 0; i < 20; i++) {
            float d = acosf(std::clamp(dotp(F[i], dx, dy, dz), -1.0f, 1.0f));
            if (d < d1) { d2 = d1; d1 = d; isVert = false; }
            else if (d < d2) d2 = d;
        }
    };
    for (int y = 0; y < 256; y++) {
        float phi = (float)y / 255.0f * PI6;
        float sp = sinf(phi), cp = cosf(phi);
        for (int x = 0; x < 256; x++) {
            float th = (float)x / 255.0f * 2.0f * PI6;
            float dx = sp * cosf(th), dy = cp, dz = sp * sinf(th);
            float d1, d2; bool isVert;
            nearest2(dx, dy, dz, d1, d2, isVert);
            int r, g, b;
            // 截角二十面体: 顶点胞腔=五角形黑皮, 面心胞腔=六角形白皮,
            // 胞腔边界(d1≈d2)=缝线 — 纯Voronoi划分(非圆形黑斑)
            if (d2 - d1 < 0.030f) {          // 缝线(胞腔边界)
                r = 202; g = 202; b = 200;
            } else if (isVert) {             // 五角形黑皮
                r = 28; g = 28; b = 30;
                // 皮心微高光渐变(球面曲率观感)
                r += (int)((0.255f - d1) * 60);
                g += (int)((0.255f - d1) * 60);
                b += (int)((0.255f - d1) * 66);
            } else {                          // 白六角皮
                r = 240; g = 240; b = 238;
                // 皮革毛孔(高频散点, 连续性无关紧要)
                float sp = ptex::hash01(
                    (int)(dx * 421.0f) * 31 + (int)(dy * 421.0f) * 17
                    + (int)(dz * 421.0f) * 7 + (int)seed);
                int pd = (int)((sp - 0.5f) * 10);
                r += pd; g += pd; b += pd;
            }
            t.put(x, y, r, g, b);
        }
    }
    return t.tex;
}

// ── 9 网球: 荧光黄绒毛+白缝 ──
Texture makeTennis(uint32_t seed) {
    ArtTex t(256, seed);
    for (int y = 0; y < 256; y++) {
        float phi = (float)y / 255.0f * PI6 - PI6 * 0.5f;   // -π/2..π/2
        for (int x = 0; x < 256; x++) {
            float th = (float)x / 255.0f * 2.0f * PI6;
            // 绒毛: fbm(周期u)+hash散点
            float n = fbmP((float)x / 255.0f * 9.0f, (float)y / 255.0f * 9.0f,
                           9, seed);
            float n2 = ptex::hash01((int)((float)x * 3.1f + (float)y * 7.7f)
                                    + (int)seed);
            int d = (int)((n - 0.5f) * 20 + (n2 - 0.5f) * 16);
            int r = 208 + d, g = 232 + d, b = 58 + (int)(d * 0.3f);
            // 缝线: φ = 1.05·sin(2θ), 厚0.075
            float sc = 1.05f * sinf(2.0f * th);
            float dv = fabsf(phi - sc);
            if (dv < 0.075f) {
                r = 248; g = 248; b = 244;
                int s = (int)((n2 - 0.5f) * 10);
                r += s; g += s; b += s;
            } else if (dv < 0.105f) {
                r -= 16; g -= 14; b -= 6;   // 缝缘阴影
            }
            t.put(x, y, r, g, b);
        }
    }
    return t.tex;
}

// ── 10-15 碎片材质(器物碎裂子粒子, #2605风主#12292) ──
// 0木 1金属 2玻璃 3瓷 4陶 5球皮 — 断口/纤维/锈缘/釉残真实细节
Texture makeShard(int mat, uint32_t seed) {
    ArtTex t(256, seed);
    if (mat == 0) {
        // 木碎片: 顺纹板条+断口纤维拉丝(v<0.3||v>0.7带)
        for (int y = 0; y < 256; y++) {
            float v = (float)y / 255.0f;
            for (int x = 0; x < 256; x++) {
                float u = (float)x / 255.0f;
                float g = fbmP(u * 3.0f, v * 26.0f, 3, seed);
                int r = (int)(150 + g * 60), gg = (int)(108 + g * 48),
                    b = (int)(62 + g * 30);
                if (u < 0.07f || u > 0.93f) {          // 断口: 浅色纤维
                    float fb = vnoisePeriodic(u * 40.0f, v * 8.0f, 40);
                    r += 40 + (int)(fb * 30); gg += 34 + (int)(fb * 26);
                    b += 22 + (int)(fb * 18);
                }
                if (v < 0.30f || v > 0.68f) {          // 长缘撕裂纤维丝
                    float fb2 = vnoisePeriodic(u * 60.0f, v * 12.0f, 60);
                    if (fb2 > 0.55f) { r += 22; gg += 18; b += 12; }
                }
                t.put(x, y, r, gg, b);
            }
        }
    } else if (mat == 1) {
        // 金属碎片: 拉丝铝+漆面划痕+断口锈缘
        brushedMetal(t, 168, 172, 178, 182, 186, 10);
        for (int y = 0; y < 256; y++) {
            float v = (float)y / 255.0f;
            for (int x = 0; x < 256; x++) {
                float u = (float)x / 255.0f;
                if (u < 0.10f || u > 0.90f) {          // 断口锈氧化
                    float rust = vnoisePeriodic(u * 30.0f, v * 9.0f, 30);
                    if (rust > 0.42f) {
                        int k = (int)((rust - 0.42f) * 140);
                        t.put(x, y, 150 - k / 2, 96 - k * 3 / 5, 58 - k * 2 / 5);
                    }
                }
                if (v > 0.42f && v < 0.46f) {          // 残漆横带
                    float s = vnoisePeriodic(u * 50.0f, v * 6.0f, 50);
                    if (s > 0.35f) t.put(x, y, 128, 46, 38);
                }
            }
        }
    } else if (mat == 2) {
        // 玻璃碎片: 淡青透明+斜高光条+断口白霜+裂纹丝
        for (int y = 0; y < 256; y++) {
            float v = (float)y / 255.0f;
            for (int x = 0; x < 256; x++) {
                float u = (float)x / 255.0f;
                int r = 196, g = 224, b = 228;
                float hl = fabsf((u * 2.2f + v * 1.4f)
                                 - floorf(u * 2.2f + v * 1.4f + 0.5f));
                if (hl < 0.06f) { r = 240; g = 250; b = 252; }  // 斜高光
                float cr = 1.0f - fabsf(vnoisePeriodic(u * 8.0f, v * 8.0f, 8)
                                         * 2.0f - 1.0f);
                if (cr > 0.88f) { r -= 60; g -= 44; b -= 40; }  // 裂纹丝
                if (u < 0.08f || u > 0.92f) {          // 断口白霜
                    float fr = vnoisePeriodic(u * 46.0f, v * 10.0f, 46);
                    r = 232; g = 240; b = 242;
                    if (fr > 0.5f) { r -= 18; g -= 20; b -= 18; }
                }
                t.put(x, y, r, g, b);
            }
        }
    } else if (mat == 3) {
        // 瓷碎片: 白釉+青花残段+断口粗糙胎
        for (int y = 0; y < 256; y++) {
            float v = (float)y / 255.0f;
            for (int x = 0; x < 256; x++) {
                float u = (float)x / 255.0f;
                float n = fbmP(u * 6.0f, v * 6.0f, 6, seed + 2);
                int r = 240 + (int)((n - 0.5f) * 10);
                int g = 242 + (int)((n - 0.5f) * 10);
                int b = 238 + (int)((n - 0.5f) * 8);
                if (v > 0.34f && v < 0.58f) {          // 青花残段笔触
                    float bw = fbmP(u * 9.0f, v * 7.0f, 9, seed + 8);
                    if (bw > 0.52f && vnoisePeriodic(u * 24.0f, v * 4.0f, 24) > 0.30f) {
                        int k = (int)((bw - 0.52f) * 160);
                        r = 96 - k * 2 / 5; g = 128 - k / 2; b = 172 - k * 3 / 5;
                    }
                }
                if (u < 0.09f || u > 0.91f) {          // 断口露胎
                    float fr = vnoisePeriodic(u * 38.0f, v * 11.0f, 38);
                    r = 176 + (int)(fr * 26); g = 164 + (int)(fr * 24);
                    b = 148 + (int)(fr * 20);
                }
                t.put(x, y, r, g, b);
            }
        }
    } else if (mat == 4) {
        // 陶碎片: 陶土+轮纹+断口深色胎
        for (int y = 0; y < 256; y++) {
            float v = (float)y / 255.0f;
            for (int x = 0; x < 256; x++) {
                float u = (float)x / 255.0f;
                float n = fbmP(u * 7.0f, v * 7.0f, 7, seed + 4);
                int r = (int)(168 + n * 34), g = (int)(118 + n * 26),
                    b = (int)(74 + n * 18);
                float ringm = vnoisePeriodic(u * 3.0f, v * 20.0f, 3);
                if (ringm > 0.62f) { r -= 14; g -= 10; b -= 7; }  // 轮纹
                if (u < 0.08f || u > 0.92f) {          // 断口
                    float fr = vnoisePeriodic(u * 42.0f, v * 9.0f, 42);
                    r = 96 + (int)(fr * 24); g = 62 + (int)(fr * 18);
                    b = 36 + (int)(fr * 12);
                }
                t.put(x, y, r, g, b);
            }
        }
    } else {
        // 球皮碎片: 灰白皮面+白缝残段+撕缘磨损(黑白/荧光黄母色不可知,
        // 中性灰白+缝段双材质通用)
        for (int y = 0; y < 256; y++) {
            float v = (float)y / 255.0f;
            for (int x = 0; x < 256; x++) {
                float u = (float)x / 255.0f;
                float n = fbmP(u * 8.0f, v * 8.0f, 8, seed + 6);
                int r = 176 + (int)((n - 0.5f) * 26);
                int g = 178 + (int)((n - 0.5f) * 26);
                int b = 172 + (int)((n - 0.5f) * 24);
                float seam = fabsf((u * 2.0f + 0.35f * sinf(v * 6.28f))
                                   - floorf(u * 2.0f + 0.35f * sinf(v * 6.28f) + 0.5f));
                if (seam < 0.045f) { r = 240; g = 240; b = 234; }  // 白缝段
                if (u < 0.07f || u > 0.93f) {          // 撕缘磨损
                    float fr = vnoisePeriodic(u * 44.0f, v * 10.0f, 44);
                    if (fr > 0.45f) { r -= 26; g -= 24; b -= 20; }
                }
                t.put(x, y, r, g, b);
            }
        }
    }
    return t.tex;
}

}  // namespace art6
}  // namespace ptex
