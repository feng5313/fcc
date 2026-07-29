#pragma once
// ============================================================================
// fcc — 渲染管线：MVP 构建、3D 网格渲染、ImGui 帧
// ============================================================================

#include "render_backend.h"

#ifndef FCC_USE_DX11
#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>
#endif

/// 构建用于 FBO 空间的图像渲染正交 MVP 矩阵
void buildImageMVP_FBO(render::Mat4& mvp, float baseW, float baseH,
                       float scale, float rotDeg, float offX, float offY,
                       float fboW, float fboH, float shadowPx);

/// 使用 3D 网格着色器渲染当前图像（在 ImGui::Render 之前调用）
void renderImage3D_Dynamic(int winX, int winY, int fboW, int fboH);

/// 每帧更新: 时间、缩放/旋转动画、FPS（不含 ImGui）
void updateViewerFrameLogic();

/// 渲染 ImGui 帧：图像交互区域、信息栏、提示文字、控制面板
/// 高帧率下可由主循环降频调用（交互时仍应每帧调用）
void renderFrame();

/// 是否重建 ImGui（与显示帧解耦）。默认上限 120fps，且不超过主循环 FPS。
bool shouldRebuildImGui(double now, double minIntervalSec = 1.0 / 120.0);

/// 渲染视频帧到 GL 纹理（管理暂存/显示纹理交换）
void renderVideoFrame();

// renderer 模块拥有的全局变量
// 注意：g_backend 已移至 render_backend.h，由所有渲染消费者共享
extern render::MeshHandle g_mesh;
#ifdef FCC_USE_DX11
// DX11 模式：没有 GLFW 窗口
#else
extern GLFWwindow* g_window;
#endif
