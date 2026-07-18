// ============================================================================
// particle_demo.cpp — 粒子系统演示场景实现
// ============================================================================
#include "particle_demo.h"
#include "particle_collision.h"
#include "particle_mesh.h"

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>

#include "imgui.h"
#include <cmath>
#include <cstdio>

#ifdef _WIN32
#include <windows.h>
#endif

namespace particles {

ParticleDemo* g_particleDemo = nullptr;

ParticleDemo::~ParticleDemo() { shutdown(); }

bool ParticleDemo::init(int screenW, int screenH) {
    screenW_ = screenW;
    screenH_ = screenH;
    if (!initParticleTextures()) {
        fprintf(stderr, "[particle_demo] Failed to init textures\n");
        return false;
    }
    if (!initParticleSystem(20000)) {
        fprintf(stderr, "[particle_demo] Failed to init particle system\n");
        return false;
    }
    if (!initCollisionSystem(screenW, screenH)) {
        fprintf(stderr, "[particle_demo] Failed to init collision system (non-fatal)\n");
    }
    if (!initParticleMeshes()) {
        fprintf(stderr, "[particle_demo] Failed to init meshes (non-fatal)\n");
    }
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

void ParticleDemo::shutdown() {
    clearEmitters();
    shutdownParticleMeshes();
    shutdownCollisionSystem();
    shutdownParticleSystem();
    shutdownParticleTextures();
}

void ParticleDemo::clearEmitters() {
    if (g_particleSystem) {
        for (int id : emitterIds_)
            g_particleSystem->removeEmitter(id);
    }
    emitterIds_.clear();
}

void ParticleDemo::applyPreset() {
    clearEmitters();
    if (!g_particleSystem) return;

    Environment& env = g_particleSystem->getEnvironment();
    env.groundY = -screenH_ * 0.5f;
    env.boundMinX = -screenW_ * 0.5f - 100;
    env.boundMaxX = screenW_ * 0.5f + 100;
    env.boundMinY = -screenH_ * 0.5f - 100;
    env.boundMaxY = screenH_ * 0.5f + 100;
    env.boundMinZ = -500;
    env.boundMaxZ = 500;
    env.windTurbulence = turbulence_;
    env.windScale = 0.1f;
    env.windTimeScale = 0.3f;

    float windRad = windDirection_ * 3.14159265f / 180.0f;
    env.windBaseX = cosf(windRad) * windStrength_;
    env.windBaseY = sinf(windRad) * windStrength_ * 0.3f;
    env.windBaseZ = sinf(windRad) * windStrength_ * 0.5f;

    float sw = (float)screenW_, sh = (float)screenH_;

    switch (currentPreset_) {
    case PresetEffect::AutumnLeaves: {
        EmitterConfig e;
        e.type = ParticleType::Leaf; e.shape = EmitterShape::Box;
        e.posX = 0; e.posY = sh * 0.5f; e.posZ = 0;
        e.sizeX = sw; e.sizeY = 50; e.sizeZ = 200;
        e.emitRate = particleCount_ / 10.0f;
        e.maxParticles = particleCount_;
        e.dirY = -1.0f; e.colorHue = 30.0f;
        e.colorSaturation = 0.8f; e.colorLightness = 0.4f;
        emitterIds_.push_back(g_particleSystem->addEmitter(e));
        break;
    }
    case PresetEffect::CherryBlossom: {
        EmitterConfig e;
        e.type = ParticleType::Petal; e.shape = EmitterShape::Box;
        e.posX = 0; e.posY = sh * 0.4f; e.posZ = 0;
        e.sizeX = sw; e.sizeY = 100; e.sizeZ = 200;
        e.emitRate = particleCount_ / 8.0f;
        e.maxParticles = particleCount_;
        e.dirY = -1.0f; e.colorHue = 340.0f;
        e.colorSaturation = 0.7f; e.colorLightness = 0.7f;
        emitterIds_.push_back(g_particleSystem->addEmitter(e));
        break;
    }
    case PresetEffect::Snowfall: {
        EmitterConfig e;
        e.type = ParticleType::Snow; e.shape = EmitterShape::Box;
        e.posX = 0; e.posY = sh * 0.5f; e.posZ = 0;
        e.sizeX = sw + 200; e.sizeY = 50; e.sizeZ = 300;
        e.emitRate = particleCount_ / 5.0f;
        e.maxParticles = particleCount_; e.dirY = -1.0f;
        emitterIds_.push_back(g_particleSystem->addEmitter(e));
        break;
    }
    case PresetEffect::Rainstorm: {
        EmitterConfig e;
        e.type = ParticleType::Rain; e.shape = EmitterShape::Box;
        e.posX = 0; e.posY = sh * 0.5f; e.posZ = 0;
        e.sizeX = sw + 400; e.sizeY = 50; e.sizeZ = 300;
        e.emitRate = particleCount_ * 2.0f;
        e.maxParticles = particleCount_ * 3;
        e.dirY = -1.0f; e.windFactorOverride = 0.3f;
        emitterIds_.push_back(g_particleSystem->addEmitter(e));
        break;
    }
    case PresetEffect::Campfire: {
        EmitterConfig fire; fire.type = ParticleType::Fire;
        fire.shape = EmitterShape::Disk;
        fire.posX = 0; fire.posY = -sh * 0.2f; fire.posZ = 0;
        fire.sizeX = 60; fire.sizeY = 60; fire.sizeZ = 60;
        fire.emitRate = 200; fire.maxParticles = 1000;
        fire.dirY = 1.0f; fire.sizeOverride = 25;
        emitterIds_.push_back(g_particleSystem->addEmitter(fire));

        EmitterConfig spark; spark.type = ParticleType::Spark;
        spark.shape = EmitterShape::Disk;
        spark.posX = 0; spark.posY = -sh * 0.15f; spark.posZ = 0;
        spark.sizeX = 30; spark.sizeY = 30; spark.sizeZ = 30;
        spark.emitRate = 30; spark.maxParticles = 300;
        spark.dirY = 1.0f; spark.coneAngle = 30;
        emitterIds_.push_back(g_particleSystem->addEmitter(spark));

        EmitterConfig smoke; smoke.type = ParticleType::Smoke;
        smoke.shape = EmitterShape::Disk;
        smoke.posX = 0; smoke.posY = -sh * 0.1f; smoke.posZ = 0;
        smoke.sizeX = 50; smoke.sizeY = 50; smoke.sizeZ = 50;
        smoke.emitRate = 15; smoke.maxParticles = 200; smoke.dirY = 1.0f;
        emitterIds_.push_back(g_particleSystem->addEmitter(smoke));
        break;
    }
    case PresetEffect::Fireworks: {
        for (int i = 0; i < 3; i++) {
            EmitterConfig e; e.type = ParticleType::Firework;
            e.shape = EmitterShape::Sphere;
            float angle = i * 2.094f;
            e.posX = cosf(angle) * sw * 0.25f;
            e.posY = sinf(angle) * sh * 0.15f + sh * 0.1f;
            e.posZ = 0; e.sizeX = e.sizeY = e.sizeZ = 10;
            e.emitRate = 10; e.maxParticles = particleCount_ / 3;
            e.dirX = 0; e.dirY = 1; e.dirZ = 0; e.coneAngle = 45;
            e.colorHue = i * 120.0f; e.colorSaturation = 1.0f; e.colorLightness = 0.6f;
            emitterIds_.push_back(g_particleSystem->addEmitter(e));
        }
        break;
    }
    case PresetEffect::Fireflies: {
        EmitterConfig e; e.type = ParticleType::Firefly;
        e.shape = EmitterShape::Box;
        e.posX = 0; e.posY = 0; e.posZ = 0;
        e.sizeX = sw * 0.8f; e.sizeY = sh * 0.6f; e.sizeZ = 200;
        e.emitRate = particleCount_ / 30.0f; e.maxParticles = particleCount_;
        e.colorHue = 60.0f; e.colorSaturation = 1.0f; e.colorLightness = 0.7f;
        emitterIds_.push_back(g_particleSystem->addEmitter(e));
        break;
    }
    case PresetEffect::SteamEffect: {
        EmitterConfig e; e.type = ParticleType::Steam;
        e.shape = EmitterShape::Disk;
        e.posX = 0; e.posY = -sh * 0.3f; e.posZ = 0;
        e.sizeX = 80; e.sizeY = 80; e.sizeZ = 80;
        e.emitRate = 50; e.maxParticles = 500; e.dirY = 1.0f;
        emitterIds_.push_back(g_particleSystem->addEmitter(e));
        break;
    }
    case PresetEffect::DandelionField: {
        EmitterConfig e; e.type = ParticleType::Dandelion;
        e.shape = EmitterShape::Box;
        e.posX = 0; e.posY = 0; e.posZ = 0;
        e.sizeX = sw; e.sizeY = sh; e.sizeZ = 200;
        e.emitRate = particleCount_ / 20.0f; e.maxParticles = particleCount_;
        e.colorHue = 60.0f; e.colorSaturation = 0.3f; e.colorLightness = 0.9f;
        emitterIds_.push_back(g_particleSystem->addEmitter(e));
        break;
    }
    default: break;
    }
}

} // namespace particles

// === 以下代码追加到文件末尾 (updateAndRender + renderUI + 全局函数) ===

#include "particle_demo.h"

namespace particles {

void ParticleDemo::setPreset(PresetEffect preset) {
    currentPreset_ = preset;
    applyPreset();
}

void ParticleDemo::updateAndRender(float dt) {
    if (!active_ || !g_particleSystem) return;

    // 像素碰撞: 从FBO捕获背景alpha
    if (pixelCollision_ && g_collisionSystem && collisionFBO_) {
        g_collisionSystem->captureFromFBO(collisionFBO_, collisionFBOW_, collisionFBOH_);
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
    float windRad = windDirection_ * 3.14159265f / 180.0f;
    env.windBaseX = cosf(windRad) * windStrength_;
    env.windBaseY = sinf(windRad) * windStrength_ * 0.3f;
    env.windBaseZ = sinf(windRad) * windStrength_ * 0.5f;
    env.windTurbulence = turbulence_;

    g_particleSystem->update(dt);

    if (g_particleTextures)
        g_particleSystem->render(g_particleTextures->getTextureHandle());
}

void ParticleDemo::renderUI() {
    if (!showUI_) return;

    // 继承物理参数窗口风格: 居中定位
    float initW = 380.0f, initH = 640.0f;
    ImGui::SetNextWindowSize(ImVec2(initW, initH), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(320, 400), ImVec2(600, 1200));
    ImGui::SetNextWindowPos(ImVec2(screenW_ - initW - 20, 80), ImGuiCond_FirstUseEver);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar;
    if (!ImGui::Begin(u8"粒子效果###ParticleUI", &showUI_, flags)) {
        ImGui::End(); return;
    }

    float contentW = ImGui::GetWindowContentRegionMax().x -
                     ImGui::GetWindowContentRegionMin().x;
    ImGui::PushItemWidth(contentW * 0.5f);

    // === 状态 ===
    ImGui::Checkbox(u8"激活", &active_);
    ImGui::SameLine();
    if (ImGui::Button(u8"全部清除", ImVec2(contentW * 0.35f, 0))) {
        clearEmitters(); active_ = false;
    }

    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), u8"预设效果");
    struct { const char* name; PresetEffect p; } presets[] = {
        {u8"秋日落叶", PresetEffect::AutumnLeaves},
        {u8"樱花飞舞", PresetEffect::CherryBlossom},
        {u8"雪景", PresetEffect::Snowfall},
        {u8"暴雨", PresetEffect::Rainstorm},
        {u8"篝火", PresetEffect::Campfire},
        {u8"烟花", PresetEffect::Fireworks},
        {u8"萤火虫", PresetEffect::Fireflies},
        {u8"蒸汽", PresetEffect::SteamEffect},
        {u8"蒲公英", PresetEffect::DandelionField},
    };
    for (auto& pr : presets) {
        if (ImGui::Button(pr.name, ImVec2(-1, 0))) {
            setPreset(pr.p); active_ = true;
        }
    }

    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), u8"单粒子类型测试");
    // 14种粒子类型选择
    const char* typeNames[] = {
        u8"落叶",u8"花瓣",u8"蒲公英",u8"纸片",u8"火星",u8"萤火虫",
        u8"雪花",u8"雨",u8"冰雹",u8"闪电",u8"火焰",u8"蒸汽",u8"烟雾",u8"烟花"
    };
    for (int i = 0; i < 14; i++) {
        if (i > 0 && i % 4 != 0) ImGui::SameLine();
        bool sel = (selectedType_ == i);
        if (sel) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.3f,0.6f,1.0f,1.0f));
        if (ImGui::Button(typeNames[i], ImVec2(contentW*0.22f, 0))) {
            selectedType_ = i;
            clearEmitters();
            EmitterConfig e;
            e.type = (ParticleType)i;
            e.shape = EmitterShape::Box;
            e.posX = 0; e.posY = screenH_*0.4f; e.posZ = 0;
            e.sizeX = screenW_*0.5f; e.sizeY = 80; e.sizeZ = 200;
            e.emitRate = paramEmitRate_;
            e.dirY = (i >= 10 && i <= 12) ? 1.0f : -1.0f;
            e.colorHue = paramHue_;
            e.colorLightness = paramLightness_;
            if (useCustomParams_) {
                e.gravityOverride = paramGravity_;
                e.windFactorOverride = paramWindFactor_;
                e.sizeOverride = paramSize_;
                e.lifeOverride = paramLife_;
            }
            emitterIds_.push_back(g_particleSystem->addEmitter(e));
            active_ = true;
        }
        if (sel) ImGui::PopStyleColor();
    }

    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), u8"环境参数");
    ImGui::SliderFloat(u8"风力", &windStrength_, 0.0f, 5.0f, "%.1f");
    ImGui::SliderFloat(u8"风向(度)", &windDirection_, -180.0f, 180.0f, "%.0f");
    ImGui::SliderFloat(u8"湍流", &turbulence_, 0.0f, 2.0f, "%.2f");
    if (ImGui::SliderInt(u8"最大粒子数", &particleCount_, 100, 20000)) {
        if (currentPreset_ != PresetEffect::None) applyPreset();
    }

    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), u8"粒子参数");
    ImGui::Checkbox(u8"自定义参数(关闭=类型默认)", &useCustomParams_);
    if (useCustomParams_) {
        ImGui::SliderFloat(u8"重力", &paramGravity_, -5.0f, 25.0f, "%.1f");
        ImGui::SliderFloat(u8"阻力", &paramDrag_, 0.0f, 3.0f, "%.2f");
        ImGui::SliderFloat(u8"风感度", &paramWindFactor_, 0.0f, 5.0f, "%.1f");
        ImGui::SliderFloat(u8"大小", &paramSize_, 2.0f, 50.0f, "%.1f");
        ImGui::SliderFloat(u8"寿命(秒)", &paramLife_, 0.3f, 30.0f, "%.1f");
        ImGui::SliderFloat(u8"发射率(/秒)", &paramEmitRate_, 1.0f, 500.0f, "%.0f");
        ImGui::SliderFloat(u8"初速", &paramSpeed_, 0.0f, 10.0f, "%.1f");
        ImGui::SliderFloat(u8"色相", &paramHue_, 0.0f, 360.0f, "%.0f");
        ImGui::SliderFloat(u8"亮度", &paramLightness_, 0.1f, 1.0f, "%.2f");
        ImGui::SliderFloat(u8"反弹", &paramBounce_, 0.0f, 1.0f, "%.2f");

        // 实时更新当前发射器
        if (!emitterIds_.empty() && g_particleSystem) {
            for (int id : emitterIds_) {
                EmitterConfig& em = g_particleSystem->getEmitter(id);
                em.gravityOverride = paramGravity_;
                em.windFactorOverride = paramWindFactor_;
                em.sizeOverride = paramSize_;
                em.lifeOverride = paramLife_;
                em.emitRate = paramEmitRate_;
                em.colorHue = paramHue_;
                em.colorLightness = paramLightness_;
            }
        }
    }

    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), u8"碰撞");
    ImGui::Checkbox(u8"像素碰撞(反弹图像边界)", &pixelCollision_);

    ImGui::Separator();
    if (g_particleSystem) {
        const SystemStats& stats = g_particleSystem->getStats();
        ImGui::Text(u8"活跃粒子: %d / %d", stats.activeParticles, stats.maxParticles);
        ImGui::Text(u8"发射累积: %d", stats.emitAccumulator);
    }

    ImGui::PopItemWidth();
    ImGui::End();
}

bool initParticleDemo(int screenW, int screenH) {
    if (g_particleDemo) return true;
    g_particleDemo = new ParticleDemo();
    if (!g_particleDemo->init(screenW, screenH)) {
        delete g_particleDemo; g_particleDemo = nullptr;
        return false;
    }
    return true;
}

void shutdownParticleDemo() {
    if (g_particleDemo) {
        g_particleDemo->shutdown();
        delete g_particleDemo; g_particleDemo = nullptr;
    }
}

} // namespace particles
