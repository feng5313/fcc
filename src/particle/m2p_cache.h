#pragma once
// ============================================================================
// m2p_cache.h — #1873(风主#8774): model_to_particle 引擎侧磁盘缓存
//
// 动态槽(17-63)mesh持久化: 逐模型指纹命中 = 跳过fbx解析+mesh构建;
// 逐贴图指纹命中 = 跳过解析, 原始mip0像素直传处理(keys/dilate)+上传管线。
//  - mesh指纹 = fbx文件身份(size+mtime) + 模型定位(model序号/贴图名/
//    meshIdx/placeholder) + 全部构建参数(FbxMeshBuildParams逐字段)
//  - 贴图指纹 = fbx文件身份 + 贴图名 + tex_dirs内同名文件身份(外部贴图
//    变更失效) + keys签名 + dilate
// 缓存目录 = exe目录\.cache\m2p\<fp十六进制>.{mesh|tex}, 超量按mtime淘汰。
// fsScale(逐变体morph补偿)非空时禁用缓存(内容随variant变化, 指纹无法覆盖)。
// ============================================================================
#include <cstdint>
#include <string>
#include <vector>

#include "particle_mesh.h"   // FbxMeshVarResult / FbxMeshBuildParams

namespace particles {

// fbx文件身份(size+mtime); 失败返回false(调用方本次禁用缓存)
bool m2pFileIdentity(const std::string& path, uint64_t& size, int64_t& mtime);

// 指纹 = 16位hex文件名(内容=FNV-1a 64bit, 含语义版本盐); meshIdx/placeholder
// 为FbxMeshVarSpec规格项(变体构建内容相关, 一并入指纹)
std::string m2pMeshFp(const std::string& path, uint64_t fSize, int64_t fMtime,
                      int model, const std::string& texOverride,
                      const FbxMeshBuildParams& bp, int meshIdx,
                      bool placeholder);
std::string m2pTexFp(const std::string& path, uint64_t fSize, int64_t fMtime,
                     const std::string& texName,
                     const std::vector<std::string>& texDirs,
                     const std::string& keysSig, float dilate);

// mesh缓存: 同参构建结果(variant无关 — variant由调用方按item改写;
// 存储含动画阈值/部件分段/解析贴图名, 供响应重建与贴图指纹)
bool m2pSaveMesh(const std::string& fp, const std::vector<FbxMeshVarResult>& vars,
                 const std::string& texName);
bool m2pLoadMesh(const std::string& fp, std::vector<FbxMeshVarResult>& vars,
                 std::string& texName);

// 贴图缓存: 原始mip0 RGBA(未keys/dilate — 处理参数在指纹内, 命中后统一走
// 处理管线, 与set_texture_fbx逐像素同源)
struct M2pTexData {
    std::string name;
    int w = 0, h = 0;
    std::vector<uint32_t> rgba;
};
bool m2pSaveTex(const std::string& fp, const M2pTexData& t);
bool m2pLoadTex(const std::string& fp, M2pTexData& t);

} // namespace particles
