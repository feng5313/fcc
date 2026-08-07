// ============================================================================
// fcc Photo Editor — Painting Tools & Image Operations Implementation
// ============================================================================
#include "editor_tools.h"
#include "editor_history.h"
#include "../log.h"

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <queue>
#include <functional>

namespace editor {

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
    // 无选区=处理全图层
    if (!sel || !sel->hasSelection()) {
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                uint8_t* p = layer->rowPtr(y) + x * 4;
                func(x, y, p);
            }
        }
        layer->texDirty = true;
        return;
    }
    // 有选区：只处理选区内像素
    int selW = std::min(sel->w, w);
    int selH = std::min(sel->h, h);
    for (int y = 0; y < selH; y++) {
        for (int x = 0; x < selW; x++) {
            float strength = sel->strengthAt(x, y);
            if (strength < 0.01f) continue;
            uint8_t* p = layer->rowPtr(y) + x * 4;
            // 备份原始值
            uint8_t orig[4] = {p[0], p[1], p[2], p[3]};
            func(x, y, p);
            // 按选区强度混合
            for (int c = 0; c < 4; c++) {
                p[c] = (uint8_t)std::clamp(orig[c] * (1.0f - strength) + p[c] * strength, 0.0f, 255.0f);
            }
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
void paintDot(Layer* layer, float x, float y, float radius,
              const uint8_t color[4], float hardness, float opacity,
              bool eraserMode, const Selection* sel) {
    if (!layer) return;
    float r2 = radius * radius;
    float softR2 = radius * radius;
    float hardR2 = radius * radius * hardness * hardness;
    int minX = (int)std::max(0.0f, x - radius);
    int maxX = (int)std::min((float)layer->w - 1, x + radius);
    int minY = (int)std::max(0.0f, y - radius);
    int maxY = (int)std::min((float)layer->h - 1, y + radius);

    for (int py = minY; py <= maxY; py++) {
        for (int px = minX; px <= maxX; px++) {
            float dx = px + 0.5f - x;
            float dy = py + 0.5f - y;
            float dist2 = dx * dx + dy * dy;
            if (dist2 > softR2) continue;

            // 计算笔刷强度（硬度决定过渡范围）
            float strength;
            if (dist2 <= hardR2) {
                strength = 1.0f;
            } else {
                float t = (std::sqrt(dist2) - radius * hardness) /
                          std::max(radius * (1.0f - hardness), 0.001f);
                strength = std::max(0.0f, 1.0f - t);
            }
            strength *= opacity;

            // 应用选区
            if (sel && sel->hasSelection()) {
                strength *= sel->strengthAt(px, py);
                if (strength < 0.01f) continue;
            }

            uint8_t* p = layer->rowPtr(py) + px * 4;
            if (eraserMode) {
                p[3] = (uint8_t)std::clamp(p[3] * (1.0f - strength), 0.0f, 255.0f);
            } else {
                float a = color[3] / 255.0f * strength;
                float invA = 1.0f - a;
                p[0] = (uint8_t)std::clamp(color[0] * a + p[0] * invA, 0.0f, 255.0f);
                p[1] = (uint8_t)std::clamp(color[1] * a + p[1] * invA, 0.0f, 255.0f);
                p[2] = (uint8_t)std::clamp(color[2] * a + p[2] * invA, 0.0f, 255.0f);
                p[3] = (uint8_t)std::clamp(255.0f * a + p[3] * invA, 0.0f, 255.0f);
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
    // 间距：半径 * spacingFactor (固定0.25保证连续)
    float spacing = std::max(radius * 0.25f, 1.0f);
    int steps = (int)(dist / spacing) + 1;
    for (int i = 0; i <= steps; i++) {
        float t = (i + (dist - steps * spacing > 0 ? 0 : 0)) / (float)steps;
        // 更精确的间距插值
        t = (float)i * spacing / dist;
        if (t > 1.0f) t = 1.0f;
        float px = x0 + dx * t;
        float py = y0 + dy * t;
        paintDot(layer, px, py, radius, color, hardness, opacity, eraserMode, sel);
    }
}

// ============================================================================
// 填充工具
// ============================================================================
void floodFill(Layer* layer, int sx, int sy,
               const uint8_t fillColor[4], float tolerance,
               bool contiguous, const Selection* sel) {
    if (!layer || sx < 0 || sx >= layer->w || sy < 0 || sy >= layer->h) return;

    uint8_t seed[4];
    getPixel(layer, sx, sy, seed);

    int w = layer->w, h = layer->h;
    std::vector<uint8_t> visited((size_t)w * h, 0);
    int tol2 = (int)(tolerance * tolerance * 4); // 颜色距离平方阈值

    auto colorMatch = [&](int x, int y) -> bool {
        uint8_t px[4];
        getPixel(layer, x, y, px);
        int dr = px[0] - seed[0], dg = px[1] - seed[1], db = px[2] - seed[2], da = px[3] - seed[3];
        int dist2 = dr*dr + dg*dg + db*db + da*da;
        return dist2 <= tol2;
    };

    auto setFill = [&](int x, int y) {
        uint8_t* p = layer->rowPtr(y) + x * 4;
        float selStrength = 1.0f;
        if (sel && sel->hasSelection()) {
            selStrength = sel->strengthAt(x, y);
            if (selStrength < 0.01f) return;
        }
        float a = fillColor[3] / 255.0f * selStrength;
        float invA = 1.0f - a;
        p[0] = (uint8_t)std::clamp(fillColor[0] * a + p[0] * invA, 0.0f, 255.0f);
        p[1] = (uint8_t)std::clamp(fillColor[1] * a + p[1] * invA, 0.0f, 255.0f);
        p[2] = (uint8_t)std::clamp(fillColor[2] * a + p[2] * invA, 0.0f, 255.0f);
        p[3] = (uint8_t)std::clamp(255.0f * a + p[3] * invA, 0.0f, 255.0f);
    };

    if (contiguous) {
        // BFS 泛洪填充
        std::queue<std::pair<int,int>> q;
        q.push({sx, sy});
        visited[(size_t)sy * w + sx] = 1;
        while (!q.empty()) {
            auto [x, y] = q.front();
            q.pop();
            setFill(x, y);
            int neighbors[4][2] = {{x+1,y},{x-1,y},{x,y+1},{x,y-1}};
            for (auto& n : neighbors) {
                int nx = n[0], ny = n[1];
                if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                if (visited[(size_t)ny * w + nx]) continue;
                if (colorMatch(nx, ny)) {
                    visited[(size_t)ny * w + nx] = 1;
                    q.push({nx, ny});
                }
            }
        }
    } else {
        // 非连续：填充所有匹配像素
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                if (colorMatch(x, y)) setFill(x, y);
            }
        }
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

    for (int y = 0; y < layer->h; y++) {
        for (int x = 0; x < layer->w; x++) {
            float t;
            if (type == 0) { // Linear
                t = ((x - x0) * nx + (y - y0) * ny) / len;
            } else if (type == 1) { // Radial
                t = std::sqrt((float)(x-x0)*(x-x0) + (float)(y-y0)*(y-y0)) / len;
            } else { // Angle
                float angle = std::atan2((float)(y-y0), (float)(x-x0));
                float baseAngle = std::atan2(dy, dx);
                t = fmod((angle - baseAngle) / (2.0f * 3.14159265f) + 1.0f, 1.0f);
            }
            t = std::clamp(t, 0.0f, 1.0f);

            uint8_t col[4];
            for (int c = 0; c < 4; c++)
                col[c] = (uint8_t)(color1[c] * (1-t) + color2[c] * t);

            float selStrength = 1.0f;
            if (sel && sel->hasSelection()) {
                selStrength = sel->strengthAt(x, y);
                if (selStrength < 0.01f) continue;
            }

            uint8_t* p = layer->rowPtr(y) + x * 4;
            float a = col[3] / 255.0f * selStrength;
            float invA = 1.0f - a;
            p[0] = (uint8_t)std::clamp(col[0] * a + p[0] * invA, 0.0f, 255.0f);
            p[1] = (uint8_t)std::clamp(col[1] * a + p[1] * invA, 0.0f, 255.0f);
            p[2] = (uint8_t)std::clamp(col[2] * a + p[2] * invA, 0.0f, 255.0f);
            p[3] = (uint8_t)std::clamp(255.0f * a + p[3] * invA, 0.0f, 255.0f);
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
        for (int x = minX; x <= maxX; x++)
            sel.mask[(size_t)y * canvasW + x] = 255;
    sel.isEmpty = false;
    if (feather > 0) featherSelection(sel, feather);
}

void selectEllipse(Selection& sel, int canvasW, int canvasH,
                   int cx, int cy, float rx, float ry, float feather) {
    if (sel.w != canvasW || sel.h != canvasH) sel.reset(canvasW, canvasH);
    sel.clear();
    int minX = std::max(0, (int)(cx - rx));
    int maxX = std::min(canvasW - 1, (int)(cx + rx));
    int minY = std::max(0, (int)(cy - ry));
    int maxY = std::min(canvasH - 1, (int)(cy + ry));
    for (int y = minY; y <= maxY; y++) {
        for (int x = minX; x <= maxX; x++) {
            float dx = (x - cx) / rx;
            float dy = (y - cy) / ry;
            if (dx*dx + dy*dy <= 1.0f)
                sel.mask[(size_t)y * canvasW + x] = 255;
        }
    }
    sel.isEmpty = false;
    if (feather > 0) featherSelection(sel, feather);
}

void selectLasso(Selection& sel, int canvasW, int canvasH,
                 const std::vector<float>& points, float feather) {
    if (sel.w != canvasW || sel.h != canvasH) sel.reset(canvasW, canvasH);
    sel.clear();
    if (points.size() < 6) return; // 至少3个点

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
        for (size_t k = 0; k + 1 < xints.size(); k += 2) {
            int x0 = std::max(0, (int)xints[k]);
            int x1 = std::min(canvasW - 1, (int)xints[k+1]);
            for (int x = x0; x <= x1; x++)
                sel.mask[(size_t)y * canvasW + x] = 255;
        }
    }
    sel.isEmpty = false;
    if (feather > 0) featherSelection(sel, feather);
}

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
    std::vector<uint8_t> visited((size_t)w * h, 0);

    auto colorMatch = [&](int x, int y) {
        uint8_t px[4];
        getPixel(layer, x, y, px);
        int dr=px[0]-seed[0], dg=px[1]-seed[1], db=px[2]-seed[2], da=px[3]-seed[3];
        return (dr*dr+dg*dg+db*db+da*da) <= tol2;
    };

    if (contiguous) {
        std::queue<std::pair<int,int>> q;
        q.push({startX, startY});
        visited[(size_t)startY * w + startX] = 1;
        while (!q.empty()) {
            auto [x, y] = q.front();
            q.pop();
            sel.mask[(size_t)y * w + x] = 255;
            int neighbors[4][2] = {{x+1,y},{x-1,y},{x,y+1},{x,y-1}};
            for (auto& n : neighbors) {
                int nx=n[0], ny=n[1];
                if (nx<0||nx>=w||ny<0||ny>=h) continue;
                if (visited[(size_t)ny*w+nx]) continue;
                if (colorMatch(nx,ny)) {
                    visited[(size_t)ny*w+nx] = 1;
                    q.push({nx,ny});
                }
            }
        }
    } else {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                if (colorMatch(x,y)) sel.mask[(size_t)y*w+x] = 255;
    }
    sel.isEmpty = false;
    if (feather > 0) featherSelection(sel, feather);
}

void featherSelection(Selection& sel, float radius) {
    if (radius <= 0 || sel.isEmpty) return;
    int w = sel.w, h = sel.h;
    // 简单box blur 羽化
    int r = (int)std::ceil(radius);
    std::vector<uint8_t> tmp(sel.mask.size());
    std::vector<uint8_t> src = sel.mask;
    // 水平模糊
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float sum = 0; int cnt = 0;
            for (int dx = -r; dx <= r; dx++) {
                int nx = std::clamp(x+dx, 0, w-1);
                sum += src[(size_t)y*w+nx]; cnt++;
            }
            tmp[(size_t)y*w+x] = (uint8_t)(sum / cnt);
        }
    }
    // 垂直模糊
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float sum = 0; int cnt = 0;
            for (int dy = -r; dy <= r; dy++) {
                int ny = std::clamp(y+dy, 0, h-1);
                sum += tmp[(size_t)ny*w+x]; cnt++;
            }
            sel.mask[(size_t)y*w+x] = (uint8_t)(sum / cnt);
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
        // 复制整个图层
        outClip.pixels = layer->pixels;
        outClip.w = layer->w;
        outClip.h = layer->h;
        outClip.offsetX = 0;
        outClip.offsetY = 0;
        return true;
    }
    // 找到选区边界框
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
            int cx = minX + x, cy = minY + y;
            float strength = ctx.selection.strengthAt(cx, cy);
            if (strength < 0.01f) continue;
            uint8_t* src = layer->rowPtr(cy) + cx * 4;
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
    // 清除选区内容
    if (ctx.selection.hasSelection()) {
        for (int y = 0; y < ctx.selection.h; y++) {
            for (int x = 0; x < ctx.selection.w; x++) {
                float strength = ctx.selection.strengthAt(x, y);
                if (strength < 0.01f) continue;
                uint8_t* p = layer->rowPtr(y) + x * 4;
                p[3] = (uint8_t)(p[3] * (1.0f - strength));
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
        h = fmod(h + hAdj + 1.0f, 1.0f);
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

void gaussianBlur(Layer* layer, float radius, const Selection* sel) {
    if (radius < 0.5f || !layer) return;
    int r = (int)std::ceil(radius);
    int w = layer->w, h = layer->h;
    std::vector<uint8_t> tmp(layer->pixels.size());
    std::vector<uint8_t>& src = layer->pixels;
    // 预计算高斯权重
    std::vector<float> weights(r * 2 + 1);
    float sigma = radius / 2.0f;
    float weightSum = 0;
    for (int i = -r; i <= r; i++) {
        weights[i + r] = std::exp(-(float)(i*i) / (2 * sigma * sigma));
        weightSum += weights[i + r];
    }
    for (auto& wv : weights) wv /= weightSum;

    // 水平模糊
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float acc[4] = {};
            for (int dx = -r; dx <= r; dx++) {
                int nx = std::clamp(x + dx, 0, w - 1);
                float wt = weights[dx + r];
                uint8_t* p = src.data() + ((size_t)y * w + nx) * 4;
                for (int c = 0; c < 4; c++) acc[c] += p[c] * wt;
            }
            uint8_t* out = tmp.data() + ((size_t)y * w + x) * 4;
            for (int c = 0; c < 4; c++) out[c] = (uint8_t)acc[c];
        }
    }
    // 垂直模糊
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float acc[4] = {};
            for (int dy = -r; dy <= r; dy++) {
                int ny = std::clamp(y + dy, 0, h - 1);
                float wt = weights[dy + r];
                uint8_t* p = tmp.data() + ((size_t)ny * w + x) * 4;
                for (int c = 0; c < 4; c++) acc[c] += p[c] * wt;
            }
            // 应用选区
            float strength = 1.0f;
            if (sel && sel->hasSelection())
                strength = sel->strengthAt(x, y);
            uint8_t* out = layer->pixels.data() + ((size_t)y * w + x) * 4;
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
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float acc[4] = {}; int cnt = 0;
            for (int t = -r; t <= r; t++) {
                int nx = (int)(x + dx * t), ny = (int)(y + dy * t);
                if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                uint8_t* p = src.data() + ((size_t)ny * w + nx) * 4;
                for (int c = 0; c < 4; c++) acc[c] += p[c];
                cnt++;
            }
            float strength = 1.0f;
            if (sel && sel->hasSelection())
                strength = sel->strengthAt(x, y);
            uint8_t* out = layer->pixels.data() + ((size_t)y * w + x) * 4;
            for (int c = 0; c < 4; c++) {
                float v = acc[c] / std::max(cnt, 1);
                out[c] = (uint8_t)std::clamp(v * strength + out[c] * (1-strength), 0.0f, 255.0f);
            }
        }
    }
    layer->texDirty = true;
}

void sharpen(Layer* layer, float amount, const Selection* sel) {
    if (!layer || amount <= 0) return;
    int w = layer->w, h = layer->h;
    std::vector<uint8_t> src = layer->pixels;
    float kernel[3][3] = {
        {0, -amount, 0},
        {-amount, 1+4*amount, -amount},
        {0, -amount, 0}
    };
    for (int y = 1; y < h-1; y++) {
        for (int x = 1; x < w-1; x++) {
            float acc[4] = {};
            for (int ky = -1; ky <= 1; ky++) {
                for (int kx = -1; kx <= 1; kx++) {
                    uint8_t* p = src.data() + ((size_t)(y+ky)*w+(x+kx))*4;
                    float wt = kernel[ky+1][kx+1];
                    for (int c = 0; c < 4; c++) acc[c] += p[c] * wt;
                }
            }
            float strength = 1.0f;
            if (sel && sel->hasSelection())
                strength = sel->strengthAt(x, y);
            uint8_t* out = layer->pixels.data() + ((size_t)y*w+x)*4;
            for (int c = 0; c < 4; c++)
                out[c] = (uint8_t)std::clamp(acc[c]*strength + out[c]*(1-strength), 0.0f, 255.0f);
        }
    }
    layer->texDirty = true;
}

void emboss(Layer* layer, const Selection* sel) {
    if (!layer) return;
    int w = layer->w, h = layer->h;
    std::vector<uint8_t> src = layer->pixels;
    float kernel[3][3] = {
        {-2, -1, 0},
        {-1, 1, 1},
        {0, 1, 2}
    };
    for (int y = 1; y < h-1; y++) {
        for (int x = 1; x < w-1; x++) {
            float acc[4] = {};
            for (int ky=-1; ky<=1; ky++) {
                for (int kx=-1; kx<=1; kx++) {
                    uint8_t* p = src.data()+((size_t)(y+ky)*w+(x+kx))*4;
                    float wt = kernel[ky+1][kx+1];
                    for (int c=0;c<4;c++) acc[c] += p[c]*wt;
                }
            }
            float strength = 1.0f;
            if (sel && sel->hasSelection())
                strength = sel->strengthAt(x, y);
            uint8_t* out = layer->pixels.data()+((size_t)y*w+x)*4;
            for (int c=0;c<3;c++)
                out[c] = (uint8_t)std::clamp(acc[c]*strength+out[c]*(1-strength),0.0f,255.0f);
        }
    }
    layer->texDirty = true;
}

void edgeDetect(Layer* layer, const Selection* sel) {
    if (!layer) return;
    int w = layer->w, h = layer->h;
    std::vector<uint8_t> src = layer->pixels;
    for (int y = 1; y < h-1; y++) {
        for (int x = 1; x < w-1; x++) {
            float gx = 0, gy = 0;
            for (int c = 0; c < 3; c++) {
                gx = 0; gy = 0;
                // Sobel
                gx += -src[((size_t)(y-1)*w+(x-1))*4+c] + src[((size_t)(y-1)*w+(x+1))*4+c];
                gx += -2*src[((size_t)y*w+(x-1))*4+c] + 2*src[((size_t)y*w+(x+1))*4+c];
                gx += -src[((size_t)(y+1)*w+(x-1))*4+c] + src[((size_t)(y+1)*w+(x+1))*4+c];
                gy += -src[((size_t)(y-1)*w+(x-1))*4+c] - 2*src[((size_t)(y-1)*w+x)*4+c] - src[((size_t)(y-1)*w+(x+1))*4+c];
                gy += src[((size_t)(y+1)*w+(x-1))*4+c] + 2*src[((size_t)(y+1)*w+x)*4+c] + src[((size_t)(y+1)*w+(x+1))*4+c];
            }
            float mag = std::sqrt(gx*gx + gy*gy) / 3.0f;
            float strength = 1.0f;
            if (sel && sel->hasSelection())
                strength = sel->strengthAt(x, y);
            uint8_t* out = layer->pixels.data()+((size_t)y*w+x)*4;
            for (int c=0;c<3;c++)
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
    applyToSelection(layer, sel, [amount](int x, int y, uint8_t* p) {
        int n = (rand() % 200 - 100) * amount;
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

void renderTextToLayer(Layer* layer, float x, float y,
                       const std::string& text, float fontSize,
                       const uint8_t color[4],
                       const Selection* sel) {
    if (!layer || text.empty()) return;
    
    ImFont* font = ImGui::GetFont();
    if (!font) return;
    
    // 获取字体纹理
    ImFontAtlas* atlas = font->OwnerAtlas;
    if (!atlas || !atlas->TexData || !atlas->TexData->Pixels) return;
    
    unsigned char* fontPixels = atlas->TexData->Pixels;
    int fontTexW = atlas->TexData->Width;
    int fontTexH = atlas->TexData->Height;
    
    ImU32 textCol = IM_COL32(color[0], color[1], color[2], color[3]);
    
    // 使用临时ImDrawList渲染文字
    ImDrawList dl(ImGui::GetDrawListSharedData());
    dl.PushTexture(atlas->TexRef);
    font->RenderText(&dl, fontSize, ImVec2(0, 0), textCol,
                     ImVec4(0,0,0,0), text.c_str(), text.c_str() + text.size());
    
    // 渲染drawList中的三角形到像素缓冲
    for (int cmdIdx = 0; cmdIdx < dl.CmdBuffer.Size; cmdIdx++) {
        ImDrawCmd& cmd = dl.CmdBuffer[cmdIdx];
        if (cmd.ElemCount == 0) continue;
        
        for (unsigned int ei = 0; ei < cmd.ElemCount; ei += 3) {
            if (cmd.IdxOffset + ei + 2 >= dl.IdxBuffer.Size) break;
            ImDrawIdx i0 = dl.IdxBuffer[cmd.IdxOffset + ei];
            ImDrawIdx i1 = dl.IdxBuffer[cmd.IdxOffset + ei + 1];
            ImDrawIdx i2 = dl.IdxBuffer[cmd.IdxOffset + ei + 2];
            
            const ImDrawVert& v0 = dl.VtxBuffer[cmd.VtxOffset + i0];
            const ImDrawVert& v1 = dl.VtxBuffer[cmd.VtxOffset + i1];
            const ImDrawVert& v2 = dl.VtxBuffer[cmd.VtxOffset + i2];
            
            float vx0 = v0.pos.x + x, vy0 = v0.pos.y + y;
            float vx1 = v1.pos.x + x, vy1 = v1.pos.y + y;
            float vx2 = v2.pos.x + x, vy2 = v2.pos.y + y;
            
            int minX = (int)std::floor(std::min({vx0, vx1, vx2}));
            int maxX = (int)std::ceil(std::max({vx0, vx1, vx2}));
            int minY = (int)std::floor(std::min({vy0, vy1, vy2}));
            int maxY = (int)std::ceil(std::max({vy0, vy1, vy2}));
            minX = std::max(0, minX); maxX = std::min(layer->w-1, maxX);
            minY = std::max(0, minY); maxY = std::min(layer->h-1, maxY);
            if (minX > maxX || minY > maxY) continue;
            
            for (int py = minY; py <= maxY; py++) {
                for (int px = minX; px <= maxX; px++) {
                    float denom = (vy1-vy2)*(vx0-vx2)+(vx2-vx1)*(vy0-vy2);
                    if (std::abs(denom) < 1e-6f) continue;
                    float a = ((vy1-vy2)*(px-vx2)+(vx2-vx1)*(py-vy2))/denom;
                    float b = ((vy2-vy0)*(px-vx2)+(vx0-vx2)*(py-vy2))/denom;
                    float c = 1.0f - a - b;
                    if (a < 0 || b < 0 || c < 0) continue;
                    
                    float u = a*v0.uv.x + b*v1.uv.x + c*v2.uv.x;
                    float v = a*v0.uv.y + b*v1.uv.y + c*v2.uv.y;
                    int tx = (int)(u * fontTexW);
                    int ty = (int)(v * fontTexH);
                    if (tx < 0 || tx >= fontTexW || ty < 0 || ty >= fontTexH) continue;
                    
                    uint32_t fp = ((uint32_t*)fontPixels)[ty * fontTexW + tx];
                    uint8_t fa = (fp >> 24) & 0xFF;
                    if (fa < 2) continue;
                    
                    float selStrength = 1.0f;
                    if (sel && sel->hasSelection()) {
                        selStrength = sel->strengthAt(px, py);
                        if (selStrength < 0.01f) continue;
                    }
                    
                    uint8_t* p = layer->rowPtr(py) + px * 4;
                    float alpha = (fa / 255.0f) * (color[3] / 255.0f) * selStrength;
                    float invA = 1.0f - alpha;
                    p[0] = (uint8_t)std::clamp(color[0]*alpha + p[0]*invA, 0.0f, 255.0f);
                    p[1] = (uint8_t)std::clamp(color[1]*alpha + p[1]*invA, 0.0f, 255.0f);
                    p[2] = (uint8_t)std::clamp(color[2]*alpha + p[2]*invA, 0.0f, 255.0f);
                    p[3] = (uint8_t)std::clamp(255.0f*alpha + p[3]*invA, 0.0f, 255.0f);
                }
            }
        }
    }
    layer->texDirty = true;
}

} // namespace editor
