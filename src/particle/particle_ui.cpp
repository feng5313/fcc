// ============================================================================
// particle_ui.cpp — 粒子系统演示场景实现
// ============================================================================
#include "particle_ui.h"
#include "../input_core.h"  // (#3049) 统一事件系统: 左键电平单一真值(替代异步按键兜底)
#include "adaptive_quality.h" // (#2361) particlePoolCap: 池容量按特效档位
#include "color_popup.h"   // ColorPopupButton4
#include "config.h"        // g_config
#include "ui_theme.h"      // getAccentColor
#include "../ui_slider.h"  // 统一滑条控件(#2679): 微调步进=10幂 + 数值归整到步进倍数
#include "curve.h"         // OverlayState / imageParticles
#include "image_list.h"    // ImageList::isFbxFile (#2559 模型查看器粒子配置抑制)
#include "fx_curve_mask.h" // fxcurvemask::active (水波mask在场判定, rippleFrameTick)
#include "tex_limits.h"    // g_maxTextureSize (解码上限)
#include "i18n.h"          // _()
#include "image_decoder.h" // PixelData
#include "insect_config.h" // InsectConfigManager
#include "log.h"
#include "particle_collision.h"
#include "particle_import.h"      // #2432需求2: 导入向导(按钮+弹窗)
#include "particle_artifacts.h"   // #2605: 器物类型(按钮锚/密度活接/tick)
#include "particle_mesh.h"
#include "particle_registry.h"    // lua注册变体名/动态域(面板联动)
#include "platform_time.h"       // platformGetTime (R3d分段插桩)
#include "platform_win32.h"      // g_hwnd
#include "plugins/plugin_host.h" // display override (music cover)
#include "shader_manager.h"      // markGroupDirty (#2547 首帧就绪事件重派)
#include "softbody_render.h"     // getBreezeForceX/Y, getDirectWindForceX/Y
#include "airwave.h"             // g_airwave 声浪事件(节律/大音量重低音) → 粒子行为
#include "texture_cache.h"       // g_pixelCache
#include "viewer.h"              // g_viewer (lastMouseX/Y, lmbWasDown)
#include "../media_gate.h"       // #2654 媒体前台期让路判定
#include <deque>                 // #2654 媒体期延后重活队列
#include "mouse_sampler.h"       // 统一鼠标源(固定频率平滑,帧率无关)
#include "env.h"                 // Env::instance() (#2503 sweepDebug Lua/HTTP桥)
#include "gpu_profiler.h"        // gpuprof::mark (#2527 粒子update/render分段计时)
#include "dx11_context.h"        // g_dx11 (#3119 GPU段真值探针)
#include <cstdlib>               // getenv (#3119)
#include "crt_safe.h"            // fcc::envGet (FCC_DBG_SKIP诊断, #3086收口)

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
void setOwnerFirstFrameDone() {
    s_ownerFirstFrame.store(true);
    // (#2547) 首帧就绪事件重派 — 启动静默期跳过的 particles 组派发(跳过
    // 时已清 injectDirty 终止冷却节奏无限重派)在此一次性重标: watcher下轮
    // 收组派发, sig比对内容未变零成本skip; 静默期消费的文件dirty经内容
    // 寻址自愈(源码变→sig变→真重建)。视频模式等首帧迟迟未就绪场景由退出
    // 视频后的pump走到这里, 事件必达。线程安全(markGroupDirty内部互斥)。
    shaderMgr::markGroupDirty("particles");
}
void particleRunOnOwner(std::function<void()> f) {
  if (s_ownerRoute && !onParticleOwnerThread())
    s_ownerRoute(std::move(f));
  else
    f();
}

// #2654 媒体前台期让路队列: 视频/动图播放时主线程帧时间与GPU带宽归前台,
// 粒子重活(mesh库写入/GPU物化/骨骼上传)排队到媒体空闲帧再执行。
std::deque<std::function<void()>> s_idleJobs;
std::mutex s_idleJobsMtx;
void particleRunOnOwnerWhenIdle(std::function<void()> f) {
  if (!f) return;
  if (!mediaForegroundBusy()) { particleRunOnOwner(std::move(f)); return; }
  std::lock_guard<std::mutex> lk(s_idleJobsMtx);
  s_idleJobs.push_back(std::move(f));
}
void pumpParticleIdleJobs() {
  if (mediaForegroundBusy()) return;   // 媒体仍在播 → 继续让路
  std::deque<std::function<void()>> jobs;
  {
    std::lock_guard<std::mutex> lk(s_idleJobsMtx);
    jobs.swap(s_idleJobs);
  }
  for (auto& j : jobs) if (j) j();     // owner=主线程泵上下文, 直跑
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

// DX域: 渲染函数走D3D11(粒子系统自持RT); dx11_context供设备查询
#include "../dx11_context.h"

#include "imgui.h"
#include "imgui_internal.h" // GImGui, GetCurrentWindowRead (面板拖拽检测)
#include "../ui_tooltip.h"  // uiTip: 悬浮提示自动换行(#2829)
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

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
// 带左右微调按钮的滑动条/下拉框 (控件本体在 src/ui_slider.cpp 统一实现, #2679/#14295)
// ============================================================================
// 记录 pSlider* 中滑条本体(非按钮)的hover状态 — 供紧随其后的tooltip使用
// (组合控件后 ImGui::IsItemHovered 指向最后的">"按钮, 不再是滑条)
static bool s_pSliderHovered = false;
static bool pSliderWasHovered() { return s_pSliderHovered; }

// 带微调按钮的浮点滑条 (统一实现 uisl; 粒子面板统一使用; 标签格式fmt默认"%.3f";
// step>0=显式微调步进(如0.001), 0=按范围/1000自动推导并对齐10幂)
static bool pSliderFloat(const char *label, float *v, float mn, float mx,
                         const char *fmt = nullptr, float step = 0.0f) {
  uisl::Opts o;
  o.fmt = fmt;
  o.step = step;
  uisl::Result r;
  bool changed = uisl::sliderFloat(label, v, mn, mx, o, &r);
  s_pSliderHovered = r.hovered;
  return changed;
}

// 带微调按钮的浮点滑条 (自定义显示文本, 如风向点钟/模型分类名; 步进下限0.1)
static bool pSliderFloatText(const char *label, float *v, float mn, float mx,
                             const char *display) {
  uisl::Opts o;
  o.fmt = display;
  o.stepFloor = 0.1f;
  uisl::Result r;
  bool changed = uisl::sliderFloat(label, v, mn, mx, o, &r);
  s_pSliderHovered = r.hovered;
  return changed;
}

// 带微调按钮的整型滑条 (统一实现 uisl)
static bool pSliderInt(const char *label, int *v, int mn, int mx,
                       const char *fmt = nullptr) {
  uisl::Opts o;
  o.fmt = fmt;
  uisl::Result r;
  bool changed = uisl::sliderInt(label, v, mn, mx, o, &r);
  s_pSliderHovered = r.hovered;
  return changed;
}

// 带微调按钮的整型下拉框 — "模型分类"从滑条改下拉框
// (36变体级动态域, 滑条拖不准也看不全名)。统一实现 uisl::comboInt (#14295),
// 布局与pSliderInt一致 (<微调按钮> <下拉框> <微调按钮> + 右侧标签),
// 数据源/语义完全同构: items[i-mn] = 值i的显示名。
static bool pComboInt(const char *label, int *v, int mn, int mx,
                      const char *const *items) {
  int idx = std::clamp(*v, mn, mx) - mn;
  uisl::Result r;
  uisl::comboInt(label, &idx, items, mx - mn + 1, {}, &r);
  s_pSliderHovered = r.hovered;
  *v = idx + mn;
  return r.changed;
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
  case ParticleType::CloudMist:  // (#2641)已并入烟雾 — 与Smoke同表(入口归一化后不可达)
  case ParticleType::Smoke: {
    // 合并后烟雾10变体: sv0-4云组(白云/乌云/蒸气/雾气/毒气) + sv5-9烟组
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
  case ParticleType::Bird: {  // 飞鸟: 10种模型(雀/燕/鹰/雁/鹤/鸽群/雀群/椋鸟/海鸥/火烈鸟)
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_birdNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::Spark: { // 流光: 10种发光模型(萤火虫并入; 原名火星)
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_sparkNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::Rain: {  // 雨: 仅1种纹理, 无模型变体
    variantCount = 0;
    break;
  }
  // (#2919)闪电独立类别删除 — 旧type9档在加载侧归一化为流光·电场(sv7),
  // 变体表不再存在(原g_lightningNames已删)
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
  case ParticleType::Dandelion: {  // 轻飘物家族10变体 (#2432+#2439含肥皂泡v9)
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_dandelionNames[i].cn);
    variantCount = 10;
    break;
  }
  case ParticleType::Paper: {  // 纸片10变体 (#2549 原papers.lua分类迁入)
    for (int i = 0; i < 10; i++)
      variantNames[i] = _(g_paperNames[i].cn);
    variantCount = 10;
    break;
  }
  // Bubble独立类别已删除(#2439): 肥皂泡经轻飘物家族v9下拉进入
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
// variant: 变体索引(-1=随机/未知, 用类型级上限) — 椋鸟(鸟7, #2327)
// murmuration大群上限5000(默认300, 其余鸟类型保持300)
static int particleCountCapOf(int typeIdx, int variant = -1) {
  if (typeIdx == (int)ParticleType::Bird && variant == 7)
    return 5000;   // 椋鸟: 群飞鸟浪大群(默认300只, 上限5000)
  if (typeIdx == (int)ParticleType::Firework)
    return 120;
  if (typeIdx == (int)ParticleType::Rain)
    return 80;
  if (typeIdx == (int)ParticleType::Smoke)  // 烟雾(含云组变体): #2905风主令上限100
    return 100;
  // (#2919)流光·电场(sv7): 多电场贯通放电为O(N²)扫描, #14899风主令调节范围1~30
  if (typeIdx == (int)ParticleType::Spark && variant == particles::kSparkFieldVariant)
    return 30;
  if (typeIdx == (int)ParticleType::SnowHail)
    return 140;
  if (typeIdx == (int)ParticleType::Fire)
    return 5;
  return 300;
}

// 当前"最大粒子数"滑条上限的变体参数 — Bird锁定变体时传该变体
// (椋鸟5000), 随机/其他类型传-1(类型级上限)。与发射率上限
// (renderUI emitMax块)同判定口径。
static int panelCountCapVariant(int typeIdx, int texIdx1based) {
  if (typeIdx == (int)ParticleType::Bird && texIdx1based > 0)
    return texIdx1based - 1;
  // (#2919)流光锁定变体需按变体取上限(电场sv7=30, #14899); 其他流光变体表内
  // 无条目→落到类型默认300, 与旧行为一致
  if (typeIdx == (int)ParticleType::Spark && texIdx1based > 0)
    return texIdx1based - 1;
  return -1;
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
  // (#2361) 池容量按特效档位: 低=262144(#2553) 中=524288 高/自动=1M(aq::particlePoolCap)。
  // 全量104万池在快速渲染机(WARP软光栅)上=GPU分配/更新风暴=设备楔死根因
  // (win10实测画面冻结); 低档池是弱机安全基线。固定池一次定死;
  // 禁用运行时动态扩容 (否则帧率不回升)。
  if (!initParticleSystem(aq::particlePoolCap())) {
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
  } else {
    // #2572R2: mesh cache加载晚于插件registerType(懒加载时序)时, pending
    // 动态条目错过注册取回点→永久滞留(fishtank "mesh library not ready"
    // 根因); 此处对已注册types按键重放取回, 紧接下方setMeshData全量重传。
    // 窗口期暂存的tex_slot_dims(注册早于纹理管理器就绪)一并重放declare。
    particles::ParticleRegistry::instance().replayPendingMeshes();
    particles::ParticleRegistry::instance().replayPendingSlotDims();
  }
  dbgPrint("[particle_ui] meshes OK, finalizing... (+%.0fms)\n",
           iuNow() - iuT0);
  fflush(stderr);
  // #2572R2(bug6): null防御 — 直清路径(老数据拒收)下各init子步失败/降级时
  // 全局单例可能为空, 裸调用=AV(R2三cache全直清场景实测崩溃定位)。
  if (!g_particleSystem) { dbgPrint("[particle_ui] finalize skip: system null\n"); return true; }
  g_particleSystem->setScreenSize(screenW, screenH);
  if (g_particleTextures) {
    g_particleSystem->setAtlasUVs(g_particleTextures->getAtlasUVs(),
                                  g_particleTextures->getAtlasCount());
    // 页号表(2D_ARRAY层)同步
    g_particleSystem->setAtlasPages(g_particleTextures->getAtlasPages(),
                                    g_particleTextures->getAtlasCount());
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
    g_particleSystemFS->initVariantParamsFromRegistry();
    g_particleSystemFS->setPerlinNormalTex(
        g_particleTextures ? g_particleTextures->getPerlinNormalTex() : 0);
  }
  // 抗锯齿级别 (#2804): 启动时同步config持久化值到FXAA开关 (默认0=关;
  // FCC_FXAA=0 env诊断在首帧FXAA处后写, 优先级更高不冲突)
  {
      const bool aaOn = g_config.antiAliasLevel > 0;
      g_particleSystem->setFxaaEnabled(aaOn);
      if (g_particleSystemFS) g_particleSystemFS->setFxaaEnabled(aaOn);
  }
  // (#2654) mesh库GPU重传: 双系统都在此点后一次性上传(媒体前台期排队让路)
  requestMeshLibraryUpload();
  // 驱动SASS JIT成本thread-local —
  // 后台线程warmup(phys=1905ms)后, 主线程stage1 warmup仍重收(phys=2118ms)。
  // JIT源自巨型physics CS(216KB源码)的IL→SASS编译, glProgramBinary路径
  // 绕过NV driver cache, 每次进程启动必付一次。收敛到主线程stage1一次性
  // 收取(时点=图片显示后约2s, 粒子尚未渲染, 首帧update/render零lazy —
  // main_dx11 pumpParticleAsync stage1), 后台不做(纯浪费+拖慢GL就绪)。
  return true;
}

void ParticleUI::shutdown() {
  // (#2654) 先收器物资产后台worker(仍在跑注册/生成时会访问registry/mesh/texture,
  // 必须在它们拆除前join)
  particles::artifactShutdownJoin();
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
  extern OverlayState g_overlay;  // (#2559)守卫需读currentImage(声明前置)
  // (#2559) 3D模型查看器: 不重建per-image粒子发射器 — 模型mount时图片
  // 尺寸变化(updateAndRender尺寸检测)会触发本函数, 若重建=把模型文件的
  // 历史粒子配置重新建出来(海鸥残留); 也不得走空列表路径(applySettingsList
  // 内含clearAllSlotEmitters+kill脉冲, 会踩掉刚注入的模型钉住粒子)
  if (ImageList::isFbxFile(g_overlay.currentImage))
    return;
  // 重建所有slot的emitter (图片尺寸/位置/缩放变化时调用)
  // 关键: 必须用当前媒体的完整slot列表,
  // 不能只用lastAppliedSettings_或只重建currentSlot_ 否则缩放/FBO尺寸变化时,
  // 第2个及之后的slot发射器停在旧世界坐标, 粒子一出生就被边界回收 →
  // "莫名停止发射"
  // 本函数读imageParticles且可跑在粒子GL线程
  // (updateAndRender路径) → 与主线程load/面板写互斥
  if (!g_particleSystem)
    return;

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
  } else if (configuredImage_ == g_overlay.currentImage) {
    // 仅当面板槽配置确实归属本图(用户在本图显式配置过)才按面板参数重建;
    // 否则本图是"无粒子数据"的图 — 无条件rebuildCurrentSlotEmitter会把上一图的
    // 类型发射器建出来并在renderUI自动持久化时落盘 = 跨图传染(#14978, 全类型)
    rebuildCurrentSlotEmitter();
  }
}

// ── 全局风状态 (微风+声浪合成; 粒子面板风废除后的统一风源) ──
// 风向角缓存(度): 风停保持上次值 — 发射域逆风扩展/鱼洄游方向需要稳定方向
static float s_globalWindDirDeg = 0.0f;

// 合成全局风等效向量写入env + 更新风向角缓存 (主系统/FS系统每帧调用;
// scale: FS系统=RT缩放k(风力=加速度与位置同域), 主系统=1)
// 等效换算对齐 sway树摆/水波风生微波: 微风~0.1N→tanh(×10)×6,
// 声浪~1e-4N→tanh(×2.5)×10 (满档≈6/10, 与旧面板风0~30同数量级)
static void updateGlobalWindEnv(Environment &env, float scale) {
  // 微风力 (breeze包络通道) + 声浪力 (direct+cloth) — 3D水平风(#11549/#11550):
  // X=右, Z=北(画面深处); 无垂直分量
  float bx = getBreezeForceX(), bz = getBreezeForceZ();
  float ax = getDirectWindForceX() + getClothWindForceX();
  float az = getDirectWindForceZ() + getClothWindForceZ();
  float bMag = sqrtf(bx * bx + bz * bz);
  float aMag = sqrtf(ax * ax + az * az);
  float bN = (bMag > 1e-7f) ? tanhf(bMag * 10.0f) : 0.0f;
  float aN = (aMag > 1e-7f) ? tanhf(aMag * 2.5f) : 0.0f;
  float wxB = (bMag > 1e-7f) ? bx / bMag * bN * 6.0f : 0.0f;
  float wzB = (bMag > 1e-7f) ? bz / bMag * bN * 6.0f : 0.0f;
  float wxA = (aMag > 1e-7f) ? ax / aMag * aN * 10.0f : 0.0f;
  float wzA = (aMag > 1e-7f) ? az / aMag * aN * 10.0f : 0.0f;
  // 2D形态学投影 (X右, 北深处→上): globalWindY = -Z (数值与旧物理Y翻转一致)
  env.globalWindX = (wxB + wxA) * scale;
  env.globalWindY = -(wzB + wzA) * scale;
  // #2475风主令: 微风整体关闭时湍流一并失效 — 湍流滑条属于微风面板组,
  // 开关必须门控全组(风力/风向经breeze力归零已一致, 湍流此前漏网独立生效)
  env.globalTurb = g_config.windEnabled ? g_config.windTurbulence : 0.0f;
  env.globalWindDirDeg = s_globalWindDirDeg;
  // 风向角(#11549 3D语义: 0=北+Z深处,90=东右,顺时针): 足够风才更新(风停保持; 与scale无关)
  float wx = wxB + wxA, wz = wzB + wzA;
  if (sqrtf(wx * wx + wz * wz) > 0.05f) {
    float deg = atan2f(wx, wz) * (180.0f / 3.14159265f);
    if (deg < 0.0f)
      deg += 360.0f;
    s_globalWindDirDeg = deg;
    env.globalWindDirDeg = deg;
  }
}

void ParticleUI::setupEnvironment() {
  if (!g_particleSystem)
    return;   // 半初始化窗口防御(applySettingsList已守卫,双保险)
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
  // 粒子面板风已废除 — 粒子受风=微风/声浪通道+windEnv(外部注入+全局湍流,
  // 上传层组装); 噪声尺度恒定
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
    // (#14817) 火焰sep发射分离覆写已删: 旧块写sizeX/Y=4~7.2与applyEmitterPose
    // 公式不一致(0→4/1→12)且破坏mode4半径0精确点 — 发射域由applyEmitterPose
    // 按模式每帧单源管理(全图盒/顶部带/固定位置半径或Box0)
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
    // #2432: 动态导入类型随机模式允许整组染色(三处哨兵门同口径豁免:
    // renderUI推送/createCustomEmitter/applyCustomParamsToEmitters实时推送)
    const bool dynImpCol =
        selectedType_ >= (int)ParticleType::Count &&
        selectedType_ < kMaxParticleTypes &&
        ParticleRegistry::instance().getTypeMeta(selectedType_) != nullptr;
    if ((actualTexIdx < 0 && !dynImpCol) ||
        (!useCustomColor_ && !forceCustomColor)) {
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

static constexpr float kMeteorSizeMax = 100.0f;
static constexpr int kMeteorPanelIndex = 9;  // sv8，面板0为随机

// 面板程序化选变体(rpc select_variant调用; owner线程) —
// 等价"模型分类"滑条切到texIdx: 设值+杀当前粒子+重建发射器。
// (纸片等无变体专属默认逻辑的类型与滑条onChange完全同效; 昆虫/鸟/鱼等
//  有变体默认参数的类型, 滑条路径的额外分支在renderUI UI线程侧, 此处不
//  复刻 — 调试用途以纸片类为准)
// 火星→流光变体默认闪烁频率(Hz, vfxA): 0=恒亮 — 变体切换/恢复默认/
// RPC select_variant三路径共用; 与vs_particle.hlsl blink消费端对应
// sv: 0光影 1星芒 2十字光 3螺旋屑 4六角星 5萤火虫 6极光 7电场(#2919原电弧)
//     8流星 9光斑
static float sparkBlinkDefault(int sv) {
  if (sv == particles::kSparkFieldVariant)
    return particles::kFieldBlinkDefaultHz;  // (#2919)电场: 平均电离频率(Hz)
  if (sv == 1 || sv == 2 || sv == 4)
    return 12.0f;  // 星芒/十字光/六角星: 锐利形态闪烁醒目(风主#10539定12Hz)
  if (sv == 5)
    return 0.66f;  // 萤火虫: 慢闪(风主令0.66Hz)
  return 0.0f;     // 其余+流星: 恒亮
}

// (#2919)电场默认最大粒子数按发射位置分档 — 单一来源(风主新令: 非固定位置默认12):
//   固定位置=1(同精确点叠成死白团#14861); 其余(全图/顶部/底部/逆风侧/全屏)=12
//   (多电极散布跨图, 天然形成正负异性贯通放电)。上限见particleCountCapOf(#14899=30)
static int fieldCountDefaultForMode(int mode) {
  return mode == 4 ? 1 : 12;
}

// (#2919) 流光·电场(sv7)变体默认 — setPanelVariant/switchVariant/restoreDefaults
// 三路径 + RPC共用单一来源。语义:
//   发射位置=全图(风主新令, 旧固定位置); 「半径」滑条恒=影响范围(非出生散布;
//   0=按强度自动), 切到固定位置时该精确点才作电极位
//   质量0(同轻飘物浮态漂浮), 大小=粒子本体(超导体, 默认不显示)
//   vfxA=平均电离频率 / vfxB=电场强度(万伏/米) / vfxC=充能时间(秒) / vfxD=辉光亮度
static void applySparkFieldDefaults(int& count, int& mode, float& rate, float& size,
                                    float& life, float& speed, float& mass,
                                    float& radius, float& vfxA, float& vfxB,
                                    float& vfxC, float& alpha) {
  mode = 0;    // 全图(风主新令)
  count = fieldCountDefaultForMode(mode);
  rate = 2.0f;
  life = 12.0f;                 // (#14899风主令)默认寿命12s(旧30顶格→重生周期太长不便观察)
  size = particles::kFieldBodySizePx;
  speed = 2.0f;                 // 近静止出生(同轻飘物慢速)
  mass = 0.0f;                  // 质量0: 漂浮(风主令#14821)
  radius = 0.0f;                // (#14903)默认影响范围0=按电场强度自动计算
  vfxA = particles::kFieldBlinkDefaultHz;
  vfxB = particles::kFieldDefaultStrengthKV;
  vfxC = particles::kFieldDefaultChargeSec;
  alpha = particles::kFieldBodyAlpha;   // (#14862)本体全透明球(自定义色透明度才显示)
}

// 流光·彩虹(sv9)亮度默认 — 单一来源(setPanelVariant/switchVariant/
// restoreDefaults 三路径 + 旧档vfxD=0迁移共用); 语义=彩虹弧透明度
// (0=无弧, 1=最亮), render侧弧alpha直读 clamp(vfxD,0,1)
static float sparkRainbowBrightnessDefault() {
  return 0.33f;
}

// 流光·光影(sv0)点光光照半径派生 — 单一来源公式:
// 发射半径(归一0~1)×scope长宽较大者=er px, paramSize_/em.sizeOverride存
// 半径半值(4~4096), VS端光照半径px=2×值=er(vs_particle实时读emitter表)。
// 半径滑条/滚轮/重建/变体切换/加载迁移全部经由此函数 — 派生量随半径
// 数据同步, 不绑定任何UI事件路径
static float sparkLightHalfRadius(float emitRadius, float scopeW, float scopeH) {
  float er = std::clamp(emitRadius, 0.0f, 1.0f) * (std::max)(scopeW, scopeH);
  return std::clamp(er * 0.5f, 4.0f, 4096.0f);
}

// #12791 烟雾变体默认不透明度 — 单一来源: applySmokeVariantDefaults
// (变体切换)与defaultAlphaOf(取消自定义色重置)共用。alpha无-1哨兵
// (emitter无条件消费面板值), 不重置则残留用户alpha无法回变体默认。
static float smokeVariantDefaultAlpha(int ssv) {
  static const float kAlpha[10] = {1.0f,1.0f,0.9f,0.85f,0.9f, 0.55f,0.85f,0.9f,1.0f,0.75f};
  return kAlpha[std::clamp(ssv, 0, 9)];
}

// #2669 烟雾10变体按名字语义的默认参数表(风主#12687 3A级验收;
// #2905二轮风主令#14783 per-variant默认值精调) —
// setPanelVariant/switchVariant/restoreDefaults三处变体路径共用单一来源。
// 语义: 白云蓬松大团/乌云大扁暗团/蒸汽白色竖团/雾气贴地薄层/毒气黄绿团/
//       热汽轻透升柱/酸雾低黄绿团/炊烟细柱渐散/黑烟紧实浓团/燃香极细袅袅
static void applySmokeVariantDefaults(int ssv, int& count, int& mode,
    float& rate, float& size, float& speed, float& life, float& wind,
    float& mass, float& alpha, float& radius, float& posY,
    float& vfxA, float& vfxB, float& vfxC, float& vfxD) {
  // radius=DiskXY出生散布半径(×max(sw,sh)); #2669云组sv0: 0.42散布430px+
  // size220影响半径~85px → 中等团簇(相邻偶交叠成簇, 团间蓝天隙); 瓣场域
  // 300px在团尺度雕刻花椰菜(旧: 0.30+260合并半屏巨团 / 0.45+160独立圆球)
  // radius=DiskXY出生散布半径(×max(sw,sh)); #2669定案(花椰菜轮廓=多对流泡
  // union拼合): 团间距~影响半径×0.8=部分交叠成2-4团花椰菜簇(R58实锤: 0.14
  // 过密融合成单一平滑大块泡沫贴片; R54 0.42过疏=独立卵形泡沫群; 0.30×1024
  // =307px散布90粒子间距~75px vs 影响100px=部分交叠多圆弧拼合)
  // (#12623⑥⑦)sv5热汽/7炊烟/8黑烟/9燃香=固定位置半径0(精确点发射)
  // sv2蒸汽0.05: 贴源窄柱(旧0.08横向散布过宽=蛋形非竖柱)
  // (#2905二轮)sv6酸雾: 固定位置(0.5,0.5,0)精确点(旧底部带+0.22散布)
  // posY语义: 1=屏幕上方0=底(applyEmitterPose case4: e.posY=oy+(posY-0.5)*sh)
  // (#12902九②)白云/乌云=真顶部0.97+散布0.06 — 默认顶部带(mode1)后仅作手动
  // 切固定位置fallback(0.47×sh≈331+61px散布=392微出域顶387→clamp堆积云顶缘
  // 可接受; 八期0.92+0.12偏中带); 蒸汽sv2=0.50
  // 水线上方mode4(#12902八④: 旧0.20底部带在海洋3D水面下方被裁=不显示根因);
  // 烟柱类=图中心0.5精确点
  static const float kPosY[10]   = {0.97f,0.97f,0.50f,0.08f,0.16f, 0.50f,0.50f,0.50f,0.50f,0.50f};
  // (#12902九②)顶部带散布同步收敛0.12→0.06(云集中顶缘成带);
  // (#2905二轮)sv6酸雾固定位置精确点=0(emitPosX/Y在调用处置0.5)
  static const float kRadius[10] = {0.06f,0.06f,0.05f,0.42f,0.22f, 0.0f,0.0f,0.0f,0.0f,0.0f};
  // (#12902八②③)雾气600/毒气380; (#12902八④)燃香90(旧55×kSv3核≈3px<
  // 体素20px=稀释殆尽不显示根因之一)
  // (#2905二轮)sv9燃香大小1.0(极细烟丝)
  static const float kSize[10]   = {260.f,320.f,135.f,600.f,380.f, 185.f,150.f,90.f,170.f,1.f};
  // count=maxParticles: #2905风主令配额域0~100; (#2905二轮风主令#14783)
  // 蒸汽/雾气/毒气=100满配(大面积覆盖), 炊烟/黑烟/燃香=18(细柱类),
  // 白云/乌云/热汽/酸雾=10
  static const float kCount[10]  = {10,10,100,100,100, 10,10,18,18,18};
  // rate=发射率: (#2905二轮风主令#14783)蒸汽/雾气/毒气=30(密集),
  // 燃香=3.6(袅袅), 其余3
  static const float kRate[10]   = {3,3,30,30,30, 3,3,3,3,3.6f};
  static const float kSpeed[10]  = {3.5f,3.0f,3.5f,1.6f,2.5f, 3.0f,2.0f,2.5f,3.0f,2.0f};
  // (#2905二轮)sv7炊烟/sv9燃香寿命6.0
  static const float kLife[10]   = {7,7,8,9,8, 8,8,6,8,6};
  // (#2905二轮风主令#14783)per-variant质量: 燃香-0.5(袅袅中速升),
  // 炊烟/黑烟-0.005(近零微升=几乎悬停靠升腾物理), 其余0(漂浮,
  // 升腾靠CS目标升速) — 负质量=上升, |m|越大升越快
  static const float kMass[10]   = {0,0,0,0,0, 0,0,-0.005f,-0.005f,-0.5f};
  // vfxC: (#12902②)全10变体=变化速度0-1.5(→morph形态演化0.15×vfxC相位/s;
  // 烟组旧升腾语义0-10已废除, 升腾=物理端vBase+场平流kRiseK固定表)
  static const float kVfxC[10]   = {0.35f,0.30f,0.70f,0.45f,0.60f, 0.50f,0.45f,0.60f,0.70f,0.65f};
  count = (int)kCount[ssv];
  rate = kRate[ssv]; size = kSize[ssv]; speed = kSpeed[ssv]; life = kLife[ssv];
  mass = kMass[ssv];
  // 白云/乌云(sv0/1)默认顶部带 — 风主令(旧mode4固定点, 云集中顶缘一点)
  // (#12623⑧+#12902八④)雾气/毒气(sv3/4)=底部水平带; 蒸汽sv2改
  // mode4固定水线上方(旧mode2底部带在海洋3D水面下被裁=不显示);
  // (#2905二轮)sv6酸雾=mode4固定位置(0.5,0.5,0); 其余固定位置
  mode = (ssv == 0 || ssv == 1) ? 1
       : (ssv == 3 || ssv == 4) ? 2 : 4;
  // (#12902八①③)per-variant密度/覆盖率默认: 毒气密度0.30, 其余0.5/0.9
  // (#2905三/四轮风主令#14788/#14789)白云/乌云=0.2, 蒸汽=0.3, 雾气=0.06
  static const float kVfxA[10] = {0.20f,0.20f,0.30f,0.06f,0.30f, 0.50f,0.50f,0.50f,0.50f,0.50f};
  static const float kVfxB[10] = {0.50f,0.50f,0.90f,0.90f,0.90f, 0.90f,0.90f,0.90f,0.90f,0.90f};
  vfxA = kVfxA[ssv];
  vfxB = kVfxB[ssv];
  vfxC = kVfxC[ssv];
  vfxD = 0.8f;                         // 遗留槽(szHi重映射已废, 无消费)
  // #2905风主令: 风感度默认0.1(旧走类型默认1.0=过强漂移;
  // 烟雾应基本悬停原地, 微风仅轻推)
  wind = 0.1f;
}

// 轻飘物家族变体级大小默认 — v9肥皂泡(#2439并入家族) 3.0 (#2674风主令),
// 其余变体返回-1走类型默认sizeBase(10); setPanelVariant/switchVariant/
// restoreDefaults三路径共用
static float dandelionVariantSizeDefault(int variantIdx) {
  return variantIdx == 9 ? 3.0f : -1.0f;
}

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
  // #2605: 器物变体切换 — 密度滑条显示该变体真实密度(per-variant默认)
  if (selectedType_ >= (int)ParticleType::Count &&
      particles::isArtifactType(selectedType_)) {
    vfxA_ = particles::artifactVariantDensity(selectedType_, texIdx - 1);
    // #12367 风主令: 除随机模式外默认发射位置=固定位置 — 指定变体=摆放
    // 静物(mode4, reassertPlacementDefaults补齐count1/life30/pos0.5/radius0);
    // 随机变体=顶部下落showcase(mode1)
    emitPositionMode_ = (texIdx > 0) ? 4 : 1;
    // 变体级各向异性材质默认(风主#12286; 与UI switchVariant路径同源)
    particles::ArtifactAniso ad = particles::artifactAnisoDefault(
        texIdx > 0 ? texIdx - 1 : -1);
    anisoMode_ = ad.on ? 1 : 0;
    anisoR_ = ad.r;
    anisoG_ = ad.g;
    anisoB_ = ad.b;
    anisoStrength_ = ad.strength;
  }
  // (#2641/#2669)烟雾变体: 按名字语义默认表(三路径共用单一来源; RPC select_variant)
  if (selectedType_ == (int)ParticleType::Smoke && texIdx > 0) {
    int ssv = texIdx - 1;
    applySmokeVariantDefaults(ssv, particleCount_, emitPositionMode_,
        paramEmitRate_, paramSize_, paramSpeed_, paramLife_, paramWindFactor_,
        paramMass_, paramAlpha_, emitRadius_, emitPosY_,
        vfxA_, vfxB_, vfxC_, vfxD_);
    emitPosX_ = 0.5f;
    // #12791 全10变体支持自定义色: 取色器初值=变体经典色(关闭时GPU走
    // per-variant固有色, 勾选后HSL初值即变体语义色, 无stale残留)
    getSmokeClassicColor(ssv, paramHue_, paramSaturation_, paramLightness_);
  }
  // (#2674)轻飘物·肥皂泡(v9)变体级大小默认3.0 (与面板switchVariant/
  // restoreDefaults三路径同步; RPC setPanelVariant)
  if (selectedType_ == (int)ParticleType::Dandelion && texIdx > 0) {
    float bsz = dandelionVariantSizeDefault(texIdx - 1);
    if (bsz >= 0.0f)
      paramSize_ = bsz;
  }
  // 流光: 内置变体级默认 — 闪烁频率 + 亮度 + 光影(sv0)/流星(sv8)专属默认参数
  // (与面板switchVariant/restoreDefaults路径一致; RPC select_variant补齐)
  if (selectedType_ == (int)ParticleType::Spark && texIdx > 0) {
    int ssv = texIdx - 1;
    vfxA_ = sparkBlinkDefault(ssv);
    vfxD_ = getDefaultVfxD(ParticleType::Spark, ssv);
    if (ssv == 5) { paramLife_ = 20.0f; particleCount_ = 20; }   // 萤火虫默认寿命20s/最大20粒(风主令)
    if (ssv == particles::kSparkFieldVariant) {   // (#2919)电场: 专属默认(单源helper)
      applySparkFieldDefaults(particleCount_, emitPositionMode_, paramEmitRate_,
                              paramSize_, paramLife_, paramSpeed_, paramMass_,
                              emitRadius_, vfxA_, vfxB_, vfxC_, paramAlpha_);
      emitPosX_ = 0.5f;
      emitPosY_ = 0.5f;
      glowR_ = particles::kFieldGlowR; glowG_ = particles::kFieldGlowG; glowB_ = particles::kFieldGlowB;  // (#14861)紫罗兰基调
    }
    if (ssv == 0) {
      // 光影(点光): 单光源永驻 — 最大1粒子(频率10持续重生保活) +
      // 无限寿命 + 固定位置精确点(半径区域=光照quad非出生散布)
      paramLife_ = 30.0f;   // 顶格30=无限寿命(cs_emit通用29.9→1e5)
      paramEmitRate_ = 10.0f;
      particleCount_ = 1;
      emitPositionMode_ = 4;
      emitPosX_ = 0.5f;
      emitPosY_ = 0.5f;
      emitRadius_ = 0.1f;
      paramSize_ = sparkLightHalfRadius(emitRadius_, scopeW_, scopeH_);   // 点光光照半径=发射半径px(派生单一来源)
      vfxF_ = 0.0f;         // 点光默认静止(#2416风主令: 速度系数默认0)
    }
    if (ssv == particles::kSparkAuroraVariant) { emitPositionMode_ = 1; vfxF_ = 1.0f; }
    if (ssv == 8) {
      vfxF_ = 1.0f;
      paramMass_ = 3.0f;
      paramLife_ = 1.8f;
      paramSize_ = 12.0f;
      paramEmitRate_ = 0.3f;
      particleCount_ = 50;
      emitPositionMode_ = 1;   // 顶部进入大气层
      paramWindFactor_ = 0.0f;
    }
    if (ssv == 9) {
      // 彩虹(sv9): 复用雨「固定位置」mode4全屏拱形FS(观感默认同款, 与
      // switchVariant/restoreDefaults三路径同步) — 数量/发射率1+寿命30
      // 无限(单粒常驻衬景, 彩虹本体是FS弧) + 圆心0.5,0.5/半径0.3/
      // 弧占比36%/弧中心方位0.4(左上偏左)
      particleCount_ = 1;
      paramEmitRate_ = 1.0f;
      paramLife_ = 30.0f;
      emitPositionMode_ = 4;
      emitPosX_ = 0.5f;
      emitPosY_ = 0.5f;
      emitRadius_ = 0.3f;
      paramSize_ = 30.0f;    // 大小=彩虹弧占圆形周长%(同类型默认, 免钳制/持久化回环边界)
      viewAngle_ = 0.4f;     // 视角=弧中心方位(0.5=正顶)
      paramAlpha_ = 0.0f;    // 不透明度=彩虹清晰度(0=最清晰; 1=弧不可见,
                             // 语义同雨彩虹; EmitterConfig默认1须显式归零)
      vfxD_ = sparkRainbowBrightnessDefault();  // 亮度重语义=彩虹透明度(0=无弧1=最亮, render直读);
                             // 点光/resolve照亮链已豁免sv9(dx11.cpp聚合)
    }
  }
  // #12295: mode4下变体切换会写回变体推荐粒数 — 重断言摆放默认
  reassertPlacementDefaults();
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
  } else if (typeIdx == (int)ParticleType::Smoke) {
    // #12791 烟雾变体默认不透明度(单一来源; 随机模式=1.0)
    a = (texIdx > 0) ? smokeVariantDefaultAlpha(texIdx - 1) : 1.0f;
  } else if (typeIdx == (int)ParticleType::Spark &&
             texIdx == particles::kSparkFieldVariant + 1) {
    a = particles::kFieldBodyAlpha;   // (#14862)电场本体=全透明球(取消自定义色也回全透明)
  } else if (typeIdx >= (int)ParticleType::Count && typeIdx < kMaxParticleTypes) {
    // 动态注册类型声明默认(register_type defaults={alpha=值}; 驼峰/蛇形同键)
    auto tm = ParticleRegistry::instance().getTypeMeta(typeIdx);   // 快照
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
  auto tm = ParticleRegistry::instance().getTypeMeta(type);   // 快照
  return tm ? tm->fsExitDefaults : std::map<std::string, float>();
}

// 切入全屏(非5→5)声明表查询 — 镜像fsExitDefaultsOf
static std::map<std::string, float> fsEnterDefaultsOf(int type) {
  if (type < (int)ParticleType::Count || type >= kMaxParticleTypes)
    return {};
  auto tm = ParticleRegistry::instance().getTypeMeta(type);   // 快照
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
  if (selectedType_ == typeIdx && !emitterIds_.empty()) {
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
      g_particleTextures->ensureSlots(TEX_DAND_BASE, domCnt(typeIdx, TEX_DAND_COUNT));
      break;
    case ParticleType::Paper:
      g_particleTextures->ensureSlots(TEX_PAPER_BASE, domCnt(typeIdx, 10));
      break;
    case ParticleType::Spark:
      g_particleTextures->ensureSlots(TEX_SPARK_BASE, domCnt(typeIdx, 10)); // 流光开放10种模型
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
    case ParticleType::Fire:
      g_particleTextures->ensureSlots(TEX_FIRE_BASE, domCnt(typeIdx, 10));
      break;
    case ParticleType::CloudMist:  // (#2641)已并入烟雾 — 同Smoke(不可达)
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
        auto tm = ParticleRegistry::instance().getTypeMeta(typeIdx);   // 快照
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
    auto tm = ParticleRegistry::instance().getTypeMeta(typeIdx);   // 快照
    if (tm) tp = tm->defaults.params;
  }

  // === 全量重置: 禁止上一类型参数串味 ===
  // (粒子面板风已废除: 受风=全局微风/声浪+全局湍流)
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
  placeYaw_ = 0.0f;   // #12295 摆放姿态重置(防上一类型串味)
  placePitch_ = 0.0f;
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
    auto tm = ParticleRegistry::instance().getTypeMeta(typeIdx);   // 快照
    if (tm) {
      vfxA_ = tm->defaults.vfx[0]; vfxB_ = tm->defaults.vfx[1];
      vfxC_ = tm->defaults.vfx[2]; vfxD_ = tm->defaults.vfx[3];
      vfxE_ = tm->defaults.vfx[4]; vfxF_ = tm->defaults.vfx[5];
    }
  }
  // (#2919)电离光晕色默认(#38bdf8)随 流光·电场(sv7) 变体默认写入(三路径helper)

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
      auto tm = ParticleRegistry::instance().getTypeMeta(typeIdx);   // 快照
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
    // #2475风主令: 全家族统一默认 — 最大30/发射率3/发射位置全图
    // (质量0.03=getDefaultMass, 寿命8=getDefaultParams.lifeBase)
    particleCount_ = 30;
    paramEmitRate_ = 3.0f;
    emitPositionMode_ = 0; // 全图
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
  // (#2919)闪电独立类别删除 — 旧type9档加载侧归一化为流光·电场(sv7), 无类别默认
  case ParticleType::Spark:
    particleCount_ = 300; // 默认最大粒子数 300 (萤火虫sv5覆盖20)
    paramEmitRate_ = 10.0f;
    paramLife_ = 3.0f; // 流光类型默认寿命3秒 (光影sv0覆盖30无限; 萤火虫sv5覆盖20)
    emitPositionMode_ = 0; // 流光默认全图发射 (电场sv7默认同为全图·12粒; 光影sv0固定位置、流星sv8顶部另有专属默认)
    vfxA_ = 0.0f; // 闪烁频率默认0=恒亮 (星芒/十字/六角默认12, 萤火虫0.66, 电场=平均电离频率kFieldBlinkDefaultHz=2)
    // 流光开放10种发光模型: 随机模式+贴图色(萤火虫/星芒/十字/螺旋/六角/光环/极光/电场/流星/喷溅)
    paramTexIdx_ = 0;
    useCustomColor_ = false;
    paramHue_ = -1.0f;  // 随机模型用贴图色
    break;
  case ParticleType::Firework:
    // 配额=并发烟花壳数; 默认全图升空 (#2674风主令: 所有变体统一默认)
    particleCount_ = 3;
    paramEmitRate_ = 1.5f;
    emitPositionMode_ = 0; // 全图
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Fire:
    particleCount_ = 1;      // #14816风主令: 火焰默认最大粒子数1
    paramEmitRate_ = 3.0f;
    emitPositionMode_ = 4;
    emitPosX_ = 0.50f;
    emitPosY_ = 0.50f; // 固定位置=画面中心 (#12373风主令)
    paramAlpha_ = 0.97f;
    // paramWindFactor_ 已由 getDefaultParams = 0.2 (风主#10670: 火焰风力响应弱)
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);
    break;
  case ParticleType::Smoke:
    particleCount_ = 10;       // #2905风主令: 默认最大粒子数10 (调节范围0~100)
    paramEmitRate_ = 3.0f;     // #2905风主令: 发射率默认3 (旧16)
    paramSize_ = 300.0f;     // v58: 恢复300
    paramSpeed_ = 1.0f;      // v58: 发射速度默认1
    emitPositionMode_ = 4;   // 固定位置 (v58: 烟雾默认固定位置升腾)
    emitPosX_ = 0.50f;
    emitPosY_ = 0.50f;       // 固定位置=画面中心 (#12373风主令)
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
    paramEmitRate_ = 3.0f;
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
      typeIdx != (int)ParticleType::Spark &&  // 流光多模型贴图色(hue=-1哨兵)
      typeIdx != (int)ParticleType::Bird)     // 飞鸟多模型贴图色
    getParticleClassicColor((ParticleType)typeIdx, paramHue_, paramSaturation_,
                            paramLightness_);

  // v46: 各向异性/法线贴图默认值
  applyAnisoDefaults(typeIdx, 0);

  // #12295: 已在固定位置(mode4)时切类型 — 类型默认(粒数/寿命/位置半径)
  // 写完后重断言摆放默认, 防"器物12个冻结粒子叠中心"
  reassertPlacementDefaults();
  currentPreset_ = -1;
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
  } else if (isArtifactType(typeIdx)) {
    // 器物(#2605风主#12286): 法线贴图默认开(程序化纹理细节→PBR分支);
    // 各向异性按变体材质(玻璃/拉丝金属/瓷釉/金漆开, 陶木皮革关),
    // 随机模式(texIdx=0)混变体→关
    // #2662风主#12541: 结构化法线贴图重做, 默认强度0.3→0.55(凹凸感可见)
    ArtifactAniso ad = artifactAnisoDefault(texIdx > 0 ? texIdx - 1 : -1);
    anisoMode_ = ad.on ? 1 : 0;
    anisoR_ = ad.r;
    anisoG_ = ad.g;
    anisoB_ = ad.b;
    anisoStrength_ = ad.strength;
    normalMapEnabled_ = true;
    normalStrength_ = 0.55f;
  } else {
    // 各向异性默认仅叶/花瓣开; 鱼行为域(鱼群/鱼缸)默认关
    // 用户开启后套用鱼鳞各向异性高光默认色/强度
    // 鱼行为域别名=鱼群的动态注册类型
    // (behaviorOf==Fish, 如鱼缸)同享鱼鳞aniso默认(不能只认内置Fish)
    bool isAnisoType = (fpt == ParticleType::Leaf || fpt == ParticleType::Petal);
    bool isFishBehavior =
        (fpt == ParticleType::Fish) ||
        (typeIdx >= (int)ParticleType::Count &&
         typeIdx < kMaxParticleTypes &&
         ParticleRegistry::instance().behaviorOf(typeIdx) ==
             (int)ParticleType::Fish);
    anisoMode_ = isAnisoType ? 1 : 0;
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
         fpt == ParticleType::CloudMist ||  // (#2641)已并入烟雾(不可达, 同Smoke)
         fpt == ParticleType::Smoke);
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
  // (#2780)重名消重兜底: 与存量预设同名时追加序号直到唯一 —
  // 严格防止预设列表/派生粒子列表名字重复(覆盖所有调用路径)
  if (!customPresets_.empty()) {
    const std::string base = cp.name;
    for (int n = 2;; n++) {
      bool dup = false;
      for (auto &e : customPresets_)
        if (e.name == cp.name) { dup = true; break; }
      if (!dup) break;
      char buf[144]; // 128(自动命名上限)+序号+余量
      snprintf(buf, sizeof(buf), "%s%02d", base.c_str(), n);
      cp.name = buf;
    }
  }
  cp.settings = getSettings();
  cp.settings.preset =
      (int)PresetEffect::CustomPresetBase + (int)customPresets_.size();
  customPresets_.push_back(cp);
  return cp.settings.preset;
}

// #2432需求2: 导入向导专用 — 按显式settings追加预设(非面板捕获)。
// renderUI(owner线程)经importTick调用; settings.selectedTypeName按名绑定
// 动态类型, settingsSave()持久化(settings_ui序列化链L2038)。返回presetId。
// 同一导入类型(ident=selectedTypeName)只保留一个预设: 已存在则同步参数
// 返回已有id(保留name与槽位编号), 不追加。
int ParticleUI::addImportedPreset(const char *name, const ParticleSettings &s) {
  const std::string &ident = s.selectedTypeName;
  if (!ident.empty()) {
    for (auto &cp : customPresets_) {
      if (cp.settings.selectedTypeName != ident) continue;
      int keepId = cp.settings.preset;
      cp.settings = s;
      cp.settings.preset = keepId;
      return keepId;
    }
  }
  CustomPreset cp;
  cp.name = (name && *name) ? name : _(u8"导入模型");
  cp.settings = s;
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
      // 导入类型预设(selectedTypeName非空): 删除联动抹除导入记录
      const std::string importIdent =
          customPresets_[idx].settings.selectedTypeName;
      customPresets_.erase(customPresets_.begin() + idx);
      // 重新编号后续预设的preset ID
      for (int i = idx; i < (int)customPresets_.size(); i++)
        customPresets_[i].settings.preset =
            (int)PresetEffect::CustomPresetBase + i;
      extern void settingsSave();
      settingsSave();
      if (!importIdent.empty()) {
        particles::importRemoveRecord(importIdent);
        // #2766(风主#13536): 相关粒子立刻清除 — 只删记录/预设时存量粒子
        // 与发射器照常存活继续显示
        purgeImportedTypeLive(importIdent);
      }
    }
  }
}

// 导入类型清场: 杀该类型全部在飞粒子(killType按emitter.type逐id排队,
// 类型注销残留场景同覆盖)+移除双系统该类型发射器。owner线程GL域。
void ParticleUI::purgeImportedTypeLive(const std::string &ident) {
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this, ident] { purgeImportedTypeLive(ident); });
  if (ident.empty()) return;
  auto &reg = ParticleRegistry::instance();
  const int ty = reg.typeByName(ident);   // -1=类型已注销(残留发射器场景)
  // 匹配: 注册在册比对id; 已注销按registry类型名(残留emitter.type指向
  // 死id, typeName(emType)对无效类型返回空串不命中其他ident)
  auto matchType = [&](int emType) {
    if (emType < 0) return false;
    if (ty >= 0) return emType == ty;
    return reg.typeName(emType) == ident;
  };
  // 收集命中发射器(偏移id域, ParticleUI视角; 双系统分派)
  std::vector<int> killRaw[2];   // [0]=主系统原始id, [1]=FS系统原始id
  std::vector<int> hitIds;       // 偏移id(面板跟踪擦除用)
  auto collect = [&](int id) {
    ParticleSystem *sys = sysForId(id);
    if (!sys) return;
    int raw = fsIsFsId(id) ? fsRawId(id) : id;
    if (raw < 0 || raw >= sys->getEmitterCount()) return;
    if (matchType(sys->getEmitter(raw).type)) {
      killRaw[fsIsFsId(id) ? 1 : 0].push_back(raw);
      hitIds.push_back(id);
    }
  };
  for (int id : emitterIds_) collect(id);
  for (const auto &g : slotEmitterGroups_)
    for (int id : g) collect(id);
  // 1) 立即杀在飞粒子 — 按类型排队杀(覆盖无发射器存量; 每个命中
  //    emitter.type逐id入队, 注销残留的类型id同样有效)
  if (g_particleSystem)
    for (int raw : killRaw[0])
      g_particleSystem->killTypeParticles(raw);
  if (g_particleSystemFS)
    for (int raw : killRaw[1])
      g_particleSystemFS->killTypeParticles(raw);
  if (ty >= 0) {   // 注册在册: 兜底杀该类型一切存量(含无发射器手动出生)
    if (g_particleSystem) g_particleSystem->killTypeParticles(ty);
    if (g_particleSystemFS) g_particleSystemFS->killTypeParticles(ty);
  }
  // 2) 移除发射器(双系统) + 面板跟踪列表同步擦除
  for (int id : hitIds) {
    ParticleSystem *sys = sysForId(id);
    if (sys) sys->removeEmitter(fsIsFsId(id) ? fsRawId(id) : id);
  }
  if (!hitIds.empty()) {
    for (int id : hitIds)
      emitterIds_.erase(std::remove(emitterIds_.begin(), emitterIds_.end(), id),
                        emitterIds_.end());
    for (auto &g : slotEmitterGroups_)
      for (int id : hitIds)
        g.erase(std::remove(g.begin(), g.end(), id), g.end());
    syncCurrentSlotEmitters();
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

// (#2361五轮) 鼠标交互链诊断 — mousesample统一源/scope矩形/面板吸引滑条(rpc消费)
std::string ParticleUI::mouseDiagJson() const {
  const auto& msmp = mousesample::get();
  float l = 0, t = 0, r = 0, b = 0;
  getScopeRect(l, t, r, b);
  char buf[320];
  snprintf(buf, sizeof buf,
           "{\"msValid\":%s,\"smX\":%.1f,\"smY\":%.1f,\"tick\":%d,"
           "\"leftDown\":%s,\"scope\":[%.0f,%.0f,%.0f,%.0f],\"inside\":%s,"
           "\"attractSlider\":%.3f}",
           msmp.valid ? "true" : "false", msmp.smX, msmp.smY, msmp.tick,
           msmp.leftDown ? "true" : "false", l, t, r, b,
           (msmp.smX >= l && msmp.smX <= r && msmp.smY >= t && msmp.smY <= b)
               ? "true"
               : "false",
           mouseAttract_);
  return std::string(buf);
}

// ============================================================================
// #2503 鼠标扫掠轨迹可视化 — 风主令#11682/#11698: RPC/Lua API, CPU与GPU分层
// 独立开关, 默认不显示。
//   捕获 sweepDebugCapture() 在 ps->update() 后主线程调用(主系统/FS实例);
//   绘制 drawSweepDebugOverlay() 由 renderer 每帧调用(ImGui前景层)。
//   开关(单一真值=两个atomic, 三路等价控制):
//     ① RPC   particle.sweep_debug {on:0/1, cpu:0/1, gpu:0/1}
//     ② Lua   fcc.env_set("particle.sweepDebug.cpu"/".gpu", true/false)
//     ③ HTTP  GET/POST /env particle.sweepDebug.cpu/.gpu
// ============================================================================
std::atomic<bool> g_sweepDebugCpu{false};
std::atomic<bool> g_sweepDebugGpu{false};
SweepDebugSnap g_sweepDebug[2];

// Env字段注册(首次绘制时一次性; draw在主线程首帧即跑, 早于任何外部写入)
static void ensureSweepDebugEnv() {
    static bool done = false;
    if (done) return;
    done = true;
    auto& e = Env::instance();
    e.registerBool("particle.sweepDebug.cpu",
        [] { return g_sweepDebugCpu.load(std::memory_order_relaxed); },
        [](bool v) { g_sweepDebugCpu.store(v, std::memory_order_relaxed); },
        "#2503 CPU鼠标轨迹显示: 青=光标真值 绿=CPU轨迹环(上传GPU内容) "
        "红点=raw 黄点=平滑");
    e.registerBool("particle.sweepDebug.gpu",
        [] { return g_sweepDebugGpu.load(std::memory_order_relaxed); },
        [](bool v) { g_sweepDebugGpu.store(v, std::memory_order_relaxed); },
        "#2503 GPU判定轨迹显示: 品红=旧y·ca链 白=渲染表观位域(persp) "
        "橙=旧正交域(错位对照)");
}

// 捕获(主线程): idx 0=主系统(图片区) 1=FS实例(整屏)
static void sweepDebugCapture(int idx, ParticleSystem* ps, float scopeCx,
                              float scopeCy, float kx, float ky, bool flipH) {
    if ((!g_sweepDebugCpu.load(std::memory_order_relaxed) &&
         !g_sweepDebugGpu.load(std::memory_order_relaxed)) || !ps)
        return;
    SweepDebugSnap& s = g_sweepDebug[idx];
    const Environment& env = ps->getEnvironment();
    const double now = platformGetTime();
    s.t = now;
    ps->getSweepRing(s.ring, now);
    s.rawX = env.cursorRawX;  s.rawY = env.cursorRawY;
    s.smX  = env.mouseWorldX; s.smY  = env.mouseWorldY;
    s.scopeCx = scopeCx; s.scopeCy = scopeCy;
    s.kx = (kx > 0.1f) ? kx : 1.0f;
    s.ky = (ky > 0.1f) ? ky : 1.0f;
    int rw = 0, rh = 0; ps->getScreenSize(rw, rh);
    s.rtW = (float)rw; s.rtH = (float)rh;
    int ww = 0, wh = 0; ps->getWorldScreenSize(ww, wh);
    s.worldW = (float)ww; s.worldH = (float)wh;
    s.flipH = flipH;
    s.boundMinX = env.boundMinX; s.boundMinY = env.boundMinY;
    s.boundMaxX = env.boundMaxX; s.boundMaxY = env.boundMaxY;
    s.mouseInside = env.mouseInside;
    s.viewAngleGlobal = ps->getViewAngle();
    // 光标屏幕轨迹(真值): raw屏幕坐标, 环形96点每帧一点
    {
        const auto& ms = mousesample::get();
        if (ms.valid) {
            s.hx[s.hHead] = ms.rawX; s.hy[s.hHead] = ms.rawY;
            s.ht[s.hHead] = (float)now;
            s.hHead = (s.hHead + 1) % 96;
            if (s.hN < 96) s.hN++;
        }
    }
    // 气球域样本+家族发射器viewAngle: ~每64帧回读一次(全池dump重, 勿高频)
    static int sDumpTick[2] = {0, 0};
    if ((++sDumpTick[idx] & 63) != 1) return;
    const auto ems = ps->getEmitters();
    s.famViewN = 0;
    for (const auto& em : ems) {
        if (em.type != 2) continue;
        bool dup = false;
        for (int i = 0; i < s.famViewN && !dup; i++)
            dup = (s.famViewAngle[i] == em.viewAngle);
        if (!dup && s.famViewN < 4) s.famViewAngle[s.famViewN++] = em.viewAngle;
    }
    std::vector<float> d;
    int nTot = 0;
    int n = ps->dumpFishDiagnostics(d, 2, 600, &nTot);
    s.balN = 0; s.balT = now;
    for (int i = 0; i < n && s.balN < 48; i++) {
        const float* p = &d[(size_t)i * 32];
        if (p[7] <= 0.05f) continue;       // 与b2b_pop判据同(life>0.05)
        if (p[20] < -0.5f) continue;       // extra.y<0=直生子粒子不经判定
        float vrt = p[17] - 22.0f;
        bool bub = (vrt >= 8.5f && vrt < 9.5f);
        bool bal = (vrt >= 5.5f && vrt < 8.5f);
        if (!bub && !bal) continue;
        int emId = (int)(p[20] + 0.5f);
        float va = (emId >= 0 && emId < (int)ems.size())
                       ? ems[emId].viewAngle : s.viewAngleGlobal;
        SweepDebugBalloon& b = s.bal[s.balN++];
        b.x = p[0]; b.y = p[1]; b.z = p[2]; b.size = p[3];
        b.variant = (int)(vrt + 0.5f);
        b.isBubble = bub; b.emId = emId; b.va = va;
    }
}

// 绘制(主线程) — 颜色图例:
//   青=raw光标屏幕轨迹(真值)  绿=CPU轨迹环逆映射(应与青重合=映射/上传正确)
//   品红=旧GPU判定链(y·ca旋转, 对照; 新判定=光标位, 与青/绿重合)
//   白圈=气球/泡泡渲染表观位(persp后, 应贴住画面可见气球)
//   橙圈=旧正交命中域(无persp; 与白圈错位=漏判根因直观展示)
//   红点=cursorRaw本帧  黄点=平滑mouseWorld本帧
void drawSweepDebugOverlay() {
    ensureSweepDebugEnv();
    const bool showCpu = g_sweepDebugCpu.load(std::memory_order_relaxed);
    const bool showGpu = g_sweepDebugGpu.load(std::memory_order_relaxed);
    if (!showCpu && !showGpu) return;
    const double now = platformGetTime();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    static const char* kNames[2] = {"MAIN", "FS"};
    float hudY = 40.0f;
    for (int idx = 0; idx < 2; idx++) {
        const SweepDebugSnap& s = g_sweepDebug[idx];
        if (s.t <= 0.0 || now - s.t > 0.5) continue;
        const float A = (idx == 0) ? 1.0f : 0.7f;
        auto toScr = [&](float wx, float wy) {
            return ImVec2(s.scopeCx + wx / s.kx, s.scopeCy - wy / s.ky);
        };
        auto angOf = [](float t) {
            t = std::clamp(t, 0.0f, 1.0f);
            return (t < 0.5f) ? (1.5707963f * (1.0f - t * 2.0f))
                              : (-1.5707963f * (t - 0.5f) * 2.0f);
        };
        // ===== CPU层(showCpu) =====
        // 1) 青: raw光标屏幕轨迹(1.5s渐隐)
        if (showCpu) {
            ImVec2 prev{}; bool has = false;
            int start = (s.hN < 96) ? 0 : s.hHead;
            for (int i = 0; i < s.hN; i++) {
                int j = (start + i) % 96;
                float age = (float)now - s.ht[j];
                if (age > 1.5f) { has = false; continue; }
                ImVec2 cur(s.hx[j], s.hy[j]);
                int a = (int)(220 * A * (1.0f - age / 1.5f));
                if (has) dl->AddLine(prev, cur, IM_COL32(0, 235, 235, a), 2.5f);
                prev = cur; has = true;
            }
        }
        // 2) 绿: CPU轨迹环(=上传uMouseTrail内容)逆映射回屏幕
        if (showCpu) {
            ImVec2 pv{}; bool hp = false;
            for (int i = 0; i < 8; i++) {
                const float* tr = s.ring[i];
                if (tr[2] < 0.5f || tr[3] > 1.0f) { hp = false; continue; }
                ImVec2 cur = toScr(tr[0], tr[1]);
                if (hp) dl->AddLine(pv, cur, IM_COL32(60, 255, 60, (int)(210 * A)), 2.0f);
                dl->AddCircleFilled(cur, 3.5f, IM_COL32(60, 255, 60, (int)(230 * A)));
                if (tr[2] < 1.5f) { pv = cur; hp = true; } else hp = false;
            }
        }
        // ===== GPU层(showGpu) =====
        // 3) 品红: 旧GPU判定链(y·ca旋转) — 全局+fam视角各一条
        if (showGpu) {
            float vas[5]; int nv = 0;
            vas[nv++] = s.viewAngleGlobal;
            for (int i = 0; i < s.famViewN && nv < 5; i++) vas[nv++] = s.famViewAngle[i];
            for (int v = 0; v < nv; v++) {
                float ca = std::cos(angOf(vas[v]));
                ImVec2 pv{}; bool hp = false;
                for (int i = 0; i < 8; i++) {
                    const float* tr = s.ring[i];
                    if (tr[2] < 0.5f || tr[3] > 1.0f) { hp = false; continue; }
                    ImVec2 cur = toScr(tr[0], tr[1] * ca);
                    if (hp) dl->AddLine(pv, cur, IM_COL32(255, 60, 255, (int)(120 * A)), 1.5f);
                    dl->AddCircleFilled(cur, 2.0f, IM_COL32(255, 60, 255, (int)(150 * A)));
                    if (tr[2] < 1.5f) { pv = cur; hp = true; } else hp = false;
                }
            }
        }
        // 4) 气球域: 白圈=渲染表观位(旋转+透视, 与VS同式) 橙圈=旧正交域
        if (showGpu) {
            float f = 2.0f * std::max(s.worldH, s.rtH);
            float rtK = s.rtH / 1080.0f;
            for (int i = 0; i < s.balN; i++) {
                const SweepDebugBalloon& b = s.bal[i];
                float ang = angOf(b.va);
                float ca = std::cos(ang), sa = std::sin(ang);
                float caC = std::max(ca, 0.25f);
                float z2 = b.y * sa + b.z * ca;
                float persp = f / std::max(f - z2, 0.08f * f);
                float rPx = std::max(b.size, 3.0f) * rtK;
                float rx, ry, cy0, offY;
                if (b.isBubble) {
                    rx = ry = std::max(rPx, 12.0f * rtK);
                    cy0 = b.y * ca - b.z * sa; offY = 0.0f;
                } else {
                    rx = rPx * 0.63f; ry = rPx * 0.84f * caC;
                    cy0 = b.y * ca - b.z * sa; offY = rPx * 0.18f;
                }
                ImVec2 c1 = toScr(b.x * persp, (cy0 + offY) * persp);
                dl->AddEllipse(c1, ImVec2(rx * persp / s.kx, ry * persp / s.ky),
                               IM_COL32(255, 255, 255, (int)(200 * A)), 0.0f, 24, 1.8f);
                ImVec2 c2 = toScr(b.x, cy0 + offY);
                dl->AddEllipse(c2, ImVec2(rx / s.kx, ry / s.ky),
                               IM_COL32(255, 150, 40, (int)(170 * A)), 0.0f, 24, 1.2f);
            }
        }
        // 5) 红点=cursorRaw本帧  黄点=平滑mouseWorld本帧 (CPU层)
        if (showCpu) {
            dl->AddCircleFilled(toScr(s.rawX, s.rawY), 5.0f, IM_COL32(255, 60, 60, 240));
            dl->AddCircleFilled(toScr(s.smX, s.smY), 4.0f, IM_COL32(255, 220, 40, 220));
        }
        // 6) HUD
        char fam[64] = "";
        for (int i = 0; i < s.famViewN && i < 4; i++)
            snprintf(fam + strlen(fam), sizeof(fam) - strlen(fam), "%s%.2f",
                     i ? "/" : "", s.famViewAngle[i]);
        char buf[704];
        snprintf(buf, sizeof buf,
            "[%s #2503 sweep-debug] rt=%.0fx%.0f k=%.2f/%.2f scope=(%.0f,%.0f) "
            "world=%.0fx%.0f f=%.0f | view global=%.2f ca=%.2f fam=[%s] "
            "inside=%d flip=%d\n  bounds=[%.0f..%.0f]x[%.0f..%.0f] bal=%d(%.1fs前) "
            "| 青=光标真值 绿=CPU环 品红=旧判定y*ca 白=渲染位(persp) 橙=旧域 "
            "红点=raw 黄点=平滑",
            kNames[idx], s.rtW, s.rtH, s.kx, s.ky, s.scopeCx, s.scopeCy,
            s.worldW, s.worldH, 2.0f * std::max(s.worldH, s.rtH),
            s.viewAngleGlobal, std::cos(angOf(s.viewAngleGlobal)), fam,
            s.mouseInside ? 1 : 0, s.flipH ? 1 : 0,
            s.boundMinX, s.boundMaxX, s.boundMinY, s.boundMaxY,
            s.balN, (float)(now - s.balT));
        ImVec2 ts = ImGui::CalcTextSize(buf);
        dl->AddRectFilled(ImVec2(8, hudY), ImVec2(12 + ts.x, hudY + ts.y + 4),
                          IM_COL32(0, 0, 0, 150), 4.0f);
        dl->AddText(ImVec2(10, hudY + 2),
                    idx == 0 ? IM_COL32(255, 255, 255, 230)
                             : IM_COL32(190, 220, 255, 210),
                    buf);
        hudY += ts.y + 10.0f;
    }
}

// === 固定发射位置十字星图标 (多slot) ===
bool ParticleUI::isEmitIconVisible() const {
  // 显示条件: 粒子面板打开 && 图片已加载 (具体每个slot是否画由emitIconScreenPos判定)
  return showUI_ && g_viewer.dimsLoaded;
}

// 图标遍历的slot总数 — 持久化列表为准。删除最后一个slot后列表空,
// currentSlot_被钳制回0(越界), 若按 max(slotCount, currentSlot_+1) 遍历会
// 用面板残留值画出无粒子对应的幽灵十字光标(#2672)。
int ParticleUI::emitIconSlotCount() const {
  std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
  const auto &vec = g_overlay.imageParticles;
  auto it = vec.find(g_overlay.currentImage);
  return (it == vec.end()) ? 0 : (int)it->second.size();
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
  // 其他slot的持久化值 (可从粒子GL线程调用 → 互斥)
  std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
  const auto &vec = g_overlay.imageParticles;
  auto it = vec.find(g_overlay.currentImage);
  int n = (it != vec.end()) ? (int)it->second.size() : 0;
  // 当前编辑slot的面板实时值(可能尚未写回) — 仅当该slot真实存在才计入,
  // 空列表时面板成员是删除后的残留值(#2672), 虚扩margin会让无粒子边界外扩
  if (currentSlot_ >= 0 && currentSlot_ < n) {
    if (emitPositionMode_ == 4)
      best = std::clamp(emitRadius_, 0.0f, 1.0f) * base;
    n = currentSlot_; // currentSlot已用面板值, 跳过持久化副本
  }
  for (int i = 0; i < n; i++) {
    const ParticleSettings &s = it->second[i];
    if (s.emitPositionMode == 4) {
      float r = std::clamp(s.emitRadius, 0.0f, 1.0f) * base;
      if (r > best)
        best = r;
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
  // 遍历真实slot(持久化列表) — currentSlot_越界(列表空)不再有幽灵图标可命中,
  // 否则无粒子时该位置左键被拖拽吃掉(#2672)
  int count = emitIconSlotCount();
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
// 每格±0.03 (0~1约33格, 精细); fine(Shift按下)=1像素步进(1/scope归一);
// 同步面板滑条成员+emitter圆盘(原地更新不重发射)
void ParticleUI::emitIconScroll(int dir, bool fine) {
  if (!emitIconDragging_ || dir == 0)
    return;
  float scope = (std::max)(scopeW_, scopeH_);
  float stepR = (fine && scope > 0.0f) ? 1.0f / scope : 0.03f;
  emitRadius_ = std::clamp(emitRadius_ + (dir > 0 ? stepR : -stepR), 0.0f,
                           1.0f);
  emitIconScrollActive_ = true;
  // 流光·光影(sv0): 半径=光照范围 — paramSize_/sizeOverride为半径派生量
  // (滑条/重建/加载同式), VS每帧实时读emitter表 → 光照范围当帧跟随
  bool sv0 = selectedType_ == (int)ParticleType::Spark && paramTexIdx_ == 1;
  if (sv0)
    paramSize_ = sparkLightHalfRadius(emitRadius_, scopeW_, scopeH_);
  if (!emitterIds_.empty() && g_particleSystem) {
    float er = emitRadius_ * (std::max)(scopeW_, scopeH_);
    for (int id : emitterIds_) {
      EmitterConfig *emp = emById(id); // 路由
      if (!emp)
        continue;
      EmitterConfig &em = *emp;
      if (sv0) {
        // 光照半径px=2×sizeOverride=er; 出生恒精确点(shape/sizeX不动)
        em.sizeOverride = paramSize_;
      } else if (er > 0.5f) {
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

// #12295 摆放域判定: 叶0/花瓣1/轻飘物2/纸片3 + 动态mesh域(behaviorOf≥18:
// 器物/导入3D模型/碎片 — 行为域别名与内置叶族区间同构, 见cs_emit注释)
static bool isPlacementDomainType(int type) {
  if (type >= 0 && type < (int)ParticleType::Count)
    return type <= (int)ParticleType::Paper;
  int bev = ParticleRegistry::instance().behaviorOf(type);
  return bev <= (int)ParticleType::Paper || bev >= (int)ParticleType::Count;
}

// #12295 摆放模式默认值重断言: 面板已处于「固定位置」(mode4)时, 类型切换
// (applyTypeDefaults)/变体切换会写回新类型默认粒数/寿命/位置半径(如器物
// 12/叶50) — 摆放语义默认必须事后重断言(计数1/寿命30顶格/居中/半径0),
// 否则出现"12个冻结粒子叠中心"。仅用于默认值应用路径(类型/变体/模式切换),
// 预设与持久化加载(applySettings)禁调 — 用户保存值优先。
void ParticleUI::reassertPlacementDefaults() {
  if (emitPositionMode_ == 4 && isPlacementDomainType(selectedType_)) {
    particleCount_ = 1;
    paramLife_ = 30.0f;
    emitPosX_ = 0.5f;
    emitPosY_ = 0.5f;
    emitRadius_ = 0.0f;
  }
}

// #12295/#2764 固定位置(mode4)十字标记悬浮(非拖拽)滚轮=缩放, 全类型统一:
// 彩虹(sv10)=缩放彩虹圆半径(发射半径0~1, ±0.03/格与拖拽滚轮同款;
// shift=1像素步进=1/max(scope)归一), emitter DiskXY原地更新(彩虹弧当帧
// 跟随); 其余类型=缩放粒子大小paramSize_ — 冻结静物由物理pin块每帧
// 同步posSize.w=lifeParams.z×sizeScale → sizeOverride实时生效(GPU当帧),
// shift=单像素步进(1单位), 普通≈6%(下限2). 返回true=消费.
// 命中非当前slot时先走BeginDrag切换链(与左键/右键一致, 作用于所见slot).
bool ParticleUI::emitIconHoverWheel(int dir, bool shift, float mx, float my) {
  if (dir == 0)
    return false;
  int hit = emitIconHitAll(mx, my);
  if (hit < 0)
    return false;
  if (hit != currentSlot_) { // 悬停其他slot图标: 滚轮作用于该slot
    emitIconBeginDrag(hit);
    emitIconDragging_ = false;
  }
  bool rbIcon = selectedType_ == (int)ParticleType::Spark &&
                paramTexIdx_ == 10 && emitPositionMode_ == 4;
  if (rbIcon) {
    float stepRb = shift ? 1.0f / (std::max)(scopeW_, scopeH_) : 0.03f;
    emitRadius_ = std::clamp(emitRadius_ + (dir > 0 ? stepRb : -stepRb),
                             0.0f, 1.0f);
    float er = emitRadius_ * (std::max)(scopeW_, scopeH_);
    if (er > 0.5f) {
      for (int id : emitterIds_) {
        EmitterConfig *emp = emById(id);
        if (!emp)
          continue;
        emp->shape = EmitterShape::DiskXY;
        emp->sizeX = er;
        emp->sizeY = er;
        emp->sizeZ = 40.0f;
      }
    }
    return true;
  }
  float step = shift ? 1.0f : (std::max)(2.0f, paramSize_ * 0.06f);
  const bool meteor = selectedType_ == (int)ParticleType::Spark && paramTexIdx_ == kMeteorPanelIndex;
  paramSize_ = std::clamp(paramSize_ + (dir > 0 ? step : -step),
                          meteor ? 0.0f : 0.1f, meteor ? kMeteorSizeMax : 1000.0f);
  applyCustomParamsToEmitters(emitterIds_); // sizeOverride实时 → pin块同步
  return true;
}

// #12295/#2764 固定位置(mode4)十字标记右键按下=开始旋转拖拽, 全类型统一
// (非当前slot自动切换; 图标仅mode4绘制, 命中slot必为固定位置). 复用
// emitIconBeginDrag的slot切换链后立即复位LMB拖拽标志(只借切换语义).
// 语义分流在emitIconRotateBy: 彩虹(sv10)=弧中心方位; 摆放域冻结=
// placeYaw/Pitch实时姿态; 其余类型placeYaw/Pitch暂存(视觉待冻结生效).
bool ParticleUI::emitIconRotateStart(int slot) {
  if (slot < 0)
    return false;
  emitIconBeginDrag(slot); // slot切换 + emitIconDragging_=true
  emitIconDragging_ = false; // 右键旋转不走位置拖拽
  emitIconScrollActive_ = false;
  emitIconRotating_ = true;
  return true;
}

// #12295 摆放旋转拖拽: dx/dy像素增量 → placeYaw_/Pitch_弧度 + emitter原地更新
// (pin块每帧同步GPU extra2.xy/rotation.xy). 0.0075rad/px≈0.43°/px;
// shift=×0.25微步进(单像素级); pitch钳±1.55rad(±89°, 防翻越极点镜像).
// #12378 彩虹: dx→viewAngle_(弧中心方位0~1, 右拖顺时针+; k=0.0075/2π
// ≈0.00119/px与器物同角速度) — dy无语义(2D方位单轴), emitter原地更新
// 彩虹弧当帧跟随.
// #14817 火焰: dx→喷射方向vfxE(0~360°, 0=上/顺时针, 0.43°/px与摆放同角
// 速度; shift=×0.25微步进) — 实时通道: emitter.vfxE(emitParams.w)每帧
// 上传, VS实时读旋转画布朝向, 火焰绕发射位置坐标旋转(根锚=基底).
void ParticleUI::emitIconRotateBy(float dx, float dy, bool fine) {
  if (!emitIconRotating_)
    return;
  bool rbIcon = selectedType_ == (int)ParticleType::Spark &&
                paramTexIdx_ == 10 && emitPositionMode_ == 4;
  if (rbIcon) {
    constexpr float kVaPerPx = 0.0075f / 6.2831853f;
    float k = fine ? kVaPerPx * 0.25f : kVaPerPx;
    viewAngle_ = std::clamp(viewAngle_ + dx * k, 0.0f, 1.0f);
    if (!emitterIds_.empty() && g_particleSystem) {
      for (int id : emitterIds_) {
        EmitterConfig *emp = emById(id);
        if (emp)
          emp->viewAngle = viewAngle_;
      }
    }
    return;
  }
  // #14817 火焰固定位置: 右键旋转=喷射方向(vfxE) — 绕发射位置实时旋转
  if (selectedType_ == (int)ParticleType::Fire && emitPositionMode_ == 4) {
    constexpr float kDegPerPx = 0.43f;  // 同摆放0.0075rad/px角速度
    float k = fine ? kDegPerPx * 0.25f : kDegPerPx;
    vfxE_ = std::fmod(vfxE_ + dx * k + 360.0f, 360.0f);
    if (vfxE_ < 0.0f) vfxE_ += 360.0f;
    // 同步emitter: vfxE→emitParams.w(VS实时旋转) + dirX/dirY(发射初速
    // 方向, 同「喷射方向」滑条路径4619)
    float jetRad = vfxE_ * 3.14159265f / 180.0f;
    if (!emitterIds_.empty() && g_particleSystem) {
      for (int id : emitterIds_) {
        EmitterConfig *emp = emById(id); // 路由(mode4恒主系统)
        if (!emp)
          continue;
        if (emp->type != (int)ParticleType::Fire)
          continue;
        emp->vfxE = vfxE_;
        emp->dirX = sinf(jetRad);
        emp->dirY = cosf(jetRad);
      }
    }
    return;
  }
  constexpr float kRadPerPx = 0.0075f;
  float k = fine ? kRadPerPx * 0.25f : kRadPerPx;
  placeYaw_ += dx * k;
  placePitch_ = std::clamp(placePitch_ + dy * k, -1.55f, 1.55f);
  if (!emitterIds_.empty() && g_particleSystem) {
    for (int id : emitterIds_) {
      EmitterConfig *emp = emById(id); // 路由(mode4恒主系统, 防御统一)
      if (!emp)
        continue;
      emp->placeYaw = placeYaw_;
      emp->placePitch = placePitch_;
    }
  }
}

// ============================================================================
// (#3119) GPU段真值探针 — update()/render()段GPU耗时独立测量。
// 现有体系不可信根因: gpuprof ring(槽query跨帧复用, 非粒子帧未重发End()
// →GetData返回16帧前陈旧时间戳, 3s窗段均值被混叠污染)与GPU_DBG ring
// (collected后无重置的僵尸entry, 值冻结/陈旧)。本探针铁律:
//   每次测量新建 query 对(独立DISJOINT+ts对), 读后即弃(Release),
//   杜绝任何陈旧复用路径; 16粒子帧轮换异步回读(≈0.3s, GPU积压安全余量);
//   2s窗口 dbgPrint [segGPU] avg/max/min/n。env FCC_UPDGPU=1, 关闭=零影响。
// ============================================================================
namespace {
constexpr int kSegProbeN = 16;
// (#3119) 段GPU统计(每段独立实例, 修复probe成员函数static共享污染bug)
struct SegStats {
    double sum = 0, mx = 0, mn = 1e9, winT = 0;
    int n = 0;
    bool started = false;
    void accum(double ms, const char* name) {
        sum += ms;
        if (ms > mx) mx = ms;
        if (ms < mn) mn = ms;
        n++;
        if (!started) {
            started = true;
            winT = platformGetTime();
        }
        double now = platformGetTime();
        if (now - winT >= 2.0) {
            LOGD("[segGPU] %s avg=%.3f max=%.3f min=%.3f n=%d\n",
                     name, sum / n, mx, mn, n);
            sum = 0;
            mx = 0;
            mn = 1e9;
            n = 0;
            winT = now;
        }
    }
};
struct GpuSegProbe {
    ID3D11Query* dj = nullptr;   // 独立DISJOINT(取频率+一致性)
    ID3D11Query* t0 = nullptr;   // 段组首(队列深度qd基准: t0→tb)
    ID3D11Query* tb = nullptr;   // 段首timestamp
    ID3D11Query* te = nullptr;   // 段尾timestamp
    bool issued = false;
    void release() {
        if (dj) dj->Release();
        if (t0) t0->Release();
        if (tb) tb->Release();
        if (te) te->Release();
        dj = t0 = tb = te = nullptr;
        issued = false;
    }
    ~GpuSegProbe() { release(); }
    void begin(bool withT0 = false) {
        release();   // 覆盖未收割旧探针(积压时数据作废)
        if (!g_dx11.device || !g_dx11.context) return;
        D3D11_QUERY_DESC ts = {};
        ts.Query = D3D11_QUERY_TIMESTAMP;
        D3D11_QUERY_DESC dd = {};
        dd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        if (FAILED(g_dx11.device->CreateQuery(&dd, &dj)) ||
            FAILED(g_dx11.device->CreateQuery(&ts, &tb)) ||
            FAILED(g_dx11.device->CreateQuery(&ts, &te)) ||
            (withT0 && FAILED(g_dx11.device->CreateQuery(&ts, &t0)))) {
            release();
            return;
        }
        g_dx11.context->Begin(dj);
        if (t0) g_dx11.context->End(t0);
        g_dx11.context->End(tb);
    }
    void end() {
        if (!dj || !te) return;
        g_dx11.context->End(te);
        g_dx11.context->End(dj);
        issued = true;
    }
    // 就绪则收割(段ms+队列深度qdMs)并释放query; 未就绪保留原query下帧再试
    bool poll(SegStats& st, const char* name, double* qdMs = nullptr,
              double* msOut = nullptr) {
        if (!issued || !dj || !tb || !te || !g_dx11.context) return false;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d = {};
        if (g_dx11.context->GetData(dj, &d, sizeof d, 0) != S_OK) return false;
        issued = false;
        UINT64 b = 0, t = 0, z = 0;
        bool ok = !d.Disjoint && d.Frequency &&
                  g_dx11.context->GetData(tb, &b, sizeof b, 0) == S_OK &&
                  g_dx11.context->GetData(te, &t, sizeof t, 0) == S_OK && t >= b;
        if (ok) {
            double ms =
                (double)(__int64)(t - b) * 1000.0 / (double)d.Frequency;
            st.accum(ms, name);
            if (msOut) *msOut = ms;
            if (qdMs) {
                if (t0 &&
                    g_dx11.context->GetData(t0, &z, sizeof z, 0) == S_OK &&
                    b >= z)
                    *qdMs =
                        (double)(__int64)(b - z) * 1000.0 / (double)d.Frequency;
                else
                    *qdMs = -1.0;
            }
        }
        release();
        return true;
    }
};
const bool g_segProbeOn = [] {
    const char* e = getenv("FCC_UPDGPU");
    return e && e[0] == '1';
}();
// (#3119) 逐帧raw打印(FCC_UPDGPUF=1): upd段GPU ms + 队列深度qd + CPU墙钟
// — 定位0.2ms~7.7ms方差机制(队列积压 vs GPU降频 vs 串行dispatch开销)
const bool g_segProbeF = [] {
    const char* e = getenv("FCC_UPDGPUF");
    return e && e[0] == '1';
}();
GpuSegProbe g_segUpd[kSegProbeN];
GpuSegProbe g_segRnd[kSegProbeN];
int g_segUpdWr = 0;
int g_segRndWr = 0;
SegStats g_statUpd;
SegStats g_statRnd;
}  // namespace

void ParticleUI::updateAndRender(float dt) {
  // 延迟GPU操作: 在GL context内执行killAllParticles
  // (即使当前slot未激活也要执行)
  if (pendingKillAll_) {
    if (g_particleSystem)
      g_particleSystem->killAllParticles();
    pendingKillAll_ = false;
  }

  // 在GL上下文中flush待上传的按需贴图 (ensureSlots标记的CPU端贴图)
  // (#2654) 统一泵入口: 媒体播放期按字节预算行带流式(不抢主线程帧时间/驱动带宽),
  // 非媒体期64槽快传。#2269 限量分帧语义不变。
  flushAtlasUploadsForFrame();

  // 多slot: 只要任一slot仍有发射器就继续更新 (数据在场即激活, #10227)
  // 否则切换到其它slot编辑时, 其它正在发射的配置也会全部停更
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
    // F#2173 DX桥: 碰撞/场景bg SRV挂粒子系统t36(physics)/t33(render)
    g_particleSystem->setCollisionSrvDX(g_collisionSystem->collisionSrvDX());
  }
  g_particleSystem->setPerlinNormalTex(g_particleTextures->getPerlinNormalTex());
  // F#2173 DX桥: 图集t32 + Perlin法线t36(render mesh pass)
  g_particleSystem->setAtlasSrvDX(g_particleTextures->atlasSrvDX());
  g_particleSystem->setPerlinNormalSrvDX(g_particleTextures->perlinSrvDX());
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
  // 粒子面板风已废除 — 微风/声浪/全局风在下方外部风写入块统一处理
  g_particleSystem->setViewAngle(viewAngle_);

  // === 视图增量: ImageArea FBO=图片AABB → 平移由 DX 叠加矩形承担, 世界内仅缩放
  // === 注意: 微风/声浪/全局风必须在 syncAllEmitterTransforms 之后、update 之前写入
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
  // 切换(F键三态: 全屏/原始尺寸/恢复, toggleFullscreen直接改写base)与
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
  // 粒子面板风已废除 — 粒子受风统一:
  //   物理受力 = 微风通道(uBreezeWind×breezeScale) + 声浪通道
  //   (uAirwaveWind×airwaveScale) + 外部注入风(windEnv.xy, 天气云风/RPC);
  //   湍流 = 全局湍流(windEnv.z, 微风面板参数);
  //   形态学(纸折态/叶族出生/火焰倾斜) = 全局风等效向量(globalWind*)
  // 微风/声浪分离存储, GPU CS端由uTypeWindScale[type]分别乘breezeScale/airwaveScale
  // 3D水平风(#11549/#11550): X=右, Z=画面深处(直传, 无翻转)
  {
    // 微风力 (breeze通道)
    float bx = getBreezeForceX();
    float bz = getBreezeForceZ();
    // 声浪力 (directWind曲线通道 + clothWind布料通道)
    float ax = getDirectWindForceX() + getClothWindForceX();
    float az = getDirectWindForceZ() + getClothWindForceZ();
    env.breezeWindX = bx;
    env.breezeWindZ = bz;
    env.airwaveWindX = ax;
    env.airwaveWindZ = az;
    // 声浪事件驱动(节律/大音量重低音): 事件当帧置脉冲 → 同帧上传 GPU(行为层响应)
    env.soundRhythmPulse = airwave::g_airwave.getRhythmPulse();
    env.soundDispersePulse = airwave::g_airwave.getDispersePulse();
    env.soundRhythmIdx = (float)(airwave::g_airwave.getRhythmEventIdx() & 0xFFFF);
    env.soundDisperseIdx = (float)(airwave::g_airwave.getDisperseEventIdx() & 0xFFFF);
    env.soundTurnX = airwave::g_airwave.getTurnDirX();
    env.soundTurnY = airwave::g_airwave.getTurnDirY();
    env.soundTurnZ = airwave::g_airwave.getTurnDirZ();
    env.soundTurnHold = airwave::g_airwave.getTurnHold();
    env.soundDirX = airwave::g_airwave.getForceDirX();
    env.soundDirZ = airwave::g_airwave.getForceDirZ();
    env.soundRhythmLive = airwave::g_airwave.getRhythmLive();
    // 全局风等效向量+全局湍流+风向角缓存
    updateGlobalWindEnv(env, 1.0f);
  }

  // 昆虫鼠标交互: 正确的屏幕→世界坐标逆变换
  // VS中camPitch: y2=pos.y*ca-pos.z*sa, z2=pos.y*sa+pos.z*ca
  // 逆变换(假设鼠标在焦点平面z2=0):
  //   worldY = screenY*ca, worldZ = -screenY*sa
  {
    // 统一鼠标源(固定频率平滑,帧率无关,与物理帧率无关); valid=false时回退原始缓存值防非DX路径回归
    const auto& msmp = mousesample::get();
    float mx = msmp.valid ? (float)msmp.smX : (float)g_viewer.lastMouseX;
    float my = msmp.valid ? (float)msmp.smY : (float)g_viewer.lastMouseY;
    // (#12902七②)smX/rawX=屏幕绝对坐标 → 客户区系(getScopeRect=g_viewer
    // 客户区矩形; 云交互mouseScreenToDxPx同款ScreenToClient — 旧版屏幕系
    // 直接减客户区scope中心=窗口位置级恒偏移=烟雾交互不对准鼠标根因;
    // lastMouseX回退=WM_MOUSEMOVE客户区系免转)
    if (msmp.valid) {
      POINT mpt{(LONG)msmp.smX, (LONG)msmp.smY};
      if (g_hwnd && ScreenToClient(g_hwnd, &mpt)) {
        mx = (float)mpt.x;
        my = (float)mpt.y;
      }
    }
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
    // #2503 raw光标同映射(破裂扫掠轨迹专用): 源=未平滑rawX/Y
    // (快扫物理路径1:1, 无τ滞后/削角; 平滑链继续供吸引/驱散力)
    // (#12902七②)rawX同屏幕绝对坐标→客户区系(同上方smX转换)
    float rmx = msmp.valid ? (float)msmp.rawX : (float)g_viewer.lastMouseX;
    float rmy = msmp.valid ? (float)msmp.rawY : (float)g_viewer.lastMouseY;
    if (msmp.valid) {
      POINT rpt{(LONG)msmp.rawX, (LONG)msmp.rawY};
      if (g_hwnd && ScreenToClient(g_hwnd, &rpt)) {
        rmx = (float)rpt.x;
        rmy = (float)rpt.y;
      }
    }
    if (flipMouse)
      rmx = 2.0f * scopeCx - rmx;
    float rmxRel = rmx - scopeCx;
    float rmyRel = scopeCy - rmy;
    // CS物理在RT空间运行(screenW_/H_=RT尺寸), RT≠图片AABB(封顶/量化)时
    // 鼠标屏幕偏移需按 RT/AABB 比例换算到RT空间, 否则昆虫/火焰鼠标交互错位
    {
      float scopeW = std::max(sRight - sLeft, 1.0f);
      float scopeH = std::max(sBottom - sTop, 1.0f);
      float kx = (float)screenW_ / scopeW;
      float ky = (float)screenH_ / scopeH;
      mxRel *= kx;
      myRel *= ky;
      rmxRel *= kx;
      rmyRel *= ky;
    }
    // 2) 鼠标世界坐标 = 屏幕坐标 (CS物理在屏幕空间运行,
    // 视角旋转仅影响VS渲染投影)
    env.mouseWorldX = mxRel;
    env.mouseWorldY = myRel;
    env.cursorRawX = rmxRel;
    env.cursorRawY = rmyRel;
    // 调试覆盖的世界域镜像轴 — 主系统world原点=图像中心→轴0
    env.mouseFlipH = flipMouse;
    env.mouseFlipAxisWorldX = 0.0f;
    // 鼠标在scope内检查
    env.mouseInside = (mx >= sLeft && mx <= sRight && my >= sTop && my <= sBottom);
    // 吸引强度 — 鼠标必须在图片范围内才生效
    float effectiveAttract = env.mouseInside ? mouseAttract_ : 0.0f;
    // 鼠标左键状态 — 鼠标在图片范围内才响应点击/长按
    // 统一按钮读取(替代 GetAsyncKeyState); valid=false时回退异步按键查询防非DX路径回归
    // #10885: msmp.leftDown=图片域语义(物理按下+光标处顶层=本窗口+非UI面板hover) —
    // UI面板上长按滑条/其它程序按住左键不再误触发驱散模式长按转吸引(夺食)
    bool lmbDown = env.mouseInside && (msmp.valid ? msmp.leftDown
                                                  : inputcore::mouseDown(VK_LBUTTON));
    // cooldown计时器(左键散开后10秒内不被吸引)
    static float attractCooldown_ = 0.0f;
    static float lmbHoldTime_ = 0.0f;
    // 左键按下点(raw屏幕像素) — 长按规则要求按下抬起期间鼠标未移动
    // (与input_handler右键长按同规则: 距按下点>dragThreshold即拖动, 取消长按)
    static float s_lmbDownX = 0.0f, s_lmbDownY = 0.0f;
    if (lmbDown && !lmbWasDown_) {
      s_lmbDownX = msmp.valid ? msmp.rawX : (float)g_viewer.lastMouseX;
      s_lmbDownY = msmp.valid ? msmp.rawY : (float)g_viewer.lastMouseY;
    }
    // #10885: 吸引/驱散极性切换时清残留 — 吸引模式的10s cooldown/长按计时
    // 不应带进另一极性(否则驱散模式长按吸引被残留cooldown静默压制10秒)。
    static float s_attractPrev = 0.0f;
    if ((mouseAttract_ > 0.0f) != (s_attractPrev > 0.0f)) {
      attractCooldown_ = 0.0f;
      lmbHoldTime_ = 0.0f;
    }
    s_attractPrev = mouseAttract_;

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
      // === 驱散模式: 左键点击不散开, 长按(>0.3秒且未移动)产生吸引效果 ===
      if (lmbDown && !inCooldown) {
        // 长按规则: 按下抬起期间光标距按下点超过dragThreshold=已拖动,
        // 取消长按判定(与右键长按同规则, 拖动中不再误触长按转吸引)
        float px = msmp.valid ? msmp.rawX : (float)g_viewer.lastMouseX;
        float py = msmp.valid ? msmp.rawY : (float)g_viewer.lastMouseY;
        float moveDist =
            sqrtf((px - s_lmbDownX) * (px - s_lmbDownX) +
                  (py - s_lmbDownY) * (py - s_lmbDownY));
        if (moveDist > g_config.dragThreshold) {
          lmbHoldTime_ = 0.0f; // 已开始拖动, 取消长按判定
        } else {
          lmbHoldTime_ += dt;
          if (lmbHoldTime_ > 0.3f) {
            // 长按: 逐渐增强吸引效果
            effectiveAttract = std::min(lmbHoldTime_ - 0.3f, 1.0f) * 0.8f;
          }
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
  gpuprof::mark("pupd");   // #2527 细分: update段(emit/physics/compact/sort CS)
  if (g_segProbeOn) {      // #3119: update段GPU真值探针
    double msU = -1, qdU = -1;
    if (g_segUpd[(g_segUpdWr + 1) % kSegProbeN].poll(g_statUpd, "upd", &qdU,
                                                     &msU) &&
        g_segProbeF)
      LOGD("[segGPUF] upd=%.3f qd=%.3f\n", msU, qdU);
    g_segRnd[(g_segRndWr + 1) % kSegProbeN].poll(g_statRnd, "rnd");
    g_segUpd[g_segUpdWr].begin(true);   // t0=本函数入口(队列深度基准)
  }
  g_particleSystem->update(dt);
  if (g_segProbeOn) {
    g_segUpd[g_segUpdWr].end();
    g_segUpdWr = (g_segUpdWr + 1) % kSegProbeN;
  }
  double tUpd1 = platformGetTime();

  // #2503 扫掠轨迹可视化捕获(主系统) — 逆映射参数与env映射块同式重算
  {
    float sL, sT, sR, sB;
    getScopeRect(sL, sT, sR, sB);
    float scW = std::max(sR - sL, 1.0f), scH = std::max(sB - sT, 1.0f);
    sweepDebugCapture(0, g_particleSystem, (sL + sR) * 0.5f, (sT + sB) * 0.5f,
                      (float)screenW_ / scW, (float)screenH_ / scH,
                      mouseFlipActive());
  }

  // v46→v52: 各向异性/法线/光照/环境光/风力系数 — 全部per-emitter, 不再写全局
  // 这些参数在createCustomEmitter时已写入emitter, 渲染时从uTypeLight/Aniso/NormalWind数组读取
  // 面板滑条拖动时通过 applyCustomParamsToEmitters 实时更新当前slot的emitter
  // (不再需要每帧写入全局ParticleSystem)

  // ImageArea FBO 已裁到图片, 无需再 scissor
  gpuprof::mark("prnd");   // #2527 细分: render段(粒子pass+fxaa)
  // #3082 诊断: FCC_DBG_SKIP bit5=32 跳粒子渲染(保留物理CS update)——
  // 粒子链GPU成本分离测量(渲染vs物理CS占比/异步compute重叠度实测),
  // 与 bit0=sky/2=ripples/4=sway/8=softbody/16=ocean 同族, 默认零影响。
  {
      static unsigned s_3082DbgSkipR = 0;
      const char* e = fcc::envGet("FCC_DBG_SKIP");   // 每帧直读(哈希查找~百ns)
      s_3082DbgSkipR = e && *e ? (unsigned)strtoul(e, nullptr, 0) : 0;
      // (#3082) 冷启动首渲染顺延闸: 首次粒子渲染 rndr#1=22.7ms(vs_particle_
      // mesh/vs_mesh_fish 懒编译JIT+GPU积压探针回读+emit 8ms), 与其他冷启动
      // 成本同帧堆叠→SLOW 51ms(fno151 实测)。首渲染前本帧墙钟>22ms则顺延
      // (物理CS照跑, 开图期粒子未出生, 顺延无视觉影响); 首次render返回即
      // PSO/JIT已过, 闸退役零开销。与sky首块march闸同族。
      static bool s_partRenderWarmed = false;
      if (!(s_3082DbgSkipR & 32)) {
          if (g_particleTextures &&
              (s_partRenderWarmed || dx11FrameElapsedMs() <= 22.0)) {
              if (g_segProbeOn) g_segRnd[g_segRndWr].begin();   // #3119
              g_particleSystem->render(g_particleTextures->getTextureHandle());
              s_partRenderWarmed = true;
              if (g_segProbeOn) {
                  g_segRnd[g_segRndWr].end();
                  g_segRndWr = (g_segRndWr + 1) % kSegProbeN;
              }
          } else if (g_segProbeOn) {
              g_segRnd[g_segRndWr].release();   // 本帧render顺延, 弃用探针
          }
      }
  }
  double tUpd2 = platformGetTime();
  {
    static int s_uarN = 0;
    if (++s_uarN <= 5 || (tUpd2 - tUpd0) > 0.05)
      dbgPrint("[uar#%d] update=%.1fms render=%.1fms\n", s_uarN,
               (tUpd1 - tUpd0) * 1000.0, (tUpd2 - tUpd1) * 1000.0);
  }
}

// 帧级tick — refine3项19自renderUI提取(纯搬运; 面板开关无关)
void ParticleUI::particleUiFrameTicks() {
  // #10321风主二令: 水波发射器每帧自愈tick(天气模式) — renderer每帧调用
  // renderUI(面板开关无关), 面板slot重建clearEmitters后模块id失效时
  // 按type签名校验重建; 须在视频模式/showUI_早退之前(独立于面板生命周期)
  rippleFrameTick();

  // #2432: 导入体系每帧tick(密度防抖/预设派生/启动重放) — 面板关闭也须跑
  particles::importFrameTick();

  // #2605: 器物类型启动注册重试环(就绪门+幂等; 面板关闭也须跑)
  particles::artifactFrameTick();
}

// 视频/3D模型模式强制关闭面板 — refine3项19自renderUI提取(纯搬运)
void ParticleUI::particleUiVideoModeGuard() {
  // 视频模式禁用粒子面板 — 覆盖所有进入视频的路径(切图/启动参数/竞态):
  // 视频播放时粒子GL冻结(与视频NV-DX抢设备, pumpParticleAsync直接return),
  // 面板无意义且编辑会写入视频路径的持久化配置。强制关闭+结束十字星拖拽,
  // 落入下方!showUI_早退。
  // 3D模型查看模式(fbx)不需要特效支持 — 同款强制关闭(#2636);
  // 查看器粒子化渲染走C++直调registry API(不经面板), 关闭无影响。
  if (g_viewer.isVideo || g_viewer.isAnimatedGif ||
      g_viewer.fbxPlayer.isLoaded() || g_viewer.pendingFbxLoad) {
    if (showUI_) {
      showUI_ = false;
      emitIconEndDrag();
      dbgPrint("[particle_ui] 视频/3D模型模式: 粒子面板已强制关闭\n");
    }
  }
}

// 打开时从slot设置恢复面板成员 — refine3项19自renderUI提取(纯搬运)
void ParticleUI::particleUiReopenRestore(bool justOpened) {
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
      if (slot < (int)slotEmitterGroups_.size())
        emitterIds_ = slotEmitterGroups_[slot];
    }
  }
}

// 多配置Slot选择区 — refine3项19自renderUI提取(纯搬运)
void ParticleUI::particleUiRenderSlotBar(float contentW) {
  // === 多配置Slot选择 ===
  // 粒子面板是编辑工具: 切换只改变编辑目标; 新增/删除即时作用于显示
  // (数据在场即激活, #10227)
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
        _(u8"落叶"),   _(u8"花瓣"), _(u8"轻飘物"), _(u8"纸片"), _(u8"流光"),
        _(u8"飞鸟"), _(u8"鱼群"), _(u8"雨"),     _(u8"雪雹"), _(u8"电场"),
        _(u8"火焰"),   _(u8"烟雾"), _(u8"烟雾"),   _(u8"烟花"), _(u8"水波"),
        _(u8"水波"), // 14=旧水花槽已合并为全图水波; 11=旧云雾槽已并入烟雾
                     // 9=旧闪电槽(#2919独立类别删除→归一化流光·电场; 仅防御显示)
        _(u8"昆虫"),  // 16
        _(u8"泡泡")   // 17 (#2432)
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
      case ParticleType::CloudMist:  // (#2641)已并入烟雾 — 同表(不可达)
      case ParticleType::Smoke: tbl = g_smokeNames; cnt = 10; break;
      case ParticleType::SnowHail: tbl = g_snowHailNames; cnt = 10; break;
      // (#2919)闪电槽无变体表(独立类别删除, 归一化流光·电场) → nullptr回退类型名
      case ParticleType::Fire: tbl = g_fireNames; cnt = 10; break;
      case ParticleType::Firework: tbl = g_fireworkNames; cnt = 10; break;
      case ParticleType::Insect: tbl = g_insectNames; cnt = 10; break;
      case ParticleType::Bird: tbl = g_birdNames; cnt = 10; break;
      case ParticleType::Spark: tbl = g_sparkNames; cnt = 10; break;
      case ParticleType::Dandelion: tbl = g_dandelionNames; cnt = 10; break;  // #2432家族+#2439泡泡
      case ParticleType::Paper: tbl = g_paperNames; cnt = 10; break;  // #2549
      default: return nullptr;
      }
      if (!tbl || vi >= cnt)
        return nullptr;
      return _(tbl[vi].cn);
    };
    // slot 基础名 — 自定义预设用预设名(序号后缀由getSlotName统一追加);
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
        auto tm = reg.getTypeMeta(st);   // 快照(锁外使用零悬垂)
        if (tm && !tm->name.empty())
          return tm->name;
      }
      return std::string(_(u8"自定义"));
    };
    // 生成slot名称: 基础名 + 数字0x序号后缀 (同名基础名按出现顺序 01, 02, ...)
    // (#2780风主令)自定义预设同样加序号 — 严格防止粒子列表名字重复
    // (同一预设添加多个slot/预设与其他slot基础名相同均由序号区分)
    auto getSlotName = [&](int idx) -> std::string {
      std::string base = getSlotBaseName(idx);
      if (idx < 0 || idx >= slotCount)
        return base;
      // 统计同名基础名中本slot的出现序号 (1-based)
      int seq = 1;
      for (int i = 0; i < idx; i++)
        if (getSlotBaseName(i) == base)
          seq++;
      char out[384];
      snprintf(out, sizeof(out), "%s%02d", base.c_str(), seq);
      return std::string(out);
    };

    if (slotCount == 0) {
      // 空列表: 显示提示文字 + 添加按钮 (不自动创建, 等待用户操作)
      ImGui::TextDisabled(_(u8"暂无粒子配置"));
      ImGui::SameLine();
      if (ImGui::Button(TI(u8"添加", "##addfirst").c_str())) {
        ParticleSettings newSlot = getSettings();
        vec.push_back(newSlot);
        currentSlot_ = 0;
        slotEmitterGroups_.resize(1);
        emitterIds_.clear();
        rebuildCurrentSlotEmitter(); // 有数据即激活 (#10227)
        g_overlay.save(g_overlay.currentImage);
      }
    } else {
      // 下拉选择框 — 只显示粒子名, 去掉"配置 n: "前缀; #14295 加左右微调按钮
      // (统一 uisl::comboInt), 可在多个粒子配置间逐条切换。
      // (#2780)缓冲384: 预设名最长255字节+序号后缀, 256会截断致显示重名
      static std::vector<std::string> s_slotNames;  // 项名缓冲(当帧有效)
      s_slotNames.assign(slotCount, std::string());
      for (int i = 0; i < slotCount; i++) s_slotNames[i] = getSlotName(i);
      std::vector<const char *> slotItems(slotCount);
      for (int i = 0; i < slotCount; i++) slotItems[i] = s_slotNames[i].c_str();

      int slotIdx = std::clamp(currentSlot_, 0, slotCount - 1);
      uisl::Opts co;
      co.labelRight = false;  // 无右侧标签(行尾接"新增"等按钮)
      ImGui::PushItemWidth(contentW * 0.5f);
      if (uisl::comboInt(u8"##slotcombo", &slotIdx, slotItems.data(), slotCount, co)) {
        vec[currentSlot_] = getSettings();
        syncCurrentSlotEmitters();
        currentSlot_ = slotIdx;
        setMembersFromSettings(vec[slotIdx]);
        currentPreset_ = vec[slotIdx].preset;
        if (slotIdx < (int)slotEmitterGroups_.size())
          emitterIds_ = slotEmitterGroups_[slotIdx];
        else
          emitterIds_.clear();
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
          currentPreset_ = -1;
          pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场
          emitIconEndDrag();   // 十字星交互态复位(无slot可拖/转/滚轮)
          emitIconRotateEnd(); // #12295 摆放旋转拖拽复位
        } else {
          if (currentSlot_ >= (int)vec.size())
            currentSlot_ = (int)vec.size() - 1;
          setMembersFromSettings(vec[currentSlot_]);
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
}

// 自定义预设按钮列表 — refine3项19自renderUI提取(纯搬运)
void ParticleUI::particleUiRenderPresetList(float contentW) {
  // 自定义预设按钮 (带改名和删除按钮)
  // 改名会话目标越界(预设列表已变)防御复位, 防会话悬挂
  if (editingPresetId_ >= 0) {
    int ei = editingPresetId_ - (int)PresetEffect::CustomPresetBase;
    if (ei < 0 || ei >= (int)customPresets_.size()) editingPresetId_ = -1;
  }
  for (int ci = 0; ci < (int)customPresets_.size(); ci++) {
    ImGui::PushID(1000 + ci);
    int presetId = (int)PresetEffect::CustomPresetBase + ci;
    std::string dispName = customPresets_[ci].name;
    if (editingPresetId_ == presetId) {
      // (#2792/#13686) 行内改名(同图层 c64fd006): 名称按钮位置直接变输入框,
      // Enter/失焦=确定, Esc=取消
      if (editNeedsFocus_) {
        ImGui::SetKeyboardFocusHere(0);
        editNeedsFocus_ = false;
      }
      ImGui::PushItemWidth(contentW * 0.5f);
      bool entered =
          ImGui::InputText("##renamecp", editNameBuf_, sizeof(editNameBuf_),
                           ImGuiInputTextFlags_EnterReturnsTrue |
                               ImGuiInputTextFlags_AutoSelectAll);
      ImGui::PopItemWidth();
      bool esc = ImGui::IsItemFocused() &&
                 ImGui::IsKeyPressed(ImGuiKey_Escape, false);
      if (entered || esc || ImGui::IsItemDeactivated()) {
        // Enter/失焦=确定; Esc=取消
        if (!esc) {
          std::string newName = editNameBuf_;
          // trim首尾空白; 空名=放弃修改
          size_t b = 0, e = newName.size();
          while (b < e && isspace((unsigned char)newName[b])) b++;
          while (e > b && isspace((unsigned char)newName[e - 1])) e--;
          newName = newName.substr(b, e - b);
          if (!newName.empty()) {
            // (#2780)重名消重: 改成其他预设的名时追加序号直到唯一 —
            // 严格防止预设列表/派生粒子列表名字重复
            const std::string base = newName;
            for (int n = 2;; n++) {
              bool dup = false;
              for (size_t j = 0; j < customPresets_.size(); j++)
                if (j != (size_t)ci && customPresets_[j].name == newName) {
                  dup = true;
                  break;
                }
              if (!dup) break;
              char buf[280]; // editNameBuf_(255字节)上限+序号+余量
              snprintf(buf, sizeof(buf), "%s%02d", base.c_str(), n);
              newName = buf;
            }
            customPresets_[ci].name = newName;
            extern void settingsSave();
            settingsSave();
          }
        }
        editingPresetId_ = -1;
      }
    } else {
      char btnId[256];
      snprintf(btnId, sizeof(btnId), "%s###cpreset%d", dispName.c_str(), ci);
      // 自适应宽度: 按钮宽度=文字宽度+padding, 不占满整行
      if (ImGui::Button(btnId, ImVec2(contentW * 0.5f, 0))) {
        setPreset(presetId);
      }
      ImGui::SameLine();
      if (ImGui::Button(TI(u8"改名", "##rencp").c_str(), ImVec2(0, 0))) {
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
      if (ImGui::Button(TI(u8"删除", "##delcp").c_str(), ImVec2(0, 0))) {
        deletePreset(presetId);
        ImGui::PopID();
        break;
      }
    }
    ImGui::PopID();
  }
}

// 保存为预设/导入按钮行 — refine3项19自renderUI提取(纯搬运)
void ParticleUI::particleUiRenderPresetActionRow(float contentW) {
  // "自定义" + "保存为预设" + "导入" 按钮在同一行，与"自定义"间隔20px
  ImGui::TextColored(getAccentColor(), _(u8"自定义"));
  ImGui::SameLine();
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 20.0f);
  if (ImGui::Button(TI(u8"保存为预设", "##savepreset").c_str())) {
    const char *typeNames2[] = {
        _(u8"落叶"), _(u8"花瓣"),   _(u8"轻飘物"), _(u8"纸片"),
        _(u8"流光"), _(u8"飞鸟"), _(u8"鱼群"),   _(u8"雨"),
        _(u8"雪雹"), _(u8"电场"),   _(u8"火焰"),   _(u8"烟雾"),
        _(u8"烟雾"), _(u8"烟花"),   _(u8"水波"),   _(u8"水波"),
        _(u8"昆虫"),  // 16 (含第17项昆虫, 防选中时OOB读)
        _(u8"泡泡")}; // 17 (#2432); 11=旧云雾槽已并入烟雾(#2641)
    // 动态注册类型名(registry); 未注册动态id回退"自定义"
    std::string dynName;
    const char *tName =
        (selectedType_ >= 0 && selectedType_ < (int)ParticleType::Count)
            ? typeNames2[selectedType_]
            : _(u8"自定义");
    if (selectedType_ >= (int)ParticleType::Count && selectedType_ < kMaxParticleTypes) {
        auto tm = ParticleRegistry::instance().getTypeMeta(selectedType_);   // 快照
        if (tm) { dynName = tm->name; tName = dynName.c_str(); }
    }
    int sameTypeCount = 0;
    for (auto &cp : customPresets_) {
      if (cp.settings.selectedType == selectedType_)
        sameTypeCount++;
    }
    // (#2780)自动命名查重: 删除过预设后N回卷会与存量预设重名, 递增到唯一
    char presetName[128];
    for (int n = sameTypeCount + 1;; n++) {
      // (#2924风主令) 自动名两位补零("火焰01"式, 列表排序友好)
      snprintf(presetName, sizeof(presetName), "%s%02d", tName, n);
      bool dup = false;
      for (auto &cp : customPresets_)
        if (cp.name == presetName) { dup = true; break; }
      if (!dup) break;
    }
    saveCustomPreset(presetName);
    extern void settingsSave();
    settingsSave();
  }
  ImGui::SameLine();
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 20.0f);
  // #2432需求2: 导入外部fbx/glb模型为新粒子类型(向导→动态注册)
  // (#13542)自slot选择区移此 — 位于"保存为预设"按钮右侧
  if (ImGui::Button(TI(u8"导入", "##importslot").c_str()))
    particles::openImportFileDialog();
}

// 粒子类型按钮网格 — refine3项19自renderUI提取(纯搬运)
void ParticleUI::particleUiRenderTypeButtons(float contentW) {
  const char *typeNames[] = {
      _(u8"落叶"),   _(u8"花瓣"), _(u8"轻飘物"), _(u8"纸片"), _(u8"流光"),
      _(u8"飞鸟"), _(u8"鱼群"), _(u8"雨"),     _(u8"雪雹"), _(u8"电场"),
      _(u8"火焰"),   _(u8"烟雾"), _(u8"烟雾"),   _(u8"烟花"), _(u8"水花"),
      _(u8"水波"), // 14 不显示; 15=全图水波; 11=旧云雾不显示(#2641已并入烟雾)
                     // 9=旧闪电槽按钮已删除(#2919→流光·电场), 仅占位防OOB
      _(u8"昆虫"),  // 16
      _(u8"泡泡")   // 17 泡泡 (#2432 独立PS)
  };
  // 按钮显示顺序与枚举解耦 — 枚举值受存档/贴图/mesh slot等持久化依赖不可改
  // (#10231 风主令: "雨""雪雹""水波"按钮删除 — 雨/雪/冰雹走天气面板
  // 「天空」属性的天气粒子; 水波走「线框属性=水面」的水波(涟漪特效)参数区)
  // (#2641)云雾按钮删除 — 已并入烟雾(变体白云/乌云/蒸气/雾气/毒气)
  // (#2919)闪电按钮删除 — 不再是可独立添加的粒子(电离放电走流光·电场sv7)
  static const int kTypeBtnOrder[] = {
      (int)ParticleType::Leaf,  (int)ParticleType::Petal,
      (int)ParticleType::Dandelion, (int)ParticleType::Paper,
      (int)ParticleType::Insect, (int)ParticleType::Bird,
      (int)ParticleType::Fish,   (int)ParticleType::Fire,
      (int)ParticleType::Smoke,  (int)ParticleType::Firework,
      (int)ParticleType::Spark   // 泡泡类别已删除(#2439并入轻飘物家族v9)
  };
  int typeBtnCol = 0;
  auto drawTypeBtn = [&](int tid, const char* tname) {
    if (typeBtnCol > 0 && typeBtnCol % 4 != 0)
      ImGui::SameLine();
    typeBtnCol++;
    // 旧槽合并高亮: 水花(14)→水波(15); 云雾(11)→烟雾(12, #2641已并入)
    bool sel =
        (selectedType_ == tid ||
         (selectedType_ == (int)ParticleType::Splash &&
          tid == (int)ParticleType::Ripple) ||
         (selectedType_ == (int)ParticleType::CloudMist &&
          tid == (int)ParticleType::Smoke));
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
  // 动态类型按钮绘制(未就绪禁用+提示, #2059扩展加载窗口期)
  auto drawDynTypeBtn = [&](int tid, const char* tname) {
    // 资源未就绪(register_variant 尚未登记=变体域0: 贴图/mesh/注入/
    // shader 链未走完) — 禁用点击, hover 提示
    bool loading =
        ParticleRegistry::instance().variantDomainCount(tid) == 0;
    if (loading) ImGui::BeginDisabled(true);
    drawTypeBtn(tid, tname);
    if (loading) {
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
            uiTip("%s", _(u8"安装中..."));
        ImGui::EndDisabled();
    }
  };
  // 动态注册类型按钮收集(registry数据驱动 — 零硬编码)
  // i18n: 按钮名走I18n翻译(register_type已注册zh_CN/en_US表,
  // 未注册语言回退key原文) — 与内置类型按钮 _(u8"落叶") 同语义
  // #2605: 声明ui_after锚的类型插到该内置按钮之后(如"器物"在纸片后),
  // 未声明/锚不在按钮区=末尾追加(原行为)
  static std::vector<std::pair<int, std::string>> s_dynTypeBtns;
  static std::map<int, std::vector<std::pair<int, std::string>>> s_dynAnchor;
  s_dynTypeBtns.clear();
  s_dynAnchor.clear();
  for (int tid : ParticleRegistry::instance().dynamicTypes()) {
      auto tm = ParticleRegistry::instance().getTypeMeta(tid);   // 快照
      // #2108: hidden类型(扩展内部使用, register_type {hidden=true})
      // 不显示面板按钮 — 已配置发射器照常工作(仅UI过滤)
      if (tm && tm->hidden) continue;
      if (!tm) continue;
      int anchId = tm->uiAfter;
      if (anchId >= 0) {
          bool anchShown = false;
          for (int bi : kTypeBtnOrder)
              if (bi == anchId) { anchShown = true; break; }
          if (anchShown) {
              s_dynAnchor[anchId].push_back({tid, _(tm->name.c_str())});
              continue;
          }
      }
      s_dynTypeBtns.push_back({tid, _(tm->name.c_str())});
  }
  for (int i : kTypeBtnOrder) {
    bool sel =
        (selectedType_ == i || (selectedType_ == (int)ParticleType::Splash &&
                                i == (int)ParticleType::Ripple));
    drawTypeBtn(i, typeNames[i]);
    (void)sel;
    // 锚定本内置按钮的动态按钮紧随其后
    auto anch = s_dynAnchor.find(i);
    if (anch != s_dynAnchor.end())
      for (auto& db : anch->second)
        drawDynTypeBtn(db.first, db.second.c_str());
  }
  for (auto& [tid, tname] : s_dynTypeBtns) {
      drawDynTypeBtn(tid, tname.c_str());
  }
}

// 恢复默认按钮 — refine3项19自renderUI提取(纯搬运; 保留类型/变体)
void ParticleUI::particleUiRenderRestoreDefaultsBtn() {
  // "恢复默认"按钮(#13542): 位于"粒子参数"标题文字右侧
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
    // 关闭自定义颜色开关, 恢复模型默认颜色 (流光已是多模型, 无例外)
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
      // 变体默认发射位置(-1=保持类型默认全图)
      int birdMode = getBirdEmitMode(paramTexIdx_ - 1);
      if (birdMode >= 0)
        emitPositionMode_ = birdMode;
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
    // (#2641/#2669)烟雾变体恢复: 按名字语义默认表(共享函数单一来源, 三路径同步)
    if ((ParticleType)selectedType_ == ParticleType::Smoke && paramTexIdx_ > 0) {
      int ssv = paramTexIdx_ - 1;
      applySmokeVariantDefaults(ssv, particleCount_, emitPositionMode_,
          paramEmitRate_, paramSize_, paramSpeed_, paramLife_, paramWindFactor_,
          paramMass_, paramAlpha_, emitRadius_, emitPosY_,
          vfxA_, vfxB_, vfxC_, vfxD_);
      emitPosX_ = 0.5f;
      // #12791 全10变体支持自定义色(同setPanelVariant)
      getSmokeClassicColor(ssv, paramHue_, paramSaturation_, paramLightness_);
    }
    // (#2674)轻飘物·肥皂泡(v9)恢复大小默认3.0 (与switchVariant/setPanelVariant三路径同步)
    if ((ParticleType)selectedType_ == ParticleType::Dandelion && paramTexIdx_ > 0) {
      float bsz = dandelionVariantSizeDefault(paramTexIdx_ - 1);
      if (bsz >= 0.0f)
        paramSize_ = bsz;
    }
    // 流光: 变体级闪烁频率默认 + 亮度 + 光影(sv0)点光默认 + 真实流星(sv8)恢复默认
    // 同样回到真实流星参数 (与变体切换路径一致)
    if ((ParticleType)selectedType_ == ParticleType::Spark && paramTexIdx_ > 0) {
      int ssv = paramTexIdx_ - 1;
      vfxA_ = sparkBlinkDefault(ssv);
      vfxD_ = getDefaultVfxD(ParticleType::Spark, ssv);
      if (ssv == 5) { paramLife_ = 20.0f; particleCount_ = 20; }   // 萤火虫默认寿命20s/最大20粒(风主令)
      if (ssv == particles::kSparkFieldVariant) {   // (#2919)电场: 专属默认(单源helper)
        applySparkFieldDefaults(particleCount_, emitPositionMode_, paramEmitRate_,
                                paramSize_, paramLife_, paramSpeed_, paramMass_,
                                emitRadius_, vfxA_, vfxB_, vfxC_, paramAlpha_);
        emitPosX_ = 0.5f;
        emitPosY_ = 0.5f;
        glowR_ = particles::kFieldGlowR; glowG_ = particles::kFieldGlowG; glowB_ = particles::kFieldGlowB;
      }
      if (ssv == 0) {
        // 光影(点光): 单光源永驻 — 最大1粒子(频率10持续重生保活) +
        // 无限寿命 + 固定位置精确点(半径区域=光照quad非出生散布)
        paramLife_ = 30.0f;   // 顶格30=无限寿命
        paramEmitRate_ = 10.0f;
        particleCount_ = 1;
        emitPositionMode_ = 4;
        emitPosX_ = 0.5f;
        emitPosY_ = 0.5f;
        emitRadius_ = 0.1f;
        paramSize_ = sparkLightHalfRadius(emitRadius_, scopeW_, scopeH_);   // 点光光照半径=发射半径px(派生单一来源)
        vfxF_ = 0.0f;         // 点光默认静止(#2416风主令: 速度系数默认0)
      }
      if (ssv == particles::kSparkAuroraVariant) { emitPositionMode_ = 1; vfxF_ = 1.0f; }
      if (ssv == 8) {
        vfxF_ = 1.0f;
        paramMass_ = 3.0f;         // 陨石正质量下坠 (绝不为负!)
        paramLife_ = 1.8f;
        paramSize_ = 12.0f;
        paramEmitRate_ = 0.3f;     // 流星默认0.3颗/秒
        particleCount_ = 50;       // 流星默认50 (非流星模型300)
        emitPositionMode_ = 1;     // 顶部划落
        paramWindFactor_ = 0.0f;
      }
      if (ssv == 9) {
        // 彩虹: 复用雨「固定位置」mode4全屏拱形FS — 数量/发射率1+寿命30
        // 无限(单粒常驻衬景, 彩虹本体是FS弧) + 圆心0.5,0.5/半径0.3/
        // 弧占比36%/方位0.4/不透明度0=最清晰(默认1=弧不可见须归零)
        // (三处变体默认路径同步: setPanelVariant/switchVariant/此处)
        particleCount_ = 1;
        paramEmitRate_ = 1.0f;
        paramLife_ = 30.0f;
        emitPositionMode_ = 4;
        emitPosX_ = 0.5f;
        emitPosY_ = 0.5f;
        emitRadius_ = 0.3f;
        paramSize_ = 30.0f;
        viewAngle_ = 0.4f;
        paramAlpha_ = 0.0f;
        vfxD_ = sparkRainbowBrightnessDefault();   // 亮度=彩虹透明度(0无1最亮; 点光链豁免)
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
}

// 模型分类下拉+自选按钮+变体切换 — refine3项19自renderUI提取(纯搬运)
void ParticleUI::particleUiRenderVariantSelect() {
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
        uiTip("%s",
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
      // 轻飘物家族(#2475): 全家族统一默认质量0.03 — applyTypeDefaults
      // 走getDefaultMass单一来源, 变体切换不按变体覆写(GPU同信任面板)
      // 关闭自定义颜色 (流光已是多模型)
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
      // 器物(#2605风主#12286): 变体级各向异性材质默认
      // (啤酒瓶/易拉罐/瓷花瓶/宝箱=玻璃/金属/瓷釉/金漆aniso开)
      if (selectedType_ >= (int)ParticleType::Count &&
          isArtifactType(selectedType_) && paramTexIdx_ > 0) {
        ArtifactAniso ad = artifactAnisoDefault(paramTexIdx_ - 1);
        anisoMode_ = ad.on ? 1 : 0;
        anisoR_ = ad.r;
        anisoG_ = ad.g;
        anisoB_ = ad.b;
        anisoStrength_ = ad.strength;
        // #12367 风主令: 指定变体=摆放静物 → 默认发射位置=固定位置;
        // 下方reassertPlacementDefaults补齐(0.5,0.5)/半径0/count1/life30
        // (随机变体paramTexIdx_==0走applyTypeDefaults类型默认mode1顶部下落)
        emitPositionMode_ = 4;
      }
      if ((ParticleType)selectedType_ == ParticleType::Bird && paramTexIdx_ > 0) {
        paramSize_ = getBirdSizeBase(paramTexIdx_ - 1);
        particleCount_ = getBirdParticleCount(paramTexIdx_ - 1);
        vfxA_ = getBirdFlapHz(paramTexIdx_ - 1);
        paramEmitRate_ = getBirdEmitRate(paramTexIdx_ - 1);
        // 变体默认发射位置(-1=保持类型默认全图)
        int birdMode = getBirdEmitMode(paramTexIdx_ - 1);
        if (birdMode >= 0)
          emitPositionMode_ = birdMode;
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
      // (#2674)轻飘物·肥皂泡(v9)变体切换大小默认3.0 (三路径同步)
      if ((ParticleType)selectedType_ == ParticleType::Dandelion &&
          paramTexIdx_ > 0) {
        float bsz = dandelionVariantSizeDefault(paramTexIdx_ - 1);
        if (bsz >= 0.0f)
          paramSize_ = bsz;
      }
      // 火焰变体默认透明度 — 烛火(sv4)/喷枪火焰(sv5) 0.6 (其余火焰0.97不变)
      if ((ParticleType)selectedType_ == ParticleType::Fire && paramTexIdx_ > 0) {
        int fsv = paramTexIdx_ - 1;
        if (fsv == 4 || fsv == 5) paramAlpha_ = 0.60f;
      }
      // (#2641/#2669)烟雾变体切换: 按名字语义默认表(共享函数单一来源, 三路径同步)
      if ((ParticleType)selectedType_ == ParticleType::Smoke && paramTexIdx_ > 0) {
        int ssv = paramTexIdx_ - 1;
        applySmokeVariantDefaults(ssv, particleCount_, emitPositionMode_,
            paramEmitRate_, paramSize_, paramSpeed_, paramLife_, paramWindFactor_,
            paramMass_, paramAlpha_, emitRadius_, emitPosY_,
            vfxA_, vfxB_, vfxC_, vfxD_);
        emitPosX_ = 0.5f;
        // #12791 全10变体支持自定义色(同setPanelVariant)
        getSmokeClassicColor(ssv, paramHue_, paramSaturation_, paramLightness_);
      }
      // 流光: 变体级闪烁频率默认 + 亮度 + 光影(sv0)点光默认 + 真实流星(sv8)默认参数
      // — 流星不是负质量上升的流光! 正质量陨石下坠 + 顶部划落 + 高速短命 +
      // 零风感零湍流(弹道直线) (GPU侧CS对sv8强制正质量/直线弹道, 此处同步面板显示默认值)
      if ((ParticleType)selectedType_ == ParticleType::Spark && paramTexIdx_ > 0) {
        int ssv = paramTexIdx_ - 1;
        vfxA_ = sparkBlinkDefault(ssv);
        vfxD_ = getDefaultVfxD(ParticleType::Spark, ssv);
        if (ssv == 5) { paramLife_ = 20.0f; particleCount_ = 20; }   // 萤火虫默认寿命20s/最大20粒(风主令)
        if (ssv == particles::kSparkFieldVariant) {  // (#2919)电场: 专属默认(单源)
          applySparkFieldDefaults(particleCount_, emitPositionMode_, paramEmitRate_,
                                  paramSize_, paramLife_, paramSpeed_, paramMass_,
                                  emitRadius_, vfxA_, vfxB_, vfxC_, paramAlpha_);
          emitPosX_ = 0.5f;
          emitPosY_ = 0.5f;
          glowR_ = particles::kFieldGlowR; glowG_ = particles::kFieldGlowG; glowB_ = particles::kFieldGlowB;
        }
        if (ssv == 0) {
          // 光影(点光): 单光源永驻 — 最大1粒子(频率10持续重生保活) +
          // 无限寿命 + 固定位置精确点(半径区域=光照quad非出生散布)
          paramLife_ = 30.0f;   // 顶格30=无限寿命
          paramEmitRate_ = 10.0f;
          particleCount_ = 1;
          emitPositionMode_ = 4;
          emitPosX_ = 0.5f;
          emitPosY_ = 0.5f;
          emitRadius_ = 0.1f;
          paramSize_ = sparkLightHalfRadius(emitRadius_, scopeW_, scopeH_);   // 点光光照半径=发射半径px(派生单一来源)
          vfxF_ = 0.0f;         // 点光默认静止(#2416风主令: 速度系数默认0)
        }
        if (ssv == particles::kSparkAuroraVariant) { emitPositionMode_ = 1; vfxF_ = 1.0f; }
        if (ssv == 8) {
          vfxF_ = 1.0f;
          paramMass_ = 3.0f;         // 陨石致密体: 正质量下坠 (绝不为负!)
          paramLife_ = 1.8f;         // 短暂划过即烧蚀殆尽
          paramSize_ = 12.0f;        // 火球头部基准
          paramEmitRate_ = 0.3f;     // 流星默认0.3颗/秒 (罕见天象)
          particleCount_ = 50;       // 流星默认50 (非流星模型300)
          emitPositionMode_ = 1;     // 顶部进入大气层
          paramWindFactor_ = 0.0f;   // 平流层不受风 (弹道直线, 湍流漂移shader端已压制)
        }
        if (ssv == 9) {
          // 彩虹: 复用雨「固定位置」mode4全屏拱形FS(同setPanelVariant sv9块,
          // 三处路径同步维护) — 数量/发射率1+寿命30无限(单粒常驻衬景,
          // 彩虹本体是FS弧) + 圆心0.5,0.5/半径0.3/弧占比36%/方位0.4/
          // 不透明度0=最清晰(EmitterConfig默认1=弧不可见须显式归零)
          particleCount_ = 1;
          paramEmitRate_ = 1.0f;
          paramLife_ = 30.0f;
          emitPositionMode_ = 4;
          emitPosX_ = 0.5f;
          emitPosY_ = 0.5f;
          emitRadius_ = 0.3f;
          paramSize_ = 30.0f;
          viewAngle_ = 0.4f;
          paramAlpha_ = 0.0f;
          vfxD_ = sparkRainbowBrightnessDefault();   // 亮度=彩虹透明度(0无1最亮; 点光链豁免)
        }
      }
      // #12295: mode4下变体切换(UI下拉/面板滑条)重断言摆放默认
      reassertPlacementDefaults();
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
}

// 核心参数滑条区 — refine3项19自renderUI提取(纯搬运; 快照→清粒子内聚本域)
void ParticleUI::particleUiRenderCoreParams(bool isRipple) {
  // 重力=9.8统一常量, 不可调 — 物理行为由质量决定
  // 非环境参数帧间快照 (质量/大小/寿命/速度/发射率) —
  // 变更时清除该类型所有粒子重发射 (水波/雨豁免; 风感度属环境参数不触发)
  const float snapMass = paramMass_, snapSize = paramSize_;
  const float snapLife = paramLife_, snapSpeed = paramSpeed_;
  const float snapEmit = paramEmitRate_;
  pSliderFloat(TI(u8"质量", "##mass").c_str(), &paramMass_, -5.0f,
               20.0f, "%.3f", 0.001f);  // #2725: 微调步进0.001(原自动推导0.01)
  {
    // #2902风主令: 全类型风感度统一 0~2 线性, 默认1.0
    // (0=完全不受风, 1=基准效果=旧观感, 2=加倍; 旧0~15/漂浮类0~1分域废除,
    //  旧档>2持久化值钳回2)
    paramWindFactor_ = std::clamp(paramWindFactor_, 0.0f, 2.0f);
    pSliderFloat(TI(u8"风感度", "##windf").c_str(), &paramWindFactor_,
                 0.0f, 2.0f, "%.3f", 0.001f);
  }
  {
    ParticleType spt = (ParticleType)selectedType_;
    if (spt == ParticleType::CloudMist ||  // (#2641)已并入烟雾(不可达)
        spt == ParticleType::Smoke) {
      pSliderFloat(TI(u8"大小(随机上限)", "##size").c_str(),
                   &paramSize_, 0.0f, 1000.0f, "%.3f");
      if (pSliderWasHovered())
        uiTip("%s", _(u8"实际大小在 上限×30% ~ 上限 之间随机"));
    } else if (spt == ParticleType::Firework) {
      if (paramSize_ > 3.0f)
        paramSize_ = 1.0f; // 弹体上限→寿命系数
      pSliderFloat(TI(u8"大小", "##size").c_str(), &paramSize_, 0.0f,
                   3.0f, "%.3f");
      if (pSliderWasHovered())
        uiTip("%s", _(u8"爆星寿命系数(不影响crackle); 默认1"));
    } else {
      {
        float szMin = 0.0f; // 大小滑条最小值0, 全类型生效
        float szMax = 150.0f;
        if (spt == ParticleType::Fire) {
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
        // 流光·光影(sv0锁定): 点光光照半径需要大画布 — 上限放宽覆盖
        // 4K全屏对角(半径=2×paramSize, 半径滑条联动同域)
        if (spt == ParticleType::Spark && paramTexIdx_ == 1)
          szMax = 4096.0f;
        if (spt == ParticleType::Spark && paramTexIdx_ == kMeteorPanelIndex)
          szMax = kMeteorSizeMax;
        // 流光·彩虹(sv9锁定): 大小=彩虹弧占圆形周长%(0~100, 同雨彩虹语义)
        if (spt == ParticleType::Spark && paramTexIdx_ == 10)
          szMax = 100.0f;
        if (paramSize_ > szMax)
          paramSize_ = szMax;
        pSliderFloat(TI(u8"大小", "##size").c_str(), &paramSize_, szMin,
                     szMax, "%.3f");
        // 器物随机模式大小语义(#12506/#12548风主令: 完全去除随机大小,
        // 固定用各变体默认大小 — cs_emit直读变体shape.x×sizeScale, 本滑条不参与)
        if (particles::isArtifactType((int)spt) && paramTexIdx_ == 0 &&
            pSliderWasHovered())
          uiTip("%s",
              _(u8"随机模式: 各器物用变体默认固定大小(无随机浮动), "
                u8"此滑条不生效; 指定变体或摆放时滑条=精确大小"));
        // 雨大小=彩虹占比语义提示
        if (spt == ParticleType::Rain && pSliderWasHovered())
          uiTip("%s",
              _(u8"大小: 彩虹弧占圆形周长的百分比(%) — 发射位置=固定位置时生效; "
                u8"普通(全图/顶部)雨该参数无视觉效果"));
      }
    }
  }
  pSliderFloat(TI(u8"寿命(秒)", "##life").c_str(), &paramLife_, 0.3f,
               30.0f, "%.3f");
  // 鸟寿命约定提示 — 30(顶格)=无限(鸟群常驻), 同火焰寿命约定
  if (selectedType_ == (int)ParticleType::Bird && ImGui::IsItemHovered())
      uiTip("%s", _(u8"鸟: 30(顶格)=无限寿命(鸟群常驻); <30=有限寿命(±15%错峰)"));
  // 视角(俯→仰)滑条位于「发射位置」上方
  // (始终可见; 与粒子渲染相关, 水波时禁用)
  ImGui::BeginDisabled(isRipple);
  pSliderFloat(TI(u8"视角(俯→仰)", "##viewang").c_str(), &viewAngle_,
               0.0f, 1.0f, "%.3f");
  ImGui::EndDisabled();
  // 雨固定位置(彩虹)模式 — 视角=彩虹弧中心方位语义提示
  if ((ParticleType)selectedType_ == ParticleType::Rain &&
      emitPositionMode_ == 4 && pSliderWasHovered())
    uiTip("%s",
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
    // 风主令#12378: 彩虹(sv9锁定)只可「固定位置」— 彩虹弧仅mode4有
    // 意义(圆心/半径/方位语义), 禁用滑条并强制归位(防挂起请求/旧档写入)
    const bool rbLockMode =
        selectedType_ == (int)ParticleType::Spark && paramTexIdx_ == 10;
    if (rbLockMode) {
      emitPositionMode_ = 4;
      modeMax = 4;
    }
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
    if (rbLockMode)
      ImGui::BeginDisabled(); // 彩虹恒固定位置, 滑条只读展示
    pSliderInt(
        TI(u8"发射位置", "##emitpos").c_str(), &emitPositionMode_, 0, modeMax,
        posModeNames[emitPositionMode_ > modeMax ? 0 : emitPositionMode_]);
    if (rbLockMode)
      ImGui::EndDisabled();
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
          if (selectedType_ == (int)ParticleType::Spark &&
              paramTexIdx_ == particles::kSparkFieldVariant + 1) {
            // (#2919)电场(sv7): 半径=影响范围实时联动(fieldRangePx单源→
            // dirCone.z→CS有效半径; 出生恒精确点, 不改shape/sizeX/Y)
            em.fieldRangePx = er;
          } else if (selectedType_ == (int)ParticleType::Spark && paramTexIdx_ == 1) {
            // 光影(sv0): 半径滑条=光照范围 — paramSize_联动(VS实时读
            // sizeOverride: 光照半径px=2×sizeOverride=er), 出生恒精确点
            paramSize_ = sparkLightHalfRadius(emitRadius_, scopeW_, scopeH_);
            em.sizeOverride = paramSize_;
          } else if (selectedType_ == (int)ParticleType::Rain ||
                     (selectedType_ == (int)ParticleType::Spark &&
                      paramTexIdx_ == 10)) {
            // 雨/流光彩虹固定位置 — 半径实时跟彩虹圆(恒DiskXY真值, 0合法)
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
          } else if (isPlacementDomainType(selectedType_)) {
            // #12295 摆放域半径→0: Box0精确点(与applyEmitterPose case4
            // 同式) — uploadEmitterData随之置冻结标志, pin块钉死免物理
            em.shape = EmitterShape::Box;
            em.sizeX = 0.0f;
            em.sizeY = 0.0f;
            em.sizeZ = 0.0f;
          }
        }
      }
    }
    if (prevMode != emitPositionMode_) {
      // 雨「固定位置」=彩虹模式 / 流光·彩虹变体(sv9)mode4 — 切入即给
      // 彩虹观感默认: 圆心居中xy=0.5,0.5; 半径0.3; 大小=彩虹占圆形% 36;
      // 视角(=彩虹弧中心方位)默认0.4 (0.5=正顶, 0.4=左上偏左)
      // (雨另给雨丝密度0.2/粗细0.2/水花0.3轻雨衬彩虹; 流光保持变体默认衬景)
      if (emitPositionMode_ == 4 &&
          (selectedType_ == (int)ParticleType::Rain ||
           (selectedType_ == (int)ParticleType::Spark &&
            paramTexIdx_ == 10))) {
        emitPosX_ = 0.5f;
        emitPosY_ = 0.5f;
        emitRadius_ = 0.3f;
        paramSize_ = 36.0f;
        viewAngle_ = 0.4f;
        if (selectedType_ == (int)ParticleType::Rain) {
          vfxA_ = 0.2f;
          vfxB_ = 0.2f;
          vfxC_ = 0.3f;
        }
      }
      // #12295 摆放模式(风主#12295): 叶族/纸片/器物/导入3D模型切「固定位置」
      // → 静物摆放默认: 最大粒子数1 / 寿命30顶格(cs_emit≥29.9=1e5无限常驻) /
      // 位置居中(0.5,0.5) / 半径0(精确点+免物理冻结)。随后下方owner job内
      // 重断言后rebuild(防排队job覆盖)。
      // (#2919)电场(sv7)发射位置切换 — 最大粒子数随位置分档(固定位置1/其余12):
      // 全图多电极才能跨图异性放电, 固定位置多粒会叠在同一点成死白团(#14861)。
      // 下方rebuildCurrentSlotEmitter按新粒数重建, 与滑条显示一致。
      if (selectedType_ == (int)ParticleType::Spark &&
          paramTexIdx_ == particles::kSparkFieldVariant + 1)
        particleCount_ = fieldCountDefaultForMode(emitPositionMode_);
      reassertPlacementDefaults();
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
      else if (emitPositionMode_ == 4 && isPlacementDomainType(selectedType_))
        // #12295 摆放域切固定位置: 必须在owner job内重断言摆放默认再重建 —
        // 面板改值与rebuild之间可能夹着先前排队的owner job(如select_type的
        // applyTypeDefaults会写回类型默认粒数12/寿命/位置), 若仅依赖上方
        // 面板赋值, rebuild会读到被覆盖后的旧值(症状: 摆放模式出现12个
        // 冻结粒子叠中心)。job内重断言=后写获胜, 与UI滑条显示一致。
        particleRunOnOwner([this] {
          reassertPlacementDefaults();
          rebuildCurrentSlotEmitter();
        });
      else
        rebuildCurrentSlotEmitter();
    }
  }
  {
    // 全部粒子发射率统一 0~30 (支持<1小数发射率, 如流星0.3/秒)
    // GPU emitAccumulator 浮点累积天然支持小数发射率 (0.3/s ≈ 每3.3秒1颗)
    float emitMin = 0.0f, emitMax = 30.0f;
    // 椋鸟(#2327): 锁定椋鸟变体(paramTexIdx 1-based=8)时上限500
    // — murmuration大群集结默认50/秒(300只6秒满群, 上限5000只)
    if (selectedType_ == (int)ParticleType::Bird && paramTexIdx_ == 8)
      emitMax = 500.0f;
    if (paramEmitRate_ > emitMax)
      paramEmitRate_ = emitMax;
    if (paramEmitRate_ < emitMin)
      paramEmitRate_ = emitMin;
    pSliderFloat(TI(u8"发射率(/秒)", "##emit").c_str(), &paramEmitRate_,
                 emitMin, emitMax, "%.3f");
  }
  if (isRipple && pSliderWasHovered())
    uiTip("%s",
                      _(u8"全图水波不发射粒子; 在图上移动/点击产生水波"));
  // === 最大粒子数 (v52: 从环境参数类别移到发射率下方) ===
  {
    // 烟花: 并发「一场烟花」(升空壳+爆花占位) 数; 非爆星/曳尾粒子总数
    const bool isFw = ((ParticleType)selectedType_ == ParticleType::Firework);
    const char *countLabel = isFw ? u8"烟花个数" : u8"最大粒子数";
    // UI上限与 createCustomEmitter 加载上限逐类型一致 —
    // 面板所见=持久化所存=重启所见 (体积天气上限=性能防护, 注释见 createCustomEmitter)
    // 上限表在particleCountCapOf(与自选窗口/多emitter钳制同源);
    // Bird锁定变体按变体放宽(椋鸟5000, #2327)
    int countMax =
        particleCountCapOf(selectedType_, panelCountCapVariant(selectedType_, paramTexIdx_));
    // #2905风主令: 烟雾最大粒子数调节范围0~100(下限0=完全关闭发射;
    // 其余类型保持下限1)
    const int countMin = (selectedType_ == (int)ParticleType::Smoke) ? 0 : 1;
    // 模型自选模式 — 数量由自选窗口逐分类管理, 本滑条禁用
    const bool vpickActive = variantPickActiveNow();
    if (particleCount_ > countMax)
      particleCount_ = countMax;
    if (particleCount_ < countMin)
      particleCount_ = countMin;
    ImGui::BeginDisabled(vpickActive);
    if (pSliderInt(TI(countLabel, "##count").c_str(), &particleCount_, countMin,
                   countMax)) {
      // 原地更新已有emitter的maxParticles, 不重建emitter
      // 重建会丢失per-emitter状态并触发initialFill爆发
      if (!emitterIds_.empty() && g_particleSystem) {
        int nEm = (int)emitterIds_.size();
        for (int id : emitterIds_) {
          EmitterConfig *emp = emById(id); // 路由
          if (!emp)
            continue;
          // #2905: 均分允许0(烟雾下限0=关闭发射; 旧max(,1)钳死下限)
          emp->maxParticles = (countMin == 0) ? (particleCount_ / nEm)
                                              : std::max(particleCount_ / nEm, 1);
        }
      }
    }
    ImGui::EndDisabled();
    if (vpickActive && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      uiTip("%s",
                        _(u8"自选模式下数量由「自选」窗口逐分类管理"));
    if (isFw && pSliderWasHovered())
      uiTip(
          "%s", _(u8"同时存在的烟花场数(升空至爆花消散); 爆星/曳尾不另占名额"));
  }
  if ((ParticleType)selectedType_ == ParticleType::Rain) {
    // 雨速由类型默认speedBase内部标定, 无用户可调项 (paramSpeed_滑条保留但雨不再展示)
    // 下限0 — 不透明度=彩虹清晰度, 0=最清晰必须可达
    pSliderFloat(TI(u8"不透明度", "##rainalpha").c_str(), &paramAlpha_,
                 0.0f, 1.0f, "%.3f");
    // 固定位置(彩虹)模式下语义提示
    if (emitPositionMode_ == 4 && pSliderWasHovered())
      uiTip("%s",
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
      if (g_particleSystem) {
        g_particleSystem->killTypeParticles(selectedType_);
        // #12349 器物连带清碎片(碎片持发射器配额, 孤儿碎片不清理会
        // 阻塞母体重发直至碎片寿终)
        int shardT = particles::artifactShardTypeId();
        if (shardT >= 0 && particles::isArtifactType(selectedType_))
          g_particleSystem->killTypeParticles(shardT);
      }
      if (g_particleSystemFS) {
        g_particleSystemFS->killTypeParticles(selectedType_);
        int shardT = particles::artifactShardTypeId();
        if (shardT >= 0 && particles::isArtifactType(selectedType_))
          g_particleSystemFS->killTypeParticles(shardT);
        fsPboInvalidate_ = true; // FS该类型粒子将被清 → 旧帧画面失效
      }
    }
  }
}

// 特效参数区 — refine3项19自renderUI提取(纯搬运; anyVfxChanged内聚本域)
void ParticleUI::particleUiRenderVfxParams(bool isRipple) {
  // (自定义参数永久开启, 不再有开关)
  bool anyVfxChanged = false;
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
         pt == ParticleType::SnowHail ||
         pt == ParticleType::Fire || pt == ParticleType::Firework ||
         pt == ParticleType::Smoke ||  // (#2641)云雾并入, CloudMist死槽
         pt == ParticleType::Ripple || pt == ParticleType::Bird ||
         pt == ParticleType::Insect || pt == ParticleType::Spark ||
         hasCustomPanel);   // (#2919)闪电类别删除(电场参数在Spark分支)
    if (showVfx) {
      ImGui::Separator();
      ImGui::TextColored(getAccentColor(), _(u8"特效参数"));
      if (isRipple && ImGui::IsItemHovered())
        uiTip("%s", _(u8"在图上移动/点击鼠标产生水波"));
      if (pt == ParticleType::Bird) {
        // 飞鸟: vfxA=扇翅频率, vfxC=鼠标吸引, vfxF=飞行速度 (类昆虫)
        pSliderFloat(TI(u8"扇翅频率", "##birdflap").c_str(), &vfxA_,
                     0.0f, 30.0f, "%.3f");
        if (pSliderWasHovered())
          uiTip("%s", _(u8"翅膀扇动频率(Hz). 锁定模型时用该鸟种默认, "
                                    u8"随机时各鸟种用各自频率"));
        vfxA_ = std::clamp(vfxA_, 0.0f, 30.0f);
        pSliderFloat(TI(u8"鼠标吸引", "##birdattract").c_str(), &vfxC_,
                     -1.0f, 1.0f, "%.3f");
        if (pSliderWasHovered())
          uiTip("%s",
                            _(u8"正值吸引(鸟群绕鼠标盘旋), 负值驱散(半径×0.33). 绝对值=影响半径(图片半宽的倍数)"));
        vfxC_ = std::clamp(vfxC_, -1.0f, 1.0f);
        mouseAttract_ = vfxC_;
        pSliderFloat(TI(u8"飞行速度", "##birdflyspd").c_str(), &vfxF_,
                     0.0f, 3.0f, "%.3f");
        if (pSliderWasHovered())
          uiTip("%s", _(u8"1=各鸟种原生速度, 0=悬停, 3=三倍速"));
        vfxF_ = std::clamp(vfxF_, 0.0f, 3.0f);
      } else if (pt == ParticleType::Insect) {
        pSliderFloat(TI(u8"翅膀频率", "##wingfreq").c_str(), &vfxA_,
                     0.0f, 30.0f, "%.3f");
        if (pSliderWasHovered())
          uiTip(
              "%s", _(u8"翅膀扇动频率(Hz). 蝴蝶/仙子默认3, 甲虫20, 蜜蜂30"));
        vfxA_ = std::clamp(vfxA_, 0.0f, 30.0f);
        pSliderFloat(TI(u8"发光强度", "##insectglow").c_str(), &vfxB_,
                     0.0f, 1.5f, "%.3f");
        if (pSliderWasHovered())
          uiTip("%s", _(u8"昆虫自发光强度: 0=熄灭(含虚幻种类), "
                                    u8"1.5=爆闪. 虚幻种类默认1.0, 其他默认0"));
        vfxB_ = std::clamp(vfxB_, 0.0f, 1.5f);
        pSliderFloat(TI(u8"鼠标吸引", "##attract").c_str(), &vfxC_,
                     -1.0f, 1.0f, "%.3f");
        if (pSliderWasHovered())
          uiTip("%s",
                            _(u8"正值吸引(昆虫绕鼠标飞行), 负值驱散(半径×0.33). 绝对值=影响半径(图片半宽的倍数)"));
        vfxC_ = std::clamp(vfxC_, -1.0f, 1.0f);
        mouseAttract_ = vfxC_;
        // 飞行速度倍率 — 1=各模型原生速度, 0=悬停, 最大3倍
        pSliderFloat(TI(u8"飞行速度", "##flyspd").c_str(), &vfxF_,
                     0.0f, 3.0f, "%.3f");
        if (pSliderWasHovered())
          uiTip(
              "%s", _(u8"1=各昆虫模型原生速度, 0=悬停, 3=三倍速"));
        vfxF_ = std::clamp(vfxF_, 0.0f, 3.0f);
      } else if (pt == ParticleType::Spark) {
        // 风主令#12378: 彩虹(sv9锁定)只显示「亮度」滑条(vfxD重语义=
        // 彩虹透明度0=无弧1=最亮, render弧alpha直读), 闪烁/速度滑条隐藏
        // (衬景粒零尺寸恒钉死, 参数无意义)
        const bool rbSv =
            selectedType_ == (int)ParticleType::Spark && paramTexIdx_ == 10;
        const bool aurora = paramTexIdx_ == particles::kSparkAuroraVariant + 1;
        if (rbSv || aurora) {
          if (aurora)
            pSliderFloat(TI(u8"速度系数", "##sparkspeed").c_str(), &vfxF_, 0.0f, 5.0f, "%.2f");
          pSliderFloat(TI(u8"亮度", "##sparkbright").c_str(), &vfxD_,
                       0.0f, 1.0f, "%.3f");
          vfxD_ = std::clamp(vfxD_, 0.0f, 1.0f);
        } else {
        // (#2919)流光·电场(sv7): 首位=电场强度(vfxB, ±1000万伏/米, 单位隐藏,
        // 微调步进0.1), 次位=充能时间(vfxC, 秒, 微调步进0.1)。
        // 「能量」为隐藏参数(无滑条): 粒子extra2.x, 满能量出生+损失后自动充能。
        if (paramTexIdx_ == (particles::kSparkFieldVariant + 1)) {
          pSliderFloat(TI(u8"电场强度", "##efstrength").c_str(), &vfxB_,
                       -particles::kFieldStrengthMaxKV,
                       particles::kFieldStrengthMaxKV, "%.0f", 1.0f);
          if (pSliderWasHovered())
            uiTip("%s", _(u8"电场强度: 正/负号=正/负电场; 0=逐粒子随机±5000万伏/米"
                          u8"(天然形成正负电场对); 超过空气击穿场强(干燥约300, "
                          u8"潮湿更低)即电离放电"));
          vfxB_ = std::clamp(vfxB_, -particles::kFieldStrengthMaxKV,
                             particles::kFieldStrengthMaxKV);
          pSliderFloat(TI(u8"充能时间", "##efcharge").c_str(), &vfxC_,
                       0.0f, 1000.0f, "%.1f", 0.1f);
          if (pSliderWasHovered())
            uiTip("%s", _(u8"充能时间: 电场能量损失后补满所需时间(默认10秒); "
                          u8"单次电离只损失部分能量, 正负电场贯通放电损失全部能量"));
          vfxC_ = std::clamp(vfxC_, 0.0f, 1000.0f);
        }
        // 流光: vfxA=闪烁频率(Hz) — 随机明灭(tick率=频率, 参考烟花闪烁半球主粒子);
        // 0=恒亮. 渲染期参数(vs每帧读emitter表), 拖动实时生效不清粒子
        pSliderFloat(TI(u8"闪烁频率(Hz)", "##sparkblink").c_str(), &vfxA_,
                     0.0f, 20.0f, "%.3f");
        vfxA_ = std::clamp(vfxA_, 0.0f, 20.0f);
        if (pSliderWasHovered() && paramTexIdx_ == (particles::kSparkFieldVariant + 1))
          uiTip("%s", _(u8"闪烁频率: 单电场随机放电的平均频率(Hz, 默认2); "
                        u8"单次放电持续0.5~8秒随机, 与充能时间共同决定同屏并存丝数"));
        // vfxD=亮度 — 全部流光变体点光照亮/变暗像素区域:
        // 正值照亮(趋向光色/白), 负值变暗; 1.0全白, -1.0全黑, 0=中性无效果
        // (实时渲染参数: FS每帧读uTypeVfx[4], 拖动即时生效不清粒子)
        pSliderFloat(TI(u8"亮度", "##sparkbright").c_str(), &vfxD_,
                     -1.0f, 1.0f, "%.3f");
        if (pSliderWasHovered())
          uiTip("%s",
                          _(u8"点光亮度: 正值照亮负值变暗像素区域, "
                            u8"1.0全白, -1.0全黑, 0无效果"));
        vfxD_ = std::clamp(vfxD_, -1.0f, 1.0f);
        // vfxF=速度系数 — 全部流光变体运动速度倍率: 1=原生, <0.1静止
        // (实时参数: CS物理每帧读emitParams.w缩放积分, 拖动即时生效)
        pSliderFloat(TI(u8"速度系数", "##sparkspeed").c_str(), &vfxF_,
                     0.0f, 5.0f, "%.3f");
        if (pSliderWasHovered())
          uiTip("%s",
                          _(u8"运动速度倍率: 1=原生速度, 0.5=半速, 5=五倍速; "
                            u8"小于0.1时粒子静止"));
        vfxF_ = std::clamp(vfxF_, 0.0f, 5.0f);
        }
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
        case ParticleType::CloudMist:  // (#2641)已并入烟雾 — 不可达, 同Smoke
        case ParticleType::Smoke:
          // (#12902②)全10变体统一三参数: 烟雾密度/烟雾覆盖率/变化速度
          // (热汽/酸雾/炊烟/黑烟/燃香的扩散速度/升腾速度已废除 —
          // 扩散=物理端固定档, 升腾=per-variant固定表)
          la = u8"烟雾密度";
          lb = u8"烟雾覆盖率";   // (#12797)云层coverage同语义: 门控可见烟比例
          lc = u8"变化速度";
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
            uiTip("%s",
                              _(u8"火焰强度: 0=几乎无火, 0.9=默认. "
                                u8"喷枪火焰=喷射长度; 喷射火舌=喷射力度(方向维持长度与平直度)"));
          vfxBChanged = pSliderFloat(TI(lb, "##vfxB").c_str(), &vfxB_, 0.0f, 1.5f, "%.3f");
          // (#12902②)全10变体统一变化速度0~1.5(烟组升腾0~10已废除)
          float vfxCMax = isRipple ? 1.0f : 1.5f;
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
            uiTip(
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
            uiTip("%s", _(u8"烟花升空/爆炸/碎裂音效总音量"));
        }
        // #12635-2/#2669 烟雾交互画笔(全局渲染属性非per-emitter; 云交互#2663
        // 同款语义: 正=生成轨迹烟带/负=驱散吹洞, Shift临时切换驱散×2) —
        // 直写双系统; 持久化经exportSettings(s.smokeBrushK)auto-save;
        // 不走anyVfxChanged(会kill重发清烟场)
        if (pt == ParticleType::Smoke) {
          // (#12811)烟雾vfx=实时通道直写双系统(不走typeVfx_每帧per-emitter
          // 后写覆盖=多emitter共存时滑条失效根因; 密度/覆盖率/变化速度/
          // 升腾速度/交互全部render端逐帧消费, 无需kill+重发清场)
          // vfxD=云组szHi(无滑条, 变体默认0.8经applySmokeVariantDefaults)
          if (particles::g_particleSystem)
            particles::g_particleSystem->setSmokeVfx(vfxA_, vfxB_, vfxC_, vfxD_);
          if (particles::g_particleSystemFS)
            particles::g_particleSystemFS->setSmokeVfx(vfxA_, vfxB_, vfxC_, vfxD_);
          // 当前变体直写(轨迹生成色/march per-variant分支; 0-based)
          int ssvNow = (paramTexIdx_ > 0) ? (paramTexIdx_ - 1)
                                          : (isSmokeCloudVariant(0) ? 0 : 5);
          if (particles::g_particleSystem)
            particles::g_particleSystem->setSmokeVariantIdx(ssvNow);
          if (particles::g_particleSystemFS)
            particles::g_particleSystemFS->setSmokeVariantIdx(ssvNow);
          if (pSliderFloat(TI(u8"烟雾交互", "##smokebrush").c_str(),
                           &smokeBrushK_, -1.0f, 1.0f, "%.2f")) {
            if (particles::g_particleSystem)
              particles::g_particleSystem->setSmokeBrushK(smokeBrushK_);
            if (particles::g_particleSystemFS)
              particles::g_particleSystemFS->setSmokeBrushK(smokeBrushK_);
          }
          if (pSliderWasHovered())
            uiTip("%s",
              _(u8"鼠标轨迹划过烟雾: 正=生成烟带, 负=驱散吹洞(永久); 按住Shift临时切换驱散并加倍(云交互同款)"));
        }
        if (pt == ParticleType::Ripple) {
          if (pSliderFloat(TI(u8"衰减速度", "##vfxD").c_str(), &vfxD_, 0.0f, 1.5f, "%.3f")) anyVfxChanged = true;
          if (pSliderWasHovered())
            uiTip("%s", _(u8"越大消失越快; 0=永不衰减, 0.60=默认, 顶格≈1秒平复"));
          if (pSliderFloat(TI(u8"透视效果", "##vfxE").c_str(), &vfxE_, 0.0f, 1.0f, "%.3f")) anyVfxChanged = true;
          if (pSliderWasHovered())
            uiTip("%s", _(u8"0=俯视圆波; 1=全图透视, 波纹压扁为宽8×高1 (不限制区域/高度)"));
          if (pSliderFloat(TI(u8"波纹速度", "##vfxF").c_str(), &vfxF_, 0.0f, 2.0f, "%.3f")) anyVfxChanged = true;
          if (pSliderWasHovered())
            uiTip("%s", _(u8"波纹传播速度倍率; 0.6=默认, 越大扩散越快"));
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
            bool slidChanged = pSliderFloat(TI(pp.label.c_str(), id).c_str(),
                                            val, pp.minV, pp.maxV, fmt);
            if (slidChanged)
              anyVfxChanged = true;
            if (pSliderWasHovered() && !pp.tip.empty())
              uiTip("%s", _(pp.tip.c_str()));
            *val = std::clamp(*val, pp.minV, pp.maxV);
            // #2605: 器物密度滑条活接(per-variant) — 当前变体user.x
            // (随机模式=全部变体); c2浮力按变体覆盖即时生效
            if (slidChanged &&
                particles::isArtifactType(selectedType_) &&
                pp.param == "vfxA") {
              particles::artifactApplyDensity(
                  selectedType_, paramTexIdx_ - 1, *val);
            }
            // #2432需求2(#11494): 导入类型密度滑条活接 — label约定匹配
            // (生成脚本panel声明同源): 即时ParticleRegistry::setDensity
            // (物理uTypeDensityArr版本驱动缓存刷新) + 回写脚本CFG防抖热重载。
            // (#2605器物类型走上方per-variant活接, 不进本分支)
            if (slidChanged &&
                selectedType_ >= (int)ParticleType::Count &&
                !particles::isArtifactType(selectedType_) &&
                isImportDensityLabel(pp.label)) {
              auto tm = ParticleRegistry::instance().getTypeMeta(selectedType_);   // 快照
              if (tm)
                importDensityChanged(tm->name, *val);
            }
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
            uiTip("%s",
                              _(u8"正值吸引(鱼群绕鼠标游聚), 负值驱散(半径×0.33). 绝对值=影响半径(图片半宽的倍数)"));
          vfxC_ = std::clamp(vfxC_, -1.0f, 1.0f);
          mouseAttract_ = vfxC_;
          // 尾摆幅度 (vfxB, 自旧vfxC迁入 — VS sway消费; 0=定帧 glideFish)
          if (pSliderFloat(TI(u8"尾摆幅度", "##fishsway").c_str(), &vfxB_,
                           0.0f, 1.5f, "%.3f")) anyVfxChanged = true;
          if (pSliderWasHovered())
            uiTip("%s", _(u8"鱼尾/身体游动波幅度: 0=定帧展示, 0.60=标定, 1.5=狂摆"));
          vfxB_ = std::clamp(vfxB_, 0.0f, 1.5f);
          // 游动速度系数 — 实际游速=物种巡航×系数
          // (vfxF→emitParams.w→cs_physics maxSpdF×flyMulF/cs_emit与cpuBurst
          //  出生初速×flyMulF, 0~3与滑条一致; 与飞鸟/昆虫"飞行速度"同管线,
          // 应用走applyCustomParamsToEmitters通用同步, i18n经TI/_)
          if (pSliderFloat(TI(u8"游动速度", "##fishspd").c_str(), &vfxF_,
                           0.0f, 3.0f, "%.2f")) anyVfxChanged = true;
          if (pSliderWasHovered())
            uiTip("%s", _(u8"游速倍率: 0=悬停, 1.0=原速, 3.0=极速"));
          vfxF_ = std::clamp(vfxF_, 0.0f, 3.0f);
        }
        // 雪雹 vfxD 发光强度 (无vfxE坠速/vfxF翻滚滑条)
        // 标签"发光强度" — 同昆虫滑条语义;
        // 全10变体均消费emitGain
        if (pt == ParticleType::SnowHail) {
          if (pSliderFloat(TI(u8"发光强度", "##boltD").c_str(), &vfxD_, 0.0f, 1.5f, "%.3f")) anyVfxChanged = true;
          if (pSliderWasHovered())
            uiTip("%s", _(u8"全部变体自发光强度: 0=熄灭, 0.6=默认, 1.5=爆闪"));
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
            uiTip("%s",
                              _(u8"火焰喷射方向; 12=向上. 根部沿此方向喷出, 尾部逐渐上飘 "
                                u8"(喷枪火焰几乎不飘, 喷射火舌按强度维持方向)"));
        }
        if (pt == ParticleType::CloudMist ||  // (#2641)已并入烟雾(不可达)
            pt == ParticleType::Smoke) {
          if (pSliderWasHovered()) {
            // (#12902②)全10变体统一: 密度/覆盖率/变化速度
            uiTip(
                "%s",
                _(u8"烟雾密度: 0=不可见, 0.5=半透, 1.5=满浓度; "
                  u8"烟雾覆盖率: 云层coverage同语义, 控制可见烟团比例; "
                  u8"变化速度: 形态演化(0=冻结, 0.5=缓滚, 1.5=翻涌)"));
          }
        }
      }
      // 仅在滑条实际被拖动时写入emitter (避免打开面板时覆盖emitter真实值)
      if (anyVfxChanged) {
        // 非环境特效参数变更 → 清除该类型所有粒子, 由发射器按新参数即时重发
        // (水波/雨在 killTypeParticles 内部豁免; 环境参数风力/风向不在此触发)
        // 当前slot可能在FS系统 → 双系统都清该类型(无emitter侧零开销)
        // #12349 器物豁免: vfxA密度/vfxB破损均为实时通道(VS逐帧消费
        // varParams/emitter值, 碎裂按前值extra2.z选片) — kill+重发会
        // 重置损伤进程(前值归0)且拖动破损时疯狂重发
        const bool artNoKill =
            particles::isArtifactType((int)pt);
        // (#12811)烟雾豁免: vfx密度/覆盖率/变化速度/升腾全部实时通道
        // (march/merge逐帧消费, 上方每帧直写) — kill+重发会清场重育
        // =拖滑条时烟体反复消失重长, 观感「参数无效」且打断场演化
        const bool smokeNoKill = (pt == ParticleType::Smoke);
        if (g_particleSystem && !artNoKill && !smokeNoKill) {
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
}

// 自定义颜色/各向异性/法线贴图 — refine3项19自renderUI提取(纯搬运; 返回colorEnabled供推送块)
bool ParticleUI::particleUiRenderColorAniso(bool isRipple) {
  // v45: 自定义颜色 — 随机模型禁用开关, 不显示多余文字
  ImGui::Separator();
  const bool randomModel = (paramTexIdx_ == 0);
  // #2432风主令: 动态注册类型(导入3D模型)随机模式也允许自定义颜色 —
  // 整组变体统一染色(mesh FS 贴图乘vColor; 纯色材质组=本色不受影响)
  const bool dynImportType =
      selectedType_ >= (int)ParticleType::Count && selectedType_ < kMaxParticleTypes &&
      ParticleRegistry::instance().getTypeMeta(selectedType_) != nullptr;
  // 昆虫: INI中color_enabled=true的变体强制启用自定义颜色
  bool forceInsectColor = false;
  if (!randomModel && (ParticleType)selectedType_ == ParticleType::Insect) {
    forceInsectColor = InsectConfigManager::instance().get(paramTexIdx_ - 1).colorEnabled;
  }
  bool colorEnabled = (useCustomColor_ || forceInsectColor) &&
                      (!randomModel || dynImportType);
  // 风主令#12378: 彩虹(sv9锁定)禁用自定义颜色 — 彩虹七色由FS固定
  const bool rbLockC = selectedType_ == (int)ParticleType::Spark &&
      (paramTexIdx_ == 10 || paramTexIdx_ == particles::kSparkAuroraVariant + 1);
  if (rbLockC)
    ImGui::BeginDisabled();
  ImGui::BeginDisabled(isRipple);
  // v45: 随机模型时禁用颜色开关(导入模型类型除外)
  if (randomModel && !dynImportType)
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
    colorEnabled = (useCustomColor_ || forceInsectColor) &&
                   (!randomModel || dynImportType);
  }
  if (ImGui::IsItemHovered())
    uiTip("%s",
                      _(u8"关闭时使用粒子默认颜色. 随机模型时颜色忽略(导入模型类型除外)"));
  if (randomModel && !dynImportType)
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
  if (rbLockC)
    ImGui::EndDisabled(); // 彩虹: 自定义颜色组禁用结束
  // v46: 各向异性 — 照自定义颜色模式做: checkbox+色块+强度, 只占一行
  // 风主令#12378: 彩虹(sv9锁定)禁用各向异性/法线贴图(对FS弧无意义)
  {
    ImGui::Separator();
    if (rbLockC)
      ImGui::BeginDisabled();
    bool anisoEnabled = (anisoMode_ >= 1);
    ImGui::Checkbox(TI(u8"异向偏色", "##aniso").c_str(), &anisoEnabled);
    if (ImGui::IsItemHovered())
      uiTip("%s", _(u8"掠射角边缘散射光效. 关闭=无散射"));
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
    ImGui::Checkbox(TI(u8"凹凸贴图", "##normalmap").c_str(),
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
      uiTip(
          "%s",
          _(u8"程序化生成的凹凸贴图, 影响高光和异向偏色的方向性效果"));
  }
  if (rbLockC)
    ImGui::EndDisabled(); // 彩虹: 各向异性+法线贴图禁用结束
  ImGui::EndDisabled(); // 收口4918 BeginDisabled(isRipple)禁用域(丢失致泄漏:
                        // NewFrame重置ItemFlagsStack使was_disabled恒false,
                        // isRipple=true时Style.Alpha每帧*=DisabledAlpha指数
                        // 衰减至0 → imgui 8259 全部窗口Hidden → 全UI隐形)
  return colorEnabled;
}

// panelChanged变更驱动推送 — refine3项19自renderUI提取(纯搬运)
void ParticleUI::particleUiPushPanelToEmitters(bool colorEnabled) {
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
      si2[8] = (int)stardustEnabled_; si2[9] = (int)pixelCollision_;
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
        // 上限per-variant(Bird锁定变体放宽: 椋鸟5000, #2327)
        int qty = variantCounts_[em.textureIndex];
        const int vpickCap = particleCountCapOf(
            selectedType_,
            panelCountCapVariant(selectedType_, em.textureIndex + 1));
        em.maxParticles = std::clamp(qty, 1, (std::max)(vpickCap, 1));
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
      em.pixelCollision = pixelCollision_;
      // (#14817) 火焰sep发射分离覆写已删(同applyCustomParamsToEmitters):
      // 发射域由applyEmitterPose按模式每帧单源管理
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

// 环境参数折叠类别 — refine3项19自renderUI提取(纯搬运; 区段Separator由主函数编排)
void ParticleUI::particleUiRenderEnvParams(bool isRipple) {
  if (ImGui::CollapsingHeader(TI(u8"环境参数", "###envparams").c_str())) {

  // 视角(俯→仰)滑条在主面板「发射位置」上方
  // v40/v52: 方向光照 — per-emitter 参数, 随当前slot设置/写入, 并入环境参数类别
  pSliderFloat(TI(_(u8"光照水平角度"), "##lightRoll").c_str(),
               &lightDirRoll_, 0.0f, 360.0f, "%.0f°");
  if (pSliderWasHovered())
    uiTip("%s", _(u8"光源水平旋转 0-360°: 0°=左亮, 90°=上亮, 180°=右亮, 270°=下亮"));
  pSliderFloat(TI(_(u8"光照俯仰角度"), "##lightPitch").c_str(),
               &lightDirPitch_, 0.0f, 360.0f, "%.0f°");
  if (pSliderWasHovered())
    uiTip(
        "%s",
        _(u8"光照模式 0-360°: 0°=正面全亮, 90°=上方亮(方向光), 180°=逆光边缘亮, 270°=全暗"));
  pSliderFloat(TI(_(u8"光照强度"), "##lightStr").c_str(),
               &lightDirStr_, 0.0f, 2.0f, "%.3f");
  if (pSliderWasHovered())
    uiTip("%s", _(u8"0=纯环境光, 1=默认(方向光+环境光), 2=强方向光对比"));
  // per-emitter: 不再写全局, 实时更新在下方emitter循环中
  // v50: 环境光系数 (全图平均色环境光的强度倍率)
  pSliderFloat(TI(_(u8"环境光系数"), "##envAmbCoef").c_str(),
               &envAmbientCoef_, 0.0f, 2.0f, "%.3f");
  if (pSliderWasHovered())
    uiTip(
        "%s", _(u8"环境光=全图平均色×此系数, 0=暗, 0.8=默认, 1=亮"));

  // v52: 外部风力叠加系数并入环境参数类别 (原独立类别去除)
  // per-type 独立参数: 微风/声浪系数由 applyTypeDefaults() 设置默认值
  // 用户可通过滑条调节, 切换类型/恢复默认时重置为该类型的默认值
  // #2725: 滑条改0~1.0档位域(显示值=内部值/满档, 满档=kBreeze/kAirwaveScaleMax,
  // 与GPU端归一同语义) — 原始数值过大语义模糊; 内部存储/持久化/默认值/实际
  // 效果均不变, 类型默认值自动显示为等效档位(如20000→0.25, 15000→0.5)
  {
    float breezeUi = breezeScale_ / kBreezeScaleMax;
    if (pSliderFloat(TI(u8"微风系数", "##breeze").c_str(), &breezeUi, 0.0f,
                     1.0f, "%.3f", 0.001f))
      breezeScale_ = breezeUi * kBreezeScaleMax;  // 仅交互变更时回写(防浮点环回误差误判变更)
    if (pSliderWasHovered())
      uiTip("%s",
          _(u8"粒子受微风影响的响应档位: 0=不受影响, 1=满档"));
  }
  {
    float airwaveUi = airwaveScale_ / kAirwaveScaleMax;
    if (pSliderFloat(TI(u8"声浪系数", "##airwave").c_str(), &airwaveUi, 0.0f,
                     1.0f, "%.3f", 0.001f))
      airwaveScale_ = airwaveUi * kAirwaveScaleMax;
    if (pSliderWasHovered())
      uiTip("%s",
          _(u8"粒子受声浪影响的响应档位: 0=不受影响, 1=满档"));
  }

  // v52: 像素碰撞并入环境参数类别 (原「碰撞」类别去除)
  ImGui::BeginDisabled(isRipple);
  ImGui::Checkbox(TI(u8"像素碰撞", "##pcoll").c_str(),
                  &pixelCollision_);
  ImGui::EndDisabled();
  } // 环境参数折叠类别 (默认折叠)
}

// 自动持久化 — refine3项19自renderUI提取(纯搬运)
void ParticleUI::particleUiRenderAutoSave() {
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
      // 保存条件: 有预设/本图已有保存记录/当前槽发射器已建
      // (#10321风主令: 空列表点「自定义」类型按钮=用户已显式配置 —
      // 首槽即时落盘, 粒子列表立即显示新粒子; 空面板无发射器不写盘
      // 语义保留)
      bool shouldSave = currentPreset_ >= 0 || hasExistingSettings ||
                        !emitterIds_.empty();
      if (shouldSave) {
        configuredImage_ = curPath;   // 本图确有面板槽配置(数据/预设/已建发射器) → 绑定归属
        // 确保有vector且currentSlot_有效
        auto &vec = g_overlay.imageParticles[curPath];
        bool firstSlot = vec.empty();
        if (firstSlot)
          vec.push_back(newSettings);
        if (currentSlot_ < 0 || currentSlot_ >= (int)vec.size())
          currentSlot_ = 0;
        // 字段级比较 — memcmp会连同bool后padding垃圾字节(栈残留
        // 逐帧变化)一起比较, 每帧误判changed→saveToJson每帧
        // 全量写盘(SSD磨损+I/O卡顿); operator==对padding免疫
        // (首槽推入强制视为变更 — 即时写盘, 否则仅在下次滑条改动时落盘)
        bool changed = firstSlot || vec[currentSlot_] != newSettings;
        if (changed) {
          vec[currentSlot_] = newSettings;
          lastAppliedSettings_ =
              vec; // 与磁盘状态同步, 供无currentImage回退路径使用
          g_overlay.save(curPath);
        }
      }
    }
  }
}

// 固定发射位置十字星图标 — refine3项19自renderUI提取(纯搬运)
void ParticleUI::particleUiRenderEmitIcons() {
  // ── 固定发射位置十字星图标 — 全部固定位置slot同时显示 ──
  // (面板关闭时renderUI早退, 不走这里)
  if (isEmitIconVisible()) {
    int count = emitIconSlotCount(); // 真实slot列表(空=无光标, #2672)
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    float hovX = 0, hovY = 0;
    bool hasHover = false;
    int hoverSlot = emitIconHitAll(ImGui::GetIO().MousePos.x,
                                   ImGui::GetIO().MousePos.y);
    // #12378 悬浮提示3秒自动消失: 首次hover起计时, 光标离开复位
    static float s_emitTipT0 = -1.0f;
    double nowT = ImGui::GetTime();
    if (hoverSlot < 0)
      s_emitTipT0 = -1.0f;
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
        // #12378/#2764 悬浮提示编辑操作 — 固定位置(mode4)十字光标三手势
        // 「左键移动/滚轮缩放/右键旋转」全类型统一;
        // 连续悬浮3秒后自动消失(计时器在循环外, 离开十字标记复位)
        if (si == hoverSlot) {
          if (s_emitTipT0 < 0.0f)
            s_emitTipT0 = (float)nowT;
          if (nowT - s_emitTipT0 < 3.0)
            uiTip("%s", _(u8"鼠标左键移动，滚轮缩放，右键旋转"));
        }
      }
    }
    (void)hasHover; (void)hovX; (void)hovY;
  }
}

void ParticleUI::renderUI() {
  // ── 编排函数(refine3项19: 原2328行按域拆分为16个域函数, 纯搬运) ──
  particleUiFrameTicks();
  particleUiVideoModeGuard();

  if (!showUI_) {
    psnap::close(snap_);
    panelRectValid_ = false;
    emitIconDragging_ = false; // 面板关闭时复位图标拖拽
    emitIconRotating_ = false; // #12295 面板关闭时复位摆放旋转拖拽
    variantPickOpen_ = false;  // 面板关闭时关自选窗口
    return;
  }

  // ── 每次打开时重新定位: 对齐图片右边缘和顶部 (统一吸附管理器) ──
  bool justOpened = !snap_.wasOpen;
  psnap::frame(snap_, {/*snapX*/ 1, /*snapY*/ 3,
                       /*freeX*/ -1e9f, /*freeY*/ -1e9f,
                       /*estW*/ uiPx(340.0f), /*estH*/ uiPx(600.0f),
                       /*name*/ "particle"});

  particleUiReopenRestore(justOpened);

  float realSW = g_viewer.screenW > 0 ? g_viewer.screenW : 1920.0f;
  float realSH = g_viewer.screenH > 0 ? g_viewer.screenH : 1080.0f;

  if (justOpened) {
    // 面板宽度自适应字号: 基准340px × uiPanelScale (字体放大等比放大防裁切)
    // (位置/吸附/跟随由 psnap::frame 统一处理)
    ImGui::SetNextWindowSize(ImVec2(uiPx(340.0f), uiPx(600.0f)),
                             ImGuiCond_FirstUseEver);
  }
  ImGui::SetNextWindowSizeConstraints(
      ImVec2(uiPx(300.0f), 100.0f),
      ImVec2(uiPx(500.0f), (std::min)(uiPx(2000.0f), realSH - 16.0f)));

  ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize;

  if (!ImGui::Begin(_(u8"特效编辑"), &showUI_, flags)) {
    psnap::end(snap_); // 折叠/裁剪时仍需维护吸附状态机
    panelRectValid_ = false;
    ImGui::End();
    return;
  }

  float contentW = ImGui::GetWindowContentRegionMax().x -
                   ImGui::GetWindowContentRegionMin().x;
  ImGui::PushItemWidth(contentW * 0.5f);

  particleUiRenderSlotBar(contentW);

  // #2432需求2: 导入向导弹窗(文件解析/参数确认/脚本生成装载)
  particles::drawImportWizard();

  ImGui::Separator();
  particleUiRenderPresetList(contentW);

  ImGui::Separator();
  particleUiRenderPresetActionRow(contentW);
  particleUiRenderTypeButtons(contentW);

  const bool isRipple = ((ParticleType)selectedType_ == ParticleType::Ripple);
  // v52: 环境参数折叠类别整体移至面板底部 (见下方「碰撞」原位置)

  ImGui::Separator();
  ImGui::TextColored(getAccentColor(), _(u8"粒子参数"));
  particleUiRenderRestoreDefaultsBtn();

  // (自定义参数永久开启, 不再有开关)
  {
    ImGui::BeginDisabled(isRipple);
    particleUiRenderVariantSelect();
    particleUiRenderCoreParams(isRipple);
    ImGui::EndDisabled();
    particleUiRenderVfxParams(isRipple);
    const bool colorEnabled = particleUiRenderColorAniso(isRipple);
    particleUiPushPanelToEmitters(colorEnabled);
  }

  // v52: 环境参数折叠类别位于面板底部 (默认折叠)
  // 内含: 方向光照4参数 + 微风/声浪系数 + 像素碰撞
  // (视角滑条在主面板「发射位置」上方, 水波时禁用)
  // (风力/风向/湍流滑条已废除 — 粒子受风统一为全局微风/声浪风力风向+全局湍流,
  //  微风面板调节; 水波风生微波同步改用全局风)
  ImGui::Separator();
  particleUiRenderEnvParams(isRipple);

  ImGui::Separator();
  particleUiRenderAutoSave();

  ImGui::PopItemWidth();

  // ── 面板吸附/跟随/拖拽磁吸/夹屏: psnap::end 统一收尾 (#2603) ──
  psnap::end(snap_);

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

  particleUiRenderEmitIcons();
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
  // 局部构造+成功后发布 — 禁止半初始化实例暴露到全局指针:
  // init耗时数秒(纹理+GPU池), 窗口期内主线程setCurrentImage→
  // applySettingsList→setupEnvironment会解引用尚未创建的g_particleSystem
  // (实测崩溃: crash 20261012_131424 setupEnvironment+0x46)。
  ParticleUI* ui = new ParticleUI();
  if (!ui->init(screenW, screenH)) {
    delete ui;
    return false;
  }
  g_particleUI = ui;
  // Load custom presets from config
  if (!g_config.particleCustomPresets.empty()) {
    try {
      auto root = nlohmann::json::parse(g_config.particleCustomPresets);
      if (root.is_array()) {
        std::vector<CustomPreset> presets;
        for (const auto &p : root) {
          CustomPreset cp;
          cp.name = p.value("name", _(u8"未命名"));
          cp.settings.preset =
              (int)PresetEffect::CustomPresetBase + (int)presets.size();
          cp.settings.particleCount = p.value("count", 80);
          // (旧档windStrength/windDirection/turbulence字段已废除, 读取忽略)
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
          cp.settings.paramWindFactor = p.value("paramWindFactor", 1.0f);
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
          cp.settings.smokeBrushK = std::clamp(
              p.value("smokeBrushK", -0.2f), -1.0f, 1.0f);   // #12635-2/#13085
          cp.settings.glowR = p.value("glowR", 0.2196f);
          cp.settings.glowG = p.value("glowG", 0.7412f);
          cp.settings.glowB = p.value("glowB", 0.9725f);
          cp.settings.fwSfxVolume = p.value("fwSfxVolume", 0.0f);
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
          cp.settings.placeYaw = p.value("placeYaw", 0.0f);
          cp.settings.placePitch =
              std::clamp(p.value("placePitch", 0.0f), -1.55f, 1.55f);
          presets.push_back(cp);
        }
        // 导入预设(name==selectedTypeName)按ident去重, 保留首个并重排编号
        std::vector<std::string> seenIdents;
        std::vector<CustomPreset> uniq;
        uniq.reserve(presets.size());
        for (auto &cp : presets) {
          const std::string &idn = cp.settings.selectedTypeName;
          if (!idn.empty() && cp.name == idn) {
            bool dup = false;
            for (const auto &seen : seenIdents)
              if (seen == idn) { dup = true; break; }
            if (dup) continue;
            seenIdents.push_back(idn);
          }
          cp.settings.preset =
              (int)PresetEffect::CustomPresetBase + (int)uniq.size();
          uniq.push_back(std::move(cp));
        }
        presets.swap(uniq);
        g_particleUI->setCustomPresets(presets);
      }
    } catch (const nlohmann::json::exception& e) {
      LOGW("[粒子UI] 自定义预设JSON损坏(无自定义预设): %s\n", e.what());
    } catch (const std::exception& e) {
      LOGW("[粒子UI] 自定义预设加载异常: %s\n", e.what());
    } catch (...) {
      LOGW("[粒子UI] 自定义预设加载未知异常\n");
    }
  }
  return true;
}

ParticleSettings ParticleUI::getSettings() const {
  // 值初始化{}压平栈残留padding — 5个bool后各3字节padding为栈
  // 垃圾(逐帧变化); 比较已用operator==(padding免疫, 见下自动持久化块),
  // 此处零初始化为防御性加固(防memcmp复用复发每帧写盘)
  ParticleSettings s{};
  s.preset = currentPreset_;
  s.particleCount = particleCount_;
  s.scope = (int)scope_;
  // 单粒子类型详细参数
  s.selectedType = selectedType_;
  // 动态类型名字同步(面板→设置的持久化方向;
  // 休眠槽(扩展缺席meta=null)回填setMembersFromSettings存下的备忘,
  // 保证面板任何回写/resave不丢名)
  if (selectedType_ >= (int)ParticleType::Count) {
    auto tm = ParticleRegistry::instance().getTypeMeta(selectedType_);   // 快照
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
  s.placeYaw = placeYaw_;
  s.placePitch = placePitch_;
  s.vfxA = vfxA_;
  s.vfxB = vfxB_;
  s.vfxC = vfxC_;
  s.vfxD = vfxD_;
  s.vfxE = vfxE_;
  s.vfxF = vfxF_;
  s.smokeBrushK = smokeBrushK_;   // #12635-2 烟雾交互画笔(auto-save链)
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
  placeYaw_ = s.placeYaw;
  placePitch_ = std::clamp(s.placePitch, -1.55f, 1.55f);
  vfxA_ = s.vfxA;
  // #2605: 器物 — 密度滑条显示回真(per-variant varParams权威,
  // 防存档stale vfxA误导; 密度=变体级数据而非槽级)
  if (particles::isArtifactType(selectedType_))
    vfxA_ = particles::artifactVariantDensity(selectedType_, paramTexIdx_ - 1);
  vfxB_ = s.vfxB;
  vfxC_ = s.vfxC;
  vfxD_ = s.vfxD;
  vfxE_ = s.vfxE; // 直接读角度0~360°, 不兼容旧时钟档
  vfxF_ = s.vfxF;
  smokeBrushK_ = s.smokeBrushK;   // #12635-2 烟雾交互画笔
  // 流光(Spark)速度系数语义升级迁移: 旧档vfxF=0.0(从未设置的旧默认,
  // 旧UI无此滑条恒存0)按新语义会变"静止" — 归一到原生速度1.0;
  // 用户主动设置的小值(0.001~0.1静止带)不受影响;
  // 光影(sv0)默认静止(0)是本义不迁移
  const bool legacySpark = selectedType_ == (int)ParticleType::Spark &&
                           paramTexIdx_ != particles::kSparkAuroraVariant + 1;
  if (legacySpark && vfxF_ <= 0.0f &&
      paramTexIdx_ != 1)
    vfxF_ = getDefaultVfxF(ParticleType::Spark);
  // 流光亮度迁移: 旧档vfxD=0.0(旧UI无此滑条恒存0; 0=发光变体全灭
  // 不可见, 几乎不可能是用户意图) — 归一到变体级默认亮度
  if (legacySpark && vfxD_ == 0.0f) {
    if (paramTexIdx_ == 10)   // 彩虹(sv9): 重语义=弧透明度, 走变体默认
      vfxD_ = sparkRainbowBrightnessDefault();
    else
      vfxD_ = getDefaultVfxD(ParticleType::Spark, paramTexIdx_ - 1);
  }
  // 光影(sv0)发光强度vfxA迁移: 旧语义为亮片发光默认0.7,
  // 新语义为屏幕光照核半径系数默认0 — 恰为旧默认值时归0
  if (selectedType_ == (int)ParticleType::Spark && paramTexIdx_ == 1 &&
      vfxA_ == 0.7f)
    vfxA_ = 0.0f;
  // 光影(sv0)大小语义迁移: 旧档paramSize=旧粒子大小语义(小值,
  // 光斑=2×小值=小亮片); 新语义=光照半径=发射半径er像素 — 按当前er重算
  if (selectedType_ == (int)ParticleType::Spark && paramTexIdx_ == 1) {
    paramSize_ = sparkLightHalfRadius(emitRadius_, scopeW_, scopeH_);
  }
  glowR_ = s.glowR;
  glowG_ = s.glowG;
  glowB_ = s.glowB;
  fwSfxVolume_ = std::clamp(s.fwSfxVolume, 0.0f, 1.0f);
  fwMaxRandomKinds_ = std::clamp(s.fwMaxRandomKinds, 1, 10);
  viewAngle_ = s.viewAngle;
  // 加载设置后同步 mouseAttract_ ← vfxC_ (否则鼠标吸引参数无效果)
  mouseAttract_ = vfxC_;
  // #12635-2 烟雾交互画笔: 加载设置后同步到渲染系统(主+FS双系统)
  if (particles::g_particleSystem)
    particles::g_particleSystem->setSmokeBrushK(smokeBrushK_);
  if (particles::g_particleSystemFS)
    particles::g_particleSystemFS->setSmokeBrushK(smokeBrushK_);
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

// (#3071 F8) 程序化打开"模型自选"窗口(rpc variant_pick, 测试入口):
// 只置请求标志, 由renderVariantPicker帧首消费 — 同"自选"按钮状态语义。
void ParticleUI::requestOpenVariantPick() { variantPickReq_ = true; }

// 模型自选窗口 — "分类"=随机时"自选"按钮弹出的独立小窗口。
// 每分类一行数量滑条(0~类型上限, 带左右微调按钮); ≤12行窗口自适应高度,
// >12行列表区固定12行高+滚动条; 底部居中"取消"(恢复全0=回随机模式)与
// "确定"(应用列表; 持久化经auto-save自动写图片json)。
// 窗口宽度自适应最长分类名(滑条区基准宽+标签宽, 长名自动加宽)。
// 列表数据源=fillVariantNames(内置名+lua register_variant动态域合并,
// 运行期注册/改名/注销每帧即时刷新 — 零硬编码, 支持扩展)。
void ParticleUI::renderVariantPicker() {
  // (#3071 F8) rpc variant_pick 请求 → 与"自选"按钮同状态语义打开窗口。
  // 消费须先于下方开窗判定(窗口关闭时请求仍要生效); 当前类型无多分类
  // (≤1变体, 按钮本不该可见)时丢弃请求, 同按钮可见性防御。
  if (variantPickReq_) {
    variantPickReq_ = false;
    const char *names[kMaxVariantsPerType];
    int n = fillVariantNames(selectedType_, names);
    if (n > 1) {
      // 窗口初值=持久化自选数据(无则全0), 同"自选"按钮
      variantPickBufN_ = n;
      for (int i = 0; i < n; i++)
        variantPickBuf_[i] =
            (i < variantCountN_) ? (std::max)(variantCounts_[i], 0) : 0;
      variantPickOpen_ = true;
      variantPickPlaced_ = false;
    }
  }
  if (!variantPickOpen_)
    return;
  // 数据源: 与"分类"下拉框同款(内置+registry动态域, 每帧刷新支持lua扩展)
  const char *variantNames[kMaxVariantsPerType];
  int variantCount = fillVariantNames(selectedType_, variantNames);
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
  float labelMaxW = 0.0f; // 最长分类名宽(右侧标签由 uisl 控件绘制在滑条区右侧)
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
    // 行上限per-variant(Bird变体放宽: 椋鸟5000, #2327); 其余=类型上限
    const int rowCap = particleCountCapOf(
        selectedType_, panelCountCapVariant(selectedType_, i + 1));
    pSliderInt(rowLabel, &variantPickBuf_[i], 0, rowCap, "%d");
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
  // 火/烟雾(含云组变体): ImageArea 裁到图片, 外侧条带完全不可见 → 顶部/底部锚在内侧
  const int t = s.selectedType;
  const bool isBird = (t == (int)ParticleType::Bird);
  const bool volInside =
      (t == (int)ParticleType::Fire || t == (int)ParticleType::CloudMist ||
       t == (int)ParticleType::Smoke);  // CloudMist=旧云雾槽(#2641并入烟雾)
  // 流光流星(sv8): ImageArea外完全不可见 + 流星高速短命(1~2s)没有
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
  // createCustomEmitter/emitters.update。本函数每帧只刷位姿pos/size。
   // 全局风向角(度, #11549 3D语义: 0=北+Z深处,90=东右,顺时针) — 微风/声浪实时合成方向
   // (updateGlobalWindEnv每帧更新, 风停保持上次值=方向稳定);
   // 2D消费投影向量=(sinθ,cosθ)=(右,上), 北风投影向上
   const float windRadG = s_globalWindDirDeg * 3.14159265f / 180.0f;
   const float wdxG = sinf(windRadG), wdyG = cosf(windRadG);
   // 逆风侧发射域扩展: 风力把粒子吹向顺风侧, 导致逆风侧粒子稀少。
   // 在逆风方向延伸发射域(图外), 使粒子从逆风侧图外生成再被风吹入画面。
   // 扩展量 ∝ 风感度(#2902: 0~2线性, wf=0 不扩展, 扩展系数0.30×wf/15温和辅助)
  float upShiftX = 0.0f, upShiftY = 0.0f; // 中心偏移 (向逆风方向)
  float upSizeX = 0.0f, upSizeY = 0.0f;   // 尺寸增加
  if (!volInside && !meteorInside) { // 流星发射域恒锚图片内, 禁图外扩展
    float wf = std::clamp(s.paramWindFactor, 0.0f, 2.0f);
    if (wf > 0.01f) {
      // wf 范围 0~2, 扩展系数 0.30×(wf/15) (wf=1≈0.02图宽, 与旧默认观感同量级)
      float f = 0.30f * (wf / 15.0f);
      // shift = -windDir * dim * f * 0.5: 向逆风方向偏移半个扩展量
      upShiftX = -wdxG * sw * f * 0.5f;
      upShiftY = -wdyG * sh * f * 0.5f;
      // size += |windDir| * dim * f: 总尺寸增加扩展量
      upSizeX = fabsf(wdxG) * sw * f;
      upSizeY = fabsf(wdyG) * sh * f;
    }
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
      // θ=0~360°(0=上,90=右); 水平分量=sinθ (全局风向)
      float wdx = wdxG;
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
      // 鱼群逆风侧 — 逆着风向穿过水面mask (非水平横穿图片)。
      // 风向来源=全局风向(微风/声浪合成)。
      // dirCone.xy=逆风2D单位向量 → cs_emit出生初速 + cs_physics恒向目标/wrap
      // 全沿此方向; 出生盒=图外逆风侧条带(垂直于行进向覆盖全图投影)。
      float wdx3 = wdxG, wdy3 = wdyG;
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
    // θ=0~360°顺时针(0=上); 向量=(sinθ,cosθ) — 全局风向
    float wdx = wdxG, wdy = wdyG;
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
    // #12295 摆放姿态(弧度): 十字标记右键旋转 → 冻结时uploadEmitterData
    // 写入dirCone.xy(pin块每帧同步粒子extra2.xy/rotation.xy)
    e.placeYaw = s.placeYaw;
    e.placePitch = s.placePitch;
    int st = s.selectedType;
    // 半径>0 → 出生圆盘/飞鸟昆虫活动范围 = 位置+半径 (允许图外)
    // 半径归一化0~1对应图片长/宽中较大者: R = radius * max(sw, sh)
    float emitR = std::clamp(s.emitRadius, 0.0f, 1.0f) * (std::max)(sw, sh);
    if (st == (int)ParticleType::Spark &&
        s.paramTexIdx == particles::kSparkFieldVariant + 1) {
      // (#2919)流光·电场(sv7): 「半径」语义=电场影响范围(非出生散布) →
      // fieldRangePx单源(uploadEmitterData经dirCone.z直传GPU, cs_emit存
      // extra3.z, CS按强度/湿度算有效半径存extra3.w, VS quad半径读之);
      // 发射=固定位置精确点(Box0, 同烟雾/火焰半径0语义)
      e.fieldRangePx = emitR;
      e.shape = EmitterShape::Box;
      e.sizeX = 0.0f;
      e.sizeY = 0.0f;
      e.sizeZ = 0.0f;
      break;
    }
    if (st == (int)ParticleType::Rain ||
        (st == (int)ParticleType::Spark && s.paramTexIdx == 10)) {
      // 雨/流光彩虹「固定位置」=彩虹 — 独立fs_rainbow消费em.sizeX当彩虹圆
      // 半径(#2622: sizeX/rtMaxDim=归一化er, FS内×max(显示域)与十字参考圆
      // 对齐), 恒DiskXY真值(0=点也合法), 禁走通用0.1sw兜底(会把半径0错读成大圆)
      e.shape = EmitterShape::DiskXY;
      e.sizeX = emitR;
      e.sizeY = emitR;
      e.sizeZ = 40.0f;
    } else if (emitR > 0.5f) {
      e.shape = EmitterShape::DiskXY;
      e.sizeX = emitR;
      e.sizeY = emitR;
      e.sizeZ = 40.0f;
      // (#12902七④)烟雾z向散布=团簇3D化(打破z=0平面薄饼=白云乌云椭圆
      // 根因; cs_emit_mid DiskXY按type12消费z): 团状(白云/乌云/毒气/酸雾)
      // 0.6×R / 柱状窄0.3×R(蒸气/热汽及烟组用户调半径时)
      if (st == (int)ParticleType::Smoke) {
        int ssvS = (s.paramTexIdx > 0) ? (s.paramTexIdx - 1) : -1;
        bool pillar = (ssvS == 2 || ssvS == 5 || ssvS >= 7);
        e.sizeZ = emitR * (pillar ? 0.3f : 0.6f);
      }
    } else if (isFish) {
      // 鱼固定位置半径0 → 出生点=(x,y)单点 + 活动范围
      // 全图。size哨兵0: cs_emit圆盘公式退化单点; cs_physics域钳
      // (max(esz)>0.5门控)不覆盖bounds=全局域, 圆形钳r>0.5不生效=全图。
      // isFish行为域判定(含动态鱼类型, behaviorOf==Fish, 不能只特判st==Fish)。
      e.shape = EmitterShape::Box;
      e.sizeX = 0.0f;
      e.sizeY = 0.0f;
      e.sizeZ = 0.0f;
    } else if (isPlacementDomainType(st)) {
      // #12295 摆放模式(叶族/纸片/器物/导入模型/碎片): 半径0=精确点发射
      // (Box0哨兵同鱼) — uploadEmitterData由Box0判定冻结(emitShift.z=1),
      // 物理pin块钉死position/姿态/尺寸, 免一切物理(#12295风主语义)
      e.shape = EmitterShape::Box;
      e.sizeX = 0.0f;
      e.sizeY = 0.0f;
      e.sizeZ = 0.0f;
    } else if (st == (int)ParticleType::Fire) {
      // #14817风主令: 半径0=精确点发射(Box0哨兵同烟雾/摆放域) — 旧sep
      // 4~12px随机散布=基底不对准发射位置根因; 多颗散布走半径>0的DiskXY
      e.shape = EmitterShape::Box;
      e.sizeX = 0.0f;
      e.sizeY = 0.0f;
      e.sizeZ = 0.0f;
    } else if (st == (int)ParticleType::Smoke) {
      // (#12623⑥)固定位置半径0=精确点发射(Box0哨兵同鱼/摆放域;
      // 旧恒size×25%随机散布=「半径0不应该随机位置」根因); 出生后
      // 升腾/湍流物理仍提供自然形态演化
      e.shape = EmitterShape::Box;
      e.sizeX = 0.0f;
      e.sizeY = 0.0f;
      e.sizeZ = 0.0f;
    } else if (st == (int)ParticleType::Firework) {   // (#2919)闪电槽删除, 仅烟花保留小盒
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
  // 鱼群dirCone携带「顺风」单位向量 — 洄游群(variant9,
  // paramTexIdx=10)任意模式 / 其他鱼变体非mode3时覆盖。洄游群行进方向源=
  // GPU回退dirCone=全局风向(windEnv.xy=外部注入风,普通粒子恒0)。
  // mode3非洄游群保持逆风向向量(applyEmitterPose case3写入, 逆风侧穿越语义不变)。
  // 本函数每帧经syncAllEmitterTransforms刷新 → 全局风向实时生效。
  if (isFish && (s.emitPositionMode != 3 || s.paramTexIdx == 10)) {
    e.dirX = wdxG;
    e.dirY = wdyG;
    e.dirZ = 0.0f;
  }
}

// 前置声明 — 水波模块参数读取(定义见文件后部#10321水波模块块;
// syncAllEmitterTransforms鱼群风向源在此前引用)
static bool loadRippleSettings(ParticleSettings &out);

void ParticleUI::syncAllEmitterTransforms() {
  // 图片拖动/缩放后: 粒子靠 viewDelta 跟随, 但发射器若停在旧世界坐标,
  // 新粒子会在图外生成并被边界立刻回收 → 短寿命的第2+配置表现为"停发"
  if (!g_particleSystem)
    return;
  // 只刷新 scope 供 applyEmitterPose 使用。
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
    for (int si = 0; si < (int)list->size(); si++) {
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
  // (粒子面板风已废除: 受风=全局微风/声浪+全局湍流, 上传层组装windEnv)
   // 全局风向角(#11549 3D语义: 0=北+Z深处,90=东右,顺时针; 微风/声浪合成, 风停保持;
   // 2D消费投影向量=(sinθ,cosθ)=(右,上))
   const float windRadG = s_globalWindDirDeg * 3.14159265f / 180.0f;
  const float wdxG = sinf(windRadG), wdyG = cosf(windRadG);
  // 逆风扩展 (mode0同款公式, 域=整屏): 风生粒子从屏外逆风侧生成再吹入
  float upShiftX = 0.0f, upShiftY = 0.0f, upSizeX = 0.0f, upSizeY = 0.0f;
  {
    float wf = std::clamp(s.paramWindFactor, 0.0f, 2.0f);
    if (wf > 0.01f) {
      float f = 0.30f * (wf / 15.0f);
      upShiftX = -wdxG * sw * f * 0.5f;
      upShiftY = -wdyG * sh * f * 0.5f;
      upSizeX = fabsf(wdxG) * sw * f;
      upSizeY = fabsf(wdyG) * sh * f;
    }
  }
  // 全屏发射盒: 整屏满幅×k (鱼群CS域钳按发射盒→全域游动; 盒恰好=视口+逆风缘)
  e.posX = upShiftX * k;
  e.posY = upShiftY * k;
  e.posZ = 0;
  e.sizeX = (sw + upSizeX) * k;
  e.sizeY = (sh + upSizeY) * k;
  e.sizeZ = 200;
  // 同applyEmitterPose: 鱼群dirCone=顺风单位向量(洄游群fsv9行进方向源)
  if (isFish) {
    e.dirX = wdxG;
    e.dirY = wdyG;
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
      g_particleTextures->ensureSlots(TEX_DAND_BASE, TEX_DAND_COUNT);
      break;
    case ParticleType::Paper:  // Bubble独立类别已删除(#2439)
      g_particleTextures->ensureSlots(TEX_PAPER_BASE, 10);
      break;
    case ParticleType::Spark:
      g_particleTextures->ensureSlots(TEX_SPARK_BASE, 10); // 流光开放10种模型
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
    case ParticleType::Fire:
      g_particleTextures->ensureSlots(TEX_FIRE_BASE, 10);
      break;
    case ParticleType::CloudMist:  // (#2641)已并入烟雾 — 同Smoke(不可达)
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
  // 哨兵门与 renderUI/applyCustomParamsToEmitters 三处同口径:
  // 未勾选自定义色(且无昆虫变体强制色) → colorHue=-1 哨兵 → GPU用贴图本色
  // (动态类型默认 paramHue=getParticleClassicColor default=红色, 漏哨兵=
  // 鱼类扩展添加后全屏红鱼)。#2432 豁免仅作用于"随机模型"(textureIndex<0)
  // 限制 — 动态注册类型随机模式也允许整组自定义染色, 但仍须用户勾选后才应用
  // (mesh FS 贴图乘vColor; 纯色材质组=本色不受影响)。
  const bool dynImportType2 =
      selType >= (int)ParticleType::Count && selType < kMaxParticleTypes &&
      ParticleRegistry::instance().getTypeMeta(selType) != nullptr;
  const bool allowColor =
      (s.useCustomColor || insectForceColor) &&
      (e.textureIndex >= 0 || dynImportType2);
  if (!allowColor) {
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
        // #13085风主令: 云组(sv0-4)/烟组(sv5-9)配额上限统一300 — 旧24/45/90
        // 截断云团连续性(splat成本廉, march分辨率固定不随粒子数涨)
        // textureIndex=-1=类型默认(sv0云组), 0-4云组, 兼容122+sv域
        e.maxParticles = std::min(e.maxParticles, 300);
        e.emitRate = std::min(e.emitRate, 30.0f);
        if (e.sizeOverride < 0.0f)
          e.sizeOverride = 300.0f;
        e.sizeOverride = std::clamp(e.sizeOverride, 0.0f, 1000.0f);
        if (e.lifeOverride <= 0.0f)
          e.lifeOverride = (t == 11) ? 6.0f : 7.0f;  // 11=旧云雾(不可达,归一化12)
        // 寿命钳制与UI滑条一致(0.3~30); 未设置→类型默认(烟雾7; 云组变体切换时6)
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
        // 分离域 ∝ 风感度(#2902: 0~2线性, ×0.2折算→wf1.0=旧默认0.2观感, 0→4, 2→7.2)
        float wf = std::clamp(s.paramWindFactor, 0.0f, 2.0f);
        float sep = 4.0f * (1.0f + 0.4f * wf);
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
      // — 上限必须走particleCountCapOf/emitMax同源表(椋鸟5000/500,
      // 其余鸟300/30); 硬编码300/30曾把JSON配置5000/500压成300/30
      // (风主#10915"不开面板数量不达标"根因)
      int capT5 = particleCountCapOf(t, panelCountCapVariant(t, s.paramTexIdx));
      float emitMaxT5 = (t == (int)ParticleType::Bird && s.paramTexIdx == 8)
                            ? 500.0f : 30.0f;
      e.maxParticles = std::clamp(e.maxParticles, 1, capT5);
      e.emitRate = std::clamp(e.emitRate, 0.0f, emitMaxT5); // 0~30支持小数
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
        // 流光·光影(sv0)大小=光照半径半值 — 滑条域4~4096(面板szMax同源),
        // 勿钳30压制光照范围(半径滑条/滚轮可写大值, 重建路径须同域)
        e.sizeOverride =
            (t == 4 && s.paramTexIdx == 1)
                ? std::clamp(e.sizeOverride, 0.0f, 4096.0f)
                : std::clamp(e.sizeOverride, 0.0f,
                             (t == 4 && s.paramTexIdx == kMeteorPanelIndex) ? kMeteorSizeMax : 30.0f);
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
      for (int v = 0; v < vcEff; v++) {
        int qty = (std::max)(s.variantCounts[v], 0);
        if (qty <= 0)
          continue;
        // 上限per-variant(Bird变体放宽: 椋鸟5000, #2327) — 与自选窗口
        // 行滑条/面板push钳制同源
        const int cap =
            particleCountCapOf(selType, panelCountCapVariant(selType, v + 1));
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
  // (#2559) 3D模型查看器: 持久化粒子配置不自动套用(切入即清空由
  // curve.cpp setCurrentImage统一处理) — restore是variant复活/类型注册/
  // undo等路径的统一重放入口, 模型文件一律跳过: 空列表applySettingsList
  // 内含kill脉冲会踩掉刚注入的模型钉住粒子, 历史配置重放=海鸥残留
  if (ImageList::isFbxFile(g_overlay.currentImage))
    return;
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
    if (savedSlot < (int)slotEmitterGroups_.size())
      emitterIds_ = slotEmitterGroups_[savedSlot];
    else
      emitterIds_.clear();
  } else {
    currentSlot_ = 0;
    currentPreset_ = -1;
    emitterIds_.clear();
  }
}

void ParticleUI::applySettings(const ParticleSettings &s) {
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this, s] { applySettings(s); });
  setMembersFromSettings(s);
  // 有数据即激活(#10227): 传入设置即建发射器, active开关已删除
  currentPreset_ =
      (s.preset >= (int)PresetEffect::CustomPresetBase) ? s.preset : -1;
  clearEmitters();
  setupEnvironment();
  createCustomEmitter(s, emitterIds_);
  pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场
  syncCurrentSlotEmitters();
}

void ParticleUI::applySettingsList(const std::vector<ParticleSettings> &list) {
  // 粒子系统未就绪(懒初始化中/初始化失败) — 本调用为窗口期早到:
  // 设置由init线程成功后经main_dx11侧车路径补应用, 此处直接丢弃
  // (任何g_particleSystem解引用都会崩溃)。
  if (!g_particleSystem)
    return;
  // 空列表=切到「无粒子数据」的图 — 面板身份状态(预设/当前槽/发射器id)必须在**调用
  // 线程**(主线程=渲染UI同线程)同步复位, 再路由owner清场。否则同帧稍后执行的自动
  // 持久化块(renderUI「有预设/有发射器」判据)读到上一张图的残留 currentPreset_/
  // emitterIds_ → 把上一图的配置写进本图 .fcc.json, scope变化又按 lastAppliedSettings_
  // 重建发射器 = "切图后电场粒子传递到下一张图片"(风主令: 无数据图不得带过来)。
  if (list.empty()) {
    currentPreset_ = -1;
    currentSlot_ = 0;
    emitterIds_.clear();
  }
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this, list] { applySettingsList(list); });
  if (list.empty()) {
    clearAllSlotEmitters();
    lastAppliedSettings_.clear();
    configuredImage_.clear();   // 本图无粒子数据 → 面板槽不再归属本图(#14978防跨图重建)
    haveLastImgWorld_ = false;
    return;
  }

  // 保存设置列表, 用于screenSize变化时重新应用
  lastAppliedSettings_ = list;
  {
    extern OverlayState g_overlay;
    extern std::recursive_mutex g_imgPartMtx;
    std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
    configuredImage_ = g_overlay.currentImage;   // 有数据的图: 槽配置归属本图
  }
  haveLastImgWorld_ = false; // 切图/重载后重新对齐 viewDelta 基准
  lastScope_ =
      scope_; // 同步: 避免首帧 updateAndRender 误判 scope 变化触发 rebuildAll

  // 清除所有旧slot的emitter
  clearAllSlotEmitters();
  pendingKillAll_ = pendingKillAllFs_ = true; // 双系统一起清场

  // 设置环境 (使用第一个slot的参数, 环境参数对所有slot共享)
  setMembersFromSettings(list[0]);
  setupEnvironment();

  // 为每个slot创建emitter (有数据即激活, #10227)
  slotEmitterGroups_.resize(list.size());
  for (int si = 0; si < (int)list.size(); si++) {
    slotEmitterGroups_[si].clear();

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
  if (currentSlot_ < (int)slotEmitterGroups_.size())
    emitterIds_ = slotEmitterGroups_[currentSlot_];
  else
    emitterIds_.clear();
}

// ── 水波(涟漪)模块 — #10321风主二令: 参照天气系统雨/雪/冰雹模式 ──
// 参数: g_overlay.imageRipple独立"ripple"JSON节(不再以槽位驻留
// imageParticles — 特效编辑粒子列表与水波彻底解耦, 面板slot操作/
// 下拉框/序号命名零水波感知); 发射器: 模块自持id s_rippleEmId(不进
// 面板slotEmitterGroups_), 每帧rippleFrameTick按type签名校验自愈
// (面板slot重建clearEmitters后自动重建, 同syncWeatherParticles模式)。
static int s_rippleEmId = -1;

// 水波默认参数直构 —
// 值域与面板 applyTypeDefaults(Ripple,true)+getSettings() 完全等价, 但
// 零面板成员触碰(ensure每帧路径防槽位竞态专用):
//   count=1 rate=12 emitMode=0(全图) lightDirStr=0.18(→DX水波高光);
//   Ripple TypeParams(风0/size95/life1.15/speed0) mass=0; vfx(0.30,0.50,0.30)
//   vfxD=0.6 vfxE=0.8 vfxF=0.6; 经典色(200,0.20,0.52); aniso关(天蓝,0.4)
//   normalMap关; 其余字段取 ParticleSettings NSDMI 默认(与applyTypeDefaults
//   全量重置后的值一致: 视角0.5/光照roll90·pitch0)。
static ParticleSettings defaultRippleSettings() {
  ParticleSettings s{};
  constexpr ParticleType T = ParticleType::Ripple;
  const TypeParams tp = getDefaultParams(T);
  s.preset = -1;
  s.particleCount = 1;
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

// 读当前图水波参数 — imageRipple条目优先, 无条目回默认值;
// 返回值=条目在场(getRippleSlotLight/Wind的存在语义, 同旧"slot在册")
static bool loadRippleSettings(ParticleSettings &out) {
  // g_overlay 已由 curve.h 全局声明(extern) — 自由函数内块级extern会
  // 在particles域再造同名新实体(LNK2019), 直接使用
  std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
  auto it = g_overlay.imageRipple.find(g_overlay.currentImage);
  if (it != g_overlay.imageRipple.end()) {
    out = it->second;
    return true;
  }
  out = defaultRippleSettings();
  return false;
}

// 模块水波发射器在场且归属正确(type签名 — clearEmitters后槽位可能被
// 面板slot复用, 单查id范围会误认; 面板slot永不再造水波type)
static bool rippleEmitterAlive() {
  if (!g_particleSystem || s_rippleEmId < 0 ||
      s_rippleEmId >= g_particleSystem->getEmitterCount())
    return false;
  int t = g_particleSystem->getEmitter(s_rippleEmId).type;
  return t == (int)ParticleType::Ripple ||
         t == (int)ParticleType::Splash;
}

void ParticleUI::rippleFrameTick() {
  // renderer每帧调用(renderUI顶部, 面板开关无关) — fast-path纯读零开销;
  // 发射器失效(面板slot重建clearEmitters/槽位复用)且水面mask在场时经
  // ensure自愈(内部自动路由owner线程)。mask撤除的清除走事件路径
  // (curve.cpp水面线框删除→clearWaterRippleParticles), 不在此兜底防误删参数
  if (!g_particleSystem)
    return;
  if (!rippleEmitterAlive() && fxcurvemask::active(fxcurvemask::Slot::Ripple))
    ensureWaterRippleParticle();
}

void ParticleUI::ensureWaterRippleParticle() {
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { ensureWaterRippleParticle(); });
  if (!g_particleSystem)
    return;

  // 幂等fast-path: 模块发射器在场且type签名正确 → 返回 (每帧tick零开销)
  if (rippleEmitterAlive())
    return;

  // 清孤儿水波发射器(旧会话残留/半态; removeEmitter标记type=-1索引
  // 不漂移, 顺序遍历安全) — 全场水波type发射器归本模块所有
  for (int i = 0; i < g_particleSystem->getEmitterCount(); i++) {
    int t = g_particleSystem->getEmitter(i).type;
    if (t == (int)ParticleType::Ripple || t == (int)ParticleType::Splash)
      g_particleSystem->removeEmitter(i);
  }

  // 参数: imageRipple条目或默认; 缺条目时补默认入map(内存态, 落盘由
  // 「水面」分区滑条applyRippleSlotSettings触发 — 分区打开即见参数,
  // 与旧ensure补槽后水面分区可调参同语义)
  ParticleSettings ripple;
  {
    extern OverlayState g_overlay;
    std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
    const std::string &path = g_overlay.currentImage;
    if (path.empty())
      return;
    auto it = g_overlay.imageRipple.find(path);
    if (it != g_overlay.imageRipple.end()) {
      ripple = it->second;
    } else {
      ripple = defaultRippleSettings();
      g_overlay.imageRipple[path] = ripple;
    }
  }
  if (ripple.paramEmitRate < 1.0f)
    ripple.paramEmitRate = 12.0f;

  // createCustomEmitter直调(仅读传入s, 面板无关); setupEnvironment只写
  // env边界+scope尺寸(零面板成员触碰, 保证启动早期scopeW_/scopeH_有效)
  setupEnvironment();
  std::vector<int> ids;
  createCustomEmitter(ripple, ids);
  s_rippleEmId = ids.empty() ? -1 : ids[0];
}

void ParticleUI::clearWaterRippleParticles() {
  // GL/emitter结构变更归owner线程(粒子GL专用线程)
  if (!onParticleOwnerThread() && particleRouteActive())
    return particleRunOnOwner([this] { clearWaterRippleParticles(); });
  if (!g_particleSystem)
    return;

  // 清模块发射器+孤儿(同ensure归属约定: 全场水波type发射器归本模块;
  // 在飞水波粒子寿命1.15s自然消亡, 与旧槽删除路径一致不killAll)
  for (int i = 0; i < g_particleSystem->getEmitterCount(); i++) {
    int t = g_particleSystem->getEmitter(i).type;
    if (t == (int)ParticleType::Ripple || t == (int)ParticleType::Splash)
      g_particleSystem->removeEmitter(i);
  }
  s_rippleEmId = -1;

  // 参数条目删除(同旧槽语义: 水面线框移除→水波参数清除, 重加水线框回默认)
  extern OverlayState g_overlay;
  std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
  const std::string &path = g_overlay.currentImage;
  if (path.empty())
    return;
  if (g_overlay.imageRipple.erase(path) > 0)
    g_overlay.save(path); // "ripple"节随存档移除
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
    if (pd.pixels && pd.w > 0 && pd.h > 0)
      pixelCachePut(curSrc, pd);   // 自带锁+字节记账(项18c)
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
  // F#2173 DX版: "bound FBO"语义=粒子系统自持RT(E的render()帧首绑RTV+清
  // 全透+清深+viewport, GL版此处的外部FBO清屏职责已内化) — 本函数只做
  // 尺寸同步+碰撞背景+updateAndRender。
  if (pendingKillAll_) {
    if (g_particleSystem)
      g_particleSystem->killAllParticles();
    pendingKillAll_ = false;
  }
  bool anyEmitters = hasMainEmitters();
  // 0发射器早退前仍要泵异步贴图上传(set_pixels/m2p的pending队列只由
  // 渲染线程flush消费) — #2070同款(renderToPixels已修): 否则"资源就绪
  // 前无发射器"场景槽永不上传, 扩展注册链死锁。空队列零开销。
  if (g_particleTextures)
    flushAtlasUploadsForFrame();  // #2654 统一泵入口(媒体期字节预算行带流式; #2269分帧语义不变)
  if (!anyEmitters || !g_particleSystem)
    return false;

  bool screenSizeChanged = (screenW_ != w || screenH_ != h);
  g_particleSystem->setScreenSize(w, h);
  screenW_ = w;
  screenH_ = h;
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
      g_particleSystem->setCollisionSrvDX(g_collisionSystem->collisionSrvDX());
      g_particleSystem->setSceneUVMode(0);
      g_particleSystem->setHasSceneBg(true);
    }
  }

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

  // 跑完updateAndRender=render()已重绘RT(帧首清屏, 无粒子=全透明帧) —
  // 必须返回true让consume adopt当前RT真值。旧版按emitterCount>0返回false
  // →consume保帧分支丢弃刚清干净的RT继续叠加旧纹理 = 切发射位置到全屏
  // (mode5)后唯一发射器迁往FS系统, 主系统RT已透明但主画面永远叠着切换
  // 前的旧粒子帧(#10108"旧粒子严重残留"; GL版粒子画进场景FBO每帧重建
  // 无此问题)。发射器计数仅是渲染开关, 不再透传为返回值。
  return true;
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
    flushAtlasUploadsForFrame();  // #2654 统一泵入口(媒体期字节预算行带流式; #2269分帧语义不变)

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

  // F#2173 DX版: 主pass常规路径=renderToBoundFBO(粒子RT直通SRV, 附录A#0)。
  // 本函数保留给需要CPU像素的消费方(诊断/快照): 流程与renderToBoundFBO
  // 同源(尺寸同步+碰撞背景+updateAndRender), 之后staging回读主RT/鱼MRT
  // (附录A#4: 顶行直拷=GL底→顶回读+行翻转的逐字节同构输出)。
  // GL版PBO双缓冲(1帧延迟读旧帧)在DX下无对应物 — 同步CopyResource+Map
  // (即时context串行, 无并发hazard)。
  bool screenSizeChanged = (screenW_ != w || screenH_ != h);
  g_particleSystem->setScreenSize(w, h);
  screenW_ = w;
  screenH_ = h;
  (void)screenSizeChanged;

  // 延迟上传碰撞背景 (同renderToBoundFBO款: 含envAmbient均值+场景bg
  // SRV挂载; DX域uploadBackground=UpdateSubresource无上下文绑定要求)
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
    g_particleSystem->setCollisionTexture(
        g_collisionSystem->getCollisionTexture());
    g_particleSystem->setCollisionSrvDX(g_collisionSystem->collisionSrvDX());
    g_particleSystem->setSceneUVMode(0);
    g_particleSystem->setHasSceneBg(true);
  }

  syncViewerImageToScene();
  updateAndRender(dt); // 内部含 update()+render()(E: 自持RT+帧首清屏)

  // 无emitter内容时跳过回读 (省整屏GPU→CPU传输; 有emitter时必须回读,
  // 否则首帧跳过后消费方永不更新=死锁 — 同GL版语义)
  if (g_particleSystem->getEmitterCount() <= 0)
    return false;

  // ---- staging回读(主RT + 鱼MRT) ----
  if (!g_dx11.device || !g_dx11.context)
    return false;
  ID3D11ShaderResourceView* mainSrv = nullptr;
  ID3D11ShaderResourceView* fishSrv = nullptr;
  int rtW = 0, rtH = 0;
  if (!g_particleSystem->queryRenderTargetDX(&mainSrv, &fishSrv, &rtW,
                                             &rtH) ||
      !mainSrv || rtW != w || rtH != h)
    return false;

  // staging纹理懒建(尺寸变化重建; RGBA8与RT同格式)
  static ID3D11Texture2D* s_stg = nullptr;
  static int s_stgW = 0, s_stgH = 0;
  auto ensureStaging = [&](int sw, int sh) -> bool {
    if (s_stg && s_stgW == sw && s_stgH == sh)
      return true;
    if (s_stg) {
      s_stg->Release();
      s_stg = nullptr;
    }
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = (UINT)sw;
    d.Height = (UINT)sh;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(g_dx11.device->CreateTexture2D(&d, nullptr, &s_stg)))
      return false;
    s_stgW = sw;
    s_stgH = sh;
    return true;
  };
  if (!ensureStaging(w, h))
    return false;

  auto readRtToPixels = [&](ID3D11ShaderResourceView* srv,
                            unsigned char* out) -> bool {
    if (!srv || !out)
      return false;
    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);
    if (!res)
      return false;
    g_dx11.context->CopyResource(s_stg, res);
    res->Release();
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(g_dx11.context->Map(s_stg, 0, D3D11_MAP_READ, 0, &m)))
      return false;
    // 附录A#4: 行序=顶行在前(RGBA8逐行直拷, 无GL翻转)
    size_t rowBytes = (size_t)w * 4;
    if (m.RowPitch == rowBytes) {
      memcpy(out, m.pData, rowBytes * (size_t)h);
    } else {
      for (int y = 0; y < h; y++)
        memcpy(out + rowBytes * (size_t)y,
               (const uint8_t*)m.pData + (size_t)y * m.RowPitch, rowBytes);
    }
    g_dx11.context->Unmap(s_stg, 0);
    return true;
  };

  if (!readRtToPixels(mainSrv, pixelBuffer))
    return false;
  // 鱼MRT: 无SRV(未建)时置零(GL失败路径同款: 消费方按层开关判定)
  if (fishBuffer) {
    if (!readRtToPixels(fishSrv, fishBuffer))
      memset(fishBuffer, 0, (size_t)w * h * 4);
  }

  return true;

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
  // 面板slot组里的FS域发射器实体必须同步删除 — 调用方(registry
  // emitters.clear默认)只清主系统本体, FS id若只清记录=FS系统实体脱管
  // (泄漏: mode5旧类型发射器持续发射旧粒子, #10108全屏切换旧粒子残留)。
  // 主系统id本体已被调用方clearEmitters全删, 此处只处理FS域;
  // removeEmitter对同一死槽重复调用会把id重复压入freelist(双重分配),
  // set去重防护(emitterIds_与slotEmitterGroups_[currentSlot_]同id双份)。
  if (g_particleSystemFS) {
    std::map<int, bool> fsRawSeen;   // rawId → true (去重)
    auto collect = [&](int id) {
      if (fsIsFsId(id)) fsRawSeen[fsRawId(id)] = true;
    };
    for (auto &g : slotEmitterGroups_)
      for (int id : g) collect(id);
    for (int id : emitterIds_) collect(id);
    for (auto &kv : fsRawSeen)
      g_particleSystemFS->removeEmitter(kv.first);
  }
  for (auto &g : slotEmitterGroups_)
    g.clear();
  emitterIds_.clear();
}

// 全屏粒子系统整帧 — FS系统自持RT渲染FS slot的粒子。
// DX域: 上屏=RT SRV直通(queryRenderTargetDX→主循环adopt, DComp合成
// GPU呈现) — 不占主swapchain、不进窗口区域 → FS粒子像素永不拦截鼠标
// (SetWindowRgn在DComp窗口同时裁剪渲染+命中, 区域方案无法"可见且穿透",
// 区域方案会闪烁+拦截)。staging回读仅诊断路径(wantPixels=true, 规范§0
// 零CPU回读例外)。世界=整屏(原点=屏心), 永不设水面/地面mask → 全屏鱼群
// 不受水面mask约束(无mask=全域洄游)。
// 调用: 主线程runParticleFrameDX, 与图片RT渲染同帧先后无关(D3D11同
// context隐式排序)。
bool ParticleUI::renderFsToPixels(unsigned char *pixelBuffer, int w, int h,
                                  float dt, int winW, int winH,
                                  bool wantPixels) {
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

  // F#2173 DX版: GL的PBO双缓冲状态机(s_fsPbo*/间隔检测)整体移除 —
  // DX staging同步回读每帧读当前真实内容, 无"闪现上一会话旧帧"问题;
  // pendingKillAllFs_/fsPboInvalidate_标志仍需消费(防止累积误判)。

  bool anyEmitters = hasFsEmitters();
  // 即使无发射器, pendingKillAllFs_仍需消费(GPU清零旧粒子)
  if (pendingKillAllFs_) {
    g_particleSystemFS->killAllParticles();
    pendingKillAllFs_ = false;
  }
  if (fsPboInvalidate_) {
    // slot删除路径killEmitterParticles(rawFs)置位 — DX下回读恒为当前帧,
    // 标志本身无待失效内容, 仅消费复位
    fsPboInvalidate_ = false;
  }
  if (!anyEmitters)
    return false;


  // F#2173 DX版: FS渲染目标=FS粒子系统自持RT(E的render()帧首幂等建RT+
  // 绑RTV+viewport+清屏) — GL版此处的独立FBO/D24装配与清屏整体移除。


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
    env.windScale = 0.1f;
    env.windTimeScale = 0.3f;
    // 外部风(微风/声浪)同源 (粒子面板风已废除, windEnv=外部注入+全局湍流)
    // 风力=加速度(px/s²) → 与位置同域×k, 保证轨迹视觉速度不随降采样翻倍
    // 3D水平风(#11549): X=右, Z=画面深处(直传)
    float bx = getBreezeForceX() * k, bz = getBreezeForceZ() * k;
    float ax = (getDirectWindForceX() + getClothWindForceX()) * k;
    float az = (getDirectWindForceZ() + getClothWindForceZ()) * k;
    env.breezeWindX = bx;
    env.breezeWindZ = bz;
    env.airwaveWindX = ax;
    env.airwaveWindZ = az;
    // 声浪事件驱动(与主系统同源; FS 粒子集合同样消费节律/驱散脉冲)
    env.soundRhythmPulse = airwave::g_airwave.getRhythmPulse();
    env.soundDispersePulse = airwave::g_airwave.getDispersePulse();
    env.soundRhythmIdx = (float)(airwave::g_airwave.getRhythmEventIdx() & 0xFFFF);
    env.soundDisperseIdx = (float)(airwave::g_airwave.getDisperseEventIdx() & 0xFFFF);
    env.soundTurnX = airwave::g_airwave.getTurnDirX();
    env.soundTurnY = airwave::g_airwave.getTurnDirY();
    env.soundTurnZ = airwave::g_airwave.getTurnDirZ();
    env.soundTurnHold = airwave::g_airwave.getTurnHold();
    env.soundDirX = airwave::g_airwave.getForceDirX();
    env.soundDirZ = airwave::g_airwave.getForceDirZ();
    env.soundRhythmLive = airwave::g_airwave.getRhythmLive();
    // 全局风等效向量+全局湍流(×k同域) — FS发射域/洄游方向与主系统同源
    updateGlobalWindEnv(env, k);

    // 鼠标交互 (与updateAndRender同逻辑, 状态独立fsMouse_防双实例互串):
    // 世界=RT域原点屏心 → 屏幕坐标减屏心后×k (Y翻转向正);
    // mouseInside保持显示域判定(屏幕内外语义, 与比例无关)
    const auto &msmp = mousesample::get();
    float mx = msmp.valid ? (float)msmp.smX : (float)g_viewer.lastMouseX;
    float my = msmp.valid ? (float)msmp.smY : (float)g_viewer.lastMouseY;
    // (#12902七②)FS段同款: smX屏幕绝对坐标→客户区系(winW/H=窗口客户区
    // 显示空间; 旧版屏幕系直接减窗口中心=窗口位置级恒偏移)
    if (msmp.valid) {
      POINT mpt{(LONG)msmp.smX, (LONG)msmp.smY};
      if (g_hwnd && ScreenToClient(g_hwnd, &mpt)) {
        mx = (float)mpt.x;
        my = (float)mpt.y;
      }
    }
    // FS层翻转轴=图像显示中心(dx11FsOverlayPresent同轴, 非窗口
    // 中心) — 鼠标X同轴镜像后交互贴合光标; 镜像后越出[0,winW]即视觉死区
    // (该侧FS层本就无镜像内容), inside=false语义正确
    const bool flipMouse = mouseFlipActive();
    float axisScreenX = mouseFlipAxisX();
    if (flipMouse)
      mx = 2.0f * axisScreenX - mx;
    env.mouseWorldX = (mx - (float)winW * 0.5f) * k;
    env.mouseWorldY = ((float)winH * 0.5f - my) * k;
    // #2503 raw光标同映射(破裂扫掠轨迹专用, FS实例世界=RT域原点屏心)
    {
      float rmx = msmp.valid ? (float)msmp.rawX : (float)g_viewer.lastMouseX;
      float rmy = msmp.valid ? (float)msmp.rawY : (float)g_viewer.lastMouseY;
      // (#12902七②)rawX同屏幕绝对坐标→客户区系(同上方smX转换)
      if (msmp.valid) {
        POINT rpt{(LONG)msmp.rawX, (LONG)msmp.rawY};
        if (g_hwnd && ScreenToClient(g_hwnd, &rpt)) {
          rmx = (float)rpt.x;
          rmy = (float)rpt.y;
        }
      }
      if (flipMouse)
        rmx = 2.0f * axisScreenX - rmx;
      env.cursorRawX = (rmx - (float)winW * 0.5f) * k;
      env.cursorRawY = ((float)winH * 0.5f - rmy) * k;
    }
    env.mouseInside =
        (mx >= 0.0f && mx <= (float)winW && my >= 0.0f && my <= (float)winH);
    // 调试覆盖的世界域镜像轴 = (图像中心−窗口中心)×k
    env.mouseFlipH = flipMouse;
    env.mouseFlipAxisWorldX = (axisScreenX - (float)winW * 0.5f) * k;
    float effectiveAttract = env.mouseInside ? mouseAttract_ : 0.0f;
    // #10885: msmp.leftDown=图片域语义(物理按下+光标处顶层=本窗口+非UI面板hover),
    // 与主系统同款 — UI面板/他窗遮挡处按住左键不触发FS粒子长按吸引
    bool lmbDown =
        env.mouseInside &&
        (msmp.valid ? msmp.leftDown
                    : inputcore::mouseDown(VK_LBUTTON));
    // 左键按下点(raw屏幕像素) — 长按规则要求按下抬起期间鼠标未移动
    // (与input_handler右键长按/主系统同规则)
    if (lmbDown && !fsMouse_.lmbWasDown) {
      fsMouse_.downX = msmp.valid ? msmp.rawX : (float)g_viewer.lastMouseX;
      fsMouse_.downY = msmp.valid ? msmp.rawY : (float)g_viewer.lastMouseY;
    }
    bool inCooldown = fsMouse_.cooldown > 0.0f;
    if (inCooldown)
      fsMouse_.cooldown -= dt;
    // #10885: 极性切换清残留(与主系统static同语义) — 吸引模式10s cooldown
    // 不压制驱散模式长按, 驱散长按计时不带进吸引模式。
    if ((mouseAttract_ > 0.0f) != (fsMouse_.lastAttract > 0.0f)) {
      fsMouse_.cooldown = 0.0f;
      fsMouse_.holdTime = 0.0f;
    }
    fsMouse_.lastAttract = mouseAttract_;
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
        // 长按规则: 按下抬起期间光标距按下点超过dragThreshold=已拖动,
        // 取消长按判定(拖动中不再误触长按转吸引)
        float px = msmp.valid ? msmp.rawX : (float)g_viewer.lastMouseX;
        float py = msmp.valid ? msmp.rawY : (float)g_viewer.lastMouseY;
        float moveDist = sqrtf((px - fsMouse_.downX) * (px - fsMouse_.downX) +
                               (py - fsMouse_.downY) * (py - fsMouse_.downY));
        if (moveDist > g_config.dragThreshold) {
          fsMouse_.holdTime = 0.0f; // 已开始拖动, 取消长按判定
        } else {
          fsMouse_.holdTime += dt;
          if (fsMouse_.holdTime > 0.3f)
            effectiveAttract =
                std::min(fsMouse_.holdTime - 0.3f, 1.0f) * 0.8f;
        }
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

  // 纹理图集/perlin (DX域: 全局DX纹理, 每帧向FS系统挂SRV桥)
  if (g_particleTextures) {
    // set_pixels/setSlotPixelsAsync的像素经本泵上GPU(异步队列拾取); 上传泵
    // 只挂主系统渲染管线 — 仅FS发射器活跃(主系统渲染早退)时像素永不上传
    flushAtlasUploadsForFrame();  // #2654 统一泵入口(媒体期字节预算行带流式; #2269分帧语义不变)
    fsTag("flush-uploads");
    g_particleSystemFS->setPerlinNormalTex(
        g_particleTextures->getPerlinNormalTex());
    // FS系统=独立ParticleSystem实例: 图集t32/Perlin t36 SRV桥单独挂载
    // (主系统updateAndRender内的挂载不共享到本实例)
    g_particleSystemFS->setAtlasSrvDX(g_particleTextures->atlasSrvDX());
    g_particleSystemFS->setPerlinNormalSrvDX(
        g_particleTextures->perlinSrvDX());
  }

  // 无场景折射源 (FS粒子不采图片像素; 碰撞纹理不设)
  g_particleSystemFS->setCollisionTexture(0);
  g_particleSystemFS->setSceneUVMode(0);
  g_particleSystemFS->setHasSceneBg(false);


  g_particleSystemFS->update(dt);
  // #2503 扫掠轨迹可视化捕获(FS实例) — 中心=屏心, kx=ky=k(与FS env映射同式)
  sweepDebugCapture(1, g_particleSystemFS, (float)winW * 0.5f,
                    (float)winH * 0.5f, k, k, mouseFlipActive());
  fsTag("fs-update");
  if (g_particleTextures)
    g_particleSystemFS->render(g_particleTextures->getTextureHandle());
  fsTag("fs-render");

  // 无emitter内容时跳过回读 (省整屏GPU→CPU传输)
  if (g_particleSystemFS->getEmitterCount() <= 0) {
    return false;
  }
  fsTag("emitter-count");

  // steady态主循环(wantPixels=false): 上屏走SRV直通, 跳过整屏staging回读
  // (Map=GPU同步点, 每帧stall与规范§0"零CPU回读"相悖)
  if (!wantPixels) {
    fsTag("skip-readback");
    s_fsTimed = true;
    return true;
  }

  // ---- staging回读 FS系统RT(独立ParticleSystem实例, 自持RT) ----
  if (!g_dx11.device || !g_dx11.context)
    return false;
  {
    ID3D11ShaderResourceView* fsSrv = nullptr;
    ID3D11ShaderResourceView* fishSrv = nullptr;
    int rtW = 0, rtH = 0;
    if (!g_particleSystemFS->queryRenderTargetDX(&fsSrv, &fishSrv, &rtW,
                                                 &rtH) ||
        !fsSrv || rtW != w || rtH != h)
      return false;
    // FS专用staging(尺寸可与主系统RT不同, 独立懒建)
    static ID3D11Texture2D* s_fsStg = nullptr;
    static int s_fsStgW = 0, s_fsStgH = 0;
    if (!s_fsStg || s_fsStgW != w || s_fsStgH != h) {
      if (s_fsStg) {
        s_fsStg->Release();
        s_fsStg = nullptr;
      }
      D3D11_TEXTURE2D_DESC d = {};
      d.Width = (UINT)w;
      d.Height = (UINT)h;
      d.MipLevels = 1;
      d.ArraySize = 1;
      d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      d.SampleDesc.Count = 1;
      d.Usage = D3D11_USAGE_STAGING;
      d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      if (FAILED(g_dx11.device->CreateTexture2D(&d, nullptr, &s_fsStg)))
        return false;
      s_fsStgW = w;
      s_fsStgH = h;
    }
    ID3D11Resource* res = nullptr;
    fsSrv->GetResource(&res);
    if (!res)
      return false;
    g_dx11.context->CopyResource(s_fsStg, res);
    res->Release();
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(g_dx11.context->Map(s_fsStg, 0, D3D11_MAP_READ, 0, &m)))
      return false;
    // 附录A#4: 行序=顶行在前(RGBA8预乘, overlay消费方按预乘语义采样输出)
    size_t rowBytes = (size_t)w * 4;
    if (m.RowPitch == rowBytes) {
      memcpy(pixelBuffer, m.pData, rowBytes * (size_t)h);
    } else {
      for (int y = 0; y < h; y++)
        memcpy(pixelBuffer + rowBytes * (size_t)y,
               (const uint8_t*)m.pData + (size_t)y * m.RowPitch, rowBytes);
    }
    g_dx11.context->Unmap(s_fsStg, 0);
  }
  fsTag("readback");
  s_fsTimed = true;
  return true;

}




// ── 水波参数读写 — 数据源=当前图imageRipple条目(#10321独立"ripple"节,
// 「线框属性=水面」分区编辑入口; API签名与旧槽实现保持不变) ──
void ParticleUI::rippleWindScale(float &breeze, float &airwave) const {
    ParticleSettings rs;
    if (!loadRippleSettings(rs)) {
        breeze = breezeScale_; // 无水波条目: 回退面板成员(原槽语义)
        airwave = airwaveScale_;
        return;
    }
    breeze = rs.breezeScale;
    airwave = rs.airwaveScale;
}

bool ParticleUI::getRippleSlotLight(float &roll, float &pitch, float &str, float &ambient) const {
    ParticleSettings rs;
    if (!loadRippleSettings(rs))
        return false;
    roll = rs.lightDirRoll;
    pitch = rs.lightDirPitch;
    str = rs.lightDirStr;
    ambient = rs.envAmbientCoef;
    return true;
}

// (水波面板风已废除 — 风生微波统一=全局微风/声浪合成, 见main_dx11水波块)

bool ParticleUI::getRippleSlotSettings(ParticleSettings &out) const {
    return loadRippleSettings(out);
}

void ParticleUI::applyRippleSlotSettings(const ParticleSettings &s) {
    extern OverlayState g_overlay;
    std::lock_guard<std::recursive_mutex> partLk(g_imgPartMtx);
    const std::string &path = g_overlay.currentImage;
    if (path.empty())
        return;
    // 直写参数条目(「水面」分区为水波参数唯一编辑入口; 异步窗口期条目
    // 可能尚未ensure — 滑条编辑即生效落参数, 并落盘"ripple"节)
    g_overlay.imageRipple[path] = s;
    // 特效参数(vfxA~F)=渲染真值, 同步到系统内全部水波emitter
    // (与renderUI anyVfxChanged块同源); 光照/微风声浪渲染侧
    // 每帧从条目读取(getRippleSlotLight), emitter侧同步保持状态一致
    if (g_particleSystem) {
        for (int i = 0; i < g_particleSystem->getEmitterCount(); i++) {
            EmitterConfig &em = g_particleSystem->getEmitter(i);
            if (em.type != (int)ParticleType::Ripple &&
                em.type != (int)ParticleType::Splash)
                continue;
            em.vfxA = s.vfxA;
            em.vfxB = s.vfxB;
            em.vfxC = s.vfxC;
            em.vfxD = s.vfxD;
            em.vfxE = s.vfxE;
            em.vfxF = s.vfxF;
            em.lightDirRoll = s.lightDirRoll;
            em.lightDirPitch = s.lightDirPitch;
            em.lightDirStr = s.lightDirStr;
            em.envAmbientCoef = s.envAmbientCoef;
            em.breezeScale = s.breezeScale;
            em.airwaveScale = s.airwaveScale;
        }
    }
    g_overlay.save(path);
}

// 恢复水波参数为默认值 — 「水面」分区水波模式的"恢复默认"按钮 (#10236)
void ParticleUI::restoreRippleSlotDefaults() {
    ParticleSettings cur;
    if (!getRippleSlotSettings(cur))
        ensureWaterRippleParticle(); // 条目缺失(异步初始化窗口/半态)先补齐
    applyRippleSlotSettings(defaultRippleSettings()); // 整包默认值
}

} // namespace particles
