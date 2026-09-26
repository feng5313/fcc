#include "curve.h"
#include "clipper2/clipper.h" // #1702: 澶氳竟褰㈠竷灏旇繍绠?绾挎鍚堝苟/鍘婚噸)
#include "config.h"
#include "file_write_guard.h"
#include "image_bgm.h" // #8523: image background music (settings category)
#include "image_list.h" // #7965: ImageList::isMusicFile (闊充箰妯″紡鍒ゅ畾, 鐙珛浜巊_viewer.isMusic鏃跺簭)
#include "image_meta.h"
#include "input_handler.h"
#include "log.h"
#include "viewer.h"
#include "particle/particle_registry.h" // #1873R8: 槽位动态类型按名持久化(typeByName/getTypeMeta)
#include "fcp_format.h"   // #7407: loadFcpMetadata(fcp鍐呭祵.fcc.json鍏冩暟鎹鍙?
#include "compat.h"       // P7: .fcc.json meta_version 迁移/落章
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
#include <unordered_set> // #1702: 椤剁偣婧簮閲囨牱鐐归泦鍚?

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// 出厂 fcc.jpg 数据 (plugin_host.cpp vfs: res/fcc.jpg 与 sidecar)
// 鐢ㄤ簬闊充箰妯″紡涓嬩粠鍐呭祵榛樿灏侀潰璇诲彇绾挎鍏冩暟鎹?
namespace fcc_embedded {
    const unsigned char* jpgData();
    size_t jpgSize();
    // 鍐呭祵 fcc.jpg 鐨?.fcc.json 鍏冩暟鎹?(鍑哄巶榛樿绾挎/鐗╃悊鍙傛暟)
    const char* metaData();
    size_t metaSize();
}


// #1743: 阶段耗时剖析开关 (FCC_FIT_PROF=1 时输出stderr, 生产零开销)
static const bool g_contourFitProf = std::getenv("FCC_FIT_PROF") != nullptr;

// 璁块棶褰撳墠闊充箰鍐呭祵灏侀潰鐨勫師濮嬬紪鐮佹暟鎹?(鐢?plugin_host.cpp 鎻愪緵)
// 鐢ㄤ簬闊充箰妯″紡涓嬩粠鍐呭祵灏侀潰鍥剧墖(濡侷D3v2/FLAC涓彁鍙栫殑JPEG/PNG)璇诲彇绾挎鍏冩暟鎹?
namespace music_cover_meta {
    bool getRawData(const uint8_t** outData, size_t* outSize);
}

namespace fs = std::filesystem;

// ============================================================================
// 鍏ㄥ眬瀹炰緥
// ============================================================================

OverlayState g_overlay;
std::recursive_mutex g_imgPartMtx;   // #1778-R6(Z6a): imageParticles读写互斥

bool hasWaterSurfaceCurves() {
  const auto& curves = g_overlay.currentCurves();
  for (const auto& c : curves) {
    if (c.objectKind == ObjectKind::Water && c.anchors.size() >= 3)
      return true;
  }
  return false;
}

bool hasWaterRippleEffect() {
  // 姘撮潰绾挎鏈韩鍗虫按娉㈢壒鏁堟潵婧?
  if (hasWaterSurfaceCurves())
    return true;
  // 婵€娲荤殑姘存尝绮掑瓙slot (Ripple/Splash; Splash鍔犺浇鏃堕噸鏄犲皠涓篟ipple)
  // #1778-R6(Z6a): imageParticles读需互斥(worker ensureWater可写)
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
  // #1778-R6(Z6a): imageParticles读需互斥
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
// PhysicsParams 鏂规硶
// ============================================================================

// nlohmann/json + 宸ュ叿鍑芥暟 (鍦ㄦ鎻愬墠澹版槑, 姝ｅ紡瀹氫箟鍦ㄥ悗闈?
using json = nlohmann::json;
static double round6(float v);  // forward declare

// 鍏ㄥ眬鐗╃悊鍙傛暟榛樿鍊煎揩鐓?(棣栨浣跨敤鏃朵粠 g_config 鍒濆鍖?
PhysicsParams s_physicsDefaults;
bool s_physicsDefaultsInited = false;

// 瀵煎嚭缁?settings_ui.cpp 浣跨敤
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
  // 褰撳墠鍥剧墖鏈?per-image 鐗╃悊瑕嗙洊 鈫?鍏ㄥ浘鍙傛暟浼樺厛, 涓嶈鐩栬繍琛屾椂鍊?
  auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
  if (pit != g_overlay.imagePhysics.end() && pit->second.active)
    return;
  // 浠呭簲鐢ㄧ墿鐞?寰瀛楁, 涓嶅姩澹版氮瀛楁(澹版氮瀛楁鍙兘鎵胯浇鏈浘瑕嗙洊/鑷姩idleMult)
  s_physicsDefaults.applyPhysicsToConfig(g_config);
}

void updateGlobalPhysicsDefaults() {
  ensurePhysicsDefaults();
  // 浠呭綋褰撳墠鍥剧墖鏃犱笓鏈夌墿鐞嗗弬鏁颁笖鏃犲０娴弬鏁拌鐩栨椂锛実_config鎵嶄唬琛ㄥ叏灞€鍊?
  auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
  bool hasImagePhysics = (pit != g_overlay.imagePhysics.end() && pit->second.active);
  bool hasImageAirwave = (pit != g_overlay.imagePhysics.end() && pit->second.airwaveActive);
  if (!hasImagePhysics && !hasImageAirwave) {
    // idleMult=0鍙兘鏄敱绾挎/姘存尝/绮掑瓙鍥剧墖鑷姩璁剧疆鐨?闈炵敤鎴烽€夋嫨, #7965闈為煶涔?
    // 妯″紡榛樿涔熸槸0), 蹇収鐢ㄤ复鏃跺壇鏈? 涓嶆薄鏌揼_config (鍚﹀垯澹版氮闈㈡澘浼氭樉绀?鐢熸晥
    // 閿欒鐨勫叏灞€鍊?
    bool hasCurves = hasSoftbodyCurves(g_overlay.currentCurves());
    bool hasRipple = hasWaterRippleEffect();
    bool hasParticles = hasActiveParticleEffect();
    if (hasCurves || hasRipple || hasParticles) {
      FccConfig tmp = g_config;
      // #7965: 蹇収鎭㈠鐢ㄩ粯璁ゅ€间笌鑷姩閫昏緫涓€鑷? 闊充箰1 / 闈為煶涔?
      // (闊充箰鍒ゅ畾鍚喎鍚姩鍏滃簳: 鎸夊綋鍓嶅姞杞芥枃浠舵墿灞曞悕)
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

// #8523: 当前图片有效阴影开关 — 本图“设置”覆盖(settingsActive)优先,
// 否则用全局 g_config.shadowEnabled。渲染/命中区域/插件查询统一走此入口。
// (不改写 g_config.shadowEnabled, 避免per-image值污染全局持久化)
bool imageShadowEnabled() {
  auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
  if (pit != g_overlay.imagePhysics.end() && pit->second.settingsActive)
    return pit->second.shadow;
  return g_config.shadowEnabled;
}

// #1881: 当前图片有效顶置开关 — 本图“设置”覆盖(settingsActive)优先,
// 否则用全局 g_config.alwaysOnTop。窗口z-order(applyAlwaysOnTop)与信息栏
// 顶置显示/切换统一走此入口。
// (不改写 g_config.alwaysOnTop, 避免per-image值污染全局持久化)
bool imageAlwaysOnTop() {
  auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
  if (pit != g_overlay.imagePhysics.end() && pit->second.settingsActive)
    return pit->second.topmost;
  return g_config.alwaysOnTop;
}

// #8523: 按图片路径应用背景音乐播放(循环, 独立通道不显示音乐面板)。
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
  // 鍏ㄥ浘甯冩枡
  sbClothMeshDivisions = cfg.sbClothMeshDivisions;
  sbClothMass = cfg.sbClothMass;
  sbClothDamping = cfg.sbClothDamping;
  sbClothSpringK = cfg.sbClothSpringK;
  sbClothStiffness = cfg.sbClothStiffness;
  sbClothDragInfluence = cfg.sbClothDragInfluence;
  sbClothInitialImpulse = cfg.sbClothInitialImpulse;
  sbClothMaxStretch = cfg.sbClothMaxStretch;
  // 澹版氮 (浠庡叏灞€閰嶇疆蹇収)
  airwaveActive = false; // 蹇収鏃朵笉婵€娲籶er-image瑕嗙洊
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
  // 寰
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
  // 鍏ㄥ浘甯冩枡
  cfg.sbClothMeshDivisions = sbClothMeshDivisions;
  cfg.sbClothMass = sbClothMass;
  cfg.sbClothDamping = sbClothDamping;
  cfg.sbClothSpringK = sbClothSpringK;
  cfg.sbClothStiffness = sbClothStiffness;
  cfg.sbClothDragInfluence = sbClothDragInfluence;
  cfg.sbClothInitialImpulse = sbClothInitialImpulse;
  cfg.sbClothMaxStretch = sbClothMaxStretch;
  // 寰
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
  // 澹版氮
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
  // #8523: 设置覆盖(阴影/背景音乐/隐藏/顶置)是独立数据, 不随物理字段重置
  bool setAct = settingsActive;
  bool setShadow = shadow;
  std::string setBgmPath = bgmPath;
  int setBgmVol = bgmVolume;
  bool setHidden = hidden;   // #1881
  bool setTopmost = topmost; // #1881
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
  hidden = setHidden;       // #1881
  topmost = setTopmost;     // #1881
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
  // 澹版氮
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
  // #8523: 设置(阴影/背景音乐) + #1881(隐藏/顶置)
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
  // 澹版氮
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
  // #8523: 设置(阴影/背景音乐) + #1881(隐藏/顶置)
  settingsActive = j.value("settingsActive", settingsActive);
  shadow = j.value("shadow", shadow);
  bgmPath = j.value("bgmPath", bgmPath);
  bgmVolume = j.value("bgmVolume", bgmVolume);
  hidden = j.value("hidden", hidden);
  topmost = j.value("topmost", topmost);
  return true;
}

// ============================================================================
// OverlayState 鏂规硶
// ============================================================================

void OverlayState::setCurrentImage(const std::string &path) {
  resetInteraction();
  // Normalize path separators for consistent key matching
  std::string normPath = path;
  for (auto &c : normPath)
    if (c == '\\')
      c = '/';
  if (currentImage != normPath) {
    // 鍒囨崲鍓? 濡傛灉褰撳墠鍥剧墖鏃犱笓鏈夌墿鐞嗗弬鏁帮紝g_config浠ｈ〃鍏ㄥ眬鍊尖啋鏇存柊榛樿鍊煎揩鐓?
    // 杩欐牱鐢ㄦ埛鍦ㄨ缃潰鏉夸慨鏀圭殑鍏ㄥ眬鍙傛暟涓嶄細鍥犲垏鎹㈠浘鐗囪€屼涪澶?
    if (!currentImage.empty()) {
      auto prevPit = imagePhysics.find(currentImage);
      bool prevHasPhysics = (prevPit != imagePhysics.end() && prevPit->second.active);
      bool prevHasAirwave = (prevPit != imagePhysics.end() && prevPit->second.airwaveActive);
      // 鍙湁褰撳綋鍓嶅浘鐗囨棦鏃犵墿鐞嗗弬鏁拌鐩栦篃鏃犲０娴弬鏁拌鐩栨椂锛?
      // g_config浠ｈ〃鍏ㄥ眬鍊尖啋鏇存柊榛樿鍊煎揩鐓?
      if (!prevHasPhysics && !prevHasAirwave) {
        // idleMult=0鍙兘鏄敱绾挎/姘存尝/绮掑瓙鍥剧墖鑷姩璁剧疆鐨?闈炵敤鎴烽€夋嫨, #7965闈?
        // 闊充箰妯″紡榛樿涔熸槸0), 蹇収鐢ㄤ复鏃跺壇鏈? 涓嶆薄鏌揼_config
        bool prevHadCurves = hasSoftbodyCurves(currentCurves());
        bool prevHadRipple = hasWaterRippleEffect();
        bool prevHadParticles = hasActiveParticleEffect();
        ensurePhysicsDefaults();
        if (prevHadCurves || prevHadRipple || prevHadParticles) {
          FccConfig tmp = g_config;
          // #7965: 蹇収鎭㈠鐢ㄩ粯璁ゅ€间笌鑷姩閫昏緫涓€鑷? 闊充箰1 / 闈為煶涔?
          // (闊充箰鍒ゅ畾鍚喎鍚姩鍏滃簳: 鎸夊綋鍓嶅姞杞芥枃浠舵墿灞曞悕)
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
    load(normPath); // load() 浼氭仮澶?undoStack/redoStack + physics
    // 搴旂敤鏈浘鐗╃悊鍙傛暟瑕嗙洊 (鎴栨仮澶嶅叏灞€榛樿鍊?
    ensurePhysicsDefaults();
    auto pit = imagePhysics.find(normPath);
    if (pit != imagePhysics.end() && pit->second.active) {
      // 鐗╃悊鍙傛暟 + 澹版氮鍙傛暟閮戒粠per-image瑕嗙洊
      pit->second.applyToConfig(g_config);
    } else if (pit != imagePhysics.end() && pit->second.airwaveActive) {
      // 鏃犵墿鐞嗚鐩栦絾鏈夊０娴鐩? 鎭㈠鍏ㄥ眬鐗╃悊榛樿鍊?浠呯墿鐞?寰瀛楁),
      // 澹版氮鍙傛暟鍏ㄩ儴浠巔er-image瑕嗙洊(鍚玜irwaveSoundField, 鍘熸墜鍐欓仐婕?
      s_physicsDefaults.applyPhysicsToConfig(g_config);
      pit->second.applyAirwaveToConfig(g_config);
    } else {
      s_physicsDefaults.applyToConfig(g_config);
    }

    // 鍏ㄥ浘姘斿姩(idleMult)鑷姩榛樿閫昏緫 (#1673/#7882/#1676, #7965):
    // 褰撳墠鍥剧墖鏈夋煍浣撶嚎妗?鎴?姘存尝鐗规晥 鎴?婵€娲荤矑瀛愭晥鏋?+ 鏃犳寔涔呭寲澹版氮璁剧疆 鈫?idleMult=0
    //   (绾挎: 鍏ㄥ浘甯冩枡浼氬共鎵版煍浣? 姘存尝: 鍏ㄥ浘甯冩枡鎵板姩涓庢按娉㈡姌灏勫啿绐?
    //    绮掑瓙: 绮掑瓙宸叉湁鑷韩椋庡姏妯″瀷, 鍏ㄥ浘甯冩枡姘斿姩涓庣矑瀛愭晥鏋滃彔鍔犳槗杩囨洕)
    // 闈為煶涔愭ā寮?+ 鏃犵嚎妗?姘存尝/绮掑瓙 + 鏃犳寔涔呭寲澹版氮璁剧疆 鈫?idleMult=0 (#7965:
    //   鍏ㄥ浘姘斿姩榛樿鍏抽棴, 鐢ㄦ埛鍙湪澹版氮闈㈡澘鎵嬪姩寮€鍚苟鎸佷箙鍖?
    // 闊充箰妯″紡 + 鏃犵壒鏁?鈫?idleMult=1 (闊充箰妯″紡鍏ㄥ浘姘斿姩涓洪粯璁や綋楠?
    // 鐢ㄦ埛鍙€氳繃澹版氮闈㈡澘淇敼idleMult骞舵寔涔呭寲(姝ゆ椂airwaveActive=true)
    bool hasCurves = hasSoftbodyCurves(currentCurves());
    bool hasRipple = hasWaterRippleEffect();
    bool hasParticles = hasActiveParticleEffect();
    // #1694: 鏍戞灄/鑽夊湴鎽嗗姩涔熸槸澹版氮娑堣垂鏂?澹版氮椹卞姩鎽嗗姩闃甸) 鈫?idleMult=0
    bool hasSway = hasWindSwayCurves();
    bool hasAirwaveOverride = (pit != imagePhysics.end() && pit->second.airwaveActive);
    // #7965: 闊充箰妯″紡鍒ゅ畾浼樺厛鐢?g_viewer.isMusic; 鍐峰惎鍔?showImage L540鍏堜簬
    // v.isMusic缃綅)鏃跺皻鏈疆浣? 閫€鍖栦负鎸夊綋鍓嶅姞杞芥枃浠舵墿灞曞悕鍒ゅ畾(isMusicFile)銆?
    // 瑙嗛妯″紡鍦ㄦ湰鍑芥暟璋冪敤鏃跺悓鏍锋湭缃綅, 浣嗚棰戦粯璁?=闈為煶涔愰粯璁? 鍒ゅ畾缁撴灉涓€鑷淬€?
    bool isMusicFileMode = g_viewer.isMusic
                               ? true
                               : ImageList::isMusicFile(fs::path(normPath));
    if (hasAirwaveOverride) {
      // idleMult宸插湪涓婇潰浠巔er-image瑕嗙洊涓缃?
    } else if (hasCurves || hasRipple || hasParticles || hasSway) {
      g_config.airwaveIdleMult = 0.0f;
    } else {
      // #7965: 闈為煶涔愭ā寮忛粯璁?(鍏ㄥ浘姘斿姩鍏抽棴), 闊充箰妯″紡榛樿1
      g_config.airwaveIdleMult = isMusicFileMode ? 1.0f : 0.0f;
    }
    // #1673 璇婃柇鎺㈤拡(浠?-debug/--log绛夋棩蹇楁ā寮?: 鍒囧浘榛樿鍊奸摼璺?
    dbgPrint("[澹版氮#1673] 鍒囧浘榛樿: img='%s' curves=%d ripple=%d particles=%d "
             "sway=%d airwaveOverride=%d 鈫?idleMult=%.2f\n",
             normPath.c_str(), (int)hasCurves, (int)hasRipple,
             (int)hasParticles, (int)hasSway, (int)hasAirwaveOverride,
             g_config.airwaveIdleMult);

    // 绮掑瓙璁剧疆: 鑷姩鍔犺浇璇ュ獟浣撶粦瀹氱殑绮掑瓙鏁堟灉鍒楄〃 (涓嶈嚜鍔ㄦ墦寮€闈㈡澘)
    // 鏃犻厤缃椂蹇呴』 applySettingsList({}) 娓呮帀涓婁竴寮犲浘鐨勫彂灏勫櫒
    // (浠?setActive(false) 浼氭畫鐣欐按娉㈢瓑 emitter 鈫?鍒囧浘鍚庢按娉笉閲嶇疆)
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
    // #8523: 背景音乐触发在 showImage 媒体类型确定后统一处理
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
  // #8262 (wind directive): 复杂曲线(曲率拐点>3)精确拟合分支 — 在图像像素
  // 空间(等距度量)做复杂度分析与拟合, 免疫非等比显示缩放造成的曲率失真。
  // 不限制控制点数量(硬上限 kWireframeMaxAnchors), 精确匹配+最少控制点。
  if (dispW > 0.0f && dispH > 0.0f) {
    std::vector<ImVec2> pathPx;
    pathPx.reserve(normalizedPoints.size());
    for (const auto &p : normalizedPoints)
      pathPx.push_back({p.x * dispW, p.y * dispH});
    if (curveInflectionCount(pathPx) > kFreehandInflectionComplex) {
      // eps = 2×渲染偏差目标: CR插值偏差≈相邻锚点弦高的1/4, 2×弦高预算
      // 保证渲染偏差≈precisionPx (#1741 同源补偿系数)
      anchors = fitFreehandAnchorsPrecise(
          pathPx, 2.0f * std::max(precisionPx, 0.1f));
      for (auto &a : anchors) {
        a.x /= dispW;
        a.y /= dispH;
      }
    }
  }
  // 简单曲线(拐点≤3)/未知显示尺寸/精确拟合失败: 原逻辑 numAnchors 均匀采样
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
    // 鍒犻櫎鍚按闈㈢嚎妗嗘椂娓呴櫎鑷姩姘存尝绮掑瓙
    if (hadWater && particles::g_particleUI)
      particles::g_particleUI->clearWaterRippleParticles();
  }
}

void OverlayState::deleteCurve(int curveIdx) {
  auto &curves = currentCurves();
  if (curveIdx >= 0 && curveIdx < (int)curves.size()) {
    // 浠呭綋鍒犳帀鐨勬槸姘撮潰绾挎銆佷笖鍒犲悗宸叉棤鍏朵綑姘撮潰鏃舵竻闄ゆ按娉㈢矑瀛?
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
  // 鐭╁舰绾挎: 4瑙掑浐瀹? 涓嶅彲鍒犻櫎鎺у埗鐐?(鍒犻櫎浼氱牬鍧忕煩褰㈠舰鐘?
  if (curves[curveIdx].isRect)
    return false;
  // 闂悎鏇茬嚎鑷冲皯淇濈暀3涓敋鐐?
  if (anchors.size() <= 3) {
    // 閿氱偣涓嶈冻浠ユ瀯鎴愰棴鍚堟洸绾?鈫?鐩存帴鍒犻櫎鏁存潯鏇茬嚎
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
  // 鐭╁舰绾挎: 4瑙掑浐瀹? 涓嶅彲娣诲姞鎺у埗鐐?(娣诲姞浼氱牬鍧忕煩褰㈠舰鐘?
  if (curves[curveIdx].isRect)
    return false;
  pushUndo();
  // 澶嶅埗閿氱偣骞舵彃鍏ュ埌鍏跺悗鏂癸紙涓庡師鐐圭◢鏈夊亸绉伙紝鏂逛究鐢ㄦ埛鎷栧姩鍖哄垎锛?
  ImVec2 src = anchors[anchorIdx];
  ImVec2 next = anchors[(anchorIdx + 1) % (int)anchors.size()];
  // 鍋忕Щ锛氬悜褰撳墠閿氱偣涓庝笅涓€閿氱偣杩炵嚎涓偣鏂瑰悜绉诲姩涓€灏忔璺濈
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
  // 缂栬緫鍣ㄦā寮? 缁熶竴鍘嗗彶鐢?editor::HistoryManager 绠＄悊, 涓嶈蛋鏃х殑undoStack
  if (activeCurveOverride)
    return;
  if (currentImage.empty())
    return;
  // #1818: 先把粒子持久化变更(若有)入栈, 再入本编辑快照 — 保证混合时间线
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
  // 缂栬緫鍣ㄦā寮忔病鏈塸ush杩? 鏃犳爤鍙脊
  if (activeCurveOverride || undoStack.empty())
    return false;
  undoStack.pop_back();
  return true;
}

bool OverlayState::undo() {
  dbgPrint("[Undo#1818] undo()调用: undo栈=%zu redo栈=%zu\n", undoStack.size(),
           redoStack.size());
  // #1818: 未入栈的粒子持久化变更先入栈 (可能与栈空判断交互, 必须先observe)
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
  // #1818: 未入栈的粒子持久化变更先入栈 (observe可能清空redoStack → 恰当:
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
// #1818 粒子编辑撤销 (以持久化数据为基准, 与线框编辑混合时间线)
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
// 澶嶅埗/绮樿创/鍓垏
// ============================================================================

void OverlayState::copyCurves() {
  // 鏈夋偓鍋滄洸绾?鈫?澶嶅埗璇ユ洸绾匡紱鍚﹀垯澶嶅埗鍏ㄩ儴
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

  // 璁＄畻 clipboard 涓墍鏈夋洸绾块敋鐐圭殑鏁翠綋涓績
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

  // 鍋忕Щ閲?= 榧犳爣浣嶇疆 - 鍓创鏉夸腑蹇?
  ImVec2 offset(mouseNorm.x - center.x, mouseNorm.y - center.y);

  pushUndo();
  for (const auto &c : clipboard) {
    BezierCurve nc;
    nc.anchors.reserve(c.anchors.size());
    for (const auto &a : c.anchors)
      nc.anchors.push_back(ImVec2(a.x + offset.x, a.y + offset.y));
    nc.isRect = c.isRect; // 澶嶅埗鐭╁舰绾挎鏍囧織
    nc.physics = c.physics; // 澶嶅埗绾挎鐙珛鐗╃悊鍙傛暟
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
// JSON 鎸佷箙鍖?(.fcc.json) 鈥?浣跨敤 nlohmann/json
// ============================================================================

// (using json = nlohmann::json; 宸插湪鍓嶉潰澹版槑)

// 灏?float 鍥涜垗浜斿叆鍒?浣嶅皬鏁帮紙浠ouble绮惧害杩愮畻锛夛紝鐢ㄤ簬绱у噾JSON搴忓垪鍖?
// 鍑忓皬鍏冩暟鎹綋绉? 鎻愰珮璇诲啓鏁堢巼
static double round6(float v) {
  return std::round((double)v * 1e6) / 1e6;
}

// 缁熶竴鐨?ParticleSettings JSON 瑙ｆ瀽 (鎵€鏈夊湴鏂瑰叡鐢ㄥ悓涓€涓? 閬垮厤榛樿鍊间笉涓€鑷?
// 榛樿鍊兼潵鑷?ParticleSettings 缁撴瀯浣撳畾涔?
static particles::ParticleSettings parseParticleSettingsFromJson(const json &pj) {
    // #1762R20: 值初始化{}压栈残留padding — ParticleSettings含5个bool后各
    // 3字节padding为栈垃圾(实测每帧变化), 零初始化防御性清零
    particles::ParticleSettings ps{}; // 使用结构体默认值
    ps.active        = pj.value("active", ps.active);
    ps.preset        = pj.value("preset", ps.preset);
    ps.particleCount = pj.value("count", ps.particleCount);
    ps.windStrength  = pj.value("windStrength", ps.windStrength);
    // #1686i: 寮€鍙戦樁娈典笉鍏煎鏃ф椂閽熸。, 鐩存帴璇昏搴?~360掳(0=涓?椤烘椂閽?
    ps.windDirection = pj.value("windDirection", ps.windDirection);
    ps.turbulence    = pj.value("turbulence", ps.turbulence);
    ps.scope         = pj.value("scope", ps.scope);
    ps.selectedType  = pj.value("selectedType", ps.selectedType);
    {
      // #1873R8(风主#8774): 动态类型(扩展注册)按名解析 — 数字id与会话注册
      // 序耦合(扩展缺席/注册顺序变化即悬空), 名字跨会话稳定:
      //   名字可解析 → selectedType=当前会话id(注册序无关);
      //   名字未注册(冷启动sidecar解析早于扩展lua注册) → 保留active/名字/
      //     id原样 — register_type注册成功时按名扫描复活+重建当前媒体发射器
      //     (旧版此处烘焙active=false: 重存即永久失活, 且冷启动无"重开图"
      //     动作=扩展在场也永无发射器);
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
    ps.paramGravity  = 9.8f;  // 鍥哄畾甯搁噺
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
    // v38: 鑷畾涔夐鑹?
    ps.useCustomColor = pj.value("useCustomColor", ps.useCustomColor);
    // v37: 鍚勫悜寮傛€?(鏃у瓨妗ey涓篺resnel*, 鍏煎璇诲彇)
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
    // 娉曠嚎璐村浘
    ps.normalMapEnabled = pj.value("normalMapEnabled", ps.normalMapEnabled);
    ps.normalStrength = pj.value("normalStrength", ps.normalStrength);
    // v40: 鍏叡鏂瑰悜鍏夌収
    ps.lightDirRoll  = pj.value("lightDirRoll", ps.lightDirRoll);
    ps.lightDirPitch = pj.value("lightDirPitch", ps.lightDirPitch);
    ps.lightDirStr   = pj.value("lightDirStr", ps.lightDirStr);
    ps.envAmbientCoef = pj.value("envAmbientCoef", ps.envAmbientCoef);
    ps.stardustEnabled = pj.value("stardustEnabled", ps.stardustEnabled);
    // #1962: 模型自选数量列表(旧档无字段=随机模式; 负值钳0/长度截断到容量)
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

// 鎻愬彇鐩綍璺緞锛堜笉鍚枃浠跺悕锛?
static std::string getDir(const std::string &path) {
  size_t pos = path.find_last_of("\\/");
  return (pos != std::string::npos) ? path.substr(0, pos) : "";
}

// 鎻愬彇鏂囦欢鍚?
static std::string getFilename(const std::string &path) {
  size_t pos = path.find_last_of("\\/");
  return (pos != std::string::npos) ? path.substr(pos + 1) : path;
}

// 鏋勯€犳柊鏍煎紡鎷嗗垎璺緞: {dir}/.fcc_cache/{filename}.fcc.json
static std::string getFccCacheJsonPath(const std::string &imagePath) {
  std::string dir = getDir(imagePath);
  std::string fname = getFilename(imagePath);
  std::string cacheDir = dir.empty() ? ".fcc_cache" : (dir + "/.fcc_cache");
  return cacheDir + "/" + fname + ".fcc.json";
}

// 鏋勯€犳棫鐗?fcc.json 鐩綍涓嬬殑 .fcc_cache 璺緞锛堢敤浜庣洰褰曢亶鍘嗭級
static std::string getFccCacheDir(const std::string &imagePath) {
  std::string dir = getDir(imagePath);
  return dir.empty() ? ".fcc_cache" : (dir + "/.fcc_cache");
}

// Windows UTF-8 璺緞杈呭姪: 鎵撳紑 ifstream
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

// Windows UTF-8 璺緞杈呭姪: 鎵撳紑 ofstream (鍏堟竻闄ら殣钘忓睘鎬?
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

// fs::path 鈫?UTF-8 string锛氱敱 str_convert.h 鎻愪緵锛堜簨鍔?1631 Q2 鏀舵暃锛?
#include "str_convert.h"
using namespace fcc;

// 璁剧疆鏂囦欢闅愯棌灞炴€?(Windows)
static void setFileHidden(const std::string &path) {
#ifdef _WIN32
  SetFileAttributesW(fs::path(fs::u8path(path)).wstring().c_str(),
                     FILE_ATTRIBUTE_HIDDEN);
#else
  std::error_code ec;
  fs::permissions(fs::u8path(path), fs::perms::hidden, fs::perm_options::add, ec);
#endif
}

// 鑾峰彇褰撳墠 Unix 鏃堕棿鎴?(绉?
static json loadImageJsonObj(const std::string &imagePath);

static int64_t getCurrentTimestamp() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// 浠庢媶鍒嗘枃浠惰鍙栨寚瀹氬浘鐗囩殑鏃堕棿鎴?
// 鏃犳椂闂存埑瑙嗕负鑰佹暟鎹?(ts=0)
static int64_t getImageTimestampFromFccJson(const std::string &imagePath) {
  json jroot = loadImageJsonObj(imagePath);
  if (jroot.is_object() && jroot.contains("ts") && jroot["ts"].is_number())
    return jroot["ts"].get<int64_t>();
  return 0;
}

// 鎷嗗垎鏂囦欢鏄惁鍚鍥剧殑鐢ㄦ埛缂栬緫绾挎/鐗╃悊銆?
// save() 鍙啓 json銆佷笉鏀瑰浘鐗囨枃浠?鈫?鑻?json 鏈?curves/physics, 蹇呴』浼樺厛浜?
// 鍙兘杩囨湡鐨勬枃浠跺唴宓屽厓鏁版嵁 (鍚﹀垯姘撮潰 objectKind 绛夋敼鍔ㄥ姞杞藉悗涓㈠け)銆?
static bool fccJsonHasOverlayEdits(const std::string &imagePath) {
  json jroot = loadImageJsonObj(imagePath);
  if (!jroot.is_object())
    return false;
  return jroot.contains("curves") || jroot.contains("physics") ||
         jroot.contains("undo") || jroot.contains("redo") ||
         jroot.contains("settings") || // #8523: 设置(阴影/背景音乐)也是用户编辑
         jroot.contains("particles") || jroot.contains("particle");
}

// 搴忓垪鍖栨洸绾挎暟缁?
static json curvesToJsonObj(const std::vector<BezierCurve> &curves) {
  json arr = json::array();
  for (const auto &c : curves) {
    json anchors = json::array();
    for (const auto &a : c.anchors)
      anchors.push_back({round6(a.x), round6(a.y)});
    json cobj = {{"anchors", anchors}};
    // 鐭╁舰绾挎鏍囧織
    if (c.isRect)
      cobj["isRect"] = true;
    // 灞€閮ㄧ墿浣撳睘鎬?(榛樿甯冩枡涓嶅啓涔熷彲, 闈為粯璁ゆ墠鍐欎互淇濇寔鏃ф。绠€娲?鈥?缁熶竴鍐欏嚭渚夸簬缂栬緫)
    cobj["objectKind"] = (int)c.objectKind;
    // 绾挎鐙珛鐗╃悊鍙傛暟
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

// 鍙嶅簭鍒楀寲鏇茬嚎鏁扮粍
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
    // 鐭╁舰绾挎鏍囧織
    curve.isRect = cj.value("isRect", false);
    // #1708: 鏃ф。4瑙抜sRect 鈫?姣忕洿瑙?鎺у埗鐐圭殑璐濆灏旂粨鏋?绮剧‘鐩磋, 绂佹姌绾?
    if (curve.isRect && curve.anchors.size() == 4)
      curve.anchors = rectCornerBezierAnchors(curve.anchors);
    // 灞€閮ㄧ墿浣撳睘鎬?
    {
      int k = cj.value("objectKind", (int)kDefaultObjectKind);
      curve.objectKind = objectKindFromInt(k);
    }
    // 绾挎鐙珛鐗╃悊鍙傛暟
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

// #1818: 粒子设置列表序列化 (持久化数据基准 — 撤销快照与imageParticles同源)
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
    // #1873R8(风主#8774): 动态类型追加名字持久化 — 数字id与会话注册序耦合,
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
    // #1962: 模型自选数量列表(仅非空时写; 全0=随机模式不写字段省空间)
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

// #1818: 粒子设置列表反序列化 ("particles"数组; 空数组/非数组返回空)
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

// #1818: 撤销快照序列化 — 新格式=对象{curves,particles}; 旧版条目(仅曲线)
// 保持纯曲线数组格式 (旧档fcc.json可读)
static json snapshotToJsonObj(const OverlayState::OverlaySnapshot &snap) {
  if (!snap.hasParticles)
    return curvesToJsonObj(snap.curves);
  json obj = json::object();
  obj["curves"] = curvesToJsonObj(snap.curves);
  obj["particles"] = particlesListToJson(snap.particles);
  return obj;
}

// #1818: 撤销快照反序列化 — 兼容旧格式(纯曲线数组)与新格式(对象{curves,particles})
static OverlayState::OverlaySnapshot snapshotFromJson(const json &snap) {
  OverlayState::OverlaySnapshot s;
  if (snap.is_array()) {
    s.curves = curvesFromJsonObj(snap); // 旧版条目: 仅曲线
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

// 杈呭姪: 涓哄崟寮犲浘鐗囨瀯寤?JSON 瀵硅薄 (渚?saveToJson 鍜?saveToMetadata 鍏辩敤)
// 杩斿洖鐨?json 鍖呭惈 ts/rotation/curves/undo/redo/physics/airwave/music_cover_label/particles
// includeUndoRedo=false 鏃舵帓闄?undo/redo (鐢ㄤ簬鍐欏叆鍥剧墖鍏冩暟鎹?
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
  // P7: meta_version 恒写当前版本（.fcc.json sidecar / 内嵌元数据同构；
  // 读取端 loadImageJsonObj/loadFromJson 经 compat::migrateImageMeta 升级）
  imgObj["meta_version"] = compat::kImageMetaVersion;

  // rotation
  if (rotations) {
    auto rit = rotations->find(imagePath);
    if (rit != rotations->end())
      imgObj["rotation"] = rit->second;
  }

  // #2038 左右翻转 (仅true时写, 保持JSON干净; 路径规范化同vr_stereo_mode)
  if (overlay->flipHFor(imagePath))
    imgObj["flipH"] = true;

  // #1863 VR立体模式 (仅非0时写, 保持JSON干净)。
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

  // undo/redo (浠呭綋鍓嶅浘鐗?
  if (includeUndoRedo) {
    if (!undoStack.empty())
      imgObj["undo"] = historyToJsonObj(undoStack);
    if (!redoStack.empty())
      imgObj["redo"] = historyToJsonObj(redoStack);
  }

  // physics (鏈浘鐗╃悊鍙傛暟)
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

  // 澹版氮鍙傛暟 (鐙珛浜巔hysics, 鍗充娇physics.active=false涔熷彲鏈夊０娴缃?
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

  // #8523: 设置 (阴影/背景音乐, 独立于physics, 即使physics.active=false也可有)
  // #1881: 增加隐藏/顶置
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

  // particle settings 鍒楄〃 (#1818: 复用particlesListToJson, 与撤销快照同源)
  auto pit2 = imageParticles.find(imagePath);
  if (pit2 != imageParticles.end() && !pit2->second.empty())
    imgObj["particles"] = particlesListToJson(pit2->second);

  return imgObj;
}

// 杈呭姪: 浠?.fcc_cache 鎷嗗垎鏂囦欢璇诲彇鍗曞紶鍥剧墖鐨?JSON 瀵硅薄
// 杩斿洖鐨?json 鏄浘鐗囩骇鍒殑瀵硅薄 (涓嶅惈 images 鍖呰９灞?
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

  // 鏋勫缓褰撳墠鍥剧墖鐨?JSON 瀵硅薄 (鍙啓褰撳墠鍥剧墖)
  int64_t nowTs = getCurrentTimestamp();
  json imgObj = buildImageJsonObj(this, imagePath, nowTs, true);

  // 鍐欐枃浠?
  std::ofstream f = openUtf8Ofstream(cachePath);
  if (!f) {
    dbgPrint("[Overlay] saveToJson: FAILED to open %s\n", cachePath.c_str());
    return;
  }
  f << imgObj.dump(2);
  f.close();

  // 璁剧疆闅愯棌灞炴€?
  setFileHidden(cachePath);
  dbgPrint("[Overlay] saveToJson: wrote %s\n", cachePath.c_str());
}

// 杈呭姪: 瑙ｆ瀽鍗曚釜鍥剧墖鐨?JSON 瀵硅薄骞跺～鍏呭埌 OverlayState 鎴愬憳涓?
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

  // #2038 左右翻转 (false/缺失=擦除条目; fullImgPath已是正斜杠)
  if (imgObj.contains("flipH")) {
    bool flip = imgObj["flipH"].get<bool>();
    setFlipHFor(fullImgPath, flip);
  }

  // #1863 VR立体模式 (0或缺失=关闭, 不建条目)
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

  // undo/redo (浠呭綋鍓嶅浘鐗? #1818: 兼容旧版纯曲线数组与新版{curves,particles}对象)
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

  // physics (鏈浘鐗╃悊鍙傛暟)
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

  // 澹版氮鍙傛暟 (鐙珛airwave鑺? 鍗充娇physics.active=false涔熷彲鏈夊０娴缃?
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

  // #8523: 设置 (阴影/背景音乐, 独立settings节 — 即使physics.active=false也可有)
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
      pp.hidden = st.value("hidden", false);   // #1881
      pp.topmost = st.value("topmost", false); // #1881
    }
  }

  // music cover label
  if (imgObj.contains("music_cover_label")) {
    musicCoverLabels[fullImgPath] = imgObj["music_cover_label"].get<std::string>();
  }

  // particle settings 鍒楄〃 (鏀寔澶氫釜绮掑瓙閰嶇疆; 鍚戝悗鍏煎鏃х殑鍗?"particle" 瀵硅薄)
  {
    std::vector<particles::ParticleSettings> vec;
    if (imgObj.contains("particles") && imgObj["particles"].is_array()) {
      for (const auto &pj : imgObj["particles"])
        if (pj.is_object()) vec.push_back(parseParticleSettingsFromJson(pj));
    } else if (imgObj.contains("particle") && imgObj["particle"].is_object()) {
      vec.push_back(parseParticleSettingsFromJson(imgObj["particle"]));
    }
    if (!vec.empty()) {
      std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);   // #1778-R6
      imageParticles[fullImgPath] = std::move(vec);
    }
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

// 浠呬粠 .fcc_cache 鎷嗗垎鏂囦欢鍔犺浇褰撳墠鍥剧墖鐨?undo/redo
void OverlayState::loadUndoRedoFromJson(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  std::string fname = getFilename(imagePath);

  // 浣跨敤缁熶竴杈呭姪鍑芥暟璇诲彇鍗曞紶鍥剧墖鐨?JSON 瀵硅薄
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

// 鍏冩暟鎹簭鍒楀寲 (鍗曞紶鍥剧墖) 鈥?浣跨敤 nlohmann/json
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
  // 娉ㄦ剰: undo/redo 涓嶅啓鍏ュ浘鐗囧厓鏁版嵁, 浠呮寔涔呭寲鍒?.fcc.json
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
    // 澹版氮 (鍏冩暟鎹腑涔熶繚瀛樺０娴弬鏁?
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
    // physics.active=false 浣嗘湁airwave璁剧疆: 鍙啓澹版氮鍙傛暟鍒皃hysics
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
  // #8523: 设置 (阴影/背景音乐, 独立settings节 — 即使physics.active=false也可有)
  // #1881: 增加隐藏/顶置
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
  // 绮掑瓙璁剧疆: 淇濆瓨鎵€鏈塻lots鍒板厓鏁版嵁 (闄ndo/redo澶栫殑瀹屾暣鏁版嵁)
  if (particleList && !particleList->empty()) {
    // 澶歴lot: 淇濆瓨涓?particles"鏁扮粍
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
      // #1873R8(风主#8774): 动态类型名字持久化(同particlesListToJson)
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
    // 鍏煎: 鍚屾椂鍐?particle"(绗竴涓猻lot)
    obj["particle"] = parr[0];
  } else if (particle) {
    // 鍗晄lot鍏煎妯″紡
    json p;
    p["active"] = particle->active;
    p["preset"] = particle->preset;
    p["count"] = particle->particleCount;
    p["windStrength"] = round6(particle->windStrength);
    p["windDirection"] = round6(particle->windDirection);
    p["turbulence"] = round6(particle->turbulence);
    p["scope"] = particle->scope;
    p["selectedType"] = particle->selectedType;
    // #1873R8(风主#8774): 动态类型名字持久化(同particlesListToJson)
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
  // 娉ㄦ剰: undo/redo 涓嶅啓鍏ュ浘鐗囧厓鏁版嵁, 浠呮寔涔呭寲鍒?.fcc.json
  return obj.dump();
}

// 瑙ｆ瀽鍗曞紶鍥剧墖鐨勫厓鏁版嵁JSON
// outUndo/outRedo 淇濈暀鐢ㄤ簬妫€娴嬪苟杩佺Щ鏃х増鍏冩暟鎹腑鐨?undo/redo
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

  // #2038 左右翻转 (内嵌元数据与sidecar同构)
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

  // 鐗╃悊鍙傛暟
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
      // 澹版氮 (鍏冩暟鎹腑鐨勫０娴弬鏁?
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

  // 鐙珛airwave鑺?(鍗充娇physics.active=false涔熷彲鏈夊０娴缃?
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

  // #8523: 独立settings节 (阴影/背景音乐, 即使physics.active=false也可有)
  // #1881: 增加隐藏/顶置
  if (root.contains("settings") && outPhysics) {
    const auto &st = root["settings"];
    if (st.is_object()) {
      outPhysics->settingsActive = true;
      outPhysics->shadow = st.value("shadow", true);
      outPhysics->bgmPath = st.value("bgmPath", std::string());
      outPhysics->bgmVolume = st.value("bgmVolume", 60);
      outPhysics->hidden = st.value("hidden", false);   // #1881
      outPhysics->topmost = st.value("topmost", false); // #1881
    }
  }

  // 绮掑瓙璁剧疆 (瀹屾暣鍙傛暟闆? 鍚戝悗鍏煎)
  if (root.contains("particle") && outParticle) {
    const auto &pj = root["particle"];
    if (pj.is_object()) {
      *outParticle = parseParticleSettingsFromJson(pj);
    }
  }


  return true;
}

// ============================================================================
// save 鈥?鏁版嵁鍙寔涔呭寲鍒?.fcc.json锛屼笉鑷姩淇敼鐢ㄦ埛鍥剧墖鏂囦欢
// 鐢ㄦ埛鍙€氳繃鍙抽敭鑿滃崟"淇濆瓨鍒版枃浠跺厓鏁版嵁"涓诲姩鍐欏叆鍥剧墖鍏冩暟鎹?
// ============================================================================

void OverlayState::save(const std::string &imagePath) const {
  if (imagePath.empty())
    return;
  // 鍘熷垯: fcc 涓嶈嚜鍔ㄤ慨鏀圭敤鎴风殑鍘熷鍥剧墖/瑙嗛/闊充箰鏂囦欢
  // 鎵€鏈夋暟鎹彧鎸佷箙鍖栧埌 .fcc.json
  saveToJson(imagePath);
}

// ============================================================================
// saveToMetadata 鈥?灏嗗綋鍓嶅浘鐗囩殑 curves/physics/rotation 鍐欏叆鍥剧墖鏂囦欢鍏冩暟鎹?
// 鐢ㄤ簬灏嗘暟鎹?鐑樼剻"鍒板浘鐗囨枃浠朵腑锛屽湪 .fcc.json 涓嶅彲鐢ㄦ椂浠嶅彲鍔犺浇
// ============================================================================

bool OverlayState::saveToMetadata(const std::string &imagePath) const {
  if (imagePath.empty())
    return false;

  // 鍐呭祵灏侀潰璺緞鏃犳硶鍐欏叆鏂囦欢鍏冩暟鎹?
  bool isEmbeddedKey = imagePath.find('#') != std::string::npos ||
                       imagePath.find("embedded://") == 0;
  if (isEmbeddedKey)
    return false;

  // #7407: .fcc鏂囦欢 鈥?鍐欏唴宓宮etadata.json(缂栬緫鍣ㄤ繚瀛樻椂鍚屾簮; 鏇茬嚎/鐗╃悊鐑樼剻杩沠cc)
  {
    std::string ext = imagePath;
    auto dotPos = ext.find_last_of('.');
    if (dotPos != std::string::npos) {
      ext = ext.substr(dotPos);
      for (auto &c : ext) c = (char)tolower((unsigned char)c);
      if (ext == ".fcc") {
        saveToJson(imagePath);   // 鍏堣惤sidecar纭繚鏁版嵁鏈€鏂?
        json imgObj = loadImageJsonObj(imagePath);
        if (imgObj.empty()) return false;
        imgObj.erase("undo");
        imgObj.erase("redo");
        bool ok = fcp::writeFcpMetadata(imagePath, imgObj.dump());
        dbgPrint("[鍏冩暟鎹甝 saveToMetadata(fcp) %s: %s (JSON闀垮害=%zu)\n",
                 ok ? "鎴愬姛" : "澶辫触", imagePath.c_str(), imgObj.dump().size());
        return ok;
      }
    }
  }

  // 妫€鏌ユ牸寮忔槸鍚︽敮鎸?
  if (!image_meta::supportsMetadata(imagePath))
    return false;

  // 鍏堜繚瀛樺埌 .fcc_cache 鎷嗗垎鏂囦欢纭繚鏁版嵁鏈€鏂?
  saveToJson(imagePath);

  // 璇诲彇褰撳墠鍥剧墖鏁版嵁 (鎺掗櫎undo/redo), 鍐欏叆鍏冩暟鎹?
  json imgObj = loadImageJsonObj(imagePath);
  if (imgObj.empty()) {
    dbgPrint("[鍏冩暟鎹甝 saveToMetadata: 鏃?%s 鐨勯厤缃暟鎹甛n", imagePath.c_str());
    return false;
  }

  // 鎻愬彇褰撳墠鍥剧墖鐨勬暟鎹? 鎺掗櫎undo/redo
  imgObj.erase("undo");
  imgObj.erase("redo");

  std::string jsonStr = imgObj.dump();
  bool ok = image_meta::writeMeta(imagePath, jsonStr);
  if (ok) {
    dbgPrint("[鍏冩暟鎹甝 saveToMetadata 鎴愬姛: %s (鏁版嵁瀛楁鏁?%d, JSON闀垮害=%zu)\n",
             imagePath.c_str(), (int)imgObj.size(), jsonStr.size());
  } else {
    dbgPrint("[鍏冩暟鎹甝 saveToMetadata 澶辫触: %s\n", imagePath.c_str());
  }
  return ok;
}

// ============================================================================
// load 鈥?鍏冩暟鎹紭鍏? .fcc.json鍥為€€
// ============================================================================

void OverlayState::load(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  undoStack.clear();
  redoStack.clear();

  // 妫€鏌ユ槸鍚︿负鍐呭祵灏侀潰:
  //   overlay key鍚?#', 濡?musicPath#CoverLabel 鎴?dir/#fcc.jpg
  //   鎴?embedded:// 鍗忚璺緞, 濡?embedded://fcc.jpg (鏃犲弬鏁板惎鍔?
  bool isEmbedded = false;
  std::string embeddedLabel;
  {
    size_t pos = imagePath.find('#');
    if (pos != std::string::npos) {
      isEmbedded = true;
      embeddedLabel = imagePath.substr(pos + 1);
    }
    // embedded:// 鍗忚璺緞 (鏃犲弬鏁板惎鍔ㄦ椂鐨勫唴宓屾樉绀?
    static const std::string EMBEDDED_PROTO = "embedded://";
    if (!isEmbedded && imagePath.size() > EMBEDDED_PROTO.size() &&
        imagePath.compare(0, EMBEDDED_PROTO.size(), EMBEDDED_PROTO) == 0) {
      isEmbedded = true;
      embeddedLabel = imagePath.substr(EMBEDDED_PROTO.size());
    }
  }

  // 1a. 鍐呭祵灏侀潰: 鎷嗗垎鏂囦欢浼樺厛(鐢ㄦ埛缂栬緫), 鍐呭祵鍏冩暟鎹洖閫€(鍑哄巶榛樿)
  if (isEmbedded) {
    // 鍏堟鏌ユ媶鍒嗘枃浠舵槸鍚︽湁褰撳墠鍥剧墖鐨勬暟鎹紙鐢ㄦ埛缂栬緫杩囩殑鏁版嵁瀛樿繖閲岋級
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

    // 璇诲彇鍐呭祵灏侀潰鍏冩暟鎹強鍏舵椂闂存埑
    // 瀵逛簬绋嬪簭鍐呯疆 fcc.jpg: 浼樺厛浣跨敤鍐呯疆 .fcc.json 鍏冩暟鎹?(姣?JPEG APP娈垫洿鍑嗙‘)
    // 瀵逛簬鍏朵粬灏侀潰(闊充箰鍐呭祵): 浠庡浘鐗囧師濮嬫暟鎹彁鍙?APP 娈靛厓鏁版嵁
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
        // 闊充箰鍐呭祵灏侀潰: 浠庡浘鐗囧師濮嬪瓧鑺傝鍙?JPEG APP娈?/ PNG tEXt 鍏冩暟鎹?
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

    // 鏃堕棿鎴虫瘮杈? jsonTs >= embeddedMetaTs 鈫?浣跨敤 .fcc.json (鍚戝悗鍏煎鏃爐s鐨勮€佹暟鎹?
    if (hasJsonData && jsonTs >= embeddedMetaTs) {
      dbgPrint("[鍏冩暟鎹甝 鍐呭祵灏侀潰'%s': 浣跨敤.fcc.json(鐢ㄦ埛缂栬緫, jsonTs=%lld metaTs=%lld)\n",
               embeddedLabel.c_str(), (long long)jsonTs, (long long)embeddedMetaTs);
      loadFromJson(imagePath);
      return;
    }

    // .fcc.json 鏃犳暟鎹垨鍏冩暟鎹洿鏂?鈫?浠庡唴宓屽厓鏁版嵁璇诲彇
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
        // 棰濆瑙ｆ瀽 particles 鏁扮粍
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
          dbgPrint("[鍏冩暟鎹甝 鍐呭祵灏侀潰'%s': 浠庡厓鏁版嵁鍔犺浇鎴愬姛 (curves=%zu particles=%zu)\n",
                   embeddedLabel.c_str(), curves.size(), loadedParticlesList.size());
          if (hasRotation && rotations) {
            (*rotations)[imagePath] = rotation;
            std::string rawKey = imagePath;
            for (auto &c : rawKey)
              if (c == '/')
                c = '\\';
            (*rotations)[rawKey] = rotation;
          }
          setFlipHFor(imagePath, loadedFlipH);   // #2038
          if (!curves.empty()) {
            imageCurves[imagePath] = std::move(curves);
          }
          // undo/redo 涓嶄粠鍐呭祵鍏冩暟鎹姞杞? 鑰屾槸浠庢媶鍒嗘枃浠跺姞杞?
          loadUndoRedoFromJson(imagePath);
          if (loadedPhysics.active || loadedPhysics.airwaveActive ||
              loadedPhysics.settingsActive)
            imagePhysics[imagePath] = loadedPhysics;
          // particle settings: prefer "particles" array, fallback single "particle"
          {
            std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);   // #1778-R6
            if (!loadedParticlesList.empty())
              imageParticles[imagePath] = std::move(loadedParticlesList);
            else if (loadedParticle.preset >= 0)
              imageParticles[imagePath] = {loadedParticle};
          }
          return;
        }
      }
    }
    // 鍐呭祵鍏冩暟鎹篃鏃犳暟鎹?鈫?鏈€鍚庡洖閫€鍒版媶鍒嗘枃浠?
    loadFromJson(imagePath);
    return;
  }

  // 1b. 鏅€氭枃浠? 灏濊瘯浠庡浘鐗囧厓鏁版嵁璇诲彇 (curves/rotation/physics/particles)
  //     undo/redo 涓嶄粠鍏冩暟鎹鍙? 鑰屾槸浠庢媶鍒嗘枃浠惰鍙?
  //     save() 鍙啓鎷嗗垎鏂囦欢 鈫?鑻?json 宸叉湁璇ュ浘 curves/physics, 浼樺厛浜?
  //     鍙兘杩囨湡鐨勬枃浠跺唴宓屽厓鏁版嵁 (涓庡唴宓屽皝闈㈣矾寰勪竴鑷?銆?
  //     鏃堕棿鎴虫瘮杈? 鏂扮増鏈€氳繃 ts 鍒ゆ柇鍝釜鏁版嵁婧愭洿鏂?(鏃?ts 瑙嗕负鑰佹暟鎹?ts=0)銆?
  bool jsonHasEdits = fccJsonHasOverlayEdits(imagePath);
  int64_t jsonTs = jsonHasEdits ? getImageTimestampFromFccJson(imagePath) : 0;

  // 鍏堣鍙栨枃浠跺厓鏁版嵁 (涓€娆¤鍙? 鍚屾椂鐢ㄤ簬鏃堕棿鎴虫瘮杈冨拰鏁版嵁瑙ｆ瀽)
  // #7407: .fcc鏂囦欢璇诲唴宓宮etadata.json(缂栬緫鍣ㄤ繚瀛樻椂鑷姩宓屽叆鐨?fcc.json鏁版嵁)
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
        meta = fcp::loadFcpMetadata(imagePath);   // ZIP杞婚噺璇?闆跺儚绱犺В鐮?
    }
  }

  // 浠庡厓鏁版嵁涓彁鍙栨椂闂存埑
  int64_t metaTs = 0;
  if (!meta.empty()) {
    json metaPeekRoot;
    try { metaPeekRoot = json::parse(meta); } catch(...) {}
    if (metaPeekRoot.is_object() && metaPeekRoot.contains("ts") &&
        metaPeekRoot["ts"].is_number())
      metaTs = metaPeekRoot["ts"].get<int64_t>();
  }

  // 鏃堕棿鎴虫瘮杈? 鎷嗗垎鏂囦欢鏇存柊鎴栫浉绛?鈫?浣跨敤鎷嗗垎鏂囦欢 (淇濇寔鍚戝悗鍏煎)
  if (jsonHasEdits && jsonTs >= metaTs) {
    dbgPrint("[鍏冩暟鎹甝 '%s': 浣跨敤鎷嗗垎鏂囦欢(浼樺厛浜庡浘鐗囧厓鏁版嵁, jsonTs=%lld metaTs=%lld)\n",
             getFilename(imagePath).c_str(), (long long)jsonTs, (long long)metaTs);
    loadFromJson(imagePath);
    return;
  }
  if (!meta.empty()) {
      int rotation = 0;
      bool hasRotation = false;
      bool loadedFlipH = false;
      std::vector<BezierCurve> curves;
      std::vector<std::vector<BezierCurve>> undoHist, redoHist; // 仅用于迁移检测
      PhysicsParams loadedPhysics;
      // 额外: 从元数据解析 particles 数组
      std::vector<particles::ParticleSettings> loadedParticlesList;
      ensurePhysicsDefaults();
      loadedPhysics = s_physicsDefaults;
      particles::ParticleSettings loadedParticle;
      if (parseSingleImageMeta(meta, rotation, hasRotation, curves, &undoHist,
                               &redoHist, &loadedPhysics, &loadedParticle,
                               &loadedFlipH)) {
        // 棰濆: 瑙ｆ瀽鍏冩暟鎹腑鐨?"particles" 鏁扮粍 (澶歴lot瀹屾暣绮掑瓙鍒楄〃)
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
        // 鍏冩暟鎹负绌猴紙濡?{}锛夎鏄庢暟鎹凡杩佺Щ鍒?.fcc.json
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
          setFlipHFor(imagePath, loadedFlipH);   // #2038
          if (!curves.empty() || loadedPhysics.active || loadedPhysics.airwaveActive) {
            // 鍏冩暟鎹湁 curves/physics/airwave 鈫?浣跨敤鍏冩暟鎹紝浠?.fcc.json 琛ュ厖 undo/redo
            if (!curves.empty())
              imageCurves[imagePath] = std::move(curves);
            if (loadedPhysics.active || loadedPhysics.airwaveActive ||
                loadedPhysics.settingsActive)
              imagePhysics[imagePath] = loadedPhysics;
            // 绮掑瓙璁剧疆: 鍏冩暟鎹腑鐨刾articles鏁扮粍浼樺厛, 鍏舵鍗昿article瀵硅薄
            {
              std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);   // #1778-R6
              if (!loadedParticlesList.empty())
                imageParticles[imagePath] = std::move(loadedParticlesList);
              else if (loadedParticle.preset >= 0)
                imageParticles[imagePath] = {loadedParticle};
            }
            loadUndoRedoFromJson(imagePath);
            // 鎷嗗垎鏂囦欢涓殑particles璁剧疆浼樺厛(鐢ㄦ埛鏈€鏂扮紪杈?
            {
              json imgObj = loadImageJsonObj(imagePath);
              if (imgObj.is_object() && !imgObj.empty()) {
                // 鏂版牸寮? "particles"鏁扮粍 (鏀寔澶歴lot)
                if (imgObj.contains("particles") && imgObj["particles"].is_array()) {
                  std::vector<particles::ParticleSettings> vec;
                  for (const auto &pj : imgObj["particles"])
                    if (pj.is_object()) vec.push_back(parseParticleSettingsFromJson(pj));
                  if (!vec.empty()) {
                    std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);   // #1778-R6
                    imageParticles[imagePath] = std::move(vec);
                  }
                }
                // 鏃ф牸寮? "particle"鍗曞璞?(鍚戝悗鍏煎)
                else if (imgObj.contains("particle") && imgObj["particle"].is_object()) {
                  std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);   // #1778-R6
                  imageParticles[imagePath] = {parseParticleSettingsFromJson(imgObj["particle"])};
                }
              }
            }
          } else {
            // 鍏冩暟鎹彧鏈?rotation 鈫?curves/physics/undo/redo 閮藉湪 .fcc.json
            // loadFromJson 鍔犺浇鍏ㄩ儴锛堝惈 undo/redo锛夛紝涓嶅啀鍗曠嫭鍔犺浇 undo/redo
            loadFromJson(imagePath);
          }

          // 杩佺Щ: 濡傛灉鍏冩暟鎹腑鏈夋棫鐗?undo/redo, 杞Щ鍒版媶鍒嗘枃浠?
          // (涓嶄慨鏀瑰浘鐗囨枃浠讹紝鍙皢 undo/redo 鎸佷箙鍖栧埌鎷嗗垎鏂囦欢)
          if (!undoHist.empty() || !redoHist.empty()) {
            dbgPrint("[鍏冩暟鎹甝 妫€娴嬪埌鏃х増 undo/redo, 姝ｅ湪杩佺Щ鍒版媶鍒嗘枃浠禱n");
            // 濡傛灉鎷嗗垎鏂囦欢娌℃湁鏁版嵁, 浣跨敤鍏冩暟鎹腑鐨勬棫鐗?undo/redo
            // (#1818: 旧版快照=纯曲线数组 → 转换为仅曲线条目 hasParticles=false)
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
            // 鎸佷箙鍖?undo/redo 鍒版媶鍒嗘枃浠?(涓嶄慨鏀瑰浘鐗囨枃浠?
            saveToJson(imagePath);
          }

          return;
        }
        // 鍏冩暟鎹棤鏁版嵁锛岀户缁皾璇曟媶鍒嗘枃浠?
      }
    }

  // 2. 鍥為€€鍒版媶鍒嗘枃浠?
  loadFromJson(imagePath);
}

// ============================================================================
// 鍧愭爣杞崲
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
  // #2038: 翻转渲染完成的FB(镜像轴=图像中心, 同旋转绕中心语义) —
  // 曲线在ImGui层(翻转后)绘制, 需对最终屏幕坐标做同一镜像以贴合内容
  if (flipH)
    outX = 2.0f * centerX - outX;
  return ImVec2(outX, centerY + ry);
}

ImVec2 screenToNormalized(const ImVec2 &spos, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg,
                          bool flipH) {
  // #2038: FB镜像的逆 — 先把屏幕坐标按图像中心镜像回未翻转渲染空间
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
// 鏇茬嚎鎷熷悎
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
// #8262 (风主指令): 手绘复杂曲线精确拟合 — 拐点计数 + 最少控制点贝塞尔拟合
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
  // (开放RDP强制保留链端点; 任意闭合环必须拆链才能保证最少+精确, 同#1741)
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
  // 硬上限(#8262: ≤256): eps×1.35 迭代重简化直至达标 — RDP eps 单调递增
  // 保证收敛, 精度逐级让位于控制点预算 (#1743 同源方案)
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
// #1743: 自动匹配轮廓性能基础设施 — 并行for + 精确欧氏距离变换(EDT) + span填充
// ============================================================================

// 轻量并行for (动态调度, 线程数=hardware_concurrency, 8线程指令#8258):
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
// 替换旧chamfer两遍扫描 — 精度更高且两相位均可按列/按行并行 #1743)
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

// #1743: 扫描线span填充 — 大区域4邻域flood fill优化。逐像素BFS的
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
// #1695: 鑷姩鍖归厤杞粨 鈥?Ramer-Douglas-Peucker 绠€鍖?(渚?curveAutoFitContour)
// keep鏍囪淇濈暀鐐?(寮€鏀捐矾寰? 璋冪敤鏂硅礋璐ｉ棴鍚?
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
// #1741/#8254 (user directive): CR corner structuring — fewest anchors while
// staying exact. A sharp corner (turn angle >= cornerDeg) is expanded into the
// 4-anchor structure [inPoint, corner, corner, outPoint] (same rule as #1708
// rectCornerBezierAnchors: in/out points at 0.25x the shorter adjacent edge).
// Under centripetal Catmull-Rom the in-segment tangent is exactly along the
// incoming edge and the out-segment along the outgoing edge -> zero deviation
// on straight edges and corners. Gentle points are kept as-is (RDP already
// yields the minimal anchor set at the precision tolerance). Straight edges
// get ZERO middle anchors (4 collinear CR points reproduce the line exactly),
// so lines/simple arcs no longer accumulate redundant control points.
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
  // #1743: maxExpand>=0 时为角结构化预算 — 仅展开最尖锐的 maxExpand 个角
  // (每个角膨胀+3锚点), 总数≤硬上限下保留视觉最关键硬角; -1=旧行为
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
    // (never reaches the neighboring corner, never crosses — #1708 rule).
    const float d = 0.25f * std::min(lin, lout);
    out.push_back({c.x - dinx / lin * d, c.y - diny / lin * d}); // in-point
    out.push_back(c);                                            // corner x2
    out.push_back(c);
    out.push_back({c.x + doutx / lout * d, c.y + douty / lout * d}); // out
  }
  return out;
}

// ============================================================================
// #1736: 鑷姩鍖归厤杞粨 鈥?榄旀湳妫掕涔?+ 绾挎娉曠嚎鍚搁檮 (浠ュ師濮嬬嚎妗嗕负鍩虹鍖归厤)
// ============================================================================
// 鎬濊矾 (瀹瑰樊/缇藉寲/绮掑害鍙傛暟璇箟鍚屽浘鐗囩紪杈戞ā寮忛瓟鏈; 鍖归厤濮嬬粓鍥寸粫鍘熷绾挎):
//   1. 绾挎鈫掑儚绱犲杈瑰舰 (鐭╁舰4瑙掑崌绾ц礉濉炲皵瑙掔偣鍚嶤R閲囨牱; 鏇茬嚎Catmull-Rom閲囨牱)
//   2. 澶氳竟褰㈡壂鎻忕嚎鍏夋爡鍖?+ chamfer璺濈鍦?鈫?鍐呭垏鍦嗗績 = flood fill绉嶅瓙
//      (绾挎鍐呴儴鏈€娣卞, 閬垮厤绉嶅瓙钀藉湪鍑归櫡/杈圭紭/灏忓潡绾圭悊涓?
//   3. 瀹瑰樊 flood fill (4閭诲煙): 涓庣瀛愰鑹睷GBA閫氶亾宸钩鏂瑰拰 鈮?tolerance虏脳4
//   4. 缇藉寲: mask bbox灞€閮ㄥ彲鍒嗙楂樻柉妯＄硦 (sigma=radius/2, 鍚?featherSelection)
//   5. 浜屽€煎寲 >64 鈫?缂╂斁: 璺濈鍦?re-threshold
//      k=(scale-0.5)*2; k<0 鑵愯殌 distIn>-k脳maxIn (0=鏀剁缉鑷虫秷澶?;
//      k>0 鑶ㄨ儉 distOut鈮脳diag (1.0=鎵╁紶鑷冲叏鍥?
//   6. 鍙傝€冭矾寰? 绾挎娌垮姬闀縹2px绛夎窛瀵嗛泦閲囨牱
//   7. 娉曠嚎鍚搁檮(鍙屽噯鍒?: 姣忎釜閲囨牱鐐规部娉曠嚎卤R(绾挎bbox瀵硅绾棵?.15+缂╂斁浣嶇Щ)
//      鎼滅储 a) mask杈圭晫鏈€杩戝(瀹瑰樊/缇藉寲璇箟, 浜氬儚绱犱腑鐐瑰畾浣?
//           b) 鏃爉ask杈圭晫鏃跺洖閫€鐏板害姊害杈圭紭(鍘?1695涓夐噸鏉′欢, 淇濈収鐗囧彲鐢ㄦ€?
//      鍚搁檮鐜団墺40%鎵嶆垚鍔?鈥?缁撴灉涓庡師濮嬬嚎妗嗗己鍏宠仈,
//      绾挎闄勮繎鏃犱换浣曡竟鐣?濡傚宸繃澶ф墿鏁ｅ叏鍥?绾壊鍥?鏃跺垽澶辫触鍥為€€鍘熺姸
//   8. 绂荤兢鍓旈櫎(浣嶇Щ>3脳涓綅鏁板洖閫€) 鈫?鏈惛闄勭偣鏈€杩戝惛闄勫鎻掑€艰ˉ榻?鈫?
//      3鐐规粦鍔ㄥ钩婊懨? 鈫?RDP绠€鍖?绮掑害) 鈫?鐩搁偦閲嶅鐐瑰幓闄?鈫?闀跨洿杈圭粏鍒?鈫?涓婇檺192
//   9. 褰掍竴鍖栬緭鍑? 缁ф壙inverted/physics/objectKind; 鐭╁舰鈫掓洸绾?isRect=false)
// snapRatio = 鍚搁檮閲囨牱鐐规瘮渚?(0~1)
// 鎬ц兘: flood fill+璺濈鍙樻崲 O(W脳H) + 娉曠嚎鍚搁檮O(閲囨牱鐐姑桼),
//   1600脳1200 鍦嗗舰鍏ㄦ祦绋?~40ms, 婊戝潡鎷栧姩鍗虫椂鍒锋柊
bool curveAutoFitContour(const BezierCurve &inCurve, BezierCurve &outCurve,
                         const uint8_t *rgbaSrc, int Wsrc, int Hsrc,
                         const ContourFitParams &params, float *snapRatio) {
  if (snapRatio)
    *snapRatio = 0;
  if (!rgbaSrc || Wsrc <= 8 || Hsrc <= 8)
    return false;
  if (inCurve.anchors.size() < 3)
    return false;

  // ---- 1. 绾挎 鈫?鍍忕礌澶氳竟褰?------------------------------------------
  std::vector<ImVec2> poly;
  {
    std::vector<ImVec2> pixelAnchors;
    pixelAnchors.reserve(inCurve.anchors.size());
    for (auto &a : inCurve.anchors)
      pixelAnchors.push_back(ImVec2(a.x * (float)Wsrc, a.y * (float)Hsrc));
    // isRect: sampleClosedCurve 鍐呴儴鍗囩骇璐濆灏旇鐐瑰悗 CR 閲囨牱(鐩磋竟闆跺亸宸?;
    // 鏇茬嚎: Catmull-Rom 24娈?寮?
    poly = sampleClosedCurve(pixelAnchors, 24, inCurve.isRect);
    // 鍘婚櫎閫€鍖栭噸澶嶇偣 (鍚灏鹃棴鍚堥噸澶?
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

  // ---- chamfer涓ら亶鎵弿杩戜技娆ф皬璺濈 (m=杈撳叆mask; srcFg=婧愪负鍓嶆櫙闆嗗悎) ----
  // ---- 1b. 工作窗口限制 (#1743 性能) ---------------------------------------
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
  // #1743: 阶段耗时剖析 (FCC_FIT_PROF=1 时输出stderr, 生产零开销)
  auto profT0 = std::chrono::steady_clock::now();
  auto profStage = [&](const char *name) {
    if (!g_contourFitProf)
      return;
    auto t1 = std::chrono::steady_clock::now();
    fprintf(stderr, "[fit-prof %dx%d] %-9s %7.2fms\n", W, H, name,
            std::chrono::duration<double, std::milli>(t1 - profT0).count());
    profT0 = t1;
  };
  // ---- 距离变换: 精确欧氏EDT (#1743 替换chamfer两遍扫描) -----------------
  // Felzenszwalb下抛物线包络精确解, 两相位按列/按行并行; 语义不变:
  // chamfer(m, srcFg) = 各像素到最近 { m!=0 == srcFg } 集合元素的距离。
  auto chamfer = [&](const std::vector<uint8_t> &m, bool srcFg) {
    return cfEdt2d(m, srcFg, W, H);
  };

  profStage("1b-window");
  // ---- 2. 澶氳竟褰㈠厜鏍呭寲 + 璺濈鍦?鈫?鍐呭垏鍦嗗績 = flood fill绉嶅瓙 -----------
  int seedX = -1, seedY = -1;
  std::vector<uint8_t> inside((size_t)W * H, 0); // 绾挎鍐呭尯(3b鑳屾櫙閲囨牱鎺掗櫎鐢?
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
    auto dtrans = chamfer(inside, false); // inside鍐呭儚绱犲埌澶栭儴鐨勮窛绂?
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
      return false; // 澶氳竟褰㈠畬鍏ㄥ嚭鍥?閫€鍖?
  }

  profStage("2-raster");
  // ---- 3a. 灰度/亮度色度缓存 (#8208: 多维分析 → YCbCr亮度/色度分离;
  //      亮度差与色度差独立度量 银灰vs白底等仅亮度差"边界可分辩") --------
  // HSV多维权重 (#8245): 全0时与纯YCbCr判据行为完全一致
  const float hueW = std::clamp(params.hueWeight, 0.0f, 1.0f);
  const float satW = std::clamp(params.satWeight, 0.0f, 1.0f);
  const float valW = std::clamp(params.valWeight, 0.0f, 1.0f);
  const float hsvWsum = hueW + satW + valW;
  std::vector<float> grayMap((size_t)W * H);
  std::vector<float> cbMap((size_t)W * H); // Cb-128 [-128,127]
  std::vector<float> crMap((size_t)W * H); // Cr-128
  // HSV平面 (#8245) — #1743: 按需分配 (默认权重0时3张map+逐像素HSV换算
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
  // (#8245: 色相环距离(圆形度量)/饱和度差/明度差各自归一化后加权平均,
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
  // ---- 3. 瀹瑰樊 flood fill (4閭诲煙, YCbCr澶氱淮搴﹂噺) -----------------------
  const uint8_t *seedPx = rgba + ((size_t)seedY * W + seedX) * 4;
  float tol = std::max(params.tolerance, 0.0f);
  int tol2 = (int)(tol * tol);
  std::vector<uint8_t> mask((size_t)W * H, 0);
  {
    size_t si = (size_t)seedY * W + seedX;
    float sY = grayMap[si], sCb = cbMap[si], sCr = crMap[si];
    float sH = 0, sS = 0, sV = 0; // #1743: HSV map按需分配
    if (hsvWsum > 0.0f) {
      sH = hMap[si];
      sS = sMap[si];
      sV = vMap[si];
    }
    auto colorMatch = [&](int x, int y) {
      return yccDist2((size_t)y * W + x, sY, sCb, sCr, sH, sS, sV) <=
             (float)tol2;
    };
    // #1743: 颜色谓词图并行预计算 — BFS逐像素现算yccDist2(串行数百万次)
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

  // #1743: distIn(inside)共享缓存 — 3b与3d各需一次, EDT虽并行仍省~3ms
  std::vector<float> distInsideCache;
  // #1743: Sobel梯度(gx/gy)共享 — 3b生长准入与8.3-A法线搜索复用 (一次并行预计算)
  std::vector<float> sobelGx, sobelGy;


  profStage("3-fill");
  // ---- 3b. 鑳屾櫙鍒嗗壊琛ュ叏: 涓夎寖鍥寸患鍚堥噰鏍疯儗鏅壊 鈫?闈炶儗鏅尯骞跺叆鐩爣 -------
  // 閲囨牱鑼冨洿(#8208): a)绾挎绾挎潯璐┛鏉″甫(璺緞卤6px) b)绾挎澶栧寘鐭╁舰鐜甫
  // c)鍏ㄥ浘鍥涘懆杈圭紭鏉″甫 鈥?涓夋簮鍚堝苟鍙朢GB閫氶亾涓綅鏁?鑳屾櫙鑹?涓綅鏁版姉鍣?銆?
  // bgMask=YCbCr璺濈鈮ゅ宸殑鍏ㄥ浘鍍忕礌; 鐩爣 mask |= !bgMask銆?
  // 鍗曠瀛恌lood fill鍙鐩栦笌绉嶅瓙鍚岃壊鍖哄煙(楸艰韩閾剁伆), 鏃犳硶瑕嗙洊鐩爣鍐呴儴
  // 棰滆壊澶氭牱閮ㄥ垎(鐩爣鍐呴儴棰滆壊澶氭牱閮ㄥ垎); 鐧藉簳/绾壊鑳屾櫙鍦烘櫙寮哄姣旂洰鏍囧尯
  // 鍖鸿嚜鍔ㄥ苟鍏? 杈圭晫=鐩爣鐪熷疄杞粨銆?
  // 鐜甫鑳屾櫙鍗犳瘮<60% 鈫?鑳屾櫙涓嶅潎鍖€(澶嶆潅鐓х墖) 鈫?绂佺敤閫€鍥瀎g+姊害鍥為€€銆?
  {
    float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
    for (auto &p : poly) {
      bx0 = std::min(bx0, p.x);
      bx1 = std::max(bx1, p.x);
      by0 = std::min(by0, p.y);
      by1 = std::max(by1, p.y);
    }
    std::vector<uint8_t> rs, gs, bs; // 涓夋簮鍚堝苟閲囨牱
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
    // a) 绾挎绾挎潯璐┛鏉″甫: 娌縫oly璺緞卤6px閭诲煙(绾挎潯涓や晶, 鐢ㄦ埛鐢绘绌胯秺鍖?
    //    鍗曠嫭鏀堕泦 鈥?鏉″甫鍧囧寑(鍗犳瘮鈮?0%)鏃舵槸鑳屾櫙鑹茬殑楂樼疆淇＄洿鎺ュ垽鎹?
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
        sample(p.x, p.y, &trs, &tgs, &tbs); // 绾夸笂鐐?绾挎潯鑷韩瑕嗙洊澶?
      }
    }
    // b) 绾挎澶栧寘鐭╁舰鐜甫: bbox澶栨墿12%妗嗗甫, 姝ヨ繘4px
    std::vector<uint8_t> ers, egs, ebs; // 鐜甫鍗曠嫭鏍锋湰 (鐜甫绾儗鏅?
                                        // 鍗犳瘮鈮?0% = 楂樼疆淇¤儗鏅嫭绔嬪垽鎹?
                                        // 鏉″甫妯疮鐩爣+鑳屾櫙娣峰悎鏃垛憼澶辨晥銆?
                                        // 鍚堝苟涓€艰惤娣峰悎鑹测憽澶辨晥 鈫?閮ㄥ垎
                                        // def bgUsable=false 鈫?mask=fg0
                                        // 灞€閮? 鍑稿嚭閮?鍑归櫡閮?涓讳綋甯﹀叏婕?
    float margin = 0.12f * std::max(bx1 - bx0, by1 - by0) + 4.0f;
    int ex0 = std::max(0, (int)(bx0 - margin));
    int ey0 = std::max(0, (int)(by0 - margin));
    int ex1 = std::min(W - 1, (int)(bx1 + margin));
    int ey1 = std::min(H - 1, (int)(by1 + margin));
    // #1743: 步长自适应封顶采样数(≈≤64K/源) — 大窗口固定4px步长产生
    // 10万+采样, 中位数/占比统计成本随之膨胀
    int estep = std::max(
        4, (int)std::sqrt((float)std::max((ex1 - ex0 + 1) * (ey1 - ey0 + 1),
                                          1) /
                          65536.0f) +
            1);
    for (int y = ey0; y <= ey1; y += estep)
      for (int x = ex0; x <= ex1; x += 4) {
        if (inside[(size_t)y * W + x])
          continue; // 鎺掗櫎绾挎鍐?鐩爣鍖?
        sample((float)x, (float)y, &ers, &egs, &ebs);
      }
    // c) 鍏ㄥ浘鍥涘懆杈圭紭鏉″甫(鍥涜竟鍚?%, 姝ヨ繘4px) 鈥?鐩爣閫氬父涓嶅湪鍥惧儚杈圭紭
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
    // 鑳屾櫙鍒ゅ畾: 鈶犵嚎妗嗚疮绌挎潯甯﹀崰姣斺墺80% = 楂樼疆淇＄洿鎺ュ垽鎹?鐢ㄦ埛鐢绘绌胯秺鍖?
    // 绾壊 鈫?璇ヨ壊鍗宠儗鏅? 楠屾敹鎸囩ず); 鈶″惁鍒欎笁婧愬悎骞跺崰姣斺墺60% 鍚敤
    float bgR = 0, bgG = 0, bgB = 0;
    bool bgUsable = false;
    auto med = [](std::vector<uint8_t> &v) {
      // #1743: 256桶计数中位数 O(n) — 取v[v.size()/2](上中位)与排序语义一致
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
    // 鈶?鐜甫楂樼疆淇″垽鎹?(鍗犳瘮鈮?0%): 鐜甫鍦ㄧ嚎妗嗗鍖呯煩褰箣澶?= 妗嗗鍖哄煙,
    // 鐩爣灞呬腑鏃剁幆甯︿负绾儗鏅? 鍏惰儗鏅厛楠岃繙楂樹簬鏉″甫(鏉″甫鍙兘妯┛鐩爣
    // 鍐呴儴, 绾挎娌跨洰鏍囦富浣撶敾鏃舵潯甯﹀潎鍖€钀藉湪鐩爣鑹蹭笂, 璇皢鐩爣鍐呴儴鑹插垽
    // 涓鸿儗鏅?鈫?涓庤鑹插悓鑹茬殑鐩爣閮ㄥ垎琚帓闄?銆傜幆甯︿笉鍙楀奖鍝? 浼樺厛鍒ゅ畾銆?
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
    // 鈶?鏉″甫楂樼疆淇″垽鎹?(鍗犳瘮鈮?0%): 鐜甫鍚共鎵扮墿鏃堕€€鑰屾眰鍏舵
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
    // 鈶?涓夋簮鍚堝苟鍗犳瘮鈮?0%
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
      // 背景色的HSV种子 (#8245: HSV多维判据; 由RGB中位数转换, 抗采样噪声)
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
        // 闈炶儗鏅苟鍏ラ檺绉嶅瓙鍖篏閭诲煙鍐? 鐩爣=fg 鈭?(!bg 鈭?dist(fg)鈮)
        // (杩滃鍚岀被绾圭悊涓庣嚎妗嗘棤鍏? 涓嶅苟鍏?
        //  G=娉曠嚎鍚搁檮鎼滅储鍗婂緞鍚屾簮, 鏍戝啝浜潰绛夎创閭诲尯姝ｅ父骞跺叆)
        // bg鍒ゅ畾瀹瑰樊脳1.5: 鑳屾櫙鑹叉槸浼拌鍊兼湁璇樊, 娴锋按/澶╃┖娓愬彉甯﹀簲瀹芥澗
        // 褰掑叆鑳屾櫙(杈圭晫鐢辫疆寤撴搴﹀厹搴?, 闃叉娓愬彉妗ユ妸瀛ょ珛鍣０绛夊櫔澹?
        // 涓庣洰鏍囪繛閫氬悗骞跺叆 (娓愬彉妗ュ櫔澹板苟鍏ユ牴鍥?
        float diagPoly = std::sqrt((bx1 - bx0) * (bx1 - bx0) +
                                   (by1 - by0) * (by1 - by0));
        float scaleSpan = std::fabs(params.scale - 0.5f) * 2.0f *
                          std::sqrt((float)W * W + (float)H * H);
        float G = std::clamp(diagPoly * 0.15f + scaleSpan, 4.0f, 4096.0f);
        // #1743: 原distFg全窗EDT(~9ms)仅被下方#if 0死代码引用 → 删除 // 鍚勫儚绱犲埌fgMask鐨勮窛绂?
        // 绉嶅瓙灞€閮ㄥ寲鑷€傚簲 (绉嶅瓙灞€閮ㄥ寲鏍规不): fg0鍗犳鍐?40% =
        // 绉嶅瓙钀藉湪灞€閮ㄧ汗鐞嗗尯(flood fill tol 鏈法杩囩洰鏍囧唴閮ㄧ殑鑹插樊甯? 鈥?
        // 姝ゆ椂瀹芥澗骞跺叆闂ㄦ(x1.5虏)浼氭妸"涓庤儗鏅腑绛夊樊寮傜殑鐩爣涓讳綋"(閾剁櫧
        // 楸间綋 vs 鐧藉簳 螖Y鈮?0) 鍒や负鐩镐技鑳屾櫙鑰屾案涓嶅苟鍏?鈫?mask=灞€閮ㄥ甫銆?
        // fg0灞€閮ㄥ寲鏃舵敹绱у苟鍏ラ棬妲涜嚦 1脳tol虏 (閾剁櫧浣?d2鈮?600>1024 鈫?骞跺叆);
        // fg0姝ｅ父妗堜緥缁存寔瀹芥澗涓嶅彉(闆跺洖褰?
        int fg0In = 0, inAll = 0;
        for (int i = 0; i < W * H; i++)
          if (inside[i]) {
            inAll++;
            if (mask[i])
              fg0In++;
          }
        bool seedLocal = inAll > 0 && fg0In * 100 < inAll * 40;
        float bgTol2 = (float)tol2 * (seedLocal ? 1.0f : 2.25f); // 1.5虏 瀹芥澗鑳屾櫙瀹瑰樊
        profStage("3b-sample");
        // #1743: distIn(inside)共享缓存 (3d复用)
        if (distInsideCache.empty())
          distInsideCache = chamfer(inside, true);
        const std::vector<float> &distIn = distInsideCache;
        profStage("3b-distin"); // 鍍忕礌鍒扮嚎妗嗗唴鍖虹殑璺濈
        // ---- 3b-v3 涓夋寮忓苟鍏? 鈶燬obel闃绘柇鐢熼暱(璺ㄨ蒋娓愬彉, 纭竟闃绘柇)
        // 鈶″皝闂潪bg宀涘洖鏀?纭竟鍚庝粛灞炵洰鏍囩殑灏侀棴鍑稿嚭, 闈㈢Н鈮g0脳50%)
        // 鈶㈠浘缂樿繛閫氬尯姘镐笉骞跺叆(寤朵几鍑烘鐨勮儗鏅? 鐧藉簳/浜捣姘?鑽夊湴)
        {
        // #1743: Sobel梯度图一次预计算(并行) — 旧实现BFS每候选重复现算;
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
        // #1743: 生长elig = 非bg ∧ G邻域 ∧ (Sobel通畅 ∨ 原mask邻接) —
        // 与旧BFS访问集合逐像素等价 (种子可无Sobel条件, 但强边不可穿越);
        // span填充替代逐像素BFS (大窗口串行80ms → ~15ms)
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
          // #1743: 前置判定 — 无非bg候选像素时整个岛回收可跳过 (回收结果必为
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
            auto distFg2 = chamfer(mask, true); // 鍒板綋鍓峬ask鐨勮窛绂?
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
                // 闈瀊g杩為€氬潡 (鍚?閭绘墿灞曠殑鍊欓€夐潪bg鍍忕礌)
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
                      blk.push_back(ni); // 闈瀊g鍊欓€夎鍏ュ潡(渚涘矝鍥炴敹缁熻)
                    }
                  }
                }
                // 闈瀖ask鍊欓€夎繛閫氬瓙鍧楀垎瑙? 姣忎釜瀛愬潡鐙珛杩囨护
                // (瀛愬潡瑙﹀浘缂樺純 / 闈㈢Н>fgArea脳20%寮?/ 鍏朵綑=灏侀棴鍑稿嚭鐗╁洖鏀?
                {
                  std::vector<uint8_t> candV((size_t)W * H, 0);
                  for (int c : blk)
                    if (!mask[c])
                      candV[c] = 1;
                  // #1743: 仅遍历本块候选像素 (原全图重扫=O(块数×W×H),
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
                        continue; // 鍥剧紭瀛愬潡/宸ㄥ潡 = 鑳屾櫙, 寮?
                      for (int c : sub)
                        island[c] = 1; // 灏侀棴鍑稿嚭鐗╁皬宀?鈫?骞跺叆
                    }
                }
              }
            for (int i = 0; i < W * H; i++)
              if (island[i])
                mask[i] = 255;
          }
        }
        profStage("3b-island");
        // 杩為€氭€ц繃婊? 鐩爣=涓庣瀛愮┖闂磋繛閫氱殑鍖哄煙 鈥?鎺掗櫎杩滃涓庣嚎妗嗘棤鍏崇殑
        // 闈炶儗鏅櫔澹板潡(鐧芥氮鑺?婕傛诞鐗╃瓑, 杩滅鍣０鍧楀苟鍏ユ牴鍥?
        {
          // #1743: span填充 (访问集合与旧逐像素BFS一致)
          std::vector<uint8_t> conn((size_t)W * H, 0);
          cfSpanFill(mask, W, H, seedX, seedY, conn);
          mask = std::move(conn);
        }
      }
  }

  profStage("3b-bgseg");

  // ---- 3c. 妗嗗唴涓荤被鏍￠獙 (澶氱洰鏍囨贩鍚堟閫? 閫氱敤闈炶繃鎷熷悎) ------
  // 绾挎鍐呮槸"鐩爣+鑳屾櫙"娣峰悎(澶氭５鏍?鑽夊湴闂撮殭/鍗电煶+姘?鑽?鏃? 鍗曠瀛恌lood
  // fill鐨勭瀛愬彲鑳借惤鍦ㄨ儗鏅被涓?鈫?fgMask鍙崰妗嗗唴灏戞暟涓斾笌鐢ㄦ埛鎰忓浘涓嶇銆?
  // fg鈭﹊nside < inside鐨?5% 鈫?瑙﹀彂鍙岀被鍒嗗壊: 绾挎鍐呭儚绱?-means(YCbCr,
  // 浜害涓昏酱鍒濆鍖?鑱氱被; 鐩爣绫?妗嗗唴鍗犳瘮-妗嗗鍗犳瘮鏈€澶ц€?妗嗗唴鏄捐憲瀛樺湪銆?
  // 妗嗗绋€灏?= 鐢ㄦ埛妗嗕綇鐨勭洰鏍?; mask=鐩爣绫?妗嗗唴+鍏ㄥ浘)閲嶆瀯+杩為€氳繃婊ゃ€?
  // (fg>75%瀵圭О瑙﹀彂宸叉挙閿€: 鐩爣鍗犳鍐呮瘮渚嬭繃楂樻椂璇Е鍙?-means鍒嗚,
  //  浜摱鑵归儴琚苟鍏ョ櫧搴曠被 鈫?mask=楸间綋涓婇儴甯? 杞粨閫€鍖栨垚鍐呴儴鏂滃垏褰?鈥?
  //  grasses澶氱洰鏍囧満鏅鍒嗘敮涔熸湭杈炬垚鐩殑, 缁存寔宸茬煡闄愬埗tol64鍙敤)
  {
    int inCnt = 0, fgIn = 0;
    for (int i = 0; i < W * H; i++)
      if (inside[i]) {
        inCnt++;
        if (mask[i])
          fgIn++;
      }
    if (inCnt > 0 && fgIn * 100 < inCnt * 25) {
      // 瑙﹀彂鏉′欢(淇濆畧, 瑙嗚楠岃瘉: 50%闃堝€间細鐮村潖fg鍗?0-90%鐨勬甯?
      // 鍦烘櫙): fg鍙崰妗嗗唴<25% = 绉嶅瓙鏄庢樉钀藉湪灏戞暟娲捐儗鏅被鎵嶉噸搴﹀共棰?
      // 绾挎鍐呭儚绱犻噰鏍?姝ヨ繘2px)
      std::vector<size_t> idx;
      for (int y = 0; y < H; y += 2)
        for (int x = 0; x < W; x += 2)
          if (inside[(size_t)y * W + x])
            idx.push_back((size_t)y * W + x);
      if ((int)idx.size() >= 64) {
        // 鍒濆涓績: 妗嗗唴浜害鍥涘垎浣?(绋冲畾涓昏酱鍒濆鍖?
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
        for (int it = 0; it < 8; it++) { // 2-means杩唬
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
          // 鐩爣绫诲垽瀹? 妗嗗唴鍗犳瘮 - 妗嗗鍗犳瘮 (宸ぇ鑰?鐢ㄦ埛妗嗕綇鐨勭洰鏍?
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
          // 閲嶆瀯mask: Voronoi鏈€杩戠被涓績鍒嗗壊(涓?-means涓€鑷? 绫诲崐寰勮嚜閫傚簲;
          // 鍥哄畾瀹瑰樊浼氬洜绫荤鏁ｅ害>鐢ㄦ埛瀹瑰樊鑰屽嚑涔庣┖闆? 鈥?鍏ㄥ浘鐩爣绫诲儚绱?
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
          // 杩為€氳繃婊? 浠庢鍐呯洰鏍囩被鍍忕礌BFS(绉嶅瓙鍙兘宸蹭笉灞炰簬鏂扮洰鏍囩被)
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
            // 璐ㄩ噺瀹堝崼(): 鍒嗚鍚庣洰鏍囩被妗嗗唴鍗犳瘮20~90%鎵嶉噰鐢?
            // (鍒嗚閫€鍖栨垚鍏ㄥ悶/鍏ㄧ┖鏃朵繚鐣欏師mask, 鏈€鍧忎笉鍔ｅ寲)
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
  // ---- 3d. 鐩爣鑼冨洿绾︽潫: mask 鈭? 绾挎G閭诲煙 ("绾挎闄勮繎鍖归厤"璇箟鎬婚椄) ----
  // 鐩爣绫诲儚绱犺嫢鍦ㄧ嚎妗嗗杩滃(鍚岀被鐩搁偦鏍戝啝/寤朵几鐗?, 瓒呭嚭G涓嶇撼鍏ュ惛闄勭洰鏍?
  // 闃叉绾㈢嚎浼稿嚭鐢ㄦ埛妗嗛€夎寖鍥?(妗嗗鍚岀被寤朵几)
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
    // #1743: 复用3b的distIn(inside)缓存
    if (distInsideCache.empty())
      distInsideCache = chamfer(inside, true);
    const std::vector<float> &distIn = distInsideCache; // 鍏ㄥ浘鍍忕礌鍒扮嚎妗嗗唴鍖虹殑璺濈
    for (int i = 0; i < W * H; i++)
      if (mask[i] && distIn[i] > G2)
        mask[i] = 0;
  }


  profStage("3d-span");
  // ---- 3e. 褰㈡€佸寮€杩愮畻(r=2px): 鍘诲彾绨囩骇瀛ょ珛姣涘埡, 淇濇寔涓昏疆寤撳舰鐘?------
  {
    const float rOpen = 2.0f;
    // #1743: 3e开运算阈值两步并行化 (原实现为两个串行全图循环)
    if (rOpen == 2.0f) {
      // #1743: rOpen=2px时邻域法与EDT精确等价, 省两次全窗EDT(~14ms@1.8Mpx):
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
  // ---- 4. 缇藉寲: mask bbox灞€閮ㄥ彲鍒嗙楂樻柉妯＄硦 (sigma=radius/2) ----------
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
      return false; // 绌簃ask(绉嶅瓙鑷韩蹇呭湪, 绾繚闄?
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
  // ---- 5. 浜屽€煎寲 (鈮?28=0.5绛夊€肩嚎: 楂樻柉妯＄硦鐨?.5绛夊€肩嚎淇濇寔鍘熻竟鐣屼綅缃?
  //      缇藉寲鍙钩婊戜笉浣嶇Щ; >64浼氬绉昏竟鐣岀牬鍧忓惛闄勭簿搴? ----------------------
  for (auto &v : mask)
    v = v >= 128 ? 255 : 0;

  // ---- 6. 缩放 (#1743新语义: 以原线框为基准中心缩放匹配) ------------------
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

  // ---- 7. 鍙傝€冭矾寰? 绾挎娌垮姬闀縹2px绛夎窛瀵嗛泦閲囨牱 ------------------------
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
    int target = std::clamp((int)(perim / 2.0f), 256, 8192); // #1743: 8192封顶(10节O(n²)分裂已改bbox极值, 8节候选~R线性)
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
      if (segLen < 1e-6f) { // 閫€鍖栬竟: 璺冲埌涓嬩竴椤剁偣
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
    // 绾挎bbox瀵硅绾?鈫?娉曠嚎鎼滅储鍗婂緞 R (0.15脳瀵硅绾? 4~300px)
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
  // 鎼滅储鍗婂緞: 鍩虹=绾挎bbox瀵硅绾棵?.15; 缂╂斁婊戝潡浼氱Щ鍔╩ask杈圭晫
  // (鑵愯殌/鑶ㄨ儉鏈€澶毬眎mgDiag), 鏁呮寜缂╂斁浣嶇Щ閲忔墿灞? 淇濊瘉鏀惧ぇ/缂╁皬鍒版瀬闄愪粛鍙惛闄?
  // #1743: 新缩放语义下mask边界已由5b偏移、参考poly已中心缩放;
  // scaleOffset≠0时R×1.5保证极限缩放仍可吸附 (旧scaleSpan全图扩展已废)
  float scaleSpan =
      std::fabs(scaleOffset) > 0.001f ? diagR * 0.075f : 0.0f;
  int R = (int)std::clamp(diagR * 0.15f + scaleSpan, 4.0f, 4096.0f);
  // 涓诲姩鏀惧ぇ(scale>0.5)鏃跺浘鍍忚竟妗?鍚堟硶mask杈圭晫(鍏ㄥ浘璇箟);
  // 鍘熸牱/缂╁皬鏃跺浘妗嗕笉绠楃洰鏍囪竟鐣?闃叉鏃犲叧鑱斿尮閰嶅惛鍒板浘妗?
  bool allowImageEdge = params.scale > 0.501f;

  profStage("7-path");
  // ---- 8. 鏈€杩戣竟鐣岀偣鍚搁檮: mask杈圭晫鍍忕礌鍏ㄦ彁鍙?绌洪棿缃戞牸, 姣忎釜绾挎閲囨牱鐐?
  //      鍚搁檮鍒癛鍐呮渶杩戣竟鐣岀偣 鈥?瀹屾暣璺熼殢鍑瑰舰缁嗚妭(鍑瑰舰缁嗚妭, 鍑瑰舰璺熼殢鏍瑰洜:
  //      鏃?娉曠嚎棣栦釜璺冲彉"浼氳法鍑瑰彛鐩寸嚎杩炲埌瀵逛晶), 鏃犱氦鏇胯烦鍙樺櫔澹?------------
  int n = (int)path.size();
  std::vector<ImVec2> fitted(n);
  std::vector<bool> snapped(n, false);
  int snapCount = 0;
  {
    // 8.1 杈圭晫鍍忕礌鎻愬彇: mask鍓嶆櫙涓?閭诲煙鍚儗鏅?鎴栬Е鍙婂浘鍍忚竟缂?
    // 8.1a 娲炶竟鐣屾帓闄?(#8211 濂楃幆涔辩嚎鏍规不): 闈瀖ask杩為€氬潡涓笉鍚浘缂樿€?
    // = 琚玬ask鍖呭洿鐨勮儗鏅礊(娴锋按浜枒绛?, 娲炵殑鐜姸杈圭晫鍚镐笂绾挎鐐逛骇鐢?
    // 濂楃幆涔辩嚎 鈥?娲炶竟鐣屽儚绱犱笉浣滀负鍚搁檮鍊欓€?浠呭杞粨杈圭晫鏈夋晥)
    std::vector<uint8_t> holeB((size_t)W * H, 0);
    {
      // #1743: 外部可达flood改span填充 (边界逐像素种子, 已填区域O(1)早退),
      // holeB判定改按行并行 — 原串行全图BFS+全图扫描 ~40ms@1.8Mpx
      {
        std::vector<uint8_t> outsideReach((size_t)W * H, 0);
        std::vector<uint8_t> bgE((size_t)W * H);
        cfParallelFor(H, [&](int y) {
          for (int x = 0; x < W; x++) {
            size_t i = (size_t)y * W + x;
            bgE[i] = mask[i] ? 0 : 1;
          }
        });
        // #1743: 已填充区域的种子早退 (spanFill内部有栈分配, 2(W+H)个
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
          continue; // 娲炶竟鐣?鈫?涓嶄綔涓哄惛闄勫€欓€?
        bool edge = x == 0 || x == W - 1 || y == 0 || y == H - 1 ||
                    !mask[i - 1] || !mask[i + 1] || !mask[i - W] ||
                    !mask[i + W];
        if (edge)
          bpts.push_back(ImVec2((float)x, (float)y));
      }
    profStage("8.1-bpts");
    if (bpts.empty())
      return false;
    // 8.2 绌洪棿缃戞牸 (cell=32px)
    profStage("8.2-grid");
    const int CELL = 32;
    int gw = (W + CELL - 1) / CELL, gh = (H + CELL - 1) / CELL;
    std::vector<std::vector<int>> grid((size_t)gw * gh);
    for (int k = 0; k < (int)bpts.size(); k++) {
      int gx = std::clamp((int)bpts[k].x / CELL, 0, gw - 1);
      int gy = std::clamp((int)bpts[k].y / CELL, 0, gh - 1);
      grid[(size_t)gy * gw + gx].push_back(k);
    }
    // 8.3 閫愮嚎妗嗛噰鏍风偣: R閭诲煙鍊欓€夎竟鐣岀偣鎸夎窛绂绘帓搴? 棣栦釜閫氳繃姊害楠岃瘉鑰呭惛闄勩€?
    //     姊害楠岃瘉(閫氱敤): 鐪熷疄杞粨蹇呬即棰滆壊钀藉樊, 鎺掗櫎fg娓愬彉鎴鍋囪竟鐣?
    //     闃堝€间笌瀹瑰樊鑱斿姩(浣庡姣斿樊5+灏忓宸?=鐢ㄦ埛瑕佹眰灏婇噸寮辫竟鐣? clamp 3~6);
    //     閲囨牱璺濈闅忕窘鍖栬嚜閫傚簲(杩囨浮甯﹀姞瀹?蟽闇€璺ㄥ甫);
    //     缂╂斁(scale鈮?.5)鏃惰竟鐣屾槸浜哄伐鐨? 璺宠繃楠岃瘉(鍚﹀垯绯荤粺鎬ц鎷?
    // 鍚搁檮濮嬬粓浣跨敤鍘熸牱mask(scale=0.5璇箟): 缂╂斁鐢?8e 杞粨骞宠鍋忕Щ瀹炵幇,
    // 鍚搁檮闃舵涓嶅啀鍖哄垎缂╂斁(鏃?scaleSkipGrad 璺宠繃楠岃瘉浼氬惛鍏ョ缉鏀緈ask鐨?
    // 浜哄伐杈圭晫) 鈥?寰楀埌楂樿川閲?def 杞粨鍚庡啀鏁翠綋鍋忕Щ
    // #1743: 梯度图兜底预计算 (3b未走bgUsable路径时为空)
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
        std::fabs(scaleOffset) > 0.001f; // #1743: scaleOffset≠0=人工缩放边界, 跳过梯度验证(旧值恒false因8e后置偏移; 新语义5b前置mask偏移)
    float vd = 3.0f + feather;
    float gThr = std::clamp(params.tolerance / 4.0f, 3.0f, 6.0f);
    std::vector<std::pair<float, int>> cand;
    cand.reserve(512);
    // 鍚搁檮杩炵画鎬т紶鎾?(杩滆烦涔辩嚎鏍规不): 鐪熷疄杞粨涓婄浉閭婚噰鏍风偣鐨勫惛闄?
    // 鐩爣娌胯疆寤撹繛缁Щ鍔?鈮堥噰鏍烽€熷害); 璺冲埌杩滃鏃犲叧寮鸿竟缂?鏃犲叧寮鸿竟缂?
    // 鐨勫€欓€変笌涓婁竴鍚搁檮鐩爣鐩歌窛杩滆秴閲囨牱闂撮殧 鈫?鎷掔粷銆俫ap瓒婂ぇ鍏佽璺宠秺杩溿€?
    int lastIdx = -1;          // 鍓嶄竴涓垚鍔熷惛闄勭殑閲囨牱鐐瑰簭鍙?
    ImVec2 lastQ(0, 0);        // 鍏跺惛闄勭洰鏍?
    for (int i = 0; i < n; i++) {
      ImVec2 &p = path[i];
      fitted[i] = p; // 榛樿淇濇寔鍘熶綅缃?
      // 娉曠嚎 = 璺緞鍒囩嚎鏃嬭浆90掳 (鍊欓€夊叏鎷掓椂鐨凷obel姊害鍥為€€鏂瑰悜)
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
      // A. Sobel娉曠嚎杈圭紭鎼滅储 (鍓嶇疆璁＄畻: 寮虹湡瀹炶竟缂樺彲鎶㈠崰mask鍊欓€?
      //    涓夐噸鏉′欢: 骞呭€?娉曠嚎瀵归綈+璺ㄨ竟缂樺姣?(鍘?1695杈圭紭寮哄害),
      //    score = 骞呭€济楀榻愬害脳鎸囨暟璺濈琛板噺
      float sobScore = 0, sobOff = 0;
      if (tlen >= 1e-6f) {
        const float minGrad = 10.0f; // Sobel骞呭€奸槇鍊?(鍘?1695榛樿杈圭紭寮哄害)
        // 璺ㄨ竟缂樺姣旈槇鍊? 浠呮瀬浣庡宸?tol<8, 鐢ㄦ埛鏄庣‘瑕佹眰灏婇噸浣庡姣旇竟鐣?
        // #8193 tol-small 浣庡姣斿渾宸?)鏃舵斁浣庡埌3, 鍏朵綑淇濇寔10 鈥?鐪熷疄鐓х墖
        // 涓瓑瀹瑰樊(16)涓嬫斁浣庝細鍚搁檮澶ч噺寮卞櫔澹拌竟缂樺舰鎴愪贡绾?
        const float diffThr = params.tolerance < 8.0f ? 3.0f : 10.0f;
        const float edgeSpan = 4.0f; // 璺ㄨ竟缂橀噰鏍疯窛绂?娉曞悜鍐呭)
        for (int off = 1; off <= R && sobScore == 0; off++) {
          for (int s = 0; s < 2 && sobScore == 0; s++) {
            float o = s ? -(float)off : (float)off;
            float fx = p.x + nx * o, fy = p.y + ny * o;
            int sx = (int)(fx + 0.5f), sy = (int)(fy + 0.5f);
            if (sx < 2 || sx >= W - 2 || sy < 2 || sy >= H - 2)
              continue;
            // #1743: 查共享梯度表 (原每步9tap重算, n×2R次串行Sobel≈20ms)
            size_t sobI = (size_t)sy * W + sx;
            float gxv = sobelGx[sobI], gyv = sobelGy[sobI];
            float mag = std::sqrt(gxv * gxv + gyv * gyv);
            if (mag < minGrad)
              continue;
            // 杈圭紭娉曠嚎(姊害鏂瑰悜)涓庡惛闄勬硶绾垮榻?鎺掗櫎娌胯疆寤撶殑绾圭悊)
            float gmagInv = 1.0f / std::max(mag, 1e-6f);
            float align = std::fabs(gxv * nx + gyv * ny) * gmagInv;
            if (align < 0.707f)
              continue;
            // 璺ㄨ竟缂樺姣?娉曞悜鍐呭edgeSpan澶? 鎺掗櫎缁嗙汗鐞嗙嚎)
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
      // B. mask杈圭晫鍊欓€夊惛闄? R閭诲煙鍊欓€夋寜璺濈鎺掑簭, 棣栦釜閫氳繃姊害楠岃瘉鑰?
      bool maskSnap = false;
      if (!cand.empty()) {
        // #1743: 懒排序快路径 — 原每点全排序(O(cand·log)×n ≈ 180K+次比较);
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
              ok = false; // 涓庝笂涓€鍚搁檮鐩爣璺冲彉杩囧ぇ 鈫?鎷?
                          // 12px/閲囨牱鐐? 鍑瑰彛/灏栬杞姌澶勭浉閭荤偣鐩爣
                          // 绉诲姩6-8px 鍚堟硶閫氳繃(鍑瑰彛杞姌璇嫆鏍瑰洜=6杩囦弗);
                          // 杩滆烦涔辩嚎(>40px/鐐?浠嶈鍗?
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
      // C. 鍐崇瓥: Sobel寮虹湡瀹炶竟缂樻姠鍗爉ask鍊欓€?(鍚岃壊绯诲満鏅牴鍥? mask
      //    鑹插垎鍓插湪鍚岃壊绯诲浘(鐩爣vs鑳屾櫙)杈圭晫澶辩湡, 寮辫壊鍙樿竟鐣屾姠鍗犲惛闄勫舰鎴?
      //    閿娇/灏栧埡; 鐪熷疄杞粨蹇呬即寮哄浘鍍忚竟缂? score>=0.30 涓斾笉杩滀簬
      //    mask鍊欓€夋椂浼樺厛 鈥?寮鸿竟缂樺嚫鍑哄尯鎭㈠绮剧‘璐村悎)銆?
      //    scale鈮?.5 鏃秏ask杈圭晫鏄汉宸ョ缉鏀捐竟鐣?鏃犲浘鍍忚竟缂樻敮鎾?, 鎶㈠崰
      //    浼氭妸缂╂斁鍖归厤鎷夊洖鍘熷浘杈圭紭鐮村潖缂╂斁璇箟 鈥?浠?scale=0.5 鍚敤
      bool snappedNow = maskSnap;
      // bgStrong鍙"鎶㈠崰"(mask鍊欓€夊彲淇℃椂涓嶈Sobel瑕嗙洊), mask鍊欓€夌己浣?
      // 鏃剁殑Sobel鍥為€€濮嬬粓鍏佽(浣庡姣斿悎鎴愬渾鍏滃簳)
      if (!scaleSkipGrad && sobScore > 0 && (!bgStrong || !maskSnap)) {
        ImVec2 sq(p.x + nx * sobOff, p.y + ny * sobOff);
        bool jumpOk = true;
        if (lastIdx >= 0) {
          float jx = sq.x - lastQ.x, jy = sq.y - lastQ.y;
          if (std::sqrt(jx * jx + jy * jy) > 6.0f * (float)(i - lastIdx))
            jumpOk = false; // 涓庝笂涓€鍚搁檮鐩爣璺冲彉杩囧ぇ 鈫?鎷?
        }
        // 鎶㈠崰鐐瑰繀椤婚偦杩憁ask杈圭晫: 鐪熷疄杞粨=mask杈圭晫, mask鍐呴儴绾圭悊杈圭紭
        // (涓や晶鐨嗗墠鏅? 濡傜洰鏍囧唴閮ㄦ枒绾?鐨勫己姊害涓嶅厑璁告姠鍗?鈥?鍐呴儴绾圭悊鍖?
        // 涔辩嚎鏍瑰洜(鍦烘櫙)
        if (jumpOk) {
          int sxi = std::clamp((int)(sq.x + 0.5f), 1, W - 2);
          int syi = std::clamp((int)(sq.y + 0.5f), 1, H - 2);
          for (int dyy = -1; dyy <= 1 && jumpOk; dyy++)
            for (int dxx = -1; dxx <= 1 && jumpOk; dxx++)
              if (!mask[(size_t)(syi + dyy) * W + sxi + dxx])
                jumpOk = false; // 3x3瀛樺湪鑳屾櫙=閭昏繎杈圭晫鎵嶅厑璁?
        }
        if (jumpOk) {
          if (maskSnap) {
            float dcx = fitted[i].x - p.x, dcy = fitted[i].y - p.y;
            float dc = std::sqrt(dcx * dcx + dcy * dcy);
            float ds = std::fabs(sobOff);
            if (sobScore >= 0.25f && ds <= dc * 2.5f + 12.0f) {
              fitted[i] = sq;
              // 鎶㈠崰鐐逛笉鏇存柊杩炵画鎬у弬鑰?lastQ): 鎶㈠崰=浣庣疆淇′慨姝?
              // 鍏朵綅缃繘鍏ュ弬鑰冮摼浼氭薄鏌撳悗缁烦鍙樻鏌?鍐呴儴绾圭悊杈圭紭璇姠鍗犱贡绾?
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



  // 鎴愬姛鍒ゅ畾: 鈮?0%閲囨牱鐐瑰惛闄勫埌杈圭晫 鈥?淇濊瘉涓庡師濮嬬嚎妗嗗己鍏宠仈
  profStage("8.3-snap");
  if (snapCount < n * 40 / 100) {
    if (std::getenv("FCC_FIT_REJECT")) // #1743: 诊断默认关, FCC_FIT_REJECT=1开启
      fprintf(stderr,
              "[fit-reject] A40%% snap=%d/%d tol=%.1f scale=%.2f feather=%.1f\n",
              snapCount, n, params.tolerance, params.scale, params.feather);
    return false; // 绾挎闄勮繎鏃犲尮閰嶈竟鐣?瀹瑰樊杩囧ぇ鎵╂暎鍏ㄥ浘/鍖哄煙杩滅绾挎绛?
  }
  if (snapRatio)
    *snapRatio = (float)snapCount / (float)n;

  // ---- 8b. 浣嶇Щ杩炵画鎬? 鍓旈櫎绂荤兢鍚搁檮鐐?(浣嶇Щ>3脳涓綅鏁扮殑鐐瑰洖閫€涓烘湭鍚搁檮,
  //     鐢卞悗缁彃鍊艰ˉ榻? 鈥?闃蹭釜鍒偣璺冲埌杩滃鏃犲叧杈圭晫褰㈡垚姣涘埡 ----------------
  {
    // 鍙嶅悜杩炵画鎬у鏌?(璧锋娈典贡绾挎牴娌?: 姝ｅ悜浼犳挱浠?path[0] 璧锋,
    // 璧风偣鏃犲弬鑰冨彲鑷敱鍚搁檮 鈥?鑻ヨ捣鐐硅惤鍦ㄧ汗鐞?鏃犲叧杈圭晫瀵嗛泦鍖?瀵嗛泦绾圭悊鍖?
    // 璧锋娈典贡绾夸笖姹℃煋鍚庣画鍙傝€冦€備粠鏈鍙嶅悜鍐嶄紶鎾竴閬? 涓庡弽鍚戝弬鑰冭烦鍙?
    // 瓒呴檺鐨勫惛闄勫彇娑?鈫?鎻掑€艰ˉ榻? 璧锋涔辩嚎鏀舵暃涓哄钩婊戣繃娓?
    // [璇婃柇: 22:00 涓讳綋甯﹁疆寤撴湭闅?c鎾ら攢鎭㈠ 鈥?绂佺敤鍙嶅悜澶嶆煡瀹氫綅]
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
            continue; // 鍙栨秷鍚庝笉鏇存柊鍙嶅悜鍙傝€?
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
    // 鏂瑰悜鍙嶈浆妫€娴? 鐩搁偦鍚搁檮鐐逛綅绉绘柟鍚戝す瑙?90掳(鐐圭Н<0)涓斿惛闄勭洰鏍囩浉璺?
    // 杩?>12px=浜ゆ浛璺宠穬涓ゆ杈圭晫) = 閿娇鐗瑰緛, 鍥為€€浣嶇Щ杈冨皬鑰呯敱鎻掑€艰ˉ榻愩€?
    // 鐪熷疄杞粨(鍑瑰彛/槌嶅皷)鐩搁偦鐐逛綅绉绘柟鍚戣櫧鍙兘鍙嶅悜浣嗙洰鏍囩揣閭?<12px)涓嶅彈
    // 褰卞搷 (閿娇涔辩嚎鏍瑰洜)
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
          if (qxdx * qxdx + qydy * qydy > 576.0f) { // 鐩爣鐩歌窛>24px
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
    // 鍓旈櫎鍚庨噸鏂板垽瀹?
    if (snapCount < n * 40 / 100) {
      if (std::getenv("FCC_FIT_REJECT")) // #1743: 诊断默认关
        fprintf(stderr, "[fit-reject] B8b snap=%d/%d tol=%.1f scale=%.2f\n",
                snapCount, n, params.tolerance, params.scale);
      return false;
    }
  }

  profStage("8-snap8b");
  profStage("8b-off");
  // ---- 8c. 鏈惛闄勬: 娌縨ask杈圭晫BFS琛岃蛋琛ラ綈 (鍑歌捣/鍑归櫡鎻掑€兼牴娌? ----
  // 鐩寸嚎鎻掑€兼妸涓ら敋鐐归棿鐨勫嚫璧?鑳搁硩)/鍑归櫡(鍢村弶/灏惧弶)鐩存帴鎶涘純 鈥?鐩爣鍑稿嚭鍖?
  // red=0銆佸槾閮ㄨ鏂滃垏瀹炶瘉銆傛敼涓? 杈圭晫鍥綛FS鏈€鐭矾 A鈫払, 璺緞澶╃劧鍖呭惈鍏ㄩ儴
  // 鍑瑰嚫缁嗚妭(槌嶅皷/鍑瑰彛); 璺緞闀?2.5脳鐩寸嚎璺濈+24(缁曡繙/寮備晶)閫€鍥炵洿绾裤€?
  {
    // 8c.0 mask杈圭晫鍍忕礌鍥?
    std::vector<uint8_t> bmap((size_t)W * H, 0);
    cfParallelFor(H, [&](int y) { // #1743: 边界图并行提取 (仅读mask, 按行写)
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
    // #1743: par/q hoist复用 (原每gap段构造W×H的par+q, 大图反复分配初始化;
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
          q.clear(); // #1743: 复用hoist的par/q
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
              // 娌胯矾寰勫姬闀垮潎鍖€閲囨牱 gap-1 涓腑闂寸偣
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
          for (int c3 : q) // #1743: 回滚par供下段复用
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
  // ---- 8d. 鏈鐩杕ask杈圭晫娈靛洖鏀?(鍑稿嚭鐗╂紡/鍑归櫡鏂滃垏缁撴瀯鎬ф牴娌? ------
  // 鏈€杩戝惛闄勮涔夊"绾挎杩滅鍑稿嚭鐗?澶辨晥: 绾挎寮ц窛鍑稿嚭鐗╄繙, 搴曢儴绾挎
  // 鐐瑰叏閮ㄨ创鑵圭紭(鏈€杩戣竟鐣?, 鍑稿嚭鐗╄疆寤撴鏈杞粨瑕嗙洊 鈫?鐩寸嚎鍒囪繃鍑稿嚭鐗┿€?
  // 妫€娴? 璺濆凡鐢熸垚杞粨>15px鐨勮繛缁璵ask杈圭晫娈?鍍忕礌闀?25, 涓ょ璺濊疆寤撯墹18px)
  // = 鍑稿嚭鐗?鍑归櫡杞粨, 鎸夎疆寤撳簭鎻掑叆fitted 鈥?鍑歌捣/鍑归櫡鍏ㄩ儴鍥炴敹銆?
  {
    std::vector<uint8_t> bmap((size_t)W * H, 0);
    cfParallelFor(H, [&](int y) { // #1743: 边界图并行提取 (仅读mask, 按行写)
      for (int x = 0; x < W; x++) {
        size_t i = (size_t)y * W + x;
        if (!mask[i])
          continue;
        if (x == 0 || x == W - 1 || y == 0 || y == H - 1 ||
            !mask[i - 1] || !mask[i + 1] || !mask[i - W] || !mask[i + W])
          bmap[i] = 1;
      }
    });
    const float covR = 8.0f; // 瑕嗙洊鍗婂緞: 浠呮帓闄ょ揣璐磋疆寤撶殑杈圭晫(8px鍐?,
                             // 鏇磋繙鐨勮竟鐣屾(槌?鍢村嚫鍑虹墿 15-40px)淇濈暀鍥炴敹
                             // (15px浼氭妸鑳搁硩娈佃鏍嘽overed鈫抯egs=0)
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
        continue; // 娈典袱绔』鎺ヨ繎杞粨(鎸傜偣瀛樺湪)鎵嶅洖鏀?
      // 鍑稿嚭娣卞害杩囨护: 娈靛唴鐐瑰埌涓ょ鎸傜偣杩炵嚎鐨勬渶澶у瀭璺?18px = 鐪熷嚫鍑虹墿
      // (槌?鍑归儴); 璐磋疆寤撶殑骞崇洿纰庢(娣卞害娴? 濡傜窘鍖栬竟缂樼鐗?鎺掗櫎 鈥?
      // 鍚﹀垯鎻掑叆鍚庝笌涓昏疆寤撳舰鎴愬绔嬪皬鐜?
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
          continue; // 骞崇洿璐磋疆寤撶娈?鈫?涓嶅洖鏀?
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
  // ---- 8e. 缩放轮廓平行偏移 (#8193) — 已删除: #1743新语义缩放由5b
  // mask腐蚀/膨胀 + 参考poly中心缩放实现, 轮廓吸附始终以分割mask为目标

  // ---- 8f. 杞粨鑷氦鐜竻鐞? (瀹炵幇宸叉挙閿€ 鈥?鐜粫澶嶅埗鍒犻櫎閫昏緫鏈塨ug鐮村潖
  // 杞粨鑷?real-photos 8/21; 濂楃幆闂寰呬互"璺緞鍒嗚В+闈炵幆涓诲姬淇濈暀"鏂瑰紡
  // 閲嶅仛) ----------------------------------------------------------------

  // ---- 9. 骞虫粦 (3鐐规粦鍔ㄧ獥鍙? 涓よ疆) 鈥?娑堥櫎閿娇, 淇濈暀缁嗚妭鍑瑰嚫 ------------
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
  // ---- 10. RDP绠€鍖?(绮掑害=epsilon; 闂悎璺緞鎷嗕袱娈靛紑鏀捐矾寰? --------------
  int i0 = 0, i1 = 0;
  {
    // #1743: 最远点对O(n²)→bbox四极值点最远对O(n) — n可达8192, 原实现
    // 最坏~33M次距离计算(~50ms); RDP拆段仅需一对相距最远的分割点,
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
    // 鍚堝苟: 娈礎(鍘诲熬) + 娈礏(鍘诲熬) 鈫?闂悎閿氱偣鐜?
    for (size_t i = 0; i + 1 < segA.size(); i++)
      if (kA[i])
        anchors.push_back(segA[i]);
    for (size_t i = 0; i + 1 < segB.size(); i++)
      if (kB[i])
        anchors.push_back(segB[i]);
    return anchors;
  };
  // #1741/#8254 (user directive): CR compensation — Catmull-Rom interpolation
  // deviation between adjacent anchors is ~1/4 of their chord sagitta, so a
  // 2x RDP chord budget keeps the RENDERED deviation at the same precision
  // while roughly halving the anchor count on smooth contours.
  constexpr float kRdpCrCompensation = 2.0f;
  float eps = std::clamp(params.precision, 0.1f, 3.0f) * kRdpCrCompensation;
  std::vector<ImVec2> anchors = collectAnchors(eps);
  // #1743: 锚点预算升压 — 高噪声/复杂轮廓小eps下锚点数失控(控制点冗余),
  // eps×1.35迭代重简化直至≤256 (精度逐级让位于控制点预算; RDP eps单调
  // 递增保证收敛)
  while ((int)anchors.size() > kWireframeMaxAnchors) {
    eps *= 1.35f;
    anchors = collectAnchors(eps);
  }

  // ---- 11a. 鐩搁偦閲嶅鐐瑰幓闄?(绂佹鏃犳剰涔夐噸澶嶆帶鍒剁偣) ---------------------
  {
    std::vector<ImVec2> dedup;
    dedup.reserve(anchors.size());
    for (auto &p : anchors) {
      if (!dedup.empty()) {
        float dx = p.x - dedup.back().x, dy = p.y - dedup.back().y;
        if (dx * dx + dy * dy < 1.0f)
          continue; // <1px 瑙嗕负閲嶅
      }
      dedup.push_back(p);
    }
    while (dedup.size() >= 2) {
      float dx = dedup.front().x - dedup.back().x;
      float dy = dedup.front().y - dedup.back().y;
      if (dx * dx + dy * dy < 1.0f)
        dedup.pop_back(); // 棣栧熬鐩搁偦閲嶅
      else
        break;
    }
    anchors = std::move(dedup);
  }
  // ---- 11b. (#1741/#8254) CR corner structuring (replaces blind even
  // subdivision): straight edges keep ZERO middle anchors, sharp corners
  // (>=60deg, both edges >=6px) get the exact 4-anchor structure.
  {
    // #1743: 角结构预算化 — maxExpand=(256-当前锚点数)/3 (预算不足时=0,
    // 即纯冗余消除不新增), 只对最尖锐角做结构化, 防止控制点超预算
    int budget = (int)kWireframeMaxAnchors - (int)anchors.size();
    int maxExpand = budget > 0 ? budget / 3 : 0;
    anchors = crCornerStructureAnchors(anchors, 60.0f, 6.0f, maxExpand);
  }
  if (anchors.size() > kWireframeMaxAnchors) {
    // #1741: hard cap 256 anchors per wireframe (user directive).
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

  // ---- 12. 鍍忕礌鍧愭爣 鈫?褰掍竴鍖?+ 杈圭晫clamp ------------------------------
  // #1743: 窗口局部坐标→源图归一化 (需加回窗口原点wx0/wy0, 原实现误用
  // 窗口尺寸W/H归一化 → 非全图窗口时输出整体偏移/缩放错误)
  for (auto &a : anchors) {
    a.x = std::clamp((a.x + (float)wx0) / (float)Wsrc, 0.0f, 1.0f);
    a.y = std::clamp((a.y + (float)wy0) / (float)Hsrc, 0.0f, 1.0f);
  }

  // ---- 13. 杈撳嚭: 鏇挎崲閿氱偣 (淇濈暀 inverted/physics/objectKind; 鐭╁舰鈫掓洸绾? ---
  outCurve = inCurve; // 缁ф壙鎵€鏈夊睘鎬?
  outCurve.anchors = std::move(anchors);
  profStage("10-13out");
  outCurve.isRect = false;
  return true;
}

// ============================================================================
// 鍦嗗舰鐢熸垚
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
// 鐩寸嚎妫€娴?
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
// 鍙抽敭缁樺埗寮х嚎鍒嗘瀽 (灞忓箷鍧愭爣)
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

  // 1. 寮ч暱鍧囧寑閲嶉噰鏍?(寮€鏀捐矾寰? 涓嶉棴鍚?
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

  // 2. 寮€鏀綜atmull-Rom鎻掑€?(绔偣閽充綅)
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

  // 鍏堢敤Catmull-Rom鎷熷悎骞虫粦璺緞, 娑堥櫎榧犳爣鎶栧姩
  auto smooth = smoothOpenPath(screenPoints, 12, 6);
  if (smooth.size() < 3)
    return 0.0f;

  // 鍦ㄥ钩婊戣矾寰勪笂璁＄畻绱杞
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
  // 璁＄畻姣忎釜鐐瑰埌寮︾殑鏈€澶у瀭鐩磋窛绂?
  float maxDist = 0.0f;
  ImVec2 farthestProj{};
  for (const auto &p : screenPoints) {
    float px = p.x - cs.chordStart.x;
    float py = p.y - cs.chordStart.y;
    // 鐐瑰埌寮︾殑鎶曞奖鍙傛暟 t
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
    cs.ratio = 1e10f; // 杩戜技鐩寸嚎 鈫?鏋佸ぇ姣斿€?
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
  // 寮х嚎鈫掓き鍦? 寮х嚎杩戜技涓烘き鍦嗙殑鍗婂懆绾?
  // 鏍稿績鍘熷垯: 璧风偣缁堢偣杩炵嚎(寮?浣滀负妞渾鐨勪竴鏉＄洿寰?
  // 鍗婅酱a(娌垮鸡鏂瑰悜)=寮﹂暱/2, 鍗婅酱b(鍨傜洿寮︽柟鍚?=鏈€澶у鸡楂?
  // 鍦ㄥ睆骞曞潗鏍囦笅璁＄畻鍑犱綍, 閬垮厤褰掍竴鍖栧潗鏍囩殑瀹介珮姣旀壄鏇?
  if (screenPoints.size() < 3)
    return {};

  ImVec2 chordStart = screenPoints.front();
  ImVec2 chordEnd = screenPoints.back();

  // 寮︽柟鍚?灞忓箷鍧愭爣)
  float dx = chordEnd.x - chordStart.x;
  float dy = chordEnd.y - chordStart.y;
  float chordLen = sqrtf(dx * dx + dy * dy);
  if (chordLen < 1e-6f)
    return {};

  // 寮﹀崟浣嶆柟鍚?u 鍜屽瀭鐩存柟鍚?p
  float ux = dx / chordLen;
  float uy = dy / chordLen;
  float px = -uy;
  float py = ux;

  // 妞渾涓績 = 寮︿腑鐐?
  float cx = (chordStart.x + chordEnd.x) * 0.5f;
  float cy = (chordStart.y + chordEnd.y) * 0.5f;

  // 鍗婅酱a = 寮﹂暱/2 (娌垮鸡鏂瑰悜) = 鐩村緞鐨勪竴鍗?
  float a = chordLen * 0.5f;

  // 鍗婅酱b = 鏈€澶у鸡楂?(鎵€鏈夌偣鍒板鸡鐨勬渶澶у瀭鐩磋窛绂? 灞忓箷鍧愭爣)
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

  // 鐢熸垚瀹屾暣妞渾閿氱偣(灞忓箷鍧愭爣)
  // 灞€閮ㄥ潗鏍囩郴: x杞?寮︽柟鍚?u), y杞?鍨傜洿鏂瑰悜(p)
  std::vector<ImVec2> anchors;
  anchors.reserve(numAnchors);
  for (int i = 0; i < numAnchors; i++) {
    float t = (float)i / (float)numAnchors * 2.0f * 3.14159265358979f;
    float lx = a * cosf(t); // 娌垮鸡鏂瑰悜
    float ly = b * sinf(t); // 娌垮瀭鐩存柟鍚?
    anchors.push_back(ImVec2(cx + lx * ux + ly * px,
                              cy + lx * uy + ly * py));
  }
  return anchors;
}

// ============================================================================
// Catmull-Rom 鏍锋潯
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

// Centripetal Catmull-Rom (alpha=0.5, 闈炲潎鍖€Hermite褰㈠紡, #1708):
// 鍒囩嚎 m=(瀵逛晶寮?/(鑺傜偣璺濆拰), 鍧囧寑鑺傜偣鏃朵笌uniform CR涓€鑷淬€?
// 鏁板鎬ц川: 浠绘剰闈炲潎鍖€閿氱偣鍒嗗竷涓嬫棤 cusp/loop/杩囧啿鑷氦 (Yuksel et al. 2011)
// 鈥?鏍规不甯冨皵缁撴灉閿氱偣瀵嗗害鎮畩瀵艰嚧鐨?鏉ュ洖寮姌閲嶅彔绾?銆?
// 鎻掑€兼€ф樉鐒? t=0 鈫?p1, t=1 鈫?p2銆?
ImVec2 catmullRomCentripetal(const ImVec2 &p0, const ImVec2 &p1,
                             const ImVec2 &p2, const ImVec2 &p3, float t) {
  auto dist = [](const ImVec2 &a, const ImVec2 &b) {
    float dx = b.x - a.x, dy = b.y - a.y;
    return std::sqrt(dx * dx + dy * dy);
  };
  float dt0 = dist(p0, p1), dt1 = dist(p1, p2), dt2 = dist(p2, p3);
  if (dt0 < 1e-9f)
    dt0 = 1e-9f; // 閲嶅悎鐐归€€鍖栦繚鎶?鏁板涓婁笉鍙戠敓, 闃插尽娴偣)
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
  // #1708: 鐭╁舰涓嶅啀璧扮洿绾垮杈瑰舰(绂佹姌绾? 鈥?isRect鐨勬棫寮?瑙掕緭鍏ュ崌绾т负
  // 姣忕洿瑙?鎺у埗鐐圭殑璐濆灏旂粨鏋勫悗缁熶竴 Catmull-Rom 閲囨牱(鐩磋竟/鐩磋闆跺亸宸?
  std::vector<ImVec2> upgraded;
  if (isRect && anchors.size() == 4)
    upgraded = rectCornerBezierAnchors(anchors);
  const std::vector<ImVec2> &pts = upgraded.empty() ? anchors : upgraded;

  std::vector<ImVec2> points;
  int n = (int)pts.size();
  if (n < 3 || segmentsPerArc < 1)
    return points;

  // r29h: 闈?瑙?isRect 澶氳竟褰?鈫?鐩寸嚎閲囨牱 (涓?sampleClosedCurveInto 鐨?
  //   r29f 璇箟瀵归綈: "鐢ㄦ埛鐪嬪埌鐨勭嚎妗?= 瀹為檯 mask 杈圭晫") 鈥?CR 骞虫粦鍦ㄩ攼瑙?
  //   椤剁偣鍒囩嚎杩囧啿 (瀹炴祴: 鑽夋鍙宠竟鐣岄敋鐐?x=0.99, CR 澶栧啿鍒?~0.9995) 鈫?
  //   mask 鍏夋爡鍖栬竟鐣屾瘮鏄剧ず妗嗙嚎瀹?~1.5%UV, GPU 鑽夐摼娌胯繃鍐插甫鐢熼暱鍑烘樉绀?
  //   妗?(34鏉″嚭妗嗚崏绾挎牴鍥? bezCheck 鍚屾簮 mask 鍏ㄨ繃 = 鏍￠獙鐩插尯)銆?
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
  // #1708: 鍚屼笂 鈥?isRect 4瑙掕緭鍏ュ崌绾?6鐐圭洿瑙掕礉濉炲皵鍚庣粺涓€ CR 閲囨牱(绂佹姌绾?
  std::vector<ImVec2> upgraded;
  if (isRect && anchors.size() == 4)
    upgraded = rectCornerBezierAnchors(anchors);
  const std::vector<ImVec2> &pts = upgraded.empty() ? anchors : upgraded;
  int n = (int)pts.size();
  if (n < 3 || segmentsPerArc < 1)
    return;
  // r29f: 闈?瑙?isRect 鈫?鐩寸嚎澶氳竟褰㈤噰鏍?鈥?CR 骞虫粦鎶婂杈瑰舰鏄剧ず鎴愬姬绾?
  //   涓?mask 鏍呮牸鍖栫殑鐩寸嚎璇箟涓嶄竴鑷?(鐢ㄦ埛鐪嬪埌鐨勭嚎妗嗏墵瀹為檯mask杈圭晫)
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
// 娓叉煋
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
  ImU32 invertedColor = IM_COL32(255, 152, 0, 255); // 姗欒壊 鈥?鍙嶇浉绾挎

  // Reused buffer avoids per-curve heap alloc on every ImGui rebuild.
  static std::vector<ImVec2> s_samples;
  static std::vector<ImVec2> s_anchorsScr;

  for (size_t ci = 0; ci < curves.size(); ci++) {
    const auto &curve = curves[ci];
    if (curve.anchors.size() < 3)
      continue;

    ImU32 curveColor = curve.inverted ? invertedColor : objectKindColor(curve.objectKind);
    ImU32 handleBorderColor = curveColor;

    // 鈽?1706 閲囨牱閲忚嚜閫傚簲(椤剁偣鐖嗙偢鏍规不): 閿氱偣寰堝鏃?瀹炰緥: 璇嗗埆鑽夊湴765閿氱偣)
    //   24娈?寮?鈫?18360閲囨牱鐐?鈮?74K ImGui椤剁偣, 瓒婅繃ImGui鍗昫raw鍛戒护65535椤剁偣
    //   杈圭晫瑙﹀彂鍛戒护鍒嗚, 鍒嗚鍚庣殑鍥惧厓(鏈洸绾挎帶鍒剁偣/鍚庣画鏇茬嚎/鍙抽敭鐢荤嚎棰勮)
    //   鍏ㄩ儴涓㈠け鍏夋爡鍖?鈥?鍗?鏍戞灄鎺у埗鐐瑰彲瑙佽€岃崏鍦版帶鍒剁偣娑堝け"鐨勭‘鍒囨牴鍥犮€?
    //   鎬婚噰鏍风偣鎸夆増2048涓婇檺鍙嶆帹姣忓姬娈垫暟(涓嬮檺2): 閿氱偣闂磋窛鏈韩宸叉暟鍍忕礌绾?
    //   2娈?寮х殑Catmull-Rom褰㈢姸淇濈湡瓒冲; 閿氱偣灏?鈮?5)鐨勬洸绾跨淮鎸?4娈靛師鏍枫€?
    const int spa = std::min(24, std::max(
        2, 2048 / (int)std::max<size_t>(curve.anchors.size(), 1)));
    sampleClosedCurveInto(curve.anchors, spa, s_samples, curve.isRect);
    for (auto &p : s_samples)
      p = normalizedToScreen(p, centerX, centerY, dispW, dispH, rotationDeg,
                             flipH);

    if (s_samples.size() >= 2)
      dl->AddPolyline(s_samples.data(), (int)s_samples.size(), curveColor, 2.0f,
                      ImDrawFlags_Closed);

    // #1741 (user directive): draw ALL control points — the old #1706 arc-length
    // LOD thinning (skip dots closer than 2.5x diameter) is removed. Dense
    // anchors must all be visible; hover/drag highlight (enlarged, amber) is
    // kept. Style unchanged: white filled core + curve-color outline, r=4.5px.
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
    // 妫€娴嬫槸鍚﹀浜庡弽鐩哥粯鍒剁姸鎬? 鐢眎nput_handler璁剧疆鐨刣rawInvertMode鏍囧織
    bool drawInverted = g_overlay.drawInvertMode;
    ImU32 drawColor = drawInverted ? IM_COL32(255, 152, 0, 180) : objectKindColor(kDefaultObjectKind, 180);
    ImU32 drawFillColor = drawInverted ? IM_COL32(255, 152, 0, 30) : objectKindColor(kDefaultObjectKind, 30);
    ImU32 drawHintColor = drawInverted ? IM_COL32(255, 152, 0, 80) : objectKindColor(kDefaultObjectKind, 80);
    if (g_overlay.drawRectMode) {
      // 鐭╁舰绾挎缁樺埗: 瀹炴椂鏄剧ず浠庤捣鐐瑰埌褰撳墠榧犳爣浣嶇疆鐨勭煩褰?
      ImVec2 &p0 = g_overlay.drawStartPoint;
      ImVec2 &p1 = g_overlay.drawPoints.back();
      dl->AddRect(p0, p1, drawColor, 0, 0, 2.0f);
      // 鍗婇€忔槑濉厖鎻愮ず
      dl->AddRectFilled(p0, p1, drawFillColor, 0);
    } else {
      // 鏇茬嚎缁樺埗: 鏄剧ず榧犳爣杞ㄨ抗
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
// #1702: 绾挎鍚堝苟/鍘婚噸 鈥?Clipper2 澶氳竟褰㈠竷灏旇繍绠?绮剧‘鍖归厤鑼冨洿)
//
// 鍚堝苟(union):  鍚岀被鍨?objectKind+inverted)閲嶅彔绾挎 鈫?鍗曟潯鏇茬嚎
// 鍘婚噸(difference): 鍏朵綑绾挎瑁佹帀涓庤鐐圭嚎妗嗙殑閲嶅彔閮ㄥ垎(琚偣绾挎鑷韩涓嶅彉)
// 娴佺▼: 鏇茬嚎--Catmull-Rom閲囨牱(24娈?寮?涓庢覆鏌撳悓婧?-->闂悎澶氳竟褰?
//       --Clipper甯冨皵-->缁撴灉澶栬疆寤?-椤剁偣婧簮(閿氱偣淇濆簭+浜ょ偣鏍囪)-->閿氱偣鐜噸寤?
// ============================================================================

namespace {

// 褰掍竴鍖朳0,1]鍧愭爣 鈫?Clipper鏁存暟鍩熺缉鏀?2^20鈮?.05e6): 鍒嗚鲸鐜噡9.5e-7,
// 4K鍥?3840px)涓娾増3.7e-3px, 杩滆秴鍍忕礌绾х簿搴﹁姹?
constexpr int64_t kBoolScale = int64_t(1) << 20;
// 褰掍竴鍖柭插煙閲嶅彔闈㈢Н闃堝€? 1e-8 鈮?1000px鍥句笂0.01px虏 鈥?鍏变韩杈?瑙掔偣鐩歌Е涓嶈鍒?
constexpr double kOverlapEpsNorm2 = 1e-8;

using ClipPath = Clipper2Lib::Path64;
using ClipPaths = Clipper2Lib::Paths64;

// 鏇茬嚎鈫掗棴鍚堥噰鏍峰杈瑰舰(Clipper鏁存暟鍩?; 涓庢覆鏌撳悓婧?24娈?寮atmull-Rom, 鐭╁舰鐩寸嚎杈?
// 鈽?1708w 瑙勮寖鍖?Normalize): 璇嗗埆鍣０/缁樺埗鎶栧姩浼氫娇閿氱偣鐜嚜浜?铦跺舰鎵撶粨),
// NonZero濉厖涓嬭嚜浜ょ幆鏈夋晥闈㈢Н缂╂按鐢氳嚦涓虹┖(娓叉煋鎻忚竟鐪嬬潃瀹屾暣浣嗗竷灏?闅愯韩"),
// 鍚堝苟/鍘婚噸鏃跺尯鍩熶涪澶便€傚厛瀵归噰鏍峰杈瑰舰Union鑷韩 鈫?杈撳嚭鏈夋晥濉厖鐨勮鑼冭竟鐣?
// (鍙兘澶氭潯瀛愯矾寰?, 鍚庣画甯冨皵/闈㈢Н/閲嶅彔鍒ゅ畾鍏ㄩ儴鍩轰簬瑙勮寖褰㈢姸, 涓嶅啀涓㈠尯鍩熴€?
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

// a鈭゜ 閲嶅彔闈㈢Н(褰掍竴鍖柭? 闈炶礋); 鍙傛暟涓鸿鑼冨寲澶氳矾寰?
double intersectAreaNorm(const ClipPaths &a, const ClipPaths &b) {
  ClipPaths inter = Clipper2Lib::Intersect(a, b, Clipper2Lib::FillRule::NonZero);
  double area = 0;
  for (const auto &p : inter)
    area += Clipper2Lib::Area(p);
  return std::fabs(area) / ((double)kBoolScale * kBoolScale);
}

// 鍒ゅ畾Clipper璺緞鏄惁钀藉湪杞村榻愮煩褰㈣竟鐣屼笂(4椤剁偣鎴栧甫鍏辩嚎鍐椾綑鐐?,
// 鏄垯杈撳嚭鐭╁舰4瑙?涓庤緭鍏ュ悓鏂瑰悜鐜粫) 鈥?union甯镐繚鐣欏叡绾块《鐐? 涓嶈兘鍙湅size==4
// 鈽?1708w 寮哄寲: 閫愯竟蹇呴』杞村榻?姘村钩鎴栧瀭鐩? 鈥?鏃у垽瀹氬彧鏌?椤剁偣閮藉湪bbox杈逛笂",
// 姝ｄ簲/鍏?鍏竟褰㈢瓑鍑稿杈瑰舰鐨勬瘡涓《鐐规伆濂介兘鏄煇鍧愭爣鏋佸€?鈫?琚鍒ゅ缂╂垚
// 杞村榻愮煩褰? 鍚堝苟鍚巄lob缁嗚妭鍏ㄤ涪("鍚堝苟鍙墿鐭╁舰")銆?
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
  // 鎵€鏈夌偣蹇呴』浣嶄簬4鏉¤竟鐣岃竟涔嬩竴涓?
  for (const auto &pt : path) {
    if (pt.x != minX && pt.x != maxX && pt.y != minY && pt.y != maxY)
      return false;
  }
  // 姣忔潯杈瑰繀椤绘按骞虫垨鍨傜洿(鏂滆竟=闈炶酱瀵归綈澶氳竟褰? 绔嬪嵆鎷掔粷)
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
// 椤剁偣婧簮(Vertex Trace) 鈥?#1702b 闈為噸鍙犲尯鍩熸帶鍒剁偣淇濇寔鍘熸牱:
// 甯冨皵缁撴灉杞粨 = 杈撳叆杞粨瀛愰泦 + 鏂颁氦鐐广€傜粨鏋滈《鐐归€愪竴婧簮:
//   鍛戒腑鍘熼敋鐐?鈫?淇濈暀绮剧‘鍘熷潗鏍?闈為噸鍙犲尯鍩熸帶鍒剁偣鍘熸牱)
//   鍛戒腑鏅€氶噰鏍风偣(Catmull-Rom缁嗗垎鐐? 鈫?鍒犻櫎(閿氱偣鐢卞師閿氱偣+Catmull-Rom閲嶇幇)
//   鍏朵綑 鈫?鏂颁氦鐐?鈫?淇濈暀(閲嶅彔杈圭晫)
// 缁撴灉閿氱偣鎬绘暟鍙楅绠楁帶鍒? 鈮?3脳杈撳叆閿氱偣鎬绘暟(#8109), 瑙乼racedAnchorLoop
// ============================================================================

// 鏁存暟鍩熷潗鏍?鈫?鍝堝笇key(鍧愭爣闈炶礋, [0,2^20])
inline int64_t traceKey(int64_t x, int64_t y) { return (x << 32) | y; }
inline int64_t traceKey(const Clipper2Lib::Point64 &p) {
  return traceKey(p.x, p.y);
}

struct VertexTrace {
  std::unordered_map<int64_t, ImVec2> anchors;     // 鍘熼敋鐐?鈫?绮剧‘鍘熷潗鏍?
  std::unordered_set<int64_t> rectAnchors;         // isRect杈撳叆閿氱偣(鐩磋瑙勫垯)
  std::unordered_map<int64_t, ImVec2> baseAnchors; // 鍘婚噸: base(鍒囧壊)鏇茬嚎閿氱偣 鈫?
                                                   // 绮剧‘鍧愭爣(閲嶅彔杈圭晫瀹屽叏澶嶇敤)
  std::unordered_map<int64_t, float> anchorTurn;   // 閿氱偣key 鈫?鍘熸洸绾胯浆鍚慶os
                                                   // (寮﹀悜, cat0"鐢ㄦ埛鎶樿鍘熻矊"
                                                   // 鍒ゆ嵁 + 鍙岀偣鍖栧垽鎹敤鍘熻浆鍚?鈥?
                                                   // bool杞粨閭诲眳琚垹鍚庢枩璺?
                                                   // 鏂瑰悜浼氳鍒? 蹇呴』鏌ュ師鏇茬嚎)
  std::unordered_set<int64_t> twinMembers;         // 鍘熸洸绾块噸鍚堝鎴愬憳閿氱偣(#8122)
                                                   // 鈥?CR涓篊1杩炵画鏍锋潯, 闈為噸鍚堥敋
                                                   // 鐐瑰鍒囩嚎鎭掕繛缁? 鍞竴鍒囧悜涓?
                                                   // 杩炵画鐐?V,V閲嶅悎瀵?鈫?"鎶樿缁?
                                                   // 鏋勬湰浣?鐨勬湰璐ㄥ垽鎹? 鐭╁舰瑙?
                                                   // C,C鏄垚鍛?鍙岀偣鍖栨仮澶嶇粨鏋?,
                                                   // 绋€鐤忓钩婊戝姬閿?8閿氬渾寮﹀悜
                                                   // 72.7掳/cos0.298鍋囬攼鎶?闈炴垚鍛?
                                                   // (涓嶅弻鐐瑰寲, 寮у師璨孋R鎭掔瓑)
  std::unordered_set<int64_t> samples;             // 鏅€氶噰鏍风偣(闈為敋鐐? 鍒犻櫎)
  std::unordered_map<int64_t, int> sampleOwner;    // 閲囨牱鐐筴ey 鈫?灞炰富鏇茬嚎搴忓彿
  std::vector<ClipPaths> memberBorders;            // 鍚勭粍鍛樻洸绾跨殑瑙勮寖鍖栭噰鏍?
                          // 澶氳竟褰?鈥?浜ょ偣纭: samples鍛戒腑椤剁偣鑻ヤ綅浜?闈炲睘涓?
                          // 缁勫憳鐨勮竟鐣屼笂 鈫?涓ゆ洸绾跨湡浜ょ偣(浜ょ偣鍧愭爣鍙兘鎭板ソ鎾炰笂
                          // 鏈洸绾块噰鏍峰簭鍒? 濡侺褰㈡暣鍧愭爣鍦烘櫙), 蹇呴』鍒at1淇濈暀
  int inputAnchors = 0; // 杈撳叆閿氱偣鎬绘暟(棰勭畻 = 3脳姝ゅ€? #8109淇濋櫓涓?
  int budget = 0;       // >0 = 鏄惧紡棰勭畻(鍘婚噸: 琚绾挎閿氱偣鏁?6)

  // 閲囨牱骞剁櫥璁颁竴鏉℃洸绾跨殑閿氱偣/閲囨牱鐐广€?
  // asBase=true(鍘婚噸): 閿氱偣娉ㄥ唽鍒?baseAnchors 鈥?缁撴灉杞粨鍛戒腑鏃剁簿纭鐢?base
  // 鎺у埗鐐?#1708: 閲嶅彔澶勪笖闈炰氦鍙夊鐨勬帶鍒剁偣蹇呴』瀹屽叏澶嶇敤閲嶅彔绾挎鎺у埗鐐?,
  // 閲嶅彔杈圭晫涓?base 鍘熸洸绾块€愭 CR 鎭掔瓑 鈫?涓ゆ潯绾挎涓ヤ笣鍚堢紳;
  // base 鐨勯噰鏍风偣鍚屾牱娉ㄥ唽 samples(杞粨涓?base 寮ф椤剁偣椤诲垽涓洪噰鏍风偣鍒犻櫎,
  // 鍚﹀垯鍏ㄨ鍒や负"鏂颁氦鐐?瀵艰嚧鍙岀偣鍖栫垎鐐?銆?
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
        baseAnchors[k] = a; // 閲嶅彔杈圭晫鎺у埗鐐瑰畬鍏ㄥ鐢?base(#1708)
      } else {
        anchors[k] = a;
        if (c.isRect)
          rectAnchors.insert(k); // isRect閿氱偣: 鐩磋鍙岀偣鍖栬鍒?cat3)
      }
      // 鍘熸洸绾胯浆鍚?鍙岀偣鍖栧垽鎹?: 璺宠繃闆堕暱閭诲眳(閲嶅悎鍙岀偣缁撴瀯)鍙栨渶杩戞湁鏁堥偦鐐?
      // 骞剁櫥璁拌閿氱偣鏄惁宸叉槸閲嶅悎瀵规垚鍛?宸叉槸 V,V 缁撴瀯鍒欐棤闇€鍐嶈ˉ鐐?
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
      // 閲嶅悎瀵规垚鍛樼櫥璁?#8122): skipCoincident 璺宠繃鍗宠鏄庨偦閿氫笌鏈敋閲嶅悎 鈥?
      // 璇ラ敋鐐规槸 V,V 鎶樿缁撴瀯鏈綋(濡傜煩褰?6鐐圭粨鏋勭殑瑙掔偣C,C)
      if (jp != (i - 1 + na) % na || jn != (i + 1) % na)
        twinMembers.insert(k);
    }
    for (const auto &p : pts) {
      int64_t k = traceKey((int64_t)std::llround((double)p.x * kBoolScale),
                           (int64_t)std::llround((double)p.y * kBoolScale));
      // base 閿氱偣涓嶈繘 samples 鈥?鍚﹀垯杞粨鍒嗙被鏃?samples 浼樺厛鍛戒腑浼氭妸
      // base 閿氱偣鍒や负閲囨牱鐐瑰垹闄? 閲嶅彔杈圭晫澶嶇敤澶辨晥(#1708)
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
    // memberBorders[owner] = 璇ョ粍鍛樿鑼冨寲閲囨牱澶氳竟褰?涓巆urveToClipPaths鍚屾簮)
  }
};
// ============================================================================
// 婧簮閿氱偣鐜噸寤?v4 (#1708): 浜ゅ弶澶勮礉濉炲皵鎶樿绮剧‘鎷熷悎 + 鐩磋4鎺у埗鐐?+ 绂佹姌绾?
// 娓叉煋鍗冲畾涔? 鏇茬嚎褰㈢姸 鈮?centripetal CR(閿氱偣搴忓垪) 鈫?閿氱偣搴忓垪涓嶅彉鈬掑舰鐘舵亽绛夈€?
// 椤剁偣鍒嗙被(甯冨皵杈撳嚭椤剁偣閫愪竴婧簮):
//   0=鍘熼敋鐐? 绮剧‘鍘熷潗鏍囧師鏍疯緭鍑?鈥?闈為噸鍙犱笖闈炰氦鍙夊鎺у埗鐐圭粷涓嶆敼鍙?#1708);
//     閲囨牱鐐瑰叏鍒? 閿氱偣闂村姬娈电敱 CR 鍏紡浠庡師閿氱偣閲嶇幇(娓叉煋鍗冲畾涔? 闆堕噰鏍锋崯澶?
//   1=甯冨皵鏂颁氦鐐? 杈撳嚭 V,V 鍙岀偣(2涓柊鎺у埗鐐?鈭?"浜ゅ弶澶?~4涓?) 鈥?鍙岀偣浣?V 澶?
//     鍏?鍑哄垏绾垮悇绮剧‘娌挎墍鍦ㄨ竟鏂瑰悜 鈫?鎶樿閿愬埄涓旀洸绾跨簿纭粡杩囦氦鐐瑰潗鏍?
//   2=閲囨牱鐐? 鍏ㄥ垹(CR閲嶇幇, 鎶樼嚎閲囨牱鐐规棤瀛樺湪浠峰€?鈥?绂佹姌绾跨殑閿氱偣绾у惈涔?
//   3=isRect閿氱偣: 杞悜瑙?5掳鏃跺弻鐐瑰寲 鈫?涓庨偦杈归敋鐐规瀯鎴?姣忕洿瑙?鎺у埗鐐?缁撴瀯;
//     鍏辩嚎鐩磋竟閿氱偣(turn鈮?)鍗曠偣淇濈暀(CR鍏辩嚎鍒囩嚎=绮剧‘鐩寸嚎, 鍘熸牱涓嶆敼)
//   4=base閿氱偣(鍘婚噸): 绮剧‘澶嶇敤 base 鎺у埗鐐? 杞悜瑙?60掳(base鐭╁舰瑙掔瓑閿愭姌瑙?
//     鍙岀偣鍖栬创鍚?base 鐩磋; 骞虫粦寮ч敋鐐瑰崟鐐?鈫?CR 閫愭鎭掔瓑閲嶇幇 base 鏇茬嚎
// 鍙岀偣绔?鍏辩嚎閿氱偣閾剧殑 CR 娈靛垏绾垮叏娌胯竟鏂瑰悜 鈫?鐩寸嚎杈圭簿纭棤榧撳寘(绂佹姌绾夸笖绂?
// 鍦嗚鍖?銆傜姝换浣曞潎鍖€琛ョ偣/娉ㄥ叆/棰勭畻鍒嗛厤 鈥?浜ゅ弶澶勪箣澶栭浂鏂板鎺у埗鐐广€?
// ============================================================================
// 寮﹂珮瀹瑰樊(褰掍竴鍖?: 浜ゅ弶杩囨浮鍖哄姬娈?RDP 鐣欑偣闃堝€?(~8px@4K / 2px@1000px)
constexpr float kRdpEps = 0.002f;

// RDP 鑷€傚簲淇濆舰(杩唬鏍堝紡): 閲囨牱杩愯娈礫s..e](涓ょ鍥哄畾椤剁偣a/b)鐩稿寮︾殑鏈€澶?
// 寮﹂珮 > kRdpEps 鏃剁暀鏈€杩滅偣骞堕€掑綊缁嗗垎 鈥?寮鎸夋洸鐜囩暀鏈€灏戠偣銆佺洿澶勫綊闆躲€?
// 浠呯敤浜?鍚氦鐐?base閿氱偣绔?鐨勮繃娓″尯寮ф: 寮ц浜ょ偣瑁佹柇鍚庝袱绔師閿氱偣鐨?CR
// 瀵逛晶鍙傝€冪偣涓㈠け, 涓嶅灚鐐瑰垯绋€鐤忛敋鐐瑰姬 CR 鍒囩嚎濉屽姬(鍑稿姬娑堝け)銆?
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
  // 1. 椤剁偣鍒嗙被 + 绮剧‘鍧愭爣杩樺師(閿氱偣绫绘浛鎹负鍘熺簿纭潗鏍? Clipper鍙湁閲忓寲鍊?
  std::vector<ImVec2> coord((size_t)m);
  std::vector<char> cat((size_t)m);
  std::vector<float> origTurn((size_t)m, 2.0f); // 鍘熸洸绾胯浆鍚慶os(2=鏈煡)
  std::vector<char> twinM((size_t)m, 0); // 鍘熸洸绾块噸鍚堝鎴愬憳(缁撴瀯鏈綋,#8122)
  for (int i = 0; i < m; i++) {
    const auto &v = path[(size_t)i];
    int64_t k = traceKey(v);
    ImVec2 p{(float)((double)v.x / kBoolScale),
             (float)((double)v.y / kBoolScale)};
    auto it = t.anchors.find(k);
    if (it != t.anchors.end()) {
      coord[(size_t)i] = it->second; // 鍘熼敋鐐圭簿纭師鍧愭爣
      cat[(size_t)i] = t.rectAnchors.count(k) ? 3 : 0;
    } else {
      auto ib = t.baseAnchors.find(k);
      if (ib != t.baseAnchors.end()) {
        coord[(size_t)i] = ib->second; // base鎺у埗鐐圭簿纭鐢?#1708) 鈥?
                                       // 浼樺厛绾ч珮浜巗amples(base閿氱偣鍚宬ey
                                       // 涔熸槸base閲囨牱鐐? 涓嶅緱鍒や负閲囨牱鍒犻櫎)
        cat[(size_t)i] = 4;
      } else if (t.samples.count(k)) {
        // 浜ょ偣纭: 璇ュ潗鏍囪嫢浣嶄簬"闈炲睘涓?缁勫憳鏇茬嚎鐨勮竟鐣屼笂 鈫?涓ゆ洸绾跨湡浜ょ偣
        // (浜ょ偣鍧愭爣鍙兘鎭板ソ鎾炰笂鏈洸绾块噰鏍峰簭鍒? 濡侺褰㈡暣鍧愭爣鍦烘櫙) 鈫?cat1淇濈暀;
        // 鍚﹀垯涓烘櫘閫氶噰鏍风偣 鈫?cat2鍒犻櫎(CR鐢遍敋鐐归噸鐜?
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
              // P 鍦?a鈫抌 绾挎涓?鏁存暟鍩熺簿纭?: 鍙夌Н0 + 鍙傛暟鑼冨洿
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
        coord[(size_t)i] = p; // 甯冨皵鏂颁氦鐐?闈為噰鏍风偣銆侀潪宸茬煡閿氱偣)
        cat[(size_t)i] = 1;
      }
    }
    auto iturn = t.anchorTurn.find(k);
    if (iturn != t.anchorTurn.end())
      origTurn[(size_t)i] = iturn->second; // 鍘熸洸绾胯浆鍚?鍙岀偣鍖栧垽鎹?
    if (t.twinMembers.count(k))
      twinM[(size_t)i] = 1; // V,V鎶樿缁撴瀯鏈綋(#8122)
  }
  // 闂悎璺緞棣栧熬閲嶅椤剁偣(褰掍竴鍖栧潗鏍囦竴鑷?鍘绘帀灏鹃儴
  while (m > 1 && std::fabs(coord[0].x - coord[(size_t)m - 1].x) < 1e-9f &&
         std::fabs(coord[0].y - coord[(size_t)m - 1].y) < 1e-9f)
    m--;
  if (m < 3)
    return {};
  // 2. 閲囨牱杩愯娈?cat==2)澶勭悊:
  //    a) 涓ょ鍚師閿氱偣(0/3/4) 鈫?鍏ㄥ垹: 鍘熼敋鐐瑰簭鍒椾笉鍙? CR閫愭鎭掔瓑閲嶇幇鍘?
  //       鏇茬嚎(闈炰氦鍙夊闆舵柊澧炴帶鍒剁偣 鈥?#1708"闈為噸鍙犻潪浜ゅ弶澶勭姝㈡敼鍙?,
  //       椋庝富#8122: 閲嶅彔鍒囧壊娈靛畬鍏ㄥ鐢ㄥ師绾挎鎺у埗鐐?
  //    b) 涓ょ鍧囦氦鐐?1) 鈫?RDP鑷€傚簲淇濆舰鍨偣(浜ゅ弶杩囨浮鍖?: 璺ㄧ晫鐭姬娈典袱绔?
  //       鏃犻敋鐐瑰彲澶嶇敤, 涓嶅灚鍒?鐐笴R濉屽姬(15e鍑稿姬娑堝け鏁欒); 鍨偣鍦ㄥ師寮т笂=
  //       CR杩囩偣鎷熷悎, 寮鏈€灏戠偣鐩村褰掗浂(鐩寸嚎娈靛鸡楂?鑷劧涓嶅灚)
  std::vector<char> keep((size_t)m, 0);
  {
    int start = 0;
    while (start < m && cat[(size_t)start] == 2)
      start++;
    if (start == m) {
      for (int q = 0; q < m; q++) // 婧簮瀹屽叏miss: 鍏ㄤ繚鐣欎繚璇佽疆寤撴湁鏁?
        keep[(size_t)q] = 1;
    } else {
      int prevFix = start;
      for (int cnt = 1; cnt <= m; cnt++) {
        int idx = (start + cnt) % m;
        if (cat[(size_t)idx] == 2)
          continue;
        if ((prevFix + 1) % m != idx) { // prevFix鈫抜dx 涔嬮棿鏄噰鏍疯繍琛屾
          char lc = cat[(size_t)prevFix], rc = cat[(size_t)idx];
          // #1708椋庝富#8122: 浠?涓ょ鍧囦负浜ょ偣"鐨勮法鐣屾(鏃犲師閿氱偣鍙鐢? 鐩寸嚎
          // 娈靛鸡楂?鑷劧涓嶅灚/鐭姬娈靛灚鐐逛繚褰?浜ゅ弶杩囨浮鍖哄厑璁哥殑鏂扮偣)鎵峈DP鍨?
          // 鍘熼敋鐐圭鍙備笌([閿氣啋閿歖/[閿氣啋浜)涓€寰嬩笉鍨?鈥?鍨噰鏍风偣=闈炰氦鍙夊
          // 鏂伴€犳帶鍒剁偣(妞渾寮т笂澶瑰嚭FOREIGN鍨偣), 涓旈敋鐐瑰簭鍒楄姹℃煋鈫掑姬褰?
          // 鍋忕鍘熺嚎妗?"鎶樼嚎鎰?)銆傛亽绛夐噸鐜? 閿氱偣闂村師寮х敱 CR 閫愭绮剧‘閲嶇幇
          if (lc == 1 && rc == 1)
            rdpKeep(coord, keep, (prevFix + 1) % m, (idx - 1 + m) % m,
                    prevFix, idx);
        }
        prevFix = idx;
      }
    }
  }
  // 3. 鍥哄畾鐐规敹闆?cat!=2)
  std::vector<int> fixed;
  fixed.reserve((size_t)m);
  for (int i = 0; i < m; i++)
    if (cat[(size_t)i] != 2)
      fixed.push_back(i);
  int nf = (int)fixed.size();
  if (nf < 3) {
    // 寮傚父闃插尽: 婧簮瀹屽叏miss(鍥哄畾鐐?3) 鈥?鍏ㄩ《鐐逛繚鐣欎繚璇佽疆寤撴湁鏁?
    std::vector<ImVec2> out;
    out.reserve((size_t)m);
    for (int i = 0; i < m; i++)
      out.push_back(coord[(size_t)i]);
    return out;
  }
  // 4. 杈撳嚭鐜瀯寤?鐜簭): 鍥哄畾鐐?+ RDP淇濆舰鍨偣(cat2, 鍗曠偣)
  std::vector<int> ring;
  ring.reserve((size_t)nf + 8);
  for (int i = 0; i < m; i++)
    if (cat[(size_t)i] != 2 || keep[(size_t)i])
      ring.push_back(i);
  int nr = (int)ring.size();
  if (nr < 3) {
    // 寮傚父闃插尽: 杈撳嚭鐜?3(婧簮瀹屽叏miss) 鈥?鍏ㄩ《鐐逛繚鐣欎繚璇佽疆寤撴湁鏁?
    std::vector<ImVec2> out;
    out.reserve((size_t)m);
    for (int i = 0; i < m; i++)
      out.push_back(coord[(size_t)i]);
    return out;
  }
  // 棰勭畻淇濋櫓涓?#8109): 杈撳嚭鎬绘暟(鏈€鍧?鍏ㄩ儴鍥哄畾鐐瑰弻鐐瑰寲)瓒呴绠楁椂绛夐棿闅旀娊绋€
  // 鍨偣 鈥?鍥哄畾鐐?鍙岀偣缁撴瀯涓嶅姩, 鍙墛淇濆舰鍨偣(姝ｅ父鍦烘櫙杩滀綆浜庨绠?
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
          if (seen++ % step == 0) // 绛夐棿闅斾繚鐣欏灚鐐?
            ring2.push_back(i);
        } else {
          ring2.push_back(i);
        }
      }
      ring = std::move(ring2);
      nr = (int)ring.size();
    }
  }
  // 5. 鍙岀偣鍖栬緭鍑?cat1鐪熸姌瑙掑弻鐐?缂撲氦鐐瑰崟鐐?/ cat3 鍘熻浆鍚?5掳 / cat4 鍘熻浆鍚?
  //    >60掳): 鍒ゆ嵁鐢?鍘熸洸绾胯浆鍚?鑰岄潪bool杞粨閭诲眳鏂瑰悜 鈥?鐩磋竟涓婁繚鐣欑殑鍘熼敋鐐?
  //    鍏惰疆寤撻偦灞?涓棿閲囨牱鐐瑰凡鍒?鏄繙澶勭偣, 寮﹀悜鏂滅┛浼氳鍒よ浆鎶樺鑷村弻鐐瑰寲寮?
  //    鎶? 鍘熻浆鍚戞弿杩伴敋鐐瑰湪鍘熺嚎妗嗕腑鐨勭湡瀹炲嚑浣曞睘鎬?鐩磋竟鐐箃urn鈮?涓嶅弻鐐瑰寲,
  //    鐩磋/閿愯鐐瑰弻鐐瑰寲=鎶樿缁撴瀯), 涓庨偦灞呯█鐤忔棤鍏?
  auto turnCos = [&](int a, int i, int b) {
    const ImVec2 &P = coord[(size_t)a];
    const ImVec2 &C = coord[(size_t)i];
    const ImVec2 &N = coord[(size_t)b];
    float inx = C.x - P.x, iny = C.y - P.y;
    float outx = N.x - C.x, outy = N.y - C.y;
    float li = std::sqrt(inx * inx + iny * iny);
    float lo = std::sqrt(outx * outx + outy * outy);
    if (li < 1e-12f || lo < 1e-12f)
      return 1.0f; // 闆堕暱杈?鏃犺浆鍚?
    return (inx * outx + iny * outy) / (li * lo);
  };
  // 6. 鍙岀偣鍖栬緭鍑?+ 杩戣窛绋€閲?
  //    cat1 浜ょ偣: 杞粨杞悜>18掳(鐪熸姌瑙? 鈫?V,V鍙岀偣绮剧‘鎷熷悎鎶樿; 缂撹繃娓?鈮?8掳,
  //    杩戝钩琛岃竟/鐩稿垏寮忓渾浜? 鈫?鍗曠偣淇濆潗鏍?CR杩囩偣+鏂瑰悜杩炵画骞虫粦) 鈥?涓€寰嬪弻鐐?
  //    浼氬湪缂撲氦鐐瑰埗閫犳柟鍚戠‖绐佸彉("浣嶇疆閲嶅鐨勬帶鍒剁偣+瑙嗚鎶樼棔, 涓庡師鏇茬嚎涓嶅尮
  //    閰? 鈥?#1708椋庝富澶嶅鍙嶉)
  //    cat0/3/4 閿氱偣: 鍘熻浆鍚?鐭╁舰鐩磋/base閿愯) 鈭?杞粨閿愭姌(>60掳, 璇ラ敋鐐?
  //    鎭颁负浜ゅ弶鎶樿椤剁偣濡傛暣鍧愭爣鐩磋浜ょ偣) 鈫?鍙岀偣鍖? tcLoop闃堝€?.5鑰岄潪0.95 鈥?
  //    寮т笂閿氱偣鐨勭幆閭诲眳鏄殧娈靛鸡(寮?鍒囧悜宸殢閿氱偣绋€鐤忓害澧炲ぇ, 8閿氬渾22.5掳),
  //    0.95浼氭妸鍏ㄩ儴寮ч敋鐐硅鍙岀偣鍖?鎶樼嚎鎰?闈㈢Н缂╂按+鎭掔瓑鐮村潖)
  //    绋€閲? RDP鍨偣(cat2)涓庨偦灞呰创瀵?kMinSpacing鏃跺垹鍨偣 鈥?娑堥櫎"浣嶇疆閲嶅
  //    鐨勬帶鍒剁偣"; 鍥哄畾鐐逛笌V,V璁捐鎬ч噸鍚?鎶樿缁撴瀯鏈綋)淇濈暀
  struct OutPt {
    ImVec2 p;
    char cat;
  };
  constexpr float kJunctionTwinCos = 0.95f;  // 鈮?8掳: 绾氦鐐筩at1鍙岀偣鍖栭槇鍊?
  constexpr float kAnchorTwinCos = 0.5f;     // 鈮?0掳: 閿氱偣鍨媡cLoop閿愭姌闃堝€?
  constexpr float kMinSpacing = 0.006f;      // 璐村绋€閲婇槇鍊?~6px@1000px鍥?
  constexpr float kJunctionExtraTurnRad = 0.262f; // 鈮?5掳: 瓒呴杞姌鍙岀偣鍖栭槇鍊?
      // 杞粨杞姌瓒呰繃鍘熸洸绾胯嚜韬鸡鍚戣浆鎶?5掳浠ヤ笂 = 浜ゅ弶鎶樿椤剁偣(瑙佺粺涓€鍒ゆ嵁)
  std::vector<OutPt> out;
  out.reserve((size_t)nr * 2);
  for (int ri = 0; ri < nr; ri++) {
    int i = ring[(size_t)ri];
    char c = cat[(size_t)i];
    float tcLoop = turnCos(ring[(size_t)(ri - 1 + nr) % nr], i,
                           ring[(size_t)(ri + 1) % nr]);
    bool twin = false;
    if (c == 1) {
      twin = tcLoop < kJunctionTwinCos; // 鐪熸姌瑙掑弻鐐? 缂撹繃娓″崟鐐瑰钩婊?
    } else if (c == 0 || c == 3 || c == 4) {
      // 缁熶竴鍒ゆ嵁(#8122): 鈶犵粨鏋勬湰浣?鍘熸洸绾块噸鍚堝鎴愬憳(鐭╁舰瑙扖,C)鈫掑弻鐐瑰寲淇?
      // 鎸?鎺у埗鐐规姌瑙掔粨鏋? 鈶¤秴棰濊浆鎶?杞粨杞姌鏄捐憲瓒呰繃鍘熸洸绾胯嚜韬鸡鍚戣浆鎶?
      // (>15掳) 鈫?璇ラ敋鐐瑰湪缁撴灉杞粨涓壙鎷呬簡棰濆鎶樿=浜ゅ弶鎶樿椤剁偣鈫掑弻鐐瑰寲绮?
      // 纭嫙鍚堛€傛暟瀛﹀尯鍒? 闃舵褰氦鐐规挒鐭╁舰杈归敋鐐规暣鍧愭爣(杞粨90掳鐪熸姌 vs 鍘?
      // 鐩磋竟0掳杞姌, merge-transitive 4瑙掑渾婊戦潰绉?2.9%鏁欒)鈫掑弻鐐瑰寲 鉁? 8閿?
      // 鍦嗗姬閿氶殧娈靛鸡72.7掳鍋囬攼鎶?vs 鍘熷鸡鍚戣浆鎶?2.7掳鈫掕秴棰?掳鈫掍笉鍙岀偣鍖?寮у師
      // 璨孋R鎭掔瓑, "寮х嚎涓ぎ鍙岄噸鎺у埗鐐规姌绾?鏍规不) 鉁? 鐢ㄦ埛閿愬集閿氱偣鍘熻矊(鑷韩
      // 杞姌鈮ヨ疆寤撹浆鎶?鈫掍笉鍙岀偣鍖?鉁撱€傛函婧恗iss(origTurn鏈煡)閫€鍖栦负绾疆寤撻攼
      // 鎶樺垽瀹?tcLoop<kAnchorTwinCos)
      float tcOrig0 = origTurn[(size_t)i];
      float turnLoop = std::acos(std::clamp(tcLoop, -1.0f, 1.0f));
      float turnOrig = std::acos(std::clamp(tcOrig0, -1.0f, 1.0f));
      twin = twinM[(size_t)i] != 0 ||
             (tcOrig0 > 1.5f
                  ? (tcLoop < kAnchorTwinCos) // 婧簮miss鍏滃簳: 杞粨閿愭姌
                  : (turnLoop > turnOrig + kJunctionExtraTurnRad));
    }
    out.push_back({coord[(size_t)i], c});
    if (twin)
      out.push_back({coord[(size_t)i], c}); // 鎶樿鍙岀偣: 鍏?鍑哄垏绾垮悇娌胯竟鏂瑰悜
  }
  // 杩戣窛绋€閲? 鍨偣(cat2)涓庨偦灞呰创瀵?kMinSpacing 鈫?鍒犲灚鐐?鈥?娑堥櫎"浣嶇疆閲嶅鐨?
  // 鎺у埗鐐?(瑙嗚鎶樼棔/鎶樼嚎鎰? #8119椋庝富鍙嶉); 鍥哄畾鐐逛笌V,V璁捐鎬ч噸鍚?鎶樿
  // 缁撴瀯鏈綋)淇濈暀 鈥?鍙屽浐瀹氱偣璐村鏄姌瑙掔簿纭嫙鍚堢殑璁捐缁撴瀯, 涓嶆槸鍐椾綑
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
        continue; // 鍙屽浐瀹氱偣璐村(濡俈,V鎶樿缁撴瀯鏈綋)淇濈暀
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

// 鍗曟潯甯冨皵缁撴灉杞粨 鈫?BezierCurve(trace閿氱偣淇濆簭閲嶅缓): 杞村榻愮煩褰㈢壒鍒?
// (isRect=16鐐圭洿瑙掕礉濉炲皵缁撴瀯) + 婧簮閿氱偣鐜痸4(浜ゅ弶澶勫弻鐐?绂佹姌绾?;
// 閫€鍖?<3閿氱偣)杩斿洖false
bool clipPathToCurve(const ClipPath &poly, const BezierCurve &attrs,
                     const VertexTrace &trace, BezierCurve &out) {
  BezierCurve c = attrs; // 缁ф壙inverted/physics/objectKind
  ClipPath rect4;
  if (axisAlignedRectFromPath(poly, rect4)) {
    c.anchors.clear();
    for (const auto &pt : rect4)
      c.anchors.push_back({(float)((double)pt.x / kBoolScale),
                           (float)((double)pt.y / kBoolScale)});
    // #1708: 姣忕洿瑙?鎺у埗鐐硅礉濉炲皵缁撴瀯(绮剧‘鐩磋, 绂佹姌绾?
    c.anchors = rectCornerBezierAnchors(c.anchors);
    c.isRect = true;
  } else {
    std::vector<ImVec2> loop = tracedAnchorLoop(poly, trace);
    if (loop.size() < 3)
      return false;
    // #1741 (user directive): merged/dedup output hard cap too — ceil-step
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

// 閫掑綊鏀堕泦PolyTree鍏ㄩ儴闈炴礊澶栬疆寤?姣忎釜杩為€氬垎閲忎竴鏉?:
// 鏍光啋澶栬疆寤?L1)鈫掓礊(L2)鈫掓礊涓箣宀?L3,浠嶉潪娲?; 娲?base宓屽叆鍖哄煙,
// 鍗曟洸绾挎棤娉曡〃杈剧幆 鈥?鍙栧杞粨, mask璇箟鏃犳崯(娲炲尯鍩?base宸茶鐩?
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
  const BezierCurve base = curves[idx]; // 鍊兼嫹璐? 灞炴€у熀鍑?
  const ClipPaths basePaths = curveToClipPaths(base);
  if (basePaths.empty())
    return -1;

  // 1. 鍚岀被鍨?objectKind+inverted)鍊欓€?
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

  // 2. 浼犻€掗棴鍖?BFS): 涓巄ase杩為€?鐩存帴鎴栫粡鍏朵粬缁勫憳浼犻€掗噸鍙?鐨勫悓绫诲瀷绾挎鍏ㄧ粍
  //    鈥?淇濊瘉涓嶈浠庣粍鍐呭摢涓帶鍒剁偣瑙﹀彂, 鍚堝苟缁撴灉涓€鑷?瀵圭О鎬?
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
    return 0; // 鏃犲悓绫诲瀷閲嶅彔
  // 鍗冲皢淇敼 鈫?鎾ら攢蹇収(缂栬緫鍣ㄦā寮忎负no-op, 鐢眅ditorNotify缁熶竴鍘嗗彶绠＄悊)
  g_overlay.pushUndo();

  // 3. 骞堕泦(union): 鍏ㄧ粍(鍚勬垚鍛樿鑼冨寲瀛愯矾寰勬憡骞? 鈫?PolyTree;
  //    缁勮繛閫氣噿骞堕泦杩為€? 鐜舰浜ゅ弶浜х敓鐨勬礊鐢卞崟鏇茬嚎琛ㄨ揪涓嶄簡 鈥?鍙栨渶澶у杞粨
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

  // 4. 閿氱偣淇濆簭閲嶅缓: trace=缁勫唴鍏ㄩ儴绾挎(缁撴灉杞粨椤剁偣婧簮鍥炲師閿氱偣)
  VertexTrace trace;
  for (size_t gi = 0; gi < group.size(); gi++)
    trace.addCurve(curves[group[gi]], /*asBase=*/false, (int)gi);
  BezierCurve merged;
  if (!clipPathToCurve(best->Polygon(), base, trace, merged))
    return 0;

  // 5. 鎻愪氦: 寰呭垹绱㈠紩闄嶅簭鎺掑垪鍚庝粠澶у埌灏忓垹(BFS搴忛潪鍗囧簭, 闃插垹闄ゆ椂绱㈠紩鍋忕Щ);
  //    鍒犻櫎灏忎簬idx鐨勬垚鍛樹細浣縝ase浣嶇疆宸︾Щ 鈥?璁＄畻鍋忕Щ鍚庡師浣嶆斁鍚堝苟缁撴灉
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
  const BezierCurve base = curves[idx]; // 鑷韩涓嶅彉
  const ClipPaths basePaths = curveToClipPaths(base);
  if (basePaths.empty())
    return -1;

  // 棰勬壂鎻? 瀛樺湪閲嶅彔鎵嶅仛鎾ら攢蹇収(閬垮厤鏃犲彉鍖栨椂姹℃煋鎾ら攢鏍?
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
  g_overlay.pushUndo(); // 缂栬緫鍣ㄦā寮忎负no-op, 鐢眅ditorNotify缁熶竴鍘嗗彶绠＄悊

  int changed = 0;
  bool deletedWater = false;
  // 浠庡悗寰€鍓? 瑁佸壀浼氫娇1鏉♀啋N鏉?鎻掑叆)鎴栧垹闄? 鍊掑簭淇濊瘉绱㈠紩绋冲畾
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

    // diff = c 鈭?base (绮剧‘鍖归厤鑼冨洿); trace=c鑷韩(闈為噸鍙犲尯閿氱偣淇濆簭)
    Clipper2Lib::PolyTree64 sol;
    Clipper2Lib::BooleanOp(Clipper2Lib::ClipType::Difference,
                           Clipper2Lib::FillRule::NonZero, cpPaths, basePaths,
                           sol);
    std::vector<const Clipper2Lib::PolyPath64 *> outlines;
    collectOutlines(sol, outlines);

    VertexTrace trace;
    trace.addCurve(c, /*asBase=*/false, /*owner=*/0);    // 琚绾挎閿氱偣淇濆簭淇濈暀
    trace.addCurve(base, /*asBase=*/true, /*owner=*/1);  // base閿氱偣娉ㄥ唽澶嶇敤琛?
    // (#1708: 閲嶅彔澶勪笖闈炰氦鍙夊鐨勬帶鍒剁偣瀹屽叏澶嶇敤閲嶅彔绾挎鎺у埗鐐?鈥?閲嶅彔杈圭晫
    // 涓巄ase鍘熸洸绾块€愭CR鎭掔瓑, 涓ゆ潯绾挎涓ヤ笣鍚堢紳)
    trace.budget = (int)c.anchors.size() + 6; // #8109淇濋櫓涓? 鍘婚噸 鈮?N+6
    std::vector<BezierCurve> parts;
    parts.reserve(outlines.size());
    for (const auto *o : outlines) {
      BezierCurve nc;
      if (clipPathToCurve(o->Polygon(), c, trace, nc)) // 缁ф壙灞炴€?
        parts.push_back(std::move(nc));
    }
    if (parts.empty()) {
      // 瀹屽叏琚玝ase瑕嗙洊 鈫?鍒犻櫎
      if (c.objectKind == ObjectKind::Water)
        deletedWater = true;
      curves.erase(curves.begin() + j);
    } else {
      // 1鏉♀啋N鏉?蹇呰鏃惰嚜鍔ㄦ坊鍔犳帶鍒剁偣): 棣栨潯鍘熶綅鏇挎崲, 鍏朵綑绱ч殢鎻掑叆
      curves[j] = std::move(parts[0]);
      for (size_t k = 1; k < parts.size(); k++)
        curves.insert(curves.begin() + j + (int)k, std::move(parts[k]));
    }
    changed++;
  }
  // 琚垹鐨勬槸姘撮潰绾挎涓斿垹鍚庡凡鏃犲叾浣欐按闈?鈫?娓呴櫎鑷姩姘存尝绮掑瓙(鍚宒eleteCurve)
  if (deletedWater && !hasWaterSurfaceCurves() && particles::g_particleUI)
    particles::g_particleUI->clearWaterRippleParticles();
  return changed;
}

// ============================================================================
