// ============================================================================
// softbody.cpp — 直接操作图片网格顶点的柔体变形器
//
// 核心思想：图片渲染网格(1024×1024)已经是曲面细分。
// 我们直接修改网格顶点的z值产生半球凸起，用PBD约束让XY方向产生果冻变形。
// 不创建任何额外的Mesh！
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

// 点到多边形边界的最近距离
float distToPolygon(float x, float y, const std::vector<ImVec2>& polygon) {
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
// SoftBodyDeformer::initFlatMesh — 初始化为平面网格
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
            vertexBuffer[idx + 0] = u * 2.0f - 1.0f;   // x: [-1,1]
            vertexBuffer[idx + 1] = v * 2.0f - 1.0f;   // y: [-1,1]
            vertexBuffer[idx + 2] = 0.0f;               // z: flat
            vertexBuffer[idx + 3] = u;                   // u
            vertexBuffer[idx + 4] = v;                   // v
        }
    }
}

// ============================================================================
// SoftBodyDeformer::rebuild — 从曲线重建柔体状态
// ============================================================================
void SoftBodyDeformer::rebuild(int div) {
    meshDiv = div;
    vertexCount = div * div;
    states.resize(vertexCount);
    initFlatMesh();

    if (curves.empty()) {
        active = false;
        constraints.clear();
        return;
    }

    // 初始化所有顶点为外部/固定
    for (int i = 0; i < vertexCount; i++) {
        states[i].invMass = 0;
        states[i].velX = states[i].velY = states[i].velZ = 0;
    }

    // 遍历网格顶点，判断是否在曲线内
    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            float u = (float)i / (div - 1);
            float v = (float)j / (div - 1);

            for (const auto& curve : curves) {
                if (u < curve.bbMin.x || u > curve.bbMax.x ||
                    v < curve.bbMin.y || v > curve.bbMax.y)
                    continue;

                if (!pointInPolygon(u, v, curve.densePath))
                    continue;

                // 在曲线内！
                float distB = distToPolygon(u, v, curve.densePath);
                float refR = std::min(curve.bbMax.x - curve.bbMin.x,
                                      curve.bbMax.y - curve.bbMin.y) * 0.5f;
                float r = std::min(distB / refR, 1.0f);

                // 半球面：z = h * sqrt(1 - r²)
                float z = curve.domeHeight * sqrtf(std::max(0.0f, 1.0f - r * r));

                states[idx].restX = u * 2.0f - 1.0f;
                states[idx].restY = v * 2.0f - 1.0f;
                states[idx].restZ = z;
                states[idx].invMass = 1.0f;

                // 边界附近的顶点半固定（invMass较低，更稳定）
                if (distB < refR * 0.1f) {
                    states[idx].invMass = 0.1f;
                }

                // 设置初始z
                vertexBuffer[idx * 5 + 2] = z;
                break; // 一个顶点只属于一条曲线
            }
        }
    }

    // 构建约束（4邻 + 对角）
    constraints.clear();
    float cellSize = 2.0f / (div - 1);  // NDC空间中的格子大小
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
    dbgPrint("[柔体] div=%d, 曲线=%zu, 约束=%zu, 活跃=%d\n",
             div, curves.size(), constraints.size(), active);
}

// ============================================================================
// SoftBodyDeformer::setCurves — 从Bezier曲线设置柔体区域
// ============================================================================
void SoftBodyDeformer::setCurves(const std::vector<BezierCurve>& inCurves) {
    curves.clear();
    for (const auto& c : inCurves) {
        if (c.anchors.size() < 3) continue;
        SoftBodyCurve sc;
        sc.densePath = sampleClosedCurve(c.anchors, 16);

        // 包围盒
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
        sc.centroid.x /= c.anchors.size();
        sc.centroid.y /= c.anchors.size();

        float bbW = sc.bbMax.x - sc.bbMin.x;
        float bbH = sc.bbMax.y - sc.bbMin.y;
        sc.domeHeight = std::min(bbW, bbH) * 0.15f;

        curves.push_back(std::move(sc));
    }
}

// ============================================================================
// SoftBodyDeformer::update — PBD物理步进
// ============================================================================
void SoftBodyDeformer::update(float frameDt, float imageVelX, float imageVelY) {
    if (!active || meshDiv < 2) {
        initFlatMesh();
        return;
    }

    float dt = std::min(frameDt, 1.0f / 30.0f);
    if (dt < 1e-6f) dt = 1.0f / 60.0f;

    int iterations = g_config.sbIterations;
    float damping = g_config.sbDamping;
    float restoreStrength = g_config.sbRestoreStrength;
    float maxVel = g_config.sbMaxVelocity;
    float gravity = g_config.sbGravity;
    float k = g_config.sbStiffness;
    int div = meshDiv;

    // ---- 步骤1: 预测位置（半隐式Euler）----
    // 直接操作vertexBuffer中的x,y,z
    float* vb = vertexBuffer.data();
    float cellSize = 2.0f / (div - 1);

    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            if (states[idx].invMass <= 0) continue;

            auto& s = states[idx];
            float* px = &vb[idx * 5];
            float* py = &vb[idx * 5 + 1];
            float* pz = &vb[idx * 5 + 2];

            // 保存上一帧位置
            float prevX = *px, prevY = *py, prevZ = *pz;

            // 外力 → 速度
            s.velX += imageVelX;
            s.velY += imageVelY;
            s.velY += gravity * dt;       // 重力
            s.velZ -= gravity * 0.3f * dt; // Z方向轻微下垂

            // 弹性回复力 → 速度
            s.velX += (s.restX - *px) * restoreStrength * dt;
            s.velY += (s.restY - *py) * restoreStrength * dt;
            s.velZ += (s.restZ - *pz) * restoreStrength * dt;

            // 预测位置
            *px += s.velX * dt;
            *py += s.velY * dt;
            *pz += s.velZ * dt;

            // 保存上一帧位置
            s.prevX = prevX;
            s.prevY = prevY;
        }
    }

    // ---- 步骤2: PBD约束求解 ----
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

            float diff = (dist - c.restLength) / dist * k;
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

    // ---- 步骤3: 更新速度 + NaN保护 + 恢复restX/restY ----
    static int s_dbgCount = 0;
    float maxDisp = 0;

    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            if (states[idx].invMass <= 0) continue;

            auto& s = states[idx];
            float* px = &vb[idx * 5];
            float* py = &vb[idx * 5 + 1];
            float* pz = &vb[idx * 5 + 2];

            float prevX = s.prevX;
            float prevY = s.prevY;

            // 速度 = (当前位置 - 上一帧位置) / dt
            s.velX = (*px - prevX) / dt * damping;
            s.velY = (*py - prevY) / dt * damping;
            // Z速度暂时不追踪（用简单的衰减）
            s.velZ *= damping;

            // NaN保护
            if (!std::isfinite(s.velX)) s.velX = 0;
            if (!std::isfinite(s.velY)) s.velY = 0;
            if (!std::isfinite(*px)) { *px = s.restX; s.velX = 0; }
            if (!std::isfinite(*py)) { *py = s.restY; s.velY = 0; }
            if (!std::isfinite(*pz)) { *pz = s.restZ; s.velZ = 0; }

            // 限速
            float vmag = sqrtf(s.velX * s.velX + s.velY * s.velY);
            if (vmag > maxVel) {
                s.velX = s.velX / vmag * maxVel;
                s.velY = s.velY / vmag * maxVel;
            }

            // 最大位移
            float disp = sqrtf((*px - s.restX) * (*px - s.restX) +
                               (*py - s.restY) * (*py - s.restY) +
                               (*pz - s.restZ) * (*pz - s.restZ));
            if (disp > maxDisp) maxDisp = disp;
        }
    }

    if (s_dbgCount++ % 60 == 0) {
        dbgPrint("[柔体DBG] maxDisp=%.5f grav=%.1f k=%.2f iter=%d\n",
                 maxDisp, gravity, k, iterations);
    }
}

// ============================================================================
// SoftBodyDeformer::poke
// ============================================================================
void SoftBodyDeformer::poke(float normU, float normV, float strength) {
    if (!active || strength <= 0) return;
    strength = g_config.sbPokeStrength * strength;
    int div = meshDiv;

    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            if (states[idx].invMass <= 0) continue;

            float u = (float)i / (div - 1);
            float v = (float)j / (div - 1);
            float du = u - normU, dv = v - normV;
            float dist = sqrtf(du * du + dv * dv);
            if (dist < 1e-6f) continue;

            float radius = 0.15f;
            float falloff = expf(-(dist * dist) / (radius * radius * 0.5f));
            states[idx].velX += (du / dist) * strength * falloff;
            states[idx].velY += (dv / dist) * strength * falloff;
            states[idx].velZ -= strength * falloff * 2.0f;
        }
    }
}

// ============================================================================
// SoftBodyDeformer::reset
// ============================================================================
void SoftBodyDeformer::reset() {
    if (meshDiv < 2) return;
    int div = meshDiv;
    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            float u = (float)i / (div - 1);
            float v = (float)j / (div - 1);
            vertexBuffer[idx * 5 + 0] = u * 2.0f - 1.0f;
            vertexBuffer[idx * 5 + 1] = v * 2.0f - 1.0f;
            vertexBuffer[idx * 5 + 2] = states[idx].restZ;
            states[idx].velX = states[idx].velY = states[idx].velZ = 0;
        }
    }
}

// ============================================================================
// SoftBodyDeformer::clear
// ============================================================================
void SoftBodyDeformer::clear() {
    curves.clear();
    constraints.clear();
    active = false;
    if (meshDiv > 0) {
        for (auto& s : states) s.invMass = 0;
        initFlatMesh();
    }
}

// ============================================================================
// SoftBodyDeformer::maxDisplacement
// ============================================================================
float SoftBodyDeformer::maxDisplacement() const {
    float maxD = 0;
    int div = meshDiv;
    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            if (states[idx].invMass <= 0) continue;
            float dx = vertexBuffer[idx * 5 + 0] - states[idx].restX;
            float dy = vertexBuffer[idx * 5 + 1] - states[idx].restY;
            float dz = vertexBuffer[idx * 5 + 2] - states[idx].restZ;
            if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz)) continue;
            float d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (d > maxD) maxD = d;
        }
    }
    return maxD;
}
