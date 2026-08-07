#pragma once
// ============================================================================
// fcc Photo Editor — 3D Layer Support
// 3D图层：利用已有 render::Backend 3D网格管线实现立体图层变换
// 每个图层可以有Z深度、3D旋转、透视投影
// ============================================================================

#include "editor_core.h"

namespace editor {

// 3D变换参数（每个图层可以有3D变换）
struct Transform3D {
    float z = 0.0f;           // Z深度（正值=远离观察者）
    float rotX = 0.0f;        // 绕X轴旋转角度
    float rotY = 0.0f;        // 绕Y轴旋转角度
    float rotZ = 0.0f;        // 绕Z轴旋转角度（与2D旋转独立）
    float perspective = 800.0f; // 透视距离（越大越接近正交）
    bool enabled = false;     // 是否启用3D变换
};

// 获取/设置图层的3D变换
Transform3D& getLayerTransform3D(Layer* layer);
void setLayerTransform3D(Layer* layer, const Transform3D& t);

// 将带3D变换的图层渲染到2D像素缓冲
// 利用透视投影将3D变换"烘焙"到2D像素
void bakeLayer3D(const Layer* layer, const Transform3D& t3d,
                 int canvasW, int canvasH, uint8_t* outRGBA);

// 渲染3D图层变换面板
void renderTransform3DPanel();

// 检查3D变换面板是否打开
bool isTransform3DPanelOpen();
void toggleTransform3DPanel();

} // namespace editor
