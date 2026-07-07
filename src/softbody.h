#pragma once
// ============================================================================
// softbody.h — 直接操作图片网格顶点的柔体变形器
//
// 不创建额外Mesh！直接修改图片渲染网格(1024×1024)的顶点数据。
// 每帧遍历网格顶点，UV落在曲线内的：
//   - 设置z=半球凸起高度
//   - 应用PBD物理约束（重力下垂、弹性回复、果冻振荡）
//
// 顶点格式 [x, y, z, u, v], stride=5*sizeof(float)
//   x,y = NDC位置 [-1,1]，会被物理变形
//   z   = 半球高度，凸起+光照
//   u,v = 纹理坐标 [0,1]，对应曲线的归一化坐标
// ============================================================================

#include "imgui.h"
#include <vector>
#include <cmath>

// ---- 曲线区域信息（每条曲线一个）----
struct SoftBodyCurve {
    std::vector<ImVec2> densePath;  // 密集采样的曲线轮廓
    ImVec2 bbMin, bbMax;            // 包围盒（归一化坐标）
    ImVec2 centroid;                // 质心
    float domeHeight = 0;           // 半球高度
};

// ---- 顶点物理状态（映射到图片网格顶点）----
struct SBVertexState {
    float restX, restY;    // 静止位置（NDC [-1,1]）
    float restZ;           // 静止Z高度
    float prevX, prevY;    // 上一帧位置（用于速度更新）
    float velX, velY;      // XY速度
    float velZ;            // Z速度
    float invMass;         // 逆质量（0=固定/外部）
};

// ---- PBD距离约束 ----
struct SBConstraint {
    int p0, p1;       // 顶点索引（在gridVertexStates中）
    float restLength;  // 3D静止长度
};

// ============================================================================
// 柔体变形器
// ============================================================================
struct SoftBodyDeformer {
    // 网格信息
    int meshDiv = 0;         // 网格细分数（如1024）
    int vertexCount = 0;     // 总顶点数 = meshDiv²

    // 曲线区域
    std::vector<SoftBodyCurve> curves;
    bool active = false;     // 是否有活跃的柔体

    // 每顶点状态（与网格顶点一一对应）
    std::vector<SBVertexState> states;

    // 约束（只包含曲线内部相邻顶点）
    std::vector<SBConstraint> constraints;

    // 工作缓冲：当前帧的变形后顶点数据
    std::vector<float> vertexBuffer;  // [x,y,z,u,v] * vertexCount

    // --- API ---

    /// 从曲线集重建柔体（初始化网格顶点状态）
    /// meshDiv: 图片网格细分数
    void rebuild(int meshDiv);

    /// 设置曲线数据（触发重建）
    void setCurves(const std::vector<struct BezierCurve>& inCurves);

    /// 物理步进：PBD求解，修改vertexBuffer
    /// dt: 帧时间, imageVel: 拖拽惯性
    void update(float dt, float imageVelX, float imageVelY);

    /// 戳刺效果
    void poke(float normU, float normV, float strength);

    /// 重置到静止状态
    void reset();

    /// 清理
    void clear();

    /// 初始化vertexBuffer为平面网格（无变形）
    void initFlatMesh();

    /// 获取最大位移（用于调试/测试）
    float maxDisplacement() const;
};

extern SoftBodyDeformer g_softbody;

// 辅助函数
bool pointInPolygon(float x, float y, const std::vector<ImVec2>& polygon);
