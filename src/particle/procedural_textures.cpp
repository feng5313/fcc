// ============================================================================
// procedural_textures.cpp — 程序化贴图生成器实现 (Part 1: 树叶+花瓣+纸张)
// 高质量真实感生成器, 使用SDF形状函数+植物学叶脉模式
// ============================================================================
#include "procedural_textures.h"
#include "noise_engine.h"
#include <cmath>
#include <cstring>
#include <algorithm>

namespace ptex {

// ============================================================================
// 辅助：初始化Texture
// ============================================================================
static Texture makeTex(int w, int h) {
    Texture t;
    t.width = w;
    t.height = h;
    t.data.resize((size_t)w * h * 4, 0);
    return t;
}

// ============================================================================
// 柏林噪声纹理
// ============================================================================
Texture generatePerlin(int w, int h, uint32_t seed, float scale, int octaves) {
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(seed);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w * scale;
            float fy = (float)y / h * scale;
            float n = fbm2D(perlin, fx, fy, octaves);
            float v = clamp01(n * 0.5f + 0.5f);
            uint8_t* p = t.pixel(x, y);
            p[0] = p[1] = p[2] = (uint8_t)(v * 255);
            p[3] = 255;
        }
    }
    return t;
}

// ============================================================================
// 叶形SDF (Signed Distance Field) — 返回正值=内部, 负值=外部
// 归一化坐标 nx,ny ∈ [-1,1], y正方向=叶尖方向
// ============================================================================

// 卵形叶(标准阔叶): 基部圆, 逐渐变尖
static float leafOvate(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / aspect; // 宽方向缩放
    // 基础椭圆
    float r = sqrtf(ax * ax + ny * ny);
    // 顶部收尖: y>0时宽度收窄
    float tipNarrow = 1.0f - std::max(0.0f, ny) * 0.5f;
    // 基部微圆: y<0时略宽
    float baseWide = 1.0f + std::max(0.0f, -ny) * 0.15f;
    // 锯齿边缘: 沿角度方向波动
    float angle = atan2f(ny, ax + 0.001f);
    float teeth = sinf(angle * 12.0f + seed) * serration * 0.08f;
    float shape = tipNarrow * baseWide + teeth;
    return shape - r;
}

// 心形叶: 基部有凹陷
static float leafCordate(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / aspect;
    // 心形: 顶部圆润, 底部中央有V形凹陷(茎部)
    float r = sqrtf(ax * ax + ny * ny);
    // 底部凹陷: ny < -0.3时, 中央(nx≈0)位置内凹
    float bottomNotch = 0.0f;
    if (ny < -0.2f) {
        float notchDepth = clamp01((-ny - 0.2f) / 0.8f); // 0→1, 越靠底部越深
        bottomNotch = clamp01(1.0f - fabsf(nx) * 4.0f) * notchDepth * 0.5f;
    }
    // 顶部稍尖
    float tipNarrow = 1.0f - std::max(0.0f, ny - 0.5f) * 0.3f;
    // 轻微锯齿
    float angle = atan2f(ny, ax + 0.001f);
    float teeth = sinf(angle * 8.0f + seed) * serration * 0.05f;
    float shape = tipNarrow - bottomNotch + teeth;
    return shape - r;
}

// 掌状叶(枫叶): 鸡爪形 — 5-7深裂, 裂片锐尖, 裂口深达中部
static float leafPalmate(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / aspect;
    float r = sqrtf(ax * ax + ny * ny);
    float angle = atan2f(ny, ax + 0.001f);
    // 枫叶鸡爪形: 5个深裂片, 裂口深(从叶缘延伸到60%深处)
    // 裂片方向: 中间最上(0°=90度角), 左右各±55°, 再±110°
    // 使用尖锐的高斯峰模拟裂片(窄而尖)
    float lobePattern = 0.0f;
    float lobes[7] = {0.0f, 0.65f, -0.65f, 1.15f, -1.15f, 1.7f, -1.7f};
    float lobeStrengths[7] = {0.32f, 0.30f, 0.30f, 0.26f, 0.26f, 0.18f, 0.18f};
    for (int i = 0; i < 7; i++) {
        float da = angle - lobes[i];
        da = atan2f(sinf(da), cosf(da));
        // 尖锐峰: 宽度0.22(窄), 使裂片边缘锐利
        float w = 0.22f;
        float peak = std::max(0.0f, 1.0f - (da*da)/(w*w));
        lobePattern += peak * peak * lobeStrengths[i];
    }
    // 深裂谷: 在裂片之间(y方向)有V形凹槽, 从外缘向内延伸
    float valleyPattern = 0.0f;
    float valleys[6] = {0.33f, -0.33f, 0.9f, -0.9f, 1.45f, -1.45f};
    for (int i = 0; i < 6; i++) {
        float da = angle - valleys[i];
        da = atan2f(sinf(da), cosf(da));
        // 谷从外缘(r大)向内延伸到r≈0.4
        float valleyDepth = clamp01((1.0f - r * 2.5f)) * 0.3f;
        valleyPattern += std::max(0.0f, 1.0f - fabsf(da)/0.15f) * valleyDepth;
    }
    float shape = 0.58f + lobePattern - valleyPattern;
    // 尖锯齿(枫叶特征)
    float teeth = sinf(angle * 18.0f + seed) * serration * 0.06f;
    shape += teeth;
    return shape - r;
}

// 披针形叶(柳叶): 窄长
static float leafLanceolate(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / (aspect * 0.5f); // 更窄
    float r = sqrtf(ax * ax + ny * ny);
    // 两端收尖
    float tipNarrow = 1.0f - fabsf(ny) * 0.3f;
    // 全缘(无锯齿或微锯齿)
    float angle = atan2f(ny, ax + 0.001f);
    float teeth = sinf(angle * 20.0f + seed) * serration * 0.03f;
    float shape = tipNarrow + teeth;
    return shape - r;
}

// 扇形叶(银杏): 典型银杏 — 底部细柄, 上部宽扇形, 顶部中央有明显V形凹陷
static float leafFan(float nx, float ny, float aspect, float serration, float seed) {
    // 银杏叶坐标系: ny>0 = 叶片上部(扇形展开), ny<0 = 茎部(极窄)
    float r = sqrtf(nx * nx + ny * ny);
    // 底部茎: ny<-0.3时极窄
    float stemNarrow = 1.0f;
    if (ny < -0.2f) {
        stemNarrow = 0.15f + clamp01((ny + 0.8f) / 0.6f) * 0.25f; // 底部极窄
    }
    // 上部扇形: ny>0时快速展开
    float fanWidth = stemNarrow;
    if (ny > -0.2f) {
        // 扇形展开: 使用角度限制(只在~120°范围内有形状)
        float angle = atan2f(ny, nx + 0.001f);
        // 限制到上半部扇形区域(±70°from vertical)
        float fanAngle = fabsf(angle - 1.5708f); // 距离垂直方向(90°)的偏差
        float fanSpread = clamp01(1.0f - fanAngle / 1.4f); // ±80°
        fanWidth = 0.25f + std::max(0.0f, ny) * 1.3f * fanSpread;
        // 底部圆滑过渡
        if (ny < 0.1f) fanWidth = std::max(fanWidth, 0.12f + (ny + 0.2f) * 0.5f);
    }
    // 顶部中央V形凹陷(银杏最典型特征)
    float topNotch = 0.0f;
    if (ny > 0.3f) {
        // V形: 中央(nx≈0)深, 两侧浅
        float notchDepth = clamp01((ny - 0.3f) / 0.7f) * 0.45f;
        topNotch = clamp01(1.0f - fabsf(nx) * 3.5f) * notchDepth;
    }
    // 顶部边缘波浪(银杏边缘有不规则波纹)
    float edgeRipple = 0.0f;
    if (ny > 0.5f) {
        float angle = atan2f(ny, nx + 0.001f);
        edgeRipple = sinf(angle * 8.0f + seed) * serration * 0.04f;
    }
    float shape = fanWidth - topNotch + edgeRipple;
    return shape - r;
}

// 针形叶(松针): 窄线形
static float leafNeedle(float nx, float ny, float aspect, float serration, float seed) {
    // 松针: 窄椭圆, 两端尖
    float ax = nx / (aspect * 0.35f);
    float r = sqrtf(ax * ax + ny * ny);
    float tipNarrow = 1.0f - fabsf(ny) * 0.3f;
    return tipNarrow - r;
}

// 倒披针形(竹叶): 基部窄, 上部宽, 顶端尖
static float leafOblanceolate(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / (aspect * 0.6f);
    float r = sqrtf(ax * ax + ny * ny);
    // 下部窄上部宽
    float widthMod = 0.55f + std::max(0.0f, ny) * 0.6f;
    // 顶端收尖
    float tipNarrow = 1.0f - std::max(0.0f, ny - 0.6f) * 0.8f;
    float shape = widthMod * tipNarrow;
    return shape - r;
}

// 三出复叶(三叶草): 3个心形小叶从中心辐射
static float leafTrifoliate(float nx, float ny, float aspect, float serration, float seed) {
    // 三个小叶方向: 上, 左下45°, 右下45°
    float angles[3] = {1.5708f, 3.9270f, 5.4978f}; // 90°, 225°, 315°
    float best = -1e10f;
    for (int i = 0; i < 3; i++) {
        // 旋转坐标到小叶坐标系
        float ca = cosf(angles[i]), sa = sinf(angles[i]);
        // 小叶中心偏移
        float cx = cosf(angles[i]) * 0.35f;
        float cy = sinf(angles[i]) * 0.35f;
        float lx = (nx - cx) * ca + (ny - cy) * sa;
        float ly = -(nx - cx) * sa + (ny - cy) * ca;
        // 缩放到小叶尺寸
        lx /= 0.5f; ly /= 0.5f;
        // 心形小叶
        float r = sqrtf(lx * lx + ly * ly);
        float tipNarrow = 1.0f - std::max(0.0f, ly - 0.5f) * 0.4f;
        float bottomNotch = 0.0f;
        if (ly < -0.3f) {
            bottomNotch = clamp01(1.0f - fabsf(lx) * 5.0f) * clamp01((-ly - 0.3f) / 0.7f) * 0.4f;
        }
        float shape = tipNarrow - bottomNotch;
        best = std::max(best, shape - r);
    }
    return best;
}

// 箭形(慈姑): 箭头形, 基部有后掠裂片
static float leafSagittate(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / aspect;
    float r = sqrtf(ax * ax + ny * ny);
    // 上部箭头: 中间宽, 顶部尖
    float upperShape = 0.7f + std::max(0.0f, ny) * 0.4f - std::max(0.0f, ny - 0.4f) * 1.2f;
    // 下部后掠裂片: 两个向下外展的小翅
    float lowerLobes = 0.0f;
    if (ny < -0.2f) {
        float ly = -ny - 0.2f; // 0~0.8
        float lobeWidth = clamp01(ly * 2.0f) * clamp01(1.0f - ly * 1.2f);
        lowerLobes = lobeWidth * (fabsf(ax) * 0.8f + 0.2f);
        // 限制到外侧
        if (fabsf(ax) < 0.2f) lowerLobes *= fabsf(ax) / 0.2f;
    }
    float shape = upperShape + lowerLobes;
    return shape - r;
}

// 椭圆形(桂花): 简单光滑椭圆, 全缘
static float leafElliptic(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / aspect;
    float r = sqrtf(ax * ax + ny * ny);
    // 基本椭圆, 两端略收窄
    float tipNarrow = 1.0f - fabsf(ny) * 0.15f;
    // 全缘: 无锯齿
    return tipNarrow - r;
}

// 通用叶形SDF dispatcher
static float leafSDF(float nx, float ny, const LeafParams& p) {
    switch (p.shape) {
        case LEAF_OVATE:        return leafOvate(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
        case LEAF_CORDATE:      return leafCordate(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
        case LEAF_PALMATE:      return leafPalmate(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
        case LEAF_LANCEOLATE:   return leafLanceolate(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
        case LEAF_FAN:          return leafFan(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
        case LEAF_NEEDLE:       return leafNeedle(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
        case LEAF_OBLANCEOLATE: return leafOblanceolate(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
        case LEAF_TRIFOILATE:   return leafTrifoliate(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
        case LEAF_SAGITTATE:    return leafSagittate(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
        case LEAF_ELLIPTIC:     return leafElliptic(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
        default:                return leafOvate(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
    }
}

// ============================================================================
// 叶脉计算 — 返回距最近叶脉的距离 [0,1], 0=叶脉上
// ============================================================================

// 羽状脉序(主脉+侧脉): 大多数阔叶
static float venationPinnate(float nx, float ny, int numVeins, float seed) {
    float minDist = 1e10f;
    // 主脉(中央竖线)
    minDist = std::min(minDist, fabsf(nx) * 10.0f);
    // 侧脉: 从主脉向两侧斜上方分支
    for (int v = 1; v <= numVeins; v++) {
        float vy = -0.85f + (float)v / (numVeins + 1) * 1.6f; // 沿主脉分布
        float sign1 = 1.0f, sign2 = -1.0f;
        for (int side = 0; side < 2; side++) {
            float s = side == 0 ? sign1 : sign2;
            // 侧脉从(0,vy)出发, 向(s方向, 叶尖方向)延伸
            float dx = nx - 0.0f;
            float dy = ny - vy;
            // 侧脉角度 ~45度
            float veinLen = sqrtf(dx * dx + dy * dy);
            // 投影到侧脉方向
            float angle = 0.6f + (float)v * 0.02f; // 基础角度~35-45度
            float vdx = s * cosf(angle);
            float vdy = sinf(angle);
            // 点到线段距离
            float proj = dx * vdx + dy * vdy;
            proj = std::max(0.0f, std::min(proj, 1.0f - fabsf(vy)));
            float px = proj * vdx;
            float py = proj * vdy;
            float dist = sqrtf((dx - px) * (dx - px) + (dy - py) * (dy - py));
            minDist = std::min(minDist, dist * 12.0f);
        }
    }
    // 三级脉(细密网格)
    float tertiary = turbulence2D(PerlinNoise2D((uint32_t)(seed * 7 + 13)), nx * 15.0f, ny * 15.0f, 3);
    minDist = std::min(minDist * 0.7f, 0.3f + tertiary * 0.3f);
    return clamp01(minDist);
}

// 掌状脉序(从基部辐射): 枫叶/葡萄叶
static float venationPalmate(float nx, float ny, int numVeins, float seed) {
    float minDist = 1e10f;
    // 从底部(0,-0.8)辐射出5条主脉
    float ox = 0.0f, oy = -0.8f;
    float angles[5] = {0.0f, 0.55f, -0.55f, 1.1f, -1.1f};
    for (int v = 0; v < 5; v++) {
        float dx = nx - ox, dy = ny - oy;
        float vdx = sinf(angles[v]), vdy = cosf(angles[v]);
        float proj = dx * vdx + dy * vdy;
        proj = std::max(0.0f, std::min(proj, 1.8f));
        float px = ox + proj * vdx;
        float py = oy + proj * vdy;
        float dist = sqrtf((nx - px) * (nx - px) + (ny - py) * (ny - py));
        minDist = std::min(minDist, dist * 10.0f);
    }
    // 三级脉
    float tertiary = turbulence2D(PerlinNoise2D((uint32_t)(seed * 7 + 13)), nx * 18.0f, ny * 18.0f, 3);
    minDist = std::min(minDist * 0.7f, 0.35f + tertiary * 0.3f);
    return clamp01(minDist);
}

// 平行脉序(针叶/草): 沿叶长方向的平行线
static float venationParallel(float nx, float ny, int numVeins, float seed) {
    float minDist = fabsf(nx) * 10.0f; // 中央脉
    // 平行侧脉
    float spacing = 0.15f;
    for (int v = 1; v <= numVeins; v++) {
        float offset = v * spacing;
        minDist = std::min(minDist, fabsf(fabsf(nx) - offset) * 15.0f);
    }
    return clamp01(minDist);
}

// ============================================================================
// 树叶纹理 — 高质量生成
// ============================================================================
Texture generateLeaf(const LeafParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 100);
    PerlinNoise2D perlin3(p.seed + 200);

    float cx = w * 0.5f, cy = h * 0.5f;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            // 归一化坐标 [-1,1], y轴向上=叶尖
            float nx = (x - cx) / (w * 0.5f);
            float ny = -(y - cy) / (h * 0.5f); // 翻转Y使正方向为叶尖

            // 叶形SDF
            float sdf = leafSDF(nx, ny, p);
            float aa = clamp01(sdf * 8.0f); // 抗锯齿边缘
            if (aa < 0.01f) continue;

            // === 叶面颜色 ===
            // 多层噪声: 粗粒度色斑 + 细粒度纹理
            float n1 = fbm2D(perlin, nx * 3.0f + 5.0f, ny * 3.0f + 5.0f, 4) * 0.5f + 0.5f;
            float n2 = turbulence2D(perlin2, nx * 8.0f, ny * 8.0f, 3);
            float n3 = perlin3.noise(nx * 20.0f, ny * 20.0f) * 0.5f + 0.5f;

            // 色调变化(模拟叶绿素分布不均)
            float hueVar = p.hue + n1 * 12.0f - 6.0f + n3 * 4.0f;
            float satVar = p.saturation * (0.8f + n1 * 0.2f);
            float lightVar = p.lightness + n1 * 0.08f - 0.04f + n2 * 0.04f;

            // === 叶脉 ===
            float veinDist;
            if (p.shape == LEAF_PALMATE) {
                veinDist = venationPalmate(nx, ny, p.veins, (float)p.seed);
            } else if (p.shape == LEAF_NEEDLE || p.shape == LEAF_LANCEOLATE) {
                veinDist = venationParallel(nx, ny, p.veins, (float)p.seed);
            } else {
                veinDist = venationPinnate(nx, ny, p.veins, (float)p.seed);
            }
            float veinFactor = clamp01(veinDist);
            float veinDark = 1.0f - p.veinContrast * (1.0f - veinFactor);
            lightVar *= veinDark;

            // === 边缘暗化 ===
            float edgeDark = clamp01(sdf * 4.0f);
            lightVar *= 0.55f + 0.45f * edgeDark;

            // === 高光(模拟叶片表面反射) ===
            float highlight = std::max(0.0f, n2 - 0.6f) * 0.15f;
            lightVar += highlight;

            Color c = hsl2rgb(hueVar, satVar, clamp01(lightVar));
            c.a = aa;
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

// ============================================================================
// 花瓣形状SDF
// ============================================================================

// 圆形花瓣(樱花): 上部圆, 下部稍窄
static float petalRound(float nx, float ny, float curl) {
    float r = sqrtf(nx * nx + ny * ny);
    float shape = 1.0f - std::max(0.0f, -ny) * 0.3f; // 底部微收
    // 顶部微凹(樱花特征)
    shape -= std::max(0.0f, ny - 0.7f) * std::max(0.0f, ny - 0.7f) * 2.0f;
    return shape - r;
}

// 尖形花瓣(玫瑰): 底部宽, 顶部尖
static float petalPointed(float nx, float ny, float curl) {
    float r = sqrtf(nx * nx + ny * ny);
    float shape = 1.0f - std::max(0.0f, ny) * 0.6f; // 顶部强收窄
    return shape - r;
}

// 波浪边缘花瓣(茉莉)
static float petalWavy(float nx, float ny, float curl) {
    float r = sqrtf(nx * nx + ny * ny);
    // 波浪边缘: 角度调制
    float angle = atan2f(ny, nx + 0.001f);
    float wave = sinf(angle * 6.0f) * curl * 0.15f;
    float shape = 1.0f + wave;
    shape -= std::max(0.0f, ny) * 0.2f;
    return shape - r;
}

// 匙形花瓣(向日葵): 底部窄, 中间宽, 顶部圆
static float petalSpatulate(float nx, float ny, float curl) {
    float r = sqrtf(nx * nx + ny * ny);
    float shape = 0.5f + std::max(0.0f, ny) * 0.5f; // 底部窄→顶部宽
    shape -= std::max(0.0f, ny - 0.7f) * 0.8f; // 顶部收圆
    return shape - r;
}

// 蝶形花瓣(蝴蝶兰): 两侧扩展
static float petalButterfly(float nx, float ny, float curl) {
    float r = sqrtf(nx * nx + ny * ny);
    // 中部最宽
    float width = 1.0f - fabsf(ny) * 0.3f;
    // 两侧翅膀
    float wing = sinf(ny * 3.14159f) * 0.2f;
    float shape = width + wing;
    return shape - r;
}

// 心形凹缺花瓣(勿忘我): 顶部有凹陷
static float petalNotched(float nx, float ny, float curl) {
    float r = sqrtf(nx * nx + ny * ny);
    float shape = 1.0f - std::max(0.0f, -ny) * 0.2f;
    // 顶部凹缺
    float topNotch = sqrtf(nx * nx * 4.0f + std::max(0.0f, ny - 0.6f) * std::max(0.0f, ny - 0.6f) * 12.0f);
    shape -= clamp01(1.0f - topNotch * 2.0f) * 0.3f;
    return shape - r;
}

// 皱边花瓣(康乃馨): 边缘密集波浪
static float petalFrilled(float nx, float ny, float curl) {
    float r = sqrtf(nx * nx + ny * ny);
    // 多频波浪边缘: 产生密集褶皱
    float angle = atan2f(ny, nx + 0.001f);
    float wave1 = sinf(angle * 14.0f) * 0.08f;
    float wave2 = sinf(angle * 28.0f) * 0.04f;
    float wave3 = sinf(angle * 6.0f) * 0.06f;
    float shape = 1.0f + wave1 + wave2 + wave3;
    shape -= std::max(0.0f, ny) * 0.2f;
    return shape - r;
}

// 披针形花瓣(剑兰): 细长尖瓣
static float petalLanceolate(float nx, float ny, float curl) {
    float ax = nx * 1.8f; // 窄
    float r = sqrtf(ax * ax + ny * ny);
    // 两端收尖
    float shape = 1.0f - fabsf(ny) * 0.25f;
    return shape - r;
}

// 倒卵形花瓣(茶花): 上部宽圆, 下部收窄
static float petalObovate(float nx, float ny, float curl) {
    float r = sqrtf(nx * nx + ny * ny);
    // 上部宽下部窄
    float shape = 0.5f + std::max(0.0f, ny) * 0.55f;
    // 顶部圆润
    shape -= std::max(0.0f, ny - 0.75f) * 0.8f;
    // 底部窄
    shape -= std::max(0.0f, -ny) * 0.3f;
    return shape - r;
}

// 管状喇叭花瓣(牵牛花): 喇叭展开形
static float petalTubular(float nx, float ny, float curl) {
    float r = sqrtf(nx * nx + ny * ny);
    // 下部(基部)窄管, 上部(尖端)展开成喇叭
    float baseNarrow = std::max(0.0f, -ny) * 0.6f;
    float topFlare = std::max(0.0f, ny) * 0.5f;
    float shape = 1.0f - baseNarrow + topFlare;
    // 喇叭口边缘波浪
    if (ny > 0.3f) {
        float angle = atan2f(ny, nx + 0.001f);
        shape += sinf(angle * 5.0f) * 0.06f * (ny - 0.3f) / 0.7f;
    }
    return shape - r;
}

static float petalSDF(float nx, float ny, PetalShape shape, float curl) {
    switch (shape) {
        case PETAL_ROUND:        return petalRound(nx, ny, curl);
        case PETAL_POINTED:      return petalPointed(nx, ny, curl);
        case PETAL_WAVY:         return petalWavy(nx, ny, curl);
        case PETAL_SPATULATE:    return petalSpatulate(nx, ny, curl);
        case PETAL_BUTTERFLY:    return petalButterfly(nx, ny, curl);
        case PETAL_NOTCHED:      return petalNotched(nx, ny, curl);
        case PETAL_FRILLED:      return petalFrilled(nx, ny, curl);
        case PETAL_LANCEOLATE:   return petalLanceolate(nx, ny, curl);
        case PETAL_OBOVATE:      return petalObovate(nx, ny, curl);
        case PETAL_TUBULAR:      return petalTubular(nx, ny, curl);
        default:                 return petalRound(nx, ny, curl);
    }
}

// ============================================================================
// 花瓣纹理 — 高质量生成
// ============================================================================
Texture generatePetal(const PetalParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 77);
    PerlinNoise2D perlin3(p.seed + 177);

    float cx = w * 0.5f, cy = h * 0.5f;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float nx = (x - cx) / (w * 0.5f);
            float ny = -(y - cy) / (h * 0.5f); // 正方向=花瓣尖端

            float sdf = petalSDF(nx, ny, p.shape, p.curl);
            float aa = clamp01(sdf * 10.0f);
            if (aa < 0.01f) continue;

            // === 花瓣渐变色 ===
            float gradient = (ny + 1.0f) * 0.5f; // 0=基部, 1=尖端
            float hue = lerp(p.hue1, p.hue2, gradient);

            // 噪声纹理(模拟花瓣细胞结构)
            float n1 = fbm2D(perlin, nx * 5.0f, ny * 5.0f, 3) * 0.5f + 0.5f;
            float n2 = turbulence2D(perlin2, nx * 12.0f, ny * 12.0f, 2);
            hue += n1 * 8.0f - 4.0f;

            float sat = p.saturation * (0.85f + n1 * 0.15f);
            float light = p.lightness + n1 * 0.06f - 0.03f + n2 * 0.04f;

            // === 中央脉线(花瓣中脉) ===
            float centerVein = fabsf(nx) * 8.0f;
            float veinFactor = clamp01(centerVein);
            light *= 0.85f + 0.15f * veinFactor; // 中脉稍亮

            // === 边缘暗化 ===
            float edgeDark = clamp01(sdf * 5.0f);
            light *= 0.6f + 0.4f * edgeDark;

            // 花瓣是实物, 不应过度半透明
            Color c = hsl2rgb(hue, sat, clamp01(light));
            c.a = aa;
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

// ============================================================================
// 纸张纹理
// ============================================================================
Texture generatePaper(const PaperParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 999);
    PerlinNoise2D perlin3(p.seed + 555);

    float cx = w * 0.5f, cy = h * 0.5f;
    // 随机旋转角度让每片碎纸方向不同
    float rotAngle = (perlin.noise(0.5f, 0.5f)) * 0.6f;
    float cosA = cosf(rotAngle), sinA = sinf(rotAngle);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            // 归一化坐标
            float nx = (x - cx) / (w * 0.5f);
            float ny = (y - cy) / (h * 0.5f);
            // 旋转
            float rx = nx * cosA - ny * sinA;
            float ry = nx * sinA + ny * cosA;

            // 撕裂不规则边缘: 用多频噪声扰动矩形边界
            float edgeNoise = fbm2D(perlin, rx * 3.0f, ry * 3.0f, 4) * 0.25f;
            float tearNoise = turbulence2D(perlin3, rx * 6.0f, ry * 6.0f, 3) * 0.15f;
            // 基础形状: 矩形/不规则四边形 (非椭圆!)
            // 每种seed产生显著不同的宽高比
            float aspect = 0.35f + fabsf(perlin2.noise(1.0f, 2.0f)) * 0.9f;
            float ax = rx / aspect;
            // 矩形距离: 产生直线边缘 + 噪声撕裂
            float rectDist = fmaxf(fabsf(ax) * 0.85f, fabsf(ry) * 0.9f);
            float shape = 0.78f + edgeNoise + tearNoise - rectDist;
            float aa = clamp01(shape * 8.0f);
            if (aa < 0.01f) continue;

            float fx = (float)x / w, fy = (float)y / h;
            // 基础色变化
            float n = fbm2D(perlin, fx * 3.0f, fy * 3.0f, 5) * 0.5f + 0.5f;
            // 纤维纹理
            float fiberAngle = fbm2D(perlin2, fx * 2.0f, fy * 2.0f, 3) * 3.14159f;
            float fx2 = cosf(fiberAngle) * p.fiberDensity;
            float fy2 = sinf(fiberAngle) * p.fiberDensity;
            float fiber = fabsf(sinf(fx * fx2 + fy * fy2));
            fiber = powf(fiber, 3.0f);

            float light = p.lightness + n * 0.06f - 0.03f - fiber * 0.1f;

            // 纯色光滑纸(fiberDensity<5): 只做极轻微边缘过渡, 无做旧效果
            bool isCleanPaper = (p.fiberDensity < 5.0f);
            if (isCleanPaper) {
                // 光滑纯色: 仅边缘极轻微暗化(保持纸片实体感)
                light *= 0.85f + 0.15f * clamp01(shape * 4.0f);
            } else {
                // 有纤维/做旧纸: 完整效果
                light *= 0.65f + 0.35f * clamp01(shape * 4.0f);
                // 折痕
                float crease = perlin2.noise(rx * 4.0f, ry * 4.0f);
                if (fabsf(crease) < 0.05f) light *= 0.85f;
            }

            Color c = hsl2rgb(p.hue, p.saturation, clamp01(light));
            if (!isCleanPaper) {
                // 斑点(仅做旧纸)
                float spot = turbulence2D(perlin2, fx * 12.0f, fy * 12.0f, 3);
                if (spot > 0.55f) { c.r *= 0.92f; c.g *= 0.92f; c.b *= 0.88f; }
            }
            c.a = aa;
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

} // namespace ptex
