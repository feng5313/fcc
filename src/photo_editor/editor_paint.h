// ============================================================================
// fcc Photo Editor — Painting & Selection Tools API
// editor_paint.h
// ============================================================================
#pragma once
#include "editor.h"
#include "../imgui.h"   // (#2778) ImVec2 — 统一锚点光栅化接口参数类型

namespace editor {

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

// (#2849风主令) 线框锚点集→覆盖蒙版RT — 纯GPU光栅化(编辑/看图共用唯一实现,
// 禁止CPU逐像素重复实现): 每条闭合曲线CR采样(8段/弧, isRect直角化, 几何准备)
// →polygonCoveragePass解析覆盖(R8)→按需GPU羽化(blur_ps与CPU featherSelection
// 同σ数学, 大半径σ合成多趟)→面积降序组合(正相maskCombinePass MAX并集/
// 反相挖孔 dst*=(1-cov))。
// 返回画布空间R8蒙版RT(调用方destroyTexture); 三态:
//   RT有效 + *outAnyCurve=有闭合有效曲线参与(false=锚点全无效, RT已清零=空mask,
//   与旧CPU版infos.empty()口径互补 — 看图侧false时回退持久化位图);
//   RT=INVALID + *outAnyCurve=true = GPU未就绪(已kick后台编译, 调用方下帧重试);
//   RT=INVALID + *outAnyCurve=false = 无GPU后端/画布无效。
render::TexHandle rasterizeCurveAnchorsToRT(const std::vector<std::vector<ImVec2>>& anchors,
                                            const std::vector<char>& isRect,
                                            const std::vector<char>& isInverted,
                                            int canvasW, int canvasH, float feather,
                                            bool* outAnyCurve,
                                            const std::vector<char>* isOpen = nullptr);
// (#2921) 矢量渲像素→隐式像素蒙版RT: srcRgba(画布尺寸RGBA, straight alpha,
// renderVectorCurvesToRT产物)的alpha通道=覆盖强度, 提取进画布空间R8蒙版RT
// (清零底+maskCombinePass mode1并集=alpha拷贝), 可选GPU羽化(与rasterize路径同σ数学)。
// 反相/挖孔/非闭合边线等矢量语义已含于渲染输出, 调用方无需二次处理。
// 返回RT调用方destroyTexture; INVALID=GPU未就绪(已kick后台编译)或后端缺失。
render::TexHandle vectorAlphaMaskRT(render::TexHandle srcRgba, int w, int h, float feather);
// (#2849) 曲线蒙版异步落地(选区/范围限制在GPU纹理完成, CPU副本按需异步取用,
// 禁止同步回读): 层eraseMask副本=GPU R8 RT经beginAsyncReadback, token=maskRev
// 代数(重建换代即丢弃), 层销毁悬垂丢弃; 每帧editorPollCurveMaskReadbacks推进,
// modal前置(undo/保存)editorFlushCurveMaskReadbacks冲刷(≤1次GPU拷贝时长)。
void curveMaskQueueReadback(Layer* l);
// 选区副本: selRT=GPU选区RT(清零底+maskCombinePass并集拷贝, 槽内保活至读毕),
// 选区代数内部自增(fromCurves被像素选区替换/换代重建时丢弃)
void curveSelectionQueueReadback(render::TexHandle selRT, int w, int h);
bool curveMaskReadbacksBusy();
void editorPollCurveMaskReadbacks();
void editorFlushCurveMaskReadbacks();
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

// (#2740) 范围蒙版GPU管线(Wave3): 线框/蒙版图层并集+选区交集全GPU化,
// 禁止CPU逐像素union/min。
// 范围蒙版并集RT: 选中mask/curve图层的eraseMask(RGBA蒙版纹理A=强度)
// 经maskUnionPass(MAX)累积进单通道R8画布空间RT(255=生效)。变换感知完整
// 仿射(c2l, 与显示路径buildLayerCanvasMVP同口径 — 语义修正: 变换后图层的
// 作用范围=可见范围; 旧CPU版仅offset平铺, 图层带scale/rotation时与显示
// 不一致属原实现缺陷)。curve层inverted取反。返回INVALID_TEX=无范围;
// 调用方负责destroyTexture。
render::TexHandle buildRangeMaskRT(EditorContext& ctx, bool curveOnly = false);
// (#2749) 显式线框/蒙版图层集(可多个)的并集RT: R8画布空间, 255=生效;
// INVALID_TEX=不限制范围。变换感知(与buildRangeMaskRT同口径)。调用方负责destroyTexture。
// (#2759/#13506风主裁决) 可见性唯一作用=内容显示, 不影响功能:
// 隐藏的线框/蒙版层照常贡献并集。
render::TexHandle buildMaskUnionRT(EditorContext& ctx, const std::vector<Layer*>& layers);
// (#2749) 按调色数据的链接(adjust.maskLinks)解析并集; 无链接=INVALID_TEX(不限范围)
render::TexHandle buildAdjustMaskRT(EditorContext& ctx, const EditorAdjustData& a);
// 层像素uv→画布uv 的 clip 采样矩阵(与applyEraseClipPass的mvp同构造; 调色范围合成用)
void buildLayerCanvasClipMVP(render::Mat4& mvp, const Layer* l, int canvasW, int canvasH);
// (#2749 看图侧) 数据版: 缓存图层只有 w/h/offX/offY(无 scale/rotation)
void buildLayerCanvasClipMVPFromRect(render::Mat4& mvp, int w, int h,
                                     int offX, int offY, int canvasW, int canvasH);
// (#2749 看图侧) 缓存原始数据版并集: mask=1字节/像素强度(eraseMask), off=画布像素左上角,
// inverted=反相(curve层); INVALID_TEX=无范围。调用方负责destroyTexture。
// (#2750) rgba=4字节/像素直通RGBA(蒙版层完整像素, maskUnionPass采样取A=强度);
// rgba优先于mask。
struct MaskRefData {
    int w = 0, h = 0;
    int offX = 0, offY = 0;
    bool inverted = false;
    const std::vector<uint8_t>* mask = nullptr;
    const std::vector<uint8_t>* rgba = nullptr;
    // (#2849) GPU直通蒙版(画布空间R8, rasterizeCurveAnchorsToRT产物): 优先于
    // mask位图(零CPU展开/上传); maskTexOwned=true时消费后销毁。
    uint32_t maskTex = 0;
    bool maskTexOwned = false;
};
render::TexHandle buildMaskUnionRTFromData(int canvasW, int canvasH,
                                           const std::vector<MaskRefData>& refs);
// 画布空间有效裁剪RT = 选区 ∩ 范围蒙版(GPU三pass交集: min=1-max(1-a,1-b));
// 单通道R8, 画布空间, 255=生效。INVALID_TEX=无限制; 调用方负责destroyTexture。
// curveOnly(#2750-4): 范围仅来自选中线框图层(蒙版层为画笔编辑目标时)。
render::TexHandle buildCanvasClipRT(EditorContext& ctx, bool curveOnly = false);
// 单通道蒙版RT非零包围盒(R8回读+扫描, undo增量/回读区域用; 全零时maxX<minX)
void computeMaskBBox(render::TexHandle maskRT, int w, int h, int bbox[4]);
// 清除图层在画布裁剪范围内的像素(straight-alpha: A乘(1-强度), RGB不动,
// 变换感知); clipRT=INVALID_TEX清空整层。(#2738)纯GPU: applyEraseClipPass;
// (#2740) clipRT=R8单通道(buildCanvasClipRT产物)。
// cbbox=clip非零包围盒(computeMaskBBox产物, 可null=保守全量undo标记)。
// 调用方负责 markDirty/pushHistorySnapshot
void clearLayerPixelsInCanvasClip(Layer* l, render::TexHandle clipRT,
                                  int canvasW, int canvasH,
                                  const int cbbox[4] = nullptr);

// 调光调色 — (#2741④) 纯GPU: applyAdjustments单pass(层快照→调整→回读落地);
// CPU逐像素实现已删除。editor_rpc filter端点/看图模式兼容路径的活符号保留。
// 注: GPU调色pass为全图语义(旧sel混合路径随CPU实现删除; 主路径adjust面板
// 用tl->adjust实时GPU渲染, 不经过这些函数)。
void adjustBrightnessContrast(Layer* l, float b, float c, const Selection* sel = nullptr);
void adjustHSL(Layer* l, float h, float s, float li, const Selection* sel = nullptr);
void adjustLevels(Layer* l, int bp, int wp, float gamma, const Selection* sel = nullptr);
void adjustColorBalance(Layer* l, float temp, float tint, const Selection* sel = nullptr);
void adjustHDR(Layer* l, float exposure, float highlight, float shadow, const Selection* sel = nullptr);

// 滤镜 — (#2741④) 纯GPU: applyBlurPass/applyAdjustments/filterMiscPass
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
// 风格化滤镜 (GPU adjust_ps.hlsl film/vintage分支, amt: 0~1)
void filmEffect(Layer* l, float amount, const Selection* sel = nullptr);    // 胶片效果
void vintageEffect(Layer* l, float amount, const Selection* sel = nullptr); // 复古效果

} // namespace editor
