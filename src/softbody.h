#pragma once
// ============================================================================
// softbody.h — CPU 3D柔体物理引擎 (归一化Z驱动透视变形)
//
// 参照 D:\work\softbodies 的Verlet积分方法:
//   velocity = (position - prevPosition) * damping + forces
//   position += velocity
//
// 核心设计：Z物理在归一化[0,1]空间运算
//   - physZ ∈ [0,1]: 0=平面, 1=完整dome高度
//   - restZ_norm = 1.0 (完整半球形)
//   - 弹簧力拉向Z=1.0, 重力∝Z_norm(平面零重力)
//   - 平衡态: z_eq = springK/(springK+gravity) → dome保持>50%
//
// 渲染：纯2D网格变形（无透视作弊）
//   displacement = physZnorm * bulge * curveRadius * 0.12
//   renderXY = physXY + dir * displacement
//   → Z_norm越高顶点越向外扩展 → 曲线区域中心纹理放大 → 果冻凸起
//
// 顶点格式 [renderX, renderY, physZ_norm*domeMaxZ, u, v], stride=5*sizeof(float)
// ============================================================================

#include "imgui.h"
#include <vector>
#include <cmath>

// ---- 曲线区域信息 ----
struct SoftBodyCurve {
    std::vector<ImVec2> densePath;  // 密集采样轮廓
    ImVec2 bbMin, bbMax;
    ImVec2 centroid;
    float domeHeight = 0;           // NDC空间dome高度
    float radiusX = 0, radiusY = 0; // 椭圆半径(UV空间)
    ImVec2 centerNDC;               // 中心在NDC空间
};

// ---- 顶点物理状态(3D Verlet积分, Z归一化) ----
struct SBVertexState {
    // 原始平面位置(NDC)
    float origX, origY;
    // 静止位置: XY=平面, Z_norm=半球比例[0,1]
    float restX, restY;
    float restZnorm;        // rest Z归一化值(sqrt(1-r²))
    // 当前物理位置: XY=NDC, Z_norm=[0,1]
    float physX, physY;
    float physZnorm;        // 当前Z归一化值
    // 上一帧位置(Verlet)
    float prevX, prevY;
    float prevZnorm;
    // 逆质量(0=固定)
    float invMass;
    // 所属曲线索引(-1=外部)
    int   curveIdx;
    // 从曲线中心的方向(预计算, 用于径向位移)
    float dirX, dirY;
    // 曲线最小半径(NDC空间, 用于位移缩放)
    float curveRadius;
    // 此顶点的最大dome高度(NDC空间, 用于渲染转换)
    float domeMaxZ;
};

// ---- PBD距离约束(Z归一化空间, 仅约束Z) ----
struct SBConstraint {
    int p0, p1;
    float restLength;  // Z方向的静止差值(zNorm)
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
    std::vector<int> activeIndices;

    // 顶点缓冲 [renderX,renderY,actualZ,u,v]*vertexCount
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
    void computeRenderVertices();
};

extern SoftBodyDeformer g_softbody;

bool pointInPolygon(float x, float y, const std::vector<ImVec2>& polygon);
