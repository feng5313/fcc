// ============================================================================
// procedural_textures4.cpp — 参数化粒子贴图变体生成器
// 为14种粒子类型各生成10种完全不同的程序化贴图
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

// ============================================================================
// 火星贴图变体 — 10种不同形态
// ============================================================================
Texture generateSparkVariant(int variant, uint32_t seed) {
    const int sz = 128; // 128×128 (风主指示)
    const float s = sz / 64.0f; // 相对旧 64px 基准缩放
    Texture t = makeTex(sz, sz);
    float cx = sz * 0.5f, cy = sz * 0.5f;
    PerlinNoise2D perlin(seed + variant * 13);

    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            float dx = x - cx, dy = y - cy;
            float r = sqrtf(dx*dx + dy*dy);
            // #7926: 火星默认橙红 (hue18 s0.95 l0.62); 电弧(7)/萤火虫(5)各自覆盖
            float alpha = 0, R = 255, G = 130, B = 45;

            switch (variant) {
                case 0: { // 球形光点 (#7931: 亮度饱和度拉满! 白热核+饱和橙红晕)
                    // 白热核(r<5s全白) → 橙红饱和晕(hue~16 s1.0) 双层, alpha核心1.0
                    float coreA = clamp01(1.0f - r / (5.0f * s));
                    float haloA = powf(clamp01(1.0f - r / (30.0f * s)), 1.3f);
                    alpha = std::max(coreA, haloA * 0.92f);
                    if (coreA > 0.01f) { R = 255; G = 255; B = 245; }   // 白热核
                    else               { R = 255; G = 96;  B = 26; }    // 饱和橙红晕
                    break;
                }
                case 1: // 星形(4角)
                    { float a = atan2f(dy,dx); float arms = fabsf(cosf(a*2.0f));
                    alpha = std::max(clamp01(1.0f-r/(4.0f*s)), clamp01(1.0f-r/(22.0f*s*arms+5.0f*s))*0.7f); }
                    break;
                case 2: // 十字光芒
                    { float ax = fabsf(dx), ay = fabsf(dy);
                    alpha = std::max(clamp01(1.0f-r/(4.0f*s)),
                          std::max(clamp01(1.0f-ax/(25.0f*s))*clamp01(1.0f-ay/(3.0f*s)),
                                   clamp01(1.0f-ay/(25.0f*s))*clamp01(1.0f-ax/(3.0f*s)))*0.8f); }
                    break;
                case 3: // 螺旋碎屑
                    { float a = atan2f(dy,dx); float spiral = sinf(a*4.0f + r*0.3f/s);
                    alpha = std::max(clamp01(1.0f-r/(5.0f*s)), clamp01(1.0f-r/(35.0f*s))*(0.5f+spiral*0.5f)*0.7f); }
                    break;
                case 4: // 六角星
                    { float a = atan2f(dy,dx); float arms = fabsf(cosf(a*3.0f));
                    alpha = std::max(clamp01(1.0f-r/(4.0f*s)), clamp01(1.0f-r/(20.0f*s*arms+5.0f*s))*0.7f); }
                    break;
                case 5: { // 萤火虫 (#7926: 原萤火虫billboard光斑实现照搬, 橙黄)
                    // 完整复刻 HEAD generateFireflyVariant style6(橙黄):
                    // 正圆光斑 = 热核+主晕+外柔晕 (高斯), 边缘edgeKill归零
                    // 颜色: 255,185,48 橙黄 (风主: 萤火虫默认橙黄!)
                    const float fR = 255.0f, fG = 185.0f, fB = 48.0f;
                    const float coreR = 0.048f, glowR = 0.26f, inten = 1.05f;
                    float nx = (x + 0.5f - cx) / cx;
                    float ny = (y + 0.5f - cy) / cy;
                    float edge = std::max(fabsf(nx), fabsf(ny));
                    float edgeT = clamp01((edge - 0.78f) / (0.96f - 0.78f));
                    float edgeKill = 1.0f - smoothstep(edgeT);
                    if (edgeKill >= 0.001f) {
                        float rr2 = sqrtf(nx * nx + ny * ny);
                        auto gaussF = [](float r2, float sg) -> float {
                            if (sg < 1e-5f) return 0.0f;
                            float tt = r2 / sg;
                            return expf(-tt * tt);
                        };
                        float core = gaussF(rr2, coreR) * 1.35f;
                        float halo = gaussF(rr2, glowR) * 0.55f;
                        float outer = gaussF(rr2, glowR * 1.45f) * 0.16f;
                        float dens = (core + halo + outer) * inten;
                        if (dens > 0.002f) {
                            float nn = perlin.noise(x * 0.035f, y * 0.035f) * 0.5f + 0.5f;
                            dens *= (0.94f + 0.06f * nn);
                        }
                        dens *= edgeKill;
                        float aF = dens;
                        aF = aF * aF / (aF + 0.08f);
                        aF = clamp01(aF);
                        if (aF >= 0.008f) {
                            float hot = clamp01(gaussF(rr2, coreR * 1.2f));
                            R = std::min(255.0f, fR + (255.0f - fR) * hot * 0.65f);
                            G = std::min(255.0f, fG + (255.0f - fG) * hot * 0.50f);
                            B = std::min(255.0f, std::max(0.0f, fB + (220.0f - fB) * hot * 0.35f));
                            alpha = aF;
                        }
                    }
                    break;
                }
                case 6: // 熔滴(拉长)
                    { float ddx = dx / 0.6f; float rr = sqrtf(ddx*ddx+dy*dy);
                    alpha = std::max(clamp01(1.0f-rr/(5.0f*s)), clamp01(1.0f-rr/(20.0f*s))*0.6f);
                    if (dy < -5.0f*s) alpha *= 0.7f; }
                    break;
                case 7: // 电弧(锯齿)
                    { float jag = sinf(dy*0.5f/s)*3.0f*s;
                    float ddx = fabsf(dx + jag); float rr = sqrtf(ddx*ddx+dy*dy*0.3f);
                    alpha = clamp01(1.0f-rr/(4.0f*s)) + clamp01(1.0f-rr/(15.0f*s))*0.4f; }
                    R=180; G=200; B=255;
                    break;
                case 8: // 流星(带尾迹)
                    { float trail = clamp01(1.0f - (-dy+5.0f*s)/(30.0f*s));
                    float yd = std::max(0.0f, dy+10.0f*s);
                    float coreR = sqrtf(dx*dx + yd*yd*0.1f);
                    alpha = clamp01(1.0f-coreR/(4.0f*s)) + clamp01(1.0f-fabsf(dx)/(3.0f*s))*trail*0.6f; }
                    break;
                case 9: { // 光斑 (#7931: 删喷溅; 萤火虫光晕算法+橙红, 行为同光点)
                    // 萤火虫billboard光晕复刻, 颜色改饱和橙红 (255,115,40)
                    const float fR = 255.0f, fG = 115.0f, fB = 40.0f;
                    const float coreR = 0.045f, glowR = 0.22f, inten = 1.0f;
                    float nx = (x + 0.5f - cx) / cx;
                    float ny = (y + 0.5f - cy) / cy;
                    float edge = std::max(fabsf(nx), fabsf(ny));
                    float edgeT = clamp01((edge - 0.78f) / (0.96f - 0.78f));
                    float edgeKill = 1.0f - smoothstep(edgeT);
                    if (edgeKill >= 0.001f) {
                        float rr2 = sqrtf(nx * nx + ny * ny);
                        auto gaussF = [](float r2, float sg) -> float {
                            if (sg < 1e-5f) return 0.0f;
                            float tt = r2 / sg;
                            return expf(-tt * tt);
                        };
                        float core = gaussF(rr2, coreR) * 1.35f;
                        float halo = gaussF(rr2, glowR) * 0.55f;
                        float outer = gaussF(rr2, glowR * 1.45f) * 0.16f;
                        float dens = (core + halo + outer) * inten;
                        if (dens > 0.002f) {
                            float nn = perlin.noise(x * 0.035f, y * 0.035f) * 0.5f + 0.5f;
                            dens *= (0.94f + 0.06f * nn);
                        }
                        dens *= edgeKill;
                        float aF = dens;
                        aF = aF * aF / (aF + 0.08f);
                        aF = clamp01(aF);
                        if (aF >= 0.008f) {
                            float hot = clamp01(gaussF(rr2, coreR * 1.2f));
                            R = std::min(255.0f, fR + (255.0f - fR) * hot * 0.65f);
                            G = std::min(255.0f, fG + (255.0f - fG) * hot * 0.50f);
                            B = std::min(255.0f, std::max(0.0f, fB + (220.0f - fB) * hot * 0.35f));
                            alpha = aF;
                        }
                    }
                    break;
                }
            }
            alpha = clamp01(alpha);
            uint8_t* px = &t.data[(y*sz+x)*4];
            px[0]=(uint8_t)(R); px[1]=(uint8_t)(G);
            px[2]=(uint8_t)(B); px[3]=(uint8_t)(255*alpha);
        }
    }
    return t;
}

// ============================================================================
// 雪花变体 — 完全重写: 真实4 + 卡通3 + 玄幻3 (SDF程序化贴图)
// 0枝状晶 1扇形板 2针柱晶 3星状板 | 4卡通星 5蓬松雪 6几何晶 | 7符文晶 8螺旋冰 9棱光莲
// ============================================================================
Texture generateSnowflakeVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    const int sz = 64;
    Texture t = makeTex(sz, sz);
    PerlinNoise2D perlin(seed + (uint32_t)variant * 97u + 13u);
    const float inv = 2.0f / (float)sz;
    const float PI = 3.14159265f;
    const float TAU = 6.2831853f;

    auto softLine = [](float d, float halfW) -> float {
        return clamp01(1.0f - d / std::max(0.001f, halfW));
    };
    auto fold60 = [](float ang) -> float {
        const float PI = 3.14159265f, TAU = 6.2831853f;
        float a = ang;
        a = fmodf(a, TAU); if (a < 0) a += TAU;
        a = fmodf(a, PI / 3.0f);
        if (a > PI / 6.0f) a = PI / 3.0f - a;
        return a;
    };
    auto hexRadius = [](float ang) -> float {
        const float PI = 3.14159265f, TAU = 6.2831853f;
        float a = ang;
        a = fmodf(a, TAU); if (a < 0) a += TAU;
        a = fmodf(a, PI / 3.0f);
        if (a > PI / 6.0f) a = PI / 3.0f - a;
        return cosf(PI / 6.0f) / std::max(0.2f, cosf(a));
    };
    auto softSeg = [&](float px, float py, float ax, float ay, float bx, float by, float hw) -> float {
        float pax = px - ax, pay = py - ay, bax = bx - ax, bay = by - ay;
        float bb = bax * bax + bay * bay;
        float h = bb > 1e-8f ? clamp01((pax * bax + pay * bay) / bb) : 0.0f;
        float dx = pax - bax * h, dy = pay - bay * h;
        return softLine(sqrtf(dx * dx + dy * dy), hw);
    };
    // 六臂多重分枝 — 禁止任何圆形/六边形边框
    auto dendrite = [&](float r, float a6, float armW) -> float {
        float ax = r * cosf(a6), ay = r * sinf(a6);
        float d = softLine(ay, armW) * clamp01(1.0f - ax / 0.90f) * smoothstep(clamp01(ax / 0.04f));
        for (int k = 0; k < 5; k++) {
            float along = 0.16f + (float)k * 0.13f;
            float sLen = 0.11f + (float)k * 0.012f;
            float hw1 = armW * (0.72f - (float)k * 0.04f);
            float ox = along, oy = 0.0f;
            float tipx = ox + 0.50f * sLen, tipy = oy + 0.866f * sLen;
            d = std::max(d, softSeg(ax, ay, ox, oy, tipx, tipy, hw1));
            float mx = ox * 0.45f + tipx * 0.55f, my = oy * 0.45f + tipy * 0.55f;
            float s2 = sLen * 0.42f;
            d = std::max(d, softSeg(ax, ay, mx, my, mx + 0.87f * s2, my + 0.50f * s2, hw1 * 0.65f));
            d = std::max(d, softSeg(ax, ay, mx, my, mx, my + s2 * 0.85f, hw1 * 0.55f));
        }
        d = std::max(d, softSeg(ax, ay, 0.78f, 0.0f, 0.78f + 0.063f, 0.109f, armW * 0.55f));
        d = std::max(d, clamp01(1.0f - r / 0.10f)); // 实心芯, 非圆环
        return d;
    };

    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            float nx = ((float)x + 0.5f) * inv - 1.0f;
            float ny = ((float)y + 0.5f) * inv - 1.0f;
            float r = sqrtf(nx * nx + ny * ny);
            float ang = atan2f(ny, nx);
            float dens = 0.0f;
            float R = 0.97f, G = 0.98f, B = 1.0f;

            switch (variant) {
            // ========== 真实风格 ==========
            case SNOW_DENDRITE: { // 枝状晶 — 六臂多重分支
                dens = dendrite(r, fold60(ang), 0.028f);
                dens *= 0.88f + 0.12f * (perlin.noise(nx * 8.0f, ny * 8.0f) * 0.5f + 0.5f);
                dens *= clamp01(1.0f - smoothstep(clamp01((r - 0.88f) / 0.10f)));
                R = 0.96f; G = 0.975f; B = 1.0f;
                break;
            }
            case SNOW_SECTOR: { // 扇形板 — 实心六角板+内棱, 无描边外框
                float hr = hexRadius(ang);
                float plate = clamp01(1.0f - (r / (0.78f * hr)));
                plate = powf(std::max(0.0f, plate), 0.55f);
                float a6 = fold60(ang);
                float rib = softLine(a6 * r, 0.022f) * plate;
                // 内部细枝, 禁止外轮廓亮边/同心环
                float branches = dendrite(r, a6, 0.018f) * plate;
                float core = clamp01(1.0f - r / 0.12f);
                dens = std::max(plate * 0.50f, std::max(rib * 0.9f, std::max(branches, core)));
                dens *= clamp01(1.0f - smoothstep(clamp01((r - 0.88f) / 0.08f)));
                R = 0.95f; G = 0.97f; B = 1.0f;
                break;
            }
            case SNOW_NEEDLE: { // 针柱晶 — 细长六棱柱
                float px = nx * 2.6f, py = ny * 0.95f;
                float pr = sqrtf(px * px + py * py);
                float pang = atan2f(py, px);
                float hr = hexRadius(pang);
                float body = clamp01(1.0f - pr / (0.72f * hr));
                body = powf(std::max(0.0f, body), 0.7f);
                float tipFade = clamp01(1.0f - (fabsf(ny) - 0.72f) / 0.22f);
                body *= tipFade;
                float facet = softLine(fold60(pang) * pr, 0.04f) * body;
                float core = softLine(fabsf(nx), 0.04f) * clamp01(1.0f - fabsf(ny) / 0.9f) * 0.7f;
                dens = std::max(body * 0.7f, std::max(facet, core));
                dens *= clamp01(1.0f - smoothstep(clamp01((pr - 0.95f) / 0.08f)));
                R = 0.94f; G = 0.96f; B = 0.99f;
                break;
            }
            case SNOW_STELLAR: { // 星状板 — 宽臂多重分枝, 无六角边框
                float a6 = fold60(ang);
                dens = dendrite(r, a6, 0.055f);
                // 末端加宽, 非圆环横梁
                float tip = softLine(a6 * r, 0.12f) * clamp01(1.0f - fabsf(r - 0.72f) / 0.10f) * 0.7f;
                dens = std::max(dens, tip);
                dens *= clamp01(1.0f - smoothstep(clamp01((r - 0.90f) / 0.08f)));
                R = 0.97f; G = 0.98f; B = 1.0f;
                break;
            }
            // ========== 卡通风格 ==========
            case SNOW_CARTOON_STAR: { // 卡通六角星 — 粗臂多重分枝, 无圆框
                dens = dendrite(r, fold60(ang), 0.070f);
                dens = dens > 0.28f ? clamp01(dens * 1.35f) : dens * 0.35f;
                dens *= clamp01(1.0f - smoothstep(clamp01((r - 0.88f) / 0.05f)));
                R = 1.0f; G = 1.0f; B = 1.0f;
                break;
            }
            case SNOW_CARTOON_FLUFF: { // 蓬松绒球雪
                float fluff = clamp01(1.0f - r / 0.55f);
                fluff = powf(fluff, 1.4f);
                float a6 = fold60(ang);
                float stub = softLine(a6 * r, 0.16f) * clamp01(1.0f - r / 0.82f);
                stub = powf(stub, 1.2f) * 0.85f;
                float n = perlin.noise(nx * 3.5f + 2.0f, ny * 3.5f) * 0.5f + 0.5f;
                float edgeNoise = 0.08f * (n - 0.5f);
                dens = std::max(fluff, stub);
                dens *= clamp01(1.0f - (r - 0.05f - edgeNoise) / 0.85f);
                dens = powf(clamp01(dens), 0.85f);
                dens *= clamp01(1.0f - smoothstep(clamp01((r - 0.92f) / 0.06f)));
                R = 0.98f; G = 0.99f; B = 1.0f;
                break;
            }
            case SNOW_CARTOON_GEOM: { // 几何晶 — 粗分枝星形 (禁止描边六边形框)
                dens = dendrite(r, fold60(ang), 0.048f);
                dens = dens > 0.22f ? clamp01(dens * 1.30f) : dens * 0.3f;
                dens *= clamp01(1.0f - smoothstep(clamp01((r - 0.92f) / 0.05f)));
                R = 1.0f; G = 1.0f; B = 1.0f;
                break;
            }
            // ========== 玄幻风格 ==========
            case SNOW_FANTASY_RUNE: { // 符文晶 — 辉光分枝+芯光, 无外框/符环边框
                float a6 = fold60(ang);
                dens = dendrite(r, a6, 0.030f);
                float core = clamp01(1.0f - r / 0.14f);
                float glow = expf(-r * r * 6.0f) * 0.55f;
                dens = std::max(dens, std::max(core, glow));
                dens *= clamp01(1.0f - smoothstep(clamp01((r - 0.88f) / 0.08f)));
                float tint = clamp01(glow + core);
                R = lerp(0.75f, 0.55f, tint);
                G = lerp(0.92f, 0.95f, tint);
                B = 1.0f;
                break;
            }
            case SNOW_FANTASY_SPIRAL: { // 螺旋冰 — 极光螺旋臂, 无同心环框
                float spiral = 0.0f;
                for (int i = 0; i < 6; i++) {
                    float a0 = (float)i * (PI / 3.0f);
                    float sa = ang - a0 - r * 2.8f;
                    sa = fmodf(sa + PI, TAU); if (sa < 0) sa += TAU; sa -= PI;
                    float d = fabsf(sa) * r;
                    spiral = std::max(spiral, softLine(d, 0.045f + 0.02f * (1.0f - r)) * clamp01(1.0f - r / 0.90f));
                }
                // 侧枝感: 沿螺旋再加短叉
                float a6 = fold60(ang + r * 2.8f);
                spiral = std::max(spiral, dendrite(r, a6, 0.020f) * 0.55f);
                float core = clamp01(1.0f - r / 0.16f);
                dens = std::max(spiral, core);
                dens *= clamp01(1.0f - smoothstep(clamp01((r - 0.92f) / 0.06f)));
                float hueShift = 0.5f + 0.5f * sinf(ang * 3.0f + r * 4.0f);
                R = lerp(0.55f, 0.85f, hueShift);
                G = lerp(0.75f, 0.55f, hueShift);
                B = 1.0f;
                dens = clamp01(dens * 1.1f);
                break;
            }
            case SNOW_FANTASY_PRISM: { // 棱光莲 — 多层花瓣分枝, 无圆环边框
                float petals = 0.0f;
                for (int layer = 0; layer < 3; layer++) {
                    float a6 = fold60(ang + (float)layer * 0.15f);
                    petals = std::max(petals, dendrite(r, a6, 0.040f - (float)layer * 0.008f) * (1.0f - (float)layer * 0.12f));
                }
                float core = clamp01(1.0f - r / 0.12f);
                dens = std::max(petals, core);
                dens *= clamp01(1.0f - smoothstep(clamp01((r - 0.94f) / 0.05f)));
                float hue = fmodf(ang / TAU * 360.0f + r * 80.0f + 200.0f, 360.0f);
                Color prism = hsl2rgb(hue, 0.55f, 0.72f, 1.0f);
                R = lerp(0.95f, prism.r, 0.40f);
                G = lerp(0.97f, prism.g, 0.40f);
                B = lerp(1.00f, prism.b, 0.40f);
                dens = clamp01(dens * 1.15f);
                break;
            }
            default: break;
            }

            dens = clamp01(dens);
            if (dens < 0.004f) continue;
            uint8_t* p = &t.data[(y * sz + x) * 4];
            p[0] = (uint8_t)(clamp01(R) * 255.0f + 0.5f);
            p[1] = (uint8_t)(clamp01(G) * 255.0f + 0.5f);
            p[2] = (uint8_t)(clamp01(B) * 255.0f + 0.5f);
            p[3] = (uint8_t)(dens * 255.0f + 0.5f);
        }
    }
    return t;
}

// ============================================================================
// 雨滴变体 — 10种不同形态
// ============================================================================
Texture generateRainVariant(int variant, uint32_t seed) {
    // 雨滴=细长泪滴: 128×128 (风主指示)
    const int w = 128, h = 128;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(seed+variant*19);
    for(int y=0;y<h;y++)for(int x=0;x<w;x++){
        float dx=(x-w*0.5f)/(w*0.5f);
        float dy=(y-h*0.5f)/(h*0.5f);
        float alpha=0, R=230,G=235,B=240;
        float tipFactor = 1.0f;
        float widthFactor = 0.7f;
        switch(variant){
            case 0: tipFactor=1.2f; widthFactor=0.7f; break;
            case 1: tipFactor=1.5f; widthFactor=0.5f; break;
            case 2: tipFactor=1.0f; widthFactor=0.8f; break;
            case 3: tipFactor=1.8f; widthFactor=0.4f; break;
            case 4: tipFactor=1.0f; widthFactor=1.0f; break;
            case 5: tipFactor=1.3f; widthFactor=0.6f; break;
            case 6: tipFactor=1.1f; widthFactor=0.75f;break;
            case 7: tipFactor=1.6f; widthFactor=0.45f;break;
            case 8: tipFactor=0.9f; widthFactor=0.95f;break;
            case 9: tipFactor=1.4f; widthFactor=0.55f;break;
        }
        float nar;
        if(dy<0.0f){
            nar = (1.0f+dy*0.5f) * tipFactor;
        } else {
            nar = 1.0f;
        }
        float ax = fabsf(dx) / (widthFactor * std::max(nar, 0.1f));
        float rr = sqrtf(ax*ax + (dy>0 ? dy*dy*1.5f : dy*dy));
        alpha = clamp01(1.0f - rr) * 1.3f;
        if(variant==5 && fabsf(dx)<0.2f) alpha=clamp01(alpha+0.3f);
        float trail = perlin.noise(x*0.05f, y*0.025f)*0.1f;
        alpha = clamp01(alpha + trail);
        R=235;G=238;B=242;
        uint8_t*p=&t.data[(y*w+x)*4];
        p[0]=(uint8_t)(R*alpha);p[1]=(uint8_t)(G*alpha);p[2]=(uint8_t)(B*alpha);
        p[3]=(uint8_t)(230*alpha);
    }
    return t;
}

// ============================================================================
// 蒲公英变体 — 10种不同结构
// 蒲公英变体参数
struct DandelionCfg {
    const char* desc;
    int numFilaments;   // 丝毛数量
    float maxLen;       // 最大丝毛长度 (相对sz)
    float filamentThick;// 丝毛粗细
    float bend;         // 弯曲度
    bool hemisphere;    // 仅上半球辐射(带柄方向为下)
    bool fan;           // 扇形(限制角度范围)
    float fanHalfAngle; // 扇形半角(弧度)
    bool hasStem;       // 是否带柄
    bool hasSeed;       // 中心是否有卵形种子
    float seedSize;     // 种子大小(相对sz)
};

Texture generateDandelionVariant(int variant, uint32_t seed) {
    int sz=128; // 128×128 (风主指示)
    Texture t=makeTex(sz,sz);
    PerlinNoise2D perlin(seed+variant*23);
    PerlinNoise2D perlin2(seed+variant*23+77);
    float cx=sz*0.5f, cy=sz*0.5f;

    // filamentThick: 相对 128px 基准 ×2, 适配 256
    static const DandelionCfg cfgs[10] = {
        // 0: 球形中等长度绒毛, 带柄
        {"SphereMed+Stem",  120,0.38f, 6.0f, 0.10f, false, false, 3.14f, true,  false, 0},
        // 1: 半球长绒毛, 带柄
        {"HemiLong+Stem",   100,0.46f, 5.6f, 0.15f, true,  false, 3.14f, true,  false, 0},
        // 2: 盘形稀疏长绒毛, 带柄
        {"DiscSparse+Stem", 65, 0.44f, 6.4f, 0.06f, true,  false, 3.14f, true,  false, 0},
        // 3: 扇形稀疏长绒毛, 中心卵形种子
        {"FanSparse+Seed",  70, 0.42f, 6.0f, 0.05f, true,  true,  1.2f,  false, true,  0.14f},
        // 4: 球形稀疏长绒毛
        {"SphereSparse",    80, 0.44f, 6.4f, 0.08f, false, false, 3.14f, false, false, 0},
        // 5: 团状杂乱绒毛
        {"ClumpMessy",      160,0.34f, 5.0f, 0.30f, false, false, 3.14f, false, false, 0},
        // 6: 中心辐射密绒毛
        {"Dense",           220,0.32f, 4.0f, 0.12f, false, false, 3.14f, false, false, 0},
        // 7: 扇形稀疏长绒毛无种子, 宽扇
        {"FanWide_NoSeed",  60, 0.42f, 5.6f, 0.07f, true,  true,  1.4f,  false, false, 0},
        // 8: 扇形稀疏长绒毛无种子, 中扇
        {"FanMid_NoSeed",   52, 0.42f, 6.0f, 0.05f, true,  true,  0.9f,  false, false, 0},
        // 9: 扇形稀疏长绒毛无种子, 窄扇
        {"FanNarrow_NoSeed",44, 0.42f, 6.4f, 0.04f, true,  true,  0.5f,  false, false, 0},
    };
    const DandelionCfg& cfg = cfgs[variant];
    float maxLen = cfg.maxLen * sz;

    // 绘制柄 (从中心向下)
    if(cfg.hasStem){
        float stemLen = sz * 0.2f;
        int stemSteps = (int)(stemLen);
        for(int s=0;s<=stemSteps;s++){
            float ft=(float)s/stemSteps;
            float sx=cx, sy=cy+ft*stemLen;
            for(int oy=-1;oy<=1;oy++)for(int ox=-1;ox<=1;ox++){
                int ix=(int)sx+ox, iy=(int)sy+oy;
                if(ix<0||ix>=sz||iy<0||iy>=sz) continue;
                float a=clamp01(1.0f-(ox*ox+oy*oy)/3.0f)*0.7f;
                uint8_t*p=&t.data[(iy*sz+ix)*4];
                p[0]=(uint8_t)std::min(255.0f,p[0]+160*a);
                p[1]=(uint8_t)std::min(255.0f,p[1]+140*a);
                p[2]=(uint8_t)std::min(255.0f,p[2]+90*a);
                p[3]=(uint8_t)std::min(255.0f,p[3]+220*a);
            }
        }
    }

    // 绘制丝毛
    for(int i=0;i<cfg.numFilaments;i++){
        float baseAngle;
        if(cfg.fan){
            // 扇形: 在fanHalfAngle范围内分布 (朝上=负Y方向)
            float ft=(float)i/cfg.numFilaments;
            baseAngle = -1.5708f + (ft-0.5f)*2.0f*cfg.fanHalfAngle;
        } else if(cfg.hemisphere){
            // 半球: 仅上半圆 (朝上方向, 即-PI到0)
            float ft=(float)i/cfg.numFilaments;
            baseAngle = -3.14159f + ft*3.14159f;
        } else {
            // 全球: 0~2PI
            baseAngle = (float)i/cfg.numFilaments*6.28318f;
        }
        // 角度随机偏移
        baseAngle += perlin.noise(i*0.3f,0)*0.15f;
        // 长度随机变化
        float lenJitter = 0.75f + perlin2.noise(i*0.7f,1)*0.25f;
        float len = maxLen * lenJitter;

        // 逐段绘制弯曲丝毛
        int steps = std::max(2, (int)(len*0.5f));
        float px = cx, py = cy;
        float curAng = baseAngle;
        for(int s=1;s<=steps;s++){
            float ft2=(float)s/steps;
            float segLen = len/steps;
            curAng += perlin.noise(i*0.5f+ft2*3.0f,0)*cfg.bend;
            float nx=px+cosf(curAng)*segLen;
            float ny=py+sinf(curAng)*segLen;
            float thick = cfg.filamentThick*(1.0f-ft2*0.4f);
            float alpha = (1.0f-ft2*0.6f)*0.85f;
            int rad=(int)thick+1;
            for(int oy=-rad;oy<=rad;oy++)for(int ox=-rad;ox<=rad;ox++){
                int ix=(int)nx+ox,iy=(int)ny+oy;
                if(ix<0||ix>=sz||iy<0||iy>=sz) continue;
                float pa=alpha*clamp01(1.0f-(ox*ox+oy*oy)/((rad+0.5f)*(rad+0.5f)));
                uint8_t*p=&t.data[(iy*sz+ix)*4];
                p[0]=(uint8_t)std::min(255.0f,p[0]+240*pa);
                p[1]=(uint8_t)std::min(255.0f,p[1]+245*pa);
                p[2]=(uint8_t)std::min(255.0f,p[2]+225*pa);
                p[3]=(uint8_t)std::min(255.0f,p[3]+250*pa);
            }
            // 末端绒毛分叉 (带宽度的小段, 而非单像素)
            if(ft2>0.5f){
                int numTips=3+(int)(perlin2.noise(i*2.1f,ft2*5)*2.0f);
                for(int tip=0;tip<numTips;tip++){
                    float tipAng=curAng+perlin2.noise(i*1.3f+tip,ft2*5)*0.8f;
                    float tipLen=segLen*(1.5f+perlin.noise(tip*2.1f,i)*0.6f);
                    float tx=nx+cosf(tipAng)*tipLen;
                    float ty=ny+sinf(tipAng)*tipLen;
                    // 画带宽度的小段
                    int trad=std::max(1,(int)(thick*0.7f));
                    for(int oy2=-trad;oy2<=trad;oy2++)for(int ox2=-trad;ox2<=trad;ox2++){
                        int tix=(int)tx+ox2,tiy=(int)ty+oy2;
                        if(tix>=0&&tix<sz&&tiy>=0&&tiy<sz){
                            float ta=alpha*0.4f*clamp01(1.0f-(ox2*ox2+oy2*oy2)/((trad+0.5f)*(trad+0.5f)));
                            uint8_t*p=&t.data[(tiy*sz+tix)*4];
                            p[0]=(uint8_t)std::min(255.0f,p[0]+235*ta);
                            p[1]=(uint8_t)std::min(255.0f,p[1]+240*ta);
                            p[2]=(uint8_t)std::min(255.0f,p[2]+220*ta);
                            p[3]=(uint8_t)std::min(255.0f,p[3]+240*ta);
                        }
                    }
                }
            }
            px=nx; py=ny;
        }
    }

    // 中心核心: 所有蒲公英都有一个中心结构(种子头/花托)
    {
        float coreR = cfg.hasSeed ? cfg.seedSize*sz : sz*0.05f;
        for(int y=0;y<sz;y++)for(int x=0;x<sz;x++){
            float dx=(float)(x-cx), dy=(float)(y-cy);
            float d=sqrtf(dx*dx+dy*dy);
            if(d<coreR){
                float a=clamp01(1.0f-d/coreR);
                uint8_t*p=&t.data[(y*sz+x)*4];
                if(cfg.hasSeed){
                    // 卵形种子: 暖色
                    float ox=dx/(coreR*0.7f), oy=dy/(coreR*1.1f);
                    float od=sqrtf(ox*ox+oy*oy);
                    if(od<1.0f) a=clamp01(1.0f-od);
                }
                p[0]=(uint8_t)std::min(255.0f,p[0]+200*a);
                p[1]=(uint8_t)std::min(255.0f,p[1]+170*a);
                p[2]=(uint8_t)std::min(255.0f,p[2]+110*a);
                p[3]=(uint8_t)std::min(255.0f,p[3]+255*a);
            }
        }
    }
    return t;
}
// ============================================================================
// v57: generateSmokeVariant 已删除 — 烟雾改为纯体积升腾渲染 (见 particle_shaders.h
// volDensity type12 分支), 不再使用任何 2D blob 贴图 (旧贴图与云雾重复)。
// ============================================================================

// ============================================================================
// #1679 飞鸟翅膀贴图 — 10种 (原萤火虫槽位改为飞鸟; 萤火虫并入火星发光模型)
// 贴图布局 (128×128): 单侧翅膀展开图 (与昆虫翅膀同构)
//   u (x轴→): 0=翅根(身体附着处) → 1=翅尖
//   v (y轴↑): 0=后缘(trailing edge) → 1=前缘(leading edge)
//   左右翅共享同一贴图 (VS中按 x<0 镜像 UV)
// alpha=翅膀形状(边软过渡), RGB=羽毛图案(初级飞羽/覆羽/翅斑)
// 0雀 1燕 2鹰 3雁 4鹤 5鸽 6雀群雀 7雁群雁 8海鸥 9火烈鸟
// ============================================================================
// 本文件局部helper (textures5的static版本不可跨TU复用)
static float bwMixf(float a, float b, float t) { return a * (1.0f - t) + b * t; }
static float bwSmooth(float a, float b, float x) {
    float t = clamp01((x - a) / (b - a + 1e-6f));
    return t * t * (3.0f - 2.0f * t);
}
static void bwHsv2rgb(float h, float s, float v, float& r, float& g, float& b) {
    h = fmodf(h, 360.0f); if (h < 0) h += 360.0f;
    float c = v * s;
    float hp = h / 60.0f;
    float x = c * (1.0f - fabsf(fmodf(hp, 2.0f) - 1.0f));
    float m = v - c;
    if (hp < 1) { r=c+m; g=x+m; b=m; }
    else if (hp < 2) { r=x+m; g=c+m; b=m; }
    else if (hp < 3) { r=m; g=c+m; b=x+m; }
    else if (hp < 4) { r=m; g=x+m; b=c+m; }
    else if (hp < 5) { r=x+m; g=m; b=c+m; }
    else { r=c+m; g=m; b=x+m; }
}

// ============================================================================
// #1679 R4 飞鸟翅膀贴图 — 彻底重写: 完全展开的鸟翅+真实羽毛解剖
// 贴图 (#7925): 必须是明确的完全展开的翅膀 — 占满贴图整幅
//   u (x→): 0=翅根(肩) → 1=翼指尖 | v (y↑): 0=后缘 → 1=前缘
// 解剖分层 (真实鸟翼):
//   前缘带: 小覆羽(细密横排) | 中带: 大覆羽(羽端锯齿线)
//   后缘: 次级飞羽(u<0.5, 长羽) + 初级飞羽(u>0.45, 翼指扇形张开+V缝)
// 每根飞羽: 羽轴亮线 + 羽枝斜纹 + 羽缝暗线 + 羽根暗
// 0雀 1燕 2鹰 3雁 4鹤 5鸽 6雀群 7雁阵 8海鸥 9火烈鸟
// ============================================================================
Texture generateBirdWingVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    const int sz = 256; // #R4 128→256: 羽毛纹理细节
    Texture t = makeTex(sz, sz);
    PerlinNoise2D perlin(seed + variant * 97u + 11u);
    PerlinNoise2D perlin2(seed + variant * 53u + 29u);

    // ---- per-species: 弦宽profile(u向) + 后掠 + 羽数 ----
    struct BirdWing {
        float chord0, chord1, chord2; // u=0/0.45/1处弦宽(占贴图v高度比例)
        float spanX;   // 前缘后掠(v偏移)
        float trailUp; // 初级区后缘上收(翼指三角)
        int   primN;   // 初级飞羽数
        int   secN;    // 次级飞羽数
        float slit;    // 指缝深度
    };
    const BirdWing W[10] = {
        //0雀: 短圆, 浅指缝
        {0.66f, 0.74f, 0.30f, 0.02f, 0.10f, 9, 8, 0.45f},
        //1燕: 镰刀, 长尖+深缝
        {0.52f, 0.50f, 0.14f, -0.16f, 0.30f, 9, 7, 0.85f},
        //2鹰: 宽阔, 深指缝
        {0.62f, 0.82f, 0.52f, -0.06f, 0.14f, 7, 9, 0.90f},
        //3雁: 桨形
        {0.64f, 0.70f, 0.30f, -0.03f, 0.12f, 9, 9, 0.40f},
        //4鹤: 长直
        {0.60f, 0.66f, 0.24f, -0.05f, 0.14f, 10, 9, 0.50f},
        //5鸽: 圆翅
        {0.66f, 0.78f, 0.34f, 0.00f, 0.08f, 9, 8, 0.30f},
        //6雀群
        {0.62f, 0.70f, 0.28f, 0.02f, 0.10f, 9, 8, 0.45f},
        //7雁阵
        {0.64f, 0.70f, 0.30f, -0.03f, 0.12f, 9, 9, 0.40f},
        //8海鸥: 长窄
        {0.56f, 0.60f, 0.22f, -0.08f, 0.20f, 10, 8, 0.65f},
        //9火烈鸟: 宽
        {0.64f, 0.76f, 0.36f, -0.04f, 0.12f, 10, 9, 0.50f},
    };
    const BirdWing& w = W[variant];

    // ---- per-species 配色: 覆羽/次级飞羽/初级飞羽 ----
    struct BirdCol {
        float coH, coS, coV;
        float seH, seS, seV;
        float prH, prS, prV;
        float spotK;  // 翅斑(大覆羽带白斑)
    };
    const BirdCol C[10] = {
        { 32.0f,0.50f,0.62f,  28.0f,0.45f,0.44f, 24.0f,0.42f,0.32f, 0.55f }, //0雀
        {215.0f,0.32f,0.26f, 220.0f,0.38f,0.16f, 225.0f,0.42f,0.12f, 0.12f }, //1燕
        { 30.0f,0.50f,0.46f,  26.0f,0.45f,0.34f, 20.0f,0.48f,0.22f, 0.30f }, //2鹰
        { 36.0f,0.22f,0.58f,  33.0f,0.26f,0.46f, 28.0f,0.32f,0.30f, 0.50f }, //3雁
        { 42.0f,0.06f,0.90f, 40.0f,0.06f,0.84f, 232.0f,0.08f,0.15f, 0.08f }, //4鹤(黑初级)
        {216.0f,0.16f,0.64f, 218.0f,0.20f,0.50f, 220.0f,0.26f,0.36f, 0.70f }, //5鸽(双黑条)
        { 32.0f,0.46f,0.66f,  28.0f,0.42f,0.48f, 24.0f,0.40f,0.34f, 0.50f }, //6雀群
        { 36.0f,0.22f,0.58f,  33.0f,0.26f,0.46f, 28.0f,0.32f,0.30f, 0.50f }, //7雁阵
        {212.0f,0.08f,0.84f, 210.0f,0.08f,0.78f, 218.0f,0.10f,0.13f, 0.18f }, //8海鸥
        {345.0f,0.50f,0.82f, 350.0f,0.55f,0.74f, 262.0f,0.15f,0.13f, 0.25f }, //9火烈鸟
    };
    const BirdCol& c = C[variant];

    for (int py = 0; py < sz; py++) {
        for (int px = 0; px < sz; px++) {
            float u = (float)px / (float)(sz - 1);       // 0=翅根 1=翼尖
            float v = 1.0f - (float)py / (float)(sz - 1); // 0=后缘 1=前缘
            float n1 = perlin.noise(u * 7.0f, v * 7.0f) * 0.5f + 0.5f;
            float n2 = perlin2.noise(u * 18.0f, v * 18.0f) * 0.5f + 0.5f;

            // ============ 轮廓: 完全展开翅 (占满v 0.05..0.95) ============
            // 前缘: 平直+后掠; 翅根处圆肩下延
            float leadY = 0.95f + w.spanX * u * u;
            // 弦宽: 根→腕(0.45最宽)→翼尖收
            float chord;
            if (u < 0.45f) {
                float tt = u / 0.45f;
                chord = bwMixf(w.chord0, w.chord1, tt * tt * (3 - 2 * tt));
            } else {
                float tt = (u - 0.45f) / 0.55f;
                chord = bwMixf(w.chord1, w.chord2, tt * tt);
            }
            // 翅根圆肩: u<0.12处前缘下弯(肩羽圆)
            leadY -= 0.14f * bwSmooth(0.12f, 0.0f, u);
            // 后缘: 基准=leadY-chord; 初级区(u>0.45)上收成翼指三角
            float trailY = leadY - chord;
            if (u > 0.45f) {
                float tt = (u - 0.45f) / 0.55f;
                trailY += w.trailUp * tt * tt * 0.9f;
            }
            // 翅根后缘圆弧(腋圆)
            trailY += 0.10f * bwSmooth(0.10f, 0.0f, u);

            // alpha: 前缘锐利 / 后缘羽软
            float shape = bwSmooth(0.0f, 0.02f, leadY - v)
                        * bwSmooth(0.0f, 0.07f, v - trailY);
            shape *= bwSmooth(0.0f, 0.03f, u);
            shape *= bwSmooth(0.0f, 0.02f, 1.0f - u);

            // ============ 翼指: 初级飞羽扇形张开V缝 ============
            float primZone = bwSmooth(0.45f, 0.62f, u);
            if (primZone > 0.01f && shape > 0.01f) {
                float fu = (u - 0.45f) / 0.55f;               // 0..1
                // 羽编号沿后缘: 每根羽的"缝隙线"从覆羽端点向外斜伸到后缘
                float fId = fu * (float)w.primN;
                float fFrac = fId - floorf(fId);               // 0..1 羽内
                // 缝隙线: fFrac≈0处; 从后缘向内切, 深度随u(越靠翼尖越深)
                float seamDist = fabsf(fFrac - 0.0f);
                seamDist = std::min(seamDist, fabsf(seamDist - 1.0f));
                float seamLine = 1.0f - bwSmooth(0.0f, 0.08f, seamDist);
                // 切入深度: 后缘到前缘方向的深度比例(0.55=切过半弦)
                float cutDepth = w.slit * (0.35f + 0.65f * fu);
                float depthPos = (v - trailY) / std::max(leadY - trailY, 0.01f); // 0后缘→1前缘
                float cut = seamLine * bwSmooth(cutDepth, cutDepth * 0.35f, depthPos);
                shape *= (1.0f - cut * 0.97f);
            }
            if (shape <= 0.01f) continue;

            // ============ 羽毛分层 ============
            float r, g, b;
            float cr, cg, cb, srr, sgg, sbb, prr, pgg, pbb;
            bwHsv2rgb(c.coH, c.coS, c.coV, cr, cg, cb);
            bwHsv2rgb(c.seH, c.seS, c.seV, srr, sgg, sbb);
            bwHsv2rgb(c.prH, c.prS, c.prV, prr, pgg, pbb);

            // 归一化弦位: 0=前缘 1=后缘
            float chordPos = (leadY - v) / std::max(chord, 0.01f);
            // 大覆羽羽端线(锯齿波动): chordPos≈0.45
            float covertTip = 0.45f + 0.05f * sinf(u * 32.0f + n1 * 2.5f)
                             + 0.02f * sinf(u * 70.0f);

            if (chordPos < covertTip) {
                // === 覆羽区: 小覆羽(前1/3)+大覆羽 ===
                bool isSmall = chordPos < covertTip * 0.45f;
                // 排羽: 沿u横排
                float rows = isSmall ? 13.0f : 8.0f;
                float rowF = fmodf(u * rows, 1.0f); if (rowF < 0) rowF += 1.0f;
                float rowSeam = 1.0f - bwSmooth(0.0f, 0.14f, fabsf(rowF - 0.5f) * 2.0f);
                r = cr; g = cg; b = cb;
                if (!isSmall) {
                    // 大覆羽: 深一档+端部暗线
                    r = bwMixf(cr, srr, 0.30f); g = bwMixf(cg, sgg, 0.30f); b = bwMixf(cb, sbb, 0.30f);
                    float tipDark = bwSmooth(0.04f, 0.0f, fabsf(chordPos - covertTip));
                    r *= 1.0f - tipDark * 0.28f; g *= 1.0f - tipDark * 0.28f; b *= 1.0f - tipDark * 0.28f;
                }
                // 排羽缝
                r *= 0.86f + 0.14f * rowSeam; g *= 0.86f + 0.14f * rowSeam; b *= 0.86f + 0.14f * rowSeam;
                // 前缘羽缘亮线
                float edge = bwSmooth(0.06f, 0.0f, chordPos);
                r = bwMixf(r, 0.94f, edge * 0.55f);
                g = bwMixf(g, 0.92f, edge * 0.55f);
                b = bwMixf(b, 0.86f, edge * 0.55f);
                // 翅斑: 大覆羽区白斑(沿u中段)
                if (!isSmall) {
                    float spot = bwSmooth(0.20f, 0.35f, u) * (1.0f - bwSmooth(0.55f, 0.68f, u))
                               * bwSmooth(0.05f, 0.15f, chordPos) * c.spotK;
                    r = bwMixf(r, 0.96f, spot * 0.8f);
                    g = bwMixf(g, 0.96f, spot * 0.8f);
                    b = bwMixf(b, 0.93f, spot * 0.8f);
                }
            } else {
                // === 飞羽区: 次级(u<0.5)/初级(u>0.45) ===
                bool isPrim = (u > 0.45f);
                float fn = isPrim ? (float)w.primN : (float)w.secN;
                float fu = isPrim ? (u - 0.45f) / 0.55f : u / 0.50f;
                // 羽轴方向: 从覆羽端(翅内侧)向外后缘伸展
                // 每根羽的横向位置: 羽轴向翅尖方向逐根偏移
                float fId = fu * fn * 0.92f;
                // 羽内横向坐标: 沿弦向(v向)羽轴是斜线 — 用 chordPos+fu 组合相位
                float phase = fmodf(fId + (1.0f - chordPos) * 0.10f, 1.0f); if (phase < 0) phase += 1.0f;
                float shaftDist = fabsf(phase - 0.5f) * 2.0f;  // 0=羽轴 1=羽缝
                // 羽轴亮线
                float shaft = 1.0f - bwSmooth(0.0f, 0.09f, shaftDist);
                // 羽枝斜纹: 垂直羽轴(近似沿弦向), 频率沿羽长
                float barb = 0.5f + 0.5f * sinf(shaftDist * 26.0f + fu * 24.0f + n2 * 4.0f);
                // 羽缝
                float seam = bwSmooth(0.72f, 0.92f, shaftDist);
                if (isPrim) { r = prr; g = pgg; b = pbb; }
                else { r = srr; g = sgg; b = sbb; }
                // 羽轴: 骨白色亮线
                r = bwMixf(r, 0.85f, shaft * 0.45f);
                g = bwMixf(g, 0.82f, shaft * 0.45f);
                b = bwMixf(b, 0.74f, shaft * 0.45f);
                // 羽枝
                r *= 0.90f + 0.10f * barb; g *= 0.90f + 0.10f * barb; b *= 0.90f + 0.10f * barb;
                // 羽缝暗
                r *= 1.0f - seam * 0.32f; g *= 1.0f - seam * 0.32f; b *= 1.0f - seam * 0.32f;
                // 羽根(覆羽下)暗
                float rootD = bwSmooth(0.10f, 0.0f, chordPos - covertTip);
                r *= 1.0f - rootD * 0.30f; g *= 1.0f - rootD * 0.30f; b *= 1.0f - rootD * 0.30f;
            }

            // 绒感noise
            r *= 0.91f + 0.09f * n2; g *= 0.91f + 0.09f * n2; b *= 0.91f + 0.09f * n2;
            // 翅根肩羽暗
            float shoulder = 1.0f - bwSmooth(0.08f, 0.25f, u);
            r *= 1.0f - shoulder * 0.16f; g *= 1.0f - shoulder * 0.16f; b *= 1.0f - shoulder * 0.16f;

            uint8_t* p = &t.data[(py * sz + px) * 4];
            p[0] = (uint8_t)(clamp01(r) * 255.0f);
            p[1] = (uint8_t)(clamp01(g) * 255.0f);
            p[2] = (uint8_t)(clamp01(b) * 255.0f);
            p[3] = (uint8_t)(clamp01(shape) * 255.0f);
        }
    }
    return t;
}

// ============================================================================
// 烟花粒子贴图 — 硬核十字星 (白底由顶点色染色; 禁软晕叠雾)
// ============================================================================
Texture generateFireworkVariant(int variant, uint32_t seed) {
    const int sz = 64;
    Texture t = makeTex(sz, sz);
    float cx = sz * 0.5f, cy = sz * 0.5f;
    (void)variant; (void)seed;
    const float coreR = 3.2f;
    const float armW = 1.15f;
    const float armL = 18.0f;
    for (int y = 0; y < sz; y++) for (int x = 0; x < sz; x++) {
        float dx = (float)x - cx, dy = (float)y - cy;
        float r = sqrtf(dx * dx + dy * dy);
        float core = clamp01(1.0f - r / coreR);
        core = core * core * core;
        float ax = fabsf(dx), ay = fabsf(dy);
        float armH = clamp01(1.0f - ax / armW) * clamp01(1.0f - ay / armL);
        float armV = clamp01(1.0f - ay / armW) * clamp01(1.0f - ax / armL);
        float arms = std::max(armH, armV);
        arms = arms * arms * arms;
        float alpha = std::max(core, arms * 0.95f);
        if (alpha < 0.12f) continue;
        alpha = clamp01(0.40f + alpha * 0.60f);
        uint8_t* p = &t.data[(y * sz + x) * 4];
        p[0] = 255; p[1] = 255; p[2] = 255;
        p[3] = (uint8_t)(255.0f * alpha);
    }
    return t;
}

// ============================================================================
// 冰雹变体 — 全覆盖不透明冰面 (外形由封闭 hail mesh 决定, 非 volDensity)
// 0圆砾 1扁盘 2六棱柱 3八面晶 4粗砾团 5细霰 6巨块 7纺锤 8切面宝石 9双晶
// ============================================================================
Texture generateHailVariant(int variant, uint32_t seed) {
    // 全覆盖不透明冰面材质 — 外形由封闭 hail mesh 决定, 贴图禁止透明洞
    const int sz = 128; // 128×128 (风主指示)
    Texture t = makeTex(sz, sz);
    PerlinNoise2D perlin(seed + variant * 43);
    PerlinNoise2D perlin2(seed + variant * 43 + 60);
    float cx = sz * 0.5f, cy = sz * 0.5f;

    // 变体色温/裂纹密度/切面强度
    float cool[10]  = {0.00f, 0.05f, 0.02f, 0.08f, 0.00f, 0.04f, -0.02f, 0.06f, 0.10f, 0.03f};
    float crackF[10]= {0.55f, 0.40f, 0.70f, 0.65f, 0.50f, 0.35f, 0.75f, 0.60f, 0.85f, 0.55f};
    float facetF[10]= {0.25f, 0.15f, 0.70f, 0.55f, 0.30f, 0.10f, 0.60f, 0.35f, 0.90f, 0.40f};
    float v = (float)variant;

    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            float u = (float)x / (float)sz;
            float vv = (float)y / (float)sz;
            float n1 = perlin.noise(u * 4.0f + v * 0.1f, vv * 4.0f) * 0.5f + 0.5f;
            float n2 = perlin2.noise(u * 9.0f, vv * 9.0f) * 0.5f + 0.5f;
            float turb = turbulence2D(perlin2, u * 6.0f, vv * 6.0f, 4);
            float facetBand = fabsf(fmodf(u * (3.0f + facetF[variant] * 4.0f) + n1 * 0.3f, 1.0f) - 0.5f);
            float facet = clamp01(1.0f - facetBand * (4.0f + 6.0f * facetF[variant]));
            float crack = (turb > (0.58f - crackF[variant] * 0.12f)) ? 0.22f : 0.0f;
            float frost = clamp01(n2 * 0.35f + (1.0f - turb) * 0.15f);
            float hl = clamp01(0.55f + 0.25f * n1 + 0.20f * facet);
            float Rv = clamp01(0.78f + hl * 0.12f - crack * 0.18f + cool[variant] * 0.05f + frost * 0.04f);
            float Gv = clamp01(0.86f + hl * 0.08f - crack * 0.14f + frost * 0.06f);
            float Bv = clamp01(0.94f - crack * 0.06f + cool[variant] * 0.10f + frost * 0.04f);
            if (variant == 8) { Rv = Rv * 0.88f + 0.06f; Bv = std::min(1.0f, Bv + 0.08f); }
            if (variant == 5) { Rv = std::min(1.0f, Rv + 0.04f); Gv = std::min(1.0f, Gv + 0.03f); }
            uint8_t* p4 = &t.data[(y * sz + x) * 4];
            p4[0] = (uint8_t)(Rv * 255.0f);
            p4[1] = (uint8_t)(Gv * 255.0f);
            p4[2] = (uint8_t)(Bv * 255.0f);
            p4[3] = 255; // 强制不透明
            (void)cx; (void)cy;
        }
    }
    return t;
}

} // namespace ptex
