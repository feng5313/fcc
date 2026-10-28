// ============================================================================
// procedural_meshes2.cpp — 蒲公英家族轻羽毛 mesh 生成器 (#2432 / #2439 重制)
//
// Dandelion 类型(meshes[2]) 9变体: 变体表模式(variantOffsets),
//   v0-2 蒲公英 — 延用原有 generateDandelionMesh superset + 原纹理(#11462),
//          VS按variant选形态(半球/盘形/扇形), 全部带种子
//   v3-5 轻羽毛 — 本文件: 绒羽(down)/小羽(small contour)/尖翎羽(pointed)
//   v6-8 形状气球 — procedural_meshes3.cpp
//
// #2439 重制 — 参照蒲公英superset思路, 造型以3D几何为主(非平面面片+贴图):
//   羽轴 = 3D椭圆截面圆管(沿弯曲路径, 径向法线→真实受光)
//   羽枝 = 沿羽轴两侧密排的3D细条带(逐根出→弯扫向羽尖, z向杯形弧度),
//          密排重叠=致密羽片(参考图平行羽枝带); 绒区=3D波浪绒丝(蓬松)
//   参考图(风主#11511): 绒毛=细弯轴+波浪绒丝蓬松团; 小羽毛=粗轴+致密羽片
//          +天然缺刻+基部离散绒丝; 尖翎羽=金棕尖部渐变+白色绒底+尖锐轮廓
//   生成顺序: 羽枝先(自根向梢), 羽轴管最后 → 无深度合并pass中羽轴压羽枝基
//
// UV编码(与羽毛纹理 generateFeatherTextureLocal 严格配套):
//   u = 沿羽枝方向: 0=羽轴附着(浓) → 1=羽枝梢(柔边流苏)
//   v = 羽毛高度:   0=根部绒区 → 1=梢部(实心羽片/金棕渐变)
//   羽轴管: u=实心带(0.30+0.25t), v=环高度t
// ============================================================================
#include "particle_mesh.h"
#include "noise_engine.h"
#include <cmath>
#include <vector>
#include <array>

namespace particles {

static const float PI = 3.14159265f;

static inline void pushTri(std::vector<uint32_t>& idx, uint32_t a, uint32_t b, uint32_t c) {
    idx.push_back(a); idx.push_back(b); idx.push_back(c);
}
static inline float clampf01(float t) { return t < 0 ? 0 : (t > 1 ? 1 : t); }
static inline float lerpf_(float a, float b, float t) { return a + (b - a) * t; }
static inline float smoothT(float a, float b, float t) {
    float d = b - a; if (d <= 1e-6f) return t < a ? 0.0f : 1.0f;
    float x = clampf01((t - a) / d); return x * x * (3.0f - 2.0f * x);
}

// ----------------------------------------------------------------------------
// 3D羽轴管 — 沿中心路径(根→梢)的椭圆截面6边管, 径向法线
// UV: u=0.30+0.25t(纹理实心带), v=t(高度)
// ----------------------------------------------------------------------------
static void rachisTube(ParticleMesh& m, const std::vector<std::array<float,3>>& path,
                       float r0, float r1, float squash) {
    const int SIDES = 6;
    int n = (int)path.size();
    uint32_t base = (uint32_t)m.vertices.size();
    for (int i = 0; i < n; i++) {
        float t = (float)i / (n - 1);
        float rx = r0 + (r1 - r0) * t;
        float rz = rx * squash;
        int ip = i < n - 1 ? i + 1 : i, im = i > 0 ? i - 1 : i;
        float tx = path[ip][0] - path[im][0], ty = path[ip][1] - path[im][1],
              tz = path[ip][2] - path[im][2];
        float tl = sqrtf(tx*tx + ty*ty + tz*tz);
        if (tl < 1e-6f) { tx = 0; ty = 1; tz = 0; tl = 1; }
        tx /= tl; ty /= tl; tz /= tl;
        // 截面基向量: b=cross(t,Z)=(ty,-tx,0)≈+X向; n2=cross(t,b)
        float bx = ty, by = -tx, bz = 0.0f;
        float bl = sqrtf(bx*bx + by*by);
        if (bl < 1e-6f) { bx = 1; by = 0; bl = 1; }
        bx /= bl; by /= bl;
        float n2x = ty*bz - tz*by, n2y = tz*bx - tx*bz, n2z = tx*by - ty*bx;
        for (int k = 0; k < SIDES; k++) {
            float a = (float)k / SIDES * 2.0f * PI;
            float cc = cosf(a), ss = sinf(a);
            MeshVertex v;
            v.x = path[i][0] + bx*cc*rx + n2x*ss*rz;
            v.y = path[i][1] + by*cc*rx + n2y*ss*rz;
            v.z = path[i][2] + bz*cc*rx + n2z*ss*rz;
            // 椭圆法线 = b*cc/rx + n2*ss/rz (归一)
            float nx = bx*cc/rx + n2x*ss/rz, ny = by*cc/rx + n2y*ss/rz, nz = n2z*ss/rz;
            float nl = sqrtf(nx*nx + ny*ny + nz*nz);
            if (nl > 1e-6f) { nx /= nl; ny /= nl; nz /= nl; }
            v.u = 0.30f + 0.25f * t; v.v = t;
            v.nx = nx; v.ny = ny; v.nz = nz;
            m.vertices.push_back(v);
        }
    }
    for (int i = 0; i < n - 1; i++) for (int k = 0; k < SIDES; k++) {
        int k2 = (k + 1) % SIDES;
        uint32_t a0 = base + i*SIDES + k, b0 = base + i*SIDES + k2;
        uint32_t c0 = base + (i+1)*SIDES + k, d0 = base + (i+1)*SIDES + k2;
        pushTri(m.indices, a0, b0, c0);
        pushTri(m.indices, b0, d0, c0);
    }
}

// ----------------------------------------------------------------------------
// 4点折线条带(羽枝/绒丝通用) — 每点半宽hw[], 沿路径扫掠; UV u0v0(基部)→u1v1(梢)
// 宽度方向 w=cross(Z,t), 法线 n=cross(t,w) (平面羽枝→+Z面, 随倾角自然偏转)
// ----------------------------------------------------------------------------
static void stripPath4(ParticleMesh& m, const float pts[4][3], const float hw[4],
                       float u0, float v0, float u1, float v1) {
    uint32_t base = (uint32_t)m.vertices.size();
    for (int i = 0; i < 4; i++) {
        int ip = i < 3 ? i + 1 : i, im = i > 0 ? i - 1 : i;
        float tx = pts[ip][0]-pts[im][0], ty = pts[ip][1]-pts[im][1], tz = pts[ip][2]-pts[im][2];
        float tl = sqrtf(tx*tx + ty*ty + tz*tz);
        if (tl < 1e-6f) { tx = 0; ty = 1; tz = 0; tl = 1; }
        tx /= tl; ty /= tl; tz /= tl;
        float wx = -ty, wy = tx, wz = 0.0f;                 // cross(Z,t)
        float nx = ty*wz - tz*wy, ny = tz*wx - tx*wz, nz = tx*wy - ty*wx;  // cross(t,w)
        float nl = sqrtf(nx*nx + ny*ny + nz*nz);
        if (nl > 1e-6f) { nx /= nl; ny /= nl; nz /= nl; }
        float f = (float)i / 3.0f;
        float uu = u0 + (u1 - u0) * f, vv = v0 + (v1 - v0) * f;
        MeshVertex a;
        a.x = pts[i][0] + wx*hw[i]; a.y = pts[i][1] + wy*hw[i]; a.z = pts[i][2] + wz*hw[i];
        a.u = uu; a.v = vv; a.nx = nx; a.ny = ny; a.nz = nz;
        MeshVertex b;
        b.x = pts[i][0] - wx*hw[i]; b.y = pts[i][1] - wy*hw[i]; b.z = pts[i][2] - wz*hw[i];
        b.u = uu; b.v = vv; b.nx = nx; b.ny = ny; b.nz = nz;
        m.vertices.push_back(a); m.vertices.push_back(b);
    }
    for (int i = 0; i < 3; i++) {
        uint32_t a0 = base + i*2, b0 = base + i*2 + 1;
        uint32_t c0 = base + (i+1)*2, d0 = base + (i+1)*2 + 1;
        pushTri(m.indices, a0, b0, c0);
        pushTri(m.indices, b0, d0, c0);
    }
}

// ----------------------------------------------------------------------------
// 致密羽片羽枝 — 从羽轴点侧向伸出, 逐段扫向羽尖(sweep), z向杯形后倾(camber)
// height=附着点归一化高度(0根→1梢)→UV v; vSpan=羽枝纵向抬升量
// ----------------------------------------------------------------------------
static void vaneBarb(ParticleMesh& m, float ax, float ay, float side, float len,
                     float phi0 /*与+Y夹角rad*/, float sweepRad, float camber,
                     const float hw[4], ptex::PerlinNoise2D& pn, float poff,
                     float height, float vSpan) {
    float pts[4][3];
    float x = ax, y = ay, z = 0.0f;
    float step = len / 3.0f;
    for (int i = 0; i < 4; i++) {
        float s = (float)i / 3.0f;
        float phi = phi0 - sweepRad * s;            // 梢段更贴羽轴=扫向羽尖
        pts[i][0] = x + pn.noise(poff, s * 4.1f) * 0.012f;   // 细部不规则
        pts[i][1] = y + pn.noise(poff + 2.9f, s * 4.1f) * 0.010f;
        pts[i][2] = z;
        if (i < 3) {
            x += side * sinf(phi) * step;
            y += cosf(phi) * step;
            float s2 = s + 1.0f / 3.0f;
            z -= camber * (s2 * s2 - s * s);        // 杯形累计后倾
        }
    }
    stripPath4(m, pts, hw, 0.03f, height, 0.97f, height + vSpan);
}

// ----------------------------------------------------------------------------
// 椭球端点绒丝(#2439R3 风主: 绒区呈椭球/绒球状而非片状) — 绒丝从轴anchor
// 伸向椭球表面随机点(均匀球面采样→全向3D蓬松), 路径perlin波动=杂乱,
// jit=长度/波动抖动(0.5~1.2), 梢部回缩=长短不一
// ----------------------------------------------------------------------------
static void filamentEllipsoid(ParticleMesh& m, const float anchor[3],
                              float cx, float cy, float cz,
                              float rx, float ry, float rz,
                              const float hw[4], float jit,
                              ptex::PerlinNoise2D& pn, float poff,
                              float v0, float vSpan) {
    float n1 = pn.noise(poff, 1.7f);                // [-1,1] 均匀球面采样
    float n2 = pn.noise(poff + 3.9f, 5.1f);
    float th = acosf(clampf01(n1));
    float ph = n2 * PI;
    float dx = sinf(th) * cosf(ph), dy = cosf(th), dz = sinf(th) * sinf(ph);
    float tx = cx + rx * dx, ty = cy + ry * dy, tz = cz + rz * dz;
    float pts[4][3];
    for (int i = 0; i < 4; i++) {
        float s = (float)i / 3.0f;
        float wx = pn.noise(poff + 11.3f, s * 2.9f) * 0.10f * s * jit;
        float wz = pn.noise(poff + 17.9f, s * 2.9f) * 0.10f * s * jit;
        pts[i][0] = anchor[0] + (tx - anchor[0]) * s + wx;
        pts[i][1] = anchor[1] + (ty - anchor[1]) * s;
        pts[i][2] = anchor[2] + (tz - anchor[2]) * s + wz;
    }
    float retract = 0.72f + 0.26f * clampf01(jit);  // 长短不一
    for (int k = 0; k < 3; k++)
        pts[3][k] = anchor[k] + (pts[3][k] - anchor[k]) * retract;
    stripPath4(m, pts, hw, 0.02f, v0, 1.0f, v0 + vSpan);
}

// 路径插值(t=0根→1梢)
static void pathAt(const std::vector<std::array<float,3>>& path, float t, float out[3]) {
    int n = (int)path.size();
    float fi = t * (n - 1);
    int i0 = (int)fi; if (i0 > n - 2) i0 = n - 2;
    float f = fi - i0;
    for (int k = 0; k < 3; k++) out[k] = lerpf_(path[i0][k], path[i0 + 1][k], f);
}

// ----------------------------------------------------------------------------
// generateFeatherMesh — 3种轻羽毛 (参考图风主#11511, 质心居中供翻滚)
// kind 0: 绒羽 — 细弯金属丝状轴 + 全周3D波浪绒丝蓬松团(椭圆包络)
// kind 1: 小羽 — 粗轴贯穿 + 上段致密羽片(天然缺刻) + 基部离散绒丝
// kind 2: 尖翎羽 — 细长轴 + 尖锐包络致密羽片(金棕渐变纹理) + 白色绒底
// ----------------------------------------------------------------------------
ParticleMesh generateFeatherMesh(int kind, int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D pn(seed);
    auto rnd = [&](float x) { return clampf01(0.5f + 0.5f * pn.noise(x * 1.37f, 7.31f)); };
    float centerY = 0.5f;

    if (kind == 0) {
        // ---- 绒羽(#2439R3 风主: 椭球状非片状): 绒丝伸向椭球表面随机点
        //      (全向3D蓬松), 细短轴贯穿; 长丝/杂乱保持R2 ----
        const int AXN = 12;
        std::vector<std::array<float,3>> path(AXN);
        for (int i = 0; i < AXN; i++) {
            float t = (float)i / (AXN - 1);
            path[i] = { 0.06f*t*t + 0.03f*sinf(t*2.2f), t * 0.74f, 0.03f*sinf(3.1f*t + 1.0f) };
        }
        const int NF = 84;
        const float hwF[4] = { 0.009f, 0.008f, 0.006f, 0.0025f };
        for (int i = 0; i < NF; i++) {
            float t = 0.05f + 0.90f * (float)(i + 0.5f) / NF;
            float anchor[3]; pathAt(path, t, anchor);
            filamentEllipsoid(m, anchor, 0.02f, 0.38f, 0.0f,
                              0.55f, 0.62f, 0.55f,
                              hwF, 0.55f + 0.55f * rnd(i),
                              pn, i * 0.53f, t / 0.74f, 0.30f);
        }
        rachisTube(m, path, 0.010f, 0.004f, 1.0f);               // 细短轴(藏绒团)
        centerY = 0.48f;

    } else if (kind == 1) {
        // ---- 小羽: 粗轴 + 上62%致密羽片(含天然缺刻) + 下段离散绒丝 ----
        const int AXN = 12;
        std::vector<std::array<float,3>> path(AXN);
        for (int i = 0; i < AXN; i++) {
            float t = (float)i / (AXN - 1);
            path[i] = { 0.045f*t*t, t * 1.02f, -0.03f*sinf(PI*t) };
        }
        // 致密羽枝: 34/侧, 密排重叠→实心羽片(参考图平行羽枝带)
        const int per = 34;
        const float hwV[4] = { 0.014f, 0.013f, 0.011f, 0.004f };
        for (int i = 0; i < per; i++) {
            float t = lerpf_(0.30f, 0.985f, (float)(i + 0.5f) / per);
            float e = clampf01((t - 0.30f) / 0.685f);
            float env = powf(sinf(PI * clampf01(e * 0.94f + 0.03f)), 0.85f);   // 圆头顶部
            float len = 0.10f + 0.24f * env;
            // 天然缺刻(参考图羽片边缘开裂): 两处窄带大幅缩短
            if ((t > 0.485f && t < 0.535f) || (t > 0.76f && t < 0.80f)) len *= 0.45f;
            float phi0 = lerpf_(64.0f, 40.0f, e) * PI / 180.0f;
            float h = t / 1.02f;
            for (int sgn = -1; sgn <= 1; sgn += 2) {
                float anchor[3]; pathAt(path, t, anchor);
                float jj = (sgn > 0 ? 0.0f : 40.0f) + i;
                vaneBarb(m, anchor[0], anchor[1], (float)sgn,
                         len * (0.92f + 0.16f * rnd(jj)), phi0, 26.0f*PI/180.0f, 0.13f,
                         hwV, pn, jj * 1.1f, h, len * 0.55f);
            }
        }
        // 根部绒球(#2439R3 风主: 鹅绒级长且杂乱且呈绒球状) — 绒丝伸向根部
        // 小椭球表面(全向3D蓬松); 上半羽片(vaneBarb)保持22:00原样
        const int ND = 18;
        const float hwF[4] = { 0.010f, 0.009f, 0.006f, 0.0025f };
        for (int i = 0; i < ND; i++) {
            float t = lerpf_(0.02f, 0.30f, (float)(i + 0.5f) / ND);
            float anchor[3]; pathAt(path, t, anchor);
            filamentEllipsoid(m, anchor, 0.0f, 0.17f, 0.0f,
                              0.42f, 0.40f, 0.42f,
                              hwF, 0.55f + 0.55f * rnd(i + 8.9f),
                              pn, 30.0f + i, t / 1.02f, 0.30f);
        }
        rachisTube(m, path, 0.034f, 0.012f, 0.7f);               // 粗轴贯穿(参考图)
        centerY = 0.52f;

    } else {
        // ---- 尖翎羽: 细长轴 + 尖锐包络致密羽片 + 白色绒底(参考图金上白下) ----
        const int AXN = 14;
        std::vector<std::array<float,3>> path(AXN);
        for (int i = 0; i < AXN; i++) {
            float t = (float)i / (AXN - 1);
            path[i] = { 0.02f*t*t, t * 1.05f, -0.04f*sinf(PI*t) };
        }
        const int per = 36;
        const float hwV[4] = { 0.013f, 0.012f, 0.010f, 0.004f };
        for (int i = 0; i < per; i++) {
            float t = lerpf_(0.42f, 1.0f, (float)(i + 0.5f) / per);
            float e = clampf01((t - 0.42f) / 0.58f);
            // 尖锐包络: 下部(绒界处)骤起→峰(约30%)→线性收尖
            float env = (e < 0.26f) ? smoothT(0.0f, 0.26f, e) : (1.0f - e);
            float len = (0.045f + 0.235f * env);
            if (t > 0.66f && t < 0.70f) len *= 0.72f;           // 一处浅缺刻
            float phi0 = lerpf_(58.0f, 32.0f, e) * PI / 180.0f;
            float h = t / 1.05f;
            for (int sgn = -1; sgn <= 1; sgn += 2) {
                float anchor[3]; pathAt(path, t, anchor);
                float asym = (sgn > 0) ? 1.0f : 0.86f;          // 微不对称(真实飞羽)
                float jj = (sgn > 0 ? 0.0f : 50.0f) + i;
                vaneBarb(m, anchor[0], anchor[1], (float)sgn,
                         len * asym * (0.94f + 0.12f * rnd(jj)), phi0, 24.0f*PI/180.0f, 0.15f,
                         hwV, pn, jj * 1.1f, h, len * 0.5f);
            }
        }
        // 白色绒球底(#2439R3 风主: 鹅绒级长且杂乱且呈绒球状, 上半羽片原样)
        const int ND = 18;
        const float hwF[4] = { 0.010f, 0.009f, 0.006f, 0.0025f };
        for (int i = 0; i < ND; i++) {
            float t = lerpf_(0.02f, 0.42f, (float)(i + 0.5f) / ND);
            float anchor[3]; pathAt(path, t, anchor);
            filamentEllipsoid(m, anchor, 0.0f, 0.24f, 0.0f,
                              0.46f, 0.44f, 0.46f,
                              hwF, 0.55f + 0.55f * rnd(i + 4.3f),
                              pn, 44.0f + i, t / 1.05f, 0.30f);
        }
        rachisTube(m, path, 0.026f, 0.006f, 0.7f);
        centerY = 0.53f;
    }

    (void)centerY;
    // bbox居中+特征归一(#2439R2: 长绒丝/长根绒后解析质心失效 → bbox接管;
    // 高度>1.35(其他变体域)时等比缩回, 羽丝相对比例保留=视觉蓬松不缩水)
    {
        float mn[3] = { 1e9f, 1e9f, 1e9f }, mx[3] = { -1e9f, -1e9f, -1e9f };
        for (const auto& v : m.vertices) {
            float p[3] = { v.x, v.y, v.z };
            for (int k = 0; k < 3; k++) {
                if (p[k] < mn[k]) mn[k] = p[k];
                if (p[k] > mx[k]) mx[k] = p[k];
            }
        }
        float cy = (mn[1] + mx[1]) * 0.5f;
        float spanY = mx[1] - mn[1];
        float norm = (spanY > 1.35f) ? 1.35f / spanY : 1.0f;
        for (auto& v : m.vertices) {
            v.y = (v.y - cy) * norm;
            v.x *= norm;
            v.z *= norm;
        }
    }

    m.textureIndex = 5;
    return m;
}

} // namespace particles
