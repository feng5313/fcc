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

// Ovate (cherry): widest below mid, acuminate tip, fine serration
static float leafOvate(float nx, float ny, float aspect, float serration, float seed) {
    float ax = fabsf(nx / std::max(0.15f, aspect));
    float t = clamp01((ny + 0.92f) / 1.84f);
    const float peakT = 0.36f;
    float w;
    if (t < peakT) {
        float u = t / peakT;
        w = sinf(u * 1.5707963f);
    } else {
        float u = (t - peakT) / (1.0f - peakT);
        w = powf(std::max(0.0f, 1.0f - u), 1.35f);
    }
    float hw = 0.80f * w;
    float sdf = hw - ax;
    if (hw > 0.04f && t > 0.05f && t < 0.97f) {
        float edgeMask = expf(-sdf * sdf * 90.0f);
        float teeth = sinf(ny * 32.0f + seed) * serration * 0.055f;
        sdf += teeth * edgeMask;
    }
    if (ny < -0.88f && ny > -1.0f) {
        float stemT = clamp01((-ny - 0.88f) / 0.12f);
        float petiole = 0.035f * (1.0f - stemT * 0.5f) - fabsf(nx);
        sdf = std::max(sdf, petiole);
    }
    return sdf;
}

// Cordate (mulberry): basal 2 semicircles overlap 25%, arc taper to tip, fine teeth
static float leafCordate(float nx, float ny, float aspect, float serration, float seed) {
    float x = nx / std::max(0.20f, aspect);
    float y = ny;

    // Bottom: two SEMICIRCLES overlapping 25% (center distance = 1.5*cr)
    const float cr = 0.34f;
    const float cx = cr * 0.75f; // overlap 25% of diameter
    const float cy = -0.48f;
    auto halfDisk = [&](float ox) {
        float dx = x - ox, dy = y - cy;
        float dCirc = cr - sqrtf(dx * dx + dy * dy);
        return std::min(dCirc, cy - y); // lower half only
    };
    float sdf = std::max(halfDisk(cx), halfDisk(-cx));

    // Body: from basal outer width arc-narrow to a sharper tip
    const float tipY = 0.95f;
    if (y > cy - 0.04f) {
        float u = clamp01((y - cy) / (tipY - cy));
        float hw0 = cx + cr; // outer half-width of overlapping pair
        float belly = 1.0f + 0.12f * sinf(std::min(u, 0.35f) / 0.35f * 3.14159265f);
        float taper = powf(1.0f - u, 1.70f);
        float hw = hw0 * belly * taper;
        if (u < 0.08f) hw = std::min(hw, hw0 * (1.0f + u * 0.5f));
        sdf = std::max(sdf, hw - fabsf(x));
    }

    if (y < cy + 0.02f && y > cy - cr - 0.18f) {
        float stemT = clamp01((cy + 0.02f - y) / (cr + 0.20f));
        float petiole = 0.020f * (1.0f - stemT * 0.35f) - fabsf(nx);
        sdf = std::max(sdf, petiole);
    }

    if (sdf > -0.12f && y > cy - cr * 0.85f && y < 0.90f && fabsf(x) > 0.04f) {
        float edgeMask = expf(-sdf * sdf * 70.0f);
        float teeth = (0.5f - 0.5f * cosf(y * 28.0f + seed)) * 0.055f;
        teeth += sinf(y * 52.0f + x * 8.0f + seed) * 0.022f;
        sdf += teeth * std::max(0.45f, serration) * edgeMask;
    }
    return sdf;
}

// Maple (枫叶 ref): deep 5-claw palmate, jagged serrations
static float leafPalmate(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / std::max(0.15f, aspect);
    const float ox = 0.0f, oy = -0.52f;
    float bx = ax - ox, by = ny - oy;
    float r = sqrtf(bx * bx + by * by);
    if (r < 1e-4f) return 0.35f;
    float theta = atan2f(by, bx);
    float angFromUp = fabsf(atan2f(sinf(theta - 1.5708f), cosf(theta - 1.5708f)));

    const float lobeAngles[5] = {
        1.5708f,
        1.5708f - 0.58f, 1.5708f + 0.58f,
        1.5708f - 1.18f, 1.5708f + 1.18f
    };
    const float lobeLens[5] = { 1.30f, 1.12f, 1.12f, 0.92f, 0.92f };
    const float lobeHalfW = 0.26f;
    const float floorR = lobeLens[0] * (1.0f / 3.0f);
    const float fanHalf = 1.18f + lobeHalfW;

    float angularR = -1e10f;
    if (angFromUp <= fanHalf) angularR = floorR;
    for (int i = 0; i < 5; i++) {
        float da = theta - lobeAngles[i];
        da = atan2f(sinf(da), cosf(da));
        float ad = fabsf(da) / lobeHalfW;
        if (ad < 1.0f) {
            float peak = powf(1.0f - ad, 1.65f);
            float sidePt = std::max(0.0f, sinf(ad * 8.0f)) * powf(1.0f - ad, 0.75f);
            peak += sidePt * 0.28f;
            peak = std::min(peak, 1.20f);
            angularR = std::max(angularR, floorR + peak * (lobeLens[i] - floorR));
        }
    }

    float sdf = angularR - r;
    if (r > floorR * 0.65f) {
        float edgeMask = clamp01(0.16f - fabsf(sdf));
        float teeth = (0.5f - 0.5f * cosf(theta * 42.0f + seed)) * 0.12f;
        teeth += sinf(theta * 68.0f + seed * 1.9f) * 0.055f;
        teeth += sinf(theta * 95.0f + seed * 0.7f) * 0.028f;
        sdf += teeth * std::max(0.6f, serration) * edgeMask;
    }
    if (ny < -0.40f && ny > -0.98f) {
        float stemT = clamp01((-ny - 0.40f) / 0.58f);
        float petiole = 0.038f * (1.0f - stemT * 0.45f) - fabsf(ax);
        sdf = std::max(sdf, petiole);
    }
    return sdf;
}

// Sycamore / 梧桐 ref: 5 triangular lobes, sinus ~1/2, center longest, fine teeth
static float leafSycamore(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / std::max(0.15f, aspect);
    const float ox = 0.0f, oy = -0.45f;
    float bx = ax - ox, by = ny - oy;
    float r = sqrtf(bx * bx + by * by);
    if (r < 1e-4f) return 0.5f;
    float theta = atan2f(by, bx);
    float angFromUp = fabsf(atan2f(sinf(theta - 1.5708f), cosf(theta - 1.5708f)));

    const float lobeAngles[5] = {
        1.5708f,
        1.5708f - 0.62f, 1.5708f + 0.62f,
        1.5708f - 1.22f, 1.5708f + 1.22f
    };
    const float L0 = 1.12f;
    const float depthFrac = 0.50f;
    const float floorR = L0 * (1.0f - depthFrac);
    const float P0 = L0 * depthFrac;
    const float protrude[5] = {
        P0 * 1.35f,
        P0 * 0.92f, P0 * 0.92f,
        P0 * 0.72f, P0 * 0.72f
    };
    const float lobeLens[5] = {
        floorR + protrude[0],
        floorR + protrude[1], floorR + protrude[2],
        floorR + protrude[3], floorR + protrude[4]
    };
    const float lobeHalfW = 0.36f;
    const float fanHalf = 1.22f + lobeHalfW;

    float angularR = -1e10f;
    if (angFromUp <= fanHalf) angularR = floorR;
    for (int i = 0; i < 5; i++) {
        float da = theta - lobeAngles[i];
        da = atan2f(sinf(da), cosf(da));
        float ad = fabsf(da) / lobeHalfW;
        if (ad < 1.0f) {
            float peak = powf(1.0f - ad, 1.55f);
            angularR = std::max(angularR, floorR + peak * (lobeLens[i] - floorR));
        }
    }

    float sdf = angularR - r;
    if (r > floorR * 0.60f) {
        float edgeMask = clamp01(0.15f - fabsf(sdf));
        float teeth = (0.5f - 0.5f * cosf(theta * 44.0f + seed)) * 0.10f;
        teeth += sinf(theta * 72.0f + seed * 1.4f) * 0.042f;
        sdf += teeth * std::max(0.55f, serration) * edgeMask;
    }
    if (ny < -0.32f && ny > -0.98f) {
        float stemT = clamp01((-ny - 0.32f) / 0.66f);
        float petiole = 0.042f * (1.0f - stemT * 0.4f) - fabsf(ax);
        sdf = std::max(sdf, petiole);
    }
    return sdf;
}

// Oak (橡树叶 ref): ~4 finger-pad lobes/side + rounded tip, asym <=10%
static float leafOak(float nx, float ny, float aspect, float serration, float seed) {
    float sx = nx / std::max(0.15f, aspect);
    float ax = fabsf(sx);
    float t = clamp01((ny + 0.92f) / 1.84f);
    float env;
    if (t < 0.10f) {
        env = sinf((t / 0.10f) * 1.5707963f) * 0.42f;
    } else if (t > 0.90f) {
        float u = (t - 0.90f) / 0.10f;
        env = 0.48f * (1.0f - u * 0.55f);
    } else {
        env = 0.70f + 0.06f * sinf((t - 0.10f) / 0.80f * 3.14159f);
    }

    float body = env * 0.34f;
    float midrib = 0.075f + 0.02f * (1.0f - ny * ny);
    float sdf = std::max(body - ax, midrib - ax);

    const int nLobes = 4;
    const float y0 = -0.52f, y1 = 0.58f;
    const float pitch = (y1 - y0) / (float)(nLobes - 1);
    const float baseRad = pitch * 0.68f;

    for (int side = -1; side <= 1; side += 2) {
        for (int i = 0; i < nLobes; i++) {
            float ly = y0 + (float)i * pitch;
            float asym = 1.0f + 0.10f * sinf(seed * 1.4f + (float)i * 1.85f + (float)side * 2.3f);
            float rad = baseRad * asym * (0.90f + 0.12f * env);
            float lcx = (float)side * (env * 0.44f);
            float dx = sx - lcx;
            float dy = ny - ly;
            float d = rad - sqrtf(dx * dx + dy * dy);
            float fade = 1.0f;
            if (ny > 0.72f) fade = clamp01(1.0f - (ny - 0.72f) / 0.26f);
            if (ny < -0.70f) fade = clamp01(1.0f - (-ny - 0.70f) / 0.24f);
            if (fade < 0.99f) d = rad * fade - sqrtf(dx * dx + dy * dy);
            sdf = std::max(sdf, d);
        }
    }
    {
        float ly = 0.78f, rad = 0.22f;
        float dx = sx, dy = ny - ly;
        sdf = std::max(sdf, rad - sqrtf(dx * dx + dy * dy * 1.15f));
    }

    if (ny < -0.88f && ny > -1.0f) {
        float stemT = clamp01((-ny - 0.88f) / 0.12f);
        float petiole = 0.030f * (1.0f - stemT * 0.5f) - fabsf(nx);
        sdf = std::max(sdf, petiole);
    }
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

// 扇形叶(银杏): 160°扇形 — 从基部辐射的扇形, 顶部弧形, 中央小V凹陷
static float leafFan(float nx, float ny, float aspect, float serration, float seed) {
    float ax = nx / aspect;
    // 基部(叶柄连接点)在 (0, -0.50)
    float bx = ax;
    float by = ny + 0.50f;
    float r = sqrtf(bx * bx + by * by);
    if (r < 0.001f) return 0.5f;
    float theta = atan2f(by, bx); // π/2=正上

    // 160°扇形: ±80° from vertical
    float halfFan = 1.3962634f; // 80°弧度
    float angleDev = theta - 1.5708f;
    angleDev = atan2f(sinf(angleDev), cosf(angleDev));
    float angleFromUp = fabsf(angleDev);

    // 角度SDF: 到扇形边界的垂直距离
    float angSDF = sinf(halfFan - angleFromUp) * r; // >0内, <0外

    // 弧形顶边界: 中央稍高, 边缘略低 + 参考图波浪顶缘
    float arcR = 1.20f * (0.82f + 0.18f * cosf(angleFromUp * 1.3f));
    arcR += sinf(angleFromUp * 16.0f + seed) * 0.028f
         +  sinf(angleFromUp * 9.0f + seed * 1.3f) * 0.018f;
    float radSDF = arcR - r;

    // 扇形主体 = min(角度约束, 弧形约束)
    float fanSDF = std::min(angSDF, radSDF);

    // 叶柄: 从基部向下延伸的窄茎 (宽度减为原 0.135 的 1/4)
    float petiole = -1e10f;
    if (ny < -0.40f && ny > -0.95f) {
        float stemT = clamp01((-ny - 0.40f) / 0.55f);
        petiole = 0.034f * (1.0f - stemT * 0.4f) - fabsf(ax);
    }
    float sdf = std::max(fanSDF, petiole);

    // 顶部中央裂口: 深度加倍(0.20→0.40), 角宽不变
    if (ny > 0.30f && angleFromUp < 0.22f) {
        float notchD = clamp01((ny - 0.30f) / 0.60f) * 0.40f;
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
        case LEAF_OAK:          return leafOak(nx, ny, p.aspectRatio, p.serration, (float)p.seed);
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

// 掌状脉序(从基部辐射): 枫叶/梧桐叶 — 5条主脉对应5裂片
// innerAng/outerAng: 内侧/外侧裂片相对竖直的夹角; baseY: 叶柄着生点
static float venationPalmate(float nx, float ny, int numVeins, float seed,
                             float innerAng = 0.55f, float outerAng = 1.10f, float baseY = -0.50f) {
    float minDist = 1e10f;
    float ox = 0.0f, oy = baseY;
    float angles[5] = {0.0f, innerAng, -innerAng, outerAng, -outerAng};
    int nVein = (numVeins <= 3) ? 3 : 5;
    if (nVein > 5) nVein = 5;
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
    float tertiary = turbulence2D(PerlinNoise2D((uint32_t)(seed * 7 + 13)), nx * 18.0f, ny * 18.0f, 3);
    minDist = std::min(minDist * 0.7f, 0.35f + tertiary * 0.3f);
    return clamp01(minDist);
}

// 扇形脉序(银杏): 从基部密集辐射, 160°扇形范围
static float venationFan(float nx, float ny, int numVeins, float seed) {
    // 银杏叶基部在 (0, -0.5)
    float ox = 0.0f, oy = -0.5f;
    float dx = nx - ox, dy = ny - oy;
    float r = sqrtf(dx * dx + dy * dy);
    if (r < 0.01f) return 0.0f;
    float theta = atan2f(dy, dx); // 从基部测量角度
    float minDist = 1e10f;
    // 密集辐射脉: 160°扇形范围 (±80° from vertical)
    const float halfFan = 1.3962634f;
    const float ang0 = 1.5708f - halfFan;
    const float angSpan = halfFan * 2.0f;
    for (int v = 0; v < numVeins; v++) {
        float veinAngle = ang0 + (float)v / (numVeins - 1) * angSpan;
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
            if (p.shape == LEAF_PALMATE) {
                veinDist = venationPalmate(nx, ny, p.veins, (float)p.seed, 0.55f, 1.10f, -0.50f);
            } else if (p.shape == LEAF_SYCAMORE) {
                veinDist = venationPalmate(nx, ny, p.veins, (float)p.seed, 0.68f, 1.28f, -0.42f);
            } else if (p.shape == LEAF_FAN) {
                veinDist = venationFan(nx, ny, std::max(9, p.veins), (float)p.seed);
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
// 花瓣形状SDF — 按真实花瓣轮廓重写 (尖端=+Y, 基部=-Y)
// ============================================================================

static float petalHalfWidthEnvelope(float ny, float peakT, float baseW, float tipW, float tipPow) {
    float t = clamp01((ny + 1.0f) * 0.5f); // 0 base .. 1 tip
    float w;
    if (t < peakT) {
        float u = t / std::max(0.05f, peakT);
        w = baseW + (1.0f - baseW) * sinf(u * 1.5707963f);
    } else {
        float u = (t - peakT) / std::max(0.05f, 1.0f - peakT);
        w = powf(std::max(0.0f, 1.0f - u), tipPow);
        w = tipW + (1.0f - tipW) * w;
    }
    return w;
}

// 圆形小瓣(茉莉): 圆润近椭圆, 先端微尖
static float petalRound(float nx, float ny, float curl) {
    float ax = fabsf(nx);
    float hw = 0.78f * petalHalfWidthEnvelope(ny, 0.42f, 0.35f, 0.08f, 1.15f);
    float sdf = hw - ax;
    // 轻微边缘波浪
    if (sdf > -0.08f) {
        float ang = atan2f(ny, nx + 1e-4f);
        sdf += sinf(ang * 5.0f + curl * 3.0f) * 0.018f * clamp01(0.08f - fabsf(sdf));
    }
    return sdf;
}

// 尖形花瓣(玫瑰): 水滴形 — 基部偏宽, 先端急尖
static float petalPointed(float nx, float ny, float curl) {
    float ax = fabsf(nx);
    float hw = 0.72f * petalHalfWidthEnvelope(ny, 0.28f, 0.55f, 0.0f, 1.55f);
    float sdf = hw - ax;
    // 两侧微内收(玫瑰卷边感)
    float side = clamp01((-fabsf(nx) + 0.55f) / 0.55f);
    sdf -= (1.0f - side) * curl * 0.04f;
    return sdf;
}

// 波浪边缘(风信子小瓣): 匙形主体 + 多频波浪缘
static float petalWavy(float nx, float ny, float curl) {
    float ax = fabsf(nx);
    float hw = 0.70f * petalHalfWidthEnvelope(ny, 0.50f, 0.25f, 0.12f, 1.20f);
    float sdf = hw - ax;
    float ang = atan2f(ny, nx + 1e-4f);
    float edge = clamp01(0.12f - fabsf(sdf));
    sdf += (sinf(ang * 7.0f) * 0.06f + sinf(ang * 13.0f) * 0.025f) * (0.5f + curl) * edge;
    return sdf;
}

// 匙形(玉兰/腊梅): 基部窄柄, 上部宽圆
static float petalSpatulate(float nx, float ny, float curl) {
    float ax = fabsf(nx);
    float hw = 0.80f * petalHalfWidthEnvelope(ny, 0.62f, 0.18f, 0.20f, 0.95f);
    // 顶部更圆: 接近 tip 时用圆弧封口
    if (ny > 0.55f) {
        float cy = 0.55f, cr = 0.42f;
        float dCirc = cr - sqrtf(nx * nx + (ny - cy) * (ny - cy));
        float body = hw - ax;
        return std::max(body, dCirc);
    }
    return hw - ax;
}

// 蝶形(蝴蝶兰侧瓣): 中部最宽, 两侧外扩
static float petalButterfly(float nx, float ny, float curl) {
    float ax = fabsf(nx);
    float hw = 0.85f * petalHalfWidthEnvelope(ny, 0.45f, 0.30f, 0.15f, 1.25f);
    float wing = std::max(0.0f, sinf((ny + 0.2f) * 2.2f)) * 0.18f;
    hw += wing;
    return hw - ax;
}

// 心形凹缺(樱花/梅花): 宽圆主体 + 先端中央V缺 — 参照真实樱花瓣
static float petalNotched(float nx, float ny, float curl) {
    float ax = fabsf(nx);
    // 宽圆: 最宽偏上
    float hw = 0.88f * petalHalfWidthEnvelope(ny, 0.55f, 0.28f, 0.35f, 0.85f);
    float sdf = hw - ax;
    // 先端中央V凹缺 (樱花经典特征)
    if (ny > 0.35f) {
        float notch = clamp01((ny - 0.35f) / 0.65f);
        float gx = expf(-(nx * nx) / 0.045f);
        sdf -= notch * notch * gx * 0.38f;
    }
    // 基部收成圆钝柄点
    if (ny < -0.55f) {
        float u = clamp01((-ny - 0.55f) / 0.45f);
        sdf = std::min(sdf, (0.22f * (1.0f - u) - ax));
    }
    return sdf;
}

// 皱边(康乃馨): 圆瓣 + 密集褶皱缘
static float petalFrilled(float nx, float ny, float curl) {
    float ax = fabsf(nx);
    float hw = 0.82f * petalHalfWidthEnvelope(ny, 0.48f, 0.40f, 0.25f, 1.05f);
    float sdf = hw - ax;
    float ang = atan2f(ny, nx + 1e-4f);
    float edge = clamp01(0.14f - fabsf(sdf));
    float frill = sinf(ang * 16.0f) * 0.07f + sinf(ang * 28.0f) * 0.035f + sinf(ang * 8.0f) * 0.04f;
    sdf += frill * (0.6f + curl) * edge;
    return sdf;
}

// 披针细长(彼岸花/菊花条瓣): 窄长两端尖
static float petalLanceolate(float nx, float ny, float curl) {
    float t = clamp01((ny + 1.0f) * 0.5f);
    float hw = 0.55f * sinf(t * 3.14159265f);
    hw = powf(std::max(0.0f, hw), 0.85f);
    // 轻微S弯(彼岸花飘带感)
    float bend = sinf(ny * 2.5f + curl) * 0.04f;
    return hw - fabsf(nx * 2.15f - bend);
}

// 倒卵形(茶花/桃花): 上部宽圆, 下部收窄
static float petalObovate(float nx, float ny, float curl) {
    float ax = fabsf(nx);
    float hw = 0.84f * petalHalfWidthEnvelope(ny, 0.58f, 0.22f, 0.22f, 0.90f);
    float sdf = hw - ax;
    if (ny > 0.50f) {
        float cy = 0.52f, cr = 0.48f;
        float dCirc = cr - sqrtf(nx * nx + (ny - cy) * (ny - cy));
        sdf = std::max(sdf, dCirc);
    }
    return sdf;
}

// 管状喇叭(牵牛): 基部细管, 口部展开+浅裂
static float petalTubular(float nx, float ny, float curl) {
    float ax = fabsf(nx);
    float t = clamp01((ny + 1.0f) * 0.5f);
    float tube = 0.18f + 0.72f * powf(t, 1.35f);
    float sdf = tube * 0.85f - ax;
    if (ny > 0.25f) {
        float ang = atan2f(ny, nx + 1e-4f);
        float flare = (ny - 0.25f) / 0.75f;
        sdf += sinf(ang * 5.0f) * 0.07f * flare;
    }
    return sdf;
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
    float aaScale = (float)w / 12.0f;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float nx = (x - cx) / (w * 0.5f);
            float ny = -(y - cy) / (h * 0.5f); // 正方向=花瓣尖端

            float sdf = petalSDF(nx, ny, p.shape, p.curl);
            float aa = clamp01(sdf * aaScale);
            if (aa < 0.01f) continue;

            // 基部→尖端色相渐变 (最短弧, 避免 0↔350 绕色环变彩虹)
            float gradient = clamp01((ny + 1.0f) * 0.5f);
            float h1 = p.hue1, h2 = p.hue2;
            float hd = h2 - h1;
            while (hd > 180.0f) hd -= 360.0f;
            while (hd < -180.0f) hd += 360.0f;
            float hue = h1 + hd * gradient;
            if (hue < 0.0f) hue += 360.0f;
            if (hue >= 360.0f) hue -= 360.0f;

            float n1 = fbm2D(perlin, nx * 4.0f + 2.0f, ny * 4.0f + 2.0f, 4) * 0.5f + 0.5f;
            float n2 = turbulence2D(perlin2, nx * 10.0f, ny * 10.0f, 3);
            hue += n1 * 4.0f - 2.0f; // 轻微色差, 不做大幅偏移
            if (hue < 0.0f) hue += 360.0f;
            if (hue >= 360.0f) hue -= 360.0f;

            float sat = p.saturation * (0.88f + n1 * 0.12f);
            // 樱/梅类: 边缘略增饱和(粉边白心)
            if (p.shape == PETAL_NOTCHED) {
                float edge = clamp01(1.0f - sdf * 4.0f);
                sat = std::min(1.0f, sat + edge * 0.25f);
            }
            float light = p.lightness + n1 * 0.05f - 0.025f + n2 * 0.03f;

            // 从基部辐射的细脉
            float bx = nx, by = ny + 0.85f;
            float br = sqrtf(bx * bx + by * by) + 1e-4f;
            float bang = atan2f(bx, by);
            float vein = fabsf(sinf(bang * 5.0f + n1)) * br;
            float veinF = clamp01(vein * 6.0f);
            light *= 0.90f + 0.10f * veinF;

            // 中脉
            float mid = clamp01(fabsf(nx) * 10.0f);
            light *= 0.92f + 0.08f * mid;

            float edgeDark = clamp01(sdf * ((float)w / 40.0f));
            light *= 0.62f + 0.38f * edgeDark;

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
