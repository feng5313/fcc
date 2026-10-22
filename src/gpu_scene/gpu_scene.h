#pragma once
// ============================================================================
// gpu_scene.h — 通用GPU场景渲染架构
//
// 粒子系统与 FBX 模型动画统一的纯GPU渲染管线:
//   ┌─────────────────────────────────────────────────────────────┐
//   │ 统一顶点布局: 8float/顶点 (x,y,z,u,v,nx,ny,nz) = 2×float4 SSBO │
//   │ 统一动画:     GPU蒙皮 — 骨骼矩阵缓冲逐帧上传, VS 4权重蒙皮     │
//   │ 统一着色:     hlsl/common/pbr_core.hlsl 共享BRDF (与粒子FS同源) │
//   │ 显示输出(基准): 主设备直渲 — RT自持+SRV adopt直通合成, 零CPU     │
//   │               (风主令#10922 以粒子架构为基准)                  │
//   │ 离屏输出:     worker设备+staging回读 (缩略图/RPC出像素)         │
//   └─────────────────────────────────────────────────────────────┘
// 禁止CPU软光栅 — 本模块是FBX查看器与粒子mesh管线的唯一GPU渲染通道。
//
// 线程模型:
//   - ensureService/servicePost/servicePostWait: 任意线程 (worker模式实例)
//   - SceneGpu worker模式全部方法: 仅GL worker线程 (经 servicePost 投递)
//   - SceneGpu 主设备模式(setMainDevice后): 仅主线程直调 (g_dx11 context
//     归主, 与粒子系统同构; service懒启动 — 仅离屏/RPC消费者触发)
// ============================================================================
#include <cstdint>
#include <functional>
#include <vector>

namespace gpuscene {

// ============================================================================
// 轨道相机 (与原 fbxr::Camera 同语义 — orbit target/dist/yaw/pitch/fovY)
// ============================================================================
struct OrbitCamera {
  float target[3] = {0, 0, 0};
  float dist = 3.0f;          // 到目标距离
  float yaw = 0.6f;           // 水平角(弧度, 绕+Y)
  float pitch = 0.35f;        // 俯仰角(弧度, >0 俯视)
  float fovY = 0.6981317f;    // 弧度(默认40°)
};

// ============================================================================
// PBR参数 (与原 fbxr::RenderPbrParams 字段一致 — API兼容别名见 fbx_render.h)
// 对齐粒子系统鱼群/昆虫 fs_particle_mesh 的 pbrShadeMesh 出厂默认
// ============================================================================
struct PbrParams {
  float lightRoll = 0.0f;      // 光源水平方位角(度; 0=模型正面+z — #2319方向光语义)
  float lightPitch = 60.0f;    // 光源相对水平面仰角(度; 90=天顶; #2319风主令默认
                               // =正面60度斜向下照亮模型正面; 其余字段=粒子管线出厂默认)
  float lightStr = 1.0f;       // 光照强度 0~2
  float envAmbient[3] = {0.15f, 0.15f, 0.15f}; // 全局环境光颜色(图片平均色)
  float envAmbientCoef = 1.0f;                 // 环境光系数 0~2
  float anisoColor[3] = {0.0f, 0.0f, 0.0f};    // 各向异性颜色
  float anisoStrength = 0.0f;  // 0=关
  int useNormalMap = 1;        // 1=开(默认)
  float normalStrength = 0.3f; // 0~1
  float normalFreq = 40.0f;    // 微观凹凸频率
  int rippleOn = 0;            // 1=水下波纹UV扰动
  float rippleAmp = 0.35f;     // 扰动幅度
  float rippleScale = 6.0f;    // 波纹空间频率
  float metallic = 0.0f;       // 金属度
  float specScale = 0.06f;     // 高光强度
  float alphaCutoff = 0.5f;    // alpha-test 档(0=仅剔全透明底线)
  int uvWrapU = 0;             // 0=REPEAT 1=MIRROR
  int uvWrapV = 0;
};

// 渲染统计 (与原 fbxr::RenderStats 兼容)
struct RenderStats {
  double lastMs = 0;          // 上一帧GPU提交+回读耗时(ms)
  long long drawnTriangles = 0;
};

// ============================================================================
// 场景构建描述 (CPU数据 → GPU资源; build 在GL线程执行一次)
// ============================================================================
struct BuildTexture {
  int w = 0, h = 0;
  const uint32_t* rgba = nullptr;   // mip0 (顶行在前; 上传时翻转为GL v=0在底)
  const int* mipOffsets = nullptr;  // mip i 起始像素偏移(链式连续存储)
  int mipCount = 0;
};

struct BuildMaterial {
  float baseColor[4] = {0.8f, 0.8f, 0.8f, 1.0f}; // 直通alpha(opacity并入a)
  float roughness = 0.75f;
  int texture = -1;             // 纹理表索引; -1=无(白)
  bool doubleSided = false;     // 双面材质: 渲染禁背面剔除(glTF doubleSided)
};

struct BuildSubMesh {
  int vertexOffset = 0;         // 展开顶点流起始(8float/顶点)
  int vertexCount = 0;          // 三角形流顶点数(3的倍数)
  int material = -1;
  float centroid[3] = {0, 0, 0};// 世界空间质心(透明批次视深排序)
  bool transparent = false;     // 材质opacity<1 或 贴图含alpha语义
};

struct BuildDesc {
  const float* verts8 = nullptr;   // 8N: x,y,z,u,v,nx,ny,nz (bind pose, mesh local)
  int vertexCount = 0;
  const float* skin8 = nullptr;    // 8N: bidx0..3(float) w0..3; nullptr=全部走slot0权重(1,0,0,0)
  std::vector<BuildMaterial> materials;
  std::vector<BuildSubMesh> submeshes;   // [0..nOpaque) 不透明在前(构建序),
                                         // [nOpaque..end) 透明(绘制时按视深远→近排序)
  int opaqueCount = 0;                   // submeshes 前缀不透明数
  std::vector<BuildTexture> textures;
  float boundsCenter[3] = {0, 0, 0};     // bind pose 世界包围球 (zNear/zFar推导)
  float boundsRadius = 1.0f;
};

// ============================================================================
// GPU场景资源 (全部方法仅GL线程调用)
// ============================================================================
class SceneGpu {
public:
  SceneGpu() = default;
  ~SceneGpu();
  SceneGpu(const SceneGpu&) = delete;
  SceneGpu& operator=(const SceneGpu&) = delete;

  // 一次性上传全部资源(顶点/蒙皮/材质/子网格/贴图mip链); 幂等(先释放旧资源)
  bool build(const BuildDesc& desc);

  // 渲染一帧 (纯GPU: VS蒙皮+投影 → FS PBR → FBO; outPixels=PBO回读)
  // skinTable: matrixCount*16 floats 列主序 (节点蒙皮矩阵 + 非蒙皮mesh槽矩阵)
  // mode: 0=同步(阻塞回读到outPixels, 首帧/缩略图用) 1=异步(渲染+回读入队,
  //       顺带收集上一帧: 命中返回true) 2=仅收集上一帧(不渲染; 静态模型兜底)
  bool drawFrame(const float* skinTable, int matrixCount,
                 const OrbitCamera& cam, const PbrParams& p,
                 uint32_t clearColorArgb, int outW, int outH,
                 uint32_t* outPixels, int mode, RenderStats* stats);

  // ---- #2319: 架构统一 — 主设备直渲模式 (与粒子系统同构, 风主令#10922) ----
  // setMainDevice(绑定g_dx11设备/上下文, 创建时调用后本实例全部方法仅主线程);
  // GPU命令入主设备队列(同设备同队列=天然串行零同步), SSAA下采样在内嵌
  // shader上执行; 输出mainOut SRV经消费端adopt登记(dx11AdoptExternalSrv,
  // external条目合成直采) — 零CPU像素、零CopyResource (RT自持归本实例,
  // adopt条目仅摘登记)。
  // 失败环境(无DX11主设备)→调用方回退worker设备+staging回读路径(本类默认)。
  void setMainDevice(void* dev, void* ctx);
  // 渲染一帧进mainOut(主线程直调; 尺寸=展示分辨率(幂等重建), ss=AA档)。
  bool renderMain(const float* skinTable, int matrixCount,
                  const OrbitCamera& cam, const PbrParams& p,
                  uint32_t clearColorArgb, int outW, int outH, int ss,
                  RenderStats* stats);
  // mainOut SRV(ID3D11ShaderResourceView*, 本实例自持; 消费端adopt用);
  // nullptr=未建。仅主线程。
  void* mainOutSrv() const;

  // #2055: 丢弃挂起的异步回读(prevOut将失效/输出尺寸将变时调用, 防悬空写
  // 与越界; 代价=丢一帧)。仅GL线程调用。
  void invalidatePendingReadback();

  void destroy();

private:
  struct Impl;
  Impl* impl_ = nullptr;
};

// ============================================================================
// GL worker 服务 (懒启动单例; 任意线程调用)
// ============================================================================
// 启动GL worker线程(幂等)。返回GL上下文是否就绪(>=4.3 core)。
// 失败环境(VM无ICD等)下FBX GPU渲染不可用 — 无CPU回退(纯GPU铁律)。
bool ensureService();
bool serviceReady();                        // worker已启动且GL就绪
void servicePost(std::function<void()> f);  // 异步投递GL任务(FIFO)
// 投递并等待完成; 超时返回false(任务仍会稍后执行)
bool servicePostWait(std::function<void()> f, int timeoutMs);
void serviceShutdown();                     // 进程退出清理(可选)
// #2217镜像: shader blob预热(worker线程编译scene+下采样shader落盘cache,
// 规避主线程运行期编译拒绝; 幂等) — 主设备模式build前调用。
void warmupShaders();

} // namespace gpuscene
