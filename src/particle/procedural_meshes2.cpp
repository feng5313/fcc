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
//          +天然缺刻+基部离散绒丝; 尖翎羽(#2510重写对照真实参考图)=通体丝状开放
//          结构: 基部圆润蓬松白羽缨→自然渐变混合带→梢部金色细丝根根分明急收细尖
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
#include "math_const.h"   // refine4 P1-4: PI 常量单源

namespace particles {

static const float PI = kPi;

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
                       float u0, float v0, float u1, float v1, int crossP = 0,
                       float vWing = 0.0f) {
    uint32_t base = (uint32_t)m.vertices.size();
    for (int i = 0; i < 4; i++) {
        int ip = i < 3 ? i + 1 : i, im = i > 0 ? i - 1 : i;
        float tx = pts[ip][0]-pts[im][0], ty = pts[ip][1]-pts[im][1], tz = pts[ip][2]-pts[im][2];
        float tl = sqrtf(tx*tx + ty*ty + tz*tz);
        if (tl < 1e-6f) { tx = 0; ty = 1; tz = 0; tl = 1; }
        tx /= tl; ty /= tl; tz /= tl;
        // crossP=1: 宽度方向=cross(默认w,t) — 与默认条带交叉成十字
        // (#2439R16羽片补缺: 双层交叉条带填补羽枝间隙+翻滚侧面不塌缩)
        float wx, wy, wz;
        if (crossP) {
            wx =  tz * tz;                     // cross((-ty,tx,0),t)
            wy =  tz * tz;
            wz = -tx*tx - ty*ty;
        } else {
            wx = -ty; wy = tx; wz = 0.0f;      // cross(Z,t)
        }
        float wl = sqrtf(wx*wx + wy*wy + wz*wz);
        if (wl < 1e-6f) { wx = -ty; wy = tx; wz = 0.0f; wl = sqrtf(wx*wx + wy*wy + wz*wz); }
        if (wl < 1e-6f) { wx = 1; wy = 0; wz = 0; wl = 1; }
        wx /= wl; wy /= wl; wz /= wl;
        float nx = ty*wz - tz*wy, ny = tz*wx - tx*wz, nz = tx*wy - ty*wx;  // cross(t,w)
        float nl = sqrtf(nx*nx + ny*ny + nz*nz);
        if (nl > 1e-6f) { nx /= nl; ny /= nl; nz /= nl; }
        float f = (float)i / 3.0f;
        float uu = u0 + (u1 - u0) * f, vv = v0 + (v1 - v0) * f;
        float vvB = vv + vWing;                        // b边v偏移=横向采样毛带
        MeshVertex a;
        a.x = pts[i][0] + wx*hw[i]; a.y = pts[i][1] + wy*hw[i]; a.z = pts[i][2] + wz*hw[i];
        a.u = uu; a.v = vv; a.nx = nx; a.ny = ny; a.nz = nz;
        MeshVertex b;
        b.x = pts[i][0] - wx*hw[i]; b.y = pts[i][1] - wy*hw[i]; b.z = pts[i][2] - wz*hw[i];
        b.u = uu; b.v = vvB; b.nx = nx; b.ny = ny; b.nz = nz;
        m.vertices.push_back(a); m.vertices.push_back(b);
    }
    for (int i = 0; i < 3; i++) {
        uint32_t a0 = base + i*2, b0 = base + i*2 + 1;
        uint32_t c0 = base + (i+1)*2, d0 = base + (i+1)*2 + 1;
        pushTri(m.indices, a0, b0, c0);
        pushTri(m.indices, b0, d0, c0);
    }
}

// N点柔滑条带(#2439R5/R7) — 单带无缝(绒丝卷曲路径不断裂); 每点半宽hwN[i]
// R7: ref=丝径向参考 → 宽度方向=cross(t,ref), 条带面切于绒球面(任意视角投影
//     面积最大; 修复旧cross(Z,t)在切向≈Z时宽度塌缩→正对相机丝整根不可见)
static void stripPathN(ParticleMesh& m, const float pts[][3], int n,
                       const float* hwN, float u0, float v0, float u1, float v1,
                       const float ref[3] = nullptr, float vWing = 0.0f) {
    uint32_t base = (uint32_t)m.vertices.size();
    for (int i = 0; i < n; i++) {
        int ip = i < n-1 ? i + 1 : i, im = i > 0 ? i - 1 : i;
        float tx = pts[ip][0]-pts[im][0], ty = pts[ip][1]-pts[im][1], tz = pts[ip][2]-pts[im][2];
        float tl = sqrtf(tx*tx + ty*ty + tz*tz);
        if (tl < 1e-6f) { tx = 0; ty = 1; tz = 0; tl = 1; }
        tx /= tl; ty /= tl; tz /= tl;
        float wx, wy, wz;
        if (ref) {                                     // cross(t,ref)
            wx = ty*ref[2] - tz*ref[1];
            wy = tz*ref[0] - tx*ref[2];
            wz = tx*ref[1] - ty*ref[0];
        } else { wx = -ty; wy = tx; wz = 0.0f; }
        float wl = sqrtf(wx*wx + wy*wy + wz*wz);
        if (wl < 1e-5f) { wx = -ty; wy = tx; wz = 0.0f; wl = sqrtf(wx*wx + wy*wy + wz*wz); }
        if (wl < 1e-5f) { wx = 1; wy = 0; wz = 0; wl = 1; }
        wx /= wl; wy /= wl; wz /= wl;
        float nx = ty*wz - tz*wy, ny = tz*wx - tx*wz, nz = tx*wy - ty*wx;
        float nl = sqrtf(nx*nx + ny*ny + nz*nz);
        if (nl > 1e-6f) { nx /= nl; ny /= nl; nz /= nl; }
        float f = (float)i / (float)(n - 1);
        float uu = u0 + (u1 - u0) * f, vv = v0 + (v1 - v0) * f;
        float vvB = vv + vWing;                        // R11: b边v偏移=条带横向采样毛带
        MeshVertex a;
        a.x = pts[i][0] + wx*hwN[i]; a.y = pts[i][1] + wy*hwN[i]; a.z = pts[i][2] + wz*hwN[i];
        a.u = uu; a.v = vv; a.nx = nx; a.ny = ny; a.nz = nz;
        MeshVertex b;
        b.x = pts[i][0] - wx*hwN[i]; b.y = pts[i][1] - wy*hwN[i]; b.z = pts[i][2] - wz*hwN[i];
        b.u = uu; b.v = vvB; b.nx = nx; b.ny = ny; b.nz = nz;
        m.vertices.push_back(a); m.vertices.push_back(b);
    }
    for (int i = 0; i < n - 1; i++) {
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
                     float height, float vSpan, int style = 0, float zYawRad = 0.0f) {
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
    if (zYawRad != 0.0f) {
        // 绕轴(Y)旋转=绒枝3D散开(#2510R11白绒云立体蓬松; 仅z分量旋转, y保持)
        float cy2 = cosf(zYawRad), sy2 = sinf(zYawRad);
        for (int i = 0; i < 4; i++) {
            float dx = pts[i][0] - ax, dz = pts[i][2];
            pts[i][0] = ax + dx * cy2 - dz * sy2;
            pts[i][2] = dx * sy2 + dz * cy2;
        }
    }
    // 双层条带: 主条带=羽枝; 交叉条带=垂直面替补(同羽片行实心纹理, 粒子翻滚
    // 侧视角时羽片全宽可见=不塌缩; 毛带纹理在游戏实际尺寸下仅3.6px中轴带
    // 可见=细线, 不能用作替补面)
    // style(#2510尖翎羽分带): 1=绒毛梳单条带(v钉毛带行0.08→+0.21毛尖=R11机制,
    // 一根条带渲染成一撮横向绒毛=蓬松绒缕, 单面行间透缝=半透); 0=双层交叉(默认)
    if (style == 1) {
        stripPath4(m, pts, hw, 0.03f, 0.08f, 0.97f, 0.08f, 0, 0.21f);
        return;
    }
    stripPath4(m, pts, hw, 0.03f, height, 0.97f, height + vSpan);
    stripPath4(m, pts, hw, 0.03f, height, 0.97f, height + vSpan, 1);
}

// ----------------------------------------------------------------------------
// 椭球端点绒丝(#2439R7 风主: 密实椭球绒球, 参照蒲公英实现方式)
// R7根因修复: 旧hash随机球面采样局部聚集+轴全长多点出发→中空乱草窝;
// 改为 Fibonacci黄金角均匀球面分布(蒲公英同款, 无聚集) + 绒丝起点集中根部
// (真实绒朵结构) + 三次Bezier喷泉弧线(先顺轴伸出再弯向壳点, 大形有序) +
// 细节杂乱(随机切向/微卷曲/长短差/二级绒枝) = 有序的乱=真实鹅绒密实感
// ----------------------------------------------------------------------------
static float hash01(float x, float salt) {
    float s = sinf(x * 127.1f + salt * 311.7f) * 43758.5453f;
    return s - floorf(s);                           // [0,1) 独立均匀
}
static void filamentEllipsoid(ParticleMesh& m, const float anchor[3],
                              float cx, float cy, float cz,
                              float rx, float ry, float rz,
                              const float hw[4], float jit,
                              ptex::PerlinNoise2D& pn, float poff,
                              float v0, float vSpan,
                              int idx, int total) {
    // Fibonacci黄金角球面均匀方向(蒲公英同款) + 小幅hash扰动(去机械完美)
    float ft = (float)(idx + 0.5f) / (float)total;
    float th = acosf(1.0f - 2.0f * ft);
    float ph = (float)idx * 2.39996323f + (hash01(poff, 2.2f) - 0.5f) * 0.45f;
    th += (hash01(poff, 1.1f) - 0.5f) * 0.20f;
    float dx = sinf(th) * cosf(ph), dy = cosf(th), dz = sinf(th) * sinf(ph);
    // 端点贴壳(0.72~0.98): 密实轮廓 + 长短差=自然毛糙边缘
    float rr = 0.72f + 0.26f * hash01(poff, 6.6f);
    float tx = cx + rx * dx * rr, ty = cy + ry * dy * rr, tz = cz + rz * dz * rr;
    // 三次Bezier喷泉弧线: 根部先顺轴(+Y)伸出再弯向壳点(真实羽绒丝形态);
    // R9: 端点回钩内收(P3=壳点往回拉8%~18%) — 真实绒球外缘绒丝末端向内弯卷,
    //     轮廓由丝身形成圆滑边缘(无外刺海胆感), 端部钩进绒团=密实
    float lx = tx - anchor[0], ly = ty - anchor[1], lz = tz - anchor[2];
    float L = sqrtf(lx*lx + ly*ly + lz*lz);
    float c1y = (0.30f + 0.15f * hash01(poff, 8.1f)) * L;    // 顺轴伸出长度
    float hook = (0.08f + 0.10f * hash01(poff, 14.2f)) * L;  // 端部回钩深度
    // P2: 越壳外拱 + 随机切向偏移(丝各自不同=乱而有序)
    float bxp[4] = { anchor[0], anchor[0], tx + dx * 0.06f * L, tx - dx * hook };
    float byp[4] = { anchor[1], anchor[1] + c1y, ty + dy * 0.06f * L, ty - dy * hook };
    float bzp[4] = { anchor[2], anchor[2], tz + dz * 0.06f * L, tz - dz * hook };
    bxp[2] += (hash01(poff, 9.4f) - 0.5f) * 0.14f * L;
    bzp[2] += (hash01(poff, 7.4f) - 0.5f) * 0.14f * L;
    // 16点采样: Bezier主干 + 三维螺旋卷曲(真实鹅绒丝=弹簧状, 弧长=端距2~3倍
    // →视觉密度倍增+卷曲丝彼此交叠粘连=密实绒团而非分离直线刺)
    // (#2540弱GPU减面: 采样16→10 — UHD620上mesh VS调用次数主导GPU帧时长)
    float phase = hash01(poff, 4.4f) * 6.2832f;
    float turns = 2.0f + 0.9f * hash01(poff, 12.3f);  // 螺旋圈数2.0~2.9
    float amp0 = 0.085f * (0.8f + 0.4f * hash01(poff, 13.5f));  // 卷曲振幅
    float cxx = dz, czz = -dx;                      // e1=d×Y: 垂直d的水平向
    float cl2 = sqrtf(cxx*cxx + czz*czz);
    if (cl2 < 1e-6f) { cxx = 1; czz = 0; cl2 = 1; }
    cxx /= cl2; czz /= cl2;
    float e2x = dy*czz, e2y = dz*cxx - dx*czz, e2z = -dy*cxx;   // e2=d×e1
    float e2l = sqrtf(e2x*e2x + e2y*e2y + e2z*e2z);
    if (e2l < 1e-6f) { e2x = 0; e2y = 0; e2z = 1; e2l = 1; }
    e2x /= e2l; e2y /= e2l; e2z /= e2l;
    float pts[16][3], hwN[16];
    for (int i = 0; i < 10; i++) {
        float s = (float)i / 9.0f;
        float omt = 1.0f - s;
        float b0 = omt*omt*omt, b1 = 3.0f*omt*omt*s, b2 = 3.0f*omt*s*s, b3 = s*s*s;
        pts[i][0] = b0*bxp[0] + b1*bxp[1] + b2*bxp[2] + b3*bxp[3];
        pts[i][1] = b0*byp[0] + b1*byp[1] + b2*byp[2] + b3*byp[3];
        pts[i][2] = b0*bzp[0] + b1*bzp[1] + b2*bzp[2] + b3*bzp[3];
        // 螺旋卷曲叠加: 振幅根0→梢增强(末端卷钩), 随机相位/圈数
        float sp = s * turns * 6.2832f + phase;
        float amp = amp0 * jit * powf(s, 1.25f) * (0.40f + 0.60f * s);
        float c1s = cosf(sp), s2s = sinf(sp);
        pts[i][0] += (cxx * c1s + e2x * s2s) * amp;
        pts[i][1] += e2y * s2s * amp;
        pts[i][2] += (czz * c1s + e2z * s2s) * amp;
        pts[i][1] += pn.noise(poff + 23.7f, s * 2.3f) * 0.05f * s * jit;
        float fi = s * 3.0f;
        int h0 = (int)fi; if (h0 > 3) h0 = 3;
        int h1 = h0 + 1; if (h1 > 3) h1 = 3;
        hwN[i] = lerpf_(hw[h0], hw[h1], fi - (float)h0) * (1.0f - 0.58f * s);
    }
    float refd[3] = { dx, dy, dz };                 // 径向参考: 条带切于绒球面
    // R11: 条带横向采样绒毛带纹理(v0=v1=0.08恒轴行, b边+0.21→毛尖0.29)
    // 一根条带渲染成一撮横向绒毛=蒲公英同款密实机制; 参数v0/vSpan不再使用
    (void)v0; (void)vSpan;
    stripPathN(m, pts, 10, hwN, 0.02f, 0.08f, 1.0f, 0.08f, refd, 0.21f);
    // 二级绒枝(密实感灵魂, R8全概率5处+加长): 主丝沿途分出卷曲短枝
    // (#2540弱GPU减面: 5→2)
    for (int b = 0; b < 2; b++) {
        int bi = 3 + b * 3;                         // s≈0.2~0.8 均布
        if (bi > 9) bi = 9;
        float base[3] = { pts[bi][0], pts[bi][1], pts[bi][2] };
        float tn[3] = { pts[bi+1][0]-pts[bi-1][0], pts[bi+1][1]-pts[bi-1][1],
                        pts[bi+1][2]-pts[bi-1][2] };
        float bl = sqrtf(tn[0]*tn[0]+tn[1]*tn[1]+tn[2]*tn[2]);
        if (bl < 1e-6f) continue;
        tn[0] /= bl; tn[1] /= bl; tn[2] /= bl;
        float rvx = hash01(poff, 3.3f + (float)b) - 0.5f;
        float rvy = hash01(poff, 6.6f + (float)b) - 0.5f;
        float rvz = hash01(poff, 9.9f + (float)b) - 0.5f;
        float bv[3] = { tn[0] + rvx * 1.3f, tn[1] + rvy * 1.3f, tn[2] + rvz * 1.3f };
        float bvl = sqrtf(bv[0]*bv[0]+bv[1]*bv[1]+bv[2]*bv[2]);
        if (bvl < 1e-6f) continue;
        bv[0] /= bvl; bv[1] /= bvl; bv[2] /= bvl;
        // R12加长补体积: 枝长主丝的50%~85%
        float gl = (0.28f + 0.22f * hash01(poff, 8.8f + (float)b))
                 * (rx + rz) * 0.5f * (1.0f - 0.30f * (float)b * 0.25f);
        float bp[7][3], bhw[7];
        float bph = hash01(poff, 5.5f + (float)b) * 6.2832f;
        for (int q = 0; q < 7; q++) {
            float sq = (float)q / 6.0f;
            float cb = sinf(sq * 6.4f + bph) * 0.12f * sq;
            bp[q][0] = base[0] + bv[0] * gl * sq + cb * (bv[1] + bv[2]) * 0.5f;
            bp[q][1] = base[1] + bv[1] * gl * sq + cb * (bv[0] - bv[2]) * 0.5f;
            bp[q][2] = base[2] + bv[2] * gl * sq;
            bhw[q] = hwN[bi] * (1.0f - 0.42f * sq);
        }
        stripPathN(m, bp, 7, bhw, 0.02f, 0.08f, 1.0f, 0.08f, refd, 0.15f);
    }
}


// 白羽材质椭球壳(#2439R10 绒朵体积核): 填充绒丝间缝隙=不透明密实中心
// (真实绒朵中心为丝交织实心体; 参照蒲公英generateDandelionMesh核心球思路)
static void ellipsoidShell(ParticleMesh& m, float cx, float cy, float cz,
                           float rx, float ry, float rz, float vTex) {
    const int SEG = 10, RING = 6;
    uint32_t baseIdx = (uint32_t)m.vertices.size();
    for (int j = 0; j <= RING; j++) {
        float phi = (float)j / RING * PI;
        for (int i = 0; i <= SEG; i++) {
            float th = (float)i / SEG * 2.0f * PI;
            float sx = sinf(phi) * cosf(th), sy = cosf(phi), sz = sinf(phi) * sinf(th);
            MeshVertex v;
            v.x = cx + rx * sx; v.y = cy + ry * sy; v.z = cz + rz * sz;
            v.u = 0.5f; v.v = vTex;
            v.nx = sx; v.ny = sy; v.nz = sz;
            m.vertices.push_back(v);
        }
    }
    for (int j = 0; j < RING; j++)
        for (int i = 0; i < SEG; i++) {
            int a = (int)baseIdx + j * (SEG + 1) + i;
            pushTri(m.indices, a, a + SEG + 1, a + 1);
            pushTri(m.indices, a + 1, a + SEG + 1, a + SEG + 2);
        }
}

// 路径插值(t=0根→1梢)
static void pathAt(const std::vector<std::array<float,3>>& path, float t, float out[3]) {    int n = (int)path.size();
    float fi = t * (n - 1);
    int i0 = (int)fi; if (i0 > n - 2) i0 = n - 2;
    float f = fi - i0;
    for (int k = 0; k < 3; k++) out[k] = lerpf_(path[i0][k], path[i0 + 1][k], f);
}

// ----------------------------------------------------------------------------
// generateFeatherMesh — 3种轻羽毛 (参考图风主#11511, 质心居中供翻滚)
// kind 0: 绒羽 — 细弯金属丝状轴 + 全周3D波浪绒丝蓬松团(椭圆包络)
// kind 1: 小羽 — 粗轴贯穿 + 上段致密羽片(天然缺刻) + 基部离散绒丝
// kind 2: 尖翎羽(#2510R14) — 下55%白绒丝云团(绒毛状,filamentEllipsoid同绒羽)
//         /过渡带金缕交织伸入绒云/上段窄条金羽片根根分明渐收细尖(橙=尖头); 细轴全程可见
// ----------------------------------------------------------------------------
ParticleMesh generateFeatherMesh(int kind, int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D pn(seed);
    auto rnd = [&](float x) { return clampf01(0.5f + 0.5f * pn.noise(x * 1.37f, 7.31f)); };
    float centerY = 0.5f;

    if (kind == 0) {
        // ---- 绒羽(#2439R7 风主: 密实椭球绒球): 210根Fibonacci均匀分布绒丝
        //      从根部辐射经喷泉弧线贴壳, 全向3D蓬松, 细短轴全藏绒团内 ----
        const int AXN = 12;
        std::vector<std::array<float,3>> path(AXN);
        for (int i = 0; i < AXN; i++) {
            float t = (float)i / (AXN - 1);
            path[i] = { 0.05f*t*t + 0.04f*sinf(t*3.1f), t * 0.55f, 0.05f*sinf(3.1f*t + 1.0f) };
        }
        const int NF = 90;   // #2540弱GPU减面: 210→90 (变体maxDraw降≈2.5x)
        const float hwF[4] = { 0.0075f, 0.0062f, 0.0045f, 0.0015f };
        // R13: 核心椭球彻底删除(R10-R12教训: 光滑面片球=塑料感/吞绒丝/灰斑,
        // 绒球密实白=绒丝自身交叠+毛带纹理+FS绒行提亮, R11真机已验证)
        for (int i = 0; i < NF; i++) {
            // 起点集中根部一小段(真实绒朵: 丝都从根部散开, 非轴全长出发)
            float t = 0.02f + 0.10f * hash01((float)i * 0.71f, 3.3f);
            float anchor[3]; pathAt(path, t, anchor);
            filamentEllipsoid(m, anchor, 0.02f, 0.40f, 0.0f,
                              0.46f, 0.66f, 0.46f,
                              hwF, 0.55f + 0.55f * rnd((float)i),
                              pn, (float)i * 0.53f, t / 0.55f, 0.30f, i, NF);
        }
        rachisTube(m, path, 0.008f, 0.003f, 1.0f);               // 极细短弯轴(全藏)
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
        // (#2540弱GPU减面: 34→14/侧)
        const int per = 14;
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
        // 根部绒球(#2439R7 风主: 鹅绒级长且杂乱且呈绒球状) — Fibonacci均匀
        // 绒丝从根部辐射贴壳; 上半羽片(vaneBarb)保持22:00原样
        // (#2540弱GPU减面: 64→24)
        const int ND = 24;
        const float hwF[4] = { 0.0062f, 0.0052f, 0.0038f, 0.0013f };
        for (int i = 0; i < ND; i++) {
            float t = 0.02f + 0.12f * hash01((float)i * 0.63f, 4.4f);
            float anchor[3]; pathAt(path, t, anchor);
            filamentEllipsoid(m, anchor, 0.0f, 0.15f, 0.0f,
                              0.40f, 0.34f, 0.40f,
                              hwF, 0.55f + 0.55f * rnd(i + 8.9f),
                              pn, 30.0f + (float)i * 0.53f, t / 1.02f, 0.30f, i, ND);
        }
        rachisTube(m, path, 0.034f, 0.012f, 0.7f);               // 粗轴贯穿(参考图)
        centerY = 0.52f;

    } else {
        // ---- 尖翎羽(#2510R14, 对照真实参考图04:45重看) ----
        // 参考图: ①白区=宽大蓬松绒毛云团(全羽最宽半宽~±22%,占下~55%,全绒毛状,根端
        //   圆绒团+小柄); ②金区=窄条尖头羽片(半宽仅绒云~40%,细长渐尖,羽枝与轴夹角
        //   小(≤30°)近平行后掠,半透明琥珀根根分明); ③过渡带细长金缕伸入绒云交织
        // R14两大根因修复: A.白绒云弃用梳条带(R10-R13=稀疏直刺毛)改filamentEllipsoid
        //   绒毛机制(kind0绒羽同款=风主#11708令"白色全部绒毛状"); B.金羽v与t解耦
        //   (旧v=t/1.30→t<0.65羽枝采到白色行,金ramp自v0.46才全琥珀=羽片基部白化,
        //   金弱/金白缺口根因) — 金缕v恒0.46+沿羽渐深琥珀
        const int AXN = 14;
        std::vector<std::array<float,3>> path(AXN);
        for (int i = 0; i < AXN; i++) {
            float t = (float)i / (AXN - 1);
            path[i] = { 0.02f*t*t, t * 1.30f, -0.045f*sinf(PI*t) };   // 细长微弧(参考图)
        }
        // A. 白绒云(#2510R14): 110根Fibonacci壳绒丝,锚点散布下段轴t0.06~0.46,目标
        //    椭球(0,0.37,0) r=(0.27,0.32,0.27)=半宽±21%全长宽大蓬松云团; 喷泉弧+
        //    螺旋卷曲+二级绒枝+毛带纹理行=云状绒毛(绒毛状!风主#11708)
        {
            const int NC = 48;   // (#2540弱GPU减面: 110→48)
            const float hwA[4] = { 0.0075f, 0.0062f, 0.0045f, 0.0015f };
            for (int i = 0; i < NC; i++) {
                float t = 0.06f + 0.40f * hash01((float)i * 0.71f, 5.5f);
                float anchor[3]; pathAt(path, t, anchor);
                filamentEllipsoid(m, anchor, 0.0f, 0.37f, 0.0f,
                                  0.27f, 0.32f, 0.27f,
                                  hwA, 0.55f + 0.55f * rnd(i + 4.3f),
                                  pn, 10.0f + (float)i * 0.53f, t / 1.30f, 0.30f, i, NC);
            }
        }
        // B. 金缕: 交织缕(t0.34~0.54稀疏13行/侧,长缕zYaw微散3D伸入绒云=无缝交织)
        //    +窄条羽片(t0.50~1.0,phi38→15°后掠近平行,zYaw0平面,渐收细尖;
        //    R16风主令"金羽片加宽30%维持形状"(05:16钦定版): 长度×1.3=0.34→0.026)
        struct Zone { float t0, t1; int rows; const float* hw;
                      float phiA, phiB; float zYawAmp; float len0, len1; float v0, v1; };
        const float hwW[4] = { 0.0070f, 0.0058f, 0.0042f, 0.0016f };   // 金交织缕细丝
        const float hwV[4] = { 0.0090f, 0.0080f, 0.0060f, 0.0020f };   // 金羽片枝
        const Zone zones[2] = {   // (#2540弱GPU减面: rows 13→7, 20→10)
            {0.34f, 0.54f, 7, hwW, 42.0f, 30.0f, 0.25f, 0.34f, 0.20f, 0.46f, 0.52f},
            {0.50f, 1.00f, 10, hwV, 38.0f, 15.0f, 0.00f, 0.34f, 0.026f, 0.50f, 0.92f},
        };
        for (int z = 0; z < 2; z++) {
            const Zone& zn = zones[z];
            for (int i = 0; i < zn.rows; i++) {
                float f = (float)(i + 0.5f) / zn.rows;
                float t = lerpf_(zn.t0, zn.t1, f);
                float len = lerpf_(zn.len0, zn.len1, f) * (0.90f + 0.20f * rnd(z * 100.0f + i));
                float phi0 = lerpf_(zn.phiA, zn.phiB, smoothT(zn.t0, zn.t1, t)) * PI / 180.0f;
                float sweepDeg = (z == 0) ? 12.0f
                                          : lerpf_(16.0f, 30.0f, smoothT(0.50f, 1.0f, t));
                float camber = (z == 0) ? 0.06f : 0.09f;
                float vv = lerpf_(zn.v0, zn.v1, f);   // v与t解耦: 恒采金行,沿羽渐深琥珀
                for (int sgn = -1; sgn <= 1; sgn += 2) {
                    float anchor[3]; pathAt(path, t, anchor);
                    float jj = (sgn > 0 ? 0.0f : 50.0f) + z * 100.0f + i;
                    float asym = (sgn > 0) ? 1.02f : 0.94f;
                    float zYaw = (rnd(jj + 7.7f) - 0.5f) * 2.0f * zn.zYawAmp;
                    vaneBarb(m, anchor[0], anchor[1], (float)sgn,
                             len * asym, phi0, sweepDeg * PI / 180.0f, camber, zn.hw,
                             pn, jj * 1.1f, vv, len * 0.42f, 0, zYaw);
                }
            }
        }

        // 基部Fibonacci绒团=圆绒底(参考图根端圆绒团+小柄)
        const int ND = 18;   // (#2540弱GPU减面: 44→18)
        const float hwF[4] = { 0.0058f, 0.0048f, 0.0034f, 0.0012f };
        for (int i = 0; i < ND; i++) {
            float t = 0.02f + 0.12f * hash01((float)i * 0.71f, 5.5f);
            float anchor[3]; pathAt(path, t, anchor);
            filamentEllipsoid(m, anchor, 0.0f, 0.12f, 0.0f,
                              0.13f, 0.18f, 0.13f,
                              hwF, 0.55f + 0.55f * rnd(i + 4.3f),
                              pn, 44.0f + (float)i * 0.53f, t / 1.30f, 0.30f, i, ND);
        }
        rachisTube(m, path, 0.016f, 0.004f, 0.75f);                   // 细轴全程可见(细亮轴线)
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
