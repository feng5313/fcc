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

    // 柔体物理 — 质点-弹簧模型 (SI单位)
    float sbGravity = 9.8f;          // 重力加速度(m/s²): 固定9.8
    float sbScale = 0.15f;           // 物理缩放: 1 NDC = 此值米 (图片宽2NDC=30cm)
    float sbMass = 0.05f;            // 每个顶点质量: 较轻=更容易变形
    int   sbMeshDivisions = 256;
    int   sbIterations = 4;           // PBD约束迭代: 保持相邻质点间距
    float sbDamping = 0.995f;         // Verlet速度保留(0.95=快衰减, 0.999=持续振荡)
    float sbPokeStrength = 0.005f;    // 戳刺力度(m)
    float sbStiffness = 0.3f;         // PBD约束刚度(0~1)
    float sbDragInfluence = 2.0f;     // 拖拽惯性(m/s²)


    void load(const std::string& path);
    void save(const std::string& path) const;

    // 热重载：如果 ini 文件被修改，则自动重新加载
    // configPath: ini 文件路径
    // 返回 true 如果发生了重载
    bool hotReload(const std::string& configPath);
};

extern IccConfig g_config;
