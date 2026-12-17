#pragma once

#include "imgui.h"
#include "object_kind.h"
#include "particle/particle_ui.h"
#include "config.h"  // FccConfig 出厂预设常量 (微风默认值单一权威源)
#include <nlohmann/json.hpp>
#include <cmath>
#include <cstdint>    // uint8_t (线框合并/去重作用域掩码)
#include <functional>
#include <mutex>       // g_imgPartMtx 互斥保护
#include <string>
#include <unordered_map>
#include <vector>

// ============================================================================
// curve.h — 曲线框标注 + 布料物理
//
// 包含：
//   1. BezierCurve / OverlayState — 闭合贝塞尔曲线框，交互状态，JSON持久化
//   2. SoftBody / SoftBodySim — 阻尼弹簧质点，拖动图片时产生果冻变形
//   3. 坐标转换 — 归一化图像坐标 ↔ 屏幕坐标
//   4. 曲线拟合/生成 — 手绘路径等弧长重采样、圆形检测、Catmull-Rom采样
//   5. 渲染 — ImGui DrawList 绘制曲线框和控制点
// ============================================================================

// ============================================================================
// 曲线框数据结构
// ============================================================================

// 右键手绘曲线复杂度判定阈值 — 曲率拐点(凹凸翻转点)数
// 大于此值的路径视为复杂曲线: 不限制控制点数量(≤kWireframeMaxAnchors),
// 按精确匹配+控制点最少原则拟合。0~3个拐点=简单曲线(圆/椭圆/S弧), 走
// numAnchors 均匀采样逻辑。
constexpr int kFreehandInflectionComplex = 3;

// 非编辑器模式复杂曲线拟合的默认渲染偏差目标(像素) — 渲染后曲线
// 与手绘轨迹的最大偏差≈此值(与自动匹配轮廓 precision 默认2.0px 同语义)
constexpr float kFreehandPrecisionDefault = 2.0f;

// 线框独立物理参数 (覆盖全局/本图参数)
struct CurvePhysicsParams {
  bool active = false;       // true = 此线框有独立物理参数
  float massMult = 1.0f;     // 质量系数(-100~100): 重建时原质量×此值
  float damping = 160.0f;    // 阻尼比zeta(无量纲, 0=无阻尼/永振荡, 1000=临界阻尼)
                             // 实际zeta = damping * forceFactor(0.001)
  float stiffness = 0.66f;   // PBD距离约束刚度(0~1)
  float springK = 16.0f;     // 位置弹簧刚度(N/m)
};

// 兼容旧名（物体属性为全局 ObjectKind）
using CurveObjectKind = ObjectKind;
inline const char* curveObjectKindKey(ObjectKind k) { return objectKindKey(k); }
inline const char* curveObjectKindName(ObjectKind k) { return objectKindKey(k); }

struct BezierCurve {
  // 锚点：归一化图像坐标 [0,1]²
  std::vector<ImVec2> anchors;
  // 矩形线框: anchors为4个角点, 渲染/采样时直接作为多边形顶点(不过Catmull-Rom平滑)
  bool isRect = false;
  // 反相线框: 删除mask区域(挖孔效果), 显示为橙色
  bool inverted = false;
  // (#2820/#13997) 非闭合曲线(编辑器按住Alt画线): 首尾不自动连接 —
  // 矢量渲染只描边不填充, 且不参与限制范围(编辑器#13998风主令)
  bool open = false;
  // 线框独立物理参数
  CurvePhysicsParams physics;
  // 线框属性（全局 ObjectKind，默认静物）
  ObjectKind objectKind = kDefaultObjectKind;

  bool empty() const { return anchors.empty(); }
  size_t size() const { return anchors.size(); }
};

/// 新建线框：显式默认物体属性=静物
inline BezierCurve makeBezierCurve(std::vector<ImVec2> anchors) {
  BezierCurve c;
  c.anchors = std::move(anchors);
  c.objectKind = kDefaultObjectKind;
  return c;
}

/// 矩形直角 → 贝塞尔4控制点结构: 每个直角 C 用
/// [入边点A, C, C, 出边点B] 共4个控制点精确模拟 — A/B 在直边上、双角点重合,
/// centripetal CR 下: A→C 与 C→B 段切线精确沿边方向 → 两条直边+直角零偏差
/// (曲线精确经过角点, 非折线非圆角)。输入为4个角点(顺/逆时针均可)。
inline std::vector<ImVec2>
rectCornerBezierAnchors(const std::vector<ImVec2> &rectAnchors) {
  std::vector<ImVec2> out;
  int n = (int)rectAnchors.size();
  if (n < 3) {
    out = rectAnchors;
    return out;
  }
  out.reserve((size_t)n * 4);
  for (int i = 0; i < n; i++) {
    const ImVec2 &prev = rectAnchors[(i - 1 + n) % n]; // 入边另一端
    const ImVec2 &c = rectAnchors[i];                  // 本角
    const ImVec2 &next = rectAnchors[(i + 1) % n];     // 出边另一端
    auto edgeLen = [](const ImVec2 &a, const ImVec2 &b) {
      float dx = b.x - a.x, dy = b.y - a.y;
      return std::sqrt(dx * dx + dy * dy);
    };
    // 入/出点距角 = 0.25×较短邻边 → 永不越过邻角(短边中点内), 不交叉
    float dIn = 0.25f * std::min(edgeLen(prev, c), edgeLen(c, next));
    float dOut = dIn;
    ImVec2 din{(c.x - prev.x) / std::max(edgeLen(prev, c), 1e-12f),
               (c.y - prev.y) / std::max(edgeLen(prev, c), 1e-12f)};
    ImVec2 dout{(next.x - c.x) / std::max(edgeLen(c, next), 1e-12f),
                (next.y - c.y) / std::max(edgeLen(c, next), 1e-12f)};
    out.push_back({c.x - din.x * dIn, c.y - din.y * dIn}); // A: 入边点
    out.push_back(c);                                      // 角点 ×2
    out.push_back(c);
    out.push_back({c.x + dout.x * dOut, c.y + dout.y * dOut}); // B: 出边点
  }
  return out;
}

/// 新建矩形线框: 4角锚点(归一化坐标), isRect=true
/// 矩形每个直角转换为贝塞尔曲线 — 每直角4控制点精确模拟
/// (rectCornerBezierAnchors), 渲染走 Catmull-Rom(禁折线), 直边/直角零偏差
inline BezierCurve makeRectCurve(std::vector<ImVec2> rectAnchors) {
  BezierCurve c = makeBezierCurve(rectCornerBezierAnchors(rectAnchors));
  c.isRect = true;
  return c;
}

/// 旧式4角isRect曲线(磁盘旧档/内存残留) → 16点直角贝塞尔结构
/// 非4锚点原样返回
inline std::vector<ImVec2> upgradeRectCurveAnchors(const BezierCurve &c) {
  if (c.isRect && c.anchors.size() == 4)
    return rectCornerBezierAnchors(c.anchors);
  return c.anchors;
}

/// 「布料」属性线框参与柔体/布料物理
/// (挂饰不做布料物理, 走 GPU Pixel Shader 摆动 — 见 dx11_ornament)
inline bool curveParticipatesInSoftbody(const BezierCurve &c) {
  return c.objectKind == ObjectKind::Cloth;
}

/// 「人脸/静物」线框: 区域内刚性跟随全图布料(整体位移、内部不变形), 不参与柔体
inline bool curveBindsSoftbodyParticles(const BezierCurve &c) {
  return c.objectKind == ObjectKind::Face || c.objectKind == ObjectKind::Prop;
}

inline size_t countSoftbodyCurves(const std::vector<BezierCurve> &curves) {
  size_t n = 0;
  for (const auto &c : curves)
    if (curveParticipatesInSoftbody(c) && c.anchors.size() >= 3)
      ++n;
  return n;
}

inline bool hasSoftbodyCurves(const std::vector<BezierCurve> &curves) {
  return countSoftbodyCurves(curves) > 0;
}

inline size_t countBindCurves(const std::vector<BezierCurve> &curves) {
  size_t n = 0;
  for (const auto &c : curves)
    if (curveBindsSoftbodyParticles(c) && c.anchors.size() >= 3)
      ++n;
  return n;
}

inline bool hasBindCurves(const std::vector<BezierCurve> &curves) {
  return countBindCurves(curves) > 0;
}

/// 是否存在可用于水波 mask 的「水面」线框 (不限条数)
bool hasWaterSurfaceCurves();
/// 是否存在水波特效 (#10446): 仅由水面线框决定 — 无线框时残留水波slot不激活
/// 用于"全图气动(idleMult)"默认值判定与声浪分析必要性: 有水波特效 → 默认0
bool hasWaterRippleEffect();
/// #10446 删除旧数据残留的"无线框水波": 当前图无水面线框时删除水波
/// slot(Ripple/Splash)数据并保存sidecar; 返回true=删除了slot。
/// (setCurrentImage 在 applySettingsList 前调用 — emitter按清理后列表重建)
bool pruneOrphanWaterRippleSlots();
/// 是否存在激活的粒子效果: 当前图片任一粒子slot active=true
/// (全部类型; 水波slot特效归 hasWaterRippleEffect/#10446 判定)
/// 用于"全图气动(idleMult)"默认值判定: 有粒子效果 → 默认0
bool hasActiveParticleEffect();
/// 是否存在可用于地面 mask 的「地面」线框 (不限条数)
bool hasGroundSurfaceCurves();
/// 是否存在可用于天空 mask 的「天空」线框
bool hasSkySurfaceCurves();
/// 是否存在可用于障碍 mask 的「布料/静物/人脸/挂饰」线框
bool hasObstacleCurves();
/// 是否存在「挂饰」线框 (ObjectKind::Ornament, GPU 摆动)
bool hasOrnamentCurves();
/// 是否存在可用于风吹摆动的「树林/草地」线框
bool hasWindSwayCurves();
/// 是否存在「树林」线框 (Forest mask prebake)
bool hasForestSwayCurves();
/// 是否存在「草地」线框 (Grass mask prebake)
bool hasGrassSwayCurves();

// ============================================================================
// PhysicsParams: 本图专用物理参数 (覆盖全局默认值)
// 持久化到图片元数据或 .fcc.json
// ============================================================================

struct PhysicsParams {
  bool active = false; // true = 此图有per-image物理参数覆盖

  // 布料(曲线)物理 — UI类别「局部物理」
  float sbScale = 0.27f;        // 物理缩放: 1 NDC = 此值米
  float sbGravity = 9.8f;       // 重力加速度(m/s²): 局部物理(原仅全局config字段)
  int sbMeshDivisions = 256;    // 布料网格细分数: 局部物理(原仅全局config字段)
  float sbMass = 16.0f;          // 布料总质量(kg)
  float sbDamping = 60.0f;       // 阻尼比zeta(无量纲, 0=无阻尼/永振荡, 1000=临界阻尼)
                                  // 实际zeta = sbDamping * forceFactor(0.001)
  float sbStiffness = 0.5f;      // PBD约束刚度(0~1)
  float sbSpringK = 12.0f;       // 位置弹簧刚度(N/m)
  float sbDomeHeight = 0.02f;    // 穹顶中心高度(米)
  float sbInitialImpulse = 0.0f;    // 初始冲量(米)
  float sbPokeStrength = 9.0f;      // 戳刺力度(m)
  float sbDragInfluence = 0.4f;     // 拖拽惯性(m/s²)
  float sbNestingMassMult = 3.0f;   // 嵌套曲线质量倍率
  float sbMaxStretch = 1.16f;       // 最大拉伸倍率
  int sbIterations = 4;             // PBD距离约束迭代
  int sbCollisionIterations = 3;    // 碰撞迭代次数

  // 全图布料
  int sbClothMeshDivisions = 64;      // 全图布料物理网格细分数
  float sbClothMass = 10.0f;           // 全图布料总质量(kg)
  float sbClothDamping = 500.0f;       // 全图布料阻尼比zeta(无量纲, 0=无阻尼/永振荡, 1000=临界阻尼)
  float sbClothSpringK = 15.0f;      // 全图布料弹簧刚度(N/m)
  float sbClothStiffness = 0.95f;     // 全图布料PBD约束刚度(0~1)
  float sbClothDragInfluence = 3.0f;  // 全图布料拖拽惯性
  float sbClothInitialImpulse = 2.0f; // 全图布料初始冲量(米)
  float sbClothMaxStretch = 1.15f;    // 全图布料质点间最大拉伸倍率

  // 声浪 (AirWave) — 按图片持久化的声浪面板参数
  bool airwaveActive = false;      // true = 此图有per-image声浪参数覆盖
  float airwaveVolume = 1.0f;      // 声浪力度系数
  float airwaveDuration = 0.16f;   // 声浪持续时间(秒)
  float airwaveWavelength = 0.4f;  // 声浪波纹波长(米)
  float airwaveFrequency = 2.0f;   // 声浪波纹频率(Hz)
  float airwaveBeatMult = 50.0f;   // 律动倍率
  float airwaveBassMult = 100.0f;  // 重低音爆发力度倍率
  float airwaveIdleMult = 1.0f;    // 全图气动: 有线框/水波/粒子→0; 无→音乐1/非音乐0
  float airwaveDirection = 330.0f;  // 力度方向(事件力度): 0~360°(0=上,顺时针); -1=随机
  float airwaveAeroDirection = 300.0f; // 气动方向(全图气动): 0~360°; -1=随机
  bool airwaveSoundField = true;  // 声场模式开关

  // 设置 (图片参数面板“设置”类别) — 独立于物理/声浪覆盖,
  // 可单独存在(settingsActive)而不激活物理覆盖(active)
  bool settingsActive = false; // true = 此图有“设置”覆盖(阴影/背景音乐/隐藏/顶置)
  bool shadow = true;          // 阴影开关(settingsActive时覆盖全局shadowEnabled)
  std::string bgmPath;         // 背景音乐文件路径(空=无)
  int bgmVolume = 60;          // 背景音乐音量 0~100
  bool hidden = false;         // 本图显示时隐藏图片与阴影(持久化,
                               // settingsActive时切图后生效)
  bool topmost = false;        // 本图显示时窗口顶置(持久化,
                               // settingsActive时覆盖全局alwaysOnTop)

  // 本图效果开关覆盖 (#10838) — swActive时覆盖全局, 独立于settingsActive:
  // 全图动感(clothEnabled)/局部物理(sbEnabled)/声浪(airwaveEnabled)/
  // 声场(airwaveSoundField)。运行时写入g_config(有效值), 切图恢复全局。
  bool swActive = false;       // true = 此图有效果开关覆盖
  bool swCloth = true;         // 全图动感
  bool swSb = true;            // 局部物理
  bool swAirwave = true;       // 声浪
  bool swSoundField = true;    // 声场

  // 微风 (恒定风+间歇风叠加为微风; 除恒定风/风向/湍流外其余均只关联间歇风)
  float windIntervalMin = 0.0f;  // 间歇风: 随机间隔最小值(秒)
  float windIntervalMax = 0.1f;  // 间歇风: 随机间隔最大值(秒)
  float windForceMin = 0.1f;  // 间歇风: 随机力最小值(牛顿)
  float windForceMax = 0.3f;  // 间歇风: 随机力最大值(牛顿)
  float windDuration = 0.3f;     // 间歇风: 渐进渐消总时间(秒)
  float windDirection = 270.0f;  // 微风方向(恒定/间歇共用): 0~360°(0=上,90=右,顺时针); -1=随机
  float windWavelength = 0.4f;    // 间歇风: 波纹波长(米)
  float windFrequency = 0.8f;     // 间歇风: 波纹频率(Hz)
  float windConstant = FccConfig::kWindConstantDefault;  // 恒定风0~36米/秒: 稳定持续风力 (#2486;
                                                         // 预设源=config.h, #3027 默认1.5)
  float windStrength = FccConfig::kWindStrengthDefault;  // 间歇风0~36米/秒: 阵风档位(×力度min/max随机域)
                                                         // (#2486; 预设源=config.h, #3027 默认0.5)
  float windTurbulence = 0.2f;    // 全局湍流强度0~2 (粒子风场噪声调制的全局参数)

  /// 从 FccConfig 快照当前值
  void snapshotFromConfig(const struct FccConfig &cfg);
  /// 应用到 FccConfig
  void applyToConfig(struct FccConfig &cfg) const;
  /// 仅应用物理+微风字段（不含声浪）到 FccConfig
  void applyPhysicsToConfig(struct FccConfig &cfg) const;
  /// 仅应用声浪字段到 FccConfig
  void applyAirwaveToConfig(struct FccConfig &cfg) const;
  /// 仅应用效果开关字段(clothEnabled/sbEnabled/airwaveEnabled/
  /// airwaveSoundField)到 FccConfig (#10838)
  void applySwitchesToConfig(struct FccConfig &cfg) const;
  /// 用 src 的物理+微风字段覆盖本对象；本对象的声浪覆盖(airwaveActive及各
  /// 声浪字段)与设置覆盖(settingsActive/shadow/bgmPath/bgmVolume)保持不变。
  /// 用于"打开/重置物理参数窗口"时不破坏声浪面板/设置的 per-image 独立数据。
  /// 无覆盖时 idleMult 取运行时自动值(由调用方设置)。
  void adoptPhysicsFrom(const PhysicsParams &src);
  /// 序列化为 nlohmann::json 对象字符串
  std::string toJsonString() const;
  /// 从 JSON 对象解析
  bool parseFromJson(const std::string &jsonStr);
};

/// 获取全局物理参数默认值 (从首次启动时的g_config快照)
/// 用于"清除本图参数"/"重置为全局默认"时恢复g_config
const PhysicsParams &getGlobalPhysicsDefaults();

/// 获取系统物理参数可变引用 (设置窗口物理tab直接绑定编辑)。
/// 系统物理参数是独立数据本体，持久化到 安装目录/fcc.json；
/// 与全图物理参数(imagePhysics)完全独立，仅在使用时经 applySystemPhysicsToRuntime
/// 投影到 g_config 运行时值。
PhysicsParams &systemPhysics();

/// 将系统物理参数应用到 g_config 运行时值（仅物理+微风字段，不动声浪字段）。
/// 若当前图片有 per-image 物理覆盖(active)，则不覆盖运行时值（全图参数优先）。
/// 用户在设置窗口修改系统物理参数后调用。
void applySystemPhysicsToRuntime();

/// 更新全局物理参数默认值 (当用户在设置面板修改全局参数时调用)
/// 仅当当前图片无专有物理参数时才更新，避免覆盖
void updateGlobalPhysicsDefaults();

/// 当前图片有效阴影开关: 本图“设置”覆盖(settingsActive)优先,
/// 否则用全局 g_config.shadowEnabled。渲染/命中区域/插件查询统一走此入口。
bool imageShadowEnabled();

/// 当前图片有效顶置开关 — 本图“设置”覆盖(settingsActive)优先,
/// 否则用全局 g_config.alwaysOnTop。窗口z-order(applyAlwaysOnTop)与
/// 信息栏顶置显示/切换统一走此入口。(不改写 g_config.alwaysOnTop,
/// 避免per-image值污染全局持久化 — 同 imageShadowEnabled 原则)
bool imageAlwaysOnTop();

/// 按图片路径应用背景音乐播放 — 本图“设置”有bgm路径且文件存在则
/// 以设定音量循环播放(独立XAudio2通道, 不显示音乐面板), 否则停止。
/// 切图入口: showImage(媒体类型确定后)。音乐模式调用方不应触发播放。
void applyImageBgmPlayback(const std::string &imgPath);

// ============================================================================
// 本图效果开关路由 (#10838): 全图动感/局部物理/声浪/声场
// g_config 承载当前图运行时有效值(渲染/物理/声浪系统直读 g_config);
// 本图有效果开关覆盖(swActive)时写 per-image 数据并持久化到 .fcc.json,
// 否则写全局值本体(systemPhysics, fcc.json 持久化源)。调用点: 热键/
// 右键菜单/设置窗口/声浪面板(经插件config API)等一切开关切换入口。
// ============================================================================
void setRuntimeClothEnabled(bool v);      // 全图动感(g_config.clothEnabled)
void setRuntimeSbEnabled(bool v);         // 局部物理(g_config.sbEnabled)
void setRuntimeAirwaveEnabled(bool v);    // 声浪(g_config.airwaveEnabled)
void setRuntimeSoundFieldEnabled(bool v); // 声场(g_config.airwaveSoundField)

// ============================================================================
// OverlayState: 曲线框管理器 + 交互状态 + JSON持久化
// ============================================================================

struct OverlayState {
  // 按图片绝对路径索引的曲线集
  std::unordered_map<std::string, std::vector<BezierCurve>> imageCurves;

  // 按图片绝对路径索引的旋转角度（由 ViewerState 拥有，此处仅持有指针）
  std::unordered_map<std::string, int> *rotations = nullptr;

  // 按图片绝对路径索引的本图物理参数覆盖
  std::unordered_map<std::string, PhysicsParams> imagePhysics;

  // 音乐文件路径 → 封面标签（记住用户最后查看的封面）
  std::unordered_map<std::string, std::string> musicCoverLabels;

  // 媒体文件路径 → VR立体模式（0=关 1=SBS平面 2=TB平面 3/4=鱼眼180 5/6=全景360）
  // 持久化到 .fcc_cache/<文件名>.fcc.json 的 "vr_stereo_mode" 字段(每视频独立)
  std::unordered_map<std::string, int> imageVrModes;

  // 媒体文件路径 → 左右翻转（图片/动画/视频显示级镜像, 持久化到
  // .fcc_cache/<文件名>.fcc.json 的 "flipH" 字段; false 时无条目保持JSON干净）
  std::unordered_map<std::string, bool> imageFlipH;

  // 媒体文件路径 → 粒子设置列表（支持同时显示多种粒子效果）
  // 粒子GL专用线程会读本表(updateAndRender→rebuildAll/
  // syncAllEmitterTransforms等), 主线程load/clear/面板会写 → 全局递归互斥
  // g_imgPartMtx 保护(worker读点+主写点; 主线程只读无需加锁)
  std::unordered_map<std::string, std::vector<particles::ParticleSettings>> imageParticles;

  // 媒体文件路径 → 天气系统参数 (JSON串, weather_system 解析;
  // "weather" JSON节持久化 — 动态天空/体积云/海洋 per-image 配置)。
  // 仅主线程读写 (面板/frameUpdate/load), 无需互斥。
  std::unordered_map<std::string, std::string> imageWeather;

  // 媒体文件路径 → 水波(涟漪)参数 (#10321风主二令: 水波脱离特效编辑
  // 粒子列表, 参照天气系统模式 — 独立"ripple" JSON节持久化, 不再以槽位
  // 驻留imageParticles; 旧档particles数组内水波槽由loadFromJson迁移剥离)。
  // 主线程写(ensure/水面分区滑条/切图load), 粒子GL线程读
  // (鱼群风向源) → g_imgPartMtx保护(同imageParticles)。
  std::unordered_map<std::string, particles::ParticleSettings> imageRipple;

  // 当前图片路径
  std::string currentImage;

  // 可见性
  bool visible = false;

  // 绘制状态（右键拖拽手绘）
  bool isDrawing = false;
  std::vector<ImVec2> drawPoints; // 拖拽期间的屏幕坐标
  ImVec2 drawStartPoint;          // 绘制起始点(屏幕坐标)
  bool drawRectMode = false;      // 矩形线框绘制模式(实时显示矩形)
  // (#2820/#13997) 非闭合绘制模式(按住Alt画线): 首尾不自动连接
  bool drawOpenMode = false;

  // 控制点拖拽状态（左键拖拽锚点）
  bool isDraggingPoint = false;
  int dragCurveIdx = -1;
  int dragAnchorIdx = -1;

  // (#3489) 长按整体拖动整条曲线(替代旧Alt+拖拽)
  bool isDraggingCurve = false;
  ImVec2 dragCurveLastNorm; // 上一次归一化鼠标位置，用于增量计算
  // (#16998) 锚点长按判定进度0~1: input_handler按长按判定阈值时间维护
  // (渐变); 到阈值切换整体拖动时置1, 超上限/移动取消/抬起恢复清0。
  // 渲染据此: 判定期间当前控制点填充色渐变橙, 整体拖动当前线框全部
  // 控制点填充橙
  float anchorLongPressProgress = 0.0f;

  // 悬停的控制点（视觉反馈）
  int hoverCurveIdx = -1;
  int hoverAnchorIdx = -1;

  // (#2855) 拖拽合并悬停反馈状态: input_handler 在控制点拖拽期间维护
  // (吸附目标锚点+停留进度), drawOverlay 据此高亮目标锚点并绘制进度环;
  // resetInteraction 复位
  int mergeHoverCurveIdx = -1;
  int mergeHoverAnchorIdx = -1;
  float mergeHoldProgress = 0.0f; // 0~1, 达1即触发合并

  // 天际线(浅蓝横线)交互状态 (#2131): 绘制在 drawOverlay,
  // 命中/拖动在 input_handler — 拖动同步到 weather 天际线参数
  bool skyLineHover = false;
  bool skyLineDragging = false;

  // --- Undo/Redo (Memento 模式) ---
  // 混合撤销/重做: 快照=持久化数据(曲线+粒子配置列表)统一时间线 —
  // 线框编辑与粒子编辑共用一条历史, Ctrl+Z按时间顺序依次回退两类编辑;
  // hasParticles=false 为旧版条目(仅曲线, 反序列化旧档), undo/redo跳过粒子恢复
  struct OverlaySnapshot {
    std::vector<BezierCurve> curves;
    std::vector<particles::ParticleSettings> particles;
    bool hasParticles = false;
  };
  // 记录当前图片的快照历史，切换图片时load()重建(懒加载自.fcc.history.json)
  std::vector<OverlaySnapshot> undoStack;
  std::vector<OverlaySnapshot> redoStack;
  static const size_t MAX_UNDO = 50;
  // history 持久化的 undo/redo 条数上限: 写出与载入双向截断, 只保留最近
  // 条目(与栈 erase(begin) 截断语义一致)。旧档/图片元数据迁移可能携带超量
  // 历史, 防止 history 文件无限膨胀。常规会话栈≤MAX_UNDO, 不受影响。
  static const size_t MAX_PERSIST_UNDO = 200;

  // --- (#2558) undo/redo 独立持久化 (.fcc.history.json) ---
  // .fcc.json 不再携带 undo/redo(大体积拖慢出图解析), 历史单独存
  // {dir}/.fcc_cache/{fname}.fcc.history.json, 仅在首次用到时加载、
  // 栈变化(historyDirty)时随 save 落盘 — 出图路径零接触。
  bool historyPending = false;       // true=栈尚未从磁盘恢复(懒加载待触发)
  mutable bool historyDirty = false; // true=栈变化未落盘(saveToJson时写history)

  // --- 粒子编辑撤销观察基准 ---
  // 最近一次入栈(或确认)的 imageParticles[currentImage] 快照 — 每帧行末
  // observeParticlesForUndo() 与实时值比对, 差异即把"变化前状态"入栈。
  // 面板成员变量未提交(auto-save写回imageParticles之前)的修改不入历史。
  std::vector<particles::ParticleSettings> undoObservedParticles;
  std::string undoObservedImage; // 观察基准对应的图片路径
  bool undoObservedValid = false;
  // 撤销/重做恢复粒子后的发射器/面板重建回调 (particle_ui设置; 主线程调用)
  std::function<void()> onParticlesRestored;
  // 连续编辑防抖(滑条拖动每帧都变): 0.8s突发窗口内的变化并入同一条目,
  // 撤销一次=回退整段连续拖动; 切图/线框入栈时复位
  double undoParticlesLastChange = 0.0; // 最近一次粒子持久化变化时刻(steady秒)
  bool undoParticlesLastPush = false;   // undo栈顶是否为observe推送的粒子条目

  // --- 剪贴板 (跨图片复制/粘贴) ---
  std::vector<BezierCurve> clipboard;

  // --- 编辑器模式: 曲线数据分离 ---
  // 当编辑器激活时, 指向编辑器自有的曲线集 (独立于imageCurves)
  // nullptr = 使用正常的 imageCurves (默认模式)
  std::vector<BezierCurve> *activeCurveOverride = nullptr;

  // --- API ---

  std::vector<BezierCurve> &currentCurves() {
    if (activeCurveOverride) return *activeCurveOverride;
    return imageCurves[currentImage];
  }
  const std::vector<BezierCurve> &currentCurves() const {
    if (activeCurveOverride) return *activeCurveOverride;
    static const std::vector<BezierCurve> empty;
    auto it = imageCurves.find(currentImage);
    return it != imageCurves.end() ? it->second : empty;
  }

  void setCurrentImage(const std::string &path);
  // 右键手绘曲线拟合入库。
  // normalizedPoints: 旋转校正后的图像归一化坐标轨迹(闭合);
  // numAnchors: 简单曲线(拐点≤3)的锚点数(原逻辑);
  // dispW/dispH: 当前图片显示尺寸(像素, 用于归一化⇄像素空间换算; ≤0时退回原逻辑);
  // precisionPx: 复杂曲线精确拟合的渲染偏差目标(像素) — 编辑器=曲线精度滑条,
  //   非编辑器=2px 默认。
  // 复杂曲线(曲率拐点>kFreehandInflectionComplex): 不限制控制点数量(硬上限
  // kWireframeMaxAnchors), 基于精确匹配且控制点最少(无冗余)原则生成贝塞尔曲线。
  bool addCurveFromFreehand(const std::vector<ImVec2> &normalizedPoints,
                            int numAnchors, float dispW = -1.0f,
                            float dispH = -1.0f,
                            float precisionPx = kFreehandPrecisionDefault,
                            bool open = false);
  // (#2895/#14683) 已成形锚点入库(圆/椭圆识别与手绘拟合共用出口):
  // anchors=归一化坐标, open=非闭合; 锚点不足(闭合<3/开放<2)返回false
  bool addCurveFromAnchors(std::vector<ImVec2> &&anchors, bool open = false);
  void deleteCurrentCurves();
  void deleteCurve(int curveIdx);
  // 删除指定曲线上的控制点(anchorIdx)。(#2874) 有效曲线口径: 开曲线≥2
  // 锚点, 闭合≥3 — 3锚点闭合线框删1点转为2锚点非闭合线段(不再整条删除);
  // 2锚点开曲线删1点仅剩1点无效 → 整条删除
  bool deleteControlPoint(int curveIdx, int anchorIdx);
  // 复制指定曲线上的控制点(anchorIdx)，在其后方插入
  bool duplicateControlPoint(int curveIdx, int anchorIdx);
  // (#2853) 截断线框: 在控制点(anchorIdx)处截断 — 复制该点为首尾端点
  // (互不连接): 闭合线框→非闭合曲线(open, 锚点环以截断点重排+尾部复制);
  // 非闭合曲线→两段(第二段紧随其后, 属性整体继承)。
  // 编辑器模式请走 editor::editorSeverCurveAtAnchor(层=权威直接改层,
  // 保留矢量样式与图层归属)。返回: 2=已拆两段 1=已截断为非闭合
  // 0=拒绝(非闭合曲线端点/锚点不足)
  int severCurveAtAnchor(int curveIdx, int anchorIdx);
  // (#2855) 合并控制点: src(srcCurve/srcAnchor=拖动锚点)吸附到 dst
  // (dstCurve/dstAnchor=停留目标)停留kCtrlPtMergeHoldSec秒自动触发。
  // src/dst 同曲线=自合并; 两开曲线端点相吸→拼为一条(参数用前者);
  // 两闭线框任意点相吸→figure-8单条(合并点处两份同位控制点=新点最少)。
  // 返回: 1=两曲线并一 2=两线框并一 3=自合并 4=自合并退化整条删除
  // (2锚点开曲线) 0=拒绝(开闭混合/端点非首尾/参数非法)。
  // 不 pushUndo: 拖拽路径由按下沿快照覆盖(拖动+合并=单步撤销,与纯拖拽
  // 一致); RPC 离散入口由调用方显式 pushUndo 后调用。
  int mergeControlPoints(int srcCurve, int srcAnchor, int dstCurve,
                         int dstAnchor);
  void toggleVisible() { visible = !visible; }

  // Undo/Redo
  void pushUndo(); // 修改前快照当前曲线状态 (含最新已观察粒子状态, 混合历史)
  // 弹出栈顶undo快照(不恢复) — 用于"取消"类操作撤销本窗口刚push的undo条目
  // (编辑器模式/栈空返回false)
  bool popUndo();
  bool undo();
  bool redo();
  void clearUndoRedo() {
    undoStack.clear();
    redoStack.clear();
    historyDirty = true; // (#2558) 栈清空 → save时删除history文件
  }

  // --- 粒子编辑撤销支持 ---
  // 帧行末调用(主线程): imageParticles[currentImage] 与观察基准不一致时,
  // 把变化前状态作为混合快照入栈(粒子编辑自动进入与线框共用的时间线)。
  // 切换图片/首次调用时仅重建观察基准(不入栈)。
  void observeParticlesForUndo();
  // 把观察基准同步为当前imageParticles[currentImage] (不入栈; 切图/惰性初始化用)
  void syncUndoObservedParticles();
  // undo/redo恢复粒子: 写回imageParticles+更新观察基准+触发发射器重建回调
  void restoreParticlesForUndo(
      const std::vector<particles::ParticleSettings> &ps);

  // 复制/粘贴/剪切
  void copyCurves(); // 复制悬停曲线（无悬停则复制全部）到剪贴板
  bool
  pasteCurves(const ImVec2 &mouseNorm); // 粘贴剪贴板曲线，中心偏移到鼠标位置
  void cutCurves();                     // 剪切悬停曲线（无悬停则剪切全部）
  void load(const std::string &imagePath);
  void save(const std::string &imagePath) const;
  // 将当前图片的 curves/physics/rotation 写入图片文件元数据
  // (.fcc→容器内部条目; jpg/png→内嵌元数据段)
  // 返回 true=成功, false=格式不支持或写入失败
  bool saveToMetadata(const std::string &imagePath) const;
  // 内部方法: 普通图片 → .fcc_cache/<filename>.fcc.json sidecar;
  // .fcc工程 → (#3036)容器内部条目".fcc.json"(图片参数/线框/粒子特效等),
  // 历史随 historyDirty 写".fcc.history.json"条目
  void saveToJson(const std::string &imagePath) const;
  // (#3036) .fcc工程持久化: 元数据→容器".fcc.json"条目(+历史条目按需)。
  // 返回写入是否成功(save()尽力写忽略; saveToMetadata透传)
  bool saveToJsonFccContainer(const std::string &imagePath) const;
  void loadFromJson(const std::string &imagePath);
  // (#2345) 全目录扫描异步化: 主线程每帧泵, 应用后台线程解析好的sidecar条目
  // (maps仍主线程独占=零竞态; 当前显示图数据在load()内同步, 其余图后到即落地)
  void pumpSidecarAsync();
  // (#2558) 懒加载: historyPending 时从 .fcc.history.json 恢复 undoStack/
  // redoStack(无则回退旧.fcc.json内嵌undo/redo并迁移落盘)。栈首次被使用
  // (undo/redo/pushUndo/observe入栈)前调用, 出图路径不触发。
  void ensureHistoryLoaded();
  // (#2558) 持久化 undo/redo 到 .fcc_cache/<filename>.fcc.history.json;
  // 栈全空时删除该文件。仅 historyDirty 时由 saveToJson 调用。
  void saveHistoryJson(const std::string &imagePath) const;
  // (#2558) 从 .fcc.history.json 加载 undo/redo (缺文件回退旧 .fcc.json
  // 的 undo/redo 节点并迁移)。供 ensureHistoryLoaded 使用
  void loadUndoRedoFromJson(const std::string &imagePath);
  // 解析单个图片的 JSON 对象 (供 loadFromJson 共用)
  void parseImageJsonEntry(const std::string &dir, const std::string &imagePath,
                           const std::string &fname, const nlohmann::json &imgObj);

  // VR立体模式 per-video 存取（持久化 .fcc_cache/<名>.fcc.json）
  // 路径统一规范化(\→/) — imageVrModes 的 key 来自 loadFromJson 的
  // fullImgPath(dir+"/"+fname, 正斜杠), 调用方传入的路径可能是原始反斜杠格式。
  // vrStereoModeFor: 无记录返回 0（原生播放）
  int vrStereoModeFor(const std::string &path) const {
    std::string p = path;
    for (auto &c : p)
      if (c == '\\')
        c = '/';
    auto it = imageVrModes.find(p);
    return it != imageVrModes.end() ? it->second : 0;
  }
  // setVrStereoModeFor: 写内存映射; mode=0 时擦除条目(保持JSON干净)。
  // 调用方负责随后 saveToJson(path) 落盘。
  void setVrStereoModeFor(const std::string &path, int mode) {
    std::string p = path;
    for (auto &c : p)
      if (c == '\\')
        c = '/';
    if (mode == 0)
      imageVrModes.erase(p);
    else
      imageVrModes[p] = mode;
  }

  // 左右翻转 per-image 存取（持久化 .fcc_cache/<名>.fcc.json "flipH"）。
  // 路径统一规范化(\→/) — imageFlipH 的 key 来自 loadFromJson 的
  // fullImgPath(正斜杠), 调用方传入的路径可能是原始反斜杠格式。
  bool flipHFor(const std::string &path) const {
    std::string p = path;
    for (auto &c : p)
      if (c == '\\')
        c = '/';
    auto it = imageFlipH.find(p);
    return it != imageFlipH.end() && it->second;
  }
  // setFlipHFor: 写内存映射; flip=false 时擦除条目(保持JSON干净)。
  // 调用方负责随后 save(path) 落盘。
  void setFlipHFor(const std::string &path, bool flip) {
    std::string p = path;
    for (auto &c : p)
      if (c == '\\')
        c = '/';
    if (flip)
      imageFlipH[p] = true;
    else
      imageFlipH.erase(p);
  }

  void resetInteraction() {
    isDrawing = false;
    drawPoints.clear();
    drawRectMode = false;
    drawOpenMode = false;   // (#2820) 非闭合绘制状态复位
    isDraggingPoint = false;
    isDraggingCurve = false;
    dragCurveIdx = -1;
    dragAnchorIdx = -1;
    hoverCurveIdx = -1;
    hoverAnchorIdx = -1;
    mergeHoverCurveIdx = -1;   // (#2855) 拖拽合并悬停反馈复位
    mergeHoverAnchorIdx = -1;
    mergeHoldProgress = 0.0f;
    skyLineHover = false;
    skyLineDragging = false;
  }
};

// --- 系统剪贴板互通 (跨fcc进程线框复制/粘贴) ---
// 序列化线框(含全部属性: anchors/isRect/inverted/objectKind/physics)写系统剪贴板
bool curvesWriteSystemClipboard(const std::vector<BezierCurve> &curves);
// 系统剪贴板是否存在线框格式 (菜单可用性判断)
bool curvesInSystemClipboard();
// 系统剪贴板有本进程写入后被外部更新的线框 → 导入替换out; 返回true=已导入
bool curvesImportFromSystemClipboard(std::vector<BezierCurve> &out);

extern OverlayState g_overlay;
// imageParticles读写互斥(见OverlayState::imageParticles注释)
extern std::recursive_mutex g_imgPartMtx;

// (#2345) sidecar .fcc.json 解析缓存失效: 跨TU写入方(photo_editor等)落盘后调用,
// 保证 curve 侧下次读到最新数据(不依赖mtime精度)。curve.cpp内写入方已自动同步。
void overlayInvalidateSidecarCache(const std::string &path);

// ============================================================================
// 坐标转换
// ============================================================================

// flipH: true=最终屏幕坐标绕图像中心水平镜像(与渲染完成的FB翻转
// dx11FlipFrameH 同轴同序 — 曲线/交互贴合翻转显示的内容)。
ImVec2 normalizedToScreen(const ImVec2 &npos, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg,
                          bool flipH = false);

ImVec2 screenToNormalized(const ImVec2 &spos, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg,
                          bool flipH = false);

// 天际线屏幕线段 (#2131): 有天空线框时返回 true 并输出线段两端点
// (图片u向 0→1, 旋转/翻转正确), v=weather 天际线平滑生效值(图片v)
// (#10446: 无天空线框不显示 — 仅水面线框存在时也不显示)
bool skyLineSegmentScreen(ImVec2 &a, ImVec2 &b, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg,
                          bool flipH = false);

// ============================================================================
// 曲线拟合/生成
// ============================================================================

std::vector<ImVec2> fitAnchors(const std::vector<ImVec2> &path, int numAnchors);

// (#2830) 自由手绘点序列→贝塞尔锚点(纯拟合, 画线框/矢量图画笔共用口径):
// open=true→开放路径RDP拟合(首尾精确保留); 闭合复杂曲线(拐点>3)精确拟合;
// 简单曲线numAnchors均匀采样。参数语义同addCurveFromFreehand(见类内注释)
std::vector<ImVec2> fitFreehandCurveAnchors(
    const std::vector<ImVec2> &normalizedPoints, int numAnchors, float dispW,
    float dispH, float precisionPx, bool open);

// (#2895/#14683风主令) 手绘线框成形统一口径(overlay画线框/矢量图右键笔画共用):
// 最小直径过滤(g_config.sbRmbDraw*) → 快速弧圆/椭圆识别 → 闭合或开放拟合。
// screenPoints与dispW/dispH同度量空间(屏幕像素: 编辑器笔画也映射到屏幕像素,
// 使阈值/容差与画线框一致), normPoints=归一化;
// toNorm=圆/椭圆生成点(度量空间)→归一化换算(overlay含旋转/镜像)。
// kind=0未成形(低于最小直径或拟合锚点不足)/1圆/2椭圆/3曲线; anchors=归一化坐标。
struct WireframeFit {
  enum Kind { None = 0, Circle = 1, Ellipse = 2, Curve = 3 };
  std::vector<ImVec2> anchors;
  int kind = None;
};
WireframeFit fitWireframeFromFreehand(const std::vector<ImVec2> &screenPoints,
                                      const std::vector<ImVec2> &normPoints,
                                      double durationSec, int numAnchors,
                                      int freehandAnchors, float dispW, float dispH,
                                      float precisionPx, bool open,
                                      const std::function<ImVec2(const ImVec2 &)> &toNorm);

// 手绘路径曲率拐点计数 — 闭环路径上的凹凸翻转点数。
// pathPx 为图像像素空间坐标(等距度量, 非等比缩放安全)。先 64 点闭环弧长
// 均匀重采样消除鼠标抖动/采样不均, 再计算逐点有符号转角(atan2叉积),
// 低于1.5°的平直段视为0(噪声门限), 统计剩余角度序列的符号翻转次数。
int curveInflectionCount(const std::vector<ImVec2> &pathPx);

// Ramer-Douglas-Peucker 简化 (开放路径)
// keep标记保留点; 点数<3返回false
bool curveRdpSimplify(const std::vector<ImVec2> &pts, float epsilon,
                      std::vector<bool> &keep);

// CR拐角结构化 — 精确匹配下控制点最少。
// 转角≥cornerDeg且两邻边≥minEdge的拐角替换为[入点,角,角,出点]4锚结构(同
// rectCornerBezierAnchors规则, 入/出点距角=0.25×较短邻边): centripetal CR下
// 入段切线精确沿入边、出段沿出边 → 直边/拐角零偏差。平缓点原样保留。
// 直边0中间点(CR共线4点严格保直) — 直线/简单弧段上不堆冗余控制点
// (每直边≤2结构点, 简单弧段≤4点)。
// cornerDeg=60°: 只结构化真尖角(矩形90°✓); 自然轮廓噪声级转角(<60°)保留单点
// 避免4×膨胀。minEdge=6px: 毛刺小特征不结构化。
// minRounding>0(建议=RDP容差): 偏差驱动 — 不结构化时CR圆角偏差
// min边/4×sin(转角/2) ≤ minRounding 的角保留单锚(自然轮廓小弯圆角在
// 容差内, 免C×2字面重复控制点); 矩形级真直角偏差数十px仍精确结构化。
std::vector<ImVec2>
crCornerStructureAnchors(const std::vector<ImVec2> &anchors,
                         float cornerDeg = 60.0f, float minEdge = 6.0f,
                         int maxExpand = -1, float minRounding = 0.0f,
                         bool open = false);

// pair<float,float> 坐标版(编辑器魔术棒像素坐标容器): 逐点转换→结构化→转回
inline std::vector<std::pair<float, float>>
crCornerStructureAnchorsP(const std::vector<std::pair<float, float>> &pts,
                          float cornerDeg = 60.0f, float minEdge = 6.0f,
                          float minRounding = 0.0f) {
  std::vector<ImVec2> v;
  v.reserve(pts.size());
  for (const auto &p : pts)
    v.push_back({p.first, p.second});
  v = crCornerStructureAnchors(v, cornerDeg, minEdge, -1, minRounding);
  std::vector<std::pair<float, float>> out;
  out.reserve(v.size());
  for (const auto &p : v)
    out.emplace_back(p.x, p.y);
  return out;
}

// 单个线框控制点数量硬上限 — 自动匹配线框/编辑模式魔术棒
// 生成的单条曲线锚点数不得超过此值
constexpr size_t kWireframeMaxAnchors = 256;


// 复杂手绘曲线精确拟合 — 精确匹配且控制点最少(无冗余)。
// pathPx: 图像像素空间闭合轨迹; epsPx: RDP弦高容差(像素, 建议传
// 2×渲染偏差目标 — CR插值偏差≈相邻锚点弦高的1/4, 2×预算保证渲染偏差达标);
// maxAnchors: 锚点硬上限(超限时 eps 逐级×1.35 重简化直至达标, 精度让位)。
// 管线(与 curveAutoFitContour 同源): 包围盒4极值点最远点对分割
// 双段 → RDP(最少特征点) → 闭合锚点环合并 → <1px 相邻去重 →
// crCornerStructureAnchors 尖角4锚精确结构(贝塞尔特性: centripetal CR 下
// 直边零偏差+尖角零偏差)。锚点<3 时返回空。
std::vector<ImVec2>
fitFreehandAnchorsPrecise(const std::vector<ImVec2> &pathPx, float epsPx,
                          int maxAnchors = (int)kWireframeMaxAnchors,
                          bool structureCorners = true);

// 非闭合曲线(Alt画线)开放路径精确拟合 (#2820/#14009-7)。
// pathPx: 图像像素空间开放轨迹; RDP直接简化开放折线 — 首/尾锚点必然保留
// (首=鼠标按下点, 尾=鼠标抬起点, 由调用方传入精确端点); 内部相邻<1px去重,
// eps×1.35预算升压, CR尖角4锚结构化(open语义: 首尾锚点不参与)。
// 锚点<2 时返回空。
std::vector<ImVec2>
fitOpenPathAnchorsPrecise(const std::vector<ImVec2> &pathPx, float epsPx,
                          int maxAnchors = (int)kWireframeMaxAnchors);

// 自动匹配轮廓 — 拟合参数 (右键菜单调节窗口动态微调)
// 语义参照图片编辑模式"魔术棒": 线框N点并发容差生长 → 匹配环边界
struct ContourFitParams {
  float tolerance = 32.0f;  // 容差 0~255 (与种子颜色的YCbCr通道差平方和阈值)
  float feather = 30.0f;    // 羽化半径px 0~50 (mask边缘高斯软化, 越大轮廓越平滑)
  float precision = 2.0f;   // 粒度 0.1~3.0 (轮廓简化容差px, 越小控制点越多越贴细节;
                            //       亦决定魔术棒种子数 N=clamp(64/粒度, 8, 128))
  int mode = 1;             // 边界模式: 1=外扩(N点匹配环的外侧边界, 线框画在
                            //       目标内部/边框上时吸到外缘); 0=收缩(环的
                            //       内侧边界, 线框画在背景上时收紧到目标轮廓)
  // HSV 多维判据权重: 各维度差异归一化后加权计入颜色距离
  // (0=不启用, 全0时与纯YCbCr判据行为完全一致; 低饱和度区域Cb/Cr抖动大而
  //  色相环距离稳定 — 色相权重对症亮度相近但颜色不同的弱对比边界)
  float hueWeight = 0.0f;   // 色相权重 0~1 (色相环差异, 圆形度量)
  float satWeight = 0.0f;   // 饱和度权重 0~1
  float valWeight = 0.0f;   // 明度权重 0~1 (HSV明度=通道最大值, 与YCbCr亮度互补)
  // #2272 语义识别 (纯GPU): 0=魔术棒容差模式; 否则=物体属性ObjectKind
  // (水面Water=1/天空Sky=2/人脸Face=6/树林Forest=7/草地Grass=8) —
  // GPU逐像素类别打分(lightcraft天空启发式+经典肤色/植被/水面色域),
  // 生长判据改为 分数≥阈值(容差滑条=识别严格度)。仅这5种属性线框支持。
  int semantic = 0;
  bool operator==(const ContourFitParams &o) const {
    return tolerance == o.tolerance && feather == o.feather &&
           precision == o.precision && mode == o.mode &&
           hueWeight == o.hueWeight && satWeight == o.satWeight &&
           valWeight == o.valWeight && semantic == o.semantic;
  }
};


// 自动匹配轮廓 — 魔术棒式轮廓匹配 (纯GPU: D3D11 Compute多点并发)
// inCurve锚点为归一化坐标; rgba为W×H×4像素缓冲(RGBA8)
// 成功时outCurve=继承属性+新锚点集(矩形→曲线isRect=false); 失败返回false不改outCurve
// 算法: 线框弧长均匀取N点(8~128,与粒度成反比)作魔术棒种子 → GPU标签传播
//   (全部种子并发容差生长) → 匹配并集=环绕线框的环 → 外扩=环外侧边界 /
//   收缩=环内侧边界 → Moore闭环 → 平滑 → RDP简化(粒度) → 尖角结构化
// snapRatio(可选)=线框弧长采样点落入结果环内的比例输出 (0~1)
bool curveAutoFitContour(const BezierCurve &inCurve, BezierCurve &outCurve,
                         const uint8_t *rgba, int W, int H,
                         const ContourFitParams &params = ContourFitParams(),
                         float *snapRatio = nullptr);

std::vector<ImVec2> circleAnchors(const ImVec2 &p0, const ImVec2 &p1,
                                  int numAnchors, float dispW, float dispH);

// ============================================================================
// 线框合并/去重 — 基于 Clipper2 多边形布尔运算(精确匹配范围)
// 曲线经 Catmull-Rom 采样(24段/弧, 与渲染一致)成闭合多边形后参与布尔运算,
// 结果外轮廓经 RDP 闭合简化+直边细分重建锚点环("自动删除/生成控制点")
// ============================================================================

// 线框合并: 将 curves[idx] 同类型(objectKind与inverted均相同)且重叠的线框
// 并集(union)为单条曲线, 属性(inverted/physics/objectKind)继承curves[idx];
// 并集恰为轴对齐矩形时生成isRect矩形线框
// allowed(#2778,可选): 曲线参与掩码(nullptr=全部参与)。非空时仅掩码非0的
// 曲线参与合并; 目标idx自身不在掩码内返回-2(调用方提示) — 图片编辑模式
// 限定"已选中且未锁定的线框图层"作用域
// 返回被合并吸收的线框数(0=无重叠未变); idx无效或锚点<3返回-1
int curveMergeOverlapping(std::vector<BezierCurve> &curves, int idx,
                          const std::vector<uint8_t> *allowed = nullptr);

// 线框去重: 从其余每条线框中裁掉与 curves[idx] 重叠的部分(difference),
// curves[idx]自身不变; 完全被覆盖的线框删除, 差集分裂为多个连通区域时
// 生成多条线框(继承原属性) — "必要时自动添加控制点"
// allowed(#2778,可选): 参与掩码语义同curveMergeOverlapping(仅掩码非0的
// 曲线会被裁剪; 目标idx不在掩码内返回-2)
// 返回受影响(裁剪/删除)的线框数(0=无重叠未变); idx无效或锚点<3返回-1
int curveDedupOverlapping(std::vector<BezierCurve> &curves, int idx,
                          const std::vector<uint8_t> *allowed = nullptr);

bool isApproximatelyLinear(const std::vector<ImVec2> &path,
                           float aspectThreshold, ImVec2 &outStart,
                           ImVec2 &outEnd);

// 右键绘制弧线分析函数 (屏幕坐标输入)
// 计算点集在屏幕坐标下的边界框最大尺寸(像素), 用于最小直径过滤
float computeScreenBBoxMaxDim(const std::vector<ImVec2> &screenPoints);

// 开放路径平滑: 弧长均匀重采样 + 开放Catmull-Rom插值
// 用于消除鼠标抖动, 生成平滑路径供弧线分析使用
std::vector<ImVec2> smoothOpenPath(const std::vector<ImVec2> &points,
                                   int numAnchors, int segmentsPerArc);

// 计算点集的累计转角(度), 用于判断掉头
// 先用Catmull-Rom拟合平滑路径, 再在平滑路径上计算转角
float computeTotalSweepAngleDeg(const std::vector<ImVec2> &screenPoints);

// 计算弧线的弦高比: 弦长 / 最大弦高(点到弦的最大垂直距离)
// 输入为屏幕坐标点集; 弦=起点到终点连线
// 返回 ratio: chordLen / maxSagitta; maxSagitta过小时返回FLT_MAX
struct ChordSagitta {
  ImVec2 chordStart;
  ImVec2 chordEnd;
  float chordLen;     // 屏幕像素
  float maxSagitta;   // 最大弦高(屏幕像素)
  float ratio;        // chordLen / maxSagitta (越大越扁=圆形, 越小越弯=椭圆)
  ImVec2 sagittaPoint; // 最远点到弦上的投影点
};
ChordSagitta computeChordSagitta(const std::vector<ImVec2> &screenPoints);

// 由弦(直径)生成圆形锚点(归一化坐标)
// chordMid + radius=chordLen/2, 使用numAnchors个等分锚点
std::vector<ImVec2>
circleAnchorsFromChord(const ImVec2 &chordStart, const ImVec2 &chordEnd,
                       int numAnchors, float dispW, float dispH);

// 由弧线(椭圆半周)拟合完整椭圆并生成锚点(归一化坐标)
// 使用弧线点集的包围椭圆(PCA主轴方向)拟合椭圆参数, 取镜像补全
std::vector<ImVec2>
ellipseAnchorsFromArc(const std::vector<ImVec2> &screenPoints,
                      const std::vector<ImVec2> &normPoints,
                      int numAnchors, float dispW, float dispH);

// ============================================================================
// Catmull-Rom 样条
// ============================================================================

ImVec2 catmullRom(const ImVec2 &p0, const ImVec2 &p1, const ImVec2 &p2,
                  const ImVec2 &p3, float t);

std::vector<ImVec2> sampleClosedCurve(const std::vector<ImVec2> &anchors,
                                      int segmentsPerArc, bool isRect = false);

// (#2820/#13997) 非闭合曲线采样: Catmull-Rom 端点钳制(p0/p3不外环绕), 首尾不连接
std::vector<ImVec2> sampleOpenCurve(const std::vector<ImVec2> &anchors,
                                    int segmentsPerArc, bool isRect = false);

// ============================================================================
// 渲染
// ============================================================================

void drawOverlay(ImDrawList *dl, float centerX, float centerY, float dispW,
                 float dispH, float rotationDeg, float mouseX, float mouseY,
                 float grabRadius, bool flipH = false);

// (#14837/#2963) 反色混合回调: 经 dl->AddCallback 挂载, 白色图元渲染为
// result=src*(1-dst)=1-dst(经典XOR反色), Off 复原后端标准alpha混合。
// 非矢量图线框/画线预览(#14837)与编辑器画笔十字光标(#2963)共用。
// 关闭本批图元线AA得到精确1px硬边(反色混合下AA渐隐区恒全强)。
void invertBlendOnCb(const ImDrawList *dl, const ImDrawCmd *cmd);
void invertBlendOffCb(const ImDrawList *dl, const ImDrawCmd *cmd);

// (#2838) 线框控制点 hover 提示: 悬停控制点时经统一 uiTip 显示操作指引
// (取代旧版进入控制点时的 toast 弹出)。状态驱动 — hover 状态由
// input_handler 扫描维护; #2876 起 uiTip 走 toast 面板(位置固定可拖动,
// 悬停期间持续显示, 离开后按「弹出提示时长」消退)。
void drawCurveAnchorHoverTip();

bool findNearestAnchor(float mouseX, float mouseY, float centerX, float centerY,
                       float dispW, float dispH, float rotationDeg,
                       float grabRadius, int &outCurveIdx, int &outAnchorIdx,
                       bool flipH = false);

// ============================================================================
// (#2855) 控制点合并 — 几何核心(纯函数, viewer/编辑器两路共用)
// 规则: 孤立控制点删除 / 两控制点之间至多一条线 / 单控制点至多连2条线
// (超出的线分配同位新控制点) / 新控制点数最少
// ============================================================================

// 拖拽锚点吸附到目标后触发合并的停留时长(秒)
constexpr double kCtrlPtMergeHoldSec = 1.0;

// (#2855) 自合并几何结果(归一化锚点)
struct CtrlPtMergeGeom {
  std::vector<ImVec2> main; // 结果1: 替换源曲线槽位
  bool mainOpen = false;
  bool hasSecond = false; // 结果2: 紧随源槽位之后插入
  std::vector<ImVec2> second;
  bool secondOpen = false;
  bool removeSrc = false; // 退化: 源曲线整条删除(2锚点开曲线)
};

// (#2855) 自合并几何: 曲线 c 的控制点 srcIdx 拖到自身 dstIdx 上
// (合并点取 dst 锚点位置)。情形: 相邻合并→少1锚点(直连边自环删除);
// 首尾合并→开曲线闭环; 跨点合并→拆环为两段(figure-8逆操作, 第二段用
// 同位新控制点); 2锚点开曲线→整条删除(孤立点规则); 环段恰为2锚点时按
// "两点间至多一条线"转为开曲线。参数非法(同一点/锚点不足)返回false
bool ctrlPtMergeSelf(const BezierCurve &c, int srcIdx, int dstIdx,
                     CtrlPtMergeGeom &out);

// (#2855) 跨曲线合并几何: src 的控制点 srcIdx 拖到 dst 的控制点 dstIdx
// 上(合并点取 dst 锚点位置)。两开曲线: src/dst 锚点均须首/尾端点, 拼接
// 为一条开曲线(属性由调用方继承src); 两闭线框: 任意锚点, 合并为单条
// figure-8 闭曲线(合并点处两份同位控制点, 原边全部保留)。
// 开闭混合或端点非首尾返回false
bool ctrlPtMergeTwoCurves(const BezierCurve &src, int srcIdx,
                          const BezierCurve &dst, int dstIdx,
                          std::vector<ImVec2> &outAnchors, bool &outOpen);
