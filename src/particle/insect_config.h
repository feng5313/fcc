#pragma once
// ============================================================================
// insect_config.h — 昆虫参数INI配置系统
//
// 从 res/insects.ini 读取每种昆虫的:
//   - 上翅/下翅位置 (fore_root_off / hind_root_off)
//   - 身体长度/粗细 (body_len / body_head_r / body_thorax_r / body_abdomen_r)
//   - 触须长度/粗细 (ant_len / ant_r)
//   - 默认颜色开关/颜色 (color_enabled / color_hue / color_sat / color_lit)
//   - 默认菲涅耳散射开关/颜色/强度 (fresnel_enabled / fresnel_r,g,b / fresnel_strength)
//   - 翅膀频率 (wing_freq)
//   - 发光强度 (glow)
//   - 鼠标吸引 (mouse_attract)
//
// 使用 inih 库 (https://github.com/benhoyt/inih) 解析INI文件
// ============================================================================

#include <string>
#include <cstdint> // uint64_t (iniContentHash)

namespace particles {

// ============================================================================
// 调试配置路径: 硬编码源码目录 res/insects.ini
// 该文件仅用于开发调试 (调试完成后参数写回代码硬编码默认值, 发布版不含此文件)
// ============================================================================
inline const char* kInsectIniDebugPath =
    "D:\\work\\fcc\\.peng\\insect\\res\\insects.ini";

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
    float mouseAttract = -0.2f; // 鼠标吸引 -1~1

    // --- 默认颜色 (color_enabled=false时使用程序化贴图) ---
    bool  colorEnabled = false;
    float colorHue = 0.0f;
    float colorSat = 0.0f;
    float colorLit = 0.0f;

    // --- 默认菲涅耳散射 ---
    bool  fresnelEnabled = true;
    float fresnelR = 0.529f;
    float fresnelG = 0.808f;
    float fresnelB = 0.922f;
    float fresnelStrength = 0.4f;

    // --- 标记: 是否从INI加载 (false=使用硬编码默认值) ---
    bool  loaded = false;
};

// ============================================================================
// 全局参数 (从 [Global] section 读取)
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
// 配置管理器: 单例, 加载一次, 全局访问
// ============================================================================
class InsectConfigManager {
public:
    static InsectConfigManager& instance();

    // 从指定路径加载 insects.ini
    // 返回 true 表示成功 (至少有一个section被解析)
    bool load(const char* path);

    // 获取指定变体的配置 (0-9), 越界返回 variant 0
    const InsectConfig& get(int variant) const;

    // 获取全局参数
    const InsectGlobalConfig& global() const { return global_; }

    // 是否已加载
    bool isLoaded() const { return loaded_; }

    // 实际加载成功的 insects.ini 路径 (未加载则为空)
    const std::string& loadedPath() const { return loadedPath_; }

    // 计算 insects.ini 内容哈希 (FNV-1a 64bit) — 供 mesh/atlas cache 失效判断
    // path 为空时使用 kInsectIniDebugPath; 文件不存在返回 0
    static uint64_t iniContentHash(const char* path = nullptr);

private:
    InsectConfigManager();
    InsectConfig configs_[10];
    InsectGlobalConfig global_;
    bool loaded_ = false;
    std::string loadedPath_;

    // inih 回调: 解析每个 key=value
    static int handler(void* user, const char* section, const char* name,
                       const char* value);
};

} // namespace particles
