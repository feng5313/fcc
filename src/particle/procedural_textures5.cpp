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
static float clampf(float v, float lo, float hi){ return v<lo?lo:(v>hi?hi:v); }
static float smoothstepT(float t) { t = clampf(t, 0.0f, 1.0f); return t * t * (3 - 2 * t); }
static float smoothstepT(float a, float b, float x) { float t = clampf((x - a) / (b - a + 1e-6f), 0.0f, 1.0f); return t * t * (3 - 2 * t); }
static float mixf(float a, float b, float t) { return a * (1.0f - t) + b * t; }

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
// 贝塞尔曲线评估 (7控制点, 6阶)
// 控制点由Python曲线拟合从真实昆虫照片提取
// ============================================================================
static float bezier7(float t, float c0, float c1, float c2, float c3, float c4, float c5, float c6) {
    float u = 1.0f - t;
    float u2=u*u, u3=u2*u, t2=t*t, t3=t2*t;
    float u4=u3*u, u5=u4*u, t4=t3*t, t5=t4*t;
    float u6=u5*u, t6=t5*t;
    return c0*u6 + 6.0f*c1*u5*t + 15.0f*c2*u4*t2 + 20.0f*c3*u3*t3
         + 15.0f*c4*u2*t4 + 6.0f*c5*u*t5 + c6*t6;
}

// 通用形状函数: 中心线+半宽
static float wingShapeFromFit(float ux, float uy,
    float c0, float c1, float c2, float c3, float c4, float c5, float c6,
    float w0, float w1, float w2, float w3, float w4, float w5, float w6
) {
    if (ux < 0 || ux > 1) return 0;
    float ctr = bezier7(ux, c0,c1,c2,c3,c4,c5,c6);
    float hw  = bezier7(ux, w0,w1,w2,w3,w4,w5,w6);
    hw = std::max(hw, 0.002f);
    hw = std::min(hw, 0.46f);
    float d = (uy - ctr) / hw;
    if (fabsf(d) > 1) return 0;
    return sqrtf(1 - d*d);
}

// ============================================================================
// 每种昆虫独立的翅膀轮廓函数: 返回alpha [0,1]
// ux: 0=翅根 1=翅尖, uy: 0=后缘 1=前缘
// 控制点数据来源: fit_wing_curves_v4.py 从真实昆虫照片贝塞尔曲线拟合
// ============================================================================

// 闪蝶 (variant 0): 参照闪蝶.jpeg — 大圆翅, 宽阔
static float shapeMorpho(float ux, float uy) {
    return wingShapeFromFit(ux, uy,
        0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f,
        0.02f, 0.38f, 0.44f, 0.43f, 0.42f, 0.40f, 0.18f);
}

// 凤蝶 (variant 1): 参照凤蝶.jpeg — 三角翅+尾突
static float shapeSwallowtail(float ux, float uy) {
    float base = wingShapeFromFit(ux, uy,
        0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f,
        0.02f, 0.32f, 0.34f, 0.30f, 0.24f, 0.18f, 0.08f);
    // 尾突: 后翅末端细长突出
    float tail = 0;
    if (ux > 0.75f && uy < 0.25f) {
        float td = fabsf(uy - 0.12f);
        float tw = 0.04f * (1.0f - (ux-0.75f)/0.25f*0.5f);
        if (td < tw) tail = sqrtf(1-(td/tw)*(td/tw)) * 0.5f;
    }
    return std::max(base, tail);
}

// 粉蝶 (variant 2): 参照粉蝶.png — 圆三角翅
static float shapePierid(float ux, float uy) {
    return wingShapeFromFit(ux, uy,
        0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f,
        0.02f, 0.34f, 0.36f, 0.34f, 0.30f, 0.24f, 0.12f);
}

// 斑蝶 (variant 3): 参照斑蝶.jpeg — 宽翅, 翅尖略尖
static float shapeMonarch(float ux, float uy) {
    return wingShapeFromFit(ux, uy,
        0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f,
        0.02f, 0.36f, 0.40f, 0.38f, 0.34f, 0.26f, 0.12f);
}

// 蜜蜂 (variant 4): 参照蜜蜂.jpeg — 短小窄翅
static float shapeBee(float ux, float uy) {
    return wingShapeFromFit(ux, uy,
        0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f,
        0.02f, 0.28f, 0.26f, 0.20f, 0.16f, 0.12f, 0.05f);
}

// 甲虫鞘翅 (variant 5): 椭圆, 前端宽后端收
static float shapeBeetle(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f*0.85f) * 0.30f; // v10: 限制宽度
    if (ux < 0.08f) w *= ux/0.08f * 0.5f + 0.5f;
    float d = (uy-0.5f) / (w + 1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d*0.95f);
}

// 蜻蜓 (variant 6): 细长窄翅
static float shapeDragonfly(float ux, float uy) {
    return wingShapeFromFit(ux, uy,
        0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f, 0.50f,
        0.02f, 0.16f, 0.18f, 0.15f, 0.12f, 0.10f, 0.05f);
}

// 豆娘 (variant 7): 比蜻蜓更细
static float shapeDamselfly(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f*0.95f) * 0.10f;
    float d = (uy-0.5f) / (w + 1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d);
}

// 炫彩发光蝶 (variant 8): 大翅
static float shapeFantasy(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f) * (1-ux*0.18f);
    w *= 0.36f; // v10: 限制宽度
    float ctr = 0.5f + ux*0.04f;
    float d = (uy-ctr)/(w+1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d);
}

// 小精灵 (variant 9): 翅膀分叉
static float shapePixie(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f) * 0.32f;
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
// 翅脉函数 v9: 有机弯曲翅脉系统
// 关键改进: 纵脉用噪声扰动弯曲, 横脉随机位置, 粗细随位置变化
// ============================================================================
static float wingVeins(float ux, float uy, const NP& np, float density, float thickness) {
    if (ux < 0.01f) return 0;
    float vi = 0;
    float thickMain = thickness * 1.6f;
    float thickMed  = thickness * 0.7f;
    float thin      = thickness * 0.35f;

    // === 中室 discal cell ===
    float cellX0 = 0.06f + np.r01(2,2)*0.02f, cellX1 = 0.38f + np.r02(2,2)*0.03f;
    float cellY0 = 0.40f, cellY1 = 0.60f;
    if (ux > cellX0 && ux < cellX1) {
        // 上下边带噪声弯曲
        float cellTopY = cellY1 + sinf(ux*12.0f) * 0.008f;
        float cellBotY = cellY0 + sinf(ux*9.0f+1.5f) * 0.008f;
        float dT = fabsf(uy - cellTopY), dB = fabsf(uy - cellBotY);
        if (dT < thickMain) vi = std::max(vi, 1.0f - dT / thickMain);
        if (dB < thickMain) vi = std::max(vi, 1.0f - dB / thickMain);
    }
    // 中室端脉
    float dEnd = fabsf(ux - cellX1);
    if (dEnd < thickMed && uy > cellY0 && uy < cellY1)
        vi = std::max(vi, 1.0f - dEnd / thickMed);

    // === 第一段: 从翅根到中室 (4-5条粗主脉, 带噪声弯曲) ===
    int nSeg1 = 4;
    for (int k = 0; k < nSeg1; k++) {
        float frac = (float)k / (float)(nSeg1 - 1);
        float rootY = 0.50f + (frac - 0.5f) * 0.12f;
        float tipY = cellY0 + 0.02f + frac * (cellY1 - cellY0 - 0.04f);
        // 噪声弯曲 (每条脉不同弯曲方向和幅度)
        float bend = (np.r01(k+1, 3) - 0.5f) * 0.08f;
        float ctrlY = mixf(rootY, tipY, 0.45f) + bend;
        float t = clampf(ux / cellX0, 0, 1);
        if (t > 1.0f) continue;
        float omt = 1.0f - t;
        float veinY = omt*omt*rootY + 2.0f*omt*t*ctrlY + t*t*tipY;
        // 添加沿脉方向的微抖动
        veinY += sinf(ux * 30.0f + k * 2.1f) * 0.004f;
        float d = fabsf(uy - veinY);
        float w = thickMain * (1.0f - t * 0.20f);
        if (d < w) vi = std::max(vi, 1.0f - d / w);
    }

    // === 第二段: 从中室辐射到翅缘 (纵脉, 大幅弯曲+噪声) ===
    int nSeg2 = 5 + (int)(density * 1.0f);
    if (nSeg2 > 14) nSeg2 = 14;
    for (int k = 0; k < nSeg2; k++) {
        float frac = (float)k / (float)(nSeg2 - 1);
        float startY = cellY0 + frac * (cellY1 - cellY0);
        float tipY = 0.03f + frac * 0.94f;
        // 弯曲: 每条脉独立弯曲参数 (用noise采样)
        float bendAmt = 0.04f + 0.06f * np.r01(k+2, k+1);
        float bendDir = (frac > 0.5f ? 1.0f : -1.0f) * (np.r02(k+1, k+2) > 0.5f ? 1.0f : -1.0f);
        float ctrlY = mixf(startY, tipY, 0.5f) + bendAmt * bendDir;
        float ctrlY2 = mixf(startY, tipY, 0.8f) - bendAmt * bendDir * 0.5f;
        float t = clampf((ux - cellX1) / (1.0f - cellX1), 0, 1);
        if (t < 0.001f) continue;
        // 3次贝塞尔(4控制点) = 更自然的弯曲
        float omt = 1.0f - t;
        float veinY = omt*omt*omt*startY + 3.0f*omt*omt*t*ctrlY 
                    + 3.0f*omt*t*t*ctrlY2 + t*t*t*tipY;
        // 沿脉方向的高频微抖动
        veinY += sinf(ux * 40.0f + k * 3.7f) * 0.003f;
        float d = fabsf(uy - veinY);
        // 粗细随位置变化: 翅根粗→翅尖细
        float w = thickMed * (1.0f - t * 0.55f) * (0.8f + 0.2f * np.r01(k+3, k+1));
        if (d < w) vi = std::max(vi, 1.0f - d / w);
    }

    // === 横脉: 随机位置+弯曲连接 ===
    if (ux > cellX1) {
        float t = clampf((ux - cellX1) / (1.0f - cellX1), 0, 1);
        int nCross = (int)(density * 1.5f);
        if (nCross > 8) nCross = 8;
        for (int kc = 0; kc <= nCross; kc++) {
            // 不等间距: 用噪声决定位置
            float crossFrac = (float)kc / (nCross + 1);
            crossFrac += (np.r01(kc+5, kc+3) - 0.5f) * 0.06f;
            float crossX = cellX1 + crossFrac * (1.0f - cellX1) * 0.92f;
            float dx = fabsf(ux - crossX);
            float cw = thin * (1.0f - crossFrac * 0.15f);
            if (dx < cw && t > 0.01f && uy > 0.05f && uy < 0.92f) {
                float crossStrength = (1.0f - dx / cw) * 0.35f;
                vi = std::max(vi, crossStrength);
            }
        }
    }

    // === 前缘脉 Costa ===
    if (ux > 0.01f) {
        float costaY = 0.92f + sinf(ux*8.0f)*0.006f;
        float d = fabsf(uy - costaY);
        float w = thickMain * (1.0f - ux * 0.10f);
        if (d < w) vi = std::max(vi, (1.0f - d / w) * 0.80f);
    }

    return vi;
}

// ============================================================================
// Voronoi翅脉网格: 用于膜翅类(蜻蜓/蜜蜂/豆娘)
// 真实蜻蜓翅脉: 不规则多边形网格, 类似Voronoi图
// 返回: 翅脉强度 [0,1]
// ============================================================================
static float voronoiVeins(float ux, float uy, const NP& np, float density, float edgeWidth, uint32_t seed) {
    if (ux < 0.01f) return 0;
    // 使用voronoi2D: edge=f2-f1 越小 = 越靠近两个细胞的边界 = 翅脉
    VoronoiResult vor = voronoi2D(ux, uy, density, seed);
    // 翅脉: edge < edgeWidth 的区域
    float veinMask = 1.0f - smoothstepT(0.0f, edgeWidth, vor.edge);
    // 翅尖处翅脉渐细
    veinMask *= (1.0f - ux * 0.20f);
    // 翅根处稍粗
    if (ux < 0.1f) veinMask = std::max(veinMask, 0.3f);
    return clampf(veinMask, 0.0f, 1.0f);
}

// ============================================================================
// 鳞片微纹理 v10: 纯有机噪声, 无可见网格
// 3层Perlin叠加 + 像素级颗粒 = 天鹅绒/粉末质感
// ============================================================================
static float scaleTexture(float ux, float uy, const NP& np) {
    // === 多层Perlin噪声 (不同频率模拟鳞片排列) ===
    float n1 = np.r01(12, 10) * 0.08f;
    float n2 = np.r02(25, 20) * 0.05f;
    float n3 = np.r03(50, 40) * 0.03f;
    // === 像素级颗粒 (模拟单个鳞片的亮度差异) ===
    uint32_t h = (uint32_t)(np.px * 374761393u + np.py * 668265263u);
    h = (h ^ (h >> 13)) * 1274126177u;
    float grain = (float)(h & 0xFF) / 255.0f * 0.04f;
    // === 细密纹理 (模拟鳞片排列方向性) ===
    float fineNoise = np.r01(80, 60) * 0.03f - 0.015f;
    float result = 0.95f + (n1 + n2 + n3 - 0.08f) + grain + fineNoise;
    return clampf(result, 0.85f, 1.15f);
}

// ============================================================================
// 主生成函数
// ============================================================================
Texture generateInsectVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    const int sz = 1024;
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
            // 物种着色 v8 — 参照真实照片wingtex提取对比修正
            // ================================================================
            if (variant == 0) { // ── 闪蝶 v10d ──
                // 真实闪蝶: 大面积高亮金属蓝, 窄黑边, 翅基深褐色, 弱翅脉
                float edge = 1.0f - wingD;
                // 黑边: 从边缘15%开始 (清晰可见)
                float rim = smoothstepT(0.85f, 1.0f, edge);
                // 翅基深褐渐变
                float basalDist = sqrtf(ux*ux + (uy-0.5f)*(uy-0.5f)*0.5f);
                float basalMask = 1.0f - smoothstepT(0.08f, 0.22f, basalDist);
                // 结构色蓝
                float blueHue = 200.0f - ux * 8.0f + np.r01(5,4) * 5.0f;
                float blueV = 0.85f + wingD * 0.13f + ux * 0.04f;
                float blueS = 0.92f - basalMask * 0.30f;
                hsv2rgb(blueHue, blueS, blueV, r, g, b);
                // 鳞片质感
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 翅基深褐→蓝过渡
                r = mixf(r, 0.10f, basalMask * 0.80f);
                g = mixf(g, 0.14f, basalMask * 0.80f);
                b = mixf(b, 0.12f, basalMask * 0.75f);
                // 黑边 (宽且清晰!)
                r = mixf(r, 0.02f, rim * 0.97f);
                g = mixf(g, 0.02f, rim * 0.97f);
                b = mixf(b, 0.04f, rim * 0.94f);
                // 翅脉: 粗且可见
                float v = wingVeins(ux, uy, np, 0.8f, 0.018f);
                r = mixf(r, 0.03f, v * 0.70f);
                g = mixf(g, 0.03f, v * 0.70f);
                b = mixf(b, 0.06f, v * 0.60f);
                a *= 0.97f;

            } else if (variant == 1) { // ── 凤蝶 v10d ──
                // 真实凤蝶: 黑底40% + 亮蓝沿翅脉, 宽黑边, 粗黑翅脉
                float edge = 1.0f - wingD;
                float rim = smoothstepT(0.50f, 0.90f, edge);
                // 蓝色区域
                float blueArea = smoothstepT(0.06f, 0.18f, wingD);
                float blueV = 0.58f + wingD * 0.30f + np.r02(3,3) * 0.05f;
                float br2, bg2, bb2;
                hsv2rgb(218.0f + np.r01(4,4)*8.0f, 0.88f, blueV, br2, bg2, bb2);
                r = mixf(0.04f, br2, blueArea);
                g = mixf(0.04f, bg2, blueArea);
                b = mixf(0.08f, bb2, blueArea);
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 翅脉: 极粗黑
                float v = wingVeins(ux, uy, np, 1.2f, 0.020f);
                r = mixf(r, 0.02f, v * 0.92f);
                g = mixf(g, 0.02f, v * 0.92f);
                b = mixf(b, 0.04f, v * 0.92f);
                // 宽黑边
                r = mixf(r, 0.03f, rim * 0.93f);
                g = mixf(g, 0.03f, rim * 0.93f);
                b = mixf(b, 0.05f, rim * 0.90f);
                if (ux < 0.06f) {
                    float rd = smoothstepT(0.0f, 0.06f, ux);
                    r *= 0.15f + rd * 0.85f; g *= 0.15f + rd * 0.85f; b *= 0.20f + rd * 0.80f;
                }
                a *= 0.96f;

            } else if (variant == 2) { // ── 粉蝶 v10 ──
                // 真实粉蝶: 柠檬黄底色, 前翅顶角大黑斑, 中室黑点, 翅脉淡黄
                float wn = np.r01(4, 4) * 0.04f;
                hsv2rgb(52.0f + np.r01(3,3)*4.0f, 0.50f + wn, 0.93f, r, g, b);
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 前翅顶角大三角黑斑 (更明显)
                if (ux > 0.50f) {
                    float tipT = (ux - 0.50f) / 0.50f;
                    float tipUy = smoothstepT((uy - 0.30f) / 0.55f);
                    float tipMask = smoothstepT(tipT * 0.85f) * tipUy;
                    r = mixf(r, 0.06f, tipMask * 0.95f);
                    g = mixf(g, 0.05f, tipMask * 0.95f);
                    b = mixf(b, 0.02f, tipMask * 0.95f);
                }
                // 中室黑圆斑 (更大更清晰)
                float dotD = sqrtf((ux-0.50f)*(ux-0.50f)*3.0f + (uy-0.42f)*(uy-0.42f)*1.5f);
                if (dotD < 0.11f) {
                    float ds = 1.0f - smoothstepT(0.06f, 0.11f, dotD);
                    r = mixf(r, 0.08f, ds * 0.95f); g = mixf(g, 0.06f, ds * 0.95f); b = mixf(b, 0.03f, ds * 0.95f);
                }
                // 翅脉 (淡黄, 略暗)
                float v = wingVeins(ux, uy, np, 0.8f, 0.010f);
                r *= mixf(1.0f, 0.78f, v * 0.35f);
                g *= mixf(1.0f, 0.74f, v * 0.35f);
                b *= mixf(1.0f, 0.65f, v * 0.35f);
                // 外缘轻微暗化
                float rim = smoothstepT((1.0f-wingD) * 2.5f);
                r *= 1.0f - rim*0.18f; g *= 1.0f - rim*0.18f; b *= 1.0f - rim*0.12f;
                a *= 0.94f;

            } else if (variant == 3) { // ── 斑蝶 v10d ──
                // 真实斑蝶: 鲜橙, 粗黑翅脉, 宽黑边20%, 双排白点
                float orangeVar = np.r01(3, 3) * 0.03f;
                float orangeHue = 32.0f - ux * 3.0f + np.r02(4,4) * 4.0f;
                hsv2rgb(orangeHue, 0.93f, 0.96f + orangeVar, r, g, b);
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 粗黑翅脉 (极粗!)
                float v = wingVeins(ux, uy, np, 1.5f, 0.022f);
                r = mixf(r, 0.03f, v * 0.95f);
                g = mixf(g, 0.02f, v * 0.95f);
                b = mixf(b, 0.01f, v * 0.95f);
                // 宽黑边 (20%)
                float edge = 1.0f - wingD;
                float rim = smoothstepT(0.55f, 0.90f, edge);
                r = mixf(r, 0.03f, rim * 0.96f);
                g = mixf(g, 0.02f, rim * 0.96f);
                b = mixf(b, 0.01f, rim * 0.96f);
                // 白点: 在黑边区域, 沿边缘分布
                if (rim > 0.05f) {
                    float sp1 = 1.0f / 6.0f;
                    for (int row = 0; row < 2; row++) {
                        float phaseOff = (float)row * sp1 * 0.5f;
                        float ph1 = fmodf(ux + phaseOff + 0.03f, sp1);
                        float sx1 = (ph1 / sp1 - 0.5f) * 2.0f;
                        float edgeUy = 0.5f + (ux - 0.5f) * 0.3f + (float)row * 0.08f;
                        float dy = (uy - edgeUy) * 2.0f;
                        float sd1 = sqrtf(sx1*sx1*0.8f + dy*dy*0.5f);
                        if (sd1 < 0.55f + np.r01(5+row,5)*0.10f) {
                            float ss1 = smoothstepT(1.0f - sd1/0.60f) * rim;
                            r = mixf(r, 0.96f, ss1 * 0.95f);
                            g = mixf(g, 0.95f, ss1 * 0.95f);
                            b = mixf(b, 0.90f, ss1 * 0.95f);
                        }
                    }
                }
                a *= 0.97f;

            } else if (variant == 4) { // ── 蜜蜂 v10 ──
                // 真实蜜蜂翅: 半透明灰蓝色, 网状翅脉中等密度
                float irid = np.r01(5, 5);
                r = 0.82f + irid * 0.10f; g = 0.87f + irid * 0.06f; b = 0.92f;
                // Voronoi翅脉: 更清晰
                float vor = voronoiVeins(ux, uy, np, 26.0f, 0.035f, seed + variant * 97u);
                float vMain = wingVeins(ux, uy, np, 1.0f, 0.010f);
                r = mixf(r, 0.55f, vor * 0.65f);
                g = mixf(g, 0.58f, vor * 0.65f);
                b = mixf(b, 0.65f, vor * 0.60f);
                r = mixf(r, 0.35f, vMain * 0.75f);
                g = mixf(g, 0.38f, vMain * 0.75f);
                b = mixf(b, 0.45f, vMain * 0.75f);
                a *= 0.30f + wingD * 0.50f; // 根0.30→翅缘0.80

            } else if (variant == 5) { // ── 甲虫: 金属虹彩鞘翅 ──
                float hueShift = np.r01(3, 6) * 50.0f + ux * 30.0f + uy * 12.0f;
                float baseHue = 145.0f + hueShift;
                float br, bg, bb;
                hsv2rgb(baseHue, 0.72f, 0.18f + wingD * 0.25f, br, bg, bb);
                r = br; g = bg; b = bb;
                float metalBand = pow(1.0f - fabsf(uy - 0.5f) * 2.0f, 1.5f);
                float spec = metalBand * (0.60f + np.r02(8, 3) * 0.40f);
                r += spec * 0.32f; g += spec * 0.42f; b += spec * 0.28f;
                float grooveFreq = 14.0f;
                float groove = sinf(uy * 3.14159f * grooveFreq + ux * 0.5f) * 0.5f + 0.5f;
                float dot = pow(groove, 8.0f);
                r *= 0.65f + dot * 0.35f; g *= 0.65f + dot * 0.35f; b *= 0.65f + dot * 0.35f;
                if (ux < 0.04f) { r *= 0.12f; g *= 0.12f; b *= 0.12f; }
                a *= 0.98f;

            } else if (variant == 6) { // ── 蜻蜓 v10 ──
                // 真实蜻蜓翅: 极透明膜翅, 精细多边形翅脉, 翅痣红褐椭圆
                float irid = np.r01(4, 4);
                // 极浅的蓝白色底
                hsv2rgb(200.0f + irid * 25.0f + ux * 10.0f, 0.05f + irid * 0.04f, 0.94f, r, g, b);
                // Voronoi翅脉: 精细网格
                float vor = voronoiVeins(ux, uy, np, 20.0f + ux * 6.0f, 0.018f, seed + variant * 97u);
                r = mixf(r, 0.30f, vor * 0.60f);
                g = mixf(g, 0.26f, vor * 0.60f);
                b = mixf(b, 0.18f, vor * 0.55f);
                // 主纵脉
                float mainV = wingVeins(ux, uy, np, 0.6f, 0.005f);
                r = mixf(r, 0.22f, mainV * 0.55f);
                g = mixf(g, 0.18f, mainV * 0.55f);
                b = mixf(b, 0.12f, mainV * 0.55f);
                // 翅痣: 椭圆形 (橙红色, 位置在翅前缘2/3处)
                float pstUx = (ux - 0.70f) / 0.06f;
                float pstUy = (uy - 0.55f) / 0.025f;
                float pstD = sqrtf(pstUx*pstUx + pstUy*pstUy);
                if (pstD < 1.0f) {
                    float pstStr = 1.0f - smoothstepT(0.5f, 1.0f, pstD);
                    r = mixf(r, 0.80f, pstStr * 0.95f); g = mixf(g, 0.45f, pstStr * 0.95f); b = mixf(b, 0.15f, pstStr * 0.95f);
                }
                if (ux < 0.04f) {
                    float rd = 1.0f - ux / 0.04f;
                    r = mixf(r, 0.22f, rd * 0.30f); g = mixf(g, 0.18f, rd * 0.30f); b = mixf(b, 0.12f, rd * 0.30f);
                }
                a *= 0.12f + wingD * 0.10f;

            } else if (variant == 7) { // ── 豆娘: 更纤细透明 (Voronoi翅脉) ──
                float irid = np.r01(5, 5);
                float br4, bg4, bb4;
                hsv2rgb(215.0f + irid * 50.0f, 0.10f + irid * 0.06f, 0.90f, br4, bg4, bb4);
                r = br4; g = bg4; b = bb4;
                float vor = voronoiVeins(ux, uy, np, 30.0f, 0.030f, seed + variant * 97u);
                r = mixf(r, 0.20f, vor * 0.82f);
                g = mixf(g, 0.16f, vor * 0.82f);
                b = mixf(b, 0.13f, vor * 0.82f);
                float pstD = sqrtf((ux-0.74f)*(ux-0.74f)*2.5f + (uy-0.52f)*(uy-0.52f)*3.0f);
                if (pstD < 0.14f) {
                    float pstStr = 1.0f - smoothstepT(0.07f, 0.14f, pstD);
                    r = mixf(r, 0.20f, pstStr * 0.90f); g = mixf(g, 0.15f, pstStr * 0.90f); b = mixf(b, 0.45f, pstStr * 0.90f);
                }
                a *= 0.06f + wingD * 0.06f;

            } else if (variant == 8) { // ── 炫彩发光蝶: 彩虹+发光 ──
                float hue = 260.0f + ux * 120.0f + sinf(ux * 9.0f) * 25.0f;
                float br, bg, bb;
                hsv2rgb(hue, 0.95f, 0.60f + wingD * 0.12f, br, bg, bb);
                r = br; g = bg; b = bb;
                float sc = scaleTexture(ux, uy, np);
                r *= sc * 1.12f; g *= sc * 1.12f; b *= sc * 1.12f;
                float v = wingVeins(ux, uy, np, 0.8f, 0.012f);
                r *= mixf(1.0f, 0.40f, v * 0.40f); g *= mixf(1.0f, 0.40f, v * 0.40f); b *= mixf(1.0f, 0.40f, v * 0.40f);
                float sparkle = np.r02(20, 20);
                if (sparkle > 0.72f) { r += 0.45f; g += 0.45f; b += 0.45f; }
                float edge = 1.0f - wingD;
                r += edge * 0.10f; g += edge * 0.10f; b += edge * 0.15f;
                a *= 0.90f;

            } else if (variant == 9) { // ── 小精灵: 半透明粉紫+发光 ──
                float hue = 310.0f + ux * 40.0f + np.r01(3, 3) * 15.0f;
                float br, bg, bb;
                hsv2rgb(hue, 0.70f, 0.68f, br, bg, bb);
                r = br; g = bg; b = bb;
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                float edge = 1.0f - wingD;
                r += edge * 0.35f; g += edge * 0.12f; b += edge * 0.45f;
                float glow = np.r02(6, 6);
                r += glow * 0.15f; b += glow * 0.20f;
                if (ux > 0.4f && fabsf(uy - 0.5f) < 0.08f) { r += 0.3f; g += 0.1f; b += 0.4f; }
                a *= 0.58f;
            }

            // 边缘抗锯齿: 仅在最外缘6%处平滑, 保留黑边/翅脉等细节
            if (wingD < 0.06f) {
                float edgeFade = smoothstepT(wingD / 0.06f);
                a *= edgeFade;
            }

            if (a > 0.008f) setPx(t, px, py, r, g, b, a);
        }
    }
    return t;
}

} // namespace ptex
