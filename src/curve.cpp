#include "crt_safe.h"
#include "curve.h"
#include "clipboard_util.h" // 系统剪贴板互通(跨fcc进程线框复制/粘贴)
#include "contour_fit_gpu.h" // 自动匹配轮廓 纯GPU管线(N点并发魔术棒)
#include "clipper2/clipper.h" // 多边形布尔运算(线框合并/去重)
#include "config.h"
#include "file_write_guard.h"
#include "image_bgm.h" // image background music (settings category)
#include "image_list.h" // ImageList::isMusicFile (音乐模式判定, 独立于_viewer.isMusic时序)
#include "image_meta.h"
#include "input_handler.h"
#include "i18n.h"           // (#2838) _(): 控制点hover提示文案i18n
#include "keybind_system.h" // (#2838) keybinds().shortcutForAction: 提示内快捷键串
#include "ui_tooltip.h"     // (#2838) uiTip: 统一hover提示(换行+超时门控)
#include "log.h"
#include "viewer.h"
#include "weather_system.h" // imageWeather per-image 桥 (天气/天空/海洋参数)
#include "particle/particle_registry.h" // 槽位动态类型按名持久化(typeByName/getTypeMeta)
#include "fcp_format.h"   // loadFcpMetadata(fcp内嵌.fcc.json元数据读取)
#include "compat.h"       // .fcc.json meta_version 迁移/落章
#include "fpk.h"
#if defined(_WIN32) && defined(FCC_USE_DX11)
#include "self_installer.h"  // selfinst::isInstallerMode: 安装/分享程序数据源判定
#include "photo_editor/editor_ui.h" // (#2820/#14009-1) editorCurveOverlayIsVector: 矢量层隐藏原线框
#include "dx11_context.h"           // (#14837) g_dx11: 线框反色混合态
#endif
#include "cache_paths.h" // fccEnsureHiddenDir: .fcc_cache 目录隐藏
#include "capture_recorder.h" // (#13677) 特效持久化后按当前渲染帧更新缩略图(粒子/滤镜在GPU合成里)
#include "str_convert.h" // (#2635) fcc::utf8ToPath: UTF-8↔fs::path 必须经其转换
#include "busy_indicator.h" // (#2552) WARP无GPU机特效图"软件渲染转换"提示布防
#include <algorithm>
#include <vector>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>   // (#2345) sidecar解析缓存 shared_ptr
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set> // 顶点来源采样点集合
#include <condition_variable>  // (#2345) sidecar后台解析线程
#include <deque>               // (#2345) 解析任务/结果队列

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// 出厂 fcc.jpg 数据 (plugin_host.cpp vfs: res/fcc.jpg 与 sidecar)
// 用于音乐模式下从内嵌默认封面读取线框元数据
namespace fcc_embedded {
    const unsigned char* jpgData();
    size_t jpgSize();
    // 内嵌 fcc.jpg 的 .fcc.json 元数据(出厂默认线框/物理参数)
    const char* metaData();
    size_t metaSize();
}


// 阶段耗时剖析开关 (FCC_FIT_PROF=1 时输出stderr, 生产零开销)
static const bool g_contourFitProf = fcc::envGet("FCC_FIT_PROF") != nullptr;

// 访问当前音乐内嵌封面的原始编码数据(由 plugin_host.cpp 提供)
// 用于音乐模式下从内嵌封面图片(如ID3v2/FLAC中提取的JPEG/PNG)读取线框元数据
namespace music_cover_meta {
    bool getRawData(const uint8_t** outData, size_t* outSize);
}

namespace fs = std::filesystem;

// ============================================================================
// 全局实例
// ============================================================================

OverlayState g_overlay;
std::recursive_mutex g_imgPartMtx;   // imageParticles读写互斥

bool hasWaterSurfaceCurves() {
  const auto& curves = g_overlay.currentCurves();
  for (const auto& c : curves) {
    if (c.objectKind == ObjectKind::Water && c.anchors.size() >= 3)
      return true;
  }
  return false;
}

bool hasWaterRippleEffect() {
  // #10446 风主令: 不存在水面线框 → 水波特效不存在(不渲染/不激活):
  // 旧 sidecar 残留的水波粒子slot(Ripple/Splash)在场但无线框 ≠ 特效。
  // 有水面线框 → 主循环自动补水波slot, 特效必然在场。
  return hasWaterSurfaceCurves();
}

bool pruneOrphanWaterRippleSlots() {
  // #10446 风主令: 删除旧数据残留的"无线框水波" — 当前图无水面线框时,
  // 清除水波参数数据并保存 sidecar(旧版本水波槽在场可在无水面线框时
  // 激活全图水波)。#10321风主二令后水波参数存 imageRipple 独立"ripple"
  // 节(不再驻留imageParticles), 在此清除条目即可; emitter由随后的
  // applySettingsList清场, rippleFrameTick因mask不在场不会重建。
  // 返回 true=本次删除了水波参数条目。
  if (hasWaterSurfaceCurves())
    return false;
  const std::string &path = g_overlay.currentImage;
  if (path.empty())
    return false;
  std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
  if (g_overlay.imageRipple.erase(path) == 0)
    return false;
  g_overlay.save(path);
  LOGD("[#10446] 已删除无线框残留水波参数: %s\n", path.c_str());
  return true;
}

bool hasActiveParticleEffect() {
  // 有粒子数据即激活(#10227): 当前图存在slot配置
  // imageParticles读需互斥
  std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
  const auto &imgParticles = g_overlay.imageParticles;
  auto it = imgParticles.find(g_overlay.currentImage);
  return it != imgParticles.end() && !it->second.empty();
}

bool hasGroundSurfaceCurves() {
  const auto& curves = g_overlay.currentCurves();
  for (const auto& c : curves) {
    if (c.objectKind == ObjectKind::Ground && c.anchors.size() >= 3)
      return true;
  }
  return false;
}

bool hasSkySurfaceCurves() {
  const auto& curves = g_overlay.currentCurves();
  for (const auto& c : curves) {
    if (c.objectKind == ObjectKind::Sky && c.anchors.size() >= 3)
      return true;
  }
  return false;
}

bool hasObstacleCurves() {
  const auto& curves = g_overlay.currentCurves();
  for (const auto& c : curves) {
    if (c.anchors.size() < 3) continue;
    if (c.objectKind == ObjectKind::Cloth || c.objectKind == ObjectKind::Prop ||
        c.objectKind == ObjectKind::Face || c.objectKind == ObjectKind::Ornament)
      return true;
  }
  return false;
}

bool hasOrnamentCurves() {
  const auto& curves = g_overlay.currentCurves();
  for (const auto& c : curves) {
    if (c.objectKind == ObjectKind::Ornament && c.anchors.size() >= 3)
      return true;
  }
  return false;
}

bool hasWindSwayCurves() {
  const auto& curves = g_overlay.currentCurves();
  for (const auto& c : curves) {
    if (c.anchors.size() < 3) continue;
    if (c.objectKind == ObjectKind::Forest || c.objectKind == ObjectKind::Grass)
      return true;
  }
  return false;
}

bool hasForestSwayCurves() {
  const auto& curves = g_overlay.currentCurves();
  for (const auto& c : curves) {
    if (c.anchors.size() < 3) continue;
    if (c.objectKind == ObjectKind::Forest)
      return true;
  }
  return false;
}

bool hasGrassSwayCurves() {
  const auto& curves = g_overlay.currentCurves();
  for (const auto& c : curves) {
    if (c.anchors.size() < 3) continue;
    if (c.objectKind == ObjectKind::Grass)
      return true;
  }
  return false;
}

// ============================================================================
// PhysicsParams 方法
// ============================================================================

// nlohmann/json + 工具函数 (在此提前声明, 正式定义在后面)
using json = nlohmann::json;
static double round6(float v);  // forward declare

// 全局物理参数默认值快照 (首次使用时从 g_config 初始化)
PhysicsParams s_physicsDefaults;
bool s_physicsDefaultsInited = false;

// 导出?settings_ui.cpp 使用
PhysicsParams g_globalPhysicsSnapshot;
bool g_globalPhysicsInited = false;

void ensureGlobalPhysicsDefaults() {
  if (!s_physicsDefaultsInited) {
    s_physicsDefaults.snapshotFromConfig(g_config);
    s_physicsDefaults.active = false;
    s_physicsDefaultsInited = true;
    g_globalPhysicsSnapshot = s_physicsDefaults;
    g_globalPhysicsInited = true;
  }
}

static void ensurePhysicsDefaults() {
  ensureGlobalPhysicsDefaults();
}

const PhysicsParams &getGlobalPhysicsDefaults() {
  ensurePhysicsDefaults();
  return s_physicsDefaults;
}

PhysicsParams &systemPhysics() {
  ensurePhysicsDefaults();
  return s_physicsDefaults;
}

void applySystemPhysicsToRuntime() {
  ensurePhysicsDefaults();
  // 当前图片有 per-image 物理覆盖 → 全图参数优先, 不覆盖运行时值
  auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
  if (pit != g_overlay.imagePhysics.end() && pit->second.active)
    return;
  // 仅应用物理/微风字段, 不动声浪字段(声浪字段可能承载本图覆盖/自动idleMult)
  s_physicsDefaults.applyPhysicsToConfig(g_config);
  // 效果开关(#10838): 本图swActive覆盖优先, 否则恢复全局值
  if (!(pit != g_overlay.imagePhysics.end() && pit->second.swActive))
    s_physicsDefaults.applySwitchesToConfig(g_config);
}

void updateGlobalPhysicsDefaults() {
  ensurePhysicsDefaults();
  // 仅当当前图片无专有物理参数且无声浪参数覆盖时，g_config才代表全局值
  auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
  bool hasImagePhysics = (pit != g_overlay.imagePhysics.end() && pit->second.active);
  bool hasImageAirwave = (pit != g_overlay.imagePhysics.end() && pit->second.airwaveActive);
  bool hasImageSwitches = (pit != g_overlay.imagePhysics.end() && pit->second.swActive);
  if (!hasImagePhysics && !hasImageAirwave && !hasImageSwitches) {
    // idleMult=0可能是由线框/水波/粒子等图片自动设置的(非用户选择, 非音乐
    // 模式默认也是0), 快照用临时副本, 不污染g_config (否则声浪面板会显示生效
    // 错误的全局值)
    bool hasCurves = hasSoftbodyCurves(g_overlay.currentCurves());
    bool hasRipple = hasWaterRippleEffect();
    bool hasParticles = hasActiveParticleEffect();
    if (hasCurves || hasRipple || hasParticles) {
      FccConfig tmp = g_config;
      // 快照恢复用默认值与自动逻辑一致: 音乐1 / 非音乐
      // (音乐判定同冷启动兜底: 按当前加载文件扩展名)
      tmp.airwaveIdleMult = (g_viewer.isMusic ||
                             ImageList::isMusicFile(fs::path(g_overlay.currentImage)))
                                ? 1.0f : 0.0f;
      s_physicsDefaults.snapshotFromConfig(tmp);
    } else {
      s_physicsDefaults.snapshotFromConfig(g_config);
    }
    s_physicsDefaults.active = false;
  }
}

// 当前图片有效阴影开关 — 本图“设置”覆盖(settingsActive)优先,
// 否则用全局 g_config.shadowEnabled。渲染/命中区域/插件查询统一走此入口。
// (不改写 g_config.shadowEnabled, 避免per-image值污染全局持久化)
bool imageShadowEnabled() {
  auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
  if (pit != g_overlay.imagePhysics.end() && pit->second.settingsActive)
    return pit->second.shadow;
  return g_config.shadowEnabled;
}

// 当前图片有效顶置开关 — 本图“设置”覆盖(settingsActive)优先,
// 否则用全局 g_config.alwaysOnTop。窗口z-order(applyAlwaysOnTop)与信息栏
// 顶置显示/切换统一走此入口。
// (不改写 g_config.alwaysOnTop, 避免per-image值污染全局持久化)
bool imageAlwaysOnTop() {
  auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
  if (pit != g_overlay.imagePhysics.end() && pit->second.settingsActive)
    return pit->second.topmost;
  return g_config.alwaysOnTop;
}

// 按图片路径应用背景音乐播放(循环, 独立通道不显示音乐面板)。
// 调用点: showImage 媒体类型确定后(图片类内容才调用; 音乐模式封面切换
// 不触发)。路径归一化后查imagePhysics“设置”覆盖。
void applyImageBgmPlayback(const std::string &imgPath) {
  std::string norm = imgPath;
  for (auto &c : norm)
    if (c == '\\')
      c = '/';
  if (norm.empty() || g_viewer.isMusic) {
    bgm::stop();
    return;
  }
  auto sit = g_overlay.imagePhysics.find(norm);
  if (sit != g_overlay.imagePhysics.end() && sit->second.settingsActive &&
      !sit->second.bgmPath.empty()) {
    std::error_code ec;
    if (fs::exists(fs::u8path(sit->second.bgmPath), ec)) {
      bgm::play(sit->second.bgmPath, sit->second.bgmVolume / 100.0f);
      return;
    }
  }
  bgm::stop();
}

// 本图效果开关路由 (#10838): 统一入口 — 写 g_config 运行时值(立即生效,
// 渲染/物理/声浪系统每帧直读 g_config), 本图有 swActive 覆盖时同步写
// per-image 数据并持久化到 .fcc.json(切图回来保持), 否则写全局值本体
// systemPhysics(fcc.json 持久化源, 防per-image值污染全局)。
// 声场特殊: 无swActive但有声浪面板覆盖(airwaveActive)时写声浪参数组
// (airwaveSoundField 本属该组, 修复声浪面板勾选后切图回滚)。
static PhysicsParams *currentImageSwitchOverride() {
  auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
  if (pit == g_overlay.imagePhysics.end())
    return nullptr;
  return &pit->second;
}

void setRuntimeClothEnabled(bool v) {
  g_config.clothEnabled = v;
  PhysicsParams *pp = currentImageSwitchOverride();
  LOGD("[cloth] setRuntime v=%d cur=%s swActive=%d\n", v ? 1 : 0,
           g_overlay.currentImage.c_str(), (pp && pp->swActive) ? 1 : 0);
  if (pp && pp->swActive) {
    pp->swCloth = v;
    g_overlay.save(g_overlay.currentImage);
  } else if (g_overlay.currentImage.find("#p") == std::string::npos) {
    // (#2923) 多页虚拟条目(#pN): 右键/热键切换仅运行时, 不更新全局默认
    // (文档页默认关全图动感, 临时开启切走即恢复; 持久化走图片参数面板)
    systemPhysics().swCloth = v;
  }
}

void setRuntimeSbEnabled(bool v) {
  g_config.sbEnabled = v;
  PhysicsParams *pp = currentImageSwitchOverride();
  if (pp && pp->swActive) {
    pp->swSb = v;
    g_overlay.save(g_overlay.currentImage);
  } else {
    systemPhysics().swSb = v;
  }
}

void setRuntimeAirwaveEnabled(bool v) {
  g_config.airwaveEnabled = v;
  PhysicsParams *pp = currentImageSwitchOverride();
  if (pp && pp->swActive) {
    pp->swAirwave = v;
    g_overlay.save(g_overlay.currentImage);
  } else {
    systemPhysics().swAirwave = v;
  }
}

void setRuntimeSoundFieldEnabled(bool v) {
  g_config.airwaveSoundField = v;
  PhysicsParams *pp = currentImageSwitchOverride();
  if (!pp)
    return; // 全局运行时值(airwaveSoundField不持久化到fcc.json)
  if (pp->swActive) {
    pp->swSoundField = v;
    g_overlay.save(g_overlay.currentImage);
  } else if (pp->airwaveActive) {
    pp->airwaveSoundField = v;
    g_overlay.save(g_overlay.currentImage);
  }
}

void PhysicsParams::snapshotFromConfig(const FccConfig &cfg) {
  sbScale = cfg.sbScale;
  sbGravity = cfg.sbGravity;
  sbMeshDivisions = cfg.sbMeshDivisions;
  sbMass = cfg.sbMass;
  sbDamping = cfg.sbDamping;
  sbStiffness = cfg.sbStiffness;
  sbSpringK = cfg.sbSpringK;
  sbDomeHeight = cfg.sbDomeHeight;
  sbInitialImpulse = cfg.sbInitialImpulse;
  sbPokeStrength = cfg.sbPokeStrength;
  sbDragInfluence = cfg.sbDragInfluence;
  sbNestingMassMult = cfg.sbNestingMassMult;
  sbMaxStretch = cfg.sbMaxStretch;
  sbIterations = cfg.sbIterations;
  sbCollisionIterations = cfg.sbCollisionIterations;
  // 全图布料
  sbClothMeshDivisions = cfg.sbClothMeshDivisions;
  sbClothMass = cfg.sbClothMass;
  sbClothDamping = cfg.sbClothDamping;
  sbClothSpringK = cfg.sbClothSpringK;
  sbClothStiffness = cfg.sbClothStiffness;
  sbClothDragInfluence = cfg.sbClothDragInfluence;
  sbClothInitialImpulse = cfg.sbClothInitialImpulse;
  sbClothMaxStretch = cfg.sbClothMaxStretch;
  // 声浪 (从全局配置快照)
  airwaveActive = false; // 快照时不激活per-image覆盖
  airwaveVolume = cfg.airwaveVolume;
  airwaveDuration = cfg.airwaveDuration;
  airwaveWavelength = cfg.airwaveWavelength;
  airwaveFrequency = cfg.airwaveFrequency;
  airwaveBeatMult = cfg.airwaveBeatMult;
  airwaveBassMult = cfg.airwaveBassMult;
  airwaveIdleMult = cfg.airwaveIdleMult;
  airwaveDirection = cfg.airwaveDirection;
  airwaveAeroDirection = cfg.airwaveAeroDirection;
  airwaveSoundField = cfg.airwaveSoundField;
  // 微风
  windIntervalMin = cfg.windIntervalMin;
  windIntervalMax = cfg.windIntervalMax;
  windForceMin = cfg.windForceMin;
  windForceMax = cfg.windForceMax;
  windDuration = cfg.windDuration;
  windDirection = cfg.windDirection;
  windWavelength = cfg.windWavelength;
  windFrequency = cfg.windFrequency;
  windConstant = cfg.windConstant;
  windStrength = cfg.windStrength;
  windTurbulence = cfg.windTurbulence;
  // 效果开关 (#10838): 快照全局值(全局默认本体/切图恢复的来源)
  swActive = false;
  swCloth = cfg.clothEnabled;
  swSb = cfg.sbEnabled;
  swAirwave = cfg.airwaveEnabled;
  swSoundField = cfg.airwaveSoundField;
}

void PhysicsParams::applyPhysicsToConfig(FccConfig &cfg) const {
  cfg.sbScale = sbScale;
  cfg.sbGravity = sbGravity;
  cfg.sbMeshDivisions = sbMeshDivisions;
  cfg.sbMass = sbMass;
  cfg.sbDamping = sbDamping;
  cfg.sbStiffness = sbStiffness;
  cfg.sbSpringK = sbSpringK;
  cfg.sbDomeHeight = sbDomeHeight;
  cfg.sbInitialImpulse = sbInitialImpulse;
  cfg.sbPokeStrength = sbPokeStrength;
  cfg.sbDragInfluence = sbDragInfluence;
  cfg.sbNestingMassMult = sbNestingMassMult;
  cfg.sbMaxStretch = sbMaxStretch;
  cfg.sbIterations = sbIterations;
  cfg.sbCollisionIterations = sbCollisionIterations;
  // 全图布料
  cfg.sbClothMeshDivisions = sbClothMeshDivisions;
  cfg.sbClothMass = sbClothMass;
  cfg.sbClothDamping = sbClothDamping;
  cfg.sbClothSpringK = sbClothSpringK;
  cfg.sbClothStiffness = sbClothStiffness;
  cfg.sbClothDragInfluence = sbClothDragInfluence;
  cfg.sbClothInitialImpulse = sbClothInitialImpulse;
  cfg.sbClothMaxStretch = sbClothMaxStretch;
  // 微风
  cfg.windIntervalMin = windIntervalMin;
  cfg.windIntervalMax = windIntervalMax;
  cfg.windForceMin = windForceMin;
  cfg.windForceMax = windForceMax;
  cfg.windDuration = windDuration;
  cfg.windDirection = windDirection;
  cfg.windWavelength = windWavelength;
  cfg.windFrequency = windFrequency;
  cfg.windConstant = windConstant;
  cfg.windStrength = windStrength;
  cfg.windTurbulence = windTurbulence;
}

void PhysicsParams::applyAirwaveToConfig(FccConfig &cfg) const {
  // 声浪
  cfg.airwaveVolume = airwaveVolume;
  cfg.airwaveDuration = airwaveDuration;
  cfg.airwaveWavelength = airwaveWavelength;
  cfg.airwaveFrequency = airwaveFrequency;
  cfg.airwaveBeatMult = airwaveBeatMult;
  cfg.airwaveBassMult = airwaveBassMult;
  cfg.airwaveIdleMult = airwaveIdleMult;
  cfg.airwaveDirection = airwaveDirection;
  cfg.airwaveAeroDirection = airwaveAeroDirection;
  cfg.airwaveSoundField = airwaveSoundField;
}

void PhysicsParams::applySwitchesToConfig(FccConfig &cfg) const {
  // 效果开关 (#10838): 本图覆盖全局
  cfg.clothEnabled = swCloth;
  cfg.sbEnabled = swSb;
  cfg.airwaveEnabled = swAirwave;
  cfg.airwaveSoundField = swSoundField;
}

void PhysicsParams::applyToConfig(FccConfig &cfg) const {
  applyPhysicsToConfig(cfg);
  applyAirwaveToConfig(cfg);
}

void PhysicsParams::adoptPhysicsFrom(const PhysicsParams &src) {
  bool awActive = airwaveActive;
  float awVolume = airwaveVolume, awDuration = airwaveDuration,
        awWavelength = airwaveWavelength, awFrequency = airwaveFrequency,
        awBeatMult = airwaveBeatMult, awBassMult = airwaveBassMult,
        awIdleMult = airwaveIdleMult, awDirection = airwaveDirection,
        awAeroDirection = airwaveAeroDirection;
  bool awSoundField = airwaveSoundField;
  // 设置覆盖(阴影/背景音乐/隐藏/顶置)是独立数据, 不随物理字段重置
  bool setAct = settingsActive;
  bool setShadow = shadow;
  std::string setBgmPath = bgmPath;
  int setBgmVol = bgmVolume;
  bool setHidden = hidden;
  bool setTopmost = topmost;
  // 效果开关覆盖(#10838)同为独立数据, 保持不变
  bool swAct = swActive;
  bool swClothV = swCloth, swSbV = swSb, swAirwaveV = swAirwave,
       swSoundFieldV = swSoundField;
  *this = src;
  airwaveActive = awActive;
  airwaveVolume = awVolume;
  airwaveDuration = awDuration;
  airwaveWavelength = awWavelength;
  airwaveFrequency = awFrequency;
  airwaveBeatMult = awBeatMult;
  airwaveBassMult = awBassMult;
  airwaveIdleMult = awIdleMult;
  airwaveDirection = awDirection;
  airwaveAeroDirection = awAeroDirection;
  airwaveSoundField = awSoundField;
  settingsActive = setAct;
  shadow = setShadow;
  bgmPath = std::move(setBgmPath);
  bgmVolume = setBgmVol;
  hidden = setHidden;
  topmost = setTopmost;
  swActive = swAct;
  swCloth = swClothV;
  swSb = swSbV;
  swAirwave = swAirwaveV;
  swSoundField = swSoundFieldV;
}

std::string PhysicsParams::toJsonString() const {
  json j;
  j["active"] = active;
  j["sbScale"] = round6(sbScale);
  j["sbGravity"] = round6(sbGravity);
  j["sbMeshDivisions"] = sbMeshDivisions;
  j["sbMass"] = round6(sbMass);
  j["sbDamping"] = round6(sbDamping);
  j["sbStiffness"] = round6(sbStiffness);
  j["sbSpringK"] = round6(sbSpringK);
  j["sbDomeHeight"] = round6(sbDomeHeight);
  j["sbInitialImpulse"] = round6(sbInitialImpulse);
  j["sbPokeStrength"] = round6(sbPokeStrength);
  j["sbDragInfluence"] = round6(sbDragInfluence);
  j["sbNestingMassMult"] = round6(sbNestingMassMult);
  j["sbMaxStretch"] = round6(sbMaxStretch);
  j["sbIterations"] = sbIterations;
  j["sbCollisionIterations"] = sbCollisionIterations;
  j["sbClothMeshDivisions"] = sbClothMeshDivisions;
  j["sbClothMass"] = round6(sbClothMass);
  j["sbClothDamping"] = round6(sbClothDamping);
  j["sbClothSpringK"] = round6(sbClothSpringK);
  j["sbClothStiffness"] = round6(sbClothStiffness);
  j["sbClothDragInfluence"] = round6(sbClothDragInfluence);
  j["sbClothInitialImpulse"] = round6(sbClothInitialImpulse);
  j["sbClothMaxStretch"] = round6(sbClothMaxStretch);
  j["windIntervalMin"] = round6(windIntervalMin);
  j["windIntervalMax"] = round6(windIntervalMax);
  j["windForceMin"] = round6(windForceMin);
  j["windForceMax"] = round6(windForceMax);
  j["windDuration"] = round6(windDuration);
  j["windDirection"] = round6(windDirection);
  j["windWavelength"] = round6(windWavelength);
  j["windFrequency"] = round6(windFrequency);
  j["windConstant"] = round6(windConstant);
  j["windStrength"] = round6(windStrength);
  j["windTurbulence"] = round6(windTurbulence);
  // 声浪
  j["airwaveActive"] = airwaveActive;
  j["airwaveVolume"] = round6(airwaveVolume);
  j["airwaveDuration"] = round6(airwaveDuration);
  j["airwaveWavelength"] = round6(airwaveWavelength);
  j["airwaveFrequency"] = round6(airwaveFrequency);
  j["airwaveBeatMult"] = round6(airwaveBeatMult);
  j["airwaveBassMult"] = round6(airwaveBassMult);
  j["airwaveIdleMult"] = round6(airwaveIdleMult);
  j["airwaveDirection"] = round6(airwaveDirection);
  j["airwaveAeroDirection"] = round6(airwaveAeroDirection);
  j["airwaveSoundField"] = airwaveSoundField;
  // 设置(阴影/背景音乐) + 隐藏/顶置 + 效果开关(#10838)
  j["settingsActive"] = settingsActive;
  j["shadow"] = shadow;
  j["bgmPath"] = bgmPath;
  j["bgmVolume"] = bgmVolume;
  j["hidden"] = hidden;
  j["topmost"] = topmost;
  j["swActive"] = swActive;
  j["swCloth"] = swCloth;
  j["swSb"] = swSb;
  j["swAirwave"] = swAirwave;
  j["swSoundField"] = swSoundField;
  return j.dump();
}

bool PhysicsParams::parseFromJson(const std::string &jsonStr) {
  json j;
  try {
    j = json::parse(jsonStr);
  } catch (...) {
    return false;
  }
  if (!j.is_object())
    return false;

  if (j.contains("active")) active = j["active"].get<bool>();
  auto getF = [&](const char *key, float def) -> float {
    return j.contains(key) ? j[key].get<float>() : def;
  };
  auto getI = [&](const char *key, int def) -> int {
    return j.contains(key) ? j[key].get<int>() : def;
  };
  sbScale = getF("sbScale", sbScale);
  sbGravity = getF("sbGravity", sbGravity);
  sbMeshDivisions = getI("sbMeshDivisions", sbMeshDivisions);
  sbMass = getF("sbMass", sbMass);
  sbDamping = getF("sbDamping", sbDamping);
  sbStiffness = getF("sbStiffness", sbStiffness);
  sbSpringK = getF("sbSpringK", sbSpringK);
  sbDomeHeight = getF("sbDomeHeight", sbDomeHeight);
  sbInitialImpulse = getF("sbInitialImpulse", sbInitialImpulse);
  sbPokeStrength = getF("sbPokeStrength", sbPokeStrength);
  sbDragInfluence = getF("sbDragInfluence", sbDragInfluence);
  sbNestingMassMult = getF("sbNestingMassMult", sbNestingMassMult);
  sbMaxStretch = getF("sbMaxStretch", sbMaxStretch);
  sbIterations = getI("sbIterations", sbIterations);
  sbCollisionIterations = getI("sbCollisionIterations", sbCollisionIterations);
  sbClothMeshDivisions = getI("sbClothMeshDivisions", sbClothMeshDivisions);
  sbClothMass = getF("sbClothMass", sbClothMass);
  sbClothDamping = getF("sbClothDamping", sbClothDamping);
  sbClothSpringK = getF("sbClothSpringK", sbClothSpringK);
  sbClothStiffness = getF("sbClothStiffness", sbClothStiffness);
  sbClothDragInfluence = getF("sbClothDragInfluence", sbClothDragInfluence);
  sbClothInitialImpulse = getF("sbClothInitialImpulse", sbClothInitialImpulse);
  sbClothMaxStretch = getF("sbClothMaxStretch", sbClothMaxStretch);
  windIntervalMin = getF("windIntervalMin", windIntervalMin);
  windIntervalMax = getF("windIntervalMax", windIntervalMax);
  windForceMin = getF("windForceMin", windForceMin);
  windForceMax = getF("windForceMax", windForceMax);
  windDuration = getF("windDuration", windDuration);
  windDirection = getF("windDirection", windDirection);
  windWavelength = getF("windWavelength", windWavelength);
  windFrequency = getF("windFrequency", windFrequency);
  windConstant = getF("windConstant", windConstant);
  windStrength = getF("windStrength", windStrength);
  windTurbulence = getF("windTurbulence", windTurbulence);
  // 声浪
  airwaveActive = j.contains("airwaveActive") ? j["airwaveActive"].get<bool>() : false;
  airwaveVolume = getF("airwaveVolume", airwaveVolume);
  airwaveDuration = getF("airwaveDuration", airwaveDuration);
  airwaveWavelength = getF("airwaveWavelength", airwaveWavelength);
  airwaveFrequency = getF("airwaveFrequency", airwaveFrequency);
  airwaveBeatMult = getF("airwaveBeatMult", airwaveBeatMult);
  airwaveBassMult = getF("airwaveBassMult", airwaveBassMult);
  airwaveIdleMult = getF("airwaveIdleMult", airwaveIdleMult);
  airwaveDirection = getF("airwaveDirection", airwaveDirection);
  airwaveAeroDirection = getF("airwaveAeroDirection", airwaveAeroDirection);
  airwaveSoundField = j.value("airwaveSoundField", airwaveSoundField);
  // 设置(阴影/背景音乐) + 隐藏/顶置 + 效果开关(#10838)
  settingsActive = j.value("settingsActive", settingsActive);
  shadow = j.value("shadow", shadow);
  bgmPath = j.value("bgmPath", bgmPath);
  bgmVolume = j.value("bgmVolume", bgmVolume);
  hidden = j.value("hidden", hidden);
  topmost = j.value("topmost", topmost);
  swActive = j.value("swActive", swActive);
  swCloth = j.value("swCloth", swCloth);
  swSb = j.value("swSb", swSb);
  swAirwave = j.value("swAirwave", swAirwave);
  swSoundField = j.value("swSoundField", swSoundField);
  return true;
}

// ============================================================================
// OverlayState 方法
// ============================================================================

void OverlayState::setCurrentImage(const std::string &path) {
  resetInteraction();
  // Normalize path separators for consistent key matching
  std::string normPath = path;
  for (auto &c : normPath)
    if (c == '\\')
      c = '/';
  if (currentImage != normPath) {
    // 切换前 如果当前图片无专有物理参数，g_config代表全局值→更新默认值快照
    // 这样用户在设置面板修改的全局参数不会因切换图片而丢失
    if (!currentImage.empty()) {
      auto prevPit = imagePhysics.find(currentImage);
      bool prevHasPhysics = (prevPit != imagePhysics.end() && prevPit->second.active);
      bool prevHasAirwave = (prevPit != imagePhysics.end() && prevPit->second.airwaveActive);
      bool prevHasSwitches = (prevPit != imagePhysics.end() && prevPit->second.swActive);
      // 只有当当前图片既无物理参数覆盖也无声浪参数覆盖且无效果开关覆盖时，
      // g_config代表全局值→更新默认值快照
      // (#2923) 多页虚拟条目(#pN)的 g_config 含文档默认(全图动感强制关/右键
      // 临时开), 不代表全局值 → 不参与默认快照, 防止污染全局
      if (!prevHasPhysics && !prevHasAirwave && !prevHasSwitches &&
          currentImage.find("#p") == std::string::npos) {
        // idleMult=0可能是由线框/水波/粒子等图片自动设置的(非用户选择, 非
        // 音乐模式默认也是0), 快照用临时副本, 不污染g_config
        bool prevHadCurves = hasSoftbodyCurves(currentCurves());
        bool prevHadRipple = hasWaterRippleEffect();
        bool prevHadParticles = hasActiveParticleEffect();
        ensurePhysicsDefaults();
        if (prevHadCurves || prevHadRipple || prevHadParticles) {
          FccConfig tmp = g_config;
          // 快照恢复用默认值与自动逻辑一致: 音乐1 / 非音乐
          // (音乐判定同冷启动兜底: 按当前加载文件扩展名)
          // (#2635) currentImage 是 UTF-8 — 严禁 char* 隐式构造 fs::path
          // (MSVC 按 ACP/GBK 解释 UTF-8 字节, 非法序列 → filesystem 抛
          // std::system_error), 必须经 utf8ToPath 中转。
          tmp.airwaveIdleMult = (g_viewer.isMusic ||
                                 ImageList::isMusicFile(fcc::utf8ToPath(currentImage)))
                                    ? 1.0f : 0.0f;
          s_physicsDefaults.snapshotFromConfig(tmp);
        } else {
          s_physicsDefaults.snapshotFromConfig(g_config);
        }
        s_physicsDefaults.active = false;
      }
    }
    currentImage = normPath;
    load(normPath); // load() 会恢?undoStack/redoStack + physics
    // 应用本图片物理参数覆盖 (或恢复全局默认值)
    ensurePhysicsDefaults();
    auto pit = imagePhysics.find(normPath);
    if (pit != imagePhysics.end() && pit->second.active) {
      // 物理参数 + 声浪参数都从per-image覆盖
      pit->second.applyToConfig(g_config);
    } else if (pit != imagePhysics.end() && pit->second.airwaveActive) {
      // 无物理覆盖但有声浪覆盖: 恢复全局物理默认值(仅物理/微风字段),
      // 声浪参数全部从per-image覆盖(含airwaveSoundField, 修复历史遗漏)
      s_physicsDefaults.applyPhysicsToConfig(g_config);
      pit->second.applyAirwaveToConfig(g_config);
    } else {
      s_physicsDefaults.applyToConfig(g_config);
    }

    // 效果开关 (#10838): 本图swActive覆盖全局, 否则恢复全局值
    if (pit != imagePhysics.end() && pit->second.swActive)
      pit->second.applySwitchesToConfig(g_config);
    else {
      s_physicsDefaults.applySwitchesToConfig(g_config);
      // (#2923) 多页虚拟条目(文档类, source 含 #pN): 全图动感默认关闭
      // (不持久化; 右键菜单/热键可临时开启, 图片参数面板可持久化开启)
      if (normPath.find("#p") != std::string::npos) {
        g_config.clothEnabled = false;
        LOGD("[cloth] virtual page default off: %s\n", normPath.c_str());
      } else {
        LOGD("[cloth] switches from defaults: %s cloth=%d\n",
                 normPath.c_str(), g_config.clothEnabled ? 1 : 0);
      }
    }

    // 全图气动(idleMult)自动默认逻辑:
    // 当前图片有柔体线框 或 水波特效 或 激活粒子效果 + 无持久化声浪设置 → idleMult=0
    //   (线框: 全图布料会干扰柔体; 水波: 全图布料扰动与水波折射冲突;
    //    粒子: 粒子已有自身风力模型, 全图布料气动与粒子效果叠加易过曝)
    // 非音乐模式 + 无线框/水波/粒子 + 无持久化声浪设置 → idleMult=0
    //   (全图气动默认关闭, 用户可在声浪面板手动开启并持久化)
    // 音乐模式 + 无特效 → idleMult=1 (音乐模式全图气动为默认体验,
    // 用户可通过声浪面板修改idleMult并持久化(此时airwaveActive=true)
    bool hasCurves = hasSoftbodyCurves(currentCurves());
    bool hasRipple = hasWaterRippleEffect();
    bool hasParticles = hasActiveParticleEffect();
    // 树林/草地摆动也是声浪消费者(声浪驱动摆动阵风) → idleMult=0
    bool hasSway = hasWindSwayCurves();
    bool hasAirwaveOverride = (pit != imagePhysics.end() && pit->second.airwaveActive);
    // 音乐模式判定优先用 g_viewer.isMusic; 冷启动 showImage L540先于
    // v.isMusic置位时尚未置位, 退化为按当前加载文件扩展名判定(isMusicFile)。
    // 视频模式在本函数调用时同样未置位, 但视频默认=非音乐默认, 判定结果一致。
    bool isMusicFileMode = g_viewer.isMusic
                               ? true
                               : ImageList::isMusicFile(fcc::utf8ToPath(normPath));
    if (hasAirwaveOverride) {
      // idleMult已在上面从per-image覆盖中设置
    } else if (hasCurves || hasRipple || hasParticles || hasSway) {
      g_config.airwaveIdleMult = 0.0f;
    } else {
      // 非音乐模式默认0(全图气动关闭), 音乐模式默认1
      g_config.airwaveIdleMult = isMusicFileMode ? 1.0f : 0.0f;
    }
    // 诊断探针(以-debug/--log等日志模式): 切图默认值链路
    LOGD("[声浪#1673] 切图默认: img='%s' curves=%d ripple=%d particles=%d "
             "sway=%d airwaveOverride=%d 鈫?idleMult=%.2f\n",
             normPath.c_str(), (int)hasCurves, (int)hasRipple,
             (int)hasParticles, (int)hasSway, (int)hasAirwaveOverride,
             g_config.airwaveIdleMult);

    // (#2552风主令) 无GPU(WARP)机: 本图带任一特效 → 布防左下角"正在进行
    // 软件渲染转换..."提示。shader JIT在首次大CS dispatch的主线程调用内
    // 联冻结(实测21.8s), 提示须在卡顿前一帧上屏; 布防入口自判纯软件适配
    // 器(真GPU忽略)+会话仅一轮(JIT逐进程只付一次)。
    if (g_config.fxQuality > 0 &&
        (hasCurves || hasRipple || hasParticles || hasSway))
        busy::warpSimNotifyArm();

    // 粒子设置: 自动加载该媒体绑定的粒子效果列表 (不自动打开面板)
    // 无配置时必须 applySettingsList({}) 清掉上一张图的发射器
    // (否则残留水波等 emitter → 切图后水波不重置)
    // #10446 风主令: 删除旧数据残留的"无线框水波" — 先清数据再应用列表,
    // 新图 emitter 天然无水波 (有水面线框时slot保留, 特效正常)
    // (#2559) 3D模型文件(.fbx/.glb/.gltf)=查看器, 显示主体是模型本身:
    // 不自动套用per-image粒子配置(含历史遗留配置), 切入即清空特效 —
    // 切换文件类型必须清除之前的特效, 否则与上一内容同款粒子配置重生成,
    // 视觉上与"未清除"无法区分(海鸥残留); 查看中仍可经面板手动添加
    pruneOrphanWaterRippleSlots();
    const bool targetIsModel = ImageList::isFbxFile(fcc::utf8ToPath(normPath));
    if (particles::g_particleUI) {
      auto partIt = imageParticles.find(normPath);
      if (!targetIsModel && partIt != imageParticles.end() &&
          !partIt->second.empty()) {
        particles::g_particleUI->applySettingsList(partIt->second);
      } else {
        particles::g_particleUI->applySettingsList({});
      }
    } else {
      // 尚未懒加载: 切到带粒子的图时请求初始化
      if (!targetIsModel) {
        auto partIt = imageParticles.find(normPath);
        if (partIt != imageParticles.end() && !partIt->second.empty())
          g_viewer.requestParticleInit = true;
      }
    }
    // 背景音乐触发在 showImage 媒体类型确定后统一处理
    // (applyImageBgmPlayback) — 此处不能判定新媒体类型(视频/音乐需停止,
    // isMusic此时仍是旧媒体状态)。
  }
}

// (#2830) 自由手绘点序列→贝塞尔锚点(纯拟合, 画线框/矢量图画笔共用口径):
// open=true→开放路径RDP拟合(首尾精确保留); 闭合复杂曲线(拐点>3)精确拟合;
// 简单曲线numAnchors均匀采样。normalizedPoints=归一化坐标。
std::vector<ImVec2> fitFreehandCurveAnchors(
    const std::vector<ImVec2> &normalizedPoints, int numAnchors, float dispW,
    float dispH, float precisionPx, bool open) {
  std::vector<ImVec2> anchors;
  const bool haveDisp = dispW > 0.0f && dispH > 0.0f;
  if (open && haveDisp) {
    std::vector<ImVec2> pathPx;
    pathPx.reserve(normalizedPoints.size());
    for (const auto &p : normalizedPoints)
      pathPx.push_back({p.x * dispW, p.y * dispH});
    anchors = fitOpenPathAnchorsPrecise(
        pathPx, 2.0f * std::max(precisionPx, 0.1f));
    for (auto &a : anchors) {
      a.x /= dispW;
      a.y /= dispH;
    }
  }
  // 复杂曲线(曲率拐点>3)精确拟合分支 — 在图像像素
  // 空间(等距度量)做复杂度分析与拟合, 免疫非等比显示缩放造成的曲率失真。
  // 不限制控制点数量(硬上限 kWireframeMaxAnchors), 精确匹配+最少控制点。
  if (anchors.empty() && haveDisp) {
    std::vector<ImVec2> pathPx;
    pathPx.reserve(normalizedPoints.size());
    for (const auto &p : normalizedPoints)
      pathPx.push_back({p.x * dispW, p.y * dispH});
    if (curveInflectionCount(pathPx) > kFreehandInflectionComplex) {
      // eps = 2×渲染偏差目标: CR插值偏差≈相邻锚点弦高的1/4, 2×弦高预算
      // 保证渲染偏差≈precisionPx (同源补偿系数)
      // (#14061-2) structureCorners=false: 手绘圆润曲线(圆)不做尖角结构化,
      // 防止小圆被直化成多边形
      anchors = fitFreehandAnchorsPrecise(
          pathPx, 2.0f * std::max(precisionPx, 0.1f),
          (int)kWireframeMaxAnchors, /*structureCorners=*/false);
      for (auto &a : anchors) {
        a.x /= dispW;
        a.y /= dispH;
      }
    }
  }
  // 简单曲线(拐点≤3)/未知显示尺寸/精确拟合失败: numAnchors 均匀采样
  if (anchors.empty())
    anchors = fitAnchors(normalizedPoints, numAnchors);
  return anchors;
}

bool OverlayState::addCurveFromFreehand(
    const std::vector<ImVec2> &normalizedPoints, int numAnchors, float dispW,
    float dispH, float precisionPx, bool open) {
  if (normalizedPoints.size() < 3)
    return false;
  // (#2830) 拟合逻辑已拆为共用纯函数(与矢量图画笔同一口径)
  std::vector<ImVec2> anchors = fitFreehandCurveAnchors(
      normalizedPoints, numAnchors, dispW, dispH, precisionPx, open);
  return addCurveFromAnchors(std::move(anchors), open);
}

// (#2895/#14683) 已成形锚点入库(圆/椭圆识别与手绘拟合共用出口)
bool OverlayState::addCurveFromAnchors(std::vector<ImVec2> &&anchors, bool open) {
  // (#2820/#13997) 非闭合曲线2锚点即成立(首尾不连接), 闭合曲线需≥3
  if (anchors.size() < (open ? size_t(2) : size_t(3)))
    return false;
  pushUndo();
  BezierCurve nc = makeBezierCurve(std::move(anchors));
  nc.open = open;
  currentCurves().push_back(std::move(nc));
  save(currentImage);
  return true;
}

// (#2895/#14683风主令) 手绘线框成形统一口径(overlay画线框与矢量图右键笔画共用):
// 最小直径过滤 → 快速弧圆/椭圆识别 → 闭合/开放拟合。screenPoints与dispW/dispH
// 同度量空间(屏幕像素; 编辑器笔画也映射到屏幕像素=阈值容差一致), normPoints=归一化。
// open=Alt非闭合(不做形状识别; 调用方需已追加精确释放点)。
WireframeFit fitWireframeFromFreehand(const std::vector<ImVec2> &screenPoints,
                                      const std::vector<ImVec2> &normPoints,
                                      double durationSec, int numAnchors,
                                      int freehandAnchors, float dispW, float dispH,
                                      float precisionPx, bool open,
                                      const std::function<ImVec2(const ImVec2 &)> &toNorm) {
  WireframeFit r;
  if (screenPoints.size() < 3 || normPoints.size() < 3 || dispW <= 0.f || dispH <= 0.f)
    return r;
  if (computeScreenBBoxMaxDim(screenPoints) < g_config.sbRmbDrawMinDiameter) return r;

  float sweepAngle = computeTotalSweepAngleDeg(screenPoints);
  // (#2820) 非闭合曲线不做圆/椭圆形状识别(二者为闭合轮廓)
  bool isArc = !open && (durationSec < g_config.sbRmbDrawArcTimeMax &&
                         sweepAngle < g_config.sbRmbDrawArcTurnbackDeg);
  if (isArc) {
    ChordSagitta cs = computeChordSagitta(screenPoints);
    if (cs.ratio > g_config.sbRmbDrawArcSagittaRatio) {
      auto circle = circleAnchorsFromChord(cs.chordStart, cs.chordEnd, numAnchors, dispW, dispH);
      if (circle.size() >= 3) {
        r.anchors.reserve(circle.size());
        for (const auto &sp : circle) r.anchors.push_back(toNorm(sp));
        r.kind = WireframeFit::Circle;
      }
    } else {
      auto ellipse = ellipseAnchorsFromArc(screenPoints, normPoints, numAnchors, dispW, dispH);
      if (ellipse.size() >= 3) {
        r.anchors.reserve(ellipse.size());
        for (const auto &sp : ellipse) r.anchors.push_back(toNorm(sp));
        r.kind = WireframeFit::Ellipse;
      }
    }
    return r;   // 识别失败(kind=0)=不成形, 与旧overlay行为一致(不回退拟合)
  }

  r.anchors = fitFreehandCurveAnchors(normPoints, freehandAnchors, dispW, dispH, precisionPx, open);
  // (#2820/#13997) 非闭合2锚点即成立, 闭合需≥3
  if (r.anchors.size() >= (open ? size_t(2) : size_t(3))) r.kind = WireframeFit::Curve;
  else r.anchors.clear();
  return r;
}

void OverlayState::deleteCurrentCurves() {
  auto &curves = currentCurves();
  if (!curves.empty()) {
    const bool hadWater = hasWaterSurfaceCurves();
    pushUndo();
    curves.clear();
    save(currentImage);
    // 删除所有水面线框时清除自动水波粒子
    if (hadWater && particles::g_particleUI)
      particles::g_particleUI->clearWaterRippleParticles();
  }
}

void OverlayState::deleteCurve(int curveIdx) {
  auto &curves = currentCurves();
  if (curveIdx >= 0 && curveIdx < (int)curves.size()) {
    // 仅当删掉的是水面线框、且删后已无其余水面时清除水波粒子
    const bool wasWater =
        curves[curveIdx].objectKind == ObjectKind::Water &&
        curves[curveIdx].anchors.size() >= 3;
    pushUndo();
    curves.erase(curves.begin() + curveIdx);
    save(currentImage);
    if (wasWater && !hasWaterSurfaceCurves() && particles::g_particleUI)
      particles::g_particleUI->clearWaterRippleParticles();
  }
}

bool OverlayState::deleteControlPoint(int curveIdx, int anchorIdx) {
  auto &curves = currentCurves();
  if (curveIdx < 0 || curveIdx >= (int)curves.size())
    return false;
  auto &anchors = curves[curveIdx].anchors;
  if (anchorIdx < 0 || anchorIdx >= (int)anchors.size())
    return false;
  // 矩形线框: 4角固定, 不可删除控制点(删除会破坏矩形形状)
  if (curves[curveIdx].isRect)
    return false;
  // (#2874) 删点后有效曲线口径: 开曲线≥2锚点, 闭合≥3锚点(#2820统一口径)。
  // 3锚点闭合线框删1点→剩2锚点转为非闭合线段(open), 不再整条删除;
  // 2锚点开曲线删1点→仅剩1点无效→整条删除(孤立点规则, 同#2855合并退化)。
  const bool wasWater = curves[curveIdx].objectKind == ObjectKind::Water &&
                        curves[curveIdx].anchors.size() >= 3;
  const bool open = curves[curveIdx].open;
  if (anchors.size() <= 2) {
    deleteCurve(curveIdx);
    return true;
  }
  pushUndo();
  anchors.erase(anchors.begin() + anchorIdx);
  // 闭合3点删1点 → 剩2锚点闭合无效 → 转为非闭合线段(2锚点开曲线合法)
  if (!open && anchors.size() == 2)
    curves[curveIdx].open = true;
  save(currentImage);
  // 删点致水面线框(≥3锚点)失效 → 清除自动水波粒子(同deleteCurve联动)
  if (wasWater && !hasWaterSurfaceCurves() && particles::g_particleUI)
    particles::g_particleUI->clearWaterRippleParticles();
  return true;
}

bool OverlayState::duplicateControlPoint(int curveIdx, int anchorIdx) {
  auto &curves = currentCurves();
  if (curveIdx < 0 || curveIdx >= (int)curves.size())
    return false;
  auto &anchors = curves[curveIdx].anchors;
  if (anchorIdx < 0 || anchorIdx >= (int)anchors.size())
    return false;
  // 矩形线框: 4角固定, 不可添加控制点(添加会破坏矩形形状)
  if (curves[curveIdx].isRect)
    return false;
  pushUndo();
  // 复制锚点并插入到其后方（与原点稍有偏移，方便用户拖动区分?
  ImVec2 src = anchors[anchorIdx];
  ImVec2 next = anchors[(anchorIdx + 1) % (int)anchors.size()];
  // 偏移: 向当前锚点与下一锚点连线中点方向移动一小段距离
  ImVec2 offset((next.x - src.x) * 0.15f, (next.y - src.y) * 0.15f);
  ImVec2 dup(src.x + offset.x, src.y + offset.y);
  anchors.insert(anchors.begin() + anchorIdx + 1, dup);
  save(currentImage);
  return true;
}

// (#2853) 截断线框 — 语义见 curve.h 声明处注释
int OverlayState::severCurveAtAnchor(int curveIdx, int anchorIdx) {
  auto &curves = currentCurves();
  if (curveIdx < 0 || curveIdx >= (int)curves.size())
    return 0;
  BezierCurve &c = curves[curveIdx];
  if (anchorIdx < 0 || anchorIdx >= (int)c.anchors.size())
    return 0;
  int n = (int)c.anchors.size();
  if (!c.open) {
    // 闭合线框→非闭合曲线: 锚点环以截断点为起点重排, 尾部复制该点 —
    // 首尾两个同位点即"复制的控制点", 互不连接(开放曲线不闭合回环)
    if (n < 3)
      return 0;
    pushUndo();
    std::vector<ImVec2> rotated;
    rotated.reserve((size_t)n + 1);
    for (int k = 0; k <= n; k++)
      rotated.push_back(c.anchors[(anchorIdx + k) % n]);
    c.anchors = std::move(rotated);
    c.open = true;
    save(currentImage);
    return 1;
  }
  // 非闭合曲线→两段: 截断点复制为两段公共端点(第二段起点), 第二段
  // 紧随原曲线插入, 属性(inverted/physics/objectKind/isRect)整体继承
  if (n < 3 || anchorIdx == 0 || anchorIdx == n - 1)
    return 0;   // 端点处无中段可拆
  pushUndo();
  BezierCurve second = c;
  second.anchors.assign(c.anchors.begin() + anchorIdx, c.anchors.end());
  c.anchors.resize((size_t)anchorIdx + 1);
  curves.insert(curves.begin() + curveIdx + 1, std::move(second));
  save(currentImage);
  return 2;
}

// ============================================================================
// (#2855) 控制点合并 — 几何核心 + viewer 路径
// 规则: 孤立控制点删除 / 两控制点之间至多一条线 / 单控制点至多连2条线
// (超出的线分配同位新控制点) / 新控制点数最少
// ============================================================================

namespace {
// 环形下标(非负模)
inline int cycIdx(int i, int n) { return ((i % n) + n) % n; }
} // namespace

bool ctrlPtMergeSelf(const BezierCurve &c, int srcIdx, int dstIdx,
                     CtrlPtMergeGeom &out) {
  int n = (int)c.anchors.size();
  const bool valid = c.open ? n >= 2 : n >= 3;
  if (!valid || srcIdx < 0 || srcIdx >= n || dstIdx < 0 || dstIdx >= n ||
      srcIdx == dstIdx)
    return false;
  out = CtrlPtMergeGeom{};
  const ImVec2 mpos = c.anchors[dstIdx]; // 合并点=目标锚点位置
  if (!c.open) {
    // ---- 闭合线框: k=src正向到dst的边数 [1, n-1] ----
    const int k = cycIdx(dstIdx - srcIdx, n);
    if (k == 1 || k == n - 1) {
      // 相邻合并: 直连边成自环→删除(两点间至多一条线), 其余绕行成环
      // (锚点少1; 合并点在直连边之外的一侧)。3点线框→2点曲线(规则2)
      const int start = (k == 1) ? dstIdx : srcIdx;
      out.main.reserve((size_t)n - 1);
      out.main.push_back(mpos);
      for (int s = 1; s <= n - 2; s++)
        out.main.push_back(c.anchors[cycIdx(start + s, n)]);
      out.mainOpen = (out.main.size() == 2); // 规则2: 两点闭环→开曲线
      return true;
    }
    // 跨点合并: 环拆为两段(figure-8逆操作)。合并点4条边>2(规则3) →
    // 第二段用1个同位新控制点承接(最少分配); 两段独立成环
    out.main.reserve((size_t)k);
    out.main.push_back(mpos);
    for (int s = 1; s <= k - 1; s++)
      out.main.push_back(c.anchors[cycIdx(srcIdx + s, n)]);
    out.mainOpen = (out.main.size() == 2); // 规则2
    out.hasSecond = true;
    out.second.reserve((size_t)(n - k));
    out.second.push_back(mpos); // 同位新控制点
    for (int s = 1; s <= (n - k) - 1; s++)
      out.second.push_back(c.anchors[cycIdx(dstIdx + s, n)]);
    out.secondOpen = (out.second.size() == 2); // 规则2
    return true;
  }
  // ---- 非闭合曲线 ----
  const int a = std::min(srcIdx, dstIdx), b = std::max(srcIdx, dstIdx);
  if (b - a == 1) {
    // 相邻合并: 直连边自环→删除, 少1锚点; 2锚点开曲线→整条删除(孤立点)
    if (n == 2) {
      out.removeSrc = true;
      return true;
    }
    out.main.reserve((size_t)n - 1);
    for (int i = 0; i < a; i++)
      out.main.push_back(c.anchors[i]);
    out.main.push_back(mpos);
    for (int i = b + 1; i < n; i++)
      out.main.push_back(c.anchors[i]);
    out.mainOpen = true; // 开曲线少1锚点(规则5: 相邻合并)
    return true;         // n-1≥2
  }
  if (a == 0 && b == n - 1) {
    // 首尾合并: 闭环成线框 [M, p1..p_{n-2}]; n==3时2锚点按规则2转开曲线
    out.main.reserve((size_t)n - 1);
    out.main.push_back(mpos);
    for (int i = 1; i <= n - 2; i++)
      out.main.push_back(c.anchors[i]);
    out.mainOpen = (out.main.size() < 3);
    return true;
  }
  // 跨点合并: 中段[p_a..p_b]闭合成环, 首尾两外侧段经同位新控制点接成
  // 开曲线(规则3最少新点=1)。含原首锚点p_0的段替换源槽位(与截断惯例
  // 一致), 另一段紧随其后插入
  std::vector<ImVec2> loop; // 中段环
  loop.reserve((size_t)(b - a));
  loop.push_back(mpos);
  for (int i = a + 1; i <= b - 1; i++)
    loop.push_back(c.anchors[i]);
  const bool loopOpen = (loop.size() == 2); // 规则2
  std::vector<ImVec2> rest; // 外侧段(含原首尾两端)
  rest.reserve((size_t)(a + 1 + (n - 1 - b)));
  for (int i = 0; i < a; i++)
    rest.push_back(c.anchors[i]);
  rest.push_back(mpos); // 同位新控制点(M')
  for (int i = b + 1; i < n; i++)
    rest.push_back(c.anchors[i]);
  if (a > 0) {
    out.main = std::move(rest);
    out.mainOpen = true;
    out.hasSecond = true;
    out.second = std::move(loop);
    out.secondOpen = loopOpen;
  } else {
    out.main = std::move(loop);
    out.mainOpen = loopOpen;
    out.hasSecond = true;
    out.second = std::move(rest);
    out.secondOpen = true;
  }
  return true;
}

bool ctrlPtMergeTwoCurves(const BezierCurve &src, int srcIdx,
                          const BezierCurve &dst, int dstIdx,
                          std::vector<ImVec2> &outAnchors, bool &outOpen) {
  const int n = (int)src.anchors.size(), m = (int)dst.anchors.size();
  if (src.open != dst.open)
    return false; // 开闭混合不合并
  if (srcIdx < 0 || srcIdx >= n || dstIdx < 0 || dstIdx >= m)
    return false;
  outAnchors.clear();
  const ImVec2 mpos = dst.anchors[dstIdx]; // 合并点=目标锚点位置
  if (src.open) {
    // 两开曲线: 源/目标锚点均须首/尾端点 → 端到端拼接为一条开曲线
    if (n < 2 || m < 2)
      return false;
    if ((srcIdx != 0 && srcIdx != n - 1) || (dstIdx != 0 && dstIdx != m - 1))
      return false;
    outAnchors.reserve((size_t)(n + m - 1));
    // 源段: 从拖动端点对侧向拖动端点排列(去掉拖动端点)
    if (srcIdx == n - 1) {
      for (int i = 0; i <= n - 2; i++)
        outAnchors.push_back(src.anchors[i]);
    } else {
      for (int i = n - 1; i >= 1; i--)
        outAnchors.push_back(src.anchors[i]);
    }
    outAnchors.push_back(mpos); // 合并点
    // 目标段: 从目标端点向对侧排列(去掉目标端点)
    if (dstIdx == 0) {
      for (int i = 1; i <= m - 1; i++)
        outAnchors.push_back(dst.anchors[i]);
    } else {
      for (int i = m - 2; i >= 0; i--)
        outAnchors.push_back(dst.anchors[i]);
    }
    outOpen = true;
    return (int)outAnchors.size() >= 3; // n+m-1≥3 恒成立(各≥2)
  }
  // 两闭线框: 任意锚点 → 单条 figure-8 闭曲线(合并点处两份同位控制点,
  // 原边全部保留: an→M'与bm→M为改名端点, M/M'各连2条=规则3最少分配)
  if (n < 3 || m < 3)
    return false;
  outAnchors.reserve((size_t)(n + m));
  outAnchors.push_back(mpos); // M
  for (int s = 1; s <= n - 1; s++)
    outAnchors.push_back(src.anchors[cycIdx(srcIdx + s, n)]);
  outAnchors.push_back(mpos); // M'(同位新控制点)
  for (int s = 1; s <= m - 1; s++)
    outAnchors.push_back(dst.anchors[cycIdx(dstIdx + s, m)]);
  outOpen = false;
  return true;
}

int OverlayState::mergeControlPoints(int srcCurve, int srcAnchor,
                                     int dstCurve, int dstAnchor) {
  auto &curves = currentCurves();
  if (srcCurve < 0 || srcCurve >= (int)curves.size() || dstCurve < 0 ||
      dstCurve >= (int)curves.size())
    return 0;
  if (srcAnchor < 0 || srcAnchor >= (int)curves[srcCurve].anchors.size() ||
      dstAnchor < 0 || dstAnchor >= (int)curves[dstCurve].anchors.size())
    return 0;
  if (srcCurve == dstCurve && srcAnchor == dstAnchor)
    return 0;
  // 被移除曲线是否为水面(删后无水面则清除自动水波粒子, 与deleteCurve同)
  bool removedWater = false;
  if (srcCurve == dstCurve) {
    // ---- 自合并 ----
    CtrlPtMergeGeom g;
    if (!ctrlPtMergeSelf(curves[srcCurve], srcAnchor, dstAnchor, g))
      return 0;
    if (g.removeSrc) {
      removedWater = curves[srcCurve].objectKind == ObjectKind::Water &&
                     curves[srcCurve].anchors.size() >= 3;
      curves.erase(curves.begin() + srcCurve);
      save(currentImage);
      if (removedWater && !hasWaterSurfaceCurves() && particles::g_particleUI)
        particles::g_particleUI->clearWaterRippleParticles();
      return 4; // 退化: 2锚点开曲线整条删除
    }
    curves[srcCurve].anchors = std::move(g.main);
    curves[srcCurve].open = g.mainOpen;
    curves[srcCurve].isRect = false; // 合并结果不再保持矩形锚点结构
    if (g.hasSecond) {
      BezierCurve second = curves[srcCurve]; // 属性整体继承(参数用前者)
      second.anchors = std::move(g.second);
      second.open = g.secondOpen;
      second.isRect = false;
      curves.insert(curves.begin() + srcCurve + 1, std::move(second));
    }
    save(currentImage);
    return 3;
  }
  // ---- 跨曲线/跨线框合并 ----
  std::vector<ImVec2> merged;
  bool mergedOpen = false;
  if (!ctrlPtMergeTwoCurves(curves[srcCurve], srcAnchor, curves[dstCurve],
                            dstAnchor, merged, mergedOpen))
    return 0;
  removedWater = curves[dstCurve].objectKind == ObjectKind::Water &&
                 curves[dstCurve].anchors.size() >= 3;
  // 合并结果写入源(前者)槽位: physics/objectKind/inverted保持源曲线原值
  curves[srcCurve].anchors = std::move(merged);
  curves[srcCurve].open = mergedOpen;
  curves[srcCurve].isRect = false;
  curves.erase(curves.begin() + dstCurve);
  save(currentImage);
  if (removedWater && !hasWaterSurfaceCurves() && particles::g_particleUI)
    particles::g_particleUI->clearWaterRippleParticles();
  return curves[srcCurve].open ? 1 : 2; // 1=两曲线并一 2=两线框并一
}

// ============================================================================
// Undo/Redo
// ============================================================================

void OverlayState::pushUndo() {
  // 编辑器模式: 统一历史由 editor::HistoryManager 管理, 不走 undoStack
  if (activeCurveOverride)
    return;
  if (currentImage.empty())
    return;
  // (#2558) 新编辑前先恢复磁盘历史(懒加载), 保证时间线连续
  ensureHistoryLoaded();
  // 先把粒子持久化变更(若有)入栈, 再入本编辑快照 — 保证混合时间线
  // 顺序正确: 撤销时先回退线框编辑, 再回退未入栈的粒子编辑
  observeParticlesForUndo();
  OverlaySnapshot snap;
  snap.curves = currentCurves(); // snapshot
  if (undoObservedValid) {
    snap.particles = undoObservedParticles;
    snap.hasParticles = true;
  }
  undoStack.push_back(std::move(snap));
  if (undoStack.size() > MAX_UNDO)
    undoStack.erase(undoStack.begin());
  redoStack.clear(); // new action invalidates redo history
  undoParticlesLastPush = false; // 栈顶=线框条目 (突发并入仅限observe连续推送)
  historyDirty = true;           // (#2558) 栈变化 → save时落盘history
}

bool OverlayState::popUndo() {
  // 编辑器模式没有push过 → 无栈可弹
  if (activeCurveOverride)
    return false;
  ensureHistoryLoaded(); // (#2558) 懒加载后栈空判断才准确
  if (undoStack.empty())
    return false;
  undoStack.pop_back();
  historyDirty = true;
  return true;
}

bool OverlayState::undo() {
  // (#2897风主令) 编辑器模式: 统一历史由 editor::HistoryManager 管理,
  // 看图模式undo栈与编辑器曲线互不可见(popUndo/pushUndo/observe同款守卫,
  // undo/redo漏守卫会把看图历史快照恢复进currentCurves()=编辑器曲线集,
  // 或把编辑器曲线快照混入redoStack串台到看图模式)。
  if (activeCurveOverride)
    return false;
  LOGD("[Undo#1818] undo()调用: undo栈=%zu redo栈=%zu\n", undoStack.size(),
           redoStack.size());
  ensureHistoryLoaded(); // (#2558) 恢复磁盘历史(在observe入栈之前)
  // 未入栈的粒子持久化变更先入栈 (可能与栈空判断交互, 必须先observe)
  observeParticlesForUndo();
  if (undoStack.empty())
    return false;
  // Save current state to redo (曲线+粒子持久化值)
  {
    if (!undoObservedValid)
      syncUndoObservedParticles();
    OverlaySnapshot cur;
    cur.curves = currentCurves();
    cur.particles = undoObservedParticles;
    cur.hasParticles = undoObservedValid;
    redoStack.push_back(std::move(cur));
    if (redoStack.size() > MAX_UNDO)
      redoStack.erase(redoStack.begin());
  }
  // Restore from undo
  OverlaySnapshot snap = std::move(undoStack.back());
  undoStack.pop_back();
  currentCurves() = std::move(snap.curves);
  if (snap.hasParticles) {
    LOGD("[Undo#1818] undo恢复粒子: slots=%zu\n", snap.particles.size());
    restoreParticlesForUndo(snap.particles);
  }
  undoParticlesLastPush = false; // 栈顶已被消费
  historyDirty = true;           // (#2558) 栈变化(save内落盘history)
  save(currentImage);
  return true;
}

bool OverlayState::redo() {
  // (#2897风主令) 编辑器模式守卫(同undo: 统一历史由editor管理, 互不可见)
  if (activeCurveOverride)
    return false;
  ensureHistoryLoaded(); // (#2558) 恢复磁盘历史(在observe入栈之前)
  // 未入栈的粒子持久化变更先入栈 (observe可能清空redoStack → 恰当:
  // 新动作作废重做历史, 本次redo自然失败)
  observeParticlesForUndo();
  if (redoStack.empty())
    return false;
  // Save current state to undo
  {
    OverlaySnapshot cur;
    cur.curves = currentCurves();
    cur.particles = undoObservedParticles;
    cur.hasParticles = undoObservedValid;
    undoStack.push_back(std::move(cur));
    if (undoStack.size() > MAX_UNDO)
      undoStack.erase(undoStack.begin());
  }
  // Restore from redo
  OverlaySnapshot snap = std::move(redoStack.back());
  redoStack.pop_back();
  currentCurves() = std::move(snap.curves);
  if (snap.hasParticles) {
    LOGD("[Undo#1818] redo恢复粒子: slots=%zu\n", snap.particles.size());
    restoreParticlesForUndo(snap.particles);
  }
  undoParticlesLastPush = false; // 栈顶为本次压入的当前状态快照
  historyDirty = true;           // (#2558) 栈变化(save内落盘history)
  save(currentImage);
  return true;
}

// ============================================================================
// 粒子编辑撤销 (以持久化数据为基准, 与线框编辑混合时间线)
// ============================================================================

void OverlayState::syncUndoObservedParticles() {
  undoObservedImage = currentImage;
  {
    std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
    auto it = imageParticles.find(currentImage);
    undoObservedParticles =
        (it != imageParticles.end()) ? it->second : std::vector<particles::ParticleSettings>();
  }
  undoObservedValid = !currentImage.empty();
  // 基准重建 → 突发状态复位 (防跨图/跨加载错误并入)
  undoParticlesLastChange = 0.0;
  undoParticlesLastPush = false;
}

void OverlayState::observeParticlesForUndo() {
  if (activeCurveOverride)
    return; // 编辑器模式: 统一历史由editor::HistoryManager管理
  if (currentImage.empty())
    return;
  // 切图后首次/基准未初始化: 仅重建基准 (不入栈)
  if (!undoObservedValid || undoObservedImage != currentImage) {
    syncUndoObservedParticles();
    return;
  }
  // 读取当前持久化粒子列表 (g_imgPartMtx: worker线程可能写)
  std::vector<particles::ParticleSettings> now;
  {
    std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
    auto it = imageParticles.find(currentImage);
    if (it != imageParticles.end())
      now = it->second;
  }
  if (now == undoObservedParticles)
    return; // 无变化
  const double nowT =
      std::chrono::duration<double>(std::chrono::steady_clock::now()
                                        .time_since_epoch())
          .count();
  const bool burst = undoParticlesLastPush && undoParticlesLastChange > 0.0 &&
                     (nowT - undoParticlesLastChange) < 0.8;
  undoParticlesLastChange = nowT;
  // 旧基准 = 变化前状态 (突发时栈顶条目已持有突发起点, 无需再入栈)
  std::vector<particles::ParticleSettings> before =
      std::move(undoObservedParticles);
  undoObservedParticles = std::move(now);
  if (burst)
    return; // 连续编辑突发: 并入栈顶已有粒子条目 (撤销一次=回退整段拖动)
  ensureHistoryLoaded(); // (#2558) 入栈前恢复磁盘历史(懒加载,时间线连续)
  // 持久化粒子变化 → 变化前状态入栈 (曲线组件=当前值, 本操作不动曲线)
  OverlaySnapshot snap;
  snap.curves = currentCurves();
  snap.particles = std::move(before);
  snap.hasParticles = true;
  undoStack.push_back(std::move(snap));
  if (undoStack.size() > MAX_UNDO)
    undoStack.erase(undoStack.begin());
  redoStack.clear(); // 新动作作废重做历史
  undoParticlesLastPush = true;
  historyDirty = true; // (#2558) 栈变化 → save时落盘history
  LOGD("[Undo#1818] 粒子编辑入栈: undo=%zu burst=%d\n", undoStack.size(),
           burst ? 1 : 0);
}

void OverlayState::restoreParticlesForUndo(
    const std::vector<particles::ParticleSettings> &ps) {
  {
    std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
    if (ps.empty())
      imageParticles.erase(currentImage);
    else
      imageParticles[currentImage] = ps;
  }
  undoObservedParticles = ps;
  undoObservedValid = !currentImage.empty();
  undoObservedImage = currentImage;
  // 发射器/面板以恢复的持久化数据重建 (显示立刻随undo/redo更新)
  if (onParticlesRestored)
    onParticlesRestored();
}

// ============================================================================
// 复制/粘贴/剪切
// ============================================================================

void OverlayState::copyCurves() {
  // 有悬停曲?鈫?复制该曲线；否则复制全部
  if (hoverCurveIdx >= 0 && hoverCurveIdx < (int)currentCurves().size()) {
    clipboard.clear();
    clipboard.push_back(currentCurves()[hoverCurveIdx]);
  } else {
    clipboard = currentCurves();
  }
  // 同步写系统剪贴板(自定义JSON格式, 支持跨fcc进程粘贴)
  if (!clipboard.empty())
    curvesWriteSystemClipboard(clipboard);
}

bool OverlayState::pasteCurves(const ImVec2 &mouseNorm) {
  // 跨进程同步: 其他fcc进程复制后(系统剪贴板被外部更新) → 导入最新线框
  curvesImportFromSystemClipboard(clipboard);
  if (clipboard.empty())
    return false;

  // 计算 clipboard 中所有曲线锚点的整体中心
  ImVec2 center(0, 0);
  int count = 0;
  for (const auto &c : clipboard)
    for (const auto &a : c.anchors) {
      center.x += a.x;
      center.y += a.y;
      count++;
    }
  if (count > 0) {
    center.x /= count;
    center.y /= count;
  }

  // 偏移量 = 鼠标位置 - 粘贴板中心
  ImVec2 offset(mouseNorm.x - center.x, mouseNorm.y - center.y);

  pushUndo();
  for (const auto &c : clipboard) {
    BezierCurve nc;
    nc.anchors.reserve(c.anchors.size());
    for (const auto &a : c.anchors)
      nc.anchors.push_back(ImVec2(a.x + offset.x, a.y + offset.y));
    nc.isRect = c.isRect;   // 复制矩形线框标志
    nc.inverted = c.inverted; // 复制反相线框标志
    nc.physics = c.physics; // 复制线框独立物理参数
    nc.objectKind = c.objectKind;
    currentCurves().push_back(std::move(nc));
  }
  save(currentImage);
  return true;
}

void OverlayState::cutCurves() {
  if (currentCurves().empty())
    return;
  copyCurves();
  pushUndo();
  if (hoverCurveIdx >= 0 && hoverCurveIdx < (int)currentCurves().size()) {
    currentCurves().erase(currentCurves().begin() + hoverCurveIdx);
    hoverCurveIdx = -1;
    hoverAnchorIdx = -1;
  } else {
    currentCurves().clear();
  }
  save(currentImage);
}
// ============================================================================
// JSON 持久?(.fcc.json) 鈥?使用 nlohmann/json
// ============================================================================

// (using json = nlohmann::json; 已在前面声明)

// 将 float 四舍五入到6位小数（以double精度运算），用于紧凑JSON序列化
// 减小元数据体积 提高读写效率
static double round6(float v) {
  return std::round((double)v * 1e6) / 1e6;
}

// 统一的ParticleSettings JSON 解析 (所有地方共用同一个, 避免默认值不一致
// 默认值来自ParticleSettings 结构体定义
static particles::ParticleSettings parseParticleSettingsFromJson(const json &pj) {
    // 值初始化{}压栈残留padding — ParticleSettings含5个bool后各
    // 3字节padding为栈垃圾(每帧变化), 零初始化防御性清零
    particles::ParticleSettings ps{}; // 使用结构体默认值
    // active开关已删除(#10227): slot数据存在即激活; 旧档"active"字段忽略
    ps.preset        = pj.value("preset", ps.preset);
    ps.particleCount = pj.value("count", ps.particleCount);
    // 旧档windStrength/windDirection/turbulence字段已废除(粒子面板风统一
    // 全局微风/声浪), 读取忽略
    ps.scope         = pj.value("scope", ps.scope);
    ps.selectedType  = pj.value("selectedType", ps.selectedType);
    {
      // 动态类型(扩展注册)按名解析 — 数字id与会话注册序耦合(扩展缺席/注册
      // 顺序变化即悬空), 名字跨会话稳定:
      //   名字可解析 → selectedType=当前会话id(注册序无关);
      //   名字未注册(冷启动sidecar解析早于扩展lua注册) → 保留名字/id原样 —
      //     register_type注册成功时按名扫描复活+重建当前媒体发射器;
      //   无名/空名旧档+动态id未注册 → 数据保留无发射器(创建侧防御;
      //     active开关已删除, 数据在场即激活).
      // 创建侧防御见createCustomEmitter(未注册动态类型跳过建发射器)。
      std::string tn = pj.value("selectedTypeName", std::string());
      if (!tn.empty()) {
        ps.selectedTypeName = tn;
        if (ps.selectedType >= (int)particles::ParticleType::Count) {
          int byName = particles::ParticleRegistry::instance().typeByName(tn);
          if (byName >= 0)
            ps.selectedType = byName;
        }
      }
    }
    ps.paramTexIdx   = pj.value("paramTexIdx", ps.paramTexIdx);
    // (#2641)云雾(11)已并入烟雾(12) — 旧档归一化: 类型改12+变体重映射
    // (paramTexIdx为1-based变体号, 0=随机保持不变)
    const bool wasCloudMist =
        (ps.selectedType == (int)particles::ParticleType::CloudMist);
    if (wasCloudMist) {
        ps.selectedType = (int)particles::ParticleType::Smoke;
        if (ps.paramTexIdx > 0)
            ps.paramTexIdx = 1 + particles::legacyCloudMistSvToSmoke(ps.paramTexIdx - 1);
    }
    // (#2919)旧闪电(type9)独立类别删除 → 归一化为 流光·电场(sv7): 变体号固定
    // =8(1-based); 特效/物理参数无语义延续 → 在json读取之后按电场默认重置
    const bool wasLightning =
        (ps.selectedType == (int)particles::ParticleType::Lightning);
    if (wasLightning) {
        ps.selectedType = (int)particles::ParticleType::Spark;
        ps.paramTexIdx = particles::kSparkFieldVariant + 1;
    }
    ps.paramMeshIdx  = pj.value("paramMeshIdx", ps.paramMeshIdx);
    ps.paramGravity  = 9.8f;  // 固定常量
    ps.paramWindFactor = pj.value("paramWindFactor", ps.paramWindFactor);
    ps.paramSize     = pj.value("paramSize", ps.paramSize);
    ps.paramLife     = pj.value("paramLife", ps.paramLife);
    ps.paramEmitRate = pj.value("paramEmitRate", ps.paramEmitRate);
    ps.paramSpeed    = pj.value("paramSpeed", ps.paramSpeed);
    ps.paramHue      = pj.value("paramHue", ps.paramHue);
    ps.paramLightness = pj.value("paramLightness", ps.paramLightness);
    ps.paramSaturation = pj.value("paramSaturation", ps.paramSaturation);
    ps.paramAlpha    = pj.value("paramAlpha", ps.paramAlpha);
    ps.paramBounce   = pj.value("paramBounce", ps.paramBounce);
    ps.paramMass     = pj.value("paramMass", ps.paramMass);
    ps.pixelCollision = pj.value("pixelCollision", ps.pixelCollision);
    // 老档(#2441前)无breezeScale/airwaveScale字段: 结构体默认0会让全部emitter
    // 微风系数=0 → hasExternalWindConsumers()=false → 微风引擎整帧不跑(调参无效)。
    // 字段缺失时按已解析的selectedType填类型权威默认(与registry创建/面板
    // applyTypeDefaults同源); 动态类型(>=Count)保守0(扩展注册时自带)
    int wcType = ps.selectedType;
    float defBreeze = (wcType >= 0 && wcType < (int)particles::ParticleType::Count)
                          ? particles::getDefaultBreeze((particles::ParticleType)wcType)
                          : 0.0f;
    float defAirwave = (wcType >= 0 && wcType < (int)particles::ParticleType::Count)
                           ? particles::getDefaultAirwave((particles::ParticleType)wcType)
                           : 0.0f;
    ps.breezeScale   = pj.contains("breezeScale") ? pj.value("breezeScale", ps.breezeScale) : defBreeze;
    ps.airwaveScale  = pj.contains("airwaveScale") ? pj.value("airwaveScale", ps.airwaveScale) : defAirwave;
    // (#2641)云雾旧档缺微风/声浪字段: 云组变体(白云/乌云/蒸气/雾气/毒气)原云雾
    // 语义不受影响 — defBreeze(12)=1000对云组是错的, 强制回0(shader层云组亦豁免)
    if (wasCloudMist) {
        if (!pj.contains("breezeScale"))  ps.breezeScale  = 0.0f;
        if (!pj.contains("airwaveScale")) ps.airwaveScale = 0.0f;
    }
    ps.emitPositionMode = pj.value("emitPositionMode", ps.emitPositionMode);
    ps.emitPosX      = pj.value("emitPosX", ps.emitPosX);
    ps.emitPosY      = pj.value("emitPosY", ps.emitPosY);
    ps.emitRadius    = std::clamp(pj.value("emitRadius", ps.emitRadius), 0.0f, 1.0f);
    ps.placeYaw      = pj.value("placeYaw", ps.placeYaw);
    ps.placePitch    = std::clamp(pj.value("placePitch", ps.placePitch), -1.55f, 1.55f);
    ps.vfxA          = pj.value("vfxA", ps.vfxA);
    ps.vfxB          = pj.value("vfxB", ps.vfxB);
    ps.vfxC          = pj.value("vfxC", ps.vfxC);
    ps.vfxD          = pj.value("vfxD", ps.vfxD);
    ps.vfxE          = pj.value("vfxE", ps.vfxE);
    ps.vfxF          = pj.value("vfxF", ps.vfxF);
    // (#2919)旧闪电档参数(粗细/抖动/分支/递归/色相 + 大小100/寿命0.48/质量1/
    // 速度0/全图发射)对电场无语义延续 → 全部按电场默认重置(与面板
    // applySparkFieldDefaults/registry RPC同源), glow光晕色保留旧档值
    if (wasLightning) {
        ps.vfxA = particles::kFieldBlinkDefaultHz;
        ps.vfxB = particles::kFieldDefaultStrengthKV;
        ps.vfxC = particles::kFieldDefaultChargeSec;
        ps.vfxD = 0.9f;
        ps.vfxE = 0.0f;
        ps.paramMass = 0.0f;                      // 质量0: 漂浮(同轻飘物)
        ps.paramSize = particles::kFieldBodySizePx;  // 本体12px(默认不显示)
        ps.paramSpeed = 2.0f;                     // 近静止出生
        ps.paramLife = 12.0f;                     // (#14899风主令)默认寿命12s
        ps.paramEmitRate = 2.0f;
        ps.particleCount = 1;                     // 一个电场=一个电极球(上限见particleCountCapOf(30))
        ps.emitPositionMode = 4;                  // 固定位置
        ps.emitPosX = 0.5f;
        ps.emitPosY = 0.5f;
        ps.emitRadius = 0.0f;                     // (#14903)默认影响范围0=按强度自动
        ps.paramAlpha = particles::kFieldBodyAlpha;  // (#14862)本体全透明球(自定义色透明度才显示)
    }
    ps.smokeBrushK   = std::clamp(pj.value("smokeBrushK", ps.smokeBrushK), -1.0f, 1.0f);
    ps.glowR         = pj.value("glowR", ps.glowR);
    ps.glowG         = pj.value("glowG", ps.glowG);
    ps.glowB         = pj.value("glowB", ps.glowB);
    // (#14861)旧闪电存档的光晕色槽(#38bdf8)语义已废 → 换电场紫罗兰基调
    if (wasLightning) {
        ps.glowR = particles::kFieldGlowR;
        ps.glowG = particles::kFieldGlowG;
        ps.glowB = particles::kFieldGlowB;
    }
    ps.fwSfxVolume   = pj.value("fwSfxVolume", ps.fwSfxVolume);
    ps.fwMaxRandomKinds = std::clamp(pj.value("fwMaxRandomKinds", ps.fwMaxRandomKinds), 1, 10);
    ps.viewAngle     = pj.value("viewAngle", ps.viewAngle);
    // v38: 自定义颜色
    ps.useCustomColor = pj.value("useCustomColor", ps.useCustomColor);
    // v37: 各向异性 (旧存档key为fresnel*, 兼容读取)
    ps.anisoMode   = pj.value("anisoMode",
                     pj.value("fresnelMode", ps.anisoMode));
    ps.anisoR      = pj.value("anisoR",
                     pj.value("fresnelR", ps.anisoR));
    ps.anisoG      = pj.value("anisoG",
                     pj.value("fresnelG", ps.anisoG));
    ps.anisoB      = pj.value("anisoB",
                     pj.value("fresnelB", ps.anisoB));
    ps.anisoStrength = pj.value("anisoStrength",
                       pj.value("fresnelStrength", ps.anisoStrength));
    // 法线贴图
    ps.normalMapEnabled = pj.value("normalMapEnabled", ps.normalMapEnabled);
    ps.normalStrength = pj.value("normalStrength", ps.normalStrength);
    // v40: 公共方向光照
    ps.lightDirRoll  = pj.value("lightDirRoll", ps.lightDirRoll);
    ps.lightDirPitch = pj.value("lightDirPitch", ps.lightDirPitch);
    ps.lightDirStr   = pj.value("lightDirStr", ps.lightDirStr);
    ps.envAmbientCoef = pj.value("envAmbientCoef", ps.envAmbientCoef);
    ps.stardustEnabled = pj.value("stardustEnabled", ps.stardustEnabled);
    // 模型自选数量列表(旧档无字段=随机模式; 负值钳0/长度截断到容量)
    if (pj.contains("variantCounts") && pj["variantCounts"].is_array()) {
      const auto &vcArr = pj["variantCounts"];
      int n = (int)vcArr.size();
      if (n > (int)particles::kMaxVariantsPerType)
        n = (int)particles::kMaxVariantsPerType;
      for (int i = 0; i < n; i++) {
        const auto &e = vcArr[(size_t)i];
        ps.variantCounts[i] =
            (e.is_number_integer() && e.get<int>() > 0) ? e.get<int>() : 0;
      }
      ps.variantCountN = n;
    }
    return ps;
}

// 提取目录路径（不包含文件名）
static std::string getDir(const std::string &path) {
  size_t pos = path.find_last_of("\\/");
  return (pos != std::string::npos) ? path.substr(0, pos) : "";
}

// 提取文件?
static std::string getFilename(const std::string &path) {
  size_t pos = path.find_last_of("\\/");
  return (pos != std::string::npos) ? path.substr(pos + 1) : path;
}

// 出厂演示图 fcc.jpg 的身份 (#2687): 两种虚拟 key 都指向同一份出厂数据 —
// embedded://fcc.jpg (无参数启动) 与 {dir}/#fcc.jpg (音乐封面, image_ops.cpp)
static bool isFactoryFccImage(const std::string &imagePath) {
  std::string fname = getFilename(imagePath);
  if (fname == "fcc.jpg")
    return true;
  return fname.size() > 1 && fname[0] == '#' && fname.substr(1) == "fcc.jpg";
}

// 构造新格式拆分路径: {dir}/.fcc_cache/{filename}.fcc.json
static std::string getFccCacheJsonPath(const std::string &imagePath) {
  std::string dir = getDir(imagePath);
  std::string fname = getFilename(imagePath);
  std::string cacheDir = dir.empty() ? ".fcc_cache" : (dir + "/.fcc_cache");
  return cacheDir + "/" + fname + ".fcc.json";
}

// (#2558) undo/redo 独立持久化文件: {dir}/.fcc_cache/{filename}.fcc.history.json
// — .fcc.json 保持轻量(出图解析快), 历史大数据单独存放按需加载
static std::string getFccCacheHistoryPath(const std::string &imagePath) {
  std::string dir = getDir(imagePath);
  std::string fname = getFilename(imagePath);
  std::string cacheDir = dir.empty() ? ".fcc_cache" : (dir + "/.fcc_cache");
  return cacheDir + "/" + fname + ".fcc.history.json";
}

// (#2558) history 是否存在(用户编辑过的证据之一; 出厂包不含 history → 无需 vfs 回退)
// (#3036) .fcc工程: 容器".fcc.history.json"条目(#15375 不兼容老数据, 不查遗留文件)
static bool historyFileExists(const std::string &imagePath) {
  if (fcp::isFccPath(imagePath))
    return !fcp::loadFcpHistory(imagePath).empty();
  std::error_code ec;
  return fs::exists(fs::u8path(getFccCacheHistoryPath(imagePath)), ec);
}

// 构造 fcc.json 所在目录下的 .fcc_cache 路径（用于目录遍历）
static std::string getFccCacheDir(const std::string &imagePath) {
  std::string dir = getDir(imagePath);
  return dir.empty() ? ".fcc_cache" : (dir + "/.fcc_cache");
}

// Windows UTF-8 路径辅助: 打开 ifstream
static std::ifstream openUtf8Ifstream(const std::string &path) {
#ifdef _WIN32
  int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
  if (wlen <= 1)
    return std::ifstream();
  std::wstring wpath(wlen - 1, 0);
  MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
  return std::ifstream(wpath);
#else
  return std::ifstream(path);
#endif
}

// Windows UTF-8 路径辅助: 打开 ofstream (先清除隐藏属性)
static std::ofstream openUtf8Ofstream(const std::string &path) {
#ifdef _WIN32
  int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
  if (wlen <= 1)
    return std::ofstream();
  std::wstring wpath(wlen - 1, 0);
  MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
  SetFileAttributesW(wpath.c_str(), FILE_ATTRIBUTE_NORMAL);
  return std::ofstream(wpath);
#else
  return std::ofstream(path);
#endif
}

// fs::path → UTF-8 string：由 str_convert.h 提供（事务1631 Q2 收敛）
#include "str_convert.h"
using namespace fcc;


// ---- (#2345) sidecar .fcc.json 进程内解析缓存 ----
// 同一图片的sidecar在启动路径上被解析3~4次(hasEdits/ts/loadFromJson/undo)，且
// loadFromJson每次切图把.fcc_cache内所有JSON全量重解析。缓存key=规范化路径
// (Windows小写)，失效=fpk::vfsStat(mtime,size)变化或写入方显式失效，命中=µs级。
// shared_ptr<const json>交出 → LRU驱逐不影响持有者。
static json loadJsonBytes(const std::vector<uint8_t> &bytes, bool migrate);

namespace {
struct SidecarEnt {
  int64_t mtime = -1, size = -1;   // vfsStat校验键(不一致即失效重解析)
  uint64_t bytes = 0;              // 源字节数(预算计量)
  uint64_t tick = 0;               // LRU时钟
  std::shared_ptr<const json> obj; // 解析+迁移后的结果
};
std::mutex g_sidecarMtx;
std::unordered_map<std::string, SidecarEnt> g_sidecarCache;
uint64_t g_sidecarTick = 0, g_sidecarBytes = 0;
constexpr uint64_t kSidecarBudget = 24ull << 20;   // 源JSON字节预算(超按LRU驱逐)

// ---- (#2345) 全目录扫描异步化(原需求即异步) ----
// 文件IO+解析在worker线程(解析缓存锁保护), 结果投递主线程应用 → maps仍主线程
// 独占=零竞态。当前显示图自身数据保持同步(粒子worker part1依赖s_sidecarReady)。
struct SidecarJob { std::string path, dir, imagePath, fname; };
std::unordered_set<std::string> s_asnApplied;   // 已应用(仅主线程touch, 幂等记账)
std::unordered_set<std::string> s_asnQueued;    // 已投递(仅主线程touch, 防重复投递)
std::mutex s_asnMtx;
std::condition_variable s_asnCv;
std::deque<SidecarJob> s_asnJobs, s_asnDone;
std::thread s_asnThread;
bool s_asnRun = false;

std::string sidecarKey(const std::string &path) {
  std::string k = path;
  for (auto &c : k) {
    if (c == '\\') c = '/';
#ifdef _WIN32
    else if (c >= 'A' && c <= 'Z') c = (char)(c + 32);   // Windows路径大小写不敏感
#endif
  }
  return k;
}

void sidecarEvictLocked() {
  if (g_sidecarBytes <= kSidecarBudget || g_sidecarCache.size() < 2) return;
  auto victim = g_sidecarCache.end();
  uint64_t best = ~0ull;
  for (auto it = g_sidecarCache.begin(); it != g_sidecarCache.end(); ++it)
    if (it->second.tick < best) { best = it->second.tick; victim = it; }
  if (victim != g_sidecarCache.end()) {
    g_sidecarBytes -= victim->second.bytes;
    g_sidecarCache.erase(victim);
  }
}

// 读+解析单个sidecar(磁盘或vfs包内), 命中免解析. 失败返回nullptr(语义同旧"空对象")
// packOnly=true: 只认包内(fpk)条目 — 安装/分享程序不得被开发树磁盘层劫持
std::shared_ptr<const json> sidecarJsonAt(const std::string &path,
                                          bool packOnly = false) {
  if (path.empty()) return nullptr;
  std::lock_guard<std::mutex> lk(g_sidecarMtx);
  std::string key = sidecarKey(path);
  int64_t mt = 0, sz = 0;
  bool st = packOnly ? fpk::stat(path, mt, sz)          // 仅包内
                     : fpk::vfsStat(path, mt, sz);      // stat失败=不缓存(仅解析)
  auto it = g_sidecarCache.find(key);
  if (it != g_sidecarCache.end()) {
    if (st && it->second.mtime == mt && it->second.size == sz) {
      it->second.tick = ++g_sidecarTick;
      return it->second.obj;
    }
    g_sidecarBytes -= it->second.bytes;
    g_sidecarCache.erase(it);
  }
  std::vector<uint8_t> bytes;
  const bool got = packOnly ? fpk::read(path, bytes) : fpk::vfsRead(path, bytes);
  if (!got || bytes.empty()) return nullptr;
  SidecarEnt e;
  e.obj = std::make_shared<const json>(loadJsonBytes(bytes, true));
  if (st) {   // 可校验才驻留缓存
    e.mtime = mt; e.size = sz; e.bytes = bytes.size(); e.tick = ++g_sidecarTick;
    g_sidecarBytes += e.bytes;
    auto res = e.obj;
    g_sidecarCache.emplace(std::move(key), std::move(e));
    sidecarEvictLocked();
    return res;
  }
  return e.obj;
}

void sidecarInvalidate(const std::string &path) {
  std::lock_guard<std::mutex> lk(g_sidecarMtx);
  auto it = g_sidecarCache.find(sidecarKey(path));
  if (it == g_sidecarCache.end()) return;
  g_sidecarBytes -= it->second.bytes;
  g_sidecarCache.erase(it);
  // (#2345) 数据已变 → 记账清除, 下次load须重新应用(不能沿用旧maps)
  s_asnApplied.erase(sidecarKey(path));
  s_asnQueued.erase(sidecarKey(path));
}

// (#3036) .fcc容器元数据(".fcc.json"条目)解析缓存: key=规范化.fcc路径(与sidecar
// 条目键空间不相交 — sidecar键总以".fcc.json"结尾), 失效=.fcc文件mtime/size变化
// (vfsStat)或写入方显式失效(overlayInvalidateSidecarCache/.fcc路径)。
// 返回nullptr=容器无元数据条目/解析失败(语义同旧"无sidecar")
static std::shared_ptr<const json> fccContainerMetaAt(const std::string &fccPath) {
  if (fccPath.empty()) return nullptr;
  std::lock_guard<std::mutex> lk(g_sidecarMtx);
  std::string key = sidecarKey(fccPath);
  int64_t mt = 0, sz = 0;
  bool st = fpk::vfsStat(fccPath, mt, sz);
  auto it = g_sidecarCache.find(key);
  if (it != g_sidecarCache.end()) {
    if (st && it->second.mtime == mt && it->second.size == sz) {
      it->second.tick = ++g_sidecarTick;
      return it->second.obj;
    }
    g_sidecarBytes -= it->second.bytes;
    g_sidecarCache.erase(it);
  }
  std::string text = fcp::loadFcpMetadata(fccPath);
  if (text.empty()) return nullptr;
  SidecarEnt e;
  std::vector<uint8_t> bytes(text.begin(), text.end());
  e.obj = std::make_shared<const json>(loadJsonBytes(bytes, true));
  if (st) {   // 可校验才驻留缓存(同sidecarJsonAt口径)
    e.mtime = mt; e.size = sz; e.bytes = bytes.size(); e.tick = ++g_sidecarTick;
    g_sidecarBytes += e.bytes;
    auto res = e.obj;
    g_sidecarCache.emplace(std::move(key), std::move(e));
    sidecarEvictLocked();
    return res;
  }
  return e.obj;
}

// (#3036) .fcc容器的元数据缓存失效(写入方落盘后调用, 不依赖mtime精度)
static void fccMetaCacheInvalidate(const std::string &fccPath) {
  if (fccPath.empty()) return;
  std::lock_guard<std::mutex> lk(g_sidecarMtx);
  auto it = g_sidecarCache.find(sidecarKey(fccPath));
  if (it == g_sidecarCache.end()) return;
  g_sidecarBytes -= it->second.bytes;
  g_sidecarCache.erase(it);
}

// 写入方落盘后同步缓存(省一次读盘解析)
void sidecarPut(const std::string &path, const json &obj) {
  int64_t mt = 0, sz = 0;
  if (path.empty() || !fpk::vfsStat(path, mt, sz)) return;
  std::lock_guard<std::mutex> lk(g_sidecarMtx);
  std::string key = sidecarKey(path);
  auto it = g_sidecarCache.find(key);
  if (it == g_sidecarCache.end()) {
    SidecarEnt e;
    e.mtime = mt; e.size = sz; e.bytes = sz; e.tick = ++g_sidecarTick;
    e.obj = std::make_shared<const json>(obj);
    g_sidecarBytes += e.bytes;
    it = g_sidecarCache.emplace(std::move(key), std::move(e)).first;
  } else {
    it->second.mtime = mt; it->second.size = sz; it->second.tick = ++g_sidecarTick;
    it->second.obj = std::make_shared<const json>(obj);
  }
  sidecarEvictLocked();
  // (#2345) 数据已变 → 记账清除, 下次load须重新应用(不能沿用旧maps)
  s_asnApplied.erase(key);
  s_asnQueued.erase(key);
}

// (#2345) 只查缓存不读盘(命中=µs; miss返回nullptr → 调用方投递后台解析)
std::shared_ptr<const json> sidecarCachedPeek(const std::string &path) {
  std::lock_guard<std::mutex> lk(g_sidecarMtx);
  auto it = g_sidecarCache.find(sidecarKey(path));
  return it == g_sidecarCache.end() ? nullptr : it->second.obj;
}

// 统一 sidecar 解析入口 (#2496): 推导路径(图片同目录 .fcc_cache)与出厂图虚拟路径
// res/.fcc_cache/fcc.jpg.fcc.json 都可能有数据, 按 ts 取新者 — 安装/分享程序把出厂图
// 本地化到 %TEMP%(#11317)后, 运行期自写的临时编辑层不得遮蔽更新后的出厂参数(与 #2067
// "升级即刷新出厂参数" 同原则); 且安装/分享程序的出厂数据源只认包内(fpk), 不得被开发树
// 磁盘层劫持。
// (#3036) .fcc工程: 元数据从容器".fcc.json"条目读取(缓存); #15375 不兼容老数据
// (遗留sidecar不读)。加载即"从元数据(容器)加载"。
std::shared_ptr<const json> sidecarJsonForImage(const std::string &imagePath) {
  if (fcp::isFccPath(imagePath))
    return fccContainerMetaAt(imagePath);
  auto derived = sidecarJsonAt(getFccCacheJsonPath(imagePath));
  if (!isFactoryFccImage(imagePath))
    return derived;
#if defined(_WIN32) && defined(FCC_USE_DX11)
  const bool packOnly = selfinst::isInstallerMode();   // 安装/分享程序: 只认包内
#else
  const bool packOnly = false;
#endif
  auto factory = sidecarJsonAt("res/.fcc_cache/fcc.jpg.fcc.json", packOnly);
  auto tsOf = [](const std::shared_ptr<const json> &j) -> int64_t {
    if (!j || !j->is_object()) return -1;
    auto it = j->find("ts");
    return (it != j->end() && it->is_number()) ? it->get<int64_t>() : -1;
  };
  const std::shared_ptr<const json> *win = &derived;
  if (!derived || derived->empty())
    win = &factory;
  else if (factory && !factory->empty() && tsOf(factory) > tsOf(derived))
    win = &factory;   // 新数据优先
  if (packOnly)
    LOGD("[sidecar#2496] 出厂图sidecar 源=包内 结果=%s\n",
             (*win && !(*win)->empty()) ? "命中" : "未命中");
  return *win;
}

// (#2345) 后台解析线程: 文件IO+parse(纯CPU/IO, 缓存锁保护), 结果入队由主线程应用
void asnWorkerLoop() {
  std::unique_lock<std::mutex> lk(s_asnMtx);
  for (;;) {
    s_asnCv.wait(lk, [] { return !s_asnJobs.empty() || !s_asnRun; });
    if (!s_asnRun && s_asnJobs.empty()) return;
    if (s_asnJobs.empty()) continue;
    SidecarJob job = std::move(s_asnJobs.front());
    s_asnJobs.pop_front();
    lk.unlock();
    sidecarJsonAt(job.path);   // 读盘+解析+入缓存(独立锁)
    lk.lock();
    s_asnDone.push_back(std::move(job));
  }
}

void asnStartIfNeeded() {   // 仅主线程调用
  if (s_asnThread.joinable()) return;
  s_asnRun = true;
  s_asnThread = std::thread(asnWorkerLoop);
}

// 进程退出收尾: 声明在块尾=最先析构(先join线程, 再销毁锁/容器)
struct SidecarAsnShutdown {
  ~SidecarAsnShutdown() {
    {
      std::lock_guard<std::mutex> lk(s_asnMtx);
      s_asnRun = false;
    }
    s_asnCv.notify_all();
    if (s_asnThread.joinable()) s_asnThread.join();
  }
};
SidecarAsnShutdown s_asnShutdown;
}   // namespace

// (#2345) 主线程每帧泵: 应用后台解析完成的sidecar条目(maps仍仅主线程写=零竞态)
void OverlayState::pumpSidecarAsync() {
  std::deque<SidecarJob> todo;
  {
    std::lock_guard<std::mutex> lk(s_asnMtx);
    todo.swap(s_asnDone);
  }
  if (todo.empty()) return;
  for (auto &j : todo) {
    auto jp = sidecarCachedPeek(j.path);
    if (jp && jp->is_object() && !jp->empty())
      parseImageJsonEntry(j.dir, j.imagePath, j.fname, *jp);
    s_asnApplied.insert(sidecarKey(j.path));
  }
  LOGD("[启动细分] sidecar异步应用%d条\n", (int)todo.size());
}

// curve.h 声明: photo_editor等跨TU写入方落盘后调用
void overlayInvalidateSidecarCache(const std::string &path) { sidecarInvalidate(path); }

// 设置文件隐藏属?(Windows)
static void setFileHidden(const std::string &path) {
#ifdef _WIN32
  SetFileAttributesW(fs::path(fs::u8path(path)).wstring().c_str(),
                     FILE_ATTRIBUTE_HIDDEN);
#else
  std::error_code ec;
  fs::permissions(fs::u8path(path), fs::perms::hidden, fs::perm_options::add, ec);
#endif
}

// 获取当前 Unix 时间戳(秒)
static json loadImageJsonObj(const std::string &imagePath);

static int64_t getCurrentTimestamp() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// 从拆分文件读取指定图片的时间戳
// 无时间戳视为老数?(ts=0)
static int64_t getImageTimestampFromFccJson(const std::string &imagePath) {
  // (#2345) 走解析缓存(同一sidecar在一次启动内被解析3~4次); (#2496) 统一入口含出厂图回退
  auto jp = sidecarJsonForImage(imagePath);
  if (!jp || !jp->is_object() || !jp->contains("ts") || !(*jp)["ts"].is_number())
    return 0;
  return (*jp)["ts"].get<int64_t>();
}

// 拆分文件是否含该图的编辑线框/物理参数
// save() 只写 json、不改图片文件 → 若 json 已有 curves/physics, 必须优先于
// 可能过期的文件内嵌元数据 (否则水面 objectKind 等改动加载后丢失)。
// (#2558) history 文件存在也算有编辑(undo到空的状态: .fcc.json仅剩ts,
// 但磁盘历史仍在) — 否则会被旧内嵌元数据覆盖。
static bool fccJsonHasOverlayEdits(const std::string &imagePath) {
  auto jp = sidecarJsonForImage(imagePath);   // (#2496) 统一入口(含出厂图回退)
  const bool hasHist = historyFileExists(imagePath);
  if ((!jp || !jp->is_object()) && !hasHist)
    return false;
  if (hasHist)
    return true;
  return jp->contains("curves") || jp->contains("physics") ||
         jp->contains("undo") || jp->contains("redo") ||   // 旧档(迁移前)
         jp->contains("settings") || // 设置(阴影/背景音乐)也是用户编辑
         jp->contains("particles") || jp->contains("particle");
}

// 序列化曲线数?
static json curvesToJsonObj(const std::vector<BezierCurve> &curves) {
  json arr = json::array();
  for (const auto &c : curves) {
    json anchors = json::array();
    for (const auto &a : c.anchors)
      anchors.push_back({round6(a.x), round6(a.y)});
    json cobj = {{"anchors", anchors}};
    // 矩形线框标志
    if (c.isRect)
      cobj["isRect"] = true;
    // 反相线框标志(非默认才写, 保持旧档简洁)
    if (c.inverted)
      cobj["inverted"] = true;
    // (#2853) 非闭合曲线标志(非默认才写, 保持旧档简洁) — 截断线框产物:
    // open曲线2锚点即成立, 缺失该标志重载后会闭合(2锚点段会被丢弃)
    if (c.open)
      cobj["open"] = true;
    // 线框属性 (默认静物不写也可, 非默认才写以保持旧档简洁 — 统一写出便于编辑)
    cobj["objectKind"] = (int)c.objectKind;
    // 线框独立物理参数
    if (c.physics.active) {
      json ph;
      ph["active"] = true;
      ph["massMult"] = round6(c.physics.massMult);
      ph["damping"] = round6(c.physics.damping);
      ph["stiffness"] = round6(c.physics.stiffness);
      ph["springK"] = round6(c.physics.springK);
      cobj["physics"] = ph;
    }
    arr.push_back(cobj);
  }
  return arr;
}

// 反序列化曲线数组
static std::vector<BezierCurve> curvesFromJsonObj(const json &j) {
  std::vector<BezierCurve> curves;
  if (!j.is_array())
    return curves;
  for (const auto &cj : j) {
    BezierCurve curve;
    if (cj.contains("anchors") && cj["anchors"].is_array()) {
      for (const auto &pt : cj["anchors"]) {
        if (pt.is_array() && pt.size() >= 2)
          curve.anchors.push_back(
              ImVec2(pt[0].get<float>(), pt[1].get<float>()));
      }
    }
    // 矩形线框标志
    curve.isRect = cj.value("isRect", false);
    // 旧档4角isRect → 每直角4控制点的贝塞尔结构(精确直角, 禁折线)
    if (curve.isRect && curve.anchors.size() == 4)
      curve.anchors = rectCornerBezierAnchors(curve.anchors);
    // 反相线框标志
    curve.inverted = cj.value("inverted", false);
    // (#2853) 非闭合曲线标志
    curve.open = cj.value("open", false);
    // 线框属性
    {
      int k = cj.value("objectKind", (int)kDefaultObjectKind);
      curve.objectKind = objectKindFromInt(k);
    }
    // 线框独立物理参数
    if (cj.contains("physics") && cj["physics"].is_object()) {
      const auto &ph = cj["physics"];
      curve.physics.active = ph.value("active", false);
      if (curve.physics.active) {
        curve.physics.massMult = ph.value("massMult", 1.0f);
        curve.physics.damping = ph.value("damping", 160.0f);
        curve.physics.stiffness = ph.value("stiffness", 0.66f);
        curve.physics.springK = ph.value("springK", 16.0f);
      }
    }
    if (!curve.anchors.empty())
      curves.push_back(std::move(curve));
  }
  return curves;
}

// ============================================================================
// 系统剪贴板互通 (跨fcc进程线框复制/粘贴)
// ============================================================================

// 与单图线框上限一致(overlay add防御上限)
static constexpr size_t kClipMaxCurves = 4096;

bool curvesWriteSystemClipboard(const std::vector<BezierCurve> &curves) {
  if (curves.empty())
    return false;
  // 载荷: 包装对象(格式标识+版本+curves数组, 兼容直接粘贴裸数组)
  json j = {{"fcc", "wireframes"},
            {"ver", 1},
            {"curves", curvesToJsonObj(curves)}};
  std::string s = j.dump();
  return cliputil::writeCustomFormat(cliputil::kFmtWireframes, s.data(),
                                     s.size());
}

bool curvesInSystemClipboard() {
  return cliputil::hasCustomFormat(cliputil::kFmtWireframes);
}

bool curvesImportFromSystemClipboard(std::vector<BezierCurve> &out) {
  // 本进程写入后无外部更新 → 内部剪贴板已是最新, 无需导入
  if (!cliputil::changedSinceOurWrite())
    return false;
  if (!cliputil::hasCustomFormat(cliputil::kFmtWireframes))
    return false;
  std::vector<uint8_t> data;
  if (!cliputil::readCustomFormat(cliputil::kFmtWireframes, data))
    return false;
  std::string text(data.begin(), data.end());
  json j = json::parse(text, nullptr, false);
  if (j.is_discarded())
    return false;
  const json *arr = &j;
  if (j.is_object()) {
    if (!j.contains("curves") || !j["curves"].is_array())
      return false;
    arr = &j["curves"];
  } else if (!j.is_array()) {
    return false;
  }
  if (arr->size() > kClipMaxCurves)
    return false;
  std::vector<BezierCurve> curves = curvesFromJsonObj(*arr);
  // 剪贴板数据健壮性: 丢弃空曲线/锚点不足(open=2, 闭合=3)/非有限坐标
  std::vector<BezierCurve> valid;
  valid.reserve(curves.size());
  for (auto &c : curves) {
    if (c.anchors.size() < (c.open ? size_t(2) : size_t(3)))
      continue;
    bool fin = true;
    for (const auto &a : c.anchors)
      if (!std::isfinite(a.x) || !std::isfinite(a.y)) {
        fin = false;
        break;
      }
    if (!fin)
      continue;
    valid.push_back(std::move(c));
  }
  if (valid.empty())
    return false;
  out = std::move(valid);
  return true;
}

// 粒子设置单条序列化 (particlesListToJson列表项与"ripple"独立节共用)
// (#2480风主令) 不写 preset 字段 — 图片sidecar自描述(type+全参数),
// 禁止指向预设列表(列表索引随增删漂移, 跨机器/分享无意义); 读取端
// 兼容旧档(有则读入UI态, resave自然丢弃)。
static json particleSettingsToJson(const particles::ParticleSettings &ps) {
    json p;
    p["count"] = ps.particleCount;
    p["scope"] = ps.scope;
    p["selectedType"] = ps.selectedType;
    // 动态类型追加名字持久化 — 数字id与会话注册序耦合,
    // 名字跨会话稳定(读取端按名解析, 见parseParticleSettingsFromJson);
    // 扩展缺席时从备忘透传(resave不丢名, 重装后自动恢复)
    if (ps.selectedType >= (int)particles::ParticleType::Count) {
      auto tm = particles::ParticleRegistry::instance().getTypeMeta(   // 快照
          ps.selectedType);
      if (tm)
        p["selectedTypeName"] = tm->name;
      else if (!ps.selectedTypeName.empty())
        p["selectedTypeName"] = ps.selectedTypeName;
    }
    p["paramTexIdx"] = ps.paramTexIdx;
    p["paramMeshIdx"] = ps.paramMeshIdx;
    p["paramGravity"] = 9.8f;
    p["paramWindFactor"] = round6(ps.paramWindFactor);
    p["paramSize"] = round6(ps.paramSize);
    p["paramLife"] = round6(ps.paramLife);
    p["paramEmitRate"] = round6(ps.paramEmitRate);
    p["paramSpeed"] = round6(ps.paramSpeed);
    p["paramHue"] = round6(ps.paramHue);
    p["paramLightness"] = round6(ps.paramLightness);
    p["paramSaturation"] = round6(ps.paramSaturation);
    p["paramAlpha"] = ps.paramAlpha;
    p["paramBounce"] = round6(ps.paramBounce);
    p["paramMass"] = round6(ps.paramMass);
    p["pixelCollision"] = ps.pixelCollision;
    p["breezeScale"] = round6(ps.breezeScale);
    p["airwaveScale"] = round6(ps.airwaveScale);
    p["emitPositionMode"] = ps.emitPositionMode;
    p["emitPosX"] = round6(ps.emitPosX);
    p["emitPosY"] = round6(ps.emitPosY);
    p["emitRadius"] = round6(ps.emitRadius);
    p["placeYaw"] = round6(ps.placeYaw);
    p["placePitch"] = round6(ps.placePitch);
    p["vfxA"] = round6(ps.vfxA); p["vfxB"] = round6(ps.vfxB); p["vfxC"] = round6(ps.vfxC); p["vfxD"] = round6(ps.vfxD); p["vfxE"] = round6(ps.vfxE); p["vfxF"] = round6(ps.vfxF);
    p["smokeBrushK"] = round6(ps.smokeBrushK);   // #12635-2 烟雾交互画笔
    p["glowR"] = round6(ps.glowR); p["glowG"] = round6(ps.glowG); p["glowB"] = round6(ps.glowB);
    p["fwSfxVolume"] = round6(ps.fwSfxVolume);
    p["fwMaxRandomKinds"] = ps.fwMaxRandomKinds;
    p["viewAngle"] = round6(ps.viewAngle);
    p["useCustomColor"] = ps.useCustomColor;
    p["anisoMode"] = ps.anisoMode;
    p["anisoR"] = round6(ps.anisoR); p["anisoG"] = round6(ps.anisoG); p["anisoB"] = round6(ps.anisoB);
    p["anisoStrength"] = round6(ps.anisoStrength);
    p["normalMapEnabled"] = ps.normalMapEnabled;
    p["normalStrength"] = round6(ps.normalStrength);
    p["lightDirRoll"] = round6(ps.lightDirRoll); p["lightDirPitch"] = round6(ps.lightDirPitch); p["lightDirStr"] = round6(ps.lightDirStr);
    p["envAmbientCoef"] = round6(ps.envAmbientCoef);
    p["stardustEnabled"] = ps.stardustEnabled;
    // 模型自选数量列表(仅非空时写; 全0=随机模式不写字段省空间)
    if (ps.variantCountN > 0) {
      json vcArr = json::array();
      for (int i = 0; i < ps.variantCountN &&
                      i < (int)particles::kMaxVariantsPerType; i++)
        vcArr.push_back(ps.variantCounts[i]);
      p["variantCounts"] = std::move(vcArr);
    }
    return p;
}

// 粒子设置列表序列化 (持久化数据基准 — 撤销快照与imageParticles同源)
static json
particlesListToJson(const std::vector<particles::ParticleSettings> &list) {
  json pArr = json::array();
  for (const auto &ps : list)
    pArr.push_back(particleSettingsToJson(ps));
  return pArr;
}

// 粒子设置列表反序列化 ("particles"数组; 空数组/非数组返回空)
// #10321风主二令: 水波槽(14/15)剥离 — 旧undo快照恢复不再把水波塞回
// 粒子列表(水波参数已迁独立"ripple"节, 不随undo栈回滚)
static std::vector<particles::ParticleSettings>
particlesListFromJson(const json &arr) {
  std::vector<particles::ParticleSettings> vec;
  if (!arr.is_array())
    return vec;
  for (const auto &pj : arr) {
    if (!pj.is_object())
      continue;
    particles::ParticleSettings s = parseParticleSettingsFromJson(pj);
    if (s.selectedType == (int)particles::ParticleType::Splash ||
        s.selectedType == (int)particles::ParticleType::Ripple)
      continue;
    vec.push_back(std::move(s));
  }
  return vec;
}

// 撤销快照序列化 — 对象格式{curves,particles}; 无粒子时保持纯曲线数组
// (兼容旧档fcc.json)
static json snapshotToJsonObj(const OverlayState::OverlaySnapshot &snap) {
  if (!snap.hasParticles)
    return curvesToJsonObj(snap.curves);
  json obj = json::object();
  obj["curves"] = curvesToJsonObj(snap.curves);
  obj["particles"] = particlesListToJson(snap.particles);
  return obj;
}

// 撤销快照反序列化 — 支持纯曲线数组与对象{curves,particles}两种格式
static OverlayState::OverlaySnapshot snapshotFromJson(const json &snap) {
  OverlayState::OverlaySnapshot s;
  if (snap.is_array()) {
    s.curves = curvesFromJsonObj(snap); // 纯曲线数组: 仅曲线
  } else if (snap.is_object()) {
    if (snap.contains("curves"))
      s.curves = curvesFromJsonObj(snap["curves"]);
    if (snap.contains("particles") && snap["particles"].is_array()) {
      s.particles = particlesListFromJson(snap["particles"]);
      s.hasParticles = true;
    }
  }
  return s;
}

// 序列化历史快照 — 只持久化最近 MAX_PERSIST_UNDO 条(尾部=最新, 与栈
// 截断语义一致), 保证 .fcc.json 内 undo/redo 条数不超过上限
static json historyToJsonObj(const std::vector<OverlayState::OverlaySnapshot> &hist) {
  json arr = json::array();
  size_t start = hist.size() > OverlayState::MAX_PERSIST_UNDO
                     ? hist.size() - OverlayState::MAX_PERSIST_UNDO
                     : 0;
  if (start > 0)
    LOGD("[Overlay] historyToJsonObj: 截断历史 %zu→%zu 条\n",
             hist.size(), hist.size() - start);
  for (size_t i = start; i < hist.size(); ++i)
    arr.push_back(snapshotToJsonObj(hist[i]));
  return arr;
}

// 辅助: 为单张图片构建 JSON 对象 (供 saveToJson 和 saveToMetadata 共用)
// 返回?json 包含 ts/rotation/curves/physics/airwave/music_cover_label/particles
// (#2558) undo/redo 不再写入本文件 — 单独持久化到 .fcc.history.json
// (saveHistoryJson), 防止大体积历史拖慢出图期的 .fcc.json 解析
static json loadImageJsonObj(const std::string &imagePath);  // 定义在下方(解析缓存)

static json buildImageJsonObj(const OverlayState *overlay,
                              const std::string &imagePath, int64_t ts) {
  const auto &imageCurves = overlay->imageCurves;
  const auto &imagePhysics = overlay->imagePhysics;
  const auto &musicCoverLabels = overlay->musicCoverLabels;
  const auto &imageParticles = overlay->imageParticles;
  const auto &imageRipple = overlay->imageRipple;
  const auto *rotations = overlay->rotations;

  // (#13683) 以磁盘现有 sidecar 为底，只覆盖/删除本模块拥有的节 — overlay 不管理的
  // 字段(如 editor::saveAdjustDataForPath 写的 "adjust"=调光调色/滤镜/美颜)必须保住,
  // 否则粒子/物理/天气持久化会把调色参数抹掉(缩略图与画面双双丢特效)。
  json imgObj = loadImageJsonObj(imagePath);
  if (!imgObj.is_object()) imgObj = json::object();

  imgObj["ts"] = ts;
  // meta_version 恒写当前版本（.fcc.json sidecar / 内嵌元数据同构；
  // 读取端 loadImageJsonObj/loadFromJson 经 compat::migrateImageMeta 升级）
  imgObj["meta_version"] = compat::kImageMetaVersion;

  // rotation（本模块拥有：内存无记录则删除磁盘残留）
  {
    bool hasRot = false;
    if (rotations) {
      auto rit = rotations->find(imagePath);
      if (rit != rotations->end()) {
        imgObj["rotation"] = rit->second;
        hasRot = true;
      }
    }
    if (!hasRot) imgObj.erase("rotation");
  }

  // 左右翻转 (仅true时写, 保持JSON干净; 路径规范化同vr_stereo_mode)
  if (overlay->flipHFor(imagePath))
    imgObj["flipH"] = true;
  else
    imgObj.erase("flipH");

  // VR立体模式 (仅非0时写, 保持JSON干净)。
  // 规范化路径后查询 — imageVrModes 的 key 恒为正斜杠(统一在 setVrStereoModeFor
  // 写入侧规范化), 而 imagePath 参数可能是调用方传入的原始反斜杠格式。
  {
    std::string vrKey = imagePath;
    for (auto &c : vrKey)
      if (c == '\\')
        c = '/';
    auto vit = overlay->imageVrModes.find(vrKey);
    if (vit != overlay->imageVrModes.end() && vit->second != 0)
      imgObj["vr_stereo_mode"] = vit->second;
    else
      imgObj.erase("vr_stereo_mode");
  }

  // curves（本模块拥有：无曲线则删除残留）
  // (#2897风主令) 编辑器激活(override非空)时本模块内存imageCurves不代表权威
  // 状态(编辑器线框在图层/s_editorCurves, 看图曲线冻结在进入前状态): curves节
  // 保留磁盘现值, 既不写入也不删除 — 所有编辑器期间触发的save()(画线框/粘贴/
  // 拖拽收尾等)都无法把编辑器曲线错写进sidecar, 也防"无曲线则删除"误删看图线框。
  if (!overlay->activeCurveOverride) {
    auto cit = imageCurves.find(imagePath);
    if (cit != imageCurves.end() && !cit->second.empty())
      imgObj["curves"] = curvesToJsonObj(cit->second);
    else
      imgObj.erase("curves");
  }

  // (#2558) undo/redo 已拆分至 .fcc.history.json (saveHistoryJson),
  // 不再随 .fcc.json 持久化/解析 — 大体积历史拖慢出图
  imgObj.erase("undo");
  imgObj.erase("redo");

  // physics (本图片物理参数)
  auto pit = imagePhysics.find(imagePath);
  if (pit != imagePhysics.end() && pit->second.active) {
    const auto &ph = pit->second;
    json p;
    p["active"] = true;
    p["sbScale"] = round6(ph.sbScale);
    p["sbMass"] = round6(ph.sbMass);
    p["sbDamping"] = round6(ph.sbDamping);
    p["sbStiffness"] = round6(ph.sbStiffness);
    p["sbSpringK"] = round6(ph.sbSpringK);
    p["sbDomeHeight"] = round6(ph.sbDomeHeight);
    p["sbInitialImpulse"] = round6(ph.sbInitialImpulse);
    p["sbPokeStrength"] = round6(ph.sbPokeStrength);
    p["sbDragInfluence"] = round6(ph.sbDragInfluence);
    p["sbNestingMassMult"] = round6(ph.sbNestingMassMult);
    p["sbMaxStretch"] = round6(ph.sbMaxStretch);
    p["sbIterations"] = ph.sbIterations;
    p["sbCollisionIterations"] = ph.sbCollisionIterations;
    p["sbClothMeshDivisions"] = ph.sbClothMeshDivisions;
    p["sbClothMass"] = round6(ph.sbClothMass);
    p["sbClothDamping"] = round6(ph.sbClothDamping);
    p["sbClothSpringK"] = round6(ph.sbClothSpringK);
    p["sbClothStiffness"] = round6(ph.sbClothStiffness);
    p["sbClothDragInfluence"] = round6(ph.sbClothDragInfluence);
    p["sbClothInitialImpulse"] = round6(ph.sbClothInitialImpulse);
    p["sbClothMaxStretch"] = round6(ph.sbClothMaxStretch);
    p["windIntervalMin"] = round6(ph.windIntervalMin);
    p["windIntervalMax"] = round6(ph.windIntervalMax);
    p["windForceMin"] = round6(ph.windForceMin);
    p["windForceMax"] = round6(ph.windForceMax);
    p["windDuration"] = round6(ph.windDuration);
    p["windDirection"] = round6(ph.windDirection);
    p["windWavelength"] = round6(ph.windWavelength);
    p["windFrequency"] = round6(ph.windFrequency);
    p["windConstant"] = round6(ph.windConstant);
    p["windStrength"] = round6(ph.windStrength);
    p["windTurbulence"] = round6(ph.windTurbulence);
    p["airwaveActive"] = ph.airwaveActive;
    p["airwaveVolume"] = round6(ph.airwaveVolume);
    p["airwaveDuration"] = round6(ph.airwaveDuration);
    p["airwaveWavelength"] = round6(ph.airwaveWavelength);
    p["airwaveFrequency"] = round6(ph.airwaveFrequency);
    p["airwaveBeatMult"] = round6(ph.airwaveBeatMult);
    p["airwaveBassMult"] = round6(ph.airwaveBassMult);
    p["airwaveIdleMult"] = round6(ph.airwaveIdleMult);
    p["airwaveDirection"] = round6(ph.airwaveDirection);
    p["airwaveAeroDirection"] = round6(ph.airwaveAeroDirection);
    p["airwaveSoundField"] = ph.airwaveSoundField;
    imgObj["physics"] = p;
  } else {
    imgObj.erase("physics");   // 本模块拥有：物理已关闭 → 删除残留节
  }

  // 声浪参数 (独立于physics, 即使physics.active=false也可有声浪设置)
  if (pit != imagePhysics.end() && pit->second.airwaveActive) {
    const auto &ph = pit->second;
    json aw;
    aw["airwaveVolume"] = round6(ph.airwaveVolume);
    aw["airwaveDuration"] = round6(ph.airwaveDuration);
    aw["airwaveWavelength"] = round6(ph.airwaveWavelength);
    aw["airwaveFrequency"] = round6(ph.airwaveFrequency);
    aw["airwaveBeatMult"] = round6(ph.airwaveBeatMult);
    aw["airwaveBassMult"] = round6(ph.airwaveBassMult);
    aw["airwaveIdleMult"] = round6(ph.airwaveIdleMult);
    aw["airwaveDirection"] = round6(ph.airwaveDirection);
    aw["airwaveAeroDirection"] = round6(ph.airwaveAeroDirection);
    aw["airwaveSoundField"] = ph.airwaveSoundField;
    imgObj["airwave"] = aw;
  } else {
    imgObj.erase("airwave");   // 本模块拥有：声浪未启用 → 删除残留节
  }

  // 设置 (阴影/背景音乐, 独立于physics, 即使physics.active=false也可有)
  // 含隐藏/顶置 + 效果开关(#10838: swActive单独存在也写本节)
  if (pit != imagePhysics.end() &&
      (pit->second.settingsActive || pit->second.swActive)) {
    const auto &ph = pit->second;
    json st;
    st["active"] = true;
    st["shadow"] = ph.shadow;
    st["bgmPath"] = ph.bgmPath;
    st["bgmVolume"] = ph.bgmVolume;
    st["hidden"] = ph.hidden;
    st["topmost"] = ph.topmost;
    st["swActive"] = ph.swActive;
    st["swCloth"] = ph.swCloth;
    st["swSb"] = ph.swSb;
    st["swAirwave"] = ph.swAirwave;
    st["swSoundField"] = ph.swSoundField;
    imgObj["settings"] = st;
  } else {
    imgObj.erase("settings");   // 本模块拥有：阴影/背景乐/特效开关无记录 → 删除残留节
  }

  // music cover label
  auto mit = musicCoverLabels.find(imagePath);
  if (mit != musicCoverLabels.end() && !mit->second.empty())
    imgObj["music_cover_label"] = mit->second;
  else
    imgObj.erase("music_cover_label");   // 本模块拥有：封面标签已清除 → 删除残留节

  // particle settings 列表 (复用particlesListToJson, 与撤销快照同源)
  auto pit2 = imageParticles.find(imagePath);
  if (pit2 != imageParticles.end() && !pit2->second.empty())
    imgObj["particles"] = particlesListToJson(pit2->second);
  else
    imgObj.erase("particles");   // 本模块拥有：粒子已清空 → 删除残留节

  // 天气系统参数 (动态天空/体积云/海洋; JSON串存储 → 原样对象写出)
  {
    const auto &weatherMap = overlay->imageWeather;
    // 键路径规范化 (同 imageVrModes: 正斜杠)
    std::string wKey = imagePath;
    for (auto &c : wKey)
      if (c == '\\')
        c = '/';
    auto wit = weatherMap.find(wKey);
    if (wit != weatherMap.end() && !wit->second.empty()) {
      try {
        imgObj["weather"] = json::parse(wit->second);
      } catch (...) { LOGW("[元数据] weather节JSON解析失败(该图天气参数未写出)\n");
      }
    } else {
      imgObj.erase("weather");   // 本模块拥有：天气参数未配置 → 删除残留节
    }
  }

  // 水波(涟漪)参数 (#10321风主二令: 独立"ripple"节 — 水波脱离特效编辑
  // 粒子列表, 与天气"weather"节同模式; 粒子GL线程会读本表 → 互斥)
  {
    std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
    auto rit = imageRipple.find(imagePath);
    if (rit != imageRipple.end())
      imgObj["ripple"] = particleSettingsToJson(rit->second);
    else
      imgObj.erase("ripple");   // 本模块拥有：水波已清除 → 删除残留节
  }

  return imgObj;
}

// 辅助: 从 .fcc_cache 拆分文件读取单张图片的 JSON 对象
// 返回的 json 是图片级别的对象 (不含 images 包裹层)
static json loadJsonBytes(const std::vector<uint8_t> &bytes, bool migrate) {
  if (bytes.empty())
    return json::object();
  try {
    json j = json::parse(bytes.begin(), bytes.end());
    if (j.is_object()) {
      if (migrate)
        compat::migrateImageMeta(j);
      return j;
    }
  } catch (...) { LOGW("[元数据] sidecar字节解析失败→空对象\n");
  }
  return json::object();
}

static json loadImageJsonObj(const std::string &imagePath) {
  // (#2345) 走解析缓存(同文件一次启动内被多处重复解析); 语义不变(空=无数据)
  if (auto jp = sidecarJsonForImage(imagePath); jp && !jp->empty()) return *jp;
  return json::object();
}

void OverlayState::saveToJson(const std::string &imagePath) const {
  if (imagePath.empty())
    return;
  FileWriteGuard writeGuard;

  // (#3036) .fcc工程: 元数据/历史持久化到容器内部条目, 不落 .fcc_cache sidecar
  if (fcp::isFccPath(imagePath)) {
    saveToJsonFccContainer(imagePath);
    return;
  }

  std::string cachePath = getFccCacheJsonPath(imagePath);
  std::string cacheDir = getFccCacheDir(imagePath);

  // 确保 .fcc_cache 目录存在(隐藏)
  fccEnsureHiddenDir(fs::u8path(cacheDir));

  // 构建当前图片的 JSON 对象 (只写当前图片; #2558 不含undo/redo)
  int64_t nowTs = getCurrentTimestamp();
  json imgObj = buildImageJsonObj(this, imagePath, nowTs);

  // 写文?
  std::ofstream f = openUtf8Ofstream(cachePath);
  if (!f) {
    LOGW("[Overlay] saveToJson: FAILED to open %s\n", cachePath.c_str());
    return;
  }
  f << imgObj.dump(2);
  f.close();

  // 设置隐藏属?
  setFileHidden(cachePath);
  sidecarPut(cachePath, imgObj);   // (#2345) 落盘后同步解析缓存(免下次读盘解析)
  LOGI("[Overlay] saveToJson: wrote %s\n", cachePath.c_str());

  // (#13677) 粒子/天气/水波/物理/设置等特效持久化 = 画面变化 → 缩略图必须更新：
  // 这些只在 GPU 合成帧里(CPU 解码看不到)，按当前渲染帧采集写 .fcc_cache jpg
  capture::requestThumbnailUpdate(imagePath);

  // (#2558) undo/redo 独立持久化: 仅栈变化时写 history 文件 —
  // 滑条等高频 save 场景不再重复 dump 大体积历史
  if (historyDirty)
    saveHistoryJson(imagePath);
}

// (#3036) .fcc工程持久化: 图片参数/线框/粒子特效等元数据→容器".fcc.json"条目;
// 撤销/重做历史→容器".fcc.history.json"条目。不落 .fcc_cache sidecar。
// 基底=容器条目现有内容 — buildImageJsonObj在其上覆盖本模块拥有的节并剥离
// undo/redo(由历史条目承载)。返回容器元数据写入结果(尽力写, save()忽略)。
bool OverlayState::saveToJsonFccContainer(const std::string &imagePath) const {
  FileWriteGuard writeGuard;

  int64_t nowTs = getCurrentTimestamp();
  json imgObj = buildImageJsonObj(this, imagePath, nowTs);

  if (!fcp::writeFcpMetadata(imagePath, imgObj.dump(2))) {
    LOGW("[Overlay] saveToJsonFcc: FAILED write container %s\n",
             imagePath.c_str());
    return false;   // 写失败: 保留容器原状, 下次再试
  }
  fccMetaCacheInvalidate(imagePath);   // 写后失效容器元数据缓存(不依赖mtime精度)
  LOGD("[Overlay] saveToJsonFcc: 元数据入队内存overlay(后台异步落盘) %s\n",
           imagePath.c_str());

  // 历史条目: 仅栈变化时写(#2558高频save不重复dump大体积历史)
  if (historyDirty)
    saveHistoryJson(imagePath);   // .fcc分支→写/删容器历史条目

  // (#13677) 特效持久化 = 画面变化 → 缩略图按当前渲染帧更新
  capture::requestThumbnailUpdate(imagePath);
  return true;
}

// (#2558) 持久化 undo/redo 到 .fcc.history.json (紧凑格式减小体积);
// 栈全空时删除文件(无历史可恢复)。由 saveToJson 在 historyDirty 时调用。
// (#3036) .fcc工程: 历史→容器".fcc.history.json"条目(空栈=删除条目);
// 普通图片: 仍落 .fcc_cache/<filename>.fcc.history.json。
void OverlayState::saveHistoryJson(const std::string &imagePath) const {
  historyDirty = false;
  if (imagePath.empty())
    return;

  if (fcp::isFccPath(imagePath)) {
    if (undoStack.empty() && redoStack.empty()) {
      // 无历史 → 删除容器历史条目(保持干净; 无条目则零重写)
      if (!fcp::loadFcpHistory(imagePath).empty() &&
          fcp::writeFcpHistory(imagePath, ""))
        LOGD("[Overlay] saveHistoryJson: removed empty history entry %s\n",
                 imagePath.c_str());
      return;
    }
    json hist = json::object();
    hist["ts"] = getCurrentTimestamp();
    hist["undo"] = historyToJsonObj(undoStack);
    hist["redo"] = historyToJsonObj(redoStack);
    if (fcp::writeFcpHistory(imagePath, hist.dump()))   // 紧凑格式(大数组体积/IO减半)
      LOGI("[Overlay] saveHistoryJson: wrote container entry %s (undo=%zu redo=%zu)\n",
               imagePath.c_str(), undoStack.size(), redoStack.size());
    else
      LOGW("[Overlay] saveHistoryJson: FAILED write container %s\n",
               imagePath.c_str());
    return;
  }

  std::string histPath = getFccCacheHistoryPath(imagePath);

  if (undoStack.empty() && redoStack.empty()) {
    // 无历史 → 删除残留的 history 文件(保持 .fcc_cache 干净)
    std::error_code ec;
    if (fs::exists(fs::u8path(histPath), ec)) {
      SetFileAttributesW(fcc::utf8ToWide(histPath).c_str(),
                         FILE_ATTRIBUTE_NORMAL);
      fs::remove(fs::u8path(histPath), ec);
      LOGD("[Overlay] saveHistoryJson: removed empty history %s\n",
               histPath.c_str());
    }
    return;
  }

  json hist = json::object();
  hist["ts"] = getCurrentTimestamp();
  hist["undo"] = historyToJsonObj(undoStack);
  hist["redo"] = historyToJsonObj(redoStack);

  fccEnsureHiddenDir(fs::u8path(getFccCacheDir(imagePath)));
  std::ofstream f = openUtf8Ofstream(histPath);
  if (!f) {
    LOGW("[Overlay] saveHistoryJson: FAILED to open %s\n",
             histPath.c_str());
    return;
  }
  f << hist.dump();   // 紧凑格式(无缩进): 大数组体积/IO减半
  f.close();
  setFileHidden(histPath);
  LOGI("[Overlay] saveHistoryJson: wrote %s (undo=%zu redo=%zu)\n",
           histPath.c_str(), undoStack.size(), redoStack.size());
}

// (#2558) 旧档迁移: .fcc.json 内嵌 undo/redo → .fcc.history.json 独立文件。
// imgObj 为解析产物(常驻sidecar缓存, 不可改动) — undo/redo 节点写 history
// 文件后, 拷贝 erase 重写 .fcc.json 并同步解析缓存。一次性成本, 之后出图
// 解析恢复轻量。history 文件已存在时不覆盖(磁盘现有历史优先)。
// (#3036/#15375) .fcc工程不兼容老数据: 内嵌undo/redo直接忽略(不迁移不落sidecar)。
static void migrateUndoRedoToHistoryFile(const std::string &imagePath,
                                         const json &imgObj) {
  if (fcp::isFccPath(imagePath))
    return;
  bool hasUndo = imgObj.contains("undo") && imgObj["undo"].is_array();
  bool hasRedo = imgObj.contains("redo") && imgObj["redo"].is_array();
  if (!hasUndo && !hasRedo)
    return;

  if (!historyFileExists(imagePath)) {
    json hist = json::object();
    hist["ts"] = imgObj.value("ts", (int64_t)0);
    if (hasUndo) hist["undo"] = imgObj["undo"];
    if (hasRedo) hist["redo"] = imgObj["redo"];
    fccEnsureHiddenDir(fs::u8path(getFccCacheDir(imagePath)));
    std::string histPath = getFccCacheHistoryPath(imagePath);
    std::ofstream hf = openUtf8Ofstream(histPath);
    if (hf) {
      hf << hist.dump();   // 紧凑格式
      hf.close();
      setFileHidden(histPath);
    } else {
      LOGW("[Undo#2558] 迁移失败: 无法写 %s (保留.fcc.json原样)\n",
               histPath.c_str());
      return;   // 写失败不剥离 .fcc.json, 下次再试
    }
  }

  // 重写 .fcc.json(剥离 undo/redo) + 同步 sidecar 解析缓存
  json newObj = imgObj;   // 深拷贝(旧档大, 仅此一次)
  newObj.erase("undo");
  newObj.erase("redo");
  std::string cachePath = getFccCacheJsonPath(imagePath);
  std::ofstream f = openUtf8Ofstream(cachePath);
  if (f) {
    f << newObj.dump(2);
    f.close();
    setFileHidden(cachePath);
    sidecarPut(cachePath, newObj);
    LOGI("[Undo#2558] 旧档undo/redo已迁移到history文件并瘦身 %s\n",
             cachePath.c_str());
  }
}

// 辅助: 解析单个图片的 JSON 对象并填充到 OverlayState 成员
void OverlayState::parseImageJsonEntry(const std::string &dir,
                                       const std::string &imagePath,
                                       const std::string &fname,
                                       const json &imgObj) {
  if (!imgObj.is_object())
    return;

  std::string fullImgPath = dir + "/" + fname;
  // (#2557) key统一正斜杠+反斜杠双写 — dir斜杠形式随调用方变化, 单一形式
  // 会与showImage的规范化查询miss(rotation读不到)。
  for (auto &c : fullImgPath)
    if (c == '\\') c = '/';
  std::string fullImgPathBs = fullImgPath;
  for (auto &c : fullImgPathBs)
    if (c == '/') c = '\\';

  // rotation
  if (imgObj.contains("rotation") && rotations) {
    (*rotations)[fullImgPath] = imgObj["rotation"].get<int>();
    (*rotations)[fullImgPathBs] = imgObj["rotation"].get<int>();
  }

  // 左右翻转 (false/缺失=擦除条目; fullImgPath已是正斜杠)
  if (imgObj.contains("flipH")) {
    bool flip = imgObj["flipH"].get<bool>();
    setFlipHFor(fullImgPath, flip);
  }

  // VR立体模式 (0或缺失=关闭, 不建条目)
  if (imgObj.contains("vr_stereo_mode")) {
    int vrMode = imgObj["vr_stereo_mode"].get<int>();
    if (vrMode > 0)
      imageVrModes[fullImgPath] = vrMode;
    else
      imageVrModes.erase(fullImgPath);
  }

  // curves
  if (imgObj.contains("curves")) {
    auto curves = curvesFromJsonObj(imgObj["curves"]);
    if (!curves.empty())
      imageCurves[fullImgPath] = std::move(curves);
  }

  // undo/redo (#2558): 不再载入内存 — 懒加载自 .fcc.history.json
  // (ensureHistoryLoaded 首次 undo/push 时触发, 出图路径零接触)。
  // 旧档内嵌 undo/redo → 一次性迁移到独立 history 文件并重写 .fcc.json
  if (fullImgPath == imagePath)
    migrateUndoRedoToHistoryFile(imagePath, imgObj);

  // physics (本图片物理参数)
  if (imgObj.contains("physics")) {
    const auto &p = imgObj["physics"];
    if (p.is_object()) {
      PhysicsParams pp;
      pp.active = p.value("active", false);
      if (pp.active) {
        ensurePhysicsDefaults();
        pp = s_physicsDefaults;
        pp.active = true;
        auto getF = [&](const char *key, float def) -> float {
          return p.contains(key) ? p[key].get<float>() : def;
        };
        auto getI = [&](const char *key, int def) -> int {
          return p.contains(key) ? p[key].get<int>() : def;
        };
        pp.sbScale = getF("sbScale", pp.sbScale);
        pp.sbMass = getF("sbMass", pp.sbMass);
        pp.sbDamping = getF("sbDamping", pp.sbDamping);
        pp.sbStiffness = getF("sbStiffness", pp.sbStiffness);
        pp.sbSpringK = getF("sbSpringK", pp.sbSpringK);
        pp.sbDomeHeight = getF("sbDomeHeight", pp.sbDomeHeight);
        pp.sbInitialImpulse = getF("sbInitialImpulse", pp.sbInitialImpulse);
        pp.sbPokeStrength = getF("sbPokeStrength", pp.sbPokeStrength);
        pp.sbDragInfluence = getF("sbDragInfluence", pp.sbDragInfluence);
        pp.sbNestingMassMult = getF("sbNestingMassMult", pp.sbNestingMassMult);
        pp.sbMaxStretch = getF("sbMaxStretch", pp.sbMaxStretch);
        pp.sbIterations = getI("sbIterations", pp.sbIterations);
        pp.sbCollisionIterations = getI("sbCollisionIterations", pp.sbCollisionIterations);
        pp.sbClothMeshDivisions = getI("sbClothMeshDivisions", pp.sbClothMeshDivisions);
        pp.sbClothMass = getF("sbClothMass", pp.sbClothMass);
        pp.sbClothDamping = getF("sbClothDamping", pp.sbClothDamping);
        pp.sbClothSpringK = getF("sbClothSpringK", pp.sbClothSpringK);
        pp.sbClothStiffness = getF("sbClothStiffness", pp.sbClothStiffness);
        pp.sbClothDragInfluence = getF("sbClothDragInfluence", pp.sbClothDragInfluence);
        pp.sbClothInitialImpulse = getF("sbClothInitialImpulse", pp.sbClothInitialImpulse);
        pp.sbClothMaxStretch = getF("sbClothMaxStretch", pp.sbClothMaxStretch);
        pp.windIntervalMin = getF("windIntervalMin", pp.windIntervalMin);
        pp.windIntervalMax = getF("windIntervalMax", pp.windIntervalMax);
        pp.windForceMin = getF("windForceMin", pp.windForceMin);
        pp.windForceMax = getF("windForceMax", pp.windForceMax);
        pp.windDuration = getF("windDuration", pp.windDuration);
        pp.windDirection = getF("windDirection", pp.windDirection);
        pp.windWavelength = getF("windWavelength", pp.windWavelength);
        pp.windFrequency = getF("windFrequency", pp.windFrequency);
        pp.windConstant = getF("windConstant", pp.windConstant);
        pp.windStrength = getF("windStrength", pp.windStrength);
        pp.windTurbulence = getF("windTurbulence", pp.windTurbulence);
        pp.airwaveVolume = getF("airwaveVolume", pp.airwaveVolume);
        pp.airwaveDuration = getF("airwaveDuration", pp.airwaveDuration);
        pp.airwaveWavelength = getF("airwaveWavelength", pp.airwaveWavelength);
        pp.airwaveFrequency = getF("airwaveFrequency", pp.airwaveFrequency);
        pp.airwaveBeatMult = getF("airwaveBeatMult", pp.airwaveBeatMult);
        pp.airwaveBassMult = getF("airwaveBassMult", pp.airwaveBassMult);
        pp.airwaveIdleMult = getF("airwaveIdleMult", pp.airwaveIdleMult);
        pp.airwaveDirection = getF("airwaveDirection", pp.airwaveDirection);
        pp.airwaveAeroDirection = getF("airwaveAeroDirection", pp.airwaveAeroDirection);
        pp.airwaveSoundField = p.contains("airwaveSoundField") ? p["airwaveSoundField"].get<bool>() : pp.airwaveSoundField;
        imagePhysics[fullImgPath] = pp;
      }
    }
  }

  // 声浪参数 (独立airwave节, 即使physics.active=false也可有声浪设置)
  if (imgObj.contains("airwave")) {
    const auto &aw = imgObj["airwave"];
    if (aw.is_object()) {
      auto &pp = imagePhysics[fullImgPath];
      if (!pp.active) {
        ensurePhysicsDefaults();
        pp = s_physicsDefaults;
        pp.active = false;
      }
      pp.airwaveActive = true;
      auto getF = [&](const char *key, float def) -> float {
        return aw.contains(key) ? aw[key].get<float>() : def;
      };
      pp.airwaveVolume = getF("airwaveVolume", pp.airwaveVolume);
      pp.airwaveDuration = getF("airwaveDuration", pp.airwaveDuration);
      pp.airwaveWavelength = getF("airwaveWavelength", pp.airwaveWavelength);
      pp.airwaveFrequency = getF("airwaveFrequency", pp.airwaveFrequency);
      pp.airwaveBeatMult = getF("airwaveBeatMult", pp.airwaveBeatMult);
      pp.airwaveBassMult = getF("airwaveBassMult", pp.airwaveBassMult);
      pp.airwaveIdleMult = getF("airwaveIdleMult", pp.airwaveIdleMult);
      pp.airwaveDirection = getF("airwaveDirection", pp.airwaveDirection);
      pp.airwaveAeroDirection = getF("airwaveAeroDirection", pp.airwaveAeroDirection);
      pp.airwaveSoundField = aw.value("airwaveSoundField", pp.airwaveSoundField);
    }
  }

  // 设置 (阴影/背景音乐, 独立settings节 — 即使physics.active=false也可有)
  if (imgObj.contains("settings")) {
    const auto &st = imgObj["settings"];
    if (st.is_object()) {
      auto &pp = imagePhysics[fullImgPath];
      // 无物理覆盖时以默认值为基线, 只覆盖settings字段
      if (!pp.active && !pp.airwaveActive) {
        ensurePhysicsDefaults();
        pp = s_physicsDefaults;
        pp.active = false;
      }
      pp.settingsActive = true;
      pp.shadow = st.value("shadow", true);
      pp.bgmPath = st.value("bgmPath", std::string());
      pp.bgmVolume = st.value("bgmVolume", 60);
      pp.hidden = st.value("hidden", false);
      pp.topmost = st.value("topmost", false);
      // 效果开关 (#10838): 独立激活位, 值缺省时保持基线(全局默认)
      pp.swActive = st.value("swActive", false);
      pp.swCloth = st.value("swCloth", pp.swCloth);
      pp.swSb = st.value("swSb", pp.swSb);
      pp.swAirwave = st.value("swAirwave", pp.swAirwave);
      pp.swSoundField = st.value("swSoundField", pp.swSoundField);
    }
  }

  // music cover label
  if (imgObj.contains("music_cover_label")) {
    musicCoverLabels[fullImgPath] = imgObj["music_cover_label"].get<std::string>();
  }

  // particle settings 列表 (支持多个粒子配置; 向后兼容旧的单"particle" 对象)
  // #10321风主二令: 旧档particles数组内的水波槽(selectedType 14/15)在此
  // 剥离迁移 → "ripple"独立节 — 粒子列表不再含水波, 用户已调参数保留
  {
    std::vector<particles::ParticleSettings> vec;
    if (imgObj.contains("particles") && imgObj["particles"].is_array()) {
      for (const auto &pj : imgObj["particles"])
        if (pj.is_object()) vec.push_back(parseParticleSettingsFromJson(pj));
    } else if (imgObj.contains("particle") && imgObj["particle"].is_object()) {
      vec.push_back(parseParticleSettingsFromJson(imgObj["particle"]));
    }
    particles::ParticleSettings legacyRipple;
    bool hasLegacyRipple = false;
    std::vector<particles::ParticleSettings> keep;
    keep.reserve(vec.size());
    for (auto &s : vec) {
      if (s.selectedType == (int)particles::ParticleType::Splash ||
          s.selectedType == (int)particles::ParticleType::Ripple) {
        if (!hasLegacyRipple) { // 首条水波槽参数迁入ripple节(多条取首)
          legacyRipple = s;
          hasLegacyRipple = true;
        }
        continue;
      }
      keep.push_back(std::move(s));
    }
    std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
    if (!keep.empty())
      imageParticles[fullImgPath] = std::move(keep);
    // "ripple"独立节优先; 无节时用迁移的旧档水波槽参数
    if (imgObj.contains("ripple") && imgObj["ripple"].is_object()) {
      imageRipple[fullImgPath] = parseParticleSettingsFromJson(imgObj["ripple"]);
    } else if (hasLegacyRipple) {
      imageRipple[fullImgPath] = legacyRipple;
    }
  }

  // 天气系统参数 (动态天空/体积云/海洋) — 原样 JSON 串
  if (imgObj.contains("weather") && imgObj["weather"].is_object()) {
    imageWeather[fullImgPath] = imgObj["weather"].dump();
  }
}

void OverlayState::loadFromJson(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  // (#2345) sidecar分段打点: >8ms才打印(缓存命中即静默); 跨调用间隔含空档, 首行=启动路径
  const auto tF0 = std::chrono::steady_clock::now();
  auto fms = [&tF0](const char* what) {
    static std::chrono::steady_clock::time_point last = tF0;
    double d = std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - last).count();
    last = std::chrono::steady_clock::now();
    if (d > 8.0) LOGD("[启动细分] sidecar %s: +%.0fms\n", what, d);
  };
  std::string dir = getDir(imagePath);
  std::string cacheDir = getFccCacheDir(imagePath);
  std::string curFname = getFilename(imagePath);

  // 当前图走 vfs: 出厂 fcc.jpg 的 sidecar 在项目 res/ 或 fpk 内,
  // {exe}/res/.fcc_cache 磁盘目录通常不存在。
  bool loadedCur = false;
  auto curObj = sidecarJsonForImage(imagePath);   // (#2496) 统一入口(含出厂图回退)
  if (curObj && curObj->is_object() && !curObj->empty()) {
    parseImageJsonEntry(dir, imagePath, curFname, *curObj);
    loadedCur = true;
  }
  fms("loadFromJson:当前图(解析缓存)");   // (#2345) 打点

  std::error_code ec;
  fs::path cachePath = fs::u8path(cacheDir);
  if (!fs::exists(cachePath, ec) || !fs::is_directory(cachePath, ec))
    return;

  static const std::string SUFFIX = ".fcc.json";
  size_t nScanned = 0, nQueued = 0;
  for (auto &entry : fs::directory_iterator(cachePath, ec)) {
    if (ec) break;
    if (!entry.is_regular_file()) continue;
    std::string fname = pathToUtf8(entry.path().filename());
    if (fname.size() <= SUFFIX.size()) continue;
    if (fname.compare(fname.size() - SUFFIX.size(), SUFFIX.size(), SUFFIX) != 0)
      continue;
    std::string origFname = fname.substr(0, fname.size() - SUFFIX.size());
    if (loadedCur && origFname == curFname)
      continue;
    // (#3036/#15375) .fcc工程元数据只在容器".fcc.json"条目 —
    // 遗留.fcc sidecar(X.fcc.fcc.json)不再读取
    if (origFname.size() >= 4 &&
        _stricmp(origFname.c_str() + origFname.size() - 4, ".fcc") == 0)
      continue;

    // (#2345) 原需求=异步扫描: 未解析条目投递后台线程(IO+parse), 结果由主线程每帧
    // pump应用; 已解析/已应用的走缓存(µs级)且幂等跳过重复应用
    std::string pu = pathToUtf8(entry.path());
    std::string pk = sidecarKey(pu);
    if (s_asnApplied.count(pk)) continue;
    auto jp = sidecarCachedPeek(pu);
    if (!jp) {
      if (!s_asnQueued.count(pk)) {
        s_asnQueued.insert(pk);
        asnStartIfNeeded();
        {
          std::lock_guard<std::mutex> lk(s_asnMtx);
          s_asnJobs.push_back({pu, dir, imagePath, origFname});
        }
        s_asnCv.notify_all();
        ++nQueued;
      }
      continue;   // 本轮不应用(数据后到, 主线程pump落地)
    }
    if (!jp->is_object() || jp->empty()) continue;
    parseImageJsonEntry(dir, imagePath, origFname, *jp);
    s_asnApplied.insert(pk);
    ++nScanned;
  }
  fms("loadFromJson:全目录扫描(缓存命中部分)");   // (#2345) 打点
  if (nScanned || nQueued)
    LOGD("[启动细分] sidecar 全目录扫描: 即时应用%zu条 后台投递%zu条\n",
             nScanned, nQueued);
}

// (#2558) 从独立 history 加载当前图片的 undo/redo;
// 调用方: ensureHistoryLoaded (懒加载, 出图路径不触发)
// (#3036) .fcc工程: 容器".fcc.history.json"条目(#15375 不兼容老数据)。
void OverlayState::loadUndoRedoFromJson(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  std::string fname = getFilename(imagePath);

  const json *undoArr = nullptr, *redoArr = nullptr;
  json histRoot;
  if (fcp::isFccPath(imagePath)) {
    // (#3036) .fcc: 容器历史条目(低频读+大数组, 不进解析缓存)
    std::string histText = fcp::loadFcpHistory(imagePath);
    if (!histText.empty()) {
      try {
        histRoot = json::parse(histText);
      } catch (...) {
        LOGW("[元数据] 容器history条目解析失败(undo/redo按缺失处理)\n");
      }
    }
    if (histRoot.is_object()) {
      if (histRoot.contains("undo") && histRoot["undo"].is_array())
        undoArr = &histRoot["undo"];
      if (histRoot.contains("redo") && histRoot["redo"].is_array())
        redoArr = &histRoot["redo"];
    }
    auto loadArr = [this](const json *arr, std::vector<OverlaySnapshot> &stack,
                          const char *what) {
      if (!arr)
        return;
      size_t start =
          arr->size() > MAX_PERSIST_UNDO ? arr->size() - MAX_PERSIST_UNDO : 0;
      if (start > 0)
        LOGD("[Undo#1818] 载入%s截断 %zu→%zu 条\n", what, arr->size(),
                 arr->size() - start);
      for (size_t i = start; i < arr->size(); ++i)
        stack.push_back(snapshotFromJson((*arr)[i]));
    };
    loadArr(undoArr, undoStack, "undo");
    loadArr(redoArr, redoStack, "redo");
    LOGD("[Overlay] loadUndoRedoFromJson: undo=%zu redo=%zu for %s\n",
             undoStack.size(), redoStack.size(), fname.c_str());
    return;
  }

  // 读独立 history 文件 {ts, undo, redo} — 不走 sidecar 解析缓存
  // (低频读+大数组, 进缓存反而挤占预算)
  {
    std::string histPath = getFccCacheHistoryPath(imagePath);
    std::ifstream hf = openUtf8Ifstream(histPath);
    if (hf) {
      try {
        hf >> histRoot;
      } catch (...) { LOGW("[元数据] history文件解析失败(undo/redo按缺失处理)\n");
      }
    }
  }
  if (histRoot.is_object()) {
    if (histRoot.contains("undo") && histRoot["undo"].is_array())
      undoArr = &histRoot["undo"];
    if (histRoot.contains("redo") && histRoot["redo"].is_array())
      redoArr = &histRoot["redo"];
  } else {
    // 回退: 旧 .fcc.json 内嵌 undo/redo → 加载并迁移落盘
    auto imgObj = sidecarJsonForImage(imagePath);
    if (imgObj && imgObj->is_object()) {
      if (imgObj->contains("undo") && (*imgObj)["undo"].is_array())
        undoArr = &(*imgObj)["undo"];
      if (imgObj->contains("redo") && (*imgObj)["redo"].is_array())
        redoArr = &(*imgObj)["redo"];
      if (undoArr || redoArr) {
        migrateUndoRedoToHistoryFile(imagePath, *imgObj);
        LOGD("[Undo#2558] 懒加载回退迁移: %s\n", fname.c_str());
      }
    }
  }

  auto loadArr = [this](const json *arr, std::vector<OverlaySnapshot> &stack,
                        const char *what) {
    if (!arr)
      return;
    size_t start =
        arr->size() > MAX_PERSIST_UNDO ? arr->size() - MAX_PERSIST_UNDO : 0;
    if (start > 0)
      LOGD("[Undo#1818] 载入%s截断 %zu→%zu 条\n", what, arr->size(),
               arr->size() - start);
    for (size_t i = start; i < arr->size(); ++i)
      stack.push_back(snapshotFromJson((*arr)[i]));
  };
  loadArr(undoArr, undoStack, "undo");
  loadArr(redoArr, redoStack, "redo");
  LOGD("[Overlay] loadUndoRedoFromJson: undo=%zu redo=%zu for %s\n",
           undoStack.size(), redoStack.size(), fname.c_str());
}

// (#2558) 懒加载入口: historyPending 时恢复磁盘历史到内存栈。
// 在栈首次被使用前调用 — undo()/redo()/pushUndo()/popUndo()/
// observeParticlesForUndo(入栈分支)/load()元数据迁移段。
void OverlayState::ensureHistoryLoaded() {
  if (!historyPending)
    return;
  historyPending = false;
  if (currentImage.empty())
    return;
  loadUndoRedoFromJson(currentImage);
}

// 元数据序列化 (单张图片) → 使用 nlohmann/json
// ============================================================================

static std::string serializeSingleImage(
    int rotation, bool hasRotation, const std::vector<BezierCurve> *curves,
    const PhysicsParams *physics = nullptr,
    const particles::ParticleSettings *particle = nullptr,
    const std::vector<particles::ParticleSettings> *particleList = nullptr) {
  json obj = json::object();
  if (hasRotation)
    obj["rotation"] = rotation;
  if (curves && !curves->empty())
    obj["curves"] = curvesToJsonObj(*curves);
  // 注意: undo/redo 不写入图片元数据, 仅持久化到.fcc.json
  if (physics && physics->active) {
    json p;
    p["active"] = true;
    p["sbScale"] = round6(physics->sbScale);
    p["sbMass"] = round6(physics->sbMass);
    p["sbDamping"] = round6(physics->sbDamping);
    p["sbStiffness"] = round6(physics->sbStiffness);
    p["sbSpringK"] = round6(physics->sbSpringK);
    p["sbDomeHeight"] = round6(physics->sbDomeHeight);
    p["sbInitialImpulse"] = round6(physics->sbInitialImpulse);
    p["sbPokeStrength"] = round6(physics->sbPokeStrength);
    p["sbDragInfluence"] = round6(physics->sbDragInfluence);
    p["sbNestingMassMult"] = round6(physics->sbNestingMassMult);
    p["sbMaxStretch"] = round6(physics->sbMaxStretch);
    p["sbIterations"] = physics->sbIterations;
    p["sbCollisionIterations"] = physics->sbCollisionIterations;
    p["sbClothMeshDivisions"] = physics->sbClothMeshDivisions;
    p["sbClothMass"] = round6(physics->sbClothMass);
    p["sbClothDamping"] = round6(physics->sbClothDamping);
    p["sbClothSpringK"] = round6(physics->sbClothSpringK);
    p["sbClothStiffness"] = round6(physics->sbClothStiffness);
    p["sbClothDragInfluence"] = round6(physics->sbClothDragInfluence);
    p["sbClothInitialImpulse"] = round6(physics->sbClothInitialImpulse);
    p["sbClothMaxStretch"] = round6(physics->sbClothMaxStretch);
    p["windIntervalMin"] = round6(physics->windIntervalMin);
    p["windIntervalMax"] = round6(physics->windIntervalMax);
    p["windForceMin"] = round6(physics->windForceMin);
    p["windForceMax"] = round6(physics->windForceMax);
    p["windDuration"] = round6(physics->windDuration);
    p["windDirection"] = round6(physics->windDirection);
    p["windWavelength"] = round6(physics->windWavelength);
    p["windFrequency"] = round6(physics->windFrequency);
    p["windConstant"] = round6(physics->windConstant);
    p["windStrength"] = round6(physics->windStrength);
    p["windTurbulence"] = round6(physics->windTurbulence);
    // 声浪 (元数据中也保存声浪参数)
    p["airwaveActive"] = physics->airwaveActive;
    p["airwaveVolume"] = round6(physics->airwaveVolume);
    p["airwaveDuration"] = round6(physics->airwaveDuration);
    p["airwaveWavelength"] = round6(physics->airwaveWavelength);
    p["airwaveFrequency"] = round6(physics->airwaveFrequency);
    p["airwaveBeatMult"] = round6(physics->airwaveBeatMult);
    p["airwaveBassMult"] = round6(physics->airwaveBassMult);
    p["airwaveIdleMult"] = round6(physics->airwaveIdleMult);
    p["airwaveDirection"] = round6(physics->airwaveDirection);
    p["airwaveAeroDirection"] = round6(physics->airwaveAeroDirection);
    p["airwaveSoundField"] = physics->airwaveSoundField;
    obj["physics"] = p;
  } else if (physics && physics->airwaveActive) {
    // physics.active=false 但有airwave设置: 只写声浪参数到physics
    json p;
    p["airwaveActive"] = true;
    p["airwaveVolume"] = round6(physics->airwaveVolume);
    p["airwaveDuration"] = round6(physics->airwaveDuration);
    p["airwaveWavelength"] = round6(physics->airwaveWavelength);
    p["airwaveFrequency"] = round6(physics->airwaveFrequency);
    p["airwaveBeatMult"] = round6(physics->airwaveBeatMult);
    p["airwaveBassMult"] = round6(physics->airwaveBassMult);
    p["airwaveIdleMult"] = round6(physics->airwaveIdleMult);
    p["airwaveAeroDirection"] = round6(physics->airwaveAeroDirection);
    p["airwaveSoundField"] = physics->airwaveSoundField;
    obj["physics"] = p;
  }
  // 设置 (阴影/背景音乐, 独立settings节 — 即使physics.active=false也可有)
  // 含隐藏/顶置 + 效果开关(#10838: swActive单独存在也写本节)
  if (physics && (physics->settingsActive || physics->swActive)) {
    json st;
    st["active"] = true;
    st["shadow"] = physics->shadow;
    st["bgmPath"] = physics->bgmPath;
    st["bgmVolume"] = physics->bgmVolume;
    st["hidden"] = physics->hidden;
    st["topmost"] = physics->topmost;
    st["swActive"] = physics->swActive;
    st["swCloth"] = physics->swCloth;
    st["swSb"] = physics->swSb;
    st["swAirwave"] = physics->swAirwave;
    st["swSoundField"] = physics->swSoundField;
    obj["settings"] = st;
  }
  // 粒子设置: 保存所有slots到元数据 (除undo/redo外的完整数据)
  if (particleList && !particleList->empty()) {
    // 多slot: 保存?particles"数组
    json parr = json::array();
    for (const auto& ps : *particleList) {
      json p;
      // (#2480风主令) 不写 preset — sidecar禁止指向预设列表(同上)
      p["count"] = ps.particleCount;
      p["scope"] = ps.scope;
      p["selectedType"] = ps.selectedType;
      // 动态类型名字持久化(同particlesListToJson)
      if (ps.selectedType >= (int)particles::ParticleType::Count) {
        auto tm = particles::ParticleRegistry::instance().getTypeMeta(   // 快照
            ps.selectedType);
        if (tm)
          p["selectedTypeName"] = tm->name;
        else if (!ps.selectedTypeName.empty())
          p["selectedTypeName"] = ps.selectedTypeName;
      }
      p["paramTexIdx"] = ps.paramTexIdx;
      p["paramMeshIdx"] = ps.paramMeshIdx;
      p["paramGravity"] = 9.8f;
      p["paramWindFactor"] = round6(ps.paramWindFactor);
      p["paramSize"] = round6(ps.paramSize);
      p["paramLife"] = round6(ps.paramLife);
      p["paramEmitRate"] = round6(ps.paramEmitRate);
      p["paramSpeed"] = round6(ps.paramSpeed);
      p["paramHue"] = round6(ps.paramHue);
      p["paramLightness"] = round6(ps.paramLightness);
      p["paramSaturation"] = round6(ps.paramSaturation);
      p["paramAlpha"] = ps.paramAlpha;
      p["paramBounce"] = round6(ps.paramBounce);
      p["paramMass"] = round6(ps.paramMass);
      p["pixelCollision"] = ps.pixelCollision;
      p["vfxA"] = round6(ps.vfxA); p["vfxB"] = round6(ps.vfxB); p["vfxC"] = round6(ps.vfxC); p["vfxD"] = round6(ps.vfxD); p["vfxE"] = round6(ps.vfxE); p["vfxF"] = round6(ps.vfxF);
      p["smokeBrushK"] = round6(ps.smokeBrushK);   // #12635-2 烟雾交互画笔
      p["glowR"] = round6(ps.glowR); p["glowG"] = round6(ps.glowG); p["glowB"] = round6(ps.glowB);
      p["fwSfxVolume"] = round6(ps.fwSfxVolume);
      p["fwMaxRandomKinds"] = ps.fwMaxRandomKinds;
      p["viewAngle"] = round6(ps.viewAngle);
      p["useCustomColor"] = ps.useCustomColor;
      p["anisoMode"] = ps.anisoMode;
      p["anisoR"] = round6(ps.anisoR); p["anisoG"] = round6(ps.anisoG); p["anisoB"] = round6(ps.anisoB);
      p["anisoStrength"] = round6(ps.anisoStrength);
      p["normalMapEnabled"] = ps.normalMapEnabled;
      p["normalStrength"] = round6(ps.normalStrength);
      p["lightDirRoll"] = round6(ps.lightDirRoll); p["lightDirPitch"] = round6(ps.lightDirPitch); p["lightDirStr"] = round6(ps.lightDirStr);
      p["envAmbientCoef"] = round6(ps.envAmbientCoef);
      p["stardustEnabled"] = ps.stardustEnabled;
      parr.push_back(p);
    }
    obj["particles"] = parr;
    // 兼容: 同时写单"particle"(第一个slot)
    obj["particle"] = parr[0];
  } else if (particle) {
    // 单slot兼容模式
    json p;
    // (#2480风主令) 不写 preset — sidecar禁止指向预设列表(同上)
    p["count"] = particle->particleCount;
    p["scope"] = particle->scope;
    p["selectedType"] = particle->selectedType;
    // 动态类型名字持久化(同particlesListToJson)
    if (particle->selectedType >= (int)particles::ParticleType::Count) {
      auto tm = particles::ParticleRegistry::instance().getTypeMeta(   // 快照
          particle->selectedType);
      if (tm)
        p["selectedTypeName"] = tm->name;
      else if (!particle->selectedTypeName.empty())
        p["selectedTypeName"] = particle->selectedTypeName;
    }
    p["paramTexIdx"] = particle->paramTexIdx;
    p["paramMeshIdx"] = particle->paramMeshIdx;
    p["paramGravity"] = 9.8f;
    p["paramWindFactor"] = round6(particle->paramWindFactor);
    p["paramSize"] = round6(particle->paramSize);
    p["paramLife"] = round6(particle->paramLife);
    p["paramEmitRate"] = round6(particle->paramEmitRate);
    p["paramSpeed"] = round6(particle->paramSpeed);
    p["paramHue"] = round6(particle->paramHue);
    p["paramLightness"] = round6(particle->paramLightness);
    p["paramSaturation"] = round6(particle->paramSaturation);
    p["paramAlpha"] = particle->paramAlpha;
    p["paramBounce"] = round6(particle->paramBounce);
    p["pixelCollision"] = particle->pixelCollision;
    p["vfxA"] = round6(particle->vfxA); p["vfxB"] = round6(particle->vfxB); p["vfxC"] = round6(particle->vfxC); p["vfxD"] = round6(particle->vfxD); p["vfxE"] = round6(particle->vfxE); p["vfxF"] = round6(particle->vfxF);
    p["glowR"] = round6(particle->glowR); p["glowG"] = round6(particle->glowG); p["glowB"] = round6(particle->glowB);
    p["fwSfxVolume"] = round6(particle->fwSfxVolume);
    p["fwMaxRandomKinds"] = particle->fwMaxRandomKinds;
    p["viewAngle"] = round6(particle->viewAngle);
    p["useCustomColor"] = particle->useCustomColor;
    p["anisoMode"] = particle->anisoMode;
    p["anisoR"] = round6(particle->anisoR); p["anisoG"] = round6(particle->anisoG); p["anisoB"] = round6(particle->anisoB);
    p["anisoStrength"] = round6(particle->anisoStrength);
    p["normalMapEnabled"] = particle->normalMapEnabled;
    p["normalStrength"] = round6(particle->normalStrength);
    p["lightDirRoll"] = round6(particle->lightDirRoll); p["lightDirPitch"] = round6(particle->lightDirPitch); p["lightDirStr"] = round6(particle->lightDirStr);
    p["envAmbientCoef"] = round6(particle->envAmbientCoef);
    p["stardustEnabled"] = particle->stardustEnabled;
    obj["particle"] = p;
  }
  // 注意: undo/redo 不写入图片元数据, 仅持久化到.fcc.json
  return obj.dump();
}

// 解析单张图片的元数据JSON
// outUndo/outRedo 保留用于检测并迁移元数据中的 undo/redo
static bool
parseSingleImageMeta(const std::string &content, int &outRotation,
                     bool &outHasRotation, std::vector<BezierCurve> &outCurves,
                     std::vector<std::vector<BezierCurve>> *outUndo = nullptr,
                     std::vector<std::vector<BezierCurve>> *outRedo = nullptr,
                     PhysicsParams *outPhysics = nullptr,
                     particles::ParticleSettings *outParticle = nullptr,
                     bool *outFlipH = nullptr) {
  json root;
  try {
    root = json::parse(content);
  } catch (...) {
    return false;
  }
  if (!root.is_object())
    return false;

  if (root.contains("rotation")) {
    outRotation = root["rotation"].get<int>();
    outHasRotation = true;
  }

  // 左右翻转 (内嵌元数据与sidecar同构)
  if (outFlipH && root.contains("flipH"))
    *outFlipH = root["flipH"].get<bool>();

  if (root.contains("curves")) {
    outCurves = curvesFromJsonObj(root["curves"]);
  }

  if (root.contains("undo") && outUndo && root["undo"].is_array()) {
    for (const auto &snap : root["undo"])
      outUndo->push_back(curvesFromJsonObj(snap));
  }
  if (root.contains("redo") && outRedo && root["redo"].is_array()) {
    for (const auto &snap : root["redo"])
      outRedo->push_back(curvesFromJsonObj(snap));
  }

  // 物理参数
  if (root.contains("physics") && outPhysics) {
    const auto &p = root["physics"];
    if (p.is_object()) {
      outPhysics->active = p.value("active", false);
      auto getF = [&](const char *key, float def) -> float {
        return p.contains(key) ? p[key].get<float>() : def;
      };
      auto getI = [&](const char *key, int def) -> int {
        return p.contains(key) ? p[key].get<int>() : def;
      };
      outPhysics->sbScale = getF("sbScale", outPhysics->sbScale);
      outPhysics->sbMass = getF("sbMass", outPhysics->sbMass);
      outPhysics->sbDamping = getF("sbDamping", outPhysics->sbDamping);
      outPhysics->sbStiffness = getF("sbStiffness", outPhysics->sbStiffness);
      outPhysics->sbSpringK = getF("sbSpringK", outPhysics->sbSpringK);
      outPhysics->sbDomeHeight = getF("sbDomeHeight", outPhysics->sbDomeHeight);
      outPhysics->sbInitialImpulse = getF("sbInitialImpulse", outPhysics->sbInitialImpulse);
      outPhysics->sbPokeStrength = getF("sbPokeStrength", outPhysics->sbPokeStrength);
      outPhysics->sbDragInfluence = getF("sbDragInfluence", outPhysics->sbDragInfluence);
      outPhysics->sbNestingMassMult = getF("sbNestingMassMult", outPhysics->sbNestingMassMult);
      outPhysics->sbMaxStretch = getF("sbMaxStretch", outPhysics->sbMaxStretch);
      outPhysics->sbIterations = getI("sbIterations", outPhysics->sbIterations);
      outPhysics->sbCollisionIterations = getI("sbCollisionIterations", outPhysics->sbCollisionIterations);
      outPhysics->sbClothMeshDivisions = getI("sbClothMeshDivisions", outPhysics->sbClothMeshDivisions);
      outPhysics->sbClothMass = getF("sbClothMass", outPhysics->sbClothMass);
      outPhysics->sbClothDamping = getF("sbClothDamping", outPhysics->sbClothDamping);
      outPhysics->sbClothSpringK = getF("sbClothSpringK", outPhysics->sbClothSpringK);
      outPhysics->sbClothStiffness = getF("sbClothStiffness", outPhysics->sbClothStiffness);
      outPhysics->sbClothDragInfluence = getF("sbClothDragInfluence", outPhysics->sbClothDragInfluence);
      outPhysics->sbClothInitialImpulse = getF("sbClothInitialImpulse", outPhysics->sbClothInitialImpulse);
      outPhysics->sbClothMaxStretch = getF("sbClothMaxStretch", outPhysics->sbClothMaxStretch);
      outPhysics->windIntervalMin = getF("windIntervalMin", outPhysics->windIntervalMin);
      outPhysics->windIntervalMax = getF("windIntervalMax", outPhysics->windIntervalMax);
      outPhysics->windForceMin = getF("windForceMin", outPhysics->windForceMin);
      outPhysics->windForceMax = getF("windForceMax", outPhysics->windForceMax);
      outPhysics->windDuration = getF("windDuration", outPhysics->windDuration);
      outPhysics->windDirection = getF("windDirection", outPhysics->windDirection);
      outPhysics->windWavelength = getF("windWavelength", outPhysics->windWavelength);
      outPhysics->windFrequency = getF("windFrequency", outPhysics->windFrequency);
      outPhysics->windConstant = getF("windConstant", outPhysics->windConstant);
      outPhysics->windStrength = getF("windStrength", outPhysics->windStrength);
      outPhysics->windTurbulence = getF("windTurbulence", outPhysics->windTurbulence);
      // 声浪 (元数据中的声浪参数)
      outPhysics->airwaveActive = p.contains("airwaveActive") ? p["airwaveActive"].get<bool>() : false;
      outPhysics->airwaveVolume = getF("airwaveVolume", outPhysics->airwaveVolume);
      outPhysics->airwaveDuration = getF("airwaveDuration", outPhysics->airwaveDuration);
      outPhysics->airwaveWavelength = getF("airwaveWavelength", outPhysics->airwaveWavelength);
      outPhysics->airwaveFrequency = getF("airwaveFrequency", outPhysics->airwaveFrequency);
      outPhysics->airwaveBeatMult = getF("airwaveBeatMult", outPhysics->airwaveBeatMult);
      outPhysics->airwaveBassMult = getF("airwaveBassMult", outPhysics->airwaveBassMult);
      outPhysics->airwaveIdleMult = getF("airwaveIdleMult", outPhysics->airwaveIdleMult);
      outPhysics->airwaveDirection = getF("airwaveDirection", outPhysics->airwaveDirection);
      outPhysics->airwaveAeroDirection = getF("airwaveAeroDirection", outPhysics->airwaveAeroDirection);
      outPhysics->airwaveSoundField = p.value("airwaveSoundField", outPhysics->airwaveSoundField);
    }
  }

  // 独立airwave节(即使physics.active=false也可有声浪设置)
  if (root.contains("airwave") && outPhysics) {
    const auto &aw = root["airwave"];
    if (aw.is_object()) {
      outPhysics->airwaveActive = true;
      auto getF = [&](const char *key, float def) -> float {
        return aw.contains(key) ? aw[key].get<float>() : def;
      };
      outPhysics->airwaveVolume = getF("airwaveVolume", outPhysics->airwaveVolume);
      outPhysics->airwaveDuration = getF("airwaveDuration", outPhysics->airwaveDuration);
      outPhysics->airwaveWavelength = getF("airwaveWavelength", outPhysics->airwaveWavelength);
      outPhysics->airwaveFrequency = getF("airwaveFrequency", outPhysics->airwaveFrequency);
      outPhysics->airwaveBeatMult = getF("airwaveBeatMult", outPhysics->airwaveBeatMult);
      outPhysics->airwaveBassMult = getF("airwaveBassMult", outPhysics->airwaveBassMult);
      outPhysics->airwaveIdleMult = getF("airwaveIdleMult", outPhysics->airwaveIdleMult);
      outPhysics->airwaveDirection = getF("airwaveDirection", outPhysics->airwaveDirection);
      outPhysics->airwaveAeroDirection = getF("airwaveAeroDirection", outPhysics->airwaveAeroDirection);
      outPhysics->airwaveSoundField = aw.value("airwaveSoundField", outPhysics->airwaveSoundField);
    }
  }

  // 独立settings节 (阴影/背景音乐, 即使physics.active=false也可有)
  // 含隐藏/顶置 + 效果开关(#10838)
  if (root.contains("settings") && outPhysics) {
    const auto &st = root["settings"];
    if (st.is_object()) {
      outPhysics->settingsActive = true;
      outPhysics->shadow = st.value("shadow", true);
      outPhysics->bgmPath = st.value("bgmPath", std::string());
      outPhysics->bgmVolume = st.value("bgmVolume", 60);
      outPhysics->hidden = st.value("hidden", false);
      outPhysics->topmost = st.value("topmost", false);
      outPhysics->swActive = st.value("swActive", false);
      outPhysics->swCloth = st.value("swCloth", outPhysics->swCloth);
      outPhysics->swSb = st.value("swSb", outPhysics->swSb);
      outPhysics->swAirwave = st.value("swAirwave", outPhysics->swAirwave);
      outPhysics->swSoundField = st.value("swSoundField", outPhysics->swSoundField);
    }
  }

  // 粒子设置 (完整参数集, 向后兼容)
  if (root.contains("particle") && outParticle) {
    const auto &pj = root["particle"];
    if (pj.is_object()) {
      *outParticle = parseParticleSettingsFromJson(pj);
    }
  }


  return true;
}

// ============================================================================
// save → 数据只持久化到.fcc.json，不自动修改用户图片文件
// 用户可通过右键菜单"保存到文件元数据"主动写入图片元数据
// ============================================================================

void OverlayState::save(const std::string &imagePath) const {
  if (imagePath.empty())
    return;
  // 原则: fcc 不自动修改用户的原始图片/视频/音乐文件
  // 所有数据只持久化到 .fcc.json
  saveToJson(imagePath);
}

// ============================================================================
// saveToMetadata 鈥?将当前图片的 curves/physics/rotation 写入图片文件元数?
// 用于将数据"烙印"到图片文件中，在 .fcc.json 不可用时仍可加载
// ============================================================================

bool OverlayState::saveToMetadata(const std::string &imagePath) const {
  if (imagePath.empty())
    return false;

  // 内嵌封面路径无法写入文件元数据
  bool isEmbeddedKey = imagePath.find('#') != std::string::npos ||
                       imagePath.find("embedded://") == 0;
  if (isEmbeddedKey)
    return false;

  // .fcc文件 → (#3036) 元数据/历史持久化到容器内部条目(saveToJsonFccContainer:
  // ".fcc.json"图片参数/线框/粒子特效等 + ".fcc.history.json"撤销/重做历史)
  // (#3058) 显式烘焙: 内存overlay入队后同步等待落盘完成, 返回真实结果
  if (fcp::isFccPath(imagePath)) {
    if (!saveToJsonFccContainer(imagePath))
      return false;
    return fcp::flushFcpMetaWrites(5000, imagePath);
  }

  // 检查格式是否支?
  if (!image_meta::supportsMetadata(imagePath))
    return false;

  // 先保存到 .fcc_cache 拆分文件确保数据最新
  saveToJson(imagePath);

  // 读取当前图片数据 (排除undo/redo), 写入元数?
  json imgObj = loadImageJsonObj(imagePath);
  if (imgObj.empty()) {
    LOGD("[元数据] saveToMetadata: 无 %s 的配置数据\n", imagePath.c_str());
    return false;
  }

  // 提取当前图片的数? 排除undo/redo
  imgObj.erase("undo");
  imgObj.erase("redo");

  std::string jsonStr = imgObj.dump();
  bool ok = image_meta::writeMeta(imagePath, jsonStr);
  if (ok) {
    LOGI("[元数据] saveToMetadata 成功: %s (数据字段数=%d, JSON长度=%zu)\n",
             imagePath.c_str(), (int)imgObj.size(), jsonStr.size());
  } else {
    LOGW("[元数据] saveToMetadata 失败: %s\n", imagePath.c_str());
  }
  return ok;
}

// ============================================================================
// load → 元数据优先, .fcc.json回退
// ============================================================================

void OverlayState::load(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  // (#2345) sidecar分段打点: >8ms才打印(缓存命中即静默); 跨调用间隔含空档, 首行=启动路径
  const auto tL0 = std::chrono::steady_clock::now();
  auto lms = [&tL0](const char* what) {
    static std::chrono::steady_clock::time_point last = tL0;
    double d = std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - last).count();
    last = std::chrono::steady_clock::now();
    if (d > 8.0) LOGD("[启动细分] sidecar %s: +%.0fms\n", what, d);
  };
  undoStack.clear();
  redoStack.clear();
  historyPending = true; // (#2558) 历史懒加载: 首次undo/push时读.fcc.history.json

  // 检查是否为内嵌封面:
  //   overlay key含'#', 如 musicPath#CoverLabel 或 dir/#fcc.jpg
  //   或 embedded:// 协议路径, 如 embedded://fcc.jpg (无参数启动)
  bool isEmbedded = false;
  std::string embeddedLabel;
  {
    size_t pos = imagePath.find('#');
    if (pos != std::string::npos) {
      isEmbedded = true;
      embeddedLabel = imagePath.substr(pos + 1);
    }
    // embedded:// 协议路径 (无参数启动时的内嵌显示)
    static const std::string EMBEDDED_PROTO = "embedded://";
    if (!isEmbedded && imagePath.size() > EMBEDDED_PROTO.size() &&
        imagePath.compare(0, EMBEDDED_PROTO.size(), EMBEDDED_PROTO) == 0) {
      isEmbedded = true;
      embeddedLabel = imagePath.substr(EMBEDDED_PROTO.size());
    }
  }

  // 1a. 内嵌封面: 拆分文件优先(用户编辑), 内嵌元数据回退(出厂默认)
  if (isEmbedded) {
    // 先检查拆分文件是否有当前图片的数据（用户编辑过的数据存这里）
    // (#2558) history 文件存在也算用户编辑(ts 取自 .fcc.json, 拆分后其内
    // undo/redo 键消失)
    bool hasJsonData = false;
    int64_t jsonTs = 0;
    {
      json imgObj = loadImageJsonObj(imagePath);
      if (imgObj.is_object() && !imgObj.empty()) {
        hasJsonData = imgObj.contains("curves") || imgObj.contains("rotation") ||
                      imgObj.contains("physics") || imgObj.contains("undo") ||
                      imgObj.contains("redo") ||
                      historyFileExists(imagePath);
        if (hasJsonData && imgObj.contains("ts") && imgObj["ts"].is_number())
          jsonTs = imgObj["ts"].get<int64_t>();
      } else if (historyFileExists(imagePath)) {
        // .fcc.json 不存在/为空但 history 在(异常残留): 仍视为有编辑数据
        hasJsonData = true;
      }
    }

    // 读取内嵌封面元数据及其时间戳
    // 对于程序内置 fcc.jpg: 优先使用内置 .fcc.json 元数据(比 JPEG APP段更准确)
    // 对于其他封面(音乐内嵌): 从图片原始数据提取 APP 段元数据
    int64_t embeddedMetaTs = 0;
    std::string embeddedMeta;
    {
      if (embeddedLabel == "fcc.jpg") {
        size_t metaSize = fcc_embedded::metaSize();
        if (metaSize > 0) {
          // P7: 出厂内嵌元数据同样过 meta_version 迁移(与 APP2/tEXt 路径同口径)
          embeddedMeta = image_meta::migrateJsonString(
              std::string(fcc_embedded::metaData(), metaSize));
          json metaRoot;
          try { metaRoot = json::parse(embeddedMeta); } catch(...) { LOGW("[元数据] fcc.jpg出厂meta解析失败(ts按0)\n"); }
          if (metaRoot.is_object() && metaRoot.contains("ts") && metaRoot["ts"].is_number())
            embeddedMetaTs = metaRoot["ts"].get<int64_t>();
        }
      } else {
        // 音乐内嵌封面: 从图片原始字节读取 JPEG APP段/ PNG tEXt 元数据
        const uint8_t *data = nullptr;
        size_t size = 0;
        music_cover_meta::getRawData(&data, &size);
        if (data && size > 0) {
          // P7读收口: 内嵌元数据与sidecar同构迁移
          embeddedMeta =
              image_meta::migrateJsonString(image_meta::readMetaFromMemory(data, size));
          if (!embeddedMeta.empty()) {
            json metaRoot;
            try { metaRoot = json::parse(embeddedMeta); } catch(...) { LOGW("[元数据] 音乐内嵌封面meta解析失败(ts按0)\n"); }
            if (metaRoot.is_object() && metaRoot.contains("ts") && metaRoot["ts"].is_number())
              embeddedMetaTs = metaRoot["ts"].get<int64_t>();
          }
        }
      }
    }

    // 时间戳比较 jsonTs >= embeddedMetaTs → 使用 .fcc.json (向后兼容旧ts的老数据)
    if (hasJsonData && jsonTs >= embeddedMetaTs) {
      LOGD("[元数据] 内嵌封面'%s': 使用.fcc.json(用户编辑, jsonTs=%lld metaTs=%lld)\n",
               embeddedLabel.c_str(), (long long)jsonTs, (long long)embeddedMetaTs);
      loadFromJson(imagePath);
      return;
    }

    // .fcc.json 无数据或元数据更新 → 从内嵌元数据读取
    if (!embeddedMeta.empty() && embeddedMeta != "{}") {
      // (#2687) 内嵌元数据与出厂 sidecar 同构: "ripple"/"weather"独立节同样恢复
      // (旧此处只取 curves/physics/particles → 水波参数落回 defaultRippleSettings,
      //  lightDirStr=0.18 ≠ 出厂 0.09 → 水波亮度与无参数启动不同)
      json embRoot;
      try { embRoot = json::parse(embeddedMeta); } catch(...) { LOGW("[元数据] 内嵌封面embRoot解析失败(ripple/weather未恢复)\n"); }
      if (embRoot.is_object()) {
        if (embRoot.contains("ripple") && embRoot["ripple"].is_object())
          imageRipple[imagePath] = parseParticleSettingsFromJson(embRoot["ripple"]);
        if (embRoot.contains("weather") && embRoot["weather"].is_object())
          imageWeather[imagePath] = embRoot["weather"].dump();
      }
      int rotation = 0;
      bool hasRotation = false;
      bool loadedFlipH = false;
      std::vector<BezierCurve> curves;
      PhysicsParams loadedPhysics;
      ensurePhysicsDefaults();
      loadedPhysics = s_physicsDefaults;
      particles::ParticleSettings loadedParticle;
      std::vector<particles::ParticleSettings> loadedParticlesList;
      if (parseSingleImageMeta(embeddedMeta, rotation, hasRotation, curves, nullptr,
                               nullptr, &loadedPhysics, &loadedParticle,
                               &loadedFlipH)) {
        // 额外解析 particles 数组
        {
          json metaRoot;
          try { metaRoot = json::parse(embeddedMeta); } catch(...) { LOGW("[元数据] 内嵌封面particles数组解析失败\n"); }
          if (metaRoot.is_object() && metaRoot.contains("particles") && metaRoot["particles"].is_array()) {
            for (const auto &pj : metaRoot["particles"]) {
              if (!pj.is_object()) continue;
              loadedParticlesList.push_back(parseParticleSettingsFromJson(pj));
            }
          }
        }
        bool hasData = hasRotation || !curves.empty() ||
                       loadedPhysics.active || loadedPhysics.airwaveActive ||
                       loadedPhysics.settingsActive;
        if (loadedParticle.preset >= 0 || !loadedParticlesList.empty()) hasData = true;
        if (hasData) {
          LOGI("[元数据] 内嵌封面'%s': 从元数据加载成功 (curves=%zu particles=%zu)\n",
                   embeddedLabel.c_str(), curves.size(), loadedParticlesList.size());
          if (hasRotation && rotations) {
            (*rotations)[imagePath] = rotation;
            std::string rawKey = imagePath;
            for (auto &c : rawKey)
              if (c == '/')
                c = '\\';
            (*rotations)[rawKey] = rotation;
          }
          setFlipHFor(imagePath, loadedFlipH);
          if (!curves.empty()) {
            imageCurves[imagePath] = std::move(curves);
          }
          // (#2558) undo/redo 懒加载自 .fcc.history.json (historyPending 已置位,
          // 首次undo/push时恢复), 出图路径不再同步解析
          if (loadedPhysics.active || loadedPhysics.airwaveActive ||
              loadedPhysics.settingsActive)
            imagePhysics[imagePath] = loadedPhysics;
          // particle settings: prefer "particles" array, fallback single "particle"
          {
            std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
            if (!loadedParticlesList.empty())
              imageParticles[imagePath] = std::move(loadedParticlesList);
            else if (loadedParticle.preset >= 0)
              imageParticles[imagePath] = {loadedParticle};
          }
          return;
        }
      }
    }
    // 内嵌元数据也无数据 → 最后回退到拆分文件
    loadFromJson(imagePath);
    return;
  }

  // 1b. 普通文件: 尝试从图片元数据读取 (curves/rotation/physics/particles)
  //     undo/redo 不从元数据读取, 而是从拆分文件读取
  //     save() 只写拆分文件 → 若 json 已有该图 curves/physics, 优先于
  //     可能过期的文件内嵌元数据 (与内嵌封面路径一致)。
  //     时间戳比较: 新版本通过 ts 判断哪个数据源更新 (无 ts 视为老数据 ts=0)。
  bool jsonHasEdits = fccJsonHasOverlayEdits(imagePath);
  lms("sidecar#1 hasOverlayEdits(跨load空档含启动全程,非纯解析耗时)");   // (#2345) 打点: d=距上一打点墙钟, 3.9s级大值=两次load()之间隔了冷启动, 非JSON慢
  int64_t jsonTs = jsonHasEdits ? getImageTimestampFromFccJson(imagePath) : 0;
  lms("sidecar#2 getImageTimestamp(再解析同一文件)");   // (#2345) 打点

  // 先读取文件元数据 (一次读取 同时用于时间戳比较和数据解析)
  // .fcc文件读内嵌metadata.json(编辑器保存时自动嵌入的fcc.json数据)
  std::string meta;
  if (image_meta::supportsMetadata(imagePath))
    // P7读收口: 内嵌元数据读出即过迁移(与sidecar同构)
    meta = image_meta::migrateJsonString(image_meta::readMeta(imagePath));
  else {
    std::string ext = imagePath;
    auto dotPos = ext.find_last_of('.');
    if (dotPos != std::string::npos) {
      ext = ext.substr(dotPos);
      for (auto &c : ext) c = (char)tolower((unsigned char)c);
      if (ext == ".fcc")
        meta = image_meta::migrateJsonString(fcp::loadFcpMetadata(imagePath));   // ZIP轻量?零像素解? P7读收口
    }
  }
  lms("readMeta(图片内嵌元数据)");   // (#2345) 打点

  // 从元数据中提取时间戳
  int64_t metaTs = 0;
  if (!meta.empty()) {
    json metaPeekRoot;
    try { metaPeekRoot = json::parse(meta); } catch(...) { LOGW("[元数据] 文件meta时间戳解析失败(metaTs按0)\n"); }
    if (metaPeekRoot.is_object() && metaPeekRoot.contains("ts") &&
        metaPeekRoot["ts"].is_number())
      metaTs = metaPeekRoot["ts"].get<int64_t>();
  }
  lms("meta json::parse(时间戳比较)");   // (#2345) 打点

  // 时间戳比较: 拆分文件更新或相等 → 使用拆分文件 (保持向后兼容)
  if (jsonHasEdits && jsonTs >= metaTs) {
    LOGD("[元数据] '%s': 使用拆分文件(优先于图片元数据, jsonTs=%lld metaTs=%lld)\n",
             getFilename(imagePath).c_str(), (long long)jsonTs, (long long)metaTs);
    loadFromJson(imagePath);
    lms("loadFromJson(第3次解析+全目录扫描)");   // (#2345) 打点
    return;
  }
  if (!meta.empty()) {
      int rotation = 0;
      bool hasRotation = false;
      bool loadedFlipH = false;
      std::vector<BezierCurve> curves;
      std::vector<std::vector<BezierCurve>> undoHist, redoHist; // 元数据内嵌undo/redo
      PhysicsParams loadedPhysics;
      // 额外: 从元数据解析 particles 数组
      std::vector<particles::ParticleSettings> loadedParticlesList;
      ensurePhysicsDefaults();
      loadedPhysics = s_physicsDefaults;
      particles::ParticleSettings loadedParticle;
      if (parseSingleImageMeta(meta, rotation, hasRotation, curves, &undoHist,
                               &redoHist, &loadedPhysics, &loadedParticle,
                               &loadedFlipH)) {
        // 元数据根JSON解析一次 (particles数组/ripple/weather节共用)
        json metaRoot;
        try { metaRoot = json::parse(meta); } catch(...) { LOGW("[元数据] 文件meta根JSON解析失败\n"); }
        const bool metaRootOk = metaRoot.is_object();
        // 额外: 解析元数据中的 "particles" 数组 (多slot完整粒子列表)
        if (metaRootOk && metaRoot.contains("particles") && metaRoot["particles"].is_array()) {
          for (const auto &pj : metaRoot["particles"]) {
            if (!pj.is_object()) continue;
            loadedParticlesList.push_back(parseParticleSettingsFromJson(pj));
          }
        }
        // (#3419) 普通文件元数据路径恢复 ripple/weather 独立节 — 此前仅内嵌封面
        // 路径(#2687)恢复, 普通图"保存到文件元数据"后删.fcc_cache → 海洋/水波参数丢失回退默认
        const bool hasWeatherSec = metaRootOk && metaRoot.contains("weather") &&
                                   metaRoot["weather"].is_object();
        const bool hasRippleSec = metaRootOk && metaRoot.contains("ripple") &&
                                  metaRoot["ripple"].is_object();
        // 元数据为空（如 {}）说明数据已迁移到.fcc.json
        bool hasData = hasRotation || !curves.empty() || !undoHist.empty() ||
                       !redoHist.empty() || loadedPhysics.active ||
                       loadedPhysics.airwaveActive || loadedPhysics.settingsActive;
        if (loadedParticle.preset >= 0 || !loadedParticlesList.empty()) hasData = true;
        if (hasWeatherSec || hasRippleSec) hasData = true;
        if (hasData) {
          if (hasRotation && rotations) {
            (*rotations)[imagePath] = rotation;
            std::string rawKey = imagePath;
            for (auto &c : rawKey)
              if (c == '/')
                c = '\\';
            (*rotations)[rawKey] = rotation;
          }
          setFlipHFor(imagePath, loadedFlipH);
          if (!curves.empty() || loadedPhysics.active || loadedPhysics.airwaveActive) {
            // 元数据有 curves/physics/airwave → 使用元数据，从.fcc.json 补充 undo/redo
            if (!curves.empty())
              imageCurves[imagePath] = std::move(curves);
            if (loadedPhysics.active || loadedPhysics.airwaveActive ||
                loadedPhysics.settingsActive)
              imagePhysics[imagePath] = loadedPhysics;
            // 粒子设置: 元数据中的particles数组优先, 其次单particle对象
            {
              std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
              if (!loadedParticlesList.empty())
                imageParticles[imagePath] = std::move(loadedParticlesList);
              else if (loadedParticle.preset >= 0)
                imageParticles[imagePath] = {loadedParticle};
            }
            // (#2558) undo/redo 懒加载自 .fcc.history.json(historyPending 已
            // 置位, 首次undo/push时恢复), 不再同步解析
            // 拆分文件中的particles设置优先(用户最新编辑)
            {
              json imgObj = loadImageJsonObj(imagePath);
              if (imgObj.is_object() && !imgObj.empty()) {
                // 新格式 "particles"数组 (支持多slot)
                if (imgObj.contains("particles") && imgObj["particles"].is_array()) {
                  std::vector<particles::ParticleSettings> vec;
                  for (const auto &pj : imgObj["particles"])
                    if (pj.is_object()) vec.push_back(parseParticleSettingsFromJson(pj));
                  if (!vec.empty()) {
                    std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
                    imageParticles[imagePath] = std::move(vec);
                  }
                }
                // 旧格式 "particle"单对象(向后兼容)
                else if (imgObj.contains("particle") && imgObj["particle"].is_object()) {
                  std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
                  imageParticles[imagePath] = {parseParticleSettingsFromJson(imgObj["particle"])};
                }
              }
            }
          } else {
            // 元数据只有 rotation → curves/physics/undo/redo 都在拆分文件
            // loadFromJson 加载全部; undo/redo 懒加载自 history 文件
            loadFromJson(imagePath);
          }

          // (#3419) 从元数据恢复 ripple/weather 独立节 (键正斜杠规范化, 同
          // loadFromJson fullImgPath / weatherLoadFromOverlay 查询键)。置于
          // loadFromJson 之后: 元数据 ts 更新, 应覆盖较旧的拆分文件值
          if (hasRippleSec) {
            std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
            imageRipple[imagePath] = parseParticleSettingsFromJson(metaRoot["ripple"]);
          }
          if (hasWeatherSec) {
            std::string wKey = imagePath;
            for (auto &c : wKey)
              if (c == '\\')
                c = '/';
            imageWeather[wKey] = metaRoot["weather"].dump();
          }

          // 迁移: 如果元数据中有 undo/redo, 转移到独立 history 文件
          // (不修改图片文件; 磁盘 history 数据优先 — 先懒加载恢复再判空)
          if (!undoHist.empty() || !redoHist.empty()) {
            LOGI("[元数据] 检测到旧版 undo/redo, 正在迁移到history文件\n");
            ensureHistoryLoaded(); // (#2558) 磁盘历史优先(同旧语义: 拆分文件优先)
            // 如果拆分文件没有数据, 使用元数据中的 undo/redo
            // 纯曲线数组快照 → 转换为仅曲线条目 hasParticles=false
            // 载入截断至最近 MAX_PERSIST_UNDO 条(与持久化上限一致)
            if (undoStack.empty() && !undoHist.empty()) {
              size_t uStart = undoHist.size() > MAX_PERSIST_UNDO
                                  ? undoHist.size() - MAX_PERSIST_UNDO : 0;
              for (size_t i = uStart; i < undoHist.size(); ++i)
                undoStack.push_back(
                    OverlaySnapshot{std::move(undoHist[i]), {}, false});
              undoHist.clear();
              historyDirty = true; // (#2558) 栈变化 → save时写history
            }
            if (redoStack.empty() && !redoHist.empty()) {
              size_t rStart = redoHist.size() > MAX_PERSIST_UNDO
                                  ? redoHist.size() - MAX_PERSIST_UNDO : 0;
              for (size_t i = rStart; i < redoHist.size(); ++i)
                redoStack.push_back(
                    OverlaySnapshot{std::move(redoHist[i]), {}, false});
              redoHist.clear();
              historyDirty = true;
            }
            // 持久化 undo/redo 到 history 文件(不修改图片文件)
            saveToJson(imagePath);
          }

          return;
        }
        // 元数据无数据，继续尝试拆分文件
      }
    }

  // 2. 回退到拆分文?
  loadFromJson(imagePath);
}

// ============================================================================
// 坐标转换
// ============================================================================

ImVec2 normalizedToScreen(const ImVec2 &npos, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg,
                          bool flipH) {
  float lx = (npos.x - 0.5f) * dispW;
  float ly = (npos.y - 0.5f) * dispH;
  float rad = rotationDeg * 3.14159265358979f / 180.0f;
  float rc = cosf(rad), rs = sinf(rad);
  float rx = rc * lx - rs * ly;
  float ry = rs * lx + rc * ly;
  float outX = centerX + rx;
  // 翻转渲染完成的FB(镜像轴=图像中心, 同旋转绕中心语义) —
  // 曲线在ImGui层(翻转后)绘制, 需对最终屏幕坐标做同一镜像以贴合内容
  if (flipH)
    outX = 2.0f * centerX - outX;
  return ImVec2(outX, centerY + ry);
}

ImVec2 screenToNormalized(const ImVec2 &spos, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg,
                          bool flipH) {
  // FB镜像的逆 — 先把屏幕坐标按图像中心镜像回未翻转渲染空间
  float sx = flipH ? (2.0f * centerX - spos.x) : spos.x;
  float dx = sx - centerX;
  float dy = spos.y - centerY;
  float rad = rotationDeg * 3.14159265358979f / 180.0f;
  float rc = cosf(rad), rs = sinf(rad);
  float lx = rc * dx + rs * dy;
  float ly = -rs * dx + rc * dy;
  float nx = lx / dispW + 0.5f;
  float ny = ly / dispH + 0.5f;
  return ImVec2(nx, ny);
}

// ============================================================================
// 天际线 (#2131) — 浅蓝横线, 线框编辑模式且有天空线框时显示
// (#10446 风主令: 无天空线框不显示 — 水面线框单独存在也不显示)
// ============================================================================
namespace editor {
bool isEditorActive(); // photo_editor/editor.h (前置声明避免头依赖)
}

bool skyLineSegmentScreen(ImVec2 &a, ImVec2 &b, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg,
                          bool flipH) {
  if (!hasSkySurfaceCurves())
    return false;
  float hv = weather::state().horizonV; // 平滑生效值 (手动/自动解析)
  a = normalizedToScreen(ImVec2(0.0f, hv), centerX, centerY, dispW, dispH,
                         rotationDeg, flipH);
  b = normalizedToScreen(ImVec2(1.0f, hv), centerX, centerY, dispW, dispH,
                         rotationDeg, flipH);
  return true;
}

// ============================================================================
// 曲线拟合
// ============================================================================

std::vector<ImVec2> fitAnchors(const std::vector<ImVec2> &path,
                               int numAnchors) {
  if (path.size() < 3 || numAnchors < 3)
    return {};
  int N = (int)path.size();

  std::vector<float> cumLen(N + 1, 0);
  for (int i = 1; i < N; i++) {
    float dx = path[i].x - path[i - 1].x;
    float dy = path[i].y - path[i - 1].y;
    cumLen[i] = cumLen[i - 1] + sqrtf(dx * dx + dy * dy);
  }
  float dx0 = path[0].x - path[N - 1].x;
  float dy0 = path[0].y - path[N - 1].y;
  cumLen[N] = cumLen[N - 1] + sqrtf(dx0 * dx0 + dy0 * dy0);
  float totalLen = cumLen[N];
  if (totalLen < 1e-6f)
    return {};

  std::vector<ImVec2> anchors;
  anchors.reserve(numAnchors);
  for (int i = 0; i < numAnchors; i++) {
    float targetDist = (float)i / (float)numAnchors * totalLen;
    int lo = 0, hi = N;
    while (lo < hi - 1) {
      int mid = (lo + hi) / 2;
      if (cumLen[mid] <= targetDist)
        lo = mid;
      else
        hi = mid;
    }
    float segLen = cumLen[hi] - cumLen[lo];
    float t = segLen > 1e-6f ? (targetDist - cumLen[lo]) / segLen : 0;
    int nextIdx = hi % N;
    ImVec2 p(path[lo].x + t * (path[nextIdx].x - path[lo].x),
             path[lo].y + t * (path[nextIdx].y - path[lo].y));
    anchors.push_back(p);
  }
  return anchors;
}

// ============================================================================
// 手绘复杂曲线精确拟合 — 拐点计数 + 最少控制点贝塞尔拟合
// ============================================================================

int curveInflectionCount(const std::vector<ImVec2> &pathPx) {
  if (pathPx.size() < 8)
    return 0;
  // 1. 64点闭环弧长均匀重采样 — 消除鼠标抖动与采样间距不均
  std::vector<ImVec2> rs = fitAnchors(pathPx, 64);
  int n = (int)rs.size();
  if (n < 8)
    return 0;
  // 2. 逐点有符号转角(闭环) — 正=一侧弯, 负=另一侧弯(凹凸性)
  std::vector<float> ang((size_t)n, 0.0f);
  for (int i = 0; i < n; i++) {
    const ImVec2 &prev = rs[(i - 1 + n) % n];
    const ImVec2 &cur = rs[i];
    const ImVec2 &next = rs[(i + 1) % n];
    float d1x = cur.x - prev.x, d1y = cur.y - prev.y;
    float d2x = next.x - cur.x, d2y = next.y - cur.y;
    float l1 = std::sqrt(d1x * d1x + d1y * d1y);
    float l2 = std::sqrt(d2x * d2x + d2y * d2y);
    if (l1 < 1e-9f || l2 < 1e-9f)
      continue;
    float cross = d1x * d2y - d1y * d2x;
    float dot = d1x * d2x + d1y * d2y;
    ang[(size_t)i] = atan2f(cross, dot); // (-pi, pi]
  }
  // 3. 噪声门限(1.5°): 平直段/抖动置0, 统计剩余角度序列的符号翻转次数
  const float kNoiseRad = 1.5f * 3.14159265358979f / 180.0f;
  int infl = 0;
  int lastSign = 0; // -1/0/+1
  for (int i = 0; i < n; i++) {
    int s = ang[(size_t)i] > kNoiseRad ? 1 : (ang[(size_t)i] < -kNoiseRad ? -1 : 0);
    if (s == 0)
      continue;
    if (lastSign != 0 && s != lastSign)
      infl++;
    lastSign = s;
  }
  return infl;
}

std::vector<ImVec2>
fitFreehandAnchorsPrecise(const std::vector<ImVec2> &pathPx, float epsPx,
                          int maxAnchors, bool structureCorners) {
  int n = (int)pathPx.size();
  if (n < 3 || epsPx <= 0.0f || maxAnchors < 3)
    return {};
  // 包围盒4极值点中最远点对 → 分割闭合环为两条开放链分别RDP
  // (开放RDP强制保留链端点; 任意闭合环必须拆链才能保证最少+精确)
  int aMinX = 0, aMaxX = 0, aMinY = 0, aMaxY = 0;
  float minX = pathPx[0].x, maxX = minX, minY = pathPx[0].y, maxY = minY;
  for (int i = 0; i < n; i++) {
    const ImVec2 &p = pathPx[(size_t)i];
    if (p.x < minX) { minX = p.x; aMinX = i; }
    if (p.x > maxX) { maxX = p.x; aMaxX = i; }
    if (p.y < minY) { minY = p.y; aMinY = i; }
    if (p.y > maxY) { maxY = p.y; aMaxY = i; }
  }
  const int cand[4] = {aMinX, aMaxX, aMinY, aMaxY};
  int i0 = aMinX, i1 = aMaxX;
  float bestD2 = -1.0f;
  for (int pp = 0; pp < 4; pp++)
    for (int qq = pp + 1; qq < 4; qq++) {
      float dx = pathPx[(size_t)cand[pp]].x - pathPx[(size_t)cand[qq]].x;
      float dy = pathPx[(size_t)cand[pp]].y - pathPx[(size_t)cand[qq]].y;
      float d2 = dx * dx + dy * dy;
      if (d2 > bestD2) {
        bestD2 = d2;
        i0 = cand[pp];
        i1 = cand[qq];
      }
    }
  std::vector<ImVec2> segA, segB;
  segA.reserve((size_t)n);
  segB.reserve((size_t)n);
  for (int i = i0;; i = (i + 1) % n) {
    segA.push_back(pathPx[(size_t)i]);
    if (i == i1)
      break;
  }
  for (int i = i1;; i = (i + 1) % n) {
    segB.push_back(pathPx[(size_t)i]);
    if (i == i0)
      break;
  }
  auto collectAnchors = [&](float eps) -> std::vector<ImVec2> {
    std::vector<bool> kA, kB;
    if (!curveRdpSimplify(segA, eps, kA))
      kA.assign(segA.size(), true);
    if (!curveRdpSimplify(segB, eps, kB))
      kB.assign(segB.size(), true);
    std::vector<ImVec2> anchors;
    anchors.reserve(kA.size() + kB.size());
    // 合并: 段A(去尾) + 段B(去尾) → 闭合锚点环
    for (size_t i = 0; i + 1 < segA.size(); i++)
      if (kA[i])
        anchors.push_back(segA[i]);
    for (size_t i = 0; i + 1 < segB.size(); i++)
      if (kB[i])
        anchors.push_back(segB[i]);
    return anchors;
  };
  float eps = epsPx;
  std::vector<ImVec2> anchors = collectAnchors(eps);
  // 硬上限(≤256): eps×1.35 迭代重简化直至达标 — RDP eps 单调递增
  // 保证收敛, 精度逐级让位于控制点预算
  while ((int)anchors.size() > maxAnchors) {
    eps *= 1.35f;
    anchors = collectAnchors(eps);
  }
  // 相邻重复点去除(<1px) — 禁止无意义重复控制点
  {
    std::vector<ImVec2> dedup;
    dedup.reserve(anchors.size());
    for (auto &p : anchors) {
      if (!dedup.empty()) {
        float dx = p.x - dedup.back().x, dy = p.y - dedup.back().y;
        if (dx * dx + dy * dy < 1.0f)
          continue; // <1px 视为重复
      }
      dedup.push_back(p);
    }
    while (dedup.size() >= 2) {
      float dx = dedup.front().x - dedup.back().x;
      float dy = dedup.front().y - dedup.back().y;
      if (dx * dx + dy * dy < 1.0f)
        dedup.pop_back(); // 首尾相邻重复
      else
        break;
    }
    anchors = std::move(dedup);
  }
  if ((int)anchors.size() < 3)
    return {};
  // CR拐角结构化(贝塞尔特性精确表达): 尖角(转角≥60°且两邻边≥6px)→
  // [入,角,角,出] 4锚结构, centripetal CR 下直边/尖角零偏差; 平缓点保留
  // 单点; 直边零中间点(4共线CR点严格保直) → 控制点无冗余。
  // minRounding=eps: 偏差驱动 — 圆角偏差≤容差的自然轮廓小弯保留单锚
  // (免C×2重复控制点); maxExpand 预算 = 上限-当前, 预算内全部尖角结构化
  // (结构化角数≤budget/3, 数学保证输出≤maxAnchors)。
  // (#14061-2) structureCorners=false: 手绘圆润闭合曲线(圆等)不做尖角
  // 结构化 — 尖角4锚直化会把小圆变成直边多边形; 纯RDP+CR平滑即可。
  if (structureCorners) {
    int budget = maxAnchors - (int)anchors.size();
    int maxExpand = budget > 0 ? budget / 3 : 0;
    anchors = crCornerStructureAnchors(anchors, 60.0f, 6.0f, maxExpand, eps);
  }
  return anchors;
}

// (#2820/#14009-7) 非闭合曲线(Alt画线)开放路径精确拟合:
// RDP直接简化开放折线 — 端点必然保留(首=按下点/尾=抬起点, 调用方保证传入
// 精确端点); 内部相邻<1px去重(端点永不删除, 无闭环首尾合并); eps×1.35预算
// 升压; CR尖角结构化(open语义: 首尾锚点不参与)。
std::vector<ImVec2>
fitOpenPathAnchorsPrecise(const std::vector<ImVec2> &pathPx, float epsPx,
                          int maxAnchors) {
  int n = (int)pathPx.size();
  if (n < 2 || epsPx <= 0.0f || maxAnchors < 2)
    return {};
  auto collectAnchors = [&](float eps) -> std::vector<ImVec2> {
    std::vector<bool> keep;
    std::vector<ImVec2> anchors;
    if (curveRdpSimplify(pathPx, eps, keep)) {
      anchors.reserve(n);
      for (int i = 0; i < n; i++)
        if (keep[i])
          anchors.push_back(pathPx[i]);
    } else {
      anchors = pathPx;   // 点数过少(<3): RDP不适用, 原样返回(端点天然保留)
    }
    // 内部相邻<1px去重 — 端点(首/尾)永不删除(严格=按下点/抬起点)
    if ((int)anchors.size() > 2) {
      std::vector<ImVec2> dedup;
      dedup.reserve(anchors.size());
      dedup.push_back(anchors.front());
      for (size_t i = 1; i + 1 < anchors.size(); i++) {
        float dx = anchors[i].x - dedup.back().x;
        float dy = anchors[i].y - dedup.back().y;
        if (dx * dx + dy * dy < 1.0f)
          continue;   // <1px 视为重复
        dedup.push_back(anchors[i]);
      }
      dedup.push_back(anchors.back());
      anchors = std::move(dedup);
    }
    return anchors;
  };
  float eps = epsPx;
  std::vector<ImVec2> anchors = collectAnchors(eps);
  // 预算升压(同闭合拟合): eps×1.35迭代重简化直至达标, RDP eps单调收敛
  while ((int)anchors.size() > maxAnchors) {
    eps *= 1.35f;
    std::vector<ImVec2> next = collectAnchors(eps);
    if (next.size() >= anchors.size())
      break;   // 已收敛(仅剩端点): 截断保护
    anchors = std::move(next);
  }
  if ((int)anchors.size() > maxAnchors) {
    // 兜底截断: 均匀抽稀内部点, 首尾端点严格保留
    std::vector<ImVec2> thin;
    thin.reserve((size_t)maxAnchors);
    thin.push_back(anchors.front());
    int inner = (int)anchors.size() - 2;
    for (int k = 1; k < maxAnchors - 1; k++)
      thin.push_back(anchors[1 + (int)((long long)inner * k / (maxAnchors - 1))]);
    thin.push_back(anchors.back());
    anchors = std::move(thin);
  }
  if ((int)anchors.size() < 2)
    return {};
  // CR尖角结构化(开放语义): 预算内全部结构化
  {
    int budget = maxAnchors - (int)anchors.size();
    int maxExpand = budget > 0 ? budget / 3 : 0;
    anchors = crCornerStructureAnchors(anchors, 60.0f, 6.0f, maxExpand, eps, true);
  }
  return anchors;
}

// ============================================================================
// 自动匹配轮廓 — Ramer-Douglas-Peucker 简化 (供 curveAutoFitContour)
// keep标记保留点(开放路径, 调用方负责闭合)
// ============================================================================
bool curveRdpSimplify(const std::vector<ImVec2> &pts, float epsilon,
                      std::vector<bool> &keep) {
  int n = (int)pts.size();
  if (n < 3)
    return false;
  keep.assign(n, false);
  keep[0] = keep[n - 1] = true;
  std::vector<std::pair<int, int>> stack;
  stack.push_back({0, n - 1});
  while (!stack.empty()) {
    auto [s, e] = stack.back();
    stack.pop_back();
    if (e - s < 2)
      continue;
    float dx = pts[e].x - pts[s].x, dy = pts[e].y - pts[s].y;
    float segLen = std::sqrt(dx * dx + dy * dy);
    float maxDist = 0;
    int maxIdx = s;
    for (int i = s + 1; i < e; i++) {
      float px = pts[i].x - pts[s].x, py = pts[i].y - pts[s].y;
      float d = segLen < 1e-6f
                    ? std::sqrt(px * px + py * py)
                    : std::fabs(px * dy - py * dx) / segLen;
      if (d > maxDist) {
        maxDist = d;
        maxIdx = i;
      }
    }
    if (maxDist > epsilon) {
      keep[maxIdx] = true;
      stack.push_back({s, maxIdx});
      stack.push_back({maxIdx, e});
    }
  }
  return true;
}


// ============================================================================
// CR corner structuring — fewest anchors while
// staying exact. A sharp corner (turn angle >= cornerDeg) is expanded into the
// 4-anchor structure [inPoint, corner, corner, outPoint] (same rule as
// rectCornerBezierAnchors: in/out points at 0.25x the shorter adjacent edge).
// Under centripetal Catmull-Rom the in-segment tangent is exactly along the
// incoming edge and the out-segment along the outgoing edge -> zero deviation
// on straight edges and corners. Gentle points are kept as-is (RDP already
// yields the minimal anchor set at the precision tolerance). Straight edges
// get ZERO middle anchors (4 collinear CR points reproduce the line exactly),
// so lines/simple arcs do not accumulate redundant control points.
// minRounding>0: 偏差驱动判据 — 不结构化时CR圆角偏差估算
// d = min(lin,lout)/4 * sin(转角/2), 仅 d>minRounding 的角才值得4锚展开
// (矩形级真直角 d≈数十px ✓; 自然轮廓噪声小弯 d≈1~2px<容差 → 单锚,
// 消除C×2字面重复控制点与入/出点聚集)。0=旧语义(角度判据全结构化)。
// ============================================================================
std::vector<ImVec2>
crCornerStructureAnchors(const std::vector<ImVec2> &anchors,
                          float cornerDeg, float minEdge, int maxExpand,
                          float minRounding, bool open) {
  const int n = (int)anchors.size();
  if (n < 3)
    return anchors;
  const float cosThresh = std::cos(cornerDeg * 3.14159265358979f / 180.0f);
  auto vlen = [](const ImVec2 &v) {
    return std::sqrt(v.x * v.x + v.y * v.y);
  };
  // 邻居索引: open=开放路径(首尾无环绕邻居, 端点邻边长0→自然跳过角点结构化),
  // 否则=闭合环(模索引环绕)
  auto prevOf = [&](int i) { return open ? (i > 0 ? i - 1 : 0) : (i - 1 + n) % n; };
  auto nextOf = [&](int i) { return open ? (i + 1 < n ? i + 1 : n - 1) : (i + 1) % n; };
  auto roundingOf = [&](float lin, float lout, float cosA) {
    // 不结构化时CR过角点的圆角偏差(对称边情形精确, 其余保守):
    // 相邻两段各 (len/8)*sin(转角/2) → 合计 min边/4 * sin(转角/2)
    float turn = std::acos(std::clamp(cosA, -1.0f, 1.0f));
    return 0.25f * std::min(lin, lout) * std::sin(turn * 0.5f);
  };
  // maxExpand>=0 时为角结构化预算 — 仅展开最尖锐的 maxExpand 个角
  // (每个角膨胀+3锚点), 总数≤硬上限下保留视觉最关键硬角; -1=全部结构化
  std::vector<std::pair<float, int>> sharp;
  if (maxExpand >= 0) {
    for (int i = 0; i < n; i++) {
      const ImVec2 &prev = anchors[prevOf(i)];
      const ImVec2 &c = anchors[i];
      const ImVec2 &next = anchors[nextOf(i)];
      const float dinx = c.x - prev.x, diny = c.y - prev.y;
      const float doutx = next.x - c.x, douty = next.y - c.y;
      const float lin = vlen({dinx, diny});
      const float lout = vlen({doutx, douty});
      if (lin < minEdge || lout < minEdge)
        continue;
      const float cosA = (dinx * doutx + diny * douty) / (lin * lout);
      if (cosA > cosThresh)
        continue;
      if (minRounding > 0.0f &&
          roundingOf(lin, lout, cosA) <= minRounding)
        continue; // 圆角偏差在容差内: 单锚即可, 免重复控制点
      sharp.push_back({cosA, i});
    }
    std::sort(sharp.begin(), sharp.end());
    if ((int)sharp.size() > maxExpand)
      sharp.resize((size_t)std::max(maxExpand, 0));
  }
  auto isSharpAllowed = [&](int i) {
    for (auto &s : sharp)
      if (s.second == i)
        return true;
    return false;
  };
  std::vector<ImVec2> out;
  out.reserve((size_t)n * 2);
  for (int i = 0; i < n; i++) {
    const ImVec2 &prev = anchors[prevOf(i)];
    const ImVec2 &c = anchors[i];
    const ImVec2 &next = anchors[nextOf(i)];
    const float dinx = c.x - prev.x, diny = c.y - prev.y;
    const float doutx = next.x - c.x, douty = next.y - c.y;
    const float lin = vlen({dinx, diny});
    const float lout = vlen({doutx, douty});
    // Degenerate (zero-length edge) or tiny-feature spike (either adjacent
    // edge below minEdge): CR 4x inflation not worth it on natural-contour
    // noise corners — keep as gentle point.
    if (lin < minEdge || lout < minEdge) {
      out.push_back(c);
      continue;
    }
    const float cosA =
        (dinx * doutx + diny * douty) / (lin * lout);
    if (cosA > cosThresh) { // turn angle < cornerDeg: gentle point, keep
      out.push_back(c);
      continue;
    }
    if (minRounding > 0.0f &&
        roundingOf(lin, lout, cosA) <= minRounding) {
      out.push_back(c); // 圆角偏差≤容差: 单锚即可, 免重复控制点
      continue;
    }
    if (maxExpand >= 0 && !isSharpAllowed(i)) {
      out.push_back(c); // 超预算: 保持单锚点(CR轻微圆角, 偏差有界)
      continue;
    }
    // Sharp corner -> [A, C, C, B]; A/B at 0.25x the shorter adjacent edge
    // (never reaches the neighboring corner, never crosses).
    const float d = 0.25f * std::min(lin, lout);
    out.push_back({c.x - dinx / lin * d, c.y - diny / lin * d}); // in-point
    out.push_back(c);                                            // corner x2
    out.push_back(c);
    out.push_back({c.x + doutx / lout * d, c.y + douty / lout * d}); // out
  }
  return out;
}

// ============================================================================
// 自动匹配轮廓 — 魔术棒式轮廓匹配 (纯GPU: D3D11 Compute 多点并发)
// ============================================================================
// 管线 (像素级工作全部在GPU上, 详见 contour_fit_gpu.cpp):
//   1. 线框→像素多边形 (矩形4角升级贝塞尔角点后CR采样; 曲线Catmull-Rom采样)
//   2. GPU: 线框弧长均匀取N点(8~128, 与粒度成反比)作魔术棒种子并发容差生长
//      → 匹配像素并集 = 环绕线框的环 → 外扩=环外侧边界 / 收缩=环内侧边界
//      → Moore有序闭环 (失败: GPU不可用/匹配溢出图像边界/边界退化)
//   3. 平滑(3点滑动×2) → RDP简化(粒度×2 CR补偿) → 相邻<1px去重 →
//      尖角4锚精确结构化(贝塞尔特性: centripetal CR下直边零偏差+尖角零偏差
//      → 直边0中间锚点, 控制点最少无冗余) → 锚点预算升压(超256时eps×1.35
//      重简化, 精度让位于预算) → 硬上限256
//   4. 归一化输出: 继承inverted/physics/objectKind; 矩形→曲线(isRect=false)
// snapRatio = 线框弧长采样点落入结果环内比例 (0~1)
// 性能: 像素级匹配/泛洪/羽化全GPU, 滑块拖动即时刷新
bool curveAutoFitContour(const BezierCurve &inCurve, BezierCurve &outCurve,
                         const uint8_t *rgba, int W, int H,
                         const ContourFitParams &params, float *snapRatio) {
  if (snapRatio)
    *snapRatio = 0;
  if (!rgba || W <= 8 || H <= 8)
    return false;
  if (inCurve.anchors.size() < 3)
    return false;

  // 阶段耗时剖析 (FCC_FIT_PROF=1 时输出stderr, 生产零开销)
  auto profT0 = std::chrono::steady_clock::now();
  auto profStage = [&](const char *name) {
    if (!g_contourFitProf)
      return;
    auto t1 = std::chrono::steady_clock::now();
    fprintf(stderr, "[fit-prof %dx%d] %-9s %7.2fms\n", W, H, name,
            std::chrono::duration<double, std::milli>(t1 - profT0).count());
    profT0 = t1;
  };

  // ---- 1. 线框 → 像素多边形 ------------------------------------------
  std::vector<ImVec2> poly;
  {
    std::vector<ImVec2> pixelAnchors;
    pixelAnchors.reserve(inCurve.anchors.size());
    for (auto &a : inCurve.anchors)
      pixelAnchors.push_back(ImVec2(a.x * (float)W, a.y * (float)H));
    // isRect: sampleClosedCurve 内部升级贝塞尔角点后 CR 采样(直边零偏差);
    // 曲线: Catmull-Rom 24段/弧
    poly = sampleClosedCurve(pixelAnchors, 24, inCurve.isRect);
    // 去除退化重复点 (含首尾闭合重复)
    std::vector<ImVec2> cleaned;
    cleaned.reserve(poly.size());
    for (auto &p : poly) {
      if (!cleaned.empty()) {
        ImVec2 &q = cleaned.back();
        if (std::fabs(p.x - q.x) < 1e-4f && std::fabs(p.y - q.y) < 1e-4f)
          continue;
      }
      cleaned.push_back(p);
    }
    if (cleaned.size() >= 2) {
      ImVec2 &f = cleaned.front();
      ImVec2 &b = cleaned.back();
      if (std::fabs(f.x - b.x) < 1e-4f && std::fabs(f.y - b.y) < 1e-4f)
        cleaned.pop_back();
    }
    poly = std::move(cleaned);
    if (poly.size() < 3)
      return false;
  }
  profStage("1-poly");

  // ---- 2. GPU: N点并发魔术棒 → 环边界(外扩/收缩) ----------------------
  contourGpu::Params gp;
  gp.tolerance = params.tolerance;
  gp.feather = params.feather;
  gp.precision = params.precision;
  gp.mode = params.mode;
  gp.hueWeight = params.hueWeight;
  gp.satWeight = params.satWeight;
  gp.valWeight = params.valWeight;
  gp.semantic = params.semantic; // #2272 语义识别透传
  std::vector<ImVec2> boundary;
  float ratio = 0;
  if (!contourGpu::fitContourGpu(poly, rgba, W, H, gp, boundary, &ratio)) {
    // #2272 语义匹配失败 → 非语义颜色匹配兜底(线框颜色连通环):
    // 混合场景(黄昏河面倒影+树丛的草地线框)先验无法认可时仍出结果
    if (gp.semantic != 0) {
      gp.semantic = 0;
      if (!contourGpu::fitContourGpu(poly, rgba, W, H, gp, boundary, &ratio)) {
        if (fcc::envGet("FCC_FIT_REJECT"))
          fprintf(stderr, "[fit-reject] gpu-fallback tol=%.1f\n",
                  params.tolerance);
        return false;
      }
    } else {
      if (fcc::envGet("FCC_FIT_REJECT")) // 诊断默认关
        fprintf(stderr,
                "[fit-reject] gpu tol=%.1f mode=%d feather=%.1f prec=%.2f\n",
                params.tolerance, params.mode, params.feather, params.precision);
      return false; // GPU不可用/匹配溢出/边界退化 — 不改outCurve
    }
  }
  profStage("2-gpuwand");
  if (snapRatio)
    *snapRatio = ratio;

  // ---- 3. 平滑 (3点滑动窗口, 两轮) → 消除锯齿, 保留细节凹凸 -----------
  int n = (int)boundary.size();
  for (int round = 0; round < 2; round++) {
    std::vector<ImVec2> sm(n);
    for (int i = 0; i < n; i++) {
      ImVec2 &pa = boundary[(i + n - 1) % n];
      ImVec2 &pb = boundary[i];
      ImVec2 &pc = boundary[(i + 1) % n];
      sm[i] = ImVec2((pa.x + 2 * pb.x + pc.x) * 0.25f,
                     (pa.y + 2 * pb.y + pc.y) * 0.25f);
    }
    boundary = std::move(sm);
  }

  profStage("3-smooth");
  // ---- 4. RDP简化(粒度=epsilon; 闭合路径拆两段开放路径) --------------
  // 最远点对用bbox四极值点最远对O(n) — 拆分起点只影响开放段边界,
  // 不影响简化质量
  int i0 = 0, i1 = 0;
  {
    float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
    int aMinX = 0, aMaxX = 0, aMinY = 0, aMaxY = 0;
    for (int i = 0; i < n; i++) {
      const ImVec2 &p = boundary[i];
      if (p.x < minX) { minX = p.x; aMinX = i; }
      if (p.x > maxX) { maxX = p.x; aMaxX = i; }
      if (p.y < minY) { minY = p.y; aMinY = i; }
      if (p.y > maxY) { maxY = p.y; aMaxY = i; }
    }
    const int cand[4] = {aMinX, aMaxX, aMinY, aMaxY};
    float bestD2 = -1.0f;
    for (int pp = 0; pp < 4; pp++)
      for (int qq = pp + 1; qq < 4; qq++) {
        float dx = boundary[cand[pp]].x - boundary[cand[qq]].x;
        float dy = boundary[cand[pp]].y - boundary[cand[qq]].y;
        float d2 = dx * dx + dy * dy;
        if (d2 > bestD2) {
          bestD2 = d2;
          i0 = cand[pp];
          i1 = cand[qq];
        }
      }
  }
  std::vector<ImVec2> segA, segB;
  for (int i = i0;; i = (i + 1) % n) {
    segA.push_back(boundary[i]);
    if (i == i1)
      break;
  }
  for (int i = i1;; i = (i + 1) % n) {
    segB.push_back(boundary[i]);
    if (i == i0)
      break;
  }
  auto collectAnchors = [&](float eps) -> std::vector<ImVec2> {
    std::vector<bool> kA, kB;
    if (!curveRdpSimplify(segA, eps, kA))
      kA.assign(segA.size(), true);
    if (!curveRdpSimplify(segB, eps, kB))
      kB.assign(segB.size(), true);
    std::vector<ImVec2> anchors;
    // 合并: 段A(去尾) + 段B(去尾) → 闭合锚点环
    for (size_t i = 0; i + 1 < segA.size(); i++)
      if (kA[i])
        anchors.push_back(segA[i]);
    for (size_t i = 0; i + 1 < segB.size(); i++)
      if (kB[i])
        anchors.push_back(segB[i]);
    return anchors;
  };
  // CR compensation — Catmull-Rom插值在相邻锚点间的偏差≈弦高的1/4,
  // 2×RDP弦高预算保证渲染偏差不变而平滑轮廓锚点约减半
  constexpr float kRdpCrCompensation = 2.0f;
  float eps = std::clamp(params.precision, 0.1f, 3.0f) * kRdpCrCompensation;
  std::vector<ImVec2> anchors = collectAnchors(eps);
  // #10694 直线段锚点加密: 贴图边直线段(水面底边/天空顶边等)RDP后仅剩
  // 端点, 视觉上线框"缺一大块" — 相邻锚点间距>对角线10%时按弦插值补点
  // (共线锚点CR渲染=直线不变, 纯视觉呈现加密)
  {
    const float maxSeg = 0.10f * std::sqrt((float)W * (float)W +
                                           (float)H * (float)H);
    std::vector<ImVec2> dens;
    dens.reserve(anchors.size() * 2 + 16);
    const size_t na = anchors.size();
    for (size_t i = 0; i < na; i++) {
      const ImVec2 &a = anchors[i];
      const ImVec2 &b = anchors[(i + 1) % na];
      dens.push_back(a);
      float dx = b.x - a.x, dy = b.y - a.y;
      float d = std::sqrt(dx * dx + dy * dy);
      int ins = (int)(d / maxSeg);
      for (int k = 1; k <= ins; k++) {
        float t = (float)k / (float)(ins + 1);
        dens.push_back(ImVec2(a.x + dx * t, a.y + dy * t));
      }
    }
    anchors = std::move(dens);
  }
  // 锚点预算升压 — 高噪声/复杂轮廓小eps下锚点数失控(控制点冗余),
  // eps×1.35迭代重简化直至≤256 (精度逐级让位于控制点预算; RDP eps单调
  // 递增保证收敛)
  while ((int)anchors.size() > kWireframeMaxAnchors) {
    eps *= 1.35f;
    anchors = collectAnchors(eps);
  }

  // ---- 5a. 相邻重复点去除(禁止无意义重复控制点) ----------------------
  {
    std::vector<ImVec2> dedup;
    dedup.reserve(anchors.size());
    for (auto &p : anchors) {
      if (!dedup.empty()) {
        float dx = p.x - dedup.back().x, dy = p.y - dedup.back().y;
        if (dx * dx + dy * dy < 1.0f)
          continue; // <1px 视为重复
      }
      dedup.push_back(p);
    }
    while (dedup.size() >= 2) {
      float dx = dedup.front().x - dedup.back().x;
      float dy = dedup.front().y - dedup.back().y;
      if (dx * dx + dy * dy < 1.0f)
        dedup.pop_back(); // 首尾相邻重复
      else
        break;
    }
    anchors = std::move(dedup);
  }
  // ---- 5b. CR corner structuring: 直边零中间锚点, 尖角(≥60°且邻边
  // ≥6px)展开为精确4锚结构 [入,角,角,出] (入/出点0.25×短邻边 — CR切线
  // 精确沿入边/出边, 零偏差)。minRounding=eps 偏差驱动: 自然轮廓噪声小弯
  // (圆角偏差≤容差)保留单锚 — 消除C×2字面重复控制点; 预算不足时只结构化
  // 最尖锐角(总数≤256)
  {
    int budget = (int)kWireframeMaxAnchors - (int)anchors.size();
    int maxExpand = budget > 0 ? budget / 3 : 0;
    anchors = crCornerStructureAnchors(anchors, 60.0f, 6.0f, maxExpand, eps);
  }
  if (anchors.size() > kWireframeMaxAnchors) {
    // hard cap 256 anchors per wireframe.
    // ceil-step downsampling keeps count as close to the cap as possible.
    std::vector<ImVec2> ds;
    ds.reserve(kWireframeMaxAnchors + 1);
    const size_t n = anchors.size();
    const size_t step = (n + kWireframeMaxAnchors - 1) / kWireframeMaxAnchors;
    for (size_t i = 0; i < n; i += step)
      ds.push_back(anchors[i]);
    anchors = std::move(ds);
  }
  if (anchors.size() < 3)
    return false;

  // ---- 6. 像素坐标 → 归一化 + 边界clamp ------------------------------
  for (auto &a : anchors) {
    a.x = std::clamp(a.x / (float)W, 0.0f, 1.0f);
    a.y = std::clamp(a.y / (float)H, 0.0f, 1.0f);
  }

  // ---- 7. 输出: 替换锚点 (保留 inverted/physics/objectKind; 矩形→曲线) -
  outCurve = inCurve; // 继承所有属性
  outCurve.anchors = std::move(anchors);
  outCurve.isRect = false;
  profStage("4-anchors");
  return true;
}


// ============================================================================
// 圆形生成
// ============================================================================

std::vector<ImVec2> circleAnchors(const ImVec2 &p0, const ImVec2 &p1,
                                  int numAnchors, float dispW, float dispH) {
  float cx = (p0.x + p1.x) * 0.5f;
  float cy = (p0.y + p1.y) * 0.5f;

  float dx_scr = (p1.x - p0.x) * dispW;
  float dy_scr = (p1.y - p0.y) * dispH;
  float r_scr = sqrtf(dx_scr * dx_scr + dy_scr * dy_scr) * 0.5f;

  float baseAngle = atan2f(dy_scr, dx_scr);

  std::vector<ImVec2> anchors;
  anchors.reserve(numAnchors);
  for (int i = 0; i < numAnchors; i++) {
    float angle =
        baseAngle + (float)i / (float)numAnchors * 2.0f * 3.14159265358979f;
    float sx = r_scr * cosf(angle);
    float sy = r_scr * sinf(angle);
    anchors.push_back(ImVec2(cx + sx / dispW, cy + sy / dispH));
  }
  return anchors;
}

// ============================================================================
// 直线检?
// ============================================================================

bool isApproximatelyLinear(const std::vector<ImVec2> &path,
                           float aspectThreshold, ImVec2 &outStart,
                           ImVec2 &outEnd) {
  if (path.size() < 2)
    return false;

  float minX = path[0].x, maxX = path[0].x;
  float minY = path[0].y, maxY = path[0].y;
  for (const auto &p : path) {
    if (p.x < minX)
      minX = p.x;
    if (p.x > maxX)
      maxX = p.x;
    if (p.y < minY)
      minY = p.y;
    if (p.y > maxY)
      maxY = p.y;
  }
  float bw = maxX - minX;
  float bh = maxY - minY;
  float major = std::max(bw, bh);
  float minor = std::min(bw, bh);
  if (major < 1e-6f)
    return false;

  float aspect = major / std::max(minor, 1e-6f);
  if (aspect < aspectThreshold)
    return false;

  outStart = path.front();
  outEnd = path.back();
  return true;
}

// ============================================================================
// 右键绘制弧线分析 (屏幕坐标)
// ============================================================================

float computeScreenBBoxMaxDim(const std::vector<ImVec2> &screenPoints) {
  if (screenPoints.empty())
    return 0.0f;
  float minX = screenPoints[0].x, maxX = minX;
  float minY = screenPoints[0].y, maxY = minY;
  for (const auto &p : screenPoints) {
    if (p.x < minX) minX = p.x;
    if (p.x > maxX) maxX = p.x;
    if (p.y < minY) minY = p.y;
    if (p.y > maxY) maxY = p.y;
  }
  float bw = maxX - minX;
  float bh = maxY - minY;
  return std::max(bw, bh);
}

std::vector<ImVec2> smoothOpenPath(const std::vector<ImVec2> &points,
                                   int numAnchors, int segmentsPerArc) {
  if (points.size() < 3 || numAnchors < 3)
    return points;
  int N = (int)points.size();

  // 1. 弧长均匀重采?(开放路? 不闭?
  std::vector<float> cumLen(N, 0);
  for (int i = 1; i < N; i++) {
    float dx = points[i].x - points[i - 1].x;
    float dy = points[i].y - points[i - 1].y;
    cumLen[i] = cumLen[i - 1] + sqrtf(dx * dx + dy * dy);
  }
  float totalLen = cumLen[N - 1];
  if (totalLen < 1e-6f)
    return points;

  std::vector<ImVec2> anchors;
  anchors.reserve(numAnchors);
  for (int i = 0; i < numAnchors; i++) {
    float targetDist = (float)i / (float)(numAnchors - 1) * totalLen;
    int lo = 0, hi = N - 1;
    while (lo < hi - 1) {
      int mid = (lo + hi) / 2;
      if (cumLen[mid] <= targetDist)
        lo = mid;
      else
        hi = mid;
    }
    float segLen = cumLen[hi] - cumLen[lo];
    float t = segLen > 1e-6f ? (targetDist - cumLen[lo]) / segLen : 0;
    anchors.push_back(ImVec2(
        points[lo].x + t * (points[hi].x - points[lo].x),
        points[lo].y + t * (points[hi].y - points[lo].y)));
  }

  // 2. 开放Catmull-Rom插值(端点钳位)
  int n = (int)anchors.size();
  std::vector<ImVec2> smooth;
  smooth.reserve((n - 1) * segmentsPerArc + 1);
  for (int i = 0; i < n - 1; i++) {
    const ImVec2 &p0 = anchors[std::max(0, i - 1)];
    const ImVec2 &p1 = anchors[i];
    const ImVec2 &p2 = anchors[i + 1];
    const ImVec2 &p3 = anchors[std::min(n - 1, i + 2)];
    for (int j = 0; j < segmentsPerArc; j++) {
      float t = (float)j / (float)segmentsPerArc;
      smooth.push_back(catmullRom(p0, p1, p2, p3, t));
    }
  }
  smooth.push_back(anchors.back());
  return smooth;
}

float computeTotalSweepAngleDeg(const std::vector<ImVec2> &screenPoints) {
  if (screenPoints.size() < 5)
    return 0.0f;

  // 先用Catmull-Rom拟合平滑路径, 消除鼠标抖动
  auto smooth = smoothOpenPath(screenPoints, 12, 6);
  if (smooth.size() < 3)
    return 0.0f;

  // 在平滑路径上计算累计转角
  float totalAngle = 0.0f;
  for (size_t i = 1; i + 1 < smooth.size(); i++) {
    float dx1 = smooth[i].x - smooth[i - 1].x;
    float dy1 = smooth[i].y - smooth[i - 1].y;
    float dx2 = smooth[i + 1].x - smooth[i].x;
    float dy2 = smooth[i + 1].y - smooth[i].y;
    float len1 = sqrtf(dx1 * dx1 + dy1 * dy1);
    float len2 = sqrtf(dx2 * dx2 + dy2 * dy2);
    if (len1 < 1e-6f || len2 < 1e-6f)
      continue;
    float cross = dx1 * dy2 - dy1 * dx2;
    float dot = dx1 * dx2 + dy1 * dy2;
    float angle = atan2f(fabsf(cross), dot);
    totalAngle += angle;
  }
  return totalAngle * 180.0f / 3.14159265358979f;
}

ChordSagitta computeChordSagitta(const std::vector<ImVec2> &screenPoints) {
  ChordSagitta cs{};
  if (screenPoints.size() < 2)
    return cs;
  cs.chordStart = screenPoints.front();
  cs.chordEnd = screenPoints.back();
  float dx = cs.chordEnd.x - cs.chordStart.x;
  float dy = cs.chordEnd.y - cs.chordStart.y;
  cs.chordLen = sqrtf(dx * dx + dy * dy);
  if (cs.chordLen < 1e-6f) {
    cs.ratio = 0.0f;
    cs.maxSagitta = 0.0f;
    return cs;
  }
  // 计算每个点到弦的最大垂直距?
  float maxDist = 0.0f;
  ImVec2 farthestProj{};
  for (const auto &p : screenPoints) {
    float px = p.x - cs.chordStart.x;
    float py = p.y - cs.chordStart.y;
    // 点到弦的投影参数 t
    float t = (px * dx + py * dy) / (cs.chordLen * cs.chordLen);
    t = std::max(0.0f, std::min(1.0f, t));
    ImVec2 proj(cs.chordStart.x + t * dx, cs.chordStart.y + t * dy);
    float ddx = p.x - proj.x;
    float ddy = p.y - proj.y;
    float dist = sqrtf(ddx * ddx + ddy * ddy);
    if (dist > maxDist) {
      maxDist = dist;
      farthestProj = proj;
    }
  }
  cs.maxSagitta = maxDist;
  cs.sagittaPoint = farthestProj;
  if (cs.maxSagitta < 1e-6f) {
    cs.ratio = 1e10f; // 近似直线 鈫?极大比?
  } else {
    cs.ratio = cs.chordLen / cs.maxSagitta;
  }
  return cs;
}

std::vector<ImVec2>
circleAnchorsFromChord(const ImVec2 &chordStart, const ImVec2 &chordEnd,
                       int numAnchors, float /*dispW*/, float /*dispH*/) {
  float cx_scr = (chordStart.x + chordEnd.x) * 0.5f;
  float cy_scr = (chordStart.y + chordEnd.y) * 0.5f;
  float dx = chordEnd.x - chordStart.x;
  float dy = chordEnd.y - chordStart.y;
  float r_scr = sqrtf(dx * dx + dy * dy) * 0.5f;
  float baseAngle = atan2f(dy, dx);
  std::vector<ImVec2> anchors;
  anchors.reserve(numAnchors);
  for (int i = 0; i < numAnchors; i++) {
    float angle =
        baseAngle + (float)i / (float)numAnchors * 2.0f * 3.14159265358979f;
    float sx = cx_scr + r_scr * cosf(angle);
    float sy = cy_scr + r_scr * sinf(angle);
    anchors.push_back(ImVec2(sx, sy));
  }
  return anchors;
}

std::vector<ImVec2>
ellipseAnchorsFromArc(const std::vector<ImVec2> &screenPoints,
                      const std::vector<ImVec2> &/*normPoints*/,
                      int numAnchors, float /*dispW*/, float /*dispH*/) {
  // 弧线→椭? 弧线近似为椭圆的半周?
  // 核心原则: 起点终点连线(弦)作为椭圆的一条直径
  // 半轴a(沿弦方向)=弦长/2, 半轴b(垂直弦方?=最大弦?
  // 在屏幕坐标下计算几何, 避免归一化坐标的宽高比扭?
  if (screenPoints.size() < 3)
    return {};

  ImVec2 chordStart = screenPoints.front();
  ImVec2 chordEnd = screenPoints.back();

  // 弦方?屏幕坐标)
  float dx = chordEnd.x - chordStart.x;
  float dy = chordEnd.y - chordStart.y;
  float chordLen = sqrtf(dx * dx + dy * dy);
  if (chordLen < 1e-6f)
    return {};

  // 弦单位方?u 和垂直方?p
  float ux = dx / chordLen;
  float uy = dy / chordLen;
  float px = -uy;
  float py = ux;

  // 椭圆中心 = 弦中点
  float cx = (chordStart.x + chordEnd.x) * 0.5f;
  float cy = (chordStart.y + chordEnd.y) * 0.5f;

  // 半轴a = 弦长/2 (沿弦方向) = 直径的一?
  float a = chordLen * 0.5f;

  // 半轴b = 最大弦?(所有点到弦的最大垂直距? 屏幕坐标)
  float maxPerp = 0.0f;
  for (const auto &pt : screenPoints) {
    float rx = pt.x - cx;
    float ry = pt.y - cy;
    float perpDist = fabsf(rx * px + ry * py);
    if (perpDist > maxPerp)
      maxPerp = perpDist;
  }
  float b = maxPerp;
  if (a < 1e-6f || b < 1e-6f)
    return {};

  // 生成完整椭圆锚点(屏幕坐标)
  // 局部坐标系: x轴(弦方向u), y轴(垂直方向p)
  std::vector<ImVec2> anchors;
  anchors.reserve(numAnchors);
  for (int i = 0; i < numAnchors; i++) {
    float t = (float)i / (float)numAnchors * 2.0f * 3.14159265358979f;
    float lx = a * cosf(t); // 沿弦方向
    float ly = b * sinf(t); // 沿垂直方?
    anchors.push_back(ImVec2(cx + lx * ux + ly * px,
                              cy + lx * uy + ly * py));
  }
  return anchors;
}

// ============================================================================
// Catmull-Rom 样条
// ============================================================================

ImVec2 catmullRom(const ImVec2 &p0, const ImVec2 &p1, const ImVec2 &p2,
                  const ImVec2 &p3, float t) {
  float t2 = t * t;
  float t3 = t2 * t;
  float x = 0.5f * ((2.0f * p1.x) + (-p0.x + p2.x) * t +
                    (2.0f * p0.x - 5.0f * p1.x + 4.0f * p2.x - p3.x) * t2 +
                    (-p0.x + 3.0f * p1.x - 3.0f * p2.x + p3.x) * t3);
  float y = 0.5f * ((2.0f * p1.y) + (-p0.y + p2.y) * t +
                    (2.0f * p0.y - 5.0f * p1.y + 4.0f * p2.y - p3.y) * t2 +
                    (-p0.y + 3.0f * p1.y - 3.0f * p2.y + p3.y) * t3);
  return ImVec2(x, y);
}

// Centripetal Catmull-Rom (alpha=0.5, 非均匀Hermite曲线):
// 切线 m=(对侧弦/(节点距和), 均匀节点时与uniform CR一致。
// 数学性质: 任意非均匀锚点分布下无 cusp/loop/过冲自交 (Yuksel et al. 2011)
// → 避免均匀锚点密度悬殊导致的来回弧重叠线。
// 插值性显? t=0 鈫?p1, t=1 鈫?p2銆?
ImVec2 catmullRomCentripetal(const ImVec2 &p0, const ImVec2 &p1,
                             const ImVec2 &p2, const ImVec2 &p3, float t) {
  auto dist = [](const ImVec2 &a, const ImVec2 &b) {
    float dx = b.x - a.x, dy = b.y - a.y;
    return std::sqrt(dx * dx + dy * dy);
  };
  float dt0 = dist(p0, p1), dt1 = dist(p1, p2), dt2 = dist(p2, p3);
  if (dt0 < 1e-9f)
    dt0 = 1e-9f; // 重合点退化保护(数学上不发散, 防除零)
  if (dt1 < 1e-9f)
    dt1 = 1e-9f;
  if (dt2 < 1e-9f)
    dt2 = 1e-9f;
  float t20 = dt0 + dt1; // t2 - t0
  float t31 = dt1 + dt2; // t3 - t1
  ImVec2 m1{(p2.x - p0.x) / t20, (p2.y - p0.y) / t20};
  ImVec2 m2{(p3.x - p1.x) / t31, (p3.y - p1.y) / t31};
  float tau2 = t * t;
  float tau3 = tau2 * t;
  float h00 = 2.0f * tau3 - 3.0f * tau2 + 1.0f;
  float h10 = tau3 - 2.0f * tau2 + t;
  float h01 = -2.0f * tau3 + 3.0f * tau2;
  float h11 = tau3 - tau2;
  return ImVec2(h00 * p1.x + h10 * dt1 * m1.x + h01 * p2.x + h11 * dt1 * m2.x,
                h00 * p1.y + h10 * dt1 * m1.y + h01 * p2.y + h11 * dt1 * m2.y);
}

std::vector<ImVec2> sampleClosedCurve(const std::vector<ImVec2> &anchors,
                                      int segmentsPerArc, bool isRect) {
  // 矩形不走直角多边形(禁折线) — isRect 4角输入升级为
  // 每直角4控制点的贝塞尔结构后统一 Catmull-Rom 采样(直边/直角零偏差)
  std::vector<ImVec2> upgraded;
  if (isRect && anchors.size() == 4)
    upgraded = rectCornerBezierAnchors(anchors);
  const std::vector<ImVec2> &pts = upgraded.empty() ? anchors : upgraded;

  std::vector<ImVec2> points;
  int n = (int)pts.size();
  if (n < 3 || segmentsPerArc < 1)
    return points;

  // 非4角isRect多边形 → 直线采样 (与sampleClosedCurveInto语义对齐:
  // "用户看到的线框 = 实际mask边界") — CR平滑在钝角顶点切线过冲(锚点
  // x=0.99外扩到~0.9995) → mask光栅化边界比显示框线宽~1.5%UV, GPU草链
  // 漫过草带长出显示框; bezCheck同源mask全过=校验盲区。
  if (isRect && upgraded.empty()) {
    for (int i = 0; i < n; i++) {
      const ImVec2 &a = pts[i];
      const ImVec2 &b = pts[(i + 1) % n];
      points.push_back(a);
      points.push_back(ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f));
    }
    return points;
  }

  points.reserve((size_t)n * (size_t)segmentsPerArc);
  for (int i = 0; i < n; i++) {
    const ImVec2 &p0 = pts[(i - 1 + n) % n];
    const ImVec2 &p1 = pts[i];
    const ImVec2 &p2 = pts[(i + 1) % n];
    const ImVec2 &p3 = pts[(i + 2) % n];
    for (int j = 0; j < segmentsPerArc; j++) {
      float t = (float)j / (float)segmentsPerArc;
      points.push_back(catmullRomCentripetal(p0, p1, p2, p3, t));
    }
  }
  return points;
}

// (#2820/#13997) 非闭合曲线采样: 段间共享锚点相接的开放折线(不连回起点)。
// 端点用镜像外推虚拟控制点(2p1-p0 / 2p2-p1) — 保持首末段切线方向,
// 又避免重复点导致centripetal参数退化(除0)
std::vector<ImVec2> sampleOpenCurve(const std::vector<ImVec2> &anchors,
                                    int segmentsPerArc, bool isRect) {
  std::vector<ImVec2> upgraded;
  if (isRect && anchors.size() == 4)
    upgraded = rectCornerBezierAnchors(anchors);
  const std::vector<ImVec2> &pts = upgraded.empty() ? anchors : upgraded;
  std::vector<ImVec2> points;
  int n = (int)pts.size();
  if (n < 2 || segmentsPerArc < 1) return points;
  if (isRect && upgraded.empty()) {   // 直角化: 直线段+中点, 开放不闭合
    for (int i = 0; i + 1 < n; i++) {
      const ImVec2 &a = pts[i];
      const ImVec2 &b = pts[i + 1];
      points.push_back(a);
      points.push_back(ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f));
    }
    points.push_back(pts[n - 1]);
    return points;
  }
  points.reserve((size_t)(n - 1) * (size_t)segmentsPerArc + 1);
  for (int i = 0; i + 1 < n; i++) {
    const ImVec2 &p1 = pts[i];
    const ImVec2 &p2 = pts[i + 1];
    ImVec2 p0 = (i > 0) ? pts[i - 1] : ImVec2(2.f * p1.x - p2.x, 2.f * p1.y - p2.y);
    ImVec2 p3 = (i + 2 < n) ? pts[i + 2]
                            : ImVec2(2.f * p2.x - p1.x, 2.f * p2.y - p1.y);
    for (int j = 0; j < segmentsPerArc; j++) {
      float t = (float)j / (float)segmentsPerArc;
      points.push_back(catmullRomCentripetal(p0, p1, p2, p3, t));
    }
  }
  points.push_back(pts[n - 1]);   // 末点闭合采样序列
  return points;
}

static void sampleClosedCurveInto(const std::vector<ImVec2> &anchors,
                                  int segmentsPerArc, std::vector<ImVec2> &out,
                                  bool isRect = false, bool open = false) {
  if (open) { out = sampleOpenCurve(anchors, segmentsPerArc, isRect); return; }
  out.clear();
  // 同上 — isRect 4角输入升级为每直角4点贝塞尔后统一CR采样(禁折线)
  std::vector<ImVec2> upgraded;
  if (isRect && anchors.size() == 4)
    upgraded = rectCornerBezierAnchors(anchors);
  const std::vector<ImVec2> &pts = upgraded.empty() ? anchors : upgraded;
  int n = (int)pts.size();
  if (n < 3 || segmentsPerArc < 1)
    return;
  // 非4角isRect → 直线多边形采样 — CR平滑会把多边形显示成弧线,
  //   与mask光栅化的直线语义不一致(用户看到的线框非实际mask边界)
  if (isRect && upgraded.empty()) {
    for (int i = 0; i < n; i++) {
      const ImVec2 &a = pts[i];
      const ImVec2 &b = pts[(i + 1) % n];
      out.push_back(a);
      out.push_back(ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f));
    }
    return;
  }
  out.reserve((size_t)n * (size_t)segmentsPerArc);
  for (int i = 0; i < n; i++) {
    const ImVec2 &p0 = pts[(i - 1 + n) % n];
    const ImVec2 &p1 = pts[i];
    const ImVec2 &p2 = pts[(i + 1) % n];
    const ImVec2 &p3 = pts[(i + 2) % n];
    for (int j = 0; j < segmentsPerArc; j++) {
      float t = (float)j / (float)segmentsPerArc;
      out.push_back(catmullRomCentripetal(p0, p1, p2, p3, t));
    }
  }
}

// ============================================================================
// 渲染
// ============================================================================

#if defined(_WIN32) && defined(FCC_USE_DX11)
// (#14837风主令) 线框/曲线反色渲染: blend result = src*(1-dst), src=白 →
// 逐像素 1-dst(经典XOR反色), 与 drawInvertCursor 的 m_cursorInvertBlend 同
// 方案。经 ImDrawList::AddCallback 在 ImGui 命令流中切/复原混合态(后端逐
// 命令执行用户回调)。
static ID3D11BlendState *s_invBS = nullptr;   // 反色: src*(1-dst)
static ID3D11BlendState *s_imguiBS = nullptr; // ImGui后端同款alpha混合(复原用)
static ID3D11Device *s_bsDev = nullptr;       // 建态设备(设备重建→对象失效重建)
static void invertBlendEnsure() {
  if (!g_dx11.device || !g_dx11.context)
    return;
  if (s_bsDev != g_dx11.device) {
    if (s_invBS) { s_invBS->Release(); s_invBS = nullptr; }
    if (s_imguiBS) { s_imguiBS->Release(); s_imguiBS = nullptr; }
    s_bsDev = g_dx11.device;
  }
  if (s_invBS && s_imguiBS)
    return;
  D3D11_BLEND_DESC inv = {};
  inv.RenderTarget[0].BlendEnable = TRUE;
  inv.RenderTarget[0].SrcBlend = D3D11_BLEND_INV_DEST_COLOR;
  inv.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
  inv.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
  inv.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
  inv.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
  inv.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
  inv.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  g_dx11.device->CreateBlendState(&inv, &s_invBS);
  D3D11_BLEND_DESC stdesc = {}; // 与 imgui_impl_dx11.cpp 后端一致
  stdesc.RenderTarget[0].BlendEnable = TRUE;
  stdesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
  stdesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
  stdesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
  stdesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
  stdesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
  stdesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
  stdesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  g_dx11.device->CreateBlendState(&stdesc, &s_imguiBS);
}
// (#14837/#2963) 反色混合回调(导出供编辑器十字光标共用): ImDrawList::
// AddCallback 挂载 → 后续白色图元 result=1-dst(反色) → OffCb 复原。
void invertBlendOnCb(const ImDrawList *, const ImDrawCmd *) {
  invertBlendEnsure();
  if (s_invBS && s_imguiBS)
    g_dx11.context->OMSetBlendState(s_invBS, nullptr, 0xFFFFFFFF);
}
void invertBlendOffCb(const ImDrawList *, const ImDrawCmd *) {
  if (s_invBS && s_imguiBS) // 复原后端标准alpha混合(后续UI命令不受影响)
    g_dx11.context->OMSetBlendState(s_imguiBS, nullptr, 0xFFFFFFFF);
}
#else
// 非DX11构建: 无反色混合通道, 回调空实现保编译
void invertBlendOnCb(const ImDrawList *, const ImDrawCmd *) {}
void invertBlendOffCb(const ImDrawList *, const ImDrawCmd *) {}
#endif

void drawOverlay(ImDrawList *dl, float centerX, float centerY, float dispW,
                 float dispH, float rotationDeg, float mouseX, float mouseY,
                 float grabRadius, bool flipH) {
  if (!g_overlay.visible)
    return;
  const auto &curves = g_overlay.currentCurves();
  if (curves.empty() && !g_overlay.isDrawing)
    return;

  ImU32 handleColor = IM_COL32(255, 255, 255, 220);
  // (#16998) 高亮浅黄色: 原琥珀色(255,193,7)与长按渐变橙(255,152,0)过近
  // 导致长按指示难区分 → 改浅黄, 与橙色亮度/饱和度拉开差距
  ImU32 hoverColor = IM_COL32(255, 235, 130, 255);
  ImU32 invertedColor = IM_COL32(255, 152, 0, 255); // 橙色 → 反相线框

  // Reused buffer avoids per-curve heap alloc on every ImGui rebuild.
  static std::vector<ImVec2> s_samples;
  static std::vector<ImVec2> s_anchorsScr;

  // (#2861) 编辑器模式: 鼠标悬停在任一锚点上(抓取半径内) → 该曲线所有
  // 锚点颜色高亮; 其余曲线锚点不隐藏, 按离鼠标距离控制透明度(近显远隐;
  // 曲线本身不受影响)
  int hoverAnchorCurve = -1;
  if (editor::isEditorActive()) {
    for (size_t hci = 0; hci < curves.size() && hoverAnchorCurve < 0; hci++) {
      const auto &hc = curves[hci];
      if (hc.anchors.size() < (hc.open ? size_t(2) : size_t(3)))
        continue;
      for (const auto &a : hc.anchors) {
        ImVec2 hp = normalizedToScreen(a, centerX, centerY, dispW, dispH,
                                       rotationDeg, flipH);
        float hdx = hp.x - mouseX, hdy = hp.y - mouseY;
        if (hdx * hdx + hdy * hdy <= grabRadius * grabRadius) {
          hoverAnchorCurve = (int)hci;
          break;
        }
      }
    }
  }

  for (size_t ci = 0; ci < curves.size(); ci++) {
    const auto &curve = curves[ci];
    // (#2820) 非闭合曲线2锚点即有效(绘制控制点); 闭合曲线需≥3
    if (curve.anchors.size() < (curve.open ? size_t(2) : size_t(3)))
      continue;

    ImU32 curveColor = curve.inverted ? invertedColor : objectKindColor(curve.objectKind);
    // (#14837风主令) 编辑模式非矢量线框/曲线: 灰色(objectKindColor默认158灰)在
    // 灰棋盘格画布背景上不可分辨 → 反色渲染: blend result=src*(1-dst)(src=白
    // →逐像素1-dst经典XOR, 同drawInvertCursor的m_cursorInvertBlend方案);
    // 反相曲线保持橙色标记
    const bool invRender = editor::isEditorActive() && !curve.inverted;
    ImU32 handleBorderColor = curveColor;
    // (#16998) 反色渲染下控制点描边边圈: 旧方案(#14837)逐像素1-dst反色
    // 混合+关线AA(渐隐区alpha无效导致线宽+2px, 只能关AA=硬边锯齿);
    // 改为取线框/曲线颜色的反色值后正常融合渲染(AA抗锯齿, 与看图模式
    // 线框描边一致)
    if (invRender) {
      // ImGui IM_COL32小端布局: (a<<24)|(b<<16)|(g<<8)|r — 逐通道反色
      handleBorderColor = IM_COL32(
          255 - (curveColor & 0xFF),
          255 - ((curveColor >> 8) & 0xFF),
          255 - ((curveColor >> 16) & 0xFF), 255);
    }

    // (#2820/#14009-1) 矢量图线框图层: 不显示原线框折线, 只显示GPU矢量图
    // (控制点保留 — 编辑/悬停Tab遮盖层级仍需交互)
    bool vectorHidden = editor::isEditorActive() &&
                        editor::editorCurveOverlayIsVector((int)ci);

    // 采样量自适应(防顶点爆炸): 锚点很多时(实例: 识别草地765锚点)
    //   24段/弧 → 18360采样点 ≈ 74K ImGui顶点, 超过ImGui单draw命令
    //   65535顶点边界触发命令分裂, 分裂后的图元(本曲线控制点/后续曲线/
    //   右键画线预览)全部丢失光栅化。
    //   总采样点按≤2048上限反推每弧段数(下限2): 锚点间隙像素已像素级
    //   稀疏, 2段/弧Catmull-Rom形状保真足够; 锚点少(≤5)的曲线用24段。
    const int spa = std::min(24, std::max(
        2, 2048 / (int)std::max<size_t>(curve.anchors.size(), 1)));
    sampleClosedCurveInto(curve.anchors, spa, s_samples, curve.isRect, curve.open);
    for (auto &p : s_samples)
      p = normalizedToScreen(p, centerX, centerY, dispW, dispH, rotationDeg,
                             flipH);

    if (s_samples.size() >= 2 && !vectorHidden) {
      if (invRender) { // (#14837) 反色渲染: blend输出1-dst(颜色值无关)
        // AA渐隐区rgb恒白(仅alpha渐变)→反色混合下全强度→线宽+2px过粗,
        // 关闭本draw的线AA: 精确thickness硬边XOR线(=原视觉宽度)
        dl->AddCallback(invertBlendOnCb, nullptr);
        const ImDrawListFlags prevFlags = dl->Flags;
        dl->Flags &= ~(ImDrawListFlags_AntiAliasedLines |
                       ImDrawListFlags_AntiAliasedLinesUseTex);
        dl->AddPolyline(s_samples.data(), (int)s_samples.size(), IM_COL32_WHITE,
                        2.0f, curve.open ? 0 : ImDrawFlags_Closed);
        dl->Flags = prevFlags;
        dl->AddCallback(invertBlendOffCb, nullptr);
      } else {
        dl->AddPolyline(s_samples.data(), (int)s_samples.size(), curveColor, 2.0f,
                        curve.open ? 0 : ImDrawFlags_Closed);   // (#2820) 非闭合不连回起点
      }
    }

    // Draw ALL control points; no arc-length LOD thinning. Dense anchors
    // must all be visible; hover/drag highlight (enlarged, amber) is kept.
    // Style: white filled core + curve-color outline, r=4.5px.
    // (#14061-1) 矢量图线框控制点: 鼠标接近(<300px)才显示, 距离越远越透明;
    // 悬停/拖拽中的锚点始终不透明。非矢量曲线保持常显。
    // (#2861) 悬停锚点所在曲线所有锚点=高亮色填充; 其余曲线锚点不再隐藏,
    // 同样按离鼠标距离渐隐透明。
    const float anchorFadeDist = 300.0f;
    const size_t nAnch = curve.anchors.size();
    s_anchorsScr.resize(nAnch);
    // Fill all screen coords first (static reuse buffer — no read-while-write).
    for (size_t ai = 0; ai < nAnch; ai++) {
      s_anchorsScr[ai] = normalizedToScreen(curve.anchors[ai], centerX, centerY,
                                            dispW, dispH, rotationDeg, flipH);
    }
    for (size_t ai = 0; ai < nAnch; ai++) {
      bool isActive = ((int)ci == g_overlay.dragCurveIdx &&
                       (int)ai == g_overlay.dragAnchorIdx) ||
                      ((int)ci == g_overlay.hoverCurveIdx &&
                       (int)ai == g_overlay.hoverAnchorIdx) ||
                      ((int)ci == g_overlay.mergeHoverCurveIdx && // (#2855)
                       (int)ai == g_overlay.mergeHoverAnchorIdx);
      const ImVec2 &p = s_anchorsScr[ai];
      // (#2855) 拖拽合并目标曲线: 锚点保持全亮(鼠标在源锚点上,
      // 目标锚点须保持可见)
      const bool mergeTargetCurve = g_overlay.isDraggingPoint &&
                                    (int)ci == g_overlay.mergeHoverCurveIdx;
      // (#2861) 悬停锚点所在曲线: 所有锚点颜色高亮(不透明)
      const bool hoverCurve =
          hoverAnchorCurve >= 0 && (int)ci == hoverAnchorCurve;
      float fade = 1.0f;
      if (mergeTargetCurve)
        fade = 1.0f; // (#2855) 合并目标锚点保持全亮
      else if (hoverCurve)
        fade = 1.0f; // (#2861) 悬停曲线所有锚点高亮
      else if (hoverAnchorCurve >= 0 || (vectorHidden && !isActive)) {
        // (#2861/#14061-1) 距离渐隐: 悬停锚点时其余曲线锚点近显远隐;
        // 无悬停时矢量层控制点按距离渐显
        float dx = p.x - mouseX, dy = p.y - mouseY;
        float d = std::sqrt(dx * dx + dy * dy);
        fade = d < anchorFadeDist ? (1.0f - d / anchorFadeDist) : 0.0f;
      }
      if (fade <= 0.0f)
        continue;
      float r = isActive ? grabRadius : 4.5f;
      // (#2861) 悬停曲线所有锚点高亮色填充; isActive锚点(悬停/拖拽)放大
      ImU32 fillColor = (isActive || hoverCurve) ? hoverColor : handleColor;
      // (#16998) 长按视觉指示: 判定期间当前控制点填充色按长按判定阈值
      // 时间渐变橙; 整体拖动(长按生效)当前线框所有控制点填充橙;
      // 超上限/移动取消/抬起后progress清0=恢复原色
      if (g_overlay.anchorLongPressProgress > 0.0f) {
        if (g_overlay.isDraggingCurve &&
            (int)ci == g_overlay.dragCurveIdx) {
          fillColor = invertedColor;
        } else if (g_overlay.isDraggingPoint &&
                   (int)ci == g_overlay.dragCurveIdx &&
                   (int)ai == g_overlay.dragAnchorIdx) {
          const float t = g_overlay.anchorLongPressProgress;
          // ImGui IM_COL32小端布局: (a<<24)|(b<<16)|(g<<8)|r — 逐通道插值
          auto ch = [](ImU32 c, int sh) { return (float)((c >> sh) & 0xFF); };
          fillColor = IM_COL32(
              (int)(ch(fillColor, 0) +
                    (ch(invertedColor, 0) - ch(fillColor, 0)) * t),
              (int)(ch(fillColor, 8) +
                    (ch(invertedColor, 8) - ch(fillColor, 8)) * t),
              (int)(ch(fillColor, 16) +
                    (ch(invertedColor, 16) - ch(fillColor, 16)) * t),
              (int)(ch(fillColor, 24) +
                    (ch(invertedColor, 24) - ch(fillColor, 24)) * t));
        }
      }
      ImU32 borderColor = handleBorderColor;
      if (fade < 1.0f) {
        auto fadeCol = [fade](ImU32 c) {
          return (c & 0x00FFFFFFu) |
                 ((ImU32)(float(((c >> 24) & 0xFFu)) * fade) << 24);
        };
        fillColor = fadeCol(fillColor);
        borderColor = fadeCol(borderColor);
      }
      dl->AddCircleFilled(p, r, fillColor);
      // (#16998) 边圈描边统一正常融合渲染(AA抗锯齿与看图模式一致;
      // 反色渲染下描边色=线框/曲线颜色反色值, 见handleBorderColor)
      dl->AddCircle(p, r, borderColor, 0, 2.0f);
    }
  }

  // (#2855) 拖拽合并反馈: 吸附目标锚点高亮环+停留进度弧(填满即合并)
  if (g_overlay.isDraggingPoint && g_overlay.mergeHoverCurveIdx >= 0 &&
      g_overlay.mergeHoverAnchorIdx >= 0) {
    constexpr float kPi = 3.14159265358979323846f; // IM_PI在imgui_internal.h
    int mc = g_overlay.mergeHoverCurveIdx, ma = g_overlay.mergeHoverAnchorIdx;
    if (mc < (int)curves.size() && ma < (int)curves[mc].anchors.size()) {
      ImVec2 p = normalizedToScreen(curves[mc].anchors[ma], centerX, centerY,
                                    dispW, dispH, rotationDeg, flipH);
      float prog = std::clamp(g_overlay.mergeHoldProgress, 0.0f, 1.0f);
      const float ringR = grabRadius + 3.5f;
      dl->AddCircle(p, ringR, IM_COL32(76, 175, 80, 235), 24, 2.5f);
      if (prog > 0.0f) { // 进度弧: 顶部起顺时针
        dl->PathArcTo(p, ringR, -kPi * 0.5f,
                      -kPi * 0.5f + prog * kPi * 2.0f, 24);
        dl->PathStroke(IM_COL32(255, 193, 7, 255), 0, 3.0f);
      }
    }
  }

  if (g_overlay.isDrawing && g_overlay.drawPoints.size() > 1) {
    // (#2820/#14009-3) 反相绘制模式已删除(反相只通过右键菜单/快捷键切换)
    ImU32 drawColor = objectKindColor(kDefaultObjectKind, 180);
    ImU32 drawFillColor = objectKindColor(kDefaultObjectKind, 30);
    ImU32 drawHintColor = objectKindColor(kDefaultObjectKind, 80);
    // (#14837) 编辑模式非矢量画线预览同反色渲染
    const bool invPreview = editor::isEditorActive() &&
                            !editor::editorCtx().brush.vectorMode;
    if (g_overlay.drawRectMode) {
      // 矩形线框绘制: 实时显示从起点到当前鼠标位置的矩形
      ImVec2 &p0 = g_overlay.drawStartPoint;
      ImVec2 &p1 = g_overlay.drawPoints.back();
      if (invPreview) { // (#14837) 反色渲染: blend输出1-dst
        dl->AddCallback(invertBlendOnCb, nullptr);
        const ImDrawListFlags prevFlags = dl->Flags; // 关线AA=精确2px硬边
        dl->Flags &= ~(ImDrawListFlags_AntiAliasedLines |
                       ImDrawListFlags_AntiAliasedLinesUseTex);
        dl->AddRect(p0, p1, IM_COL32_WHITE, 0, 0, 2.0f);
        dl->Flags = prevFlags;
        dl->AddCallback(invertBlendOffCb, nullptr);
      } else {
        dl->AddRect(p0, p1, drawColor, 0, 0, 2.0f);
      }
      // 半透明填充提示
      dl->AddRectFilled(p0, p1,
                        invPreview ? IM_COL32(255, 255, 255, 30) : drawFillColor,
                        0);
    } else if (editor::isEditorActive() &&
               editor::editorCtx().brush.vectorMode && !g_overlay.drawRectMode) {
      // (#14072-2) 矢量图模式画线框: 实时预览=画笔笔迹dab(与矢量笔迹同一
      // 放置核心strokeComputeDabsCore), 右键画=背景色 — 非纯线框线条
      const auto &br = editor::editorCtx().brush;
      const auto &gr = editor::editorCtx().gradient;
      const bool rmbDrawn = editor::editorCurveDrawnWithRmb;
      const uint8_t *col = rmbDrawn ? gr.c2 : br.color;
      const float opa = rmbDrawn ? gr.c2[3] / 255.f : br.opacity;
      const float scale = editor::editorCtx().canvasW > 0
                              ? dispW / (float)editor::editorCtx().canvasW
                              : 1.f;
      const float radius = std::max(br.size * 0.5f, 0.05f) * scale;
      std::vector<float> dabX, dabY;
      float dabOpa = 1.f;
      editor::StrokeDabState ds;
      const auto &dp = g_overlay.drawPoints;
      editor::strokeComputeDabsCore(dp[0].x, dp[0].y, dp[0].x, dp[0].y, radius,
                                    (int)br.shape, opa, 1.f, false, &ds, dabX,
                                    dabY, dabOpa);
      for (size_t k = 1; k < dp.size(); k++)
        editor::strokeComputeDabsCore(dp[k - 1].x, dp[k - 1].y, dp[k].x,
                                      dp[k].y, radius, (int)br.shape, opa,
                                      1.f, false, &ds, dabX, dabY, dabOpa);
      // (#14332) 拖拽预览dab用当前笔刷形状的GPU渲染纹理(与实际笔迹同一
      // paintDabs路径); GPU不可用回退圆形
      ImTextureID dabId = editor::editorDabIconTexture((int)br.shape, col,
                                                        br.hardness, opa);
      if(dabId){
        for (size_t k = 0; k < dabX.size(); k++)
          dl->AddImage(dabId, ImVec2(dabX[k]-radius, dabY[k]-radius),
                       ImVec2(dabX[k]+radius, dabY[k]+radius));
      }else{
        ImU32 dabCol = IM_COL32(col[0], col[1], col[2],
                                (int)(opa * 255.f + 0.5f));
        for (size_t k = 0; k < dabX.size(); k++)
          dl->AddCircleFilled(ImVec2(dabX[k], dabY[k]), radius, dabCol);
      }
    } else {
      // 曲线绘制: 显示鼠标轨迹
      if (invPreview) { // (#14837) 反色渲染: blend输出1-dst
        dl->AddCallback(invertBlendOnCb, nullptr);
        const ImDrawListFlags prevFlags = dl->Flags; // 关线AA=精确2px硬边
        dl->Flags &= ~(ImDrawListFlags_AntiAliasedLines |
                       ImDrawListFlags_AntiAliasedLinesUseTex);
        dl->AddPolyline(g_overlay.drawPoints.data(),
                        (int)g_overlay.drawPoints.size(), IM_COL32_WHITE, 2.0f, 0);
        dl->Flags = prevFlags;
        dl->AddCallback(invertBlendOffCb, nullptr);
      } else {
        dl->AddPolyline(g_overlay.drawPoints.data(),
                        (int)g_overlay.drawPoints.size(), drawColor, 2.0f, 0);
      }
      // 闭合提示线(起点连线) — 非闭合模式(Alt)不显示 (#2820/#14009-7)
      if (g_overlay.drawPoints.size() > 2 && !g_overlay.drawOpenMode) {
        if (invPreview) { // (#14837) 反色渲染: blend输出1-dst
          dl->AddCallback(invertBlendOnCb, nullptr);
          const ImDrawListFlags prevFlags = dl->Flags; // 关线AA=精确1px硬边
          dl->Flags &= ~(ImDrawListFlags_AntiAliasedLines |
                         ImDrawListFlags_AntiAliasedLinesUseTex);
          dl->AddLine(g_overlay.drawPoints.back(), g_overlay.drawPoints[0],
                      IM_COL32_WHITE, 1.0f);
          dl->Flags = prevFlags;
          dl->AddCallback(invertBlendOffCb, nullptr);
        } else {
          dl->AddLine(g_overlay.drawPoints.back(), g_overlay.drawPoints[0],
                      drawHintColor, 1.0f);
        }
      }
    }
  }

  // 天际线 (#2131): 线框编辑模式且有天空线框 → 浅蓝横线;
  // hover/拖动加亮 (交互在 input_handler, 拖动同步 weather 天际线参数)
  // (#10446: 无天空线框不显示 — 仅水面线框存在时也不显示)
  if (!editor::isEditorActive()) {
    ImVec2 sa, sb;
    if (skyLineSegmentScreen(sa, sb, centerX, centerY, dispW, dispH,
                             rotationDeg, flipH)) {
      bool act = g_overlay.skyLineHover || g_overlay.skyLineDragging;
      ImU32 skyCol = act ? IM_COL32(160, 228, 255, 240)
                         : IM_COL32(96, 190, 255, 190);
      dl->AddLine(sa, sb, skyCol, act ? 3.0f : 2.0f);
      ImVec2 mid((sa.x + sb.x) * 0.5f, (sa.y + sb.y) * 0.5f);
      dl->AddCircleFilled(mid, act ? 6.0f : 5.0f, skyCol);
    }
  }

}

bool findNearestAnchor(float mouseX, float mouseY, float centerX, float centerY,
                       float dispW, float dispH, float rotationDeg,
                       float grabRadius, int &outCurveIdx, int &outAnchorIdx,
                       bool flipH) {
  const auto &curves = g_overlay.currentCurves();
  float bestDist2 = grabRadius * grabRadius;
  bool found = false;

  for (size_t ci = 0; ci < curves.size(); ci++) {
    for (size_t ai = 0; ai < curves[ci].anchors.size(); ai++) {
      ImVec2 sp = normalizedToScreen(curves[ci].anchors[ai], centerX, centerY,
                                     dispW, dispH, rotationDeg, flipH);
      float dx = sp.x - mouseX;
      float dy = sp.y - mouseY;
      float dist2 = dx * dx + dy * dy;
      if (dist2 < bestDist2) {
        bestDist2 = dist2;
        outCurveIdx = (int)ci;
        outAnchorIdx = (int)ai;
        found = true;
      }
    }
  }
  return found;
}

// (#2838) 线框控制点 hover 提示 — 取代旧版进入控制点时的 toast 弹出
// (#2620/#2626)。状态驱动: hover 状态由 input_handler 限120Hz扫描维护,
// 经统一 uiTip 渲染(#2876 改 toast 面板: 按「弹出提示宽度」自动换行,
// 悬停期间同文本逐帧刷新仅延长时长, 弹出位置固定不跟随鼠标), 离开
// 控制点后按「弹出提示时长」消退。
// 操作进行中不显示(#2632 语义): 按住左键(拖拽点/移动线框)、按住右键
// (旋转线框)或正在绘制线框时隐藏。
void drawCurveAnchorHoverTip() {
    if (!g_overlay.visible || g_overlay.isDrawing ||
        g_overlay.isDraggingPoint || g_overlay.isDraggingCurve ||
        g_overlay.hoverCurveIdx < 0 || g_overlay.hoverAnchorIdx < 0)
        return;
    ImGuiIO &io = ImGui::GetIO();
    if (io.MouseDown[0] || io.MouseDown[1])
        return;
    // (#3489) 线框整体拖动已改为长按手势启动(无修饰键/快捷键),
    // 提示串固定为本地化"长按", 整句以%s占位i18n
    std::string dcSc = _("长按");
    char hint[256];
    // (#14715风主令) 矢量图控制点与普通线框控制点提示**分写**: 矢量图版
    // 尾部追加"Ctrl+滚轮调节压力, 按住Shift微调"(#14708交互); 普通线框版
    // 不变(普通线框压力无浓度语义不引导调压)
    const bool vecTip = editor::editorHoverCurveIsVector();
    if (vecTip) {
        // (#2759/#13520) 编辑器模式下选中集同时含线框与像素图层:
        // Ctrl拖控制点=像素联动变形, 提示尾部追加指引
        if (editor::isEditorActive() && editor::editorCurvePixelLinkSelected())
            snprintf(hint, sizeof(hint),
                     _("鼠标左键移动控制点，滚轮缩放，右键旋转，%s移动线框，Ctrl像素联动，Tab切换层级，Ctrl+滚轮调节压力，按住Shift微调"),
                     dcSc.c_str());
        else
            snprintf(hint, sizeof(hint),
                     _("鼠标左键移动控制点，滚轮缩放，右键旋转，%s移动线框，Tab切换层级，Ctrl+滚轮调节压力，按住Shift微调"),
                     dcSc.c_str());
    } else {
        if (editor::isEditorActive() && editor::editorCurvePixelLinkSelected())
            snprintf(hint, sizeof(hint),
                     _("鼠标左键移动控制点，滚轮缩放，右键旋转，%s移动线框，Ctrl像素联动，Tab切换层级"),
                     dcSc.c_str());
        else
            snprintf(hint, sizeof(hint),
                     _("鼠标左键移动控制点，滚轮缩放，右键旋转，%s移动线框，Tab切换层级"),
                     dcSc.c_str());
    }
    uiTip("%s", hint);
}

// ============================================================================
// 线框合并/去重 — Clipper2 多边形布尔运算(精确匹配范围)
//
// 合并(union):  同类型(objectKind+inverted)重叠线框 → 单条曲线
// 去重(difference): 其余线框裁掉与顶点线框的重叠部分(顶点线框自身不变)
// 流程: 曲线--Catmull-Rom采样(24段/弧,与渲染同源)-->闭合多边形
//       --Clipper布尔-->结果外轮廓-顶点来源(锚点保序+交点标记)-->锚点环重建
// ============================================================================

namespace {

// 归一化[0,1]坐标 鈫?Clipper整数域缩?2^20鈮?.05e6): 分辨率~9.5e-7,
// 4K图(3840px)上≈3.7e-3px, 远超像素级精度要求
constexpr int64_t kBoolScale = int64_t(1) << 20;
// 归一化²域重叠面积阈值 1e-8 ≈1000px图上0.01px² → 共享边/角点相触不误判
constexpr double kOverlapEpsNorm2 = 1e-8;

using ClipPath = Clipper2Lib::Path64;
using ClipPaths = Clipper2Lib::Paths64;

// 曲线→闭合采样多边形(Clipper整数域; 与渲染同源24段/弧Catmull-Rom, 矩形直线边)
// 规范化(Normalize): 识别器阴影/绘制抖动会使锚点环自交(蝴蝶结打结),
// NonZero填充下自交环有效面积缩水直至为空(渲染描边看似完整但布尔运算隐
// 身), 合并/去重时区域丢失。先对采样多边形Union自身 → 输出有效填充的
// 规范边界(可能多条子路径), 后续布尔/面积/重叠判定全部基于规范形状。
ClipPaths curveToClipPaths(const BezierCurve &c) {
  ClipPath raw;
  std::vector<ImVec2> pts = sampleClosedCurve(c.anchors, 24, c.isRect);
  if ((int)pts.size() >= 3) {
    raw.reserve(pts.size());
    for (const auto &p : pts)
      raw.push_back({(int64_t)std::llround((double)p.x * kBoolScale),
                     (int64_t)std::llround((double)p.y * kBoolScale)});
  }
  if (raw.size() < 3)
    return {};
  ClipPaths out = Clipper2Lib::Union(ClipPaths{raw},
                                     Clipper2Lib::FillRule::NonZero);
  return out;
}

// a∩b 重叠面积(归一化², 非负); 参数为规范化多路径
double intersectAreaNorm(const ClipPaths &a, const ClipPaths &b) {
  ClipPaths inter = Clipper2Lib::Intersect(a, b, Clipper2Lib::FillRule::NonZero);
  double area = 0;
  for (const auto &p : inter)
    area += Clipper2Lib::Area(p);
  return std::fabs(area) / ((double)kBoolScale * kBoolScale);
}

// 判定Clipper路径是否落在轴对齐矩形边界上(4顶点或带共线冗余点),
// 是则输出矩形4角(与输入同方向环绕) — union常保留共线顶点, 不能只看size==4
// 逐边必须轴对齐(水平或垂直) — 仅查"顶点都在bbox边上"不够:
// 正五/八边形凸多边形的每个顶点恰好都是某坐标极值 → 会被误判成
// 轴对齐矩形, 合并后blob细节全丢("合并只留矩形")。
bool axisAlignedRectFromPath(const ClipPath &path, ClipPath &out4) {
  if (path.size() < 4)
    return false;
  int64_t minX = INT64_MAX, maxX = INT64_MIN;
  int64_t minY = INT64_MAX, maxY = INT64_MIN;
  for (const auto &pt : path) {
    minX = std::min(minX, pt.x);
    maxX = std::max(maxX, pt.x);
    minY = std::min(minY, pt.y);
    maxY = std::max(maxY, pt.y);
  }
  // 所有点必须位于4条边界边之一?
  for (const auto &pt : path) {
    if (pt.x != minX && pt.x != maxX && pt.y != minY && pt.y != maxY)
      return false;
  }
  // 每条边必须水平或垂直(斜边=非轴对齐多边? 立即拒绝)
  int n = (int)path.size();
  for (int i = 0; i < n; i++) {
    const auto &a = path[i];
    const auto &b = path[(i + 1) % n];
    if (a.x != b.x && a.y != b.y)
      return false;
  }
  out4 = {{minX, minY}, {maxX, minY}, {maxX, maxY}, {minX, maxY}};
  return true;
}

// ============================================================================
// 顶点溯源(Vertex Trace) — 非重叠区域控制点保持原样:
// 布尔结果轮廓 = 输入轮廓子集 + 新交点。结果顶点逐来源:
//   命中原锚?鈫?保留精确原坐?非重叠区域控制点原样)
//   命中普通采样点(Catmull-Rom细分点) → 删除(锚点由原锚点+Catmull-Rom重现)
//   其余 鈫?新交?鈫?保留(重叠边界)
// 结果锚点总数受预算控制 ≤ 3×输入锚点总数, 超出tracedAnchorLoop
// ============================================================================

// 整数域坐标 → 哈希key(坐标非负, [0,2^20])
inline int64_t traceKey(int64_t x, int64_t y) { return (x << 32) | y; }
inline int64_t traceKey(const Clipper2Lib::Point64 &p) {
  return traceKey(p.x, p.y);
}

struct VertexTrace {
  std::unordered_map<int64_t, ImVec2> anchors;     // 原锚?鈫?精确原坐?
  std::unordered_set<int64_t> rectAnchors;         // isRect输入锚点(直角规则)
  std::unordered_map<int64_t, ImVec2> baseAnchors; // 去重: base(切割)曲线锚点 鈫?
                                                   // 精确坐标(重叠边界完全复用)
  std::unordered_map<int64_t, float> anchorTurn;   // 锚点key 鈫?原曲线转向cos
                                                    // (弦向, cat0"用户折角原貌"
                                                    // 判据 + 双点化判据用原弦向 →
                                                    // bool轮廓邻居被删后斜率
                                                    // 方向会误判, 必须查原曲线)
  std::unordered_set<int64_t> twinMembers;         // 原曲线重合成对(结构本体)
                                                   // 鈥?CR为C1连续样条, 非重合锚
                                                    // 点处切线恒连续, 唯一切向为两
                                                    // 连续点V,V重合 → "折角结构
                                                   // 构本?的本质判? 矩形?
                                                    // C,C是命中双点化恢复结构,
                                                   // 稀疏平滑弧?8锚圆弦向
                                                   // 72.7掳/cos0.298假锐?非成?
                                                   // (不双点化, 弧原貌CR恒等)
  std::unordered_set<int64_t> samples;             // 普通采样点(非锚点, 删除)
  std::unordered_map<int64_t, int> sampleOwner;    // 采样点key 鈫?属主曲线序号
  std::vector<ClipPaths> memberBorders;            // 各组员曲线的规范化采?
                          // 多边形→交点确认: samples命中顶点若位于非所属
                          // 组员的边界上 → 两曲线真交点(交点坐标可能恰好撞上
                          // 本曲线采样序列, 如L形整坐标场景), 必须判cat1保留
  int inputAnchors = 0; // 输入锚点总数(预算 = 3×此值)
  int budget = 0;       // >0 = 显式预算(去重: 被裁线框锚点数+6)

  // 采样并登记一条曲线的锚点/采样点?
  // asBase=true(去重): 锚点注册到 baseAnchors → 结果轮廓命中时精确复用 base
  // 控制点: 重叠处且非交叉处的控制点必须完全复用重叠线框控制点,
  // 重叠边界与 base 原曲线逐段 CR 恒等 → 两条线框严丝合缝;
  // base 的采样点同样注册 samples(轮廓中 base 弧段顶点须判为采样点删除,
  // 否则全误判为"新交点导致双点化爆点。
  void addCurve(const BezierCurve &c, bool asBase = false, int owner = 0) {
    std::vector<ImVec2> pts = sampleClosedCurve(c.anchors, 24, c.isRect);
    if ((int)pts.size() < 3)
      return;
    inputAnchors += (int)c.anchors.size();
    int na = (int)c.anchors.size();
    for (int i = 0; i < na; i++) {
      const auto &a = c.anchors[(size_t)i];
      int64_t k = traceKey((int64_t)std::llround((double)a.x * kBoolScale),
                           (int64_t)std::llround((double)a.y * kBoolScale));
      if (asBase) {
        baseAnchors[k] = a; // 重叠边界控制点完全复用base
      } else {
        anchors[k] = a;
        if (c.isRect)
          rectAnchors.insert(k); // isRect锚点: 直角双点化规则(cat3)
      }
      // 原曲线转?双点化判?: 跳过零长邻居(重合双点结构)取最近有效邻?
      // 并登记该锚点是否已是重合成对成员 已是 V,V 结构则无需再补点)
      auto skipCoincident = [&](int j, int step) {
        for (int guard = 0; guard < na; guard++) {
          if (std::fabs(c.anchors[(size_t)j].x - a.x) > 1e-9f ||
              std::fabs(c.anchors[(size_t)j].y - a.y) > 1e-9f)
            return j;
          j = (j + step + na) % na;
        }
        return i;
      };
      int jp = skipCoincident((i - 1 + na) % na, -1);
      int jn = skipCoincident((i + 1) % na, 1);
      const ImVec2 &P = c.anchors[(size_t)jp];
      const ImVec2 &N = c.anchors[(size_t)jn];
      float inx = a.x - P.x, iny = a.y - P.y;
      float outx = N.x - a.x, outy = N.y - a.y;
      float li = std::sqrt(inx * inx + iny * iny);
      float lo = std::sqrt(outx * outx + outy * outy);
      anchorTurn[k] =
          (li < 1e-12f || lo < 1e-12f)
              ? 1.0f
              : (inx * outx + iny * outy) / (li * lo);
      // 重合对成员登记(成员1): skipCoincident 跳过即说明邻锚与本锚重合 →
      // 该锚点是 V,V 折角结构本体(如矩形6点结构的角点C,C)
      if (jp != (i - 1 + na) % na || jn != (i + 1) % na)
        twinMembers.insert(k);
    }
    for (const auto &p : pts) {
      int64_t k = traceKey((int64_t)std::llround((double)p.x * kBoolScale),
                           (int64_t)std::llround((double)p.y * kBoolScale));
      // base 锚点不进 samples → 否则轮廓分类时 samples 优先命中会把
       // base 锚点判为采样点删? 重叠边界复用失效
      if (!anchors.count(k) && !baseAnchors.count(k)) {
        samples.insert(k);
        sampleOwner[k] = owner;
      }
    }
    memberBorders.push_back(pts.size() >= 3
                                ? Clipper2Lib::Union(
                                      ClipPaths{[&] {
                                        ClipPath raw;
                                        raw.reserve(pts.size());
                                        for (const auto &p : pts)
                                          raw.push_back(
                                              {(int64_t)std::llround(
                                                   (double)p.x * kBoolScale),
                                               (int64_t)std::llround(
                                                   (double)p.y * kBoolScale)});
                                        return raw;
                                      }()},
                                      Clipper2Lib::FillRule::NonZero)
                                : ClipPaths{});
    // memberBorders[owner] = 该组员规范化采样多边形(与curveToClipPaths同源)
  }
};
// ============================================================================
// 源锚点环重建v4: 交叉处贝塞尔拐角精确拟合 + 直角4控制点 + 禁折线
// 渲染即定? 曲线形状 鈮?centripetal CR(锚点序列) 鈫?锚点序列不变⇒形状恒等?
// 顶点分类(布尔输出顶点逐来源):
//   0=原生点, 精确原坐标原样输出 — 非重叠且非交叉处控制点绝不改变;
//     采样点全删, 锚点间弧段由 CR 公式从原锚点重现(渲染即定义, 零采样损失)
//   1=布尔新交点: 输出 V,V 双点(2个新控制点≈"交叉多出~4个") → 双点使 V 段
//     入/出切线各精确沿所在边方向 → 折角锐利且曲线精确经过交点坐标
//   2=采样? 全删(CR重现, 折线采样点无存在价?鈥?禁折线的锚点级含?
//   3=isRect锚点: 转向角≤5°时双点化 → 与邻边锚点构成每直角4控制点结构;
//     共线直边锚点(turn鈮?)单点保留(CR共线切线=精确直线, 原样不改)
//   4=base锚点(去重): 精确复用 base 控制点, 转向角≤60°(base矩形角等锐折角
//     双点化贴 base 直角; 平滑弧锚点单点 → CR 逐段恒等重现 base 曲线
// 双点与共线锚点链的 CR 段切线全沿边方向 → 直线边精确无鼓包(禁折线且禁
// 圆角化)。禁止任何均化/补点/注入/预算分配 → 交叉处之外零新增控制点。
// ============================================================================
// 弦高容差(归一?: 交叉过渡区弧?RDP 留点阈?(~8px@4K / 2px@1000px)
constexpr float kRdpEps = 0.002f;

// RDP 自适应修形(迭代栈式): 采样运行段[s..e](两端固定顶点a/b)相对弦的最大
// 弦高 > kRdpEps 时留最远点并递归细分 → 弧处按圆环留最少点、误差归零。
// 仅用于含交点/base锚点端的过滤区弧段: 弦被交点裁断后两端原锚点的 CR
// 对侧参考点丢失, 不垫点则稀疏锚点弧 CR 切线塌弧(凸弧消失)銆?
void rdpKeep(const std::vector<ImVec2> &coord, std::vector<char> &keep, int s,
             int e, int a, int b) {
  if (e < s)
    return;
  std::vector<std::tuple<int, int, int, int>> st; // (s, e, a, b)
  st.push_back({s, e, a, b});
  while (!st.empty()) {
    auto [cs, ce, ca, cb] = st.back();
    st.pop_back();
    if (ce < cs)
      continue;
    const ImVec2 &A = coord[(size_t)ca];
    const ImVec2 &B = coord[(size_t)cb];
    float vx = B.x - A.x, vy = B.y - A.y;
    float L = std::sqrt(vx * vx + vy * vy);
    float dMax = 0;
    int farIdx = -1;
    if (L > 1e-9f) {
      for (int k = cs; k <= ce; k++) {
        float d = std::fabs(vy * (coord[(size_t)k].x - A.x) -
                            vx * (coord[(size_t)k].y - A.y)) /
                  L;
        if (d > dMax) {
          dMax = d;
          farIdx = k;
        }
      }
    }
    if (dMax > kRdpEps && farIdx >= 0) {
      keep[(size_t)farIdx] = 1;
      st.push_back({cs, farIdx - 1, ca, farIdx});
      st.push_back({farIdx + 1, ce, farIdx, cb});
    }
  }
}

std::vector<ImVec2> tracedAnchorLoop(const ClipPath &path,
                                     const VertexTrace &t) {
  int m = (int)path.size();
  if (m < 3)
    return {};
  // 1. 顶点分类 + 精确坐标还原(锚点类替换为原坐标, Clipper只有量化值)
  std::vector<ImVec2> coord((size_t)m);
  std::vector<char> cat((size_t)m);
  std::vector<float> origTurn((size_t)m, 2.0f); // 原曲线转向cos(2=未知)
  std::vector<char> twinM((size_t)m, 0); // 原曲线重合成对(结构本体)
  for (int i = 0; i < m; i++) {
    const auto &v = path[(size_t)i];
    int64_t k = traceKey(v);
    ImVec2 p{(float)((double)v.x / kBoolScale),
             (float)((double)v.y / kBoolScale)};
    auto it = t.anchors.find(k);
    if (it != t.anchors.end()) {
      coord[(size_t)i] = it->second; // 原生锚点精确原坐标
      cat[(size_t)i] = t.rectAnchors.count(k) ? 3 : 0;
    } else {
      auto ib = t.baseAnchors.find(k);
      if (ib != t.baseAnchors.end()) {
        coord[(size_t)i] = ib->second; // base控制点精确复用 —
                                       // 优先级高于samples(base锚点同key
                                       // 也是base采样? 不得判为采样删除)
        cat[(size_t)i] = 4;
      } else if (t.samples.count(k)) {
        // 交点确认: 该坐标若位于"非所属组员曲线的边界上 → 两曲线真交点
        // (交点坐标可能恰好撞上本曲线采样序列, 如L形整坐标场景) → cat1保留;
        // 否则为普通采样点 鈫?cat2删除(CR由锚点重?
        coord[(size_t)i] = p;
        bool junction = false;
        auto oit = t.sampleOwner.find(k);
        int myOwner = oit != t.sampleOwner.end() ? oit->second : -1;
        for (size_t mi = 0; mi < t.memberBorders.size() && !junction; mi++) {
          if ((int)mi == myOwner || mi >= t.memberBorders.size())
            continue;
          for (const auto &mp : t.memberBorders[mi]) {
            int en = (int)mp.size();
            for (int e = 0; e < en && !junction; e++) {
              const auto &a = mp[(size_t)e];
              const auto &b = mp[(size_t)((e + 1) % en)];
              // P 在a→b 线段上(整数域精确): 叉积0 + 参数范围
              int64_t abx = b.x - a.x, aby = b.y - a.y;
              int64_t apx = v.x - a.x, apy = v.y - a.y;
              int64_t crossv = abx * apy - aby * apx;
              if (crossv != 0)
                continue;
              int64_t dot = abx * apx + aby * apy;
              int64_t L2 = abx * abx + aby * aby;
              if (dot >= 0 && dot <= L2)
                junction = true;
            }
          }
        }
        cat[(size_t)i] = junction ? 1 : 2;
      } else {
        coord[(size_t)i] = p; // 布尔新交?非采样点、非已知锚点)
        cat[(size_t)i] = 1;
      }
    }
    auto iturn = t.anchorTurn.find(k);
    if (iturn != t.anchorTurn.end())
      origTurn[(size_t)i] = iturn->second; // 原曲线转?双点化判?
    if (t.twinMembers.count(k))
      twinM[(size_t)i] = 1; // V,V拐角结构本体
  }
  // 闭合路径首尾重复顶点(归一化坐标一致) 去掉尾部
  while (m > 1 && std::fabs(coord[0].x - coord[(size_t)m - 1].x) < 1e-9f &&
         std::fabs(coord[0].y - coord[(size_t)m - 1].y) < 1e-9f)
    m--;
  if (m < 3)
    return {};
  // 2. 采样运行段(cat==2)处理:
  //    a) 两端含原锚点(0/3/4) → 全删: 原生点序列不变, CR逐段恒等重现原
  //       曲线(非交叉处零新增控制点 — "非重叠非交叉处禁止改变",
  //       重叠切割段完全复用原线框控制点)
  //    b) 两端均交点(1) → RDP自适应修型垫点(交叉过渡区): 跨窗短弧段两端
  //       无锚点可复用, 不垫点CR塌弧(15e凸弧消失教训); 垫点在原弧上=
  //       CR过点拟合, 弧处最少点直处归零(直线段弦高自然不补)
  std::vector<char> keep((size_t)m, 0);
  {
    int start = 0;
    while (start < m && cat[(size_t)start] == 2)
      start++;
    if (start == m) {
      for (int q = 0; q < m; q++) // 源完全miss: 全保留保证轮廓有效
        keep[(size_t)q] = 1;
    } else {
      int prevFix = start;
      for (int cnt = 1; cnt <= m; cnt++) {
        int idx = (start + cnt) % m;
        if (cat[(size_t)idx] == 2)
          continue;
        if ((prevFix + 1) % m != idx) { // prevFix→idx 之间是采样运行段
          char lc = cat[(size_t)prevFix], rc = cat[(size_t)idx];
          // 以"两端均为交点"的跨界段(无原锚点可复用, 直线
          // 段弦高自然不补/短弧段补点保留(交叉过渡区允许的新点)才RDP填
          // 原生点端参与([锚→锚]/[锚→交])一律不填 → 填采样点=非交叉处
          // 新造控制点(椭圆弧上分出FOREIGN型点), 且锚点序列要求渲染→弧形
          // 偏离原线框("折线感")。恒等重现, 锚点间原弧由 CR 逐段精确重现
          if (lc == 1 && rc == 1)
            rdpKeep(coord, keep, (prevFix + 1) % m, (idx - 1 + m) % m,
                    prevFix, idx);
        }
        prevFix = idx;
      }
    }
  }
  // 3. 固定点收?cat!=2)
  std::vector<int> fixed;
  fixed.reserve((size_t)m);
  for (int i = 0; i < m; i++)
    if (cat[(size_t)i] != 2)
      fixed.push_back(i);
  int nf = (int)fixed.size();
  if (nf < 3) {
    // 异常防御: 源完全miss(固定点<3) → 全顶点保留保证轮廓有效
    std::vector<ImVec2> out;
    out.reserve((size_t)m);
    for (int i = 0; i < m; i++)
      out.push_back(coord[(size_t)i]);
    return out;
  }
  // 4. 输出环构建(环序): 固定点+ RDP修型垫点(cat2, 单点)
  std::vector<int> ring;
  ring.reserve((size_t)nf + 8);
  for (int i = 0; i < m; i++)
    if (cat[(size_t)i] != 2 || keep[(size_t)i])
      ring.push_back(i);
  int nr = (int)ring.size();
  if (nr < 3) {
    // 异常防御: 输出环<3(源完全miss) → 全顶点保留保证轮廓有效
    std::vector<ImVec2> out;
    out.reserve((size_t)m);
    for (int i = 0; i < m; i++)
      out.push_back(coord[(size_t)i]);
    return out;
  }
  // 预算控制: 输出总数(最坏: 全部固定点双点化)超预算时等间隔抽稀
  // 垫点 → 固定点双点结构不动, 只削减修型垫点(正常场景远低于预算)
  int budget = t.budget > 0 ? t.budget : std::max(3 * t.inputAnchors, 12);
  int pads = nr - nf;
  if (nr + nf > budget && pads > 0) {
    int allowPads = std::max(budget - 2 * nf, 0);
    if (pads > allowPads) {
      int step = allowPads > 0 ? pads / allowPads : INT_MAX;
      int seen = 0;
      std::vector<int> ring2;
      ring2.reserve(ring.size());
      for (int ri = 0; ri < nr; ri++) {
        int i = ring[(size_t)ri];
        if (cat[(size_t)i] == 2) {
          if (seen++ % step == 0) // 等间隔保留垫?
            ring2.push_back(i);
        } else {
          ring2.push_back(i);
        }
      }
      ring = std::move(ring2);
      nr = (int)ring.size();
    }
  }
  // 5. 双点化输?cat1真折角双?缓交点单?/ cat3 原转?5掳 / cat4 原转?
  //    >60°): 判据用原曲线转向而非bool轮廓邻居方向 → 直边上保留的原锚点
  //    其轮廓邻居中段采样点已删, 是最远点, 法线斜穿会误判转折导致双点化开
  //    花。原转向描述锚点在原线框中的真实几何属性(直边点turn≈1不双点化,
  //    直角/锐角点双点化=折角结构), 与邻居稀疏无关
  auto turnCos = [&](int a, int i, int b) {
    const ImVec2 &P = coord[(size_t)a];
    const ImVec2 &C = coord[(size_t)i];
    const ImVec2 &N = coord[(size_t)b];
    float inx = C.x - P.x, iny = C.y - P.y;
    float outx = N.x - C.x, outy = N.y - C.y;
    float li = std::sqrt(inx * inx + iny * iny);
    float lo = std::sqrt(outx * outx + outy * outy);
    if (li < 1e-12f || lo < 1e-12f)
      return 1.0f; // 零长?无转?
    return (inx * outx + iny * outy) / (li * lo);
  };
  // 6. 双点化输?+ 近距稀?
  //    cat1 交点: 轮廓转向>18°(真折角) → V,V双点精确拟合折角; 缓过渡≤18°,
  //    近平行边/相切式圆滑 → 单点保坐标(CR过点+方向连续平滑) → 一律双点
  //    会在缓交点制造方向硬突变("位置重复的控制点+视觉折痕, 与原曲线不匹
  //    配" — 复核反馈)
  //    判为交叉折角顶点(如整坐标直角交点) → 双点化 tcLoop阈值0.5而非0.95 →
  //    弦上锚点的环邻居是隔段弦(弦切向差随锚点稀疏度增大, 8锚圆22.5°),
  //    0.95会把全部弦锚点误双点化(折线感/面积缩水+恒等破坏)
  //    稀疏下 RDP垫点(cat2)与邻居贴近kMinSpacing时删垫点 → 消除"位置重复
  //    的控制点"; 固定点与V,V设计性重合拐角结构本体)保留
  struct OutPt {
    ImVec2 p;
    char cat;
  };
  constexpr float kJunctionTwinCos = 0.95f;  // ≈18°: 纯交点cat1双点化阈值
  constexpr float kAnchorTwinCos = 0.5f;     // 鈮?0掳: 锚点型tcLoop锐折阈?
  constexpr float kMinSpacing = 0.006f;      // 贴对稀释阈值(~6px@1000px图)
  constexpr float kJunctionExtraTurnRad = 0.262f; // ≈15°: 超额转折双点化阈值
      // 轮廓转折超过原曲线自身弦向转角15°以上 = 交叉折角顶点(见统一判据)
  std::vector<OutPt> out;
  out.reserve((size_t)nr * 2);
  for (int ri = 0; ri < nr; ri++) {
    int i = ring[(size_t)ri];
    char c = cat[(size_t)i];
    float tcLoop = turnCos(ring[(size_t)(ri - 1 + nr) % nr], i,
                           ring[(size_t)(ri + 1) % nr]);
    bool twin = false;
    if (c == 1) {
      twin = tcLoop < kJunctionTwinCos; // 真折角双? 缓过渡单点平?
    } else if (c == 0 || c == 3 || c == 4) {
      // 统一判据: ①结构本体 原曲线重合成对(矩形角V,C)→双点化修
      // 按控制点折角结构 ①超额转折: 轮廓转折显著超过原曲线自身弦向转角
      // (>15°) → 该锚点在结果轮廓中承担了额外折角=交叉折角顶点→双点化精
      // 确拟合。数学区别: 阶梯形交点撞矩形边锚点整坐标(轮廓90°真折 vs 原
      // 直边0°转折, merge-transitive 4角圆滑面积2.9%教训)→双点化 ✗ 8锚
      // 圆弧锚隔段弦72.7°割线角 vs 原弦向转角≈2.7°→超额15°→不双点化保持原
      // 貌CR恒等, "弧线中重叠控制点折线) ✗ 用户锐弯锚点原貌(自身
      // 转折≥轮廓转折→不双点化✓。溯源miss(origTurn未知)退化为按轮廓拐
      // 折判?tcLoop<kAnchorTwinCos)
      float tcOrig0 = origTurn[(size_t)i];
      float turnLoop = std::acos(std::clamp(tcLoop, -1.0f, 1.0f));
      float turnOrig = std::acos(std::clamp(tcOrig0, -1.0f, 1.0f));
      twin = twinM[(size_t)i] != 0 ||
             (tcOrig0 > 1.5f
                  ? (tcLoop < kAnchorTwinCos) // 源miss兜底: 轮廓锐折
                  : (turnLoop > turnOrig + kJunctionExtraTurnRad));
    }
    out.push_back({coord[(size_t)i], c});
    if (twin)
      out.push_back({coord[(size_t)i], c}); // 折角双点: 入/出切线各沿边方向
  }
  // 近距稀释: 垫点(cat2)与邻居贴近kMinSpacing → 删垫点 → 消除"位置重复的"
  // 控制点(视觉折痕/折线感); 固定点与V,V设计性重合拐角结
  // 结构本体)保留 → 双固定点贴对是折角精确拟合的设计结构, 不是冗余
  for (int pass = 0; pass < 8 && out.size() > 3; pass++) {
    bool changed = false;
    for (size_t i = 0; i < out.size(); i++) {
      size_t j = (i + 1) % out.size();
      float dx = out[i].p.x - out[j].p.x, dy = out[i].p.y - out[j].p.y;
      if (dx * dx + dy * dy >= kMinSpacing * kMinSpacing)
        continue;
      int del = -1;
      if (out[i].cat == 2 && out[j].cat != 2)
        del = (int)i;
      else if (out[j].cat == 2 && out[i].cat != 2)
        del = (int)j;
      else if (out[i].cat == 2 && out[j].cat == 2)
        del = (int)j;
      if (del < 0)
        continue; // 双固定点贴对(如V,V折角结构本体)保留
      out.erase(out.begin() + del);
      changed = true;
      break;
    }
    if (!changed)
      break;
  }
  std::vector<ImVec2> result;
  result.reserve(out.size());
  for (const auto &o : out)
    result.push_back(o.p);
  return result;
}

// 单条布尔结果轮廓 → BezierCurve(trace锚点保序重建): 轴对齐矩形特别
// (isRect=16点直角贝塞尔结构) + 源锚点环miss(交叉处双点, 禁折线);
// 退?<3锚点)返回false
bool clipPathToCurve(const ClipPath &poly, const BezierCurve &attrs,
                     const VertexTrace &trace, BezierCurve &out) {
  BezierCurve c = attrs; // 继承inverted/physics/objectKind
  ClipPath rect4;
  if (axisAlignedRectFromPath(poly, rect4)) {
    c.anchors.clear();
    for (const auto &pt : rect4)
      c.anchors.push_back({(float)((double)pt.x / kBoolScale),
                           (float)((double)pt.y / kBoolScale)});
    // 每直角4控制点贝塞尔结构(精确直角, 禁折线)
    c.anchors = rectCornerBezierAnchors(c.anchors);
    c.isRect = true;
  } else {
    std::vector<ImVec2> loop = tracedAnchorLoop(poly, trace);
    if (loop.size() < 3)
      return false;
    // merged/dedup output hard cap too — ceil-step
    // uniform downsampling, same as curveAutoFitContour step 11c. Budgeted
    // traces (3x input / N+6) can still exceed 256 with dense inputs.
    if (loop.size() > kWireframeMaxAnchors) {
      std::vector<ImVec2> ds;
      ds.reserve(kWireframeMaxAnchors + 1);
      const size_t n = loop.size();
      const size_t step = (n + kWireframeMaxAnchors - 1) / kWireframeMaxAnchors;
      for (size_t i = 0; i < n; i += step)
        ds.push_back(loop[i]);
      loop = std::move(ds);
    }
    c.anchors = std::move(loop);
    c.isRect = false;
  }
  if (c.anchors.size() < 3)
    return false;
  out = std::move(c);
  return true;
}

// 递归收集PolyTree全部非洞外轮?每个连通分量一?:
// 根→外轮廓(L1)→洞(L2)→洞中之岛(L3,仍非洞); 洞=base嵌入区域,
// 单曲线无法表达环 → 取外轮廓, mask语义无损(洞区域base已覆盖)
void collectOutlines(const Clipper2Lib::PolyPath64 &node,
                     std::vector<const Clipper2Lib::PolyPath64 *> &out) {
  for (size_t i = 0; i < node.Count(); i++) {
    const Clipper2Lib::PolyPath64 *child = node.Child(i);
    if (!child->IsHole())
      out.push_back(child);
    collectOutlines(*child, out);
  }
}

} // namespace

int curveMergeOverlapping(std::vector<BezierCurve> &curves, int idx,
                          const std::vector<uint8_t> *allowed) {
  if (idx < 0 || idx >= (int)curves.size())
    return -1;
  if (curves[idx].anchors.size() < 3)
    return -1;
  // (#14734风主令) H/X仅支持闭合线框: 非闭合曲线不参与(保持不动) —
  // 开放路径进布尔并集会被吸收删除/边界混乱(非闭合曲线消失根因)
  if (curves[idx].open)
    return -1;
  // (#2778) 作用域掩码: 目标线框自身不在允许集 → 不操作(调用方提示)
  if (allowed && (idx >= (int)allowed->size() || !(*allowed)[idx]))
    return -2;
  const BezierCurve base = curves[idx]; // 值拷贝=属性基准
  const ClipPaths basePaths = curveToClipPaths(base);
  if (basePaths.empty())
    return -1;

  // 1. 同类型(objectKind+inverted)候选(#2778: 仅掩码允许的曲线参与)
  const int n = (int)curves.size();
  std::vector<int> candIdx;
  std::vector<ClipPaths> candPath;
  for (int j = 0; j < n; j++) {
    if (j == idx)
      continue;
    if (allowed && j < (int)allowed->size() && !(*allowed)[j])
      continue;
    const BezierCurve &c = curves[j];
    if (c.anchors.size() < 3)
      continue;
    // (#14734) 非闭合曲线不参与合并(保持不动)
    if (c.open)
      continue;
    if (c.objectKind != base.objectKind || c.inverted != base.inverted)
      continue;
    ClipPaths cp = curveToClipPaths(c);
    if (cp.empty())
      continue;
    candIdx.push_back(j);
    candPath.push_back(std::move(cp));
  }

  // 2. 传递闭包(BFS): 与base连通(直接或经其他组员传递重叠)的同类型线框全组
  //    → 保证不论从组内哪个控制点触发, 合并结果一致(对称性)
  std::vector<int> group{idx};
  std::vector<ClipPaths> groupPath{basePaths};
  std::vector<char> inGroup(n, 0);
  inGroup[idx] = 1;
  for (size_t gi = 0; gi < group.size(); gi++) {
    for (size_t ci = 0; ci < candIdx.size(); ci++) {
      int j = candIdx[ci];
      if (inGroup[j])
        continue;
      if (intersectAreaNorm(groupPath[gi], candPath[ci]) > kOverlapEpsNorm2) {
        inGroup[j] = 1;
        group.push_back(j);
        groupPath.push_back(candPath[ci]);
      }
    }
  }
  if (group.size() == 1)
    return 0; // 无同类型重叠
  // 即将修改 → 撤销快照(编辑器模式为no-op, 由editorNotify统一历史管理)
  g_overlay.pushUndo();

  // 3. 并集(union): 全组(各成员规范化子路径摊平) → PolyTree;
  //    组连通⇒并集连通; 环形交叉产生的洞用单条曲线表达不了 → 取最大外轮廓
  ClipPaths allPaths;
  for (const auto &gp : groupPath)
    allPaths.insert(allPaths.end(), gp.begin(), gp.end());
  Clipper2Lib::PolyTree64 solution;
  Clipper2Lib::BooleanOp(Clipper2Lib::ClipType::Union,
                         Clipper2Lib::FillRule::NonZero, allPaths, ClipPaths(),
                         solution);
  const Clipper2Lib::PolyPath64 *best = nullptr;
  double bestArea = 0;
  for (size_t i = 0; i < solution.Count(); i++) {
    const Clipper2Lib::PolyPath64 *child = solution.Child(i);
    double a = std::fabs(Clipper2Lib::Area(child->Polygon()));
    if (a > bestArea) {
      bestArea = a;
      best = child;
    }
  }
  if (!best)
    return 0;

  // 4. 锚点保序重建: trace=组内全部线框(结果轮廓顶点来源回原锚点)
  VertexTrace trace;
  for (size_t gi = 0; gi < group.size(); gi++)
    trace.addCurve(curves[group[gi]], /*asBase=*/false, (int)gi);
  BezierCurve merged;
  if (!clipPathToCurve(best->Polygon(), base, trace, merged))
    return 0;

  // 5. 提交: 待删索引降序排列后从大到小删(BFS序非升序, 防删除时索引偏移);
  //    删除小于idx的成员会使base位置左移 鈥?计算偏移后原位放合并结果
  std::vector<int> doomed(group.begin() + 1, group.end());
  std::sort(doomed.begin(), doomed.end(), std::greater<int>());
  int shift = 0;
  for (int j : doomed) {
    curves.erase(curves.begin() + j);
    if (j < idx)
      shift++;
  }
  curves[idx - shift] = std::move(merged);
  return (int)doomed.size();
}

int curveDedupOverlapping(std::vector<BezierCurve> &curves, int idx,
                          const std::vector<uint8_t> *allowed) {
  if (idx < 0 || idx >= (int)curves.size())
    return -1;
  if (curves[idx].anchors.size() < 3)
    return -1;
  // (#14734风主令) H/X仅支持闭合线框: 非闭合曲线不参与(保持不动)
  if (curves[idx].open)
    return -1;
  // (#2778) 作用域掩码: 目标线框自身不在允许集 → 不操作(调用方提示)
  if (allowed && (idx >= (int)allowed->size() || !(*allowed)[idx]))
    return -2;
  const BezierCurve base = curves[idx]; // 自身不变
  const ClipPaths basePaths = curveToClipPaths(base);
  if (basePaths.empty())
    return -1;

  // 预扫描: 存在重叠才做撤销快照(避免无变化时污染撤销栈)
  bool anyOverlap = false;
  for (int j = 0; j < (int)curves.size() && !anyOverlap; j++) {
    if (j == idx || curves[j].anchors.size() < 3)
      continue;
    if (curves[j].open)
      continue;   // (#14734) 非闭合曲线不参与
    if (allowed && j < (int)allowed->size() && !(*allowed)[j])
      continue;   // (#2778) 掩码外曲线不参与
    ClipPaths cp = curveToClipPaths(curves[j]);
    if (!cp.empty() && intersectAreaNorm(basePaths, cp) > kOverlapEpsNorm2)
      anyOverlap = true;
  }
  if (!anyOverlap)
    return 0;
  g_overlay.pushUndo(); // 编辑器模式为no-op, 由editorNotify统一历史管理

  int changed = 0;
  bool deletedWater = false;
  // 从后往前: 裁剪会使1条→N条(插入)或删除, 倒序保证索引稳定
  for (int j = (int)curves.size() - 1; j >= 0; j--) {
    if (j == idx)
      continue;
    const BezierCurve c = curves[j];
    if (c.anchors.size() < 3)
      continue;
    if (c.open)
      continue;   // (#14734) 非闭合曲线保持不动
    if (allowed && j < (int)allowed->size() && !(*allowed)[j])
      continue;   // (#2778) 掩码外曲线保持原样
    const ClipPaths cpPaths = curveToClipPaths(c);
    if (cpPaths.empty())
      continue;
    if (intersectAreaNorm(basePaths, cpPaths) <= kOverlapEpsNorm2)
      continue;

    // diff = c − base (精确匹配范围); trace=c自身(非重叠区锚点保序)
    Clipper2Lib::PolyTree64 sol;
    Clipper2Lib::BooleanOp(Clipper2Lib::ClipType::Difference,
                           Clipper2Lib::FillRule::NonZero, cpPaths, basePaths,
                           sol);
    std::vector<const Clipper2Lib::PolyPath64 *> outlines;
    collectOutlines(sol, outlines);

    VertexTrace trace;
    trace.addCurve(c, /*asBase=*/false, /*owner=*/0);    // 被裁线框锚点溯源保留
    trace.addCurve(base, /*asBase=*/true, /*owner=*/1);  // base锚点注册复用?
    // 重叠处且非交叉的控制点完全复用重叠线框控制点 — 重叠边界
    // 与base原曲线逐段CR恒等, 两条线框严丝合缝)
    trace.budget = (int)c.anchors.size() + 6; // 去重锚点数 ≤ N+6
    std::vector<BezierCurve> parts;
    parts.reserve(outlines.size());
    for (const auto *o : outlines) {
      BezierCurve nc;
      if (clipPathToCurve(o->Polygon(), c, trace, nc)) // 继承属?
        parts.push_back(std::move(nc));
    }
    if (parts.empty()) {
      // 完全被base覆盖 鈫?删除
      if (c.objectKind == ObjectKind::Water)
        deletedWater = true;
      curves.erase(curves.begin() + j);
    } else {
      // 1条→N条(需要时自动添加控制点): 首条原位替换, 其余紧随插入
      curves[j] = std::move(parts[0]);
      for (size_t k = 1; k < parts.size(); k++)
        curves.insert(curves.begin() + j + (int)k, std::move(parts[k]));
    }
    changed++;
  }
  // 被删的是水面线框且删后已无其余水面 → 清除自动水波粒子(同deleteCurve)
  if (deletedWater && !hasWaterSurfaceCurves() && particles::g_particleUI)
    particles::g_particleUI->clearWaterRippleParticles();
  return changed;
}

// ============================================================================
// 天气系统 per-image 桥 (weather_system.cpp 经 extern 声明调用 — 主线程)
// ============================================================================
bool weatherLoadFromOverlay(const std::string &path) {
  if (path.empty())
    return false;
  // 键路径规范化 (loadFromJson 建键 = dir + "/" + fname, 正斜杠)
  std::string key = path;
  for (auto &c : key)
    if (c == '\\')
      c = '/';
  auto it = g_overlay.imageWeather.find(key);
  if (it == g_overlay.imageWeather.end() || it->second.empty())
    return false;
  weather::Params p;
  if (!weather::paramsFromJsonString(it->second, p))
    return false;
  weather::mutateParams([&p](weather::Params& dst) { dst = p; });   // 整体原子发布
  return true;
}

bool weatherSaveToOverlay(const std::string &path, const std::string &jsonStr) {
  if (path.empty())
    return false;
  std::string key = path;
  for (auto &c : key)
    if (c == '\\')
      c = '/';
  g_overlay.imageWeather[key] = jsonStr;
  g_overlay.save(path);
  return true;
}

std::string weatherCurrentImage() { return g_overlay.currentImage; }
