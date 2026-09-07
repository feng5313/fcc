#pragma once
// ============================================================================
// fbx_render.h — FBX 多线程 CPU 软件光栅化渲染器（#1773）
//
// 输入: 已蒙皮/变换到世界空间的三角形流（per mesh SoA）+ 材质/贴图表 + 轨道相机
// 输出: 预乘 alpha RGBA8 帧缓冲（透明背景, 与 fcc 查看器纹理管线一致）
//
// 特性: 视锥近平面裁剪 / 背面剔除 / edge-function tile binning 并行光栅化 /
//       透视校正属性插值 / z-buffer / 三点光照 Blinn-Phong /
//       贴图双线性采样 + mip（uv footprint 自适应）
// ============================================================================
#include "fbx_math.h"
#include "fbx_model.h"

#include <cstdint>
#include <vector>

namespace fbxr {

// 轨道相机（绕目标点球面坐标）
struct Camera {
  fbxm::Vec3 target{0, 0, 0};
  float dist = 3.0f;          // 到目标距离
  float yaw = 0.6f;           // 水平角（弧度, 绕 +Y）
  float pitch = 0.35f;        // 俯仰角（弧度, >0 俯视）
  float fovY = fbxm::radians(40.0f);
  fbxm::Vec3 eyePos() const;
  fbxm::Mat4 viewProj(float aspect, float zNear, float zFar) const;
};

// 已姿态化的网格（世界空间顶点, 指向 scratch 缓冲）
struct PosedMesh {
  const fbx::FbxMesh* mesh = nullptr;
  const float* px = nullptr; const float* py = nullptr; const float* pz = nullptr;
  const float* nx = nullptr; const float* ny = nullptr; const float* nz = nullptr;
};

struct RenderStats {
  double lastMs = 0;          // 上一帧耗时
  size_t drawnTriangles = 0;  // 实际光栅化三角形
};

// 渲染一帧。rgba: w*h 预乘 alpha 输出; zbufScratch: w*h 浮点深度 scratch（外部
// 复用以避免每帧分配）。线程安全: 内部并行, 不同帧不可并发调用同一目标缓冲。
// clearColor: 清屏色（默认 0=透明背景; FBX 查看器传 0xFF000000 不透明黑底）
void renderScene(const std::vector<PosedMesh>& meshes,
                 const std::vector<fbx::FbxMaterial>& materials,
                 const std::vector<fbx::FbxTexture>& textures,
                 const Camera& cam, uint32_t* rgba, int w, int h,
                 float* zbufScratch, RenderStats* stats = nullptr,
                 uint32_t clearColor = 0);

// 硬件并发线程数（渲染/蒙皮共用; 至少 1）
int workerThreadCount();

} // namespace fbxr
