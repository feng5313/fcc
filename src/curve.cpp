#include "curve.h"
#include "config.h"
#include "file_write_guard.h"
#include "image_meta.h"
#include "input_handler.h"
#include "log.h"
#include "viewer.h"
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
}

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

void updateGlobalPhysicsDefaults() {
  ensurePhysicsDefaults();
  // 仅当当前图片无专有物理参数且无声浪参数覆盖时，g_config才代表全局值
  auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
  bool hasImagePhysics = (pit != g_overlay.imagePhysics.end() && pit->second.active);
  bool hasImageAirwave = (pit != g_overlay.imagePhysics.end() && pit->second.airwaveActive);
  if (!hasImagePhysics && !hasImageAirwave) {
    // idleMult=0可能是由曲线图片自动设置的(非用户选择)
    // 快照前恢复为1.0，防止污染全局默认值
    bool hasCurves = hasSoftbodyCurves(g_overlay.currentCurves());
    if (hasCurves)
      g_config.airwaveIdleMult = 1.0f;
    s_physicsDefaults.snapshotFromConfig(g_config);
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

void PhysicsParams::applyToConfig(FccConfig &cfg) const {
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
        // idleMult=0可能是由曲线图片自动设置的(非用户选择)
        // 快照前恢复为1.0，防止污染全局默认值
        bool prevHadCurves = hasSoftbodyCurves(currentCurves());
        if (prevHadCurves)
          g_config.airwaveIdleMult = 1.0f;
        ensurePhysicsDefaults();
        s_physicsDefaults.snapshotFromConfig(g_config);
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
      // 无物理覆盖但有声浪覆盖: 先恢复全局物理默认值, 再覆盖声浪参数
      s_physicsDefaults.applyToConfig(g_config);
      // 只覆盖声浪参数
      g_config.airwaveVolume = pit->second.airwaveVolume;
      g_config.airwaveDuration = pit->second.airwaveDuration;
      g_config.airwaveWavelength = pit->second.airwaveWavelength;
      g_config.airwaveFrequency = pit->second.airwaveFrequency;
      g_config.airwaveBeatMult = pit->second.airwaveBeatMult;
      g_config.airwaveBassMult = pit->second.airwaveBassMult;
      g_config.airwaveIdleMult = pit->second.airwaveIdleMult;
      g_config.airwaveDirection = pit->second.airwaveDirection;
      g_config.airwaveAeroDirection = pit->second.airwaveAeroDirection;
    } else {
      s_physicsDefaults.applyToConfig(g_config);
    }

    // 全图气动(idleMult)自动默认逻辑:
    // 当前图片有柔体线框数据 + 无持久化声浪设置 → idleMult=0(关闭全图布料效果)
    // 当前图片无线框 + 无持久化声浪设置 → idleMult=1.0(启用全图布料效果)
    // 用户可通过声浪面板修改idleMult为非0并持久化(此时airwaveActive=true)
    bool hasCurves = hasSoftbodyCurves(currentCurves());
    bool hasAirwaveOverride = (pit != imagePhysics.end() && pit->second.airwaveActive);
    if (hasAirwaveOverride) {
      // idleMult已在上面从per-image覆盖中设置
    } else if (hasCurves) {
      g_config.airwaveIdleMult = 0.0f;
    } else {
      g_config.airwaveIdleMult = 1.0f;
    }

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
  // 矩形线框: 4角固定, 不可复制控制点 (复制会破坏矩形形状)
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
    // v37: 菲涅耳散射
    ps.fresnelMode   = pj.value("fresnelMode", ps.fresnelMode);
    ps.fresnelR      = pj.value("fresnelR", ps.fresnelR);
    ps.fresnelG      = pj.value("fresnelG", ps.fresnelG);
    ps.fresnelB      = pj.value("fresnelB", ps.fresnelB);
    ps.fresnelStrength = pj.value("fresnelStrength", ps.fresnelStrength);
    // 法线贴图
    ps.normalMapEnabled = pj.value("normalMapEnabled", ps.normalMapEnabled);
    ps.normalStrength = pj.value("normalStrength", ps.normalStrength);
    // v40: 公共方向光照
    ps.lightDirRoll  = pj.value("lightDirRoll", ps.lightDirRoll);
    ps.lightDirPitch = pj.value("lightDirPitch", ps.lightDirPitch);
    ps.lightDirStr   = pj.value("lightDirStr", ps.lightDirStr);
    ps.envAmbientCoef = pj.value("envAmbientCoef", ps.envAmbientCoef);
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

// 构造 fcc.json 路径（与图片同目录，不加点前缀避免Windows权限问题）
static std::string getFccJsonPath(const std::string &imagePath) {
  std::string dir = getDir(imagePath);
  if (dir.empty())
    return ".fcc.json";
  return dir + "/" + ".fcc.json";
}

// 获取当前 Unix 时间戳 (秒)
static int64_t getCurrentTimestamp() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// 从 .fcc.json 中读取指定图片的时间戳
// 无时间戳视为老数据 (ts=0)
static int64_t getImageTimestampFromFccJson(const std::string &imagePath) {
  std::string jsonPath = getFccJsonPath(imagePath);
  std::string fname = getFilename(imagePath);
#ifdef _WIN32
  std::ifstream jf;
  {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
    if (wlen <= 1)
      return 0;
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wpath.data(), wlen);
    jf.open(wpath);
  }
#else
  std::ifstream jf(jsonPath);
#endif
  if (!jf)
    return 0;
  json jroot;
  try {
    jf >> jroot;
  } catch (...) {
    return 0;
  }
  if (!jroot.is_object() || !jroot.contains("images") || !jroot["images"].is_object())
    return 0;
  auto it = jroot["images"].find(fname);
  if (it == jroot["images"].end() || !it->is_object())
    return 0;
  if (it->contains("ts") && (*it)["ts"].is_number())
    return (*it)["ts"].get<int64_t>();
  return 0; // 无时间戳 → 老数据
}

// .fcc.json 是否含该图的用户编辑线框/物理。
// save() 只写 json、不改图片文件 → 若 json 有 curves/physics, 必须优先于
// 可能过期的文件内嵌元数据 (否则水面 objectKind 等改动加载后丢失)。
static bool fccJsonHasOverlayEdits(const std::string &imagePath) {
  std::string jsonPath = getFccJsonPath(imagePath);
  std::string fname = getFilename(imagePath);
#ifdef _WIN32
  std::ifstream jf;
  {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
    if (wlen <= 1)
      return false;
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wpath.data(), wlen);
    jf.open(wpath);
  }
#else
  std::ifstream jf(jsonPath);
#endif
  if (!jf)
    return false;
  json jroot;
  try {
    jf >> jroot;
  } catch (...) {
    return false;
  }
  if (!jroot.is_object() || !jroot.contains("images") || !jroot["images"].is_object())
    return false;
  auto it = jroot["images"].find(fname);
  if (it == jroot["images"].end() || !it->is_object())
    return false;
  return it->contains("curves") || it->contains("physics") ||
         it->contains("undo") || it->contains("redo");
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

void OverlayState::saveToJson(const std::string &imagePath) const {
  if (g_autoTest) return;  // auto-test: 跳过磁盘写入避免性能干扰
  if (imagePath.empty())
    return;
  FileWriteGuard writeGuard;
  std::string jsonPath = getFccJsonPath(imagePath);
  std::string dir = getDir(imagePath);

  // 收集同目录下所有有数据的文件名
  std::set<std::string> allFiles;
  if (rotations) {
    for (const auto &[p, _] : *rotations)
      if (getDir(p) == dir)
        allFiles.insert(getFilename(p));
  }
  for (const auto &[p, _] : imageCurves)
    if (getDir(p) == dir)
      allFiles.insert(getFilename(p));
  for (const auto &[p, _] : imagePhysics)
    if (getDir(p) == dir)
      allFiles.insert(getFilename(p));
  for (const auto &[p, _] : musicCoverLabels)
    if (getDir(p) == dir)
      allFiles.insert(getFilename(p));
  for (const auto &[p, _] : imageParticles)
    if (getDir(p) == dir)
      allFiles.insert(getFilename(p));

  // 读取现有 .fcc.json 中各图片的时间戳 (用于保留非当前图片的旧时间戳)
  std::map<std::string, int64_t> existingTimestamps;
  {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
    if (wlen > 1) {
      std::wstring wpath(wlen - 1, 0);
      MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wpath.data(), wlen);
      std::ifstream oldJf(wpath);
      if (oldJf) {
        json oldRoot;
        try { oldJf >> oldRoot; } catch(...) {}
        if (oldRoot.is_object() && oldRoot.contains("images") && oldRoot["images"].is_object()) {
          for (auto it = oldRoot["images"].begin(); it != oldRoot["images"].end(); ++it) {
            if (it->is_object() && it->contains("ts") && (*it)["ts"].is_number())
              existingTimestamps[it.key()] = (*it)["ts"].get<int64_t>();
          }
        }
      }
    }
#else
    std::ifstream oldJf(jsonPath);
    if (oldJf) {
      json oldRoot;
      try { oldJf >> oldRoot; } catch(...) {}
      if (oldRoot.is_object() && oldRoot.contains("images") && oldRoot["images"].is_object()) {
        for (auto it = oldRoot["images"].begin(); it != oldRoot["images"].end(); ++it) {
          if (it->is_object() && it->contains("ts") && (*it)["ts"].is_number())
            existingTimestamps[it.key()] = (*it)["ts"].get<int64_t>();
        }
      }
    }
#endif
  }

  // 当前图片获得新时间戳, 其他图片保留旧时间戳
  int64_t nowTs = getCurrentTimestamp();
  std::string currentFname = getFilename(imagePath);

  json root;
  root["images"] = json::object();

  for (const auto &fname : allFiles) {
    std::string fullImgPath = dir + "/" + fname;

    json imgObj = json::object();
    bool hasData = false;

    // 时间戳: 当前图片=now, 其他图片=保留旧值 (无旧值则=0即老数据)
    if (fname == currentFname) {
      imgObj["ts"] = nowTs;
    } else {
      auto tsIt = existingTimestamps.find(fname);
      imgObj["ts"] = (tsIt != existingTimestamps.end()) ? tsIt->second : (int64_t)0;
    }

    // rotation
    if (rotations) {
      auto rit = rotations->find(fullImgPath);
      if (rit != rotations->end()) {
        imgObj["rotation"] = rit->second;
        hasData = true;
      }
    }

    // curves
    auto cit = imageCurves.find(fullImgPath);
    if (cit != imageCurves.end() && !cit->second.empty()) {
      imgObj["curves"] = curvesToJsonObj(cit->second);
      hasData = true;
    }

    // undo/redo (仅当前图片)
    if (fullImgPath == imagePath) {
      if (!undoStack.empty()) {
        imgObj["undo"] = historyToJsonObj(undoStack);
        hasData = true;
      }
      if (!redoStack.empty()) {
        imgObj["redo"] = historyToJsonObj(redoStack);
        hasData = true;
      }
    }

    // physics (本图物理参数)
    auto pit = imagePhysics.find(fullImgPath);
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
      // 声浪参数 (嵌入physics对象内)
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
      hasData = true;
    }

    // 声浪参数 (独立于physics, 即使physics.active=false也可有声浪设置)
    // 注意: 只有当airwaveActive=true时才持久化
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
      hasData = true;
    }

    // music cover label (记住用户最后查看的封面)
    auto mit = musicCoverLabels.find(fullImgPath);
    if (mit != musicCoverLabels.end() && !mit->second.empty()) {
      imgObj["music_cover_label"] = mit->second;
      hasData = true;
    }

    // particle settings 列表 (支持多个粒子配置)
    auto pit2 = imageParticles.find(fullImgPath);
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
        p["vfxA"] = round6(ps.vfxA); p["vfxB"] = round6(ps.vfxB); p["vfxC"] = round6(ps.vfxC); p["vfxD"] = round6(ps.vfxD); p["vfxE"] = round6(ps.vfxE); p["vfxF"] = round6(ps.vfxF);
        p["glowR"] = round6(ps.glowR); p["glowG"] = round6(ps.glowG); p["glowB"] = round6(ps.glowB);
        p["fwSfxVolume"] = round6(ps.fwSfxVolume);
        p["fwMaxRandomKinds"] = ps.fwMaxRandomKinds;
        p["viewAngle"] = round6(ps.viewAngle);
        p["useCustomColor"] = ps.useCustomColor;
        p["fresnelMode"] = ps.fresnelMode;
        p["fresnelR"] = round6(ps.fresnelR); p["fresnelG"] = round6(ps.fresnelG); p["fresnelB"] = round6(ps.fresnelB);
        p["fresnelStrength"] = round6(ps.fresnelStrength);
        p["normalMapEnabled"] = ps.normalMapEnabled;
        p["normalStrength"] = round6(ps.normalStrength);
        p["lightDirRoll"] = round6(ps.lightDirRoll); p["lightDirPitch"] = round6(ps.lightDirPitch); p["lightDirStr"] = round6(ps.lightDirStr);
        p["envAmbientCoef"] = round6(ps.envAmbientCoef);
        pArr.push_back(p);
      }
      imgObj["particles"] = pArr;
      hasData = true;
    }

    if (hasData)
      root["images"][fname] = imgObj;
  }

  // 写文件 (使用 Windows wide string 处理中文路径)
#ifdef _WIN32
  {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wpath.data(), wlen);
    // 先清除隐藏属性，否则 ofstream 无法打开已有的 Hidden 文件
    SetFileAttributesW(wpath.c_str(), FILE_ATTRIBUTE_NORMAL);
    std::ofstream f(wpath);
    if (!f) {
      dbgPrint("[Overlay] saveToJson: FAILED to open %s (wide len=%d)\n", jsonPath.c_str(), wlen);
      return;
    }
    f << root.dump(2);
  }
#else
  std::ofstream f(jsonPath);
  if (!f) {
    dbgPrint("[Overlay] saveToJson: FAILED to open %s\n", jsonPath.c_str());
    return;
  }
  f << root.dump(2);
#endif
  // 设置隐藏属性，避免在文件管理器中干扰用户
#ifdef _WIN32
  SetFileAttributesW(fs::path(fs::u8path(jsonPath)).wstring().c_str(),
                     FILE_ATTRIBUTE_HIDDEN);
#else
  std::error_code ec;
  fs::permissions(fs::u8path(jsonPath), fs::perms::hidden, fs::perm_options::add, ec);
#endif
  dbgPrint("[Overlay] saveToJson: wrote %s\n", jsonPath.c_str());
}

void OverlayState::loadFromJson(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  std::string jsonPath = getFccJsonPath(imagePath);
  std::string dir = getDir(imagePath);

  // 向后兼容：如果 .fcc.json 不存在，尝试读取旧版 .icc.json
  auto tryOpenFile = [](const std::string &path) -> std::ifstream {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    return std::ifstream(wpath);
#else
    return std::ifstream(path);
#endif
  };

  std::ifstream f = tryOpenFile(jsonPath);
  bool isLegacy = false;
  if (!f) {
    // 尝试旧版 .icc.json
    std::string legacyPath;
    if (dir.empty())
      legacyPath = ".icc.json";
    else
      legacyPath = dir + "/.icc.json";
    f = tryOpenFile(legacyPath);
    if (!f)
      return;
    isLegacy = true;
    dbgPrint("[Overlay] 从旧版 %s 迁移数据\n", legacyPath.c_str());
  }

  json root;
  try {
    f >> root;
  } catch (...) {
    return;
  }
  if (!root.is_object() || !root.contains("images"))
    return;

  const auto &images = root["images"];
  if (!images.is_object())
    return;

  for (auto it = images.begin(); it != images.end(); ++it) {
    const std::string &fname = it.key();
    const json &imgObj = it.value();
    if (!imgObj.is_object())
      continue;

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
          pp = s_physicsDefaults; // 从默认值开始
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
          // 声浪 (physics对象内嵌的声浪参数, 向后兼容)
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
        // 获取或创建PhysicsParams条目 (用于存储声浪参数)
        auto &pp = imagePhysics[fullImgPath];
        if (!pp.active) {
          // 如果没有physics条目, 从默认值初始化
          ensurePhysicsDefaults();
          pp = s_physicsDefaults;
          pp.active = false; // 物理参数不激活, 只有声浪
        }
        pp.airwaveActive = true; // 标记有声浪per-image设置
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
        // 向后兼容: 旧的单 particle 对象 → 包装为 vector[0]
        vec.push_back(parseParticleSettingsFromJson(imgObj["particle"]));
      }
      if (!vec.empty())
        imageParticles[fullImgPath] = std::move(vec);
    }
  }

  // 如果从旧版 .icc.json 加载，将数据保存到新 .fcc.json（自动迁移）
  if (isLegacy) {
    saveToJson(imagePath);
    dbgPrint("[Overlay] 已将旧版 .icc.json 数据迁移到 .fcc.json\n");
  }
}

// 仅从 .fcc.json 加载当前图片的 undo/redo
void OverlayState::loadUndoRedoFromJson(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  std::string jsonPath = getFccJsonPath(imagePath);
  std::string fname = getFilename(imagePath);
  std::string dir = getDir(imagePath);

#ifdef _WIN32
  int wlen = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
  std::wstring wpath(wlen - 1, 0);
  MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wpath.data(), wlen);
  std::ifstream f(wpath);
#else
  std::ifstream f(jsonPath);
#endif
  if (!f)
    return;

  json root;
  try {
    f >> root;
  } catch (...) {
    return;
  }
  if (!root.is_object() || !root.contains("images"))
    return;
  const auto &images = root["images"];
  if (!images.is_object() || !images.contains(fname))
    return;
  const auto &imgObj = images[fname];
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
      p["fresnelMode"] = ps.fresnelMode;
      p["fresnelR"] = round6(ps.fresnelR); p["fresnelG"] = round6(ps.fresnelG); p["fresnelB"] = round6(ps.fresnelB);
      p["fresnelStrength"] = round6(ps.fresnelStrength);
      p["normalMapEnabled"] = ps.normalMapEnabled;
      p["normalStrength"] = round6(ps.normalStrength);
      p["lightDirRoll"] = round6(ps.lightDirRoll); p["lightDirPitch"] = round6(ps.lightDirPitch); p["lightDirStr"] = round6(ps.lightDirStr);
      p["envAmbientCoef"] = round6(ps.envAmbientCoef);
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
    p["fresnelMode"] = particle->fresnelMode;
    p["fresnelR"] = round6(particle->fresnelR); p["fresnelG"] = round6(particle->fresnelG); p["fresnelB"] = round6(particle->fresnelB);
    p["fresnelStrength"] = round6(particle->fresnelStrength);
    p["normalMapEnabled"] = particle->normalMapEnabled;
    p["normalStrength"] = round6(particle->normalStrength);
    p["lightDirRoll"] = round6(particle->lightDirRoll); p["lightDirPitch"] = round6(particle->lightDirPitch); p["lightDirStr"] = round6(particle->lightDirStr);
    p["envAmbientCoef"] = round6(particle->envAmbientCoef);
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

  // 检查格式是否支持
  if (!image_meta::supportsMetadata(imagePath))
    return false;

  // 先保存到.fcc.json确保数据最新
  saveToJson(imagePath);

  // 读取.fcc.json, 提取当前图片数据(排除undo/redo), 写入元数据
  std::string jsonPath = getFccJsonPath(imagePath);
  json root;
  try {
    std::ifstream ifs(fs::u8path(jsonPath));
    if (!ifs) {
      dbgPrint("[元数据] saveToMetadata: 无法读取 %s\n", jsonPath.c_str());
      return false;
    }
    ifs >> root;
  } catch (...) {
    dbgPrint("[元数据] saveToMetadata: JSON解析失败 %s\n", jsonPath.c_str());
    return false;
  }

  if (!root.contains("images")) {
    dbgPrint("[元数据] saveToMetadata: .fcc.json中无images字段\n");
    return false;
  }

  // 查找当前图片的文件名
  std::string fname = getFilename(imagePath);
  if (!root["images"].contains(fname)) {
    dbgPrint("[元数据] saveToMetadata: .fcc.json中无 %s 条目\n", fname.c_str());
    return false;
  }

  // 提取当前图片的数据, 排除undo/redo
  json imgObj = root["images"][fname];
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

  // 1a. 内嵌封面: .fcc.json优先(用户编辑), 内嵌元数据回退(出厂默认)
  if (isEmbedded) {
    // 先检查 .fcc.json 是否有当前图片的数据（用户编辑过的数据存这里）
    bool hasJsonData = false;
    int64_t jsonTs = 0;
    {
      std::string jsonPath = getFccJsonPath(imagePath);
      std::string fname = getFilename(imagePath);
#ifdef _WIN32
      std::ifstream jf;
      {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
        std::wstring wpath(wlen - 1, 0);
        MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wpath.data(), wlen);
        jf.open(wpath);
      }
#else
      std::ifstream jf(jsonPath);
#endif
      if (jf) {
        json jroot;
        try { jf >> jroot; } catch(...) {}
        if (jroot.is_object() && jroot.contains("images") && jroot["images"].is_object()) {
          // fname 形如 "Cover 1" 或 "#fcc.jpg"
          // 只有当 .fcc.json 中实际包含线框相关数据时才认为"有用户编辑"
          // music_cover_label 只是辅助信息，不应阻止从内嵌元数据读取出厂默认线框
          auto it = jroot["images"].find(fname);
          if (it != jroot["images"].end() && it->is_object()) {
            hasJsonData = it->contains("curves") || it->contains("rotation") ||
                          it->contains("physics") || it->contains("undo") ||
                          it->contains("redo");
            if (hasJsonData && (*it).contains("ts") && (*it)["ts"].is_number())
              jsonTs = (*it)["ts"].get<int64_t>();
          }
        }
      }
    }

    // 读取内嵌封面元数据及其时间戳
    int64_t embeddedMetaTs = 0;
    std::string embeddedMeta;
    {
      const uint8_t *data = nullptr;
      size_t size = 0;
      if (embeddedLabel == "fcc.jpg") {
        data = fcc_embedded::jpgData();
        size = fcc_embedded::jpgSize();
      } else {
        music_cover_meta::getRawData(&data, &size);
      }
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
          // undo/redo 不从内嵌元数据加载, 而是从 .fcc.json 加载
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
    // 内嵌元数据也无数据 → 最后回退到 .fcc.json
    loadFromJson(imagePath);
    return;
  }

  // 1b. 普通文件: 尝试从图片元数据读取 (curves/rotation/physics/particles)
  //     undo/redo 不从元数据读取, 而是从 .fcc.json 读取
  //     save() 只写 .fcc.json → 若 json 已有该图 curves/physics, 优先于
  //     可能过期的文件内嵌元数据 (与内嵌封面路径一致)。
  //     时间戳比较: 新版本通过 ts 判断哪个数据源更新 (无 ts 视为老数据 ts=0)。
  bool jsonHasEdits = fccJsonHasOverlayEdits(imagePath);
  int64_t jsonTs = jsonHasEdits ? getImageTimestampFromFccJson(imagePath) : 0;

  // 先读取文件元数据 (一次读取, 同时用于时间戳比较和数据解析)
  std::string meta;
  if (image_meta::supportsMetadata(imagePath))
    meta = image_meta::readMeta(imagePath);

  // 从元数据中提取时间戳
  int64_t metaTs = 0;
  if (!meta.empty()) {
    json metaPeekRoot;
    try { metaPeekRoot = json::parse(meta); } catch(...) {}
    if (metaPeekRoot.is_object() && metaPeekRoot.contains("ts") &&
        metaPeekRoot["ts"].is_number())
      metaTs = metaPeekRoot["ts"].get<int64_t>();
  }

  // 时间戳比较: .fcc.json 更新或相等 → 使用 .fcc.json (保持向后兼容)
  if (jsonHasEdits && jsonTs >= metaTs) {
    dbgPrint("[元数据] '%s': 使用.fcc.json(优先于图片元数据, jsonTs=%lld metaTs=%lld)\n",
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
            // .fcc.json中的particles设置优先(用户最新编辑) — 同时兼容新旧格式
            {
              std::string jsonPath = getFccJsonPath(imagePath);
              std::string fname = getFilename(imagePath);
#ifdef _WIN32
              int wlen = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
              std::wstring wpath(wlen - 1, 0);
              MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wpath.data(), wlen);
              std::ifstream jf(wpath);
#else
              std::ifstream jf(jsonPath);
#endif
              if (jf) {
                json jroot;
                try { jf >> jroot; } catch(...) {}
                if (jroot.is_object() && jroot.contains("images")) {
                  auto it = jroot["images"].find(fname);
                  if (it != jroot["images"].end() && it->is_object()) {
                    // 新格式: "particles"数组 (支持多slot)
                    if ((*it).contains("particles") && (*it)["particles"].is_array()) {
                      std::vector<particles::ParticleSettings> vec;
                      for (const auto &pj : (*it)["particles"])
                        if (pj.is_object()) vec.push_back(parseParticleSettingsFromJson(pj));
                      if (!vec.empty())
                        imageParticles[imagePath] = std::move(vec);
                    }
                    // 旧格式: "particle"单对象 (向后兼容)
                    else if ((*it).contains("particle") && (*it)["particle"].is_object()) {
                      imageParticles[imagePath] = {parseParticleSettingsFromJson((*it)["particle"])};
                    }
                  }
                }
              }
            }
          } else {
            // 元数据只有 rotation → curves/physics/undo/redo 都在 .fcc.json
            // loadFromJson 加载全部（含 undo/redo），不再单独加载 undo/redo
            loadFromJson(imagePath);
          }

          // 迁移: 如果元数据中有旧版 undo/redo, 转移到 .fcc.json
          // (不修改图片文件，只将 undo/redo 持久化到 .fcc.json)
          if (!undoHist.empty() || !redoHist.empty()) {
            dbgPrint("[元数据] 检测到旧版 undo/redo, 正在迁移到 .fcc.json\n");
            // 如果 .fcc.json 没有数据, 使用元数据中的旧版 undo/redo
            if (undoStack.empty() && !undoHist.empty())
              undoStack = std::move(undoHist);
            if (redoStack.empty() && !redoHist.empty())
              redoStack = std::move(redoHist);
            // 持久化 undo/redo 到 .fcc.json (不修改图片文件)
            saveToJson(imagePath);
          }

          return;
        }
        // 元数据无数据，继续尝试 .fcc.json
      }
    }

  // 2. 回退到 .fcc.json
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

std::vector<ImVec2> sampleClosedCurve(const std::vector<ImVec2> &anchors,
                                      int segmentsPerArc, bool isRect) {
  // 矩形线框: 4角锚点直接作为多边形顶点(直线边), 不过Catmull-Rom平滑
  if (isRect && anchors.size() >= 4)
    return anchors;

  std::vector<ImVec2> points;
  int n = (int)anchors.size();
  if (n < 3 || segmentsPerArc < 1)
    return points;

  points.reserve((size_t)n * (size_t)segmentsPerArc);
  for (int i = 0; i < n; i++) {
    const ImVec2 &p0 = anchors[(i - 1 + n) % n];
    const ImVec2 &p1 = anchors[i];
    const ImVec2 &p2 = anchors[(i + 1) % n];
    const ImVec2 &p3 = anchors[(i + 2) % n];
    for (int j = 0; j < segmentsPerArc; j++) {
      float t = (float)j / (float)segmentsPerArc;
      points.push_back(catmullRom(p0, p1, p2, p3, t));
    }
  }
  return points;
}

static void sampleClosedCurveInto(const std::vector<ImVec2> &anchors,
                                  int segmentsPerArc, std::vector<ImVec2> &out,
                                  bool isRect = false) {
  out.clear();
  // 矩形线框: 4角锚点直接作为多边形顶点(直线边), 不过Catmull-Rom平滑
  if (isRect && anchors.size() >= 4) {
    out.reserve(anchors.size());
    for (const auto &a : anchors)
      out.push_back(a);
    return;
  }
  int n = (int)anchors.size();
  if (n < 3 || segmentsPerArc < 1)
    return;
  out.reserve((size_t)n * (size_t)segmentsPerArc);
  for (int i = 0; i < n; i++) {
    const ImVec2 &p0 = anchors[(i - 1 + n) % n];
    const ImVec2 &p1 = anchors[i];
    const ImVec2 &p2 = anchors[(i + 1) % n];
    const ImVec2 &p3 = anchors[(i + 2) % n];
    for (int j = 0; j < segmentsPerArc; j++) {
      float t = (float)j / (float)segmentsPerArc;
      out.push_back(catmullRom(p0, p1, p2, p3, t));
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
  int segmentsPerArc = 24;

  // Reused buffer avoids per-curve heap alloc on every ImGui rebuild.
  static std::vector<ImVec2> s_samples;

  for (size_t ci = 0; ci < curves.size(); ci++) {
    const auto &curve = curves[ci];
    if (curve.anchors.size() < 3)
      continue;

    ImU32 curveColor = curve.inverted ? invertedColor : objectKindColor(curve.objectKind);
    ImU32 handleBorderColor = curveColor;

    sampleClosedCurveInto(curve.anchors, segmentsPerArc, s_samples,
                          curve.isRect);
    for (auto &p : s_samples)
      p = normalizedToScreen(p, centerX, centerY, dispW, dispH, rotationDeg);

    if (s_samples.size() >= 2)
      dl->AddPolyline(s_samples.data(), (int)s_samples.size(), curveColor, 2.0f,
                      ImDrawFlags_Closed);

    for (size_t ai = 0; ai < curve.anchors.size(); ai++) {
      ImVec2 sp = normalizedToScreen(curve.anchors[ai], centerX, centerY, dispW,
                                     dispH, rotationDeg);
      bool isActive = ((int)ci == g_overlay.dragCurveIdx &&
                       (int)ai == g_overlay.dragAnchorIdx) ||
                      ((int)ci == g_overlay.hoverCurveIdx &&
                       (int)ai == g_overlay.hoverAnchorIdx);
      float r = isActive ? grabRadius : 4.5f;
      ImU32 fillColor = isActive ? hoverColor : handleColor;
      dl->AddCircleFilled(sp, r, fillColor);
      dl->AddCircle(sp, r, handleBorderColor, 0, 2.0f);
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
