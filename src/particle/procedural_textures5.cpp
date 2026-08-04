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
// 每种昆虫独立的翅膀轮廓函数: 返回alpha [0,1]
// ux: 0=翅根 1=翅尖, uy: 0=后缘 1=前缘
// ============================================================================

// 闪蝶: 大圆翅, 外缘波浪 (参照真实照片)
static float shapeMorpho(float ux, float uy) {
    if (ux<0||ux>1) return 0;
    float w = sinf(ux*3.14159f) * (1.0f - ux*0.12f);
    w *= 0.42f;
    // 外缘波浪 (真实闪蝶特征: 外缘轻微锯齿)
    w += sinf(ux * 24.0f) * 0.005f;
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
            // 物种着色
            // ================================================================
            if (variant == 0) { // ── 闪蝶 Morpho: 参照真实蓝闪蝶 v3 ──
                // 参照真实照片: 青蓝/绿松石色(H≈190), 非紫色; 翅基棕色; 外缘宽黑边
                float edge = 1.0f - wingD;
                float rim = smoothstepT(edge * 2.2f);
                // 翅基棕色斑块 (basal patch — 真实闪蝶特征)
                float basalDist = sqrtf(ux*ux + (uy-0.5f)*(uy-0.5f)*0.5f);
                float basalMask = 1.0f - smoothstepT(basalDist / 0.30f);
                // 蓝色渐变: 翅根偏深, 翅尖偏亮 (H≈190=青蓝)
                float blueDepth = 0.68f + ux * 0.22f + wingD * 0.08f;
                float hueShift = (1.0f - wingD) * 12.0f - uy * 6.0f;
                hsv2rgb(190.0f + hueShift, 0.95f, blueDepth, r, g, b);
                // 鳞片微纹理 (v8)
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 结构色高光: 沿翅脉方向的亮线 (百叶窗效果)
                float iridescence = pow(wingD, 1.0f) * (0.70f + np.r01(6,6)*0.30f);
                b += iridescence * 0.22f;
                g += iridescence * 0.12f;
                r += iridescence * 0.04f;
                // 翅基棕色覆盖 (真实照片特征)
                r = mixf(r, 0.25f, basalMask * 0.75f);
                g = mixf(g, 0.18f, basalMask * 0.75f);
                b = mixf(b, 0.12f, basalMask * 0.70f);
                // 黑色外缘 (宽边, 10-15%翅宽)
                r = mixf(r, 0.02f, rim * 0.90f);
                g = mixf(g, 0.02f, rim * 0.90f);
                b = mixf(b, 0.05f, rim * 0.82f);
                // 翅脉 (极度弱化, 真实闪蝶蓝色区翅脉几乎不可见)
                float v = wingVeins(ux, uy, np, 1.0f, 0.010f);
                r = mixf(r, r * 0.60f, v * 0.35f);
                g = mixf(g, g * 0.50f, v * 0.35f);
                b = mixf(b, b * 0.75f, v * 0.30f);
                a *= 0.95f;

            } else if (variant == 1) { // ── 凤蝶: 参照蓝凤蝶 v5 ──
                // 参照真实蓝凤蝶: 黑底+大面积蓝色(60-70%), 无斑点, 蓝黑边界清晰
                float edge = 1.0f - wingD;
                float rim = smoothstepT(edge * 2.0f);
                // 蓝色区域: 翅面中后部 (wingD > 0.3 的区域)
                float blueArea = smoothstepT(0.15f, 0.40f, wingD);
                // 蓝色: 鲜艳的钴蓝 (H≈215)
                float blueHue = 210.0f + np.r01(3,3) * 10.0f - uy * 5.0f;
                float blueDepth = 0.55f + wingD * 0.15f + np.r02(4,4) * 0.05f;
                float br, bg, bb;
                hsv2rgb(blueHue, 0.88f, blueDepth, br, bg, bb);
                // 底色: 深黑
                float blK = 0.02f;
                // 蓝黑混合 (硬边)
                r = mixf(blK, br, blueArea);
                g = mixf(blK, bg, blueArea);
                b = mixf(blK + 0.02f, bb, blueArea);
                // 鳞片微纹理
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 外缘黑色边框
                r = mixf(r, 0.02f, rim * 0.92f);
                g = mixf(g, 0.02f, rim * 0.92f);
                b = mixf(b, 0.04f, rim * 0.88f);
                // 翅根黑色 (翅基无蓝色)
                if (ux < 0.10f) {
                    float rootDark = 1.0f - ux / 0.10f;
                    r = mixf(r, 0.02f, rootDark * 0.80f);
                    g = mixf(g, 0.02f, rootDark * 0.80f);
                    b = mixf(b, 0.03f, rootDark * 0.70f);
                }
                // 翅脉: 黑色, 在蓝色区清晰可见 (参照真实照片)
                float v = wingVeins(ux, uy, np, 1.2f, 0.012f);
                r = mixf(r, 0.03f, v * 0.80f * blueArea);
                g = mixf(g, 0.02f, v * 0.80f * blueArea);
                b = mixf(b, 0.05f, v * 0.80f * blueArea);
                a *= 0.94f;

            } else if (variant == 2) { // ── 粉蝶 Pierid: 参照白粉蝶 v3 ──
                // 参照真实照片: 纯白底(S≈0.03), 顶角大黑斑+独立黑点
                float whiteN = np.r01(4, 4) * 0.04f;
                r = 0.96f - whiteN;
                g = 0.96f - whiteN * 0.5f;
                b = 0.93f - whiteN * 0.3f;
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 前翅顶角大黑斑 (三角区域)
                if (ux > 0.58f && uy > 0.40f) {
                    float tipT = (ux - 0.58f) / 0.42f;
                    float tipMask = smoothstepT(tipT * 0.9f) * smoothstepT((uy - 0.40f) / 0.40f);
                    r = mixf(r, 0.06f, tipMask * 0.92f);
                    g = mixf(g, 0.05f, tipMask * 0.92f);
                    b = mixf(b, 0.03f, tipMask * 0.92f);
                }
                // 亚顶角独立黑点 (粉蝶特征)
                if (ux > 0.50f && ux < 0.70f && uy > 0.30f && uy < 0.55f) {
                    float dotX = 0.60f, dotY = 0.42f;
                    float dotD = sqrtf((ux-dotX)*(ux-dotX)*2.0f + (uy-dotY)*(uy-dotY));
                    if (dotD < 0.08f) {
                        float dotStr = 1.0f - dotD / 0.08f;
                        r = mixf(r, 0.08f, dotStr * 0.90f);
                        g = mixf(g, 0.06f, dotStr * 0.90f);
                        b = mixf(b, 0.03f, dotStr * 0.90f);
                    }
                }
                // 翅脉 (灰白色, 低对比度)
                float v = wingVeins(ux, uy, np, 1.0f, 0.012f);
                r = mixf(r, r * 0.78f, v * 0.40f);
                g = mixf(g, g * 0.75f, v * 0.40f);
                b = mixf(b, b * 0.72f, v * 0.40f);
                a *= 0.93f;

            } else if (variant == 3) { // ── 斑蝶 Monarch: 鲜橙+黑翅脉+白点 v2 ──
                // 橙色渐变: 多层次 (翅根深橙→中部亮橙→翅尖金橙)
                float orangeVar = np.r01(3, 3) * 0.05f;
                float orangeDepth;
                if (ux < 0.3f) orangeDepth = 0.72f + ux * 0.30f; // 翅根深橙
                else orangeDepth = 0.82f + (ux-0.3f) * 0.18f + orangeVar; // 中→尖渐亮
                float orangeHue = 28.0f - ux * 5.0f + np.r02(4,4) * 6.0f;
                hsv2rgb(orangeHue, 0.90f, orangeDepth, r, g, b);
                // 鳞片微纹理 (v8)
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 翅脉网: 黑色 (斑蝶标志性, 但脉要细而清晰)
                float v = wingVeins(ux, uy, np, 2.0f, 0.014f);
                r = mixf(r, 0.05f, v * 0.88f);
                g = mixf(g, 0.03f, v * 0.88f);
                b = mixf(b, 0.01f, v * 0.88f);
                // 黑色翅缘 (渐变过渡, 翅缘更宽)
                float edge = 1 - wingD;
                float rim = smoothstepT(edge * 2.5f);
                r = mixf(r, 0.03f, rim * 0.93f);
                g = mixf(g, 0.02f, rim * 0.93f);
                b = mixf(b, 0.01f, rim * 0.93f);
                // 翅缘白点: 规则排列, 大小变化
                if (rim > 0.25f) {
                    float sp = 1.0f / 9.0f;
                    float phase = fmodf(ux + sp*0.3f, sp);
                    float sx = (phase / sp - 0.5f) * 2.0f;
                    float sy = (uy - 0.5f) * 2.0f;
                    float spotSize = 0.48f + np.r01(5,5)*0.12f;
                    float spotDist = sqrtf(sx*sx + sy*sy*0.4f);
                    if (spotDist < spotSize) {
                        float ss = smoothstepT(1.0f - spotDist/spotSize) * rim;
                        r = mixf(r, 0.96f, ss * 0.92f);
                        g = mixf(g, 0.95f, ss * 0.92f);
                        b = mixf(b, 0.90f, ss * 0.92f);
                    }
                }
                a *= 0.94f;


            } else if (variant == 4) { // ── 蜜蜂: 透明琥珀膜翅 v4 (Voronoi翅脉) ──
                float irid = np.r01(5, 5);
                float br, bg, bb;
                hsv2rgb(42, 0.15f + irid * 0.10f, 0.82f, br, bg, bb);
                r = br; g = bg; b = bb;
                // Voronoi翅脉网格
                float vor = voronoiVeins(ux, uy, np, 30.0f, 0.05f, seed + variant * 97u);
                r = mixf(r, 0.18f, vor * 0.80f);
                g = mixf(g, 0.14f, vor * 0.80f);
                b = mixf(b, 0.08f, vor * 0.80f);
                a *= 0.10f + wingD * 0.12f;

            } else if (variant == 5) { // ── 甲虫鞘翅: 金属虹彩+纵沟+缝合线 v2 ──
                // 金属色: 多层色相变化 (绿→青→紫虹彩)
                float hueShift = np.r01(3, 6) * 55.0f + ux * 35.0f + uy * 15.0f;
                float baseHue = 145.0f + hueShift; // 绿→青→紫
                float br, bg, bb;
                hsv2rgb(baseHue, 0.75f, 0.20f + wingD * 0.24f, br, bg, bb);
                r = br; g = bg; b = bb;
                // 金属高光: 垂直方向的亮带 (更强的金属反射)
                float metalBand = pow(1.0f - fabsf(uy - 0.5f) * 2.0f, 1.5f);
                float spec = metalBand * (0.65f + np.r02(8, 3) * 0.35f);
                r += spec * 0.35f; g += spec * 0.45f; b += spec * 0.30f;
                // 纵沟纹路 (鞘翅特征: 点刻排线)
                float grooveFreq = 14.0f;
                float groove = sinf(uy * 3.14159f * grooveFreq + ux * 0.5f) * 0.5f + 0.5f;
                float dot = pow(groove, 8.0f);
                r *= 0.68f + dot * 0.32f;
                g *= 0.68f + dot * 0.32f;
                b *= 0.68f + dot * 0.32f;
                // 中线 (鞘翅缝合线 — 更明显)
                if (ux < 0.04f) { r *= 0.15f; g *= 0.15f; b *= 0.15f; }
                // 翅根肩角 (甲虫鞘翅特征)
                if (ux < 0.06f && wingD > 0.3f) {
                    r = mixf(r, 0.15f, 0.3f); g = mixf(g, 0.15f, 0.3f); b = mixf(b, 0.15f, 0.3f);
                }
                a *= 0.98f;

            } else if (variant == 6) { // ── 蜻蜓: 参照真实照片 v5 (Voronoi翅脉) ──
                float irid = np.r01(4, 4);
                float hue = 195.0f + irid * 30.0f + ux * 15.0f;
                float br, bg, bb;
                hsv2rgb(hue, 0.10f + irid * 0.06f, 0.90f, br, bg, bb);
                r = br; g = bg; b = bb;
                // Voronoi翅脉网格 (不规则多边形翅室, 真实蜻蜓特征)
                float veinDensity = 25.0f + ux * 10.0f; // 翅尖更密
                float vor = voronoiVeins(ux, uy, np, veinDensity, 0.04f, seed + variant * 97u);
                r = mixf(r, 0.22f, vor * 0.85f);
                g = mixf(g, 0.18f, vor * 0.85f);
                b = mixf(b, 0.13f, vor * 0.85f);
                // 少数主纵脉 (粗线沿翅长方向)
                float mainV = wingVeins(ux, uy, np, 0.8f, 0.010f);
                r = mixf(r, 0.15f, mainV * 0.70f);
                g = mixf(g, 0.12f, mainV * 0.70f);
                b = mixf(b, 0.08f, mainV * 0.70f);
                // 翅痣: 橙红色长椭圆, 位65-70%
                if (ux > 0.60f && ux < 0.88f && uy > 0.40f) {
                    float pstX = 0.74f, pstY = 0.55f;
                    float pstD = sqrtf((ux-pstX)*(ux-pstX)*2.5f + (uy-pstY)*(uy-pstY)*3.0f);
                    if (pstD < 0.12f) {
                        float pstStr = smoothstepT(1.0f - pstD/0.12f);
                        r = mixf(r, 0.80f, pstStr * 0.95f);
                        g = mixf(g, 0.45f, pstStr * 0.95f);
                        b = mixf(b, 0.15f, pstStr * 0.95f);
                    }
                }
                if (ux < 0.06f) {
                    float rootDark = 1.0f - ux / 0.06f;
                    r = mixf(r, 0.20f, rootDark * 0.30f);
                    g = mixf(g, 0.18f, rootDark * 0.30f);
                    b = mixf(b, 0.12f, rootDark * 0.30f);
                }
                a *= 0.05f + wingD * 0.06f;

            } else if (variant == 7) { // ── 豆娘: 参照蜻蜓, 更纤细透明 v4 (Voronoi翅脉) ──
                float irid = np.r01(5, 5);
                float hue = 215.0f + irid * 50.0f;
                float br, bg, bb;
                hsv2rgb(hue, 0.12f + irid * 0.08f, 0.88f, br, bg, bb);
                r = br; g = bg; b = bb;
                // Voronoi翅脉网格 (比蜻蜓更密)
                float vor = voronoiVeins(ux, uy, np, 32.0f, 0.035f, seed + variant * 97u);
                r = mixf(r, 0.20f, vor * 0.85f);
                g = mixf(g, 0.16f, vor * 0.85f);
                b = mixf(b, 0.13f, vor * 0.85f);
                // 翅痣: 蓝紫色
                if (ux > 0.60f && ux < 0.90f && uy > 0.34f) {
                    float pstX = 0.74f, pstY = 0.52f;
                    float pstD = sqrtf((ux-pstX)*(ux-pstX)*2.5f + (uy-pstY)*(uy-pstY)*3.0f);
                    if (pstD < 0.14f) {
                        float pstStr = smoothstepT(1.0f - pstD/0.14f);
                        r = mixf(r, 0.20f, pstStr * 0.90f);
                        g = mixf(g, 0.15f, pstStr * 0.90f);
                        b = mixf(b, 0.45f, pstStr * 0.90f);
                    }
                }
                a *= 0.04f + wingD * 0.05f;

            } else if (variant == 8) { // ── 炫彩发光蝶: 彩虹渐变+闪光鳞片 ──
                // 色相沿翅根→翅尖渐变
                float hue = 260.0f + ux * 120.0f + sinf(ux * 9.0f) * 25.0f;
                float br, bg, bb;
                hsv2rgb(hue, 0.95f, 0.60f + wingD * 0.12f, br, bg, bb);
                r = br; g = bg; b = bb;
                // 鳞片质感
                float sc = scaleTexture(ux, uy, np);
                r *= sc * 1.15f; g *= sc * 1.15f; b *= sc * 1.15f;
                // 翅脉 (暗)
                float v = wingVeins(ux, uy, np, 1.0f, 0.045f);
                r = mixf(r, r * 0.35f, v * 0.50f);
                g = mixf(g, g * 0.35f, v * 0.50f);
                b = mixf(b, b * 0.35f, v * 0.50f);
                // 闪光粒子 (随机亮点)
                float sparkle = np.r02(20, 20);
                if (sparkle > 0.75f) { r += 0.5f; g += 0.5f; b += 0.5f; }
                // 翅缘微发光
                float edge = 1.0f - wingD;
                r += edge * 0.10f; g += edge * 0.10f; b += edge * 0.15f;
                a *= 0.90f;

            } else if (variant == 9) { // ── 小精灵: 半透明粉紫+边缘发光 ──
                float hue = 310.0f + ux * 40.0f + np.r01(3, 3) * 15.0f;
                float br, bg, bb;
                hsv2rgb(hue, 0.70f, 0.68f, br, bg, bb);
                r = br; g = bg; b = bb;
                // 鳞片质感
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 边缘强发光
                float edge = 1.0f - wingD;
                r += edge * 0.35f; g += edge * 0.12f; b += edge * 0.45f;
                // 微光纹理
                float glow = np.r02(6, 6);
                r += glow * 0.15f; b += glow * 0.20f;
                // 分叉处更亮
                if (ux > 0.4f && fabsf(uy - 0.5f) < 0.08f) {
                    r += 0.3f; g += 0.1f; b += 0.4f;
                }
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
