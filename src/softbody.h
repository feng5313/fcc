#pragma once
// ============================================================================
// softbody.h — CPU柔体物理引擎 (XY直接变形)
//
// 参照 D:\work\softbodies 的FEM物理方法，简化为2D网格质量弹簧系统：
//   核心思想：半球形变直接编码到顶点XY位置（向外推），物理在XY空间演化
//   - 半球形: 中心向外推 → 透视凸起效果
//   - 弹簧力: 拉向半球rest位置 → dome成为稳定平衡态（静止时dome可见）
//   - 重力:   向下Y方向 → 果冻自然下垂
//   - Verlet积分: newPos = pos + (pos-prev)*damping + force
//   - PBD距离约束: 保持网格结构（阻尼振荡）
//   - 拖拽惯性: XY方向力 → 果冻晃动
//
// 顶点格式 [x, y, z, u, v], stride=5*sizeof(float)
//   x,y = NDC位置 [-1,1]（物理直接计算）
//   z   = 半球高度（仅记录，渲染时忽略）
//   u,v = 纹理坐标 [0,1]（固定不变）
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

// ---- 顶点物理状态(Verlet积分, XY空间) ----
struct SBVertexState {
    float restX, restY;      // 半球形静止XY位置(NDC, 含向外推)
    float origX, origY;      // 原始平面XY位置(NDC)
    float prevX, prevY;      // 上一帧XY位置(Verlet)
    float domeZ;             // 半球高度(仅记录)
    float invMass;           // 逆质量(0=固定)
    int   curveIdx;          // 所属曲线索引(-1=外部)
};

// ---- PBD距离约束(XY only) ----
struct SBConstraint {
    int p0, p1;
    float restLength;  // 2D静止长度(XY)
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
