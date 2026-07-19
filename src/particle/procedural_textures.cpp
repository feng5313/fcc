// ============================================================================
// procedural_textures.cpp — 程序化贴图生成器实现 (Part 1: 基础+树叶+花瓣+纸张)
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
// 树叶纹理
// ============================================================================
Texture generateLeaf(const LeafParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 100);

    float cx = w * 0.5f, cy = h * 0.5f;
    float halfW = w * 0.5f * p.aspectRatio;
    float halfH = h * 0.5f;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float dx = (x - cx) / halfW;
            float dy = (y - cy) / halfH;

            // 叶形: 椭圆 + 尖端收窄 (橡树叶/普通叶混合)
            float r = sqrtf(dx * dx + dy * dy);
            // 叶尖形状: |y|越大越窄
            float leafShape = 1.0f - dy * dy * 0.8f;
            // 底部(茎部)收窄
            float stemNarrow = 1.0f - std::max(0.0f, -dy) * 0.5f;

            // 锯齿边缘
            float angle = atan2f(dy, dx);
            float serration = 1.0f + sinf(angle * p.veins * 2.0f) * p.serration * 0.1f;

            float inLeaf = (r < leafShape * stemNarrow * serration) ? 1.0f : 0.0f;
            // 抗锯齿边缘
            float edgeDist = leafShape * stemNarrow * serration - r;
            float aa = clamp01(edgeDist * 8.0f);
            inLeaf = aa;

            if (aa > 0.01f) {
                // 颜色变化: FBM噪声
                float n = fbm2D(perlin, dx * 3.0f, dy * 3.0f, 4) * 0.5f + 0.5f;
                float hueVar = p.hue + n * 15.0f - 7.5f;
                float lightVar = p.lightness + n * 0.1f - 0.05f;
                Color c = hsl2rgb(hueVar, p.saturation * (0.8f + n * 0.2f), lightVar);

                // 叶脉
                float veinDist = 1e10f;
                // 主脉
                float mainVein = fabsf(dx) * 8.0f;
                veinDist = std::min(veinDist, mainVein);
                // 侧脉
                for (int v = 1; v <= p.veins; v++) {
                    float vy = (float)v / (p.veins + 1) * 2.0f - 1.0f;
                    // 侧脉方向
                    float vAngle = atan2f(dy - vy, dx);
                    float vDist = fabsf(sinf(vAngle - (v > p.veins/2 ? 0.4f : -0.4f))) * 
                                  fabsf(dy - vy) * (p.veins * 2.0f);
                    veinDist = std::min(veinDist, vDist);
                }

                float veinFactor = clamp01(veinDist * 0.5f);
                float veinDark = 1.0f - p.veinContrast * (1.0f - veinFactor);
                c.r *= veinDark; c.g *= veinDark; c.b *= veinDark;

                // 边缘暗化
                float edgeDark = clamp01(edgeDist * 4.0f);
                c.r *= 0.5f + 0.5f * edgeDark;
                c.g *= 0.5f + 0.5f * edgeDark;
                c.b *= 0.5f + 0.5f * edgeDark;

                c.a = aa;
                packRGBA(t.pixel(x, y), c);
            }
        }
    }
    return t;
}

// ============================================================================
// 花瓣纹理
// ============================================================================
Texture generatePetal(const PetalParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 77);

    float cx = w * 0.5f, cy = h * 0.5f;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float nx = (x - cx) / (w * 0.5f);
            float ny = (y - cy) / (h * 0.5f);

            // 花瓣形状: 水滴形 (底部宽圆, 尖端窄)
            float r = sqrtf(nx * nx + ny * ny);
            float shape = 1.0f - std::max(0.0f, ny) * 0.5f;
            // 卷曲
            float curlWave = sinf(ny * 3.14159f) * p.curl;
            shape *= (1.0f + curlWave * fabsf(nx));

            float aa = clamp01((shape - r) * 10.0f);

            if (aa > 0.01f) {
                // 渐变色: 基部→尖端
                float gradient = (ny + 1.0f) * 0.5f;
                float hue = lerp(p.hue1, p.hue2, gradient);
                // 噪声纹理
                float n = fbm2D(perlin, nx * 4.0f, ny * 4.0f, 3) * 0.5f + 0.5f;
                float n2 = turbulence2D(perlin2, nx * 8.0f, ny * 8.0f, 3);
                hue += n * 10.0f - 5.0f;
                float light = p.lightness + n * 0.08f - 0.04f + n2 * 0.05f;
                Color c = hsl2rgb(hue, p.saturation * (0.85f + n * 0.15f), light);
                c.a = aa;
                packRGBA(t.pixel(x, y), c);
            }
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

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w, fy = (float)y / h;
            // 基础色
            float n = fbm2D(perlin, fx * 3.0f, fy * 3.0f, 5) * 0.5f + 0.5f;
            // 纤维纹理 (高频条纹)
            float fiberAngle = fbm2D(perlin2, fx * 2.0f, fy * 2.0f, 3) * 3.14159f;
            float fx2 = cosf(fiberAngle) * p.fiberDensity;
            float fy2 = sinf(fiberAngle) * p.fiberDensity;
            float fiber = fabsf(sinf(fx * fx2 + fy * fy2));
            fiber = powf(fiber, 3.0f);

            float light = p.lightness + n * 0.06f - 0.03f - fiber * 0.1f;
            Color c = hsl2rgb(p.hue, p.saturation, clamp01(light));
            // 添加细微的色斑
            float spot = turbulence2D(perlin2, fx * 12.0f, fy * 12.0f, 3);
            if (spot > 0.55f) {
                c.r *= 0.92f; c.g *= 0.92f; c.b *= 0.88f;
            }
            c.a = 1.0f;
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

} // namespace ptex
