// ============================================================================
// insect_config.cpp — 昆虫参数配置实现 (全部默认值的唯一权威来源)
//
// 颜色语义 (风主钦定):
//   colorEnabled=true  → 默认用本配置 colorHue/colorSat/colorLit (自定义色)
//   colorEnabled=false → 默认用程序化纹理/mesh自带色 (hue=-1哨兵 → GPU贴图直通)
// 所有消费路径 (面板/发射器创建/贴图) 一律从本文件取值, 禁止第二来源。
// 风主钦定: 全部变体默认关闭自定义色 → 默认呈现程序化纹理/mesh色。
// ============================================================================
#include "insect_config.h"

namespace particles {

// ============================================================================
// InsectConfigManager 实现
// ============================================================================
InsectConfigManager& InsectConfigManager::instance() {
    static InsectConfigManager inst;
    return inst;
}

InsectConfigManager::InsectConfigManager() {
    // 硬编码默认值
    // 结构体字段顺序: bodyLen, bodyHeadR, bodyThoraxR, bodyAbdomenR, bodyAbdomenFrontR, bodyAbdomenBackR, bodyAbdomenLen, bodyAspect, bodyCurve, eyeR, foreWingLen, foreWingWid, hindWingLen, hindWingWid, foreRootOff, hindRootOff, antLen, antR, sizeBase, wingFreq, glow, mouseAttract, colorEnabled, colorHue, colorSat, colorLit, anisoEnabled, anisoR, anisoG, anisoB, anisoStrength
    const float S = 2.6316f;
    // variant 0: 闪蝶 (Morpho)
    configs_[0] = {0.11f*S,0.0186f*S,0.0254f*S,0.020f*S, 0.0f,0.0f, 0.0f, 0.8f, 0.2f, 0.0f,
                   0.50f*S,0.40f*S, 0.42f*S,0.34f*S, 0.14f*S, -0.16f*S,
                   0.12f*S, 0.003f*S, 16.0f, 5.0f, 0.1f, -0.20f,
                   false, 210.0f, 0.99f, 0.35f,
                   true, 0.0f, 0.18f, 0.92f, 2.0f};
    // variant 1: 凤蝶 (Swallowtail)
    configs_[1] = {0.14f*S,0.020f*S,0.0266f*S,0.0214f*S, 0.0f,0.0f, 0.0f, 0.8f, 0.2f, 0.0f,
                   0.4341f*S,0.4201f*S, 0.2968f*S,0.4313f*S, 0.18f*S, -0.20f*S,
                   0.20f*S, 0.003f*S, 20.0f, 5.0f, 0.0f, -0.20f,
                   false, 48.0f, 0.90f, 0.50f,
                   true, 0.829f, 0.808f, 0.922f, 0.3f};
    // variant 2: 粉蝶 (Cabbage)
    configs_[2] = {0.13f*S,0.020f*S,0.0266f*S,0.0226f*S, 0.0f,0.0f, 0.0f, 0.8f, 0.2f, 0.0f,
                   0.4052f*S,0.2532f*S, 0.2720f*S,0.2316f*S, 0.14f*S, -0.15f*S,
                   0.12f*S, 0.003f*S, 12.0f, 5.0f, 0.0f, -0.20f,
                   false, 55.0f, 0.25f, 0.90f,
                   false, 0.829f, 0.808f, 0.922f, 0.2f};
    // variant 3: 斑蝶 (Monarch)
    configs_[3] = {0.14f*S,0.0214f*S,0.028f*S,0.0234f*S, 0.0f,0.0f, 0.0f, 0.8f, 0.2f, 0.0f,
                   0.3810f*S,0.2976f*S, 0.2885f*S,0.2592f*S, 0.15f*S, -0.16f*S,
                   0.15f*S, 0.003f*S, 16.0f, 5.0f, 0.0f, -0.20f,
                   false, 28.0f, 0.85f, 0.55f,
                   false, 0.829f, 0.808f, 0.922f, 0.2f};
    // variant 4: 蜜蜂 (Honeybee)
    configs_[4] = {0.13f*S,0.030f*S,0.05f*S,0.045f*S, 0.045f*S,0.04f*S, 0.0f, 1.1f, 0.2f, 0.033f*S,
                   0.23f*S,0.10f*S, 0.01f*S,0.01f*S, 0.0f, 0.0f,
                   0.08f*S, 0.003f*S, 13.0f, 30.0f, 0.0f, -0.20f,
                   false, 42.0f, 0.80f, 0.48f,
                   false, 0.829f, 0.808f, 0.822f, 0.2f};
    // variant 5: 甲虫 (Beetle)
    configs_[5] = {0.13f*S,0.020f*S,0.020f*S,0.030f*S, 0.0f,0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                   0.25f*S,0.12f*S, 0.38f*S,0.28f*S, 0.025f*S, -0.01f*S,
                   0.12f*S, 0.002f*S, 9.0f, 20.0f, 0.0f, -0.20f,
                   false, 160.0f, 0.90f, 0.15f,
                   true, 0.529f, 0.808f, 0.922f, 0.5f};
    // variant 6: 蜻蜓 (Dragonfly)
    configs_[6] = {0.52f*S,0.06f*S,0.080f*S,0.036f*S, 0.0f,0.0f, 0.0f, 1.0f, 0.0f, 0.06f*S,
                   0.54f*S,0.21f*S, 0.50f*S,0.20f*S, 0.0f, -0.08f*S,
                   0.02f*S, 0.003f*S, 15.0f, 30.0f, 0.0f, -0.20f,
                   false, 6.0f, 0.90f, 0.60f,
                   true, 0.929f, 0.808f, 0.02f, 0.5f};
    // variant 7: 豆娘 (Damselfly)
    configs_[7] = {0.36f*S,0.03f*S,0.035f*S,0.016f*S, 0.0f,0.0f, 0.0f, 1.0f, 0.0f, 0.035f*S,
                   0.8f*S,0.6f*S, 0.8f*S,0.6f*S, 0.03f*S, -0.06f*S,
                   0.05f*S, 0.002f*S, 13.0f, 25.0f, 0.0f, -0.20f,
                   false, 136.0f, 0.95f, 0.50f,
                   true, 0.529f, 0.808f, 0.922f, 0.5f};
    // variant 8: 炫彩蝶 (GlowWing)
    configs_[8] = {0.16f*S,0.0214f*S,0.028f*S,0.0234f*S, 0.0f,0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                   0.48f*S,0.36f*S, 0.40f*S,0.30f*S, 0.18f*S, -0.18f*S,
                   0.16f*S, 0.002f*S, 20.0f, 5.0f, 1.0f, -0.20f,
                   false, 280.0f, 0.90f, 0.60f,
                   true, 0.529f, 0.808f, 0.922f, 2.0f};
    // variant 9: 小精灵 (Pixie)
    configs_[9] = {0.13f*S,0.0186f*S,0.0254f*S,0.020f*S, 0.0f,0.0f, 0.0f, 0.9f, 0.0f, 0.0f,
                   0.40f*S,0.28f*S, 0.28f*S,0.16f*S, 0.0f, -0.05f*S,
                   0.14f*S, 0.002f*S, 20.0f, 5.0f, 1.0f, -0.20f,
                   false, 60.0f, 1.0f, 0.50f,
                   false, 0.529f, 0.808f, 0.922f, 0.4f, false};
}

const InsectConfig& InsectConfigManager::get(int variant) const {
    if (variant < 0 || variant > 9) variant = 0;
    return configs_[variant];
}

} // namespace particles