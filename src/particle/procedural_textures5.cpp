// ============================================================================
// procedural_textures5.cpp — 程序化昆虫翅膀贴图 (彻底重写v3)
// 10种昆虫，每种独特形态+纹理图案
//
// 贴图布局 (256×256): 单侧翅膀展开图
//   u (x轴→): 0=翅根(身体附着处) → 1=翅尖
//   v (y轴↑): 0=后缘(trailing edge) → 1=前缘(leading edge)
// ============================================================================
#include "procedural_textures.h"
#include "noise_engine.h"
#include <cmath>
#include <algorithm>

namespace ptex {

static Texture makeTex(int w, int h) {
    Texture t; t.width = w; t.height = h;
    t.data.resize((size_t)w * h * 4, 0);
    return t;
}
static float smoothstepT(float t) { t = clamp01(t); return t * t * (3 - 2 * t); }
static float mixf(float a, float b, float t) { return a * (1.0f - t) + b * t; }
static float clampf(float v, float lo, float hi){ return v<lo?lo:(v>hi?hi:v); }

static void setPx(Texture& t, int x, int y, float r, float g, float b, float a) {
    if (x < 0 || x >= t.width || y < 0 || y >= t.height) return;
    uint8_t* p = &t.data[(y * t.width + x) * 4];
    p[0] = (uint8_t)(clampf(r,0,1) * 255);
    p[1] = (uint8_t)(clampf(g,0,1) * 255);
    p[2] = (uint8_t)(clampf(b,0,1) * 255);
    p[3] = (uint8_t)(clampf(a,0,1) * 255);
}

// ---- HSV to RGB ----
static void hsv2rgb(float h, float s, float v, float& r, float& g, float& b) {
    h = fmodf(h, 360.0f); if (h<0) h += 360.0f;
    float c = v * s;
    float hp = h / 60.0f;
    float x = c * (1 - fabsf(fmodf(hp, 2) - 1));
    float m = v - c;
    if (hp < 1) { r=c+m; g=x+m; b=m; }
    else if (hp < 2) { r=x+m; g=c+m; b=m; }
    else if (hp < 3) { r=m; g=c+m; b=x+m; }
    else if (hp < 4) { r=m; g=x+m; b=c+m; }
    else if (hp < 5) { r=x+m; g=m; b=c+m; }
    else { r=c+m; g=m; b=x+m; }
}

// ---- per-pixel noise helper ----
struct NP {
    PerlinNoise2D& n1; PerlinNoise2D& n2; PerlinNoise2D& n3;
    int px, py;
    float r01(int sx, int sy) const { return n1.noise(px*0.01f*sx, py*0.01f*sy)*0.5f+0.5f; }
    float r02(int sx, int sy) const { return n2.noise(px*0.01f*sx, py*0.01f*sy)*0.5f+0.5f; }
    float r03(int sx, int sy) const { return n3.noise(px*0.01f*sx, py*0.01f*sy)*0.5f+0.5f; }
};

// ============================================================================
// 每种昆虫独立的翅膀轮廓函数: 返回alpha [0,1]
// ux: 0=翅根 1=翅尖, uy: 0=后缘 1=前缘
// ============================================================================

// 闪蝶: 大圆翅, 边缘平滑
static float shapeMorpho(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f) * (1.0f - ux*0.12f);
    w *= 0.42f;
    float ctr = 0.5f + ux*0.05f;
    float d = (uy - ctr) / (w + 1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1 - d*d);
}

// 凤蝶: 三角形翅, 前缘直, 后缘弧形, 有尾突
static float shapeSwallowtail(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    // 前缘几乎直(uy≈0.7), 后缘弧形下弯
    float topEdge = 0.72f - ux*0.05f;
    float botEdge = 0.28f - ux*0.15f + sinf(ux*3.14159f)*0.12f;
    float w = (topEdge - botEdge) * 0.5f;
    float ctr = (topEdge + botEdge) * 0.5f;
    float d = (uy - ctr) / (w + 1e-6f);
    if (fabsf(d)>1) return 0;
    // 尾突
    float tail = 0;
    if (ux > 0.82f && uy < 0.25f) {
        float td = fabsf(uy - 0.12f);
        float tw = 0.05f * (1 - (ux-0.82f)/0.18f*0.3f);
        if (td < tw) tail = sqrtf(1-(td/tw)*(td/tw)) * 0.6f;
    }
    return std::max(sqrtf(1-d*d), tail);
}

// 粉蝶: 中等圆翅, 翅尖略圆
static float shapePierid(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f) * (1.0f - ux*0.15f);
    w *= 0.38f;
    float d = (uy-0.5f) / (w + 1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d);
}

// 斑蝶: 类似闪蝶但略窄, 翅尖更尖
static float shapeMonarch(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f) * (1.0f - ux*0.22f);
    w *= 0.40f;
    float ctr = 0.5f + ux*0.06f;
    float d = (uy-ctr) / (w + 1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d);
}

// 蜜蜂: 短小半透明膜翅
static float shapeBee(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f*1.1f) * 0.20f;
    float d = (uy-0.5f) / (w + 1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d);
}

// 甲虫鞘翅: 椭圆, 前端宽后端收
static float shapeBeetle(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f*0.85f) * 0.34f;
    // 翅根处有明显的肩角
    if (ux < 0.08f) w *= ux/0.08f * 0.5f + 0.5f;
    float d = (uy-0.5f) / (w + 1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d*0.95f);
}

// 蜻蜓: 细长翅, 端部圆
static float shapeDragonfly(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f) * (0.5f + 0.5f*(1-ux*0.3f));
    w *= 0.16f;
    float d = (uy-0.5f) / (w + 1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d);
}

// 豆娘: 比蜻蜓更细, 柄状
static float shapeDamselfly(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f*0.95f) * 0.11f;
    float d = (uy-0.5f) / (w + 1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d);
}

// 炫彩发光蝶: 大翅, 略尖
static float shapeFantasy(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f) * (1-ux*0.18f);
    w *= 0.42f;
    float ctr = 0.5f + ux*0.04f;
    float d = (uy-ctr)/(w+1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d);
}

// 小精灵: 翅膀分叉(像精灵翅膀), 半透明
static float shapePixie(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f) * 0.35f;
    // 翅膀分叉: 在uy=0.5处有缺口
    float gap = 0;
    if (ux > 0.4f) {
        float gapW = 0.06f * smoothstepT((ux-0.4f)/0.3f);
        float dist = fabsf(uy - 0.5f);
        if (dist < gapW) gap = (1 - dist/gapW) * 0.5f;
    }
    float d = (uy-0.5f)/(w+1e-6f);
    if (fabsf(d)>1) return 0;
    float cov = sqrtf(1-d*d);
    return std::max(0.0f, cov - gap);
}

// ============================================================================
// 翅脉函数: 放射状主脉 (确定性, 不依赖噪声)
// ============================================================================
static float wingVeins(float ux, float uy, const NP& np, float density, float thickness) {
    if (ux < 0.03f) return 0;
    // 放射状主脉: 从翅根发出, 确定性角度
    float angle = atan2f(uy - 0.5f, std::max(ux, 0.01f));
    float mainV = 0;
    int nVeins = (int)(6 + density * 2);
    for (int k = 0; k < nVeins; k++) {
        float frac = (float)k / (nVeins - 1);
        float target = (frac * 2.0f - 1.0f) * 0.60f;
        // 主脉弯曲: 远离根部时轻微弧度
        float bend = sinf(ux * 3.14159f) * 0.08f * (frac - 0.5f) * 2.0f;
        target += bend;
        float d = fabsf(angle - target);
        float w = thickness * (1.0f - ux * 0.2f); // 翅尖处翅脉更细
        if (d < w) mainV = std::max(mainV, 1.0f - d / w);
    }
    // 横向副脉: 确定性间隔
    float crossV = 0;
    int nCross = (int)(3 + density);
    for (int k = 1; k <= nCross; k++) {
        float crossPos = (float)k / (nCross + 1);
        float d = fabsf(ux - crossPos);
        if (d < thickness * 0.7f) {
            crossV = std::max(crossV, (1.0f - d / (thickness * 0.7f)) * 0.5f);
        }
    }
    return std::max(mainV, crossV);
}

// ============================================================================
// 主生成函数
// ============================================================================
Texture generateInsectVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    const int sz = 256;
    Texture t = makeTex(sz, sz);
    PerlinNoise2D noise1(seed + variant * 97u + 23u);
    PerlinNoise2D noise2(seed + variant * 53u + 7u);
    PerlinNoise2D noise3(seed + variant * 31u + 51u);

    // 翅膀形状函数指针
    float (*shapeFn)(float, float) = nullptr;
    switch (variant) {
        case 0: shapeFn = shapeMorpho; break;
        case 1: shapeFn = shapeSwallowtail; break;
        case 2: shapeFn = shapePierid; break;
        case 3: shapeFn = shapeMonarch; break;
        case 4: shapeFn = shapeBee; break;
        case 5: shapeFn = shapeBeetle; break;
        case 6: shapeFn = shapeDragonfly; break;
        case 7: shapeFn = shapeDamselfly; break;
        case 8: shapeFn = shapeFantasy; break;
        case 9: shapeFn = shapePixie; break;
    }

    for (int py = 0; py < sz; py++) {
        for (int px = 0; px < sz; px++) {
            float ux = (float)px / (sz - 1);
            float uy = 1.0f - (float)py / (sz - 1);

            NP np{noise1, noise2, noise3, px, py};

            float wingD = shapeFn(ux, uy);
            if (wingD <= 0.01f) continue;

            float r=0, g=0, b=0, a=wingD;

            // ================================================================
            // 物种着色
            // ================================================================
            if (variant == 0) { // ── 闪蝶 Morpho: 金属蓝+清晰黑边+白斑点 ──
                float edge = 1.0f - wingD;
                float rim = smoothstepT(edge * 3.5f);
                // 金属蓝: 纯色块(不用噪声!), 中心更亮
                float blueLight = 0.35f + wingD * 0.30f;
                hsv2rgb(210, 0.88f, blueLight, r, g, b);
                // 中心高光带 (确定性)
                float highlight = pow(wingD, 2.5f);
                b += highlight * 0.25f;
                r += highlight * 0.05f;
                // 翅缘黑边 (清晰边界)
                r = mixf(r, 0.02f, rim*0.95f);
                g = mixf(g, 0.02f, rim*0.95f);
                b = mixf(b, 0.04f, rim*0.95f);
                // 翅缘白斑点 (确定性位置, 沿边缘均匀分布)
                if (rim > 0.4f) {
                    float spotAngle = atan2f(uy - 0.5f, ux + 0.01f);
                    float spotFrac = spotAngle / 0.5236f + 0.5f; spotFrac -= floorf(spotFrac); // 12等分
                    if (spotFrac < 0.35f && wingD < 0.4f) {
                        r = mixf(r, 0.92f, 0.85f);
                        g = mixf(g, 0.92f, 0.85f);
                        b = mixf(b, 0.95f, 0.85f);
                    }
                }
                // 翅脉
                float v = wingVeins(ux, uy, np, 1.0f, 0.05f);
                r = mixf(r, r*0.25f, v*0.7f);
                g = mixf(g, g*0.25f, v*0.7f);
                b = mixf(b, b*0.25f, v*0.7f);
                a *= 0.95f;

            } else if (variant == 1) { // ── 凤蝶 Swallowtail: 黑底+黄带+红月牙 ──
                // 基本黑底
                hsv2rgb(0, 0, 0.06f + wingD*0.04f, r, g, b);
                // 黄色弧形斑带 (沿翅膀中部)
                float bandY = 0.35f + sinf(ux*4.0f)*0.08f;
                float bandDist = fabsf(uy - bandY);
                if (bandDist < 0.14f && ux < 0.85f) {
                    float bandStr = 1 - bandDist/0.14f;
                    bandStr *= 0.7f + np.r01(6,10)*0.3f;
                    hsv2rgb(50, 0.95f, 0.55f, r, g, b);
                    r = mixf(r, 1.0f, bandStr*0.2f);
                }
                // 翅尖黄斑群
                if (ux > 0.7f) {
                    float tipT = (ux-0.7f)/0.3f;
                    if (np.r02(10,10) > 0.35f) {
                        hsv2rgb(48, 0.92f, 0.6f, r, g, b);
                    }
                }
                // 后翅红色月牙斑
                if (ux > 0.25f && ux < 0.6f && uy < 0.3f) {
                    if (np.r02(12,12) > 0.5f) {
                        hsv2rgb(10, 0.92f, 0.5f, r, g, b);
                    }
                }
                // 翅脉
                float v = wingVeins(ux, uy, np, 1.0f, 0.05f);
                r = mixf(r, 0.02f, v*0.5f);
                g = mixf(g, 0.02f, v*0.5f);
                b = mixf(b, 0.02f, v*0.5f);
                a *= 0.93f;

            } else if (variant == 2) { // ── 粉蝶 Pierid: 淡黄白+翅尖黑 ──
                // 基本白色带微黄
                float yellowness = 0.08f + np.r01(4,4)*0.06f;
                hsv2rgb(53, yellowness, 0.90f, r, g, b);
                // 翅尖三角黑斑 (仅前缘翅尖)
                if (ux > 0.62f && uy > 0.45f) {
                    float tipT = (ux - 0.62f) / 0.38f;
                    float tipMask = smoothstepT(tipT) * smoothstepT((uy-0.45f)/0.3f);
                    float spotVar = np.r02(8,8);
                    if (spotVar > 0.3f) {
                        r = mixf(r, 0.10f, tipMask * 0.85f);
                        g = mixf(g, 0.08f, tipMask * 0.85f);
                        b = mixf(b, 0.05f, tipMask * 0.85f);
                    }
                }
                // 翅脉
                float v = wingVeins(ux, uy, np, 1.0f, 0.05f);
                r = mixf(r, r*0.7f, v*0.4f);
                g = mixf(g, g*0.7f, v*0.4f);
                b = mixf(b, b*0.7f, v*0.4f);
                a *= 0.92f;

            } else if (variant == 3) { // ── 斑蝶 Monarch: 橙底+黑翅脉网+白点边 ──
                // 橙色底 (纯色, 不用噪声)
                hsv2rgb(28, 0.90f, 0.58f, r, g, b);
                // 橙色微变化: 用ux确定性调制
                float orangeShift = sinf(ux * 4.0f) * 0.04f;
                hsv2rgb(28 + orangeShift * 20.0f, 0.88f, 0.55f + wingD * 0.06f, r, g, b);
                // 黑色翅脉网 (密集, 确定性)
                float v = wingVeins(ux, uy, np, 1.5f, 0.05f);
                r = mixf(r, 0.03f, v*0.90f);
                g = mixf(g, 0.02f, v*0.90f);
                b = mixf(b, 0.02f, v*0.90f);
                // 黑色翅缘
                float edge = 1 - wingD;
                float rim = smoothstepT(edge * 4.5f);
                r = mixf(r, 0.02f, rim*0.92f);
                g = mixf(g, 0.02f, rim*0.92f);
                b = mixf(b, 0.02f, rim*0.92f);
                // 翅缘白点 (确定性均匀分布)
                if (rim > 0.35f) {
                    float spotAngle = atan2f(uy - 0.5f, ux + 0.01f);
                    float spotFrac = spotAngle / 0.4363f + 0.5f; spotFrac -= floorf(spotFrac); // ~14等分
                    if (spotFrac < 0.30f && wingD < 0.5f) {
                        r = mixf(r, 0.95f, 0.80f);
                        g = mixf(g, 0.95f, 0.80f);
                        b = mixf(b, 0.92f, 0.80f);
                    }
                }
                a *= 0.94f;

            } else if (variant == 4) { // ── 蜜蜂: 透明膜翅+琥珀色+密翅脉 ──
                // 基础: 半透明琥珀色 (不是白色!)
                float irid = np.r01(5,5);
                hsv2rgb(40, 0.15f + irid*0.10f, 0.75f, r, g, b);
                // 透明感: alpha低
                // 密集翅脉 (蜜蜂翅脉非常明显)
                float v = wingVeins(ux, uy, np, 2.0f, 0.04f);
                r = mixf(r, r*0.3f, v*0.85f);
                g = mixf(g, g*0.3f, v*0.85f);
                b = mixf(b, b*0.3f, v*0.85f);
                // 翅脉交叉处微暗
                if (v > 0.5f) { r*=0.7f; g*=0.7f; b*=0.7f; }
                a *= 0.40f + wingD*0.15f;

            } else if (variant == 5) { // ── 甲虫鞘翅: 金属虹彩+纵沟+中线 ──
                // 金属色: 色相随位置和噪声变化 (虹彩效果)
                float hueShift = np.r01(3,6)*60.0f + ux*30.0f;
                float baseHue = 150.0f + hueShift; // 绿→青→紫
                hsv2rgb(baseHue, 0.65f, 0.20f + wingD*0.20f, r, g, b);
                // 金属高光: 垂直方向的亮带
                float metalBand = pow(1.0f - fabsf(uy-0.5f)*2.0f, 1.5f);
                float spec = metalBand * (0.5f + np.r02(8,3)*0.5f);
                r += spec*0.25f; g += spec*0.35f; b += spec*0.20f;
                // 纵向沟纹 (鞘翅特征)
                float groove = sinf(uy * 3.14159f * 8.0f + ux*1.5f) * 0.5f + 0.5f;
                r *= 0.75f + groove*0.25f;
                g *= 0.75f + groove*0.25f;
                b *= 0.75f + groove*0.25f;
                // 中线 (鞘翅缝合线)
                if (ux < 0.04f) { r *= 0.3f; g *= 0.3f; b *= 0.3f; }
                a *= 0.97f;

            } else if (variant == 6) { // ── 蜻蜓: 透明膜+极密翅脉+翅痣 ──
                // 透明膜: 微微的彩虹色
                float irid = np.r01(4,4);
                float hue = 190.0f + irid*40.0f + ux*20.0f;
                hsv2rgb(hue, 0.10f + irid*0.08f, 0.80f, r, g, b);
                // 极密翅脉
                float v = wingVeins(ux, uy, np, 2.5f, 0.035f);
                r = mixf(r, r*0.35f, v*0.9f);
                g = mixf(g, g*0.35f, v*0.9f);
                b = mixf(b, b*0.35f, v*0.9f);
                // 翅痣 (翅尖前缘深色矩形斑)
                if (ux > 0.82f && uy > 0.45f) {
                    float pstigma = smoothstepT((ux-0.82f)*5.5f) * smoothstepT((uy-0.45f)*4.0f);
                    r = mixf(r, 0.30f, pstigma*0.8f);
                    g = mixf(g, 0.25f, pstigma*0.8f);
                    b = mixf(b, 0.15f, pstigma*0.8f);
                }
                a *= 0.30f + wingD*0.12f;

            } else if (variant == 7) { // ── 豆娘: 透明+蓝紫晕彩 ──
                // 比蜻蜓更透明, 带明显蓝紫晕彩
                float irid = np.r01(5,5);
                float hue = 220.0f + irid*60.0f; // 蓝→紫
                hsv2rgb(hue, 0.15f + irid*0.10f, 0.82f, r, g, b);
                // 密翅脉
                float v = wingVeins(ux, uy, np, 3.0f, 0.03f);
                r = mixf(r, r*0.3f, v*0.9f);
                g = mixf(g, g*0.3f, v*0.9f);
                b = mixf(b, b*0.3f, v*0.9f);
                // 翅痣
                if (ux > 0.80f && uy > 0.4f) {
                    float pstigma = smoothstepT((ux-0.80f)*5.0f) * smoothstepT((uy-0.4f)*3.0f);
                    r = mixf(r, 0.25f, pstigma*0.7f);
                    g = mixf(g, 0.20f, pstigma*0.7f);
                    b = mixf(b, 0.35f, pstigma*0.7f);
                }
                a *= 0.25f + wingD*0.10f;

            } else if (variant == 8) { // ── 炫彩发光蝶: 彩虹渐变+闪光 ──
                // 色相沿翅根→翅尖渐变
                float hue = 260.0f + ux*120.0f + sinf(ux*9.0f)*25.0f;
                hsv2rgb(hue, 0.95f, 0.55f + wingD*0.10f, r, g, b);
                // 强发光
                r *= 1.25f; g *= 1.25f; b *= 1.25f;
                // 翅脉 (暗)
                float v = wingVeins(ux, uy, np, 1.0f, 0.05f);
                r = mixf(r, r*0.4f, v*0.5f);
                g = mixf(g, g*0.4f, v*0.5f);
                b = mixf(b, b*0.4f, v*0.5f);
                // 闪光粒子
                float sparkle = np.r02(20,20);
                if (sparkle > 0.75f) { r += 0.4f; g += 0.4f; b += 0.4f; }
                a *= 0.88f;

            } else if (variant == 9) { // ── 小精灵: 半透明粉紫+边缘发光 ──
                float hue = 310.0f + ux*40.0f + np.r01(3,3)*15.0f;
                hsv2rgb(hue, 0.70f, 0.65f, r, g, b);
                // 边缘强发光
                float edge = 1 - wingD;
                r += edge*0.35f; g += edge*0.12f; b += edge*0.45f;
                // 微光纹理
                float glow = np.r02(6,6);
                r += glow*0.15f; b += glow*0.20f;
                // 分叉处更亮
                if (ux > 0.4f && fabsf(uy-0.5f) < 0.08f) {
                    r += 0.3f; g += 0.1f; b += 0.4f;
                }
                a *= 0.55f;
            }

            // 边缘抗锯齿
            if (wingD < 0.15f) {
                float edgeFade = smoothstepT(wingD / 0.15f);
                a *= edgeFade;
            }

            if (a > 0.008f) setPx(t, px, py, r, g, b, a);
        }
    }
    return t;
}

} // namespace ptex
