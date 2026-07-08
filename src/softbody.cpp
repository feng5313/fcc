// ============================================================================
// softbody.cpp — CPU柔体物理引擎 (XY直接变形)
//
// 参照 D:\work\softbodies 的物理方法:
//   velocity = (position - prevPosition) + force
//   position += velocity * damping
//
// 半球形变直接编码到XY位置：
//   1. 曲线区域内顶点的restXY = 平面XY + 半球向外推力
//   2. 重力(Deflate)拉回平面XY → 果冻下垂振荡
//   3. PBD约束维持网格结构 → 弹性波传播 → 局部变形可见
//   4. 拖拽时施加XY惯性力 → 果冻晃动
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
// initFlatMesh — 初始化平面网格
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
//
// 半球形变编码到XY位置：
//   restX = origX + (origX - centerNDC.x) * domeHeight * bulge
//   restY = origY + (origY - centerNDC.y) * domeHeight * bulge
//
// 这产生透视凸起效果：中心顶点不动（位移=0），中间区域顶点向外推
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
        states[i].prevX = states[i].prevY = 0;
        states[i].domeZ = 0;
    }
    activeIndices.clear();

    if (curves.empty()) {
        active = false;
        constraints.clear();
        return;
    }

    float bulge = g_config.sbBulge;  // 向外推力强度

    // 遍历网格顶点，判断是否在曲线内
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

                // 在曲线内！计算半球形变
                float du = u - curve.centroid.x;
                float dv = v - curve.centroid.y;
                float rx2 = curve.radiusX * curve.radiusX;
                float ry2 = curve.radiusY * curve.radiusY;
                if (rx2 < 1e-8f || ry2 < 1e-8f) break;
                float r2 = (du * du) / rx2 + (dv * dv) / ry2;
                float r = sqrtf(std::min(r2, 1.0f));

                // 半球高度: z = H * sqrt(1 - r²)
                float domeZ = curve.domeHeight * sqrtf(std::max(0.0f, 1.0f - r * r));

                // XY向外推力（透视凸起效果）:
                // 顶点从中心向外推，推力 ∝ domeZ * (顶点到中心的距离)
                // 中心顶点(距离=0)不推，边缘顶点(domeZ=0)不推
                // 中间区域顶点推力最大 → 产生自然的凸起外观
                float dispFromCenterX = ndcX - curve.centerNDC.x;
                float dispFromCenterY = ndcY - curve.centerNDC.y;
                float pushScale = domeZ * bulge;
                float restX = ndcX + dispFromCenterX * pushScale;
                float restY = ndcY + dispFromCenterY * pushScale;

                // 距边界距离 → 边界固定权重
                float distB = distToPolygon(u, v, curve.densePath);
                float refR = std::min(curve.radiusX, curve.radiusY);
                float edgeRatio = std::min(distB / refR, 1.0f);

                states[idx].origX = ndcX;
                states[idx].origY = ndcY;
                states[idx].restX = restX;
                states[idx].restY = restY;
                states[idx].domeZ = domeZ;
                states[idx].curveIdx = ci;

                // 边界渐变: 接近边界的顶点质量增大(更稳定)
                if (edgeRatio < 0.06f) {
                    states[idx].invMass = 0;  // 边界固定
                } else {
                    states[idx].invMass = std::min(edgeRatio * 2.5f, 1.0f);
                }

                // 初始位置 = 半球形XY位置
                vertexBuffer[idx * 5 + 0] = restX;
                vertexBuffer[idx * 5 + 1] = restY;
                vertexBuffer[idx * 5 + 2] = domeZ;

                // Verlet初始: 给一个向平面位置的冲量 → 立即开始振荡
                // prevPos = pos + (pos - orig) * impulse → 初始速度向平面
                float impulseFactor = g_config.sbInitialImpulse;
                states[idx].prevX = restX + (restX - ndcX) * impulseFactor;
                states[idx].prevY = restY + (restY - ndcY) * impulseFactor;

                activeIndices.push_back(idx);
                break;
            }
        }
    }

    // 构建约束 (4邻 + 对角) — 使用半球形rest位置的2D距离
    constraints.clear();
    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            if (states[idx].invMass <= 0) continue;

            auto addCon = [&](int i2, int j2) {
                if (i2 < 0 || i2 >= div || j2 < 0 || j2 >= div) return;
                int idx2 = j2 * div + i2;
                if (states[idx2].invMass <= 0) return;
                // 2D距离（XY only, 使用rest位置）
                float dx = states[idx2].restX - states[idx].restX;
                float dy = states[idx2].restY - states[idx].restY;
                constraints.push_back({idx, idx2, sqrtf(dx * dx + dy * dy)});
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
        // NDC中心
        sc.centerNDC = ImVec2(sc.centroid.x * 2.0f - 1.0f,
                              sc.centroid.y * 2.0f - 1.0f);

        curves.push_back(std::move(sc));
    }
}

// ============================================================================
// update — Verlet积分 + PBD约束 (XY空间)
//
// 物理模型 (参照 D:\work\softbodies 的FEM方法):
//   1. 弹簧力: 拉向半球形rest位置 → 维持dome形状 (稳定平衡态)
//   2. 重力:   向下Y方向力 → 果冻自然下垂效果
//   3. PBD约束: 维持网格结构 → 弹性波传播
//   4. 拖拽惯性: 非惯性参考系伪力 → 果冻晃动
//
// Verlet积分:
//   vel = (pos - prev) * damping
//   vel += springForce + gravityForce + dragForce
//   prev = pos
//   pos += vel
//   → PBD约束修正
// ============================================================================
void SoftBodyDeformer::update(float frameDt, float imageVelX, float imageVelY) {
    if (!active || meshDiv < 2) {
        initFlatMesh();
        return;
    }

    float damping = g_config.sbDamping;        // 速度衰减(0.9~0.99)
    float gravity = g_config.sbGravity;        // 重力(向下Y方向, 果冻下垂)
    int iterations = g_config.sbIterations;    // PBD迭代次数
    float stiffness = g_config.sbStiffness;    // 约束刚度
    float springK = g_config.sbSpringK;        // 弹簧力(拉向dome rest位置)
    float* vb = vertexBuffer.data();

    // ================================================================
    // 步骤1: Verlet积分 (XY空间)
    // ================================================================
    for (int idx : activeIndices) {
        if (states[idx].invMass <= 0) continue;

        auto& s = states[idx];
        float* px = &vb[idx * 5 + 0];
        float* py = &vb[idx * 5 + 1];

        float curX = *px, curY = *py;

        // Verlet速度 = (cur - prev) * damping
        float velX = (curX - s.prevX) * damping;
        float velY = (curY - s.prevY) * damping;

        // 弹簧力: 拉向半球形rest位置 → 维持dome形状
        // 这是关键: rest位置是dome-shaped, 弹簧力让dome成为稳定平衡态
        velX += (s.restX - curX) * springK;
        velY += (s.restY - curY) * springK;

        // 重力: 向下Y方向 → 果冻自然下垂
        // 参照softbodies: gravity = position.normalize().mul(-9.81)
        // 简化为统一向下力, 用domeZ调制(中心受重力更大)
        float gravFactor = s.domeZ * gravity;
        velY -= gravFactor;

        // 拖拽惯性: 非惯性参考系中的伪力
        // 图片向右拖时, 柔体应该向左滞后 → XY晃动
        velX -= imageVelX * g_config.sbDragInfluence;
        velY -= imageVelY * g_config.sbDragInfluence;

        // 保存上一帧
        s.prevX = curX;
        s.prevY = curY;

        // 新位置
        *px = curX + velX;
        *py = curY + velY;
    }

    // ================================================================
    // 步骤2: PBD距离约束求解 (XY only)
    // ================================================================
    for (int iter = 0; iter < iterations; iter++) {
        for (const auto& c : constraints) {
            float* pa = &vb[c.p0 * 5];
            float* pb = &vb[c.p1 * 5];
            float dx = pb[0] - pa[0];
            float dy = pb[1] - pa[1];
            float dist = sqrtf(dx * dx + dy * dy);
            if (dist < 1e-8f) continue;

            float wSum = states[c.p0].invMass + states[c.p1].invMass;
            if (wSum < 1e-8f) continue;

            float diff = (dist - c.restLength) / dist * stiffness;
            float wa = states[c.p0].invMass / wSum;
            float wb = states[c.p1].invMass / wSum;

            pa[0] -= dx * diff * wa;
            pa[1] -= dy * diff * wa;
            pb[0] += dx * diff * wb;
            pb[1] += dy * diff * wb;
        }
    }

    // ================================================================
    // 步骤3: NaN保护 + 更新z(仅记录) + 统计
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

        // z记录半球高度比例（仅用于调试/未来扩展，渲染时不使用）
        float dx = *px - s.origX;
        float dy = *py - s.origY;
        float dispFromOrig = sqrtf(dx * dx + dy * dy);
        float restDispX = s.restX - s.origX;
        float restDispY = s.restY - s.origY;
        float restDispLen = sqrtf(restDispX * restDispX + restDispY * restDispY);
        if (restDispLen > 1e-6f) {
            *pz = s.domeZ * std::max(0.0f, dispFromOrig / restDispLen);
        } else {
            *pz = 0;
        }

        // 位移统计（相对于半球rest位置）
        float ddx = *px - s.restX;
        float ddy = *py - s.restY;
        float disp = sqrtf(ddx * ddx + ddy * ddy);
        if (disp > maxDisp) maxDisp = disp;
    }

    if (s_dbgCount++ % 120 == 0) {
        dbgPrint("[柔体DBG] maxDisp=%.5f active=%zu constraints=%zu\n",
                 maxDisp, activeIndices.size(), constraints.size());
    }
}

// ============================================================================
// poke — 点击施加冲量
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
    }
}

// ============================================================================
// reset — 重置到半球形XY状态
// ============================================================================
void SoftBodyDeformer::reset() {
    if (meshDiv < 2) return;
    for (int idx : activeIndices) {
        auto& s = states[idx];
        vertexBuffer[idx * 5 + 0] = s.restX;
        vertexBuffer[idx * 5 + 1] = s.restY;
        vertexBuffer[idx * 5 + 2] = s.domeZ;
        s.prevX = s.restX;
        s.prevY = s.restY;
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
// maxDisplacement — 当前最大位移(相对于rest)
// ============================================================================
float SoftBodyDeformer::maxDisplacement() const {
    float maxD = 0;
    for (int idx : activeIndices) {
        const auto& s = states[idx];
        float dx = vertexBuffer[idx * 5 + 0] - s.restX;
        float dy = vertexBuffer[idx * 5 + 1] - s.restY;
        if (!std::isfinite(dx) || !std::isfinite(dy)) continue;
        float d = sqrtf(dx * dx + dy * dy);
        if (d > maxD) maxD = d;
    }
    return maxD;
}
