// ============================================================================
// procedural_textures3.cpp — 程序化贴图生成器 (Part 3: 蒸汽+激光+墨渍+毛玻璃+裂纹+图集)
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
// 蒸汽纹理
// ============================================================================
Texture generateSteam(const SteamParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 30);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w, fy = (float)y / h;
            // 蒸汽柱形 (底部窄, 顶部扩散)
            float centerDist = fabsf(fx - 0.5f);
            float spread = 0.15f + fy * 0.3f;
            float column = clamp01(1.0f - centerDist / spread);
            // 湍流 (FBM + 时间变化感)
            float billow = fbm2D(perlin, fx * p.billowScale, fy * p.billowScale * 0.5f, 5);
            billow = billow * 0.5f + 0.5f;
            float billow2 = fbm2D(perlin2, fx * p.billowScale * 2.0f + 10.0f,
                                  fy * p.billowScale, 4) * 0.5f + 0.5f;
            // 合成 — 提高整体密度确保可见性
            float density = column * (0.3f + billow * 0.7f) * (0.3f + billow2 * 0.7f);
            // 底部浓, 顶部淡
            density *= (1.0f - fy * 0.3f);
            density *= p.softness;
            // 柔化边缘但保持可见
            density = powf(clamp01(density), 1.2f);
            density = clamp01(density * 2.0f); // 整体提亮
            Color c = {0.9f, 0.92f, 0.95f, density};
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

// ============================================================================
// 激光纹理
// ============================================================================
Texture generateLaser(const LaserParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w, fy = (float)y / h;
            float distFromCenter = fabsf(fx - 0.5f) * 2.0f; // [0,1]
            // 核心
            float core = clamp01(1.0f - distFromCenter / (p.coreWidth * 2.0f));
            // 辉光
            float glow = clamp01(1.0f - distFromCenter);
            glow = powf(glow, p.glowFalloff);
            // 沿长度方向轻微脉动
            float pulse = 0.9f + sinf(fy * 20.0f) * 0.1f;
            Color coreColor = hsl2rgb(p.hue, 0.3f, 0.95f);
            Color glowColor = hsl2rgb(p.hue, 1.0f, 0.5f);
            Color c = {
                lerp(glowColor.r, coreColor.r, core) * pulse,
                lerp(glowColor.g, coreColor.g, core) * pulse,
                lerp(glowColor.b, coreColor.b, core) * pulse,
                std::max(core, glow * 0.6f)
            };
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

// ============================================================================
// 墨渍纹理
// ============================================================================
Texture generateInk(const InkParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 600);

    float cx = w * 0.5f, cy = h * 0.5f;
    float radius = std::min(w, h) * 0.5f * p.spread;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float dx = (x - cx) / radius;
            float dy = (y - cy) / radius;
            float r = sqrtf(dx * dx + dy * dy);
            // 不规则边缘 (噪声扰动)
            float angle = atan2f(dy, dx);
            float edgeNoise = fbm2D(perlin, cosf(angle) * 2.0f, sinf(angle) * 2.0f, 4) * 0.3f + 0.7f;
            float inkShape = edgeNoise;
            float aa = clamp01((inkShape - r) * 8.0f);
            if (aa > 0.01f) {
                // 内部纹理 (浓淡变化)
                float inner = turbulence2D(perlin2, dx * 3.0f + 0.5f, dy * 3.0f + 0.5f, 4);
                float density = clamp01(aa * (0.6f + inner * 0.4f));
                Color c = hsl2rgb(p.hue, p.saturation, 0.2f + inner * 0.15f, density);
                packRGBA(t.pixel(x, y), c);
            }
        }
    }
    // 飞溅点
    for (int i = 0; i < p.splatterCount; i++) {
        float sa = perlin.noise(i * 17.3f, 3) * 3.14159f;
        float sd = 0.5f + fabsf(perlin2.noise(i * 7.1f, 2)) * 0.5f;
        float sr = 0.03f + fabsf(perlin.noise(i * 11.0f, 1)) * 0.05f;
        float sx = cx / w + cosf(sa) * sd * 0.4f;
        float sy = cy / h + sinf(sa) * sd * 0.4f;
        int sxi = (int)(sx * w), syi = (int)(sy * h);
        int srad = (int)(sr * std::min(w, h));
        for (int dy2 = -srad; dy2 <= srad; dy2++) {
            for (int dx2 = -srad; dx2 <= srad; dx2++) {
                int px = sxi + dx2, py = syi + dy2;
                if (px < 0 || px >= w || py < 0 || py >= h) continue;
                float d = sqrtf((float)(dx2*dx2 + dy2*dy2)) / srad;
                if (d < 1.0f) {
                    float a = (1.0f - d) * 0.8f;
                    uint8_t* p4 = t.pixel(px, py);
                    Color c = hsl2rgb(p.hue, p.saturation, 0.2f, a);
                    p4[0] = (uint8_t)(c.r * 255 * a + p4[0] * (1-a));
                    p4[1] = (uint8_t)(c.g * 255 * a + p4[1] * (1-a));
                    p4[2] = (uint8_t)(c.b * 255 * a + p4[2] * (1-a));
                    p4[3] = (uint8_t)std::max((float)p4[3], a * 255);
                }
            }
        }
    }
    return t;
}

// ============================================================================
// 毛玻璃纹理
// ============================================================================
Texture generateFrostedGlass(const FrostedGlassParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);
    PerlinNoise2D perlin2(p.seed + 80);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w, fy = (float)y / h;
            // 多层噪声叠加
            float n1 = fbm2D(perlin, fx * p.noiseScale, fy * p.noiseScale, 5) * 0.5f + 0.5f;
            float n2 = turbulence2D(perlin2, fx * p.noiseScale * 2.0f, fy * p.noiseScale * 2.0f, 4);
            // 毛玻璃效果: 高频噪声 + 半透明
            float frost = n1 * 0.6f + n2 * 0.4f;
            // 细微划痕
            float scratch = 0;
            for (int s = 0; s < 3; s++) {
                float angle = perlin.noise(s * 10, 0) * 3.14159f;
                float proj = fx * cosf(angle) + fy * sinf(angle);
                scratch += clamp01(1.0f - fabsf(sinf(proj * 50.0f + s)) * 0.1f) * 0.05f;
            }
            frost = clamp01(frost + scratch);
            Color c = {
                0.85f + frost * 0.15f,
                0.88f + frost * 0.12f,
                0.92f + frost * 0.08f,
                p.opacity + frost * 0.2f
            };
            packRGBA(t.pixel(x, y), c);
        }
    }
    return t;
}

// ============================================================================
// 裂纹纹理
// ============================================================================
Texture generateCrack(const CrackParams& p) {
    int w = p.width, h = p.height;
    Texture t = makeTex(w, h);
    PerlinNoise2D perlin(p.seed);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float fx = (float)x / w, fy = (float)y / h;
            VoronoiResult vor = voronoi2D(fx, fy, p.density, p.seed);
            // 裂纹宽度 (f2-f1差值小的地方 = 边缘)
            float edgeNarrow = clamp01(vor.edge * 20.0f);
            // 裂纹粗糙度
            float rough = turbulence2D(perlin, fx * p.density * 5.0f, fy * p.density * 5.0f, 4);
            float crackMask = 1.0f - edgeNarrow;
            crackMask *= (0.7f + rough * 0.3f);
            // 裂纹宽度
            float crackWidth = clamp01(1.0f - vor.edge * p.density * 10.0f / p.crackWidth);
            crackWidth = powf(crackWidth, 3.0f);
            if (crackWidth > 0.01f) {
                Color dark = {0.1f, 0.08f, 0.06f, crackWidth};
                packRGBA(t.pixel(x, y), dark);
            } else {
                // 非裂纹区域: 半透明背景
                float n = fbm2D(perlin, fx * 3.0f, fy * 3.0f, 3) * 0.5f + 0.5f;
                Color c = {0.5f + n * 0.3f, 0.48f + n * 0.3f, 0.45f + n * 0.3f, 0.15f};
                packRGBA(t.pixel(x, y), c);
            }
        }
    }
    return t;
}

// ============================================================================
// 纹理图集构建
// ============================================================================
TextureAtlas TextureAtlas::build(const Texture* textures, int count, int padding) {
    TextureAtlas atlas;
    if (count <= 0) return atlas;

    // 简单水平排列
    int totalW = 0, maxH = 0;
    for (int i = 0; i < count; i++) {
        totalW += textures[i].width + padding;
        maxH = std::max(maxH, textures[i].height);
    }
    totalW += padding; // 右边距

    atlas.texture = makeTex(totalW, maxH + padding * 2);
    int curX = padding;
    for (int i = 0; i < count; i++) {
        const Texture& src = textures[i];
        AtlasEntry e;
        e.x = curX; e.y = padding;
        e.w = src.width; e.h = src.height;
        e.u0 = (float)curX / (float)atlas.texture.width;
        e.v0 = (float)padding / (float)atlas.texture.height;
        e.u1 = (float)(curX + src.width) / (float)atlas.texture.width;
        e.v1 = (float)(padding + src.height) / (float)atlas.texture.height;
        // 拷贝像素 (从 padding 行开始)
        for (int y = 0; y < src.height; y++) {
            memcpy(atlas.texture.pixel(curX, padding + y), src.pixel(0, y), src.width * 4);
        }
        atlas.entries.push_back(e);
        curX += src.width + padding;
    }
    return atlas;
}

} // namespace ptex
