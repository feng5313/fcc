#pragma once
// ============================================================================
// particle_ui.h — 粒子系统UI面板
//
// 用户可选择14种粒子类型独立配置参数, 并保存为自定义预设。
// 通过ImGui控制面板调整参数
// ============================================================================
#include "i18n.h"
#include "particle_system.h"
#include "particle_textures.h"
#include <cstdint>
#include <functional>   // #1778-R6(Z6a): owner线程路由
#include <map>
#include <memory>       // #1778-R6(Z6a): SceneSnap shared_ptr
#include <mutex>        // #1778-R6(Z6a): snapMtx_
#include <string>
#include <vector>

namespace particles {

// ==== #1778-R6(Z6a): 粒子owner线程路由 ====
// 驱动specialization账是per-thread的(#1778 Z5实证), 粒子GL全部搬专用线程
// 后, 主线程对粒子系统的GL/重活调用必须路由到owner线程执行。
// 主线程在粒子方法入口处调用particleRunOnOwner自动投递; owner线程内部
// 调用直跑不回流。
void setParticleOwnerRoute(std::function<void(std::function<void()>)> route);
void enterParticleOwnerThread();   // owner(GL)线程启动时调用一次
bool onParticleOwnerThread();      // 当前是否owner线程(未设置=true, legacy直跑)
bool particleRouteActive();        // 是否已启用路由(worker模式)
void particleRunOnOwner(std::function<void()> f);   // owner直跑/否则投递


// 可持久化的粒子设置 (绑定到具体媒体文件, 全自动持久化到.fcc.json)
struct ParticleSettings {
  bool active = false;
  int preset =
      -1; // PresetEffect as int (-1=None, 0-8=builtin, 100+=custom index)
  int particleCount = 80;
  float windStrength = 3.0f;   // #1654: 风力默认3
  // #1686g: 风向=浮点角度0~360°, 从12/0点(上)起顺时针连续 (#7987系指示):
  // 0≡360=12点上, 90=3点右, 180=6点下, 270=9点左; 任意小数角度合法
  // 向量=(sin θ, cos θ)。默认300°=旧10点(左上)
  float windDirection = 300.0f;
  float turbulence = 1.0f;
  int scope = 1; // 固定为ImageArea

  // 单粒子类型详细参数 (用户在面板中调节的完整参数集)
  int selectedType = 0;      // 当前选中的粒子类型 (0-13)
  int paramTexIdx = 0;       // 贴图变体索引 (0=随机, 1..N=指定)
  int paramMeshIdx = 0;      // 模型/形状索引
  float paramGravity = 9.8f; // 固定常量 (保留用于序列化兼容)
  // paramDrag已废弃 — 空气阻力从质量推导
  float paramWindFactor = 2.0f;
  float paramSize = 20.0f;
  float paramLife = 10.0f;
  float paramEmitRate = 50.0f;
  float paramSpeed = 1.0f;
  float paramHue = 90.0f;
  float paramLightness = 0.5f;
  float paramSaturation = 1.0f;
  float paramAlpha = 1.0f; // 透明度 (0~1, 默认1.0=不透明)
  float paramBounce = 0.3f;
  float paramMass = 1.0f; // 惯性质量 (0=特殊无重力漂浮)
  bool pixelCollision = false;
  // 外部风力叠加系数 (持久化到.fcc.json, 每图片独立)
  float breezeScale = 0.0f;  // 微风→粒子风力倍率 (0=不受微风影响; per-type默认见getDefaultBreeze)
  float airwaveScale = 0.0f; // 声浪→粒子风力倍率 (0=不受声浪影响; per-type默认见getDefaultAirwave)
  // 粒子发射位置设置
  int emitPositionMode = 0; // 0=全图, 1=顶部, 2=底部, 3=逆风侧, 4=固定位置
  float emitPosX = 0.5f;    // 固定位置X (0.0~1.0)
  float emitPosY = 0.5f;    // 固定位置Y (0.0~1.0)
  // #1696: 固定位置发射半径 (0~1, 对应图片长/宽中较大者; 0=保持旧行为不扩散)
  // 位置+半径定义粒子出生点随机圆盘范围(允许图外出生), 飞鸟/昆虫=飞行活动范围
  float emitRadius = 0.0f;
  // 特效参数 (雨/雪/闪电/体积云雾烟火) — UI按类型显示不同标签
  float vfxA = 0.7f;
  float vfxB = 0.6f;
  float vfxC = 0.5f;
  float vfxD = 0.6f; // 水波: 衰减速度（#1654默认 0.60）
  float vfxE = 0.0f; // 水波透视(默认见 getDefaultVfxE=1); 闪电光晕色相(旧)
  float vfxF = 0.0f; // 水波波纹速度(#1654默认见 getDefaultVfxF=0.6)
  float glowR = 0.2196f, glowG = 0.7412f,
        glowB = 0.9725f; // 闪电光晕 RGB #38bdf8
  // 烟花音效总音量 (0~1, 仅 Firework 使用)
  float fwSfxVolume = 1.0f;
  // 烟花随机模型: 同时存在种类上限 (1~10, 默认3)
  int fwMaxRandomKinds = 3;
  // 视角: 0=俯视 … 0.5=平视 … 1=仰视
  float viewAngle = 0.5f;
  // v38: 自定义颜色开关
  bool useCustomColor = false;
  // v37: 各向异性
  int anisoMode = 0; // 0=关, 1=默认天蓝, 2=自定义
  float anisoR = 0.529f, anisoG = 0.808f, anisoB = 0.922f;
  float anisoStrength = 0.4f;
  // 法线贴图开关 (默认开)
  bool normalMapEnabled = true;
  float normalStrength = 0.3f;
  // v40: 方向光照 (per-emitter)
  float lightDirRoll = 90.0f;  // 水平角度 (度, 0-360; 0°=左亮, 90°=上亮, 180°=右亮, 270°=下亮)
  float lightDirPitch = 0.0f; // 仰角度 (度, 0-360; 0°=正面全亮, 90°=方向光, 180°=逆光, 270°=全暗)
  float lightDirStr = 1.0f;    // 强度: 0=纯环境光, 1=默认, 2=强
  float envAmbientCoef = 1.0f; // 环境光系数: 0~2, 默认1.0
  // 星尘开关 (昆虫炫彩蝶/小精灵飞行时散落星尘粒子)
  bool stardustEnabled = false;
};

// #1762R20: 字段级相等比较 — memcmp比较含bool后padding垃圾字节(实测byte1-3/
// 89-91/213每帧栈残留变化)=自动持久化每帧误判changed→每帧全量写盘
// (9364次/160s); C++17无默认比较, 手写全字段==(padding免疫)
inline bool operator==(const ParticleSettings &a, const ParticleSettings &b) {
  return a.active == b.active && a.preset == b.preset &&
         a.particleCount == b.particleCount &&
         a.windStrength == b.windStrength &&
         a.windDirection == b.windDirection &&
         a.turbulence == b.turbulence && a.scope == b.scope &&
         a.selectedType == b.selectedType && a.paramTexIdx == b.paramTexIdx &&
         a.paramMeshIdx == b.paramMeshIdx &&
         a.paramGravity == b.paramGravity &&
         a.paramWindFactor == b.paramWindFactor && a.paramSize == b.paramSize &&
         a.paramLife == b.paramLife && a.paramEmitRate == b.paramEmitRate &&
         a.paramSpeed == b.paramSpeed && a.paramHue == b.paramHue &&
         a.paramLightness == b.paramLightness &&
         a.paramSaturation == b.paramSaturation &&
         a.paramAlpha == b.paramAlpha && a.paramBounce == b.paramBounce &&
         a.paramMass == b.paramMass &&
         a.pixelCollision == b.pixelCollision &&
         a.breezeScale == b.breezeScale &&
         a.airwaveScale == b.airwaveScale &&
         a.emitPositionMode == b.emitPositionMode &&
         a.emitPosX == b.emitPosX && a.emitPosY == b.emitPosY &&
         a.emitRadius == b.emitRadius && a.vfxA == b.vfxA && a.vfxB == b.vfxB &&
         a.vfxC == b.vfxC && a.vfxD == b.vfxD && a.vfxE == b.vfxE &&
         a.vfxF == b.vfxF && a.glowR == b.glowR && a.glowG == b.glowG &&
         a.glowB == b.glowB && a.fwSfxVolume == b.fwSfxVolume &&
         a.fwMaxRandomKinds == b.fwMaxRandomKinds &&
         a.viewAngle == b.viewAngle &&
         a.useCustomColor == b.useCustomColor &&
         a.anisoMode == b.anisoMode && a.anisoR == b.anisoR &&
         a.anisoG == b.anisoG && a.anisoB == b.anisoB &&
         a.anisoStrength == b.anisoStrength &&
         a.normalMapEnabled == b.normalMapEnabled &&
         a.normalStrength == b.normalStrength &&
         a.lightDirRoll == b.lightDirRoll &&
         a.lightDirPitch == b.lightDirPitch &&
         a.lightDirStr == b.lightDirStr &&
         a.envAmbientCoef == b.envAmbientCoef &&
         a.stardustEnabled == b.stardustEnabled;
}
inline bool operator!=(const ParticleSettings &a, const ParticleSettings &b) {
  return !(a == b);
}

// 预设效果
enum class PresetEffect : int {
  None = -1,
  CustomPresetBase = 100, // 自定义预设起始值: preset=100+index
};

// 内置预设数量 (已移除所有内置预设)
static constexpr int NUM_BUILTIN_PRESETS = 0;

// 自定义预设: 用户保存的粒子配置 (可包含预设改名)
struct CustomPreset {
  std::string name;          // 用户定义名称
  ParticleSettings settings; // 完整参数
};

class ParticleUI {
public:
  ParticleUI() = default;
  ~ParticleUI();

  // 初始化 (在GL上下文创建后)
  bool init(int screenW, int screenH);
  void shutdown();

  // 每帧调用: 更新+渲染
  void updateAndRender(float dt);

  // ImGui控制面板
  void renderUI();

  // 获取/应用可持久化设置 (绑定到媒体文件)
  ParticleSettings getSettings() const;
  void applySettings(const ParticleSettings &s);
  // 应用多个slot的设置列表 (切媒体时加载)
  void applySettingsList(const std::vector<ParticleSettings> &list);
  // 清除 pendingKillAll_ 标志 (异步首帧应用时, 粒子系统刚init无需killAll)
  void clearPendingKillAll() { pendingKillAll_ = false; }
  // #1778 Z6c-v2: 首帧CPU鱼群爆发 — part1置数, updateAndRender在
  // syncAllEmitterTransforms(发射器按当前scope/RT重摆)之后、update(dt)之前
  // 一次性消费(置0); 调用ParticleSystem::cpuBurstEmitFish(emit CS JIT移出
  // 出鱼关键路径, 哑帧只付defrag+render JIT)
  void setFishBurstPending(int n) { fishBurstPending_ = n; }
  // #7822: 请求清空全部粒子(下一帧GL context内执行; 特效级别切"无"等)
  void requestKillAll() { pendingKillAll_ = true; }
  // 延迟应用设置 (ParticleUI初始化完成前, 由setCurrentImage调用)
  void setPendingSettings(const ParticleSettings &s) {
    hasPendingSettings_ = true;
    pendingSettings_ = s;
  }

  // 切换预设 (presetId: PresetEffect值, 或100+index=自定义预设)
  void setPreset(int presetId);
  int getCurrentPreset() const { return currentPreset_; }

  // === 自定义预设管理 ===
  // 保存当前参数为自定义预设, 返回分配的presetId (100+index)
  int saveCustomPreset(const char *name);
  // 重命名预设 (presetId: 内置0-8, 自定义100+index)
  void renamePreset(int presetId, const std::string &newName);
  // 删除预设 (presetId: 内置0-8重置为默认名, 自定义100+index从列表移除)
  void deletePreset(int presetId);
  // 获取预设显示名 (含自定义名)
  std::string getPresetDisplayName(int presetId) const;
  // 自定义预设列表
  const std::vector<CustomPreset> &getCustomPresets() const {
    return customPresets_;
  }
  // 设置自定义预设列表 (从config加载)
  void setCustomPresets(const std::vector<CustomPreset> &presets) {
    customPresets_ = presets;
  }

  // 激活/停用
  void setActive(bool active) { active_ = active; }
  bool isActive() const { return active_; }
  int selectedType() const { return selectedType_; }
  /// 水波透视滑条当前值 (面板编辑中的值; 渲染侧应与此同步)
  float ripplePerspective() const { return vfxE_; }
  /// 选中水波时面板上的 A/B/C/D/E/F (半径/折射/强度/衰减/透视/波纹速度)
  void ripplePanelVfx(float &a, float &b, float &c, float &d, float &e,
                      float &f) const {
    a = vfxA_;
    b = vfxB_;
    c = vfxC_;
    d = vfxD_;
    e = vfxE_;
    f = vfxF_;
  }
  /// 选中水波时面板上的微风系数/声浪系数 (控制微风/声浪触发水波概率)
  /// 从水波slot的ParticleSettings读取 (不依赖当前编辑slot)
  void rippleWindScale(float &breeze, float &airwave) const;
  /// 水波渲染参数: 从水波slot的ParticleSettings读取光照/环境系数
  /// 找到该图片第一个水波类型slot, 返回其设置; 没有则返回false
  bool getRippleSlotLight(float &roll, float &pitch, float &str, float &ambient) const;
  /// #1655: 水波slot的面板风 (per-slot): 风力×风向/湍流 → 风生微波
  bool getRippleSlotWind(float &windX, float &windY, float &turb) const;
  /// 风向时钟值 (0≡12=上, 3=右, 6=下, 9=左; #7843 无随机风向)
  float rippleWindDir() const { return windDirection_; }
  /// 光照参数 (水波高光使用)
  float getLightRoll() const { return lightDirRoll_; }
  float getLightPitch() const { return lightDirPitch_; }
  float getLightStr() const { return lightDirStr_; }
  float getAmbientCoef() const { return envAmbientCoef_; }
  /// 有水面线框且尚无水波粒子时, 自动补一个激活的水波配置 (不切换当前编辑槽)
  void ensureWaterRippleParticle();
  /// 删除最后一个水面线框时调用: 清除全部水波粒子配置
  void clearWaterRippleParticles();
  // 雨/水花/水波折射: 用图片像素缓存, 禁止全屏捕获
  bool needsSceneCapture() const { return false; }
  // 从 g_viewer 当前图同步到折射纹理 (GL 上下文内调用)
  void syncViewerImageToScene();

  // ==== #1778-R6(Z6a): 场景同步快照 ====
  // 粒子GL专用线程模式下, g_viewer.currentSource(字符串)/plugins display
  // override 不能跨线程直读 → 主线程投帧前快照, syncViewerImageToScene消费。
  // (g_pixelCache自带g_pixelMutex可跨线程; 标量字段x64对齐读良性)
  struct SceneSnap {
    bool valid = false;
    std::string source;      // g_viewer.currentSource快照
    bool dimsLoaded = false; // g_viewer.dimsLoaded快照
    bool ovActive = false;   // plugins().isDisplayOverridden()
    uint64_t ovVer = 0;      // plugins().displayOverrideVersion()
    std::shared_ptr<std::vector<uint8_t>> ovPx;  // override像素拷贝(ver变化时)
    int ovW = 0, ovH = 0;
  };
  void setSceneSnap(const SceneSnap &s);   // 主线程: 每次投帧前(锁内拷贝)

  // UI可见性
  void toggleUI() { showUI_ = !showUI_; }
  void setUIVisible(bool v) { showUI_ = v; }
  bool isUIVisible() const { return showUI_; }
  bool isPanelOpen() const { return showUI_; }

  // === #1682: 固定发射位置十字星图标 (面板打开+固定位置模式时显示, 可拖动) ===
  // 图标是否应显示 (面板打开 && 发射位置=固定位置 && 图片已加载)
  bool isEmitIconVisible() const;
  // 指定slot的图标中心屏幕坐标 (面板打开 && 该slot发射位置=固定位置)
  // slot=-1 表示当前编辑slot; 无图标返回false
  bool emitIconScreenPos(int slot, float &x, float &y) const;
  // #1696: 同上, 并输出该slot半径px (radius * max(图片长,宽)) 供图标画圈
  bool emitIconScreenPosRad(int slot, float &x, float &y, float &rad) const;
  // 遍历全部slot的图标, 返回命中鼠标(半径内)的slot索引; 无命中返回-1
  // #7949: 多个粒子的十字星同时显示, 点击/拖动时自动切换对应slot
  int emitIconHitAll(float mx, float my) const;
  // 鼠标点是否命中图标 (半径阈值, 屏幕像素)
  bool emitIconHitTest(float mx, float my) const;
  // 开始拖拽指定slot的图标 (input_handler LMB按下沿命中时调用; 非当前slot自动切换)
  void emitIconBeginDrag(int slot);
  // 拖动图标到屏幕坐标 (换算归一化位置, 原地更新emitter+shift平移已有粒子, 双向同步滑条)
  void emitIconDragTo(float mx, float my);
  // 图标是否正在被拖拽 (input_handler用于抑制图片拖拽/长按/点击判定)
  bool isEmitIconDragging() const { return emitIconDragging_; }
  // LMB释放/面板关闭时结束拖拽
  void emitIconEndDrag();
  // #1696: 拖拽十字星图标期间滚轮调节半径 (dir: +1=放大一格, -1=缩小; 0=无)
  // 面板滑条与图标圆圈同步更新
  void emitIconScroll(int dir);
  // #1696: 拖拽中半径是否刚被滚轮修改 (input_handler抑制图片滚轮缩放判定用)
  bool isEmitIconScrollActive() const { return emitIconScrollActive_; }

  // 面板位置（屏幕坐标）— 供 updateWindowHitRegion 使用
  void getPanelRect(float &left, float &top, float &right,
                    float &bottom) const {
    left = panelLeft_;
    top = panelTop_;
    right = panelRight_;
    bottom = panelBottom_;
  }
  bool isPanelRectValid() const { return panelRectValid_; }

  // 粒子显示范围模式
  enum class Scope { FullScreen = 0, ImageArea = 1 };
  Scope getScope() const { return scope_; }
  void setScope(Scope s) { scope_ = s; }
  bool isImageAreaScope() const { return scope_ == Scope::ImageArea; }
  // 获取当前显示范围（屏幕坐标系：左、上、右、下）
  // FullScreen: 整个屏幕; ImageArea: 当前图片的AABB
  void getScopeRect(float &left, float &top, float &right, float &bottom) const;

  // 碰撞FBO设置 (由main.cpp调用)
  void setCollisionFBO(uint32_t fbo, int w, int h) {
    collisionFBO_ = fbo;
    collisionFBOW_ = w;
    collisionFBOH_ = h;
  }

  // === 碰撞+风力测试控制 (由test_runner调用) ===
  // 上传碰撞背景数据 (RGBA或BGRA, 左上角原点), 会在renderToPixels时延迟上传到GL
  // bgra=true时数据为BGRA格式, GPU端使用GL_BGRA直接上传(避免CPU逐像素转换)
  void setCollisionBackground(const uint8_t *data, int w, int h,
                              bool bgra = false);
  void setPixelCollisionEnabled(bool en) { pixelCollision_ = en; }
  bool isPixelCollisionEnabled() const { return pixelCollision_; }
  void setWind(float direction, float strength) {
    windDirection_ = direction;
    windStrength_ = strength;
  }

  // DX11模式: 在GL上下文中渲染粒子到FBO并读回像素
  // 调用前需已 glfwMakeContextCurrent 到GL窗口
  // 输出: pixelBuffer (RGBA, w*h*4)
  bool renderToPixels(unsigned char *pixelBuffer, int w, int h, float dt);

  // DX11零拷贝: 渲染到当前已绑定的FBO（不读回），返回是否有内容需叠加
  // 调用前需已 bind FBO + MakeContextCurrent；viewport/clear 由本函数处理
  bool renderToBoundFBO(int w, int h, float dt);

  // auto-test专用: 渲染单个粒子到pixelBuffer (黑色底图, 同步glReadPixels)
  // type=0..16, texIdx=atlas相对变体索引(与正式emitter一致: vTexIdx=typeBase+texIdx,
  //   昆虫texIdx=0..9对应变体, 如8=炫彩蝶), hue/lit/size=粒子参数
  // rollDeg/pitchDeg: 粒子旋转角度 (0,0=正面俯视, 90,0=侧视)
  // warmupFrames: 渲染前物理预热帧数(昆虫翅膀扇动进入稳定态, 0=只渲染当前态)
  bool renderSingleParticleToPixels(unsigned char *pixelBuffer, int w, int h,
                                    int type, int texIdx, float hue, float lit,
                                    float size, float rollDeg = 0.0f,
                                    float pitchDeg = 0.0f,
                                    int warmupFrames = 0);
  double lastSingleParticleGpuMs() const { return lastSingleParticleGpuMs_; }

  // #1699R3c 帧率基准(#8090 "4000fps→50fps"): 满编稳态场景每帧实测成本
  // (type/texIdx=粒子类型与变体, count/emitRate=满编数与出生率,
  //  warmupFrames预热后计测measureFrames帧: 每帧=完整GPU管线 update+render,
  //  无readback干扰, 结尾glFinish同步取墙钟) — 返回平均帧毫秒(-1=失败)。
  // bw/bh=离屏FBO分辨率: 512²轻载对照 + 1920×1080真实填充率(FS像素着色
  // 在4K级分辨率的开销只有大FBO才暴露)。
  // 用途: 鸟(成熟基线)/鱼群/雪雹陨同法对照, 场景间ms差=新特效真实成本。
  // #1762(帧率#8314-5): water=true → 全水域mask+水波emitter(折射/变暗/俯视/
  // CS mask限域全链路+水波ring渲染) — 用户真实水景场景对照。
  float benchmarkScenarioMs(int type, int texIdx, int count, float emitRate,
                            int warmupFrames = 90, int measureFrames = 180,
                            int bw = 512, int bh = 512, bool water = false);


  // billboard worley 隔离测试: 静止2D quad直接跑worley2D着色
  void renderWorleyBillboardTest();
  // === auto-test 参数override (在 renderSingleParticleToPixels 之前设置) ===
  // 设置后, inject 之后 renderOnly 之前会覆盖 typeVfx / lightDir / envTime
  void setTestVfx(float a, float b, float c) {
    testVfxA_ = a;
    testVfxB_ = b;
    testVfxC_ = c;
  }
  // #1675/#1686i: 火焰喷射方向 override (角度0~360°, 0=上,90=右,顺时针); -1=不覆盖
  void setTestVfxE(float e) { testVfxE_ = e; }
  void setTestLight(float roll, float pitch, float str) {
    testLightRoll_ = roll;
    testLightPitch_ = pitch;
    testLightStr_ = str;
  }
  // #1699R9n76: 环境光系数 override (-1=不覆盖; 全黑验证用例 lr/lp/ls=0+amb=0)
  void setTestEnvAmbientCoef(float c) { testEnvAmbientCoef_ = c; }
  void setTestTime(float t) { testEnvTime_ = t; }
  void setTestAniso(float r, float g, float b, float str) {
    testAnisoR_ = r;
    testAnisoG_ = g;
    testAnisoB_ = b;
    testAnisoStr_ = str;
    testAnisoEn_ = true;
  }
  void setTestDebugMode(int m) { testDebugMode_ = m; }
  void setTestFlags(int f) { testFlags_ = f; }
  // #1699R9d: auto-test鼠标注入 (e2e-watermask-fishmouse 水面鱼鼠标过滤) —
  // 覆盖真实鼠标世界坐标/吸引激活度 (attract=-999哨兵=不覆盖; inside强制true)
  void setTestMouse(float x, float y, float attract) {
    testMouseX_ = x;
    testMouseY_ = y;
    testMouseAttract_ = attract;
  }
  // #1699R9n100m2: e2e真实鼠标屏蔽 — headless测试环境GetCursorPos返回桌面
  // 真实光标, 恰在屏幕矩形内时mouseInside=true→uMouse.z=满强度吸引/驱散,
  // 鼠标力非确定性污染鱼群轨迹e2e(实测vel.z±220px/s原地画圈)。生产恒false。
  void setTestMouseDisabled(bool off) { testMouseDisabled_ = off; }
  // #1699R9e: 鱼群特写视角注入 (默认-999=不覆盖, 用类型语义视角)
  void setTestViewAngle(float va) { testViewAngle_ = va; }
  // R9n99m15: VS顶点dump (透传ParticleSystem)
  void setMeshVertDump(int on) {
    if (g_particleSystem) g_particleSystem->setMeshVertDump(on);
  }
  void clearTestOverrides() {
    testVfxA_ = testVfxB_ = testVfxC_ = -1.0f;
    testVfxE_ = -1.0f;
    testLightRoll_ = -999.0f;
    testLightPitch_ = -999.0f;
    testLightStr_ = -1.0f;
    testEnvAmbientCoef_ = -1.0f;
    testEnvTime_ = -1.0f;
    testSeed_ = -1;
    testLifeRatio_ = -1.0f;
    testAnisoEn_ = false;
    testDebugMode_ = 0;
    testFlags_ = 0;
    testMouseAttract_ = -999.0f;
    testViewAngle_ = -999.0f;
    testMouseDisabled_ = false; // #1699R9n100m2
  }
  void setTestSeed(int seed) { testSeed_ = seed; }
  // #7934: 火焰快熄灭态注入 — 覆盖注入粒子寿命比 (0..1, -1=不覆盖)
  void setTestLifeRatio(float r) { testLifeRatio_ = r; }

  // 测试接口: 清除所有发射器 (用于auto-test)
  void clearAllEmitters() { clearAllSlotEmitters(); }
  // 测试接口: 模拟UI面板自定义类型按钮点击 (与renderUI中按钮点击逻辑完全一致)
  void simulateCustomButtonClick(int typeIdx);
  // auto-test专用: 设置昆虫类型+指定变体(0-based isv), 从INI读取颜色/glow/freq
  void setupAutoTestInsect(int isv);
  // 测试接口: 获取指定slot的emitter ID列表
  const std::vector<int> &getEmitterIdsForSlot(int slot) const {
    static const std::vector<int> empty;
    if (slot < 0 || slot >= (int)slotEmitterGroups_.size())
      return empty;
    return slotEmitterGroups_[slot];
  }
  // 测试接口: 获取slot数量
  int getSlotCount() const { return (int)slotEmitterGroups_.size(); }
  // 测试接口: 获取/设置当前slot (auto-test诊断用)
  int getCurrentSlot() const { return currentSlot_; }
  void setCurrentSlotForTest(int s) { currentSlot_ = s; }
  // 测试接口: 获取内部scope计算结果 (auto-test诊断用)
  void getScopeParams(float &w, float &h, float &offX, float &offY) const {
    w = scopeW_;
    h = scopeH_;
    offX = scopeOffX_;
    offY = scopeOffY_;
  }
  int getScreenW() const { return screenW_; }
  int getScreenH() const { return screenH_; }
  // 测试接口: 获取最后应用的设置列表
  const std::vector<ParticleSettings> &getLastAppliedSettings() const {
    return lastAppliedSettings_;
  }

private:
  void setScreenSize(int w, int h) {
    screenW_ = w;
    screenH_ = h;
  }

private:
  bool active_ = false;
  int currentPreset_ = -1; // -1=None, 0-8=builtin, 100+=custom preset index
  int screenW_ = 1920, screenH_ = 1080;

  // UI参数
  float windStrength_ = 3.0f; // #1654: 风力默认3
  // #1686g/#1686i: 风向=浮点角度0~360°, 12/0点(上)起顺时针连续; 0≡360=上, 90=右,
  // 180=下, 270=左 (开发阶段不兼容旧时钟0~12存储)
  float windDirection_ = 300.0f; // 默认300°=旧10点(左上)
  float turbulence_ = 1.0f;
  int particleCount_ = 80;
  bool showUI_ = false;
  bool pixelCollision_ = false;
  Scope scope_ = Scope::ImageArea; // 固定为图片区域

  // 单粒子类型实时参数 (用于UI调节)
  int selectedType_ = 0;      // 当前选中的粒子类型 (0-13)
  float paramGravity_ = 9.8f; // 固定常量, 不再可调
  // paramDrag_已废弃 — 空气阻力从质量推导
  float paramWindFactor_ = 2.0f;
  float paramSize_ = 20.0f;
  float paramLife_ = 10.0f;
  float paramEmitRate_ = 50.0f;
  float paramSpeed_ = 1.0f;
  float paramHue_ = 90.0f;
  float paramLightness_ = 0.5f;
  float paramBounce_ = 0.3f;
  float paramMass_ = 1.0f;      // 惯性质量
  bool useCustomColor_ = false; // v38: 自定义颜色开关 (默认关=用粒子默认色)

  // 自定义参数: 贴图/模型选择
  int paramTexIdx_ = 0;          // 贴图索引 (0-based, 每类型有不同变体数)
  int paramMeshIdx_ = 0;         // 模型/形状索引
  float paramSaturation_ = 1.0f; // 饱和度 (HSL中的S)
  float paramAlpha_ = 1.0f;      // 透明度 (0~1)

  // 外部风力叠加系数 (per-image持久化, 0=使用全局默认)
  float breezeScale_ = 0.0f;
  float airwaveScale_ = 0.0f;
  // 粒子发射位置设置
  int emitPositionMode_ = 0; // 0=全图, 1=顶部, 2=底部, 3=逆风侧, 4=固定位置
  float emitPosX_ = 0.5f;
  float emitPosY_ = 0.5f;
  float emitRadius_ = 0.0f; // #1696: 固定位置发射半径 0~1 (0=旧点行为)
  // #1776(风主#8343): 水波slot的风向(度) — 鱼群逆风侧发射沿此逆风穿越;
  // syncAllEmitterTransforms每帧扫描刷新; -1=当前图无水波slot(回退本slot风向)
  float rippleWindDirDeg_ = -1.0f;
  float vfxA_ = 0.7f;
  float vfxB_ = 0.6f;
  float vfxC_ = 0.5f;
  float vfxD_ = 0.6f; // 水波衰减速度（#1654默认 0.60）
  float vfxE_ = 0.0f; // 水波透视 (选中水波时默认 1; 见 getDefaultVfxE)
  float vfxF_ = 0.0f; // 水波波纹速度 (选中水波时默认 0.6; 见 getDefaultVfxF)
  float glowR_ = 0.2196f, glowG_ = 0.7412f, glowB_ = 0.9725f; // 闪电光晕 RGB
  float fwSfxVolume_ = 1.0f;    // 烟花音效音量 0~1
  int fwMaxRandomKinds_ = 3;    // 随机模型同时种类 1~10
  float viewAngle_ = 0.5f;      // 0=俯视 … 0.5=平视 … 1=仰视
  float lightDirRoll_ = 90.0f;  // 光照方向旋转 (度, 0-360)
  float lightDirPitch_ = 0.0f; // 光照俯仰 (度, 0-360; 0=正面全亮, 默认0)
  float lightDirStr_ = 1.0f;    // 光照强度: 0=关, 1=默认, 2=强
  float envAmbientCoef_ = 1.0f; // 环境光系数: 0~2, 默认1.0

  // 星尘开关 (昆虫炫彩蝶/小精灵飞行时散落星尘粒子)
  bool stardustEnabled_ = false;

  // 昆虫鼠标交互
  float mouseAttract_ =
      -0.2f; // 吸引强度 -1~1 (负=驱散, 正=吸引; 默认-0.2=轻排斥)
  float scatterImpulse_ = 0.0f; // 散开冲量 (瞬时, CPU衰减)
  bool lmbWasDown_ = false;     // 左键上一帧状态 (rising edge检测)

  // v46: 各向异性 — 0=关, 1=开(用anisoR/G/B颜色+anisoStrength强度)
  int anisoMode_ = 0;
  float anisoR_ = 0.529f; // 天蓝 #87CEEB
  float anisoG_ = 0.808f;
  float anisoB_ = 0.922f;
  float anisoStrength_ = 0.4f; // 散射强度 (0~2, 默认0.4)
  bool normalMapEnabled_ = true; // 法线贴图开关 (默认开)
  float normalStrength_ = 0.3f;  // 法线贴图强度 (0~1, 默认0.3)

  // === auto-test 参数 override ===
  float testVfxA_ = -1.0f, testVfxB_ = -1.0f, testVfxC_ = -1.0f;
  float testVfxE_ = -1.0f; // #1675: 火焰喷射方向override(-1=不覆盖)
  float testLightRoll_ = -999.0f, testLightPitch_ = -999.0f,
        testLightStr_ = -1.0f;
  float testEnvTime_ = -1.0f;
  int testSeed_ = -1;
  float testLifeRatio_ = -1.0f; // #7934: 火焰快熄灭态注入(-1=不覆盖)
  bool testAnisoEn_ = false;
  float testAnisoR_ = 0, testAnisoG_ = 0, testAnisoB_ = 0, testAnisoStr_ = 0;
  int testDebugMode_ = 0;
  int testFlags_ = 0; // auto-test: bit0=关闭星尘, bit1=关闭身体(仅翅膀)
  // #1699R9d: auto-test鼠标注入 (attract=-999哨兵=不覆盖)
  float testMouseX_ = 0.0f, testMouseY_ = 0.0f, testMouseAttract_ = -999.0f;
  bool testMouseDisabled_ = false; // #1699R9n100m2: e2e真实鼠标屏蔽
  // #1699R9e: auto-test视角注入 (鱼群特写强制0.5平视的旁路; -999=不覆盖)
  float testViewAngle_ = -999.0f;
  // #1699R9n76: auto-test环境光系数注入 (-1=不覆盖; 全黑验证用例)
  float testEnvAmbientCoef_ = -1.0f;

  // 延迟GPU操作标志 (renderUI中设置, updateAndRender中在GL context内执行)
  bool pendingKillAll_ = false; // 需要killAllParticles
  int fishBurstPending_ = 0;    // #1778 Z6c-v2: 首帧CPU鱼群爆发(一次性, 消费后置0)
  Scope lastScope_ =
      Scope::ImageArea; // scope 变化检测基线 (applySettingsList/init 同步)

  // 碰撞FBO句柄 (由外部设置)
  uint32_t collisionFBO_ = 0;
  int collisionFBOW_ = 0, collisionFBOH_ = 0;

  // 延迟上传的碰撞背景数据 (activateTestItem时存储, renderToPixels时上传)
  // 直接存储原始指针和格式, 避免CPU端33MB复制+转换
  std::vector<uint8_t> pendingCollisionBg_;
  int pendingCollisionBgW_ = 0, pendingCollisionBgH_ = 0;
  bool hasPendingCollisionBg_ = false;
  bool pendingCollisionBgIsBGRA_ = false;

  // 延迟应用设置 (ParticleUI初始化完成前, 由setCurrentImage调用)
  bool hasPendingSettings_ = false;
  ParticleSettings pendingSettings_{};

  // 面板矩形（屏幕坐标）— 每帧由 renderUI 更新
  float panelLeft_ = 0, panelTop_ = 0, panelRight_ = 0, panelBottom_ = 0;
  bool panelRectValid_ = false;

  // 面板边缘吸附图片边缘 (snap & follow)
  static constexpr float SNAP_THRESHOLD = 15.0f; // 吸附阈值(像素)
  // 吸附类型: 0=none, 1-4=边缘配对
  // snapX_: 1=panelL→imgR, 2=panelR→imgL, 3=panelL→imgL, 4=panelR→imgR
  // snapY_: 1=panelT→imgB, 2=panelB→imgT, 3=panelT→imgT, 4=panelB→imgB
  int snapX_ = 0;
  int snapY_ = 0;

  // 跟踪面板打开/关闭状态变化（用于每次打开时重新定位）
  bool wasOpen_ = false;
  // #1682: 固定发射位置图标拖拽状态 (input_handler按下沿置位, 释放沿清除)
  bool emitIconDragging_ = false;
  // #1696: 图标拖拽中滚轮调节半径激活标志 (emitIconScroll置位, 帧末清除)
  bool emitIconScrollActive_ = false;
  // 打开后前N帧持续修正位置（AlwaysAutoResize需要2~3帧才收敛到真实尺寸）
  int repositionFrames_ = 0;
  // 跟踪上一帧窗口高度和底部位置（展开/折叠内容时保持底部固定，向上增长）
  float lastWinH_ = 0;
  float lastWinBottom_ = 0;
  double lastSingleParticleGpuMs_ = 0;

  // 发射器ID列表 (用于清除旧预设, 指向当前slot的emitter)
  std::vector<int> emitterIds_;

  // 多slot管理: 当前编辑的slot索引
  int currentSlot_ = 0;

  // 多slot emitter组: 每个slot的emitter ID列表, 用于同时渲染多个粒子配置
  std::vector<std::vector<int>> slotEmitterGroups_;

  // 最后一次applySettingsList应用的设置列表 (用于screenSize变化时重新应用)
  std::vector<ParticleSettings> lastAppliedSettings_;

  // scope计算结果 (setupEnvironment计算, createCustomEmitter使用)
  float scopeOffX_ = 0, scopeOffY_ = 0, scopeW_ = 1920, scopeH_ = 1080;

  // 自定义预设列表 (用户保存的, 持久化到config)
  std::vector<CustomPreset> customPresets_;
  // 编辑中的预设名buffer (双击改名用)
  char editNameBuf_[256] = {};
  int editingPresetId_ = -1;
  bool editNeedsFocus_ = false; // 仅在进入编辑模式首帧设焦点

  void clearEmitters();
  void clearAllSlotEmitters(); // 清除所有slot的emitter (含当前emitterIds_)
  void
  syncCurrentSlotEmitters(); // 将emitterIds_同步到slotEmitterGroups_[currentSlot_]
  void rebuildCurrentSlotEmitter(); // 仅重建当前slot的emitter(不影响其他slot)
  void rebuildAllEmitters();        // 重建所有slot的emitter(图片变化时调用)
  void applyPreset();
  void setupEnvironment(); // 设置环境(风/边界等), 从applyPreset提取
  // 按当前 scope 写回发射器世界坐标/区域 (不重建、不杀粒子)
  void applyEmitterPose(const ParticleSettings &s, EmitterConfig &e) const;
  // #1696: 全部固定位置slot的最大发射半径(px) — bounds margin扩展用
  float maxFixedEmitRadiusPx() const;
  void
  syncAllEmitterTransforms(); // 每帧: 图片拖动/缩放后所有slot发射器对齐图片
  void createCustomEmitter(const ParticleSettings &s,
                           std::vector<int> &outIds); // 自定义单粒子emitter
  void setMembersFromSettings(
      const ParticleSettings &s); // 仅设置成员变量(不创建emitter)
  void applyCustomParamsToEmitters(
      const std::vector<int> &ids);    // 将自定义参数应用到指定emitter列表
  void applyTypeDefaults(int typeIdx, bool force = false); // 切换类型: 全量重置参数+清场, 禁止串味; force=true跳过早返回
  void applyAnisoDefaults(int typeIdx, int texIdx); // 各向异性/法线贴图默认值恢复 (切换模型/恢复默认共用)


  // ImageArea 视图跟踪 (避免首帧/切图产生巨大 viewDelta)
  float lastImgWorldX_ = 0.0f, lastImgWorldY_ = 0.0f;
  float lastImgScale_ = 1.0f;
  bool haveLastImgWorld_ = false;
  // 折射: 当前已上传到 GL 的图片源 (切图时重传)
  std::string sceneImageSource_;
  int sceneUVMode_ = 0; // 0=验收棋盘全屏UV, 1=图片UV
  // #1778-R6(Z6a): 场景同步快照(主线程写/owner读, snapMtx_保护)
  SceneSnap sceneSnap_;
  std::mutex snapMtx_;
};

// 全局演示实例
extern ParticleUI *g_particleUI;

bool initParticleUI(int screenW, int screenH);
void shutdownParticleUI();

} // namespace particles
