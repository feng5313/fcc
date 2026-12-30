// ============================================================================
// procedural_meshes4.cpp — 器物家族 mesh 生成器 (#2605)
//
// 10种程序化器物(单位归一化: y∈[-0.5,0.5], x/z≤±0.5; 真实长宽比):
//   0 啤酒瓶  长颈旋转体: 瓶身鼓+溜肩+直颈+瓶唇+皇冠盖+凹瓶底(punt)
//   1 易拉罐  细高罐: 直壁+缩颈+翻缘凸楞+嵌入式拉环
//   2 瓷花瓶  S曲线旋转体: 圈足+鼓腹+溜肩+细颈+外撇口(口沿内壁+内底)
//   3 瓦罐    水缸: 圆润卵形大腹+浅收口+厚口沿外翻(敞口内壁暗色)
//   4 木箱    立方体板条箱(#2662): 面板盒+4角柱+上下框沿凸缘(外廓±0.5)
//   5 宝箱    圆弧盖箱: 矩形基座+半椭圆挤出盖+3铁箍+锁扣牌
//   6 油桶    55加仑桶: 直壁+双加强筋环+顶嵌双盖(大注口+小透气口)
//   7 橡木桶  酒桶: 鼓形桶板旋转面+双钢箍+顶部木塞
//   8 足球    UV球(贴图: 截角二十面体黑白五角形纹)
//   9 网球    UV球(贴图: 荧光黄绒面+白缝曲线)
//
// UV约定: u=经度/横向[0,1](缝在u=0), v=纵向[0,1](0=底部) — 与
// ptex::Texture行序(bottom-to-top)一致; 全mesh封闭 → recalcMeshNormals
// 的signed volume整体朝向校正保证法线恒外向。
// ============================================================================
#include "particle_mesh.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>
#include "math_const.h"   // refine4 P1-4: PI 常量单源

namespace particles {
namespace {

const float PI = kPi;

inline void pushTri(std::vector<uint32_t>& idx, uint32_t a, uint32_t b, uint32_t c) {
    idx.push_back(a); idx.push_back(b); idx.push_back(c);
}

struct UvRect { float u0, v0, u1, v1; };
// 全域矩形(默认)
const UvRect kUvFull = {0.0f, 0.0f, 1.0f, 1.0f};

// 旋转面轮廓点(t无需均匀; y自动归一到[-0.5,0.5], r按最大径归一不超过0.5)
struct ProfPt { float y, r; };

// 分段三次平滑插值(Hermite, 端点切线=邻边斜率) — 比cos插值更贴控制点
// ★r(y)单值插值: 轮廓y必须严格单调递增(口沿内折等需拆成单调段或用唇内折
// 单值近似), 否则段查找错位产生畸形面(初版y/r双插值共用r数据=瓶罐全成锥的根因)
inline float hermiteAt(const std::vector<ProfPt>& p, float y) {
    int n = (int)p.size();
    if (n == 0) return 0.0f;
    if (n == 1 || y <= p[0].y) return p[0].r;
    if (y >= p[n - 1].y) return p[n - 1].r;
    int i = 0;
    while (i + 1 < n && y > p[i + 1].y) i++;
    float y0 = p[i].y, y1 = p[i + 1].y;
    float r0 = p[i].r, r1 = p[i + 1].r;
    float span = y1 - y0;
    if (span <= 1e-6f) return r1;
    float u = (y - y0) / span;
    // 端点斜率(Catmull-Rom型, 端点用单侧) — 斜率对r沿y求导
    float m0 = (i > 0) ? (r1 - p[i - 1].r) / (y1 - p[i - 1].y)
                       : (r1 - r0) / span;
    float m1 = (i + 2 < n) ? (p[i + 2].r - r0) / (p[i + 2].y - y0)
                           : (r1 - r0) / span;
    float u2 = u * u, u3 = u2 * u;
    return (2 * u3 - 3 * u2 + 1) * r0 + (u3 - 2 * u2 + u) * span * m0
         + (-2 * u3 + 3 * u2) * r1 + (u3 - u2) * span * m1;
}

// 旋转面: prof轮廓(bottom→top, y严格单调), rings细分×seg经度;
// v=t=y高度参数(0底..1顶, 与纹理band对应), u=经度
// 轮廓含r≈0端点时自动闭合成极点(法线经recalc焊接统一)
void addRevSurf(ParticleMesh& m, const std::vector<ProfPt>& prof,
                int rings, int seg) {
    float yMin = prof.front().y, yMax = prof.back().y;
    float ySpan = yMax - yMin;
    if (ySpan <= 1e-5f) return;
    // 径向归一: 保持比例, 最大r=0.5基准(整体y已归一, r同乘y缩放因子)
    float rMax = 0.0f;
    for (auto& p : prof) rMax = (p.r > rMax) ? p.r : rMax;
    if (rMax <= 1e-5f) return;
    float yScale = 1.0f / ySpan;
    float rScale = yScale;   // 等比: 轮廓自身已按真实比例设计
    uint32_t base = (uint32_t)m.vertices.size();
    for (int j = 0; j <= rings; j++) {
        float t = (float)j / rings;
        float yq = yMin + t * ySpan;         // 采样高度(y域)
        float r = hermiteAt(prof, yq) * rScale;  // r(y)单值
        float y = t - 0.5f;                  // 环高度均匀(y∝t, v=t一致)
        for (int i = 0; i <= seg; i++) {
            float a = (float)i / seg * 2.0f * PI;
            // u微收(0.001..0.999): 防图集rect边缘双线性渗色
            float u = (float)i / seg * 0.998f + 0.001f;
            MeshVertex v;
            v.x = r * cosf(a); v.y = y; v.z = r * sinf(a);
            v.u = u; v.v = t;
            v.nx = 0; v.ny = 0; v.nz = 1;
            m.vertices.push_back(v);
        }
    }
    for (int j = 0; j < rings; j++) {
        for (int i = 0; i < seg; i++) {
            uint32_t a = base + j * (seg + 1) + i;
            pushTri(m.indices, a, a + (seg + 1), a + 1);
            pushTri(m.indices, a + 1, a + (seg + 1), a + (seg + 1) + 1);
        }
    }
}

// 环箍(torus): cy高度, 主半径R, 管半径r; u/v环面参数(贴图窄条)
void addTorus(ParticleMesh& m, float cy, float R, float r,
              int maj, int min, const UvRect& uv) {
    uint32_t base = (uint32_t)m.vertices.size();
    for (int j = 0; j <= maj; j++) {
        float a = (float)j / maj * 2.0f * PI;
        for (int i = 0; i <= min; i++) {
            float b = (float)i / min * 2.0f * PI;
            float cx = (R + r * cosf(b)) * cosf(a);
            float cz = (R + r * cosf(b)) * sinf(a);
            MeshVertex v;
            v.x = cx; v.y = cy + r * sinf(b); v.z = cz;
            v.u = uv.u0 + (float)j / maj * (uv.u1 - uv.u0);
            v.v = uv.v0 + (float)i / min * (uv.v1 - uv.v0);
            v.nx = 0; v.ny = 0; v.nz = 1;
            m.vertices.push_back(v);
        }
    }
    for (int j = 0; j < maj; j++) for (int i = 0; i < min; i++) {
        uint32_t a = base + j * (min + 1) + i;
        pushTri(m.indices, a, a + (min + 1), a + 1);
        pushTri(m.indices, a + 1, a + (min + 1), a + (min + 1) + 1);
    }
}

// 轴对齐盒: 中心(cx,cy,cz)+半尺寸; uvFB/uvLR/uvTB=前後/左右/上下UV矩形
// 面**: +Z前, -Z後, +X右, -X左, +Y上, -Y下; 外向绕序
void addBox(ParticleMesh& m, float cx, float cy, float cz,
            float hx, float hy, float hz, const UvRect& uvFB,
            const UvRect& uvLR, const UvRect& uvTB) {
    float x0 = cx - hx, x1 = cx + hx, y0 = cy - hy, y1 = cy + hy,
          z0 = cz - hz, z1 = cz + hz;
    uint32_t b = (uint32_t)m.vertices.size();
    auto quad = [&](float ax, float ay, float az, float bx, float by, float bz,
                    float ex, float ey, float ez, const UvRect& rc) {
        // a=左上 b=左下 e=右上(沿u右v下) — 4顶点2三角
        uint32_t q = (uint32_t)m.vertices.size();
        auto pv = [&](float px, float py, float pz, float u, float vv) {
            MeshVertex v; v.x = px; v.y = py; v.z = pz;
            v.u = rc.u0 + u * (rc.u1 - rc.u0);
            v.v = rc.v0 + vv * (rc.v1 - rc.v0);
            v.nx = 0; v.ny = 0; v.nz = 1;
            m.vertices.push_back(v);
        };
        float dx = ex - ax, dy = ey - ay, dz = ez - az;   // u方向
        float ddx = bx - ax, ddy = by - ay, ddz = bz - az; // v向下方向
        pv(ax, ay, az, 0, 0);
        pv(ax + ddx, ay + ddy, az + ddz, 0, 1);
        pv(bx + dx, by + dy, bz + dz, 1, 1);
        pv(ax + dx, ay + dy, az + dz, 1, 0);
        pushTri(m.indices, q, q + 1, q + 2);
        pushTri(m.indices, q, q + 2, q + 3);
    };
    (void)b;
    quad(x0, y1, z1, x0, y0, z1, x1, y1, z1, uvFB);   // 前+Z (绕序由体积校正)
    quad(x1, y1, z0, x1, y0, z0, x0, y1, z0, uvFB);   // 後-Z
    quad(x1, y1, z1, x1, y0, z1, x1, y1, z0, uvLR);   // 右+X
    quad(x0, y1, z0, x0, y0, z0, x0, y1, z1, uvLR);   // 左-X
    quad(x0, y1, z0, x0, y1, z1, x1, y1, z0, uvTB);   // 上+Y
    quad(x0, y0, z1, x0, y0, z0, x1, y0, z1, uvTB);   // 下-Y
}

// UV球: seg经度×rings纬度, v=0南极(底)..1北极(顶)
void addSphere(ParticleMesh& m, float cx, float cy, float cz, float r,
               int seg, int rings, const UvRect& uv) {
    uint32_t base = (uint32_t)m.vertices.size();
    for (int j = 0; j <= rings; j++) {
        float phi = (float)j / rings * PI;
        float rs = sinf(phi), yn = cosf(phi);
        for (int i = 0; i <= seg; i++) {
            float th = (float)i / seg * 2.0f * PI;
            MeshVertex v;
            v.x = cx + r * rs * cosf(th);
            v.y = cy + r * yn;
            v.z = cz + r * rs * sinf(th);
            v.u = uv.u0 + ((float)i / seg * 0.998f + 0.001f) * (uv.u1 - uv.u0);
            v.v = uv.v0 + (float)j / rings * (uv.v1 - uv.v0);
            v.nx = 0; v.ny = 0; v.nz = 1;
            m.vertices.push_back(v);
        }
    }
    for (int j = 0; j < rings; j++) for (int i = 0; i < seg; i++) {
        uint32_t a = base + j * (seg + 1) + i;
        pushTri(m.indices, a, a + (seg + 1), a + 1);
        pushTri(m.indices, a + 1, a + (seg + 1), a + (seg + 1) + 1);
    }
}

// 小凸台盖(绝对坐标): 底y0到y0+h, 半径r, 顶部圆角收心 — 用于桶盖/木塞
void addCylCap(ParticleMesh& m, float cx, float y0, float cz, float r,
               float h, int seg, const UvRect& uv) {
    uint32_t base = (uint32_t)m.vertices.size();
    const int rows = 5;
    for (int j = 0; j <= rows; j++) {
        float t = (float)j / rows;
        // t<0.75直壁; >0.75圆角收心(r乘cos收缩)
        float rr = (t < 0.75f) ? r
                               : r * cosf((t - 0.75f) / 0.25f * PI * 0.5f);
        float y = y0 + t * h;
        for (int i = 0; i <= seg; i++) {
            float a = (float)i / seg * 2.0f * PI;
            MeshVertex v;
            v.x = cx + rr * cosf(a); v.y = y; v.z = cz + rr * sinf(a);
            v.u = uv.u0 + ((float)i / seg * 0.998f + 0.001f) * (uv.u1 - uv.u0);
            v.v = uv.v0 + t * (uv.v1 - uv.v0);
            v.nx = 0; v.ny = 0; v.nz = 1;
            m.vertices.push_back(v);
        }
    }
    for (int j = 0; j < rows; j++) for (int i = 0; i < seg; i++) {
        uint32_t a = base + j * (seg + 1) + i;
        pushTri(m.indices, a, a + (seg + 1), a + 1);
        pushTri(m.indices, a + 1, a + (seg + 1), a + (seg + 1) + 1);
    }
    // 底面圆盘(封闭体积)
    uint32_t c = (uint32_t)m.vertices.size();
    MeshVertex cv{cx, y0, cz, (uv.u0 + uv.u1) * 0.5f, uv.v0, 0, 0, 1};
    m.vertices.push_back(cv);
    for (int i = 0; i < seg; i++)
        pushTri(m.indices, base + i, c, base + i + 1);
}

// 宝箱(kind 5): 基座(矩形箱)+半椭圆挤出盖+3铁箍+锁扣牌
// 盖: XY平面半椭圆弧(α∈[0,π])沿Z挤出, 前后端盖扇形封闭
void buildTreasureChest(ParticleMesh& m) {
    const float W = 0.5f;    // 半宽(x)
    const float D = 0.31f;   // 半深(z)
    const float baseTop = -0.08f, baseBot = -0.5f;
    const float lidH = 0.26f;   // 盖拱高
    const UvRect faceUv{0.02f, 0.03f, 0.98f, 0.38f};     // 前後: 板条(箍带走几何)
    const UvRect plankUv{0.02f, 0.72f, 0.98f, 0.86f};    // 侧面: 素板条
    const UvRect lidUv{0.02f, 0.40f, 0.98f, 0.70f};      // 盖: 沿弧板条
    const UvRect strapUv{0.04f, 0.88f, 0.12f, 0.995f};   // 铁箍窄条(铆钉)
    const UvRect lockUv{0.40f, 0.88f, 0.60f, 0.995f};    // 锁牌区
    // 基座
    addBox(m, 0.0f, (baseTop + baseBot) * 0.5f, 0.0f, W,
           (baseTop - baseBot) * 0.5f, D, faceUv, plankUv, plankUv);
    // 盖: 弧面(α×Z网格) — u沿z, v沿弧α
    {
        const int NA = 12, NZ = 6;
        uint32_t base = (uint32_t)m.vertices.size();
        for (int j = 0; j <= NA; j++) {
            float a = (float)j / NA * PI;          // 0=前(+z侧起点) .. π=後
            for (int i = 0; i <= NZ; i++) {
                float z = -D + (float)i / NZ * 2.0f * D;
                MeshVertex v;
                v.x = -W * cosf(a);
                v.y = baseTop + lidH * sinf(a);
                v.z = z;
                v.u = lidUv.u0 + ((float)i / NZ * 0.996f + 0.002f)
                                   * (lidUv.u1 - lidUv.u0);
                v.v = lidUv.v0 + (float)j / NA * (lidUv.v1 - lidUv.v0);
                v.nx = 0; v.ny = 0; v.nz = 1;
                m.vertices.push_back(v);
            }
        }
        for (int j = 0; j < NA; j++) for (int i = 0; i < NZ; i++) {
            uint32_t a = base + j * (NZ + 1) + i;
            pushTri(m.indices, a, a + (NZ + 1), a + 1);
            pushTri(m.indices, a + 1, a + (NZ + 1), a + (NZ + 1) + 1);
        }
        // 前后端盖(半椭圆扇形): z=±D
        for (int faceZ = 0; faceZ < 2; faceZ++) {
            float z = faceZ ? D : -D;
            uint32_t cb = (uint32_t)m.vertices.size();
            MeshVertex c0{0.0f, baseTop, z,
                          (lidUv.u0 + lidUv.u1) * 0.5f, lidUv.v0, 0, 0, 1};
            m.vertices.push_back(c0);
            for (int j = 0; j <= NA; j++) {
                float a = (float)j / NA * PI;
                MeshVertex v;
                v.x = -W * cosf(a);
                v.y = baseTop + lidH * sinf(a);
                v.z = z;
                v.u = lidUv.u0 + (0.5f - 0.45f * cosf(a))
                                   * (lidUv.u1 - lidUv.u0);
                v.v = lidUv.v0 + sinf(a) * (lidUv.v1 - lidUv.v0);
                v.nx = 0; v.ny = 0; v.nz = 1;
                m.vertices.push_back(v);
            }
            for (int j = 0; j < NA; j++)
                pushTri(m.indices, cb, cb + 1 + j + 1, cb + 1 + j);
        }
        // 盖底封条(基座顶接缝, 薄盒闭合体积)
        addBox(m, 0.0f, baseTop - 0.006f, 0.0f, W * 0.985f, 0.006f,
               D * 0.985f, plankUv, plankUv, plankUv);
    }
    // 3铁箍(前后竖条+盖顶横条): x=±0.34, 0
    for (float c : {-0.34f, 0.0f, 0.34f}) {
        addBox(m, c, (baseTop + baseBot) * 0.5f, D + 0.012f, 0.036f,
               (baseTop - baseBot) * 0.5f, 0.012f, strapUv, strapUv, strapUv);
        addBox(m, c, (baseTop + baseBot) * 0.5f, -D - 0.012f, 0.036f,
               (baseTop - baseBot) * 0.5f, 0.012f, strapUv, strapUv, strapUv);
        // 盖顶横条: 该x处盖面高度 y = baseTop + lidH·sin(α), cosα=|c|/W
        float ca = (float)c / W;
        if (ca > -1.0f && ca < 1.0f) {
            float yS = baseTop + lidH * sinf(acosf(ca)) + 0.010f;
            addBox(m, c, yS, 0.0f, 0.036f, 0.012f, D + 0.016f,
                   strapUv, strapUv, strapUv);
        }
    }
    // 锁扣牌+搭扣(前脸中轴)
    addBox(m, 0.0f, -0.245f, D + 0.016f, 0.085f, 0.075f, 0.014f,
           lockUv, lockUv, lockUv);
    addBox(m, 0.0f, -0.152f, D + 0.013f, 0.030f, 0.048f, 0.011f,
           lockUv, lockUv, lockUv);
}

}  // namespace

// ----------------------------------------------------------------------------
// generateArtifactMesh — 单个器物mesh(kind 0..9)
// ----------------------------------------------------------------------------
ParticleMesh generateArtifactMesh(int kind) {
    ParticleMesh m;
    if (kind == 0) {
        // 啤酒瓶: 凹瓶底+鼓身+溜肩+直颈+瓶唇+皇冠盖
        // 真实比例: h240mm×d66mm → d/h≈0.28(body r≈0.145)
        addRevSurf(m, {
            {0.000f, 0.002f}, {0.012f, 0.068f}, {0.026f, 0.118f},
            {0.040f, 0.137f}, {0.058f, 0.141f}, {0.230f, 0.146f},
            {0.440f, 0.144f}, {0.520f, 0.134f}, {0.575f, 0.092f},
            {0.620f, 0.052f}, {0.655f, 0.047f}, {0.800f, 0.044f},
            {0.830f, 0.047f}, {0.862f, 0.056f}, {0.876f, 0.058f},
            {0.882f, 0.061f}, {0.928f, 0.059f}, {0.950f, 0.042f},
            {0.965f, 0.000f},
        }, 30, 24);
    } else if (kind == 1) {
        // 易拉罐: 凹底+直壁+缩颈+翻缘+嵌入式盖+拉环
        // 真实比例: h115mm×d66mm → d/h≈0.57(r≈0.25)
        addRevSurf(m, {
            {0.000f, 0.002f}, {0.010f, 0.132f}, {0.024f, 0.210f},
            {0.040f, 0.242f}, {0.055f, 0.250f}, {0.640f, 0.250f},
            {0.700f, 0.241f}, {0.760f, 0.207f}, {0.790f, 0.202f},
            {0.806f, 0.212f}, {0.818f, 0.201f}, {0.836f, 0.138f},
            {0.852f, 0.075f}, {0.864f, 0.010f}, {0.870f, 0.002f},
        }, 26, 26);
        // 拉环(盖面小盒+铆钉凸台) — 盖面y: r=0.075处≈0.479, 中心0.5
        addBox(m, 0.0f, 0.483f, 0.0f, 0.075f, 0.006f, 0.026f,
               {0.04f, 0.90f, 0.12f, 0.97f}, {0.04f, 0.90f, 0.12f, 0.97f},
               {0.04f, 0.90f, 0.12f, 0.97f});
        addBox(m, 0.0f, 0.489f, 0.0f, 0.018f, 0.007f, 0.018f,
               {0.13f, 0.90f, 0.18f, 0.97f}, {0.13f, 0.90f, 0.18f, 0.97f},
               {0.13f, 0.90f, 0.18f, 0.97f});
    } else if (kind == 2) {
        // 瓷花瓶: 圈足+鼓腹+溜肩+细颈+外撇口+唇内折平顶收心
        // (y严格单调; 敞口内壁改为唇内折+平顶, 内腔暗色走贴图v≥0.97)
        addRevSurf(m, {
            {0.000f, 0.002f}, {0.012f, 0.062f}, {0.035f, 0.118f},
            {0.060f, 0.148f}, {0.120f, 0.232f}, {0.235f, 0.318f},
            {0.335f, 0.334f}, {0.440f, 0.298f}, {0.540f, 0.190f},
            {0.640f, 0.108f}, {0.830f, 0.100f}, {0.900f, 0.126f},
            {0.950f, 0.168f}, {0.965f, 0.172f}, {0.972f, 0.150f},
            {0.986f, 0.146f}, {1.000f, 0.002f},
        }, 34, 26);
    } else if (kind == 3) {
        // 瓦罐(标准水缸形, 风主参考13478320.jpg): 平底(底外缘r≈56%腹径,
        // 风主令尖底必须平底)+圆润卵形大腹(d/h≈0.84, 最高点v≈0.49)+浅收口
        // +厚口沿外翻(唇外缘r≈0.36绝对)+敞口无盖(轮廓止于内壁r>0,
        // 顶部开口洞, 贴图v≥0.978暗色=内壁)
        addRevSurf(m, {
            {0.000f, 0.209f}, {0.012f, 0.216f}, {0.038f, 0.243f},
            {0.085f, 0.285f}, {0.150f, 0.326f}, {0.235f, 0.356f},
            {0.335f, 0.370f}, {0.430f, 0.371f}, {0.530f, 0.368f},
            {0.625f, 0.356f}, {0.705f, 0.336f}, {0.775f, 0.311f},
            {0.822f, 0.287f}, {0.838f, 0.298f}, {0.852f, 0.318f},
            {0.858f, 0.317f}, {0.866f, 0.288f}, {0.884f, 0.265f},
        }, 32, 26);
        // 平底封盖圆盘(y=-0.5平面, 法线朝下; 绕序同addCylCap底盖)
        {
            const float rScale = 1.0f / 0.884f;   // addRevSurf内部径向归一
            const float rBot = 0.209f * rScale;
            uint32_t base = (uint32_t)m.vertices.size();
            const int seg = 26;
            for (int i = 0; i <= seg; i++) {
                float a = (float)i / seg * 2.0f * PI;
                MeshVertex v;
                v.x = rBot * cosf(a); v.y = -0.5f; v.z = rBot * sinf(a);
                v.u = (float)i / seg * 0.998f + 0.001f;
                v.v = 0.0f;   // 采底部火痕暗色
                v.nx = 0; v.ny = 0; v.nz = 1;
                m.vertices.push_back(v);
            }
            MeshVertex c;
            c.x = 0; c.y = -0.5f; c.z = 0;
            c.u = 0.5f; c.v = 0.0f;
            c.nx = 0; c.ny = 0; c.nz = 1;
            m.vertices.push_back(c);
            for (int i = 0; i < seg; i++)
                pushTri(m.indices, base + i, (uint32_t)(m.vertices.size() - 1),
                        base + i + 1);
        }
    } else if (kind == 4) {
        // 木箱(#2662风主#12539/#12540+#12552+#12553: 严格对齐参考图, 立方体
        // 封闭板条箱): 外层板条盒(4壁竖板+顶底横板盖, 顶底与侧面同u跨距
        // [0.03,0.97]/4板=板条宽度逐面严格一致#12553) + 顶/底扁平边条框 —
        // 风主#12552令: 无钉子, 四垂直边无边条, 仅顶/底有边条;
        // 外廓恒±0.5立方(×kArtMeshScale 2.083 = 标准0.5m木箱);
        // 板缝/木纹走贴图分区(FRAME条带横纹素木)
        const UvRect face{0.03f, 0.03f, 0.97f, 0.50f};    // 前後壁: 4竖板
        const UvRect side{0.03f, 0.53f, 0.97f, 0.72f};    // 左右壁: 4竖板
        const UvRect tb{0.03f, 0.75f, 0.97f, 0.90f};      // 盒体顶底(藏于盖板下)
        const UvRect frame{0.03f, 0.93f, 0.97f, 0.995f};  // 边条: 横纹素木
        // #12553板缝等宽根治: 盖板可视域=边条内缘±0.39(0.78), 旧全跨距映射
        // 的两侧板被边条裁掉外段0.08→可见0.155/0.235/0.235/0.155宽窄不一。
        // 盖板UV的v跨距外扩[0.7310,0.9200](v(z)=0.8255+0.2011z), 使tb带缝行
        // 200/210/220(v中心0.7863/0.8255/0.8647)精确映射到z=-0.195/0/+0.195
        // =可视域四等分点→可见4板×0.195全等, 板端延伸藏边条下(真实板条箱)
        const UvRect tbOver{0.03f, 0.7310f, 0.97f, 0.9200f};
        // 壁体(±0.4685, y[-0.442,0.442]): 4壁竖板, 顶/底面藏于盖板下
        addBox(m, 0, 0, 0, 0.4685f, 0.442f, 0.4685f, face, side, tb);
        // 顶/底盖板(±0.4685同宽, 厚0.005, y[0.445,0.45]/[-0.45,-0.445]):
        // 4横板板缝落在可视域四等分点, 板端藏边条框下
        addBox(m, 0, 0.4475f, 0, 0.4685f, 0.0025f, 0.4685f,
               tbOver, tbOver, tbOver);
        addBox(m, 0, -0.4475f, 0, 0.4685f, 0.0025f, 0.4685f,
               tbOver, tbOver, tbOver);
        // 顶/底边条扁平框(y[±0.45,±0.50], 外缘±0.5内缘±0.39; 前後梁x±0.39与
        // 左右梁z±0.5精确平铺零z-fight)
        for (float sz : {-1.0f, 1.0f})
            addBox(m, 0, 0.475f, sz * 0.445f, 0.39f, 0.025f, 0.055f,
                   frame, frame, frame);
        for (float sx : {-1.0f, 1.0f})
            addBox(m, sx * 0.445f, 0.475f, 0, 0.055f, 0.025f, 0.5f,
                   frame, frame, frame);
        for (float sz : {-1.0f, 1.0f})
            addBox(m, 0, -0.475f, sz * 0.445f, 0.39f, 0.025f, 0.055f,
                   frame, frame, frame);
        for (float sx : {-1.0f, 1.0f})
            addBox(m, sx * 0.445f, -0.475f, 0, 0.055f, 0.025f, 0.5f,
                   frame, frame, frame);
    } else if (kind == 5) {
        // 宝箱: 基座+半椭圆挤出盖+3铁箍+锁扣
        buildTreasureChest(m);
    } else if (kind == 6) {
        // 油桶: 直壁+双加强筋+顶嵌双盖
        addRevSurf(m, {
            {0.000f, 0.002f}, {0.012f, 0.150f}, {0.028f, 0.258f},
            {0.045f, 0.304f}, {0.062f, 0.318f}, {0.175f, 0.322f},
            {0.200f, 0.350f}, {0.218f, 0.354f}, {0.236f, 0.350f},
            {0.262f, 0.322f}, {0.500f, 0.322f}, {0.738f, 0.322f},
            {0.764f, 0.350f}, {0.782f, 0.354f}, {0.800f, 0.350f},
            {0.825f, 0.322f}, {0.938f, 0.318f}, {0.955f, 0.304f},
            {0.965f, 0.268f}, {0.972f, 0.002f},
        }, 36, 28);
        // 注口盖+透气口盖(嵌在顶面r≈0.10处, 表面y≈0.494-0.497)
        const UvRect capUv{0.42f, 0.90f, 0.50f, 0.99f};
        addCylCap(m, 0.105f, 0.493f, 0.0f, 0.055f, 0.030f, 14, capUv);
        addCylCap(m, -0.115f, 0.494f, 0.0f, 0.034f, 0.024f, 12, capUv);
    } else if (kind == 7) {
        // 橡木桶: 鼓形桶板+双钢箍+顶木塞
        addRevSurf(m, {
            {0.000f, 0.002f}, {0.018f, 0.180f}, {0.048f, 0.242f},
            {0.065f, 0.252f}, {0.180f, 0.292f}, {0.320f, 0.328f},
            {0.500f, 0.340f}, {0.680f, 0.328f}, {0.820f, 0.292f},
            {0.935f, 0.252f}, {0.952f, 0.242f}, {0.982f, 0.180f},
            {1.000f, 0.002f},
        }, 30, 24);
        // 双钢箍: 桶肩收窄处(y=±0.40, 体r≈0.264)箍外露~0.03
        const UvRect hoopUv{0.30f, 0.90f, 0.40f, 0.99f};
        addTorus(m, -0.40f, 0.270f, 0.026f, 24, 8, hoopUv);
        addTorus(m, 0.40f, 0.270f, 0.026f, 24, 8, hoopUv);
        // 顶部木塞凸台(顶面r=0.044处y≈0.496)
        addCylCap(m, 0.0f, 0.495f, 0.0f, 0.044f, 0.016f, 12,
                  UvRect{0.44f, 0.90f, 0.52f, 0.99f});
    } else if (kind == 8) {
        // 足球: UV球(贴图=截角二十面体黑白纹)
        addSphere(m, 0.0f, 0.0f, 0.0f, 0.5f, 32, 20, kUvFull);
    } else if (kind == 9) {
        // 网球: UV球(贴图=荧光黄绒面+白缝)
        addSphere(m, 0.0f, 0.0f, 0.0f, 0.5f, 24, 16, kUvFull);
    } else if (kind >= 10 && kind <= 15) {
        // ===== 碎片mesh(#2605风主#12292: 破损1.0=3~6真碎片粒子) =====
        // 每碎片独立物理: 继承母体速度+温和分离+自由落体+落地停驻+
        // 按材质浮沉(木/球皮浮, 金属/玻璃/瓷/陶沉)
        // 10木 11金属 12玻璃 13瓷 14陶 15球皮 — 单位域缩到[-0.5,0.5]³
        if (kind == 10) {
            // 木板碎片: 不规则薄板条(锯齿缘+弯曲) — 8边形挤出+双端帽
            const int NP = 8;
            float px[NP] = {-0.46f, -0.30f, -0.05f, 0.22f, 0.44f,
                            0.40f, 0.10f, -0.32f};
            float pz[NP] = {-0.10f, -0.22f, -0.16f, -0.20f, -0.02f,
                            0.20f, 0.26f, 0.18f};
            float th = 0.055f;
            auto bendAt = [](float u) { return sinf(u * 3.1f) * 0.06f; };
            uint32_t top = (uint32_t)m.vertices.size();
            for (int i = 0; i < NP; i++) {
                float u = (float)i / NP;
                MeshVertex v;
                v.x = px[i]; v.y = 0.5f - th - bendAt(u); v.z = pz[i];
                v.u = 0.03f + u * 0.94f; v.v = 0.30f;
                v.nx = 0; v.ny = 0; v.nz = 1;
                m.vertices.push_back(v);
            }
            uint32_t bot = (uint32_t)m.vertices.size();
            for (int i = 0; i < NP; i++) {
                float u = (float)i / NP;
                MeshVertex v;
                v.x = px[i]; v.y = -0.5f + th - bendAt(u); v.z = pz[i];
                v.u = 0.03f + u * 0.94f; v.v = 0.68f;
                v.nx = 0; v.ny = 0; v.nz = 1;
                m.vertices.push_back(v);
            }
            // 侧面带(封闭棱柱侧壁)
            for (int i = 0; i < NP; i++) {
                int j = (i + 1) % NP;
                pushTri(m.indices, top + i, top + j, bot + i);
                pushTri(m.indices, top + j, bot + j, bot + i);
            }
            // 上下端帽(扇形)
            uint32_t ct = (uint32_t)m.vertices.size();
            {
                MeshVertex v;
                v.x = 0.0f; v.y = 0.5f - th; v.z = 0.02f;
                v.u = 0.5f; v.v = 0.10f; v.nx = 0; v.ny = 0; v.nz = 1;
                m.vertices.push_back(v);
            }
            uint32_t cb = (uint32_t)m.vertices.size();
            {
                MeshVertex v;
                v.x = 0.0f; v.y = -0.5f + th; v.z = 0.02f;
                v.u = 0.5f; v.v = 0.92f; v.nx = 0; v.ny = 0; v.nz = 1;
                m.vertices.push_back(v);
            }
            for (int i = 0; i < NP; i++) {
                int j = (i + 1) % NP;
                pushTri(m.indices, ct, top + j, top + i);
                pushTri(m.indices, cb, bot + i, bot + j);
            }
        } else if (kind == 11) {
            // 金属碎片: 弯曲薄板(圆柱壳段, 带折角)
            const int NA = 6, NZ = 4;
            float R = 0.55f, arc = 1.9f;
            for (int side = 0; side < 2; side++) {
                float yo = side ? 0.026f : -0.026f;
                uint32_t base = (uint32_t)m.vertices.size();
                for (int j = 0; j <= NA; j++) {
                    float a = -arc * 0.5f + (float)j / NA * arc;
                    for (int i = 0; i <= NZ; i++) {
                        float z = -0.5f + (float)i / NZ;
                        MeshVertex v;
                        v.x = -sinf(a) * R * 0.85f;
                        v.y = (cosf(a) - 0.56f) * R + yo
                              + (float)i / NZ * 0.10f;
                        v.z = z * 0.62f;
                        v.u = 0.05f + (float)j / NA * 0.90f;
                        v.v = side ? 0.66f : 0.32f;
                        v.nx = 0; v.ny = 0; v.nz = 1;
                        m.vertices.push_back(v);
                    }
                }
                for (int j = 0; j < NA; j++) for (int i = 0; i < NZ; i++) {
                    uint32_t a = base + j * (NZ + 1) + i;
                    pushTri(m.indices, a, a + (NZ + 1), a + 1);
                    pushTri(m.indices, a + 1, a + (NZ + 1), a + (NZ + 1) + 1);
                }
            }
        } else if (kind == 12) {
            // 玻璃碎片: 尖锐三棱楔(四面体拉伸)
            MeshVertex A{-0.34f, -0.38f, -0.22f, 0.10f, 0.14f, 0, 0, 1};
            MeshVertex B{0.40f, -0.30f, -0.28f, 0.88f, 0.12f, 0, 0, 1};
            MeshVertex C{0.18f, -0.44f, 0.42f, 0.62f, 0.88f, 0, 0, 1};
            MeshVertex D{-0.26f, -0.36f, 0.38f, 0.16f, 0.86f, 0, 0, 1};
            MeshVertex E{-0.02f, 0.48f, 0.04f, 0.46f, 0.50f, 0, 0, 1};
            uint32_t b = (uint32_t)m.vertices.size();
            for (const MeshVertex& v : {A, B, C, D, E})
                m.vertices.push_back(v);
            auto tri = [&](int a, int c, int d) {
                pushTri(m.indices, b + a, b + c, b + d);
            };
            tri(0, 1, 4); tri(1, 2, 4); tri(2, 3, 4); tri(3, 0, 4);
            tri(0, 3, 2); tri(0, 2, 1);
        } else if (kind == 13 || kind == 15) {
            // 瓷/球皮碎片: 弧面壳片(球冠切片, 带厚度)
            // 球皮(kind15)曲率更大+边缘白缝带
            float R = (kind == 13) ? 0.9f : 0.62f;
            float yc = (kind == 13) ? -0.62f : -0.28f;
            float arcU = 1.6f, arcV = 1.1f, th = 0.030f;
            const int NU = 5, NV = 4;
            for (int side = 0; side < 2; side++) {
                float Ro = side ? 0.0f : th;
                uint32_t base = (uint32_t)m.vertices.size();
                for (int j = 0; j <= NV; j++) {
                    float av = -arcV * 0.5f + (float)j / NV * arcV;
                    // 边缘收缩(碎片不规则)
                    float shrink = 1.0f - powf(fabsf((float)j / NV - 0.5f) * 2.0f,
                                               2.2f) * 0.32f;
                    for (int i = 0; i <= NU; i++) {
                        float au = -arcU * 0.5f + (float)i / NU * arcU;
                        float rr = (R - Ro) * shrink;
                        MeshVertex v;
                        v.x = sinf(au) * rr;
                        v.y = yc + cosf(au) * cosf(av) * (R - Ro);
                        v.z = sinf(av) * cosf(au) * rr * 0.9f;
                        v.u = 0.05f + (float)i / NU * 0.90f;
                        v.v = side ? 0.68f : 0.30f;
                        v.nx = 0; v.ny = 0; v.nz = 1;
                        m.vertices.push_back(v);
                    }
                }
                for (int j = 0; j < NV; j++) for (int i = 0; i < NU; i++) {
                    uint32_t a = base + j * (NU + 1) + i;
                    pushTri(m.indices, a, a + (NU + 1), a + 1);
                    pushTri(m.indices, a + 1, a + (NU + 1), a + (NU + 1) + 1);
                }
            }
        } else if (kind == 14) {
            // 陶碎片: 粗陶块(不规则六面体, 角被磨圆的盒)
            addBox(m, 0.0f, -0.1f, 0.0f, 0.42f, 0.30f, 0.30f,
                   {0.08f, 0.10f, 0.55f, 0.58f},
                   {0.60f, 0.10f, 0.92f, 0.55f},
                   {0.08f, 0.62f, 0.55f, 0.94f});
            // 凸裂面(斜切角块)
            addBox(m, -0.16f, 0.22f, -0.06f, 0.24f, 0.16f, 0.20f,
                   {0.08f, 0.10f, 0.55f, 0.58f},
                   {0.60f, 0.10f, 0.92f, 0.55f},
                   {0.08f, 0.62f, 0.55f, 0.94f});
        }
    }
    // #12366 尺寸根治(风主令: 默认大小10保持, 模型比例=真实物体): 器物
    // kind0-9顶点直接烘焙真实比例 — VS无mesh归一化(vs_particle_mesh
    // worldPos=pos+rp*size*screenScale), 烘焙后所有消费方(随机变体发射/
    // 钉定摆放/碎片切割/破损morph增量)自动获得真实尺寸, 不依赖任何发射
    // 链乘算。锚=啤酒瓶0.24m; 碎片kind10-15为独立单位域mesh不缩放
    // (splitArtifactMesh切割烘焙后whole → 碎片mesh/质心自动带比例)。
    if (kind >= 0 && kind < 10) {
        static const float kArtMeshScale[10] = {
            1.000f, 0.479f, 1.250f, 1.042f, 2.083f,
            1.750f, 3.667f, 3.583f, 0.917f, 0.279f};
        const float s = kArtMeshScale[kind];
        for (auto &v : m.vertices) { v.x *= s; v.y *= s; v.z *= s; }
    }
    recalcMeshNormals(m);
    return m;
}

// ----------------------------------------------------------------------------
// 器物Voronoi破碎器(#2605风主#12304/#12337/#12343: 三角形细分任意切割,
// 禁经纬规则剖分) — 3A标准Cell Fracture: 随机站点中分面(任意斜向)对mesh
// 做半空间切割, 穿越三角形Sutherland-Hodgman精确细分(交点吸附切割面),
// 断口noise位移=粗糙锯齿茬口, 断面凸包扇形cap
// ----------------------------------------------------------------------------
void splitArtifactMesh(const ParticleMesh& src, int kind,
                       ParticleMesh& whole, ParticleMesh pieces[6],
                       float centroids[6][3]) {
    whole = src;   // uvRaw/textureIndex等元数据继承
    for (int pc = 0; pc < 6; pc++) pieces[pc] = ParticleMesh();
    if (centroids)   // #12349: 空片=(99,99,99)哨兵(GPU user.yzw寻址域)
        for (int pc = 0; pc < 6; pc++) {
            centroids[pc][0] = 99.0f;
            centroids[pc][1] = 99.0f;
            centroids[pc][2] = 99.0f;
        }
    // 变瘪变体(#12304风主): 易拉罐1/油桶6(踩瘪压瘪)+球8/9(泄气)走morph
    // 模块(vs_morph), 不切割不碎裂 — pieces留空
    if (kind == 1 || kind == 6 || kind >= 8) return;

    // ---- RNG + 3D value noise(断口粗糙度; 位置确定性=cap/墙顶点位移一致) ----
    uint32_t sdV = 2605u + (uint32_t)kind * 977u;
    auto rndV = [&sdV]() {
        sdV = sdV * 1664525u + 1013904223u;
        return (sdV >> 8) / 16777216.0f;
    };
    auto hashI = [](int x, int y, int z, uint32_t s) {
        uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u
                   + (uint32_t)z * 1274126177u + s * 2654435761u + 0x9E3779B9u;
        h ^= h >> 13; h *= 1103515245u; h ^= h >> 16;
        return (float)(h & 0xFFFFFFu) * (1.0f / 16777216.0f);
    };
    auto noise3 = [&](float x, float y, float z) {
        const float fx = floorf(x), fy = floorf(y), fz = floorf(z);
        float tx = x - fx, ty = y - fy, tz = z - fz;
        tx = tx * tx * (3.0f - 2.0f * tx);
        ty = ty * ty * (3.0f - 2.0f * ty);
        tz = tz * tz * (3.0f - 2.0f * tz);
        const int X = (int)fx, Y = (int)fy, Z = (int)fz;
        float c[8];
        int ci = 0;
        for (int dz = 0; dz <= 1; dz++)
            for (int dy = 0; dy <= 1; dy++)
                for (int dx = 0; dx <= 1; dx++)
                    c[ci++] = hashI(X + dx, Y + dy, Z + dz, sdV ^ 0xA5A5u);
        const float c00 = c[0] + (c[1] - c[0]) * tx;
        const float c10 = c[2] + (c[3] - c[2]) * tx;
        const float c01 = c[4] + (c[5] - c[4]) * tx;
        const float c11 = c[6] + (c[7] - c[6]) * tx;
        const float c0 = c00 + (c10 - c00) * ty;
        const float c1 = c01 + (c11 - c01) * ty;
        return c0 + (c1 - c0) * tz;
    };

    const int nVtx = (int)src.vertices.size();
    float mcx = 0.0f, mcy = 0.0f, mcz = 0.0f;
    for (auto& v : src.vertices) { mcx += v.x; mcy += v.y; mcz += v.z; }
    const float invM = 1.0f / (float)nVtx;
    mcx *= invM; mcy *= invM; mcz *= invM;

    // ---- 1) Voronoi站点: 表面随机顶点向质心随机收缩(0.45~0.85) → 贴壁
    //         薄壳cell(碎片大小天然不均) + 最小间距(防退化细条cell) ----
    const int nSite = 4 + (int)(rndV() * 2.99f);   // 4~6片
    float sx[6] = {0}, sy[6] = {0}, sz[6] = {0};
    int nReal = 0;
    for (int k = 0; k < nSite; k++) {
        for (int tries = 0; tries < 24; tries++) {
            const MeshVertex& pv0 =
                src.vertices[(int)(rndV() * (float)(nVtx - 1))];
            const float pull = 0.45f + rndV() * 0.40f;
            const float tx = (pv0.x - mcx) * pull + mcx + (rndV() - 0.5f) * 0.10f;
            const float ty = (pv0.y - mcy) * pull + mcy + (rndV() - 0.5f) * 0.10f;
            const float tz = (pv0.z - mcz) * pull + mcz + (rndV() - 0.5f) * 0.10f;
            float md2 = 1e9f;
            for (int j = 0; j < nReal; j++) {
                const float dd = (tx - sx[j]) * (tx - sx[j])
                               + (ty - sy[j]) * (ty - sy[j])
                               + (tz - sz[j]) * (tz - sz[j]);
                if (dd < md2) md2 = dd;
            }
            if (md2 > 0.030f || tries == 23) {   // 0.173²; 重试耗尽则放宽
                sx[nReal] = tx; sy[nReal] = ty; sz[nReal] = tz;
                nReal++;
                break;
            }
        }
    }
    if (nReal < 3) return;   // 退化兜底: whole=src保持完整(piece0语义)

    // 中分面表: cell k被pl[k][j]切割, dot(n,x)<d为k侧(保留侧)
    struct Plane { float nx, ny, nz, d; };
    Plane pl[6][6];
    for (int k = 0; k < nReal; k++) {
        for (int j = 0; j < nReal; j++) {
            if (j == k) continue;
            float vx = sx[j] - sx[k], vy = sy[j] - sy[k], vz = sz[j] - sz[k];
            const float L = sqrtf(vx * vx + vy * vy + vz * vz) + 1e-9f;
            vx /= L; vy /= L; vz /= L;
            pl[k][j].nx = vx; pl[k][j].ny = vy; pl[k][j].nz = vz;
            pl[k][j].d = vx * (sx[j] + sx[k]) * 0.5f
                       + vy * (sy[j] + sy[k]) * 0.5f
                       + vz * (sz[j] + sz[k]) * 0.5f;
        }
    }

    // ---- 2) 逐cell半空间切割: 三角形细分(Sutherland-Hodgman, 绕序保持) —
    //         穿越三角形的每条边与平面求交生成新顶点(精确吸附到面),
    //         三角→(1~4)子三角扇; 与原网格经纬边完全无关 ----
    struct Cell {
        std::vector<MeshVertex> v;
        std::vector<uint32_t> idx;
        std::vector<int8_t> tag;   // 顶点来源切割面id(-1=原生)
        float cx = 0.0f, cy = 0.0f, cz = 0.0f;
        bool valid = false;
    };
    auto clipCell = [](Cell& c, int pid, const Plane& p) {
        const float EPS = 1e-4f;
        auto dist = [&](const MeshVertex& w) {
            return w.x * p.nx + w.y * p.ny + w.z * p.nz - p.d;
        };
        auto lerpV = [&](uint32_t a, uint32_t b, float da, float db) {
            const float t = da / (da - db);
            MeshVertex r;
            r.x = c.v[a].x + (c.v[b].x - c.v[a].x) * t;
            r.y = c.v[a].y + (c.v[b].y - c.v[a].y) * t;
            r.z = c.v[a].z + (c.v[b].z - c.v[a].z) * t;
            r.u = c.v[a].u + (c.v[b].u - c.v[a].u) * t;
            r.v = c.v[a].v + (c.v[b].v - c.v[a].v) * t;
            r.nx = c.v[a].nx + (c.v[b].nx - c.v[a].nx) * t;
            r.ny = c.v[a].ny + (c.v[b].ny - c.v[a].ny) * t;
            r.nz = c.v[a].nz + (c.v[b].nz - c.v[a].nz) * t;
            const float dr = r.x * p.nx + r.y * p.ny + r.z * p.nz - p.d;
            r.x -= dr * p.nx; r.y -= dr * p.ny; r.z -= dr * p.nz;
            c.v.push_back(r);
            c.tag.push_back((int8_t)pid);
            return (uint32_t)(c.v.size() - 1);
        };
        std::vector<uint32_t> out;
        out.reserve(c.idx.size());
        for (size_t t = 0; t + 2 < c.idx.size(); t += 3) {
            uint32_t id[3] = {c.idx[t], c.idx[t + 1], c.idx[t + 2]};
            float dd[3];
            int ss[3];
            for (int i = 0; i < 3; i++) {
                dd[i] = dist(c.v[id[i]]);
                ss[i] = (dd[i] > EPS) ? 1 : ((dd[i] < -EPS) ? -1 : 0);
                if (ss[i] == 0) {   // 贴面顶点吸附到面上(cap共面前提)
                    MeshVertex& w = c.v[id[i]];
                    w.x -= dd[i] * p.nx; w.y -= dd[i] * p.ny;
                    w.z -= dd[i] * p.nz;
                    dd[i] = 0.0f;
                }
            }
            if (ss[0] <= 0 && ss[1] <= 0 && ss[2] <= 0) {
                out.push_back(id[0]); out.push_back(id[1]);
                out.push_back(id[2]);
                continue;
            }
            if (ss[0] > 0 && ss[1] > 0 && ss[2] > 0) continue;
            // 边遍历细分: 内/外交替输出交点+内侧顶点(≤4点凸多边形)
            uint32_t poly[4];
            int np = 0;
            for (int e = 0; e < 3; e++) {
                const int cur = e, nxt = (e + 1) % 3;
                const bool cin = ss[cur] <= 0, nin = ss[nxt] <= 0;
                if (cin != nin)
                    poly[np++] = lerpV(id[cur], id[nxt], dd[cur], dd[nxt]);
                if (nin) poly[np++] = id[nxt];
            }
            for (int i = 1; i + 1 < np; i++) {
                out.push_back(poly[0]);
                out.push_back(poly[i]);
                out.push_back(poly[i + 1]);
            }
        }
        c.idx.swap(out);
    };

    Cell cell[6];
    for (int k = 0; k < nReal; k++) {
        Cell& c = cell[k];
        c.v = src.vertices;
        c.idx = src.indices;
        c.tag.assign(c.v.size(), (int8_t)-1);
        for (int j = 0; j < nReal; j++) {
            if (j == k) continue;
            clipCell(c, j, pl[k][j]);
        }
        c.valid = c.idx.size() >= 6;
        if (c.valid) {   // 质心(被引用顶点)
            std::vector<bool> used(c.v.size(), false);
            for (uint32_t i : c.idx) used[i] = true;
            float gx = 0.0f, gy = 0.0f, gz = 0.0f;
            int nU = 0;
            for (size_t i = 0; i < c.v.size(); i++) {
                if (!used[i]) continue;
                gx += c.v[i].x; gy += c.v[i].y; gz += c.v[i].z;
                nU++;
            }
            if (nU > 0) {
                c.cx = gx / (float)nU;
                c.cy = gy / (float)nU;
                c.cz = gz / (float)nU;
            } else {
                c.valid = false;
            }
        }
    }

    // ---- 3) cell排序: 质心y降序(piece0=最顶片 — VS裂缝/缺失档顶部先裂) ----
    int order[6];
    int nOrd = 0;
    for (int k = 0; k < nReal; k++)
        if (cell[k].valid) order[nOrd++] = k;
    if (nOrd == 0) return;   // 全退化: whole=src保持完整
    std::stable_sort(order, order + nOrd, [&](int a, int b) {
        return cell[a].cy > cell[b].cy;
    });

    // ---- 4) whole流: 全cell undisplaced三角形+piece编码法线(值拷贝,
    //         dmg=0时相邻cell共面顶点完全一致=完全缝合无缝) ----
    whole.vertices.clear();
    whole.indices.clear();
    whole.variantOffsets.clear();
    for (int r = 0; r < nOrd; r++) {
        Cell& c = cell[order[r]];
        const float tg = 1.0f + (float)r * 0.125f;   // VS: floor((len-1)*8+.5)
        for (size_t t = 0; t + 2 < c.idx.size(); t += 3) {
            const uint32_t wb = (uint32_t)whole.vertices.size();
            for (int i = 0; i < 3; i++) {
                MeshVertex v = c.v[c.idx[t + i]];
                v.nx *= tg; v.ny *= tg; v.nz *= tg;
                whole.vertices.push_back(v);
            }
            pushTri(whole.indices, wb, wb + 1, wb + 2);
        }
    }

    // ---- 5) 断口噪声位移(仅pieces流; whole已是独立值拷贝不受影响):
    //         切割面顶点沿面法线noise3位移 → 粗糙锯齿茬口; 噪声按位置取值
    //         → cap凸包顶点与墙体顶点位移天然一致(无裂缝) ----
    const float nAmp = 0.042f + rndV() * 0.020f;
    const float nFrq = 2.5f + rndV() * 2.5f;
    for (int r = 0; r < nOrd; r++) {
        Cell& c = cell[order[r]];
        const int k = order[r];
        std::vector<bool> used(c.v.size(), false);
        for (uint32_t i : c.idx) used[i] = true;
        for (size_t i = 0; i < c.v.size(); i++) {
            if (!used[i] || c.tag[i] < 0) continue;
            const Plane& p = pl[k][c.tag[i]];
            const float d = (noise3(c.v[i].x * nFrq + 13.7f,
                                    c.v[i].y * nFrq + 7.3f,
                                    c.v[i].z * nFrq + 3.1f) - 0.5f) * 2.0f
                              * nAmp
                          + (hashI((int)i * 31 + k, k, 1, sdV) - 0.5f)
                              * 0.012f;
            c.v[i].x += p.nx * d;
            c.v[i].y += p.ny * d;
            c.v[i].z += p.nz * d;
        }

        // ---- 6) 断面cap: 每切割面的幸存贴面顶点(tag==j)→平面2D凸包→
        //         扇形; 顶点取位移后位置=凹凸断口面; UV v=0.995暗色行 ----
        auto addCap = [&](int j) {
            const Plane& p = pl[k][j];
            // 平面正交基(e1×e2=n): hull CCW绕序→扇形法线=+n
            float e1x = 0.0f, e1y = 0.0f, e1z = 0.0f;
            if (fabsf(p.nx) < 0.7f) e1x = 1.0f; else e1y = 1.0f;
            const float dp = e1x * p.nx + e1y * p.ny + e1z * p.nz;
            e1x -= p.nx * dp; e1y -= p.ny * dp; e1z -= p.nz * dp;
            const float e1l =
                sqrtf(e1x * e1x + e1y * e1y + e1z * e1z) + 1e-9f;
            e1x /= e1l; e1y /= e1l; e1z /= e1l;
            const float e2x = p.ny * e1z - p.nz * e1y;
            const float e2y = p.nz * e1x - p.nx * e1z;
            const float e2z = p.nx * e1y - p.ny * e1x;
            struct P2 { float u, v; uint32_t id; };
            std::vector<P2> pts;
            // 越界根修: addCap逐j重入, 前轮已push cap顶点使 c.v.size()>used.size()
            // (used=cap前快照) — 以 used.size() 为界: cap新顶点本就不参与本轮hull
            for (size_t i = 0; i < used.size(); i++) {
                if (!used[i] || c.tag[i] != j) continue;
                P2 q;
                q.u = c.v[i].x * e1x + c.v[i].y * e1y + c.v[i].z * e1z;
                q.v = c.v[i].x * e2x + c.v[i].y * e2y + c.v[i].z * e2z;
                q.id = (uint32_t)i;
                pts.push_back(q);
            }
            if (pts.size() < 3) return;
            // 2D凸包(Andrew monotone chain, CCW)
            std::sort(pts.begin(), pts.end(),
                      [](const P2& a, const P2& b) {
                          return a.u < b.u || (a.u == b.u && a.v < b.v);
                      });
            auto cross2 = [](const P2& o, const P2& a, const P2& b) {
                return (a.u - o.u) * (b.v - o.v)
                     - (a.v - o.v) * (b.u - o.u);
            };
            std::vector<int> hull(2 * pts.size());
            int hk = 0;
            for (int i = 0; i < (int)pts.size(); i++) {
                while (hk >= 2 && cross2(pts[hull[hk - 2]],
                                         pts[hull[hk - 1]],
                                         pts[i]) <= 0.0f)
                    hk--;
                hull[hk++] = (int)i;
            }
            const int lower = hk + 1;
            for (int i = (int)pts.size() - 2; i >= 0; i--) {
                while (hk >= lower && cross2(pts[hull[hk - 2]],
                                             pts[hull[hk - 1]],
                                             pts[i]) <= 0.0f)
                    hk--;
                hull[hk++] = (int)i;
            }
            hull.resize(hk - 1);   // 末点=首点重复
            if ((int)hull.size() < 3) return;
            float mcu = 0.0f, mcv = 0.0f;
            for (int i : hull) { mcu += pts[i].u; mcv += pts[i].v; }
            mcu /= (float)hull.size();
            mcv /= (float)hull.size();
            float ccx = 0.0f, ccy = 0.0f, ccz = 0.0f;
            for (int i : hull) {
                const MeshVertex& w = c.v[pts[i].id];
                ccx += w.x; ccy += w.y; ccz += w.z;
            }
            ccx /= (float)hull.size();
            ccy /= (float)hull.size();
            ccz /= (float)hull.size();
            // cap朝向: cap中心-cell质心 与面法线同向→扇形(c,a,b)法线=+n朝外
            const float sgn = ((ccx - c.cx) * p.nx + (ccy - c.cy) * p.ny
                               + (ccz - c.cz) * p.nz >= 0.0f) ? 1.0f : -1.0f;
            uint32_t ci = (uint32_t)c.v.size();
            {
                MeshVertex v;
                v.x = ccx; v.y = ccy; v.z = ccz;
                v.u = 0.5f; v.v = 0.995f;   // 断面暗色行
                v.nx = 0; v.ny = 0; v.nz = 1;
                c.v.push_back(v);
                c.tag.push_back((int8_t)j);
            }
            const uint32_t h0 = (uint32_t)c.v.size();
            for (int i = 0; i < (int)hull.size(); i++) {
                const MeshVertex& w = c.v[pts[i].id];
                MeshVertex v;
                v.x = w.x; v.y = w.y; v.z = w.z;
                const float ang = atan2f(pts[i].v - mcv, pts[i].u - mcu);
                v.u = fabsf(ang / (2.0f * PI)) * 0.90f + 0.05f;
                v.v = 0.995f;
                v.nx = 0; v.ny = 0; v.nz = 1;
                c.v.push_back(v);
                c.tag.push_back((int8_t)j);
            }
            for (int i = 0; i < (int)hull.size(); i++) {
                const uint32_t a = h0 + (uint32_t)i;
                const uint32_t b =
                    h0 + (uint32_t)((i + 1) % (int)hull.size());
                if (sgn > 0.0f) pushTri(c.idx, ci, a, b);
                else pushTri(c.idx, ci, b, a);
            }
        };
        for (int j = 0; j < nReal; j++) {
            if (j == k) continue;
            addCap(j);
        }

        // ---- 7) piece输出: 质心化(碎片翻滚绕自身质心)+精确法线 ----
        if (centroids) {   // #12349: 碎片对齐=质心在whole物体坐标系偏移
            centroids[r][0] = c.cx;
            centroids[r][1] = c.cy;
            centroids[r][2] = c.cz;
        }
        for (auto& v : c.v) {
            v.x -= c.cx; v.y -= c.cy; v.z -= c.cz;
        }
        pieces[r].uvRaw = true;
        pieces[r].vertices = c.v;
        pieces[r].indices = c.idx;
        if (!pieces[r].valid()) pieces[r] = ParticleMesh();
        else recalcMeshNormals(pieces[r]);
    }
}

// ----------------------------------------------------------------------------
// 瘪态morph target增量流(#2605风主#12304): 易拉罐踩瘪/油桶压瘪/球泄气 —
// CPU一次性生成k=1终态形变(真实物理感: 局部凹陷/失稳褶皱/椭圆化),
// recalcMeshNormals精确法线; 返回与base展开流逐顶点对应的增量流
// (每顶点8float: Δpos.xyz,pad,Δnor.xyz,pad)。VS侧vs_morph按vfxB权重混合。
// ----------------------------------------------------------------------------
std::vector<float> deflateArtifactDelta(int kind) {
    ParticleMesh base = generateArtifactMesh(kind);
    ParticleMesh tgt = base;
    auto smooth01 = [](float a, float b, float x) {
        float t = (x - a) / (b - a);
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        return t * t * (3.0f - 2.0f * t);
    };
    if (kind == 1) {
        // 易拉罐踩瘪: 单侧凹陷+截面椭圆化+中段褶皱+顶底内折
        for (auto& v : tgt.vertices) {
            float body = 1.0f - smooth01(0.30f, 0.44f, fabsf(v.y));
            float ang = atan2f(v.z, v.x);
            // 截面椭圆化(x压瘪z外鼓) + 单侧凹陷(x>0踩入)
            float sx = 1.0f - 0.40f * body;
            float sz = 1.0f + 0.22f * body;
            float dip = (v.x > 0.0f) ? body * 0.34f * v.x * 2.0f : 0.0f;
            // 罐身径向褶皱(薄铝皮失稳)
            float wr = 1.0f + body * 0.035f
                     * (sinf(ang * 6.0f + 0.7f) + 0.6f * sinf(ang * 11.0f));
            v.x = (v.x * sx - dip) * wr;
            v.z = v.z * sz * wr;
            v.y *= 1.0f - 0.15f * (1.0f - body);   // 顶底面向内折
        }
    } else if (kind == 6) {
        // 油桶压瘪: 上下对压+椭圆化+大面积失稳波浪褶皱
        for (auto& v : tgt.vertices) {
            float body = 1.0f - smooth01(0.36f, 0.50f, fabsf(v.y));
            float ang = atan2f(v.z, v.x);
            float sx = 1.0f - 0.38f * body;
            float sz = 1.0f + 0.14f * body;
            // 桶身中段失稳大波浪(薄铁皮)
            float belt = 1.0f - fabsf(v.y) * 1.6f;
            if (belt < 0.0f) belt = 0.0f;
            float wr = 1.0f + body * (0.06f * sinf(ang * 4.0f + 0.3f)
                     + 0.04f * sinf(ang * 7.0f + 2.1f)) * (0.5f + belt);
            v.x = v.x * sx * wr;
            v.z = v.z * sz * wr;
            v.y *= 0.48f;   // 上下对压
        }
    } else {
        // 球泄气(8足球/9网球): y压扁+顶塌+侧波浪鼓+3方向凹陷+底平
        const float flatY = (kind == 8) ? 0.24f : 0.28f;
        auto n3 = [](float x, float y, float z) {
            float l = sqrtf(x * x + y * y + z * z) + 1e-9f;
            return std::make_tuple(x / l, y / l, z / l);
        };
        float d1x, d1y, d1z;
        std::tie(d1x, d1y, d1z) = n3(0.62f, 0.55f, 0.56f);
        float d2x, d2y, d2z;
        std::tie(d2x, d2y, d2z) = n3(-0.70f, 0.18f, 0.69f);
        float d3x, d3y, d3z;
        std::tie(d3x, d3y, d3z) = n3(0.15f, -0.92f, 0.36f);
        for (auto& v : tgt.vertices) {
            float ang = atan2f(v.z, v.x);
            // 顶塌: y>0压更狠
            float ny = v.y * flatY;
            if (v.y > 0.0f) ny -= v.y * 0.10f * (1.0f - flatY);
            // 侧鼓+松弛褶皱(皮多余起皱)
            float bulge = 1.0f + 0.16f + 0.07f * sinf(ang * 5.0f + 1.7f)
                        + 0.05f * sinf(ang * 8.0f + 0.4f);
            float nx = v.x * bulge, nz = v.z * bulge;
            // 3方向球面凹陷
            float nr = sqrtf(nx * nx + ny * ny + nz * nz) + 1e-9f;
            float ux = nx / nr, uy = ny / nr, uz = nz / nr;
            float dp1 = ux * d1x + uy * d1y + uz * d1z;
            float dp2 = ux * d2x + uy * d2y + uz * d2z;
            float dp3 = ux * d3x + uy * d3y + uz * d3z;
            if (dp1 > 0.0f) {
                float w1 = dp1 * dp1 * dp1 * 0.15f;
                nx -= d1x * w1; ny -= d1y * w1; nz -= d1z * w1;
            }
            if (dp2 > 0.0f) {
                float w2 = dp2 * dp2 * sqrtf(dp2) * 0.11f;
                nx -= d2x * w2; ny -= d2y * w2; nz -= d2z * w2;
            }
            if (dp3 > 0.0f) {
                float w3 = dp3 * dp3 * dp3 * 0.09f;
                nx -= d3x * w3; ny -= d3y * w3; nz -= d3z * w3;
            }
            v.x = nx; v.y = ny; v.z = nz;
            // 底部压平贴地
            if (v.y < -0.455f) v.y = -0.455f;
        }
    }
    recalcMeshNormals(tgt);
    // 增量流: 按base.indices展开序(与VS展开流逐顶点对应)
    std::vector<float> out;
    out.reserve(base.indices.size() * 8);
    for (uint32_t idx : base.indices) {
        const MeshVertex& b = base.vertices[idx];
        const MeshVertex& t = tgt.vertices[idx];
        out.push_back(t.x - b.x);
        out.push_back(t.y - b.y);
        out.push_back(t.z - b.z);
        out.push_back(0.0f);
        out.push_back(t.nx - b.nx);
        out.push_back(t.ny - b.ny);
        out.push_back(t.nz - b.nz);
        out.push_back(0.0f);
    }
    return out;
}

}  // namespace particles
