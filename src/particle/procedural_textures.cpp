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
// 预生成循环Worley噪声纹理 (128x16384): 128帧循环F1场
//   每帧128x128, 128帧无缝循环动画
//   每帧相位 = frame/128, 沿圆形轨迹偏移+双线性混合保证无缝循环
//   FS采样: y轴 fract(time/period) → 自动在128帧间连续循环
// ============================================================================
Texture generateWorleyCycle(int w, int h, uint32_t seed,
                            float density, float jitter) {
    Texture t = makeTex(w, h);
    const int frames = h / w;  // 128帧 (h=16384, w=128 → 128)
    const int frameH = w;      // 每帧高度=128

    for (int y = 0; y < h; y++) {
        int frame = y / frameH;
        float phase = (float)frame / frames;  // 0~1 循环相位
        // 帧间双线性混合: 取相邻两帧相位
        float phN = frames;  // 帧数
        float ph4 = phase * 4.0f;  // 4段混合
        int seg0 = ((int)floorf(ph4)) % 4;
        int seg1 = (seg0 + 1) % 4;
        float tMix = ph4 - floorf(ph4);
        float sm = tMix * tMix * (3.0f - 2.0f * tMix);
        // 4个基准相位点
        float basePhases[4] = {0.0f, 0.25f, 0.5f, 0.75f};
        float p0 = basePhases[seg0];
        float p1 = basePhases[seg1];

        float fy = (float)(y % frameH) / frameH;
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w;
            // 两相位点的F1值 (使用环形voronoi保证平铺连续)
            auto worleyAt = [&](float ph) {
                float a = ph * 6.28318f;
                float ox = cosf(a) * 0.35f + ph * 0.30f;
                float oy = sinf(a) * 0.35f + ph * 0.18f;
                // 坐标映射到gridN×gridN环形空间, density=gridN保证整数单元
                float gx = (fx + ox) * density;
                float gy = (fy + oy) * density;
                int gridN = (int)density;
                // 环绕到[0,gridN)范围
                gx = fmodf(gx, (float)gridN); if (gx < 0) gx += gridN;
                gy = fmodf(gy, (float)gridN); if (gy < 0) gy += gridN;
                VoronoiResult vr = voronoi2DTiled(gx, gy, gridN, seed, 1.0f);
                return vr.f1;
            };
            float v0 = worleyAt(p0);
            float v1 = worleyAt(p1);
            float v = lerp(v0, v1, sm);
            float norm = clamp01(v / 0.75f);
            uint8_t* p = t.pixel(x, y);
            p[0] = p[1] = p[2] = (uint8_t)(norm * 255);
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
// 花瓣形状SDF — 对照真实花瓣(樱花/玫瑰参考图)
// 关键: 多数花瓣是「先端宽圆 + 浅凹缺, 基部收窄」, 绝不是菱形/多边形!
// 尖端=+Y, 基部=-Y; 返回正值=内部
// ============================================================================

static float petalLen2(float x, float y) {
    return sqrtf(x * x + y * y);
}

static float sdPetalEllipse(float nx, float ny, float a, float b, float cy) {
    float px = nx / std::max(0.02f, a);
    float py = (ny - cy) / std::max(0.02f, b);
    return 1.0f - petalLen2(px, py);
}

// 平滑并集 / 交集 (正值=内部; 并=smax, 交=smin)
static float petalSmin(float a, float b, float k) {
    float h = clamp01(0.5f + 0.5f * (b - a) / k);
    return lerp(b, a, h) - k * h * (1.0f - h);
}
static float petalSmax(float a, float b, float k) {
    return -petalSmin(-a, -b, k);
}

// 扇形/心形主体: 单椭圆体 + 基部短收尖 (无细长柄!), 可选先端凹缺
static float sdPetalFan(float nx, float ny, float halfW, float halfH, float cy,
                       float basePoint, float notchAmt, float notchWide) {
    float py = (ny - cy) / std::max(0.02f, halfH);
    float base = clamp01(-py);
    // 基部短距离收成钝尖 — 三次曲线: 只在很靠下才收, 避免蝌蚪长柄
    float wa = halfW * (1.0f - basePoint * base * base * base);
    float tip = clamp01(py);
    wa *= (1.0f - 0.04f * tip * tip);
    float sdf = 1.0f - petalLen2(nx / std::max(0.02f, wa), py);

    if (notchAmt > 0.001f && ny > 0.10f) {
        float t = clamp01((ny - 0.10f) / 0.90f);
        float gx = expf(-(nx * nx) / std::max(0.02f, notchWide));
        sdf -= powf(t, 1.35f) * gx * notchAmt;
    }
    return sdf;
}

// 玫瑰: 宽扇形浅心 — 先端宽浅凹, 基部短尖, 近方形 (参照玫瑰.jpeg)
static float petalPointed(float nx, float ny, float curl) {
    (void)curl;
    float sdf = sdPetalFan(nx, ny, 0.92f, 0.78f, 0.06f, 0.55f, 0.16f, 0.10f);
    if (ny > 0.0f) {
        float shoulder = clamp01(ny / 0.7f);
        float side = 1.0f - fabsf(fabsf(nx) - 0.55f) * 2.0f;
        sdf += shoulder * 0.035f * clamp01(side);
    }
    return sdf;
}

// 樱花: 更宽更扁 + 深中央V缺 (参照樱花.jpeg, 宽>高)
static float petalNotched(float nx, float ny, float curl) {
    (void)curl;
    return sdPetalFan(nx, ny, 0.98f, 0.72f, 0.02f, 0.48f, 0.48f, 0.055f);
}

// 梅花: 略瘦于樱、V缺较浅、更「尖圆」
static float petalPlum(float nx, float ny, float curl) {
    (void)curl;
    return sdPetalFan(nx, ny, 0.86f, 0.82f, 0.00f, 0.42f, 0.32f, 0.048f);
}

// 倒卵/圆卵 (茶花/腊梅/桃/月见草): 光滑卵形, 无V缺 — 与玫瑰/樱花明显不同
static float petalObovate(float nx, float ny, float curl) {
    (void)curl;
    float cy = 0.05f;
    float a = 0.76f, b = 0.88f;
    float py = (ny - cy) / b;
    float base = clamp01(-py);
    float tip = clamp01(py);
    float wa = a * (1.0f - 0.22f * base * base) * (1.0f - 0.05f * tip * tip);
    return 1.0f - petalLen2(nx / std::max(0.02f, wa), py);
}

// 茉莉: 近圆小瓣
static float petalRound(float nx, float ny, float curl) {
    float sdf = sdPetalEllipse(nx, ny, 0.82f, 0.86f, -0.02f);
    if (ny > 0.40f) {
        float t = clamp01((ny - 0.40f) / 0.60f);
        sdf -= t * t * 0.04f;
    }
    if (sdf > -0.10f) {
        float ang = atan2f(ny, nx + 1e-4f);
        sdf += sinf(ang * 5.0f + curl * 3.0f) * 0.012f * clamp01(0.10f - fabsf(sdf));
    }
    return sdf;
}

// 风信子: 略长卵 + 波浪缘
static float petalWavy(float nx, float ny, float curl) {
    float sdf = sdPetalEllipse(nx, ny, 0.55f, 0.90f, -0.02f);
    float ang = atan2f(ny, nx + 1e-4f);
    float edge = clamp01(0.14f - fabsf(sdf));
    sdf += (sinf(ang * 7.0f) * 0.055f + sinf(ang * 13.0f) * 0.022f) * (0.5f + curl) * edge;
    return sdf;
}

// 玉兰: 窄卵形
static float petalSpatulate(float nx, float ny, float curl) {
    (void)curl;
    float cy = -0.06f;
    float a = 0.50f, b = 0.94f;
    float py = (ny - cy) / b;
    float tip = clamp01(py);
    float base = clamp01(-py);
    float wa = a * (1.0f - 0.18f * tip * tip) * (1.0f - 0.12f * base * base);
    return 1.0f - petalLen2(nx / std::max(0.02f, wa), py);
}

// 蝶形侧瓣
static float petalButterfly(float nx, float ny, float curl) {
    (void)curl;
    float wing = std::max(0.0f, sinf((ny + 0.1f) * 2.2f)) * 0.10f;
    return sdPetalFan(nx, ny, 0.80f + wing, 0.85f, 0.0f, 0.35f, 0.06f, 0.08f);
}

// 康乃馨皱边
static float petalFrilled(float nx, float ny, float curl) {
    float sdf = sdPetalFan(nx, ny, 0.84f, 0.80f, 0.0f, 0.30f, 0.08f, 0.08f);
    float ang = atan2f(ny, nx + 1e-4f);
    float edge = clamp01(0.16f - fabsf(sdf));
    float frill = sinf(ang * 16.0f) * 0.065f + sinf(ang * 28.0f) * 0.032f + sinf(ang * 8.0f) * 0.038f;
    sdf += frill * (0.6f + curl) * edge;
    return sdf;
}

// 彼岸花/菊花条瓣
static float petalLanceolate(float nx, float ny, float curl) {
    float bend = sinf(ny * 2.5f + curl) * 0.035f;
    return sdPetalEllipse(nx - bend, ny, 0.30f, 0.94f, 0.0f);
}

// 牵牛
static float petalTubular(float nx, float ny, float curl) {
    float tube = sdPetalEllipse(nx, ny, 0.22f, 0.55f, -0.35f);
    float flare = sdPetalEllipse(nx, ny, 0.78f, 0.48f, 0.35f);
    float sdf = petalSmax(tube, flare, 0.12f);
    if (ny > 0.15f) {
        float ang = atan2f(ny, nx + 1e-4f);
        float f = clamp01((ny - 0.15f) / 0.85f);
        sdf += sinf(ang * 5.0f) * 0.055f * f;
    }
    (void)curl;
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
        case PETAL_FRILLED:      return petalPlum(nx, ny, curl); // 梅花专用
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
            // 轮廓由形状SDF决定; 宽高比由mesh shapeParam缩放 (避免贴图+网格双重压窄)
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
            float edgeSat = clamp01(1.0f - sdf * 3.5f);
            bool softEdgeNoBorder = (p.shape == PETAL_POINTED) ||
                (p.shape == PETAL_OBOVATE && p.saturation < 0.12f);
            bool cherryBloom = (p.shape == PETAL_OBOVATE && p.seed == 2);
            bool camelliaBloom = (p.shape == PETAL_OBOVATE && p.seed == 10); // 茶花: 中心粉边缘白

            if (cherryBloom) {
                // 中心=白与桃粉中间色 → 边缘=桃花粉, 柔和过渡
                float t = clamp01(1.0f - sdf * 2.0f);
                t = t * t * (3.0f - 2.0f * t);
                sat = lerp(0.31f, 0.58f, t);
                hue = lerp(348.0f, 345.0f, t);
            } else if (camelliaBloom) {
                // 从几何中心点连续渐变到边缘白 (无硬粉核、无陡峭S曲线)
                float r = sqrtf(nx * nx + ny * ny);
                float t = r / (r + std::max(0.04f, sdf)); // 中心0 → 轮廓边≈1
                t = clamp01(t);
                t = powf(t, 0.90f); // 略拉长粉色, 全程仍平滑
                sat = lerp(0.58f, 0.02f, t);
                hue = lerp(346.0f, 350.0f, t);
            } else if (p.shape == PETAL_POINTED || softEdgeNoBorder) {
                float baseFade = clamp01((-ny + 0.15f) / 0.95f);
                sat = p.saturation * (0.92f + n1 * 0.06f) * (1.0f - 0.25f * baseFade);
            } else if (p.shape == PETAL_NOTCHED || p.shape == PETAL_FRILLED || p.shape == PETAL_OBOVATE) {
                sat = std::min(1.0f, sat * (0.55f + 0.55f * edgeSat));
            }
            float light = p.lightness + n1 * 0.05f - 0.025f + n2 * 0.03f;
            if (cherryBloom) {
                float t = clamp01(1.0f - sdf * 2.0f);
                t = t * t * (3.0f - 2.0f * t);
                light = lerp(0.845f, 0.74f, t) + n1 * 0.02f;
                light = clamp01(light);
            } else if (camelliaBloom) {
                float r = sqrtf(nx * nx + ny * ny);
                float t = r / (r + std::max(0.04f, sdf));
                t = clamp01(t);
                t = powf(t, 0.90f);
                light = lerp(0.70f, 0.97f, t) + n1 * 0.012f;
                light = clamp01(light);
            } else if (softEdgeNoBorder || p.shape == PETAL_POINTED) {
                light = clamp01(light + (1.0f - edgeSat) * 0.03f);
            } else {
                light = clamp01(light + (1.0f - edgeSat) * 0.10f);
            }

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

            if (!softEdgeNoBorder && !cherryBloom && !camelliaBloom && p.shape != PETAL_POINTED) {
                float edgeDark = clamp01(sdf * ((float)w / 40.0f));
                light *= 0.62f + 0.38f * edgeDark;
            }

            Color c = hsl2rgb(hue, sat, clamp01(light));
            if (softEdgeNoBorder || cherryBloom || camelliaBloom || p.shape == PETAL_POINTED) {
                c.a = clamp01(sdf * ((float)w / 28.0f)); // 柔边同色淡出
            } else {
                c.a = aa;
            }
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
