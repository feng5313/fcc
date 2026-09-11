#pragma once
// ============================================================================
// fbx_render.h — 兼容壳 (#1876)
//
// #1876(风主): 粒子系统与 FBX 模型动画统一为通用纯 GPU 渲染架构
// (gpu_scene/gpu_scene.h)。原 #1773 多线程 CPU 软光栅化渲染器(renderScene)
// 已彻底删除 — 禁止 CPU 软光栅, 无 CPU 回退路径。
//
// 本头文件保留 fbxr:: 类型别名 → gpuscene:: 等价类型, 保证既有
// 插件/lua/debug-server API (FbxPlayer / fbx RPC / renderFbxThumbnail)
// 源码级向后兼容:
//   fbxr::Camera          == gpuscene::OrbitCamera   (target 为 float[3])
//   fbxr::RenderPbrParams == gpuscene::PbrParams     (字段名逐一相同)
//   fbxr::RenderStats     == gpuscene::RenderStats
// ============================================================================
#include "gpu_scene/gpu_scene.h"

namespace fbxr {

using Camera = gpuscene::OrbitCamera;
using RenderPbrParams = gpuscene::PbrParams;
using RenderStats = gpuscene::RenderStats;

} // namespace fbxr
