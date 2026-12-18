#pragma once
// ============================================================================
// particle_ui.h — 粒子系统UI面板
//
// 用户可选择14种粒子类型独立配置参数, 并保存为自定义预设。
// 通过ImGui控制面板调整参数
// ============================================================================
#include "i18n.h"
#include "panel_snap.h"
#include "particle_system.h"
#include "particle_textures.h"
#include <atomic>       // pendingEmitMode_程序化切换请求
#include <cstdint>
#include <cstring>   // operator== memcmp(variantCounts)
#include <functional>   // owner线程路由
#include <map>
#include <memory>       // SceneSnap shared_ptr
#include <mutex>        // snapMtx_
#include <string>
#include <vector>

namespace particles {

// ==== 粒子owner线程路由 ====
// 驱动specialization账是per-thread的, 粒子GL全部搬专用线程
// 后, 主线程对粒子系统的GL/重活调用必须路由到owner线程执行。
// 主线程在粒子方法入口处调用particleRunOnOwner自动投递; owner线程内部
// 调用直跑不回流。
void setParticleOwnerRoute(std::function<void(std::function<void()>)> route);
void enterParticleOwnerThread();   // owner(GL)线程启动时调用一次
bool onParticleOwnerThread();      // 当前是否owner线程(未设置=true, legacy直跑)
bool particleRouteActive();        // 是否已启用路由(worker模式)
void particleRunOnOwner(std::function<void()> f);   // owner直跑/否则投递

// #2654 媒体前台期让路队列: 视频/动图播放时粒子重活(mesh库写入、GPU物化、
// 骨骼上传)不在主线程付账 → 排队; 媒体空闲帧由主循环 pumpParticleIdleJobs()
// 统一执行(仍在owner线程)。非媒体期等价 particleRunOnOwner。
void particleRunOnOwnerWhenIdle(std::function<void()> f);
void pumpParticleIdleJobs();   // 主循环每帧调用(媒体空闲时排空)

// owner首帧就绪信号 — worker part1(JIT哑帧)+首帧
// 完成前false; legacy模式init完成即置位。消费方:
// ①hot_reload particles组派发: false时跳过(改期重试, 脏标记保留) —
//   启动期bg共享ctx编译与JIT哑帧驱动级互踩会造成part1-A 9s黑洞;
// ②rpcOnOwnerSync: false时快失败返回缺省值(免owner不泵期10s阻塞黑洞)。
bool ownerFirstFrameDone();
void setOwnerFirstFrameDone();

// #2077: lua worker调用者标记 — l_rpc入口置位(thread_local)。
// rpcOnOwnerSync据此用短超时(250ms): lua worker被粒子RPC阻塞10s
// =tick/key/on_render全停(实测: 游戏冻结+HUD消失+棋盘缺行一体故障),
// owner忙(shader编译0.3~7s)时每tick重试=每10s阻塞。短超时快失败,
// lua侧重试节奏自然限流; HTTP/其他线程保持10s(交互级)。
void markRpcCallerLuaWorker();
bool rpcCallerIsLuaWorker();

// #2012变体补复活帧驱动检查点 — register_variant批量注册去抖(300ms
// 安静)后restoreFromPersisted重建; 由owner帧循环(main_dx11 worker)
// 每帧调用: 零sleep零阻塞(旧sleep/requeue方案教训见registry.cpp注释)。
void varRevivePollStep();


// 微风/声浪系数内部满档值 — GPU端 /满档 归一为0~1响应档位(b3_forces.hlsl)。
// UI滑条统一0~1.0显示域 = 内部值/满档 (#2725: 原始数值过大语义模糊;
// 内部存储/持久化/默认值/实际效果均不变, 特效编辑与天气水波面板同款换算)
inline constexpr float kBreezeScaleMax = 80000.0f;
inline constexpr float kAirwaveScaleMax = 30000.0f;

// 可持久化的粒子设置 (绑定到具体媒体文件, 全自动持久化到.fcc.json)
struct ParticleSettings {
  // active开关已删除(#2196/#10227): 面板slot数据存在即激活, 无数据无粒子
  int preset =
      -1; // PresetEffect as int (-1=None, 0-8=builtin, 100+=custom index)
  int particleCount = 80;
  // 粒子面板风已废除: 受风统一=全局微风/声浪(uBreezeWind/uAirwaveWind×
  // breezeScale/airwaveScale系数) + 全局湍流(微风面板参数)
  int scope = 1; // 固定为ImageArea

  // 单粒子类型详细参数 (用户在面板中调节的完整参数集)
  int selectedType = 0;      // 当前选中的粒子类型 (0-13)
  // 动态类型(扩展注册)名字备忘 — 序列化按名持久化
  // (selectedTypeName), 数字id与会话注册序耦合, 扩展缺席/顺序漂移即悬空;
  // 名字跨会话稳定: 扩展在场按名解析回当前会话id, 缺席时槽休眠(保数据)
  // 且resave透传名字不丢失, 扩展重装后自动恢复。空=内置类型。
  std::string selectedTypeName;
  int paramTexIdx = 0;       // 贴图变体索引 (0=随机, 1..N=指定)
  int paramMeshIdx = 0;      // 模型/形状索引
  float paramGravity = 9.8f; // 固定常量 (保留用于序列化兼容)
  // 空气阻力从质量推导(无独立阻力参数)
  float paramWindFactor = 1.0f;  // 风感度(#2902: 0~2线性, 默认1.0)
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
  // 5=全屏 — 该slot单独全屏显示(emitter路由到
  // g_particleSystemFS, 世界=整屏), 不影响其他slot(图片区渲染零改动);
  // 全屏鱼群不受水面mask约束(FS系统永不设mask)
  int emitPositionMode = 0; // 0=全图, 1=顶部, 2=底部, 3=逆风侧, 4=固定位置, 5=全屏
  float emitPosX = 0.5f;    // 固定位置X (0.0~1.0)
  float emitPosY = 0.5f;    // 固定位置Y (0.0~1.0)
  // 固定位置发射半径 (0~1, 对应图片长/宽中较大者; 0=点发射不扩散)
  // 位置+半径定义粒子出生点随机圆盘范围(允许图外出生), 飞鸟/昆虫=飞行活动范围
  float emitRadius = 0.0f;
  // #12295 摆放姿态(弧度): 固定位置+半径0静物(叶族/纸片/器物/导入模型/
  // 碎片)十字标记右键拖拽旋转 — mesh域=轨道yaw/pitch, 叶族=roll/pitch翻折
  float placeYaw = 0.0f;
  float placePitch = 0.0f;
  // 特效参数 (雨/雪/闪电/体积云雾烟火) — UI按类型显示不同标签
  float vfxA = 0.7f;
  float vfxB = 0.6f;
  float vfxC = 0.5f;
  float vfxD = 0.6f; // 水波: 衰减速度（默认 0.60）
  float vfxE = 0.0f; // 水波透视(默认见 getDefaultVfxE=1); 闪电光晕色相(旧)
  float vfxF = 0.0f; // 水波波纹速度(默认见 getDefaultVfxF=0.6)
  // #12635-2 烟雾交互画笔(正=生成烟带/负=驱散吹洞, 默认轻驱散-0.2 #13085风主令;
  // 仅Smoke类型面板暴露; Shift临时反转×2)
  float smokeBrushK = -0.2f;
  float glowR = 0.2196f, glowG = 0.7412f,
        glowB = 0.9725f; // 闪电光晕 RGB #38bdf8
  // 烟花音效总音量 (0~1, 仅 Firework 使用, 默认静音)
  float fwSfxVolume = 0.0f;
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
  // 模型自选数量列表 — 模型分类=随机(paramTexIdx==0)时"自选"窗口
  // 编辑的每变体粒子数量(0~类型上限)。variantCountN=有效长度(≤变体域);
  // 空/全0=随机模式(零回归)。固定数组而非vector: 主线程(面板写/序列化读)
  // 与owner线程(rebuild读)并发访问无堆重分配UB, 元素级原子读写与本项目
  // 标量成员宽松一致语义相同(见renderUI auto-save/owner路由注释)
  int variantCounts[kMaxVariantsPerType] = {};
  int variantCountN = 0;
};

// 字段级相等比较 — memcmp会连同bool后的padding垃圾字节(栈残留逐帧
// 变化)一起比较, 自动持久化每帧误判changed→每帧全量写盘;
// C++17无默认比较, 手写全字段==(padding免疫)
inline bool operator==(const ParticleSettings &a, const ParticleSettings &b) {
  return a.preset == b.preset &&
         a.particleCount == b.particleCount &&
         a.scope == b.scope &&
         a.selectedType == b.selectedType &&
         a.selectedTypeName == b.selectedTypeName &&
         a.paramTexIdx == b.paramTexIdx &&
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
         a.emitRadius == b.emitRadius &&
         a.placeYaw == b.placeYaw && a.placePitch == b.placePitch &&
         a.vfxA == b.vfxA && a.vfxB == b.vfxB &&
          a.vfxC == b.vfxC && a.vfxD == b.vfxD && a.vfxE == b.vfxE &&
          a.vfxF == b.vfxF && a.smokeBrushK == b.smokeBrushK &&
          a.glowR == b.glowR && a.glowG == b.glowG &&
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
         a.stardustEnabled == b.stardustEnabled &&
         a.variantCountN == b.variantCountN &&
         (a.variantCountN <= 0 ||
          memcmp(a.variantCounts, b.variantCounts,
                 sizeof(int) * (size_t)a.variantCountN) == 0);
}
inline bool operator!=(const ParticleSettings &a, const ParticleSettings &b) {
  return !(a == b);
}

// 预设效果
enum class PresetEffect : int {
  None = -1,
  CustomPresetBase = 100, // 自定义预设起始值: preset=100+index
};

// 内置预设数量 (当前无内置预设)
static constexpr int NUM_BUILTIN_PRESETS = 0;

// 自定义预设: 用户保存的粒子配置 (可包含预设改名)
struct CustomPreset {
  std::string name;          // 用户定义名称
  ParticleSettings settings; // 完整参数
};

class ParticleUI; // DeclFieldMap成员指针需要(不完整类可声明成员指针)

// 声明字段单一权威映射表条目 — register_type defaults(蛇形alias)/fsExitDefaults/
// fsEnterDefaults(驼峰)三类参数声明共用一张表驱动, 消灭6处逐字段if-else硬编码链
// (applyDefDefault/applyDefDefaultCfg/fsExit·fsEnter的Panel·Emitters四份)。
// 键名统一EmitterConfig驼峰(与emitters.update同源); alias=applyDefDefault旧
// defaults蛇形键(存量声明兼容); pF/pI/pB=面板成员(null=无面板映射,仅emitter侧
// 生效), eF/eI/eB=EmitterConfig成员(null=仅面板侧)。表体见particle_ui.cpp
// declFieldTable(类内static初始化取private成员偏移)。
struct DeclFieldMap {
  const char* key;
  const char* alias;    // nullptr=无蛇形alias
  float ParticleUI::*pF;
  int ParticleUI::*pI;
  bool ParticleUI::*pB;
  float EmitterConfig::*eF;
  int EmitterConfig::*eI;
  bool EmitterConfig::*eB;
  bool syncAttract;     // vfxC: 面板侧同步mouseAttract_(面板default声明同语义)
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
  // 撤销/重做恢复粒子 — 严格以imageParticles[currentImage]持久化数据为
  // 基准重建发射器(含面板成员采纳持久化值, 不回写)。显示立刻更新
  // (pendingKillAll清屏+按恢复列表重发射)。
  void restoreFromPersisted();
  // 清除双系统 pendingKillAll 标志 (异步首帧应用时, 粒子系统刚init无需killAll;
  // FS标志不清会在首个FS帧killAllParticles — 已在全屏发射期间=粒子清场消失)
  void clearPendingKillAll() { pendingKillAll_ = pendingKillAllFs_ = false; }
  // 请求清空全部粒子(下一帧GL context内执行; 特效级别切"无"等)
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
  // 导入向导专用 (#2432需求2/#11494): 按显式settings追加预设(非面板捕获),
  // settings.selectedTypeName按名绑定动态类型; 返回presetId(100+index)
  int addImportedPreset(const char *name, const ParticleSettings &s);
  // 重命名预设 (presetId: 内置0-8, 自定义100+index)
  void renamePreset(int presetId, const std::string &newName);
  // 删除预设 (presetId: 内置0-8重置为默认名, 自定义100+index从列表移除)
  void deletePreset(int presetId);
  // 导入类型预设删除联动清场(#2766/风主#13536): 立即杀该类型在飞粒子+
  // 移除其全部发射器(双系统) — 类型已注销的残留发射器按类型名匹配同清
  void purgeImportedTypeLive(const std::string &ident);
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

  // 激活/停用API已删除(#2196/#10227): 有slot数据即激活; 帧门控用
  // hasMainEmitters()/hasFsEmitters()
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
  /// 水波(涟漪特效)参数读写 — 线框属性「水面」分区编辑入口 (#10231):
  /// "水波"类型按钮已从特效编辑面板删除, 该分区为唯一用户调节入口。
  /// 取当前图水波slot设置副本 (无水波slot返回false)
  bool getRippleSlotSettings(ParticleSettings &out) const;
  /// 写回水波slot: 更新slot数据 + 同步全部水波emitter(vfx/光照/微风声浪)
  /// + 落盘; 特效编辑面板正编辑水波槽时同步面板成员, 防陈旧值经auto-save回写
  void applyRippleSlotSettings(const ParticleSettings &s);
  /// 恢复水波slot特效/环境参数为默认值 — 「水面」分区水波模式
  /// "恢复默认"按钮 (#10236); slot缺失时先自动补齐再写默认
  void restoreRippleSlotDefaults();
  /// 光照参数 (水波高光使用)
  float getLightRoll() const { return lightDirRoll_; }
  float getLightPitch() const { return lightDirPitch_; }
  float getLightStr() const { return lightDirStr_; }
  float getAmbientCoef() const { return envAmbientCoef_; }
  /// 有水面线框且尚无水波发射器时, 自动补一个激活的水波配置 (不触碰
  /// 特效编辑粒子列表 — #10321风主二令: 水波走天气系统模式, 参数存
  /// g_overlay.imageRipple独立"ripple"节, 发射器由模块自持id管理)
  void ensureWaterRippleParticle();
  /// 删除最后一个水面线框时调用: 清除水波发射器与参数条目
  void clearWaterRippleParticles();
  /// 水波发射器每帧自愈tick (renderUI顶部调用; 同天气syncWeatherParticles
  /// 模式 — 面板slot重建clearEmitters后模块id失效, 按type签名校验重建)
  void rippleFrameTick();
  // 雨/水花/水波折射: 用图片像素缓存, 禁止全屏捕获
  bool needsSceneCapture() const { return false; }
  // 从 g_viewer 当前图同步到折射纹理 (GL 上下文内调用)
  void syncViewerImageToScene();

  // ==== 场景同步快照 ====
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

  // === 固定发射位置十字星图标 (面板打开+固定位置模式时显示, 可拖动) ===
  // 图标是否应显示 (面板打开 && 发射位置=固定位置 && 图片已加载)
  bool isEmitIconVisible() const;
  // 指定slot的图标中心屏幕坐标 (面板打开 && 该slot发射位置=固定位置)
  // slot=-1 表示当前编辑slot; 无图标返回false
  bool emitIconScreenPos(int slot, float &x, float &y) const;
  // 同上, 并输出该slot半径px (radius * max(图片长,宽)) 供图标画圈
  bool emitIconScreenPosRad(int slot, float &x, float &y, float &rad) const;
  // 遍历全部slot的图标, 返回命中鼠标(半径内)的slot索引; 无命中返回-1
  // 多个粒子的十字星同时显示, 点击/拖动时自动切换对应slot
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
  // 拖拽十字星图标期间滚轮调节半径 (dir: +1=放大一格, -1=缩小; 0=无)
  // 面板滑条与图标圆圈同步更新
  void emitIconScroll(int dir, bool fine = false);   // fine(Shift按下)=半径1像素步进
  // 拖拽中半径是否刚被滚轮修改 (input_handler抑制图片滚轮缩放判定用)
  bool isEmitIconScrollActive() const { return emitIconScrollActive_; }
  // #12295 摆放模式: 十字标记悬浮(非拖拽)滚轮=缩放粒子大小
  // (冻结静物GPU端posSize.w=lifeParams.z实时同步; shift=单像素步进)
  // 返回true=已消费(非摆放模式/无命中=不消费, 交回原滚轮链)
  bool emitIconHoverWheel(int dir, bool shift, float mx, float my);
  // #12295 摆放模式: 十字标记右键按下=开始旋转拖拽 (非当前slot自动切换)
  // 返回true=命中摆放静物(接管右键, 不弹菜单)
  bool emitIconRotateStart(int slot);
  // 旋转拖拽: dx/dy=屏幕像素增量, fine=shift微步进(≈单像素级);
  // 写入placeYaw_/Pitch_ + 全部归属emitter(引脚块每帧同步GPU)
  void emitIconRotateBy(float dx, float dy, bool fine);
  void emitIconRotateEnd() { emitIconRotating_ = false; }
  bool isEmitIconRotating() const { return emitIconRotating_; }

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

  // === 鼠标吸引/驱离强度 (通用API — 供RPC/脚本创建发射器时设置) ===
  // 语义: -1~1, 负=驱离 正=吸引 0=关闭 (与面板"鼠标吸引"滑条vfxC_同源)。
  // 背景: env.attractStrength/mouseAttractBase 每帧读的是本成员(面板滑条影子),
  // 而 emitters.add(RPC) 直连 ParticleSystem::addEmitter 不经过面板 →
  // 脚本创建的发射器鼠标交互恒为面板残留值(默认-0.2轻排斥), 无法吸引。
  // 本setter=脚本侧唯一入口(owner线程语义: 仅赋值, 无GL调用, 任意线程安全)。
  void setMouseAttract(float v) { mouseAttract_ = v; }
  float getMouseAttract() const { return mouseAttract_; }

  // === 发射位置程序化切换 + 切出全屏参数声明应用 ===
  // 程序化切换请求(任意线程): 面板帧在「发射位置」滑条prevMode快照后应用,
  // 走与用户拖滑条完全相同的切换处理链(含光照置1/fsExitDefaults/
  // 清场重建)。面板关闭时挂起待开(与物理滑条同语义)。mode 0~5。
  void requestEmitMode(int mode);
  // 切出全屏(5→非5)时应用类型注册的fsExitDefaults: 前者写面板状态变量
  // (有面板成员映射的字段, 主线程调用); 后者写当前slot发射器全部声明字段
  // (owner线程内直调 — 与rebuildCurrentSlotEmitter同一owner job, 时序=
  // rebuild填新id后补值)。未声明/非动态注册类型零操作。
  void applyFsExitDefaultsToPanel();
  void applyFsExitDefaultsToEmitters();
  // 切入全屏(非5→5)时应用类型注册的fsEnterDefaults — 与fsExitDefaults
  // 完全对称: 前者写面板状态变量(主线程, 后写获胜可覆盖光照置1);
  // 后者写当前slot发射器全部声明字段(owner线程内直调, rebuild后补值)。
  // 未声明/非动态注册类型零操作。
  void applyFsEnterDefaultsToPanel();
  void applyFsEnterDefaultsToEmitters();

  // === 碰撞+风力测试控制 (由test_runner调用) ===
  // 上传碰撞背景数据 (RGBA或BGRA, 左上角原点), 会在renderToPixels时延迟上传到GL
  // bgra=true时数据为BGRA格式, GPU端使用GL_BGRA直接上传(避免CPU逐像素转换)
  void setCollisionBackground(const uint8_t *data, int w, int h,
                              bool bgra = false);
  void setPixelCollisionEnabled(bool en) { pixelCollision_ = en; }
  bool isPixelCollisionEnabled() const { return pixelCollision_; }

  // DX11模式: 在GL上下文中渲染粒子到FBO并读回像素
  // 调用前需已 glfwMakeContextCurrent 到GL窗口
  // 输出: pixelBuffer (RGBA, w*h*4)
  // fishBuffer 非空 (#9888): 启用海洋分层 — FBO双附件MRT, 输出两份:
  //   pixelBuffer=水上层(直绘), fishBuffer=水下层(海洋折射源); 均预乘RGBA
  bool renderToPixels(unsigned char *pixelBuffer, int w, int h, float dt,
                      unsigned char *fishBuffer = nullptr);

  // DX11零拷贝: 渲染到当前已绑定的FBO（不读回），返回是否有内容需叠加
  // 调用前需已 bind FBO + MakeContextCurrent；viewport/clear 由本函数处理
  bool renderToBoundFBO(int w, int h, float dt);

  // === 全屏粒子(发射位置=5)专用通道 ===
  // 是否存在全屏slot的emitter (owner线程写/任意线程读, 标量宽松一致)
  bool hasFsEmitters() const;
  // 主系统是否有需整帧的发射器 — RPC/扩展直加路径(lua emitters.add/
  // spawn_batch配套emitter, 不经面板slot组管理)与面板slot组两种来源。
  // 与hasFsEmitters对称: 否则RPC发射器存在但update/render门控恒关
  // =粒子死区(update不跑→bio网格域不更新+鱼不出生)。
  bool hasMainEmitters() const;
  // 全屏系统整帧: FS物理+渲染到FS粒子系统自持RT(DX域)+按需staging回读。
  // 主线程调用; winW/winH=显示世界尺寸(=窗口), w/h=RT尺寸(R3=窗口1:1)。
  // 返回是否有emitter渲染。DX域上屏=RT SRV直通(queryRenderTargetDX→
  // dx11AdoptExternalSrv, 附录A#0); pixelBuffer仅在wantPixels=true时回读
  // (规范§0零CPU回读——诊断/快照例外, 主循环steady态传false), 回读像素
  // =预乘RGBA、顶行在前行序(附录A#4)。
  bool renderFsToPixels(unsigned char *pixelBuffer, int w, int h,
                        float dt, int winW, int winH, bool wantPixels = true);

private:
  void setScreenSize(int w, int h) {
    screenW_ = w;
    screenH_ = h;
  }

private:
  int currentPreset_ = -1; // -1=None, 0-8=builtin, 100+=custom preset index
  int screenW_ = 1920, screenH_ = 1080;

  // UI参数 (粒子面板风已废除: 受风=全局微风/声浪+全局湍流)
  int particleCount_ = 80;
  bool showUI_ = false;
  bool pixelCollision_ = false;
  Scope scope_ = Scope::ImageArea; // 固定为图片区域

  // 单粒子类型实时参数 (用于UI调节)
  int selectedType_ = 0;      // 当前选中的粒子类型 (0-13)
  // 动态类型名字备忘 — setMembersFromSettings存入/
  // getSettings回填, 休眠槽(扩展缺席meta=null)resave不丢名
  std::string selectedTypeNameMemo_;
  float paramGravity_ = 9.8f; // 固定常量, 不再可调
  // 空气阻力从质量推导(无独立阻力参数)
  float paramWindFactor_ = 1.0f;  // 风感度(#2902: 0~2线性, 默认1.0)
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
  // 粒子发射位置设置 (5=全屏见struct注释)
  int emitPositionMode_ = 0; // 0=全图, 1=顶部, 2=底部, 3=逆风侧, 4=固定位置, 5=全屏
  // 程序化切换请求(requestEmitMode写入; 面板帧prevMode快照后消费,
  // -1=无请求) — 物理鼠标禁用场景的E2E切换入口
  std::atomic<int> pendingEmitMode_{-1};
  float emitPosX_ = 0.5f;
  float emitPosY_ = 0.5f;
  float emitRadius_ = 0.0f; // 固定位置发射半径 0~1 (0=点发射)
  // #12295 摆放姿态(弧度): 十字标记右键拖拽旋转 — 持久化于ParticleSettings;
  // mesh域=轨道yaw/pitch(extra2.xy), 叶族=roll/pitch翻折(rotation.xy)
  float placeYaw_ = 0.0f;
  float placePitch_ = 0.0f;
  bool emitIconRotating_ = false; // 右键旋转拖拽进行中
  float vfxA_ = 0.7f;
  float vfxB_ = 0.6f;
  float vfxC_ = 0.5f;
  float vfxD_ = 0.6f; // 水波衰减速度（默认 0.60）
  float vfxE_ = 0.0f; // 水波透视 (选中水波时默认 1; 见 getDefaultVfxE)
  float vfxF_ = 0.0f; // 水波波纹速度 (选中水波时默认 0.6; 见 getDefaultVfxF)
  float smokeBrushK_ = -0.2f;   // #12635-2 烟雾交互画笔(正=生成/负=驱散, 默认-0.2)
  float glowR_ = 0.2196f, glowG_ = 0.7412f, glowB_ = 0.9725f; // 闪电光晕 RGB
  float fwSfxVolume_ = 0.0f;    // 烟花音效音量 0~1, 默认静音
  int fwMaxRandomKinds_ = 3;    // 随机模型同时种类 1~10
  float viewAngle_ = 0.5f;      // 0=俯视 … 0.5=平视 … 1=仰视
  float lightDirRoll_ = 90.0f;  // 光照方向旋转 (度, 0-360)
  float lightDirPitch_ = 0.0f; // 光照俯仰 (度, 0-360; 0=正面全亮, 默认0)
  float lightDirStr_ = 1.0f;    // 光照强度: 0=关, 1=默认, 2=强
  float envAmbientCoef_ = 1.0f; // 环境光系数: 0~2, 默认1.0

  // 面板参数→emitter推送必须变更驱动: 若每帧无条件全量覆写 emitterIds_
  // 的发射器, 面板打开期间任何外部修改(RPC emitters.update/扩展watchdog
  // 自愈)一帧内即被面板陈旧成员值清洗。快照=上次推送时的面板成员打包,
  // 无变化则零写入(外部修改存活), 变化则全量推送一次(last-writer-wins,
  // 与anyVfxChanged块语义一致)。
  struct PanelPushShadow {
    bool valid = false;
    float f[48];
    int i[12];
  };
  PanelPushShadow panelPushShadow_;

  // 星尘开关 (昆虫炫彩蝶/小精灵飞行时散落星尘粒子)
  bool stardustEnabled_ = false;

  // 模型自选 — 随机模式下每变体粒子数量的面板镜像
  // (variantCountN_=0=无自选数据=随机模式; 与ParticleSettings.variantCounts
  // 经getSettings/setMembersFromSettings同步; 主线程写/owner读宽松一致)
  int variantCounts_[kMaxVariantsPerType] = {};
  int variantCountN_ = 0;
  // 自选窗口状态 (renderUI主线程独占)
  bool variantPickOpen_ = false;  // 窗口打开
  bool variantPickPlaced_ = false; // 窗口首次定位完成(ImGuiCond_Once手动控制)
  bool variantPickReq_ = false;   // (#3071 F8) rpc variant_pick 打开请求(帧首消费)
  int variantPickBuf_[kMaxVariantsPerType] = {}; // 编辑缓冲(打开时=持久化数据)
  int variantPickBufN_ = 0;       // 缓冲有效长度(=当前类型变体数)
  float variantPickX_ = 0, variantPickY_ = 0; // 首次定位坐标(主面板右侧)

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

  // 延迟GPU操作标志 (renderUI中设置, updateAndRender中在GL context内执行)
  bool pendingKillAll_ = false; // 需要killAllParticles
  bool pendingKillAllFs_ = false; // FS系统的killAll (与主系统分开消费)
  // FS回读PBO内容失效标志 — FS粒子被清场(pendingKillAllFs_
  // 消费/slot删除killEmitterParticles)后, PBO双缓冲里的上一帧旧粒子画面已成
  // 无效内容; 不重置则下一帧呈现的仍是旧帧=闪现1帧旧全屏粒子。
  // renderFsToPixels消费后复位。owner线程写/owner线程读(renderFsToPixels同线程)。
  bool fsPboInvalidate_ = false;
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

  // 面板边缘吸附图片边缘 (snap & follow) — 统一吸附管理器 (#2603)
  // 吸附编码/行为规范见 panel_snap.h
  psnap::Ctx snap_;

  // 固定发射位置图标拖拽状态 (input_handler按下沿置位, 释放沿清除)
  bool emitIconDragging_ = false;
  // 图标拖拽中滚轮调节半径激活标志 (emitIconScroll置位, 帧末清除)
  bool emitIconScrollActive_ = false;

  // 发射器ID列表 (用于清除旧预设, 指向当前slot的emitter)
  std::vector<int> emitterIds_;

  // 多slot管理: 当前编辑的slot索引
  int currentSlot_ = 0;

  // 多slot emitter组: 每个slot的emitter ID列表, 用于同时渲染多个粒子配置
  std::vector<std::vector<int>> slotEmitterGroups_;

  // 最后一次applySettingsList应用的设置列表 (用于screenSize变化时重新应用)
  std::vector<ParticleSettings> lastAppliedSettings_;

  // 面板槽配置归属的媒体路径 — rebuildAllEmitters在"本图无粒子数据"回退分支
  // 只有等于currentImage时才按面板参数建发射器(#14978: 否则切到不同尺寸的空图
  // 会把上一图的面板类型发射器重建出来=所有粒子类型跨图传染并落盘)
  std::string configuredImage_;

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
  // 全部固定位置slot的最大发射半径(px) — bounds margin扩展用
  float maxFixedEmitRadiusPx() const;
  // 十字星图标遍历的slot总数 — 以持久化列表为准(空列表=0, 无幽灵slot:
  // currentSlot_越界时面板成员是删除后的残留值, 不代表真实粒子)
  int emitIconSlotCount() const;
  void
  syncAllEmitterTransforms(); // 每帧: 图片拖动/缩放后所有slot发射器对齐图片
  void createCustomEmitter(const ParticleSettings &s,
                           std::vector<int> &outIds); // 自定义单粒子emitter
  void setMembersFromSettings(
      const ParticleSettings &s); // 仅设置成员变量(不创建emitter)
  void applyCustomParamsToEmitters(
      const std::vector<int> &ids);    // 将自定义参数应用到指定emitter列表
  void applyAnisoDefaults(int typeIdx, int texIdx); // 各向异性/法线贴图默认值恢复 (切换模型/恢复默认共用)
  // 模型自选窗口渲染 (renderUI主面板之后调用, 主线程) —
  // 列表数据源=fillVariantNames(内置+registry动态域合并, 支持扩展),
  // 数量上限=particleCountCapOf(与面板"最大粒子数"滑条一致)
  void renderVariantPicker();
  // 应用自选列表到当前slot — 写面板镜像+清场+重建发射器
  // (整包闭包路由owner原子执行, 同switchVariant竞态防护; n<=0或全0=清空回随机)
  void applyVariantCounts(const int *counts, int n);
  // 自选模式激活(分类=随机且自选列表有非0项) — UI禁用/防覆写判定
  bool variantPickActiveNow() const {
    if (paramTexIdx_ != 0 || variantCountN_ <= 0)
      return false;
    for (int i = 0; i < variantCountN_; i++)
      if (variantCounts_[i] > 0)
        return true;
    return false;
  }

  // ── renderUI 域拆分(refine3项19 纯搬运, 原函数按域提取+主函数编排) ──
  void particleUiFrameTicks();                      // 帧级tick(水波自愈/导入/器物注册)
  void particleUiVideoModeGuard();                  // 视频/3D模式强制关闭面板
  void particleUiReopenRestore(bool justOpened);    // 打开时从slot设置恢复面板成员
  void particleUiRenderSlotBar(float contentW);     // 多配置slot选择区(下拉/新增/删除)
  void particleUiRenderPresetList(float contentW);  // 自定义预设按钮列表(改名/删除)
  void particleUiRenderPresetActionRow(float contentW); // 保存为预设/导入按钮行
  void particleUiRenderTypeButtons(float contentW); // 粒子类型按钮网格(内置+动态)
  void particleUiRenderRestoreDefaultsBtn();        // 恢复默认按钮(保留类型/变体)
  void particleUiRenderVariantSelect();             // 模型分类下拉+自选按钮+变体切换
  void particleUiRenderCoreParams(bool isRipple);   // 质量/风感/大小/寿命/视角/发射位置/发射率/数量
  void particleUiRenderVfxParams(bool isRipple);    // 特效参数区(按类型分支+声明滑条)
  bool particleUiRenderColorAniso(bool isRipple);   // 自定义颜色/各向异性/法线贴图(返回colorEnabled)
  void particleUiPushPanelToEmitters(bool colorEnabled); // panelChanged变更驱动推送
  void particleUiRenderEnvParams(bool isRipple);    // 环境参数折叠类别(光照/微风/碰撞)
  void particleUiRenderAutoSave();                  // 自动持久化当前slot设置
  void particleUiRenderEmitIcons();                 // 固定发射位置十字星图标

public:
  // (#2361五轮) 鼠标交互链诊断JSON(rpc get_mouse_diag消费: mousesample统一源/
  // scope矩形/有效吸引滑条 — 排查真实鼠标链断点, owner线程调用)
  std::string mouseDiagJson() const;
  // 切换类型: 全量重置参数+清场, 禁止串味; force=true跳过早返回
  // (rpc select_type / 面板类型按钮共用; 内部自动路由owner线程)
  void applyTypeDefaults(int typeIdx, bool force = false);
  // #12295 摆放模式默认值重断言(mode4下类型/变体切换后回写摆放默认;
  // 语义见particle_ui.cpp定义处注释)
  void reassertPlacementDefaults();
  // 类别通用默认值(register_type defaults={字段=值})→面板滑条成员
  // — applyTypeDefaults动态类型分支调用(面板初值/恢复默认同源); 未知字段忽略
  bool applyDefDefault(const std::string &k, float v);
  // 声明字段通用写入器(查declFieldTable单一映射表) — applyDefDefault
  // /applyFsExit(Enter)DefaultsToPanel(Emitters)全部经此写入, 零逐参数分支;
  // 面板版处理面板成员(private访问), emitter版static供registry侧
  // applyDefDefaultCfg同表收敛。无对应成员映射返回false(字段仅另一侧生效)。
  bool writeDeclFieldToPanel(const std::string &k, float v);
  static bool writeDeclFieldToEmitter(EmitterConfig &e, const std::string &k,
                                      float v);
  // 查询类型+变体的默认不透明度 — 取消勾选"自定义颜色"
  // 时恢复默认透明通道用(颜色由colorHue=-1哨兵实时回本色, alpha无哨兵必须
  // 重置参数值)。默认值与applyTypeDefaults(基准1.0/Rain 0.3/Fire 0.97)+
  // 变体切换(Fire烛火/喷枪0.60)+动态类型defDefaults严格同源, 改默认值须同步。
  float defaultAlphaOf(int typeIdx, int texIdx) const;
  // 面板程序化选变体(rpc select_variant) — 等价"模型分类"滑条切到
  // texIdx(0=随机,1..16=变体); 杀当前粒子+重建发射器(与滑条onChange同效)
  void setPanelVariant(int texIdx);
  // 清面板slot组记录(emitterIds_+slotEmitterGroups_) — RPC
  // emitters.clear消费。否则syncAllEmitterTransforms每帧按slot组重建面板
  // 默认参数发射器, 顶替lua RPC管理的发射器(主系统被默认鱼污染)
  void clearPanelSlotGroups();
  // (#3071 F8) 程序化打开"模型自选"窗口(rpc variant_pick, 测试入口) —
  // 请求标志在renderVariantPicker帧首消费(与"自选"按钮同状态语义), 避免UI
  // 线程窗口状态被rpc线程直写。
  void requestOpenVariantPick();

private:

  // 声明字段表体(单一权威映射, 见DeclFieldMap注释) — 类内static
  // 初始化以取private面板成员偏移; 面板/emitter两个通用写入器共用
  static const DeclFieldMap *declFieldTable(int &nOut);

  // 全屏(5)slot专用 — FS系统发射器位姿(世界=整屏, 原点=屏心)
  void applyEmitterPoseFS(const ParticleSettings &s, EmitterConfig &e) const;
  // 每帧按fsScope重算全部FS slot发射器位置/区域(renderFsToPixels内)
  void syncFsEmitterTransforms();
  // FS粒子系统帧内鼠标交互状态 (与主系统独立, 防双实例互串)
  struct MouseInteractState {
    float cooldown = 0.0f;
    float holdTime = 0.0f;
    float lastAttract = 0.0f; // #10885: 上帧mouseAttract_值(极性切换清残留)
    bool lmbWasDown = false;
    // 左键按下点屏幕像素坐标(raw) — 长按规则要求按下抬起期间鼠标未移动
    // (与右键长按同规则: 距按下点>dragThreshold即拖动, 取消长按判定)
    float downX = 0.0f, downY = 0.0f;
  };
  MouseInteractState fsMouse_;
  // FS世界尺寸(=窗口显示px, renderFsToPixels每帧刷新; 供emit位姿基准)
  float fsScopeW_ = 0.0f, fsScopeH_ = 0.0f;
  // 显示→RT坐标比例 (CS物理域=RT px, vs_particle ndc=pos/(uScreenSize/2);
  // 发射盒/边界/鼠标world必须×此比例, 否则4K下为2×=交互位置偏离+发射盒越视口闪烁)
  float fsWorldK_ = 1.0f;

  // ImageArea 视图跟踪 (避免首帧/切图产生巨大 viewDelta)
  float lastImgWorldX_ = 0.0f, lastImgWorldY_ = 0.0f;
  float lastImgScale_ = 1.0f;
  float lastImgScaleY_ = 1.0f;   // RT高跟踪(RT宽高独立量化跳变)
  bool haveLastImgWorld_ = false;
  // 折射: 当前已上传到 GL 的图片源 (切图时重传)
  std::string sceneImageSource_;
  int sceneUVMode_ = 0; // 0=验收棋盘全屏UV, 1=图片UV
  // 场景同步快照(主线程写/owner读, snapMtx_保护)
  SceneSnap sceneSnap_;
  std::mutex snapMtx_;
};

// 全局演示实例
extern ParticleUI *g_particleUI;

// #2503 鼠标扫掠轨迹可视化对比(风主令#11682) — ImGui前景层绘制:
// 青=raw光标屏轨迹(真值) 绿=CPU轨迹环逆映射 品红=旧GPU判定(y·ca)
// 白圈=气球渲染表观位(persp) 橙圈=旧正交命中域; renderer每帧调用(主线程)
void drawSweepDebugOverlay();

bool initParticleUI(int screenW, int screenH);
void shutdownParticleUI();

} // namespace particles
