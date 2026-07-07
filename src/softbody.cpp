// ============================================================================
// softbody.cpp — CPU Verlet+PBD柔体物理引擎
//
// 参照 D:\work\softbodies 的物理方法:
//   velocity = (position - prevPosition) / dt + gravity * dt
//   position += velocity * dt * damping
//
// 简化为2D网格质量弹簧系统:
//   1. 曲线区域内顶点初始化为半球形状(z = H*sqrt(1-r²))
//   2. 边界顶点固定(invMass=0), 内部自由(invMass=1)
//   3. Verlet积分 + PBD约束 → 重力下垂+果冻振荡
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
// rebuild — 从曲线重建物理状态
// ============================================================================
void SoftBodyDeformer::rebuild(int div) {
    meshDiv = div;
    vertexCount = div * div;
    states.resize(vertexCount);
    initFlatMesh();

    // 初始化所有顶点为外部/固定
    for (int i = 0; i < vertexCount; i++) {
        states[i].invMass = 0;
        states[i].curveIdx = -1;
        states[i].prevX = states[i].prevY = states[i].prevZ = 0;
    }
    activeIndices.clear();

    if (curves.empty()) {
        active = false;
        constraints.clear();
        return;
    }

    // 遍历网格顶点，判断是否在曲线内
    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            float u = (float)i / (div - 1);
            float v = (float)j / (div - 1);

            for (int ci = 0; ci < (int)curves.size(); ci++) {
                const auto& curve = curves[ci];
                if (u < curve.bbMin.x || u > curve.bbMax.x ||
                    v < curve.bbMin.y || v > curve.bbMax.y)
                    continue;

                if (!pointInPolygon(u, v, curve.densePath))
                    continue;

                // 在曲线内！计算半球形状
                float du = u - curve.centroid.x;
                float dv = v - curve.centroid.y;
                float rx2 = curve.radiusX * curve.radiusX;
                float ry2 = curve.radiusY * curve.radiusY;
                if (rx2 < 1e-8f || ry2 < 1e-8f) break;
                float r2 = (du * du) / rx2 + (dv * dv) / ry2;
                float r = sqrtf(std::min(r2, 1.0f));

                // 真半球: z = H * sqrt(1 - r²)
                float z = curve.domeHeight * sqrtf(std::max(0.0f, 1.0f - r * r));

                // 距边界距离 → 边界固定权重
                float distB = distToPolygon(u, v, curve.densePath);
                float refR = std::min(curve.radiusX, curve.radiusY);
                float edgeRatio = std::min(distB / refR, 1.0f);

                float ndcX = u * 2.0f - 1.0f;
                float ndcY = v * 2.0f - 1.0f;

                states[idx].restX = ndcX;
                states[idx].restY = ndcY;
                states[idx].restZ = z;
                states[idx].curveIdx = ci;

                // 边界渐变: 接近边界的顶点质量增大(更稳定)
                // edgeRatio=0(边界) → invMass=0(固定)
                // edgeRatio=1(中心) → invMass=1(自由)
                if (edgeRatio < 0.08f) {
                    states[idx].invMass = 0;  // 边界固定
                } else {
                    states[idx].invMass = std::min(edgeRatio * 2.0f, 1.0f);
                }

                // 初始位置 = 半球形状
                vertexBuffer[idx * 5 + 0] = ndcX;
                vertexBuffer[idx * 5 + 1] = ndcY;
                vertexBuffer[idx * 5 + 2] = z;

                // Verlet初始: 给一个适度的初始"弹开"速度
                // prevZ略高于z → 初始向下速度 → 下垂后弹回 → 果冻振荡
                states[idx].prevX = ndcX;
                states[idx].prevY = ndcY;
                float initImpulse = std::max(edgeRatio, 0.1f);  // 中心初始速度最大
                states[idx].prevZ = z + z * initImpulse * 0.2f;

                activeIndices.push_back(idx);
                break;
            }
        }
    }

    // 构建约束 (4邻 + 对角)
    constraints.clear();
    float cellSize = 2.0f / (div - 1);
    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            if (states[idx].invMass <= 0) continue;

            auto addCon = [&](int i2, int j2) {
                if (i2 < 0 || i2 >= div || j2 < 0 || j2 >= div) return;
                int idx2 = j2 * div + i2;
                if (states[idx2].invMass <= 0) return;
                float dx = (float)(i2 - i) * cellSize;
                float dy = (float)(j2 - j) * cellSize;
                float dz = states[idx2].restZ - states[idx].restZ;
                constraints.push_back({idx, idx2, sqrtf(dx * dx + dy * dy + dz * dz)});
            };

            addCon(i + 1, j);      // 右
            addCon(i, j + 1);      // 下
            addCon(i + 1, j + 1);  // 对角
            addCon(i - 1, j + 1);  // 反对角
        }
    }

    active = !constraints.empty();
    dbgPrint("[柔体] rebuild: div=%d, 曲线=%zu, 活跃顶点=%zu, 约束=%zu\n",
             div, curves.size(), activeIndices.size(), constraints.size());
}

// ============================================================================
// setCurves — 从Bezier曲线设置柔体区域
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

        curves.push_back(std::move(sc));
    }
}

// ============================================================================
// update — Verlet积分 + PBD约束 (参照softbodies项目)
// ============================================================================
void SoftBodyDeformer::update(float frameDt, float imageVelX, float imageVelY) {
    if (!active || meshDiv < 2) {
        initFlatMesh();
        return;
    }

    float dt = std::min(frameDt, 1.0f / 30.0f);
    if (dt < 1e-6f) dt = 1.0f / 60.0f;

    float dt2 = dt * dt;
    float damping = g_config.sbDamping;        // 速度衰减(0.94~0.99)
    float gravity = g_config.sbGravity;        // 重力强度
    float stiffness = g_config.sbStiffness;    // 约束刚度(0.1~0.5)
    int iterations = g_config.sbIterations;    // PBD迭代次数
    float restoreK = g_config.sbRestoreStrength;  // 回弹力
    float* vb = vertexBuffer.data();

    // ================================================================
    // 步骤1: Verlet积分
    // newPos = pos + (pos - prev) * damping + accel * dt²
    // 参照: velocity = (pos - prev) / dt + gravity * dt; pos += velocity * dt
    // ================================================================
    for (int idx : activeIndices) {
        if (states[idx].invMass <= 0) continue;

        auto& s = states[idx];
        float* px = &vb[idx * 5 + 0];
        float* py = &vb[idx * 5 + 1];
        float* pz = &vb[idx * 5 + 2];

        float curX = *px, curY = *py, curZ = *pz;

        // Verlet: 当前速度 = (cur - prev) * damping
        float velX = (curX - s.prevX) * damping;
        float velY = (curY - s.prevY) * damping;
        float velZ = (curZ - s.prevZ) * damping;

        // 重力: Z下拉(半球下垂)
        velZ -= gravity * dt2;

        // 拖拽惯性: 通过修改prevPosition创建惯性力(果冻晃动)
        // imageVel表示图片移动速度, 柔体应该因为惯性而滞后
        // prevX += dragVel → velocity = (cur - prev) * damping 变小 → 顶点滞后
        s.prevX += imageVelX * 0.03f;
        s.prevY += imageVelY * 0.03f;

        // 弹性回复力: 拉回静止位置
        velX += (s.restX - curX) * restoreK * dt2;
        velY += (s.restY - curY) * restoreK * dt2;
        velZ += (s.restZ - curZ) * restoreK * dt2;

        // 保存上一帧
        s.prevX = curX;
        s.prevY = curY;
        s.prevZ = curZ;

        // 新位置
        *px = curX + velX;
        *py = curY + velY;
        *pz = curZ + velZ;
    }

    // ================================================================
    // 步骤2: PBD距离约束求解
    // ================================================================
    for (int iter = 0; iter < iterations; iter++) {
        for (const auto& c : constraints) {
            float* pa = &vb[c.p0 * 5];
            float* pb = &vb[c.p1 * 5];
            float dx = pb[0] - pa[0];
            float dy = pb[1] - pa[1];
            float dz = pb[2] - pa[2];
            float dist = sqrtf(dx * dx + dy * dy + dz * dz);
            if (dist < 1e-8f) continue;

            float wSum = states[c.p0].invMass + states[c.p1].invMass;
            if (wSum < 1e-8f) continue;

            float diff = (dist - c.restLength) / dist * stiffness;
            float wa = states[c.p0].invMass / wSum;
            float wb = states[c.p1].invMass / wSum;

            pa[0] -= dx * diff * wa;
            pa[1] -= dy * diff * wa;
            pa[2] -= dz * diff * wa;
            pb[0] += dx * diff * wb;
            pb[1] += dy * diff * wb;
            pb[2] += dz * diff * wb;
        }
    }

    // ================================================================
    // 步骤3: NaN保护 + 统计
    // ================================================================
    static int s_dbgCount = 0;
    float maxDisp = 0;
    for (int idx : activeIndices) {
        auto& s = states[idx];
        float* px = &vb[idx * 5 + 0];
        float* py = &vb[idx * 5 + 1];
        float* pz = &vb[idx * 5 + 2];

        if (!std::isfinite(*px)) { *px = s.restX; s.prevX = s.restX; }
        if (!std::isfinite(*py)) { *py = s.restY; s.prevY = s.restY; }
        if (!std::isfinite(*pz)) { *pz = s.restZ; s.prevZ = s.restZ; }

        float dz = *pz - s.restZ;
        float dy = *py - s.restY;
        float dx = *px - s.restX;
        float disp = sqrtf(dx * dx + dy * dy + dz * dz);
        if (disp > maxDisp) maxDisp = disp;
    }

    if (s_dbgCount++ % 120 == 0) {
        dbgPrint("[柔体DBG] maxDisp=%.5f active=%zu constraints=%zu\n",
                 maxDisp, activeIndices.size(), constraints.size());
    }
}

// ============================================================================
// poke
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
        // Verlet: 通过修改prevPosition施加冲量
        s.prevX -= (du / dist) * strength * falloff;
        s.prevY -= (dv / dist) * strength * falloff;
        s.prevZ += strength * falloff * 2.0f;  // 向下推
    }
}

// ============================================================================
// reset — 重置到静止半球状态
// ============================================================================
void SoftBodyDeformer::reset() {
    if (meshDiv < 2) return;
    for (int idx : activeIndices) {
        auto& s = states[idx];
        vertexBuffer[idx * 5 + 0] = s.restX;
        vertexBuffer[idx * 5 + 1] = s.restY;
        vertexBuffer[idx * 5 + 2] = s.restZ;
        s.prevX = s.restX;
        s.prevY = s.restY;
        s.prevZ = s.restZ;
    }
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
        float dx = vertexBuffer[idx * 5 + 0] - s.restX;
        float dy = vertexBuffer[idx * 5 + 1] - s.restY;
        float dz = vertexBuffer[idx * 5 + 2] - s.restZ;
        if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz)) continue;
        float d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d > maxD) maxD = d;
    }
    return maxD;
}
