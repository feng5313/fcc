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
// 火焰粒子贴图 — 软气态羽流预览 (禁止蜡烛 tip taper)
// ============================================================================
Texture generateFire(const FireParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 50);
    PerlinNoise2D perlin3(p.seed + 100);
    float cx = w * 0.5f, cy = h * 0.5f;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float nx = (x - cx) / (w * 0.5f);
            float ny = -(y - cy) / (h * 0.5f); // 上=+
            // 软气团椭球 + FBM 镂空 (非锥形蜡烛)
            float ell = sqrtf(nx * nx * 1.15f + ny * ny * 0.85f);
            float tEll = clamp01((ell - 0.15f) / 0.90f);
            float env = 1.0f - tEll * tEll * (3.0f - 2.0f * tEll);
            env *= clamp01((ny + 0.95f) / 1.6f) * clamp01((0.95f - ny) / 1.4f);
            float warp = fbm2D(perlin, nx * 2.2f + p.seed * 0.01f, ny * 2.8f, 4) * 0.22f * p.turbulenceScale / 4.0f;
            float n = fbm2D(perlin2, nx * 3.0f + warp, ny * 3.5f - warp, 5) * 0.5f + 0.5f;
            float n2 = turbulence2D(perlin3, nx * 5.0f, ny * 5.5f, 3);
            float dens = env * lerp(0.35f, 1.15f, n) * lerp(0.55f, 1.1f, n2);
            dens = clamp01(dens * p.intensity);
            if (dens < 0.02f) continue;
            float temp = clamp01(dens * (0.55f + 0.45f * (0.3f - ny * 0.5f)));
            // 黑体近似色
            float R = clamp01(temp * 1.4f);
            float G = clamp01(temp * temp * 1.1f);
            float B = clamp01(temp * temp * temp * 0.55f);
            uint8_t* px = &t.data[(y * w + x) * 4];
            px[0] = (uint8_t)(R * 255.0f);
            px[1] = (uint8_t)(G * 255.0f);
            px[2] = (uint8_t)(B * 255.0f);
            px[3] = (uint8_t)(dens * 255.0f);
        }
    }
    return t;
}

// ============================================================================
// 雪花纹理 — 转发到10种风格变体生成器
// ============================================================================
Texture generateSnowflake(const SnowflakeParams& p) {
    return generateSnowflakeVariant((int)p.style, p.seed);
}

// ============================================================================
// 闪电纹理 — 经典中点位移折线 + 同源分叉 (与 GPU 算法同源)
// ============================================================================
Texture generateLightning(const LightningParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 200);

    const int segments = 32;
    std::vector<float> pathX(segments + 1);
    pathX[0] = 0.50f;
    pathX[segments] = 0.50f + (perlin.noise(p.seed * 0.1f, 1.0f) - 0.5f) * 0.15f;
    for (int i = 1; i < segments; i++) {
        float ft = (float)i / (float)segments;
        pathX[i] = pathX[0] * (1.0f - ft) + pathX[segments] * ft;
    }
    // 迭代中点位移
    for (int iter = 0; iter < 4; iter++) {
        int step = segments >> iter;
        if (step < 1) break;
        float amp = p.jaggedness * (0.22f / (float)(iter + 1));
        for (int i = step; i < segments; i += step) {
            float mid = 0.5f * (pathX[i - step] + pathX[std::min(i + step, segments)]);
            float n = perlin2.noise(i * 3.1f + iter * 17.0f, iter + p.seed * 0.01f);
            pathX[i] = mid + (n - 0.5f) * 2.0f * amp;
        }
    }

    auto drawBolt = [&](float fx0, float fy0, float fx1, float fy1, float coreW, float glowW) {
        float dx = fx1 - fx0, dy = fy1 - fy0;
        float len = sqrtf(dx * dx + dy * dy);
        if (len < 0.001f) return;
        int minX = std::max(0, (int)(std::min(fx0, fx1) * w - glowW * w) - 2);
        int maxX = std::min(w - 1, (int)(std::max(fx0, fx1) * w + glowW * w) + 2);
        int minY = std::max(0, (int)(std::min(fy0, fy1) * h - glowW * h) - 2);
        int maxY = std::min(h - 1, (int)(std::max(fy0, fy1) * h + glowW * h) + 2);
        for (int py = minY; py <= maxY; py++) {
            for (int px = minX; px <= maxX; px++) {
                float wx = (float)px / w, wy = (float)py / h;
                float lt = ((wx - fx0) * dx + (wy - fy0) * dy) / (len * len);
                lt = clamp01(lt);
                float projX = lerp(fx0, fx1, lt);
                float projY = lerp(fy0, fy1, lt);
                float ddx = (wx - projX) * w, ddy = (wy - projY) * h;
                float dist = sqrtf(ddx * ddx + ddy * ddy) / (float)w;
                float core = clamp01(1.0f - dist / (coreW * 0.45f));
                core = powf(core, 0.45f);
                float glow = clamp01(1.0f - dist / glowW);
                float alpha = std::max(core, glow * 0.38f);
                if (alpha < 0.02f) continue;
                uint8_t* p4 = t.pixel(px, py);
                float r = core * 1.0f + glow * 0.95f;
                float g = core * 0.98f + glow * 0.90f;
                float b = core * 0.94f + glow * 0.82f;
                p4[0] = (uint8_t)std::min(255.0f, p4[0] + r * 255 * alpha);
                p4[1] = (uint8_t)std::min(255.0f, p4[1] + g * 255 * alpha);
                p4[2] = (uint8_t)std::min(255.0f, p4[2] + b * 255 * alpha);
                p4[3] = (uint8_t)std::min(255.0f, p4[3] + alpha * 255);
            }
        }
    };

    float coreWidth = p.glowWidth * 0.12f;
    float glowWidth = p.glowWidth * 0.85f;
    for (int i = 0; i < segments; i++) {
        float fy0 = (float)i / segments, fy1 = (float)(i + 1) / segments;
        drawBolt(pathX[i], fy0, pathX[i + 1], fy1, coreWidth / w * 10.0f, glowWidth / w * 10.0f);
    }
    for (int b = 0; b < p.branches; b++) {
        float hb = perlin.noise(b * 7.3f, 0) * 0.5f + 0.5f;
        int startSeg = (int)(hb * (segments - 4)) + 2;
        if (startSeg < 2) startSeg = 2;
        if (startSeg > segments - 3) startSeg = segments - 3;
        float bx = pathX[startSeg], by = (float)startSeg / segments;
        float bDir = (perlin2.noise(b * 5.1f, 1) > 0) ? 1.0f : -1.0f;
        float bLen = 0.14f + perlin.noise(b * 3.7f, 2) * 0.10f;
        int segs = 10;
        float prevX = bx, prevY = by;
        for (int s = 1; s <= segs; s++) {
            float ft = (float)s / segs;
            float cx = bx + bDir * ft * bLen;
            float cy = by + ft * bLen * 0.55f;
            // 枝上也做一次中点扰动
            cx += (perlin2.noise(s * 2.0f + b, 3) - 0.5f) * p.jaggedness * 0.08f;
            drawBolt(prevX, prevY, cx, cy, coreWidth / w * 5.0f, glowWidth / w * 5.0f);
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
