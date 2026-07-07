#pragma once
// ============================================================================
// softbody_render.h — 柔体区域 GPU 渲染层
//
// 职责：
//   - 管理柔体区域的 GPU 动态网格（创建/更新/销毁）
//   - 构建 [0,1]² 归一化空间到屏幕空间的 MVP 矩阵
//   - 每帧将物理模拟结果上传到 GPU 并渲染
//   - 生命周期跟随 OverlayState（曲线变化时自动重建）
//
// 依赖：
//   softbody.h (物理数据), render_backend.h (GPU抽象), viewer.h (显示状态)
// ============================================================================

#include "render_backend.h"

/// 销毁所有柔体区域的 GPU 网格（切换图片/清理时调用）
void destroySoftBodyMeshes();

/// 从当前曲线集重建柔体网格（GPU资源创建 + 物理初始化）
void rebuildSoftBodyMeshes();

/// 每帧：物理步进 + GPU顶点上传
/// dt: 帧时间（秒）
void updateSoftBody(float dt);

/// 每帧：渲染所有柔体区域到当前绑定的 FBO
/// fboW/fboH: 帧缓冲尺寸
void renderSoftBodyRegions(int fboW, int fboH);
