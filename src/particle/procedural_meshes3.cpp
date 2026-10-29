// ============================================================================
// procedural_meshes3.cpp — 蒲公英家族气球 + 泡泡 mesh 生成器 (#2432)
//
// 气球3变体 (meshes[2] 变体表 v6-8, 全部圆润无棱角):
//   kind 0 普通: 经典乳胶气球 — 圆润泪滴旋转体 + 底部收口结 + 细绳
//   kind 1 心形: 两片心形布充气的枕形 (轮廓参数化 + 厚度场圆滑闭合) + 结 + 绳
//   kind 2 星形: 圆角五角星轮廓枕形 (金色铝箔mylar质感由FS分支) + 充气嘴 + 绳
// UV部位编码: u∈[0,1) 气球体表(u=纬度参数~0顶1底, v=经度环绕);
//             u=1.5 结/嘴; u=2.5 绳(细quad, VS摆动)
//
// 泡泡 (轻飘物家族v9 #2432/#2439): UV球 36x28 平滑法线 — 薄膜虹彩FS程序化着色,
// VS风力椭球变形。纹理经generateDandelionVariant(9)图集槽31(微瑕疵薄膜纹理)。
// ============================================================================
#include "particle_mesh.h"
#include "noise_engine.h"
#include "particle_textures.h"
#include <cmath>
#include <vector>

namespace particles {

static const float PI = 3.14159265f;

static inline void pushTri(std::vector<uint32_t>& idx, uint32_t a, uint32_t b, uint32_t c) {
    idx.push_back(a); idx.push_back(b); idx.push_back(c);
}
static inline float clampf01(float t) { return t < 0 ? 0 : (t > 1 ? 1 : t); }

// 数值法线网格构建: 对规则(t,r)四边形网格生成平滑法线 (邻点叉积平均)
// grid[(j*(RT+1)+i)] = 3D点, 上片; 下片镜像z; 中心极点fan+边缘闭合
struct V3 { float x, y, z; };

static void recalcNormals(ParticleMesh& m) {
    // 基于位置的数值法线(面积加权邻域平均) — 保证圆润无棱
    size_t n = m.vertices.size();
    if (n < 4) return;
    std::vector<V3> acc(n, {0, 0, 0});
    for (size_t i = 0; i + 2 < m.indices.size(); i += 3) {
        uint32_t a = m.indices[i], b = m.indices[i + 1], c = m.indices[i + 2];
        if (a >= n || b >= n || c >= n) continue;
        auto& va = m.vertices[a]; auto& vb = m.vertices[b]; auto& vc = m.vertices[c];
        float e1x = vb.x - va.x, e1y = vb.y - va.y, e1z = vb.z - va.z;
        float e2x = vc.x - va.x, e2y = vc.y - va.y, e2z = vc.z - va.z;
        float nx = e1y * e2z - e1z * e2y;
        float ny = e1z * e2x - e1x * e2z;
        float nz = e1x * e2y - e1y * e2x;
        acc[a].x += nx; acc[a].y += ny; acc[a].z += nz;
        acc[b].x += nx; acc[b].y += ny; acc[b].z += nz;
        acc[c].x += nx; acc[c].y += ny; acc[c].z += nz;
    }
    for (size_t i = 0; i < n; i++) {
        auto& v = m.vertices[i];
        float len = sqrtf(acc[i].x * acc[i].x + acc[i].y * acc[i].y + acc[i].z * acc[i].z);
        if (len > 1e-6f) { v.nx = acc[i].x / len; v.ny = acc[i].y / len; v.nz = acc[i].z / len; }
    }
}

// 细绳: 从(y0)下垂的正弦曲线窄条带 (u=2.5, 面+Z)
static void balloonString(ParticleMesh& m, float x0, float y0, float len,
                          float wave, ptex::PerlinNoise2D& pn, int seedOff) {
    const int N = 10;
    const float w = 0.011f;
    uint32_t base = (uint32_t)m.vertices.size();
    for (int i = 0; i <= N; i++) {
        float t = (float)i / N;
        float px = x0 + (sinf(t * 5.2f + seedOff) * wave + pn.noise(seedOff, t * 4.0f) * 0.02f) * t;
        float py = y0 - t * len;
        MeshVertex v0 = { px - w, py, 0.0f, 2.5f, t, 0, 0, 1 };
        MeshVertex v1 = { px + w, py, 0.0f, 2.5f, t, 0, 0, 1 };
        m.vertices.push_back(v0); m.vertices.push_back(v1);
    }
    for (int i = 0; i < N; i++) {
        uint32_t a = base + i * 2;
        pushTri(m.indices, a, a + 1, a + 3);
        pushTri(m.indices, a, a + 3, a + 2);
    }
}

// 收口结: 小环面torus + 下方小圆柱嘴 (u=1.5)
static void balloonKnot(ParticleMesh& m, float cy, float scale, ptex::PerlinNoise2D& pn) {
    const int maj = 8, min = 6;
    float R = 0.055f * scale, r = 0.020f * scale;
    uint32_t base = (uint32_t)m.vertices.size();
    for (int j = 0; j <= maj; j++) {
        float u = (float)j / maj * 2 * PI;
        for (int i = 0; i <= min; i++) {
            float v = (float)i / min * 2 * PI;
            float cx = (R + r * cosf(v)) * cosf(u);
            float cz = (R + r * cosf(v)) * sinf(u);
            float cyy = cy + r * sinf(v) * 1.4f;
            MeshVertex vtx = { cx, cyy, cz, 1.5f, (float)i / min, 0, 0, 1 };
            m.vertices.push_back(vtx);
        }
    }
    for (int j = 0; j < maj; j++) for (int i = 0; i < min; i++) {
        uint32_t a = base + j * (min + 1) + i;
        pushTri(m.indices, a, a + (min + 1), a + 1);
        pushTri(m.indices, a + 1, a + (min + 1), a + (min + 1) + 1);
    }
}

// ----------------------------------------------------------------------------
// generateBalloonMesh — 3种形状气球 (圆润无棱角!)
// ----------------------------------------------------------------------------
ParticleMesh generateBalloonMesh(int kind, int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D pn(seed);

    if (kind == 0) {
        // ---- 普通气球: 圆润泪滴旋转体 (顶部球冠饱满, 底部收口颈+结勒颈) ----
        const int LAT = 24, LON = 22;   // 纬段/经段
        float baseY = 0.30f;            // 球心Y(整体上, 底部留收口+绳空间)
        // 结环参数先行(#2506): 颈半径=环内径+0.002穿插 → 环精确勒住收口颈, 绳穿颈孔
        const float kS = 0.82f;
        float Rk = 0.055f * kS, rk = 0.020f * kS, inner = Rk - rk;
        float neck = (inner + 0.002f) / 0.52f;          // profR域颈半径
        auto profR = [&](float s) -> float {
            // s∈[0,1] 0=顶 1=底; 圆润球顶 + 底部缓收 + 收口颈(不闭死, 真实气球孔)
            float r = sinf(PI * powf(s, 0.72f));
            r = powf(r, 0.82f);                     // 饱满球冠
            if (s > 0.86f) {                        // 收口颈
                float k = (s - 0.86f) / 0.14f;
                r *= (1.0f - k * k * 0.72f);
            }
            return r > neck ? r : neck;
        };
        uint32_t vbase = (uint32_t)m.vertices.size();
        for (int j = 0; j <= LAT; j++) {
            float s = (float)j / LAT;
            float r = profR(s) * 0.52f;
            float y = baseY + (0.5f - s) * 1.16f;   // 总高1.16
            for (int i = 0; i <= LON; i++) {
                float a = (float)i / LON * 2 * PI;
                // 微扰(薄膜张力不均) — 极轻微
                float jr = pn.noise(i * 0.31f + seed, j * 0.29f) * 0.010f;
                float rr = r * (1.0f + jr);
                float u = (float)i / LON;
                MeshVertex vtx = { rr * cosf(a), y, rr * sinf(a), s * 0.999f, u, 0, 0, 1 };
                m.vertices.push_back(vtx);
            }
        }
        for (int j = 0; j < LAT; j++) for (int i = 0; i < LON; i++) {
            uint32_t a = vbase + j * (LON + 1) + i;
            pushTri(m.indices, a, a + (LON + 1), a + 1);
            pushTri(m.indices, a + 1, a + (LON + 1), a + (LON + 1) + 1);
        }
        recalcNormals(m);
        // 环勒颈段中部(#2506): 数值搜索颈顶(轮廓==颈半径)→cy=颈段中点-0.004,
        // 颈(半径inner+0.002)穿环孔穿插贴合, 绳顶插在颈孔/环孔内
        float sNeck = 1.0f;
        for (int k = 1; k <= 400; k++) {
            float s = 0.86f + 0.14f * k / 400.0f;
            float rr = profR(s) * 0.52f;
            if (rr <= inner + 0.0025f) {              // 颈生效处(clamp后min=inner+0.002)
                float s0 = 0.86f + 0.14f * (k - 1) / 400.0f;
                float r0 = profR(s0) * 0.52f;
                sNeck = s0 + (s - s0) * (r0 - inner - 0.0025f) / (r0 - rr);
                break;
            }
        }
        float yNeckTop = baseY + (0.5f - sNeck) * 1.16f;
        float yTip = baseY - 0.58f;                    // 收口孔底沿
        float knotY = (yNeckTop + yTip) * 0.5f - 0.004f;
        balloonKnot(m, knotY, kS, pn);
        balloonString(m, 0.0f, knotY - 0.011f, 0.36f, 0.05f, pn, 1.3f);
    } else if (kind == 1 || kind == 2) {
        // ---- 枕形充气: 轮廓参数化 + 平滑厚度场 (两片充气布, 边缘圆滑闭合) ----
        // 轮廓 P(t) t∈[0,2π); 内点 = C + r·(P(t)-C); 厚度 z = ±T·(1-r²)^k
        const int NT = 64, NR = 10;
        float T = (kind == 1) ? 0.34f : 0.30f;      // 充气半厚
        float kT = 0.72f;                            // 厚度幂(圆润度)
        auto profile = [&](float t) -> V3 {
            if (kind == 1) {
                // 平滑心形(iq参数心形, 天然尖朝下), 顶部凹口圆润
                float x = 16.0f * powf(sinf(t), 3.0f);
                float y = 13.0f * cosf(t) - 5.0f * cosf(2 * t) - 2.0f * cosf(3 * t) - cosf(4 * t);
                x *= 0.041f; y *= 0.041f;
                return { x, y * 1.02f + 0.02f, 0 };
            }
            // 圆角五角星: 基圆 + 5高斯峰(σ控制圆角, 无尖角)
            float sigma = 0.30f, aPeak = 0.44f, base = 0.60f;
            float acc = 0.0f;
            for (int p = 0; p < 5; p++) {
                float pa = (float)p / 5 * 2 * PI + PI / 2;   // 一峰朝上
                float d = t - pa;
                while (d > PI) d -= 2 * PI;
                while (d < -PI) d += 2 * PI;
                acc += expf(-(d * d) / (sigma * sigma));
            }
            float r = base + aPeak * acc;
            return { r * cosf(t) * 0.62f, r * sinf(t) * 0.62f + 0.06f, 0 };
        };

        // 上片网格 (j=0中心 → j=NR边缘z=0), 下片镜像
        for (int face = 0; face < 2; face++) {
            float sgn = face == 0 ? 1.0f : -1.0f;
            uint32_t vbase = (uint32_t)m.vertices.size();
            for (int j = 0; j <= NR; j++) {
                float r = (float)j / NR;
                float th = T * powf(1.0f - r * r, kT) * sgn;
                if (j == NR) th = 0.0f;   // 边缘闭合
                for (int i = 0; i <= NT; i++) {
                    float t = (float)i / NT * 2 * PI;
                    V3 p = profile(t);
                    float jr = pn.noise(i * 0.21f + seed + face * 7.7f, j * 0.33f) * 0.012f;
                    // 径向映射: r=0中心 → r=1轮廓 (线性收缩+边缘微扰)
                    float pr = r * (1.0f + jr * r);
                    float px = p.x * pr;
                    float py = p.y * pr;
                    // 边缘平滑: 轮廓本身已圆, 厚度场已圆滑
                    MeshVertex vtx = { px, py + (face ? -0.02f : 0.02f), th,
                                       (float)j / NR * 0.999f, (float)i / NT, 0, 0, 1 };
                    m.vertices.push_back(vtx);
                }
            }
            for (int j = 0; j < NR; j++) for (int i = 0; i < NT; i++) {
                uint32_t a = vbase + j * (NT + 1) + i;
                // 下片反向绕(法线朝下)
                if (face == 0) {
                    pushTri(m.indices, a, a + (NT + 1), a + 1);
                    pushTri(m.indices, a + 1, a + (NT + 1), a + (NT + 1) + 1);
                } else {
                    pushTri(m.indices, a, a + 1, a + (NT + 1));
                    pushTri(m.indices, a + 1, a + (NT + 1) + 1, a + (NT + 1));
                }
            }
        }
        recalcNormals(m);
        // 底部收口精确衔接(#2506): 环卡本体轮廓, 绳顶插环管内
        const float kS = 0.9f;
        float Rk = 0.055f * kS, rk = 0.020f * kS, inner = Rk - rk;
        float knotY;
        if (kind == 1) {
            // 心形: 从尖端t=π向两侧扫半宽==环内径处 → 环卡心尖两侧, 心尖从环下露出
            float yHit = profile(PI).y;
            for (int k = 1; k <= 400; k++) {
                float t = PI - 0.45f * k / 400.0f;
                V3 p = profile(t);
                if (fabsf(p.x) >= inner) {
                    V3 p0 = profile(PI - 0.45f * (k - 1) / 400.0f);
                    yHit = p0.y + (p.y - p0.y) * (inner - fabsf(p0.x)) / (fabsf(p.x) - fabsf(p0.x));
                    break;
                }
            }
            knotY = yHit - 0.02f - 0.012f;   // 下片偏移 + 环下压半管
        } else {
            // 星形: 环上缘嵌底部谷口V形两侧(一峰朝上, 底部t=1.5π为谷=轮廓y局部极大)
            float yValley = profile(1.5f * PI).y;
            knotY = yValley - 0.02f - 0.018f;
        }
        balloonKnot(m, knotY, kS, pn);
        balloonString(m, 0.0f, knotY - rk * 1.4f + 0.008f, 0.30f, 0.05f, pn, 2.1f + kind);
    }
    m.textureIndex = 5;
    return m;
}

// ----------------------------------------------------------------------------
// generateBubbleMesh — 泡泡 UV球 (轻飘物家族v9 #2439; 原独立类别已删)
// 36x28段平滑法线球, 半径1; 薄膜虹彩FS程序化, VS风力椭球变形
// ----------------------------------------------------------------------------
ParticleMesh generateBubbleMesh(int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D pn(seed);
    const int SEG = 36, RING = 26;
    for (int j = 0; j <= RING; j++) {
        float phi = (float)j / RING * PI;             // 0=北极
        float rs = sinf(phi);
        for (int i = 0; i <= SEG; i++) {
            float theta = (float)i / SEG * 2 * PI;
            // 极微扰 — 肥皂泡非完美球(表面张力近球+气流微扁)
            float dr = 1.0f + pn.noise(i * 0.23f + seed, j * 0.31f) * 0.014f;
            float nx = rs * cosf(theta), ny = cosf(phi), nz = rs * sinf(theta);
            MeshVertex vtx = { nx * dr, ny * dr, nz * dr,
                               (float)i / SEG, (float)j / RING, nx, ny, nz };
            m.vertices.push_back(vtx);
        }
    }
    for (int j = 0; j < RING; j++) for (int i = 0; i < SEG; i++) {
        uint32_t a = (uint32_t)(j * (SEG + 1) + i);
        pushTri(m.indices, a, a + (SEG + 1), a + 1);
        pushTri(m.indices, a + 1, a + (SEG + 1), a + (SEG + 1) + 1);
    }
    m.textureIndex = TEX_DAND_BASE;   // 轻飘物家族v9(#2439泡泡并入; 渲染槽由cs_emit按22+variant寻址)
    return m;
}

// ----------------------------------------------------------------------------
// generateLatexShardMesh — 气球破裂乳胶碎片 (轻飘物家族v10 #2503; b2b_pop直生)
// 弧形新月带(两端尖)+横向卷曲(薄皮杯形)+撕裂缘噪声不规整: 真实latex破片
// 观感, 取代旧纸片v3 quad("彩色方块纸片"废除)。片幅≈气球本体1/3
// (VS scF=1.0, 出生size=气球0.24-0.37倍)。
// ----------------------------------------------------------------------------
ParticleMesh generateLatexShardMesh(int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D pn(seed);
    const int NU = 16, NV = 5;          // 弧向×横向分段
    const float R = 1.0f, span = 1.25f; // 弧半径/张角(rad)
    for (int j = 0; j <= NV; j++) {
        float v = (float)j / NV * 2.0f - 1.0f;   // 横向[-1,1]
        for (int i = 0; i <= NU; i++) {
            float u = (float)i / NU;             // 弧向[0,1]
            float th = (u - 0.5f) * span;
            // 中心线=圆弧(两端上翘新月带), 弦长≈1.17
            float cx = R * sinf(th);
            float cy = (cosf(th) - 1.0f) * 0.9f;
            // 切向/法向(横向宽度方向=切向垂直)
            float tx = cosf(th), ty = -sinf(th) * 0.9f;
            float tl = sqrtf(tx * tx + ty * ty);
            tx /= tl; ty /= tl;
            float nx = -ty, ny = tx;
            // 撕裂缘: 宽度中心鼓两端尖 + 噪声不规整
            float taper = powf(cosf(v * PI * 0.5f), 0.6f);
            float torn = 0.80f + 0.40f * pn.noise(u * 3.3f + seed * 0.11f, v * 1.7f);
            float halfW = 0.18f * taper * torn;
            // 横向卷曲(杯形薄皮: 中心鼓边缘内卷) + 沿弧微扭
            float cup = 0.18f * (1.0f - v * v) - 0.06f;
            float twist = (u - 0.5f) * v * 0.10f;
            MeshVertex vtx;
            vtx.x = cx + nx * (v * halfW);
            vtx.y = cy + ny * (v * halfW);
            vtx.z = cup + twist + pn.noise(u * 4.1f, v * 3.1f) * 0.03f;
            vtx.u = u * 0.999f;
            vtx.v = (v + 1.0f) * 0.5f;
            vtx.nx = 0; vtx.ny = 0; vtx.nz = 1;
            m.vertices.push_back(vtx);
        }
    }
    for (int j = 0; j < NV; j++) {
        for (int i = 0; i < NU; i++) {
            uint32_t a = (uint32_t)(j * (NU + 1) + i);
            pushTri(m.indices, a, a + 1, a + (uint32_t)(NU + 1));
            pushTri(m.indices, a + 1, a + (uint32_t)(NU + 1) + 1, a + (uint32_t)(NU + 1));
        }
    }
    recalcNormals(m);
    m.textureIndex = TEX_DAND_BASE;   // 家族域(#2503 v10; FS专属分支不采样图集)
    return m;
}

} // namespace particles
