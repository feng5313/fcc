#pragma once

#include <string>

struct IccConfig {
    // 图像显示
    int preloadCount = 20;          // 后台预加载数量
    float fitMargin = 0.1f;         // 适配屏幕时的边距比例（0.1 = 90% 屏幕）

    // 缩放
    float minScale = 0.1f;
    float maxScale = 10.0f;
    float zoomSpeedFactor = 1.03f;  // 键盘缩放速度倍率
    float wheelZoomFactor = 1.05f;  // 滚轮缩放步进（小值更平滑）
    float keyboardZoomFactor = 1.2f;// 键盘缩放步进

    // 阴影
    float shadowBlur = 28.0f;
    float shadowOpacity = 0.36f;
    float shadowSpread = 24.0f;

    // 交互
    int clickThresholdMs = 500;     // 点击检测阈值（毫秒）
    float dragThreshold = 3.0f;     // 拖拽检测阈值（像素）

    // UI
    int infoBarDurationMs = 500;    // 信息栏可见持续时间（毫秒）
    float zoomAnimDuration = 0.15f; // 平滑缩放动画时长（秒）

    // 窗口
    bool alwaysOnTop = true;        // 窗口始终置顶

    // 小图跳过阈值（跳过小于当前图 50% 的图片）
    float smallImageSkipRatio = 0.5f;

    // 贝塞尔曲线覆盖层
    int bezierControlPoints = 8;     // 每条曲线的控制点数量
    float bezierHandleRadius = 10.0f; // 控制点抓取半径（屏幕像素）


    void load(const std::string& path);
    void save(const std::string& path) const;
};

extern IccConfig g_config;
