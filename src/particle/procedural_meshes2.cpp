// ============================================================================
// procedural_meshes2.cpp — 蒲公英家族轻羽毛 mesh 生成器 (#2432)
//
// Dandelion 类型(meshes[2]) 9变体: 变体表模式(variantOffsets),
//   v0-2 蒲公英 — 延用原有 generateDandelionMesh superset + 原纹理(#11462),
//          VS按variant选形态(半球/盘形/扇形), 全部带种子
//   v3-5 轻羽毛 — 本文件: 绒羽(down)/小羽(small contour)/尖翎羽(pointed)
//   v6-8 形状气球 — procedural_meshes3.cpp
//
// UV编码与原有蒲公英笔刷截面纹理一致(sampler clamp, 纹理=中心亮密边缘柔):
//   绒丝/羽枝 quad: u=0基部(密)→1梢部(柔边), v=0/1左右边缘
//   羽轴条带: u=0.5(纹理中心密区), v=路径参数(根→梢)
// 参考图(风主#11460): 绒毛=弯轴+大量柔软发散绒丝蓬松椭圆;
//   小羽毛=粗轴+上段密羽片+基部绒丝分离; 尖羽毛=细长尖轮廓羽片渐变基部绒毛
// ============================================================================
#include "particle_mesh.h"
#include "noise_engine.h"
#include <cmath>
#include <vector>

namespace particles {

static const float PI = 3.14159265f;

static inline void pushTri(std::vector<uint32_t>& idx, uint32_t a, uint32_t b, uint32_t c) {
    idx.push_back(a); idx.push_back(b); idx.push_back(c);
}
static inline float clampf01(float t) { return t < 0 ? 0 : (t > 1 ? 1 : t); }

// ----------------------------------------------------------------------------
// 羽毛局部件
// ----------------------------------------------------------------------------
// 羽轴条带: 沿弯曲路径(ax[],ay[])的窄quad strip, 面+Z; UV u=0.5中心区 v=路径
static void featherRachis(ParticleMesh& m, const std::vector<float>& ax,
                          const std::vector<float>& ay, float w0, float w1) {
    int n = (int)ax.size();
    uint32_t base = (uint32_t)m.vertices.size();
    for (int i = 0; i < n; i++) {
        float ft = (float)i / (n - 1);
        float w = w0 + (w1 - w0) * ft;
        int ip = i < n - 1 ? i + 1 : i, im = i > 0 ? i - 1 : i;
        float tx = ax[ip] - ax[im], ty = ay[ip] - ay[im];
        float tl = sqrtf(tx * tx + ty * ty);
        if (tl < 1e-5f) { tx = 0; ty = 1; tl = 1; }
        float px = -ty / tl * w, py = tx / tl * w;
        MeshVertex v0 = { ax[i] - px, ay[i] - py, 0.012f, 0.5f, ft, 0, 0, 1 };
        MeshVertex v1 = { ax[i] + px, ay[i] + py, 0.012f, 0.5f, ft, 0, 0, 1 };
        m.vertices.push_back(v0); m.vertices.push_back(v1);
    }
    for (int i = 0; i < n - 1; i++) {
        uint32_t a = base + i * 2;
        pushTri(m.indices, a, a + 1, a + 3);
        pushTri(m.indices, a, a + 3, a + 2);
    }
}

// 单根羽枝/绒丝: 从羽轴点向侧伸展的细quad, 2段可弯 — UV延用笔刷截面
// (u=0基部密→0.5中→1.0梢部柔边, v=0/1左右边缘; 与蒲公英绒毛quad一致)
static void featherBarb(ParticleMesh& m, float ax, float ay, float side,
                        float len, float angle /*与+Y夹角rad*/, float w,
                        float curl, ptex::PerlinNoise2D& pn, float pnOff) {
    float dx = sinf(angle) * side, dy = cosf(angle);
    float mx = ax + dx * len * 0.5f, my = ay + dy * len * 0.5f;
    float ex = ax + dx * len, ey = ay + dy * len;
    // 梢部自然下弯(curl) + perlin不规则
    float bend = curl * len;
    ey -= bend * 0.4f;
    ex += pn.noise(pnOff, ay * 6.0f) * 0.10f * len;
    ey -= fabsf(pn.noise(pnOff + 3.3f, ay * 6.0f)) * 0.22f * len;
    // 宽度: 基细-中宽-梢尖
    float w0 = w * 0.55f, w1 = w, w2 = w * 0.25f;
    float ox = -dy * side, oy = dx * side;
    uint32_t base = (uint32_t)m.vertices.size();
    MeshVertex v0 = { ax + ox * w0, ay + oy * w0, 0.010f, 0.0f, 0.0f, 0, 0, 1 };
    MeshVertex v1 = { ax - ox * w0, ay - oy * w0, 0.010f, 0.0f, 1.0f, 0, 0, 1 };
    MeshVertex v2 = { mx + ox * w1, my + oy * w1, 0.006f, 0.5f, 1.0f, 0, 0, 1 };
    MeshVertex v3 = { mx - ox * w1, my - oy * w1, 0.006f, 0.5f, 0.0f, 0, 0, 1 };
    MeshVertex v4 = { ex + ox * w2, ey + oy * w2, 0.002f, 1.0f, 1.0f, 0, 0, 1 };
    MeshVertex v5 = { ex - ox * w2, ey - oy * w2, 0.002f, 1.0f, 0.0f, 0, 0, 1 };
    m.vertices.push_back(v0); m.vertices.push_back(v1);
    m.vertices.push_back(v2); m.vertices.push_back(v3);
    m.vertices.push_back(v4); m.vertices.push_back(v5);
    pushTri(m.indices, base, base + 1, base + 3);
    pushTri(m.indices, base, base + 3, base + 2);
    pushTri(m.indices, base + 2, base + 3, base + 5);
    pushTri(m.indices, base + 2, base + 5, base + 4);
}

// ----------------------------------------------------------------------------
// generateFeatherMesh — 3种轻羽毛 (参考图风主#11460)
// kind 0: 绒羽(down) — 细长弯羽轴 + 两侧大量柔软发散绒丝, 蓬松椭圆轮廓
// kind 1: 小羽(small contour) — 粗短羽轴, 上段密排羽片, 基部绒丝离散
// kind 2: 尖翎羽(pointed) — 长直羽轴, 窄长尖轮廓羽片, 底部绒毛
// 坐标: 羽轴沿+Y (根y=0 梢y=1), 面朝+Z
// ----------------------------------------------------------------------------
ParticleMesh generateFeatherMesh(int kind, int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D pn(seed);

    if (kind == 0) {
        // ---- 绒羽: C形弯羽轴 + 两侧大量柔软发散绒丝(椭圆包络) ----
        const int AXN = 14;
        std::vector<float> ax(AXN), ay(AXN);
        float L = 0.92f;
        for (int i = 0; i < AXN; i++) {
            float t = (float)i / (AXN - 1);
            ax[i] = 0.10f * t * t + 0.02f * sinf(t * PI);
            ay[i] = t * L;
        }
        // #2434: 宽度×~2.5 — 18px显示尺寸下原宽度亚像素不可见(羽枝≈0.14px)
        featherRachis(m, ax, ay, 0.034f, 0.020f);
        const int per = 26;
        for (int i = 0; i < per; i++) {
            float t = (float)(i + 0.5f) / per;
            float env = sqrtf(std::max(0.0f, 1.0f - powf(2.0f * t - 1.0f, 2.0f)));  // 椭圆
            float len = 0.16f + 0.30f * env;
            float ang = (58.0f + 26.0f * t) * PI / 180.0f;
            int ai = i * (AXN - 1) / per;
            float idx = (float)i / per * 10.0f;
            featherBarb(m, ax[ai], ay[ai], +1, len, ang, 0.020f, 0.55f, pn, idx);
            featherBarb(m, ax[ai], ay[ai], -1, len, ang, 0.020f, 0.55f, pn, idx + 5.5f);
        }
        // 梢部散絮
        for (int k = 0; k < 6; k++) {
            float ang = (70.0f + 14.0f * k / 6.0f) * PI / 180.0f;
            featherBarb(m, ax[AXN - 1], ay[AXN - 1], k % 2 ? 1.f : -1.f,
                        0.10f + 0.05f * (k % 3), ang, 0.014f, 0.7f, pn, 20.0f + k);
        }
    } else if (kind == 1) {
        // ---- 小羽: 粗短羽轴, 上55%密排羽片, 下45%离散绒丝 ----
        const int AXN = 14;
        std::vector<float> ax(AXN), ay(AXN);
        float L = 0.80f;
        for (int i = 0; i < AXN; i++) {
            float t = (float)i / (AXN - 1);
            ax[i] = 0.045f * t * t;
            ay[i] = t * L;
        }
        // #2434: 加宽至18px可见量级
        featherRachis(m, ax, ay, 0.048f, 0.026f);
        const int topN = 15;
        for (int i = 0; i < topN; i++) {
            float t = 0.42f + 0.56f * (float)i / (topN - 1);
            int ai = (int)(t * (AXN - 1));
            float env = sinf(PI * clampf01((t - 0.42f) / 0.56f));
            float len = 0.10f + 0.20f * env;
            float ang = (32.0f + 18.0f * (t - 0.42f)) * PI / 180.0f;
            featherBarb(m, ax[ai], ay[ai], +1, len, ang, 0.032f, 0.16f, pn, (float)i);
            featherBarb(m, ax[ai], ay[ai], -1, len, ang, 0.032f, 0.16f, pn, (float)i + 7.7f);
        }
        const int botN = 9;
        for (int i = 0; i < botN; i++) {
            float t = 0.04f + 0.38f * (float)i / (botN - 1);
            int ai = (int)(t * (AXN - 1));
            float len = 0.09f + 0.13f * (1.0f - t);
            float ang = (56.0f + 20.0f * t) * PI / 180.0f;
            featherBarb(m, ax[ai], ay[ai], +1, len, ang, 0.020f, 0.5f, pn, 30.0f + i);
            featherBarb(m, ax[ai], ay[ai], -1, len, ang, 0.020f, 0.5f, pn, 35.0f + i);
        }
    } else {
        // ---- 尖翎羽: 长直羽轴, 窄长尖轮廓羽片(宽度包络), 底部绒毛 ----
        const int AXN = 18;
        std::vector<float> ax(AXN), ay(AXN);
        float L = 1.05f;
        for (int i = 0; i < AXN; i++) {
            float t = (float)i / (AXN - 1);
            ax[i] = 0.02f * t * t;
            ay[i] = t * L;
        }
        // #2434: 加宽至18px可见量级
        featherRachis(m, ax, ay, 0.042f, 0.014f);
        const int vN = 20;
        for (int i = 0; i < vN; i++) {
            float t = 0.16f + 0.82f * (float)i / (vN - 1);
            int ai = (int)(t * (AXN - 1));
            float ph = clampf01((t - 0.16f) / 0.82f);
            float env = powf(sinf(PI * powf(ph, 0.78f)), 0.9f);   // 尖翎包络: 偏上最大
            float len = 0.055f + 0.26f * env;
            float ang = (26.0f + 14.0f * ph) * PI / 180.0f;
            featherBarb(m, ax[ai], ay[ai], +1, len, ang, 0.030f, 0.12f, pn, (float)i * 1.1f);
            featherBarb(m, ax[ai], ay[ai], -1, len, ang, 0.030f, 0.12f, pn, (float)i * 1.1f + 9.9f);
        }
        for (int i = 0; i < 7; i++) {
            float t = 0.02f + 0.13f * (float)i / 6.0f;
            int ai = (int)(t * (AXN - 1));
            float ang = (60.0f + 16.0f * t) * PI / 180.0f;
            featherBarb(m, ax[ai], ay[ai], i % 2 ? 1.f : -1.f, 0.08f + 0.04f * (i % 3),
                        ang, 0.018f, 0.55f, pn, 44.0f + i);
        }
    }
    m.textureIndex = 5;
    return m;
}

} // namespace particles
