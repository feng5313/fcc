// ============================================================================
// procedural_textures4.cpp — 参数化粒子贴图变体生成器
// 为14种粒子类型各生成10种完全不同的程序化贴图
// ============================================================================
#include "procedural_textures.h"
#include "noise_engine.h"
#include "log.h"
#include <cmath>
#include <algorithm>
#include <vector>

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
                case 8: { // 流星 — 真实流星形态 (#1726): 白热球状头部 + 锥形烧蚀尾迹
                    // 方向约定: atlas无翻转, sprite顶(v=1)=生成图底部(dy>0) →
                    // 头部画在 dy≈+28s (sprite最顶=v≈0.94=运动方向前端);
                    // 物理CS roll=atan(-vel.x,vel.y)使sprite顶指向速度方向 → 头前尾后严格对齐;
                    // VS按速度向尾侧(-off.y)拉伸时头部锚定在前端 (近 Tip 无前导空带)
                    float hx = dx;
                    float hy = dy - 28.0f * s;          // 头部中心 (0, +28s → v=0.9375)
                    float rHead2 = hx * hx + hy * hy;
                    // 头部: 白热核心 + 暖色光晕 (高斯; 光晕近顶边自然裁切=头部贴前端)
                    float core = expf(-rHead2 / (2.0f * (2.2f * s) * (2.2f * s))) * 1.5f;
                    float halo = expf(-rHead2 / (2.0f * (5.5f * s) * (5.5f * s))) * 0.55f;
                    // 尾迹: 从头部向 -dy (sprite下=尾侧) 延伸, 锥形收窄+平方亮度衰减
                    float tLen = 52.0f * s;
                    float tT = clamp01((28.0f * s - dy) / tLen); // 0=头部, 1=尾尖
                    float tw = (3.2f * s) * (1.0f - 0.88f * tT); // 尾宽随距离收窄
                    float lat = fabsf(dx) / std::max(tw, 0.01f);
                    float tProfile = (1.0f - tT); tProfile *= tProfile;
                    float trail = clamp01(1.0f - lat) * tProfile * 0.65f;
                    // 轻微烧蚀噪声 (尾迹锯齿感)
                    float nn = perlin.noise(x * 0.05f, y * 0.04f) * 0.5f + 0.5f;
                    trail *= 0.75f + 0.25f * nn;
                    float aF = clamp01(core + halo + trail);
                    if (aF > 0.004f) {
                        // 色温: 头白热 → 尾橙红 (烧蚀温度梯度)
                        float heat = clamp01(core / (core + halo * 0.6f + trail + 1e-4f));
                        R = 255;
                        G = (int)(120.0f + 135.0f * heat);
                        B = (int)(20.0f + 235.0f * heat * heat);
                        alpha = aF;
                    }
                    break;
                }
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
// generateEmberTexture — #1699R5b 炽热火星 (陨石拖尾/落地爆炸溅射专用 slot165)
// 三层发光体: 白热实心亮核(σ0.16×1.6) + 橙红主环(σ0.38×0.95) + 暗红外晕(σ0.50×0.32)
// slot51光斑白核σ0.045在小quad(≤10px)内仅≈1px且中环α0.28-0.53, additive后R<140
// 不可见(诊断: alive4=20-81颗orange仅1/47) → ember保证r<0.3内α≥0.6
// 软饱和映射 aF=dens/(1+0.3dens): 中心→1.0, r0.2→0.87, r0.3→0.63, r0.4→0.42
// 颜色三段: 白热核(255,235,170) → 橙红主环(255,115,40) → 暗红边(200,55,18)
// ============================================================================
Texture generateEmberTexture(uint32_t seed) {
    const int sz = 128;
    Texture t = makeTex(sz, sz);
    PerlinNoise2D perlin(seed + 7717u);
    const float cx = sz * 0.5f, cy = cx;
    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            float R = 0, G = 0, B = 0; float alpha = 0;
            float nx = (x + 0.5f - cx) / cx;
            float ny = (y + 0.5f - cy) / cy;
            float edge = std::max(fabsf(nx), fabsf(ny));
            float edgeT = clamp01((edge - 0.80f) / (0.98f - 0.80f));
            float edgeKill = 1.0f - smoothstep(edgeT);
            if (edgeKill >= 0.001f) {
                float rr2 = sqrtf(nx * nx + ny * ny);
                auto gaussF = [](float r2, float sg) -> float {
                    if (sg < 1e-5f) return 0.0f;
                    float tt = r2 / sg;
                    return expf(-tt * tt);
                };
                float core  = gaussF(rr2, 0.16f) * 1.60f;   // 白热实心亮核
                float halo  = gaussF(rr2, 0.38f) * 0.95f;   // 橙红主环
                float outer = gaussF(rr2, 0.50f) * 0.32f;   // 暗红外晕
                float dens = core + halo + outer;
                if (dens > 0.002f) {
                    float nn = perlin.noise(x * 0.045f, y * 0.045f) * 0.5f + 0.5f;
                    dens *= (0.95f + 0.05f * nn);           // 微噪声颗粒感
                }
                dens *= edgeKill;
                float aF = dens / (1.0f + 0.30f * dens);
                aF = clamp01(aF);
                if (aF >= 0.008f) {
                    float hot = clamp01(gaussF(rr2, 0.20f));   // 白热因子
                    float mid = clamp01(gaussF(rr2, 0.42f));   // 橙红因子
                    R = 200.0f + 55.0f * mid + 0.0f * hot;     // 边200 → 中255 → 核255
                    G = 18.0f  + 97.0f * mid + 120.0f * hot;   // 18 → 115 → 235
                    B = 18.0f  + 22.0f * mid + 130.0f * hot;   // 18 → 40  → 170
                    alpha = aF;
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
// 贴图布局 (128×128): 单侧完全展开翅膀 (与昆虫翅膀同构, 左右翅共享, VS按 x<0 镜像)
//   u (x轴→): 0=翅根(肩) → 1=翼尖
//   v (y轴↑): 0=后缘(trailing) → 1=前缘(leading)
//
// 形状: 前/后缘围成的一整块实心翅 (禁止胶囊飞羽/次级飞羽挖洞 — 那会画成香肠指).
// RGB: 物种羽色画在实心翅上. shader 走凤蝶 pbr, 直接用 tc.rgb.
// 0雀 1燕 2鹰 3雁 4鹤 5鸽 6雀群 7雁阵 8海鸥 9火烈鸟
// ============================================================================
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
// 真鸟翅平面图 (禁止等宽胶囊 / 禁止填满方格的土豆):
//   前缘靠近贴图顶、接近直线; 后缘内段鼓出(次级飞羽), 外段收到尖(初级飞羽).
//   弦长: 肩中等 → 内约 1/4 最宽 → 外段线性收尖. pow>1 会把外半段留肥, 16行 ASCII 就是火腿肠.
struct BirdPlan {
    float peakU, rootChord, maxChord, tipChord, lead0, sweep, taperPow;
    int scallopN; float scallopAmp, scallopU0;
};
static float birdChordAt(const BirdPlan& p, float u) {
    u = clamp01(u);
    float chord;
    if (u <= p.peakU) {
        float t = bwSmooth(0.0f, p.peakU, u);
        chord = bwMixf(p.rootChord, p.maxChord, t);
    } else {
        float t = (u - p.peakU) / std::max(1.0f - p.peakU, 0.02f);
        t = powf(t, std::max(p.taperPow, 0.50f));
        chord = bwMixf(p.maxChord, p.tipChord, t);
    }
    return std::max(chord, 0.045f);
}
static void birdLeadTrail(const BirdPlan& p, float u, float& lead, float& trail) {
    u = clamp01(u);
    float chord = birdChordAt(p, u);
    lead = p.lead0 - p.sweep * u; // 线性后掠; u² 几乎不动, 看起来又是平行胶囊
    trail = lead - chord;
    if (p.scallopN > 0 && u > p.scallopU0) {
        float tt = (u - p.scallopU0) / std::max(1.0f - p.scallopU0, 0.02f);
        float slot = 0.5f + 0.5f * sinf(tt * (float)p.scallopN * 6.2831853f);
        trail += p.scallopAmp * slot * tt;
    }
    if (lead > 0.98f) lead = 0.98f;
    if (trail < 0.02f) trail = 0.02f;
    if (trail > lead - 0.045f) trail = lead - 0.045f;
}

Texture generateBirdWingVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    const int sz = 128; // atlas 单槽 ≤128
    Texture t = makeTex(sz, sz);
    PerlinNoise2D perlin(seed + variant * 97u + 11u);
    PerlinNoise2D perlin2(seed + variant * 53u + 29u);

    // peakU, root, max, tip, lead0, sweep, taperPow, scallopN, amp, u0
    // 贴图铺满槽位最宽处: 世界弦长由 mesh chord 决定. 槽内留大块透明再映射到窄四边形 = 二次缩弦 = 俯视一条线.
    // 像素弦长 25%/80% ≥1.7 保证外段收尖, 不是等宽胶囊.
    static const BirdPlan kPlan[10] = {
        {0.26f, 0.72f, 0.90f, 0.12f,  0.97f, 0.10f, 1.00f, 0, 0, 1},           // 雀
        {0.16f, 0.42f, 0.52f, 0.07f,  0.97f, 0.28f, 0.90f, 0, 0, 1},           // 燕 镰翅
        {0.30f, 0.80f, 0.94f, 0.16f,  0.97f, 0.06f, 1.05f, 6, 0.022f, 0.58f},  // 鹰
        {0.28f, 0.74f, 0.88f, 0.14f,  0.96f, 0.08f, 1.00f, 5, 0.018f, 0.62f},  // 雁
        {0.22f, 0.58f, 0.72f, 0.10f,  0.97f, 0.16f, 0.95f, 0, 0, 1},           // 鹤
        {0.28f, 0.70f, 0.88f, 0.12f,  0.97f, 0.10f, 1.00f, 0, 0, 1},           // 鸽
        {0.26f, 0.72f, 0.90f, 0.12f,  0.97f, 0.10f, 1.00f, 0, 0, 1},           // 雀群
        {0.28f, 0.74f, 0.88f, 0.14f,  0.96f, 0.08f, 1.00f, 5, 0.018f, 0.62f},  // 雁阵
        {0.20f, 0.50f, 0.62f, 0.08f,  0.97f, 0.22f, 0.92f, 0, 0, 1},           // 海鸥
        {0.26f, 0.64f, 0.80f, 0.12f,  0.96f, 0.12f, 1.00f, 0, 0, 1},           // 火烈鸟
    };
    const BirdPlan& plan = kPlan[variant];

    struct Pal { float cH,cS,cV, sH,sS,sV, pH,pS,pV, barK; };
    const Pal P[10] = {
        { 32.f,0.58f,0.78f,  28.f,0.52f,0.62f,  24.f,0.50f,0.52f, 0.85f },
        {212.f,0.42f,0.62f, 218.f,0.40f,0.52f, 222.f,0.38f,0.48f, 0.20f },
        { 30.f,0.55f,0.70f,  26.f,0.52f,0.58f,  20.f,0.55f,0.50f, 0.35f },
        { 36.f,0.28f,0.72f,  32.f,0.30f,0.60f,  28.f,0.35f,0.52f, 0.40f },
        { 40.f,0.06f,0.94f,  40.f,0.05f,0.88f, 230.f,0.12f,0.48f, 0.08f },
        {210.f,0.18f,0.78f, 215.f,0.20f,0.64f, 218.f,0.22f,0.52f, 0.95f },
        { 32.f,0.58f,0.78f,  28.f,0.52f,0.62f,  24.f,0.50f,0.52f, 0.85f },
        { 36.f,0.28f,0.72f,  32.f,0.30f,0.60f,  28.f,0.35f,0.52f, 0.40f },
        {210.f,0.08f,0.94f, 208.f,0.10f,0.86f, 220.f,0.20f,0.48f, 0.15f },
        {348.f,0.48f,0.92f, 350.f,0.52f,0.82f, 265.f,0.18f,0.50f, 0.20f },
    };
    const Pal& pal = P[variant];

    int opaqueN = 0;
    double sumR = 0, sumG = 0, sumB = 0, minL = 1.0;
    int minX = sz, maxX = 0, minY = sz, maxY = 0;

    for (int py = 0; py < sz; py++) {
        for (int px = 0; px < sz; px++) {
            float u = (float)px / (float)(sz - 1);
            float v = 1.0f - (float)py / (float)(sz - 1);
            float n1 = perlin.noise(u * 8.0f, v * 8.0f) * 0.5f + 0.5f;
            float n2 = perlin2.noise(u * 20.0f, v * 20.0f) * 0.5f + 0.5f;

            float lead, trail;
            birdLeadTrail(plan, u, lead, trail);

            // 一整块实心翅, 只在边缘 AA
            float shape = bwSmooth(0.0f, 0.018f, lead - v) * bwSmooth(0.0f, 0.022f, v - trail);
            shape *= bwSmooth(0.0f, 0.008f, u) * bwSmooth(0.0f, 0.010f, 1.0f - u);
            if (shape <= 0.02f) continue;

            float span = std::max(lead - trail, 0.01f);
            float chordPos = (lead - v) / span; // 0前缘 1后缘

            float cr,cg,cb, sr,sg,sb, pr,pg,pb;
            bwHsv2rgb(pal.cH, pal.cS, pal.cV, cr,cg,cb);
            bwHsv2rgb(pal.sH, pal.sS, pal.sV, sr,sg,sb);
            bwHsv2rgb(pal.pH, pal.pS, pal.pV, pr,pg,pb);

            float primW = bwSmooth(0.46f, 0.62f, u);
            float secW  = (1.0f - primW) * bwSmooth(0.12f, 0.28f, u);
            float covW  = 1.0f - primW - secW;
            float r = cr * covW + sr * secW + pr * primW;
            float g = cg * covW + sg * secW + pg * primW;
            float b = cb * covW + sb * secW + pb * primW;

            // 覆羽鳞片: 亮度条, 不挖洞
            float rows = 9.0f;
            float rowF = fmodf(u * rows + n1 * 0.10f, 1.0f); if (rowF < 0) rowF += 1.0f;
            float seam = bwSmooth(0.42f, 0.50f, fabsf(rowF - 0.5f) * 2.0f);
            r *= 1.0f - seam * 0.10f * covW;
            g *= 1.0f - seam * 0.10f * covW;
            b *= 1.0f - seam * 0.10f * covW;

            // 次级飞羽轴: 平行亮线
            float secId = u * 8.0f;
            float secFrac = secId - floorf(secId);
            float shaft = 1.0f - bwSmooth(0.0f, 0.14f, fabsf(secFrac - 0.5f) * 2.0f);
            r = bwMixf(r, 0.94f, shaft * 0.22f * secW);
            g = bwMixf(g, 0.91f, shaft * 0.22f * secW);
            b = bwMixf(b, 0.84f, shaft * 0.22f * secW);

            // 初级飞羽纹
            float barb = 0.5f + 0.5f * sinf(chordPos * 28.0f + u * 16.0f + n2 * 2.5f);
            r *= 1.0f - primW * (0.08f - 0.08f * barb);
            g *= 1.0f - primW * (0.08f - 0.08f * barb);
            b *= 1.0f - primW * (0.08f - 0.08f * barb);

            // 前缘微亮
            float edge = bwSmooth(0.10f, 0.0f, chordPos);
            r = bwMixf(r, 0.95f, edge * 0.28f);
            g = bwMixf(g, 0.93f, edge * 0.28f);
            b = bwMixf(b, 0.88f, edge * 0.28f);

            if (pal.barK > 0.2f && variant != 5) {
                float bar = bwSmooth(0.22f, 0.32f, u) * (1.0f - bwSmooth(0.50f, 0.62f, u));
                r = bwMixf(r, 0.96f, bar * pal.barK * 0.55f);
                g = bwMixf(g, 0.94f, bar * pal.barK * 0.55f);
                b = bwMixf(b, 0.88f, bar * pal.barK * 0.50f);
            }
            if (variant == 5) {
                float d1 = fabsf(u - 0.36f), d2 = fabsf(u - 0.48f);
                float band = bwSmooth(0.028f, 0.010f, std::min(d1, d2));
                r = bwMixf(r, 0.28f, band * 0.70f);
                g = bwMixf(g, 0.28f, band * 0.70f);
                b = bwMixf(b, 0.32f, band * 0.70f);
            }
            if (variant == 4 || variant == 8) {
                float tip = bwSmooth(0.72f, 0.88f, u);
                r = bwMixf(r, 0.42f, tip * 0.45f);
                g = bwMixf(g, 0.44f, tip * 0.45f);
                b = bwMixf(b, 0.50f, tip * 0.50f);
            }
            if (variant == 9) {
                float tip = bwSmooth(0.70f, 0.86f, u);
                r = bwMixf(r, 0.28f, tip * 0.55f);
                g = bwMixf(g, 0.26f, tip * 0.55f);
                b = bwMixf(b, 0.28f, tip * 0.55f);
            }

            r *= 0.97f + 0.06f * (n2 - 0.5f);
            g *= 0.97f + 0.06f * (n2 - 0.5f);
            b *= 0.97f + 0.06f * (n2 - 0.5f);

            float lum = 0.299f * r + 0.587f * g + 0.114f * b;
            if (lum < 0.42f) {
                float scv = 0.42f / std::max(lum, 0.01f);
                r *= scv; g *= scv; b *= scv;
            }

            uint8_t* p = &t.data[(py * sz + px) * 4];
            p[0] = (uint8_t)(clamp01(r) * 255.0f);
            p[1] = (uint8_t)(clamp01(g) * 255.0f);
            p[2] = (uint8_t)(clamp01(b) * 255.0f);
            p[3] = (uint8_t)(clamp01(shape) * 255.0f);
            if (p[3] > 16) {
                opaqueN++;
                sumR += r; sumG += g; sumB += b;
                float L = 0.299f * r + 0.587f * g + 0.114f * b;
                if (L < minL) minL = L;
                if (px < minX) minX = px; if (px > maxX) maxX = px;
                if (py < minY) minY = py; if (py > maxY) maxY = py;
            }
        }
    }

    // 透明像素填入邻域RGB, 避免 mipmap 把黑边滤进翅膀
    {
        std::vector<uint8_t> copy = t.data;
        for (int pass = 0; pass < 6; pass++) {
            copy = t.data;
            for (int y = 0; y < sz; y++) {
                for (int x = 0; x < sz; x++) {
                    uint8_t* p = &t.data[(y * sz + x) * 4];
                    if (p[3] > 8) continue;
                    int sr=0, sg=0, sb=0, n=0;
                    for (int oy = -1; oy <= 1; oy++) {
                        for (int ox = -1; ox <= 1; ox++) {
                            int nx = x + ox, ny = y + oy;
                            if (nx < 0 || ny < 0 || nx >= sz || ny >= sz) continue;
                            const uint8_t* q = &copy[(ny * sz + nx) * 4];
                            if (q[3] <= 8) continue;
                            sr += q[0]; sg += q[1]; sb += q[2]; n++;
                        }
                    }
                    if (n > 0) {
                        p[0] = (uint8_t)(sr / n);
                        p[1] = (uint8_t)(sg / n);
                        p[2] = (uint8_t)(sb / n);
                    }
                }
            }
        }
    }

    float bboxW = (opaqueN && maxX >= minX) ? (float)(maxX - minX + 1) : 0;
    float bboxH = (opaqueN && maxY >= minY) ? (float)(maxY - minY + 1) : 0;

    int nComp = 0, minChordPx = sz, holeCols = 0;
    {
        std::vector<uint8_t> seen((size_t)sz * sz, 0);
        auto at = [&](int x, int y) -> bool {
            return t.data[((size_t)y * sz + x) * 4 + 3] > 16;
        };
        for (int y = 0; y < sz; y++) {
            for (int x = 0; x < sz; x++) {
                if (!at(x, y) || seen[y * sz + x]) continue;
                nComp++;
                int qh = 0, qt = 0;
                int qx[16384], qy[16384];
                qx[qt] = x; qy[qt] = y; qt++;
                seen[y * sz + x] = 1;
                while (qh < qt) {
                    int cx = qx[qh], cy = qy[qh]; qh++;
                    const int dx[4] = {1,-1,0,0}, dy[4] = {0,0,1,-1};
                    for (int k = 0; k < 4; k++) {
                        int nx = cx + dx[k], ny = cy + dy[k];
                        if (nx < 0 || ny < 0 || nx >= sz || ny >= sz) continue;
                        if (seen[ny * sz + nx] || !at(nx, ny)) continue;
                        seen[ny * sz + nx] = 1;
                        if (qt < 16384) { qx[qt] = nx; qy[qt] = ny; qt++; }
                    }
                }
            }
        }
        for (int x = minX; x <= maxX; x++) {
            int y0 = -1, y1 = -1, runs = 0, prev = 0;
            for (int y = 0; y < sz; y++) {
                int on = at(x, y) ? 1 : 0;
                if (on && !prev) { runs++; if (y0 < 0) y0 = y; }
                if (on) y1 = y;
                prev = on;
            }
            if (runs > 1) holeCols++;
            int ch = (y0 >= 0) ? (y1 - y0 + 1) : 0;
            float u = (float)x / (float)(sz - 1);
            if (u > 0.12f && u < 0.88f && ch < minChordPx) minChordPx = ch;
        }
    }

    auto pixChord = [&](float xf) -> int {
        if (maxX < minX) return 0;
        int x = minX + (int)(xf * (float)(maxX - minX) + 0.5f);
        if (x < 0) x = 0; if (x >= sz) x = sz - 1;
        int y0 = -1, y1 = -1;
        for (int y = 0; y < sz; y++) {
            if (t.data[((size_t)y * sz + x) * 4 + 3] <= 16) continue;
            if (y0 < 0) y0 = y;
            y1 = y;
        }
        return (y0 >= 0) ? (y1 - y0 + 1) : 0;
    };
    int pc25 = pixChord(0.25f), pc80 = pixChord(0.80f);
    float taper = (pc80 > 0) ? ((float)pc25 / (float)pc80) : 0.0f;
    const char* shapeTag = (taper < 1.7f) ? "FAIL-capsule" : ((taper > 8.0f) ? "FAIL-needle" : "OK-wing");
    dbgPrint("[ptex] bird wing v=%d %dx%d cov=%.1f%% avgRGB=(%.2f,%.2f,%.2f) minLum=%.3f "
             "bbox=%dx%d aspect=%.2f comps=%d minChord=%d holeCols=%d pixChord25=%d pixChord80=%d taper=%.2f %s\n",
            variant, sz, sz, 100.0f * (float)opaqueN / (float)(sz * sz),
            opaqueN ? sumR / opaqueN : 0, opaqueN ? sumG / opaqueN : 0,
            opaqueN ? sumB / opaqueN : 0, opaqueN ? minL : 0,
            (int)bboxW, (int)bboxH, bboxH > 1.0f ? bboxW / bboxH : 0,
            nComp, minChordPx, holeCols, pc25, pc80, taper, shapeTag);
    {
        const int aw = 32, ah = 16;
        char row[40];
        for (int ay = 0; ay < ah; ay++) {
            int n = 0;
            for (int ax = 0; ax < aw; ax++) {
                int px = ax * sz / aw, py = ay * sz / ah;
                uint8_t a = t.data[((size_t)py * sz + px) * 4 + 3];
                row[n++] = (a > 80) ? '#' : (a > 16 ? '+' : '.');
            }
            row[n] = 0;
            dbgPrint("[ptex] birdASCII v=%d %s\n", variant, row);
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

// ============================================================================
// 雪雹陨贴图变体 (#1699 任务二1) — 全覆盖不透明材质 (外形由封闭 body mesh 决定)
// 0粉雪 1棱雪 2霜花 3幻晶雪(玄幻自发光) | 4圆砾冰雹 5辉光雹(玄幻自发光)
// | 6陨铁 7熔岩核 8暗星尘 9焰星 = 4种陨石(裂纹自发光)
// ============================================================================
Texture generateSnowBoltVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    const int sz = 128; // 128×128 全覆盖不透明
    Texture t = makeTex(sz, sz);
    PerlinNoise2D perlin(seed + variant * 43);
    PerlinNoise2D perlin2(seed + variant * 43 + 60);
    PerlinNoise2D perlin3(seed + variant * 43 + 137);
    float cx = sz * 0.5f, cy = sz * 0.5f;

    // ---- variant==4: 直接复用原版冰雹冰面材质 (风主指定保留"常见冰雹") ----
    if (variant == 4) {
        t = generateHailVariant(0, seed + 77);
        return t;
    }

    auto fold60 = [](float ang) -> float {
        const float PI = 3.14159265f, TAU = 6.2831853f;
        float a = ang;
        a = fmodf(a, TAU); if (a < 0) a += TAU;
        a = fmodf(a, PI / 3.0f);
        if (a > PI / 6.0f) a = PI / 3.0f - a;
        return a;
    };
    // #1699R7 陨石家族辅助: ssR=smoothstep(0,1,x) / rimFire6=外缘烧蚀环带0.55-1.0
    // / ballMask6=圆形渐隐mask(r0.82-1.0→0, 火球轮廓)
    auto ssR = [](float x) -> float {
        x = x < 0.f ? 0.f : (x > 1.f ? 1.f : x);
        return x * x * (3.f - 2.f * x);
    };
    // 捕获r(像素半径0~1角)的闭包, 依赖循环变量r → 定义为带r实参的形式
    auto rimFireR = [ssR](float rArg) -> float {
        return ssR(clamp01((rArg - 0.55f) / 0.45f));
    };
    auto ballMaskR = [ssR](float rArg) -> float {
        return 1.0f - ssR(clamp01((rArg - 0.82f) / 0.18f));
    };

    const float v = (float)variant;
    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            float u = (float)x / (float)sz;
            float vv = (float)y / (float)sz;
            float dx = u - 0.5f, dy = vv - 0.5f;
            float r = sqrtf(dx * dx + dy * dy) * 2.0f;   // 0中心~1角
            float n1 = perlin.noise(u * 4.0f + v * 0.1f, vv * 4.0f) * 0.5f + 0.5f;
            float n2 = perlin2.noise(u * 9.0f, vv * 9.0f) * 0.5f + 0.5f;
            float turb = turbulence2D(perlin2, u * 6.0f, vv * 6.0f, 4);
            float ang = atan2f(dy, dx);
            float a6 = fold60(ang);

            float Rv, Gv, Bv;
            float flakeA = 1.0f;                 // #1699R1: flake六芒星形状alpha(其余=1)
            if (variant <= 3) {
                // ===== #1699R3 雪flake家族: 4种本质不同剪影 (风主#8090整改) =====
                // 0粉雪=厚实六角板+短宽臂 / 1棱雪=长针星(细针+稀疏侧刺)
                // 2霜花=经典密枝蕨叶 / 3幻晶雪=主臂+30°辅臂+外环曼陀罗(紫青辉)
                // 全部alpha距离场+AA; 坐标: rPx∈[0,64](r=1角), a6∈[0,π/6]折叠臂系
                const float aa = 1.2f;
                const float halfPx = 0.5f * (float)sz;
                const float rPx = r * halfPx;
                auto ss01 = [](float x) { return x < 0.f ? 0.f : (x > 1.f ? 1.f : x * x * (3.f - 2.f * x)); };
                auto segDist = [](float px, float py, float ax, float ay,
                                  float bx, float by) -> float {
                    float abx = bx - ax, aby = by - ay;
                    float tt = ((px - ax) * abx + (py - ay) * aby)
                             / std::max(abx * abx + aby * aby, 1e-5f);
                    tt = std::min(std::max(tt, 0.0f), 1.0f);
                    float qx = ax + abx * tt, qy = ay + aby * tt;
                    return sqrtf((px - qx) * (px - qx) + (py - qy) * (py - qy));
                };
                // 六角板填充 (apothem/cos(fold) 精确直边)
                auto hexFill = [&](float radiusPx, float aaPx) -> float {
                    float apoth = radiusPx * 0.8660254f;
                    float hexR = apoth / std::max(cosf(a6), 0.25f);
                    return 1.0f - ss01((rPx - hexR) / aaPx);
                };
                // 主臂系 (沿a6臂轴: along=径向, side=横向)
                const float along = rPx * cosf(a6);
                const float side = rPx * sinf(a6);
                const float edgeN = (perlin3.noise(u * 30.0f, vv * 30.0f) * 0.5f + 0.5f - 0.5f) * 1.2f;
                float alphaS = 0.0f;
                float facetShade = 0.0f;         // v0板面六分区明暗
                float armRidge = 0.0f;           // 臂中心棱线(亮带)
                if (variant == 0) {
                    // --- 粉雪: 经典六重枝晶 (#1699R5 vision: 旧厚六角板R0.31+短宽臂=实心方块感) ---
                    // 小六核(R=0.085) + 锥形主臂(至0.46, 宽2.8→0.8) + 两级对生侧枝 = 标准雪晶剪影
                    alphaS = hexFill(0.085f * halfPx, aa) * 0.96f;
                    facetShade = 0.35f;                    // 核区弱六分区(主层次在枝臂)
                    float armEnd = 0.46f * halfPx;
                    const float wA0 = 2.8f, wA1 = 0.8f;
                    float aArm = (1.0f - ss01((fabsf(side)
                                 - (wA0 + (wA1 - wA0) * clamp01(along / armEnd)) - edgeN) / aa))
                               * (1.0f - ss01((along - armEnd) / aa))
                               * ss01((along + 1.5f) / aa);
                    alphaS = std::max(alphaS, aArm);
                    armRidge = 1.0f;
                    // L1侧枝: 沿臂4对(60°伸出, 长度递减, 宽随臂位收窄)
                    const float c60 = 0.5f, s60 = 0.8660254f;
                    for (int bI = 0; bI < 4; bI++) {
                        float bPos = (0.085f + 0.072f * (float)bI) * halfPx;
                        float bLen = (0.105f - 0.016f * (float)bI) * halfPx;
                        for (int sgn = 0; sgn < 2; sgn++) {
                            float s60v = sgn ? -s60 : s60;
                            float ax = bPos, ay = 0.0f;
                            float bx2 = ax + c60 * bLen, by2 = ay + s60v * bLen;
                            float dBr = segDist(along, side, ax, ay, bx2, by2);
                            float bW = 1.9f - 0.9f * (bPos / armEnd);
                            float aBr = 1.0f - ss01((dBr - bW) / aa);
                            alphaS = std::max(alphaS, aBr);
                            // L2微枝: L1中点垂直伸出小刺 (蕨叶层次感)
                            float mx2 = ax + c60 * bLen * 0.52f, my2 = ay + s60v * bLen * 0.52f;
                            float pDir2 = sgn ? -c60 : c60;
                            float dBr2 = segDist(along, side, mx2, my2,
                                                 mx2 + pDir2 * 0.030f * halfPx,
                                                 my2 + s60 * 0.030f * halfPx);
                            alphaS = std::max(alphaS, (1.0f - ss01((dBr2 - 0.45f) / aa)) * aBr);
                        }
                    }
                } else if (variant == 1) {
                    // --- 棱雪: 长针星 — 细主针(0.44) + 2对稀疏侧刺 ---
                    float armEnd = 0.44f * halfPx;
                    float wN = (1.5f - 1.0f * clamp01(along / armEnd)) + edgeN * 0.5f;
                    float aArm = (1.0f - ss01((fabsf(side) - wN) / aa))
                               * (1.0f - ss01((along - armEnd) / aa));
                    alphaS = aArm;
                    armRidge = 1.0f;
                    // 侧刺对: at along=0.14/0.24 (纹理归一: ×halfPx), ±60°伸出0.075
                    const float c60 = 0.5f, s60 = 0.8660254f;
                    for (int bI = 0; bI < 2; bI++) {
                        float bPos = (bI == 0) ? 0.14f * halfPx : 0.235f * halfPx;
                        float bLen = (bI == 0) ? 0.085f * halfPx : 0.060f * halfPx;
                        for (int sgn = 0; sgn < 2; sgn++) {
                            float s60v = sgn ? -s60 : s60;
                            float dBr = segDist(along, side,
                                                bPos, wN * 0.5f,
                                                bPos + c60 * bLen, wN * 0.5f + s60v * bLen);
                            alphaS = std::max(alphaS, 1.0f - ss01((dBr - 0.55f) / aa));
                        }
                    }
                } else if (variant == 2) {
                    // --- 霜花: 经典密枝蕨叶 — 主臂(0.42) + 两级侧枝 ---
                    float armEnd = 0.42f * halfPx;
                    float wN = (2.6f - 1.9f * clamp01(along / armEnd)) + edgeN;
                    float aArm = (1.0f - ss01((fabsf(side) - wN) / aa))
                               * (1.0f - ss01((along - armEnd) / aa));
                    alphaS = aArm;
                    const float c60 = 0.5f, s60 = 0.8660254f;
                    // L1侧枝: 沿臂每7px一对, len递减(0.11→0.05)×halfPx/64
                    for (int bI = 0; bI < 4; bI++) {
                        float bPos = (0.085f + 0.052f * (float)bI) * halfPx;
                        if (bPos > armEnd - 2.0f) break;
                        float bLen = (0.110f - 0.018f * (float)bI) * halfPx;
                        for (int sgn = 0; sgn < 2; sgn++) {
                            float s60v = sgn ? -s60 : s60;
                            float ax = bPos, ay = wN * 0.4f;
                            float bx = ax + c60 * bLen, by = ay + s60v * bLen;
                            float dBr = segDist(along, side, ax, ay, bx, by);
                            float aBr = 1.0f - ss01((dBr - 0.7f) / aa);
                            alphaS = std::max(alphaS, aBr);
                            // L2次级枝: 从L1中点垂直伸出0.035 (羽状复叶)
                            float mx = ax + c60 * bLen * 0.55f, my = ay + s60v * bLen * 0.55f;
                            float pDir = sgn ? -c60 : c60;   // 垂直于L1方向
                            float dBr2 = segDist(along, side, mx, my,
                                                 mx + pDir * 0.040f * halfPx, my + s60 * 0.040f * halfPx);
                            alphaS = std::max(alphaS, (1.0f - ss01((dBr2 - 0.5f) / aa)) * aBr);
                        }
                    }
                } else {
                    // --- 幻晶雪: 曼陀罗 — 主臂+30°辅臂+外环+六角核环 (紫青极光) ---
                    // 辅臂系: 折叠到30°方向
                    float b6 = fabsf(fmodf(ang, 3.14159265f / 3.0f) - 3.14159265f / 6.0f);
                    float alongS = rPx * cosf(b6), sideS = rPx * sinf(b6);
                    // 主臂 0.38 (宽2.2→0.7)
                    float armEnd = 0.38f * halfPx;
                    float wP = (2.2f - 1.5f * clamp01(along / armEnd)) + edgeN * 0.6f;
                    alphaS = std::max(alphaS, (1.0f - ss01((fabsf(side) - wP) / aa))
                                            * (1.0f - ss01((along - armEnd) / aa)));
                    // 辅臂 0.26 (宽1.3→0.5)
                    float armEndS = 0.26f * halfPx;
                    float wS = (1.3f - 0.8f * clamp01(alongS / armEndS));
                    alphaS = std::max(alphaS, (1.0f - ss01((fabsf(sideS) - wS) / aa))
                                            * (1.0f - ss01((alongS - armEndS) / aa)));
                    // 外光环环 (R=0.445, 线宽1.3px) + 六角核环 (R=0.10, 1.7px)
                    float ringOut = 1.0f - ss01((fabsf(rPx - 0.445f * halfPx) - 1.3f) / aa);
                    alphaS = std::max(alphaS, ringOut);
                    alphaS = std::max(alphaS, hexFill(0.115f * halfPx, aa)
                                            - hexFill(0.115f * halfPx - 2.6f, aa) * 0.55f);
                    // 主臂末端小菱形坠 (玄幻装饰)
                    float dDia = segDist(along, side, armEnd * 0.92f, 0.0f, armEnd * 1.06f, 0.0f);
                    alphaS = std::max(alphaS, (1.0f - ss01((dDia - 2.2f) / aa)));
                    armRidge = 0.7f;
                }
                // 中心核 (v1/v2小核, v0并入板, v3有核环)
                if (variant == 1 || variant == 2)
                    alphaS = std::max(alphaS, 1.0f - ss01((rPx - 0.05f * halfPx) / aa));
                flakeA = alphaS;
                if (alphaS > 0.002f) {
                    // 冰晶底色: 冷白高亮
                    float hl = clamp01(0.66f + 0.22f * n1);
                    Rv = clamp01(0.84f + hl * 0.14f);
                    Gv = clamp01(0.91f + hl * 0.08f);
                    Bv = clamp01(0.98f);
                    // 板面六分区明暗 (v0) / 臂中心棱线提亮 (v1/v2/v3)
                    if (variant == 0 && facetShade > 0.0f) {
                        // #1699R3c: 六扇区棱面对比 0.12→0.32 (0.90+0.12太弱像方块)
                        // 三棱柱感: 交替扇面暗/亮, 暗面染青蓝模拟冰晶背光棱
                        float sec6 = sinf(ang * 3.0f);
                        float facet = 0.5f + 0.5f * sec6;
                        float facetD = 1.0f - facet;                 // 暗面占比
                        Rv *= (0.80f + 0.30f * facet);
                        Gv *= (0.83f + 0.26f * facet);
                        Bv *= (0.87f + 0.21f * facet);
                        // 暗棱面加青蓝冷调 (冰晶折光暗面泛青)
                        Rv *= (1.0f - 0.18f * facetD);
                        Bv = std::min(1.0f, Bv + 0.10f * facetD);
                        float rim6 = 1.0f - ss01((fabsf(rPx - 0.37f * halfPx) - 1.5f) / aa);
                        Rv = std::min(1.0f, Rv + rim6 * 0.25f);
                        Gv = std::min(1.0f, Gv + rim6 * 0.30f);
                        Bv = std::min(1.0f, Bv + rim6 * 0.35f);
                        // 扇面交界棱线: ang*3过零处细亮线 (立体棱脊)
                        float edge6 = 1.0f - ss01(fabsf(sinf(ang * 3.0f)) / 0.35f);
                        Rv = std::min(1.0f, Rv + edge6 * 0.22f);
                        Gv = std::min(1.0f, Gv + edge6 * 0.26f);
                        Bv = std::min(1.0f, Bv + edge6 * 0.34f);
                    }
                    float ridgeA = 1.0f - ss01(fabsf(side) / 2.2f);
                    float ridgeAmt = (variant == 1) ? 0.34f : (variant == 3) ? 0.22f : 0.14f;
                    ridgeAmt *= armRidge > 0.5f ? 1.2f : 1.0f;
                    Rv = std::min(1.0f, Rv + ridgeA * ridgeAmt * 0.80f);
                    Gv = std::min(1.0f, Gv + ridgeA * ridgeAmt * 0.90f);
                    Bv = std::min(1.0f, Bv + ridgeA * ridgeAmt);
                    if (variant == 0) Rv = std::min(1.0f, Rv + 0.04f);          // 粉雪微暖白
                    if (variant == 2) {                                          // 霜花冷青调
                        Gv = std::min(1.0f, Gv + 0.02f); Bv = std::min(1.0f, Bv + 0.03f); }
                    if (variant == 3) {
                        // 幻晶雪: 紫青极光渐变+芯辉 (FS呼吸脉动再增强)
                        float aurora = 0.5f + 0.5f * sinf(ang * 3.0f + r * 5.0f);
                        float coreGlow = expf(-r * r * 3.4f);
                        Rv = lerp(Rv, lerp(0.72f, 0.42f, aurora), 0.55f);
                        Gv = lerp(Gv, lerp(0.95f, 0.30f, aurora), 0.55f);
                        Bv = lerp(Bv, lerp(1.00f, 0.85f, aurora), 0.55f);
                        Rv = std::min(1.0f, Rv + coreGlow * 0.45f);
                        Gv = std::min(1.0f, Gv + coreGlow * 0.38f);
                        Bv = std::min(1.0f, Bv + coreGlow * 0.10f);
                    }
                }
            } else if (variant == 5) {
                // ===== 辉光雹(v5): 玄幻冰雹 — 冷冰基底+内芯紫辉光 =====
                float coolN = clamp01(n1 * 0.5f + (1.0f - turb) * 0.25f);
                Rv = clamp01(0.66f + coolN * 0.12f);
                Gv = clamp01(0.78f + coolN * 0.14f);
                Bv = clamp01(0.96f + coolN * 0.04f);
                float coreGlow = expf(-r * r * 4.2f);
                Rv = std::min(1.0f, Rv + coreGlow * 0.50f);       // 紫芯: R/B抬升
                Gv = std::min(1.0f, Gv + coreGlow * 0.22f);
                Bv = std::min(1.0f, Bv + coreGlow * 0.30f);
                // 表层极光流带
                float band = 0.5f + 0.5f * sinf(u * 12.0f + vv * 7.0f + n1 * 3.0f);
                Rv = std::min(1.0f, Rv + powf(band, 3.0f) * 0.10f);
            } else {
                // ===== 陨石家族(hv6-9): #1699R7 四种陨石彻底分化 (风主#8039:
                // "4种陨石观感毫无区别! 发光模型/拖尾/下落速度/姿态/爆炸方式全部必须完全不同")
                // 贴图分工: 6陨铁=金属灰蓝+拇指坑+烧蚀橙缘(铁陨石regmaglypt)
                //           7熔岩核=黑褐岩壳+炽橙裂缝网(壳暗浆亮, 与6的金属灰完全不同)
                //           8幽蓝星尘=深蓝紫柔光球+星点+青环(无岩石感, 半透明辉光)
                //           9金焰焰星=过曝金白核+流动焰纹(彗头泪滴方向性)
                float eR, eG, eB;
                if (variant == 6)      { eR=1.00f; eG=0.45f; eB=0.14f; }
                else if (variant == 7) { eR=1.00f; eG=0.42f; eB=0.10f; }
                else if (variant == 8) { eR=0.40f; eG=0.80f; eB=1.00f; }
                else                   { eR=1.00f; eG=0.85f; eB=0.35f; }

                if (variant == 6) {
                    // --- 陨铁: 金属灰蓝基底+斜向反光带+Regmaglypt拇指坑+烧蚀橙缘 ---
                    // #1699R7v2: 基底加深 (旧0.16-0.55被特写强光照成白瓷, 失金属感)
                    float metal = n1 * 0.5f + turb * 0.5f;
                    Rv = lerp(0.07f, 0.24f, metal);            // 冷铁灰 (深)
                    Gv = lerp(0.10f, 0.29f, metal);
                    Bv = lerp(0.15f, 0.40f, metal);            // 蓝调铁色
                    // 斜向各向异性反光带 (金属光泽: 亮暗相间条纹)
                    float band6 = 0.5f + 0.5f * sinf((u + vv) * 14.0f + n2 * 2.5f);
                    float bandAmt = powf(band6, 4.0f) * 0.55f;
                    Rv = std::min(1.0f, Rv + bandAmt * 0.75f);
                    Gv = std::min(1.0f, Gv + bandAmt * 0.80f);
                    Bv = std::min(1.0f, Bv + bandAmt * 0.85f);
                    // 拇指坑 (regmaglypt: 浅椭圆凹坑, 坑内暗+坑缘亮脊)
                    // #1699R7v2: 阈值带0.10→0.17加宽, 坑占面更大 (vision: 特写下坑太细碎)
                    float pit = perlin2.noise(u * 7.5f + 41.0f, vv * 7.5f) * 0.5f + 0.5f;
                    float pitD = clamp01((pit - 0.42f) / 0.17f) * clamp01((0.66f - pit) / 0.07f);
                    float pitMask = clamp01((r - 0.10f) / 0.18f) * (1.0f - rimFireR(r));
                    Rv *= (1.0f - pitD * 0.62f * pitMask);
                    Gv *= (1.0f - pitD * 0.58f * pitMask);
                    Bv *= (1.0f - pitD * 0.50f * pitMask);
                    float pitRim = pitD * clamp01((pit - 0.36f) / 0.06f) * (1.0f - pitD) * pitMask;
                    Rv = std::min(1.0f, Rv + pitRim * 0.55f);
                    Gv = std::min(1.0f, Gv + pitRim * 0.55f);
                    Bv = std::min(1.0f, Bv + pitRim * 0.58f);
                    // 烧蚀融壳边缘: 迎风侧橙红融流 (铁陨石过烧蚀面)
                    float abl = rimFireR(r) * (0.4f + 0.6f * turb);
                    float veinM = clamp01(1.0f - fabsf(turb - 0.5f) * 7.0f);
                    abl = clamp01(abl + veinM * 0.45f * (0.3f + 0.7f * r));
                    Rv = lerp(Rv, 1.00f, abl * 0.85f);
                    Gv = lerp(Gv, 0.45f, abl * 0.80f);
                    Bv = lerp(Bv, 0.12f, abl * 0.75f);
                    flakeA = ballMaskR(r);
                } else if (variant == 7) {
                    // --- 熔岩核: 暗黑褐岩壳 + 炽橙裂缝网络 + 白热熔池 (壳暗浆亮) ---
                    float crust = clamp01(n1 * 0.55f + turb * 0.45f);
                    Rv = lerp(0.10f, 0.30f, crust);            // 暗黑褐壳 (与hv6金属灰蓝完全不同)
                    Gv = lerp(0.06f, 0.20f, crust);
                    Bv = lerp(0.04f, 0.14f, crust);
                    // 裂缝网: 低频大脉络(#1699R7v2: 高频噪声在特写下=细碎噪点无裂缝感,
                    // 改perlin3低频2.6周期+紧band→粗大熔岩裂缝脉络) + 中频支网
                    float veinLo = turbulence2D(perlin3, u * 2.6f + 17.0f, vv * 2.6f, 3);
                    float veinA = 1.0f - smoothstep(clamp01(fabsf(veinLo - 0.50f) * 7.5f));
                    float veinB = 1.0f - smoothstep(clamp01(fabsf(turb - 0.50f) * 9.0f));
                    float vein7 = clamp01(veinA * 0.90f + veinB * 0.40f);
                    // 裂缝宽度不均: 中心区更宽 (熔池)
                    vein7 *= clamp01(0.55f + 0.75f * expf(-r * r * 2.2f));
                    Rv = lerp(Rv, 1.00f, vein7);
                    Gv = lerp(Gv, 0.52f, vein7 * vein7);
                    Bv = lerp(Bv, 0.10f, vein7 * vein7 * vein7);
                    // 白热熔池: 中心偏置高亮
                    float pool7 = expf(-r * r * 5.5f) * clamp01(n1 * 0.8f + 0.3f);
                    Rv = lerp(Rv, 1.00f, pool7);
                    Gv = lerp(Gv, 0.90f, pool7 * pool7);
                    Bv = lerp(Bv, 0.55f, pool7 * pool7 * pool7);
                    // 边缘熔融光晕 (橙红)
                    float rim7 = rimFireR(r);
                    Rv = lerp(Rv, eR * 1.05f, rim7 * 0.60f);
                    Gv = lerp(Gv, eG * 0.55f, rim7 * 0.50f);
                    Bv = lerp(Bv, eB * 0.25f, rim7 * 0.45f);
                    flakeA = ballMaskR(r);
                } else if (variant == 8) {
                    // --- 幽蓝星尘: 深蓝紫柔光球 + 白星点 + 青色星环 (无岩石感) ---
                    float coreG = expf(-r * r * 3.0f);         // 内部幽蓝辉光
                    float halo8 = expf(-r * r * 1.1f);
                    Rv = lerp(0.05f, 0.30f, halo8);            // 深蓝紫基底
                    Gv = lerp(0.10f, 0.55f, coreG);
                    Bv = lerp(0.28f, 1.00f, coreG);
                    // 星点闪烁 (高频噪声阈值)
                    float spk8 = perlin.noise(u * 30.0f + 91.0f, vv * 30.0f) * 0.5f + 0.5f;
                    float star8 = powf(clamp01((spk8 - 0.74f) / 0.26f), 1.6f);
                    star8 *= clamp01(1.15f - r);
                    Rv = std::min(1.0f, Rv + star8 * 0.95f);
                    Gv = std::min(1.0f, Gv + star8 * 0.98f);
                    Bv = std::min(1.0f, Bv + star8);
                    // 青色星环 (r=0.55宽环, #1699R7v2: 0.030→0.050加宽+亮度增强 特写可辨)
                    float ring8 = 1.0f - ssR((fabsf(r - 0.55f) - 0.050f + 0.030f * sinf(ang * 2.0f + 1.1f)) / 0.06f);
                    Rv = std::min(1.0f, Rv + ring8 * 0.40f);
                    Gv = std::min(1.0f, Gv + ring8 * 0.90f);
                    Bv = std::min(1.0f, Bv + ring8 * 0.95f);
                    // 柔光渐隐 (比其他陨石边缘更透明 = 光球感)
                    float mask8 = 1.0f - smoothstep(clamp01((r - 0.62f) / 0.38f));
                    Rv *= mask8; Gv *= mask8; Bv *= mask8;
                    flakeA = mask8;
                } else {
                    // --- 金焰焰星: 过曝金白核 + 流动焰纹 (彗头方向性泪滴) ---
                    // 弹道方向性: 焰流向-V(贴图下侧=运动后方)拖长
                    float tail = clamp01((vv - 0.30f) / 0.70f); // 0=头区, 1=尾区
                    float coreG = expf(-r * r * (4.5f - 2.0f * tail) * (0.7f + 0.3f * dx * dx));
                    float head9 = expf(-(dx * dx + (dy + 0.10f) * (dy + 0.10f)) * 6.0f);
                    Rv = lerp(0.65f, 1.00f, coreG);
                    Gv = lerp(0.38f, 0.96f, coreG * coreG);
                    Bv = lerp(0.10f, 0.70f, coreG * coreG * coreG);
                    // 金焰流动条纹 (沿切向的焰舌, #1699R7v2: 频率5→3.2 加粗焰纹)
                    float flame9 = 0.5f + 0.5f * sinf(ang * 3.2f + r * 6.5f + n1 * 2.0f);
                    float flameAmt = powf(flame9, 2.2f) * clamp01(r - 0.08f) * (0.55f + 0.55f * tail);
                    Rv = std::min(1.0f, Rv + flameAmt * 0.65f);
                    Gv = std::min(1.0f, Gv + flameAmt * 0.36f);
                    // 白热头部 (迎风极亮)
                    Rv = lerp(Rv, 1.00f, head9 * 0.9f);
                    Gv = lerp(Gv, 1.00f, head9 * head9 * 0.85f);
                    Bv = lerp(Bv, 0.92f, head9 * head9 * head9 * 0.75f);
                    // 边缘金焰舔边
                    float rim9 = rimFireR(r);
                    Rv = lerp(Rv, eR, rim9 * 0.75f);
                    Gv = lerp(Gv, eG * 0.80f, rim9 * 0.60f);
                    Bv = lerp(Bv, eB * 0.35f, rim9 * 0.50f);
                    flakeA = ballMaskR(r);
                }
            }

            uint8_t* p4 = &t.data[(y * sz + x) * 4];
            p4[0] = (uint8_t)(clamp01(Rv) * 255.0f);
            p4[1] = (uint8_t)(clamp01(Gv) * 255.0f);
            p4[2] = (uint8_t)(clamp01(Bv) * 255.0f);
            p4[3] = (uint8_t)(clamp01(flakeA) * 255.0f); // #1699R1: flake六芒星形状alpha, 其余不透明
            (void)cx; (void)cy;
        }
    }
    return t;
}

// ============================================================================
// 鱼群皮肤贴图 #1699R9n69 完全重写(风主钦定) — 标准图真值配色+特征全画入贴图
// 布局: v∈[0,0.875]身体(0背缝→0.5侧腰→1腹缝, FS采样vUV.y×0.85)
//       v∈[0.875,0.945]鳍带A(尾/背/臀: 根背色→尖微亮) v∈[0.945,1]鳍带B(胸/腹)
// 特征: 鳃裂/嘴线/眼/斑纹全部程序化画入(#8233眼贴图/#8217 atlas预生成)
// 物种: 0白条 1锦鲤 2鲑 3大白鲨 4鳐 5宽吻海豚 6蓝鲸 7小鱼群 8沙丁 9海豚群
// ============================================================================
Texture generateFishSkinVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    // R9n100m4: 128→256 鱼皮肤高清(atlas扩容工程)。全函数uv归一化, 特征频率/眼块
    // (dpx/dpy/rPx均×sz)自动缩放; 唯一需适配=头端接缝修补列数(按sz/32缩放)。
    // 鱼可渲染700px+, 128px皮在特写下糊化=着色工程主瓶颈(实测定案)。
    const int sz = 256;
    Texture t = makeTex(sz, sz);
    PerlinNoise2D perlin(seed + variant * 37);
    PerlinNoise2D perlin2(seed + variant * 37 + 71);

    struct SkinSpec {
        float bR,bG,bB;         // 背色(标准图取色)
        float mR,mG,mB;         // 体侧色
        float vR,vG,vB;         // 腹色
        float split;            // 背腹分界v(0.5=侧腰, >0.55=背色过侧腰)
        float soft;             // 分界柔和(0陡峭1弥漫)
        float eyeU,eyeV,eyeR;   // 眼(贴图u/v, r=len比例)
        int   gillN;            // 鳃裂数
        float gillU0;           // 首道u
        int   mouth;            // 0无 1鲨弧口 2海豚微笑 3鲑中位
        float spotK;            // 斑纹强度
        float stripeK;          // 竖纹(沙丁)
        float koiK;             // 锦鲤红斑
    };
    static const SkinSpec kSpec[10] = {
        {0.30f,0.38f,0.45f, 0.55f,0.60f,0.64f, 0.92f,0.94f,0.96f, 0.52f,0.50f, 0.105f,0.44f,0.028f, 0,0.0f, 0, 0.05f,0.0f,0.0f},//0白条(R9n100m3眼×1.27)
        {0.93f,0.92f,0.90f, 0.95f,0.94f,0.92f, 0.97f,0.96f,0.94f, 0.40f,1.00f, 0.135f,0.42f,0.032f, 0,0.0f, 0, 0.0f,0.0f,1.0f},//1锦鲤 白底红斑(R9n100m3眼×1.23)
        {0.16f,0.26f,0.28f, 0.62f,0.66f,0.66f, 0.90f,0.92f,0.92f, 0.50f,0.60f, 0.095f,0.42f,0.034f, 0,0.0f, 3, 0.32f,0.0f,0.0f},//2鲑 青背+X斑(R9n100m3眼u0.085→0.095+r0.030→0.034特写可见)
        {0.16f,0.19f,0.22f, 0.34f,0.37f,0.40f, 0.90f,0.91f,0.91f, 0.50f,0.28f, 0.090f,0.40f,0.023f, 5,0.172f, 1, 0.06f,0.0f,0.0f},//3大白鲨(R10f对照shark1: 背加深0.19→0.16+腹白提亮0.88→0.90+split0.58→0.50腹白从侧腰开始+soft0.35→0.28对比强化=真鲨背腹强反差)
        {0.34f,0.28f,0.21f, 0.44f,0.38f,0.30f, 0.88f,0.88f,0.86f, 0.50f,0.30f, 0.100f,0.06f,0.019f, 0,0.0f, 0, 0.34f,0.0f,0.0f},//4鳐(眼×1.27; 蓝斑两级环保留)
        {0.24f,0.27f,0.30f, 0.38f,0.41f,0.44f, 0.85f,0.87f,0.89f, 0.52f,0.55f, 0.160f,0.36f,0.020f, 0,0.0f, 2, 0.26f,0.0f,0.0f},//5宽吻海豚(R9n100m3n: 背0.30→0.24+腹0.78→0.85+soft0.80→0.55=计数阴影对比强化[侧视平板感根因=背腹对比被光照冲淡, 非几何非俯仰; camPitchAng公式实证va0.5=0°纯侧视])
        {0.15f,0.20f,0.27f, 0.30f,0.35f,0.42f, 0.74f,0.77f,0.80f, 0.58f,0.90f, 0.100f,0.42f,0.013f, 0,0.0f, 3, 0.80f,0.0f,0.0f},//6蓝鲸(R9n100m26: 体色加深钢蓝bR/bG/bB 0.22/0.28/0.36→0.15/0.20/0.27+体侧同步[渲染被光提亮偏银塑感, 真蓝鲸=深钢蓝底浅斑], 斑驳浅斑对比随底色加深自然增强)
        {0.32f,0.40f,0.47f, 0.58f,0.63f,0.67f, 0.93f,0.95f,0.96f, 0.52f,0.50f, 0.105f,0.44f,0.025f, 0,0.0f, 0, 0.05f,0.0f,0.0f},//7小鱼群
        {0.28f,0.36f,0.42f, 0.60f,0.65f,0.68f, 0.93f,0.94f,0.95f, 0.52f,0.50f, 0.100f,0.44f,0.025f, 0,0.0f, 0, 0.04f,0.55f,0.0f},//8沙丁 竖纹
        {0.30f,0.33f,0.35f, 0.44f,0.46f,0.48f, 0.78f,0.80f,0.82f, 0.60f,0.80f, 0.160f,0.36f,0.020f, 0,0.0f, 2, 0.10f,0.0f,0.0f},//9海豚群(R9n100m3眼同海豚)
    };
    const SkinSpec& sp = kSpec[variant];
    auto xclamp = [](float x) { return x < 0.f ? 0.f : (x > 1.f ? 1.f : x); };
    auto sstep = [](float a, float b, float x) {
        float t = (x - a) / (b - a + 1e-6f);
        t = t < 0.f ? 0.f : (t > 1.f ? 1.f : t);
        return t * t * (3.f - 2.f * t);
    };

    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            float u = (float)x / (float)(sz - 1);
            float w = (float)y / (float)(sz - 1);
            float n1 = perlin.noise(u * 6.0f, w * 4.0f) * 0.5f + 0.5f;
            float n2 = perlin2.noise(u * 14.0f, w * 9.0f) * 0.5f + 0.5f;
            float R,G,B;
            if (w < 0.875f) {
                // ── 身体: 三段色 back→mid→belly (v 0背→0.875腹, 波状分界) ──
                float vb = w / 0.875f;
                float split = sp.split + 0.030f * sinf(u * 7.0f + n1 * 2.5f) + 0.012f * sinf(u * 2.3f + 1.0f);
                float s1 = sstep(split - sp.soft * 0.30f, split + sp.soft * 0.30f, vb);
                float s2 = sstep(split + 0.18f, 1.0f - sp.soft * 0.15f, vb);
                R = (sp.bR + (sp.mR - sp.bR) * s1) * (1.0f - s2) + sp.vR * s2;
                G = (sp.bG + (sp.mG - sp.bG) * s1) * (1.0f - s2) + sp.vG * s2;
                B = (sp.bB + (sp.mB - sp.bB) * s1) * (1.0f - s2) + sp.vB * s2;
                // 锦鲤大块红斑(Kohaku): R9n102c 3块大绯盘(径0.18-0.26, 下探侧腰0.62
                // [旧2块0.15-0.22全在上侧2/3=斜俯视只见背线淡红根因, 真Kohaku侧腰大面积绯])
                if (sp.koiK > 0.5f) {
                    float best = 0.0f;
                    for (int k2 = 0; k2 < 3; k2++) {
                        uint32_t hu = (uint32_t)(k2 * 2654435761u + variant * 97u + seed);
                        hu ^= hu >> 15; hu *= 2246822519u; hu ^= hu >> 13;
                        // R9n99f: 斑心pcu0.18→0.32起+半径0.22-0.32→0.15-0.22
                        // (旧斑可落头部u<0.2=巨大红斑盖头遮眼实锤14:22锦鲤图)
                        float pcu = 0.32f + 0.50f * (float)((hu >> 8) & 0xFFu) / 255.0f;   // 前中背部3斑
                        // R9n102c: pcv0.10-0.52→0.12-0.62 斑块下探过侧腰(斜俯视侧腹可见)
                        float pcv = 0.12f + 0.50f * (float)((hu >> 16) & 0xFFu) / 255.0f;
                        float pr = 0.22f + 0.08f * (float)((hu >> 24) & 0xFFu) / 255.0f;
                        float wobU = (n1 - 0.5f) * 0.10f + (n2 - 0.5f) * 0.06f;
                        float wobV = (n2 - 0.5f) * 0.10f;
                        float dx = (u - pcu + wobU), dy = (vb - pcv + wobV) * 0.55f;   // R9n99f2: 1.30→0.55=有机圆绯盘(旧3:1横拖影)
                        float d2 = sqrtf(dx * dx + dy * dy) / pr;
                        // R9n102c: 实心核重映射 — 50%半径内全红+外侧线性衰减
                        // [旧1-d2全程渐变=水彩晕染, 真Kohaku=清晰缘大块绯]
                        float d2c = (d2 > 0.5f) ? (d2 - 0.5f) * 2.0f : 0.0f;
                        float b2 = xclamp(1.0f - d2c);
                        if (b2 > best) best = b2;
                    }
                    float blob = powf(best, 1.3f);   // R9n102c: 缘锐化配合实心核
                    // R9n102c: 橙红Hi 0.85/0.20/0.08×0.72暗化补偿FS光照冲淡[光照后=
                    // 中等橙红, 旧0.80/0.05/0.04光照后=粉晕]
                    R = R * (1.0f - blob) + 0.61f * blob;
                    G = G * (1.0f - blob) + 0.14f * blob;
                    B = B * (1.0f - blob) + 0.06f * blob;
                }
                // 鲑X形黑斑(R9n100m3: 小而离散真鲑斑点 — 旧26×18大斑块+78%暗化
                // =紫霉斑淤块根因[俯/侧视审计实锤]; 新40×30高频+窄阈0.70±0.10+暗化0.55
                // =盐粒级清晰斑点) + 侧线粉光带
                if (sp.spotK > 0.02f && variant == 2) {
                    // R10i: 阈0.70→0.63+暗化0.55→0.68+频率40×30→34×26(斑点更大更密更明显,
                    // 特写渲染中旧参数斑点≈1px不可辨, 真鲑背部X斑清晰可数)
                    float spN = perlin.noise(u * 34.0f + 31.0f, vb * 26.0f + 7.0f) * 0.5f + 0.5f;
                    float spotty = powf(xclamp((spN - 0.63f) / 0.12f), 1.2f) * xclamp(1.35f - vb * 1.1f);
                    R *= (1.0f - spotty * 0.68f); G *= (1.0f - spotty * 0.68f); B *= (1.0f - spotty * 0.60f);
                    float rose = xclamp(1.0f - fabsf(vb - 0.52f) * 5.5f) * xclamp(sinf(u * 3.14159f)) * 0.25f;
                    R = R * (1.0f - rose) + 0.86f * rose;
                    B = B * (1.0f - rose) + 0.68f * rose;
                }
                // 蓝鲸斑驳(低频大块浅灰, whale2.jpg) — R9n81: 强度挂spotK(滑控)
                // R9n100m3c: 阈0.52/宽0.16+强度×0.65(旧0.48/1.5整背洗白=浅色飞艇观感根因;
                // 真蓝鲸斑驳=蓝灰底上30-50%覆盖浅斑, 斑内提亮非整体冲淡)
                if (variant == 6 && sp.spotK > 0.02f) {
                    // R9n100m25: 频率9.5/7.0→5.5/4.0+pow1.3→1.0+宽0.20→0.24
                    // (脉纹状大理石纹→大块软斑=真蓝鲸斑驳形态终值; 9.5高频+锐阈=脉纹根因)
                    float pn = perlin2.noise(u * 5.5f + 11.0f, vb * 4.0f + 5.0f) * 0.5f + 0.5f;
                    float blob = xclamp((pn - 0.48f) / 0.24f) * xclamp(1.45f - vb * 1.1f);
                    float bk = blob * sp.spotK * 0.80f;
                    R = R * (1.0f - bk) + 0.58f * bk;
                    G = G * (1.0f - bk) + 0.62f * bk;
                    B = B * (1.0f - bk) + 0.66f * bk;
                }
                // 海豚/海豚群背部细碎斑驳(真宽吻海豚皮肤斑点, 塑料感根治 R9n69l)
                // R9n81: 强度挂spotK(0.04→0.16=斑驳可见化, 旧硬编码0.30过淡)
                if ((variant == 5 || variant == 9) && sp.spotK > 0.02f) {
                    float spN = perlin2.noise(u * 40.0f + 3.0f, vb * 26.0f + 11.0f) * 0.5f + 0.5f;
                    float spotty = powf(xclamp((spN - 0.60f) / 0.30f), 1.2f) * xclamp(1.05f - vb * 0.62f);
                    float dk = spotty * (0.30f + sp.spotK * 1.2f);
                    R *= (1.0f - dk); G *= (1.0f - dk); B *= (1.0f - dk * 0.85f);
                }
                // 鳐虹彩蓝斑(R9n81: 蓝斑魟特征, 两级斑环+亮蓝斑芯, 旧灰白珠光过淡)
                if (variant == 4 && sp.spotK > 0.02f) {
                    float spN = perlin.noise(u * 22.0f + 31.0f, vb * 18.0f + 7.0f) * 0.5f + 0.5f;
                    float spotty = powf(xclamp((spN - 0.60f) / 0.28f), 1.3f) * xclamp(1.25f - vb);
                    float core = powf(spotty, 2.2f);
                    R = R * (1.0f - spotty * 0.45f) + 0.20f * spotty * 0.45f;
                    G = G * (1.0f - spotty * 0.45f) + 0.55f * spotty * 0.45f;
                    B = B * (1.0f - spotty * 0.45f) + 0.85f * spotty * 0.45f;
                    R = R * (1.0f - core * 0.5f) + 0.30f * core * 0.5f;
                    G = G * (1.0f - core * 0.5f) + 0.85f * core * 0.5f;
                    B = B * (1.0f - core * 0.5f) + 1.00f * core * 0.5f;
                }
                // 沙丁竖纹
                if (sp.stripeK > 0.02f) {
                    float sv = sinf(u * 22.0f + n1 * 1.6f);
                    float sband = xclamp(sv * 2.6f) * xclamp(sinf(vb * 3.14159f));
                    R *= (1.0f - 0.28f * sband * sp.stripeK);
                    G *= (1.0f - 0.28f * sband * sp.stripeK);
                    B *= (1.0f - 0.22f * sband * sp.stripeK);
                }
                // 鲨盾鳞沙纸微噪
                if (variant == 3) {
                    float dn = perlin2.noise(u * 38.0f + 3.0f, vb * 32.0f + 9.0f) * 0.5f + 0.5f;
                    float dent = xclamp((dn - 0.60f) / 0.30f) * (1.0f - s2 * 0.5f);
                    R = (R + dent * 0.06f > 1.0f) ? 1.0f : R + dent * 0.06f;
                    G = (G + dent * 0.07f > 1.0f) ? 1.0f : G + dent * 0.07f;
                    B = (B + dent * 0.08f > 1.0f) ? 1.0f : B + dent * 0.08f;
                }
                // R9n100m3h: 蓝鲸背部压暗梯度(vb<0.35背条×0.88渐变) — 平背顶光
                // 高光过曝补偿(侧视"白鲸"观感根因, 背腹对比=真蓝鲸深蓝灰剪影)
                if (variant == 6) {
                    float dk6 = xclamp(1.0f - vb * 2.8f) * 0.12f;
                    R *= (1.0f - dk6); G *= (1.0f - dk6); B *= (1.0f - dk6);
                }
                // R9n100m27: 鲸体表细纹质感(塑料洁感根治) — 高频细纹微明暗
                // + 2道浅色擦伤斑(真蓝鲸体表密布细纹与寄生擦伤)
                if (variant == 6) {
                    // R9n100m28: 皮纹密度提升(细纹0.96-1.04→0.93-1.07+高频双倍频)
                    float fine = perlin.noise(u * 90.0f + 3.0f, vb * 70.0f + 2.0f) * 0.5f + 0.5f;
                    float fine2 = perlin.noise(u * 170.0f + 9.0f, vb * 130.0f + 7.0f) * 0.5f + 0.5f;
                    float grain = 0.93f + 0.14f * (0.6f * fine + 0.4f * fine2);
                    // 擦伤斑2道→4道(域宽0.14→0.12×2组不同seed)
                    float scrape = perlin2.noise(u * 14.0f + 77.0f, vb * 5.0f + 31.0f) * 0.5f + 0.5f;
                    float sc = powf(xclamp((scrape - 0.62f) / 0.12f), 1.4f) * 0.35f;
                    float scrape2 = perlin2.noise(u * 20.0f + 201.0f, vb * 7.0f + 91.0f) * 0.5f + 0.5f;
                    float sc2 = powf(xclamp((scrape2 - 0.64f) / 0.12f), 1.4f) * 0.30f;
                    float s = sc + sc2 * (1.0f - sc);
                    R = R * grain * (1.0f - s) + 0.52f * s;
                    G = G * grain * (1.0f - s) + 0.55f * s;
                    B = B * grain * (1.0f - s) + 0.58f * s;
                }
                // ── 鳃裂(鲨5道白弧 / 其他单弧鳃盖暗线) ──
                if (sp.gillN > 0 && vb > 0.16f && vb < 0.46f) {
                    float gillM = 0.0f;
                    for (int gk = 0; gk < sp.gillN; gk++) {
                        float gu = sp.gillU0 + 0.016f * (float)gk;
                        float gd = fabsf(u - gu) / (0.005f + 0.0007f * (float)gk);
                        gillM = (gillM > (1.0f - sstep(0.0f, 1.0f, gd))) ? gillM : (1.0f - sstep(0.0f, 1.0f, gd));
                    }
                    float arcV = sstep(0.18f, 0.24f, vb) * (1.0f - sstep(0.40f, 0.46f, vb));
                    R = R * (1.0f - gillM * arcV * 0.35f) + 0.62f * gillM * arcV * 0.35f;
                    G = G * (1.0f - gillM * arcV * 0.35f) + 0.65f * gillM * arcV * 0.35f;
                    B = B * (1.0f - gillM * arcV * 0.35f) + 0.68f * gillM * arcV * 0.35f;
                } else if (sp.gillN == 0 && variant != 1 && variant != 4 && variant != 5 && variant != 9 && variant != 6) {   // R9n69o: 海豚无鳃盖线(头部光滑); R9n100m8b: 鲸同免(真蓝鲸无鳃盖线, 旧=u0.125竖黑条"舱门"伪影)
                    float gArc = fabsf(u - 0.125f - 0.012f * (vb - 0.5f));
                    float gillM = (1.0f - sstep(0.005f, 0.014f, gArc)) * sstep(0.24f, 0.34f, vb) * (1.0f - sstep(0.60f, 0.70f, vb));
                    R *= (1.0f - gillM * 0.40f); G *= (1.0f - gillM * 0.40f); B *= (1.0f - gillM * 0.40f);
                }
                // ── 嘴线(鲨下前弧口 / 海豚微笑 / 鲑中位) — R9n69l: 全部移到下颌vb0.54+
                //    (旧vb0.42-0.44在体侧中位=渲染实锤"头侧竖弧缝"假鳃盖;
                //     且起点u≥0.03避开吻极点UV径向拉伸区=V形剪刀嘴黑带根治) ──
                if (sp.mouth == 1) {
                    float mU = sstep(0.030f, 0.050f, u) * (1.0f - sstep(0.14f, 0.18f, u));
                    float mArc = 0.56f + 0.04f * sinf(u * 55.0f);
                    float m = mU * (1.0f - sstep(0.006f, 0.014f, fabsf(vb - mArc)));
                    R *= (1.0f - m * 0.50f); G *= (1.0f - m * 0.50f); B *= (1.0f - m * 0.50f);
                } else if (sp.mouth == 2) {
                    float mU = sstep(0.065f, 0.085f, u) * (1.0f - sstep(0.155f, 0.185f, u));   // R9n84: 起点0.050→0.065(头端极点UV拉伸把嘴线拉到俯视头端背面=嘴缺口观感)
                    float mArc = 0.575f - 0.07f * sinf((u - 0.05f) * 21.0f);
                    float m = mU * (1.0f - sstep(0.005f, 0.012f, fabsf(vb - mArc)));
                    R *= (1.0f - m * 0.62f); G *= (1.0f - m * 0.62f); B *= (1.0f - m * 0.62f);   // R9n69x: 0.45→0.62 嘴线加深(光照冲淡补偿)
                    // R9n69u: 额隆-吻分界弧线(宽吻海豚吻缝视觉暗示, FC单调插值无法表达的折角用贴图补)
                    // R9n81: 0.30→0.12淡化(俯视头顶"暗环"观感根因=弧线在头端背面径向映射绕头一圈)
                    // R9n99i: 0.12→0.20侧视额隆折角可见化(折角只能靠贴图)
                    // R9n100m3: 0.20→0.10(俯视头端绕头一圈"同心环"伪影根因减淡)
                    if (variant == 5 || variant == 9) {
                        float fU = sstep(0.040f, 0.062f, u) * (1.0f - sstep(0.105f, 0.130f, u));
                        float fArc = 0.325f - 0.035f * sinf((u - 0.04f) * 30.0f);
                        float fM = fU * (1.0f - sstep(0.006f, 0.016f, fabsf(vb - fArc)));
                        R *= (1.0f - fM * 0.10f); G *= (1.0f - fM * 0.10f); B *= (1.0f - fM * 0.08f);
                    }
                } else if (sp.mouth == 3) {
                    float mu1 = (variant == 6) ? 0.16f : 0.10f;   // R9n100m14: 蓝鲸嘴线0.13→0.16(真蓝鲸口裂≈20-25%体长)
                    float mU = sstep(0.030f, 0.050f, u) * (1.0f - sstep(mu1 - 0.02f, mu1, u));
                    // R9n100m3: 嘴线弧线下潜(0.58+0.10u 下颌低位) + 深度0.18(吻部短划再淡)
                    float mArc = (variant == 6) ? (0.58f + 0.10f * u) : (0.54f - 0.06f * u);
                    float mDk = (variant == 6) ? 0.45f : 0.18f;   // R9n100m31: 鲸嘴线0.38→0.45终值
                    float m = mU * (1.0f - sstep(0.005f, 0.020f, fabsf(vb - mArc)));   // m24: 线宽0.007-0.016→0.005-0.020(灯光冲淡补偿)
                    R *= (1.0f - m * mDk); G *= (1.0f - m * mDk); B *= (1.0f - m * mDk);
                    // R9n100m3: 蓝鲸喉腹褶(真蓝鲸签名特征, 侧视"船壳平板"根治) —
                    // 纵向褶皱=固定vb横带(u向长条), vb 0.56-0.92约9道, u 0.03-0.30头部下方
                    if (variant == 6) {
                        // R9n100m14b: 褶带vb0.54-0.96→0.62-0.94(下移避开嘴线0.58-0.60,
                        // 旧重叠=头部大黑三角合并伪影)+u带0.03-0.30→0.04-0.24收窄
                        float pl = sstep(0.04f, 0.07f, u) * (1.0f - sstep(0.20f, 0.26f, u))
                                 * sstep(0.62f, 0.68f, vb) * (1.0f - sstep(0.88f, 0.94f, vb));
                        float pleat = 0.5f + 0.5f * sinf(vb * 130.0f);   // R9n100m8b: 62→130(4粗条→8细沟=真鲸喉褶密度)
                        float pk2 = pl * pleat * 0.26f;
                        R *= (1.0f - pk2); G *= (1.0f - pk2); B *= (1.0f - pk2);
                    }
                }
                // ── 眼(贴图程序化#8233: 黑盘+细暗环, 左右体侧对称自动) ──
                // R11修正: 旧eyeR 0.019-0.034=len的3%直径≈渲染6-17px, 光照+256皮纹
                // 采样下不可辨(#8292复验无眼实锤); 真鱼眼径≈头高25-35%≈len 4-6%。
                // R11: eyeR统一×1.6 + 纯黑核心0.92→0.97 + 高光点(真实感)。
                // R11b: 深色头鱼种(鲨/海豚/鲸/鳐)加浅色眼环衬底 — 黑瞳在深色头上
                // 不可辨, 真鲨/鲸眼周有浅色睑环; ringLite系数按背色亮度自适应。
                {
                    float dpx = (u - sp.eyeU) * (float)sz;
                    float dpy = (vb - sp.eyeV) * (float)sz * 0.5f;   // v轴世界比例≈u的1/2(截面周长)
                    float rPx = sp.eyeR * 1.6f * (float)sz;
                    float ddE = sqrtf(dpx * dpx + dpy * dpy) / (rPx > 0.8f ? rPx : 0.8f);
                    if (ddE < 2.0f) {
                        // 深色头自适应眼环: 背色亮度<0.35的物种环强度0.5, 否则0.15
                        float backLum = sp.bR * 0.3f + sp.bG * 0.5f + sp.bB * 0.2f;
                        float haloK = (backLum < 0.35f) ? 0.50f : 0.15f;
                        float haloM = (1.0f - sstep(1.05f, 1.45f, ddE)) * sstep(0.75f, 1.00f, ddE);
                        R = R * (1.0f - haloM * haloK) + 0.62f * haloM * haloK;
                        G = G * (1.0f - haloM * haloK) + 0.64f * haloM * haloK;
                        B = B * (1.0f - haloM * haloK) + 0.66f * haloM * haloK;
                        float eyeM = 1.0f - sstep(0.60f, 1.05f, ddE);
                        float ringM = sstep(1.0f, 1.15f, ddE) * (1.0f - sstep(1.45f, 1.85f, ddE));
                        // 高光点: 左上偏移小白斑(眼珠反光, 真实感关键)
                        float hdx = dpx - rPx * 0.30f, hdy = dpy - rPx * 0.30f;
                        float hlM = 1.0f - sstep(0.05f, 0.22f, sqrtf(hdx * hdx + hdy * hdy) / rPx);
                        R = R * (1.0f - eyeM * 0.97f) + 0.03f * eyeM * 0.97f;
                        G = G * (1.0f - eyeM * 0.97f) + 0.03f * eyeM * 0.97f;
                        B = B * (1.0f - eyeM * 0.97f) + 0.04f * eyeM * 0.97f;
                        R *= (1.0f - ringM * 0.30f); G *= (1.0f - ringM * 0.30f); B *= (1.0f - ringM * 0.30f);
                        R = R * (1.0f - hlM) + 0.90f * hlM;
                        G = G * (1.0f - hlM) + 0.90f * hlM;
                        B = B * (1.0f - hlM) + 0.92f * hlM;
                    }
                }
                // 尾柄微暗
                float tailDark = xclamp((u - 0.84f) / 0.16f) * 0.12f;
                R *= (1.0f - tailDark); G *= (1.0f - tailDark); B *= (1.0f - tailDark);
            } else if (w < 0.945f) {
                // ── 鳍带A: 尾/背/臀鳍 (根=背色→尖=背色微亮+鳍条辐纹; 锦鲤白底淡红晕) ──
                float fa = (w - 0.875f) / 0.070f;
                float rays = 0.5f + 0.5f * sinf(u * 30.0f);
                float lum = 0.92f + 0.16f * fa - 0.06f * rays;
                R = sp.bR * lum * 1.05f; G = sp.bG * lum * 1.05f; B = sp.bB * lum * 1.08f;
                if (variant == 1) {
                    R = 0.94f; G = 0.93f; B = 0.91f;                        // 锦鲤鳍白底
                    float koiR = sstep(0.55f, 0.95f, fa) * 0.30f;           // 鳍尖淡红晕
                    R = R * (1.0f - koiR) + 0.87f * koiR;
                    G = G * (1.0f - koiR) + 0.30f * koiR;
                    B = B * (1.0f - koiR) + 0.26f * koiR;
                }
            } else {
                // ── 鳍带B: 胸/腹鳍 (根=体侧色→尖=浅色; 鲨胸鳍背面深灰shark1) ──
                float fb = (w - 0.945f) / 0.055f;
                float rays = 0.5f + 0.5f * sinf(u * 26.0f);
                float lum = 0.95f + 0.14f * fb - 0.05f * rays;
                R = sp.mR * lum; G = sp.mG * lum; B = sp.mB * lum;
                if (variant == 3) { R *= 0.85f; G *= 0.87f; B *= 0.88f; } // 鲨胸鳍(R9n100m3l: ×0.62→0.85深暗小旗观感根治, 贴近体侧色)
                if (variant == 6) { R = sp.mR * lum * 1.00f; G = sp.mG * lum * 1.00f; B = sp.mB * lum * 1.02f; } // R9n100m30b: 鲸鳍带B=体侧色mR(0.30/0.35/0.42亮2倍于背色; bR×1.15在m26深底色下仍=0.17深色贴片)
                if (variant == 1) { R = 0.93f; G = 0.92f; B = 0.90f; }    // 锦鲤鳍白底
            }
            uint8_t* p4 = &t.data[(y * sz + x) * 4];
            p4[0] = (uint8_t)(xclamp(R) * 255.0f);
            p4[1] = (uint8_t)(xclamp(G) * 255.0f);
            p4[2] = (uint8_t)(xclamp(B) * 255.0f);
            p4[3] = 255;
        }
    }
    // 头端接缝修补(前seamW列复制seamW+1列) — R9n100m4: 4列→sz/32列(128→4/256→8, 等比)
    const int seamW = sz / 32;
    for (int y2 = 0; y2 < sz; y2++)
        for (int x2 = 0; x2 < seamW; x2++) {
            uint8_t* dst = &t.data[(y2 * sz + x2) * 4];
            const uint8_t* src = &t.data[(y2 * sz + (seamW + 1)) * 4];
            dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2];
        }
    return t;
}


// ============================================================================
// 鱼眼贴图 (#R9n61z 风主钦定) — 64² RGBA, 方平面片+alpha-test圆形眼睛:
// 外圈alpha=0 (alpha-test丢弃) / 琥珀虹膜带放射纹理 / 纯黑瞳孔 / 左上高光点
// ============================================================================
Texture generateFishEye(uint32_t seed) {
    (void)seed;
    const int sz = 64;
    Texture t = makeTex(sz, sz);
    float cx = (sz - 1) * 0.5f, cy = (sz - 1) * 0.5f;
    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            float dx = x - cx, dy = y - cy;
            float d = std::sqrt(dx * dx + dy * dy);
            float R = sz * 0.44f;                    // 眼球外径 (44%半幅)
            float a = clamp01((R - d) / 1.5f);       // 外圈抗锯齿alpha
            float Rr = R * 0.94f;                    // 虹膜外缘
            float Rp = R * 0.46f;                    // 瞳孔半径
            float ir = clamp01((Rr - d) / (Rr - Rp + 0.001f));   // 虹膜径向0外1内
            float ang = std::atan2(dy, dx);
            float ray = 0.5f + 0.5f * std::sinf(ang * 18.0f + d * 0.6f);  // 放射纹
            float rr = lerp(0.82f, 0.42f, ir) * (0.86f + 0.14f * ray);
            float gg = lerp(0.56f, 0.24f, ir) * (0.86f + 0.14f * ray);
            float bb = lerp(0.22f, 0.09f, ir);
            float pd = clamp01((Rp - d) / 1.5f);     // 瞳孔纯黑
            rr = lerp(rr, 0.02f, pd); gg = lerp(gg, 0.02f, pd); bb = lerp(bb, 0.03f, pd);
            float hx = x - (cx - R * 0.30f), hy = y - (cy - R * 0.30f);
            float hl = clamp01((R * 0.15f - std::sqrt(hx * hx + hy * hy)) / 1.5f);  // 高光点
            rr = lerp(rr, 0.98f, hl); gg = lerp(gg, 0.98f, hl); bb = lerp(bb, 0.98f, hl);
            uint8_t* p = &t.data[(y * sz + x) * 4];
            p[0] = (uint8_t)(clamp01(rr) * 255.0f);
            p[1] = (uint8_t)(clamp01(gg) * 255.0f);
            p[2] = (uint8_t)(clamp01(bb) * 255.0f);
            p[3] = (uint8_t)(clamp01(a) * 255.0f);
        }
    }
    return t;
}

} // namespace ptex
