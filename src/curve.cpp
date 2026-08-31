#include "curve.h"
#include "clipper2/clipper.h" // #1702: 多边形布尔运算(线框合并/去重)
#include "config.h"
#include "dx11_sway.h" // #1694: 物理数据曲线叠加显示 (drawPhysicsCurvesOverlay)
#include "file_write_guard.h"
#include "image_list.h" // #7965: ImageList::isMusicFile (音乐模式判定, 独立于g_viewer.isMusic时序)
#include "image_meta.h"
#include "input_handler.h"
#include "log.h"
#include "viewer.h"
#include "fcp_format.h"   // #7407: loadFcpMetadata(fcp内嵌.fcc.json元数据读取)
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set> // #1702: 顶点溯源采样点集合

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// 访问程序内嵌 fcc.jpg 的数据 (定义在 fcc_jpg.h, 由 plugin_host.cpp 提供)
// 用于音乐模式下从内嵌默认封面读取线框元数据
namespace fcc_embedded {
    const unsigned char* jpgData();
    size_t jpgSize();
    // 内嵌 fcc.jpg 的 .fcc.json 元数据 (出厂默认线框/物理参数)
    const char* metaData();
    size_t metaSize();
}

// #1736: 自动匹配轮廓中间步骤调试钩子 (curve.h 声明; selftest 设置导出)
std::function<void(int step, const uint8_t *mask, int W, int H)>
    g_contourFitDebugHook;

// 访问当前音乐内嵌封面的原始编码数据 (由 plugin_host.cpp 提供)
// 用于音乐模式下从内嵌封面图片(如ID3v2/FLAC中提取的JPEG/PNG)读取线框元数据
namespace music_cover_meta {
    bool getRawData(const uint8_t** outData, size_t* outSize);
}

namespace fs = std::filesystem;

// ============================================================================
// 全局实例
// ============================================================================

OverlayState g_overlay;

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
  // 当前图片任一粒子slot处于激活状态 (任意类型, 含水波Ripple/Splash)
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

// 导出给 settings_ui.cpp 使用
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
  // 仅应用物理+微风字段, 不动声浪字段(声浪字段可能承载本图覆盖/自动idleMult)
  s_physicsDefaults.applyPhysicsToConfig(g_config);
}

void updateGlobalPhysicsDefaults() {
  ensurePhysicsDefaults();
  // 仅当当前图片无专有物理参数且无声浪参数覆盖时，g_config才代表全局值
  auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
  bool hasImagePhysics = (pit != g_overlay.imagePhysics.end() && pit->second.active);
  bool hasImageAirwave = (pit != g_overlay.imagePhysics.end() && pit->second.airwaveActive);
  if (!hasImagePhysics && !hasImageAirwave) {
    // idleMult=0可能是由线框/水波/粒子图片自动设置的(非用户选择, #7965非音乐
    // 模式默认也是0), 快照用临时副本, 不污染g_config (否则声浪面板会显示/生效
    // 错误的全局值)
    bool hasCurves = hasSoftbodyCurves(g_overlay.currentCurves());
    bool hasRipple = hasWaterRippleEffect();
    bool hasParticles = hasActiveParticleEffect();
    if (hasCurves || hasRipple || hasParticles) {
      FccConfig tmp = g_config;
      // #7965: 快照恢复用默认值与自动逻辑一致: 音乐1 / 非音乐0
      // (音乐判定含冷启动兜底: 按当前加载文件扩展名)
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
  // 物理+微风字段从 src 拷贝（声浪字段先暂存, 结束前恢复）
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
    // 切换前: 如果当前图片无专有物理参数，g_config代表全局值→更新默认值快照
    // 这样用户在设置面板修改的全局参数不会因切换图片而丢失
    if (!currentImage.empty()) {
      auto prevPit = imagePhysics.find(currentImage);
      bool prevHasPhysics = (prevPit != imagePhysics.end() && prevPit->second.active);
      bool prevHasAirwave = (prevPit != imagePhysics.end() && prevPit->second.airwaveActive);
      // 只有当当前图片既无物理参数覆盖也无声浪参数覆盖时，
      // g_config代表全局值→更新默认值快照
      if (!prevHasPhysics && !prevHasAirwave) {
        // idleMult=0可能是由线框/水波/粒子图片自动设置的(非用户选择, #7965非
        // 音乐模式默认也是0), 快照用临时副本, 不污染g_config
        bool prevHadCurves = hasSoftbodyCurves(currentCurves());
        bool prevHadRipple = hasWaterRippleEffect();
        bool prevHadParticles = hasActiveParticleEffect();
        ensurePhysicsDefaults();
        if (prevHadCurves || prevHadRipple || prevHadParticles) {
          FccConfig tmp = g_config;
          // #7965: 快照恢复用默认值与自动逻辑一致: 音乐1 / 非音乐0
          // (音乐判定含冷启动兜底: 按当前加载文件扩展名)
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
    load(normPath); // load() 会恢复 undoStack/redoStack + physics
    // 应用本图物理参数覆盖 (或恢复全局默认值)
    ensurePhysicsDefaults();
    auto pit = imagePhysics.find(normPath);
    if (pit != imagePhysics.end() && pit->second.active) {
      // 物理参数 + 声浪参数都从per-image覆盖
      pit->second.applyToConfig(g_config);
    } else if (pit != imagePhysics.end() && pit->second.airwaveActive) {
      // 无物理覆盖但有声浪覆盖: 恢复全局物理默认值(仅物理+微风字段),
      // 声浪参数全部从per-image覆盖(含airwaveSoundField, 原手写遗漏)
      s_physicsDefaults.applyPhysicsToConfig(g_config);
      pit->second.applyAirwaveToConfig(g_config);
    } else {
      s_physicsDefaults.applyToConfig(g_config);
    }

    // 全图气动(idleMult)自动默认逻辑 (#1673/#7882/#1676, #7965):
    // 当前图片有柔体线框 或 水波特效 或 激活粒子效果 + 无持久化声浪设置 → idleMult=0
    //   (线框: 全图布料会干扰柔体; 水波: 全图布料扰动与水波折射冲突;
    //    粒子: 粒子已有自身风力模型, 全图布料气动与粒子效果叠加易过曝)
    // 非音乐模式 + 无线框/水波/粒子 + 无持久化声浪设置 → idleMult=0 (#7965:
    //   全图气动默认关闭, 用户可在声浪面板手动开启并持久化)
    // 音乐模式 + 无特效 → idleMult=1 (音乐模式全图气动为默认体验)
    // 用户可通过声浪面板修改idleMult并持久化(此时airwaveActive=true)
    bool hasCurves = hasSoftbodyCurves(currentCurves());
    bool hasRipple = hasWaterRippleEffect();
    bool hasParticles = hasActiveParticleEffect();
    // #1694: 树林/草地摆动也是声浪消费方(声浪驱动摆动阵风) → idleMult=0
    bool hasSway = hasWindSwayCurves();
    bool hasAirwaveOverride = (pit != imagePhysics.end() && pit->second.airwaveActive);
    // #7965: 音乐模式判定优先用 g_viewer.isMusic; 冷启动(showImage L540先于
    // v.isMusic置位)时尚未置位, 退化为按当前加载文件扩展名判定(isMusicFile)。
    // 视频模式在本函数调用时同样未置位, 但视频默认0=非音乐默认, 判定结果一致。
    bool isMusicFileMode = g_viewer.isMusic
                               ? true
                               : ImageList::isMusicFile(fs::path(normPath));
    if (hasAirwaveOverride) {
      // idleMult已在上面从per-image覆盖中设置
    } else if (hasCurves || hasRipple || hasParticles || hasSway) {
      g_config.airwaveIdleMult = 0.0f;
    } else {
      // #7965: 非音乐模式默认0(全图气动关闭), 音乐模式默认1
      g_config.airwaveIdleMult = isMusicFileMode ? 1.0f : 0.0f;
    }
    // #1673 诊断探针(仅--debug/--log等日志模式): 切图默认值链路
    dbgPrint("[声浪#1673] 切图默认: img='%s' curves=%d ripple=%d particles=%d "
             "sway=%d airwaveOverride=%d → idleMult=%.2f\n",
             normPath.c_str(), (int)hasCurves, (int)hasRipple,
             (int)hasParticles, (int)hasSway, (int)hasAirwaveOverride,
             g_config.airwaveIdleMult);

    // 粒子设置: 自动加载该媒体绑定的粒子效果列表 (不自动打开面板)
    // 无配置时必须 applySettingsList({}) 清掉上一张图的发射器
    // (仅 setActive(false) 会残留水波等 emitter → 切图后水波不重置)
    if (particles::g_particleUI) {
      auto partIt = imageParticles.find(normPath);
      if (partIt != imageParticles.end() && !partIt->second.empty()) {
        particles::g_particleUI->applySettingsList(partIt->second);
      } else {
        particles::g_particleUI->applySettingsList({});
      }
    } else {
      // 尚未懒加载：切到带粒子的图时请求初始化
      auto partIt = imageParticles.find(normPath);
      if (partIt != imageParticles.end() && !partIt->second.empty())
        g_viewer.requestParticleInit = true;
    }
  }
}

bool OverlayState::addCurveFromFreehand(
    const std::vector<ImVec2> &normalizedPoints, int numAnchors) {
  if (normalizedPoints.size() < 3)
    return false;
  std::vector<ImVec2> anchors = fitAnchors(normalizedPoints, numAnchors);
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
    // 删除含水面线框时清除自动水波粒子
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
  // 矩形线框: 4角固定, 不可删除控制点 (删除会破坏矩形形状)
  if (curves[curveIdx].isRect)
    return false;
  // 闭合曲线至少保留3个锚点
  if (anchors.size() <= 3) {
    // 锚点不足以构成闭合曲线 → 直接删除整条曲线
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
  // 矩形线框: 4角固定, 不可添加控制点 (添加会破坏矩形形状)
  if (curves[curveIdx].isRect)
    return false;
  pushUndo();
  // 复制锚点并插入到其后方（与原点稍有偏移，方便用户拖动区分）
  ImVec2 src = anchors[anchorIdx];
  ImVec2 next = anchors[(anchorIdx + 1) % (int)anchors.size()];
  // 偏移：向当前锚点与下一锚点连线中点方向移动一小段距离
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
  // 编辑器模式: 统一历史由 editor::HistoryManager 管理, 不走旧的undoStack
  if (activeCurveOverride)
    return;
  if (currentImage.empty())
    return;
  undoStack.push_back(currentCurves()); // snapshot
  if (undoStack.size() > MAX_UNDO)
    undoStack.erase(undoStack.begin());
  redoStack.clear(); // new action invalidates redo history
}

bool OverlayState::popUndo() {
  // 编辑器模式没有push过, 无栈可弹
  if (activeCurveOverride || undoStack.empty())
    return false;
  undoStack.pop_back();
  return true;
}

bool OverlayState::undo() {
  if (undoStack.empty())
    return false;
  // Save current state to redo
  redoStack.push_back(currentCurves());
  // Restore from undo
  currentCurves() = std::move(undoStack.back());
  undoStack.pop_back();
  save(currentImage);
  return true;
}

bool OverlayState::redo() {
  if (redoStack.empty())
    return false;
  // Save current state to undo
  undoStack.push_back(currentCurves());
  // Restore from redo
  currentCurves() = std::move(redoStack.back());
  redoStack.pop_back();
  save(currentImage);
  return true;
}

// ============================================================================
// 复制/粘贴/剪切
// ============================================================================

void OverlayState::copyCurves() {
  // 有悬停曲线 → 复制该曲线；否则复制全部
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

  // 偏移量 = 鼠标位置 - 剪贴板中心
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
// JSON 持久化 (.fcc.json) — 使用 nlohmann/json
// ============================================================================

// (using json = nlohmann::json; 已在前面声明)

// 将 float 四舍五入到6位小数（以double精度运算），用于紧凑JSON序列化
// 减小元数据体积, 提高读写效率
static double round6(float v) {
  return std::round((double)v * 1e6) / 1e6;
}

// 统一的 ParticleSettings JSON 解析 (所有地方共用同一个, 避免默认值不一致)
// 默认值来自 ParticleSettings 结构体定义
static particles::ParticleSettings parseParticleSettingsFromJson(const json &pj) {
    particles::ParticleSettings ps; // 使用结构体默认值
    ps.active        = pj.value("active", ps.active);
    ps.preset        = pj.value("preset", ps.preset);
    ps.particleCount = pj.value("count", ps.particleCount);
    ps.windStrength  = pj.value("windStrength", ps.windStrength);
    // #1686i: 开发阶段不兼容旧时钟档, 直接读角度0~360°(0=上,顺时针)
    ps.windDirection = pj.value("windDirection", ps.windDirection);
    ps.turbulence    = pj.value("turbulence", ps.turbulence);
    ps.scope         = pj.value("scope", ps.scope);
    ps.selectedType  = pj.value("selectedType", ps.selectedType);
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
    ps.emitRadius    = std::clamp(pj.value("emitRadius", ps.emitRadius), 0.0f, 1.0f); // #1696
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
    return ps;
}

// 提取目录路径（不含文件名）
static std::string getDir(const std::string &path) {
  size_t pos = path.find_last_of("\\/");
  return (pos != std::string::npos) ? path.substr(0, pos) : "";
}

// 提取文件名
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

// 构造旧版 fcc.json 目录下的 .fcc_cache 路径（用于目录遍历）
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

// fs::path → UTF-8 string：由 str_convert.h 提供（事务#1631 Q2 收敛）
#include "str_convert.h"
using namespace fcc;

// 设置文件隐藏属性 (Windows)
static void setFileHidden(const std::string &path) {
#ifdef _WIN32
  SetFileAttributesW(fs::path(fs::u8path(path)).wstring().c_str(),
                     FILE_ATTRIBUTE_HIDDEN);
#else
  std::error_code ec;
  fs::permissions(fs::u8path(path), fs::perms::hidden, fs::perm_options::add, ec);
#endif
}

// 获取当前 Unix 时间戳 (秒)
static int64_t getCurrentTimestamp() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// 从拆分文件读取指定图片的时间戳
// 无时间戳视为老数据 (ts=0)
static int64_t getImageTimestampFromFccJson(const std::string &imagePath) {
  std::string cachePath = getFccCacheJsonPath(imagePath);
  std::ifstream jf = openUtf8Ifstream(cachePath);
  if (!jf)
    return 0;
  json jroot;
  try { jf >> jroot; } catch (...) { return 0; }
  if (jroot.is_object() && jroot.contains("ts") && jroot["ts"].is_number())
    return jroot["ts"].get<int64_t>();
  return 0;
}

// 拆分文件是否含该图的用户编辑线框/物理。
// save() 只写 json、不改图片文件 → 若 json 有 curves/physics, 必须优先于
// 可能过期的文件内嵌元数据 (否则水面 objectKind 等改动加载后丢失)。
static bool fccJsonHasOverlayEdits(const std::string &imagePath) {
  std::string cachePath = getFccCacheJsonPath(imagePath);
  std::ifstream jf = openUtf8Ifstream(cachePath);
  if (!jf)
    return false;
  json jroot;
  try { jf >> jroot; } catch (...) { return false; }
  if (!jroot.is_object())
    return false;
  return jroot.contains("curves") || jroot.contains("physics") ||
         jroot.contains("undo") || jroot.contains("redo");
}

// 序列化曲线数组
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
    // #1708: 旧档4角isRect → 每直角4控制点的贝塞尔结构(精确直角, 禁折线)
    if (curve.isRect && curve.anchors.size() == 4)
      curve.anchors = rectCornerBezierAnchors(curve.anchors);
    // 局部物体属性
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

// 序列化历史快照
static json
historyToJsonObj(const std::vector<std::vector<BezierCurve>> &hist) {
  json arr = json::array();
  for (const auto &snapshot : hist)
    arr.push_back(curvesToJsonObj(snapshot));
  return arr;
}

// 辅助: 为单张图片构建 JSON 对象 (供 saveToJson 和 saveToMetadata 共用)
// 返回的 json 包含 ts/rotation/curves/undo/redo/physics/airwave/music_cover_label/particles
// includeUndoRedo=false 时排除 undo/redo (用于写入图片元数据)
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

  // rotation
  if (rotations) {
    auto rit = rotations->find(imagePath);
    if (rit != rotations->end())
      imgObj["rotation"] = rit->second;
  }

  // curves
  auto cit = imageCurves.find(imagePath);
  if (cit != imageCurves.end() && !cit->second.empty())
    imgObj["curves"] = curvesToJsonObj(cit->second);

  // undo/redo (仅当前图片)
  if (includeUndoRedo) {
    if (!undoStack.empty())
      imgObj["undo"] = historyToJsonObj(undoStack);
    if (!redoStack.empty())
      imgObj["redo"] = historyToJsonObj(redoStack);
  }

  // physics (本图物理参数)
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

  // music cover label
  auto mit = musicCoverLabels.find(imagePath);
  if (mit != musicCoverLabels.end() && !mit->second.empty())
    imgObj["music_cover_label"] = mit->second;

  // particle settings 列表
  auto pit2 = imageParticles.find(imagePath);
  if (pit2 != imageParticles.end() && !pit2->second.empty()) {
    json pArr = json::array();
    for (const auto &ps : pit2->second) {
      json p;
      p["active"] = ps.active;
      p["preset"] = ps.preset;
      p["count"] = ps.particleCount;
      p["windStrength"] = round6(ps.windStrength);
      p["windDirection"] = round6(ps.windDirection);
      p["turbulence"] = round6(ps.turbulence);
      p["scope"] = ps.scope;
      p["selectedType"] = ps.selectedType;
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
      p["emitRadius"] = round6(ps.emitRadius); // #1696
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
      pArr.push_back(p);
    }
    imgObj["particles"] = pArr;
  }

  return imgObj;
}

// 辅助: 从 .fcc_cache 拆分文件读取单张图片的 JSON 对象
// 返回的 json 是图片级别的对象 (不含 images 包裹层)
static json loadImageJsonObj(const std::string &imagePath) {
  std::string cachePath = getFccCacheJsonPath(imagePath);
  std::ifstream jf = openUtf8Ifstream(cachePath);
  if (!jf)
    return json::object();
  try {
    json j;
    jf >> j;
    if (j.is_object())
      return j;
  } catch (...) {}
  return json::object();
}

void OverlayState::saveToJson(const std::string &imagePath) const {
  if (g_autoTest) return;  // auto-test: 跳过磁盘写入避免性能干扰
  if (imagePath.empty())
    return;
  FileWriteGuard writeGuard;

  std::string cachePath = getFccCacheJsonPath(imagePath);
  std::string cacheDir = getFccCacheDir(imagePath);

  // 确保 .fcc_cache 目录存在
  std::error_code ec;
  fs::create_directories(fs::u8path(cacheDir), ec);

  // 构建当前图片的 JSON 对象 (只写当前图片)
  int64_t nowTs = getCurrentTimestamp();
  json imgObj = buildImageJsonObj(this, imagePath, nowTs, true);

  // 写文件
  std::ofstream f = openUtf8Ofstream(cachePath);
  if (!f) {
    dbgPrint("[Overlay] saveToJson: FAILED to open %s\n", cachePath.c_str());
    return;
  }
  f << imgObj.dump(2);
  f.close();

  // 设置隐藏属性
  setFileHidden(cachePath);
  dbgPrint("[Overlay] saveToJson: wrote %s\n", cachePath.c_str());
}

// 辅助: 解析单个图片的 JSON 对象并填充到 OverlayState 成员中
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

  // curves
  if (imgObj.contains("curves")) {
    auto curves = curvesFromJsonObj(imgObj["curves"]);
    if (!curves.empty())
      imageCurves[fullImgPath] = std::move(curves);
  }

  // undo/redo (仅当前图片)
  if (fullImgPath == imagePath) {
    if (imgObj.contains("undo")) {
      const auto &undoArr = imgObj["undo"];
      if (undoArr.is_array()) {
        for (const auto &snap : undoArr)
          undoStack.push_back(curvesFromJsonObj(snap));
      }
    }
    if (imgObj.contains("redo")) {
      const auto &redoArr = imgObj["redo"];
      if (redoArr.is_array()) {
        for (const auto &snap : redoArr)
          redoStack.push_back(curvesFromJsonObj(snap));
      }
    }
  }

  // physics (本图物理参数)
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

  // music cover label
  if (imgObj.contains("music_cover_label")) {
    musicCoverLabels[fullImgPath] = imgObj["music_cover_label"].get<std::string>();
  }

  // particle settings 列表 (支持多个粒子配置; 向后兼容旧的单 "particle" 对象)
  {
    std::vector<particles::ParticleSettings> vec;
    if (imgObj.contains("particles") && imgObj["particles"].is_array()) {
      for (const auto &pj : imgObj["particles"])
        if (pj.is_object()) vec.push_back(parseParticleSettingsFromJson(pj));
    } else if (imgObj.contains("particle") && imgObj["particle"].is_object()) {
      vec.push_back(parseParticleSettingsFromJson(imgObj["particle"]));
    }
    if (!vec.empty())
      imageParticles[fullImgPath] = std::move(vec);
  }
}

void OverlayState::loadFromJson(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  std::string dir = getDir(imagePath);
  std::string cacheDir = getFccCacheDir(imagePath);

  // 读取新格式拆分文件 (.fcc_cache/*.fcc.json)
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

    std::ifstream jf = openUtf8Ifstream(pathToUtf8(entry.path()));
    if (!jf) continue;
    json imgObj;
    try { jf >> imgObj; } catch (...) { continue; }
    if (!imgObj.is_object()) continue;

    parseImageJsonEntry(dir, imagePath, origFname, imgObj);
  }
}

// 仅从 .fcc_cache 拆分文件加载当前图片的 undo/redo
void OverlayState::loadUndoRedoFromJson(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  std::string fname = getFilename(imagePath);

  // 使用统一辅助函数读取单张图片的 JSON 对象
  json imgObj = loadImageJsonObj(imagePath);
  if (!imgObj.is_object())
    return;

  if (imgObj.contains("undo") && imgObj["undo"].is_array()) {
    for (const auto &snap : imgObj["undo"])
      undoStack.push_back(curvesFromJsonObj(snap));
  }
  if (imgObj.contains("redo") && imgObj["redo"].is_array()) {
    for (const auto &snap : imgObj["redo"])
      redoStack.push_back(curvesFromJsonObj(snap));
  }
  dbgPrint("[Overlay] loadUndoRedoFromJson: undo=%zu redo=%zu for %s\n",
           undoStack.size(), redoStack.size(), fname.c_str());
}

// 元数据序列化 (单张图片) — 使用 nlohmann/json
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
  // 注意: undo/redo 不写入图片元数据, 仅持久化到 .fcc.json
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
    p["airwaveDirection"] = round6(physics->airwaveDirection);
    p["airwaveAeroDirection"] = round6(physics->airwaveAeroDirection);
    p["airwaveSoundField"] = physics->airwaveSoundField;
    obj["physics"] = p;
  }
  // 粒子设置: 保存所有slots到元数据 (除undo/redo外的完整数据)
  if (particleList && !particleList->empty()) {
    // 多slot: 保存为"particles"数组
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
    // 兼容: 同时写"particle"(第一个slot)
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
  // 注意: undo/redo 不写入图片元数据, 仅持久化到 .fcc.json
  return obj.dump();
}

// 解析单张图片的元数据JSON
// outUndo/outRedo 保留用于检测并迁移旧版元数据中的 undo/redo
static bool
parseSingleImageMeta(const std::string &content, int &outRotation,
                     bool &outHasRotation, std::vector<BezierCurve> &outCurves,
                     std::vector<std::vector<BezierCurve>> *outUndo = nullptr,
                     std::vector<std::vector<BezierCurve>> *outRedo = nullptr,
                     PhysicsParams *outPhysics = nullptr,
                     particles::ParticleSettings *outParticle = nullptr) {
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

  // 独立airwave节 (即使physics.active=false也可有声浪设置)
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
// save — 数据只持久化到 .fcc.json，不自动修改用户图片文件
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
// saveToMetadata — 将当前图片的 curves/physics/rotation 写入图片文件元数据
// 用于将数据"烘焙"到图片文件中，在 .fcc.json 不可用时仍可加载
// ============================================================================

bool OverlayState::saveToMetadata(const std::string &imagePath) const {
  if (imagePath.empty())
    return false;

  // 内嵌封面路径无法写入文件元数据
  bool isEmbeddedKey = imagePath.find('#') != std::string::npos ||
                       imagePath.find("embedded://") == 0;
  if (isEmbeddedKey)
    return false;

  // #7407: .fcc文件 — 写内嵌metadata.json(编辑器保存时同源; 曲线/物理烘焙进fcc)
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

  // 检查格式是否支持
  if (!image_meta::supportsMetadata(imagePath))
    return false;

  // 先保存到 .fcc_cache 拆分文件确保数据最新
  saveToJson(imagePath);

  // 读取当前图片数据 (排除undo/redo), 写入元数据
  json imgObj = loadImageJsonObj(imagePath);
  if (imgObj.empty()) {
    dbgPrint("[元数据] saveToMetadata: 无 %s 的配置数据\n", imagePath.c_str());
    return false;
  }

  // 提取当前图片的数据, 排除undo/redo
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
// load — 元数据优先, .fcc.json回退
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
    // 对于程序内置 fcc.jpg: 优先使用内置 .fcc.json 元数据 (比 JPEG APP段更准确)
    // 对于其他封面(音乐内嵌): 从图片原始数据提取 APP 段元数据
    int64_t embeddedMetaTs = 0;
    std::string embeddedMeta;
    {
      if (embeddedLabel == "fcc.jpg") {
        // 使用内置 .fcc.json 元数据（由 build/fcc_metadata.h 编译进程序）
        size_t metaSize = fcc_embedded::metaSize();
        if (metaSize > 0) {
          embeddedMeta.assign(fcc_embedded::metaData(), metaSize);
          json metaRoot;
          try { metaRoot = json::parse(embeddedMeta); } catch(...) {}
          if (metaRoot.is_object() && metaRoot.contains("ts") && metaRoot["ts"].is_number())
            embeddedMetaTs = metaRoot["ts"].get<int64_t>();
        }
      } else {
        // 音乐内嵌封面: 从图片原始字节读取 JPEG APP段 / PNG tEXt 元数据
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

    // 时间戳比较: jsonTs >= embeddedMetaTs → 使用 .fcc.json (向后兼容无ts的老数据)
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
      std::vector<BezierCurve> curves;
      PhysicsParams loadedPhysics;
      ensurePhysicsDefaults();
      loadedPhysics = s_physicsDefaults;
      particles::ParticleSettings loadedParticle;
      std::vector<particles::ParticleSettings> loadedParticlesList;
      if (parseSingleImageMeta(embeddedMeta, rotation, hasRotation, curves, nullptr,
                               nullptr, &loadedPhysics, &loadedParticle)) {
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
                       loadedPhysics.active || loadedPhysics.airwaveActive;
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
          if (!curves.empty()) {
            imageCurves[imagePath] = std::move(curves);
          }
          // undo/redo 不从内嵌元数据加载, 而是从拆分文件加载
          loadUndoRedoFromJson(imagePath);
          if (loadedPhysics.active || loadedPhysics.airwaveActive)
            imagePhysics[imagePath] = loadedPhysics;
          // 粒子设置: particles数组优先, 其次单particle对象(向后兼容)
          if (!loadedParticlesList.empty())
            imageParticles[imagePath] = std::move(loadedParticlesList);
          else if (loadedParticle.preset >= 0)
            imageParticles[imagePath] = {loadedParticle};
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

  // 先读取文件元数据 (一次读取, 同时用于时间戳比较和数据解析)
  // #7407: .fcc文件读内嵌metadata.json(编辑器保存时自动嵌入的.fcc.json数据)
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
        meta = fcp::loadFcpMetadata(imagePath);   // ZIP轻量读(零像素解码)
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
      std::vector<BezierCurve> curves;
      std::vector<std::vector<BezierCurve>> undoHist, redoHist; // 仅用于迁移检测
      PhysicsParams loadedPhysics;
      // 额外: 从元数据解析 particles 数组
      std::vector<particles::ParticleSettings> loadedParticlesList;
      ensurePhysicsDefaults();
      loadedPhysics = s_physicsDefaults;
      particles::ParticleSettings loadedParticle;
      if (parseSingleImageMeta(meta, rotation, hasRotation, curves, &undoHist,
                               &redoHist, &loadedPhysics, &loadedParticle)) {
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
        // 元数据为空（如 {}）说明数据已迁移到 .fcc.json
        bool hasData = hasRotation || !curves.empty() || !undoHist.empty() ||
                       !redoHist.empty() || loadedPhysics.active ||
                       loadedPhysics.airwaveActive;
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
          if (!curves.empty() || loadedPhysics.active || loadedPhysics.airwaveActive) {
            // 元数据有 curves/physics/airwave → 使用元数据，从 .fcc.json 补充 undo/redo
            if (!curves.empty())
              imageCurves[imagePath] = std::move(curves);
            if (loadedPhysics.active || loadedPhysics.airwaveActive)
              imagePhysics[imagePath] = loadedPhysics;
            // 粒子设置: 元数据中的particles数组优先, 其次单particle对象
            if (!loadedParticlesList.empty())
              imageParticles[imagePath] = std::move(loadedParticlesList);
            else if (loadedParticle.preset >= 0)
              imageParticles[imagePath] = {loadedParticle};
            loadUndoRedoFromJson(imagePath);
            // 拆分文件中的particles设置优先(用户最新编辑)
            {
              json imgObj = loadImageJsonObj(imagePath);
              if (imgObj.is_object() && !imgObj.empty()) {
                // 新格式: "particles"数组 (支持多slot)
                if (imgObj.contains("particles") && imgObj["particles"].is_array()) {
                  std::vector<particles::ParticleSettings> vec;
                  for (const auto &pj : imgObj["particles"])
                    if (pj.is_object()) vec.push_back(parseParticleSettingsFromJson(pj));
                  if (!vec.empty())
                    imageParticles[imagePath] = std::move(vec);
                }
                // 旧格式: "particle"单对象 (向后兼容)
                else if (imgObj.contains("particle") && imgObj["particle"].is_object()) {
                  imageParticles[imagePath] = {parseParticleSettingsFromJson(imgObj["particle"])};
                }
              }
            }
          } else {
            // 元数据只有 rotation → curves/physics/undo/redo 都在 .fcc.json
            // loadFromJson 加载全部（含 undo/redo），不再单独加载 undo/redo
            loadFromJson(imagePath);
          }

          // 迁移: 如果元数据中有旧版 undo/redo, 转移到拆分文件
          // (不修改图片文件，只将 undo/redo 持久化到拆分文件)
          if (!undoHist.empty() || !redoHist.empty()) {
            dbgPrint("[元数据] 检测到旧版 undo/redo, 正在迁移到拆分文件\n");
            // 如果拆分文件没有数据, 使用元数据中的旧版 undo/redo
            if (undoStack.empty() && !undoHist.empty())
              undoStack = std::move(undoHist);
            if (redoStack.empty() && !redoHist.empty())
              redoStack = std::move(redoHist);
            // 持久化 undo/redo 到拆分文件 (不修改图片文件)
            saveToJson(imagePath);
          }

          return;
        }
        // 元数据无数据，继续尝试拆分文件
      }
    }

  // 2. 回退到拆分文件
  loadFromJson(imagePath);
}

// ============================================================================
// 坐标转换
// ============================================================================

ImVec2 normalizedToScreen(const ImVec2 &npos, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg) {
  float lx = (npos.x - 0.5f) * dispW;
  float ly = (npos.y - 0.5f) * dispH;
  float rad = rotationDeg * 3.14159265358979f / 180.0f;
  float rc = cosf(rad), rs = sinf(rad);
  float rx = rc * lx - rs * ly;
  float ry = rs * lx + rc * ly;
  return ImVec2(centerX + rx, centerY + ry);
}

ImVec2 screenToNormalized(const ImVec2 &spos, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg) {
  float dx = spos.x - centerX;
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
// #1695: 自动匹配轮廓 — Ramer-Douglas-Peucker 简化 (供 curveAutoFitContour)
// keep标记保留点 (开放路径; 调用方负责闭合)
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
// #1736: 自动匹配轮廓 — 魔术棒语义 + 线框法线吸附 (以原始线框为基础匹配)
// ============================================================================
// 思路 (容差/羽化/粒度参数语义同图片编辑模式魔术棒; 匹配始终围绕原始线框):
//   1. 线框→像素多边形 (矩形4角升级贝塞尔角点后CR采样; 曲线Catmull-Rom采样)
//   2. 多边形扫描线光栅化 + chamfer距离场 → 内切圆心 = flood fill种子
//      (线框内部最深处, 避免种子落在凹陷/边缘/小块纹理上)
//   3. 容差 flood fill (4邻域): 与种子颜色RGBA通道差平方和 ≤ tolerance²×4
//   4. 羽化: mask bbox局部可分离高斯模糊 (sigma=radius/2, 同 featherSelection)
//   5. 二值化 >64 → 缩放: 距离场 re-threshold
//      k=(scale-0.5)*2; k<0 腐蚀 distIn>-k×maxIn (0=收缩至消失);
//      k>0 膨胀 distOut≤k×diag (1.0=扩张至全图)
//   6. 参考路径: 线框沿弧长~2px等距密集采样
//   7. 法线吸附(双准则): 每个采样点沿法线±R(线框bbox对角线×0.15+缩放位移)
//      搜索 a) mask边界最近处(容差/羽化语义, 亚像素中点定位)
//           b) 无mask边界时回退灰度梯度边缘(原#1695三重条件, 保照片可用性)
//      吸附率≥40%才成功 — 结果与原始线框强关联,
//      线框附近无任何边界(如容差过大扩散全图/纯色图)时判失败回退原状
//   8. 离群剔除(位移>3×中位数回退) → 未吸附点最近吸附对插值补齐 →
//      3点滑动平滑×2 → RDP简化(粒度) → 相邻重复点去除 → 长直边细分 → 上限192
//   9. 归一化输出, 继承inverted/physics/objectKind; 矩形→曲线(isRect=false)
// snapRatio = 吸附采样点比例 (0~1)
// 性能: flood fill+距离变换 O(W×H) + 法线吸附O(采样点×R),
//   1600×1200 圆形全流程 ~40ms, 滑块拖动即时刷新
bool curveAutoFitContour(const BezierCurve &inCurve, BezierCurve &outCurve,
                         const uint8_t *rgba, int W, int H,
                         const ContourFitParams &params, float *snapRatio) {
  if (snapRatio)
    *snapRatio = 0;
  if (!rgba || W <= 8 || H <= 8)
    return false;
  if (inCurve.anchors.size() < 3)
    return false;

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

  // ---- chamfer两遍扫描近似欧氏距离 (m=输入mask; srcFg=源为前景集合) ----
  auto chamfer = [&](const std::vector<uint8_t> &m, bool srcFg) {
    const float d1 = 1.0f, d2 = 1.41421356f;
    std::vector<float> dist((size_t)W * H);
    for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
        bool fg = m[(size_t)y * W + x] != 0;
        dist[(size_t)y * W + x] = (fg == srcFg) ? 0.0f : 1e9f;
      }
    for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
        float &d = dist[(size_t)y * W + x];
        if (d == 0)
          continue;
        if (x > 0)
          d = std::min(d, dist[(size_t)y * W + x - 1] + d1);
        if (y > 0)
          d = std::min(d, dist[(size_t)(y - 1) * W + x] + d1);
        if (x > 0 && y > 0)
          d = std::min(d, dist[(size_t)(y - 1) * W + x - 1] + d2);
        if (x < W - 1 && y > 0)
          d = std::min(d, dist[(size_t)(y - 1) * W + x + 1] + d2);
      }
    for (int y = H - 1; y >= 0; y--)
      for (int x = W - 1; x >= 0; x--) {
        float &d = dist[(size_t)y * W + x];
        if (d == 0)
          continue;
        if (x < W - 1)
          d = std::min(d, dist[(size_t)y * W + x + 1] + d1);
        if (y < H - 1)
          d = std::min(d, dist[(size_t)(y + 1) * W + x] + d1);
        if (x < W - 1 && y < H - 1)
          d = std::min(d, dist[(size_t)(y + 1) * W + x + 1] + d2);
        if (x > 0 && y < H - 1)
          d = std::min(d, dist[(size_t)(y + 1) * W + x - 1] + d2);
      }
    return dist;
  };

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
    auto dtrans = chamfer(inside, false); // inside内像素到外部的距离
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
      return false; // 多边形完全出图/退化
  }

  // ---- 3a. 灰度/亮度色度缓存 (#8208: HSV多维分析 → YCbCr亮度/色度分离;
  //      亮度差与色度差独立度量, 银灰vs白底等"仅亮度差"边界可分辨) --------
  std::vector<float> grayMap((size_t)W * H);
  std::vector<float> cbMap((size_t)W * H); // Cb-128 [-128,127]
  std::vector<float> crMap((size_t)W * H); // Cr-128
  {
    const uint8_t *src = rgba;
    for (size_t i = 0; i < (size_t)W * H; i++) {
      float r = src[i * 4], g = src[i * 4 + 1], b = src[i * 4 + 2];
      grayMap[i] = 0.299f * r + 0.587f * g + 0.114f * b; // Y
      cbMap[i] = -0.169f * r - 0.331f * g + 0.5f * b;    // Cb-128
      crMap[i] = 0.5f * r - 0.419f * g - 0.081f * b;     // Cr-128
    }
  }
  auto gray = [&](int x, int y) -> float {
    return grayMap[(size_t)y * W + x];
  };
  // YCbCr加权颜色距离²: 亮度差 + 色度差×0.25²权重(人眼色度敏感度低,
  // 色度阈值相对放宽 → 渐变同色系区域更易连通, 强色差边界更清晰)
  auto yccDist2 = [&](size_t i, float y, float cb, float cr) -> float {
    float dy = grayMap[i] - y;
    float dcb = cbMap[i] - cb;
    float dcr = crMap[i] - cr;
    return dy * dy + (dcb * dcb + dcr * dcr) * 0.0625f;
  };

  // ---- 3. 容差 flood fill (4邻域, YCbCr多维度量) -----------------------
  const uint8_t *seedPx = rgba + ((size_t)seedY * W + seedX) * 4;
  float tol = std::max(params.tolerance, 0.0f);
  int tol2 = (int)(tol * tol);
  std::vector<uint8_t> mask((size_t)W * H, 0);
  {
    size_t si = (size_t)seedY * W + seedX;
    float sY = grayMap[si], sCb = cbMap[si], sCr = crMap[si];
    auto colorMatch = [&](int x, int y) {
      return yccDist2((size_t)y * W + x, sY, sCb, sCr) <= (float)tol2;
    };
    std::vector<uint8_t> vis((size_t)W * H, 0);
    std::vector<std::pair<int, int>> queue;
    queue.reserve((size_t)(W * H) / 4 + 16);
    size_t head = 0;
    queue.push_back({seedX, seedY});
    vis[(size_t)seedY * W + seedX] = 1;
    while (head < queue.size()) {
      auto [x, y] = queue[head++];
      mask[(size_t)y * W + x] = 255;
      const int nb[4][2] = {{x + 1, y}, {x - 1, y}, {x, y + 1}, {x, y - 1}};
      for (auto &nn : nb) {
        int nx = nn[0], ny = nn[1];
        if (nx < 0 || nx >= W || ny < 0 || ny >= H)
          continue;
        if (vis[(size_t)ny * W + nx])
          continue;
        if (colorMatch(nx, ny)) {
          vis[(size_t)ny * W + nx] = 1;
          queue.push_back({nx, ny});
        }
      }
    }
  }

  // 高置信背景标记(高置信场景防护): ①路径=背景估计可靠, mask边界
  // 可信 → 吸附端禁用Sobel强边缘抢占(强边缘密集区抢占会跳到
  // 纹理边缘产生锯齿); ②合并60%路径=同色系混合估计不可靠 → 允许抢占用
  // 真实图像边缘修正mask边界(同色系目标头部/凸出部)
  bool bgStrong = false;

  if (g_contourFitDebugHook)
    g_contourFitDebugHook(0, mask.data(), W, H);

  // ---- 3b. 背景分割补全: 三范围综合采样背景色 → 非背景区并入目标 -------
  // 采样范围(#8208): a)线框线条贯穿条带(路径±6px) b)线框外包矩形环带
  // c)全图四周边缘条带 — 三源合并取RGB通道中位数=背景色(中位数抗噪)。
  // bgMask=YCbCr距离≤容差的全图像素; 目标 mask |= !bgMask。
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
    // a) 线框线条贯穿条带: 沿poly路径±6px邻域(线条两侧, 用户画框穿越区)
    //    单独收集 — 条带均匀(占比≥80%)时是背景色的高置信直接判据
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
        sample(p.x, p.y, &trs, &tgs, &tbs); // 线上点(线条自身覆盖处)
      }
    }
    // b) 线框外包矩形环带: bbox外扩12%框带, 步进4px
    std::vector<uint8_t> ers, egs, ebs; // 环带单独样本 (环带纯背景
                                        // 占比≥80% = 高置信背景独立判据,
                                        // 条带横贯目标+背景混合时①失效、
                                        // 合并中值落混合色②失效 → 部分
                                        // def bgUsable=false → mask=fg0
                                        // 局部, 凸出部/凹陷部/主体带全漏)
    float margin = 0.12f * std::max(bx1 - bx0, by1 - by0) + 4.0f;
    int ex0 = std::max(0, (int)(bx0 - margin));
    int ey0 = std::max(0, (int)(by0 - margin));
    int ex1 = std::min(W - 1, (int)(bx1 + margin));
    int ey1 = std::min(H - 1, (int)(by1 + margin));
    for (int y = ey0; y <= ey1; y += 4)
      for (int x = ex0; x <= ex1; x += 4) {
        if (inside[(size_t)y * W + x])
          continue; // 排除线框内(目标区)
        sample((float)x, (float)y, &ers, &egs, &ebs);
      }
    // c) 全图四周边缘条带(四边各6%, 步进4px) — 目标通常不在图像边缘
    {
      int bw = std::max(4, (int)(std::min(W, H) * 0.06f));
      for (int y = 0; y < H; y += 4)
        for (int x = 0; x < W; x += 4) {
          if (x < bw || x >= W - bw || y < bw || y >= H - bw)
            sample((float)x, (float)y);
        }
    }
    // 背景判定: ①线框贯穿条带占比≥80% = 高置信直接判据(用户画框穿越区
    // 纯色 → 该色即背景, 验收指示); ②否则三源合并占比≥60% 启用
    float bgR = 0, bgG = 0, bgB = 0;
    bool bgUsable = false;
    auto med = [](std::vector<uint8_t> &v) {
      std::sort(v.begin(), v.end());
      return (float)v[v.size() / 2];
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
    // ① 环带高置信判据 (占比≥80%): 环带在线框外包矩形之外 = 框外区域,
    // 目标居中时环带为纯背景, 其背景先验远高于条带(条带可能横穿目标
    // 内部, 线框沿目标主体画时条带均匀落在目标色上, 误将目标内部色判
    // 为背景 → 与该色同色的目标部分被排除)。环带不受影响, 优先判定。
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
    // ② 条带高置信判据 (占比≥80%): 环带含干扰物时退而求其次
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
    // ② 三源合并占比≥60%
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
        // 非背景并入限种子区G邻域内: 目标=fg ∪ (!bg ∩ dist(fg)≤G)
        // (远处同类纹理与线框无关, 不并入;
        //  G=法线吸附搜索半径同源, 树冠亮面等贴邻区正常并入)
        // bg判定容差×1.5: 背景色是估计值有误差, 海水/天空渐变带应宽松
        // 归入背景(边界由轮廓梯度兜底), 防止渐变桥把孤立噪声等噪声
        // 与目标连通后并入 (渐变桥噪声并入根因)
        float diagPoly = std::sqrt((bx1 - bx0) * (bx1 - bx0) +
                                   (by1 - by0) * (by1 - by0));
        float scaleSpan = std::fabs(params.scale - 0.5f) * 2.0f *
                          std::sqrt((float)W * W + (float)H * H);
        float G = std::clamp(diagPoly * 0.15f + scaleSpan, 4.0f, 4096.0f);
        std::vector<uint8_t> fgCopy = mask;
        auto distFg = chamfer(fgCopy, true); // 各像素到fgMask的距离
        // 种子局部化自适应 (种子局部化根治): fg0占框内<40% =
        // 种子落在局部纹理区(flood fill tol 未跨过目标内部的色差带) —
        // 此时宽松并入门槛(x1.5²)会把"与背景中等差异的目标主体"(银白
        // 鱼体 vs 白底 ΔY≈40) 判为相似背景而永不并入 → mask=局部带。
        // fg0局部化时收紧并入门槛至 1×tol² (银白体 d2≈1600>1024 → 并入);
        // fg0正常案例维持宽松不变(零回归)
        int fg0In = 0, inAll = 0;
        for (int i = 0; i < W * H; i++)
          if (inside[i]) {
            inAll++;
            if (mask[i])
              fg0In++;
          }
        bool seedLocal = inAll > 0 && fg0In * 100 < inAll * 40;
        float bgTol2 = (float)tol2 * (seedLocal ? 1.0f : 2.25f); // 1.5² 宽松背景容差
        // [诊断实验A: 禁用边缘阻断生长, 恢复全场并入 — 定位目标主体带漏]
        // 并入距离用"到线框内区的距离"(distIn)替代"到fg0的距离"(distFg):
        // 框内非背景即目标候选 — 到fg0距离使线框远端凸出物(胸鳍距fg0
        // 130px>G)永不并入, 凸出物整段漏
        auto distIn = chamfer(inside, true); // 像素到线框内区的距离
        for (int i = 0; i < W * H; i++) {
          float d2 = yccDist2((size_t)i, bgY, bgCb, bgCr);
          if (d2 > bgTol2 && distIn[i] <= G)
            mask[i] = 255; // 非背景且在线框G邻域 → 并入目标
        }
        // 连通块图缘弃用: 并入候选中触及图像边缘的连通块 = 延伸出框的
        // 背景区(白底/亮海水与图缘连成一片), 封闭在框内的块 = 目标凸出
        // 物(鳍/嘴) — 不含种子的图缘块整块弃用
        {
          std::vector<uint8_t> vis2((size_t)W * H, 0);
          std::vector<int> q2;
          for (int sy = 0; sy < H; sy++)
            for (int sx = 0; sx < W; sx++) {
              size_t s0 = (size_t)sy * W + sx;
              if (!mask[s0] || vis2[s0])
                continue;
              q2.clear();
              q2.push_back((int)s0);
              vis2[s0] = 1;
              size_t h2 = 0;
              bool touchEdge = false;
              bool hasSeed = false;
              while (h2 < q2.size()) {
                int c = q2[h2++];
                int cx = c % W, cy = c / W;
                if (cx < 2 || cx >= W - 2 || cy < 2 || cy >= H - 2)
                  touchEdge = true;
                if (cx == seedX && cy == seedY)
                  hasSeed = true;
                const int nb[4][2] = {{cx + 1, cy}, {cx - 1, cy},
                                      {cx, cy + 1}, {cx, cy - 1}};
                for (auto &nn : nb) {
                  int nx = nn[0], ny = nn[1];
                  if (nx < 0 || nx >= W || ny < 0 || ny >= H)
                    continue;
                  size_t ni = (size_t)ny * W + nx;
                  if (vis2[ni] || !mask[ni])
                    continue;
                  vis2[ni] = 1;
                  q2.push_back(ni);
                }
              }
              if (touchEdge && !hasSeed)
                for (int c : q2)
                  mask[c] = 0; // 图缘背景块弃用
            }
        }
#if 0
        // 边缘阻断生长 (背景边界失真根治): 全场一次并入把"隔着真实轮廓
        // 的大片同色系背景"(亮海水)并进mask, mask边界=背景内部色变线/3d
        // 裁剪人工边界(无目标语义)→吸附乱线/贴线框。BFS从fg0生长, 阻断
        // 条件=颜色跳变 或 强图像边缘(Sobel>100): 草纹/体表纹理色差大但
        // 非边缘(低Sobel)畅通, 目标/背景真实轮廓双高阻断 → mask边界
        // 收敛到真实轮廓
        {
          auto sobelMag = [&](int x, int y) -> float {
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
            return std::sqrt(gx * gx + gy * gy);
          };
          const float growTol2 = 64.0f;      // 相邻色差跳变阈值 (8²)
          const float edgeMag = 100.0f;      // 强图像边缘阻断阈值
          std::vector<uint8_t> vis((size_t)W * H, 0);
          std::vector<int> queue;
          queue.reserve((size_t)(W * H) / 4 + 16);
          // 种子队列: 现有fg边界的非bg宽松邻像素
          for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
              size_t i = (size_t)y * W + x;
              if (!mask[i])
                continue;
              const int nb[4][2] = {{x + 1, y}, {x - 1, y},
                                    {x, y + 1}, {x, y - 1}};
              for (auto &nn : nb) {
                int nx = nn[0], ny = nn[1];
                if (nx < 0 || nx >= W || ny < 0 || ny >= H)
                  continue;
                size_t j = (size_t)ny * W + nx;
                if (vis[j] || mask[j])
                  continue;
                if (yccDist2(j, bgY, bgCb, bgCr) <= bgTol2)
                  continue; // 背景色 → 永不并入
                if (distFg[j] > G)
                  continue; // 种子区G邻域语义总闸
                vis[j] = 1;
                queue.push_back((int)j);
              }
            }
          size_t head = 0;
          while (head < queue.size()) {
            int ci = queue[head++];
            size_t i = (size_t)ci;
            mask[i] = 255;
            float cy = grayMap[i], cb = cbMap[i], cr = crMap[i];
            int x = ci % W, y = ci / W;
            const int nb[4][2] = {{x + 1, y}, {x - 1, y},
                                  {x, y + 1}, {x, y - 1}};
            for (auto &nn : nb) {
              int nx = nn[0], ny = nn[1];
              if (nx < 0 || nx >= W || ny < 0 || ny >= H)
                continue;
              size_t j = (size_t)ny * W + nx;
              if (vis[j] || mask[j])
                continue;
              if (yccDist2(j, bgY, bgCb, bgCr) <= bgTol2)
                continue;
              if (distFg[j] > G)
                continue;
              if (yccDist2(j, cy, cb, cr) > growTol2)
                continue; // 与邻接已并入像素颜色跳变 → 阻断
              if (sobelMag(nx, ny) > edgeMag)
                continue; // 强图像边缘=真实轮廓 → 不跨
              vis[j] = 1;
              queue.push_back((int)j);
            }
          }
        }
#endif
        // 连通性过滤: 目标=与种子空间连通的区域 — 排除远处与线框无关的
        // 非背景噪声块(白浪花/漂浮物等, 远端噪声块并入根因)
        {
          std::vector<uint8_t> conn((size_t)W * H, 0);
          std::vector<uint8_t> vis((size_t)W * H, 0);
          std::vector<std::pair<int, int>> queue;
          queue.reserve((size_t)(W * H) / 4 + 16);
          size_t head = 0;
          queue.push_back({seedX, seedY});
          vis[(size_t)seedY * W + seedX] = 1;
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
              if (mask[(size_t)ny * W + nx]) {
                vis[(size_t)ny * W + nx] = 1;
                queue.push_back({nx, ny});
              }
            }
          }
          mask = std::move(conn);
        }
        {
          int mm = 0;
          for (int i = 0; i < W * H; i++)
            if (mask[i])
              mm++;
          fprintf(stderr,
                  "[3b] bgUsable=%d bgStrong=%d seedLocal=%d mask=%d bg=(%.0f,%.0f,%.0f)\n",
                  bgUsable ? 1 : 0, bgStrong ? 1 : 0, seedLocal ? 1 : 0, mm,
                  bgR, bgG, bgB);
        }
      }
  }

  if (g_contourFitDebugHook)
    g_contourFitDebugHook(1, mask.data(), W, H);

  // ---- 3c. 框内主类校验 (多目标混合框选, 通用非过拟合) ------
  // 线框内是"目标+背景"混合(多棵树+草地间隙/卵石+水+草)时, 单种子flood
  // fill的种子可能落在背景类上 → fgMask只占框内少数且与用户意图不符。
  // fg∩inside < inside的25% → 触发双类分割: 线框内像素2-means(YCbCr,
  // 亮度主轴初始化)聚类; 目标类=框内占比-框外占比最大者(框内显著存在、
  // 框外稀少 = 用户框住的目标); mask=目标类(框内+全图)重构+连通过滤。
  // (fg>75%对称触发已撤销: 目标占框内比例过高时误触发2-means分裂,
  //  亮银腹部被并入白底类 → mask=鱼体上部带, 轮廓退化成内部斜切形 —
  //  grasses多目标场景该分支也未达成目的, 维持已知限制tol64可用)
  {
    int inCnt = 0, fgIn = 0;
    for (int i = 0; i < W * H; i++)
      if (inside[i]) {
        inCnt++;
        if (mask[i])
          fgIn++;
      }
    if (inCnt > 0 && fgIn * 100 < inCnt * 25) {
      // 触发条件(保守, 视觉验证: 50%阈值会破坏fg占40-90%的正常
      // 场景): fg只占框内<25% = 种子明显落在少数派背景类才重度干预
      // 线框内像素采样(步进2px)
      std::vector<size_t> idx;
      for (int y = 0; y < H; y += 2)
        for (int x = 0; x < W; x += 2)
          if (inside[(size_t)y * W + x])
            idx.push_back((size_t)y * W + x);
      if ((int)idx.size() >= 64) {
        // 初始中心: 框内亮度四分位 (稳定主轴初始化)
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
          // 目标类判定: 框内占比 - 框外占比 (差大者=用户框住的目标)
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
          // 固定容差会因类离散度>用户容差而几乎空集) — 全图目标类像素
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
          // 连通过滤: 从框内目标类像素BFS(种子可能已不属于新目标类)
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

  if (g_contourFitDebugHook)
    g_contourFitDebugHook(2, mask.data(), W, H);

  // ---- 3d. 目标范围约束: mask ∩= 线框G邻域 ("线框附近匹配"语义总闸) ----
  // 目标类像素若在线框外远处(同类相邻树冠/延伸物), 超出G不纳入吸附目标,
  // 防止红线伸出用户框选范围 (框外同类延伸)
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
    auto distIn = chamfer(inside, true); // 全图像素到线框内区的距离
    for (int i = 0; i < W * H; i++)
      if (mask[i] && distIn[i] > G2)
        mask[i] = 0;
  }

  if (g_contourFitDebugHook)
    g_contourFitDebugHook(3, mask.data(), W, H);

  // ---- 3e. 形态学开运算(r=2px): 去叶簇级孤立毛刺, 保持主轮廓形状 ------
  {
    const float rOpen = 2.0f;
    auto distIn2 = chamfer(mask, false); // 前景到背景距离
    std::vector<uint8_t> ero((size_t)W * H, 0);
    for (int i = 0; i < W * H; i++)
      if (mask[i] && distIn2[i] >= rOpen)
        ero[i] = 255;
    auto distEro = chamfer(ero, true); // 腐蚀图外像素到腐蚀图的距离
    for (int i = 0; i < W * H; i++) {
      if (ero[i])
        continue; // 腐蚀核保留
      mask[i] = (distEro[i] <= rOpen) ? 255 : 0; // 邻近回膨胀, 其余清除
    }
  }

  if (g_contourFitDebugHook)
    g_contourFitDebugHook(4, mask.data(), W, H);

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
      return false; // 空mask(种子自身必在, 纯保险)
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

  if (g_contourFitDebugHook)
    g_contourFitDebugHook(5, mask.data(), W, H);

  // ---- 5. 二值化 (≥128=0.5等值线: 高斯模糊的0.5等值线保持原边界位置,
  //      羽化只平滑不位移; >64会外移边界破坏吸附精度) ----------------------
  for (auto &v : mask)
    v = v >= 128 ? 255 : 0;
  if (g_contourFitDebugHook)
    g_contourFitDebugHook(6, mask.data(), W, H);

  // ---- 6. 缩放: 已由 8e 轮廓平行偏移实现 (#8193 收缩/扩张语义) --------
  // 旧实现(mask距离场腐蚀/膨胀=中心扩散)语义错误: mask≠线框时腐蚀产生
  // 内部碎片、膨胀过冲图框, 且线框失去意义。现吸附始终以原样mask进行
  // (scale=0.5语义), 得到真实轮廓后再按 scale 沿法线平行内缩/外扩 —
  // 线框定义轮廓形状, scale 定义从该轮廓向内/向外的偏移量。
  float k = (params.scale - 0.5f) * 2.0f;
  (void)k;

  if (g_contourFitDebugHook)
    g_contourFitDebugHook(7, mask.data(), W, H);

  // ---- 7. 参考路径: 线框沿弧长~2px等距密集采样 ------------------------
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
    int target = std::clamp((int)(perim / 2.0f), 256, 16384);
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
    // 线框bbox对角线 → 法线搜索半径 R (0.15×对角线, 4~300px)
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
  // 搜索半径: 基础=线框bbox对角线×0.15; 缩放滑块会移动mask边界
  // (腐蚀/膨胀最多±imgDiag), 故按缩放位移量扩展, 保证放大/缩小到极限仍可吸附
  float scaleSpan = std::fabs(params.scale - 0.5f) * 2.0f *
                    std::sqrt((float)W * W + (float)H * H);
  int R = (int)std::clamp(diagR * 0.15f + scaleSpan, 4.0f, 4096.0f);
  // 主动放大(scale>0.5)时图像边框=合法mask边界(全图语义);
  // 原样/缩小时图框不算目标边界(防止无关联匹配吸到图框)
  bool allowImageEdge = params.scale > 0.501f;

  // ---- 8. 最近边界点吸附: mask边界像素全提取+空间网格, 每个线框采样点
  //      吸附到R内最近边界点 — 完整跟随凹形细节(凹形细节, 凹形跟随根因:
  //      旧"法线首个跳变"会跨凹口直线连到对侧), 无交替跳变噪声 ------------
  int n = (int)path.size();
  std::vector<ImVec2> fitted(n);
  std::vector<bool> snapped(n, false);
  int snapCount = 0;
  {
    // 8.1 边界像素提取: mask前景且4邻域含背景(或触及图像边缘)
    // 8.1a 洞边界排除 (#8211 套环乱线根治): 非mask连通块中不含图缘者
    // = 被mask包围的背景洞(海水亮斑等), 洞的环状边界吸上线框点产生
    // 套环乱线 — 洞边界像素不作为吸附候选(仅外轮廓边界有效)
    std::vector<uint8_t> holeB((size_t)W * H, 0);
    {
      std::vector<uint8_t> outsideReach((size_t)W * H, 0);
      std::vector<int> q0;
      for (int x = 0; x < W; x++) {
        if (!mask[(size_t)x]) {
          outsideReach[x] = 1;
          q0.push_back(x);
        }
        size_t b = (size_t)(H - 1) * W + x;
        if (!mask[b] && !outsideReach[b]) {
          outsideReach[b] = 1;
          q0.push_back((int)b);
        }
      }
      for (int y = 0; y < H; y++) {
        size_t l = (size_t)y * W, r = (size_t)y * W + W - 1;
        if (!mask[l] && !outsideReach[l]) {
          outsideReach[l] = 1;
          q0.push_back((int)l);
        }
        if (!mask[r] && !outsideReach[r]) {
          outsideReach[r] = 1;
          q0.push_back((int)r);
        }
      }
      size_t h0 = 0;
      while (h0 < q0.size()) {
        int c = q0[h0++];
        int cx = c % W, cy = c / W;
        const int nb[4][2] = {{cx + 1, cy}, {cx - 1, cy},
                              {cx, cy + 1}, {cx, cy - 1}};
        for (auto &nn : nb) {
          int nx = nn[0], ny = nn[1];
          if (nx < 0 || nx >= W || ny < 0 || ny >= H)
            continue;
          size_t ni = (size_t)ny * W + nx;
          if (outsideReach[ni] || mask[ni])
            continue;
          outsideReach[ni] = 1;
          q0.push_back(ni);
        }
      }
      for (int y = 1; y < H - 1; y++)
        for (int x = 1; x < W - 1; x++) {
          size_t i = (size_t)y * W + x;
          if (!mask[i])
            continue;
          const int nb[4][2] = {{x + 1, y}, {x - 1, y},
                                {x, y + 1}, {x, y - 1}};
          for (auto &nn : nb) {
            int nx = nn[0], ny = nn[1];
            size_t ni = (size_t)ny * W + nx;
            if (!mask[ni] && !outsideReach[ni])
              holeB[i] = 1; // 邻接洞 → 洞边界
          }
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
          continue; // 洞边界 → 不作为吸附候选
        bool edge = x == 0 || x == W - 1 || y == 0 || y == H - 1 ||
                    !mask[i - 1] || !mask[i + 1] || !mask[i - W] ||
                    !mask[i + W];
        if (edge)
          bpts.push_back(ImVec2((float)x, (float)y));
      }
    if (bpts.empty())
      return false;
    // 8.2 空间网格 (cell=32px)
    const int CELL = 32;
    int gw = (W + CELL - 1) / CELL, gh = (H + CELL - 1) / CELL;
    std::vector<std::vector<int>> grid((size_t)gw * gh);
    for (int k = 0; k < (int)bpts.size(); k++) {
      int gx = std::clamp((int)bpts[k].x / CELL, 0, gw - 1);
      int gy = std::clamp((int)bpts[k].y / CELL, 0, gh - 1);
      grid[(size_t)gy * gw + gx].push_back(k);
    }
    // 8.3 逐线框采样点: R邻域候选边界点按距离排序, 首个通过梯度验证者吸附。
    //     梯度验证(通用): 真实轮廓必伴颜色落差, 排除fg渐变截止假边界;
    //     阈值与容差联动(低对比差5+小容差2=用户要求尊重弱边界, clamp 3~6);
    //     采样距离随羽化自适应(过渡带加宽2σ需跨带);
    //     缩放(scale≠0.5)时边界是人工的, 跳过验证(否则系统性误拒)
    // 吸附始终使用原样mask(scale=0.5语义): 缩放由 8e 轮廓平行偏移实现,
    // 吸附阶段不再区分缩放(旧 scaleSkipGrad 跳过验证会吸入缩放mask的
    // 人工边界) — 得到高质量 def 轮廓后再整体偏移
    bool scaleSkipGrad = false;
    float vd = 3.0f + feather;
    float gThr = std::clamp(params.tolerance / 4.0f, 3.0f, 6.0f);
    std::vector<std::pair<float, int>> cand;
    // 吸附连续性传播 (远跳乱线根治): 真实轮廓上相邻采样点的吸附
    // 目标沿轮廓连续移动(≈采样速度); 跳到远处无关强边缘(无关强边缘)
    // 的候选与上一吸附目标相距远超采样间隔 → 拒绝。gap越大允许跳越远。
    int lastIdx = -1;          // 前一个成功吸附的采样点序号
    ImVec2 lastQ(0, 0);        // 其吸附目标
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
      // A. Sobel法线边缘搜索 (前置计算: 强真实边缘可抢占mask候选)
      //    三重条件: 幅值+法线对齐+跨边缘对比 (原#1695边缘强度),
      //    score = 幅值×对齐度×指数距离衰减
      float sobScore = 0, sobOff = 0;
      if (tlen >= 1e-6f) {
        const float minGrad = 10.0f; // Sobel幅值阈值 (原#1695默认边缘强度)
        // 跨边缘对比阈值: 仅极低容差(tol<8, 用户明确要求尊重低对比边界,
        // #8193 tol-small 低对比圆差5)时放低到3, 其余保持10 — 真实照片
        // 中等容差(16)下放低会吸附大量弱噪声边缘形成乱线
        const float diffThr = params.tolerance < 8.0f ? 3.0f : 10.0f;
        const float edgeSpan = 4.0f; // 跨边缘采样距离(法向内外)
        for (int off = 1; off <= R && sobScore == 0; off++) {
          for (int s = 0; s < 2 && sobScore == 0; s++) {
            float o = s ? -(float)off : (float)off;
            float fx = p.x + nx * o, fy = p.y + ny * o;
            int sx = (int)(fx + 0.5f), sy = (int)(fy + 0.5f);
            if (sx < 2 || sx >= W - 2 || sy < 2 || sy >= H - 2)
              continue;
            float g00 = gray(sx - 1, sy - 1), g10 = gray(sx, sy - 1),
                  g20 = gray(sx + 1, sy - 1);
            float g01 = gray(sx - 1, sy), g21 = gray(sx + 1, sy);
            float g02 = gray(sx - 1, sy + 1), g12 = gray(sx, sy + 1),
                  g22 = gray(sx + 1, sy + 1);
            float gxv = (g20 + 2 * g21 + g22) - (g00 + 2 * g01 + g02);
            float gyv = (g02 + 2 * g12 + g22) - (g00 + 2 * g10 + g20);
            float mag = std::sqrt(gxv * gxv + gyv * gyv);
            if (mag < minGrad)
              continue;
            // 边缘法线(梯度方向)与吸附法线对齐(排除沿轮廓的纹理)
            float gmagInv = 1.0f / std::max(mag, 1e-6f);
            float align = std::fabs(gxv * nx + gyv * ny) * gmagInv;
            if (align < 0.707f)
              continue;
            // 跨边缘对比(法向内外edgeSpan处, 排除细纹理线)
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
        std::sort(cand.begin(), cand.end());
        for (auto &c : cand) {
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
                          // 12px/采样点: 凹口/尖角转折处相邻点目标
                          // 移动6-8px 合法通过(凹口转折误拒根因=6过严);
                          // 远跳乱线(>40px/点)仍被卡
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
      // C. 决策: Sobel强真实边缘抢占mask候选 (同色系场景根因: mask
      //    色分割在同色系图(目标vs背景)边界失真, 弱色变边界抢占吸附形成
      //    锯齿/尖刺; 真实轮廓必伴强图像边缘, score>=0.30 且不远于
      //    mask候选时优先 — 强边缘凸出区恢复精确贴合)。
      //    scale≠0.5 时mask边界是人工缩放边界(无图像边缘支撑), 抢占
      //    会把缩放匹配拉回原图边缘破坏缩放语义 — 仅 scale=0.5 启用
      bool snappedNow = maskSnap;
      // bgStrong只禁"抢占"(mask候选可信时不被Sobel覆盖), mask候选缺位
      // 时的Sobel回退始终允许(低对比合成圆兜底)
      if (!scaleSkipGrad && sobScore > 0 && (!bgStrong || !maskSnap)) {
        ImVec2 sq(p.x + nx * sobOff, p.y + ny * sobOff);
        bool jumpOk = true;
        if (lastIdx >= 0) {
          float jx = sq.x - lastQ.x, jy = sq.y - lastQ.y;
          if (std::sqrt(jx * jx + jy * jy) > 6.0f * (float)(i - lastIdx))
            jumpOk = false; // 与上一吸附目标跳变过大 → 拒
        }
        // 抢占点必须邻近mask边界: 真实轮廓=mask边界, mask内部纹理边缘
        // (两侧皆前景, 如目标内部斑纹)的强梯度不允许抢占 — 内部纹理区
        // 乱线根因(场景)
        if (jumpOk) {
          int sxi = std::clamp((int)(sq.x + 0.5f), 1, W - 2);
          int syi = std::clamp((int)(sq.y + 0.5f), 1, H - 2);
          for (int dyy = -1; dyy <= 1 && jumpOk; dyy++)
            for (int dxx = -1; dxx <= 1 && jumpOk; dxx++)
              if (!mask[(size_t)(syi + dyy) * W + sxi + dxx])
                jumpOk = false; // 3x3存在背景=邻近边界才允许
        }
        if (jumpOk) {
          if (maskSnap) {
            float dcx = fitted[i].x - p.x, dcy = fitted[i].y - p.y;
            float dc = std::sqrt(dcx * dcx + dcy * dcy);
            float ds = std::fabs(sobOff);
            if (sobScore >= 0.25f && ds <= dc * 2.5f + 12.0f) {
              fitted[i] = sq;
              // 抢占点不更新连续性参考(lastQ): 抢占=低置信修正,
              // 其位置进入参考链会污染后续跳变检查(内部纹理边缘误抢占乱线)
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

  if (g_contourFitDebugHook && snapped.size() == (size_t)n) {
    // step8: 吸附后的轮廓叠加可视化 (红线=吸附点, 灰底=mask)
    static thread_local std::vector<uint8_t> dbg8;
    dbg8.assign((size_t)W * H * 4, 0);
    for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
        size_t i = (size_t)y * W + x;
        uint8_t v = mask[i] ? 255 : 40;
        dbg8[i * 4] = v;
        dbg8[i * 4 + 1] = v;
        dbg8[i * 4 + 2] = v;
        dbg8[i * 4 + 3] = 255;
      }
    for (int i = 0; i < n; i++)
      if (snapped[i]) {
        int x = std::clamp((int)(fitted[i].x + 0.5f), 0, W - 1);
        int y = std::clamp((int)(fitted[i].y + 0.5f), 0, H - 1);
        size_t o = ((size_t)y * W + x) * 4;
        dbg8[o] = 255;
        dbg8[o + 1] = 0;
        dbg8[o + 2] = 0;
      }
    g_contourFitDebugHook(8, dbg8.data(), W, H);
  }


  // 成功判定: ≥40%采样点吸附到边界 — 保证与原始线框强关联
  if (snapCount < n * 40 / 100) {
    fprintf(stderr,
            "[fit-reject] A40%% snap=%d/%d tol=%.1f scale=%.2f feather=%.1f\n",
            snapCount, n, params.tolerance, params.scale, params.feather);
    return false; // 线框附近无匹配边界(容差过大扩散全图/区域远离线框等)
  }
  if (snapRatio)
    *snapRatio = (float)snapCount / (float)n;

  // ---- 8b. 位移连续性: 剔除离群吸附点 (位移>3×中位数的点回退为未吸附,
  //     由后续插值补齐) — 防个别点跳到远处无关边界形成毛刺 ----------------
  {
    // 反向连续性复查 (起步段乱线根治): 正向传播从 path[0] 起步,
    // 起点无参考可自由吸附 — 若起点落在纹理/无关边界密集区(密集纹理区)
    // 起步段乱线且污染后续参考。从末端反向再传播一遍, 与反向参考跳变
    // 超限的吸附取消 → 插值补齐, 起步乱线收敛为平滑过渡
    // [诊断: 22:00 主体带轮廓未随3c撤销恢复 — 禁用反向复查定位]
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
            continue; // 取消后不更新反向参考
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
    // 方向反转检测: 相邻吸附点位移方向夹角>90°(点积<0)且吸附目标相距
    // 远(>12px=交替跳跃两段边界) = 锯齿特征, 回退位移较小者由插值补齐。
    // 真实轮廓(凹口/鳍尖)相邻点位移方向虽可能反向但目标紧邻(<12px)不受
    // 影响 (锯齿乱线根因)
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
    // 剔除后重新判定
    if (snapCount < n * 40 / 100) {
      fprintf(stderr, "[fit-reject] B8b snap=%d/%d tol=%.1f scale=%.2f\n",
              snapCount, n, params.tolerance, params.scale);
      return false;
    }
  }

  // ---- 8c. 未吸附段: 沿mask边界BFS行走补齐 (凸起/凹陷插值根治) ----
  // 直线插值把两锚点间的凸起(胸鳍)/凹陷(嘴叉/尾叉)直接抛弃 — 目标凸出区
  // red=0、嘴部被斜切实证。改为: 边界图BFS最短路 A→B, 路径天然包含全部
  // 凹凸细节(鳍尖/凹口); 路径长>2.5×直线距离+24(绕远/异侧)退回直线。
  {
    // 8c.0 mask边界像素图
    std::vector<uint8_t> bmap((size_t)W * H, 0);
    for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
        size_t i = (size_t)y * W + x;
        if (!mask[i])
          continue;
        if (x == 0 || x == W - 1 || y == 0 || y == H - 1 ||
            !mask[i - 1] || !mask[i + 1] || !mask[i - W] || !mask[i + W])
          bmap[i] = 1;
      }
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
          std::vector<int> par((size_t)W * H, -1);
          std::vector<int> q;
          q.reserve(1 << 16);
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

  // ---- 8d. 未覆盖mask边界段回收 (凸出物漏/凹陷斜切结构性根治) ------
  // 最近吸附语义对"线框远端凸出物"失效: 线框弧距凸出物远, 底部线框
  // 点全部贴腹缘(最近边界), 凸出物轮廓段未被轮廓覆盖 → 直线切过凸出物。
  // 检测: 距已生成轮廓>15px的连续mask边界段(像素长>25, 两端距轮廓≤18px)
  // = 凸出物/凹陷轮廓, 按轮廓序插入fitted — 凸起/凹陷全部回收。
  {
    std::vector<uint8_t> bmap((size_t)W * H, 0);
    for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
        size_t i = (size_t)y * W + x;
        if (!mask[i])
          continue;
        if (x == 0 || x == W - 1 || y == 0 || y == H - 1 ||
            !mask[i - 1] || !mask[i + 1] || !mask[i - W] || !mask[i + W])
          bmap[i] = 1;
      }
    const float covR = 8.0f; // 覆盖半径: 仅排除紧贴轮廓的边界(8px内),
                             // 更远的边界段(鳍/嘴凸出物 15-40px)保留回收
                             // (15px会把胸鳍段误标covered→segs=0)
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
    {
      int bcnt = 0, ccnt = 0, pb = 0, pc = 0;
      for (int y = 225; y < 280; y++)
        for (int x = 370; x < 450; x++) {
          size_t i = (size_t)y * W + x;
          if (bmap[i]) {
            bcnt++;
            if (!covered[i])
              pb++;
          }
          if (covered[i])
            ccnt++;
        }
      fprintf(stderr, "[8d2] bmap=%d covered=%d pect_bmap=%d pect_uncovered=%d\n",
              bcnt, ccnt, pb, pc);
    }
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
        continue; // 段两端须接近轮廓(挂点存在)才回收
      // 凸出深度过滤: 段内点到两端挂点连线的最大垂距>18px = 真凸出物
      // (鳍/凹部); 贴轮廓的平直碎段(深度浅, 如羽化边缘碎片)排除 —
      // 否则插入后与主轮廓形成孤立小环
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
          continue; // 平直贴轮廓碎段 → 不回收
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
    fprintf(stderr, "[8d] segs=%zu insList=%zu", segs.size(), insList.size());
    for (auto &seg : segs) {
      int mnx = W, mny = H, mxx = 0, myy = 0;
      for (int c : seg) {
        int xx = c % W, yy = c / W;
        mnx = std::min(mnx, xx);
        mxx = std::max(mxx, xx);
        mny = std::min(mny, yy);
        myy = std::max(myy, yy);
      }
      fprintf(stderr, " seg[%d..%d,%d..%d]n%d", mnx, mxx, mny, myy,
              (int)seg.size());
    }
    for (auto &ins : insList)
      fprintf(stderr, " at=%d pts=%zu", ins.at, ins.pts.size());
    fprintf(stderr, "\n");
    for (auto &ins : insList) {
      fitted.insert(fitted.begin() + ins.at, ins.pts.begin(), ins.pts.end());
      n = (int)fitted.size();
    }
  }

  // ---- 8e. 缩放轮廓平行偏移 (#8193 从线框处收缩/扩张匹配轮廓) ----------
  // scale=0.5 原样匹配; scale<0.5 轮廓从匹配结果沿法线向内平行收缩;
  // scale>0.5 向外平行扩张。偏移量 = (scale-0.5)×2 × 线框对角×0.3。
  // 线框定义轮廓形状(吸附基准), scale 定义从该轮廓向内/向外的偏移量 —
  // 线框始终有意义(替代旧中心扩散式 mask 腐蚀/膨胀)
  if (std::fabs(params.scale - 0.5f) > 0.001f) {
    float px0 = 1e9f, py0 = 1e9f, px1 = -1e9f, py1 = -1e9f;
    for (auto &p2 : poly) {
      px0 = std::min(px0, p2.x);
      px1 = std::max(px1, p2.x);
      py0 = std::min(py0, p2.y);
      py1 = std::max(py1, p2.y);
    }
    float diagPoly = std::sqrt((px1 - px0) * (px1 - px0) +
                               (py1 - py0) * (py1 - py0));
    float offset = (params.scale - 0.5f) * 2.0f * diagPoly * 0.3f;
    // 有向面积定法线内外方向(屏幕坐标y向下): 保证 offset>0 = 向外扩张
    double area2 = 0;
    for (int i = 0; i < n; i++) {
      int j = (i + 1) % n;
      area2 += (double)fitted[i].x * fitted[j].y -
               (double)fitted[j].x * fitted[i].y;
    }
    float outward = area2 > 0 ? -1.0f : 1.0f;
    // 偏移基准 = 强平滑副本(3点窗×6轮): 吸附高频锯齿被法线偏移天然
    // 放大(梳齿状), 外扩/内缩罩轮廓无需嘴部级细节, 先滤高频再偏移;
    // def 主轮廓(fitted)不受影响, scale=0.5 时本块整体跳过
    std::vector<ImVec2> base = fitted;
    for (int r = 0; r < 6; r++) {
      std::vector<ImVec2> sm(n);
      for (int i = 0; i < n; i++) {
        ImVec2 &pa = base[(i + n - 1) % n];
        ImVec2 &pb2 = base[i];
        ImVec2 &pc = base[(i + 1) % n];
        sm[i] = ImVec2((pa.x + 2 * pb2.x + pc.x) * 0.25f,
                       (pa.y + 2 * pb2.y + pc.y) * 0.25f);
      }
      base = std::move(sm);
    }
    std::vector<ImVec2> off(n);
    for (int i = 0; i < n; i++) {
      // 平均切线 (±3点): 平滑法线场, 防止吸附锯齿被法线偏移放大
      ImVec2 &pa = base[(i + n - 3) % n];
      ImVec2 &pb = base[(i + 3) % n];
      float tx = pb.x - pa.x, ty = pb.y - pa.y;
      float tl = std::sqrt(tx * tx + ty * ty);
      float nx = 0, ny = 0;
      if (tl >= 1e-6f) {
        nx = -ty / tl;
        ny = tx / tl;
      }
      off[i] = ImVec2(base[i].x + nx * offset * outward,
                      base[i].y + ny * offset * outward);
    }
    fitted = std::move(off);
  }

  // ---- 8f. 轮廓自交环清理: (实现已撤销 — 环绕复制删除逻辑有bug破坏
  // 轮廓致 real-photos 8/21; 套环问题待以"路径分解+非环主弧保留"方式
  // 重做) ----------------------------------------------------------------

  // ---- 9. 平滑 (3点滑动窗口, 两轮) — 消除锯齿, 保留细节凹凸 ------------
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

  // ---- 10. RDP简化 (粒度=epsilon; 闭合路径拆两段开放路径) --------------
  int i0 = 0, i1 = 0;
  float bestD2 = -1;
  for (int a = 0; a < n; a++)
    for (int b = a + 1; b < n; b++) {
      float dx = fitted[a].x - fitted[b].x;
      float dy = fitted[a].y - fitted[b].y;
      float d2 = dx * dx + dy * dy;
      if (d2 > bestD2) {
        bestD2 = d2;
        i0 = a;
        i1 = b;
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
  float eps = std::clamp(params.precision, 0.1f, 3.0f);
  std::vector<ImVec2> anchors = collectAnchors(eps);

  // ---- 11a. 相邻重复点去除 (禁止无意义重复控制点) ---------------------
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
  // ---- 11b. 长直边细分: 防Catmull-Rom把直线边圆角化 -------------------
  {
    float perim2 = 0;
    int na = (int)anchors.size();
    for (int i = 0; i < na; i++) {
      ImVec2 &a = anchors[i];
      ImVec2 &b = anchors[(i + 1) % na];
      perim2 += std::sqrt((b.x - a.x) * (b.x - a.x) +
                          (b.y - a.y) * (b.y - a.y));
    }
    float maxGap = std::clamp(perim2 * 0.04f, 8.0f, 48.0f);
    std::vector<ImVec2> subdiv;
    subdiv.reserve(anchors.size() * 2);
    for (int i = 0; i < na; i++) {
      ImVec2 a = anchors[i];
      ImVec2 b = anchors[(i + 1) % na];
      subdiv.push_back(a);
      float len = std::sqrt((b.x - a.x) * (b.x - a.x) +
                            (b.y - a.y) * (b.y - a.y));
      if (len > maxGap) {
        int kk = (int)(len / maxGap); // 中间插入kk-1个点
        for (int m = 1; m < kk; m++) {
          float t = (float)m / kk;
          subdiv.push_back(ImVec2(a.x + (b.x - a.x) * t,
                                  a.y + (b.y - a.y) * t));
        }
      }
    }
    if (subdiv.size() >= 3)
      anchors = std::move(subdiv);
  }
  // ---- 11c. 限制最大锚点数: 超过时均匀下采样 --------------------------
  if (anchors.size() > 192) {
    std::vector<ImVec2> ds;
    size_t step = anchors.size() / 128 + 1;
    for (size_t i = 0; i < anchors.size(); i += step)
      ds.push_back(anchors[i]);
    anchors = std::move(ds);
  }
  if (anchors.size() < 3)
    return false;

  // ---- 12. 像素坐标 → 归一化 + 边界clamp ------------------------------
  for (auto &a : anchors) {
    a.x = std::clamp(a.x / W, 0.0f, 1.0f);
    a.y = std::clamp(a.y / H, 0.0f, 1.0f);
  }

  // ---- 13. 输出: 替换锚点 (保留 inverted/physics/objectKind; 矩形→曲线) ---
  outCurve = inCurve; // 继承所有属性
  outCurve.anchors = std::move(anchors);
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
// 直线检测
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

  // 1. 弧长均匀重采样 (开放路径, 不闭合)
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

  // 2. 开放Catmull-Rom插值 (端点钳位)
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
  // 计算每个点到弦的最大垂直距离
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
    cs.ratio = 1e10f; // 近似直线 → 极大比值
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
  // 弧线→椭圆: 弧线近似为椭圆的半周线
  // 核心原则: 起点终点连线(弦)作为椭圆的一条直径
  // 半轴a(沿弦方向)=弦长/2, 半轴b(垂直弦方向)=最大弦高
  // 在屏幕坐标下计算几何, 避免归一化坐标的宽高比扭曲
  if (screenPoints.size() < 3)
    return {};

  ImVec2 chordStart = screenPoints.front();
  ImVec2 chordEnd = screenPoints.back();

  // 弦方向(屏幕坐标)
  float dx = chordEnd.x - chordStart.x;
  float dy = chordEnd.y - chordStart.y;
  float chordLen = sqrtf(dx * dx + dy * dy);
  if (chordLen < 1e-6f)
    return {};

  // 弦单位方向 u 和垂直方向 p
  float ux = dx / chordLen;
  float uy = dy / chordLen;
  float px = -uy;
  float py = ux;

  // 椭圆中心 = 弦中点
  float cx = (chordStart.x + chordEnd.x) * 0.5f;
  float cy = (chordStart.y + chordEnd.y) * 0.5f;

  // 半轴a = 弦长/2 (沿弦方向) = 直径的一半
  float a = chordLen * 0.5f;

  // 半轴b = 最大弦高 (所有点到弦的最大垂直距离, 屏幕坐标)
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
  // 局部坐标系: x轴=弦方向(u), y轴=垂直方向(p)
  std::vector<ImVec2> anchors;
  anchors.reserve(numAnchors);
  for (int i = 0; i < numAnchors; i++) {
    float t = (float)i / (float)numAnchors * 2.0f * 3.14159265358979f;
    float lx = a * cosf(t); // 沿弦方向
    float ly = b * sinf(t); // 沿垂直方向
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

// Centripetal Catmull-Rom (alpha=0.5, 非均匀Hermite形式, #1708):
// 切线 m=(对侧弦)/(节点距和), 均匀节点时与uniform CR一致。
// 数学性质: 任意非均匀锚点分布下无 cusp/loop/过冲自交 (Yuksel et al. 2011)
// — 根治布尔结果锚点密度悬殊导致的"来回弯折重叠线"。
// 插值性显然: t=0 → p1, t=1 → p2。
ImVec2 catmullRomCentripetal(const ImVec2 &p0, const ImVec2 &p1,
                             const ImVec2 &p2, const ImVec2 &p3, float t) {
  auto dist = [](const ImVec2 &a, const ImVec2 &b) {
    float dx = b.x - a.x, dy = b.y - a.y;
    return std::sqrt(dx * dx + dy * dy);
  };
  float dt0 = dist(p0, p1), dt1 = dist(p1, p2), dt2 = dist(p2, p3);
  if (dt0 < 1e-9f)
    dt0 = 1e-9f; // 重合点退化保护(数学上不发生, 防御浮点)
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
  // #1708: 矩形不再走直线多边形(禁折线) — isRect的旧式4角输入升级为
  // 每直角4控制点的贝塞尔结构后统一 Catmull-Rom 采样(直边/直角零偏差)
  std::vector<ImVec2> upgraded;
  if (isRect && anchors.size() == 4)
    upgraded = rectCornerBezierAnchors(anchors);
  const std::vector<ImVec2> &pts = upgraded.empty() ? anchors : upgraded;

  std::vector<ImVec2> points;
  int n = (int)pts.size();
  if (n < 3 || segmentsPerArc < 1)
    return points;

  // r29h: 非4角 isRect 多边形 → 直线采样 (与 sampleClosedCurveInto 的
  //   r29f 语义对齐: "用户看到的线框 = 实际 mask 边界") — CR 平滑在锐角
  //   顶点切线过冲 (实测: 草框右边界锚点 x=0.99, CR 外冲到 ~0.9995) →
  //   mask 光栅化边界比显示框线宽 ~1.5%UV, GPU 草链沿过冲带生长出显示
  //   框 (34条出框草线根因; bezCheck 同源 mask 全过 = 校验盲区)。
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
  // #1708: 同上 — isRect 4角输入升级16点直角贝塞尔后统一 CR 采样(禁折线)
  std::vector<ImVec2> upgraded;
  if (isRect && anchors.size() == 4)
    upgraded = rectCornerBezierAnchors(anchors);
  const std::vector<ImVec2> &pts = upgraded.empty() ? anchors : upgraded;
  int n = (int)pts.size();
  if (n < 3 || segmentsPerArc < 1)
    return;
  // r29f: 非4角 isRect → 直线多边形采样 — CR 平滑把多边形显示成弧线,
  //   与 mask 栅格化的直线语义不一致 (用户看到的线框≠实际mask边界)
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
                 float grabRadius) {
  if (!g_overlay.visible)
    return;
  const auto &curves = g_overlay.currentCurves();
  if (curves.empty() && !g_overlay.isDrawing)
    return;

  ImU32 handleColor = IM_COL32(255, 255, 255, 220);
  ImU32 hoverColor = IM_COL32(255, 193, 7, 255);
  ImU32 invertedColor = IM_COL32(255, 152, 0, 255); // 橙色 — 反相线框

  // Reused buffer avoids per-curve heap alloc on every ImGui rebuild.
  static std::vector<ImVec2> s_samples;
  static std::vector<ImVec2> s_anchorsScr;

  for (size_t ci = 0; ci < curves.size(); ci++) {
    const auto &curve = curves[ci];
    if (curve.anchors.size() < 3)
      continue;

    ImU32 curveColor = curve.inverted ? invertedColor : objectKindColor(curve.objectKind);
    ImU32 handleBorderColor = curveColor;

    // ★#1706 采样量自适应(顶点爆炸根治): 锚点很多时(实例: 识别草地765锚点)
    //   24段/弧 → 18360采样点 ≈ 74K ImGui顶点, 越过ImGui单draw命令65535顶点
    //   边界触发命令分裂, 分裂后的图元(本曲线控制点/后续曲线/右键画线预览)
    //   全部丢失光栅化 — 即"树林控制点可见而草地控制点消失"的确切根因。
    //   总采样点按≈2048上限反推每弧段数(下限2): 锚点间距本身已数像素级,
    //   2段/弧的Catmull-Rom形状保真足够; 锚点少(≤85)的曲线维持24段原样。
    const int spa = std::min(24, std::max(
        2, 2048 / (int)std::max<size_t>(curve.anchors.size(), 1)));
    sampleClosedCurveInto(curve.anchors, spa, s_samples, curve.isRect);
    for (auto &p : s_samples)
      p = normalizedToScreen(p, centerX, centerY, dispW, dispH, rotationDeg);

    if (s_samples.size() >= 2)
      dl->AddPolyline(s_samples.data(), (int)s_samples.size(), curveColor, 2.0f,
                      ImDrawFlags_Closed);

    // ★#1706 控制点LOD(等弧长间距): 密集锚点(草地765点, 4K平均间距仅7.1px,
    //   小于点直径)逐点绘制会熔成实线=看不到控制点。按累计弧长抽稀:
    //   相邻绘制点屏幕间距≥2.5×点直径, 稀疏曲线不受影响; 悬停/拖拽锚点永远
    //   全尺寸绘制; findNearestAnchor命中检测不受影响(仍全量参与)。
    // 样式保持原样(风主指令): 白色实心核+线框同色描边, 4.5px半径。
    const size_t nAnch = curve.anchors.size();
    s_anchorsScr.resize(nAnch);
    // 先全量写入坐标再使用(静态复用缓冲, 严禁边写边读next旧值)
    for (size_t ai = 0; ai < nAnch; ai++) {
      s_anchorsScr[ai] = normalizedToScreen(curve.anchors[ai], centerX, centerY,
                                            dispW, dispH, rotationDeg);
    }
    const float kMinDotSpacing = 2.5f * 2.0f * 4.5f;
    float distSinceDot = kMinDotSpacing; // 首锚点立即满足绘制条件
    for (size_t ai = 0; ai < nAnch; ai++) {
      if (ai > 0) {
        const ImVec2 &a = s_anchorsScr[ai];
        const ImVec2 &b = s_anchorsScr[ai - 1];
        float dx = b.x - a.x, dy = b.y - a.y;
        distSinceDot += sqrtf(dx * dx + dy * dy);
      }
      bool isActive = ((int)ci == g_overlay.dragCurveIdx &&
                       (int)ai == g_overlay.dragAnchorIdx) ||
                      ((int)ci == g_overlay.hoverCurveIdx &&
                       (int)ai == g_overlay.hoverAnchorIdx);
      if (!isActive && distSinceDot < kMinDotSpacing)
        continue;
      const ImVec2 &p = s_anchorsScr[ai];
      float r = isActive ? grabRadius : 4.5f;
      ImU32 fillColor = isActive ? hoverColor : handleColor;
      dl->AddCircleFilled(p, r, fillColor);
      dl->AddCircle(p, r, handleBorderColor, 0, 2.0f);
      distSinceDot = 0.0f;
    }
  }

  if (g_overlay.isDrawing && g_overlay.drawPoints.size() > 1) {
    // 检测是否处于反相绘制状态: 由input_handler设置的drawInvertMode标志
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

#ifdef FCC_USE_DX11
  // #1694: 树林/草地识别出的物理数据曲线叠加显示 (风主指示:
  //   显示线框时同时显示识别出的 树冠轮廓/树干/柳枝/草叶 物理数据)
  dx11sway::drawPhysicsCurvesOverlay(dl, centerX, centerY, dispW, dispH,
                                     rotationDeg);
#endif
}

bool findNearestAnchor(float mouseX, float mouseY, float centerX, float centerY,
                       float dispW, float dispH, float rotationDeg,
                       float grabRadius, int &outCurveIdx, int &outAnchorIdx) {
  const auto &curves = g_overlay.currentCurves();
  float bestDist2 = grabRadius * grabRadius;
  bool found = false;

  for (size_t ci = 0; ci < curves.size(); ci++) {
    for (size_t ai = 0; ai < curves[ci].anchors.size(); ai++) {
      ImVec2 sp = normalizedToScreen(curves[ci].anchors[ai], centerX, centerY,
                                     dispW, dispH, rotationDeg);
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
// #1702: 线框合并/去重 — Clipper2 多边形布尔运算(精确匹配范围)
//
// 合并(union):  同类型(objectKind+inverted)重叠线框 → 单条曲线
// 去重(difference): 其余线框裁掉与被点线框的重叠部分(被点线框自身不变)
// 流程: 曲线--Catmull-Rom采样(24段/弧,与渲染同源)-->闭合多边形
//       --Clipper布尔-->结果外轮廓--顶点溯源(锚点保序+交点标记)-->锚点环重建
// ============================================================================

namespace {

// 归一化[0,1]坐标 → Clipper整数域缩放(2^20≈1.05e6): 分辨率~9.5e-7,
// 4K图(3840px)上≈3.7e-3px, 远超像素级精度要求
constexpr int64_t kBoolScale = int64_t(1) << 20;
// 归一化²域重叠面积阈值: 1e-8 ≈ 1000px图上0.01px² — 共享边/角点相触不误判
constexpr double kOverlapEpsNorm2 = 1e-8;

using ClipPath = Clipper2Lib::Path64;
using ClipPaths = Clipper2Lib::Paths64;

// 曲线→闭合采样多边形(Clipper整数域); 与渲染同源(24段/弧Catmull-Rom, 矩形直线边)
// ★#1708w 规范化(Normalize): 识别噪声/绘制抖动会使锚点环自交(蝶形打结),
// NonZero填充下自交环有效面积缩水甚至为空(渲染描边看着完整但布尔"隐身"),
// 合并/去重时区域丢失。先对采样多边形Union自身 → 输出有效填充的规范边界
// (可能多条子路径), 后续布尔/面积/重叠判定全部基于规范形状, 不再丢区域。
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
// ★#1708w 强化: 逐边必须轴对齐(水平或垂直) — 旧判定只查"顶点都在bbox边上",
// 正五/六/八边形等凸多边形的每个顶点恰好都是某坐标极值 → 被误判塌缩成
// 轴对齐矩形, 合并后blob细节全丢("合并只剩矩形")。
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
  // 所有点必须位于4条边界边之一上
  for (const auto &pt : path) {
    if (pt.x != minX && pt.x != maxX && pt.y != minY && pt.y != maxY)
      return false;
  }
  // 每条边必须水平或垂直(斜边=非轴对齐多边形, 立即拒绝)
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
// 顶点溯源(Vertex Trace) — #1702b 非重叠区域控制点保持原样:
// 布尔结果轮廓 = 输入轮廓子集 + 新交点。结果顶点逐一溯源:
//   命中原锚点 → 保留精确原坐标(非重叠区域控制点原样)
//   命中普通采样点(Catmull-Rom细分点) → 删除(锚点由原锚点+Catmull-Rom重现)
//   其余 → 新交点 → 保留(重叠边界)
// 结果锚点总数受预算控制: ≤ 3×输入锚点总数(#8109), 见tracedAnchorLoop
// ============================================================================

// 整数域坐标 → 哈希key(坐标非负, [0,2^20])
inline int64_t traceKey(int64_t x, int64_t y) { return (x << 32) | y; }
inline int64_t traceKey(const Clipper2Lib::Point64 &p) {
  return traceKey(p.x, p.y);
}

struct VertexTrace {
  std::unordered_map<int64_t, ImVec2> anchors;     // 原锚点 → 精确原坐标
  std::unordered_set<int64_t> rectAnchors;         // isRect输入锚点(直角规则)
  std::unordered_map<int64_t, ImVec2> baseAnchors; // 去重: base(切割)曲线锚点 →
                                                   // 精确坐标(重叠边界完全复用)
  std::unordered_map<int64_t, float> anchorTurn;   // 锚点key → 原曲线转向cos
                                                   // (弦向, cat0"用户折角原貌"
                                                   // 判据 + 双点化判据用原转向 —
                                                   // bool轮廓邻居被删后斜跨
                                                   // 方向会误判, 必须查原曲线)
  std::unordered_set<int64_t> twinMembers;         // 原曲线重合对成员锚点(#8122)
                                                   // — CR为C1连续样条, 非重合锚
                                                   // 点处切线恒连续, 唯一切向不
                                                   // 连续点=V,V重合对 → "折角结
                                                   // 构本体"的本质判据: 矩形角
                                                   // C,C是成员(双点化恢复结构),
                                                   // 稀疏平滑弧锚(8锚圆弦向
                                                   // 72.7°/cos0.298假锐折)非成员
                                                   // (不双点化, 弧原貌CR恒等)
  std::unordered_set<int64_t> samples;             // 普通采样点(非锚点, 删除)
  std::unordered_map<int64_t, int> sampleOwner;    // 采样点key → 属主曲线序号
  std::vector<ClipPaths> memberBorders;            // 各组员曲线的规范化采样
                          // 多边形 — 交点确认: samples命中顶点若位于"非属主"
                          // 组员的边界上 → 两曲线真交点(交点坐标可能恰好撞上
                          // 本曲线采样序列, 如L形整坐标场景), 必须判cat1保留
  int inputAnchors = 0; // 输入锚点总数(预算 = 3×此值, #8109保险丝)
  int budget = 0;       // >0 = 显式预算(去重: 被裁线框锚点数+6)

  // 采样并登记一条曲线的锚点/采样点。
  // asBase=true(去重): 锚点注册到 baseAnchors — 结果轮廓命中时精确复用 base
  // 控制点(#1708: 重叠处且非交叉处的控制点必须完全复用重叠线框控制点),
  // 重叠边界与 base 原曲线逐段 CR 恒等 → 两条线框严丝合缝;
  // base 的采样点同样注册 samples(轮廓上 base 弧段顶点须判为采样点删除,
  // 否则全误判为"新交点"导致双点化爆炸)。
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
        baseAnchors[k] = a; // 重叠边界控制点完全复用 base(#1708)
      } else {
        anchors[k] = a;
        if (c.isRect)
          rectAnchors.insert(k); // isRect锚点: 直角双点化规则(cat3)
      }
      // 原曲线转向(双点化判据): 跳过零长邻居(重合双点结构)取最近有效邻点,
      // 并登记该锚点是否已是重合对成员(已是 V,V 结构则无需再补点)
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
      // 重合对成员登记(#8122): skipCoincident 跳过即说明邻锚与本锚重合 —
      // 该锚点是 V,V 折角结构本体(如矩形16点结构的角点C,C)
      if (jp != (i - 1 + na) % na || jn != (i + 1) % na)
        twinMembers.insert(k);
    }
    for (const auto &p : pts) {
      int64_t k = traceKey((int64_t)std::llround((double)p.x * kBoolScale),
                           (int64_t)std::llround((double)p.y * kBoolScale));
      // base 锚点不进 samples — 否则轮廓分类时 samples 优先命中会把
      // base 锚点判为采样点删除, 重叠边界复用失效(#1708)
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
// 溯源锚点环重建 v4 (#1708): 交叉处贝塞尔折角精确拟合 + 直角4控制点 + 禁折线
// 渲染即定义: 曲线形状 ≡ centripetal CR(锚点序列) → 锚点序列不变⇒形状恒等。
// 顶点分类(布尔输出顶点逐一溯源):
//   0=原锚点: 精确原坐标原样输出 — 非重叠且非交叉处控制点绝不改变(#1708);
//     采样点全删, 锚点间弧段由 CR 公式从原锚点重现(渲染即定义, 零采样损失)
//   1=布尔新交点: 输出 V,V 双点(2个新控制点 ∈ "交叉处2~4个") — 双点使 V 处
//     入/出切线各精确沿所在边方向 → 折角锐利且曲线精确经过交点坐标
//   2=采样点: 全删(CR重现, 折线采样点无存在价值 — 禁折线的锚点级含义)
//   3=isRect锚点: 转向角>5°时双点化 → 与邻边锚点构成"每直角4控制点"结构;
//     共线直边锚点(turn≈0)单点保留(CR共线切线=精确直线, 原样不改)
//   4=base锚点(去重): 精确复用 base 控制点; 转向角>60°(base矩形角等锐折角)
//     双点化贴合 base 直角; 平滑弧锚点单点 → CR 逐段恒等重现 base 曲线
// 双点端/共线锚点链的 CR 段切线全沿边方向 → 直线边精确无鼓包(禁折线且禁
// 圆角化)。禁止任何均匀补点/注入/预算分配 — 交叉处之外零新增控制点。
// ============================================================================
// 弦高容差(归一化): 交叉过渡区弧段 RDP 留点阈值 (~8px@4K / 2px@1000px)
constexpr float kRdpEps = 0.002f;

// RDP 自适应保形(迭代栈式): 采样运行段[s..e](两端固定顶点a/b)相对弦的最大
// 弦高 > kRdpEps 时留最远点并递归细分 — 弯处按曲率留最少点、直处归零。
// 仅用于"含交点/base锚点端"的过渡区弧段: 弧被交点裁断后两端原锚点的 CR
// 对侧参考点丢失, 不垫点则稀疏锚点弧 CR 切线塌弧(凸弧消失)。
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
  // 1. 顶点分类 + 精确坐标还原(锚点类替换为原精确坐标, Clipper只有量化值)
  std::vector<ImVec2> coord((size_t)m);
  std::vector<char> cat((size_t)m);
  std::vector<float> origTurn((size_t)m, 2.0f); // 原曲线转向cos(2=未知)
  std::vector<char> twinM((size_t)m, 0); // 原曲线重合对成员(结构本体,#8122)
  for (int i = 0; i < m; i++) {
    const auto &v = path[(size_t)i];
    int64_t k = traceKey(v);
    ImVec2 p{(float)((double)v.x / kBoolScale),
             (float)((double)v.y / kBoolScale)};
    auto it = t.anchors.find(k);
    if (it != t.anchors.end()) {
      coord[(size_t)i] = it->second; // 原锚点精确原坐标
      cat[(size_t)i] = t.rectAnchors.count(k) ? 3 : 0;
    } else {
      auto ib = t.baseAnchors.find(k);
      if (ib != t.baseAnchors.end()) {
        coord[(size_t)i] = ib->second; // base控制点精确复用(#1708) —
                                       // 优先级高于samples(base锚点同key
                                       // 也是base采样点, 不得判为采样删除)
        cat[(size_t)i] = 4;
      } else if (t.samples.count(k)) {
        // 交点确认: 该坐标若位于"非属主"组员曲线的边界上 → 两曲线真交点
        // (交点坐标可能恰好撞上本曲线采样序列, 如L形整坐标场景) → cat1保留;
        // 否则为普通采样点 → cat2删除(CR由锚点重现)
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
              // P 在 a→b 线段上(整数域精确): 叉积0 + 参数范围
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
        coord[(size_t)i] = p; // 布尔新交点(非采样点、非已知锚点)
        cat[(size_t)i] = 1;
      }
    }
    auto iturn = t.anchorTurn.find(k);
    if (iturn != t.anchorTurn.end())
      origTurn[(size_t)i] = iturn->second; // 原曲线转向(双点化判据)
    if (t.twinMembers.count(k))
      twinM[(size_t)i] = 1; // V,V折角结构本体(#8122)
  }
  // 闭合路径首尾重复顶点(归一化坐标一致)去掉尾部
  while (m > 1 && std::fabs(coord[0].x - coord[(size_t)m - 1].x) < 1e-9f &&
         std::fabs(coord[0].y - coord[(size_t)m - 1].y) < 1e-9f)
    m--;
  if (m < 3)
    return {};
  // 2. 采样运行段(cat==2)处理:
  //    a) 两端含原锚点(0/3/4) → 全删: 原锚点序列不变, CR逐段恒等重现原
  //       曲线(非交叉处零新增控制点 — #1708"非重叠非交叉处禁止改变",
  //       风主#8122: 重叠切割段完全复用原线框控制点)
  //    b) 两端均交点(1) → RDP自适应保形垫点(交叉过渡区): 跨界短弧段两端
  //       无锚点可复用, 不垫则3点CR塌弧(15e凸弧消失教训); 垫点在原弧上=
  //       CR过点拟合, 弯处最少点直处归零(直线段弦高0自然不垫)
  std::vector<char> keep((size_t)m, 0);
  {
    int start = 0;
    while (start < m && cat[(size_t)start] == 2)
      start++;
    if (start == m) {
      for (int q = 0; q < m; q++) // 溯源完全miss: 全保留保证轮廓有效
        keep[(size_t)q] = 1;
    } else {
      int prevFix = start;
      for (int cnt = 1; cnt <= m; cnt++) {
        int idx = (start + cnt) % m;
        if (cat[(size_t)idx] == 2)
          continue;
        if ((prevFix + 1) % m != idx) { // prevFix→idx 之间是采样运行段
          char lc = cat[(size_t)prevFix], rc = cat[(size_t)idx];
          // #1708风主#8122: 仅"两端均为交点"的跨界段(无原锚点可复用, 直线
          // 段弦高0自然不垫/短弧段垫点保形=交叉过渡区允许的新点)才RDP垫;
          // 原锚点端参与([锚→锚]/[锚→交])一律不垫 — 垫采样点=非交叉处
          // 新造控制点(椭圆弧上夹出FOREIGN垫点), 且锚点序列被污染→弧形
          // 偏离原线框("折线感")。恒等重现: 锚点间原弧由 CR 逐段精确重现
          if (lc == 1 && rc == 1)
            rdpKeep(coord, keep, (prevFix + 1) % m, (idx - 1 + m) % m,
                    prevFix, idx);
        }
        prevFix = idx;
      }
    }
  }
  // 3. 固定点收集(cat!=2)
  std::vector<int> fixed;
  fixed.reserve((size_t)m);
  for (int i = 0; i < m; i++)
    if (cat[(size_t)i] != 2)
      fixed.push_back(i);
  int nf = (int)fixed.size();
  if (nf < 3) {
    // 异常防御: 溯源完全miss(固定点<3) — 全顶点保留保证轮廓有效
    std::vector<ImVec2> out;
    out.reserve((size_t)m);
    for (int i = 0; i < m; i++)
      out.push_back(coord[(size_t)i]);
    return out;
  }
  // 4. 输出环构建(环序): 固定点 + RDP保形垫点(cat2, 单点)
  std::vector<int> ring;
  ring.reserve((size_t)nf + 8);
  for (int i = 0; i < m; i++)
    if (cat[(size_t)i] != 2 || keep[(size_t)i])
      ring.push_back(i);
  int nr = (int)ring.size();
  if (nr < 3) {
    // 异常防御: 输出环<3(溯源完全miss) — 全顶点保留保证轮廓有效
    std::vector<ImVec2> out;
    out.reserve((size_t)m);
    for (int i = 0; i < m; i++)
      out.push_back(coord[(size_t)i]);
    return out;
  }
  // 预算保险丝(#8109): 输出总数(最坏=全部固定点双点化)超预算时等间隔抽稀
  // 垫点 — 固定点/双点结构不动, 只削保形垫点(正常场景远低于预算)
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
          if (seen++ % step == 0) // 等间隔保留垫点
            ring2.push_back(i);
        } else {
          ring2.push_back(i);
        }
      }
      ring = std::move(ring2);
      nr = (int)ring.size();
    }
  }
  // 5. 双点化输出(cat1真折角双点/缓交点单点 / cat3 原转向>5° / cat4 原转向
  //    >60°): 判据用"原曲线转向"而非bool轮廓邻居方向 — 直边上保留的原锚点
  //    其轮廓邻居(中间采样点已删)是远处点, 弦向斜穿会误判转折导致双点化弯
  //    折; 原转向描述锚点在原线框中的真实几何属性(直边点turn≈1不双点化,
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
      return 1.0f; // 零长边=无转向
    return (inx * outx + iny * outy) / (li * lo);
  };
  // 6. 双点化输出 + 近距稀释:
  //    cat1 交点: 轮廓转向>18°(真折角) → V,V双点精确拟合折角; 缓过渡(≤18°,
  //    近平行边/相切式圆交) → 单点保坐标(CR过点+方向连续平滑) — 一律双点
  //    会在缓交点制造方向硬突变("位置重复的控制点+视觉折痕, 与原曲线不匹
  //    配" — #1708风主复审反馈)
  //    cat0/3/4 锚点: 原转向(矩形直角/base锐角) ∪ 轮廓锐折(>60°, 该锚点
  //    恰为交叉折角顶点如整坐标直角交点) → 双点化; tcLoop阈值0.5而非0.95 —
  //    弧上锚点的环邻居是隔段弦(弦-切向差随锚点稀疏度增大, 8锚圆22.5°),
  //    0.95会把全部弧锚点误双点化(折线感+面积缩水+恒等破坏)
  //    稀释: RDP垫点(cat2)与邻居贴对<kMinSpacing时删垫点 — 消除"位置重复
  //    的控制点"; 固定点与V,V设计性重合(折角结构本体)保留
  struct OutPt {
    ImVec2 p;
    char cat;
  };
  constexpr float kJunctionTwinCos = 0.95f;  // ≈18°: 纯交点cat1双点化阈值
  constexpr float kAnchorTwinCos = 0.5f;     // ≈60°: 锚点型tcLoop锐折阈值
  constexpr float kMinSpacing = 0.006f;      // 贴对稀释阈值(~6px@1000px图)
  constexpr float kJunctionExtraTurnRad = 0.262f; // ≈15°: 超额转折双点化阈值
      // 轮廓转折超过原曲线自身弦向转折15°以上 = 交叉折角顶点(见统一判据)
  std::vector<OutPt> out;
  out.reserve((size_t)nr * 2);
  for (int ri = 0; ri < nr; ri++) {
    int i = ring[(size_t)ri];
    char c = cat[(size_t)i];
    float tcLoop = turnCos(ring[(size_t)(ri - 1 + nr) % nr], i,
                           ring[(size_t)(ri + 1) % nr]);
    bool twin = false;
    if (c == 1) {
      twin = tcLoop < kJunctionTwinCos; // 真折角双点; 缓过渡单点平滑
    } else if (c == 0 || c == 3 || c == 4) {
      // 统一判据(#8122): ①结构本体=原曲线重合对成员(矩形角C,C)→双点化保
      // 持4控制点折角结构; ②超额转折=轮廓转折显著超过原曲线自身弦向转折
      // (>15°) → 该锚点在结果轮廓中承担了额外折角=交叉折角顶点→双点化精
      // 确拟合。数学区分: 阶梯形交点撞矩形边锚点整坐标(轮廓90°真折 vs 原
      // 直边0°转折, merge-transitive 4角圆滑面积-2.9%教训)→双点化 ✓; 8锚
      // 圆弧锚隔段弦72.7°假锐折 vs 原弦向转折72.7°→超额0°→不双点化(弧原
      // 貌CR恒等, "弧线中央双重控制点折线"根治) ✓; 用户锐弯锚点原貌(自身
      // 转折≥轮廓转折)→不双点化 ✓。溯源miss(origTurn未知)退化为纯轮廓锐
      // 折判定(tcLoop<kAnchorTwinCos)
      float tcOrig0 = origTurn[(size_t)i];
      float turnLoop = std::acos(std::clamp(tcLoop, -1.0f, 1.0f));
      float turnOrig = std::acos(std::clamp(tcOrig0, -1.0f, 1.0f));
      twin = twinM[(size_t)i] != 0 ||
             (tcOrig0 > 1.5f
                  ? (tcLoop < kAnchorTwinCos) // 溯源miss兜底: 轮廓锐折
                  : (turnLoop > turnOrig + kJunctionExtraTurnRad));
    }
    out.push_back({coord[(size_t)i], c});
    if (twin)
      out.push_back({coord[(size_t)i], c}); // 折角双点: 入/出切线各沿边方向
  }
  // 近距稀释: 垫点(cat2)与邻居贴对<kMinSpacing → 删垫点 — 消除"位置重复的
  // 控制点"(视觉折痕/折线感, #8119风主反馈); 固定点与V,V设计性重合(折角
  // 结构本体)保留 — 双固定点贴对是折角精确拟合的设计结构, 不是冗余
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

// 单条布尔结果轮廓 → BezierCurve(trace锚点保序重建): 轴对齐矩形特判
// (isRect=16点直角贝塞尔结构) + 溯源锚点环v4(交叉处双点/禁折线);
// 退化(<3锚点)返回false
bool clipPathToCurve(const ClipPath &poly, const BezierCurve &attrs,
                     const VertexTrace &trace, BezierCurve &out) {
  BezierCurve c = attrs; // 继承inverted/physics/objectKind
  ClipPath rect4;
  if (axisAlignedRectFromPath(poly, rect4)) {
    c.anchors.clear();
    for (const auto &pt : rect4)
      c.anchors.push_back({(float)((double)pt.x / kBoolScale),
                           (float)((double)pt.y / kBoolScale)});
    // #1708: 每直角4控制点贝塞尔结构(精确直角, 禁折线)
    c.anchors = rectCornerBezierAnchors(c.anchors);
    c.isRect = true;
  } else {
    std::vector<ImVec2> loop = tracedAnchorLoop(poly, trace);
    if (loop.size() < 3)
      return false;
    c.anchors = std::move(loop);
    c.isRect = false;
  }
  if (c.anchors.size() < 3)
    return false;
  out = std::move(c);
  return true;
}

// 递归收集PolyTree全部非洞外轮廓(每个连通分量一条):
// 根→外轮廓(L1)→洞(L2)→洞中之岛(L3,仍非洞); 洞=base嵌入区域,
// 单曲线无法表达环 — 取外轮廓, mask语义无损(洞区域=base已覆盖)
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
  const BezierCurve base = curves[idx]; // 值拷贝: 属性基准
  const ClipPaths basePaths = curveToClipPaths(base);
  if (basePaths.empty())
    return -1;

  // 1. 同类型(objectKind+inverted)候选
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
  //    — 保证不论从组内哪个控制点触发, 合并结果一致(对称性)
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
  //    组连通⇒并集连通, 环形交叉产生的洞由单曲线表达不了 — 取最大外轮廓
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

  // 4. 锚点保序重建: trace=组内全部线框(结果轮廓顶点溯源回原锚点)
  VertexTrace trace;
  for (size_t gi = 0; gi < group.size(); gi++)
    trace.addCurve(curves[group[gi]], /*asBase=*/false, (int)gi);
  BezierCurve merged;
  if (!clipPathToCurve(best->Polygon(), base, trace, merged))
    return 0;

  // 5. 提交: 待删索引降序排列后从大到小删(BFS序非升序, 防删除时索引偏移);
  //    删除小于idx的成员会使base位置左移 — 计算偏移后原位放合并结果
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
    trace.addCurve(c, /*asBase=*/false, /*owner=*/0);    // 被裁线框锚点保序保留
    trace.addCurve(base, /*asBase=*/true, /*owner=*/1);  // base锚点注册复用表
    // (#1708: 重叠处且非交叉处的控制点完全复用重叠线框控制点 — 重叠边界
    // 与base原曲线逐段CR恒等, 两条线框严丝合缝)
    trace.budget = (int)c.anchors.size() + 6; // #8109保险丝: 去重 ≤ N+6
    std::vector<BezierCurve> parts;
    parts.reserve(outlines.size());
    for (const auto *o : outlines) {
      BezierCurve nc;
      if (clipPathToCurve(o->Polygon(), c, trace, nc)) // 继承属性
        parts.push_back(std::move(nc));
    }
    if (parts.empty()) {
      // 完全被base覆盖 → 删除
      if (c.objectKind == ObjectKind::Water)
        deletedWater = true;
      curves.erase(curves.begin() + j);
    } else {
      // 1条→N条(必要时自动添加控制点): 首条原位替换, 其余紧随插入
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
