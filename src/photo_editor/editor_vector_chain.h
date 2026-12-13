#pragma once
// ============================================================================
// editor_vector_chain.h — (#3389) 矢量光栅化公共链接口(editor_vector.cpp实现)
//
// sampleCurveWithPress / polyEdges / computeEdgeDabs / bucketEdgeDabs 是
// renderVectorCurvesToRT(GPU显示链)的采样/放置/调制核心; 去static导出供
// vector_cpu_raster.cpp(看图快显层像素CPU重建)复用同一实现 — CPU重建与
// GPU显示语义零漂移。接口用ImVec2须引imgui, 不进editor.h(其传递包含链
// 无imgui, 保持editor.h轻依赖)。
// ============================================================================
#include "editor.h"   // Layer::VectorStyle / EdgeDabBatch / renderVectorCurvesToRT
#include "../imgui.h" // ImVec2

namespace editor {

// (#2878统一链) 曲线采样+采样点压力回查(显示/保存口径): px=RT像素折线,
// pxP=采样点压力。fastNearestPress=false=全量扫描(显示/保存口径)。
void sampleCurveWithPress(const std::vector<Layer::CurvePt>& src, bool rect, bool open,
                          int canvasW, int canvasH, float ss,
                          float originX, float originY, bool fastNearestPress,
                          int shape, std::vector<ImVec2>& px, std::vector<float>& pxP);
// 闭合多边形边集: (px,py,qx,qy)×n
void polyEdges(const std::vector<ImVec2>& px, std::vector<float>& edges);
// (#14072-1) 边线dab放置(与像素笔迹同一放置核心): 采样折线逐段喂
// strokeComputeDabsCore, 间距/透明度/喷枪语义与像素笔迹完全一致
void computeEdgeDabs(const std::vector<ImVec2>& px, const std::vector<float>& pxP,
                     const Layer::VectorStyle& st, bool open, float ss,
                     std::vector<float>& dabX, std::vector<float>& dabY,
                     std::vector<float>& dabP, float& dabOpacity);
// (#2878统一链) dab分桶+桶级调制(喷枪桶压力=叠加量; 其他形状=压感硬度线性
// 插值调制半径/透明度)
void bucketEdgeDabs(const std::vector<float>& dabX, const std::vector<float>& dabY,
                    const std::vector<float>& dabP, const Layer::VectorStyle& st,
                    float baseRadius, float opa, std::vector<EdgeDabBatch>& out);

} // namespace editor
