#pragma once
// ============================================================================
// softbody_render.h — 柔体变形集成层
//
// 在渲染图片之前调用 updateSoftBody() 修改图片网格顶点。
// 图片渲染网格直接被柔体变形，不需要额外Mesh。
// ============================================================================
#include "render_backend.h"

struct ViewerState;

/// 初始化柔体渲染（获取网格信息，初始化deformer）
void initSoftBodyRender();

/// 每帧调用：物理步进 + 更新图片网格VBO
void updateSoftBody(float dt);

/// 渲染前检查：曲线变更时重建柔体
void checkSoftBodyRebuild();

/// 通知GPU粒子被CPU修改(poke/drag后调用)，需要重新上传位置
void notifySoftBodyModified();
