#pragma once
// ============================================================================
// softbody.h — CPU 柔体物理引擎 (缩放驱动2D网格变形)
//
// 核心设计:
//   restZ = 0 (静止时完全平面, 与原图一致)
//   Verlet积分: Z在[-0.5,1.5]振荡, 初始冲量启动振荡
//   弹簧拉向Z=0, 重力∝Z (均趋于平面)
//
// 渲染: 以曲线中心为原点缩放顶点位置
//   scale = 1 + Z * bulge * (1-r)   (r=归一化半径)
//   Z>0→中心放大→纹理拉伸→果冻凸起
//   Z=0→scale=1→与原图完全一致
//   边缘r=1→scale=1→不变形
//
// 顶点格式 [renderX, renderY, 0, u, v], stride=5*sizeof(float)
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
    // 归一化半径(0=中心, 1=边缘)
    float normR;
    // 曲线中心在NDC空间
    float centerNDCX, centerNDCY;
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
