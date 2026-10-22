#pragma once
// ============================================================================
// gpu_scene.h — 通用GPU场景渲染架构
//
// 粒子系统与 FBX 模型动画统一的纯GPU渲染管线:
//   ┌─────────────────────────────────────────────────────────────┐
//   │ 统一顶点布局: 8float/顶点 (x,y,z,u,v,nx,ny,nz) = 2×vec4 SSBO │
//   │ 统一动画:     GPU蒙皮 — 骨骼矩阵SSBO逐帧上传, VS 4权重蒙皮     │
//   │ 统一着色:     common/pbr_core.glsl 共享BRDF (与粒子FS同源)    │
//   │ 统一输出:     GL FBO → PBO异步回读 → DX11上传合成             │
//   │ 统一宿主:     专用GL线程 (WGL裸上下文, 零GLFW依赖零竞争)      │
//   └─────────────────────────────────────────────────────────────┘
// 禁止CPU软光栅 — 本模块是FBX查看器与粒子mesh管线的唯一GPU渲染通道。
//
// 线程模型:
//   - ensureService/servicePost/servicePostWait: 任意线程
//   - SceneGpu 全部方法: 仅GL线程 (经 servicePost 投递)
//   - GL worker 懒启动: 首个消费者(FBX查看器/缩略图)触发; 粒子系统不依赖本服务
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
  float lightRoll = 0.0f;      // 光源水平角(度)
  float lightPitch = 0.0f;     // 光源俯仰角(度)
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

  // ---- #2319: 显示直通输出 (零CPU回读 — FBX查看器动画路径专用) ----
  // KEYED_MUTEX共享纹理ping-pong: worker设备渲染(ss倍RT)→GPU box下采样/
  // CopyResource → AcquireSync(0)→写共享块→ReleaseSync(1)。
  // 消费侧(主设备)OpenSharedResource后AcquireSync(1)→CopyResource到展示
  // 纹理→ReleaseSync(0) — 消除显示路径GPU→CPU→GPU往返(缩略图/离屏渲染仍
  // 走drawFrame staging回读, 低频一次性)。
  // 初始化共享输出(2块ping-pong, 展示分辨率w×h; ss档切换无需重建 — ss只
  // 影响内部hi-res RT)。幂等(先释放旧资源)。仅GL线程。
  bool buildSharedOut(int w, int h);
  // 渲染一帧直通共享块(无CPU像素): renderCore(w*ss,h*ss)→下采样/Copy→
  // 共享块ReleaseSync(1)。消费端持锁时AcquireSync(0)超时→跳帧返回false
  // (丢帧无害, 显示保留旧画面)。outIdx=本帧写入块索引(0/1)。
  bool drawFrameShared(const float* skinTable, int matrixCount,
                       const OrbitCamera& cam, const PbrParams& p,
                       uint32_t clearColorArgb, int outW, int outH, int ss,
                       RenderStats* stats, int* outIdx);
  // 共享块i的KMT共享句柄(消费侧OpenSharedResource用); 0=未建。仅GL线程。
  void* sharedOutHandle(int i) const;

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

} // namespace gpuscene
