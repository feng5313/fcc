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
    // v20e: 方向性鳞片纹理 — 模拟真实蝴蝶鳞片行
    // 真实鳞片: 沿翅脉方向排列成行, 像屋顶瓦片一样重叠
    // 每行宽度~3-5像素, 带微弱亮度变化
    float scaleRow = sinf(uy * 80.0f) * 0.5f + 0.5f;  // 行间距
    scaleRow = pow(scaleRow, 3.0f);  // 尖锐化: 行间暗, 行中亮
    float scaleVar = np.r01(12, 4) * 0.5f + 0.5f;  // 每个鳞片的微变化
    float result = 1.0f + (scaleRow - 0.4f) * 0.06f * scaleVar;
    return clampf(result, 0.94f, 1.06f);
}

// ============================================================================
// 主生成函数
// ============================================================================
Texture generateInsectVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    const int sz = 512;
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
            // 镜像噪声: py和sz-1-py使用相同噪声值 → 纹理关于uy=0.5对称
            int mirPy = std::min(py, sz - 1 - py);
            NP npSym{noise1, noise2, noise3, px, mirPy};
            // 对称uy: 0.5+|uy-0.5| → 上下半镜像
            float muy = fabsf(uy - 0.5f) * 2.0f; // 0=center, 1=edge

            float wingD = shapeFn(ux, uy);
            if (wingD <= 0.01f) continue;

            float r=0, g=0, b=0, a=wingD;

            // ================================================================
            // 物种着色 v8 — 参照真实照片wingtex提取对比修正
            // ================================================================
            if (variant == 0) { // ── 闪蝶 v20d: 高饱和蓝+金属光泽 ──
                // 真实闪蝶: 65%高饱和金属蓝, 15%宽深色边, 10%棕色翅基
                // 1. 翅基棕色
                float basalDist = sqrtf(ux*ux + (uy-0.5f)*(uy-0.5f)*0.5f);
                float basalMask = 1.0f - smoothstepT(0.03f, 0.20f, basalDist);
                // 2. 高饱和蓝色 (V提高, S=0.98 近全饱和)
                float n_low = np.r01(5, 5);
                float n_mid = np.r02(10, 10);
                float blueV = 0.65f + n_low * 0.15f + n_mid * 0.06f;
                blueV = clampf(blueV, 0.60f, 0.85f);
                float blueH = 208.0f + (n_mid - 0.5f) * 8.0f;
                hsv2rgb(blueH, 0.98f - basalMask * 0.10f, blueV, r, g, b);
                // 金属光泽: 中线高亮 (模拟结构色反光带)
                float midGloss = 1.0f - fabsf(uy - 0.5f) * 2.5f;
                midGloss = clampf(midGloss, 0.0f, 1.0f);
                float glossN = np.r02(6, 3) * 0.5f + 0.5f;
                r += midGloss * glossN * 0.12f;
                g += midGloss * glossN * 0.15f;
                b += midGloss * glossN * 0.18f;
                // 3. 棕色翅基
                float br3, bg3, bb3;
                hsv2rgb(28.0f, 0.60f, 0.14f, br3, bg3, bb3);
                r = mixf(r, br3, basalMask * 0.92f);
                g = mixf(g, bg3, basalMask * 0.92f);
                b = mixf(b, bb3, basalMask * 0.92f);
                // 4. 极淡翅脉
                float v = wingVeins(ux, uy, np, 0.12f, 0.003f);
                r *= mixf(1.0f, 0.90f, v * 0.20f);
                g *= mixf(1.0f, 0.87f, v * 0.20f);
                b *= mixf(1.0f, 0.84f, v * 0.20f);
                // 5. 宽深色边
                float edge2 = 1.0f - wingD;
                float rim = smoothstepT(0.42f, 0.62f, edge2);
                r = mixf(r, 0.08f, rim * 0.95f);
                g = mixf(g, 0.045f, rim * 0.95f);
                b = mixf(b, 0.025f, rim * 0.95f);
                a *= 0.96f;

            } else if (variant == 1) { // ── 凤蝶 v20a: 黑底+蓝带(大色域)+亚缘斑 ──
                // 真实凤蝶: 黑色底55%, 蓝色带40% (从翅根到55%处)
                // 1. 蓝色域: 从翅根到55%, 清晰边界
                float bandEnd = 0.55f + np.r01(5, 5) * 0.06f;
                float bandMask = smoothstepT(0.04f, 0.10f, ux) * (1.0f - smoothstepT(bandEnd - 0.04f, bandEnd, ux));
                // 大尺度蓝色变化 (低频)
                float blueNoise = np.r01(8, 8) * 0.35f + np.r02(5, 5) * 0.30f;
                float blueMask = bandMask * (0.50f + blueNoise * 0.45f);
                // 2. 黑色底色
                r = 0.08f; g = 0.06f; b = 0.09f; // v20b: 深棕黑而非纯黑
                // 3. 深蓝 (V=0.28-0.50, 更饱和更沉)
                float blueH = 218.0f + (np.r01(4,4) - 0.5f) * 10.0f;
                float blueV = 0.28f + blueNoise * 0.22f;
                float br2, bg2, bb2;
                hsv2rgb(blueH, 0.85f, blueV, br2, bg2, bb2);
                r = mixf(r, br2, blueMask);
                g = mixf(g, bg2, blueMask);
                b = mixf(b, bb2, blueMask);
                // 4. 翅脉 (清晰, 黑色)
                float v = wingVeins(ux, uy, np, 0.4f, 0.008f);
                r *= mixf(1.0f, 0.45f, v * 0.65f);
                g *= mixf(1.0f, 0.42f, v * 0.65f);
                b *= mixf(1.0f, 0.50f, v * 0.65f);
                // 5. 亚缘浅色斑 (沿外缘内侧, 淡黄白点 — 凤蝶标志)
                if (ux > bandEnd + 0.03f) {
                    float subMargY = fabsf(uy - 0.5f) * 2.0f;
                    for (int sp = 0; sp < 5; sp++) {
                        float sx = bandEnd + 0.06f + sp * 0.07f;
                        float sd = fabsf(ux - sx);
                        if (sd < 0.025f && subMargY > 0.25f) {
                            float ss = 1.0f - smoothstepT(0.012f, 0.025f, sd);
                            r = mixf(r, 0.72f, ss * 0.55f);
                            g = mixf(g, 0.70f, ss * 0.55f);
                            b = mixf(b, 0.55f, ss * 0.55f);
                        }
                    }
                }
                // 6. 宽黑边 (v20b: 深棕灰)
                float edge = 1.0f - wingD;
                float rim = smoothstepT(0.35f, 0.52f, edge);
                r = mixf(r, 0.07f, rim * 0.92f);
                g = mixf(g, 0.05f, rim * 0.92f);
                b = mixf(b, 0.06f, rim * 0.88f);
                if (ux < 0.05f) { r *= 0.3f; g *= 0.3f; b *= 0.3f; }
                a *= 0.95f;

            } else if (variant == 2) { // ── 粉蝶 v20: 淡黄+鳞片+清晰翅脉 ──
                // 真实粉蝶: 柠檬黄/淡黄底色, 前翅顶角大黑斑, 中室黑点
                // 1. 黄色底色 (多频变化: 基部偏白, 翅尖偏深)
                float yellowShift = np.r01(5, 5) * 0.04f;
                float basalW = 1.0f - smoothstepT(0.0f, 0.12f, ux);
                // v20d: 更白更亮 (真实粉蝶: 雄性近白, 雌性淡黄)
                float yellowH = 55.0f + yellowShift * 6.0f;
                float yellowS = 0.28f + yellowShift * 0.08f - basalW * 0.08f;
                float yellowV = 0.94f + basalW * 0.04f - ux * 0.04f;
                hsv2rgb(yellowH, yellowS, yellowV, r, g, b);
                // 2. 极淡鳞片纹理
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 3. 前翅顶角大黑斑 (更早开始, 更明显, 占翅尖25%)
                if (ux > 0.42f) {
                    float tipT = (ux - 0.42f) / 0.58f;
                    float tipUy = smoothstepT((uy - 0.25f) / 0.60f);
                    float tipMask = smoothstepT(tipT * 0.80f) * tipUy;
                    r = mixf(r, 0.06f, tipMask * 0.95f);
                    g = mixf(g, 0.05f, tipMask * 0.95f);
                    b = mixf(b, 0.02f, tipMask * 0.95f);
                }
                // 4. 中室黑圆斑 (更大更明显)
                float dotD = sqrtf((ux-0.45f)*(ux-0.45f)*3.0f + (uy-0.42f)*(uy-0.42f)*1.5f);
                if (dotD < 0.14f) {
                    float ds = 1.0f - smoothstepT(0.06f, 0.14f, dotD);
                    r = mixf(r, 0.08f, ds * 0.92f); g = mixf(g, 0.06f, ds * 0.92f); b = mixf(b, 0.03f, ds * 0.92f);
                }
                // 5. 翅脉 (清晰, 淡褐色)
                float v = wingVeins(ux, uy, np, 0.6f, 0.006f);
                r *= mixf(1.0f, 0.70f, v * 0.35f);
                g *= mixf(1.0f, 0.66f, v * 0.35f);
                b *= mixf(1.0f, 0.56f, v * 0.35f);
                // 6. 外缘微暗化
                float rim = smoothstepT((1.0f-wingD) * 2.5f);
                r *= 1.0f - rim*0.12f; g *= 1.0f - rim*0.12f; b *= 1.0f - rim*0.08f;
                a *= 0.93f;

            } else if (variant == 3) { // ── 斑蝶 v20: 鳞片+厚翅脉+宽黑边+白点 ──
                // 真实斑蝶: 鲜橙底60%, 黑放射翅脉30%, 宽黑边, 双排边缘白点
                // 1. 橙色底色: 大尺度色域变化
                float orangeN1 = np.r01(4, 4) * 0.05f;
                float orangeN2 = np.r02(9, 9) * 0.03f;
                float orangeHue = 32.0f - ux * 2.5f + orangeN1 * 4.0f;
                float orangeV = 0.88f + orangeN2 * 0.08f - (1.0f-wingD)*0.10f;
                float orangeS = 0.88f - orangeN1 * 0.06f;
                hsv2rgb(orangeHue, orangeS, orangeV, r, g, b);
                // 2. 极淡鳞片纹理
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 3. 粗黑放射翅脉: 7条 (斑蝶标志 — 必须清晰可见!)
                {
                    float veinAlpha = 0.0f;
                    int nVeins = 7;
                    for (int k = 0; k < nVeins; k++) {
                        float frac = (float)k / (float)(nVeins - 1);
                        float tipY = 0.05f + frac * 0.90f;
                        float dy = tipY - 0.50f;
                        float px2 = ux - 0.02f;
                        float py2 = uy - 0.50f;
                        float len = sqrtf(0.98f*0.98f + dy*dy);
                        float dirX = 0.98f / len, dirY = dy / len;
                        float proj = px2 * dirX + py2 * dirY;
                        if (proj > 0.0f && proj < len) {
                            float perp = fabsf(px2 * dirY - py2 * dirX);
                            float thickness = 0.014f + 0.012f * (1.0f - proj / len);
                            if (perp < thickness)
                                veinAlpha = std::max(veinAlpha, 1.0f - perp / thickness);
                        }
                    }
                    // 中室 (粗框)
                    if (ux > 0.05f && ux < 0.35f) {
                        float cellTop = 0.65f, cellBot = 0.35f;
                        float dT = fabsf(uy - cellTop), dB = fabsf(uy - cellBot);
                        if (dT < 0.026f) veinAlpha = std::max(veinAlpha, 1.0f - dT / 0.026f);
                        if (dB < 0.026f) veinAlpha = std::max(veinAlpha, 1.0f - dB / 0.026f);
                    }
                    if (fabsf(ux - 0.35f) < 0.022f && uy > 0.35f && uy < 0.65f)
                        veinAlpha = std::max(veinAlpha, 1.0f - fabsf(ux - 0.35f) / 0.022f);
                    // v20b: 翅脉深棕 (非纯黑, 在黑底可见)
                    r = mixf(r, 0.06f, veinAlpha * 0.95f);
                    g = mixf(g, 0.035f, veinAlpha * 0.95f);
                    b = mixf(b, 0.020f, veinAlpha * 0.95f);
                }
                // 4. 宽边 (v20b: 深棕灰而非纯黑)
                float edgeDist = 1.0f - wingD;
                float rim = smoothstepT(0.38f, 0.55f, edgeDist);
                r = mixf(r, 0.08f, rim * 0.95f);
                g = mixf(g, 0.045f, rim * 0.95f);
                b = mixf(b, 0.025f, rim * 0.95f);
                // 5. 白点: 大而清晰, 沿黑边内侧双排 (斑蝶标志!)
                {
                    const float spots[8][3] = {
                        {0.12f, 0.80f, 0.20f},
                        {0.25f, 0.82f, 0.18f},
                        {0.38f, 0.80f, 0.20f},
                        {0.50f, 0.76f, 0.24f},
                        {0.62f, 0.70f, 0.30f},
                        {0.74f, 0.62f, 0.38f},
                        {0.85f, 0.55f, 0.45f},
                        {0.93f, 0.51f, 0.49f},
                    };
                    for (int sp = 0; sp < 8; sp++) {
                        float dx = ux - spots[sp][0];
                        float dy = uy - spots[sp][1];
                        float sd = sqrtf(dx*dx + dy*dy);
                        if (sd < 0.035f && rim > 0.08f) {
                            float ss = 1.0f - smoothstepT(0.012f, 0.035f, sd);
                            r = mixf(r, 0.92f, ss * 0.92f);
                            g = mixf(g, 0.90f, ss * 0.92f);
                            b = mixf(b, 0.85f, ss * 0.92f);
                        }
                        dy = uy - spots[sp][2];
                        sd = sqrtf(dx*dx + dy*dy);
                        if (sd < 0.035f && rim > 0.08f) {
                            float ss = 1.0f - smoothstepT(0.012f, 0.035f, sd);
                            r = mixf(r, 0.92f, ss * 0.92f);
                            g = mixf(g, 0.90f, ss * 0.92f);
                            b = mixf(b, 0.85f, ss * 0.92f);
                        }
                    }
                }
                a *= 0.96f;

            } else if (variant == 4) { // ── 蜜蜂 v20: 半透明膜翅+粗voronoi翅脉 (镜像对称) ──
                float symUy = 0.5f + muy * 0.5f;
                // 翅膜底色: 半透明灰白带微黄
                float irid = npSym.r01(5, 5);
                float basalF = 1.0f - smoothstepT(0.0f, 0.08f, ux); // 翅根更不透明
                r = 0.80f + irid * 0.12f;
                g = 0.84f + irid * 0.08f;
                b = 0.90f;
                // voronoi翅脉 (蜜蜂特征: 中等密度网格)
                float vor = voronoiVeins(ux, symUy, npSym, 24.0f, 0.030f, seed + variant * 97u);
                r = mixf(r, 0.52f, vor * 0.62f);
                g = mixf(g, 0.55f, vor * 0.62f);
                b = mixf(b, 0.62f, vor * 0.58f);
                float vMain = wingVeins(ux, symUy, npSym, 0.8f, 0.008f);
                r = mixf(r, 0.35f, vMain * 0.70f);
                g = mixf(g, 0.38f, vMain * 0.70f);
                b = mixf(b, 0.45f, vMain * 0.70f);
                // 鳞片微纹理
                float sc = scaleTexture(ux, uy, npSym);
                r *= sc; g *= sc; b *= sc;
                // 透明度: 翅根0.55→翅尖0.15 (真实蜜蜂翅半透明)
                a *= (0.15f + basalF * 0.40f + wingD * 0.25f);

            } else if (variant == 5) { // ── 甲虫 v20: 金属虹彩鞘翅 (镜像对称) ──
                // 真实甲虫鞘翅: 金属色, 中线高光, 纵沟纹, 色彩沿体长变化
                // 色相: 从绿(140°)到铜紫(300°)沿翅长渐变
                float hueShift = npSym.r01(4, 7) * 40.0f + ux * 80.0f;
                float baseHue = 140.0f + hueShift;
                float br, bg, bb;
                hsv2rgb(baseHue, 0.68f, 0.15f + wingD * 0.28f, br, bg, bb);
                r = br; g = bg; b = bb;
                // 中线高光带 (鞘翅脊线)
                float metalBand = pow(1.0f - muy, 1.8f);
                float spec = metalBand * (0.55f + npSym.r02(10, 4) * 0.45f);
                r += spec * 0.35f; g += spec * 0.45f; b += spec * 0.25f;
                // 纵沟纹 (鞘翅行间刻点)
                float grooveFreq = 16.0f;
                float groove = sinf((1.0f - muy) * 3.14159f * grooveFreq + ux * 0.8f) * 0.5f + 0.5f;
                float dotp = pow(groove, 6.0f);
                r *= 0.60f + dotp * 0.40f; g *= 0.60f + dotp * 0.40f; b *= 0.60f + dotp * 0.40f;
                // 鳞片微纹理
                float sc2 = scaleTexture(ux, uy, npSym);
                r *= sc2; g *= sc2; b *= sc2;
                if (ux < 0.04f) { r *= 0.10f; g *= 0.10f; b *= 0.10f; }
                a *= 0.98f;

            } else if (variant == 6) { // ── 蜻蜓 v20: 精细多边形翅脉+翅痣 (镜像对称) ──
                // 真实蜻蜓翅: 玻璃般透明, 精细多边形网格翅脉, 翅痣橙红
                float symUy = 0.5f + muy * 0.5f;
                // 翅膜底色: 极淡的虹彩白
                float irid = npSym.r01(4, 4);
                hsv2rgb(195.0f + irid * 30.0f + ux * 15.0f, 0.04f + irid * 0.05f, 0.92f, r, g, b);
                // 密集voronoi翅脉 (蜻蜓特征: 极精细的多边形网格)
                float vor = voronoiVeins(ux, symUy, npSym, 22.0f + ux * 8.0f, 0.012f, seed + variant * 97u);
                r = mixf(r, 0.28f, vor * 0.60f);
                g = mixf(g, 0.25f, vor * 0.60f);
                b = mixf(b, 0.18f, vor * 0.55f);
                // 主翅脉
                float mainV = wingVeins(ux, symUy, npSym, 0.5f, 0.003f);
                r = mixf(r, 0.20f, mainV * 0.50f);
                g = mixf(g, 0.17f, mainV * 0.50f);
                b = mixf(b, 0.12f, mainV * 0.50f);
                // 翅痣: 椭圆形 (橙红色, 前缘3/4处) — 蜻蜓标志
                float pstD = sqrtf((ux-0.72f)*(ux-0.72f)/0.004f + (muy-0.08f)*(muy-0.08f)/0.003f);
                if (pstD < 1.0f && uy > 0.5f) {
                    float pstStr = 1.0f - smoothstepT(0.4f, 1.0f, pstD);
                    r = mixf(r, 0.72f, pstStr * 0.95f);
                    g = mixf(g, 0.38f, pstStr * 0.95f);
                    b = mixf(b, 0.10f, pstStr * 0.95f);
                }
                // 翅根渐暗
                if (ux < 0.05f) {
                    float rd = 1.0f - ux / 0.05f;
                    r = mixf(r, 0.20f, rd * 0.30f);
                    g = mixf(g, 0.17f, rd * 0.30f);
                    b = mixf(b, 0.12f, rd * 0.30f);
                }
                // v20: 提高alpha (之前0.06+0.07太低导致翅膀几乎不可见)
                a *= 0.12f + wingD * 0.13f;

            } else if (variant == 7) { // ── 豆娘 v20: 更纤细+密翅脉 (镜像对称) ──
                float symUy = 0.5f + muy * 0.5f;
                float irid = npSym.r01(5, 5);
                float br4, bg4, bb4;
                hsv2rgb(210.0f + irid * 50.0f, 0.08f + irid * 0.05f, 0.88f, br4, bg4, bb4);
                r = br4; g = bg4; b = bb4;
                // 密集voronoi翅脉
                float vor = voronoiVeins(ux, symUy, npSym, 30.0f, 0.016f, seed + variant * 97u);
                r = mixf(r, 0.22f, vor * 0.75f);
                g = mixf(g, 0.18f, vor * 0.75f);
                b = mixf(b, 0.14f, vor * 0.75f);
                // 翅痣 (豆娘: 更大更明显)
                float pstD = sqrtf((ux-0.74f)*(ux-0.74f)*2.5f + (muy-0.04f)*(muy-0.04f)*3.0f);
                if (pstD < 0.14f && uy > 0.5f) {
                    float pstStr = 1.0f - smoothstepT(0.06f, 0.14f, pstD);
                    r = mixf(r, 0.20f, pstStr * 0.88f);
                    g = mixf(g, 0.15f, pstStr * 0.88f);
                    b = mixf(b, 0.42f, pstStr * 0.88f);
                }
                // v20: 提高alpha
                a *= 0.08f + wingD * 0.10f;

            } else if (variant == 8) { // ── 炫彩发光蝶 v20: 彩虹流动+发光鳞片 (镜像对称) ──
                float symUy = 0.5f + muy * 0.5f;
                // 彩虹色相沿翅长流动
                float hue = 260.0f + ux * 120.0f + sinf(ux * 9.0f) * 25.0f;
                float br, bg, bb;
                hsv2rgb(hue, 0.95f, 0.55f + wingD * 0.15f, br, bg, bb);
                r = br; g = bg; b = bb;
                // 鳞片纹理 (增强发光感)
                float sc = scaleTexture(ux, uy, npSym);
                r *= sc * 1.15f; g *= sc * 1.15f; b *= sc * 1.15f;
                // 翅脉
                float v = wingVeins(ux, symUy, npSym, 0.7f, 0.010f);
                r *= mixf(1.0f, 0.42f, v * 0.40f); g *= mixf(1.0f, 0.42f, v * 0.40f); b *= mixf(1.0f, 0.42f, v * 0.40f);
                // 高频闪光斑点
                float sparkle = npSym.r02(18, 18);
                if (sparkle > 0.68f) { r += 0.50f; g += 0.50f; b += 0.50f; }
                float sparkle2 = npSym.r01(30, 30);
                if (sparkle2 > 0.75f) { r += 0.35f; g += 0.30f; b += 0.40f; }
                // 翅缘发光
                float edge = 1.0f - wingD;
                r += edge * 0.12f; g += edge * 0.12f; b += edge * 0.18f;
                a *= 0.88f;

            } else if (variant == 9) { // ── 小精灵 v20: 瓣状翅+柔和光晕 (镜像对称) ──
                float symUy = 0.5f + muy * 0.5f;
                float hue = 310.0f + ux * 40.0f + npSym.r01(3, 3) * 15.0f;
                float br, bg, bb;
                hsv2rgb(hue, 0.68f, 0.65f, br, bg, bb);
                r = br; g = bg; b = bb;
                float sc = scaleTexture(ux, uy, npSym);
                r *= sc * 1.10f; g *= sc * 1.10f; b *= sc * 1.10f;
                // 翅缘发光 (紫色+粉色)
                float edge = 1.0f - wingD;
                r += edge * 0.38f; g += edge * 0.15f; b += edge * 0.48f;
                // 柔和光斑
                float glow = npSym.r02(6, 6);
                r += glow * 0.18f; b += glow * 0.25f;
                // 翅尖闪光
                if (ux > 0.4f && muy < 0.16f) { r += 0.35f; g += 0.12f; b += 0.45f; }
                a *= 0.55f;
            }

            // v20e: 有机边缘 — 噪声扰动产生不规则翅缘 + 更宽的渐变区
            if (wingD < 0.08f) {
                float edgeNoise = np.r01(20, 20) * 0.3f + np.r02(40, 40) * 0.2f;
                float edgeThresh = 0.03f + edgeNoise * 0.05f;
                float edgeFade = smoothstepT(wingD / (edgeThresh + 0.02f));
                a *= edgeFade;
            }

            if (a > 0.008f) setPx(t, px, py, r, g, b, a);
        }
    }
    return t;
}

} // namespace ptex
