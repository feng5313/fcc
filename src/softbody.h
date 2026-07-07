#pragma once
// ============================================================================
// softbody.h — 2D Position-Based Dynamics 柔体物理引擎
//
// 对每个曲线框区域构建独立的质量-弹簧网格：
//   - 边界粒子（曲线上）：固定，跟随图像变换
//   - 内部粒子：自由，受 PBD 距离约束驱动
//   - 约束：结构（4邻）、剪切（对角）、弯曲（2步）
//
// 每帧：预测位置 → 迭代求解约束 → 更新速度 → 阻尼
// 渲染时，柔体网格叠加在主图像之上，UV 映射到正确的图像区域。
// ============================================================================

#include "imgui.h"
#include <vector>
#include <cmath>

// ---- 单个物理粒子 ----
struct SBParticle {
    ImVec2 restPos;    // 静止 XY 位置（归一化图像坐标 [0,1]²）
    ImVec2 pos;        // 当前 XY 位置
    ImVec2 prevPos;    // 上一帧 XY 位置（用于计算速度）
    float  restZ = 0;  // 静止 Z 高度（半球面隆起，0=边界，>0=中心高）
    float  z = 0;      // 当前 Z 高度
    float  prevZ = 0;  // 上一帧 Z 高度
    ImVec2 vel;        // XY 速度
    float  velZ = 0;   // Z 速度
    float invMass;     // 逆质量：0 = 固定（边界），>0 = 自由
    bool inside;       // 是否在曲线内部（用于可见性）
};

// ---- 距离约束 ----
struct SBConstraint {
    int p0, p1;        // 粒子索引
    float restLength;  // 静止长度
};

// ---- 一个曲线区域的柔体 ----
struct SoftBodyRegion {
    std::vector<SBParticle> particles;
    std::vector<SBConstraint> constraints;
    std::vector<float> vertexData;  // 交错顶点数据 [x,y,u,v] × N，用于上传 GPU
    std::vector<unsigned int> indices;

    int gridW = 0, gridH = 0;       // 局部网格尺寸
    ImVec2 bbMin, bbMax;            // 归一化包围盒
    ImVec2 centroid;                // 曲线质心
    float domeHeight = 0;           // 半球隆起高度（归一化坐标比例）
    bool valid = false;             // 是否有效（粒子数 > 0）
    unsigned int meshHandle = 0;    // 渲染后端网格句柄

    // 内部粒子索引（非固定），用于施加外力
    std::vector<int> freeIndices;

    // 同步顶点数据到 GPU 缓冲
    void syncVertexData() {
        size_t n = particles.size();
        vertexData.resize(n * 4);
        for (size_t i = 0; i < n; i++) {
            vertexData[i * 4 + 0] = particles[i].pos.x;
            vertexData[i * 4 + 1] = particles[i].pos.y;
            vertexData[i * 4 + 2] = particles[i].restPos.x;  // UV = 静止位置
            vertexData[i * 4 + 3] = particles[i].restPos.y;
        }
    }
};

// ---- 柔体模拟器（管理所有区域） ----
struct SoftBodySim {
    std::vector<SoftBodyRegion> regions;
    bool active = false;           // 是否有活跃柔体
    int iterations = 6;            // PBD 迭代次数
    float damping = 0.94f;         // 速度阻尼
    float dt = 1.0f / 60.0f;       // 固定时间步长

    // --- API ---

    /// 从曲线集重建所有柔体区域
    /// curves: 所有曲线的锚点（归一化坐标）
    /// meshDiv: 每个区域的网格细分度（如 48）
    void rebuild(const std::vector<struct BezierCurve>& curves, int meshDiv);

    /// 每帧物理更新
    /// imageVel: 图像在归一化坐标中的速度（拖拽时非零）
    /// dt: 帧时间
    void update(float dt, const ImVec2& imageVel);

    /// 在屏幕归一化坐标处施加脉冲力
    /// normPoint: 归一化图像坐标
    /// impulse: 脉冲方向和大小
    void poke(const ImVec2& normPoint, float strength);

    /// 重置所有粒子到静止位置
    void reset();

    /// 清空所有区域
    void clear() { regions.clear(); active = false; }
};

extern SoftBodySim g_softbody;

// ---- 点在多边形内测试（射线法）----
bool pointInPolygon(const ImVec2& p, const std::vector<ImVec2>& polygon);

// ---- Catmull-Rom 密集采样（用于精确的内部判定）----
std::vector<ImVec2> sampleClosedCurveDense(const std::vector<ImVec2>& anchors, int segmentsPerArc);
