#pragma once
// ============================================================================
// fcc Photo Editor — Painting Tools & Image Operations
// 画笔/橡皮擦/填充/渐变/文字/取色器 + 调光调色/滤镜
// ============================================================================

#include "editor_core.h"
#include <vector>
#include <string>

namespace editor {

// ============================================================================
// 笔触绘制（画笔/橡皮擦共用底层）
// ============================================================================

/// 在图层上绘制一个圆形笔触点
/// x, y: 画布坐标（浮点，用于子像素精度）
/// radius: 笔刷半径（像素）
/// color: RGBA（eraserMode=true时仅用alpha分量）
/// hardness: 0..1（边缘硬度）
/// opacity: 0..1
/// eraserMode: true=擦除（alpha减法），false=绘制
void paintDot(Layer* layer, float x, float y, float radius,
              const uint8_t color[4], float hardness, float opacity,
              bool eraserMode, const Selection* sel = nullptr);

/// 在两点之间插值绘制（笔触连续性）
void paintLine(Layer* layer, float x0, float y0, float x1, float y1,
               float radius, const uint8_t color[4], float hardness,
               float opacity, bool eraserMode, const Selection* sel = nullptr);

// ============================================================================
// 填充工具
// ============================================================================

/// 油漆桶填充（泛洪填充）
/// x, y: 起始点（画布坐标）
/// fillColor: RGBA
/// tolerance: 颜色容差 (0..255)
/// contiguous: true=只填充连通区域，false=填充所有相似像素
void floodFill(Layer* layer, int x, int y,
               const uint8_t fillColor[4], float tolerance,
               bool contiguous, const Selection* sel = nullptr);

// ============================================================================
// 渐变工具
// ============================================================================

/// 绘制渐变
/// x0,y0,x1,y1: 渐变起止点（画布坐标）
/// color1, color2: 渐变颜色
/// type: 0=Linear, 1=Radial, 2=Angle
void drawGradient(Layer* layer, float x0, float y0, float x1, float y1,
                  const uint8_t color1[4], const uint8_t color2[4],
                  int type, const Selection* sel = nullptr);

// ============================================================================
// 选区操作
// ============================================================================

/// 创建矩形选区
void selectRect(Selection& sel, int canvasW, int canvasH,
                int x0, int y0, int x1, int y1, float feather = 0.0f);

/// 创建椭圆选区
void selectEllipse(Selection& sel, int canvasW, int canvasH,
                   int cx, int cy, float rx, float ry, float feather = 0.0f);

/// 创建套索选区（多边形点列表）
void selectLasso(Selection& sel, int canvasW, int canvasH,
                 const std::vector<float>& points, float feather = 0.0f);

/// 魔术棒选区
void selectMagicWand(Selection& sel, Layer* layer,
                     int startX, int startY,
                     float tolerance, bool contiguous,
                     float feather = 0.0f);

/// 对选区应用羽化
void featherSelection(Selection& sel, float radius);

/// 反选
void invertSelection(Selection& sel);

/// 复制选区内容到剪贴板缓冲
struct ClipboardData {
    std::vector<uint8_t> pixels;
    int w = 0, h = 0;
    int offsetX = 0, offsetY = 0; // 原位置偏移
};
bool copySelection(EditorContext& ctx, ClipboardData& outClip);
bool cutSelection(EditorContext& ctx, ClipboardData& outClip);
void pasteSelection(EditorContext& ctx, const ClipboardData& clip);

// ============================================================================
// 调光调色 & 滤镜
// ============================================================================

/// 调整亮度对比度
/// brightness: -100..100
/// contrast: -100..100
void adjustBrightnessContrast(Layer* layer, float brightness, float contrast,
                               const Selection* sel = nullptr);

/// 调整色相饱和度
/// hue: -180..180
/// saturation: -100..100
/// lightness: -100..100
void adjustHSL(Layer* layer, float hue, float saturation, float lightness,
               const Selection* sel = nullptr);

/// 色阶调整
/// blackPoint: 0..254
/// whitePoint: 1..255
/// gamma: 0.01..9.99
void adjustLevels(Layer* layer, int blackPoint, int whitePoint, float gamma,
                  const Selection* sel = nullptr);

/// 高斯模糊
void gaussianBlur(Layer* layer, float radius, const Selection* sel = nullptr);

/// 运动模糊
void motionBlur(Layer* layer, float radius, float angle,
                const Selection* sel = nullptr);

/// 锐化
void sharpen(Layer* layer, float amount, const Selection* sel = nullptr);

/// 浮雕
void emboss(Layer* layer, const Selection* sel = nullptr);

/// 边缘检测
void edgeDetect(Layer* layer, const Selection* sel = nullptr);

/// 色调反转
void invertColors(Layer* layer, const Selection* sel = nullptr);

/// 转灰度
void toGrayscale(Layer* layer, const Selection* sel = nullptr);

/// 棕褐色调
void sepia(Layer* layer, const Selection* sel = nullptr);

/// 噪点添加
void addNoise(Layer* layer, float amount, const Selection* sel = nullptr);

/// 色温调整
void adjustColorBalance(Layer* layer, float temperature, float tint,
                        const Selection* sel = nullptr);

/// 暗角效果
void vignette(Layer* layer, float amount, float size,
              const Selection* sel = nullptr);

/// 文字渲染到图层（使用ImGui字体光栅化）
void renderTextToLayer(Layer* layer, float x, float y,
                       const std::string& text, float fontSize,
                       const uint8_t color[4],
                       const Selection* sel = nullptr);

// ============================================================================
// 辅助函数
// ============================================================================

/// RGB → HSL
void rgbToHSL(int r, int g, int b, float& h, float& s, float& l);

/// HSL → RGB
void hslToRGB(float h, float s, float l, int& r, int& g, int& b);

/// 获取像素颜色（带边界检查）
void getPixel(const Layer* layer, int x, int y, uint8_t out[4]);

/// 设置像素颜色（带边界检查）
void setPixel(Layer* layer, int x, int y, const uint8_t color[4]);

/// 对选区内的像素执行操作（通过回调）
void applyToSelection(Layer* layer, const Selection* sel,
                      std::function<void(int x, int y, uint8_t* rgba)> func);

/// 区域复制（用于选区操作）
struct Rect { int x, y, w, h; };

} // namespace editor
