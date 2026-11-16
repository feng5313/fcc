// ============================================================================
// fcc Photo Editor — Painting & Selection Tools API
// editor_paint.h
// ============================================================================
#pragma once
#include "editor.h"

namespace editor {

// 辅助
void getPixel(const Layer* l, int x, int y, uint8_t out[4]);
void setPixel(Layer* l, int x, int y, const uint8_t c[4]);
void applyToSelection(Layer* l, const Selection* sel,
                      std::function<void(int,int,uint8_t*)> fn);
void rgbToHSL(int r, int g, int b, float& h, float& s, float& l);
void hslToRGB(float h, float s, float l, int& r, int& g, int& b);

// 画笔形状强度 (CPU预览/光标用, 实际绘画走GPU paintDabs)
// shape: 0=Round,1=Calligraphy,2=Airbrush,3=Flat
float brushShapeStrengthCPU(float dx, float dy, float dist, float r, float innerR, float invSoft, int shape);

// 填充 (channelMask: 通道过滤位掩码, 见EditorContext::channelMask)
void floodFill(Layer* l, int sx, int sy, const uint8_t fill[4],
               float tol, bool contig, const Selection* sel = nullptr,
               int channelMask = 0xF);

// 渐变 (channelMask: 通道过滤位掩码)
void drawGradient(Layer* l, float x0, float y0, float x1, float y1,
                  const uint8_t c1[4], const uint8_t c2[4],
                  int type, const Selection* sel = nullptr,
                  int channelMask = 0xF);

// 文字 — 渲染到普通图层像素(用前景色着色) (channelMask: 通道过滤位掩码)
void renderTextToLayer(Layer* l, float x, float y, const std::string& text,
                       float fontSize, const std::string& fontFamily,
                       const uint8_t color[4],
                       const Selection* sel = nullptr,
                       int channelMask = 0xF);

// 选区
// 选区创建 (#2531: 全部为高质量alpha抗锯齿 — 精确解析覆盖光栅化/SDF解析AA;
// mask中间值0-255 = 像素覆盖率, 复制/剪切边缘经alpha通道平滑过渡)
void selectRect(Selection& s, int cw, int ch, float x0, float y0, float x1, float y1, float feather = 0);
void selectEllipse(Selection& s, int cw, int ch, float cx, float cy, float rx, float ry, float feather = 0);
void selectLasso(Selection& s, int cw, int ch, const std::vector<float>& pts, float feather = 0);
void selectMagicWand(Selection& s, Layer* l, int sx, int sy, float tol, bool contig, float feather = 0);
// 魔术棒在所有可见图层的合成像素上操作(推荐用于编辑器)
void selectMagicWandComposite(Selection& s, const std::vector<std::unique_ptr<Layer>>& layers,
                               int canvasW, int canvasH, int sx, int sy,
                               float tol, bool contig, float feather = 0);

// 魔术棒 → 贝塞尔曲线: 从选区mask追踪轮廓, 根据曲率自适应提取锚点
// 返回归一化坐标 [0,1]^2 的锚点列表 (多条闭合曲线), 每条曲线是 vector<pair<x,y>>
std::vector<std::vector<std::pair<float,float>>> magicWandToAnchors(const Selection& sel, int canvasW, int canvasH, float precision = 2.0f);
void featherSelection(Selection& s, float radius);
void invertSelection(Selection& s);

// 多边形填充(CPU光栅化, RPC编程绘画用): even-odd扫描线 + blendOver混合
// poly=画布像素坐标(≥3点自动闭合); 尊重selection灰度/通道过滤;
// outBBox[4]=实际写入像素包围盒(minX,minY,maxX,maxY); 返回写入像素数
// 调用方负责: l->texDirty=true + markChangeRect + markDirty + pushHistorySnapshot
size_t fillPolygonProg(Layer* l, const std::vector<std::pair<float,float>>& poly,
                       const uint8_t color[4], float opacity,
                       const Selection* sel, int channelMask, float outBBox[4]);

// 剪贴板
struct ClipboardData {
    std::vector<uint8_t> pixels;
    int w = 0, h = 0, offsetX = 0, offsetY = 0;
};
bool copySelection(EditorContext& ctx, ClipboardData& out);
bool cutSelection(EditorContext& ctx, ClipboardData& out);
void pasteSelection(EditorContext& ctx, const ClipboardData& clip);

// 画布空间有效裁剪 = 选区 ∩ 范围蒙版(选中线框/蒙版图层并集) (需求#2734-9/10)
// 空=无限制(全画布)
void buildCanvasClip(EditorContext& ctx, std::vector<uint8_t>& clip);
// 清除图层在画布裁剪范围内的像素(premult乘(1-强度), 变换感知); clip空=清空整层
// 调用方负责 markDirty/pushHistorySnapshot
void clearLayerPixelsInCanvasClip(Layer* l, const std::vector<uint8_t>& clip,
                                  int canvasW, int canvasH);

// 调光调色
void adjustBrightnessContrast(Layer* l, float b, float c, const Selection* sel = nullptr);
void adjustHSL(Layer* l, float h, float s, float li, const Selection* sel = nullptr);
void adjustLevels(Layer* l, int bp, int wp, float gamma, const Selection* sel = nullptr);
void adjustColorBalance(Layer* l, float temp, float tint, const Selection* sel = nullptr);
void adjustHDR(Layer* l, float exposure, float highlight, float shadow, const Selection* sel = nullptr);

// 滤镜
void gaussianBlur(Layer* l, float radius, const Selection* sel = nullptr);
void motionBlur(Layer* l, float radius, float angle, const Selection* sel = nullptr);
void sharpen(Layer* l, float amount, const Selection* sel = nullptr);
void emboss(Layer* l, const Selection* sel = nullptr);
void edgeDetect(Layer* l, const Selection* sel = nullptr);
void invertColors(Layer* l, const Selection* sel = nullptr);
void toGrayscale(Layer* l, const Selection* sel = nullptr);
void sepia(Layer* l, const Selection* sel = nullptr);
void addNoise(Layer* l, float amount, const Selection* sel = nullptr);
void vignette(Layer* l, float amount, float size, const Selection* sel = nullptr);
// 风格化滤镜 (与GPU adjust_ps.hlsl公式一致, amt: 0~1)
void filmEffect(Layer* l, float amount, const Selection* sel = nullptr);    // 胶片效果
void vintageEffect(Layer* l, float amount, const Selection* sel = nullptr); // 复古效果

// (#2735 需求4) 线框编辑同步变换像素内容: 被编辑曲线锚点(会话起始→当前)
// 驱动MLS相似变形 — 全锚点一致相似移动(线框移动/旋转/缩放)时精确复原全局
// 相似变换; 个别锚点拖动(拖控制点)时其余锚点钉住、拖点附近局部缩放。
// anchors为扁平(x,y,...)归一化坐标对; targets/snapPixels/snapMasks一一对应,
// 每次从快照整帧重算(旧区域羽化裁切+新区域羽化贴入), 无逐帧累积误差。
void warpCurveRegionPixels(EditorContext& ctx,
                           const std::vector<float>& oldAnchors,
                           const std::vector<float>& newAnchors, bool isRect,
                           std::vector<Layer*>& targets,
                           const std::vector<std::vector<uint8_t>>& snapPixels,
                           const std::vector<std::vector<uint8_t>>& snapMasks);

} // namespace editor
