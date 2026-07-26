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
// 火焰粒子贴图 — 真实火舌形态 (非预乘alpha)
// 多层径向渐变 + 不对称边缘 + 内部翻滚湍流 + 温度色彩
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
            float ny = -(y - cy) / (h * 0.5f); // 翻转Y: 上=正=火焰尖端
            // 不对称火舌: 底部宽圆, 向上快速收窄
            float taper = 1.0f - std::pow(std::max(0.0f, ny), 1.5f) * 0.85f;
            float ax = nx / std::max(taper, 0.1f);
            float r = sqrtf(ax * ax + ny * ny * 0.9f); // ny略压缩=火舌拉长
            // 多频率边缘扰动: 大尺度形态噪声 + 小尺度锯齿
            float warp1 = fbm2D(perlin, nx * 2.5f + p.seed * 0.01f, ny * 4.0f, 4) * 0.25f;
            float warp2 = perlin2.noise(nx * 8.0f, ny * 6.0f) * 0.08f;
            float shape = 0.9f + warp1 + warp2 - r;
            float aa = clamp01(shape * 4.0f);
            // 软边缘: alpha非线性衰减
            aa = aa * aa * (3.0f - 2.0f * aa); // smoothstep
            if (aa < 0.01f) continue;
            // 内部翻滚: 大尺度亮度变化模拟火焰内部对流
            float billow = turbulence2D(perlin2, nx * p.turbulenceScale, ny * p.turbulenceScale * 1.5f, 5);
            // 底部更亮(高温), 尖端更暗(冷却)
            float heatBase = 1.0f - clamp01((ny + 0.3f) * 0.8f); // 底部heat=1
            float intensity = aa * (0.5f + billow * 0.5f) * p.intensity * (0.6f + heatBase * 0.6f);
            intensity = clamp01(intensity);
            // 温度色彩: 黑体辐射
            // temp: 0=暗红(冷却) ~ 0.5=橙 ~ 0.8=黄 ~ 1=白热
            float temp = heatBase * (0.6f + billow * 0.4f);
            temp = clamp01(temp);
            Color c;
            if (temp > 0.85f) {
                float ft = (temp - 0.85f) / 0.15f;
                c = {1.0f, 0.95f + ft * 0.05f, 0.8f + ft * 0.15f, intensity};
            } else if (temp > 0.55f) {
                float ft = (temp - 0.55f) / 0.3f;
                c = {1.0f, lerp(0.55f, 0.95f, ft), lerp(0.1f, 0.8f, ft), intensity};
            } else if (temp > 0.25f) {
                float ft = (temp - 0.25f) / 0.3f;
                c = {lerp(0.8f, 1.0f, ft), lerp(0.2f, 0.55f, ft), lerp(0.02f, 0.1f, ft), intensity};
            } else {
                float ft = temp / 0.25f;
                c = {lerp(0.3f, 0.8f, ft), lerp(0.02f, 0.2f, ft), 0.01f, intensity};
            }
            packRGBA(t.pixel(x, y), c);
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
                // 极细白热核心 + 暖白电晕 (非蓝)
                float core = clamp01(1.0f - dist / (coreW * 0.5f));
                core = powf(core, 0.5f);
                float glow = clamp01(1.0f - dist / glowW);
                float alpha = std::max(core, glow * 0.35f);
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
