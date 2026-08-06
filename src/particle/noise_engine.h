#pragma once
// ============================================================================
// noise_engine.h — 过程化噪声引擎
//
// 包含 Perlin噪声、Simplex噪声、FBM分形布朗运动、湍流、山脊噪声、
// Voronoi/Worley噪声。所有函数为内联实现，无外部依赖。
// 这是程序化贴图系统和粒子系统的基础工具。
// ============================================================================
#include <cmath>
#include <cstdint>
#include <algorithm>

namespace ptex {

// ============================================================================
// 哈希函数
// ============================================================================
inline float hash01(int x) {
    x = ((x >> 16) ^ x) * 0x45d9f3b;
    x = ((x >> 16) ^ x) * 0x45d9f3b;
    x = (x >> 16) ^ x;
    return (x & 0xFFFFFF) / 16777215.0f;
}

inline float hash2D(float x, float y) {
    int n = (int)(x * 127.1f + y * 311.7f);
    return hash01(n) * 2.0f - 1.0f;
}

inline float hash3D(float x, float y, float z) {
    int n = (int)(x * 127.1f + y * 311.7f + z * 74.7f);
    return hash01(n) * 2.0f - 1.0f;
}

// 平滑插值 (Hermite)
inline float smoothstep(float t) {
    return t * t * (3.0f - 2.0f * t);
}
inline float smootherstep(float t) {
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

inline float lerp(float a, float b, float t) {
    return a + (b - a) * t;
}

inline float clamp01(float v) {
    return std::max(0.0f, std::min(1.0f, v));
}

// ============================================================================
// Perlin 噪声 2D
// ============================================================================
class PerlinNoise2D {
public:
    PerlinNoise2D(uint32_t seed = 12345) {
        // 初始化排列表（经典 Ken Perlin 算法）
        int p[256];
        for (int i = 0; i < 256; i++) p[i] = i;
        // 使用种子打乱
        uint32_t state = seed;
        for (int i = 255; i > 0; i--) {
            state = state * 1103515245u + 12345u;
            int j = state % (i + 1);
            std::swap(p[i], p[j]);
        }
        for (int i = 0; i < 512; i++) perm_[i] = p[i & 255];
    }

    float noise(float x, float y) const {
        int xi = (int)floor(x) & 255;
        int yi = (int)floor(y) & 255;
        float xf = x - floor(x);
        float yf = y - floor(y);
        float u = smootherstep(xf);
        float v = smootherstep(yf);

        int aa = perm_[perm_[xi] + yi];
        int ab = perm_[perm_[xi] + yi + 1];
        int ba = perm_[perm_[xi + 1] + yi];
        int bb = perm_[perm_[xi + 1] + yi + 1];

        float x1 = lerp(grad(aa, xf, yf), grad(ba, xf - 1, yf), u);
        float x2 = lerp(grad(ab, xf, yf - 1), grad(bb, xf - 1, yf - 1), u);
        return lerp(x1, x2, v); // [-1, 1]
    }

private:
    int perm_[512];

    static float grad(int hash, float x, float y) {
        switch (hash & 7) {
            case 0: return  x + y;
            case 1: return -x + y;
            case 2: return  x - y;
            case 3: return -x - y;
            case 4: return  x;
            case 5: return -x;
            case 6: return  y;
            default: return -y;
        }
    }
};

// ============================================================================
// Perlin 噪声 3D
// ============================================================================
class PerlinNoise3D {
public:
    PerlinNoise3D(uint32_t seed = 12345) {
        int p[256];
        for (int i = 0; i < 256; i++) p[i] = i;
        uint32_t state = seed;
        for (int i = 255; i > 0; i--) {
            state = state * 1103515245u + 12345u;
            int j = state % (i + 1);
            std::swap(p[i], p[j]);
        }
        for (int i = 0; i < 512; i++) perm_[i] = p[i & 255];
    }

    float noise(float x, float y, float z) const {
        int xi = (int)floor(x) & 255;
        int yi = (int)floor(y) & 255;
        int zi = (int)floor(z) & 255;
        float xf = x - floor(x);
        float yf = y - floor(y);
        float zf = z - floor(z);
        float u = smootherstep(xf);
        float v = smootherstep(yf);
        float w = smootherstep(zf);

        int a  = perm_[xi] + yi;
        int aa = perm_[a] + zi;
        int ab = perm_[a + 1] + zi;
        int b  = perm_[xi + 1] + yi;
        int ba = perm_[b] + zi;
        int bb = perm_[b + 1] + zi;

        float x1 = lerp(grad(perm_[aa], xf, yf, zf),
                        grad(perm_[ba], xf - 1, yf, zf), u);
        float x2 = lerp(grad(perm_[ab], xf, yf - 1, zf),
                        grad(perm_[bb], xf - 1, yf - 1, zf), u);
        float y1 = lerp(x1, x2, v);
        float x3 = lerp(grad(perm_[aa + 1], xf, yf, zf - 1),
                        grad(perm_[ba + 1], xf - 1, yf, zf - 1), u);
        float x4 = lerp(grad(perm_[ab + 1], xf, yf - 1, zf - 1),
                        grad(perm_[bb + 1], xf - 1, yf - 1, zf - 1), u);
        float y2 = lerp(x3, x4, v);
        return lerp(y1, y2, w); // [-1, 1]
    }

private:
    int perm_[512];

    static float grad(int hash, float x, float y, float z) {
        switch (hash & 15) {
            case 0: return  x + y;
            case 1: return -x + y;
            case 2: return  x - y;
            case 3: return -x - y;
            case 4: return  x + z;
            case 5: return -x + z;
            case 6: return  x - z;
            case 7: return -x - z;
            case 8: return  y + z;
            case 9: return -y + z;
            case 10: return  y - z;
            case 11: return -y - z;
            case 12: return  x + y;
            case 13: return -x + y;
            case 14: return  y - z;
            default: return -y - z;
        }
    }
};

// ============================================================================
// FBM (分形布朗运动) — 多倍频Perlin叠加
// ============================================================================
inline float fbm2D(const PerlinNoise2D& perlin, float x, float y,
                   int octaves = 5, float lacunarity = 2.0f,
                   float gain = 0.5f) {
    float sum = 0.0f, amp = 1.0f, freq = 1.0f, norm = 0.0f;
    for (int i = 0; i < octaves; i++) {
        sum += amp * perlin.noise(x * freq, y * freq);
        norm += amp;
        amp *= gain;
        freq *= lacunarity;
    }
    return sum / norm; // ~[-1, 1]
}

inline float fbm3D(const PerlinNoise3D& perlin, float x, float y, float z,
                   int octaves = 5, float lacunarity = 2.0f,
                   float gain = 0.5f) {
    float sum = 0.0f, amp = 1.0f, freq = 1.0f, norm = 0.0f;
    for (int i = 0; i < octaves; i++) {
        sum += amp * perlin.noise(x * freq, y * freq, z * freq);
        norm += amp;
        amp *= gain;
        freq *= lacunarity;
    }
    return sum / norm;
}

// ============================================================================
// 湍流 (Turbulence) — |FBM|
// ============================================================================
inline float turbulence2D(const PerlinNoise2D& perlin, float x, float y,
                          int octaves = 5) {
    float sum = 0.0f, amp = 1.0f, freq = 1.0f, norm = 0.0f;
    for (int i = 0; i < octaves; i++) {
        sum += amp * fabsf(perlin.noise(x * freq, y * freq));
        norm += amp;
        amp *= 0.5f;
        freq *= 2.0f;
    }
    return sum / norm; // [0, 1]
}

// ============================================================================
// 山脊噪声 (Ridged) — 1 - |noise|
// ============================================================================
inline float ridged2D(const PerlinNoise2D& perlin, float x, float y,
                      int octaves = 5) {
    float sum = 0.0f, amp = 1.0f, freq = 1.0f, norm = 0.0f;
    for (int i = 0; i < octaves; i++) {
        float n = 1.0f - fabsf(perlin.noise(x * freq, y * freq));
        n = n * n;
        sum += amp * n;
        norm += amp;
        amp *= 0.5f;
        freq *= 2.0f;
    }
    return sum / norm; // [0, 1]
}

// ============================================================================
// Voronoi / Worley 噪声 2D
// ============================================================================
struct VoronoiResult {
    float f1;     // 最近特征点距离
    float f2;     // 第二近特征点距离
    float edge;   // f2-f1, 用于绘制边缘
    float cellX;  // 特征点x
    float cellY;  // 特征点y
};

// 环形(Toroidal) Voronoi: 在 gridN×gridN 网格上做平铺连续采样
// 坐标 x,y ∈ [0, gridN), 越界自动环绕 → 纹理上下左右无缝平铺
inline VoronoiResult voronoi2DTiled(float x, float y, int gridN,
                                    uint32_t seed = 42, float jitter = 1.0f) {
    VoronoiResult r = {1e10f, 1e10f, 0, 0, 0};
    int cx = (int)floor(x);
    int cy = (int)floor(y);
    auto wrap = [gridN](int v) { return ((v % gridN) + gridN) % gridN; };

    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            int wcx = wrap(cx + dx);
            int wcy = wrap(cy + dy);
            uint32_t h = (uint32_t)(wcx * 374761393u + wcy * 668265263u + seed);
            h = (h ^ (h >> 13)) * 1274126177u;
            // 特征点在环形空间中的位置
            float ppx = (float)wcx + hash01(h) * jitter;
            float ppy = (float)wcy + hash01(h * 13 + 3) * jitter;
            // 环形距离: 找最短的环绕路径
            float ddx = ppx - x, ddy = ppy - y;
            // 考虑平移副本: 如果距离超过gridN/2, 从另一侧环绕
            if (ddx >  gridN * 0.5f) ddx -= gridN;
            if (ddx < -gridN * 0.5f) ddx += gridN;
            if (ddy >  gridN * 0.5f) ddy -= gridN;
            if (ddy < -gridN * 0.5f) ddy += gridN;
            float d = sqrtf(ddx * ddx + ddy * ddy);
            if (d < r.f1) {
                r.f2 = r.f1;
                r.f1 = d;
                r.cellX = ppx;
                r.cellY = ppy;
            } else if (d < r.f2) {
                r.f2 = d;
            }
        }
    }
    r.edge = r.f2 - r.f1;
    return r;
}

inline VoronoiResult voronoi2D(float x, float y, float density = 1.0f,
                               uint32_t seed = 42) {

    VoronoiResult r = {1e10f, 1e10f, 0, 0, 0};
    int cx = (int)floor(x * density);
    int cy = (int)floor(y * density);

    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            int cellX = cx + dx, cellY = cy + dy;
            uint32_t h = (uint32_t)(cellX * 374761393 + cellY * 668265263 + seed);
            h = (h ^ (h >> 13)) * 1274126177u;
            float px = (float)cellX + hash01(h) + hash01(h * 7 + 1);
            float py = (float)cellY + hash01(h * 13 + 3) + hash01(h * 17 + 5);
            px /= density;
            py /= density;
            float ddx = px - x, ddy = py - y;
            float d = sqrtf(ddx * ddx + ddy * ddy);
            if (d < r.f1) {
                r.f2 = r.f1;
                r.f1 = d;
                r.cellX = px;
                r.cellY = py;
            } else if (d < r.f2) {
                r.f2 = d;
            }
        }
    }
    r.edge = r.f2 - r.f1;
    return r;
}

// ============================================================================
// 颜色工具
// ============================================================================
struct Color {
    float r, g, b, a;
};

inline Color lerpColor(const Color& a, const Color& b, float t) {
    return {lerp(a.r, b.r, t), lerp(a.g, b.g, t), lerp(a.b, b.b, t), lerp(a.a, b.a, t)};
}

// HSL → RGB
inline Color hsl2rgb(float h, float s, float l, float a = 1.0f) {
    float c = (1.0f - fabsf(2.0f * l - 1.0f)) * s;
    float hp = h / 60.0f;
    float x = c * (1.0f - fabsf(fmodf(hp, 2.0f) - 1.0f));
    float r1, g1, b1;
    if (hp < 1)      { r1 = c; g1 = x; b1 = 0; }
    else if (hp < 2) { r1 = x; g1 = c; b1 = 0; }
    else if (hp < 3) { r1 = 0; g1 = c; b1 = x; }
    else if (hp < 4) { r1 = 0; g1 = x; b1 = c; }
    else if (hp < 5) { r1 = x; g1 = 0; b1 = c; }
    else             { r1 = c; g1 = 0; b1 = x; }
    float m = l - c * 0.5f;
    return {r1 + m, g1 + m, b1 + m, a};
}

// RGBA 字节打包 (Color分量范围0.0~1.0, 转为0~255字节)
inline void packRGBA(uint8_t* dst, const Color& c) {
    dst[0] = (uint8_t)(clamp01(c.r) * 255.0f + 0.5f);
    dst[1] = (uint8_t)(clamp01(c.g) * 255.0f + 0.5f);
    dst[2] = (uint8_t)(clamp01(c.b) * 255.0f + 0.5f);
    dst[3] = (uint8_t)(clamp01(c.a) * 255.0f + 0.5f);
}

} // namespace ptex
