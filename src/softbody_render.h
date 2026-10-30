#pragma once
// ============================================================================
// softbody_render.h — 布料变形集成层
//
// 在渲染图片之前调用 updateSoftBody() 修改图片网格顶点。
// 图片渲染网格直接被布料变形，不需要额外Mesh。
// ============================================================================
#include "render_backend.h"

struct ViewerState;

/// 初始化布料渲染（获取网格信息，初始化deformer）
void initSoftBodyRender();

/// (#11319) 安装/分享程序版: initSoftBodyRender 延迟预热后再启动 —
/// 由 sidecar 解析后确认内容含布料特效(或用户运行期开启)时调用;
/// 幂等(已启动/开发版路径无操作)。开发/已安装版不受影响(启动即预热)。
void warmupSoftBodyIfDeferred();

/// GPU物理引擎是否就绪（异步初始化完成）
bool isSoftBodyGPUReady();

/// 强制使用 CPU 物理路径（命令行 --cpu）
/// 必须在 initSoftBodyRender 之前调用。
void setForceCPUSoftBody(bool enabled);
bool isForceCPUSoftBody();

/// 性能面板 (默认关闭; Ctrl+P 切换, 可在键鼠设置自定义)
bool isPerfPanelVisible();
bool togglePerfPanel();
void setPerfPanelVisible(bool visible);
void drawPerfPanel();

/// 主循环每帧分项耗时 (毫秒). 赋值极轻; 面板关闭时也只写这份快照。
struct FramePerfTimings {
  float frameMs = 0;
  float uiMs = 0, hitMs = 0, videoMs = 0, pluginMs = 0;
  float physMs = 0, meshMs = 0, partMs = 0, imguiMs = 0;
  float render3dMs = 0, presentMs = 0;
  // Previously lumped into "Other" (~30%):
  float pumpMs = 0;    // PeekMessage + raw input
  float inputMs = 0;   // keyboard + mouse buttons/drag
  float cursorMs = 0;  // GetCursorPos / WindowFromPoint / cursor hide
  float preMs = 0;     // particle/video pending, format scan, etc.
  float pendingMs = 0; // async image texture load
  float navMs = 0;     // deferred showImage
  float dxBeginMs = 0; // dx11BeginFrame + Clear
  // Observer: drawPerfPanel cost (split out of uiMs so opening the panel
  // does not inflate the "UI" stage %).
  float perfPanelMs = 0;
};
void updateFramePerfStats(const FramePerfTimings &t);

/// (#2247/perf-rpc) 帧分项峰值槽位数 — 与性能面板 TimingSlot 枚举对齐
/// (cpp 内 static_assert 防漂移)。槽名见 perfTimingSlotName()。
constexpr int kPerfTimingSlots = 21;
constexpr int kPerfFpsHistSize = 60; // 60 秒 1s 均值历史(同面板曲线)

/// (#2247/perf-rpc) 性能聚合快照 — RPC perf.stats 数据源。
/// 主线程每帧写入(updateFramePerfStats 持锁), RPC线程经 getPerfRpcSnapshot
/// 拷贝读取。面板关闭时 proc 指标由 accessor 现场采样(≥1s 限频)。
struct PerfRpcSnapshot {
  FramePerfTimings frame;             // 最新一帧分项(原始字段)
  float stageNow[kPerfTimingSlots] = {};  // 槽位当前值ms(含other/cpuPhys/cpuBake)
  float peakMs[kPerfTimingSlots] = {};    // 稳定后会话峰值ms
  float fpsInstant = 0;   // 1000/frameMs
  float fpsSmooth = 0;    // g_viewer.fps(平滑)
  float fpsLast1s = 0;    // 最近完成1s均值
  float fpsAvg = 0;       // 生命周期1s样本总均值
  float fpsEma = 0, fpsMin = 0, fpsMax = 0;
  bool  fpsStable = false, minMaxValid = false;
  int   fpsHistCount = 0;
  float fpsHist[kPerfFpsHistSize] = {}; // 最旧→最新
  // 进程指标(面板数据源同款)
  float cpuPercent = 0;
  uint64_t workingSet = 0, privateBytes = 0, peakWorkingSet = 0;
  uint64_t vramBudget = 0, vramUsage = 0, vramDedicated = 0;
  unsigned threadCount = 0, handleCount = 0;
  char  gpuName[128] = {};
  float gpuUtilPercent = -1; // <0 = n/a
  bool  procValid = false;
  // 柔体步进率(steps/s, 原子计数差分, 不依赖面板开启)
  float cpuStepsPerSec = 0, gpuStepsPerSec = 0;
};
/// 线程安全拷贝聚合快照。永远返回 true(预留失败语义)。
bool getPerfRpcSnapshot(PerfRpcSnapshot &out);
/// 帧分项槽名(与面板 perfTimeRow 行名一致, ASCII无空格), 越界返回 nullptr
const char *perfTimingSlotName(int slot);

/// Call before UI pass; drawPerfPanel fills it; main loop reads after.
void clearPerfPanelDrawMs();
float getPerfPanelDrawMs();

/// CPU 柔体诊断数值 (性能面板 / 日志)
float getLastCpuSoftBodyPhysMs();
float getLastCpuSoftBodyBakeMs();
float getCpuPoolSelfTestSpeedup();
unsigned getCpuSoftBodyWorkerCount();

/// 同步完成首次物理rebuild + GPU上传 + 首次物理步进
/// 用于waitPhysicsReady=true时，在主循环前准备就绪
/// 返回true表示物理已就绪，首帧即可显示带物理效果
bool prepareFirstFramePhysics();

/// 非阻塞启动首次 rebuild (hybrid 异步线程)。
/// 可与粒子初始化等重活并行，随后再调用 prepareFirstFramePhysics 等待收尾。
void kickFirstFramePhysics();

/// 首帧 Present 后短暂忽略“仅 textureId 变化”的 rebuild, 防止出图后立刻被拍平再卡一枪
void suppressTextureRebuildFrames(int frames);

/// 标记"纹理仅内容替换" (如 hi-res 升级: 同一张图, 分辨率变化).
/// 下次 checkSoftBodyRebuild 看到 textureId 变化时:
///   - 同步 s_lastTextureId = textureId (允许渲染, 不 hold frame)
///   - 但不触发 rebuild (mesh UV 是归一化的, 分辨率变化无需重建)
///   - 不触发 applyImpulse (避免双重冲击)
/// 这是一次性消费标记.
void noteTextureContentOnlySwap();

/// 直接同步 s_lastTextureId = g_viewer.textureId (编辑器退出时调用).
/// 不依赖物理step运行, 立即让 isFullClothDisplayReady() 纹理门禁通过,
/// 避免编辑器退出时因物理尚未step导致 s_lastTextureId 未同步而黑屏闪烁.
void syncLastTextureId();

/// 程序化修改线框后强制下帧 rebuild (overlay_rpc.cpp 调用).
/// 曲线数量/属性hash检测覆盖不到"同数量锚点修改"等场景, 由本函数兜底;
/// 与手绘拖拽(松开0.3s后rebuild)行为对齐, 幂等无副作用。主线程调用。
void noteCurvesExternallyModified();

/// 每帧调用：物理步进 + 更新图片网格VBO
void updateSoftBody(float dt);

/// 渲染前检查：曲线变更时重建布料。返回 true 表示本帧触发了重建。
bool checkSoftBodyRebuild();

/// 设置GPU端交互参数 (每帧调用, 由input_handler设置)
void setGPUInteraction(int type, float u, float v, float strength, float radius,
                       float targetX, float targetY, float dragStr);
/// 清除GPU端交互 (每帧物理步进后自动调用)
void clearGPUInteraction();

/// 微风开关切换 (键鼠可绑定调用, 返回切换后状态; 默认无键)
bool toggleWind();

/// 直接设置微风运行时开关 (调用方已写 g_config.windEnabled 的场景,
/// 如插件API physics.set_wind — 只写config不同步运行时开关会无效)
void setWindEnabled(bool enabled);

/// 获取微风运行时开关状态
bool isWindEnabled();

/// 设置直接风力覆盖 (插件声浪系统调用)
/// 当 active=true 时, 跳过微风随机触发逻辑, 直接使用 forceX/forceZ 作为风力
/// (#11549/#11550 3D风向: forceX=世界X(右), forceZ=世界Z(画面深处); 无垂直分量)
/// 当 active=false 时, 恢复微风正常逻辑
/// wavelength/frequency: 声浪波纹参数 (<=0 表示使用微风默认值)
void setDirectWind(bool active, float forceX, float forceZ,
                   float wavelength = 0, float frequency = 0);

/// Force-enable full-image cloth (plugin airwave system)
/// When true, cloth is active even if clothEnabled=false and no curves exist
void setClothOverride(bool enabled);

/// Force-disable full-image cloth (plugin airwave system)
/// When true, cloth particles are frozen even if clothEnabled=true
/// Used when airwave idleMult=0 (e.g. curves exist → no full-image cloth needed)
void setClothForceDisable(bool disabled);

/// --always-clothes: 严格只要全图布料；禁止关掉全图布料 / 禁止平面图抢先 Present
void setAlwaysClothes(bool enabled);
bool alwaysClothes();

/// 全图布料是否已可安全上屏（deform 已绑定、非 rebuild/平坦 VBO 窗口）
/// clothEnabled（默认开）时生效；关闭布料则允许平面图
bool isFullClothDisplayReady();

/// 天空/海洋后处理 pass 布料变形场 (#2191 跟随全图布料晃动)。
/// 返回主图 VS 同款 deform SRV (DX11: ID3D11ShaderResourceView*,
/// StructuredBuffer<float4>, div² 顶点, idx=j*div+i, xy=变形后局部NDC,
/// rest=(i/(div-1)*2-1, j/(div-1)*2-1)) 并经 div 输出网格分度;
/// 布料未激活/GPU未就绪/--cpu 路径返回 nullptr (调用方跳过校正)。
void *getDeformFieldForPostFX(int &div);

/// 设置布料专用风力 (插件声浪系统气动方向)
/// 独立于direct_wind，仅作用于全图布料粒子，不影响曲线柔体
void setClothWind(bool active, float forceX, float forceZ);

/// 封面切换后重置拖拽速度追踪状态。
void resetClothDragTracking();

/// 获取声浪directWind状态 (测试诊断用)
bool isDirectWindActive();
float getDirectWindForceX();
float getDirectWindForceY();   // 恒0 (#11549 3D水平风无垂直分量)
float getDirectWindForceZ();   // 世界Z分量(画面深处)
bool isClothWindActive();
float getClothWindForceX();
float getClothWindForceY();    // 恒0 (同上)
float getClothWindForceZ();

/// 获取微风当前enveloped力 (供粒子系统叠加使用)
bool isBreezeActive();
float getBreezeForceX();
float getBreezeForceY();   // 恒0 (#11549 3D水平风无垂直分量)
float getBreezeForceZ();   // 世界Z分量(画面深处)
/// 恒定风分量 (#2518R3: 全水面涟漪专用 — 间歇风/声浪不进涟漪, 无消费者门)
float getBreezeSteadyForceX();
float getBreezeSteadyForceZ();
/// 微风力度 → 粒子数量/发射率倍率 (1=无风, 峰值力度 → 16)
float getBreezeEmitMult();

/// 当前图片平滑拖动速度 (柔体惯性同源, imageVel 空间; 供挂饰GPU摆动用)
/// 拖动图片时非零, 静止时趋0; 停止拖动后自然衰减(smoothFactor=0.3低通)
float getSoftBodyImageVelX();
float getSoftBodyImageVelY();

/// 柔体最终合成风力 (微风+直接风叠加, 已含sin包络, 已用per-image参数;
/// "统一使用最后的力度输出"原则 — 挂饰GPU摆动与柔体取同一份力)
bool isSoftBodyWindActive();
float getSoftBodyWindForceX();
float getSoftBodyWindForceY();

/// 布料内部调试状态（测试诊断用）
struct SoftBodyDebugState {
  bool active;            // g_softbody.active — 布料是否激活
  bool gpuActive;         // s_gpuActive — deform buffer是否绑定到VS（冲击事件标志）
  bool gpuUploaded;       // s_gpuUploaded — GPU数据已上传
  bool awaitingRebuild;   // s_awaitingAsyncRebuild — 是否在等待异步rebuild
  int deformCountdown;    // s_deformClearCountdown — deform清除倒计时
  int particleCount;      // g_softbody.particleCount — 物理质点数
  bool hybridMode;        // g_softbody.hybridMode — 混合模式(有曲线)
  bool clothForceDisable; // s_clothForceDisable — 声浪系统强制禁用全图布料
  bool clothOverride;     // s_clothOverride — 声浪系统强制启用全图布料
  int physDiv;            // g_softbody.physDiv — 物理网格密度
  int meshDiv;            // s_meshDiv — 渲染网格密度
  bool forceCPU;          // --cpu 强制 CPU 柔体
  bool gpuInited;         // s_useGPU — compute shader 是否已初始化
  uint64_t cpuSteps;      // 累计 CPU SoftBodyDeformer::update 次数
  uint64_t gpuSteps;      // 累计 sbgpu::stepPhysics 次数
};
/// 获取布料内部调试状态（测试诊断用）
SoftBodyDebugState getSoftBodyDebugState();
