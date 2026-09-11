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

// ============================================================================
// #1873(风主): fbx 本体渲染 Pixel Shader 与粒子系统鱼群/昆虫一致化参数
// 对齐 fs_particle_mesh.glsl 的 pbrShadeMesh: wrap 双面漫反射 + 环境光黑图
// 兜底 + GGX 双叶高光 + 各向异性结构色(HSV 色相偏移) + Perlin 法线扰动 +
// 水下波纹 UV 扰动开关。所有默认值 = 粒子侧出厂默认。
// ============================================================================
struct RenderPbrParams {
  // ── 光照 (对齐 uLightDir / uTypeLight: roll°/pitch°/强度/环境光系数) ──
  float lightRoll = 0.0f;     // 光源水平角(度) — fsLightDir roll
  float lightPitch = 0.0f;    // 光源俯仰角(度) — fsLightDir pitch
  float lightStr = 1.0f;      // 光照强度 0~2 (lStr)
  float envAmbient[3] = {0.15f, 0.15f, 0.15f}; // 全局环境光颜色(图片平均色)
  float envAmbientCoef = 1.0f;                // 环境光系数 0~2 (ambCoef)
  // ── 各向异性结构色 (对齐 uAniso / uTypeAniso: xyz=颜色, w=强度) ──
  float anisoColor[3] = {0.0f, 0.0f, 0.0f};
  float anisoStrength = 0.0f; // 0=关
  // ── 法线贴图 (对齐 uUseNormalMap / uNormalStrength) ──
  int useNormalMap = 1;       // 1=开(默认, 与粒子一致)
  float normalStrength = 0.3f;// 0~1, 默认0.3
  float normalFreq = 40.0f;   // 微观凹凸频率(鳞片密度, 昆虫蝶类35-40)
  // ── 水下波纹效果开关 (对齐 uRippleHF/uRippleB-E 系) ──
  int rippleOn = 0;           // 1=开启鱼身 UV 波纹扰动(水下观感)
  float rippleAmp = 0.35f;    // 扰动幅度
  float rippleScale = 6.0f;   // 波纹空间频率
  // ── 材质级默认 (粒子按物种传 roughness/metallic/specScale) ──
  float metallic = 0.0f;      // 默认非金属
  float specScale = 0.06f;    // #1873(风主): 高光默认弱(3DMax参考图几乎无高光;
                              // 蓝灰皮肤+强白高光=过曝鲜蓝紫假色)。粒子对齐参数仍可调。
  // ── #1873(风主): 显式 alpha-test 档 — 像素 alpha<cutoff 直接丢弃
  // (不写色不写深度)。默认 0.5 与粒子系统 FS cutout(a<0.5 discard) 一致;
  // 0=仅剔全透明 0.004 底线。chroma/硬边贴图用。
  float alphaCutoff = 0.5f;
  // ── #1873(风主): 通用 UV 寻址模式 (对齐 3DMax 材质 Tiling/Mirror 与 GPU
  // REPEAT/MIRRORED_REPEAT 寻址) — 0=REPEAT 1=MIRROR。素材实测: 部件 UV
  // v∈[1,2] 镜像瓦片(眼部件 2-v 映射落在鱼身橙色区, REPEAT 落 chroma 蓝底)。
  int uvWrapU = 0;
  int uvWrapV = 0;
};

// 渲染一帧。rgba: w*h 预乘 alpha 输出; zbufScratch: w*h 浮点深度 scratch（外部
// 复用以避免每帧分配）。线程安全: 内部并行, 不同帧不可并发调用同一目标缓冲。
// clearColor: 清屏色（默认 0=透明背景; FBX 查看器传 0xFF000000 不透明黑底）
// pbr: 与粒子系统鱼群/昆虫一致的着色参数(可空=出厂默认)
void renderScene(const std::vector<PosedMesh>& meshes,
                 const std::vector<fbx::FbxMaterial>& materials,
                 const std::vector<fbx::FbxTexture>& textures,
                 const Camera& cam, uint32_t* rgba, int w, int h,
                 float* zbufScratch, RenderStats* stats = nullptr,
                 uint32_t clearColor = 0,
                 const RenderPbrParams* pbr = nullptr);

// 硬件并发线程数（渲染/蒙皮共用; 至少 1）
int workerThreadCount();

} // namespace fbxr
