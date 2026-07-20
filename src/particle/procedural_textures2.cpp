// ============================================================================
// procedural_textures2.cpp — 程序化贴图生成器 (Part 2: 火+雪花+闪电+水+冰)
// ============================================================================
#include "procedural_textures.h"
#include "noise_engine.h"
#include <cmath>
#include <algorithm>

namespace ptex {

static Texture makeTex(int w, int h) {
    Texture t;
    t.width = w;
    t.height = h;
    t.data.resize((size_t)w * h * 4, 0);
    return t;
}

// ============================================================================
// 火焰粒子贴图 — 单个火舌/火苗元素 (非预乘alpha)
// 整体火焰效果由粒子系统发射大量火舌粒子形成
// ============================================================================
Texture generateFire(const FireParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 50);
    float cx = w * 0.5f, cy = h * 0.5f;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            // 归一化坐标: nx左右, ny上下(正=上=火焰尖端)
            float nx = (x - cx) / (w * 0.5f);
            float ny = -(y - cy) / (h * 0.5f); // 翻转Y: 上=正
            // 火舌形状: 水滴形, 底圆顶尖
            float tipNarrow = 1.0f - std::max(0.0f, ny) * 0.7f;
            float ax = nx / std::max(tipNarrow, 0.15f);
            float r = sqrtf(ax * ax + ny * ny);
            // 边缘噪声扰动 (火舌不规则边缘)
            float edgeWarp = fbm2D(perlin, nx * 3.0f, ny * 3.0f, 3) * 0.15f;
            float shape = 0.85f + edgeWarp - r;
            float aa = clamp01(shape * 5.0f);
            if (aa < 0.02f) continue;
            // 内部湍流纹理
            float turb = turbulence2D(perlin2, nx * 5.0f, ny * 5.0f, 3);
            float intensity = aa * (0.6f + turb * 0.4f) * p.intensity;
            intensity = clamp01(intensity);
            // 颜色: 底部(ny<0)白热→黄, 尖端(ny>0)橙→红→暗红
            float t1 = clamp01((ny + 1.0f) * 0.5f); // 0=底 1=尖
            Color c;
            if (t1 < 0.3f) {
                // 底部: 白热→黄
                float ft = t1 / 0.3f;
                c = {1.0f, lerp(0.95f, 0.8f, ft), lerp(0.85f, 0.2f, ft), intensity};
            } else if (t1 < 0.7f) {
                // 中部: 黄→橙
                float ft = (t1 - 0.3f) / 0.4f;
                c = {1.0f, lerp(0.8f, 0.35f, ft), lerp(0.2f, 0.02f, ft), intensity};
            } else {
                // 尖端: 橙→暗红
                float ft = (t1 - 0.7f) / 0.3f;
                c = {lerp(1.0f, 0.5f, ft), lerp(0.35f, 0.05f, ft), 0.02f, intensity};
            }
            // 非预乘alpha: RGB保持原色, alpha单独控制
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

// ============================================================================
// 雪花纹理 (Koch分形)
// ============================================================================
static void drawThickLine(uint8_t* data, int w, int h,
                          float x0, float y0, float x1, float y1,
                          float thickness, const Color& color) {
    float dx = x1 - x0, dy = y1 - y0;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 0.5f) return;
    float nx = -dy / len, ny = dx / len; // 法向量
    int steps = (int)(len * 2);
    for (int s = 0; s <= steps; s++) {
        float t = (float)s / steps;
        float px = lerp(x0, x1, t);
        float py = lerp(y0, y1, t);
        for (float th = -thickness; th <= thickness; th += 0.5f) {
            int ix = (int)(px + nx * th);
            int iy = (int)(py + ny * th);
            if (ix >= 0 && ix < w && iy >= 0 && iy < h) {
                float dist2 = th * th;
                float alpha = clamp01(1.0f - dist2 / (thickness * thickness));
                uint8_t* p = &data[(iy * w + ix) * 4];
                p[0] = (uint8_t)(color.r * 255 * alpha + p[0] * (1-alpha));
                p[1] = (uint8_t)(color.g * 255 * alpha + p[1] * (1-alpha));
                p[2] = (uint8_t)(color.b * 255 * alpha + p[2] * (1-alpha));
                p[3] = (uint8_t)std::max((float)p[3], alpha * 255 * color.a);
            }
        }
    }
}

// 递归绘制雪花分支
static void drawSnowflakeBranch(uint8_t* data, int w, int h,
                                float x, float y, float angle, float length,
                                int depth, float thickness,
                                const PerlinNoise2D& perlin) {
    if (depth <= 0 || length < 1.0f) return;
    float x1 = x + cosf(angle) * length;
    float y1 = y + sinf(angle) * length;
    // 微小随机扰动 (使用噪声)
    float jitter = perlin.noise(x * 0.1f, y * 0.1f) * 3.0f;

    Color white = {0.85f, 0.9f, 1.0f, 1.0f};
    drawThickLine(data, w, h, x, y, x1, y1, thickness, white);

    // 子分支 (对称)
    float branchLen = length * (0.35f + jitter * 0.05f);
    float branchAngle = 1.047f; // ~60度
    // 左右分支
    drawSnowflakeBranch(data, w, h, x1 * 0.66f + x * 0.34f,
                        y1 * 0.66f + y * 0.34f,
                        angle - branchAngle, branchLen, depth - 1, thickness * 0.7f, perlin);
    drawSnowflakeBranch(data, w, h, x1 * 0.66f + x * 0.34f,
                        y1 * 0.66f + y * 0.34f,
                        angle + branchAngle, branchLen, depth - 1, thickness * 0.7f, perlin);
    // 末端继续
    drawSnowflakeBranch(data, w, h, x1, y1, angle, length * 0.6f, depth - 1, thickness * 0.8f, perlin);
}

Texture generateSnowflake(const SnowflakeParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    float cx = w * 0.5f, cy = h * 0.5f;
    float armLength = std::min(w, h) * 0.42f;

    for (int i = 0; i < p.branches; i++) {
        float angle = (float)i / p.branches * 2.0f * 3.14159265f - 1.5707963f;
        drawSnowflakeBranch((uint8_t*)t.data.data(), w, h,
                            cx, cy, angle, armLength, p.depth, p.thickness, perlin);
    }
    // 中心光晕
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float dx = x - cx, dy = y - cy;
            float r = sqrtf(dx * dx + dy * dy);
            if (r < armLength * 0.15f) {
                float glow = clamp01(1.0f - r / (armLength * 0.15f));
                uint8_t* px = t.pixel(x, y);
                px[0] = (uint8_t)std::max((float)px[0], glow * 255 * 0.8f);
                px[1] = (uint8_t)std::max((float)px[1], glow * 255 * 0.85f);
                px[2] = (uint8_t)std::max((float)px[2], glow * 255);
                px[3] = (uint8_t)std::max((float)px[3], glow * 255);
            }
        }
    }
    return t;
}

// ============================================================================
// 闪电纹理
// ============================================================================
Texture generateLightning(const LightningParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 200);

    // 主闪电路径: 中点位移法, 更大锯齿
    int segments = 48;
    std::vector<float> pathX(segments + 1);
    for (int i = 0; i <= segments; i++) {
        pathX[i] = 0.5f + perlin.noise(i * 0.3f, p.seed * 0.1f) * 0.12f;
    }
    // 中点位移
    for (int iter = 0; iter < 5; iter++) {
        for (int i = segments; i > 0; i--) {
            pathX[i] = (pathX[i] + pathX[i-1]) * 0.5f +
                       perlin2.noise(i * 3.0f + iter * 17, iter) * p.jaggedness * 0.15f;
        }
    }

    auto drawBolt = [&](float fx0, float fy0, float fx1, float fy1, float coreW, float glowW) {
        float dx = fx1 - fx0, dy = fy1 - fy0;
        float len = sqrtf(dx*dx + dy*dy);
        if (len < 0.001f) return;
        int minX = std::max(0, (int)(std::min(fx0, fx1) * w - glowW * w * 0.5f) - 1);
        int maxX = std::min(w-1, (int)(std::max(fx0, fx1) * w + glowW * w * 0.5f) + 1);
        int minY = std::max(0, (int)(std::min(fy0, fy1) * h - glowW * h * 0.5f) - 1);
        int maxY = std::min(h-1, (int)(std::max(fy0, fy1) * h + glowW * h * 0.5f) + 1);
        for (int py = minY; py <= maxY; py++) {
            for (int px = minX; px <= maxX; px++) {
                float wx = (float)px / w, wy = (float)py / h;
                float lt = ((wx - fx0) * dx + (wy - fy0) * dy) / (len * len);
                lt = clamp01(lt);
                float projX = lerp(fx0, fx1, lt);
                float projY = lerp(fy0, fy1, lt);
                float ddx = wx - projX, ddy = wy - projY;
                float dist = sqrtf(ddx * w * ddx * w + ddy * h * ddy * h) / w;
                // 极细白热核心 + 外部蓝白光晕
                float core = clamp01(1.0f - dist / (coreW * 0.5f));
                core = powf(core, 0.5f); // 更锐利
                float glow = clamp01(1.0f - dist / glowW);
                float alpha = std::max(core, glow * 0.35f);
                if (alpha < 0.02f) continue;
                uint8_t* p4 = t.pixel(px, py);
                float r = core * 1.0f + glow * 0.4f;
                float g = core * 0.98f + glow * 0.5f;
                float b = core * 1.0f + glow * 1.0f;
                p4[0] = (uint8_t)std::min(255.0f, p4[0] + r * 255 * alpha);
                p4[1] = (uint8_t)std::min(255.0f, p4[1] + g * 255 * alpha);
                p4[2] = (uint8_t)std::min(255.0f, p4[2] + b * 255 * alpha);
                p4[3] = (uint8_t)std::min(255.0f, p4[3] + alpha * 255);
            }
        }
    };

    // 主干: 细核心+光晕
    float coreWidth = p.glowWidth * 0.15f;
    float glowWidth = p.glowWidth * 0.8f;
    for (int i = 0; i < segments; i++) {
        float fy0 = (float)i / segments, fy1 = (float)(i+1) / segments;
        drawBolt(pathX[i], fy0, pathX[i+1], fy1, coreWidth / w * 8.0f, glowWidth / w * 8.0f);
    }
    // 分支: 更细
    for (int b = 0; b < p.branches; b++) {
        int startSeg = (int)(perlin.noise(b * 7.3f, 0) * 0.5f + 0.5f) * segments;
        if (startSeg < 1 || startSeg >= segments) startSeg = segments / 2;
        float bx = pathX[startSeg], by = (float)startSeg / segments;
        float bDir = (perlin2.noise(b * 5.1f, 1) > 0) ? 1.0f : -1.0f;
        float bLen = 0.12f + perlin.noise(b * 3.7f, 2) * 0.08f;
        int segs = 8;
        float prevX = bx, prevY = by;
        for (int s = 1; s <= segs; s++) {
            float ft = (float)s / segs;
            float cx = bx + bDir * ft * bLen + perlin2.noise(s * 2 + b, 3) * 0.02f;
            float cy = by + ft * bLen * 0.5f;
            drawBolt(prevX, prevY, cx, cy, coreWidth / w * 4.0f, glowWidth / w * 4.0f);
            prevX = cx; prevY = cy;
        }
    }
    return t;
}

// ============================================================================
// 水纹纹理
// ============================================================================
Texture generateWater(const WaterParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w, fy = (float)y / h;
            // 多频率波纹叠加
            float waves = 0;
            for (int i = 0; i < p.waves; i++) {
                float freq = p.wavelength * (1.0f + i * 0.5f);
                float amp = p.amplitude * powf(0.7f, i);
                // 波纹方向旋转
                float angle = (float)i * 0.7f;
                float rx = fx * cosf(angle) + fy * sinf(angle);
                float ry = -fx * sinf(angle) + fy * cosf(angle);
                waves += sinf((rx + ry) * freq * 6.28318f) * amp;
            }
            // FBM扰动使波纹不规则
            float distort = fbm2D(perlin, fx * 4.0f, fy * 4.0f, 4) * 0.2f;
            waves += distort;
            float v = clamp01(waves * 0.5f + 0.5f);
            // 深蓝→浅蓝反射
            float highlight = powf(v, 4.0f);
            Color c = {
                lerp(0.05f, 0.8f, highlight),
                lerp(0.2f, 0.9f, highlight),
                lerp(0.4f, 1.0f, highlight),
                1.0f
            };
            // 添加焦散光斑
            float caustic = ridged2D(perlin, fx * 8.0f + distort, fy * 8.0f + distort, 4);
            c.r += caustic * 0.2f;
            c.g += caustic * 0.25f;
            c.b += caustic * 0.3f;
            c.a = 0.8f;
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

// ============================================================================
// 冰晶纹理
// ============================================================================
Texture generateIce(const IceParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w, fy = (float)y / h;
            VoronoiResult vor = voronoi2D(fx, fy, p.density, p.seed);
            // 边缘锐度
            float edge = clamp01(1.0f - vor.edge * p.crystalSharpness * 10.0f);
            // 基础冰色
            float n = fbm2D(perlin, fx * 5.0f, fy * 5.0f, 4) * 0.5f + 0.5f;
            // 冰晶内部有折射纹理
            float refract = turbulence2D(perlin, 
                                         fx * p.density * 3.0f + vor.cellX * 2.0f,
                                         fy * p.density * 3.0f + vor.cellY * 2.0f, 3);
            Color c = {
                lerp(0.7f, 0.95f, n) * (0.8f + edge * 0.2f),
                lerp(0.85f, 1.0f, n) * (0.85f + edge * 0.15f),
                1.0f,
                1.0f
            };
            // 晶体边缘高亮
            if (edge > 0.7f) {
                float eh = (edge - 0.7f) / 0.3f;
                c.r = lerp(c.r, 1.0f, eh);
                c.g = lerp(c.g, 1.0f, eh);
                c.b = lerp(c.b, 1.0f, eh);
            }
            // 折射纹理
            c.r += refract * 0.1f;
            c.g += refract * 0.08f;
            c.a = clamp01(0.86f + edge * 0.14f);
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

} // namespace ptex
