#pragma once
// ============================================================================
// particle_demo.h — 粒子系统演示场景
//
// 提供一组预设效果:
//   - 秋日落叶 (风+落叶旋转飘落)
//   - 樱花飞舞 (花瓣+微风)
//   - 雪景 (雪花飘落)
//   - 暴雨 (雨滴)
//   - 篝火 (火焰+火星+烟)
//   - 烟花
//   - 萤火虫
//   - 自定义
//
// 通过ImGui控制面板调整参数
// ============================================================================
#include "particle_system.h"
#include "particle_textures.h"
#include <cstdint>

namespace particles {

// 预设效果
enum class PresetEffect : int {
    None = -1,
    AutumnLeaves = 0,    // 秋日落叶
    CherryBlossom = 1,   // 樱花飞舞
    Snowfall = 2,        // 雪景
    Rainstorm = 3,       // 暴雨
    Campfire = 4,        // 篝火
    Fireworks = 5,       // 烟花
    Fireflies = 6,       // 萤火虫
    SteamEffect = 7,     // 蒸汽
    DandelionField = 8,  // 蒲公英
    Custom = 9,          // 自定义
};

class ParticleDemo {
public:
    ParticleDemo() = default;
    ~ParticleDemo();

    // 初始化 (在GL上下文创建后)
    bool init(int screenW, int screenH);
    void shutdown();

    // 每帧调用: 更新+渲染
    void updateAndRender(float dt);

    // ImGui控制面板
    void renderUI();

    // 切换预设
    void setPreset(PresetEffect preset);
    PresetEffect getCurrentPreset() const { return currentPreset_; }

    // 激活/停用
    void setActive(bool active) { active_ = active; }
    bool isActive() const { return active_; }

    // UI可见性
    void toggleUI() { showUI_ = !showUI_; }
    bool isUIVisible() const { return showUI_; }

    // 碰撞FBO设置 (由main.cpp调用)
    void setCollisionFBO(uint32_t fbo, int w, int h) {
        collisionFBO_ = fbo; collisionFBOW_ = w; collisionFBOH_ = h;
    }

private:

    void setScreenSize(int w, int h) { screenW_ = w; screenH_ = h; }

private:
    bool active_ = false;
    PresetEffect currentPreset_ = PresetEffect::None;
    int screenW_ = 1920, screenH_ = 1080;

    // UI参数
    float windStrength_ = 0.5f;
    float windDirection_ = 0.0f; // 度
    float turbulence_ = 0.5f;
    int particleCount_ = 2000;
    bool showUI_ = false;
    bool pixelCollision_ = true;

    // 单粒子类型实时参数 (用于UI调节)
    int selectedType_ = 0;          // 当前选中的粒子类型 (0-13)
    float paramGravity_ = 2.0f;
    float paramDrag_ = 0.5f;
    float paramWindFactor_ = 2.0f;
    float paramSize_ = 20.0f;
    float paramLife_ = 10.0f;
    float paramEmitRate_ = 50.0f;
    float paramSpeed_ = 1.0f;
    float paramHue_ = 90.0f;
    float paramLightness_ = 0.5f;
    float paramBounce_ = 0.3f;
    bool useCustomParams_ = false;   // 是否使用自定义参数(而非类型默认)

    // 碰撞FBO句柄 (由外部设置)
    uint32_t collisionFBO_ = 0;
    int collisionFBOW_ = 0, collisionFBOH_ = 0;

    // 发射器ID列表 (用于清除旧预设)
    std::vector<int> emitterIds_;

    void clearEmitters();
    void applyPreset();
};

// 全局演示实例
extern ParticleDemo* g_particleDemo;

bool initParticleDemo(int screenW, int screenH);
void shutdownParticleDemo();

} // namespace particles
