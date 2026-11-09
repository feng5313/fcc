#pragma once
// ============================================================================
// fbx_model.h — FBX 场景加载后的自有序数据模型
//
// 由 ufbx (3rd/ufbx) 解析 → 转换为紧凑自有结构 → 立即释放 ufbx_scene。
// 运行期动画/蒙皮/渲染完全不依赖 ufbx 类型。
//
// 坐标系: 右手 Y-up（加载时经 ufbx target_axes 统一烘焙）
// 顶点:   三角形流 per-index 顶点（SoA 利于 CPU 蒙皮/光栅化并行）
// 动画:   加载期烘焙为 30fps(上限自适应) 每节点 local TRS 关键帧
// 蒙皮:   每顶点最多 4 骨骼权重；skinMatrix = boneWorld(t) × geometryToBone
// ============================================================================
#include "fbx_math.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace fbx {

// ----------------------------------------------------------------------------
// 材质 / 纹理
// ----------------------------------------------------------------------------
struct FbxMaterial {
  float baseColor[4] = {0.8f, 0.8f, 0.8f, 1.0f}; // 直通 alpha（opacity 并入 a）
  float roughness = 0.75f;                       // Blinn-Phong shininess = f(roughness)
  int texture = -1;                              // 纹理表索引; -1 = 无
  bool doubleSided = false;                      // 双面渲染（禁背面剔除）
  // glTF alphaMode 声明（作者意图; fbx 素材恒 false 走原 softAlphaRatio 判档）:
  bool alphaBlend = false;         // BLEND: 真alpha混合(无cutoff, 丢线仅全透明)
  bool alphaMask = false;          // MASK: 声明cutoff硬切全不透明(cutout)
  float alphaMaskCutoff = 0.5f;    // MASK 声明 cutoff（glTF 默认 0.5）
};

// 纹理 + mip 金字塔（2x2 box 逐层降采样）
struct FbxTexture {
  int w = 0, h = 0;
  std::vector<uint32_t> rgba;   // 顶层（含全部 mip 连续存储）
  std::vector<int> mipOffsets;  // mip i 像素偏移（w_i = max(1,w>>i)）
  int mipCount = 0;
  // 通用 alpha 语义 — 场景后处理(fill/chroma)完成后扫描 mip0,
  // 存在 alpha<250 像素=true。供光栅化做半透明批次分类(深度排序)。
  bool hasAlpha = false;
  // #2319: mip0 真半透明像素占比 (0<alpha<250, 0~1) — 扫描层纯数据事实,
  // 判档归消费者(fbx_player viewer: 二值主导素材降不透明批防mip平均alpha
  // 全模型误入软混合)。全透(alpha=0)像素不计"半透明"。
  float softAlphaRatio = 0.f;
  // 解码来源短文件名（外部引用=所用路径的文件名部分; 嵌入式=filename）。
  // 供脚本侧按文件名匹配贴图资源（如 res/textures/BluegillT.bmp → "BluegillT.bmp"）
  std::string name;
};

// ----------------------------------------------------------------------------
// 节点表（mesh 节点 ∪ 蒙皮骨骼节点 ∪ 祖先链，拓扑序 parent 先行）
// ----------------------------------------------------------------------------
struct FbxNode {
  std::string name;
  int parent = -1;
  // bind pose local TRS（无动画时的静态值）
  fbxm::Vec3 bindPos;
  fbxm::Quat bindRot;
  fbxm::Vec3 bindScale{1, 1, 1};
  // 该节点作为 skin cluster bone 时的 bind 矩阵（mesh local → bone local）
  fbxm::Mat4 geometryToBone = fbxm::mat4Identity();
  bool isBone = false;
  bool isMeshNode = false;              // 某网格的实例节点
  fbxm::Mat4 bindNodeWorld = fbxm::mat4Identity(); // bind 时 node_to_world
};

// ----------------------------------------------------------------------------
// 网格（每个 ufbx mesh × 材质槽 → 一个 FbxMesh）
// ----------------------------------------------------------------------------
struct FbxMesh {
  int node = -1;                    // 实例节点（节点表索引）
  int material = -1;                // 材质表索引
  bool skinned = false;             // 含蒙皮权重（或节点动画驱动）
  // 三角形流顶点 SoA（count = 三角形数×3）
  size_t vertexCount = 0;
  std::vector<float> px, py, pz;    // mesh local 空间
  std::vector<float> nx, ny, nz;    // 法线（local, 已归一）
  std::vector<float> u, v;          // uv（无 uv 时全 0）
  std::vector<uint32_t> color;      // RGBA8 顶点色（缺省 0xFFFFFFFF）
  // skinned: 每顶点 4 骨骼（节点表索引）+ 4 权重（已归一，不足补 0）
  // skinned=true 含两种来源: 真蒙皮(权重) / 动画驱动静态网格(单矩阵, boneIdx 空)
  std::vector<uint16_t> boneIdx;    // vertexCount×4（真蒙皮）
  std::vector<float> boneW;         // vertexCount×4（真蒙皮）
  // bind pose 世界包围球（粗剔除/自适应相机）
  fbxm::Vec3 bindWorldCenter{0, 0, 0};
  float bindWorldRadius = 0;
  // mesh local → bind 世界矩阵（= 加载时 geometry_to_world）。
  // 节点驱动(无权重)动画网格运行期矩阵 = world(t)×inv(bindNodeWorld) 只把
  // 顶点变到节点空间, 缺 geometry→node 段; 补乘本矩阵才是完整 geometry→world(t)。
  // 常规文件 geometry 变换为 identity → 与旧行为完全一致。
  fbxm::Mat4 geometryToWorld = fbxm::mat4Identity();
  // 材质贴图 UV 变换（ufbx uv_to_texture 的 2x3 仿射展开, 无变换时
  // hasUvXf=false 零开销）。u' = a*u+b*v+c; v' = d*u+e*v+f（FBX UV 空间）
  bool hasUvXf = false;
  float uvXf[6] = {1, 0, 0, 0, 1, 0};
};

// ----------------------------------------------------------------------------
// 动画剪辑（烘焙关键帧）
// ----------------------------------------------------------------------------
struct FbxAnimClip {
  std::string name;
  double duration = 0;      // 秒
  float fps = 30;           // 烘焙帧率（长动画自动降）
  int frameCount = 0;       // = duration*fps + 1
  // SoA: [frame * nodeCount + nodeIdx]
  std::vector<float> tX, tY, tZ;
  std::vector<float> qX, qY, qZ, qW;
  std::vector<float> sX, sY, sZ;
};

// ----------------------------------------------------------------------------
// 场景
// ----------------------------------------------------------------------------
struct FbxSceneData {
  std::vector<FbxMesh> meshes;
  std::vector<FbxNode> nodes;       // 拓扑序（parent < self）
  std::vector<FbxMaterial> materials;
  std::vector<FbxTexture> textures;
  std::vector<FbxAnimClip> animations;

  fbxm::Vec3 boundsCenter{0, 0, 0}; // bind pose 世界包围球
  float boundsRadius = 1;
  // bind pose 世界 AABB（蒙皮网格经 bind 蒙皮矩阵混合后的真实包围,
  // 供播放器按宽高双拟合取景）
  fbxm::Vec3 boundsMin{0, 0, 0};
  fbxm::Vec3 boundsMax{0, 0, 0};
  size_t totalTriangles = 0;
  size_t totalVertices = 0;

  std::string sourcePath;           // 原始 fbx 路径（贴图解析基目录）
  std::string loadError;            // 非空 = 失败原因
};

// 加载 FBX 文件并转换（耗时操作: 解析+烘焙动画+解码贴图, 调用方负责放后台线程）。
// 扩展名 .glb/.gltf 自动分发到 loadGltfScene(fastgltf) — 产出同结构。
// abortFlag 非空时在烘焙帧间检查（置位则中止返回 false）。
// texSearchDirs: 额外贴图搜索目录（内置尝试序=filename原样/fbxDir/rel/
//   fbxDir/../rel/absolute; 不命中时逐目录尝试 dir/filename 与 dir/rel尾段）。
//   典型: 模型在 res/models/, 贴图在 res/textures/ → 传 {"res/textures"}。
// uvSet: 多 UV 集素材的集索引选择(-1=默认第0套, 同 3DMax
//   UV channel 1)。通用能力: 按声明选择, 无任何内容启发式。
// 通用默认: 贴图原样忠实加载(有 alpha 用 alpha, 无 alpha 不透明)。
// 色度键等素材适配由 applyTextureKeys 按声明显式执行。
bool loadFbxScene(const std::string& pathUtf8, FbxSceneData& out,
                  const std::atomic<bool>* abortFlag = nullptr,
                  const std::vector<std::string>* texSearchDirs = nullptr,
                  int uvSet = -1);

// ----------------------------------------------------------------------------
// glb/glTF 加载(fastgltf) — loadFbxScene 按扩展名自动分发, 一般无需直调。
// 参数语义与 loadFbxScene 一致; uvSet 映射 glTF TEXCOORD_n 集(-1=TEXCOORD_0)。
// 实现在 gltf_model.cpp; 未编入 fastgltf 时返回 false 且 loadError 说明原因。
// ----------------------------------------------------------------------------
bool loadGltfScene(const std::string& pathUtf8, FbxSceneData& out,
                   const std::atomic<bool>* abortFlag = nullptr,
                   const std::vector<std::string>* texSearchDirs = nullptr,
                   int uvSet = -1);
// 扩展名判定: .glb/.gltf (大小写不敏感)
bool isGltfPath(const std::string& pathUtf8);

// ----------------------------------------------------------------------------
// 共享贴图算子(fbx/gltf 加载器公用; 实现在 fbx_model.cpp)
// ----------------------------------------------------------------------------
// 解码像素容器(png/jpg/bmp/tga/..., stb) → FbxTexture 顶层(超大图box降采样)
bool decodeTexturePixels(const unsigned char* data, int len, FbxTexture& out);
// 2x2 box 逐层降采样建 mip 金字塔(rgba 就地追加)
void buildMips(FbxTexture& tex);
// alpha 语义复扫: mip0 存在 alpha<250 像素 → hasAlpha=true(半透明批次)
void rescanAlphaSemantics(FbxTexture& tex);

// ----------------------------------------------------------------------------
// 通用色度键素材适配 — 标准 chroma key 滤镜语义(同 ffmpeg
// chromakey/OBS 色度键): 调用方指定 key 颜色列表+容差+柔和度, 像素与最近
// key 色的颜色距离决定 alpha。无 alpha 通道且背景为纯色幕的素材由调用方
// (lua 脚本)按素材声明参数显式启用; 通用渲染默认 off(忠实贴图数据)。
// 另含两个通用配套: 透明区边缘扩张(dilate, 游戏贴图标准工序, 防 mip 采样
// 拉入垃圾色) 与 UV 集索引选择(多 UV 集素材按声明选择, 同 3DMax UV channel)。
// ----------------------------------------------------------------------------
struct FbxChromaKey {
  float rgb[3];   // key 颜色 (0..1)
  float tol;      // 颜色距离 >= tol → alpha=0 (0..1, RGB 各分量归一化距离)
  float soft;     // 过渡带宽: [tol-soft, tol] 线性衰减 (0=硬边)
};
struct FbxTextureKeyParams {
  bool on = false;           // false = 不执行(通用默认)
  int nkeys = 0;             // 有效 key 数 (<=8)
  FbxChromaKey keys[8];
  float dilate = 2.0f;       // 透明区边缘扩张像素数(0=关)
};
bool applyTextureKeys(FbxSceneData& scene, const FbxTextureKeyParams& p);

// 像素级通用色度键/透明区边缘扩张 — applyTextureKeys 的独立算子形态。
// 对单张 RGBA8 像素缓冲(uint32 打包, 顶行在前)按声明参数执行, 无场景依赖,
// 供粒子贴图直传(set_texture_fbx)等外部管线复用:
//   chromaKeyPixels: 标准 chroma key 滤镜(语义同 applyTextureKeys ①)。
//   dilateTransparentPixels: 全透像素 RGB ← 邻域不透明色均值扩张
//     (alpha 恒 0; 色源每轮外扩一圈, 双缓冲防链式串染); iters=扩张轮数。
void chromaKeyPixels(std::vector<uint32_t>& px, int w, int h,
                     const FbxChromaKey* keys, int nkeys);
void dilateTransparentPixels(std::vector<uint32_t>& px, int w, int h, int iters);

// 运行期姿态评估: 对 clip 在 time 秒处插值出每节点 local TRS → 组合 world。
// worlds: 输出 nodes.size() 个世界矩阵; 无动画时 = bind pose。
void evaluatePose(const FbxSceneData& s, int clipIdx, double time,
                  std::vector<fbxm::Mat4>& worlds);

// 每节点「顶点变换矩阵」: 骨骼节点 = world(t) × geometryToBone（蒙皮矩阵）;
// 动画驱动的静态网格节点 = world(t) × inv(bindWorld); 其余 = identity。
// skinMesh 直接以该表变换顶点（蒙皮网格按 4 权重取骨骼矩阵）。
void computeSkinMatrices(const FbxSceneData& s, const std::vector<fbxm::Mat4>& worlds,
                         std::vector<fbxm::Mat4>& outVertXf);

// CPU 蒙皮/变换: 输入 mesh local 顶点 → 输出世界空间 pos/normal
// （skinned=true 按 4 权重混合骨骼矩阵; 否则单矩阵 vertXf[mesh.node]）
void skinMesh(const FbxMesh& m, const std::vector<fbxm::Mat4>& vertXf,
              std::vector<float>& outPx, std::vector<float>& outPy,
              std::vector<float>& outPz, std::vector<float>& outNx,
              std::vector<float>& outNy, std::vector<float>& outNz);

} // namespace fbx
