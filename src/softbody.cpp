// ============================================================================
// softbody.cpp — 2D PBD 柔体物理引擎实现
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS
#include "softbody.h"
#include "curve.h"
#include "config.h"
#include "log.h"
#include <algorithm>
#include <cmath>

SoftBodySim g_softbody;

// ============================================================================
// 几何工具
// ============================================================================

bool pointInPolygon(const ImVec2& p, const std::vector<ImVec2>& polygon) {
    int n = (int)polygon.size();
    if (n < 3) return false;
    bool inside = false;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        float yi = polygon[i].y, yj = polygon[j].y;
        float xi = polygon[i].x, xj = polygon[j].x;
        if ((yi > p.y) != (yj > p.y)) {
            float xIntersect = (xj - xi) * (p.y - yi) / (yj - yi) + xi;
            if (p.x < xIntersect) inside = !inside;
        }
    }
    return inside;
}

std::vector<ImVec2> sampleClosedCurveDense(const std::vector<ImVec2>& anchors, int segmentsPerArc) {
    return sampleClosedCurve(anchors, segmentsPerArc);
}

// ============================================================================
// SoftBodySim::rebuild — 从曲线集构建柔体区域
// ============================================================================

void SoftBodySim::rebuild(const std::vector<BezierCurve>& curves, int meshDiv) {
    clear();
    if (curves.empty()) return;

    for (size_t ci = 0; ci < curves.size(); ci++) {
        const auto& curve = curves[ci];
        if (curve.anchors.size() < 3) continue;

        // 1. 密集采样曲线用于精确内部测试
        auto densePath = sampleClosedCurveDense(curve.anchors, 16);

        // 2. 计算包围盒
        ImVec2 bbMin(1e9f, 1e9f), bbMax(-1e9f, -1e9f);
        ImVec2 centroid(0, 0);
        for (const auto& a : curve.anchors) {
            bbMin.x = std::min(bbMin.x, a.x); bbMax.x = std::max(bbMax.x, a.x);
            bbMin.y = std::min(bbMin.y, a.y); bbMax.y = std::max(bbMax.y, a.y);
            centroid.x += a.x; centroid.y += a.y;
        }
        centroid.x /= curve.anchors.size();
        centroid.y /= curve.anchors.size();

        float bbW = bbMax.x - bbMin.x;
        float bbH = bbMax.y - bbMin.y;
        if (bbW < 0.01f || bbH < 0.01f) continue;

        // 3. 网格细分度：根据包围盒面积自适应
        float area = bbW * bbH;
        int div = meshDiv;
        if (area < 0.05f) div = std::max(16, meshDiv / 3);
        else if (area < 0.15f) div = std::max(24, meshDiv / 2);
        div = std::min(div, 64);  // 上限

        // 4. 创建网格粒子
        SoftBodyRegion region;
        region.bbMin = bbMin;
        region.bbMax = bbMax;
        region.centroid = centroid;
        region.gridW = div + 1;
        region.gridH = div + 1;

        int gw = region.gridW, gh = region.gridH;
        region.particles.resize(gw * gh);

        for (int j = 0; j < gh; j++) {
            for (int i = 0; i < gw; i++) {
                float u = (float)i / (div);
                float v = (float)j / (div);
                ImVec2 pos(bbMin.x + u * bbW, bbMin.y + v * bbH);

                SBParticle& p = region.particles[j * gw + i];
                p.restPos = pos;
                p.pos = pos;
                p.prevPos = pos;
                p.vel = ImVec2(0, 0);

                bool isInside = pointInPolygon(pos, densePath);
                p.inside = isInside;

                if (!isInside) {
                    p.invMass = 0;  // 外部粒子固定
                } else {
                    // 边界检测：靠近曲线轮廓的粒子也固定
                    float minDist = 1e9f;
                    for (const auto& dp : densePath) {
                        float dx = pos.x - dp.x;
                        float dy = pos.y - dp.y;
                        float d = dx * dx + dy * dy;
                        if (d < minDist) minDist = d;
                    }
                    float boundaryThreshold = std::min(bbW, bbH) / div * 0.8f;
                    if (sqrtf(minDist) < boundaryThreshold) {
                        p.invMass = 0;  // 边界固定
                    } else {
                        p.invMass = 1.0f;  // 内部自由
                        region.freeIndices.push_back(j * gw + i);
                    }
                }
            }
        }

        if (region.freeIndices.empty()) {
            // 没有自由粒子，跳过
            continue;
        }

        // 5. 构建约束
        // 结构约束（4邻）
        for (int j = 0; j < gh; j++) {
            for (int i = 0; i < gw; i++) {
                int idx = j * gw + i;
                if (!region.particles[idx].inside) continue;

                // 右邻
                if (i + 1 < gw && region.particles[idx + 1].inside) {
                    ImVec2 d = region.particles[idx + 1].restPos - region.particles[idx].restPos;
                    region.constraints.push_back({idx, idx + 1, sqrtf(d.x * d.x + d.y * d.y)});
                }
                // 下邻
                if (j + 1 < gh && region.particles[idx + gw].inside) {
                    ImVec2 d = region.particles[idx + gw].restPos - region.particles[idx].restPos;
                    region.constraints.push_back({idx, idx + gw, sqrtf(d.x * d.x + d.y * d.y)});
                }
                // 对角约束（剪切）
                if (i + 1 < gw && j + 1 < gh && region.particles[idx + gw + 1].inside) {
                    ImVec2 d = region.particles[idx + gw + 1].restPos - region.particles[idx].restPos;
                    region.constraints.push_back({idx, idx + gw + 1, sqrtf(d.x * d.x + d.y * d.y)});
                }
                // 反对角约束
                if (i > 0 && j + 1 < gh && region.particles[idx + gw - 1].inside) {
                    ImVec2 d = region.particles[idx + gw - 1].restPos - region.particles[idx].restPos;
                    region.constraints.push_back({idx, idx + gw - 1, sqrtf(d.x * d.x + d.y * d.y)});
                }
                // 弯曲约束（2步距离，提供整体稳定性）
                if (i + 2 < gw && region.particles[idx + 2].inside) {
                    ImVec2 d = region.particles[idx + 2].restPos - region.particles[idx].restPos;
                    region.constraints.push_back({idx, idx + 2, sqrtf(d.x * d.x + d.y * d.y)});
                }
                if (j + 2 < gh && region.particles[idx + 2 * gw].inside) {
                    ImVec2 d = region.particles[idx + 2 * gw].restPos - region.particles[idx].restPos;
                    region.constraints.push_back({idx, idx + 2 * gw, sqrtf(d.x * d.x + d.y * d.y)});
                }
            }
        }

        // 6. 构建索引（三角形）
        for (int j = 0; j < gh - 1; j++) {
            for (int i = 0; i < gw - 1; i++) {
                int tl = j * gw + i;
                int tr = tl + 1;
                int bl = tl + gw;
                int br = bl + 1;

                bool tlIn = region.particles[tl].inside;
                bool trIn = region.particles[tr].inside;
                bool blIn = region.particles[bl].inside;
                bool brIn = region.particles[br].inside;

                // 三角形 1: tl, bl, tr
                if (tlIn && blIn && trIn) {
                    region.indices.push_back(tl);
                    region.indices.push_back(bl);
                    region.indices.push_back(tr);
                }
                // 三角形 2: tr, bl, br
                if (trIn && blIn && brIn) {
                    region.indices.push_back(tr);
                    region.indices.push_back(bl);
                    region.indices.push_back(br);
                }
            }
        }

        if (region.indices.empty()) continue;

        region.syncVertexData();
        region.valid = true;

        dbgPrint("[柔体] 区域 %zu: 网格 %dx%d, 粒子=%zu, 约束=%zu, 三角形=%zu\n",
                 ci, gw, gh, region.particles.size(),
                 region.constraints.size(), region.indices.size() / 3);

        regions.push_back(std::move(region));
    }

    active = !regions.empty();
    if (active) {
        dbgPrint("[柔体] 已构建 %zu 个柔体区域\n", regions.size());
    }
}

// ============================================================================
// SoftBodySim::update — PBD 物理求解
// ============================================================================

void SoftBodySim::update(float frameDt, const ImVec2& imageVel) {
    if (!active) return;

    // 使用固定时间步长
    dt = std::min(frameDt, 1.0f / 30.0f);
    if (dt < 1e-6f) return;

    // 从配置读取实时参数
    iterations = g_config.sbIterations;
    damping = g_config.sbDamping;
    float restoreStrength = g_config.sbRestoreStrength;
    float maxVel = g_config.sbMaxVelocity;

    for (auto& region : regions) {
        if (!region.valid) continue;

        auto& particles = region.particles;

        // ---- 步骤 1: 预测位置 ----
        for (int idx : region.freeIndices) {
            SBParticle& p = particles[idx];
            p.prevPos = p.pos;

            // 应用速度 + 图像速度（拖拽惯性）
            p.vel.x += imageVel.x;
            p.vel.y += imageVel.y;

            // 重力（归一化坐标空间中的持续向下加速度）
            float gravity = g_config.sbGravity;
            p.vel.y += gravity * dt;

            // 预测位置
            p.pos.x += p.vel.x * dt;
            p.pos.y += p.vel.y * dt;

            // 弹性回复力：向静止位置
            ImVec2 restore = (p.restPos - p.pos) * restoreStrength;
            p.pos.x += restore.x * dt * dt;
            p.pos.y += restore.y * dt * dt;
        }

        // ---- 步骤 2: 迭代求解约束 ----
        for (int iter = 0; iter < iterations; iter++) {
            for (const auto& c : region.constraints) {
                SBParticle& a = particles[c.p0];
                SBParticle& b = particles[c.p1];

                ImVec2 delta(b.pos.x - a.pos.x, b.pos.y - a.pos.y);
                float dist = sqrtf(delta.x * delta.x + delta.y * delta.y);
                if (dist < 1e-8f) continue;

                float diff = (dist - c.restLength) / dist;
                float wSum = a.invMass + b.invMass;
                if (wSum < 1e-8f) continue;

                float wa = a.invMass / wSum;
                float wb = b.invMass / wSum;

                // 约束硬度：随迭代次数递减（更稳定）
                float stiffness = 1.0f - std::pow(1.0f - 0.5f, 1.0f / iterations);

                a.pos.x -= delta.x * diff * wa * stiffness;
                a.pos.y -= delta.y * diff * wa * stiffness;
                b.pos.x += delta.x * diff * wb * stiffness;
                b.pos.y += delta.y * diff * wb * stiffness;
            }
        }

        // ---- 步骤 3: 更新速度 ----
        for (int idx : region.freeIndices) {
            SBParticle& p = particles[idx];
            p.vel.x = (p.pos.x - p.prevPos.x) / dt * damping;
            p.vel.y = (p.pos.y - p.prevPos.y) / dt * damping;

            // 限制最大速度
            float vmag = sqrtf(p.vel.x * p.vel.x + p.vel.y * p.vel.y);
            if (vmag > maxVel) {
                p.vel.x = p.vel.x / vmag * maxVel;
                p.vel.y = p.vel.y / vmag * maxVel;
            }
        }

        // ---- 步骤 4: 同步顶点数据 ----
        region.syncVertexData();
    }
}

// ============================================================================
// SoftBodySim::poke — 施加脉冲力
// ============================================================================

void SoftBodySim::poke(const ImVec2& normPoint, float strength) {
    if (!active || strength <= 0) return;
    strength = g_config.sbPokeStrength * strength;

    for (auto& region : regions) {
        if (!region.valid) continue;

        // 检查点是否在此区域内
        if (normPoint.x < region.bbMin.x || normPoint.x > region.bbMax.x ||
            normPoint.y < region.bbMin.y || normPoint.y > region.bbMax.y)
            continue;

        for (int idx : region.freeIndices) {
            SBParticle& p = region.particles[idx];
            ImVec2 dir(p.pos.x - normPoint.x, p.pos.y - normPoint.y);
            float dist = sqrtf(dir.x * dir.x + dir.y * dir.y);
            if (dist < 1e-6f) continue;

            // 距离衰减的高斯力
            float radius = std::max(region.bbMax.x - region.bbMin.x,
                                    region.bbMax.y - region.bbMin.y) * 0.4f;
            float falloff = expf(-(dist * dist) / (radius * radius * 0.5f));

            // 从脉冲点向外推（果冻下压效果）
            p.vel.x += (dir.x / dist) * strength * falloff;
            p.vel.y += (dir.y / dist) * strength * falloff;
        }
    }
}

// ============================================================================
// SoftBodySim::reset — 重置所有粒子
// ============================================================================

void SoftBodySim::reset() {
    for (auto& region : regions) {
        if (!region.valid) continue;
        for (auto& p : region.particles) {
            p.pos = p.restPos;
            p.prevPos = p.restPos;
            p.vel = ImVec2(0, 0);
        }
        region.syncVertexData();
    }
}
