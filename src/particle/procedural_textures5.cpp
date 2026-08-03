// ============================================================================
// procedural_textures5.cpp — 程序化昆虫贴图生成器
// 10种昆虫: 闪蝶/凤蝶/粉蝶/斑蝶/蜜蜂/甲虫/蜻蜓/豆娘/炫彩发光蝶/小精灵
//
// 贴图布局 (256×256):
//   - 中心: 昆虫身体 (细长椭圆/棒状)
//   - 两侧: 翅膀展开图案 (左/右对称)
//   - 透明背景, RGBA预乘
//   - UV: (0,0)左下 → (1,1)右上, 身体沿Y轴竖直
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

// clamp01 来自 noise_engine.h (inline float ptex::clamp01)
static float smoothstepT(float t) { t = clamp01(t); return t * t * (3 - 2 * t); }

static void setPx(Texture& t, int x, int y, float r, float g, float b, float a) {
    if (x < 0 || x >= t.width || y < 0 || y >= t.height) return;
    uint8_t* p = &t.data[(y * t.width + x) * 4];
    float aa = clamp01(a);
    p[0] = (uint8_t)(clamp01(r) * 255);
    p[1] = (uint8_t)(clamp01(g) * 255);
    p[2] = (uint8_t)(clamp01(b) * 255);
    p[3] = (uint8_t)(aa * 255);
}

// HSL→RGB
static void hsl2rgb(float h, float s, float l, float& r, float& g, float& b) {
    h = fmod(h, 360.0f); if (h < 0) h += 360;
    float c = (1 - fabsf(2 * l - 1)) * s;
    float hp = h / 60.0f;
    float x = c * (1 - fabsf(fmodf(hp, 2) - 1));
    float m = l - c * 0.5f;
    if (hp < 1) { r=c+m; g=x+m; b=m; }
    else if (hp < 2) { r=x+m; g=c+m; b=m; }
    else if (hp < 3) { r=m; g=c+m; b=x+m; }
    else if (hp < 4) { r=m; g=x+m; b=c+m; }
    else if (hp < 5) { r=x+m; g=m; b=c+m; }
    else { r=c+m; g=m; b=x+m; }
}

// ============================================================================
// 翅膀形状生成器: 参数化蝴蝶/蜜蜂/蜻蜓等翅膀轮廓
// 返回: 给定归一化坐标(u,v) → 该像素的翅膀不透明度 [0,1]
// ============================================================================

// 蝴蝶前翅轮廓: 宽大叶形
static float butterflyForewing(float ux, float uy, float len, float wid) {
    // ux: 0=根部 1=翅尖; uy: -1=下缘 0=中线 1=上缘
    float x = ux / len;
    if (x < 0 || x > 1) return 0;
    float profile = sinf(x * 3.14159f) * (1.0f - x * 0.15f);
    float hw = profile * wid * 0.5f;
    float dy = uy / hw;
    if (fabsf(dy) > 1) return 0;
    return sqrtf(1 - dy * dy) * (1 - x * 0.2f);
}

// 蝴蝶后翅轮廓: 较短圆扇形
static float butterflyHindwing(float ux, float uy, float len, float wid) {
    float x = ux / len;
    if (x < 0 || x > 1) return 0;
    float profile = sinf(x * 3.14159f * 0.85f);
    float hw = profile * wid * 0.45f;
    float dy = uy / hw;
    if (fabsf(dy) > 1) return 0;
    return sqrtf(1 - dy * dy) * (1 - x * 0.35f);
}

// 蜻蜓翅膀: 细长透明翅
static float dragonflyWing(float ux, float uy, float len, float wid) {
    float x = ux / len;
    if (x < 0 || x > 1) return 0;
    // 蜻蜓翅: 基部稍宽, 端部椭圆收窄
    float profile = sinf(x * 3.14159f) * (0.7f + 0.3f * (1 - x));
    float hw = profile * wid * 0.5f;
    float dy = uy / hw;
    if (fabsf(dy) > 1) return 0;
    return sqrtf(1 - dy * dy) * 0.75f; // 透明度低
}

// 蜜蜂翅膀: 短小半透明
static float beeWing(float ux, float uy, float len, float wid) {
    float x = ux / len;
    if (x < 0 || x > 1) return 0;
    float profile = sinf(x * 3.14159f * 1.1f);
    float hw = profile * wid * 0.35f;
    float dy = uy / hw;
    if (fabsf(dy) > 1) return 0;
    return sqrtf(1 - dy * dy) * 0.6f;
}

// 身体: 细长椭圆/分段
static float insectBody(float ux, float uy, float bodyLen, float bodyWid) {
    // ux: 沿身体长度方向 0~1; uy: 宽度方向 -1~1
    float x = ux / bodyLen;
    if (x < 0 || x > 1) return 0;
    // 身体宽度沿长度变化 (头细, 腹粗)
    float profile = sinf(x * 3.14159f) * (0.6f + 0.4f * sinf(x * 3.14159f));
    float hw = profile * bodyWid * 0.5f;
    float dy = uy / hw;
    if (fabsf(dy) > 1) return 0;
    return sqrtf(1 - dy * dy * 0.95f);
}

// ============================================================================
// 主生成函数
// ============================================================================
Texture generateInsectVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    const int sz = 256;
    Texture t = makeTex(sz, sz);
    const float cx = sz * 0.5f, cy = sz * 0.5f;
    PerlinNoise2D noise(seed + variant * 97u + 23u);
    PerlinNoise2D noise2(seed + variant * 53u + 7u);

    // 经典配色
    float hue, sat, lit;
    switch (variant) {
        case 0:  hue=205.0f; sat=0.85f; lit=0.55f; break; // 闪蝶 金属蓝
        case 1:  hue=48.0f;  sat=0.90f; lit=0.50f; break; // 凤蝶
        case 2:  hue=55.0f;  sat=0.25f; lit=0.90f; break; // 粉蝶
        case 3:  hue=28.0f;  sat=0.85f; lit=0.55f; break; // 斑蝶
        case 4:  hue=42.0f;  sat=0.80f; lit=0.48f; break; // 蜜蜂
        case 5:  hue=160.0f; sat=0.60f; lit=0.35f; break; // 甲虫
        case 6:  hue=190.0f; sat=0.30f; lit=0.70f; break; // 蜻蜓
        case 7:  hue=170.0f; sat=0.35f; lit=0.60f; break; // 豆娘
        case 8:  hue=280.0f; sat=0.90f; lit=0.60f; break; // 炫彩蝶
        default: hue=320.0f; sat=0.85f; lit=0.70f; break; // 小精灵
    }

    // 昆虫类型分类
    bool isButterfly = (variant <= 3) || (variant == 8);     // 0-3,8: 蝴蝶类
    bool isFantasy   = (variant >= 8);                       // 8,9: 虚幻
    bool isBee       = (variant == 4);
    bool isBeetle    = (variant == 5);
    bool isDragonfly = (variant == 6);
    bool isDamselfly = (variant == 7);

    // 翅膀参数
    float wingLen, wingWid, bodyLen, bodyWid;
    if (isButterfly) {
        wingLen = 0.42f; wingWid = 0.30f;
        bodyLen = 0.20f; bodyWid = 0.04f;
    } else if (isBee) {
        wingLen = 0.22f; wingWid = 0.10f;
        bodyLen = 0.22f; bodyWid = 0.10f;
    } else if (isBeetle) {
        wingLen = 0.18f; wingWid = 0.12f;
        bodyLen = 0.26f; bodyWid = 0.14f;
    } else if (isDragonfly) {
        wingLen = 0.38f; wingWid = 0.08f;
        bodyLen = 0.36f; bodyWid = 0.04f;
    } else if (isDamselfly) {
        wingLen = 0.28f; wingWid = 0.06f;
        bodyLen = 0.34f; bodyWid = 0.03f;
    } else { // fantasy pixie
        wingLen = 0.36f; wingWid = 0.22f;
        bodyLen = 0.14f; bodyWid = 0.05f;
    }

    for (int py = 0; py < sz; py++) {
        for (int px = 0; px < sz; px++) {
            // 归一化坐标: 身体竖直沿Y, 翅膀水平展开
            float dx = (px - cx) / (sz * 0.5f);  // X方向: 左右翅膀
            float dy = (py - cy) / (sz * 0.5f);  // Y方向: 身体方向

            float alpha = 0, r = 0, g = 0, b = 0;
            bool hasBody = false, hasWing = false;

            // === 身体 ===
            // 身体沿Y轴: uy = 归一化身体长度 0~1
            float bodyU = (dy + bodyLen) / (2 * bodyLen);
            float bodyV = dx;
            // 身体稍微偏离中心(头部在上)
            float bodyD = insectBody(bodyU, bodyV, bodyLen, bodyWid);
            if (bodyD > 0.01f) {
                hasBody = true;
                float bodyR, bodyG, bodyB;
                if (isBee) {
                    // 蜜蜂: 棕黄条纹
                    float stripe = fmodf(bodyU * 8.0f, 1.0f);
                    if (stripe > 0.5f) {
                        hsl2rgb(35, 0.85f, 0.42f, bodyR, bodyG, bodyB);
                    } else {
                        hsl2rgb(45, 0.90f, 0.58f, bodyR, bodyG, bodyB);
                    }
                } else if (isBeetle) {
                    hsl2rgb(hue, sat * 1.1f, lit * (0.6f + 0.4f * bodyD), bodyR, bodyG, bodyB);
                    // 鞘翅高光
                    float sh = noise.noise(px * 0.08f, py * 0.03f) * 0.5f + 0.5f;
                    bodyR *= 0.7f + 0.3f * sh;
                    bodyG *= 0.7f + 0.3f * sh;
                    bodyB *= 0.7f + 0.3f * sh;
                } else if (isButterfly) {
                    // 蝴蝶身体: 深色细长
                    hsl2rgb(30, 0.1f, 0.08f, bodyR, bodyG, bodyB);
                } else if (isDragonfly || isDamselfly) {
                    // 蜻蜓/豆娘: 金属绿身体
                    hsl2rgb(hue + bodyU * 20, sat, lit * (0.7f + 0.3f * bodyD), bodyR, bodyG, bodyB);
                } else {
                    // 小精灵: 发光身体
                    hsl2rgb(hue, sat, lit * 1.3f, bodyR, bodyG, bodyB);
                }
                float bodyA = bodyD;
                r = bodyR; g = bodyG; b = bodyB; alpha = bodyA;
            }

            // === 翅膀 ===
            // 左右翅膀: dx>0右翅, dx<0左翅
            float wingAbsDx = fabsf(dx);
            float wingSide = dx > 0 ? 1.0f : -1.0f;

            // 翅膀局部坐标: 从身体边缘开始向外
            float wingU = (wingAbsDx - bodyWid * 0.5f) / wingLen; // 0=根部 1=翅尖
            float wingV = dy; // 翅膀沿身体Y方向

            if (wingU > 0 && wingU < 1) {
                float wingD = 0;
                if (isButterfly) {
                    // 前翅(上半) + 后翅(下半)
                    float fore = butterflyForewing(wingU, wingV + 0.08f, 1.0f, wingWid);
                    float hind = butterflyHindwing(wingU * 1.15f, wingV - 0.05f, 1.0f, wingWid * 0.8f);
                    wingD = std::max(fore, hind);
                } else if (isBee) {
                    wingD = beeWing(wingU, wingV, 1.0f, wingWid);
                } else if (isBeetle) {
                    // 甲虫: 短圆鞘翅
                    wingD = butterflyHindwing(wingU, wingV, 1.0f, wingWid * 1.5f);
                } else if (isDragonfly) {
                    wingD = dragonflyWing(wingU, wingV, 1.0f, wingWid);
                } else if (isDamselfly) {
                    wingD = dragonflyWing(wingU, wingV * 1.5f, 1.0f, wingWid);
                } else {
                    // 小精灵: 翅膀渐变
                    wingD = butterflyForewing(wingU, wingV, 1.0f, wingWid);
                }

                if (wingD > 0.01f) {
                    hasWing = true;
                    float wingR, wingG, wingB;
                    float wingA = wingD;

                    if (isButterfly && variant == 0) {
                        // 闪蝶: 金属蓝翅, 翅缘深色
                        float edge = 1.0f - wingD;
                        hsl2rgb(hue - edge * 10, sat * (0.8f + 0.2f * wingD), lit * wingD, wingR, wingG, wingB);
                        // 白色斑点
                        float sp = noise2.noise(px * 0.15f, py * 0.15f);
                        if (sp > 0.45f) { wingR += 0.6f; wingG += 0.6f; wingB += 0.7f; }
                    } else if (variant == 1) {
                        // 凤蝶: 黑底黄纹
                        float n = noise.noise(px * 0.06f, py * 0.06f);
                        if (n > 0.1f) {
                            hsl2rgb(48, 0.90f, 0.55f, wingR, wingG, wingB);
                        } else {
                            hsl2rgb(0, 0, 0.06f, wingR, wingG, wingB);
                        }
                        wingA *= 0.92f;
                    } else if (variant == 2) {
                        // 粉蝶: 白/淡黄
                        hsl2rgb(55, 0.15f + 0.15f * wingD, 0.92f * wingD, wingR, wingG, wingB);
                    } else if (variant == 3) {
                        // 斑蝶: 橙底黑脉
                        float vein = noise.noise(px * 0.04f, py * 0.08f);
                        if (vein > 0.15f) {
                            hsl2rgb(hue, sat, lit * wingD, wingR, wingG, wingB);
                        } else {
                            hsl2rgb(0, 0, 0.08f, wingR, wingG, wingB);
                        }
                        // 白色斑点
                        float sp = noise2.noise(px * 0.12f, py * 0.12f);
                        if (sp > 0.5f) { wingR += 0.5f; wingG += 0.5f; wingB += 0.5f; }
                    } else if (variant == 8) {
                        // 炫彩发光蝶: 色相随位置变化
                        float hueShift = hue + wingU * 120 + sinf(wingV * 5) * 40;
                        hsl2rgb(hueShift, sat, lit * (0.7f + 0.3f * wingD), wingR, wingG, wingB);
                        wingA *= 0.85f;
                        // 发光增强
                        wingR *= 1.3f; wingG *= 1.3f; wingB *= 1.3f;
                    } else if (variant == 9) {
                        // 小精灵: 半透明粉紫, 边缘发光
                        hsl2rgb(hue + wingU * 30, sat * 0.7f, lit, wingR, wingG, wingB);
                        wingA *= 0.55f;
                        // 边缘强发光
                        float edge = 1.0f - wingD;
                        wingR += edge * 0.4f; wingG += edge * 0.2f; wingB += edge * 0.5f;
                    } else if (isBee) {
                        // 蜜蜂翅: 半透明虹彩
                        hsl2rgb(45, 0.1f, 0.85f, wingR, wingG, wingB);
                        float irid = noise.noise(px * 0.05f, py * 0.05f) * 0.5f + 0.5f;
                        wingR += irid * 0.15f; wingG += irid * 0.1f; wingB += irid * 0.2f;
                        wingA *= 0.5f;
                    } else if (isBeetle) {
                        // 甲虫鞘翅: 金属色
                        hsl2rgb(hue + wingU * 20, sat * 1.2f, lit * (0.5f + 0.5f * wingD), wingR, wingG, wingB);
                        float sh = noise.noise(px * 0.1f, py * 0.02f) * 0.5f + 0.5f;
                        wingR *= 0.6f + 0.4f * sh; wingG *= 0.6f + 0.4f * sh; wingB *= 0.6f + 0.4f * sh;
                        wingA *= 0.95f;
                    } else if (isDragonfly || isDamselfly) {
                        // 蜻蜓/豆娘: 透明翅, 翅脉
                        hsl2rgb(hue, sat * 0.3f, lit, wingR, wingG, wingB);
                        // 翅脉
                        float vein = noise.noise(px * 0.03f, py * 0.12f);
                        if (vein > 0.0f) { wingR *= 0.7f; wingG *= 0.7f; wingB *= 0.7f; }
                        // 翅痣 (翅尖端深色斑)
                        if (wingU > 0.85f) {
                            wingR *= 0.5f; wingG *= 0.5f; wingB *= 0.4f;
                        }
                        wingA *= 0.4f;
                    }

                    // 合成翅膀 (半透明叠加)
                    if (!hasBody) {
                        r = wingR; g = wingG; b = wingB; alpha = wingA;
                    } else {
                        // 身体在翅膀之上
                        float outA = alpha + wingA * (1 - alpha);
                        if (outA > 0.001f) {
                            r = (r * alpha + wingR * wingA * (1 - alpha)) / outA;
                            g = (g * alpha + wingG * wingA * (1 - alpha)) / outA;
                            b = (b * alpha + wingB * wingA * (1 - alpha)) / outA;
                        }
                        alpha = outA;
                    }
                }
            }

            // 边缘衰减
            float edge = std::max(fabsf(dx), fabsf(dy));
            if (edge > 0.92f) {
                float fade = clamp01((0.98f - edge) / 0.06f);
                alpha *= fade;
                r *= fade; g *= fade; b *= fade;
            }

            // 虚幻昆虫自发光
            if (isFantasy && alpha > 0.01f) {
                float glow = noise2.noise(px * 0.04f, py * 0.04f) * 0.5f + 0.5f;
                r += glow * 0.3f; g += glow * 0.2f; b += glow * 0.4f;
            }

            if (alpha > 0.008f) {
                setPx(t, px, py, r, g, b, alpha);
            }
        }
    }

    return t;
}

} // namespace ptex
