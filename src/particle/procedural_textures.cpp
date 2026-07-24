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
    // 锯齿/圆齿: serration>0.2时为大圆齿(橡树), 否则尖锯齿
    float angle = atan2f(ny, ax + 0.001f);
    float teeth;
    if (serration > 0.20f) {
        // 大圆齿: 低频圆润外凸
        teeth = (0.5f - 0.5f * cosf(angle * 9.0f + seed)) * serration * 0.20f;
    } else {
        // 微锯齿或全缘
        teeth = sinf(angle * 14.0f + seed) * serration * 0.06f;
    }
    float shape = tipNarrow * baseWide + teeth;
    return shape - r;
}

// 心形叶(桑叶): 卵形主体 + 底部双lobe → cordate sinus
// ny>0=叶基(mesh bottom), ny<0=叶尖(mesh top)
static float leafCordate(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / aspect;
    float hw_max = 0.76f;

    // === 基础半宽轮廓 ===
    float hw;
    if (ny < 0.0f) {
        hw = hw_max * sqrtf(std::max(0.0f, 1.0f + ny * 1.1f));
    } else if (ny < 0.75f) {
        hw = hw_max + ny * 0.025f;
    } else {
        float bt = (ny - 0.75f) / 0.15f;
        hw = (hw_max + 0.019f) * sqrtf(std::max(0.0f, 1.0f - bt * bt));
    }

    float sdf = hw - fabsf(ax);

    // === 双lobe: 底部两个圆形凸起, 分离足够→cordate sinus ===
    // lobe centers (±0.38, 0.86), r=0.34: center(0,0.86) dist=0.38>0.34 → sinus visible
    float lobeR = 0.33f;
    float dl = sqrtf((ax + 0.40f) * (ax + 0.40f) + (ny - 0.85f) * (ny - 0.85f));
    float dr = sqrtf((ax - 0.40f) * (ax - 0.40f) + (ny - 0.85f) * (ny - 0.85f));
    float lobe = std::max(lobeR - dl, lobeR - dr);
    sdf = std::max(sdf, lobe);

    // === 短叶柄: 穿过sinus, 极窄 ===
    if (ny > 0.93f) {
        float stemT = clamp01((ny - 0.93f) / 0.07f);
        float petiole = 0.035f * (1.0f - stemT * 0.3f) - fabsf(nx);
        sdf = std::max(sdf, petiole);
    }

    // === 小圆锯齿: 跳过sinus区域 ===
    bool inSinus = (ny > 0.80f && fabsf(ax) < 0.15f);
    if (!inSinus) {
        float serrationMask = expf(-sdf * sdf * 50.0f);
        float phase = ny * 20.0f + seed * 0.5f;
        sdf += (0.5f - 0.5f * cosf(phase)) * serration * 0.20f * serrationMask;
    }

    return sdf;
}

// 掌状叶(枫叶): 鸡爪形 — 仅3裂片2开口, 裂口深66%, 沿叶脉方向深裂
// 极坐标原点在叶柄基部, 裂片从基部辐射
static float leafPalmate(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / aspect;
    // 叶柄基部位置 (0, -0.55) — 叶脉从这里辐射
    float bx = ax;
    float by = ny + 0.55f;
    float r = sqrtf(bx * bx + by * by);
    float theta = atan2f(by, bx); // 从基部测量, π/2=正上
    // 仅3个裂片 (鸡爪形): 中央最长 + 左右两侧
    float lobeAngles[3] = { 1.5708f, 1.5708f - 0.65f, 1.5708f + 0.65f };
    float lobeLens[3]   = { 1.30f, 1.05f, 1.05f };
    // 窄高斯峰: 裂片窄而尖, 2个开口深达66%
    float w = 0.18f;
    float angularR = 0.0f;
    for (int i = 0; i < 3; i++) {
        float da = theta - lobeAngles[i];
        da = atan2f(sinf(da), cosf(da));
        float peak = expf(-(da * da) / (2.0f * w * w));
        angularR += peak * lobeLens[i];
    }
    // 基部极小连接区: 66%深裂→仅34%连接
    float baseR = clamp01(1.0f - r * 3.0f) * 0.10f;
    float leafR = std::max(baseR, angularR);
    // 明显叶柄: 从叶片底部延伸的窄茎
    float petiole = -1e10f;
    if (ny < -0.40f && ny > -0.95f) {
        float stemT = clamp01((-ny - 0.40f) / 0.55f);
        petiole = 0.05f * (1.0f - stemT * 0.4f) - fabsf(ax);
    }
    float sdf = std::max(leafR - r, petiole);
    // 明显尖锯齿(枫叶特征)
    sdf += sinf(theta * 18.0f + seed) * serration * 0.10f;
    return sdf;
}

// 梧桐叶: 5个宽圆裂片, 介于掌形和五角星形, 深裂
static float leafSycamore(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / aspect;
    // 叶柄基部位置 (0, -0.50)
    float bx = ax;
    float by = ny + 0.50f;
    float r = sqrtf(bx * bx + by * by);
    float theta = atan2f(by, bx);
    // 5个裂片: 中央最长, 侧裂次之, 外裂最短
    float lobeAngles[5] = {
        1.5708f, 1.5708f - 0.68f, 1.5708f + 0.68f,
        1.5708f - 1.28f, 1.5708f + 1.28f
    };
    float lobeLens[5] = { 1.30f, 1.12f, 1.12f, 0.95f, 0.95f };
    // 中等宽度峰: 比枫叶宽, 但仍有明显裂口
    float w = 0.24f;
    float angularR = 0.0f;
    for (int i = 0; i < 5; i++) {
        float da = theta - lobeAngles[i];
        da = atan2f(sinf(da), cosf(da));
        float peak = expf(-(da * da) / (2.0f * w * w));
        angularR += peak * lobeLens[i];
    }
    // 基部连接区: 深裂(不如枫叶66%深, 但比之前明显)
    float baseR = clamp01(1.0f - r * 2.5f) * 0.18f;
    float leafR = std::max(baseR, angularR);
    // 明显叶柄
    float petiole = -1e10f;
    if (ny < -0.35f && ny > -0.95f) {
        float stemT = clamp01((-ny - 0.35f) / 0.60f);
        petiole = 0.055f * (1.0f - stemT * 0.4f) - fabsf(ax);
    }
    float sdf = std::max(leafR - r, petiole);
    // 明显锯齿
    sdf += sinf(theta * 14.0f + seed) * serration * 0.08f;
    return sdf;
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

// 扇形叶(银杏): 120°扇形 — 从基部辐射的扇形, 顶部弧形, 中央小V凹陷
static float leafFan(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / aspect;
    // 基部(叶柄连接点)在 (0, -0.50)
    float bx = ax;
    float by = ny + 0.50f;
    float r = sqrtf(bx * bx + by * by);
    if (r < 0.001f) return 0.5f;
    float theta = atan2f(by, bx); // π/2=正上

    // 120°扇形: ±60° from vertical
    float halfFan = 1.0472f; // 60°弧度
    float angleDev = theta - 1.5708f;
    angleDev = atan2f(sinf(angleDev), cosf(angleDev));
    float angleFromUp = fabsf(angleDev);

    // 角度SDF: 到扇形边界的垂直距离
    float angSDF = sinf(halfFan - angleFromUp) * r; // >0内, <0外

    // 弧形顶边界: 中央稍高, 边缘略低
    float arcR = 1.20f * (0.82f + 0.18f * cosf(angleFromUp * 1.3f));
    float radSDF = arcR - r;

    // 扇形主体 = min(角度约束, 弧形约束)
    float fanSDF = std::min(angSDF, radSDF);

    // 明显叶柄: 从基部向下延伸的窄茎 (加粗3倍: 0.045→0.135)
    float petiole = -1e10f;
    if (ny < -0.40f && ny > -0.95f) {
        float stemT = clamp01((-ny - 0.40f) / 0.55f);
        petiole = 0.135f * (1.0f - stemT * 0.4f) - fabsf(ax);
    }
    float sdf = std::max(fanSDF, petiole);

    // 顶部中央裂口: 20%半径深度(弧顶半径~1.0, 裂口深0.20)
    if (ny > 0.30f && angleFromUp < 0.22f) {
        float notchD = clamp01((ny - 0.30f) / 0.60f) * 0.20f;
        float notchProf = 1.0f - angleFromUp / 0.22f;
        sdf -= notchD * notchProf * notchProf;
    }

    // 轻微波浪边缘
    if (ny > -0.1f) {
        sdf += sinf(theta * 10.0f + seed) * serration * 0.025f;
    }
    return sdf;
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
        case LEAF_SYCAMORE:     return leafSycamore(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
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
    // 三级脉(细密网格) — 仅当numVeins>1时显示(樟树等只有主脉+1对侧脉)
    if (numVeins > 1) {
        float tertiary = turbulence2D(PerlinNoise2D((uint32_t)(seed * 7 + 13)), nx * 15.0f, ny * 15.0f, 3);
        minDist = std::min(minDist * 0.7f, 0.3f + tertiary * 0.3f);
    }
    return clamp01(minDist);
}

// 掌状脉序(从基部辐射): 枫叶/梧桐叶
// 基部位置根据叶形不同: 枫叶3脉(基部-0.55), 梧桐5脉(基部-0.50)
static float venationPalmate(float nx, float ny, int numVeins, float seed) {
    float minDist = 1e10f;
    // 基部在 (0, -0.55) — 匹配叶形基部位置
    float ox = 0.0f, oy = -0.55f;
    // 3条主脉匹配枫叶3裂片: 中央 + 左右两侧
    float angles[5] = {0.0f, 0.65f, -0.65f, 1.28f, -1.28f};
    int nVein = (numVeins <= 3) ? 3 : 5; // 枫叶3脉, 梧桐5脉
    for (int v = 0; v < nVein; v++) {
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

// 扇形脉序(银杏): 从基部密集辐射, 120°扇形范围
static float venationFan(float nx, float ny, int numVeins, float seed) {
    // 银杏叶基部在 (0, -0.5)
    float ox = 0.0f, oy = -0.5f;
    float dx = nx - ox, dy = ny - oy;
    float r = sqrtf(dx * dx + dy * dy);
    if (r < 0.01f) return 0.0f;
    float theta = atan2f(dy, dx); // 从基部测量角度
    float minDist = 1e10f;
    // 密集辐射脉: 120°扇形范围 (±60° from vertical = θ∈[0.524, 2.618])
    for (int v = 0; v < numVeins; v++) {
        float veinAngle = 0.524f + (float)v / (numVeins - 1) * 2.094f;
        float da = theta - veinAngle;
        da = atan2f(sinf(da), cosf(da));
        // 脉间距与距基部距离成正比(越远越宽)
        float dist = fabsf(da) * r * 8.0f;
        minDist = std::min(minDist, dist);
    }
    // 三级脉(细密网格)
    float tertiary = turbulence2D(PerlinNoise2D((uint32_t)(seed * 7 + 13)), nx * 15.0f, ny * 15.0f, 3);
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
            float aaScale = (float)w / 16.0f;   // 分辨率自适应抗锯齿: 128px→8, 512px→32
            float aa = clamp01(sdf * aaScale);  // 抗锯齿边缘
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
            if (p.shape == LEAF_PALMATE || p.shape == LEAF_SYCAMORE) {
                veinDist = venationPalmate(nx, ny, p.veins, (float)p.seed);
            } else if (p.shape == LEAF_FAN) {
                veinDist = 1.0f; // 银杏叶无明显叶脉
            } else if (p.shape == LEAF_NEEDLE || p.shape == LEAF_LANCEOLATE) {
                veinDist = venationParallel(nx, ny, p.veins, (float)p.seed);
            } else {
                veinDist = venationPinnate(nx, ny, p.veins, (float)p.seed);
            }
            float veinFactor = clamp01(veinDist);
            float veinDark = 1.0f - p.veinContrast * (1.0f - veinFactor);
            lightVar *= veinDark;

            // === 边缘暗化 ===
            float edgeDark = clamp01(sdf * (float)w / 32.0f); // 分辨率自适应: 128px→4, 512px→16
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
