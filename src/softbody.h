#pragma once
// ============================================================================
// softbody.h — CPU 3D柔体物理引擎 (Z驱动透视变形)
//
// 参照 D:\work\softbodies 的Verlet积分方法，核心改进：
//   物理在真正的3D空间演化，Z(高度)是主要物理变量：
//   - restZ = domeHeight * sqrt(1 - r²)  (半球形静止高度)
//   - 弹簧力拉向rest位置 → dome成为稳定平衡态
//   - 重力拉Z向下 → 果冻下垂塌缩
//   - Verlet: vel = (pos - prev) * damping + forces
//   - PBD: 3D距离约束维持网格结构
//
// 渲染：每帧从物理XYZ计算透视位移
//   renderX = physX + (physX - centerNDC.x) * physZ * perspectiveK
//   renderY = physY + (physY - centerNDC.y) * physZ * perspectiveK
//   → Z越高，顶点越向外扩展 → 真实3D凸起效果
//
// 顶点格式 [renderX, renderY, physZ, u, v], stride=5*sizeof(float)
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
    ImVec2 centerNDC;               // 中心在NDC空间
};

// ---- 顶点物理状态(3D Verlet积分) ----
struct SBVertexState {
    // 原始平面位置(NDC)
    float origX, origY;
    // 静止位置(rest): XY=平面, Z=半球高度
    float restX, restY, restZ;
    // 当前物理位置(3D)
    float physX, physY, physZ;
    // 上一帧位置(Verlet积分)
    float prevX, prevY, prevZ;
    // 逆质量(0=固定)
    float invMass;
    // 所属曲线索引(-1=外部)
    int   curveIdx;
    // 从曲线中心的方向(预计算, 用于透视位移)
    float dirX, dirY;
    // 最大半球高度(此顶点的)
    float domeMaxZ;
};

// ---- PBD距离约束(3D) ----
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
    std::vector<int> activeIndices;  // 活跃顶点索引

    // 顶点缓冲 [renderX,renderY,physZ,u,v]*vertexCount — 直接上传GPU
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
    // 从物理XYZ计算渲染XY(透视位移)
    void computeRenderVertices();
};

extern SoftBodyDeformer g_softbody;

bool pointInPolygon(float x, float y, const std::vector<ImVec2>& polygon);
