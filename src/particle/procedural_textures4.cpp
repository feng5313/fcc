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
    const int sz = 256; // 至少 256×256
    const float s = sz / 64.0f; // 相对旧 64px 基准缩放
    Texture t = makeTex(sz, sz);
    float cx = sz * 0.5f, cy = sz * 0.5f;
    PerlinNoise2D perlin(seed + variant * 13);

    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            float dx = x - cx, dy = y - cy;
            float r = sqrtf(dx*dx + dy*dy);
            float alpha = 0, R = 255, G = 220, B = 80;

            switch (variant) {
                case 0: // 球形光点
                    alpha = std::max(clamp01(1.0f - r/(5.0f*s)), powf(clamp01(1.0f-r/(28.0f*s)),1.5f)*0.8f);
                    break;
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
                case 5: // 双环
                    alpha = std::max(clamp01(1.0f-r/(4.0f*s)),
                          clamp01(1.0f-fabsf(r-16.0f*s)/(4.0f*s))*0.6f);
                    break;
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
                case 9: // 喷溅(多点)
                    { alpha = clamp01(1.0f-r/(4.0f*s))*0.9f;
                    for (int i=0;i<5;i++){ float sa=perlin.noise(i*7.3f,0)*6.28f; float sd=(8+perlin.noise(i*5.1f,1)*12)*s;
                    float sr=sqrtf((dx-cosf(sa)*sd)*(dx-cosf(sa)*sd)+(dy-sinf(sa)*sd)*(dy-sinf(sa)*sd));
                    alpha = std::max(alpha, clamp01(1.0f-sr/(3.0f*s))*0.5f); } }
                    break;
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
    const int sz = 256;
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
    // 雨滴=细长泪滴: 归一化绘制于 ≥256 画布
    const int w = 256, h = 512;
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
    int sz=256; // 至少 256×256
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
Texture generateSmokeVariant(int variant, uint32_t seed) {
    // 烟雾=有机团状云: 多层FBM噪声形成不规则blob, 不是柱状/梯形
    int sz=256; Texture t=makeTex(sz,sz);
    PerlinNoise2D perlin(seed+variant*31);
    PerlinNoise2D perlin2(seed+variant*31+100);
    PerlinNoise2D perlin3(seed+variant*31+200);
    float cx=sz*0.5f, cy=sz*0.5f;

    // 10模型预览色 (与 g_smokeNames / FS dens 一致)
    float R=0.4f,G=0.4f,B=0.4f, densityScale=1.0f;
    float blobSize=0.35f;
    switch(variant){
        case 0: R=0.14f;G=0.12f;B=0.10f; densityScale=1.25f; blobSize=0.38f; break; // 黑烟01
        case 1: R=0.10f;G=0.08f;B=0.07f; densityScale=1.45f; blobSize=0.40f; break; // 黑烟02
        case 2: R=0.48f;G=0.48f;B=0.48f; densityScale=0.95f; blobSize=0.36f; break; // 灰烟01
        case 3: R=0.42f;G=0.45f;B=0.50f; densityScale=0.90f; blobSize=0.38f; break; // 灰烟02
        case 4: R=0.82f;G=0.82f;B=0.80f; densityScale=0.70f; blobSize=0.42f; break; // 白烟01
        case 5: R=0.90f;G=0.90f;B=0.92f; densityScale=0.50f; blobSize=0.46f; break; // 白烟02
        case 6: R=0.40f;G=0.28f;B=0.12f; densityScale=1.25f; blobSize=0.37f; break; // 油烟
        case 7: R=0.50f;G=0.28f;B=0.10f; densityScale=1.20f; blobSize=0.39f; break; // 焦烟
        case 8: R=0.35f;G=0.58f;B=0.20f; densityScale=0.95f; blobSize=0.38f; break; // 毒烟
        case 9: R=0.32f;G=0.18f;B=0.10f; densityScale=1.30f; blobSize=0.41f; break; // 火山烟
    }

    for(int y=0;y<sz;y++)for(int x=0;x<sz;x++){
        float nx=(x-cx)/(sz*0.5f), ny=(y-cy)/(sz*0.5f);
        float r=sqrtf(nx*nx+ny*ny);
        // 有机blob形状: 用噪声扰动圆形边缘
        float edgeWarp = fbm2D(perlin, nx*2.5f, ny*2.5f, 4)*0.22f;
        float blob = blobSize + edgeWarp - r;
        float aa = clamp01(blob*3.5f);
        if(aa<0.01f) continue;
        // 烟雾内部密度: 多层湍流
        float turb1 = turbulence2D(perlin2, nx*4.0f, ny*4.0f, 5);
        float turb2 = turbulence2D(perlin3, nx*8.0f, ny*8.0f, 3);
        float density = aa * (0.35f + turb1*0.45f + turb2*0.20f) * densityScale;
        density = clamp01(density);
        uint8_t*p=&t.data[(y*sz+x)*4];
        p[0]=(uint8_t)(R*255*density*1.2f+20);
        p[1]=(uint8_t)(G*255*density*1.2f+20);
        p[2]=(uint8_t)(B*255*density*1.2f+20);
        p[3]=(uint8_t)(255*density);
    }
    return t;
}

// ============================================================================
// 萤火虫变体 — 完整重写
// 要求: 自发光软光斑、黄色系、贴图边界 alpha 必须归零(禁止大方块),
//       RGB 不靠压暗遮丑; 10 种形态可辨。
// ============================================================================
Texture generateFireflyVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    const int sz = 256; // 至少 256×256
    Texture t = makeTex(sz, sz);
    const float cx = sz * 0.5f, cy = sz * 0.5f;
    PerlinNoise2D perlin(seed + variant * 97u + 11u);

    // 黄色系 — 全部正圆光斑 (禁止扁/拉长); 靠核径/晕径/色温区分
    struct FlyStyle {
        float R, G, B;
        float coreR;   // 热核半径 (归一化, 相对半幅)
        float glowR;   // 主光晕半径
        float intensity;
    };
    // 光斑收在中心, 外圈 edgeKill 保证边界透明
    const FlyStyle styles[10] = {
        {255, 232,  78, 0.045f, 0.22f, 1.00f}, // 0 标准暖黄
        {255, 245, 120, 0.032f, 0.16f, 1.15f}, // 1 细亮柠檬黄
        {255, 220,  70, 0.055f, 0.28f, 0.95f}, // 2 柔金晕
        {255, 198,  58, 0.040f, 0.20f, 1.05f}, // 3 琥珀
        {255, 238, 100, 0.038f, 0.18f, 1.00f}, // 4 柔黄
        {255, 210,  55, 0.042f, 0.24f, 1.10f}, // 5 深金
        {255, 185,  48, 0.048f, 0.26f, 1.05f}, // 6 橙黄
        {255, 250, 175, 0.050f, 0.30f, 0.90f}, // 7 暖白黄
        {255, 235,  90, 0.028f, 0.15f, 1.20f}, // 8 细星黄
        {255, 225,  72, 0.046f, 0.23f, 1.00f}, // 9 暖金
    };
    const FlyStyle& S = styles[variant];

    auto gauss = [](float r, float sigma) -> float {
        if (sigma < 1e-5f) return 0.0f;
        float t = r / sigma;
        return expf(-t * t);
    };

    for (int y = 0; y < sz; y++) {
        for (int x = 0; x < sz; x++) {
            float dx = (x + 0.5f - cx) / cx;
            float dy = (y + 0.5f - cy) / cy;
            float edge = std::max(fabsf(dx), fabsf(dy));
            float edgeT = clamp01((edge - 0.78f) / (0.96f - 0.78f));
            float edgeKill = 1.0f - smoothstep(edgeT);
            if (edgeKill < 0.001f) continue;

            float r = sqrtf(dx * dx + dy * dy);
            // 正圆: 热核 + 主晕 + 外柔晕
            float core = gauss(r, S.coreR) * 1.35f;
            float halo = gauss(r, S.glowR) * 0.55f;
            float outer = gauss(r, S.glowR * 1.45f) * 0.16f;
            float dens = (core + halo + outer) * S.intensity;

            if (dens > 0.002f) {
                float n = perlin.noise(x * 0.035f, y * 0.035f) * 0.5f + 0.5f;
                dens *= (0.94f + 0.06f * n);
            }
            dens *= edgeKill;

            float alpha = dens;
            alpha = alpha * alpha / (alpha + 0.08f);
            alpha = clamp01(alpha);
            if (alpha < 0.008f) continue;

            float hot = clamp01(gauss(r, S.coreR * 1.2f));
            float Rf = std::min(255.0f, S.R + (255.0f - S.R) * hot * 0.65f);
            float Gf = std::min(255.0f, S.G + (255.0f - S.G) * hot * 0.50f);
            float Bf = std::min(255.0f, std::max(0.0f, S.B + (220.0f - S.B) * hot * 0.35f));

            uint8_t* p = &t.data[(y * sz + x) * 4];
            p[0] = (uint8_t)Rf;
            p[1] = (uint8_t)Gf;
            p[2] = (uint8_t)Bf;
            p[3] = (uint8_t)(alpha * 255.0f);
        }
    }
    return t;
}

// ============================================================================
// 烟花粒子贴图 — 单个亮点+短拖尾 (非预乘alpha)
// 整体烟花效果由粒子系统发射大量此类粒子形成
// ============================================================================
Texture generateFireworkVariant(int variant, uint32_t seed) {
    const int sz = 256;
    const float s = sz / 64.0f;
    Texture t=makeTex(sz,sz);
    float cx=sz*0.5f, cy=sz*0.5f;
    PerlinNoise2D perlin(seed+variant*41);

    // 颜色 (不同烟花颜色)
    float R=255,G=200,B=80;
    switch(variant%5){
        case 0: R=255;G=200;B=80; break;   // 金
        case 1: R=255;G=100;B=100; break;  // 红
        case 2: R=100;G=200;B=255; break;  // 蓝
        case 3: R=200;G=100;B=255; break;  // 紫
        case 4: R=100;G=255;B=150; break;  // 绿
    }

    // 不同变体: 核心大小/光晕大小/拖尾方向 (相对 64px 基准 ×s)
    float coreSize, glowSize;
    float trailAngle;
    float trailLen;
    switch(variant){
        case 0: coreSize=2.5f*s; glowSize=8*s; trailAngle=-1.57f; trailLen=14*s; break;
        case 1: coreSize=2.0f*s; glowSize=6*s; trailAngle=-1.2f; trailLen=10*s; break;
        case 2: coreSize=3.0f*s; glowSize=10*s;trailAngle=-2.0f; trailLen=16*s; break;
        case 3: coreSize=2.2f*s; glowSize=7*s; trailAngle= 1.57f; trailLen=12*s; break;
        case 4: coreSize=1.8f*s; glowSize=5*s; trailAngle=-0.8f; trailLen=18*s; break;
        case 5: coreSize=2.8f*s; glowSize=9*s; trailAngle= 2.4f; trailLen= 8*s; break;
        case 6: coreSize=2.0f*s; glowSize=8*s; trailAngle=-1.8f; trailLen=20*s; break;
        case 7: coreSize=3.2f*s; glowSize=11*s;trailAngle=-1.0f; trailLen=15*s; break;
        case 8: coreSize=1.5f*s; glowSize=4*s; trailAngle= 2.0f; trailLen=22*s; break;
        default:coreSize=2.5f*s; glowSize=8*s; trailAngle=-1.4f; trailLen=13*s; break;
    }

    for(int y=0;y<sz;y++)for(int x=0;x<sz;x++){
        float dx=x-cx, dy=y-cy; float r=sqrtf(dx*dx+dy*dy);
        float core = clamp01(1.0f - r/coreSize);
        float glow = clamp01(1.0f - r/glowSize);
        float alpha = std::max(core, glow*0.4f);
        float tdx=cosf(trailAngle), tdy=sinf(trailAngle);
        float proj = dx*tdx + dy*tdy;
        if(proj > 0.0f && proj < trailLen){
            float perp = fabsf(dx*(-tdy) + dy*tdx);
            float trailAlpha = clamp01(1.0f - proj/trailLen) * clamp01(1.0f - perp/(2.5f*s)) * 0.7f;
            alpha = std::max(alpha, trailAlpha);
        }
        if(alpha < 0.02f) continue;
        uint8_t*p=&t.data[(y*sz+x)*4];
        p[0]=(uint8_t)std::min(255.0f, R);
        p[1]=(uint8_t)std::min(255.0f, G);
        p[2]=(uint8_t)std::min(255.0f, B);
        p[3]=(uint8_t)(255*alpha);
    }
    return t;
}

// ============================================================================
// 冰雹变体 — 10种不同形态
// ============================================================================
Texture generateHailVariant(int variant, uint32_t seed) {
    // 冰雹=不规则冰球/冰块: 噪声扰动的球体, 有冰的高光和裂纹纹理
    const int sz=256;
    const float s = sz / 64.0f;
    Texture t=makeTex(sz,sz);
    PerlinNoise2D perlin(seed+variant*43);
    PerlinNoise2D perlin2(seed+variant*43+60);
    float cx=sz*0.5f, cy=sz*0.5f;

    // 不同变体: 大小/扁度/表面粗糙度 (半径相对 64px ×s)
    float radius, squashX, squashY, roughness;
    switch(variant){
        case 0: radius=20*s; squashX=1.0f; squashY=1.0f; roughness=0.08f; break;
        case 1: radius=22*s; squashX=0.8f; squashY=1.0f; roughness=0.10f; break;
        case 2: radius=18*s; squashX=1.0f; squashY=0.85f;roughness=0.15f; break;
        case 3: radius=21*s; squashX=0.9f; squashY=1.1f; roughness=0.12f; break;
        case 4: radius=24*s; squashX=1.0f; squashY=1.0f; roughness=0.18f; break;
        case 5: radius=16*s; squashX=1.0f; squashY=1.0f; roughness=0.06f; break;
        case 6: radius=25*s; squashX=0.85f;squashY=0.9f; roughness=0.14f; break;
        case 7: radius=14*s; squashX=1.0f; squashY=1.0f; roughness=0.07f; break;
        case 8: radius=19*s; squashX=0.95f;squashY=0.95f;roughness=0.20f; break;
        case 9: radius=23*s; squashX=0.75f;squashY=1.0f; roughness=0.13f; break;
    }

    for(int y=0;y<sz;y++)for(int x=0;x<sz;x++){
        float dx=(x-cx), dy=(y-cy);
        // 归一化坐标用噪声扰动球面
        float nx=dx/sz, ny=dy/sz;
        // 噪声扰动半径 (让球面凹凸不平)
        float bump = perlin.noise(nx*5.0f, ny*5.0f) * roughness;
        float bump2 = perlin2.noise(nx*10.0f, ny*10.0f) * roughness * 0.5f;
        float ax = dx/(radius*squashX + bump*radius);
        float ay = dy/(radius*squashY + bump2*radius);
        float dist = sqrtf(ax*ax + ay*ay);
        float alpha = clamp01(1.0f - dist);
        if(alpha < 0.01f) continue;

        // 冰的高光: 左上方有亮反射
        float hl = clamp01(1.0f - fabsf(dx*0.6f+dy*0.4f)/12.0f) * 0.4f;
        // 表面裂纹纹理
        float crack = turbulence2D(perlin2, nx*8.0f, ny*8.0f, 3);
        float crackDark = (crack > 0.6f) ? 0.2f : 0.0f;
        // 冰色: 浅蓝白
        float Rv = clamp01((220.0f+hl*35.0f-crackDark*40.0f)/255.0f) * alpha;
        float Gv = clamp01((235.0f+hl*20.0f-crackDark*35.0f)/255.0f) * alpha;
        float Bv = clamp01((255.0f-crackDark*20.0f)/255.0f) * alpha;
        uint8_t*p=&t.data[(y*sz+x)*4];
        p[0]=(uint8_t)(Rv*255);
        p[1]=(uint8_t)(Gv*255);
        p[2]=(uint8_t)(Bv*255);
        p[3]=(uint8_t)(255*alpha);
    }
    return t;
}

} // namespace ptex
