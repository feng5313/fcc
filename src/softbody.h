#pragma once
// ============================================================================
// softbody.h — CPU Verlet+PBD柔体物理引擎
//
// 参照 D:\work\softbodies 的FEM物理方法，简化为2D网格质量弹簧系统：
//   - Verlet积分: newPos = pos + (pos-prev)*damping + accel*dt²
//   - PBD距离约束: 保持网格形状
//   - 重力: Z方向下拉(半球下垂)
//   - 拖拽惯性: XY方向力(果冻晃动)
//
// 顶点格式 [x, y, z, u, v], stride=5*sizeof(float)
//   x,y = NDC位置 [-1,1]
//   z   = 半球高度 (物理模拟，正数=凸起)
//   u,v = 纹理坐标 [0,1]
// ============================================================================

#include "imgui.h"
#include <vector>
#include <cmath>

// ---- 曲线区域信息 ----
struct SoftBodyCurve {
    std::vector<ImVec2> densePath;  // 密集采样轮廓
    ImVec2 bbMin, bbMax;
    ImVec2 centroid;
    float domeHeight = 0;
    float radiusX = 0, radiusY = 0;  // 椭圆半径(UV空间)
};

// ---- 顶点物理状态(Verlet积分) ----
struct SBVertexState {
    float restX, restY;     // 静止XY位置(NDC)
    float restZ;            // 静止Z高度(半球)
    float prevX, prevY, prevZ;  // 上一帧位置(Verlet)
    float invMass;          // 逆质量(0=固定)
    int   curveIdx;         // 所属曲线索引(-1=外部)
};

// ---- PBD距离约束 ----
struct SBConstraint {
    int p0, p1;
    float restLength;  // 3D静止长度
};

// ============================================================================
// 柔体变形器
// ============================================================================
struct SoftBodyDeformer {
    int meshDiv = 0;
    int vertexCount = 0;

    std::vector<SoftBodyCurve> curves;
    bool active = false;

    std::vector<SBVertexState> states;
    std::vector<SBConstraint> constraints;
    std::vector<int> activeIndices;  // 活跃顶点索引(避免遍历全部)

    // 顶点缓冲 [x,y,z,u,v]*vertexCount — 直接上传GPU
    std::vector<float> vertexBuffer;

    // --- API ---
    void rebuild(int meshDiv);
    void setCurves(const std::vector<struct BezierCurve>& inCurves);
    void update(float dt, float imageVelX, float imageVelY);
    void poke(float normU, float normV, float strength);
    void reset();
    void clear();
    void initFlatMesh();
    float maxDisplacement() const;
};

extern SoftBodyDeformer g_softbody;

bool pointInPolygon(float x, float y, const std::vector<ImVec2>& polygon);
