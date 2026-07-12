#pragma once
// ============================================================================
// icc — 图像显示操作：导航、缩放、旋转
// ============================================================================

/// 显示指定索引的图像（处理视频、静态图、异步加载、预加载触发）
void showImage(int idx);

/// 导航到上一张/下一张图像（循环环绕）
void showImageSkipSmall(int direction);

// 缩放操作
void smoothZoomTo(float newTarget);
void applyZoomFactor(float factor);
void zoomAtMouse(float factor, double mouseX, double mouseY);
void getZoomAnchor(double& outX, double& outY);

// 旋转操作
void smoothRotateTo(float newRot);
void rotateBy90(float delta);
void rotateBy(float delta);  // 任意角度旋转（不做90度snap）

// 滚轮模式切换
void toggleWheelMode();
