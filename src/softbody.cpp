// ============================================================================
// softbody.cpp — CPU 质点-弹簧柔体物理引擎
//
// SI单位物理: 位置=米, 质量=kg, 力=牛顿, 重力g=9.8m/s²
// NDC↔米换算: meters = ndc * sbScale
//
// Verlet积分 (位置式):
//   x(t+dt) = x + (x - prevX) * (1-damping) + a * dt²
//   其中 a = F/m (加速度)
//
// PBD (Position Based Dynamics) 距离约束:
//   保持相邻质点间距=restLength
//   多次迭代求解: 每次按invMass分配修正量
//   固定质点(invMass=0)不移动 → 力传导终止点 → 边缘反弹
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
        float ppx = ax + t * dx, ppy = ay + t * dy;
        float ddx = x - ppx, ddy = y - ppy;
        float d2 = ddx * ddx + ddy * ddy;
        if (d2 < minDist2) minDist2 = d2;
    }
    return sqrtf(minDist2);
}

// ============================================================================
// initFlatMesh — 初始化平坦网格 (NDC坐标)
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
            vertexBuffer[idx + 0] = u * 2.0f - 1.0f;  // NDC x
            vertexBuffer[idx + 1] = v * 2.0f - 1.0f;  // NDC y
            vertexBuffer[idx + 2] = 0.0f;
            vertexBuffer[idx + 3] = u;
            vertexBuffer[idx + 4] = v;
        }
    }
}

// ============================================================================
// computeRenderVertices — 物理坐标(米) → NDC坐标
// ============================================================================
void SoftBodyDeformer::computeRenderVertices() {
    float* vb = vertexBuffer.data();
    float invScale = 1.0f / g_config.sbScale;
    for (int idx : activeIndices) {
        const auto& p = particles[idx];
        vb[idx * 5 + 0] = p.px * invScale;  // 米→NDC
        vb[idx * 5 + 1] = p.py * invScale;
        vb[idx * 5 + 2] = 0.0f;
    }
}

// ============================================================================
// rebuild — 从曲线重建质点系统
//
// 1. NDC坐标→物理坐标(米): meters = ndc * sbScale
// 2. 边缘质点固定(invMass=0), 内部按距边缘比例赋质量
// 3. PBD距离约束: 相邻质点, restLength=物理距离(米)
// ============================================================================
void SoftBodyDeformer::rebuild(int div) {
    meshDiv = div;
    vertexCount = div * div;
    particles.resize(vertexCount);
    initFlatMesh();

    float scale = g_config.sbScale;

    for (int i = 0; i < vertexCount; i++) {
        particles[i].invMass = 0;
        particles[i].curveIdx = -1;
        particles[i].restX = particles[i].restY = 0;
        particles[i].px = particles[i].py = 0;
        particles[i].prevX = particles[i].prevY = 0;
        particles[i].ndcX = particles[i].ndcY = 0;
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

                float distB = distToPolygon(u, v, curve.densePath);
                float refR = std::min(curve.radiusX, curve.radiusY);
                float edgeRatio = std::min(distB / refR, 1.0f);

                // NDC→物理坐标(米)
                float mx = ndcX * scale;
                float my = ndcY * scale;

                auto& p = particles[idx];
                p.ndcX = ndcX;
                p.ndcY = ndcY;
                p.restX = mx;
                p.restY = my;
                p.px = mx;
                p.py = my;
                p.prevX = mx;
                p.prevY = my;
                p.curveIdx = ci;

                // 边缘固定(invMass=0), 内部自由
                // edgeRatio: 0=曲线边缘, 1=曲线中心
                // 固定外圈20%的顶点 → 足够宽的固定边界 → 力传导到此处反弹
                if (edgeRatio < 0.20f) {
                    p.invMass = 0;  // 外圈20%: 固定
                } else {
                    p.invMass = 1.0f;  // 内部80%: 自由(后续分配质量)
                }

                activeIndices.push_back(idx);
                break;
            }
        }
    }

    // PBD距离约束: 连接所有相邻活跃质点(包括固定↔自由)
    constraints.clear();
    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            if (particles[idx].curveIdx < 0) continue;

            auto addCon = [&](int i2, int j2) {
                if (i2 < 0 || i2 >= div || j2 < 0 || j2 >= div) return;
                int idx2 = j2 * div + i2;
                if (particles[idx2].curveIdx < 0) return;
                float dx = particles[idx2].restX - particles[idx].restX;
                float dy = particles[idx2].restY - particles[idx].restY;
                float dist = sqrtf(dx * dx + dy * dy);
                if (dist > 1e-8f)
                    constraints.push_back({idx, idx2, dist});
            };
            addCon(i + 1, j);     // 右
            addCon(i, j + 1);     // 下
            addCon(i + 1, j + 1); // 右下对角
            addCon(i - 1, j + 1); // 左下对角
        }
    }

    // 总质量1kg均匀分配到所有自由质点(非固定的)
    int freeCount = 0;
    for (int idx : activeIndices) {
        if (particles[idx].invMass > 0) freeCount++;
    }
    if (freeCount > 0) {
        float massPerParticle = g_config.sbTotalMass / freeCount;
        for (int idx : activeIndices) {
            if (particles[idx].invMass > 0)
                particles[idx].invMass = 1.0f / massPerParticle;
        }
    }

    active = !constraints.empty();
    computeRenderVertices();
    dbgPrint("[柔体] rebuild: div=%d, 质点=%zu(自由=%d, %.5fkg/个), 约束=%zu, scale=%.3f米/NDC\n",
             div, activeIndices.size(), freeCount,
             freeCount > 0 ? g_config.sbTotalMass / freeCount : 0,
             constraints.size(), scale);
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
        sc.radiusX = (sc.bbMax.x - sc.bbMin.x) * 0.5f;
        sc.radiusY = (sc.bbMax.y - sc.bbMin.y) * 0.5f;
        sc.centerNDC = ImVec2(sc.centroid.x * 2.0f - 1.0f,
                              sc.centroid.y * 2.0f - 1.0f);
        curves.push_back(std::move(sc));
    }
}

// ============================================================================
// update — Verlet积分 + PBD距离约束
//
// Verlet (位置式):
//   x(t+dt) = x + (x - prevX) * damping + a * dt²
//   a = F/m: 重力g=9.8m/s², 拖拽惯性力
//
// PBD距离约束:
//   保持相邻质点间距=restLength(米)
//   多次迭代, 按invMass分配修正
//   固定质点不动 → 力传导到边缘被挡 → 反射 → 振荡
// ============================================================================
void SoftBodyDeformer::update(float frameDt, float imageVelX, float imageVelY) {
    if (!active || meshDiv < 2) {
        initFlatMesh();
        return;
    }

    // 固定时间步长(物理稳定性), 限制子步数避免卡顿
    const float targetDt = 1.0f / 60.0f;  // 60Hz物理
    int SUBSTEPS = std::max(1, (int)std::ceil(frameDt / targetDt));
    if (SUBSTEPS > 4) SUBSTEPS = 4;  // 最多4子步
    const float actualDt = frameDt / SUBSTEPS;
    const float dt2 = actualDt * actualDt;

    float damping = g_config.sbDamping;
    float g = g_config.sbGravity;       // 9.8 m/s²
    float dragInf = g_config.sbDragInfluence;
    int iterations = g_config.sbIterations;
    float stiffness = g_config.sbStiffness;

    for (int step = 0; step < SUBSTEPS; step++) {
        // ================================================================
        // 步骤1: Verlet积分 — 重力 + 拖拽惯性
        // ================================================================
        for (int idx : activeIndices) {
            if (particles[idx].invMass <= 0) continue;
            auto& p = particles[idx];

            // Verlet速度: v = (pos - prevPos) * damping
            float vx = (p.px - p.prevX) * damping;
            float vy = (p.py - p.prevY) * damping;

            // 加速度 a = F/m:
            // 1. 重力: a_y += g (9.8m/s²)
            // 2. 位置弹簧: F = -k*(pos - rest), 拉回原图位置
            //    这是振荡的核心: 重力拉下→弹簧拉回→过冲→振荡→最终回到rest=原图
            //    没有它, 重力会让质点永远下垂(PBD只保持间距不保持位置)
            float mass = 1.0f / p.invMass;
            float k = g_config.sbSpringK;
            float ax = -k * (p.px - p.restX) / mass - imageVelX * dragInf;
            float ay = g - k * (p.py - p.restY) / mass - imageVelY * dragInf;

            p.prevX = p.px;
            p.prevY = p.py;
            p.px += vx + ax * dt2;
            p.py += vy + ay * dt2;
        }

        // ================================================================
        // 步骤2: PBD距离约束 (保持相邻质点间距)
        // ================================================================
        for (int iter = 0; iter < iterations; iter++) {
            for (const auto& c : constraints) {
                auto& pa = particles[c.p0];
                auto& pb = particles[c.p1];

                float dx = pb.px - pa.px;
                float dy = pb.py - pa.py;
                float dist = sqrtf(dx * dx + dy * dy);
                if (dist < 1e-10f) continue;

                float wSum = pa.invMass + pb.invMass;
                if (wSum < 1e-10f) continue;

                // PBD标准公式: 修正量 = (dist - restLength) / dist * stiffness
                float correction = (dist - c.restLength) / dist * stiffness;
                float wa = pa.invMass / wSum;
                float wb = pb.invMass / wSum;

                pa.px += dx * correction * wa;
                pa.py += dy * correction * wa;
                pb.px -= dx * correction * wb;
                pb.py -= dy * correction * wb;
            }
        }
    }

    // NaN保护
    for (int idx : activeIndices) {
        auto& p = particles[idx];
        if (!std::isfinite(p.px)) { p.px = p.restX; p.prevX = p.restX; }
        if (!std::isfinite(p.py)) { p.py = p.restY; p.prevY = p.restY; }
    }

    computeRenderVertices();

    static int s_dbgCount = 0;
    if (s_dbgCount++ % 60 == 0) {
        float maxD = maxDisplacement();
        dbgPrint("[柔体DBG] maxDisp=%.5f米(%.3fNDC) 质点=%zu 约束=%zu dt=%.4fs\n",
                 maxD, maxD / g_config.sbScale, activeIndices.size(),
                 constraints.size(), frameDt);
    }
}

// ============================================================================
// poke — 点击施加冲量 (在物理空间位移prev位置 → Verlet速度)
// ============================================================================
void SoftBodyDeformer::poke(float normU, float normV, float strength) {
    if (!active || strength <= 0) return;
    float force = g_config.sbPokeStrength * strength;
    for (int idx : activeIndices) {
        if (particles[idx].invMass <= 0) continue;
        auto& p = particles[idx];
        float du = p.ndcX * 0.5f + 0.5f - normU;
        float dv = p.ndcY * 0.5f + 0.5f - normV;
        float dist = sqrtf(du * du + dv * dv);
        float radius = 0.15f;
        float falloff = expf(-(dist * dist) / (radius * radius * 0.5f));
        p.prevX += du * force * falloff;
        p.prevY += dv * force * falloff;
    }
}

// ============================================================================
// reset
// ============================================================================
void SoftBodyDeformer::reset() {
    for (int idx : activeIndices) {
        auto& p = particles[idx];
        p.px = p.restX; p.py = p.restY;
        p.prevX = p.restX; p.prevY = p.restY;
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
        for (auto& p : particles) { p.invMass = 0; p.curveIdx = -1; }
        initFlatMesh();
    }
}

// ============================================================================
// maxDisplacement — 最大物理位移(米)
// ============================================================================
float SoftBodyDeformer::maxDisplacement() const {
    float maxD = 0;
    for (int idx : activeIndices) {
        const auto& p = particles[idx];
        float dx = p.px - p.restX;
        float dy = p.py - p.restY;
        if (!std::isfinite(dx) || !std::isfinite(dy)) continue;
        float d = sqrtf(dx * dx + dy * dy);
        if (d > maxD) maxD = d;
    }
    return maxD;
}
