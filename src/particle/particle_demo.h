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
#include <vector>

namespace particles {

// 可持久化的粒子设置 (绑定到具体媒体文件, 全自动持久化到.fcc.json)
struct ParticleSettings {
    bool active = false;
    int preset = -1;           // PresetEffect as int (-1=None)
    int particleCount = 80;
    float windStrength = 0.5f;
    float windDirection = 3.0f;
    float turbulence = 1.0f;
    int scope = 1;             // 固定为ImageArea

    // 单粒子类型详细参数 (用户在面板中调节的完整参数集)
    int selectedType = 0;          // 当前选中的粒子类型 (0-13)
    bool useCustomParams = false;   // 是否使用自定义参数(而非类型默认)
    int paramTexIdx = 0;       // 贴图变体索引 (0=随机, 1..N=指定)
    int paramMeshIdx = 0;      // 模型/形状索引
    float paramGravity = 9.8f;
    float paramDrag = 0.5f;
    float paramWindFactor = 2.0f;
    float paramSize = 20.0f;
    float paramLife = 10.0f;
    float paramEmitRate = 50.0f;
    float paramSpeed = 1.0f;
    float paramHue = 90.0f;
    float paramLightness = 0.5f;
    float paramSaturation = 1.0f;
    float paramBounce = 0.3f;
    bool pixelCollision = false;
};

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

    // 获取/应用可持久化设置 (绑定到媒体文件)
    ParticleSettings getSettings() const;
    void applySettings(const ParticleSettings& s);
    // 应用多个slot的设置列表 (切媒体时加载)
    void applySettingsList(const std::vector<ParticleSettings>& list);
    // 延迟应用设置 (particleDemo初始化完成前, 由setCurrentImage调用)
    void setPendingSettings(const ParticleSettings& s) { hasPendingSettings_ = true; pendingSettings_ = s; }

    // 切换预设
    void setPreset(PresetEffect preset);
    PresetEffect getCurrentPreset() const { return currentPreset_; }

    // 激活/停用
    void setActive(bool active) { active_ = active; }
    bool isActive() const { return active_; }

    // UI可见性
    void toggleUI() {
        showUI_ = !showUI_;
    }
    void setUIVisible(bool v) {
        showUI_ = v;
    }
    bool isUIVisible() const { return showUI_; }
    bool isPanelOpen() const { return showUI_; }

    // 面板位置（屏幕坐标）— 供 updateWindowHitRegion 使用
    void getPanelRect(float& left, float& top, float& right, float& bottom) const {
        left = panelLeft_; top = panelTop_; right = panelRight_; bottom = panelBottom_;
    }
    bool isPanelRectValid() const { return panelRectValid_; }

    // 粒子显示范围模式
    enum class Scope { FullScreen = 0, ImageArea = 1 };
    Scope getScope() const { return scope_; }
    void setScope(Scope s) { scope_ = s; }
    bool isImageAreaScope() const { return scope_ == Scope::ImageArea; }
    // 获取当前显示范围（屏幕坐标系：左、上、右、下）
    // FullScreen: 整个屏幕; ImageArea: 当前图片的AABB
    void getScopeRect(float& left, float& top, float& right, float& bottom) const;

    // 碰撞FBO设置 (由main.cpp调用)
    void setCollisionFBO(uint32_t fbo, int w, int h) {
        collisionFBO_ = fbo; collisionFBOW_ = w; collisionFBOH_ = h;
    }

    // === 碰撞+风力测试控制 (由test_runner调用) ===
    // 上传碰撞背景数据 (RGBA或BGRA, 左上角原点), 会在renderToPixels时延迟上传到GL
    // bgra=true时数据为BGRA格式, GPU端使用GL_BGRA直接上传(避免CPU逐像素转换)
    void setCollisionBackground(const uint8_t* data, int w, int h, bool bgra = false);
    void setPixelCollisionEnabled(bool en) { pixelCollision_ = en; }
    bool isPixelCollisionEnabled() const { return pixelCollision_; }
    void setWind(float direction, float strength) {
        windDirection_ = direction; windStrength_ = strength;
    }

    // DX11模式: 在GL上下文中渲染粒子到FBO并读回像素
    // 调用前需已 glfwMakeContextCurrent 到GL窗口
    // 输出: pixelBuffer (RGBA, w*h*4)
    bool renderToPixels(unsigned char* pixelBuffer, int w, int h, float dt);

    // 测试接口: 清除所有发射器 (用于auto-test)
    void clearAllEmitters() { clearAllSlotEmitters(); }

private:

    void setScreenSize(int w, int h) { screenW_ = w; screenH_ = h; }

private:
    bool active_ = false;
    PresetEffect currentPreset_ = PresetEffect::None;
    int screenW_ = 1920, screenH_ = 1080;

    // UI参数
    float windStrength_ = 0.5f;
    float windDirection_ = 3.0f; // 时钟方向: 0=随机, 3=右(默认), 6=下, 9=左, 12=上
    float turbulence_ = 1.0f;
    int particleCount_ = 80;
    bool showUI_ = false;
    bool pixelCollision_ = false;
    Scope scope_ = Scope::ImageArea; // 固定为图片区域

    // 单粒子类型实时参数 (用于UI调节)
    int selectedType_ = 0;          // 当前选中的粒子类型 (0-13)
    float paramGravity_ = 9.8f;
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

    // 自定义参数: 贴图/模型选择
    int paramTexIdx_ = 0;       // 贴图索引 (0-based, 每类型有不同变体数)
    int paramMeshIdx_ = 0;      // 模型/形状索引
    float paramSaturation_ = 1.0f; // 饱和度 (HSL中的S)

    // 延迟GPU操作标志 (renderUI中设置, updateAndRender中在GL context内执行)
    bool pendingKillAll_ = false;  // 需要killAllParticles

    // 碰撞FBO句柄 (由外部设置)
    uint32_t collisionFBO_ = 0;
    int collisionFBOW_ = 0, collisionFBOH_ = 0;

    // 延迟上传的碰撞背景数据 (activateTestItem时存储, renderToPixels时上传)
    // 直接存储原始指针和格式, 避免CPU端33MB复制+转换
    std::vector<uint8_t> pendingCollisionBg_;
    int pendingCollisionBgW_ = 0, pendingCollisionBgH_ = 0;
    bool hasPendingCollisionBg_ = false;
    bool pendingCollisionBgIsBGRA_ = false;

    // 延迟应用设置 (particleDemo初始化完成前, 由setCurrentImage调用)
    bool hasPendingSettings_ = false;
    ParticleSettings pendingSettings_{};

    // 面板矩形（屏幕坐标）— 每帧由 renderUI 更新
    float panelLeft_ = 0, panelTop_ = 0, panelRight_ = 0, panelBottom_ = 0;
    bool panelRectValid_ = false;

    // 跟踪面板打开/关闭状态变化（用于每次打开时重新定位）
    bool wasOpen_ = false;
    // 打开后前N帧持续修正位置（AlwaysAutoResize需要2~3帧才收敛到真实尺寸）
    int repositionFrames_ = 0;
    // 跟踪上一帧窗口高度和底部位置（展开/折叠内容时保持底部固定，向上增长）
    float lastWinH_ = 0;
    float lastWinBottom_ = 0;

    // 发射器ID列表 (用于清除旧预设, 指向当前slot的emitter)
    std::vector<int> emitterIds_;

    // 多slot管理: 当前编辑的slot索引
    int currentSlot_ = 0;

    // 多slot emitter组: 每个slot的emitter ID列表, 用于同时渲染多个粒子配置
    std::vector<std::vector<int>> slotEmitterGroups_;

    // scope计算结果 (setupEnvironment计算, createEmittersForPreset使用)
    float scopeOffX_ = 0, scopeOffY_ = 0, scopeW_ = 1920, scopeH_ = 1080;

    void clearEmitters();
    void clearAllSlotEmitters();           // 清除所有slot的emitter (含当前emitterIds_)
    void syncCurrentSlotEmitters();        // 将emitterIds_同步到slotEmitterGroups_[currentSlot_]
    void rebuildCurrentSlotEmitter();      // 仅重建当前slot的emitter(不影响其他slot)
    void applyPreset();
    void setupEnvironment();               // 设置环境(风/边界等), 从applyPreset提取
    void createEmittersForPreset(std::vector<int>& outIds); // 核心emitter创建(不清除, 输出到outIds)
    void createCustomEmitter(const ParticleSettings& s, std::vector<int>& outIds); // 自定义单粒子emitter
    void setMembersFromSettings(const ParticleSettings& s); // 仅设置成员变量(不创建emitter)
    void applyCustomParamsToEmitters(const std::vector<int>& ids); // 将自定义参数应用到指定emitter列表
};

// 全局演示实例
extern ParticleDemo* g_particleDemo;

bool initParticleDemo(int screenW, int screenH);
void shutdownParticleDemo();

} // namespace particles
