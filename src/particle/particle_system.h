#pragma once
// ============================================================================
// particle_system.h — 纯GPU 3D粒子系统
//
// 核心设计:
//   - 粒子数据全部驻留GPU显存 (SSBO/RWStructuredBuffer)
//   - Compute Shader并行物理模拟 (Verlet/Euler积分)
//   - 真实感风场: GPU Perlin噪声 + 湍流扩散
//   - 碰撞检测: 地面反弹 + 边界裁剪
//   - 14+种粒子类型: 落叶/花瓣/轻飘物/纸片/流光(含电场)/飞鸟/鱼群/
//                     雪花/雨/冰雹/火焰/蒸汽/烟雾/烟花
//   - 程序化贴图: 所有粒子使用程序化生成的纹理
//
// 渲染管线:
//   CPU: 发射器参数 → GPU缓冲区
//   GPU: Compute Shader物理步进 → 顶点着色器(读取SSBO) → 片段着色器(纹理采样)
//   零CPU回读: 粒子位置永远在GPU内存中
// ============================================================================
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <atomic>
#include <cmath>

// [aqDiag插桩] epoch递增日志(临时诊断, 声明见log.h)
void dbgPrint(const char* fmt, ...);

#include "lua_pipeline.h"  // Lua自注册渲染/计算管线(xgl域)

// DX11域: D3D11类型 + 寄存器绑定契约(表2A/2B/2C/2D单一登记处,
// 与res/shaders/hlsl/particle/*.hlsl头部注释互为镜像 — 详见该头文件)
// dx11_context.h: Dx11ShTask(#2349 并行编译任务)等编译辅助接口
#include <d3d11.h>
#include "particle_dx11_bindings.h"
#include "../dx11_context.h"
#include "skin_gpu.h"

namespace particles {

struct ParticleMesh;  // 前向声明

/// 激活type模块集推导结果 — files=需激活的 type/ 模块文件名集(空=无独立
/// 模块需求, 但**不是**全包含语义); forceAll=场景含动态注册类型(行为域
/// 未知), 必须全包含(setActiveTypeFiles空集)。两字段分离避免"无需求"
/// 与"强制全包含"在多系统并集合并时语义混淆。
struct ActiveTypeSet {
    std::set<std::string> files;
    bool forceAll = false;
    /// 并入其他系统推导结果(任一forceAll⇒整体全包含)
    void merge(const ActiveTypeSet& o) {
        if (o.forceAll) {
            forceAll = true;
            return;
        }
        files.insert(o.files.begin(), o.files.end());
    }
};

// ============================================================================
// GPU粒子槽布局常量(单一来源) — 每粒子8*vec4=128B(32f)。
// 与GLSL Particle结构(cs_physics/cs_emit/cs_defrag/cs_compact/cs_bb_sort/
// cs_mesh_sort 6处struct声明)及vs_particle*/base=pi*32严格一致;
// 现有24 float语义/顺序零改变, 尾部追加extra2/extra3=扩展自定义状态槽。
// ============================================================================
constexpr int kParticleSlotBytes = 128;
constexpr int kParticleSlotFloats = kParticleSlotBytes / (int)sizeof(float);  // 32f/粒子

// #2595 Phase3 金标准harness: FCC_PARTICLE_SEED钉定的CPU随机源种子(-1=未设置=
// 常态时间种子行为零变化)。实现于particle_system_dx11.cpp, textures侧共用;
// 钉定后CPU侧随机消费点(particle_textures baseSeed/每帧emitTimeSeed)跨进程可比
long long particleRngSeedPin();

// ============================================================================
// uMouse鼠标状态调试覆盖(E2E自动化注入) — frames>0期间粒子物理
// uMouse四分量取覆盖值, 每次ParticleSystem::update消耗1帧(主/FS双系统各1),
// 耗尽恢复真实鼠标。未设置/已耗尽零作用。访问器内部mutex(任意线程安全)。
// ============================================================================
struct MouseDebugOverride {
    float x = 0.0f;  // uMouse.xy — 粒子世界坐标(原点=画面中心, Y向上)
    float y = 0.0f;
    float attract = 0.0f;  // uMouse.z — 归一化激活度(-1~1; CS端×各emitter|vfxC|)
    float scatter = 0.0f;  // uMouse.w — 径向散开冲量(上传时与真实值取大)
    int frames = 0;        // 剩余覆盖update次数; 0=未激活
};
void particleSetMouseDebug(float x, float y, float attract, float scatter, int frames);
MouseDebugOverride particleGetMouseDebug();
// update()消费端: 激活时拷出当前值并消耗1帧, 返回true
bool particleConsumeMouseDebug(MouseDebugOverride& out);

// ============================================================================
// 粒子类型枚举
// ============================================================================
enum class ParticleType : uint32_t {
    Leaf = 0,        // 落叶 (扁平旋转+漂移)
    Petal = 1,       // 花瓣 (轻柔飘落)
    Dandelion = 2,   // 蒲公英种子 (极轻+随风飘)
    Paper = 3,       // 纸片 (翻滚+阻力)
    Spark = 4,       // 流光 (上升+重力+衰减; 点光照亮/变暗像素; 原名流光)
    Bird = 5,        // 飞鸟 (3D模型+活动翅膀+鸟群编队; 萤火虫并入流光发光模型)
    Fish = 6,        // 鱼群 (5单鱼+5鱼群物种; 槽位值6=GPU type编码/存档/
                     // behavior行为域, 固定不可改)
    Rain = 7,        // 雨 (直线快速下落 → 落地配套水花/水波)
    SnowHail = 8,    // 雪雹 (雪flake/冰雹/陨石家族; 槽位值8固定)
    Lightning = 9,   // 旧闪电 — (#2919)独立类别删除: 电离发光并入流光·电场(sv7),
                     // 枚举槽保留(存档兼容/Count不漂移), 旧档/RPC入口归一化
    Fire = 10,       // 火焰 (上升+湍流)
    CloudMist = 11,  // 旧云雾 — 已并入烟雾(Smoke=12): 旧档加载/RPC入口归一化
                     // 为12+变体重映射; 枚举槽保留(存档兼容/Count不漂移), UI类别删除
    Smoke = 12,      // 烟雾 (云雾家族并入: sv0-4白云/乌云/蒸气/雾气/毒气=体积云团,
                     //  sv5-9热汽/酸雾/炊烟/黑烟/燃香=升腾烟系; texIdx<127=云组)
    Firework = 13,   // 烟花 (爆炸+重力下落+闪烁)
    Splash = 14,     // 旧独立水花 — 加载时重映射为 Ripple
    Ripple = 15,     // 全图水波开关 (DX11: jquery.ripples 后处理扭曲场景 RT)
    Insect = 16,     // 昆虫 (3D模型+活动翅膀+鼠标交互)
    Bubble = 17,     // (#2439)泡泡已并入轻飘物家族v9 — 枚举槽保留(行为域/Count不漂移), UI类别删除
    // 动态类型注册 — 新粒子类别经 registry
    // register_type API 运行时注册(id≥Count起动态分配, 贴图槽段/变体数/
    // 行为域别名/默认参数全部数据驱动, 零硬编码; 上限=kMaxParticleTypes
    // 系统容量, 超限API报错)。枚举仅保留内置类型。
    Count
};

// 系统容量常量(架构参数, 非业务限制; shader uniform定长约束)
static constexpr int kMaxParticleTypes = 64;     // 类型槽容量(内置18+动态46)
static constexpr int kMaxVariantsPerType = 256;  // 每类型变体表容量(mesh变体寻址域)

// (#3320) per-type uniform公共表(uTexBase/uBehaviorAlias/uTypeVariantCount;
//      GL uploadTypeUniforms的DX等价 — 版本缓存失效, owner线程单线程)
struct TypeTables {
    int texBase[kMaxParticleTypes];
    unsigned int behaviorAlias[kMaxParticleTypes];
    int variantCount[kMaxParticleTypes];
    float density[kMaxParticleTypes];   // #2412 水中密度(0=禁用浮力; b1上传)
    float sizeScale[kMaxParticleTypes]; // #12296 渲染尺寸缩放(b1+emit上传)
};

// (#2641)云雾(11)并入烟雾(12) — 旧档/旧RPC入口的变体归一化表
// 新烟雾10变体: sv0白云/sv1乌云/sv2蒸气/sv3雾气/sv4毒气/sv5热汽/sv6酸雾/
// sv7炊烟/sv8黑烟/sv9燃香(←蜡烛余烟)
// 旧云雾sv: 水蒸气01/02→蒸气, 毒气01/02→毒气, 水汽白云/棉花白云→白云,
//           乌云01/02→乌云, 雾气01/02→雾气
inline int legacyCloudMistSvToSmoke(int sv) {
    static const int kMap[10] = {2, 2, 4, 4, 0, 0, 1, 1, 3, 3};
    return (sv >= 0 && sv < 10) ? kMap[sv] : 0;
}
// 旧烟雾sv: 沸腾水汽/温泉水汽/蒸汽熨斗/桑拿热雾/温泉热雾→热汽, 火山酸雾→酸雾,
//           炊烟袅袅→炊烟, 浓密黑烟→黑烟, 香炉青烟/蜡烛余烟→燃香
inline int legacySmokeSvToSmoke(int sv) {
    static const int kMap[10] = {5, 5, 5, 5, 5, 6, 7, 8, 9, 9};
    return (sv >= 0 && sv < 10) ? kMap[sv] : 5;
}
// 烟雾云组变体(sv0-4: 白云/乌云/蒸气/雾气/毒气) — 旧云雾行为(静态体积云团,
// 沉底绘制/微风声浪不受影响/vfxC=变化0~1.5); 烟组(sv5-9)=升腾烟系
inline bool isSmokeCloudVariant(int sv) { return sv >= 0 && sv < 5; }

// ============================================================================
// (#2919) 电场 (流光 sv7, 原「电弧」改名) — 空气电离放电特效
// ============================================================================
// 旧闪电(type9)独立类别删除 → 归一化为流光 sv7电场 (变体号1-based由调用侧+1)
inline constexpr int kSparkAuroraVariant = 6;
inline constexpr int kSparkFieldVariant = 7;   // 流光变体7=电场
inline bool isFieldSparkVariant(int sv) { return sv == kSparkFieldVariant; }
inline int legacyLightningSvToField(int sv) { (void)sv; return kSparkFieldVariant; }

// 电场物理常量 — 单位: 万伏/米(10 kV/m); 干燥空气击穿场强 ≈ 3 MV/m = 300万伏/米
inline constexpr float kFieldBreakdownKV = 300.0f;
inline constexpr float kFieldStrengthMaxKV = 5000.0f;   // 面板量程上限(#14904风主令 ±5000)
inline constexpr float kFieldDefaultStrengthKV = 0.0f;  // 默认0 = 逐粒子随机±量程(天然正负对)
inline constexpr float kFieldDefaultChargeSec = 10.0f;  // 充能时间默认(秒)
inline constexpr float kFieldBlinkDefaultHz = 2.0f;     // 平均电离频率默认(Hz, vfxA)(#14936风主令 3.0→2.0)
inline constexpr float kFieldBodySizePx = 12.0f;        // 粒子本体默认大小(px, 默认不显示)
// (#14862)本体=全透明球状结构: 默认透明度0(完全不可见), 仅「自定义颜色」
// 调高透明度才显示球体 — registry/面板/curve旧档/天气四处共用单一来源
inline constexpr float kFieldBodyAlpha = 0.0f;
// (#14861)电离辉光基调 RGB — 紫罗兰(参考图电离子球/特斯拉线圈); 与FS
// PAL_GLOW同语义, 端部玫红由FS叠加
inline constexpr float kFieldGlowR = 0.55f, kFieldGlowG = 0.32f, kFieldGlowB = 1.0f;

/// 空气湿度 0~1 — 天空云覆盖率/云层密度 + 全屏雨强度合成 (单源, CS/面板同源)
inline float fieldHumidity(float cloudCover, float cloudDensity, float rainIntensity) {
    return std::clamp(0.30f * cloudCover + 0.25f * cloudDensity + 0.60f * rainIntensity,
                      0.0f, 1.0f);
}
/// 湿度h下空气击穿场强(万伏/米) — 潮湿空气更易电离 (h=1 → 干燥值45%)
inline float fieldBreakdownKV(float h) { return kFieldBreakdownKV * (1.0f - 0.55f * h); }
/// 过电压比 k=|S|/Eb(h) — k>1 才发生电离放电
inline float fieldOvervoltage(float strengthKV, float h) {
    return std::fabs(strengthKV) / fieldBreakdownKV(h);
}
/// 半径0(未限制)时按电场强度自动推算影响半径比例(0~1, ×画面半对角px)
inline float fieldAutoRangeFraction(float strengthKV, float h) {
    float k = fieldOvervoltage(strengthKV, h);
    return std::clamp(k / 3.0f, 0.12f, 1.0f);
}

// 获取类型名称
inline const char* typeName(ParticleType t) {
    switch (t) {
    case ParticleType::Leaf:
        return "落叶";
    case ParticleType::Petal:
        return "花瓣";
    case ParticleType::Dandelion:
        return "轻飘物";  // #2439: 蒲公英家族改名(蒲公英/羽毛/气球/肥皂泡)
    case ParticleType::Paper:
        return "纸片";
    case ParticleType::Spark:
        return "流光";
    case ParticleType::Bird:
        return "飞鸟";
    case ParticleType::Fish:
        return "鱼群";
    case ParticleType::Rain:
        return "雨";
    case ParticleType::SnowHail:
        return "雪雹";
    case ParticleType::Lightning:
        return "电场";  // 旧闪电槽(#2919) — 电离发光并入流光·电场(sv7), 归一化后不可达
    case ParticleType::Fire:
        return "火焰";
    case ParticleType::CloudMist:
        return "烟雾";  // 已并入烟雾(同Splash→水波先例: 返回合并后名)
    case ParticleType::Smoke:
        return "烟雾";
    case ParticleType::Firework:
        return "烟花";
    case ParticleType::Splash:
        return "水波";  // 全图水波
    case ParticleType::Ripple:
        return "水波";
    case ParticleType::Insect:
        return "昆虫";
    case ParticleType::Bubble:
        return "泡泡";
    default:
        return "未知";
    }
}

// 各类型特效参数默认值
inline void getDefaultVfx(ParticleType t, float& a, float& b, float& c) {
    switch (t) {
    case ParticleType::Rain:
        a = 0.85f;
        b = 0.70f;
        c = 0.65f;
        break;  // 密度/雨丝粗细/水花
    case ParticleType::Fish:
        a = 2.0f;
        b = 0.60f;
        c = -0.30f;
        break;  // 鱼群: a=尾摆频率覆盖(Hz), b=尾摆幅度(VS sway消费),
                // c=鼠标吸引(全类别默认-0.3轻排斥, 变体切换/恢复默认按getFishMouseAttract同值;
                // 与昆虫/鸟同源CS力块)
    case ParticleType::SnowHail:
        a = 1.15f;
        b = 1.10f;
        c = 0.85f;
        break;  // 雪雹: 晶透/切面/沟壑
    case ParticleType::Fire:
        a = 0.90f;
        b = 0.75f;
        c = 0.75f;
        break;  // 强度/湍流/热度
    case ParticleType::Firework:
        a = 0.85f;
        b = 0.70f;
        c = 0.65f;
        break;  // 爆点亮度/曳尾/余烬闪烁
    case ParticleType::Bird:
        a = 6.0f;
        b = 0.0f;
        c = -0.30f;
        break;  // 扇翅频率(Hz)/发光(保留0)/鼠标吸引 (语义同昆虫; 风主#10596: 默认驱离加强-0.2→-0.3)
    case ParticleType::CloudMist:  // 已并入烟雾 — 变体默认由UI按组写入
    case ParticleType::Smoke:      // (applySmokeVariantDefaults), 此处=随机模式默认
        a = 0.80f;
        b = 0.50f;
        c = 0.50f;               // 变化速度(#2711风主令: 随机模式默认0.5)
        break;                  // 密度/覆盖率/变化速度(0~1.5, 旧升腾0~10已废)
    case ParticleType::Splash:  // 兼容旧存档 → 与全图水波同默认
    case ParticleType::Ripple:
        a = 0.30f;
        b = 0.50f;
        c = 0.30f;
        break;  // 水面远近(0~1)/折射幅度/涟漪强度 (衰减见 vfxD)
    case ParticleType::Insect:
        a = 6.0f;
        b = 0.0f;
        c = -0.30f;
        break;  // 翅膀频率(Hz)/发光强度(玄幻变体在切换时设1.0)/鼠标吸引 (风主#10596:
                // 默认驱离加强-0.2→-0.3, 与鸟同值)
    case ParticleType::Spark:
        a = 0.0f;
        b = 0.60f;
        c = 0.50f;
        break;  // 流光: a=闪烁频率Hz(0=恒亮; 星芒/十字光/六角星默认12, 萤火虫0.66, 电场=平均电离频率)
    case ParticleType::Dandelion:
        a = 0.80f;
        b = 0.70f;
        c = 0.75f;
        break;  // 轻飘物家族默认(#2439): vfx仅肥皂泡变体消费 — a=虹彩强度/亮度,
                // b=薄膜透明度, c=风力变形灵敏度 (其余变体忽略vfx)
    default:
        a = 0.70f;
        b = 0.60f;
        c = 0.50f;
        break;
    }
}

/// 四级特效默认值（水波:衰减; 火焰:分离度; 鱼群:编队紧凑度; 雪雹:自发光强度;
///                 流光: 亮度 -1~1, 正值照亮/负值变暗, 1.0全白/-1.0全黑, 0.5默认。
///                 哨兵边界: ≥0.5=已初始化(fillDefaultTypeVfx), 默认值必须≥0.5）
inline float getDefaultVfxD(ParticleType t, int variant = -1) {
    switch (t) {
    case ParticleType::Splash:
    case ParticleType::Ripple:
        return 0.60f;  // 衰减速度默认0.60
    case ParticleType::Fire:
        return 1.00f;  // 分离度: 1=发射域×3 (4→12)
    case ParticleType::Fish:
        return 1.00f;  // 鱼群: 编队紧凑度 1=标定间距 (0.4稀散~1.8紧密)
    case ParticleType::SnowHail:
        return 0.60f;  // 雪雹: 自发光强度 (0灭~1.5爆闪, 0.6默认)
    case ParticleType::Rain:
        return 0.60f;  // 镜头水滴强度 (#2904: 0=关, 0.6=默认六成; 雨帘溅上
                       // 镜头的水滴密度/大小, 滑落姿态随风; 哨兵≥0.5约定保持)
    case ParticleType::Spark:
        return (variant == 0 || variant == 5) ? 0.50f : 0.90f;  // 光影、萤火虫默认半亮
    default:
        return 0.60f;
    }
}

/// 五级特效默认值（水波透视; 火焰: 喷射方向角度0~360°, 0=上, 与面板风向同语义;
///                 雪雹: 坠速倍率 — 滑条已删除, 内部恒1.0标定）
inline float getDefaultVfxE(ParticleType t) {
    switch (t) {
    case ParticleType::Splash:
    case ParticleType::Ripple:
        return 0.80f;  // 透视效果 (默认开启8成)
    // 鱼群独立透视参数已删除 — 复用水波(Ripple)透视参数,
    // 鱼群水下近大远小/折射透视全部跟随水波emitter的vfxE
    case ParticleType::Fish:
        return 0.0f;  // (废弃槽位)
    case ParticleType::SnowHail:
        return 1.00f;  // 雪雹: 坠速倍率(恒1.0)
    case ParticleType::Fire:
        return 0.0f;  // 喷射方向0~360°(0=上,90=右,顺时针)
    default:
        return 0.0f;
    }
}

/// 六级特效默认值（水波:波纹速度倍率; 昆虫/飞鸟: 飞行速度倍率; 雪雹: 旋转翻滚倍率 — 滑条已删除,
/// 内部恒1.0标定;
///                 流光: 速度系数 0~5, 1=原生速度, <0.1=静止）
inline float getDefaultVfxF(ParticleType t) {
    switch (t) {
    case ParticleType::Splash:
    case ParticleType::Ripple:
        return 0.6f;  // 波纹速度默认0.6 (范围0~2)
    case ParticleType::Insect:
        return 1.0f;  // 飞行速度倍率 1=各模型原生速度
    case ParticleType::Bird:
        return 1.0f;  // 飞行速度倍率 1=各鸟种原生速度
    case ParticleType::Fish:
        return 1.0f;  // 鱼群: 游速倍率 1=原生
    case ParticleType::SnowHail:
        return 1.0f;  // 雪雹: 翻滚倍率(恒1.0)
    case ParticleType::Spark:
        return 1.0f;  // 流光: 速度系数 1=原生
    default:
        return 0.0f;
    }
}

// ============================================================================
// per-type 独立默认值: 微风系数 / 声浪系数 / 像素碰撞
// ============================================================================
/// 微风系数默认值 (控制微风触发水波的概率/风力叠加)
inline float getDefaultBreeze(ParticleType t) {
    // #2720 风主令: 天气粒子微风系数默认 — 雪(雹家族)1000 / 雨500
    if (t == ParticleType::SnowHail) return 1000.0f;
    if (t == ParticleType::Rain) return 500.0f;
    // 鱼群默认不受微风影响 — 水下鱼无风语义
    if (t == ParticleType::Fish) return 0.0f;
    // 烟雾/火焰默认微风系数: 烟雾1000→10696(轻飘物族值, #2857风主令#14324
    // 烟雾受风十分微弱参照轻飘物修复 — 1000×windFactor0.35双重衰减≈32倍弱;
    // 火焰保持1000: 喷口锚定不动, 微风系数仅供VS倾斜形态)
    if (t == ParticleType::Smoke) return 10696.0f;
    if (t == ParticleType::Fire) return 1000.0f;
    // 飞鸟默认微风系数3000 (风主#10670追加)
    if (t == ParticleType::Bird) return 3000.0f;
    // 落叶/花瓣/纸片 — 落叶柳叶实测值
    if (t == ParticleType::Leaf || t == ParticleType::Petal || t == ParticleType::Paper)
        return 10696.0f;
    return 20000.0f;  // 其余粒子统一: 受微风影响
}

/// 声浪系数默认值 (控制声浪触发水波/风力叠加)
inline float getDefaultAirwave(ParticleType t) {
    // #2720 风主令: 天气粒子声浪系数默认 — 雪(雹家族)1000 / 雨500
    if (t == ParticleType::SnowHail) return 1000.0f;
    if (t == ParticleType::Rain) return 500.0f;
    // 鱼群/飞鸟/昆虫: 声浪响应走行为通道(节律转向/重低音驱散), 默认0.5档
    if (t == ParticleType::Fish) return 15000.0f;
    if (t == ParticleType::Bird) return 15000.0f;
    if (t == ParticleType::Insect) return 15000.0f;
    // 烟雾/火焰默认声浪系数: 烟雾1000→8576(轻飘物族值, #2857同微风系数
    // 修复; 火焰保持1000: 喷口锚定不动, 声浪仅供VS倾斜形态)
    if (t == ParticleType::Smoke) return 8576.0f;
    if (t == ParticleType::Fire) return 1000.0f;
    // 落叶/花瓣/纸片 — 落叶柳叶实测值
    if (t == ParticleType::Leaf || t == ParticleType::Petal || t == ParticleType::Paper)
        return 8576.0f;
    return 15000.0f;  // 其余粒子统一: 受声浪影响
}

/// 静态mesh行为域 — register_type behavior=ParticleType::Count 时启用:
/// 通用mesh管线渲染(vs_particle_mesh), 无内置类型形变/无家族A视角旋转
/// (pos锚定屏幕平面恒平视), 自注册3D模型用。
/// cs_compact归mesh pass; VS/FS按行为域查表后不命中任何内置分支=通用路径。
constexpr int kBehaviorStaticMesh = (int)ParticleType::Count;

/// 视角默认值 (0=俯视 … 0.5=平视 … 1=仰视) — 面板初值/恢复默认/rpcMakeEmitter
/// 三源单源。鱼行为域0.2偏俯视(风主#9367/#9371: 偏俯视带纵深展示,
/// camPitch≈72°保留近大远小透视层次); 其余类型平视0.5。
/// 动态类型由调用方先经 ParticleRegistry::behaviorOf 解析行为域再查询。
inline float getDefaultViewAngle(ParticleType t) {
    if (t == ParticleType::Fish) return 0.2f;  // 鱼/鱼群域默认
    return 0.5f;
}

/// 像素碰撞默认值
inline bool getDefaultPixelCollision(ParticleType t) {
    (void)t;
    return false;  // 所有粒子统一: 默认关闭像素碰撞
}

// ============================================================================
// 粒子类型物理参数 (每种类型有不同的物理行为)
// ============================================================================
struct TypeParams {
    float gravity = 9.8f;           // 重力加速度 (m/s², 统一常量, 所有类型相同)
                                    // GPU端×100×k px/s² (k=图片渲染高/1000, #2720 图片高=100m)。
                                    // 质量>0下落, <0上升(浮力), 0漂浮
    float windFactor = 1.0f;        // 风感度 (#2902风主令: 0~2线性倍率, 全类型默认1.0;
                                    // 0=完全不受风, 1=基准效果(旧观感), 2=加倍)
    float sizeBase = 10.0f;         // 基础大小 (像素)
    float sizeVariance = 3.0f;      // 大小随机范围
    float lifeBase = 5.0f;          // 基础寿命 (秒)
    float lifeVariance = 2.0f;      // 寿命随机范围
    float speedBase = 1.0f;         // 初始速度
    float speedVariance = 0.5f;     // 速度随机范围
    float rotationSpeed = 1.0f;     // 旋转速度
    float bounceFactor = 0.0f;      // 反弹系数 (0=不弹, 1=完全弹)
    float glowIntensity = 0.0f;     // 发光强度
    float turbulenceFactor = 1.0f;  // 湍流影响系数
    int textureIndex = 0;           // 在纹理图集中的索引
};

// 获取预设物理参数
TypeParams getDefaultParams(ParticleType type);
// 获取类型默认惯性质量 (正=下落, 负=上升浮力, 0=漂浮)
float getDefaultMass(ParticleType type);

// ============================================================================
// 发射器配置
// ============================================================================
enum class EmitterShape : uint32_t {
    Point = 0,   // 点
    Box = 1,     // 长方体
    Sphere = 2,  // 球体
    Disk = 3,    // 圆盘 (XZ平面)
    Line = 4,    // 线段
    Cone = 5,    // 锥体
    DiskXY = 6,  // XY平面圆盘 (固定位置+半径: 出生点/飞鸟昆虫活动范围)
};

struct EmitterConfig {
    // int 存储 — 支持动态注册类型(id≥ParticleType::Count, registry
    // register_type 分配); 内置枚举值隐式转换零破坏
    int type = (int)ParticleType::Leaf;
    EmitterShape shape = EmitterShape::Box;
    // 发射区域参数
    float posX = 0.0f, posY = 0.0f, posZ = 0.0f;           // 中心位置
    float sizeX = 100.0f, sizeY = 100.0f, sizeZ = 100.0f;  // 区域大小
    // 发射速率 (粒子/秒)
    float emitRate = 50.0f;
    int maxParticles = 5000;
    // 初始速度方向 (for Cone/Line)
    float dirX = 0.0f, dirY = -1.0f, dirZ = 0.0f;
    float coneAngle = 30.0f;  // 度
    // 特写静态展台标志 (auto-test特写API专用; viewParams.w上传, 生产恒0)
    float closeupStatic = 0.0f;
    // 物理参数覆盖 (负值=使用类型默认)
    float gravityOverride = -1.0f;
    float windFactorOverride = -1.0f;
    float sizeOverride = -1.0f;
    // 同类体型方差覆盖(与sizeOverride同单位的绝对值; 负=类型默认) —
    // 类型默认是绝对值(如3.0), 对小体型物种=±50%失真; 按物种实际体长派生
    float sizeVariance = -1.0f;
    float lifeOverride = -1.0f;
    float speedOverride = -1.0f;   // 初速度/下落速度覆盖 (px/s, 负=类型默认)
    float massOverride = -999.0f;  // 惯性质量 (正=下落, 负=上升浮力, 0=漂浮, -999=使用类型默认)
    // 纹理
    int textureIndex = -1;  // -1=使用类型默认纹理
    // 颜色 (HSL)
    float colorHue = -1.0f;  // 负值=默认; 随机模型时GPU侧强制用贴图经典色
    float colorSaturation = -1.0f;
    float colorLightness = -1.0f;
    float colorAlpha = 1.0f;  // 透明度 (0~1, 默认1.0=不透明)
    // 发射小数累积器 (CPU端维护, 防止低发射率丢帧)
    float emitAccumulator = 0.0f;
    // 类型特效参数 (雨/雪/体积火雾烟/流光电场等, 含义随类型变化)
    float vfxA = 0.7f;  // 主强度: 雨痕长度/雪蓬松/火焰强度/雾密度…; 流光:闪烁频率Hz;
                        // 流光·电场: 平均电离频率Hz
    float vfxB = 0.6f;  // 次级: 水花/闪光/湍流/柔软度…; 流光·电场: 电场强度(万伏/米)
    float vfxC = 0.5f;  // 三级: 水波/翻滚/热度/扩散…; 流光·电场: 充能时间(秒)
    float vfxD = 0.6f;  // 四级: 水波衰减 / 流光亮度(-1~1)
    float vfxE = 0.0f;  // 五级: 水波透视
    float vfxF = 0.0f;  // 六级: 水波波纹速度; 昆虫飞行速度倍率
    // 雨/雪雹终端坠速px/s绝对覆盖 (#10251: 天气按"图片高度=近场10米"把真实m/s
    // 换算成px/s; 负=滑条famK路径; 经emitShift.w上传, b2/cs_emit直读)
    float fallSpeedPx = -1.0f;
    // 电离光晕 RGB (原闪电光晕槽复用 → 流光·电场; 直接存储避免色相往返)
    float glowR = 0.2196f, glowG = 0.7412f, glowB = 0.9725f;  // #38bdf8
    // (#2919)电场影响半径 px — applyEmitterPose(固定位置)单源写入:
    // = emitRadius×max(sw,sh); 0=按电场强度自动推算。上传GPU经 dirCone.z
    // (不经方向归一化), cs_emit出生写粒子extra3.z, CS每帧算有效半径存extra3.w
    float fieldRangePx = 0.0f;
    // 烟花音效音量 (0~1, 默认静音; 其它类型忽略)
    float sfxVolume = 0.0f;
    // 烟花随机模型: 同时存在的模型种类上限 (1~10)
    int fwMaxRandomKinds = 3;
    // 各向异性 (per-emitter: xyz=颜色, w=强度, 0=关)
    float anisoR = 0.0f, anisoG = 0.0f, anisoB = 0.0f;
    float anisoStrength = 0.0f;  // 0=关闭
    // 法线贴图 (per-emitter)
    bool normalMapEnabled = true;
    float normalStrength = 0.3f;
    // 方向光照 (per-emitter: 渲染时从emitter读取, 不再用全局值)
    float lightDirRoll = 90.0f;   // 水平角度 (度, 0-360)
    float lightDirPitch = 0.0f;   // 仰角度 (度, 0-360; 0=正面全亮, 默认0)
    float lightDirStr = 1.0f;     // 强度: 0=纯环境光, 1=默认, 2=强
    float envAmbientCoef = 1.0f;  // 环境光系数: 0~2, 默认1.0
    // per-emitter 视角 (0=俯视 … 0.5=平视 … 1=仰视):
    // 视角滑条per-slot化(全局视角会让所有program共用的粒子全变),
    // applyEmitterPose写入本emitter, VS/排序CS按粒子归属读取
    float viewAngle = 0.5f;
    // 外部风力叠加系数 (per-emitter: 微风/声浪对该emitter的影响倍率)
    float breezeScale = 0.0f;   // 微风系数 (0=不受微风影响)
    float airwaveScale = 0.0f;  // 声浪系数 (0=不受声浪影响)
    // 外部系统运行时注入风 (天气云风/插件RPC; 0=无 — 粒子面板风已废除,
    // 粒子受风统一=全局微风/声浪通道(uBreezeWind/uAirwaveWind×系数) +
    // 本注入槽; 上传GPU时写入 windEnv.xy)
    float extWindX = 0.0f;
    float extWindY = 0.0f;
    // 像素碰撞 (per-emitter: 控制该emitter粒子是否与背景像素边界碰撞)
    bool pixelCollision = false;
    // 星尘开关 (per-emitter: 昆虫炫彩蝶/小精灵飞行时散落星尘粒子)
    bool stardustEnabled = false;
    // 发射位置模式 (与面板 emitPositionMode 同步; 飞鸟物理按此约束飞行范围)
    // 0=全图, 1=顶部, 2=底部, 3=逆风侧, 4=固定位置
    // 模式4+半径时 shape=DiskXY, sizeX/sizeY=半径px → 出生圆盘/飞鸟昆虫活动范围;
    //        昆虫(16)同飞鸟把 emitPositionMode 传入 extraParams.x 供CS读取
    int emitPositionMode = 0;
    // 一次性平移增量 (十字星拖动/位置滑条变化时累加; 上传GPU后清零)
    // GPU物理CS把归属本emitter的已有粒子 pos += shift → 粒子实时跟随而非原地重新发射
    float shiftX = 0.0f;
    float shiftY = 0.0f;
    // #12295 摆放姿态(弧度): 固定位置+半径0冻结发射器 dirCone.xy承载上传
    // (mesh域17/18=轨道相机yaw/pitch → 粒子extra2.xy; 叶族=roll/pitch翻折
    //  → 粒子rotation.xy) — 十字标记右键拖拽旋转实时写入, pin块每帧同步
    float placeYaw = 0.0f;
    float placePitch = 0.0f;
};

// ============================================================================
// 全局环境参数
// ============================================================================
struct Environment {
    // 风场参数 (GPU Perlin噪声; 旧windBase/windTurbulence已废除 —
    // 粒子面板风废除后基础风速恒0, 湍流走globalTurb)
    float windScale = 0.1f;       // 噪声空间尺度
    float windTimeScale = 0.3f;   // 时间变化速度

    // 微风叠加风力 (GPU端按per-type breezeScale放大) — 3D水平风(#11549):
    // X=右, Z=画面深处; 与旧Y字段(世界+Y=上)全角度数值恒等, 2D消费者投影(X,-Z)
    float breezeWindX = 0.0f;
    float breezeWindZ = 0.0f;
    // 声浪叠加风力 (directWind + clothWind, GPU端按per-type airwaveScale放大) — 同上3D语义
    float airwaveWindX = 0.0f;
    float airwaveWindZ = 0.0f;
    // 声浪事件驱动(节律事件/大音量重低音事件): 昆虫/飞鸟/鱼群行为层响应源
    float soundRhythmPulse = 0.0f;    // 节律事件脉冲 0~1 (0.15s保持)
    float soundDispersePulse = 0.0f;  // 大音量重低音驱散脉冲 0~1 (0.15s保持)
    float soundRhythmIdx = 0.0f;      // 节律事件序号(随机转向 hash 源)
    float soundDisperseIdx = 0.0f;    // 重低音事件序号
    float soundTurnX = 1.0f;          // 节律事件共享转向方向(世界3D单位向量 X=右)
    float soundTurnY = 0.0f;          // 同上 Y=竖直(爬升/俯仰分量, 限±0.6)
    float soundTurnZ = 0.0f;          // 同上 Z=画面深处(每事件在上次方向垂直平面内随机90°)
    float soundTurnHold = 0.0f;       // 共享航向保持包络 0~1(事件后0.8s衰减, 昆虫持久转向)
    float soundDirX = 0.0f;           // 声浪力度方向单位向量 (X=右)
    float soundDirZ = 0.0f;           // 声浪力度方向单位向量 (Z=画面深处)
    float soundRhythmLive = 0.0f;     // 节律活跃 0/1(5s内有节律事件): 鱼群声浪系数非0禁休游(#3543)

    // 全局风 (微风+声浪合成; 粒子面板风废除后所有形态学消费的统一风源)
    // 等效换算对齐 sway/水波: 微风~0.1N→tanh(×10)×6, 声浪~1e-4N→tanh(×2.5)×10
    // globalWindY=北(+Z深处)分量的2D投影(向上): 北风→形态学向上/波向上
    float globalWindX = 0.0f;   // 全局风等效向量X (粒子世界系 X右Y上; FS系统×k)
    float globalWindY = 0.0f;
    float globalTurb = 0.0f;    // 全局湍流 (微风面板0~2, 默认0.2; 上传windEnv.z)
    float globalWindDirDeg = 0.0f; // 全局风向角0~360°(#11549 3D语义: 0=北+Z深处,
                                   // 90=东右, 顺时针, 与云风向同义); 2D消费投影(sinθ,cosθ)=右/上
                                   // 风停保持上次值(发射域/鱼洄游方向源)

    // 碰撞平面 (地面)
    float groundY = -200.0f;    // 地面Y坐标
    float groundBounce = 0.3f;  // 地面反弹系数

    // 边界 (粒子超出边界后回收到发射器)
    float boundMinX = -500.0f, boundMaxX = 500.0f;
    float boundMinY = -300.0f, boundMaxY = 500.0f;
    float boundMinZ = -500.0f, boundMaxZ = 500.0f;

    // 全局缩放
    float worldScale = 1.0f;  // 1像素 = worldScale 米

    // 时间
    float time = 0.0f;
    float deltaTime = 0.016f;

    // 视图增量 (每帧图片拖动/缩放产生的坐标空间偏移)
    float viewDeltaX = 0.0f;
    float viewDeltaY = 0.0f;
    float viewScale = 1.0f;   // 本帧图片缩放比 (1=无缩放)
    float viewScaleY = 1.0f;  // RT高比例(独立于宽; RT宽高量化异步跳变时
                              // y须按高比跟随, 否则pin粒子纵向累计漂移)
    float viewPivotX = 0.0f;  // 缩放枢轴=旧图片中心 (粒子世界)
    float viewPivotY = 0.0f;

    // 昆虫鼠标交互: 粒子世界坐标 (原点=屏幕中心, Y轴向上)
    // attractStrength: -1~1, 负=驱散, 正=吸引, 0=无效果 (动态调制值: 含cooldown/长按渐变)
    // mouseAttractBase: 面板当前slot的|鼠标吸引|原始值 (uMouse.z归一化激活度的除数;
    //                  物理CS按粒子归属emitter的|vfxC|重建实际吸引强度 — 多昆虫发射器不互串)
    // scatterImpulse: >0 时施加径向散开冲量 (鼠标左键点击/声浪低音触发), 每帧CPU端衰减
    float mouseWorldX = 0.0f;
    float mouseWorldY = 0.0f;
    // #2503 原始(未平滑)光标世界坐标 — 泡泡/气球破裂扫掠轨迹专用:
    // 平滑pos(τ=18ms)快扫时滞后/削角, 命中链必须与物理光标路径1:1。
    // (uMouse.xy仍为平滑值, 供吸引/驱散力; 两链各自独立)
    float cursorRawX = 0.0f;
    float cursorRawY = 0.0f;
    // 翻转显示下内容层鼠标镜像 — 本系统世界域的镜像轴X
    // (主系统world原点=图像中心→轴0; FS系统原点=窗口中心→轴=图像中心偏移×k)。
    // 真实鼠标已在env构建侧(particle_ui)按屏幕坐标镜像; 此字段仅供
    // uMouse调试覆盖在upload消费时做同一镜像(保持"注入=视觉位置"语义)。
    bool mouseFlipH = false;
    float mouseFlipAxisWorldX = 0.0f;
    float attractStrength = 0.5f;   // 默认0.5吸引
    float mouseAttractBase = 0.2f;  // 默认昆虫面板|vfxC|=0.2
    float scatterImpulse = 0.0f;    // 瞬时散开冲量 (CPU端每帧×0.85衰减)
    bool mouseInside = false;       // 鼠标是否在粒子画面区域内
    // 鼠标吸引/驱离影响半径倍率 — CS端 influenceR×此值。
    // 主系统(图片粒子)恒1.0(零回归); FS全屏粒子系统世界=窗口(常远小于用户
    // 放大图片的AABB), 半径体感太小 → FS设2.0放大 (renderFsToPixels)。
    float mouseRadiusScale = 1.0f;
};

// ============================================================================
// 粒子系统状态
// ============================================================================
struct SystemStats {
    int activeParticles = 0;
    int maxParticles = 0;
    float avgLife = 0.0f;
    int emitAccumulator = 0;  // 发射累积器 (浮点→整数)
};

// ============================================================================
// 纯GPU粒子系统接口
// ============================================================================
class ParticleSystem {
public:
    ParticleSystem() = default;
    ~ParticleSystem();

    // 初始化GPU资源 (在渲染上下文创建后调用)
    // maxParticles: 固定启动容量 (默认 1M); 运行时不再动态扩/缩
    bool init(int maxParticles = 1048576);
    void shutdown();

    // 动态扩/缩已禁用 (no-op); 保留接口兼容
    bool ensureCapacity(int minParticles);
    bool shrinkCapacity(int targetParticles);
    // 由发射器配置估算所需容量 (仅诊断)
    int recommendedCapacity() const;
    int getMaxParticles() const { return maxParticles_; }

    // 添加发射器, 返回发射器ID
    void killAllParticles();  // 杀死所有活跃粒子, 重建空闲列表
    int addEmitter(const EmitterConfig& config);

    // 移除发射器
    void removeEmitter(int id);
    void clearEmitters();

    // 获取发射器配置 (可修改)
    EmitterConfig& getEmitter(int id) { return emitters_[id]; }
    int getEmitterCount() const { return (int)emitters_.size(); }
    // #2654按需门: 是否有活发射器(type>=0, 死槽不算) — 粒子真要渲染才付GPU物化账
    bool hasLiveEmitters() const {
        for (const auto& e : emitters_) if (e.type >= 0) return true;
        return false;
    }
    // (#2281 I8) 发射器集合代际: add/remove/clear/set 时递增 — 外部(aq粒子
    // 档位)检测 emitters 重建(sidecar重载/场景重置)后重应用降档配额,
    // 否则新 emitter 的 maxParticles=sidecar 原值永不被降档(xin S2 实测
    // active=300 恒饱和, I3b 失效根因)。用户拖滑条改单个 max 不增代
    // (用户意图优先于档位缩放)。
    uint32_t emittersEpoch() const { return emittersEpoch_; }
    uint32_t emittersEpoch_ = 0;
    // 活跃发射器检查 — removeEmitter只标记type=Count不清槽, getEmitterCount
    // 恒含墓碑; 本方法只认有效type+正发射率 (FS整帧渲染门控消费)
    bool hasActiveEmitters() const {
        for (const auto& em : emitters_)
            if (em.type >= 0 && em.type < kMaxParticleTypes && em.emitRate > 0.0f) return true;
        return false;
    }
    // 存量活粒子或Lua出生类型在场: spawn_batch出生的类型无发射器,
    // 渲染门控若只认emitter会整体跳过pass="粒子在而不显示"
    bool hasRenderableParticles() const {
        return stats_.activeParticles > 0 || luaSpawnTypeMask_ != 0;
    }
    // (#2804) 最近一次render()的RT内容标志(空转帧=false: 雨未画+mesh/bb零
    // 活+无lua管线 → RT全透明) — overlay合成端(涟漪后blit/海洋后水面重绘)
    // 空载跳过的门控源; 60Hz节流跳帧时保持上帧值(纹理同样保帧, 语义一致)
    bool lastRenderHadContent() const { return lastRenderHadContent_; }
    bool lastRenderHadContent_ = false;
    // 保存/恢复全部发射器 (用于 renderSingleParticleToPixels 内部状态隔离)
    std::vector<EmitterConfig> getEmitters() const { return emitters_; }
    void setEmitters(const std::vector<EmitterConfig>& ems) {
        emitters_ = ems;
        emitterFreeList_.clear();
        ++emittersEpoch_;
        dbgPrint("[aqDiag] setEmitters(%zu) epoch→%u\n", ems.size(), emittersEpoch_);
    }

    // 设置环境参数
    void setEnvironment(const Environment& env) { env_ = env; }
    Environment& getEnvironment() { return env_; }

    // (#2919) 电场空气湿度 0~1 — 天空天气云覆盖率/云层密度/全屏雨强度单源合成
    // (weather::params()直读, 无跨模块注入); 上传 PhysicsParams.uHumidity(CS)
    // 与 ParticleBBFSParams.uFieldHumidity(FS), 电场电离放电判定消费
    float computeAirHumidity() const;

    // 设置屏幕尺寸 (用于渲染投影)
    void setScreenSize(int w, int h) {
        screenW_ = w;
        screenH_ = h;
    }
    // #2420/#2422 全屏光照域: 能量RT=全屏尺寸; off=图片域→屏幕域仿射平移
    // (offX=图片中心px-屏幕中心px, offY=屏幕中心行-图片中心行 — NDC-y向上
    // 翻转); k=缩放(图片AABB_px/粒子RT_px, RT量化/降采样拉伸还原) — 光照
    // quad贴图片内容, 拖动/缩放跟随(全屏后处理语义, 勿被粒子RT/overlay裁剪)
    void setLightDomain(int fw, int fh, float offX, float offY, float scaleX = 1.0f,
                        float scaleY = 1.0f) {
        lightFullW_ = fw;
        lightFullH_ = fh;
        lightOffX_ = offX;
        lightOffY_ = offY;
        lightScaleX_ = scaleX;
        lightScaleY_ = scaleY;
    }
    // #2420 主循环overlay合成后调用: 点光resolve直乘sceneTex(当帧场景,
    // 乘法blend无快照依赖); 内部按sparkVfxD_符号选照亮/遮暗blend
    void resolveLightToSceneDX();
    // FXAA后处理开关(3D渲染抗锯齿, 默认开启; FCC_FXAA=0可关)
    void setFxaaEnabled(bool on) { fxaaEnabled_.store(on); }
    bool fxaaEnabled() const { return fxaaEnabled_.load(); }
    // #2343: 查看器面板AA — beh17静态mesh域超采样倍率(1=关/2/4;
    // 旧gpuscene SSAA语义迁移, 主线程直调=owner模式同snapshotBatch)
    void setViewerAaScale(int ss);
    // #2343 内嵌HLSL(fxaa三段+box)程序族: kick后台编译完成的主线程换装
    // (blob裸指针跨线程传递, post队列保证happens-before; 幂等)
    void adoptEmbeddedProgs(void* vsB, void* fxB, void* cpB, void* bxB);
    // #2482 渲染域程序族(bb/mesh/rain三对)后台编译kick产物的主线程换装:
    // blobs[6]=[bbVS,bbPS,meshVS,meshPS,rainVS,rainPS](ID3DBlob*, 可null);
    // 运行期主线程cache-miss被#2228闸门拒绝→熔断后由后台kick自愈, 此处
    // Create*Shader换装(空槽跳过)+熔断复位。全六blob齐备才复位熔断(部分
    // 失败=源码真错, 保持熔断防每帧kick刷屏; 热重载修复走reload链)。
    void adoptRenderProgs(void* blobs[6]);
    // F#2173 gen预热: 内嵌fxaa/box同批编译落盘(与运行期同键flags=0)
    static bool precompileEmbeddedProgs();
    // 世界域查询 (world_info RPC — lua生态位布局动态适配)
    void getScreenSize(int& w, int& h) const {
        w = screenW_;
        h = screenH_;
    }
    void getWorldScreenSize(int& w, int& h) const {
        w = (worldW_ > 0) ? worldW_ : screenW_;
        h = (worldH_ > 0) ? worldH_ : screenH_;
    }
    // 设置世界屏幕尺寸(显示空间=粒子世界坐标域, 与RT尺寸分离)
    void setWorldScreenSize(int w, int h) {
        worldW_ = w;
        worldH_ = h;
    }
    // mask矩形鱼域坐标计算与mesh VS绑定(鱼透视v坐标)
    void computeFishMaskRect(float& rcx, float& rcy, float& rhw, float& rhh) const;
    void bindFishMaskRectUniforms(uint32_t program);
    // #2100 生物网格域快照 (bio_info RPC — 3D坐标对齐数据分析;
    // GL线程每帧写, 读方为分析用途容忍近似值)
    void getBioDomain(float mn[3], float mx[3], float dim[3]) const {
        for (int i = 0; i < 3; i++) {
            mn[i] = bioDomMin_[i];
            mx[i] = bioDomMax_[i];
            dim[i] = bioDim_[i];
        }
    }
    bool waterMaskActive() const {
        return waterMaskActive_ && waterMaskTex_ != 0 && waterMaskRes_ >= 8;
    }
    void waterMaskGeometry(float& cx, float& cy, float& dw, float& dh, float& cosR, float& sinR,
                           int& res) const {
        cx = waterMaskCenterX_;
        cy = waterMaskCenterY_;
        dw = waterMaskDispW_;
        dh = waterMaskDispH_;
        cosR = waterMaskCosR_;
        sinR = waterMaskSinR_;
        res = waterMaskRes_;
    }

    // 碰撞/场景折射纹理
    void setCollisionTexture(uint32_t tex) { collisionTexture_ = tex; }
    // Perlin法线贴图纹理 (TEXTURE4)
    void setPerlinNormalTex(uint32_t tex) { perlinNormalTex_ = tex; }
    // === DX11域纹理桥挂载(子任务E; F/integration调用) ===
    // GL句柄(uint32)在DX域不可用 — 实际SRV由此挂载到GPUResources桥接位,
    // render()/update()按位消费(同setCollisionTexture的非0句柄门控语义):
    //   setAtlasSrvDX        → t32 图集Texture2DArray(render域)
    //   setCollisionSrvDX    → t33场景bg(render)/t36碰撞(physics)
    //   setPerlinNormalSrvDX → t36 Perlin法线(render mesh pass)
    void setAtlasSrvDX(ID3D11ShaderResourceView* srv);
    void setCollisionSrvDX(ID3D11ShaderResourceView* srv);
    void setPerlinNormalSrvDX(ID3D11ShaderResourceView* srv);
    // === DX11域RT产出查询(F#2173: 主循环合成直通消费, 附录A#0零翻转) ===
    // 返回false=RT尚未创建(render未跑过)。outMain=主RT SRV(全粒子层),
    // outFish=鱼水下层MRT SRV(无海洋分层时nullptr), w/h=RT像素尺寸。
    // SRV生命周期归粒子系统(ensureRenderTarget尺寸变化时重建 — 调用方
    // 按指针变化重新adopt, 勿跨代缓存)。
    bool queryRenderTargetDX(ID3D11ShaderResourceView** outMain, ID3D11ShaderResourceView** outFish,
                             int* w, int* h);
    void setPixelCollisionEnabled(bool en) { enablePixelCollision_ = en; }
    // sceneUVMode: 0=全屏UV(验收棋盘), 1=图片UV(ImageArea 原图折射)
    void setSceneUVMode(int mode) { sceneUVMode_ = mode; }
    // 仅在实际上传了场景图时为 true (禁止空黑纹理被当成处处暗部)
    void setHasSceneBg(bool v) { hasSceneBg_ = v; }
    bool hasSceneBg() const { return hasSceneBg_; }
    /// 地面属性线框 mask (R8, 图片 UV); r8=nullptr 或 res<=0 → 清除
    /// uvLocal: true=粒子 FBO 即图片矩形 (ImageArea), frag 直接映射图片 UV
    void setGroundMask(const uint8_t* r8, int res, float centerX, float centerY, float dispW,
                       float dispH, float cosR, float sinR, bool uvLocal = true);
    void clearGroundMask();
    /// 水面 mask: 雨帘假水花避开此区域 (与 DX 真水波共存)
    void setWaterMask(const uint8_t* r8, int res, float centerX, float centerY, float dispW,
                      float dispH, float cosR, float sinR, bool uvLocal = true);
    void clearWaterMask();
    /// 天空/障碍 atmos mask: mode 0=关, 1=天空(云雾仅内), 2=障碍(天气效果避让)
    void setAtmosMask(const uint8_t* r8, int res, int mode, float centerX, float centerY,
                      float dispW, float dispH, float cosR, float sinR, bool uvLocal = true);
    void clearAtmosMask();
    void setImgRectFbo(float left, float bottom, float width, float height) {
        imgRectFbo_[0] = left;
        imgRectFbo_[1] = bottom;
        imgRectFbo_[2] = width;
        imgRectFbo_[3] = height;
    }
    // 图片内容矩形(居中世界系: minX,minY,w,h) — b1p钉住粒子锚点绝对定位
    // 基准 + world_info RPC暴露(lua几何同源)。居中世界系下图片恒以原点
    // 为中心 → min=(-w/2,-h/2)。w/h=cap缩放后RT内图片显示尺寸(px)。
    // zw<=1=无效(无图/全屏scope) → 钉住粒子回落增量比例法。
    void setImgContentRect(float minX, float minY, float w, float h) {
        imgContentRect_[0] = minX;
        imgContentRect_[1] = minY;
        imgContentRect_[2] = w;
        imgContentRect_[3] = h;
    }
    // #2720 世界尺度: 图片渲染高(本系统世界px, g_viewer.imgRect实时值单源;
    // imgContentRect_=RT分配尺寸受量化滞回污染, 不可用作坠速基准)
    void setWorldImgH(float h) { worldImgH_ = h; }
    const float* imgContentRect() const { return imgContentRect_; }
    void setWindowBounds(int x, int y, int w, int h) {
        winX_ = x;
        winY_ = y;
        winW_ = w;
        winH_ = h;
    }
    // 视角: 0=俯视 … 0.5=平视 … 1=仰视 (渲染 VS 绕 X 旋转)
    void setViewAngle(float a) { viewAngle_ = a; }
    float getViewAngle() const { return viewAngle_; }
    // 海洋3D对齐 (#9888): 粒子3D位置 vs 海洋水面高度 → 水下权重(渲染分层)
    //   a = (enable, camH_m, k_m/px, 0); b = (horizonV, fovV_rad, aspect, waveH_m)
    //   c = 粒子域中心px→图片UV仿射 (iuv = pos.xy·c.xy + c.zw)
    //   d = (windDirX, windDirZ, waveSpeed_m_s, mode)  浮叶漂移双模式
    //   mode<0.5 #9964 随波: 云风向单位向量×峰波相速√(gλ/2π)·waveSpeed(静风=0向量)
    //   mode≥0.5 #10284 水流: (flowX, flowZ)水流方向单位向量×flowSpeed m/s
    //        — 同时使能波面信息图采样(uOceanSurfTex 真实波高贴面)
    //   由 main_dx11 每帧计算注入 (worker GL线程消费); enable=0 → 全水上=现状
    void setOceanAlign(const float a[4], const float b[4], const float c[4],
                       const float d[4] = nullptr) {
        for (int i = 0; i < 4; i++) {
            oceanAlignA_[i] = a[i];
            oceanAlignB_[i] = b[i];
            oceanAlignC_[i] = c[i];
            oceanAlignD_[i] = d ? d[i] : 0.0f;
        }
    }
    // #15669 dump_fish 诊断: A 分流参数回显 (A.x=enable)
    void getOceanAlignDump(std::vector<float>& out) const {
        out.clear();
        for (int i = 0; i < 4; i++) out.push_back(oceanAlignA_[i]);
    }
    // #15669 dump_fish 诊断: 鱼 pass draw 链回显
    // [0]=meshCounts_[6] [1]=meshVarMaxVerts_[6] [2]=drawFishPad_
    // [3]=lastFishAlive_ [4]=meshTotalVerts_
    void getMeshDiagDump(std::vector<int>& out) const {
        out.clear();
        out.push_back(meshCounts_[6]);
        out.push_back(meshVarMaxVerts_[6]);
        out.push_back(drawFishPad_);
        out.push_back(lastFishAlive_);
        out.push_back(meshTotalVerts_);
    }
    // #10284 波面信息图注入 (DX11: dx11ocean::surfaceInfoSrv; GL域忽略;
    // nullptr=停用 → 浮叶回退解析 bob/随波漂移)。非本系统所有, 不 Release。
    void setOceanSurfSrv(void* srv) {
        if (gpu_) gpu_->extOceanSurfSrv = (ID3D11ShaderResourceView*)srv;
    }
    // #10287 海洋几何地平线 (图片v; dx11ocean::oceanHorizonV, -1=无效) —
    // 水流模式浮叶贴面锚 (B.w 保持波高单一语义, 见 decl_env_water)
    void setOceanHorizon(float v) { oceanHorizon_ = v; }
    // 昆虫展示模式: 1=单粒子展示(头向上翅膀展平居中, 仅影响炫彩蝶渲染), 0=正式飞行
    void setInsectDisplayMode(bool m) { insectDisplayMode_ = m ? 1.0f : 0.0f; }
    bool getInsectDisplayMode() const { return insectDisplayMode_ > 0.5f; }
    // 设置纹理图集UV (每次纹理更新后调用)
    void setAtlasUVs(const float* uvs, int count);
    // 槽→图集页号(sampler2DArray层; 与setAtlasUVs同索引同步)
    void setAtlasPages(const int* pages, int count);
    // #2662 槽→器物法线槽链接(-1=无; albedo槽→其专用法线图槽,
    // FS uSlotNormal[t22]按vTexIdx查表; 主/FS双系统各持一份) — 线程安全
    void setSlotNormalLink(int slot, int normalSlot);
    // === per-variant Shader 参数(Lua动态注册/修改) ===
    // 布局与 GLSL VariantParams SSBO(binding=13)严格一致:
    //   variantParams_[type*64 + variant*4*4 + i*4 + c]
    //   (i: 0=shape 1=fallA 2=fallB 3=user)
    //   shape = (mode, aspect, scale, bend); fallA = (flutterMul, tumbleMul, yawSpin,
    //   swayAmp); fallB = (swayHz, glide, dragMul, massMul);
    //   user = (lua 自由通道, 语义由 lua 注入 shader 代码定义)
    // 线程安全: 任意线程写CPU副本+置脏; GL线程帧循环消费dirty上传GPU
    void setVariantParams(int type, int variantIdx, const float shape[4], const float fallA[4],
                          const float fallB[4], const float user[4] = nullptr);
    // 从 ParticleRegistry 快照全量初始化(粒子系统 init 后调用一次; 零回归默认)
    void initVariantParamsFromRegistry();
    // 最近一次 shader 热重载(含 Lua 注入)编译成败 — lua 注入后轮询验证
    bool lastShaderReloadOk() const { return lastReloadOk_.load(); }
    // #2482 后台重编busy查询(单粒子渲染导出等待编译完成用)
    bool reloadBusy() const { return reloadBusy_.load(); }
    // 最近一次编译失败的驱动 infoLog(空串=无错误) — RPC particle/info
    // 的 shader_reload_error 字段输出(编译失败原因不只走dbgPrint调试器通道)
    std::string lastReloadError() const {
        std::lock_guard<std::mutex> lk(reloadErrMu_);
        return lastReloadError_;
    }
    void setReloadError(const std::string& e) {
        std::lock_guard<std::mutex> lk(reloadErrMu_);
        lastReloadError_ = e;
    }
    // 清除火焰粒子 — 发射器销毁/隐藏时CPU置标志, 物理CS对type=10置life=0
    void killFireParticles();
    // 清除指定类型的所有粒子 (下一帧物理CS置life=0) — 参数变更即时重发射;
    // 水波(t15)/雨(t7)无持久粒子状态, 调用无效果
    void killTypeParticles(int typeIdx);
    // 升档即时补满(#2281): 下一帧uploadEmitterData对活发射器一次性
    // emitThisFrame=cap — GPU侧配额(emitterAlive<max)自动截断到缺口,
    // 只补缺不超发。切档体验: 降档清场后升档粒子瞬时回位, 不再按
    // 发射率慢慢挤(循环切档时鸟/叶长期稀疏="只显示部分种类"的根因)。
    // 任意线程安全(原子标志, owner线程消费)。
    void requestRefillBurst() { refillBurst_.store(true); }
    std::atomic<bool> refillBurst_{false};
    // === Lua精确出生/标签击杀/生物网格信息 ===
    // 批量精确出生(任意线程): items每项20f=(x,y,z,size, vx,vy,vz,life,
    // type,variant,emitter,tag, pin,hue,light,备用0, fx1,fx2,fx3,fx4);
    // type需已register_type(uTypeVariantCount门控); staging后owner线程
    // update在physics前dispatch cs_lua_spawn; 单批≤2048, 多批自动拆分排队。
    // 返回排阂数(超容丢弃计负)。
    int setLuaSpawnBatch(const std::vector<float>& items);
    // Lua快照批(渲染层数据纯函数化): clearTypes的staging旧项剔除+
    // kill队列同type项剔除+kill重发取消(防重发杀新块), 批前插staging
    // (优先消费); Pass0b消费时先cs_lua_clear逐type清场(死态+orphan→
    // 同帧physics统一回收)再cs_lua_spawn写批 = 同帧原子"清+写"。
    // 返回排阂数。
    int snapshotBatch(const std::vector<float>& items, const std::vector<int>& clearTypes);
    // spawn_batch出生类型渲染掩码: typeMask按emitters构建,
    // 无emitter类型须由此并入(否则渲染pass跳过); killAll/killType清位
    uint64_t luaSpawnTypeMask_ = 0;
    // 标签击杀(下一帧physics uLuaKillTag脉冲): 命中=(type匹配 &&
    // (粒子extra3.x & mask) == (tag & mask)) — b1p钉住/c2普通双路径消费;
    // 每帧最多消费kLuaTagBatch条+空闲重发, 队列上限64。
    // 返回排队条数(0=队列满被丢弃, 调用方可感知降级)。
    static constexpr int kLuaKillBatch = 8;  // 每帧消费kill脉冲上限
    // exGen: 排除代(0..15, 255=无) — 命中块gen位==exGen跳过
    // spawnSeq: 出生批水位(0=无依赖) — 关联出生批消费后才生效
    int killTagged(int type, uint32_t tag, uint32_t mask, int exGen = 255, float spawnSeq = 0.0f);
    // 标签批量变换: 命中同kill —
    // pos.xy = pivot + (pos.xy - pivot)*scale + delta; size *= sizeScale。
    // b1p钉住粒子在physics CS消费(uLuaMove), bio网格下帧自动重占格。
    // spawnSeq=出生批水位(引擎消费move前须已消费≥此序出生批, 0=无依赖)。
    // 返回排队条数(0=队列满被丢弃)。
    int moveTagged(int type, uint32_t tag, uint32_t mask, float dx, float dy, float scale, float px,
                   float py, float sizeScale, float spawnSeq = 0.0f);
    // Lua活粒子属性批更新(set_state RPC): items每条12f =
    // match vec4(type, tag, 0, 0) + attrs vec4(variant, hueEnc, light, pin)
    // + attrs2 vec4(alpha, 0, 0, 0); 命中=(typeColor.x==type &&
    // uint(extra3.x)==tag) → 原地窄写variant(own-domain texIdx)/hue/
    // light/pin(0非钉/1,2钉住编码10,11/3休眠12)/alpha(extra.x=渲染
    // vColor.a); 各字段-1=不改。长寿粒子数据驱动重绘(零kill零respawn);
    // 单批≤2048条, 每帧消费一批, 队列上限16批(溢出整批丢弃返回0)。
    int setStateBatch(const std::vector<float>& items);
    // 生物网格信息(bio_grid_info RPC): 主/FS系统同源; enabled=任一emitter
    // behaviorOf==6(与uBioGrid.x同判据, owner线程读emitters_)
    struct BioGridInfo {
        bool enabled = false;
        float dim[3] = {0, 0, 0};   // nx,ny,nz
        float min[3] = {0, 0, 0};   // 域下界
        float max[3] = {0, 0, 0};   // 域上界
        float cell[3] = {0, 0, 0};  // 格步长
        float cellDiag = 0.0f;      // 格对角线长
    };
    BioGridInfo getBioGridInfo() const;
    // === Lua自注册渲染/计算管线(xgl域) — owner线程GL操作,
    // update末CS dispatch/render末实例化绘制(lua_pipeline.h) ===
    LuaPipelineSet& luaPipelines() { return luaPipelines_; }
    const LuaPipelineSet& luaPipelines() const { return luaPipelines_; }
    // 清除指定发射器的所有存量粒子 (下一帧物理CS置life=0) —
    // 面板删除slot时立刻清除该slot已发射的粒子 (发射器移除只停发射不清存量);
    // addEmitter复用发射器ID时自动撤销对应待清除项, 防误杀新发射器粒子
    void killEmitterParticles(const std::vector<int>& ids);
    // 设置3D网格数据 (上传到GPU SSBO供mesh渲染)
    void setMeshData(const struct ParticleMesh* meshes, int count);
    // (#3082 P0 开图卡顿根除·两阶段化) mesh库上传异步化:
    // 阶段1(工作线程)纯CPU构建flatData/vOff/info/hull表(29MB, ~200-400ms 不阻塞主线程);
    // 阶段2(主线程帧泵)createStructBuf×4+状态表快提交(~20ms)。
    // 拷贝入参在发起线程(与mesh库更新同线程=顺序安全), 工作线程值语义零竞争。
    // 主/FS双系统共享同一blob: 主系统kick+take, FS系统同帧apply同一blob。
    // MeshUploadBlob(public嵌套类型): 值语义独立内存, 工作线程构建→主线程取用
    struct MeshUploadBlob {
        std::vector<float> flatData;    // 展开流 8f/顶点 (~29MB @867K顶点)
        std::vector<float> skinFlat;    // 蒙皮流(无蒙皮=8零占位)
        std::vector<int> vOff;          // 变体偏移表 [64×258]
        std::vector<int> info;          // meshInfo [64×4]
        std::vector<float> hull;        // hullParams快照 [64×kMaxVariantsPerType×4]
        int meshOffsets[64] = {}, meshCounts[64] = {}, meshVarMaxVerts[64] = {};
        int totalVerts = 0;
    };
    void kickMeshBlobBuild(std::vector<struct ParticleMesh> meshes);
    bool applyMeshUploadBlobIfReady();   // 主线程泵: 就绪则本系统快提交,返回本帧是否完成
    // 主线程帧泵: 就绪则取走blob(主+FS各自apply后释放); 未就绪返回nullptr
    MeshUploadBlob* takeMeshBlobIfReady();
    void applyMeshUploadBlob(const MeshUploadBlob& blob);
    // #2990 变体浮力船体包围盒 (t23) — 创建/上传 (数据源 hullParams_)
    void ensureHullBuffer();
    void uploadHullParamsDX();
    // (#2654风主令·按需) 本帧活跃发射器实际采样的atlas槽集 — 指定变体=单槽,
    // 随机模式=该类型变体域全部槽。供纹理管理器上传门过滤(未用到的槽不上传)。
    void collectAtlasSlots(std::vector<int>& out) const;
    // #2605 morph target模块(vs_morph): 声明类型的变体位图morph集
    // (blend shape: base+Δ流GPU权重混合)。targets顺序=位图变体升序;
    // 每target=展开三角形流逐顶点8float(Δpos.xyz,pad,Δnor.xyz,pad);
    // wMinMilli=权重下限千分位(emitter vfxB经[wMin,1]→[0,1]映射)。
    // GL/DX操作须owner线程(particleRunOnOwner); 线程安全(内部锁)。
    void setMorphData(int type, uint32_t variantMask, int wMinMilli,
                      const std::vector<std::vector<float>>& targets);
    void rebuildMorphGpu();   // 声明表→morphVB(t20)/morphInfo(t21)重建
    // #2654 媒体前台期让路: setMorphData只置pending(CPU声明表照常写),
    // 退出媒体后由主循环每帧泵 flushDeferredMorph() 一次性重建GPU缓冲。
    void flushDeferredMorph();
    std::atomic<bool> morphRebuildPending_{false};
    // #2605 morph target模块: per-type声明(CPU侧持久, rebuildMorphGpu消费)
    struct MorphDecl {
        uint32_t mask = 0;          // 变体位图(低16位)
        int wMin = 0;               // 权重下限千分位
        std::vector<std::vector<float>> deltas;   // 每target 8f/顶点增量流
        bool valid() const { return mask != 0 && !deltas.empty(); }
    };
    std::mutex morphMtx_;
    MorphDecl morphDecl_[64] = {};

    // GPU 骨骼: asset=null 清除该类型。root 为列主序 4x4, 空=单位阵。
    // autoPlay 由 update 推进时间; 查看器传 false, 自行 setGpuSkinTime。
    // 行为域6(鱼群/鱼类扩展)拒绝: 游动是 VS 体轴动画, 不写骨骼时钟。
    void setGpuSkin(int type, const GpuSkinAsset* asset, const float* rootColMajor, bool autoPlay);
    void setGpuSkinTime(int type, int clip, float timeSec, bool loop);
    // mesh数据链诊断 (mesh_info RPC) — C++侧元数据快照
    void debugMeshMeta(int type, int& off, int& cnt, int& varMax) const {
        if (type < 0 || type >= 64) {
            off = cnt = varMax = -1;
            return;
        }
        off = meshOffsets_[type];
        cnt = meshCounts_[type];
        varMax = meshVarMaxVerts_[type];
    }
    // GPU SSBO回读 — varOff18=meshVarOff[type*18..+17], sample8=本type首顶点2×vec4
    // 必须在owner线程(GL上下文)调用
    void debugMeshReadback(int type, int* varOff18, float* sample8);
    // 复用UBO
    void ensureUBO();

    // 每帧更新: GPU物理步进
    void update(float dt);

    // (#3320 refine3项19) update()按物理管线域拆分(纯搬运):
    void physDefragPass(bool anyFishBio);                // Pass0 freeList重建(#3323清零合并传anyFishBio)
    void luaSpawnPass();                                    // Pass0b Lua批出生
    void luaSetStatePass();                                 // Pass0c Lua属性批更新
    int  physWindowCalc(int& fwBurstCapOut);                // CS窗口快升慢降+烟花爆发预置
    dxb::EnvParams physEnvFill(float dt, int csRange);      // cbEnv填充
    dxb::PhysicsParams physParamsFill(const TypeTables& tt, bool& wmActivePhy, bool anyFishBio);
    void physDispatchPass(int csRange, bool wmActivePhy,
                          const std::function<double()>& budgetLeft,
                          const std::function<void(int)>& phMark,
                          const std::function<void(const char*)>& tTag,
                          const std::function<double()>& tMs);
    void emitPass(int totalEmit, int csRange, bool anyFishBio, bool wmActivePhy,
                  const TypeTables& tt, uint32_t emitEmitterCount, uint32_t emitMaxP,
                  uint32_t emitAliveLimit, uint32_t emitTimeSeed, float emitElapsed,
                  const std::function<double()>& budgetLeft,
                  const std::function<double()>& tMs);
    void compactSortPass(const TypeTables& tt,
                         const std::function<void(int)>& phMark,
                         const std::function<void(const char*)>& tTag);   // compact+哨兵+bitonic排序

    // compute program 预热 — 必须在**使用该GL上下文的
    // 最终线程**(主线程接入后, pumpParticleAsync stage1)调用! 实验结论:
    // 驱动SASS JIT成本是thread-local的 — 后台线程warmup(各~2.1s)对迁移后的
    // 主线程无效(首帧emit提交再付~1.9s, [upd-slow]探针实测), 且NV driver
    // cache跨进程不复用(每次启动都要付)。stage1主线程warmup一次性收取全部
    // lazy(时点=图片显示后约2s, 粒子尚未渲染), 其后首帧update零lazy。
    // 全部1-group最小dispatch对死槽零副作用(physics死槽early-return /
    // emit emitterCount=0全退 / defrag重建死槽freeList下帧Pass0重build /
    // compact死槽零输出); 1×1 R8代理mask纹理保证TEXTURE7采样路径完整JIT。
    void warmupCompute();

    // === 出图后冻结消除(Z3: phys最后提交+计时gate) ===
    // 实测: ①2s成本=phys dispatch提交后驱动的ctx内部锁工作(per-thread绑定,
    // 付过永久免费); ②提交本身免费, 但锁内任何后续GL调用(含MakeCurrent/fence/
    // flush)阻塞等待; ③DX11渲染不受GL锁影响。
    // 方案: stage1 applySettings后 warmupComputeAsync() 提交 defrag+phys
    // (phys=最后一个GL调用, 之后立即return且保持ctx current不释放), 主线程
    // 3.5s内零GL调用(stage37纯计时gate), 锁释放后收尾链(2→3→35→36)继续,
    // 粒子开跑 — 主循环全程无冻结帧; emit/compact(~0.2s)由粒子首帧付(无感)。
    void warmupComputeAsync();

    // === 分段warmup(出鱼优先) — warmup全量2.4s中phys首dispatch
    // specialization独占~2.2s; 拆开让emit/compact先热(~0.25s)即产首帧,
    // 鱼群随出图立显(静止), phys账随后付完才开始游动 ===
    void warmupComputePrePhys();   // stage=1: 基线+defrag+emit+compact (跳phys)
    void warmupComputePhysOnly();  // stage=2: 仅phys段(dispatch+glFinish ~2.2s)

    // Z6b: 置true后update()跳过phys dispatch(绑定/uniform照常, 仅跳dispatch+
    // barrier) — 配合首帧先出; physDeferred期间粒子保持emit出生位置静止
    void setPhysDeferred(bool v) { physDeferred_ = v; }
    bool physDeferred() const { return physDeferred_; }

    // === 首帧鱼立现(出生单源cs_emit) ===
    // rippleSimDeferred: 首帧跳过水面sim初始化(3程序编译+FBO) — part2再启
    void setRippleSimDeferred(bool v) { rippleSimDeferred_ = v; }
    // === GPU鱼群爆发 — CPU仅调度"本帧发射
    // 数量"(本就是CPU职责), 出生采样/水域rejection/初速全部由cs_emit单源
    // 执行(单源保证出生与水域判定同步); emit CS JIT实测仅4ms(warmup已预热)。
    // waitMask=true: 水面mask数据未就绪(waterMaskActive_=
    // false)时保留pending逐帧重试, 就绪帧才放行burst — 保证burst出生
    // 必经水域rejection; waitMask=false(场景无水面): 无mask语义=发射盒
    // 出生, 立即消费。
    void setGpuBurstPending(int n, bool waitMask) {
        gpuBurstPending_ = n;
        gpuBurstWaitMask_ = waitMask;
    }

    // 场景水面mask在路上(稍后
    // setWaterMask)时置true — 鱼类出生(常规发射+burst)冻结至waterMaskActive_
    // 激活帧, 防止发射器恢复早于mask同步造成发射域全域乱生;
    // mask激活/无水域(主线程clear侧置false)自动开闸。
    void setWaterMaskExpected(bool v) { waterMaskExpected_.store(v, std::memory_order_relaxed); }

private:
    bool physDeferred_ = false;                   // Z6b: update()跳过phys dispatch(首帧先出)
    bool rippleSimDeferred_ = false;              // Z6c-v2: 首帧跳过水面sim init
    int gpuBurstPending_ = 0;                     // GPU burst待发数(鱼群发射器)
    int burstPendingDefer_ = 0;                   // #3082: 本帧burst已请求数 —
                                                  // 发射链完整dispatch后才扣gpuBurstPending_
                                                  // (发了才扣, 未就绪/预算跳帧下帧重试)
    bool gpuBurstWaitMask_ = false;               // 等水面mask就绪再消费burst
    std::atomic<bool> waterMaskExpected_{false};  // 水面mask在路上, 冻结鱼出生

public:
    // compact分类计数异步消费 — 帧首(update提交前)调用。
    // fence非阻塞探测上一拍GPU copy, 完成才回读刷新last*Alive_; 否则零阻塞沿用旧值。
    bool tryConsumeCompactCounters();

    // 本系统是否正持有该program对象(MEM去重后主/FS共享同一对象,
    // 热重载adopt方删除前互查 — 防删掉对方仍在用的共享program)
    bool holdsProgram(unsigned int prog) const;
    // 首帧update/render分段计时一次性开关(出鱼关键路径诊断)
    bool firstFrameTimed_ = false;

    // 渲染粒子 (使用当前绑定的渲染后端)
    // textureAtlas: 纹理图集的GPU纹理句柄
    void render(uint32_t textureAtlas);
    const SystemStats& getStats() const { return stats_; }

    // 棉花白云光照方向
    void setLightDir(float roll, float pitch, float strength) {
        lightDirRoll_ = roll;
        lightDirPitch_ = pitch;
        lightDirStr_ = strength;
    }

    // GL水波折射 (鱼mode4折射直采GL自有水波模拟器, 无CPU回读)
    // main_dx11 每帧传入 dx11ripples 同源风生微波参数
    void setRippleWindParams(float persp, float perturbance, float wDirX, float wDirY, float wAmp,
                             float turbAmp, float windPhase, float turbPhase, float gustAmp) {
        ripplePersp_ = persp;
        ripplePerturbance_ = perturbance;
        rippleWindDirX_ = wDirX;
        rippleWindDirY_ = wDirY;
        rippleWindAmp_ = wAmp;
        rippleTurbAmp_ = turbAmp;
        rippleWindPhase_ = windPhase;
        rippleTurbPhase_ = turbPhase;
        rippleGustAmp_ = gustAmp;
    }
    // DX落点桥 — dx11ripples 转发钩子排队 (图片UV, v=0顶; 线段端点;
    // radiusPx/strength 为 DX 透视衰减后值)。仅排队, rippleStepSim 在 GL 上下文消费。
    void rippleQueueDrop(float iu0, float iv0, float iu1, float iv1, float radiusPx,
                         float strength);

    // #9888/#3016 水面事件源 — 物理CS触水事件(浮叶涟漪/器物升沉/陨石爆)写入
    // GPU structured buffer waterEvents(uint槽: count+256×float4); 本 SRV 交给
    // dx11ripples::setParticleWaterEvents, 由 cs_drop_events 在 GPU 展开为水波
    // 落点槽 (纯GPU: 免 staging 回读/CPU队列/drain/injectDropAt 逐落点全幅pass)。
    // kind: 1=叶族轻物(雨滴基准轻微化) 2=浮力器物(物理σ直出) 3=陨石
    void* takeWaterEventsSrv() {
        if (!gpu_ || !gpu_->waterEventsReady) return nullptr;
        gpu_->waterEventsReady = false;
        return gpu_->waterEvents.srv;
    }

    // 全局环境光颜色(图片平均色) + 环境光系数
    void setEnvAmbient(float r, float g, float b) {
        envAmbientR_ = r;
        envAmbientG_ = g;
        envAmbientB_ = b;
    }
    void setEnvAmbientCoef(float c) { envAmbientCoef_ = c; }
    float envAmbientR() const { return envAmbientR_; }
    float envAmbientG() const { return envAmbientG_; }
    float envAmbientB() const { return envAmbientB_; }

    // 昼夜/天气光照色 (#10077): 存在天空线框时 weather 派生 (强度+色调,
    // 与场景 sceneLight 同源), 粒子受光通道相乘; 无=恒等(1,1,1)零回归。
    // 主线程天气帧推进写快照, GL owner线程 render() 消费 (值平缓, 同
    // setOceanAlign 模式)。
    void setWeatherLight(float r, float g, float b) {
        weatherLightR_ = r;
        weatherLightG_ = g;
        weatherLightB_ = b;
    }
    // 只读访问 — 单粒子渲染导出(model_rpc)把主系统天气光照同步到FS实例用
    float weatherLightR() const { return weatherLightR_; }

    // #2669 烟雾3D体积云: 天空光照快照(S3 march消费)
    // #2905风主令光源规则: 有天空线框(skyEnabled)→太阳/月亮融合(白天太阳
    // 主导, 夜间月亮接管)+天空整体光照(partLight); 无天空线框→环境参数
    // 光照(面板lightDirRoll/Pitch/Str), 光源默认在图片顶部(roll=90°)。
    // 派生逻辑在 main_dx11.cpp(主/FS双系统同设)。
    void setSmokeSkyLight(const float sunDir[3], float sunI,
                          const float sunCol[3], float dayF, float flash) {
        smokeSunDir_[0] = sunDir[0];
        smokeSunDir_[1] = sunDir[1];
        smokeSunDir_[2] = sunDir[2];
        smokeSunI_ = sunI;
        smokeSunCol_[0] = sunCol[0];
        smokeSunCol_[1] = sunCol[1];
        smokeSunCol_[2] = sunCol[2];
        smokeDayF_ = dayF;
        smokeFlash_ = flash;
    }
    // #2905 烟雾环境光(uAmb.rgb): 有天空线框=天空整体光照(partLight);
    // 无天空线框=环境参数(图片平均色×环境光系数)。与weatherLight_分离
    // (那是单粒子受光乘法通道, 语义不同)。主/FS系统每帧由main_dx11设置。
    void setSmokeAmbient(float r, float g, float b) {
        smokeAmb_[0] = r;
        smokeAmb_[1] = g;
        smokeAmb_[2] = b;
    }
    // #12635-2 烟雾交互画笔强度(参照云交互#2663 cloudMouseBrush):
    // 正=鼠标划过驱散, 负=增强; UI滑条写, S2 stamp消费; Shift反转在render端
    void setSmokeBrushK(float k) { smokeBrushK_ = k; }
    float smokeBrushK() const { return smokeBrushK_; }
    // (#12811)烟雾vfx/变体直写(双系统; 见成员注释)
    // (#12902②)统一语义钳域: vfxA密度/vfxB覆盖率/vfxC变化速度均0~1.5
    // (旧烟组升腾vfxC 0~10/扩散vfxB 0~3存档值恢复时被钳到新域)
    void setSmokeVfx(float a, float b, float c, float d) {
        smokeVfx_[0] = std::clamp(a, 0.0f, 1.5f);
        smokeVfx_[1] = std::clamp(b, 0.0f, 1.5f);
        smokeVfx_[2] = std::clamp(c, 0.0f, 1.5f);
        smokeVfx_[3] = d;
    }
    void setSmokeVariantIdx(int sv) { smokeVariantSel_ = sv; }
    float weatherLightG() const { return weatherLightG_; }
    float weatherLightB() const { return weatherLightB_; }

    // 各向异性 (per-emitter, 写入所有emitter)
    void setAniso(float r, float g, float b, float strength) {
        for (auto& em : emitters_) {
            em.anisoR = r;
            em.anisoG = g;
            em.anisoB = b;
            em.anisoStrength = strength;
        }
    }
    void setNormalMapEnabled(bool e) {
        for (auto& em : emitters_)
            em.normalMapEnabled = e;
    }
    void setNormalStrength(float s) {
        for (auto& em : emitters_)
            em.normalStrength = s;
    }

    // 漂移诊断: 回读type6鱼状态, 每粒子
    // 8 floats (px,py,pz, vx,vy,vz, yaw, beatE) — 质心/速度场分析用
    int readFishStates(std::vector<float>& out, int maxN = 4096) const;

    // 生物网格统计回读 (counterSSBO[83..86], CPU每帧清零后本帧累计):
    // outStats[0]=gridless(占位失败) [1]=blocked(满格移动拒绝) [2]=eaten(被捕食)
    // [3]=slotsPeak(最大单鱼占用格数, 大鱼体轴分段指标) — 必须在owner线程
    // (GL上下文)调用 — RPC bio_stats 已路由
    int readBioStats(uint32_t outStats[4]) const;

    // ---- #2595 Phase3 金标准harness (确定性回放原点+帧末全池快照) ----
    // 仅FCC_PARTICLE_SEED/FCC_PARTICLE_DT env生效时参与; 常态零影响。
    // resetSimEpoch(): CPU两处RNG(srand/xorshift32)+env_.time+simEpoch_归零钉定
    // scheduleSimSnapshot(): 在simEpoch_==atEpoch帧末readParticlePoolDX全池→写raw
    // (32f/粒子×maxParticles), 均须owner线程调用(RPC particle.sim_snapshot已路由)
    void resetSimEpoch();
    bool scheduleSimSnapshot(long long atEpoch, const std::string& pathOut);

    // 行为域6粒子状态dump (main+FS双系统诊断; RPC fish_dump 已路由):
    // 过滤behaviorOf(type)==6(内置鱼群+动态鱼缸), 每鱼7 floats:
    // x,y,z, vx,vy,vz, size(posSize.w) — 邻近感知/逃离/群游行为分析用
    // maxScan=回读窗口上限(粒子数, 缺省8192 — 全池1M回读128MB既慢又易撞
    // rpcOnOwnerSync 10s超时)
    // extra3y=#2212航段节律槽(4=idle/5=慢游, 0/1/2/3=夺食相位);
    // extra2w=航点持有到期time(负; 事件航点=0)
    struct FishDumpRow {
        float x, y, z, vx, vy, vz, sz;
        int type;
        float tex;
        int idx;
        float life;
        float extra3x;
        float extra3y;
        float extra2w;
    };
    int readFishDump(std::vector<FishDumpRow>& out, int maxN = 512, int maxScan = 8192) const;

    // 诊断(跳变定位用): 回读全部type6鱼原始槽(每粒子32 floats,
    // [0..23]语义+尾部extra2/extra3自定义状态槽) +
    // uniform快照块 + Fish emitter参数块 — VS鱼尺寸公式全部输入单源快照。
    // 输出布局: [0]=1(版本) [1]=nFish [2]=env块起始 每鱼32f, 之后
    // env块20f(time,dt,ripplePersp,perturb,rAct,maskActive,cx,cy,dw,dh,
    // cosR,sinR,rtW,rtH,worldW,worldH,uvLocal,imgRect0..3) + [nEm] + 每
    // Fish emitter 11f(mode,px,py,pz,sx,sy,sz,viewAngle,rate,vfxE,waterFish)
    // 全池扫描诊断dump: typeFilter>=0只留该type, maxFish=返回上限,
    // nTotal(可选)=过滤后活粒子总数(不受maxFish截断, 测量无假象)
    int dumpFishDiagnostics(std::vector<float>& out, int typeFilter = -1, int maxFish = 600,
                            int* nTotal = nullptr) const;

    /// #2503 调试可视化: 轨迹环快照 — 与上传uMouseTrail严格同序
    /// (时间序[0]最老→[7]最新; out[i]={x,y, z=1有效/2链头, w=age秒};
    /// owner线程调用, t=当前墙钟秒)
    void getSweepRing(float out[8][4], double t) const;

    /// 是否存在会消费外部风(微风/声浪)的活跃发射器 —
    /// 任何类型只要微风/声浪系数>0即算消费 (雨/火焰等系数为0时自然不算)。
    /// 供 softbody_render(微风源) / airwave(声浪WASAPI捕获) 判定
    /// 纯粒子场景(云雾/烟雾等)不因无线框/水波而失去风力源。
    bool hasExternalWindConsumers() const;

    // jquery.ripples interactive: 元素内像素坐标(原点左上) + 按下态
    void setRipplePointer(float x, float y, bool inside, bool buttonDown);

    // 是否已初始化
    bool isReady() const { return initialized_; }

    /// 预编译全屏雨 shader (供 --gen-gl-shader-cache 等离线场景调用)
    void ensureRainShader();

    /// 预编译 billboard pass 渲染程序 (particle_render) — 离线gen场景
    /// 无 bb 类型发射器(4/9/10/13/16/8), render() 内懒加载不会触发 → 首跑
    /// 现场编译。与 ensureRainShader 同模式, 供 --gen-shader-cache 调用。
    void ensureRenderProgram();

    /// (#2622) 预编译独立彩虹 FS(fs_rainbow; VS共用vs_fullscreen_rain) —
    /// 供 --gen-shader-cache 等离线场景调用, 与 ensureRainShader 同模式幂等
    void ensureRainbowProgram();

    /// (#2904) 预编译镜头水滴 FS(fs_lens_rain; VS共用vs_fullscreen_rain) —
    /// 全屏雨开启时雨滴溅上镜头+滑落的屏幕空间特效。供暖机/gen调用, 幂等。
    void ensureLensRainProgram();

    /// 热重载 — 用新源码重建全部 GL program (SSBO/纹理全部保留)。
    /// 必须在持有 GL context 的线程调用。新编译失败时保留旧 program。
    void reloadPrograms();

    /// 热重载异步版(owner线程调用) — #2260: 编译移出主线程, 前台零卡顿。
    /// ⚠ 激活集推导由调用方先完成(多系统须求并集后 setActiveTypeFiles
    /// 一次 — 各系统各设会交替覆盖全局集, 后台展开源码撕裂): 单系统可
    /// 先调 activeTypeFilesForEmitters 再本API; 主/FS双系统场景统一走
    /// fccParticlesHotReloadImpl 并集路径。本API启动后台线程
    /// buildReloadProgs(纯D3DCompile零Create*, #2217线程安全), 产物暂存
    /// pendingReload_, 主线程帧驱动 ensureAdoptReloadProgs 换装。
    /// busy(上轮编译未完)=false 且不动 injectDirty(调用方保留dirty, 下轮
    /// watchdog重试, 天然退避); 提交成功=true(调用方可清injectDirty —
    /// 编译失败不自动重试, 避免编译风暴)。
    bool reloadProgramsAsync();

    /// 主线程帧驱动 — 后台编译完成则消费产物: 校验失败保留旧(错误上报);
    /// 校验通过入列 adopt_ 状态机分帧Create换装(#2233, 旧程序服役期间
    /// 每帧限额推进, 画面不冻结)。挂载点 runParticleFrameDX 首部, 须在
    /// ensureAdoptInitProgs 之前调用(共享 adopt_ 状态机)。
    void ensureAdoptReloadProgs();

    /// 发射器类型并集 → type/模块激活集推导(只读 emitters_, owner线程)。
    /// 映射表与 res/shaders/hlsl/particle/type/ 拆分模块一一对应
    /// (新拆模块必须同步维护此表)。动态注册类型(type≥Count)行为域未知
    /// → forceAll=true(调用方 setActiveTypeFiles 空集=全包含, 保守正确性)。
    ActiveTypeSet activeTypeFilesForEmitters() const;

    // 资源热重载: reloadPrograms 拆分 — 后台编译+owner换装,
    /// 编译期间粒子继续用旧 program 渲染(画面不冻结), 编毕换装毫秒级。
    /// DX11版程序集: **blob形态**(D3DCompile产物; #2228铁律: 后台线程零
    /// 设备Create* — Create*Shader与主线程Present并发在NVIDIA驱动有崩溃
    /// 路径, 故buildReloadProgs(bg线程)只产blob, adoptReloadProgs(owner
    /// 线程)才做blob→Create*Shader+换装)。
    /// #2421数据驱动: 程序集=粒子组内**已使用**的shader文件集
    /// (shaderMgr::groupSourcePaths — getSource登记即纳入跟踪), 取代
    /// 硬编码清单(漏新增shader=热重载盲区, 光照三件套
    /// vs/fs_light_resolve、fs_light_spot改后恒"内容未变"跳过的根因)。
    /// init必建核心集(10 CS+render对)由seedCore显式登记, 其余渲染域
    /// (mesh/rain/ripple/light)懒编译时自动登记 — 使用即跟踪。
    struct ReloadProgs {
        enum ShKind : uint8_t { kCs, kVs, kPs };
        struct Item {
            std::string rel;  // shader根相对路径(正斜杠, 字典序)
            ShKind kind = kCs;
            ID3DBlob* blob = nullptr;  // D3DCompile产物(所有权本结构)
        };
        std::vector<Item> items;  // 全部程序blob(组内已使用文件集)
        /// 释放全部对象并归零(失败/放弃路径; 所有权未转移产物自清)
        void release();
        /// 程序集内容签名(FNV-1a over 组内各hlsl源码, 与 dx11CompileShader
        /// 磁盘缓存内容寻址同哲学)。非空且与 progsSig_ 一致 + items空
        /// ⇒ buildReloadProgs 判定"内容未变"的跳过产物。
        std::string sig;
    };
    /// 编译全部程序 (任意持有共享 GL context 的线程; 源码经 getSourceCopy
    /// 锁内拷贝, 与主流程热重载无指针竞争)。失败返回 false (产物内部自清)。
    /// mesh/rain/ripple 可选程序按当前系统状态决定是否构建(标志读取良性)。
    /// 入口先比对内容签名, 与已采纳集一致时零成本跳过(免13×磁盘
    /// bin读+glProgramBinary+换装) — 启动期 init泵/stage泵/热重载派发对
    /// 同一注入的多重触发在此收敛为一次真实构建。
    bool buildReloadProgs(ReloadProgs& n);
    /// 换装 (仅粒子owner线程): 全部有效→采纳新/删旧; 任一无效→保留旧并
    /// 置 lastReloadOk_=false + 编译错误。n 内对象所有权转移(成功)或自清(失败)。
    /// #2228铁律: 内部做 blob→Create*Shader+换装 — 必须owner(主)线程调用
    /// (Create*Shader与Present并发在NVIDIA驱动有崩溃路径)。
    void adoptReloadProgs(ReloadProgs& n);
    /// init线程产出的程序集blob在主线程换装(#2228铁律: init后台线程
    /// 只D3DCompile产blob, Create*Shader归主线程)。主线程帧驱动入口
    /// (runParticleFrameDX首部)每帧调用: pendingAdoptInit_ 非空→adopt
    /// (Create×23+swap, 毫秒级一次性); 已消费/未就绪零成本查询返回。
    /// 返回true=有就绪程序集(含换装期仍在役的旧集); false=无就绪集(首次
    /// init换装中/换装失败且无旧集, 本帧跳过粒子dispatch)。
    bool ensureAdoptInitProgs();

    /// (#2669) 烟雾3D体积云资源幂等重建(aq档位/域尺寸变化触发; 失败置
    /// smokeCloudBroken本运行禁用) — render端管线块消费
    bool ensureSmokeCloudRT();

    /// base 形态程序集构建(静态, 不依赖系统实例状态) — 用
    /// getSourceCopyBase 的源码(无注入拼接)构建全量粒子程序(核心8+render+
    /// mesh+rain+ripple, 覆盖 serve 窗口内全部可能懒加载形态)。已编内容
    /// 寻址缓存全 HIT 零成本。成功 ⇒ 快照可安全推进到当前真实源码(下次
    /// 启动 serve 即最新版秒显直达, 免"旧秒显→后台12s冷编→换装"窗口)。
    /// 须持共享 GL context 线程调用(热重载 bg GL 线程)。失败返回 false
    /// (快照不推进, 下次启动自动重试)。
    /// (#2661) fullSet=true 枚举升级为 fpk/磁盘文件全集(∪懒登记) — 懒登记
    /// 是"运行期用过才登记"子集, gen 暖机链的 render 帧驱动无法触发 mesh
    /// 渲染族(uber/宿主对)懒加载(mesh 粒子异步就绪) → xin 实测安装后首启
    /// 主线程现场编 150~210KB 大源 4 条(冷 D3DSCache 时驱动 ISA 分钟级)。
    /// gen/arm 空闲补编传 true 结构性保证"粒子组任何文件 ⊆ 安装缓存";
    /// 运行期 init/热重载(buildReloadProgs)不传=保持懒登记子集(重建最小)。
    static bool buildBaseProgramSet(bool coreOnly = false, bool parallel = false,
                                    bool fullSet = false);
    /// F#2173: 注入版程序集预编(静态, gen-shader-cache预热) — 与
    /// buildReloadProgs 同键(getSourceCopy注入拼接; 已注册snippet注入时
    /// 产出注入版缓存条目, 未注册时与base版同键幂等)。任意线程,
    /// 无D3D设备需求(纯D3DCompile+缓存落盘)。失败返回false。
    /// coreOnly=true 跳过 mesh 渲染对(vs/fs_particle_mesh, 141KB+167KB
    /// 源码量大头) — 核心子集(gen =core 调试用): 场景无 FBX mesh 粒子,
    /// 运行期 wantMesh 时按需现编(后台线程+内容寻址缓存)。
    /// parallel=true gen编译段内部并行(#2260): 源码串行收集后多线程
    /// D3DCompile(parallel=true走#2349并行helper), 运行期调用方不传=串行。
    /// (#2661) fullSet 见 buildBaseProgramSet(同语义, gen/arm 补编传 true)。
    static bool precompileInjectedSet(bool coreOnly = false, bool parallel = false,
                                      bool fullSet = false);

    /// 注入版程序集缓存探测(#2547) — 与 precompileInjectedSet 完全同款
    /// 源码收集(psrcCopy注入拼接+物种宏+pickActiveVariant变体回退), 对
    /// 最终 (src, entry, target, flags, macros) 逐条 dx11ShaderCachePeek。
    /// 全命中=true: init 可跳过 base-first 抑制直达注入版(缓存必热,
    /// 编译耗时与 base 版相同, 且省去 init 后的注入版重建+换装);
    /// 任一 miss=false: 走 base-first 两阶段(防改注入后冷编译卡启动)。
    /// 任意线程, 无设备需求, 零编译零落盘(纯探测)。
    static bool injectedSetCacheHot(bool coreOnly = false);

    /// 水波sim预创建 (shader binary加载+FBO/纹理) — 收尾分帧期调用,
    /// 避免首帧render内惰性创建时与大atlas上传叠加成秒级冻结帧
    void ensureRippleSim();

    // 粒子轨迹记录器(通用调试API): update()尾部分隔采样SSBO, 帧流=
    // [tSec, n, n×28f](pos3/vel3/yaw/beatE/roll/size/life/seed/variant/type/
    // slot/yawEMAcos/shape/yawEMAsin/initLife/hueCode/alignDeg水平夹角/spd3/
    // yawEMAdeg/pitchEMA/renderAlignDeg=真实渲染朝向(Ry·Rx(-Z))与速度3D夹角/
    // extra2.x/extra2.y/extra3.w)。
    // lua/HTTP: particle.track_start/track_stop/track_status/track_export。
    // typeFilter=-1=全部类型; 记录在owner线程(GL上下文)执行。
    bool trackStart(float intervalSec, float maxSec, int typeFilter, int maxFrames);
    bool trackStop();
    bool trackStatus(int& frames, float& elapsedSec, bool& active) const;
    bool trackExport(std::vector<float>& out, int& frames) const;
    void trackSample();  // update()尾调用(owner线程)

private:
    // 轨迹记录器状态
    bool trackActive_ = false;
    float trackInterval_ = 0.1f;
    float trackAccum_ = 0.0f;
    double trackElapsed_ = 0.0;
    float trackMaxSec_ = 60.0f;
    int trackTypeFilter_ = -1;
    int trackMaxFrames_ = 600;
    int trackFrames_ = 0;
    std::vector<float> trackData_;

    bool initialized_ = false;
    int screenW_ = 1920, screenH_ = 1080;
    // #2420 全屏光照域(能量RT全屏尺寸+粒子域中心→全屏中心偏移px)
    int lightFullW_ = 1920, lightFullH_ = 1080;
    float lightOffX_ = 0.0f, lightOffY_ = 0.0f;
    float lightScaleX_ = 1.0f, lightScaleY_ = 1.0f;  // #2422 图片域→屏幕域缩放
    // 世界屏幕尺寸(显示空间, 粒子世界坐标域) — 与RT尺寸分离:
    // Z6c渲染路径把screenW_覆写成RT尺寸(图片AABB量化≈1024×704), 但uCollision
    // /mask采样等是世界空间语义 → pxS速度缩放/半对角wrap全被缩小3.8×(4K下
    // 鱼速只剩27%)。worldW_≤0时回退screenW_(兼容)。
    int worldW_ = 0, worldH_ = 0;
    float viewAngle_ = 0.5f;               // 0=俯视 … 0.5=平视 … 1=仰视
    float insectDisplayMode_ = 0.0f;       // 1=单粒子展示模式(仅炫彩蝶头向上展平居中), 0=正式飞行
    float oceanAlignA_[4] = {0, 0, 0, 0};  // 海洋3D对齐 (#9888) 见 setOceanAlign
    float oceanAlignB_[4] = {0, 0, 1, 0};
    float oceanAlignC_[4] = {0, 0, 0.5f, 0.5f};
    float oceanAlignD_[4] = {0, 0, 0, 0};  // #9964 (云风向xy单位, 峰波相速m/s, 0)
    float oceanHorizon_ = -1.0f;           // #10287 海洋地平线v(-1=无效)
    // #9888 水面事件队列 (GL owner线程render()写 / 主线程drain读)
    // (#3016) 水面事件CPU队列已删 (pendingWaterDrops_/waterDropMtx_) —
    // waterEvents 由 GPU cs_drop_events 直读展开

    // === #2073/#9361: 鱼群取景与生物网格域 ===
    // 内置鱼群(type=Fish槽)且发射位置=全图(0)/全屏(5)在场 → 生物网格
    // x/y域收紧到±RT×0.94(出生/目标/网格同源; z=env深度带), VS相机后移
    // z上界(1:1平面推至域最近端) → 鱼活动范围投影恒在图片/屏幕内。
    // 维度xy按域长宽比, z=min(nx,ny), 总格数守恒≤64³(SSBO不扩容);
    // 维度跳变时清零bio grid(旧owner索引按旧布局编码=错格)。
    float fishCamBack_ = 0.0f;                 // 相机后移量(0=无全图/全屏鱼)
    float bioDim_[3] = {64.0f, 64.0f, 64.0f};  // 每轴格数(nx,ny,nz)
    float bioDomMin_[3] = {0.0f, 0.0f, 0.0f};  // 收紧后网格域下界
    float bioDomMax_[3] = {0.0f, 0.0f, 0.0f};  // 收紧后网格域上界
    void computeFishDomain();                  // 每帧bio上传前计算(GL线程)
    void clearBioGridLocked();                 // bioCells+bioOwnerN整块清零(GL线程)

    // 发射器列表
    std::vector<EmitterConfig> emitters_;
    std::vector<int> emitterFreeList_;

    // 环境
    Environment env_;
    // #2503 鼠标扫掠轨迹环 (泡泡/气球b2b_pop破裂判定, #2483/#2491旧环彻底重写) —
    // 仅owner线程update()访问。设计要点(根治快扫漏判/海洋视角错位):
    //   - 采样=raw光标(env_.cursorRawX/Y, 非平滑), 每渲染帧一点, 相邻点
    //     GPU连线成连续扫掠路径 — 任意速度无采样死角;
    //   - 记录域=粒子物理边界矩形(bound±pad, 非scope) — 边界外飘浮粒子
    //     (海洋场景/±15%margin)同样可命中;
    //   - 链断仅两种: 时间间隙>0.25s(掉帧/出界停留)或跳变>2500px(绝对瞬移)
    //     — 真实连续快扫(硬甩250px/帧级)不断链(旧版220px/帧断链=快扫
    //     漏判根因), 链头标记GPU不跨链连线(防幻影扫段);
    //   - 老化=绝对墙钟(steady_clock秒, 早退帧不参与累计dt不脏数据),
    //     GPU新鲜期0.35s。
    struct SweepSample {
        float x = 0.0f, y = 0.0f;    // 世界px(≡pos.xy域)
        bool chainHead = false;      // true=断链后新起点(GPU不与前一采样连线)
        double t = 0.0;              // 记录时刻(steady_clock秒)
    };
    SweepSample sweepRing_[8];
    int sweepHead_ = 0;              // 下一写入槽
    double sweepLastRecT_ = 0.0;     // 上次记录时刻(0=无; 采样去重/断链检测)
    float sweepLastX_ = 0.0f, sweepLastY_ = 0.0f;  // 上次记录位置(跳变检测)
    bool sweepHadPrev_ = false;      // 是否已有历史记录(断链检测)
    bool sweepLastMd_ = false;       // 上次记录是否来自E2E调试注入(md激活
                                     // 首点与真实光标链断开, 防幻影连线)

    // 统计
    SystemStats stats_;

    // 每类型特效参数 (由发射器上传, 渲染/物理着色器读取)
    // [kMaxParticleTypes] — 含动态注册类型; 上传索引=行为域(别名查表)
    float typeVfx_[kMaxParticleTypes][4] = {};
    // 流光(Spark)当前亮度vfxD聚合(存活发射器最新值, resolve uMode正负判定)
    float sparkVfxD_ = 0.5f;
    // per-type 光照参数 (由发射器上传, 渲染着色器读取)
    // 每个type一个entry: [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
    float typeLight_[kMaxParticleTypes][4] = {};
    // per-type 各向异性/法线参数 (由发射器上传, 渲染着色器读取)
    // [anisoR, anisoG, anisoB, anisoStrength]
    float typeAniso_[kMaxParticleTypes][4] = {};
    // per-type 法线贴图参数: [normalMapEnabled(0/1), normalStrength, breezeScale, airwaveScale]
    float typeNormalWind_[kMaxParticleTypes][4] = {};
    // per-type 像素碰撞标志 (由发射器上传, CS物理着色器读取)
    // 任一该类型emitter启用像素碰撞 → 该类型粒子执行像素碰撞
    float typePixelCollision_[kMaxParticleTypes] = {};
    // per-type 星尘开关 (由发射器上传, CS物理着色器读取)
    float typeStardust_[kMaxParticleTypes] = {};
    // 本帧上传到 emitterSSBO 的发射器条目数 (per-emitter风场有效上界)
    int emitterWindCount_ = 0;

    // ========================================================================
    // GPU资源 — DX11域完整定义(particle_system_dx11.cpp 实现 init/shutdown;
    // 子任务E的 particle_system_dx11_render.cpp 直接访问 render-side 段)。
    // 缓冲视图契约见 particle_dx11_bindings.h(与hlsl头部注释互为镜像)。
    // ========================================================================
    struct GPUResources {
        // 惯用组合: buffer + 按需SRV/UAV视图(Buf::release统一释放)
        struct Buf {
            ID3D11Buffer* buf = nullptr;
            ID3D11ShaderResourceView* srv = nullptr;
            ID3D11UnorderedAccessView* uav = nullptr;
            void release();  // 释放全部对象并归零
        };
        int maxParticles = 0;
        bool initialized = false;

        // ---- 计算管线缓冲 (t/u槽位见 bindings 表2A/2B) ----
        Buf particles;  // 粒子池 128B×N; SRV=stride128 Particle / srvFloat=stride4
        ID3D11ShaderResourceView* particleSrvFloat =
            nullptr;           // t0 VS直读(RAW视图, ByteAddressBuffer按字节寻址 base=pi*32*4B)
        Buf freeList;          // uint[N] (逆序初始化: [0]=N-1)
        Buf counters;          // uint[506] (字段偏移见 dxb::kC*)
        Buf emitters;          // EmitterGPU[64] stride224 (稳定槽位)
        Buf slotEpochs;        // uint[N] (单调递增永不清零)
        Buf varParams;         // float4[64×256×4] t13/u5 (per-variant参数)
        Buf meshIdx;           // uint[N] t6 (mesh pass活粒子索引)
        Buf bbIdx;             // uint[N] t8 (billboard索引)
        Buf hailIdx;           // uint[N] t9 (冰雹专属)
        Buf fishIdx;           // uint[N] t10 (鱼群专属)
        Buf flakeIdx;          // uint[N] (#2527 雪flake专属, t8 hv0-3 billboard)
        // #2597 B1: per-mesh-type四域并置单buffer(uint[4N]: bird[0,N)/
        // insect[N,2N)/paper[2N,3N)/smoke[3N,4N)) — D3D11 CS 5_0 UAV上限
        // 8个, 4列表不能各自独立UAV → 并置+FirstElement段视图(与独立
        // 列表语义等价); srv/uav段视图=各域draw(sort)绑定用
        Buf typeIdx;           // 整buf(compact/fill绑u7/u6)
        ID3D11ShaderResourceView* typeIdxSrv[4] = {nullptr, nullptr, nullptr, nullptr};
        ID3D11UnorderedAccessView* typeIdxUav[4] = {nullptr, nullptr, nullptr, nullptr};
        Buf aliveCounter;      // uint[16] t7 (mesh/bb/hail/fish/flake/bird/insect/paper/smoke alive, #2597 B1 stride36)
        bool waterEventsReady = false;
        Buf waterEvents;       // uint[4+256*4] (#9888 触水事件: count + float4位型)
        Buf luaSpawnStage;     // RAW 16+2048×80 (binding17 staging)
        Buf luaSetStateStage;  // RAW 16+2048×48 (binding18 staging)
        Buf bioGrid;           // uint[262144*8 + N*8] (bioCells[c*8+i]+owner区;
                               //  A/B定稿RWStructuredBuffer<uint>统一u7)
        Buf physState;         // (#2595拆分§4.3) PhysStateGpu[N] stride200 全零初始化
                               //  (仅UAV+SRV; u3槽绑定; FS双实例=init(maxP)参数化天然覆盖)
        Buf meshVerts;         // float4[] t4 (mesh顶点流)
        Buf meshInfo;          // int4[64] t5 (offset/count/变体模式/uvRaw)
        Buf meshVarOff;        // int[64*258] t11 (非均匀变体偏移表)
        Buf morphVB;           // float4[] t20 morph增量流(#2605 vs_morph)
        Buf morphInfo;         // int4[128] t21 morph声明表(A/B行×64类型)
        struct SkinGpu {
            Buf nodes, meshes, keys;
        };
        SkinGpu skinGpu[kMaxParticleTypes];
        Buf skinVB;      // t19 全局蒙皮流 (2×float4/顶点)
        Buf skinWorlds;  // CS 节点世界矩阵 UAV (4×float4/节点)
        int skinWorldCap = 0;
        ID3D11Texture2D* boneTex = nullptr;
        ID3D11ShaderResourceView* boneSrv = nullptr;
        ID3D11UnorderedAccessView* boneUav = nullptr;
        int boneTexW = 0;
        ID3D11Buffer* cbSkinVS = nullptr;
        ID3D11Buffer* cbSkinCS = nullptr;
        ID3D11ComputeShader* csSkin = nullptr;
        bool csSkinTried = false;
        Buf atlasPages;  // int[512] t14 (槽→页号; render消费, 子任务E)
        Buf slotNormal;  // int[512] t22 #2662 (槽→器物法线槽; render消费)
        Buf hullParams;  // float4[64*256] t23 #2990 (变体浮力船体包围盒; cs_physics消费)
        // (#3298 refine3项15) 电场槽位紧凑索引表: RW列表+计数counter缓冲
        Buf fieldList;       // uint[N] t51 (cs_phys_field_list append构建)
        Buf fieldListCount;  // uint[1] t52 (append计数, 显式counter)

        // ---- 常量缓冲 (b0=Env; b1=各shader Params, 结构见 bindings 2C) ----
        ID3D11Buffer* cbEnv = nullptr;           // b0 (EnvParams, 832B)
        ID3D11Buffer* cbPhysics = nullptr;       // b1 cs_physics
        ID3D11Buffer* cbEmit = nullptr;          // b1 cs_emit
        ID3D11Buffer* cbDefrag = nullptr;        // b1 cs_defrag
        ID3D11Buffer* cbLuaClear = nullptr;      // b1 cs_lua_clear
        ID3D11Buffer* cbLuaSpawn = nullptr;      // b1 cs_lua_spawn
        ID3D11Buffer* cbLuaSetState = nullptr;   // b1 cs_lua_setstate
        ID3D11Buffer* cbCompact = nullptr;       // b1 cs_compact
        ID3D11Buffer* cbSort = nullptr;          // b1 cs_mesh_sort/cs_bb_sort共用
        ID3D11Buffer* cbFillSentinel = nullptr;  // b1 cs_fill_sentinel
        ID3D11Buffer* cbFieldList = nullptr;     // b2 cs_phys_field_list (容量守卫)

        // ---- 计算着色器 (D域; 源自 hlsl/particle/cs_*.hlsl) ----
        // (#2595拆分/#2587收官) 物理8单元 csPhys[pre|bird|fish|insect|mid|vol|fw|post]
        // (顺序=每帧dispatch序§4.2; 表kPhysUnitRel见dx11.cpp) — 唯一路径
        // (#2919)light单元随闪电类别删除(电场模拟并入post/species/field.hlsl)
        // (旧单体cs_physics.hlsl已退役#2587: include全物种段的双宿主=热重载
        // 巨无霸重编根因, 金标准通过后回退通道拆除)
        ID3D11ComputeShader* csPhys[8] = {};
        // (#3298 refine3项15) 电场索引表构建CS (物理8单元前独立dispatch)
        ID3D11ComputeShader* csFieldList = nullptr;
        // (#2597拆分§3.1) 发射7单元 csEmitUnit[gen|spark|bird|fish|snow|fire|fw]
        // (顺序=每帧dispatch序; 表kEmitUnitRel/行为域kEmitUnitBehavior见
        // dx11.cpp) — 唯一路径(旧单体cs_emit.hlsl已退役#2587, 同上);
        // gen=通用域(无type/片段类型+动态own-domain), 其余=行为域特化
        ID3D11ComputeShader* csEmitUnit[7] = {};
        ID3D11ComputeShader* csDefrag = nullptr;
        ID3D11ComputeShader* csLuaSpawn = nullptr;
        ID3D11ComputeShader* csLuaClear = nullptr;
        ID3D11ComputeShader* csLuaSetState = nullptr;
        ID3D11ComputeShader* csCompact = nullptr;
        ID3D11ComputeShader* csMeshSort = nullptr;
        ID3D11ComputeShader* csBbSort = nullptr;
        ID3D11ComputeShader* csFillSentinel = nullptr;
        ID3D11ComputeShader* csZeroFill = nullptr;  // 内嵌清零CS(glClearBufferSubData等价)
        // (#2345) 128B槽版 — 粒子池stride128结构化UAV的元素单位=块序号,
        // uint版对其FirstElement/NumElements单位错位(越界E_INVALIDARG)
        ID3D11ComputeShader* csZeroFill128 = nullptr;

        // ---- #2669 烟雾3D体积云 (S1 splat CS / S2 merge CS / S3 march+up PS) ----
        ID3D11ComputeShader* csSmokeSplat = nullptr;   // S1: 粒子→3D网格原子累加
        ID3D11ComputeShader* csSmokeMerge = nullptr;   // S2: 场演化(增量合并/平流/τ/交互)
        ID3D11VertexShader* vsSmokeTri = nullptr;      // 全屏大三角(S3/S3b; 自持防TDR)
        ID3D11PixelShader* psSmokeMarch = nullptr;     // S3: 全屏3D体积march
        ID3D11PixelShader* psSmokeUp = nullptr;        // S3b: 上采样over(acc直接)
        ID3D11Buffer* cbSmokeCloud = nullptr;          // SmokeCloudCB 144B(b1共用)
        ID3D11Buffer* smokeAccBuf = nullptr;           // S1增量L0全分辨率 StructuredBuffer<uint4>
        ID3D11UnorderedAccessView* smokeAccUav = nullptr;
        ID3D11ShaderResourceView* smokeAccSrv = nullptr;  // S2读(增量)
        ID3D11Buffer* smokeAccLoBuf = nullptr;         // 十期S1增量L1半分辨率(大核splat; 棋盘纹样根修)
        ID3D11UnorderedAccessView* smokeAccLoUav = nullptr;
        // 3D密度场 ping-pong (RGBA16F; S2写UAV读SRV, S3读SRV)
        ID3D11Texture3D* smokeFieldTex[2] = {nullptr, nullptr};
        ID3D11UnorderedAccessView* smokeFieldUav[2] = {nullptr, nullptr};
        ID3D11ShaderResourceView* smokeFieldSrv[2] = {nullptr, nullptr};
        int smokeFieldCur = 0;                          // 演化后场(S3消费)
        int smokeGN[3] = {0, 0, 0};                     // 体素数(档位变化重建)
        // 半分辨率volRT(S3输出/S3b采样)
        ID3D11Texture2D* smokeVolTex = nullptr;
        ID3D11RenderTargetView* smokeVolRtv = nullptr;
        ID3D11ShaderResourceView* smokeVolSrv = nullptr;
        int smokeVolW = 0, smokeVolH = 0;
        bool smokeCloudBroken = false;                  // 资源/编译失败本运行禁用

        // ---- 采样器 (表2D: s0..s3 静态4态) ----
        ID3D11SamplerState* samplers[dxb::kSamplerCount] = {};

        // ---- CPU回读中转 (STAGING; owner线程串行 Map 前一次性Copy) ----
        ID3D11Buffer* readScratch = nullptr;  // 2KB STAGING (计数器小片读)
        bool counterCopyIssued = false;       // 2Hz统计异步拷贝首拍守卫(GL同构)

        // ---- GPU积压探针(#2269) — update()帧首End标记/下帧首GetData轮询 ----
        // EVENT查询: S_FALSE=GPU尚未追平上帧提交(积压) → 本帧跳过全部
        // dispatch与同步回读(Copy+Map会等整个积压队列=主线程秒级冻结)
        ID3D11Query* frameQuery = nullptr;
        bool frameQueryPending = false;  // 已End未轮询确认

        // ---- 异步回读ring(#2328) — 消除update()内每帧CPU↔GPU同步点 ----
        // 帧末提交快照Copy(counters尾部/counters全量/aliveCounter/waterEvents)
        // +End标记; 下帧起轮询query完成才Map(零阻塞)。未完成=沿用旧快照
        // (实例数/统计滞后1~2帧, 与"渲染实例数=上一帧分类活数"既有语义同向)。
        // 事件类counter(fwSfx[66..69])的清零由提交点紧随Copy发出 —
        // GPU按提交序执行保证快照捕获旧值后重置, 零丢失零重复。
        struct AsyncRbSlot {
            ID3D11Buffer* staging = nullptr;  // STAGING 1728B 快照包(#2530 kind扩容)
            ID3D11Query* query = nullptr;     // EVENT标记
            bool pending = false;             // 已提交Copy+End未消费
        };
        AsyncRbSlot asyncRb[3];
        int rbHead = 0;

        // ---- mask纹理 (setGround/Water/AtmosMask; flushMaskTextures上传) ----
        // 线性过滤+CLAMP(R8); waterField=RGBA32F点采样(t41)。
        // 对应 ParticleSystem 的 groundMaskTex_/waterMaskTex_/waterFieldTex_/
        // atmosMaskTex_ uint32成员在DX域仅作"纹理已创建"非0标志。
        ID3D11Texture2D* groundMaskTexD = nullptr;
        ID3D11ShaderResourceView* groundMaskSrv = nullptr;  // t35(雨,E)/内部
        int groundMaskRes = 0;
        ID3D11Texture2D* waterMaskTexD = nullptr;
        ID3D11ShaderResourceView* waterMaskSrv = nullptr;  // t39 (physics/emit)
        int waterMaskRes = 0;
        ID3D11Texture2D* waterFieldTexD = nullptr;
        ID3D11ShaderResourceView* waterFieldSrv = nullptr;  // t41 (最近水点场)
        ID3D11Texture2D* atmosMaskTexD = nullptr;
        ID3D11ShaderResourceView* atmosMaskSrv = nullptr;  // t34 (render/E)
        int atmosMaskRes = 0;
        void releaseMaskTextures();

        // ---- 渲染目标 (子任务E挂载点; init按当前屏幕尺寸创建,
        //      ensureRenderTarget(w,h)幂等重建 — E的render()消费) ----
        ID3D11Texture2D* rtTex = nullptr;  // RGBA8_UNORM 主RT
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11ShaderResourceView* rtSrv = nullptr;  // 产出SRV交主循环合成
        ID3D11Texture2D* rtDepthTex = nullptr;      // D24_UNORM_S8_UINT
        ID3D11DepthStencilView* rtDsv = nullptr;
        ID3D11Texture2D* rtFishTex = nullptr;  // 鱼水下层 MRT(SV_Target1, RGBA8)
        ID3D11RenderTargetView* rtFishRtv = nullptr;
        ID3D11ShaderResourceView* rtFishSrv = nullptr;
        int rtW = 0, rtH = 0;
        void ensureRenderTarget(int w, int h);  // 幂等; 尺寸变化释放重建
        void releaseRenderTarget();

        // ---- #2343: 查看器AA超采样离屏(仅beh17域按×N渲染+box下采样) ----
        ID3D11Texture2D* ssTex = nullptr;  // RGBA8 RT|SRV (rtW*ss × rtH*ss)
        ID3D11RenderTargetView* ssRtv = nullptr;
        ID3D11ShaderResourceView* ssSrv = nullptr;
        ID3D11Texture2D* ssDepthTex = nullptr;  // D24_UNORM_S8_UINT (与主RT深度同格式)
        ID3D11DepthStencilView* ssDsv = nullptr;
        ID3D11PixelShader* boxPS = nullptr;   // 内嵌HLSL box平均PS(惰性构建)
        ID3D11VertexShader* boxVS = nullptr;  // 内嵌HLSL全屏大三角VS(标准DX语义)
        ID3D11Buffer* cbBox = nullptr;        // BoxResolveParams(b1)
        int ssW = 0, ssH = 0, ssScale = 0;
        bool ssBroken = false;                           // 构建失败→本次运行禁用(不刷屏重试)
        void ensureSupersampleRT(int w, int h, int ss);  // 幂等; render()消费
        void releaseSupersampleRT();

        // ---- 流光点光能量RT(#2420: 全屏尺寸, 两遍法deferred:
        //      pass 2c能量累积→主循环resolve乘法blend合成场景RT) ----
        ID3D11Texture2D* lightTex = nullptr;  // RGBA8 RT|SRV (lightFullW×H)
        ID3D11RenderTargetView* lightRtv = nullptr;
        ID3D11ShaderResourceView* lightSrv = nullptr;
        // 萤火虫能量已含逐发射器亮度，RGB=正光，A=阴影。
        ID3D11RenderTargetView* lampRtv = nullptr;
        ID3D11ShaderResourceView* lampSrv = nullptr;
        bool lampDrawn = false;
        bool ensureLampRT();
        ID3D11PixelShader* lightPS = nullptr;      // fs_light_resolve.hlsl(懒编译+gen预热)
        ID3D11PixelShader* lightSpotPS = nullptr;  // fs_light_spot.hlsl(光影粒子PS完全独立实现)
        ID3D11VertexShader* lightResolveVS =
            nullptr;                      // vs_light_resolve.hlsl(全屏三角; 独立于boxVS防null draw)
        ID3D11Buffer* cbLight = nullptr;  // LightResolveParams(b1)
        int lightW = 0, lightH = 0;
        bool lightBroken = false;  // 构建失败→本次运行禁用
        // #2420 absolute直写: PS采样快照直写场景RT (旧乘法blend src≤1上限
        // ×2照不亮夜景+comp饱和灭光色 — absolute根治)
        // (#2563) 私有 lightSceneTex 快照族已删 — 共享 scenesnap 服务 /*[S1#2563]*/
        void ensureLightRT(int w, int h);  // 幂等; render()消费
        void releaseLightRT();

        // ---- 子任务E挂载点: 外部纹理桥接 ----
        // setCollisionTexture(uint32_t)的GL句柄在DX域不可用; E/integration
        // 把场景碰撞/暗部纹理(dx11CaptureBackground产物)的SRV挂到这里,
        // update()按 uHasSceneBg=(collisionTexture_&&hasSceneBg_) 门控绑 t36。
        ID3D11ShaderResourceView* extCollisionSrv = nullptr;     // t36(physics)/t33(render场景bg)
        ID3D11ShaderResourceView* extRippleHfPhySrv = nullptr;   // t42 physics波高场
        ID3D11ShaderResourceView* extOceanSurfSrv = nullptr;     // t40 #10284 波面信息图
                                                                 // (dx11ocean::surfaceInfoSrv)
        ID3D11ShaderResourceView* extAtlasSrv = nullptr;         // t32 图集Texture2DArray(F挂载)
        ID3D11ShaderResourceView* extPerlinNormalSrv = nullptr;  // t36 render侧Perlin法线(F挂载)
        // 注: 以上桥接SRV非本结构所有(releaseAll只置null不Release)。

        // ---- 渲染域状态(E: particle_system_dx11_render.cpp 生命周期管理;
        //      惰性创建于render()首帧, releaseRenderState()统一释放) ----
        // 渲染域VS/PS句柄(热重载ReloadProgs换装/懒编译兜底)
        ID3D11VertexShader* renderVS = nullptr;
        ID3D11PixelShader* renderPS = nullptr;
        ID3D11VertexShader* meshVS = nullptr;
        ID3D11PixelShader* meshPS = nullptr;
        // #2597 B2: per-type渲染宿主槽表(专批draw消费; 懒编译+热重载adopt
        // 换装; null=宿主未就绪回退uber meshVS/meshPS)
        // 宿主域: [3]paper [5]bird [6]fish [8]snow [12]smoke [16]insect
        ID3D11VertexShader* meshVSByType[kMaxParticleTypes] = {};
        ID3D11PixelShader* meshPSByType[kMaxParticleTypes] = {};
        ID3D11VertexShader* rainVS = nullptr;
        ID3D11PixelShader* rainPS = nullptr;
        // (#2622) 独立彩虹FS(VS共用rainVS大三角源)
        ID3D11PixelShader* rainbowPS = nullptr;
        ID3D11PixelShader* auroraPS = nullptr;
        ID3D11Buffer* cbAurora = nullptr;
        // (#2904) 镜头水滴FS(VS共用rainVS大三角源; 全屏雨联动屏幕空间特效)
        ID3D11PixelShader* lensRainPS = nullptr;
        ID3D11VertexShader* rippleDropVS = nullptr;
        ID3D11PixelShader* rippleDropPS = nullptr;
        ID3D11VertexShader* rippleUpdateVS = nullptr;
        ID3D11PixelShader* rippleUpdatePS = nullptr;
        ID3D11VertexShader* rippleRenderVS = nullptr;
        ID3D11PixelShader* rippleRenderPS = nullptr;
        // 渲染域cbuffer(b1=VS参数/b2=PS参数; 结构=bindings.h §2C-E, 反射实测)
        ID3D11Buffer* cbBbVS = nullptr;          // ParticleBBVSParams
        ID3D11Buffer* cbBbFS = nullptr;          // ParticleBBFSParams
        ID3D11Buffer* cbMeshVS = nullptr;        // ParticleMeshVSParams
        ID3D11Buffer* cbMeshFS = nullptr;        // ParticleMeshFSParams
        ID3D11Buffer* cbRain = nullptr;          // FullscreenRainParams
        ID3D11Buffer* cbRainbow = nullptr;       // RainbowParams (#2622独立彩虹)
        ID3D11Buffer* cbLensRain = nullptr;      // LensRainParams (#2904镜头水滴)
        ID3D11Buffer* cbRippleDrop = nullptr;    // RippleDropParams
        ID3D11Buffer* cbRippleUpdate = nullptr;  // RippleUpdateParams
        ID3D11Buffer* cbRippleRender = nullptr;  // RippleRenderParams
        ID3D11Buffer* cbFxaa = nullptr;          // FxaaParams(内嵌shader)
        // 固定功能状态对象(GL渲染状态序列的DX镜像; ensureRenderStateDX创建)
        ID3D11RasterizerState* rsCullNone = nullptr;  // glDisable(GL_CULL_FACE)
        ID3D11BlendState* bsOverPremult = nullptr;    // (ONE, INV_SRC_ALPHA)×MRT2
        ID3D11BlendState* bsAdditive = nullptr;       // (SRC_ALPHA, ONE)
        ID3D11BlendState* bsGlowAdd =
            nullptr;  // RGB=(SRC_ALPHA,ONE)加色, A=(ZERO,ONE)不增 — 发光光晕只加亮不遮背景
        ID3D11BlendState* bsEnergyAdd =
            nullptr;                         // (ONE,ONE)/(ONE,ONE) — 流光点光能量RT线性累加(rgb+a)
        ID3D11BlendState* bsNone = nullptr;  // glDisable(GL_BLEND); #2420点光resolve直写
        ID3D11DepthStencilState* dsTestLequalNoWrite = nullptr;  // 测试LEQUAL+不写
        ID3D11DepthStencilState* dsTestLequalWrite = nullptr;    // 测试LEQUAL+写
        ID3D11DepthStencilState* dsTestOffNoWrite = nullptr;     // 不测不写
        ID3D11DepthStencilState* dsTestOffWrite = nullptr;       // 不测+写深度(雹子passB)
        // FXAA后处理(E内嵌HLSL翻译; 乒乓scratch纹理+拷回)
        ID3D11VertexShader* fxaaVS = nullptr;
        ID3D11PixelShader* fxaaPS = nullptr;
        ID3D11PixelShader* fxaaCopyPS = nullptr;
        ID3D11Texture2D* fxaaTex = nullptr;
        ID3D11RenderTargetView* fxaaRtv = nullptr;
        ID3D11ShaderResourceView* fxaaSrv = nullptr;
        int fxaaW = 0, fxaaH = 0;
        bool fxaaBroken = false;  // 程序构建失败永久停用(防每帧重试)
        // 水波sim RG32F乒乓(jquery.ripples语义; 256², RTV+SRV双视图)
        ID3D11Texture2D* rippleTexD[2] = {nullptr, nullptr};
        ID3D11RenderTargetView* rippleRtv[2] = {nullptr, nullptr};
        ID3D11ShaderResourceView* rippleSrv[2] = {nullptr, nullptr};
        // #2566 模型方向光阴影: 1024²深度图(懒建ensureModelShadow; render消费)
        /*[S4#2566]*/ ID3D11Texture2D* modelShadowTex = nullptr;   // R32_TYPELESS(D32)
        /*[S4#2566]*/ ID3D11DepthStencilView* modelShadowDsv = nullptr;
        /*[S4#2566]*/ ID3D11ShaderResourceView* modelShadowSrv = nullptr;  // R32_FLOAT读
        /*[S4#2566]*/ ID3D11RasterizerState* rsShadowCull = nullptr;  // 剔正面(减receiver acne)
        // 诊断回读staging(全池粒子读回; 懒创建, 容量=maxParticles×128B)
        ID3D11Buffer* diagStaging = nullptr;
        int diagStagingBytes = 0;
        // 渲染域状态就绪标志(cb+状态对象已建; shader句柄各自懒编译)
        bool renderStateReady = false;

        void releaseAll();          // shutdown: 释放全部D3D对象
        void releaseRenderState();  // E域渲染资源释放(releaseAll尾部调用)
        // #2566: 阴影深度图幂等懒建(需shadowOn且模型在场; 失败下帧重试)
        /*[S4#2566]*/ bool ensureModelShadow();
    };
    GPUResources* gpu_ = nullptr;

    // === #2328 异步回读ring(3槽) — 消除update()内CPU↔GPU同步回读点 ===
    // pollAsyncReadbacks(): 帧首轮询, query完成才Map消费快照
    //   (counters[81..87]窗口下限/活数 + counters全量统计/fwSfx事件 +
    //    aliveCounter分类活数 + waterEvents水波事件); 未完成零阻塞沿用旧快照。
    // submitAsyncReadbacks(): 帧末提交快照Copy+End标记(紧随fwSfx清零,
    //   提交序保证事件零丢失)。槽满未消费时先poll腾槽, 仍满则本帧放弃提交
    //   (fwSfx不清零=事件在GPU counter累积, 下次快照全量捕获零丢失)。
    void pollAsyncReadbacks();
    void submitAsyncReadbacks();
    // 消费一个已完成槽的快照(Map+解包, poll与submit腾槽共用)
    void consumeAsyncRbSlot(GPUResources::AsyncRbSlot& slot);
    // 空转早退判定: 0活粒子+0发射请求+无任何pending操作(lua批/kill脉冲/
    // burst/轨迹) — true时update()跳过全部dispatch与回读(render照常,
    // 雨丝等程序化pass仍画; 自愈: 发射恢复/批到达下帧自动回全链)。
    bool idleNoWork();

    int maxParticles_ = 0;
    // 烟花: killAll/切图后首帧禁止按大 dt 一次打光整份壳配额
    bool fwEmitSoftStart_ = false;
    // 物理CS扫描窗口下限 (单调不减, killAll时重置):
    // fwAllocChild 环抢限制在窗口内 → 活粒子索引恒 < 窗口;
    // 渲染实例数 ≥ 本帧窗口, 替代旧"有烟花必须满池"逻辑 (满池1M×mesh实例化→2fps)
    int csRangeFloor_ = 0;
    // defrag收集的窗口安全下限(最大活/待回收/新分配槽索引, 每帧post-emit回读)
    uint32_t fwMaxLiveSlot_ = 0;
    // #2328 缩窗观测期(帧): 异步快照滞后≤2帧, 缩窗需连续K帧确认窗外无活
    // 粒子(升窗立即生效)。killAll随csRangeFloor_一并归零。
    int csRangeShrinkHold_ = 0;
    int renderInstShrinkHold_ = 0;
    // GPU积压门控(#2269): 上帧EVENT标记未完成=GPU仍在消化积压队列,
    // 本帧update早退(零dispatch零回读); 索引表+计数保持一致快照对
    int gpuBacklogSkips_ = 0;  // 连续早退帧数(诊断日志)
    // (#2354) 探针pending轮询计数+容差窗口 — 真GPU+DWM深管道下EVENT查询
    // 合法需2-8帧才完成, 旧"下帧首轮询未完成即积压"在Intel核显上恒门控
    // (精灵粒子永不dispatch, xin实测连续600帧+铁证); pending超容差才算积压,
    // 真冻结/启动风暴(#2269)pending数百帧量级, 保护语义不损。
    int probePending_ = 0;
    static constexpr int kProbeTolerance = 12;
    // 下一帧物理CS清除火焰粒子标志 (killFireParticles 置位, update 内消费)
    bool pendingKillFire_ = false;
    // 下一帧物理CS清除该类型所有粒子 (-1=无; 消费后复位)
    // killTypeParticles泛化: 参数调节即时反映 — 清除旧参数粒子, 由发射器按新参数重发
    int pendingKillType_ = -1;
    // kill_type脉冲重发剩余帧数(spawn出生粒子可能落在高位槽, 窗口扩展后
    // 兜杀; 0=单帧)
    int pendingKillRepeat_ = 0;
    // kill_type排队(每帧消费一type×重发帧): 多个kill_type连发(如扩展停止
    // 清block/slot/fx三个type)时单槽互相覆盖 → 只杀最后一个, 其余类型粒子
    // 永生叠加(俄罗斯方块"重新开始"每点一次叠一层根因)。跨线程生产
    // (owner线程RPC/主线程面板)/owner线程消费, killTypeMtx_保护。
    std::mutex killTypeMtx_;
    std::vector<std::pair<int, int>> pendingKillQueue_;  // {type, repeat}
    // === FXAA后处理(3D渲染抗锯齿, 默认开启) ===
    // render()末对当前FBO颜色附件做FXAA定向边滤波(乒乓scratch纹理+拷回),
    // interop/PBO两条上屏路径通吃; 编译失败/尺寸过小自动跳过。
    // (DX11域FXAA由子任务E实现; 此处仅保留开关状态)
    std::atomic<bool> fxaaEnabled_{true};
    std::atomic<int> viewerAaScale_{
        1};  // #2343: 查看器AA(1=关/2/4) — panel/RPC主线程直调, render()消费
    // 下一帧物理CS清除这些发射器的所有存量粒子 (-1=空槽) —
    // 面板删除slot时立刻清除该slot粒子; addEmitter复用ID时撤销对应项;
    // 与pendingKillType_同级的单帧脉冲 (physDeferred帧保留到实际dispatch消费)
    // 鱼缸等扩展单帧可移除36+发射器(生态让位), 小容量时多余
    // kill脉冲会被丢弃=残留永生粒子满屏; 64=emitterAlive槽位上界, 恒不溢出
    static constexpr int kMaxKillEmitters = 64;
    int pendingKillEmitters_[kMaxKillEmitters] = {};
    // === Lua精确出生staging + 标签击杀/变换队列 ===
    // staging: 待消费批(每批≤2048项×20f), mutex保护(任意线程生产/owner消费)
    // 快照批(clearTypes非空): 消费时先cs_lua_clear逐type清场再出生=
    // 同帧原子"清+写"(渲染层数据纯函数化, 零残留零闪烁)。
    std::mutex luaSpawnMtx_;
    struct LuaSpawnEntry {
        std::vector<float> items;
        std::vector<int> clearTypes;  // 空=普通批; 非空=快照批(先清后写)
    };
    std::vector<LuaSpawnEntry> luaSpawnPending_;
    // kill_tagged脉冲队列(每帧最多消费kLuaKillBatch条; 溢出丢弃由返回值感知)
    // exGen=排除代(0..15): 命中块tag的gen位==exGen则跳过 — 换血杀旧代
    // 不误杀紧随出生的新代(重发帧同理); 255=无排除。
    // spawnSeq=出生批水位: 引擎消费该kill前须已消费≥此序出生批 —
    // "新块先出生1帧, kill下帧杀旧"=新旧同帧重叠, 消除换血1帧空窗闪烁。
    std::mutex luaKillMtx_;
    struct LuaKillTag {
        float type, tag, mask, enable;
        int repeat = 3;
        int exGen = 255;
        float spawnSeq = 0.0f;
    };
    std::vector<LuaKillTag> luaKillPending_;
    // move_tagged脉冲队列(每帧消费4条=240/s)
    std::mutex luaMoveMtx_;
    struct LuaMoveTag {
        float type, tag, mask, enable;
        float dx, dy, scale, px, py, sizeScale;
        // 出生批水位: 发出时lua侧已发出的spawn批序; 引擎消费该move前
        // 必须已消费≥此序的出生批(封死move先于关联出生消费的跨线程
        // 入队窗口→no-op→出生落在旧位=错位)。0=无依赖恒可消费。
        float spawnSeq = 0.0f;
    };
    std::vector<LuaMoveTag> luaMovePending_;
    // set_state批队列(每帧消费一批; staging SSBO binding=18)
    std::mutex luaSetStateMtx_;
    std::vector<std::vector<float>> luaSetStatePending_;
    int luaSpawnConsumed_ = 0;     // 已消费lua出生批计数(与lua侧flushSeq对齐)
    LuaPipelineSet luaPipelines_;  // xgl域: Lua自注册管线(纯GL态)
    // GPU发射器数组稳定槽位映射 — uploadEmitterData对死槽
    // (type<0)上传"冻结占位记录"(emitParams.x=0), GPU index恒==CPU数组下标。
    // 粒子extra.y出生槽位终身有效(参数/配额计数emitterAlive/kill脉冲全键稳定),
    // 防止"发射器增删→压缩序漂移→活鱼读错发射器=参数跳变抖动+配额泄漏"。
    // lastLiveEmitter_: 死槽的最后一次活配置快照(冻结值供存量粒子优雅降级;
    // 快照在shiftX/Y清零后保存, 占位不重复施加平移脉冲)
    std::vector<EmitterConfig> lastLiveEmitter_;
    // freelist槽复用时残留emitterAlive计数待清零 (uploadEmitterData
    // 消费: CPU写0到counterSSBO的emitterAlive[2+id]槽; 旧槽存量粒子的死亡
    // 递减有old==0下溢守卫, 最多短暂超配额≤旧存活数, 自愈)
    std::vector<int> pendingAliveReset_;
    // 上一帧 compact 的分类活粒子数 (帧首从 counterSSBO 回读, 紧随 update 的回读同步点):
    // 本帧各 pass instanced draw 的实例数 — 与烟花等无关的分类计数:
    //   mesh pass: 叶/瓣/雪壳外的mesh类+冰雹+烟/雾/昆虫 (烟花爆发不影响)
    //   bb pass: 流光/萤火虫/雪花/闪电/火焰/烟花
    //   hail pass: 冰雹写深度 (同时计入mesh, 单独计数避免mesh pass写深时多画)
    // GPU负载与 indirect draw 完全相同(零死槽), 爆发帧1帧滞后(下帧补上)
    int lastMeshAlive_ = 0;
    int lastBbAlive_ = 0;
    int lastHailAlive_ = 0;  // #2527: t8实心变体(雹/陨石)mesh pass实例数(不再计入mesh)
    int lastFishAlive_ = 0;  // 鱼群专属pass实例数 (fishIdx列表, 同hailIdx机制)
    int lastFlakeAlive_ = 0; // #2527: 雪flake(hv0-3)billboard pass实例数(flakeIdx列表)
    // #2597 B1: per-mesh-type专批实例数(bird/insect/smoke=bitonic排序padPow2,
    // paper=真深度pass顺序无关padSlack) — 内置t5/t16/t3/t12移出meshIdx
    // (专批索引=typeIdx四域并置buffer的对应域)
    int lastBirdAlive_ = 0;   // 鸟类专批(bird域, 含halo遍同列表)
    int lastInsectAlive_ = 0; // 昆虫专批(insect域)
    int lastPaperAlive_ = 0;  // 纸片专批(paper域, Pass1a01真深度)
    int lastSmokeAlive_ = 0;  // 烟雾专批(smoke域)
    // #2485 各pass draw实例数 = 对应列表的哨兵化范围(≥last*Alive_最小2的幂,
    // 与fill sentinel/排序范围同值同帧): 索引列表[真实活数,padded)为哨兵
    // (VS剔除), draw覆盖全部活粒子 — last*Alive_快照滞后1~2帧期间计数
    // 波动不再截断排序尾部(最近相机)粒子 = 淡入淡出时隐时现闪烁根治。
    // update()每帧刷新(compact后), render()消费; idle早退帧保持旧值
    // 与列表内容同为一致快照。
    int drawMeshPad_ = 0;
    int drawBbPad_ = 0;
    int drawHailPad_ = 0;
    int drawFishPad_ = 0;
    int drawFlakePad_ = 0;   // #2527: 雪flake billboard pass(6顶点/实例)
    int drawBirdPad_ = 0;    // #2597 B1: 鸟类专批(padPow2, 参与bitonic排序)
    int drawInsectPad_ = 0;  // #2597 B1: 昆虫专批(padPow2, 同上)
    int drawPaperPad_ = 0;   // #2597 B1: 纸片专批(padSlack, 真深度顺序无关)
    int drawSmokePad_ = 0;   // #2597 B1: 烟雾专批(padPow2, 参与bitonic排序)

    // (#2354诊断) GPU计数器快照 (consumeAsyncRbSlot刷新; emitDiag日志消费)
    int lastGpuFreeCount_ = 0;   // freeList余量
    int lastGpuAliveCount_ = 0;  // 真活数
    int lastGpuEmAlive0_ = 0;    // 发射器0活数

    // 碰撞系统
    uint32_t collisionTexture_ = 0;
    uint32_t perlinNormalTex_ = 0;  // Perkin法线贴图纹理 (TEXTURE4)
    bool enablePixelCollision_ = false;
    int winX_ = 0, winY_ = 0, winW_ = 0, winH_ = 0;
    int sceneUVMode_ = 0;                     // 0=全屏UV, 1=图片UV
    bool hasSceneBg_ = false;                 // 场景图已上传可供暗部采样
    float imgRectFbo_[4] = {0, 0, 1, 1};      // left,bottom,width,height in gl_FragCoord space
    float imgContentRect_[4] = {0, 0, 0, 0};  // 图片内容矩形(居中世界系) — 锚点定位基准
    float worldImgH_ = 0.0f;  // #2720 图片渲染高(本系统世界px, 实时) — 重力/坠速世界尺度基准

    // 地面 mask (雨落地水花/水波落点); DX 像素 ImageMap
    // 纹理必须在粒子 GL 上下文上传 (main 线程设参时可能无上下文)
    uint32_t groundMaskTex_ = 0;
    int groundMaskRes_ = 0;
    bool groundMaskActive_ = false;
    bool groundMaskDirty_ = false;
    std::vector<uint8_t> groundMaskCpu_;
    float groundMaskCenterX_ = 0, groundMaskCenterY_ = 0;
    float groundMaskDispW_ = 1, groundMaskDispH_ = 1;
    float groundMaskCosR_ = 1, groundMaskSinR_ = 0;
    // 水面 mask (假水花避让)
    uint32_t waterMaskTex_ = 0;
    int waterMaskRes_ = 0;
    bool waterMaskActive_ = false;
    bool waterMaskDirty_ = false;
    std::vector<uint8_t> waterMaskCpu_;
    float waterMaskCenterX_ = 0, waterMaskCenterY_ = 0;
    float waterMaskDispW_ = 1, waterMaskDispH_ = 1;
    float waterMaskCosR_ = 1, waterMaskSinR_ = 0;
    bool maskUvLocal_ = true;  // ImageArea: FBO=图片矩形
    // 水域纵向范围(mask局部v域[0,1], row0=图顶): 鱼透视上小下大/速度
    // 衰减的参考域 — 全图水域[0,1]≡图片高度语义; 底部条带水域满量程缩放。
    // setWaterMask按mask含水行扫描更新; 无mask体系恒[0,1]。
    float waterSpanTop_ = 0.0f, waterSpanBot_ = 1.0f;
    // 最近水点场 — 水面mask派生(RGBA32F res×res, 每cell存该cell的
    // 最近水点uv: xy=raw>127任意水, zw=raw≥217深水, 无深水=xy别名)。setWaterMask
    // 像素变更时CPU多源BFS重建(waterFieldCpu_), flushMaskTextures上传; shader
    // 一次texelFetch精确取水点=100%水内约束+零硬编码像素(尺度无关, 见
    // rebuildWaterFieldLocked_/common/water_mask.glsl waterFieldAt)。
    uint32_t waterFieldTex_ = 0;
    bool waterFieldDirty_ = false;
    bool waterFieldHasWater_ = false;
    std::vector<float> waterFieldCpu_;
    void rebuildWaterFieldLocked_();

    // 天空/障碍 atmos mask (与地面 mask 独立)
    uint32_t atmosMaskTex_ = 0;
    int atmosMaskRes_ = 0;
    int atmosMaskMode_ = 0;  // 0=off, 1=sky, 2=obstacle
    bool atmosMaskDirty_ = false;
    std::vector<uint8_t> atmosMaskCpu_;
    int atmosMaskCpuRes_ = 0;
    float atmosMaskCenterX_ = 0, atmosMaskCenterY_ = 0;
    float atmosMaskDispW_ = 1, atmosMaskDispH_ = 1;
    float atmosMaskCosR_ = 1, atmosMaskSinR_ = 0;
    // 鱼群水波折射 (D3D11同源快照+GL高度场纹理懒上传, TEXTURE5)
    bool anyWaterFish_ = false;  // 本帧存在水面鱼发射器 (uploadEmitterData聚合)
    // dx11ripples 同源风生微波/折射参数 (main_dx11每帧传入)
    float ripplePersp_ = 0.8f, ripplePerturbance_ = 0.03f;
    float rippleWindDirX_ = 0.0f, rippleWindDirY_ = 0.0f, rippleWindAmp_ = 0.0f;
    float rippleTurbAmp_ = 0.0f, rippleWindPhase_ = 0.0f, rippleTurbPhase_ = 0.0f,
          rippleGustAmp_ = 0.0f;
    // DX转发落点队列 (mutex: DX帧线程与auto-test线程都可能注入)
    std::mutex rippleDropMtx_;
    struct RippleDropSeg {
        float iu0, iv0, iu1, iv1, radiusPx, strength;
    };
    std::vector<RippleDropSeg> pendingGlDrops_;
    // mask纹理上传: GL=粒子GL上下文 / DX=主线程D3D11(gpu_->*MaskTexD)
    void flushMaskTextures();
    // 发射器水面鱼判定(自uploadEmitterData lambda抽取, 诊断复用同源)
    float computeEmitterWaterFish(float posX, float posY, float halfW, float halfH) const;
    // 纹理图集UV数据
    float atlasUVs_[512 * 4] = {};  // 512槽位(TEX_SLOT_CAPACITY), 每个(u0,v0,u1,v1)
    int atlasPages_[512] = {};      // 槽→页号(2D_ARRAY层)
    int atlasCount_ = 0;
    // #2662: 槽→器物法线槽链接表(uSlotNormal t22; 默认-1=无) — 渲染帧
    // SubData上传DX; worker线程setSlotNormalLink写(mutex保护)
    std::mutex slotNormalMtx_;
    std::array<int, 512> slotNormal_ = [] {
        std::array<int, 512> a;
        a.fill(-1);
        return a;
    }();
    // === per-variant Shader参数(binding=13 SSBO, 17type×16var×3vec4) ===
    std::mutex variantMtx_;
    float variantParams_[kMaxParticleTypes * kMaxVariantsPerType * 4 * 4] =
        {};  // 4×vec4/变体(+user通道); 64类型×256变体
    std::atomic<bool> variantDirty_{false};
    // === #2990 per-variant 浮力船体包围盒 (t23 SRV, float4[type*256+variant]) ===
    // hull=(rx,yMin,yMax,rz) — 局部单位域(mesh顶点×size×screenScale=px);
    // setMeshData展平时按变体区间计算, 块体浮力按真实几何排水/吃水。
    float hullParams_[kMaxParticleTypes * kMaxVariantsPerType * 4] = {};
    std::atomic<bool> hullDirty_{true};
    std::atomic<bool> lastReloadOk_{true};  // shader热重载(含Lua注入)编译状态
    mutable std::mutex reloadErrMu_;        // 编译错误串互斥(GL线程写/HTTP线程读)
    std::string lastReloadError_;           // 最近编译失败infoLog(空=无错)
    // 当前已采纳程序集内容签名 — buildReloadProgs(任意GL线程)与
    // adoptReloadProgs/init收尾(owner线程)跨线程读写, 互斥保护(string拷贝,
    // 亚微秒级)。空=未知(首次/init失败), 永不触发跳过。
    std::string progsSig_;
    std::mutex progsSigMtx_;
    // DX11域私有: GPU资源本体全在 GPUResources(见上方完整定义)
    void ensureVariantBuffer();    // 变体参数buffer(=init即建, GL同构调用点)
    void uploadVariantParamsDX();  // dirty时整表UpdateSubresource(1MB, 低频)
    void ensureZeroFillCS();       // 内嵌zero-fill CS一次性编译(owner线程)
    void dispatchZeroFillDX(ID3D11Buffer* buf, UINT byteLen);  // GPU清零(glClearBufferSubData等价)
    // init线程编译产出的程序集blob暂存(#2228铁律: init后台线程只产blob,
    // Create*Shader归主线程) — init线程写pendingAdoptInit_后release置
    // pendingInitReady_=true; 主线程ensureAdoptInitProgs acquire见true→
    // adopt(move消费)后置false(原子序happens-before, 单写单读无竞争)。
    // sig空=无产物(编译失败)。shutdown释放残留blob。
    ReloadProgs pendingAdoptInit_;
    std::atomic<bool> pendingInitReady_{false};
    // 热重载后台编译(#2260): owner线程reloadProgramsAsync提交→reloadWorker_
    // 跑buildReloadProgs(纯D3DCompile零Create*)→写pendingReload_(reloadMtx_
    // 保护)后release置pendingReloadReady_ → 主线程ensureAdoptReloadProgs
    // acquire消费换装(单写单读原子序happens-before)。busy=reloadBusy_ CAS;
    // pendingReloadReady_未消费又来新提交→旧pending丢弃自清(新版本替代);
    // 析构/shutdown join。⚠ reloadWorker_ 线程内禁止任何D3D设备Create*。
    std::thread reloadWorker_;
    std::atomic<bool> reloadBusy_{false};
    ReloadProgs pendingReload_;
    std::mutex reloadMtx_;
    std::atomic<bool> pendingReloadReady_{false};
    // #2233 adopt分帧状态机: Phase1的N×Create*Shader在NVIDIA驱动实测
    // ~11ms/个, 启动期一次性挤单帧=240ms(出图后卡顿主源之一)。拆成每帧
    // 限额推进(ensureAdoptInitProgs启动init路径); 全部完成才Phase2指针
    // 换装(全有或全无语义不变)。热重载路径(adoptReloadProgs)同步跑完
    // (watchdog完成计数依赖换装job尾部语义, #7b063496f)。
    // owner线程独占(ensureAdoptInitProgs/adoptReloadProgs均在主线程)。
    struct AdoptState {
        ReloadProgs n;                            // blob所有权(校验已通过)
        std::vector<ID3D11DeviceChild*> created;  // 与n.items对齐的Create产物
        int done = 0;                             // 已推进Create步
        bool active = false;
    } adopt_;
    // (#2517) WARP adopt后台Create: WARP软JIT单Create秒级×22个=主线程
    // 卡死16.6s(win10 VM watchdog实测, 打开GLB卡死半分钟主因)。D3D11
    // device的Create*Shader为自由线程API(微软规范), #2217并发崩溃是NV
    // 真GPU驱动bug, WARP(微软参考实现)无此问题 → WARP设备上Create挪
    // 后台线程全量执行, 主线程轮询完成(acquire序)后做Phase2换装(指针
    // swap零成本)。启动/join/Phase2均owner线程独占。
    std::thread adoptBgThread_;
    std::atomic<bool> adoptBgDone_{false};
    std::atomic<bool> adoptBgFailed_{false};
    bool adoptBgLive_ = false;                    // owner线程独占读写
    void adoptBgJoin();                           // join+复位(幂等, owner线程)
    void adoptBegin(ReloadProgs&& n);  // 校验后产物入列(丢弃旧半成品)
    bool adoptStep(int budget);        // 推≤budget个Create; true=换装完成
    void adoptFinishPhase2();          // 全Create后指针换装+收尾
    void adoptAbortCreate();           // Create失败: 半成品自清+错误上报
    // 复用UBO

    int meshVarMaxVerts_[kMaxParticleTypes] = {};  // 每type最大变体展开顶点数 (0=均匀模式)
    bool rippleSimReady_ = false;
    bool rippleSimWasActive_ = false;  // active上升沿清残留波场
    int rippleSimFailCnt_ = 0;         // 创建失败冷却计数 (≥3停止重试)
    // interactive pointer (jquery.ripples)
    float ripplePtrX_ = -1.0f, ripplePtrY_ = -1.0f;
    float ripplePrevX_ = -1.0f, ripplePrevY_ = -1.0f;
    bool ripplePtrInside_ = false;
    bool ripplePtrDown_ = false;
    bool ripplePrevDown_ = false;

    struct SkinClipClock {
        int frame0 = 0, frameCount = 0;
        float duration = 0, fps = 30;
    };
    struct SkinClock {
        bool active = false, autoPlay = false, loop = true;
        int clip = 0, nodeCount = 0, meshCount = 0, matrixCount = 0;
        float time = 0;
        float root[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        std::vector<SkinClipClock> clips;
    };
    SkinClock skinClock_[kMaxParticleTypes];
    void tickGpuSkin(float dt);
    void dispatchGpuSkin();

    int meshTotalVerts_ = 0, meshOffsets_[64] = {}, meshCounts_[64] = {};
    // (#3082 P0) mesh库两阶段上传成员(类型定义在public区)
    std::unique_ptr<MeshUploadBlob> meshBlobPending_;   // 工作线程→主线程单向移交
    std::atomic<bool> meshBlobReady_{false};            // release/acquire移交栅栏
    std::atomic<bool> meshBlobBuilding_{false};         // 防重入(重复kick丢弃)
    int statsReadbackCounter_ = 0;  // 统计信息回读帧计数器
    // #2595 Phase3 金标准harness — 实际执行的物理帧计数(resetSimEpoch归零) +
    // 待处理快照(在snapAtEpoch_帧末全池回读写盘, <0=无)
    long long simEpoch_ = 0;
    long long snapAtEpoch_ = -1;
    std::string snapPath_;
    int renderInstanceCount_ = 1;   // render()实例数: 基于活跃粒子数+安全余量
    // 全局方向光照: roll/pitch [0,360), strength [0,2]
    float lightDirRoll_ = 0.0f;   // 光照方向旋转角 (度)
    float lightDirPitch_ = 0.0f;  // 光照俯仰角 (度)
    float lightDirStr_ = 1.0f;    // 0=无方向光照, 1=默认, 2=强
    // 本帧需要绘制的粒子类型位掩码 (bit t = type t). 跳过无发射器/无存活的类型,
    // 避免满池×全类型拖垮FPS #2276: 初值0 — 首次update()完整跑完前无任何活跃类型;
    // 旧初值全1使GPU积压早退帧 (update()首帧必早退)在零发射器下照画全屏雨/水波pass =
    // 启动闪现几帧全屏雨根因
    uint64_t drawTypeMask_ = 0;  // 64类型位掩码(动态类型)
    // #2276 per-instance存活粘滞 — 原为update()函数级static, 主/FS两实例共享互相污染
    uint64_t stickyTypes_ = 0;
    // (#2597拆分§3.1) 发射7单元本帧配额(行为域分组, uploadEmitterData按
    // typeUniforms().behaviorAlias同源累计 — 与GPU侧uBehaviorAlias上传表
    // 严格同帧一致; 非本帧类型=0跳过该单元dispatch) 序=gen|spark|bird|fish|snow|fire|fw
    int emitQuotaByUnit_[7] = {};

    // 全局环境光颜色(图片平均色) + 环境光系数
    float envAmbientR_ = 0.15f, envAmbientG_ = 0.15f, envAmbientB_ = 0.15f;
    float weatherLightR_ = 1.0f, weatherLightG_ = 1.0f, weatherLightB_ = 1.0f;  // #10077 天气光照色
    // #2669 烟雾体积云光照快照(主/FS系统每帧被 main_dx11 #2905 光源派生覆盖;
    // 构造默认=图片顶部光: y主分量顶光od上亮下暗+z正面分量保前向散射亮环)
    float smokeSunDir_[3] = {0.0f, 1.0f, 0.55f};
    float smokeSunI_ = 1.0f;   // 顶部光默认强度(main_dx11每帧覆盖)
    float smokeSunCol_[3] = {1.0f, 1.0f, 1.0f};
    float smokeDayF_ = 1.0f, smokeFlash_ = 0.0f;
    // #2905 烟雾环境光(uAmb.rgb; main_dx11每帧覆盖: 有天空=partLight,
    // 无天空=图片平均色×环境光系数; 构造默认恒等)
    float smokeAmb_[3] = {1.0f, 1.0f, 1.0f};
    float smokeBrushK_ = 0.10f;   // #12635-2 烟雾交互画笔(云交互#2663同款语义:
                                  // 正=生成/负=驱散, Shift按下×-2临时驱散加倍)
    // 交互鼠标快照(update端mdActive(E2E)覆盖env_.mouseWorld*; render端CB消费)
    float smokeMouseX_ = 0.0f, smokeMouseY_ = 0.0f;
    bool smokeMouseOn_ = false;
    // #2669 轨迹段状态(云交互同款沿轨迹稠密化stamp; render端维护/消费)
    bool smokeTrailValid_ = false;
    float smokeTrailX_ = 0.0f, smokeTrailY_ = 0.0f;
    // (#12811根修)烟雾vfx/变体UI直写通道: typeVfx_[12]为per-emitter每帧
    // 后写覆盖(last-writer-wins), 多emitter共存(面板+RPC/多槽)时面板滑条
    // 值被其他emitter固定值每帧冲掉=「密度/覆盖率/变化速度毫无效果」根因;
    // UI直写(同setSmokeBrushK产品验证模式), -1哨兵=未设回落typeVfx_
    // (RPC-only单emitter路径兼容)
    float smokeVfx_[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
    int smokeVariantSel_ = -1;
    // 无活粒子后的余烟衰减窗(render端维护: 有活粒子刷新6s, 余烟τ=1.8s渐散)
    float smokeFadeTimer_ = 0.0f;
    float envAmbientCoef_ = 0.8f;

    // 内部: 上传发射器数据到GPU
    void uploadEmitterData();
    // (#2597 A3) 物理fish/bird单元dispatch启用判定 — 原依赖#10646激活集
    // (cs_emit_fish/bird片段名), cs_emit域退役后单源化: 本实例发射器直扫
    // (behaviorOf解析) ∪ registry动态注册兜底
    void csPhysSpeciesEnabled(bool& fish, bool& bird) const;
    // 统一兜底: 未初始化的 typeVfx_[i] 槽位填权威默认值
    // (唯一默认值来源=getDefaultVfx*/getDefaultParams) 哨兵: typeVfx_[i][3]<0.5 = 未初始化
    // (Lightning槽存vfxD≥1, 其余存sizeBase>0.5)
    void fillDefaultTypeVfx();
    // #2276 CPU端活跃类型位(发射器emitRate>0 ∪ lua spawn批): GPU积压早退帧也要并入掩码,
    // 使render()在任何一帧都能看到新激活类型 (粘滞位不丢: 早退帧禁回读, 保留上次快照)
    uint64_t cpuActiveTypeMask() const;
    float queryRainIntensity() const;
    void queryRainDrawParams(float& intensity, float& fallSpeedPx, float& opacity,
                             float& windFactor, float& density, float& streak, float& splash) const;
    // ===== DX11域渲染私有(子任务E; 实现见particle_system_dx11_render.cpp) =====
    // 全屏FS雨丝(DX: b1=FullscreenRainParams, t33/t34/t35/t39)
    // (#2361) 返回true=本帧实际绘制(无发射器早退=false) — FXAA内容门控消费
    void ensureRainProgram();
    bool drawFullscreenRain(bool testMode);
    // (#2622) 独立全屏彩虹FS(vs_fullscreen_rain大三角+fs_rainbow; b1=RainbowParams,
    // t34=atmos遮蔽) — 断开与雨pass的关联; 几何=显示参考域(归一化), 与UI
    // 十字参考圆对齐. 返回true=本帧实际绘制(FXAA内容门控消费)
    // (ensureRainbowProgram在public区供gen预热)
    bool drawAurora();
    bool drawRainbow();
    // (#2904) 镜头水滴(vs_fullscreen_rain大三角+fs_lens_rain; b1=LensRainParams,
    // t33=场景折射). 全屏雨开启时雨滴溅上镜头+滑落; 水滴数量/大小受降雨量,
    // 滑落姿态受风力风向; 强度=雨emitter vfxD平均(0=关). 画在mesh/bb之后
    // (贴镜头=最顶层), FXAA之前. 返回true=本帧实际绘制(FXAA内容门控消费)
    bool drawLensRain();
    // 水波sim族(DX: RG32F乒乓RTV+t48读SRV, PS draw非CS)
    void destroyRippleSim();
    void rippleDrop(float x, float y, float elW, float elH, float radiusPx, float strength);
    void rippleUpdateSim();
    void rippleStepSim();
    void drawFullscreenRipples(bool testMode);
    // FXAA后处理(内嵌HLSL翻译+乒乓scratch; render()末对粒子RT滤波)
    void applyFxaaPass(int w, int h);
    // 渲染域状态惰性创建: cb+固定功能状态对象(帧首幂等)
    void ensureRenderStateDX();
    // 渲染域VS/PS懒编译(kDom*=域选择; 失败熔断, adoptReloadProgs成功复位)
    void ensureRenderProgramsDX(int domain);
    void ensureMeshHostDX(int type);   // #2597 B2: per-type宿主懒编译(回退uber)
    bool hostKickBg_ = false;          // #2597 B2: 宿主冷缓存已kick后台(防每帧重试)
    // 诊断回读基建: 粒子池staging整拷/窗口拷+Map(GL GetBufferSubData同构)
    bool readParticlePoolDX(float* out, int nParticles) const;
    // 水波sim乒乓索引(DX; GL版在上方#ifndef块)
    int rippleWrite_ = 0;
    int rippleRead_ = 1;
    int rippleResolution_ = 256;
    float rippleDropAccum_ = 0.0f;
    // 渲染域懒编译失败熔断计数(≥3停试; adoptReloadProgs成功复位)
    int renderProgFailCnt_ = 0;
    bool queryRippleActive() const;
    void queryRippleDrawParams(float& dropRate, float& strength, float& perturbance,
                               float& radiusPx) const;
};

// 全局粒子系统实例
extern ParticleSystem* g_particleSystem;

// 全屏粒子专用第二实例 — 发射位置=全屏(5)的slot的emitter
// 路由到此系统: 独立世界=整个屏幕(原点=屏心), 独立物理域/边界, 永不设置
// 水面/地面mask(全屏鱼不受水面mask约束)。与主系统(图片区, RT=图片AABB)
// 完全隔离互不影响; 同一GL上下文/同一线程, 懒初始化于initParticleUI。
extern ParticleSystem* g_particleSystemFS;

// FS系统初始化(主系统init成功后、GL上下文内调用)
bool initParticleSystemFS();

// ============================================================================
// #2503 鼠标扫掠轨迹可视化快照(风主令#11682: CPU轨迹 vs GPU判定轨迹对比)
// — 主线程单线程写(updateAndRender/renderFsToPixels捕获) + 主线程读
// (renderer overlay绘制), RPC/Env线程只碰 g_sweepDebugCpu/Gpu(atomic), 无需锁。
// ============================================================================
struct SweepDebugBalloon {
    float x = 0, y = 0, z = 0;      // 世界px(旋转前pos)
    float size = 0;                 // 粒子size(1080基准)
    int variant = 0;                // 家族变体号(vrtPp=typeColor.y-22)
    bool isBubble = false;          // v9肥皂泡(圆域)
    int emId = -1;                  // 归属发射器(extra.y, -1=无)
    float va = 0.5f;                // 该粒子实参viewAngle(emitter链/全局回退)
};
struct SweepDebugSnap {
    double t = 0.0;                 // 快照时刻(墙钟秒)
    // CPU轨迹环副本(与上传GPU的uMouseTrail一致): [i]={x,y世界px, z=1有效
    // /2链头, w=age秒}; 时间序[0]最老→[7]最新
    float ring[8][4] = {};
    // 光标本帧(世界px): raw=cursorRaw, sm=平滑mouseWorld
    float rawX = 0, rawY = 0, smX = 0, smY = 0;
    // 屏幕raw光标轨迹(真值基准, 显示px y向下) — 环形96点
    float hx[96] = {}, hy[96] = {}, ht[96] = {};
    int hHead = 0, hN = 0;
    // 世界↔屏幕逆映射参数(捕获时刻; FS: 中心=屏心, kx=ky=k)
    float scopeCx = 0, scopeCy = 0, kx = 1, ky = 1;
    float rtW = 0, rtH = 0;         // RT尺寸px
    float worldW = 0, worldH = 0;   // 世界屏尺寸(uWorldScreen=显示窗口)
    bool flipH = false;
    float boundMinX = 0, boundMinY = 0, boundMaxX = 0, boundMaxY = 0;
    bool mouseInside = false;
    // 视角链: 全局回退值 + 家族发射器viewAngle(去重)
    float viewAngleGlobal = 0.5f;
    float famViewAngle[4] = {}; int famViewN = 0;
    // 气球/泡泡域样本(周期dumpFishDiagnostics(type=2)回读, 勿每帧)
    SweepDebugBalloon bal[48]; int balN = 0; double balT = 0.0;
};
// RPC particle.sweep_debug {on/cpu/gpu} 或 Lua fcc.env_set("particle.sweepDebug.
// cpu"/".gpu") 分别开关: CPU轨迹层(青=光标真值/绿=CPU轨迹环/红黄点)与GPU
// 判定层(品红=旧y·ca链/白=渲染表观位域/橙=旧正交域); 快照: [0]=主系统
// [1]=FS实例。默认全关(风主令#11698: API化+分开控制+默认不显示)。
extern std::atomic<bool> g_sweepDebugCpu;
extern std::atomic<bool> g_sweepDebugGpu;
extern SweepDebugSnap g_sweepDebug[2];

// 初始化/销毁全局实例
bool initParticleSystem(int maxParticles = 1048576);
void shutdownParticleSystem();

}  // namespace particles
