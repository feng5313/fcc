#pragma once
// ============================================================================
// adaptive_quality.h — 特效级别与自动调节
//
// 特效级别(用户档位): 0=无(特效全禁) 1=低 2=中 3=高(全开) 4=自动(默认)。
// 固定档位直接应用对应参数 profile:
//   低  = 粒子×1/4(最低3,#2553) 水波512 布料16 柔体32 阴影off  (链L12+粒子档覆盖)
//   中  = 粒子×1/2 水波1024 布料÷2 柔体÷2 阴影off      (链L2+覆盖)
//   高  = 全开(原始值)                                  (链L0)
//   无  = 特效全禁(渲染旁路)
//
// 自动模式调节规则 (#2344):
//   - 1秒平均帧率 > 100 → 升一档; < 36 → 降一档 (档=无/低/中/高)。
//     (#2562) 配置帧率上限∈[36,100]时(默认上限模式100), 测量被pacing封顶
//     在cap(只能从下方逼近)——升档判据改为"窗口均值贴住上限(≥cap×0.95)"
//     (贴住=帧负载在预算内, 与">100"语义等价); 无上限路径维持严格>100。
//   - 检测到来回调节(连续2次方向反转, 如 降-升-降) → 取低挡位固定,
//     冻结自动调节(档位不再变, 切换模式后重置重新评估)。
//   - 启动2s宽限(加载期帧率噪声); 每次调整后2s冷却(网格/粒子重建稳定期)。
//   - 安装程序模式自动从"低"起步向上试探; 普通模式从"高"起步。
//
// 帧率口径: 帧起点差分(含vsync/maxFps睡眠), 与信息栏FPS一致;
// >200ms异常帧(遮挡/休眠/断点)丢弃不进窗口。
//
// 硬件性能不足锁定(安装程序检测, window.fx_hw_insufficient):
//   特效级别=无且 fxHwInsufficient → 信息栏/设置窗口禁止切换
//   (fastRenderBypass 同理), 提示"特效未安装"。
//   (#2361) 向导勾选强制开启(fx>0+锁false)=用户显式授权 — 无GPU时不再
//   旁路固定档(低/中/高), Auto/无维持基准旁路。
//
// 运行时旁路原则不变: 不写 g_config 持久化字段(不污染用户设置);
// 唯一例外是 sbClothMeshDivisions/sbMeshDivisions 的运行时值
// (rebuild 快照机制依赖 config 值变化, 见 softbody_render.cpp)。
// ============================================================================
#include <string>

namespace aq {

/// 特效级别模式（信息栏切换开关）
/// 0=无(特效全禁) 1=低 2=中 3=高(全开) 4=自动(帧率驱动, 默认)
enum class Mode { None = 0, Low = 1, Mid = 2, High = 3, Auto = 4 };

/// 初始化。installerMode=true: 自动模式起始档=低(安装程序安全起步);
/// 否则=高。stressTest=true: 压测模式(阶段1强制降档至无, 阶段2强制升档至高)。
void init(bool stressTest, bool installerMode);

/// 每帧调用(主循环帧时序块)。curTime=本帧开始时刻(秒)。
/// 内部做1秒窗口帧率统计、升降档决策(幂等apply)。
void tick(double frameSec, double curTime);

/// (#2654) 主循环帧率治理镜像: mediaMode内容fps节流/vsync封顶的最终
/// targetFrameTime 反算的帧率上限(<=0=无上限)。降档阈值随之收紧:
/// 内容被节流到30fps播放时, 1秒平均30fps≠过载, 不得误降档(假阳性)。
/// 主线程每帧调用(relaxed原子)。
void setContentCapFps(double fps);

/// 当前是否应关闭阴影。渲染路径查询。
bool shadowOff();

/// 水波分辨率上限(512=最低档, 0=不限制)。dx11_ripples 内部 clamp。
int rippleResCap();

/// mesh(div)重建钩子: 降/恢复柔体渲染网格密度时由本模块调用,
/// main 注册实际重建(destroyMesh+createMeshDiv+renderer状态同步)。
/// div<=0 表示恢复默认(用 g_config.meshDivisions)。
using MeshDivHook = void (*)(int div);
void setMeshDivHook(MeshDivHook hook);

/// 待重建的柔体渲染网格密度(0=无pending)。
/// setMode 早于渲染后端初始化时 meshHook 无效 → 记 pending,
/// main 循环发现 g_mesh 密度≠pending 时重建并清零。
int pendingSbMeshDiv();
void clearPendingSbMeshDiv();

/// 帧率恢复/禁用时是否需要强制物理 rebuild(供外部诊断, 调试用)
bool active();

/// 特效级别切换（信息栏开关/设置滑条）。立即生效, 非自动模式下冻结 tick 决策。
/// 进入自动模式时延续当前固定档位起步(连续性), 追踪器重置。
void setMode(int mode);
int mode();

/// 自动模式当前档位(0=无..3=高)。固定档位模式返回 mode() 本身。
/// 线程安全(atomic): 安装线程在安装末尾读取作默认值。
int autoFx();

/// 自动模式是否已因来回调节固定档位(冻结)。
bool autoFixed();

/// 特效级别切换是否被禁止 — 安装程序写入的硬件性能不足标志
/// (g_config.fxHwInsufficient, 向导未勾选"开启特效"的显式硬件锁)。
/// (#2361) 勾选解锁后恒可切换(无→低/中/高/自动)。信息栏/设置/env 统一查询。
bool fxSwitchLocked();

/// 等效渲染档 — 渲染参数分档查询用 (#2316)。
/// 自动模式返回 autoFx() 当前档; 非自动模式返回 mode() 本身。
/// 天空云RT/步数、海洋波列/SSR/着色分辨率等按档位分档的模块用它。
int effectiveMode();

/// 当前实际链档位(0=全开..12=最低, 供 hover tooltip 显示)。
/// 自动模式按档位映射: 无=12 低=7 中=2 高=0。
int currentLevel();

/// 特效全禁(模式=无, 或自动模式降到无档)。粒子渲染/水波/布料柔体/阴影
/// 各处查询旁路。
bool effectsDisabled();

/// (#2655) 启动 shader 预热期抑制门 — 冷缓存启动(shader_cache 无 gen 完成
/// 清单)时由 selfinst::startupShaderWarm 置位: effectsDisabled 并"无"档旁路
/// 全部特效, 后台 gen 子进程完成全量预编(含驱动 JIT)后解除。根治 Intel/iGPU
/// 冷编译风暴启动卡死(老驱动在 Create/dispatch 同步编译大 shader 数十秒/条,
/// 主线程每帧上屏回读等待 GPU 队列 → UI 永不显示)。
void setWarmPending(bool on);
bool warmPending();

/// 特效全禁时 MSAA 旁路(与阴影/网格旁路同理: 无特效的平面图片
/// 不需要抗锯齿, 而 4K 下 MSAA4x ResolveSubresource 是显著 GPU 开销)。
/// dx11_context 渲染目标选择/resolve 处查询。
bool msaaOff();

/// 无GPU(快速渲染模式)下特效被更底层旁路 — Auto/无档时比用户所选级别更优先
/// (信息栏按实际状态显示"特效:无"并禁止级别切换, hover/点击提示)。
/// (#2361) 用户显式固定档(低/中/高, 安装向导强制开启)=授权软件光栅运行可
/// 运行的shader特效 → false(显示/切换锁跟随真实档位; WARP性能保险丝quad/
/// 软光栅阴影/布料物理/粒子init门控不受影响)。
/// GL 构建恒 false(无快速渲染模式概念)。
bool fastRenderBypass();

/// (#2361) 用户显式固定档(低/中/高)=在快速渲染机上授权跑特效管线(安装向导
/// 勾选"开启特效"解锁后用户自行切换的档位; 默认档无/Auto=未授权)。
/// fastRenderBypass/tick/粒子init门控共用判据。
bool userFxAuthorized();

/// (#2361) 粒子池容量(按当前档位): 低=262144(×1/4, #2553) 中=524288(×1/2)
/// 高/自动=1048576(全量)。init时一次定死(禁动态扩容); WARP软光栅机上
/// 全量池=设备楔死根因(104万池实测), 低档池是弱机安全基线。
int particlePoolCap();

/// (#2529) 粒子档位缩放: want=发射器期望 maxParticles → 当前档生效值
/// (档 0=全量 1=×0.5 2=×0.25 3=×0.125, 下限=min(want,3): 大值缩放兜底3,
/// 显式小值1~2恒不放大 #2584)。粒子系统上传侧消费
/// (uploadEmitterData 的 per-emitter 配额 effMaxP/uAliveLimit/物理窗口)。
/// 期望值/生效值分离: em.maxParticles 恒为期望值(面板/天气系统/registry
/// 可随时写, 与档位解耦), 切档不再改写发射器配置 — 根治三类旧账:
///   aq 改写被 weather_system 每 tick 覆写 maxp 冲掉(降水配额放开,
///   切档 burst 补到天气计算值=粒子爆炸一波 #2529);
///   集合重建后 orig 表 MISS 以当前值重记的复利毒化(800→50→25→3);
///   集合重建需 reapply 否则缩放对新发射器永不生效(#2281 active恒300)。
int scaleParticleMax(int want);

/// (#3410) 非顶层后台动态内容粒子负载削减门: true时 scaleParticleMax 额外×0.25,
/// 压低后台GPU负载缓解双开争用(上传侧每帧消费, 无rebuild风暴; 回顶层自动恢复)。
/// 主线程每帧设置(relaxed原子)。
void setBackgroundLoadReduced(bool on);

/// 自适应画质诊断快照（性能面板用）。
struct DiagState {
    int level = 0;          // 当前链档位 0..12
    int autoFx = 3;         // 自动模式档位 0..3 (固定档模式=mode)
    bool autoFixed = false; // 来回调节固定, 冻结自动决策
    float windowFps = 0.f;  // 最近完成窗口的平均帧率(0=无数据)
    float upFps = 100.f;    // 升档阈值(有效值; 封顶档=cap×贴住容差 #2562)
    bool capPinned = false; // (#2562) 上限封顶档: 升档按"贴住上限"判定
    float downFps = 36.f;   // 降档阈值
    int particleLevel = 0;  // 粒子档 0=全量 1..3=÷2/÷4/÷8
    int rippleCap = 0;      // 水波分辨率上限(0=不限)
};
DiagState diagState();

} // namespace aq