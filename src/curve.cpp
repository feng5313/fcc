#include "curve.h"
#include "clipper2/clipper.h" // 多边形布尔运算(线框合并/去重)
#include "config.h"
#include "file_write_guard.h"
#include "image_bgm.h" // image background music (settings category)
#include "image_list.h" // ImageList::isMusicFile (音乐模式判定, 独立于_viewer.isMusic时序)
#include "image_meta.h"
#include "input_handler.h"
#include "log.h"
#include "viewer.h"
#include "weather_system.h" // imageWeather per-image 桥 (天气/天空/海洋参数)
#include "particle/particle_registry.h" // 槽位动态类型按名持久化(typeByName/getTypeMeta)
#include "fcp_format.h"   // loadFcpMetadata(fcp内嵌.fcc.json元数据读取)
#include "compat.h"       // .fcc.json meta_version 迁移/落章
#include "fpk.h"
#include "cache_paths.h" // fccEnsureHiddenDir: .fcc_cache 目录隐藏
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
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set> // 顶点来源采样点集合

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
static const bool g_contourFitProf = std::getenv("FCC_FIT_PROF") != nullptr;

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
  // 水面线框本身即水波特效来源
  if (hasWaterSurfaceCurves())
    return true;
  // 激活的水波粒子slot (Ripple/Splash; Splash加载时重映射为Ripple)
  // imageParticles读需互斥(worker ensureWater可写)
  std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
  const auto &imgParticles = g_overlay.imageParticles;
  auto it = imgParticles.find(g_overlay.currentImage);
  if (it != imgParticles.end())
    for (const auto &s : it->second) {
      if (!s.active)
        continue;
      const int t = s.selectedType;
      if (t == (int)particles::ParticleType::Ripple ||
          t == (int)particles::ParticleType::Splash)
        return true;
    }
  return false;
}

bool hasActiveParticleEffect() {
  // imageParticles读需互斥
  std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
  const auto &imgParticles = g_overlay.imageParticles;
  auto it = imgParticles.find(g_overlay.currentImage);
  if (it == imgParticles.end())
    return false;
  for (const auto &s : it->second)
    if (s.active)
      return true;
  return false;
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
}

void updateGlobalPhysicsDefaults() {
  ensurePhysicsDefaults();
  // 仅当当前图片无专有物理参数且无声浪参数覆盖时，g_config才代表全局值
  auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
  bool hasImagePhysics = (pit != g_overlay.imagePhysics.end() && pit->second.active);
  bool hasImageAirwave = (pit != g_overlay.imagePhysics.end() && pit->second.airwaveActive);
  if (!hasImagePhysics && !hasImageAirwave) {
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

void PhysicsParams::snapshotFromConfig(const FccConfig &cfg) {
  sbScale = cfg.sbScale;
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
}

void PhysicsParams::applyPhysicsToConfig(FccConfig &cfg) const {
  cfg.sbScale = sbScale;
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
}

std::string PhysicsParams::toJsonString() const {
  json j;
  j["active"] = active;
  j["sbScale"] = round6(sbScale);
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
  // 设置(阴影/背景音乐) + 隐藏/顶置
  j["settingsActive"] = settingsActive;
  j["shadow"] = shadow;
  j["bgmPath"] = bgmPath;
  j["bgmVolume"] = bgmVolume;
  j["hidden"] = hidden;
  j["topmost"] = topmost;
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
  // 设置(阴影/背景音乐) + 隐藏/顶置
  settingsActive = j.value("settingsActive", settingsActive);
  shadow = j.value("shadow", shadow);
  bgmPath = j.value("bgmPath", bgmPath);
  bgmVolume = j.value("bgmVolume", bgmVolume);
  hidden = j.value("hidden", hidden);
  topmost = j.value("topmost", topmost);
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
      // 只有当当前图片既无物理参数覆盖也无声浪参数覆盖时，
      // g_config代表全局值→更新默认值快照
      if (!prevHasPhysics && !prevHasAirwave) {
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
          tmp.airwaveIdleMult = (g_viewer.isMusic ||
                                 ImageList::isMusicFile(fs::path(currentImage)))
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
                               : ImageList::isMusicFile(fs::path(normPath));
    if (hasAirwaveOverride) {
      // idleMult已在上面从per-image覆盖中设置
    } else if (hasCurves || hasRipple || hasParticles || hasSway) {
      g_config.airwaveIdleMult = 0.0f;
    } else {
      // 非音乐模式默认0(全图气动关闭), 音乐模式默认1
      g_config.airwaveIdleMult = isMusicFileMode ? 1.0f : 0.0f;
    }
    // 诊断探针(以-debug/--log等日志模式): 切图默认值链路
    dbgPrint("[声浪#1673] 切图默认: img='%s' curves=%d ripple=%d particles=%d "
             "sway=%d airwaveOverride=%d 鈫?idleMult=%.2f\n",
             normPath.c_str(), (int)hasCurves, (int)hasRipple,
             (int)hasParticles, (int)hasSway, (int)hasAirwaveOverride,
             g_config.airwaveIdleMult);

    // 粒子设置: 自动加载该媒体绑定的粒子效果列表 (不自动打开面板)
    // 无配置时必须 applySettingsList({}) 清掉上一张图的发射器
    // (因 setActive(false) 会残留水波等 emitter → 切图后水波不重置)
    if (particles::g_particleUI) {
      auto partIt = imageParticles.find(normPath);
      if (partIt != imageParticles.end() && !partIt->second.empty()) {
        particles::g_particleUI->applySettingsList(partIt->second);
      } else {
        particles::g_particleUI->applySettingsList({});
      }
    } else {
      // 尚未懒加载: 切到带粒子的图时请求初始化
      auto partIt = imageParticles.find(normPath);
      if (partIt != imageParticles.end() && !partIt->second.empty())
        g_viewer.requestParticleInit = true;
    }
    // 背景音乐触发在 showImage 媒体类型确定后统一处理
    // (applyImageBgmPlayback) — 此处不能判定新媒体类型(视频/音乐需停止,
    // isMusic此时仍是旧媒体状态)。
  }
}

bool OverlayState::addCurveFromFreehand(
    const std::vector<ImVec2> &normalizedPoints, int numAnchors, float dispW,
    float dispH, float precisionPx) {
  if (normalizedPoints.size() < 3)
    return false;
  std::vector<ImVec2> anchors;
  // 复杂曲线(曲率拐点>3)精确拟合分支 — 在图像像素
  // 空间(等距度量)做复杂度分析与拟合, 免疫非等比显示缩放造成的曲率失真。
  // 不限制控制点数量(硬上限 kWireframeMaxAnchors), 精确匹配+最少控制点。
  if (dispW > 0.0f && dispH > 0.0f) {
    std::vector<ImVec2> pathPx;
    pathPx.reserve(normalizedPoints.size());
    for (const auto &p : normalizedPoints)
      pathPx.push_back({p.x * dispW, p.y * dispH});
    if (curveInflectionCount(pathPx) > kFreehandInflectionComplex) {
      // eps = 2×渲染偏差目标: CR插值偏差≈相邻锚点弦高的1/4, 2×弦高预算
      // 保证渲染偏差≈precisionPx (同源补偿系数)
      anchors = fitFreehandAnchorsPrecise(
          pathPx, 2.0f * std::max(precisionPx, 0.1f));
      for (auto &a : anchors) {
        a.x /= dispW;
        a.y /= dispH;
      }
    }
  }
  // 简单曲线(拐点≤3)/未知显示尺寸/精确拟合失败: numAnchors 均匀采样
  if (anchors.empty())
    anchors = fitAnchors(normalizedPoints, numAnchors);
  if (anchors.size() >= 3) {
    pushUndo();
    currentCurves().push_back(makeBezierCurve(std::move(anchors)));
    save(currentImage);
    return true;
  }
  return false;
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
  // 闭合曲线至少保留3个锚点
  if (anchors.size() <= 3) {
    // 锚点不足以构成闭合曲?鈫?直接删除整条曲线
    deleteCurve(curveIdx);
    return true;
  }
  pushUndo();
  anchors.erase(anchors.begin() + anchorIdx);
  save(currentImage);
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

// ============================================================================
// Undo/Redo
// ============================================================================

void OverlayState::pushUndo() {
  // 编辑器模式: 统一历史由 editor::HistoryManager 管理, 不走 undoStack
  if (activeCurveOverride)
    return;
  if (currentImage.empty())
    return;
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
}

bool OverlayState::popUndo() {
  // 编辑器模式没有push过 → 无栈可弹
  if (activeCurveOverride || undoStack.empty())
    return false;
  undoStack.pop_back();
  return true;
}

bool OverlayState::undo() {
  dbgPrint("[Undo#1818] undo()调用: undo栈=%zu redo栈=%zu\n", undoStack.size(),
           redoStack.size());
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
    dbgPrint("[Undo#1818] undo恢复粒子: slots=%zu\n", snap.particles.size());
    restoreParticlesForUndo(snap.particles);
  }
  undoParticlesLastPush = false; // 栈顶已被消费
  save(currentImage);
  return true;
}

bool OverlayState::redo() {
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
    dbgPrint("[Undo#1818] redo恢复粒子: slots=%zu\n", snap.particles.size());
    restoreParticlesForUndo(snap.particles);
  }
  undoParticlesLastPush = false; // 栈顶为本次压入的当前状态快照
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
  dbgPrint("[Undo#1818] 粒子编辑入栈: undo=%zu burst=%d\n", undoStack.size(),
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
}

bool OverlayState::pasteCurves(const ImVec2 &mouseNorm) {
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
    nc.isRect = c.isRect; // 复制矩形线框标志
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
    ps.active        = pj.value("active", ps.active);
    ps.preset        = pj.value("preset", ps.preset);
    ps.particleCount = pj.value("count", ps.particleCount);
    ps.windStrength  = pj.value("windStrength", ps.windStrength);
    // 方向直接读角度0~360°(0=上, 顺时针)
    ps.windDirection = pj.value("windDirection", ps.windDirection);
    ps.turbulence    = pj.value("turbulence", ps.turbulence);
    ps.scope         = pj.value("scope", ps.scope);
    ps.selectedType  = pj.value("selectedType", ps.selectedType);
    {
      // 动态类型(扩展注册)按名解析 — 数字id与会话注册
      // 序耦合(扩展缺席/注册顺序变化即悬空), 名字跨会话稳定:
      //   名字可解析 → selectedType=当前会话id(注册序无关);
      //   名字未注册(冷启动sidecar解析早于扩展lua注册) → 保留active/名字/
      //     id原样 — register_type注册成功时按名扫描复活+重建当前媒体发射器;
      //   无名/空名旧档+动态id未注册 → 同样休眠(仅存数字id无从解析)。
      // 创建侧防御见createCustomEmitter(未注册动态类型跳过建发射器)。
      std::string tn = pj.value("selectedTypeName", std::string());
      if (!tn.empty()) {
        ps.selectedTypeName = tn;
        if (ps.selectedType >= (int)particles::ParticleType::Count) {
          int byName = particles::ParticleRegistry::instance().typeByName(tn);
          if (byName >= 0)
            ps.selectedType = byName;
        }
      } else if (ps.selectedType >= (int)particles::ParticleType::Count &&
                 !particles::ParticleRegistry::instance().getTypeMeta(
                     ps.selectedType)) {
        ps.active = false; // 旧档裸id: 扩展缺席 → 休眠
      }
    }
    ps.paramTexIdx   = pj.value("paramTexIdx", ps.paramTexIdx);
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
    ps.breezeScale   = pj.value("breezeScale", ps.breezeScale);
    ps.airwaveScale  = pj.value("airwaveScale", ps.airwaveScale);
    ps.emitPositionMode = pj.value("emitPositionMode", ps.emitPositionMode);
    ps.emitPosX      = pj.value("emitPosX", ps.emitPosX);
    ps.emitPosY      = pj.value("emitPosY", ps.emitPosY);
    ps.emitRadius    = std::clamp(pj.value("emitRadius", ps.emitRadius), 0.0f, 1.0f);
    ps.vfxA          = pj.value("vfxA", ps.vfxA);
    ps.vfxB          = pj.value("vfxB", ps.vfxB);
    ps.vfxC          = pj.value("vfxC", ps.vfxC);
    ps.vfxD          = pj.value("vfxD", ps.vfxD);
    ps.vfxE          = pj.value("vfxE", ps.vfxE);
    ps.vfxF          = pj.value("vfxF", ps.vfxF);
    ps.glowR         = pj.value("glowR", ps.glowR);
    ps.glowG         = pj.value("glowG", ps.glowG);
    ps.glowB         = pj.value("glowB", ps.glowB);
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

// 构造新格式拆分路径: {dir}/.fcc_cache/{filename}.fcc.json
static std::string getFccCacheJsonPath(const std::string &imagePath) {
  std::string dir = getDir(imagePath);
  std::string fname = getFilename(imagePath);
  std::string cacheDir = dir.empty() ? ".fcc_cache" : (dir + "/.fcc_cache");
  return cacheDir + "/" + fname + ".fcc.json";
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
  json jroot = loadImageJsonObj(imagePath);
  if (jroot.is_object() && jroot.contains("ts") && jroot["ts"].is_number())
    return jroot["ts"].get<int64_t>();
  return 0;
}

// 拆分文件是否含该图的编辑线框/物理参数
// save() 只写 json、不改图片文件 → 若 json 已有 curves/physics, 必须优先于
// 可能过期的文件内嵌元数据 (否则水面 objectKind 等改动加载后丢失)。
static bool fccJsonHasOverlayEdits(const std::string &imagePath) {
  json jroot = loadImageJsonObj(imagePath);
  if (!jroot.is_object())
    return false;
  return jroot.contains("curves") || jroot.contains("physics") ||
         jroot.contains("undo") || jroot.contains("redo") ||
         jroot.contains("settings") || // 设置(阴影/背景音乐)也是用户编辑
         jroot.contains("particles") || jroot.contains("particle");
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
    // 局部物体属性 (默认布料不写也可, 非默认才写以保持旧档简洁 — 统一写出便于编辑)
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
    // 局部物体属?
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

// 粒子设置列表序列化 (持久化数据基准 — 撤销快照与imageParticles同源)
static json
particlesListToJson(const std::vector<particles::ParticleSettings> &list) {
  json pArr = json::array();
  for (const auto &ps : list) {
    json p;
    p["active"] = ps.active;
    p["preset"] = ps.preset;
    p["count"] = ps.particleCount;
    p["windStrength"] = round6(ps.windStrength);
    p["windDirection"] = round6(ps.windDirection);
    p["turbulence"] = round6(ps.turbulence);
    p["scope"] = ps.scope;
    p["selectedType"] = ps.selectedType;
    // 动态类型追加名字持久化 — 数字id与会话注册序耦合,
    // 名字跨会话稳定(读取端按名解析, 见parseParticleSettingsFromJson);
    // 扩展缺席时从备忘透传(resave不丢名, 重装后自动恢复)
    if (ps.selectedType >= (int)particles::ParticleType::Count) {
      const auto* tm = particles::ParticleRegistry::instance().getTypeMeta(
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
    p["vfxA"] = round6(ps.vfxA); p["vfxB"] = round6(ps.vfxB); p["vfxC"] = round6(ps.vfxC); p["vfxD"] = round6(ps.vfxD); p["vfxE"] = round6(ps.vfxE); p["vfxF"] = round6(ps.vfxF);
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
    pArr.push_back(std::move(p));
  }
  return pArr;
}

// 粒子设置列表反序列化 ("particles"数组; 空数组/非数组返回空)
static std::vector<particles::ParticleSettings>
particlesListFromJson(const json &arr) {
  std::vector<particles::ParticleSettings> vec;
  if (!arr.is_array())
    return vec;
  for (const auto &pj : arr)
    if (pj.is_object())
      vec.push_back(parseParticleSettingsFromJson(pj));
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

// 序列化历史快照
static json historyToJsonObj(const std::vector<OverlayState::OverlaySnapshot> &hist) {
  json arr = json::array();
  for (const auto &snapshot : hist)
    arr.push_back(snapshotToJsonObj(snapshot));
  return arr;
}

// 辅助: 为单张图片构建 JSON 对象 (供 saveToJson 和 saveToMetadata 共用)
// 返回?json 包含 ts/rotation/curves/undo/redo/physics/airwave/music_cover_label/particles
// includeUndoRedo=false 时排?undo/redo (用于写入图片元数?
static json buildImageJsonObj(
    const OverlayState *overlay, const std::string &imagePath,
    int64_t ts, bool includeUndoRedo) {
  const auto &imageCurves = overlay->imageCurves;
  const auto &imagePhysics = overlay->imagePhysics;
  const auto &musicCoverLabels = overlay->musicCoverLabels;
  const auto &imageParticles = overlay->imageParticles;
  const auto *rotations = overlay->rotations;
  const auto &undoStack = overlay->undoStack;
  const auto &redoStack = overlay->redoStack;

  json imgObj = json::object();

  imgObj["ts"] = ts;
  // meta_version 恒写当前版本（.fcc.json sidecar / 内嵌元数据同构；
  // 读取端 loadImageJsonObj/loadFromJson 经 compat::migrateImageMeta 升级）
  imgObj["meta_version"] = compat::kImageMetaVersion;

  // rotation
  if (rotations) {
    auto rit = rotations->find(imagePath);
    if (rit != rotations->end())
      imgObj["rotation"] = rit->second;
  }

  // 左右翻转 (仅true时写, 保持JSON干净; 路径规范化同vr_stereo_mode)
  if (overlay->flipHFor(imagePath))
    imgObj["flipH"] = true;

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
  }

  // curves
  auto cit = imageCurves.find(imagePath);
  if (cit != imageCurves.end() && !cit->second.empty())
    imgObj["curves"] = curvesToJsonObj(cit->second);

  // undo/redo (仅当前图?
  if (includeUndoRedo) {
    if (!undoStack.empty())
      imgObj["undo"] = historyToJsonObj(undoStack);
    if (!redoStack.empty())
      imgObj["redo"] = historyToJsonObj(redoStack);
  }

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
  }

  // 设置 (阴影/背景音乐, 独立于physics, 即使physics.active=false也可有)
  // 含隐藏/顶置
  if (pit != imagePhysics.end() && pit->second.settingsActive) {
    const auto &ph = pit->second;
    json st;
    st["active"] = true;
    st["shadow"] = ph.shadow;
    st["bgmPath"] = ph.bgmPath;
    st["bgmVolume"] = ph.bgmVolume;
    st["hidden"] = ph.hidden;
    st["topmost"] = ph.topmost;
    imgObj["settings"] = st;
  }

  // music cover label
  auto mit = musicCoverLabels.find(imagePath);
  if (mit != musicCoverLabels.end() && !mit->second.empty())
    imgObj["music_cover_label"] = mit->second;

  // particle settings 列表 (复用particlesListToJson, 与撤销快照同源)
  auto pit2 = imageParticles.find(imagePath);
  if (pit2 != imageParticles.end() && !pit2->second.empty())
    imgObj["particles"] = particlesListToJson(pit2->second);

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
      } catch (...) {
      }
    }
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
  } catch (...) {
  }
  return json::object();
}

static json loadImageJsonObj(const std::string &imagePath) {
  std::string cachePath = getFccCacheJsonPath(imagePath);
  std::vector<uint8_t> bytes;
  if (fpk::vfsRead(cachePath, bytes) && !bytes.empty())
    return loadJsonBytes(bytes, true);
  if (getFilename(imagePath) == "fcc.jpg") {
    bytes.clear();
    if (fpk::vfsRead("res/.fcc_cache/fcc.jpg.fcc.json", bytes) && !bytes.empty())
      return loadJsonBytes(bytes, true);
  }
  return json::object();
}

void OverlayState::saveToJson(const std::string &imagePath) const {
  if (imagePath.empty())
    return;
  FileWriteGuard writeGuard;

  std::string cachePath = getFccCacheJsonPath(imagePath);
  std::string cacheDir = getFccCacheDir(imagePath);

  // 确保 .fcc_cache 目录存在(隐藏)
  fccEnsureHiddenDir(fs::u8path(cacheDir));

  // 构建当前图片的 JSON 对象 (只写当前图片)
  int64_t nowTs = getCurrentTimestamp();
  json imgObj = buildImageJsonObj(this, imagePath, nowTs, true);

  // 写文?
  std::ofstream f = openUtf8Ofstream(cachePath);
  if (!f) {
    dbgPrint("[Overlay] saveToJson: FAILED to open %s\n", cachePath.c_str());
    return;
  }
  f << imgObj.dump(2);
  f.close();

  // 设置隐藏属?
  setFileHidden(cachePath);
  dbgPrint("[Overlay] saveToJson: wrote %s\n", cachePath.c_str());
}

// 辅助: 解析单个图片的 JSON 对象并填充到 OverlayState 成员
void OverlayState::parseImageJsonEntry(const std::string &dir,
                                       const std::string &imagePath,
                                       const std::string &fname,
                                       const json &imgObj) {
  if (!imgObj.is_object())
    return;

  std::string fullImgPath = dir + "/" + fname;

  // rotation
  if (imgObj.contains("rotation") && rotations) {
    (*rotations)[fullImgPath] = imgObj["rotation"].get<int>();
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

  // undo/redo (仅当前图片; 支持纯曲线数组与{curves,particles}对象两种格式)
  if (fullImgPath == imagePath) {
    if (imgObj.contains("undo")) {
      const auto &undoArr = imgObj["undo"];
      if (undoArr.is_array()) {
        for (const auto &snap : undoArr)
          undoStack.push_back(snapshotFromJson(snap));
        dbgPrint("[Undo#1818] 载入undo=%zu条(粒子条目=%zu)\n", undoStack.size(),
                 (size_t)std::count_if(undoStack.begin(), undoStack.end(),
                                       [](const OverlaySnapshot &s) {
                                         return s.hasParticles;
                                       }));
      }
    }
    if (imgObj.contains("redo")) {
      const auto &redoArr = imgObj["redo"];
      if (redoArr.is_array()) {
        for (const auto &snap : redoArr)
          redoStack.push_back(snapshotFromJson(snap));
        dbgPrint("[Undo#1818] 载入redo=%zu条\n", redoStack.size());
      }
    }
  }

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
    }
  }

  // music cover label
  if (imgObj.contains("music_cover_label")) {
    musicCoverLabels[fullImgPath] = imgObj["music_cover_label"].get<std::string>();
  }

  // particle settings 列表 (支持多个粒子配置; 向后兼容旧的单"particle" 对象)
  {
    std::vector<particles::ParticleSettings> vec;
    if (imgObj.contains("particles") && imgObj["particles"].is_array()) {
      for (const auto &pj : imgObj["particles"])
        if (pj.is_object()) vec.push_back(parseParticleSettingsFromJson(pj));
    } else if (imgObj.contains("particle") && imgObj["particle"].is_object()) {
      vec.push_back(parseParticleSettingsFromJson(imgObj["particle"]));
    }
    if (!vec.empty()) {
      std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
      imageParticles[fullImgPath] = std::move(vec);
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
  std::string dir = getDir(imagePath);
  std::string cacheDir = getFccCacheDir(imagePath);
  std::string curFname = getFilename(imagePath);

  // 当前图走 vfs: 出厂 fcc.jpg 的 sidecar 在项目 res/ 或 fpk 内,
  // {exe}/res/.fcc_cache 磁盘目录通常不存在。
  bool loadedCur = false;
  json curObj = loadImageJsonObj(imagePath);
  if (curObj.is_object() && !curObj.empty()) {
    parseImageJsonEntry(dir, imagePath, curFname, curObj);
    loadedCur = true;
  }

  std::error_code ec;
  fs::path cachePath = fs::u8path(cacheDir);
  if (!fs::exists(cachePath, ec) || !fs::is_directory(cachePath, ec))
    return;

  static const std::string SUFFIX = ".fcc.json";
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

    std::ifstream jf = openUtf8Ifstream(pathToUtf8(entry.path()));
    if (!jf) continue;
    json imgObj;
    try { jf >> imgObj; } catch (...) { continue; }
    if (!imgObj.is_object()) continue;
    compat::migrateImageMeta(imgObj);

    parseImageJsonEntry(dir, imagePath, origFname, imgObj);
  }
}

// 仅从 .fcc_cache 拆分文件加载当前图片?undo/redo
void OverlayState::loadUndoRedoFromJson(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  std::string fname = getFilename(imagePath);

  // 使用统一辅助函数读取单张图片?JSON 对象
  json imgObj = loadImageJsonObj(imagePath);
  if (!imgObj.is_object())
    return;

  if (imgObj.contains("undo") && imgObj["undo"].is_array()) {
    for (const auto &snap : imgObj["undo"])
      undoStack.push_back(snapshotFromJson(snap));
  }
  if (imgObj.contains("redo") && imgObj["redo"].is_array()) {
    for (const auto &snap : imgObj["redo"])
      redoStack.push_back(snapshotFromJson(snap));
  }
  dbgPrint("[Overlay] loadUndoRedoFromJson: undo=%zu redo=%zu for %s\n",
           undoStack.size(), redoStack.size(), fname.c_str());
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
  // 含隐藏/顶置
  if (physics && physics->settingsActive) {
    json st;
    st["active"] = true;
    st["shadow"] = physics->shadow;
    st["bgmPath"] = physics->bgmPath;
    st["bgmVolume"] = physics->bgmVolume;
    st["hidden"] = physics->hidden;
    st["topmost"] = physics->topmost;
    obj["settings"] = st;
  }
  // 粒子设置: 保存所有slots到元数据 (除undo/redo外的完整数据)
  if (particleList && !particleList->empty()) {
    // 多slot: 保存?particles"数组
    json parr = json::array();
    for (const auto& ps : *particleList) {
      json p;
      p["active"] = ps.active;
      p["preset"] = ps.preset;
      p["count"] = ps.particleCount;
      p["windStrength"] = round6(ps.windStrength);
      p["windDirection"] = round6(ps.windDirection);
      p["turbulence"] = round6(ps.turbulence);
      p["scope"] = ps.scope;
      p["selectedType"] = ps.selectedType;
      // 动态类型名字持久化(同particlesListToJson)
      if (ps.selectedType >= (int)particles::ParticleType::Count) {
        const auto* tm = particles::ParticleRegistry::instance().getTypeMeta(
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
    p["active"] = particle->active;
    p["preset"] = particle->preset;
    p["count"] = particle->particleCount;
    p["windStrength"] = round6(particle->windStrength);
    p["windDirection"] = round6(particle->windDirection);
    p["turbulence"] = round6(particle->turbulence);
    p["scope"] = particle->scope;
    p["selectedType"] = particle->selectedType;
    // 动态类型名字持久化(同particlesListToJson)
    if (particle->selectedType >= (int)particles::ParticleType::Count) {
      const auto* tm = particles::ParticleRegistry::instance().getTypeMeta(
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
  // 含隐藏/顶置
  if (root.contains("settings") && outPhysics) {
    const auto &st = root["settings"];
    if (st.is_object()) {
      outPhysics->settingsActive = true;
      outPhysics->shadow = st.value("shadow", true);
      outPhysics->bgmPath = st.value("bgmPath", std::string());
      outPhysics->bgmVolume = st.value("bgmVolume", 60);
      outPhysics->hidden = st.value("hidden", false);
      outPhysics->topmost = st.value("topmost", false);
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

  // .fcc文件 → 写内嵌metadata.json(编辑器保存时同源; 曲线/物理热替换fcc)
  {
    std::string ext = imagePath;
    auto dotPos = ext.find_last_of('.');
    if (dotPos != std::string::npos) {
      ext = ext.substr(dotPos);
      for (auto &c : ext) c = (char)tolower((unsigned char)c);
      if (ext == ".fcc") {
        saveToJson(imagePath);   // 先落sidecar确保数据最新
        json imgObj = loadImageJsonObj(imagePath);
        if (imgObj.empty()) return false;
        imgObj.erase("undo");
        imgObj.erase("redo");
        bool ok = fcp::writeFcpMetadata(imagePath, imgObj.dump());
        dbgPrint("[元数据] saveToMetadata(fcp) %s: %s (JSON长度=%zu)\n",
                 ok ? "成功" : "失败", imagePath.c_str(), imgObj.dump().size());
        return ok;
      }
    }
  }

  // 检查格式是否支?
  if (!image_meta::supportsMetadata(imagePath))
    return false;

  // 先保存到 .fcc_cache 拆分文件确保数据最新
  saveToJson(imagePath);

  // 读取当前图片数据 (排除undo/redo), 写入元数?
  json imgObj = loadImageJsonObj(imagePath);
  if (imgObj.empty()) {
    dbgPrint("[元数据] saveToMetadata: 无 %s 的配置数据\n", imagePath.c_str());
    return false;
  }

  // 提取当前图片的数? 排除undo/redo
  imgObj.erase("undo");
  imgObj.erase("redo");

  std::string jsonStr = imgObj.dump();
  bool ok = image_meta::writeMeta(imagePath, jsonStr);
  if (ok) {
    dbgPrint("[元数据] saveToMetadata 成功: %s (数据字段数=%d, JSON长度=%zu)\n",
             imagePath.c_str(), (int)imgObj.size(), jsonStr.size());
  } else {
    dbgPrint("[元数据] saveToMetadata 失败: %s\n", imagePath.c_str());
  }
  return ok;
}

// ============================================================================
// load → 元数据优先, .fcc.json回退
// ============================================================================

void OverlayState::load(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  undoStack.clear();
  redoStack.clear();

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
    bool hasJsonData = false;
    int64_t jsonTs = 0;
    {
      json imgObj = loadImageJsonObj(imagePath);
      if (imgObj.is_object() && !imgObj.empty()) {
        hasJsonData = imgObj.contains("curves") || imgObj.contains("rotation") ||
                      imgObj.contains("physics") || imgObj.contains("undo") ||
                      imgObj.contains("redo");
        if (hasJsonData && imgObj.contains("ts") && imgObj["ts"].is_number())
          jsonTs = imgObj["ts"].get<int64_t>();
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
          embeddedMeta.assign(fcc_embedded::metaData(), metaSize);
          json metaRoot;
          try { metaRoot = json::parse(embeddedMeta); } catch(...) {}
          if (metaRoot.is_object() && metaRoot.contains("ts") && metaRoot["ts"].is_number())
            embeddedMetaTs = metaRoot["ts"].get<int64_t>();
        }
      } else {
        // 音乐内嵌封面: 从图片原始字节读取 JPEG APP段/ PNG tEXt 元数据
        const uint8_t *data = nullptr;
        size_t size = 0;
        music_cover_meta::getRawData(&data, &size);
        if (data && size > 0) {
          embeddedMeta = image_meta::readMetaFromMemory(data, size);
          if (!embeddedMeta.empty()) {
            json metaRoot;
            try { metaRoot = json::parse(embeddedMeta); } catch(...) {}
            if (metaRoot.is_object() && metaRoot.contains("ts") && metaRoot["ts"].is_number())
              embeddedMetaTs = metaRoot["ts"].get<int64_t>();
          }
        }
      }
    }

    // 时间戳比较 jsonTs >= embeddedMetaTs → 使用 .fcc.json (向后兼容旧ts的老数据)
    if (hasJsonData && jsonTs >= embeddedMetaTs) {
      dbgPrint("[元数据] 内嵌封面'%s': 使用.fcc.json(用户编辑, jsonTs=%lld metaTs=%lld)\n",
               embeddedLabel.c_str(), (long long)jsonTs, (long long)embeddedMetaTs);
      loadFromJson(imagePath);
      return;
    }

    // .fcc.json 无数据或元数据更新 → 从内嵌元数据读取
    if (!embeddedMeta.empty() && embeddedMeta != "{}") {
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
          try { metaRoot = json::parse(embeddedMeta); } catch(...) {}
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
          dbgPrint("[元数据] 内嵌封面'%s': 从元数据加载成功 (curves=%zu particles=%zu)\n",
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
          // undo/redo 不从内嵌元数据加载, 而是从拆分文件加载
          loadUndoRedoFromJson(imagePath);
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
  int64_t jsonTs = jsonHasEdits ? getImageTimestampFromFccJson(imagePath) : 0;

  // 先读取文件元数据 (一次读取 同时用于时间戳比较和数据解析)
  // .fcc文件读内嵌metadata.json(编辑器保存时自动嵌入的fcc.json数据)
  std::string meta;
  if (image_meta::supportsMetadata(imagePath))
    meta = image_meta::readMeta(imagePath);
  else {
    std::string ext = imagePath;
    auto dotPos = ext.find_last_of('.');
    if (dotPos != std::string::npos) {
      ext = ext.substr(dotPos);
      for (auto &c : ext) c = (char)tolower((unsigned char)c);
      if (ext == ".fcc")
        meta = fcp::loadFcpMetadata(imagePath);   // ZIP轻量?零像素解?
    }
  }

  // 从元数据中提取时间戳
  int64_t metaTs = 0;
  if (!meta.empty()) {
    json metaPeekRoot;
    try { metaPeekRoot = json::parse(meta); } catch(...) {}
    if (metaPeekRoot.is_object() && metaPeekRoot.contains("ts") &&
        metaPeekRoot["ts"].is_number())
      metaTs = metaPeekRoot["ts"].get<int64_t>();
  }

  // 时间戳比较: 拆分文件更新或相等 → 使用拆分文件 (保持向后兼容)
  if (jsonHasEdits && jsonTs >= metaTs) {
    dbgPrint("[元数据] '%s': 使用拆分文件(优先于图片元数据, jsonTs=%lld metaTs=%lld)\n",
             getFilename(imagePath).c_str(), (long long)jsonTs, (long long)metaTs);
    loadFromJson(imagePath);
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
        // 额外: 解析元数据中的 "particles" 数组 (多slot完整粒子列表)
        {
          json metaRoot;
          try { metaRoot = json::parse(meta); } catch(...) {}
          if (metaRoot.is_object() && metaRoot.contains("particles") && metaRoot["particles"].is_array()) {
            for (const auto &pj : metaRoot["particles"]) {
              if (!pj.is_object()) continue;
              loadedParticlesList.push_back(parseParticleSettingsFromJson(pj));
            }
          }
        }
        // 元数据为空（如 {}）说明数据已迁移到.fcc.json
        bool hasData = hasRotation || !curves.empty() || !undoHist.empty() ||
                       !redoHist.empty() || loadedPhysics.active ||
                       loadedPhysics.airwaveActive || loadedPhysics.settingsActive;
        if (loadedParticle.preset >= 0 || !loadedParticlesList.empty()) hasData = true;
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
            loadUndoRedoFromJson(imagePath);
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
            // 元数据只有 rotation → curves/physics/undo/redo 都在 .fcc.json
            // loadFromJson 加载全部（含 undo/redo），不再单独加载 undo/redo
            loadFromJson(imagePath);
          }

          // 迁移: 如果元数据中有 undo/redo, 转移到拆分文件
          // (不修改图片文件，只将 undo/redo 持久化到拆分文件)
          if (!undoHist.empty() || !redoHist.empty()) {
            dbgPrint("[元数据] 检测到旧版 undo/redo, 正在迁移到拆分文件\n");
            // 如果拆分文件没有数据, 使用元数据中的 undo/redo
            // 纯曲线数组快照 → 转换为仅曲线条目 hasParticles=false
            if (undoStack.empty() && !undoHist.empty()) {
              for (auto &c : undoHist)
                undoStack.push_back(OverlaySnapshot{std::move(c), {}, false});
              undoHist.clear();
            }
            if (redoStack.empty() && !redoHist.empty()) {
              for (auto &c : redoHist)
                redoStack.push_back(OverlaySnapshot{std::move(c), {}, false});
              redoHist.clear();
            }
            // 持久?undo/redo 到拆分文?(不修改图片文?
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
// 曲线拟合
// ============================================================================

std::vector<ImVec2> fitAnchors(const std::vector<ImVec2> &path,
                               int numAnchors) {
  if (path.size() < 3 || numAnchors < 3)
    return {};
  int N = path.size();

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
                          int maxAnchors) {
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
  // maxExpand 预算 = 上限-当前, 预算内全部尖角结构化(结构化角数≤budget/3,
  // 数学保证输出≤maxAnchors)。
  {
    int budget = maxAnchors - (int)anchors.size();
    int maxExpand = budget > 0 ? budget / 3 : 0;
    anchors = crCornerStructureAnchors(anchors, 60.0f, 6.0f, maxExpand);
  }
  return anchors;
}

// ============================================================================
// 自动匹配轮廓性能基础设施 — 并行for + 精确欧氏距离变换(EDT) + span填充
// ============================================================================

// 轻量并行for (动态调度, 线程数=hardware_concurrency):
// 小任务量或单核环境自动退化为串行
template <typename F>
static void cfParallelFor(int n, F &&f) {
  if (n <= 0)
    return;
  static const unsigned hc = std::thread::hardware_concurrency();
  const int nth = (int)std::clamp(hc ? hc : 1u, 1u, 16u);
  if (nth <= 1 || n < nth * 2) {
    for (int i = 0; i < n; i++)
      f(i);
    return;
  }
  std::atomic<int> next{0};
  auto worker = [&]() {
    while (true) {
      int i = next.fetch_add(1, std::memory_order_relaxed);
      if (i >= n)
        break;
      f(i);
    }
  };
  std::vector<std::thread> ths;
  ths.reserve((size_t)nth - 1);
  for (int t = 1; t < nth; t++)
    ths.emplace_back(worker);
  worker();
  for (auto &t : ths)
    t.join();
}

// 1D平方距离变换 (Felzenszwalb & Huttenlocher 下抛物线包络, O(n)):
// dst[x] = min_i ( src[i] + (x-i)^2 ) — src需为有限值(无"集合"时用大有限数)
// scratch = v(下标栈)+z(断点), 由调用方预分配避免每行重复分配
static void cfEdt1d(const float *src, float *dst, int n, int *v, float *z) {
  int k = 0;
  v[0] = 0;
  z[0] = -1e18f;
  z[1] = 1e18f;
  for (int q = 1; q < n; q++) {
    float s = ((src[q] + (float)q * q) - (src[v[k]] + (float)v[k] * v[k])) /
              (2.0f * q - 2.0f * v[k]);
    while (s <= z[k]) {
      k--;
      s = ((src[q] + (float)q * q) - (src[v[k]] + (float)v[k] * v[k])) /
          (2.0f * q - 2.0f * v[k]);
    }
    k++;
    v[k] = q;
    z[k] = s;
    z[k + 1] = 1e18f;
  }
  int j = 0;
  for (int x = 0; x < n; x++) {
    while (z[j + 1] < (float)x)
      j++;
    float d = (float)x - v[j];
    dst[x] = d * d + src[v[j]];
  }
}

// 2D精确EDT: 集合S={m[i]!=(0)==srcFg}的最近集合元素距离 (精确欧氏度量,
// 精度高于chamfer两遍扫描, 两相位均可按列/按行并行)
// 返回距离平方根(像素); 每线程scratch为thread_local免分配竞争
static std::vector<float>
cfEdt2d(const std::vector<uint8_t> &m, bool srcFg, int W, int H) {
  const size_t np = (size_t)W * H;
  const float INF = 1e12f;
  std::vector<float> g(np);
  cfParallelFor((int)W, [&](int x) {
    // 每列独立1D变换
    thread_local std::vector<float> f, d;
    thread_local std::vector<int> v;
    thread_local std::vector<float> z;
    f.resize((size_t)H);
    d.resize((size_t)H);
    v.resize((size_t)H + 1);
    z.resize((size_t)H + 2);
    for (int y = 0; y < H; y++)
      f[y] = ((m[(size_t)y * W + x] != 0) == srcFg) ? 0.0f : INF;
    cfEdt1d(f.data(), d.data(), H, v.data(), z.data());
    for (int y = 0; y < H; y++)
      g[(size_t)y * W + x] = d[y];
  });
  cfParallelFor((int)H, [&](int y) {
    float *row = &g[(size_t)y * W];
    thread_local std::vector<float> f, d;
    thread_local std::vector<int> v;
    thread_local std::vector<float> z;
    f.resize((size_t)W);
    d.resize((size_t)W);
    v.resize((size_t)W + 1);
    z.resize((size_t)W + 2);
    memcpy(f.data(), row, sizeof(float) * (size_t)W);
    cfEdt1d(f.data(), d.data(), W, v.data(), z.data());
    for (int x = 0; x < W; x++)
      row[x] = std::sqrt(std::max(d[x], 0.0f));
  });
  return g;
}

// 扫描线span填充 — 大区域4邻域flood fill优化。逐像素BFS的
// pair队列进出(每像素~25ns)换成逐run处理(每像素~4ns), 大区域快5~8倍;
// 访问集合与旧BFS完全一致 (elig=静态逐像素准入, out=标记输出;
// record非空时额外记录本次新标记的像素下标, 供岛回收blk统计)。
static void cfSpanFill(const std::vector<uint8_t> &elig, int W, int H,
                       int sx, int sy, std::vector<uint8_t> &out,
                       std::vector<int> *record = nullptr) {
  struct Span {
    int y, xl, xr;
  };
  std::vector<Span> st;
  auto mark = [&](int y, int xl, int xr) {
    memset(&out[(size_t)y * W + xl], 255, (size_t)(xr - xl + 1));
    if (record) {
      for (int x = xl; x <= xr; x++)
        record->push_back((int)y * W + x);
    }
  };
  out[(size_t)sy * W + sx] = 255;
  {
    int xl = sx, xr = sx;
    while (xl > 0 && elig[(size_t)sy * W + xl - 1] &&
           !out[(size_t)sy * W + xl - 1])
      xl--;
    while (xr + 1 < W && elig[(size_t)sy * W + xr + 1] &&
           !out[(size_t)sy * W + xr + 1])
      xr++;
    mark(sy, xl, xr);
    st.push_back({sy, xl, xr});
  }
  while (!st.empty()) {
    Span s = st.back();
    st.pop_back();
    for (int y2 = s.y - 1; y2 <= s.y + 1; y2 += 2) {
      if (y2 < 0 || y2 >= H)
        continue;
      const uint8_t *el = &elig[(size_t)y2 * W];
      const uint8_t *o2 = &out[(size_t)y2 * W];
      int x = s.xl;
      while (x <= s.xr) {
        if (el[x] && !o2[x]) {
          int xl = x, xr = x;
          while (xl > 0 && el[xl - 1] && !o2[xl - 1])
            xl--;
          while (xr + 1 < W && el[xr + 1] && !o2[xr + 1])
            xr++;
          mark(y2, xl, xr);
          st.push_back({y2, xl, xr});
          x = xr + 1;
        } else {
          x++;
        }
      }
    }
  }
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
// ============================================================================
std::vector<ImVec2>
crCornerStructureAnchors(const std::vector<ImVec2> &anchors,
                         float cornerDeg, float minEdge, int maxExpand) {
  const int n = (int)anchors.size();
  if (n < 3)
    return anchors;
  const float cosThresh = std::cos(cornerDeg * 3.14159265f / 180.0f);
  auto vlen = [](const ImVec2 &v) {
    return std::sqrt(v.x * v.x + v.y * v.y);
  };
  // maxExpand>=0 时为角结构化预算 — 仅展开最尖锐的 maxExpand 个角
  // (每个角膨胀+3锚点), 总数≤硬上限下保留视觉最关键硬角; -1=全部结构化
  std::vector<std::pair<float, int>> sharp;
  if (maxExpand >= 0) {
    for (int i = 0; i < n; i++) {
      const ImVec2 &prev = anchors[(i - 1 + n) % n];
      const ImVec2 &c = anchors[i];
      const ImVec2 &next = anchors[(i + 1) % n];
      const float dinx = c.x - prev.x, diny = c.y - prev.y;
      const float doutx = next.x - c.x, douty = next.y - c.y;
      const float lin = vlen({dinx, diny});
      const float lout = vlen({doutx, douty});
      if (lin < minEdge || lout < minEdge)
        continue;
      const float cosA = (dinx * doutx + diny * douty) / (lin * lout);
      if (cosA > cosThresh)
        continue;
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
    const ImVec2 &prev = anchors[(i - 1 + n) % n];
    const ImVec2 &c = anchors[i];
    const ImVec2 &next = anchors[(i + 1) % n];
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
// 自动匹配轮廓 — 魔术棒语义+线框法线吸附 (以原线框为基准匹配)
// ============================================================================
// 思路 (容差/羽化/精度参数语义同图片编辑模式魔术棒; 匹配始终围绕原始线框):
//   1. 线框→像素多边形 (矩形4角升级贝塞尔角点后CR采样; 曲线Catmull-Rom采样)
//   2. 多边形扫描线光栅化+ chamfer距离场 → 内切圆心 = flood fill种子
//      (线框内部最深处, 避免种子落在凹陷/边缘/小块纹理上)
//   3. 容差 flood fill (4邻域): 与种子颜色RGBA通道均方差和 ≥ tolerance²×4
//   4. 羽化: mask bbox局部可分离高斯模糊 (sigma=radius/2, 同 featherSelection)
//   5. 二值化 >64 → 缩放: 距离场 re-threshold
//      k=(scale-0.5)*2; k<0 腐蚀 distIn>-k×maxIn (0=收缩至消失);
//      k>0 膨胀 distOut≥k×diag (1.0=扩张至全图)
//   6. 参考路径: 线框沿弧长±2px等距密集采样
//   7. 法线吸附(双准则): 每个采样点沿法线±R(线框bbox对角线×0.15+缩放位移)
//      搜索 a) mask边界最近处(容差/羽化语义, 亚像素中点定位)
//           b) 无mask边界时回退灰度/梯度边缘(旧1695三重条件, 保照片可用)
//      吸附率≥40%才成?鈥?结果与原始线框强关联,
//      线框附近无任何边界(容差过大扩散全图/纯色)时判失败回退原状
//   8. 离群剔除(位移>3×中位数回退) → 未吸附点最近吸附对插值补齐 →
//      3点滑动平滑 → RDP简化(粒度) → 相邻重复点去除 → 长直边细化 → 上限192
//   9. 归一化输出: 继承inverted/physics/objectKind; 矩形→曲线(isRect=false)
// snapRatio = 吸附采样点比?(0~1)
// 性能: flood fill+距离变换 O(W×H) + 法线吸附O(采样点×R),
//   1600脳1200 圆形全流?~40ms, 滑块拖动即时刷新
bool curveAutoFitContour(const BezierCurve &inCurve, BezierCurve &outCurve,
                         const uint8_t *rgbaSrc, int Wsrc, int Hsrc,
                         const ContourFitParams &params, float *snapRatio) {
  if (snapRatio)
    *snapRatio = 0;
  if (!rgbaSrc || Wsrc <= 8 || Hsrc <= 8)
    return false;
  if (inCurve.anchors.size() < 3)
    return false;

  // ---- 1. 线框 → 像素多边形 ------------------------------------------
  std::vector<ImVec2> poly;
  {
    std::vector<ImVec2> pixelAnchors;
    pixelAnchors.reserve(inCurve.anchors.size());
    for (auto &a : inCurve.anchors)
      pixelAnchors.push_back(ImVec2(a.x * (float)Wsrc, a.y * (float)Hsrc));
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

  // ---- chamfer两遍扫描近似欧氏距离 (m=输入mask; srcFg=源为前景集合) ----
  // ---- 1b. 工作窗口限制 (性能) ---------------------------------------
  // 全流程O(全图)阶段限制在 线框bbox+margin 窗口内 (margin≥G范围+背景环带
  // 采样幅度+羽化半径), 窗口RGBA拷贝为连续缓冲后按局部坐标运行 — 典型场景
  // 各阶段按窗口面积缩减3~30倍。
  int wx0 = 0, wy0 = 0, ww = Wsrc, wh = Hsrc;
  std::vector<uint8_t> rgbaWin;
  {
    float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
    for (auto &p : poly) {
      bx0 = std::min(bx0, p.x);
      bx1 = std::max(bx1, p.x);
      by0 = std::min(by0, p.y);
      by1 = std::max(by1, p.y);
    }
    float bboxMax = std::max(bx1 - bx0, by1 - by0);
    float imgDiag = std::sqrt((float)Wsrc * Wsrc + (float)Hsrc * Hsrc);
    float scaleSpan0 = std::fabs(params.scale - 0.5f) * 2.0f * imgDiag;
    float Gm = std::clamp(bboxMax * 0.15f + scaleSpan0, 4.0f, 4096.0f);
    float margin =
        std::min(std::max(Gm + 16.0f, bboxMax * 0.12f + 8.0f), imgDiag);
    wx0 = std::clamp((int)std::floor(bx0 - margin), 0, Wsrc - 1);
    wy0 = std::clamp((int)std::floor(by0 - margin), 0, Hsrc - 1);
    int wx1 = std::clamp((int)std::ceil(bx1 + margin), wx0, Wsrc - 1);
    int wy1 = std::clamp((int)std::ceil(by1 + margin), wy0, Hsrc - 1);
    ww = wx1 - wx0 + 1;
    wh = wy1 - wy0 + 1;
    if (ww < Wsrc || wh < Hsrc || wx0 > 0 || wy0 > 0) {
      rgbaWin.resize((size_t)ww * wh * 4);
      for (int y = 0; y < wh; y++)
        memcpy(&rgbaWin[(size_t)y * ww * 4],
               rgbaSrc + ((size_t)(y + wy0) * Wsrc + wx0) * 4, (size_t)ww * 4);
    } else {
      ww = Wsrc;
      wh = Hsrc;
      wx0 = wy0 = 0; // 全图窗口直接复用原缓冲
    }
  }
  int W = ww, H = wh;
  const uint8_t *rgba = rgbaWin.empty() ? rgbaSrc : rgbaWin.data();
  for (auto &p : poly) {
    p.x -= (float)wx0;
    p.y -= (float)wy0;
  }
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
  // ---- 距离变换: 精确欧氏EDT ------------------------------
  // Felzenszwalb下抛物线包络精确解, 两相位按列/按行并行; 语义不变:
  // chamfer(m, srcFg) = 各像素到最近 { m!=0 == srcFg } 集合元素的距离。
  auto chamfer = [&](const std::vector<uint8_t> &m, bool srcFg) {
    return cfEdt2d(m, srcFg, W, H);
  };

  profStage("1b-window");
  // ---- 2. 多边形光栅化 + 距离场 → 内切圆心 = flood fill种子 -----------
  int seedX = -1, seedY = -1;
  std::vector<uint8_t> inside((size_t)W * H, 0); // 线框内区(3b背景采样排除用)
  {
    std::vector<float> xhits;
    for (int y = 0; y < H; y++) {
      float sy = y + 0.5f;
      xhits.clear();
      for (size_t i = 0; i < poly.size(); i++) {
        ImVec2 a = poly[i], b = poly[(i + 1) % poly.size()];
        if ((a.y <= sy && b.y > sy) || (b.y <= sy && a.y > sy)) {
          float t = (sy - a.y) / (b.y - a.y);
          xhits.push_back(a.x + t * (b.x - a.x));
        }
      }
      if (xhits.size() < 2)
        continue;
      std::sort(xhits.begin(), xhits.end());
      for (size_t i = 0; i + 1 < xhits.size(); i += 2) {
        int x0 = std::clamp((int)std::lround(xhits[i]), 0, W - 1);
        int x1 = std::clamp((int)std::lround(xhits[i + 1]), 0, W - 1);
        for (int x = x0; x <= x1; x++)
          inside[(size_t)y * W + x] = 255;
      }
    }
    auto dtrans = chamfer(inside, false); // inside内像素到外部的距?
    float best = 0;
    for (int y = 1; y < H - 1; y++)
      for (int x = 1; x < W - 1; x++) {
        size_t i = (size_t)y * W + x;
        if (inside[i] && dtrans[i] > best) {
          best = dtrans[i];
          seedX = x;
          seedY = y;
        }
      }
    if (seedX < 0)
      return false; // 多边形完全出?退?
  }

  profStage("2-raster");
  // ---- 3a. 灰度/亮度色度缓存 (多维分析 → YCbCr亮度/色度分离;
  //      亮度差与色度差独立度量 银灰vs白底等仅亮度差"边界可分辩") --------
  // HSV多维权重: 全0时与纯YCbCr判据行为完全一致
  const float hueW = std::clamp(params.hueWeight, 0.0f, 1.0f);
  const float satW = std::clamp(params.satWeight, 0.0f, 1.0f);
  const float valW = std::clamp(params.valWeight, 0.0f, 1.0f);
  const float hsvWsum = hueW + satW + valW;
  std::vector<float> grayMap((size_t)W * H);
  std::vector<float> cbMap((size_t)W * H); // Cb-128 [-128,127]
  std::vector<float> crMap((size_t)W * H); // Cr-128
  // HSV平面 — 按需分配 (默认权重0时3张map+逐像素HSV换算
  // 纯属浪费), 且转换整体并行化
  std::vector<float> hMap; // 色相 0~360
  std::vector<float> sMap; // 饱和度 0~1
  std::vector<float> vMap; // 明度 0~255
  if (hsvWsum > 0.0f) {
    hMap.resize((size_t)W * H);
    sMap.resize((size_t)W * H);
    vMap.resize((size_t)W * H);
  }
  {
    const uint8_t *src = rgba;
    const bool useHsv = hsvWsum > 0.0f;
    cfParallelFor(H, [&](int y) {
      for (int x = 0; x < W; x++) {
        size_t i = (size_t)y * W + x;
        float r = src[i * 4], g = src[i * 4 + 1], b = src[i * 4 + 2];
        grayMap[i] = 0.299f * r + 0.587f * g + 0.114f * b; // Y
        cbMap[i] = -0.169f * r - 0.331f * g + 0.5f * b;    // Cb-128
        crMap[i] = 0.5f * r - 0.419f * g - 0.081f * b;     // Cr-128
        if (!useHsv)
          continue;
        float mx = std::max(r, std::max(g, b));
        float mn = std::min(r, std::min(g, b));
        float d = mx - mn;
        vMap[i] = mx;
        sMap[i] = mx > 0.0f ? d / mx : 0.0f;
        float h = 0.0f;
        if (d > 1e-6f) {
          if (mx == r)
            h = 60.0f * std::fmod((g - b) / d, 6.0f);
          else if (mx == g)
            h = 60.0f * ((b - r) / d + 2.0f);
          else
            h = 60.0f * ((r - g) / d + 4.0f);
          if (h < 0.0f)
            h += 360.0f;
        }
        hMap[i] = h;
      }
    });
  }
    auto gray = [&](int x, int y) -> float {
    return grayMap[(size_t)y * W + x];
  };
  // 加权颜色距离²: YCbCr(亮度差+色度差0.25²权重) + HSV多维加权惩罚项
  // (色相环距离(圆形度量)/饱和度差/明度差各自归一化后加权平均,
  //  ×65025/3 归一到RGB量纲 — 满权重满差异 ≈ 255²/3, 与tol同量级)
  auto yccDist2 = [&](size_t i, float y, float cb, float cr, float h, float s,
                      float v) -> float {
    float dy = grayMap[i] - y;
    float dcb = cbMap[i] - cb;
    float dcr = crMap[i] - cr;
    float d2 = dy * dy + (dcb * dcb + dcr * dcr) * 0.0625f;
    if (hsvWsum > 0.0f) {
      float dh = std::fabs(hMap[i] - h);
      if (dh > 180.0f)
        dh = 360.0f - dh; // 色相环圆形距离
      dh *= (1.0f / 180.0f);
      float ds = sMap[i] - s;
      float dv = (vMap[i] - v) * (1.0f / 255.0f);
      float hsv2 =
          (hueW * dh * dh + satW * ds * ds + valW * dv * dv) / hsvWsum;
      d2 += hsv2 * (65025.0f / 3.0f);
    }
    return d2;
  };

  profStage("3a-maps");
  // ---- 3. 容差 flood fill (4邻域, YCbCr多维度量) -----------------------
  const uint8_t *seedPx = rgba + ((size_t)seedY * W + seedX) * 4;
  float tol = std::max(params.tolerance, 0.0f);
  int tol2 = (int)(tol * tol);
  std::vector<uint8_t> mask((size_t)W * H, 0);
  {
    size_t si = (size_t)seedY * W + seedX;
    float sY = grayMap[si], sCb = cbMap[si], sCr = crMap[si];
    float sH = 0, sS = 0, sV = 0; // HSV map按需分配
    if (hsvWsum > 0.0f) {
      sH = hMap[si];
      sS = sMap[si];
      sV = vMap[si];
    }
    auto colorMatch = [&](int x, int y) {
      return yccDist2((size_t)y * W + x, sY, sCb, sCr, sH, sS, sV) <=
             (float)tol2;
    };
    // 颜色谓词图并行预计算 — BFS逐像素现算yccDist2(串行数百万次)
    // 变为并行算图+span填充查表, 大区域快5~8倍
    std::vector<uint8_t> pred((size_t)W * H, 0);
    cfParallelFor(H, [&](int y) {
      for (int x = 0; x < W; x++)
        pred[(size_t)y * W + x] =
            yccDist2((size_t)y * W + x, sY, sCb, sCr, sH, sS, sV) <=
                    (float)tol2
                ? 1
                : 0;
    });
    cfSpanFill(pred, W, H, seedX, seedY, mask);
  }

    bool bgStrong = false;

  // distIn(inside)共享缓存 — 3b与3d各需一次, EDT虽并行仍省~3ms
  std::vector<float> distInsideCache;
  // Sobel梯度(gx/gy)共享 — 3b生长准入与8.3-A法线搜索复用 (一次并行预计算)
  std::vector<float> sobelGx, sobelGy;


  profStage("3-fill");
  // ---- 3b. 背景分割补全: 三范围综合采样背景色 → 非背景区并入目标 -------
  // 采样范围: a)线框沿条穿带(路径±6px) b)线框外包矩形环带
  // c)全图四周边缘条带 — 三源合并取RGB通道中位数=背景色(中位数抗噪)。
  // bgMask=YCbCr距离≥容差的全图像素; 目标 mask |= !bgMask。
  // 单种子flood fill只覆盖与种子同色区域(鱼身银灰), 无法覆盖目标内部
  // 颜色多样部分(目标内部颜色多样部分); 白底/纯色背景场景强对比目标区
  // 区自动并入, 边界=目标真实轮廓。
  // 环带背景占比<60% → 背景不均匀(复杂照片) → 禁用退回fg+梯度回退。
  {
    float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
    for (auto &p : poly) {
      bx0 = std::min(bx0, p.x);
      bx1 = std::max(bx1, p.x);
      by0 = std::min(by0, p.y);
      by1 = std::max(by1, p.y);
    }
    std::vector<uint8_t> rs, gs, bs; // 三源合并采样
    auto sample = [&](float fx, float fy, std::vector<uint8_t> *dstR = nullptr,
                      std::vector<uint8_t> *dstG = nullptr,
                      std::vector<uint8_t> *dstB = nullptr) {
      int x = (int)(fx + 0.5f), y = (int)(fy + 0.5f);
      if (x < 0 || x >= W || y < 0 || y >= H)
        return;
      const uint8_t *p = rgba + ((size_t)y * W + x) * 4;
      (dstR ? *dstR : rs).push_back(p[0]);
      (dstG ? *dstG : gs).push_back(p[1]);
      (dstB ? *dstB : bs).push_back(p[2]);
    };
    // a) 线框线条穿带: 沿poly路径±6px邻域(线条两侧, 用户画框穿越区域)
    //    单独收集 鈥?条带均匀(占比?0%)时是背景色的高置信直接判?
    std::vector<uint8_t> trs, tgs, tbs;
    {
      int stride = std::max(1, (int)poly.size() / 512);
      for (size_t i = 0; i < poly.size(); i += stride) {
        ImVec2 &p = poly[i];
        ImVec2 &q = poly[(i + 1) % poly.size()];
        float tx = q.x - p.x, ty = q.y - p.y;
        float tl = std::sqrt(tx * tx + ty * ty);
        if (tl < 1e-5f)
          continue;
        float nx = -ty / tl * 6.0f, ny = tx / tl * 6.0f;
        sample(p.x + nx, p.y + ny, &trs, &tgs, &tbs);
        sample(p.x - nx, p.y - ny, &trs, &tgs, &tbs);
        sample(p.x, p.y, &trs, &tgs, &tbs); // 线上点(线条自身覆盖大)
      }
    }
    // b) 线框外包矩形环带: bbox外扩12%框带, 步进4px
    std::vector<uint8_t> ers, egs, ebs; // 环带单独样本 (环带若背景
                                        // 占比≥80% = 高置信背景独立判断;
                                        // 条带横穿目标+背景混合时①失效 →
                                        // 合并中值=混合色→失效 → 部分
                                        // def bgUsable=false 鈫?mask=fg0
                                        // 局部: 凸出部/凹陷部主体带全保留
    float margin = 0.12f * std::max(bx1 - bx0, by1 - by0) + 4.0f;
    int ex0 = std::max(0, (int)(bx0 - margin));
    int ey0 = std::max(0, (int)(by0 - margin));
    int ex1 = std::min(W - 1, (int)(bx1 + margin));
    int ey1 = std::min(H - 1, (int)(by1 + margin));
    // 步长自适应封顶采样数(≈≤64K/源) — 大窗口固定4px步长产生
    // 10万+采样, 中位数/占比统计成本随之膨胀
    int estep = std::max(
        4, (int)std::sqrt((float)std::max((ex1 - ex0 + 1) * (ey1 - ey0 + 1),
                                          1) /
                          65536.0f) +
            1);
    for (int y = ey0; y <= ey1; y += estep)
      for (int x = ex0; x <= ex1; x += 4) {
        if (inside[(size_t)y * W + x])
          continue; // 排除线框内(目标区)
        sample((float)x, (float)y, &ers, &egs, &ebs);
      }
    // c) 全图四周边缘条带(四边6%, 步进4px) — 目标通常不在图像边缘
    {
      int bw = std::max(4, (int)(std::min(W, H) * 0.06f));
      int bstep =
          std::max(4, (int)std::sqrt((float)((size_t)W * H) / 65536.0f) + 1);
      for (int y = 0; y < H; y += bstep)
        for (int x = 0; x < W; x += bstep) {
          if (x < bw || x >= W - bw || y < bw || y >= H - bw)
            sample((float)x, (float)y);
        }
    }
    // 背景判定: ①线框贯穿条带占比≥80% = 高置信直接判断(用户画框穿越区域
    // 纯色 → 该色即背景, 验收指示); ②否则三源合并占比≥60% 启用
    float bgR = 0, bgG = 0, bgB = 0;
    bool bgUsable = false;
    auto med = [](std::vector<uint8_t> &v) {
      // 256桶计数中位数 O(n) — 取v[v.size()/2](上中位)与排序语义一致
      if (v.empty())
        return 0.0f;
      int hist[256] = {0};
      for (uint8_t x : v)
        hist[x]++;
      size_t half = v.size() / 2 + 1, acc = 0;
      for (int i = 0; i < 256; i++) {
        acc += hist[i];
        if (acc >= half)
          return (float)i;
      }
      return 255.0f;
    };
    auto toY = [&](float r, float g, float b) {
      return 0.299f * r + 0.587f * g + 0.114f * b;
    };
    auto toCb = [&](float r, float g, float b) {
      return -0.169f * r - 0.331f * g + 0.5f * b;
    };
    auto toCr = [&](float r, float g, float b) {
      return 0.5f * r - 0.419f * g - 0.081f * b;
    };
    auto ratioNear = [&](std::vector<uint8_t> &v1, std::vector<uint8_t> &v2,
                         std::vector<uint8_t> &v3, float by, float bcb,
                         float bcr) {
      int nearCnt = 0;
      for (size_t i = 0; i < v1.size(); i++) {
        float dy = toY(v1[i], v2[i], v3[i]) - by;
        float dcb = toCb(v1[i], v2[i], v3[i]) - bcb;
        float dcr = toCr(v1[i], v2[i], v3[i]) - bcr;
        if (dy * dy + (dcb * dcb + dcr * dcr) * 0.0625f <= (float)tol2)
          nearCnt++;
      }
      return v1.empty()
                 ? 0.0f
                 : (float)nearCnt * 100.0f / (float)v1.size();
    };
    // ①环形高置信判断 (占比≥80%): 环带在线框外包围矩形之外= 框外区域,
    // 目标居中时环带为纯背景, 其背景优先验证远高于条带(条带可能横穿目标
    // 内部, 线框沿目标主体画时条带均化落在目标色上, 误将目标内部色判
    // 为背景 → 与该色同色的目标部分被排除。环带不受影响, 优先判定。
    if ((int)ers.size() >= 32) {
      bgR = med(ers);
      bgG = med(egs);
      bgB = med(ebs);
      if (ratioNear(ers, egs, ebs, toY(bgR, bgG, bgB),
                    toCb(bgR, bgG, bgB),
                    toCr(bgR, bgG, bgB)) >= 80.0f) {
        bgUsable = true;
        bgStrong = true;
      }
    }
    // ②条带高置信判断 (占比≥80%): 环带含干扰物时退而其次
    if (!bgUsable && (int)trs.size() >= 32) {
      bgR = med(ers);
      bgG = med(egs);
      bgB = med(ebs);
      if (ratioNear(ers, egs, ebs, toY(bgR, bgG, bgB),
                    toCb(bgR, bgG, bgB),
                    toCr(bgR, bgG, bgB)) >= 80.0f) {
        bgUsable = true;
        bgStrong = true;
      }
    }
    // 鈶?三源合并占比?0%
    if (!bgUsable && (int)rs.size() >= 32) {
      bgR = med(rs);
      bgG = med(gs);
      bgB = med(bs);
      if (ratioNear(rs, gs, bs, toY(bgR, bgG, bgB), toCb(bgR, bgG, bgB),
                    toCr(bgR, bgG, bgB)) >= 60.0f)
        bgUsable = true;
    }
    if (bgUsable) {
      float bgY = toY(bgR, bgG, bgB), bgCb = toCb(bgR, bgG, bgB),
            bgCr = toCr(bgR, bgG, bgB);
      // 背景色的HSV种子 (HSV多维判据; 由RGB中位数转换, 抗采样噪声)
      float bgH = 0.0f, bgS = 0.0f, bgV = 0.0f;
      {
        float bmx = std::max((float)bgR, std::max((float)bgG, (float)bgB));
        float bmn = std::min((float)bgR, std::min((float)bgG, (float)bgB));
        float bd = bmx - bmn;
        bgV = bmx;
        bgS = bmx > 0.0f ? bd / bmx : 0.0f;
        if (bd > 1e-6f) {
          if (bmx == (float)bgR)
            bgH = 60.0f * std::fmod(((float)bgG - (float)bgB) / bd, 6.0f);
          else if (bmx == (float)bgG)
            bgH = 60.0f * (((float)bgB - (float)bgR) / bd + 2.0f);
          else
            bgH = 60.0f * (((float)bgR - (float)bgG) / bd + 4.0f);
          if (bgH < 0.0f)
            bgH += 360.0f;
        }
      }
        // 非背景区并入限种子化G邻域内, 目标=fg ∧ (!bg ∧ dist(fg)≤G)
        // (远处同类纹理与线框无关, 不并入;
        //  G=法线吸附搜索半径同源, 荷叶/水面等贴邻区正常并入)
        // bg判定容差×1.5: 背景色是估值有偏差, 海水/天空渐变带应宽松
        // 归入背景(边界由轮廓锐度兜底, 防止渐变带把孤立噪声等噪声
        // 与目标连通后并入 (渐变桥噪声并入根?
        float diagPoly = std::sqrt((bx1 - bx0) * (bx1 - bx0) +
                                   (by1 - by0) * (by1 - by0));
        float scaleSpan = std::fabs(params.scale - 0.5f) * 2.0f *
                          std::sqrt((float)W * W + (float)H * H);
        float G = std::clamp(diagPoly * 0.15f + scaleSpan, 4.0f, 4096.0f);
        // 各像素到fgMask的距离(仅死代码引用, 无需全窗EDT)
        // 种子局部化自适应: fg0占框内<40% =
        // 种子落在局部纹理区(flood fill tol 未跨过目标内部的色差带) →
        // 此时宽松并入门槛(x1.5²)会把"与背景中等差异的目标主体"(银白
        // 鱼体 vs 白底 螖Y鈮?0) 判为相似背景而永不并?鈫?mask=局部带?
        // fg0局部化时收紧并入门槛至 1脳tol虏 (银白?d2鈮?600>1024 鈫?并入);
        // fg0正常案例维持宽松不变(零回?
        int fg0In = 0, inAll = 0;
        for (int i = 0; i < W * H; i++)
          if (inside[i]) {
            inAll++;
            if (mask[i])
              fg0In++;
          }
        bool seedLocal = inAll > 0 && fg0In * 100 < inAll * 40;
        float bgTol2 = (float)tol2 * (seedLocal ? 1.0f : 2.25f); // 1.5虏 宽松背景容差
        profStage("3b-sample");
        // distIn(inside)共享缓存 (3d复用)
        if (distInsideCache.empty())
          distInsideCache = chamfer(inside, true);
        const std::vector<float> &distIn = distInsideCache;
        profStage("3b-distin"); // 像素到线框内区的距离
        // ---- 3b-v3 三段式并入: ①Sobel阻断生长(跨软渐变, 硬边阻断)
        // ②封闭非bg岛回收(硬边裁后仍属目标的封闭凸出, 面积≥fg0×50%)
        // ③图缘连通区永不并入(延伸出框的背景: 白底/浅海水/草地)
        {
        // Sobel梯度图一次预计算(并行) —
        // 存gx/gy (8.3-A法线搜索需要对齐方向, 仅存幅值不够)
        sobelGx.resize((size_t)W * H);
        sobelGy.resize((size_t)W * H);
        cfParallelFor(H, [&](int y) {
          for (int x = 0; x < W; x++) {
            auto gg = [&](int xx, int yy) {
              return grayMap[(size_t)std::clamp(yy, 0, H - 1) * W +
                             std::clamp(xx, 0, W - 1)];
            };
            float gx = (gg(x + 1, y - 1) + 2 * gg(x + 1, y) +
                        gg(x + 1, y + 1)) -
                       (gg(x - 1, y - 1) + 2 * gg(x - 1, y) +
                        gg(x - 1, y + 1));
            float gy = (gg(x - 1, y + 1) + 2 * gg(x, y + 1) +
                        gg(x + 1, y + 1)) -
                       (gg(x - 1, y - 1) + 2 * gg(x, y - 1) +
                        gg(x + 1, y - 1));
            sobelGx[(size_t)y * W + x] = gx;
            sobelGy[(size_t)y * W + x] = gy;
          }
        });
        const float edgeMag = 100.0f; // 强图像边界阻断阈值
        const float edgeMag2 = edgeMag * edgeMag;
        // 生长elig = 非bg ∧ G邻域 ∧ (Sobel通畅 ∨ 原mask邻接) —
        // 访问集合与逐像素BFS等价 (种子可无Sobel条件, 但强边不可穿越);
        // span填充快于逐像素BFS (大窗口串行80ms → ~15ms)
        std::vector<uint8_t> eligG((size_t)W * H);
        cfParallelFor(H, [&](int y) {
          for (int x = 0; x < W; x++) {
            size_t j = (size_t)y * W + x;
            if (mask[j]) { // 原mask像素不可作为生长穿越点
              eligG[j] = 0;
              continue;
            }
            if (yccDist2(j, bgY, bgCb, bgCr, bgH, bgS, bgV) <= bgTol2 ||
                distIn[j] > G) {
              eligG[j] = 0;
              continue;
            }
            bool adj = (x > 0 && mask[j - 1]) || (x < W - 1 && mask[j + 1]) ||
                       (y > 0 && mask[j - W]) || (y < H - 1 && mask[j + W]);
            float smx = sobelGx[j], smy = sobelGy[j];
            eligG[j] = (smx * smx + smy * smy < edgeMag2 || adj) ? 1 : 0;
          }
        });
        // 种子收集: 原mask邻接的合格像素 (逐个span填充, 区域互不相交)
        std::vector<int> seeds;
        seeds.reserve(4096);
        for (int y = 0; y < H; y++)
          for (int x = 0; x < W; x++) {
            size_t i = (size_t)y * W + x;
            if (!mask[i] || !eligG[i])
              continue;
            bool adj = (x > 0 && mask[i - 1]) || (x < W - 1 && mask[i + 1]) ||
                       (y > 0 && mask[i - W]) || (y < H - 1 && mask[i + W]);
            if (adj)
              seeds.push_back((int)i);
          }
        for (int sIdx : seeds)
          cfSpanFill(eligG, W, H, sIdx % W, sIdx / W, mask);
        profStage("3b-grow");
          // 前置判定 — 无非bg候选像素时整个岛回收可跳过 (回收结果必为
          // 空; 干净背景/合成图典型情形, 省全窗EDT+全图发现扫描 ~30ms)
          std::atomic<int> candAny{0};
          cfParallelFor(H, [&](int y) {
            for (int x = 0; x < W; x++) {
              size_t i = (size_t)y * W + x;
              if (!mask[i] &&
                  yccDist2(i, bgY, bgCb, bgCr, bgH, bgS, bgV) > bgTol2) {
                candAny.store(1, std::memory_order_relaxed);
                break;
              }
            }
          });
          if (candAny.load(std::memory_order_relaxed)) {
            auto distFg2 = chamfer(mask, true); // 到当前mask的距?
            std::vector<uint8_t> island((size_t)W * H, 0);
            std::vector<uint8_t> v2((size_t)W * H, 0);
            int fgArea = 0;
            for (int i = 0; i < W * H; i++)
              if (mask[i])
                fgArea++;
            for (int sy = 0; sy < H; sy++)
              for (int sx = 0; sx < W; sx++) {
                size_t s0 = (size_t)sy * W + sx;
                if (!mask[s0] || v2[s0])
                  continue;
                // 非bg连通块 (含邻扩展的候选非bg像素)
                std::vector<int> blk;
                std::vector<int> q2;
                q2.push_back((int)s0);
                v2[s0] = 1;
                size_t h2 = 0;
                bool touchEdge = false;
                while (h2 < q2.size()) {
                  int c = q2[h2++];
                  blk.push_back(c);
                  int cx = c % W, cy = c / W;
                  if (cx < 2 || cx >= W - 2 || cy < 2 || cy >= H - 2)
                    touchEdge = true;
                  const int nb[4][2] = {{cx + 1, cy}, {cx - 1, cy},
                                        {cx, cy + 1}, {cx, cy - 1}};
                  for (auto &nn : nb) {
                    int nx = nn[0], ny = nn[1];
                    if (nx < 0 || nx >= W || ny < 0 || ny >= H)
                      continue;
                    size_t ni = (size_t)ny * W + nx;
                    if (v2[ni])
                      continue;
                    if (mask[ni]) {
                      v2[ni] = 1;
                      q2.push_back(ni);
                      continue;
                    }
                    if (yccDist2(ni, bgY, bgCb, bgCr, bgH, bgS, bgV) > bgTol2 &&
                        distFg2[ni] <= G) {
                      v2[ni] = 1;
                      q2.push_back(ni);
                      blk.push_back(ni); // 非bg候选计入块(岛屿回收统计)
                    }
                  }
                }
                // 非mask候选连通子块分解 每个子块独立过滤
                // (子块触图缘弃 / 面积>fgArea×20%弃 / 其余=封闭凸出物回收)
                {
                  std::vector<uint8_t> candV((size_t)W * H, 0);
                  for (int c : blk)
                    if (!mask[c])
                      candV[c] = 1;
                  // 仅遍历本块候选像素 (全图重扫=O(块数×W×H),
                  // 噪声图数百候选块→数百ms; candV仅在blk像素置位, 遍历等价)
                  for (int c : blk) {
                    size_t s0 = (size_t)c;
                    if (!candV[s0])
                      continue;
                      std::vector<int> sub;
                      std::vector<int> q3;
                      q3.push_back((int)s0);
                      candV[s0] = 0;
                      size_t h3 = 0;
                      bool subEdge = false;
                      while (h3 < q3.size()) {
                        int c = q3[h3++];
                        sub.push_back(c);
                        int cx = c % W, cy = c / W;
                        if (cx < 2 || cx >= W - 2 || cy < 2 || cy >= H - 2)
                          subEdge = true;
                        const int nb[4][2] = {{cx + 1, cy}, {cx - 1, cy},
                                              {cx, cy + 1}, {cx, cy - 1}};
                        for (auto &nn : nb) {
                          int nx = nn[0], ny = nn[1];
                          if (nx < 0 || nx >= W || ny < 0 || ny >= H)
                            continue;
                          size_t ni = (size_t)ny * W + nx;
                          if (candV[ni]) {
                            candV[ni] = 0;
                            q3.push_back(ni);
                          }
                        }
                      }
                      if (subEdge || (int)sub.size() > fgArea * 20 / 100)
                        continue; // 图缘子块/巨块 = 背景, 弃
                      for (int c : sub)
                        island[c] = 1; // 封闭凸出物小?鈫?并入
                    }
                }
              }
            for (int i = 0; i < W * H; i++)
              if (island[i])
                mask[i] = 255;
          }
        }
        profStage("3b-island");
        // 连通性过滤 目标=与种子空间连通的区域 → 排除远处与线框无关的
        // 非背景噪声块(白浪花/漂浮物等, 远处阴影区并入根除)
        {
          // span填充 (访问集合与逐像素BFS一致)
          std::vector<uint8_t> conn((size_t)W * H, 0);
          cfSpanFill(mask, W, H, seedX, seedY, conn);
          mask = std::move(conn);
        }
      }
  }

  profStage("3b-bgseg");

  // ---- 3c. 框内主类校验 (多目标混合框选, 通用非过拟合) ------
  // 线框内是"目标+背景"混合(多棵树/草地间隙/卵石+水草等), 单种子flood
  // fill的种子可能落在背景类中 → fgMask只占框内少数且与用户意图不符。
  // fg∩inside < inside的25% → 触发双类分割: 线框内像素2-means(YCbCr,
  // 亮度主轴初始化聚类; 目标类: 框内占比-框外占比最大者→框内显著存在。
  // 框外稀疏率=用户框住的目标; mask=目标类(框内+全图)重构+连通过滤。
  // (无>75%对称触发: 目标占框内比例过高时k-means分裂会把浅色主体并入
  //  背景类, 轮廓退回成内部斜切形; 多目标场景该分支同样达不到目的,
  //  维持已知限制tol64可用)
  {
    int inCnt = 0, fgIn = 0;
    for (int i = 0; i < W * H; i++)
      if (inside[i]) {
        inCnt++;
        if (mask[i])
          fgIn++;
      }
    if (inCnt > 0 && fgIn * 100 < inCnt * 25) {
      // 触发条件(保守, 视觉验证: 50%阈值会破坏fg占0-90%的正常
      // 场景): fg只占框内<25% = 种子明显落在少数派背景类才重度干预
      // 线框内像素采样(步进2px)
      std::vector<size_t> idx;
      for (int y = 0; y < H; y += 2)
        for (int x = 0; x < W; x += 2)
          if (inside[(size_t)y * W + x])
            idx.push_back((size_t)y * W + x);
      if ((int)idx.size() >= 64) {
        // 初始中心: 框内亮度四分位(稳定主轴初始化)
        std::vector<float> ys;
        ys.reserve(idx.size());
        for (size_t k = 0; k < idx.size(); k++)
          ys.push_back(grayMap[idx[k]]);
        std::sort(ys.begin(), ys.end());
        float c1[3] = {ys[ys.size() / 4], 0, 0};
        float c2[3] = {ys[ys.size() * 3 / 4], 0, 0};
        auto memOf = [&](size_t i) {
          float d1 = (grayMap[i] - c1[0]) * (grayMap[i] - c1[0]) +
                     ((cbMap[i] - c1[1]) * (cbMap[i] - c1[1]) +
                      (crMap[i] - c1[2]) * (crMap[i] - c1[2])) *
                         0.0625f;
          float d2 = (grayMap[i] - c2[0]) * (grayMap[i] - c2[0]) +
                     ((cbMap[i] - c2[1]) * (cbMap[i] - c2[1]) +
                      (crMap[i] - c2[2]) * (crMap[i] - c2[2])) *
                         0.0625f;
          return d1 <= d2 ? 0 : 1;
        };
        int nFin[2] = {0, 0};
        for (int it = 0; it < 8; it++) { // 2-means迭代
          float s[2][3] = {{0, 0, 0}, {0, 0, 0}};
          nFin[0] = nFin[1] = 0;
          for (size_t k = 0; k < idx.size(); k++) {
            size_t i = idx[k];
            int m = memOf(i);
            s[m][0] += grayMap[i];
            s[m][1] += cbMap[i];
            s[m][2] += crMap[i];
            nFin[m]++;
          }
          if (nFin[0]) {
            c1[0] = s[0][0] / nFin[0];
            c1[1] = s[0][1] / nFin[0];
            c1[2] = s[0][2] / nFin[0];
          }
          if (nFin[1]) {
            c2[0] = s[1][0] / nFin[1];
            c2[1] = s[1][1] / nFin[1];
            c2[2] = s[1][2] / nFin[1];
          }
        }
        if (nFin[0] > 0 && nFin[1] > 0) {
          // 目标类判定: 框内占比 - 框外占比 (差最大→用户框住的目标)
          auto classScore = [&](const float *c) {
            int inC = 0, inT = 0, outC = 0, outT = 0;
            for (int y = 0; y < H; y += 3)
              for (int x = 0; x < W; x += 3) {
                size_t i = (size_t)y * W + x;
                float d = (grayMap[i] - c[0]) * (grayMap[i] - c[0]) +
                          ((cbMap[i] - c[1]) * (cbMap[i] - c[1]) +
                           (crMap[i] - c[2]) * (crMap[i] - c[2])) *
                              0.0625f;
                bool mem = d <= (float)tol2;
                if (inside[i]) {
                  inT++;
                  if (mem)
                    inC++;
                } else {
                  outT++;
                  if (mem)
                    outC++;
                }
              }
            float rin = inT ? (float)inC / inT : 0;
            float rout = outT ? (float)outC / outT : 0;
            return rin - rout;
          };
          const float *tc = classScore(c1) >= classScore(c2) ? c1 : c2;
          const float *bc = classScore(c1) >= classScore(c2) ? c2 : c1;
          // 重构mask: Voronoi最近类中心分割(与2-means一致, 类半径自适应;
          // 固定容差会因类距离>用户容差而几乎空集 → 全图目标类像素级)
          std::vector<uint8_t> nm((size_t)W * H, 0);
          for (int i = 0; i < W * H; i++) {
            float dt = (grayMap[i] - tc[0]) * (grayMap[i] - tc[0]) +
                       ((cbMap[i] - tc[1]) * (cbMap[i] - tc[1]) +
                        (crMap[i] - tc[2]) * (crMap[i] - tc[2])) *
                           0.0625f;
            float db = (grayMap[i] - bc[0]) * (grayMap[i] - bc[0]) +
                       ((cbMap[i] - bc[1]) * (cbMap[i] - bc[1]) +
                        (crMap[i] - bc[2]) * (crMap[i] - bc[2])) *
                           0.0625f;
            if (dt <= db)
              nm[i] = 255;
          }
          // 连通过滤 从框内目标类像素BFS(种子可能已不属于新目标类)
          {
            std::vector<uint8_t> conn((size_t)W * H, 0);
            std::vector<uint8_t> vis((size_t)W * H, 0);
            std::vector<std::pair<int, int>> queue;
            int sx = -1, sy = -1;
            for (int y = 0; y < H && sx < 0; y += 2)
              for (int x = 0; x < W; x += 2)
                if (inside[(size_t)y * W + x] && nm[(size_t)y * W + x]) {
                  sx = x;
                  sy = y;
                  break;
                }
            if (sx >= 0) {
              queue.reserve((size_t)(W * H) / 4 + 16);
              size_t head = 0;
              queue.push_back({sx, sy});
              vis[(size_t)sy * W + sx] = 1;
              while (head < queue.size()) {
                auto [x, y] = queue[head++];
                conn[(size_t)y * W + x] = 255;
                const int nb[4][2] = {{x + 1, y}, {x - 1, y},
                                      {x, y + 1}, {x, y - 1}};
                for (auto &nn : nb) {
                  int nx = nn[0], ny = nn[1];
                  if (nx < 0 || nx >= W || ny < 0 || ny >= H)
                    continue;
                  if (vis[(size_t)ny * W + nx])
                    continue;
                  if (nm[(size_t)ny * W + nx]) {
                    vis[(size_t)ny * W + nx] = 1;
                    queue.push_back({nx, ny});
                  }
                }
              }
            }
            // 质量守卫(): 分裂后目标类框内占比20~90%才采用
            // (分裂退化成全吞/全空时保留原mask, 最坏不劣化)
            int newIn = 0;
            for (int i = 0; i < W * H; i++)
              if (inside[i] && conn[i])
                newIn++;
            bool guardOk =
                inCnt > 0 && newIn * 100 >= inCnt * 20 &&
                newIn * 100 <= inCnt * 90;
            if (guardOk)
              mask = std::move(conn);
          }
        }
      }
    }
  }


  profStage("3c-dual");
  // ---- 3d. 目标范围约束: mask ⊆ 线框G邻域 ("线框附近匹配"语义总开关) ----
  // 目标像素若在线框远处(同类相邻树冠/延伸物), 超出G不纳入吸附目标
  // 防止红线伸出用户框选范围(框外同类延伸)
  {
    float px0 = 1e9f, py0 = 1e9f, px1 = -1e9f, py1 = -1e9f;
    for (auto &p : poly) {
      px0 = std::min(px0, p.x);
      px1 = std::max(px1, p.x);
      py0 = std::min(py0, p.y);
      py1 = std::max(py1, p.y);
    }
    float diagPoly = std::sqrt((px1 - px0) * (px1 - px0) +
                               (py1 - py0) * (py1 - py0));
    float scaleSpanG = std::fabs(params.scale - 0.5f) * 2.0f *
                       std::sqrt((float)W * W + (float)H * H);
    float G2 = std::clamp(diagPoly * 0.15f + scaleSpanG, 4.0f, 4096.0f);
    // 复用3b的distIn(inside)缓存
    if (distInsideCache.empty())
      distInsideCache = chamfer(inside, true);
    const std::vector<float> &distIn = distInsideCache; // 全图像素到线框内区的距离
    for (int i = 0; i < W * H; i++)
      if (mask[i] && distIn[i] > G2)
        mask[i] = 0;
  }


  profStage("3d-span");
  // ---- 3e. 形态学开运算(r=2px): 去叶簇级孤立毛刺, 保持主轮廓形状 ------
  {
    const float rOpen = 2.0f;
    // 3e开运算阈值两步并行化
    if (rOpen == 2.0f) {
      // rOpen=2px时邻域法与EDT精确等价, 省两次全窗EDT(~14ms@1.8Mpx):
      //  腐蚀(到bg欧氏距≥2) ⟺ 自身+8邻域全前景 (窗外视为前景=EDT窗外无bg语义)
      //  重建膨胀(到ero欧氏距≤2) ⟺ 4邻域两步扩散 (整数格点 L1≤2 ⟺ L2≤2)
      std::vector<uint8_t> ero((size_t)W * H, 0);
      cfParallelFor(H, [&](int y) {
        for (int x = 0; x < W; x++) {
          size_t i = (size_t)y * W + x;
          if (!mask[i])
            continue;
          bool e8 = (x <= 0 || mask[i - 1]) && (x >= W - 1 || mask[i + 1]) &&
                    (y <= 0 || mask[i - W]) && (y >= H - 1 || mask[i + W]) &&
                    (x <= 0 || y <= 0 || mask[i - W - 1]) &&
                    (x >= W - 1 || y <= 0 || mask[i - W + 1]) &&
                    (x <= 0 || y >= H - 1 || mask[i + W - 1]) &&
                    (x >= W - 1 || y >= H - 1 || mask[i + W + 1]);
          if (e8)
            ero[i] = 255;
        }
      });
      auto dil4 = [&](const std::vector<uint8_t> &srcc,
                      std::vector<uint8_t> &dst) {
        cfParallelFor(H, [&](int y) {
          for (int x = 0; x < W; x++) {
            size_t i = (size_t)y * W + x;
            if (srcc[i] || (x > 0 && srcc[i - 1]) ||
                (x < W - 1 && srcc[i + 1]) || (y > 0 && srcc[i - W]) ||
                (y < H - 1 && srcc[i + W]))
              dst[i] = 255;
          }
        });
      };
      std::vector<uint8_t> dil((size_t)W * H, 0);
      dil4(ero, dil);
      dil4(dil, ero); // ero复用为开运算结果 (dil2 ⊇ ero)
      cfParallelFor(H, [&](int y) {
        for (int x = 0; x < W; x++) {
          size_t i = (size_t)y * W + x;
          mask[i] = ero[i] ? 255 : 0;
        }
      });
    } else {
      auto distIn2 = chamfer(mask, false);
      std::vector<uint8_t> ero((size_t)W * H, 0);
      cfParallelFor(H, [&](int y) {
        for (int x = 0; x < W; x++) {
          size_t i = (size_t)y * W + x;
          if (mask[i] && distIn2[i] >= rOpen)
            ero[i] = 255;
        }
      });
      auto distEro = chamfer(ero, true);
      cfParallelFor(H, [&](int y) {
        for (int x = 0; x < W; x++) {
          size_t i = (size_t)y * W + x;
          if (ero[i])
            continue;
          mask[i] = (distEro[i] <= rOpen) ? 255 : 0;
        }
      });
    }
  }


  profStage("3e-open");
  // ---- 4. 羽化: mask bbox局部可分离高斯模糊 (sigma=radius/2) ----------
  float feather = std::clamp(params.feather, 0.0f, 50.0f);
  if (feather >= 0.5f) {
    int r = (int)std::ceil(feather);
    int bx0 = W, by0 = H, bx1 = -1, by1 = -1;
    for (int y = 0; y < H; y++) {
      const uint8_t *row = &mask[(size_t)y * W];
      for (int x = 0; x < W; x++) {
        if (row[x]) {
          bx0 = std::min(bx0, x);
          bx1 = std::max(bx1, x);
          by0 = std::min(by0, y);
          by1 = std::max(by1, y);
        }
      }
    }
    if (bx1 < 0)
      return false; // 空mask(种子自身必在, 纯前景)
    bx0 = std::max(bx0 - r - 1, 0);
    by0 = std::max(by0 - r - 1, 0);
    bx1 = std::min(bx1 + r + 1, W - 1);
    by1 = std::min(by1 + r + 1, H - 1);
    int bw = bx1 - bx0 + 1, bh = by1 - by0 + 1;
    float sigma = std::max(feather / 2.0f, 0.5f);
    float t2s2 = 2.0f * sigma * sigma;
    std::vector<float> kern((size_t)r * 2 + 1);
    float ksum = 0;
    for (int i = -r; i <= r; i++) {
      kern[i + r] = std::exp(-(float)(i * i) / t2s2);
      ksum += kern[i + r];
    }
    for (auto &v : kern)
      v /= ksum;
    std::vector<float> tmp((size_t)bw * bh);
    for (int y = by0; y <= by1; y++) {
      const uint8_t *sr = &mask[(size_t)y * W];
      float *dr = &tmp[(size_t)(y - by0) * bw];
      for (int x = bx0; x <= bx1; x++) {
        float a = 0;
        for (int kk = -r; kk <= r; kk++) {
          int nx = std::clamp(x + kk, bx0, bx1);
          a += sr[nx] * kern[kk + r];
        }
        dr[x - bx0] = a;
      }
    }
    for (int x = 0; x < bw; x++) {
      std::vector<float> col((size_t)bh);
      for (int y = 0; y < bh; y++)
        col[y] = tmp[(size_t)y * bw + x];
      for (int y = 0; y < bh; y++) {
        float a = 0;
        for (int kk = -r; kk <= r; kk++) {
          int ny = std::clamp(y + kk, 0, bh - 1);
          a += col[ny] * kern[kk + r];
        }
        mask[(size_t)(y + by0) * W + (x + bx0)] =
            (uint8_t)std::clamp(a + 0.5f, 0.0f, 255.0f);
      }
    }
  }


  profStage("4-feather");
  // ---- 5. 二值化 (鈮?28=0.5等值线: 高斯模糊?.5等值线保持原边界位?
  //      羽化只平滑不位移; >64会外移边界破坏吸附精度 ----------------------
  for (auto &v : mask)
    v = v >= 128 ? 255 : 0;

  // ---- 6. 缩放 (以原线框为基准中心缩放匹配) ------------------
  // k=(scale-0.5)*2∈[-1,1]; 分割(0~5)不受scale影响, 此处基于已分割mask:
  //   k<0 向内收缩: mask按EDT腐蚀(-k×最大内切半径), 仅保留最深点连通域
  //       (腐蚀后为空 → 目标收缩至消失, 匹配失败)
  //   k>0 向外扩张: mask膨胀(k×窗口对角线) (1=扩张至全窗口)
  // 吸附参考poly绕bbox中心缩放(1+k, 下限0.05) — 缩放改变线框形状以匹配轮廓;
  // scaleOffset≠0时吸附跳过梯度验证且R×1.5 (参考边界为人工缩放)
  float k = (params.scale - 0.5f) * 2.0f;
  float scaleOffset = std::clamp(k, -1.0f, 1.0f);
  if (std::fabs(scaleOffset) > 0.001f) {
    if (scaleOffset < 0) {
      auto dMask = chamfer(mask, false); // 前景像素到背景距离 (并行EDT)
      float maxIn = 0;
      size_t coreIdx = 0;
      for (size_t i = 0; i < mask.size(); i++) {
        if (mask[i] && dMask[i] > maxIn) {
          maxIn = dMask[i];
          coreIdx = i;
        }
      }
      float shrink = -scaleOffset * maxIn;
      std::vector<uint8_t> ero((size_t)W * H, 0);
      cfParallelFor(H, [&](int y) {
        for (int x = 0; x < W; x++) {
          size_t i = (size_t)y * W + x;
          if (mask[i] && dMask[i] > shrink)
            ero[i] = 255;
        }
      });
      if (!ero[coreIdx])
        return false; // 收缩至消失 (scale=0语义)
      std::vector<uint8_t> core((size_t)W * H, 0);
      cfSpanFill(ero, W, H, (int)(coreIdx % (size_t)W),
                 (int)(coreIdx / (size_t)W), core); // 保最深点连通域
      mask = std::move(core);
    } else {
      auto dMask = chamfer(mask, true); // 各像素到最近前景距离 (并行EDT)
      float dOut = scaleOffset * std::sqrt((float)W * W + (float)H * H);
      std::vector<uint8_t> dil((size_t)W * H, 0);
      cfParallelFor(H, [&](int y) {
        for (int x = 0; x < W; x++) {
          size_t i = (size_t)y * W + x;
          if (dMask[i] <= dOut)
            dil[i] = 255;
        }
      });
      mask = std::move(dil);
    }
    // 参考poly绕bbox中心缩放 (线框形状随滑块向内收缩/向外扩张)
    float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
    for (auto &p : poly) {
      bx0 = std::min(bx0, p.x);
      bx1 = std::max(bx1, p.x);
      by0 = std::min(by0, p.y);
      by1 = std::max(by1, p.y);
    }
    float pcx = 0.5f * (bx0 + bx1), pcy = 0.5f * (by0 + by1);
    float sf = std::max(1.0f + scaleOffset, 0.05f);
    for (auto &p : poly) {
      p.x = pcx + (p.x - pcx) * sf;
      p.y = pcy + (p.y - pcy) * sf;
    }
  }

  profStage("5b-scale");

  // ---- 7. 参考路径: 线框沿弧长±2px等距密集采样 ------------------------
  std::vector<ImVec2> path;
  float diagR;
  {
    float perim = 0;
    int nc = (int)poly.size();
    for (int i = 0; i < nc; i++) {
      ImVec2 &a = poly[i];
      ImVec2 &b = poly[(i + 1) % nc];
      perim += std::sqrt((b.x - a.x) * (b.x - a.x) +
                         (b.y - a.y) * (b.y - a.y));
    }
    if (perim < 8)
      return false;
    int target = std::clamp((int)(perim / 2.0f), 256, 8192); // 8192封顶(10节分裂用bbox极值, 8节候选~R线性)
    float stepArc = perim / target;
    path.reserve(target + 8);
    float need = stepArc;
    int idx = 0;
    ImVec2 cur = poly[0];
    path.push_back(cur);
    for (int guard = 0; guard < target * 2 && idx < nc; guard++) {
      ImVec2 nxt = poly[(idx + 1) % nc];
      float segLen = std::sqrt((nxt.x - cur.x) * (nxt.x - cur.x) +
                               (nxt.y - cur.y) * (nxt.y - cur.y));
      if (segLen < 1e-6f) { // 退化边: 跳到下一顶点
        idx++;
        cur = poly[idx % nc];
        continue;
      }
      if (segLen >= need) {
        float t = need / segLen;
        cur = ImVec2(cur.x + (nxt.x - cur.x) * t,
                     cur.y + (nxt.y - cur.y) * t);
        path.push_back(cur);
        need = stepArc;
      } else {
        need -= segLen;
        cur = nxt;
        idx++;
      }
    }
    if ((int)path.size() < 16)
      return false;
    // 线框bbox对角线→法线搜索半径 R (0.15×对角线, 4~300px)
    float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
    for (auto &p : path) {
      minX = std::min(minX, p.x);
      maxX = std::max(maxX, p.x);
      minY = std::min(minY, p.y);
      maxY = std::max(maxY, p.y);
    }
    diagR = std::sqrt((maxX - minX) * (maxX - minX) +
                      (maxY - minY) * (maxY - minY));
  }
  // 搜索半径: 基准=线框bbox对角线×0.15; 缩放滑块会移动mask边界
  // (腐蚀/膨胀最大≈imgDiag), 故按缩放位移量扩展 保证放大/缩小到极限仍可吸附
  // 缩放时mask边界已由5b偏移、参考poly已中心缩放;
  // scaleOffset≠0时R×1.5保证极限缩放仍可吸附
  float scaleSpan =
      std::fabs(scaleOffset) > 0.001f ? diagR * 0.075f : 0.0f;
  int R = (int)std::clamp(diagR * 0.15f + scaleSpan, 4.0f, 4096.0f);
  // 主动放大(scale>0.5)时图像边缘算合法mask边界(全图语义);
  // 原样/缩小时图框不算目标边界(防止无关联匹配吸到图框)
  bool allowImageEdge = params.scale > 0.501f;

  profStage("7-path");
  // ---- 8. 最近边界点吸附: mask边界像素全提取+空间网格, 每个线框采样点
  //      吸附到R内最近边界点 鈥?完整跟随凹形细节(沿法线首个跳变"
  //      会跨凹口直线连到对侧), 无交替跳变噪声 ------------
  int n = (int)path.size();
  std::vector<ImVec2> fitted(n);
  std::vector<bool> snapped(n, false);
  int snapCount = 0;
  {
    // 8.1 边界像素提取: mask前景四邻域含背景或触及图像边缘
    // 8.1a 洞边界排除: 非mask连通块中不含图像缘的
    // = 被mask包围的背景洞(海水气泡等), 洞的环状边界套上线框点产生
    // 套环乱线 — 洞边界像素不作为吸附候选(仅绕组边界有效)
    std::vector<uint8_t> holeB((size_t)W * H, 0);
    {
      // 外部可达flood用span填充 (边界逐像素种子, 已填区域O(1)早退),
      // holeB判定按行并行 (串行全图BFS+全图扫描 ~40ms@1.8Mpx)
      {
        std::vector<uint8_t> outsideReach((size_t)W * H, 0);
        std::vector<uint8_t> bgE((size_t)W * H);
        cfParallelFor(H, [&](int y) {
          for (int x = 0; x < W; x++) {
            size_t i = (size_t)y * W + x;
            bgE[i] = mask[i] ? 0 : 1;
          }
        });
        // 已填充区域的种子早退 (spanFill内部有栈分配, 2(W+H)个
        // 边界种子×~1.5µs ≈ 6-8ms → 仅未覆盖区域的首种子真正执行)
        for (int x = 0; x < W; x++) {
          if (bgE[(size_t)x] && !outsideReach[(size_t)x])
            cfSpanFill(bgE, W, H, x, 0, outsideReach);
          if (bgE[(size_t)(H - 1) * W + x] && !outsideReach[(size_t)(H - 1) * W + x])
            cfSpanFill(bgE, W, H, x, H - 1, outsideReach);
        }
        for (int y = 0; y < H; y++) {
          if (bgE[(size_t)y * W] && !outsideReach[(size_t)y * W])
            cfSpanFill(bgE, W, H, 0, y, outsideReach);
          if (bgE[(size_t)y * W + W - 1] && !outsideReach[(size_t)y * W + W - 1])
            cfSpanFill(bgE, W, H, W - 1, y, outsideReach);
        }
        cfParallelFor(H, [&](int y) {
          if (y == 0 || y == H - 1)
            return;
          for (int x = 1; x < W - 1; x++) {
            size_t i = (size_t)y * W + x;
            if (!mask[i])
              continue;
            bool hole = (!mask[i - 1] && !outsideReach[i - 1]) ||
                        (!mask[i + 1] && !outsideReach[i + 1]) ||
                        (!mask[i - W] && !outsideReach[i - W]) ||
                        (!mask[i + W] && !outsideReach[i + W]);
            if (hole)
              holeB[i] = 1;
          }
        });
      }
    }
    std::vector<ImVec2> bpts;
    bpts.reserve(8192);
    for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
        size_t i = (size_t)y * W + x;
        if (!mask[i])
          continue;
        if (holeB[i])
          continue; // 洞边?鈫?不作为吸附候?
        bool edge = x == 0 || x == W - 1 || y == 0 || y == H - 1 ||
                    !mask[i - 1] || !mask[i + 1] || !mask[i - W] ||
                    !mask[i + W];
        if (edge)
          bpts.push_back(ImVec2((float)x, (float)y));
      }
    profStage("8.1-bpts");
    if (bpts.empty())
      return false;
    // 8.2 空间网格 (cell=32px)
    profStage("8.2-grid");
    const int CELL = 32;
    int gw = (W + CELL - 1) / CELL, gh = (H + CELL - 1) / CELL;
    std::vector<std::vector<int>> grid((size_t)gw * gh);
    for (int k = 0; k < (int)bpts.size(); k++) {
      int gx = std::clamp((int)bpts[k].x / CELL, 0, gw - 1);
      int gy = std::clamp((int)bpts[k].y / CELL, 0, gh - 1);
      grid[(size_t)gy * gw + gx].push_back(k);
    }
    // 8.3 逐线框采样点: R邻域候选边界点按距离排序, 首个通过梯度验证者吸附。
    //     梯度验证(通用): 真实轮廓必伴颜色落差, 排除fg渐变截断假边界
    //     阈值与容差联动(低对比差5+小容差=用户要求尊重弱边界 clamp 3~6);
    //     采样距离随细化自适应(过渡带加宽σ需跨带);
    //     缩放(scale≠0.5)时边界是人工缩放的, 跳过验证(否则系统性误判)
    // 吸附始终使用原样mask(scale=0.5语义): 缩放由8e 轮廓平行偏移实现,
    // 吸附阶段不再区分缩放(若 scaleSkipGrad 跳过验证会吸入缩放mask的
    // 人工边界) → 得到高质量轮廓后再整体偏移
    // 梯度图兜底预计算 (3b未走bgUsable路径时为空)
    if (sobelGx.empty()) {
      sobelGx.resize((size_t)W * H);
      sobelGy.resize((size_t)W * H);
      cfParallelFor(H, [&](int y) {
        for (int x = 0; x < W; x++) {
          auto gg2 = [&](int xx, int yy) {
            return grayMap[(size_t)std::clamp(yy, 0, H - 1) * W +
                           std::clamp(xx, 0, W - 1)];
          };
          float gxx = (gg2(x + 1, y - 1) + 2 * gg2(x + 1, y) +
                       gg2(x + 1, y + 1)) -
                      (gg2(x - 1, y - 1) + 2 * gg2(x - 1, y) +
                       gg2(x - 1, y + 1));
          float gyy = (gg2(x - 1, y + 1) + 2 * gg2(x, y + 1) +
                       gg2(x + 1, y + 1)) -
                      (gg2(x - 1, y - 1) + 2 * gg2(x, y - 1) +
                       gg2(x + 1, y - 1));
          sobelGx[(size_t)y * W + x] = gxx;
          sobelGy[(size_t)y * W + x] = gyy;
        }
      });
    }
    bool scaleSkipGrad =
        std::fabs(scaleOffset) > 0.001f; // scaleOffset≠0=人工缩放边界, 跳过梯度验证(5b前置mask偏移)
    float vd = 3.0f + feather;
    float gThr = std::clamp(params.tolerance / 4.0f, 3.0f, 6.0f);
    std::vector<std::pair<float, int>> cand;
    cand.reserve(512);
    // 吸附连续性传播: 真实轮廓上相邻采样点的吸附
    // 目标沿轮廓连续移动(≈采样速度); 跳到远处无关边缘(无关强边缘)
    // 的候选与上一吸附目标相距超采样间隔 → 拒绝。gap越大允许跳跃越远。
    int lastIdx = -1;          // 前一个成功吸附的采样点序号
    ImVec2 lastQ(0, 0);        // 其吸附目?
    for (int i = 0; i < n; i++) {
      ImVec2 &p = path[i];
      fitted[i] = p; // 默认保持原位置
      // 法线 = 路径切线旋转90° (候选全拒时的Sobel梯度回退方向)
      ImVec2 &pa = path[(i + n - 1) % n];
      ImVec2 &pb = path[(i + 1) % n];
      float tx = pb.x - pa.x, ty = pb.y - pa.y;
      float tlen = std::sqrt(tx * tx + ty * ty);
      float nx = 0, ny = 0;
      if (tlen >= 1e-6f) {
        nx = -ty / tlen;
        ny = tx / tlen;
      }
      int gx0 = std::clamp(((int)p.x - R) / CELL, 0, gw - 1);
      int gx1 = std::clamp(((int)p.x + R) / CELL, 0, gw - 1);
      int gy0 = std::clamp(((int)p.y - R) / CELL, 0, gh - 1);
      int gy1 = std::clamp(((int)p.y + R) / CELL, 0, gh - 1);
      cand.clear();
      for (int gy = gy0; gy <= gy1; gy++)
        for (int gx = gx0; gx <= gx1; gx++)
          for (int k : grid[(size_t)gy * gw + gx]) {
            float dx = bpts[k].x - p.x, dy = bpts[k].y - p.y;
            float d2 = dx * dx + dy * dy;
            if (d2 <= (float)R * R)
              cand.push_back({d2, k});
          }
      // A. Sobel法线边缘搜索 (前置计算: 强真实边缘可抢占mask候?
      //    三重条件: 幅值+法线对齐+跨边界对比(边缘强度),
      //    score = 幅值×对齐度×指数距离衰减
      float sobScore = 0, sobOff = 0;
      if (tlen >= 1e-6f) {
        const float minGrad = 10.0f; // Sobel幅值阈值(默认边缘强度)
        // 跨边缘对比阈值: 仅极低容差(tol<8, 用户明确要求尊重低对比边界
        // tol-small 低对比场景时放宽到3, 其余保持10 — 真实照片
        // 中等容差(16)下放低会吸附大量弱噪声边缘形成乱线
        const float diffThr = params.tolerance < 8.0f ? 3.0f : 10.0f;
        const float edgeSpan = 4.0f; // 跨边缘采样距离(法线内外)
        for (int off = 1; off <= R && sobScore == 0; off++) {
          for (int s = 0; s < 2 && sobScore == 0; s++) {
            float o = s ? -(float)off : (float)off;
            float fx = p.x + nx * o, fy = p.y + ny * o;
            int sx = (int)(fx + 0.5f), sy = (int)(fy + 0.5f);
            if (sx < 2 || sx >= W - 2 || sy < 2 || sy >= H - 2)
              continue;
            // 查共享梯度表 (每步9tap重算 n×2R次串行Sobel≈20ms)
            size_t sobI = (size_t)sy * W + sx;
            float gxv = sobelGx[sobI], gyv = sobelGy[sobI];
            float mag = std::sqrt(gxv * gxv + gyv * gyv);
            if (mag < minGrad)
              continue;
            // 边缘法线(梯度方向)与吸附法线对齐(排除沿轮廓的纹理)
            float gmagInv = 1.0f / std::max(mag, 1e-6f);
            float align = std::fabs(gxv * nx + gyv * ny) * gmagInv;
            if (align < 0.707f)
              continue;
            // 跨边缘对比(法线内外edgeSpan采样, 排除细纹理线)
            int ix = (int)(fx - nx * edgeSpan + 0.5f);
            int iy = (int)(fy - ny * edgeSpan + 0.5f);
            int ox = (int)(fx + nx * edgeSpan + 0.5f);
            int oy = (int)(fy + ny * edgeSpan + 0.5f);
            if (ix < 0 || ix >= W || iy < 0 || iy >= H)
              continue;
            if (ox < 0 || ox >= W || oy < 0 || oy >= H)
              continue;
            float diff = std::fabs(gray(ox, oy) - gray(ix, iy));
            if (diff < diffThr)
              continue;
            float score = (mag / 255.0f) * align *
                          std::exp(-std::fabs(o) / 40.0f);
            if (score > sobScore) {
              sobScore = score;
              sobOff = o;
            }
          }
        }
      }
      // B. mask边界候选吸附: R邻域候选按距离排序, 首个通过梯度验证者
      bool maskSnap = false;
      if (!cand.empty()) {
        // 懒排序快路径 — 每点全排序(O(cand·log)×n ≈ 180K+次比较);
        // 最近候选(min-d2, 并列取最小k = 排序首元素)直接验证, 通过则语义与
        // "排序后首个通过者"完全一致; 失败才回退全排序逐个验证
        auto verifyCand = [&](int k) -> bool {
          ImVec2 q = bpts[k];
          bool ok = scaleSkipGrad;
          if (!ok) {
            float dirx = q.x - p.x, diry = q.y - p.y;
            float dl = std::sqrt(dirx * dirx + diry * diry);
            if (dl < 1e-3f) {
              ok = true;
            } else {
              dirx /= dl;
              diry /= dl;
              float gBack =
                  gray(std::clamp((int)(q.x - dirx * vd + 0.5f), 0, W - 1),
                       std::clamp((int)(q.y - diry * vd + 0.5f), 0, H - 1));
              float gFwd =
                  gray(std::clamp((int)(q.x + dirx * vd + 0.5f), 0, W - 1),
                       std::clamp((int)(q.y + diry * vd + 0.5f), 0, H - 1));
              ok = std::fabs(gFwd - gBack) >= gThr;
            }
          }
          if (ok && lastIdx >= 0) {
            float jx = q.x - lastQ.x, jy = q.y - lastQ.y;
            if (std::sqrt(jx * jx + jy * jy) > 12.0f * (float)(i - lastIdx))
              ok = false;
          }
          return ok;
        };
        auto commitCand = [&](int k) {
          fitted[i] = bpts[k];
          maskSnap = true;
          lastIdx = i;
          lastQ = bpts[k];
        };
        size_t bk = 0;
        for (size_t ci2 = 1; ci2 < cand.size(); ci2++)
          if (cand[ci2].first < cand[bk].first)
            bk = ci2;
        for (size_t ci2 = 0; ci2 < cand.size(); ci2++)
          if (cand[ci2].first == cand[bk].first &&
              cand[ci2].second < cand[bk].second)
            bk = ci2;
        if (verifyCand(cand[bk].second)) {
          commitCand(cand[bk].second);
        } else {
        std::sort(cand.begin(), cand.end());
        for (auto &c : cand) {
          if (c.second == cand[bk].second)
            continue;
          {
          ImVec2 q = bpts[c.second];
          bool ok = scaleSkipGrad;
          if (!ok) {
            float dirx = q.x - p.x, diry = q.y - p.y;
            float dl = std::sqrt(dirx * dirx + diry * diry);
            if (dl < 1e-3f) {
              ok = true;
            } else {
              dirx /= dl;
              diry /= dl;
              float gBack =
                  gray(std::clamp((int)(q.x - dirx * vd + 0.5f), 0, W - 1),
                       std::clamp((int)(q.y - diry * vd + 0.5f), 0, H - 1));
              float gFwd =
                  gray(std::clamp((int)(q.x + dirx * vd + 0.5f), 0, W - 1),
                       std::clamp((int)(q.y + diry * vd + 0.5f), 0, H - 1));
              ok = std::fabs(gFwd - gBack) >= gThr;
            }
          }
          if (ok && lastIdx >= 0) {
            float jx = q.x - lastQ.x, jy = q.y - lastQ.y;
            if (std::sqrt(jx * jx + jy * jy) >
                12.0f * (float)(i - lastIdx))
              ok = false; // 与上一吸附目标跳变过大 → 拒
                          // 12px/采样点 凹口/尖角转折处相邻点目标
                          // 移动6-8px 合法通过(凹口转折拒绝原因=6过严);
                          // 远跳乱线(>40px/点)仍拒绝
          }
          if (ok) {
            fitted[i] = q;
            maskSnap = true;
            lastIdx = i;
            lastQ = q;
            break;
          }
            }
          }
        }
      }
      // C. 决策: Sobel强真实边缘抢占mask候选(mask
      //    色分割在同色系图(目标vs背景)边界失真, 弱色变边界抢占吸附形成
      //    锯齿/尖刺; 真实轮廓必伴强图像边缘, score>=0.30 且不远于
      //    mask候选时优先 →强边缘凸出区恢复精确贴合)。
      //    scale≠0.5 时mask边界是人工缩放边界, 无图像边缘支撑, 抢占
      //    会把缩放匹配拉回原图边缘破坏缩放语义 → 仅 scale=0.5 启用
      bool snappedNow = maskSnap;
      // bgStrong只需"抢占"(mask候选可保时不被Sobel覆盖), mask候选缺位
      // 时的Sobel回退始弯允许(低对比合成圆兜底)
      if (!scaleSkipGrad && sobScore > 0 && (!bgStrong || !maskSnap)) {
        ImVec2 sq(p.x + nx * sobOff, p.y + ny * sobOff);
        bool jumpOk = true;
        if (lastIdx >= 0) {
          float jx = sq.x - lastQ.x, jy = sq.y - lastQ.y;
          if (std::sqrt(jx * jx + jy * jy) > 6.0f * (float)(i - lastIdx))
            jumpOk = false; // 与上一吸附目标跳变过大 → 拒
        }
        // 抢占点必须邻近mask边界: 真实轮廓=mask边界, mask内部纹理边缘
        // (两侧皆前景, 如目标内部斑点)的强梯度不允许抢占
        if (jumpOk) {
          int sxi = std::clamp((int)(sq.x + 0.5f), 1, W - 2);
          int syi = std::clamp((int)(sq.y + 0.5f), 1, H - 2);
          for (int dyy = -1; dyy <= 1 && jumpOk; dyy++)
            for (int dxx = -1; dxx <= 1 && jumpOk; dxx++)
              if (!mask[(size_t)(syi + dyy) * W + sxi + dxx])
                jumpOk = false; // 3x3存在背景=邻近边界才允?
        }
        if (jumpOk) {
          if (maskSnap) {
            float dcx = fitted[i].x - p.x, dcy = fitted[i].y - p.y;
            float dc = std::sqrt(dcx * dcx + dcy * dcy);
            float ds = std::fabs(sobOff);
            if (sobScore >= 0.25f && ds <= dc * 2.5f + 12.0f) {
              fitted[i] = sq;
              // 抢占点不更新连续性参?lastQ): 抢占=低置信修?
              // 其位置进入参考链会污染后续跳变检查(内部纹理边缘抢占乱线)
            }
          } else {
            fitted[i] = sq;
            snappedNow = true;
            lastIdx = i;
            lastQ = sq;
          }
        }
      }
      if (snappedNow) {
        snapped[i] = true;
        snapCount++;
      }
    }
  }



  // 成功判定: 鈮?0%采样点吸附到边界 鈥?保证与原始线框强关联
  profStage("8.3-snap");
  if (snapCount < n * 40 / 100) {
    if (std::getenv("FCC_FIT_REJECT")) // 诊断默认关, FCC_FIT_REJECT=1开启
      fprintf(stderr,
              "[fit-reject] A40%% snap=%d/%d tol=%.1f scale=%.2f feather=%.1f\n",
              snapCount, n, params.tolerance, params.scale, params.feather);
    return false; // 线框附近无匹配边界(容差过大扩散全图/区域远离线框等)
  }
  if (snapRatio)
    *snapRatio = (float)snapCount / (float)n;

  // ---- 8b. 位移连续性: 剔除离群吸附点(位移>3×中位数的点回退为未吸附,
  //     由后续插值补齐 → 防个别点跳到远处无关边界形成毛刺 ----------------
  {
    // 反向连续性复查: 正向传播从 path[0] 起步,
    // 起点无参考可自由吸附 → 若起点落在纹理(无关边界密集/密集纹理区)
    // 起步段乱线且污染后续候选从末端反向再传播一遍, 与反向参考跳变
    // 超限的吸附取消 → 插值补齐, 起步乱线收敛为平滑过渡
    // [反向复查定位有误撤风险 → 禁用]
    if (false) {
      int rIdx = -1;
      ImVec2 rQ(0, 0);
      for (int k = n; k >= 1; k--) {
        int i = k % n;
        if (!snapped[i])
          continue;
        if (rIdx >= 0) {
          int gap = rIdx - i;
          if (gap < 0)
            gap += n;
          float jx = fitted[i].x - rQ.x, jy = fitted[i].y - rQ.y;
          if (std::sqrt(jx * jx + jy * jy) > 6.0f * (float)gap) {
            snapped[i] = false;
            fitted[i] = path[i];
            snapCount--;
            continue; // 取消后不更新反向参?
          }
        }
        rIdx = i;
        rQ = fitted[i];
      }
    }
    std::vector<float> disps;
    disps.reserve(snapCount);
    for (int i = 0; i < n; i++) {
      if (!snapped[i])
        continue;
      float dx = fitted[i].x - path[i].x;
      float dy = fitted[i].y - path[i].y;
      disps.push_back(std::sqrt(dx * dx + dy * dy));
    }
    if (!disps.empty()) {
      std::sort(disps.begin(), disps.end());
      float median = disps[disps.size() / 2];
      float limit = std::max(3.0f * median, median + 24.0f);
      for (int i = 0; i < n; i++) {
        if (!snapped[i])
          continue;
        float dx = fitted[i].x - path[i].x;
        float dy = fitted[i].y - path[i].y;
        if (std::sqrt(dx * dx + dy * dy) > limit) {
          snapped[i] = false;
          fitted[i] = path[i];
          snapCount--;
        }
      }
    }
    // 方向反转检? 相邻吸附点位移方向夹?90掳(点积<0)且吸附目标相?
    // 迹>12px=交错跳跃两段边界) = 错棱特征, 回退位移较小者由插值补齐。
    // 真实轮廓(凹口/锯齿)相邻点位移方向可能反向但目标贴邻(<12px)不受
    // 影响 (锯齿乱线防回退)
    for (int round = 0; round < 2; round++) {
      bool changed = false;
      for (int i = 0; i < n; i++) {
        if (!snapped[i])
          continue;
        int j = (i + 1) % n;
        while (j != i && !snapped[j])
          j = (j + 1) % n;
        if (j == i)
          break;
        float ax = fitted[i].x - path[i].x, ay = fitted[i].y - path[i].y;
        float bx = fitted[j].x - path[j].x, by = fitted[j].y - path[j].y;
        if (ax * bx + ay * by < 0) {
          float qxdx = fitted[i].x - fitted[j].x;
          float qydy = fitted[i].y - fitted[j].y;
          if (qxdx * qxdx + qydy * qydy > 576.0f) { // 目标相距>24px
            float la = ax * ax + ay * ay, lb = bx * bx + by * by;
            int victim = la <= lb ? i : j;
            snapped[victim] = false;
            fitted[victim] = path[victim];
            snapCount--;
            changed = true;
          }
        }
      }
      if (!changed)
        break;
    }
    // 剔除后重新判?
    if (snapCount < n * 40 / 100) {
      if (std::getenv("FCC_FIT_REJECT")) // 诊断默认关
        fprintf(stderr, "[fit-reject] B8b snap=%d/%d tol=%.1f scale=%.2f\n",
                snapCount, n, params.tolerance, params.scale);
      return false;
    }
  }

  profStage("8-snap8b");
  profStage("8b-off");
  // ---- 8c. 未吸附段: 沿mask边界BFS行走补齐 (凸起/凹陷插值根除) ----
  // 直线插值把两锚点间的凸起(腿腋)/凹陷(腋叉/尾叉)直接抛弃 → 目标凸出区
  // red=0、阴部被斜切实证。改为: 边界图BFS最短路径 A→B, 路径天然包含全部
  // 凹凸细节(锯齿/凹口); 路径长>1.6×直线距离+24(绕远/异侧)退回直线。
  {
    // 8c.0 mask边界像素?
    std::vector<uint8_t> bmap((size_t)W * H, 0);
    cfParallelFor(H, [&](int y) { // 边界图并行提取 (仅读mask, 按行写)
      for (int x = 0; x < W; x++) {
        size_t i = (size_t)y * W + x;
        if (!mask[i])
          continue;
        if (x == 0 || x == W - 1 || y == 0 || y == H - 1 ||
            !mask[i - 1] || !mask[i + 1] || !mask[i - W] || !mask[i + W])
          bmap[i] = 1;
      }
    });
    auto nearestB = [&](float fx, float fy) -> int {
      int cx = std::clamp((int)(fx + 0.5f), 0, W - 1);
      int cy = std::clamp((int)(fy + 0.5f), 0, H - 1);
      if (bmap[(size_t)cy * W + cx])
        return cy * W + cx;
      for (int r = 1; r <= 6; r++)
        for (int dy = -r; dy <= r; dy++)
          for (int dx = -r; dx <= r; dx++) {
            if (std::max(std::abs(dx), std::abs(dy)) != r)
              continue;
            int xx = cx + dx, yy = cy + dy;
            if (xx < 0 || xx >= W || yy < 0 || yy >= H)
              continue;
            if (bmap[(size_t)yy * W + xx])
              return yy * W + xx;
          }
      return -1;
    };
    int first = -1;
    for (int i = 0; i < n; i++)
      if (snapped[i]) {
        first = i;
        break;
      }
    if (first < 0)
      return false;
    // par/q hoist复用 (每gap段构造W×H的par+q, 大图反复分配初始化;
    // BFS每个访问节点恰入q一次, 段末按q回滚par=-1即可复用)
    std::vector<int> par((size_t)W * H, -1);
    std::vector<int> q;
    q.reserve(1 << 16);
    int prev = first;
    for (int kk = 1; kk <= n; kk++) {
      int i = (first + kk) % n;
      if (!snapped[i])
        continue;
      int gap = (i - prev + n) % n;
      bool done = false;
      if (gap > 2) {
        int a0 = nearestB(fitted[prev].x, fitted[prev].y);
        int b0 = nearestB(fitted[i].x, fitted[i].y);
        if (a0 >= 0 && b0 >= 0 && a0 != b0) {
          float ddx0 = fitted[i].x - fitted[prev].x;
          float ddy0 = fitted[i].y - fitted[prev].y;
          float chord = std::sqrt(ddx0 * ddx0 + ddy0 * ddy0);
          q.clear(); // 复用hoist的par/q
          q.push_back(a0);
          par[a0] = a0;
          size_t head = 0;
          bool found = false;
          while (head < q.size() && !found) {
            int c = q[head++];
            int cx = c % W, cy = c / W;
            for (int dy = -1; dy <= 1 && !found; dy++)
              for (int dx = -1; dx <= 1 && !found; dx++) {
                if (!dx && !dy)
                  continue;
                int nx2 = cx + dx, ny2 = cy + dy;
                if (nx2 < 0 || nx2 >= W || ny2 < 0 || ny2 >= H)
                  continue;
                int nidx = ny2 * W + nx2;
                if (par[nidx] != -1 || !bmap[nidx])
                  continue;
                par[nidx] = c;
                q.push_back(nidx);
                if (nidx == b0)
                  found = true;
              }
          }
          if (found) {
            std::vector<int> path;
            for (int c2 = b0;; c2 = par[c2]) {
              path.push_back(c2);
              if (c2 == a0)
                break;
            }
            std::reverse(path.begin(), path.end());
            double plen = 0;
            for (size_t s = 1; s < path.size(); s++) {
              double ddx = (double)(path[s] % W - path[s - 1] % W);
              double ddy = (double)(path[s] / W - path[s - 1] / W);
              plen += std::sqrt(ddx * ddx + ddy * ddy);
            }
            if (plen <= (double)chord * 1.6 + 24.0 && plen > 0) {
              // 沿路径弧长均匀采样 gap-1 个中间点
              for (int g = 1; g < gap; g++) {
                double target = plen * ((double)g / gap);
                double acc = 0;
                int xx = path[0] % W, yy = path[0] / W;
                for (size_t s = 1; s < path.size(); s++) {
                  int px0 = path[s - 1] % W, py0 = path[s - 1] / W;
                  int px1 = path[s] % W, py1 = path[s] / W;
                  double ddx = (double)(px1 - px0);
                  double ddy = (double)(py1 - py0);
                  double seg = std::sqrt(ddx * ddx + ddy * ddy);
                  if (acc + seg >= target) {
                    float f = seg > 0 ? (float)((target - acc) / seg) : 0;
                    xx = px0 + (int)((px1 - px0) * f + 0.5f);
                    yy = py0 + (int)((py1 - py0) * f + 0.5f);
                    break;
                  }
                  acc += seg;
                }
                int j = (prev + g) % n;
                fitted[j] = ImVec2((float)xx, (float)yy);
              }
              done = true;
            }
          }
          for (int c3 : q) // 回滚par供下段复用
            par[c3] = -1;
        }
      }
      if (!done && gap > 1) {
        for (int g = 1; g < gap; g++) {
          int j = (prev + g) % n;
          float t = (float)g / gap;
          fitted[j] = ImVec2(
              fitted[prev].x + (fitted[i].x - fitted[prev].x) * t,
              fitted[prev].y + (fitted[i].y - fitted[prev].y) * t);
        }
      }
      prev = i;
    }
  }

  profStage("8c-fill");
  // ---- 8d. 未覆盖mask边界段回收(凸出物漏/凹陷斜切结构性根除) ------
  // 最近吸附语义对"线框远端凸出物"失效: 线框远离凸出物远, 底部线框
  // 点全部贴腹缘(最近边界), 凸出物轮廓段未被轮廓覆盖 → 直线切过凸出物。
  // 检测 距已生成轮廓>15px的连续mask边界段像素长≥25, 两端距轮廓≥18px)
  // = 凸出/凹陷轮廓, 按轮廓序插入fitted → 凸起/凹陷全部回收。
  {
    std::vector<uint8_t> bmap((size_t)W * H, 0);
    cfParallelFor(H, [&](int y) { // 边界图并行提取 (仅读mask, 按行写)
      for (int x = 0; x < W; x++) {
        size_t i = (size_t)y * W + x;
        if (!mask[i])
          continue;
        if (x == 0 || x == W - 1 || y == 0 || y == H - 1 ||
            !mask[i - 1] || !mask[i + 1] || !mask[i - W] || !mask[i + W])
          bmap[i] = 1;
      }
    });
    const float covR = 8.0f; // 覆盖半径: 仅排除紧贴轮廓的边界(8px内),
                             // 更远的边界段(如嘴部凸出物 15-40px)保留回收
                             // (15px会把腿腋段误标covered→segs=0)
    std::vector<uint8_t> covered((size_t)W * H, 0);
    for (int k = 0; k < n; k += 2) {
      int cx = std::clamp((int)(fitted[k].x + 0.5f), 0, W - 1);
      int cy = std::clamp((int)(fitted[k].y + 0.5f), 0, H - 1);
      for (int dy = -(int)covR; dy <= (int)covR; dy++) {
        int yy = cy + dy;
        if (yy < 0 || yy >= H)
          continue;
        int span = (int)std::sqrt(covR * covR - (float)dy * dy);
        for (int dx = -span; dx <= span; dx++) {
          int xx = cx + dx;
          if (xx < 0 || xx >= W)
            continue;
          covered[(size_t)yy * W + xx] = 1;
        }
      }
    }
    std::vector<uint8_t> segMark((size_t)W * H, 0);
    std::vector<std::vector<int>> segs;
    for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
        size_t s0 = (size_t)y * W + x;
        if (!bmap[s0] || covered[s0] || segMark[s0])
          continue;
        std::vector<int> seg;
        std::vector<int> q;
        q.push_back((int)s0);
        segMark[s0] = 1;
        size_t head = 0;
        while (head < q.size()) {
          int c = q[head++];
          seg.push_back(c);
          int cx = c % W, cy = c / W;
          const int nb[4][2] = {{cx + 1, cy}, {cx - 1, cy},
                                {cx, cy + 1}, {cx, cy - 1}};
          for (auto &nn : nb) {
            int nx = nn[0], ny = nn[1];
            if (nx < 0 || nx >= W || ny < 0 || ny >= H)
              continue;
            size_t ni = (size_t)ny * W + nx;
            if (segMark[ni] || !bmap[ni] || covered[ni])
              continue;
            segMark[ni] = 1;
            q.push_back((int)ni);
          }
        }
        if ((int)seg.size() > 25)
          segs.push_back(std::move(seg));
      }
    auto nearestK = [&](float fx, float fy) -> int {
      int best = -1;
      float bd2 = 1e9f;
      for (int k = 0; k < (int)fitted.size(); k++) {
        float dx = fitted[k].x - fx, dy = fitted[k].y - fy;
        float d2 = dx * dx + dy * dy;
        if (d2 < bd2) {
          bd2 = d2;
          best = k;
        }
      }
      return best;
    };
    struct Ins {
      int at;
      std::vector<ImVec2> pts;
    };
    std::vector<Ins> insList;
    for (auto &seg : segs) {
      if (seg.size() < 2)
        continue;
      int e0 = seg.front(), e1 = seg.back();
      float md2 = -1;
      for (size_t s = 0; s < seg.size(); s += 3) {
        float sx = (float)(seg[s] % W), sy = (float)(seg[s] / W);
        float ax = (float)(e0 % W), ay = (float)(e0 / W);
        float d2 = (sx - ax) * (sx - ax) + (sy - ay) * (sy - ay);
        if (d2 > md2) {
          md2 = d2;
          e1 = seg[s];
        }
      }
      md2 = -1;
      for (size_t s = 0; s < seg.size(); s += 3) {
        float sx = (float)(seg[s] % W), sy = (float)(seg[s] / W);
        float ex = (float)(e1 % W), ey = (float)(e1 / W);
        float d2 = (sx - ex) * (sx - ex) + (sy - ey) * (sy - ey);
        if (d2 > md2) {
          md2 = d2;
          e0 = seg[s];
        }
      }
      float ax = (float)(e0 % W), ay = (float)(e0 / W);
      float bx = (float)(e1 % W), by = (float)(e1 / W);
      int ka = nearestK(ax, ay);
      int kb = nearestK(bx, by);
      if (ka < 0 || kb < 0 || ka == kb || std::abs(ka - kb) < 4)
        continue;
      float da = std::sqrt((fitted[ka].x - ax) * (fitted[ka].x - ax) +
                           (fitted[ka].y - ay) * (fitted[ka].y - ay));
      float db = std::sqrt((fitted[kb].x - bx) * (fitted[kb].x - bx) +
                           (fitted[kb].y - by) * (fitted[kb].y - by));
      if (da > 18.0f || db > 18.0f)
        continue; // 段两端须邻近轮廓(挂点存在)才回收
      // 凸出深度过滤: 段内点到两端挂点连线的最大垂距≥18px = 真凸出物
      // (楔形凹部); 贴轮廓的平坦破碎段(深度浅, 如边缘化边缘碎片 排除 →
      // 否则插入后与主轮廓形成独立小环
      {
        float vx = bx - ax, vy = by - ay;
        float vlen = std::sqrt(vx * vx + vy * vy);
        if (vlen < 1e-3f)
          continue;
        float maxDepth = 0;
        for (int c : seg) {
          float px2 = (float)(c % W), py2 = (float)(c / W);
          float cross = (px2 - ax) * vy - (py2 - ay) * vx;
          maxDepth = std::max(maxDepth, std::fabs(cross) / vlen);
        }
        if (maxDepth < 18.0f)
          continue; // 平坦贴轮廓碎片 → 不回收
      }
      std::vector<ImVec2> pts;
      pts.reserve(seg.size());
      bool frontIsA =
          std::fabs((float)(seg.front() % W) - ax) < 1.5f &&
          std::fabs((float)(seg.front() / W) - ay) < 1.5f;
      if (frontIsA)
        for (int c : seg)
          pts.push_back(ImVec2((float)(c % W), (float)(c / W)));
      else
        for (int s = (int)seg.size() - 1; s >= 0; s--)
          pts.push_back(ImVec2((float)(seg[s] % W), (float)(seg[s] / W)));
      insList.push_back({std::max(ka, kb), std::move(pts)});
    }
    std::sort(insList.begin(), insList.end(),
              [](const Ins &a, const Ins &b) { return a.at > b.at; });
    for (auto &ins : insList) {
      fitted.insert(fitted.begin() + ins.at, ins.pts.begin(), ins.pts.end());
      n = (int)fitted.size();
    }
  }

  profStage("8d-recover");
  // ---- 8e. 缩放由5b实现 (mask腐蚀/膨胀 + 参考poly中心缩放),
  // 轮廓吸附始终以分割mask为目标

  // ---- 8f. 轮廓自交环清理 — 未实现 (直接删除自交环副本会破坏轮廓,
  // 需"路径分解+非环主弧保留"方式处理) ------------------------------

  // ---- 9. 平滑 (3点滑动窗口, 两轮) → 消除锯齿, 保留细节凹凸 ------------
  for (int round = 0; round < 2; round++) {
    std::vector<ImVec2> sm(n);
    for (int i = 0; i < n; i++) {
      ImVec2 &pa = fitted[(i + n - 1) % n];
      ImVec2 &pb = fitted[i];
      ImVec2 &pc = fitted[(i + 1) % n];
      sm[i] = ImVec2((pa.x + 2 * pb.x + pc.x) * 0.25f,
                     (pa.y + 2 * pb.y + pc.y) * 0.25f);
    }
    fitted = std::move(sm);
  }

  profStage("9-smooth");
  // ---- 10. RDP简化(粒度=epsilon; 闭合路径拆两段开放路径) --------------
  int i0 = 0, i1 = 0;
  {
    // 最远点对用bbox四极值点最远对O(n) — n可达8192,
    // O(n²)最坏~33M次距离计算(~50ms); RDP拆段仅需一对相距最远的分割点,
    // bbox极值点对等价 (拆分起点只影响开放段边界, 不影响简化质量)
    float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
    int aMinX = 0, aMaxX = 0, aMinY = 0, aMaxY = 0;
    for (int i = 0; i < n; i++) {
      const ImVec2 &p = fitted[i];
      if (p.x < minX) { minX = p.x; aMinX = i; }
      if (p.x > maxX) { maxX = p.x; aMaxX = i; }
      if (p.y < minY) { minY = p.y; aMinY = i; }
      if (p.y > maxY) { maxY = p.y; aMaxY = i; }
    }
    const int cand[4] = {aMinX, aMaxX, aMinY, aMaxY};
    float bestD2 = -1.0f;
    for (int pp = 0; pp < 4; pp++)
      for (int qq = pp + 1; qq < 4; qq++) {
        float dx = fitted[cand[pp]].x - fitted[cand[qq]].x;
        float dy = fitted[cand[pp]].y - fitted[cand[qq]].y;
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
    segA.push_back(fitted[i]);
    if (i == i1)
      break;
  }
  for (int i = i1;; i = (i + 1) % n) {
    segB.push_back(fitted[i]);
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
  // CR compensation — Catmull-Rom interpolation
  // deviation between adjacent anchors is ~1/4 of their chord sagitta, so a
  // 2x RDP chord budget keeps the RENDERED deviation at the same precision
  // while roughly halving the anchor count on smooth contours.
  constexpr float kRdpCrCompensation = 2.0f;
  float eps = std::clamp(params.precision, 0.1f, 3.0f) * kRdpCrCompensation;
  std::vector<ImVec2> anchors = collectAnchors(eps);
  // 锚点预算升压 — 高噪声/复杂轮廓小eps下锚点数失控(控制点冗余),
  // eps×1.35迭代重简化直至≤256 (精度逐级让位于控制点预算; RDP eps单调
  // 递增保证收敛)
  while ((int)anchors.size() > kWireframeMaxAnchors) {
    eps *= 1.35f;
    anchors = collectAnchors(eps);
  }

  // ---- 11a. 相邻重复点去除(禁止无意义重复控制点) ---------------------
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
  // ---- 11b. CR corner structuring: straight edges keep ZERO middle
  // anchors, sharp corners (>=60deg, both edges >=6px) get the exact
  // 4-anchor structure.
  {
    // 角结构预算化 — maxExpand=(256-当前锚点数)/3 (预算不足时=0,
    // 即纯冗余消除不新增), 只对最尖锐角做结构化, 防止控制点超预算
    int budget = (int)kWireframeMaxAnchors - (int)anchors.size();
    int maxExpand = budget > 0 ? budget / 3 : 0;
    anchors = crCornerStructureAnchors(anchors, 60.0f, 6.0f, maxExpand);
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

  // ---- 12. 像素坐标 鈫?归一?+ 边界clamp ------------------------------
  // 窗口局部坐标→源图归一化 (需加回窗口原点wx0/wy0, 除以源图尺寸Wsrc/Hsrc;
  // 非全图窗口时用窗口尺寸归一化会致输出整体偏移/缩放错误)
  for (auto &a : anchors) {
    a.x = std::clamp((a.x + (float)wx0) / (float)Wsrc, 0.0f, 1.0f);
    a.y = std::clamp((a.y + (float)wy0) / (float)Hsrc, 0.0f, 1.0f);
  }

  // ---- 13. 输出: 替换锚点 (保留 inverted/physics/objectKind; 矩形→曲? ---
  outCurve = inCurve; // 继承所有属?
  outCurve.anchors = std::move(anchors);
  profStage("10-13out");
  outCurve.isRect = false;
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

static void sampleClosedCurveInto(const std::vector<ImVec2> &anchors,
                                  int segmentsPerArc, std::vector<ImVec2> &out,
                                  bool isRect = false) {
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

void drawOverlay(ImDrawList *dl, float centerX, float centerY, float dispW,
                 float dispH, float rotationDeg, float mouseX, float mouseY,
                 float grabRadius, bool flipH) {
  if (!g_overlay.visible)
    return;
  const auto &curves = g_overlay.currentCurves();
  if (curves.empty() && !g_overlay.isDrawing)
    return;

  ImU32 handleColor = IM_COL32(255, 255, 255, 220);
  ImU32 hoverColor = IM_COL32(255, 193, 7, 255);
  ImU32 invertedColor = IM_COL32(255, 152, 0, 255); // 橙色 → 反相线框

  // Reused buffer avoids per-curve heap alloc on every ImGui rebuild.
  static std::vector<ImVec2> s_samples;
  static std::vector<ImVec2> s_anchorsScr;

  for (size_t ci = 0; ci < curves.size(); ci++) {
    const auto &curve = curves[ci];
    if (curve.anchors.size() < 3)
      continue;

    ImU32 curveColor = curve.inverted ? invertedColor : objectKindColor(curve.objectKind);
    ImU32 handleBorderColor = curveColor;

    // 采样量自适应(防顶点爆炸): 锚点很多时(实例: 识别草地765锚点)
    //   24段/弧 → 18360采样点 ≈ 74K ImGui顶点, 超过ImGui单draw命令
    //   65535顶点边界触发命令分裂, 分裂后的图元(本曲线控制点/后续曲线/
    //   右键画线预览)全部丢失光栅化。
    //   总采样点按≤2048上限反推每弧段数(下限2): 锚点间隙像素已像素级
    //   稀疏, 2段/弧Catmull-Rom形状保真足够; 锚点少(≤5)的曲线用24段。
    const int spa = std::min(24, std::max(
        2, 2048 / (int)std::max<size_t>(curve.anchors.size(), 1)));
    sampleClosedCurveInto(curve.anchors, spa, s_samples, curve.isRect);
    for (auto &p : s_samples)
      p = normalizedToScreen(p, centerX, centerY, dispW, dispH, rotationDeg,
                             flipH);

    if (s_samples.size() >= 2)
      dl->AddPolyline(s_samples.data(), (int)s_samples.size(), curveColor, 2.0f,
                      ImDrawFlags_Closed);

    // Draw ALL control points; no arc-length LOD thinning. Dense anchors
    // must all be visible; hover/drag highlight (enlarged, amber) is kept.
    // Style: white filled core + curve-color outline, r=4.5px.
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
                       (int)ai == g_overlay.hoverAnchorIdx);
      const ImVec2 &p = s_anchorsScr[ai];
      float r = isActive ? grabRadius : 4.5f;
      ImU32 fillColor = isActive ? hoverColor : handleColor;
      dl->AddCircleFilled(p, r, fillColor);
      dl->AddCircle(p, r, handleBorderColor, 0, 2.0f);
    }
  }

  if (g_overlay.isDrawing && g_overlay.drawPoints.size() > 1) {
    // 检测是否处于反相绘制状态 由input_handler设置的drawInvertMode标志
    bool drawInverted = g_overlay.drawInvertMode;
    ImU32 drawColor = drawInverted ? IM_COL32(255, 152, 0, 180) : objectKindColor(kDefaultObjectKind, 180);
    ImU32 drawFillColor = drawInverted ? IM_COL32(255, 152, 0, 30) : objectKindColor(kDefaultObjectKind, 30);
    ImU32 drawHintColor = drawInverted ? IM_COL32(255, 152, 0, 80) : objectKindColor(kDefaultObjectKind, 80);
    if (g_overlay.drawRectMode) {
      // 矩形线框绘制: 实时显示从起点到当前鼠标位置的矩形
      ImVec2 &p0 = g_overlay.drawStartPoint;
      ImVec2 &p1 = g_overlay.drawPoints.back();
      dl->AddRect(p0, p1, drawColor, 0, 0, 2.0f);
      // 半透明填充提示
      dl->AddRectFilled(p0, p1, drawFillColor, 0);
    } else {
      // 曲线绘制: 显示鼠标轨迹
      dl->AddPolyline(g_overlay.drawPoints.data(),
                      (int)g_overlay.drawPoints.size(), drawColor, 2.0f, 0);
      if (g_overlay.drawPoints.size() > 2) {
        dl->AddLine(g_overlay.drawPoints.back(), g_overlay.drawPoints[0],
                    drawHintColor, 1.0f);
      }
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

int curveMergeOverlapping(std::vector<BezierCurve> &curves, int idx) {
  if (idx < 0 || idx >= (int)curves.size())
    return -1;
  if (curves[idx].anchors.size() < 3)
    return -1;
  const BezierCurve base = curves[idx]; // 值拷? 属性基?
  const ClipPaths basePaths = curveToClipPaths(base);
  if (basePaths.empty())
    return -1;

  // 1. 同类?objectKind+inverted)候?
  const int n = (int)curves.size();
  std::vector<int> candIdx;
  std::vector<ClipPaths> candPath;
  for (int j = 0; j < n; j++) {
    if (j == idx)
      continue;
    const BezierCurve &c = curves[j];
    if (c.anchors.size() < 3)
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

int curveDedupOverlapping(std::vector<BezierCurve> &curves, int idx) {
  if (idx < 0 || idx >= (int)curves.size())
    return -1;
  if (curves[idx].anchors.size() < 3)
    return -1;
  const BezierCurve base = curves[idx]; // 自身不变
  const ClipPaths basePaths = curveToClipPaths(base);
  if (basePaths.empty())
    return -1;

  // 预扫描: 存在重叠才做撤销快照(避免无变化时污染撤销栈)
  bool anyOverlap = false;
  for (int j = 0; j < (int)curves.size() && !anyOverlap; j++) {
    if (j == idx || curves[j].anchors.size() < 3)
      continue;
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
  weather::params() = p;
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
