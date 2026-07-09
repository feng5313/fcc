#pragma once
// ============================================================================
// icc — SR 集成管理器
// 连接 viewer state, renderer, SR engine
// 检测触发条件，管理SR纹理替换，多级放大
// ============================================================================
#ifdef ICC_HAS_OPENCV

#include "render_backend.h"
#include "imgui.h"
#include <opencv2/core.hpp>
#include <string>
#include <cstdint>

/// SR 级别状态
struct SRLevelState {
    int level = 0;                  // 当前SR级别 (0=原始)
    // SR纹理覆盖的源图像区域（在SR前的纹理坐标系中）
    float uvX = 0.0f, uvY = 0.0f;   // 区域左上角 UV
    float uvW = 1.0f, uvH = 1.0f;   // 区域宽高 UV
    // SR前的 viewer 状态快照（用于回退）
    float savedScale = 1.0f;
    float savedBaseW = 0, savedBaseH = 0;
    float savedOffsetX = 0, savedOffsetY = 0;
    int savedTexW = 0, savedTexH = 0;
    // SR纹理信息
    render::TexHandle srTexHandle = render::INVALID_TEX;
    int srTexW = 0, srTexH = 0;
    std::string cacheKey;
    // SR像素缓存 (BGR uint8, 用于多级SR提取)
    cv::Mat srPixels;
};

/// SR 管理器全局状态
struct SRManager {
    bool enabled = false;           // 功能开关
    bool engineReady = false;       // 引擎是否就绪
    int currentLevel = 0;           // 当前SR级别

    // 触发检测
    double lastInteractionTime = 0; // 最后一次缩放/拖动时间
    bool triggerPending = false;    // 是否有待触发的SR

    // 当前SR状态
    SRLevelState srState;

    // 原始纹理信息（SR前的状态，用于回退）
    render::TexHandle originalTexHandle = render::INVALID_TEX;
    ImTextureID originalTextureId = 0;
    int originalTexW = 0, originalTexH = 0;
    float originalBaseW = 0, originalBaseH = 0;

    // 统计
    int totalUpscales = 0;
    double totalTimeMs = 0;
};

extern SRManager g_srManager;

/// 初始化SR管理器（程序启动时）
void initSRManager();

/// 关闭SR管理器（程序退出时）
void shutdownSRManager();

/// 图片切换时调用：清除SR状态
void onImageChangedSR();

/// 每帧更新：检测触发条件、处理完成的SR结果
void updateSR(double curTime);

/// 记录用户交互（缩放/拖动）
void notifySRInteraction(double curTime);

/// 当前是否处于SR激活状态
bool isSRActive();

/// 获取有效缩放比例（考虑SR级别）
float getEffectiveScale();

#endif // ICC_HAS_OPENCV
