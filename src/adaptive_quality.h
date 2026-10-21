#pragma once
// ============================================================================
// adaptive_quality.h — 弱GPU自适应画质
//
// 有GPU但性能弱时, 根据帧率自动实时降级特效, 把帧率调回60+fps。
// 降级优先级:
//   1. 去除阴影
//   2. 减少粒子数量(最低3)
//   3. 降低水波分辨率(最低256)
//   4. 减小布料网格密度(最低16)   [全图布料 sbClothMeshDivisions]
//   5. 减小柔体网格密度(最低32)   [sbMeshDivisions → physDiv]
//
// 设计原则:
//   - 只做运行时旁路, 不写 g_config 持久化字段(不污染用户设置);
//     唯一例外是 sbClothMeshDivisions/sbMeshDivisions 的运行时值
//     (rebuild 快照机制依赖 config 值变化, 见 softbody_render.cpp),
//     但帧率恢复后精确还原, 且不触发落盘。
//   - 降级冷却 2.5s/档; 恢复冷却 8s/档(迟滞防抖动)。
//   - g_fastRenderMode(无GPU)下整体跳过 — 物理已全禁用。
// ============================================================================
#include <string>

namespace aq {

/// 特效级别模式（信息栏切换开关）
/// 0=无(特效全禁) 1=低 2=中 3=高(全开) 4=自动(帧率驱动, 默认)
enum class Mode { None = 0, Low = 1, Mid = 2, High = 3, Auto = 4 };

/// 初始化。targetFps<=0 时用默认 60。
/// stressTest=true: 目标帧率提高到240fps(任何真机都达不到)驱动全链降级测试。
void init(double targetFps, bool stressTest);

/// 每帧调用(主循环帧时序块)。frameSec=本帧总耗时(秒, 含vsync睡眠)。
/// 内部做EMA平滑、窗口评估、升降档决策(幂等apply)。
void tick(double frameSec, double curTime);

/// 当前是否应关闭阴影(降级链第1档)。渲染路径查询。
bool shadowOff();

/// 水波分辨率上限(256=最低档, 0=不限制)。dx11_ripples 内部 clamp。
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

/// 特效级别切换（信息栏开关）。立即生效, 非自动模式下冻结 tick 决策。
void setMode(int mode);
int mode();

/// 等效渲染档 — 渲染参数分档查询用 (#2316)。
/// 自动模式按当前降级级别映射: L0-1=High, L2-6=Mid, L7-12=Low;
/// 非自动模式返回 mode() 本身。
/// 天空云RT/步数、海洋波列/SSR/着色分辨率等按档位分档的模块用它,
/// 使自动模式降级时真正吃到低/中档渲染成本 (降级链只覆盖
/// 阴影/粒子/水波/布料/柔体, 天空海洋渲染档位原本不随AQ变化)。
int effectiveMode();

/// 当前实际档位(0=全开..12=最低)。自动模式下随帧率动态变化,
/// 固定档位=该档的 profile 级别。供 hover tooltip 显示。
int currentLevel();

/// 特效全禁(模式=无)。粒子渲染/水波/布料柔体/阴影 各处查询旁路。
bool effectsDisabled();

/// 特效全禁时 MSAA 旁路(与阴影/网格旁路同理: 无特效的平面图片
/// 不需要抗锯齿, 而 4K 下 MSAA4x ResolveSubresource 是显著 GPU 开销)。
/// dx11_context 渲染目标选择/resolve 处查询。
bool msaaOff();

/// 自动模式下当前帧率评估(ms, EMA)。0=无数据。
float emaFrameMs();

/// 无GPU(快速渲染模式)下特效被更底层旁路 — 比用户所选级别更优先。
/// 信息栏按实际状态显示"特效:无"并禁止级别切换(hover/点击提示)。
/// GL 构建恒 false(无快速渲染模式概念)。
bool fastRenderBypass();

/// 自适应画质诊断快照（性能面板用）。
struct DiagState {
    int level = 0;          // 当前档位 0..12
    bool degradeFuse = false; // 降级熔断(瓶颈在降级链外)
    int ineffectiveDegrades = 0; // 连续无效降级计数
    double emaAtLastDegrade = 0.0; // 上次降级时EMA(ms)
    double targetFrameMs = 0.0;   // 目标帧时长(ms)
    int particleLevel = 0;  // 粒子档 0=全量 1..3=÷2/÷4/÷8
    int rippleCap = 0;      // 水波分辨率上限(0=不限)
};
DiagState diagState();

} // namespace aq
