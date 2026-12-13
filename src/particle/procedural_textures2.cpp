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
                float amp = p.amplitude * powf(0.7f, (float)i);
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
