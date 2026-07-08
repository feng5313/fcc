// ============================================================================
// softbody.cpp — CPU 柔体物理引擎 (缩放驱动2D网格变形)
//
// 核心设计:
//   restZ = 0 (静止完全平面, 与原图一致)
//   Verlet: Z振荡(初始冲量启动), 弹簧+重力拉回0
//   渲染: scale = 1 + Z * bulge * (1-r), 中心放大边缘不动
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS
#include "softbody.h"
#include "curve.h"
#include "config.h"
#include "log.h"

#include <algorithm>
#include <cmath>

SoftBodyDeformer g_softbody;

// ============================================================================
// 几何工具
// ============================================================================

bool pointInPolygon(float x, float y, const std::vector<ImVec2>& polygon) {
    int n = (int)polygon.size();
    if (n < 3) return false;
    bool inside = false;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        float yi = polygon[i].y, yj = polygon[j].y;
        float xi = polygon[i].x, xj = polygon[j].x;
        if ((yi > y) != (yj > y)) {
            float xIntersect = (xj - xi) * (y - yi) / (yj - yi) + xi;
            if (x < xIntersect) inside = !inside;
        }
    }
    return inside;
}

static float distToPolygon(float x, float y, const std::vector<ImVec2>& polygon) {
    float minDist2 = 1e9f;
    int n = (int)polygon.size();
    for (int i = 0, j = n - 1; i < n; j = i++) {
        float ax = polygon[j].x, ay = polygon[j].y;
        float bx = polygon[i].x, by = polygon[i].y;
        float dx = bx - ax, dy = by - ay;
        float len2 = dx * dx + dy * dy;
        if (len2 < 1e-12f) continue;
        float t = std::clamp(((x - ax) * dx + (y - ay) * dy) / len2, 0.0f, 1.0f);
        float px = ax + t * dx, py = ay + t * dy;
        float ddx = x - px, ddy = y - py;
        float d2 = ddx * ddx + ddy * ddy;
        if (d2 < minDist2) minDist2 = d2;
    }
    return sqrtf(minDist2);
}

// ============================================================================
// initFlatMesh
// ============================================================================
void SoftBodyDeformer::initFlatMesh() {
    int div = meshDiv;
    if (div < 2) return;
    vertexBuffer.resize(vertexCount * 5);
    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = (j * div + i) * 5;
            float u = (float)i / (div - 1);
            float v = (float)j / (div - 1);
            vertexBuffer[idx + 0] = u * 2.0f - 1.0f;
            vertexBuffer[idx + 1] = v * 2.0f - 1.0f;
            vertexBuffer[idx + 2] = 0.0f;
            vertexBuffer[idx + 3] = u;
            vertexBuffer[idx + 4] = v;
        }
    }
}

// ============================================================================
// computeRenderVertices — 从物理状态计算渲染顶点
//
// 2D网格变形: 以曲线中心为原点缩放顶点位置
//   scale = 1 + Z_norm * bulge * (1 - r)
//   Z=0时scale=1 → 与原图完全一致(静止无畸变)
//   Z>0时中心放大 → 纹理拉伸 → 果冻凸起
//   边缘(r=1)scale=1 → 边缘不变形
// ============================================================================
void SoftBodyDeformer::computeRenderVertices() {
    float* vb = vertexBuffer.data();
    float bulge = g_config.sbBulge;

    for (int idx : activeIndices) {
        const auto& s = states[idx];
        float* px = &vb[idx * 5 + 0];
        float* py = &vb[idx * 5 + 1];
        float* pz = &vb[idx * 5 + 2];

        // 以曲线中心为原点缩放: 中心放大, 边缘不动
        float dx = s.physX - s.centerNDCX;
        float dy = s.physY - s.centerNDCY;
        float scale = 1.0f + s.physZnorm * bulge * (1.0f - s.normR);
        *px = s.centerNDCX + dx * scale;
        *py = s.centerNDCY + dy * scale;
        *pz = 0.0f;
    }
}

// ============================================================================
// rebuild — 从曲线重建物理状态
//
// 关键设计:
//   restZ = 0 (静止时完全平面, 与原图一致)
//   physZ = 0 初始 (静止无畸变)
//   prevZ = -impulse (负值→Verlet速度向上→Z开始增大→凸起)
//   PBD约束: restLength=0 (相邻Z值趋于一致=平滑)
// ============================================================================
void SoftBodyDeformer::rebuild(int div) {
    meshDiv = div;
    vertexCount = div * div;
    states.resize(vertexCount);
    initFlatMesh();

    for (int i = 0; i < vertexCount; i++) {
        states[i].invMass = 0;
        states[i].curveIdx = -1;
        states[i].prevX = states[i].prevY = 0;
        states[i].prevZnorm = 0;
        states[i].physX = states[i].physY = 0;
        states[i].physZnorm = 0;
        states[i].restZnorm = 0;
        states[i].normR = 0;
        states[i].centerNDCX = 0;
        states[i].centerNDCY = 0;
    }
    activeIndices.clear();

    if (curves.empty()) {
        active = false;
        constraints.clear();
        return;
    }

    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            float u = (float)i / (div - 1);
            float v = (float)j / (div - 1);
            float ndcX = u * 2.0f - 1.0f;
            float ndcY = v * 2.0f - 1.0f;

            for (int ci = 0; ci < (int)curves.size(); ci++) {
                const auto& curve = curves[ci];
                if (u < curve.bbMin.x || u > curve.bbMax.x ||
                    v < curve.bbMin.y || v > curve.bbMax.y)
                    continue;

                if (!pointInPolygon(u, v, curve.densePath))
                    continue;

                float du = u - curve.centroid.x;
                float dv = v - curve.centroid.y;
                float rx2 = curve.radiusX * curve.radiusX;
                float ry2 = curve.radiusY * curve.radiusY;
                if (rx2 < 1e-8f || ry2 < 1e-8f) break;
                float r2 = (du * du) / rx2 + (dv * dv) / ry2;
                float r = sqrtf(std::min(r2, 1.0f));

                float distB = distToPolygon(u, v, curve.densePath);
                float refR = std::min(curve.radiusX, curve.radiusY);
                float edgeRatio = std::min(distB / refR, 1.0f);

                auto& s = states[idx];
                s.origX = ndcX;
                s.origY = ndcY;
                s.restX = ndcX;
                s.restY = ndcY;
                s.normR = r;                                       // 归一化半径
                s.centerNDCX = curve.centerNDC.x;                  // 曲线中心NDC
                s.centerNDCY = curve.centerNDC.y;
                s.curveIdx = ci;

                // 静止状态: Z=0 (完全平面, 与原图一致)
                s.physX = ndcX;
                s.physY = ndcY;
                s.physZnorm = 0.0f;
                s.restZnorm = 0.0f;

                // 边缘固定(invMass=0), 内部可变形
                if (edgeRatio < 0.04f) {
                    s.invMass = 0;  // 边缘锁死
                } else {
                    s.invMass = std::min(edgeRatio * 1.5f, 0.5f);
                }

                // 初始冲量: prevZ < physZ → Verlet速度=physZ-prevZ > 0 → Z向上
                float impulse = g_config.sbInitialImpulse;
                s.prevX = s.physX;
                s.prevY = s.physY;
                s.prevZnorm = s.physZnorm - impulse;  // 负值=向上速度

                activeIndices.push_back(idx);
                break;
            }
        }
    }

    // PBD约束: restLength=0 (相邻Z趋于一致=平滑曲面)
    constraints.clear();
    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            if (states[idx].invMass <= 0) continue;

            auto addCon = [&](int i2, int j2) {
                if (i2 < 0 || i2 >= div || j2 < 0 || j2 >= div) return;
                int idx2 = j2 * div + i2;
                if (states[idx2].invMass <= 0) return;
                constraints.push_back({idx, idx2, 0.0f});  // restLength=0
            };

            addCon(i + 1, j);
            addCon(i, j + 1);
            addCon(i + 1, j + 1);
            addCon(i - 1, j + 1);
        }
    }

    active = !constraints.empty();
    computeRenderVertices();
    dbgPrint("[柔体] rebuild: div=%d, 曲线=%zu, 活跃顶点=%zu, 约束=%zu\n",
             div, curves.size(), activeIndices.size(), constraints.size());
}

// ============================================================================
// setCurves
// ============================================================================
void SoftBodyDeformer::setCurves(const std::vector<BezierCurve>& inCurves) {
    curves.clear();
    for (const auto& c : inCurves) {
        if (c.anchors.size() < 3) continue;
        SoftBodyCurve sc;
        sc.densePath = sampleClosedCurve(c.anchors, 16);

        sc.bbMin = ImVec2(1e9f, 1e9f);
        sc.bbMax = ImVec2(-1e9f, -1e9f);
        sc.centroid = ImVec2(0, 0);
        for (const auto& a : c.anchors) {
            sc.bbMin.x = std::min(sc.bbMin.x, a.x);
            sc.bbMax.x = std::max(sc.bbMax.x, a.x);
            sc.bbMin.y = std::min(sc.bbMin.y, a.y);
            sc.bbMax.y = std::max(sc.bbMax.y, a.y);
            sc.centroid.x += a.x;
            sc.centroid.y += a.y;
        }
        int n = (int)c.anchors.size();
        sc.centroid.x /= n;
        sc.centroid.y /= n;

        float bbW = sc.bbMax.x - sc.bbMin.x;
        float bbH = sc.bbMax.y - sc.bbMin.y;
        sc.radiusX = bbW * 0.5f;
        sc.radiusY = bbH * 0.5f;
        sc.domeHeight = std::max(sc.radiusX, sc.radiusY) * g_config.sbDomeRatio;
        sc.centerNDC = ImVec2(sc.centroid.x * 2.0f - 1.0f,
                              sc.centroid.y * 2.0f - 1.0f);

        curves.push_back(std::move(sc));
    }
}

// ============================================================================
// update — Verlet积分 + PBD约束
//
// 弹簧拉向rest=0(平面), 初始冲量提供向上速度→Z振荡
// Z>0: bulge凸起, Z<0: compress压缩, 最终趋于0(平面)
// ============================================================================
void SoftBodyDeformer::update(float frameDt, float imageVelX, float imageVelY) {
    if (!active || meshDiv < 2) {
        initFlatMesh();
        return;
    }

    const int SUBSTEPS = 3;
    float subDt = 1.0f / SUBSTEPS;
    float subDamping = std::pow(g_config.sbDamping, 1.0f / SUBSTEPS);

    float damping = subDamping;
    float gravity = g_config.sbGravity;
    int iterations = g_config.sbIterations;
    float stiffness = g_config.sbStiffness;
    float springK = g_config.sbSpringK;

    for (int step = 0; step < SUBSTEPS; step++) {
        // ================================================================
        // 步骤1: Verlet积分
        // ================================================================
        for (int idx : activeIndices) {
            if (states[idx].invMass <= 0) continue;

            auto& s = states[idx];

            float velX = (s.physX - s.prevX) * damping;
            float velY = (s.physY - s.prevY) * damping;
            float velZ = (s.physZnorm - s.prevZnorm) * damping;

            // 弹簧力: 拉向rest(=0, 平面)
            velX += (s.restX - s.physX) * springK * subDt;
            velY += (s.restY - s.physY) * springK * subDt;
            velZ += (s.restZnorm - s.physZnorm) * springK * subDt;

            // 重力: ∝ Z (Z>0时下拉, Z<0时上推 → 振荡阻尼)
            velZ -= gravity * s.physZnorm * subDt;

            // 拖拽惯性
            velX -= imageVelX * g_config.sbDragInfluence * subDt;
            velY -= imageVelY * g_config.sbDragInfluence * subDt;

            s.prevX = s.physX;
            s.prevY = s.physY;
            s.prevZnorm = s.physZnorm;

            s.physX += velX;
            s.physY += velY;
            s.physZnorm += velZ;

            // Z允许负值(压缩), 但限制范围
            if (s.physZnorm < -0.5f) s.physZnorm = -0.5f;
            if (s.physZnorm > 1.5f) s.physZnorm = 1.5f;
        }

        // ================================================================
        // 步骤2: PBD约束 (相邻Z趋于一致=平滑曲面)
        // ================================================================
        for (int iter = 0; iter < iterations; iter++) {
            for (const auto& c : constraints) {
                auto& sa = states[c.p0];
                auto& sb = states[c.p1];

                float curDiff = sb.physZnorm - sa.physZnorm;
                float correction = (curDiff - c.restLength) * stiffness;

                float wSum = sa.invMass + sb.invMass;
                if (wSum < 1e-8f) continue;
                float wa = sa.invMass / wSum;
                float wb = sb.invMass / wSum;

                sa.physZnorm += correction * wa;
                sb.physZnorm -= correction * wb;
            }
        }
    }

    // ================================================================
    // 步骤3: NaN保护 + 渲染顶点计算
    // ================================================================
    for (int idx : activeIndices) {
        auto& s = states[idx];
        if (!std::isfinite(s.physX)) { s.physX = s.restX; s.prevX = s.restX; }
        if (!std::isfinite(s.physY)) { s.physY = s.restY; s.prevY = s.restY; }
        if (!std::isfinite(s.physZnorm)) { s.physZnorm = 0; s.prevZnorm = 0; }
        if (s.physZnorm < -0.5f) s.physZnorm = -0.5f;
        if (s.physZnorm > 1.5f) s.physZnorm = 1.5f;
    }

    computeRenderVertices();

    static int s_dbgCount = 0;
    if (s_dbgCount++ % 60 == 0) {
        float maxDisp = maxDisplacement();
        float centerZ = 0; int zCount = 0;
        for (int idx : activeIndices) {
            if (states[idx].physZnorm != 0.0f) { centerZ += states[idx].physZnorm; zCount++; }
        }
        if (zCount > 0) centerZ /= zCount;
        dbgPrint("[柔体DBG] maxDisp=%.5f avgZ=%.4f bulge=%.2f active=%zu\n",
                 maxDisp, centerZ, g_config.sbBulge, activeIndices.size());
    }
}

// ============================================================================
// poke — 点击施加冲量(压Z)
// ============================================================================
void SoftBodyDeformer::poke(float normU, float normV, float strength) {
    if (!active || strength <= 0) return;
    strength = g_config.sbPokeStrength * strength;

    for (int idx : activeIndices) {
        auto& s = states[idx];
        float u = vertexBuffer[idx * 5 + 3];
        float v = vertexBuffer[idx * 5 + 4];
        float du = u - normU, dv = v - normV;
        float dist = sqrtf(du * du + dv * dv);
        if (dist < 1e-6f) continue;

        float radius = 0.15f;
        float falloff = expf(-(dist * dist) / (radius * radius * 0.5f));
        // 压Z(归一化空间)
        s.prevZnorm += strength * falloff;
        s.prevX += (du / dist) * strength * falloff * 0.3f;
        s.prevY += (dv / dist) * strength * falloff * 0.3f;
    }
}

// ============================================================================
// reset
// ============================================================================
void SoftBodyDeformer::reset() {
    if (meshDiv < 2) return;
    for (int idx : activeIndices) {
        auto& s = states[idx];
        s.physX = s.restX;
        s.physY = s.restY;
        s.physZnorm = s.restZnorm;
        s.prevX = s.restX;
        s.prevY = s.restY;
        s.prevZnorm = s.restZnorm;
    }
    computeRenderVertices();
}

// ============================================================================
// clear
// ============================================================================
void SoftBodyDeformer::clear() {
    curves.clear();
    constraints.clear();
    activeIndices.clear();
    active = false;
    if (meshDiv > 0) {
        for (auto& s : states) {
            s.invMass = 0;
            s.curveIdx = -1;
        }
        initFlatMesh();
    }
}

// ============================================================================
// maxDisplacement
// ============================================================================
float SoftBodyDeformer::maxDisplacement() const {
    float maxD = 0;
    for (int idx : activeIndices) {
        const auto& s = states[idx];
        float dx = s.physX - s.restX;
        float dy = s.physY - s.restY;
        float dz = s.physZnorm;
        if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz)) continue;
        float d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d > maxD) maxD = d;
    }
    return maxD;
}
