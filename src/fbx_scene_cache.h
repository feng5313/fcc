#pragma once
// ============================================================================
// fbx_scene_cache.h — #1877 独立FBX场景缓存共享接口
//
// #1873 引入(fbx_rpc.cpp 内部 static) → #1877 抽出为共享接口:
//   fbx 域 (mesh_groups/mesh_verts/mesh_release) 与 model 域
//   (fbx_load/fbx_list/fbx_model/fbx_anim/render) 共用同一份缓存 —
//   单一事实源, 一次解析多处消费。
//
// 缓存值 = fbx::loadFbxScene 产物(存入后只读, 跨线程共享安全);
// 生命周期 = 显式释放(fbx.mesh_release / model.fbx_release)或进程退出。
// 实现在 fbx_rpc.cpp (map+mutex)。
// ============================================================================
#include <memory>
#include <string>
#include <vector>

#include "fbx_model.h"

namespace fccrpc {

// 取缓存场景(未命中返回 nullptr; 线程安全)
std::shared_ptr<fbx::FbxSceneData> fbxSceneCacheGet(const std::string& path);

// 存入/覆盖缓存
void fbxSceneCachePut(const std::string& path,
                      std::shared_ptr<fbx::FbxSceneData> scene);

// 释放指定路径缓存(返回是否确有释放)
bool fbxSceneCacheErase(const std::string& path);

// 加载或取缓存: 未命中时在**调用线程**解析(ufbx ~1s, 不碰viewer/渲染);
// 失败时 err 填原因返回 nullptr。texSearchDirs: #1873 额外贴图搜索目录。
std::shared_ptr<fbx::FbxSceneData> fbxSceneCacheLoad(
    const std::string& path, std::string& err,
    const std::vector<std::string>* texSearchDirs = nullptr);

} // namespace fccrpc
