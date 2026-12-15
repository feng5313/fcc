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
//                   昼夜循环每5秒更新一次; FPS模式强制垂直同步。
//   1=节能 Eco    : 海洋/云层/星空不动态更新, 仅必要时更新; 昼夜循环每1秒
//                   更新一次; FPS模式强制垂直同步。粒子/水波正常更新。
//   2=动态 Dynamic: 正常更新(默认)。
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

/// 设置档位: 写 g_config.dynamicMode + settingsSave; 静态/节能顺带把 FPS模式
/// 强制为垂直同步(fpsMode=0)。信息栏点击/设置滑条/env 均走此口。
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

/// 粒子是否跳过淡入直接显示(仅静态=true)。
bool particlesSkipFadeIn();

/// 静态/节能档: FPS模式强制垂直同步且隐藏FPS设置(信息栏+设置窗)。
/// (#16789风主令·暂时) 恒 false — 撤销强制vsync与FPS隐藏, 先验证算力节省。
bool fpsModeForcedVsync();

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

/// 诊断: 当前触发源位掩码(1=参数 2=缩放静定 4=昼夜间隔)。
int triggerDebug();

} // namespace dynmode