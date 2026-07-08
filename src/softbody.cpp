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

// 最近点投影: 返回多边形边界上离(x,y)最近的点(归一化坐标)
static ImVec2 nearestPointOnPolygon(float x, float y, const std::vector<ImVec2>& polygon) {
    float minDist2 = 1e9f;
    ImVec2 best(x, y);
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
        if (d2 < minDist2) {
            minDist2 = d2;
            best = ImVec2(ppx, ppy);
        }
    }
    return best;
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
// computeRenderVertices — 物理坐标(米) → NDC坐标 + 穹顶凸起
//
// 穹顶效果(伪3D凸起):
//   1. 计算每个质点到曲线中心的归一化距离 d∈[0,1]
//   2. 球冠高度: z = domeHeight × sqrt(1 - d²)  (中心最高, 边缘为0)
//   3. 伪透视放大: 以曲线中心为原点, 按z放大XY间距
//      mag = 1 + z × perspectiveFactor
//      效果: 中心区域纹理被放大 → 凸起视觉
// ============================================================================
void SoftBodyDeformer::computeRenderVertices() {
    float* vb = vertexBuffer.data();
    float invScale = 1.0f / g_config.sbScale;
    float domeHeight = g_config.sbDomeHeight;
    const float perspectiveDist = 3.0f;

    for (int idx : activeIndices) {
        const auto& p = particles[idx];
        float bf = p.boundaryFade;
        float physNdcX = p.px * invScale;
        float physNdcY = p.py * invScale;
        float ndcX = p.ndcX + (physNdcX - p.ndcX) * bf;
        float ndcY = p.ndcY + (physNdcY - p.ndcY) * bf;
        float z = 0.0f;

        // 穹顶凸起 + 伪透视放大
        // boundaryFade在边缘处→0, 使放大效果平滑衰减
        // 保证与非active顶点(无放大)连续, 避免锯齿
        if (p.curveIdx >= 0 && domeHeight > 0.0f) {
            const auto& curve = curves[p.curveIdx];
            float ddx = ndcX - curve.centerNDC.x;
            float ddy = ndcY - curve.centerNDC.y;
            float rx = std::max(curve.radiusX * 2.0f, 1e-6f);
            float ry = std::max(curve.radiusY * 2.0f, 1e-6f);
            float ndx = ddx / rx;
            float ndy = ddy / ry;
            float d2 = ndx * ndx + ndy * ndy;

            if (d2 < 1.0f) {
                // 穹顶高度乘以boundaryFade: 边缘处z→0
                z = domeHeight * sqrtf(1.0f - d2) * p.boundaryFade;
                // 透视放大同样乘以boundaryFade: 边缘处mag→1(无放大)
                float mag = 1.0f + (z / perspectiveDist) * p.boundaryFade;
                ndcX = curve.centerNDC.x + ddx * mag;
                ndcY = curve.centerNDC.y + ddy * mag;
            }
        }

        vb[idx * 5 + 0] = ndcX;
        vb[idx * 5 + 1] = ndcY;
        vb[idx * 5 + 2] = z;
    }
}

// ============================================================================
// setImageBounds — 设置 mesh UV ↔ 图片归一化坐标的转换参数
//
// mesh UV [0,1] 覆盖 图片+阴影区域
// 图片实际占据 mesh UV [imgMinX, imgMaxX] × [imgMinY, imgMaxY]
// 图片归一化坐标 c ↔ mesh UV: meshUV = imgMin + c * (imgMax - imgMin)
// ============================================================================
void SoftBodyDeformer::setImageBounds(float minX, float maxX, float minY, float maxY) {
    imgMinX = minX; imgMaxX = maxX;
    imgMinY = minY; imgMaxY = maxY;
}

// ============================================================================
// rebuild — 从曲线重建质点系统
//
// 关键: mesh UV ≠ 图片归一化坐标 (因MVP含阴影padding)
//   mesh UV → 图片坐标: imgC = (meshUV - imgMin) / (imgMax - imgMin)
//   图片坐标 → mesh UV: meshUV = imgMin + imgC * (imgMax - imgMin)
//
// 1. mesh UV → 图片坐标 → 曲线相交测试
// 2. NDC坐标→物理坐标(米): meters = ndc * sbScale
// 3. 边缘质点固定(invMass=0), 内部按距边缘比例赋质量
// 4. PBD距离约束: 相邻质点, restLength=物理距离(米)
// ============================================================================
void SoftBodyDeformer::rebuild(int div) {
    meshDiv = div;
    vertexCount = div * div;
    particles.resize(vertexCount);
    initFlatMesh();

    float scale = g_config.sbScale;

    // mesh UV → 图片坐标 转换参数
    float rangeX = imgMaxX - imgMinX;
    float rangeY = imgMaxY - imgMinY;
    if (rangeX < 1e-6f) rangeX = 1e-6f;
    if (rangeY < 1e-6f) rangeY = 1e-6f;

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
            // mesh UV (网格坐标)
            float mu = (float)i / (div - 1);
            float mv = (float)j / (div - 1);
            // 转换为图片归一化坐标 (用于曲线相交测试)
            float iu = (mu - imgMinX) / rangeX;
            float iv = (mv - imgMinY) / rangeY;

            // 融合模式: 检查所有曲线, 计算到每个曲线边界的距离
            // 在重叠区域, 取最大边界距离 → 重叠区域被视为联合体内部
            bool insideAny = false;
            float ndcX = mu * 2.0f - 1.0f;
            float ndcY = mv * 2.0f - 1.0f;
            float mx = ndcX * scale;
            float my = ndcY * scale;
            int bestCurve = -1;      // 边界距离最大的曲线(用于dome渲染)
            float bestDistB = -1.0f;  // 最大边界距离

            for (int ci = 0; ci < (int)curves.size(); ci++) {
                const auto& curve = curves[ci];
                if (iu < curve.bbMin.x || iu > curve.bbMax.x ||
                    iv < curve.bbMin.y || iv > curve.bbMax.y)
                    continue;
                if (!pointInPolygon(iu, iv, curve.densePath))
                    continue;

                insideAny = true;
                float dB = distToPolygon(iu, iv, curve.densePath);
                if (dB > bestDistB) {
                    bestDistB = dB;
                    bestCurve = ci;
                }
            }

            if (insideAny) {
                auto& p = particles[idx];
                p.ndcX = ndcX;
                p.ndcY = ndcY;
                p.restX = mx;
                p.restY = my;
                p.px = mx;
                p.py = my;
                p.prevX = mx;
                p.prevY = my;
                p.curveIdx = bestCurve;  // 最深曲线, 用于dome渲染
                p.boundaryFade = 0;      // 后面计算

                activeIndices.push_back(idx);
            }
        }
    }

    // ================================================================
    // 边缘检测: 4邻居中有任一在曲线外 → 边缘顶点(固定)
    // ================================================================
    auto isEdgeVertex = [&](int i, int j) -> bool {
        auto checkNeighbor = [&](int ni, int nj) -> bool {
            if (ni < 0 || ni >= div || nj < 0 || nj >= div) return true; // 网格外=边缘
            return particles[nj * div + ni].curveIdx < 0; // 邻居在曲线外→此点是边缘
        };
        return checkNeighbor(i-1, j) || checkNeighbor(i+1, j) ||
               checkNeighbor(i, j-1) || checkNeighbor(i, j+1);
    };

    // ================================================================
    // 标记边缘/内部 + 边缘顶点吸附到曲线边界
    //
    // 核心问题: 规则网格的边缘顶点在网格点上, 不在曲线上
    // → 将每个边缘顶点投影到最近曲线边界点, 使柔体边缘精确匹配线框
    //
    // 坐标转换: 曲线在图片坐标空间, 网格顶点在mesh UV空间
    //   图片坐标→mesh UV: meshUV = imgMin + imgCoord * (imgMax - imgMin)
    // ============================================================================
    int freeCount = 0;
    int snappedCount = 0;

    for (int idx : activeIndices) {
        int j = idx / div;
        int i = idx % div;
        auto& p = particles[idx];
        // mesh UV
        float mu = (float)i / (div - 1);
        float mv = (float)j / (div - 1);
        // 图片坐标
        float iu = (mu - imgMinX) / rangeX;
        float iv = (mv - imgMinY) / rangeY;

        // 融合模式: 到所有包含此顶点的曲线边界的最大距离(联合体内部深度)
        // 重叠区域: 两曲线的边界距离都较大 → 被视为联合体内部
        float distB = 0.0f;
        float refR = 1.0f;
        for (int ci2 = 0; ci2 < (int)curves.size(); ci2++) {
            const auto& curve2 = curves[ci2];
            if (iu < curve2.bbMin.x || iu > curve2.bbMax.x ||
                iv < curve2.bbMin.y || iv > curve2.bbMax.y)
                continue;
            if (!pointInPolygon(iu, iv, curve2.densePath))
                continue;
            float dB2 = distToPolygon(iu, iv, curve2.densePath);
            float refR2 = std::max(curve2.radiusX, curve2.radiusY);
            // 取所有包含此顶点的曲线中, 最大边界距离
            if (dB2 > distB) {
                distB = dB2;
                refR = refR2;
            }
        }
        // boundaryFade: 0=联合体边缘, 1=联合体中心
        // 过渡带 = max(50%半径, 至少24个网格单元) 保证足够平滑
        float cellSizeImg = 1.0f / ((div - 1) * std::max(rangeX, rangeY));
        float fadeRange = std::max(refR * 0.5f, cellSizeImg * 24.0f);
        float rawFade = std::min(distB / fadeRange, 1.0f);
        // smoothstep: 比线性过渡更平滑, 消除可见跳变
        p.boundaryFade = rawFade * rawFade * (3.0f - 2.0f * rawFade);

        if (isEdgeVertex(i, j)) {
            p.invMass = 0;  // 边缘: 固定
            p.prevY = p.restY;
        } else {
            p.invMass = 1.0f;  // 内部: 自由
            freeCount++;
            // 内部顶点初始冲量(中心冲量大)
            float edgeRatio = std::min(distB / refR, 1.0f);
            p.prevY = p.restY - edgeRatio * g_config.sbInitialImpulse;
        }
    }

    // 总质量均匀分配到自由质点
    if (freeCount > 0) {
        float massPerParticle = g_config.sbTotalMass / freeCount;
        for (int idx : activeIndices) {
            if (particles[idx].invMass > 0)
                particles[idx].invMass = 1.0f / massPerParticle;
        }
    }

    // ================================================================
    // PBD距离约束 (使用吸附后的位置计算restLength)
    // ================================================================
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

    active = !constraints.empty();
    computeRenderVertices();
    dbgPrint("[柔体] rebuild: div=%d, 质点=%zu(自由=%d, 边缘吸附=%d), 约束=%zu, scale=%.3f米/NDC, imgBounds=[%.4f,%.4f]×[%.4f,%.4f]\n",
             div, activeIndices.size(), freeCount, snappedCount,
             constraints.size(), scale, imgMinX, imgMaxX, imgMinY, imgMaxY);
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
// 物理模型:
//   边缘质点(invMass=0): 固定在rest位置（MVP统一处理图片位移）
//   内部质点(invMass>0): Verlet惯性 + 位置弹簧 + 重力 + 拖拽惯性力 + PBD约束
//
//   重力: 始终向下施加 g=9.8m/s²
//     rest位置已预补偿: restY = origY + gravityOffset
//     稳态时弹簧力 = -k * gravityOffset 抵消重力 → pos = rest(原图)
//     拖拽时惯性打破平衡 → 内部下垂变形(果冻)
//   拖拽惯性力: F = -imageVel * dragInfluence
//     拖拽时内部质点滞后于边缘 → 变形
//     停止时弹簧拉回rest → 振荡衰减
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
    int iterations = g_config.sbIterations;
    float stiffness = g_config.sbStiffness;
    float scale = g_config.sbScale;
    float dragInf = g_config.sbDragInfluence;

    // Müller et al. 2008 刚度映射: 使stiffness与迭代次数无关
    // 直接用stiffness做每次迭代乘数时: N次迭代后总效果 = 1-(1-s)^N
    //   例如 s=0.5,N=6 → 总效果=98.4%, 几乎等于s=1.0, 参数失效
    // 正确做法: k_corr = 1-(1-s)^(1/N), 使总效果恰好=s
    float k_corr = 1.0f - powf(1.0f - stiffness, 1.0f / std::max(1, iterations));

    for (int step = 0; step < SUBSTEPS; step++) {
        // ================================================================
        // 步骤1: Verlet积分 — 位置弹簧 + 重力 + 拖拽惯性力（仅内部质点）
        // ================================================================
        for (int idx : activeIndices) {
            if (particles[idx].invMass <= 0) continue;
            auto& p = particles[idx];

            // Verlet速度: v = (pos - prevPos) * damping
            float vx = (p.px - p.prevX) * damping;
            float vy = (p.py - p.prevY) * damping;

            // 加速度 = 位置弹簧(恢复平衡点) + 拖拽惯性(滞后变形)
            // 重力平衡: 弹簧力 + 重力 = 0 → 弹簧目标在 restY 下方 gravityOffset
            //   gravityOffset = g*mass/k
            //   ay = -k*(py - equilibrium)/mass + g
            //      = -k*(py-restY+gravityOffset)/mass + g
            //   py=restY时: ay = -k*gravityOffset/mass + g = -g + g = 0 (平衡!)
            float mass = 1.0f / p.invMass;
            float k = g_config.sbSpringK;
            float gravityOffset = (k > 1e-6f) ? (g * mass / k) : 0.0f;
            float ax = -k * (p.px - p.restX) / mass - imageVelX * dragInf;
            float ay = -k * (p.py - p.restY + gravityOffset) / mass + g - imageVelY * dragInf;

            p.prevX = p.px;
            p.prevY = p.py;
            p.px += vx + ax * dt2;
            p.py += vy + ay * dt2;
        }

        // ================================================================
        // 步骤3: PBD距离约束 (保持相邻质点间距)
        // 边缘位移通过约束传播到内部质点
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

                float correction = (dist - c.restLength) / dist * k_corr;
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
        dbgPrint("[柔体DBG] maxDisp=%.5f米(%.3fNDC) vel=(%.2f,%.2f) 质点=%zu dt=%.4fs\n",
                 maxD, maxD / scale, imageVelX, imageVelY,
                 activeIndices.size(), frameDt);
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
