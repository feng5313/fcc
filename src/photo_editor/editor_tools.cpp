// ============================================================================
// fcc Photo Editor — Painting Tools & Image Operations Implementation
//
// 架构原则:
// - 笔触/填充/选区: CPU操作pixel buffer (GPU做这些不现实, 需要CPU readback)
// - alpha混合: 统一公共函数, 消除重复
// - floodFill: scanline算法, 不用BFS queue
// - 高斯模糊: 可分离滤波器 O(w*h*r) 而非 O(w*h*r²)
// - 文字渲染: Win32 GDI DrawText → DIB section, 不做软件三角形光栅化
// ============================================================================
#include "editor_tools.h"
#include "editor_history.h"
#include "../log.h"

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <random>

#ifdef _WIN32
#include <windows.h>
#endif

namespace editor {

// ============================================================================
// 公共 alpha 混合函数 — 所有工具共用, 消除重复代码
// ============================================================================

// 预乘alpha混合: 将src混合到dst, src为直通RGBA
// 公式: out = (src * a + dst * dstA * (1-a)) / outA
// src[c], dst[c] 均为0..255像素值, a/dstA/outA 为0..1 alpha值
inline void blendOver(uint8_t* dst, const uint8_t* src, float strength) {
    float a = (src[3] / 255.0f) * strength;
    if (a <= 0.0f) return;
    float invA = 1.0f - a;
    float dstA = dst[3] / 255.0f;
    float outA = a + dstA * invA;
    if (outA < 1e-6f) { dst[0]=dst[1]=dst[2]=dst[3]=0; return; }
    float invOutA = 1.0f / outA;
    for (int c = 0; c < 3; c++)
        dst[c] = (uint8_t)std::clamp((src[c] * a + dst[c] * dstA * invA) * invOutA, 0.0f, 255.0f);
    dst[3] = (uint8_t)std::clamp(outA * 255.0f, 0.0f, 255.0f);
}

// 直接alpha混合 (不除以outA, 用于已知不透明背景)
inline void blendOverOpaque(uint8_t* dst, const uint8_t* src, float strength) {
    float a = (src[3] / 255.0f) * strength;
    if (a <= 0.0f) return;
    float invA = 1.0f - a;
    for (int c = 0; c < 3; c++)
        dst[c] = (uint8_t)std::clamp(src[c] * a + dst[c] * invA, 0.0f, 255.0f);
    dst[3] = 255;
}

// 混合模式计算: 返回混合后的颜色分量值 (0..1)
inline float blendChannel(float s, float d, int mode) {
    switch (mode) {
        case BlendMultiply:    return s * d;
        case BlendScreen:      return s + d - s * d;
        case BlendOverlay:     return d < 0.5f ? 2*s*d : 1 - 2*(1-s)*(1-d);
        case BlendDarken:      return std::min(s, d);
        case BlendLighten:     return std::max(s, d);
        case BlendColorDodge:  return d <= 0 ? 0 : (s >= 1 ? 1 : std::min(1.0f, d / (1-s)));
        case BlendColorBurn:   return s >= 1 ? 1 : (d <= 0 ? 0 : std::max(0.0f, 1 - (1-d)/s));
        case BlendSoftLight:   return s < 0.5f ? 2*s*d + d*(1-2*s)*d : 2*d*(1-s) + d*(2*s-1)*(1-d);
        case BlendHardLight:   return s < 0.5f ? 2*s*d : 1 - 2*(1-s)*(1-d);
        case BlendDifference:  return std::abs(s - d);
        case BlendExclusion:   return s + d - 2*s*d;
        default:               return s; // Normal
    }
}

// ============================================================================
// 辅助函数
// ============================================================================
void getPixel(const Layer* layer, int x, int y, uint8_t out[4]) {
    if (x < 0 || x >= layer->w || y < 0 || y >= layer->h) {
        out[0] = out[1] = out[2] = out[3] = 0;
        return;
    }
    const uint8_t* p = layer->rowPtr(y) + x * 4;
    out[0] = p[0]; out[1] = p[1]; out[2] = p[2]; out[3] = p[3];
}

void setPixel(Layer* layer, int x, int y, const uint8_t color[4]) {
    if (x < 0 || x >= layer->w || y < 0 || y >= layer->h) return;
    uint8_t* p = layer->rowPtr(y) + x * 4;
    p[0] = color[0]; p[1] = color[1]; p[2] = color[2]; p[3] = color[3];
}

void applyToSelection(Layer* layer, const Selection* sel,
                      std::function<void(int x, int y, uint8_t* rgba)> func) {
    int w = layer->w, h = layer->h;
    if (!sel || !sel->hasSelection()) {
        // 无选区: 处理全图层
        for (int y = 0; y < h; y++) {
            uint8_t* row = layer->rowPtr(y);
            for (int x = 0; x < w; x++) {
                func(x, y, row + x * 4);
            }
        }
        layer->texDirty = true;
        return;
    }
    // 有选区: 只处理选区内像素, 按强度混合
    int selW = std::min(sel->w, w);
    int selH = std::min(sel->h, h);
    for (int y = 0; y < selH; y++) {
        const uint8_t* selRow = sel->mask.data() + (size_t)y * sel->w;
        for (int x = 0; x < selW; x++) {
            float strength = selRow[x] / 255.0f;
            if (strength < 0.01f) continue;
            uint8_t* p = layer->rowPtr(y) + x * 4;
            uint8_t orig[4] = {p[0], p[1], p[2], p[3]};
            func(x, y, p);
            for (int c = 0; c < 4; c++)
                p[c] = (uint8_t)std::clamp(orig[c] * (1.0f - strength) + p[c] * strength, 0.0f, 255.0f);
        }
    }
    layer->texDirty = true;
}

void rgbToHSL(int r, int g, int b, float& h, float& s, float& l) {
    float rf = r / 255.0f, gf = g / 255.0f, bf = b / 255.0f;
    float maxVal = std::max({rf, gf, bf});
    float minVal = std::min({rf, gf, bf});
    l = (maxVal + minVal) * 0.5f;
    if (maxVal == minVal) {
        h = s = 0;
    } else {
        float d = maxVal - minVal;
        s = l > 0.5f ? d / (2.0f - maxVal - minVal) : d / (maxVal + minVal);
        if (maxVal == rf)
            h = (gf - bf) / d + (gf < bf ? 6.0f : 0.0f);
        else if (maxVal == gf)
            h = (bf - rf) / d + 2.0f;
        else
            h = (rf - gf) / d + 4.0f;
        h /= 6.0f;
    }
}

void hslToRGB(float h, float s, float l, int& r, int& g, int& b) {
    if (s == 0) {
        r = g = b = (int)(l * 255);
        return;
    }
    auto hue2rgb = [](float p, float q, float t) {
        if (t < 0) t += 1;
        if (t > 1) t -= 1;
        if (t < 1.0f/6) return p + (q - p) * 6 * t;
        if (t < 1.0f/2) return q;
        if (t < 2.0f/3) return p + (q - p) * (2.0f/3 - t) * 6;
        return p;
    };
    float q = l < 0.5f ? l * (1 + s) : l + s - l * s;
    float p = 2 * l - q;
    r = (int)std::clamp(hue2rgb(p, q, h + 1.0f/3) * 255, 0.0f, 255.0f);
    g = (int)std::clamp(hue2rgb(p, q, h) * 255, 0.0f, 255.0f);
    b = (int)std::clamp(hue2rgb(p, q, h - 1.0f/3) * 255, 0.0f, 255.0f);
}

// ============================================================================
// 笔触绘制
// ============================================================================
void paintDot(Layer* layer, float cx, float cy, float radius,
              const uint8_t color[4], float hardness, float opacity,
              bool eraserMode, const Selection* sel) {
    if (!layer || radius < 0.5f) return;
    float r = radius;
    float innerR = r * hardness;
    float softBand = r - innerR;
    if (softBand < 0.1f) softBand = 0.1f; // 防止hardness=1时除零

    int minX = (int)std::max(0.0f, cx - r);
    int maxX = (int)std::min((float)layer->w - 1, cx + r);
    int minY = (int)std::max(0.0f, cy - r);
    int maxY = (int)std::min((float)layer->h - 1, cy + r);

    bool hasSel = sel && sel->hasSelection();
    float invSoftBand = 1.0f / softBand;

    for (int py = minY; py <= maxY; py++) {
        uint8_t* row = layer->rowPtr(py);
        const uint8_t* selRow = (hasSel && py < sel->h) ? sel->mask.data() + (size_t)py * sel->w : nullptr;
        float dy = py + 0.5f - cy;
        float dy2 = dy * dy;
        for (int px = minX; px <= maxX; px++) {
            float dx = px + 0.5f - cx;
            float dist2 = dx * dx + dy2;
            if (dist2 > r * r) continue;

            float dist = std::sqrt(dist2);
            float strength;
            if (dist <= innerR)
                strength = 1.0f;
            else
                strength = std::max(0.0f, 1.0f - (dist - innerR) * invSoftBand);
            strength *= opacity;
            if (strength < 0.004f) continue;

            if (hasSel && selRow && px < sel->w) {
                strength *= selRow[px] / 255.0f;
                if (strength < 0.004f) continue;
            }

            uint8_t* p = row + px * 4;
            if (eraserMode) {
                p[3] = (uint8_t)std::clamp((float)p[3] * (1.0f - strength), 0.0f, 255.0f);
            } else {
                blendOver(p, color, strength);
            }
        }
    }
    layer->texDirty = true;
}

void paintLine(Layer* layer, float x0, float y0, float x1, float y1,
               float radius, const uint8_t color[4], float hardness,
               float opacity, bool eraserMode, const Selection* sel) {
    if (!layer) return;
    float dx = x1 - x0, dy = y1 - y0;
    float dist = std::sqrt(dx * dx + dy * dy);
    if (dist < 0.5f) {
        paintDot(layer, x0, y0, radius, color, hardness, opacity, eraserMode, sel);
        return;
    }
    // 间距采样: 笔刷半径的25%, 保证笔触连续性
    float spacing = std::max(radius * 0.25f, 1.0f);
    float invDist = 1.0f / dist;
    for (float t = 0; t <= dist; t += spacing) {
        float f = t * invDist;
        paintDot(layer, x0 + dx * f, y0 + dy * f, radius,
                 color, hardness, opacity, eraserMode, sel);
    }
}

// ============================================================================
// 填充工具 — scanline flood fill
// ============================================================================
void floodFill(Layer* layer, int sx, int sy,
               const uint8_t fillColor[4], float tolerance,
               bool contiguous, const Selection* sel) {
    if (!layer || sx < 0 || sx >= layer->w || sy < 0 || sy >= layer->h) return;

    uint8_t seed[4];
    getPixel(layer, sx, sy, seed);
    int w = layer->w, h = layer->h;
    int tol2 = (int)(tolerance * tolerance * 4);
    bool hasSel = sel && sel->hasSelection();

    auto colorMatch = [&](int x, int y) -> bool {
        uint8_t px[4];
        getPixel(layer, x, y, px);
        int dr = px[0]-seed[0], dg = px[1]-seed[1], db = px[2]-seed[2], da = px[3]-seed[3];
        return (dr*dr + dg*dg + db*db + da*da) <= tol2;
    };

    auto setPixel = [&](int x, int y) {
        float strength = 1.0f;
        if (hasSel) {
            strength = sel->strengthAt(x, y);
            if (strength < 0.01f) return;
        }
        uint8_t* p = layer->rowPtr(y) + x * 4;
        blendOver(p, fillColor, strength);
    };

    if (contiguous) {
        // Scanline flood fill — 比BFS快得多
        std::vector<uint8_t> visited((size_t)w * h, 0);
        std::vector<int> stack;  // y坐标栈
        stack.reserve(h);
        stack.push_back(sy);

        while (!stack.empty()) {
            int y = stack.back();
            stack.pop_back();

            // 向左扫描到边界
            int lx = sx, rx = sx;
            // 先检查当前行是否已全部访问
            bool anyUnvisited = false;
            for (int x = 0; x < w; x++) {
                if (!visited[(size_t)y * w + x] && colorMatch(x, y)) {
                    anyUnvisited = true;
                    break;
                }
            }
            if (!anyUnvisited) continue;

            while (lx > 0 && !visited[(size_t)y*w+lx-1] && colorMatch(lx-1, y)) lx--;
            while (rx < w-1 && !visited[(size_t)y*w+rx+1] && colorMatch(rx+1, y)) rx++;

            // 填充当前行
            for (int x = lx; x <= rx; x++) {
                visited[(size_t)y * w + x] = 1;
                setPixel(x, y);
            }

            // 检查上下行, 将需要填充的行入栈
            for (int dy = -1; dy <= 1; dy += 2) {
                int ny = y + dy;
                if (ny < 0 || ny >= h) continue;
                bool inSpan = false;
                for (int x = lx; x <= rx + 1; x++) {
                    bool match = (x <= rx && x < w && !visited[(size_t)ny*w+x] && colorMatch(x, ny));
                    if (match && !inSpan) {
                        // span起始
                    } else if (!match && inSpan) {
                        // span结束, 入栈
                        stack.push_back(ny);
                        inSpan = false;
                    }
                    inSpan = match;
                }
                if (inSpan) stack.push_back(ny);
            }
        }
    } else {
        // 非连续: 填充所有匹配像素
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                if (colorMatch(x, y)) setPixel(x, y);
    }
    layer->texDirty = true;
}

// ============================================================================
// 渐变工具
// ============================================================================
void drawGradient(Layer* layer, float x0, float y0, float x1, float y1,
                   const uint8_t color1[4], const uint8_t color2[4],
                   int type, const Selection* sel) {
    if (!layer) return;
    float dx = x1 - x0, dy = y1 - y0;
    float len = std::sqrt(dx*dx + dy*dy);
    if (len < 0.001f) return;
    float nx = dx / len, ny = dy / len;
    float invLen = 1.0f / len;
    float twoPi = 6.28318530718f;
    bool hasSel = sel && sel->hasSelection();

    for (int y = 0; y < layer->h; y++) {
        uint8_t* row = layer->rowPtr(y);
        const uint8_t* selRow = hasSel ? sel->mask.data() + (size_t)y * sel->w : nullptr;
        for (int x = 0; x < layer->w; x++) {
            float t;
            if (type == 0) { // Linear
                t = ((x - x0) * nx + (y - y0) * ny) * invLen;
            } else if (type == 1) { // Radial
                float ddx = x - x0, ddy = y - y0;
                t = std::sqrt(ddx*ddx + ddy*ddy) * invLen;
            } else { // Angle
                float angle = std::atan2((float)(y-y0), (float)(x-x0));
                float baseAngle = std::atan2(dy, dx);
                t = std::fmod((angle - baseAngle) / twoPi + 1.0f, 1.0f);
            }
            t = std::clamp(t, 0.0f, 1.0f);

            uint8_t col[4];
            for (int c = 0; c < 4; c++)
                col[c] = (uint8_t)(color1[c] * (1-t) + color2[c] * t);

            float strength = 1.0f;
            if (hasSel && selRow) {
                strength = selRow[x] / 255.0f;
                if (strength < 0.01f) continue;
            }
            blendOver(row + x * 4, col, strength);
        }
    }
    layer->texDirty = true;
}

// ============================================================================
// 选区操作
// ============================================================================
void selectRect(Selection& sel, int canvasW, int canvasH,
                int x0, int y0, int x1, int y1, float feather) {
    if (sel.w != canvasW || sel.h != canvasH) sel.reset(canvasW, canvasH);
    sel.clear();
    int minX = std::max(0, std::min(x0, x1));
    int maxX = std::min(canvasW - 1, std::max(x0, x1));
    int minY = std::max(0, std::min(y0, y1));
    int maxY = std::min(canvasH - 1, std::max(y0, y1));
    for (int y = minY; y <= maxY; y++)
        std::memset(sel.mask.data() + (size_t)y * canvasW + minX, 255, maxX - minX + 1);
    sel.isEmpty = false;
    if (feather > 0) featherSelection(sel, feather);
}

void selectEllipse(Selection& sel, int canvasW, int canvasH,
                   int cx, int cy, float rx, float ry, float feather) {
    if (sel.w != canvasW || sel.h != canvasH) sel.reset(canvasW, canvasH);
    sel.clear();
    if (rx < 0.5f || ry < 0.5f) return;
    float invRx2 = 1.0f / (rx * rx);
    float invRy2 = 1.0f / (ry * ry);
    int minX = std::max(0, (int)(cx - rx));
    int maxX = std::min(canvasW - 1, (int)(cx + rx));
    int minY = std::max(0, (int)(cy - ry));
    int maxY = std::min(canvasH - 1, (int)(cy + ry));
    for (int y = minY; y <= maxY; y++) {
        float dy = y - cy;
        float dy2dy2 = dy * dy * invRy2;
        uint8_t* row = sel.mask.data() + (size_t)y * canvasW;
        for (int x = minX; x <= maxX; x++) {
            float dx = x - cx;
            if (dx * dx * invRx2 + dy2dy2 <= 1.0f)
                row[x] = 255;
        }
    }
    sel.isEmpty = false;
    if (feather > 0) featherSelection(sel, feather);
}

void selectLasso(Selection& sel, int canvasW, int canvasH,
                 const std::vector<float>& points, float feather) {
    if (sel.w != canvasW || sel.h != canvasH) sel.reset(canvasW, canvasH);
    sel.clear();
    if (points.size() < 6) return;

    int n = (int)points.size() / 2;
    // 多边形扫描线填充
    for (int y = 0; y < canvasH; y++) {
        std::vector<float> xints;
        for (int i = 0; i < n; i++) {
            int j = (i + 1) % n;
            float yi = points[i*2+1], yj = points[j*2+1];
            if ((yi <= y && yj > y) || (yj <= y && yi > y)) {
                float t = (y - yi) / (yj - yi);
                xints.push_back(points[i*2] + t * (points[j*2] - points[i*2]));
            }
        }
        std::sort(xints.begin(), xints.end());
        uint8_t* row = sel.mask.data() + (size_t)y * canvasW;
        for (size_t k = 0; k + 1 < xints.size(); k += 2) {
            int x0 = std::max(0, (int)xints[k]);
            int x1 = std::min(canvasW - 1, (int)xints[k+1]);
            if (x0 <= x1)
                std::memset(row + x0, 255, x1 - x0 + 1);
        }
    }
    sel.isEmpty = false;
    if (feather > 0) featherSelection(sel, feather);
}

// scanline magic wand — 复用 floodFill 的连通性算法
void selectMagicWand(Selection& sel, Layer* layer,
                     int startX, int startY,
                     float tolerance, bool contiguous,
                     float feather) {
    if (!layer || startX < 0 || startX >= layer->w || startY < 0 || startY >= layer->h) return;
    if (sel.w != layer->w || sel.h != layer->h) sel.reset(layer->w, layer->h);
    sel.clear();

    uint8_t seed[4];
    getPixel(layer, startX, startY, seed);
    int tol2 = (int)(tolerance * tolerance * 4);
    int w = layer->w, h = layer->h;

    auto colorMatch = [&](int x, int y) {
        uint8_t px[4];
        getPixel(layer, x, y, px);
        int dr=px[0]-seed[0], dg=px[1]-seed[1], db=px[2]-seed[2], da=px[3]-seed[3];
        return (dr*dr+dg*dg+db*db+da*da) <= tol2;
    };

    if (contiguous) {
        // scanline flood fill to build mask
        std::vector<uint8_t> visited((size_t)w * h, 0);
        std::vector<int> stack;
        stack.reserve(h);
        stack.push_back(startY);

        while (!stack.empty()) {
            int y = stack.back();
            stack.pop_back();

            int lx = -1, rx = -1;
            // 找到y行中第一个匹配且未访问的点
            for (int x = 0; x < w; x++) {
                if (!visited[(size_t)y*w+x] && colorMatch(x, y)) {
                    lx = x;
                    break;
                }
            }
            if (lx < 0) continue;

            // 向左右扩展
            while (lx > 0 && !visited[(size_t)y*w+lx-1] && colorMatch(lx-1, y)) lx--;
            rx = lx;
            while (rx < w-1 && !visited[(size_t)y*w+rx+1] && colorMatch(rx+1, y)) rx++;

            for (int x = lx; x <= rx; x++) {
                visited[(size_t)y*w+x] = 1;
                sel.mask[(size_t)y*w+x] = 255;
            }

            for (int dy = -1; dy <= 1; dy += 2) {
                int ny = y + dy;
                if (ny < 0 || ny >= h) continue;
                for (int x = lx; x <= rx; x++) {
                    if (!visited[(size_t)ny*w+x] && colorMatch(x, ny)) {
                        stack.push_back(ny);
                        break;
                    }
                }
            }
        }
    } else {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                if (colorMatch(x, y)) sel.mask[(size_t)y*w+x] = 255;
    }
    sel.isEmpty = false;
    if (feather > 0) featherSelection(sel, feather);
}

// ============================================================================
// 高斯模糊 — 可分离滤波器 (separable filter)
// 先水平模糊, 再垂直模糊: O(w*h*r) 而非 O(w*h*r²)
// ============================================================================
void featherSelection(Selection& sel, float radius) {
    if (radius <= 0 || sel.isEmpty) return;
    int w = sel.w, h = sel.h;
    int r = (int)std::ceil(radius);
    if (r < 1) return;

    // 预计算高斯核
    float sigma = radius / 2.0f;
    if (sigma < 0.5f) sigma = 0.5f;
    float twoSigma2 = 2.0f * sigma * sigma;
    std::vector<float> kernel(r * 2 + 1);
    float weightSum = 0;
    for (int i = -r; i <= r; i++) {
        kernel[i + r] = std::exp(-(float)(i*i) / twoSigma2);
        weightSum += kernel[i + r];
    }
    float invWeightSum = 1.0f / weightSum;
    for (auto& wv : kernel) wv *= invWeightSum;

    // 水平 pass
    std::vector<float> tmp((size_t)w * h);
    for (int y = 0; y < h; y++) {
        const uint8_t* srcRow = sel.mask.data() + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            float acc = 0;
            for (int k = -r; k <= r; k++) {
                int nx = std::clamp(x + k, 0, w - 1);
                acc += srcRow[nx] * kernel[k + r];
            }
            tmp[(size_t)y * w + x] = acc;
        }
    }
    // 垂直 pass
    for (int y = 0; y < h; y++) {
        uint8_t* dstRow = sel.mask.data() + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            float acc = 0;
            for (int k = -r; k <= r; k++) {
                int ny = std::clamp(y + k, 0, h - 1);
                acc += tmp[(size_t)ny * w + x] * kernel[k + r];
            }
            dstRow[x] = (uint8_t)std::clamp(acc, 0.0f, 255.0f);
        }
    }
}

void invertSelection(Selection& sel) {
    if (sel.isEmpty) return;
    for (auto& v : sel.mask) v = 255 - v;
}

bool copySelection(EditorContext& ctx, ClipboardData& outClip) {
    Layer* layer = ctx.activeLayer();
    if (!layer) return false;
    if (!ctx.selection.hasSelection()) {
        outClip.pixels = layer->pixels;
        outClip.w = layer->w;
        outClip.h = layer->h;
        outClip.offsetX = 0;
        outClip.offsetY = 0;
        return true;
    }
    int minX = ctx.selection.w, minY = ctx.selection.h, maxX = 0, maxY = 0;
    bool found = false;
    for (int y = 0; y < ctx.selection.h; y++) {
        for (int x = 0; x < ctx.selection.w; x++) {
            if (ctx.selection.mask[(size_t)y*ctx.selection.w+x] > 0) {
                minX = std::min(minX, x); minY = std::min(minY, y);
                maxX = std::max(maxX, x); maxY = std::max(maxY, y);
                found = true;
            }
        }
    }
    if (!found) return false;
    int w = maxX - minX + 1, h = maxY - minY + 1;
    outClip.w = w; outClip.h = h;
    outClip.offsetX = minX; outClip.offsetY = minY;
    outClip.pixels.assign((size_t)w*h*4, 0);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float strength = ctx.selection.strengthAt(minX + x, minY + y);
            if (strength < 0.01f) continue;
            uint8_t* src = layer->rowPtr(minY + y) + (minX + x) * 4;
            uint8_t* dst = outClip.pixels.data() + ((size_t)y*w+x)*4;
            for (int c = 0; c < 4; c++)
                dst[c] = (uint8_t)(src[c] * strength);
        }
    }
    return true;
}

bool cutSelection(EditorContext& ctx, ClipboardData& outClip) {
    if (!copySelection(ctx, outClip)) return false;
    Layer* layer = ctx.activeLayer();
    if (!layer) return false;
    if (ctx.selection.hasSelection()) {
        for (int y = 0; y < ctx.selection.h; y++) {
            const uint8_t* selRow = ctx.selection.mask.data() + (size_t)y * ctx.selection.w;
            for (int x = 0; x < ctx.selection.w; x++) {
                float s = selRow[x] / 255.0f;
                if (s < 0.01f) continue;
                uint8_t* p = layer->rowPtr(y) + x * 4;
                p[3] = (uint8_t)(p[3] * (1.0f - s));
            }
        }
    } else {
        std::fill(layer->pixels.begin(), layer->pixels.end(), 0);
    }
    layer->texDirty = true;
    return true;
}

void pasteSelection(EditorContext& ctx, const ClipboardData& clip) {
    if (clip.w <= 0 || clip.h <= 0) return;
    auto* layer = ctx.addLayer("Pasted", clip.w, clip.h);
    std::memcpy(layer->pixels.data(), clip.pixels.data(), clip.pixels.size());
    layer->offsetX = clip.offsetX;
    layer->offsetY = clip.offsetY;
    layer->texDirty = true;
    ctx.currentTool = Tool::Move;
    pushHistorySnapshot();
}

// ============================================================================
// 调光调色 & 滤镜
// ============================================================================
void adjustBrightnessContrast(Layer* layer, float brightness, float contrast,
                               const Selection* sel) {
    float b = brightness * 2.55f;
    float c = (contrast + 100) / 100.0f;
    applyToSelection(layer, sel, [&](int, int, uint8_t* p) {
        for (int ch = 0; ch < 3; ch++) {
            float v = (p[ch] - 128) * c + 128 + b;
            p[ch] = (uint8_t)std::clamp(v, 0.0f, 255.0f);
        }
    });
}

void adjustHSL(Layer* layer, float hue, float saturation, float lightness,
               const Selection* sel) {
    float hAdj = hue / 360.0f;
    float sAdj = saturation / 100.0f;
    float lAdj = lightness / 100.0f;
    applyToSelection(layer, sel, [&](int, int, uint8_t* p) {
        float h, s, l;
        rgbToHSL(p[0], p[1], p[2], h, s, l);
        h = std::fmod(h + hAdj + 1.0f, 1.0f);
        s = std::clamp(s + sAdj, 0.0f, 1.0f);
        l = std::clamp(l + lAdj, 0.0f, 1.0f);
        int r, g, bb;
        hslToRGB(h, s, l, r, g, bb);
        p[0]=r; p[1]=g; p[2]=bb;
    });
}

void adjustLevels(Layer* layer, int blackPoint, int whitePoint, float gamma,
                  const Selection* sel) {
    float bp = blackPoint, wp = whitePoint;
    float range = wp - bp;
    if (range < 1.0f) range = 1.0f;
    float invGamma = 1.0f / std::max(gamma, 0.01f);
    applyToSelection(layer, sel, [&](int, int, uint8_t* p) {
        for (int ch = 0; ch < 3; ch++) {
            float v = (p[ch] - bp) / range;
            v = std::clamp(v, 0.0f, 1.0f);
            v = std::pow(v, invGamma);
            p[ch] = (uint8_t)std::clamp(v * 255.0f, 0.0f, 255.0f);
        }
    });
}

// 可分离高斯模糊 — 对RGBA四通道同时处理
void gaussianBlur(Layer* layer, float radius, const Selection* sel) {
    if (radius < 0.5f || !layer) return;
    int r = (int)std::ceil(radius);
    int w = layer->w, h = layer->h;

    float sigma = radius / 2.0f;
    if (sigma < 0.5f) sigma = 0.5f;
    float twoSigma2 = 2.0f * sigma * sigma;
    std::vector<float> kernel(r * 2 + 1);
    float weightSum = 0;
    for (int i = -r; i <= r; i++) {
        kernel[i + r] = std::exp(-(float)(i*i) / twoSigma2);
        weightSum += kernel[i + r];
    }
    float invWeightSum = 1.0f / weightSum;
    for (auto& wv : kernel) wv *= invWeightSum;

    // 水平 pass
    std::vector<float> tmp((size_t)w * h * 4);
    for (int y = 0; y < h; y++) {
        const uint8_t* srcRow = layer->pixels.data() + (size_t)y * w * 4;
        float* dstRow = tmp.data() + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            float acc[4] = {};
            for (int k = -r; k <= r; k++) {
                int nx = std::clamp(x + k, 0, w - 1);
                float wt = kernel[k + r];
                const uint8_t* p = srcRow + nx * 4;
                for (int c = 0; c < 4; c++) acc[c] += p[c] * wt;
            }
            float* out = dstRow + x * 4;
            for (int c = 0; c < 4; c++) out[c] = acc[c];
        }
    }
    // 垂直 pass + 选区混合
    bool hasSel = sel && sel->hasSelection();
    for (int y = 0; y < h; y++) {
        uint8_t* dstRow = layer->pixels.data() + (size_t)y * w * 4;
        const uint8_t* selRow = hasSel ? sel->mask.data() + (size_t)y * sel->w : nullptr;
        for (int x = 0; x < w; x++) {
            float acc[4] = {};
            for (int k = -r; k <= r; k++) {
                int ny = std::clamp(y + k, 0, h - 1);
                float wt = kernel[k + r];
                const float* p = tmp.data() + ((size_t)ny * w + x) * 4;
                for (int c = 0; c < 4; c++) acc[c] += p[c] * wt;
            }
            float strength = 1.0f;
            if (hasSel && selRow) strength = selRow[x] / 255.0f;
            uint8_t* out = dstRow + x * 4;
            for (int c = 0; c < 4; c++)
                out[c] = (uint8_t)std::clamp(acc[c] * strength + out[c] * (1-strength), 0.0f, 255.0f);
        }
    }
    layer->texDirty = true;
}

void motionBlur(Layer* layer, float radius, float angle,
                const Selection* sel) {
    if (radius < 0.5f || !layer) return;
    float rad = angle * 3.14159265f / 180.0f;
    float dx = std::cos(rad), dy = std::sin(rad);
    int r = (int)std::ceil(radius);
    int w = layer->w, h = layer->h;
    std::vector<uint8_t> src = layer->pixels;
    bool hasSel = sel && sel->hasSelection();

    for (int y = 0; y < h; y++) {
        const uint8_t* selRow = hasSel ? sel->mask.data() + (size_t)y * sel->w : nullptr;
        for (int x = 0; x < w; x++) {
            float acc[4] = {}; int cnt = 0;
            for (int t = -r; t <= r; t++) {
                int nx = (int)(x + dx * t), ny = (int)(y + dy * t);
                if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                const uint8_t* p = src.data() + ((size_t)ny * w + nx) * 4;
                for (int c = 0; c < 4; c++) acc[c] += p[c];
                cnt++;
            }
            float strength = 1.0f;
            if (hasSel && selRow) strength = selRow[x] / 255.0f;
            uint8_t* out = layer->pixels.data() + ((size_t)y * w + x) * 4;
            for (int c = 0; c < 4; c++) {
                float v = acc[c] / std::max(cnt, 1);
                out[c] = (uint8_t)std::clamp(v * strength + out[c] * (1-strength), 0.0f, 255.0f);
            }
        }
    }
    layer->texDirty = true;
}

// 3x3卷积 — 公共函数, sharpen/emboss/edgeDetect共用
static void convolve3x3(Layer* layer, const float kernel[9],
                        const Selection* sel, bool bias128 = false) {
    if (!layer) return;
    int w = layer->w, h = layer->h;
    std::vector<uint8_t> src = layer->pixels;
    bool hasSel = sel && sel->hasSelection();

    for (int y = 1; y < h-1; y++) {
        const uint8_t* selRow = hasSel ? sel->mask.data() + (size_t)y * sel->w : nullptr;
        for (int x = 1; x < w-1; x++) {
            float acc[4] = {};
            const float* k = kernel;
            for (int ky = -1; ky <= 1; ky++) {
                for (int kx = -1; kx <= 1; kx++) {
                    const uint8_t* p = src.data() + ((size_t)(y+ky)*w+(x+kx))*4;
                    float wt = *k++;
                    for (int c = 0; c < 4; c++) acc[c] += p[c] * wt;
                }
            }
            float strength = 1.0f;
            if (hasSel && selRow) strength = selRow[x] / 255.0f;
            uint8_t* out = layer->pixels.data() + ((size_t)y*w+x)*4;
            for (int c = 0; c < 3; c++) {
                float v = bias128 ? acc[c] + 128 : acc[c];
                out[c] = (uint8_t)std::clamp(v*strength + out[c]*(1-strength), 0.0f, 255.0f);
            }
        }
    }
    layer->texDirty = true;
}

void sharpen(Layer* layer, float amount, const Selection* sel) {
    if (!layer || amount <= 0) return;
    float k[9] = {
        0, -amount, 0,
        -amount, 1+4*amount, -amount,
        0, -amount, 0
    };
    convolve3x3(layer, k, sel);
}

void emboss(Layer* layer, const Selection* sel) {
    if (!layer) return;
    float k[9] = {
        -2, -1, 0,
        -1,  1, 1,
         0,  1, 2
    };
    convolve3x3(layer, k, sel, true); // bias128 for emboss
}

void edgeDetect(Layer* layer, const Selection* sel) {
    if (!layer) return;
    int w = layer->w, h = layer->h;
    std::vector<uint8_t> src = layer->pixels;
    bool hasSel = sel && sel->hasSelection();

    for (int y = 1; y < h-1; y++) {
        const uint8_t* selRow = hasSel ? sel->mask.data() + (size_t)y * sel->w : nullptr;
        for (int x = 1; x < w-1; x++) {
            // Sobel edge detection
            float gx = 0, gy = 0;
            for (int c = 0; c < 3; c++) {
                int sx = 0, sy = 0;
                sx += -src[((size_t)(y-1)*w+(x-1))*4+c] + src[((size_t)(y-1)*w+(x+1))*4+c];
                sx += -2*src[((size_t)y*w+(x-1))*4+c] + 2*src[((size_t)y*w+(x+1))*4+c];
                sx += -src[((size_t)(y+1)*w+(x-1))*4+c] + src[((size_t)(y+1)*w+(x+1))*4+c];
                sy += -src[((size_t)(y-1)*w+(x-1))*4+c] - 2*src[((size_t)(y-1)*w+x)*4+c] - src[((size_t)(y-1)*w+(x+1))*4+c];
                sy += src[((size_t)(y+1)*w+(x-1))*4+c] + 2*src[((size_t)(y+1)*w+x)*4+c] + src[((size_t)(y+1)*w+(x+1))*4+c];
                gx += std::abs(sx);
                gy += std::abs(sy);
            }
            float mag = std::sqrt(gx*gx + gy*gy) / 3.0f;
            float strength = 1.0f;
            if (hasSel && selRow) strength = selRow[x] / 255.0f;
            uint8_t* out = layer->pixels.data() + ((size_t)y*w+x)*4;
            for (int c = 0; c < 3; c++)
                out[c] = (uint8_t)std::clamp(mag*strength + out[c]*(1-strength), 0.0f, 255.0f);
        }
    }
    layer->texDirty = true;
}

void invertColors(Layer* layer, const Selection* sel) {
    applyToSelection(layer, sel, [](int, int, uint8_t* p) {
        p[0] = 255-p[0]; p[1] = 255-p[1]; p[2] = 255-p[2];
    });
}

void toGrayscale(Layer* layer, const Selection* sel) {
    applyToSelection(layer, sel, [](int, int, uint8_t* p) {
        uint8_t g = (uint8_t)(0.299f*p[0] + 0.587f*p[1] + 0.114f*p[2]);
        p[0] = p[1] = p[2] = g;
    });
}

void sepia(Layer* layer, const Selection* sel) {
    applyToSelection(layer, sel, [](int, int, uint8_t* p) {
        float r=p[0], g=p[1], b=p[2];
        p[0] = (uint8_t)std::clamp(0.393f*r + 0.769f*g + 0.189f*b, 0.0f, 255.0f);
        p[1] = (uint8_t)std::clamp(0.349f*r + 0.686f*g + 0.168f*b, 0.0f, 255.0f);
        p[2] = (uint8_t)std::clamp(0.272f*r + 0.534f*g + 0.131f*b, 0.0f, 255.0f);
    });
}

void addNoise(Layer* layer, float amount, const Selection* sel) {
    // 使用thread_local随机引擎, 比rand()质量更好
    thread_local std::mt19937 rng(42);
    std::uniform_int_distribution<int> dist(-100, 100);
    int amt = (int)(amount * 200);
    applyToSelection(layer, sel, [&](int, int, uint8_t* p) {
        int n = dist(rng) * amount;
        for (int c = 0; c < 3; c++)
            p[c] = (uint8_t)std::clamp((int)p[c] + n, 0, 255);
    });
}

void adjustColorBalance(Layer* layer, float temperature, float tint,
                        const Selection* sel) {
    applyToSelection(layer, sel, [temperature, tint](int, int, uint8_t* p) {
        p[0] = (uint8_t)std::clamp(p[0] + temperature, 0.0f, 255.0f);
        p[2] = (uint8_t)std::clamp(p[2] - temperature, 0.0f, 255.0f);
        p[1] = (uint8_t)std::clamp(p[1] + tint, 0.0f, 255.0f);
    });
}

void vignette(Layer* layer, float amount, float size,
              const Selection* sel) {
    if (!layer) return;
    int w = layer->w, h = layer->h;
    float cx = w * 0.5f, cy = h * 0.5f;
    float maxDist = std::sqrt(cx*cx + cy*cy);
    applyToSelection(layer, sel, [&](int x, int y, uint8_t* p) {
        float dx = x - cx, dy = y - cy;
        float dist = std::sqrt(dx*dx + dy*dy) / maxDist;
        float v = std::clamp(1.0f - dist * amount / (size * 10.0f + 0.01f), 0.0f, 1.0f);
        for (int c = 0; c < 3; c++)
            p[c] = (uint8_t)(p[c] * v);
    });
}

// ============================================================================
// 文字渲染 — 使用 Win32 GDI DrawText 到 DIB section, 高质量抗锯齿
// 替代原来的软件三角形光栅化
// ============================================================================
void renderTextToLayer(Layer* layer, float x, float y,
                       const std::string& text, float fontSize,
                       const uint8_t color[4],
                       const Selection* sel) {
    if (!layer || text.empty()) return;
#ifdef _WIN32
    // 1. 创建内存DC + DIB section
    HDC hdc = GetDC(nullptr);
    HDC memDC = CreateCompatibleDC(hdc);
    ReleaseDC(nullptr, hdc);
    if (!memDC) return;

    // 计算文字尺寸
    HFONT hFont = CreateFontA(
        -(int)fontSize,       // 高度 (负值=字符高度)
        0,                    // 宽度(自动)
        0, 0,                 // 倾斜角
        FW_NORMAL,            // 粗细
        FALSE, FALSE, FALSE,  // 斜体/下划线/删除线
        DEFAULT_CHARSET,      // 字符集
        OUT_OUTLINE_PRECIS,   // 输出精度
        CLIP_DEFAULT_PRECIS,  // 裁剪精度
        CLEARTYPE_QUALITY,    // 清晰度
        VARIABLE_PITCH,       // 字距
        "Segoe UI"            // 字体名
    );
    if (!hFont) { DeleteDC(memDC); return; }

    HGDIOBJ oldFont = SelectObject(memDC, hFont);

    // 测量文字
    RECT rcMeasure = {0, 0, 0, 0};
    DrawTextA(memDC, text.c_str(), -1, &rcMeasure, DT_CALCRECT | DT_NOPREFIX);
    int textW = rcMeasure.right;
    int textH = rcMeasure.bottom;
    if (textW <= 0 || textH <= 0) {
        SelectObject(memDC, oldFont);
        DeleteObject(hFont);
        DeleteDC(memDC);
        return;
    }

    // 创建DIB section (32位BGRA)
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = textW;
    bmi.bmiHeader.biHeight = -textH; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    uint8_t* dibPixels = nullptr;
    HBITMAP hBitmap = CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, (void**)&dibPixels, nullptr, 0);
    if (!hBitmap || !dibPixels) {
        SelectObject(memDC, oldFont);
        DeleteObject(hFont);
        DeleteDC(memDC);
        return;
    }

    HGDIOBJ oldBmp = SelectObject(memDC, hBitmap);

    // 清零 + 设置文字颜色
    std::memset(dibPixels, 0, (size_t)textW * textH * 4);
    SetTextColor(memDC, RGB(color[0], color[1], color[2]));
    SetBkMode(memDC, TRANSPARENT);

    // 绘制文字
    RECT rcDraw = {0, 0, textW, textH};
    DrawTextA(memDC, text.c_str(), -1, &rcDraw, DT_NOPREFIX);

    // 2. 将DIB alpha通道复制到图层
    // DIB是BGRA格式, alpha=0(透明), 但GDI DrawText不写alpha
    // 我们用RGB值作为alpha: 有颜色=不透明, 无颜色=透明
    int dstX = (int)x;
    int dstY = (int)y;
    bool hasSel = sel && sel->hasSelection();

    for (int py = 0; py < textH; py++) {
        int ly = dstY + py;
        if (ly < 0 || ly >= layer->h) continue;
        uint8_t* layerRow = layer->rowPtr(ly);
        const uint8_t* selRow = hasSel && ly < sel->h ? sel->mask.data() + (size_t)ly * sel->w : nullptr;
        for (int px = 0; px < textW; px++) {
            int lx = dstX + px;
            if (lx < 0 || lx >= layer->w) continue;
            const uint8_t* src = dibPixels + ((size_t)py * textW + px) * 4;
            // DIB BGRA: src[0]=B, src[1]=G, src[2]=R, src[3]=A(unused)
            int lum = (src[2] * 299 + src[1] * 587 + src[0] * 114) / 1000;
            if (lum < 2) continue; // 完全透明
            float alpha = (lum / 255.0f) * (color[3] / 255.0f);
            if (hasSel && selRow && lx < sel->w) alpha *= selRow[lx] / 255.0f;
            if (alpha < 0.004f) continue;

            uint8_t textCol[4] = {color[0], color[1], color[2], color[3]};
            blendOver(layerRow + lx * 4, textCol, alpha);
        }
    }

    // 3. 清理
    SelectObject(memDC, oldBmp);
    SelectObject(memDC, oldFont);
    DeleteObject(hBitmap);
    DeleteObject(hFont);
    DeleteDC(memDC);
#else
    // 非Windows: 回退到简单绘制 (绘制矩形占位)
    int tw = (int)(text.size() * fontSize * 0.6);
    int th = (int)fontSize;
    int ix = (int)x, iy = (int)y;
    for (int py = 0; py < th && iy + py < layer->h; py++) {
        for (int px = 0; px < tw && ix + px < layer->w; px++) {
            if (iy+py < 0 || ix+px < 0) continue;
            blendOver(layer->rowPtr(iy+py) + (ix+px)*4, color, 1.0f);
        }
    }
#endif
    layer->texDirty = true;
}

} // namespace editor
