#pragma once
// ============================================================================
// softbody_gpu.h — GPU 布料物理引擎 (DX11 Compute Shader)
//
// CPU PBD/Verlet 物理的 GPU compute shader 实现：
//   - 粒子位置/速度/约束 全部驻留GPU显存
//   - Compute shader 并行求解 PBD距离约束 (4色图着色)
//   - 顶点着色器直接从GPU位移缓冲读取，零CPU回读
//
// 性能：256×256=65536质点，GPU并行 < 0.3ms/帧
// ============================================================================
#include <cstdint>
#include <vector>

// d3dcommon.h: ID3DBlob完整声明(#2217 blob改造 — 裸前置声明与
// interface ID3DBlob : IUnknown 在特定include顺序下C2371冲突)
#include <d3dcommon.h>

// COM指针前向声明 — 必须在namespace sbgpu之外的
// 全局域(d3d11.h同名的完整定义兼容; 放namespace内会遮蔽全局COM类型)。
struct ID3D11ComputeShader;

namespace sbgpu {

// ---- GPU粒子数据 (上传到GPU的初始化数据) ----
struct GPUParticleInit {
  float px, py;       // 当前位置(物理空间, 米)
  float prevX, prevY; // 上一帧位置
  float restX, restY; // 静止位置
  float ndcX, ndcY;   // 原始NDC坐标
  float invMass;      // 逆质量(0=固定)
  float boundaryFade; // 边界衰减
  uint32_t curveMask; // 曲线归属(CPU侧; GPU未用)
  int32_t curveIdx;   // 所属曲线(-1=无; 仅rebuild烘焙用)
  // rebuild 时按线框烘焙到粒子, 运行时不再查曲线表
  float physSpringK;  // springK_eff
  float physDampRate; // zeta*omega (shader: exp(-rate*dt))
  float physGravity;  // 重力
  float physActive;   // >0.5 使用烘焙参数, 否则用全局
};

// ---- GPU配置参数 (每帧更新) ----
struct GPUPhysicsParams {
  float dt2;         // dt² (子步)
  float damping;     // Verlet速度保留因子
  float gravity;     // 重力(m/s²)
  float springK;     // 弹簧刚度
  float stiffness;   // PBD刚度修正
  float dragInf;     // 拖拽惯性系数
  float imageVelX;   // 图片拖拽速度X
  float imageVelY;   // 图片拖拽速度Y
  float domeHeight;  // 穹顶高度
  float invScale;    // 1/sbScale
  int gridDiv;       // 网格细分数
  int physDiv;       // 物理网格细分数(全图模式)
  int substeps;      // 物理子步数
  int iterations;    // PBD迭代次数
  int fullMeshMode;  // 1=全图布料模式
  int particleCount; // 活跃质点数
  // GPU端交互参数 (每帧由CPU设置, Verlet CS直接读取)
  int interactType; // 0=无, 1=pokeDepth(径向冲量), 2=drag(拖拽), 3=poke(戳刺)
  float interactU;  // 交互位置U(归一化0~1)
  float interactV;  // 交互位置V(归一化0~1)
  float interactStrength; // 冲量强度(米)
  float interactRadius;   // 影响半径(归一化)
  float interactTargetX;  // drag目标X(物理空间米)
  float interactTargetY;  // drag目标Y(物理空间米)
  float interactDragStr;  // drag力度系数
  float curveSpringK;     // 混合模式: 曲线内弹簧刚度(sbSpringK*sbStiffness)
  float curveGravity;     // 混合模式: 曲线内重力
  float curveDamping;     // 混合模式: 曲线内阻尼因子
  int domeCount;          // 穹顶曲线数量(0=无穹顶)
  float maxStretchSB;     // 布料最大拉伸倍率(restLen * 此值)
  float maxStretchCloth;  // 全图布料最大拉伸倍率
  float imgAspect;        // 图像长宽比(width/height), 用于冲击区域圆形修正
  float curveStiffness;   // 混合模式: 曲线内PBD刚度(sbStiffness)
  int clothRigid;         // 1=全图布料刚性模式(跳过物理, 直接输出rest位置)
  // 微风力 (每帧由CPU设置, 仅在windActive=1时施加)
  float windForceX; // 微风力X方向(牛顿, 每物理子步施加为加速度 F*invMass)
  float windForceY; // 微风力Y方向(牛顿)
  float windActive; // 1=本帧施加微风力, 0=不施加
  // 微风波纹参数 (正弦波纹: 力度随位置+时间变化)
  float windWavelength; // 波纹波长(米): 正弦波空间周期
  float windFrequency;  // 波纹频率(Hz): 时间变化速度
  float windTime;       // 当前波纹时间(秒, 累积)
  float windClothBoost; // 声浪对全图布料的力度倍率(不影响曲线柔体)
  float windAffectsCloth; // 1=风力作用于全图布料粒子(声浪模式), 0=仅作用于曲线柔体(微风模式)
  // 布料专用风力 (气动方向, 仅作用于布料粒子, 不影响曲线柔体)
  float windClothForceX;  // 布料风力X(仅布料粒子)
  float windClothForceY;  // 布料风力Y(仅布料粒子)
  float windClothActive;  // 1=布料风力激活
  float dt;               // 物理子步时长(秒), 用于粒子烘焙 dampRate
};

// ---- GPU引擎状态 ----
struct GPUState {
  bool initialized = false;
  bool active = false;
  int gridDiv = 0;
  int physDiv = 0;
  int particleCount = 0;
  std::vector<GPUParticleInit> particles;
};

extern GPUState g_gpuState;

/// 初始化GPU物理引擎（创建缓冲区、编译shader）
/// 在DX11后端init之后调用
bool initGPU();

/// 仅预编译 softbody HLSL → 磁盘 shader cache（无需 D3D 设备）。返回成功数。
int precompileShaders();

/// 热重载 — 重编全部CS(缓冲保留); 失败保留旧shader。主线程调用。
bool reloadShadersGPU();

// 后台编译/主线程换装拆分 (热重载中心异步执行)。
// #2217/#2228铁律: **blob形态** — 后台线程纯D3DCompile产blob零设备
// Create\*调用(Create*Shader与主线程Present并发在NVIDIA驱动有崩溃
// 路径, 实锤nvwgf2umx驱动线程C0000005); blob→Create*Shader归主线程
// adoptShadersGPU。
struct SbShaderBuild {
  ID3DBlob *verlet = nullptr, *pbd = nullptr, *render = nullptr,
           *renderBilinear = nullptr, *bindRigidAccum = nullptr,
           *bindRigidApply = nullptr;
  void release();
};
/// 任意线程: **纯D3DCompile产blob**(零设备Create*); 失败返回false(产物自清)。
bool compileShadersGPUBg(SbShaderBuild &b);
/// 主线程: 换装 (blob→Create*Shader+swap; 失败/不完整产物自清, 保留旧shader)。
void adoptShadersGPU(SbShaderBuild &b);

/// 上传粒子数据到GPU（rebuild时调用）
void uploadParticles(const GPUParticleInit *particles, int count, int gridDiv,
                     int physDiv, bool fullMeshMode);

/// 上传穹顶z数据(预计算, rebuild时调用一次)
/// domeZ: 每个粒子的z高度, count=粒子数
void uploadDomeZ(const float *domeZ, int count);

/// 上传穹顶曲线数据（rebuild时调用）
/// 每条= centerXY + radiusXY, 数量无固定上限
void uploadDomeData(const float *domeData, int domeCount);

/// 上传约束数据 + 贪心图着色（rebuild时调用）
void uploadConstraints(const int *conP0, const int *conP1, const float *conRest,
                       int conCount);

/// GPU物理步进（每帧调用，替代CPU update）
void stepPhysics(const GPUPhysicsParams &params);

/// 清理GPU资源
void shutdownGPU();

/// 检查GPU物理是否可用
bool isAvailable();

/// 回读渲染位置到CPU (用于填充vertexBuffer上传到VBO)
/// outXyz: 每个渲染顶点的 [x,y,z] 三元组, count=gridDiv²
/// 返回 true 表示成功
bool readbackPositions(float *outXyz, int maxCount, int startIdx = 0);

/// Debug: read back raw physics particle positions (px, py, boundaryFade, invMass)
bool readbackParticles(float *outXYZW, int maxCount);

/// 获取GPU渲染位置缓冲的SRV (供VS直接读取, 零CPU回读)
/// 返回 void* 指针 (DX11为ID3D11ShaderResourceView*)
void *getRenderSRV();

/// (#2361四方格根治) deform绑定守卫: CS链就绪+Render至少真实dispatch过一次
/// +buffer容量覆盖needCount顶点。false=绑定侧必须解绑deform(VS退化用mesh
/// 平坦顶点) — 防VS读未写/越界buffer的垃圾顶点位移(图片裂块)。
bool renderBufferReady(int needCount);

/// 增量更新多个粒子的位置到GPU (poke/drag后调用)
/// particles: 粒子数组(读取最新CPU值), indices: 受影响的粒子索引, count: 数量
void updateParticlesGPU(const struct GPUParticleInit *particles,
                        const int *indices, int count);

} // namespace sbgpu
