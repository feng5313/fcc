// ============================================================================
// softbody.cpp — CPU 3D柔体物理引擎 (归一化Z驱动透视变形)
//
// 参照 D:\work\softbodies 的Verlet积分方法:
//   velocity = (position - prevPosition) * damping + forces
//   position += velocity
//
// Z物理在归一化[0,1]空间运算，避免NDC尺度不匹配：
//   1. restZ_norm = sqrt(1-r²) ∈ [0,1] (半球比例)
//   2. 弹簧力: 拉向restZ_norm → 维持dome形状
//   3. 重力: ∝ Z_norm (平面零重力)
//   4. PBD: 3D距离约束 (Z在归一化空间，XY在NDC空间)
//   5. 渲染: actualZ = Z_norm * domeMaxZ, 透视位移 = dir * actualZ * K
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
// 2D网格变形: 顶点沿径向(从曲线中心向外)位移, 位移量∝Z_norm * curveRadius
// → 曲线区域中心纹理被放大 → 果冻凸起效果
// 位移量与曲线半径成正比, 保证不同大小曲线的变形比例一致
// ============================================================================
void SoftBodyDeformer::computeRenderVertices() {
    float* vb = vertexBuffer.data();
    float bulge = g_config.sbBulge;

    for (int idx : activeIndices) {
        const auto& s = states[idx];
        float* px = &vb[idx * 5 + 0];
        float* py = &vb[idx * 5 + 1];
        float* pz = &vb[idx * 5 + 2];

        // 径向位移: 位移量 = Z_norm * bulge * curveRadius(NDC)
        // bulge直接是曲线半径的比例: bulge=0.3 → 最大位移=30%曲线半径
        float displacement = s.physZnorm * bulge * s.curveRadius;
        *px = s.physX + s.dirX * displacement;
        *py = s.physY + s.dirY * displacement;
        *pz = 0.0f;  // 纯2D变形, 不需要Z
    }
}

// ============================================================================
// rebuild — 从曲线重建3D物理状态 (Z归一化)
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
        states[i].domeMaxZ = 0;
        states[i].dirX = states[i].dirY = 0;
        states[i].curveRadius = 0;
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

                // 归一化半球高度: z_norm = sqrt(1-r²) ∈ [0,1]
                float zNorm = sqrtf(std::max(0.0f, 1.0f - r * r));
                float domeMaxZ = curve.domeHeight;  // NDC空间最大Z

                // 从曲线中心的归一化方向(单位向量)
                float dirLen = sqrtf(du * du + dv * dv);
                float dirX = dirLen > 1e-8f ? (du / dirLen) : 0;
                float dirY = dirLen > 1e-8f ? (dv / dirLen) : 0;

                float distB = distToPolygon(u, v, curve.densePath);
                float refR = std::min(curve.radiusX, curve.radiusY);
                float edgeRatio = std::min(distB / refR, 1.0f);

                auto& s = states[idx];
                s.origX = ndcX;
                s.origY = ndcY;
                s.restX = ndcX;
                s.restY = ndcY;
                s.restZnorm = zNorm;       // 归一化rest
                s.domeMaxZ = domeMaxZ;     // NDC最大Z
                s.dirX = dirX;
                s.dirY = dirY;
                s.curveRadius = std::min(curve.radiusX, curve.radiusY) * 2.0f;  // UV→NDC
                s.curveIdx = ci;

                s.physX = ndcX;
                s.physY = ndcY;
                s.physZnorm = zNorm;       // 初始=rest

                // 高质量(低invMass): 果冻重→振荡慢→变形大
                if (edgeRatio < 0.06f) {
                    s.invMass = 0;
                } else {
                    s.invMass = std::min(edgeRatio * 1.0f, 0.4f);  // 最大0.4=重质量
                }

                // 初始冲量: prevZnorm > physZnorm → Z速度向下(压扁)
                float impulseFactor = g_config.sbInitialImpulse;
                s.prevX = s.physX;
                s.prevY = s.physY;
                s.prevZnorm = s.physZnorm + s.physZnorm * impulseFactor;

                activeIndices.push_back(idx);
                break;
            }
        }
    }

    // 构建约束 — 只约束Znorm（相邻顶点的Z差值）
    constraints.clear();
    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            if (states[idx].invMass <= 0) continue;

            auto addCon = [&](int i2, int j2) {
                if (i2 < 0 || i2 >= div || j2 < 0 || j2 >= div) return;
                int idx2 = j2 * div + i2;
                if (states[idx2].invMass <= 0) return;
                // restLength = Znorm的差值
                float dz = states[idx2].restZnorm - states[idx].restZnorm;
                constraints.push_back({idx, idx2, dz});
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
// update — 3D Verlet积分 + PBD约束 (Z归一化)
//
// 平衡态分析 (归一化空间):
//   (1 - z_eq) * springK = gravity * z_eq
//   z_eq = springK / (springK + gravity)
//   springK=0.15, gravity=0.08 → z_eq = 0.65 (dome保持65%高度!)
// ============================================================================
void SoftBodyDeformer::update(float frameDt, float imageVelX, float imageVelY) {
    if (!active || meshDiv < 2) {
        initFlatMesh();
        return;
    }

    // 子步进: 每帧分3步, 提高物理稳定性
    const int SUBSTEPS = 3;
    float subDt = 1.0f / SUBSTEPS;
    // 每子步的阻尼 = total_damping^(1/N), 避免过度阻尼
    float subDamping = std::pow(g_config.sbDamping, 1.0f / SUBSTEPS);

    float damping = subDamping;
    float gravity = g_config.sbGravity;
    int iterations = g_config.sbIterations;
    float stiffness = g_config.sbStiffness;
    float springK = g_config.sbSpringK;

    for (int step = 0; step < SUBSTEPS; step++) {
        // ================================================================
        // 步骤1: 3D Verlet积分 (Z归一化)
        // ================================================================
        for (int idx : activeIndices) {
            if (states[idx].invMass <= 0) continue;

            auto& s = states[idx];

            float velX = (s.physX - s.prevX) * damping;
            float velY = (s.physY - s.prevY) * damping;
            float velZ = (s.physZnorm - s.prevZnorm) * damping;

            // 弹簧力: XY拉向平面, Z拉向rest(半球形)
            velX += (s.restX - s.physX) * springK * subDt;
            velY += (s.restY - s.physY) * springK * subDt;
            velZ += (s.restZnorm - s.physZnorm) * springK * subDt;

            // 重力: ∝ Z_norm (平面零重力, 完全膨胀最大)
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

            if (s.physZnorm < 0) s.physZnorm = 0;
            if (s.physZnorm > 1.2f) s.physZnorm = 1.2f;
        }

        // ================================================================
        // 步骤2: PBD约束 (仅Znorm空间, 保持相邻Z差值)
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
        if (!std::isfinite(s.physZnorm)) { s.physZnorm = s.restZnorm; s.prevZnorm = s.restZnorm; }
        if (s.physZnorm < 0) s.physZnorm = 0;
        if (s.physZnorm > 1.2f) s.physZnorm = 1.2f;
    }

    computeRenderVertices();

    static int s_dbgCount = 0;
    if (s_dbgCount++ % 60 == 0) {
        float maxDisp = maxDisplacement();
        // 采样中心顶点的physZ
        float centerZ = 0; int zCount = 0;
        for (int idx : activeIndices) {
            if (states[idx].physZnorm > 0.01f) { centerZ += states[idx].physZnorm; zCount++; }
        }
        if (zCount > 0) centerZ /= zCount;
        dbgPrint("[柔体DBG] maxDisp=%.5f avgZ=%.4f bulge=%.2f domeMaxZ(target)=%.4f active=%zu\n",
                 maxDisp, centerZ, g_config.sbBulge,
                 activeIndices.empty() ? 0 : states[activeIndices[0]].domeMaxZ,
                 activeIndices.size());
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
        float dzNorm = s.physZnorm - s.restZnorm;
        float dzActual = dzNorm * s.domeMaxZ;
        if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dzActual)) continue;
        float d = sqrtf(dx * dx + dy * dy + dzActual * dzActual);
        if (d > maxD) maxD = d;
    }
    return maxD;
}
