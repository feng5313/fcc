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
// 翅脉函数 v3: 真实鳞翅目翅脉系统
// 中室为清晰长四边形, 纵脉分两段(根→中室, 中室→翅缘), 前缘脉粗
static float wingVeins(float ux, float uy, const NP& np, float density, float thickness) {
    if (ux < 0.01f) return 0;
    float vi = 0;
    float thickMain = thickness * 2.0f;  // 主脉更粗
    float thickMed  = thickness * 1.0f;
    float thin      = thickness * 0.6f;

    // === 中室 discal cell ===
    float cellX0 = 0.08f, cellX1 = 0.42f;
    float cellY0 = 0.42f, cellY1 = 0.58f;
    // 上边
    if (ux > cellX0 && ux < cellX1 && fabsf(uy - cellY1) < thickMain)
        vi = std::max(vi, 1.0f - fabsf(uy - cellY1) / thickMain);
    // 下边
    if (ux > cellX0 && ux < cellX1 && fabsf(uy - cellY0) < thickMain)
        vi = std::max(vi, 1.0f - fabsf(uy - cellY0) / thickMain);
    // 端部
    if (fabsf(ux - cellX1) < thickMed && uy > cellY0 && uy < cellY1)
        vi = std::max(vi, 1.0f - fabsf(ux - cellX1) / thickMed);

    // === 第一段: 从翅根到中室 (4条粗主脉) ===
    int nSeg1 = 4;
    for (int k = 0; k < nSeg1; k++) {
        float frac = (float)k / (float)(nSeg1 - 1);
        float rootY = 0.50f + (frac - 0.5f) * 0.10f;
        float tipY = cellY0 + frac * (cellY1 - cellY0);
        // 明显弯曲
        float bend = sinf(frac * 4.0f + 0.8f) * 0.06f;
        float ctrlY = mixf(rootY, tipY, 0.4f) + bend;
        float t = clampf(ux / cellX0, 0, 1);
        if (t > 1.0f) continue;
        float omt = 1.0f - t;
        float veinY = omt*omt*rootY + 2.0f*omt*t*ctrlY + t*t*tipY;
        float d = fabsf(uy - veinY);
        float w = thickMain * (1.0f - t * 0.3f);
        if (d < w) vi = std::max(vi, 1.0f - d / w);
    }

    // === 第二段: 从中室端部辐射到翅缘 ===
    int nSeg2 = 5 + (int)(density * 1.5f);
    for (int k = 0; k < nSeg2; k++) {
        float frac = (float)k / (float)(nSeg2 - 1);
        float startY = cellY0 + frac * (cellY1 - cellY0);
        float tipY = 0.04f + frac * 0.92f;
        // 有机弯曲: 确定性曲线 (不用噪声, 避免锯齿)
        float bendAmt = 0.08f + 0.06f * sinf(frac * 5.5f + 1.7f);
        float bendDir = (frac > 0.5f ? 1.0f : -1.0f);
        float ctrlY = mixf(startY, tipY, 0.5f) + bendAmt * bendDir;
        float t = clampf((ux - cellX1) / (1.0f - cellX1), 0, 1);
        if (t <= 0.001f) continue;
        float omt = 1.0f - t;
        float veinY = omt*omt*startY + 2.0f*omt*t*ctrlY + t*t*tipY;
        float d = fabsf(uy - veinY);
        float w = thickMed * (1.0f - t * 0.55f);
        if (d < w) vi = std::max(vi, 1.0f - d / w);
    }

    // === 前缘脉 Costa: 前缘粗线 ===
    if (ux > 0.01f) {
        float costaY = 0.92f;
        float d = fabsf(uy - costaY);
        float w = thickMain * (1.0f - ux * 0.15f);
        if (d < w) vi = std::max(vi, (1.0f - d / w) * 0.95f);
    }

    // === 横脉: 连接纵脉形成封闭翅室 ===
    int nCross = (int)(3 + density * 0.8f);
    for (int k = 1; k <= nCross; k++) {
        float crossX = cellX1 + (float)k / (nCross + 1.0f) * (1.0f - cellX1);
        float curve = sinf(crossX * 5.0f + 0.3f) * 0.02f;
        float cx = crossX + curve;
        float d = fabsf(ux - cx);
        float cw = thin * (1.0f - cx * 0.2f);
        if (d < cw) vi = std::max(vi, (1.0f - d / cw) * 0.60f);
    }

    return vi;
}

// ============================================================================
// 鳞片微纹理 v7: 像素级鳞片颗粒 + 瓦片排列
// 真实蝴蝶翅膀: 鳞片像屋顶瓦片重叠, 产生粉末光泽
// 返回亮度乘数 [0.70, 1.25]
static float scaleTexture(float ux, float uy, const NP& np) {
    // === 瓦片状鳞片排列 (可见的行结构) ===
    float scaleRow = uy * 60.0f;
    int rowIdx = (int)floorf(scaleRow);
    float rowFrac = scaleRow - rowIdx;
    float xOff = (rowIdx % 2) * 0.5f;
    float scaleCol = (ux * 50.0f) + xOff;
    int colIdx = (int)floorf(scaleCol);
    float colFrac = scaleCol - colIdx;
    // 鳞片圆顶: 中心亮, 边缘暗
    float sx = colFrac - 0.5f, sy = rowFrac - 0.5f;
    float cellDist = sqrtf(sx*sx + sy*sy);
    float cellGlow = 1.0f - cellDist * 0.35f;
    // 鳞片间隙暗线
    float gap = 0.0f;
    if (rowFrac < 0.06f) gap = 0.12f;
    if (colFrac < 0.06f) gap = 0.12f;
    // === 像素级颗粒 (粉末感的关键!) ===
    // 使用像素坐标直接hash, 不走Perlin (Perlin太平滑)
    uint32_t h = (uint32_t)(np.px * 374761393u + np.py * 668265263u);
    h = (h ^ (h >> 13)) * 1274126177u;
    float grain = (float)(h & 0xFF) / 255.0f;  // 0~1 随机
    float grain2 = (float)((h >> 8) & 0xFF) / 255.0f;
    // 鳞片随机亮度 (每鳞片不同)
    uint32_t h2 = (uint32_t)(colIdx * 2654435761u + rowIdx * 40503u);
    h2 = (h2 ^ (h2 >> 16)) * 2246822519u;
    float cellVar = (float)(h2 & 0x3FF) / 1023.0f - 0.5f;  // -0.5~0.5
    // 组合: 瓦片结构 + 颗粒 + 鳞片变化
    float result = cellGlow - gap + cellVar * 0.15f + grain * 0.12f + grain2 * 0.06f - 0.09f;
    return result;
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
            if (variant == 0) { // ── 闪蝶 Morpho: 结构色金属蓝 ──
                float edge = 1.0f - wingD;
                float rim = smoothstepT(edge * 2.0f);
                // 蓝色渐变: 翅根处深蓝, 翅尖处亮蓝 (真实闪蝶特征)
                float blueDepth = 0.65f + ux * 0.25f + wingD * 0.10f;
                // 色相微变: 中心偏青蓝, 边缘偏靛蓝
                float hueShift = (1.0f - wingD) * 15.0f - uy * 8.0f;
                hsv2rgb(210.0f + hueShift, 0.88f + wingD*0.08f, blueDepth, r, g, b);
                // 鳞片质感 (v6: 可见瓦片状鳞片!)
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 结构色高光: 翅面中心更亮的金属光泽
                float iridescence = pow(wingD, 1.5f) * (0.7f + np.r01(6,6)*0.3f);
                b += iridescence * 0.20f;
                g += iridescence * 0.08f;
                // 黑边过渡 (更自然的渐变)
                r = mixf(r, 0.02f, rim * 0.95f);
                g = mixf(g, 0.02f, rim * 0.95f);
                b = mixf(b, 0.05f, rim * 0.90f);
                // 翅缘白斑: 圆形, 沿边缘均匀排列
                if (rim > 0.30f) {
                    float spotPeriod = 1.0f / 7.0f;
                    float spotPhase = fmodf(ux + 0.5f*spotPeriod, spotPeriod);
                    float sx = (spotPhase / spotPeriod - 0.5f) * 2.0f;
                    float sy = (uy - 0.5f) * 2.0f;
                    float spotDist = sqrtf(sx*sx + sy*sy*0.5f);
                    if (spotDist < 0.55f) {
                        float spotStr = smoothstepT(1.0f - spotDist/0.55f) * rim;
                        r = mixf(r, 0.92f, spotStr * 0.85f);
                        g = mixf(g, 0.92f, spotStr * 0.85f);
                        b = mixf(b, 0.95f, spotStr * 0.85f);
                    }
                }
                // 翅脉
                float v = wingVeins(ux, uy, np, 1.5f, 0.018f);
                r = mixf(r, 0.03f, v * 0.85f);
                g = mixf(g, 0.02f, v * 0.85f);
                b = mixf(b, 0.06f, v * 0.80f);
                a *= 0.95f;

            } else if (variant == 1) { // ── 凤蝶 Swallowtail: 黑底+黄带+红蓝眼斑 ──
                hsv2rgb(0, 0, 0.05f + wingD * 0.05f, r, g, b);
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 黄色弧形斑带 (前翅中部, 凤蝶标志)
                float bandY = 0.35f + sinf(ux * 4.5f) * 0.10f;
                float bandDist = fabsf(uy - bandY);
                if (bandDist < 0.16f && ux < 0.82f) {
                    float bs = 1.0f - bandDist / 0.16f;
                    bs *= 0.75f + np.r01(6, 10) * 0.25f;
                    float br, bg, bb;
                    hsv2rgb(50, 0.95f, 0.85f, br, bg, bb);
                    r = mixf(r, br, bs * 0.85f);
                    g = mixf(g, bg, bs * 0.85f);
                    b = mixf(b, bb, bs * 0.85f);
                }
                // 翅尖黄绿色斑点群
                if (ux > 0.68f) {
                    float tipT = (ux - 0.68f) / 0.32f;
                    if (np.r02(10, 10) > 0.30f) {
                        float gr, gg, gb;
                        hsv2rgb(55 + tipT * 15.0f, 0.85f, 0.70f, gr, gg, gb);
                        float spotStr = 0.6f + np.r01(8, 8) * 0.4f;
                        r = mixf(r, gr, spotStr * 0.6f);
                        g = mixf(g, gg, spotStr * 0.6f);
                        b = mixf(b, gb, spotStr * 0.6f);
                    }
                }
                // 后翅红色/蓝色眼斑 (凤蝶标志: 翅根附近的大色斑)
                if (ux > 0.20f && ux < 0.55f && uy < 0.35f) {
                    float eyeX = 0.38f, eyeY = 0.18f;
                    float eyeD = sqrtf((ux-eyeX)*(ux-eyeX)*4.0f + (uy-eyeY)*(uy-eyeY));
                    if (eyeD < 0.20f && eyeD > 0.08f) {
                        float ringT = 1.0f - fabsf(eyeD - 0.14f) / 0.06f;
                        ringT = clampf(ringT, 0, 1);
                        float er, eg, eb;
                        hsv2rgb(5, 0.92f, 0.65f, er, eg, eb); // 红色眼斑
                        r = mixf(r, er, ringT * 0.75f);
                        g = mixf(g, eg, ringT * 0.75f);
                        b = mixf(b, eb, ringT * 0.75f);
                    }
                    if (eyeD < 0.08f) {
                        float br, bg, bb;
                        hsv2rgb(220, 0.70f, 0.45f, br, bg, bb); // 蓝色中心
                        r = mixf(r, br, 0.6f);
                        g = mixf(g, bg, 0.6f);
                        b = mixf(b, bb, 0.6f);
                    }
                }
                // 翅脉
                float v = wingVeins(ux, uy, np, 1.0f, 0.040f);
                r = mixf(r, 0.01f, v * 0.5f);
                g = mixf(g, 0.01f, v * 0.5f);
                b = mixf(b, 0.01f, v * 0.5f);
                a *= 0.94f;

            } else if (variant == 2) { // ── 粉蝶 Pierid: 白底微黄+翅尖黑斑 ──
                // 白色偏暖黄 (粉蝶特征色)
                float yn = 0.10f + np.r01(4, 4) * 0.08f;
                float br, bg, bb;
                hsv2rgb(53, yn, 0.93f, br, bg, bb);
                r = br; g = bg; b = bb;
                // 鳞片质感
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 翅尖大三角黑斑 (前翅前缘端部)
                if (ux > 0.60f && uy > 0.42f) {
                    float tipT = (ux - 0.60f) / 0.40f;
                    float tipMask = smoothstepT(tipT) * smoothstepT((uy - 0.42f) / 0.35f);
                    // 黑斑内有浅色斑点
                    float spotVar = np.r02(8, 8);
                    if (spotVar > 0.45f) {
                        r = mixf(r, 0.92f, tipMask * 0.3f); // 斑内白点
                        g = mixf(g, 0.90f, tipMask * 0.3f);
                    }
                    r = mixf(r, 0.08f, tipMask * 0.88f);
                    g = mixf(g, 0.06f, tipMask * 0.88f);
                    b = mixf(b, 0.03f, tipMask * 0.88f);
                }
                // 翅脉 (浅褐)
                float v = wingVeins(ux, uy, np, 1.0f, 0.040f);
                r = mixf(r, r * 0.65f, v * 0.5f);
                g = mixf(g, g * 0.65f, v * 0.5f);
                b = mixf(b, b * 0.65f, v * 0.5f);
                a *= 0.93f;

            } else if (variant == 3) { // ── 斑蝶 Monarch: 鲜橙+黑翅脉+白点 ──
                // 橙色渐变: 翅根偏深橙, 翅尖偏亮橙
                float orangeVar = np.r01(3, 3) * 0.04f;
                float orangeDepth = 0.82f + ux * 0.13f + orangeVar;
                hsv2rgb(25.0f + orangeVar * 10.0f, 0.88f, orangeDepth, r, g, b);
                // 鳞片质感 (v6)
                float sc = scaleTexture(ux, uy, np);
                r *= sc; g *= sc; b *= sc;
                // 翅脉网: 粗黑
                float v = wingVeins(ux, uy, np, 2.0f, 0.020f);
                r = mixf(r, 0.03f, v * 0.92f);
                g = mixf(g, 0.02f, v * 0.92f);
                b = mixf(b, 0.01f, v * 0.92f);
                // 黑色翅缘 (渐变过渡)
                float edge = 1 - wingD;
                float rim = smoothstepT(edge * 2.0f);
                r = mixf(r, 0.02f, rim * 0.95f);
                g = mixf(g, 0.02f, rim * 0.95f);
                b = mixf(b, 0.01f, rim * 0.95f);
                // 翅缘白点: 规则排列
                if (rim > 0.25f) {
                    float sp = 1.0f / 9.0f;
                    float phase = fmodf(ux + sp*0.3f, sp);
                    float sx = (phase / sp - 0.5f) * 2.0f;
                    float sy = (uy - 0.5f) * 2.0f;
                    float spotDist = sqrtf(sx*sx + sy*sy*0.4f);
                    if (spotDist < 0.5f) {
                        float ss = smoothstepT(1.0f - spotDist/0.5f) * rim;
                        r = mixf(r, 0.95f, ss * 0.90f);
                        g = mixf(g, 0.95f, ss * 0.90f);
                        b = mixf(b, 0.90f, ss * 0.90f);
                    }
                }
                a *= 0.94f;


            } else if (variant == 4) { // ── 蜜蜂: 透明琥珀膜翅+密翅脉 ──
                // 基础: 半透明琥珀色
                float irid = np.r01(5, 5);
                float br, bg, bb;
                hsv2rgb(42, 0.18f + irid * 0.12f, 0.78f, br, bg, bb);
                r = br; g = bg; b = bb;
                // 鳞片质感 (蜜蜂翅面光滑, 鳞片弱)
                float sc = scaleTexture(ux, uy, np);
                r *= 0.95f + sc * 0.05f;
                g *= 0.95f + sc * 0.05f;
                // 密集翅脉 (蜜蜂翅脉非常密集且明显)
                float v = wingVeins(ux, uy, np, 2.5f, 0.035f);
                r = mixf(r, r * 0.25f, v * 0.88f);
                g = mixf(g, g * 0.25f, v * 0.88f);
                b = mixf(b, b * 0.25f, v * 0.88f);
                // 翅脉交叉处微暗
                if (v > 0.6f) { r *= 0.6f; g *= 0.6f; b *= 0.6f; }
                // 透明感: alpha很低
                a *= 0.38f + wingD * 0.17f;

            } else if (variant == 5) { // ── 甲虫鞘翅: 金属虹彩+纵沟+缝合线 ──
                // 金属色: 色相随位置和噪声变化 (虹彩效果)
                float hueShift = np.r01(3, 6) * 60.0f + ux * 30.0f;
                float baseHue = 150.0f + hueShift; // 绿→青→紫
                float br, bg, bb;
                hsv2rgb(baseHue, 0.70f, 0.22f + wingD * 0.22f, br, bg, bb);
                r = br; g = bg; b = bb;
                // 金属高光: 垂直方向的亮带
                float metalBand = pow(1.0f - fabsf(uy - 0.5f) * 2.0f, 1.5f);
                float spec = metalBand * (0.6f + np.r02(8, 3) * 0.4f);
                r += spec * 0.30f; g += spec * 0.40f; b += spec * 0.25f;
                // 纵向点状沟纹 (鞘翅特征, 模拟排点线)
                float grooveFreq = 12.0f;
                float groove = sinf(uy * 3.14159f * grooveFreq + ux * 0.5f) * 0.5f + 0.5f;
                float dot = pow(groove, 8.0f);
                r *= 0.70f + dot * 0.30f;
                g *= 0.70f + dot * 0.30f;
                b *= 0.70f + dot * 0.30f;
                // 中线 (鞘翅缝合线)
                if (ux < 0.03f) { r *= 0.2f; g *= 0.2f; b *= 0.2f; }
                a *= 0.98f;

            } else if (variant == 6) { // ── 蜻蜓: 透明膜+极密翅脉+翅痣 ──
                // 透明膜: 微微彩虹色 (蜻蜓翅有虹彩)
                float irid = np.r01(4, 4);
                float hue = 190.0f + irid * 40.0f + ux * 20.0f;
                float br, bg, bb;
                hsv2rgb(hue, 0.12f + irid * 0.08f, 0.82f, br, bg, bb);
                r = br; g = bg; b = bb;
                // 极密翅脉 (蜻蜓翅脉极其密集)
                float v = wingVeins(ux, uy, np, 3.0f, 0.028f);
                r = mixf(r, r * 0.30f, v * 0.92f);
                g = mixf(g, g * 0.30f, v * 0.92f);
                b = mixf(b, b * 0.30f, v * 0.92f);
                // 翅痣 (翅尖前缘深色矩形斑 — 蜻蜓标志)
                if (ux > 0.80f && uy > 0.42f) {
                    float pstigma = smoothstepT((ux - 0.80f) * 5.5f) * smoothstepT((uy - 0.42f) * 4.0f);
                    r = mixf(r, 0.35f, pstigma * 0.85f);
                    g = mixf(g, 0.28f, pstigma * 0.85f);
                    b = mixf(b, 0.18f, pstigma * 0.85f);
                }
                a *= 0.28f + wingD * 0.12f;

            } else if (variant == 7) { // ── 豆娘: 透明+蓝紫晕彩+密翅脉 ──
                // 比蜻蜓更透明, 带明显蓝紫晕彩
                float irid = np.r01(5, 5);
                float hue = 220.0f + irid * 60.0f; // 蓝→紫
                float br, bg, bb;
                hsv2rgb(hue, 0.15f + irid * 0.10f, 0.82f, br, bg, bb);
                r = br; g = bg; b = bb;
                // 极密翅脉 (豆娘翅脉比蜻蜓更密)
                float v = wingVeins(ux, uy, np, 3.5f, 0.025f);
                r = mixf(r, r * 0.25f, v * 0.92f);
                g = mixf(g, g * 0.25f, v * 0.92f);
                b = mixf(b, b * 0.25f, v * 0.92f);
                // 翅痣 (豆娘的翅痣比蜻蜓更大更方)
                if (ux > 0.78f && uy > 0.38f) {
                    float pstigma = smoothstepT((ux - 0.78f) * 5.0f) * smoothstepT((uy - 0.38f) * 3.0f);
                    r = mixf(r, 0.28f, pstigma * 0.75f);
                    g = mixf(g, 0.22f, pstigma * 0.75f);
                    b = mixf(b, 0.40f, pstigma * 0.75f);
                }
                a *= 0.22f + wingD * 0.10f;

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
