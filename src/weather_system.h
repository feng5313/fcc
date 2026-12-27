#pragma once
// ============================================================================
// weather_system.h — 动态天空/昼夜/天气/海洋 共享参数与状态
//
// 职责:
//   1. Params: 全部可调参数 (per-image 持久化, .fcc.json "weather" 节;
//      面板编辑 → weather::params() 单实例)
//   2. State: 每帧 CPU 派生 (太阳/月亮方向、颜色、昼夜因子、地平线v、
//      云风向量) — dx11_sky / dx11_ocean 两个渲染 pass 共享同一光照世界
//   3. 预设: 用户自定义天空/海洋预设 (g_config.weatherCustomPresets
//      持久化) + 时间推进
//   4. Env 注册 (weather.*): debug-server / Lua 实时读写
//
// 时间模型: timeOfDay 0~24h; 太阳 6 点升 18 点落 (方位 -90°→+90° 绕视线
//   中心), 正午高度 = sunMaxElev; 月亮反相 (+12h)。
// ============================================================================
#include <functional>
#include <string>
#include <vector>
#include <cstdint>

namespace weather {

// ---------------------------------------------------------------------------
// 可调参数 (面板 ↔ per-image JSON)
// ---------------------------------------------------------------------------
struct Params {
    // ── 总开关 ──
    bool skyEnabled = false;       // 动态天空 (替代天空线框内像素)
    bool oceanEnabled = false;     // 3D 海洋水面 (替代水波折射渲染)

    // ── 时间 / 昼夜 ──
    float timeOfDay = 8.0f;        // 用户手设基准时刻 0~24 (6 日出 / 12 正午 / 18 日落);
                                    // 仅用户操作(面板滑条/env/预设)写入并持久化 —
                                    // autoCycle 推进的是运行钟(State::timeOfDay), 永不回写此处
    bool  autoCycle = false;       // 自动昼夜循环
    // #9736 循环速度: 每秒现实时间对应图片天空特效的分钟数 (分/秒)。
    // 值越大循环越快; 范围 0~120 (最大: 现实 1 秒 = 特效 2 小时);
    // 0 = 对应现实时间 (1:1 实时, 1 现实秒 = 1 特效秒)。
    float cycleSpeed = 50.0f;      // 分/秒, 50=28.8秒/天
    float sunAzimuth = 200.0f;     // 视线中心方位角 (0=北 90=东 180=南 270=西)
    float sunMaxElev = 36.0f;      // 正午太阳高度角 (度)
    float moonPhase = 0.6f;        // 月相 0 新月 ~ 0.5 满月 ~ 1 (#2796风主令: 默认0.6)
    float starIntensity = 1.36f;   // 星空强度 0~2 (#2796风主令: 默认1.36)
    // #2762 星空整体转动 (右键拖动写入): 天球矩阵左乘 Ru=RotX(pitch)·RotY(yaw)
    // (世界系, 星空图案跟手); yaw wrap ±180 / pitch clamp ±85 防天轴翻转混乱
    float starYaw = 0.0f;          // 星空方位偏转 (度, + = 图案右移)
    float starPitch = 0.0f;        // 星空俯仰偏转 (度, + = 图案下移)
    // #2762 天体盘视觉直径 (度): 滚轮悬停缩放写入 (Shift=1px 步进);
    // #4026 风主令: 太阳默认 1.35→2.7 (加倍); 月亮保持 1.24 (#8 平衡)
    float sunDiskSize = 2.7f;      // 太阳盘直径 (度, 域 0.2~30)
    float moonDiskSize = 1.24f;    // 月亮盘直径 (度, 域 0.2~30)
    float exposure = 1.0f;         // 天空/海洋曝光 0.3~2
    float lightInfluence = 1.0f;   // 场景光照影响强度 0~2 (#9631, 昼=恒等)

    // ── 天气粒子联动 (#9632) ──
    int   precipKind = 0;          // 降水: 0关 1雨 3雪 4冰雹
    float precipIntensity = 1.0f;  // 降水强度 0~1 (#9656: 雨→不透明度/密度/
                                   // 雨丝粗细/水花大小; 雪雹→发射率2~30/大小2~12)
    float lightning = 0.0f;        // 闪电强度 0~1 (云内闪1次/秒+云外1次/分钟×I)
    float snowAmount = 1.0f;       // (保留) 降雪密度倍率

    // ── 大气 ──
    float turbidity = 0.0f;        // 浑浊度 0~10 (默认0=纯瑞利湛蓝; 6 霾 10 浓雾)
    float fogDensity = 0.15f;      // 地平线雾 0~1

    // ── 体积云 ── (#2796风主令: 密度0.8/云底600m; #15896风主令:
    // 滑条改 cloudCoverageRatio 真实云层/天空面积比 0~1, 经实测标定映射
    // 写入 cloudCoverage — 消费代码(shader/dx11_sky/粒子)与云层特征零改动;
    // #3174风主令: 覆盖率0.36/细节侵蚀0.12/演化0.18/风速80)
    float cloudCoverageRatio = 0.36f; // 真实云层/天空面积比 0~1 (滑条/env/lua 绑定)
    float cloudCoverage = 0.1426f;    // 覆盖率 0~1 (shader 消费参数, 语义不变;
                                      //  默认=coverageFromRatio(0.36) 标定值)
    float cloudDensity = 0.8f;     // 密度 0.05~1
    float cloudAltitude = 600.0f;  // 云底高度 0~4000 m
    float cloudThickness = 1600.0f;// 云层厚度 100~8000 m (#2845 放宽)
    float cloudWind = 80.0f;        // 云风速 0~1000 m/s (#3174风主令: 默认80)
    float cloudWindDir = 250.0f;   // 云风向 0~360
    float cloudDetail = 0.12f;      // 细节侵蚀量 0~2 (#3174风主令: 默认0.12)
    float cloudEvolve = 0.18f;     // 云内部演化速度 0~1 (#2589 风主令: 范围收窄
                                   // 0~1.0 — 全图实时march下演化呈连续
                                   // 翻滚, 旧3.0级速度过快; 0=冻结 1=最快翻滚;
                                   // #3174风主令: 默认0.18)
    // (云质量档已移除: 跟随全局特效级别 aq — #2100 反馈#3)
    // #2663 云层鼠标轨迹交互: <0 驱散 (轨迹处云层形成条带空洞) /
    // >0 生成 (轨迹处生成喷气航迹式云带); |v|=航迹带宽比例 (1.0=图片
    // 宽度一半); 0=关 (march 分支跳过零成本)。航迹随风漂移、随时间加宽
    float cloudMouseBrush = 0.1f;  // -1(驱散) ~ +1(生成), 默认 0.1 (#2663二十三轮风主令)

    // ── 海洋 / 湖泊 ── (#10150 风主令: 波高域 0~10m 默认0.16 / 波长域
    // 0~60m 默认8 (#10263); 波陡耦合约束 波长≥波高×2 #10189)
    float waveHeight = 0.16f;      // 有效波高 0~10 m
    float waveLength = 8.0f;       // 主波长 0~60 m (#10263 默认8; 0=谱端兜底4m)
    float waveChoppy = 1.0f;       // Gerstner 陡度 0~2
    float waveDetail = 1.0f;       // 细节毛细波 0~2 (#10263 默认1.0)
    float waveSpeed = 0.5f;        // 波速倍率 0~3 (#2668 风主令: 默认0.5;
                                   // 0=最缓, 地板0.05仍缓慢动态不完全静止 #3028)
    // 相机视高域 [2,60]m: <2 近场水面距离<波长 → 波场采样走样(图底乱模)
    static constexpr float kCamHeightMin = 2.0f;
    float camHeight = 10.0f;       // 相机离水面高 (米)
    // #2412 风主令: 相机垂直视角(FOV, 度) — 海洋/天空/水波/粒子对齐链
    // 全链同源(此前62°硬编码); 窄角=长焦望远镜(远处海面压缩), 宽角=广角
    // (近场水面开阔)。域[30,100], 默认62=历史渲染标定值(零回归)。
    static constexpr float kCamFovDefault = 62.0f;
    float camFov = kCamFovDefault; // 相机垂直视场角 (度)
    // fovV 弧度单一来源: 消费方=dx11_ocean CB/dx11_sky CB(×3)/
    // dx11_ripples(×2)/main_dx11 粒子对齐链 (替换全部 62° 硬编码)
    float fovVRad() const {
        return camFov * 3.14159265f / 180.0f;
    }
    bool oceanWireframe = false;   // #2180 风主令: 海洋mesh线框叠加显示 (网格几何调试)
    float waterShallowR = 0.20f;   // 浅水色
    float waterShallowG = 0.42f;
    float waterShallowB = 0.38f;
    float waterDeepR = 0.012f;     // 深水色
    float waterDeepG = 0.10f;
    float waterDeepB = 0.16f;
    float foamAmount = 1.0f;       // 泡沫量 0~2
    float reflectionStr = 0.33f;   // 反射强度 0~2 (风主: 默认0.33)
    float refractionStr = 1.0f;    // 折射强度 0~2
    float clarity = 0.9f;          // 清澈度 0~1 (高=透见湖底) (#12352 风主令: 默认0.9)
    float sunGlitter = 0.33f;      // 太阳耀斑 0~0.5 (风主: 默认0.33域减半)
    float cloudShadow = 0.3f;      // 云影强度 0~1 (#2100: 太阳被云遮挡→水面
                                   // 光斑,沿光路径采样云密度场; 0=旧全局覆盖遮挡;
                                   // #10263 默认0.3)
    float rippleStr = 10.0f;       // 交互波强度 0~20, 默认10 (鼠标/雨/声浪)
    // #10150 风主令: 岸边坡度 (tan, 水面mask边界的岸面坡度) — 岸沿高=
    // 波高 h, 坡面 cap(D)=h-slope·D (D=岸距 m, 图宽 200m 标定): 浪头被
    // 坡面截断不越界; 破碎带宽=h/slope 自动决定岸边泡沫带 (缓坡宽带/
    // 陡坡窄带), 替代旧 shoreFoamWidth 手动带宽
    float shoreSlope = 0.3f;       // 岸边坡度 0.02~1.0 (tan; #10263 默认0.3)
    // ── 水流 (#2209 风主令) ── 波场整体平流叠加流水效果: 位移/法线/
    // 泡沫/毛细波采样域沿水流向量偏移 (谱相速 + 平流流速 = 完整海流模型);
    // 岸距场/交互波/云影不平流 (岸不动/涟漪锚定/云随风)。0 = 无流观感不变
    float flowSpeed = 0.0f;        // 水流速度 0~10 m/s (默认0=关)
    float flowDir = 0.0f;          // 水流方向 0~360° (0=+Z画面深处 90=+X右,
                                   // 与云风向同语义); #2293 海浪主波涌向
                                   // 同此向 (FFT 谱主向/Gerstner回退/浮叶
                                   // 波漂移/低档2D替代波 全链同源)
    // ── 水流UV动画开关 (#3499 风主令) ── 关 = 各档平流冻结 (flowSpeed 偏移
    // 不再累计); 开 = 动态档照常逐帧平流, 节能档 FFT compute/timeSec 仍冻结、
    // 仅泡沫/细节波链(r23.zw 采样域)平流实时推进并按抽帧周期重渲染 (低消耗动态)
    bool oceanFlowAnim = true;       // 默认开; env weather.oceanFlowAnim / rpc ocean flow_anim

    // ── 几何 / 融合 ──
    float horizonV = 0.34f;       // 天际线(图片v, 0=顶部/1=底部; 面板"天际线"=1-v:
                                   // 0=图底全图天空, 1=图顶全图地面/海面;
                                   // #2796风主令: 面板默认0.66 → v=0.34)
                                   // (旧档负值=自动: 天空mask底/水面mask顶, 兼容保留)
    float edgeFade = 1.0f;         // 线框边缘融合宽度 0~1 (风主九轮: 默认最高)
                                   // (legacy: 仅作旧档兼容/新字段缺省回退, 运行时
                                   //  不再直接消费 — #10112: 每种线框mask独立配置)
    float edgeFadeSky = 0.5f;      // 天空线框边缘融合 0~1 (#2796风主令: 默认0.5)
    float edgeFadeWater = 1.0f;    // 水面线框边缘融合 0~1 (同上; 仅海洋pass消费)

    // 字段级比较 (memcmp 会连 padding 垃圾字节, 误判 changed → 每帧写盘)
    bool operator==(const Params& o) const;
    bool operator!=(const Params& o) const { return !(*this == o); }
};

// ---------------------------------------------------------------------------
// 每帧派生状态 (渲染 pass 共享)
// ---------------------------------------------------------------------------
struct State {
    float sunDir[3] = {0, 1, 0};     // 世界: +Y上 +Z视线中心 (单位向量)
    float moonDir[3] = {0, -1, 0};
    float sunColor[3] = {1, 1, 1};   // 线性太阳色 (含强度, 供云/海高光)
    float moonColor[3] = {0.62f, 0.72f, 1.0f};
    float moonI = 0.0f;              // 月光强度 (月相照度)
    float dayF = 1.0f;               // 昼夜因子 0夜~1昼
    float timeOfDay = 8.0f;          // 生效时刻 0~24: autoCycle=运行钟推进值,
                                     // 否则=params().timeOfDay(用户手设); 渲染/面板显示统一取此值
    float horizonV = 0.6f;           // 解析后的地平线图片v
    float timeSec = 0.0f;            // 动画钟 (秒, 启用起累计)
    float cloudWindX = 0.0f;         // 云风世界向量 (m/s)
    float cloudWindZ = 0.0f;
    bool  autoHorizon = true;        // horizonV 是否为自动解析
    float flash = 0.0f;              // 闪电瞬时亮度 0~1 (#9632, 帧间指数衰减)
    float flashScene = 0.0f;         // 全画面打光分量 (#9656: 云内闪仅0.15,
                                     // 云外bolt全量; 与flash独立衰减)
    float flashX = 0.5f, flashY = 0.3f;  // 云内闪点 (图片UV, #9656 云层内部照亮)
    float partLight[3] = {1, 1, 1};  // 昼夜/天气光照色 (强度+色调, 供粒子等
                                     // 受光物体相乘; 天空线框不存在=恒等,
                                     // 与 ps_sky.hlsl sceneLight 同源) #10077
};

// 当前生效参数 (全局单实例; 渲染线程读一致快照 — env setter(Lua/RPC
// 线程)跨线程写经 mutateParams 原子发布, #3296/refine3 项9a)
const Params& params();
// 参数写统一入口: 拷贝-修改-原子发布 (跨线程安全; 面板/输入/env 写均走此)
void mutateParams(const std::function<void(Params&)>& f);
// 发布代数(每次 mutate 发布+1) — 面板拷贝-提交模式用它检测外部权威写
// (预设应用/时刻滑条等函数型写者发布后, 本帧面板本地编辑放弃提交防覆盖)
uint64_t paramsPublishGen();
// #10189 风主令: 波陡物理约束 — 波长下限=波高×2 (H/L>0.5 超 Stokes
// 极限陡度, FFT 位移场自交叠撕裂); 所有 waveHeight/waveLength 写入口
// (面板滑条/env/预设应用/旧档加载) 统一调用联动
void clampWaveCoupling();
// 纯逻辑版(操作传入 Params; 面板拷贝-提交模式内部使用, 免嵌套锁)
void clampWaveOn(Params& p);
// 每帧派生状态
const State& state();

// ---- 大气同源标定 (与 sky_common.hlsl skTauAerosol/skAirMass 常数一致) ----
// 气溶胶光学厚度 τM = 0.030·turbidity^1.3 (turb0=0 纯瑞利湛蓝)
float tauAerosol(float turbidity);
// 地外天体(星/月/流星)能见度: exp(-8·τM·气团(dirY)) — 浊度拉满=浓雾全灭
// (#12675 风主令: 微星/星座/银河/行星/月亮/流星在浓雾中不可见)
float astroVisibility(float turbidity, float dirY);
// 浑浊对整体天空光照的衰减 (粒子/图片光照共用): exp(-1.5·τM)
float hazeAmbientMul(float turbidity);

// 用户手设时刻唯一写入口: 写 params().timeOfDay(持久化基线) + 同步运行钟
// (autoCycle 开启时天空立即跳到新时刻继续循环; 面板滑条/env/lua 均走此口)
void setTimeOfDay(float t);

// ── #2762 右键拖动交互 (input_handler 调用; 灵敏度基准=图片显示宽度:
// 水平拖动一图宽 dispW = 转整轮 360°, 风主令) ──
// 白天拖太阳: 水平 dx=方位角 (sunAzimuth); 垂直已移交 dragSkyTime
// (#3029: 旧高度反解拖到地平线卡死, 由时间轮回取代)
void dragSun(float dxPx, float dispW);
// 夜晚拖星空: starYaw/starPitch 增量 (天球矩阵叠加用户偏转, 星空整体
// 跟手); 垂直分量与 dragSkyTime 叠加 — 跟手转星空同时改变时间 (风主令)
void dragStars(float dxPx, float dyPx, float dispW);
// #3029 垂直拖动=24小时轮回: 拖下=时间前进, 一屏高 dispH=整轮回 24h。
// 走 setTimeOfDay (autoCycle/面板/落盘全联动), 太阳方位冻结补偿
// (拖动中太阳只沿垂直弧线移动不水平漂, 同旧 dragSun 式);
// 白天↔星空随时刻连续渐变 (天色/星亮/光照全周期函数, 平滑无跳)
void dragSkyTime(float dyPx, float dispH);
// #3029 天空拖动系统活跃 (dragSun/dragStars/dragSkyTime 更新时刻 1.5s 内):
// 拖动=连续手势 (tod 快漂移, 语义同 autoCycle 连续漂移而非离散手设编辑),
// dx11_sky show live 重 march 间隔据此放宽 1.0s — 消除拖动帧率暴降
bool skyDragActive(double now);
// #2793 天球旋转矩阵唯一实现 (星场/行星/月亮/连线共球同源):
//   R = Ru(starYaw/starPitch)·A(theta(tod))·M0(纬35°基变换)
//   R0Out 可空, 非空时返回拖转前基矩阵 R0=A·M0 (月亮共轭挂球用)
void celestialRotMatrix(float tod, float R[3][3], float R0Out[3][3] = nullptr);
// 滚轮缩放天体盘 (input_handler 悬停太阳/月亮时调用): dir +1放大/-1缩小;
// stepPx=步进像素 (Shift=1); dispH=图片显示高 (px→度换算基准)
void zoomSkyBody(int body, int dir, float stepPx, float dispH);

// 降水类型唯一写入口 (#2525 风主令): 开启 雨/雪/冰雹 时自动抬升云层
// 覆盖率/密度到该类型合意下限 (只抬不压, 用户更厚的云配置保留);
// 实时天气接管期间跳过联动 (weather.lua 写入实测云量)。
// 预设应用/JSON加载不经此口 (成套参数自洽)。
void setPrecipKind(int k);

// ── #15896 cloudCoverageRatio ↔ cloudCoverage 实测标定映射 ──
// ratio = 真实云层/天空面积比 (滑条语义); cov = shader 消费参数 (旧语义 wc=cov·wb,
// 面积响应 S 形极陡: 有效区间 cov 0.09~0.28, cov≥0.55 面积饱和满铺 — 实测见 cpp 表)。
// 两个同步写入口: 所有写路径 (滑条/env/lua/JSON/降水联动) 经此保持成对一致。
float coverageFromRatio(float ratio);     // ratio → cov (正映射)
float ratioFromCoverage(float cov);       // cov → ratio (逆映射)
void  setCloudCoverage(float cov);        // 写 cov + 同步 ratio
void  setCloudCoverageRatio(float ratio); // 写 ratio + 同步 cov

// 主循环每帧调用 (渲染帧内, dt 秒): 时间推进 + 状态派生
void frameUpdate(float dt);

// (#3450) 昼夜钟独立步进(自管真实时间): 主循环每迭代开头统一调用(先于
// 休眠门/渲染门, frozen=拖动冻结#2354) — 提取自 frameUpdate: 渲染迭代内
// frameUpdate 设置 tick 标志会被同迭代末 endFrame 清除(寿命<1迭代, 静态门
// 消费不到=tick触发帧被吞), 统一迭代开头推进保证标志跨迭代存活。
void dayNightStep(bool frozen);

// 天气→粒子联动 (#9632): 依据 precipKind/lightning 增删/调节 雨/雪/冰雹/闪电
// 发射器 (主循环每帧调用; precipKind=0 && lightning=0 → 移除联动发射器)
void syncWeatherParticles(float dt);

// 图片切换: 载入/重置该图天气参数 (main_dx11 切图路径调用)
void loadForImage(const std::string& imagePath);
// 图片切换时复位动画钟 (避免跨图相位跳变)
void resetAnimClock();
// 主循环节流调用: 参数变化 → 写回 imageWeather + .fcc.json 落盘
void autoSaveIfChanged(double now);

// ── 用户自定义预设 (天空/海洋分域保存, fcc.json weather.custom_presets) ──
// builtin=true: 内置预设 (#3325 风主令: 代码固定, 禁止改名/删除)
struct CustomPreset { std::string name; std::string paramsJson; bool builtin = false; };
std::vector<CustomPreset>& skyPresets();   // 引用直出 (面板遍历/改名)
std::vector<CustomPreset>& oceanPresets();
void saveSkyPreset(const char* name);      // name空=自动"天空N"
void applySkyPreset(int idx);              // 越界忽略
void deleteSkyPreset(int idx);
void restoreSkyDefaults();                 // 天空域参数恢复默认
void saveOceanPreset(const char* name);    // name空=自动"海洋N"
void applyOceanPreset(int idx);
void deleteOceanPreset(int idx);
void restoreOceanDefaults();
bool loadCustomPresets(const std::string& json);  // 启动时载入 config 串
std::string customPresetsToJson();                // 序列化 (写回 config)
void persistCustomPresets();                      // 预设变更后落盘 fcc.json

// ── 序列化 (curve.cpp "weather" 节调用) ──
//   以 nlohmann::json 指针风格解耦: toVoid/fromVoid 仅为内部桥
void* paramsToJsonBridge(const Params& p);        // 返回 json* (调用方 delete)
bool paramsFromJsonBridge(void* j, Params& out);  // j = json*
// 直接字符串桥 (避免头文件泄漏 json 依赖): "k":v,... 平面 JSON
// (timeOfDay 恒为用户手设基线 — autoCycle 运行钟不回写 params, 落盘零漂移;
//  比较口径=全字段: 拨动时刻滑条即触发正常落盘, 无循环漂移误触发)
std::string paramsToJsonString(const Params& p);
bool paramsFromJsonString(const std::string& s, Params& out);

// Env 注册 (weather.* — debug-server/Lua 实时控制)
void registerEnv();

// ── 实时天气通道 (#2133: 面板 UI ↔ lua/weather.lua, 经 Env weather.live.*) ──
// location 由 UI(用户输入)与 Lua worker(IP自动检测)双线程写 → 互斥;
// status 由 Lua 发布、面板显示。
std::string liveLocation();
void setLiveLocation(const std::string& loc);
std::string liveStatus();
void setLiveStatus(const std::string& s);

// K键绑定 + 面板绘制 (weather_panel.cpp 实现; renderer/main 调用)
void registerWeatherKeybinds();
void drawWeatherPanel();
// 独立面板当前是否实际显示 (开关开 + 非快速渲染/视频/GIF/音乐模式,
// 与 drawWeatherPanel 早退条件同源) — 输入层速退豁免/ESC关闭判定用
bool isPanelVisible();

// ── 可嵌入分区 (线框设置面板: 天空/水面 属性联动; weather_panel.cpp) ──
namespace ui {
void skySection();    // 动态天空+预设+时间+大气+体积云
void waterSection();  // 海洋/水波 模式选择 + 海洋参数
}

} // namespace weather

// 面板开关切换 (weather_panel.cpp; 右键菜单/快捷键/ESC关闭共用)
void weatherTogglePanel();
