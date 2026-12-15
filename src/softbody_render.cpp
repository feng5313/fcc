// ============================================================================
// softbody_render.cpp — 布料物理集成层 (纯GPU Compute Shader)
//
// 架构:
//   1. checkSoftBodyRebuild: CPU构建粒子/约束 → 上传到GPU (仅rebuild时)
//   2. updateSoftBody: GPU compute shader物理步进 → 绑定deform SRV到VS
//   3. renderImage3D_Dynamic: VS直接从GPU位移缓冲读取顶点位置, 零CPU回读
//
// 所有物理计算在GPU上执行, CPU仅负责rebuild时的初始化数据构建
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS
#include "crt_safe.h"
#include "rand_util.h"
#include "softbody_render.h"
#include "config.h"
#include "curve.h"
#include "log.h"
#include "wake_registry.h"   // 序14: GPU就绪沿唤醒启动等待
#include "render_backend.h"
#include "renderer.h"
#include "softbody.h"
#include "viewer.h"
#include "texture_cache.h" // textureCacheAlive (#2825 悬垂纹理门禁)
#include "settings_ui.h" // isCurvePhysicsOpen
#include "i18n.h"
#include "ui_theme.h"    // uiPx 面板自适应字号缩放

#include "softbody_gpu.h"
#include "fx_curve_mask.h"
#include "dyn_mode.h"          // (#3443) 静态/节能档布料物理冻结
#include "viewer_access.h"     // (#3443) vacc::isDragging — 交互期不冻结
#include "main_dispatch.h"   // fcc::mainThreadPost (#2217: initGPU设备Create*归主线程)
// 快速渲染模式标志 (dx11_context.cpp)
extern bool g_fastRenderMode;
#include "self_installer.h"  // g_installerMode (#11319 安装/分享版延迟布料预热)
#include "share_program.h"   // fxGenBegin/End (#11319 busy"正在生成特效")

#include "platform_time.h"
#include "plugins/plugin_host.h"
#include "particle/particle_system.h" // hasExternalWindConsumers(微风源判定)

#include "imgui.h"
#include "panel_snap.h"   // psnap 统一面板吸附管理器 (#2603)
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <pdh.h>
#endif

#include "dx11_context.h"
#include "adaptive_quality.h" // effectsDisabled(): 特效级别=无时布料/柔体旁路
#include <dxgi1_4.h>

// ============================================================================
// 配置快照
// ============================================================================
struct SBConfigSnapshot {
  float sbScale, sbMass, sbDamping, sbGravity, sbDragInfluence;
  float sbStiffness, sbSpringK, sbInitialImpulse, sbPokeStrength, sbDomeHeight;
  float shadowBlur, shadowSpread;
  float sbClothMass, sbClothDamping, sbClothSpringK, sbClothStiffness;
  float sbClothDragInfluence, sbClothInitialImpulse;
  float sbClothRmbDragBreak, sbClothRmbDragRadius, sbClothRmbDragStrength;
  float sbClothRmbImpulse, sbClothRmbImpulseRadius;
  int sbMeshDivisions, sbIterations, sbCollisionIterations,
      sbClothMeshDivisions;
  bool sbEnabled, clothEnabled;

  bool operator==(const SBConfigSnapshot &o) const {
    return sbScale == o.sbScale && sbMass == o.sbMass &&
           sbDamping == o.sbDamping && sbGravity == o.sbGravity &&
           sbDragInfluence == o.sbDragInfluence &&
           sbStiffness == o.sbStiffness && sbSpringK == o.sbSpringK &&
           sbInitialImpulse == o.sbInitialImpulse &&
           sbPokeStrength == o.sbPokeStrength &&
           sbDomeHeight == o.sbDomeHeight && shadowBlur == o.shadowBlur &&
           shadowSpread == o.shadowSpread && sbClothMass == o.sbClothMass &&
           sbClothDamping == o.sbClothDamping &&
           sbClothSpringK == o.sbClothSpringK &&
           sbClothStiffness == o.sbClothStiffness &&
           sbClothDragInfluence == o.sbClothDragInfluence &&
           sbClothInitialImpulse == o.sbClothInitialImpulse &&
           sbClothRmbDragBreak == o.sbClothRmbDragBreak &&
           sbClothRmbDragRadius == o.sbClothRmbDragRadius &&
           sbClothRmbDragStrength == o.sbClothRmbDragStrength &&
           sbClothRmbImpulse == o.sbClothRmbImpulse &&
           sbClothRmbImpulseRadius == o.sbClothRmbImpulseRadius &&
           sbMeshDivisions == o.sbMeshDivisions &&
           sbIterations == o.sbIterations &&
           sbCollisionIterations == o.sbCollisionIterations &&
           sbClothMeshDivisions == o.sbClothMeshDivisions &&
           sbEnabled == o.sbEnabled && clothEnabled == o.clothEnabled;
  }
};

static SBConfigSnapshot snapshotConfig() {
  return {g_config.sbScale,
          g_config.sbMass,
          g_config.sbDamping,
          g_config.sbGravity,
          g_config.sbDragInfluence,
          g_config.sbStiffness,
          g_config.sbSpringK,
          g_config.sbInitialImpulse,
          g_config.sbPokeStrength,
          g_config.sbDomeHeight,
          g_config.shadowBlur,
          g_config.shadowSpread,
          g_config.sbClothMass,
          g_config.sbClothDamping,
          g_config.sbClothSpringK,
          g_config.sbClothStiffness,
          g_config.sbClothDragInfluence,
          g_config.sbClothInitialImpulse,
          g_config.sbClothRmbDragBreak,
          g_config.sbClothRmbDragRadius,
          g_config.sbClothRmbDragStrength,
          g_config.sbClothRmbImpulse,
          g_config.sbClothRmbImpulseRadius,
          g_config.sbMeshDivisions,
          g_config.sbIterations,
          g_config.sbCollisionIterations,
          g_config.sbClothMeshDivisions,
          g_config.sbEnabled,
          g_config.clothEnabled};
}

// ============================================================================
// 内部状态
// ============================================================================
namespace {
bool s_initialized = false;
float s_prevOffX = 0, s_prevOffY = 0;
size_t s_lastCurveCount = (size_t)-1;
size_t s_lastBindCount = (size_t)-1;
std::string s_lastImage;
int s_meshDiv = 0;
float s_smoothVelX = 0, s_smoothVelY = 0;
ImTextureID s_lastTextureId = 0;
SBConfigSnapshot s_lastConfig = {};
bool s_configInitialized = false;

// 微风(Wind)运行时状态
bool s_windRuntimeEnabled = true; // 运行时开关(从config初始化, W键切换)
bool s_windConfigLoaded = false;  // 首次从config加载标记
double s_windNextTime = 0.0;      // 下次微风触发时间(秒)
double s_windStartTime = 0.0;     // 当前微风开始时间(秒)
double s_windEndTime = 0.0;       // 当前微风结束时间(秒)
float s_windForceX = 0;           // 微风目标力X(牛顿, 世界X=右)
float s_windForceZ = 0;           // 微风目标力Z(牛顿, 世界Z=画面深处 #11549)
bool s_windActive = false;        // 当前微风是否正在施加
// 柔体最终合成风力全局镜像 (微风+直接风, 已含sin包络; 供挂饰GPU摆动统一取力)
float g_sbFinalWindX = 0.0f;
float g_sbFinalWindY = 0.0f;
// 微风enveloped力 (供粒子系统叠加使用)
float s_breezeForceX = 0;        // 当前enveloped微风力X (含sin(π·t)包络)
float s_breezeForceZ = 0;        // 当前enveloped微风力Z (#11549 3D风向)
float s_steadyForceX = 0;        // 恒定风分量X (#2518R3 涟漪专用导出)
float s_steadyForceZ = 0;        // 恒定风分量Z (#2518R3)

// 直接风力覆盖 (插件声浪系统): 优先于微风随机触发
// (#3296/refine3 项9b) 插件/音频线程经 setDirectWind/setClothWind 多字段
// 非原子写 vs 渲染线程并发读 → 快照原子交换(shared_ptr 发布, 读方帧内
// 局部持引用取一致视图)
struct DirectWindState {
    bool active = false;   // 是否启用直接风力
    float forceX = 0;      // 直接风力X(牛顿)
    float forceZ = 0;      // 直接风力Z(牛顿, 画面深处 #11550)
    float wavelength = 0;  // 直接风力波纹波长 (0=使用微风默认)
    float frequency = 0;   // 直接风力波纹频率 (0=使用微风默认)
};
struct ClothWindState {
    bool active = false;   // 布料专用风力 (插件声浪系统气动方向): 仅作用于布料粒子
    float forceX = 0;
    float forceZ = 0;
};
static std::mutex g_windWriteMx;
static std::shared_ptr<const DirectWindState> s_directWind =
    std::make_shared<const DirectWindState>();
static std::shared_ptr<const ClothWindState> s_clothWind =
    std::make_shared<const ClothWindState>();

// 布料强制覆盖 (插件声浪系统): 即使 clothEnabled=false 也启用全图布料
bool s_clothOverride = false;
bool s_prevClothOverride = false; // 用于检测变化触发rebuild
// 布料强制禁用 (插件声浪系统): 即使 clothEnabled=true 也禁用全图布料
// 用于有线框时声浪 idleMult=0 → 冻结外层布料粒子
bool s_clothForceDisable = false;

// --always-clothes: 严格全图布料; 禁止 force-disable / 禁止平面图抢先显示
bool s_alwaysClothes = false;
bool s_prevClothForceDisable = false;

std::atomic<bool> s_useGPU{false};  // 原子: 后台线程initGPU完成后设true
bool s_gpuUploaded = false;
bool s_gpuActive = false; // GPU物理是否在本帧活跃
// 命令行 --cpu: 强制使用 CPU 物理路径 (跳过 GPU init/upload/step)
bool s_forceCPU = false;
std::atomic<uint64_t> s_cpuPhysSteps{0};
std::atomic<uint64_t> s_gpuPhysSteps{0};

// 异步rebuild状态
std::atomic<bool> s_rebuildRunning{false}; // 后台线程正在执行
std::atomic<bool> s_rebuildPending{false}; // 旧线程仍在跑时，标记需要再启一次
std::atomic<uint64_t> s_rebuildGen{0};     // 世代号: 递增则废弃进行中的异步结果
std::mutex s_rebuildMutex;                 // 仅保护g_softbody短时交换/同步写入
std::atomic<bool> s_rebuildResultReady{false}; // 后台完成，等待主线程GPU上传
// 当前画面仍依赖进行中的hybrid异步结果时为true。
// 切到纯布料/清空时会清掉，即使旧线程还在算scratch也不阻塞物理。
bool s_awaitingAsyncRebuild = false;
// 修复D: 封面切换后连续清除deform buffer的帧计数器
// needRebuild后异步rebuild需要数帧完成，期间deform buffer必须保持null
// 防止旧的GPU物理输出（bufRender中残留上一封面的变形顶点）被VS读取导致乱模
int s_deformClearCountdown = 0;           // >0: 保持deform buffer清除
} // namespace

void setForceCPUSoftBody(bool enabled) {
  s_forceCPU = enabled;
}

bool isForceCPUSoftBody() {
  return s_forceCPU;
}

// GPU 预热线程体(启动预热与延迟 warmup 共用): precompile(纯D3DCompile
// 写磁盘缓存) + initGPU 投递主线程。分享模式包裹 fxGen busy 提示(#11319)。
static void softbodyGpuWarmupThread() {
  if (selfinst::g_shareMode) shareprog::fxGenBegin();
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
  sbgpu::precompileShaders();   // 纯D3DCompile写磁盘缓存(任意线程安全)
  fcc::mainThreadPost([]() {
    if (sbgpu::initGPU()) {
      s_useGPU.store(true, std::memory_order_release);
      wake::notify();   // 序14: GPU就绪沿唤醒启动等待循环
      dbgPrint("[布料渲染] GPU Compute Shader 模式 (主线程初始化完成)\n");
    } else {
      dbgPrint("[布料渲染] GPU初始化失败\n");
    }
  });
  if (selfinst::g_shareMode) shareprog::fxGenEnd();
}

void initSoftBodyRender() {
  if (s_initialized)
    return;
  // srand已在main()入口通过高精度时间种子初始化，此处不再重复
  if (s_forceCPU) {
    s_initialized = true;
    dbgPrint("[布料渲染] CPU模式 (--cpu 强制)\n");
    return;
  }
  // (#11319风主令) 安装/分享程序版: 不无脑预热布料 shader — 延迟到
  // sidecar 解析确认内容含布料特效再生成(warmupSoftBodyIfDeferred,
  // 与出图并行不卡启动); 开发/已安装版保持启动即后台预热。
  if (selfinst::g_installerMode) {
    dbgPrint("[布料渲染] 安装/分享程序版: 布料预热延迟(内容含布料特效时生成)\n");
    return;   // 不置 s_initialized — warmup 时再启动
  }
  s_initialized = true;
  // 异步初始化GPU：后台线程只做纯D3DCompile预热磁盘缓存(#2217/#2228
  // 铁律: Create*Shader与主线程Present并发在NVIDIA驱动有崩溃路径,
  // 实锤nvwgf2umx驱动线程C0000005 — 旧版后台initGPU在init线程
  // compileCS含CreateComputeShader=崩溃路径), 设备对象创建(initGPU:
  // Create*Shader×6+常量/结构化缓冲)投递主线程执行 — 主循环mainThreadPump
  // 泵到即建(磁盘缓存已热, 毫秒级); 就绪前物理效果不可用, 图片直接显示
  // (与旧版"GPU就绪前不可用"语义一致)。
  // #2233: ①线程优先级 BELOW_NORMAL→NORMAL — 启动风暴(粒子init线程
  // ABOVE_NORMAL+预加载8线程+字体扫描并发)下被饿1.4s, 出图等待物理从
  // 历史~30ms恶化到必超时500ms的根因; ②本函数已提前到main入口tStart后
  // 调用(与D3D设备创建1.4s窗口并行, precompileShaders纯D3DCompile无
  // 设备/无shaderMgr依赖), 启动等待循环泵mainThreadPump执行initGPU。
  std::thread(softbodyGpuWarmupThread).detach();
}

void warmupSoftBodyIfDeferred() {
  if (s_initialized || s_forceCPU || !selfinst::g_installerMode)
    return;   // 已启动 / CPU 模式 / 开发版(initSoftBodyRender 已预热)
  s_initialized = true;
  dbgPrint("[布料渲染] 延迟预热启动 (内容含布料特效)\n");
  std::thread(softbodyGpuWarmupThread).detach();
}

bool isSoftBodyGPUReady() {
  if (s_forceCPU) return true;
  return s_useGPU.load(std::memory_order_acquire);
}

void kickFirstFramePhysics() {
  if (!isSoftBodyGPUReady()) {
    dbgPrint("[物理预初始化] kick 跳过: GPU未就绪\n");
    return;
  }
  float physDt = 1.0f / (float)g_config.physicsFps;
  double t0 = platformGetTime();
  // 触发 hybrid 异步 rebuild / 同步 cloth rebuild；不在此等待
  updateSoftBody(physDt);
  dbgPrint("[物理预初始化] kick: %.1fms running=%d awaiting=%d gpuActive=%d\n",
           (platformGetTime() - t0) * 1000.0,
           (int)s_rebuildRunning.load(std::memory_order_acquire),
           (int)s_awaitingAsyncRebuild, (int)s_gpuActive);
}

static int s_suppressTexRebuildFrames = 0;
void suppressTextureRebuildFrames(int frames) {
  s_suppressTexRebuildFrames = frames > 0 ? frames : 0;
}

// hi-res 升级等"同图分辨率变化"场景: 同步 s_lastTextureId 但跳过 rebuild + impulse
static bool s_textureContentOnlySwap = false;
void noteTextureContentOnlySwap() {
  s_textureContentOnlySwap = true;
}

void syncLastTextureId() {
  s_lastTextureId = g_viewer.textureId;
}

// 程序化修改线框后强制下帧 rebuild — s_lastCurveCount 置为不可能值,
// 下帧 curCount 比对必然不等 → needRebuild。见 softbody_render.h 注释。
void noteCurvesExternallyModified() {
  s_lastCurveCount = (size_t)-1;
}

bool prepareFirstFramePhysics() {
  // GPU 未就绪则短等, 禁止直接 return 导致首显无物理
  // #2233: 等待中泵 mainThreadPump — #2217 起 initGPU 投递主线程执行,
  // 无泵等待=自锁死等(旧版实测500ms白等); 泵后 precompile 完成即
  // initGPU(磁盘缓存热, 毫秒级) → 等待实付≈物理初始化时间。
  {
    double t0 = platformGetTime();
    while (!isSoftBodyGPUReady()) {
      fcc::mainThreadPump();
      if (platformGetTime() - t0 > 0.5) {
        dbgPrint("[物理预初始化] GPU未就绪, 跳过\n");
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  float physDt = 1.0f / (float)g_config.physicsFps;
  double tPrep = platformGetTime();

  // 1. 若尚未 kick，在此触发 rebuild
  if (!s_rebuildRunning.load(std::memory_order_acquire) &&
      !s_gpuActive && !s_awaitingAsyncRebuild) {
    updateSoftBody(physDt);
  }

  // 2. 等待异步rebuild (GPU已就绪路径, --cpu/泵等待后进入)
  if (s_rebuildRunning.load(std::memory_order_acquire)) {
    double tStart = platformGetTime();
    while (s_rebuildRunning.load(std::memory_order_acquire)) {
      if (platformGetTime() - tStart > 2.0) {
        dbgPrint("[物理预初始化] rebuild等待超时\n");
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    dbgPrint("[物理预初始化] 等待rebuild: %.1fms\n",
             (platformGetTime() - tStart) * 1000);
  }

  // 3. 清除deform countdown
  s_deformClearCountdown = 0;

  // 4. 处理rebuild结果+上传GPU+首次物理步进
  double tStep = platformGetTime();
  updateSoftBody(physDt);
  bool ready = s_gpuActive;
  dbgPrint("[物理预初始化] 收尾步进: %.1fms gpuActive=%d 总计: %.1fms\n",
           (platformGetTime() - tStep) * 1000.0, (int)ready,
           (platformGetTime() - tPrep) * 1000.0);
  return ready;
}

// ============================================================================
// GPU上传 (rebuild时)
// ============================================================================
static void uploadToGPU() {
  // 读全容器→入口持sb(调用点均持s_rebuildMutex: 消费者段/安全网 — 锁序 ✓)
  std::lock_guard<std::recursive_mutex> sbLk(g_sbDataMutex);
  if (s_forceCPU)
    return;
  if (!s_useGPU.load(std::memory_order_acquire) || !g_softbody.active)
    return;

  int count = g_softbody.particleCount;
  if (count <= 0 || count > 1000000)
    return;

  std::vector<sbgpu::GPUParticleInit> gp(count);
  for (int i = 0; i < count; i++) {
    auto &p = g_softbody.particles[i];
    gp[i].px = p.px;
    gp[i].py = p.py;
    gp[i].prevX = p.prevX;
    gp[i].prevY = p.prevY;
    gp[i].restX = p.restX;
    gp[i].restY = p.restY;
    gp[i].ndcX = p.ndcX;
    gp[i].ndcY = p.ndcY;
    // 混合模式: 曲线外粒子boundaryFade设负值标记(GPU shader用符号区分)
    float bf = p.boundaryFade;
    float invMass = p.invMass;
    if (g_softbody.hybridMode && p.curveIdx < 0)
      bf = -bf; // 全图布料粒子: 负值
    // clothEnabled=false: 全图布料粒子固定(invMass=0), Verlet跳过,
    // 全图布料零形变 PBD中: 全图布料-全图布料约束两端都fixed→跳过;
    // 全图布料-布料约束保留→布料边界锚定 保持bf负值标记,
    // PBD混合模式判断(pa.z<0)正常工作
    // s_clothOverride: 声浪系统要求强制启用全图布料
    // s_clothForceDisable: 声浪系统要求强制禁用全图布料(有线框时idleMult=0)
    // (#3444) 静态/节能档: 动态模式门控禁用全图布料(粒子固定, s_alwaysClothes豁免)
    if (((!g_config.clothEnabled && !s_clothOverride) || s_clothForceDisable ||
         (dynmode::clothGated() && !s_alwaysClothes)) && p.curveIdx < 0)
      invMass = 0.0f;
    gp[i].invMass = invMass;
    gp[i].boundaryFade = bf;
    gp[i].curveMask = (!p.curveMask.w.empty()) ? (uint32_t)(p.curveMask.w[0] & 0xffffffffu) : 0u;
    gp[i].curveIdx = p.curveIdx;
    // 直接复用 CPU rebuild 已烘焙的粒子物理参数
    // physActive: >0.5 曲线物理; >=10 人脸/静物绑定区(10+regionId); 否则全局
    gp[i].physSpringK = p.physSpringK;
    gp[i].physDampRate = p.physDampRate;
    gp[i].physGravity = p.physGravity;
    if (p.bindRegionId >= 0)
      gp[i].physActive = 10.0f + (float)p.bindRegionId;
    else
      gp[i].physActive = (p.physActive > 0.5f) ? 1.0f : -1.0f;
  }

  int physDiv = g_softbody.fullMeshMode ? g_softbody.physDiv : s_meshDiv;
  sbgpu::uploadParticles(gp.data(), count, s_meshDiv, physDiv,
                         g_softbody.fullMeshMode);

  int conCount = (int)g_softbody.constraints.size();
  if (conCount > 0) {
    std::vector<int> cp0(conCount), cp1(conCount);
    std::vector<float> crest(conCount);
    for (int i = 0; i < conCount; i++) {
      cp0[i] = g_softbody.constraints[i].p0;
      cp1[i] = g_softbody.constraints[i].p1;
      crest[i] = g_softbody.constraints[i].restLength;
    }
    sbgpu::uploadConstraints(cp0.data(), cp1.data(), crest.data(), conCount);
  }

  // 上传预计算的domeZ (rebuild时CPU算好, GPU Render shader直接读取)
  std::vector<float> domeZ(g_softbody.particleCount, 0.0f);
  for (int i = 0; i < g_softbody.particleCount; i++)
    domeZ[i] = g_softbody.particles[i].domeZ;
  sbgpu::uploadDomeZ(domeZ.data(), g_softbody.particleCount);

  s_gpuUploaded = true;
}

// ============================================================================
// GPU端交互参数 (替代CPU poke/drag + 全量同步)
// ============================================================================
static int s_interactType = 0;
static float s_interactU = 0, s_interactV = 0;
static float s_interactStrength = 0, s_interactRadius = 0;
static float s_interactTargetX = 0, s_interactTargetY = 0;
static float s_interactDragStr = 0;

void setGPUInteraction(int type, float u, float v, float strength, float radius,
                       float targetX, float targetY, float dragStr) {
  s_interactType = type;
  s_interactU = u;
  s_interactV = v;
  s_interactStrength = strength;
  s_interactRadius = radius;
  s_interactTargetX = targetX;
  s_interactTargetY = targetY;
  s_interactDragStr = dragStr;
}

void clearGPUInteraction() { s_interactType = 0; }

// ============================================================================
// checkSoftBodyRebuild
// ============================================================================
bool checkSoftBodyRebuild() {
  if (!s_initialized)
    initSoftBodyRender();

  // 快速渲染模式(无GPU/VM) — 禁用布料/柔体(软光栅跑不动物理管线)。
  // 例外: --always-clothes 显式要求布料(尊重用户命令行, 虽然会很卡)。
  // (#2361) fastRenderBypass=仅旁路档; 用户授权档(低/中/高)跑完整管线(慢=代价)。
  // 清空活动状态+解绑deform buffer → updateSoftBody 主路径因 !active 早退,
  // renderer 用quad网格平面显示, 切图时无rebuild开销。
  {
    static bool s_fastCleared = false;
    if (aq::fastRenderBypass() && !s_alwaysClothes) {
      if (!s_fastCleared) {
        s_fastCleared = true;
        { // 容器写与异步move/lua worker互斥(单sb锁, 无嵌套)
          std::lock_guard<std::recursive_mutex> lk(g_sbDataMutex);
          g_softbody.clear();
          g_softbody.active = false;
        }
        s_gpuActive = false;
        if (render::g_backend)
          render::g_backend->setDeformBuffer(nullptr, 0);
        dbgPrint("[布料渲染] 快速渲染模式: 布料/柔体已禁用\n");
      }
      return false;
    }
  }
  // 特效级别=无 — 布料/柔体全禁(与快速渲染模式同款旁路, 可逆)
  {
    static bool s_fxOffCleared = false;
    if (aq::effectsDisabled()) {
      if (!s_fxOffCleared) {
        s_fxOffCleared = true;
        { // 容器写与异步move/lua worker互斥(单sb锁, 无嵌套)
          std::lock_guard<std::recursive_mutex> lk(g_sbDataMutex);
          g_softbody.clear();
          g_softbody.active = false;
        }
        s_gpuActive = false;
        if (render::g_backend)
          render::g_backend->setDeformBuffer(nullptr, 0);
        dbgPrint("[布料渲染] 特效级别=无: 布料/柔体已禁用\n");
      }
      return false;
    } else if (s_fxOffCleared) {
      s_fxOffCleared = false; // 恢复: 下次正常 rebuild
      s_lastImage.clear();    // 强制图片级 rebuild 恢复物理
      // #2281 卡死根治: 仅清 s_lastImage 时 imgChanged=true 但同图
      // textureId 未变 → 落入下方 s_pendingImgChange 无限推迟(等同张图
      // 永等不到"新纹理")→布料永不重建→contentReady恒false→显示区hold
      // 冻结+全特效管线(海洋/天空/粒子泵)停摆, 仅曲线/配置变化可解。
      // 失效化 s_lastTextureId 使 textureChanged 同帧为真, 走完整rebuild
      // 立即恢复(纹理本就是当前图, 无错图冲击风险)。
      s_lastTextureId = 0;
    }
  }

  // sbEnabled只控制布料(曲线), 不控制全图布料
  // sbEnabled=false: 跳过曲线布料, 全图布料照常
  // 仅「布料」属性线框参与柔体；「人脸/静物」刚性跟随全图布料(内部不变形)
  const auto &curves = g_overlay.currentCurves();
  bool sbOn = g_config.sbEnabled;
  size_t curCount = sbOn ? countSoftbodyCurves(curves) : 0;
  size_t bindCount = countBindCurves(curves);
  bool imgChanged = g_overlay.currentImage != s_lastImage;
  // 切图但新纹理还没上传时 (pendingImagePath 非空), imgChanged 会先于 textureChanged.
  // 如果此刻 rebuild+impulse, 会基于旧纹理(A) 施加冲击 → "A 抖了" bug.
  // 用 s_pendingImgChange 推迟: imgChanged 但 textureId 没变时, 记住"图片已切, 等新纹理",
  // 不立即 rebuild; 等新纹理上传 (textureChanged) 时再一起 rebuild+impulse.
  static bool s_pendingImgChange = false;

  SBConfigSnapshot curConfig = snapshotConfig();
  if (!s_configInitialized) {
    s_lastConfig = curConfig;
    s_configInitialized = true;
  }
  bool configChanged = !(curConfig == s_lastConfig);
  if (configChanged)
    s_lastConfig = curConfig;

  // 缩放不触发 rebuild：粒子在 NDC/sbScale 空间，显示缩放由 MVP/viewScale
  // 处理。(若在缩放停稳 100ms 后全量 rebuild，主线程/GPU 尖峰会饿死
  // WASAPI，表现为音乐卡顿、噪音、听感加速。)

  // ── 音乐模式封面变更检测 ──
  // checkSoftBodyRebuild() 在 DX11 渲染之前运行，无法只靠 textureId 感知本帧
  // override 更新。用 displayOverrideVersion：
  //   版本变化 → 新封面 → 强制 rebuild（等同于 textureChanged）
  //   版本不变 → 相同封面（切歌）→ 抑制 imgChanged，避免不必要 rebuild
  bool musicOvrChanged = false;
  if (g_viewer.isMusic) {
    static uint64_t s_musicOvrVer = 0;
    static bool s_musicOvrInit = false;
    if (plugins().isDisplayOverridden()) {
      uint64_t curOvrVer = plugins().displayOverrideVersion();
      if (s_musicOvrInit && curOvrVer != s_musicOvrVer) {
        // 注释承诺的行为：版本变化必须触发 rebuild
        musicOvrChanged = true;
        dbgPrint("[音乐物理] override版本变化 → rebuild ver=%llu→%llu img='%s'\n",
                 (unsigned long long)s_musicOvrVer,
                 (unsigned long long)curOvrVer,
                 g_overlay.currentImage.c_str());
      } else if (s_musicOvrInit && curOvrVer == s_musicOvrVer && imgChanged) {
        // 版本不变 + imgChanged → 切歌相同封面，抑制
        dbgPrint("[音乐物理] 抑制imgChanged(相同封面): img='%s'\n",
                 g_overlay.currentImage.c_str());
        imgChanged = false;
        s_lastImage = g_overlay.currentImage;
      }
      s_musicOvrVer = curOvrVer;
    }
    s_musicOvrInit = true;
  }

  bool needRebuild = false;
  // imgChanged 触发 rebuild 的条件: 必须同时 textureChanged (新纹理已上传).
  // 否则记录 pending, 等新纹理到达时再 rebuild (避免对旧图施加冲击).
  bool imgChangedWithTex = imgChanged && (g_viewer.textureId != s_lastTextureId);
  if (imgChanged && !imgChangedWithTex) {
    // 图片已切但新纹理未上传: 标记 pending, 本帧不 rebuild
    s_pendingImgChange = true;
  }
  if (imgChangedWithTex) {
    s_pendingImgChange = false;  // 已连同纹理变化处理
  }
  if (curCount != s_lastCurveCount || bindCount != s_lastBindCount ||
      imgChangedWithTex || musicOvrChanged) {
    s_lastCurveCount = curCount;
    s_lastBindCount = bindCount;
    s_lastImage = g_overlay.currentImage;
    needRebuild = true;
  }
  if (configChanged)
    needRebuild = true;
  // cloth override/forceDisable 变化时触发rebuild
  if (s_clothOverride != s_prevClothOverride || s_clothForceDisable != s_prevClothForceDisable) {
    s_prevClothOverride = s_clothOverride;
    s_prevClothForceDisable = s_clothForceDisable;
    needRebuild = true;
  }
  // (#3444) 静态/节能档禁用全图动感: 门控态翻转(档位切换)触发rebuild —
  // 禁用时无曲线图走清空路径(平面图); 恢复时重建布料物理。s_alwaysClothes
  // (严格全图布料命令行)豁免, 与上方 fastRenderBypass/forceDisable 同款尊重语义。
  static bool s_prevDynClothGated = false;
  const bool dynClothGated = dynmode::clothGated() && !s_alwaysClothes;
  if (dynClothGated != s_prevDynClothGated) {
    s_prevDynClothGated = dynClothGated;
    needRebuild = true;
  }

  // 线框独立物理参数 / 物体属性变化检测
  {
    static std::string s_lastCurvePhysicsHash;
    std::string curHash;
    for (size_t ci = 0; ci < curves.size(); ci++) {
      const auto &ph = curves[ci].physics;
      char buf[128];
      snprintf(buf, sizeof(buf), "%d:%d:%.4f:%.4f:%.4f:%.4f|",
               (int)curves[ci].objectKind, ph.active ? 1 : 0, ph.massMult,
               ph.damping, ph.stiffness, ph.springK);
      curHash += buf;
    }
    if (curHash != s_lastCurvePhysicsHash) {
      s_lastCurvePhysicsHash = curHash;
      needRebuild = true;
    }
  }

  static double s_lastCurveChangeTime = 0;
  static bool s_curveWasDragging = false;
  bool curveDragging = g_overlay.isDraggingPoint || g_overlay.isDraggingCurve;
  if (curveDragging) {
    s_lastCurveChangeTime = g_viewer.currentTime;
    s_curveWasDragging = true;
  } else if (s_curveWasDragging) {
    if (g_viewer.currentTime - s_lastCurveChangeTime >= 0.3) {
      needRebuild = true;
      s_curveWasDragging = false;
    }
  }

  bool textureChanged = (g_viewer.textureId != s_lastTextureId);
  if (textureChanged) {
    if (s_textureContentOnlySwap) {
      // hi-res 升级: 同一张图分辨率变化. mesh UV 是归一化的, 无需 rebuild.
      // 同步 s_lastTextureId (允许渲染新纹理, 不 hold frame), 跳过 impulse (避免双重冲击).
      s_lastTextureId = g_viewer.textureId;
      s_textureContentOnlySwap = false;
      textureChanged = false;
      dbgPrint("[物理rebuild] 纹理内容替换(hi-res升级), 跳过rebuild+impulse\n");
    } else if (s_suppressTexRebuildFrames > 0 && !imgChanged) {
      // 出图后几帧: 插件/封面同步可能改 textureId, 若因此 rebuild 会拍平网格+异步重算 → 出图后卡顿
      // 注意: 绝不在这里同步 s_lastTextureId!
      // 如果同步了, isFullClothDisplayReady() 的"纹理-mesh 一致性门禁"会放行,
      // 导致用"新纹理 + 旧mesh(未基于新纹理rebuild)" 渲染 → UV 错位 → 单色闪.
      // 保留 s_lastTextureId 为旧值, 让门禁 hold 上一帧, 直到 suppress 结束后
      // 真正 rebuild (届时 s_lastTextureId 才同步为新值).
      textureChanged = false;
    } else {
      s_lastTextureId = g_viewer.textureId;
      needRebuild = true;
    }
  }
  if (s_suppressTexRebuildFrames > 0)
    s_suppressTexRebuildFrames--;

  if (needRebuild) {
    // 立即清除GPU deform buffer，防止异步rebuild期间VS着色器
    // 读取上一帧的物理变形数据导致乱模。
    // 上传的平坦VBO提供正确的静止顶点位置，deform buffer清除后
    // VS着色器会使用VBO位置而非旧的物理输出。
    if (s_gpuActive) {
      s_gpuActive = false;
      if (render::g_backend)
        render::g_backend->setDeformBuffer(nullptr, 0);
    }
    // 重置旧重建结果标记：防止后续 s_rebuildResultReady 检测
    // 将上次重建（已过时）的顶点缓冲上传覆盖刚写入的平坦VBO，
    // 导致渲染首帧使用错误顶点而乱模。
    s_rebuildResultReady.store(false, std::memory_order_release);
    s_gpuUploaded = true;
    // 倒计时：确保异步rebuild期间GPU bufRender（含旧封面变形数据）不被VS读取
    // 只在cd==0时设值；cd>0说明前一次rebuild保护期还在进行中，不重设
    // 修复: 快速切图时needRebuild反复触发, cd被反复重设导致永远不递减→布料卡死
    // cd=2: 异步rebuild通常1帧完成+upload，2帧保护足够防止旧变形数据闪烁
    if (s_deformClearCountdown == 0)
      s_deformClearCountdown = 2;

    // 初始冲量触发条件: 切图/首次加载, 或首次出现曲线(从全图布料→混合)
    static size_t s_prevCurveCount = 0;
    bool curveJustAdded = (curCount > 0 && s_prevCurveCount == 0);
    s_prevCurveCount = curCount;

    // 全图气动(idleMult)自动默认: 线框/水波特效/粒子状态首次变化时
    // 有柔体线框 或 水波特效(水面线框, #10446) 或 激活粒子效果 + 无持久化声浪设置 → idleMult=0
    //   (线框: 全图布料干扰柔体; 水波: 全图布料扰动与水波折射冲突;
    //    粒子: 粒子已有自身风力模型, 全图布料气动与粒子效果叠加易过曝)
    // 无线框/水波/粒子 + 无持久化声浪设置 → 音乐模式1.0 / 非音乐模式0.0 (
    //   非音乐模式全图气动默认关闭, 用户可在声浪面板手动开启并持久化)
    // --always-clothes: 禁止因线框/水波/粒子把全图布料效果关掉
    {
      auto awIt = g_overlay.imagePhysics.find(g_overlay.currentImage);
      bool hasAirwaveOverride =
          (awIt != g_overlay.imagePhysics.end() && awIt->second.airwaveActive);
      if (!hasAirwaveOverride) {
        // 组合状态跟踪: 曲线增删/水波特效增删/粒子激活增删统一驱动 (与setCurrentImage规则一致)
        bool fxPresent = hasSoftbodyCurves(curves) || hasWaterRippleEffect() ||
                         hasActiveParticleEffect();
        static bool s_prevFxPresent = false;
        bool fxJustAdded = fxPresent && !s_prevFxPresent;
        bool fxJustRemoved = !fxPresent && s_prevFxPresent;
        s_prevFxPresent = fxPresent;
        if (s_alwaysClothes) {
          if (g_config.airwaveIdleMult < 1.0f)
            g_config.airwaveIdleMult = 1.0f;
        } else if (fxJustAdded) {
          g_config.airwaveIdleMult = 0.0f;
          dbgPrint("[声浪#1673] 运行时默认: 线框/水波/粒子特效新增 → idleMult=0\n");
        } else if (fxJustRemoved) {
          // 线框/水波特效/粒子均已移除: 恢复模式默认值
          // (非音乐模式默认0=全图气动关, 音乐模式默认1)
          g_config.airwaveIdleMult = g_viewer.isMusic ? 1.0f : 0.0f;
          dbgPrint("[声浪#1673] 运行时默认: 线框/水波/粒子特效全部移除 → idleMult=%.2f\n",
                   g_config.airwaveIdleMult);
        }      }
    }

    bool impulseTrigger = imgChanged || textureChanged || curveJustAdded;

    // (#2345风主令) 启动首图不触发全图布料晃动 — 快速出图机制(WARP先行)
    // 下图已静态呈现于屏, 接管瞬间初始冲量晃动=视觉突兀不平滑;
    // 用户主动切图/纹理替换仍保留晃动特性。
    static bool s_bootFirstRebuild = true;
    if (s_bootFirstRebuild) {
        s_bootFirstRebuild = false;
        if (impulseTrigger) {
            impulseTrigger = false;
            dbgPrint("[物理rebuild] 启动首图: 跳过初始冲量(快速出图平滑衔接)\n");
        }
    }

    // 音乐模式默认不施加初始冲量，除非该封面有专有物理参数覆盖
    if (g_viewer.isMusic && impulseTrigger) {
      auto it = g_overlay.imagePhysics.find(g_overlay.currentImage);
      bool hasImagePhysics = (it != g_overlay.imagePhysics.end() && it->second.active);
      if (!hasImagePhysics)
        impulseTrigger = false;
    }

    g_softbody.applyImpulse = impulseTrigger;

    dbgPrint("[物理rebuild] imgChg=%d texChg=%d cfgChg=%d curveChg=%d "
             "impulse=%d pendingImg=%d imgChgWTex=%d texId=%p lastTex=%p img='%s'\n",
             (int)imgChanged, (int)textureChanged, (int)configChanged,
             (int)(curCount != s_lastCurveCount),
             (int)g_softbody.applyImpulse, (int)s_pendingImgChange,
             (int)imgChangedWithTex,
             g_viewer.textureId, s_lastTextureId,
             g_overlay.currentImage.c_str());

    if (render::g_backend && g_mesh != render::INVALID_MESH)
      s_meshDiv = render::g_backend->getMeshDivisions(g_mesh);
    // 特效级别降/恢复的柔体渲染网格密度 pending 消费
    // (setMode 早于渲染后端初始化时 meshHook 无效 → aq 记 pending;
    //  此处发现 g_mesh 密度≠pending → 重建并清 pending)
    {
      int wantDiv = aq::pendingSbMeshDiv();
      if (wantDiv > 0 && render::g_backend && g_mesh != render::INVALID_MESH &&
          s_meshDiv != wantDiv) {
        render::MeshHandle nm = render::g_backend->createMeshDiv(wantDiv);
        if (nm != render::INVALID_MESH) {
          render::MeshHandle old = g_mesh;
          g_mesh = nm;
          render::g_backend->destroyMesh(old);
          s_meshDiv = wantDiv;
          dbgPrint("[自适应画质] 渲染网格重建(pending): div=%d\n", s_meshDiv);
        }
        aq::clearPendingSbMeshDiv();
      }
    }
    if (s_meshDiv < 16)
      s_meshDiv = g_config.sbMeshDivisions;

    bool hasCurves = curCount > 0;
    // 纹理就绪: 音乐封面 override 像素已在 plugins().update 写入，
    // 但 DX11 纹理可能要到本帧后半才上传。不能因 textureId==0 误判为无图。
    bool texReady = (g_viewer.textureId != 0);
    if (!texReady && g_viewer.isMusic && plugins().isDisplayOverridden())
      texReady = true;
    // clothActive: 全图布料是否参与仿真（可被声浪 idleMult=0 强制关掉）
    // 注意: 关掉全图布料 ≠ 关掉柔体。有线框时仍应走 hybrid，由 uploadToGPU
    // 把曲线外粒子 invMass 置 0，曲线内柔体继续动。
    // (#3444) 静态/节能档: 动态模式门控禁用全图布料(运行时旁路, 不改
    // clothEnabled 持久值; s_alwaysClothes 严格命令行豁免) — 无曲线图走
    // 下方"两者皆假→清空"路径平面显示。
    bool clothActive = texReady &&
                       (g_config.clothEnabled || s_clothOverride) &&
                       !s_clothForceDisable &&
                       !(dynmode::clothGated() && !s_alwaysClothes);

    // 路径选择 (恢复 bac1554 语义 — 320d232 的 clothActive&&hasCurves 是回归):
    // - 有曲线 → 永远 hybrid 异步 (柔体+可选冻结全图布料)
    // - 无曲线且 clothActive → 同步纯全图布料
    // - 两者皆假 → 清空
    int meshDiv = s_meshDiv;
    bool hybrid = hasCurves;
    bool cloth = !hasCurves && clothActive;
    // 布料属性 → 柔体; 人脸/静物 → 刚性绑定全图布料(整体跟随、内部不变形)
    std::vector<BezierCurve> curvesCopy;
    std::vector<BezierCurve> bindCopy;
    curvesCopy.reserve(curves.size());
    bindCopy.reserve(curves.size());
    for (const auto &c : curves) {
      if (curveParticipatesInSoftbody(c))
        curvesCopy.push_back(c);
      else if (curveBindsSoftbodyParticles(c))
        bindCopy.push_back(c);
    }

    // 无条件上传平坦VBO：无论 s_rebuildRunning 是否 true 都必须执行。
    // 因为同一帧内 s_rebuildResultReady 检测可能已将旧重建顶点写入 VBO，
    // 不覆盖为平坦网格的话渲染时 deform buffer=null → VS 用旧顶点 → 乱模。
    {
      int div = meshDiv;
      static std::vector<float> flatVBO;
      flatVBO.resize((size_t)div * div * 5);
      for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
          float u = (div > 1) ? (float)i / (div - 1) : 0.0f;
          float v = (div > 1) ? (float)j / (div - 1) : 0.0f;
          size_t idx = (size_t)(j * div + i) * 5;
          flatVBO[idx + 0] = u * 2.0f - 1.0f;
          flatVBO[idx + 1] = v * 2.0f - 1.0f;
          flatVBO[idx + 2] = 0.0f;
          flatVBO[idx + 3] = u;
          flatVBO[idx + 4] = v;
        }
      }
      if (render::g_backend && g_mesh != render::INVALID_MESH)
        render::g_backend->updateMeshVertices(g_mesh, flatVBO.data(), div * div);
    }

    if (!hybrid && !cloth) {
      // ================================================================
      // 同步清空路径(无曲线且布料关): 快, 无重建
      // ================================================================
      s_rebuildGen.fetch_add(1, std::memory_order_acq_rel);
      s_rebuildResultReady.store(false, std::memory_order_release);
      s_rebuildPending.store(false, std::memory_order_release);
      s_awaitingAsyncRebuild = false;
      if (s_rebuildRunning.load(std::memory_order_acquire)) {
        dbgPrint("[物理rebuild] 废弃旧异步(不阻塞等待)\n");
      }

      {
        std::lock_guard<std::mutex> lk(s_rebuildMutex);
        g_softbody.clear();
        s_gpuUploaded = true;
      }

      needRebuild = false;
      // 同步清空: 同帧完成, 不需要countdown保护
      s_deformClearCountdown = 0;

    } else if (s_rebuildRunning.load(std::memory_order_acquire)) {
      // 旧异步线程仍在跑(hybrid或纯布料): 绝不在渲染线程上 sleep 等待。
      // 只记 pending，等旧线程结束后由下方消费者强制再 rebuild 一帧。
      s_rebuildPending.store(true, std::memory_order_release);
      s_awaitingAsyncRebuild = true;
    } else {
      // ================================================================
      // #2269 异步路径: hybrid(有曲线)或纯全图布料 — scratch重建+短锁swap+世代丢弃
      // (纯布料原同步路径冷启动 rebuildFullMesh ~360ms 主线程卡顿 → 移后台;
      //  音乐模式图片不等布料(isFullClothDisplayReady恒true), 平坦VBO先行
      //  上屏, 布料后台就绪后接管; 非音乐模式门禁等 awaiting=false(hold
      //  上一帧), 消费帧swap后上传VBO+GPU)
      // ================================================================
      s_rebuildRunning.store(true, std::memory_order_release);
      s_rebuildPending.store(false, std::memory_order_release);
      s_rebuildResultReady.store(false, std::memory_order_release);
      s_awaitingAsyncRebuild = true;
      const uint64_t gen = s_rebuildGen.load(std::memory_order_acquire);
      const bool applyImpulse = g_softbody.applyImpulse;
      const float imgMinX = std::max(0.0f, g_config.shadowBlur > 0 ? 0.02f : 0.0f);
      const float imgMaxX = std::min(1.0f, g_config.shadowBlur > 0 ? 0.98f : 1.0f);
      const float imgMinY = std::max(0.0f, g_config.shadowBlur > 0 ? 0.02f : 0.0f);
      const float imgMaxY = std::min(1.0f, g_config.shadowBlur > 0 ? 0.98f : 1.0f);

      std::thread([meshDiv, gen, applyImpulse, imgMinX, imgMaxX, imgMinY,
                   imgMaxY, hybrid, curvesCopy = std::move(curvesCopy),
                   bindCopy = std::move(bindCopy)]() {
        SoftBodyDeformer local;
        local.hybridMode = hybrid;
        local.fullMeshMode = true;
        local.applyImpulse = applyImpulse;
        local.setCurves(curvesCopy);
        local.setBindCurves(bindCopy);
        local.setImageBounds(imgMinX, imgMaxX, imgMinY, imgMaxY);
        double tRb = platformGetTime();
        local.rebuild(meshDiv);
        local.computeRenderVertices();
        // 异步路径同样保护首物理步: 防止 frameDt 大时冲击被耗散
        if (local.applyImpulse)
          local.firstImpulseStep = true;
        dbgPrint("[rebuild计时] %s异步段: %.1fms (绑定=%zu)\n",
                 hybrid ? "hybrid" : "cloth",
                 (platformGetTime() - tRb) * 1000.0, local.bindCurves.size());

        std::lock_guard<std::mutex> lk(s_rebuildMutex);
        if (gen == s_rebuildGen.load(std::memory_order_acquire)) {
          { // move赋值析构旧容器 — 与 lua worker cb/主线程读段互斥(锁序: s_rebuild→sb)
            std::lock_guard<std::recursive_mutex> sbLk(g_sbDataMutex);
            g_softbody = std::move(local);
          }
          s_rebuildResultReady.store(true, std::memory_order_release);
        } else {
          dbgPrint("[物理rebuild] 丢弃过期%s结果 gen=%llu cur=%llu\n",
                   hybrid ? "hybrid" : "cloth",
                   (unsigned long long)gen,
                   (unsigned long long)s_rebuildGen.load(std::memory_order_relaxed));
        }
        s_rebuildRunning.store(false, std::memory_order_release);
      }).detach();
      // 已启动异步：清 needRebuild，允许同帧极快完成时接收 resultReady
      needRebuild = false;
    }
  }

  // 主线程: 检查异步rebuild是否完成，完成则上传GPU
  // needRebuild=true 时丢弃竞态完成的旧结果（参数已过时）
  if (s_rebuildResultReady.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lk(s_rebuildMutex);
    // 锁序铁律 s_rebuild→sb: 段内读 vertexBuffer/调uploadToGPU(入口重入)
    std::lock_guard<std::recursive_mutex> sbLk(g_sbDataMutex);
    if (!s_rebuildResultReady.load(std::memory_order_relaxed)) {
      // 已被其他路径处理
    } else if (needRebuild) {
      s_rebuildResultReady.store(false, std::memory_order_release);
      // 保持 s_gpuUploaded=true，阻止 uploadToGPU/stepPhysics 使用旧数据
    } else {
      s_rebuildResultReady.store(false, std::memory_order_release);
      if (s_rebuildPending.load(std::memory_order_acquire)) {
        // 完成期间又有新请求: 先应用当前结果恢复可交互状态, 再标记下一帧重建。
        // 禁止清 s_lastTextureId / 置 awaiting：清 texture 跟踪会令每帧
        // textureChanged→rebuild→pending 连环风暴；awaiting 会跳过物理。
        s_rebuildPending.store(false, std::memory_order_release);
        s_gpuUploaded = false;
        s_awaitingAsyncRebuild = false;
        if (render::g_backend && g_mesh != render::INVALID_MESH &&
            g_softbody.vertexCount > 0)
          render::g_backend->updateMeshVertices(
              g_mesh, g_softbody.vertexBuffer.data(), g_softbody.vertexCount);
        uploadToGPU();
        s_lastCurveCount = (size_t)-1; // 下一帧按当前参数再 rebuild
        s_lastBindCount = (size_t)-1;
      } else {
        s_gpuUploaded = false;
        s_awaitingAsyncRebuild = false;
        if (render::g_backend && g_mesh != render::INVALID_MESH &&
            g_softbody.vertexCount > 0)
          render::g_backend->updateMeshVertices(
              g_mesh, g_softbody.vertexBuffer.data(), g_softbody.vertexCount);
        uploadToGPU();
      }
    }
  }
  // 异步被世代废弃后不会置 resultReady；若仍有 pending 则下一帧强制 rebuild
  if (!s_rebuildRunning.load(std::memory_order_acquire) &&
      s_rebuildPending.load(std::memory_order_acquire)) {
    s_rebuildPending.store(false, std::memory_order_release);
    s_lastCurveCount = (size_t)-1;
    s_lastBindCount = (size_t)-1;
    // 不清 s_lastTextureId、不置 awaitingAsyncRebuild（同上，避免风暴/跳物理）
  }
  if (s_useGPU.load(std::memory_order_acquire) && g_softbody.active && !s_gpuUploaded) {
    std::lock_guard<std::mutex> lk(s_rebuildMutex);
    uploadToGPU();
  }

  return needRebuild;
}

// ============================================================================
// updateSoftBody — GPU物理步进 + 绑定deform buffer
// ============================================================================

// (#3447续) 柔体形变活动信号 — 海洋静帧缓存回放(dx11ocean #3443)的冻结判据:
// 节能档布料逐帧演化(拖动惯性/交互/冲量余动/切档弹回/风驱动)期间, 海洋冻结
// 回放会把水域bbox陈旧快照盖到逐帧更新的布料mesh上 → 上下不同帧=撕裂。
// 驱动源出现时延长活动窗口; CPU路径用maxDisplacement帧间差精确续期(小窗口);
// GPU路径无法读形变场, 用衰减常数估算余动窗口(zeta*omega保守下限)。
static std::atomic<double> s_sbMotionUntilSec{0.0};
static void sbNoteMotion(float quietSec) {
  s_sbMotionUntilSec.store(platformGetTime() + quietSec,
                           std::memory_order_relaxed);
}
// 残余晃动衰减到~1/200幅度所需时间: t=ln(200)/(zeta*omega), 钳[0.5,8]s
static float sbDecayQuietSec(float zeta, float omega) {
  zeta = std::max(zeta, 0.02f);
  omega = std::max(omega, 0.01f);
  return std::clamp(5.3f / (zeta * omega), 0.5f, 8.0f);
}
bool sbClothMotionActive() {
  return platformGetTime() <
         s_sbMotionUntilSec.load(std::memory_order_relaxed);
}

void updateSoftBody(float dt) {
  if (!s_initialized)
    initSoftBodyRender();
  // (#3443/#3444风主令) 柔体物理步进档位策略:
  //   静态: 不更新 — 拖拽/缩放静定/昼夜tick均冻结(画面完全静止),
  //   仅天气参数变化(用户调参)放行一帧(dt=0 语义: rebuild/绑定/微风
  //   导出等每帧逻辑照常运行)。(#3444)全图布料另经 clothGated 整体
  //   禁用(无曲线图平面显示)。
  //   节能: 物理步进由主循环物理drain节流至最高30fps(main_frame_ui:
  //   间隔<1/30s跳过整段步进循环, 到点一次drain多小步, 时间流速与动态
  //   档一致 — 修冻结在冲量姿态的严重变形扭曲, 风主令: 效果与动态模式
  //   一样)。
  //   动态: 逐帧(90Hz物理固定步长)。
  if (dynmode::isStatic() && !dynmode::lineFxUpdateGate())
    dt = 0.0f;
  bool rebuildTriggered = checkSoftBodyRebuild();

  // (#3447续) 布料活动驱动源: 拖动惯性速度/交互/形变清除窗口/切档dt解冻
  // (静态冻结姿态弹回)/rebuild(切图冲量)。CPU路径另加maxDisp帧间差精确
  // 判定(见下), GPU路径加风驱动(见stepPhysics后)。驱动→延长海洋冻结豁免窗口。
  static float s_prevPhysDt = -1.0f;
  const bool physicsResumed = (dt > 0.0f && s_prevPhysDt == 0.0f);
  s_prevPhysDt = dt;
  // 余动锁存: 解冻弹回/rebuild冲量注入后, 形变进入无驱动衰减晃动期(GPU端
  // CPU不可见) — 锁存到物理分支消费, 启动衰减估算长窗(仅0.3s短窗不够)。
  static bool s_prevAwaiting = false;
  static bool s_sbKickLatch = false;
  if (physicsResumed || rebuildTriggered ||
      (s_prevAwaiting && !s_awaitingAsyncRebuild))
    s_sbKickLatch = true;
  s_prevAwaiting = s_awaitingAsyncRebuild;
  // (#3447续) 微风仅驱动曲线柔体粒子(全图布料粒子不吃微风, 见风参数注入段)
  // — 无曲线图上 s_windActive(阵风事件)不构成布料驱动, 否则冻结永失=节能失效
  const bool windDrivesCloth =
      s_windActive && hasSoftbodyCurves(g_overlay.currentCurves());
  const bool sbDriving =
      std::fabs(s_smoothVelX) + std::fabs(s_smoothVelY) > 1e-3f ||
      s_interactType != 0 || s_deformClearCountdown > 0 || physicsResumed ||
      rebuildTriggered || s_awaitingAsyncRebuild || windDrivesCloth;
  if (sbDriving && !(dynmode::isStatic() && !dynmode::lineFxUpdateGate()))
    sbNoteMotion(0.3f);  // 驱动在: 先给短窗, CPU精确/GPU窗口续期在后

  // cd递减: 无条件递减, 独立于needRebuild/await状态
  if (s_deformClearCountdown > 0)
    s_deformClearCountdown--;

  // 安全网: checkSoftBodyRebuild可能因resultReady处理设gpuUploaded=false后
  // uploadToGPU因时序问题未执行, 此处强制补偿
  // 必须在锁内: 防止异步rebuild线程swap g_softbody时数据竞争
  if (s_useGPU.load(std::memory_order_acquire) && g_softbody.active &&
      !s_gpuUploaded && !s_awaitingAsyncRebuild && g_softbody.particleCount > 0) {
    std::lock_guard<std::mutex> lk(s_rebuildMutex);
    uploadToGPU();
  }

  // 微风计时/导出必须在 rebuild 早退之前: 粒子每帧采样 getBreezeForce,
  // rebuild 若跳过会导致 breeze 卡在 0。声浪 direct/cloth 由插件写入, 不依赖此处。

  // 微风(Wind)初始化: 首次从config加载运行时开关
  if (!s_windConfigLoaded) {
    s_windRuntimeEnabled = g_config.windEnabled;
    s_windConfigLoaded = true;
    s_windNextTime = platformGetTime() + g_config.windIntervalMin +
                     (g_config.windIntervalMax - g_config.windIntervalMin) *
                         frand::unit();
  }

  // 微风 + 声浪可同时作用 (声浪开启时不掐死微风,
  // 粒子 getBreezeForce 保持输出)
  s_windActive = false;
  float breezeOnlyX = 0, breezeOnlyZ = 0;
  float windScaleX = 0, windScaleY = 0;
  bool windHasCurves = hasSoftbodyCurves(g_overlay.currentCurves());

  // 纯粒子场景(云雾/烟雾等, 无线框)也是微风消费者 —
  // 微风系数(breezeScale)对它们生效需要 getBreezeForce 非0
  // (判定不能只看 g_softbody.active && windHasCurves, 否则纯粒子场景微风源恒0)。
  bool windHasParticles = false;
  {
    // particles::g_particleSystem (particle_system.cpp 定义; 头文件已含声明)
    windHasParticles =
        (particles::g_particleSystem &&
         particles::g_particleSystem->hasExternalWindConsumers()) ||
        (particles::g_particleSystemFS &&
         particles::g_particleSystemFS->hasExternalWindConsumers());
  }
  // 树林/草地摆动也是微风消费者 (dx11sway 采样 getBreezeForce)
  bool windHasSway = hasWindSwayCurves();
  // 挂饰 GPU 摆动同为微风消费者 (dx11orn 采样 getBreezeForce)
  bool windHasOrn = false;
  {
    const auto &ocs = g_overlay.currentCurves();
    for (const auto &c : ocs) {
      if (c.objectKind == ObjectKind::Ornament && c.anchors.size() >= 3) {
        windHasOrn = true;
        break;
      }
    }
  }

  double curTimeWind = platformGetTime();
  // 恒定风 (#2486): 稳定持续分量 — 无包络/无间隔, 与间歇风(阵风)叠加为微风。
  // 不用间歇风专属参数(间隔/力度/持续/波纹); 方向与间歇风共用 windDirection,
  // 随机(-1)时独立缓变: 每2s重掷(节奏同sway发生器), 固定角实时跟随滑条。
  // 换算: 力(N) = 恒定风(米/秒) × kWindForcePerMps × forceFactor
  // #2518R3: 独立计算并导出 s_steadyForce*, **不受下方消费者门限制** —
  // 全水面涟漪只吃恒定风 (风主令: 间歇风脉动=涟漪抖动须剔除; 声浪亦不进),
  // 纯水景图(无线框/粒子/摆动消费者)同样有恒定风源; 其余消费者行为不变。
  float steadyX = 0.0f, steadyZ = 0.0f;
  {
    static float s_constDirX = 0.0f, s_constDirZ = 1.0f;
    static double s_constDirNext = 0.0;
    if (s_windRuntimeEnabled) {
      if (g_config.windDirection < 0.0f) {
        if (curTimeWind >= s_constDirNext) {
          s_constDirNext = curTimeWind + 2.0;
          float angle = frand::unit() * 2.0f * 3.14159265f;
          s_constDirX = sinf(angle);
          s_constDirZ = cosf(angle);
        }
      } else {
        float angle = g_config.windDirection * 3.14159265f / 180.0f;
        s_constDirX = sinf(angle);
        s_constDirZ = cosf(angle);
        s_constDirNext = curTimeWind; // 切回随机模式时立即重掷
      }
      float constMag = g_config.windConstant * FccConfig::kWindForcePerMps *
                       g_config.forceFactor;
      if (constMag > 1e-9f) {
        steadyX = s_constDirX * constMag;
        steadyZ = s_constDirZ * constMag;
      }
    }
  }
  s_steadyForceX = steadyX;
  s_steadyForceZ = steadyZ;

  if (s_windRuntimeEnabled &&
      (windHasCurves || windHasParticles || windHasSway || windHasOrn) &&
      (g_softbody.active || windHasParticles || windHasSway || windHasOrn)) {
    if (curTimeWind >= s_windNextTime && curTimeWind >= s_windEndTime) {
      // 间歇风: 阵风峰值 = 力度min/max随机域 × forceFactor × 间歇风档位(米/秒)
      float magnitude = (g_config.windForceMin +
                         (g_config.windForceMax - g_config.windForceMin) *
                             frand::unit()) *
                        g_config.forceFactor * g_config.windStrength;
      float dirX, dirZ;
      if (g_config.windDirection < 0.0f) {
        // -1=随机
        float angle = frand::unit() * 2.0f * 3.14159265f;
        dirX = sinf(angle);
        dirZ = cosf(angle);
      } else {
        // #11549风主令: 微风风向=3D空间风向 (与天空云风向同语义) —
        // 0°=+Z北(画面深处), 90°=+X东(右), 顺时针; 水平风无垂直分量
        float angle = g_config.windDirection * 3.14159265f / 180.0f;
        dirX = sinf(angle);
        dirZ = cosf(angle);
      }
      s_windForceX = dirX * magnitude;
      s_windForceZ = dirZ * magnitude;
      s_windStartTime = curTimeWind;
      s_windEndTime = curTimeWind + g_config.windDuration;
      s_windNextTime = s_windEndTime + g_config.windIntervalMin +
                       (g_config.windIntervalMax - g_config.windIntervalMin) *
                           frand::unit();
    }
    if (curTimeWind < s_windEndTime && curTimeWind >= s_windStartTime) {
      float t =
          (float)((curTimeWind - s_windStartTime) / g_config.windDuration);
      t = std::clamp(t, 0.0f, 1.0f);
      float envelope = sinf(3.14159265f * t);
      breezeOnlyX = s_windForceX * envelope;
      breezeOnlyZ = s_windForceZ * envelope;
      s_windActive = true;
    }
    // 恒定风分量并入微风 (消费者: 柔体/粒子/摆动/挂饰; 涟漪专用 s_steadyForce*)
    if (steadyX != 0.0f || steadyZ != 0.0f) {
      breezeOnlyX += steadyX;
      breezeOnlyZ += steadyZ;
      s_windActive = true;
    }
  }

  // (#3296) 快照读: 插件/音频线程 setDirectWind 原子发布, 此处取一致视图
  std::shared_ptr<const DirectWindState> dw = std::atomic_load(&s_directWind);
  if (dw->active && g_softbody.active) {
    s_windActive = true;
    windScaleX = dw->forceX;
    // #11549 3D水平风无垂直分量 — 布料屏平面仅受X侧推(Z深度分量布料不可表达)
  }
  windScaleX += breezeOnlyX;
  // 导出最终合成风力 (挂饰GPU摆动与柔体统一用同一份输出)
  g_sbFinalWindX = s_windActive ? windScaleX : 0.0f;
  g_sbFinalWindY = s_windActive ? windScaleY : 0.0f;

  s_breezeForceX = breezeOnlyX;
  s_breezeForceZ = breezeOnlyZ;

  // 微风探针(--debug 日志): 每秒输出运行时开关vs设置开关 + 风力状态
  // (验证 physics_set_wind 等外部写入 g_config.windEnabled 后运行时同步)
  {
    static double s_lastWindProbe = -1.0;
    double nowT = platformGetTime();
    if (nowT - s_lastWindProbe >= 1.0) {
      s_lastWindProbe = nowT;
      dbgPrint("[微风#1691] runtime=%d cfg=%d active=%d fx=%.6f fz=%.6f\n",
               (int)s_windRuntimeEnabled, (int)g_config.windEnabled,
               (int)s_windActive, s_breezeForceX, s_breezeForceZ);
    }
  }

  if (rebuildTriggered)
    return;

  auto &v = g_viewer;

  // 拖拽速度 — 分辨率/宽高比无关的归一化
  //
  // 根因分析:
  //   像素形变量 = NDC形变 × 显示尺寸/2
  //   NDC形变 ∝ dragVel = screenDrag / (diag * scale * 0.5) / dt
  //   像素形变 ∝ dragVel × baseW × scale / 2 ∝ baseW / diag
  //   baseW/diag 随宽高比变化 → 不同图片柔软度不同!
  //   例: 标准图(9:16)=0.49, 方图(1:1)=0.71(多44%), 横图(16:9)=0.87(多78%)
  //
  // 修复: 宽高比修正因子
  //   corrX = (refW/refDiag) / (baseW/diag) = refW*diag / (refDiag*baseW)
  //   标准图(1080×1920): corrX=1.0 (行为不变)
  //   其他图片: 修正后像素形变与标准图一致
  float dragVelX = 0, dragVelY = 0;
  float clampedDt = std::min(std::max(dt, 0.001f), 0.05f);
  // 缩放动画期间，offset变化是zoom锚点补偿，不是真正的拖拽运动
  // 不应产生惯性力 → 否则缩放会扰动全图布料物理
  bool isZooming = v.zoomAnimating;
  if (!isZooming && v.baseW > 0 && v.baseH > 0 && v.scale > 0) {
    float dxScreen = v.offsetX - s_prevOffX;
    float dyScreen = v.offsetY - s_prevOffY;

    // 参考基准: 1080×1920在当前屏幕上的显示尺寸
    constexpr float REF_NAT_W = 1080.0f;
    constexpr float REF_NAT_H = 1920.0f;
    float refFit =
        std::min({v.screenW / REF_NAT_W, v.screenH / REF_NAT_H, 1.0f});
    float refW = REF_NAT_W * refFit;
    float refH = REF_NAT_H * refFit;
    float refDiag = std::sqrt(refW * refW + refH * refH);

    // 当前图片显示对角线
    float imgDiag =
        std::sqrt(v.baseW * v.baseW + v.baseH * v.baseH);
    float refSize = imgDiag * v.scale * 0.5f;

    // 宽高比修正: 使像素级形变量与标准图一致
    float corrX = refW * imgDiag / (refDiag * v.baseW);
    float corrY = refH * imgDiag / (refDiag * v.baseH);

    dragVelX = dxScreen / refSize / clampedDt * corrX;
    dragVelY = dyScreen / refSize / clampedDt * corrY;
    dragVelX = std::clamp(dragVelX, -30.0f, 30.0f);
    dragVelY = std::clamp(dragVelY, -30.0f, 30.0f);
    if (!std::isfinite(dragVelX))
      dragVelX = 0;
    if (!std::isfinite(dragVelY))
      dragVelY = 0;
  }
  s_prevOffX = v.offsetX;
  s_prevOffY = v.offsetY;

  float smoothFactor = 0.3f;
  s_smoothVelX = s_smoothVelX * (1.0f - smoothFactor) + dragVelX * smoothFactor;
  s_smoothVelY = s_smoothVelY * (1.0f - smoothFactor) + dragVelY * smoothFactor;

  bool hasCurves = hasSoftbodyCurves(g_overlay.currentCurves());

  // ================================================================
  // --cpu: 强制 CPU 柔体。必须最先处理并 return, 禁止落入 sbgpu::stepPhysics
  // 注意: 画面仍由 DX11 绘制 (任何路径都要 GPU 渲染), 这不等于柔体在 GPU 上算
  // ================================================================
  if (s_forceCPU) {
    if (s_awaitingAsyncRebuild)
      return;
    if ((hasCurves || g_softbody.active) && g_softbody.active) {
      g_softbody.update(dt, s_smoothVelX, s_smoothVelY);
      s_cpuPhysSteps.fetch_add(1, std::memory_order_relaxed);

      // (#3447续) CPU路径精确活动续期: maxDisplacement帧间差>阈值=形变演化中
      // (GPU无法读形变场, CPU可以 — 0.3s小窗每帧刷新, 静止即过期恢复冻结)
      static float s_prevMaxDisp = 0.0f;
      float md = g_softbody.maxDisplacement();
      if (s_sbKickLatch || std::fabs(md - s_prevMaxDisp) > 1e-5f)
        sbNoteMotion(0.3f);
      s_prevMaxDisp = md;
      s_sbKickLatch = false;  // CPU精确续期接管, 冲量锁存消费

      if (s_interactType != 0) {
        if (s_interactType == 1 || s_interactType == 11) {
          g_softbody.poke(s_interactU, s_interactV, s_interactStrength);
        } else if (s_interactType == 2 || s_interactType == 12) {
          if (g_softbody.draggedIdx < 0)
            g_softbody.grabNearest(s_interactU, s_interactV, s_interactRadius);
          g_softbody.dragGrabbed(s_interactU, s_interactV);
        } else if (s_interactType == 3 || s_interactType == 13) {
          g_softbody.poke(s_interactU, s_interactV, s_interactStrength);
        }
      } else if (g_softbody.draggedIdx >= 0) {
        g_softbody.releaseGrabbed();
      }
      clearGPUInteraction();

      if (render::g_backend && g_mesh != render::INVALID_MESH &&
          g_softbody.vertexCount > 0) {
        render::g_backend->setDeformBuffer(nullptr, 0);
        // vertexBuffer裸读 — 与异步move/lua worker(cb_reset→computeRenderVertices)互斥
        std::lock_guard<std::recursive_mutex> sbLk(g_sbDataMutex);
        render::g_backend->updateMeshVertices(
            g_mesh, g_softbody.vertexBuffer.data(), g_softbody.vertexCount);
      }
      s_gpuActive = false;
    }
    return;
  }

  if (hasCurves || g_softbody.active) {
    // GPU参数段容器读+stepPhysics: 与异步move/lua worker互斥(本段无其他锁, 单sb安全)
    std::lock_guard<std::recursive_mutex> sbLk(g_sbDataMutex);
    // 仅当当前画面仍等待本次hybrid异步结果时跳过物理。
    // 切到纯布料后即使旧hybrid线程还在算scratch，也不再阻塞晃动。
    if (s_awaitingAsyncRebuild)
      return;
    if (s_useGPU.load(std::memory_order_acquire) && s_gpuUploaded && g_softbody.active) {
      // ====== 纯GPU物理路径 ======
      float physMass, physDamping, physSpringK, physStiffness, physDragInf;
      if (g_softbody.fullMeshMode) {
        physMass = g_config.sbClothMass;
        physDamping = g_config.sbClothDamping * g_config.forceFactor;
        physSpringK = g_config.sbClothSpringK;
        physStiffness = g_config.sbClothStiffness;
        physDragInf = g_config.sbClothDragInfluence;
      } else {
        physMass = g_config.sbMass;
        physDamping = g_config.sbDamping * g_config.forceFactor;
        physSpringK = g_config.sbSpringK;
        physStiffness = g_config.sbStiffness;
        physDragInf = g_config.sbDragInfluence;
      }

      // 曲线粒子计数用于hybrid模式判断
      int curveFree = 0;
      if (g_softbody.hybridMode) {
        for (int idx : g_softbody.activeIndices) {
          if (g_softbody.particles[idx].invMass > 0 &&
              g_softbody.particles[idx].curveIdx >= 0)
            curveFree++;
        }
      }
      float gridCells = (float)(g_softbody.physDiv * g_softbody.physDiv);

      // 弹簧刚度按网格分辨率缩放: 使omega=sqrt(k/m)与physDiv无关
      const float REF_DIV_GPU = 16.0f;
      float sbScaleRatio = (g_softbody.physDiv > 0)
                               ? (REF_DIV_GPU / (float)g_softbody.physDiv)
                               : 1.0f;
      float clothSpringKScaled = physSpringK * sbScaleRatio * sbScaleRatio;

      float kEff = clothSpringKScaled * physStiffness;
      float perParticleMass = std::max(fabsf(physMass), g_config.sbMinMass) / gridCells;
      float omegaCloth = sqrtf(kEff / perParticleMass);
      float omega = omegaCloth; // max(omegaCloth, omegaCurve) for substep stability

      // 混合模式: 曲线omega可能更大, 取最大值决定子步数
      float curveDampingVal = 0;
      float curveSpringKScaled = g_config.sbSpringK * sbScaleRatio * sbScaleRatio;
      if (g_softbody.hybridMode && curveFree > 0) {
        float curvePerMass = std::max(fabsf(g_config.sbMass), g_config.sbMinMass) / gridCells;
        float curveKEff = curveSpringKScaled * g_config.sbStiffness;
        float omegaCurve = sqrtf(curveKEff / curvePerMass);
        omega = std::max(omega, omegaCurve);
        // 曲线damping
        float zetaCurve = std::clamp(g_config.sbDamping * g_config.forceFactor, 0.0f, 1.0f);
        // actualDt未知, 用近似dt先算, 精确值在下面重算
        curveDampingVal =
            expf(-zetaCurve * omegaCurve *
                 (dt / std::max(1, (int)std::ceil(dt / (1.0f / 60.0f)))));
      }

      // Per-curve独立物理参数: 纳入omega最大值确保Verlet稳定性
      // massMult改变粒子质量 → omega=sqrt(k/m)变化 → 需要更多substep
      for (size_t ci = 0; ci < g_softbody.curves.size() && ci < 8; ci++) {
        if (g_softbody.curves[ci].physics.active) {
          const auto &cpp = g_softbody.curves[ci].physics;
          float cEffMult = fabsf(cpp.massMult);
          float cPerMass = std::max(fabsf(g_config.sbMass) * cEffMult, g_config.sbMinMass) / gridCells;
          float cSpringKScaled = cpp.springK * sbScaleRatio * sbScaleRatio;
          float cKEff = cSpringKScaled * cpp.stiffness;
          float cOmega = sqrtf(cKEff / cPerMass);
          omega = std::max(omega, cOmega);
        }
      }

      // 自适应子步: Verlet稳定性条件 omega*dt < 2.0, 取1.8留安全裕度
      const float targetDt = 1.0f / 60.0f;
      int SUBSTEPS = std::max(1, (int)std::ceil(dt / targetDt));
      while (SUBSTEPS < 16 && omega * (dt / SUBSTEPS) > 1.8f)
        SUBSTEPS++;

      float actualDt = dt / SUBSTEPS;

      // 阻尼比zeta(无量纲): damping = exp(-zeta*omega*dt)
      // 布料阻尼只用布料自身的omega, 不受曲线omega影响
      float zeta = std::clamp(physDamping, 0.0f, 1.0f);
      float damping = expf(-zeta * omegaCloth * actualDt);

      // 曲线damping用精确actualDt重算
      if (g_softbody.hybridMode && curveFree > 0) {
        float curvePerMass = std::max(fabsf(g_config.sbMass), g_config.sbMinMass) / gridCells;
        float curveKEff = curveSpringKScaled * g_config.sbStiffness;
        float omegaCurve = sqrtf(curveKEff / curvePerMass);
        float zetaCurve = std::clamp(g_config.sbDamping * g_config.forceFactor, 0.0f, 1.0f);
        curveDampingVal = expf(-zetaCurve * omegaCurve * actualDt);
      }

      // 重力: 曲线粒子始终有重力, 全图布料模式=0
      // 负质量→浮力: 重力反转(向上)
      float massSign = (g_config.sbMass >= 0.0f) ? 1.0f : -1.0f;
      float grav = g_softbody.fullMeshMode ? 0.0f
                                           : g_config.sbGravity * g_config.gravityFactor * massSign;

      sbgpu::GPUPhysicsParams params = {};
      params.dt2 = actualDt * actualDt;
      params.damping = damping;
      params.gravity = grav;
      params.springK = clothSpringKScaled * physStiffness;
      // 曲线内弹簧: hybrid模式下使用柔体参数(sbSpringK, 不是cloth的K)
      // 柔体=软果冻(低K), 全图布料=钢丝网(高K)
      if (g_softbody.hybridMode) {
        float sbSpringKScaled = g_config.sbSpringK * sbScaleRatio * sbScaleRatio;
        params.curveSpringK = sbSpringKScaled * g_config.sbStiffness;
      } else {
        params.curveSpringK = clothSpringKScaled * physStiffness;
      }
      params.curveGravity = g_config.sbGravity * g_config.gravityFactor * massSign; // 曲线粒子始终有重力(含hybrid模式)
      params.curveDamping = g_softbody.hybridMode ? curveDampingVal : damping;
      params.stiffness = physStiffness;
      params.dragInf = physDragInf;
      params.imageVelX = s_smoothVelX;
      params.imageVelY = s_smoothVelY;
      // 混合模式也需要穹顶效果(曲线内粒子凸起)
      params.domeHeight =
          g_softbody.hybridMode
              ? g_config.sbDomeHeight
              : (g_softbody.fullMeshMode ? 0.0f : g_config.sbDomeHeight);
      params.invScale = 1.0f / g_config.sbScale;
      params.gridDiv = s_meshDiv;
      params.physDiv = g_softbody.fullMeshMode ? g_softbody.physDiv : s_meshDiv;
      params.substeps = SUBSTEPS;
      params.iterations = g_config.sbIterations;
      // fullMeshMode: 0=曲线模式, 1=纯全图布料, 2=混合模式(全图布料+曲线)
      params.fullMeshMode =
          g_softbody.fullMeshMode ? (g_softbody.hybridMode ? 2 : 1) : 0;
      params.particleCount = g_softbody.particleCount;
      // GPU端交互参数
      params.interactType = s_interactType;
      params.interactU = s_interactU;
      params.interactV = s_interactV;
      params.interactStrength = s_interactStrength;
      params.interactRadius = s_interactRadius;
      params.interactTargetX = s_interactTargetX;
      params.interactTargetY = s_interactTargetY;
      params.interactDragStr = s_interactDragStr;
      // 穹顶曲线数量 (有曲线就有穹顶, 不论是否hybrid)
      params.domeCount =
          g_softbody.curves.empty() ? 0 : (int)g_softbody.curves.size();
      params.maxStretchSB = g_config.sbMaxStretch;
      params.maxStretchCloth = g_config.sbClothMaxStretch;
      // 图像长宽比, 用于GPU端冲击区域圆形修正
      params.imgAspect = (v.baseH > 0) ? (v.baseW / v.baseH) : 1.0f;
      // 混合模式: 曲线布料的PBD刚度=低(允许弯曲→穹顶), 全图布料=高(刚性网格)
      params.curveStiffness = g_config.sbStiffness; // 曲线PBD=用户配置值(弹性恢复)
      // clothEnabled=false 且无曲线: 刚性模式, GPU跳过物理直接输出rest
      // 有曲线时即使cloth关闭也要运行柔体物理
      // clothRigid: 无曲线时是否完全跳过物理(不变形)
      // 条件: (clothEnabled=false 且 无override) 或 forceDisable, 且无曲线无hybrid
      // s_clothOverride: 声浪系统强制启用全图布料
      // s_clothForceDisable: 声浪系统强制禁用全图布料
      // (#3444) 静态/节能档: 动态模式门控禁用全图布料(运行时旁路, 不改
      // clothEnabled; s_alwaysClothes 严格命令行豁免)
      bool noCloth = (!g_config.clothEnabled && !s_clothOverride) || s_clothForceDisable ||
                     (dynmode::clothGated() && !s_alwaysClothes);
      params.clothRigid = (noCloth && !g_softbody.hybridMode &&
                           g_softbody.curves.empty()) ? 1 : 0;
      // 微风力参数 (已含sin(π·t)渐进渐消包络)
      params.windForceX = s_windActive ? windScaleX : 0.0f;
      params.windForceY = s_windActive ? windScaleY : 0.0f;
      params.windActive = s_windActive ? 1.0f : 0.0f;
      // 微风波纹参数 (GPU内Perlin噪声+正弦波, 全部GPU实现)
      // 直接风力覆盖时可使用声浪系统自定义的波纹参数
      // (#3296) 快照读(同 setDirectWind 原子发布取一致视图)
      std::shared_ptr<const DirectWindState> dwG = std::atomic_load(&s_directWind);
      std::shared_ptr<const ClothWindState> cwG = std::atomic_load(&s_clothWind);
      params.windWavelength = (dwG->active && dwG->wavelength > 0)
                                  ? dwG->wavelength : g_config.windWavelength;
      params.windFrequency = (dwG->active && dwG->frequency > 0)
                                  ? dwG->frequency : g_config.windFrequency;
      params.windTime = (float)platformGetTime();
      // 声浪对全图布料的力度倍率(仅影响布料粒子, 不影响曲线柔体)
      // idleMult乘入clothBoost: GPU shader中曲线粒子clothBoost恒为1.0, 不受idleMult影响
      // idleMult=0 → 布料粒子力=0(冻结), 曲线粒子力不变
      // physDiv缩放: 不同physDiv下invMass不同(invMass=physDiv²/mass),
      // GPU风力公式: rawVel += windForce × clothBoost × invMass × dt²
      // 纯布料physDiv=64, 混合physDiv=256, invMass差16倍
      // 用sbClothMeshDivisions/physDiv比例缩放clothBoost, 使clothBoost×invMass一致
      float clothBoostScaled = g_config.airwaveClothBoost * g_config.airwaveIdleMult;
      float refPhysDiv = (float)g_config.sbClothMeshDivisions;
      float curPhysDiv = (float)g_softbody.physDiv;
      if (curPhysDiv > 0 && curPhysDiv != refPhysDiv) {
        clothBoostScaled *= (refPhysDiv * refPhysDiv) / (curPhysDiv * curPhysDiv);
      }
      params.windClothBoost = clothBoostScaled;
      // 微风(非directWind)仅作用于曲线柔体粒子, 不影响全图布料
      // 声浪(directWind)可作用于全部粒子(声浪自行通过cloth_force_disable控制)
      params.windAffectsCloth = dwG->active ? 1.0f : 0.0f;
      // 布料专用风力 (气动方向, 仅作用于布料粒子)
      params.windClothForceX = cwG->forceX;
      params.windClothForceY = 0.0f;   // #11549 3D水平风无垂直分量(布料屏平面)
      params.windClothActive = cwG->active ? 1.0f : 0.0f;

      // clothEnabled=false 且无曲线: 不执行物理, 不绑定deform buffer →
      // 完全用原始mesh顶点
      // 有曲线时即使cloth关闭也要运行柔体物理
      // s_clothOverride: 声浪系统强制启用全图布料
      // s_clothForceDisable: 声浪系统强制禁用全图布料(有线框时idleMult=0)
      // (#3444) 静态/节能档: 动态模式门控禁用全图布料(s_alwaysClothes豁免)
      bool noClothExec = (!g_config.clothEnabled && !s_clothOverride) || s_clothForceDisable ||
                         (dynmode::clothGated() && !s_alwaysClothes);
      bool clothRigid = noClothExec &&
                        !g_softbody.hybridMode &&
                        g_softbody.curves.empty();
      if (clothRigid) {
        clearGPUInteraction();
        s_gpuActive = false;
        if (render::g_backend)
          render::g_backend->setDeformBuffer(nullptr, 0);
      } else {
        // 标准 GPU 物理路径 — rebuild 后立即开始 step, deform buffer 绑定:
        // 主循环喂 updateSoftBody 的是 physicsFixedDt(11ms), dt 永远小, 不存在
        // "大 dt 耗散冲击能量"问题. firstImpulseStep 在 GPU 路径下不需要保护.
        // 注: applyImpulse 时 prevX 已被设为 restX-imp, GPU Verlet 首步会
        // 计算 vel=imp 并把 pos 推到 rest+imp, 弹簧约束随后拉回 → 完整振荡.
        // 画面从静止状态平滑过渡到冲击位移, 不会"先静止一帧再瞬间跳变".
        g_softbody.firstImpulseStep = false;  // 消费掉标记, 避免后续误用
        // 粒子物理已在 uploadToGPU 按线框烘焙; 每帧只传子步 dt
        params.dt = actualDt;
        sbgpu::stepPhysics(params);
        s_gpuPhysSteps.fetch_add(1, std::memory_order_relaxed);

        // (#3447续) GPU路径活动窗口: 形变场在GPU端CPU不可见, 按衰减常数
        // 估算余动期(取最小衰减分量保守), 驱动源/冲量锁存/声浪风/布料风在→续窗
        if (sbDriving || s_sbKickLatch || dwG->active || cwG->active) {
          s_sbKickLatch = false;  // 冲量/解冻弹回: 启动衰减估算长窗
          float zetaW = std::max(std::clamp(physDamping, 0.0f, 1.0f), 0.02f);
          float omegaW = omegaCloth;
          if (g_softbody.hybridMode && curveFree > 0) {
            // 混合模式曲线柔体(软果冻低K)衰减可能更慢: 取更小 zeta*omega
            float zetaC =
                std::max(std::clamp(g_config.sbDamping * g_config.forceFactor,
                                    0.0f, 1.0f),
                         0.02f);
            float perMass =
                std::max(fabsf(g_config.sbMass), g_config.sbMinMass) / gridCells;
            float kEffC = curveSpringKScaled * g_config.sbStiffness;
            float omegaC = sqrtf(kEffC / perMass);
            if (zetaC * omegaC < zetaW * omegaW) {
              zetaW = zetaC;
              omegaW = omegaC;
            }
          }
          sbNoteMotion(sbDecayQuietSec(zetaW, omegaW));
        }

        // 交互是一次性的, 步进后清除 (drag每帧重新设置)
        clearGPUInteraction();

        // cd>0: deform buffer保持清除(cd递减已在updateSoftBody开头处理)
        // cd==0: 绑定GPU输出缓冲到VS — 零CPU回读
        if (s_deformClearCountdown > 0) {
          s_gpuActive = false;
          if (render::g_backend)
            render::g_backend->setDeformBuffer(nullptr, 0);
        } else {
          // (#2361四方格根治) 绑定守卫: stepPhysics在!s_gpuReady/!active时
          // 静默早退(sbgpu 680行)或异步rebuild窗口期div失配 — 此时绑定=
          // VS读未写/越界buffer=垃圾顶点位移=图片裂2×2四块(win10 WARP实锤,
          // rebuild窗口翻转=四块↔正常闪烁)。不ready时解绑→VS用mesh平坦
          // 顶点(flatVBO已无条件上传)=安全平面显示, CS首写后自动恢复绑定。
          // (#2354) FCC_DBG_SKIP bit32 诊断: 禁deform绑定 — xin Intel@4K 单
          // overlay增量22-25ms(water/sky有/ground无), skip五段渲染全跳仍
          // 17fps=瓶颈在五段之外的绑定消费链(VS每顶点读deform buffer, 512²
          // 网格26万顶点); bit32解绑(VS退化flatVBO平坦顶点)fps是否恢复=决定
          // 性对照。120帧重读env, 默认0零行为变化。
          static unsigned s_noBindBits = 0;
          static int s_nbFrame = -999999;
          extern int g_frameNo;
          if (g_frameNo - s_nbFrame >= 120) {
            s_nbFrame = g_frameNo;
            const char* nb = fcc::envGet("FCC_DBG_SKIP");
            s_noBindBits = (nb && *nb) ? strtoul(nb, nullptr, 0) & 32u : 0u;
          }
          // (#2354风主18:50令) Intel全线永久解绑: xin UHD620安装版(ed84c68e7
          // 守卫已含)仍四方格 — Intel驱动CS写入的buffer在VS读出端数据错乱
          // (守卫的dispatch计数/容量/CS链全过=挡不住), 且渲染侧已quad回退
          // (dx11IsIntelGpu, 4顶点读buffer前4项=错位顶点), 绑定纯负收益。
          // FCC_INTEL_MESH=1逃生门(诊断/Arc强卡opt-in恢复完整mesh+deform路径)。
          // (!isMusic) 音乐封面例外: deform=声浪可视化核心(封面波动=布料
          // 顶点位移回写), 渲染侧同步保持mesh — 严禁功能倒退。
          extern bool dx11IsIntelGpu();
          extern bool dx11ForceQuadRender();  // (事务#2544) FCC_FORCE_QUAD逃生门
          int renderCount = s_meshDiv * s_meshDiv;
          void *srv = sbgpu::getRenderSRV();
          if (s_noBindBits || (dx11IsIntelGpu() && !g_viewer.isMusic) ||
              (dx11ForceQuadRender() && !g_viewer.isMusic) ||
              !(render::g_backend && srv &&
                sbgpu::renderBufferReady(renderCount))) {
            if (render::g_backend)
              render::g_backend->setDeformBuffer(nullptr, 0);
            s_gpuActive = false;
          } else {
            render::g_backend->setDeformBuffer(srv, renderCount);
            s_gpuActive = true;
          }
        }
      }
    }
  } else {
    if (s_gpuActive) {
      s_gpuActive = false;
      if (render::g_backend)
        render::g_backend->setDeformBuffer(nullptr, 0);
    }
  }
}

// ============================================================================
// 微风(Wind)开关控制
// ============================================================================
bool toggleWind() {
  s_windRuntimeEnabled = !s_windRuntimeEnabled;
  if (s_windRuntimeEnabled) {
    // 重新启用时重置定时器
    s_windNextTime = platformGetTime() + g_config.windIntervalMin +
                     (g_config.windIntervalMax - g_config.windIntervalMin) *
                         frand::unit();
    s_windActive = false;
  }
  return s_windRuntimeEnabled;
}

// 直接设置微风运行时开关 (设置方已写 g_config.windEnabled 的场景)
// 与 toggleWind 一致: 重新启用时重置触发定时器。
void setWindEnabled(bool enabled) {
  if (s_windRuntimeEnabled == enabled) return;
  if (enabled) toggleWind();           // 关→开: 走toggle重置定时器
  else s_windRuntimeEnabled = false;   // 开→关: 直接关(当前微风自然衰减)
}

bool isWindEnabled() { return s_windRuntimeEnabled; }

// ============================================================================
// 直接风力覆盖 (插件声浪系统)
// ============================================================================
void setDirectWind(bool active, float forceX, float forceZ,
                   float wavelength, float frequency) {
  // #11550: 第二参数=世界Z分量(画面深处, 与云风向同语义3D); 无垂直分量;
  // 全量覆盖→整快照发布(读方原子取一致视图)
  DirectWindState w;
  w.active = active;
  w.forceX = forceX;
  w.forceZ = forceZ;
  w.wavelength = wavelength;
  w.frequency = frequency;
  std::lock_guard<std::mutex> lk(g_windWriteMx);
  std::atomic_store(&s_directWind, std::make_shared<const DirectWindState>(w));
}

void setClothOverride(bool enabled) {
  if (s_alwaysClothes) {
    s_clothOverride = true;
    return;
  }
  s_clothOverride = enabled;
}

void setClothForceDisable(bool disabled) {
  if (s_alwaysClothes) {
    s_clothForceDisable = false; // 严格禁止关闭全图布料
    return;
  }
  s_clothForceDisable = disabled;
}

void setAlwaysClothes(bool enabled) {
  s_alwaysClothes = enabled;
  if (enabled) {
    s_clothOverride = true;
    s_clothForceDisable = false;
  }
}

bool alwaysClothes() { return s_alwaysClothes; }

bool isFullClothDisplayReady() {
  // 视频/音乐/动图：不走全图布料门禁（由主循环按纹理帧判定）
  if (g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic)
    return true;

  // (#2550) 3D查看器(fbx/glb)无图片布料语义 — 布料门按"softbody激活+
  // particleCount>0"判(1693行), glb直启时布料从未激活恒false → 主循环
  // contentReady=false → 粒子帧块整段跳过(含程序集换装推进) → fbx粒子化
  // 模型永不出场(3D黑屏)。查看器模式直通。
  if (g_viewer.fbxPlayer.isLoaded() || g_viewer.pendingFbxLoad)
    return true;

  if (!g_viewer.dimsLoaded || g_viewer.textureId == 0)
    return false;

  // (#2825) 悬垂纹理检查: 编辑器退出时 invalidateTexture 立即销毁GL纹理,
  // 但 g_viewer.textureId 仍保留旧句柄(非0) → 表面检查放行 → 渲染分支绑定
  // 悬垂纹理画不出内容 → 透明帧上屏闪桌面。悬垂=未就绪, 走hold铺底过渡
  // (hold帧=进入编辑器前画面, 内容一致视觉无缝)。位于bypass直通分支之前,
  // 旁路/无特效档位同样受保护。
  // (#2975) 动画播放器独占纹理豁免 — GIF/WebP/ANI/FCP 动画纹理由
  // dx11CreateTexture 直接创建(不入 g_textureCache), 生命周期由 viewer
  // 自管: destroyAnimOwnedTexture 销毁处同步清 textureId 引用(销毁者与
  // 引用者同源), 无悬垂场景; 不豁免则 textureCacheAlive 恒 false →
  // contentReady 恒 false → 场景绘制永远跳过 → 动画画面冻结黑屏+控制
  // 面板不上屏(打开GIF即卡死根因, #2825引入回归)。
  if (!g_viewer.textureIsAnimOwned && !textureCacheAlive((unsigned int)(intptr_t)g_viewer.textureId))
    return false;

  // 布料关闭且非 always-clothes：允许平面图
  // 快速渲染模式下布料已禁用 → 允许平面图（否则门禁永远hold首帧）
  // (#2361) fastRenderBypass=仅旁路档; 用户授权档布料真跑 → 门禁正常hold
  if (aq::fastRenderBypass())
    return true;
  // 特效级别=无 — 布料/柔体已旁路禁用, 允许平面图(同 fastRender)
  if (aq::effectsDisabled())
    return true;
  const bool wantCloth =
      (g_config.clothEnabled || s_clothOverride || s_alwaysClothes) &&
      !(dynmode::clothGated() && !s_alwaysClothes); // (#3444) 静/节档门控: 允许平面图
  if (!wantCloth)
    return true;

  // 布料开启（默认）：rebuild/平坦 VBO 窗口禁止上屏（改由 hold 上一帧）
  if (!g_softbody.active || g_softbody.particleCount <= 0)
    return false;
  if (s_deformClearCountdown > 0)
    return false;
  if (s_awaitingAsyncRebuild)
    return false;
  if (s_rebuildRunning.load(std::memory_order_acquire))
    return false;

  // ====== 关键: 纹理-mesh 一致性门禁 ======
  // pending handler 切图后, renderFrame 会在物理 step 之前调用;
  // 如果此时 textureId 已切但 mesh 还没基于新纹理 rebuild,
  // 渲染会用"新纹理+旧mesh" → UV 错位 → 闪现单色块.
  // 解决: 检查 s_lastTextureId(上次 rebuild 绑定的纹理) 与 g_viewer.textureId(当前纹理)
  // 是否一致; 不一致说明 mesh 还未基于新纹理 rebuild, 禁止上屏 (hold 上一帧).
  if (s_lastTextureId != g_viewer.textureId)
    return false;

  // --always-clothes: 额外要求全图布料网格 + 禁止 force-disable
  if (s_alwaysClothes) {
    if (!g_softbody.fullMeshMode)
      return false;
    if (s_clothForceDisable)
      return false;
  }

  if (s_forceCPU)
    return g_softbody.vertexCount > 0;
  // (#2550) Intel deform 永久解绑 (#2354, 非音乐): 渲染侧 quad 回退=平面图
  // 终态显示 — 若仍等 s_gpuActive 则永远等不到(解绑路径恒 false) →
  // clothReady 恒 false → contentReady=0 → display-gate hold/transparent →
  // fx≠0 图片窗口全透明黑屏 (yun UHD630 实测 display-gate hold+gpuActive=0
  // 洪流, gpuSteps=42529 物理照跑仅显示链锁死)。解绑态平面图即显示就绪
  // (与上方 fastRenderBypass 直通同款语义)。音乐模式例外保留原门禁
  // (deform=声浪可视化核心, 1579 行 Intel 音乐仍绑定)。
  {
    extern bool dx11IsIntelGpu();
    if (dx11IsIntelGpu() && !g_viewer.isMusic) return true;
  }
  // GPU: deform SRV 必须已绑定, 否则 VS 用平坦网格 = 平面图掩盖
  return s_gpuActive;
}

// 天空/海洋后处理 pass 布料变形场 (#2191): s_gpuActive 与主图 VS deform
// 绑定同帧一致 (updateSoftBody 每帧刷新, 后处理 pass 在其之后执行),
// 未激活帧返回 nullptr → 调用方 deformOn=0 跳过校正 (与主图平面图一致)。
// --cpu 路径 deform 走 VBO 无 SRV, 不支持 (返回 nullptr = 现状行为)。
void *getDeformFieldForPostFX(int &div) {
  div = 0;
  if (s_forceCPU)
    return nullptr;
  if (!s_useGPU.load(std::memory_order_acquire))
    return nullptr;
  if (!s_gpuActive || s_meshDiv < 2)
    return nullptr;
  void *srv = sbgpu::getRenderSRV();
  if (!srv)
    return nullptr;
  div = s_meshDiv;
  return srv;
}

void setClothWind(bool active, float forceX, float forceZ) {
  // #11550: 第二参数=世界Z分量(画面深处, 3D风向语义); 全量覆盖→整快照发布
  ClothWindState w;
  w.active = active;
  w.forceX = forceX;
  w.forceZ = forceZ;
  std::lock_guard<std::mutex> lk(g_windWriteMx);
  std::atomic_store(&s_clothWind, std::make_shared<const ClothWindState>(w));
}

void resetClothDragTracking() {
  auto &v = g_viewer;
  s_prevOffX = v.offsetX;
  s_prevOffY = v.offsetY;
  s_smoothVelX = 0;
  s_smoothVelY = 0;
}

// 声浪力值getter (测试诊断用); Y=垂直分量恒0 (#11549/#11550 3D水平风)
// (#3296) 快照原子读(插件/音频线程写, 任意线程查询一致值)
bool isDirectWindActive() {
  return std::atomic_load(&s_directWind)->active;
}
float getDirectWindForceX() { return std::atomic_load(&s_directWind)->forceX; }
float getDirectWindForceY() { return 0.0f; }
float getDirectWindForceZ() { return std::atomic_load(&s_directWind)->forceZ; }
bool isClothWindActive() {
  return std::atomic_load(&s_clothWind)->active;
}
float getClothWindForceX() { return std::atomic_load(&s_clothWind)->forceX; }
float getClothWindForceY() { return 0.0f; }
float getClothWindForceZ() { return std::atomic_load(&s_clothWind)->forceZ; }

// 微风enveloped力值getter (供粒子系统叠加使用); Y=垂直分量恒0 (3D水平风)
bool isBreezeActive() { return s_windRuntimeEnabled && (s_breezeForceX != 0.0f || s_breezeForceZ != 0.0f); }
float getBreezeForceX() { return s_breezeForceX; }
float getBreezeSteadyForceX() { return s_steadyForceX; }
float getBreezeForceY() { return 0.0f; }
float getBreezeForceZ() { return s_breezeForceZ; }
float getBreezeSteadyForceZ() { return s_steadyForceZ; }

// 图片平滑拖动速度 (挂饰GPU摆动惯性源, 与柔体 imageVel 同源)
float getSoftBodyImageVelX() { return s_smoothVelX; }
float getSoftBodyImageVelY() { return s_smoothVelY; }

// 柔体最终合成风力 (微风+直接风叠加后已含sin包络)
// — 挂饰GPU摆动与此同源, 保证挂饰与柔体受力一致。
bool isSoftBodyWindActive() { return s_windActive; }
float getSoftBodyWindForceX() { return g_sbFinalWindX; }
float getSoftBodyWindForceY() { return g_sbFinalWindY; }

float getBreezeEmitMult() {
  float fx = s_breezeForceX;
  float fz = s_breezeForceZ;
  float mag = sqrtf(fx * fx + fz * fz);
  if (mag < 1e-8f) return 1.0f;
  // 峰值 = 间歇风峰值(力度最大×forceFactor×间歇风) + 恒定风 (#2486)
  float peak = g_config.windForceMax * g_config.forceFactor *
                   g_config.windStrength +
               g_config.windConstant * FccConfig::kWindForcePerMps *
                   g_config.forceFactor;
  if (peak < 1e-8f) return 1.0f;
  float t = mag / peak;
  if (t < 0.0f) t = 0.0f;
  if (t > 1.0f) t = 1.0f;
  return 1.0f + 15.0f * t; // 1..16
}

// 布料内部调试状态 (测试诊断用)
SoftBodyDebugState getSoftBodyDebugState() {
  SoftBodyDebugState s = {};
  s.active = g_softbody.active;
  s.particleCount = g_softbody.particleCount;
  s.hybridMode = g_softbody.hybridMode;
  s.physDiv = g_softbody.physDiv;
  s.gpuActive = s_gpuActive;
  s.gpuUploaded = s_gpuUploaded;
  s.awaitingRebuild = s_awaitingAsyncRebuild;
  s.deformCountdown = s_deformClearCountdown;
  s.clothForceDisable = s_clothForceDisable;
  s.clothOverride = s_clothOverride;
  s.meshDiv = s_meshDiv;
  s.forceCPU = s_forceCPU;
  s.gpuInited = s_useGPU.load(std::memory_order_acquire);
  s.cpuSteps = s_cpuPhysSteps.load(std::memory_order_relaxed);
  s.gpuSteps = s_gpuPhysSteps.load(std::memory_order_relaxed);
  return s;
}

namespace {
bool s_perfPanelVisible = false;
FramePerfTimings s_framePerf;

// Rate tracking only while panel is open (no cost when closed).
uint64_t s_rateCpuSteps = 0, s_rateGpuSteps = 0;
double s_rateStamp = 0;
float s_cpuStepsPerSec = 0, s_gpuStepsPerSec = 0;

// FPS: 1-second samples for curve; peak/valley only after avg stabilizes.
constexpr int kFpsHistSize = 60; // 60 seconds of history
float s_fpsHist[kFpsHistSize] = {};
int s_fpsHistWrite = 0;
int s_fpsHistCount = 0;
float s_fpsMin = 0.f; // peak/valley after stable
float s_fpsMax = 0.f;
bool s_fpsMinMaxValid = false;
bool s_fpsAvgStable = false;
float s_fpsAvgEma = 0.f;       // EMA of 1s averages
int s_fpsStableStreak = 0;     // consecutive stable 1s samples
double s_fpsSum1s = 0;         // lifetime sum of 1s avg samples
uint64_t s_fpsN1s = 0;
float s_fpsInstant = 0.f;
float s_fpsLast1s = 0.f;       // last completed 1-second average
// Accumulator for current incomplete second
double s_fpsBucketStart = -1.0;
int s_fpsBucketFrames = 0;
double s_fpsBucketMsSum = 0.0;

// (#2247/perf-rpc) 跨线程快照锁 — 主线程写(updateFramePerfStats 持锁),
// RPC线程读(getPerfRpcSnapshot 持锁)。面板绘制走主线程无需加锁;
// RPC侧进程采样仅在面板关闭时进行(s_procPerf 与面板读不重叠)。
std::mutex s_perfMtx;

struct ProcessPerfSnapshot {
  float cpuPercent = 0.f; // 0..100 of whole machine (Task Manager style)
  uint64_t workingSet = 0;
  uint64_t privateBytes = 0;
  uint64_t peakWorkingSet = 0;
  unsigned threadCount = 0;
  unsigned handleCount = 0;
  char gpuName[128] = {};
  uint64_t vramBudget = 0;
  uint64_t vramUsage = 0;
  uint64_t vramDedicated = 0;
  float gpuUtilPercent = -1.f; // <0 = n/a
  bool valid = false;
};
ProcessPerfSnapshot s_procPerf;
double s_lastProcSample = -1e9;
ULARGE_INTEGER s_prevCpu = {};
double s_prevCpuWall = 0;

#ifdef _WIN32
struct PdhGpuState {
  HMODULE mod = nullptr;
  PDH_HQUERY query = nullptr;
  PDH_HCOUNTER counter = nullptr;
  bool inited = false;
  bool failed = false;
  using PdhOpenQueryW_fn = PDH_STATUS(WINAPI *)(LPCWSTR, DWORD_PTR, PDH_HQUERY *);
  using PdhAddEnglishCounterW_fn =
      PDH_STATUS(WINAPI *)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER *);
  using PdhCollectQueryData_fn = PDH_STATUS(WINAPI *)(PDH_HQUERY);
  using PdhGetFormattedCounterArrayW_fn =
      PDH_STATUS(WINAPI *)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD,
                           PPDH_FMT_COUNTERVALUE_ITEM_W);
  using PdhCloseQuery_fn = PDH_STATUS(WINAPI *)(PDH_HQUERY);
  PdhOpenQueryW_fn OpenQuery = nullptr;
  PdhAddEnglishCounterW_fn AddCounter = nullptr;
  PdhCollectQueryData_fn Collect = nullptr;
  PdhGetFormattedCounterArrayW_fn GetArray = nullptr;
  PdhCloseQuery_fn CloseQuery = nullptr;
};
PdhGpuState s_pdh;

bool ensurePdh() {
  if (s_pdh.inited || s_pdh.failed)
    return s_pdh.inited;
  s_pdh.mod = LoadLibraryW(L"pdh.dll");
  if (!s_pdh.mod) {
    s_pdh.failed = true;
    return false;
  }
  s_pdh.OpenQuery =
      (PdhGpuState::PdhOpenQueryW_fn)GetProcAddress(s_pdh.mod, "PdhOpenQueryW");
  s_pdh.AddCounter = (PdhGpuState::PdhAddEnglishCounterW_fn)GetProcAddress(
      s_pdh.mod, "PdhAddEnglishCounterW");
  s_pdh.Collect = (PdhGpuState::PdhCollectQueryData_fn)GetProcAddress(
      s_pdh.mod, "PdhCollectQueryData");
  s_pdh.GetArray = (PdhGpuState::PdhGetFormattedCounterArrayW_fn)GetProcAddress(
      s_pdh.mod, "PdhGetFormattedCounterArrayW");
  s_pdh.CloseQuery = (PdhGpuState::PdhCloseQuery_fn)GetProcAddress(
      s_pdh.mod, "PdhCloseQuery");
  if (!s_pdh.OpenQuery || !s_pdh.AddCounter || !s_pdh.Collect || !s_pdh.GetArray ||
      !s_pdh.CloseQuery) {
    s_pdh.failed = true;
    return false;
  }
  if (s_pdh.OpenQuery(nullptr, 0, &s_pdh.query) != ERROR_SUCCESS) {
    s_pdh.failed = true;
    return false;
  }
  if (s_pdh.AddCounter(s_pdh.query, L"\\GPU Engine(*)\\Utilization Percentage",
                       0, &s_pdh.counter) != ERROR_SUCCESS) {
    s_pdh.CloseQuery(s_pdh.query);
    s_pdh.query = nullptr;
    s_pdh.failed = true;
    return false;
  }
  s_pdh.Collect(s_pdh.query);
  s_pdh.inited = true;
  return true;
}

float sampleGpuUtilPercent() {
  if (!ensurePdh() || !s_pdh.query)
    return -1.f;
  if (s_pdh.Collect(s_pdh.query) != ERROR_SUCCESS)
    return -1.f;

  DWORD pid = GetCurrentProcessId();
  wchar_t pidTag[32];
  swprintf(pidTag, 32, L"pid_%u_", pid);

  DWORD bufSize = 0, itemCount = 0;
  PDH_STATUS st = s_pdh.GetArray(s_pdh.counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100,
                                 &bufSize, &itemCount, nullptr);
  // First call sizes the buffer (PDH_MORE_DATA / non-success with bufSize set).
  if (bufSize == 0)
    return -1.f;
  (void)st;

  std::vector<uint8_t> buf(bufSize);
  itemCount = 0;
  if (s_pdh.GetArray(s_pdh.counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &bufSize,
                     &itemCount,
                     reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(
                         buf.data())) != ERROR_SUCCESS ||
      itemCount == 0)
    return -1.f;

  auto *items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buf.data());
  float best = 0.f;
  bool any = false;
  for (DWORD i = 0; i < itemCount; i++) {
    if (!items[i].szName)
      continue;
    if (wcsstr(items[i].szName, pidTag) == nullptr)
      continue;
    if (!wcsstr(items[i].szName, L"engtype_3D") &&
        !wcsstr(items[i].szName, L"engtype_Compute") &&
        !wcsstr(items[i].szName, L"engtype_Copy"))
      continue;
    float v = (float)items[i].FmtValue.doubleValue;
    if (v < 0.f)
      v = 0.f;
    if (v > best)
      best = v;
    any = true;
  }
  return any ? best : 0.f;
}

unsigned countProcessThreads() {
  DWORD pid = GetCurrentProcessId();
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE)
    return 0;
  THREADENTRY32 te = {};
  te.dwSize = sizeof(te);
  unsigned n = 0;
  if (Thread32First(snap, &te)) {
    do {
      if (te.th32OwnerProcessID == pid)
        n++;
    } while (Thread32Next(snap, &te));
  }
  CloseHandle(snap);
  return n;
}

void sampleProcessPerf(double now) {
  // (#2345) 分段计时慢哨兵 — 本函数含PDH首开/全系统线程快照两个百ms级慢调用,
  // 出图路径(evictTexturesLocked→perf快照)曾因此白付600ms; >50ms才打印。
  const auto tS0 = std::chrono::steady_clock::now();
  auto spMs = [](std::chrono::steady_clock::time_point a) {
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - a).count();
  };
  ProcessPerfSnapshot snap = s_procPerf;

  FILETIME create{}, exitT{}, kernel{}, user{};
  if (GetProcessTimes(GetCurrentProcess(), &create, &exitT, &kernel, &user)) {
    ULARGE_INTEGER k{}, u{};
    k.LowPart = kernel.dwLowDateTime;
    k.HighPart = kernel.dwHighDateTime;
    u.LowPart = user.dwLowDateTime;
    u.HighPart = user.dwHighDateTime;
    ULARGE_INTEGER cur;
    cur.QuadPart = k.QuadPart + u.QuadPart;
    if (s_prevCpuWall > 0 && now > s_prevCpuWall) {
      double cpuDeltaSec = (double)(cur.QuadPart - s_prevCpu.QuadPart) / 1e7;
      double wallDelta = now - s_prevCpuWall;
      SYSTEM_INFO si = {};
      GetSystemInfo(&si);
      unsigned cores = si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1;
      snap.cpuPercent =
          (float)((cpuDeltaSec / wallDelta) / (double)cores * 100.0);
      if (snap.cpuPercent < 0.f)
        snap.cpuPercent = 0.f;
      if (snap.cpuPercent > 100.f)
        snap.cpuPercent = 100.f;
    }
    s_prevCpu = cur;
    s_prevCpuWall = now;
  }

  PROCESS_MEMORY_COUNTERS_EX pmc = {};
  pmc.cb = sizeof(pmc);
  if (GetProcessMemoryInfo(GetCurrentProcess(),
                           reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pmc),
                           sizeof(pmc))) {
    snap.workingSet = pmc.WorkingSetSize;
    snap.privateBytes = pmc.PrivateUsage;
    snap.peakWorkingSet = pmc.PeakWorkingSetSize;
  }

  DWORD handles = 0;
  if (GetProcessHandleCount(GetCurrentProcess(), &handles))
    snap.handleCount = handles;
  auto tS1 = std::chrono::steady_clock::now();   // (#2345) CPU/内存/handle段结束
  snap.threadCount = countProcessThreads();
  auto tS2 = std::chrono::steady_clock::now();    // (#2345) 系统线程快照段结束

  if (g_dx11.dxgiDevice) {
    IDXGIAdapter *adapter = nullptr;
    if (SUCCEEDED(g_dx11.dxgiDevice->GetParent(__uuidof(IDXGIAdapter),
                                               (void **)&adapter)) &&
        adapter) {
      DXGI_ADAPTER_DESC desc = {};
      if (SUCCEEDED(adapter->GetDesc(&desc))) {
        snap.gpuName[0] = '\0';
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, snap.gpuName,
                            (int)sizeof(snap.gpuName), nullptr, nullptr);
        snap.vramDedicated = desc.DedicatedVideoMemory;
      }
      IDXGIAdapter3 *a3 = nullptr;
      if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3),
                                            (void **)&a3)) &&
          a3) {
        DXGI_QUERY_VIDEO_MEMORY_INFO vmi = {};
        if (SUCCEEDED(a3->QueryVideoMemoryInfo(
                0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi))) {
          snap.vramUsage = vmi.CurrentUsage;
          snap.vramBudget = vmi.Budget;
        }
        a3->Release();
      }
      adapter->Release();
    }
  }

  auto tS3 = std::chrono::steady_clock::now();   // (#2345) DXGI显存查询段结束

  snap.gpuUtilPercent = sampleGpuUtilPercent();
  auto tS4 = std::chrono::steady_clock::now();   // (#2345) PDH(首次open+add+collect)段结束
  {
    static int s_slowLogged = 0;   // 面板开启期间限频(防每0.5s采样刷屏)
    double total = spMs(tS0);
    if (total > 50.0 && s_slowLogged < 8) {
      s_slowLogged++;
      double m1 = std::chrono::duration<double, std::milli>(tS1 - tS0).count();
      double m2 = std::chrono::duration<double, std::milli>(tS2 - tS1).count();
      double m3 = std::chrono::duration<double, std::milli>(tS3 - tS2).count();
      double m4 = std::chrono::duration<double, std::milli>(tS4 - tS3).count();
      dbgPrint("[perf采样] sampleProcessPerf慢 总%.0fms CPU/内存/handle=%.0fms "
               "系统线程快照=%.0fms DXGI显存查询=%.0fms PDH(GPUutil)=%.0fms\n",
               total, m1, m2, m3, m4);
    }
  }
  snap.valid = true;
  s_procPerf = snap;
}
#endif // _WIN32

void fmtBytes(char *buf, size_t n, uint64_t b) {
  if (b >= (1ull << 30))
    snprintf(buf, n, "%.2f GB", b / (1024.0 * 1024.0 * 1024.0));
  else if (b >= (1ull << 20))
    snprintf(buf, n, "%.1f MB", b / (1024.0 * 1024.0));
  else
    snprintf(buf, n, "%.0f KB", b / 1024.0);
}

void fmtUptime(char *buf, size_t n, double sec) {
  if (sec < 0)
    sec = 0;
  int s = (int)sec;
  int h = s / 3600;
  int m = (s % 3600) / 60;
  int ss = s % 60;
  if (h > 0)
    snprintf(buf, n, "%d:%02d:%02d", h, m, ss);
  else
    snprintf(buf, n, "%02d:%02d", m, ss);
}

const char *particleTypeEn(particles::ParticleType t) {
  using PT = particles::ParticleType;
  switch (t) {
  case PT::Leaf: return "Leaf";
  case PT::Petal: return "Petal";
  case PT::Dandelion: return "Dandelion";
  case PT::Paper: return "Paper";
  case PT::Spark: return "Spark";
  case PT::Bird: return "Bird";
  case PT::Fish: return "Fish";
  case PT::Rain: return "Rain";
  case PT::SnowHail: return "SnowHail";
  // Lightning(9)槽退役(#2919独立类别删除) → "?" 占位, 归一化后不可达
  case PT::Fire: return "Fire";
  case PT::CloudMist: return "CloudMist";
  case PT::Smoke: return "Smoke";
  case PT::Firework: return "Firework";
  case PT::Splash: return "Splash";
  case PT::Ripple: return "Ripple";
  default: return "?";
  }
}

const char *objectKindEn(ObjectKind k) {
  switch (k) {
  case ObjectKind::Ground: return "Ground";
  case ObjectKind::Water: return "Water";
  case ObjectKind::Sky: return "Sky";
  case ObjectKind::Prop: return "Prop";
  case ObjectKind::Cloth: return "Cloth";
  case ObjectKind::Ornament: return "Ornament";
  case ObjectKind::Face: return "Face";
  case ObjectKind::Forest: return "Forest";
  case ObjectKind::Grass: return "Grass";
  default: return "?";
  }
}

// Auto-scale near-zero timings so values stay readable; track session peaks.
  enum TimingSlot : int {
  kTsPump = 0,
  kTsHit,
  kTsInput,
  kTsCursor,
  kTsPre,
  kTsPlugin,
  kTsPending,
  kTsNav,
  kTsUI,
  kTsPerfPanel,
  kTsPhys,
  kTsDxBegin,
  kTsVideo,
  kTsMesh,
  kTsPart,
  kTsImGui,
  kTs3D,
  kTsPresent,
  kTsOther,
  kTsCpuPhys,
  kTsCpuBake,
  kTsCount
};
struct TimingPeak {
  float peakMs = 0.f;
  float peakPct = 0.f;
};
TimingPeak s_timingPeaks[kTsCount] = {};

// (#2247/perf-rpc) 槽名表 — RPC快照输出的stage名(与面板perfTimeRow行对应)
static const char *const kTsNames[kTsCount] = {
    "pump",   "hit",     "input",   "cursor",  "pre",
    "plugin", "pending", "nav",     "ui",      "perfPanel",
    "phys",   "dxBegin", "video",   "mesh",    "particles",
    "imgui",  "render3d", "present", "other",  "cpuPhys",
    "cpuBake"};
static_assert(kTsCount == kPerfTimingSlots,
              "perf slot table out of sync with softbody_render.h");

// (#2247/perf-rpc) RPC侧步进率差分状态 — 仅 getPerfRpcSnapshot 持锁访问
uint64_t s_rpcRateCpu = 0, s_rpcRateGpu = 0;
double s_rpcRateStamp = -1e9;
float s_rpcCpuRate = 0, s_rpcGpuRate = 0;

// (#2247/perf-rpc) FramePerfTimings → 槽位数组(面板other行同款差额算法)
void fillStageNow(const FramePerfTimings &t, float *out /*[kTsCount]*/) {
  out[kTsPump] = t.pumpMs;
  out[kTsHit] = t.hitMs;
  out[kTsInput] = t.inputMs;
  out[kTsCursor] = t.cursorMs;
  out[kTsPre] = t.preMs;
  out[kTsPlugin] = t.pluginMs;
  out[kTsPending] = t.pendingMs;
  out[kTsNav] = t.navMs;
  out[kTsUI] = t.uiMs;
  out[kTsPerfPanel] = t.perfPanelMs;
  out[kTsPhys] = t.physMs;
  out[kTsDxBegin] = t.dxBeginMs;
  out[kTsVideo] = t.videoMs;
  out[kTsMesh] = t.meshMs;
  out[kTsPart] = t.partMs;
  out[kTsImGui] = t.imguiMs;
  out[kTs3D] = t.render3dMs;
  out[kTsPresent] = t.presentMs;
  float accounted = t.uiMs + t.hitMs + t.videoMs + t.pluginMs + t.physMs +
                    t.meshMs + t.partMs + t.imguiMs + t.presentMs + t.pumpMs +
                    t.inputMs + t.cursorMs + t.preMs + t.pendingMs + t.navMs +
                    t.dxBeginMs + t.perfPanelMs;
  out[kTsOther] = (t.frameMs > accounted) ? t.frameMs - accounted : 0.f;
  out[kTsCpuPhys] = getLastCpuSoftBodyPhysMs();
  out[kTsCpuBake] = getLastCpuSoftBodyBakeMs();
}

void fmtDurFixed(char *buf, size_t n, float ms) {
  if (ms >= 1.f)
    snprintf(buf, n, "%7.3fms", ms);
  else if (ms >= 1e-3f)
    snprintf(buf, n, "%7.1fus", ms * 1e3f);
  else
    snprintf(buf, n, "%7.0fns", ms * 1e6f);
}

void noteTimingPeak(TimingSlot slot, float ms, float frameMs) {
  // Same gate as FPS min/max: ignore warmup / unstable frames.
  if (!s_fpsAvgStable || slot < 0 || slot >= kTsCount)
    return;
  float pct = (frameMs > 1e-6f) ? (ms / frameMs * 100.f) : 0.f;
  if (ms > s_timingPeaks[slot].peakMs)
    s_timingPeaks[slot].peakMs = ms;
  if (pct > s_timingPeaks[slot].peakPct)
    s_timingPeaks[slot].peakPct = pct;
}

void perfTimeRow(const char *label, float ms, float frameMs, TimingSlot slot) {
  // (#2247/perf-rpc) 峰值更新已移至 updateFramePerfStats(每帧,持s_perfMtx)
  // — 此处仅展示, 消除主线程无锁写 s_timingPeaks 与 RPC快照读的竞争。
  (void)slot;
  float pct = (frameMs > 1e-6f) ? (ms / frameMs * 100.f) : 0.f;
  char cur[16];
  fmtDurFixed(cur, sizeof(cur), ms);
  if (!s_fpsAvgStable) {
    ImGui::Text("%-10s %s %5.1f%%  |   ----  ----", label, cur, pct);
    return;
  }
  const TimingPeak &pk = s_timingPeaks[slot];
  char peak[16];
  fmtDurFixed(peak, sizeof(peak), pk.peakMs);
  ImGui::Text("%-10s %s %5.1f%%  | %s %5.1f%%", label, cur, pct, peak,
              pk.peakPct);
}

void updateTimingPeaksFromFrame(const FramePerfTimings &t) {
  if (!s_fpsAvgStable)
    return;
  noteTimingPeak(kTsPump, t.pumpMs, t.frameMs);
  noteTimingPeak(kTsHit, t.hitMs, t.frameMs);
  noteTimingPeak(kTsInput, t.inputMs, t.frameMs);
  noteTimingPeak(kTsCursor, t.cursorMs, t.frameMs);
  noteTimingPeak(kTsPre, t.preMs, t.frameMs);
  noteTimingPeak(kTsPlugin, t.pluginMs, t.frameMs);
  noteTimingPeak(kTsPending, t.pendingMs, t.frameMs);
  noteTimingPeak(kTsNav, t.navMs, t.frameMs);
  noteTimingPeak(kTsUI, t.uiMs, t.frameMs);
  noteTimingPeak(kTsPerfPanel, t.perfPanelMs, t.frameMs);
  noteTimingPeak(kTsPhys, t.physMs, t.frameMs);
  noteTimingPeak(kTsDxBegin, t.dxBeginMs, t.frameMs);
  noteTimingPeak(kTsVideo, t.videoMs, t.frameMs);
  noteTimingPeak(kTsMesh, t.meshMs, t.frameMs);
  noteTimingPeak(kTsPart, t.partMs, t.frameMs);
  noteTimingPeak(kTsImGui, t.imguiMs, t.frameMs);
  noteTimingPeak(kTs3D, t.render3dMs, t.frameMs);
  noteTimingPeak(kTsPresent, t.presentMs, t.frameMs);
  float accounted = t.uiMs + t.hitMs + t.videoMs + t.pluginMs + t.physMs +
                    t.meshMs + t.partMs + t.imguiMs + t.presentMs + t.pumpMs +
                    t.inputMs + t.cursorMs + t.preMs + t.pendingMs + t.navMs +
                    t.dxBeginMs + t.perfPanelMs;
  float other = t.frameMs - accounted;
  if (other < 0.f)
    other = 0.f;
  noteTimingPeak(kTsOther, other, t.frameMs);
}

float fpsHistGetter(void *data, int idx) {
  (void)data;
  if (s_fpsHistCount <= 0)
    return 0.f;
  if (s_fpsHistCount < kFpsHistSize)
    return s_fpsHist[idx];
  int i = (s_fpsHistWrite + idx) % kFpsHistSize;
  return s_fpsHist[i];
}

void pushFps1sSample(float fps1s) {
  if (fps1s <= 0.f || fps1s > 1e6f)
    return;
  s_fpsLast1s = fps1s;
  s_fpsHist[s_fpsHistWrite] = fps1s;
  s_fpsHistWrite = (s_fpsHistWrite + 1) % kFpsHistSize;
  if (s_fpsHistCount < kFpsHistSize)
    s_fpsHistCount++;
  s_fpsSum1s += fps1s;
  s_fpsN1s++;

  // Stabilize average: EMA must stay within 5% for 3 consecutive seconds,
  // and we need at least 5 one-second samples.
  if (!s_fpsAvgStable) {
    if (s_fpsAvgEma <= 0.f)
      s_fpsAvgEma = fps1s;
    else
      s_fpsAvgEma = s_fpsAvgEma * 0.7f + fps1s * 0.3f;
    float rel = std::fabs(fps1s - s_fpsAvgEma) /
                (s_fpsAvgEma > 1.f ? s_fpsAvgEma : 1.f);
    if (s_fpsN1s >= 5 && rel < 0.05f)
      s_fpsStableStreak++;
    else
      s_fpsStableStreak = 0;
    if (s_fpsStableStreak >= 3) {
      s_fpsAvgStable = true;
      s_fpsMin = fps1s;
      s_fpsMax = fps1s;
      s_fpsMinMaxValid = true;
      // Drop any pre-stable noise; peaks start from this point.
      for (int i = 0; i < kTsCount; i++)
        s_timingPeaks[i] = {};
    }
  } else {
    if (!s_fpsMinMaxValid) {
      s_fpsMin = s_fpsMax = fps1s;
      s_fpsMinMaxValid = true;
    } else {
      if (fps1s < s_fpsMin)
        s_fpsMin = fps1s;
      if (fps1s > s_fpsMax)
        s_fpsMax = fps1s;
    }
    s_fpsAvgEma = s_fpsAvgEma * 0.85f + fps1s * 0.15f;
  }
}
} // namespace

bool isPerfPanelVisible() { return s_perfPanelVisible; }

void setPerfPanelVisible(bool visible) { s_perfPanelVisible = visible; }

float s_perfPanelDrawMs = 0.f;

void clearPerfPanelDrawMs() { s_perfPanelDrawMs = 0.f; }

float getPerfPanelDrawMs() { return s_perfPanelDrawMs; }

bool togglePerfPanel() {
  s_perfPanelVisible = !s_perfPanelVisible;
  if (s_perfPanelVisible) {
    SoftBodyDebugState sb = getSoftBodyDebugState();
    // (#2247/perf-rpc) s_lastProcSample 与RPC采样共享 — 持锁复位
    std::lock_guard<std::mutex> lk(s_perfMtx);
    s_rateCpuSteps = sb.cpuSteps;
    s_rateGpuSteps = sb.gpuSteps;
    s_rateStamp = g_viewer.currentTime;
    s_cpuStepsPerSec = s_gpuStepsPerSec = 0;
    s_lastProcSample = -1e9; // force refresh on open
  }
  return s_perfPanelVisible;
}

void updateFramePerfStats(const FramePerfTimings &t) {
  // (#2247/perf-rpc) RPC线程 getPerfRpcSnapshot 并发读 — 全部写入持锁
  std::lock_guard<std::mutex> lk(s_perfMtx);
  s_framePerf = t;

  float fps = (t.frameMs > 1e-4f) ? (1000.f / t.frameMs) : 0.f;
  if (fps > 0.f && fps < 1e6f)
    s_fpsInstant = fps;

  // Bucket frames into 1-second windows → one curve sample per second.
  double now = g_viewer.currentTime;
  if (now <= 0.0)
    now = s_fpsBucketStart >= 0.0 ? s_fpsBucketStart + t.frameMs * 1e-3
                                  : 0.0;
  if (s_fpsBucketStart < 0.0)
    s_fpsBucketStart = now;
  s_fpsBucketFrames++;
  s_fpsBucketMsSum += (t.frameMs > 0.f) ? t.frameMs : 0.0;

  while (now - s_fpsBucketStart >= 1.0) {
    float fps1s = 0.f;
    if (s_fpsBucketMsSum > 1e-3)
      fps1s = (float)(s_fpsBucketFrames * 1000.0 / s_fpsBucketMsSum);
    else if (s_fpsBucketFrames > 0)
      fps1s = (float)s_fpsBucketFrames; // fallback ~1s wall
    pushFps1sSample(fps1s);
    s_fpsBucketStart += 1.0;
    s_fpsBucketFrames = 0;
    s_fpsBucketMsSum = 0.0;
    // If we lagged multiple seconds, avoid stuffing empty samples forever.
    if (now - s_fpsBucketStart >= 1.0 && s_fpsBucketFrames == 0)
      s_fpsBucketStart = now;
  }

  // Process metrics while panel open (outside draw so UI timer stays honest).
#ifdef _WIN32
  if (s_perfPanelVisible && now - s_lastProcSample >= 0.5) {
    s_lastProcSample = now;
    sampleProcessPerf(now);
  }
#endif

  // Timing peaks only after FPS avg is stable (same gate as FPS min/max).
  updateTimingPeaksFromFrame(t);
  // (#2247/perf-rpc) cpuPhys/cpuBake 峰值原在面板 perfTimeRow 内更新
  // (仅面板开启时); 移此每帧跟踪且持锁, 面板关闭时RPC快照亦有峰值。
  noteTimingPeak(kTsCpuPhys, getLastCpuSoftBodyPhysMs(), t.frameMs);
  noteTimingPeak(kTsCpuBake, getLastCpuSoftBodyBakeMs(), t.frameMs);
}

const char *perfTimingSlotName(int slot) {
  if (slot < 0 || slot >= kTsCount)
    return nullptr;
  return kTsNames[slot];
}

bool getPerfRpcSnapshot(PerfRpcSnapshot &out) {
  out = PerfRpcSnapshot{};
  std::lock_guard<std::mutex> lk(s_perfMtx);
  out.frame = s_framePerf;
  fillStageNow(s_framePerf, out.stageNow);
  for (int i = 0; i < kTsCount; i++)
    out.peakMs[i] = s_timingPeaks[i].peakMs;
  out.fpsInstant = s_fpsInstant;
  out.fpsSmooth = (float)g_viewer.fps;
  out.fpsLast1s = s_fpsLast1s;
  out.fpsAvg = (s_fpsN1s > 0) ? (float)(s_fpsSum1s / (double)s_fpsN1s) : 0.f;
  out.fpsEma = s_fpsAvgEma;
  out.fpsMin = s_fpsMin;
  out.fpsMax = s_fpsMax;
  out.fpsStable = s_fpsAvgStable;
  out.minMaxValid = s_fpsMinMaxValid;
  out.fpsHistCount = s_fpsHistCount;
  for (int i = 0; i < s_fpsHistCount && i < kPerfFpsHistSize; i++)
    out.fpsHist[i] = fpsHistGetter(nullptr, i);

  // 柔体步进率 — 原子计数差分(≥1s刷新), 不依赖性能面板开启
  {
    SoftBodyDebugState sb = getSoftBodyDebugState();
    double now = platformGetTime();
    double dt = now - s_rpcRateStamp;
    if (dt >= 1.0) {
      if (s_rpcRateStamp > -1e8 && dt > 0) {
        s_rpcCpuRate = (float)((double)(sb.cpuSteps - s_rpcRateCpu) / dt);
        s_rpcGpuRate = (float)((double)(sb.gpuSteps - s_rpcRateGpu) / dt);
      }
      s_rpcRateCpu = sb.cpuSteps;
      s_rpcRateGpu = sb.gpuSteps;
      s_rpcRateStamp = now;
    }
    out.cpuStepsPerSec = s_rpcCpuRate;
    out.gpuStepsPerSec = s_rpcGpuRate;
  }

#ifdef _WIN32
  // 进程指标 — 面板关闭时现场采样(PDH较慢, ≥1s限频; 面板开启时由
  // updateFramePerfStats 以0.5s节奏保鲜, 此处不重复采)。
  if (!s_perfPanelVisible) {
    double now = platformGetTime();
    if (now - s_lastProcSample >= 1.0) {
      s_lastProcSample = now;
      sampleProcessPerf(now);
    }
  }
#endif
  out.cpuPercent = s_procPerf.cpuPercent;
  out.workingSet = s_procPerf.workingSet;
  out.privateBytes = s_procPerf.privateBytes;
  out.peakWorkingSet = s_procPerf.peakWorkingSet;
  out.vramBudget = s_procPerf.vramBudget;
  out.vramUsage = s_procPerf.vramUsage;
  out.vramDedicated = s_procPerf.vramDedicated;
  out.threadCount = s_procPerf.threadCount;
  out.handleCount = s_procPerf.handleCount;
  memcpy(out.gpuName, s_procPerf.gpuName, sizeof(out.gpuName));
  out.gpuUtilPercent = s_procPerf.gpuUtilPercent;
  out.procValid = s_procPerf.valid;
  return true;
}

void drawPerfPanel() {
  // 统一吸附管理器 (#2603): 默认(12,12)不变, 可拖拽至图片边缘吸附跟随
  static psnap::Ctx s_snapCtx = [] {
    psnap::Ctx c;
    c.keepPosAcrossReopen = true;  // 同原FirstUseEver语义
    return c;
  }();
  // Closed => zero ImGui / zero analysis work.
  if (!s_perfPanelVisible) {
    psnap::close(s_snapCtx);
    return;
  }

  const double tDraw0 = platformGetTime();

  SoftBodyDebugState sb = getSoftBodyDebugState();
  const char *backend =
      sb.forceCPU ? "CPU" : (sb.gpuInited ? "GPU" : "NONE");
  const char *mode = g_viewer.isMusic ? "music"
      : (g_viewer.isVideo || g_viewer.isAnimatedGif) ? "video" : "image";
  const FramePerfTimings &fp = s_framePerf;
  float accounted = fp.uiMs + fp.hitMs + fp.videoMs + fp.pluginMs + fp.physMs +
                    fp.meshMs + fp.partMs + fp.imguiMs + fp.presentMs +
                    fp.pumpMs + fp.inputMs + fp.cursorMs + fp.preMs +
                    fp.pendingMs + fp.navMs + fp.dxBeginMs + fp.perfPanelMs;
  float otherMs = fp.frameMs - accounted;
  if (otherMs < 0.f)
    otherMs = 0.f;

  // Step rate (~1 Hz refresh) while open only.
  {
    double now = g_viewer.currentTime;
    double dt = now - s_rateStamp;
    if (dt >= 1.0) {
      s_cpuStepsPerSec =
          (float)((double)(sb.cpuSteps - s_rateCpuSteps) / dt);
      s_gpuStepsPerSec =
          (float)((double)(sb.gpuSteps - s_rateGpuSteps) / dt);
      s_rateCpuSteps = sb.cpuSteps;
      s_rateGpuSteps = sb.gpuSteps;
      s_rateStamp = now;
    }
  }

  // 统一吸附管理器 (#2603): 定位/吸附/跟随
  psnap::frame(s_snapCtx, {/*snapX*/ 0, /*snapY*/ 0,
                           /*freeX*/ 12.0f, /*freeY*/ 12.0f,
                           /*estW*/ uiPx(480), /*estH*/ uiPx(300),
                           /*name*/ "perf"});
  // Fixed-ish panel size: plot fills THIS window, not the screen.
  // (AlwaysAutoResize + wide PlotLines previously inflated to near full-screen.)
  // 面板宽度自适应字号 (基准480/400/720 × uiPanelScale, 字体放大等比放大防裁切)
  ImGui::SetNextWindowSize(ImVec2(uiPx(480), 0), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSizeConstraints(ImVec2(uiPx(400), uiPx(160)),
                                      ImVec2(uiPx(720), FLT_MAX));
  ImGui::SetNextWindowBgAlpha(0.88f);
  ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoCollapse;
  if (!ImGui::Begin("Performance", &s_perfPanelVisible, flags)) {
    psnap::end(s_snapCtx);
    ImGui::End();
    return;
  }

  // ---- Frame / FPS ----
  float fpsAvg = (s_fpsN1s > 0) ? (float)(s_fpsSum1s / (double)s_fpsN1s) : 0.f;
  char uptimeBuf[32];
  double uptime = (g_viewer.startTime > 0)
                      ? (g_viewer.currentTime - g_viewer.startTime)
                      : 0.0;
  fmtUptime(uptimeBuf, sizeof(uptimeBuf), uptime);

  ImGui::Text("FPS          %6.1f   (smooth %.0f)   1s %6.1f", s_fpsInstant,
              g_viewer.fps, s_fpsLast1s);
  if (s_fpsAvgStable && s_fpsMinMaxValid)
    ImGui::Text("FPS stats    avg %6.1f   min %6.1f   max %6.1f", fpsAvg,
                s_fpsMin, s_fpsMax);
  else if (s_fpsN1s > 0)
    ImGui::Text("FPS stats    avg %6.1f   min/max (stabilizing %d/3)", fpsAvg,
                s_fpsStableStreak);
  else
    ImGui::TextUnformatted("FPS stats    (collecting 1s samples...)");

  // Curve width = current panel content width (not screen).
  {
    const float yAxisW = 40.f;
    const float xAxisH = ImGui::GetTextLineHeight();
    const float plotH = 80.f;
    float plotW = ImGui::GetContentRegionAvail().x - yAxisW;
    if (plotW < 120.f)
      plotW = 120.f;

    float yMax = 60.f;
    for (int i = 0; i < s_fpsHistCount; i++) {
      float v = fpsHistGetter(nullptr, i);
      if (v > yMax)
        yMax = v;
    }
    yMax = std::ceil(yMax / 10.f) * 10.f;
    if (yMax < 30.f)
      yMax = 30.f;

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 axisCol = ImGui::GetColorU32(ImGuiCol_TextDisabled);

    ImVec2 cursor = ImGui::GetCursorScreenPos();
    {
      char tMax[16], tMid[16];
      snprintf(tMax, sizeof(tMax), "%.0f", yMax);
      snprintf(tMid, sizeof(tMid), "%.0f", yMax * 0.5f);
      ImVec2 tsMax = ImGui::CalcTextSize(tMax);
      ImVec2 tsMid = ImGui::CalcTextSize(tMid);
      ImVec2 ts0 = ImGui::CalcTextSize("0");
      dl->AddText(ImVec2(cursor.x + yAxisW - tsMax.x - 3.f, cursor.y), axisCol,
                  tMax);
      dl->AddText(ImVec2(cursor.x + yAxisW - tsMid.x - 3.f,
                         cursor.y + plotH * 0.5f - tsMid.y * 0.5f),
                  axisCol, tMid);
      dl->AddText(ImVec2(cursor.x + yAxisW - ts0.x - 3.f,
                         cursor.y + plotH - ts0.y),
                  axisCol, "0");
    }

    ImGui::Dummy(ImVec2(yAxisW, plotH));
    ImGui::SameLine(0, 0);
    ImVec2 plotMin = ImGui::GetCursorScreenPos();
    if (s_fpsHistCount > 1) {
      ImGui::PlotLines("##fpscurve", fpsHistGetter, nullptr, s_fpsHistCount, 0,
                       nullptr, 0.f, yMax, ImVec2(plotW, plotH));
    } else {
      ImGui::Dummy(ImVec2(plotW, plotH));
      dl->AddRectFilled(plotMin,
                        ImVec2(plotMin.x + plotW, plotMin.y + plotH),
                        ImGui::GetColorU32(ImGuiCol_FrameBg));
      dl->AddText(ImVec2(plotMin.x + 8, plotMin.y + plotH * 0.5f - 6), axisCol,
                  "1 sample / sec");
    }

    int span = s_fpsHistCount > 0 ? s_fpsHistCount : kFpsHistSize;
    char left[16], mid[16];
    snprintf(left, sizeof(left), "-%ds", span);
    snprintf(mid, sizeof(mid), "-%ds", span / 2);
    ImVec2 tsMid = ImGui::CalcTextSize(mid);
    ImVec2 tsNow = ImGui::CalcTextSize("now");
    dl->AddText(ImVec2(plotMin.x, plotMin.y + plotH + 2.f), axisCol, left);
    dl->AddText(ImVec2(plotMin.x + plotW * 0.5f - tsMid.x * 0.5f,
                       plotMin.y + plotH + 2.f),
                axisCol, mid);
    dl->AddText(ImVec2(plotMin.x + plotW - tsNow.x, plotMin.y + plotH + 2.f),
                axisCol, "now");
    ImGui::Dummy(ImVec2(0, xAxisH + 4.f));
  }

  ImGui::Text("Uptime       %s", uptimeBuf);
  if (fp.frameMs >= 1.f)
    ImGui::Text("Frame        %.3f ms", fp.frameMs);
  else
    ImGui::Text("Frame        %.1f us", fp.frameMs * 1e3f);
  ImGui::Text("Mode         %s", mode);
  ImGui::Text("VSync        %s", g_config.vsync ? "ON" : "OFF");
  ImGui::Text("Display      %.0fx%.0f  scale %.3f", g_viewer.screenW,
              g_viewer.screenH, g_viewer.scale);
  ImGui::Text("Image        %dx%d  base %.0fx%.0f", g_viewer.currentNaturalW,
              g_viewer.currentNaturalH, g_viewer.baseW, g_viewer.baseH);

  // ---- Process / GPU (sampled while open) ----
  ImGui::Separator();
  ImGui::TextUnformatted("Process");
#ifdef _WIN32
  if (s_procPerf.valid) {
    char ws[32], priv[32], peak[32], vramU[32], vramB[32], vramD[32];
    fmtBytes(ws, sizeof(ws), s_procPerf.workingSet);
    fmtBytes(priv, sizeof(priv), s_procPerf.privateBytes);
    fmtBytes(peak, sizeof(peak), s_procPerf.peakWorkingSet);
    fmtBytes(vramU, sizeof(vramU), s_procPerf.vramUsage);
    fmtBytes(vramB, sizeof(vramB), s_procPerf.vramBudget);
    fmtBytes(vramD, sizeof(vramD), s_procPerf.vramDedicated);
    ImGui::Text("CPU          %6.1f %%", s_procPerf.cpuPercent);
    ImGui::Text("RAM WS       %8s   private %8s   peak %8s", ws, priv, peak);
    ImGui::Text("Threads      %u   handles %u", s_procPerf.threadCount,
                s_procPerf.handleCount);
    if (s_procPerf.gpuName[0])
      ImGui::Text("GPU          %s", s_procPerf.gpuName);
    if (s_procPerf.gpuUtilPercent >= 0.f)
      ImGui::Text("GPU util     %6.1f %%", s_procPerf.gpuUtilPercent);
    else
      ImGui::TextUnformatted("GPU util     n/a");
    ImGui::Text("VRAM         %8s / %8s  (adapter %8s)", vramU, vramB, vramD);
  } else {
    ImGui::TextUnformatted("(sampling...)");
  }
#else
  ImGui::TextUnformatted("(Windows only)");
#endif

  ImGui::Separator();
  ImGui::TextUnformatted("Timing");
  if (!s_fpsAvgStable)
    ImGui::TextDisabled("peaks wait until FPS avg stabilizes (%d/3)",
                        s_fpsStableStreak);
  ImGui::TextDisabled("%-10s %8s %5s  | %8s %5s", "stage", "now", "%", "peak",
                      "pk%");
  perfTimeRow("Msg pump", fp.pumpMs, fp.frameMs, kTsPump);
  perfTimeRow("Hit-test", fp.hitMs, fp.frameMs, kTsHit);
  // KB/Mouse = keyboard + mouse buttons/drag (not cursor poll)
  perfTimeRow("KB/Mouse", fp.inputMs, fp.frameMs, kTsInput);
  // Cursor = GetCursorPos / WindowFromPoint / hide (was inside KB/Mouse)
  perfTimeRow("Cursor", fp.cursorMs, fp.frameMs, kTsCursor);
  perfTimeRow("Pre", fp.preMs, fp.frameMs, kTsPre);
  perfTimeRow("Plugin", fp.pluginMs, fp.frameMs, kTsPlugin);
  perfTimeRow("Pending", fp.pendingMs, fp.frameMs, kTsPending);
  perfTimeRow("Navigate", fp.navMs, fp.frameMs, kTsNav);
  perfTimeRow("UI", fp.uiMs, fp.frameMs, kTsUI);
  perfTimeRow("Perf panel", fp.perfPanelMs, fp.frameMs, kTsPerfPanel);
  perfTimeRow("Physics", fp.physMs, fp.frameMs, kTsPhys);
  perfTimeRow("DX begin", fp.dxBeginMs, fp.frameMs, kTsDxBegin);
  perfTimeRow("Video", fp.videoMs, fp.frameMs, kTsVideo);
  perfTimeRow("Mesh", fp.meshMs, fp.frameMs, kTsMesh);
  perfTimeRow("Particles", fp.partMs, fp.frameMs, kTsPart);
  perfTimeRow("ImGui", fp.imguiMs, fp.frameMs, kTsImGui);
  perfTimeRow("3D total", fp.render3dMs, fp.frameMs, kTs3D);
  perfTimeRow("Present", fp.presentMs, fp.frameMs, kTsPresent);
  perfTimeRow("Other", otherMs, fp.frameMs, kTsOther);

  // ---- Adaptive quality ----
  ImGui::Separator();
  ImGui::TextUnformatted("Adaptive quality");
  {
    aq::DiagState ad = aq::diagState();
    static const char *modeNames[5] = {"none", "low", "mid", "high", "auto"};
    int m = aq::mode();
    const char *mn = (m >= 0 && m <= 4) ? modeNames[m] : "?";
    bool shadowOffNow = aq::shadowOff();
    ImGui::Text("Mode        %-5s level=%d/12  shadow=%s  particles=x/%d  "
                "rippleCap=%d",
                mn, ad.level, shadowOffNow ? "off" : "on", ad.particleLevel,
                ad.rippleCap);
    if (m == (int)aq::Mode::Auto) {
      // #2344: 1秒窗口平均帧率驱动; 来回调节固定后冻结决策
      // #2562: 封顶档(pinned)按"贴住上限"判升档, 阈值显示有效值
      ImGui::Text("Auto        fx=%s  1s avg %5.1f fps  up%s%.0f down<%.0f",
                  modeNames[ad.autoFx], ad.windowFps,
                  ad.capPinned ? ">=" : ">", ad.upFps, ad.downFps);
      ImGui::TextDisabled("            %s", ad.autoFixed
                          ? "(oscillation fixed, decisions frozen)"
                          : "(1s-window driven)");
    } else {
      ImGui::TextDisabled("             (fixed mode, auto decisions frozen)");
    }
  }

  // ---- Softbody ----
  ImGui::Separator();
  ImGui::TextUnformatted("Softbody");
  ImGui::Text("Backend      %s", backend);
  ImGui::Text("Flags        forceCPU=%d gpuInit=%d gpuActive=%d uploaded=%d",
              (int)sb.forceCPU, (int)sb.gpuInited, (int)sb.gpuActive,
              (int)sb.gpuUploaded);
  ImGui::Text("State        active=%d hybrid=%d fullMesh=%d awaiting=%d",
              (int)sb.active, (int)sb.hybridMode, (int)g_softbody.fullMeshMode,
              (int)sb.awaitingRebuild);
  ImGui::Text("Enable       sb=%d cloth=%d override=%d forceDis=%d",
              (int)g_config.sbEnabled, (int)g_config.clothEnabled,
              (int)sb.clothOverride, (int)sb.clothForceDisable);
  ImGui::Text("Grid         physDiv=%d meshDiv=%d verts=%d", sb.physDiv,
              sb.meshDiv, g_softbody.vertexCount);
  ImGui::Text("Sim          particles=%d active=%zu constraints=%zu colors=%zu",
              sb.particleCount, g_softbody.activeIndices.size(),
              g_softbody.constraints.size(), g_softbody.conColorCounts.size());
  ImGui::Text("SB curves    deform=%zu bind=%zu", g_softbody.curves.size(),
              g_softbody.bindCurves.size());
  ImGui::Text("Iters        sb=%d collide=%d deformCD=%d",
              g_config.sbIterations, g_config.sbCollisionIterations,
              sb.deformCountdown);
  ImGui::Text("Steps        cpu=%llu (%.1f/s)  gpu=%llu (%.1f/s)",
              (unsigned long long)sb.cpuSteps, s_cpuStepsPerSec,
              (unsigned long long)sb.gpuSteps, s_gpuStepsPerSec);
  ImGui::Text("Wind breeze  x%+8.4f z%+8.4f  %s", getBreezeForceX(),
              getBreezeForceZ(), isBreezeActive() ? "on " : "off");
  ImGui::Text("Wind airwave x%+8.4f z%+8.4f  %s", getDirectWindForceX(),
              getDirectWindForceZ(), isDirectWindActive() ? "on " : "off");
  ImGui::Text("Wind cloth   x%+8.4f z%+8.4f  %s", getClothWindForceX(),
              getClothWindForceZ(), isClothWindActive() ? "on " : "off");
  if (sb.forceCPU) {
    ImGui::Text("CPU workers  %u  pool %.1fx", getCpuSoftBodyWorkerCount(),
                getCpuPoolSelfTestSpeedup());
    perfTimeRow("CPU phys", getLastCpuSoftBodyPhysMs(), s_framePerf.frameMs,
                kTsCpuPhys);
    perfTimeRow("CPU bake", getLastCpuSoftBodyBakeMs(), s_framePerf.frameMs,
                kTsCpuBake);
  }

  // ---- Particles (CPU-side cached stats only; no GPU readback) ----
  ImGui::Separator();
  ImGui::TextUnformatted("Particles");
  {
    bool uiOpen =
        particles::g_particleUI && particles::g_particleUI->isUIVisible();
    size_t savedN = 0;
    auto pit = g_overlay.imageParticles.find(g_overlay.currentImage);
    if (pit != g_overlay.imageParticles.end())
      savedN = pit->second.size();
    ImGui::Text("UI          %s   savedConfigs=%zu", uiOpen ? "open" : "closed",
                savedN);

    if (!particles::g_particleSystem) {
      ImGui::TextUnformatted("System      (not initialized)");
    } else {
      auto &ps = *particles::g_particleSystem;
      const auto &st = ps.getStats();
      const auto &env = ps.getEnvironment();
      int emN = ps.getEmitterCount();
      ImGui::Text("System      alive=%d / max=%d  emitters=%d  emitAcc=%d",
                  st.activeParticles, st.maxParticles, emN, st.emitAccumulator);
      ImGui::Text("Env extwind  %+8.4f %+8.4f  gturb=%6.3f  gwind=(%.1f,%.1f)@%.0f°  view=%5.2f  scene=%d",
                  env.breezeWindX + env.airwaveWindX,
                  env.breezeWindZ + env.airwaveWindZ, env.globalTurb,
                  env.globalWindX, env.globalWindY, env.globalWindDirDeg,
                  ps.getViewAngle(), (int)ps.hasSceneBg());
      // 粒子面板风已废除 — emitter风=外部注入extWind(天气/RPC); 湍流=全局
      constexpr int kMaxEmRows = 12;
      int shown = 0;
      for (int i = 0; i < emN && shown < kMaxEmRows; i++) {
        const auto &em = ps.getEmitter(i);
        if (em.type >= (int)particles::ParticleType::Count)
          continue;
        ImGui::Text("  em%-2d %-10s rate=%.1f max=%d size=%.0f life=%.1f "
                    "windF=%.2f ext=(%.1f,%.1f) tex=%d",
                    i, particleTypeEn((particles::ParticleType)em.type), em.emitRate, em.maxParticles,
                    em.sizeOverride, em.lifeOverride, em.windFactorOverride,
                    em.extWindX, em.extWindY,
                    em.textureIndex);
        shown++;
      }
      if (emN > shown)
        ImGui::Text("  ... +%d emitters", emN - shown);
    }

    if (savedN > 0) {
      const auto &list = pit->second;
      constexpr int kMaxCfg = 8;
      int n = (int)std::min(savedN, (size_t)kMaxCfg);
      for (int i = 0; i < n; i++) {
        const auto &s = list[i];
        ImGui::Text("  cfg%-2d type=%d preset=%d count=%d rate=%.1f "
                    "size=%.0f",
                    i, s.selectedType, s.preset, s.particleCount,
                    s.paramEmitRate, s.paramSize);
      }
      if ((int)savedN > n)
        ImGui::Text("  ... +%d configs", (int)savedN - n);
    }
  }

  // ---- Overlay / curves ----
  ImGui::Separator();
  ImGui::TextUnformatted("Overlay");
  {
    const auto &curves = g_overlay.currentCurves();
    int kindCount[(int)ObjectKind::Count] = {};
    int nPhys = 0;
    for (const auto &c : curves) {
      int k = (int)c.objectKind;
      if (k >= 0 && k < (int)ObjectKind::Count)
        kindCount[k]++;
      if (c.physics.active)
        nPhys++;
    }
    ImGui::Text("Visible      %s   total=%zu  localPhys=%d",
                g_overlay.visible ? "yes" : "no", curves.size(), nPhys);

    char kindsBuf[192];
    size_t pos = 0;
    kindsBuf[0] = '\0';
    for (int k = 0; k < (int)ObjectKind::Count; k++) {
      if (kindCount[k] <= 0)
        continue;
      int n = snprintf(kindsBuf + pos, sizeof(kindsBuf) - pos, "%s%s=%d",
                       pos ? "  " : "", objectKindEn((ObjectKind)k),
                       kindCount[k]);
      if (n < 0 || (size_t)n >= sizeof(kindsBuf) - pos)
        break;
      pos += (size_t)n;
    }
    ImGui::Text("Kinds       %s", pos ? kindsBuf : "(none)");
  }

  psnap::end(s_snapCtx);
  ImGui::End();
  s_perfPanelDrawMs = (float)((platformGetTime() - tDraw0) * 1000.0);
}
