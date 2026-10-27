// ============================================================================
// particle_system.cpp - particle system common code + default params
// ============================================================================
#include "particle_system.h"
#include "particle_textures.h"
#include "particle_registry.h"   // 动态类型默认参数(registry快照)
#include "firework_sfx.h"
#include "../sfx_file.h"         // audio域播放器(随粒子系统生命周期收尾)
#include <algorithm>

namespace particles {

// global instance
ParticleSystem* g_particleSystem = nullptr;
// 全屏粒子(发射位置=5)专用第二实例 — 见particle_system.h注释
ParticleSystem* g_particleSystemFS = nullptr;

bool initParticleSystem(int maxParticles) {
    if (g_particleSystem) return true;
    g_particleSystem = new ParticleSystem();
    if (!g_particleSystem->init(maxParticles)) {
        delete g_particleSystem;
        g_particleSystem = nullptr;
        return false;
    }
    // 烟花音效: 禁止启动同步初始化; 首次 GPU 事件时 fireworkSfxEnsureAsync
    return true;
}

// 全屏粒子系统 — 主系统init成功后调用(GL上下文内)。
// 容量131072: 全屏slot(鱼群≤300/天气数千)远小于主池, 控制显存(~16MB vs 128MB)。
// 程序编译复用驱动盘缓存; 首帧phys JIT账在首个FS帧一次付清(约2s, 与
// shader变更后重启同款既有行为)。
bool initParticleSystemFS() {
    if (g_particleSystemFS || !g_particleSystem) return g_particleSystemFS != nullptr;
    g_particleSystemFS = new ParticleSystem();
    if (!g_particleSystemFS->init(131072)) {
        delete g_particleSystemFS;
        g_particleSystemFS = nullptr;
        return false;
    }
    return true;
}

void shutdownParticleSystem() {
    shutdownFireworkSfx();
    fccaudio::shutdown();   // audio域(XAudio2/解码worker收尾)
    if (g_particleSystem) {
        g_particleSystem->shutdown();
        delete g_particleSystem;
        g_particleSystem = nullptr;
    }
    if (g_particleSystemFS) {
        g_particleSystemFS->shutdown();
        delete g_particleSystemFS;
        g_particleSystemFS = nullptr;
    }
}

// ============================================================================
// Default physics params per particle type
// gravity = 9.8 m/s² 统一常量 (所有类型相同, 不在TypeParams中单独设置)
// 物理行为完全由 mass 决定:
//   mass > 0 → 下落 (质量越大下落越快, 空气阻力越小)
//   mass < 0 → 上升 (火焰/蒸汽/烟雾, |mass|越大上升越快)
//   mass = 0 → 漂浮 (蒲公英/萤火虫, 无重力自由漂浮)
// 空气阻力 drag = AIR_CONST / max(|mass|, 0.3) (shader中计算)
// ============================================================================
TypeParams getDefaultParams(ParticleType type) {
    // 动态类型(id≥Count) → registry注册快照(register_type克隆源)
    if ((int)type >= (int)ParticleType::Count) {
        const TypeMeta* m = ParticleRegistry::instance().getTypeMeta((int)type);
        return m ? m->defaults.params : TypeParams{};
    }
    TypeParams p;  // gravity默认9.8, 无需设置
    switch (type) {
        case ParticleType::Leaf:
            // 落叶柳叶实测参数 (所有落叶/花瓣/纸片统一)
            p.windFactor = 0.32f;
            p.sizeBase = 12.0f;
            p.sizeVariance = 4.8f;
            p.lifeBase = 12.0f;
            p.lifeVariance = 5.0f;
            p.speedBase = 15.0f;
            p.speedVariance = 10.0f;
            p.rotationSpeed = 2.0f;
            p.turbulenceFactor = 1.5f;
            p.textureIndex = TEX_LEAF_BASE;
            break;
        case ParticleType::Petal:
            // 同落叶
            p.windFactor = 0.32f;
            p.sizeBase = 12.0f;
            p.sizeVariance = 4.0f;
            p.lifeBase = 12.0f;
            p.lifeVariance = 5.0f;
            p.speedBase = 15.0f;
            p.speedVariance = 5.0f;
            p.rotationSpeed = 3.0f;
            p.turbulenceFactor = 2.0f;
            p.textureIndex = TEX_PETAL_BASE;
            break;
        case ParticleType::Dandelion:
            p.windFactor = 1.0f; // 质量默认0 → 风感度范围 0~1
            p.sizeBase = 18.0f;
            p.sizeVariance = 6.0f;
            p.lifeBase = 20.0f;
            p.lifeVariance = 10.0f;
            p.speedBase = 3.0f;
            p.speedVariance = 2.0f;
            p.rotationSpeed = 1.0f;
            p.turbulenceFactor = 3.0f;
            p.textureIndex = TEX_DAND_BASE;
            break;
        case ParticleType::Paper:
            // 同落叶
            p.windFactor = 0.32f;
            p.sizeBase = 12.0f;
            p.sizeVariance = 6.0f;
            p.lifeBase = 12.0f;
            p.lifeVariance = 3.0f;
            p.speedBase = 15.0f;
            p.speedVariance = 15.0f;
            p.rotationSpeed = 4.0f;
            p.turbulenceFactor = 1.0f;
            p.textureIndex = TEX_PAPER_BASE;
            break;
        case ParticleType::Spark:
            p.windFactor = 0.5f;
            p.sizeBase = 8.0f;
            p.sizeVariance = 3.0f;
            // 流光默认寿命3秒
            p.lifeBase = 3.0f;
            p.lifeVariance = 1.0f;
            p.speedBase = 150.0f;
            p.speedVariance = 80.0f;
            p.glowIntensity = 1.0f;
            p.textureIndex = TEX_SPARK_BASE;
            break;
        case ParticleType::Bird:
            // 飞鸟 — 3D mesh + 目标驱动飞行 + 鸟群编队
            p.windFactor = 0.35f;
            p.sizeBase = 18.0f;       // 翅展像素基准 (per-species体型在VS/CS按variant调整)
            p.sizeVariance = 4.0f;
            p.lifeBase = 30.0f;       // 顶格30=无限寿命(cs_emit写1e5) → 默认鸟群常驻
            p.lifeVariance = 0.0f;    // 归零 — 方差会跨29.9无限边界造成生死混合;
                                      // 有限寿命的错峰(±15%)由cs_emit鸟分支rnd提供
            p.speedBase = 120.0f;
            p.speedVariance = 40.0f;
            p.rotationSpeed = 0.0f;
            p.glowIntensity = 0.0f;   // 飞鸟不发光 (发光小光点=流光)
            p.turbulenceFactor = 1.2f;
            p.textureIndex = TEX_FLY_BASE;
            break;
        case ParticleType::Fish:
            // 水下鱼不受面板风, 游动完全由专用游泳块驱动
            // (CS侧type==6u也硬清windFactor双保险)
            p.windFactor = 0.0f;
            // 参数大小默认10 — 各鱼种在此基础上按现实比例
            // 缩放(VS sizeMul=全长归一化: 小杂鱼0.49L~鲨鱼1.54L, 符合真实体型差)
            p.sizeBase = 10.0f;
            p.sizeVariance = 3.0f;    // ±30%: 同种鱼也有现实大小差
            // 鱼群默认寿命顶格30=无限寿命(cs_emit
            // 通用规则写1e5≈27.7h) → 鱼群默认常驻。
            // cs_emit lifeExact对鱼群(t6)不消费方差, 归零为防御性自洽
            // (防未来lifeExact规则变更时跨29.9无限边界生死混合)。
            p.lifeBase = 30.0f;
            p.lifeVariance = 0.0f;
            p.speedBase = 10.0f;
            p.speedVariance = 5.0f;
            p.rotationSpeed = 1.0f;
            p.turbulenceFactor = 1.2f;
            p.textureIndex = TEX_FISH_BASE;
            break;
        case ParticleType::Rain:
            p.windFactor = 0.25f;
            p.sizeBase = 7.0f;
            p.sizeVariance = 1.5f;
            p.lifeBase = 2.0f;
            p.lifeVariance = 0.5f;
            // 中雨终端约 5 m/s; GPU 约定 1m=100px → 500 px/s
            p.speedBase = 500.0f;
            p.speedVariance = 80.0f;
            p.rotationSpeed = 0.0f;
            p.turbulenceFactor = 0.06f;
            p.textureIndex = TEX_RAIN_BASE;
            break;
        case ParticleType::SnowHail:
            // 雪雹家族默认风感度0.8 — 雪flake是最轻粒子(mass0.1),
            // 满档风力应横扫全屏; 滑条可再调
            p.windFactor = 0.8f;
            p.sizeBase = 10.0f;
            p.sizeVariance = 3.0f;
            // 雪花默认寿命10s (cs_emit对hv4-9冰雹/陨石钳2.8s防堆积)
            p.lifeBase = 10.0f;
            p.lifeVariance = 2.0f;
            p.speedBase = 1600.0f; // 用户指定默认基准
            p.speedVariance = 250.0f;
            p.bounceFactor = 0.55f;
            p.rotationSpeed = 2.5f;
            p.turbulenceFactor = 0.12f; // 低湍流, 禁止飘得像树叶
            p.textureIndex = TEX_SNOWHAIL_BASE;
            break;
        case ParticleType::Lightning:
            p.windFactor = 0.0f;
            p.sizeBase = 100.0f; // 用户指定默认大小100
            p.sizeVariance = 12.0f;
            p.lifeBase = 0.48f;
            p.lifeVariance = 0.10f;
            p.speedBase = 0.0f;
            p.rotationSpeed = 0.0f;
            p.glowIntensity = 0.0f; // 预乘, 禁 additive 铁丝
            p.textureIndex = TEX_LIGHT_BASE;
            break;
        case ParticleType::Fire:
            p.windFactor = 0.2f; // 质量默认0 → 风感度 0~1; 乘 VS 歪斜 + 发射分离
            p.sizeBase = 30.0f;   // 默认30, UI 0~160
            p.sizeVariance = 10.0f;
            p.lifeBase = 2.0f;
            p.lifeVariance = 0.30f;
            p.speedBase = 0.0f;   // 升腾靠体积 FS, 粒子不默认上升
            p.speedVariance = 6.0f;
            p.rotationSpeed = 0.0f;
            p.turbulenceFactor = 0.28f;
            p.glowIntensity = 0.0f;
            p.textureIndex = TEX_FIRE_BASE;
            break;
        case ParticleType::Firework:
            p.windFactor = 0.15f;
            p.sizeBase = 1.0f; // 「大小」=爆星寿命系数 0~3; 弹体数由 GPU 会话上限自管
            p.sizeVariance = 0.0f;
            p.lifeBase = 3.2f;
            p.lifeVariance = 0.8f;
            p.speedBase = 520.0f; // 升空要够猛
            p.speedVariance = 120.0f;
            p.glowIntensity = 1.0f; // additive 烟花
            p.rotationSpeed = 0.0f;
            p.turbulenceFactor = 0.25f;
            p.textureIndex = TEX_FW_BASE;
            break;
        case ParticleType::CloudMist:
            p.windFactor = 0.4f;
            p.sizeBase = 300.0f; // 大小=随机上限; 实际粒径∈[30%,100%]
            p.sizeVariance = 0.0f;
            p.lifeBase = 6.0f;   // 合理寿命; 突兀靠柔和生消修, 不靠拖长寿命掩盖
            p.lifeVariance = 1.5f;
            p.speedBase = 3.5f;
            p.speedVariance = 1.5f;
            p.rotationSpeed = 0.0f;
            p.turbulenceFactor = 0.15f;
            p.textureIndex = TEX_CLOUDMIST_BASE;
            break;
        case ParticleType::Smoke:
            // 升腾烟系: 从底部升起的长寿命烟团; 上升由 CS 目标升速驱动
            p.windFactor = 0.35f;
            p.sizeBase = 300.0f;
            p.sizeVariance = 0.0f;
            p.lifeBase = 8.0f;   // 长寿命: 慢升腾+扩散全程可见
            p.lifeVariance = 2.0f;
            p.speedBase = 1.0f;  // 发射速度默认1; 升速由「升腾速度」滑条控制
            p.speedVariance = 0.5f;
            p.rotationSpeed = 0.0f;
            p.turbulenceFactor = 0.12f;
            p.textureIndex = TEX_SMOKE_BASE;
            break;
        case ParticleType::Splash:
            p.windFactor = 0.0f;
            p.sizeBase = 70.0f;
            p.sizeVariance = 10.0f;
            p.lifeBase = 0.65f;   // 稍慢, 看清上扬飞沫
            p.lifeVariance = 0.12f;
            p.speedBase = 28.0f;
            p.speedVariance = 10.0f;
            p.rotationSpeed = 0.0f;
            p.turbulenceFactor = 0.0f;
            p.textureIndex = TEX_RAIN_BASE;
            break;
        case ParticleType::Ripple:
            p.windFactor = 0.0f;
            p.sizeBase = 95.0f;
            p.sizeVariance = 12.0f;
            p.lifeBase = 1.15f;   // 更慢扩散 = 波纹感
            p.lifeVariance = 0.2f;
            p.speedBase = 0.0f;
            p.rotationSpeed = 0.0f;
            p.turbulenceFactor = 0.0f;
            p.textureIndex = TEX_RAIN_BASE;
            break;
        case ParticleType::Insect:
            p.windFactor = 0.35f;     // 类似萤火虫
            p.sizeBase = 8.0f;        // 昆虫默认大小8
            p.sizeVariance = 6.0f;
            p.lifeBase = 30.0f;       // 顶格30=无限寿命(cs_emit写1e5) → 默认常驻
            p.lifeVariance = 0.0f;    // 寿命禁止随机 — 方差跨29.9无限
                                       // 寿命边界生死混合(与鸟同款处理)
            p.speedBase = 80.0f;
            p.speedVariance = 40.0f;
            p.rotationSpeed = 0.0f;
            p.glowIntensity = 1.0f;   // 发光 (虚幻种类)
            p.turbulenceFactor = 2.0f; // 飞舞湍流
            p.textureIndex = TEX_INSECT_BASE;
            break;
        case ParticleType::Bubble:
            // 肥皂泡 — 轻于空气缓慢上升, 风感度极高(薄膜空心体)
            p.windFactor = 1.2f;
            p.sizeBase = 16.0f;
            p.sizeVariance = 8.0f;
            p.lifeBase = 18.0f;
            p.lifeVariance = 8.0f;
            p.speedBase = 8.0f;
            p.speedVariance = 4.0f;
            p.rotationSpeed = 0.3f;   // 缓慢翻滚
            p.turbulenceFactor = 2.5f; // 湍流飘摆
            p.textureIndex = TEX_BUBBLE;
            break;
        default:
            break;
    }
    return p;
}

// 类型默认惯性质量
// 正值 = 下落 (越大越快, 空气阻力影响越小)
// 负值 = 上升浮力 (火焰/蒸汽/烟雾, |mass|越大上升越快)
// 零   = 漂浮 (蒲公英/萤火虫, 无重力)
float getDefaultMass(ParticleType type) {
    // 动态类型 → registry注册快照
    if ((int)type >= (int)ParticleType::Count) {
        const TypeMeta* m = ParticleRegistry::instance().getTypeMeta((int)type);
        return m ? m->defaults.mass : 1.0f;
    }
    switch (type) {
        case ParticleType::Leaf:      return 1.6f;   // 落叶柳叶实测
        case ParticleType::Petal:     return 1.6f;   // 同落叶
        case ParticleType::Dandelion: return 0.0f;   // 漂浮
        case ParticleType::Paper:     return 1.6f;   // 同落叶
        case ParticleType::Spark:     return -1.0f;  // 流光默认质量-1 (上升浮力)
        case ParticleType::Bird:      return 0.0f;   // 漂浮飞行 (同昆虫, 重力由飞行物理接管)
        case ParticleType::Fish:      return 1.0f;
        case ParticleType::Rain:      return 10.0f;
        case ParticleType::SnowHail: return 0.1f;  // 雪雹家族默认质量0.1
                                                   // (极轻随风; 家族默认=首变体flake hv0-3。
                                                   //  GPU cs_physics按hv分化: flake0.1/冰雹3/陨石10)
        case ParticleType::Lightning: return 1.0f;
        case ParticleType::Fire:      return 0.0f;   // 质量0: 升腾靠体积特效, 粒子不默认上升
        case ParticleType::CloudMist: return 0.0f;   // 质量0: 缓升靠初速度+FS
        case ParticleType::Smoke:     return 0.0f;   // 质量0: 升腾靠CS目标升速(vfxC)
        case ParticleType::Firework:  return 5.0f;   // 用户指定默认质量5
        case ParticleType::Splash:    return 0.0f;   // 贴地飞溅
        case ParticleType::Ripple:    return 0.0f;   // 贴地涟漪
        case ParticleType::Insect:    return 0.0f;   // 漂浮飞舞 (同萤火虫)
        case ParticleType::Bubble:    return -0.25f; // 泡泡轻于空气缓慢上升
        default:                      return 1.0f;
    }
}

// ============================================================================
// Env 单例访问器 (env.cpp 弱包含 — 此处拥有完整头, 判空安全)
// ============================================================================
bool envParticleReady() {
    return g_particleSystem && g_particleSystem->isReady();
}
int envParticleActive() {
    return g_particleSystem ? g_particleSystem->getStats().activeParticles : 0;
}
int envParticleCapacity() {
    return g_particleSystem ? g_particleSystem->getMaxParticles() : 0;
}
int envParticleEmitterCount() {
    return g_particleSystem ? g_particleSystem->getEmitterCount() : 0;
}
int envParticleAtlasCount() {
    return g_particleTextures ? g_particleTextures->getAtlasCount() : 0;
}

// ============================================================================
// uMouse鼠标状态调试覆盖 — 状态定义(见particle_system.h注释)
// ============================================================================
static std::mutex s_mouseDbgMtx;
static MouseDebugOverride s_mouseDbg;

void particleSetMouseDebug(float x, float y, float attract, float scatter,
                           int frames) {
    std::lock_guard<std::mutex> lk(s_mouseDbgMtx);
    s_mouseDbg.x = x;
    s_mouseDbg.y = y;
    s_mouseDbg.attract = std::clamp(attract, -1.0f, 1.0f);
    s_mouseDbg.scatter = std::max(scatter, 0.0f);
    s_mouseDbg.frames = std::max(frames, 0);
}

MouseDebugOverride particleGetMouseDebug() {
    std::lock_guard<std::mutex> lk(s_mouseDbgMtx);
    return s_mouseDbg;
}

bool particleConsumeMouseDebug(MouseDebugOverride& out) {
    std::lock_guard<std::mutex> lk(s_mouseDbgMtx);
    if (s_mouseDbg.frames <= 0) return false;
    out = s_mouseDbg;
    s_mouseDbg.frames--;
    return true;
}

} // namespace particles
