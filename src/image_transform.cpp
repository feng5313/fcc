// ============================================================================
// image_transform.cpp — 像素级几何变换实现
// resize: box-filter(缩小) / 双线性(放大, 预乘alpha)
// rotate: 90°整数倍无损重排 / 任意角度双线性+画布扩大
// ============================================================================
#include "image_transform.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

// ============================================================================
// 预乘/反预乘辅助 — 放大插值前先预乘，避免半透明边缘与透明像素混合发黑
// ============================================================================
static inline void premultiplyPixel(uint8_t* p) {
    int a = p[3];
    if (a == 255) return;
    if (a == 0) { p[0] = p[1] = p[2] = 0; return; }
    p[0] = (uint8_t)((p[0] * a + 127) / 255);
    p[1] = (uint8_t)((p[1] * a + 127) / 255);
    p[2] = (uint8_t)((p[2] * a + 127) / 255);
}

static inline void unpremultiplyPixel(uint8_t* p) {
    int a = p[3];
    if (a == 255 || a == 0) return;
    // 上取整还原，保证 a*255/255 边界正确
    p[0] = (uint8_t)std::min(255, (p[0] * 255 + a - 1) / a);
    p[1] = (uint8_t)std::min(255, (p[1] * 255 + a - 1) / a);
    p[2] = (uint8_t)std::min(255, (p[2] * 255 + a - 1) / a);
}

// ============================================================================
// resizeRGBA — 缩放
// ============================================================================
std::vector<uint8_t> resizeRGBA(const uint8_t* rgba, int w, int h,
                                int targetW, int targetH) {
    if (!rgba || w <= 0 || h <= 0 || targetW <= 0 || targetH <= 0)
        return {};
    if (w == targetW && h == targetH)
        return std::vector<uint8_t>(rgba, rgba + (size_t)w * h * 4);

    std::vector<uint8_t> out;
    try {
        out.resize((size_t)targetW * targetH * 4);
    } catch (...) {
        return {};
    }

    // ---- 缩小: box-filter 区域平均（与 image_decoder 降采样同算法） ----
    if (targetW < w || targetH < h) {
        double scaleX = (double)targetW / w;
        double scaleY = (double)targetH / h;
        // 极端缩小(单块>4像素宽)时整数累加可能溢出 int → 用 long long
        for (int dy = 0; dy < targetH; dy++) {
            int srcY0 = (int)((double)dy / scaleY);
            int srcY1 = (int)((double)(dy + 1) / scaleY);
            if (srcY1 > h) srcY1 = h;
            if (srcY0 >= h) srcY0 = h - 1;
            if (srcY0 < 0) srcY0 = 0;
            for (int dx = 0; dx < targetW; dx++) {
                int srcX0 = (int)((double)dx / scaleX);
                int srcX1 = (int)((double)(dx + 1) / scaleX);
                if (srcX1 > w) srcX1 = w;
                if (srcX0 >= w) srcX0 = w - 1;
                if (srcX0 < 0) srcX0 = 0;
                long long r = 0, g = 0, b = 0, a = 0;
                long long cnt = 0;
                for (int sy = srcY0; sy < srcY1; sy++) {
                    const uint8_t* row = rgba + (size_t)sy * w * 4;
                    for (int sx = srcX0; sx < srcX1; sx++) {
                        const uint8_t* p = row + (size_t)sx * 4;
                        r += p[0]; g += p[1]; b += p[2]; a += p[3];
                        cnt++;
                    }
                }
                if (cnt == 0) cnt = 1;
                uint8_t* q = out.data() + ((size_t)dy * targetW + dx) * 4;
                q[0] = (uint8_t)(r / cnt);
                q[1] = (uint8_t)(g / cnt);
                q[2] = (uint8_t)(b / cnt);
                q[3] = (uint8_t)(a / cnt);
            }
        }
        return out;
    }

    // ---- 放大(两维均≥原尺寸): 双线性（源-中心映射，预乘alpha） ----
    // 先把整个源预乘到临时缓冲，插值后对结果反预乘
    std::vector<uint8_t> prem;
    try {
        prem.assign(rgba, rgba + (size_t)w * h * 4);
    } catch (...) {
        return {};
    }
    for (size_t i = 0; i < (size_t)w * h; i++)
        premultiplyPixel(&prem[i * 4]);

    double ratioX = (double)w / targetW;
    double ratioY = (double)h / targetH;
    for (int dy = 0; dy < targetH; dy++) {
        // 源坐标 = (dst + 0.5) * ratio - 0.5（源-中心对齐）
        double fy = (dy + 0.5) * ratioY - 0.5;
        int y0 = (int)std::floor(fy);
        double ty = fy - y0;
        if (y0 < 0) { y0 = 0; ty = 0.0; }
        if (y0 > h - 1) { y0 = h - 1; ty = 0.0; }
        int y1 = std::min(y0 + 1, h - 1);
        for (int dx = 0; dx < targetW; dx++) {
            double fx = (dx + 0.5) * ratioX - 0.5;
            int x0 = (int)std::floor(fx);
            double tx = fx - x0;
            if (x0 < 0) { x0 = 0; tx = 0.0; }
            if (x0 > w - 1) { x0 = w - 1; tx = 0.0; }
            int x1 = std::min(x0 + 1, w - 1);

            const uint8_t* p00 = &prem[((size_t)y0 * w + x0) * 4];
            const uint8_t* p10 = &prem[((size_t)y0 * w + x1) * 4];
            const uint8_t* p01 = &prem[((size_t)y1 * w + x0) * 4];
            const uint8_t* p11 = &prem[((size_t)y1 * w + x1) * 4];

            uint8_t* q = out.data() + ((size_t)dy * targetW + dx) * 4;
            for (int c = 0; c < 4; c++) {
                double top = p00[c] * (1.0 - tx) + p10[c] * tx;
                double bot = p01[c] * (1.0 - tx) + p11[c] * tx;
                double v = top * (1.0 - ty) + bot * ty;
                q[c] = (uint8_t)std::clamp(v + 0.5, 0.0, 255.0);
            }
            unpremultiplyPixel(q);
        }
    }
    return out;
}

// ============================================================================
// rotateRGBAQuarters — 90°整数倍无损旋转（顺时针）
// ============================================================================
std::vector<uint8_t> rotateRGBAQuarters(const uint8_t* rgba, int w, int h,
                                        int quarterTurns) {
    if (!rgba || w <= 0 || h <= 0) return {};
    int q = ((quarterTurns % 4) + 4) % 4;
    if (q == 0)
        return std::vector<uint8_t>(rgba, rgba + (size_t)w * h * 4);

    // 90/270: 输出宽高互换
    int outW = (q == 2) ? w : h;
    int outH = (q == 2) ? h : w;

    std::vector<uint8_t> out;
    try {
        out.resize((size_t)outW * outH * 4);
    } catch (...) {
        return {};
    }

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const uint8_t* p = rgba + ((size_t)y * w + x) * 4;
            uint8_t* q1 = nullptr;
            switch (q) {
                case 1: // 顺时针90°: dst(row=x, col=h-1-y)
                    q1 = out.data() + ((size_t)x * outW + (h - 1 - y)) * 4;
                    break;
                case 2: // 180°: dst(row=h-1-y, col=w-1-x)
                    q1 = out.data() + ((size_t)(h - 1 - y) * outW + (w - 1 - x)) * 4;
                    break;
                case 3: // 逆时针90°: dst(row=w-1-x, col=y)
                    q1 = out.data() + ((size_t)(w - 1 - x) * outW + y) * 4;
                    break;
            }
            if (q1) {
                q1[0] = p[0]; q1[1] = p[1];
                q1[2] = p[2]; q1[3] = p[3];
            }
        }
    }
    return out;
}

// ============================================================================
// rotateRGBAAny — 任意角度旋转（顺时针，度数制）
// 画布扩大到恰好容纳旋转后的整个输入矩形；背景填充 bgColor(alpha=255)。
// 坐标映射: 输出像素中心 → 逆旋转回源坐标 → 预乘双线性采样。
// ============================================================================
std::vector<uint8_t> rotateRGBAAny(const uint8_t* rgba, int w, int h,
                                   double degrees, const uint8_t bgColor[3],
                                   int& outW, int& outH) {
    outW = outH = 0;
    if (!rgba || w <= 0 || h <= 0 || !bgColor) return {};

    // 规范到 [0,360)；90 整数倍走无损路径
    double deg = std::fmod(degrees, 360.0);
    if (deg < 0) deg += 360.0;
    if (deg == 0.0) {
        outW = w; outH = h;
        return std::vector<uint8_t>(rgba, rgba + (size_t)w * h * 4);
    }
    double quarterDeg = deg / 90.0;
    if (std::fabs(quarterDeg - std::round(quarterDeg)) < 1e-12) {
        int q = (int)std::lround(quarterDeg) % 4;
        auto out = rotateRGBAQuarters(rgba, w, h, q);
        outW = (q == 1 || q == 3) ? h : w;
        outH = (q == 1 || q == 3) ? w : h;
        return out;
    }

    // 画布尺寸: 旋转后包围盒（源-中心对齐）
    // 顺时针旋转 θ（图像坐标 y 向下）: (x,y) → (x·cosθ + y·sinθ, -x·sinθ + y·cosθ)
    // 包围盒 X 范围 = |cx·cosθ| + |cy·sinθ|；Y 范围 = |cx·sinθ| + |cy·cosθ|
    const double cx = w * 0.5, cy = h * 0.5;
    const double rad = deg * 3.14159265358979323846 / 180.0;
    const double cosA = std::cos(rad), sinA = std::sin(rad);
    double rangeX = std::fabs(cx * cosA) + std::fabs(cy * sinA);
    double rangeY = std::fabs(cx * sinA) + std::fabs(cy * cosA);
    int W = (int)std::ceil(rangeX * 2.0);
    int H = (int)std::ceil(rangeY * 2.0);
    if (W < 1) W = 1;
    if (H < 1) H = 1;
    outW = W; outH = H;

    std::vector<uint8_t> out;
    try {
        out.resize((size_t)W * H * 4);
    } catch (...) {
        outW = outH = 0;
        return {};
    }

    // 源预乘
    std::vector<uint8_t> prem;
    try {
        prem.assign(rgba, rgba + (size_t)w * h * 4);
    } catch (...) {
        outW = outH = 0;
        return {};
    }
    for (size_t i = 0; i < (size_t)w * h; i++)
        premultiplyPixel(&prem[i * 4]);

    const double outCx = W * 0.5, outCy = H * 0.5;
    // 输出→源: 先平移到输出中心，逆旋转(角度取负)，再回到源中心
    // 逆时针旋转 = 用 -θ 的顺时针矩阵
    const double cosI = cosA, sinI = -sinA;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            double dx = x + 0.5 - outCx;
            double dy = y + 0.5 - outCy;
            double fx = (dx * cosI + dy * sinI) + cx - 0.5;
            double fy = (-dx * sinI + dy * cosI) + cy - 0.5;

            uint8_t* q = out.data() + ((size_t)y * W + x) * 4;
            if (fx < -0.5 || fy < -0.5 || fx > w - 0.5 || fy > h - 0.5) {
                // 画布空白区: 背景色(不透明)
                q[0] = bgColor[0]; q[1] = bgColor[1];
                q[2] = bgColor[2]; q[3] = 255;
                continue;
            }
            // 采样边界钳制
            if (fx < 0) fx = 0;
            if (fy < 0) fy = 0;
            if (fx > w - 1) fx = w - 1;
            if (fy > h - 1) fy = h - 1;
            int x0 = (int)fx, y0 = (int)fy;
            int x1 = std::min(x0 + 1, w - 1);
            int y1 = std::min(y0 + 1, h - 1);
            double tx = fx - x0, ty = fy - y0;

            const uint8_t* p00 = &prem[((size_t)y0 * w + x0) * 4];
            const uint8_t* p10 = &prem[((size_t)y0 * w + x1) * 4];
            const uint8_t* p01 = &prem[((size_t)y1 * w + x0) * 4];
            const uint8_t* p11 = &prem[((size_t)y1 * w + x1) * 4];
            for (int c = 0; c < 4; c++) {
                double top = p00[c] * (1.0 - tx) + p10[c] * tx;
                double bot = p01[c] * (1.0 - tx) + p11[c] * tx;
                double v = top * (1.0 - ty) + bot * ty;
                q[c] = (uint8_t)std::clamp(v + 0.5, 0.0, 255.0);
            }
            unpremultiplyPixel(q);
        }
    }
    return out;
}
