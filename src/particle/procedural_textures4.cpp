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

static inline float smoothstep01(float t) {
    t = clamp01(t);
    return t * t * (3.0f - 2.0f * t);
}

// #2432 蒲公英家族纹理生成器前向声明
static Texture generateDandelionLegacyVariant(int variant, uint32_t seed);
static Texture generateFeatherTextureLocal(int kind, uint32_t seed);
static Texture generateBalloonTextureLocal(int kind, uint32_t seed);
// generateBubbleTexture 声明见 procedural_textures.h (跨TU, 非static)

// ============================================================================
// 流光贴图变体 — 10种不同形态
// ============================================================================
Texture generateSparkVariant(int variant, uint32_t seed) {
    const int sz = 128; // 128×128
    const float s = sz / 64.0f; // 相对旧 64px 基准缩放
    Texture t = makeTex(sz, sz);
    float cx = sz * 0.5f, cy = sz * 0.5f;
    PerlinNoise2D perlin(seed + variant * 13);

    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            float dx = x - cx, dy = y - cy;
            float r = sqrtf(dx*dx + dy*dy);
            // 流光默认橙红 (hue18 s0.95 l0.62); 光影(0)淡黄/电弧(7)/萤火虫(5)各自覆盖
            // (255,78,18) 深饱和橙红 — additive白热渗透下G过高显黄, 贴近真实炭火
            float alpha = 0, R = 255, G = 78, B = 18;

            switch (variant) {
                case 0: { // 光影: 球形点光 (淡黄光晕+暖白核, 半径衰减=光照落点)
                    float coreA = clamp01(1.0f - r / (5.0f * s));
                    float haloA = powf(clamp01(1.0f - r / (30.0f * s)), 1.3f);
                    alpha = std::max(coreA, haloA * 0.92f);
                    if (coreA > 0.01f) { R = 255; G = 251; B = 233; }   // 暖白核
                    else               { R = 255; G = 240; B = 180; }   // 淡黄光晕(默认色hue48)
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
                case 5: { // 萤火虫 (billboard光斑, 橙黄)
                    // 完整复刻 HEAD generateFireflyVariant style6(橙黄):
                    // 正圆光斑 = 热核+主晕+外柔晕 (高斯), 边缘edgeKill归零
                    // 颜色: 255,185,48 橙黄 (萤火虫默认橙黄)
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
                case 8: { // 流星 — 真实流星形态: 白热球状头部 + 锥形烧蚀尾迹
                    // 方向约定: atlas无翻转, sprite顶(v=1)=生成图底部(dy>0) →
                    // 头部画在 dy≈+20s (sprite v≈0.81=运动方向前端区);
                    // 物理CS roll=atan(-vel.x,vel.y)使sprite顶指向速度方向 → 头前尾后严格对齐;
                    // VS按速度向尾侧(-off.y)拉伸 — 头部不再贴quad顶边(v旧值0.94距顶仅8px
                    // <光晕σ11px → 边缘强度0.77被quad硬切=方头, 风主#2222);
                    // 头心dy=+20s(距sprite底边24px), 核σ10px+晕σ16px → 边缘强度≈0.24
                    float hx = dx;
                    float hy = dy - 20.0f * s;          // 头部中心 (0, +20s → v≈0.81)
                    float rHead2 = hx * hx + hy * hy;
                    float rHead = sqrtf(rHead2);
                    // 头部: 实心白热核 + 白热高斯 + 暖色光晕
                    // (#2240三轮: 旧核σ2.2s屏显仅≈2px且尾半宽6.4px>头 → 剪影=纯尖条;
                    //  头放大σ5s+实心核, 边缘强度≈0.2 防quad顶边切断线)
                    float core = expf(-rHead2 / (2.0f * (5.0f * s) * (5.0f * s))) * 1.5f;
                    core = std::max(core, clamp01(1.0f - rHead / (2.2f * s)) * 0.95f);
                    float halo = expf(-rHead2 / (2.0f * (8.0f * s) * (8.0f * s))) * 0.40f;
                    // 尾迹: 从头部向 -dy (sprite下=尾侧) 延伸, 锥形收窄+平方亮度衰减
                    // (#2240三轮: 尾半宽必须窄于头亮核且只在头心之后生长 → 头=剪影最宽处)
                    float tLen = 60.0f * s;
                    float tT = clamp01((20.0f * s - dy) / tLen); // 0=头部, 1=尾尖
                    float tw = (2.6f * s) * (1.0f - 0.9f * tT); // 尾宽随距离收窄
                    float lat = fabsf(dx) / std::max(tw, 0.01f);
                    float tProfile = (1.0f - tT); tProfile *= tProfile;
                    float trail = clamp01(1.0f - lat) * tProfile * 0.6f;
                    // 轻微烧蚀噪声 (尾迹锯齿感)
                    float nn = perlin.noise(x * 0.05f, y * 0.04f) * 0.5f + 0.5f;
                    trail *= 0.8f + 0.2f * nn;
                    trail *= clamp01((20.0f * s - dy) / (2.0f * s)); // 尾只在头后生长
                    float aF = clamp01(core + halo + trail);
                    if (aF > 0.004f) {
                        // 色温: 头白热 → 尾橙红 (烧蚀温度梯度)
                        float heat = clamp01(core / (core + halo * 0.6f + trail + 1e-4f));
                        R = 255;
                        G = (int)(104.0f + 151.0f * heat);
                        B = (int)(16.0f + 239.0f * heat * heat);
                        alpha = aF;
                    }
                    break;
                }
                case 9: { // 光斑 (萤火虫光晕算法+橙红, 行为同光影)
                    // 萤火虫billboard光晕复刻, 颜色改饱和橙红 (255,95,28)
                    const float fR = 255.0f, fG = 95.0f, fB = 28.0f;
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
// generateEmberTexture — 炽热余烬 (陨石拖尾/落地爆炸溅射专用 slot165)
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
                    G = 18.0f  + 86.0f * mid + 120.0f * hot;   // 18 → 104 → 235
                    B = 18.0f  + 18.0f * mid + 130.0f * hot;   // 18 → 36 → 170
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
    // 雨滴=细长泪滴: 128×128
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
    // #2432 蒲公英家族9变体分派: 0-2蒲公英=原绘制逻辑延用(映射原配置1半球/2盘形/
    // 3扇形, 全带种子), 3-5羽毛笔刷截面, 6-8气球灰度高光(FS按hue上色);
    // #2439: 9=肥皂泡薄膜(原泡泡类别并入, 家族改称"轻飘物")
    if (variant <= 2) {
        static const int mapToLegacy[3] = {1, 2, 3};
        return generateDandelionLegacyVariant(mapToLegacy[variant], seed);
    }
    if (variant <= 5) return generateFeatherTextureLocal(variant - 3, seed);
    if (variant <= 8) return generateBalloonTextureLocal(variant - 6, seed);
    if (variant == 9) return generateBubbleTexture(seed);
    return generateDandelionLegacyVariant(variant % 10, seed);
}

static inline float featherLerp(float a, float b, float t) { return a + (b - a) * t; }
static inline float featherHash(float n) { float s = sinf(n) * 43758.5453f; return s - floorf(s); }

// ----------------------------------------------------------------------------
// 羽毛纹理 v3-5 重制 (#2439) — 与 generateFeatherMesh 新UV语义配套:
//   u = 沿羽枝方向(0=羽轴附着浓密 → 1=羽枝梢), v = 羽毛高度(0=根绒区 → 1=梢)
// 每行(v)按羽区取质感: 绒区行=柔笔刷(低alpha+纤维噪声); 羽片行=实心(仅梢部
// 流苏衰减)→密排羽枝重叠成致密羽片; 行间细噪声=相邻羽枝色差(平行羽枝带)。
// 色(非预乘, FS羽毛分支直采): v3绒羽暖白; v4小羽近白; v5尖翎(#2510重写配套)
//   soft混合带至v0.62(半透细丝根根分明)+金ramp从0.54增益1.15琥珀金(真实参考图)。
// ----------------------------------------------------------------------------
static Texture generateFeatherTextureLocal(int kind, uint32_t seed) {
    int sz = 128;
    Texture t = makeTex(sz, sz);
    PerlinNoise2D pn(seed + 101);
    PerlinNoise2D pn2(seed + 211);
    // [kind]{绒区分界v(>此=实心羽片行), 金渐变起点(99=无金), 梢部流苏起点u, 金深度增益}
    static const float prm[3][4] = {
        {1.02f, 99.0f, 0.55f, 1.0f},   // 绒羽: 全行柔丝
        {0.32f, 99.0f, 0.72f, 1.0f},   // 小羽: 下32%绒底, 上实心
        // 尖翎(#2510R8配套): 金羽片区(v0.26+)=密实羽片; 金ramp从0.34起(金区底部即
        // 深琥珀)+增益1.3; soft混合带divide0.36(仅羽区底过渡行); 流苏0.60; kinds0/1零影响
        {0.36f, 0.34f, 0.60f, 1.3f},
    };
    const float* p = prm[kind];
    for (int y = 0; y < sz; y++) {
        float v = (y + 0.5f) / sz;
        // 绒区遮罩: 1=柔丝区(根部), 0=实心羽片区
        float downMask = (p[0] > 1.0f) ? 1.0f : 1.0f - smoothstep01((v - (p[0] - 0.12f)) / 0.22f);
        // 行间细噪声 → 相邻羽枝微色差(参考图平行羽枝带, mesh几何主导造型)
        float rowN = 1.0f + pn2.noise(0.37f, v * 46.0f) * 0.055f;
        for (int x = 0; x < sz; x++) {
            float u = (x + 0.5f) / sz;
            // 沿枝alpha: 实心=平台+梢部流苏; 柔丝=长丝平台化(#2439R2 去暗梢:
            // u<0.62全程亮, 梢部缓降留0.38 — 长绒丝不发灰黑)
            float solidF = (u < p[2]) ? 1.0f : 1.0f - smoothstep01((u - p[2]) / (1.0f - p[2])) * 0.70f;
            float softF  = (u < 0.62f) ? 1.0f
                        : 1.0f - smoothstep01((u - 0.62f) / 0.38f) * 0.62f;
            float fall   = featherLerp(solidF, softF, downMask);
            float aBase  = featherLerp(0.97f, 0.92f, downMask);  // 绒行提亮(0.70→0.92纯白)
            float a = clamp01(fall * aBase + pn.noise(x * 0.11f, y * 0.17f) * (0.16f * downMask + 0.05f) * fall);
            // 色(非预乘): 暖白基 → 根部微暖; (尖翎)高度金棕渐变(#2510增益列p[3])
            float gold = clamp01((v - p[1]) / 0.24f) * (1.0f - downMask) * p[3];
            // R3(风主令): 羽片行(downMask=0)暖色恢复22:00深度0.5; 绒行去暗尖保持0.24
            float warmth = clamp01(1.0f - v) * 0.5f * (1.0f - downMask)
                         + downMask * 0.24f;
            float r = featherLerp(250.0f, 226.0f, gold) - warmth * 9.0f;
            float g = featherLerp(248.0f, 167.0f, gold) - warmth * 13.0f;
            float b = featherLerp(242.0f, 84.0f, gold)  - warmth * 21.0f;
            // 羽片梢缘微深(参考图: 羽枝汇合处色深); 金尖更深
            float edgeD = (1.0f - downMask) * smoothstep01((u - 0.78f) / 0.22f) * 0.10f;
            r *= rowN * (1.0f - edgeD); g *= rowN * (1.0f - edgeD * 1.3f); b *= rowN * (1.0f - edgeD * 1.7f);
            // R11横向绒毛带(#2439 参照蒲公英密实机制): 丝条带横向采样v∈[0.08,0.29]
            // (v=0.08中轴实心带→0.29毛尖) — u向梳状毛每毛长/宽随机, 毛尖渐细;
            // 一根条带渲染成一撮横向绒毛(真实羽毛一根羽枝长一排barbules的结构),
            // 210撮毛×数十根毛=密实绒球。羽片行(v>0.30)不受影响(22:00原样)
            if (v < 0.295f) {
                float ax = v - 0.08f;                       // 距丝轴(0=轴, 正=向毛尖)
                float aHair = 0.0f;
                if (ax >= 0.0f) {
                    float up = u * sz, vp = ax * sz;        // 像素空间
                    float gw = 2.4f;                        // 毛距(px, 沿丝长; R13: 1.35=亚像素毛糊成马赛克, 2.4=毛宽0.7-1.3px清晰)
                    float seg = floorf(up / gw);
                    float fs = up / gw - seg;               // 毛内u相位[0,1)
                    float hairW = 0.30f + 0.25f * featherHash(seg * 3.17f + 1.0f);
                    float len = (0.060f + 0.125f * featherHash(seg * 5.93f + 2.0f)) * sz;
                    float inH = 1.0f - smoothstep01((fabsf(fs - 0.5f) - hairW * 0.5f) / (hairW * 0.6f + 1e-4f));
                    float tipF = 1.0f - smoothstep01((vp - len * 0.40f) / (len * 0.60f + 1e-4f));
                    aHair = inH * tipF;
                }
                float axisA = (ax > -0.001f && ax < 0.028f) ? 0.96f : 0.0f;  // 中轴实心带
                float aM = fmaxf(axisA, aHair * 0.92f);
                float rw = 253.0f + pn.noise(u * 23.0f, v * 23.0f) * 3.0f;
                uint8_t* qm = &t.data[(y * sz + x) * 4];
                qm[0] = (uint8_t)(clamp01(rw / 255.0f) * 255.0f);
                qm[1] = (uint8_t)(clamp01((rw - 2.0f) / 255.0f) * 255.0f);
                qm[2] = (uint8_t)(clamp01((rw - 7.0f) / 255.0f) * 255.0f);
                qm[3] = (uint8_t)(clamp01(aM) * 252.0f);
            } else {
                uint8_t* q = &t.data[(y * sz + x) * 4];
                q[0] = (uint8_t)(clamp01(r / 255.0f) * 255.0f);
                q[1] = (uint8_t)(clamp01(g / 255.0f) * 255.0f);
                q[2] = (uint8_t)(clamp01(b / 255.0f) * 255.0f);
                q[3] = (uint8_t)(clamp01(a) * 250.0f);
            }
        }
    }
    return t;
}

// ----------------------------------------------------------------------------
// 气球纹理 v6-8 — 灰度面(白色基, FS按vSeed hue随机/自定义色乘色)
// ⚠气球mesh UV: u=纬度(顶0→底1), v=经度环绕 — 面内光影必须按此轴布局
// (#2434修复: 原画在y轴的高光带映射到经度=竖向环绕拉丝)
// 顶部高光带(上1/4沿纬度)+左上高光斑+底部暗角; v6乳胶 v7柔光 v8铝箔强高光
// ----------------------------------------------------------------------------
static Texture generateBalloonTextureLocal(int kind, uint32_t seed) {
    int sz = 128;
    Texture t = makeTex(sz, sz);
    PerlinNoise2D pn(seed + 211);
    const float grain = (kind == 2) ? 0.10f : 0.045f;   // 铝箔颗粒更强
    const float spec = (kind == 2) ? 1.0f : 0.55f;       // 高光强度
    for (int y = 0; y < sz; y++) {
        float v = (float)y / sz;   // mesh经度轴
        for (int x = 0; x < sz; x++) {
            float u = (float)x / sz;  // mesh纬度轴(顶→底)
            // 顶部高光带(上1/4, 沿纬度) + 左上高光斑 + 底部暗角
            float topGlow = expf(-powf((u - 0.16f) / 0.14f, 2.0f) * 2.0f) * spec;
            float lGlow = expf(-(powf((v - 0.30f) / 0.22f, 2.0f) + powf((u - 0.22f) / 0.20f, 2.0f))) * spec * 0.5f;
            float corner = -0.10f * smoothstep01((u - 0.72f) / 0.28f);
            float base = 0.92f + pn.noise(x * 0.11f, y * 0.11f) * grain
                       + pn.noise(x * 0.37f + 9, y * 0.37f) * grain * 0.5f;
            float lum = clamp01(base + topGlow * 0.10f + lGlow * 0.08f + corner);
            uint8_t* q = &t.data[(y * sz + x) * 4];
            uint8_t c = (uint8_t)(lum * 255.0f);
            q[0] = c; q[1] = c; q[2] = c; q[3] = 255;   // 不透明乳胶
        }
    }
    return t;
}

// ----------------------------------------------------------------------------
// 泡泡薄膜纹理 (TEX_BUBBLE=167) — 近白基底+皂液厚度噪声; A=厚度调制(0.5±0.35)
// 虹彩主色FS程序化, 本纹理做alpha/厚度微扰
// ----------------------------------------------------------------------------
Texture generateBubbleTexture(uint32_t seed) {
    int sz = 128;
    Texture t = makeTex(sz, sz);
    PerlinNoise2D pn(seed + 307);
    for (int y = 0; y < sz; y++) {
        float v = (float)y / sz;
        for (int x = 0; x < sz; x++) {
            float u = (float)x / sz;
            float n1 = pn.noise(u * 5.0f, v * 5.0f);          // 皂液浓度大尺度
            float n2 = pn.noise(u * 17.0f + 3, v * 17.0f) ;   // 微瑕疵
            float thick = clamp01(0.5f + n1 * 0.32f + n2 * 0.12f);
            uint8_t* q = &t.data[(y * sz + x) * 4];
            q[0] = 250; q[1] = 252; q[2] = 250;
            q[3] = (uint8_t)(thick * 255.0f);
        }
    }
    return t;
}

// 原蒲公英绘制逻辑(10变体配置, #2432延用 — 仅1/2/3被家族映射使用)
static Texture generateDandelionLegacyVariant(int variant, uint32_t seed) {
    int sz=128; // 128×128
    Texture t=makeTex(sz,sz);
    PerlinNoise2D perlin(seed+variant*23);
    PerlinNoise2D perlin2(seed+variant*23+77);
    float cx=sz*0.5f, cy=sz*0.5f;

    // filamentThick: 相对 128px 基准 ×2, 适配 256
    static const DandelionCfg cfgs[10] = {
        // 0: 球形中等长度绒毛, 带柄
        {"SphereMed+Stem",  120,0.38f, 6.0f, 0.10f, false, false, 3.14f, true,  false, 0},
        // 1: 半球长绒毛, 带柄 (+种子 #11462全带种子)
        {"HemiLong+Stem",   100,0.46f, 5.6f, 0.15f, true,  false, 3.14f, true,  true,  0.13f},
        // 2: 盘形稀疏长绒毛, 带柄 (+种子 #11462)
        {"DiscSparse+Stem", 65, 0.44f, 6.4f, 0.06f, true,  false, 3.14f, true,  true,  0.12f},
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
// 飞鸟翅膀贴图 — 10种 (萤火虫并入流光发光模型)
// 贴图布局 (128×128): 单侧完全展开翅膀 (与昆虫翅膀同构, 左右翅共享, VS按 x<0 镜像)
//   u (x轴→): 0=翅根(肩) → 1=翼尖
//   v (y轴↑): 0=后缘(trailing) → 1=前缘(leading)
//
// 形状: 前/后缘围成的一整块实心翅 (禁止胶囊飞羽/次级飞羽挖洞 — 那会画成香肠指).
// RGB: 物种羽色画在实心翅上. shader 走凤蝶 pbr, 直接用 tc.rgb.
// 0雀 1燕 2鹰 3雁 4鹤 5鸽 6雀群 7椋鸟 8海鸥 9火烈鸟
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
// ============================================================================
// 飞鸟翅贴图 (#2241 真模型重构版)
// 新语义: 几何定形(bird_mesh_data.h真实翼面), 贴图只提供羽色细节 → 全覆盖
// (alpha≡1, 禁止用alpha剪影裁形 — 会把真实翼面挖洞).
// UV约定(与generateBirdMesh一致): u=展向(0翅根..1翅尖), v=1前缘..0后缘.
// 分区: 前缘侧覆羽带(v>0.74) / 中段次级飞羽(展向内侧) / 外侧初级飞羽(u>0.45
// 延伸到后缘) + 物种特征(鹰指状黑初级/鹤黑外半/鸥黑翼尖/火烈鸟粉+黑尖/
// 鸽翼bar/燕暗镰色).
// ============================================================================
Texture generateBirdWingVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    const int sz = 128; // atlas 单槽 ≤128
    Texture t = makeTex(sz, sz);
    PerlinNoise2D perlin(seed + variant * 97u + 11u);
    PerlinNoise2D perlin2(seed + variant * 53u + 29u);

    // 调色板: c=覆羽 S=次级飞羽 P=初级飞羽 (HSV)
    struct Pal { float cH,cS,cV, sH,sS,sV, pH,pS,pV; };
    static const Pal P[10] = {
        { 32.f,0.58f,0.78f,  28.f,0.52f,0.55f,  24.f,0.45f,0.22f }, // 雀 暖棕+黑飞羽(照图)
        {215.f,0.45f,0.30f, 218.f,0.42f,0.24f, 220.f,0.40f,0.20f }, // 燕 黑蓝(照图)
        { 30.f,0.55f,0.68f,  26.f,0.55f,0.50f,  22.f,0.58f,0.34f }, // 鹰 深棕(照图)
        { 40.f,0.10f,0.85f,  30.f,0.15f,0.25f,  28.f,0.20f,0.18f }, // 雁 白覆羽+黑飞羽(照图)
        { 40.f,0.05f,0.94f,  40.f,0.05f,0.22f, 220.f,0.06f,0.32f }, // 鹤 白+后缘黑(照图)
        {210.f,0.12f,0.80f,  214.f,0.15f,0.66f, 218.f,0.18f,0.55f }, // 鸽 浅灰+黑bar(照图)
        { 32.f,0.58f,0.78f,  28.f,0.52f,0.55f,  24.f,0.45f,0.22f }, // 雀群
        {150.f,0.32f,0.34f, 275.f,0.28f,0.26f,  25.f,0.18f,0.13f }, // 椋鸟 暗绿金属覆羽+紫次级+黑褐初级(照图)
        { 40.f,0.06f,0.93f, 200.f,0.10f,0.75f, 220.f,0.15f,0.30f }, // 海鸥 白+黑尖(照图)
        {348.f,0.46f,0.92f, 350.f,0.48f,0.84f, 265.f,0.10f,0.30f }, // 火烈鸟 粉+黑(照图)
    };
    const Pal& pal = P[variant];

    double sumR = 0, sumG = 0, sumB = 0;

    for (int py = 0; py < sz; py++) {
        for (int px = 0; px < sz; px++) {
            float u = (float)px / (float)(sz - 1);        // 展向: 0翅根 1翅尖
            float v = (float)py / (float)(sz - 1);        // 采样v: 1前缘 0后缘(D3D顶行=采样v=0=后缘数据)
            float n1 = perlin.noise(u * 7.0f, v * 7.0f) * 0.5f + 0.5f;
            float n2 = perlin2.noise(u * 18.0f, v * 18.0f) * 0.5f + 0.5f;

            // 羽区混合: 覆羽(前缘带) / 次级飞羽(内展) / 初级飞羽(外展)
            float covW = bwSmooth(0.62f, 0.74f, v);                    // v>0.74全覆羽
            float primU = bwSmooth(0.42f, 0.58f, u);                   // 外展初级占比
            float secW = (1.0f - covW) * (1.0f - primU);
            float primW = (1.0f - covW) * primU;

            float cr,cg,cb, sr,sg,sb, pr,pg,pb;
            bwHsv2rgb(pal.cH, pal.cS, pal.cV, cr,cg,cb);
            bwHsv2rgb(pal.sH, pal.sS, pal.sV, sr,sg,sb);
            bwHsv2rgb(pal.pH, pal.pS, pal.pV, pr,pg,pb);
            float r = cr * covW + sr * secW + pr * primW;
            float g = cg * covW + sg * secW + pg * primW;
            float b = cb * covW + sb * secW + pb * primW;

            // 覆羽鳞片行(前缘带): 圆弧排列的细缝
            {
                float rows = 4.5f;
                float rowF = fmodf(v * rows + n1 * 0.08f, 1.0f); if (rowF < 0) rowF += 1.0f;
                float seam = bwSmooth(0.40f, 0.50f, fabsf(rowF - 0.5f) * 2.0f);
                float dark = seam * 0.14f * covW;
                r *= 1.0f - dark; g *= 1.0f - dark; b *= 1.0f - dark;
            }
            // 次级飞羽: 平行羽轴亮线(沿展向)
            {
                float secId = u * 9.0f;
                float secFrac = secId - floorf(secId);
                float shaft = 1.0f - bwSmooth(0.0f, 0.16f, fabsf(secFrac - 0.5f) * 2.0f);
                r = bwMixf(r, 0.93f, shaft * 0.16f * secW);
                g = bwMixf(g, 0.90f, shaft * 0.16f * secW);
                b = bwMixf(b, 0.83f, shaft * 0.16f * secW);
            }
            // 初级飞羽: 羽支纹理(弦向细纹) + 指状分离(外缘交错明暗)
            {
                float barb = 0.5f + 0.5f * sinf(v * 30.0f + u * 14.0f + n2 * 2.5f);
                float bd = primW * (0.07f - 0.07f * barb);
                r *= 1.0f - bd; g *= 1.0f - bd; b *= 1.0f - bd;
                float fingU = bwSmooth(0.62f, 0.85f, u);
                float fingF = fmodf(u * 14.0f, 1.0f); if (fingF < 0) fingF += 1.0f;
                float sep = bwSmooth(0.30f, 0.44f, fabsf(fingF - 0.5f) * 2.0f) * (1.0f - bwSmooth(0.55f, 0.30f, v));
                float fd = fingU * sep * 0.16f;
                r *= 1.0f - fd; g *= 1.0f - fd; b *= 1.0f - fd;
            }
            // 前缘微亮(翅前缘羽)
            {
                float edge = bwSmooth(0.86f, 0.98f, v);
                r = bwMixf(r, 0.95f, edge * 0.10f);
                g = bwMixf(g, 0.93f, edge * 0.10f);
                b = bwMixf(b, 0.88f, edge * 0.10f);
            }

            // === 物种特征 ===
            if (variant == 0 || variant == 6) {
                // 雀: 覆羽深色纵纹 + 白翼bar(照图: 白色覆羽端带)
                float streak = fmodf(u * 11.0f + n1 * 0.3f, 1.0f); if (streak < 0) streak += 1.0f;
                float sd = bwSmooth(0.30f, 0.12f, fabsf(streak - 0.5f) * 2.0f) * covW * 0.35f;
                r *= 1.0f - sd; g *= 1.0f - sd; b *= 1.0f - sd * 0.8f;
                float wbar = bwSmooth(0.40f, 0.48f, u) * (1.0f - bwSmooth(0.52f, 0.60f, u)) * covW;
                r = bwMixf(r, 0.92f, wbar * 0.75f);
                g = bwMixf(g, 0.90f, wbar * 0.75f);
                b = bwMixf(b, 0.86f, wbar * 0.75f);
            }
            if (variant == 1) {
                // 燕: 整体暗, 前缘窄亮线
                float dk = 0.30f - 0.18f * bwSmooth(0.80f, 0.98f, v);
                r *= 1.0f - dk; g *= 1.0f - dk; b *= 1.0f - dk * 0.6f;
            }
            if (variant == 2) {
                // 鹰: 中段浅bar + 初级深
                float bar = bwSmooth(0.20f, 0.30f, u) * (1.0f - bwSmooth(0.44f, 0.56f, u));
                r = bwMixf(r, 0.90f, bar * 0.38f);
                g = bwMixf(g, 0.84f, bar * 0.38f);
                b = bwMixf(b, 0.72f, bar * 0.38f);
                float tipdk = bwSmooth(0.66f, 0.82f, u) * 0.30f;
                r *= 1.0f - tipdk; g *= 1.0f - tipdk; b *= 1.0f - tipdk;
            }
            if (variant == 3) {
                // 雁: 次级羽端浅边
                float edge2 = bwSmooth(0.22f, 0.10f, v) * (1.0f - primU);
                r = bwMixf(r, 0.88f, edge2 * 0.30f);
                g = bwMixf(g, 0.86f, edge2 * 0.30f);
                b = bwMixf(b, 0.80f, edge2 * 0.30f);
            }
            if (variant == 7) {
                // 椋鸟(#2327): 冬羽白斑点(覆羽羽端点状, 照图) + 绿紫金属虹彩
                // (结构色沿展向斜条流动, 光泽感)
                float spot = bwSmooth(0.70f, 0.80f, n2) * covW;
                r = bwMixf(r, 0.85f, spot * 0.55f);
                g = bwMixf(g, 0.85f, spot * 0.55f);
                b = bwMixf(b, 0.82f, spot * 0.55f);
                float irid = 0.5f + 0.5f * sinf(u * 9.0f + v * 5.0f + n1 * 3.0f);
                r = bwMixf(r, 0.10f, irid * 0.30f);
                g = bwMixf(g, 0.34f, irid * 0.30f);
                b = bwMixf(b, 0.24f, irid * 0.30f);
            }
            if (variant == 4) {
                // 白鹤(照图): 白覆羽+后缘黑次级飞羽 — #2336黑覆盖-70%(门槛下移,
                // 黑区缩到后缘窄带, 平均黑权重≈原30%), 翼尖略淡
                float sec = bwSmooth(0.26f, 0.06f, v);
                sec *= 0.85f + 0.15f * bwSmooth(0.85f, 0.55f, u);
                r = bwMixf(r, 0.10f, sec);
                g = bwMixf(g, 0.10f, sec);
                b = bwMixf(b, 0.11f, sec);
            }
            if (variant == 5) {
                // 鸽: 两道黑翼bar
                float d1 = fabsf(u - 0.34f), d2 = fabsf(u - 0.46f);
                float band = bwSmooth(0.030f, 0.012f, std::min(d1, d2));
                r = bwMixf(r, 0.30f, band * 0.62f);
                g = bwMixf(g, 0.30f, band * 0.62f);
                b = bwMixf(b, 0.34f, band * 0.62f);
            }
            if (variant == 8) {
                // 海鸥: 翼尖黑
                float tip = bwSmooth(0.78f, 0.90f, u + (1.0f - v) * 0.05f);
                r = bwMixf(r, 0.20f, tip);
                g = bwMixf(g, 0.20f, tip);
                b = bwMixf(b, 0.22f, tip);
            }
            if (variant == 9) {
                // 火烈鸟: 翼尖黑, 覆羽粉深
                float tip = bwSmooth(0.70f, 0.84f, u + (1.0f - v) * 0.05f);
                r = bwMixf(r, 0.22f, tip);
                g = bwMixf(g, 0.20f, tip);
                b = bwMixf(b, 0.24f, tip);
                float deep = covW * 0.18f;
                r = bwMixf(r, 0.85f, deep);
                b = bwMixf(b, 0.50f, deep);
            }

            // 绒羽噪声
            r *= 0.97f + 0.06f * (n2 - 0.5f);
            g *= 0.97f + 0.06f * (n2 - 0.5f);
            b *= 0.97f + 0.06f * (n2 - 0.5f);

            float lum = 0.299f * r + 0.587f * g + 0.114f * b;
            if (lum < 0.10f) {   // 地板0.10: 黑飞羽保持纯黑(照图), 仅防死黑
                float scv = 0.10f / std::max(lum, 0.01f);
                r *= scv; g *= scv; b *= scv;
            }

            uint8_t* p = &t.data[(py * sz + px) * 4];
            p[0] = (uint8_t)(clamp01(r) * 255.0f);
            p[1] = (uint8_t)(clamp01(g) * 255.0f);
            p[2] = (uint8_t)(clamp01(b) * 255.0f);
            p[3] = 255; // 全覆盖 — 真实几何定形
            sumR += r; sumG += g; sumB += b;
        }
    }
    dbgPrint("[ptex] bird wing v=%d %dx%d fullcov avgRGB=(%.2f,%.2f,%.2f)\n",
             variant, sz, sz,
             sumR / (double)(sz * sz), sumG / (double)(sz * sz), sumB / (double)(sz * sz));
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
    const int sz = 128; // 128×128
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
// 雪雹贴图变体 — 全覆盖不透明材质 (外形由封闭 body mesh 决定)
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

    // ---- variant==4: 冰雹冰面材质(保留"常见冰雹"外观) ----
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
    // 陨石家族辅助: ssR=smoothstep(0,1,x) / rimFire6=外缘烧蚀环带0.55-1.0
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
            float flakeA = 1.0f;                 // flake六芒星形状alpha(其余=1)
            if (variant <= 3) {
                // ===== 雪flake家族: 4种本质不同剪影 =====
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
                    // --- 粉雪: 经典六重枝晶 ---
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
                        // 六扇区棱面对比0.32 (过弱像方块)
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
                // ===== 陨石家族(hv6-9): 四种陨石彻底分化
                // (发光模型/拖尾/下落速度/姿态/爆炸方式各不相同)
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
                    // 基底加深 (过浅会被特写强光照成白瓷, 失金属感)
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
                    // 阈值带0.17加宽, 坑占面更大 (防特写下坑太细碎)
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
                    // 裂缝网: 低频大脉络(perlin3低频2.6周期+紧band→粗大熔岩
                    // 裂缝脉络; 高频噪声在特写下=细碎噪点无裂缝感) + 中频支网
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
                    // 青色星环 (r=0.55宽环, 0.050宽+亮度增强, 特写可辨)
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
                    // 金焰流动条纹 (沿切向的焰舌, 频率3.2, 加粗焰纹)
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
            p4[3] = (uint8_t)(clamp01(flakeA) * 255.0f); // flake六芒星形状alpha, 其余不透明
            (void)cx; (void)cy;
        }
    }
    return t;
}

// ============================================================================
// 鱼群皮肤贴图 — 5基础物种程序化配色(5群=dup)
// 布局: v∈[0,0.875]身体(0背缝→0.5侧腰→1腹缝, FS采样vUV.y×0.85)
//       v∈[0.875,0.945]鳍带A(尾/背/臀) v∈[0.945,1]鳍带B(胸/腹)
// 物种: 0/5小鱼(青色背白肚) 1/6大鱼(暗青背白肚) 2/7红锦鲤(白底, FS端按粒子
//       seed叠加每条随机红色大块斑纹) 3金锦鲤(金色无纹理) 4/8/9鲑鱼(黑背白肚)
// 特征: 鳃盖线/嘴线/眼程序化画入; 噪声微纹理按noiseK(金锦鲤=0纯色);
//       眼色=背部(花纹)色(红锦鲤=绯盘红), 眼径~4.5%体长
// ============================================================================
Texture generateFishSkinVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    const int sz = 128; // 鱼群程序化贴图统一128x128
    Texture t = makeTex(sz, sz);
    PerlinNoise2D perlin(seed + variant * 37);
    PerlinNoise2D perlin2(seed + variant * 37 + 71);

    struct SkinSpec {
        float bR,bG,bB;         // 背色
        float mR,mG,mB;         // 体侧色
        float vR,vG,vB;         // 腹色
        float split;            // 背腹分界v(0.5=侧腰)
        float soft;             // 分界柔和(0陡峭1弥漫)
        float eyeU,eyeV,eyeR;   // 眼(贴图u/vb, r=体长比例). 共用mesh, 眼心=侧向凸点
        float noiseK;           // 皮肤噪声微纹理强度(0=无纹理纯色)
        float finAR,finAG,finAB;// 鳍带A基色(尾/背/臀; 0,0,0=用背色)
        float finBR,finBG,finBB;// 鳍带B基色(胸/腹; 0,0,0=用体侧色)
        float eyeF;             // 眼盘v轴纵横比补偿=0.5×sy/sz(kFishScale
                                // 非均匀缩放后保正圆; 基础mesh sy/sz=1→0.5)
        float eR,eG,eB;         // 眼色=背部(花纹)色(0,0,0=用背色;
                                // 红锦鲤=绯盘红, 与fs_particle_mesh绯盘色严格同值)
    };
    static const SkinSpec kSpec[10] = {
        //        bR     bG     bB     mR     mG     mB     vR     vG     vB    split  soft  eyeU   eyeV  eyeR  noiseK finA-R G    B    finB-R G    B    eyeF   eR    eG    eB
        {0.16f,0.44f,0.52f, 0.55f,0.64f,0.66f, 0.92f,0.95f,0.96f, 0.50f,0.50f, 0.099f,0.486f,0.028f, 0.05f, 0,0,0, 0,0,0, 0.694f, 0,0,0},//0/5小鱼 青背白肚(眼=青背色)
        {0.09f,0.26f,0.32f, 0.36f,0.43f,0.46f, 0.88f,0.91f,0.93f, 0.52f,0.55f, 0.099f,0.486f,0.030f, 0.05f, 0,0,0, 0,0,0, 0.303f, 0,0,0},//1/6大鱼 暗青背白肚(眼=暗青)
        {0.94f,0.93f,0.90f, 0.95f,0.94f,0.92f, 0.97f,0.96f,0.94f, 0.40f,1.00f, 0.099f,0.486f,0.032f, 0.02f, 0.94f,0.93f,0.91f, 0.93f,0.92f,0.90f, 0.405f, 1.00f,0.00f,0.00f},//2/7红锦鲤 白底(FS加随机红斑; 眼=绯盘红#ff0000)
        {0.88f,0.62f,0.16f, 0.94f,0.72f,0.28f, 0.98f,0.88f,0.55f, 0.50f,0.60f, 0.099f,0.486f,0.030f, 0.00f, 0.90f,0.64f,0.20f, 0.94f,0.70f,0.26f, 0.405f, 0,0,0},//3金锦鲤 金色无纹理(眼=金背色)
        {0.06f,0.08f,0.10f, 0.44f,0.48f,0.50f, 0.90f,0.92f,0.94f, 0.50f,0.50f, 0.099f,0.486f,0.034f, 0.04f, 0,0,0, 0,0,0, 0.284f, 0,0,0},//4/8/9鲑鱼 黑背白肚(眼=黑背色)
        {0.16f,0.44f,0.52f, 0.55f,0.64f,0.66f, 0.92f,0.95f,0.96f, 0.50f,0.50f, 0.099f,0.486f,0.028f, 0.05f, 0,0,0, 0,0,0, 0.694f, 0,0,0},//5小鱼群=小鱼
        {0.09f,0.26f,0.32f, 0.36f,0.43f,0.46f, 0.88f,0.91f,0.93f, 0.52f,0.55f, 0.099f,0.486f,0.030f, 0.05f, 0,0,0, 0,0,0, 0.303f, 0,0,0},//6大鱼群=大鱼
        {0.94f,0.93f,0.90f, 0.95f,0.94f,0.92f, 0.97f,0.96f,0.94f, 0.40f,1.00f, 0.099f,0.486f,0.032f, 0.02f, 0.94f,0.93f,0.91f, 0.93f,0.92f,0.90f, 0.405f, 1.00f,0.00f,0.00f},//7锦鲤群=红锦鲤(成员FS随机红/金)
        {0.06f,0.08f,0.10f, 0.44f,0.48f,0.50f, 0.90f,0.92f,0.94f, 0.50f,0.50f, 0.099f,0.486f,0.034f, 0.04f, 0,0,0, 0,0,0, 0.284f, 0,0,0},//8鲑鱼群=鲑鱼
        {0.06f,0.08f,0.10f, 0.44f,0.48f,0.50f, 0.90f,0.92f,0.94f, 0.50f,0.50f, 0.099f,0.486f,0.034f, 0.04f, 0,0,0, 0,0,0, 0.284f, 0,0,0},//9洄游群=鲑鱼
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
            float R,G,B;
            if (w < 0.8795f) {
                // ── 身体: 整圈绕轴布局(mesh v=绕轴角背中线居中:
                // 背w0.4375/右腰0.21875/腹w0与0.875/左腰0.65625, 接缝在腹缝)
                // vbEq=(1+cos)/2: 0背中线↔0.5侧腰↔1腹↔0.5侧腰↔0背中线
                // (0背1腹语义), split波状分界/嘴线公式按vb域计算,
                // 侧腰特征在左右半幅各出现一次=左右异纹贴图
                // ★边界0.8795(=112.4行): vB=0.875双线性采样y111-112两行均身体
                //   =腹缝白线双保险
                float vb = (1.0f + cosf(w / 0.875f * 6.28318f)) * 0.5f;
                float split = sp.split + 0.030f * sinf(u * 7.0f + n1 * 2.5f) + 0.012f * sinf(u * 2.3f + 1.0f);
                float s1 = sstep(split - sp.soft * 0.30f, split + sp.soft * 0.30f, vb);
                float s2 = sstep(split + 0.18f, 1.0f - sp.soft * 0.15f, vb);
                R = (sp.bR + (sp.mR - sp.bR) * s1) * (1.0f - s2) + sp.vR * s2;
                G = (sp.bG + (sp.mG - sp.bG) * s1) * (1.0f - s2) + sp.vG * s2;
                B = (sp.bB + (sp.mB - sp.bB) * s1) * (1.0f - s2) + sp.vB * s2;
                // 皮肤微噪(noiseK=0金锦鲤纯色无纹理; 其余低幅鳞片质感)
                if (sp.noiseK > 0.001f) {
                    float dn = perlin2.noise(u * 24.0f + 3.0f, vb * 16.0f + 9.0f) * 0.5f + 0.5f;
                    float dent = (dn - 0.5f) * 2.0f * sp.noiseK;
                    R += dent * 0.06f; G += dent * 0.06f; B += dent * 0.05f;
                }
                // ── 无鳃盖线: 参考图锦鲤鳃盖处干净无灰线
                //    (暗化弧线在白底上=深灰粗条异物感)。
                // ── 嘴线(下颌中位短划, u≥0.03避开吻极点UV径向拉伸区) ──
                {
                    float mU = sstep(0.030f, 0.050f, u) * (1.0f - sstep(0.08f, 0.10f, u));
                    float mArc = 0.54f - 0.06f * u;
                    float m = mU * (1.0f - sstep(0.005f, 0.020f, fabsf(vb - mArc)));
                    R *= (1.0f - m * 0.18f); G *= (1.0f - m * 0.18f); B *= (1.0f - m * 0.18f);
                }
                // ── 眼: FS端矢量绘制(fs_particle_mesh koiBlobMask块
                //    bestEye距离场) — 128px贴图眼盘仅2-3px放大成马赛克;
                //    贴图此处留空白(FS眼盘覆盖)
                // 尾柄微暗
                float tailDark = xclamp((u - 0.84f) / 0.16f) * 0.12f;
                R *= (1.0f - tailDark); G *= (1.0f - tailDark); B *= (1.0f - tailDark);
            } else if (w < 0.945f) {
                // ── 鳍带A: 尾/背/臀鳍 (根=基色→尖微亮+鳍条辐纹) ──
                float fa = (w - 0.875f) / 0.070f;
                float rays = 0.5f + 0.5f * sinf(u * 30.0f);
                float lum = 0.92f + 0.16f * fa - 0.06f * rays;
                float fR = (sp.finAR + sp.finAG + sp.finAB > 0.001f) ? sp.finAR : sp.bR;
                float fG = (sp.finAR + sp.finAG + sp.finAB > 0.001f) ? sp.finAG : sp.bG;
                float fB = (sp.finAR + sp.finAG + sp.finAB > 0.001f) ? sp.finAB : sp.bB;
                R = fR * lum * 1.05f; G = fG * lum * 1.05f; B = fB * lum * 1.08f;
            } else {
                // ── 鳍带B: 胸/腹鳍 (根=基色→尖浅) ──
                float fb = (w - 0.945f) / 0.055f;
                float rays = 0.5f + 0.5f * sinf(u * 26.0f);
                float lum = 0.95f + 0.14f * fb - 0.05f * rays;
                float fR = (sp.finBR + sp.finBG + sp.finBB > 0.001f) ? sp.finBR : sp.mR;
                float fG = (sp.finBR + sp.finBG + sp.finBB > 0.001f) ? sp.finBG : sp.mG;
                float fB = (sp.finBR + sp.finBG + sp.finBB > 0.001f) ? sp.finBB : sp.mB;
                R = fR * lum; G = fG * lum; B = fB * lum;
            }
            uint8_t* p4 = &t.data[(y * sz + x) * 4];
            p4[0] = (uint8_t)(xclamp(R) * 255.0f);
            p4[1] = (uint8_t)(xclamp(G) * 255.0f);
            p4[2] = (uint8_t)(xclamp(B) * 255.0f);
            p4[3] = 255;
        }
    }
    // 头端接缝修补(前seamW列复制seamW+1列)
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
// 鱼眼贴图 — 128² RGBA, 方平面片+alpha-test圆形眼睛:
// 外圈alpha=0 (alpha-test丢弃) / 琥珀虹膜带放射纹理 / 纯黑瞳孔 / 左上高光点
// ============================================================================
Texture generateFishEye(uint32_t seed) {
    (void)seed;
    const int sz = 128; // 鱼群程序化贴图统一128x128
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
