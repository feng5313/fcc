#pragma once
// ============================================================================
// particle_system.h — 纯GPU 3D粒子系统
//
// 核心设计:
//   - 粒子数据全部驻留GPU显存 (SSBO/RWStructuredBuffer)
//   - Compute Shader并行物理模拟 (Verlet/Euler积分)
//   - 真实感风场: GPU Perlin噪声 + 湍流扩散
//   - 碰撞检测: 地面反弹 + 边界裁剪
//   - 14+种粒子类型: 落叶/花瓣/蒲公英/纸片/火星/萤火虫/
//                     雪花/雨/冰雹/闪电/火焰/蒸汽/烟雾/烟花
//   - 程序化贴图: 所有粒子使用程序化生成的纹理
//
// 渲染管线:
//   CPU: 发射器参数 → GPU缓冲区
//   GPU: Compute Shader物理步进 → 顶点着色器(读取SSBO) → 片段着色器(纹理采样)
//   零CPU回读: 粒子位置永远在GPU内存中
// ============================================================================
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

namespace particles {

struct ParticleMesh; // 前向声明

// ============================================================================
// 粒子类型枚举
// ============================================================================
enum class ParticleType : uint32_t {
    Leaf        = 0,   // 落叶 (扁平旋转+漂移)
    Petal       = 1,   // 花瓣 (轻柔飘落)
    Dandelion   = 2,   // 蒲公英种子 (极轻+随风飘)
    Paper       = 3,   // 纸片 (翻滚+阻力)
    Spark       = 4,   // 火星 (上升+重力+衰减)
    Bird        = 5,   // 飞鸟 (3D模型+活动翅膀+鸟群编队; 原萤火虫槽位, 萤火虫已并入火星发光模型)
    Snow        = 6,   // 雪花 (双面 billboard 贴图面片 + 翻滚)
    Rain        = 7,   // 雨 (直线快速下落 → 落地配套水花/水波)
    Hail        = 8,   // 冰雹 (快速下落+反弹)
    Lightning   = 9,   // 闪电 (瞬时+闪灭)
    Fire        = 10,  // 火焰 (上升+湍流)
    Steam       = 11,  // 蒸汽 (上升+扩散)
    Smoke       = 12,  // 烟雾 (上升+扩散+消散)
    Firework    = 13,  // 烟花 (爆炸+重力下落+闪烁)
    Splash      = 14,  // [已删除] 旧独立水花 — 加载时重映射为 Ripple
    Ripple      = 15,  // 全图水波开关 (DX11: jquery.ripples 后处理扭曲场景 RT)
    Insect      = 16,  // 昆虫 (3D模型+活动翅膀+鼠标交互)
    Count
};

// 获取类型名称
inline const char* typeName(ParticleType t) {
    switch (t) {
        case ParticleType::Leaf:      return "落叶";
        case ParticleType::Petal:     return "花瓣";
        case ParticleType::Dandelion: return "蒲公英";
        case ParticleType::Paper:     return "纸片";
        case ParticleType::Spark:     return "火星";
        case ParticleType::Bird:      return "飞鸟";
        case ParticleType::Snow:      return "鱼群";   // #1699 原雪花槽位=鱼群特效
        case ParticleType::Rain:      return "雨";
        case ParticleType::Hail:      return "雪雹陨"; // #1699 冰雹槽位=雪雹陨
        case ParticleType::Lightning: return "闪电";
        case ParticleType::Fire:      return "火焰";
        case ParticleType::Steam:     return "云雾";
        case ParticleType::Smoke:     return "烟雾";
        case ParticleType::Firework:  return "烟花";
        case ParticleType::Splash:    return "水波"; // 旧槽位名 → 全图水波
        case ParticleType::Ripple:    return "水波";
        case ParticleType::Insect:    return "昆虫";
        default: return "未知";
    }
}

// 各类型特效参数默认值
inline void getDefaultVfx(ParticleType t, float& a, float& b, float& c) {
    switch (t) {
    case ParticleType::Rain:      a=0.85f; b=0.70f; c=0.65f; break; // 密度/雨丝粗细/水花
    case ParticleType::Snow:      a=2.0f;  b=0.60f; c=-0.20f; break; // #1699R6h6 鱼群: a=尾摆频率覆盖(Hz), b=尾摆幅度(自vfxC迁入, VS sway消费), c=鼠标吸引(#8346风主钦定默认-0.2轻排斥; 锦鲤fsv2/3/7例外=+0.3, 见getFishMouseAttract; 与昆虫/鸟同源CS力块)
    case ParticleType::Hail:      a=1.15f; b=1.10f; c=0.85f; break; // #1699 雪雹陨: 晶透/切面/沟壑
    case ParticleType::Lightning: a=2.0f; b=100.0f; c=0.80f; break; // 粗细/抖动幅度/分支概率
    case ParticleType::Fire:      a=0.90f; b=0.75f; c=0.75f; break; // 强度/湍流/热度
    case ParticleType::Firework:  a=0.85f; b=0.70f; c=0.65f; break; // 爆点亮度/曳尾/余烬闪烁
    case ParticleType::Bird:      a=6.0f;  b=0.0f;  c=-0.20f; break; // 扇翅频率(Hz)/发光(保留0)/鼠标吸引 (语义同昆虫)
    case ParticleType::Steam:     a=0.80f; b=0.85f; c=0.40f; break; // 密度/柔软/变化 — 变化默认缓滚
    case ParticleType::Smoke:     a=0.80f; b=0.50f; c=2.00f; break; // 密度/扩散速度/升腾速度(0~10,默认2) (v58升腾烟系)
    case ParticleType::Splash:    // 兼容旧存档 → 与全图水波同默认
    case ParticleType::Ripple:    a=0.30f; b=0.50f; c=0.30f; break; // 水面远近(0~1)/折射幅度/涟漪强度 (衰减见 vfxD)
    case ParticleType::Insect:    a=6.0f;  b=0.0f;  c=-0.20f; break; // 翅膀频率(Hz)/发光强度(玄幻变体在切换时设1.0)/鼠标吸引
    default:                      a=0.70f; b=0.60f; c=0.50f; break;
    }
}

/// 四级特效默认值（水波:衰减; 火焰:分离度; #1699R3c 鱼群:编队紧凑度; 雪雹陨:自发光强度）
inline float getDefaultVfxD(ParticleType t) {
    switch (t) {
    case ParticleType::Splash:
    case ParticleType::Ripple: return 0.60f; // #1654: 衰减速度默认0.60
    case ParticleType::Fire:   return 1.00f; // 分离度: 1=发射域×3 (4→12)
    case ParticleType::Lightning: return 7.0f; // 递归深度 1-8
    case ParticleType::Snow:   return 1.00f; // #1699R3c 鱼群: 编队紧凑度 1=标定间距 (0.4稀散~1.8紧密)
    case ParticleType::Hail:   return 0.60f; // #1699R3c 雪雹陨: 自发光强度 (0灭~1.5爆闪, 0.6≈R3观感)
    default:                   return 0.60f;
    }
}

/// 五级特效默认值（水波透视; 火焰: 喷射方向角度0~360°, 0=上 #1686i与面板风向同语义;
///                  #1699R6h4 雪雹陨: 坠速倍率 — 滑条已删除, 内部恒1.0标定）
inline float getDefaultVfxE(ParticleType t) {
    switch (t) {
    case ParticleType::Splash:
    case ParticleType::Ripple: return 0.80f; // 透视效果 (默认开启8成)
    // #1699R6 (风主#8039): 鱼群独立透视参数已删除 — 复用水波(Ripple)透视参数,
    // 鱼群水下近大远小/折射透视全部跟随水波emitter的vfxE
    case ParticleType::Snow:   return 0.0f; // (废弃: 旧0.55鱼群水波透视)
    case ParticleType::Hail:   return 1.00f; // #1699R6h4 雪雹陨: 坠速倍率(滑条已删, 恒1.0)
    case ParticleType::Fire:   return 0.0f; // #1686i: 喷射方向0~360°(0=上,90=右,顺时针); 旧时钟12=上→0
    case ParticleType::Lightning: return 199.0f; // 光晕色相 (°), fl.html 默认 #38bdf8 ≈ 199°
    default:                   return 0.0f;
    }
}

/// 六级特效默认值（水波:波纹速度倍率; 昆虫/飞鸟: 飞行速度倍率; #1699R6h4 雪雹陨: 旋转翻滚倍率 — 滑条已删除, 内部恒1.0标定）
inline float getDefaultVfxF(ParticleType t) {
    switch (t) {
    case ParticleType::Splash:
    case ParticleType::Ripple: return 0.6f; // #1654: 波纹速度默认0.6 (范围0~2)
    case ParticleType::Insect: return 1.0f; // #1674: 飞行速度倍率 1=各模型原生速度
    case ParticleType::Bird:   return 1.0f; // #1679: 飞行速度倍率 1=各鸟种原生速度
    case ParticleType::Snow:   return 1.0f; // #1699 鱼群: 游速倍率 1=原生
    case ParticleType::Hail:   return 1.0f; // #1699R6h4 雪雹陨: 翻滚倍率(滑条已删, 恒1.0)
    default:                   return 0.0f;
    }
}

// ============================================================================
// per-type 独立默认值: 微风系数 / 声浪系数 / 像素碰撞
// ============================================================================
/// 微风系数默认值 (控制微风触发水波的概率/风力叠加)
inline float getDefaultBreeze(ParticleType t) {
    // #1643: 雨默认不受微风影响 (全屏程序化雨帘自带风向倾斜, 微风叠加反而破坏雨丝形态)
    if (t == ParticleType::Rain) return 0.0f;
    // #1733(风主#8167): 云雾默认不受微风影响
    if (t == ParticleType::Steam) return 0.0f;
    // R10f(A4风主#8039): 鱼群默认不受微风影响 — 水下鱼无风语义
    if (t == ParticleType::Snow) return 0.0f;
    // #7847: 落叶/花瓣/纸片 — fcc.jpg落叶柳叶实测值
    if (t == ParticleType::Leaf || t == ParticleType::Petal ||
        t == ParticleType::Paper)
        return 10696.0f;
    return 20000.0f; // 其余粒子统一: 受微风影响
}

/// 声浪系数默认值 (控制声浪触发水波/风力叠加)
inline float getDefaultAirwave(ParticleType t) {
    // #1643: 雨默认不受声浪影响
    if (t == ParticleType::Rain) return 0.0f;
    // #1733(风主#8167): 云雾默认不受声浪影响
    if (t == ParticleType::Steam) return 0.0f;
    // R10f(A4风主#8039): 鱼群默认不受声浪影响 — 水下鱼无声浪语义
    if (t == ParticleType::Snow) return 0.0f;
    // #7847: 落叶/花瓣/纸片 — fcc.jpg落叶柳叶实测值
    if (t == ParticleType::Leaf || t == ParticleType::Petal ||
        t == ParticleType::Paper)
        return 8576.0f;
    return 15000.0f; // 其余粒子统一: 受声浪影响
}

/// 像素碰撞默认值
inline bool getDefaultPixelCollision(ParticleType t) {
    (void)t;
    return false; // 所有粒子统一: 默认关闭像素碰撞
}

// ============================================================================
// 粒子类型物理参数 (每种类型有不同的物理行为)
// ============================================================================
struct TypeParams {
    float gravity = 9.8f;        // 重力加速度 (m/s², 统一常量, 所有类型相同)
                                 // GPU端转为980 px/s². 质量>0下落, <0上升(浮力), 0漂浮
    float windFactor = 1.0f;     // 风力影响系数 (0=不受风, 1=完全受风)
    float sizeBase = 10.0f;      // 基础大小 (像素)
    float sizeVariance = 3.0f;   // 大小随机范围
    float lifeBase = 5.0f;       // 基础寿命 (秒)
    float lifeVariance = 2.0f;   // 寿命随机范围
    float speedBase = 1.0f;      // 初始速度
    float speedVariance = 0.5f;  // 速度随机范围
    float rotationSpeed = 1.0f;  // 旋转速度
    float bounceFactor = 0.0f;   // 反弹系数 (0=不弹, 1=完全弹)
    float glowIntensity = 0.0f;  // 发光强度
    float turbulenceFactor = 1.0f; // 湍流影响系数
    int textureIndex = 0;        // 在纹理图集中的索引
};

// 获取预设物理参数
TypeParams getDefaultParams(ParticleType type);
// 获取类型默认惯性质量 (正=下落, 负=上升浮力, 0=漂浮)
float getDefaultMass(ParticleType type);

// ============================================================================
// 发射器配置
// ============================================================================
enum class EmitterShape : uint32_t {
    Point    = 0, // 点
    Box      = 1, // 长方体
    Sphere   = 2, // 球体
    Disk     = 3, // 圆盘 (XZ平面)
    Line     = 4, // 线段
    Cone     = 5, // 锥体
    DiskXY   = 6, // #1696: XY平面圆盘 (固定位置+半径: 出生点/飞鸟昆虫活动范围)
};

struct EmitterConfig {
    ParticleType type = ParticleType::Leaf;
    EmitterShape shape = EmitterShape::Box;
    // 发射区域参数
    float posX = 0.0f, posY = 0.0f, posZ = 0.0f;  // 中心位置
    float sizeX = 100.0f, sizeY = 100.0f, sizeZ = 100.0f; // 区域大小
    // 发射速率 (粒子/秒)
    float emitRate = 50.0f;
    int maxParticles = 5000;
    // 初始速度方向 (for Cone/Line)
    float dirX = 0.0f, dirY = -1.0f, dirZ = 0.0f;
    float coneAngle = 30.0f; // 度
    // #1699R8: 特写静态展台标志 (auto-test特写API专用; viewParams.w上传, 生产恒0)
    float closeupStatic = 0.0f;
    // 物理参数覆盖 (负值=使用类型默认)
    float gravityOverride = -1.0f;
    float windFactorOverride = -1.0f;
    float sizeOverride = -1.0f;
    float lifeOverride = -1.0f;
    float speedOverride = -1.0f;   // 初速度/下落速度覆盖 (px/s, 负=类型默认)
    float massOverride = -999.0f;  // 惯性质量 (正=下落, 负=上升浮力, 0=漂浮, -999=使用类型默认)
    // 纹理
    int textureIndex = -1; // -1=使用类型默认纹理
    // 颜色 (HSL)
    float colorHue = -1.0f;        // 负值=默认; 随机模型时GPU侧强制用贴图经典色
    float colorSaturation = -1.0f;
    float colorLightness = -1.0f;
    float colorAlpha = 1.0f;       // 透明度 (0~1, 默认1.0=不透明)
    // 发射小数累积器 (CPU端维护, 防止低发射率丢帧)
    float emitAccumulator = 0.0f;
    // 类型特效参数 (雨/雪/闪电/体积火雾烟等, 含义随类型变化)
    float vfxA = 0.7f;  // 主强度: 雨痕长度/雪蓬松/闪电粗细/火焰强度/雾密度…
    float vfxB = 0.6f;  // 次级: 水花/闪光/闪电抖动/湍流/柔软度…
    float vfxC = 0.5f;  // 三级: 水波/翻滚/闪电分支概率/热度/扩散…
    float vfxD = 0.6f;  // 四级: 水波衰减 / 闪电递归深度(1-8)
    float vfxE = 0.0f;  // 五级: 水波透视; 闪电: 光晕色相(兼容旧档)
    float vfxF = 0.0f;  // 六级: 水波波纹速度; 昆虫飞行速度倍率(#1674)
    // 闪电光晕 RGB (直接存储, 避免色相往返导致 ColorEdit 自动恢复)
    float glowR = 0.2196f, glowG = 0.7412f, glowB = 0.9725f; // #38bdf8
    // 烟花音效音量 (0~1; 其它类型忽略)
    float sfxVolume = 1.0f;
    // 烟花随机模型: 同时存在的模型种类上限 (1~10)
    int fwMaxRandomKinds = 3;
    // 各向异性 (per-emitter: xyz=颜色, w=强度, 0=关)
    float anisoR = 0.0f, anisoG = 0.0f, anisoB = 0.0f;
    float anisoStrength = 0.0f; // 0=关闭
    // 法线贴图 (per-emitter)
    bool normalMapEnabled = true;
    float normalStrength = 0.3f;
    // 方向光照 (per-emitter: 渲染时从emitter读取, 不再用全局值)
    float lightDirRoll = 90.0f;   // 水平角度 (度, 0-360)
    float lightDirPitch = 0.0f;   // 仰角度 (度, 0-360; 0=正面全亮, 默认0)
    float lightDirStr = 1.0f;     // 强度: 0=纯环境光, 1=默认, 2=强
    float envAmbientCoef = 1.0f;  // 环境光系数: 0~2, 默认1.0
    // #1699R6 per-emitter 视角 (0=俯视 … 0.5=平视 … 1=仰视):
    // 风主#8039"调一个粒子视角所有粒子都变"根因=旧全局viewAngle_所有program共用
    // → 视角滑条per-slot化, applyEmitterPose写入本emitter, VS/排序CS按粒子归属读取
    float viewAngle = 0.5f;
    // 外部风力叠加系数 (per-emitter: 微风/声浪对该emitter的影响倍率)
    float breezeScale = 0.0f;     // 微风系数 (0=不受微风影响)
    float airwaveScale = 0.0f;    // 声浪系数 (0=不受声浪影响)
    // per-emitter 面板风场 (#1655): 每个 emitter 独立的风力/湍流
    // (风力滑条×风向→世界向量; 湍流强度0~N)。
    // #1686f: NAN=未设置(上传GPU时→0)。禁止数值哨兵(-1):
    // 9点风向X=-30/6点风向Y=-30是合法负风, 旧">=0才有效"判断把向左/向下风
    // 当"未设置"清零 → 9点风变无风只剩升腾(#7987)
    float windBaseX = std::numeric_limits<float>::quiet_NaN();
    float windBaseY = std::numeric_limits<float>::quiet_NaN();
    float windTurbulence = std::numeric_limits<float>::quiet_NaN();
    // 像素碰撞 (per-emitter: 控制该emitter粒子是否与背景像素边界碰撞)
    bool pixelCollision = false;
    // 星尘开关 (per-emitter: 昆虫炫彩蝶/小精灵飞行时散落星尘粒子)
    bool stardustEnabled = false;
    // 发射位置模式 (与面板 emitPositionMode 同步; 飞鸟物理按此约束飞行范围)
    // 0=全图, 1=顶部, 2=底部, 3=逆风侧, 4=固定位置
    // #1696: 模式4+半径时 shape=DiskXY, sizeX/sizeY=半径px → 出生圆盘/飞鸟昆虫活动范围;
    //        昆虫(16)同飞鸟把 emitPositionMode 传入 extraParams.x 供CS读取
    int emitPositionMode = 0;
    // #7949: 一次性平移增量 (十字星拖动/位置滑条变化时累加; 上传GPU后清零)
    // GPU物理CS把归属本emitter的已有粒子 pos += shift → 粒子实时跟随而非原地重新发射
    float shiftX = 0.0f;
    float shiftY = 0.0f;
};

// ============================================================================
// 全局环境参数
// ============================================================================
struct Environment {
    // 风场参数 (GPU Perlin噪声)
    float windBaseX = 0.5f;       // 基础风速 (m/s)
    float windBaseY = 0.0f;
    float windBaseZ = 0.0f;
    float windTurbulence = 0.5f;  // 湍流强度 (0~1)
    float windScale = 0.1f;       // 噪声空间尺度
    float windTimeScale = 0.3f;   // 时间变化速度

    // 微风叠加风力 (与面板风力分离, GPU端按per-type breezeScale放大)
    float breezeWindX = 0.0f;     // 微风力X (已含坐标系翻转)
    float breezeWindY = 0.0f;     // 微风力Y
    // 声浪叠加风力 (directWind + clothWind, GPU端按per-type airwaveScale放大)
    float airwaveWindX = 0.0f;    // 声浪力X (已含坐标系翻转)
    float airwaveWindY = 0.0f;    // 声浪力Y

    // 碰撞平面 (地面)
    float groundY = -200.0f;      // 地面Y坐标
    float groundBounce = 0.3f;    // 地面反弹系数

    // 边界 (粒子超出边界后回收到发射器)
    float boundMinX = -500.0f, boundMaxX = 500.0f;
    float boundMinY = -300.0f, boundMaxY = 500.0f;
    float boundMinZ = -500.0f, boundMaxZ = 500.0f;

    // 全局缩放
    float worldScale = 1.0f;      // 1像素 = worldScale 米

    // 时间
    float time = 0.0f;
    float deltaTime = 0.016f;

    // 视图增量 (每帧图片拖动/缩放产生的坐标空间偏移)
    float viewDeltaX = 0.0f;
    float viewDeltaY = 0.0f;
    float viewScale = 1.0f;   // 本帧图片缩放比 (1=无缩放)
    float viewPivotX = 0.0f;  // 缩放枢轴=旧图片中心 (粒子世界)
    float viewPivotY = 0.0f;

    // 昆虫鼠标交互: 粒子世界坐标 (原点=屏幕中心, Y轴向上)
    // attractStrength: -1~1, 负=驱散, 正=吸引, 0=无效果 (动态调制值: 含cooldown/长按渐变)
    // mouseAttractBase: 面板当前slot的|鼠标吸引|原始值 (#1667: uMouse.z归一化激活度的除数;
    //                  物理CS按粒子归属emitter的|vfxC|重建实际吸引强度 — 多昆虫发射器不互串)
    // scatterImpulse: >0 时施加径向散开冲量 (鼠标左键点击/声浪低音触发), 每帧CPU端衰减
    float mouseWorldX = 0.0f;
    float mouseWorldY = 0.0f;
    float attractStrength = 0.5f; // 默认0.5吸引
    float mouseAttractBase = 0.2f; // 默认昆虫面板|vfxC|=0.2
    float scatterImpulse = 0.0f;  // 瞬时散开冲量 (CPU端每帧×0.85衰减)
    bool  mouseInside = false;    // 鼠标是否在粒子画面区域内
};

// ============================================================================
// 粒子系统状态
// ============================================================================
struct SystemStats {
    int activeParticles = 0;
    int maxParticles = 0;
    float avgLife = 0.0f;
    int emitAccumulator = 0; // 发射累积器 (浮点→整数)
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
    void killAllParticles(); // 杀死所有活跃粒子, 重建空闲列表
    int addEmitter(const EmitterConfig& config);

    // 移除发射器
    void removeEmitter(int id);
    void clearEmitters();

    // 获取发射器配置 (可修改)
    EmitterConfig& getEmitter(int id) { return emitters_[id]; }
    int getEmitterCount() const { return (int)emitters_.size(); }
    // 保存/恢复全部发射器 (用于 renderSingleParticleToPixels 内部状态隔离)
    std::vector<EmitterConfig> getEmitters() const { return emitters_; }
    void setEmitters(const std::vector<EmitterConfig>& ems) { emitters_ = ems; emitterFreeList_.clear(); }

    // 设置环境参数
    void setEnvironment(const Environment& env) { env_ = env; }
    Environment& getEnvironment() { return env_; }

    // 设置屏幕尺寸 (用于渲染投影)
    void setScreenSize(int w, int h) { screenW_ = w; screenH_ = h; }
    // #1778R7: 设置世界屏幕尺寸(显示空间=粒子世界坐标域, 与RT尺寸分离)
    void setWorldScreenSize(int w, int h) { worldW_ = w; worldH_ = h; }
    // #1778R19/R21: mask矩形鱼域坐标计算与mesh VS绑定(鱼透视v坐标)
    void computeFishMaskRect(float &rcx, float &rcy, float &rhw, float &rhh) const;
    void bindFishMaskRectUniforms(uint32_t program);

    // 碰撞/场景折射纹理
    void setCollisionTexture(uint32_t tex) { collisionTexture_ = tex; }
    // Perlin法线贴图纹理 (TEXTURE4)
    void setPerlinNormalTex(uint32_t tex) { perlinNormalTex_ = tex; }
    void setPixelCollisionEnabled(bool en) { enablePixelCollision_ = en; }
    // sceneUVMode: 0=全屏UV(验收棋盘), 1=图片UV(ImageArea 原图折射)
    void setSceneUVMode(int mode) { sceneUVMode_ = mode; }
    // 仅在实际上传了场景图时为 true (禁止空黑纹理被当成处处暗部)
    void setHasSceneBg(bool v) { hasSceneBg_ = v; }
    bool hasSceneBg() const { return hasSceneBg_; }
    /// 地面属性线框 mask (R8, 图片 UV); r8=nullptr 或 res<=0 → 清除
    /// uvLocal: true=粒子 FBO 即图片矩形 (ImageArea), frag 直接映射图片 UV
    void setGroundMask(const uint8_t* r8, int res,
                       float centerX, float centerY, float dispW, float dispH,
                       float cosR, float sinR, bool uvLocal = true);
    void clearGroundMask();
    /// 水面 mask: 雨帘假水花避开此区域 (与 DX 真水波共存)
    void setWaterMask(const uint8_t* r8, int res,
                      float centerX, float centerY, float dispW, float dispH,
                      float cosR, float sinR, bool uvLocal = true);
    void clearWaterMask();
    /// 天空/障碍 atmos mask: mode 0=关, 1=天空(云雾仅内), 2=障碍(天气效果避让)
    void setAtmosMask(const uint8_t* r8, int res, int mode,
                      float centerX, float centerY, float dispW, float dispH,
                      float cosR, float sinR, bool uvLocal = true);
    void clearAtmosMask();
    void setImgRectFbo(float left, float bottom, float width, float height) {
        imgRectFbo_[0] = left; imgRectFbo_[1] = bottom;
        imgRectFbo_[2] = width; imgRectFbo_[3] = height;
    }
    void setWindowBounds(int x, int y, int w, int h) {
        winX_=x; winY_=y; winW_=w; winH_=h;
    }
    // 视角: 0=俯视 … 0.5=平视 … 1=仰视 (渲染 VS 绕 X 旋转)
    void setViewAngle(float a) { viewAngle_ = a; }
    float getViewAngle() const { return viewAngle_; }
    // 昆虫展示模式: 1=单粒子展示(头向上翅膀展平居中, 仅影响炫彩蝶渲染), 0=正式飞行
    void setInsectDisplayMode(bool m) { insectDisplayMode_ = m ? 1.0f : 0.0f; }
    bool getInsectDisplayMode() const { return insectDisplayMode_ > 0.5f; }
    // 设置纹理图集UV (每次纹理更新后调用)
    void setAtlasUVs(const float* uvs, int count);
    // #1674: 清除火焰粒子 — 发射器销毁/隐藏时CPU置标志, 物理CS对type=10置life=0
    void killFireParticles();
    // #1675: 清除指定类型的所有粒子 (下一帧物理CS置life=0) — 参数变更即时重发射;
    // 水波(t15)/雨(t7)无持久粒子状态, 调用无效果
    void killTypeParticles(int typeIdx);
    // 设置3D网格数据 (上传到GPU SSBO供mesh渲染)
    void setMeshData(const struct ParticleMesh* meshes, int count);
    // 复用UBO
    void ensureUBO();

    // 每帧更新: GPU物理步进
    void update(float dt);

    // #1778 出图后卡死根治: compute program 预热 — 必须**在使用该GL上下文的
    // 最终线程**(主线程接入后, pumpParticleAsync stage1)调用! 实验结论:
    // 驱动SASS JIT成本是thread-local的 — 后台线程warmup(各~2.1s)对迁移后的
    // 主线程无效(首帧emit提交再付~1.9s, [upd-slow]探针实测), 且NV driver
    // cache跨进程不复用(每次启动都要付)。stage1主线程warmup一次性收取全部
    // lazy(时点=图片显示后约2s, 粒子尚未渲染), 其后首帧update零lazy。
    // 全部1-group最小dispatch对死槽零副作用(physics死槽early-return /
    // emit emitterCount=0全退 / defrag重建死槽freeList下帧Pass0重build /
    // compact死槽零输出); 1×1 R8代理mask纹理保证TEXTURE7采样路径完整JIT。
    void warmupCompute();

    // === #1778-R3 出图后冻结根治(Z3: phys最后提交+计时gate) ===
    // 实测: ①2s成本=phys dispatch提交后驱动的ctx内部锁工作(per-thread绑定,
    // 付过永久免费); ②提交本身免费, 但锁内任何后续GL调用(含MakeCurrent/fence/
    // flush)阻塞等待; ③DX11渲染不受GL锁影响。
    // 方案: stage1 applySettings后 warmupComputeAsync() 提交 defrag+phys
    // (phys=最后一个GL调用, 之后立即return且保持ctx current不释放), 主线程
    // 3.5s内零GL调用(stage37纯计时gate), 锁释放后收尾链(2→3→35→36)继续,
    // 粒子开跑 — 主循环全程无冻结帧; emit/compact(~0.2s)由粒子首帧付(无感)。
    void warmupComputeAsync();

    // === #1778 Z6b: 分段warmup(出鱼优先) — warmup全量2.4s中phys首dispatch
    // specialization独占~2.2s; 拆开让emit/compact先热(~0.25s)即产首帧,
    // 鱼群随出图立显(静止), phys账随后付完才开始游动 ===
    void warmupComputePrePhys();   // stage=1: 基线+defrag+emit+compact (跳phys)
    void warmupComputePhysOnly();  // stage=2: 仅phys段(dispatch+glFinish ~2.2s)

    // Z6b: 置true后update()跳过phys dispatch(绑定/uniform照常, 仅跳dispatch+
    // barrier) — 配合首帧先出; physDeferred期间粒子保持emit出生位置静止
    void setPhysDeferred(bool v) { physDeferred_ = v; }
    bool physDeferred() const { return physDeferred_; }

    // === #1778 Z6c-v2: 首帧鱼立现 (R11重构: 出生回归GPU cs_emit单源) ===
    // rippleSimDeferred: 首帧跳过水面sim初始化(3程序编译+FBO) — part2再启
    void setRippleSimDeferred(bool v) { rippleSimDeferred_ = v; }
    // === #1778 R11(风主#8379钦定纯GPU): GPU鱼群爆发 — CPU仅调度"本帧发射
    // 数量"(本就是CPU职责), 出生采样/水域rejection/初速全部由cs_emit单源
    // 执行(旧cpuBurstEmitFish CPU复刻路径整体删除 — 双源不同步=出生在
    // mask外的根因); emit CS JIT实测仅4ms(warmup已预热), emitDeferred
    // 机制一并删除。waitMask=true: 水面mask数据未就绪(waterMaskActive_=
    // false)时保留pending逐帧重试, 就绪帧才放行burst — 保证burst出生
    // 必经水域rejection; waitMask=false(场景无水面): 无mask语义=发射盒
    // 出生(旧行为), 立即消费。
    void setGpuBurstPending(int n, bool waitMask) {
        gpuBurstPending_ = n;
        gpuBurstWaitMask_ = waitMask;
    }

private:
    // warmup共享提交序列 (sync=false: 各段间glFinish分段计时, 尾部同步等完;
    // sync=true: defrag+phys提交后立即return — 见上方Z3注释)
    // stage: 0=全量 1=prePhys(跳phys段) 2=physOnly(仅phys段) — #1778 Z6b
    void warmupComputeImpl(bool asyncMode, int stage = 0);
    bool physDeferred_ = false;   // #1778 Z6b: update()跳过phys dispatch(首帧先出)
    bool rippleSimDeferred_ = false; // #1778 Z6c-v2: 首帧跳过水面sim init
    int gpuBurstPending_ = 0;     // #1778 R11: GPU burst待发数(鱼群发射器)
    bool gpuBurstWaitMask_ = false; // R11: 等水面mask就绪再消费burst

public:

    // R3d(#8090): compact分类计数异步消费 — 帧首(update提交前)调用。
    // fence非阻塞探测上一拍GPU copy, 完成才回读刷新last*Alive_; 否则零阻塞沿用旧值。
    bool tryConsumeCompactCounters();

    // 渲染粒子 (使用当前绑定的渲染后端)
    // textureAtlas: 纹理图集的GPU纹理句柄
    void render(uint32_t textureAtlas);
    const SystemStats& getStats() const { return stats_; }

    // === 测试接口: 直接写入单粒子数据到SSBO并渲染 ===
    // 写入一个正面朝向(pitch=0,roll=0)的静态粒子, 跳过物理模拟
    void injectSingleParticle(int type, int texIdx, float hue, float lightness,
                              float size, float posZ = 0.0f, float rollDeg = 0.0f, float pitchDeg = 0.0f);
    // 仅渲染(不执行update/physics/emit)
    void renderOnly(uint32_t textureAtlas);
    // 棉花白云光照方向
    void setLightDir(float roll, float pitch, float strength) { lightDirRoll_ = roll; lightDirPitch_ = pitch; lightDirStr_ = strength; }

    // #1699R6h9: GL水波折射 (鱼mode4折射直采GL自有水波模拟器, 无CPU回读)
    // main_dx11 每帧传入 dx11ripples 同源风生微波参数 (#1652)
    void setRippleWindParams(float persp, float perturbance,
                             float wDirX, float wDirY, float wAmp,
                             float turbAmp, float windPhase, float turbPhase, float gustAmp) {
        ripplePersp_ = persp; ripplePerturbance_ = perturbance;
        rippleWindDirX_ = wDirX; rippleWindDirY_ = wDirY; rippleWindAmp_ = wAmp;
        rippleTurbAmp_ = turbAmp; rippleWindPhase_ = windPhase;
        rippleTurbPhase_ = turbPhase; rippleGustAmp_ = gustAmp;
    }
    // #1699R6h9: DX落点桥 — dx11ripples 转发钩子排队 (图片UV, v=0顶; 线段端点;
    // radiusPx/strength 为 DX 透视衰减后值)。仅排队, rippleStepSim 在 GL 上下文消费。
    void rippleQueueDrop(float iu0, float iv0, float iu1, float iv1,
                         float radiusPx, float strength);

    // v50: 全局环境光颜色(图片平均色) + 环境光系数
    void setEnvAmbient(float r, float g, float b) { envAmbientR_ = r; envAmbientG_ = g; envAmbientB_ = b; }
    void setEnvAmbientCoef(float c) { envAmbientCoef_ = c; }
    float envAmbientR() const { return envAmbientR_; }
    float envAmbientG() const { return envAmbientG_; }
    float envAmbientB() const { return envAmbientB_; }

    // v37: 各向异性 (per-emitter, 写入所有emitter)
    void setAniso(float r, float g, float b, float strength) {
        for (auto& em : emitters_) { em.anisoR = r; em.anisoG = g; em.anisoB = b; em.anisoStrength = strength; }
    }
    void setNormalMapEnabled(bool e) {
        for (auto& em : emitters_) em.normalMapEnabled = e;
    }
    void setNormalStrength(float s) {
        for (auto& em : emitters_) em.normalStrength = s;
    }
    void setDebugMode(int m) { debugMode_ = m; }
    void setTestFlags(int f) { testFlags_ = f; }

    // === auto-test 专用: 覆盖 typeVfx (在 injectSingleParticle 之后、renderOnly 之前调用) ===
    void setTypeVfxForTest(int typeIdx, float a, float b, float c) {
        if (typeIdx >= 0 && typeIdx <= 16) {
            typeVfx_[typeIdx][0] = a; typeVfx_[typeIdx][1] = b; typeVfx_[typeIdx][2] = c;
        }
    }
    // auto-test专用: 覆盖per-type光照/各向异性/法线 (在injectSingleParticle之后、renderOnly之前)
    // R9n76: 置位typeLightTestSet_ — renderOnly兜底(typeLight_[i][2]<0.01时回填
    // 全局默认)会破坏全黑验证用例(lr/lp/ls=0+amb=0), 已test注入的槽跳过兜底
    void setTypeLightForTest(int typeIdx, float roll, float pitch, float str, float ambient) {
        if (typeIdx >= 0 && typeIdx <= 16) {
            typeLight_[typeIdx][0] = roll;
            typeLight_[typeIdx][1] = pitch;
            typeLight_[typeIdx][2] = str;
            typeLight_[typeIdx][3] = ambient;
            typeLightTestSet_[typeIdx] = true;
        }
    }
    void setTypeAnisoForTest(int typeIdx, float r, float g, float b, float s) {
        if (typeIdx >= 0 && typeIdx <= 16) {
            typeAniso_[typeIdx][0] = r; typeAniso_[typeIdx][1] = g;
            typeAniso_[typeIdx][2] = b; typeAniso_[typeIdx][3] = s;
        }
    }
    void setTypeNormalForTest(int typeIdx, float useNormal, float strength) {
        if (typeIdx >= 0 && typeIdx <= 16) {
            typeNormalWind_[typeIdx][0] = useNormal;
            typeNormalWind_[typeIdx][1] = strength;
        }
    }
    void setEnvTimeForTest(float t) { env_.time = t; }
    // 固定种子 (测试用): -1=随机(默认), >=0=固定种子
    void setTestSeed(int seed) { testSeed_ = seed; }
    // R9n69q: auto-test正交门控 (1=mesh VS相机拉远15倍压平透视, 形态评估无失真)
    void setTestOrtho(float v) { testOrtho_ = v; }
    // R9n99m15: VS顶点dump (鲨变体展开顶点经全变换rp回读, 渲染管线真值定位)
    void setMeshVertDump(int on) { meshDumpArmed_ = on; }
    // #7934: 注入粒子寿命比覆盖 (测试用): -1=按类型默认, 0..1=固定剩余寿命比
    void setTestLifeRatio(float r) { testLifeRatio_ = r; }

    // 获取particleSSBO句柄 (供test_runner直接读回粒子数据)
    uint32_t getParticleSSBO() const;

    // 读取第一个存活粒子的数据 (供test_runner使用)
    // out: 24 floats (posSize, velLife, rotation, angVel, typeColor, extra)
    // 返回粒子索引, -1=没有存活粒子
    int readFirstAliveParticle(float out[24], int maxSearch = 0) const;
    // #1699R5 诊断: 全池alive粒子按type统计 + 第一颗type4(火星)详情
    // (idx,x,y,size,life,texIdx,vx,vy) — 拖尾/爆炸spawn链验证, auto-test专用
    void debugScanTypeCounts(int counts[17], float firstType4[8], float firstType8[8] = nullptr) const;
    // #1699R3: auto-test鱼群编队验收 — 回读全部活粒子位置(xyz三元组平铺)
    int readAliveParticlePositions(std::vector<float>& out, int maxN = 4096) const;
    // #1699R12 A2游动行为验收 — 回读全部活粒子状态, 每粒子7 floats:
    // (px,py,pz, vx,vy,vz, yaw) yaw=SSBO槽15(angVel.w, CS持久化航向,
    // 语义=atan(-dx,-dz)→航向向量(dx,dz)=(-sin,-cos)); 槽索引顺序=配对稳定
    int readAliveParticleStates(std::vector<float>& out, int maxN = 4096) const;
    // #1699R16 鱼轨迹诊断(#8308): 同上, 但每粒子8 floats, 首位=SSBO槽索引
    // (出生→销毁全程跟踪配对, 不依赖窗内无生死假设); maxSlots限制回读槽范围
    // (活粒子恒在物理CS窗口内低槽位, 小范围回读供每帧高频调用)
    int readAliveParticleStatesSlot(std::vector<float>& out, int maxN = 4096,
                                    int maxSlots = 0) const;
    // #1762R19b 漂移诊断(风主#8314续"鱼整体漂移"): 回读type6鱼状态, 每粒子
    // 8 floats (px,py,pz, vx,vy,vz, yaw, beatE) — 质心/速度场分析用
    int readFishStates(std::vector<float>& out, int maxN = 4096) const;

    // #1766(风主#8321) 烟花crackle乘数效应量化探针 — 全池扫描type13按phase分桶:
    // out[0]=壳弹(phase<0.5) out[1]=爆星(0.5-1.5) out[2]=拖尾(1.5-2.4)
    // out[3]=crackle(2.4-2.9) out[4]=配额占位(≥2.9) out[5]=type13总数
    // outMaxBomb=当前alive爆星/壳弹的最大bombSize(shapeParam)
    // #1766 探针: outSeedStar[10]=爆星桶(phase0.5-1.5)按seedT(angVel.w)分解
    // (定位是哪种模型在灌爆星桶); outCnt={freeCount,aliveCount,emitterAlive[0],fwRing}
    // outShellInfo[16]=前4个壳弹槽位 (slot,pitch已喷计数,life,initLife)×4 —
    // 判别「壳弹每帧重喷(pitch恒0)」vs「壳弹数量增殖」
    // outGhost[24]=首个幽灵槽位(phase<0.5且initLife<0.01)完整24 floats, 无则全-1e9
    // outGhostSlot=幽灵槽位号(与outGhost配对, -1=无) — #1766-R5: 不再覆盖outGhost[0]
    // (旧版槽号覆盖p[0]=pos.x, 探针打印整体错位1格导致字段误读)
    void debugScanFireworkPhases(int out[6], float& outMaxBomb, int outSeedStar[10],
                                 uint32_t outCnt[4], int outShellInfo[16] = nullptr,
                                 float outGhost[24] = nullptr,
                                 int* outGhostSlot = nullptr,
                                 int outShellSeed[8] = nullptr,
                                 float outBadShell[24] = nullptr,
                                 int* outBadShellSlot = nullptr,
                                 int outHealth[8] = nullptr) const;
    // #1766-R9: 池健康诊断 — 物理窗口回落安全性 (窗口≥最大活索引?)
    int debugCsRangeFloor() const { return csRangeFloor_; }
    // #1766: fwSfx事件累计 (consume点CPU累加, 探针读取): 0=mortar 1=light 2=heavy 3=crackle
    static void getFwSfxTotals(uint32_t out[4]);

    // 统计存活粒子 size 分布 (供 auto-test 诊断 paramSize→psize 链路)
    // 返回存活粒子数; outMin/outMax/outAvg 填入 size 统计
    int getParticleSizeStats(float& outMin, float& outMax, float& outAvg) const;

    /// #1686: 是否存在会消费外部风(微风/声浪)的活跃发射器 —
    /// 任何类型只要微风/声浪系数>0即算消费 (雨/火焰等系数为0时自然不算)。
    /// 供 softbody_render(微风源) / airwave(声浪WASAPI捕获) 判定
    /// 纯粒子场景(云雾/烟雾等)不因无线框/水波而失去风力源。
    bool hasExternalWindConsumers() const;

    /// #1686: 计算云雾(t11)/烟雾(t12) 的FS密度场风致平流 drive (0~1) —
    /// 公式与物理CS动态平流上限一致: max(|合成风|×windFactor/12, 归一化外部风)。
    /// windFactor取该类型首个emitter的override, 无则类型默认。
    void computeCloudWindDrive(float& drvSteam, float& drvSmoke) const;

    /// #1686b: 诊断 — 按类型扫描粒子SSBO, 返回该类型第一个活粒子的
    /// [posX, posY, velX, velY, extraY(emitterId)]; 找不到返回false
    bool readFirstAliveOfType(int type, float out[5], int maxSearch = 0) const;

    // jquery.ripples interactive: 元素内像素坐标(原点左上) + 按下态
    void setRipplePointer(float x, float y, bool inside, bool buttonDown);

    // 是否已初始化
    bool isReady() const { return initialized_; }

    /// 预编译全屏雨 shader (供 --gen-gl-shader-cache 等离线场景调用)
    void ensureRainShader();

    /// #1632: 热重载 — 用新源码重建全部 GL program (SSBO/纹理全部保留)。
    /// 必须在持有 GL context 的线程调用。新编译失败时保留旧 program。
    void reloadPrograms();

    /// #1776: 水波sim预创建 (shader binary加载+FBO/纹理) — 收尾分帧期调用,
    /// 避免首帧render内惰性创建时与大atlas上传叠加成秒级冻结帧
    void ensureRippleSim();

private:
    bool initialized_ = false;
    int screenW_ = 1920, screenH_ = 1080;
    // #1778R7: 世界屏幕尺寸(显示空间, 粒子世界坐标域) — 与RT尺寸分离:
    // Z6c渲染路径把screenW_覆写成RT尺寸(图片AABB量化≈1024×704), 但uCollision
    // /mask采样等是世界空间语义 → pxS速度缩放/半对角wrap全被缩小3.8×(4K下
    // 鱼速只剩27%=风主"边界减速"总根因)。worldW_≤0时回退screenW_(兼容旧路径)。
    int worldW_ = 0, worldH_ = 0;
    float viewAngle_ = 0.5f; // 0=俯视 … 0.5=平视 … 1=仰视
    float insectDisplayMode_ = 0.0f; // 1=单粒子展示模式(仅炫彩蝶头向上展平居中), 0=正式飞行

    // 发射器列表
    std::vector<EmitterConfig> emitters_;
    std::vector<int> emitterFreeList_;

    // 环境
    Environment env_;

    // 统计
    SystemStats stats_;

    // 每类型特效参数 (由发射器上传, 渲染/物理着色器读取)
    float typeVfx_[17][4] = {};
    // per-type 光照参数 (由发射器上传, 渲染着色器读取)
    // 每个type一个entry: [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
    float typeLight_[17][4] = {};
    bool typeLightTestSet_[17] = {}; // R9n76: test注入过的槽, renderOnly兜底跳过
    // per-type 各向异性/法线参数 (由发射器上传, 渲染着色器读取)
    // [anisoR, anisoG, anisoB, anisoStrength]
    float typeAniso_[17][4] = {};
    // per-type 法线贴图参数: [normalMapEnabled(0/1), normalStrength, breezeScale, airwaveScale]
    float typeNormalWind_[17][4] = {};
    // per-type 像素碰撞标志 (由发射器上传, CS物理着色器读取)
    // 任一该类型emitter启用像素碰撞 → 该类型粒子执行像素碰撞
    float typePixelCollision_[17] = {};
    // per-type 星尘开关 (由发射器上传, CS物理着色器读取)
    float typeStardust_[17] = {};
    // #1655: 本帧上传到 emitterSSBO 的发射器条目数 (per-emitter风场有效上界)
    int emitterWindCount_ = 0;

    // GPU资源 (后端特定实现)
    struct GPUResources;
    GPUResources* gpu_ = nullptr;

    int maxParticles_ = 0;
    // 烟花: killAll/切图后首帧禁止按大 dt 一次打光整份壳配额
    bool fwEmitSoftStart_ = false;
    // 物理CS扫描窗口下限 (单调不减, killAll时重置):
    // fwAllocChild 环抢限制在窗口内 → 活粒子索引恒 < 窗口;
    // 渲染实例数 ≥ 本帧窗口, 替代旧"有烟花必须满池"逻辑 (满池1M×mesh实例化→2fps)
    int csRangeFloor_ = 0;
   // #1766-R10: defrag收集的窗口安全下限(最大活/待回收/新分配槽索引, 每帧post-emit回读)
   uint32_t fwMaxLiveSlot_ = 0;
    // #1674: 下一帧物理CS清除火焰粒子标志 (killFireParticles 置位, update 内消费)
    bool pendingKillFire_ = false;
    // #1675: 下一帧物理CS清除该类型所有粒子 (-1=无; 消费后复位)
    // 泛化 #1674 uKillFire: 参数调节即时反映 — 清除旧参数粒子, 由发射器按新参数重发
    int pendingKillType_ = -1;
    // 上一帧 compact 的分类活粒子数 (帧首从 counterSSBO 回读, 紧随 update 的回读同步点):
    // 本帧各 pass instanced draw 的实例数 — 与烟花等无关的分类计数:
    //   mesh pass: 叶/瓣/雪壳外的mesh类+冰雹+烟/雾/昆虫 (烟花爆发不影响)
    //   bb pass: 火星/萤火虫/雪花/闪电/火焰/烟花
    //   hail pass: 冰雹写深度 (同时计入mesh, 单独计数避免mesh pass写深时多画)
    // GPU负载与 indirect draw 完全相同(零死槽), 爆发帧1帧滞后(下帧补上)
    int lastMeshAlive_ = 0;
    int lastBbAlive_ = 0;
    int lastHailAlive_ = 0;
    int lastFishAlive_ = 0; // #1699: 鱼群专属pass实例数 (fishIdx列表, 同hailIdx机制)

    // 碰撞系统
    uint32_t collisionTexture_ = 0;
    uint32_t perlinNormalTex_ = 0; // Perkin法线贴图纹理 (TEXTURE4)
    bool enablePixelCollision_ = false;
    int winX_ = 0, winY_ = 0, winW_ = 0, winH_ = 0;
    int sceneUVMode_ = 0; // 0=全屏UV, 1=图片UV
    bool hasSceneBg_ = false; // 场景图已上传可供暗部采样
    float imgRectFbo_[4] = {0, 0, 1, 1}; // left,bottom,width,height in gl_FragCoord space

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
    bool maskUvLocal_ = true; // ImageArea: FBO=图片矩形

    // 天空/障碍 atmos mask (与地面 mask 独立)
    uint32_t atmosMaskTex_ = 0;
    int atmosMaskRes_ = 0;
    int atmosMaskMode_ = 0; // 0=off, 1=sky, 2=obstacle
    bool atmosMaskDirty_ = false;
    std::vector<uint8_t> atmosMaskCpu_;
    int atmosMaskCpuRes_ = 0;
    float atmosMaskCenterX_ = 0, atmosMaskCenterY_ = 0;
    float atmosMaskDispW_ = 1, atmosMaskDispH_ = 1;
    float atmosMaskCosR_ = 1, atmosMaskSinR_ = 0;
    // #1699R2: 鱼群水波折射 (D3D11同源快照+GL高度场纹理懒上传, TEXTURE5)
    bool anyWaterFish_ = false; // #1699R6h8: 本帧存在水面鱼发射器 (uploadEmitterData聚合)
    // #1699R6h9: dx11ripples 同源风生微波/折射参数 (main_dx11每帧传入)
    float ripplePersp_ = 0.8f, ripplePerturbance_ = 0.03f;
    float rippleWindDirX_ = 0.0f, rippleWindDirY_ = 0.0f, rippleWindAmp_ = 0.0f;
    float rippleTurbAmp_ = 0.0f, rippleWindPhase_ = 0.0f, rippleTurbPhase_ = 0.0f, rippleGustAmp_ = 0.0f;
    // #1699R6h9: DX转发落点队列 (mutex: DX帧线程与auto-test线程都可能注入)
    std::mutex rippleDropMtx_;
    struct RippleDropSeg { float iu0, iv0, iu1, iv1, radiusPx, strength; };
    std::vector<RippleDropSeg> pendingGlDrops_;
    void flushMaskTextures(); // 粒子 GL 上下文内上传脏 mask
    void bindAtmosMaskUniforms(uint32_t program, int texUnit);
    void bindMaskUvUniforms(uint32_t program);
    // #1699R6: 水面线框mask → CS (鱼群出生rejection+活动域限制, 风主#8039"水面mask
    // 限制出生和活动范围") — emit/physics dispatch前调用; texUnit建议7(4已被collision占用)
    void bindWaterMaskUniforms(uint32_t program, int texUnit);
    // 纹理图集UV数据
    float atlasUVs_[256 * 4] = {}; // 最多256个槽位, 每个(u0,v0,u1,v1)
    int atlasCount_ = 0;
    // 复用UBO
    uint32_t envUBO_ = 0;
    uint32_t emitUBO_ = 0;

    uint32_t meshVertSSBO_=0, meshInfoSSBO_=0, meshProgram_=0;
    // R10f(风主#8292指示): 多变体mesh非均匀偏移表 — binding=11, [type*12+variant]
    // =展开顶点流起始偏移, [+10]=末变体结束, [+11]=max变体展开数(draw count)。
    // 网格无此表时meshInfo.z>0走旧均匀步长模式, 零破坏兼容。
    uint32_t meshVarOffSSBO_ = 0;
    int meshVarMaxVerts_[17] = {};   // 每type最大变体展开顶点数 (0=旧均匀模式)
    uint32_t dbgDumpSSBO_ = 0; int meshDumpArmed_ = 0; // R9n99m15 VS顶点dump
    uint32_t rainProgram_ = 0; // 全屏程序化雨丝 (零 mesh)
    // 全图水波 (jquery.ripples 高度场)
    uint32_t rippleDropProgram_ = 0;
    uint32_t rippleUpdateProgram_ = 0;
    uint32_t rippleRenderProgram_ = 0;
    uint32_t rippleTex_[2] = {0, 0};
    uint32_t rippleFbo_[2] = {0, 0};
    int rippleWrite_ = 0;
    int rippleRead_ = 1;
    int rippleResolution_ = 256;
    float rippleDropAccum_ = 0.0f;
    bool rippleSimReady_ = false;
    bool rippleSimWasActive_ = false; // #1699R6h9: active上升沿清残留波场
    bool rippleTestInjected_ = false; // #1699R6h9: 0x100验收注入边沿 (一次性)
    int rippleSimFailCnt_ = 0;        // #1699R6h9: 创建失败冷却计数 (≥3停止重试)
    // interactive pointer (jquery.ripples)
    float ripplePtrX_ = -1.0f, ripplePtrY_ = -1.0f;
    float ripplePrevX_ = -1.0f, ripplePrevY_ = -1.0f;
    bool ripplePtrInside_ = false;
    bool ripplePtrDown_ = false;
    bool ripplePrevDown_ = false;

    int meshTotalVerts_=0, meshOffsets_[64]={}, meshCounts_[64]={};
    int statsReadbackCounter_ = 0; // 统计信息回读帧计数器
    int renderInstanceCount_ = 1;  // render()实例数: 基于活跃粒子数+安全余量
    int lastInjectType_ = -1;      // injectSingleParticle 的类型 (renderOnly 优化)
    // 全局方向光照: roll/pitch [0,360), strength [0,2]
    float lightDirRoll_ = 0.0f;   // 光照方向旋转角 (度)
    float lightDirPitch_ = 0.0f;  // 光照俯仰角 (度)
    float lightDirStr_ = 1.0f;    // 0=无方向光照, 1=默认, 2=强
    // 本帧需要绘制的粒子类型位掩码 (bit t = type t). 跳过无发射器/无存活的类型, 避免满池×全类型拖垮FPS
    uint32_t drawTypeMask_ = 0xFFFFFFFFu;
    int testSeed_ = -1; // auto-test固定种子: -1=随机, >=0=固定
    float testOrtho_ = 0.0f; // R9n69q: mesh VS正交门控(auto-test形态评估用)
    float testLifeRatio_ = -1.0f; // #7934: 注入寿命比覆盖: -1=按类型默认, 0..1=固定

    // v50: 全局环境光颜色(图片平均色) + 环境光系数
    float envAmbientR_ = 0.15f, envAmbientG_ = 0.15f, envAmbientB_ = 0.15f;
    float envAmbientCoef_ = 0.8f;
    int debugMode_ = 0; // 0=正常, 1=diffuse, 2=specular, 3=normal_rgb, 4=aniso
    int testFlags_ = 0; // auto-test: bit0=关闭星尘, bit1=关闭身体(仅翅膀)

    // 内部: 上传发射器数据到GPU
    void uploadEmitterData();
    // 统一兜底: 未初始化的 typeVfx_[i] 槽位填权威默认值 (唯一默认值来源=getDefaultVfx*/getDefaultParams)
    // 哨兵: typeVfx_[i][3]<0.5 = 未初始化 (Lightning槽存vfxD≥1, 其余存sizeBase>0.5)
    void fillDefaultTypeVfx();
    // 全屏 FS 雨丝
    void ensureRainProgram();
    void drawFullscreenRain(bool testMode);
    float queryRainIntensity() const;
    void queryRainDrawParams(float& intensity, float& fallSpeedPx, float& opacity,
                             float& windFactor, float& density, float& streak,
                             float& splash) const;
    // 水波sim预创建 → 已公开化至上方 public 区 (#1776)
    void destroyRippleSim();
    // x,y: 元素内像素坐标, 原点左上 (与 jquery.ripples drop() 一致)
    void rippleDrop(float x, float y, float elW, float elH, float radiusPx, float strength);
    void rippleUpdateSim();
    // #1699R6h9: 模拟驱动 (render() mesh pass前调用; GL上下文内):
    // 消费DX转发落点队列 + 每帧 updateSim×1; testMode=0x100验收注入
    void rippleStepSim(bool testMode);
    void drawFullscreenRipples(bool testMode);
    bool queryRippleActive() const;
    void queryRippleDrawParams(float& dropRate, float& strength, float& perturbance,
                               float& radiusPx) const;
};

// 全局粒子系统实例
extern ParticleSystem* g_particleSystem;

// 初始化/销毁全局实例
bool initParticleSystem(int maxParticles = 1048576);
void shutdownParticleSystem();

} // namespace particles
