// ============================================================================
// procedural_textures5.cpp — 程序化昆虫翅膀贴图 (彻底重写v3)
// 10种昆虫，每种独特形态+纹理图案
//
// 贴图布局 (128×128): 单侧翅膀展开图
//   u (x轴→): 0=翅根(身体附着处) → 1=翅尖
//   v (y轴↑): 0=后缘(trailing edge) → 1=前缘(leading edge)
// ============================================================================
#include "procedural_textures.h"
#include "noise_engine.h"
#include "log.h"
#include <cmath>
#include <algorithm>
#include <cstring>

// 内嵌翅膀PNG数据 (由CMake从res/textures/*.png自动生成到build/insect_wing_data.h)
#if __has_include("insect_wing_data.h")
#include "insect_wing_data.h"
#define HAS_INSECT_WING_PNG 1
#else
#define HAS_INSECT_WING_PNG 0
#endif

// stb_image 声明 (实现在image_decoder.cpp)
extern "C" {
extern unsigned char* stbi_load_from_memory(const unsigned char* buffer, int len,
    int* x, int* y, int* channels_in_file, int desired_channels);
extern int stbi_info_from_memory(const unsigned char* buffer, int len,
    int* x, int* y, int* comp);
extern void stbi_image_free(void* retval_from_stbi_load);
}

namespace ptex {

static Texture makeTex(int w, int h) {
    Texture t; t.width = w; t.height = h;
    t.data.resize((size_t)w * h * 4, 0);
    return t;
}
static float clampf(float v, float lo, float hi){ return v<lo?lo:(v>hi?hi:v); }
static float smoothstepT(float t) { t = clampf(t, 0.0f, 1.0f); return t * t * (3 - 2 * t); }
static float smoothstepT(float a, float b, float x) { float t = clampf((x - a) / (b - a + 1e-6f), 0.0f, 1.0f); return t * t * (3 - 2 * t); }
static float quinticT(float t) { t = clampf(t, 0.0f, 1.0f); return t*t*t*(t*(t*6.0f-15.0f)+10.0f); }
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
// 翅膀形状函数 — 完全重写, 严格按风主规格
// ============================================================================
// 坐标系:
//   ux: 0=翅根(身体附着处) → 1=翅尖
//   uy: 0=下边缘(后缘) → 1=上边缘(前缘), 0.5=翅膀中轴
//
// 风主精确规格:
//   1. 翅根端口: 半圆, 直径=maxW/3 (半径=maxW/6) — 与翅尖相同
//   2. 上边缘(前缘): 从翅根半圆顶到翅尖半圆顶, 一条直线
//   3. 下边缘(后缘): 从翅根弧形膨胀, 在ux=0.25处达到最宽; 0.25→1直线收缩
//   4. 在ux=0.25处: 上半宽+下半宽 = maxW
//   5. 翅尖端口: 圆弧形过渡 (椭圆方程, sqrt曲线)
//   6. 上下非对称: 上30%/下70%
//   7. 全程凸出, 无内凹, 无尖角
// ============================================================================

static float wingAlpha(float ux, float uy, float maxW) {
    if (ux < 0.0f || ux > 1.0f) return 0;

    const float peakUx = 0.25f;

    // ---- 椭圆轮廓: 分段椭圆, 峰值在peakUx ----
    // sqrt(1-(1-t)^2)保证端部圆弧形(非尖刺非标准半圆)
    float halfWidth;
    if (ux <= peakUx) {
        float t = ux / peakUx;  // 0→1
        float oneMinusT = 1.0f - t;
        halfWidth = sqrtf(std::max(0.0f, 1.0f - oneMinusT * oneMinusT)) * maxW * 0.5f;
    } else {
        float t = (ux - peakUx) / (1.0f - peakUx);  // 0→1
        halfWidth = sqrtf(std::max(0.0f, 1.0f - t * t)) * maxW * 0.5f;
    }

    // ---- 上下非对称分配 ----
    // upperFrac大=弧线侧(后缘), lowerFrac小=直线侧(前缘)
    // 在贴图中uy<0.5=直线侧(靠近头部), uy>0.5=弧线侧(靠近尾部)
    const float upperFrac = 0.70f;  // uy>0.5侧: 弧线(后缘)
    const float lowerFrac = 0.30f;  // uy<0.5侧: 直线(前缘)
    float upperHW = halfWidth * upperFrac * 2.0f;
    float lowerHW = halfWidth * lowerFrac * 2.0f;

    // ---- 中轴居中 ----
    float peakUpperHW = maxW * 0.5f * upperFrac * 2.0f;
    float peakLowerHW = maxW * 0.5f * lowerFrac * 2.0f;
    float midY = (1.0f + peakLowerHW - peakUpperHW) * 0.5f;
    float upperUy = midY + upperHW;
    float lowerUy = midY - lowerHW;

    // ---- 抗锯齿 ----
    const float aa = 0.7f / 128.0f;
    if (uy > upperUy + aa || uy < lowerUy - aa) return 0;
    if (uy <= upperUy - aa && uy >= lowerUy + aa) return 1.0f;
    if (uy > upperUy) return clampf((upperUy + aa - uy) / (2.0f * aa), 0.0f, 1.0f);
    return clampf((uy - lowerUy + aa) / (2.0f * aa), 0.0f, 1.0f);
}

// --- 每种昆虫的翅膀形状 ---
// maxW = 最宽处总宽 (在[0,1]UV空间中的比例)

static float shapeMorpho(float ux, float uy) {       // 闪蝶: 大型蝶, 宽翅膀
    return wingAlpha(ux, uy, 0.90f);
}
static float shapeSwallowtail(float ux, float uy) {   // 凤蝶: 中大型蝶
    return wingAlpha(ux, uy, 0.72f);
}
static float shapePierid(float ux, float uy) {        // 粉蝶: 中型蝶
    return wingAlpha(ux, uy, 0.78f);
}
static float shapeMonarch(float ux, float uy) {       // 斑蝶: 大型蝶
    return wingAlpha(ux, uy, 0.85f);
}
static float shapeBee(float ux, float uy) {           // 蜜蜂: 窄翅
    return wingAlpha(ux, uy, 0.55f);
}
static float shapeBeetle(float ux, float uy) {        // 甲虫(鞘翅: 较窄椭圆)
    return wingAlpha(ux, uy, 0.48f);
}
static float shapeDragonfly(float ux, float uy) {     // 蜻蜓: 极窄长翅
    return wingAlpha(ux, uy, 0.40f);
}
static float shapeDamselfly(float ux, float uy) {     // 豆娘: 极窄长翅
    return wingAlpha(ux, uy, 0.35f);
}
static float shapeFantasy(float ux, float uy) {       // 炫彩蝶: 大型宽翅
    return wingAlpha(ux, uy, 0.88f);
}
static float shapePixie(float ux, float uy) {         // 小精灵: 中等翅
    return wingAlpha(ux, uy, 0.68f);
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

// v27b: 翅脉立体化 — 中心暗沟 + 两侧可选亮边
// vein: [0,1] 翅脉强度 (1=中心, 0=远离)
// darken: 暗化强度 (0=不变, 1=全黑)
// ridgeOn: 是否添加脊线高光(深色底适合, 浅色底不适合)
static void applyVein3D(float& r, float& g, float& b, float vein, float darken, bool ridgeOn = true) {
    if (vein <= 0.01f) return;
    // 中心暗化 (深邃的沟槽)
    float groove = smoothstepT(0.15f, 0.85f, vein);
    float dk = groove * darken;
    r *= mixf(1.0f, 0.25f, dk * 0.8f);
    g *= mixf(1.0f, 0.20f, dk * 0.8f);
    b *= mixf(1.0f, 0.15f, dk * 0.8f);
    // v27: 两侧亮边 (脊线高光 — 只在深色底上使用)
    if (ridgeOn) {
        float ridge = smoothstepT(0.12f, 0.35f, vein) * (1.0f - smoothstepT(0.35f, 0.65f, vein));
        float hl = ridge * darken * 0.4f;
        r += hl * 0.15f; g += hl * 0.15f; b += hl * 0.12f;
    }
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

// v22d: 有机鳞片粉末质感 — 多频Perlin叠加产生粉末颗粒感
// 参考照片edge_density=5-8, 当前=0.7-1.6 → 需增加4-5倍高频细节
static float scaleTexture(float ux, float uy, const NP& np, int variant) {
    float amp;
    switch(variant) {
        case 0:  amp=0.22f; break; // 闪蝶: 大幅度
        case 1:  amp=0.24f; break; // 凤蝶
        case 2:  amp=0.12f; break; // 粉蝶
        case 3:  amp=0.22f; break; // 斑蝶
        case 4:  amp=0.18f; break; // 蜜蜂
        case 5:  amp=0.15f; break; // 甲虫
        case 6:  amp=0.07f; break; // 蜻蜓
        case 7:  amp=0.07f; break; // 豆娘
        case 8:  amp=0.20f; break; // 炫彩蝶
        default: amp=0.18f; break; // 小精灵
    }

    // 多频噪声叠加 — 模拟鳞片粉末的颗粒感
    // v22f: 增加hash噪声层获取真正的高频细节 (Perlin在>0.3频率时太平滑)

    // Perlin层: 中低频色域变化
    float n_mid = np.r01(8, 8);   // ~8px
    float n_low = np.r02(3, 3);   // ~30px

    // Hash噪声: 1px无插值(锐利但低amplitude) + 中频插值 + Perlin低频
    auto hashRaw = [](int x, int y, uint32_t s) -> float {
        uint32_t h = (uint32_t)(x * 73856093u) ^ (uint32_t)(y * 19349663u) ^ s;
        h = (h ^ (h >> 13)) * 1274126177u;
        h = (h ^ (h >> 16));
        return (float)(h & 0xFFFF) / 65535.0f;
    };
    auto hashSmooth = [&](float fx, float fy, uint32_t s) -> float {
        int xi = (int)floorf(fx), yi = (int)floorf(fy);
        float u = fx - xi, v = fy - yi;
        u = u*u*(3-2*u); v = v*v*(3-2*v);
        float a = hashRaw(xi, yi, s), b = hashRaw(xi+1, yi, s);
        float c = hashRaw(xi, yi+1, s), d = hashRaw(xi+1, yi+1, s);
        return mixf(mixf(a,b,u), mixf(c,d,u), v);
    };
    // 1px: 无插值 (微粉末颗粒 — 低权重避免"磨砂"感)
    float h1 = hashRaw(np.px, np.py, 0x12345);
    // 3px: smoothstep插值 (鳞片级颗粒)
    float h3 = hashSmooth(np.px/3.0f, np.py/3.0f, 0x67890);
    // 6px: smoothstep插值 (中频)
    float h6 = hashSmooth(np.px/6.0f, np.py/6.0f, 0xABCDE);

    // 加权合成: 3px和6px为主(有机质感), 1px为辅(微颗粒)
    float scaleMod = (h1 - 0.5f) * amp * 0.5f    // 微颗粒 (低权重)
                   + (h3 - 0.5f) * amp * 1.0f    // 鳞片级 (主)
                   + (h6 - 0.5f) * amp * 0.8f    // 中频
                   + (n_mid - 0.5f) * amp * 0.5f // Perlin
                   + (n_low - 0.5f) * amp * 0.3f;// Perlin低频

    // 随机亮粒
    if (h1 > 0.95f) scaleMod += 0.08f;

    return clampf(1.0f + scaleMod, 0.60f, 1.40f);
}

// v22j: 色彩空间变化 — 对RGB做HSV微调 (模拟真实翅膀的色域变化)
// 参考照片: 4px色相Δ=15°, 16px色相std=48° — 远超纯亮度调制
static void colorJitter(float& r, float& g, float& b, const NP& np, int variant,
                         float hueRange, float satRange) {
    // 多频噪声驱动色相和饱和度变化
    float h1 = np.r01(6, 6);   // 中频色块
    float h2 = np.r02(12, 12); // 高频细节
    float s1 = np.r01(4, 7);   // 饱和度变化

    // 色相偏移 (以h1为主, h2为辅)
    float hueShift = (h1 - 0.5f) * hueRange + (h2 - 0.5f) * hueRange * 0.4f;

    // 饱和度调制
    float satMod = (s1 - 0.5f) * satRange * 2.0f;

    // RGB→HSV→调整→HSV→RGB
    float maxc = std::max(r, std::max(g, b));
    float minc = std::min(r, std::min(g, b));
    float delta = maxc - minc;
    if (delta < 0.001f || maxc < 0.01f) return; // 灰色/黑色不变

    float hue;
    if (maxc == r) hue = 60.0f * (fmodf((g - b) / delta, 6.0f));
    else if (maxc == g) hue = 60.0f * ((b - r) / delta + 2.0f);
    else hue = 60.0f * ((r - g) / delta + 4.0f);
    if (hue < 0) hue += 360.0f;

    float sat = delta / maxc;
    float val = maxc;

    hue += hueShift;
    if (hue < 0) hue += 360.0f;
    if (hue >= 360.0f) hue -= 360.0f;
    sat = clampf(sat + satMod, 0.0f, 1.0f);

    // HSV→RGB
    float c = val * sat;
    float hp = hue / 60.0f;
    float x = c * (1 - fabsf(fmodf(hp, 2) - 1));
    float m = val - c;
    if (hp < 1) { r=c+m; g=x+m; b=m; }
    else if (hp < 2) { r=x+m; g=c+m; b=m; }
    else if (hp < 3) { r=m; g=c+m; b=x+m; }
    else if (hp < 4) { r=m; g=x+m; b=c+m; }
    else if (hp < 5) { r=x+m; g=m; b=c+m; }
    else { r=c+m; g=m; b=x+m; }
}

// ============================================================================
// 内嵌蝴蝶PNG: 解码后按比例缩到单边≤128, 由atlas打包 (不预拼mega-texture)
// 水平翻转: 翅根PNG右 → 贴图左 (u=0=翅根)
// 垂直翻转: PNG顶 y=0 → Texture 顶; Texture y=0 = PNG底 (与旧mega blit一致)
// ============================================================================
#if HAS_INSECT_WING_PNG
static constexpr int kAtlasMaxDim = 128;

static void atlasFitWH(int pw, int ph, int* ow, int* oh) {
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    if (pw <= kAtlasMaxDim && ph <= kAtlasMaxDim) {
        *ow = pw; *oh = ph;
        return;
    }
    if (pw >= ph) {
        *ow = kAtlasMaxDim;
        *oh = std::max(1, (ph * kAtlasMaxDim + pw / 2) / pw);
        if (*oh > kAtlasMaxDim) *oh = kAtlasMaxDim;
    } else {
        *oh = kAtlasMaxDim;
        *ow = std::max(1, (pw * kAtlasMaxDim + ph / 2) / ph);
        if (*ow > kAtlasMaxDim) *ow = kAtlasMaxDim;
    }
}

static Texture resizeTexBilinear(const Texture& src, int nw, int nh) {
    Texture dst = makeTex(nw, nh);
    if (src.width <= 0 || src.height <= 0 || nw <= 0 || nh <= 0) return dst;
    for (int y = 0; y < nh; y++) {
        float fy = ((y + 0.5f) * (float)src.height / (float)nh) - 0.5f;
        int y0 = (int)floorf(fy);
        float ty = fy - (float)y0;
        int y1 = y0 + 1;
        if (y0 < 0) { y0 = 0; ty = 0.0f; }
        if (y1 >= src.height) y1 = src.height - 1;
        if (y0 >= src.height) y0 = src.height - 1;
        for (int x = 0; x < nw; x++) {
            float fx = ((x + 0.5f) * (float)src.width / (float)nw) - 0.5f;
            int x0 = (int)floorf(fx);
            float tx = fx - (float)x0;
            int x1 = x0 + 1;
            if (x0 < 0) { x0 = 0; tx = 0.0f; }
            if (x1 >= src.width) x1 = src.width - 1;
            if (x0 >= src.width) x0 = src.width - 1;
            const uint8_t* p00 = src.pixel(x0, y0);
            const uint8_t* p10 = src.pixel(x1, y0);
            const uint8_t* p01 = src.pixel(x0, y1);
            const uint8_t* p11 = src.pixel(x1, y1);
            uint8_t* d = dst.pixel(x, y);
            for (int c = 0; c < 4; c++) {
                float v = (1.0f - tx) * (1.0f - ty) * (float)p00[c]
                        + tx * (1.0f - ty) * (float)p10[c]
                        + (1.0f - tx) * ty * (float)p01[c]
                        + tx * ty * (float)p11[c];
                d[c] = (uint8_t)(v + 0.5f);
            }
        }
    }
    return dst;
}

struct EmbeddedWing {
    const unsigned char* data;
    size_t size;
};

static const EmbeddedWing kEmbeddedWings[6] = {
    {insect_wing_swallow_hind_data,  insect_wing_swallow_hind_size},
    {insect_wing_swallow_fore_data,  insect_wing_swallow_fore_size},
    {insect_wing_pierid_hind_data,   insect_wing_pierid_hind_size},
    {insect_wing_pierid_fore_data,   insect_wing_pierid_fore_size},
    {insect_wing_monarch_hind_data,  insect_wing_monarch_hind_size},
    {insect_wing_monarch_fore_data,  insect_wing_monarch_fore_size},
};

bool getEmbeddedInsectWingSize(int wingId, int* w, int* h) {
    if (wingId < 0 || wingId > 5) return false;
    const EmbeddedWing& e = kEmbeddedWings[wingId];
    if (!e.data || e.size < 8) return false;
    int pw = 0, ph = 0, pc = 0;
    if (!stbi_info_from_memory(e.data, (int)e.size, &pw, &ph, &pc)) return false;
    if (pw <= 0 || ph <= 0) return false;
    int aw = 0, ah = 0;
    atlasFitWH(pw, ph, &aw, &ah);
    if (w) *w = aw;
    if (h) *h = ah;
    return true;
}

Texture loadEmbeddedInsectWing(int wingId) {
    Texture empty;
    if (wingId < 0 || wingId > 5) return empty;
    const EmbeddedWing& e = kEmbeddedWings[wingId];
    if (!e.data || e.size < 8) return empty;
    int pw = 0, ph = 0, pc = 0;
    unsigned char* px = stbi_load_from_memory(e.data, (int)e.size, &pw, &ph, &pc, 4);
    if (!px || pw <= 0 || ph <= 0) return empty;
    Texture t = makeTex(pw, ph);
    for (int y = 0; y < ph; y++) {
        int dstY = ph - 1 - y;
        for (int x = 0; x < pw; x++) {
            int dstX = pw - 1 - x;
            const unsigned char* sp = px + (y * pw + x) * 4;
            uint8_t* dp = t.pixel(dstX, dstY);
            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = sp[3];
        }
    }
    stbi_image_free(px);
    int aw = 0, ah = 0;
    atlasFitWH(pw, ph, &aw, &ah);
    if (aw != pw || ah != ph)
        t = resizeTexBilinear(t, aw, ah);
    dbgPrint("[ptex] insect wing png id=%d native=%dx%d atlas=%dx%d (no mega)\n",
             wingId, pw, ph, t.width, t.height);
    return t;
}
#else
bool getEmbeddedInsectWingSize(int wingId, int* w, int* h) {
    (void)wingId;
    if (w) *w = 0;
    if (h) *h = 0;
    return false;
}
Texture loadEmbeddedInsectWing(int wingId) {
    (void)wingId;
    return Texture{};
}
#endif // HAS_INSECT_WING_PNG

// 主生成函数 (程序化昆虫; 蝴蝶PNG走 loadEmbeddedInsectWing)
// ============================================================================
Texture generateInsectVariant(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));

    const int sz = 128;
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
            if (variant == 0) { // ── 闪蝶 v24: 校准颜色+适度色块+可见鳞片 ──
                // v24核心: 修正HSV基值(参考照片H=200 S=0.28 V=0.79)
                // 取中间值: 更亮(V=0.72), 更青(H=200), 适度饱和(S=0.55)
                // 1. 翅基棕色
                float basalDist = sqrtf(ux*ux + (uy-0.5f)*(uy-0.5f)*0.5f);
                float basalMask = 1.0f - smoothstepT(0.03f, 0.18f, basalDist);
                // 2. 蓝色: 校准HSV + Worley适度色块(密度8, 色相±12°)
                float n_low = np.r01(4, 3);
                float n_mid = np.r02(9, 8);
                VoronoiResult wor = voronoi2D(ux, uy, 8.0f, seed + 777u);
                float cellHash = wor.cellX * 12.9898f + wor.cellY * 78.233f;
                cellHash = cellHash - floorf(cellHash);
                VoronoiResult wor2 = voronoi2D(ux, uy, 5.0f, seed + 999u);
                float cellHash2 = wor2.cellX * 7.1357f + wor2.cellY * 13.7913f;
                cellHash2 = cellHash2 - floorf(cellHash2);
                // v25校准: H=191°(青蓝) S=0.53 V=0.70 (参照照片189°±16, 0.54, 0.69)
                float blueH = 191.0f + (cellHash - 0.5f) * 18.0f
                            + (cellHash2 - 0.5f) * 10.0f;
                float centerGloss = clampf(1.0f - fabsf(uy - 0.5f) * 1.5f, 0.0f, 1.0f);
                float blueV = 0.64f + ux * 0.08f + centerGloss * 0.06f
                            + (cellHash - 0.5f) * 0.08f + (n_low - 0.5f) * 0.04f;
                blueV = clampf(blueV, 0.52f, 0.82f);
                float blueS = 0.54f + cellHash2 * 0.08f - basalMask * 0.10f;
                hsv2rgb(blueH, blueS, blueV, r, g, b);
                // 3. 鳞片质感 (恢复全幅度 — 可见粉末感)
                float sc = scaleTexture(ux, uy, np, 0);
                r *= sc; g *= sc; b *= sc;
                // 4. 中轴高光带 (闪蝶标志: 结构色金属反光)
                float gloss = pow(centerGloss, 1.5f);
                float glossN = np.r02(5, 3) * 0.3f + 0.7f;
                r += gloss * glossN * 0.15f;
                g += gloss * glossN * 0.25f;
                b += gloss * glossN * 0.35f;
                // 5. 棕色翅基
                float br3, bg3, bb3;
                hsv2rgb(30.0f, 0.65f, 0.10f, br3, bg3, bb3);
                r = mixf(r, br3, basalMask * 0.92f);
                g = mixf(g, bg3, basalMask * 0.92f);
                b = mixf(b, bb3, basalMask * 0.92f);
                // 6. 翅脉 (适度可见)
                float v = wingVeins(ux, uy, np, 0.12f, 0.005f);
                applyVein3D(r, g, b, v, 0.30f, false); // 闪蝶: 关闭亮边(浅蓝底太显眼)
                // 7. 宽深色边 (占翅膀面积20%)
                float edge2 = 1.0f - wingD;
                float rimNoise = np.r01(15, 15) * 0.3f;
                float rim = smoothstepT(0.25f, 0.45f + rimNoise * 0.08f, edge2);
                r = mixf(r, 0.02f, rim * 0.96f);
                g = mixf(g, 0.015f, rim * 0.96f);
                b = mixf(b, 0.01f, rim * 0.96f);
                a *= 0.96f;

            } else if (variant == 1) { // ── 凤蝶 v24: 近黑底+校准蓝域+Worley色块 ──
                // v24核心: 校准蓝色HSV(H=225 S=0.50 V=0.68), 恢复Worley色块
                // 1. 近黑底色
                r = 0.04f; g = 0.03f; b = 0.04f;
                // 2. 蓝色域: 中央带状 (非全翅覆盖)
                float bandEnd = 0.78f;
                float bandMask = smoothstepT(0.02f, 0.06f, ux) * (1.0f - smoothstepT(bandEnd - 0.05f, bandEnd, ux));
                float centerW = 1.0f - fabsf(uy - 0.5f) * 1.6f;
                centerW = clampf(centerW, 0.0f, 1.0f);
                float bn_low = np.r01(5, 4);
                // Worley色块 (凤蝶: 被翅脉分割的蓝鳞格子)
                VoronoiResult wor_s = voronoi2D(ux, uy, 7.0f, seed + 888u);
                float sCellH = wor_s.cellX * 12.9898f + wor_s.cellY * 78.233f;
                sCellH = sCellH - floorf(sCellH);
                float blueStrength = bandMask * centerW * (0.95f + bn_low * 0.05f);
                blueStrength = clampf(blueStrength, 0.0f, 1.0f);
                // v25校准: H=213°±8 S=0.78 V=0.78 (参照照片211°±8, 0.77, 0.80)
                float blueH = 213.0f + (sCellH - 0.5f) * 10.0f + (bn_low - 0.5f) * 6.0f;
                float blueV = 0.76f + bn_low * 0.06f + centerW * 0.04f + (sCellH - 0.5f) * 0.04f;
                float blueS = 0.78f + sCellH * 0.06f;
                float br2, bg2, bb2;
                hsv2rgb(blueH, blueS, blueV, br2, bg2, bb2);
                r = mixf(r, br2, blueStrength);
                g = mixf(g, bg2, blueStrength);
                b = mixf(b, bb2, blueStrength);
                // 3. 鳞片质感 (恢复全幅度)
                float sc = scaleTexture(ux, uy, np, 1);
                r *= sc; g *= sc; b *= sc;
                // 4. 翅脉 (在蓝域中清晰可见的黑色格子 — 凤蝶标志)
                float v = wingVeins(ux, uy, np, 0.7f, 0.008f);
                applyVein3D(r, g, b, v, 0.85f);
                // 5. 亚缘白斑 (沿外缘内侧)
                if (ux > bandEnd - 0.06f) {
                    float subMargY = fabsf(uy - 0.5f) * 2.0f;
                    if (subMargY > 0.20f) {
                        for (int sp = 0; sp < 7; sp++) {
                            float sx = bandEnd - 0.02f + sp * 0.06f + (np.r01(sp+7, 3) - 0.5f) * 0.04f;
                            float sd = fabsf(ux - sx);
                            if (sd < 0.022f) {
                                float ss = 1.0f - smoothstepT(0.010f, 0.022f, sd);
                                r = mixf(r, 0.75f, ss * 0.65f);
                                g = mixf(g, 0.72f, ss * 0.65f);
                                b = mixf(b, 0.58f, ss * 0.65f);
                            }
                        }
                    }
                }
                // 6. 宽黑边 (带噪声波浪)
                float edge = 1.0f - wingD;
                float rimN = np.r01(18, 18) * 0.25f;
                float rim = smoothstepT(0.30f, 0.48f + rimN * 0.06f, edge);
                r = mixf(r, 0.03f, rim * 0.94f);
                g = mixf(g, 0.02f, rim * 0.94f);
                b = mixf(b, 0.03f, rim * 0.90f);
                if (ux < 0.04f) { r *= 0.3f; g *= 0.3f; b *= 0.3f; }
                a *= 0.95f;

            } else if (variant == 2) { // ── 粉蝶 v21: 淡黄底+多频变化+前翅顶角黑斑 ──
                // 真实粉蝶: 柠檬黄/淡黄底, 前翅顶角大黑斑, 中室黑点, 后翅较圆
                // 1. 黄色底色 (多频Perlin变化: 基部偏白→外侧偏黄)
                float yN_low = np.r01(4, 4);
                float yN_mid = np.r02(10, 10);
                float basalW = 1.0f - smoothstepT(0.0f, 0.15f, ux);
                float yellowH = 53.0f + yN_low * 8.0f - ux * 3.0f;
                float yellowS = 0.45f + yN_low * 0.08f + yN_mid * 0.04f - basalW * 0.10f;
                float yellowV = 0.90f + basalW * 0.06f - ux * 0.02f + (yN_low - 0.5f) * 0.03f;
                hsv2rgb(yellowH, yellowS, yellowV, r, g, b);
                // 2. 鳞片质感 (恢复全幅度)
                float sc = scaleTexture(ux, uy, np, 2);
                r *= sc; g *= sc; b *= sc;
                // 3. 前翅顶角大黑斑 (v27: 更锐利边界)
                if (ux > 0.45f) {
                    float tipT = (ux - 0.45f) / 0.55f;
                    float tipUy = smoothstepT((uy - 0.28f) / 0.55f);
                    float tipNoise = np.r01(8, 8) * 0.10f;
                    float tipMask = smoothstepT(tipT * (0.85f + tipNoise) - tipNoise*0.5f) * tipUy;
                    r = mixf(r, 0.05f, tipMask * 0.98f);
                    g = mixf(g, 0.04f, tipMask * 0.98f);
                    b = mixf(b, 0.02f, tipMask * 0.98f);
                }
                // 4. 中室黑斑 (v27: 更锐利边界)
                float dotD = sqrtf((ux-0.42f)*(ux-0.42f)*3.0f + (uy-0.42f)*(uy-0.42f)*1.5f);
                if (dotD < 0.14f) {
                    float ds = 1.0f - smoothstepT(0.04f, 0.10f, dotD);
                }
                // 5. 翅脉 (3D凹凸, 淡褐色, 降低密度)
                float v = wingVeins(ux, uy, np, 0.3f, 0.006f);
                applyVein3D(r, g, b, v, 0.35f, false); // 粉蝶: 关闭亮边(浅色底)
                // 6. 外缘微暗化 (带噪声)
                float rimN = np.r01(15, 15) * 0.2f;
                float rim = smoothstepT((1.0f-wingD) * (2.5f + rimN));
                r *= 1.0f - rim*0.15f; g *= 1.0f - rim*0.15f; b *= 1.0f - rim*0.10f;
                a *= 0.93f;

            } else if (variant == 3) { // ── 斑蝶 v23: 鲜艳橙底+清晰黑翅脉+宽黑边+白点 ──
                // 真实斑蝶: 鲜艳橙红底55%, 粗黑放射翅脉30%, 宽黑边, 双排白点
                // v23核心: 橙色更鲜艳, 删除Worley/colorJitter, 翅脉更平滑
                // 1. 鲜艳橙色底色 (平滑渐变, 非噪声驱动)
                float oN_low = np.r01(3, 3);
                float orangeHue = 33.0f - ux * 1.5f + (oN_low - 0.5f) * 4.0f;
                float orangeV = 0.88f - (1.0f - wingD) * 0.04f + (oN_low - 0.5f) * 0.03f;
                float orangeS = 0.85f;
                hsv2rgb(orangeHue, orangeS, orangeV, r, g, b);
                // 2. 鳞片质感 (恢复全幅度)
                float sc = scaleTexture(ux, uy, np, 3);
                r *= sc; g *= sc; b *= sc;
                // 3. 黑色放射翅脉: 8条, 细而清晰 (斑蝶标志: 网状分割)
                {
                    float veinAlpha = 0.0f;
                    int nVeins = 8;
                    for (int k = 0; k < nVeins; k++) {
                        float frac = (float)k / (float)(nVeins - 1);
                        float tipY = 0.06f + frac * 0.88f;
                        float rootY = 0.50f;
                        float bendA = (np.r01(k+3, k+2) - 0.5f) * 0.03f;
                        float midY = mixf(rootY, tipY, 0.7f) + bendA;
                        float px2 = ux - 0.02f;
                        float t = clampf(px2 / 0.98f, 0.0f, 1.0f);
                        float omt = 1.0f - t;
                        float veinY = omt*omt*rootY + 2.0f*omt*t*midY + t*t*tipY;
                        float d = fabsf(uy - veinY);
                        float thickness = 0.016f * (1.0f - t * 0.35f);
                        if (d < thickness)
                            veinAlpha = std::max(veinAlpha, 1.0f - d / thickness);
                    }
                    // 中室 (粗框)
                    if (ux > 0.05f && ux < 0.32f) {
                        float cellTop = 0.64f, cellBot = 0.36f;
                        float dT = fabsf(uy - cellTop), dB = fabsf(uy - cellBot);
                        if (dT < 0.022f) veinAlpha = std::max(veinAlpha, 1.0f - dT / 0.022f);
                        if (dB < 0.022f) veinAlpha = std::max(veinAlpha, 1.0f - dB / 0.022f);
                    }
                    if (fabsf(ux - 0.32f) < 0.018f && uy > 0.36f && uy < 0.64f)
                        veinAlpha = std::max(veinAlpha, 1.0f - fabsf(ux - 0.32f) / 0.018f);
                    r = mixf(r, 0.03f, veinAlpha * 0.95f);
                    g = mixf(g, 0.02f, veinAlpha * 0.95f);
                    b = mixf(b, 0.008f, veinAlpha * 0.95f);
                }
                // 4. 宽黑边 (v26: 更宽, Vision反馈"缺宽黑边")
                float edgeDist = 1.0f - wingD;
                float rimN = np.r01(12, 12) * 0.25f;
                float rim = smoothstepT(0.22f, 0.40f + rimN * 0.06f, edgeDist);
                r = mixf(r, 0.02f, rim * 0.97f);
                g = mixf(g, 0.012f, rim * 0.97f);
                b = mixf(b, 0.005f, rim * 0.97f);
                // 5. 白点: 大而清晰, 沿黑边内侧双排 (斑蝶标志!)
                {
                    const float spots[9][3] = {
                        {0.10f, 0.82f, 0.18f},
                        {0.20f, 0.85f, 0.15f},
                        {0.32f, 0.83f, 0.17f},
                        {0.44f, 0.78f, 0.22f},
                        {0.55f, 0.72f, 0.28f},
                        {0.66f, 0.65f, 0.35f},
                        {0.77f, 0.58f, 0.42f},
                        {0.87f, 0.53f, 0.47f},
                        {0.94f, 0.50f, 0.50f},
                    };
                    for (int sp = 0; sp < 9; sp++) {
                        float dx = ux - spots[sp][0];
                        float dy1 = uy - spots[sp][1];
                        float sd1 = sqrtf(dx*dx + dy1*dy1);
                        if (sd1 < 0.030f && rim > 0.05f) {
                            float ss = 1.0f - smoothstepT(0.008f, 0.022f, sd1);
                            r = mixf(r, 0.95f, ss * 0.95f);
                            g = mixf(g, 0.93f, ss * 0.95f);
                            b = mixf(b, 0.88f, ss * 0.95f);
                        }
                        float dy2 = uy - spots[sp][2];
                        float sd2 = sqrtf(dx*dx + dy2*dy2);
                        if (sd2 < 0.030f && rim > 0.05f) {
                            float ss = 1.0f - smoothstepT(0.008f, 0.022f, sd2);
                            r = mixf(r, 0.95f, ss * 0.95f);
                            g = mixf(g, 0.93f, ss * 0.95f);
                            b = mixf(b, 0.88f, ss * 0.95f);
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
                float sc = scaleTexture(ux, uy, npSym, 4);
                r *= sc; g *= sc; b *= sc;
                // 透明度: 翅根0.55→翅尖0.15 (真实蜜蜂翅半透明)
                a *= (0.15f + basalF * 0.40f + wingD * 0.25f);

            } else if (variant == 5) { // ── 甲虫 v20: 金属虹彩鞘翅 (镜像对称) ──
                // 真实甲虫鞘翅: 金属色, 色彩沿体长变化
                // 色相: 从绿(140°)到铜紫(300°)沿翅长渐变
                float hueShift = npSym.r01(4, 7) * 40.0f + ux * 80.0f;
                float baseHue = 140.0f + hueShift;
                float br, bg, bb;
                hsv2rgb(baseHue, 0.68f, 0.35f + wingD * 0.30f, br, bg, bb);
                r = br; g = bg; b = bb;
                // 鳞片微纹理
                float sc2 = scaleTexture(ux, uy, npSym, 5);
                r *= sc2; g *= sc2; b *= sc2;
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
                float sc = scaleTexture(ux, uy, npSym, 8);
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
                // 风主钦定初始颜色: 黄色 FFDF07 = RGB(255,223,7) = HSV(52°,0.97,1.0)
                // 色相锁定在金黄色, 仅保留轻微明度/饱和度抖动避免死板
                float hue = 52.0f + npSym.r01(3, 3) * 12.0f;
                float br, bg, bb;
                hsv2rgb(hue, 0.95f, 0.92f + wingD * 0.08f, br, bg, bb);
                r = br; g = bg; b = bb;
                float sc = scaleTexture(ux, uy, npSym, 9);
                r *= sc * 1.10f; g *= sc * 1.10f; b *= sc * 1.10f;
                // 翅缘发光 (金黄色, 保持色相不偏紫)
                float edge = 1.0f - wingD;
                r += edge * 0.42f; g += edge * 0.34f; b += edge * 0.05f;
                // 柔和光斑 (暖黄)
                float glow = npSym.r02(6, 6);
                r += glow * 0.22f; g += glow * 0.18f; b += glow * 0.02f;
                // 翅尖闪光 (仅在翅膀边缘附近, 避免矩形亮块)
                if (ux > 0.4f && wingD < 0.5f) { r += 0.42f * (1.0f-wingD); g += 0.33f * (1.0f-wingD); b += 0.03f * (1.0f-wingD); }
                // 风主反馈: 透明度太高 → alpha上限 0.55→0.85 (柔光翅但实体感)
                a *= 0.85f;
            }

            // v21: 伪3D凹凸光照 — 模拟鳞片粉末的立体感
            // 翅面中轴亮(凸起反光), 边缘暗(凹陷阴影)
            if (variant <= 3 || variant >= 8) { // 蝶类
                float bumpGloss = 1.0f - fabsf(uy - 0.5f) * 1.8f;
                bumpGloss = clampf(bumpGloss, 0.0f, 1.0f);
                bumpGloss = pow(bumpGloss, 0.7f);
                // 微噪声调制 (鳞片随机反光)
                float bumpNoise = np.r01(30, 30) * 0.5f + np.r02(50, 50) * 0.3f + 0.2f;
                r += bumpGloss * bumpNoise * 0.06f;
                g += bumpGloss * bumpNoise * 0.07f;
                b += bumpGloss * bumpNoise * 0.08f;
            }
            // v22: 有机边缘 — 噪声扰动+扇贝状翅缘
            // 真实蝴蝶翅缘: 波浪形/锯齿状, 不是平滑曲线
            if (wingD < 0.12f) {
                // 沿翅缘方向的周期性波浪 (扇贝边)
                float waveFreq = 18.0f; // 约18个扇贝
                float waveAngle = atan2f(uy - 0.5f, ux - 0.02f);
                float scallop = sinf(waveAngle * waveFreq + np.r01(8, 8) * 6.0f) * 0.5f + 0.5f;
                // 高频噪声 (缘毛/不规则)
                float edgeNoise = np.r01(20, 20) * 0.3f + np.r02(40, 40) * 0.2f;
                float edgeThresh = 0.02f + edgeNoise * 0.04f + scallop * 0.03f;
                float edgeFade = smoothstepT(wingD / (edgeThresh + 0.02f));
                a *= edgeFade;
            }

            if (a > 0.008f) setPx(t, px, py, r, g, b, a);
        }
    }
    return t;
}

// ============================================================================
// generateWorleyFlow — Worley流光噪音纹理 (无缝平铺, 供炫彩蝶UV动画)
// R=F1(最近特征点距离), G=F2-F1(细胞壁), B=方向梯度, A=1
// 使用voronoi2DTiled确保无缝平铺
// ============================================================================
Texture generateWorleyFlow(int width, int height) {
    Texture t = makeTex(width, height);
    // 网格密度: 8x8细胞 → 每细胞约16px, 适合128px纹理
    const int gridN = 8;
    for (int py = 0; py < height; py++) {
        for (int px = 0; px < width; px++) {
            float u = (float)px / width * gridN;
            float v = (float)py / height * gridN;
            VoronoiResult vor = voronoi2DTiled(u, v, gridN, 42, 0.85f);
            float f1 = clampf(vor.f1 / 1.2f, 0.0f, 1.0f);     // 归一化
            float edge = clampf(vor.edge / 0.8f, 0.0f, 1.0f); // 细胞壁强度
            // 方向梯度: 用cellX/cellY编码方向 (供shader做各向异性流光)
            float dirX = vor.cellX - floorf(vor.cellX);
            float dirY = vor.cellY - floorf(vor.cellY);
            setPx(t, px, py, f1, edge, (dirX + 1.0f) * 0.5f, 1.0f);
        }
    }
    return t;
}

// ============================================================================
// generatePerlinNormalCPU — 256x256 Perlin法线贴图 CPU生成 (#1599)
// 数据与 ensurePerlinNormalTex/savePerlinCache 完全一致:
//   RGBA = (height, dhdx, dhdy, 1), 8周期/轴tiling, fbm(4 octave)
// ============================================================================
Texture generatePerlinNormalCPU() {
    const int W = 256, H = 256;
    Texture tex = makeTex(W, H);
    PerlinNoise2D perlin(42);
    // 生成height field: 8个周期/轴, 使用fbm(4 octave)模拟perlin3D的细节
    std::vector<float> height((size_t)W * H);
    const float freq = 8.0f;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            float fx = (float)x / W * freq;
            float fy = (float)y / H * freq;
            height[(size_t)y * W + x] = fbm2D(perlin, fx, fy, 4);
        }
    }
    // 梯度: dh/dx_noise ≈ (h[x+1] - h[x]) * W * freq (差分→导数)
    const float gradScale = (float)W / freq; // = 32
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            float h = height[(size_t)y * W + x];
            float hx = height[(size_t)y * W + ((x + 1) % W)];
            float hy = height[(size_t)((y + 1) % H) * W + x];
            float dhdx = (hx - h) * gradScale;
            float dhdy = (hy - h) * gradScale;
            // 梯度范围约[-4,4], 用/4编码到[0,1]
            setPx(tex, x, y,
                  clampf(h * 0.5f + 0.5f, 0.0f, 1.0f),
                  clampf(dhdx * 0.25f + 0.5f, 0.0f, 1.0f),
                  clampf(dhdy * 0.25f + 0.5f, 0.0f, 1.0f),
                  1.0f);
        }
    }
    return tex;
}

} // namespace ptex
