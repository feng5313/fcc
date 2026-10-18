#pragma once
// ============================================================================
// insect_config.h — 昆虫参数配置
//
// 每种昆虫的参数:
//   - 上翅/下翅位置 (fore_root_off / hind_root_off)
//   - 身体长度/粗细 (body_len / body_head_r / body_thorax_r / body_abdomen_r)
//   - 触须长度/粗细 (ant_len / ant_r)
//   - 默认颜色开关/颜色 (color_enabled / color_hue / color_sat / color_lit)
//   - 默认各向异性开关/颜色/强度 (aniso_enabled / aniso_r,g,b / aniso_strength)
//   - 翅膀频率 (wing_freq)
//   - 发光强度 (glow)
//   - 鼠标吸引 (mouse_attract)
// ============================================================================

namespace particles {

// ============================================================================
// 单个昆虫变体的配置参数 (与 InsectParams 对齐, 多出渲染/行为参数)
// ============================================================================
struct InsectConfig {
    // --- 身体 ---
    float bodyLen = 0.0f;
    float bodyHeadR = 0.0f;
    float bodyThoraxR = 0.0f;
    float bodyAbdomenR = 0.0f;
    float bodyAbdomenFrontR = 0.0f; // 腹部前端半球半径 (0=用bodyAbdomenR)
    float bodyAbdomenBackR = 0.0f;  // 腹部尾端半球半径 (0=用bodyAbdomenR*0.4, 渐细)
    float bodyAbdomenLen = 0.0f; // 腹部胶囊体长度 (0=自动按bodyLen算)
    float bodyAspect = 1.0f;    // 身体纵横比: >1=细长(蜻蜓), <1=粗短(甲虫)
    float bodyCurve = 0.0f;     // 身体弯曲度: 蜜蜂弯曲, 蜻蜓直

    // --- 眼睛 ---
    float eyeR = 0.0f;          // 复眼半径 (0=按物种自动)

    // --- 翅膀尺寸 ---
    float foreWingLen = 0.0f;
    float foreWingWid = 0.0f;
    float hindWingLen = 0.0f;
    float hindWingWid = 0.0f;

    // --- 翅膀位置 (相对胸腹分界点bodyWaistY, 正=向头部, 负=向尾部) ---
    float foreRootOff = 0.0f;
    float hindRootOff = 0.0f;

    // --- 触须 ---
    float antLen = 0.0f;
    float antR = 0.0f;

    // --- 默认视觉大小 (像素, 不随scale缩放) ---
    float sizeBase = 20.0f;

    // --- 行为参数 ---
    float wingFreq = 3.0f;      // 翅膀频率 Hz
    float glow = 0.0f;          // 发光强度 0~1.5
    float mouseAttract = -0.3f; // 鼠标吸引 -1~1 (风主#10596: 默认驱离加强-0.2→-0.3, 与鸟/getDefaultVfx同值)

    // --- 默认颜色 (color_enabled=false时使用程序化贴图) ---
    bool  colorEnabled = false;
    float colorHue = 0.0f;
    float colorSat = 0.0f;
    float colorLit = 0.0f;

    // --- 默认各向异性 ---
    bool  anisoEnabled = true;
    float anisoR = 0.529f;
    float anisoG = 0.808f;
    float anisoB = 0.922f;
    float anisoStrength = 0.4f;

    // --- 默认法线贴图 ---
    bool  normalMapEnabled = true;

    // --- 飞行速度倍率 (1=该模型原生速度; 放末尾避免聚合初始化错位) ---
    float flySpeed = 1.0f;
};

// ============================================================================
// 全局参数
// ============================================================================
struct InsectGlobalConfig {
    float scale = 2.6316f;
    int   bodySeg = 28;
    int   bodyRings = 28;
    int   wingSubX = 20;
    int   wingSubY = 20;
    float antRadius = 0.0015f;
};

// ============================================================================
// 配置管理器: 单例, 硬编码参数, 全局访问
// ============================================================================
class InsectConfigManager {
public:
    static InsectConfigManager& instance();

    // 获取指定变体的配置 (0-9), 越界返回 variant 0
    const InsectConfig& get(int variant) const;

    // 获取全局参数
    const InsectGlobalConfig& global() const { return global_; }

private:
    InsectConfigManager();
    InsectConfig configs_[10];
    InsectGlobalConfig global_;
};

} // namespace particles
