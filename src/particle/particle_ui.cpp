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
#include "particle_registry.h"    // lua注册变体名/动态域(面板联动)
#include "platform_time.h"       // platformGetTime (R3d分段插桩)
#include "platform_win32.h"      // g_hwnd
#include "plugins/plugin_host.h" // display override (music cover)
#include "softbody_render.h"     // getBreezeForceX/Y, getDirectWindForceX/Y
#include "texture_cache.h"       // g_pixelCache
#include "viewer.h"              // g_viewer (lastMouseX/Y, lmbWasDown)
#include "mouse_sampler.h"       // 统一鼠标源(固定频率平滑,帧率无关)

// 翻转显示下内容层鼠标镜像 — 粒子env/发射位置图标的交互位置
// 需按"视觉位置"换算: 屏幕鼠标X绕图像显示中心(=渲染镜像轴, 与
// dx11FlipFrameH/dx11FsOverlayPresent同轴: screenW/2+offsetX)取镜像;
// 编辑器模式不镜像(同渲染门禁)。editor.h此处不引入, 仅前置声明链接。
namespace editor { bool isEditorActive(); }
static bool mouseFlipActive() {
  return g_viewer.flipHRendered() && !editor::isEditorActive();
}
static float mouseFlipAxisX() {
  return g_viewer.screenW * 0.5f + g_viewer.offsetX;
}

#include <algorithm>
#include <array>    // applyVariantCounts闭包按值捕获固定数组
#include <atomic>   // owner线程路由
#include <climits>  // INT_MIN (fsIsFsId防护)
#include <map>      // fsExitDefaults声明表快照

// ==== 粒子owner线程路由实现 ====
namespace particles {
using ::g_imgPartMtx;   // 引入全局imageParticles互斥到本命名空间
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
// owner首帧就绪信号 — worker part1(JIT哑帧)+首帧完成前=false。
// 消费: ①热重载派发跳过(bg共享ctx编译与JIT哑帧驱动级互踩=启动9s黑洞)
// ②rpcOnOwnerSync快失败(免owner不泵期10s阻塞黑洞)。legacy模式init即置位。
static std::atomic<bool> s_ownerFirstFrame{false};
bool ownerFirstFrameDone() { return s_ownerFirstFrame.load(); }
void setOwnerFirstFrameDone() { s_ownerFirstFrame.store(true); }
void particleRunOnOwner(std::function<void()> f) {
  if (s_ownerRoute && !onParticleOwnerThread())
    s_ownerRoute(std::move(f));
  else
    f();
}

// #2077: lua worker调用者标记(thread_local) — l_rpc入口置位,
// rpcOnOwnerSync据此短超时(见particle_ui.h注释)。
static thread_local bool t_rpcCallerLuaWorker = false;
void markRpcCallerLuaWorker() { t_rpcCallerLuaWorker = true; }
bool rpcCallerIsLuaWorker() { return t_rpcCallerLuaWorker; }
} // namespace particles

// stbi_write_png for billboard test
#define STB_IMAGE_WRITE_IMPLEMENTATION_ALREADY
extern "C" int stbi_write_png(char const *filename, int w, int h, int comp, const void *data, int stride_in_bytes);
#include <mutex>
#include <thread>   // std::thread::id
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

// ==== 全屏粒子(发射位置=5)双系统路由 ====
// slot的emitter按发射位置路由: mode 0~4 → 主系统g_particleSystem(图片区,
// 渲染零改动), mode 5 → g_particleSystemFS(独立世界=整屏)。
// 两系统emitter ID各自独立(每系统一个vector索引), 为免ID歧义, FS系统
// emitter在slotEmitterGroups_/emitterIds_中记录为 rawId|kFsIdBase 偏移ID;
// 所有getEmitter经sysForId解析归属系统。
static constexpr int kFsIdBase = 0x40000000; // 发射器数远小于2^30, 高位标记安全
static bool fsIsFsId(int id) { return id != INT_MIN && (id & kFsIdBase) != 0; }
static int fsBiasId(int rawId) { return rawId | kFsIdBase; }
static int fsRawId(int id) { return id & ~kFsIdBase; }
static ParticleSystem *sysForId(int id) {
  return fsIsFsId(id) ? g_particleSystemFS : g_particleSystem;
}
// 安全取emitter (ID无效/系统缺失返回nullptr) — 替代裸getEmitter
static EmitterConfig *emById(int id) {
  ParticleSystem *sys = sysForId(id);
  if (!sys) return nullptr;
  int raw = fsIsFsId(id) ? fsRawId(id) : id;
  if (raw < 0 || raw >= sys->getEmitterCount()) return nullptr;
  return &sys->getEmitter(raw);
}


// ============================================================================
// 带左右微调按钮的滑动条 (参考图片编辑器面板 editor_ui.cpp 的实现)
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

// 带微调按钮的整型下拉框 — "模型分类"从滑条改下拉框
// (36变体级动态域, 滑条拖不准也看不全名)。布局与pSliderInt一致
// (<微调按钮> <下拉框> <微调按钮> + 右侧标签), 数据源/语义完全同构:
// items[i-mn] = 值i的显示名。
static bool pComboInt(const char *label, int *v, int mn, int mx,
                      const char *const *items) {
  bool changed = false;
  float btnW = ImGui::GetFrameHeight() * 0.7f;
  float comboW = (std::max)(ImGui::CalcItemWidth() - 2.0f * btnW - 4.0f,
                            40.0f);
  ImGui::PushID(label);
  if (pRepeatButton("<", {btnW, 0})) {
    *v = std::clamp(*v - 1, mn, mx);
    changed = true;
  }
  ImGui::SameLine(0, 2);
  ImGui::SetNextItemWidth(comboW);
  const char *cur = (*v >= mn && *v <= mx && items[*v - mn]) ? items[*v - mn] : "";
  if (ImGui::BeginCombo("##c", cur)) {
    for (int i = mn; i <= mx; i++) {
      const char *nm = items[i - mn] ? items[i - mn] : "";
      bool sel = (*v == i);
      if (ImGui::Selectable(nm, sel)) {
        *v = i;
        changed = true;
      }
      if (sel) ImGui::SetItemDefaultFocus();
    }
    ImGui::EndCombo();
  }
  s_pSliderHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
  ImGui::SameLine(0, 2);
  if (pRepeatButton(">", {btnW, 0})) {
    *v = std::clamp(*v + 1, mn, mx);
    changed = true;
  }
  ImGui::PopID();
  pLabelRight(label);
  return changed;
}

// 填充类型变体名表 — 内置switch名 + lua注册变体(registry动态域)
// 合并。renderUI"模型分类"下拉框与"自选"窗口共用(单一数据源)。返回变体
// 总数(0=无变体域, 仅Rain); variantNames[i]=第i个变体名(已i18n翻译)。
static int
fillVariantNames(int typeIdx,
                 const char *variantNames[kMaxVariantsPerType]) {
  int variantCount = 0;
  switch ((ParticleType)typeIdx) {
  case ParticleType::Leaf: {
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_leafNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::Petal: {
    for (int i = 0; i < 12; i++)
      variantNames[i] = _(g_petalNames[i].cn);
    variantCount = 12;
    break;
  }
  case ParticleType::Fish: { // 鱼群: 5单鱼+5鱼群 (全程序化)
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_fishNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::CloudMist: {
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_cloudMistNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::Smoke: {
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_smokeNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::SnowHail: {
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_snowHailNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::Bird: {  // 飞鸟: 10种模型(雀/燕/鹰/雁/鹤/鸽群/雀群/雁阵/海鸥/火烈鸟)
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_birdNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::Spark: { // 火星: 10种发光模型(萤火虫并入)
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_sparkNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::Rain: {  // 雨: 仅1种纹理, 无模型变体
    variantCount = 0;
    break;
  }
  case ParticleType::Lightning: {
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_lightningNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::Fire: {
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_fireNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::Firework: {
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_fireworkNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::Insect: {
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_insectNames[i].cn);
    variantCount = 10;
    break;
  }
  default: {
    // 动态类型不兜底10个通用名 — 变体域=registry实注册数(与
    // variantDomainCount/createCustomEmitter同口径, 下方registry段追加);
    // 若兜底10 → 面板出现未注册变体的假行(可设数量但永不发射), 且冷启动
    // 悬空id窗口期把自选列表对齐到假域10(截断/膨胀+auto-save破坏写盘)。
    if (typeIdx >= (int)ParticleType::Count &&
        typeIdx < kMaxParticleTypes) {
      variantCount = 0; // 未注册任何变体=无域(下拉只剩"标准", 禁用)
      break;
    }
    const char *defaultNames[] = {_(u8"变体1"), _(u8"变体2"), _(u8"变体3"),
                                  _(u8"变体4"), _(u8"变体5"), _(u8"变体6"),
                                  _(u8"变体7"), _(u8"变体8"), _(u8"变体9"),
                                  _(u8"变体10")};
    for (int i = 0; i < 10; i++)
      variantNames[i] = defaultNames[i];
    variantCount = 10;
    break;
  }
  }
  // 面板联动: lua注册变体覆盖/追加 —
  // register_variant 注册的名字(i18n六语言已注入)替换内置名显示;
  // 动态槽位(vIdx≥内置数, 域上限16)追加; 注册间隙位用通用名兜底。
  // 每帧读取 → lua运行期注册/改名后面板即时刷新。
  {
    const int builtinCount = variantCount; // switch填的内置数(各类型不同)
    std::vector<std::string> regNames;
    int regN = ParticleRegistry::instance().getVariantNames(typeIdx, regNames);
    if (regN > kMaxVariantsPerType) regN = kMaxVariantsPerType;
    if (regN > variantCount) variantCount = regN;
    static char s_dynName[kMaxVariantsPerType][24];
    for (int i = 0; i < variantCount; i++) {
      bool reg = (i < (int)regNames.size() && !regNames[i].empty());
      if (reg) {
        variantNames[i] = _(regNames[i].c_str()); // i18n翻译名
      } else if (i >= builtinCount) {
        // 动态区间未注册的间隙位: 通用名(未注册i18n键→_()回显原文)
        snprintf(s_dynName[i], sizeof(s_dynName[i]), u8"变体%d", i + 1);
        variantNames[i] = _(s_dynName[i]);
      }
      // else: 保留switch内置名(纸片未注册时=default通用名, 零回归)
    }
  }
  return variantCount;
}

// 类型最大粒子数上限 — 面板"最大粒子数"滑条/自选窗口数量滑条/
// createCustomEmitter自选多emitter钳制三源一致(原renderUI内联表提取,
// 零行为变化; 体积天气上限=性能防护, 注释见createCustomEmitter)
static int particleCountCapOf(int typeIdx) {
  if (typeIdx == (int)ParticleType::Firework)
    return 120;
  if (typeIdx == (int)ParticleType::Rain)
    return 80;
  if (typeIdx == (int)ParticleType::CloudMist ||
      typeIdx == (int)ParticleType::Smoke)
    return 24;
  if (typeIdx == (int)ParticleType::Lightning)
    return 6;
  if (typeIdx == (int)ParticleType::SnowHail)
    return 140;
  if (typeIdx == (int)ParticleType::Fire)
    return 5;
  return 300;
}

ParticleUI *g_particleUI = nullptr;

ParticleUI::~ParticleUI() { shutdown(); }

bool ParticleUI::init(int screenW, int screenH) {
  screenW_ = screenW;
  screenH_ = screenH;
  // 各阶段计时(worker GL就绪218ms拆解, 启动关键路径)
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
    // 页号表(2D_ARRAY层)同步
    g_particleSystem->setAtlasPages(g_particleTextures->getAtlasPages(),
                                    g_particleTextures->getAtlasCount());
  }
  if (g_particleMeshes) {
    g_particleSystem->setMeshData(g_particleMeshes->getAllMeshes(),
                                  g_particleMeshes->getMeshCount());
  }
  // 全屏粒子第二系统 — 与主系统同GL上下文懒初始化,
  // 共享atlas/mesh/变体参数表(纹理图集与mesh SSBO是GL全局资源, 双系统
  // 各自绑定消费)。失败非致命(mode5 slot回退主系统图域mode0盒)。
  if (initParticleSystemFS()) {
    g_particleSystemFS->setScreenSize(screenW, screenH);
    if (g_particleTextures) {
      g_particleSystemFS->setAtlasUVs(g_particleTextures->getAtlasUVs(),
                                      g_particleTextures->getAtlasCount());
      g_particleSystemFS->setAtlasPages(g_particleTextures->getAtlasPages(),
                                        g_particleTextures->getAtlasCount());
    }
    if (g_particleMeshes)
      g_particleSystemFS->setMeshData(g_particleMeshes->getAllMeshes(),
                                      g_particleMeshes->getMeshCount());
    g_particleSystemFS->initVariantParamsFromRegistry();
    g_particleSystemFS->setPerlinNormalTex(
        g_particleTextures ? g_particleTextures->getPerlinNormalTex() : 0);
  }
  // 驱动SASS JIT成本thread-local —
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
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { clearEmitters(); });
  // 偏移ID路由 — FS系统emitter从FS系统移除
  for (int id : emitterIds_) {
    ParticleSystem *sys = sysForId(id);
    if (sys)
      sys->removeEmitter(fsIsFsId(id) ? fsRawId(id) : id);
  }
  emitterIds_.clear();
  syncCurrentSlotEmitters();
}

void ParticleUI::clearAllSlotEmitters() {
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { clearAllSlotEmitters(); });
  // 偏移ID路由(当前slot+全部groups)
  for (int id : emitterIds_) {
    ParticleSystem *sys = sysForId(id);
    if (sys)
      sys->removeEmitter(fsIsFsId(id) ? fsRawId(id) : id);
  }
  for (auto &group : slotEmitterGroups_) {
    for (int id : group) {
      ParticleSystem *sys = sysForId(id);
      if (sys)
        sys->removeEmitter(fsIsFsId(id) ? fsRawId(id) : id);
    }
  }
  if (g_particleSystem)
    g_particleSystem->clearEmitters();
  if (g_particleSystemFS) // 防未跟踪FS残留
    g_particleSystemFS->clearEmitters();
  slotEmitterGroups_.clear();
  emitterIds_.clear();
  pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场 // 下一帧在GL上下文中清除所有存活粒子
}

void ParticleUI::syncCurrentSlotEmitters() {
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { syncCurrentSlotEmitters(); });
  if (currentSlot_ >= 0 && currentSlot_ < (int)slotEmitterGroups_.size())
    slotEmitterGroups_[currentSlot_] = emitterIds_;
}

void ParticleUI::rebuildCurrentSlotEmitter() {
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { rebuildCurrentSlotEmitter(); });
  // 仅重建当前slot的emitter, 不影响其他slot的emitter
  if (!g_particleSystem)
    return;

  // 1. 移除当前slot的旧emitter (偏移ID路由双系统)
  for (int id : emitterIds_) {
    ParticleSystem *sys = sysForId(id);
    if (sys)
      sys->removeEmitter(fsIsFsId(id) ? fsRawId(id) : id);
  }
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
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { rebuildAllEmitters(); });
  // 重建所有slot的emitter (图片尺寸/位置/缩放变化时调用)
  // 关键: 必须用当前媒体的完整slot列表,
  // 不能只用lastAppliedSettings_或只重建currentSlot_ 否则缩放/FBO尺寸变化时,
  // 第2个及之后的slot发射器停在旧世界坐标, 粒子一出生就被边界回收 →
  // "莫名停止发射"
  // 本函数读imageParticles且可跑在粒子GL线程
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
  // 固定位置+半径的出生圆盘可延伸图外 — margin按全部固定位置slot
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
  // 粒子面板无全局参数! 面板风力/湍流只写per-emitter(applyEmitterPose),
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
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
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
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this, ids] { applyCustomParamsToEmitters(ids); });
  if (!g_particleSystem || ids.empty())
    return;
  // 自定义参数永远应用 (不再有useCustomParams开关)
  // 程序化模型映射: paramTexIdx_=0 → textureIndex=-1(随机), N → N-1
  int actualTexIdx = (paramTexIdx_ == 0) ? -1 : paramTexIdx_ - 1;
  int nEm = (int)ids.size();
  for (int id : ids) {
    EmitterConfig *emp = emById(id); // 偏移ID路由双系统
    if (!emp)
      continue;
    EmitterConfig &em = *emp;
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

// 面板程序化选变体(rpc select_variant调用; owner线程) —
// 等价"模型分类"滑条切到texIdx: 设值+杀当前粒子+重建发射器。
// (纸片等无变体专属默认逻辑的类型与滑条onChange完全同效; 昆虫/鸟/鱼等
//  有变体默认参数的类型, 滑条路径的额外分支在renderUI UI线程侧, 此处不
//  复刻 — 调试用途以纸片类为准)
void ParticleUI::setPanelVariant(int texIdx) {
  if (texIdx < 0) texIdx = 0;
  if (texIdx > kMaxVariantsPerType) texIdx = kMaxVariantsPerType;  // 上限kMaxVariantsPerType(256)
  paramTexIdx_ = texIdx;
  // 动态类型变体推荐粒数 — select_variant与UI下拉同语义
  if (selectedType_ >= (int)ParticleType::Count && texIdx > 0) {
    int rc = ParticleRegistry::instance().variantRecommendedCount(
        selectedType_, texIdx - 1);
    if (rc > 0)
      particleCount_ = rc;
    // 变体尺寸默认(巨鱼3/小鱼10) — 同count变体切换语义
    float szDef = ParticleRegistry::instance().variantSizeDefault(
        selectedType_, texIdx - 1);
    if (szDef >= 0.0f)
      paramSize_ = szDef;
  }
  pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场
  rebuildCurrentSlotEmitter();
  currentPreset_ = -1;
}

// 声明字段单一权威映射表 — register_type defaults(蛇形alias)/fsExitDefaults/
// fsEnterDefaults(驼峰)三类参数声明共用; 键名与emitters.update同源, 面板/
// emitter双侧成员偏移一次声明。覆盖面=6处旧if-else链并集(applyDefDefault
// /applyDefDefaultCfg/fsExit·fsEnter Panel·Emitters)。
const DeclFieldMap *ParticleUI::declFieldTable(int &nOut) {
  static const DeclFieldMap tbl[] = {
      // key              alias             面板成员                                    EmitterConfig成员
      {"emitRate", "emit_rate", &ParticleUI::paramEmitRate_, nullptr, nullptr, &EmitterConfig::emitRate, nullptr, nullptr, false},
      {"maxParticles", "count", nullptr, &ParticleUI::particleCount_, nullptr, nullptr, &EmitterConfig::maxParticles, nullptr, false},
      {"sizeOverride", "size", &ParticleUI::paramSize_, nullptr, nullptr, &EmitterConfig::sizeOverride, nullptr, nullptr, false},
      {"sizeVariance", nullptr, nullptr, nullptr, nullptr, &EmitterConfig::sizeVariance, nullptr, nullptr, false},
      {"lifeOverride", "life", &ParticleUI::paramLife_, nullptr, nullptr, &EmitterConfig::lifeOverride, nullptr, nullptr, false},
      {"speedOverride", "speed", &ParticleUI::paramSpeed_, nullptr, nullptr, &EmitterConfig::speedOverride, nullptr, nullptr, false},
      {"massOverride", "mass", &ParticleUI::paramMass_, nullptr, nullptr, &EmitterConfig::massOverride, nullptr, nullptr, false},
      {"gravityOverride", "gravity", &ParticleUI::paramGravity_, nullptr, nullptr, &EmitterConfig::gravityOverride, nullptr, nullptr, false},
      {"windFactorOverride", "wind_factor", &ParticleUI::paramWindFactor_, nullptr, nullptr, &EmitterConfig::windFactorOverride, nullptr, nullptr, false},
      {"colorAlpha", "alpha", &ParticleUI::paramAlpha_, nullptr, nullptr, &EmitterConfig::colorAlpha, nullptr, nullptr, false},
      {"colorHue", "hue", &ParticleUI::paramHue_, nullptr, nullptr, &EmitterConfig::colorHue, nullptr, nullptr, false},
      {"colorSaturation", "saturation", &ParticleUI::paramSaturation_, nullptr, nullptr, &EmitterConfig::colorSaturation, nullptr, nullptr, false},
      {"colorLightness", "lightness", &ParticleUI::paramLightness_, nullptr, nullptr, &EmitterConfig::colorLightness, nullptr, nullptr, false},
      {"vfxA", "vfxA", &ParticleUI::vfxA_, nullptr, nullptr, &EmitterConfig::vfxA, nullptr, nullptr, false},
      {"vfxB", "vfxB", &ParticleUI::vfxB_, nullptr, nullptr, &EmitterConfig::vfxB, nullptr, nullptr, false},
      {"vfxC", "vfxC", &ParticleUI::vfxC_, nullptr, nullptr, &EmitterConfig::vfxC, nullptr, nullptr, true},
      {"vfxD", "vfxD", &ParticleUI::vfxD_, nullptr, nullptr, &EmitterConfig::vfxD, nullptr, nullptr, false},
      {"vfxE", "vfxE", &ParticleUI::vfxE_, nullptr, nullptr, &EmitterConfig::vfxE, nullptr, nullptr, false},
      {"vfxF", "vfxF", &ParticleUI::vfxF_, nullptr, nullptr, &EmitterConfig::vfxF, nullptr, nullptr, false},
      {"viewAngle", "view_angle", &ParticleUI::viewAngle_, nullptr, nullptr, &EmitterConfig::viewAngle, nullptr, nullptr, false},
      {"lightDirRoll", "light_roll", &ParticleUI::lightDirRoll_, nullptr, nullptr, &EmitterConfig::lightDirRoll, nullptr, nullptr, false},
      {"lightDirPitch", "light_pitch", &ParticleUI::lightDirPitch_, nullptr, nullptr, &EmitterConfig::lightDirPitch, nullptr, nullptr, false},
      {"lightDirStr", "light_str", &ParticleUI::lightDirStr_, nullptr, nullptr, &EmitterConfig::lightDirStr, nullptr, nullptr, false},
      {"envAmbientCoef", "env_ambient", &ParticleUI::envAmbientCoef_, nullptr, nullptr, &EmitterConfig::envAmbientCoef, nullptr, nullptr, false},
      {"anisoR", nullptr, &ParticleUI::anisoR_, nullptr, nullptr, &EmitterConfig::anisoR, nullptr, nullptr, false},
      {"anisoG", nullptr, &ParticleUI::anisoG_, nullptr, nullptr, &EmitterConfig::anisoG, nullptr, nullptr, false},
      {"anisoB", nullptr, &ParticleUI::anisoB_, nullptr, nullptr, &EmitterConfig::anisoB, nullptr, nullptr, false},
      {"anisoStrength", nullptr, &ParticleUI::anisoStrength_, nullptr, nullptr, &EmitterConfig::anisoStrength, nullptr, nullptr, false},
      {"normalStrength", nullptr, &ParticleUI::normalStrength_, nullptr, nullptr, &EmitterConfig::normalStrength, nullptr, nullptr, false},
      {"normalMapEnabled", "normal_map", nullptr, nullptr, &ParticleUI::normalMapEnabled_, nullptr, nullptr, &EmitterConfig::normalMapEnabled, false},
      {"breezeScale", "breeze", &ParticleUI::breezeScale_, nullptr, nullptr, &EmitterConfig::breezeScale, nullptr, nullptr, false},
      {"airwaveScale", "airwave", &ParticleUI::airwaveScale_, nullptr, nullptr, &EmitterConfig::airwaveScale, nullptr, nullptr, false},
      {"pixelCollision", "pixel_collision", nullptr, nullptr, &ParticleUI::pixelCollision_, nullptr, nullptr, &EmitterConfig::pixelCollision, false},
      {"emitPositionMode", "emit_mode", nullptr, &ParticleUI::emitPositionMode_, nullptr, nullptr, &EmitterConfig::emitPositionMode, false},
      // 仅面板侧字段(emitter无成员, defaults/fs声明写入时静默忽略emitter侧)
      {"mouseAttract", "mouse_attract", &ParticleUI::mouseAttract_, nullptr, nullptr, nullptr, nullptr, nullptr, false},
      {"bounce", "bounce", &ParticleUI::paramBounce_, nullptr, nullptr, nullptr, nullptr, nullptr, false},
      {"windDirection", "wind_direction", &ParticleUI::windDirection_, nullptr, nullptr, nullptr, nullptr, nullptr, false},
      {"windStrength", "wind_strength", &ParticleUI::windStrength_, nullptr, nullptr, nullptr, nullptr, nullptr, false},
      {"turbulence", "turbulence", &ParticleUI::turbulence_, nullptr, nullptr, nullptr, nullptr, nullptr, false},
  };
  nOut = (int)(sizeof(tbl) / sizeof(tbl[0]));
  return tbl;
}

// 键→面板成员通用写入(驼峰主键/蛇形alias皆可) — 返回false=无面板
// 映射(字段仅emitter侧生效)。vfxC按表syncAttract同步mouseAttract_。
bool ParticleUI::writeDeclFieldToPanel(const std::string &k, float v) {
  int n = 0;
  for (const DeclFieldMap *t = declFieldTable(n); n > 0; n--, t++) {
    if (k != t->key && (!t->alias || k != t->alias))
      continue;
    if (t->pF)
      this->*t->pF = v;
    else if (t->pI)
      this->*t->pI = (int)v;
    else if (t->pB)
      this->*t->pB = (v != 0.0f);
    else
      return false;
    if (t->syncAttract)
      mouseAttract_ = v;
    return true;
  }
  return false;
}

// 键→EmitterConfig成员通用写入 — registry侧applyDefDefaultCfg
// 同表收敛(蛇形alias兼容存量defaults声明); 返回false=无emitter映射。
bool ParticleUI::writeDeclFieldToEmitter(EmitterConfig &e,
                                         const std::string &k, float v) {
  int n = 0;
  for (const DeclFieldMap *t = declFieldTable(n); n > 0; n--, t++) {
    if (k != t->key && (!t->alias || k != t->alias))
      continue;
    if (t->eF)
      e.*t->eF = v;
    else if (t->eI)
      e.*t->eI = (int)v;
    else if (t->eB)
      e.*t->eB = (v != 0.0f);
    else
      return false;
    return true;
  }
  return false;
}

// 类别通用默认值 → 面板滑条成员
// (register_type defaults={字段=值}; 字段名与applyDefDefaultCfg同名映射;
//  applyTypeDefaults动态类型分支调用 — 面板初值/恢复默认同源; 未知字段忽略)
// 收敛为declFieldTable查表写入(蛇形键=表内alias)。
bool ParticleUI::applyDefDefault(const std::string &k, float v) {
  return writeDeclFieldToPanel(k, v);
}

// 查询类型+变体的默认不透明度 — alpha无关闭哨兵(emitter无条件消费面板值),
// 取消勾选时必须重置paramAlpha_才能恢复默认(颜色由colorHue=-1哨兵实时
// 回本色无需重置)。与applyTypeDefaults(基准1.0/雨0.3/火焰0.97)+变体切换
// (火焰烛火sv4/喷枪sv5=0.60)+动态类型defDefaults严格同源, 改默认值须同步。
float ParticleUI::defaultAlphaOf(int typeIdx, int texIdx) const {
  float a = 1.0f;
  if (typeIdx == (int)ParticleType::Rain) {
    a = 0.3f; // 雨默认不透明度
  } else if (typeIdx == (int)ParticleType::Fire) {
    a = 0.97f;
    int fsv = texIdx - 1;
    if (texIdx > 0 && (fsv == 4 || fsv == 5)) a = 0.60f; // 烛火/喷枪
  } else if (typeIdx >= (int)ParticleType::Count && typeIdx < kMaxParticleTypes) {
    // 动态注册类型声明默认(register_type defaults={alpha=值}; 驼峰/蛇形同键)
    const TypeMeta *tm = ParticleRegistry::instance().getTypeMeta(typeIdx);
    if (tm) {
      for (const auto &kv : tm->defDefaults) {
        if (kv.first == "alpha" || kv.first == "colorAlpha") {
          a = kv.second;
          break;
        }
      }
    }
  }
  return a;
}

// fsExitDefaults当前类型的声明表快照(空=未声明/非动态注册类型)
static std::map<std::string, float> fsExitDefaultsOf(int type) {
  if (type < (int)ParticleType::Count || type >= kMaxParticleTypes)
    return {};
  const TypeMeta* tm = ParticleRegistry::instance().getTypeMeta(type);
  return tm ? tm->fsExitDefaults : std::map<std::string, float>();
}

// 切入全屏(非5→5)声明表查询 — 镜像fsExitDefaultsOf
static std::map<std::string, float> fsEnterDefaultsOf(int type) {
  if (type < (int)ParticleType::Count || type >= kMaxParticleTypes)
    return {};
  const TypeMeta* tm = ParticleRegistry::instance().getTypeMeta(type);
  return tm ? tm->fsEnterDefaults : std::map<std::string, float>();
}

void ParticleUI::requestEmitMode(int mode) {
  if (mode < 0 || mode > 5)
    return;
  pendingEmitMode_.store(mode);
}

// 切出全屏(5→非5)时fsExitDefaults声明字段 → 面板状态变量 —
// 字段名与emitters.update的EmitterConfig命名同源; 仅写有面板成员映射的字段
// (sizeVariance/gravityOverride等无面板成员的由applyFsExitDefaultsToEmitters
// 进emitter)。未声明零操作。
// 经declFieldTable查表写入,
// 与fsEnter版/applyDefDefault共用一张表, 零逐参数硬编码分支。
void ParticleUI::applyFsExitDefaultsToPanel() {
  for (const auto &kv : fsExitDefaultsOf(selectedType_))
    writeDeclFieldToPanel(kv.first, kv.second);
}

// 切入全屏(非5→5)时fsEnterDefaults声明字段 → 面板状态变量 —
// 与applyFsExitDefaultsToPanel完全对称; 在全屏光照置1之后调用,
// 后写获胜(声明值可覆盖默认, 用户可再调)。查declFieldTable写入。
void ParticleUI::applyFsEnterDefaultsToPanel() {
  for (const auto &kv : fsEnterDefaultsOf(selectedType_))
    writeDeclFieldToPanel(kv.first, kv.second);
}

// fsExitDefaults声明字段 → 当前slot发射器(全部声明字段)。owner线程
// 内直调(rebuildCurrentSlotEmitter完成后 — emitterIds_已为新id); 调用点
// 在同一owner job内先rebuild后本函数, 保证「重建后emitter参数=声明值」
// 不依赖面板推送链。未声明零操作。查declFieldTable写入。
void ParticleUI::applyFsExitDefaultsToEmitters() {
  for (const auto &f : fsExitDefaultsOf(selectedType_))
    for (int id : emitterIds_)
      if (EmitterConfig *emp = emById(id)) // FS偏移ID路由
        writeDeclFieldToEmitter(*emp, f.first, f.second);
}

// fsEnterDefaults声明字段 → 当前slot发射器(全部声明字段)。owner线程
// 内直调(rebuildCurrentSlotEmitter完成后); 与applyFsExitDefaultsToEmitters
// 完全对称镜像, 保证「重建后emitter参数=声明值」。未声明零操作。
// 查declFieldTable写入。
void ParticleUI::applyFsEnterDefaultsToEmitters() {
  for (const auto &f : fsEnterDefaultsOf(selectedType_))
    for (int id : emitterIds_)
      if (EmitterConfig *emp = emById(id)) // FS偏移ID路由
        writeDeclFieldToEmitter(*emp, f.first, f.second);
}

void ParticleUI::applyTypeDefaults(int typeIdx, bool force) {  // GL/emitter结构变更归owner线程(粒子GL专用线程)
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
    // 动态变体域 — lua注册的动态槽位(vIdx≥内置数, 上限16)一并
    // ensureSlots(贴图atlas生成/上传按需扩展); 无注册时=内置数(零回归)。
    // 与 cs_emit uTypeVariantCount(实时读variantDomainCount)同源。
    auto domCnt = [](int t, int builtin) {
      int dom = ParticleRegistry::instance().variantDomainCount(t);
      return dom > builtin ? dom : builtin;
    };
    switch ((ParticleType)typeIdx) {
    case ParticleType::Leaf:
      g_particleTextures->ensureSlots(TEX_LEAF_BASE, domCnt(typeIdx, TEX_LEAF_COUNT));
      break;
    case ParticleType::Petal:
      g_particleTextures->ensureSlots(TEX_PETAL_BASE, domCnt(typeIdx, TEX_PETAL_COUNT));
      break;
    case ParticleType::Dandelion:
      g_particleTextures->ensureSlots(TEX_DAND_BASE, domCnt(typeIdx, 10));
      break;
    case ParticleType::Paper:
      g_particleTextures->ensureSlots(TEX_PAPER_BASE, domCnt(typeIdx, 10));
      break;
    case ParticleType::Spark:
      g_particleTextures->ensureSlots(TEX_SPARK_BASE, domCnt(typeIdx, 10)); // 火星开放10种模型
      break;
    case ParticleType::Bird:
      g_particleTextures->ensureSlots(TEX_FLY_BASE, domCnt(typeIdx, TEX_FLY_COUNT));
      break;
    case ParticleType::Fish:
      g_particleTextures->ensureSlots(TEX_FISH_BASE, domCnt(typeIdx, 10));
      break;
    case ParticleType::Rain:
      g_particleTextures->ensureSlots(TEX_RAIN_BASE, 1);
      break;
    case ParticleType::SnowHail:
      g_particleTextures->ensureSlots(TEX_SNOWHAIL_BASE, domCnt(typeIdx, 10)); // 雪雹10变体
      break;
    case ParticleType::Lightning:
      g_particleTextures->ensureSlots(TEX_LIGHT_BASE, domCnt(typeIdx, 10));
      break;
    case ParticleType::Fire:
      g_particleTextures->ensureSlots(TEX_FIRE_BASE, domCnt(typeIdx, 10));
      break;
    case ParticleType::CloudMist:
      g_particleTextures->ensureSlots(TEX_CLOUDMIST_BASE, domCnt(typeIdx, 10));
      break;
    case ParticleType::Smoke:
      g_particleTextures->ensureSlots(TEX_SMOKE_BASE, domCnt(typeIdx, 10));
      break;
    case ParticleType::Firework:
      g_particleTextures->ensureSlots(TEX_FW_BASE, domCnt(typeIdx, 10));
      break;
    case ParticleType::Ripple:
      g_particleTextures->ensureSlots(TEX_RAIN_BASE, 1);
      break;
    case ParticleType::Insect:
      g_particleTextures->ensureSlots(TEX_INSECT_BASE, domCnt(typeIdx, TEX_INSECT_COUNT));
      g_particleTextures->ensureSlots(TEX_WING_PNG_BASE, TEX_WING_PNG_COUNT);
      // perlin异步请求 — cache缺失时后台worker生成(不卡主线程~2s),
      // 就绪前 getPerlinNormalTex()=0, shader采样得0, flush时自动上传GPU+cache自愈
      g_particleTextures->requestPerlinNormalTexAsync();
      break;
    default:
      // 动态注册类型 — 槽段ensureSlots(registry数据驱动)
      if (typeIdx >= (int)ParticleType::Count && typeIdx < kMaxParticleTypes) {
        const TypeMeta* tm = ParticleRegistry::instance().getTypeMeta(typeIdx);
        if (tm && tm->texBase >= 0)
          g_particleTextures->ensureSlots(tm->texBase, tm->varCapacity);
      }
      break;
    }
  }
  TypeParams tp = getDefaultParams((ParticleType)typeIdx);
  // 动态注册类型默认参数=registry注册快照(defaultsFrom克隆) —
  // 与rpcMakeEmitter同源(保证面板/RPC/发射器默认一致)
  if (typeIdx >= (int)ParticleType::Count && typeIdx < kMaxParticleTypes) {
    const TypeMeta* tm = ParticleRegistry::instance().getTypeMeta(typeIdx);
    if (tm) tp = tm->defaults.params;
  }

  // === 全量重置: 禁止上一类型参数串味 ===
  windStrength_ = 3.0f;   // 风力默认3
  windDirection_ = 300.0f; // 风向默认300°(=10点左上), 0~360°顺时针(12点=上)
  turbulence_ = 1.0f;
  paramGravity_ = 9.8f;
  paramWindFactor_ = tp.windFactor;
  paramSize_ = tp.sizeBase;
  paramLife_ = tp.lifeBase;
  paramSpeed_ = tp.speedBase;
  paramBounce_ = (tp.bounceFactor > 0.01f) ? tp.bounceFactor : 0.3f;
  paramTexIdx_ = 0;
  paramMeshIdx_ = 0;
  variantCountN_ = 0; // 切换类型清自选列表(变体域随类型变化)
  paramAlpha_ = 1.0f;
  useCustomColor_ = false; // 全量重置禁止上一类型串味 (单模型类型在case内再开)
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
  emitRadius_ = 0.0f; // 切换类型全量重置半径
  particleCount_ = 100;
  paramEmitRate_ = 50.0f;
  getDefaultVfx((ParticleType)typeIdx, vfxA_, vfxB_, vfxC_);
  vfxD_ = getDefaultVfxD((ParticleType)typeIdx);
  vfxE_ = getDefaultVfxE((ParticleType)typeIdx);
  vfxF_ = getDefaultVfxF((ParticleType)typeIdx);
  // 动态注册类型 — vfx默认先取registry
  // 快照(defaultsFrom克隆); 面板声明的default在下方公共默认值之后应用
  // (声明值获胜; 与rpcMakeEmitter/面板滑条三源一致)。
  if (typeIdx >= (int)ParticleType::Count && typeIdx < kMaxParticleTypes) {
    const TypeMeta* tm = ParticleRegistry::instance().getTypeMeta(typeIdx);
    if (tm) {
      vfxA_ = tm->defaults.vfx[0]; vfxB_ = tm->defaults.vfx[1];
      vfxC_ = tm->defaults.vfx[2]; vfxD_ = tm->defaults.vfx[3];
      vfxE_ = tm->defaults.vfx[4]; vfxF_ = tm->defaults.vfx[5];
    }
  }
  if ((ParticleType)typeIdx == ParticleType::Lightning) {
    glowR_ = 0.2196f;
    glowG_ = 0.7412f;
    glowB_ = 0.9725f; // #38bdf8
  }

  // 面板公共默认值 (恢复默认时也走这条路径; 所有参数最终per-emitter写入)
  // 视角默认单源 — 鱼行为域0.2偏俯视(动态类型经behaviorOf解析, 风主#9371:
  // 扩展鱼恢复默认回0.2而非通用平视0.5), 其余平视0.5; 声明defaults的
  // view_angle(下方动态分支)与Fish case均不再覆盖此值
  viewAngle_ = getDefaultViewAngle(
      (ParticleType)(typeIdx >= (int)ParticleType::Count &&
                             typeIdx < kMaxParticleTypes
                         ? ParticleRegistry::instance().behaviorOf(typeIdx)
                         : typeIdx));
  lightDirRoll_ = 90.0f; // 默认: 上方亮 (太阳从上方照射)
  lightDirPitch_ = 0.0f; // 默认: 正面全亮 (v52: 所有粒子类型默认0)
  lightDirStr_ = 1.0f;
  mouseAttract_ = -0.2f; // 轻排斥
  // 动态注册类型 — 面板声明default应用
  // (声明值获胜于克隆/公共默认; 声明vfxC默认时同步mouseAttract_极性)
  if (typeIdx >= (int)ParticleType::Count && typeIdx < kMaxParticleTypes) {
    for (const auto& pp :
         ParticleRegistry::instance().panelParamsOf(typeIdx)) {
      if (!std::isfinite(pp.defV)) continue;
      switch (pp.param[3]) {
      case 'A': vfxA_ = pp.defV; break;
      case 'B': vfxB_ = pp.defV; break;
      case 'C': vfxC_ = pp.defV; mouseAttract_ = pp.defV; break;
      case 'D': vfxD_ = pp.defV; break;
      case 'E': vfxE_ = pp.defV; break;
      case 'F': vfxF_ = pp.defV; break;
      }
    }
    // 类别默认发射位置(register_type emit_mode; 鱼缸=5
    // 全屏→FS路由) — 覆盖公共默认0; 声明-1=未声明走公共默认
    // 类别默认粒数/光照角(register_type count/
    // light_roll/light_pitch) — 覆盖公共默认(100/90/0); 未声明走公共默认
    {
      const TypeMeta* tm = ParticleRegistry::instance().getTypeMeta(typeIdx);
      if (tm) {
        if (tm->emitModeDefault >= 0)
          emitPositionMode_ = tm->emitModeDefault;
        if (tm->countDefault > 0)
          particleCount_ = tm->countDefault;
        if (tm->lightRollDefault >= 0.0f)
          lightDirRoll_ = tm->lightRollDefault;
        if (tm->lightPitchDefault >= 0.0f)
          lightDirPitch_ = tm->lightPitchDefault;
        // 类别通用默认值
        // (register_type defaults={字段=值}) — 面板滑条初值/恢复默认同源
        for (const auto& kv : tm->defDefaults)
          applyDefDefault(kv.first, kv.second);
      }
    }
  }

  switch ((ParticleType)typeIdx) {
  case ParticleType::Leaf:
    paramHue_ = 90;
    paramLightness_ = 0.45f;
    paramSaturation_ = 0.7f;
    // fcc.jpg落叶柳叶观感默认值 (count/发射率/寿命, 顶部发射)
    // 默认最大粒子数 50
    particleCount_ = 50;
    paramEmitRate_ = 5.6f;
    paramLife_ = 12.0f;
    emitPositionMode_ = 1;
    break; // 顶部
  case ParticleType::Petal:
    paramHue_ = 340;
    paramLightness_ = 0.70f;
    paramSaturation_ = 0.8f;
    // 同落叶 (默认最大粒子数 50)
    particleCount_ = 50;
    paramEmitRate_ = 5.6f;
    paramLife_ = 12.0f;
    emitPositionMode_ = 1;
    break; // 顶部
  case ParticleType::Paper:
    // 同落叶 (默认最大粒子数 50)
    particleCount_ = 50;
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
  case ParticleType::Fish:
    // 鱼群默认发射位置=全图 —
    // 出生盒=图片全域(applyEmitterPose case0), 出生后仍由水面mask约束活动域;
    // emitPosX/Y/半径仅在用户切"固定位置"模式时消费(保留原校准默认散布参数);
    // 默认视角0.2(风主#9367: 偏俯视带纵深展示 — 0纯俯视盘面无立体感,
    // 0.2俯仰混合camPitch≈72°保留近大远小透视层次) — 值已收敛公共默认
    // 处getDefaultViewAngle单源(动态鱼类型同享), 此case不再覆写
    particleCount_ = 100;
    // 鱼群默认发射率16
    paramEmitRate_ = 16.0f;
    emitPositionMode_ = 0; // 全图
    emitPosX_ = 0.66f;
    emitPosY_ = 0.2f;
    emitRadius_ = 0.5f;
    // 鱼群默认光照强度0.18 (覆盖公共默认1.0;
    // 水下柔和光照, per-emitter写入em.lightDirStr→uTypeLight)
    lightDirStr_ = 0.18f;
    mouseAttract_ = vfxC_; // 同步鼠标吸引默认值 (与昆虫/鸟同门)
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Rain:
    particleCount_ = 64;
    paramEmitRate_ = 40.0f;
    paramAlpha_ = 0.3f; // 雨默认不透明度 0.3
    emitPositionMode_ = 1; // 顶部
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::SnowHail:
    particleCount_ = 50;
    paramEmitRate_ = 56.0f;
    emitPositionMode_ = 1; // 顶部
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::CloudMist:
    particleCount_ = 14;
    paramEmitRate_ = 10.0f;
    paramSize_ = 300.0f;
    windDirection_ = 270.0f; // 云雾默认风向270°(=正左), 覆盖全局300°默认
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
    particleCount_ = 50; // 默认最大粒子数 50
    paramEmitRate_ = 30.0f;
    paramLife_ = 3.0f; // 火星默认寿命3秒
    emitPositionMode_ = 2; // 火星默认底部发射
    // 火星开放10种发光模型: 随机模式+贴图色(萤火虫/星芒/十字/螺旋/六角/光环/熔滴/电弧/流星/喷溅)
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
    useCustomColor_ = false; // 多模型贴图色
    paramHue_ = -1.0f;      // 随机模型用贴图色
    mouseAttract_ = vfxC_;
    break;
  case ParticleType::Ripple:
    particleCount_ = 1;
    paramEmitRate_ = 12.0f;
    emitPositionMode_ = 0;
    // 水波默认光照强度0.18 (覆盖公共默认1.0;
    // 槽位settings.lightDirStr→getRippleSlotLight→main_dx11 rp.lightStr→DX水波高光)
    lightDirStr_ = 0.18f;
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
      typeIdx != (int)ParticleType::Spark &&  // 火星多模型贴图色(hue=-1哨兵)
      typeIdx != (int)ParticleType::Bird)     // 飞鸟多模型贴图色
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);

  // v46: 各向异性/法线贴图默认值
  applyAnisoDefaults(typeIdx, 0);

  currentPreset_ = -1;
  active_ = true;
  pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场 // 清掉上一类型残留粒子
  rebuildCurrentSlotEmitter();
}

// 各向异性/法线贴图默认值恢复 (切换模型分类和恢复默认按钮共用)
void ParticleUI::applyAnisoDefaults(int typeIdx, int texIdx) {
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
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
    // 随机分类: 各向异性默认关(强度0); 用户开启后统一色/强度覆盖
    // (锁定分类走上方分支=各变体各自默认)
    anisoMode_ = 0;
    anisoR_ = 0.529f;
    anisoG_ = 0.808f;
    anisoB_ = 0.922f;
    anisoStrength_ = 0.0f;
    normalMapEnabled_ = true;
    normalStrength_ = 0.3f;
  } else {
    // 鱼群默认开启各向异性 — 湿鱼鳞各向异性高光(0.55,0.75,0.90)
    // 鱼行为域(鱼群/鱼缸)aniso强度默认0.5
    // 行为域别名=鱼群的动态注册类型
    // (behaviorOf==Fish, 如鱼缸)同享鱼鳞aniso默认(不能只认内置Fish)
    bool isAnisoType = (fpt == ParticleType::Leaf || fpt == ParticleType::Petal);
    bool isFishBehavior =
        (fpt == ParticleType::Fish) ||
        (typeIdx >= (int)ParticleType::Count &&
         typeIdx < kMaxParticleTypes &&
         ParticleRegistry::instance().behaviorOf(typeIdx) ==
             (int)ParticleType::Fish);
    anisoMode_ = (isAnisoType || isFishBehavior) ? 1 : 0;
    if (isFishBehavior) {
      anisoR_ = 0.55f;
      anisoG_ = 0.75f;
      anisoB_ = 0.90f;
    } else {
      anisoR_ = 0.529f;
      anisoG_ = 0.808f;
      anisoB_ = 0.922f;
    }
    anisoStrength_ = (isFishBehavior) ? 0.5f : 0.4f;
    // 法线贴图默认: 有纹理细节的类型=开; 鱼行为域(鱼群/鱼缸)默认关
    // (无法线数据源时程序化perlin扰动=伪细节, 默认关由用户显式开启); 其他=关
    normalMapEnabled_ =
        (fpt == ParticleType::Leaf || fpt == ParticleType::Petal ||
         fpt == ParticleType::Fire ||
         fpt == ParticleType::CloudMist || fpt == ParticleType::Smoke);
    normalStrength_ = 0.3f;
  }
}

// ============================================================================
} // namespace particles

// === 以下代码追加到文件末尾 (updateAndRender + renderUI + 全局函数) ===

#include "particle_ui.h"

namespace particles {

void ParticleUI::setPreset(int presetId) {
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this, presetId] { setPreset(presetId); });
  currentPreset_ = presetId;
  pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场 // 先清除所有旧粒子，再重新发射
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

// === 固定发射位置十字星图标 (多slot) ===
bool ParticleUI::isEmitIconVisible() const {
  // 显示条件: 粒子面板打开 && 图片已加载 (具体每个slot是否画由emitIconScreenPos判定)
  return showUI_ && g_viewer.dimsLoaded;
}

// slotSettingsOrPanel: slot索引有效时读imageParticles持久化值;
// slot==-1(当前编辑slot)读面板实时成员 (可能尚未写回)
// g_overlay 已由 curve.h 全局声明 (extern), 此处直接使用
static bool slotEmitPos(int slot, const ParticleSettings *&out) {
  // 可从粒子GL线程(updateAndRender图标定位)读取 → 互斥
  std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
  const auto &vec = g_overlay.imageParticles;
  auto it = vec.find(g_overlay.currentImage);
  if (it == vec.end() || slot < 0 || slot >= (int)it->second.size())
    return false;
  out = &it->second[slot];
  return true;
}

// 全部固定位置slot的最大发射半径(px) — 供bounds margin扩展
// (当前编辑slot用面板实时值, 可能尚未写回imageParticles)
float ParticleUI::maxFixedEmitRadiusPx() const {
  float base = (std::max)((float)screenW_, (float)screenH_);
  float best = 0.0f;
  // 当前编辑slot的面板实时值
  if (emitPositionMode_ == 4)
    best = std::clamp(emitRadius_, 0.0f, 1.0f) * base;
  // 其他slot的持久化值 (可从粒子GL线程调用 → 互斥)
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

// 同emitIconScreenPos, 并输出该slot的归一化半径(0~1)供图标画圈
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
  // 翻转下图标画在镜像位置(见renderUI绘制处) — 命中用同轴镜像
  // 的光标X, 与视觉图标位置对齐
  if (mouseFlipActive())
    mx = 2.0f * mouseFlipAxisX() - mx;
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
    (void)irad; // 半径圆圈仅视觉显示, 不参与命中
    float dx = mx - ix, dy = my - iy;
    float d2 = dx * dx + dy * dy;
    // 交互范围=十字星外切圆(kHitR)内 — 与半径活动圈无关,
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
  // 点击/拖动非当前slot的图标 → 自动切换到对应slot (与combo切换同路径)
  if (slot != currentSlot_) {
    extern std::recursive_mutex g_imgPartMtx;   // 写imageParticles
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
  // 翻转下光标X先镜像回未翻转域 — 拖放落点=视觉位置(与绘制/命中共用一轴)
  if (mouseFlipActive())
    mx = 2.0f * mouseFlipAxisX() - mx;
  // 屏幕 → 归一化 (0~1, 钳制), 与emitIconScreenPos互逆
  emitPosX_ = std::clamp((mx - l) / (r - l), 0.0f, 1.0f);
  emitPosY_ = std::clamp(1.0f - (my - t) / (b - t), 0.0f, 1.0f);
  // 原地更新emitter位置 (位置差写入一次性shift, 已有粒子GPU端实时平移跟随)
  if (!emitterIds_.empty() && g_particleSystem) {
    for (int id : emitterIds_) {
      EmitterConfig *emp = emById(id); // 路由(mode4恒主系统, 防御性统一)
      if (!emp)
        continue;
      EmitterConfig &em = *emp;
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
  emitIconScrollActive_ = false; // 结束拖拽复位滚轮调节标志
}

// 拖拽十字星期间滚轮调节半径 (dir: +1=放大, -1=缩小)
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
      EmitterConfig *emp = emById(id); // 路由
      if (!emp)
        continue;
      EmitterConfig &em = *emp;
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
  // (hasMainEmitters含RPC/扩展直加主系统的发射器 — 不经面板slot组)
  bool anyEmitters = hasMainEmitters();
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
  // 面板风力/湍流只写per-emitter(每帧syncAllEmitterTransforms→applyEmitterPose),
  // 全局env_.windBase/windTurbulence恒0 — 粒子面板没有全局参数
  g_particleSystem->setViewAngle(viewAngle_);

  // === 视图增量: ImageArea FBO=图片AABB → 平移由 DX 叠加矩形承担, 世界内仅缩放
  // === 注意: 面板风+微风+声浪必须在 syncAllEmitterTransforms 之后、update
  // 之前写入, 否则每帧sync重写windBase会把外部风力抹掉。
  env.viewScale = 1.0f;
  env.viewScaleY = 1.0f;
  env.viewPivotX = 0.0f;
  env.viewPivotY = 0.0f;
  env.viewDeltaX = 0.0f;
  env.viewDeltaY = 0.0f;
  if (scope_ == Scope::ImageArea && g_viewer.dimsLoaded) {
    // viewScale = 本帧RT宽 / 上帧RT宽; viewScaleY = 高比(独立)
    // RT宽=图片AABB宽(封顶/量化后)。CS把已有粒子pos×ratio → 粒子在RT空间的
    // 相对位置不变, overlay拉伸后与图片同步缩放。发射器每帧按新scopeW_(=RT宽)
    // 重算 → 新粒子位置自洽。粒子size: VS用RT_H/1080基准, RT封顶后size不再随
    // 图片放大而放大, 但overlay拉伸补回(数学推导见main_dx11.cpp对应注释),
    // 屏幕上粒子大小仍∝AABB_H, 与旧行为一致。
    // ★宽高独立比例: RT宽高量化/封顶异步跳变时(宽先到cap高仍在变),
    // y用宽比会累计纵向漂移(pin绝对坐标粒子不似鱼可自愈) → y按高比跟随
    float curRtScale = std::max((float)screenW_, 1e-6f);
    float curRtScaleY = std::max((float)screenH_, 1e-6f);
    if (!haveLastImgWorld_) {
      haveLastImgWorld_ = true;
    } else {
      float ratio = curRtScale / std::max(lastImgScale_, 1e-6f);
      float ratioY = curRtScaleY / std::max(lastImgScaleY_, 1e-6f);
      if (ratio < 0.25f || ratio > 4.0f)
        ratio = 1.0f;
      if (ratioY < 0.25f || ratioY > 4.0f)
        ratioY = 1.0f;
      env.viewScale = ratio;
      env.viewScaleY = ratioY;
      // 枢轴=FBO/图片中心 (世界原点)
      env.viewPivotX = 0.0f;
      env.viewPivotY = 0.0f;
    }
    lastImgWorldX_ = 0.0f;
    lastImgWorldY_ = 0.0f;
    lastImgScale_ = curRtScale;
    lastImgScaleY_ = curRtScaleY;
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

  // === ImageArea: 图片文件变化才全量重建; 拖动/缩放只同步发射器位姿 ===
  // 旧逻辑缩放>5%就 rebuildAll(+killAll) — 不必要且会闪断
  // 拖动若不更新发射器世界坐标, 新粒子在图外生成 → 第2+配置先表现为停发
  // ⚠触发源必须用源图原始尺寸(currentNaturalW/H): baseW/baseH在显示模式
  // 切换(双击/F键三态: 全屏/原始尺寸/恢复, toggleFullscreen直接改写base)与
  // 窗口resize(重新fit)时被改写 — 用它触发rebuildAll→pendingKillAll全池
  // 清屏, 无发射器重生的钉住粒子(lua扩展注册的静态粒子, 如棋盘格)被永久
  // 抹除(有发射器的鱼自动重生掩盖了该误杀)。显示尺寸变化由每帧
  // syncAllEmitterTransforms位姿同步承担, 无需重建。
  static int s_lastNatW = 0, s_lastNatH = 0;
  if (scope_ == Scope::ImageArea && g_viewer.dimsLoaded) {
    int curW = g_viewer.currentNaturalW, curH = g_viewer.currentNaturalH;
    if (s_lastNatW <= 0) {
      s_lastNatW = curW;
      s_lastNatH = curH;
    } else if (curW != s_lastNatW || curH != s_lastNatH) {
      s_lastNatW = curW;
      s_lastNatH = curH;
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
    // 固定位置+半径出生圆盘可延伸图外 — margin按最大半径扩展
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
  // 面板风力/风向/湍流已per-emitter化(applyEmitterPose→emitter.windBase),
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
    // 统一鼠标源(固定频率平滑,帧率无关,与物理帧率无关); valid=false时回退原始缓存值防非DX路径回归
    const auto& msmp = mousesample::get();
    float mx = msmp.valid ? msmp.smX : (float)g_viewer.lastMouseX;
    float my = msmp.valid ? msmp.smY : (float)g_viewer.lastMouseY;
    // 1) 使用scope rect计算图片中心 (屏幕坐标)
    float sLeft, sTop, sRight, sBottom;
    getScopeRect(sLeft, sTop, sRight, sBottom);
    float scopeCx = (sLeft + sRight) * 0.5f;
    float scopeCy = (sTop + sBottom) * 0.5f;
    // 翻转显示下鼠标X绕scope中心(=图像显示中心=渲染镜像轴)镜像 —
    // 吸引/驱散/点击散开发生在光标所见位置(FB镜像的逆映射);
    // mouseInside判定的scope矩形在该轴下自映射, 语义不变
    const bool flipMouse = mouseFlipActive();
    if (flipMouse)
      mx = 2.0f * scopeCx - mx;
    // 鼠标相对scope中心的偏移 (Y轴翻转为上正)
    float mxRel = mx - scopeCx;
    float myRel = scopeCy - my;
    // CS物理在RT空间运行(screenW_/H_=RT尺寸), RT≠图片AABB(封顶/量化)时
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
    // 调试覆盖的世界域镜像轴 — 主系统world原点=图像中心→轴0
    env.mouseFlipH = flipMouse;
    env.mouseFlipAxisWorldX = 0.0f;
    // 鼠标在scope内检查
    env.mouseInside = (mx >= sLeft && mx <= sRight && my >= sTop && my <= sBottom);
    // 吸引强度 — 鼠标必须在图片范围内才生效
    float effectiveAttract = env.mouseInside ? mouseAttract_ : 0.0f;
    // 鼠标左键状态 — 鼠标在图片范围内才响应点击/长按
    // 统一按钮读取(替代 GetAsyncKeyState); valid=false时回退异步按键查询防非DX路径回归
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
    // 面板当前slot的|鼠标吸引|原始值 — 归一化激活度除数 (昆虫vfxC语义保持不变)
    env.mouseAttractBase = fabsf(mouseAttract_);
    lmbWasDown_ = lmbDown;
    env.scatterImpulse = std::max(env.scatterImpulse, scatterImpulse_);
    scatterImpulse_ *= 0.92f;
    if (scatterImpulse_ < 0.01f)
      scatterImpulse_ = 0.0f;
  }

  // 首帧卡死分段计时 — update(物理CS)/render(含ripple init)各自耗时
  double tUpd0 = platformGetTime();
  // 鱼群出生纯GPU — GPU burst由uploadEmitterData按gpuBurstPending_
  // 调度本帧发射数(出生采样/水域rejection全cs_emit单源);
  // 禁止CPU侧复刻直写SSBO路径(双源不同步会出生在mask外)
  g_particleSystem->update(dt);
  double tUpd1 = platformGetTime();

  // v46→v52: 各向异性/法线/光照/环境光/风力系数 — 全部per-emitter, 不再写全局
  // 这些参数在createCustomEmitter时已写入emitter, 渲染时从uTypeLight/Aniso/NormalWind数组读取
  // 面板滑条拖动时通过 applyCustomParamsToEmitters 实时更新当前slot的emitter
  // (不再需要每帧写入全局ParticleSystem)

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
  // 视频模式禁用粒子面板 — 覆盖所有进入视频的路径(切图/启动参数/竞态):
  // 视频播放时粒子GL冻结(与视频NV-DX抢设备), 面板无意义且编辑会写入视频路径
  // 的持久化配置。强制关闭+结束十字星拖拽, 落入下方!showUI_早退。
  if (g_viewer.isVideo || g_viewer.isAnimatedGif) {
    if (showUI_) {
      showUI_ = false;
      emitIconEndDrag();
      dbgPrint("[particle_ui] 视频模式: 粒子面板已强制关闭\n");
    }
  }
  if (!showUI_) {
    panelRectValid_ = false;
    wasOpen_ = false;
    repositionFrames_ = 0;
    lastWinH_ = 0;
    snapX_ = 0;
    snapY_ = 0;
    emitIconDragging_ = false; // 面板关闭时复位图标拖拽
    variantPickOpen_ = false;  // 面板关闭时关自选窗口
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

  if (!ImGui::Begin(_(u8"特效编辑"), &showUI_, flags)) {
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
    extern std::recursive_mutex g_imgPartMtx;   // 写imageParticles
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
        _(u8"飞鸟"), _(u8"鱼群"), _(u8"雨"),     _(u8"雪雹"), _(u8"闪电"),
        _(u8"火焰"),   _(u8"云雾"), _(u8"烟雾"),   _(u8"烟花"), _(u8"水波"),
        _(u8"水波"), // 14=旧水花槽已合并为全图水波
        _(u8"昆虫")  // 16
    };
    // 模型分类名称查询 — 指定变体(texIdx>0)时返回该类型的模型分类名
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
      case ParticleType::Fish: tbl = g_fishNames; cnt = 10; break; // 鱼群
      case ParticleType::CloudMist: tbl = g_cloudMistNames; cnt = 10; break;
      case ParticleType::Smoke: tbl = g_smokeNames; cnt = 10; break;
      case ParticleType::SnowHail: tbl = g_snowHailNames; cnt = 10; break;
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
    // slot 基础名 — 自定义预设用预设名(用户命名, 不加后缀);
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
      // 动态注册类型(如鱼缸17)
      // 与其他粒子一致用 registry 模型分类名(指定变体时)/类型名自动命名 —
      // 不能只处理内置类型而让动态id落"自定义"回退
      if (st >= (int)ParticleType::Count && st < kMaxParticleTypes) {
        auto &reg = ParticleRegistry::instance();
        std::vector<std::string> names;
        int n = reg.getVariantNames(st, names);
        int vi = vec[idx].paramTexIdx - 1; // 1-based(0=随机模型), 与内置同语义
        if (vi >= 0 && vi < n && !names[vi].empty())
          return names[vi];
        const auto *tm = reg.getTypeMeta(st);
        if (tm && !tm->name.empty())
          return tm->name;
      }
      return std::string(_(u8"自定义"));
    };
    // 生成slot名称: 基础名 + 数字0x序号后缀 (同名基础名按出现顺序 01, 02, ...)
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
      // 下拉选择框 — 只显示粒子名, 去掉"配置 n: "前缀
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
          // 先清除该slot已发射的存量粒子 (下一帧物理CS置life=0) —
          // 发射器移除只停发射, 鱼群/飞鸟等长寿命粒子原会残留到自然消亡,
          // 删除必须立刻清除显示
          // 偏移ID路由 — FS系统slot的粒子/emitter在FS系统清除
          {
            std::vector<int> rawMain, rawFs;
            for (int id : slotEmitterGroups_[currentSlot_]) {
              if (fsIsFsId(id))
                rawFs.push_back(fsRawId(id));
              else
                rawMain.push_back(id);
            }
            if (g_particleSystem && !rawMain.empty())
              g_particleSystem->killEmitterParticles(rawMain);
            if (g_particleSystemFS && !rawFs.empty()) {
              g_particleSystemFS->killEmitterParticles(rawFs);
              // FS存量粒子被定向清除 → 回读PBO旧帧失效
              // (renderFsToPixels消费; 防下一帧呈现仍含被删slot粒子的旧画面)
              fsPboInvalidate_ = true;
            }
            for (int id : slotEmitterGroups_[currentSlot_]) {
              ParticleSystem *sys = sysForId(id);
              if (sys)
                sys->removeEmitter(fsIsFsId(id) ? fsRawId(id) : id);
            }
          }
          slotEmitterGroups_.erase(slotEmitterGroups_.begin() + currentSlot_);
        }
        vec.erase(vec.begin() + currentSlot_);
        if (vec.empty()) {
          // 删除了最后一个slot: 清空所有状态, 标记清除残留粒子
          currentSlot_ = 0;
          emitterIds_.clear();
          active_ = false;
          currentPreset_ = -1;
          pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场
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
        _(u8"雪雹"), _(u8"闪电"),   _(u8"火焰"),   _(u8"云雾"),
        _(u8"烟雾"), _(u8"烟花"),   _(u8"水波"),   _(u8"水波"),
        _(u8"昆虫")}; // 16 (含第17项昆虫, 防选中时OOB读)
    // 动态注册类型名(registry); 未注册动态id回退"自定义"
    std::string dynName;
    const char *tName =
        (selectedType_ >= 0 && selectedType_ < (int)ParticleType::Count)
            ? typeNames2[selectedType_]
            : _(u8"自定义");
    if (selectedType_ >= (int)ParticleType::Count && selectedType_ < kMaxParticleTypes) {
        const auto* tm = ParticleRegistry::instance().getTypeMeta(selectedType_);
        if (tm) { dynName = tm->name; tName = dynName.c_str(); }
    }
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
    // 同变体切换 — 整包闭包路由owner原子执行, 防
    // applyTypeDefaults异步全量重置(paramTexIdx_=0)覆盖keepTex的竞态
    auto restoreDefaults = [this, keepType, keepTex]() {
    applyTypeDefaults(keepType, true); // 恢复默认: force=true强制全量重置
    paramTexIdx_ = keepTex; // 禁止改回「随机」(重置后恢复, 防异步竞态)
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
      vfxF_ = ic.flySpeed; // 变体默认飞行速度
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
    // 鱼群: 恢复当前变体默认 (大小/个数/尾摆频率/发射率)
    if ((ParticleType)selectedType_ == ParticleType::Fish && paramTexIdx_ > 0) {
      int fsvU = paramTexIdx_ - 1;
      paramSize_ = getFishSizeBase(fsvU);
      particleCount_ = getFishParticleCount(fsvU);
      vfxA_ = getFishSwimHz(fsvU);
      paramEmitRate_ = getFishEmitRate(fsvU);
      vfxE_ = 0.55f;   // 水波透视(上小下大)默认强度
      // 鼠标吸引按物种默认 — 鱼群全类别统一-0.3(轻排斥)
      vfxC_ = getFishMouseAttract(fsvU);
      mouseAttract_ = vfxC_;
    }
    // 火星真实流星(sv8): 恢复默认同样回到真实流星参数 (与变体切换路径一致)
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
    pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场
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
      _(u8"飞鸟"), _(u8"鱼群"), _(u8"雨"),     _(u8"雪雹"), _(u8"闪电"),
      _(u8"火焰"),   _(u8"云雾"), _(u8"烟雾"),   _(u8"烟花"), _(u8"水花"),
      _(u8"水波"), // 14 不显示; 15=全图水波
      _(u8"昆虫")  // 16
  };
  // 按钮显示顺序与枚举解耦 — 枚举值受存档/贴图/mesh slot等持久化依赖不可改
  static const int kTypeBtnOrder[] = {
      (int)ParticleType::Leaf,  (int)ParticleType::Petal,
      (int)ParticleType::Dandelion, (int)ParticleType::Paper,
      (int)ParticleType::Insect, (int)ParticleType::Bird,
      (int)ParticleType::Fish,   (int)ParticleType::Rain,
      (int)ParticleType::SnowHail,   (int)ParticleType::Lightning,
      (int)ParticleType::Fire,   (int)ParticleType::CloudMist,
      (int)ParticleType::Smoke,  (int)ParticleType::Firework,
      (int)ParticleType::Ripple, (int)ParticleType::Spark
  };
  int typeBtnCol = 0;
  auto drawTypeBtn = [&](int tid, const char* tname) {
    if (typeBtnCol > 0 && typeBtnCol % 4 != 0)
      ImGui::SameLine();
    typeBtnCol++;
    bool sel = (selectedType_ == tid);
    if (sel)
      ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.3f, 0.6f, 1.0f, 1.0f));
    char btnId[160];
    snprintf(btnId, sizeof(btnId), "%s###type%d", tname, tid);
    if (ImGui::Button(btnId, ImVec2(contentW * 0.22f, 0))) {
      applyTypeDefaults(tid);
    }
    if (sel)
      ImGui::PopStyleColor();
  };
  for (int i : kTypeBtnOrder) {
    bool sel =
        (selectedType_ == i || (selectedType_ == (int)ParticleType::Splash &&
                                i == (int)ParticleType::Ripple));
    drawTypeBtn(i, typeNames[i]);
    (void)sel;
  }
  // 动态注册类型按钮(registry数据驱动 — 零硬编码)
  // i18n: 按钮名走I18n翻译(register_type已注册zh_CN/en_US表,
  // 未注册语言回退key原文) — 与内置类型按钮 _(u8"落叶") 同语义
  {
    static std::vector<std::pair<int, std::string>> s_dynTypeBtns;
    s_dynTypeBtns.clear();
    for (int tid : ParticleRegistry::instance().dynamicTypes()) {
        const auto* tm = ParticleRegistry::instance().getTypeMeta(tid);
        // #2108: hidden类型(扩展内部使用, register_type {hidden=true})
        // 不显示面板按钮 — 已配置发射器照常工作(仅UI过滤)
        if (tm && tm->hidden) continue;
        if (tm) s_dynTypeBtns.push_back({tid, _(tm->name.c_str())});
    }
    for (auto& [tid, tname] : s_dynTypeBtns) {
        // 资源未就绪(register_variant 尚未登记=变体域0: 贴图/mesh/注入/
        // shader 链未走完) — 禁用点击, hover 提示(#2059: 扩展加载窗口期)
        bool loading =
            ParticleRegistry::instance().variantDomainCount(tid) == 0;
        if (loading) ImGui::BeginDisabled(true);
        drawTypeBtn(tid, tname.c_str());
        if (loading) {
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
                ImGui::SetTooltip("%s", _(u8"安装中..."));
            ImGui::EndDisabled();
        }
    }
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
      const char *variantNames[kMaxVariantsPerType];   // 动态注册变体域上限kMaxVariantsPerType(256)
      // 内置switch+registry动态域合并提取到fillVariantNames
      // (与"自选"窗口共用单一数据源, 零行为变化)
      int variantCount = fillVariantNames(selectedType_, variantNames);
      // 随机模式第0项标签: 无变体域(雨)=标准, 其余=随机 (原switch内联语义)
      const char *baseLabel = (variantCount == 0) ? _(u8"标准") : _(u8"随机");
      int maxIdx = variantCount;
      // 未注册动态类型(扩展缺席/冷启动注册前窗口期) — 禁止假域
      // 钳制改写paramTexIdx_(悬空id若被钳到10兜底域, 指定变体选择会被
      // 改写为随机+auto-save破坏性落盘)。域与自选列表原样保留, 扩展
      // register_type/variant按名复活后恢复真实域(maxIdx=0下拉已禁用)。
      const bool dynUnreg =
          selectedType_ >= (int)ParticleType::Count &&
          selectedType_ < kMaxParticleTypes &&
          !ParticleRegistry::instance().getTypeMeta(selectedType_);
      if (!dynUnreg) {
        if (paramTexIdx_ < 0)
          paramTexIdx_ = 0;
        if (paramTexIdx_ > maxIdx)
          paramTexIdx_ = maxIdx;
      }
      // 仅1种变体(maxIdx==0): 禁用
      ImGui::BeginDisabled(maxIdx == 0);
      // 滑条→下拉框 — 36变体级动态域滑条拖不准也看
      // 不全名; 数据源/切换路径与原滑条完全一致(paramTexIdx_变更→下方
      // prevTexIdx比较走applyTypeDefaults全路径)
      {
        std::vector<const char *> items;
        items.reserve((size_t)maxIdx + 1);
        items.push_back(baseLabel);
        for (int i = 0; i < maxIdx; i++) items.push_back(variantNames[i]);
        pComboInt(TI(u8"分类", "##tex").c_str(), &paramTexIdx_, 0,
                  maxIdx, items.data());
      }
      ImGui::EndDisabled();
      // 模型自选按钮 — 分类=随机且变体数>1时显示于下拉框右侧;
      // 点击打开自选窗口(每变体数量滑条, 全0=随机模式)
      if (paramTexIdx_ == 0 && maxIdx > 1) {
        // 自选列表长度对齐当前变体域(lua运行期注册可变, 多截少补0)
        if (variantCountN_ > maxIdx)
          variantCountN_ = maxIdx;
        if (variantCountN_ < maxIdx) {
          for (int i = variantCountN_; i < maxIdx; i++)
            variantCounts_[i] = 0;
          variantCountN_ = maxIdx;
        }
        ImGui::SameLine(0, uiPx(6));
        if (ImGui::Button(TI(u8"自选", "##vpick").c_str())) {
          // 窗口初值=持久化自选数据(无则全0)
          variantPickBufN_ = maxIdx;
          for (int i = 0; i < maxIdx; i++)
            variantPickBuf_[i] =
                (i < variantCountN_) ? (std::max)(variantCounts_[i], 0) : 0;
          variantPickOpen_ = true;
          variantPickPlaced_ = false; // 重新定位(主面板可能已移动)
        }
        if (ImGui::IsItemHovered())
          ImGui::SetTooltip("%s",
                            _(u8"自选各分类的粒子数量; 全部为0时随机"));
      }
      // 自选窗口(主面板内容渲染完后于独立小窗口绘制, 见renderUI末尾)
      // 切换模型分类: 与"恢复默认"按钮走完全相同的代码路径
      if (paramTexIdx_ != prevTexIdx) {
        const int keepType = selectedType_;
        const int keepTex = paramTexIdx_;
        // renderUI在主线程, applyTypeDefaults仅投递owner异步执行 —
        // 若非原子: UI线程paramTexIdx_=keepTex → owner线程全量重置
        // paramTexIdx_=0(覆盖keepTex!) → 后投递的rebuild读到0 → 变体选择
        // 丢失弹回随机。整包闭包路由owner原子执行: 重置→恢复→rebuild无窗口。
        auto switchVariant = [this, keepType, keepTex]() {
        applyTypeDefaults(keepType, true); // 恢复默认: force=true强制全量重置
        paramTexIdx_ = keepTex; // 重置后恢复用户所选变体 (applyTypeDefaults清0)
        // 雪雹陨石(hv6-9→paramTexIdx 7-10)默认最大粒子数3 —
        // 大陨石少量即有效果; flake/冰雹保持applyTypeDefaults默认
        // 质量按变体回CPU默认 — 冰雹3/陨石10(flake走
        // applyTypeDefaults的getDefaultMass=0.1); 陨石发射率默认1
        if (keepType == (int)ParticleType::SnowHail) {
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
          vfxF_ = ic.flySpeed; // 变体默认飞行速度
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
        // 鱼群: 变体切换恢复默认 (大小/个数/尾摆频率/发射率)
        if ((ParticleType)selectedType_ == ParticleType::Fish && paramTexIdx_ > 0) {
          int fsvU2 = paramTexIdx_ - 1;
          paramSize_ = getFishSizeBase(fsvU2);
          particleCount_ = getFishParticleCount(fsvU2);
          vfxA_ = getFishSwimHz(fsvU2);
          paramEmitRate_ = getFishEmitRate(fsvU2);
          vfxE_ = 0.55f;
          // 鼠标吸引按物种默认 — 鱼群全类别统一-0.3(轻排斥)
          vfxC_ = getFishMouseAttract(fsvU2);
          mouseAttract_ = vfxC_;
        }
        // 动态注册类型 —
        // 变体切换应用注册的推荐粒数(register_variant count; 如掠食鱼1-3/
        // 群游小鱼18), 与内置鱼群变体切换同语义
        if (selectedType_ >= (int)ParticleType::Count && paramTexIdx_ > 0) {
          int rc = ParticleRegistry::instance().variantRecommendedCount(
              selectedType_, paramTexIdx_ - 1);
          if (rc > 0)
            particleCount_ = rc;
          // 变体尺寸默认(巨鱼3/小鱼10)同步应用
          float szDef = ParticleRegistry::instance().variantSizeDefault(
              selectedType_, paramTexIdx_ - 1);
          if (szDef >= 0.0f)
            paramSize_ = szDef;
        }
        // 火焰变体默认透明度 — 烛火(sv4)/喷枪火焰(sv5) 0.6 (其余火焰0.97不变)
        if ((ParticleType)selectedType_ == ParticleType::Fire && paramTexIdx_ > 0) {
          int fsv = paramTexIdx_ - 1;
          if (fsv == 4 || fsv == 5) paramAlpha_ = 0.60f;
        }
        // 火星真实流星(sv8)默认参数 — 流星不是负质量上升的火星!
        // 正质量陨石下坠 + 顶部划落 + 高速短命 + 零风感零湍流(弹道直线)
        // (GPU侧CS对sv8强制正质量/直线弹道, 此处同步面板显示默认值)
        if ((ParticleType)selectedType_ == ParticleType::Spark && paramTexIdx_ > 0) {
          int ssv = paramTexIdx_ - 1;
          if (ssv == 8) {
            paramMass_ = 3.0f;         // 陨石致密体: 正质量下坠 (绝不为负!)
            paramLife_ = 1.8f;         // 短暂划过即烧蚀殆尽
            paramSize_ = 12.0f;        // 火球头部基准
            paramEmitRate_ = 0.3f;     // 流星默认0.3颗/秒 (罕见天象)
            emitPositionMode_ = 1;     // 顶部进入大气层
            paramWindFactor_ = 0.0f;   // 平流层不受风
            turbulence_ = 0.0f;        // 弹道直线, 无湍流漂移
          }
        }
        pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场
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
    // 非环境参数帧间快照 (质量/大小/寿命/速度/发射率) —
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
      if (spt == ParticleType::CloudMist || spt == ParticleType::Smoke) {
        pSliderFloat(TI(u8"大小(随机上限)", "##size").c_str(),
                     &paramSize_, 0.0f, 1000.0f, "%.3f");
        if (pSliderWasHovered())
          ImGui::SetTooltip("%s", _(u8"实际大小在 上限×30% ~ 上限 之间随机"));
      } else if (spt == ParticleType::Firework) {
        if (paramSize_ > 3.0f)
          paramSize_ = 1.0f; // 弹体上限→寿命系数
        pSliderFloat(TI(u8"大小", "##size").c_str(), &paramSize_, 0.0f,
                     3.0f, "%.3f");
        if (pSliderWasHovered())
          ImGui::SetTooltip("%s", _(u8"爆星寿命系数(不影响crackle); 默认1"));
      } else {
        {
          float szMin = 0.0f; // 大小滑条最小值0, 全类型生效
          float szMax = 150.0f;
          if (spt == ParticleType::Lightning)
            szMax = 480.0f;
          else if (spt == ParticleType::Fire) {
            szMin = 0.0f;
            szMax = 160.0f;
          } else if (spt == ParticleType::Rain) {
            // 雨大小=彩虹占圆形百分比(0~100%, 固定位置模式);
            // 全屏程序化雨丝粒径由shader物理标定, 该滑条对普通雨无效果
            szMin = 0.0f;
            szMax = 100.0f;
          } else if (spt >= ParticleType::Count &&
                     (int)spt < kMaxParticleTypes) {
            // 动态注册类型大小滑条上限 — 变体声明
            // sizeMax(巨鱼30)优先, 未声明=100; 最小值全局0
            szMax = 100.0f;
            int svSel = paramTexIdx_ - 1;
            if (svSel >= 0) {
              float vm = ParticleRegistry::instance().variantSizeMax(
                  (int)spt, svSel);
              if (vm > 0.0f)
                szMax = vm;
            }
          } else if (spt == ParticleType::Bird ||
                     spt == ParticleType::Leaf ||
                     spt == ParticleType::Petal ||
                     spt == ParticleType::Dandelion ||
                     spt == ParticleType::Paper ||
                     spt == ParticleType::Spark ||
                     spt == ParticleType::Fish ||
                     spt == ParticleType::SnowHail ||
                     spt == ParticleType::Insect)
            szMax = 30.0f;
          if (paramSize_ > szMax)
            paramSize_ = szMax;
          pSliderFloat(TI(u8"大小", "##size").c_str(), &paramSize_, szMin,
                       szMax, "%.3f");
          // 雨大小=彩虹占比语义提示
          if (spt == ParticleType::Rain && pSliderWasHovered())
            ImGui::SetTooltip("%s",
                _(u8"大小: 彩虹弧占圆形周长的百分比(%) — 发射位置=固定位置时生效; "
                  u8"普通(全图/顶部)雨该参数无视觉效果"));
        }
      }
    }
    pSliderFloat(TI(u8"寿命(秒)", "##life").c_str(), &paramLife_, 0.3f,
                 30.0f, "%.3f");
    // 鸟寿命约定提示 — 30(顶格)=无限(鸟群常驻), 同火焰寿命约定
    if (selectedType_ == (int)ParticleType::Bird && ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", _(u8"鸟: 30(顶格)=无限寿命(鸟群常驻); <30=有限寿命(±15%错峰)"));
    // 视角(俯→仰)滑条位于「发射位置」上方
    // (始终可见; 与粒子渲染相关, 水波时禁用)
    ImGui::BeginDisabled(isRipple);
    pSliderFloat(TI(u8"视角(俯→仰)", "##viewang").c_str(), &viewAngle_,
                 0.0f, 1.0f, "%.3f");
    ImGui::EndDisabled();
    // 雨固定位置(彩虹)模式 — 视角=彩虹弧中心方位语义提示
    if ((ParticleType)selectedType_ == ParticleType::Rain &&
        emitPositionMode_ == 4 && pSliderWasHovered())
      ImGui::SetTooltip("%s",
          _(u8"视角=彩虹弧中心位置: 0.5=顶部, 0/1=底部, "
            u8"0~0.5经左侧线性过渡, 0.5~1经右侧线性过渡"));
    // === 粒子发射位置 (v52: 原独立类别去除, 参数移到发射率上方) ===
    {
      // 5=全屏 — 该slot粒子单独全屏显示(默认管线+
      // 鼠标穿透, 粒子覆盖区域并入窗口命中区域), 不影响其他slot; 全屏鱼群
      // 不受水面mask约束。水波(图片域效果)不提供全屏。
      const bool allowFs = !isRipple;
      const char *posModeNames[] = {_(u8"全图"), _(u8"顶部"), _(u8"底部"),
                                    _(u8"逆风侧"), _(u8"固定位置"),
                                    _(u8"全屏")};
      int modeMax = allowFs ? 5 : 4;
      if (emitPositionMode_ > modeMax)
        emitPositionMode_ = modeMax; // 水波旧档mode5回退
      int prevMode = emitPositionMode_;
      // 程序化切换请求消费(requestEmitMode写入; 物理鼠标禁用场景的
      // E2E入口) — 在prevMode快照后应用, 下方 prevMode != emitPositionMode_
      // 判定走与用户拖滑条完全相同的切换处理链。面板关闭时挂起待开(同物理
      // 滑条语义)。
      {
        int want = pendingEmitMode_.exchange(-1);
        if (want >= 0) {
          if (want > modeMax)
            want = modeMax; // 水波无全屏, 与上方旧档回退同钳
          emitPositionMode_ = want;
        }
      }
      pSliderInt(
          TI(u8"发射位置", "##emitpos").c_str(), &emitPositionMode_, 0, modeMax,
          posModeNames[emitPositionMode_ > modeMax ? 0 : emitPositionMode_]);
      if (emitPositionMode_ == 5 && pSliderWasHovered())
        ImGui::SetTooltip("%s",
            _(u8"粒子在整块屏幕上显示(不受图片与水面线框限制); "
              u8"鼠标可穿透粒子区域点选桌面/其他程序"));
      if (emitPositionMode_ == 4) {
        // 固定位置: 显示X/Y滑条
        bool posXChanged = pSliderFloat(TI(u8"位置X", "##emitpx").c_str(),
                                        &emitPosX_, 0.0f, 1.0f, "%.3f");
        bool posYChanged = pSliderFloat(TI(u8"位置Y", "##emitpy").c_str(),
                                        &emitPosY_, 0.0f, 1.0f, "%.3f");
        // 半径滑动条 (0~1, 对应图片长/宽中较大者; 0=点发射)
        bool radiusChanged = pSliderFloat(
            TI(u8"半径", "##emitr").c_str(), &emitRadius_, 0.0f, 1.0f, "%.3f");
        // 滑条值变化时, 原地更新emitter位置 (与createCustomEmitter中case
        // 4公式一致) 不重建emitter以避免粒子重置;
        // scopeW_/scopeH_/scopeOffX_/scopeOffY_已由setupEnvironment设置
        if ((posXChanged || posYChanged || radiusChanged) &&
            !emitterIds_.empty() && g_particleSystem) {
          for (int id : emitterIds_) {
            EmitterConfig *emp = emById(id); // 路由(mode4恒主系统, 防御统一)
            if (!emp)
              continue;
            EmitterConfig &em = *emp;
            // Y轴修正 — 与applyEmitterPose case4一致, 世界Y+向上
            float nx = scopeOffX_ + (emitPosX_ - 0.5f) * scopeW_;
            float ny = scopeOffY_ + (emitPosY_ - 0.5f) * scopeH_;
            // 已有粒子实时跟随 — 位置差写入一次性shift(GPU平移)
            em.shiftX += nx - em.posX;
            em.shiftY += ny - em.posY;
            em.posX = nx;
            em.posY = ny;
            // 半径变化原地更新发射圆盘 (粒子继续存活, 新粒子按新半径出生)
            // 鱼 er≤0.5 → size哨兵0=出生单点(x,y)+域全图
            // (旧行为: 不更新=残留旧DiskXY半径, 半径滑到0无效)
            float er = std::clamp(emitRadius_, 0.0f, 1.0f) *
                       (std::max)(scopeW_, scopeH_);
            if (selectedType_ == (int)ParticleType::Rain) {
              // 雨固定位置=彩虹 — 半径实时跟彩虹圆(恒DiskXY真值, 0合法)
              em.shape = EmitterShape::DiskXY;
              em.sizeX = er;
              em.sizeY = er;
              em.sizeZ = 40.0f;
            } else if (er > 0.5f) {
              em.shape = EmitterShape::DiskXY;
              em.sizeX = er;
              em.sizeY = er;
              em.sizeZ = 40.0f;
            } else if (selectedType_ == (int)ParticleType::Fish ||
                       (selectedType_ >= (int)ParticleType::Count &&
                        selectedType_ < kMaxParticleTypes &&
                        ParticleRegistry::instance().behaviorOf(selectedType_) ==
                            (int)ParticleType::Fish)) {
              // isFish行为域判定(behaviorOf==Fish, 含动态鱼类型) —
              // 不能只特判内置st==Fish。
              em.shape = EmitterShape::Box;
              em.sizeX = 0.0f;
              em.sizeY = 0.0f;
              em.sizeZ = 0.0f;
            }
          }
        }
      }
      if (prevMode != emitPositionMode_) {
        // 雨「固定位置」=彩虹模式 — 切入即给彩虹观感默认:
        // 圆心居中xy=0.5,0.5; 半径0.3; 大小=彩虹占圆形% 默认30;
        // 雨丝密度0.2/雨丝粗细0.2/水花大小0.3 (轻雨衬彩虹)
        // 视角(=彩虹弧中心方位)默认0.4 (0.5=正顶, 0.4=左上偏左); 大小默认36
        if (emitPositionMode_ == 4 &&
            selectedType_ == (int)ParticleType::Rain) {
          emitPosX_ = 0.5f;
          emitPosY_ = 0.5f;
          emitRadius_ = 0.3f;
          paramSize_ = 36.0f;
          vfxA_ = 0.2f;
          vfxB_ = 0.2f;
          vfxC_ = 0.3f;
          viewAngle_ = 0.4f;
        }
        // 切到全屏(5)时把面板「光照强度」参数置1 — 全屏粒子
        // 显示在桌面暗底上, 面板默认/图片亮底调校值会偏暗; 直接改面板滑条
        // 值(用户可见可再调), 随后的rebuildCurrentSlotEmitter自然生效
        if (emitPositionMode_ == 5 && prevMode != 5)
          lightDirStr_ = 1.0f;
        // 切入全屏(非5→5)对称钩子 — 当前类型注册了fsEnterDefaults时
        // 面板状态变量设为声明值(在全屏光照置1之后调用, 后写获胜可覆盖), 使
        // 滑条显示与随后的重建初值一致; 与fsExitDefaults完全对称。
        const bool fsEnter = (emitPositionMode_ == 5 && prevMode != 5);
        if (fsEnter)
          applyFsEnterDefaultsToPanel();
        // 切出全屏(5→非5)对称分支 — 当前类型注册了fsExitDefaults时
        // 面板状态变量先设为声明值, 随后在同一owner job内rebuild(按声明值建
        // 发射器)+emitter参数整体写声明值(含sizeVariance等无面板成员映射的
        // 字段)。未声明/非动态注册类型零变化(与原路径等价单job rebuild)。
        const bool fsExit = (prevMode == 5 && emitPositionMode_ != 5);
        if (fsExit)
          applyFsExitDefaultsToPanel();
        pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场 // 清掉旧位置粒子, 让新位置立即生效
        if (fsExit)
          particleRunOnOwner([this] {
            rebuildCurrentSlotEmitter();        // owner线程内直跑
            applyFsExitDefaultsToEmitters();    // rebuild后新id补声明值
          });
        else if (fsEnter)
          // 与fsExit同款owner job — 重建后emitter=声明值(不依赖面板
          // 推送链; FS切入=跨系统重建新id, 面板旧值/守护自愈语义同fsExit侧)
          particleRunOnOwner([this] {
            rebuildCurrentSlotEmitter();
            applyFsEnterDefaultsToEmitters();   // rebuild后新id补声明值
          });
        else
          rebuildCurrentSlotEmitter();
      }
    }
    {
      // 全部粒子发射率统一 0~30 (支持<1小数发射率, 如流星0.3/秒)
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
      // UI上限与 createCustomEmitter 加载上限逐类型一致 —
      // 面板所见=持久化所存=重启所见 (体积天气上限=性能防护, 注释见 createCustomEmitter)
      // 上限表在particleCountCapOf(与自选窗口/多emitter钳制同源)
      int countMax = particleCountCapOf(selectedType_);
      // 模型自选模式 — 数量由自选窗口逐分类管理, 本滑条禁用
      const bool vpickActive = variantPickActiveNow();
      if (particleCount_ > countMax)
        particleCount_ = countMax;
      ImGui::BeginDisabled(vpickActive);
      if (pSliderInt(TI(countLabel, "##count").c_str(), &particleCount_, 1,
                     countMax)) {
        // 原地更新已有emitter的maxParticles, 不重建emitter
        // 重建会丢失per-emitter状态并触发initialFill爆发
        if (!emitterIds_.empty() && g_particleSystem) {
          int nEm = (int)emitterIds_.size();
          for (int id : emitterIds_) {
            EmitterConfig *emp = emById(id); // 路由
            if (!emp)
              continue;
            emp->maxParticles = std::max(particleCount_ / nEm, 1);
          }
        }
      }
      ImGui::EndDisabled();
      if (vpickActive && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s",
                          _(u8"自选模式下数量由「自选」窗口逐分类管理"));
      if (isFw && pSliderWasHovered())
        ImGui::SetTooltip(
            "%s", _(u8"同时存在的烟花场数(升空至爆花消散); 爆星/曳尾不另占名额"));
    }
    if ((ParticleType)selectedType_ == ParticleType::Rain) {
      // 雨速由类型默认speedBase内部标定, 无用户可调项 (paramSpeed_滑条保留但雨不再展示)
      // 下限0 — 不透明度=彩虹清晰度, 0=最清晰必须可达
      pSliderFloat(TI(u8"不透明度", "##rainalpha").c_str(), &paramAlpha_,
                   0.0f, 1.0f, "%.3f");
      // 固定位置(彩虹)模式下语义提示
      if (emitPositionMode_ == 4 && pSliderWasHovered())
        ImGui::SetTooltip("%s",
            _(u8"不透明度=彩虹清晰度: 0最清晰, 1不可见, 线性过渡 "
              u8"(最清晰时彩虹透明度0.5); 同时控制雨丝浓度。"
              u8"环境参数「光照强度」为额外清晰度系数: 1最清晰, 0/2线性衰减到不可见"));
    } else if ((ParticleType)selectedType_ == ParticleType::SnowHail) {
      // 雪雹坠速/翻滚由类型物理标定(内部speedBase/vfxE/vfxF恒1.0),
      // flake坠速=质量物理(默认mass0.1→450px/s), 用户经"质量"滑条调节
    }
    // 非环境参数(质量/大小/寿命/速度/发射率)变更 → 清除该类型所有粒子,
    // 由发射器按新参数即时重发 (雨/水波在 killTypeParticles 内部豁免)
    // 全屏slot粒子在FS系统 — 双系统一并清杀, 否则长寿命粒子(鱼群
    // 寿命30=无限)永不变新参数=用户所见"改大小/寿命全屏粒子无更新"
    {
      const bool emitParamChanged =
          snapMass != paramMass_ || snapSize != paramSize_ ||
          snapLife != paramLife_ || snapSpeed != paramSpeed_ ||
          snapEmit != paramEmitRate_;
      if (emitParamChanged) {
        if (g_particleSystem)
          g_particleSystem->killTypeParticles(selectedType_);
        if (g_particleSystemFS) {
          g_particleSystemFS->killTypeParticles(selectedType_);
          fsPboInvalidate_ = true; // FS该类型粒子将被清 → 旧帧画面失效
        }
      }
    }
    ImGui::EndDisabled();
    // 特效参数 (雨/雪/闪电/体积云雾烟火/全图水波)
    {
      ParticleType pt = (ParticleType)selectedType_;
      // 动态注册类别可携带"面板参数声明"(register_type
      // panel字段: 扩展自描述滑条=标签/vfx通道/范围/格式/提示, 数据驱动);
      // 声明存在时通用渲染之 — 核心零类型特判, 任何扩展类别可自定义参数UI。
      const auto& regPanel =
          ParticleRegistry::instance().panelParamsOf(selectedType_);
      const bool hasCustomPanel = !regPanel.empty();
      bool showVfx =
          (pt == ParticleType::Rain || pt == ParticleType::Fish ||
           pt == ParticleType::SnowHail || pt == ParticleType::Lightning ||
           pt == ParticleType::Fire || pt == ParticleType::Firework ||
           pt == ParticleType::CloudMist || pt == ParticleType::Smoke ||
           pt == ParticleType::Ripple || pt == ParticleType::Bird ||
           pt == ParticleType::Insect || hasCustomPanel);
      if (showVfx) {
        ImGui::Separator();
        ImGui::TextColored(getAccentColor(), _(u8"特效参数"));
        if (isRipple && ImGui::IsItemHovered())
          ImGui::SetTooltip("%s", _(u8"在图上移动/点击鼠标产生水波"));
        if (pt == ParticleType::Bird) {
          // 飞鸟: vfxA=扇翅频率, vfxC=鼠标吸引, vfxF=飞行速度 (类昆虫)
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
            ImGui::SetTooltip("%s", _(u8"昆虫自发光强度: 0=熄灭(含虚幻种类), "
                                      u8"1.5=爆闪. 虚幻种类默认1.0, 其他默认0"));
          vfxB_ = std::clamp(vfxB_, 0.0f, 1.5f);
          pSliderFloat(TI(u8"鼠标吸引", "##attract").c_str(), &vfxC_,
                       -1.0f, 1.0f, "%.3f");
          if (pSliderWasHovered())
            ImGui::SetTooltip("%s",
                              _(u8"正值吸引(昆虫绕鼠标飞行), 负值驱散(半径×0.33). 绝对值=影响半径(图片半宽的倍数)"));
          vfxC_ = std::clamp(vfxC_, -1.0f, 1.0f);
          mouseAttract_ = vfxC_;
          // 飞行速度倍率 — 1=各模型原生速度, 0=悬停, 最大3倍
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
          // Fish槽位=鱼群专属 —
          // 不提供雪语义的"蓬松度/闪光/翻滚"三滑条;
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
          case ParticleType::SnowHail:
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
          case ParticleType::CloudMist:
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
          // 鱼群(Fish槽位)不显示通用vfxA/B/C三滑条 —
          // 鱼群无蓬松度/闪光/翻滚语义(尾摆幅度=vfxB在鱼群分支单独显示)
          // 有面板声明的类别由声明渲染专属滑条(见上方regPanel),
          // 同样跳过通用三滑条
          bool isFishPanel = (pt == ParticleType::Fish) || hasCustomPanel;
          bool vfxAChanged = false, vfxBChanged = false, vfxCChanged = false;
          if (!isFishPanel) {
            float vfxAMax = isRipple ? 1.0f : 1.5f;
            const char *vfxAFmt = "%.3f";
            vfxAChanged = pSliderFloat(TI(la, "##vfxA").c_str(), &vfxA_, 0.0f, vfxAMax, vfxAFmt);
            // 火焰强度语义提示 — 0=几乎无火; 喷枪/喷射火舌=喷射力度(长度/平直度)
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
          // 面板声明渲染 — 扩展类别(register_type panel)的
          // 自描述滑条(标签/vfx通道/范围/格式/提示), 与内置滑条同管线
          // (vfxX_ → applyCustomParamsToEmitters通用同步/存档)
          if (hasCustomPanel) {
            for (const auto& pp : regPanel) {
              float* val = nullptr;
              const char* id = "##regvfx";
              // param="vfxA".."vfxF" → 绑定对应面板状态槽
              char ch = pp.param.size() >= 4 ? pp.param[3] : '?';
              switch (ch) {
                case 'A': val = &vfxA_; id = "##regvfxA"; break;
                case 'B': val = &vfxB_; id = "##regvfxB"; break;
                case 'C': val = &vfxC_; id = "##regvfxC"; break;
                case 'D': val = &vfxD_; id = "##regvfxD"; break;
                case 'E': val = &vfxE_; id = "##regvfxE"; break;
                case 'F': val = &vfxF_; id = "##regvfxF"; break;
                default: break;
              }
              if (!val) continue;
              const char* fmt = pp.fmt.empty() ? "%.3f" : pp.fmt.c_str();
              if (pSliderFloat(TI(pp.label.c_str(), id).c_str(), val,
                               pp.minV, pp.maxV, fmt))
                anyVfxChanged = true;
              if (pSliderWasHovered() && !pp.tip.empty())
                ImGui::SetTooltip("%s", _(pp.tip.c_str()));
              *val = std::clamp(*val, pp.minV, pp.maxV);
              // 动态类型
              // vfxC滑条拖动时同步mouseAttract_(与内置鱼群同语义) —
              // 否则mouseAttract_停留声明默认值, 用户拉正滑条
              // CPU仍负值驱散模式=极性失联。
              if (val == &vfxC_)
                mouseAttract_ = vfxC_;
            }
          }
          // 鱼群
          if (pt == ParticleType::Fish) {
            // 鱼群无独立"水波透视"滑条 —
            // 必须复用水波(Ripple)的透视参数: 水下近大远小/折射透视全部由
            // 水波特效的「透视效果」滑条驱动, 鱼群不再有独立透视参数
            // 无"编队紧凑度"(vfxD)滑条 — 群游间距由
            // 类型物理标定恒1.0, CS packMul消费同步移除
            // 鼠标吸引滑条 — 与昆虫/飞鸟完全同源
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
            // 游动速度系数 — 实际游速=物种巡航×系数
            // (vfxF→emitParams.w→cs_physics maxSpdF×flyMulF/cs_emit与cpuBurst
            //  出生初速×flyMulF, 0~3与滑条一致; 与飞鸟/昆虫"飞行速度"同管线,
            // 应用走applyCustomParamsToEmitters通用同步, i18n经TI/_)
            if (pSliderFloat(TI(u8"游动速度", "##fishspd").c_str(), &vfxF_,
                             0.0f, 3.0f, "%.2f")) anyVfxChanged = true;
            if (pSliderWasHovered())
              ImGui::SetTooltip("%s", _(u8"游速倍率: 0=悬停, 1.0=原速, 3.0=极速"));
            vfxF_ = std::clamp(vfxF_, 0.0f, 3.0f);
          }
          // 雪雹 vfxD 发光强度 (无vfxE坠速/vfxF翻滚滑条)
          // 标签"发光强度" — 同昆虫滑条语义;
          // 全10变体均消费emitGain
          if (pt == ParticleType::SnowHail) {
            if (pSliderFloat(TI(u8"发光强度", "##boltD").c_str(), &vfxD_, 0.0f, 1.5f, "%.3f")) anyVfxChanged = true;
            if (pSliderWasHovered())
              ImGui::SetTooltip("%s", _(u8"全部变体自发光强度: 0=熄灭, 0.6=默认, 1.5=爆闪"));
            // 雪雹坠速/翻滚由类型物理标定(内部恒1.0), 雪flake坠速由质量物理决定
          }
          // 火焰喷射方向 — 角度0~360°(0=上, 90=右, 顺时针, 与面板风向同语义);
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
              // θ=0~360°顺时针(0=上); 向量=(sinθ,cosθ)
              float jetRad = vfxE_ * 3.14159265f / 180.0f;
              if (!emitterIds_.empty() && g_particleSystem) {
                for (int id : emitterIds_) {
                  EmitterConfig *emp = emById(id); // 路由
                  if (!emp)
                    continue;
                  EmitterConfig &em = *emp;
                  if (em.type != (int)ParticleType::Fire) continue;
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
          if (pt == ParticleType::CloudMist) {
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
          // 非环境特效参数变更 → 清除该类型所有粒子, 由发射器按新参数即时重发
          // (水波/雨在 killTypeParticles 内部豁免; 环境参数风力/风向不在此触发)
          // 当前slot可能在FS系统 → 双系统都清该类型(无emitter侧零开销)
          if (g_particleSystem) {
            int kT = (int)pt;
            g_particleSystem->killTypeParticles(kT);
            if (g_particleSystemFS) {
              g_particleSystemFS->killTypeParticles(kT);
              fsPboInvalidate_ = true; // FS该类型粒子将被清 → 旧帧画面失效
            }
          }
          // 写入当前 slot 的 emitters
          for (int id : emitterIds_) {
            EmitterConfig *emp = emById(id); // 路由
            if (!emp)
              continue;
            EmitterConfig &em = *emp;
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
              if (em.type == (int)ParticleType::Ripple ||
                  em.type == (int)ParticleType::Splash) {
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
    bool colorEnabled = (useCustomColor_ || forceInsectColor) && !randomModel;
    ImGui::BeginDisabled(isRipple);
    // v45: 随机模型时禁用颜色开关
    if (randomModel)
      ImGui::BeginDisabled();
    if (ImGui::Checkbox(TI(u8"自定义颜色", "##customcolor").c_str(),
                        &useCustomColor_)) {
      // 取消勾选自定义颜色时恢复默认颜色和透明通道:
      // 颜色由colorEnabled=false→em.colorHue=-1哨兵→GPU实时回本色;
      // alpha无哨兵(emitter无条件消费), 必须重置面板默认值→panelChanged
      // (快照含paramAlpha_)同帧推送em.colorAlpha→GPU实时覆盖存量粒子。
      if (!useCustomColor_)
        paramAlpha_ = defaultAlphaOf(selectedType_, paramTexIdx_);
      // 开关当帧重算 — 推送块/色块UI即时反映新状态(否则取消勾选帧
      // 仍按旧值写用户色/alpha, 勾选帧仍写-1哨兵, 各滞后一帧)
      colorEnabled = (useCustomColor_ || forceInsectColor) && !randomModel;
    }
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
      // 本块把面板
      // 成员写入当前slot发射器, 必须变更驱动 — 打包全部被写字段与上次推送
      // 快照比对, 无变化零写入。若每帧无条件全量覆写, 后果: 面板打开期间
      // 外部修改(RPC emitters.update / 扩展watchdog自愈)一帧内被面板陈旧值
      // 清洗, 与扩展周期自愈对撞=参数永不出头+每周期一帧跳变=用户所见"爆闪"。
      // 交互变更(滑条/
      // 开关/选色)才全量推送一次, last-writer-wins语义与anyVfxChanged块一致。
      float sf[48] = {0};
      int si2[12] = {0};
      {
        const float* fp[] = {
            &paramWindFactor_, &paramSize_,    &paramLife_,
            &paramSpeed_,      &paramMass_,    &paramEmitRate_,
            &paramHue_,        &paramSaturation_, &paramLightness_,
            &paramAlpha_,      &vfxA_,         &vfxB_,
            &vfxC_,            &vfxD_,         &vfxE_,
            &vfxF_,            &glowR_,        &glowG_,
            &glowB_,           &fwSfxVolume_,  &anisoR_,
            &anisoG_,          &anisoB_,       &anisoStrength_,
            &normalStrength_,  &lightDirRoll_, &lightDirPitch_,
            &lightDirStr_,     &envAmbientCoef_, &breezeScale_,
            &airwaveScale_,    &viewAngle_};
        // 循环界必须取自数组本身(不能硬编码条目数,
        // 否则越界读栈垃圾指针解引用 — 无扩展环境面板SEH风暴;
        // 恰好可读时垃圾float每帧变→panelChanged恒真, 防闪烁静默失效)
        constexpr int kFpN = (int)(sizeof(fp) / sizeof(fp[0]));
        static_assert(kFpN <= 48, "fp[] exceeds sf[48] snapshot");
        for (int pi = 0; pi < kFpN; pi++) sf[pi] = *fp[pi];
        si2[0] = particleCount_;  si2[1] = selectedType_;
        si2[2] = paramTexIdx_;    si2[3] = anisoMode_;
        si2[4] = fwMaxRandomKinds_; si2[5] = paramMeshIdx_;
        si2[6] = (int)useCustomColor_;  si2[7] = (int)normalMapEnabled_;
        si2[8] = (int)stardustEnabled_;
      }
      bool panelChanged = !panelPushShadow_.valid ||
                          memcmp(sf, panelPushShadow_.f, sizeof(sf)) != 0 ||
                          memcmp(si2, panelPushShadow_.i, sizeof(si2)) != 0;
      if (panelChanged) {
        panelPushShadow_.valid = true;
        memcpy(panelPushShadow_.f, sf, sizeof(sf));
        memcpy(panelPushShadow_.i, si2, sizeof(si2));
      int nEm = (int)emitterIds_.size();
      // 自选模式 — maxParticles/emitRate按各emitter变体的自选数量
      // 分配(按em.textureIndex查variantCounts_表), 禁止均分覆写创建时分配
      bool vpick = variantPickActiveNow();
      int vpickTotal = 0;
      if (vpick) {
        for (int i = 0; i < variantCountN_; i++)
          vpickTotal += (std::max)(variantCounts_[i], 0);
        if (vpickTotal <= 0)
          vpick = false; // 防御(ActiveNow已保证非全0)
      }
      const int vpickCap = particleCountCapOf(selectedType_);
      for (int id : emitterIds_) {
        EmitterConfig *emp = emById(id); // 路由
        if (!emp)
          continue;
        EmitterConfig &em = *emp;
        em.windFactorOverride = paramWindFactor_;
        em.sizeOverride = paramSize_;
        em.lifeOverride = paramLife_;
        em.speedOverride = paramSpeed_;
        em.massOverride = paramMass_;
        if (vpick && em.textureIndex >= 0 &&
            em.textureIndex < variantCountN_ &&
            variantCounts_[em.textureIndex] > 0) {
          // 自选emitter: 数量/发射率=该变体占比(与createCustomEmitter同式)
          int qty = variantCounts_[em.textureIndex];
          em.maxParticles = std::clamp(qty, 1, vpickCap);
          em.emitRate = paramEmitRate_ * (float)qty / (float)vpickTotal;
        } else {
          em.emitRate = paramEmitRate_;
          em.maxParticles = std::max(particleCount_ / nEm, 1);
        }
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
        // 视角 per-emitter (视角滑条只影响当前slot粒子, 禁全局)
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
      } // end if (panelChanged)
    }
  }

  // v52: 环境参数折叠类别位于面板底部 (默认折叠)
  // 内含: 风力/风向/湍流 + 方向光照4参数 + 微风/声浪系数 + 像素碰撞
  // (视角滑条在主面板「发射位置」上方, 水波时禁用)
  // 风力/风向/湍流对水波生效 (渲染层风生微波) — 水波时不再禁用
  ImGui::Separator();
  if (ImGui::CollapsingHeader(TI(u8"环境参数", "###envparams").c_str())) {
  pSliderFloat(TI(u8"风力", "##wind").c_str(), &windStrength_, 0.0f,
               30.0f, "%.3f");
  {
    // 风向=浮点角度滑条 0~360°, 从12/0点(上)起顺时针连续:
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

  // 视角(俯→仰)滑条在主面板「发射位置」上方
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
    extern std::recursive_mutex g_imgPartMtx;   // 写imageParticles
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
        // 字段级比较 — memcmp会连同bool后padding垃圾字节(栈残留
        // 逐帧变化)一起比较, 每帧误判changed→saveToJson每帧
        // 全量写盘(SSD磨损+I/O卡顿); operator==对padding免疫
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

  // 模型自选窗口(独立小窗口, 主面板之后渲染; 面板矩形已就绪供定位)
  renderVariantPicker();

  // ── 固定发射位置十字星图标 — 全部固定位置slot同时显示 ──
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
      // 翻转下图标画在镜像位置(ImGui前景层不受FB镜像,
      // 手动与渲染内容同轴对齐; 发射源本身不动 — 视觉=镜像位置)
      if (mouseFlipActive())
        ix = 2.0f * mouseFlipAxisX() - ix;
      const bool isCur = (si == currentSlot_);
      const float arm = 12.0f;  // 线段外端距中心
      const float gap = 3.0f;   // 内端距中心 (四条短线互不相接)
      // 十字星统一橙色黑边 — 选中/非选中不变色,
      // 只在鼠标交互(hover/拖拽)时变白色
      ImU32 col = ImGui::GetColorU32(ImVec4(1.00f, 0.55f, 0.10f, 0.95f)); // 橙
      ImU32 colBg = ImGui::GetColorU32(ImVec4(0.00f, 0.00f, 0.00f, 0.85f)); // 黑边
      if ((si == hoverSlot) || (emitIconDragging_ && isCur))
        col = ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 1.0f)); // 交互中白
      // 半径圆圈 — 半透明橙色, 只在粒子选中(当前slot)时显示
      if (irad > 2.0f && isCur) {
        ImU32 colC = ImGui::GetColorU32(ImVec4(1.00f, 0.55f, 0.10f, 0.45f));
        dl->AddCircle(ImVec2(ix, iy), irad, colC, 48, 2.0f);
      }
      // 四条独立短线 (上下左右), 中心留gap不相接 —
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
  // 混合撤销/重做 — 粒子恢复回调 (OverlayState::undo/redo恢复粒子后
  // 重建发射器+面板; 主线程调用, applySettingsList内部自行路由owner线程)
  ::g_overlay.onParticlesRestored = [] {
    if (g_particleUI)
      g_particleUI->restoreFromPersisted();
  };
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
          cp.settings.windStrength = p.value("windStrength", 3.0f);   // 默认3
          // 直接读角度0~360°(0=上,顺时针), 不兼容旧时钟档
          cp.settings.windDirection = p.value("windDirection", 300.0f);
          cp.settings.turbulence = p.value("turbulence", 1.0f);
          cp.settings.scope = p.value("scope", 1);
          cp.settings.selectedType = p.value("selectedType", 0);
          // 动态类型按名解析(注册序无关; 不可解析保留
          // 备忘, 应用时emission守卫兜底 — 预设非自动发射, 无需休眠)
          if (p.contains("selectedTypeName")) {
            cp.settings.selectedTypeName =
                p.value("selectedTypeName", std::string());
            if (!cp.settings.selectedTypeName.empty() &&
                cp.settings.selectedType >= (int)ParticleType::Count) {
              int byName = ParticleRegistry::instance().typeByName(
                  cp.settings.selectedTypeName);
              if (byName >= 0)
                cp.settings.selectedType = byName;
            }
          }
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
           cp.settings.vfxE = p.value("vfxE", 0.0f); // 直接读角度0~360°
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
              std::clamp(p.value("emitRadius", 0.0f), 0.0f, 1.0f);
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
  // 值初始化{}压平栈残留padding — 5个bool后各3字节padding为栈
  // 垃圾(逐帧变化); 比较已用operator==(padding免疫, 见下自动持久化块),
  // 此处零初始化为防御性加固(防memcmp复用复发每帧写盘)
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
  // 动态类型名字同步(面板→设置的持久化方向;
  // 休眠槽(扩展缺席meta=null)回填setMembersFromSettings存下的备忘,
  // 保证面板任何回写/resave不丢名)
  if (selectedType_ >= (int)ParticleType::Count) {
    const auto* tm = ParticleRegistry::instance().getTypeMeta(selectedType_);
    if (tm)
      s.selectedTypeName = tm->name;
    else
      s.selectedTypeName = selectedTypeNameMemo_;
  }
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
  s.emitRadius = emitRadius_;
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
  // 模型自选列表
  s.variantCountN = variantCountN_;
  if (variantCountN_ > 0)
    memcpy(s.variantCounts, variantCounts_,
           sizeof(int) * (size_t)variantCountN_);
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
  selectedTypeNameMemo_ = s.selectedTypeName; // 名字备忘透传(休眠槽保名)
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
  emitRadius_ = std::clamp(s.emitRadius, 0.0f, 1.0f);
  vfxA_ = s.vfxA;
  vfxB_ = s.vfxB;
  vfxC_ = s.vfxC;
  vfxD_ = s.vfxD;
  vfxE_ = s.vfxE; // 直接读角度0~360°, 不兼容旧时钟档
  vfxF_ = s.vfxF;
  glowR_ = s.glowR;
  glowG_ = s.glowG;
  glowB_ = s.glowB;
  fwSfxVolume_ = std::clamp(s.fwSfxVolume, 0.0f, 1.0f);
  fwMaxRandomKinds_ = std::clamp(s.fwMaxRandomKinds, 1, 10);
  viewAngle_ = s.viewAngle;
  // 加载设置后同步 mouseAttract_ ← vfxC_ (否则鼠标吸引参数无效果)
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
  // 模型自选列表(长度钳到容量; 面板打开时=持久化数据)
  variantCountN_ = std::clamp(s.variantCountN, 0, (int)kMaxVariantsPerType);
  if (variantCountN_ > 0)
    memcpy(variantCounts_, s.variantCounts,
           sizeof(int) * (size_t)variantCountN_);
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

// 应用自选列表 — 写面板镜像+清场+重建当前slot发射器。整包闭包
// 路由owner原子执行(同switchVariant竞态防护: 写→清场→重建无窗口)。
// n<=0或全0=清空(回随机模式); 持久化由renderUI auto-save下一帧自动写盘
// (getSettings携带列表, operator!=触发saveToJson)。
void ParticleUI::applyVariantCounts(const int *counts, int n) {
  std::array<int, kMaxVariantsPerType> buf{};
  int nn = std::clamp(n, 0, (int)kMaxVariantsPerType);
  bool any = false;
  for (int i = 0; i < nn; i++) {
    buf[(size_t)i] = (std::max)(counts[i], 0);
    if (buf[(size_t)i] > 0)
      any = true;
  }
  if (!any)
    nn = 0; // 全0归一化为空列表(=随机模式, 存储干净)
  auto apply = [this, buf, nn]() {
    variantCountN_ = nn;
    if (nn > 0)
      memcpy(variantCounts_, buf.data(), sizeof(int) * (size_t)nn);
    pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场
    rebuildCurrentSlotEmitter();
    currentPreset_ = -1;
  };
  if (!onParticleOwnerThread() && particleRouteActive())
    particleRunOnOwner(apply);
  else
    apply();
}

// 模型自选窗口 — "分类"=随机时"自选"按钮弹出的独立小窗口。
// 每分类一行数量滑条(0~类型上限, 带左右微调按钮); ≤12行窗口自适应高度,
// >12行列表区固定12行高+滚动条; 底部居中"取消"(恢复全0=回随机模式)与
// "确定"(应用列表; 持久化经auto-save自动写图片json)。
// 窗口宽度自适应最长分类名(滑条区基准宽+标签宽, 长名自动加宽)。
// 列表数据源=fillVariantNames(内置名+lua register_variant动态域合并,
// 运行期注册/改名/注销每帧即时刷新 — 零硬编码, 支持扩展)。
void ParticleUI::renderVariantPicker() {
  if (!variantPickOpen_)
    return;
  // 数据源: 与"分类"下拉框同款(内置+registry动态域, 每帧刷新支持lua扩展)
  const char *variantNames[kMaxVariantsPerType];
  int variantCount = fillVariantNames(selectedType_, variantNames);
  int countMax = (std::max)(particleCountCapOf(selectedType_), 1);
  // 列表为空/单分类: 按钮本不该可见(防御直接关闭)
  if (variantCount <= 1) {
    variantPickOpen_ = false;
    return;
  }
  // lua运行期注册/注销变体 → 编辑缓冲对齐当前列表长度(多补0/少截断)
  if (variantPickBufN_ != variantCount) {
    if (variantCount > variantPickBufN_)
      for (int i = variantPickBufN_; i < variantCount; i++)
        variantPickBuf_[i] = 0;
    variantPickBufN_ = variantCount;
  }
  // 滑条区基准宽(320×2/3); 长分类名仍自动加宽
  const float pickW = uiPx(320.0f * 2.0f / 3.0f);
  // 窗口宽度自适应 — 最长分类名决定行宽(基准pickW, 长名自动加宽)。
  // 注: child宽0=fill父窗口+child内无PushItemWidth(=child宽×0.65),
  // 父窗口AlwaysAutoResize测不到child内部行的真实宽度 → 窗口宽死锁,
  // 行尾分类名标签被child裁剪(fish 36分类名不可见)。
  const ImGuiStyle &st = ImGui::GetStyle();
  const int listMaxRows = 12;
  const bool scrolled = variantPickBufN_ > listMaxRows;
  float labelMaxW = 0.0f; // 最长分类名宽(pLabelRight标签在滑条区右侧)
  for (int i = 0; i < variantCount; i++)
    labelMaxW = (std::max)(
        labelMaxW,
        ImGui::CalcTextSize(variantNames[i] ? variantNames[i] : "").x);
  labelMaxW = (std::min)(labelMaxW, uiPx(220.0f)); // 防超长名爆屏
  // pSliderInt行宽 = ItemWidth + ItemSpacing.x + 标签宽(按钮与2px间距相消)
  float chromeW = st.ItemSpacing.x + labelMaxW + st.WindowPadding.x * 2.0f;
  // 滚动列表区(child): 垂直滚动条占位 + child边框与其内WindowPadding
  // (bordered child padding生效, 见imgui.cpp Begin: 仅无边框child才归零)
  const float scrollChromeW =
      st.ScrollbarSize + st.ChildBorderSize * 2.0f
      + st.WindowPadding.x * 2.0f;
  if (scrolled)
    chromeW += scrollChromeW;
  float itemW = (std::max)(uiPx(140.0f), pickW - chromeW); // 滑条区固定宽
  float rowW = itemW + st.ItemSpacing.x + labelMaxW;       // 最长行总宽
  const float estW = itemW + chromeW;                      // 窗口预计宽(定位用)
  // 打开时定位: 主面板右侧(超屏则左侧), 顶对齐面板
  if (!variantPickPlaced_) {
    variantPickPlaced_ = true;
    float px = panelRight_ + uiPx(8.0f);
    float sw = g_viewer.screenW > 0 ? (float)g_viewer.screenW : 1920.0f;
    if (px + estW > sw - 8.0f)
      px = (std::max)(8.0f, panelLeft_ - estW - uiPx(8.0f));
    variantPickX_ = px;
    variantPickY_ = panelTop_;
    ImGui::SetNextWindowPos(ImVec2(variantPickX_, variantPickY_),
                            ImGuiCond_Always);
  }
  ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse |
                           ImGuiWindowFlags_AlwaysAutoResize |
                           ImGuiWindowFlags_NoSavedSettings;
  if (!ImGui::Begin(_(u8"模型自选"), nullptr, flags)) {
    ImGui::End();
    return;
  }
  // 固定ItemWidth → 行宽恒定, AlwaysAutoResize稳定收敛(消除窗口宽↔
  // 滑条宽循环依赖; PushItemWidth按窗口生效, scrolled时在child内单独设)
  if (!scrolled)
    ImGui::PushItemWidth(itemW);
  // 列表区: ≤12行窗口自适应; >12行固定12行高+滚动条
  if (scrolled) {
    float rowH = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y;
    // 12行净高(末行间距不算) + 上下FramePadding
    float listH = rowH * (float)listMaxRows - ImGui::GetStyle().ItemSpacing.y
                  + ImGui::GetStyle().FramePadding.y * 2.0f;
    // child宽显式=最长行(+滚动条+边框+child内边距), 替换旧0(fill父窗口
    // → 窗口宽死锁+标签被child裁剪)
    ImGui::BeginChild("##vpicklist",
                      ImVec2(rowW + scrollChromeW, listH), true);
    ImGui::PushItemWidth(itemW);
  }
  char rowLabel[128];
  for (int i = 0; i < variantPickBufN_; i++) {
    snprintf(rowLabel, sizeof(rowLabel), "%s##vc%d",
             variantNames[i] ? variantNames[i] : "", i);
    pSliderInt(rowLabel, &variantPickBuf_[i], 0, countMax, "%d");
  }
  if (scrolled) {
    ImGui::PopItemWidth();
    ImGui::EndChild();
  } else {
    ImGui::PopItemWidth();
  }
  // 底部居中: "取消"(恢复全0) / "确定"(应用+持久化)
  ImGui::Separator();
  {
    const char *cancelTxt = _(u8"取消");
    const char *okTxt = _(u8"确定");
    float btnPad = ImGui::GetStyle().FramePadding.x * 2.0f;
    float wCancel = ImGui::CalcTextSize(cancelTxt).x + btnPad + uiPx(16.0f);
    float wOk = ImGui::CalcTextSize(okTxt).x + btnPad + uiPx(16.0f);
    float bw = (std::max)(wCancel, wOk);
    float spacing = ImGui::GetStyle().ItemSpacing.x;
    float avail = ImGui::GetWindowSize().x;
    float cx = (avail - (bw * 2.0f + spacing)) * 0.5f;
    if (cx < 0.0f)
      cx = 0.0f;
    ImGui::SetCursorPosX(cx);
    if (ImGui::Button(cancelTxt, ImVec2(bw, 0))) {
      for (int i = 0; i < variantPickBufN_; i++)
        variantPickBuf_[i] = 0;
      applyVariantCounts(variantPickBuf_, variantPickBufN_); // 恢复全0=随机
      variantPickOpen_ = false;
    }
    ImGui::SameLine(0.0f, spacing);
    if (ImGui::Button(okTxt, ImVec2(bw, 0))) {
      applyVariantCounts(variantPickBuf_, variantPickBufN_);
      variantPickOpen_ = false;
    }
  }
  ImGui::End();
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
      (t == (int)ParticleType::Fire || t == (int)ParticleType::CloudMist ||
       t == (int)ParticleType::Smoke);
  // 火星流星(sv8): ImageArea外完全不可见 + 流星高速短命(1~2s)没有
  // "图外生成再落入"的富余 — 顶部/底部/逆风侧发射域必须锚在图片内侧
  // (与火/蒸汽/烟雾同策略), 否则流星在图外烧尽=完全不显示
  const bool meteorInside =
      (t == (int)ParticleType::Spark && s.paramTexIdx == 9);
  // Fish槽位=鱼群专属 —
  // 顶部/底部发射域与飞鸟同款(图内上/下1/3; 图外出生+游动域=图外=鱼不显示)
  // isFish判定通用化到鱼行为域 — behaviorOf(t)==Fish
  // 覆盖所有注册为behavior=6的动态类型(禁特化具体类型id); 面板非全屏发射器
  // 位姿(顶/底1/3带/逆风侧/固定位置半径/风向dirCone)与内置鱼群同款。
  const bool isFish = (t == (int)ParticleType::Fish) ||
      (t >= (int)ParticleType::Count && t < kMaxParticleTypes &&
       ParticleRegistry::instance().behaviorOf(t) == (int)ParticleType::Fish);
  e.emitPositionMode = s.emitPositionMode;
  // viewAngle不再每帧从面板同步 — 粒子运行禁依赖UI(否则RPC emitters.update
  // 的视角写入会被每帧覆写清洗)。参数走事件驱动: panelChanged推送/创建路径
  // createCustomEmitter/emitters.update。本函数每帧只刷位姿pos/size+风力。
  // 逆风侧发射域扩展: 风力把粒子吹向顺风侧, 导致逆风侧粒子稀少。
  // 在逆风方向延伸发射域(图外), 使粒子从逆风侧图外生成再被风吹入画面。
  // 无随机风向 → 所有方向(0≡12=上)都参与逆风扩展。
  // 扩展量 ∝ 风感度: wf=0 不扩展, wf=15(满) 扩展 0.30
  float upShiftX = 0.0f, upShiftY = 0.0f; // 中心偏移 (向逆风方向)
  float upSizeX = 0.0f, upSizeY = 0.0f;   // 尺寸增加
  if (!volInside && !meteorInside) { // 流星发射域恒锚图片内, 禁图外扩展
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
  // per-emitter 面板风: slot各自的风力×风向/湍流写入emitter
  // (每帧由 syncAllEmitterTransforms→本函数刷新, 面板实时修改立即生效)
  // 风向=浮点角度0~360°, 12/0点(上)起顺时针连续; 向量=(sinθ,cosθ):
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
      // 鱼群与飞鸟同款 — 图外出生+CS游动域=发射盒=图外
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
      // 流星同此 — 顶部模式下从图片内顶带划落 (图外不可见)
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
      // 飞鸟/鱼群底部: 发射+活动都限制在图片下部 1/3 (鱼群同鸟)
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
      // θ=0~360°(0=上,90=右); 水平分量=sinθ
      float windRad = s.windDirection * 3.14159265f / 180.0f;
      float wdx = sinf(windRad);
      float flyX = (fabsf(wdx) > 0.2f) ? ((wdx > 0.0f) ? 1.0f : -1.0f) : 1.0f;
      e.dirX = flyX;
      e.dirY = 0.0f;
      e.dirZ = 0.0f;
      float band = sw * 0.10f;
      // 出生在图片外部 — 盒心=入口边外侧(图外), 鸟从图外飞入。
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
      // 鱼群逆风侧 — 逆着水波风向穿过水面mask (非水平横穿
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
    // θ=0~360°顺时针(0=上); 向量=(sinθ,cosθ)
    float windRad = s.windDirection * 3.14159265f / 180.0f;
    float wdx = sinf(windRad), wdy = cosf(windRad);
    if (volInside || meteorInside) {
      // 内侧逆风带, 避免 ImageArea 外不可见
      // 流星同此 + dirX记录进场水平方向(向顺风侧) —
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
    // emitPosY=1=屏幕上方 → 世界Y+向上 → (emitPosY-0.5)
    // (勿用(0.5-emitPosY): 与Y轴相反, 会导致固定位置上下镜像)
    e.posY = oy + (s.emitPosY - 0.5f) * sh;
    e.posZ = 0;
    int st = s.selectedType;
    // 半径>0 → 出生圆盘/飞鸟昆虫活动范围 = 位置+半径 (允许图外)
    // 半径归一化0~1对应图片长/宽中较大者: R = radius * max(sw, sh)
    float emitR = std::clamp(s.emitRadius, 0.0f, 1.0f) * (std::max)(sw, sh);
    if (st == (int)ParticleType::Rain) {
      // 雨「固定位置」=彩虹 — 全屏FS消费em.sizeX当彩虹圆半径,
      // 恒DiskXY真值(0=点也合法), 禁走通用0.1sw兜底(会把半径0错读成大圆)
      e.shape = EmitterShape::DiskXY;
      e.sizeX = emitR;
      e.sizeY = emitR;
      e.sizeZ = 40.0f;
    } else if (emitR > 0.5f) {
      e.shape = EmitterShape::DiskXY;
      e.sizeX = emitR;
      e.sizeY = emitR;
      e.sizeZ = 40.0f;
    } else if (isFish) {
      // 鱼固定位置半径0 → 出生点=(x,y)单点 + 活动范围
      // 全图。size哨兵0: cs_emit圆盘公式退化单点; cs_physics域钳
      // (max(esz)>0.5门控)不覆盖bounds=全局域, 圆形钳r>0.5不生效=全图。
      // isFish行为域判定(含动态鱼类型, behaviorOf==Fish, 不能只特判st==Fish)。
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
  case 5: { // 全屏 — 主系统兜底(FS系统init失败时降级:
    // 发射盒=整个scope=图片全域, 粒子仍限制在图片AABB内; 正常路径此case
    // 不会进主系统 — mode5的emitter路由g_particleSystemFS)
    e.posX = ox + upShiftX;
    e.posY = oy + upShiftY;
    e.posZ = 0;
    e.sizeX = sw + upSizeX;
    e.sizeY = sh + upSizeY;
    e.sizeZ = 200;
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
  // 鱼群dirCone携带「自身风向」单位向量 — 洄游群(variant9,
  // paramTexIdx=10)任意模式 / 其他鱼变体非mode3时覆盖。洄游群行进方向源=
  // windEnv.xy(风力×风向), 风力=0时xy=(0,0)方向丢失 → GPU回退dirCone=自身风向
  // (mode4默认dirCone=(0,-1)=洄游朝下)。mode3非洄游群保持逆水波风向向量
  // (applyEmitterPose case3写入, 逆风侧穿越语义不变)。
  // 本函数每帧经syncAllEmitterTransforms刷新 → 风向滑条实时生效。
  if (isFish && (s.emitPositionMode != 3 || s.paramTexIdx == 10)) {
    float windRadOw = s.windDirection * 3.14159265f / 180.0f;
    e.dirX = sinf(windRadOw);
    e.dirY = cosf(windRadOw);
    e.dirZ = 0.0f;
  }
}

void ParticleUI::syncAllEmitterTransforms() {
  // 图片拖动/缩放后: 粒子靠 viewDelta 跟随, 但发射器若停在旧世界坐标,
  // 新粒子会在图外生成并被边界立刻回收 → 短寿命的第2+配置表现为"停发"
  if (!g_particleSystem)
    return;
  // 只刷新 scope 供 applyEmitterPose 使用。禁止调用 setupEnvironment():
  // 它会重写 windBase, 抹掉 updateAndRender 叠加的微风/声浪。
  // 读imageParticles且跑在粒子GL线程(updateAndRender) → 互斥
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
    // 扫描当前图的水波slot风向 — 鱼群逆风侧发射方向来源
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
      // 全屏slot(偏移ID)的位姿由renderFsToPixels→syncFsEmitterTransforms
      // 按FS世界(整屏)重算 — 此处跳过, 防止按图片区scope错误改写FS发射盒
      if (s.emitPositionMode == 5 && g_particleSystemFS)
        continue;
      for (int id : slotEmitterGroups_[si]) {
        if (fsIsFsId(id))
          continue; // 偏移ID防御跳过(上continue已覆盖)
        if (id < 0 || id >= g_particleSystem->getEmitterCount())
          continue;
        EmitterConfig &em = g_particleSystem->getEmitter(id);
        if (em.type < 0)
          continue;
        applyEmitterPose(s, em);
      }
    }
  } else if (!emitterIds_.empty()) {
    ParticleSettings s = getSettings();
    for (int id : emitterIds_) {
      if (fsIsFsId(id))
        continue; // FS位姿归syncFsEmitterTransforms
      if (id < 0 || id >= g_particleSystem->getEmitterCount())
        continue;
      EmitterConfig &em = g_particleSystem->getEmitter(id);
      if (em.type < 0)
        continue;
      applyEmitterPose(s, em);
    }
  }
}

// FS系统发射器位姿 — 世界=整个屏幕(原点=屏心, Y+向上),
// 发射盒=整屏(mode5唯一可达; 含逆风扩展让风生粒子从屏外吹入)。
// 鱼群不受水面mask约束由FS系统永不设mask天然保证(无mask=全域洄游)。
// 输出坐标×fsWorldK_换算到CS物理域(=RT px, 与主系统同款
// "CS物理在RT空间运行"), 否则RT<显示(4K k=0.5)时盒=2×视口=边缘闪烁。
void ParticleUI::applyEmitterPoseFS(const ParticleSettings &s,
                                    EmitterConfig &e) const {
  // 帧内fsScope(=窗口)优先; 首帧未跑时回退viewer屏幕尺寸(screenW_此时
  // =图片RT尺寸, 仅影响出生头几帧, 下帧sync即纠正)
  float sw = fsScopeW_ > 0.0f ? fsScopeW_
            : (g_viewer.screenW > 0 ? (float)g_viewer.screenW : (float)screenW_);
  float sh = fsScopeH_ > 0.0f ? fsScopeH_
            : (g_viewer.screenH > 0 ? (float)g_viewer.screenH : (float)screenH_);
  const float k = fsWorldK_; // 显示→RT比例 (renderFsToPixels每帧刷新)
  const int t = s.selectedType;
  // isFish行为域判定(behaviorOf==Fish)通用化 —
  // 动态鱼类型全屏slot同享dirCone风向洄游语义。
  const bool isFish = (t == (int)ParticleType::Fish) ||
      (t >= (int)ParticleType::Count && t < kMaxParticleTypes &&
       ParticleRegistry::instance().behaviorOf(t) == (int)ParticleType::Fish);
  e.emitPositionMode = s.emitPositionMode; // =5
  // viewAngle事件驱动(同applyEmitterPose) — FS侧禁每帧UI覆写
  // per-emitter 面板风(与applyEmitterPose同款); 风力=加速度×k同域
  {
    float windRad = s.windDirection * 3.14159265f / 180.0f;
    e.windBaseX = sinf(windRad) * s.windStrength * k;
    e.windBaseY = cosf(windRad) * s.windStrength * k;
    e.windTurbulence = s.turbulence;
  }
  // 逆风扩展 (mode0同款公式, 域=整屏): 风生粒子从屏外逆风侧生成再吹入
  float upShiftX = 0.0f, upShiftY = 0.0f, upSizeX = 0.0f, upSizeY = 0.0f;
  {
    float wf = std::clamp(s.paramWindFactor, 0.0f, 15.0f);
    if (wf > 0.01f) {
      float windRad = s.windDirection * 3.14159265f / 180.0f;
      float wdx = sinf(windRad), wdy = cosf(windRad);
      float f = 0.30f * (wf / 15.0f);
      upShiftX = -wdx * sw * f * 0.5f;
      upShiftY = -wdy * sh * f * 0.5f;
      upSizeX = fabsf(wdx) * sw * f;
      upSizeY = fabsf(wdy) * sh * f;
    }
  }
  // 全屏发射盒: 整屏满幅×k (鱼群CS域钳按发射盒→全域游动; 盒恰好=视口+逆风缘)
  e.posX = upShiftX * k;
  e.posY = upShiftY * k;
  e.posZ = 0;
  e.sizeX = (sw + upSizeX) * k;
  e.sizeY = (sh + upSizeY) * k;
  e.sizeZ = 200;
  // 同applyEmitterPose: 鱼群dirCone=自身风向单位向量(洄游群fsv9行进方向源)
  if (isFish) {
    float windRadOw = s.windDirection * 3.14159265f / 180.0f;
    e.dirX = sinf(windRadOw);
    e.dirY = cosf(windRadOw);
    e.dirZ = 0.0f;
  }
}

// 每帧重算全部FS slot发射器位姿(renderFsToPixels内调用, GL owner线程)
void ParticleUI::syncFsEmitterTransforms() {
  if (!g_particleSystemFS)
    return;
  std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
  extern OverlayState g_overlay;
  auto it = g_overlay.imageParticles.find(g_overlay.currentImage);
  const std::vector<ParticleSettings> *list = nullptr;
  if (it != g_overlay.imageParticles.end() && !it->second.empty())
    list = &it->second;
  else if (!lastAppliedSettings_.empty())
    list = &lastAppliedSettings_;
  if (!list)
    return;
  for (int si = 0; si < (int)list->size(); si++) {
    if (!(*list)[si].active)
      continue;
    if (si >= (int)slotEmitterGroups_.size())
      continue;
    ParticleSettings s = (*list)[si];
    if (si == currentSlot_)
      s = getSettings(); // 面板实时值
    for (int id : slotEmitterGroups_[si]) {
      if (!fsIsFsId(id))
        continue;
      int raw = fsRawId(id);
      if (raw < 0 || raw >= g_particleSystemFS->getEmitterCount())
        continue;
      EmitterConfig &em = g_particleSystemFS->getEmitter(raw);
      if (em.type < 0)
        continue;
      applyEmitterPoseFS(s, em);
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
  // 动态类型未注册(扩展缺席/冷启动sidecar解析滞后) → 跳过
  // 建发射器 — 创建侧防御(与cs未注册类型发射守卫双保险); 槽位数据与名字
  // 保留, 扩展注册时register_type按名复活重建(见particle_registry.cpp)
  if (selType >= (int)ParticleType::Count &&
      selType < kMaxParticleTypes &&
      !ParticleRegistry::instance().getTypeMeta(selType))
    return;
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
      g_particleTextures->ensureSlots(TEX_SPARK_BASE, 10); // 火星开放10种模型
      break;
    case ParticleType::Bird:
      g_particleTextures->ensureSlots(TEX_FLY_BASE, TEX_FLY_COUNT);
      break;
    case ParticleType::Fish:
      g_particleTextures->ensureSlots(TEX_FISH_BASE, 10);
      break;
    case ParticleType::Rain:
      g_particleTextures->ensureSlots(TEX_RAIN_BASE, 1);
      break;
    case ParticleType::SnowHail:
      g_particleTextures->ensureSlots(TEX_SNOWHAIL_BASE, 10); // 雪雹10变体
      break;
    case ParticleType::Lightning:
      g_particleTextures->ensureSlots(TEX_LIGHT_BASE, 10);
      break;
    case ParticleType::Fire:
      g_particleTextures->ensureSlots(TEX_FIRE_BASE, 10);
      break;
    case ParticleType::CloudMist:
      g_particleTextures->ensureSlots(TEX_CLOUDMIST_BASE, 10);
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
      // 异步请求perlin (防首次cache缺失卡3秒, 见applyTypeDefaults同款注释)
      g_particleTextures->requestPerlinNormalTexAsync();
      break;
    }
  }
  EmitterConfig e;
  e.type = (int)(ParticleType)selType;  // int存储(支持动态类型)
  e.shape = EmitterShape::Box;
  applyEmitterPose(s, e);
  // 创建路径显式带视角(applyEmitterPose已不写viewAngle) — rebuild/
  // 恢复默认/撤销重做的初值来源(鱼群默认0≠EmitterConfig默认0.5); 变体ev拷贝继承
  e.viewAngle = s.viewAngle;
  e.emitRate = std::max(s.paramEmitRate, 1.0f);
  e.maxParticles = std::max(s.particleCount, 1);
  // 方向: Fire/CloudMist/Smoke向上, Firework升空窄锥, 其余向下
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
        e.emitRate = std::min(e.emitRate, 30.0f);
        if (e.sizeOverride < 0.0f)
          e.sizeOverride = 300.0f;
        e.sizeOverride = std::clamp(e.sizeOverride, 0.0f, 1000.0f);
        if (e.lifeOverride <= 0.0f)
          e.lifeOverride = (t == 11) ? 6.0f : 7.0f;
        // 寿命钳制与UI滑条一致(0.3~30); 未设置→类型默认(云雾6/烟雾7)
        e.lifeOverride = std::clamp(e.lifeOverride, 0.3f, 30.0f);
        if (e.massOverride < -900.0f)
          e.massOverride = 0.0f; // 未设置(-999)→质量0缓升; 已设置值不改写
      } else if (t == 7) {
        e.maxParticles = std::min(e.maxParticles, 80);
        e.emitRate = std::min(e.emitRate, 30.0f);
        // 雨「大小/寿命」由 shader 物理约束兜底 (cs_emit clamp 4~16;
        // life=min(life,2.8)), 加载路径不重复钳制, 不改写持久化值
      } else if (t == 10) {
        // 火舌并发数与UI一致(1~5)
        e.maxParticles = std::clamp(e.maxParticles, 1, 5);
        // 发射率0~30统一范围 (支持<1小数发射率)
        e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f);
        // 尊重持久化大小值 — 不硬钳改写用户保存的paramSize
        // (火焰大小滑条0~160, 0=极小火舌合法值;
        //  负值=未设置→类型默认sizeBase=30, 上限与UI滑条一致)
        if (e.sizeOverride < 0.0f)
          e.sizeOverride = 30.0f;
        e.sizeOverride = std::clamp(e.sizeOverride, 0.0f, 160.0f);
        // 寿命 0.3~30; 30(顶格)=无限寿命, 由cs_emit写入1e5(≈27.7h),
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
        // 喷射方向 vfxE=角度0~360°(0=上,90=右,顺时针) → 发射初速方向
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
        e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f);
        e.massOverride = 0.0f;
        e.shape = EmitterShape::Box; // 全图, 位置无关
      } else if (t == 9) {
        e.maxParticles = std::min(std::max(e.maxParticles, 1), 6);
        e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f);
        // 闪电大小与UI滑条一致(2~480); 未设置(负)→类型默认100
        if (e.sizeOverride < 0.0f)
          e.sizeOverride = 100.0f;
        e.sizeOverride = std::clamp(e.sizeOverride, 0.0f, 480.0f);
        e.lifeOverride =
            std::min(e.lifeOverride > 0 ? e.lifeOverride : 0.50f, 0.85f);
        // 全图发射勿把域压成 6px 点; 仅固定点模式才收窄
        // 固定点+半径>0 → 域=半径圆盘, 不再收窄
        if (s.emitPositionMode == 4 &&
            std::clamp(s.emitRadius, 0.0f, 1.0f) <= 0.0f) {
          e.sizeX = std::min(e.sizeX, 6.0f);
          e.sizeY = std::min(e.sizeY, 6.0f);
        }
      } else {
        e.maxParticles = std::min(e.maxParticles, 64);
        e.emitRate = std::min(e.emitRate, 30.0f);
        e.sizeOverride = std::min(e.sizeOverride, 36.0f);
        e.lifeOverride = std::min(e.lifeOverride, 4.0f);
      }
    } else if (t == 8) {
      // 雪雹: 质量默认8, 速度滑条驱动终端下落;
      // 陨石变体(hv6-9)发射侧×2.7放大 + VS侧baseMul(雪1.15/冰0.29/陨0.50)二次缩放
      // → 上限放宽到120 保证大陨石/特写场景的体积感
      e.maxParticles = std::clamp(e.maxParticles, 1, 140);
      e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f);
      if (e.sizeOverride < 0.0f)
        e.sizeOverride = 10.0f;
      e.sizeOverride = std::clamp(e.sizeOverride, 0.0f, 120.0f);
      if (e.speedOverride <= 0.0f)
        e.speedOverride = 1600.0f;
      e.speedOverride = std::clamp(e.speedOverride, 500.0f, 3000.0f);
      if (e.massOverride < -900.0f)
        e.massOverride = 8.0f;
    } else if (t == 13) {
      // 烟花: 配额=并发壳数; 发射率滑条 0~30; 大小=爆星寿命系数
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
      // 爆星寿命与UI滑条一致(0.3~30); 未设置(<=0)→类型默认3.2
      if (e.lifeOverride <= 0.0f)
        e.lifeOverride = 3.2f;
      e.lifeOverride = std::clamp(e.lifeOverride, 0.3f, 30.0f);
    } else if (t == 5) {
      // 飞鸟: 飞行3D mesh粒子(同昆虫管线), 生命周期长, 尺寸中等
      // 兜底仅在未设置(<=0/-999)时给类型默认, 钳制范围与UI滑条一致
      e.maxParticles = std::clamp(e.maxParticles, 1, 300);
      e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f); // 0~30支持小数
      if (e.sizeOverride < 0.0f)
        e.sizeOverride = 18.0f; // 类型默认大小18
      e.sizeOverride = std::clamp(e.sizeOverride, 0.0f, 30.0f);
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
      // 尊重持久化参数值 — 兜底仅在未设置(<=0/-999)时给类型默认,
      // 钳制范围与UI滑条一致
      e.maxParticles = std::clamp(e.maxParticles, 1, 300);
      e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f); // 0~30支持小数
      if (e.sizeOverride < 0.0f)
        e.sizeOverride = 8.0f; // 默认大小8
      e.sizeOverride = std::clamp(e.sizeOverride, 0.0f, 30.0f);
      if (e.lifeOverride <= 0.0f)
        e.lifeOverride = 30.0f;
      e.lifeOverride = std::clamp(e.lifeOverride, 0.3f, 30.0f);
      if (e.massOverride < -900.0f)
        e.massOverride = 0.0f; // 未设置(-999)→漂浮; 已设置值(含用户自定义)不改写
      e.dirY = 0.0f;         // 水平飞行
      // textureIndex<0 保持随机模式: shader 按 extraParams.z=0 随机选择 0~9 变体
      // (曾在此强制 textureIndex=0 → 随机模式退化为"只有闪蝶1种")
    } else {
      // 其他粒子: 发射率 0~30 (统一范围, 支持小于1的小数发射率; t6鱼群
      // 保持下方专属分支放宽到800 — 不可并入此if否则吃掉鱼群上限)
      e.emitRate = std::clamp(e.emitRate, 0.0f, 30.0f);
      if (t == 0 || t == 1 || t == 2 || t == 3 || t == 4)
        e.sizeOverride = std::clamp(e.sizeOverride, 0.0f, 30.0f);
      // 鱼群(t6): 七种鱼跨小杂鱼~鲸鱼大型化(鲨340px/鲸380px), 上限与UI滑条一致放宽到800
      // 大小最小值0全类型生效 — 0=合法值(不可见), 未设置(<0)→类型默认
      else if (t == 6)
        e.sizeOverride = std::clamp(e.sizeOverride, 0.0f, 800.0f);
    }
  }
  {
    int st = selType;
    if (st == 15) {
      // 全图水波: 无需发射形状
    } else if (s.emitPositionMode == 4 &&
               std::clamp(s.emitRadius, 0.0f, 1.0f) > 0.0f) {
      // 固定位置+半径 — 保持 applyEmitterPose 已设置的 DiskXY 出生圆盘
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
  // 发射位置=全屏(5) → emitter加入FS系统(记录偏移ID);
  // 水波类(图片域效果)不路由(FS无意义); FS系统init失败回退主系统
  // (applyEmitterPose case5兜底=图域全屏盒)
  // (全屏光照置1在面板层处理: renderUI发射位置切到全屏时把光照强度滑条置1,
  //  经createCustomEmitter自然生效 — 面板可见可再调, 非静默覆盖)
  bool toFs = (s.emitPositionMode == 5 && g_particleSystemFS &&
               selType != (int)ParticleType::Ripple &&
               selType != (int)ParticleType::Splash);
  // 模型自选 — 模型分类=随机(paramTexIdx==0)+自选列表非全0:
  // 每非0变体独立emitter(textureIndex=变体, maxParticles=自选数量按类型
  // cap钳制, emitRate按数量占比分配 — 短寿命粒子稳态分布∝数量, 常驻型
  // 由maxParticles精确控量)。昆虫按变体INI经典色(per-variant, 与指定该
  // 变体的颜色语义一致)。变体域口径=registry variantDomainCount(与面板
  // 下拉框同源)。全0/无数据 → 落到下方原单emitter随机模式(零回归)。
  if (s.paramTexIdx == 0 && s.variantCountN > 0) {
    int dom = ParticleRegistry::instance().variantDomainCount(selType);
    // 自选槽但变体域未就绪(动态类型register_type复活早于
    // register_variant) — 不建随机单emitter(避免自选数据在场
    // 却按随机分布发射); 变体注册完成后补复活重建按自选多emitter。
    if (dom <= 0)
      return;
    int vcEff = (std::min)(s.variantCountN, dom);
    int total = 0;
    for (int i = 0; i < vcEff; i++)
      total += (std::max)(s.variantCounts[i], 0);
    if (total > 0) {
      const int cap = particleCountCapOf(selType);
      for (int v = 0; v < vcEff; v++) {
        int qty = (std::max)(s.variantCounts[v], 0);
        if (qty <= 0)
          continue;
        EmitterConfig ev = e; // 拷贝完整基础配置(pose/物理/vfx/类型硬钳定后)
        ev.textureIndex = v;
        ev.maxParticles = std::clamp(qty, 1, cap);
        ev.emitRate = e.emitRate * (float)qty / (float)total;
        // 昆虫per-variant强制色: INI colorEnabled=true → 变体经典色(未开
        // 自定义色时)/面板自定义色; 未启用 → 贴图色(hue=-1哨兵)
        if (selType == (int)ParticleType::Insect) {
          const auto &ic = InsectConfigManager::instance().get(v);
          if (ic.colorEnabled) {
            if (!s.useCustomColor) {
              ev.colorHue = ic.colorHue;
              ev.colorSaturation = ic.colorSat;
              ev.colorLightness = ic.colorLit;
            } // else: 保持e的面板自定义色(paramHue/Sat/Lit)
          } else {
            ev.colorHue = -1.0f;
            ev.colorSaturation = -1.0f;
            ev.colorLightness = -1.0f;
          }
        }
        if (toFs) {
          ev.emitPositionMode = 5; // FS路由发射器必须携带mode=5
          outIds.push_back(fsBiasId(g_particleSystemFS->addEmitter(ev)));
        } else {
          outIds.push_back(g_particleSystem->addEmitter(ev));
        }
      }
      return;
    }
  }
  if (toFs) {
    // FS路由发射器必须携带
    // emitPositionMode=5 — 面板路径applyEmitterPoseFS按em.emitPositionMode
    // 重算sizeX/Y/Z(全屏盒), 而本函数applyEmitterPose(case5)只写posX/Y/Z
    // 不写size → 若漏带mode=5则FS发射器sizeX/Y/Z=0 → 出生盒零尺寸 →
    // 粒子出生即被边界回收 = 不显示粒子。
    e.emitPositionMode = 5;
    outIds.push_back(fsBiasId(g_particleSystemFS->addEmitter(e)));
  } else
    outIds.push_back(g_particleSystem->addEmitter(e));
}

// 撤销/重做恢复粒子 — 严格以imageParticles持久化数据为基准重建:
// 1) 读取当前媒体的持久化粒子列表(可跑owner线程, 与applySettingsList同路由);
// 2) applySettingsList重建全部slot发射器(pendingKillAll清屏→按恢复列表重发射);
// 3) 面板成员采纳持久化值(不回写面板实时值 — 与rebuildAllEmitters的关键差异:
//    恢复语义=面板跟随持久化数据, 而非持久化数据跟随面板)。
void ParticleUI::restoreFromPersisted() {
  extern OverlayState g_overlay;
  extern std::recursive_mutex g_imgPartMtx;
  std::vector<ParticleSettings> vec;
  {
    std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
    auto it = g_overlay.imageParticles.find(g_overlay.currentImage);
    if (it != g_overlay.imageParticles.end())
      vec = it->second;
  }
  int savedSlot = currentSlot_;
  applySettingsList(vec); // 空列表 → clearAllSlotEmitters(含pendingKillAll)+清面板状态
  if (!vec.empty()) {
    if (savedSlot < 0 || savedSlot >= (int)vec.size())
      savedSlot = 0;
    currentSlot_ = savedSlot;
    setMembersFromSettings(vec[savedSlot]);
    currentPreset_ = (vec[savedSlot].preset >= (int)PresetEffect::CustomPresetBase)
                         ? vec[savedSlot].preset
                         : -1;
    active_ = vec[savedSlot].active;
    if (savedSlot < (int)slotEmitterGroups_.size())
      emitterIds_ = slotEmitterGroups_[savedSlot];
    else
      emitterIds_.clear();
  } else {
    currentSlot_ = 0;
    currentPreset_ = -1;
    active_ = false;
    emitterIds_.clear();
  }
}

void ParticleUI::applySettings(const ParticleSettings &s) {
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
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
    pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场
    syncCurrentSlotEmitters();
  } else if (s.active) {
    // 单粒子类型模式 (preset=-1, 旧内置预设0~8降级为-1)
    currentPreset_ = -1;
    clearEmitters();
    pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场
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
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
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
  pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场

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

// 水波自动补槽settings直构 —
// 值域与面板 applyTypeDefaults(Ripple,true)+getSettings() 完全等价, 但
// 零面板成员触碰(ensure每帧路径防槽位竞态专用):
//   count=1 rate=12 emitMode=0(全图) lightDirStr=0.18(→DX水波高光);
//   Ripple TypeParams(风0/size95/life1.15/speed0) mass=0; vfx(0.30,0.50,0.30)
//   vfxD=0.6 vfxE=0.8 vfxF=0.6; 经典色(200,0.20,0.52); aniso关(天蓝,0.4)
//   normalMap关; 其余字段取 ParticleSettings NSDMI 默认(与applyTypeDefaults
//   全量重置后的值一致: 风3/向300°/湍流1/视角0.5/光照roll90·pitch0)。
static ParticleSettings makeRippleAutoSlotSettings() {
  ParticleSettings s{};
  constexpr ParticleType T = ParticleType::Ripple;
  const TypeParams tp = getDefaultParams(T);
  s.active = true;
  s.preset = -1;
  s.particleCount = 1;
  s.windStrength = 3.0f;
  s.windDirection = 300.0f;
  s.turbulence = 1.0f;
  s.scope = 1; // ImageArea
  s.selectedType = (int)T;
  s.paramWindFactor = tp.windFactor;
  s.paramSize = tp.sizeBase;
  s.paramLife = tp.lifeBase;
  s.paramEmitRate = 12.0f;
  s.paramSpeed = tp.speedBase;
  s.paramBounce = (tp.bounceFactor > 0.01f) ? tp.bounceFactor : 0.3f;
  s.paramMass = getDefaultMass(T);
  s.pixelCollision = getDefaultPixelCollision(T);
  s.breezeScale = getDefaultBreeze(T);
  s.airwaveScale = getDefaultAirwave(T);
  s.emitPositionMode = 0;
  getParticleClassicColor(T, s.paramHue, s.paramSaturation, s.paramLightness);
  getDefaultVfx(T, s.vfxA, s.vfxB, s.vfxC);
  s.vfxD = getDefaultVfxD(T);
  s.vfxE = getDefaultVfxE(T);
  s.vfxF = getDefaultVfxF(T);
  s.viewAngle = 0.5f;
  s.anisoStrength = 0.4f;
  s.normalMapEnabled = false; // applyAnisoDefaults: Ripple不在法线贴图开列表
  s.normalStrength = 0.3f;
  s.lightDirStr = 0.18f; // 水波默认光照强度
  return s;
}

void ParticleUI::ensureWaterRippleParticle() {
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { ensureWaterRippleParticle(); });
  if (!g_particleSystem)
    return;

  // 已有激活水波发射器则跳过
  for (int i = 0; i < g_particleSystem->getEmitterCount(); i++) {
    const auto &e = g_particleSystem->getEmitter(i);
    if (e.emitRate <= 0.0f)
      continue;
    if (e.type == (int)ParticleType::Ripple || e.type == (int)ParticleType::Splash)
      return;
  }

  extern OverlayState g_overlay;
  extern std::recursive_mutex g_imgPartMtx;   // 写imageParticles(可跑GL线程)
  std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
  const std::string &path = g_overlay.currentImage;
  if (path.empty())
    return;

  // 零面板成员触碰 — 不能经
  // applyTypeDefaults(Ripple,true) 改写全部共享面板成员(selectedType_/active_/
  // vfx*…), 其尾部 rebuildCurrentSlotEmitter() 按水波默认重建用户当前槽
  // (动态注册类型如type17)=场景槽位被吃, 且 pendingKillAll 每帧清屏; 再叠加
  // setMembersFromSettings/backup恢复 与面板渲染竞态。改为
  // makeRippleAutoSlotSettings() 直构 + createCustomEmitter 直调(仅读传入s,
  // 面板无关); setupEnvironment 保留(只写env边界+scope尺寸, 零成员触碰,
  // 保证启动早期调用时scopeW_/scopeH_有效); 全程面板状态不变。
  auto &vec = g_overlay.imageParticles[path];
  // 写回当前编辑槽, 避免自动补槽覆盖未保存修改 (面板成员未触碰 ⇒ 安全)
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

  ParticleSettings ripple = makeRippleAutoSlotSettings();
  if (rippleIdx >= 0) {
    ripple = vec[rippleIdx];
    ripple.active = true;
    if (ripple.paramEmitRate < 1.0f)
      ripple.paramEmitRate = 12.0f;
    vec[rippleIdx] = ripple;
  } else {
    vec.push_back(ripple);
    rippleIdx = (int)vec.size() - 1;
  }

  if (rippleIdx >= (int)slotEmitterGroups_.size())
    slotEmitterGroups_.resize(rippleIdx + 1);

  for (int id : slotEmitterGroups_[rippleIdx])
    g_particleSystem->removeEmitter(id);
  slotEmitterGroups_[rippleIdx].clear();

  setupEnvironment();
  createCustomEmitter(ripple, slotEmitterGroups_[rippleIdx]);

  // 当前槽恰为水波: 仅同步激活态与发射器id (面板成员本就归属该槽, 不改写)
  if (currentSlot_ == rippleIdx) {
    active_ = true;
    emitterIds_ = slotEmitterGroups_[rippleIdx];
  }

  lastAppliedSettings_ = vec;
}

void ParticleUI::clearWaterRippleParticles() {
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { clearWaterRippleParticles(); });
  if (!g_particleSystem)
    return;

  extern OverlayState g_overlay;
  const std::string &path = g_overlay.currentImage;
  if (path.empty())
    return;

  // 读+删imageParticles(主线程面板/曲线清除路径) → 互斥
  std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
  auto it = g_overlay.imageParticles.find(path);
  if (it == g_overlay.imageParticles.end() || it->second.empty()) {
    // 仍清掉可能残留的水波发射器
    bool anyRippleEm = false;
    for (int i = 0; i < g_particleSystem->getEmitterCount(); i++) {
      const auto &e = g_particleSystem->getEmitter(i);
      if (e.type == (int)ParticleType::Ripple || e.type == (int)ParticleType::Splash) {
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
    pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场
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
  // 拷贝在调用线程完成(指针生命周期), pending成员的写入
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

  // worker模式消费主线程快照(currentSource字符串/plugins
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
  // (hasMainEmitters含RPC/扩展直加主系统的发射器 — 不经面板slot组)
  bool anyEmitters = hasMainEmitters();
  if (!anyEmitters || !g_particleSystem)
    return false;

  glViewport(0, 0, w, h);
  glClearColor(0, 0, 0, 0);
  // 帧首连深度一起清 — interop FBO已挂D24附件,
  // 消除跨帧stale深度(上帧鱼/纸片位置≠本帧, LEQUAL对旧深度失败→片元残迹丢失);
  // 粒子每帧全量重画, 清深度零副作用。
  // ⚠ GL规范: DepthMask(FALSE)时glClear(DEPTH)是NO-OP — 上一帧
  // renderParticles收尾停在FALSE, 此处必须先置TRUE。
  {
    typedef void (*GLDepthMaskProc)(int);
    static GLDepthMaskProc pDepthMask = (GLDepthMaskProc)glfwGetProcAddress("glDepthMask");
    if (pDepthMask) pDepthMask(GL_TRUE);
  }
  glClear(GL_COLOR_BUFFER_BIT | 0x00000100 /*GL_DEPTH_BUFFER_BIT*/);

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
  // 首帧卡死定位 — sync/updateAndRender 分段计时(前5帧)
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
                                float dt, unsigned char *fishBuffer) {
  if (!g_particleSystem || !pixelBuffer)
    return false;

  // hasMainEmitters含RPC/扩展直加主系统的发射器(不经面板slot组) —
  // 与updateAndRender/renderToBoundFBO同源, 否则worker模式PBO路径
  // 恒早退(rendered=0=粒子死区)
  bool anyEmitters = hasMainEmitters();

  // 0发射器早退前仍要泵异步贴图上传(set_pixels/m2p的pending队列只由
  // GL线程flush消费) — 否则"资源就绪前无发射器"场景槽永不上传, 扩展
  // 注册链死锁(#2070)。空队列零开销; 与updateAndRender内每帧泵同源。
  if (g_particleTextures)
    g_particleTextures->flushPendingUploads();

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

  static unsigned int s_fbo = 0, s_fboTex = 0, s_fboDepthRb = 0; // 深度附件
  static unsigned int s_fboTex2 = 0;   // 水下层附件 (#9888 MRT color1)
  static int s_fboW = 0, s_fboH = 0;

  // 尺寸变化时重建FBO
  if (s_fboW != w || s_fboH != h) {
    if (s_fboTex) {
      glDeleteTextures(1, &s_fboTex);
      s_fboTex = 0;
    }
    if (s_fboTex2) {
      glDeleteTextures(1, &s_fboTex2);
      s_fboTex2 = 0;
    }
    if (s_fboDepthRb) { // 旧深度附件
      typedef void (*GLDeleteRenderbuffersProc)(int, const unsigned int *);
      static GLDeleteRenderbuffersProc pDelRb = (GLDeleteRenderbuffersProc)glfwGetProcAddress("glDeleteRenderbuffers");
      if (pDelRb) {
        pDelRb(1, &s_fboDepthRb);
        s_fboDepthRb = 0;
      }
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
    // 水下层 color1 (#9888 MRT): FS 按 vUnder 分写, 非海洋帧恒0
    glGenTextures(1, &s_fboTex2);
    glBindTexture(GL_TEXTURE_2D, s_fboTex2);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x8058, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    pBindFBO(GL_FRAMEBUFFER, s_fbo);
    pFBOTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_fboTex,
                0);
#ifndef GL_COLOR_ATTACHMENT1
#define GL_COLOR_ATTACHMENT1 0x8CE1
#endif
    pFBOTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, s_fboTex2,
                0);
    // MRT draw buffers: 两附件都启用 (FS未写color1的类型=该层无贡献=恒水上)
    {
      typedef void (*PFN_DRAWBUFFERS)(int, const unsigned int*);
      static PFN_DRAWBUFFERS pDrawBufs =
          (PFN_DRAWBUFFERS)glfwGetProcAddress("glDrawBuffers");
      if (pDrawBufs) {
        const unsigned int bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        pDrawBufs(2, bufs);
      }
    }
    // PBO回读FBO挂24bit深度附件(纯GL侧资源) —
    // 使鱼/纸片真深度通道在本路径真实生效(无深度附件则深度语义全no-op)
    {
      typedef void (*GLGenRenderbuffersProc)(int, unsigned int *);
      typedef void (*GLBindRenderbufferProc)(unsigned int, unsigned int);
      typedef void (*GLRenderbufferStorageProc)(unsigned int, unsigned int,
                                                int, int);
      typedef void (*GLFramebufferRenderbufferProc)(unsigned int, unsigned int,
                                                    unsigned int, unsigned int);
      static GLGenRenderbuffersProc pGenRb = (GLGenRenderbuffersProc)glfwGetProcAddress("glGenRenderbuffers");
      static GLBindRenderbufferProc pBindRb = (GLBindRenderbufferProc)glfwGetProcAddress("glBindRenderbuffer");
      static GLRenderbufferStorageProc pRbStorage = (GLRenderbufferStorageProc)glfwGetProcAddress("glRenderbufferStorage");
      static GLFramebufferRenderbufferProc pFboRb = (GLFramebufferRenderbufferProc)glfwGetProcAddress("glFramebufferRenderbuffer");
      if (pGenRb && pBindRb && pRbStorage && pFboRb) {
        pGenRb(1, &s_fboDepthRb);
        pBindRb(0x8D41 /*GL_RENDERBUFFER*/, s_fboDepthRb);
        pRbStorage(0x8D41 /*GL_RENDERBUFFER*/, 0x81A6 /*GL_DEPTH_COMPONENT24*/, w, h);
        pBindRb(0x8D41 /*GL_RENDERBUFFER*/, 0);
        pFboRb(GL_FRAMEBUFFER, 0x8D00 /*GL_DEPTH_ATTACHMENT*/, 0x8D41 /*GL_RENDERBUFFER*/, s_fboDepthRb);
      }
    }
    pBindFBO(GL_FRAMEBUFFER, 0);
    s_fboW = w;
    s_fboH = h;
  }

  pBindFBO(GL_FRAMEBUFFER, s_fbo);
  glViewport(0, 0, w, h);
  glClearColor(0, 0, 0, 0);
  // 帧首清深度(附件已挂) — 消除跨帧stale深度毒害
  // ⚠ DepthMask(FALSE)时clear(DEPTH)是NO-OP — 先置TRUE
  {
    typedef void (*GLDepthMaskProc)(int);
    static GLDepthMaskProc pDepthMask = (GLDepthMaskProc)glfwGetProcAddress("glDepthMask");
    if (pDepthMask) pDepthMask(GL_TRUE);
  }
  glClear(GL_COLOR_BUFFER_BIT | 0x00000100 /*GL_DEPTH_BUFFER_BIT*/);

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
      // 首帧同步回读本帧(一次~7ms) —
      // 若memset透明帧 → 首个消费帧是空纹理, 真鱼像素要等frame#2
      // (若phys JIT先跑则+2.1s) — 出图与鱼相差数秒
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

  // ── 水下层回读 (#9888 MRT): attachment1 → fishBuffer, 独立PBO双缓冲
  //    (与主层同款时序: 读上一帧内容, 1帧滞后与主层一致) ──
  if (fishBuffer) {
    if (pMapRange && pUnmapBuf) {
      static unsigned int s_fpbo[2] = {0, 0};
      static int s_fpboIdx = 0, s_fpboReady = 0;
      static long long s_fpboSize = 0;
      if (s_fpboSize != (long long)frameSize) {
        for (int i = 0; i < 2; i++) {
          if (s_fpbo[i]) {
            glDeleteBuffers(1, &s_fpbo[i]);
            s_fpbo[i] = 0;
          }
          glGenBuffers(1, &s_fpbo[i]);
          glBindBuffer(GL_PIXEL_PACK_BUFFER, s_fpbo[i]);
          glBufferData(GL_PIXEL_PACK_BUFFER, frameSize, nullptr, GL_STREAM_READ);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        s_fpboSize = (long long)frameSize;
        s_fpboReady = 0;
      }
      typedef void (*PFN_READBUFFER)(unsigned int);
      static PFN_READBUFFER pReadBuf =
          (PFN_READBUFFER)glfwGetProcAddress("glReadBuffer");
      if (pReadBuf) {
        pReadBuf(GL_COLOR_ATTACHMENT1);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, s_fpbo[s_fpboIdx]);
        glReadPixels(0, 0, w, h, 0x1908, GL_UNSIGNED_BYTE, nullptr);
        if (s_fpboReady > 0) {
          int prev = 1 - s_fpboIdx;
          glBindBuffer(GL_PIXEL_PACK_BUFFER, s_fpbo[prev]);
          void *fptr = pMapRange(GL_PIXEL_PACK_BUFFER, 0,
                                 (long long)frameSize, GL_MAP_READ_BIT);
          if (fptr) {
            memcpy(fishBuffer, fptr, frameSize);
            pUnmapBuf(GL_PIXEL_PACK_BUFFER);
          } else {
            memset(fishBuffer, 0, frameSize);
          }
        } else {
          glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
          glReadPixels(0, 0, w, h, 0x1908, GL_UNSIGNED_BYTE, fishBuffer);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        s_fpboIdx = 1 - s_fpboIdx;
        s_fpboReady++;
        pReadBuf(GL_COLOR_ATTACHMENT0);   // 恢复主层读源
      } else {
        memset(fishBuffer, 0, frameSize);
      }
    } else {
      // 无 mapRange 回退路径: 水下层置空 (退化为全水上)
      memset(fishBuffer, 0, frameSize);
    }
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
  // 帧首清深度(ensureFBO已挂D24附件) — 消除跨帧stale深度
  // ⚠ DepthMask(FALSE)时clear(DEPTH)是NO-OP — 先置TRUE
  {
    typedef void (*GLDepthMaskProc)(int);
    static GLDepthMaskProc pDepthMask = (GLDepthMaskProc)glfwGetProcAddress("glDepthMask");
    if (pDepthMask) pDepthMask(GL_TRUE);
  }
  glClear(GL_COLOR_BUFFER_BIT | 0x00000100 /*GL_DEPTH_BUFFER_BIT*/);
  setCollisionFBO((uint32_t)(uintptr_t)g_fbo, g_fboW, g_fboH);
  updateAndRender(dt);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(0, 0, g_fboW, g_fboH, 0x80E1, GL_UNSIGNED_BYTE, pixelBuffer);
  myGlBindFramebuffer(GL_FRAMEBUFFER, 0);
  return true;
#endif
}

// 是否存在全屏slot的emitter — 帧驱动/区域/叠加门控用。
// 只读slotEmitterGroups_(owner线程写/主线程读, 标量宽松一致可接受)
bool ParticleUI::hasFsEmitters() const {
  // FS系统直接注册的发射器(lua RPC emitters.add路径, 不经面板slot组管理)
  // 同样触发FS整帧 — 否则RPC发射器存在但renderFsToPixels恒早退(update永不
  // 跑=粒子永不出生)。墓碑槽(type=Count)不算活跃。
  if (g_particleSystemFS && g_particleSystemFS->hasActiveEmitters())
    return true;
  for (const auto &g : slotEmitterGroups_) {
    for (int id : g)
      if (fsIsFsId(id))
        return true;
  }
  return false;
}

bool ParticleUI::hasMainEmitters() const {
  // 主系统RPC直加发射器(lua扩展/脚本, 不经面板slot组)同样计入 —
  // 与hasFsEmitters对称。面板slot组含当前编辑slot(emitterIds_)。
  if (g_particleSystem && g_particleSystem->hasActiveEmitters())
    return true;
  // Lua出生类型/存量活粒子在场也需渲染pass(spawn_batch类型无发射器,
  // 仅按emitter门控会"粒子在而不显示")
  if (g_particleSystem && g_particleSystem->hasRenderableParticles())
    return true;
  if (!emitterIds_.empty())
    return true;
  for (const auto &g : slotEmitterGroups_) {
    if (!g.empty())
      return true;
  }
  return false;
}

// 清面板slot组记录 (RPC emitters.clear消费, owner线程调用) — 发射器本体由
// 调用方另行清理; 此处只斩断syncAllEmitterTransforms的每帧重建链(按slot组+
// 面板默认参数rebuild, 与外部RPC管理的发射器体系冲突)
void ParticleUI::clearPanelSlotGroups() {
  for (auto &g : slotEmitterGroups_)
    g.clear();
  emitterIds_.clear();
}

// 全屏粒子系统整帧 — 独立全屏RT渲染FS slot的粒子并回读。
// 架构: 与主系统完全隔离的第二次渲染目标; 回读像素=预乘RGBA
// (GL混合GL_ONE/INV_SRC_ALPHA已预乘) 由主线程consume上传D3D流式纹理并经
// DComp合成交换链GPU呈现(dx11FsOverlayPresent, RT=窗口1:1零拉伸) — 不占主
// swapchain、不进窗口区域 → FS粒子像素永不拦截鼠标(SetWindowRgn在DComp窗口
// 同时裁剪渲染+命中, 区域方案无法"可见且穿透", 区域方案会闪烁+拦截)。
// 世界=整屏(原点=屏心), 永不设水面/地面mask → 全屏鱼群
// 不受水面mask约束(无mask=全域洄游)。
// 调用: GL owner线程(runParticleGLCore), 与图片RT渲染同帧先后无关。
bool ParticleUI::renderFsToPixels(unsigned char *pixelBuffer, int w, int h,
                                  float dt, int winW, int winH) {
#ifdef FCC_USE_DX11
  if (!g_particleSystemFS || !pixelBuffer || w <= 0 || h <= 0)
    return false;
  // 首次调用分段计时(一次性) — 定位首帧哑帧耗时构成
  static bool s_fsTimed = false;
  const bool fsTimed = !s_fsTimed;
  auto fsT0 = platformGetTime();
  auto fsTag = [&](const char* tag) {
    if (fsTimed)
      dbgPrint("[fsT] %s %.0fms (%dx%d win %dx%d)\n", tag,
               (platformGetTime() - fsT0) * 1000.0, w, h, winW, winH);
  };

  // ==== FS回读PBO双缓冲流水线状态 (函数级static,
  // 早退路径与时间间隔检测都需重置) ====
  // PBO ping-pong 读的是"上一次调用"的内容; 跨会话间隔(发射位置切走/面板
  // 关闭/视频播放期间本函数不被调用或早退)后 PBO 里残留**上一会话最后一帧**
  // (满屏旧粒子) → 重新启用全屏粒子时首帧把它 memcpy 上屏 = "闪现上次全屏
  // 粒子"。重置 s_fsPboReady=0 → 首帧走同步回读当前真实内容(下方既有分支)。
  static unsigned int s_fsPbo[2] = {0, 0};
  static int s_fsPboIdx = 0;
  static int s_fsPboReady = 0;
  static long long s_fsPboSize = 0;
  static double s_fsLastRenderT = -1e9;
  if (platformGetTime() - s_fsLastRenderT > 0.5) // 距上次实际渲染>0.5s → PBO内容必陈旧
    s_fsPboReady = 0;

  bool anyEmitters = hasFsEmitters();
  // 即使无发射器, pendingKillAllFs_仍需消费(GPU清零旧粒子)
  if (pendingKillAllFs_) {
    g_particleSystemFS->killAllParticles();
    pendingKillAllFs_ = false;
    // 内容不连续 — 全场清空后PBO双缓冲里残留的上一帧
    // 旧粒子画面(满屏)无效, 不重置则下一帧呈现的仍是它 = "闪现上次全屏粒子"
    // (连续渲染时无时间间隔, 间隔检测覆盖不到, 必须在清场点显式失效)
    s_fsPboReady = 0;
  }
  if (fsPboInvalidate_) {
    // slot删除路径killEmitterParticles(rawFs)同理 — 存量粒子被定向
    // 清除后, 上一帧画面(含被删slot的粒子)不再代表当前状态
    fsPboInvalidate_ = false;
    s_fsPboReady = 0;
  }
  if (!anyEmitters) {
    s_fsPboReady = 0; // 会话结束, PBO流水线重置(下次激活首帧同步回读)
    return false;
  }
  s_fsLastRenderT = platformGetTime();

  // FBO函数 (与renderToPixels同款加载方式)
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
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

  // 独立静态FBO (RGBA8颜色+D24深度, 鱼/纸片真深度通道同renderToPixels)
  static unsigned int s_fsFbo = 0, s_fsFboTex = 0, s_fsFboDepthRb = 0;
  static int s_fsFboW = 0, s_fsFboH = 0;
  if (s_fsFboW != w || s_fsFboH != h) {
    if (s_fsFboTex) {
      glDeleteTextures(1, &s_fsFboTex);
      s_fsFboTex = 0;
    }
    if (s_fsFboDepthRb) {
      typedef void (*GLDeleteRenderbuffersProc)(int, const unsigned int *);
      static GLDeleteRenderbuffersProc pDelRb =
          (GLDeleteRenderbuffersProc)glfwGetProcAddress("glDeleteRenderbuffers");
      if (pDelRb) {
        pDelRb(1, &s_fsFboDepthRb);
        s_fsFboDepthRb = 0;
      }
    }
    if (s_fsFbo && pDelFBO) {
      pDelFBO(1, &s_fsFbo);
      s_fsFbo = 0;
    }
  }
  if (!s_fsFbo) {
    pGenFBO(1, &s_fsFbo);
    glGenTextures(1, &s_fsFboTex);
    glBindTexture(GL_TEXTURE_2D, s_fsFboTex);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x8058, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 nullptr); // GL_RGBA8
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    pBindFBO(GL_FRAMEBUFFER, s_fsFbo);
    pFBOTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_fsFboTex,
                0);
    {
      typedef void (*GLGenRenderbuffersProc)(int, unsigned int *);
      typedef void (*GLBindRenderbufferProc)(unsigned int, unsigned int);
      typedef void (*GLRenderbufferStorageProc)(unsigned int, unsigned int,
                                                int, int);
      typedef void (*GLFramebufferRenderbufferProc)(unsigned int, unsigned int,
                                                    unsigned int, unsigned int);
      static GLGenRenderbuffersProc pGenRb =
          (GLGenRenderbuffersProc)glfwGetProcAddress("glGenRenderbuffers");
      static GLBindRenderbufferProc pBindRb =
          (GLBindRenderbufferProc)glfwGetProcAddress("glBindRenderbuffer");
      static GLRenderbufferStorageProc pRbStorage =
          (GLRenderbufferStorageProc)glfwGetProcAddress("glRenderbufferStorage");
      static GLFramebufferRenderbufferProc pFboRb =
          (GLFramebufferRenderbufferProc)glfwGetProcAddress("glFramebufferRenderbuffer");
      if (pGenRb && pBindRb && pRbStorage && pFboRb) {
        pGenRb(1, &s_fsFboDepthRb);
        pBindRb(0x8D41 /*GL_RENDERBUFFER*/, s_fsFboDepthRb);
        pRbStorage(0x8D41, 0x81A6 /*GL_DEPTH_COMPONENT24*/, w, h);
        pBindRb(0x8D41, 0);
        pFboRb(GL_FRAMEBUFFER, 0x8D00 /*GL_DEPTH_ATTACHMENT*/, 0x8D41,
               s_fsFboDepthRb);
      }
    }
    pBindFBO(GL_FRAMEBUFFER, 0);
    s_fsFboW = w;
    s_fsFboH = h;
  }

  pBindFBO(GL_FRAMEBUFFER, s_fsFbo);
  glViewport(0, 0, w, h);
  glClearColor(0, 0, 0, 0);
  {
    typedef void (*GLDepthMaskProc)(int);
    static GLDepthMaskProc pDepthMask =
        (GLDepthMaskProc)glfwGetProcAddress("glDepthMask");
    if (pDepthMask) pDepthMask(GL_TRUE);
  }
  glClear(GL_COLOR_BUFFER_BIT | 0x00000100 /*GL_DEPTH_BUFFER_BIT*/);

  // 世界/RT尺寸语义与主系统同构: setScreenSize=RT(渲染),
  // setWorldScreenSize=显示空间(=窗口) — 透视(focalLen)/uCollision等
  // 世界语义不受降采样影响。fsWorldK_=显示→RT坐标比例: CS物理域=RT px
  // (vs_particle ndc=pos/(uScreenSize*0.5), 与主系统同款), 发射盒/边界/
  // 鼠标world必须×k, 否则RT<显示(4K降采样k=0.5)时全为2× → 交互位置偏离
  // 屏幕边缘外+发射盒越视口=粒子在屏幕边缘消失/重现(闪烁)。
  g_particleSystemFS->setScreenSize(w, h);
  g_particleSystemFS->setWorldScreenSize(winW, winH);
  fsScopeW_ = (float)winW;
  fsScopeH_ = (float)winH;
  fsWorldK_ = (winW > 0) ? (float)w / (float)winW : 1.0f;
  const float k = fsWorldK_;

  // 每帧重算FS slot发射器位姿 (面板实时值同步, 同syncAllEmitterTransforms)
  syncFsEmitterTransforms();

  // FS env: 独立实例, 边界=整屏±margin(×k换算到RT域); 永不设mask(水面/地面/天空全无)
  {
    Environment &env = g_particleSystemFS->getEnvironment();
    float margX = (float)winW * 0.15f * k;
    float margY = (float)winH * 0.15f * k;
    env.boundMinX = -(float)winW * 0.5f * k - margX;
    env.boundMaxX = (float)winW * 0.5f * k + margX;
    env.boundMinY = -(float)winH * 0.5f * k - margY;
    env.boundMaxY = (float)winH * 0.5f * k + margY;
    env.boundMinZ = -800.0f;
    env.boundMaxZ = 800.0f;
    env.groundY = -(float)winH * 0.5f * k;
    env.viewScale = 1.0f;
    env.viewPivotX = 0.0f;
    env.viewPivotY = 0.0f;
    env.viewDeltaX = 0.0f;
    env.viewDeltaY = 0.0f;
    env.windBaseX = 0.0f;
    env.windBaseY = 0.0f;
    env.windBaseZ = 0.0f;
    env.windTurbulence = 0.0f;
    env.windScale = 0.1f;
    env.windTimeScale = 0.3f;
    // 外部风(微风/声浪)同源 (面板风已per-emitter, 全局env风恒0)
    // 风力=加速度(px/s²) → 与位置同域×k, 保证轨迹视觉速度不随降采样翻倍
    float bx = getBreezeForceX() * k, by = getBreezeForceY() * k;
    float ax = (getDirectWindForceX() + getClothWindForceX()) * k;
    float ay = (getDirectWindForceY() + getClothWindForceY()) * k;
    env.breezeWindX = bx;
    env.breezeWindY = -by;
    env.airwaveWindX = ax;
    env.airwaveWindY = -ay;

    // 鼠标交互 (与updateAndRender同逻辑, 状态独立fsMouse_防双实例互串):
    // 世界=RT域原点屏心 → 屏幕坐标减屏心后×k (Y翻转向正);
    // mouseInside保持显示域判定(屏幕内外语义, 与比例无关)
    const auto &msmp = mousesample::get();
    float mx = msmp.valid ? msmp.smX : (float)g_viewer.lastMouseX;
    float my = msmp.valid ? msmp.smY : (float)g_viewer.lastMouseY;
    // FS层翻转轴=图像显示中心(dx11FsOverlayPresent同轴, 非窗口
    // 中心) — 鼠标X同轴镜像后交互贴合光标; 镜像后越出[0,winW]即视觉死区
    // (该侧FS层本就无镜像内容), inside=false语义正确
    const bool flipMouse = mouseFlipActive();
    float axisScreenX = mouseFlipAxisX();
    if (flipMouse)
      mx = 2.0f * axisScreenX - mx;
    env.mouseWorldX = (mx - (float)winW * 0.5f) * k;
    env.mouseWorldY = ((float)winH * 0.5f - my) * k;
    env.mouseInside =
        (mx >= 0.0f && mx <= (float)winW && my >= 0.0f && my <= (float)winH);
    // 调试覆盖的世界域镜像轴 = (图像中心−窗口中心)×k
    env.mouseFlipH = flipMouse;
    env.mouseFlipAxisWorldX = (axisScreenX - (float)winW * 0.5f) * k;
    float effectiveAttract = env.mouseInside ? mouseAttract_ : 0.0f;
    bool lmbDown =
        env.mouseInside &&
        (msmp.valid ? msmp.leftDown
                    : ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0));
    bool inCooldown = fsMouse_.cooldown > 0.0f;
    if (inCooldown)
      fsMouse_.cooldown -= dt;
    if (mouseAttract_ > 0.0f) {
      if (lmbDown && !fsMouse_.lmbWasDown) {
        env.scatterImpulse = std::max(env.scatterImpulse, 0.5f);
        fsMouse_.cooldown = 10.0f;
        inCooldown = true;
      }
      if (inCooldown)
        effectiveAttract = 0.0f;
      fsMouse_.holdTime = 0.0f;
    } else {
      if (lmbDown && !inCooldown) {
        fsMouse_.holdTime += dt;
        if (fsMouse_.holdTime > 0.3f)
          effectiveAttract =
              std::min(fsMouse_.holdTime - 0.3f, 1.0f) * 0.8f;
      } else {
        fsMouse_.holdTime = 0.0f;
      }
    }
    env.attractStrength = effectiveAttract;
    env.mouseAttractBase = fabsf(mouseAttract_);
    // FS全屏粒子鼠标吸引/驱离影响半径×2 — 影响半径公式
    // ∝uBounds宽(=窗口宽×1.3), 非全屏图片粒子的域=图片AABB(用户常放大图片,
    // AABB≫窗口) → 同滑条下全屏半径体感太小 (CS端influenceR/鱼群锚点RAnc消费)
    env.mouseRadiusScale = 2.0f;
    fsMouse_.lmbWasDown = lmbDown;
  }

  // 纹理图集/perlin (GL全局资源, 每帧重绑)
  if (g_particleTextures) {
    // set_pixels/setSlotPixelsAsync的像素经本泵上GPU(异步队列拾取); 上传泵
    // 只挂主系统渲染管线 — 仅FS发射器活跃(主系统渲染早退)时像素永不上传
    g_particleTextures->flushPendingUploads();
    fsTag("flush-uploads");
    g_particleSystemFS->setPerlinNormalTex(
        g_particleTextures->getPerlinNormalTex());
  }

  // 无场景折射源 (FS粒子不采图片像素; 碰撞纹理不设)
  g_particleSystemFS->setCollisionTexture(0);
  g_particleSystemFS->setSceneUVMode(0);
  g_particleSystemFS->setHasSceneBg(false);

  g_particleSystemFS->update(dt);
  fsTag("fs-update");
  if (g_particleTextures)
    g_particleSystemFS->render(g_particleTextures->getTextureHandle());
  fsTag("fs-render");

  // 无emitter内容时跳过回读 (省整屏GPU→CPU传输)
  if (g_particleSystemFS->getEmitterCount() <= 0) {
    pBindFBO(GL_FRAMEBUFFER, 0);
    s_fsPboReady = 0; // 无内容帧, PBO流水线重置(防下次激活闪现旧帧)
    return false;
  }
  fsTag("emitter-count");

  // PBO双缓冲回读 (与renderToPixels同款: 1帧延迟换零stall)
#ifndef GL_PIXEL_PACK_BUFFER
#define GL_PIXEL_PACK_BUFFER 0x88EB
#endif
#ifndef GL_STREAM_READ
#define GL_STREAM_READ 0x88E5
#endif
#ifndef GL_READ_ONLY_ARB
#define GL_READ_ONLY_ARB 0x88BA
#endif
#ifndef GL_MAP_READ_BIT
#define GL_MAP_READ_BIT 0x0001
#endif
  typedef void *(*PFN_MAPBUFFER_PBO2)(unsigned int, unsigned int);
  typedef bool (*PFN_UNMAPBUFFER_PBO2)(unsigned int);
  typedef void *(*PFN_MAPBUFFERRANGE_PBO2)(unsigned int, long long, long long,
                                           unsigned int);
  static PFN_MAPBUFFER_PBO2 pMapBuf2 =
      (PFN_MAPBUFFER_PBO2)glfwGetProcAddress("glMapBuffer");
  fsTag("proc-glMapBuffer");
  static PFN_UNMAPBUFFER_PBO2 pUnmapBuf2 =
      (PFN_UNMAPBUFFER_PBO2)glfwGetProcAddress("glUnmapBuffer");
  fsTag("proc-glUnmapBuffer");
  static PFN_MAPBUFFERRANGE_PBO2 pMapRange2 =
      (PFN_MAPBUFFERRANGE_PBO2)glfwGetProcAddress("glMapBufferRange");
  fsTag("proc-glMapBufferRange");

  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  fsTag("pixelstore");
  size_t frameSize = (size_t)w * h * 4;
  fsTag("pbo-alloc");
  // 回读GL_RGBA (dx11UpdateTexture流式纹理输入; RT内已是预乘值
  // — GL混合GL_ONE/INV_SRC_ALPHA, overlay像素着色器按预乘语义采样输出)
  if (pMapRange2 && pUnmapBuf2) {
    // s_fsPbo/s_fsPboIdx/s_fsPboReady/s_fsPboSize 已提升到函数开头
    // (早退路径/时间间隔检测需重置 — 防跨会话残留上一会话最后一帧闪现)
    if (s_fsPboSize != (long long)frameSize) {
      for (int i = 0; i < 2; i++) {
        if (s_fsPbo[i]) {
          glDeleteBuffers(1, &s_fsPbo[i]);
          s_fsPbo[i] = 0;
        }
        glGenBuffers(1, &s_fsPbo[i]);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, s_fsPbo[i]);
        glBufferData(GL_PIXEL_PACK_BUFFER, frameSize, nullptr, GL_STREAM_READ);
      }
      glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
      s_fsPboSize = (long long)frameSize;
      s_fsPboReady = 0;
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, s_fsPbo[s_fsPboIdx]);
    glReadPixels(0, 0, w, h, 0x1908, GL_UNSIGNED_BYTE, nullptr);
    if (s_fsPboReady > 0) {
      int prev = 1 - s_fsPboIdx;
      glBindBuffer(GL_PIXEL_PACK_BUFFER, s_fsPbo[prev]);
      void *ptr = pMapRange2(GL_PIXEL_PACK_BUFFER, 0, (long long)frameSize,
                             GL_MAP_READ_BIT);
      if (ptr) {
        memcpy(pixelBuffer, ptr, frameSize);
        pUnmapBuf2(GL_PIXEL_PACK_BUFFER);
      } else {
        memset(pixelBuffer, 0, frameSize);
      }
    } else {
      // 首帧同步回读: 首个消费帧即有真实内容;
      // 会话重启/间隔>0.5s后也走此路径 — PBO内容必陈旧
      glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
      glReadPixels(0, 0, w, h, 0x1908, GL_UNSIGNED_BYTE, pixelBuffer);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    s_fsPboIdx = 1 - s_fsPboIdx;
    s_fsPboReady++;
  } else {
    glReadPixels(0, 0, w, h, 0x1908, GL_UNSIGNED_BYTE, pixelBuffer);
  }

  pBindFBO(GL_FRAMEBUFFER, 0);
  fsTag("readback");
  s_fsTimed = true;
  return true;
#else
  (void)pixelBuffer; (void)w; (void)h; (void)dt; (void)winW; (void)winH;
  return false;
#endif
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

// 水波slot的面板风 (per-slot): 风力×风向/湍流, 供DX水波渲染风生微波
// 风向: (3-clock)*30° → 3点=0°(右), 6点=-90°(下), 9点=180°(左), 12点=90°(上)
bool ParticleUI::getRippleSlotWind(float &windX, float &windY, float &turb) const {
    extern OverlayState g_overlay;
    auto it = g_overlay.imageParticles.find(g_overlay.currentImage);
    if (it != g_overlay.imageParticles.end()) {
        for (const auto &s : it->second) {
            int st = (s.selectedType == (int)ParticleType::Splash) ? (int)ParticleType::Ripple : s.selectedType;
            if (st == (int)ParticleType::Ripple && s.active) {
                // θ=0~360°顺时针(0=上); 向量=(sinθ,cosθ)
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
