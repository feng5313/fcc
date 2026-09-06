// ============================================================================
// particle_ui.cpp — 粒子系统演示场景实现
// ============================================================================
#include "particle_ui.h"
#include "color_popup.h"   // ColorPopupButton4
#include "config.h"        // g_config
#include "ui_theme.h"      // getAccentColor
#include "curve.h"         // OverlayState / imageParticles
#include "gl_helpers.h"    // ensureFBO, g_fbo, myGl*
#include "i18n.h"          // _()
#include "image_decoder.h" // PixelData
#include "insect_config.h" // InsectConfigManager
#include "log.h"
#include "particle_collision.h"
#include "particle_mesh.h"
#include "platform_time.h"       // platformGetTime (R3d分段插桩)
#include "platform_win32.h"      // g_hwnd
#include "plugins/plugin_host.h" // display override (music cover)
#include "softbody_render.h"     // getBreezeForceX/Y, getDirectWindForceX/Y
#include "texture_cache.h"       // g_pixelCache
#include "viewer.h"              // g_viewer (lastMouseX/Y, lmbWasDown)
#include "mouse_sampler.h"       // #7641 统一鼠标源(固定频率平滑,帧率无关)
#include <algorithm>
#include <atomic>   // #1778-R6(Z6a): owner线程路由
#include <chrono> // #1699R3c benchmarkScenarioMs 墙钟计时

// ==== #1778-R6(Z6a): 粒子owner线程路由实现 ====
namespace particles {
using ::g_imgPartMtx;   // #1778-R6(Z6a): 引入全局imageParticles互斥到本命名空间
static std::function<void(std::function<void()>)> s_ownerRoute;
static std::atomic<bool> s_ownerTidSet{false};
static std::atomic<std::thread::id> s_ownerTid{};
void setParticleOwnerRoute(std::function<void(std::function<void()>)> route) {
  s_ownerRoute = std::move(route);
}
void enterParticleOwnerThread() {
  s_ownerTid.store(std::this_thread::get_id());
  s_ownerTidSet.store(true);
}
bool onParticleOwnerThread() {
  return !s_ownerTidSet.load() ||
         std::this_thread::get_id() == s_ownerTid.load();
}
bool particleRouteActive() { return s_ownerRoute != nullptr; }
void particleRunOnOwner(std::function<void()> f) {
  if (s_ownerRoute && !onParticleOwnerThread())
    s_ownerRoute(std::move(f));
  else
    f();
}
} // namespace particles

// stbi_write_png for billboard test
#define STB_IMAGE_WRITE_IMPLEMENTATION_ALREADY
extern "C" int stbi_write_png(char const *filename, int w, int h, int comp, const void *data, int stride_in_bytes);
#include <mutex>
#include <thread>   // #1778-R6(Z6a): std::thread::id
#include <nlohmann/json.hpp>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>

#include "imgui.h"
#include "imgui_internal.h" // GImGui, GetCurrentWindowRead (面板拖拽检测)
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "imgui_impl_opengl3_loader.h"

namespace particles {

// 辅助：翻译标签 + "##id" 运行时拼接 (const char* 不能用字面量拼接)
static std::string TI(const char *label, const char *id) {
  return std::string(_(label)) + id;
}

// ============================================================================
// #1654: 带左右微调按钮的滑动条 (参考图片编辑器面板 editor_ui.cpp 的实现)
// 左右各加一个小箭头按钮, 步进 = (max-min)/1000 (int最小1), 长按按KeyRepeatRate重复
// ============================================================================
// 长按重复按钮: 首次点击立即触发, 之后长按按io.KeyRepeatRate重复(默认50ms=20次/秒)
static bool pRepeatButton(const char *label, const ImVec2 &size) {
  ImGui::PushButtonRepeat(true);
  bool clicked = ImGui::Button(label, size);
  ImGui::PopButtonRepeat();
  return clicked;
}

// 记录 pSlider* 中滑条本体(非按钮)的hover状态 — 供紧随其后的tooltip使用
// (组合控件后 ImGui::IsItemHovered 指向最后的">"按钮, 不再是滑条)
static bool s_pSliderHovered = false;
static bool pSliderWasHovered() { return s_pSliderHovered; }

// 滑条右侧的可见标签: label中"##"之前的部分 (与编辑器面板sliderRow布局一致)
static void pLabelRight(const char *label) {
  const char *hash = strstr(label, "##");
  ImGui::SameLine();
  if (hash)
    ImGui::TextUnformatted(label, hash);
  else
    ImGui::TextUnformatted(label);
}

// 带微调按钮的浮点滑条 (粒子面板统一使用; 标签格式fmt默认"%.3f")
static bool pSliderFloat(const char *label, float *v, float mn, float mx,
                         const char *fmt = nullptr) {
  bool changed = false;
  float step = (mx - mn) * 0.001f;
  float btnW = ImGui::GetFrameHeight() * 0.7f;
  // 面板使用PushItemWidth: 滑条宽度=ItemWidth扣除两侧按钮
  float sliderW = (std::max)(ImGui::CalcItemWidth() - 2.0f * btnW - 4.0f,
                             40.0f);
  ImGui::PushID(label);
  if (pRepeatButton("<", {btnW, 0})) {
    *v = std::clamp(*v - step, mn, mx);
    changed = true;
  }
  ImGui::SameLine(0, 2);
  ImGui::SetNextItemWidth(sliderW);
  changed = ImGui::SliderFloat("##s", v, mn, mx, fmt ? fmt : "%.3f") || changed;
  s_pSliderHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
  ImGui::SameLine(0, 2);
  if (pRepeatButton(">", {btnW, 0})) {
    *v = std::clamp(*v + step, mn, mx);
    changed = true;
  }
  ImGui::PopID();
  pLabelRight(label);
  return changed;
}

// 带微调按钮的浮点滑条 (自定义显示文本, 如风向点钟/模型分类名)
static bool pSliderFloatText(const char *label, float *v, float mn, float mx,
                             const char *display) {
  bool changed = false;
  float step = (std::max)((mx - mn) * 0.001f, 0.1f);
  float btnW = ImGui::GetFrameHeight() * 0.7f;
  float sliderW = (std::max)(ImGui::CalcItemWidth() - 2.0f * btnW - 4.0f,
                             40.0f);
  ImGui::PushID(label);
  if (pRepeatButton("<", {btnW, 0})) {
    *v = std::clamp(*v - step, mn, mx);
    changed = true;
  }
  ImGui::SameLine(0, 2);
  ImGui::SetNextItemWidth(sliderW);
  changed = ImGui::SliderFloat("##s", v, mn, mx, display) || changed;
  s_pSliderHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
  ImGui::SameLine(0, 2);
  if (pRepeatButton(">", {btnW, 0})) {
    *v = std::clamp(*v + step, mn, mx);
    changed = true;
  }
  ImGui::PopID();
  pLabelRight(label);
  return changed;
}

// 带微调按钮的整型滑条
static bool pSliderInt(const char *label, int *v, int mn, int mx,
                       const char *fmt = nullptr) {
  bool changed = false;
  int step = (std::max)(1, (int)((mx - mn) * 0.001f + 0.5f));
  float btnW = ImGui::GetFrameHeight() * 0.7f;
  float sliderW = (std::max)(ImGui::CalcItemWidth() - 2.0f * btnW - 4.0f,
                             40.0f);
  ImGui::PushID(label);
  if (pRepeatButton("<", {btnW, 0})) {
    *v = std::clamp(*v - step, mn, mx);
    changed = true;
  }
  ImGui::SameLine(0, 2);
  ImGui::SetNextItemWidth(sliderW);
  changed = ImGui::SliderInt("##s", v, mn, mx, fmt ? fmt : "%d") || changed;
  s_pSliderHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
  ImGui::SameLine(0, 2);
  if (pRepeatButton(">", {btnW, 0})) {
    *v = std::clamp(*v + step, mn, mx);
    changed = true;
  }
  ImGui::PopID();
  pLabelRight(label);
  return changed;
}

ParticleUI *g_particleUI = nullptr;

ParticleUI::~ParticleUI() { shutdown(); }

bool ParticleUI::init(int screenW, int screenH) {
  screenW_ = screenW;
  screenH_ = screenH;
  // #1778 Z6c-v2: 各阶段计时(worker GL就绪218ms拆解, 启动关键路径)
  auto iuNow = []() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  };
  double iuT0 = iuNow();
  dbgPrint("[particle_ui] init(%d,%d): initParticleTextures... (+%.0fms)\n",
           screenW, screenH, 0.0);
  fflush(stderr);
  if (!initParticleTextures()) {
    dbgPrint("[particle_ui] Failed to init textures\n");
    return false;
  }
  dbgPrint("[particle_ui] textures OK, initParticleSystem... (+%.0fms)\n",
           iuNow() - iuT0);
  fflush(stderr);
  // 固定池 1M; 禁用运行时动态扩容 (否则帧率不回升)
  if (!initParticleSystem(1048576)) {
    dbgPrint("[particle_ui] Failed to init particle system\n");
    return false;
  }
  dbgPrint("[particle_ui] system OK, initCollisionSystem... (+%.0fms)\n",
           iuNow() - iuT0);
  fflush(stderr);
  if (!initCollisionSystem(screenW, screenH)) {
    dbgPrint("[particle_ui] Failed to init collision system (non-fatal)\n");
  }
  dbgPrint("[particle_ui] collision OK, initParticleMeshes... (+%.0fms)\n",
           iuNow() - iuT0);
  fflush(stderr);
  if (!initParticleMeshes()) {
    dbgPrint("[particle_ui] Failed to init meshes (non-fatal)\n");
  }
  dbgPrint("[particle_ui] meshes OK, finalizing... (+%.0fms)\n",
           iuNow() - iuT0);
  fflush(stderr);
  g_particleSystem->setScreenSize(screenW, screenH);
  if (g_particleTextures) {
    g_particleSystem->setAtlasUVs(g_particleTextures->getAtlasUVs(),
                                  g_particleTextures->getAtlasCount());
  }
  if (g_particleMeshes) {
    g_particleSystem->setMeshData(g_particleMeshes->getAllMeshes(),
                                  g_particleMeshes->getMeshCount());
  }
  // #1778 出图后卡死治理定案(对照实验实测): 驱动SASS JIT成本thread-local —
  // 后台线程warmup(phys=1905ms)后, 主线程stage1 warmup仍重收(phys=2118ms)。
  // JIT源自巨型physics CS(216KB源码)的IL→SASS编译, glProgramBinary路径
  // 绕过NV driver cache, 每次进程启动必付一次。收敛到主线程stage1一次性
  // 收取(时点=图片显示后约2s, 粒子尚未渲染, 首帧update/render零lazy —
  // main_dx11 pumpParticleAsync stage1), 后台不做(纯浪费+拖慢GL就绪)。
  return true;
}

void ParticleUI::shutdown() {
  clearAllSlotEmitters();
  shutdownParticleMeshes();
  shutdownCollisionSystem();
  shutdownParticleSystem();
  shutdownParticleTextures();
}

void ParticleUI::clearEmitters() {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { clearEmitters(); });
  if (g_particleSystem) {
    for (int id : emitterIds_)
      g_particleSystem->removeEmitter(id);
  }
  emitterIds_.clear();
  syncCurrentSlotEmitters();
}

void ParticleUI::clearAllSlotEmitters() {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { clearAllSlotEmitters(); });
  if (g_particleSystem) {
    // 清除emitterIds_中的emitter (当前slot)
    for (int id : emitterIds_)
      g_particleSystem->removeEmitter(id);
    // 清除所有slot groups中的emitter
    for (auto &group : slotEmitterGroups_) {
      for (int id : group)
        g_particleSystem->removeEmitter(id);
    }
    // 清除粒子系统中的所有emitter (防止有未跟踪的emitter残留)
    g_particleSystem->clearEmitters();
  }
  slotEmitterGroups_.clear();
  emitterIds_.clear();
  pendingKillAll_ = true; // 下一帧在GL上下文中清除所有存活粒子
}

void ParticleUI::syncCurrentSlotEmitters() {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { syncCurrentSlotEmitters(); });
  if (currentSlot_ >= 0 && currentSlot_ < (int)slotEmitterGroups_.size())
    slotEmitterGroups_[currentSlot_] = emitterIds_;
}

void ParticleUI::rebuildCurrentSlotEmitter() {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { rebuildCurrentSlotEmitter(); });
  // 仅重建当前slot的emitter, 不影响其他slot的emitter
  if (!g_particleSystem)
    return;

  // 1. 移除当前slot的旧emitter
  for (int id : emitterIds_)
    g_particleSystem->removeEmitter(id);
  emitterIds_.clear();

  // 2. 确保slotEmitterGroups_足够大
  if (currentSlot_ >= (int)slotEmitterGroups_.size())
    slotEmitterGroups_.resize(currentSlot_ + 1);

  // 3. 创建新emitter (使用当前面板成员变量)
  setupEnvironment();
  if (currentPreset_ >= (int)PresetEffect::CustomPresetBase) {
    // 自定义预设: 使用当前面板参数(用户可实时修改)创建emitter
    ParticleSettings cs = getSettings();
    cs.preset = currentPreset_;
    createCustomEmitter(cs, emitterIds_);
  } else {
    // 单粒子类型模式 (自定义)
    ParticleSettings cs = getSettings();
    cs.preset = -1;
    createCustomEmitter(cs, emitterIds_);
  }

  // 4. 同步到slotEmitterGroups_
  syncCurrentSlotEmitters();
}

void ParticleUI::rebuildAllEmitters() {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { rebuildAllEmitters(); });
  // 重建所有slot的emitter (图片尺寸/位置/缩放变化时调用)
  // 关键: 必须用当前媒体的完整slot列表,
  // 不能只用lastAppliedSettings_或只重建currentSlot_ 否则缩放/FBO尺寸变化时,
  // 第2个及之后的slot发射器停在旧世界坐标, 粒子一出生就被边界回收 →
  // "莫名停止发射"
  // #1778-R6(Z6a): 本函数读imageParticles且可跑在粒子GL线程
  // (updateAndRender路径) → 与主线程load/面板写互斥
  if (!g_particleSystem)
    return;

  extern OverlayState g_overlay;
  std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
  auto it = g_overlay.imageParticles.find(g_overlay.currentImage);
  if (it != g_overlay.imageParticles.end() && !it->second.empty()) {
    auto &vec = it->second;
    int savedSlot = currentSlot_;
    if (savedSlot >= 0 && savedSlot < (int)vec.size())
      vec[savedSlot] = getSettings();
    applySettingsList(vec);
    // applySettingsList 会把面板切回 slot 0, 恢复用户正在编辑的slot
    if (savedSlot > 0 && savedSlot < (int)vec.size()) {
      currentSlot_ = savedSlot;
      setMembersFromSettings(vec[savedSlot]);
      currentPreset_ =
          (vec[savedSlot].preset >= (int)PresetEffect::CustomPresetBase)
              ? vec[savedSlot].preset
              : -1;
      active_ = vec[savedSlot].active;
      if (savedSlot < (int)slotEmitterGroups_.size())
        emitterIds_ = slotEmitterGroups_[savedSlot];
      else
        emitterIds_.clear();
    }
    return;
  }

  if (!lastAppliedSettings_.empty()) {
    applySettingsList(lastAppliedSettings_);
  } else if (currentPreset_ >= (int)PresetEffect::CustomPresetBase) {
    applyPreset();
  } else {
    rebuildCurrentSlotEmitter();
  }
}

void ParticleUI::setupEnvironment() {
  Environment &env = g_particleSystem->getEnvironment();
  env.groundY = -screenH_ * 0.5f;
  // 边界margin按屏幕尺寸比例: 4K等高分屏需要更大的绝对margin
  // 发射器sizeY可达sh*0.1, 需要boundMaxY > sh*0.5 + sh*0.05 + 安全余量
  float margX = screenW_ * 0.15f;
  float margY = screenH_ * 0.15f;
  // #1696: 固定位置+半径的出生圆盘可延伸图外 — margin按全部固定位置slot
  // 的最大半径扩展 (R = radius * max(sw,sh), 位置在图内最多再探出1个R)
  float maxRad = maxFixedEmitRadiusPx();
  if (maxRad > 0.0f) {
    margX += maxRad;
    margY += maxRad;
  }
  env.boundMinX = -screenW_ * 0.5f - margX;
  env.boundMaxX = screenW_ * 0.5f + margX;
  env.boundMinY = -screenH_ * 0.5f - margY;
  env.boundMaxY = screenH_ * 0.5f + margY;
  env.boundMinZ = -500;
  env.boundMaxZ = 500;
  // #1686: 粒子面板无全局参数! 面板风力/湍流只写per-emitter(applyEmitterPose),
  // 禁止写入全局env_.windBase/windTurbulence (会串到其他slot/全屏雨/DX水波)
  env.windBaseX = 0.0f; env.windBaseY = 0.0f; env.windBaseZ = 0.0f;
  env.windTurbulence = 0.0f;
  env.windScale = 0.1f;
  env.windTimeScale = 0.3f;

  // ImageArea: particle FBO cropped to image AABB; image fills FBO
  scopeW_ = (float)screenW_;
  scopeH_ = (float)screenH_;
  scopeOffX_ = 0.0f;
  scopeOffY_ = 0.0f;
}

void ParticleUI::applyPreset() {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { applyPreset(); });
  clearEmitters();
  if (!g_particleSystem)
    return;
  setupEnvironment();
  if (currentPreset_ >= (int)PresetEffect::CustomPresetBase) {
    int idx = currentPreset_ - (int)PresetEffect::CustomPresetBase;
    if (idx < (int)customPresets_.size()) {
      // 使用当前面板参数(getSettings)创建emitter, 不覆盖用户实时修改的值
      // (旧代码调用setMembersFromSettings(customPresets_[idx].settings)导致参数无法编辑)
      ParticleSettings cs = getSettings();
      cs.preset = currentPreset_;
      createCustomEmitter(cs, emitterIds_);
    }
  }
  syncCurrentSlotEmitters();
}

void ParticleUI::applyCustomParamsToEmitters(const std::vector<int> &ids) {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this, ids] { applyCustomParamsToEmitters(ids); });
  if (!g_particleSystem || ids.empty())
    return;
  // 自定义参数永远应用 (不再有useCustomParams开关)
  // 程序化模型映射: paramTexIdx_=0 → textureIndex=-1(随机), N → N-1
  int actualTexIdx = (paramTexIdx_ == 0) ? -1 : paramTexIdx_ - 1;
  int nEm = (int)ids.size();
  for (int id : ids) {
    EmitterConfig &em = g_particleSystem->getEmitter(id);
    em.windFactorOverride = paramWindFactor_;
    em.sizeOverride = paramSize_;
    em.vfxA = vfxA_;
    em.vfxB = vfxB_;
    em.vfxC = vfxC_;
    em.vfxD = vfxD_;
    em.vfxE = vfxE_;
    em.vfxF = vfxF_;
    em.glowR = glowR_;
    em.glowG = glowG_;
    em.glowB = glowB_;
    em.sfxVolume = fwSfxVolume_;
    em.fwMaxRandomKinds = fwMaxRandomKinds_;
    // 各向异性/法线贴图 (per-emitter)
    em.anisoR = (anisoMode_ >= 1) ? anisoR_ : 0.0f;
    em.anisoG = (anisoMode_ >= 1) ? anisoG_ : 0.0f;
    em.anisoB = (anisoMode_ >= 1) ? anisoB_ : 0.0f;
    em.anisoStrength = (anisoMode_ >= 1) ? anisoStrength_ : 0.0f;
    em.normalMapEnabled = normalMapEnabled_;
    em.normalStrength = normalStrength_;
    if ((ParticleType)selectedType_ == ParticleType::Fire) {
      // 风感度 0~1 → 发射域 4~12 (与 VS 歪斜共用同一滑条)
      float wf = std::clamp(paramWindFactor_, 0.0f, 1.0f);
      float sep = 4.0f * (1.0f + 2.0f * wf);
      em.sizeX = sep;
      em.sizeY = sep;
      em.sizeZ = 24.0f;
    }
    em.lifeOverride = paramLife_;
    em.speedOverride = paramSpeed_;
    em.massOverride = paramMass_;
    em.emitRate = paramEmitRate_;
    em.maxParticles = std::max(particleCount_ / nEm, 1);
    // 昆虫: INI中color_enabled=true的变体始终使用自定义颜色
    // 强制色时若用户未开自定义色(useCustomColor_=false), 用变体INI经典色
    // (paramHue_可能是旧档/其它类型残留的stale值, 禁止写入 — 与renderUI统一)
    bool forceCustomColor = false;
    float fHue = 0.f, fSat = 0.f, fLit = 0.f;
    if ((ParticleType)selectedType_ == ParticleType::Insect && actualTexIdx >= 0) {
      const auto& ic = InsectConfigManager::instance().get(actualTexIdx);
      if (ic.colorEnabled) {
        forceCustomColor = true;
        if (!useCustomColor_) {
          fHue = ic.colorHue; fSat = ic.colorSat; fLit = ic.colorLit;
        }
      }
    }
    if (actualTexIdx < 0 || (!useCustomColor_ && !forceCustomColor)) {
      em.colorHue = -1.0f;
      em.colorSaturation = -1.0f;
      em.colorLightness = -1.0f;
    } else if (forceCustomColor && !useCustomColor_) {
      em.colorHue = fHue;
      em.colorSaturation = fSat;
      em.colorLightness = fLit;
    } else {
      em.colorHue = paramHue_;
      em.colorSaturation = paramSaturation_;
      em.colorLightness = paramLightness_;
    }
    em.colorAlpha = paramAlpha_;
    em.textureIndex = actualTexIdx;
    em.emitPositionMode = emitPositionMode_;
    if (paramMeshIdx_ == 0)
      em.shape = EmitterShape::Box;
    else if (paramMeshIdx_ == 1)
      em.shape = EmitterShape::Sphere;
    else if (paramMeshIdx_ == 2)
      em.shape = EmitterShape::Disk;
    else if (paramMeshIdx_ == 3)
      em.shape = EmitterShape::Cone;
  }
}

void ParticleUI::applyTypeDefaults(int typeIdx, bool force) {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this, typeIdx, force] { applyTypeDefaults(typeIdx, force); });
  if (typeIdx == (int)ParticleType::Splash)
    typeIdx = (int)ParticleType::Ripple;

  // force=true时跳过早返回, 强制走全量重置 (用于"恢复默认"按钮)
  // 类型按钮始终改当前slot的类型, 不因列表里已有同类型而切走
  // (新增后再点「飞鸟」应把当前slot换成飞鸟, 而不是跳到已有飞鸟slot)
  if (!force) {
  // 当前类型按钮被点击且已有活跃emitter: 不重置
  if (selectedType_ == typeIdx && !emitterIds_.empty() && active_) {
    return;
  }
  } // end if (!force)
  selectedType_ = typeIdx;
  if (g_particleTextures) {
    switch ((ParticleType)typeIdx) {
    case ParticleType::Leaf:
      g_particleTextures->ensureSlots(TEX_LEAF_BASE, TEX_LEAF_COUNT);
      break;
    case ParticleType::Petal:
      g_particleTextures->ensureSlots(TEX_PETAL_BASE, TEX_PETAL_COUNT);
      break;
    case ParticleType::Dandelion:
      g_particleTextures->ensureSlots(TEX_DAND_BASE, 10);
      break;
    case ParticleType::Paper:
      g_particleTextures->ensureSlots(TEX_PAPER_BASE, 10);
      break;
    case ParticleType::Spark:
      g_particleTextures->ensureSlots(TEX_SPARK_BASE, 10); // #7913 火星开放10种模型
      break;
    case ParticleType::Bird:
      g_particleTextures->ensureSlots(TEX_FLY_BASE, TEX_FLY_COUNT);
      break;
    case ParticleType::Snow:
      g_particleTextures->ensureSlots(TEX_SNOW_BASE, 10);
      break;
    case ParticleType::Rain:
      g_particleTextures->ensureSlots(TEX_RAIN_BASE, 1);
      break;
    case ParticleType::Hail:
      g_particleTextures->ensureSlots(TEX_HAIL_BASE, 10); // #1699 雪雹陨10变体
      break;
    case ParticleType::Lightning:
      g_particleTextures->ensureSlots(TEX_LIGHT_BASE, 10);
      break;
    case ParticleType::Fire:
      g_particleTextures->ensureSlots(TEX_FIRE_BASE, 10);
      break;
    case ParticleType::Steam:
      g_particleTextures->ensureSlots(TEX_STEAM_BASE, 10);
      break;
    case ParticleType::Smoke:
      g_particleTextures->ensureSlots(TEX_SMOKE_BASE, 10);
      break;
    case ParticleType::Firework:
      g_particleTextures->ensureSlots(TEX_FW_BASE, 10);
      break;
    case ParticleType::Ripple:
      g_particleTextures->ensureSlots(TEX_RAIN_BASE, 1);
      break;
    case ParticleType::Insect:
      g_particleTextures->ensureSlots(TEX_INSECT_BASE, TEX_INSECT_COUNT);
      g_particleTextures->ensureSlots(TEX_WING_PNG_BASE, TEX_WING_PNG_COUNT);
      // #1599/#7658: perlin改为异步请求 — cache缺失时后台worker生成(不卡主线程~2s),
      // 就绪前 getPerlinNormalTex()=0, shader采样得0, flush时自动上传GPU+cache自愈 (#7658删除worley)
      g_particleTextures->requestPerlinNormalTexAsync();
      break;
    default:
      break;
    }
  }
  TypeParams tp = getDefaultParams((ParticleType)typeIdx);

  // === 全量重置: 禁止上一类型参数串味 ===
  windStrength_ = 3.0f;   // #1654: 风力默认3
  windDirection_ = 300.0f; // #1686g: 风向默认300°(=旧10点左上), 0~360°顺时针(12点=上)
  turbulence_ = 1.0f;
  paramGravity_ = 9.8f;
  paramWindFactor_ = tp.windFactor;
  paramSize_ = tp.sizeBase;
  paramLife_ = tp.lifeBase;
  paramSpeed_ = tp.speedBase;
  paramBounce_ = (tp.bounceFactor > 0.01f) ? tp.bounceFactor : 0.3f;
  paramTexIdx_ = 0;
  paramMeshIdx_ = 0;
  paramAlpha_ = 1.0f;
  useCustomColor_ = false; // #1674: 全量重置禁止上一类型串味 (单模型类型在case内再开)
  paramMass_ = getDefaultMass((ParticleType)typeIdx);
  paramHue_ = 90.0f;
  paramSaturation_ = 0.7f;
  paramLightness_ = 0.5f;
  pixelCollision_ = getDefaultPixelCollision((ParticleType)typeIdx);
  breezeScale_ = getDefaultBreeze((ParticleType)typeIdx);
  airwaveScale_ = getDefaultAirwave((ParticleType)typeIdx);
  emitPositionMode_ = 0;
  emitPosX_ = 0.5f;
  emitPosY_ = 0.5f;
  emitRadius_ = 0.0f; // #1696: 切换类型全量重置半径
  particleCount_ = 100;
  paramEmitRate_ = 50.0f;
  getDefaultVfx((ParticleType)typeIdx, vfxA_, vfxB_, vfxC_);
  vfxD_ = getDefaultVfxD((ParticleType)typeIdx);
  vfxE_ = getDefaultVfxE((ParticleType)typeIdx);
  vfxF_ = getDefaultVfxF((ParticleType)typeIdx);
  if ((ParticleType)typeIdx == ParticleType::Lightning) {
    glowR_ = 0.2196f;
    glowG_ = 0.7412f;
    glowB_ = 0.9725f; // #38bdf8
  }

  // 面板公共默认值 (恢复默认时也走这条路径; 所有参数最终per-emitter写入)
  viewAngle_ = 0.5f;     // 平视
  lightDirRoll_ = 90.0f; // 默认: 上方亮 (太阳从上方照射)
  lightDirPitch_ = 0.0f; // 默认: 正面全亮 (v52: 所有粒子类型默认0)
  lightDirStr_ = 1.0f;
  mouseAttract_ = -0.2f; // 轻排斥

  switch ((ParticleType)typeIdx) {
  case ParticleType::Leaf:
    paramHue_ = 90;
    paramLightness_ = 0.45f;
    paramSaturation_ = 0.7f;
    // #7847: fcc.jpg落叶柳叶实测默认值 (count/发射率/寿命, 顶部发射)
    particleCount_ = 15;
    paramEmitRate_ = 5.6f;
    paramLife_ = 12.0f;
    emitPositionMode_ = 1;
    break; // 顶部
  case ParticleType::Petal:
    paramHue_ = 340;
    paramLightness_ = 0.70f;
    paramSaturation_ = 0.8f;
    // #7847: 同落叶
    particleCount_ = 15;
    paramEmitRate_ = 5.6f;
    paramLife_ = 12.0f;
    emitPositionMode_ = 1;
    break; // 顶部
  case ParticleType::Paper:
    // #7847: 同落叶
    particleCount_ = 15;
    paramEmitRate_ = 5.6f;
    paramLife_ = 12.0f;
    emitPositionMode_ = 1; // 顶部
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Dandelion:
    particleCount_ = 20;
    paramEmitRate_ = 30.0f;
    emitPositionMode_ = 3; // 逆风侧
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Snow:
    // #1699R6 (风主#8039): 鱼群默认发射位置=固定位置 x0.66,y0.2 半径0.2 —
    // 粒子出生和活动范围用固定位置半径参数; emitPosY为y向上坐标(0=底部,1=顶部)
    particleCount_ = 100;
    paramEmitRate_ = 45.0f;
    emitPositionMode_ = 4;
    emitPosX_ = 0.66f;
    emitPosY_ = 0.2f;
    emitRadius_ = 0.2f;
    mouseAttract_ = vfxC_; // #1699R6h6: 同步鼠标吸引默认值 (与昆虫/鸟同门)
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Rain:
    particleCount_ = 64;
    paramEmitRate_ = 40.0f;
    paramAlpha_ = 0.3f; // #1643: 雨默认不透明度 0.3 (原0.2偏淡)
    emitPositionMode_ = 1; // 顶部
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Hail:
    particleCount_ = 50;
    paramEmitRate_ = 56.0f;
    emitPositionMode_ = 1; // 顶部
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Steam:
    particleCount_ = 14;
    paramEmitRate_ = 10.0f;
    paramSize_ = 300.0f;
    windDirection_ = 270.0f; // #1733(风主#8167): 云雾默认风向270°(=正左), 覆盖全局300°默认
    emitPositionMode_ = 1; // 顶部
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Lightning:
    particleCount_ = 4;
    paramEmitRate_ = 3.0f;
    emitPositionMode_ = 0; // 全图
    windStrength_ = 0.0f;
    turbulence_ = 0.0f;
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Spark:
    particleCount_ = 20;
    paramEmitRate_ = 30.0f;
    paramLife_ = 3.0f; // #1674: 火星默认寿命3秒
    emitPositionMode_ = 2; // #1674: 火星默认底部发射
    // #7913 火星开放10种发光模型: 随机模式+贴图色(萤火虫/星芒/十字/螺旋/六角/光环/熔滴/电弧/流星/喷溅)
    paramTexIdx_ = 0;
    useCustomColor_ = false;
    paramHue_ = -1.0f;  // 随机模型用贴图色
    break;
  case ParticleType::Firework:
    // 配额=并发烟花壳数; 默认全图升空
    particleCount_ = 5;
    paramEmitRate_ = 3.0f;
    emitPositionMode_ = 0; // 全图
    windStrength_ = 0.15f;
    turbulence_ = 0.25f;
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Fire:
    particleCount_ = 3;
    paramEmitRate_ = 3.0f;
    emitPositionMode_ = 4;
    emitPosX_ = 0.50f;
    emitPosY_ = 0.78f; // 固定位置
    paramAlpha_ = 0.97f;
    windStrength_ = 0.35f;
    turbulence_ = 0.35f;
    // paramWindFactor_ 已由 getDefaultParams = 0.2
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Smoke:
    particleCount_ = 8;      // v58: 默认最大粒子数8
    paramEmitRate_ = 1.0f;   // v58: 发射速率默认1
    paramSize_ = 300.0f;     // v58: 恢复300
    paramSpeed_ = 1.0f;      // v58: 发射速度默认1
    emitPositionMode_ = 4;   // 固定位置 (v58: 烟雾默认固定位置升腾)
    emitPosX_ = 0.50f;
    emitPosY_ = 0.80f;       // 底部中间偏上 (出烟口)
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Bird:
    particleCount_ = 20;
    paramEmitRate_ = 5.0f;  // 所有飞鸟默认发射率5
    emitPositionMode_ = 0;  // 全屏
    paramTexIdx_ = 0;       // 随机模型
    useCustomColor_ = false; // #1674: 多模型贴图色
    paramHue_ = -1.0f;      // 随机模型用贴图色
    mouseAttract_ = vfxC_;
    break;
  case ParticleType::Ripple:
    particleCount_ = 1;
    paramEmitRate_ = 12.0f;
    emitPositionMode_ = 0;
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Insect:
    particleCount_ = 20;
    paramEmitRate_ = 20.0f;
    emitPositionMode_ = 0; // 全屏
    paramHue_ = -1.0f;     // 随机模型用贴图色
    mouseAttract_ = vfxC_; // 同步鼠标吸引默认值
    stardustEnabled_ = false; // 星尘默认关
    break;
  default:
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  }
  if (typeIdx != (int)ParticleType::Leaf &&
      typeIdx != (int)ParticleType::Petal &&
      typeIdx != (int)ParticleType::Insect &&
      typeIdx != (int)ParticleType::Spark &&  // #7913 火星多模型贴图色(hue=-1哨兵)
      typeIdx != (int)ParticleType::Bird)     // #1679 飞鸟多模型贴图色
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);

  // v46: 各向异性/法线贴图默认值
  applyAnisoDefaults(typeIdx, 0);

  currentPreset_ = -1;
  active_ = true;
  pendingKillAll_ = true; // 清掉上一类型残留粒子
  rebuildCurrentSlotEmitter();
}

// 各向异性/法线贴图默认值恢复 (切换模型分类和恢复默认按钮共用)
void ParticleUI::applyAnisoDefaults(int typeIdx, int texIdx) {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this, typeIdx, texIdx] { applyAnisoDefaults(typeIdx, texIdx); });
  ParticleType fpt = (ParticleType)typeIdx;
  // 昆虫指定变体: 从INI读取
  if (fpt == ParticleType::Insect && texIdx > 0) {
    auto& ic = InsectConfigManager::instance().get(texIdx - 1);
    anisoMode_ = ic.anisoEnabled ? 1 : 0;
    anisoR_ = ic.anisoR;
    anisoG_ = ic.anisoG;
    anisoB_ = ic.anisoB;
    anisoStrength_ = ic.anisoStrength;
    normalMapEnabled_ = ic.normalMapEnabled;
    normalStrength_ = 0.3f;
  } else if (fpt == ParticleType::Insect) {
    auto& ic = InsectConfigManager::instance().get(0);
    anisoMode_ = ic.anisoEnabled ? 1 : 0;
    anisoR_ = ic.anisoR;
    anisoG_ = ic.anisoG;
    anisoB_ = ic.anisoB;
    anisoStrength_ = ic.anisoStrength;
    normalMapEnabled_ = ic.normalMapEnabled;
    normalStrength_ = 0.3f;
  } else {
    bool isAnisoType =
        (fpt == ParticleType::Leaf || fpt == ParticleType::Petal);
    anisoMode_ = isAnisoType ? 1 : 0;
    anisoR_ = 0.529f;
    anisoG_ = 0.808f;
    anisoB_ = 0.922f;
    anisoStrength_ = 0.4f;
    // 法线贴图默认: 有纹理细节的类型=开; 其他=关
    normalMapEnabled_ =
        (fpt == ParticleType::Leaf || fpt == ParticleType::Petal ||
         fpt == ParticleType::Fire ||
         fpt == ParticleType::Steam || fpt == ParticleType::Smoke);
    normalStrength_ = 0.3f;
  }
}

// ============================================================================
// 测试接口: 模拟UI面板自定义类型按钮点击
// 与 renderUI() 中 typeNames[i] 按钮点击逻辑完全一致
// ============================================================================
void ParticleUI::simulateCustomButtonClick(int typeIdx) {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this, typeIdx] { simulateCustomButtonClick(typeIdx); });
  applyTypeDefaults(typeIdx);
}

void ParticleUI::setupAutoTestInsect(int isv) {
  // 1. 清除所有旧slot的发射器 (fcc.jpg元数据中的Leaf/Petal/Ripple等)
  clearAllSlotEmitters();
  if (g_particleSystem)
    g_particleSystem->killAllParticles();
  // 2. 设置Insect类型 (16)
  applyTypeDefaults((int)ParticleType::Insect);
  // 3. 设置全屏范围 (不依赖图片区域)
  scope_ = Scope::FullScreen;
  lastScope_ = Scope::FullScreen;  // 防止 updateAndRender 检测scope变化触发rebuildAll
  // 4. 设置变体: paramTexIdx_ = isv+1 (0=随机, N=N-1映射)
  paramTexIdx_ = isv + 1;
  useCustomColor_ = true;
  // 5. auto-test: 单只大蝴蝶居中渲染
  particleCount_ = 1;
  paramEmitRate_ = 1.0f;
  paramSize_ = 200.0f;
  // 6. 从INI读取该变体的参数
  auto& icfg = InsectConfigManager::instance();
  const auto& ic = icfg.get(isv);
  paramHue_ = ic.colorHue;
  paramSaturation_ = ic.colorSat;
  paramLightness_ = ic.colorLit;
  vfxA_ = ic.wingFreq;
  vfxB_ = ic.glow;
  vfxC_ = ic.mouseAttract;
  vfxF_ = ic.flySpeed; // #1674: 变体默认飞行速度
  mouseAttract_ = vfxC_;
  // 7. 写入emitter
  int actualTexIdx = paramTexIdx_ - 1;
  for (int id : emitterIds_) {
    if (!g_particleSystem || id < 0 || id >= g_particleSystem->getEmitterCount())
      continue;
    EmitterConfig &em = g_particleSystem->getEmitter(id);
    em.textureIndex = actualTexIdx;
    em.colorHue = paramHue_;
    em.colorSaturation = paramSaturation_;
    em.colorLightness = paramLightness_;
    em.vfxA = vfxA_;
    em.vfxB = vfxB_;
    em.vfxC = vfxC_;
    em.vfxF = vfxF_; // #1674: 飞行速度倍率
    em.colorAlpha = 1.0f;
    em.maxParticles = particleCount_;
    em.emitRate = paramEmitRate_;
    em.sizeOverride = paramSize_;
    // auto-test: 粒子从画面中心小范围发射, 零初速度
    em.posX = 0.0f; em.posY = 0.0f; em.posZ = 0.0f;
    em.sizeX = 10.0f; em.sizeY = 10.0f; em.sizeZ = 10.0f;
    em.speedOverride = 0.0f;
  }
}

} // namespace particles

// === 以下代码追加到文件末尾 (updateAndRender + renderUI + 全局函数) ===

#include "particle_ui.h"

namespace particles {

void ParticleUI::setPreset(int presetId) {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this, presetId] { setPreset(presetId); });
  currentPreset_ = presetId;
  pendingKillAll_ = true; // 先清除所有旧粒子，再重新发射
  // 自定义预设: 用户主动选择时，恢复预设保存的参数到面板
  if (presetId >= (int)PresetEffect::CustomPresetBase) {
    int idx = presetId - (int)PresetEffect::CustomPresetBase;
    if (idx < (int)customPresets_.size()) {
      setMembersFromSettings(customPresets_[idx].settings);
    }
  }
  applyPreset();
}

// === 自定义预设管理 ===
int ParticleUI::saveCustomPreset(const char *name) {
  CustomPreset cp;
  cp.name = name ? name : _(u8"未命名");
  cp.settings = getSettings();
  cp.settings.active = true;
  cp.settings.preset =
      (int)PresetEffect::CustomPresetBase + (int)customPresets_.size();
  customPresets_.push_back(cp);
  return cp.settings.preset;
}

void ParticleUI::renamePreset(int presetId, const std::string &newName) {
  if (presetId >= (int)PresetEffect::CustomPresetBase) {
    int idx = presetId - (int)PresetEffect::CustomPresetBase;
    if (idx >= 0 && idx < (int)customPresets_.size())
      customPresets_[idx].name = newName;
  }
}

void ParticleUI::deletePreset(int presetId) {
  if (presetId >= (int)PresetEffect::CustomPresetBase) {
    int idx = presetId - (int)PresetEffect::CustomPresetBase;
    if (idx >= 0 && idx < (int)customPresets_.size()) {
      customPresets_.erase(customPresets_.begin() + idx);
      // 重新编号后续预设的preset ID
      for (int i = idx; i < (int)customPresets_.size(); i++)
        customPresets_[i].settings.preset =
            (int)PresetEffect::CustomPresetBase + i;
      extern void settingsSave();
      settingsSave();
    }
  }
}

std::string ParticleUI::getPresetDisplayName(int presetId) const {
  if (presetId >= (int)PresetEffect::CustomPresetBase) {
    int idx = presetId - (int)PresetEffect::CustomPresetBase;
    if (idx >= 0 && idx < (int)customPresets_.size())
      return customPresets_[idx].name;
    return _(u8"未知预设");
  }
  return _(u8"未知");
}

void ParticleUI::getScopeRect(float &left, float &top, float &right,
                              float &bottom) const {
  if (scope_ == Scope::FullScreen || !g_viewer.dimsLoaded) {
    left = 0;
    top = 0;
    right = (float)screenW_;
    bottom = (float)screenH_;
    return;
  }
  // 与主图绘制一致: 中心=screen/2+offset, 尺寸=base*scale (90°互换宽高)
  // 禁止用旋转 AABB 放大 — 否则粒子 RT/叠加比实际图片大一圈
  float cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
  float cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
  float dispW = g_viewer.baseW * g_viewer.scale;
  float dispH = g_viewer.baseH * g_viewer.scale;
  if (g_viewer.isRotated90())
    std::swap(dispW, dispH);
  left = cx - dispW * 0.5f;
  top = cy - dispH * 0.5f;
  right = cx + dispW * 0.5f;
  bottom = cy + dispH * 0.5f;
}

// === #1682/#7949: 固定发射位置十字星图标 (多slot) ===
bool ParticleUI::isEmitIconVisible() const {
  // 显示条件: 粒子面板打开 && 图片已加载 (具体每个slot是否画由emitIconScreenPos判定)
  return showUI_ && g_viewer.dimsLoaded;
}

// slotSettingsOrPanel: slot索引有效时读imageParticles持久化值;
// slot==-1(当前编辑slot)读面板实时成员 (可能尚未写回)
// g_overlay 已由 curve.h 全局声明 (extern), 此处直接使用
static bool slotEmitPos(int slot, const ParticleSettings *&out) {
  // #1778-R6(Z6a): 可从粒子GL线程(updateAndRender图标定位)读取 → 互斥
  std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
  const auto &vec = g_overlay.imageParticles;
  auto it = vec.find(g_overlay.currentImage);
  if (it == vec.end() || slot < 0 || slot >= (int)it->second.size())
    return false;
  out = &it->second[slot];
  return true;
}

// #1696: 全部固定位置slot的最大发射半径(px) — 供bounds margin扩展
// (当前编辑slot用面板实时值, 可能尚未写回imageParticles)
float ParticleUI::maxFixedEmitRadiusPx() const {
  float base = (std::max)((float)screenW_, (float)screenH_);
  float best = 0.0f;
  // 当前编辑slot的面板实时值
  if (emitPositionMode_ == 4)
    best = std::clamp(emitRadius_, 0.0f, 1.0f) * base;
  // 其他slot的持久化值 (#1778-R6: 可从粒子GL线程调用 → 互斥)
  std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
  const auto &vec = g_overlay.imageParticles;
  auto it = vec.find(g_overlay.currentImage);
  if (it != vec.end()) {
    int n = (int)it->second.size();
    if (currentSlot_ >= 0 && currentSlot_ < n)
      n = currentSlot_; // currentSlot已用面板值, 跳过持久化副本
    for (int i = 0; i < n; i++) {
      const ParticleSettings &s = it->second[i];
      if (s.active && s.emitPositionMode == 4) {
        float r = std::clamp(s.emitRadius, 0.0f, 1.0f) * base;
        if (r > best)
          best = r;
      }
    }
  }
  return best;
}

bool ParticleUI::emitIconScreenPos(int slot, float &x, float &y) const {
  float radDummy;
  return emitIconScreenPosRad(slot, x, y, radDummy);
}

// #1696: 同emitIconScreenPos, 并输出该slot的归一化半径(0~1)供图标画圈
bool ParticleUI::emitIconScreenPosRad(int slot, float &x, float &y,
                                      float &rad) const {
  if (!isEmitIconVisible())
    return false;
  // 当前编辑slot: 用面板实时值; 其他slot: 用持久化值
  float ex, ey, er;
  if (slot == currentSlot_ || slot == -1) {
    if (emitPositionMode_ != 4)
      return false;
    ex = emitPosX_;
    ey = emitPosY_;
    er = emitRadius_;
  } else {
    const ParticleSettings *s = nullptr;
    if (!slotEmitPos(slot, s) || s->emitPositionMode != 4)
      return false;
    ex = s->emitPosX;
    ey = s->emitPosY;
    er = s->emitRadius;
  }
  float l, t, r, b;
  getScopeRect(l, t, r, b);
  if (r <= l || b <= t)
    return false;
  // 屏幕坐标: 归一化(0,0)=左上, (1,1)=右下; Y与emitter公式一致
  x = l + ex * (r - l);
  y = t + (1.0f - ey) * (b - t);
  // 半径px = radius * max(图片长,宽); 与applyEmitterPose一致(scope=屏幕尺寸)
  rad = std::clamp(er, 0.0f, 1.0f) * (std::max)(r - l, b - t);
  return true;
}

int ParticleUI::emitIconHitAll(float mx, float my) const {
  if (!isEmitIconVisible())
    return -1;
  const auto &vec = g_overlay.imageParticles;
  auto it = vec.find(g_overlay.currentImage);
  int slotCount = (it == vec.end()) ? 0 : (int)it->second.size();
  // 含currentSlot_ (可能尚未写回vec)
  int count = (std::max)(slotCount, currentSlot_ + 1);
  const float kHitR = 16.0f;
  float bestD2 = kHitR * kHitR;
  int best = -1;
  for (int i = 0; i < count; i++) {
    float ix, iy, irad;
    if (!emitIconScreenPosRad(i, ix, iy, irad))
      continue;
    (void)irad; // #1696追加: 半径圆圈仅视觉显示, 不参与命中
    float dx = mx - ix, dy = my - iy;
    float d2 = dx * dx + dy * dy;
    // #1696: 交互范围=十字星外切圆(kHitR)内 — 与半径活动圈无关,
    // 大半径时圆盘内部点击属于图片交互(拖图/选择), 不抢事件
    if (d2 <= bestD2) {
      bestD2 = d2;
      best = i;
    }
  }
  return best;
}

bool ParticleUI::emitIconHitTest(float mx, float my) const {
  return emitIconHitAll(mx, my) >= 0;
}

void ParticleUI::emitIconBeginDrag(int slot) {
  if (slot < 0)
    return;
  // #7949: 点击/拖动非当前slot的图标 → 自动切换到对应slot (与combo切换同路径)
  if (slot != currentSlot_) {
    extern std::recursive_mutex g_imgPartMtx;   // #1778-R6: 写imageParticles
    std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
    auto &vec = g_overlay.imageParticles[g_overlay.currentImage];
    if (slot < (int)vec.size() && currentSlot_ >= 0 &&
        currentSlot_ < (int)vec.size()) {
      vec[currentSlot_] = getSettings();
      syncCurrentSlotEmitters();
      currentSlot_ = slot;
      setMembersFromSettings(vec[slot]);
      currentPreset_ = vec[slot].preset;
      active_ = vec[slot].active;
      if (slot < (int)slotEmitterGroups_.size())
        emitterIds_ = slotEmitterGroups_[slot];
      else
        emitterIds_.clear();
    }
  }
  emitIconDragging_ = true;
}

void ParticleUI::emitIconDragTo(float mx, float my) {
  if (!emitIconDragging_)
    return;
  float l, t, r, b;
  getScopeRect(l, t, r, b);
  if (r <= l || b <= t)
    return;
  // 屏幕 → 归一化 (0~1, 钳制), 与emitIconScreenPos互逆
  emitPosX_ = std::clamp((mx - l) / (r - l), 0.0f, 1.0f);
  emitPosY_ = std::clamp(1.0f - (my - t) / (b - t), 0.0f, 1.0f);
  // 原地更新emitter位置 (#7949: 位置差写入一次性shift, 已有粒子GPU端实时平移跟随)
  if (!emitterIds_.empty() && g_particleSystem) {
    for (int id : emitterIds_) {
      EmitterConfig &em = g_particleSystem->getEmitter(id);
      float nx = scopeOffX_ + (emitPosX_ - 0.5f) * scopeW_;
      float ny = scopeOffY_ + (emitPosY_ - 0.5f) * scopeH_;
      em.shiftX += nx - em.posX;
      em.shiftY += ny - em.posY;
      em.posX = nx;
      em.posY = ny;
    }
  }
}

void ParticleUI::emitIconEndDrag() {
  emitIconDragging_ = false;
  emitIconScrollActive_ = false; // #1696: 结束拖拽复位滚轮调节标志
}

// #1696: 拖拽十字星期间滚轮调节半径 (dir: +1=放大, -1=缩小)
// 每格±0.03 (0~1约33格, 精细); 同步面板滑条成员+emitter圆盘(原地更新不重发射)
void ParticleUI::emitIconScroll(int dir) {
  if (!emitIconDragging_ || dir == 0)
    return;
  emitRadius_ = std::clamp(emitRadius_ + (dir > 0 ? 0.03f : -0.03f), 0.0f,
                           1.0f);
  emitIconScrollActive_ = true;
  if (!emitterIds_.empty() && g_particleSystem) {
    float er = emitRadius_ * (std::max)(scopeW_, scopeH_);
    for (int id : emitterIds_) {
      EmitterConfig &em = g_particleSystem->getEmitter(id);
      if (er > 0.5f) {
        em.shape = EmitterShape::DiskXY;
        em.sizeX = er;
        em.sizeY = er;
        em.sizeZ = 40.0f;
      }
      // 半径滚到0: shape恢复交由面板滑条路径/重建; 拖拽中保持现有形状即可
      // (emitRadius=0时新粒子按旧小尺寸圆盘, 与"几乎点发射"语义一致)
    }
  }
}

void ParticleUI::updateAndRender(float dt) {
  // 延迟GPU操作: 在GL context内执行killAllParticles
  // (即使当前slot未激活也要执行)
  if (pendingKillAll_) {
    if (g_particleSystem)
      g_particleSystem->killAllParticles();
    pendingKillAll_ = false;
  }

  // 在GL上下文中flush待上传的按需贴图 (ensureSlots标记的CPU端贴图)
  if (g_particleTextures)
    g_particleTextures->flushPendingUploads();

  // 多slot: 只要任一slot仍有发射器就继续更新, 不能用当前编辑slot的active_一刀切
  // 否则切换到未激活的slot编辑时, 其它正在发射的配置也会全部停更
  bool anyEmitters = !emitterIds_.empty();
  if (!anyEmitters) {
    for (const auto &g : slotEmitterGroups_) {
      if (!g.empty()) {
        anyEmitters = true;
        break;
      }
    }
  }
  if (!anyEmitters || !g_particleSystem)
    return;

  // 全图水波鼠标落点由 DX11 后处理 (dx11_ripples) 直接读 g_viewer 鼠标;
  // 不走粒子 FBO

  // 场景背景纹理: 雨落地折射等 + 可选像素碰撞共用
  if (g_collisionSystem && g_collisionSystem->isReady()) {
    g_particleSystem->setCollisionTexture(
        g_collisionSystem->getCollisionTexture());
  }
  g_particleSystem->setPerlinNormalTex(g_particleTextures->getPerlinNormalTex());
  // pixelCollision 现已改为 per-emitter 参数, 不再使用全局开关
  // (碰撞纹理仍需上传, per-type 像素碰撞标志由 uploadEmitterData 自动收集)

  // 窗口边界 (CPU端获取)
#ifdef _WIN32
  extern HWND g_hwnd;
  if (g_hwnd) {
    RECT rc;
    if (GetWindowRect(g_hwnd, &rc)) {
      g_particleSystem->setWindowBounds(rc.left, rc.top, rc.right - rc.left,
                                        rc.bottom - rc.top);
    }
  }
#endif

  Environment &env = g_particleSystem->getEnvironment();
  // #1686: 面板风力/湍流只写per-emitter(每帧syncAllEmitterTransforms→applyEmitterPose),
  // 全局env_.windBase/windTurbulence恒0 — 粒子面板没有全局参数(#7985)
  g_particleSystem->setViewAngle(viewAngle_);

  // === 视图增量: ImageArea FBO=图片AABB → 平移由 DX 叠加矩形承担, 世界内仅缩放
  // === 注意: 面板风+微风+声浪必须在 syncAllEmitterTransforms 之后、update
  // 之前写入。 966d15a 起每帧 sync 曾调用 setupEnvironment() 重写 windBase,
  // 把外部风力抹掉。
  env.viewScale = 1.0f;
  env.viewPivotX = 0.0f;
  env.viewPivotY = 0.0f;
  env.viewDeltaX = 0.0f;
  env.viewDeltaY = 0.0f;
  if (scope_ == Scope::ImageArea && g_viewer.dimsLoaded) {
    // #1681: viewScale = 本帧RT宽 / 上帧RT宽 (取代 viewer.scale 比)
    // RT宽=图片AABB宽(封顶/量化后)。CS把已有粒子pos×ratio → 粒子在RT空间的
    // 相对位置不变, overlay拉伸后与图片同步缩放。发射器每帧按新scopeW_(=RT宽)
    // 重算 → 新粒子位置自洽。粒子size: VS用RT_H/1080基准, RT封顶后size不再随
    // 图片放大而放大, 但overlay拉伸补回(数学推导见main_dx11.cpp #1681注释),
    // 屏幕上粒子大小仍∝AABB_H, 与旧行为一致。
    float curRtScale = std::max((float)screenW_, 1e-6f);
    if (!haveLastImgWorld_) {
      haveLastImgWorld_ = true;
    } else {
      float ratio = curRtScale / std::max(lastImgScale_, 1e-6f);
      if (ratio < 0.25f || ratio > 4.0f)
        ratio = 1.0f;
      env.viewScale = ratio;
      // 枢轴=FBO/图片中心 (世界原点)
      env.viewPivotX = 0.0f;
      env.viewPivotY = 0.0f;
    }
    lastImgWorldX_ = 0.0f;
    lastImgWorldY_ = 0.0f;
    lastImgScale_ = curRtScale;
  } else {
    haveLastImgWorld_ = false;
  }

  // === scope变化检测: scope切换时重新应用 ===
  // 注: lastScope_ 为成员变量, 在 applySettingsList/init 中已同步为当前 scope_,
  // 避免首次 updateAndRender 因 static 默认值(FullScreen) 与 scope_(ImageArea)
  // 不匹配 触发 rebuildAllEmitters → applySettingsList → pendingKillAll →
  // 首两帧 30ms×2 卡顿
  if (lastScope_ != scope_) {
    lastScope_ = scope_;
    haveLastImgWorld_ = false;
    rebuildAllEmitters();
  }

  // === ImageArea: 图片文件尺寸变化才全量重建; 拖动/缩放只同步发射器位姿 ===
  // 旧逻辑缩放>5%就 rebuildAll(+killAll) — 不必要且会闪断
  // 拖动若不更新发射器世界坐标, 新粒子在图外生成 → 第2+配置先表现为停发
  static float s_lastImgW = 0, s_lastImgH = 0;
  if (scope_ == Scope::ImageArea && g_viewer.dimsLoaded) {
    float curW = g_viewer.baseW, curH = g_viewer.baseH;
    if (s_lastImgW <= 0) {
      s_lastImgW = curW;
      s_lastImgH = curH;
    } else if (curW != s_lastImgW || curH != s_lastImgH) {
      s_lastImgW = curW;
      s_lastImgH = curH;
      haveLastImgWorld_ = false;
      rebuildAllEmitters();
    }
  }

  // 每帧按当前图片范围重算全部slot发射器位置/区域 (拖动/缩放后仍能继续发射)
  syncAllEmitterTransforms();

  // FBO 已是作用域大小 (ImageArea=图片AABB / FullScreen=窗口), 边界相对 FBO
  {
    float margX2 = screenW_ * 0.15f;
    float margY2 = screenH_ * 0.15f;
    // #1696: 固定位置+半径出生圆盘可延伸图外 — margin按最大半径扩展
    float maxRad2 = maxFixedEmitRadiusPx();
    if (maxRad2 > 0.0f) {
      margX2 += maxRad2;
      margY2 += maxRad2;
    }
    env.boundMinX = -screenW_ * 0.5f - margX2;
    env.boundMaxX = screenW_ * 0.5f + margX2;
    env.boundMinY = -screenH_ * 0.5f - margY2;
    env.boundMaxY = screenH_ * 0.5f + margY2;
    env.boundMinZ = -800.0f;
    env.boundMaxZ = 800.0f;
    env.groundY = -screenH_ * 0.5f;
  }

  // === 外部风(微风/声浪)写入 (必须在 sync 之后、update 之前) ===
  // #1686: 面板风力/风向/湍流已per-emitter化(applyEmitterPose→emitter.windBase),
  // 全局env_.windBase恒0 — 修改当前slot风力不再影响其他slot粒子/全屏雨/水波
  // 微风/声浪分离存储, GPU CS端由uTypeWindScale[type]分别乘breezeScale/airwaveScale
  // 物理空间 +Y=下 → 粒子世界 +Y=上, Y轴翻转
  {
    // 微风力 (breeze通道)
    float bx = getBreezeForceX();
    float by = getBreezeForceY();
    // 声浪力 (directWind曲线通道 + clothWind布料通道)
    float ax = getDirectWindForceX() + getClothWindForceX();
    float ay = getDirectWindForceY() + getClothWindForceY();
    env.breezeWindX = bx;
    env.breezeWindY = -by;
    env.airwaveWindX = ax;
    env.airwaveWindY = -ay;
  }

  // 昆虫鼠标交互: 正确的屏幕→世界坐标逆变换
  // VS中camPitch: y2=pos.y*ca-pos.z*sa, z2=pos.y*sa+pos.z*ca
  // 逆变换(假设鼠标在焦点平面z2=0):
  //   worldY = screenY*ca, worldZ = -screenY*sa
  {
    // #7641: 统一鼠标源(固定频率平滑,帧率无关,与物理帧率无关); valid=false时回退原始缓存值防非DX路径回归
    const auto& msmp = mousesample::get();
    float mx = msmp.valid ? msmp.smX : (float)g_viewer.lastMouseX;
    float my = msmp.valid ? msmp.smY : (float)g_viewer.lastMouseY;
    // 1) 使用scope rect计算图片中心 (屏幕坐标)
    float sLeft, sTop, sRight, sBottom;
    getScopeRect(sLeft, sTop, sRight, sBottom);
    float scopeCx = (sLeft + sRight) * 0.5f;
    float scopeCy = (sTop + sBottom) * 0.5f;
    // 鼠标相对scope中心的偏移 (Y轴翻转为上正)
    float mxRel = mx - scopeCx;
    float myRel = scopeCy - my;
    // #1681: CS物理在RT空间运行(screenW_/H_=RT尺寸), RT≠图片AABB(封顶/量化)时
    // 鼠标屏幕偏移需按 RT/AABB 比例换算到RT空间, 否则昆虫/火焰鼠标交互错位
    {
      float scopeW = std::max(sRight - sLeft, 1.0f);
      float scopeH = std::max(sBottom - sTop, 1.0f);
      float kx = (float)screenW_ / scopeW;
      float ky = (float)screenH_ / scopeH;
      mxRel *= kx;
      myRel *= ky;
    }
    // 2) 鼠标世界坐标 = 屏幕坐标 (CS物理在屏幕空间运行,
    // 视角旋转仅影响VS渲染投影)
    env.mouseWorldX = mxRel;
    env.mouseWorldY = myRel;
    // 鼠标在scope内检查
    // #1699R9n100m2: e2e真实鼠标屏蔽 — headless下GetCursorPos=桌面真实光标,
    // 恰在矩形内时uMouse.z=满强度激活→鼠标力污染轨迹e2e(非确定性根因)
    env.mouseInside = testMouseDisabled_
        ? false
        : (mx >= sLeft && mx <= sRight && my >= sTop && my <= sBottom);
    // #1699R9d: auto-test鼠标注入 (e2e-watermask-fishmouse) —
    // 覆盖真实鼠标世界坐标/inside (哨兵attract<-900=不覆盖, 生产路径恒关闭)
    if (testMouseAttract_ > -900.0f) {
      env.mouseWorldX = testMouseX_;
      env.mouseWorldY = testMouseY_;
      env.mouseInside = true;
    }
    // 吸引强度 — 鼠标必须在图片范围内才生效
    float effectiveAttract = env.mouseInside ? mouseAttract_ : 0.0f;
    // 鼠标左键状态 — 鼠标在图片范围内才响应点击/长按
    // #7641: 统一按钮读取(替代 GetAsyncKeyState); valid=false时回退异步按键查询防非DX路径回归
    bool lmbDown = env.mouseInside && (msmp.valid ? msmp.leftDown
                                                  : ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0));
    // cooldown计时器(左键散开后10秒内不被吸引)
    static float attractCooldown_ = 0.0f;
    static float lmbHoldTime_ = 0.0f;

    // 先检查cooldown状态
    bool inCooldown = (attractCooldown_ > 0.0f);
    if (inCooldown) attractCooldown_ -= dt;

    if (mouseAttract_ > 0.0f) {
      // === 吸引模式: 左键点击 → 散开 + 10秒cooldown ===
      if (lmbDown && !lmbWasDown_) {
        scatterImpulse_ = 0.5f;
        attractCooldown_ = 10.0f; // 10秒内无吸引
        inCooldown = true;
      }
      if (inCooldown) {
        effectiveAttract = 0.0f; // cooldown期间关闭吸引
      }
      lmbHoldTime_ = 0.0f;
    } else {
      // === 驱散模式: 左键点击不散开, 长按(>0.3秒)产生吸引效果 ===
      if (lmbDown && !inCooldown) {
        lmbHoldTime_ += dt;
        if (lmbHoldTime_ > 0.3f) {
          // 长按: 逐渐增强吸引效果
          effectiveAttract = std::min(lmbHoldTime_ - 0.3f, 1.0f) * 0.8f;
        }
      } else {
        lmbHoldTime_ = 0.0f;
      }
    }
    env.attractStrength = effectiveAttract;
    // #1699R9d: auto-test鼠标注入 — 覆盖吸引激活度 (含真实鼠标的cooldown分支全部旁路)
    if (testMouseAttract_ > -900.0f)
      env.attractStrength = testMouseAttract_;
    // #1667: 面板当前slot的|鼠标吸引|原始值 — 归一化激活度除数 (昆虫vfxC语义保持不变)
    env.mouseAttractBase = fabsf(mouseAttract_);
    lmbWasDown_ = lmbDown;
    env.scatterImpulse = std::max(env.scatterImpulse, scatterImpulse_);
    scatterImpulse_ *= 0.92f;
    if (scatterImpulse_ < 0.01f)
      scatterImpulse_ = 0.0f;
  }

  // #1776诊断: 首帧卡死分段 — update(物理CS)/render(含ripple init)各自耗时
  double tUpd0 = platformGetTime();
  // #1778 Z6c-v2: 首帧CPU鱼群爆发 — 此点发射器已按当前scope/RT重摆
  // (syncAllEmitterTransforms)、screenW_/H_已对齐哑帧RT(renderToPixels入口
  // 设置), 且水面mask已由part1主动同步(fxcurvemask prebake数据);
  // cpuBurstEmitFish直写SSBO(零JIT), 哑帧update跳过emit dispatch(JIT移出)
  if (fishBurstPending_ > 0 && g_particleSystem) {
    double tB0 = platformGetTime();
    int nBurst = g_particleSystem->cpuBurstEmitFish(fishBurstPending_);
    fishBurstPending_ = 0;
    dbgPrint("[Z6c] cpuBurstEmitFish注入=%d条 耗%.1fms\n", nBurst,
             (platformGetTime() - tB0) * 1000.0);
  }
  g_particleSystem->update(dt);
  double tUpd1 = platformGetTime();

  // v46→v52: 各向异性/法线/光照/环境光/风力系数 — 全部per-emitter, 不再写全局
  // 这些参数在createCustomEmitter时已写入emitter, 渲染时从uTypeLight/Aniso/NormalWind数组读取
  // 面板滑条拖动时通过 applyCustomParamsToEmitters 实时更新当前slot的emitter
  // (不再需要每帧写入全局ParticleSystem)
  
  // debug模式同步 (auto-test用)
  g_particleSystem->setDebugMode(testDebugMode_);

  // ImageArea FBO 已裁到图片, 无需再 scissor
  if (g_particleTextures)
    g_particleSystem->render(g_particleTextures->getTextureHandle());
  double tUpd2 = platformGetTime();
  {
    static int s_uarN = 0;
    if (++s_uarN <= 5 || (tUpd2 - tUpd0) > 0.05)
      dbgPrint("[uar#%d] update=%.1fms render=%.1fms\n", s_uarN,
               (tUpd1 - tUpd0) * 1000.0, (tUpd2 - tUpd1) * 1000.0);
  }
}

void ParticleUI::renderUI() {
  if (!showUI_) {
    panelRectValid_ = false;
    wasOpen_ = false;
    repositionFrames_ = 0;
    lastWinH_ = 0;
    snapX_ = 0;
    snapY_ = 0;
    emitIconDragging_ = false; // #1682: 面板关闭时复位图标拖拽
    return;
  }

  // ── 每次打开时重新定位: 对齐图片右边缘和底部 ──
  bool justOpened = !wasOpen_;
  wasOpen_ = true;

  // 面板打开时: 从当前slot的已保存设置恢复面板成员变量
  // 确保面板显示值 = 实际运行值, 避免旧面板状态覆盖emitter/environment
  if (justOpened) {
    extern OverlayState g_overlay;
    auto it = g_overlay.imageParticles.find(g_overlay.currentImage);
    if (it != g_overlay.imageParticles.end() && !it->second.empty()) {
      auto &vec = it->second;
      int slot = currentSlot_;
      if (slot < 0 || slot >= (int)vec.size())
        slot = 0;
      setMembersFromSettings(vec[slot]);
      selectedType_ = (vec[slot].selectedType == (int)ParticleType::Splash)
                          ? (int)ParticleType::Ripple
                          : vec[slot].selectedType;
      currentPreset_ = (vec[slot].preset >= (int)PresetEffect::CustomPresetBase)
                          ? vec[slot].preset : -1;
      active_ = vec[slot].active;
      if (slot < (int)slotEmitterGroups_.size())
        emitterIds_ = slotEmitterGroups_[slot];
    }
  }

  float realSW = g_viewer.screenW > 0 ? g_viewer.screenW : 1920.0f;
  float realSH = g_viewer.screenH > 0 ? g_viewer.screenH : 1080.0f;
  // 面板必须完整落在窗口内 (吸附/跟随/展开都不得把面板顶出屏幕)
  auto clampPanelToScreen = [&](float &x, float &y, float w, float h) {
    const float m = 8.0f;
    float maxX = (std::max)(m, realSW - w - m);
    float maxY = (std::max)(m, realSH - h - m);
    if (x < m)
      x = m;
    if (y < m)
      y = m;
    if (x > maxX)
      x = maxX;
    if (y > maxY)
      y = maxY;
  };

  if (justOpened) {
    // 计算图片在屏幕上的右边缘和顶部
    float imgR = realSW * 0.5f + 50; // 默认位置（图片未加载时）
    float imgT = 8.0f;
    if (g_viewer.dimsLoaded) {
      float cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
      float cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
      float halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
      float halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
      if (g_viewer.isRotated90())
        std::swap(halfW, halfH); // 旋转90/270度时宽高互换
      imgR = cx + halfW;         // 面板左边缘 = 紧贴图片右边缘
      imgT = cy - halfH;         // 图片顶部
    }

    // v52: 面板顶部与图片顶部对齐 (不再依赖面板高度估算)
    // 面板宽度自适应字号: 基准340px × uiPanelScale (字体放大等比放大防裁切)
    const float panelW0 = uiPx(340.0f);
    float panelX = imgR;
    float panelY = imgT; // 顶部对齐
    clampPanelToScreen(panelX, panelY, panelW0, 100.0f);

    ImGui::SetNextWindowPos(ImVec2(panelX, panelY), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(panelW0, uiPx(600.0f)), ImGuiCond_FirstUseEver);
    // AlwaysAutoResize 需要 2~3 帧才能收敛到真实尺寸，设置持续修正帧数
    repositionFrames_ = 3;
    // 默认吸附: 面板左→图片右, 面板顶→图片顶
    snapX_ = 1; // panelL→imgR
    snapY_ = 3; // panelT→imgT
  }
  ImGui::SetNextWindowSizeConstraints(
      ImVec2(uiPx(300.0f), 100.0f),
      ImVec2(uiPx(500.0f), (std::min)(uiPx(2000.0f), realSH - 16.0f)));

  ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize;

  if (!ImGui::Begin(_(u8"粒子效果"), &showUI_, flags)) {
    panelRectValid_ = false;
    ImGui::End();
    return;
  }

  // 打开后前N帧: 用实际窗口尺寸精确调整对齐
  // (AlwaysAutoResize模式下，窗口真实尺寸需要数帧才收敛，持续修正确保最终精确对齐)
  // v52: 顶部锚定 — 顶部对齐图片顶部, 高度向下自然增长
  if (repositionFrames_ > 0 && g_viewer.dimsLoaded) {
    ImVec2 winSize = ImGui::GetWindowSize();
    float cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
    float cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
    float halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
    float halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
    if (g_viewer.isRotated90())
      std::swap(halfW, halfH);
    float imgR = cx + halfW; // 紧贴图片右边缘
    float imgT = cy - halfH; // 图片顶部

    float panelX = imgR;
    float panelY = imgT; // 真正的顶部对齐
    clampPanelToScreen(panelX, panelY, winSize.x, winSize.y);
    ImGui::SetWindowPos(ImVec2(panelX, panelY));
    repositionFrames_--;
    // 更新跟踪值供后续高度变化检测使用
    lastWinH_ = winSize.y;
    lastWinBottom_ = panelY + winSize.y;
  } else if (lastWinH_ > 0 && !snapX_ && !snapY_) {
    // 检测高度变化(展开/折叠类别): 顶部锚定, 无需重定位
    // 注意: 吸附状态下由末尾的跟随逻辑处理位置, 此处跳过
    ImVec2 curPos = ImGui::GetWindowPos();
    ImVec2 curSize = ImGui::GetWindowSize();
    lastWinBottom_ = curPos.y + curSize.y;
    lastWinH_ = curSize.y;
  }

  float contentW = ImGui::GetWindowContentRegionMax().x -
                   ImGui::GetWindowContentRegionMin().x;
  ImGui::PushItemWidth(contentW * 0.5f);

  // === 状态控制 (当前slot) ===
  if (ImGui::Checkbox(TI(u8"激活", "##active").c_str(), &active_)) {
    if (active_) {
      rebuildCurrentSlotEmitter();
    } else {
      clearEmitters(); // 仅清除当前slot的发射器, 其它slot继续发射
    }
  }

  // === 多配置Slot选择 ===
  // 粒子面板是编辑工具: 切换/新增/删除只改变面板编辑目标, 不影响其他slot的显示
  {
    extern OverlayState g_overlay;
    extern std::recursive_mutex g_imgPartMtx;   // #1778-R6: 写imageParticles
    std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
    auto &vec = g_overlay.imageParticles[g_overlay.currentImage];
    int slotCount = (int)vec.size();
    if (currentSlot_ >= slotCount)
      currentSlot_ = slotCount - 1;
    if (currentSlot_ < 0)
      currentSlot_ = 0;

    // 下拉选择框 — 命名基于预设或粒子类型
    const char *singleTypeNames[] = {
        _(u8"落叶"),   _(u8"花瓣"), _(u8"蒲公英"), _(u8"纸片"), _(u8"火星"),
        _(u8"飞鸟"), _(u8"鱼群"), _(u8"雨"),     _(u8"雪雹陨"), _(u8"闪电"),
        _(u8"火焰"),   _(u8"云雾"), _(u8"烟雾"),   _(u8"烟花"), _(u8"水波"),
        _(u8"水波"), // 14=旧水花槽已合并为全图水波
        _(u8"昆虫")  // 16
    };
    // #1682: 模型分类名称查询 — 指定变体(texIdx>0)时返回该类型的模型分类名
    // (花瓣12种, 其余带名表类型10种; 无名表类型返回nullptr → 回退类型名)
    auto getVariantName = [](int st, int texIdx) -> const char * {
      if (texIdx <= 0)
        return nullptr;
      int vi = texIdx - 1;
      const VariantName *tbl = nullptr;
      int cnt = 0;
      switch ((ParticleType)st) {
      case ParticleType::Leaf: tbl = g_leafNames; cnt = 10; break;
      case ParticleType::Petal: tbl = g_petalNames; cnt = 12; break;
      case ParticleType::Snow: tbl = g_fishNames; cnt = 10; break; // #1699 雪花槽位=鱼群
      case ParticleType::Steam: tbl = g_steamNames; cnt = 10; break;
      case ParticleType::Smoke: tbl = g_smokeNames; cnt = 10; break;
      case ParticleType::Hail: tbl = g_hailNames; cnt = 10; break; // #1699 冰雹槽位=雪雹陨
      case ParticleType::Lightning: tbl = g_lightningNames; cnt = 10; break;
      case ParticleType::Fire: tbl = g_fireNames; cnt = 10; break;
      case ParticleType::Firework: tbl = g_fireworkNames; cnt = 10; break;
      case ParticleType::Insect: tbl = g_insectNames; cnt = 10; break;
      case ParticleType::Bird: tbl = g_birdNames; cnt = 10; break;
      case ParticleType::Spark: tbl = g_sparkNames; cnt = 10; break;
      default: return nullptr;
      }
      if (!tbl || vi >= cnt)
        return nullptr;
      return _(tbl[vi].cn);
    };
    // #1682: slot 基础名 — 自定义预设用预设名(用户命名, 不加后缀);
    // 单粒子类型优先用模型分类名(如有), 否则用类型名
    auto getSlotBaseName = [&](int idx) -> std::string {
      if (idx < 0 || idx >= slotCount)
        return _(u8"未知");
      int p = vec[idx].preset;
      if (p >= 100) {
        int ci = p - 100;
        if (ci < (int)customPresets_.size())
          return customPresets_[ci].name;
        return _(u8"自定义预设");
      }
      // 单粒子类型: preset<0 (=-1), 基于selectedType命名
      int st = vec[idx].selectedType;
      if (st >= 0 && st < (int)ParticleType::Count) {
        // 优先使用模型分类名称 (指定了具体模型变体时)
        const char *vn = getVariantName(st, vec[idx].paramTexIdx);
        if (vn)
          return vn;
        return singleTypeNames[st];
      }
      return std::string(_(u8"自定义"));
    };
    // 生成slot名称: #1682 基础名 + 数字0x序号后缀 (同名基础名按出现顺序 01, 02, ...)
    // 自定义预设名是用户命名, 保持原样不加后缀
    auto getSlotName = [&](int idx) -> std::string {
      std::string base = getSlotBaseName(idx);
      if (idx < 0 || idx >= slotCount)
        return base;
      if (vec[idx].preset >= 100)
        return base; // 用户命名的预设: 原样返回
      // 统计同名基础名中本slot的出现序号 (1-based)
      int seq = 1;
      for (int i = 0; i < idx; i++)
        if (getSlotBaseName(i) == base)
          seq++;
      char out[320];
      snprintf(out, sizeof(out), "%s%02d", base.c_str(), seq);
      return std::string(out);
    };

    if (slotCount == 0) {
      // 空列表: 显示提示文字 + 添加按钮 (不自动创建, 等待用户操作)
      ImGui::TextDisabled(_(u8"暂无粒子配置"));
      ImGui::SameLine();
      if (ImGui::Button(TI(u8"添加", "##addfirst").c_str())) {
        ParticleSettings newSlot = getSettings();
        newSlot.active = false;
        vec.push_back(newSlot);
        currentSlot_ = 0;
        slotEmitterGroups_.resize(1);
        emitterIds_.clear();
        g_overlay.save(g_overlay.currentImage);
      }
    } else {
      // 下拉选择框 — #7950: 只显示粒子名, 去掉"配置 n: "前缀
      char slotLabel[256];
      // 翻译的标签 + ImGui稳定ID
      {
        char slotText[256];
        snprintf(slotText, sizeof(slotText), "%s",
                 getSlotName(currentSlot_).c_str());
        snprintf(slotLabel, sizeof(slotLabel), "%s###slotcombo", slotText);
      }

      ImGui::PushItemWidth(contentW * 0.5f);
      if (ImGui::BeginCombo(u8"##slotcombo", slotLabel)) {
        for (int i = 0; i < slotCount; i++) {
          char label[256];
          snprintf(label, sizeof(label), "%s", getSlotName(i).c_str());
          bool selected = (currentSlot_ == i);
          if (ImGui::Selectable(label, selected)) {
            vec[currentSlot_] = getSettings();
            syncCurrentSlotEmitters();
            currentSlot_ = i;
            setMembersFromSettings(vec[i]);
            currentPreset_ = vec[i].preset;
            active_ = vec[i].active;
            if (i < (int)slotEmitterGroups_.size())
              emitterIds_ = slotEmitterGroups_[i];
            else
              emitterIds_.clear();
          }
        }
        ImGui::EndCombo();
      }
      ImGui::PopItemWidth();

      ImGui::SameLine();
      if (ImGui::Button(TI(u8"新增", "##addslot").c_str())) {
        vec[currentSlot_] = getSettings();
        syncCurrentSlotEmitters();
        ParticleSettings newSlot = getSettings();
        vec.push_back(newSlot);
        currentSlot_ = (int)vec.size() - 1;
        slotEmitterGroups_.resize(vec.size());
        emitterIds_.clear();
        rebuildCurrentSlotEmitter();
        g_overlay.save(g_overlay.currentImage);
      }
      ImGui::SameLine();
      if (ImGui::Button(TI(u8"删除", "##delslot").c_str())) {
        // 移除当前slot的emitter
        if (currentSlot_ < (int)slotEmitterGroups_.size()) {
          for (int id : slotEmitterGroups_[currentSlot_])
            g_particleSystem->removeEmitter(id);
          slotEmitterGroups_.erase(slotEmitterGroups_.begin() + currentSlot_);
        }
        vec.erase(vec.begin() + currentSlot_);
        if (vec.empty()) {
          // 删除了最后一个slot: 清空所有状态, 标记清除残留粒子
          currentSlot_ = 0;
          emitterIds_.clear();
          active_ = false;
          currentPreset_ = -1;
          pendingKillAll_ = true;
        } else {
          if (currentSlot_ >= (int)vec.size())
            currentSlot_ = (int)vec.size() - 1;
          setMembersFromSettings(vec[currentSlot_]);
          active_ = vec[currentSlot_].active;
          currentPreset_ = vec[currentSlot_].preset;
          if (currentSlot_ < (int)slotEmitterGroups_.size())
            emitterIds_ = slotEmitterGroups_[currentSlot_];
          else
            emitterIds_.clear();
        }
        g_overlay.save(g_overlay.currentImage);
      }
    }
  }

  ImGui::Separator();
  // 自定义预设按钮 (带改名和删除按钮)
  for (int ci = 0; ci < (int)customPresets_.size(); ci++) {
    ImGui::PushID(1000 + ci);
    int presetId = (int)PresetEffect::CustomPresetBase + ci;
    std::string dispName = customPresets_[ci].name;
    if (editingPresetId_ == presetId) {
      if (editNeedsFocus_) {
        ImGui::SetKeyboardFocusHere();
        editNeedsFocus_ = false;
      }
      ImGui::PushItemWidth(contentW * 0.4f);
      bool entered =
          ImGui::InputText("##renamecp", editNameBuf_, sizeof(editNameBuf_),
                           ImGuiInputTextFlags_EnterReturnsTrue);
      ImGui::PopItemWidth();
      ImGui::SameLine();
      if (ImGui::Button(TI(u8"确定", "##okrencp").c_str()) || entered) {
        customPresets_[ci].name = std::string(editNameBuf_);
        editingPresetId_ = -1;
        extern void settingsSave();
        settingsSave();
      }
      ImGui::SameLine();
      if (ImGui::Button(TI(u8"取消", "##cncrencp").c_str())) {
        editingPresetId_ = -1;
      }
    } else {
      char btnId[256];
      snprintf(btnId, sizeof(btnId), "%s###cpreset%d", dispName.c_str(), ci);
      // 自适应宽度: 按钮宽度=文字宽度+padding, 不占满整行
      if (ImGui::Button(btnId, ImVec2(contentW * 0.5f, 0))) {
        setPreset(presetId);
        active_ = true;
      }
      ImGui::SameLine();
      if (ImGui::Button(TI(u8"改名", "##rencp").c_str(), ImVec2(44, 0))) {
        editingPresetId_ = presetId;
        editNeedsFocus_ = true;
        // UTF-8安全拷贝: 确保不在多字节字符中间截断
        size_t len = dispName.size();
        if (len >= sizeof(editNameBuf_))
          len = sizeof(editNameBuf_) - 1;
        memcpy(editNameBuf_, dispName.c_str(), len);
        editNameBuf_[len] = 0;
      }
      ImGui::SameLine();
      if (ImGui::Button(TI(u8"删除", "##delcp").c_str(), ImVec2(44, 0))) {
        deletePreset(presetId);
        ImGui::PopID();
        break;
      }
    }
    ImGui::PopID();
  }

  ImGui::Separator();
  // "自定义" + "保存为预设" + "恢复默认" 按钮在同一行，与"自定义"间隔20px
  ImGui::TextColored(getAccentColor(), _(u8"自定义"));
  ImGui::SameLine();
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 20.0f);
  if (ImGui::Button(TI(u8"保存为预设", "##savepreset").c_str())) {
    const char *typeNames2[] = {
        _(u8"落叶"), _(u8"花瓣"),   _(u8"蒲公英"), _(u8"纸片"),
        _(u8"火星"), _(u8"飞鸟"), _(u8"鱼群"),   _(u8"雨"),
        _(u8"雪雹陨"), _(u8"闪电"),   _(u8"火焰"),   _(u8"云雾"),
        _(u8"烟雾"), _(u8"烟花"),   _(u8"水波"),   _(u8"水波"),
        _(u8"昆虫")}; // 16 (#1693: 补齐第17项, 修复昆虫选中时OOB读)
    const char *tName =
        (selectedType_ >= 0 && selectedType_ < (int)ParticleType::Count)
            ? typeNames2[selectedType_]
            : _(u8"自定义");
    int sameTypeCount = 0;
    for (auto &cp : customPresets_) {
      if (cp.settings.selectedType == selectedType_)
        sameTypeCount++;
    }
    char presetName[128];
    snprintf(presetName, sizeof(presetName), "%s%d", tName, sameTypeCount + 1);
    saveCustomPreset(presetName);
    extern void settingsSave();
    settingsSave();
  }
  ImGui::SameLine();
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 20.0f);
  if (ImGui::Button(TI(u8"恢复默认", "##clear").c_str())) {
    // 保留当前粒子类型 + 程序化模型, 只恢复其它参数到该类型默认
    const int keepType = selectedType_;
    const int keepTex = paramTexIdx_;
    // #1778R4(风主#8354): 同变体切换 — 整包闭包路由owner原子执行, 防
    // applyTypeDefaults异步全量重置(paramTexIdx_=0)覆盖keepTex的竞态
    auto restoreDefaults = [this, keepType, keepTex]() {
    applyTypeDefaults(keepType, true); // 恢复默认: force=true强制全量重置
    paramTexIdx_ = keepTex; // 禁止改回「随机」(重置后恢复, 同#8354竞态修复)
    // 关闭自定义颜色开关, 恢复模型默认颜色 (火星已是多模型, 无例外)
    useCustomColor_ = false;
    // 昆虫: 恢复当前变体的默认参数 (颜色/大小/翅膀频率/发光/鼠标吸引/各向异性)
    if ((ParticleType)selectedType_ == ParticleType::Insect && paramTexIdx_ > 0) {
      int isv = paramTexIdx_ - 1;
      const auto& ic = InsectConfigManager::instance().get(isv);
      paramHue_ = ic.colorHue;
      paramSaturation_ = ic.colorSat;
      paramLightness_ = ic.colorLit;
      paramSize_ = ic.sizeBase;
      vfxA_ = ic.wingFreq;
      vfxB_ = ic.glow;
      vfxC_ = ic.mouseAttract;
      vfxF_ = ic.flySpeed; // #1674: 变体默认飞行速度
      mouseAttract_ = vfxC_;
      anisoMode_ = ic.anisoEnabled ? 1 : 0;
      anisoR_ = ic.anisoR;
      anisoG_ = ic.anisoG;
      anisoB_ = ic.anisoB;
      anisoStrength_ = ic.anisoStrength;
      normalMapEnabled_ = ic.normalMapEnabled;
      normalStrength_ = 0.3f;
    }
    if ((ParticleType)selectedType_ == ParticleType::Bird && paramTexIdx_ > 0) {
      paramSize_ = getBirdSizeBase(paramTexIdx_ - 1);
      particleCount_ = getBirdParticleCount(paramTexIdx_ - 1);
      vfxA_ = getBirdFlapHz(paramTexIdx_ - 1);
      paramEmitRate_ = getBirdEmitRate(paramTexIdx_ - 1);
    }
    // #1699 鱼群: 恢复当前变体默认 (大小/个数/尾摆频率/发射率)
    if ((ParticleType)selectedType_ == ParticleType::Snow && paramTexIdx_ > 0) {
      int fsvU = paramTexIdx_ - 1;
      paramSize_ = getFishSizeBase(fsvU);
      particleCount_ = getFishParticleCount(fsvU);
      vfxA_ = getFishSwimHz(fsvU);
      paramEmitRate_ = getFishEmitRate(fsvU);
      vfxE_ = 0.55f;   // 水波透视(上小下大)默认强度
      // #8346(风主): 鼠标吸引按物种默认 — 鱼/鱼群=-0.2, 锦鲤=+0.36
      vfxC_ = getFishMouseAttract(fsvU);
      mouseAttract_ = vfxC_;
    }
    // #1726 火星真实流星(sv8): 恢复默认同样回到真实流星参数 (与变体切换路径一致)
    if ((ParticleType)selectedType_ == ParticleType::Spark && paramTexIdx_ > 0) {
      int ssv = paramTexIdx_ - 1;
      if (ssv == 8) {
        paramMass_ = 3.0f;         // 陨石正质量下坠 (绝不为负!)
        paramLife_ = 1.8f;
        paramSize_ = 12.0f;
        paramEmitRate_ = 0.3f;     // 流星默认0.3颗/秒
        emitPositionMode_ = 1;     // 顶部划落
        paramWindFactor_ = 0.0f;
        turbulence_ = 0.0f;
      }
    }
    // 全量同步面板参数到 emitter
    pendingKillAll_ = true;
    rebuildCurrentSlotEmitter();
    currentPreset_ = -1;
    }; // end restoreDefaults lambda
    if (!onParticleOwnerThread() && particleRouteActive())
      particleRunOnOwner(restoreDefaults);
    else
      restoreDefaults();
  }
  const char *typeNames[] = {
      _(u8"落叶"),   _(u8"花瓣"), _(u8"蒲公英"), _(u8"纸片"), _(u8"火星"),
      _(u8"飞鸟"), _(u8"鱼群"), _(u8"雨"),     _(u8"雪雹陨"), _(u8"闪电"),
      _(u8"火焰"),   _(u8"云雾"), _(u8"烟雾"),   _(u8"烟花"), _(u8"水花"),
      _(u8"水波"), // 14 不显示; 15=全图水波
      _(u8"昆虫")  // 16
  };
  // #1693: 按钮显示顺序与枚举解耦 — 枚举值受存档/贴图/mesh slot等持久化依赖不可改,
  // 这里只调整网格排布: 昆虫(16)提前到第2行第1列(原火星位), 火星(4)挪到末尾(原昆虫位)
  static const int kTypeBtnOrder[] = {
      (int)ParticleType::Leaf,  (int)ParticleType::Petal,
      (int)ParticleType::Dandelion, (int)ParticleType::Paper,
      (int)ParticleType::Insect, // #1693 与火星交换位置 (原Spark)
      (int)ParticleType::Bird,   (int)ParticleType::Snow,
      (int)ParticleType::Rain,   (int)ParticleType::Hail,
      (int)ParticleType::Lightning, (int)ParticleType::Fire,
      (int)ParticleType::Steam,  (int)ParticleType::Smoke,
      (int)ParticleType::Firework, (int)ParticleType::Ripple,
      (int)ParticleType::Spark   // #1693 与昆虫交换位置 (原Insect)
  };
  int typeBtnCol = 0;
  for (int i : kTypeBtnOrder) {
    if (typeBtnCol > 0 && typeBtnCol % 4 != 0)
      ImGui::SameLine();
    typeBtnCol++;
    bool sel =
        (selectedType_ == i || (selectedType_ == (int)ParticleType::Splash &&
                                i == (int)ParticleType::Ripple));
    if (sel)
      ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.3f, 0.6f, 1.0f, 1.0f));
    char btnId[128];
    snprintf(btnId, sizeof(btnId), "%s###type%d", typeNames[i], i);
    if (ImGui::Button(btnId, ImVec2(contentW * 0.22f, 0))) {
      applyTypeDefaults(i);
    }
    if (sel)
      ImGui::PopStyleColor();
  }

  const bool isRipple = ((ParticleType)selectedType_ == ParticleType::Ripple);
  // v52: 环境参数折叠类别整体移至面板底部 (见下方「碰撞」原位置)

  ImGui::Separator();
  ImGui::TextColored(getAccentColor(), _(u8"粒子参数"));
  // (自定义参数永久开启, 不再有开关)
  bool anyVfxChanged = false;
  {
    ImGui::BeginDisabled(isRipple);
    int prevTexIdx = paramTexIdx_;
    // 贴图选择 — 按selectedType_显示对应类型变体名称
    {
      const char *variantNames[12];
      int variantCount = 0;
      const char *baseLabel = _(u8"默认");
      switch ((ParticleType)selectedType_) {
      case ParticleType::Leaf: {
        for (int i = 0; i < 10; i++)
          variantNames[i] = _(g_leafNames[i].cn);
        variantCount = 10;
        baseLabel = _(u8"随机");
        break;
      }
      case ParticleType::Petal: {
        for (int i = 0; i < 12; i++)
          variantNames[i] = _(g_petalNames[i].cn);
        variantCount = 12;
        baseLabel = _(u8"随机");
        break;
      }
      case ParticleType::Snow: { // #1699 鱼群: 七种鱼+三种鱼群 (原雪花槽位)
        for (int i = 0; i < 10; i++)
          variantNames[i] = _(g_fishNames[i].cn);
        variantCount = 10;
        baseLabel = _(u8"随机");
        break;
      }
      case ParticleType::Steam: {
        for (int i = 0; i < 10; i++)
          variantNames[i] = _(g_steamNames[i].cn);
        variantCount = 10;
        baseLabel = _(u8"随机");
        break;
      }
      case ParticleType::Smoke: {
        for (int i = 0; i < 10; i++)
          variantNames[i] = _(g_smokeNames[i].cn);
        variantCount = 10;
        baseLabel = _(u8"随机");
        break;
      }
      case ParticleType::Hail: {
        for (int i = 0; i < 10; i++)
          variantNames[i] = _(g_hailNames[i].cn);
        variantCount = 10;
        baseLabel = _(u8"随机");
        break;
      }
      case ParticleType::Bird: {  // #1679 飞鸟: 10种模型(雀/燕/鹰/雁/鹤/鸽群/雀群/雁阵/海鸥/火烈鸟)
        for (int i = 0; i < 10; i++)
          variantNames[i] = _(g_birdNames[i].cn);
        variantCount = 10;
        baseLabel = _(u8"随机");
        break;
      }
      case ParticleType::Spark: { // #7913 火星: 10种发光模型(萤火虫并入)
        for (int i = 0; i < 10; i++)
          variantNames[i] = _(g_sparkNames[i].cn);
        variantCount = 10;
        baseLabel = _(u8"随机");
        break;
      }
      case ParticleType::Rain: {  // 雨: 仅1种纹理, 无模型变体
        variantCount = 0;
        baseLabel = _(u8"标准");
        break;
      }
      case ParticleType::Lightning: {
        for (int i = 0; i < 10; i++)
          variantNames[i] = _(g_lightningNames[i].cn);
        variantCount = 10;
        baseLabel = _(u8"随机");
        break;
      }
      case ParticleType::Fire: {
        for (int i = 0; i < 10; i++)
          variantNames[i] = _(g_fireNames[i].cn);
        variantCount = 10;
        baseLabel = _(u8"随机");
        break;
      }
      case ParticleType::Firework: {
        for (int i = 0; i < 10; i++)
          variantNames[i] = _(g_fireworkNames[i].cn);
        variantCount = 10;
        baseLabel = _(u8"随机");
        break;
      }
      case ParticleType::Insect: {
        for (int i = 0; i < 10; i++)
          variantNames[i] = _(g_insectNames[i].cn);
        variantCount = 10;
        baseLabel = _(u8"随机");
        break;
      }
      default: {
        const char *defaultNames[] = {_(u8"变体1"), _(u8"变体2"), _(u8"变体3"),
                                      _(u8"变体4"), _(u8"变体5"), _(u8"变体6"),
                                      _(u8"变体7"), _(u8"变体8"), _(u8"变体9"),
                                      _(u8"变体10")};
        for (int i = 0; i < 10; i++)
          variantNames[i] = defaultNames[i];
        variantCount = 10;
        baseLabel = _(u8"随机");
        break;
      }
      }
      int maxIdx = variantCount;
      if (paramTexIdx_ < 0)
        paramTexIdx_ = 0;
      if (paramTexIdx_ > maxIdx)
        paramTexIdx_ = maxIdx;
      const char *curName =
          (paramTexIdx_ == 0) ? baseLabel : variantNames[paramTexIdx_ - 1];
      // 仅1种变体(maxIdx==0): 禁用滑动条
      ImGui::BeginDisabled(maxIdx == 0);
      pSliderInt(TI(u8"模型分类", "##tex").c_str(), &paramTexIdx_, 0,
                 maxIdx, curName);
      ImGui::EndDisabled();
      // 切换模型分类: 与"恢复默认"按钮走完全相同的代码路径
      if (paramTexIdx_ != prevTexIdx) {
        const int keepType = selectedType_;
        const int keepTex = paramTexIdx_;
        // #1778R4(风主#8354「无法从随机模式选择模型分类」根治):
        // renderUI在主线程, applyTypeDefaults(Z6a)仅投递owner异步执行 —
        // 旧时序: UI线程paramTexIdx_=keepTex → owner线程执行L624全量重置
        // paramTexIdx_=0(覆盖keepTex!) → 后投递的rebuild读到0 → 变体选择
        // 丢失弹回随机。整包闭包路由owner原子执行: 重置→恢复→rebuild无窗口。
        auto switchVariant = [this, keepType, keepTex]() {
        applyTypeDefaults(keepType, true); // 恢复默认: force=true强制全量重置
        paramTexIdx_ = keepTex; // 重置后恢复用户所选变体 (applyTypeDefaults清0)
        // #1699R6h(风主): 雪雹陨陨石(hv6-9→paramTexIdx 7-10)默认最大粒子数3 —
        // 大陨石少量即有效果; flake/冰雹保持applyTypeDefaults默认
        // #1699R6h2(风主): 质量按变体回CPU默认 — 冰雹3/陨石10(flake走
        // applyTypeDefaults的getDefaultMass=0.1); 陨石发射率默认1
        if (keepType == (int)ParticleType::Hail) {
          if (keepTex >= 7) {
            particleCount_ = 3;
            paramMass_ = 10.0f;
            paramEmitRate_ = 1.0f;
          } else if (keepTex >= 5) {
            paramMass_ = 3.0f;
          }
        }
        // 关闭自定义颜色 (火星已是多模型)
        useCustomColor_ = false;
        // 昆虫: 恢复当前变体的默认参数 (颜色/大小/翅膀频率/发光/鼠标吸引/各向异性)
        if ((ParticleType)selectedType_ == ParticleType::Insect && paramTexIdx_ > 0) {
          int isv = paramTexIdx_ - 1;
          const auto& ic = InsectConfigManager::instance().get(isv);
          paramHue_ = ic.colorHue;
          paramSaturation_ = ic.colorSat;
          paramLightness_ = ic.colorLit;
          paramSize_ = ic.sizeBase;
          vfxA_ = ic.wingFreq;
          vfxB_ = ic.glow;
          vfxC_ = ic.mouseAttract;
          vfxF_ = ic.flySpeed; // #1674: 变体默认飞行速度
          mouseAttract_ = vfxC_;
          anisoMode_ = ic.anisoEnabled ? 1 : 0;
          anisoR_ = ic.anisoR;
          anisoG_ = ic.anisoG;
          anisoB_ = ic.anisoB;
          anisoStrength_ = ic.anisoStrength;
          normalMapEnabled_ = ic.normalMapEnabled;
          normalStrength_ = 0.3f;
        }
        if ((ParticleType)selectedType_ == ParticleType::Bird && paramTexIdx_ > 0) {
          paramSize_ = getBirdSizeBase(paramTexIdx_ - 1);
          particleCount_ = getBirdParticleCount(paramTexIdx_ - 1);
          vfxA_ = getBirdFlapHz(paramTexIdx_ - 1);
          paramEmitRate_ = getBirdEmitRate(paramTexIdx_ - 1);
        }
        // #1699 鱼群: 变体切换恢复默认 (大小/个数/尾摆频率/发射率)
        if ((ParticleType)selectedType_ == ParticleType::Snow && paramTexIdx_ > 0) {
          int fsvU2 = paramTexIdx_ - 1;
          paramSize_ = getFishSizeBase(fsvU2);
          particleCount_ = getFishParticleCount(fsvU2);
          vfxA_ = getFishSwimHz(fsvU2);
          paramEmitRate_ = getFishEmitRate(fsvU2);
          vfxE_ = 0.55f;
          // #8346(风主): 鼠标吸引按物种默认 — 鱼/鱼群=-0.2, 锦鲤=+0.36
          vfxC_ = getFishMouseAttract(fsvU2);
          mouseAttract_ = vfxC_;
        }
        // #7934: 火焰变体默认透明度 — 烛火(sv4)/喷枪火焰(sv5) 0.6 (其余火焰0.97不变)
        if ((ParticleType)selectedType_ == ParticleType::Fire && paramTexIdx_ > 0) {
          int fsv = paramTexIdx_ - 1;
          if (fsv == 4 || fsv == 5) paramAlpha_ = 0.60f;
        }
        // #1726 火星真实流星(sv8)默认参数 — 流星不是负质量上升的火星!
        // 正质量陨石下坠 + 顶部划落 + 高速短命 + 零风感零湍流(弹道直线)
        // (GPU侧CS对sv8强制正质量/直线弹道, 此处同步面板显示默认值)
        if ((ParticleType)selectedType_ == ParticleType::Spark && paramTexIdx_ > 0) {
          int ssv = paramTexIdx_ - 1;
          if (ssv == 8) {
            paramMass_ = 3.0f;         // 陨石致密体: 正质量下坠 (绝不为负!)
            paramLife_ = 1.8f;         // 短暂划过即烧蚀殆尽
            paramSize_ = 12.0f;        // 火球头部基准
            paramEmitRate_ = 0.3f;     // 风主钦定: 流星默认0.3颗/秒 (罕见天象)
            emitPositionMode_ = 1;     // 顶部进入大气层
            paramWindFactor_ = 0.0f;   // 平流层不受风
            turbulence_ = 0.0f;        // 弹道直线, 无湍流漂移
          }
        }
        pendingKillAll_ = true;
        rebuildCurrentSlotEmitter();
        currentPreset_ = -1;
        }; // end switchVariant lambda
        if (!onParticleOwnerThread() && particleRouteActive())
          particleRunOnOwner(switchVariant);
        else
          switchVariant();
      }
    }
    // 重力=9.8统一常量, 不可调 — 物理行为由质量决定
    // #1675: 非环境参数帧间快照 (质量/大小/寿命/速度/发射率) —
    // 变更时清除该类型所有粒子重发射 (水波/雨豁免; 风感度属环境参数不触发)
    const float snapMass = paramMass_, snapSize = paramSize_;
    const float snapLife = paramLife_, snapSpeed = paramSpeed_;
    const float snapEmit = paramEmitRate_;
    pSliderFloat(TI(u8"质量", "##mass").c_str(), &paramMass_, -5.0f,
                 20.0f, "%.3f");
    {
      // 质量默认=0 (漂浮类): 风感度 0~1; 其余仍 0~15
      const bool mass0Default =
          (getDefaultMass((ParticleType)selectedType_) == 0.0f);
      const float windMax = mass0Default ? 1.0f : 15.0f;
      if (paramWindFactor_ > windMax)
        paramWindFactor_ = windMax;
      pSliderFloat(TI(u8"风感度", "##windf").c_str(), &paramWindFactor_,
                   0.0f, windMax, "%.3f");
    }
    {
      ParticleType spt = (ParticleType)selectedType_;
      if (spt == ParticleType::Steam || spt == ParticleType::Smoke) {
        pSliderFloat(TI(u8"大小(随机上限)", "##size").c_str(),
                     &paramSize_, 0.0f, 1000.0f, "%.3f");
        if (pSliderWasHovered())
          ImGui::SetTooltip("%s", _(u8"实际大小在 上限×30% ~ 上限 之间随机"));
      } else if (spt == ParticleType::Firework) {
        if (paramSize_ > 3.0f)
          paramSize_ = 1.0f; // 旧版弹体上限→寿命系数
        pSliderFloat(TI(u8"大小", "##size").c_str(), &paramSize_, 0.0f,
                     3.0f, "%.3f");
        if (pSliderWasHovered())
          ImGui::SetTooltip("%s", _(u8"爆星寿命系数(不影响crackle); 默认1"));
      } else {
        {
          float szMin = 2.0f;
          float szMax = 150.0f;
          if (spt == ParticleType::Lightning)
            szMax = 480.0f;
          else if (spt == ParticleType::Fire) {
            szMin = 0.0f;
            szMax = 160.0f;
          } else if (spt == ParticleType::Bird ||
                     spt == ParticleType::Leaf ||
                     spt == ParticleType::Petal ||
                     spt == ParticleType::Dandelion ||
                     spt == ParticleType::Paper ||
                     spt == ParticleType::Spark ||
                     spt == ParticleType::Snow ||
                     spt == ParticleType::Hail ||
                     spt == ParticleType::Insect)
            szMax = 30.0f;
          if (paramSize_ > szMax)
            paramSize_ = szMax;
          pSliderFloat(TI(u8"大小", "##size").c_str(), &paramSize_, szMin,
                       szMax, "%.3f");
        }
      }
    }
    pSliderFloat(TI(u8"寿命(秒)", "##life").c_str(), &paramLife_, 0.3f,
                 30.0f, "%.3f");
    // #1749R3: 鸟寿命约定提示 — 30(顶格)=无限(鸟群常驻), 同火焰#1674
    if (selectedType_ == (int)ParticleType::Bird && ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", _(u8"鸟: 30(顶格)=无限寿命(鸟群常驻); <30=有限寿命(±15%错峰)"));
    // #1730: 视角(俯→仰)滑条从面板底部「环境参数」类别移到「发射位置」上方
    // (始终可见; 与粒子渲染相关, 水波时禁用)
    ImGui::BeginDisabled(isRipple);
    pSliderFloat(TI(u8"视角(俯→仰)", "##viewang").c_str(), &viewAngle_,
                 0.0f, 1.0f, "%.3f");
    ImGui::EndDisabled();
    // === 粒子发射位置 (v52: 原独立类别去除, 参数移到发射率上方) ===
    {
      const char *posModeNames[] = {_(u8"全图"), _(u8"顶部"), _(u8"底部"),
                                    _(u8"逆风侧"), _(u8"固定位置")};
      int prevMode = emitPositionMode_;
      pSliderInt(
          TI(u8"发射位置", "##emitpos").c_str(), &emitPositionMode_, 0, 4,
          posModeNames[emitPositionMode_ > 4 ? 0 : emitPositionMode_]);
      if (emitPositionMode_ == 4) {
        // 固定位置: 显示X/Y滑条
        bool posXChanged = pSliderFloat(TI(u8"位置X", "##emitpx").c_str(),
                                        &emitPosX_, 0.0f, 1.0f, "%.3f");
        bool posYChanged = pSliderFloat(TI(u8"位置Y", "##emitpy").c_str(),
                                        &emitPosY_, 0.0f, 1.0f, "%.3f");
        // #1696: 半径滑动条 (0~1, 对应图片长/宽中较大者; 0=点发射)
        bool radiusChanged = pSliderFloat(
            TI(u8"半径", "##emitr").c_str(), &emitRadius_, 0.0f, 1.0f, "%.3f");
        // 滑条值变化时, 原地更新emitter位置 (与createCustomEmitter中case
        // 4公式一致) 不重建emitter以避免粒子重置;
        // scopeW_/scopeH_/scopeOffX_/scopeOffY_已由setupEnvironment设置
        if ((posXChanged || posYChanged || radiusChanged) &&
            !emitterIds_.empty() && g_particleSystem) {
          for (int id : emitterIds_) {
            EmitterConfig &em = g_particleSystem->getEmitter(id);
            // #1682: Y轴修正 — 与applyEmitterPose case4一致, 世界Y+向上
            float nx = scopeOffX_ + (emitPosX_ - 0.5f) * scopeW_;
            float ny = scopeOffY_ + (emitPosY_ - 0.5f) * scopeH_;
            // #7949: 已有粒子实时跟随 — 位置差写入一次性shift(GPU平移)
            em.shiftX += nx - em.posX;
            em.shiftY += ny - em.posY;
            em.posX = nx;
            em.posY = ny;
            // #1696: 半径变化原地更新发射圆盘 (粒子继续存活, 新粒子按新半径出生)
            // #1778R5(风主#8346-3): 鱼 er≤0.5 → size哨兵0=出生单点(x,y)+域全图
            // (旧行为: 不更新=残留旧DiskXY半径, 半径滑到0无效)
            float er = std::clamp(emitRadius_, 0.0f, 1.0f) *
                       (std::max)(scopeW_, scopeH_);
            if (er > 0.5f) {
              em.shape = EmitterShape::DiskXY;
              em.sizeX = er;
              em.sizeY = er;
              em.sizeZ = 40.0f;
            } else if (selectedType_ == (int)ParticleType::Snow) {
              em.shape = EmitterShape::Box;
              em.sizeX = 0.0f;
              em.sizeY = 0.0f;
              em.sizeZ = 0.0f;
            }
          }
        }
      }
      if (prevMode != emitPositionMode_) {
        pendingKillAll_ = true; // 清掉旧位置粒子, 让新位置立即生效
        rebuildCurrentSlotEmitter();
      }
    }
    {
      // #1726: 全部粒子发射率统一 0~30 (支持<1小数发射率, 如流星0.3/秒)
      // GPU emitAccumulator 浮点累积天然支持小数发射率 (0.3/s ≈ 每3.3秒1颗)
      float emitMin = 0.0f, emitMax = 30.0f;
      if (paramEmitRate_ > emitMax)
        paramEmitRate_ = emitMax;
      if (paramEmitRate_ < emitMin)
        paramEmitRate_ = emitMin;
      pSliderFloat(TI(u8"发射率(/秒)", "##emit").c_str(), &paramEmitRate_,
                   emitMin, emitMax, "%.3f");
    }
    if (isRipple && pSliderWasHovered())
      ImGui::SetTooltip("%s",
                        _(u8"全图水波不发射粒子; 在图上移动/点击产生水波"));
    // === 最大粒子数 (v52: 从环境参数类别移到发射率下方) ===
    {
      // 烟花: 并发「一场烟花」(升空壳+爆花占位) 数; 非爆星/曳尾粒子总数
      const bool isFw = ((ParticleType)selectedType_ == ParticleType::Firework);
      const char *countLabel = isFw ? u8"烟花个数" : u8"最大粒子数";
      // #1670: UI上限与 createCustomEmitter 加载上限逐类型一致 —
      // 面板所见=持久化所存=重启所见 (体积天气上限=性能防护, 注释见 createCustomEmitter)
      int countMax = 300;
      {
        ParticleType cpt = (ParticleType)selectedType_;
        if (isFw)
          countMax = 120;
        else if (cpt == ParticleType::Rain)
          countMax = 80;
        else if (cpt == ParticleType::Steam || cpt == ParticleType::Smoke)
          countMax = 24;
        else if (cpt == ParticleType::Lightning)
          countMax = 6;
        else if (cpt == ParticleType::Hail)
          countMax = 140;
        else if (cpt == ParticleType::Fire)
          countMax = 5;
      }
      if (particleCount_ > countMax)
        particleCount_ = countMax;
      if (pSliderInt(TI(countLabel, "##count").c_str(), &particleCount_, 1,
                     countMax)) {
        // 原地更新已有emitter的maxParticles, 不重建emitter
        // 重建会丢失per-emitter状态并触发initialFill爆发
        if (!emitterIds_.empty() && g_particleSystem) {
          int nEm = (int)emitterIds_.size();
          for (int id : emitterIds_) {
            EmitterConfig &em = g_particleSystem->getEmitter(id);
            em.maxParticles = std::max(particleCount_ / nEm, 1);
          }
        }
      }
      if (isFw && pSliderWasHovered())
        ImGui::SetTooltip(
            "%s", _(u8"同时存在的烟花场数(升空至爆花消散); 爆星/曳尾不另占名额"));
    }
    if ((ParticleType)selectedType_ == ParticleType::Rain) {
      // #1699R6h4(风主#8139): "下落速度(px/s)"滑条已删除 — 雨速由类型默认
      // speedBase内部标定, 无用户可调项 (paramSpeed_滑条保留但雨不再展示)
      pSliderFloat(TI(u8"不透明度", "##rainalpha").c_str(), &paramAlpha_,
                   0.05f, 1.0f, "%.3f");
    } else if ((ParticleType)selectedType_ == ParticleType::Hail) {
      // #1699R6h3/h4(风主): "下落速度(px/s)"/"坠落速度"/"旋转翻滚"滑条已全部删除 —
      // 雪雹陨坠速/翻滚由类型物理标定(内部speedBase/vfxE/vfxF恒1.0),
      // flake坠速=质量物理(默认mass0.1→450px/s), 用户经"质量"滑条调节
    }
    // #1675: 非环境参数(质量/大小/寿命/速度/发射率)变更 → 清除该类型所有粒子,
    // 由发射器按新参数即时重发 (雨/水波在 killTypeParticles 内部豁免)
    {
      const bool emitParamChanged =
          snapMass != paramMass_ || snapSize != paramSize_ ||
          snapLife != paramLife_ || snapSpeed != paramSpeed_ ||
          snapEmit != paramEmitRate_;
      if (emitParamChanged && g_particleSystem) {
        g_particleSystem->killTypeParticles(selectedType_);
      }
    }
    ImGui::EndDisabled();
    // 特效参数 (雨/雪/闪电/体积云雾烟火/全图水波)
    {
      ParticleType pt = (ParticleType)selectedType_;
      bool showVfx =
          (pt == ParticleType::Rain || pt == ParticleType::Snow ||
           pt == ParticleType::Hail || pt == ParticleType::Lightning ||
           pt == ParticleType::Fire || pt == ParticleType::Firework ||
           pt == ParticleType::Steam || pt == ParticleType::Smoke ||
           pt == ParticleType::Ripple || pt == ParticleType::Bird ||
           pt == ParticleType::Insect);
      if (showVfx) {
        ImGui::Separator();
        ImGui::TextColored(getAccentColor(), _(u8"特效参数"));
        if (isRipple && ImGui::IsItemHovered())
          ImGui::SetTooltip("%s", _(u8"在图上移动/点击鼠标产生水波"));
        if (pt == ParticleType::Bird) {
          // #1679 飞鸟: vfxA=扇翅频率, vfxC=鼠标吸引, vfxF=飞行速度 (类昆虫)
          pSliderFloat(TI(u8"扇翅频率", "##birdflap").c_str(), &vfxA_,
                       0.0f, 30.0f, "%.3f");
          if (pSliderWasHovered())
            ImGui::SetTooltip("%s", _(u8"翅膀扇动频率(Hz). 锁定模型时用该鸟种默认, "
                                      u8"随机时各鸟种用各自频率"));
          vfxA_ = std::clamp(vfxA_, 0.0f, 30.0f);
          pSliderFloat(TI(u8"鼠标吸引", "##birdattract").c_str(), &vfxC_,
                       -1.0f, 1.0f, "%.3f");
          if (pSliderWasHovered())
            ImGui::SetTooltip("%s",
                              _(u8"正值吸引(鸟群绕鼠标盘旋), 负值驱散(半径×0.33). 绝对值=影响半径(图片半宽的倍数)"));
          vfxC_ = std::clamp(vfxC_, -1.0f, 1.0f);
          mouseAttract_ = vfxC_;
          pSliderFloat(TI(u8"飞行速度", "##birdflyspd").c_str(), &vfxF_,
                       0.0f, 3.0f, "%.3f");
          if (pSliderWasHovered())
            ImGui::SetTooltip("%s", _(u8"1=各鸟种原生速度, 0=悬停, 3=三倍速"));
          vfxF_ = std::clamp(vfxF_, 0.0f, 3.0f);
        } else if (pt == ParticleType::Insect) {
          pSliderFloat(TI(u8"翅膀频率", "##wingfreq").c_str(), &vfxA_,
                       0.0f, 30.0f, "%.3f");
          if (pSliderWasHovered())
            ImGui::SetTooltip(
                "%s", _(u8"翅膀扇动频率(Hz). 蝴蝶/仙子默认3, 甲虫20, 蜜蜂30"));
          vfxA_ = std::clamp(vfxA_, 0.0f, 30.0f);
          pSliderFloat(TI(u8"发光强度", "##insectglow").c_str(), &vfxB_,
                       0.0f, 1.5f, "%.3f");
          if (pSliderWasHovered())
            ImGui::SetTooltip("%s", _(u8"昆虫自发光强度. 虚幻种类默认1.0, "
                                      u8"其他种类默认0(设置后生效)"));
          vfxB_ = std::clamp(vfxB_, 0.0f, 1.5f);
          pSliderFloat(TI(u8"鼠标吸引", "##attract").c_str(), &vfxC_,
                       -1.0f, 1.0f, "%.3f");
          if (pSliderWasHovered())
            ImGui::SetTooltip("%s",
                              _(u8"正值吸引(昆虫绕鼠标飞行), 负值驱散(半径×0.33). 绝对值=影响半径(图片半宽的倍数)"));
          vfxC_ = std::clamp(vfxC_, -1.0f, 1.0f);
          mouseAttract_ = vfxC_;
          // #1674: 飞行速度倍率 — 1=各模型原生速度, 0=悬停, 最大3倍
          pSliderFloat(TI(u8"飞行速度", "##flyspd").c_str(), &vfxF_,
                       0.0f, 3.0f, "%.3f");
          if (pSliderWasHovered())
            ImGui::SetTooltip(
                "%s", _(u8"1=各昆虫模型原生速度, 0=悬停, 3=三倍速"));
          vfxF_ = std::clamp(vfxF_, 0.0f, 3.0f);
        } else if (pt == ParticleType::Lightning) {
          // 与 fl.html 分形闪电参数对齐
          pSliderFloat(TI(u8"分支概率", "##ltBranch").c_str(), &vfxC_,
                       0.0f, 1.0f, "%.3f");
          if (pSliderWasHovered())
            ImGui::SetTooltip("%s",
                              _(u8"Branching — 中点处分叉概率, 默认0.80"));
          pSliderFloat(TI(u8"递归深度", "##ltDepth").c_str(), &vfxD_,
                       1.0f, 8.0f, "%.3f");
          if (pSliderWasHovered())
            ImGui::SetTooltip("%s", _(u8"Detail — 中点位移递归层数, 默认7"));
          pSliderFloat(TI(u8"抖动幅度", "##ltDisp").c_str(), &vfxB_,
                       10.0f, 300.0f, "%.3f");
          if (pSliderWasHovered())
            ImGui::SetTooltip("%s",
                              _(u8"Displacement — 中点垂直偏移, 默认100"));
          pSliderFloat(TI(u8"线条粗细", "##ltThick").c_str(), &vfxA_,
                       1.0f, 10.0f, "%.3f");
          if (pSliderWasHovered())
            ImGui::SetTooltip("%s", _(u8"Thickness — 电弧线宽, 默认2"));
          // 光晕颜色: 直接存 RGB, 禁止色相往返导致取色器自动恢复
          {
            float glowRgb[3] = {glowR_, glowG_, glowB_};
            if (ImGui::ColorEdit3(TI(u8"光晕颜色", "##ltGlow").c_str(),
                                  glowRgb)) {
              glowR_ = glowRgb[0];
              glowG_ = glowRgb[1];
              glowB_ = glowRgb[2];
              // 兼容旧字段: 同步色相到 vfxE
              float mx = std::max(glowR_, std::max(glowG_, glowB_));
              float mn = std::min(glowR_, std::min(glowG_, glowB_));
              float hue = 199.0f;
              if (mx > mn + 1e-5f) {
                float d = mx - mn;
                if (mx == glowR_)
                  hue = fmodf((glowG_ - glowB_) / d + 6.0f, 6.0f);
                else if (mx == glowG_)
                  hue = (glowB_ - glowR_) / d + 2.0f;
                else
                  hue = (glowR_ - glowG_) / d + 4.0f;
                hue *= 60.0f;
              }
              vfxE_ = hue;
            }
            if (ImGui::IsItemHovered())
              ImGui::SetTooltip("%s", _(u8"Glow Color — 电弧光晕色; "
                                        u8"主颜色用下方色相 (Core Color)"));
          }
          vfxC_ = std::clamp(vfxC_, 0.0f, 1.0f);
          vfxD_ = std::clamp(vfxD_, 1.0f, 8.0f);
          vfxB_ = std::clamp(vfxB_, 10.0f, 300.0f);
          vfxA_ = std::clamp(vfxA_, 1.0f, 10.0f);
        } else {
          const char *la = u8"强度", *lb = u8"细节", *lc = u8"次级";
          // #1776(风主#8343): Snow槽位=鱼群专属(#1699雪花已全面鱼群化) —
          // 旧"蓬松度/闪光/翻滚"三滑条(雪语义标签,对鱼群无意义)已删除;
          // 鱼群面板只保留: 尾摆幅度/鼠标吸引 (vfxB/vfxC, 见下方鱼群分支)
          switch (pt) {
          case ParticleType::Rain:
            // 风速走环境「风力/风向」+「风感度」; 密度/粗细/水花(含假水花尺寸)
            la = u8"密度";
            lb = u8"雨丝粗细";
            lc = u8"水花大小";
            break;
          case ParticleType::Ripple:
            // jquery.ripples: 落点半径 / 折射 / (保留槽)
            la = u8"水面远近";
            lb = u8"折射幅度";
            lc = u8"涟漪强度";
            break;
          case ParticleType::Hail:
            la = u8"晶透";
            lb = u8"晶面锐度";
            lc = u8"不规则度";
            break;
          case ParticleType::Fire:
            la = u8"火焰强度";
            lb = u8"湍流";
            lc = u8"热度";
            break;
          case ParticleType::Firework:
            la = u8"爆点亮度";
            lb = u8"曳尾";
            lc = u8"余烬闪烁";
            break;
          case ParticleType::Steam:
            la = u8"云雾密度";
            lb = u8"体积";
            lc = u8"变化速度";
            break;
          case ParticleType::Smoke:
            la = u8"烟雾密度";
            lb = u8"扩散速度";   // vfxB → uTypeBuoyancy[3].y → CS growCtrl(烟团放大快慢)
            lc = u8"升腾速度";   // vfxC → uTypeBuoyancy[3].x → CS riseCtrl(烟柱上升快慢)
            break;
          default:
            break;
          }
          // 水波类型: 水面远近 0~0.5步进0.01, 涟漪强度 0~1步进0.02
          bool isRipple =
              (pt == ParticleType::Ripple || pt == ParticleType::Splash);
          // #1776(风主#8343): 鱼群(Snow槽位)不显示通用vfxA/B/C三滑条 —
          // 鱼群无蓬松度/闪光/翻滚语义(尾摆幅度=vfxB在鱼群分支单独显示)
          bool isFishPanel = (pt == ParticleType::Snow);
          bool vfxAChanged = false, vfxBChanged = false, vfxCChanged = false;
          if (!isFishPanel) {
            float vfxAMax = isRipple ? 1.0f : 1.5f;
            const char *vfxAFmt = "%.3f";
            vfxAChanged = pSliderFloat(TI(la, "##vfxA").c_str(), &vfxA_, 0.0f, vfxAMax, vfxAFmt);
            // #1675: 火焰强度语义提示 — 0=几乎无火; 喷枪/喷射火舌=喷射力度(长度/平直度)
            if (pt == ParticleType::Fire && pSliderWasHovered())
              ImGui::SetTooltip("%s",
                                _(u8"火焰强度: 0=几乎无火, 0.9=默认. "
                                  u8"喷枪火焰=喷射长度; 喷射火舌=喷射力度(方向维持长度与平直度)"));
            vfxBChanged = pSliderFloat(TI(lb, "##vfxB").c_str(), &vfxB_, 0.0f, 1.5f, "%.3f");
            float vfxCMax = (pt == ParticleType::Smoke) ? 10.0f : (isRipple ? 1.0f : 1.5f); // v58: 烟雾升腾速度0~10
            vfxCChanged = pSliderFloat(TI(lc, "##vfxC").c_str(), &vfxC_, 0.0f, vfxCMax, "%.3f");
          }
          anyVfxChanged = vfxAChanged || vfxBChanged || vfxCChanged;
          // v52: 光照设置在面板底部「环境参数」折叠类别
          if (pt == ParticleType::Firework) {
            if (fwMaxRandomKinds_ < 1)
              fwMaxRandomKinds_ = 1;
            if (fwMaxRandomKinds_ > 10)
              fwMaxRandomKinds_ = 10;
            pSliderInt(TI(u8"随机同时种类", "##fwkinds").c_str(),
                       &fwMaxRandomKinds_, 1, 10);
            if (pSliderWasHovered())
              ImGui::SetTooltip(
                  "%s", _(u8"随机模型时, 画面上同时存在的烟花种类上限"));
            int volPct = (int)lroundf(fwSfxVolume_ * 100.0f);
            if (volPct < 0)
              volPct = 0;
            if (volPct > 100)
              volPct = 100;
            if (pSliderInt(TI(u8"音效音量", "##fwsfx").c_str(), &volPct,
                           0, 100, "%d%%"))
              fwSfxVolume_ = (float)volPct / 100.0f;
            if (pSliderWasHovered())
              ImGui::SetTooltip("%s", _(u8"烟花升空/爆炸/碎裂音效总音量"));
          }
          if (pt == ParticleType::Ripple) {
            if (pSliderFloat(TI(u8"衰减速度", "##vfxD").c_str(), &vfxD_, 0.0f, 1.5f, "%.3f")) anyVfxChanged = true;
            if (pSliderWasHovered())
              ImGui::SetTooltip("%s", _(u8"越大消失越快; 0=永不衰减, 0.60=默认, 顶格≈1秒平复"));
            if (pSliderFloat(TI(u8"透视效果", "##vfxE").c_str(), &vfxE_, 0.0f, 1.0f, "%.3f")) anyVfxChanged = true;
            if (pSliderWasHovered())
              ImGui::SetTooltip("%s", _(u8"0=俯视圆波; 1=全图透视, 波纹压扁为宽8×高1 (不限制区域/高度)"));
            if (pSliderFloat(TI(u8"波纹速度", "##vfxF").c_str(), &vfxF_, 0.0f, 2.0f, "%.3f")) anyVfxChanged = true;
            if (pSliderWasHovered())
              ImGui::SetTooltip("%s", _(u8"波纹传播速度倍率; 0.6=默认, 越大扩散越快"));
          }
          // #1699 鱼群
          if (pt == ParticleType::Snow) {
            // #1699R6 (风主#8039): 鱼群独立"水波透视"滑条已删除 —
            // 必须复用水波(Ripple)的透视参数: 水下近大远小/折射透视全部由
            // 水波特效的「透视效果」滑条驱动, 鱼群不再有独立透视参数
            // #1776(风主#8343): "编队紧凑度"(vfxD)滑条已删除 — 群游间距由
            // 类型物理标定恒1.0, CS packMul消费同步移除
            // #1699R6h6(风主#8039变更): 鼠标吸引滑条 — 与昆虫/飞鸟完全同源
            // (vfxC→velParams.z→cs_physics鼠标力块t5/t6/t16共用, 正=绕盘旋/负=驱散)
            pSliderFloat(TI(u8"鼠标吸引", "##fishattract").c_str(), &vfxC_,
                         -1.0f, 1.0f, "%.3f");
            if (pSliderWasHovered())
              ImGui::SetTooltip("%s",
                                _(u8"正值吸引(鱼群绕鼠标游聚), 负值驱散(半径×0.33). 绝对值=影响半径(图片半宽的倍数)"));
            vfxC_ = std::clamp(vfxC_, -1.0f, 1.0f);
            mouseAttract_ = vfxC_;
            // 尾摆幅度 (vfxB, 自旧vfxC迁入 — VS sway消费; 0=定帧 glideFish)
            if (pSliderFloat(TI(u8"尾摆幅度", "##fishsway").c_str(), &vfxB_,
                             0.0f, 1.5f, "%.3f")) anyVfxChanged = true;
            if (pSliderWasHovered())
              ImGui::SetTooltip("%s", _(u8"鱼尾/身体游动波幅度: 0=定帧展示, 0.60=标定, 1.5=狂摆"));
            vfxB_ = std::clamp(vfxB_, 0.0f, 1.5f);
            // #1778R7(风主#8358): 游动速度系数 — 实际游速=物种巡航×系数
            // (vfxF→emitParams.w→cs_physics maxSpdF×flyMulF/cs_emit与cpuBurst
            //  出生初速×flyMulF, 0~3与滑条一致; 与飞鸟/昆虫"飞行速度"同管线,
            // 应用走applyCustomParamsToEmitters通用同步, i18n经TI/_)
            if (pSliderFloat(TI(u8"游动速度", "##fishspd").c_str(), &vfxF_,
                             0.0f, 3.0f, "%.2f")) anyVfxChanged = true;
            if (pSliderWasHovered())
              ImGui::SetTooltip("%s", _(u8"游速倍率: 0=悬停, 1.0=原速, 3.0=极速"));
            vfxF_ = std::clamp(vfxF_, 0.0f, 3.0f);
          }
          // #1699R3c: 雪雹陨 vfxD 自发光 (vfxE坠速/vfxF翻滚滑条已删#1699R6h4)
          if (pt == ParticleType::Hail) {
            if (pSliderFloat(TI(u8"自发光", "##boltD").c_str(), &vfxD_, 0.0f, 1.5f, "%.3f")) anyVfxChanged = true;
            if (pSliderWasHovered())
              ImGui::SetTooltip("%s", _(u8"幻晶雪呼吸辉光/辉光雹内芯/陨石熔流脉动强度: 0=熄灭, 0.6=默认, 1.5=爆闪"));
            // #1699R6h4(风主#8139): "坠落速度"(vfxE)/"旋转翻滚"(vfxF)滑条已删除 —
            // 雪雹陨坠速/翻滚由类型物理标定(内部恒1.0), 雪flake坠速由质量物理决定
          }
          // #1674/#1686i: 火焰喷射方向 — 角度0~360°(0=上, 90=右, 顺时针, 与面板风向同语义);
          // 根部固定顶点剪切, τ=0.5s回正后按火焰特性上飘 (见 vs_particle.glsl)
          if (pt == ParticleType::Fire) {
            if (vfxE_ < 0.0f) vfxE_ = 0.0f;
            if (vfxE_ > 360.0f) vfxE_ = 360.0f;
            const char *jhint =
                vfxE_ < 0.5f   ? u8" ↑"
                : vfxE_ < 89.5f ? u8" ↗"
                : vfxE_ < 90.5f ? u8" →"
                : vfxE_ < 179.5f ? u8" ↘"
                : vfxE_ < 180.5f ? u8" ↓"
                : vfxE_ < 269.5f ? u8" ↙"
                : vfxE_ < 270.5f ? u8" ←"
                : vfxE_ < 359.5f ? u8" ↖"
                                 : u8" ↑";
            char jetText[48];
            snprintf(jetText, sizeof(jetText), "%.1f°%s", vfxE_, jhint);
            if (pSliderFloatText(TI(u8"喷射方向", "##jetdir").c_str(),
                                 &vfxE_, 0.0f, 360.0f, jetText)) {
              anyVfxChanged = true;
              // 方向变化影响发射初速方向 → 同步 emitter dirX/dirY (原地更新, 不重建)
              // #1686i: θ=0~360°顺时针(0=上); 向量=(sinθ,cosθ)
              float jetRad = vfxE_ * 3.14159265f / 180.0f;
              if (!emitterIds_.empty() && g_particleSystem) {
                for (int id : emitterIds_) {
                  if (id < 0 || id >= g_particleSystem->getEmitterCount())
                    continue;
                  EmitterConfig &em = g_particleSystem->getEmitter(id);
                  if (em.type != ParticleType::Fire) continue;
                  em.dirX = sinf(jetRad);
                  em.dirY = cosf(jetRad);
                }
              }
            }
            if (pSliderWasHovered())
              ImGui::SetTooltip("%s",
                                _(u8"火焰喷射方向; 12=向上. 根部沿此方向喷出, 尾部逐渐上飘 "
                                  u8"(喷枪火焰几乎不飘, 喷射火舌按强度维持方向)"));
          }
          if (pt == ParticleType::Steam) {
            if (pSliderWasHovered())
              ImGui::SetTooltip(
                  "%s",
                  _(u8"内部平流: 0=冻结, 0.5=缓滚, 1.5=翻涌 (非粒子闪现)"));
          } else if (pt == ParticleType::Smoke) {
            if (pSliderWasHovered())
              ImGui::SetTooltip(
                  "%s",
                  _(u8"升腾速度: 烟柱上升快慢(0~10, 默认2); 扩散速度: 烟团放大快慢"));
          }
        }
        // 仅在滑条实际被拖动时写入emitter (避免打开面板时覆盖emitter真实值)
        if (anyVfxChanged) {
          // #1675: 非环境特效参数变更 → 清除该类型所有粒子, 由发射器按新参数即时重发
          // (水波/雨在 killTypeParticles 内部豁免; 环境参数风力/风向不在此触发)
          if (g_particleSystem) {
            int kT = (int)pt;
            g_particleSystem->killTypeParticles(kT);
          }
          // 写入当前 slot 的 emitters
          for (int id : emitterIds_) {
            if (!g_particleSystem)
              break;
            if (id < 0 || id >= g_particleSystem->getEmitterCount())
              continue;
            EmitterConfig &em = g_particleSystem->getEmitter(id);
            em.vfxA = vfxA_;
            em.vfxB = vfxB_;
            em.vfxC = vfxC_;
            em.vfxD = vfxD_;
            em.vfxE = vfxE_;
            em.vfxF = vfxF_;
            em.glowR = glowR_;
            em.glowG = glowG_;
            em.glowB = glowB_;
            em.sfxVolume = fwSfxVolume_;
            em.fwMaxRandomKinds = fwMaxRandomKinds_;
          }
          // 透视/半径/折射/强度/衰减: 同步到系统内全部水波 emitter
          if (pt == ParticleType::Ripple && g_particleSystem) {
            for (int i = 0; i < g_particleSystem->getEmitterCount(); i++) {
              EmitterConfig &em = g_particleSystem->getEmitter(i);
              if (em.type == ParticleType::Ripple ||
                  em.type == ParticleType::Splash) {
                em.vfxA = vfxA_;
                em.vfxB = vfxB_;
                em.vfxC = vfxC_;
                em.vfxD = vfxD_;
                em.vfxE = vfxE_;
                em.vfxF = vfxF_;
              }
            }
          }
        }
      }
    }
    // v45: 自定义颜色 — 随机模型禁用开关, 不显示多余文字
    ImGui::Separator();
    const bool randomModel = (paramTexIdx_ == 0);
    // 昆虫: INI中color_enabled=true的变体强制启用自定义颜色
    bool forceInsectColor = false;
    if (!randomModel && (ParticleType)selectedType_ == ParticleType::Insect) {
      forceInsectColor = InsectConfigManager::instance().get(paramTexIdx_ - 1).colorEnabled;
    }
    const bool colorEnabled = (useCustomColor_ || forceInsectColor) && !randomModel;
    ImGui::BeginDisabled(isRipple);
    // v45: 随机模型时禁用颜色开关
    if (randomModel)
      ImGui::BeginDisabled();
    ImGui::Checkbox(TI(u8"自定义颜色", "##customcolor").c_str(),
                    &useCustomColor_);
    if (ImGui::IsItemHovered())
      ImGui::SetTooltip("%s",
                        _(u8"关闭时使用粒子默认颜色. 随机模型时颜色始终忽略"));
    if (randomModel)
      ImGui::EndDisabled();
    // v45: 颜色选择器仅在启用时显示 (无多余文字标签)
    if (colorEnabled) {
      ImGui::SameLine();
      // HSL → RGB (供色块按钮显示)
      float h = fmodf(paramHue_, 360.0f) / 360.0f;
      float C =
          (1.0f - fabsf(2.0f * paramLightness_ - 1.0f)) * paramSaturation_;
      float X = C * (1.0f - fabsf(fmodf(h * 6.0f, 2.0f) - 1.0f));
      float M = paramLightness_ - C * 0.5f;
      float col4[4];
      if (h < 1.0f / 6.0f) {
        col4[0] = C + M; col4[1] = X + M; col4[2] = M;
      } else if (h < 2.0f / 6.0f) {
        col4[0] = X + M; col4[1] = C + M; col4[2] = M;
      } else if (h < 3.0f / 6.0f) {
        col4[0] = M; col4[1] = C + M; col4[2] = X + M;
      } else if (h < 4.0f / 6.0f) {
        col4[0] = M; col4[1] = X + M; col4[2] = C + M;
      } else if (h < 5.0f / 6.0f) {
        col4[0] = X + M; col4[1] = M; col4[2] = C + M;
      } else {
        col4[0] = C + M; col4[1] = M; col4[2] = X + M;
      }
      col4[3] = paramAlpha_;
      std::string btnId =
          std::string("##colbtn") + std::to_string((int)selectedType_);
      if (ColorPopupButton4(btnId.c_str(), col4)) {
        // 点击调色板自动勾选自定义颜色开关
        useCustomColor_ = true;
        // RGB → HSL 回写 (粒子系统内部使用 HSL 存储颜色)
        float r = col4[0], g = col4[1], b = col4[2];
        float maxVal = fmaxf(r, fmaxf(g, b));
        float minVal = fminf(r, fminf(g, b));
        float newL = (maxVal + minVal) * 0.5f;
        float newS = 0, newH = 0;
        if (maxVal != minVal) {
          float d = maxVal - minVal;
          newS = newL > 0.5f ? d / (2.0f - maxVal - minVal)
                             : d / (maxVal + minVal);
          if (maxVal == r)
            newH = fmodf((g - b) / d + (g < b ? 6.0f : 0.0f), 6.0f) * 60.0f;
          else if (maxVal == g)
            newH = ((b - r) / d + 2.0f) * 60.0f;
          else
            newH = ((r - g) / d + 4.0f) * 60.0f;
        }
        paramHue_ = newH;
        paramSaturation_ = newS;
        paramLightness_ = newL;
        paramAlpha_ = col4[3];
      }
    }
    // 星尘开关: 仅炫彩蝶(isv=8)/小精灵(isv=9)变体显示, 放在颜色调色板按钮右边
    // paramTexIdx_: 0=随机, N=N-1 → 炫彩蝶=9, 小精灵=10
    if ((ParticleType)selectedType_ == ParticleType::Insect &&
        (paramTexIdx_ == 9 || paramTexIdx_ == 10)) {
      ImGui::SameLine();
      ImGui::Checkbox(TI(u8"星尘", "##stardust").c_str(), &stardustEnabled_);
    }
    // v46: 各向异性 — 照自定义颜色模式做: checkbox+色块+强度, 只占一行
    {
      ImGui::Separator();
      bool anisoEnabled = (anisoMode_ >= 1);
      ImGui::Checkbox(TI(u8"各向异性", "##aniso").c_str(), &anisoEnabled);
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", _(u8"掠射角边缘散射光效. 关闭=无散射"));
      if (anisoEnabled && anisoMode_ == 0) {
        anisoMode_ = 1;
        anisoR_ = 0.529f;
        anisoG_ = 0.808f;
        anisoB_ = 0.922f;
      } else if (!anisoEnabled) {
        anisoMode_ = 0;
      }
      if (anisoEnabled) {
        ImGui::SameLine();
        // 色块按钮 + 弹出选择器 (统一调色板组件)
        float fcol[4] = {anisoR_, anisoG_, anisoB_, 1.0f};
        std::string fbtnId =
            std::string("##anisobtn") + std::to_string((int)selectedType_);
        if (ColorPopupButton4(fbtnId.c_str(), fcol)) {
          anisoR_ = fcol[0];
          anisoG_ = fcol[1];
          anisoB_ = fcol[2];
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(uiPx(120));
        pSliderFloat(TI(u8"强度", "##anisoStr").c_str(), &anisoStrength_,
                     0.0f, 2.0f, "%.3f");
      }
    }
    // 法线贴图开关 (各向异性下方)
    {
      ImGui::Checkbox(TI(u8"法线贴图", "##normalmap").c_str(),
                      &normalMapEnabled_);
      if (normalMapEnabled_) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(uiPx(120));
        pSliderFloat(TI(u8"强度", "##normstr").c_str(), &normalStrength_,
                     0.0f, 1.0f, "%.3f");
      }
      // 开启时最后item是">"按钮(IsItemHovered可hover)+滑条本体(pSliderWasHovered);
      // 关闭时最后item是Checkbox
      if (ImGui::IsItemHovered() ||
          (normalMapEnabled_ && pSliderWasHovered()))
        ImGui::SetTooltip(
            "%s",
            _(u8"程序化生成的法线贴图, 影响高光和各向异性的方向性效果"));
    }
    ImGui::EndDisabled(); // 关闭 粒子参数区 的 BeginDisabled(isRipple)

    // v52: 方向光照/环境光/外部风力叠加/像素碰撞 已并入面板底部「环境参数」折叠类别
    // per-emitter 实时写入仍在下方emitter循环中

    if (!emitterIds_.empty() && g_particleSystem) {
      int nEm = (int)emitterIds_.size();
      for (int id : emitterIds_) {
        EmitterConfig &em = g_particleSystem->getEmitter(id);
        em.windFactorOverride = paramWindFactor_;
        em.sizeOverride = paramSize_;
        em.lifeOverride = paramLife_;
        em.speedOverride = paramSpeed_;
        em.massOverride = paramMass_;
        em.emitRate = paramEmitRate_;
        em.maxParticles = std::max(particleCount_ / nEm, 1);
        // v38: useCustomColor_关闭 或随机模型 → hue=-1 哨兵 → GPU用默认色
        // 昆虫锁定变体 + INI colorEnabled=true: 强制自定义色;
        // 此时若用户从未改色(useCustomColor_关闭, paramHue_为其它类型/旧档残留的stale值),
        // 用该变体INI经典色, 禁止把stale色相写入发射器 (与创建路径/applyTypeDefaults统一)
        bool insectForcedColor = false;
        float insectH = 0.f, insectS = 0.f, insectL = 0.f;
        if ((ParticleType)selectedType_ == ParticleType::Insect && paramTexIdx_ > 0) {
          const auto& ic = InsectConfigManager::instance().get(paramTexIdx_ - 1);
          if (ic.colorEnabled) {
            insectForcedColor = true;
            if (!useCustomColor_) {
              insectH = ic.colorHue;
              insectS = ic.colorSat;
              insectL = ic.colorLit;
            }
          }
        }
        if (!colorEnabled) {
          em.colorHue = -1.0f;
          em.colorSaturation = -1.0f;
          em.colorLightness = -1.0f;
        } else if (insectForcedColor && !useCustomColor_) {
          em.colorHue = insectH;
          em.colorSaturation = insectS;
          em.colorLightness = insectL;
        } else {
          em.colorHue = paramHue_;
          em.colorSaturation = paramSaturation_;
          em.colorLightness = paramLightness_;
        }
        // 雨: 透明度始终可调 (随机模型下颜色锁定, alpha 仍生效)
        em.colorAlpha = paramAlpha_;
        em.vfxA = vfxA_;
        em.vfxB = vfxB_;
        em.vfxC = vfxC_;
        em.vfxD = vfxD_;
        em.vfxE = vfxE_;
        em.vfxF = vfxF_;
        em.glowR = glowR_;
        em.glowG = glowG_;
        em.glowB = glowB_;
        em.sfxVolume = fwSfxVolume_;
        em.fwMaxRandomKinds = fwMaxRandomKinds_;
        em.anisoR = (anisoMode_ >= 1) ? anisoR_ : 0.0f;
        em.anisoG = (anisoMode_ >= 1) ? anisoG_ : 0.0f;
        em.anisoB = (anisoMode_ >= 1) ? anisoB_ : 0.0f;
        em.anisoStrength = (anisoMode_ >= 1) ? anisoStrength_ : 0.0f;
        em.normalMapEnabled = normalMapEnabled_;
        em.normalStrength = normalStrength_;
        // per-emitter 光照/环境光/风力系数 (面板滑条实时写入当前slot的emitter)
        em.lightDirRoll = lightDirRoll_;
        em.lightDirPitch = lightDirPitch_;
        em.lightDirStr = lightDirStr_;
        em.envAmbientCoef = envAmbientCoef_;
        em.breezeScale = breezeScale_;
        em.airwaveScale = airwaveScale_;
        // #1699R6: 视角 per-emitter (视角滑条只影响当前slot粒子, 禁全局)
        em.viewAngle = viewAngle_;
        em.stardustEnabled = stardustEnabled_;
        if ((ParticleType)selectedType_ == ParticleType::Fire) {
          float wf = std::clamp(paramWindFactor_, 0.0f, 1.0f);
          float sep = 4.0f * (1.0f + 2.0f * wf);
          em.sizeX = sep;
          em.sizeY = sep;
          em.sizeZ = 24.0f;
        }
        if (paramMeshIdx_ == 0)
          em.shape = EmitterShape::Box;
        else if (paramMeshIdx_ == 1)
          em.shape = EmitterShape::Sphere;
        else if (paramMeshIdx_ == 2)
          em.shape = EmitterShape::Disk;
        else if (paramMeshIdx_ == 3)
          em.shape = EmitterShape::Cone;
      }
    }
  }

  // v52: 环境参数折叠类别位于面板底部 (默认折叠)
  // 内含: 风力/风向/湍流 + 方向光照4参数 + 微风/声浪系数 + 像素碰撞
  // (#1730: 视角滑条已移到主面板「发射位置」上方, 水波时禁用)
  // #1652: 风力/风向/湍流对水波生效 (渲染层风生微波) — 水波时不再禁用
  ImGui::Separator();
  if (ImGui::CollapsingHeader(TI(u8"环境参数", "###envparams").c_str())) {
  pSliderFloat(TI(u8"风力", "##wind").c_str(), &windStrength_, 0.0f,
               30.0f, "%.3f");
  {
    // #1686g: 风向=浮点角度滑条 0~360°, 从12/0点(上)起顺时针连续 (#7987系):
    // 0≡360=上, 90=右, 180=下, 270=左; 任意小数角度合法, 12≡0都向上
    if (windDirection_ < 0.0f)
      windDirection_ = 0.0f;
    if (windDirection_ > 360.0f)
      windDirection_ = 360.0f;
    // hint按象限基准显示 (非分段取值, 仅文本提示)
    const char *dirHint =
        windDirection_ < 0.5f   ? u8"↑"
        : windDirection_ < 89.5f ? u8"↗"
        : windDirection_ < 90.5f ? u8"→"
        : windDirection_ < 179.5f ? u8"↘"
        : windDirection_ < 180.5f ? u8"↓"
        : windDirection_ < 269.5f ? u8"↙"
        : windDirection_ < 270.5f ? u8"←"
        : windDirection_ < 359.5f ? u8"↖"
                                  : u8"↑";
    char dirText[48];
    snprintf(dirText, sizeof(dirText), "%.1f° %s", windDirection_, dirHint);
    pSliderFloatText(TI(u8"风向", "##dir").c_str(),
                     &windDirection_, 0.0f, 360.0f, dirText);
  }
  pSliderFloat(TI(u8"湍流", "##turb").c_str(), &turbulence_, 0.0f, 2.0f,
               "%.3f");

  // #1730: 视角(俯→仰)滑条已移到主面板「发射位置」上方
  // v40/v52: 方向光照 — per-emitter 参数, 随当前slot设置/写入, 并入环境参数类别
  pSliderFloat(TI(_(u8"光照水平角度"), "##lightRoll").c_str(),
               &lightDirRoll_, 0.0f, 360.0f, "%.0f°");
  if (pSliderWasHovered())
    ImGui::SetTooltip("%s", _(u8"光源水平旋转 0-360°: 0°=左亮, 90°=上亮, 180°=右亮, 270°=下亮"));
  pSliderFloat(TI(_(u8"光照俯仰角度"), "##lightPitch").c_str(),
               &lightDirPitch_, 0.0f, 360.0f, "%.0f°");
  if (pSliderWasHovered())
    ImGui::SetTooltip(
        "%s",
        _(u8"光照模式 0-360°: 0°=正面全亮, 90°=上方亮(方向光), 180°=逆光边缘亮, 270°=全暗"));
  pSliderFloat(TI(_(u8"光照强度"), "##lightStr").c_str(),
               &lightDirStr_, 0.0f, 2.0f, "%.3f");
  if (pSliderWasHovered())
    ImGui::SetTooltip("%s", _(u8"0=纯环境光, 1=默认(方向光+环境光), 2=强方向光对比"));
  // per-emitter: 不再写全局, 实时更新在下方emitter循环中
  // v50: 环境光系数 (全图平均色环境光的强度倍率)
  pSliderFloat(TI(_(u8"环境光系数"), "##envAmbCoef").c_str(),
               &envAmbientCoef_, 0.0f, 2.0f, "%.3f");
  if (pSliderWasHovered())
    ImGui::SetTooltip(
        "%s", _(u8"环境光=全图平均色×此系数, 0=暗, 0.8=默认, 1=亮"));

  // v52: 外部风力叠加系数并入环境参数类别 (原独立类别去除)
  // per-type 独立参数: 微风/声浪系数由 applyTypeDefaults() 设置默认值
  // 用户可通过滑条调节, 切换类型/恢复默认时重置为该类型的默认值
  pSliderFloat(TI(u8"微风系数", "##breeze").c_str(), &breezeScale_, 0.0f,
               80000.0f, "%.3f");
  pSliderFloat(TI(u8"声浪系数", "##airwave").c_str(), &airwaveScale_,
               0.0f, 30000.0f, "%.3f");

  // v52: 像素碰撞并入环境参数类别 (原「碰撞」类别去除)
  ImGui::BeginDisabled(isRipple);
  ImGui::Checkbox(TI(u8"像素碰撞", "##pcoll").c_str(),
                  &pixelCollision_);
  ImGui::EndDisabled();
  } // 环境参数折叠类别 (默认折叠)

  ImGui::Separator();
  // 自动持久化: 用户修改任何参数时, 自动保存到当前媒体的.fcc.json
  // (无需手动绑定按钮 — 设置随媒体自动加载/保存)
  {
    extern OverlayState g_overlay;
    extern std::recursive_mutex g_imgPartMtx;   // #1778-R6: 写imageParticles
    std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
    const std::string &curPath = g_overlay.currentImage;
    if (!curPath.empty()) {
      auto newSettings = getSettings();
      auto it = g_overlay.imageParticles.find(curPath);
      bool hasExistingSettings =
          (it != g_overlay.imageParticles.end() && !it->second.empty());
      // 保存条件: 有活跃粒子/有预设/已有保存记录
      bool shouldSave = active_ || currentPreset_ >= 0 || hasExistingSettings;
      if (shouldSave) {
        // 确保有vector且currentSlot_有效
        auto &vec = g_overlay.imageParticles[curPath];
        if (vec.empty())
          vec.push_back(newSettings);
        if (currentSlot_ < 0 || currentSlot_ >= (int)vec.size())
          currentSlot_ = 0;
        // #1762R20: 字段级比较 — 旧memcmp含bool后padding垃圾字节(实测
        // byte1-3/89-91/213每帧栈残留)=每帧误判changed→saveToJson每帧
        // 全量写盘(9364次/160s SSD磨损+I/O卡顿); operator==对padding免疫
        bool changed = vec[currentSlot_] != newSettings;
        if (changed) {
          vec[currentSlot_] = newSettings;
          lastAppliedSettings_ =
              vec; // 与磁盘状态同步, 供无currentImage回退路径使用
          g_overlay.save(curPath);
        }
      }
    }
  }

  ImGui::PopItemWidth();

  // ── 面板边缘吸附图片边缘 + 吸附后跟随图片移动/缩放 ──
  // 跳过首次打开帧(justOpened), repositionFrames_阶段由上面代码精确定位
  if (g_viewer.dimsLoaded && !justOpened && repositionFrames_ <= 0) {
    ImVec2 curPos = ImGui::GetWindowPos();
    ImVec2 curSize = ImGui::GetWindowSize();
    float pL = curPos.x, pT = curPos.y;
    float pR = curPos.x + curSize.x, pB = curPos.y + curSize.y;

    // 当前图片屏幕矩形
    float cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
    float cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
    float halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
    float halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
    if (g_viewer.isRotated90())
      std::swap(halfW, halfH);
    float imgL = cx - halfW, imgT = cy - halfH;
    float imgR = cx + halfW, imgB = cy + halfH;

    // 检测用户是否正在拖拽本面板
    bool isMovingThis = false;
    {
      ImGuiWindow *win = ImGui::GetCurrentWindowRead();
      if (win && GImGui->MovingWindow == win)
        isMovingThis = true;
    }

    // 辅助: 根据吸附类型计算目标X
    auto targetXForSnap = [&](int snap) -> float {
      switch (snap) {
      case 1:
        return imgR; // panelL→imgR
      case 2:
        return imgL - curSize.x; // panelR→imgL
      case 3:
        return imgL; // panelL→imgL
      case 4:
        return imgR - curSize.x; // panelR→imgR
      default:
        return curPos.x;
      }
    };
    // 辅助: 根据吸附类型计算目标Y
    auto targetYForSnap = [&](int snap) -> float {
      switch (snap) {
      case 1:
        return imgB; // panelT→imgB
      case 2:
        return imgT - curSize.y; // panelB→imgT
      case 3:
        return imgT; // panelT→imgT
      case 4:
        return imgB - curSize.y; // panelB→imgB
      default:
        return curPos.y;
      }
    };

    if (isMovingThis) {
      // ── 用户拖拽面板: 图片跟随移动 (维持面板与图片的相对位置关系) ──
      // ImGui 拖拽窗口时 MouseDelta 即为面板移动量，图片施加相同位移
      {
        float dx = ImGui::GetIO().MouseDelta.x;
        float dy = ImGui::GetIO().MouseDelta.y;
        if (dx != 0.0f || dy != 0.0f) {
          g_viewer.offsetX += dx;
          g_viewer.offsetY += dy;
          g_viewer.needsUpdate = true;
        }
      }

      // 拖拽后重新读取图片矩形 (offsetX/Y 已变化)
      cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
      cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
      halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
      halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
      if (g_viewer.isRotated90())
        std::swap(halfW, halfH);
      imgL = cx - halfW; imgT = cy - halfH;
      imgR = cx + halfW; imgB = cy + halfH;
      // 面板当前位置也需更新 (ImGui已在内部移动了窗口)
      curPos = ImGui::GetWindowPos();
      pL = curPos.x; pT = curPos.y;
      pR = curPos.x + curSize.x; pB = curPos.y + curSize.y;

      // ── 用户拖拽面板: 检测吸附 ──
      float newX = curPos.x, newY = curPos.y;
      int newSnapX = 0, newSnapY = 0;

      // X轴: 取距离最近的一对边缘吸附
      float bestDX = SNAP_THRESHOLD + 1;
      if (std::abs(pL - imgR) < bestDX) {
        bestDX = std::abs(pL - imgR);
        newX = imgR;
        newSnapX = 1;
      }
      if (std::abs(pR - imgL) < bestDX) {
        bestDX = std::abs(pR - imgL);
        newX = imgL - curSize.x;
        newSnapX = 2;
      }
      if (std::abs(pL - imgL) < bestDX) {
        bestDX = std::abs(pL - imgL);
        newX = imgL;
        newSnapX = 3;
      }
      if (std::abs(pR - imgR) < bestDX) {
        bestDX = std::abs(pR - imgR);
        newX = imgR - curSize.x;
        newSnapX = 4;
      }

      // Y轴: 取距离最近的一对边缘吸附
      float bestDY = SNAP_THRESHOLD + 1;
      if (std::abs(pT - imgB) < bestDY) {
        bestDY = std::abs(pT - imgB);
        newY = imgB;
        newSnapY = 1;
      }
      if (std::abs(pB - imgT) < bestDY) {
        bestDY = std::abs(pB - imgT);
        newY = imgT - curSize.y;
        newSnapY = 2;
      }
      if (std::abs(pT - imgT) < bestDY) {
        bestDY = std::abs(pT - imgT);
        newY = imgT;
        newSnapY = 3;
      }
      if (std::abs(pB - imgB) < bestDY) {
        bestDY = std::abs(pB - imgB);
        newY = imgB - curSize.y;
        newSnapY = 4;
      }

      snapX_ = newSnapX;
      snapY_ = newSnapY;
      if (newSnapX || newSnapY) {
        clampPanelToScreen(newX, newY, curSize.x, curSize.y);
        ImGui::SetWindowPos(ImVec2(newX, newY));
      }
    } else if (snapX_ || snapY_) {
      // ── 面板未被拖拽但已吸附: 跟随图片移动/缩放 ──
      float targetX = targetXForSnap(snapX_);
      float targetY = targetYForSnap(snapY_);
      clampPanelToScreen(targetX, targetY, curSize.x, curSize.y);
      if (std::abs(curPos.x - targetX) > 0.5f ||
          std::abs(curPos.y - targetY) > 0.5f) {
        ImGui::SetWindowPos(ImVec2(targetX, targetY));
      }
      // 更新高度跟踪值（吸附模式下由跟随逻辑管理位置）
      lastWinH_ = curSize.y;
      lastWinBottom_ = targetY + curSize.y;
    }
  }

  // 最终钳制: 任何路径后面板都不得露出窗口外
  {
    ImVec2 p = ImGui::GetWindowPos();
    ImVec2 s = ImGui::GetWindowSize();
    float x = p.x, y = p.y;
    clampPanelToScreen(x, y, s.x, s.y);
    if (std::abs(x - p.x) > 0.5f || std::abs(y - p.y) > 0.5f)
      ImGui::SetWindowPos(ImVec2(x, y));
  }

  // 在End()之前获取面板实际渲染矩形（供 updateWindowHitRegion 使用）
  ImVec2 finalPos = ImGui::GetWindowPos();
  ImVec2 finalSize = ImGui::GetWindowSize();
  panelLeft_ = finalPos.x;
  panelTop_ = finalPos.y;
  panelRight_ = finalPos.x + finalSize.x;
  panelBottom_ = finalPos.y + finalSize.y;
  panelRectValid_ = true;

  ImGui::End();

  // ── #1682/#7949: 固定发射位置十字星图标 — 全部固定位置slot同时显示 ──
  // (面板关闭时renderUI早退, 不走这里)
  if (isEmitIconVisible()) {
    const auto &vecMap = g_overlay.imageParticles;
    auto it = vecMap.find(g_overlay.currentImage);
    int slotCount = (it == vecMap.end()) ? 0 : (int)it->second.size();
    int count = (std::max)(slotCount, currentSlot_ + 1);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    float hovX = 0, hovY = 0;
    bool hasHover = false;
    int hoverSlot = emitIconHitAll(ImGui::GetIO().MousePos.x,
                                   ImGui::GetIO().MousePos.y);
    for (int si = 0; si < count; si++) {
      float ix, iy, irad;
      if (!emitIconScreenPosRad(si, ix, iy, irad))
        continue;
      const bool isCur = (si == currentSlot_);
      const float arm = 12.0f;  // 线段外端距中心
      const float gap = 3.0f;   // 内端距中心 (四条短线互不相接)
      // #1696追加: 十字星统一橙色黑边 — 选中/非选中不变色,
      // 只在鼠标交互(hover/拖拽)时变白色
      ImU32 col = ImGui::GetColorU32(ImVec4(1.00f, 0.55f, 0.10f, 0.95f)); // 橙
      ImU32 colBg = ImGui::GetColorU32(ImVec4(0.00f, 0.00f, 0.00f, 0.85f)); // 黑边
      if ((si == hoverSlot) || (emitIconDragging_ && isCur))
        col = ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 1.0f)); // 交互中白
      // #1696: 半径圆圈 — 半透明橙色, 只在粒子选中(当前slot)时显示
      if (irad > 2.0f && isCur) {
        ImU32 colC = ImGui::GetColorU32(ImVec4(1.00f, 0.55f, 0.10f, 0.45f));
        dl->AddCircle(ImVec2(ix, iy), irad, colC, 48, 2.0f);
      }
      // #1696追加: 四条独立短线 (上下左右), 中心留gap不相接 —
      // 精细准星样式而非两根交差棍; 背景描边(黑)+主色线保证任意底图可见
      auto line = [&](float x1, float y1, float x2, float y2) {
        dl->AddLine(ImVec2(x1, y1), ImVec2(x2, y2), colBg, 5.0f);
        dl->AddLine(ImVec2(x1, y1), ImVec2(x2, y2), col, 2.5f);
      };
      line(ix - arm, iy, ix - gap, iy);   // 左短线: (-arm..-gap)
      line(ix + gap, iy, ix + arm, iy);   // 右短线: (+gap..+arm)
      line(ix, iy - arm, ix, iy - gap);   // 上短线
      line(ix, iy + gap, ix, iy + arm);   // 下短线
      // 悬停/拖拽提示光圈 (小半径无圆圈时的辅助反馈)
      if (si == hoverSlot || (emitIconDragging_ && isCur)) {
        if (irad <= 16.0f) // 有大半径圈时不重复画小光圈
          dl->AddCircle(ImVec2(ix, iy), 16.0f, col, 24, 1.5f);
        hasHover = true;
        hovX = ix;
        hovY = iy;
      }
    }
    (void)hasHover; (void)hovX; (void)hovY;
  }
}

bool initParticleUI(int screenW, int screenH) {
  if (g_particleUI)
    return true;
  g_particleUI = new ParticleUI();
  if (!g_particleUI->init(screenW, screenH)) {
    delete g_particleUI;
    g_particleUI = nullptr;
    return false;
  }
  // Load custom presets from config
  if (!g_config.particleCustomPresets.empty()) {
    try {
      auto root = nlohmann::json::parse(g_config.particleCustomPresets);
      if (root.is_array()) {
        std::vector<CustomPreset> presets;
        for (const auto &p : root) {
          CustomPreset cp;
          cp.name = p.value("name", _(u8"未命名"));
          cp.settings.active = p.value("active", false);
          cp.settings.preset =
              (int)PresetEffect::CustomPresetBase + (int)presets.size();
          cp.settings.particleCount = p.value("count", 80);
          cp.settings.windStrength = p.value("windStrength", 3.0f);   // #1654: 默认3
          // #1686i: 开发阶段不兼容旧时钟档, 直接读角度0~360°(0=上,顺时针)
          cp.settings.windDirection = p.value("windDirection", 300.0f);
          cp.settings.turbulence = p.value("turbulence", 1.0f);
          cp.settings.scope = p.value("scope", 1);
          cp.settings.selectedType = p.value("selectedType", 0);
          cp.settings.paramTexIdx = p.value("paramTexIdx", 0);
          cp.settings.paramMeshIdx = p.value("paramMeshIdx", 0);
          cp.settings.paramGravity = 9.8f; // 固定常量
          cp.settings.paramWindFactor = p.value("paramWindFactor", 2.0f);
          cp.settings.paramSize = p.value("paramSize", 20.0f);
          cp.settings.paramLife = p.value("paramLife", 10.0f);
          cp.settings.paramEmitRate = p.value("paramEmitRate", 50.0f);
          cp.settings.paramSpeed = p.value("paramSpeed", 1.0f);
          cp.settings.paramHue = p.value("paramHue", 90.0f);
          cp.settings.paramLightness = p.value("paramLightness", 0.5f);
          cp.settings.paramSaturation = p.value("paramSaturation", 1.0f);
          cp.settings.paramAlpha = p.value("paramAlpha", 1.0f);
          cp.settings.paramBounce = p.value("paramBounce", 0.3f);
          cp.settings.vfxA = p.value("vfxA", 0.7f);
          cp.settings.vfxB = p.value("vfxB", 0.6f);
          cp.settings.vfxC = p.value("vfxC", 0.5f);
          cp.settings.vfxD = p.value("vfxD", 0.6f);
          cp.settings.vfxE = p.value("vfxE", 0.0f); // #1686i: 开发阶段不兼容旧时钟档, 直接读角度
          cp.settings.vfxF = p.value("vfxF", 0.0f);
          cp.settings.glowR = p.value("glowR", 0.2196f);
          cp.settings.glowG = p.value("glowG", 0.7412f);
          cp.settings.glowB = p.value("glowB", 0.9725f);
          cp.settings.fwSfxVolume = p.value("fwSfxVolume", 1.0f);
          cp.settings.fwMaxRandomKinds =
              std::clamp(p.value("fwMaxRandomKinds", 3), 1, 10);
          cp.settings.paramMass = p.value("paramMass", 1.0f);
          cp.settings.pixelCollision = p.value("pixelCollision", false);
          cp.settings.breezeScale = p.value("breezeScale", 0.0f);
          cp.settings.airwaveScale = p.value("airwaveScale", 0.0f);
          cp.settings.emitPositionMode = p.value("emitPositionMode", 0);
          cp.settings.emitPosX = p.value("emitPosX", 0.5f);
          cp.settings.emitPosY = p.value("emitPosY", 0.5f);
          cp.settings.emitRadius =
              std::clamp(p.value("emitRadius", 0.0f), 0.0f, 1.0f); // #1696
          presets.push_back(cp);
        }
        g_particleUI->setCustomPresets(presets);
      }
    } catch (...) {
    }
  }
  return true;
}

ParticleSettings ParticleUI::getSettings() const {
  // #1762R20: 值初始化{}压栈残留padding — 5个bool后各3字节padding为栈
  // 垃圾(实测每帧变化); 比较已改operator==(padding免疫, 见下自动持久化块),
  // 此处零初始化为防御性加固(防未来memcmp复用复发每帧写盘)
  ParticleSettings s{};
  s.active = active_;
  s.preset = currentPreset_;
  s.particleCount = particleCount_;
  s.windStrength = windStrength_;
  s.windDirection = windDirection_;
  s.turbulence = turbulence_;
  s.scope = (int)scope_;
  // 单粒子类型详细参数
  s.selectedType = selectedType_;
  s.paramTexIdx = paramTexIdx_;
  s.paramMeshIdx = paramMeshIdx_;
  s.paramGravity = 9.8f; // 固定常量
  s.paramWindFactor = paramWindFactor_;
  s.paramSize = paramSize_;
  s.paramLife = paramLife_;
  s.paramEmitRate = paramEmitRate_;
  s.paramSpeed = paramSpeed_;
  s.paramHue = paramHue_;
  s.paramLightness = paramLightness_;
  s.paramSaturation = paramSaturation_;
  s.paramAlpha = paramAlpha_;
  s.paramBounce = paramBounce_;
  s.paramMass = paramMass_;
  s.pixelCollision = pixelCollision_;
  s.breezeScale = breezeScale_;
  s.airwaveScale = airwaveScale_;
  s.emitPositionMode = emitPositionMode_;
  s.emitPosX = emitPosX_;
  s.emitPosY = emitPosY_;
  s.emitRadius = emitRadius_; // #1696
  s.vfxA = vfxA_;
  s.vfxB = vfxB_;
  s.vfxC = vfxC_;
  s.vfxD = vfxD_;
  s.vfxE = vfxE_;
  s.vfxF = vfxF_;
  s.glowR = glowR_;
  s.glowG = glowG_;
  s.glowB = glowB_;
  s.fwSfxVolume = fwSfxVolume_;
  s.fwMaxRandomKinds = fwMaxRandomKinds_;
  s.viewAngle = viewAngle_;
  // v38: 自定义颜色开关
  s.useCustomColor = useCustomColor_;
  // v37: 各向异性
  s.anisoMode = anisoMode_;
  s.anisoR = anisoR_;
  s.anisoG = anisoG_;
  s.anisoB = anisoB_;
  s.anisoStrength = anisoStrength_;
  s.normalMapEnabled = normalMapEnabled_;
  s.normalStrength = normalStrength_;
  // v40: 方向光照 (per-emitter)
  s.lightDirRoll = lightDirRoll_;
  s.lightDirPitch = lightDirPitch_;
  s.lightDirStr = lightDirStr_;
  s.envAmbientCoef = envAmbientCoef_;
  s.stardustEnabled = stardustEnabled_;
  return s;
}

void ParticleUI::setMembersFromSettings(const ParticleSettings &s) {
  particleCount_ = s.particleCount;
  windStrength_ = s.windStrength;
  windDirection_ = s.windDirection;
  turbulence_ = s.turbulence;
  scope_ = (Scope)s.scope;
  // 旧独立水花 → 全图水波
  selectedType_ = (s.selectedType == (int)ParticleType::Splash)
                      ? (int)ParticleType::Ripple
                      : s.selectedType;
  paramTexIdx_ = s.paramTexIdx;
  paramMeshIdx_ = s.paramMeshIdx;
  paramGravity_ = 9.8f; // 固定常量
  paramWindFactor_ = s.paramWindFactor;
  paramSize_ = s.paramSize;
  // 烟花「大小」已改为寿命系数 0~3; 旧存档弹体上限(>3)回落默认1
  if (selectedType_ == (int)ParticleType::Firework &&
      (paramSize_ < 0.0f || paramSize_ > 3.0f))
    paramSize_ = 1.0f;
  paramLife_ = s.paramLife;
  paramEmitRate_ = s.paramEmitRate;
  paramSpeed_ = s.paramSpeed;
  paramHue_ = s.paramHue;
  paramLightness_ = s.paramLightness;
  paramSaturation_ = s.paramSaturation;
  paramAlpha_ = s.paramAlpha;
  paramBounce_ = s.paramBounce;
  paramMass_ = s.paramMass;
  pixelCollision_ = s.pixelCollision;
  breezeScale_ = s.breezeScale;
  airwaveScale_ = s.airwaveScale;
  emitPositionMode_ = s.emitPositionMode;
  emitPosX_ = s.emitPosX;
  emitPosY_ = s.emitPosY;
  emitRadius_ = std::clamp(s.emitRadius, 0.0f, 1.0f); // #1696
  vfxA_ = s.vfxA;
  vfxB_ = s.vfxB;
  vfxC_ = s.vfxC;
  vfxD_ = s.vfxD;
  vfxE_ = s.vfxE; // #1686i: 开发阶段不兼容旧时钟档, 直接读角度0~360°
  vfxF_ = s.vfxF;
  glowR_ = s.glowR;
  glowG_ = s.glowG;
  glowB_ = s.glowB;
  fwSfxVolume_ = std::clamp(s.fwSfxVolume, 0.0f, 1.0f);
  fwMaxRandomKinds_ = std::clamp(s.fwMaxRandomKinds, 1, 10);
  viewAngle_ = s.viewAngle;
  // v44: 加载设置后同步 mouseAttract_ ← vfxC_ (修复: 鼠标吸引参数无效果)
  mouseAttract_ = vfxC_;
  // v38: 自定义颜色开关
  useCustomColor_ = s.useCustomColor;
  // v37: 各向异性
  anisoMode_ = s.anisoMode;
  anisoR_ = s.anisoR;
  anisoG_ = s.anisoG;
  anisoB_ = s.anisoB;
  anisoStrength_ = s.anisoStrength;
  normalMapEnabled_ = s.normalMapEnabled;
  normalStrength_ = s.normalStrength;
  // v40: 方向光照 (per-emitter)
  lightDirRoll_ = s.lightDirRoll;
  lightDirPitch_ = s.lightDirPitch;
  lightDirStr_ = s.lightDirStr;
  envAmbientCoef_ = s.envAmbientCoef;
  stardustEnabled_ = s.stardustEnabled;
  if (s.selectedType == (int)ParticleType::Lightning && s.glowR == 0.2196f &&
      s.glowG == 0.7412f && s.glowB == 0.9725f && s.vfxE > 1.0f) {
    float gh = std::fmod(s.vfxE, 360.0f);
    float gs = 0.75f, gl = 0.58f;
    float h01 = gh / 360.0f;
    float C = (1.0f - fabsf(2.0f * gl - 1.0f)) * gs;
    float X = C * (1.0f - fabsf(fmodf(h01 * 6.0f, 2.0f) - 1.0f));
    float M = gl - C * 0.5f;
    if (h01 < 1.0f / 6.0f) {
      glowR_ = C + M;
      glowG_ = X + M;
      glowB_ = M;
    } else if (h01 < 2.0f / 6.0f) {
      glowR_ = X + M;
      glowG_ = C + M;
      glowB_ = M;
    } else if (h01 < 3.0f / 6.0f) {
      glowR_ = M;
      glowG_ = C + M;
      glowB_ = X + M;
    } else if (h01 < 4.0f / 6.0f) {
      glowR_ = M;
      glowG_ = X + M;
      glowB_ = C + M;
    } else if (h01 < 5.0f / 6.0f) {
      glowR_ = X + M;
      glowG_ = M;
      glowB_ = C + M;
    } else {
      glowR_ = C + M;
      glowG_ = M;
      glowB_ = X + M;
    }
  }
}

void ParticleUI::applyEmitterPose(const ParticleSettings &s,
                                  EmitterConfig &e) const {
  // 发射器位置基于 emitPositionMode + 当前 scope (图片世界坐标)
  // 0=全图, 1=顶部, 2=底部, 3=逆风侧, 4=固定位置
  float sw = scopeW_, sh = scopeH_;
  float ox = scopeOffX_, oy = scopeOffY_;
  // 火/蒸汽/烟雾: ImageArea 裁到图片, 外侧条带完全不可见 → 顶部/底部锚在内侧
  const int t = s.selectedType;
  const bool isBird = (t == (int)ParticleType::Bird);
  const bool volInside =
      (t == (int)ParticleType::Fire || t == (int)ParticleType::Steam ||
       t == (int)ParticleType::Smoke);
  // #1726 火星流星(sv8): ImageArea外完全不可见 + 流星高速短命(1~2s)没有
  // "图外生成再落入"的富余 — 顶部/底部/逆风侧发射域必须锚在图片内侧
  // (与火/蒸汽/烟雾同策略), 否则流星在图外烧尽=完全不显示
  const bool meteorInside =
      (t == (int)ParticleType::Spark && s.paramTexIdx == 9);
  // #1776(风主#8343): Snow槽位=鱼群专属(#1699雪花槽位已全面鱼群化) —
  // 顶部/底部发射域与飞鸟同款(图内上/下1/3, 旧图外出生+游动域=图外=鱼不显示)
  const bool isFish = (t == (int)ParticleType::Snow);
  e.emitPositionMode = s.emitPositionMode;
  // #1699R6: 视角 per-emitter (风主#8039"调一个粒子视角所有粒子都变"修复) —
  // 每个slot的视角滑条只写本slot发射器, VS/排序CS按粒子归属emitter读取
  e.viewAngle = s.viewAngle;
  // 逆风侧发射域扩展: 风力把粒子吹向顺风侧, 导致逆风侧粒子稀少。
  // 在逆风方向延伸发射域(图外), 使粒子从逆风侧图外生成再被风吹入画面。
  // #7843: 无随机风向 → 所有方向(0≡12=上)都参与逆风扩展。
  // 扩展量 ∝ 风感度: wf=0 不扩展, wf=15(满) 扩展 0.30
  float upShiftX = 0.0f, upShiftY = 0.0f; // 中心偏移 (向逆风方向)
  float upSizeX = 0.0f, upSizeY = 0.0f;   // 尺寸增加
  if (!volInside && !meteorInside) { // #1726: 流星发射域恒锚图片内, 禁图外扩展
    float wf = std::clamp(s.paramWindFactor, 0.0f, 15.0f);
    if (wf > 0.01f) {
      float windRad = s.windDirection * 3.14159265f / 180.0f;
      float wdx = sinf(windRad), wdy = cosf(windRad);
      // wf 范围 0~15, 归一化到 0~1, 扩展系数 0.30×(wf/15)
      float f = 0.30f * (wf / 15.0f);
      // shift = -windDir * dim * f * 0.5: 向逆风方向偏移半个扩展量
      upShiftX = -wdx * sw * f * 0.5f;
      upShiftY = -wdy * sh * f * 0.5f;
      // size += |windDir| * dim * f: 总尺寸增加扩展量
      upSizeX = fabsf(wdx) * sw * f;
      upSizeY = fabsf(wdy) * sh * f;
    }
  }
  // per-emitter 面板风 (#1655): slot各自的风力×风向/湍流写入emitter
  // (每帧由 syncAllEmitterTransforms→本函数刷新, 面板实时修改立即生效)
  // #1686g: 风向=浮点角度0~360°, 12/0点(上)起顺时针连续; 向量=(sinθ,cosθ):
  // 0/360=上, 90=右, 180=下, 270=左 (12≡0都是向上)
  {
    float windRad = s.windDirection * 3.14159265f / 180.0f;
    e.windBaseX = sinf(windRad) * s.windStrength;
    e.windBaseY = cosf(windRad) * s.windStrength;
    e.windTurbulence = s.turbulence;
  }
  switch (s.emitPositionMode) {
  case 0: // 全图 — X/Y 双向逆风扩展
    e.posX = ox + upShiftX;
    e.posY = oy + upShiftY;
    e.posZ = 0;
    e.sizeX = sw * 0.8f + upSizeX;
    e.sizeY = sh * 0.8f + upSizeY;
    e.sizeZ = 200;
    break;
  case 1: { // 顶部 — X 方向逆风扩展 (Y 已在顶部边缘)
    if (isBird || isFish) {
      // 飞鸟/鱼群顶部: 发射+活动都限制在图片上部 1/3 (图内, 不从图外落入)
      // #1776(风主#8343): 鱼群与飞鸟同款 — 旧图外出生+CS游动域=发射盒=图外
      // → 鱼永远在图外不显示
      e.posX = ox;
      e.posY = oy + sh / 3.0f;
      e.posZ = 0;
      e.sizeX = sw;
      e.sizeY = sh / 3.0f;
      e.sizeZ = 200;
      break;
    }
    e.posX = ox + upShiftX;
    e.posZ = 0;
    e.sizeX = sw + upSizeX;
    e.sizeZ = 200;
    if (volInside || meteorInside) {
      // 内侧顶带: 整条发射域在图片内 (再内收一点给大团体积留边)
      // #1726: 流星同此 — 顶部模式下从图片内顶带划落 (图外不可见)
      float bandH = sh * 0.18f;
      float inset = bandH * 0.5f + sh * 0.04f;
      e.posY = oy + sh * 0.5f - inset;
      e.sizeY = bandH;
    } else {
      // 落叶/雨雪等: 仍可在图外缘生成再落入画面
      e.posY = oy + sh * 0.5f + sh * 0.15f;
      e.sizeY = sh * 0.15f;
    }
    break;
  }
  case 2: { // 底部 — X 方向逆风扩展 (Y 已在底部边缘)
    if (isBird || isFish) {
      // 飞鸟/鱼群底部: 发射+活动都限制在图片下部 1/3 (#1776 风主#8343 鱼群同鸟)
      e.posX = ox;
      e.posY = oy - sh / 3.0f;
      e.posZ = 0;
      e.sizeX = sw;
      e.sizeY = sh / 3.0f;
      e.sizeZ = 200;
      break;
    }
    e.posX = ox + upShiftX;
    e.posZ = 0;
    e.sizeX = sw + upSizeX;
    e.sizeZ = 200;
    if (volInside || meteorInside) {
      float bandH = sh * 0.18f;
      float inset = bandH * 0.5f + sh * 0.04f;
      e.posY = oy - sh * 0.5f + inset;
      e.sizeY = bandH;
    } else {
      e.posY = oy - sh * 0.5f - sh * 0.15f;
      e.sizeY = sh * 0.15f;
    }
    break;
  }
  case 3: { // 逆风侧
    if (isBird) {
      // 飞鸟逆风侧: 从水平逆风边进入, 横向穿越图片 (不掉头, 出图销毁)
      // 飞行方向取风向的水平分量; 接近垂直风时默认向右
      // #1686g: θ=0~360°(0=上,90=右); 水平分量=sinθ
      float windRad = s.windDirection * 3.14159265f / 180.0f;
      float wdx = sinf(windRad);
      float flyX = (fabsf(wdx) > 0.2f) ? ((wdx > 0.0f) ? 1.0f : -1.0f) : 1.0f;
      e.dirX = flyX;
      e.dirY = 0.0f;
      e.dirZ = 0.0f;
      float band = sw * 0.10f;
      // #1749R9(风主): 出生在图片外部 — 盒心=入口边外侧(图外), 鸟从图外飞入。
      // ⚠勿用dirY传图片半宽: CPU侧(L1183)对dirCone.xyz归一化会污染方向向量
      // →dirX≈0.001<0.01判定失效→风向-x时crossDirXB错为+1=鸟朝图外飞不显示!
      // CS侧oob改由出生盒几何反推半宽: halfW=|posShape.x|-sizeDir.x/2
      e.posX = ox - flyX * (sw * 0.5f + band * 0.5f);
      e.posY = oy + sh * 0.33f;
      e.posZ = 0;
      e.dirY = 0.0f;
      e.sizeX = band;
      e.sizeY = sh * 0.30f;
      e.sizeZ = 200;
      break;
    }
    if (isFish) {
      // #1776(风主#8343): 鱼群逆风侧 — 逆着水波风向穿过水面mask (旧: 水平横穿
      // 图片)。风向来源=水波slot的windDirection(无水波slot回退本slot滑条)。
      // dirCone.xy=逆风2D单位向量 → cs_emit出生初速 + cs_physics恒向目标/wrap
      // 全沿此方向; 出生盒=图外逆风侧条带(垂直于行进向覆盖全图投影)。
      float effWind = (rippleWindDirDeg_ >= 0.0f) ? rippleWindDirDeg_
                                                  : s.windDirection;
      float windRad3 = effWind * 3.14159265f / 180.0f;
      float wdx3 = sinf(windRad3), wdy3 = cosf(windRad3);
      float lenW3 = sqrtf(wdx3 * wdx3 + wdy3 * wdy3);
      float axX = (lenW3 > 1e-4f) ? -wdx3 / lenW3 : 1.0f;   // 逆风单位向量
      float axY = (lenW3 > 1e-4f) ? -wdy3 / lenW3 : 0.0f;
      e.dirX = axX;
      e.dirY = axY;
      e.dirZ = 0.0f;
      float band3 = (std::max)(sw, sh) * 0.12f;
      float halfDiag3 = sqrtf(sw * sw + sh * sh) * 0.5f;
      e.posX = ox - axX * (halfDiag3 + band3 * 0.5f);
      e.posY = oy - axY * (halfDiag3 + band3 * 0.5f);
      e.sizeX = halfDiag3 * 2.0f;   // 轴对齐盒覆盖行进垂直向的全图投影
      e.sizeY = halfDiag3 * 2.0f;
      e.sizeZ = 200;
      break;
    }
    // #1686g: θ=0~360°顺时针(0=上); 向量=(sinθ,cosθ)
    float windRad = s.windDirection * 3.14159265f / 180.0f;
    float wdx = sinf(windRad), wdy = cosf(windRad);
    if (volInside || meteorInside) {
      // 内侧逆风带, 避免 ImageArea 外不可见
      // #1726: 流星同此 + dirX记录进场水平方向(向顺风侧) —
      // 流星随机左右划入时50%当场出图, 必须沿进场方向横穿
      e.posX = ox - wdx * (sw * 0.5f - sw * 0.12f);
      e.posY = oy - wdy * (sh * 0.5f - sh * 0.12f);
      e.sizeX = sw * 0.22f;
      e.sizeY = sh * 0.70f;
      if (meteorInside) {
        e.dirX = (fabsf(wdx) > 0.2f) ? ((wdx > 0.0f) ? 1.0f : -1.0f) : 1.0f;
        e.dirY = 0.0f;
        e.dirZ = 0.0f;
      }
    } else {
      e.posX = ox - wdx * (sw * 0.5f + sw * 0.15f);
      e.posY = oy - wdy * (sh * 0.5f + sh * 0.15f);
      e.sizeX = sw * 0.2f;
      e.sizeY = sh * 0.8f;
    }
    e.posZ = 0;
    e.sizeZ = 200;
    break;
  }
  case 4: { // 固定位置
    e.posX = ox + (s.emitPosX - 0.5f) * sw;
    // #1682: emitPosY=1=屏幕上方 → 世界Y+向上 → (emitPosY-0.5)
    // (旧公式(0.5-emitPosY)与Y轴相反, 导致固定位置上下镜像)
    e.posY = oy + (s.emitPosY - 0.5f) * sh;
    e.posZ = 0;
    int st = s.selectedType;
    // #1696: 半径>0 → 出生圆盘/飞鸟昆虫活动范围 = 位置+半径 (允许图外)
    // 半径归一化0~1对应图片长/宽中较大者: R = radius * max(sw, sh)
    float emitR = std::clamp(s.emitRadius, 0.0f, 1.0f) * (std::max)(sw, sh);
    if (emitR > 0.5f) {
      e.shape = EmitterShape::DiskXY;
      e.sizeX = emitR;
      e.sizeY = emitR;
      e.sizeZ = 40.0f;
    } else if (st == (int)ParticleType::Snow) {
      // #1778R5(风主#8346-3): 鱼固定位置半径0 → 出生点=(x,y)单点 + 活动范围
      // 全图。size哨兵0: cs_emit圆盘公式退化单点; cs_physics域钳
      // (max(esz)>0.5门控)不覆盖bounds=全局域, 圆形钳r>0.5不生效=全图。
      e.shape = EmitterShape::Box;
      e.sizeX = 0.0f;
      e.sizeY = 0.0f;
      e.sizeZ = 0.0f;
    } else if (st == (int)ParticleType::Fire) {
      float wf = std::clamp(s.paramWindFactor, 0.0f, 1.0f);
      float sep = 4.0f * (1.0f + 2.0f * wf); // 0→4, 1→12
      e.sizeX = sep;
      e.sizeY = sep;
      e.sizeZ = 24.0f;
    } else if (st == (int)ParticleType::Smoke) {
      // v58: 烟雾固定位置 — 随机范围=粒子大小的25% (粒子从近似同一点升起)
      float spread = s.paramSize * 0.25f;
      e.sizeX = spread;
      e.sizeY = spread;
      e.sizeZ = spread;
    } else if (st == (int)ParticleType::Lightning ||
               st == (int)ParticleType::Firework) {
      e.sizeX = 4.0f;
      e.sizeY = 4.0f;
      e.sizeZ = 8.0f;
    } else {
      e.sizeX = sw * 0.1f;
      e.sizeY = sh * 0.1f;
      e.sizeZ = 100;
    }
    break;
  }
  default:
    e.posX = ox;
    e.posY = oy;
    e.posZ = 0;
    e.sizeX = sw * 0.8f;
    e.sizeY = sh * 0.2f;
    e.sizeZ = 200;
    break;
  }
}

void ParticleUI::syncAllEmitterTransforms() {
  // 图片拖动/缩放后: 粒子靠 viewDelta 跟随, 但发射器若停在旧世界坐标,
  // 新粒子会在图外生成并被边界立刻回收 → 短寿命的第2+配置表现为"停发"
  if (!g_particleSystem)
    return;
  // 只刷新 scope 供 applyEmitterPose 使用。禁止调用 setupEnvironment():
  // 它会重写 windBase, 抹掉 updateAndRender 叠加的微风/声浪 (根因自 966d15a)。
  // #1778-R6(Z6a): 读imageParticles且跑在粒子GL线程(updateAndRender) → 互斥
  std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
  scopeW_ = (float)screenW_;
  scopeH_ = (float)screenH_;
  scopeOffX_ = 0.0f;
  scopeOffY_ = 0.0f;

  extern OverlayState g_overlay;
  auto it = g_overlay.imageParticles.find(g_overlay.currentImage);
  const std::vector<ParticleSettings> *list = nullptr;
  if (it != g_overlay.imageParticles.end() && !it->second.empty())
    list = &it->second;
  else if (!lastAppliedSettings_.empty())
    list = &lastAppliedSettings_;

  if (list) {
    // #1776(风主#8343): 扫描当前图的水波slot风向 — 鱼群逆风侧发射方向来源
    rippleWindDirDeg_ = -1.0f;
    for (const auto &ps : *list) {
      if (!ps.active)
        continue;
      if (ps.selectedType == (int)ParticleType::Ripple ||
          ps.selectedType == (int)ParticleType::Splash) {
        rippleWindDirDeg_ = ps.windDirection;
        break;
      }
    }
    for (int si = 0; si < (int)list->size(); si++) {
      if (!(*list)[si].active)
        continue;
      if (si >= (int)slotEmitterGroups_.size())
        continue;
      ParticleSettings s = (*list)[si];
      // 当前编辑slot用面板实时值 (可能尚未写回 imageParticles)
      if (si == currentSlot_)
        s = getSettings();
      for (int id : slotEmitterGroups_[si]) {
        if (id < 0 || id >= g_particleSystem->getEmitterCount())
          continue;
        EmitterConfig &em = g_particleSystem->getEmitter(id);
        if (em.type >= ParticleType::Count)
          continue;
        applyEmitterPose(s, em);
      }
    }
  } else if (!emitterIds_.empty()) {
    ParticleSettings s = getSettings();
    for (int id : emitterIds_) {
      if (id < 0 || id >= g_particleSystem->getEmitterCount())
        continue;
      EmitterConfig &em = g_particleSystem->getEmitter(id);
      if (em.type >= ParticleType::Count)
        continue;
      applyEmitterPose(s, em);
    }
  }
}

void ParticleUI::createCustomEmitter(const ParticleSettings &s,
                                     std::vector<int> &outIds) {
  if (!g_particleSystem)
    return;
  // 旧独立水花 → 全图水波
  int selType = (s.selectedType == (int)ParticleType::Splash)
                    ? (int)ParticleType::Ripple
                    : s.selectedType;
  // 按需生成贴图
  if (g_particleTextures) {
    switch ((ParticleType)selType) {
    case ParticleType::Leaf:
      g_particleTextures->ensureSlots(TEX_LEAF_BASE, TEX_LEAF_COUNT);
      break;
    case ParticleType::Petal:
      g_particleTextures->ensureSlots(TEX_PETAL_BASE, TEX_PETAL_COUNT);
      break;
    case ParticleType::Dandelion:
      g_particleTextures->ensureSlots(TEX_DAND_BASE, 10);
      break;
    case ParticleType::Paper:
      g_particleTextures->ensureSlots(TEX_PAPER_BASE, 10);
      break;
    case ParticleType::Spark:
      g_particleTextures->ensureSlots(TEX_SPARK_BASE, 10); // #7913 火星开放10种模型
      break;
    case ParticleType::Bird:
      g_particleTextures->ensureSlots(TEX_FLY_BASE, TEX_FLY_COUNT);
      break;
    case ParticleType::Snow:
      g_particleTextures->ensureSlots(TEX_SNOW_BASE, 10);
      break;
    case ParticleType::Rain:
      g_particleTextures->ensureSlots(TEX_RAIN_BASE, 1);
      break;
    case ParticleType::Hail:
      g_particleTextures->ensureSlots(TEX_HAIL_BASE, 10); // #1699 雪雹陨10变体
      break;
    case ParticleType::Lightning:
      g_particleTextures->ensureSlots(TEX_LIGHT_BASE, 10);
      break;
    case ParticleType::Fire:
      g_particleTextures->ensureSlots(TEX_FIRE_BASE, 10);
      break;
    case ParticleType::Steam:
      g_particleTextures->ensureSlots(TEX_STEAM_BASE, 10);
      break;
    case ParticleType::Smoke:
      g_particleTextures->ensureSlots(TEX_SMOKE_BASE, 10);
      break;
    case ParticleType::Firework:
      g_particleTextures->ensureSlots(TEX_FW_BASE, 10);
      break;
    case ParticleType::Ripple:
      g_particleTextures->ensureSlots(TEX_RAIN_BASE, 1);
      break;
    case ParticleType::Insect:
      g_particleTextures->ensureSlots(TEX_INSECT_BASE, TEX_INSECT_COUNT);
      g_particleTextures->ensureSlots(TEX_WING_PNG_BASE, TEX_WING_PNG_COUNT);
      // #1599/#7658: 异步请求perlin (防首次cache缺失卡3秒, 见applyTypeDefaults同款注释)
      g_particleTextures->requestPerlinNormalTexAsync();
      break;
    }
  }
  EmitterConfig e;
  e.type = (ParticleType)selType;
  e.shape = EmitterShape::Box;
  applyEmitterPose(s, e);
  e.emitRate = std::max(s.paramEmitRate, 1.0f);
  e.maxParticles = std::max(s.particleCount, 1);
  // 方向: Fire/Steam/Smoke向上, Firework升空窄锥, 其余向下
  if (selType == 13) {
    e.dirX = 0;
    e.dirY = 1;
    e.dirZ = 0;
    e.coneAngle = 14.0f; // 升空弹窄锥; 爆发由物理径向冲量完成
  } else {
    e.dirY = (selType >= 10 && selType <= 12) ? 1.0f : -1.0f;
  }
  e.colorHue = s.paramHue;
  e.colorLightness = s.paramLightness;
  e.colorSaturation = s.paramSaturation;
  e.colorAlpha = s.paramAlpha;
  e.textureIndex = (s.paramTexIdx == 0) ? -1 : s.paramTexIdx - 1;
  // v41: 关闭自定义颜色或随机模型 → hue=-1 → 使用贴图自带颜色
  // 昆虫锁定变体 + INI colorEnabled=true: 强制自定义色(变体经典色/用户色),
  // 与 renderUI/applyCustomParamsToEmitters 面板路径统一 (单一来源语义)
  bool insectForceColor = false;
  float iHue = 0.f, iSat = 0.f, iLit = 0.f;
  if (selType == 16 && e.textureIndex >= 0) {
    const auto& ic = InsectConfigManager::instance().get(e.textureIndex);
    if (ic.colorEnabled) {
      insectForceColor = true;
      if (!s.useCustomColor) {
        iHue = ic.colorHue; iSat = ic.colorSat; iLit = ic.colorLit;
      }
    }
  }
  if (!insectForceColor && (e.textureIndex < 0 || !s.useCustomColor)) {
    e.colorHue = -1.0f;
    e.colorSaturation = -1.0f;
    e.colorLightness = -1.0f;
  } else if (insectForceColor && !s.useCustomColor) {
    e.colorHue = iHue;
    e.colorSaturation = iSat;
    e.colorLightness = iLit;
  }
  e.windFactorOverride = s.paramWindFactor;
  e.sizeOverride = s.paramSize;
  e.vfxA = s.vfxA;
  e.vfxB = s.vfxB;
  e.vfxC = s.vfxC;
  e.vfxD = s.vfxD;
  e.vfxE = s.vfxE;
  e.vfxF = s.vfxF;
  e.glowR = s.glowR;
  e.glowG = s.glowG;
  e.glowB = s.glowB;
  e.sfxVolume = std::clamp(s.fwSfxVolume, 0.0f, 1.0f);
  e.fwMaxRandomKinds = std::clamp(s.fwMaxRandomKinds, 1, 10);
  // 各向异性/法线贴图 (per-emitter)
  e.anisoR = (s.anisoMode >= 1) ? s.anisoR : 0.0f;
  e.anisoG = (s.anisoMode >= 1) ? s.anisoG : 0.0f;
  e.anisoB = (s.anisoMode >= 1) ? s.anisoB : 0.0f;
  e.anisoStrength = (s.anisoMode >= 1) ? s.anisoStrength : 0.0f;
  e.normalMapEnabled = s.normalMapEnabled;
  e.normalStrength = s.normalStrength;
  // 方向光照/环境光/风力叠加系数 (per-emitter, 从ParticleSettings写入)
  e.lightDirRoll = s.lightDirRoll;
  e.lightDirPitch = s.lightDirPitch;
  e.lightDirStr = s.lightDirStr;
  e.envAmbientCoef = s.envAmbientCoef;
  e.breezeScale = s.breezeScale;
  e.airwaveScale = s.airwaveScale;
  e.pixelCollision = s.pixelCollision;
  e.stardustEnabled = s.stardustEnabled;
  e.lifeOverride = s.paramLife;
  e.speedOverride = s.paramSpeed;
  e.massOverride = s.paramMass;
  // 体积天气硬上限: 防冲镜遮蔽/掉帧
  {
    int t = selType;
    // 体积天气 (不含雪花 billboard / 冰雹实体 mesh)
    bool vol = ((t >= 7 && t <= 12) && t != 8) || t == 15;
    if (vol) {
      e.dirZ = 0.0f; // 禁止默认冲镜头
      if (t == 11 || t == 12) {
        // 烟/雾: 大小跟面板滑条走 (禁强制320~520把滑条锁死)
        e.maxParticles = std::min(e.maxParticles, 24);
        e.emitRate = std::min(e.emitRate, 30.0f); // #1726: 0~30
        if (e.sizeOverride < 0.0f)
          e.sizeOverride = 300.0f;
        e.sizeOverride = std::clamp(e.sizeOverride, 0.0f, 1000.0f);
        if (e.lifeOverride <= 0.0f)
          e.lifeOverride = (t == 11) ? 6.0f : 7.0f;
        // #1670: 寿命钳制与UI滑条一致(0.3~30); 未设置→类型默认(云雾6/烟雾7)
        // (旧下限2会改写用户保存的0.3~2短寿命)
        e.lifeOverride = std::clamp(e.lifeOverride, 0.3f, 30.0f);
        if (e.massOverride < -900.0f)
          e.massOverride = 0.0f; // 未设置(-999)→质量0缓升; 已设置值不改写
      } else if (t == 7) {
        e.maxParticles = std::min(e.maxParticles, 80);
        e.emitRate = std::min(e.emitRate, 30.0f); // #1726: 0~30
        // #1670: 雨「大小/寿命」由 shader 物理约束兜底 (cs_emit clamp 4~16;
        // life=min(life,2.8)), 加载路径不再重复钳制改写持久化值
        // (旧 min(12)/min(2.5) 会改写用户保存的小雨丝/短寿命值)
      } else if (t == 10) {
        // #1670: 火舌并发数与UI一致(1~5); 旧下限2会改写保存的1
        e.maxParticles = std::clamp(e.maxParticles, 1, 5);
        // #1726: 发射率0~30统一范围 (移除旧下限1, 支持<1小数发射率)
        e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f);
        // #1670: 尊重持久化大小值 — 禁止旧硬钳[40,160]改写用户保存的paramSize
        // (#1666 火焰大小语义已升级: 滑条0~160, 0=极小火舌合法值;
        //  负值=未设置→类型默认sizeBase=30, 上限与UI滑条一致)
        if (e.sizeOverride < 0.0f)
          e.sizeOverride = 30.0f;
        e.sizeOverride = std::clamp(e.sizeOverride, 0.0f, 160.0f);
        // #1674: 寿命 0.3~30; 30(顶格)=无限寿命, 由cs_emit写入1e5(≈27.7h),
        // 随发射器销毁/隐藏由uKillFire脉冲统一清除 (不再min 1.8/3.0硬钳)
        if (e.lifeOverride <= 0.0f)
          e.lifeOverride = 2.0f;
        e.lifeOverride = std::clamp(e.lifeOverride, 0.3f, 30.0f);
        // 质量由面板 paramMass 决定 (默认0: 升腾靠体积特效); 禁强制改写
        // 分离域 ∝ 风感度: 0→4, 1→12
        float wf = std::clamp(s.paramWindFactor, 0.0f, 1.0f);
        float sep = 4.0f * (1.0f + 2.0f * wf);
        e.sizeX = sep;
        e.sizeY = sep;
        e.sizeZ = 24.0f;
        // #1674/#1686i: 喷射方向 vfxE=角度0~360°(0=上,90=右,顺时针) → 发射初速方向
        // 向量=(sinθ,cosθ); θ持久存angVel.w供VS/物理CS维持
        {
          float jetAng = std::clamp(e.vfxE < 0.0f ? 0.0f : e.vfxE, 0.0f, 360.0f);
          float jetRad = jetAng * 3.14159265f / 180.0f;
          e.dirX = sinf(jetRad);
          e.dirY = cosf(jetRad);
        }
      } else if (t == 15) {
        // 全图水波: emitRate=落点/秒, 无 GPU 粒子配额
        e.maxParticles = 1;
        e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f); // #1726: 0~30
        e.massOverride = 0.0f;
        e.shape = EmitterShape::Box; // 全图, 位置无关
      } else if (t == 9) {
        e.maxParticles = std::min(std::max(e.maxParticles, 1), 6);
        e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f); // #1726: 0~30
        // #1670: 闪电大小与UI滑条一致(2~480); 未设置(负)→类型默认100
        // (旧硬钳[60,400]会改写持久化的小/大值)
        if (e.sizeOverride < 0.0f)
          e.sizeOverride = 100.0f;
        e.sizeOverride = std::clamp(e.sizeOverride, 2.0f, 480.0f);
        e.lifeOverride =
            std::min(e.lifeOverride > 0 ? e.lifeOverride : 0.50f, 0.85f);
        // 全图发射勿把域压成 6px 点; 仅固定点模式才收窄
        // #1696: 固定点+半径>0 → 域=半径圆盘, 不再收窄
        if (s.emitPositionMode == 4 &&
            std::clamp(s.emitRadius, 0.0f, 1.0f) <= 0.0f) {
          e.sizeX = std::min(e.sizeX, 6.0f);
          e.sizeY = std::min(e.sizeY, 6.0f);
        }
      } else {
        e.maxParticles = std::min(e.maxParticles, 64);
        e.emitRate = std::min(e.emitRate, 30.0f); // #1726: 0~30
        e.sizeOverride = std::min(e.sizeOverride, 36.0f);
        e.lifeOverride = std::min(e.lifeOverride, 4.0f);
      }
    } else if (t == 8) {
      // #1699 雪雹陨(原冰雹): 质量默认8, 速度滑条驱动终端下落;
      // 陨石变体(hv6-9)发射侧×2.7放大 + VS侧baseMul(雪1.15/冰0.29/陨0.50)二次缩放
      // → 上限放宽到120 保证大陨石/特写场景的体积感
      e.maxParticles = std::clamp(e.maxParticles, 1, 140);
      e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f);
      if (e.sizeOverride <= 0.0f)
        e.sizeOverride = 10.0f;
      e.sizeOverride = std::clamp(e.sizeOverride, 5.0f, 120.0f);
      if (e.speedOverride <= 0.0f)
        e.speedOverride = 1600.0f;
      e.speedOverride = std::clamp(e.speedOverride, 500.0f, 3000.0f);
      if (e.massOverride < -900.0f)
        e.massOverride = 8.0f;
    } else if (t == 13) {
      // 烟花: 配额=并发壳数; 发射率滑条 0~30 (#1726); 大小=爆星寿命系数
      e.maxParticles = std::clamp(e.maxParticles, 1, 120);
      e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f);
      if (e.sizeOverride < 0.0f || e.sizeOverride > 3.0f)
        e.sizeOverride = 1.0f;
      e.sizeOverride = std::clamp(e.sizeOverride, 0.0f, 3.0f);
      if (e.speedOverride <= 0.0f)
        e.speedOverride = 520.0f;
      e.speedOverride = std::clamp(e.speedOverride, 200.0f, 900.0f);
      if (e.massOverride < -900.0f)
        e.massOverride = 5.0f;
      e.coneAngle = 18.0f;
      // #1670: 爆星寿命与UI滑条一致(0.3~30); 未设置(<=0)→类型默认3.2
      // (旧硬钳[1.5,5.5]会改写用户保存的短/长爆星寿命)
      if (e.lifeOverride <= 0.0f)
        e.lifeOverride = 3.2f;
      e.lifeOverride = std::clamp(e.lifeOverride, 0.3f, 30.0f);
    } else if (t == 5) {
      // #1679 飞鸟: 飞行3D mesh粒子(同昆虫管线), 生命周期长, 尺寸中等
      // 兜底仅在未设置(<=0/-999)时给类型默认, 钳制范围与UI滑条一致
      e.maxParticles = std::clamp(e.maxParticles, 1, 300);
      e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f); // #1726: 0~30支持小数
      if (e.sizeOverride <= 0.0f)
        e.sizeOverride = 18.0f; // 类型默认大小18
      e.sizeOverride = std::clamp(e.sizeOverride, 4.0f, 30.0f);
      if (e.lifeOverride <= 0.0f)
        e.lifeOverride = 30.0f;
      e.lifeOverride = std::clamp(e.lifeOverride, 0.3f, 30.0f);
      if (e.massOverride < -900.0f)
        e.massOverride = 0.0f; // 未设置(-999)→漂浮
      e.dirY = 0.0f;           // 水平飞行
      if (s.emitPositionMode == 3 && fabsf(e.dirX) < 0.01f)
        e.dirX = 1.0f; // 逆风侧横向穿越: 缺省向右
      // textureIndex<0 保持随机模式: shader 按 extraParams.z=0 随机选择 0~9 变体
    } else if (t == 16) {
      // 昆虫: 飞行3D mesh粒子, 生命周期长, 尺寸中等
      // #1670: 尊重持久化参数值 — 兜底仅在未设置(<=0/-999)时给类型默认,
      // 钳制范围与UI滑条一致 (旧硬钳[8,60]/[10,120]/强制mass=0会改写保存值)
      e.maxParticles = std::clamp(e.maxParticles, 1, 300);
      e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f); // #1726: 0~30支持小数
      if (e.sizeOverride <= 0.0f)
        e.sizeOverride = 8.0f; // #1674: 默认大小8 (原20)
      e.sizeOverride = std::clamp(e.sizeOverride, 2.0f, 30.0f);
      if (e.lifeOverride <= 0.0f)
        e.lifeOverride = 30.0f;
      e.lifeOverride = std::clamp(e.lifeOverride, 0.3f, 30.0f);
      if (e.massOverride < -900.0f)
        e.massOverride = 0.0f; // 未设置(-999)→漂浮; 已设置值(含用户自定义)不改写
      e.dirY = 0.0f;         // 水平飞行
      // textureIndex<0 保持随机模式: shader 按 extraParams.z=0 随机选择 0~9 变体
      // (曾在此强制 textureIndex=0 → 随机模式退化为"只有闪蝶1种")
    } else {
      // 其他粒子: 发射率 0~30 (#1726: 统一范围, 支持小于1的小数发射率; t6鱼群
      // 保持下方专属分支放宽到800 — 不可并入此if否则吃掉鱼群上限)
      e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f);
      if (t == 0 || t == 1 || t == 2 || t == 3 || t == 4)
        e.sizeOverride = std::clamp(e.sizeOverride, 2.0f, 30.0f);
      // #1699 鱼群(t6): 七种鱼跨小杂鱼~鲸鱼大型化(鲨340px/鲸380px), 上限与UI滑条一致放宽到800
      else if (t == 6)
        e.sizeOverride = std::clamp(e.sizeOverride, 10.0f, 800.0f);
    }
  }
  {
    int st = selType;
    if (st == 15) {
      // 全图水波: 无需发射形状
    } else if (s.emitPositionMode == 4 &&
               std::clamp(s.emitRadius, 0.0f, 1.0f) > 0.0f) {
      // #1696: 固定位置+半径 — 保持 applyEmitterPose 已设置的 DiskXY 出生圆盘
      // (paramMeshIdx"模型/形状"滑条在固定位置模式不适用, 避免覆盖半径语义)
    } else if (s.paramMeshIdx == 0)
      e.shape = EmitterShape::Box;
    else if (s.paramMeshIdx == 1)
      e.shape = EmitterShape::Sphere;
    else if (s.paramMeshIdx == 2)
      e.shape = EmitterShape::Disk;
    else if (s.paramMeshIdx == 3)
      e.shape = EmitterShape::Cone;
  }
  outIds.push_back(g_particleSystem->addEmitter(e));
}

void ParticleUI::applySettings(const ParticleSettings &s) {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this, s] { applySettings(s); });
  setMembersFromSettings(s);
  if (s.preset >= (int)PresetEffect::CustomPresetBase) {
    // 自定义预设: 使用实际保存的设置(非模板), 用户可能已修改过参数
    currentPreset_ = s.preset;
    clearEmitters();
    setupEnvironment();
    createCustomEmitter(s, emitterIds_);
    active_ = s.active;
    pendingKillAll_ = true;
    syncCurrentSlotEmitters();
  } else if (s.active) {
    // 单粒子类型模式 (preset=-1, 旧内置预设0~8降级为-1)
    currentPreset_ = -1;
    clearEmitters();
    pendingKillAll_ = true;
    setupEnvironment();
    createCustomEmitter(s, emitterIds_);
    active_ = true;
    syncCurrentSlotEmitters();
  } else {
    clearEmitters();
    active_ = false;
  }
}

void ParticleUI::applySettingsList(const std::vector<ParticleSettings> &list) {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this, list] { applySettingsList(list); });
  if (list.empty()) {
    clearAllSlotEmitters();
    lastAppliedSettings_.clear();
    haveLastImgWorld_ = false;
    setActive(false);
    return;
  }

  // 保存设置列表, 用于screenSize变化时重新应用
  lastAppliedSettings_ = list;
  haveLastImgWorld_ = false; // 切图/重载后重新对齐 viewDelta 基准
  lastScope_ =
      scope_; // 同步: 避免首帧 updateAndRender 误判 scope 变化触发 rebuildAll

  // 清除所有旧slot的emitter
  clearAllSlotEmitters();
  pendingKillAll_ = true;

  // 设置环境 (使用第一个slot的参数, 环境参数对所有slot共享)
  setMembersFromSettings(list[0]);
  setupEnvironment();

  // 为每个active slot创建emitter
  slotEmitterGroups_.resize(list.size());
  for (int si = 0; si < (int)list.size(); si++) {
    slotEmitterGroups_[si].clear();
    if (!list[si].active)
      continue;

    // 临时设置成员变量以复用createCustomEmitter
    setMembersFromSettings(list[si]);

    if (list[si].preset >= (int)PresetEffect::CustomPresetBase) {
      // 自定义预设: 使用实际保存的设置(非模板), 用户可能已修改过参数
      currentPreset_ = list[si].preset;
      createCustomEmitter(list[si], slotEmitterGroups_[si]);
    } else {
      // 单粒子类型模式 (preset=-1, 旧的内置预设0~8降级为-1)
      currentPreset_ = -1;
      createCustomEmitter(list[si], slotEmitterGroups_[si]);
    }
  }

  // 恢复第一个slot的成员变量 (面板默认显示slot 0; 调用方可再切回)
  currentSlot_ = 0;
  setMembersFromSettings(list[0]);
  currentPreset_ = (list[0].preset >= (int)PresetEffect::CustomPresetBase)
                       ? list[0].preset
                       : -1;
  active_ = list[0].active;
  if (currentSlot_ < (int)slotEmitterGroups_.size())
    emitterIds_ = slotEmitterGroups_[currentSlot_];
  else
    emitterIds_.clear();
}

void ParticleUI::ensureWaterRippleParticle() {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { ensureWaterRippleParticle(); });
  if (!g_particleSystem)
    return;

  // 已有激活水波发射器则跳过
  for (int i = 0; i < g_particleSystem->getEmitterCount(); i++) {
    const auto &e = g_particleSystem->getEmitter(i);
    if (e.emitRate <= 0.0f)
      continue;
    if (e.type == ParticleType::Ripple || e.type == ParticleType::Splash)
      return;
  }

  extern OverlayState g_overlay;
  extern std::recursive_mutex g_imgPartMtx;   // #1778-R6: 写imageParticles(可跑GL线程)
  std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
  const std::string &path = g_overlay.currentImage;
  if (path.empty())
    return;

  auto &vec = g_overlay.imageParticles[path];
  // 写回当前编辑槽, 避免自动补槽覆盖未保存修改
  if (!vec.empty() && currentSlot_ >= 0 && currentSlot_ < (int)vec.size())
    vec[currentSlot_] = getSettings();

  int rippleIdx = -1;
  for (int i = 0; i < (int)vec.size(); i++) {
    int st = vec[i].selectedType;
    if (st == (int)ParticleType::Splash)
      st = (int)ParticleType::Ripple;
    if (st == (int)ParticleType::Ripple) {
      rippleIdx = i;
      break;
    }
  }

  ParticleSettings ripple;
  if (rippleIdx >= 0) {
    ripple = vec[rippleIdx];
    ripple.active = true;
    if (ripple.paramEmitRate < 1.0f)
      ripple.paramEmitRate = 12.0f;
    vec[rippleIdx] = ripple;
  } else {
    // 新建水波slot: 用 applyTypeDefaults 统一走默认值逻辑, 避免遗漏参数
    applyTypeDefaults((int)ParticleType::Ripple, true);
    selectedType_ = (int)ParticleType::Ripple;
    active_ = true;
    particleCount_ = 1;
    paramEmitRate_ = 12.0f;
    ripple = getSettings();
    ripple.active = true;
    vec.push_back(ripple);
    rippleIdx = (int)vec.size() - 1;
  }

  if (rippleIdx >= (int)slotEmitterGroups_.size())
    slotEmitterGroups_.resize(rippleIdx + 1);

  for (int id : slotEmitterGroups_[rippleIdx])
    g_particleSystem->removeEmitter(id);
  slotEmitterGroups_[rippleIdx].clear();

  const bool editingThis = (currentSlot_ == rippleIdx);
  ParticleSettings panelBackup = getSettings();
  const int presetBackup = currentPreset_;
  const bool activeBackup = active_;

  setMembersFromSettings(ripple);
  currentPreset_ = -1;
  setupEnvironment();
  createCustomEmitter(ripple, slotEmitterGroups_[rippleIdx]);

  if (editingThis) {
    // 当前槽就是水波: 面板保持水波并激活
    active_ = true;
    emitterIds_ = slotEmitterGroups_[rippleIdx];
    vec[rippleIdx] = getSettings();
  } else {
    setMembersFromSettings(panelBackup);
    currentPreset_ = presetBackup;
    active_ = activeBackup;
    if (currentSlot_ >= 0 && currentSlot_ < (int)slotEmitterGroups_.size())
      emitterIds_ = slotEmitterGroups_[currentSlot_];
    else
      emitterIds_.clear();
  }

  lastAppliedSettings_ = vec;
}

void ParticleUI::clearWaterRippleParticles() {
  // #1778-R6(Z6a): GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { clearWaterRippleParticles(); });
  if (!g_particleSystem)
    return;

  extern OverlayState g_overlay;
  const std::string &path = g_overlay.currentImage;
  if (path.empty())
    return;

  // #1778-R6(Z6a): 读+删imageParticles(主线程面板/曲线清除路径) → 互斥
  std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
  auto it = g_overlay.imageParticles.find(path);
  if (it == g_overlay.imageParticles.end() || it->second.empty()) {
    // 仍清掉可能残留的水波发射器
    bool anyRippleEm = false;
    for (int i = 0; i < g_particleSystem->getEmitterCount(); i++) {
      const auto &e = g_particleSystem->getEmitter(i);
      if (e.type == ParticleType::Ripple || e.type == ParticleType::Splash) {
        anyRippleEm = true;
        break;
      }
    }
    if (!anyRippleEm)
      return;
  }

  auto &vec = g_overlay.imageParticles[path];
  if (!vec.empty() && currentSlot_ >= 0 && currentSlot_ < (int)vec.size())
    vec[currentSlot_] = getSettings();

  // 从后往前删水波槽, 避免下标错乱
  bool removed = false;
  int oldSlot = currentSlot_;
  for (int i = (int)vec.size() - 1; i >= 0; i--) {
    int st = vec[i].selectedType;
    if (st == (int)ParticleType::Splash)
      st = (int)ParticleType::Ripple;
    if (st != (int)ParticleType::Ripple)
      continue;

    if (i < (int)slotEmitterGroups_.size()) {
      for (int id : slotEmitterGroups_[i])
        g_particleSystem->removeEmitter(id);
      slotEmitterGroups_.erase(slotEmitterGroups_.begin() + i);
    }
    vec.erase(vec.begin() + i);
    removed = true;
    if (oldSlot == i)
      oldSlot = -1; // 当前编辑槽被删
    else if (oldSlot > i)
      oldSlot--;
  }

  if (!removed)
    return;

  if (vec.empty()) {
    currentSlot_ = 0;
    emitterIds_.clear();
    active_ = false;
    currentPreset_ = -1;
    pendingKillAll_ = true;
    g_overlay.imageParticles.erase(path);
    lastAppliedSettings_.clear();
  } else {
    if (oldSlot < 0 || oldSlot >= (int)vec.size())
      oldSlot = (int)vec.size() - 1;
    currentSlot_ = oldSlot;
    setMembersFromSettings(vec[currentSlot_]);
    active_ = vec[currentSlot_].active;
    currentPreset_ = vec[currentSlot_].preset;
    if (currentSlot_ < (int)slotEmitterGroups_.size())
      emitterIds_ = slotEmitterGroups_[currentSlot_];
    else
      emitterIds_.clear();
    lastAppliedSettings_ = vec;
    g_overlay.imageParticles[path] = vec;
  }

  g_overlay.save(path);
}

void shutdownParticleUI() {
  if (g_particleUI) {
    g_particleUI->shutdown();
    delete g_particleUI;
    g_particleUI = nullptr;
  }
}

void ParticleUI::setCollisionBackground(const uint8_t *data, int w, int h,
                                        bool bgra) {
  if (!data || w <= 0 || h <= 0)
    return;
  // 直接存储原始数据(不做CPU端BGRA→RGBA转换)
  // GPU上传时使用GL_BGRA直接上传, 驱动层零成本处理格式转换
  // #1778-R6(Z6a): 拷贝在调用线程完成(指针生命周期), pending成员的写入
  // 归owner线程(worker渲染帧会读这些vector → 互斥; legacy直跑)
  size_t sz = (size_t)w * h * 4;
  auto buf = std::make_shared<std::vector<uint8_t>>(sz);
  memcpy(buf->data(), data, sz);
  particleRunOnOwner([this, buf, w, h, bgra] {
    pendingCollisionBg_ = std::move(*buf);
    pendingCollisionBgW_ = w;
    pendingCollisionBgH_ = h;
    pendingCollisionBgIsBGRA_ = bgra;
    hasPendingCollisionBg_ = true;
  });
}

void ParticleUI::setSceneSnap(const SceneSnap &s) {
  std::lock_guard<std::mutex> lk(snapMtx_);
  sceneSnap_ = s;
}

void ParticleUI::syncViewerImageToScene() {
  if (!g_particleSystem || !g_collisionSystem)
    return;

  // #1778-R6(Z6a): worker模式消费主线程快照(currentSource字符串/plugins
  // override不能跨线程直读); legacy(快照无效)直读g_viewer/plugins
  SceneSnap snap;
  {
    std::lock_guard<std::mutex> lk(snapMtx_);
    snap = sceneSnap_;
  }
  const std::string &curSrc = snap.valid ? snap.source : g_viewer.currentSource;
  const bool dimsLoaded = snap.valid ? snap.dimsLoaded : g_viewer.dimsLoaded;

  // 验收/显式 setCollisionBackground: 保持全屏 UV
  if (hasPendingCollisionBg_) {
    sceneUVMode_ = 0;
    g_particleSystem->setSceneUVMode(0);
    // pending 背景将在 render 路径上传, 此处不改 hasSceneBg
    return;
  }

  // ImageArea: 用当前图的像素缓存做折射源 (切图才重传, 零每帧回读)
  if (scope_ != Scope::ImageArea || !dimsLoaded) {
    sceneUVMode_ = 0;
    g_particleSystem->setSceneUVMode(0);
    // 无 ImageArea 原图时不清纹理; 水花仍可画, 暗部过滤仅在有图时生效
    return;
  }

  // ImageArea FBO = 图片 AABB: 折射 UV 覆盖整个 FBO
  g_particleSystem->setImgRectFbo(0.0f, 0.0f, (float)screenW_, (float)screenH_);

  // 音乐封面等: display override 才是可见图; currentSource 往往是 .mp3/.flac。
  // 旧逻辑对音频路径每粒子帧 readFileBytes+stbi → part≈0.5ms, 音乐锁死 ~1kfps。
  const bool ovActive = snap.valid ? snap.ovActive
                                   : plugins().isDisplayOverridden();
  if (ovActive) {
    char keyBuf[64];
    uint64_t ver = snap.valid ? snap.ovVer : plugins().displayOverrideVersion();
    snprintf(keyBuf, sizeof(keyBuf), "display_override:%llu",
             (unsigned long long)ver);
    const std::string ovrKey(keyBuf);
    if (sceneImageSource_ == ovrKey && sceneUVMode_ == 1) {
      g_particleSystem->setSceneUVMode(1);
      if (g_collisionSystem->isReady())
        g_particleSystem->setCollisionTexture(
            g_collisionSystem->getCollisionTexture());
      g_particleSystem->setHasSceneBg(true);
      return;
    }
    const uint8_t *ov = nullptr;
    int ovW = 0, ovH = 0;
    if (snap.valid) {
      if (snap.ovPx && snap.ovW > 0 && snap.ovH > 0) {
        ov = snap.ovPx->data();
        ovW = snap.ovW;
        ovH = snap.ovH;
      }
    } else {
      ov = plugins().displayOverridePixels(&ovW, &ovH);
    }
    if (ov && ovW > 0 && ovH > 0) {
      g_collisionSystem->uploadBackground(ov, ovW, ovH, false);
      g_particleSystem->setCollisionTexture(
          g_collisionSystem->getCollisionTexture());
      sceneImageSource_ = ovrKey;
      sceneUVMode_ = 1;
      g_particleSystem->setSceneUVMode(1);
      g_particleSystem->setHasSceneBg(true);
      return;
    }
  }

  if (curSrc.empty()) {
    sceneUVMode_ = 0;
    g_particleSystem->setSceneUVMode(0);
    return;
  }

  if (sceneImageSource_ == curSrc && sceneUVMode_ == 1) {
    g_particleSystem->setSceneUVMode(1);
    if (g_collisionSystem && g_collisionSystem->isReady())
      g_particleSystem->setCollisionTexture(
          g_collisionSystem->getCollisionTexture());
    g_particleSystem->setHasSceneBg(true);
    return;
  }
  // 解码失败也记住 source, 避免每粒子帧对非图片文件反复整文件读入
  if (sceneImageSource_ == curSrc && sceneUVMode_ == 0) {
    g_particleSystem->setSceneUVMode(0);
    g_particleSystem->setHasSceneBg(false);
    return;
  }

  extern std::unordered_map<std::string, PixelData> g_pixelCache;
  extern std::mutex g_pixelMutex;
  PixelData pd;
  {
    std::lock_guard<std::mutex> lk(g_pixelMutex);
    auto it = g_pixelCache.find(curSrc);
    if (it != g_pixelCache.end() && it->second.pixels && it->second.w > 0 &&
        it->second.h > 0)
      pd = it->second;
  }
  // 像素缓存未命中时现场解码 — 否则 uHasScene=0, 暗部过滤永远无效
  if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
    pd = decodeFileDownsampled(curSrc, g_maxTextureSize);
    if (pd.pixels && pd.w > 0 && pd.h > 0) {
      std::lock_guard<std::mutex> lk(g_pixelMutex);
      g_pixelCache[curSrc] = pd;
    }
  }
  if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
    sceneImageSource_ = curSrc;
    sceneUVMode_ = 0;
    g_particleSystem->setSceneUVMode(0);
    g_particleSystem->setHasSceneBg(false);
    return;
  }
  g_collisionSystem->uploadBackground(pd.pixels->data(), pd.w, pd.h, false);
  g_particleSystem->setCollisionTexture(
      g_collisionSystem->getCollisionTexture());
  // v50: 计算图片平均颜色作为全局环境光
  // 原理: 采样图片像素求平均RGB, 传给shader作为有色环境光
  {
    const uint8_t *px = pd.pixels->data();
    int w = pd.w, h = pd.h;
    // 步长采样: 最多采样4096个像素, 保证性能
    int stride = std::max(1, (w * h) / 4096);
    uint64_t sumR = 0, sumG = 0, sumB = 0, count = 0;
    for (int i = 0; i < w * h; i += stride) {
      sumR += px[i * 4 + 0]; // R
      sumG += px[i * 4 + 1]; // G
      sumB += px[i * 4 + 2]; // B
      count++;
    }
    if (count > 0) {
      float avgR = (float)(sumR / count) / 255.0f;
      float avgG = (float)(sumG / count) / 255.0f;
      float avgB = (float)(sumB / count) / 255.0f;
      g_particleSystem->setEnvAmbient(avgR, avgG, avgB);
    }
  }
  sceneImageSource_ = curSrc;
  sceneUVMode_ = 1;
  g_particleSystem->setSceneUVMode(1);
  g_particleSystem->setHasSceneBg(true);
}

bool ParticleUI::renderToBoundFBO(int w, int h, float dt) {
#ifdef FCC_USE_DX11
  if (pendingKillAll_) {
    if (g_particleSystem)
      g_particleSystem->killAllParticles();
    pendingKillAll_ = false;
  }
  // 多slot: 任一slot有发射器即需渲染 (勿用当前编辑slot的active_)
  bool anyEmitters = !emitterIds_.empty();
  if (!anyEmitters) {
    for (const auto &g : slotEmitterGroups_) {
      if (!g.empty()) {
        anyEmitters = true;
        break;
      }
    }
  }
  if (!anyEmitters || !g_particleSystem)
    return false;

  glViewport(0, 0, w, h);
  glClearColor(0, 0, 0, 0);
  glClear(GL_COLOR_BUFFER_BIT);

  bool screenSizeChanged = (screenW_ != w || screenH_ != h);
  g_particleSystem->setScreenSize(w, h);
  screenW_ = w;
  screenH_ = h;
  // 尺寸变化由 updateAndRender 内 syncAllEmitterTransforms + viewScale 处理
  // 禁止此处 rebuildAll (缩放时 RT 每帧变 → killAll 会闪断且拖垮帧率)
  (void)screenSizeChanged;

  if (hasPendingCollisionBg_ && g_collisionSystem) {
    g_collisionSystem->uploadBackground(
        pendingCollisionBg_.data(), pendingCollisionBgW_, pendingCollisionBgH_,
        pendingCollisionBgIsBGRA_);
    // v50: 计算图片平均颜色作为全局环境光
    {
      const uint8_t *px = pendingCollisionBg_.data();
      int pw = pendingCollisionBgW_, ph = pendingCollisionBgH_;
      bool isBGRA = pendingCollisionBgIsBGRA_;
      int stride = std::max(1, (pw * ph) / 4096);
      uint64_t sumR = 0, sumG = 0, sumB = 0, count = 0;
      for (int i = 0; i < pw * ph; i += stride) {
        if (isBGRA) {
          sumB += px[i * 4 + 0];
          sumG += px[i * 4 + 1];
          sumR += px[i * 4 + 2];
        } else {
          sumR += px[i * 4 + 0];
          sumG += px[i * 4 + 1];
          sumB += px[i * 4 + 2];
        }
        count++;
      }
      if (count > 0) {
        g_particleSystem->setEnvAmbient((float)(sumR / count) / 255.0f,
                                        (float)(sumG / count) / 255.0f,
                                        (float)(sumB / count) / 255.0f);
      }
    }
    hasPendingCollisionBg_ = false;
    sceneUVMode_ = 0; // 显式背景=全屏 UV (验收棋盘)
    sceneImageSource_.clear();
    if (g_particleSystem) {
      g_particleSystem->setCollisionTexture(
          g_collisionSystem->getCollisionTexture());
      g_particleSystem->setSceneUVMode(0);
      g_particleSystem->setHasSceneBg(true);
    }
  } else {
    // (syncViewerImageToScene 移至下方诊断打点段统一调用)
  }

  // 碰撞系统需要FBO名；interop路径由调用方 setCollisionFBO
  // #1776诊断: 首帧卡死定位 — sync/updateAndRender 分段计时(前5帧)
  double tDiag0 = platformGetTime();
  syncViewerImageToScene();
  double tDiag1 = platformGetTime();
  updateAndRender(dt);
  double tDiag2 = platformGetTime();
  {
    static int s_diagN = 0;
    if (++s_diagN <= 5 || (tDiag2 - tDiag0) > 0.05)
      dbgPrint("[rtbf#%d] sync=%.1fms updateRender=%.1fms\n", s_diagN,
               (tDiag1 - tDiag0) * 1000.0, (tDiag2 - tDiag1) * 1000.0);
  }

  int emitterCount = g_particleSystem->getEmitterCount();
  return emitterCount > 0;
#else
  (void)w;
  (void)h;
  (void)dt;
  return false;
#endif
}

bool ParticleUI::renderToPixels(unsigned char *pixelBuffer, int w, int h,
                                float dt) {
  if (!g_particleSystem || !pixelBuffer)
    return false;

  bool anyEmitters = !emitterIds_.empty();
  if (!anyEmitters) {
    for (const auto &g : slotEmitterGroups_) {
      if (!g.empty()) {
        anyEmitters = true;
        break;
      }
    }
  }

  // 即使当前无发射器, 如有pendingKillAll仍需执行(GPU清零)
  if (!anyEmitters && !pendingKillAll_)
    return false;

  // 无粒子时跳过渲染+PBO回读(帧率优化: 0粒子时不应有8MB GPU→CPU传输)
  // pendingKillAll_需要在GL context内执行, 所以不能直接return
  if (pendingKillAll_) {
    // 执行killAll然后检查是否有粒子
    if (g_particleSystem)
      g_particleSystem->killAllParticles();
    pendingKillAll_ = false;
  }
  if (!anyEmitters || !g_particleSystem)
    return false;

  // 注意: 不能在此处检查 stats.activeParticles/emitAccumulator
  // 来决定是否跳过渲染! 因为 emitAccumulator 只在 update()→uploadEmitterData()
  // 中更新, 而 update() 在后面的 updateAndRender() 中调用。 首帧
  // active=0,emit=0 → 如果提前return → update() 永远不执行 → emit永远=0 → 死锁!
  // 解决: 让 update() 先执行, 在渲染后检查是否有粒子输出。

#ifdef FCC_USE_DX11
// DX11模式: 使用独立GL上下文的FBO
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
  typedef void (*GLGenFramebuffersProc)(int, unsigned int *);
  typedef void (*GLDeleteFramebuffersProc)(int, const unsigned int *);
  typedef void (*GLBindFramebufferProc)(unsigned int, unsigned int);
  typedef void (*GLFramebufferTexture2DProc)(unsigned int, unsigned int,
                                             unsigned int, unsigned int, int);
  static GLGenFramebuffersProc pGenFBO =
      (GLGenFramebuffersProc)glfwGetProcAddress("glGenFramebuffers");
  static GLDeleteFramebuffersProc pDelFBO =
      (GLDeleteFramebuffersProc)glfwGetProcAddress("glDeleteFramebuffers");
  static GLBindFramebufferProc pBindFBO =
      (GLBindFramebufferProc)glfwGetProcAddress("glBindFramebuffer");
  static GLFramebufferTexture2DProc pFBOTexture =
      (GLFramebufferTexture2DProc)glfwGetProcAddress("glFramebufferTexture2D");
  if (!pGenFBO || !pBindFBO || !pFBOTexture)
    return false;

  static unsigned int s_fbo = 0, s_fboTex = 0;
  static int s_fboW = 0, s_fboH = 0;

  // 尺寸变化时重建FBO
  if (s_fboW != w || s_fboH != h) {
    if (s_fboTex) {
      glDeleteTextures(1, &s_fboTex);
      s_fboTex = 0;
    }
    if (s_fbo && pDelFBO) {
      pDelFBO(1, &s_fbo);
      s_fbo = 0;
    }
  }
  if (!s_fbo) {
    pGenFBO(1, &s_fbo);
    glGenTextures(1, &s_fboTex);
    glBindTexture(GL_TEXTURE_2D, s_fboTex);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x8058, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 nullptr); // GL_RGBA8
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    pBindFBO(GL_FRAMEBUFFER, s_fbo);
    pFBOTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_fboTex,
                0);
    pBindFBO(GL_FRAMEBUFFER, 0);
    s_fboW = w;
    s_fboH = h;
  }

  pBindFBO(GL_FRAMEBUFFER, s_fbo);
  glViewport(0, 0, w, h);
  glClearColor(0, 0, 0, 0);
  glClear(GL_COLOR_BUFFER_BIT);

  // 关键: 确保粒子系统的屏幕尺寸与FBO匹配!
  // render()中的VS使用uScreenSize计算NDC坐标:
  //   ndc = (pos.xy + offset) / (uScreenSize * 0.5)
  // 如果screenW_/screenH_与FBO不一致, 粒子NDC坐标会出错 → 渲染到屏幕外
  bool screenSizeChanged = (screenW_ != w || screenH_ != h);
  g_particleSystem->setScreenSize(w, h);
  screenW_ = w;
  screenH_ = h;
  // 尺寸变化交给 syncAllEmitterTransforms, 勿 rebuildAll
  (void)screenSizeChanged;

  // 延迟上传碰撞背景数据 (在GL上下文中执行)
  if (hasPendingCollisionBg_ && g_collisionSystem) {
    g_collisionSystem->uploadBackground(
        pendingCollisionBg_.data(), pendingCollisionBgW_, pendingCollisionBgH_,
        pendingCollisionBgIsBGRA_);
    hasPendingCollisionBg_ = false;
    sceneUVMode_ = 0;
    sceneImageSource_.clear();
    if (g_particleSystem) {
      g_particleSystem->setCollisionTexture(
          g_collisionSystem->getCollisionTexture());
      g_particleSystem->setSceneUVMode(0);
      g_particleSystem->setHasSceneBg(true);
    }
  } else {
    syncViewerImageToScene();
  }

  setCollisionFBO(s_fbo, w, h);
  updateAndRender(dt);

  // 渲染后优化: 如果确实没有活跃粒子且没有emitter, 跳过PBO回读
  // 注意: 不能仅凭activeParticles==0就跳过 — 新创建的emitter可能尚未发射出粒子
  // (首帧emitAccumulator=0, activeParticles=0, 但下一帧就会开始发射)
  // 检查emitterCount: 有emitter时必须继续回读(否则首次跳过后永远不回读=死锁)
  {
    const auto &stats = g_particleSystem->getStats();
    int emitterCount = g_particleSystem->getEmitterCount();
    if (emitterCount <= 0) {
      pBindFBO(GL_FRAMEBUFFER, 0);
      return false; // 无粒子: 跳过8MB GPU→CPU传输
    }
  }

// ========================================================================
// PBO 双缓冲异步回读
// 同步glReadPixels强制GPU完成所有工作才能返回数据(~7ms stall)
// PBO方案: 异步发起glReadPixels到PBO, 下一帧再映射读取(已GPU完成)
// 代价: 1帧延迟(~7ms@130fps), 粒子叠加层可接受
// ========================================================================
#ifndef GL_PIXEL_PACK_BUFFER
#define GL_PIXEL_PACK_BUFFER 0x88EB
#endif
#ifndef GL_STREAM_READ
#define GL_STREAM_READ 0x88E5
#endif
#ifndef GL_READ_ONLY_ARB
#define GL_READ_ONLY_ARB 0x88BA
#endif

  // glMapBufferRange需要正确的64位签名: offset=GLintptr, length=GLsizeiptr
  // (64-bit on x64)
  typedef void *(*PFN_MAPBUFFER_PBO)(unsigned int, unsigned int);
  typedef bool (*PFN_UNMAPBUFFER_PBO)(unsigned int);
  typedef void *(*PFN_MAPBUFFERRANGE_PBO)(unsigned int, long long, long long,
                                          unsigned int);
  static PFN_MAPBUFFER_PBO pMapBuf =
      (PFN_MAPBUFFER_PBO)glfwGetProcAddress("glMapBuffer");
  static PFN_UNMAPBUFFER_PBO pUnmapBuf =
      (PFN_UNMAPBUFFER_PBO)glfwGetProcAddress("glUnmapBuffer");
  static PFN_MAPBUFFERRANGE_PBO pMapRange =
      (PFN_MAPBUFFERRANGE_PBO)glfwGetProcAddress("glMapBufferRange");
#ifndef GL_MAP_READ_BIT
#define GL_MAP_READ_BIT 0x0001
#define GL_MAP_UNSYNCHRONIZED_BIT 0x0020
#endif

  pBindFBO(GL_FRAMEBUFFER, s_fbo);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);

  size_t frameSize = (size_t)w * h * 4;

  if (pMapRange && pUnmapBuf) {
    // PBO双缓冲 + glMapBufferRange
    // 使用GL_MAP_READ_BIT (不带UNSYNCHRONIZED): 驱动会等待GPU完成对该PBO的写入
    // PBO双缓冲保证读的是上一帧的数据(已有1帧时间), stall概率低
    static unsigned int s_pbo[2] = {0, 0};
    static int s_pboIdx = 0;
    static int s_pboReady = 0;      // 已发起readback的帧数
    static long long s_pboSize = 0; // PBO当前分配大小

    // 尺寸变化时重建PBO
    if (s_pboSize != (long long)frameSize) {
      for (int i = 0; i < 2; i++) {
        if (s_pbo[i]) {
          glDeleteBuffers(1, &s_pbo[i]);
          s_pbo[i] = 0;
        }
        glGenBuffers(1, &s_pbo[i]);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, s_pbo[i]);
        glBufferData(GL_PIXEL_PACK_BUFFER, frameSize, nullptr, GL_STREAM_READ);
      }
      glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
      s_pboSize = (long long)frameSize;
      s_pboReady = 0;
    }

    // 1. 异步发起: GPU完成渲染后将FBO像素复制到PBO[current]
    glBindBuffer(GL_PIXEL_PACK_BUFFER, s_pbo[s_pboIdx]);
    glReadPixels(0, 0, w, h, 0x1908, GL_UNSIGNED_BYTE,
                 nullptr); // GL_RGBA, nullptr=写入PBO

    if (s_pboReady > 0) {
      // 2. 读取上一帧的PBO (GPU已有1+帧时间完成写入)
      int prev = 1 - s_pboIdx;
      glBindBuffer(GL_PIXEL_PACK_BUFFER, s_pbo[prev]);
      void *ptr = pMapRange(GL_PIXEL_PACK_BUFFER, 0, (long long)frameSize,
                            GL_MAP_READ_BIT);
      if (ptr) {
        memcpy(pixelBuffer, ptr, frameSize);
        pUnmapBuf(GL_PIXEL_PACK_BUFFER);
      } else {
        memset(pixelBuffer, 0, frameSize);
      }
    } else {
      // Z6c-v2 FIX(#8351出图同时显示鱼): 首帧同步回读本帧(一次~7ms) —
      // 旧版memset透明帧 → 首个消费帧是空纹理, 真鱼像素要等frame#2
      // (若phys JIT先跑则+2.1s) — 出图与鱼相差数秒的直接根因
      glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
      glReadPixels(0, 0, w, h, 0x1908, GL_UNSIGNED_BYTE, pixelBuffer);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    s_pboIdx = 1 - s_pboIdx;
    s_pboReady++;
  } else if (pMapBuf && pUnmapBuf) {
    // 回退: PBO双缓冲 + glMapBuffer (同步但正确)
    static unsigned int s_pbo[2] = {0, 0};
    static int s_pboIdx = 0;
    static int s_pboReady = 0;
    static size_t s_pboSize = 0;
    if (s_pboSize != frameSize) {
      for (int i = 0; i < 2; i++) {
        if (s_pbo[i]) {
          glDeleteBuffers(1, &s_pbo[i]);
          s_pbo[i] = 0;
        }
        glGenBuffers(1, &s_pbo[i]);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, s_pbo[i]);
        glBufferData(GL_PIXEL_PACK_BUFFER, frameSize, nullptr, GL_STREAM_READ);
      }
      glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
      s_pboSize = frameSize;
      s_pboReady = 0;
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, s_pbo[s_pboIdx]);
    glReadPixels(0, 0, w, h, 0x1908, GL_UNSIGNED_BYTE, nullptr);
    if (s_pboReady > 0) {
      int prev = 1 - s_pboIdx;
      glBindBuffer(GL_PIXEL_PACK_BUFFER, s_pbo[prev]);
      void *ptr = pMapBuf(GL_PIXEL_PACK_BUFFER, GL_READ_ONLY_ARB);
      if (ptr) {
        memcpy(pixelBuffer, ptr, frameSize);
        pUnmapBuf(GL_PIXEL_PACK_BUFFER);
      }
    } else {
      memset(pixelBuffer, 0, frameSize);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    s_pboIdx = 1 - s_pboIdx;
    s_pboReady++;
  } else {
    // 最终回退: 同步glReadPixels
    glReadPixels(0, 0, w, h, 0x1908, GL_UNSIGNED_BYTE, pixelBuffer);
  }

  pBindFBO(GL_FRAMEBUFFER, 0);


  return true;
#else
  // OpenGL模式: 使用标准FBO
  if (!ensureFBO(w, h))
    return false;
  myGlBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
  glViewport(0, 0, g_fboW, g_fboH);
  glClearColor(0, 0, 0, 0);
  glClear(GL_COLOR_BUFFER_BIT);
  setCollisionFBO((uint32_t)(uintptr_t)g_fbo, g_fboW, g_fboH);
  updateAndRender(dt);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(0, 0, g_fboW, g_fboH, 0x80E1, GL_UNSIGNED_BYTE, pixelBuffer);
  myGlBindFramebuffer(GL_FRAMEBUFFER, 0);
  return true;
#endif
}

// ============================================================================
// renderSingleParticleToPixels — auto-test专用单粒子渲染
// 在GL上下文中渲染单个粒子到pixelBuffer (同步glReadPixels)
// ============================================================================
bool ParticleUI::renderSingleParticleToPixels(unsigned char *pixelBuffer, int w,
                                              int h, int type, int texIdx,
                                              float hue, float lit, float size,
                                              float rollDeg, float pitchDeg,
                                              int warmupFrames) {
  if (!g_particleSystem || !pixelBuffer)
    return false;
  if (!g_particleTextures)
    return false;

  // === 确保该类型的贴图已生成并上传GPU (同步路径, auto-test专用) ===
  switch (type) {
  case 0:
    g_particleTextures->ensureSlotsSync(TEX_LEAF_BASE, TEX_LEAF_COUNT);
    break;
  case 1:
    g_particleTextures->ensureSlotsSync(TEX_PETAL_BASE, TEX_PETAL_COUNT);
    break;
  case 2:
    g_particleTextures->ensureSlotsSync(TEX_DAND_BASE, 10);
    break;
  case 3:
    g_particleTextures->ensureSlotsSync(TEX_PAPER_BASE, 10);
    break;
  case 4:
    g_particleTextures->ensureSlotsSync(TEX_SPARK_BASE, 10); // #7913 火星10模型
    break;
  case 5:
    g_particleTextures->ensureSlotsSync(TEX_FLY_BASE, TEX_FLY_COUNT);
    break;
  case 6:
    g_particleTextures->ensureSlotsSync(TEX_SNOW_BASE, 10);
    break;
  case 7:
    g_particleTextures->ensureSlotsSync(TEX_RAIN_BASE, 1);
    break;
  case 8:
    g_particleTextures->ensureSlotsSync(TEX_HAIL_BASE, 10); // #1699 雪雹陨10变体同步生成
    break;
  case 9:
    g_particleTextures->ensureSlotsSync(TEX_LIGHT_BASE, 10);
    break;
  case 10:
    g_particleTextures->ensureSlotsSync(TEX_FIRE_BASE, 10);
    break;
  case 11:
    g_particleTextures->ensureSlotsSync(TEX_STEAM_BASE, 10);
    break;
  case 12:
    g_particleTextures->ensureSlotsSync(TEX_SMOKE_BASE, 10);
    break;
  case 13:
    g_particleTextures->ensureSlotsSync(TEX_FW_BASE, 10);
    break;
  case 14:
  case 15:
    g_particleTextures->ensureSlotsSync(TEX_RAIN_BASE, 1);
    break;
  case 16:
    g_particleTextures->ensureSlotsSync(TEX_INSECT_BASE, TEX_INSECT_COUNT);
    g_particleTextures->ensureSlotsSync(TEX_WING_PNG_BASE, TEX_WING_PNG_COUNT);
    g_particleTextures->ensureSlotsSync(TEX_WORLEY_FLOW, 1);
    break;
  }
  g_particleTextures->flushPendingUploads();
  g_particleTextures->flushPendingUploads();
  // 必须刷新 atlas UV 到粒子系统, 否则新槽位采样错误
  if (g_particleSystem) {
    g_particleSystem->setAtlasUVs(g_particleTextures->getAtlasUVs(),
                                  g_particleTextures->getAtlasCount());
  }
  // R9n69q: auto-test正交门控 — 相机拉远15倍压平透视, 形态评估无近大远小失真
  g_particleSystem->setTestOrtho(1.0f);

#ifdef FCC_USE_DX11
// === FBO创建/复用 ===
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
  typedef void (*GLGenFramebuffersProc)(int, unsigned int *);
  typedef void (*GLDeleteFramebuffersProc)(int, const unsigned int *);
  typedef void (*GLBindFramebufferProc)(unsigned int, unsigned int);
  typedef void (*GLFramebufferTexture2DProc)(unsigned int, unsigned int,
                                             unsigned int, unsigned int, int);
  static GLGenFramebuffersProc pGenFBO =
      (GLGenFramebuffersProc)glfwGetProcAddress("glGenFramebuffers");
  static GLDeleteFramebuffersProc pDelFBO =
      (GLDeleteFramebuffersProc)glfwGetProcAddress("glDeleteFramebuffers");
  static GLBindFramebufferProc pBindFBO =
      (GLBindFramebufferProc)glfwGetProcAddress("glBindFramebuffer");
  static GLFramebufferTexture2DProc pFBOTexture =
      (GLFramebufferTexture2DProc)glfwGetProcAddress("glFramebufferTexture2D");
  if (!pGenFBO || !pBindFBO || !pFBOTexture)
    return false;

  static unsigned int s_fbo = 0, s_fboTex = 0, s_fboDepth = 0;
  static int s_fboW = 0, s_fboH = 0;

  if (s_fboW != w || s_fboH != h) {
    if (s_fboTex) {
      glDeleteTextures(1, &s_fboTex);
      s_fboTex = 0;
    }
    if (s_fboDepth) {
      glDeleteTextures(1, &s_fboDepth);
      s_fboDepth = 0;
    }
    if (s_fbo && pDelFBO) {
      pDelFBO(1, &s_fbo);
      s_fbo = 0;
    }
  }
  if (!s_fbo) {
    pGenFBO(1, &s_fbo);
    glGenTextures(1, &s_fboTex);
    glBindTexture(GL_TEXTURE_2D, s_fboTex);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x8058, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    // v35: 创建深度缓冲 attachment (insect翅膀需要真3D深度排序)
    glGenTextures(1, &s_fboDepth);
    glBindTexture(GL_TEXTURE_2D, s_fboDepth);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x88F0 /*GL_DEPTH_COMPONENT32F*/, w, h, 0,
                 0x1902 /*GL_DEPTH_COMPONENT*/, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    pBindFBO(GL_FRAMEBUFFER, s_fbo);
    pFBOTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_fboTex,
                0);
    // 附加深度
    typedef void (*GLFramebufferTexture2DProc2)(
        unsigned int, unsigned int, unsigned int, unsigned int, int);
    static GLFramebufferTexture2DProc2 pFBODepth =
        (GLFramebufferTexture2DProc2)glfwGetProcAddress(
            "glFramebufferTexture2D");
    if (pFBODepth)
      pFBODepth(GL_FRAMEBUFFER, 0x8D00 /*GL_DEPTH_ATTACHMENT*/, GL_TEXTURE_2D,
                s_fboDepth, 0);

    pBindFBO(GL_FRAMEBUFFER, 0);
    s_fboW = w;
    s_fboH = h;
  }

  // === 渲染 ===
  // === 渲染 ===
  pBindFBO(GL_FRAMEBUFFER, s_fbo);
  glViewport(0, 0, w, h);
  glClearColor(0, 0, 0, 0);
  glClear(GL_COLOR_BUFFER_BIT | 0x00000100 /*GL_DEPTH_BUFFER_BIT*/);

  g_particleSystem->setScreenSize(w, h);
  screenW_ = w;
  screenH_ = h;

  // 全图水波验收必须绑定高对比棋盘场景, 否则测不到真折射
  if ((type == 14 || type == 15) && g_collisionSystem) {
    g_particleSystem->setHasSceneBg(true);
    std::vector<uint8_t> probe((size_t)w * (size_t)h * 4u);
    for (int y = 0; y < h; y++) {
      for (int x = 0; x < w; x++) {
        size_t i = ((size_t)y * (size_t)w + (size_t)x) * 4u;
        bool cell = ((x / 24) ^ (y / 24)) & 1;
        // 亮格偏暖、暗格偏冷青 — 折射位移后通道/明暗必须跟着变
        if (cell) {
          probe[i + 0] = 210;
          probe[i + 1] = 170;
          probe[i + 2] = 90;
          probe[i + 3] = 255;
        } else {
          probe[i + 0] = 20;
          probe[i + 1] = 55;
          probe[i + 2] = 95;
          probe[i + 3] = 255;
        }
      }
    }
    g_collisionSystem->uploadBackground(probe.data(), w, h, false);
    g_particleSystem->setCollisionTexture(
        g_collisionSystem->getCollisionTexture());
    g_particleSystem->setSceneUVMode(0); // 验收棋盘=全屏 UV
    sceneUVMode_ = 0;
    sceneImageSource_.clear();
  }

  // 确保perlin法线贴图已传递给粒子系统 (#7658删除worley)
  g_particleSystem->setPerlinNormalTex(g_particleTextures->getPerlinNormalTex());

  // === 设置 test override 参数 (per-emitter, 不再写全局) ===
  if (testVfxA_ >= 0.0f || testVfxB_ >= 0.0f || testVfxC_ >= 0.0f) {
    float curA, curB, curC;
    getDefaultVfx((ParticleType)type, curA, curB, curC);
    g_particleSystem->setTypeVfxForTest(type,
                                        testVfxA_ >= 0.0f ? testVfxA_ : curA,
                                        testVfxB_ >= 0.0f ? testVfxB_ : curB,
                                        testVfxC_ >= 0.0f ? testVfxC_ : curC);
  }
  // 光照/各向异性/法线参数: 写入test emitter的per-emitter字段 (renderOnly的uploadEmitterData会上传)
  float tLightRoll = (testLightRoll_ > -900.0f) ? testLightRoll_ : lightDirRoll_;
  float tLightPitch = (testLightRoll_ > -900.0f) ? testLightPitch_ : lightDirPitch_;
  float tLightStr = (testLightRoll_ > -900.0f) ? testLightStr_ : lightDirStr_;
  if (testEnvTime_ >= 0.0f)
    g_particleSystem->setEnvTimeForTest(testEnvTime_);
  float tAnisoR=0, tAnisoG=0, tAnisoB=0, tAnisoS=0;
  if (testAnisoEn_) { tAnisoR=testAnisoR_; tAnisoG=testAnisoG_; tAnisoB=testAnisoB_; tAnisoS=testAnisoStr_; }
  else if (anisoMode_ >= 1) { tAnisoR=anisoR_; tAnisoG=anisoG_; tAnisoB=anisoB_; tAnisoS=anisoStrength_; }
  g_particleSystem->setDebugMode(testDebugMode_);
  g_particleSystem->setTestFlags(testFlags_);
  g_particleSystem->setTestSeed(testSeed_);
  g_particleSystem->setTestLifeRatio(testLifeRatio_); // #7934: 快熄灭态注入

  // === 渲染: emitter + update + render 完整物理管线 ===
  // (和正式渲染效果一致 — GPU物理步进驱动翅膀扇动/3D姿态/位置演化)
  {
    // 昆虫单粒子特写: 强制俯视视角(0)+展示模式(头向上翅膀展平居中)
    // (炫彩蝶的翅面发光/worley流光/边缘增亮只有俯视可见 — 平视是侧影窄条)
    // 展示模式仅影响炫彩蝶渲染姿态, 正式飞行(displayMode=0)不受影响
    // #1679: 飞鸟(type5)单粒子特写同样用俯视(展示翅面贴图; 不用展示模式)
    // #1699: 雪雹陨(type8)俯视—雪flake薄盘(fam0厚度Y×0.075)必须盘面对相机才显形
    //        鱼群(type6)平视(0.5)—侧影展示鱼体/尾鳍轮廓(pitchDeg=0设计语义)
    //        鳐鱼(fsv4)例外: 盘体水平展开菱形, 平视只见侧缘鼓包 — 用pitchDeg驱动
    //        俯仰(viewAngle=0.5-pitchDeg/180, pitchDeg=62°→0.156俯视)展示盘面翼展
    float savedViewAngle = viewAngle_;
    bool savedDispMode = g_particleSystem->getInsectDisplayMode();
    // #1699R6: 特写视角值 — 同时写全局回退(setViewAngle)与特写emitter.viewAngle
    // (VS现在优先读per-emitter视角, 特写emitter必须带上目标视角, 否则被默认0.5覆盖)
    float closeupViewAngle = viewAngle_;
    if (type == 16) {
      closeupViewAngle = 0.0f;
      viewAngle_ = 0.0f;
      g_particleSystem->setViewAngle(0.0f);
      g_particleSystem->setInsectDisplayMode(true);
    } else if (type == 5) {
      closeupViewAngle = 0.0f;
      viewAngle_ = 0.0f;
      g_particleSystem->setViewAngle(0.0f);
    } else if (type == 8) {
      // #1699R5: 0x400弹道场景用平视(下落/爆炸高度可见); 常规特写俯视(flake盘面)
      if ((testFlags_ & 0x400) != 0) {
        closeupViewAngle = 0.5f;
        viewAngle_ = 0.5f;
        g_particleSystem->setViewAngle(0.5f);
      } else {
        closeupViewAngle = 0.0f;
        viewAngle_ = 0.0f;
        g_particleSystem->setViewAngle(0.0f);
      }
    } else if (type == 6) {
      float fishVA = (texIdx == 4) ? (0.5f - pitchDeg / 180.0f) : 0.5f;
      // #1699R9e: auto-test视角注入 (0.16俯视版特写/形态审查用; -999=不覆盖)
      if (testViewAngle_ > -900.0f) fishVA = testViewAngle_;
      closeupViewAngle = fishVA;
      viewAngle_ = fishVA;
      g_particleSystem->setViewAngle(fishVA);
      dbgPrint("[RAY-DBG] fsv=%d pitchDeg=%.3f testVA=%.3f closeupVA=%.3f\n", texIdx, pitchDeg, testViewAngle_, closeupViewAngle);
    }
    // 保存当前emitter状态 (渲染结束后恢复)
    std::vector<EmitterConfig> savedEmitters = g_particleSystem->getEmitters();

    // #1699: 特写FBO必须与正式场景的遮罩体系隔离 —
    // 天空/障碍(atmos)/地面/水面mask沿用主屏映射时, 天气型mesh粒子(t6鱼群/t8雪雹陨)
    // 在FS atmosCoverage中被1-mask整体discard(Sky=图片外才画/Obstacle=图片内被裁),
    // 而鸟(t5)/昆虫(t16)不在天气列表不受影响 — 造成单粒子特写莫名空白。
    g_particleSystem->clearAtmosMask();
    g_particleSystem->clearGroundMask();
    g_particleSystem->clearWaterMask();

    // 清除现有emitter
    g_particleSystem->clearEmitters();
    g_particleSystem->killAllParticles();

    // 创建单粒子发射器 (中心位置, 零初速, 漂浮)
    // #1699R3c: 鱼群编队特写(type6, fsv7-9) → 40成员发射器(与school数值测试同规格),
    // 群游语义只有满编才可验证 — 单粒子特写看不出编队
    bool isSchoolTest = (type == 6 && texIdx >= 7);
    EmitterConfig ec;
    ec.type = (ParticleType)type;
    ec.shape = EmitterShape::Point;
    ec.posX = 0.0f; ec.posY = 0.0f; ec.posZ = 0.0f;
    ec.sizeX = 1.0f; ec.sizeY = 1.0f; ec.sizeZ = 1.0f;
    // #1699R6: 特写视角走per-emitter (VS优先读emitter.viewParams.x)
    ec.viewAngle = closeupViewAngle;
    ec.emitRate = isSchoolTest ? 480.0f : 60.0f; // school: 40成员10帧内满编
    ec.maxParticles = isSchoolTest ? 40 : 1;
    ec.dirX = 0.0f; ec.dirY = 0.0f; ec.dirZ = 0.0f;
    // #1699: 鱼群特写发射方向=+X → spawn yaw=atan(-1,0)=-90° → 鱼侧对相机展示侧影
    // #1699R9n28: dirY/dirZ显式置零 — 构造默认值非零致iyv=atan(-1,-z0)≠-90°,
    // 渲染图实锤盘长轴45°斜立(v99飞镖形真因; RAY-DBG实证closeupVA传值正确)
    if (type == 6) { ec.dirX = 1.0f; ec.dirY = 0.0f; ec.dirZ = 0.0f; }
    // #1699R6 鱼特写构图回中: 鱼mesh沿体长轴不对称(y∈[0,+len], 原点=尾柄, 头侧质量大),
    // yaw=-90°后头朝屏幕+x → 鱼体偏右出画(vision: 海豚/鲨头贴边被裁)。
    // mesh原点=尾柄(尾摆摆心)不可平移mesh → 用发射器posX左移几何中心回中。
    // ⚠ 量纲必须与VS同源: mesh单位→px = size × sizeMul × screenScale,
    //   sizeMul=1.75/fullLen(FS同表 fullLen=len×(1+max(upLen,loLen)×tailLen)),
    //   screenScale=uScreenSize.y/1080(特写=本FBO的h/1080)。旧公式缺sizeMul倍 →
    //   海豚回中量少2.2倍, 头仍被裁。
    // school(fsv7-9)是40成员boids群(中心即emitter) — 不套用单鱼回中
    if (type == 6 && texIdx >= 0 && texIdx < 7) {
        static const float fishLenT[10]  = {0.34f,0.55f,0.80f,0.90f,0.40f,0.62f,0.94f,0.30f,0.36f,0.52f}; // #R9n45: fsv4 0.44→0.40与kFish2[4].len同步(旧表错位bug)
        static const float fishTailEx[10]= {0.44f,0.38f,0.36f,0.333f,2.60f,0.27f,0.24f,0.44f,0.42f,0.27f}; // max(up,lo)×tailLen; R9n99m17: fsv3 0.386→0.333鲨尾回调, fsv4 1.30→2.60鞭尾加长(同步VS fullLenF)
        float fullLen = fishLenT[texIdx] * (1.0f + fishTailEx[texIdx]);
        float sizeMulF = 1.75f / fullLen;                       // 与VS sizeMul同源(单鱼无0.62群缩)
        float scrScale = (float)h / 1080.0f;
        float tailExt = fishTailEx[texIdx] * fishLenT[texIdx];  // 尾鳍y向延伸(mesh单位)
        float zC = -0.5f * (fishLenT[texIdx] - tailExt);        // 可见整体几何中心, 负=头侧(鞭尾鳐>0=尾侧)
        ec.posX = zC * size * sizeMulF * scrScale;              // 屏幕系平移回中(px, 与VS同量纲)
    }
    ec.speedOverride = 0.0f;
    // #1699R9n28: 鱼特写静态锁定(viewParams.w=1→CS鱼块vel锁定/朝向保持出生-90°)
    // — 巡游推进力把鱼加速游出中心(RAY-DBG+dbg vel=(-165,53,8)实锤), 评审构图污染
    // R9n100m3: fsv7-9鱼群用showcase(w=2) — w=1冻结pos积分实锤40成员全部堆叠
    // 出生点=特写只见1条鱼; w=2: 冻结漫游锚点+禁用横穿wrap, 槽位弹簧正常收敛
    if (type == 6) ec.closeupStatic = (texIdx >= 7) ? 2.0f : 1.0f;
    ec.massOverride = 0.0f;   // 漂浮: 无重力下落
    ec.lifeOverride = 60.0f;  // 长寿命: warmup期间不死亡
    // #1699R7: mesh陨石(hv4-9)特写单颗化 — 默认60/s在60帧warmup出生60颗
    // 弹道散飞陨石(cs_emit mAng随机), 观感=多颗残骸拼图+"辉光球与石块分离"
    // (不同个体); ⚠mesh陨石特写warmup被钳4帧(L5246) → emitRate必须≥15
    // (4帧×15/60=1.0颗准时出生); cs_emit vfxF8块(vfxF=0+posY<100)→弹道×0.3
    // 微漂(51-102px/s)→4帧移动<7px画内, 单颗稳定展示形态+辉光+火花拖尾
    // #1699R8(风主#8039: 残骸拼图观感残留): R7给maxParticles=2但成熟推进循环
    // (L5264, 首颗age≥0.8s前一直update)在4帧warmup后继续以15/s补发射 → 采集帧
    // 恒有2颗(1颗成熟带辉光+1颗fresh=裸岩/裸光球错位), vision证hv6残骸拼图仍在。
    // maxParticles=1: 子粒子拖尾火花(type4)不占配额(cs_physics extra.z=0), 单颗
    // 陨石(本体+双层辉光融合本体+火花拖尾)稳定展示至age0.8s
    if (type == 8 && texIdx >= 4 && (testFlags_ & 0x400) == 0) {
        ec.emitRate = 15.0f;
        ec.maxParticles = 1;
    }
    // #1699R5: testFlags bit10(0x400) — 陨石弹道场景: 顶部错相发射多颗+重力下落,
    // warmup内首颗触地爆裂 — 验证飞行拖尾火星(L586 spawn链)与落地爆炸(L1730)视觉
    if (type == 8 && (testFlags_ & 0x400) != 0) {
        ec.shape = EmitterShape::Box;
        ec.posY = 190.0f;                      // FBO上半部 (地面≈-256)
        ec.sizeX = 90.0f; ec.sizeY = 10.0f; ec.sizeZ = 40.0f;
        ec.dirY = -1.0f;                       // 竖直下落
        ec.speedOverride = 300.0f;             // 初速300px/s + 重力加速 (拖尾可拍)
        // #1699R8(实测vy=+150陨石升天→永不触地永不爆炸): 旧-1.0被CPU当作真实
        // 质量覆盖(L1307: >-999即生效) = 负质量浮力上升(cs_physics L279 gravity
        // 取反+980), 注释"类型默认"意图与实现不符; 正确哨兵=-999。
        // hv6/7/9强fall-alignment(approach3.0-3.4拉向-700~-900px/s)压过+980浮力
        // 仍能落地, hv8轻柔approach(1.1拉向-498)输给浮力→升到+420回收框消失。
        // -999=用类型默认质量0.1(正) → 重力正常向下+approach接管终端坠速
        ec.massOverride = -999.0f;             // 类型默认质量 → 重力生效
        ec.emitRate = 8.0f;                    // #1699R8: 每7.5帧错相1颗 — 落地间隔
                                               // 0.125s << 最短爆裂寿命0.2s, 任意采集
                                               // 帧必有1-3处新鲜爆裂在窗(抗时序抖动)
        ec.maxParticles = 10;                  // 预留爆炸火星配额(子粒子不占配额)
        ec.lifeOverride = 12.0f;
    }
    // v58烟雾: 长寿命生消淡入太慢(25%寿命), 单粒子测试用短寿命(8s×25%=2s淡入)
    if (type == 12) ec.lifeOverride = 8.0f;
    ec.textureIndex = texIdx;
    ec.sizeOverride = size;
    // 颜色
    if (hue < 0.0f) {
      ec.colorHue = -1.0f; ec.colorSaturation = -1.0f; ec.colorLightness = -1.0f;
    } else {
      ec.colorHue = hue; ec.colorSaturation = 0.8f; ec.colorLightness = lit;
    }
    ec.colorAlpha = 1.0f;
    // vfx参数 — 使用类型默认值 (权威来源: getDefaultVfx*; 禁硬编码)
    float defA, defB, defC;
    getDefaultVfx((ParticleType)type, defA, defB, defC);
    ec.vfxA = defA; ec.vfxB = defB; ec.vfxC = defC;
    ec.vfxD = getDefaultVfxD((ParticleType)type);
    ec.vfxE = getDefaultVfxE((ParticleType)type);
    ec.vfxF = getDefaultVfxF((ParticleType)type);
    if (type == 5) ec.vfxF = 0.0f; // 单鸟特写: 不飞走
    // #1675: 测试override — vfxA/B/C(setTypeVfxForTest路径) + 火焰喷射方向vfxE
    if (testVfxA_ >= 0.0f) ec.vfxA = testVfxA_;
    if (testVfxB_ >= 0.0f) ec.vfxB = testVfxB_;
    if (testVfxC_ >= 0.0f) ec.vfxC = testVfxC_;
    if (type == 10 && testVfxE_ >= 0.0f) {
        ec.vfxE = testVfxE_;
        // #1686i: 喷射方向θ(0~360°,0=上,顺时针) → 发射初速方向 (sinθ,cosθ)
        float jetRad = std::clamp(testVfxE_, 0.0f, 360.0f) * 3.14159265f / 180.0f;
        ec.dirX = sinf(jetRad);
        ec.dirY = cosf(jetRad);
    }
    // per-emitter 光照/各向异性/法线参数 (test override)
    ec.lightDirRoll = tLightRoll;
    ec.lightDirPitch = tLightPitch;
    ec.lightDirStr = tLightStr;
    // R9n76: 环境光系数test override (全黑验证用例amb=0; -1=用UI值)
    ec.envAmbientCoef = (testEnvAmbientCoef_ >= 0.0f) ? testEnvAmbientCoef_ : envAmbientCoef_;
    ec.anisoR = tAnisoR; ec.anisoG = tAnisoG; ec.anisoB = tAnisoB; ec.anisoStrength = tAnisoS;
    ec.normalMapEnabled = normalMapEnabled_;
    ec.normalStrength = normalStrength_;
    // #1699R3: testFlags bit8(0x100) — 鱼群mode4水波折射验收:
    // 固定位置发射器+水波透视vfxE=1 + 合成高度场快照(正弦波) —
    // 与关闭折射(同用例testFlags=0)渲染做像素差, 验证VS折射管线真实生效
    if (type == 6 && (testFlags_ & 0x300) != 0) {
      // #1699R6h9: fish_refract对照隔离 — 0x100(折射开)与0x200(折射关)使用
      // 完全相同的发射参数(mode4固定位置+vfxE=1), 唯一差异=GL水波sim折射:
      //   0x100: rippleStepSim注入波场+uRippleE.z=1 → 折射生效
      //   0x200: 无波场注入+uRippleE.z=0 → 无折射 (像素基线)
      // 旧testFlags=0基线混入vfxE/发射位置差异, diff是假阳性。
      ec.emitPositionMode = 4;
      ec.vfxE = 1.0f;
      // #1699R7: 单鱼折射验收 — 特写默认emitRate=60/s在45帧warmup出生~45条
      // 459px大鱼, mode4出生深度随机散布→错位叠成"碎块拼图"毁掉形态验收;
      // 1.5/s→1条完整锦鲤俯视+折射形变, diff覆盖面积仍>0.4%判据
      // R9n99m6: 1.5→15 (泊松诊断: 期望1.1条→P(0条)≈33%波动=on帧随机没鱼实锤,
      //          10条确定性有鱼; diff判据只看像素差异与形态无关)
      // R12e: testFlags 0x400=单鱼形态验收 (emitRate 1.5+maxP=2, 45帧期望0.9条
      //  +0x100同帧注入确定性3drops波场) — 多鱼叠加图不可做形态目检, 单鱼图
      //  auto_test_fish_refract_single.png 供多模态验收折射扭曲形态
      if (testFlags_ & 0x400) { ec.emitRate = 1.5f; ec.maxParticles = 2; }
      else { ec.emitRate = 15.0f; ec.maxParticles = 12; }
    }
    g_particleSystem->addEmitter(ec);
    if (type == 6 && (testFlags_ & 0x100) != 0) {
      // #1699R6h9: 折射验收波场由 rippleStepSim(testOn) 注入 (GL自有水波sim:
      // 边沿一次性3 drops+12 updateSim), 不再合成CPU高度场快照。
      // perturbance=0.12 与老合成链路同值 (diff可测量级); 透视0.8同旧vfxE。
      // R14: testFlags 0x800=风浪折射通道验收 — 满风windAmp=0.9+固定归一风向
      // (0.868,0.496)+固定windPhase=37, 与0x100(windAmp=0)唯一差异=风生微波;
      // sim drops注入两用例完全相同 → diff(wind,calm)=风浪贡献的纯净测量
      float wAmpT = ((testFlags_ & 0x800) != 0) ? 0.9f : 0.0f;
      g_particleSystem->setRippleWindParams(0.8f, 0.12f, 0.868f, 0.496f, wAmpT,
                                            1.2f, 37.0f, 0.5f, 0.0f);
    }

    // 设置环境: 无风、大边界, 确保粒子不飞出画面
    Environment &env = g_particleSystem->getEnvironment();
    env.windBaseX = 0.0f; env.windBaseY = 0.0f; env.windBaseZ = 0.0f;
    env.windTurbulence = 0.0f;
    // #1655: per-emitter 风也置零 (否则缩略图粒子被默认风力吹飞)
    {
      EmitterConfig &em = g_particleSystem->getEmitter(
          g_particleSystem->getEmitterCount() - 1);
      em.windBaseX = 0.0f;
      em.windBaseY = 0.0f;
      em.windTurbulence = 0.0f;
    }
    env.breezeWindX = 0.0f; env.breezeWindY = 0.0f;
    env.airwaveWindX = 0.0f; env.airwaveWindY = 0.0f;
    env.boundMinX = -(float)w; env.boundMaxX = (float)w;
    env.boundMinY = -(float)h; env.boundMaxY = (float)h;
    env.boundMinZ = -800.0f; env.boundMaxZ = 800.0f;
    // #1679 飞鸟: 单粒子特写必须停在画面中心。
    // CS 飞鸟块会朝 bounds 内目标加速; 旧代码只缩了 XY、Z 仍是 ±800,
    // 俯视下 Z 映到屏幕 Y, 1秒 warmup 后鸟飞出画面只剩碎渣。
    // #1699 鱼群(type6): 同样缩框+vfxF=0 — cruise巡航会让鱼游出512特写画面
    // #1699R1 雪雹陨(type8): 60帧warmup内陨石初速170-340px/s+落体加速远超512画面,
    // flake上飘/冰雹落地弹出 — 不缩框则特写全部飘走(coverage≈0假阴性)
    if (type == 5 || type == 6 || type == 8) {
      bool boltMeshFam = (type == 8 && texIdx >= 4);
      // #1699R3c: 鱼群编队特写(fsv7-9) 40成员 meanR≈75px+成员体长 → 框±250;
      // 单鱼(fsv0-6)vfxF=0停在原点 ±40 即可
      bool fishSchool = (type == 6 && texIdx >= 7);
      // #1699R6: 单鱼bounds ±40→±260 — 构图回中posX偏移达-118px(whale),
      // 出界±40会导致粒子出生即被CS清除(fsv1-6 coverage=0假阴性);
      // vfxF=0钳速 → 大bounds无游走风险, 仅防极端
      env.boundMinX = fishSchool ? -250.0f
                    : boltMeshFam ? -420.0f
                    : (type == 6) ? -260.0f : -40.0f;
      env.boundMaxX = fishSchool ?  250.0f
                    : boltMeshFam ?  420.0f
                    : (type == 6) ?  260.0f :  40.0f;
      env.boundMinY = fishSchool ? -250.0f
                    : boltMeshFam ? -420.0f
                    : (type == 6) ? -260.0f : -40.0f;
      env.boundMaxY = fishSchool ?  250.0f
                    : boltMeshFam ?  420.0f
                    : (type == 6) ?  260.0f :  40.0f;
      env.boundMinZ = fishSchool ? -120.0f
                    : boltMeshFam ? -420.0f
                    : (type == 6) ? -260.0f : -40.0f;
      env.boundMaxZ = fishSchool ?  120.0f
                    : boltMeshFam ?  420.0f
                    : (type == 6) ?  260.0f :  40.0f;
      // vfxF=飞行速度倍率; 0 → CS 把 maxSpd 钳成 0, 停在原点仍扇翅/摆尾
      // (school特写不钳 — 群游巡航语义必须活着)
      if (!fishSchool) {
        EmitterConfig &emB = g_particleSystem->getEmitter(
            g_particleSystem->getEmitterCount() - 1);
        emB.vfxF = 0.0f;
        // #1699R8: mesh陨石特写静态展台 — viewParams.w上传(cs_physics boltStatic
        // 坠落对齐/重力全关 + cs_emit spdM=0), 治"光球与岩体分离"残骸拼图。
        // ⚠仅非弹道: 0x400弹道场景(重力下落+触地爆裂验收)必须排除
        if (type == 8 && (testFlags_ & 0x400) == 0) emB.closeupStatic = 1.0f;
      }
    }
    env.groundY = -(float)h;
    // #1699R5: 0x400陨石弹道场景 — 地面锚定FBO内底部(默认-(h)在画外→爆炸不可见)
    if (type == 8 && (testFlags_ & 0x400) != 0) env.groundY = -236.0f;
    env.viewScale = 1.0f;
    env.viewPivotX = 0.0f; env.viewPivotY = 0.0f;
    env.viewDeltaX = 0.0f; env.viewDeltaY = 0.0f;

    // 帧循环warmup: 推进GPU物理到成熟态 (翅膀扇动等)
    // warmupFrames@60Hz, 0=不预热(直接渲染当前态)
    uint32_t atlasTex = g_particleTextures->getTextureHandle();
    int kWarmupFrames = warmupFrames > 0 ? warmupFrames : 0;
    // 冰雹/陨石mesh(hv4-9): 坠落物理特写钳短warmup(≤4帧, 移动<12px留画内)
    // #1699R5: 0x400弹道场景例外 — 必须完整warmup让陨石飞行/触地爆炸按时序发生
    bool meteorBallistic = (type == 8 && (testFlags_ & 0x400) != 0);
    if (type == 8 && texIdx >= 4 && !meteorBallistic)
        kWarmupFrames = std::min(kWarmupFrames, 4);
    const float kDt = 1.0f / 60.0f;
    for (int i = 0; i < kWarmupFrames; i++) {
      pBindFBO(GL_FRAMEBUFFER, s_fbo);
      glViewport(0, 0, w, h);
      glClearColor(0, 0, 0, 0);
      glClear(GL_COLOR_BUFFER_BIT | 0x00000100 /*GL_DEPTH_BUFFER_BIT*/);
      g_particleSystem->update(kDt);
      g_particleSystem->render(atlasTex);
      pBindFBO(GL_FRAMEBUFFER, 0);
    }

    // 最终采集帧: 清除FBO后 update+render (warmup=0时也保证粒子已发射)
    // #1699R3c 治本: emit首粒子时机随机(0~60帧, rnd按绝对帧漂移) — 采集时粒子可能
    // age<0.66s → birthFade≈0 → 特写随机全黑(实测flake endFade在0.03~1.0随机)。
    // 治本: 采集前推进物理直到首活粒子成熟(age≥0.8s>0.66淡入窗口), 上限150帧(2.5s)。
    // 陨石/冰雹弹道由放宽的±420回收框容纳(fcc粒子oob即回收, 见下emit框配置)。
    // #1699R5: 0x400弹道场景跳过mature推进 — age≥0.8s判据会把时序推过爆炸窗口
    // (首颗0.62s触地, 推进0.8s时火星已灭/次颗错相全乱), 弹道时序由warmup精确控制
    if (!meteorBallistic) {
      for (int k = 0; k < 150; k++) {
        float pdChk[24] = {0};
        bool mature = false;
        if (g_particleSystem->readFirstAliveParticle(pdChk, 10000) >= 0) {
          float ageS = pdChk[10] - pdChk[7]; // initLife(rotation.z) - life(velLife.w)
          if (ageS >= 0.8f) mature = true;
        }
        // R9n101: 空池必须继续推进 (旧else mature=true与注释"继续推进发射"矛盾) —
        // cs_emit首发射随机延迟0~60帧, 立即break让采集帧撞上未出生/刚出生粒子
        // (age≈0.017 < birthFade窗0.66) → 特写全黑假阴性 (bolt_hv5-8黑屏根因,
        // dbg22 birthFade=0全黑实锤; hv4/hv9仅因随机相位早才幸免)
        if (mature) break;
        pBindFBO(GL_FRAMEBUFFER, s_fbo);
        glViewport(0, 0, w, h);
        glClear(GL_COLOR_BUFFER_BIT | 0x00000100);
        g_particleSystem->update(kDt);
        g_particleSystem->render(atlasTex);
      }
    }
    pBindFBO(GL_FRAMEBUFFER, s_fbo);
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT | 0x00000100);
    g_particleSystem->update(kDt);
    g_particleSystem->render(atlasTex);

    typedef void (*PFNglFinish)(void);
    static PFNglFinish pFinish = (PFNglFinish)glfwGetProcAddress("glFinish");
    if (pFinish) pFinish();

    // DEBUG: 渲染后读取粒子状态 (位置/大小/生命)
    {
        float pd[24] = {0};
        int pidx = g_particleSystem->readFirstAliveParticle(pd, 10000);
        if (pidx >= 0) {
            fprintf(stderr, "[auto-test-dbg] particle idx=%d pos=(%.1f,%.1f,%.1f) size=%.1f vel=(%.1f,%.1f,%.1f) life=%.2f initLife=%.2f rot=(%.2f,%.2f) tc=(%.0f,%.0f,%.0f,%.2f) extra=(alpha=%.3f,em=%.0f,quota=%.1f,ph=%.1f)\n",
                    pidx, pd[0], pd[1], pd[2], pd[3], pd[4], pd[5], pd[6], pd[7], pd[10], pd[8], pd[9],
                    pd[16], pd[17], pd[18], pd[19], pd[20], pd[21], pd[22], pd[23]);
        } else {
            fprintf(stderr, "[auto-test-dbg] NO ALIVE PARTICLE after render!\n");
        }
        // #1699R5: 全池alive按type统计 — 陨石拖尾/爆炸火星(type4) spawn链验证
        int tCounts[17] = {0};
        float t4info[8];
        float t8info[8];
        g_particleSystem->debugScanTypeCounts(tCounts, t4info, t8info);
        fprintf(stderr, "[auto-test-dbg] scan: alive4=%d alive6=%d alive7=%d alive8=%d alive13=%d | first4 idx=%.0f pos=(%.1f,%.1f) size=%.1f life=%.2f tex=%.0f vel=(%.1f,%.1f)\n",
                tCounts[4], tCounts[6], tCounts[7], tCounts[8], tCounts[13],
                t4info[0], t4info[1], t4info[2], t4info[3], t4info[4],
                t4info[5], t4info[6], t4info[7]);
        if (tCounts[8] > 0)
            fprintf(stderr, "[auto-test-dbg] first8 idx=%.0f pos=(%.1f,%.1f) size=%.1f life=%.2f hv=%.0f vel=(%.1f,%.1f)\n",
                    t8info[0], t8info[1], t8info[2], t8info[3], t8info[4],
                    t8info[5], t8info[6], t8info[7]);
    }

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, 0x1908, GL_UNSIGNED_BYTE, pixelBuffer);
    // #1699R6: GL原点左下, glReadPixels行序=底→顶, 而PNG行序=顶→底 →
    // 所有auto-test PNG整体上下颠倒(历史鱼/陨石特写图全部中招: 背鳍朝下/
    // countershading反向, 误导多轮vision判决)。垂直翻转回正:
    // 视觉验收以正立图为准; coverage/avgRGB/ASCII统计不受行序影响。
    {
        std::vector<unsigned char> rowTmp((size_t)w * 4);
        for (int yl = 0; yl < h / 2; yl++) {
            unsigned char* rowA = pixelBuffer + (size_t)yl * w * 4;
            unsigned char* rowB = pixelBuffer + (size_t)(h - 1 - yl) * w * 4;
            memcpy(rowTmp.data(), rowA, (size_t)w * 4);
            memcpy(rowA, rowB, (size_t)w * 4);
            memcpy(rowB, rowTmp.data(), (size_t)w * 4);
        }
    }
    pBindFBO(GL_FRAMEBUFFER, 0);

    // 恢复emitter状态 + 视角 + 展示模式
    g_particleSystem->clearEmitters();
    g_particleSystem->killAllParticles();
    g_particleSystem->setEmitters(savedEmitters);
    if (type == 16 || type == 5 || type == 6 || type == 8) {
      viewAngle_ = savedViewAngle;
      g_particleSystem->setViewAngle(savedViewAngle);
      g_particleSystem->setInsectDisplayMode(savedDispMode);
    }
  }
  return true;
#else
  if (!ensureFBO(w, h))
    return false;
  myGlBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
  glViewport(0, 0, w, h);
  glClearColor(0, 0, 0, 0);
  glClear(GL_COLOR_BUFFER_BIT);
  g_particleSystem->setScreenSize(w, h);
  screenW_ = w;
  screenH_ = h;
  g_particleSystem->setTestSeed(testSeed_);
  g_particleSystem->setTestLifeRatio(testLifeRatio_); // #7934: 快熄灭态注入
  g_particleSystem->injectSingleParticle(type, texIdx, hue, lit, size, 0.0f,
                                         rollDeg, pitchDeg);

  // === auto-test 参数 override (per-type, 不再写全局) ===
  if (testVfxA_ >= 0.0f || testVfxB_ >= 0.0f || testVfxC_ >= 0.0f) {
    float curA, curB, curC;
    getDefaultVfx((ParticleType)type, curA, curB, curC);
    g_particleSystem->setTypeVfxForTest(type,
                                        testVfxA_ >= 0.0f ? testVfxA_ : curA,
                                        testVfxB_ >= 0.0f ? testVfxB_ : curB,
                                        testVfxC_ >= 0.0f ? testVfxC_ : curC);
  }
  // per-type光照 (test override → typeLight_数组, renderOnly的shader从uTypeLight[type]读取)
  {
    float tLR = (testLightRoll_ >= -360.0f && testLightRoll_ != -999.0f) ? testLightRoll_ : lightDirRoll_;
    float tLP = (testLightRoll_ >= -360.0f && testLightRoll_ != -999.0f) ? testLightPitch_ : lightDirPitch_;
    float tLS = (testLightRoll_ >= -360.0f && testLightRoll_ != -999.0f) ? testLightStr_ : lightDirStr_;
    // #1699R9n76: 环境光系数test override (全黑验证用例 lr/lp/ls=0+amb=0)
    float tAmb = (testEnvAmbientCoef_ >= 0.0f) ? testEnvAmbientCoef_ : envAmbientCoef_;
    g_particleSystem->setTypeLightForTest(type, tLR, tLP, tLS, tAmb);
    // per-type各向异性/法线
    float fR = 0, fG = 0, fB = 0, fS = 0;
    if (testAnisoEn_) { fR = testAnisoR_; fG = testAnisoG_; fB = testAnisoB_; fS = testAnisoStr_; }
    else if (anisoMode_ >= 1) { fR = anisoR_; fG = anisoG_; fB = anisoB_; fS = anisoStrength_; }
    g_particleSystem->setTypeAnisoForTest(type, fR, fG, fB, fS);
    g_particleSystem->setTypeNormalForTest(type, normalMapEnabled_ ? 1.0f : 0.0f, normalStrength_);
  }
  if (testEnvTime_ >= 0.0f) {
    g_particleSystem->setEnvTimeForTest(testEnvTime_);
  }
  // 单次渲染 (避免累积导致alpha错误)
  g_particleSystem->renderOnly(g_particleTextures->getTextureHandle());
  lastSingleParticleGpuMs_ = 0;
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(0, 0, w, h, 0x80E1, GL_UNSIGNED_BYTE, pixelBuffer); // GL_BGRA
  myGlBindFramebuffer(GL_FRAMEBUFFER, 0);
  return true;
#endif
}

// ============================================================================
// benchmarkScenarioMs — #1699R3c 帧率基准(#8090 "4000fps→50fps" 定位)
// 满编稳态场景实测: emitter持续发射→warmup进稳态→连续N帧 update+render 完整
// GPU管线(物理CS+渲染pass, 无readback干扰), glFinish后取墙钟 → 平均帧毫秒。
// 与鸟(t5,成熟管线)同法对照 → 鱼群(t6)/雪雹陨(t8)的场景间ms差=新特效真实成本。
// FBO: 函数内static自建(同renderSingleParticleToPixels模式, RGBA8+DEPTH32F)。
// ============================================================================
float ParticleUI::benchmarkScenarioMs(int type, int texIdx, int count, float emitRate,
                                      int warmupFrames, int measureFrames,
                                      int bw, int bh, bool water) {
  if (!g_particleSystem) return -1.0f;
  const int w = bw > 0 ? bw : 512, h = bh > 0 ? bh : 512;
  // #1762(帧率#8314-5): water=true → 全水域mask+水波emitter激活 — 复刻用户真实
  // 水景(鱼+水波+折射): VS/FS折射采样+水下变暗+强制俯视+CS mask限域全链路热路径。
  // 水波ring粒子(type15)同时渲染 = 用户场景同款(开了水波特效)。
  static uint8_t s_allWater[64 * 64];
  if (water) memset(s_allWater, 255, sizeof(s_allWater));

  // 自建FBO (静态保持+按尺寸重建, 与特写渲染FBO相互独立避免状态互踩)
  typedef void (*GLGenFramebuffersProc)(int, unsigned int *);
  typedef void (*GLDeleteFramebuffersProc)(int, const unsigned int *);
  typedef void (*GLBindFramebufferProc)(unsigned int, unsigned int);
  typedef void (*GLFramebufferTexture2DProc)(
      unsigned int, unsigned int, unsigned int, unsigned int, int);
  static GLGenFramebuffersProc bGenFBO =
      (GLGenFramebuffersProc)glfwGetProcAddress("glGenFramebuffers");
  static GLDeleteFramebuffersProc bDelFBO =
      (GLDeleteFramebuffersProc)glfwGetProcAddress("glDeleteFramebuffers");
  static GLBindFramebufferProc bBindFBO =
      (GLBindFramebufferProc)glfwGetProcAddress("glBindFramebuffer");
  static GLFramebufferTexture2DProc bFBOTexture =
      (GLFramebufferTexture2DProc)glfwGetProcAddress("glFramebufferTexture2D");
  if (!bGenFBO || !bBindFBO || !bFBOTexture)
    return -1.0f;

  static unsigned int b_fbo = 0, b_fboTex = 0, b_fboDepth = 0;
  static int b_fboW = 0, b_fboH = 0;
  if (b_fboW != w || b_fboH != h) {
    if (b_fboTex) { glDeleteTextures(1, &b_fboTex); b_fboTex = 0; }
    if (b_fboDepth) { glDeleteTextures(1, &b_fboDepth); b_fboDepth = 0; }
    if (b_fbo && bDelFBO) { bDelFBO(1, &b_fbo); b_fbo = 0; }
    b_fboW = w; b_fboH = h;
  }
  if (!b_fbo) {
    bGenFBO(1, &b_fbo);
    glGenTextures(1, &b_fboTex);
    glBindTexture(GL_TEXTURE_2D, b_fboTex);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x8058, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenTextures(1, &b_fboDepth);
    glBindTexture(GL_TEXTURE_2D, b_fboDepth);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x88F0 /*GL_DEPTH_COMPONENT32F*/, w, h, 0,
                 0x1902 /*GL_DEPTH_COMPONENT*/, GL_FLOAT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    bBindFBO(GL_FRAMEBUFFER, b_fbo);
    bFBOTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, b_fboTex, 0);
    bFBOTexture(GL_FRAMEBUFFER, 0x8D00 /*GL_DEPTH_ATTACHMENT*/, GL_TEXTURE_2D,
                b_fboDepth, 0);
    bBindFBO(GL_FRAMEBUFFER, 0);
  }

  // 特写环境隔离 (同 renderSingleParticleToPixels: 天气型mesh粒子被atmos mask
  // 整体discard会造成假负载, 必须清mask)
  g_particleSystem->clearAtmosMask();
  g_particleSystem->clearGroundMask();
  g_particleSystem->clearWaterMask();
  std::vector<EmitterConfig> savedEmitters = g_particleSystem->getEmitters();
  g_particleSystem->clearEmitters();
  g_particleSystem->killAllParticles();
  // #1762(帧率#8314-5): water=true → 全水域mask(uvLocal直通)+水波emitter
  // (emitRate>0 → queryRippleActive=true → uRippleE.z=1折射全链路+水波ring粒子渲染)
  if (water) {
    g_particleSystem->setWaterMask(s_allWater, 64, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0.0f, true);
    EmitterConfig rc;
    rc.type = ParticleType::Ripple;
    rc.shape = EmitterShape::Box;
    rc.posX = 0.0f; rc.posY = 0.0f; rc.posZ = 0.0f;
    rc.sizeX = 800.0f; rc.sizeY = 600.0f; rc.sizeZ = 100.0f;
    rc.emitRate = 12.0f;
    rc.maxParticles = 64;
    g_particleSystem->addEmitter(rc);
  }

  // 满编 emitter: 真实默认物理 (speed/mass/life全默认 — 下落/爆炸/巡航全走真实路径)
  EmitterConfig ec;
  ec.type = (ParticleType)type;
  ec.shape = EmitterShape::Box;
  ec.posX = 0.0f; ec.posY = 0.0f; ec.posZ = 0.0f;
  ec.sizeX = 800.0f; ec.sizeY = 600.0f; ec.sizeZ = 300.0f; // 全屏域出生
  ec.emitRate = emitRate;
  ec.maxParticles = count;
  ec.dirX = 1.0f; ec.dirY = 0.0f; ec.dirZ = 0.0f;
  // speedOverride/massOverride/lifeOverride 保持默认(-1/-999/-1)=类型默认
  ec.textureIndex = texIdx;
  float defA, defB, defC;
  getDefaultVfx((ParticleType)type, defA, defB, defC);
  ec.vfxA = defA; ec.vfxB = defB; ec.vfxC = defC;
  ec.vfxD = getDefaultVfxD((ParticleType)type);
  ec.vfxE = getDefaultVfxE((ParticleType)type);
  ec.vfxF = getDefaultVfxF((ParticleType)type);
  g_particleSystem->addEmitter(ec);

  Environment &env = g_particleSystem->getEnvironment();
  env.windBaseX = 0.0f; env.windBaseY = 0.0f; env.windBaseZ = 0.0f;
  env.windTurbulence = 0.0f;
  env.breezeWindX = 0.0f; env.breezeWindY = 0.0f;
  env.airwaveWindX = 0.0f; env.airwaveWindY = 0.0f;
  env.boundMinX = -500.0f; env.boundMaxX = 500.0f;
  env.boundMinY = -400.0f; env.boundMaxY = 400.0f;
  env.boundMinZ = -250.0f; env.boundMaxZ = 250.0f;
  env.groundY = -600.0f; env.viewScale = 1.0f;
  env.viewPivotX = 0.0f; env.viewPivotY = 0.0f;
  env.viewDeltaX = 0.0f; env.viewDeltaY = 0.0f;
  g_particleSystem->setScreenSize(w, h);
  screenW_ = w;
  screenH_ = h;

  uint32_t atlasTex = g_particleTextures->getTextureHandle();
  const float kDt = 1.0f / 60.0f;
  for (int i = 0; i < warmupFrames; i++) {
    bBindFBO(GL_FRAMEBUFFER, b_fbo);
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT | 0x00000100 /*GL_DEPTH_BUFFER_BIT*/);
    g_particleSystem->update(kDt);
    g_particleSystem->render(atlasTex);
  }
  bBindFBO(GL_FRAMEBUFFER, 0);

  typedef void (*PFNglFinish)(void);
  static PFNglFinish pFinish = (PFNglFinish)glfwGetProcAddress("glFinish");
  auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < measureFrames; i++) {
    bBindFBO(GL_FRAMEBUFFER, b_fbo);
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT | 0x00000100);
    g_particleSystem->update(kDt);
    g_particleSystem->render(atlasTex);
  }
  if (pFinish) pFinish();
  auto t1 = std::chrono::steady_clock::now();
  bBindFBO(GL_FRAMEBUFFER, 0);

  double totalMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
  float avgMs = (float)(totalMs / (double)measureFrames);

  // 恢复现场
  g_particleSystem->clearEmitters();
  g_particleSystem->killAllParticles();
  g_particleSystem->clearWaterMask();   // #1762: water基准的水域mask不复位会污染后续用例
  g_particleSystem->setEmitters(savedEmitters);
  return avgMs;
}

// ============================================================================
// renderWorleyBillboardTest — 静止2D quad直接跑worley2D着色
// 创建独立的GLSL程序, 渲染全屏quad, 用6个不同uTime值各保存一帧PNG
// 完全排除粒子物理/3D变换, 纯验证worley2D的uTime动画
// ============================================================================
void ParticleUI::renderWorleyBillboardTest() {
  if (!g_particleSystem) return;

  // 获取GL函数指针
  typedef unsigned int GLuint; typedef int GLint; typedef char GLchar;
  typedef GLuint (*PFN_glCreateShader)(unsigned int);
  typedef GLuint (*PFN_glCreateProgram)(void);
  typedef void (*PFN_glShaderSource)(GLuint, int, const GLchar**, const int*);
  typedef void (*PFN_glCompileShader)(GLuint);
  typedef void (*PFN_glAttachShader)(GLuint, GLuint);
  typedef void (*PFN_glLinkProgram)(GLuint);
  typedef void (*PFN_glGetProgramiv)(GLuint, unsigned int, GLint*);
  typedef void (*PFN_glGetShaderInfoLog)(GLuint, int, int*, char*);
  typedef void (*PFN_glUseProgram)(GLuint);
  typedef GLint (*PFN_glGetUniformLocation)(GLuint, const char*);
  typedef void (*PFN_glUniform1f)(GLint, float);
  typedef void (*PFN_glUniform3fv)(GLint, int, const float*);
  typedef void (*PFN_glUniform2f)(GLint, float, float);
  typedef void (*PFN_glClearColor)(float, float, float, float);
  typedef void (*PFN_glClear)(unsigned int);
  typedef void (*PFN_glDrawArrays)(unsigned int, int, int);
  typedef void (*PFN_glViewport)(int, int, int, int);
  typedef void (*PFN_glReadPixels)(int, int, int, int, unsigned int, unsigned int, void*);
  typedef void (*PFN_glDeleteProgram)(GLuint);
  typedef void (*PFN_glDeleteShader)(GLuint);

  static PFN_glCreateShader pCreateShader = (PFN_glCreateShader)glfwGetProcAddress("glCreateShader");
  static PFN_glCreateProgram pCreateProgram = (PFN_glCreateProgram)glfwGetProcAddress("glCreateProgram");
  static PFN_glShaderSource pShaderSource = (PFN_glShaderSource)glfwGetProcAddress("glShaderSource");
  static PFN_glCompileShader pCompileShader = (PFN_glCompileShader)glfwGetProcAddress("glCompileShader");
  static PFN_glAttachShader pAttachShader = (PFN_glAttachShader)glfwGetProcAddress("glAttachShader");
  static PFN_glLinkProgram pLinkProgram = (PFN_glLinkProgram)glfwGetProcAddress("glLinkProgram");
  static PFN_glGetProgramiv pGetProgramiv = (PFN_glGetProgramiv)glfwGetProcAddress("glGetProgramiv");
  static PFN_glGetShaderInfoLog pInfoLog = (PFN_glGetShaderInfoLog)glfwGetProcAddress("glGetShaderInfoLog");
  static PFN_glUseProgram pUseProgram = (PFN_glUseProgram)glfwGetProcAddress("glUseProgram");
  static PFN_glGetUniformLocation pGetULoc = (PFN_glGetUniformLocation)glfwGetProcAddress("glGetUniformLocation");
  static PFN_glUniform1f pUniform1f = (PFN_glUniform1f)glfwGetProcAddress("glUniform1f");
  static PFN_glUniform3fv pUniform3fv = (PFN_glUniform3fv)glfwGetProcAddress("glUniform3fv");
  static PFN_glUniform2f pUniform2f = (PFN_glUniform2f)glfwGetProcAddress("glUniform2f");
  static PFN_glClearColor pClearColor = (PFN_glClearColor)glfwGetProcAddress("glClearColor");
  static PFN_glClear pClear = (PFN_glClear)glfwGetProcAddress("glClear");
  static PFN_glDrawArrays pDrawArrays = (PFN_glDrawArrays)glfwGetProcAddress("glDrawArrays");
  static PFN_glViewport pViewport = (PFN_glViewport)glfwGetProcAddress("glViewport");
  static PFN_glReadPixels pReadPixels = (PFN_glReadPixels)glfwGetProcAddress("glReadPixels");
  static PFN_glDeleteProgram pDelProg = (PFN_glDeleteProgram)glfwGetProcAddress("glDeleteProgram");
  static PFN_glDeleteShader pDelShader = (PFN_glDeleteShader)glfwGetProcAddress("glDeleteShader");

  if (!pCreateShader || !pCreateProgram || !pDrawArrays || !pReadPixels) {
    fprintf(stderr, "[bb-test] GL functions not available\n");
    return;
  }

  const char* vsSrc =
    "#version 430\n"
    "out vec2 vUV;\n"
    "void main(){\n"
    "  vec2 p[4]=vec2[4](vec2(-1,-1),vec2(1,-1),vec2(-1,1),vec2(1,1));\n"
    "  vec2 u[4]=vec2[4](vec2(0,0),vec2(1,0),vec2(0,1),vec2(1,1));\n"
    "  vUV=u[gl_VertexID];\n"
    "  gl_Position=vec4(p[gl_VertexID],0,1);\n"
    "}\n";

  const char* fsSrc =
    "#version 430\n"
    "in vec2 vUV;\n"
    "out vec4 fragColor;\n"
    "uniform float uTime;\n"
    "uniform vec3 uColor;\n"
    "uniform vec2 uScreen;\n"
    // worley2D — 与particle_shaders.h完全一致的实现
    "vec3 worleyPermute(vec3 x){ return mod((34.0*x+1.0)*x, 289.0); }\n"
    "vec2 worley2D(vec2 P, float jitter){\n"
    "  float K=0.142857142857, Ko=0.428571428571;\n"
    "  vec2 Pi=mod(floor(P),289.0); vec2 Pf=fract(P);\n"
    "  vec3 oi=vec3(-1.0,0.0,1.0); vec3 of=vec3(-0.5,0.5,1.5);\n"
    "  vec3 px=worleyPermute(Pi.x+oi);\n"
    "  vec3 p=worleyPermute(px.x+Pi.y+oi);\n"
    "  vec3 ox=fract(p*K)-Ko; vec3 oy=mod(floor(p*K),7.0)*K-Ko;\n"
    "  vec3 dx=Pf.x+0.5+jitter*ox; vec3 dy=Pf.y-of+jitter*oy;\n"
    "  vec3 d1=dx*dx+dy*dy;\n"
    "  p=worleyPermute(px.y+Pi.y+oi);\n"
    "  ox=fract(p*K)-Ko; oy=mod(floor(p*K),7.0)*K-Ko;\n"
    "  dx=Pf.x-0.5+jitter*ox; dy=Pf.y-of+jitter*oy;\n"
    "  vec3 d2=dx*dx+dy*dy;\n"
    "  p=worleyPermute(px.z+Pi.y+oi);\n"
    "  ox=fract(p*K)-Ko; oy=mod(floor(p*K),7.0)*K-Ko;\n"
    "  dx=Pf.x-1.5+jitter*ox; dy=Pf.y-of+jitter*oy;\n"
    "  vec3 d3=dx*dx+dy*dy;\n"
    "  vec3 d1a=min(d1,d2); d2=max(d1,d2);\n"
    "  d2=min(d2,d3); d1=min(d1a,d2); d2=max(d1a,d2);\n"
    "  d1.xy=(d1.x<d1.y)?d1.xy:d1.yx;\n"
    "  d1.xz=(d1.x<d1.z)?d1.xz:d1.zx;\n"
    "  d1.yz=min(d1.yz,d2.yz); d1.y=min(d1.y,d1.z); d1.y=min(d1.y,d2.x);\n"
    "  return sqrt(d1.xy);\n"
    "}\n"
    "void main(){\n"
    // 与isv==8翅膀着色完全一致的worley逻辑
    "  vec2 wingPos=vUV*5.0;\n"
    "  vec2 wor1=worley2D(wingPos+vec2(uTime*2.0,uTime*1.2),1.0);\n"
    "  float flow1=smoothstep(0.50,0.02,wor1.x);\n"
    "  float glow1=pow(smoothstep(0.50,0.0,wor1.x),1.5);\n"
    "  vec2 wor2=worley2D(wingPos*1.6+vec2(-uTime*1.5,uTime*2.0)+7.0,1.0);\n"
    "  float glow2=pow(smoothstep(0.50,0.0,wor2.x),1.5);\n"
    "  float glowFlow=glow1*0.6+glow2*0.4;\n"
    "  float cellLight=1.0+glowFlow*0.60;\n"
    "  cellLight*=0.95+0.05*sin(uTime*3.0);\n"
    "  vec3 col=uColor*cellLight;\n"
    // 右半边: 输出worley原始F1值(灰度)便于分析
    "  if(vUV.x>0.5){\n"
    "    float f1=wor1.x;\n"
    "    col=vec3(f1, f1, f1);\n"
    "  }\n"
    "  fragColor=vec4(col,1.0);\n"
    "}\n";

  GLuint vs = pCreateShader(0x8B31); // GL_VERTEX_SHADER
  GLuint fs = pCreateShader(0x8B30); // GL_FRAGMENT_SHADER
  GLuint prog = pCreateProgram();

  const char* src = vsSrc;
  pShaderSource(vs, 1, &src, 0);
  pCompileShader(vs);
  src = (char*)fsSrc;
  pShaderSource(fs, 1, &src, 0);
  pCompileShader(fs);
  pAttachShader(prog, vs);
  pAttachShader(prog, fs);
  pLinkProgram(prog);

  GLint linkOk = 0;
  pGetProgramiv(prog, 0x8B82 /*GL_LINK_STATUS*/, &linkOk);
  if (!linkOk) {
    char log[512] = {0};
    pInfoLog(prog, 511, 0, log);
    fprintf(stderr, "[bb-test] shader link FAILED: %s\n", log);
    pDelShader(vs); pDelShader(fs);
    return;
  }

  // 复用已有的FBO (auto-test中的s_fbo)
  // 这里创建自己的FBO
  #ifndef GL_FRAMEBUFFER
  #define GL_FRAMEBUFFER 0x8D40
  #endif
  #ifndef GL_COLOR_ATTACHMENT0
  #define GL_COLOR_ATTACHMENT0 0x8CE0
  #endif
  #ifndef GL_TEXTURE_2D
  #define GL_TEXTURE_2D 0x0DE1
  #endif
  typedef void (*GLGenFramebuffersProc)(int, unsigned int*);
  typedef void (*GLBindFramebufferProc)(unsigned int, unsigned int);
  typedef void (*GLFramebufferTexture2DProc)(unsigned int, unsigned int, unsigned int, unsigned int, int);
  typedef void (*GLGenTexturesProc)(int, unsigned int*);
  typedef void (*GLBindTextureProc)(unsigned int, unsigned int);
  typedef void (*GLTexImage2DProc)(unsigned int, int, int, int, int, int, unsigned int, unsigned int, const void*);
  typedef void (*GLDeleteFramebuffersProc)(int, const unsigned int*);
  typedef void (*GLDeleteTexturesProc)(int, const unsigned int*);
  static GLGenFramebuffersProc pGenFBO = (GLGenFramebuffersProc)glfwGetProcAddress("glGenFramebuffers");
  static GLBindFramebufferProc pBindFBO = (GLBindFramebufferProc)glfwGetProcAddress("glBindFramebuffer");
  static GLFramebufferTexture2DProc pFBOTexture = (GLFramebufferTexture2DProc)glfwGetProcAddress("glFramebufferTexture2D");
  static GLGenTexturesProc pGenTex = (GLGenTexturesProc)glfwGetProcAddress("glGenTextures");
  static GLBindTextureProc pBindTex = (GLBindTextureProc)glfwGetProcAddress("glBindTexture");
  static GLTexImage2DProc pTexImg2D = (GLTexImage2DProc)glfwGetProcAddress("glTexImage2D");
  static GLDeleteFramebuffersProc pDelFBO = (GLDeleteFramebuffersProc)glfwGetProcAddress("glDeleteFramebuffers");
  static GLDeleteTexturesProc pDelTex = (GLDeleteTexturesProc)glfwGetProcAddress("glDeleteTextures");

  if (!pGenFBO || !pBindFBO || !pFBOTexture || !pGenTex || !pBindTex || !pTexImg2D) {
    fprintf(stderr, "[bb-test] FBO functions not available\n");
    pDelProg(prog); pDelShader(vs); pDelShader(fs);
    return;
  }

  const int bbW = 256, bbH = 256;
  unsigned int fbo = 0, tex = 0;
  pGenFBO(1, &fbo);
  pGenTex(1, &tex);
  pBindTex(GL_TEXTURE_2D, tex);
  pTexImg2D(GL_TEXTURE_2D, 0, 0x8058 /*GL_RGBA32F*/, bbW, bbH, 0, 0x1908 /*GL_RGBA*/, 0x1401 /*GL_UNSIGNED_BYTE*/, nullptr);
  pBindFBO(GL_FRAMEBUFFER, fbo);
  pFBOTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);

  // 需要绑定VAO才能drawArrays (和renderSingleParticleToPixels一样用dummyVAO)
  typedef void (*PFN_glBindVertexArray)(unsigned int);
  typedef void (*PFN_glGenVertexArrays)(int, unsigned int*);
  static PFN_glBindVertexArray pBindVAO = (PFN_glBindVertexArray)glfwGetProcAddress("glBindVertexArray");
  static PFN_glGenVertexArrays pGenVAO = (PFN_glGenVertexArrays)glfwGetProcAddress("glGenVertexArrays");
  unsigned int bbVAO = 0;
  if (pGenVAO) { pGenVAO(1, &bbVAO); }
  if (pBindVAO && bbVAO) { pBindVAO(bbVAO); }

  pViewport(0, 0, bbW, bbH);

  GLint locTime = pGetULoc(prog, "uTime");
  GLint locCol = pGetULoc(prog, "uColor");
  GLint locScr = pGetULoc(prog, "uScreen");
  float yellow[3] = {1.0f, 0.92f, 0.23f};

  float testTimes[] = {0.0f, 0.5f, 1.0f, 2.0f, 5.0f, 10.0f};
  int nTimes = 6;
  std::vector<unsigned char> bbpx(bbW * bbH * 4, 0);

  for (int ti = 0; ti < nTimes; ti++) {
    pUseProgram(prog);
    if (locTime >= 0) pUniform1f(locTime, testTimes[ti]);
    if (locCol >= 0) pUniform3fv(locCol, 1, yellow);
    if (locScr >= 0) pUniform2f(locScr, (float)bbW, (float)bbH);
    pClearColor(0, 0, 0, 0);
    pClear(0x4000 /*GL_COLOR_BUFFER_BIT*/);
    pDrawArrays(0x0005 /*GL_TRIANGLE_STRIP*/, 0, 4);
    pReadPixels(0, 0, bbW, bbH, 0x1908 /*GL_RGBA*/, 0x1401 /*GL_UNSIGNED_BYTE*/, bbpx.data());

    // 输出5个采样点的像素值
    int probes[5][2] = {{128,128}, {64,128}, {192,128}, {128,64}, {128,192}};
    fprintf(stderr, "[bb-test] t=%.1f:", testTimes[ti]);
    for (int pi = 0; pi < 5; pi++) {
      int idx = (probes[pi][1] * bbW + probes[pi][0]) * 4;
      fprintf(stderr, " p%d=(%d,%d,%d)", pi, bbpx[idx], bbpx[idx+1], bbpx[idx+2]);
    }
    fprintf(stderr, "\n");

    char path[128];
    // #1699R9d: 产物迁temp/ (根目录零临时文件规则, 与R9其他auto-test产物一致)
    snprintf(path, sizeof(path), "temp/auto_test_bb_t%.1f.png", testTimes[ti]);
    stbi_write_png(path, bbW, bbH, 4, bbpx.data(), bbW * 4);
    fprintf(stderr, "[bb-test] saved %s\n", path);
  }

  pBindFBO(GL_FRAMEBUFFER, 0);
  pDelTex(1, &tex);
  pDelFBO(1, &fbo);
  pDelProg(prog); pDelShader(vs); pDelShader(fs);
}

// 从水波slot读取参数, 不依赖当前编辑slot
void ParticleUI::rippleWindScale(float &breeze, float &airwave) const {
    extern OverlayState g_overlay;
    auto it = g_overlay.imageParticles.find(g_overlay.currentImage);
    if (it != g_overlay.imageParticles.end()) {
        for (const auto &s : it->second) {
            int st = (s.selectedType == (int)ParticleType::Splash) ? (int)ParticleType::Ripple : s.selectedType;
            if (st == (int)ParticleType::Ripple && s.active) {
                breeze = s.breezeScale;
                airwave = s.airwaveScale;
                return;
            }
        }
    }
    breeze = breezeScale_;
    airwave = airwaveScale_;
}

bool ParticleUI::getRippleSlotLight(float &roll, float &pitch, float &str, float &ambient) const {
    extern OverlayState g_overlay;
    auto it = g_overlay.imageParticles.find(g_overlay.currentImage);
    if (it != g_overlay.imageParticles.end()) {
        for (const auto &s : it->second) {
            int st = (s.selectedType == (int)ParticleType::Splash) ? (int)ParticleType::Ripple : s.selectedType;
            if (st == (int)ParticleType::Ripple && s.active) {
                roll = s.lightDirRoll;
                pitch = s.lightDirPitch;
                str = s.lightDirStr;
                ambient = s.envAmbientCoef;
                return true;
            }
        }
    }
    return false;
}

// #1655: 水波slot的面板风 (per-slot): 风力×风向/湍流, 供DX水波渲染风生微波
// 风向: (3-clock)*30° → 3点=0°(右), 6点=-90°(下), 9点=180°(左), 12点=90°(上)
bool ParticleUI::getRippleSlotWind(float &windX, float &windY, float &turb) const {
    extern OverlayState g_overlay;
    auto it = g_overlay.imageParticles.find(g_overlay.currentImage);
    if (it != g_overlay.imageParticles.end()) {
        for (const auto &s : it->second) {
            int st = (s.selectedType == (int)ParticleType::Splash) ? (int)ParticleType::Ripple : s.selectedType;
            if (st == (int)ParticleType::Ripple && s.active) {
                // #1686g: θ=0~360°顺时针(0=上); 向量=(sinθ,cosθ)
                float windRad = s.windDirection * 3.14159265f / 180.0f;
                windX = sinf(windRad) * s.windStrength;
                windY = cosf(windRad) * s.windStrength;
                turb = s.turbulence;
                return true;
            }
        }
    }
    return false;
}

} // namespace particles
