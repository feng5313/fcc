// ============================================================================
// softbody.cpp — CPU 3D柔体物理引擎 (Z驱动透视变形)
//
// 参照 D:\work\softbodies 的Verlet积分方法:
//   velocity = (position - prevPosition) * damping + forces
//   position += velocity
//
// 核心改进：物理在3D空间演化
//   1. rest位置: XY=平面, Z=半球高度 (dome是稳定平衡态)
//   2. 弹簧力: 拉向rest位置(3D) → 维持dome形状
//   3. 重力: 拉Z向下 → 果冻下垂塌缩
//   4. PBD: 3D距离约束 → 弹性波传播
//   5. 拖拽: XY惯性力 → 果冻晃动
//   6. 渲染: 透视位移 renderXY = physXY + dir * physZ * K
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
// initFlatMesh — 初始化平面网格 (所有顶点z=0)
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
            vertexBuffer[idx + 0] = u * 2.0f - 1.0f;  // x
            vertexBuffer[idx + 1] = v * 2.0f - 1.0f;  // y
            vertexBuffer[idx + 2] = 0.0f;              // z
            vertexBuffer[idx + 3] = u;                  // u
            vertexBuffer[idx + 4] = v;                  // v
        }
    }
}

// ============================================================================
// computeRenderVertices — 从物理3D位置计算渲染XY(透视位移)
//
// renderX = physX + dirX * physZ * perspectiveK
// renderY = physY + dirY * physZ * perspectiveK
//
// Z越高 → 顶点越向外扩展 → 真实3D凸起效果
// Z=0 → 无位移 → 平面图像
// ============================================================================
void SoftBodyDeformer::computeRenderVertices() {
    float perspectiveK = g_config.sbBulge;
    float* vb = vertexBuffer.data();

    for (int idx : activeIndices) {
        const auto& s = states[idx];
        float* px = &vb[idx * 5 + 0];
        float* py = &vb[idx * 5 + 1];
        float* pz = &vb[idx * 5 + 2];

        // 透视位移: Z越高, 顶点越向外扩展
        float displacement = s.physZ * perspectiveK;
        *px = s.physX + s.dirX * displacement;
        *py = s.physY + s.dirY * displacement;
        *pz = s.physZ;  // 记录Z(调试用, shader不使用)
    }
}

// ============================================================================
// rebuild — 从曲线重建3D物理状态
//
// rest位置: XY=平面, Z=半球高度
// 半球形: z = H * sqrt(1 - r²), r=椭圆归一化半径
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
        states[i].physX = states[i].physY = states[i].physZ = 0;
        states[i].restZ = 0;
        states[i].domeMaxZ = 0;
        states[i].dirX = states[i].dirY = 0;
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
            float ndcX = u * 2.0f - 1.0f;
            float ndcY = v * 2.0f - 1.0f;

            for (int ci = 0; ci < (int)curves.size(); ci++) {
                const auto& curve = curves[ci];
                if (u < curve.bbMin.x || u > curve.bbMax.x ||
                    v < curve.bbMin.y || v > curve.bbMax.y)
                    continue;

                if (!pointInPolygon(u, v, curve.densePath))
                    continue;

                // 在曲线内！计算半球高度
                float du = u - curve.centroid.x;
                float dv = v - curve.centroid.y;
                float rx2 = curve.radiusX * curve.radiusX;
                float ry2 = curve.radiusY * curve.radiusY;
                if (rx2 < 1e-8f || ry2 < 1e-8f) break;
                float r2 = (du * du) / rx2 + (dv * dv) / ry2;
                float r = sqrtf(std::min(r2, 1.0f));

                // 半球高度: z = H * sqrt(1 - r²)
                float domeZ = curve.domeHeight * sqrtf(std::max(0.0f, 1.0f - r * r));

                // 从曲线中心的方向(用于透视位移)
                float dirX = ndcX - curve.centerNDC.x;
                float dirY = ndcY - curve.centerNDC.y;

                // 距边界距离 → 边界固定权重
                float distB = distToPolygon(u, v, curve.densePath);
                float refR = std::min(curve.radiusX, curve.radiusY);
                float edgeRatio = std::min(distB / refR, 1.0f);

                // 设置物理状态
                auto& s = states[idx];
                s.origX = ndcX;
                s.origY = ndcY;
                // rest位置: XY=平面, Z=半球高度
                s.restX = ndcX;
                s.restY = ndcY;
                s.restZ = domeZ;
                s.domeMaxZ = domeZ;
                s.dirX = dirX;
                s.dirY = dirY;
                s.curveIdx = ci;

                // 当前物理位置 = rest位置 (半球形)
                s.physX = ndcX;
                s.physY = ndcY;
                s.physZ = domeZ;

                // 边界渐变: 接近边界的顶点质量增大(更稳定)
                if (edgeRatio < 0.06f) {
                    s.invMass = 0;  // 边界固定
                } else {
                    s.invMass = std::min(edgeRatio * 2.5f, 1.0f);
                }

                // Verlet初始: 给Z一个向下的冲量 → 开始振荡
                // prevPos = pos + impulse → 初始速度向下(压扁)
                float impulseFactor = g_config.sbInitialImpulse;
                s.prevX = s.physX;
                s.prevY = s.physY;
                // prevZ > physZ means velocity = physZ - prevZ < 0 → Z decreasing (deflating)
                s.prevZ = s.physZ + s.physZ * impulseFactor;

                activeIndices.push_back(idx);
                break;
            }
        }
    }

    // 构建约束 (4邻 + 对角) — 使用3D rest位置的距离
    constraints.clear();
    for (int j = 0; j < div; j++) {
        for (int i = 0; i < div; i++) {
            int idx = j * div + i;
            if (states[idx].invMass <= 0) continue;

            auto addCon = [&](int i2, int j2) {
                if (i2 < 0 || i2 >= div || j2 < 0 || j2 >= div) return;
                int idx2 = j2 * div + i2;
                if (states[idx2].invMass <= 0) return;
                // 3D距离（使用rest位置）
                float dx = states[idx2].restX - states[idx].restX;
                float dy = states[idx2].restY - states[idx].restY;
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

    // 初始渲染
    computeRenderVertices();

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
// update — 3D Verlet积分 + PBD约束
//
// 参照 D:\work\softbodies 的物理方法:
//   velocity = (position - prevPosition) * damping + forces
//   position += velocity
//
// 力:
//   弹簧力: (rest - pos) * springK → 维持dome形状
//   重力: Z方向向下 → 果冻下垂
//   拖拽: XY方向惯性力 → 果冻晃动
// ============================================================================
void SoftBodyDeformer::update(float frameDt, float imageVelX, float imageVelY) {
    if (!active || meshDiv < 2) {
        initFlatMesh();
        return;
    }

    float damping = g_config.sbDamping;
    float gravity = g_config.sbGravity;
    int iterations = g_config.sbIterations;
    float stiffness = g_config.sbStiffness;
    float springK = g_config.sbSpringK;

    // ================================================================
    // 步骤1: 3D Verlet积分
    // ================================================================
    for (int idx : activeIndices) {
        if (states[idx].invMass <= 0) continue;

        auto& s = states[idx];

        // Verlet速度 = (cur - prev) * damping
        float velX = (s.physX - s.prevX) * damping;
        float velY = (s.physY - s.prevY) * damping;
        float velZ = (s.physZ - s.prevZ) * damping;

        // 弹簧力: 拉向rest位置(3D) → 维持dome形状
        velX += (s.restX - s.physX) * springK;
        velY += (s.restY - s.physY) * springK;
        velZ += (s.restZ - s.physZ) * springK;

        // 重力: Z方向向下 → 果冻下垂塌缩
        // 重力 ∝ 膨胀度(Z/domeMaxZ): 完全膨胀时重力最大, 平面时零重力
        // 这样静止时弹簧可以维持dome形状(平面是重力的自然零点)
        float inflation = s.domeMaxZ > 1e-6f ? (s.physZ / s.domeMaxZ) : 0.0f;
        float gravFactor = gravity * inflation;
        velZ -= gravFactor;

        // 拖拽惯性: 非惯性参考系中的伪力
        velX -= imageVelX * g_config.sbDragInfluence;
        velY -= imageVelY * g_config.sbDragInfluence;

        // 保存上一帧
        s.prevX = s.physX;
        s.prevY = s.physY;
        s.prevZ = s.physZ;

        // 新位置
        s.physX += velX;
        s.physY += velY;
        s.physZ += velZ;

        // Z不能为负(不能穿透平面)
        if (s.physZ < 0) s.physZ = 0;
    }

    // ================================================================
    // 步骤2: 3D PBD距离约束求解
    // ================================================================
    for (int iter = 0; iter < iterations; iter++) {
        for (const auto& c : constraints) {
            auto& sa = states[c.p0];
            auto& sb = states[c.p1];

            float dx = sb.physX - sa.physX;
            float dy = sb.physY - sa.physY;
            float dz = sb.physZ - sa.physZ;
            float dist = sqrtf(dx * dx + dy * dy + dz * dz);
            if (dist < 1e-8f) continue;

            float wSum = sa.invMass + sb.invMass;
            if (wSum < 1e-8f) continue;

            float diff = (dist - c.restLength) / dist * stiffness;
            float wa = sa.invMass / wSum;
            float wb = sb.invMass / wSum;

            sa.physX -= dx * diff * wa;
            sa.physY -= dy * diff * wa;
            sa.physZ -= dz * diff * wa;
            sb.physX += dx * diff * wb;
            sb.physY += dy * diff * wb;
            sb.physZ += dz * diff * wb;
        }
    }

    // ================================================================
    // 步骤3: NaN保护 + 从物理XYZ计算渲染XY
    // ================================================================
    for (int idx : activeIndices) {
        auto& s = states[idx];
        if (!std::isfinite(s.physX)) { s.physX = s.restX; s.prevX = s.restX; }
        if (!std::isfinite(s.physY)) { s.physY = s.restY; s.prevY = s.restY; }
        if (!std::isfinite(s.physZ)) { s.physZ = s.restZ; s.prevZ = s.restZ; }
        if (s.physZ < 0) s.physZ = 0;
    }

    // 计算渲染顶点(透视位移)
    computeRenderVertices();

    // 调试统计
    static int s_dbgCount = 0;
    if (s_dbgCount++ % 120 == 0) {
        float maxDisp = maxDisplacement();
        dbgPrint("[柔体DBG] maxDisp=%.5f active=%zu constraints=%zu\n",
                 maxDisp, activeIndices.size(), constraints.size());
    }
}

// ============================================================================
// poke — 点击施加冲量(3D, 主要影响Z)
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
        // 主要向下压Z(戳陷效果), 也有XY方向
        s.prevZ += strength * falloff;  // prevZ > physZ → Z速度向下
        s.prevX += (du / dist) * strength * falloff * 0.3f;
        s.prevY += (dv / dist) * strength * falloff * 0.3f;
    }
}

// ============================================================================
// reset — 重置到半球形rest状态
// ============================================================================
void SoftBodyDeformer::reset() {
    if (meshDiv < 2) return;
    for (int idx : activeIndices) {
        auto& s = states[idx];
        s.physX = s.restX;
        s.physY = s.restY;
        s.physZ = s.restZ;
        s.prevX = s.restX;
        s.prevY = s.restY;
        s.prevZ = s.restZ;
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
// maxDisplacement — 当前最大位移(3D, 相对于rest)
// ============================================================================
float SoftBodyDeformer::maxDisplacement() const {
    float maxD = 0;
    for (int idx : activeIndices) {
        const auto& s = states[idx];
        float dx = s.physX - s.restX;
        float dy = s.physY - s.restY;
        float dz = s.physZ - s.restZ;
        if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz)) continue;
        float d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d > maxD) maxD = d;
    }
    return maxD;
}
