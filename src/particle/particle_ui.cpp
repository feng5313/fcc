// ============================================================================
// particle_ui.cpp — 粒子系统演示场景实现
// ============================================================================
#include "particle_ui.h"
#include "particle_collision.h"
#include "particle_mesh.h"
#include "viewer.h"  // g_viewer
#include "gl_helpers.h"  // ensureFBO, g_fbo, myGl*
#include "softbody_render.h"  // getBreezeForceX/Y, getDirectWindForceX/Y
#include "config.h"  // g_config
#include "i18n.h"   // _()
#include "log.h"
#include <nlohmann/json.hpp>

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
#include <cmath>
#include <cstdio>
#include <cstring>

#include "imgui_impl_opengl3_loader.h"

namespace particles {

// 辅助：翻译标签 + "##id" 运行时拼接 (const char* 不能用字面量拼接)
static std::string TI(const char* label, const char* id) {
    return std::string(_(label)) + id;
}

ParticleUI* g_particleUI = nullptr;

ParticleUI::~ParticleUI() { shutdown(); }

bool ParticleUI::init(int screenW, int screenH) {
    screenW_ = screenW;
    screenH_ = screenH;
    dbgPrint("[particle_ui] init(%d,%d): initParticleTextures...\n", screenW, screenH); fflush(stderr);
    if (!initParticleTextures()) {
        dbgPrint("[particle_ui] Failed to init textures\n");
        return false;
    }
    dbgPrint("[particle_ui] textures OK, initParticleSystem...\n"); fflush(stderr);
    if (!initParticleSystem(20000)) {
        dbgPrint("[particle_ui] Failed to init particle system\n");
        return false;
    }
    dbgPrint("[particle_ui] system OK, initCollisionSystem...\n"); fflush(stderr);
    if (!initCollisionSystem(screenW, screenH)) {
        dbgPrint("[particle_ui] Failed to init collision system (non-fatal)\n");
    }
    dbgPrint("[particle_ui] collision OK, initParticleMeshes...\n"); fflush(stderr);
    if (!initParticleMeshes()) {
        dbgPrint("[particle_ui] Failed to init meshes (non-fatal)\n");
    }
    dbgPrint("[particle_ui] meshes OK, finalizing...\n"); fflush(stderr);
    g_particleSystem->setScreenSize(screenW, screenH);
    if (g_particleTextures) {
        g_particleSystem->setAtlasUVs(g_particleTextures->getAtlasUVs(),
                                       g_particleTextures->getAtlasCount());
    }
    if (g_particleMeshes) {
        g_particleSystem->setMeshData(g_particleMeshes->getAllMeshes(),
                                      g_particleMeshes->getMeshCount());
    }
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
    if (g_particleSystem) {
        for (int id : emitterIds_)
            g_particleSystem->removeEmitter(id);
    }
    emitterIds_.clear();
    syncCurrentSlotEmitters();
}

void ParticleUI::clearAllSlotEmitters() {
    if (g_particleSystem) {
        // 清除emitterIds_中的emitter (当前slot)
        for (int id : emitterIds_)
            g_particleSystem->removeEmitter(id);
        // 清除所有slot groups中的emitter
        for (auto& group : slotEmitterGroups_) {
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
    if (currentSlot_ >= 0 && currentSlot_ < (int)slotEmitterGroups_.size())
        slotEmitterGroups_[currentSlot_] = emitterIds_;
}

void ParticleUI::rebuildCurrentSlotEmitter() {
    // 仅重建当前slot的emitter, 不影响其他slot的emitter
    if (!g_particleSystem) return;

    // 1. 移除当前slot的旧emitter
    for (int id : emitterIds_)
        g_particleSystem->removeEmitter(id);
    emitterIds_.clear();

    // 2. 确保slotEmitterGroups_足够大
    if (currentSlot_ >= (int)slotEmitterGroups_.size())
        slotEmitterGroups_.resize(currentSlot_ + 1);

    // 3. 创建新emitter (使用当前面板成员变量)
    setupEnvironment();
    if (currentPreset_ >= 0 && currentPreset_ < NUM_BUILTIN_PRESETS) {
        createEmittersForPreset(emitterIds_);
    } else if (currentPreset_ >= (int)PresetEffect::CustomPresetBase) {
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
    // 重建所有slot的emitter (图片尺寸/位置/缩放变化时调用)
    // 核心问题: applySettingsList创建的emitter位置基于当时的g_viewer状态,
    // 若g_viewer后续变化(图片重新解码/尺寸调整/用户缩放), emitter位置必须更新
    if (!g_particleSystem) return;

    if (!lastAppliedSettings_.empty()) {
        // 多slot场景: 使用完整的设置列表重建所有slot
        // applySettingsList会重新计算scope + 为每个slot创建emitter
        applySettingsList(lastAppliedSettings_);
    } else if (currentPreset_ >= 0) {
        // 单slot内置预设
        applyPreset();
    } else {
        // 单slot自定义粒子(preset=-1): 重建当前slot
        rebuildCurrentSlotEmitter();
    }
}

// 按需生成贴图 (根据 preset id)
static void ensurePresetTextures(int preset) {
    if (!g_particleTextures) return;
    switch (preset) {
    case 0: // AutumnLeaves
        g_particleTextures->ensureSlots(TEX_LEAF_BASE, TEX_LEAF_COUNT); break;
    case 1: // CherryBlossom
        g_particleTextures->ensureSlots(TEX_PETAL_BASE, TEX_PETAL_COUNT); break;
    case 2: // Snowfall
        g_particleTextures->ensureSlots(TEX_SNOW_BASE, 10); break;
    case 3: // Rainstorm
        g_particleTextures->ensureSlots(TEX_RAIN_BASE, 10);
        g_particleTextures->ensureSlots(TEX_SPARK_BASE, 10); break;
    case 4: // Campfire
        g_particleTextures->ensureSlots(TEX_FIRE_BASE, 10);
        g_particleTextures->ensureSlots(TEX_SPARK_BASE, 10);
        g_particleTextures->ensureSlots(TEX_SMOKE_BASE, 10); break;
    case 5: // Fireworks
        g_particleTextures->ensureSlots(TEX_FW_BASE, 10); break;
    case 6: // Fireflies
        g_particleTextures->ensureSlots(TEX_FLY_BASE, 10); break;
    case 7: // SteamEffect
        g_particleTextures->ensureSlots(TEX_STEAM_BASE, 10); break;
    case 8: // DandelionField
        g_particleTextures->ensureSlots(TEX_DAND_BASE, 10); break;
    default: break;
    }
}

void ParticleUI::setupEnvironment() {
    Environment& env = g_particleSystem->getEnvironment();
    env.groundY = -screenH_ * 0.5f;
    // 边界margin按屏幕尺寸比例: 4K等高分屏需要更大的绝对margin
    // 发射器sizeY可达sh*0.1, 需要boundMaxY > sh*0.5 + sh*0.05 + 安全余量
    float margX = screenW_ * 0.15f;
    float margY = screenH_ * 0.15f;
    env.boundMinX = -screenW_ * 0.5f - margX;
    env.boundMaxX = screenW_ * 0.5f + margX;
    env.boundMinY = -screenH_ * 0.5f - margY;
    env.boundMaxY = screenH_ * 0.5f + margY;
    env.boundMinZ = -500;
    env.boundMaxZ = 500;
    env.windTurbulence = turbulence_;
    env.windScale = 0.1f;
    env.windTimeScale = 0.3f;

    // 风向: 0=随机, 1-12=点钟方向 (3=右→X+, 6=下→Y-, 9=左→X-, 12=上→Y+)
    // 世界坐标: +Y=上, -Y=下, +X=右, -X=左
    // 映射: angle = (3 - clock) * 30° → 3点=0°(右), 6点=-90°(下), 9点=180°(左), 12点=90°(上)
    float windAngleDeg;
    if (windDirection_ < 0.5f) {
        windAngleDeg = (float)(rand() % 360);
    } else {
        windAngleDeg = (3.0f - windDirection_) * 30.0f;
    }
    float windRad = windAngleDeg * 3.14159265f / 180.0f;
    env.windBaseX = cosf(windRad) * windStrength_;
    env.windBaseY = sinf(windRad) * windStrength_;
    env.windBaseZ = 0.0f;

    // ImageArea模式: 发射器位置/大小基于图片区域而非全屏
    // 关键: g_viewer坐标在全屏分辨率(如3840×2160), 粒子FBO需匹配全屏分辨率
    // 必须缩放到粒子世界坐标系(screenW_×screenH_)
    scopeW_ = (float)screenW_;
    scopeH_ = (float)screenH_;
    scopeOffX_ = 0.0f;
    scopeOffY_ = 0.0f;
    if (scope_ == Scope::ImageArea) {
        float scopeL, scopeT, scopeR, scopeB;
        getScopeRect(scopeL, scopeT, scopeR, scopeB);
        // 缩放因子: 粒子FBO分辨率 / 全屏分辨率
        float sx = (float)screenW_ / (float)g_viewer.screenW;
        float sy = (float)screenH_ / (float)g_viewer.screenH;
        // 图片位置缩放到粒子坐标系
        float imgW = (scopeR - scopeL) * sx;
        float imgH = (scopeB - scopeT) * sy;
        float imgCx = (scopeL + scopeR) * 0.5f * sx;
        float imgCy = (scopeT + scopeB) * 0.5f * sy;
        // 转为世界坐标(屏幕中心为原点, Y轴翻转)
        float wcx = screenW_ * 0.5f, wcy = screenH_ * 0.5f;
        scopeOffX_ = imgCx - wcx;
        scopeOffY_ = wcy - imgCy;
        scopeW_ = imgW;
        scopeH_ = imgH;
    }
}

void ParticleUI::createEmittersForPreset(std::vector<int>& outIds) {
    if (!g_particleSystem) return;
    ensurePresetTextures(currentPreset_);

    float sw = scopeW_, sh = scopeH_;
    float offX = scopeOffX_, offY = scopeOffY_;

    switch (currentPreset_) {
    case 0: { // AutumnLeaves
        // 10种真实叶子贴图: 柳叶/枫叶/竹叶/梧桐叶/常春藤/银杏/桑叶/樱桃/橡树/桦树
        // 每种用独立发射器+固定textureIndex确保形态正确
        struct LeafVariant { int texIdx; float hue, sat, lit; };
        LeafVariant variants[] = {
            {0,  80,  0.55f, 0.35f},  // 柳叶 浅绿
            {1,  25,  0.90f, 0.45f},  // 枫叶 橙红
            {2,  120, 0.65f, 0.38f},  // 竹叶 翠绿
            {3,  70,  0.50f, 0.38f},  // 梧桐 黄绿
            {4,  90,  0.45f, 0.25f},  // 常春藤 暗绿
            {5,  50,  0.85f, 0.50f},  // 银杏 金黄
            {6,  95,  0.50f, 0.30f},  // 桑叶 绿
            {7,  10,  0.80f, 0.35f},  // 樱桃 红褐
            {8,  35,  0.70f, 0.32f},  // 橡树 橙褐
            {9,  40,  0.60f, 0.40f},  // 桦树 黄
        };
        int nVariants = sizeof(variants) / sizeof(variants[0]);
        // 限制发射器数: particleCount_=1时不应创建11个发射器各自发5/s
        int nEmitters = std::min(nVariants, std::max(particleCount_, 1));
        for (int vi = 0; vi < nEmitters; vi++) {
            auto& v = variants[vi];
            EmitterConfig e;
            e.type = ParticleType::Leaf; e.shape = EmitterShape::Box;
            e.posX = offX; e.posY = offY + sh * 0.5f; e.posZ = 0;
            e.sizeX = sw; e.sizeY = sh * 0.1f; e.sizeZ = 200;
            e.emitRate = std::max(particleCount_ / 3.0f / nVariants, 5.0f); // 高发射率快速填满, 初始寿命随机化避免集中涌现
            e.maxParticles = std::max(particleCount_ / nVariants, 1);
            e.dirY = -1.0f;
            e.colorHue = v.hue; e.colorSaturation = v.sat; e.colorLightness = v.lit;
            e.textureIndex = v.texIdx; // 固定叶子种类
            outIds.push_back(g_particleSystem->addEmitter(e));
        }
        break;
    }
    case 1: { // CherryBlossom
        // 12种真实花瓣贴图: 玫瑰/樱花/桃花/玉兰/茉莉/彼岸花/菊花/风信子/月见草/茶花/梅花/腊梅
        struct PetalVariant { int texIdx; float hue, sat, lit; };
        PetalVariant variants[] = {
            {0,  340, 0.85f, 0.50f},  // 玫瑰 红
            {1,  335, 0.70f, 0.75f},  // 樱花 粉
            {2,  350, 0.60f, 0.70f},  // 桃花 粉白
            {3,  20,  0.50f, 0.85f},  // 玉兰 白粉
            {4,  55,  0.20f, 0.90f},  // 茉莉 白
            {5,  0,   0.90f, 0.45f},  // 彼岸花 深红
            {6,  45,  0.85f, 0.60f},  // 菊花 金黄
            {7,  270, 0.70f, 0.55f},  // 风信子 紫
            {8,  50,  0.90f, 0.65f},  // 月见草 黄
            {9,  10,  0.80f, 0.50f},  // 茶花 红粉
            {10, 350, 0.30f, 0.80f},  // 梅花 淡粉
            {11, 30,  0.75f, 0.55f},  // 腊梅 橙黄
        };
        int nVariants = sizeof(variants) / sizeof(variants[0]);
        // 限制发射器数: particleCount_=1时不应创建12个发射器各自发5/s
        int nEmitters = std::min(nVariants, std::max(particleCount_, 1));
        for (int vi = 0; vi < nEmitters; vi++) {
            auto& v = variants[vi];
            EmitterConfig e;
            e.type = ParticleType::Petal; e.shape = EmitterShape::Box;
            e.posX = offX; e.posY = offY + sh * 0.4f; e.posZ = 0;
            e.sizeX = sw; e.sizeY = sh * 0.15f; e.sizeZ = 200;
            e.emitRate = std::max(particleCount_ / 3.0f / nVariants, 5.0f); // 高发射率快速填满, 初始寿命随机化避免集中涌现
            e.maxParticles = std::max(particleCount_ / nVariants, 1);
            e.dirY = -1.0f;
            e.colorHue = v.hue; e.colorSaturation = v.sat; e.colorLightness = v.lit;
            e.textureIndex = v.texIdx; // 固定花瓣种类
            outIds.push_back(g_particleSystem->addEmitter(e));
        }
        break;
    }
    case 2: { // Snowfall
        EmitterConfig e;
        e.type = ParticleType::Snow; e.shape = EmitterShape::Box;
        e.posX = offX; e.posY = offY + sh * 0.5f; e.posZ = 0;
        e.sizeX = sw + 200; e.sizeY = 50; e.sizeZ = 300;
        e.emitRate = particleCount_ / 3.0f; // 高发射率快速填满, 初始寿命随机化避免集中涌现
        e.maxParticles = particleCount_; e.dirY = -1.0f;
        outIds.push_back(g_particleSystem->addEmitter(e));
        break;
    }
    case 3: { // Rainstorm
        // 雨丝: 快速下落, 细长billboard — 落地后立即消失(由shader处理)
        int rainCount = particleCount_;
        EmitterConfig rain;
        rain.type = ParticleType::Rain; rain.shape = EmitterShape::Box;
        rain.posX = offX; rain.posY = offY + sh * 0.5f; rain.posZ = 0;
        rain.sizeX = sw + 400; rain.sizeY = 50; rain.sizeZ = 300;
        rain.emitRate = rainCount * 2.0f; // 高发射率快速填满
        rain.maxParticles = rainCount; // 不超过particleCount_
        rain.dirY = -1.0f; rain.windFactorOverride = 0.1f;
        rain.sizeOverride = 12.0f;
        outIds.push_back(g_particleSystem->addEmitter(rain));

        // 水花: 地面位置发射短命小粒子(模拟雨滴落地飞溅)
        EmitterConfig splash;
        splash.type = ParticleType::Spark; splash.shape = EmitterShape::Cone;
        splash.posX = offX; splash.posY = offY - sh * 0.45f; splash.posZ = 0;
        splash.sizeX = sw + 400; splash.sizeY = 10; splash.sizeZ = 50;
        splash.emitRate = rainCount * 1.5f; // 增强水花效果
        splash.maxParticles = rainCount;
        splash.dirX = 0; splash.dirY = 0.5f; splash.dirZ = 0; // 向上飞溅
        splash.coneAngle = 75; splash.shape = EmitterShape::Cone;
        splash.colorHue = 200; splash.colorSaturation = 0.3f; splash.colorLightness = 0.85f;
        splash.sizeOverride = 4.0f;
        splash.lifeOverride = 0.4f; // 短命溅起后消失
        outIds.push_back(g_particleSystem->addEmitter(splash));
        break;
    }
    case 4: { // Campfire
        int fireCount = std::max(particleCount_ * 5 / 10, 10); // 50% fire
        int sparkCount = std::max(particleCount_ * 3 / 10, 5);  // 30% spark
        int smokeCount = std::max(particleCount_ * 2 / 10, 5);  // 20% smoke
        EmitterConfig fire; fire.type = ParticleType::Fire;
        fire.shape = EmitterShape::Disk;
        fire.posX = offX; fire.posY = offY - sh * 0.2f; fire.posZ = 0;
        fire.sizeX = 120; fire.sizeY = 120; fire.sizeZ = 120;
        fire.emitRate = fireCount * 3.0f; fire.maxParticles = fireCount;
        fire.dirY = 1.0f; fire.sizeOverride = 100;
        outIds.push_back(g_particleSystem->addEmitter(fire));

        EmitterConfig spark; spark.type = ParticleType::Spark;
        spark.shape = EmitterShape::Disk;
        spark.posX = offX; spark.posY = offY - sh * 0.15f; spark.posZ = 0;
        spark.sizeX = 60; spark.sizeY = 60; spark.sizeZ = 60;
        spark.emitRate = sparkCount * 3.0f; spark.maxParticles = sparkCount;
        spark.dirY = 1.0f; spark.coneAngle = 30; spark.sizeOverride = 18;
        outIds.push_back(g_particleSystem->addEmitter(spark));

        EmitterConfig smoke; smoke.type = ParticleType::Smoke;
        smoke.shape = EmitterShape::Disk;
        smoke.posX = offX; smoke.posY = offY - sh * 0.1f; smoke.posZ = 0;
        smoke.sizeX = 90; smoke.sizeY = 90; smoke.sizeZ = 90;
        smoke.emitRate = smokeCount * 2.0f; smoke.maxParticles = smokeCount;
        smoke.dirY = 1.0f; smoke.sizeOverride = 90;
        outIds.push_back(g_particleSystem->addEmitter(smoke));
        break;
    }
    case 5: { // Fireworks
        // 10种烟火: 不同颜色+位置+爆发模式+大小+方向锥
        struct FwVariant {
            float hue, lit, posX, posY, dx, dy;
            float sphereSize;  // 发射球体大小(影响扩散范围)
            float emitRate;    // 发射速率(影响密度)
            float size;        // 粒子大小
            float coneAngle;   // 锥角(0=均匀球面, >0=定向)
        };
        FwVariant variants[] = {
            {0.0f,   0.75f, -0.25f, 0.2f,  0.0f,  1.0f, 50,  90, 30, 0},    // 红 大球爆炸
            {30.0f,  0.80f,  0.25f, 0.25f, 0.3f,  0.9f, 35,  60, 25, 15},   // 橙 小球右倾
            {55.0f,  0.85f,  0.0f,  0.35f, 0.0f,  1.0f, 70,  120,35, 0},   // 黄 大型爆炸密集
            {120.0f, 0.75f, -0.15f,-0.05f,-0.2f,  0.7f, 45,  70, 28, 20},  // 绿 扇形左倾
            {200.0f, 0.80f,  0.2f,  0.0f,  0.4f,  0.8f, 55,  80, 32, 10},  // 青大球
            {240.0f, 0.80f, -0.3f,  0.15f,-0.3f,  0.9f, 40,  100,22, 25},  // 蓝 细密左倾
            {280.0f, 0.75f,  0.1f,  0.3f,  0.1f,  1.0f, 60,  50, 40, 0},   // 紫大粒子
            {340.0f, 0.85f, -0.05f, 0.1f,  0.0f,  0.6f, 80,  150,18, 0},   // 粉 超密集小粒子
            {160.0f, 0.80f,  0.3f,  0.2f,  0.2f,  1.0f, 30,  40, 35, 30},  // 翠绿窄锥
            {45.0f,  0.90f, -0.2f,  0.3f, -0.15f, 0.85f,65, 110, 26, 5},   // 金 大型金球
        };
        int nFw = sizeof(variants) / sizeof(variants[0]);
        for (int vi = 0; vi < nFw; vi++) {
            auto& v = variants[vi];
            EmitterConfig e; e.type = ParticleType::Firework;
            e.shape = v.coneAngle > 1 ? EmitterShape::Cone : EmitterShape::Sphere;
            e.posX = offX + v.posX * sw;
            e.posY = offY + v.posY * sh;
            e.posZ = 0;
            e.sizeX = e.sizeY = e.sizeZ = v.sphereSize;
            e.emitRate = v.emitRate;
            e.maxParticles = std::max(particleCount_ / nFw, 1);
            e.dirX = v.dx; e.dirY = v.dy; e.dirZ = 0;
            e.coneAngle = v.coneAngle;
            e.colorHue = v.hue; e.colorSaturation = 1.0f;
            e.colorLightness = v.lit;
            e.sizeOverride = v.size;
            outIds.push_back(g_particleSystem->addEmitter(e));
        }
        break;
    }
    case 6: { // Fireflies
        EmitterConfig e; e.type = ParticleType::Firefly;
        e.shape = EmitterShape::Box;
        e.posX = offX; e.posY = offY; e.posZ = 0;
        e.sizeX = sw; e.sizeY = sh; e.sizeZ = 300;
        e.emitRate = particleCount_ / 3.0f;
        e.maxParticles = particleCount_;
        e.colorHue = 55.0f; e.colorSaturation = 1.0f; e.colorLightness = 0.75f;
        // 萤火虫默认大小50, 不再覆盖sizeOverride
        outIds.push_back(g_particleSystem->addEmitter(e));
        break;
    }
    case 7: { // SteamEffect
        EmitterConfig e; e.type = ParticleType::Steam;
        e.shape = EmitterShape::Cone;
        e.posX = offX; e.posY = offY - sh * 0.3f; e.posZ = 0;
        e.sizeX = 150; e.sizeY = 150; e.sizeZ = 150;
        e.emitRate = particleCount_ * 3.0f; e.maxParticles = particleCount_;
        e.dirY = 1.0f; e.coneAngle = 25.0f;
        e.colorHue = 0.0f; e.colorLightness = 0.9f;
        e.sizeOverride = 120;
        outIds.push_back(g_particleSystem->addEmitter(e));
        break;
    }
    case 8: { // DandelionField
        // 蒲公英8种形态: variant 0-2带柄(长/中/短柄), 3-9为不同绒毛形态
        // 每种形态一个发射器, 使用固定textureIndex确保形态正确
        struct DandVariant { int texIdx; const char* desc; };
        DandVariant variants[] = {
            {0, "球形中绒毛+长柄"},    {1, "半球长绒毛+中柄"},
            {2, "盘形稀疏+短柄"},      {3, "扇形稀疏+种子"},
            {4, "球形稀疏绒毛"},       {5, "团状杂乱绒毛"},
            {6, "中心辐射密绒毛"},     {7, "扇形稀疏无种子"},
        };
        int nVariants = sizeof(variants) / sizeof(variants[0]);
        int nEmitters = std::min(nVariants, std::max(particleCount_, 1));

        // 蒲公英从风向源头侧边飘出, 不在区域中心凭空出现
        // 风向: (3-clock)*30° → 3点=0°(右), 6点=-90°(下), 9点=180°(左), 12点=90°(上)
        float windAngleDeg = (windDirection_ < 0.5f) ? 0.0f : (3.0f - windDirection_) * 30.0f;
        float windRad = windAngleDeg * 3.14159265f / 180.0f;
        float wdx = cosf(windRad), wdy = sinf(windRad);
        // 发射器放在上风边缘(风来源侧), 沿边缘分布
        float edgeX = offX - wdx * sw * 0.45f;
        float edgeY = offY - wdy * sh * 0.45f;

        for (int vi = 0; vi < nEmitters; vi++) {
            auto& v = variants[vi];
            EmitterConfig e; e.type = ParticleType::Dandelion;
            e.shape = EmitterShape::Box;
            e.posX = edgeX; e.posY = edgeY; e.posZ = 0;
            // 发射区域: 垂直于风向的窄带, 让粒子从边缘飘入
            e.sizeX = sw * 0.15f; e.sizeY = sh * 0.8f; e.sizeZ = 200;
            e.emitRate = std::max(particleCount_ / 3.0f / nEmitters, 3.0f);
            e.maxParticles = std::max(particleCount_ / nEmitters, 1);
            e.colorHue = 60.0f; e.colorSaturation = 0.3f; e.colorLightness = 0.9f;
            e.textureIndex = v.texIdx; // 固定形态
            outIds.push_back(g_particleSystem->addEmitter(e));
        }
        break;
    }
    default: break;
    }
}

void ParticleUI::applyPreset() {
    static int s_applyCount = 0;
    s_applyCount++;
    if (s_applyCount <= 20)
        dbgPrint("[applyPreset] #%d preset=%d emitterIds=%d slotGroups=%d\n",
                 s_applyCount, (int)currentPreset_, (int)emitterIds_.size(), (int)slotEmitterGroups_.size());
    clearEmitters();
    if (!g_particleSystem) return;
    setupEnvironment();
    if (currentPreset_ >= 0 && currentPreset_ < NUM_BUILTIN_PRESETS) {
        createEmittersForPreset(emitterIds_);
    } else if (currentPreset_ >= (int)PresetEffect::CustomPresetBase) {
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

void ParticleUI::applyCustomParamsToEmitters(const std::vector<int>& ids) {
    if (!g_particleSystem || ids.empty()) return;
    // 自定义参数永远应用 (不再有useCustomParams开关)
    // 程序化模型映射: paramTexIdx_=0 → textureIndex=-1(随机), N → N-1
    int actualTexIdx = (paramTexIdx_ == 0) ? -1 : paramTexIdx_ - 1;
    int nEm = (int)ids.size();
    for (int id : ids) {
        EmitterConfig& em = g_particleSystem->getEmitter(id);
        em.gravityOverride = paramGravity_;
        em.windFactorOverride = paramWindFactor_;
        em.sizeOverride = paramSize_;
        em.lifeOverride = paramLife_;
        em.massOverride = paramMass_;
        em.emitRate = paramEmitRate_;
        em.maxParticles = std::max(particleCount_ / nEm, 1);
        em.colorHue = paramHue_;
        em.colorSaturation = paramSaturation_;
        em.colorLightness = paramLightness_;
        em.textureIndex = actualTexIdx;
        if (paramMeshIdx_ == 0) em.shape = EmitterShape::Box;
        else if (paramMeshIdx_ == 1) em.shape = EmitterShape::Sphere;
        else if (paramMeshIdx_ == 2) em.shape = EmitterShape::Disk;
        else if (paramMeshIdx_ == 3) em.shape = EmitterShape::Cone;
    }
}

// ============================================================================
// 测试接口: 模拟UI面板自定义类型按钮点击
// 与 renderUI() 中 typeNames[i] 按钮点击逻辑完全一致
// ============================================================================
void ParticleUI::simulateCustomButtonClick(int typeIdx) {
    selectedType_ = typeIdx;
    if (g_particleTextures) {
        switch ((ParticleType)typeIdx) {
            case ParticleType::Leaf:      g_particleTextures->ensureSlots(TEX_LEAF_BASE, TEX_LEAF_COUNT); break;
            case ParticleType::Petal:     g_particleTextures->ensureSlots(TEX_PETAL_BASE, TEX_PETAL_COUNT); break;
            case ParticleType::Dandelion: g_particleTextures->ensureSlots(TEX_DAND_BASE, 10); break;
            case ParticleType::Paper:     g_particleTextures->ensureSlots(TEX_PAPER_BASE, 10); break;
            case ParticleType::Spark:     g_particleTextures->ensureSlots(TEX_SPARK_BASE, 10); break;
            case ParticleType::Firefly:   g_particleTextures->ensureSlots(TEX_FLY_BASE, 10); break;
            case ParticleType::Snow:      g_particleTextures->ensureSlots(TEX_SNOW_BASE, 10); break;
            case ParticleType::Rain:      g_particleTextures->ensureSlots(TEX_RAIN_BASE, 10); break;
            case ParticleType::Hail:      g_particleTextures->ensureSlots(TEX_HAIL_BASE, 10); break;
            case ParticleType::Lightning: g_particleTextures->ensureSlots(TEX_LIGHT_BASE, 10); break;
            case ParticleType::Fire:      g_particleTextures->ensureSlots(TEX_FIRE_BASE, 10); break;
            case ParticleType::Steam:     g_particleTextures->ensureSlots(TEX_STEAM_BASE, 10); break;
            case ParticleType::Smoke:     g_particleTextures->ensureSlots(TEX_SMOKE_BASE, 10); break;
            case ParticleType::Firework:  g_particleTextures->ensureSlots(TEX_FW_BASE, 10); break;
            default: break;
        }
    }
    TypeParams tp = getDefaultParams((ParticleType)typeIdx);
    paramGravity_ = tp.gravity;
    paramDrag_ = tp.drag;
    paramWindFactor_ = tp.windFactor;
    paramSize_ = tp.sizeBase;
    paramLife_ = tp.lifeBase;
    paramEmitRate_ = 50.0f;
    paramSpeed_ = tp.speedBase;
    switch ((ParticleType)typeIdx) {
        case ParticleType::Leaf:      paramHue_=90;  paramLightness_=0.45f; paramSaturation_=0.7f; break;
        case ParticleType::Petal:     paramHue_=340; paramLightness_=0.70f; paramSaturation_=0.8f; break;
        case ParticleType::Dandelion: paramHue_=60;  paramLightness_=0.90f; paramSaturation_=0.3f; break;
        case ParticleType::Paper:     paramHue_=40;  paramLightness_=0.80f; paramSaturation_=0.2f; break;
        case ParticleType::Spark:     paramHue_=30;  paramLightness_=0.60f; paramSaturation_=0.8f; break;
        case ParticleType::Firefly:   paramHue_=60;  paramLightness_=0.80f; paramSaturation_=1.0f; break;
        case ParticleType::Snow:      paramHue_=0;   paramLightness_=0.95f; paramSaturation_=0.05f; break;
        case ParticleType::Rain:      paramHue_=210; paramLightness_=0.70f; paramSaturation_=0.3f; break;
        case ParticleType::Hail:      paramHue_=200; paramLightness_=0.80f; paramSaturation_=0.2f; break;
        case ParticleType::Lightning: paramHue_=240; paramLightness_=0.90f; paramSaturation_=0.1f; break;
        case ParticleType::Fire:      paramHue_=25;  paramLightness_=0.60f; paramSaturation_=0.9f; break;
        case ParticleType::Steam:     paramHue_=0;   paramLightness_=0.90f; paramSaturation_=0.0f; break;
        case ParticleType::Smoke:     paramHue_=0;   paramLightness_=0.30f; paramSaturation_=0.0f; break;
        case ParticleType::Firework:  paramHue_=0;   paramLightness_=0.65f; paramSaturation_=1.0f; break;
        default: break;
    }
    paramTexIdx_ = 0;
    paramMeshIdx_ = 0;
    paramMass_ = getDefaultMass((ParticleType)typeIdx);
    currentPreset_ = -1;
    active_ = true;
    rebuildCurrentSlotEmitter();
}

} // namespace particles

// === 以下代码追加到文件末尾 (updateAndRender + renderUI + 全局函数) ===

#include "particle_ui.h"

namespace particles {

void ParticleUI::setPreset(int presetId) {
    currentPreset_ = presetId;
    pendingKillAll_ = true;  // 先清除所有旧粒子，再重新发射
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
int ParticleUI::saveCustomPreset(const char* name) {
    CustomPreset cp;
    cp.name = name ? name : _(u8"未命名");
    cp.settings = getSettings();
    cp.settings.active = true;
    cp.settings.preset = (int)PresetEffect::CustomPresetBase + (int)customPresets_.size();
    customPresets_.push_back(cp);
    return cp.settings.preset;
}

void ParticleUI::renamePreset(int presetId, const std::string& newName) {
    if (presetId >= (int)PresetEffect::CustomPresetBase) {
        int idx = presetId - (int)PresetEffect::CustomPresetBase;
        if (idx >= 0 && idx < (int)customPresets_.size())
            customPresets_[idx].name = newName;
    } else if (presetId >= 0 && presetId < NUM_BUILTIN_PRESETS) {
        builtinDisplayNames_[presetId] = newName;
    }
}

void ParticleUI::deletePreset(int presetId) {
    if (presetId >= (int)PresetEffect::CustomPresetBase) {
        int idx = presetId - (int)PresetEffect::CustomPresetBase;
        if (idx >= 0 && idx < (int)customPresets_.size()) {
            customPresets_.erase(customPresets_.begin() + idx);
            // 重新编号后续预设的preset ID
            for (int i = idx; i < (int)customPresets_.size(); i++)
                customPresets_[i].settings.preset = (int)PresetEffect::CustomPresetBase + i;
            extern void settingsSave();
            settingsSave();
        }
    }
    // 内置预设不允许删除, 只能重命名
}

std::string ParticleUI::getPresetDisplayName(int presetId) const {
    if (presetId >= (int)PresetEffect::CustomPresetBase) {
        int idx = presetId - (int)PresetEffect::CustomPresetBase;
        if (idx >= 0 && idx < (int)customPresets_.size())
            return customPresets_[idx].name;
        return _(u8"未知预设");
    }
    return getBuiltinDisplayName(presetId);
}

void ParticleUI::setPresetDisplayName(int builtinIdx, const std::string& name) {
    if (builtinIdx >= 0 && builtinIdx < NUM_BUILTIN_PRESETS) {
        builtinDisplayNames_[builtinIdx] = name;
        extern void settingsSave();
        settingsSave();
    }
}

std::string ParticleUI::getBuiltinDisplayName(int builtinIdx) const {
    if (builtinIdx < 0 || builtinIdx >= NUM_BUILTIN_PRESETS) return _(u8"未知");
    auto it = builtinDisplayNames_.find(builtinIdx);
    if (it != builtinDisplayNames_.end() && !it->second.empty())
        return it->second;
    return builtinPresetName(builtinIdx);
}

void ParticleUI::getScopeRect(float& left, float& top, float& right, float& bottom) const {
    if (scope_ == Scope::FullScreen || !g_viewer.dimsLoaded) {
        left = 0; top = 0; right = (float)screenW_; bottom = (float)screenH_;
        return;
    }
    // ImageArea: 图片AABB
    float cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
    float cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
    float halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
    float halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
    float rad = g_viewer.rotation * 3.14159265f / 180.0f;
    float c = fabsf(cosf(rad)), s = fabsf(sinf(rad));
    float bbHalfW = halfW * c + halfH * s;
    float bbHalfH = halfW * s + halfH * c;
    left   = cx - bbHalfW;
    top    = cy - bbHalfH;
    right  = cx + bbHalfW;
    bottom = cy + bbHalfH;
}

void ParticleUI::updateAndRender(float dt) {
    // 延迟GPU操作: 在GL context内执行killAllParticles (即使active_=false也要执行)
    if (pendingKillAll_) {
        if (g_particleSystem) g_particleSystem->killAllParticles();
        pendingKillAll_ = false;
    }

    // 在GL上下文中flush待上传的按需贴图 (ensureSlots标记的CPU端贴图)
    if (g_particleTextures) g_particleTextures->flushPendingUploads();

    if (!active_ || !g_particleSystem) return;

    // 像素碰撞: 使用预上传的碰撞纹理 (不依赖FBO捕获)
    // DX11模式下粒子FBO被清除为透明, 无背景内容可捕获
    // 碰撞背景通过 setCollisionBackground() → uploadBackground() 直接上传
    if (pixelCollision_ && g_collisionSystem) {
        g_particleSystem->setCollisionTexture(g_collisionSystem->getCollisionTexture());
    }
    g_particleSystem->setPixelCollisionEnabled(pixelCollision_);

    // 窗口边界 (CPU端获取)
#ifdef _WIN32
    extern HWND g_hwnd;
    if (g_hwnd) {
        RECT rc;
        if (GetWindowRect(g_hwnd, &rc)) {
            g_particleSystem->setWindowBounds(
                rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);
        }
    }
#endif

    Environment& env = g_particleSystem->getEnvironment();
    // 风向: (3-clock)*30° → 3点=0°(右), 6点=-90°(下), 9点=180°(左), 12点=90°(上)
    float windAngleDeg;
    if (windDirection_ < 0.5f) {
        windAngleDeg = (float)(rand() % 360);
    } else {
        windAngleDeg = (3.0f - windDirection_) * 30.0f;
    }
    float windRad = windAngleDeg * 3.14159265f / 180.0f;
    env.windBaseX = cosf(windRad) * windStrength_;
    env.windBaseY = sinf(windRad) * windStrength_;
    env.windBaseZ = 0.0f;
    env.windTurbulence = turbulence_;

    // === 叠加微风+声浪力 (粒子系统接收三个风力源的叠加效果) ===
    // 微风/声浪坐标系: +Y=下(物理空间); 粒子世界坐标系: +Y=上 → Y轴需翻转
    // 系数使用per-image持久化值(breezeScale_/airwaveScale_), 若为0则使用全局默认值
    {
        float bs = (breezeScale_ > 0.0f) ? breezeScale_ : g_config.particleBreezeScale;
        float as = (airwaveScale_ > 0.0f) ? airwaveScale_ : g_config.particleAirwaveScale;
        float breezeX = getBreezeForceX() * bs;
        float breezeY = -getBreezeForceY() * bs; // Y轴翻转

        float airwaveX = getDirectWindForceX() * as;
        float airwaveY = -getDirectWindForceY() * as; // Y轴翻转

        env.windBaseX += breezeX + airwaveX;
        env.windBaseY += breezeY + airwaveY;
    }

    // === 视图增量: ImageArea模式下粒子跟随图片拖动/缩放 ===
    static float s_lastImgCx = 0, s_lastImgCy = 0;
    if (scope_ == Scope::ImageArea && g_viewer.dimsLoaded) {
        // 全屏坐标→粒子世界坐标缩放(与applyPreset中一致)
        float sx = (float)screenW_ / (float)g_viewer.screenW;
        float sy = (float)screenH_ / (float)g_viewer.screenH;
        float imgCx = (g_viewer.screenW * 0.5f + g_viewer.offsetX) * sx;
        float imgCy = (g_viewer.screenH * 0.5f + g_viewer.offsetY) * sy;
        float wcx = screenW_ * 0.5f, wcy = screenH_ * 0.5f;
        float curWorldX = imgCx - wcx;
        float curWorldY = wcy - imgCy;
        // 增量 = 当前位置 - 上一帧位置 (世界坐标)
        env.viewDeltaX = curWorldX - s_lastImgCx;
        env.viewDeltaY = curWorldY - s_lastImgCy;
        s_lastImgCx = curWorldX;
        s_lastImgCy = curWorldY;
    } else {
        env.viewDeltaX = 0.0f;
        env.viewDeltaY = 0.0f;
        s_lastImgCx = 0;
        s_lastImgCy = 0;
    }

    // === scope变化检测: scope切换时重新应用 ===
    // 必须对所有粒子类型(含preset=-1自定义)重建, 否则emitter位置停留在旧scope坐标系
    static Scope s_lastScope = Scope::FullScreen;
    if (s_lastScope != scope_) {
        s_lastScope = scope_;
        rebuildAllEmitters();
    }

    // === ImageArea模式: 图片缩放/尺寸变化时重新应用 ===
    // 发射器位置/大小基于图片区域, 缩放变化时需重新设置emitter的绝对坐标
    // 关键: 自定义粒子(preset=-1)也必须重建, 否则emitter位置永远停留在旧坐标!
    // 注意: 图片拖动(offsetX/Y变化)不触发重建 — 由viewDeltaX/Y增量平移粒子处理
    static float s_lastImgScale = -1.0f;
    static float s_lastImgW = 0, s_lastImgH = 0;
    if (scope_ == Scope::ImageArea && g_viewer.dimsLoaded) {
        float curScale = g_viewer.scale;
        float curW = g_viewer.baseW, curH = g_viewer.baseH;
        if (s_lastImgScale < 0) {
            s_lastImgScale = curScale; s_lastImgW = curW; s_lastImgH = curH;
        }
        // 缩放变化>5%或图片尺寸变化时重建
        bool scaleChanged = fabsf(curScale - s_lastImgScale) / std::max(s_lastImgScale, 0.001f) > 0.05f;
        bool sizeChanged = (curW != s_lastImgW || curH != s_lastImgH);
        if (scaleChanged || sizeChanged) {
            s_lastImgScale = curScale;
            s_lastImgW = curW; s_lastImgH = curH;
            rebuildAllEmitters();
        }
    }

    // 显示范围：ImageArea模式下限制发射器位置和边界到图片区域
    float scopeL, scopeT, scopeR, scopeB;
    getScopeRect(scopeL, scopeT, scopeR, scopeB);
    if (scope_ == Scope::ImageArea) {
        // getScopeRect返回全屏坐标, 需缩放到粒子世界坐标系
        float sx = (float)screenW_ / (float)g_viewer.screenW;
        float sy = (float)screenH_ / (float)g_viewer.screenH;
        float sL = scopeL * sx, sR = scopeR * sx;
        float sT = scopeT * sy, sB = scopeB * sy;
        float wcx = screenW_ * 0.5f, wcy = screenH_ * 0.5f;
        float imgBoundMinX = sL - wcx;
        float imgBoundMaxX = sR - wcx;
        float imgBoundMinY = wcy - sB;
        float imgBoundMaxY = wcy - sT;
        float imgW = sR - sL, imgH = sB - sT;
        float margIX = std::max(imgW * 0.25f, screenW_ * 0.05f);
        float margIY = std::max(imgH * 0.25f, screenH_ * 0.05f);
        env.boundMinX = imgBoundMinX - margIX;
        env.boundMaxX = imgBoundMaxX + margIX;
        env.boundMinY = imgBoundMinY - margIY;
        env.boundMaxY = imgBoundMaxY + margIY;
        env.boundMinZ = -800.0f;
        env.boundMaxZ = 800.0f;
        env.groundY = imgBoundMinY;
    } else {
        // 全屏模式: 边界margin按屏幕尺寸比例
        float margX2 = screenW_ * 0.15f;
        float margY2 = screenH_ * 0.15f;
        env.boundMinX = -screenW_ * 0.5f - margX2;
        env.boundMaxX = screenW_ * 0.5f + margX2;
        env.boundMinY = -screenH_ * 0.5f - margY2;
        env.boundMaxY = screenH_ * 0.5f + margY2;
        env.boundMinZ = -800.0f;
        env.boundMaxZ = 800.0f;
        env.groundY = -screenH_ * 0.5f;
    }

    g_particleSystem->update(dt);

    // ImageArea模式: 用GL scissor裁剪渲染区域到图片范围
    if (scope_ == Scope::ImageArea) {
        // scissor在FBO上操作, 必须用FBO坐标(=screenW_×screenH_)
        // getScopeRect返回全屏坐标(g_viewer.screenW×screenH), 需缩放
        float sx = (float)screenW_ / (float)g_viewer.screenW;
        float sy = (float)screenH_ / (float)g_viewer.screenH;
        int scX = (int)(scopeL * sx);
        int scW = (int)((scopeR - scopeL) * sx);
        // Y翻转: 全屏坐标top-down → FBO坐标bottom-up
        int scY = (int)((float)screenH_ - scopeB * sy);
        int scH = (int)((scopeB - scopeT) * sy);
        glEnable(GL_SCISSOR_TEST);
        glScissor(scX, scY, scW, scH);
    }

    if (g_particleTextures)
        g_particleSystem->render(g_particleTextures->getTextureHandle());

    if (scope_ == Scope::ImageArea) {
        glDisable(GL_SCISSOR_TEST);
    }
}

void ParticleUI::renderUI() {
    if (!showUI_) { panelRectValid_ = false; wasOpen_ = false; repositionFrames_ = 0; lastWinH_ = 0; return; }

    // ── 每次打开时重新定位: 对齐图片右边缘和底部 ──
    bool justOpened = !wasOpen_;
    wasOpen_ = true;

    float realSW = g_viewer.screenW > 0 ? g_viewer.screenW : 1920.0f;
    float realSH = g_viewer.screenH > 0 ? g_viewer.screenH : 1080.0f;

    if (justOpened) {
        // 计算图片在屏幕上的右边缘和底部
        float imgR = realSW * 0.5f + 50;   // 默认位置（图片未加载时）
        float imgBottom = realSH - 50;
        if (g_viewer.dimsLoaded) {
            float cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
            float cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
            float halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
            float halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
            if (g_viewer.isRotated90()) std::swap(halfW, halfH); // 旋转90/270度时宽高互换
            imgR = cx + halfW;              // 面板左边缘 = 紧贴图片右边缘
            imgBottom = cy + halfH;         // 图片底部
        }

        // 估算面板高度（上次关闭前记录的高度，或默认600）
        // 注意: panelRectValid_在关闭时已重置为false，但 panelBottom_/panelTop_ 仍保留上次值
        float estPanelH = (panelBottom_ > panelTop_)
                          ? (panelBottom_ - panelTop_) : 600.0f;
        float panelX = imgR;
        float panelY = imgBottom - estPanelH;  // 底部对齐
        if (panelY < 50) panelY = 50;          // 不超出屏幕顶部
        if (panelX + 340 > realSW) panelX = realSW - 360; // 防右溢出

        ImGui::SetNextWindowPos(ImVec2(panelX, panelY), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(340, estPanelH), ImGuiCond_FirstUseEver);
        // AlwaysAutoResize 需要 2~3 帧才能收敛到真实尺寸，设置持续修正帧数
        repositionFrames_ = 3;
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(300, 100), ImVec2(500, 2000));

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize;

    if (!ImGui::Begin(_(u8"粒子效果"), &showUI_, flags)) {
        panelRectValid_ = false;
        ImGui::End(); return;
    }

    // 打开后前N帧: 用实际窗口高度精确调整底部对齐
    // (AlwaysAutoResize模式下，窗口真实尺寸需要数帧才收敛，持续修正确保最终精确对齐)
    // 之后: 检测高度变化(展开/折叠自定义参数), 保持底部固定向上增长
    if (repositionFrames_ > 0 && g_viewer.dimsLoaded) {
        ImVec2 winSize = ImGui::GetWindowSize();
        float cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
        float cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
        float halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
        float halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
        if (g_viewer.isRotated90()) std::swap(halfW, halfH);
        float imgR = cx + halfW;          // 紧贴图片右边缘
        float imgBottom = cy + halfH;

        float panelX = imgR;
        float panelY = imgBottom - winSize.y;  // 真正的底部对齐
        if (panelY < 50) panelY = 50;
        if (panelX + winSize.x > realSW) panelX = realSW - winSize.x - 20;
        ImGui::SetWindowPos(ImVec2(panelX, panelY));
        repositionFrames_--;
        // 更新跟踪值供后续高度变化检测使用
        lastWinH_ = winSize.y;
        lastWinBottom_ = panelY + winSize.y;
    } else if (lastWinH_ > 0) {
        // 检测高度变化(展开/折叠自定义参数等): 保持底部固定, 向上/向下调整
        ImVec2 curPos = ImGui::GetWindowPos();
        ImVec2 curSize = ImGui::GetWindowSize();
        if (fabs(curSize.y - lastWinH_) > 0.5f) {
            float newY = lastWinBottom_ - curSize.y;
            if (newY < 50) newY = 50;
            ImGui::SetWindowPos(ImVec2(curPos.x, newY));
            lastWinBottom_ = newY + curSize.y;
        } else {
            lastWinBottom_ = curPos.y + curSize.y;
        }
        lastWinH_ = curSize.y;
    }

    float contentW = ImGui::GetWindowContentRegionMax().x -
                     ImGui::GetWindowContentRegionMin().x;
    ImGui::PushItemWidth(contentW * 0.5f);

    // === 状态控制 ===
    ImGui::Checkbox(TI(u8"激活", "##active").c_str(), &active_);

    // === 多配置Slot选择 ===
    // 粒子面板是编辑工具: 切换/新增/删除只改变面板编辑目标, 不影响其他slot的显示
    {
        extern OverlayState g_overlay;
        auto& vec = g_overlay.imageParticles[g_overlay.currentImage];
        int slotCount = (int)vec.size();
        if (currentSlot_ >= slotCount) currentSlot_ = slotCount - 1;
        if (currentSlot_ < 0) currentSlot_ = 0;

        // 下拉选择框 — 命名基于预设或粒子类型
        const char* singleTypeNames[] = {
            _(u8"落叶"),_(u8"花瓣"),_(u8"蒲公英"),_(u8"纸片"),_(u8"火星"),_(u8"萤火虫"),
            _(u8"雪花"),_(u8"雨"),_(u8"冰雹"),_(u8"闪电"),_(u8"火焰"),_(u8"蒸汽"),_(u8"烟雾"),_(u8"烟花")
        };
        // 生成slot名称: 预设用预设名, 单粒子类型用类型名
        auto getSlotName = [&](int idx) -> std::string {
            if (idx < 0 || idx >= slotCount) return _(u8"未知");
            int p = vec[idx].preset;
            if (p >= 100) {
                int ci = p - 100;
                if (ci < (int)customPresets_.size()) return customPresets_[ci].name;
                return _(u8"自定义预设");
            }
            if (p >= 0 && p <= 8) return getBuiltinDisplayName(p);
            // 单粒子类型: preset<0 (=-1), 基于selectedType命名
            int st = vec[idx].selectedType;
            if (st >= 0 && st <= 13) return singleTypeNames[st];
            return std::string(_(u8"自定义"));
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
            // 下拉选择框 — 命名基于预设或粒子类型
            char slotLabel[256];
            // 翻译的标签 + ImGui稳定ID
            {
                char slotText[256];
                snprintf(slotText, sizeof(slotText), _(u8"配置 %d: %s"),
                         currentSlot_ + 1, getSlotName(currentSlot_).c_str());
                snprintf(slotLabel, sizeof(slotLabel), "%s###slotcombo", slotText);
            }

            ImGui::PushItemWidth(contentW * 0.5f);
            if (ImGui::BeginCombo(u8"##slotcombo", slotLabel)) {
                for (int i = 0; i < slotCount; i++) {
                    char label[256];
                    snprintf(label, sizeof(label), _(u8"配置 %d: %s"), i + 1, getSlotName(i).c_str());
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
                    if (currentSlot_ >= (int)vec.size()) currentSlot_ = (int)vec.size() - 1;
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
    // 内置预设按钮 (带改名N按钮)
    for (int i = 0; i < NUM_BUILTIN_PRESETS; i++) {
        ImGui::PushID(i);
        std::string dispName = getBuiltinDisplayName(i);
        if (editingPresetId_ == i) {
            // 改名模式: 输入框 + 确定 + 取消
            if (editNeedsFocus_) {
                ImGui::SetKeyboardFocusHere();
                editNeedsFocus_ = false;
            }
            ImGui::PushItemWidth(contentW * 0.5f);
            bool entered = ImGui::InputText("##rename", editNameBuf_, sizeof(editNameBuf_),
                                            ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::PopItemWidth();
            ImGui::SameLine();
            if (ImGui::Button(TI(u8"确定", "##okren").c_str()) || entered) {
                setPresetDisplayName(i, std::string(editNameBuf_));
                editingPresetId_ = -1;
            }
            ImGui::SameLine();
            if (ImGui::Button(TI(u8"取消", "##cncren").c_str())) {
                editingPresetId_ = -1;
            }
        } else {
            char btnId[256];
            snprintf(btnId, sizeof(btnId), "%s###preset%d", dispName.c_str(), i);
            if (ImGui::Button(btnId, ImVec2(-48, 0))) {
                setPreset(i); active_ = true;
            }
            ImGui::SameLine();
            if (ImGui::Button(TI(u8"改名", "##ren").c_str(), ImVec2(44, 0))) {
                editingPresetId_ = i;
                editNeedsFocus_ = true;
                strncpy(editNameBuf_, dispName.c_str(), sizeof(editNameBuf_) - 1);
                editNameBuf_[sizeof(editNameBuf_) - 1] = 0;
            }
        }
        ImGui::PopID();
    }
    // 自定义预设按钮 (带改名N和删除X按钮)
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
            bool entered = ImGui::InputText("##renamecp", editNameBuf_, sizeof(editNameBuf_),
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
            if (ImGui::Button(btnId, ImVec2(-96, 0))) {
                setPreset(presetId); active_ = true;
            }
            ImGui::SameLine();
            if (ImGui::Button(TI(u8"改名", "##rencp").c_str(), ImVec2(44, 0))) {
                editingPresetId_ = presetId;
                editNeedsFocus_ = true;
                strncpy(editNameBuf_, dispName.c_str(), sizeof(editNameBuf_) - 1);
                editNameBuf_[sizeof(editNameBuf_) - 1] = 0;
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
    ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), _(u8"自定义"));
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 20.0f);
    if (ImGui::Button(TI(u8"保存为预设", "##savepreset").c_str())) {
        const char* typeNames2[] = {
            _(u8"落叶"),_(u8"花瓣"),_(u8"蒲公英"),_(u8"纸片"),_(u8"火星"),_(u8"萤火虫"),
            _(u8"雪花"),_(u8"雨"),_(u8"冰雹"),_(u8"闪电"),_(u8"火焰"),_(u8"蒸汽"),_(u8"烟雾"),_(u8"烟花")
        };
        const char* tName = (selectedType_ >= 0 && selectedType_ <= 13) ? typeNames2[selectedType_] : _(u8"自定义");
        int sameTypeCount = 0;
        for (auto& cp : customPresets_) {
            if (cp.settings.selectedType == selectedType_) sameTypeCount++;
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
        // 只恢复当前粒子参数到默认值，不改变slot列表
        windStrength_ = 0.5f;
        windDirection_ = 3.0f;
        turbulence_ = 1.0f;
        particleCount_ = 100;
        selectedType_ = 0;
        paramTexIdx_ = 0;
        paramMeshIdx_ = 0;
        paramGravity_ = 9.8f;
        paramDrag_ = 0.5f;
        paramWindFactor_ = 2.0f;
        paramSize_ = 20.0f;
        paramLife_ = 10.0f;
        paramEmitRate_ = 50.0f;
        paramSpeed_ = 1.0f;
        paramHue_ = 90.0f;
        paramLightness_ = 0.5f;
        paramSaturation_ = 1.0f;
        paramBounce_ = 0.3f;
        paramMass_ = 1.0f;
        pixelCollision_ = false;
        breezeScale_ = 0.0f;
        airwaveScale_ = 0.0f;
        emitPositionMode_ = 0;
        emitPosX_ = 0.5f;
        emitPosY_ = 0.5f;
        // 重新应用预设以更新emitter
        if (currentPreset_ >= 0) {
            applyPreset();
        }
    }
    const char* typeNames[] = {
        _(u8"落叶"),_(u8"花瓣"),_(u8"蒲公英"),_(u8"纸片"),_(u8"火星"),_(u8"萤火虫"),
        _(u8"雪花"),_(u8"雨"),_(u8"冰雹"),_(u8"闪电"),_(u8"火焰"),_(u8"蒸汽"),_(u8"烟雾"),_(u8"烟花")
    };
    for (int i = 0; i < 14; i++) {
        if (i > 0 && i % 4 != 0) ImGui::SameLine();
        bool sel = (selectedType_ == i);
        if (sel) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.3f,0.6f,1.0f,1.0f));
        char btnId[128];
        snprintf(btnId, sizeof(btnId), "%s###type%d", typeNames[i], i);
        if (ImGui::Button(btnId, ImVec2(contentW*0.22f, 0))) {
            selectedType_ = i;
            if (g_particleTextures) {
                switch ((ParticleType)i) {
                    case ParticleType::Leaf:      g_particleTextures->ensureSlots(TEX_LEAF_BASE, TEX_LEAF_COUNT); break;
                    case ParticleType::Petal:     g_particleTextures->ensureSlots(TEX_PETAL_BASE, TEX_PETAL_COUNT); break;
                    case ParticleType::Dandelion: g_particleTextures->ensureSlots(TEX_DAND_BASE, 10); break;
                    case ParticleType::Paper:     g_particleTextures->ensureSlots(TEX_PAPER_BASE, 10); break;
                    case ParticleType::Spark:     g_particleTextures->ensureSlots(TEX_SPARK_BASE, 10); break;
                    case ParticleType::Firefly:   g_particleTextures->ensureSlots(TEX_FLY_BASE, 10); break;
                    case ParticleType::Snow:      g_particleTextures->ensureSlots(TEX_SNOW_BASE, 10); break;
                    case ParticleType::Rain:      g_particleTextures->ensureSlots(TEX_RAIN_BASE, 10); break;
                    case ParticleType::Hail:      g_particleTextures->ensureSlots(TEX_HAIL_BASE, 10); break;
                    case ParticleType::Lightning: g_particleTextures->ensureSlots(TEX_LIGHT_BASE, 10); break;
                    case ParticleType::Fire:      g_particleTextures->ensureSlots(TEX_FIRE_BASE, 10); break;
                    case ParticleType::Steam:     g_particleTextures->ensureSlots(TEX_STEAM_BASE, 10); break;
                    case ParticleType::Smoke:     g_particleTextures->ensureSlots(TEX_SMOKE_BASE, 10); break;
                    case ParticleType::Firework:  g_particleTextures->ensureSlots(TEX_FW_BASE, 10); break;
                    default: break;
                }
            }
            TypeParams tp = getDefaultParams((ParticleType)i);
            paramGravity_ = tp.gravity;
            paramDrag_ = tp.drag;
            paramWindFactor_ = tp.windFactor;
            paramSize_ = tp.sizeBase;
            paramLife_ = tp.lifeBase;
            paramEmitRate_ = 50.0f;
            paramSpeed_ = tp.speedBase;
            switch ((ParticleType)i) {
                case ParticleType::Leaf:      paramHue_=90;  paramLightness_=0.45f; paramSaturation_=0.7f; break;
                case ParticleType::Petal:     paramHue_=340; paramLightness_=0.70f; paramSaturation_=0.8f; break;
                case ParticleType::Dandelion: paramHue_=60;  paramLightness_=0.90f; paramSaturation_=0.3f; break;
                case ParticleType::Paper:     paramHue_=40;  paramLightness_=0.80f; paramSaturation_=0.2f; break;
                case ParticleType::Spark:     paramHue_=30;  paramLightness_=0.60f; paramSaturation_=0.8f; break;
                case ParticleType::Firefly:   paramHue_=60;  paramLightness_=0.80f; paramSaturation_=1.0f; break;
                case ParticleType::Snow:      paramHue_=0;   paramLightness_=0.95f; paramSaturation_=0.05f; break;
                case ParticleType::Rain:      paramHue_=210; paramLightness_=0.70f; paramSaturation_=0.3f; break;
                case ParticleType::Hail:      paramHue_=200; paramLightness_=0.80f; paramSaturation_=0.2f; break;
                case ParticleType::Lightning: paramHue_=240; paramLightness_=0.90f; paramSaturation_=0.1f; break;
                case ParticleType::Fire:      paramHue_=25;  paramLightness_=0.60f; paramSaturation_=0.9f; break;
                case ParticleType::Steam:     paramHue_=0;   paramLightness_=0.90f; paramSaturation_=0.0f; break;
                case ParticleType::Smoke:     paramHue_=0;   paramLightness_=0.30f; paramSaturation_=0.0f; break;
                case ParticleType::Firework:  paramHue_=0;   paramLightness_=0.65f; paramSaturation_=1.0f; break;
                default: break;
            }
            paramTexIdx_ = 0;
            paramMeshIdx_ = 0;
            paramMass_ = getDefaultMass((ParticleType)i);
            currentPreset_ = -1;
            active_ = true;
            rebuildCurrentSlotEmitter();
        }
        if (sel) ImGui::PopStyleColor();
    }

    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), _(u8"环境参数"));
    ImGui::SliderFloat(TI(u8"风力", "##wind").c_str(), &windStrength_, 0.0f, 5.0f, "%.1f");
    {
        int windClock = (int)windDirection_;
        const char* dirNames[] = {_(u8"随机"),u8"1",u8"2",u8"3→",u8"4",u8"5",u8"6↓",u8"7",u8"8",u8"9←",u8"10",u8"11",u8"12↑"};
        ImGui::SliderInt(TI(u8"风向(点)", "##dir").c_str(), &windClock, 0, 12, dirNames[windClock > 12 ? 0 : windClock]);
        windDirection_ = (float)windClock;
    }
    ImGui::SliderFloat(TI(u8"湍流", "##turb").c_str(), &turbulence_, 0.0f, 2.0f, "%.2f");
    if (ImGui::SliderInt(TI(u8"最大粒子数", "##count").c_str(), &particleCount_, 1, 300)) {
        // 原地更新已有emitter的maxParticles, 不重建emitter
        // 重建会丢失per-emitter状态并触发initialFill爆发
        if (!emitterIds_.empty() && g_particleSystem) {
            int nEm = (int)emitterIds_.size();
            for (int id : emitterIds_) {
                EmitterConfig& em = g_particleSystem->getEmitter(id);
                em.maxParticles = std::max(particleCount_ / nEm, 1);
            }
        }
    }

    ImGui::Separator();
    // === 粒子发射位置 ===
    ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), _(u8"发射位置"));
    {
        const char* posModeNames[] = {_(u8"全图"), _(u8"顶部"), _(u8"底部"), _(u8"逆风侧"), _(u8"固定位置")};
        int prevMode = emitPositionMode_;
        ImGui::SliderInt(TI(u8"位置模式", "##emitpos").c_str(), &emitPositionMode_, 0, 4, posModeNames[emitPositionMode_ > 4 ? 0 : emitPositionMode_]);
        if (emitPositionMode_ == 4) {
            // 固定位置: 显示X/Y滑条
            ImGui::SliderFloat(TI(u8"位置X", "##emitpx").c_str(), &emitPosX_, 0.0f, 1.0f, "%.2f");
            ImGui::SliderFloat(TI(u8"位置Y", "##emitpy").c_str(), &emitPosY_, 0.0f, 1.0f, "%.2f");
        }
        if (prevMode != emitPositionMode_) rebuildCurrentSlotEmitter();
    }

    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), _(u8"粒子参数"));
    // (自定义参数永久开启, 不再有开关)
    {
        int prevTexIdx = paramTexIdx_;
        // 贴图选择 — 按selectedType_显示对应类型变体名称
        {
            const char* variantNames[12];
            int variantCount = 0;
            const char* baseLabel = _(u8"默认");
            switch ((ParticleType)selectedType_) {
                case ParticleType::Leaf: {
                    for (int i = 0; i < 10; i++) variantNames[i] = g_leafNames[i].cn;
                    variantCount = 11; baseLabel = _(u8"随机");
                    break;
                }
                case ParticleType::Petal: {
                    for (int i = 0; i < 12; i++) variantNames[i] = g_petalNames[i].cn;
                    variantCount = 12; baseLabel = _(u8"随机");
                    break;
                }
                default: {
                    const char* defaultNames[] = {
                        _(u8"变体1"),_(u8"变体2"),_(u8"变体3"),_(u8"变体4"),_(u8"变体5"),
                        _(u8"变体6"),_(u8"变体7"),_(u8"变体8"),_(u8"变体9"),_(u8"变体10")
                    };
                    for (int i = 0; i < 10; i++) variantNames[i] = defaultNames[i];
                    variantCount = 10; baseLabel = _(u8"随机");
                    break;
                }
            }
            int maxIdx = variantCount;
            if (paramTexIdx_ < 0) paramTexIdx_ = 0;
            if (paramTexIdx_ > maxIdx) paramTexIdx_ = maxIdx;
            const char* curName = (paramTexIdx_ == 0) ? baseLabel : variantNames[paramTexIdx_ - 1];
            ImGui::SliderInt(TI(u8"程序化模型", "##tex").c_str(), &paramTexIdx_, 0, maxIdx, curName);
            // 切换程序化模型时, 更新面板的size和color为该变体的初始值
            if (paramTexIdx_ != prevTexIdx && paramTexIdx_ > 0) {
                TypeParams tp = getDefaultParams((ParticleType)selectedType_);
                paramSize_ = tp.sizeBase;
                paramHue_ = tp.gravity; // NOT gravity - just a placeholder, real defaults below
                // 还原正确颜色默认值
                switch ((ParticleType)selectedType_) {
                    case ParticleType::Leaf:      paramHue_=90;  paramLightness_=0.45f; paramSaturation_=0.7f; break;
                    case ParticleType::Petal:     paramHue_=340; paramLightness_=0.70f; paramSaturation_=0.8f; break;
                    case ParticleType::Dandelion: paramHue_=60;  paramLightness_=0.90f; paramSaturation_=0.3f; break;
                    case ParticleType::Paper:     paramHue_=40;  paramLightness_=0.80f; paramSaturation_=0.2f; break;
                    case ParticleType::Spark:     paramHue_=30;  paramLightness_=0.60f; paramSaturation_=0.8f; break;
                    case ParticleType::Firefly:   paramHue_=60;  paramLightness_=0.80f; paramSaturation_=1.0f; break;
                    case ParticleType::Snow:      paramHue_=0;   paramLightness_=0.95f; paramSaturation_=0.05f; break;
                    case ParticleType::Rain:      paramHue_=210; paramLightness_=0.70f; paramSaturation_=0.3f; break;
                    case ParticleType::Hail:      paramHue_=200; paramLightness_=0.80f; paramSaturation_=0.2f; break;
                    case ParticleType::Lightning: paramHue_=240; paramLightness_=0.90f; paramSaturation_=0.1f; break;
                    case ParticleType::Fire:      paramHue_=25;  paramLightness_=0.60f; paramSaturation_=0.9f; break;
                    case ParticleType::Steam:     paramHue_=0;   paramLightness_=0.90f; paramSaturation_=0.0f; break;
                    case ParticleType::Smoke:     paramHue_=0;   paramLightness_=0.30f; paramSaturation_=0.0f; break;
                    case ParticleType::Firework:  paramHue_=0;   paramLightness_=0.65f; paramSaturation_=1.0f; break;
                    default: break;
                }
                paramSize_ = tp.sizeBase;
            }
            int actualTexIdx = (paramTexIdx_ == 0) ? -1 : paramTexIdx_ - 1;
            for (int id : emitterIds_) {
                if (g_particleSystem)
                    g_particleSystem->getEmitter(id).textureIndex = actualTexIdx;
            }
        }
        // 模型/形状选择
        {
            const char* shapeNames[] = {_(u8"方块(Box)"),_(u8"球体(Sphere)"),_(u8"圆盘(Disk)"),_(u8"锥体(Cone)")};
            int shapeIdx = paramMeshIdx_;
            ImGui::SliderInt(TI(u8"发射形状", "##shape").c_str(), &shapeIdx, 0, 3, shapeNames[shapeIdx > 3 ? 0 : shapeIdx]);
            paramMeshIdx_ = shapeIdx;
        }
        ImGui::SliderFloat(TI(u8"重力", "##grav").c_str(), &paramGravity_, -5.0f, 25.0f, "%.1f");
        ImGui::SliderFloat(TI(u8"质量", "##mass").c_str(), &paramMass_, 0.0f, 20.0f, "%.1f");
        ImGui::SliderFloat(TI(u8"风感度", "##windf").c_str(), &paramWindFactor_, 0.0f, 5.0f, "%.1f");
        ImGui::SliderFloat(TI(u8"大小", "##size").c_str(), &paramSize_, 2.0f, 150.0f, "%.1f");
        ImGui::SliderFloat(TI(u8"寿命(秒)", "##life").c_str(), &paramLife_, 0.3f, 30.0f, "%.1f");
        ImGui::SliderFloat(TI(u8"发射率(/秒)", "##emit").c_str(), &paramEmitRate_, 1.0f, 500.0f, "%.0f");
        // 颜色: 调色板 (ColorPicker3)
        ImGui::Separator();
        ImGui::TextColored(ImVec4(0.8f, 0.8f, 0.4f, 1), _(u8"颜色"));
        {
            // HSL(hue, sat, lit) → RGB float[3] for ImGui::ColorPicker3
            float h = fmodf(paramHue_, 360.0f) / 360.0f;
            float C = (1.0f - fabsf(2.0f * paramLightness_ - 1.0f)) * paramSaturation_;
            float X = C * (1.0f - fabsf(fmodf(h * 6.0f, 2.0f) - 1.0f));
            float M = paramLightness_ - C * 0.5f;
            float col3[3];
            if (h < 1.0f/6.0f)       { col3[0]=C+M; col3[1]=X+M; col3[2]=M; }
            else if (h < 2.0f/6.0f)  { col3[0]=X+M; col3[1]=C+M; col3[2]=M; }
            else if (h < 3.0f/6.0f)  { col3[0]=M;   col3[1]=C+M; col3[2]=X+M; }
            else if (h < 4.0f/6.0f)  { col3[0]=M;   col3[1]=X+M; col3[2]=C+M; }
            else if (h < 5.0f/6.0f)  { col3[0]=X+M; col3[1]=M;   col3[2]=C+M; }
            else                     { col3[0]=C+M; col3[1]=M;   col3[2]=X+M; }
            if (ImGui::ColorPicker3(u8"##colorpicker", col3, ImGuiColorEditFlags_DisplayHSV)) {
                // RGB → HSL
                float r = col3[0], g = col3[1], b = col3[2];
                float maxVal = fmaxf(r, fmaxf(g, b));
                float minVal = fminf(r, fminf(g, b));
                float newL = (maxVal + minVal) * 0.5f;
                float newS = 0, newH = 0;
                if (maxVal != minVal) {
                    float d = maxVal - minVal;
                    newS = newL > 0.5f ? d / (2.0f - maxVal - minVal) : d / (maxVal + minVal);
                    if (maxVal == r) newH = fmodf((g - b) / d + (g < b ? 6.0f : 0.0f), 6.0f) * 60.0f;
                    else if (maxVal == g) newH = ((b - r) / d + 2.0f) * 60.0f;
                    else newH = ((r - g) / d + 4.0f) * 60.0f;
                }
                paramHue_ = newH;
                paramSaturation_ = newS;
                paramLightness_ = newL;
            }
        }

        if (!emitterIds_.empty() && g_particleSystem) {
            int nEm = (int)emitterIds_.size();
            for (int id : emitterIds_) {
                EmitterConfig& em = g_particleSystem->getEmitter(id);
                em.gravityOverride = paramGravity_;
                em.windFactorOverride = paramWindFactor_;
                em.sizeOverride = paramSize_;
                em.lifeOverride = paramLife_;
                em.massOverride = paramMass_;
                em.emitRate = paramEmitRate_;
                em.maxParticles = std::max(particleCount_ / nEm, 1);
                em.colorHue = paramHue_;
                em.colorSaturation = paramSaturation_;
                em.colorLightness = paramLightness_;
                if (paramMeshIdx_ == 0) em.shape = EmitterShape::Box;
                else if (paramMeshIdx_ == 1) em.shape = EmitterShape::Sphere;
                else if (paramMeshIdx_ == 2) em.shape = EmitterShape::Disk;
                else if (paramMeshIdx_ == 3) em.shape = EmitterShape::Cone;
            }
        }
    }

    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), _(u8"外部风力叠加"));
    // per-image持久化: breezeScale_/airwaveScale_ 仅持久化到.fcc.json (ParticleSettings)
    // 不写入全局g_config — 全局值仅作为首次默认值
    // 当breezeScale_为0(未初始化)时, 使用全局默认值初始化per-image值
    if (breezeScale_ == 0.0f) breezeScale_ = g_config.particleBreezeScale;
    if (airwaveScale_ == 0.0f) airwaveScale_ = g_config.particleAirwaveScale;
    ImGui::SliderFloat(TI(u8"微风系数", "##breeze").c_str(), &breezeScale_, 0.0f, 80000.0f, "%.0f");
    ImGui::SliderFloat(TI(u8"声浪系数", "##airwave").c_str(), &airwaveScale_, 0.0f, 30000.0f, "%.0f");

    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), _(u8"碰撞"));
    ImGui::Checkbox(TI(u8"像素碰撞(反弹图像边界)", "##pcoll").c_str(), &pixelCollision_);

    ImGui::Separator();
    if (g_particleSystem) {
        const SystemStats& stats = g_particleSystem->getStats();
        ImGui::Text(_(u8"活跃粒子: %d / %d"), stats.activeParticles, stats.maxParticles);
        ImGui::Text(_(u8"发射累积: %d"), stats.emitAccumulator);
    }

    // 自动持久化: 用户修改任何参数时, 自动保存到当前媒体的.fcc.json
    // (无需手动绑定按钮 — 设置随媒体自动加载/保存)
    {
        extern OverlayState g_overlay;
        const std::string& curPath = g_overlay.currentImage;
        if (!curPath.empty()) {
            auto newSettings = getSettings();
            auto it = g_overlay.imageParticles.find(curPath);
            bool hasExistingSettings = (it != g_overlay.imageParticles.end() && !it->second.empty());
            // 保存条件: 有活跃粒子/有预设/已有保存记录
            bool shouldSave = active_ || currentPreset_ >= 0 || hasExistingSettings;
            if (shouldSave) {
                // 确保有vector且currentSlot_有效
                auto& vec = g_overlay.imageParticles[curPath];
                if (vec.empty()) vec.push_back(newSettings);
                if (currentSlot_ < 0 || currentSlot_ >= (int)vec.size()) currentSlot_ = 0;
                bool changed = memcmp(&vec[currentSlot_], &newSettings, sizeof(particles::ParticleSettings)) != 0;
                if (changed) {
                    vec[currentSlot_] = newSettings;
                    g_overlay.save(curPath);
                }
            }
        }
    }

    ImGui::PopItemWidth();

    // 在End()之前获取面板实际渲染矩形（供 updateWindowHitRegion 使用）
    ImVec2 finalPos = ImGui::GetWindowPos();
    ImVec2 finalSize = ImGui::GetWindowSize();
    panelLeft_ = finalPos.x;
    panelTop_ = finalPos.y;
    panelRight_ = finalPos.x + finalSize.x;
    panelBottom_ = finalPos.y + finalSize.y;
    panelRectValid_ = true;

    ImGui::End();
}

bool initParticleUI(int screenW, int screenH) {
    if (g_particleUI) return true;
    g_particleUI = new ParticleUI();
    if (!g_particleUI->init(screenW, screenH)) {
        delete g_particleUI; g_particleUI = nullptr;
        return false;
    }
    // Load custom presets from config
    if (!g_config.particleCustomPresets.empty()) {
        try {
            auto root = nlohmann::json::parse(g_config.particleCustomPresets);
            if (root.is_array()) {
                std::vector<CustomPreset> presets;
                for (const auto& p : root) {
                    CustomPreset cp;
                    cp.name = p.value("name", _(u8"未命名"));
                    cp.settings.active = p.value("active", false);
                    cp.settings.preset = (int)PresetEffect::CustomPresetBase + (int)presets.size();
                    cp.settings.particleCount = p.value("count", 80);
                    cp.settings.windStrength = p.value("windStrength", 0.5f);
                    cp.settings.windDirection = p.value("windDirection", 3.0f);
                    cp.settings.turbulence = p.value("turbulence", 1.0f);
                    cp.settings.scope = p.value("scope", 1);
                    cp.settings.selectedType = p.value("selectedType", 0);
                    cp.settings.paramTexIdx = p.value("paramTexIdx", 0);
                    cp.settings.paramMeshIdx = p.value("paramMeshIdx", 0);
                    cp.settings.paramGravity = p.value("paramGravity", 9.8f);
                    cp.settings.paramDrag = p.value("paramDrag", 0.5f);
                    cp.settings.paramWindFactor = p.value("paramWindFactor", 2.0f);
                    cp.settings.paramSize = p.value("paramSize", 20.0f);
                    cp.settings.paramLife = p.value("paramLife", 10.0f);
                    cp.settings.paramEmitRate = p.value("paramEmitRate", 50.0f);
                    cp.settings.paramSpeed = p.value("paramSpeed", 1.0f);
                    cp.settings.paramHue = p.value("paramHue", 90.0f);
                    cp.settings.paramLightness = p.value("paramLightness", 0.5f);
                    cp.settings.paramSaturation = p.value("paramSaturation", 1.0f);
                    cp.settings.paramBounce = p.value("paramBounce", 0.3f);
                    cp.settings.paramMass = p.value("paramMass", 1.0f);
                    cp.settings.pixelCollision = p.value("pixelCollision", false);
                    cp.settings.breezeScale = p.value("breezeScale", 0.0f);
                    cp.settings.airwaveScale = p.value("airwaveScale", 0.0f);
                    cp.settings.emitPositionMode = p.value("emitPositionMode", 0);
                    cp.settings.emitPosX = p.value("emitPosX", 0.5f);
                    cp.settings.emitPosY = p.value("emitPosY", 0.5f);
                    presets.push_back(cp);
                }
                g_particleUI->setCustomPresets(presets);
            }
        } catch (...) {}
    }
    return true;
}

ParticleSettings ParticleUI::getSettings() const {
    ParticleSettings s;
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
    s.paramGravity = paramGravity_;
    s.paramDrag = paramDrag_;
    s.paramWindFactor = paramWindFactor_;
    s.paramSize = paramSize_;
    s.paramLife = paramLife_;
    s.paramEmitRate = paramEmitRate_;
    s.paramSpeed = paramSpeed_;
    s.paramHue = paramHue_;
    s.paramLightness = paramLightness_;
    s.paramSaturation = paramSaturation_;
    s.paramBounce = paramBounce_;
    s.paramMass = paramMass_;
    s.pixelCollision = pixelCollision_;
    s.breezeScale = breezeScale_;
    s.airwaveScale = airwaveScale_;
    s.emitPositionMode = emitPositionMode_;
    s.emitPosX = emitPosX_;
    s.emitPosY = emitPosY_;
    return s;
}

void ParticleUI::setMembersFromSettings(const ParticleSettings& s) {
    particleCount_ = s.particleCount;
    windStrength_ = s.windStrength;
    windDirection_ = s.windDirection;
    turbulence_ = s.turbulence;
    scope_ = (Scope)s.scope;
    selectedType_ = s.selectedType;
    paramTexIdx_ = s.paramTexIdx;
    paramMeshIdx_ = s.paramMeshIdx;
    paramGravity_ = s.paramGravity;
    paramDrag_ = s.paramDrag;
    paramWindFactor_ = s.paramWindFactor;
    paramSize_ = s.paramSize;
    paramLife_ = s.paramLife;
    paramEmitRate_ = s.paramEmitRate;
    paramSpeed_ = s.paramSpeed;
    paramHue_ = s.paramHue;
    paramLightness_ = s.paramLightness;
    paramSaturation_ = s.paramSaturation;
    paramBounce_ = s.paramBounce;
    paramMass_ = s.paramMass;
    pixelCollision_ = s.pixelCollision;
    breezeScale_ = s.breezeScale;
    airwaveScale_ = s.airwaveScale;
    emitPositionMode_ = s.emitPositionMode;
    emitPosX_ = s.emitPosX;
    emitPosY_ = s.emitPosY;
}

void ParticleUI::createCustomEmitter(const ParticleSettings& s, std::vector<int>& outIds) {
    if (!g_particleSystem) return;
    // 按需生成贴图
    if (g_particleTextures) {
        switch ((ParticleType)s.selectedType) {
            case ParticleType::Leaf:      g_particleTextures->ensureSlots(TEX_LEAF_BASE, TEX_LEAF_COUNT); break;
            case ParticleType::Petal:     g_particleTextures->ensureSlots(TEX_PETAL_BASE, TEX_PETAL_COUNT); break;
            case ParticleType::Dandelion: g_particleTextures->ensureSlots(TEX_DAND_BASE, 10); break;
            case ParticleType::Paper:     g_particleTextures->ensureSlots(TEX_PAPER_BASE, 10); break;
            case ParticleType::Spark:     g_particleTextures->ensureSlots(TEX_SPARK_BASE, 10); break;
            case ParticleType::Firefly:   g_particleTextures->ensureSlots(TEX_FLY_BASE, 10); break;
            case ParticleType::Snow:      g_particleTextures->ensureSlots(TEX_SNOW_BASE, 10); break;
            case ParticleType::Rain:      g_particleTextures->ensureSlots(TEX_RAIN_BASE, 10); break;
            case ParticleType::Hail:      g_particleTextures->ensureSlots(TEX_HAIL_BASE, 10); break;
            case ParticleType::Lightning: g_particleTextures->ensureSlots(TEX_LIGHT_BASE, 10); break;
            case ParticleType::Fire:      g_particleTextures->ensureSlots(TEX_FIRE_BASE, 10); break;
            case ParticleType::Steam:     g_particleTextures->ensureSlots(TEX_STEAM_BASE, 10); break;
            case ParticleType::Smoke:     g_particleTextures->ensureSlots(TEX_SMOKE_BASE, 10); break;
            case ParticleType::Firework:  g_particleTextures->ensureSlots(TEX_FW_BASE, 10); break;
            default: break;
        }
    }
    EmitterConfig e;
    e.type = (ParticleType)s.selectedType;
    e.shape = EmitterShape::Box;
    // F3: 发射器位置基于 emitPositionMode 设置
    // 0=全图(中心+大区域), 1=顶部, 2=底部, 3=逆风侧, 4=固定位置
    float sw = scopeW_, sh = scopeH_;
    float ox = scopeOffX_, oy = scopeOffY_;
    switch (s.emitPositionMode) {
        case 0: // 全图
            e.posX = ox; e.posY = oy; e.posZ = 0;
            e.sizeX = sw * 0.8f; e.sizeY = sh * 0.8f; e.sizeZ = 200;
            break;
        case 1: // 顶部: 从图片区域上方发射, 自然下落进入
            e.posX = ox; e.posY = oy + sh * 0.5f + sh * 0.15f; e.posZ = 0;
            e.sizeX = sw; e.sizeY = sh * 0.15f; e.sizeZ = 200;
            break;
        case 2: // 底部: 从图片区域下方发射, 自然上升进入
            e.posX = ox; e.posY = oy - sh * 0.5f - sh * 0.15f; e.posZ = 0;
            e.sizeX = sw; e.sizeY = sh * 0.15f; e.sizeZ = 200;
            break;
        case 3: { // 逆风侧: 从图片区域外、风来源方向发射, 自然飘入
            float windAngleDeg = (windDirection_ < 0.5f) ? 0.0f : (3.0f - windDirection_) * 30.0f;
            float windRad = windAngleDeg * 3.14159265f / 180.0f;
            float wdx = cosf(windRad), wdy = sinf(windRad);
            // 偏移到图片区域外 (0.5 = 半边界 + 0.15 = margin)
            e.posX = ox - wdx * (sw * 0.5f + sw * 0.15f);
            e.posY = oy - wdy * (sh * 0.5f + sh * 0.15f);
            e.posZ = 0;
            e.sizeX = sw * 0.2f; e.sizeY = sh * 0.8f; e.sizeZ = 200;
            break;
        }
        case 4: { // 固定位置: emitPosX/Y 是 0.0~1.0 归一化坐标
            e.posX = ox + (s.emitPosX - 0.5f) * sw;
            e.posY = oy + (0.5f - s.emitPosY) * sh; // Y翻转: UI Y向下, 世界Y向上
            e.posZ = 0;
            e.sizeX = sw * 0.1f; e.sizeY = sh * 0.1f; e.sizeZ = 100;
            break;
        }
        default:
            e.posX = ox; e.posY = oy; e.posZ = 0;
            e.sizeX = sw * 0.8f; e.sizeY = sh * 0.2f; e.sizeZ = 200;
            break;
    }
    e.emitRate = std::max(s.paramEmitRate, 1.0f);
    e.maxParticles = std::max(s.particleCount, 1);
    // 方向: Fire(10)/Steam(11)/Smoke(12)向上, Firework(13)球形扩散, 其余向下
    if (s.selectedType == 13) {
        // 烟花: 向上发射 + 180度全方向扩散 = 球形爆炸效果
        e.dirX = 0; e.dirY = 1; e.dirZ = 0;
        e.coneAngle = 180.0f;
    } else {
        e.dirY = (s.selectedType >= 10 && s.selectedType <= 12) ? 1.0f : -1.0f;
    }
    e.colorHue = s.paramHue;
    e.colorLightness = s.paramLightness;
    e.colorSaturation = s.paramSaturation;
    e.textureIndex = (s.paramTexIdx == 0) ? -1 : s.paramTexIdx - 1;
    // 自定义参数永远应用 (不再有useCustomParams开关)
    e.gravityOverride = s.paramGravity;
    e.windFactorOverride = s.paramWindFactor;
    e.sizeOverride = s.paramSize;
    e.lifeOverride = s.paramLife;
    e.massOverride = s.paramMass;
    if (s.paramMeshIdx == 0) e.shape = EmitterShape::Box;
    else if (s.paramMeshIdx == 1) e.shape = EmitterShape::Sphere;
    else if (s.paramMeshIdx == 2) e.shape = EmitterShape::Disk;
    else if (s.paramMeshIdx == 3) e.shape = EmitterShape::Cone;
    outIds.push_back(g_particleSystem->addEmitter(e));
}

void ParticleUI::applySettings(const ParticleSettings& s) {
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
    } else if (s.preset >= 0) {
        currentPreset_ = s.preset;
        clearEmitters();
        setupEnvironment();
        createEmittersForPreset(emitterIds_);
        active_ = s.active;
        pendingKillAll_ = true;
        syncCurrentSlotEmitters();
    } else if (s.active) {
        // 无预设但active=true: 单粒子类型模式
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

void ParticleUI::applySettingsList(const std::vector<ParticleSettings>& list) {
    if (list.empty()) {
        clearAllSlotEmitters();
        lastAppliedSettings_.clear();
        setActive(false);
        return;
    }

    // 保存设置列表, 用于screenSize变化时重新应用
    lastAppliedSettings_ = list;

    // 清除所有旧slot的emitter
    clearAllSlotEmitters();
    pendingKillAll_ = true;

    // 设置环境 (使用第一个slot的参数, 环境参数对所有slot共享)
    setMembersFromSettings(list[0]);
    setupEnvironment();

    // 诊断日志: 打印每个slot的预设和关键参数 (前5次调用)
    static int s_applyListCount = 0;
    s_applyListCount++;
    if (s_applyListCount <= 5) {
        for (size_t si = 0; si < list.size() && si < 3; si++) {
            dbgPrint("[applySettingsList] slot %zu: preset=%d active=%d type=%d "
                     "size=%.1f emitRate=%.1f hue=%.1f grav=%.1f count=%d\n",
                     si, list[si].preset, list[si].active, list[si].selectedType,
                     list[si].paramSize, list[si].paramEmitRate, list[si].paramHue,
                     list[si].paramGravity, list[si].particleCount);
        }
    }

    // 为每个active slot创建emitter
    slotEmitterGroups_.resize(list.size());
    for (int si = 0; si < (int)list.size(); si++) {
        slotEmitterGroups_[si].clear();
        if (!list[si].active) continue;

        // 临时设置成员变量以复用createEmittersForPreset/createCustomEmitter
        setMembersFromSettings(list[si]);

        if (list[si].preset >= (int)PresetEffect::CustomPresetBase) {
            // 自定义预设: 使用实际保存的设置(非模板), 用户可能已修改过参数
            currentPreset_ = list[si].preset;
            createCustomEmitter(list[si], slotEmitterGroups_[si]);
        } else if (list[si].preset >= 0) {
            currentPreset_ = list[si].preset;
            createEmittersForPreset(slotEmitterGroups_[si]);
        } else {
            currentPreset_ = -1;
            createCustomEmitter(list[si], slotEmitterGroups_[si]);
        }
    }

    // 恢复第一个slot的成员变量 (面板显示slot 0)
    currentSlot_ = 0;
    setMembersFromSettings(list[0]);
    if (!list.empty()) {
        currentPreset_ = (list[0].preset >= 0) ? list[0].preset : -1;
    }
    active_ = list[0].active;
    if (currentSlot_ < (int)slotEmitterGroups_.size())
        emitterIds_ = slotEmitterGroups_[currentSlot_];
}

void shutdownParticleUI() {
    if (g_particleUI) {
        g_particleUI->shutdown();
        delete g_particleUI; g_particleUI = nullptr;
    }
}

void ParticleUI::setCollisionBackground(const uint8_t* data, int w, int h, bool bgra) {
    if (!data || w <= 0 || h <= 0) return;
    // 直接存储原始数据(不做CPU端BGRA→RGBA转换)
    // GPU上传时使用GL_BGRA直接上传, 驱动层零成本处理格式转换
    size_t sz = (size_t)w * h * 4;
    pendingCollisionBg_.resize(sz);
    memcpy(pendingCollisionBg_.data(), data, sz);
    pendingCollisionBgW_ = w;
    pendingCollisionBgH_ = h;
    pendingCollisionBgIsBGRA_ = bgra;
    hasPendingCollisionBg_ = true;
}

bool ParticleUI::renderToPixels(unsigned char* pixelBuffer, int w, int h, float dt) {
    if (!g_particleSystem || !pixelBuffer) return false;

    // 即使active_=false, 如有pendingKillAll仍需执行(GPU清零)
    if (!active_ && !pendingKillAll_) return false;

    // 无粒子时跳过渲染+PBO回读(帧率优化: 0粒子时不应有8MB GPU→CPU传输)
    // pendingKillAll_需要在GL context内执行, 所以不能直接return
    if (pendingKillAll_) {
        // 执行killAll然后检查是否有粒子
        if (g_particleSystem) g_particleSystem->killAllParticles();
        pendingKillAll_ = false;
    }
    if (!active_ || !g_particleSystem) return false;

    // 注意: 不能在此处检查 stats.activeParticles/emitAccumulator 来决定是否跳过渲染!
    // 因为 emitAccumulator 只在 update()→uploadEmitterData() 中更新,
    // 而 update() 在后面的 updateAndRender() 中调用。
    // 首帧 active=0,emit=0 → 如果提前return → update() 永远不执行 → emit永远=0 → 死锁!
    // 解决: 让 update() 先执行, 在渲染后检查是否有粒子输出。

#ifdef FCC_USE_DX11
    // DX11模式: 使用独立GL上下文的FBO
    #ifndef GL_FRAMEBUFFER
    #define GL_FRAMEBUFFER          0x8D40
    #endif
    #ifndef GL_COLOR_ATTACHMENT0
    #define GL_COLOR_ATTACHMENT0    0x8CE0
    #endif
    #ifndef GL_FRAMEBUFFER_COMPLETE
    #define GL_FRAMEBUFFER_COMPLETE 0x8CD5
    #endif
    typedef void (*GLGenFramebuffersProc)(int, unsigned int*);
    typedef void (*GLDeleteFramebuffersProc)(int, const unsigned int*);
    typedef void (*GLBindFramebufferProc)(unsigned int, unsigned int);
    typedef void (*GLFramebufferTexture2DProc)(unsigned int, unsigned int, unsigned int, unsigned int, int);
    static GLGenFramebuffersProc pGenFBO = (GLGenFramebuffersProc)glfwGetProcAddress("glGenFramebuffers");
    static GLDeleteFramebuffersProc pDelFBO = (GLDeleteFramebuffersProc)glfwGetProcAddress("glDeleteFramebuffers");
    static GLBindFramebufferProc pBindFBO = (GLBindFramebufferProc)glfwGetProcAddress("glBindFramebuffer");
    static GLFramebufferTexture2DProc pFBOTexture = (GLFramebufferTexture2DProc)glfwGetProcAddress("glFramebufferTexture2D");
    if (!pGenFBO || !pBindFBO || !pFBOTexture) return false;

    static unsigned int s_fbo = 0, s_fboTex = 0;
    static int s_fboW = 0, s_fboH = 0;

    // 尺寸变化时重建FBO
    if (s_fboW != w || s_fboH != h) {
        if (s_fboTex) { glDeleteTextures(1, &s_fboTex); s_fboTex = 0; }
        if (s_fbo && pDelFBO) { pDelFBO(1, &s_fbo); s_fbo = 0; }
    }
    if (!s_fbo) {
        pGenFBO(1, &s_fbo);
        glGenTextures(1, &s_fboTex);
        glBindTexture(GL_TEXTURE_2D, s_fboTex);
        glTexImage2D(GL_TEXTURE_2D, 0, 0x8058, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr); // GL_RGBA8
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        pBindFBO(GL_FRAMEBUFFER, s_fbo);
        pFBOTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_fboTex, 0);
        pBindFBO(GL_FRAMEBUFFER, 0);
        s_fboW = w; s_fboH = h;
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

    // screenSize变化时(如init时3840→renderToPixels时1920), 发射器位置需重新计算
    // 否则发射器在世界坐标y=1080(3840坐标系) → FBO只有1080高 → 渲染到屏幕外
    if (screenSizeChanged) {
        rebuildAllEmitters();
    }

    // 延迟上传碰撞背景数据 (在GL上下文中执行)
    if (hasPendingCollisionBg_ && g_collisionSystem) {
        g_collisionSystem->uploadBackground(pendingCollisionBg_.data(),
                                             pendingCollisionBgW_,
                                             pendingCollisionBgH_,
                                             pendingCollisionBgIsBGRA_);
        hasPendingCollisionBg_ = false;
    }

    setCollisionFBO(s_fbo, w, h);
    updateAndRender(dt);

    // 渲染后优化: 如果确实没有活跃粒子且没有emitter, 跳过PBO回读
    // 注意: 不能仅凭activeParticles==0就跳过 — 新创建的emitter可能尚未发射出粒子
    // (首帧emitAccumulator=0, activeParticles=0, 但下一帧就会开始发射)
    // 检查emitterCount: 有emitter时必须继续回读(否则首次跳过后永远不回读=死锁)
    {
        const auto& stats = g_particleSystem->getStats();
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
    #define GL_STREAM_READ       0x88E5
    #endif
    #ifndef GL_READ_ONLY_ARB
    #define GL_READ_ONLY_ARB     0x88BA
    #endif

    // glMapBufferRange需要正确的64位签名: offset=GLintptr, length=GLsizeiptr (64-bit on x64)
    typedef void* (*PFN_MAPBUFFER_PBO)(unsigned int, unsigned int);
    typedef bool  (*PFN_UNMAPBUFFER_PBO)(unsigned int);
    typedef void* (*PFN_MAPBUFFERRANGE_PBO)(unsigned int, long long, long long, unsigned int);
    static PFN_MAPBUFFER_PBO   pMapBuf = (PFN_MAPBUFFER_PBO)glfwGetProcAddress("glMapBuffer");
    static PFN_UNMAPBUFFER_PBO pUnmapBuf = (PFN_UNMAPBUFFER_PBO)glfwGetProcAddress("glUnmapBuffer");
    static PFN_MAPBUFFERRANGE_PBO pMapRange = (PFN_MAPBUFFERRANGE_PBO)glfwGetProcAddress("glMapBufferRange");
    #ifndef GL_MAP_READ_BIT
    #define GL_MAP_READ_BIT              0x0001
    #define GL_MAP_UNSYNCHRONIZED_BIT    0x0020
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
        static int s_pboReady = 0;     // 已发起readback的帧数
        static long long s_pboSize = 0;   // PBO当前分配大小

        // 尺寸变化时重建PBO
        if (s_pboSize != (long long)frameSize) {
            for (int i = 0; i < 2; i++) {
                if (s_pbo[i]) { glDeleteBuffers(1, &s_pbo[i]); s_pbo[i] = 0; }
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
        glReadPixels(0, 0, w, h, 0x1908, GL_UNSIGNED_BYTE, nullptr); // GL_RGBA, nullptr=写入PBO

        if (s_pboReady > 0) {
            // 2. 读取上一帧的PBO (GPU已有1+帧时间完成写入)
            int prev = 1 - s_pboIdx;
            glBindBuffer(GL_PIXEL_PACK_BUFFER, s_pbo[prev]);
            void* ptr = pMapRange(GL_PIXEL_PACK_BUFFER, 0, (long long)frameSize,
                                  GL_MAP_READ_BIT);
            if (ptr) {
                memcpy(pixelBuffer, ptr, frameSize);
                pUnmapBuf(GL_PIXEL_PACK_BUFFER);
            } else {
                memset(pixelBuffer, 0, frameSize);
            }
        } else {
            // 首帧: 无历史数据, 输出透明帧
            memset(pixelBuffer, 0, frameSize);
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
                if (s_pbo[i]) { glDeleteBuffers(1, &s_pbo[i]); s_pbo[i] = 0; }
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
            void* ptr = pMapBuf(GL_PIXEL_PACK_BUFFER, GL_READ_ONLY_ARB);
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

    // 轻量诊断: 每120帧采样几个像素检查渲染输出
    static int s_diagFrame = 0;
    s_diagFrame++;
    if (s_diagFrame % 120 == 0) {
        const SystemStats& stats = g_particleSystem->getStats();
        int nonZero = 0, maxR = 0, maxG = 0, maxB = 0, maxA = 0;
        int sampled = 0;
        for (int y = 0; y < h; y += 16) {
            for (int x = 0; x < w; x += 16) {
                int i = (y * w + x) * 4;
                sampled++;
                if (pixelBuffer[i+3] > 0 || pixelBuffer[i] > 0 ||
                    pixelBuffer[i+1] > 0 || pixelBuffer[i+2] > 0) {
                    nonZero++;
                    if (pixelBuffer[i] > maxR) maxR = pixelBuffer[i];
                    if (pixelBuffer[i+1] > maxG) maxG = pixelBuffer[i+1];
                    if (pixelBuffer[i+2] > maxB) maxB = pixelBuffer[i+2];
                    if (pixelBuffer[i+3] > maxA) maxA = pixelBuffer[i+3];
                }
            }
        }
        dbgPrint("[particle_diag] frame=%d active=%d/%d emit=%d dt=%.4f nonZero=%d/%d maxRGBA=(%d,%d,%d,%d)\n",
                 s_diagFrame, stats.activeParticles, stats.maxParticles,
                 stats.emitAccumulator, dt, nonZero, sampled, maxR, maxG, maxB, maxA);
        // 读取第一个存活粒子的类型和颜色 (诊断用)
        float pdata[20];
        int pidx = g_particleSystem->readFirstAliveParticle(pdata, 500);
        if (pidx >= 0) {
            int ptype = (int)pdata[16];
            float ptexIdx = pdata[17];
            float phue = pdata[18];
            float plit = pdata[19];
            dbgPrint("[particle_diag] firstAlive[%d]: type=%d texIdx=%.0f hue=%.1f lit=%.3f pos=(%.1f,%.1f)\n",
                     pidx, ptype, ptexIdx, phue, plit, pdata[0], pdata[1]);
        }
    }

    return true;
#else
    // OpenGL模式: 使用标准FBO
    if (!ensureFBO(w, h)) return false;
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
bool ParticleUI::renderSingleParticleToPixels(unsigned char* pixelBuffer, int w, int h,
                                               int type, int texIdx, float hue, float lit, float size) {
    if (!g_particleSystem || !pixelBuffer) return false;
    if (!g_particleTextures) return false;

    // === 确保该类型的贴图已生成并上传GPU ===
    switch (type) {
        case 0:  g_particleTextures->ensureSlots(TEX_LEAF_BASE, TEX_LEAF_COUNT); break;
        case 1:  g_particleTextures->ensureSlots(TEX_PETAL_BASE, TEX_PETAL_COUNT); break;
        case 2:  g_particleTextures->ensureSlots(TEX_DAND_BASE, 10); break;
        case 3:  g_particleTextures->ensureSlots(TEX_PAPER_BASE, 10); break;
        case 4:  g_particleTextures->ensureSlots(TEX_SPARK_BASE, 10); break;
        case 5:  g_particleTextures->ensureSlots(TEX_FLY_BASE, 10); break;
        case 6:  g_particleTextures->ensureSlots(TEX_SNOW_BASE, 10); break;
        case 7:  g_particleTextures->ensureSlots(TEX_RAIN_BASE, 10); break;
        case 8:  g_particleTextures->ensureSlots(TEX_HAIL_BASE, 10); break;
        case 9:  g_particleTextures->ensureSlots(TEX_LIGHT_BASE, 10); break;
        case 10: g_particleTextures->ensureSlots(TEX_FIRE_BASE, 10); break;
        case 11: g_particleTextures->ensureSlots(TEX_STEAM_BASE, 10); break;
        case 12: g_particleTextures->ensureSlots(TEX_SMOKE_BASE, 10); break;
        case 13: g_particleTextures->ensureSlots(TEX_FW_BASE, 10); break;
    }
    g_particleTextures->flushPendingUploads();

#ifdef FCC_USE_DX11
    // === FBO创建/复用 ===
    #ifndef GL_FRAMEBUFFER
    #define GL_FRAMEBUFFER          0x8D40
    #endif
    #ifndef GL_COLOR_ATTACHMENT0
    #define GL_COLOR_ATTACHMENT0    0x8CE0
    #endif
    #ifndef GL_FRAMEBUFFER_COMPLETE
    #define GL_FRAMEBUFFER_COMPLETE 0x8CD5
    #endif
    typedef void (*GLGenFramebuffersProc)(int, unsigned int*);
    typedef void (*GLDeleteFramebuffersProc)(int, const unsigned int*);
    typedef void (*GLBindFramebufferProc)(unsigned int, unsigned int);
    typedef void (*GLFramebufferTexture2DProc)(unsigned int, unsigned int, unsigned int, unsigned int, int);
    static GLGenFramebuffersProc pGenFBO = (GLGenFramebuffersProc)glfwGetProcAddress("glGenFramebuffers");
    static GLDeleteFramebuffersProc pDelFBO = (GLDeleteFramebuffersProc)glfwGetProcAddress("glDeleteFramebuffers");
    static GLBindFramebufferProc pBindFBO = (GLBindFramebufferProc)glfwGetProcAddress("glBindFramebuffer");
    static GLFramebufferTexture2DProc pFBOTexture = (GLFramebufferTexture2DProc)glfwGetProcAddress("glFramebufferTexture2D");
    if (!pGenFBO || !pBindFBO || !pFBOTexture) return false;

    static unsigned int s_fbo = 0, s_fboTex = 0;
    static int s_fboW = 0, s_fboH = 0;

    if (s_fboW != w || s_fboH != h) {
        if (s_fboTex) { glDeleteTextures(1, &s_fboTex); s_fboTex = 0; }
        if (s_fbo && pDelFBO) { pDelFBO(1, &s_fbo); s_fbo = 0; }
    }
    if (!s_fbo) {
        pGenFBO(1, &s_fbo);
        glGenTextures(1, &s_fboTex);
        glBindTexture(GL_TEXTURE_2D, s_fboTex);
        glTexImage2D(GL_TEXTURE_2D, 0, 0x8058, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        pBindFBO(GL_FRAMEBUFFER, s_fbo);
        pFBOTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_fboTex, 0);
        pBindFBO(GL_FRAMEBUFFER, 0);
        s_fboW = w; s_fboH = h;
    }

    // === 渲染 ===
    pBindFBO(GL_FRAMEBUFFER, s_fbo);
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);

    g_particleSystem->setScreenSize(w, h);
    screenW_ = w;
    screenH_ = h;

    // 注入单个粒子到SSBO (清零+写1个粒子)
    g_particleSystem->injectSingleParticle(type, texIdx, hue, lit, size);

    // 仅渲染不更新物理 (injectSingleParticle直接写SSBO, 无需memory barrier)
    g_particleSystem->renderOnly(g_particleTextures->getTextureHandle());

    // 同步读取像素 (test模式不在乎性能)
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, 0x1908, GL_UNSIGNED_BYTE, pixelBuffer); // GL_RGBA

    pBindFBO(GL_FRAMEBUFFER, 0);
    return true;
#else
    // OpenGL模式: 使用标准FBO
    if (!ensureFBO(w, h)) return false;
    myGlBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    g_particleSystem->setScreenSize(w, h);
    screenW_ = w; screenH_ = h;
    g_particleSystem->injectSingleParticle(type, texIdx, hue, lit, size);
    g_particleSystem->renderOnly(g_particleTextures->getTextureHandle());
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, 0x80E1, GL_UNSIGNED_BYTE, pixelBuffer); // GL_BGRA
    myGlBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
#endif
}

} // namespace particles
