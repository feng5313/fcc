#pragma once
// ============================================================================
// dyn_mode.h — 动态模式 (#3443): 特效更新频率策略
//
// 背景: 本项目为照片优化软件, 追求画质而非帧率。特效级别已固定为高
// (adaptive_quality), 原"特效级别"设置位由本模块的"动态模式"接管。
//
// 三档模式 (g_config.dynamicMode):
//   0=静态 Static : 所有特效不动态更新, 仅必要时更新(参数变化/图片缩放
//                   100ms稳定/昼夜间隔到期); 粒子跳过淡入直接显示;
//                   昼夜循环每5秒更新一次。
//   1=节能 Eco    : 海洋/云层/星空不动态更新, 仅必要时更新; 昼夜循环每1秒
//                   更新一次。粒子/水波正常更新。
//   2=动态 Dynamic: 正常更新(默认)。
//
//   静态/节能档运行时强制垂直同步(#16890): 只改派生字段 vsync/maxFps
//   (不持久化), fpsMode 用户原值不动; 切回动态档按用户 fpsMode 重派生恢复。
//
// 门控语义:
//   - timeSec(海洋/云/星空动画钟): 动态逐帧推进; 静态/节能冻结(特效呈静帧,
//     仅光照随昼夜变化)。
//   - 昼夜钟 g_cycleT: 动态逐帧; 静态每5s/节能每1s步进。
//   - 渲染门控: 海洋/云/星空在静态/节能下仅"触发帧"渲染(参数变化/缩放静定/
//     昼夜间隔到期); 粒子/水波在静态下同样仅触发帧, 节能/动态逐帧。
//   - 触发帧 = 天气参数变化 || 图片缩放静定(100ms稳定)边沿 || 昼夜间隔到期。
// ============================================================================

namespace dynmode {

/// 动态模式档位 (与 g_config.dynamicMode 一致)
enum Mode { Static = 0, Eco = 1, Dynamic = 2 };

/// 启动初始化: 从 g_config.dynamicMode 读取(钳制到合法档)。main_startup 调用。
void init();

/// 当前档位 (0/1/2)。线程安全(读 g_config)。
int mode();

/// 设置档位: 写 g_config.dynamicMode + settingsSave; 静态/节能顺带运行时
/// 强制垂直同步(只改派生字段, 不持久化), 动态档按用户 fpsMode 恢复派生。
/// 信息栏点击/设置滑条/env 均走此口。
void setMode(int m);

/// 档位名(纯档名, i18n 由调用方 _() 处理): "静态"/"节能"/"动态"。
const char* modeName(int m);

// ── 门控查询(渲染/天气/粒子模块消费) ──────────────────────────────────────

/// 静态档(全特效冻结+粒子跳淡入+昼夜5s)。
bool isStatic();
/// 节能档(海洋/云/星空冻结+昼夜1s)。
bool isEco();
/// 动态档(正常更新)。
bool isDynamic();

/// 海洋/云层/星空动画钟(timeSec)是否逐帧推进。动态=true; 静态/节能=false(冻结)。
bool timeSecAnimates();

/// 昼夜循环更新间隔(秒): 静态=5, 节能=1, 动态=0(逐帧连续)。
double dayNightIntervalSec();

/// 海洋/云层/星空是否仅触发帧渲染(静态/节能=true; 动态=false逐帧)。
bool oceanSkyGated();

/// 粒子/水波是否仅触发帧渲染(仅静态=true; 节能/动态=false逐帧)。
bool allEffectsGated();

/// 全图动感(布料)门控(#3444): 仅静态=true — 全图动感完全禁用(不更新,
/// 图片平面显示), 相关设置项(设置窗物理页/图片参数面板/右键菜单/热键)
/// 显示为未启用且禁用。运行时旁路: 不实际改变持久化设置
/// (g_config.clothEnabled 原值保留), 切回节能/动态档即恢复布料模拟
/// (节能/动态档逐帧更新, #3446)。
bool clothGated();

/// 局部物理门控(#3444风主令#16823): 仅静态=true — 局部物理不更新
/// (updateSoftBody dt=0), 相关设置项(面板/右键菜单)显示为未启用且禁用。
/// 运行时旁路: 不实际改变持久化设置(g_config.sbEnabled 原值保留)。
bool sbGated();

/// (#3446风主令) 线框属性特效(局部物理/树林/草地/挂饰/水波)更新门:
/// 静态=不更新(拖拽/缩放/昼夜tick均不驱动, 仅天气参数变化放行一帧
/// 响应用户调参); 节能/动态=恒放行(逐帧, 节能与动态效果一致)。
bool lineFxUpdateGate();

/// 粒子是否跳过淡入直接显示(仅静态=true)。
bool particlesSkipFadeIn();

/// 静态/节能档: FPS模式运行时强制垂直同步且隐藏FPS显示(信息栏FPS段+设置窗
/// FPS组)。(#16890风主令) 不持久化 — 只改派生字段 vsync/maxFps, fpsMode
/// 用户原值不动; 切回动态档由 setMode 按用户 fpsMode 重派生恢复原设置。
bool fpsModeForcedVsync();

/// FPS模式运行时强制落地(#16890): 静态/节能档强制 vsync=true/maxFps=1000
/// (派生字段, 不落盘); 动态档不动(切档瞬间已由 setMode 恢复用户派生)。
/// 主循环每帧调用重申(幂等) — 防多开vsync恢复/env热改fps_mode/settingsLoad
/// 重派生覆盖强制态。init() 启动时亦调用一次(启动即静态/节能档立即生效)。
void enforceFpsOverride();

// ── 触发帧跟踪(主循环每帧调用) ────────────────────────────────────────────

/// 主循环每帧调用: 更新缩放静定跟踪(传入当前图片显示缩放 showScale)。
/// 缩放变化重置计时; 稳定≥100ms产生一次静定边沿。
void noteZoomScale(float showScale, double nowSec);

/// 天气参数发布代数变化通知(weather_system paramsPublishGen): 变化即触发。
void noteParamsGen(uint64_t gen);

/// 昼夜间隔到期通知(weather_system g_cycleT 步进时调用): 触发一次更新。
void noteDayNightTick();

/// 本帧是否为门控特效的"触发帧"(参数变化||缩放静定边沿||昼夜间隔到期)。
/// 主循环渲染门控消费(只读不清); 动态档恒返回 true。
bool consumeTrigger();

/// 本帧是否为"渲染触发帧"(参数变化||缩放静定边沿||昼夜间隔到期)。
/// 与 consumeTrigger 的区别: 昼夜 tick 也算 — pfx前缀缓存/海洋区域缓存
/// 据此强制重渲染+重捕获(光照更新); 但昼夜tick不推进timeSec(波形相位
/// 恒冻结, consumeTrigger 语义不变)。静态/节能档消费; 动态档恒 true。
bool consumeRenderTrigger();

/// 主循环帧末调用: 清除全部触发源标志(每帧一次)。
void endFrame();

} // namespace dynmode