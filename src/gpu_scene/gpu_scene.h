#pragma once
// ============================================================================
// gpu_scene.h — GPU场景离屏渲染（缩略图/model.render RPC 出像素专用）
//
// #2343: 3D模型查看器显示已完全迁移粒子系统静态mesh域架构
// (fbx_player.cpp: register_type+mesh注入+atlas贴图+钉住粒子+
//  vs/fs_particle_mesh管线), 原查看器主设备直渲显示路径
// (setMainDevice/renderMain/mainOut SRV adopt直通)已删除。
// 本模块仅保留worker设备+staging回读的离屏出像素路径。
//
// 线程模型:
//   - ensureService/servicePost/servicePostWait: 任意线程
//   - SceneGpu 全部方法: 仅worker线程 (经 servicePost 投递)
// ============================================================================
#include <cstdint>
#include <functional>
#include <vector>

// #2772: 实例绘制API的DX11前置声明(接口=struct, 仅指针使用)
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
struct ID3D11Buffer;
struct ID3D11DepthStencilView;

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
  // ---- #2566: 模型IBL+方向光阴影 (追加字段, 旧调用方默认值=旧观感) ----
  int iblOn = 1;               // 天空激活时IBL环境镜面+辐照度(0=纯色环境=旧行为)
  float iblStrength = 1.0f;    // IBL强度倍率(1=标定默认, 与现状视觉接近)
  int shadowOn = 0;            // 1024²方向光阴影(默认关=零开销早退)
  float shadowStrength = 0.75f;// 阴影浓度0~1
  int sunFromWeather = 0;      // 1=光源方向取weather太阳方位/仰角(默认关)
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
  // glTF alphaMode 声明(fbx素材恒默认0): 0=无声明 1=BLEND 2=MASK
  int alphaMode = 0;
  float alphaMaskCutoff = 0.5f; // MASK声明cutoff(pass0/1硬切线)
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

  // #2055: 丢弃挂起的异步回读(prevOut将失效/输出尺寸将变时调用, 防悬空写
  // 与越界; 代价=丢一帧)。仅GL线程调用。
  void invalidatePendingReadback();

  void destroy();

  // (#2517) 改用主渲染设备(g_dx11)代替本模块专用worker设备。
  // WARP软件适配器上两个device并发会让WARP引擎互锁(实测: worker的drawFrame
  // 不返回、主线程present被拖死17s+), 故WARP查看器改为"主设备+主线程同步
  // 渲染"(单线程顺序执行, 零竞争)。调用方必须与主循环同线程。
  void useMainDevice(bool on = true);

  // ---- #2772: 粒子系统导入3D模型统一管线 — 粒子实例模式绘制 ----
  // vs/fs_scene_mesh.hlsl 粒子实例分支(uPbr3.w=1): 每实例=一个活粒子,
  // 顶点/材质/贴图与查看器路径共用; 绘入调用方当前绑定的RT(彩色模式)或
  // 调用方提供的阴影DSV(caster模式)。必须在主线程+主设备(useMainDevice)
  // 上下文调用(粒子渲染pass内)。
  // 帧常量b0镜像(与SceneFrameCB逐字段一致; 实例模式: camDir=(0,0,1),
  // pbr3.w=1, uVP不消费)
  struct FrameData {
    float vp[16];
    float camDir[3];
    float pad0;
    float light[4];
    float env[3];
    float pad1;
    float aniso[4];
    float norm[4];
    float pbr2[4];
    float pbr3[4];
    float lightVP[16];
    float ibl[4];
  };
  // 实例绘制常量b2镜像(与vs_scene_mesh.hlsl SceneInstanceCB逐字段一致)
  struct InstCB {
    int type;            // 场景模型粒子类型id
    int variant;         // 本draw变体号(VS按texIdx-base过滤实例)
    int texBase;         // 类型贴图槽基址(-1=无域)
    int emCount;         // 发射器表条目数
    float screenW;       // 逻辑屏幕宽(数据域px)
    float screenH;       // 逻辑屏幕高(screenScale=H/1080基准)
    float camDist;       // cameraDist=max(worldH,screenH)*2(vs_particle_mesh同式)
    float scale;         // 静态: fitLength/世界X跨度; 蒙皮: 1(根已含归一化)
    float center[3];     // 静态: 世界AABB中心; 蒙皮: 0
    int skeletal;        // 1=蒙皮类型(骨调色板路径)
  };
  // 粒子系统侧外部资源(渲染pass的gpu_对象; SRV可为null=不绑定)
  struct InstanceExternal {
    ID3D11ShaderResourceView* instIdxSrv = nullptr;   // t5 meshIdx紧凑表
    ID3D11ShaderResourceView* instPoolSrv = nullptr;  // t6 粒子池float视图
    ID3D11ShaderResourceView* emittersSrv = nullptr;  // t7 发射器表
    ID3D11ShaderResourceView* boneSrv = nullptr;      // t38 骨骼调色板
    ID3D11Buffer* cbSkin = nullptr;                   // b3 uSkinInfo
    ID3D11ShaderResourceView* envRadSrv = nullptr;    // t45 IBL天空(可null)
    ID3D11ShaderResourceView* shadowSrv = nullptr;    // t46 阴影深度(可null)
  };
  // 绘制: subs=本变体的子网格索引表(drawOrder序; 透明子网格自动pass1/2,
  // 不透明pass0写深); instanceCount=实例数(含哨兵pad); casterDsv非null=
  // 阴影深度pass(uPass=3, 1024²视口, 无PS, 输入shadowSrv无关)。返回false=
  // 程序/状态不可用。彩色模式不改OM绑定与viewport(调用方预先设好RT+深度)。
  bool drawInstances(ID3D11DeviceContext* ctx, const FrameData& b0,
                     const InstCB& b2, const InstanceExternal& ext,
                     const int* subs, int nSub, int instanceCount,
                     ID3D11DepthStencilView* casterDsv);

  // build后子网格总数(变体→索引表由构建侧记录; drawOrder在build内不再变动)
  int submeshCount() const;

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
