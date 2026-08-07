// ============================================================================
// insect_config.cpp — 昆虫参数INI配置系统实现
//
// 使用 inih 库 (https://github.com/benhoyt/inih) 解析 res/insects.ini
// 通过通用 key=value 回调, 不硬编码任何 key 名称到解析逻辑中
// ============================================================================
#include "insect_config.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <algorithm>

// inih 库 (C 语言, 需要 extern "C")
extern "C" {
#include "inih/ini.h"
}

namespace particles {

// ============================================================================
// 辅助函数
// ============================================================================
static float toFloat(const char* value, float defaultVal) {
    if (!value || !value[0]) return defaultVal;
    return (float)std::atof(value);
}

static int toInt(const char* value, int defaultVal) {
    if (!value || !value[0]) return defaultVal;
    return std::atoi(value);
}

static bool toBool(const char* value, bool defaultVal) {
    if (!value || !value[0]) return defaultVal;
    // 支持 true/false/1/0/yes/no/on/off
    if (value[0] == '1' || value[0] == 't' || value[0] == 'T' ||
        value[0] == 'y' || value[0] == 'Y' || value[0] == 'o' && value[1] == 'n')
        return true;
    return false;
}

// section 名称到变体索引的映射 (支持中文section名和英文别名)
struct SectionMap {
    const char* name;
    int variant;
};

static const SectionMap kSectionMap[] = {
    {"\xe9\x97\xaa\xe8\x9d\xb6", 0},   // 闪蝶
    {"Morpho",        0},
    {"\xe5\x87\xa4\xe8\x9d\xb6", 1},   // 凤蝶
    {"Swallowtail",   1},
    {"\xe7\xb2\x89\xe8\x9d\xb6", 2},   // 粉蝶
    {"Cabbage",       2},
    {"\xe6\x96\x91\xe8\x9d\xb6", 3},   // 斑蝶
    {"Monarch",       3},
    {"\xe8\x9c\x9c\xe8\x9c\x82", 4},   // 蜜蜂
    {"Honeybee",      4},
    {"\xe7\x94\xb2\xe8\x99\xab", 5},   // 甲虫
    {"Beetle",        5},
    {"\xe8\x9c\xbb\xe8\x9c\x93", 6},   // 蜻蜓
    {"Dragonfly",     6},
    {"\xe8\xb1\x86\xe5\xa8\x98", 7},   // 豆娘
    {"Damselfly",     7},
    {"\xe7\x82\xab\xe5\xbd\xa9\xe8\x9d\xb6", 8}, // 炫彩蝶
    {"GlowWing",      8},
    {"\xe5\xb0\x8f\xe7\xb2\xbe\xe7\x81\xb5", 9}, // 小精灵
    {"Pixie",         9},
};

static int sectionToVariant(const char* section) {
    if (!section) return -1;
    for (auto& m : kSectionMap) {
        if (std::strcmp(section, m.name) == 0)
            return m.variant;
    }
    // 也支持变体0-9的纯数字section名
    if (section[0] >= '0' && section[0] <= '9' && section[1] == '\0')
        return section[0] - '0';
    return -1;
}

// ============================================================================
// inih 回调: 通用 key=value 解析
// ============================================================================
int InsectConfigManager::handler(void* user, const char* section,
                                  const char* name, const char* value) {
    InsectConfigManager* self = static_cast<InsectConfigManager*>(user);
    if (!name || !value) return 1;

    // [Global] section
    if (std::strcmp(section, "Global") == 0) {
        auto& g = self->global_;
        if      (std::strcmp(name, "scale") == 0)      g.scale = toFloat(value, 2.6316f);
        else if (std::strcmp(name, "body_seg") == 0)   g.bodySeg = toInt(value, 28);
        else if (std::strcmp(name, "body_rings") == 0) g.bodyRings = toInt(value, 28);
        else if (std::strcmp(name, "wing_sub_x") == 0) g.wingSubX = toInt(value, 20);
        else if (std::strcmp(name, "wing_sub_y") == 0) g.wingSubY = toInt(value, 20);
        else if (std::strcmp(name, "ant_radius") == 0) g.antRadius = toFloat(value, 0.0015f);
        return 1;
    }

    // 变体 section
    int variant = sectionToVariant(section);
    if (variant < 0 || variant > 9) return 1; // 未知section, 跳过

    InsectConfig& c = self->configs_[variant];

    // 身体参数
    if      (std::strcmp(name, "body_len") == 0)        c.bodyLen = toFloat(value, 0);
    else if (std::strcmp(name, "body_head_r") == 0)     c.bodyHeadR = toFloat(value, 0);
    else if (std::strcmp(name, "body_thorax_r") == 0)   c.bodyThoraxR = toFloat(value, 0);
    else if (std::strcmp(name, "body_abdomen_r") == 0)  c.bodyAbdomenR = toFloat(value, 0);
    else if (std::strcmp(name, "body_abdomen_front_r") == 0) c.bodyAbdomenFrontR = toFloat(value, 0);
    else if (std::strcmp(name, "body_abdomen_back_r") == 0)  c.bodyAbdomenBackR = toFloat(value, 0);
    else if (std::strcmp(name, "body_abdomen_len") == 0) c.bodyAbdomenLen = toFloat(value, 0);
    else if (std::strcmp(name, "body_aspect") == 0)     c.bodyAspect = toFloat(value, 1.0f);
    else if (std::strcmp(name, "body_curve") == 0)      c.bodyCurve = toFloat(value, 0);
    else if (std::strcmp(name, "eye_r") == 0)           c.eyeR = toFloat(value, 0);
    // 翅膀尺寸
    else if (std::strcmp(name, "fore_wing_len") == 0)   c.foreWingLen = toFloat(value, 0);
    else if (std::strcmp(name, "fore_wing_wid") == 0)   c.foreWingWid = toFloat(value, 0);
    else if (std::strcmp(name, "hind_wing_len") == 0)   c.hindWingLen = toFloat(value, 0);
    else if (std::strcmp(name, "hind_wing_wid") == 0)   c.hindWingWid = toFloat(value, 0);
    // 翅膀位置
    else if (std::strcmp(name, "fore_root_off") == 0)   c.foreRootOff = toFloat(value, 0);
    else if (std::strcmp(name, "hind_root_off") == 0)   c.hindRootOff = toFloat(value, 0);
    // 触须
    else if (std::strcmp(name, "ant_len") == 0)         c.antLen = toFloat(value, 0);
    else if (std::strcmp(name, "ant_r") == 0)           c.antR = toFloat(value, 0.0015f);
    // 视觉大小 (像素, 不随scale缩放)
    else if (std::strcmp(name, "size_base") == 0)       c.sizeBase = toFloat(value, 20.0f);
    // 行为参数
    else if (std::strcmp(name, "wing_freq") == 0)       c.wingFreq = toFloat(value, 3.0f);
    else if (std::strcmp(name, "glow") == 0)            c.glow = toFloat(value, 0);
    else if (std::strcmp(name, "mouse_attract") == 0)   c.mouseAttract = toFloat(value, -0.2f);
    // 默认颜色
    else if (std::strcmp(name, "color_enabled") == 0)   c.colorEnabled = toBool(value, false);
    else if (std::strcmp(name, "color_hue") == 0)       c.colorHue = toFloat(value, 0);
    else if (std::strcmp(name, "color_sat") == 0)       c.colorSat = toFloat(value, 0);
    else if (std::strcmp(name, "color_lit") == 0)       c.colorLit = toFloat(value, 0);
    // 菲涅耳散射
    else if (std::strcmp(name, "fresnel_enabled") == 0) c.fresnelEnabled = toBool(value, true);
    else if (std::strcmp(name, "fresnel_r") == 0)       c.fresnelR = toFloat(value, 0.529f);
    else if (std::strcmp(name, "fresnel_g") == 0)       c.fresnelG = toFloat(value, 0.808f);
    else if (std::strcmp(name, "fresnel_b") == 0)       c.fresnelB = toFloat(value, 0.922f);
    else if (std::strcmp(name, "fresnel_strength") == 0) c.fresnelStrength = toFloat(value, 0.4f);

    c.loaded = true;
    return 1; // 成功
}

// ============================================================================
// InsectConfigManager 实现
// ============================================================================
InsectConfigManager& InsectConfigManager::instance() {
    static InsectConfigManager inst;
    return inst;
}

InsectConfigManager::InsectConfigManager() {
    // 初始化硬编码默认值 (与原 getInsectParams switch-case 一致)
    const float S = 2.6316f;
    // variant 0: 闪蝶 (sizeBase=16)
    // 结构体字段顺序: bodyLen, bodyHeadR, bodyThoraxR, bodyAbdomenR, bodyAbdomenFrontR, bodyAbdomenBackR, bodyAbdomenLen, bodyAspect, bodyCurve, eyeR, foreWingLen, foreWingWid, hindWingLen, hindWingWid, foreRootOff, hindRootOff, antLen, antR, sizeBase, wingFreq, glow, mouseAttract, colorEnabled, colorHue, colorSat, colorLit, fresnelEnabled, fresnelR, fresnelG, fresnelB, fresnelStrength, loaded
    // variant 0: 闪蝶 (sizeBase=16)
    configs_[0] = {0.11f*S,0.0186f*S,0.0254f*S,0.020f*S, 0.0f,0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                   0.50f*S,0.40f*S, 0.42f*S,0.34f*S, 0.14f*S, -0.16f*S,
                   0.12f*S, 0.0015f, 16.0f, 6.0f, 0.0f, -0.20f,
                   true, 205.0f, 0.85f, 0.55f,
                   true, 0.529f, 0.808f, 0.922f, 0.4f, false};
    // variant 1: 凤蝶 (sizeBase=20)
    configs_[1] = {0.14f*S,0.020f*S,0.0266f*S,0.0214f*S, 0.0f,0.0f, 0.0f, 1.3f, 0.0f, 0.0f,
                   0.4341f*S,0.4201f*S, 0.2968f*S,0.4313f*S, 0.18f*S, -0.20f*S,
                   0.20f*S, 0.0015f, 20.0f, 6.0f, 0.0f, -0.20f,
                   false, 48.0f, 0.90f, 0.50f,
                   true, 0.529f, 0.808f, 0.922f, 0.4f, false};
    // variant 2: 粉蝶 (sizeBase=12)
    configs_[2] = {0.13f*S,0.020f*S,0.0266f*S,0.0226f*S, 0.0f,0.0f, 0.0f, 0.95f, 0.0f, 0.0f,
                   0.4052f*S,0.2532f*S, 0.2720f*S,0.2316f*S, 0.14f*S, -0.15f*S,
                   0.12f*S, 0.0015f, 12.0f, 6.0f, 0.0f, -0.20f,
                   false, 53.0f, 0.80f, 0.60f,
                   true, 0.529f, 0.808f, 0.922f, 0.4f, false};
    // variant 3: 斑蝶 (sizeBase=16)
    configs_[3] = {0.14f*S,0.0214f*S,0.028f*S,0.0234f*S, 0.0f,0.0f, 0.0f, 1.05f, 0.0f, 0.0f,
                   0.46f*S,0.36f*S, 0.40f*S,0.30f*S, 0.16f*S, -0.18f*S,
                   0.14f*S, 0.0015f, 16.0f, 6.0f, 0.0f, -0.20f,
                   false, 30.0f, 0.90f, 0.60f,
                   true, 0.529f, 0.808f, 0.922f, 0.4f, false};
    // variant 4: 蜜蜂 (sizeBase=13)
    configs_[4] = {0.16f*S,0.030f*S,0.030f*S,0.030f*S, 0.0f,0.0f, 0.0f, 0.6f, 0.3f, 0.0f,
                   0.36f*S,0.12f*S, 0.30f*S,0.10f*S, 0.16f*S, -0.14f*S,
                   0.08f*S, 0.0015f, 13.0f, 60.0f, 0.0f, -0.20f,
                   false, 50.0f, 0.80f, 0.30f,
                   true, 0.529f, 0.808f, 0.922f, 0.4f, false};
    // variant 5: 甲虫 (sizeBase=9)
    configs_[5] = {0.12f*S,0.090f*S,0.110f*S,0.100f*S, 0.0f,0.0f, 0.0f, 0.45f, 0.0f, 0.0f,
                   0.28f*S,0.20f*S, 0.24f*S,0.16f*S, 0.10f*S, -0.12f*S,
                   0.08f*S, 0.0015f, 9.0f, 20.0f, 0.0f, -0.20f,
                   false, 160.0f, 0.60f, 0.35f,
                   true, 0.529f, 0.808f, 0.922f, 0.4f, false};
    // variant 6: 蜻蜓 (sizeBase=15)
    configs_[6] = {0.52f*S,0.044f*S,0.060f*S,0.036f*S, 0.0f,0.0f, 0.0f, 4.0f, 0.0f, 0.0f,
                   0.54f*S,0.11f*S, 0.50f*S,0.10f*S, 0.50f*S, -0.30f*S,
                   0.22f*S, 0.0015f, 15.0f, 30.0f, 0.0f, -0.20f,
                   false, 190.0f, 0.30f, 0.70f,
                   true, 0.529f, 0.808f, 0.922f, 0.4f, false};
    // variant 7: 豆娘 (sizeBase=13)
    configs_[7] = {0.46f*S,0.036f*S,0.048f*S,0.030f*S, 0.0f,0.0f, 0.0f, 4.5f, 0.0f, 0.0f,
                   0.48f*S,0.07f*S, 0.44f*S,0.06f*S, 0.44f*S, -0.26f*S,
                   0.20f*S, 0.0015f, 13.0f, 25.0f, 0.0f, -0.20f,
                   false, 170.0f, 0.35f, 0.60f,
                   true, 0.529f, 0.808f, 0.922f, 0.4f, false};
    // variant 8: 炫彩蝶 (sizeBase=20)
    configs_[8] = {0.16f*S,0.0214f*S,0.028f*S,0.0234f*S, 0.0f,0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                   0.48f*S,0.36f*S, 0.40f*S,0.30f*S, 0.18f*S, -0.18f*S,
                   0.16f*S, 0.0015f, 20.0f, 6.0f, 1.0f, -0.20f,
                   true, 280.0f, 0.90f, 0.60f,
                   true, 0.529f, 0.808f, 0.922f, 0.4f, false};
    // variant 9: 小精灵 (sizeBase=20)
    configs_[9] = {0.13f*S,0.0186f*S,0.0254f*S,0.020f*S, 0.0f,0.0f, 0.0f, 0.9f, 0.0f, 0.0f,
                   0.40f*S,0.28f*S, 0.32f*S,0.22f*S, 0.16f*S, -0.16f*S,
                   0.14f*S, 0.0015f, 20.0f, 6.0f, 1.0f, -0.20f,
                   false, 320.0f, 0.85f, 0.70f,
                   true, 0.529f, 0.808f, 0.922f, 0.4f, false};
}

bool InsectConfigManager::load(const char* path) {
    if (!path || !path[0]) return false;

    int err = ini_parse(path, handler, this);
    if (err != 0) {
        std::printf("[insect_config] Failed to parse %s (error=%d), using defaults\n",
                    path, err);
        return false;
    }
    loadedPath_ = path;

    // 乘以全局缩放因子S (INI中的尺寸是相对值, 需要乘以scale)
    float S = global_.scale;
    for (int i = 0; i < 10; i++) {
        if (!configs_[i].loaded) continue;
        InsectConfig& c = configs_[i];
        c.bodyLen       *= S;
        c.bodyHeadR     *= S;
        c.bodyThoraxR   *= S;
        c.bodyAbdomenR  *= S;
        c.bodyAbdomenFrontR *= S;
        c.bodyAbdomenBackR *= S;
        c.bodyAbdomenLen *= S;
        c.eyeR          *= S;
        c.foreWingLen   *= S;
        c.foreWingWid   *= S;
        c.hindWingLen   *= S;
        c.hindWingWid   *= S;
        c.foreRootOff   *= S;
        c.hindRootOff   *= S;
        c.antLen        *= S;
        c.antR          *= S;
    }

    loaded_ = true;
    std::printf("[insect_config] Loaded %s successfully (scale=%.4f)\n", path, S);
    return true;
}

uint64_t InsectConfigManager::iniContentHash(const char* path) {
    const char* p = (path && path[0]) ? path : kInsectIniDebugPath;
    FILE* fp = fopen(p, "rb");
    if (!fp) return 0;
    uint64_t h = 0xcbf29ce484222325ull; // FNV-1a 64bit offset basis
    unsigned char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        for (size_t i = 0; i < n; i++) {
            h ^= buf[i];
            h *= 0x100000001b3ull;       // FNV prime
        }
    }
    fclose(fp);
    return h;
}

const InsectConfig& InsectConfigManager::get(int variant) const {
    if (variant < 0 || variant > 9) variant = 0;
    return configs_[variant];
}

} // namespace particles
