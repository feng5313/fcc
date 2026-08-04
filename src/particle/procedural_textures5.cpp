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

// 通用形状函数: 从拟合的ctr/hw贝塞尔控制点计算翅膀覆盖度
static float wingShapeFromFit(float ux, float uy,
    float c0, float c1, float c2, float c3, float c4, float c5, float c6,  // ctr控制点
    float w0, float w1, float w2, float w3, float w4, float w5, float w6   // hw控制点
) {
    if (ux < 0 || ux > 1) return 0;
    float ctr = bezier7(ux, c0,c1,c2,c3,c4,c5,c6);
    float hw  = bezier7(ux, w0,w1,w2,w3,w4,w5,w6);
    hw = std::max(hw, 0.002f);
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
        0.494f, 0.244f, 0.369f, 0.496f, 0.496f, 0.482f, 0.506f,  // ctr
        0.001f, 0.372f, 0.454f, 0.404f, 0.458f, 0.620f, 0.395f); // hw
}

// 凤蝶 (variant 1): 参照凤蝶.jpeg — 三角翅+尾突
static float shapeSwallowtail(float ux, float uy) {
    float base = wingShapeFromFit(ux, uy,
        0.823f, 0.496f, 0.373f, 0.517f, 0.548f, 0.483f, 0.499f,  // ctr
        0.174f, 0.513f, 0.640f, 0.444f, 0.432f, 0.634f, 0.395f); // hw
    // 尾突: 后翅末端细长突出
    float tail = 0;
    if (ux > 0.75f && uy < 0.25f) {
        float td = fabsf(uy - 0.10f);
        float tw = 0.04f * (1.0f - (ux-0.75f)/0.25f*0.5f);
        if (td < tw) tail = sqrtf(1-(td/tw)*(td/tw)) * 0.5f;
    }
    return std::max(base, tail);
}

// 粉蝶 (variant 2): 参照粉蝶.png — 圆三角翅
static float shapePierid(float ux, float uy) {
    return wingShapeFromFit(ux, uy,
        0.606f, 0.503f, 0.452f, 0.486f, 0.502f, 0.512f, 0.504f,  // ctr (smoothed)
        0.298f, 0.350f, 0.380f, 0.400f, 0.420f, 0.380f, 0.250f); // hw (smoothed)
}

// 斑蝶 (variant 3): 参照斑蝶.jpeg — 宽翅, 翅尖略尖
static float shapeMonarch(float ux, float uy) {
    return wingShapeFromFit(ux, uy,
        0.672f, 0.376f, 0.486f, 0.551f, 0.498f, 0.488f, 0.501f,  // ctr
        0.240f, 0.689f, 0.523f, 0.419f, 0.501f, 0.529f, 0.489f); // hw
}

// 蜜蜂 (variant 4): 参照蜜蜂.jpeg — 短小窄翅
static float shapeBee(float ux, float uy) {
    return wingShapeFromFit(ux, uy,
        0.756f, 0.336f, 0.466f, 0.571f, 0.503f, 0.482f, 0.500f,  // ctr
        0.244f, 0.350f, 0.320f, 0.280f, 0.300f, 0.280f, 0.200f); // hw (narrower than monarch)
}

// 甲虫鞘翅 (variant 5): 椭圆, 前端宽后端收 (无参考图, 保持原逻辑)
static float shapeBeetle(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f*0.85f) * 0.34f;
    if (ux < 0.08f) w *= ux/0.08f * 0.5f + 0.5f;
    float d = (uy-0.5f) / (w + 1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d*0.95f);
}

// 蜻蜓 (variant 6): 参照蜻蜓.jpeg — 细长翅
static float shapeDragonfly(float ux, float uy) {
    return wingShapeFromFit(ux, uy,
        0.569f, 0.259f, 0.588f, 0.582f, 0.453f, 0.493f, 0.501f,  // ctr
        0.214f, 0.300f, 0.280f, 0.220f, 0.200f, 0.180f, 0.150f); // hw (narrow, elongated)
}

// 豆娘 (variant 7): 比蜻蜓更细 (无参考图, 保持原逻辑)
static float shapeDamselfly(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f*0.95f) * 0.11f;
    float d = (uy-0.5f) / (w + 1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d);
}

// 炫彩发光蝶 (variant 8): 大翅 (无参考图, 保持原逻辑)
static float shapeFantasy(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f) * (1-ux*0.18f);
    w *= 0.42f;
    float ctr = 0.5f + ux*0.04f;
    float d = (uy-ctr)/(w+1e-6f);
    if (fabsf(d)>1) return 0;
    return sqrtf(1-d*d);
}

// 小精灵 (variant 9): 翅膀分叉 (无参考图, 保持原逻辑)
static float shapePixie(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f) * 0.35f;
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
// 翅脉函数 v6: 真实昆虫网状翅脉系统
// 关键改进: 横脉不再等距垂直线, 而是在相邻纵脉之间弯曲连接形成多边形翅室
static float wingVeins(float ux, float uy, const NP& np, float density, float thickness) {
    if (ux < 0.01f) return 0;
    float vi = 0;
    float thickMain = thickness * 1.8f;
    float thickMed  = thickness * 0.8f;
    float thin      = thickness * 0.45f;

    // === 中室 discal cell ===
    float cellX0 = 0.08f, cellX1 = 0.42f;
    float cellY0 = 0.42f, cellY1 = 0.58f;
    if (ux > cellX0 && ux < cellX1 && fabsf(uy - cellY1) < thickMain)
        vi = std::max(vi, 1.0f - fabsf(uy - cellY1) / thickMain);
    if (ux > cellX0 && ux < cellX1 && fabsf(uy - cellY0) < thickMain)
        vi = std::max(vi, 1.0f - fabsf(uy - cellY0) / thickMain);
    if (fabsf(ux - cellX1) < thickMed && uy > cellY0 && uy < cellY1)
        vi = std::max(vi, 1.0f - fabsf(ux - cellX1) / thickMed);

    // === 第一段: 从翅根到中室 (4条粗主脉) ===
    int nSeg1 = 4;
    for (int k = 0; k < nSeg1; k++) {
        float frac = (float)k / (float)(nSeg1 - 1);
        float rootY = 0.50f + (frac - 0.5f) * 0.10f;
        float tipY = cellY0 + frac * (cellY1 - cellY0);
        float bend = sinf(frac * 4.0f + 0.8f) * 0.05f;
        float ctrlY = mixf(rootY, tipY, 0.4f) + bend;
        float t = clampf(ux / cellX0, 0, 1);
        if (t > 1.0f) continue;
        float omt = 1.0f - t;
        float veinY = omt*omt*rootY + 2.0f*omt*t*ctrlY + t*t*tipY;
        float d = fabsf(uy - veinY);
        float w = thickMain * (1.0f - t * 0.25f);
        if (d < w) vi = std::max(vi, 1.0f - d / w);
    }

    // === 第二段: 从中室端部辐射到翅缘的纵脉 ===
    int nSeg2 = 5 + (int)(density * 1.0f);
    if (nSeg2 > 14) nSeg2 = 14;
    // 存储每条纵脉在当前ux处的y坐标, 用于横脉计算
    float segYAtX[15];
    for (int k = 0; k < nSeg2; k++) {
        float frac = (float)k / (float)(nSeg2 - 1);
        float startY = cellY0 + frac * (cellY1 - cellY0);
        float tipY = 0.04f + frac * 0.92f;
        float bendAmt = 0.05f + 0.04f * sinf(frac * 5.5f + 1.7f);
        float bendDir = (frac > 0.5f ? 1.0f : -1.0f);
        float ctrlY = mixf(startY, tipY, 0.5f) + bendAmt * bendDir;
        float t = clampf((ux - cellX1) / (1.0f - cellX1), 0, 1);
        float omt = 1.0f - t;
        float veinY = omt*omt*startY + 2.0f*omt*t*ctrlY + t*t*tipY;
        segYAtX[k] = veinY;
        if (t > 0.001f) {
            float d = fabsf(uy - veinY);
            float w = thickMed * (1.0f - t * 0.50f);
            if (d < w) vi = std::max(vi, 1.0f - d / w);
        }
    }

    // === 横脉: 在相邻纵脉之间弯曲连接 (形成不规则多边形翅室) ===
    if (ux > cellX1) {
        float t = clampf((ux - cellX1) / (1.0f - cellX1), 0, 1);
        int nCross = (int)(density * 1.5f);
        if (nCross > 10) nCross = 10;
        for (int kc = 0; kc <= nCross; kc++) {
            float crossFrac = (float)kc / (nCross + 1);
            float crossX = cellX1 + crossFrac * (1.0f - cellX1) * 0.95f;
            // 不等间距: 添加有机偏移 (非等距)
            crossX += sinf((float)kc * 2.3f) * 0.015f;
            float dx = fabsf(ux - crossX);
            float cw = thin * (1.0f - crossFrac * 0.20f);
            if (dx < cw && t > 0.01f) {
                // 横脉不是直线, 而是在相邻纵脉之间弯曲
                float crossStrength = (1.0f - dx / cw) * 0.45f;
                // 横脉仅在相邻纵脉之间可见 (限幅到翅面内)
                if (uy > 0.06f && uy < 0.90f) {
                    vi = std::max(vi, crossStrength);
                }
            }
        }
    }

    // === 前缘脉 Costa ===
    if (ux > 0.01f) {
        float costaY = 0.92f;
        float d = fabsf(uy - costaY);
        float w = thickMain * (1.0f - ux * 0.12f);
        if (d < w) vi = std::max(vi, (1.0f - d / w) * 0.85f);
    }

    // === 亚前缘脉 Sc (略低于Costa) ===
    if (ux > 0.05f) {
        float scY = 0.80f - ux * 0.05f;
        float d = fabsf(uy - scY);
        float w = thickMed * (1.0f - ux * 0.20f);
        if (d < w) vi = std::max(vi, (1.0f - d / w) * 0.65f);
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
// 鳞片微纹理 v8: 超细腻粉末感 + 有机随机
// 真实蝴蝶翅膀在宏观照片中: 翅面呈丝绒/粉末质感, 无可见网格
// 鳞片微观排列仅在显微镜下可见, 宏观表现为微妙色彩波动
// 返回亮度乘数 [0.93, 1.07]
static float scaleTexture(float ux, float uy, const NP& np) {
    // === 超高频鳞片排列 (微观, 不可分辨为网格) ===
    float scaleRow = uy * 220.0f;
    int rowIdx = (int)floorf(scaleRow);
    float rowFrac = scaleRow - rowIdx;
    // 有机偏移: 每行随机偏移 (打破规则网格感)
    uint32_t hOff = (uint32_t)(rowIdx * 2246822519u);
    hOff = (hOff ^ (hOff >> 13)) * 1274126177u;
    float organicShift = (float)(hOff & 0xFFFF) / 65535.0f;
    float xOff = organicShift; // 0~1 随机偏移
    float scaleCol = (ux * 180.0f) + xOff;
    int colIdx = (int)floorf(scaleCol);
    float colFrac = scaleCol - colIdx;
    // 鳞片圆顶: 微弱亮度差
    float sx = colFrac - 0.5f, sy = rowFrac - 0.5f;
    float cellDist = sqrtf(sx*sx + sy*sy);
    float cellGlow = 1.0f - cellDist * 0.08f; // 极弱
    // === 多层Perlin噪声: 有机色彩波动 (模拟鳞片密度不均匀) ===
    float n1 = np.r01(15, 12) * 0.04f;  // 大尺度亮度变化
    float n2 = np.r02(30, 25) * 0.025f; // 中尺度
    float n3 = np.r03(60, 50) * 0.015f; // 小尺度
    // === 像素级颗粒 (微观粉末感) ===
    uint32_t h = (uint32_t)(np.px * 374761393u + np.py * 668265263u);
    h = (h ^ (h >> 13)) * 1274126177u;
    float grain = (float)(h & 0xFF) / 255.0f * 0.025f; // 极微弱
    // 鳞片随机亮度 (每鳞片微不同)
    uint32_t h2 = (uint32_t)(colIdx * 2654435761u + rowIdx * 40503u);
    h2 = (h2 ^ (h2 >> 16)) * 2246822519u;
    float cellVar = (float)(h2 & 0x3FF) / 1023.0f - 0.5f; // -0.5~0.5
    // 组合: 微妙质感 (总幅度 ±7%)
    float result = cellGlow + (n1 + n2 + n3 - 0.04f) + cellVar * 0.03f + grain;
    return clampf(result, 0.93f, 1.07f);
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
            // 物种着色 v7 — 着色代码重写, 增强真实感
            // ================================================================
            if (variant == 0) { // ── 闪蝶 v7 ──
                // 闪蝶特征: 大面积金属青蓝(H195 S90%), 翅基棕褐色, 宽黑外缘
                float edge = 1.0f - wingD;
                float rim = smoothstepT(edge * 3.5f);  // 更宽黑边
                float basalDist = sqrtf(ux*ux + (uy-0.5f)*(uy-0.5f)*0.5f);
                float basalMask = 1.0f - smoothstepT(0.12f, 0.32f, basalDist);
                // 蓝色基础色: 翅尖更亮, 翅根更深
                float blueV = 0.55f + ux * 0.35f + wingD * 0.08f;
                hsv2rgb(198.0f - ux*8.0f, 0.92f - rim*0.3f, blueV, r, g, b);
                // 虹彩效果: 高频色相变化模拟结构色
                float irid1 = np.r01(8, 6) * 0.15f + np.r02(16, 12) * 0.08f;
                float irid2 = sinf(ux * 18.0f + uy * 14.0f + np.r01(3,3)*6.28f) * 0.5f + 0.5f;
                float iridStr = (1.0f - rim) * (1.0f - basalMask) * (0.12f + irid2 * 0.15f);
                hsv2rgb(185.0f + irid1 * 40.0f, 0.80f, iridStr * 1.5f, r, g, b);
                // 鳞片质感
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 翅基棕褐色 (明显特征)
                r = mixf(r, 0.35f, basalMask * 0.85f);
                g = mixf(g, 0.22f, basalMask * 0.85f);
                b = mixf(b, 0.10f, basalMask * 0.80f);
                // 外缘宽黑边
                r = mixf(r, 0.03f, rim * 0.95f);
                g = mixf(g, 0.03f, rim * 0.95f);
                b = mixf(b, 0.06f, rim * 0.90f);
                // 翅脉极弱
                float v = wingVeins(ux, uy, np, 0.6f, 0.006f);
                r *= mixf(1.0f, 0.72f, v * 0.20f);
                g *= mixf(1.0f, 0.62f, v * 0.20f);
                b *= mixf(1.0f, 0.85f, v * 0.15f);
                a *= 0.95f;

            } else if (variant == 1) { // ── 凤蝶 v7 ──
                // 蓝凤蝶特征: 黑底+大面积亮蓝(60-70%), 蓝黑硬边, 无斑点, 黑色翅脉
                float edge = 1.0f - wingD;
                float rim = smoothstepT(edge * 2.5f);
                // 蓝色区域: wingD>0.15的内部区域
                float blueArea = smoothstepT(0.08f, 0.22f, wingD);
                // 亮蓝色: H215, S85%, V随位置变化
                float blueHue = 220.0f + np.r01(4,4)*10.0f - uy*4.0f;
                float blueV = 0.45f + wingD * 0.30f + np.r02(3,3) * 0.08f;
                float br2, bg2, bb2;
                hsv2rgb(blueHue, 0.88f, blueV, br2, bg2, bb2);
                // 底色黑
                r = mixf(0.03f, br2, blueArea);
                g = mixf(0.03f, bg2, blueArea);
                b = mixf(0.05f, bb2, blueArea);
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 外缘黑
                r = mixf(r, 0.02f, rim * 0.93f);
                g = mixf(g, 0.02f, rim * 0.93f);
                b = mixf(b, 0.04f, rim * 0.88f);
                // 翅根黑
                if (ux < 0.10f) {
                    float rd = smoothstepT(0.0f, 0.10f, ux);
                    r *= 0.15f + rd * 0.85f; g *= 0.15f + rd * 0.85f; b *= 0.20f + rd * 0.80f;
                }
                // 翅脉: 黑色, 在蓝区可见
                float v = wingVeins(ux, uy, np, 0.9f, 0.008f);
                r = mixf(r, 0.02f, v * 0.80f * blueArea);
                g = mixf(g, 0.02f, v * 0.80f * blueArea);
                b = mixf(b, 0.05f, v * 0.80f * blueArea);
                a *= 0.94f;

            } else if (variant == 2) { // ── 粉蝶 v7 ──
                // 粉蝶特征: 柠檬黄(H50), 前翅顶角黑斑+中室黑点, 翅脉淡黄不可见
                float wn = np.r01(4, 4) * 0.04f;
                // 柠檬黄底色 (参照黄粉蝶)
                hsv2rgb(52.0f + np.r01(3,3)*4.0f, 0.45f + wn, 0.92f, r, g, b);
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 前翅顶角大三角黑斑
                if (ux > 0.55f) {
                    float tipT = (ux - 0.55f) / 0.45f;
                    float tipUy = smoothstepT((uy - 0.35f) / 0.50f);
                    float tipMask = smoothstepT(tipT * 0.9f) * tipUy;
                    r = mixf(r, 0.08f, tipMask * 0.95f);
                    g = mixf(g, 0.06f, tipMask * 0.95f);
                    b = mixf(b, 0.03f, tipMask * 0.95f);
                }
                // 中室黑圆斑
                float dotD = sqrtf((ux-0.52f)*(ux-0.52f)*3.0f + (uy-0.42f)*(uy-0.42f)*1.5f);
                if (dotD < 0.09f) {
                    float ds = 1.0f - smoothstepT(0.05f, 0.09f, dotD);
                    r = mixf(r, 0.10f, ds * 0.92f); g = mixf(g, 0.08f, ds * 0.92f); b = mixf(b, 0.04f, ds * 0.92f);
                }
                // 翅脉淡黄
                float v = wingVeins(ux, uy, np, 0.7f, 0.008f);
                r *= mixf(1.0f, 0.82f, v * 0.30f);
                g *= mixf(1.0f, 0.78f, v * 0.30f);
                b *= mixf(1.0f, 0.70f, v * 0.30f);
                // 外缘轻微暗化
                float rim = smoothstepT((1.0f-wingD) * 2.0f);
                r *= 1.0f - rim*0.15f; g *= 1.0f - rim*0.15f; b *= 1.0f - rim*0.10f;
                a *= 0.93f;

            } else if (variant == 3) { // ── 斑蝶 v7 ──
                // 斑蝶特征: 鲜艳橙色(H30 S95%), 粗黑翅脉, 外缘宽黑边+双排白点
                // 鲜艳橙色
                float orangeVar = np.r01(3, 3) * 0.04f;
                float orangeHue = 32.0f - ux * 4.0f + np.r02(4,4) * 5.0f;
                float orangeV = 0.88f + wingD * 0.08f + orangeVar;
                hsv2rgb(orangeHue, 0.95f, orangeV, r, g, b);
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 粗黑翅脉
                float v = wingVeins(ux, uy, np, 1.5f, 0.010f);
                r = mixf(r, 0.05f, v * 0.92f);
                g = mixf(g, 0.02f, v * 0.92f);
                b = mixf(b, 0.01f, v * 0.92f);
                // 外缘宽黑边
                float edge = 1 - wingD;
                float rim = smoothstepT(edge * 2.8f);
                r = mixf(r, 0.04f, rim * 0.94f);
                g = mixf(g, 0.02f, rim * 0.94f);
                b = mixf(b, 0.01f, rim * 0.94f);
                // 双排白点
                if (rim > 0.15f) {
                    float sp1 = 1.0f / 8.0f;
                    float ph1 = fmodf(ux + sp1*0.3f, sp1);
                    float sx1 = (ph1/sp1 - 0.5f) * 2.0f;
                    float sd1 = sqrtf(sx1*sx1 + ((uy-0.5f)*2.0f)*((uy-0.5f)*2.0f)*0.3f);
                    float sr1 = 0.48f + np.r01(5,5)*0.08f;
                    if (sd1 < sr1) {
                        float ss1 = smoothstepT(1.0f - sd1/(sr1+0.05f)) * rim;
                        r = mixf(r, 0.97f, ss1 * 0.95f); g = mixf(g, 0.96f, ss1 * 0.95f); b = mixf(b, 0.92f, ss1 * 0.95f);
                    }
                }
                a *= 0.94f;

            } else if (variant == 4) { // ── 蜜蜂 v7 ──
                // 真实照片: 半透明蓝白色; 翅脉浅灰中等密度; alpha 0.35-0.75根→尖
                float irid = np.r01(5, 5);
                r = 0.88f + irid * 0.08f; g = 0.92f + irid * 0.05f; b = 0.96f;
                // Voronoi翅脉
                float vor = voronoiVeins(ux, uy, np, 28.0f, 0.04f, seed + variant * 97u);
                float vMain = wingVeins(ux, uy, np, 1.0f, 0.012f);
                r = mixf(r, 0.65f, vor * 0.60f);
                g = mixf(g, 0.68f, vor * 0.60f);
                b = mixf(b, 0.75f, vor * 0.55f);
                r = mixf(r, 0.45f, vMain * 0.70f);
                g = mixf(g, 0.48f, vMain * 0.70f);
                b = mixf(b, 0.55f, vMain * 0.70f);
                a *= 0.35f + wingD * 0.40f; // 根0.35→翅缘0.75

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

            } else if (variant == 6) { // ── 蜻蜓 v7 ──
                // 蜻蜓特征: 极透明膜翅, 精细多边形翅脉, 翅痣橙红椭圆
                float irid = np.r01(4, 4);
                // 极浅的蓝白色底
                hsv2rgb(200.0f + irid * 25.0f + ux * 10.0f, 0.05f + irid * 0.04f, 0.94f, r, g, b);
                // Voronoi翅脉: 更精细, 更低不透明度
                float vor = voronoiVeins(ux, uy, np, 18.0f + ux * 6.0f, 0.020f, seed + variant * 97u);
                r = mixf(r, 0.35f, vor * 0.55f);
                g = mixf(r, 0.30f, vor * 0.55f);
                b = mixf(r, 0.22f, vor * 0.50f);
                // 主纵脉
                float mainV = wingVeins(ux, uy, np, 0.6f, 0.006f);
                r = mixf(r, 0.25f, mainV * 0.50f);
                g = mixf(g, 0.20f, mainV * 0.50f);
                b = mixf(b, 0.15f, mainV * 0.50f);
                // 翅痣: 椭圆形 (非圆形)
                float pstUx = (ux - 0.72f) / 0.06f;
                float pstUy = (uy - 0.55f) / 0.025f;
                float pstD = sqrtf(pstUx*pstUx + pstUy*pstUy);
                if (pstD < 1.0f) {
                    float pstStr = 1.0f - smoothstepT(0.5f, 1.0f, pstD);
                    r = mixf(r, 0.82f, pstStr * 0.95f); g = mixf(g, 0.48f, pstStr * 0.95f); b = mixf(b, 0.18f, pstStr * 0.95f);
                }
                if (ux < 0.05f) {
                    float rd = 1.0f - ux / 0.05f;
                    r = mixf(r, 0.25f, rd * 0.25f); g = mixf(g, 0.22f, rd * 0.25f); b = mixf(b, 0.16f, rd * 0.25f);
                }
                a *= 0.10f + wingD * 0.08f;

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

            // 边缘抗锯齿
            if (wingD < 0.28f) {
                float edgeFade = smoothstepT(wingD / 0.28f);
                a *= edgeFade;
            }

            if (a > 0.008f) setPx(t, px, py, r, g, b, a);
        }
    }
    return t;
}

} // namespace ptex
