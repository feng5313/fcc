// ============================================================================
// particle_mesh.cpp — 程序化粒子3D模型生成器实现
// ============================================================================
#include "particle_mesh.h"
#include "noise_engine.h"
#include "particle_system.h"
#include "insect_config.h"
#include "log.h"
#include <cmath>
#include <algorithm>
#include <functional>
#include <tuple>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace particles {

ParticleMeshLibrary* g_particleMeshes = nullptr;

static inline float mixf(float a, float b, float t) { return a * (1.0f - t) + b * t; }
static inline float clampf(float v, float lo, float hi){ return v<lo?lo:(v>hi?hi:v); }
static inline float smoothstepT(float t) { t = clampf(t, 0.0f, 1.0f); return t * t * (3 - 2 * t); }

// 辅助函数
static void pushTri(std::vector<uint16_t>& idx, uint16_t a, uint16_t b, uint16_t c) {
    idx.push_back(a); idx.push_back(b); idx.push_back(c);
}

// ============================================================================
// 树叶模型: 弯曲叶片网格
// 使用接近矩形的参数化网格(几乎不收窄), 贴图alpha控制实际叶形轮廓
// 宽叶(枫/梧桐/橡树)裂片可延伸到贴图四角, 故避免强力taper裁切
// ============================================================================
ParticleMesh generateLeafMesh(int sx, int sy, float curl, float aspect, int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D perlin(seed);
    ptex::PerlinNoise2D perlin2(seed+17);
    // 顶点: 近矩形网格, 让贴图alpha控制实际形状
    for (int j = 0; j <= sy; j++) {
        for (int i = 0; i <= sx; i++) {
            float u = (float)i / sx * 2.0f - 1.0f; // [-1,1]
            float v = (float)j / sy * 2.0f - 1.0f; // [-1,1]
            // 极轻微收窄(仅极端处~3%), 保证掌状/羽状裂片不被网格裁掉
            float taper = sqrtf(std::max(0.0f, 1.0f - v*v*0.06f));
            float px = u * aspect * taper;
            float py = v;
            // Z方向弯曲组合:
            float crossCurl = u * u * curl * 1.5f;           // 横向卷曲
            float tipDrop  = (v > 0.0f) ? v*v * curl * 0.6f : 0.0f; // 叶尖下垂
            float edgeWave = perlin.noise(u*4, v*4) * 0.04f;
            float midrib   = perlin2.noise(u*8, v*3) * 0.02f; // 叶脉纹理
            float pz = crossCurl + tipDrop + edgeWave + midrib;
            MeshVertex vtx;
            vtx.x = px; vtx.y = py; vtx.z = pz;
            vtx.u = (u + 1.0f) * 0.5f;
            vtx.v = (v + 1.0f) * 0.5f;
            // 法线 (解析导数)
            float dzdu = 2.0f*u*curl*1.5f;
            float dzdv = (v > 0.0f) ? 2.0f*v*curl*0.6f : 0.0f;
            vtx.nx = -dzdu; vtx.ny = -dzdv; vtx.nz = 1.0f;
            float nlen = sqrtf(vtx.nx*vtx.nx + vtx.ny*vtx.ny + vtx.nz*vtx.nz);
            if (nlen > 0.001f) {
                vtx.nx /= nlen; vtx.ny /= nlen; vtx.nz /= nlen;
            }
            m.vertices.push_back(vtx);
        }
    }
    // 索引
    for (int j = 0; j < sy; j++) {
        for (int i = 0; i < sx; i++) {
            int a = j * (sx+1) + i;
            int b = a + 1;
            int c = a + (sx+1);
            int d = c + 1;
            pushTri(m.indices, a, b, c);
            pushTri(m.indices, b, d, c);
        }
    }
    m.textureIndex = 0; // TEX_LEAF
    return m;
}

// ============================================================================
// 花瓣模型: 近矩形网格 + 卷曲, 轮廓由贴图alpha决定 (与叶子一致, 避免菱形裁切)
// ============================================================================
ParticleMesh generatePetalMesh(int sx, int sy, float curl, int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D perlin(seed);
    ptex::PerlinNoise2D perlin2(seed+23);
    for (int j = 0; j <= sy; j++) {
        for (int i = 0; i <= sx; i++) {
            float u = (float)i / sx * 2.0f - 1.0f;
            float v = (float)j / sy * 2.0f - 1.0f;
            // 极轻微收窄, 不裁切樱花宽顶/凹缺等贴图轮廓
            float taper = sqrtf(std::max(0.0f, 1.0f - v * v * 0.05f));
            float px = u * taper;
            float py = v;
            // 卷曲: 两侧内折 + 尖端外翻 + 边缘微浪
            float sideCurl = u * u * curl * 0.85f;
            float tipCurl = (v > 0.25f) ? -(v - 0.25f) * curl * 0.9f : 0.0f;
            float edgeWave = perlin.noise(u * 5.0f, v * 5.0f) * 0.028f * curl;
            float pz = sideCurl + tipCurl + edgeWave;
            pz += perlin2.noise(u * 3.0f, v * 3.0f) * 0.012f;
            MeshVertex vtx;
            vtx.x = px; vtx.y = py; vtx.z = pz;
            vtx.u = (u + 1.0f) * 0.5f;
            vtx.v = (v + 1.0f) * 0.5f;
            float dzdu = 2.0f * u * curl * 0.85f;
            float dzdv = (v > 0.25f) ? -curl * 0.9f : 0.0f;
            vtx.nx = -dzdu; vtx.ny = -dzdv; vtx.nz = 1;
            float nl = sqrtf(dzdu * dzdu + dzdv * dzdv + 1.0f);
            vtx.nx /= nl; vtx.ny /= nl; vtx.nz /= nl;
            m.vertices.push_back(vtx);
        }
    }
    for (int j = 0; j < sy; j++) {
        for (int i = 0; i < sx; i++) {
            int a=j*(sx+1)+i, b=a+1, c=a+(sx+1), d=c+1;
            pushTri(m.indices, a, b, c);
            pushTri(m.indices, b, d, c);
        }
    }
    m.textureIndex = 1;
    return m;
}

// ============================================================================
// 蒲公英种子: 丰富superset mesh (8+形态, VS按variant变形)
//
// 部位编码(在u坐标中):
//   u ∈ [0,1):  绒毛顶点, u=0基部 u=1末端
//   u = 1.5:    核心球
//   u = 2.5:    柄
//   u = 3.5:    种子
// 绒毛方向编码在法线(nx,ny,nz)中
// ============================================================================
ParticleMesh generateDandelionMesh(int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D perlin(seed);
    const float PI = 3.14159265f;

    // --- 核心球 (小, 低面数) ---
    {
        int seg = 5; float r = 0.06f;
        for (int j = 0; j <= seg; j++) {
            for (int i = 0; i <= seg; i++) {
                float phi = (float)j/seg*PI, theta = (float)i/seg*2*PI;
                MeshVertex v;
                v.x=r*sinf(phi)*cosf(theta); v.y=r*cosf(phi); v.z=r*sinf(phi)*sinf(theta);
                v.u=1.5f; v.v=(float)i/seg; // core tag
                v.nx=sinf(phi)*cosf(theta); v.ny=cosf(phi); v.nz=sinf(phi)*sinf(theta);
                m.vertices.push_back(v);
            }
        }
        for (int j=0;j<seg;j++) for(int i=0;i<seg;i++){
            int a=j*(seg+1)+i;
            pushTri(m.indices, a, a+(seg+1), a+1);
            pushTri(m.indices, a+1, a+(seg+1), a+(seg+1)+1);
        }
    }

    // --- 柄 (圆柱, 向下延伸) ---
    {
        float stemLen=0.35f, stemR=0.012f; int segs=6, sides=5;
        uint16_t stemBase=(uint16_t)m.vertices.size();
        for(int s=0;s<=segs;s++){
            float ft=(float)s/segs, y=-ft*stemLen;
            for(int i=0;i<=sides;i++){
                float a=(float)i/sides*2*PI;
                MeshVertex v;
                v.x=cosf(a)*stemR; v.y=y; v.z=sinf(a)*stemR;
                v.u=2.5f; v.v=(float)i/sides; // stem tag
                v.nx=cosf(a); v.ny=0; v.nz=sinf(a);
                m.vertices.push_back(v);
            }
        }
        for(int s=0;s<segs;s++) for(int i=0;i<sides;i++){
            int a=stemBase+s*(sides+1)+i;
            pushTri(m.indices, a, a+(sides+1), a+1);
            pushTri(m.indices, a+1, a+(sides+1), a+(sides+1)+1);
        }
    }

    // --- 种子 (卵形, 中心) ---
    {
        int seg=5; float sr=0.045f;
        uint16_t seedBase=(uint16_t)m.vertices.size();
        for(int j=0;j<=seg;j++) for(int i=0;i<=seg;i++){
            float phi=(float)j/seg*PI, theta=(float)i/seg*2*PI;
            // 卵形: 下宽上窄
            float ovate=1.0f-0.4f*cosf(phi);
            MeshVertex v;
            v.x=sr*sinf(phi)*cosf(theta)*0.7f;
            v.y=sr*cosf(phi)*1.4f-0.01f;
            v.z=sr*sinf(phi)*sinf(theta)*0.7f;
            v.u=3.5f; v.v=(float)i/seg; // seed tag
            v.nx=sinf(phi)*cosf(theta); v.ny=cosf(phi); v.nz=sinf(phi)*sinf(theta);
            m.vertices.push_back(v);
        }
        for(int j=0;j<seg;j++) for(int i=0;i<seg;i++){
            int a=seedBase+j*(seg+1)+i;
            pushTri(m.indices, a, a+(seg+1), a+1);
            pushTri(m.indices, a+1, a+(seg+1), a+(seg+1)+1);
        }
    }

    // --- 120根辐射绒毛 (Fibonacci球面分布) ---
    const int NUM_FIL = 120;
    const float goldenAngle = 2.39996323f; // radians
    for (int i = 0; i < NUM_FIL; i++) {
        float t = (float)(i + 0.5f) / NUM_FIL;
        float phi = acosf(1.0f - 2.0f * t);
        float theta = (float)i * goldenAngle;
        // 方向 + 噪声
        float dx = sinf(phi)*cosf(theta);
        float dy = cosf(phi);
        float dz = sinf(phi)*sinf(theta);
        float jitter = 0.08f;
        dx += perlin.noise(i*0.31f, 0) * jitter;
        dy += perlin.noise(i*0.31f, 5) * jitter;
        dz += perlin.noise(i*0.31f, 10) * jitter;
        float dl = sqrtf(dx*dx+dy*dy+dz*dz);
        if (dl > 0.001f) { dx/=dl; dy/=dl; dz/=dl; }

        float startR = 0.08f;
        float endR = 0.72f;
        float w = 0.018f;
        // 垂直向量 (XZ平面)
        float ox=-dz, oz=dx; float ol=sqrtf(ox*ox+oz*oz);
        if (ol>0.001f){ox/=ol; oz/=ol;} else {ox=1; oz=0;}

        uint16_t baseIdx=(uint16_t)m.vertices.size();
        // u=0(base)~1(tip), v=0(left)~1(right)
        MeshVertex v0 = {dx*startR-ox*w, dy*startR, dz*startR-oz*w, 0.0f, 0.0f, dx, dy, dz};
        MeshVertex v1 = {dx*startR+ox*w, dy*startR, dz*startR+oz*w, 0.0f, 1.0f, dx, dy, dz};
        MeshVertex v2 = {dx*endR+ox*w,   dy*endR,   dz*endR+oz*w,   1.0f, 1.0f, dx, dy, dz};
        MeshVertex v3 = {dx*endR-ox*w,   dy*endR,   dz*endR-oz*w,   1.0f, 0.0f, dx, dy, dz};
        m.vertices.push_back(v0); m.vertices.push_back(v1);
        m.vertices.push_back(v2); m.vertices.push_back(v3);
        pushTri(m.indices, baseIdx, baseIdx+1, baseIdx+2);
        pushTri(m.indices, baseIdx, baseIdx+2, baseIdx+3);
    }

    m.textureIndex = 5;
    return m;
}

// ============================================================================
// 纸片模型: 微弯四边形
// ============================================================================
ParticleMesh generatePaperMesh(float bend, int seed) {
    // Paper mesh: a unit quad, shape variation done in VS via shapeParam/texIdx
    // VS reads shapeParam (angVel.z) and applies per-variant aspect ratio + shape
    ParticleMesh m;
    ptex::PerlinNoise2D perlin(seed);
    int sx = 4, sy = 4;
    for (int j = 0; j <= sy; j++) {
        for (int i = 0; i <= sx; i++) {
            float u = (float)i/sx*2-1, v = (float)j/sy*2-1;
            float pz = bend * (1.0f - u*u) + perlin.noise(u*2, v*2)*0.02f;
            MeshVertex vtx = {u, v, pz, (u+1)*0.5f, (v+1)*0.5f};
            vtx.nx = 0; vtx.ny = 0; vtx.nz = 1;
            m.vertices.push_back(vtx);
        }
    }
    for (int j = 0; j < sy; j++) {
        for (int i = 0; i < sx; i++) {
            int a=j*(sx+1)+i, b=a+1, c=a+(sx+1), d=c+1;
            pushTri(m.indices, a, b, c);
            pushTri(m.indices, b, d, c);
        }
    }
    m.textureIndex = 2;
    return m;
}

// ============================================================================
// 雪花模型: 六臂分形 (3D线条)
// ============================================================================
ParticleMesh generateSnowflakeMesh(int branches, int depth, float radius, int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D perlin(seed);
    auto addLine = [&](float x0,float y0,float z0, float x1,float y1,float z1) {
        float dx=x1-x0, dy=y1-y0, dz=z1-z0;
        float len=sqrtf(dx*dx+dy*dy+dz*dz);
        if(len<0.001f) return;
        float w = 0.025f;
        float px = -dy/len * w, py = dx/len * w;
        uint16_t base = (uint16_t)m.vertices.size();
        m.vertices.push_back({x0-px,y0-py,z0, 0,0, 0,0,1});
        m.vertices.push_back({x0+px,y0+py,z0, 1,0, 0,0,1});
        m.vertices.push_back({x1+px,y1+py,z1, 1,1, 0,0,1});
        m.vertices.push_back({x1-px,y1-py,z1, 0,1, 0,0,1});
        pushTri(m.indices, base, base+1, base+2);
        pushTri(m.indices, base, base+2, base+3);
    };
    std::function<void(float,float,float,float,float,float,int)> branch;
    branch = [&](float x,float y,float z, float dx,float dy,float dz, int d) {
        if (d <= 0) return;
        float len = radius * powf(0.6f, depth-d);
        float nx=x+dx*len, ny=y+dy*len, nz=z+dz*len;
        addLine(x,y,z, nx,ny,nz);
        // 子分支
        float bl = len * 0.4f;
        float angle1 = 1.047f, angle2 = -1.047f;
        // 绕Z轴旋转
        for (float a : {angle1, angle2}) {
            float c=cosf(a), s=sinf(a);
            float sx = dx*c - dy*s, sy = dx*s + dy*c;
            branch(nx*0.66f+x*0.34f, ny*0.66f+y*0.34f, z, sx, sy, dz, d-1);
        }
        branch(nx, ny, nz, dx, dy, dz, d-1);
    };
    for (int i = 0; i < branches; i++) {
        float a = (float)i / branches * 6.28318f;
        branch(0, 0, 0, cosf(a), sinf(a), 0, depth);
    }
    m.textureIndex = 4;
    return m;
}

// ============================================================================
// 火星/光点: 小球
// ============================================================================
ParticleMesh generateSparkMesh(float radius, int subdiv) {
    ParticleMesh m;
    for (int j = 0; j <= subdiv; j++) {
        for (int i = 0; i <= subdiv; i++) {
            float phi = (float)j/subdiv * 3.14159f;
            float theta = (float)i/subdiv * 6.28318f;
            MeshVertex v;
            v.x = radius*sinf(phi)*cosf(theta); v.y = radius*cosf(phi); v.z = radius*sinf(phi)*sinf(theta);
            v.u = (float)i/subdiv; v.v = (float)j/subdiv;
            v.nx = sinf(phi)*cosf(theta); v.ny = cosf(phi); v.nz = sinf(phi)*sinf(theta);
            m.vertices.push_back(v);
        }
    }
    for (int j = 0; j < subdiv; j++) {
        for (int i = 0; i < subdiv; i++) {
            int a=j*(subdiv+1)+i, b=a+1, c=a+(subdiv+1), d=c+1;
            pushTri(m.indices, a, c, b);
            pushTri(m.indices, b, c, d);
        }
    }
    m.textureIndex = 10;
    return m;
}

// ============================================================================
// 雨滴: 泪滴形
// ============================================================================
ParticleMesh generateRaindropMesh(int subdiv) {
    ParticleMesh m;
    for (int j = 0; j <= subdiv; j++) {
        for (int i = 0; i <= subdiv; i++) {
            float phi = (float)j/subdiv * 3.14159f;
            float theta = (float)i/subdiv * 6.28318f;
            // 泪滴: y>0处收窄
            float y01 = (float)j/subdiv;
            float taper = 1.0f - powf(y01, 2.0f) * 0.7f;
            float r = 0.3f * sinf(phi) * taper;
            MeshVertex v;
            v.x = r*cosf(theta); v.y = cosf(phi)*0.5f; v.z = r*sinf(theta);
            v.u = (float)i/subdiv; v.v = y01;
            v.nx = cosf(theta)*sinf(phi); v.ny = cosf(phi); v.nz = sinf(theta)*sinf(phi);
            m.vertices.push_back(v);
        }
    }
    for (int j = 0; j < subdiv; j++) {
        for (int i = 0; i < subdiv; i++) {
            int a=j*(subdiv+1)+i, b=a+1, c=a+(subdiv+1), d=c+1;
            pushTri(m.indices, a, c, b);
            pushTri(m.indices, b, c, d);
        }
    }
    m.textureIndex = 6;
    return m;
}

// ============================================================================
// 冰雹: 真3D 不规则冰块 (闭合流形 + 硬边晶面法线)
// 外观靠 mesh 几何 + 程序化冰面贴图, 禁止体积盒/面片
// ============================================================================
ParticleMesh generateHailMesh(float radius, int subdiv, int seed) {
    // 软法线封闭冰砾 — 禁止扁平硬面造成破面/漏缝观感
    ParticleMesh m;
    ptex::PerlinNoise3D perlin(seed);
    ptex::PerlinNoise3D perlin2(seed + 91);
    if (subdiv < 12) subdiv = 12;
    if (subdiv > 24) subdiv = 24;
    const int rings = subdiv;
    const int segs = subdiv * 2;
    std::vector<MeshVertex> soft;
    soft.reserve((size_t)(rings + 1) * (segs + 1));
    for (int j = 0; j <= rings; j++) {
        float phi = (float)j / (float)rings * 3.14159265f;
        float sp = sinf(phi), cp = cosf(phi);
        for (int i = 0; i <= segs; i++) {
            float theta = (float)i / (float)segs * 6.2831853f;
            float ct = cosf(theta), st = sinf(theta);
            float nx = sp * ct, ny = cp, nz = sp * st;
            float n1 = perlin.noise(nx * 2.0f, ny * 2.0f, nz * 2.0f);
            float n2 = perlin2.noise(nx * 4.5f, ny * 4.5f, nz * 4.5f);
            float r = radius * (0.88f + 0.10f * n1 + 0.05f * n2);
            float sx = 1.0f + n1 * 0.06f;
            float sy = 0.94f + n2 * 0.05f;
            float sz = 1.0f - n1 * 0.04f;
            MeshVertex v;
            v.x = r * nx * sx; v.y = r * ny * sy; v.z = r * nz * sz;
            // UV 避开 0/1 接缝: 缩到 [0.02,0.98]
            v.u = 0.02f + 0.96f * ((float)i / (float)segs);
            v.v = 0.02f + 0.96f * ((float)j / (float)rings);
            v.nx = nx; v.ny = ny; v.nz = nz;
            soft.push_back(v);
        }
    }
    // 索引网格 + 面积加权软法线
    m.vertices = soft;
    for (int j = 0; j < rings; j++) {
        for (int i = 0; i < segs; i++) {
            uint16_t a = (uint16_t)(j * (segs + 1) + i);
            uint16_t b = (uint16_t)(a + 1);
            uint16_t c = (uint16_t)(a + (segs + 1));
            uint16_t d = (uint16_t)(c + 1);
            pushTri(m.indices, a, c, b);
            pushTri(m.indices, b, c, d);
        }
    }
    // 重算法线
    for (auto& v : m.vertices) { v.nx = v.ny = v.nz = 0.f; }
    for (size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        auto& a = m.vertices[m.indices[t]];
        auto& b = m.vertices[m.indices[t+1]];
        auto& c = m.vertices[m.indices[t+2]];
        float e1x=b.x-a.x, e1y=b.y-a.y, e1z=b.z-a.z;
        float e2x=c.x-a.x, e2y=c.y-a.y, e2z=c.z-a.z;
        float nx=e1y*e2z-e1z*e2y, ny=e1z*e2x-e1x*e2z, nz=e1x*e2y-e1y*e2x;
        a.nx+=nx; a.ny+=ny; a.nz+=nz;
        b.nx+=nx; b.ny+=ny; b.nz+=nz;
        c.nx+=nx; c.ny+=ny; c.nz+=nz;
    }
    for (auto& v : m.vertices) {
        float len = sqrtf(v.nx*v.nx + v.ny*v.ny + v.nz*v.nz);
        if (len > 1e-6f) { v.nx/=len; v.ny/=len; v.nz/=len; }
    }
    m.textureIndex = 8;
    return m;
}

// ============================================================================
// 雪雹陨封闭体mesh (#1699任务二1) — 十变体共享同一球面网格拓扑
// rings=14 segs=28 → 每变体恒定 435顶点/784三角 (合并后VS按 texIdxF-82 偏移寻址)
// 家族造型:
//   v0-3 雪flake: 六辐薄板 (臂长角向调制+薄z壳, 双半球自然闭合)
//   v4-5 冰雹: 软法线不规则冰砾 (原generateHailMesh同参数化)
//   v6-9 陨石: 深沟壑岩壳 + 椭球拉长变形
// ============================================================================
ParticleMesh generateSnowBoltBodyMesh(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    ParticleMesh m;
    ptex::PerlinNoise3D perlin(seed + variant * 53);
    ptex::PerlinNoise3D perlin2(seed + variant * 53 + 91);
    ptex::PerlinNoise3D perlin3(seed + variant * 53 + 197);
    const int rings = 14;
    const int segs = 28;
    const float PI = 3.14159265f, TAU = 6.2831853f;
    const float radius = 0.42f;

    auto fold60 = [&](float ang) -> float {
        float a = fmodf(ang, TAU); if (a < 0) a += TAU;
        a = fmodf(a, PI / 3.0f);
        if (a > PI / 6.0f) a = PI / 3.0f - a;
        return a;                                   // [0, π/6], 六辐脊=0
    };
    auto clampF01 = [](float x) { return x < 0.f ? 0.f : (x > 1.f ? 1.f : x); };
    auto smoothF = [&](float x) { x = clampF01(x); return x * x * (3.f - 2.f * x); };

    std::vector<MeshVertex> grid;
    grid.reserve((size_t)(rings + 1) * (segs + 1));
    for (int j = 0; j <= rings; j++) {
        float phi = (float)j / (float)rings * PI;
        float sp = sinf(phi), cp = cosf(phi);
        for (int i = 0; i <= segs; i++) {
            float theta = (float)i / (float)segs * TAU;
            float ct = cosf(theta), st = sinf(theta);
            float nx = sp * ct, ny = cp, nz = sp * st;
            MeshVertex v;
            const int fam = (variant <= 3) ? 0 : (variant <= 5) ? 1 : 2;
            if (fam == 0) {
                // ---- 雪flake: 六辐薄盘 (盘面=XZ, 厚度=Y) ----
                float a6 = fold60(theta);
                float spoke = clampF01(1.0f - a6 * 3.8197f);     // (2/π/6归一) 主辐尖峰
                // 二级小齿: 角向高频微扰 (保持角向连续)
                float tooth = 0.06f * sinf(theta * 18.0f + perlin.noise(nx, ny, nz) * 4.0f);
                float armLen = 0.34f + 0.62f * powf(spoke, 0.55f) + tooth
                             + 0.05f * perlin2.noise(ct * 3.0f, st * 3.0f, ny);
                float rho = sp;                                  // 离心距 0..1
                float taper = sqrtf(std::max(0.0f, 1.0f - rho * rho * 0.22f));
                float rr = radius * std::min(armLen, 0.99f) * taper;
                v.x = rr * ct; v.z = rr * st;
                v.y = cp * radius * 0.075f;                      // 薄壳厚度
                v.u = 0.02f + 0.96f * ((float)i / (float)segs);
                v.v = 0.02f + 0.96f * ((float)j / (float)rings);
            } else if (fam == 1) {
                // ---- 冰雹: 与原generateHailMesh同参数化的软面冰砾 ----
                float n1 = perlin.noise(nx * 2.0f, ny * 2.0f, nz * 2.0f);
                float n2 = perlin2.noise(nx * 4.5f, ny * 4.5f, nz * 4.5f);
                float r = radius * (0.88f + 0.10f * n1 + 0.05f * n2);
                float sx = 1.0f + n1 * 0.06f;
                float sy = 0.94f + n2 * 0.05f;
                float sz = 1.0f - n1 * 0.04f;
                v.x = r * nx * sx; v.y = r * ny * sy; v.z = r * nz * sz;
                v.u = 0.02f + 0.96f * ((float)i / (float)segs);
                v.v = 0.02f + 0.96f * ((float)j / (float)rings);
            } else {
                // ---- 陨石: 深沟壑致密岩壳, 轻椭球化 (方向随seed各异) ----
                float n1 = perlin.noise(nx * 2.3f, ny * 2.3f, nz * 2.3f);
                float n2 = perlin2.noise(nx * 5.0f, ny * 5.0f, nz * 5.0f);
                float ridge = fabsf(perlin3.noise(nx * 3.0f + 17.0f, ny * 3.0f, nz * 3.0f));
                float groove = smoothF((ridge - 0.28f) * 9.0f);           // 锐利熔流沟
                float craggy = radius * (0.80f + 0.22f * n1 + 0.10f * n2)
                             - groove * radius * 0.14f;
                // 比variant相关固定拉伸轴: 用seed相位旋转保证各陨石形状朝向不同
                float rollA = (float)((seed + variant * 61u) % 100u) / 100.0f * PI;
                float ca = cosf(rollA), sa = sinf(rollA);
                float ex = nx * ca - nz * sa;
                float ez = nx * sa + nz * ca;
                v.x = craggy * ex * 1.16f;                       // 拉长弹道形
                v.y = craggy * ny * 0.88f;
                v.z = craggy * ez * 0.98f;
                v.u = 0.02f + 0.96f * ((float)i / (float)segs);
                v.v = 0.02f + 0.96f * ((float)j / (float)rings);
            }
            grid.push_back(v);
        }
    }
    m.vertices = grid;
    for (int j = 0; j < rings; j++) {
        for (int i = 0; i < segs; i++) {
            uint16_t a = (uint16_t)(j * (segs + 1) + i);
            uint16_t b = (uint16_t)(a + 1);
            uint16_t c = (uint16_t)(a + (segs + 1));
            uint16_t d = (uint16_t)(c + 1);
            pushTri(m.indices, a, c, b);
            pushTri(m.indices, b, c, d);
        }
    }
    // 面积加权软法线 (同generateHailMesh)
    for (auto& v : m.vertices) { v.nx = v.ny = v.nz = 0.f; }
    for (size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        auto& a = m.vertices[m.indices[t]];
        auto& b = m.vertices[m.indices[t+1]];
        auto& c = m.vertices[m.indices[t+2]];
        float e1x=b.x-a.x, e1y=b.y-a.y, e1z=b.z-a.z;
        float e2x=c.x-a.x, e2y=c.y-a.y, e2z=c.z-a.z;
        float nx=e1y*e2z-e1z*e2y, ny=e1z*e2x-e1x*e2z, nz=e1x*e2y-e1y*e2x;
        a.nx+=nx; a.ny+=ny; a.nz+=nz;
        b.nx+=nx; b.ny+=ny; b.nz+=nz;
        c.nx+=nx; c.ny+=ny; c.nz+=nz;
    }
    for (auto& v : m.vertices) {
        float len = sqrtf(v.nx*v.nx + v.ny*v.ny + v.nz*v.nz);
        if (len > 1e-6f) { v.nx/=len; v.ny/=len; v.nz/=len; }
    }
    m.textureIndex = 8;
    return m;
}

// ============================================================================
// 通用四边形
// ============================================================================
ParticleMesh generateQuadMesh(float w, float h) {
    ParticleMesh m;
    m.vertices = {
        {-w,-h,0, 0,0, 0,0,1}, {w,-h,0, 1,0, 0,0,1},
        {w, h,0, 1,1, 0,0,1}, {-w, h,0, 0,1, 0,0,1},
    };
    m.indices = {0,1,2, 0,2,3};
    return m;
}

// ============================================================================
// 模型库初始化
// ============================================================================

// ============================================================================
// 胶囊体 (雨滴) — 沿 Y 轴
// ============================================================================
ParticleMesh generateCapsuleMesh(float radius, float halfLen, int sides, int rings) {
    ParticleMesh m;
    int jMax = rings + 2;
    for (int j = 0; j <= jMax; j++) {
        float t = (float)j / (float)jMax;
        float y, r;
        if (t < 0.2f) {
            float ph = (0.2f - t) / 0.2f * 1.5707963f;
            y = -halfLen - radius * sinf(ph);
            r = radius * cosf(ph);
        } else if (t > 0.8f) {
            float ph = (t - 0.8f) / 0.2f * 1.5707963f;
            y = halfLen + radius * sinf(ph);
            r = radius * cosf(ph);
        } else {
            float u = (t - 0.2f) / 0.6f;
            y = -halfLen + u * (2.f * halfLen);
            r = radius;
        }
        for (int i = 0; i <= sides; i++) {
            float th = (float)i / (float)sides * 6.2831853f;
            MeshVertex v;
            v.x = r * cosf(th); v.y = y; v.z = r * sinf(th);
            v.u = (float)i / (float)sides; v.v = t;
            float nx = cosf(th), nz = sinf(th), ny = 0.f;
            if (t < 0.2f) ny = -sinf((0.2f - t) / 0.2f * 1.5707963f);
            else if (t > 0.8f) ny = sinf((t - 0.8f) / 0.2f * 1.5707963f);
            float nl = sqrtf(nx*nx + ny*ny + nz*nz);
            v.nx = nx/nl; v.ny = ny/nl; v.nz = nz/nl;
            m.vertices.push_back(v);
        }
    }
    for (int j = 0; j < jMax; j++) {
        for (int i = 0; i < sides; i++) {
            int a = j*(sides+1)+i, b=a+1, c=a+(sides+1), d=c+1;
            pushTri(m.indices, a, c, b);
            pushTri(m.indices, b, c, d);
        }
    }
    return m;
}

ParticleMesh generateEllipsoidMesh(float rx, float ry, float rz, int subdiv) {
    ParticleMesh m;
    for (int j = 0; j <= subdiv; j++) {
        for (int i = 0; i <= subdiv; i++) {
            float phi = (float)j / subdiv * 3.14159265f;
            float theta = (float)i / subdiv * 6.2831853f;
            MeshVertex v;
            float sx = sinf(phi)*cosf(theta), sy = cosf(phi), sz = sinf(phi)*sinf(theta);
            v.x = rx*sx; v.y = ry*sy; v.z = rz*sz;
            v.u = (float)i/subdiv; v.v = (float)j/subdiv;
            v.nx = sx/(rx*rx+1e-6f); v.ny = sy/(ry*ry+1e-6f); v.nz = sz/(rz*rz+1e-6f);
            float nl = sqrtf(v.nx*v.nx+v.ny*v.ny+v.nz*v.nz);
            v.nx/=nl; v.ny/=nl; v.nz/=nl;
            m.vertices.push_back(v);
        }
    }
    for (int j = 0; j < subdiv; j++) {
        for (int i = 0; i < subdiv; i++) {
            int a=j*(subdiv+1)+i, b=a+1, c=a+(subdiv+1), d=c+1;
            pushTri(m.indices, a, c, b);
            pushTri(m.indices, b, c, d);
        }
    }
    return m;
}

ParticleMesh generateBoltMesh(int segments, float radius, int sides) {
    ParticleMesh m;
    std::vector<float> cx(segments+1), cy(segments+1), cz(segments+1);
    float jag = 0.22f;
    for (int s = 0; s <= segments; s++) {
        float t = (float)s / (float)segments;
        cy[s] = 0.55f - t * 1.10f;
        float h = sinf(t * 17.3f) * cosf(t * 9.1f);
        cx[s] = h * jag * (0.3f + 0.7f * t);
        cz[s] = cosf(t * 13.7f) * jag * 0.35f;
    }
    for (int s = 0; s <= segments; s++) {
        float tx, ty, tz;
        if (s == 0) { tx=cx[1]-cx[0]; ty=cy[1]-cy[0]; tz=cz[1]-cz[0]; }
        else if (s == segments) { tx=cx[s]-cx[s-1]; ty=cy[s]-cy[s-1]; tz=cz[s]-cz[s-1]; }
        else { tx=cx[s+1]-cx[s-1]; ty=cy[s+1]-cy[s-1]; tz=cz[s+1]-cz[s-1]; }
        float tl = sqrtf(tx*tx+ty*ty+tz*tz)+1e-6f;
        tx/=tl; ty/=tl; tz/=tl;
        float ax = (fabsf(ty) < 0.9f) ? 0.f : 1.f, ay = (fabsf(ty) < 0.9f) ? 1.f : 0.f, az = 0.f;
        float bx = ty*az - tz*ay, by = tz*ax - tx*az, bz = tx*ay - ty*ax;
        float bl = sqrtf(bx*bx+by*by+bz*bz)+1e-6f;
        bx/=bl; by/=bl; bz/=bl;
        float cxn = ty*bz - tz*by, cyn = tz*bx - tx*bz, czn = tx*by - ty*bx;
        float taper = 1.0f - 0.35f * fabsf((float)s/(float)segments - 0.5f)*2.f;
        float rr = radius * taper;
        for (int i = 0; i <= sides; i++) {
            float th = (float)i / (float)sides * 6.2831853f;
            float c = cosf(th), s2 = sinf(th);
            MeshVertex v;
            v.x = cx[s] + (bx*c + cxn*s2)*rr;
            v.y = cy[s] + (by*c + cyn*s2)*rr;
            v.z = cz[s] + (bz*c + czn*s2)*rr;
            v.u = (float)i/(float)sides; v.v = (float)s/(float)segments;
            v.nx = bx*c + cxn*s2; v.ny = by*c + cyn*s2; v.nz = bz*c + czn*s2;
            m.vertices.push_back(v);
        }
    }
    for (int s = 0; s < segments; s++) {
        for (int i = 0; i < sides; i++) {
            int a=s*(sides+1)+i, b=a+1, c=a+(sides+1), d=c+1;
            pushTri(m.indices, a, c, b);
            pushTri(m.indices, b, c, d);
        }
    }
    for (int bch = 0; bch < 3; bch++) {
        int s0 = 3 + bch * 3;
        if (s0 >= segments - 1) break;
        float ox = cx[s0], oy = cy[s0], oz = cz[s0];
        float side = (bch % 2 == 0) ? 1.f : -1.f;
        float ex = ox + side * 0.35f, ey = oy - 0.28f, ez = oz + side * 0.08f;
        uint16_t base = (uint16_t)m.vertices.size();
        for (int k = 0; k <= 4; k++) {
            float t = (float)k / 4.f;
            float px = ox + (ex-ox)*t, py = oy + (ey-oy)*t, pz = oz + (ez-oz)*t;
            float rr = radius * 0.55f * (1.f - 0.4f*t);
            for (int i = 0; i <= 4; i++) {
                float th = (float)i / 4.f * 6.2831853f;
                MeshVertex v;
                v.x = px + cosf(th)*rr; v.y = py; v.z = pz + sinf(th)*rr;
                v.u = (float)i/4.f; v.v = t;
                v.nx = cosf(th); v.ny = 0; v.nz = sinf(th);
                m.vertices.push_back(v);
            }
        }
        for (int k = 0; k < 4; k++) {
            for (int i = 0; i < 4; i++) {
                int a = base + k*5 + i, b=a+1, c=a+5, d=c+1;
                pushTri(m.indices, a, c, b);
                pushTri(m.indices, b, c, d);
            }
        }
    }
    return m;
}

ParticleMesh generateSplashCrownMesh(int spokes, float radius) {
    ParticleMesh m;
    // 屏幕 XY 平面皇冠 (相机看向 XY, Z=深度)
    int discN = 24;
    m.vertices.push_back({0, 0, 0.02f, 0.5f, 0.5f, 0, 0, 1});
    for (int i = 0; i < discN; i++) {
        float a = (float)i / discN * 6.2831853f;
        float r = radius * 0.22f;
        m.vertices.push_back({cosf(a)*r, sinf(a)*r, 0.02f, (cosf(a)+1)*0.5f, (sinf(a)+1)*0.5f, 0, 0, 1});
    }
    for (int i = 0; i < discN; i++) {
        pushTri(m.indices, 0, (uint16_t)(1 + i), (uint16_t)(1 + (i+1)%discN));
    }
    for (int s = 0; s < spokes; s++) {
        float a = (float)s / spokes * 6.2831853f + 0.1f;
        float c = cosf(a), si = sinf(a);
        float r0 = radius * 0.18f, r1 = radius * (0.75f + 0.2f * ((s%3)*0.15f));
        float h = 0.12f + 0.18f * ((s%4)*0.12f);
        float w = 0.04f;
        uint16_t b = (uint16_t)m.vertices.size();
        auto add = [&](float rr, float zz, float ox, float oy) {
            m.vertices.push_back({c*rr + ox, si*rr + oy, zz, rr/radius, zz, c, si, 0.3f});
        };
        add(r0, 0.02f, -si*w, c*w); add(r0, 0.02f, si*w, -c*w);
        add(r1, h, -si*w*0.6f, c*w*0.6f); add(r1, h, si*w*0.6f, -c*w*0.6f);
        add(r1*1.05f, h*0.35f, 0, 0);
        pushTri(m.indices, b, b+1, b+2);
        pushTri(m.indices, b+1, b+3, b+2);
        pushTri(m.indices, b+2, b+3, b+4);
    }
    return m;
}

ParticleMesh generateRippleRingMesh(int rings, int segments) {
    ParticleMesh m;
    for (int r = 0; r < rings; r++) {
        float r0 = 0.18f + r * 0.22f;
        float r1 = r0 + 0.045f;
        float z = 0.01f + r * 0.008f;
        uint16_t base = (uint16_t)m.vertices.size();
        for (int i = 0; i <= segments; i++) {
            float a = (float)i / segments * 6.2831853f;
            float ca = cosf(a), sa = sinf(a);
            m.vertices.push_back({ca*r0, sa*r0, z, (float)i/segments, 0, 0, 0, 1});
            m.vertices.push_back({ca*r1, sa*r1, z, (float)i/segments, 1, 0, 0, 1});
        }
        for (int i = 0; i < segments; i++) {
            uint16_t a = base + i*2, b=(uint16_t)(a+1), c=(uint16_t)(a+2), d=(uint16_t)(a+3);
            pushTri(m.indices, a, c, b);
            pushTri(m.indices, b, c, d);
        }
    }
    return m;
}



// 体积粒子包围盒代理 (仅作 raymarch 域, 不是实体外观)
ParticleMesh generateVolumeBoxMesh() {
    return generateVolumeBoxMeshSubdiv(1);
}

// subdiv>=1: 每面细分成 subdiv×subdiv 四边形 → 提高 FS 采样分辨率 (水波防像素块)
ParticleMesh generateVolumeBoxMeshSubdiv(int subdiv) {
    ParticleMesh m;
    if (subdiv < 1) subdiv = 1;
    const float h = 0.5f;
    auto addGridFace = [&](float nx, float ny, float nz,
                           float ox, float oy, float oz,
                           float ux, float uy, float uz,
                           float vx, float vy, float vz) {
        for (int j = 0; j < subdiv; j++) {
            for (int i = 0; i < subdiv; i++) {
                float u0 = (float)i / (float)subdiv;
                float u1 = (float)(i + 1) / (float)subdiv;
                float v0 = (float)j / (float)subdiv;
                float v1 = (float)(j + 1) / (float)subdiv;
                auto vert = [&](float uu, float vv) {
                    float x = ox + ux * (uu * 2.f - 1.f) * h + vx * (vv * 2.f - 1.f) * h;
                    float y = oy + uy * (uu * 2.f - 1.f) * h + vy * (vv * 2.f - 1.f) * h;
                    float z = oz + uz * (uu * 2.f - 1.f) * h + vz * (vv * 2.f - 1.f) * h;
                    m.vertices.push_back({x, y, z, uu, vv, nx, ny, nz});
                };
                uint16_t base = (uint16_t)m.vertices.size();
                vert(u0, v0); vert(u1, v0); vert(u1, v1); vert(u0, v1);
                pushTri(m.indices, base, base + 1, base + 2);
                pushTri(m.indices, base, base + 2, base + 3);
            }
        }
    };
    // ±Z ±Y ±X
    addGridFace(0, 0, -1, 0, 0, -h, 1, 0, 0, 0, 1, 0);
    addGridFace(0, 0,  1, 0, 0,  h, 1, 0, 0, 0, 1, 0);
    addGridFace(0, -1, 0, 0, -h, 0, 1, 0, 0, 0, 0, 1);
    addGridFace(0,  1, 0, 0,  h, 0, 1, 0, 0, 0, 0, 1);
    addGridFace(-1, 0, 0, -h, 0, 0, 0, 1, 0, 0, 0, 1);
    addGridFace( 1, 0, 0,  h, 0, 0, 0, 1, 0, 0, 0, 1);
    return m;
}

// ============================================================================
// 昆虫模型: 3D身体(头/胸/腹+触角) + 4片翅膀面片
// 每种variant生成独立的mesh (不同身体比例/翅膀形状/大小)
// 10种昆虫合并到 slot[16] 中, 每种顶点数相同
// ============================================================================
struct InsectParams {
    float bodyLen;    float bodyHeadR;  float bodyThoraxR; float bodyAbdomenR;
    float foreWingLen; float foreWingWid; float hindWingLen; float hindWingWid;
    float antLen;
    int   bodySeg, bodyRings, wingSubX, wingSubY;
    float bodyAspect;  // 身体纵横比: >1=细长(蜻蜓), <1=粗短(甲虫)
    float bodyCurve;   // 身体弯曲度: 蜜蜂弯曲, 蜻蜓直
    float foreRootOff; // v32: 前翅根部Y偏移 (相对bodyWaistY)
    float hindRootOff; // v32: 后翅根部Y偏移 (相对bodyWaistY)
};

static InsectParams getInsectParams(int variant) {
    // 读取昆虫配置参数
    auto& cfg = InsectConfigManager::instance();
    auto& g = cfg.global();
    const InsectConfig& ic = cfg.get(variant);

    InsectParams ip;
    ip.bodyLen       = ic.bodyLen;
    ip.bodyHeadR     = ic.bodyHeadR;
    ip.bodyThoraxR   = ic.bodyThoraxR;
    ip.bodyAbdomenR  = ic.bodyAbdomenR;
    ip.foreWingLen   = ic.foreWingLen;
    ip.foreWingWid   = ic.foreWingWid;
    ip.hindWingLen   = ic.hindWingLen;
    ip.hindWingWid   = ic.hindWingWid;
    ip.antLen        = ic.antLen;
    ip.bodySeg       = g.bodySeg;
    ip.bodyRings     = g.bodyRings;
    ip.wingSubX      = g.wingSubX;
    ip.wingSubY      = g.wingSubY;
    ip.bodyAspect    = ic.bodyAspect;
    ip.bodyCurve     = ic.bodyCurve;
    ip.foreRootOff   = ic.foreRootOff;
    ip.hindRootOff   = ic.hindRootOff;
    return ip;
}

// Per-variant wing profile: 返回宽度乘数和前后缘偏移
// widMul: 0~1, 控制翅膀在每个位置的宽度比例 (0=无翅, 1=满宽)
// 基于真实昆虫翅膀形状特征, 但保持sin曲线骨架确保边缘收窄
// t: 0=翅根 → 1=翅尖
struct WingProf { float widMul; float leadShift; float trailShift; float lengthMul; };

static WingProf getWingProfile(int variant, bool isHind, float t) {
    WingProf wp = {1.0f, 0.0f, 0.0f, 1.0f};
    // v10c: mesh轮廓用sin曲线, 与texture alpha配合定义翅膀形状
    // 翅根窄→中段最宽→翅尖收窄 (sin(t*π)骨架)
    switch (variant) {
        case 0: // 闪蝶: 宽大圆翅
            wp.widMul = sinf(t * 3.14159f * 0.92f) * (1.0f - t * 0.08f);
            break;
        case 1: // 凤蝶: 前翅三角, 后翅尾突
            if (!isHind) {
                wp.widMul = sinf(t * 3.14159f * 0.88f) * (1.0f - t * 0.30f);
            } else {
                if (t > 0.72f) {
                    float tt = (t - 0.72f) / 0.28f;
                    wp.widMul = sinf(tt * 3.14159f) * 0.18f + 0.03f;
                    wp.trailShift = -tt * 0.30f;
                    wp.lengthMul = 1.20f;
                } else {
                    wp.widMul = sinf(t / 0.72f * 3.14159f) * (1.0f - t * 0.10f) * 0.90f;
                }
            }
            break;
        case 2: // 粉蝶: 圆翅
            wp.widMul = sinf(t * 3.14159f * 0.95f) * (1.0f - t * 0.12f);
            break;
        case 3: // 斑蝶: 宽翅
            wp.widMul = sinf(t * 3.14159f * 0.90f) * (1.0f - t * 0.15f);
            break;
        case 4: // 蜜蜂: 短小窄翅
            wp.widMul = sinf(t * 3.14159f * 1.05f) * (1.0f - t * 0.05f) * 0.75f;
            break;
        case 5: // 甲虫: 鞘翅椭圆
            wp.widMul = sinf(t * 3.14159f * 0.80f) * 0.92f;
            if (t > 0.85f) wp.widMul *= (1.0f - (t - 0.85f) / 0.15f * 0.6f);
            break;
        case 6: // 蜻蜓: 细长
            wp.widMul = sinf(t * 3.14159f * 0.85f) * (0.50f + 0.50f * (1.0f - t * 0.15f));
            break;
        case 7: // 豆娘: 更细
            wp.widMul = sinf(t * 3.14159f * 0.88f) * 0.40f;
            break;
        case 8: // 炫彩蝶: 大翅
            wp.widMul = sinf(t * 3.14159f * 0.92f) * (1.0f - t * 0.08f);
            break;
        case 9: // 小精灵: 瓣状
            wp.widMul = sinf(t * 3.14159f) * 0.85f;
            break;
    }
    if (wp.widMul < 0) wp.widMul = 0;
    return wp;
}

static int g_insectVertsPerVariant = 0;
int getInsectVertsPerVariant() { return g_insectVertsPerVariant; }

ParticleMesh generateInsectMesh(int variant) {
    variant = std::max(0, std::min(9, variant));
    InsectParams ip = getInsectParams(variant);
    ParticleMesh m;

    auto addQuad = [&](float x0,float y0,float z0, float u0,float v0,
                       float x1,float y1,float z1, float u1,float v1,
                       float x2,float y2,float z2, float u2,float v2,
                       float x3,float y3,float z3, float u3,float v3,
                       float nx, float ny, float nz) {
        uint16_t base = (uint16_t)m.vertices.size();
        m.vertices.push_back({x0,y0,z0, u0,v0, nx,ny,nz});
        m.vertices.push_back({x1,y1,z1, u1,v1, nx,ny,nz});
        m.vertices.push_back({x2,y2,z2, u2,v2, nx,ny,nz});
        m.vertices.push_back({x3,y3,z3, u3,v3, nx,ny,nz});
        pushTri(m.indices, base, base+1, base+2);
        pushTri(m.indices, base, base+2, base+3);
    };

    // === 身体: 沿Y轴三段封闭截面管 (头球/胸粗/腹锥 — 明显形态区分) ===
    // 需求来源: 昆虫身体需要头/胸/腹三段明显区分, 体现物种特征
    // 坐标系: 当前Mesh空间 — X=截面宽度, Y=身体纵轴(+Y=头部), Z=截面深度(腹部厚度)
    //         截面圆参数化: X=r*cos(a), Z=r*sin(a)*bodyFlatZ
    // === 3段式身体: 头球+胸球+尾胶囊体 ===
    // 规格严格按风主指示:
    //   头部: 球形 半径R1=bodyHeadR
    //   胸部: 球形 半径R2=bodyThoraxR
    //   尾部: 胶囊体 半径R3=bodyAbdomenR 长度按ini bodyLen
    //   头胸交错深度=R1, 胸腹交错深度=R2
    
    const float R1 = ip.bodyHeadR;       // 头部半径
    const float R2 = ip.bodyThoraxR;     // 胸部半径
    const float R3 = ip.bodyAbdomenR;    // 腹部半径

    // Y轴关键位置 (供bodyRadius和后续触角/腿/翅膀代码使用)
    const float bodyHeadY  = ip.bodyLen;           // 头顶

    // 头球中心: 头顶在bodyHeadY, 球心下移R1
    float headCY = bodyHeadY - R1;
    // 头胸交错深度=min(R1,R2)/2 → 球心距=R1+R2-min(R1,R2)/2
    float headThoraxOverlap = std::min(R1, R2) * 0.5f;
    float thoraxCY = headCY - (R1 + R2 - headThoraxOverlap);
    // 胸腹交错深度=min(R2,R3)/2 → 胶囊体前端插入胸球内min(R2,R3)/2
    float thoraxAbdOverlap = std::min(R2, R3) * 0.5f;
    float abdTopY = thoraxCY + thoraxAbdOverlap;  // 胶囊体前端Y

    // 腹部胶囊体长度: 优先从INI配置读取
    auto& _icfg0 = InsectConfigManager::instance();
    float abdLenCfg = _icfg0.get(variant).bodyAbdomenLen;
    const float bodyTailY = (abdLenCfg > 0.0f) ? (abdTopY - abdLenCfg) : (-ip.bodyLen * 0.72f);

    // 颈部和腰部位置 (供触角/腿/翅膀代码使用)
    const float bodyNeckY  = headCY;   // 头胸交界 ≈ 头球中心
    const float bodyWaistY = thoraxCY; // 胸腹交界 ≈ 胸球中心

    
    auto bodyRadius = [&](float y) -> float {
        // === 头球 ===
        float dyH = y - headCY;
        float headR = (fabsf(dyH) < R1) ? sqrtf(R1*R1 - dyH*dyH) : 0.0f;
        
        // === 胸球 ===
        float dyT = y - thoraxCY;
        float thoraxR = (fabsf(dyT) < R2) ? sqrtf(R2*R2 - dyT*dyT) : 0.0f;
        
        // === 腹部胶囊体 ===
        // Y轴: 大=头, 小=尾. abdTopY=前端(大), bodyTailY=尾尖(小)
        // 前端半球中心: abdTopY (在胸球内交错)
        // 尾端半球中心: bodyTailY + backR
        // 圆柱段: 在前端半球中心和尾端半球中心之间
        float frontR = (_icfg0.get(variant).bodyAbdomenFrontR > 0.0f) ? _icfg0.get(variant).bodyAbdomenFrontR : R3;
        float backR  = (_icfg0.get(variant).bodyAbdomenBackR > 0.0f) ? _icfg0.get(variant).bodyAbdomenBackR : R3 * 0.4f;
        
        float frontCenterY = abdTopY;              // 前端半球中心
        float backCenterY  = bodyTailY + backR;    // 尾端半球中心
        
        float abdR = 0.0f;
        if (y <= frontCenterY && y >= backCenterY) {
            // 圆柱段: y在两个半球中心之间, 半径线性渐变
            float t = (frontCenterY - y) / (frontCenterY - backCenterY + 1e-5f); // 0=前端 1=尾端
            abdR = frontR + (backR - frontR) * t;
        } else if (y > frontCenterY && y < frontCenterY + frontR) {
            // 前端半球: y在frontCenterY上方(头部方向), 球心=frontCenterY, 半径=frontR
            float dy = y - frontCenterY;
            abdR = sqrtf(std::max(0.0f, frontR*frontR - dy*dy));
        } else if (y < backCenterY && y > backCenterY - backR) {
            // 尾端半球: y在backCenterY下方(尾部方向), 球心=backCenterY, 半径=backR
            float dy = backCenterY - y;
            abdR = sqrtf(std::max(0.0f, backR*backR - dy*dy));
        }
        
        return std::max(headR, std::max(thoraxR, abdR));
    };

    for (int j = 0; j < ip.bodyRings; j++) {
        float t0 = (float)j / ip.bodyRings, t1 = (float)(j+1) / ip.bodyRings;
        float y0 = bodyHeadY + (bodyTailY - bodyHeadY) * t0;
        float y1 = bodyHeadY + (bodyTailY - bodyHeadY) * t1;
        float r0 = bodyRadius(y0), r1 = bodyRadius(y1);
        // 身体纵横比: 头部球形(Z不压扁), 胸腹部可略扁
        float yMid = (y0 + y1) * 0.5f;
        float bodyFlatZ;
        if (yMid >= bodyNeckY) {
            bodyFlatZ = 1.0f;  // 头部: 完整球形
        } else {
            bodyFlatZ = 1.0f / ip.bodyAspect;  // 胸腹部: 椭球
        }
        // 身体弯曲(蜜蜂): Y偏移随t变化
        float curve0 = ip.bodyCurve * sinf(t0 * 3.14159f) * ip.bodyLen * 0.3f;
        float curve1 = ip.bodyCurve * sinf(t1 * 3.14159f) * ip.bodyLen * 0.3f;
        for (int i = 0; i < ip.bodySeg; i++) {
            float a0 = (float)i / ip.bodySeg * 6.28318f;
            float a1 = (float)(i+1) / ip.bodySeg * 6.28318f;
            float ca0=cosf(a0),sa0=sinf(a0),ca1=cosf(a1),sa1=sinf(a1);
            float uMid = 5.0f + (t0 + t1) * 0.5f;
            addQuad(
                r0*ca0, y0+curve0, r0*sa0*bodyFlatZ, uMid, (float)i/ip.bodySeg,
                r1*ca0, y1+curve1, r1*sa0*bodyFlatZ, uMid, (float)i/ip.bodySeg,
                r1*ca1, y1+curve1, r1*sa1*bodyFlatZ, uMid, (float)(i+1)/ip.bodySeg,
                r0*ca1, y0+curve0, r0*sa1*bodyFlatZ, uMid, (float)(i+1)/ip.bodySeg,
                ca0, 0, sa0
            );
        }
    }

    // === 触角 (粗细从INI配置读取) ===
    auto& _icfg = InsectConfigManager::instance();
    const float antR = _icfg.get(variant).antR;
    const float S_global = _icfg.global().scale;
    for (int side = 0; side < 2; side++) {
        float dir = (side == 0) ? -1.0f : 1.0f;
        float startY = bodyHeadY - 0.005f * S_global;
        int antSegs = 6;
        for (int s = 0; s < antSegs; s++) {
            float t0 = (float)s / antSegs, t1 = (float)(s+1) / antSegs;
            float y0 = startY + t0 * ip.antLen * 0.8f;
            float y1 = startY + t1 * ip.antLen * 0.8f;
            float x0 = dir * t0 * ip.antLen * 0.6f;
            float x1 = dir * t1 * ip.antLen * 0.6f;
            float r0 = antR * (1.0f - t0 * 0.3f);
            float r1 = antR * (1.0f - t1 * 0.3f);
            // 末端膨大 (凤蝶球杆状触角)
            if (s == antSegs - 1) { r0 = antR * 1.8f; r1 = antR * 1.5f; }
            int aSeg = 6;
            for (int i = 0; i < aSeg; i++) {
                float a0 = (float)i / aSeg * 6.28318f;
                float a1 = (float)(i+1) / aSeg * 6.28318f;
                addQuad(
                    x0+r0*cosf(a0), y0+r0*sinf(a0), 0, 2.52f, 0,
                    x1+r1*cosf(a0), y1+r1*sinf(a0), 0, 2.52f, 0,
                    x1+r1*cosf(a1), y1+r1*sinf(a1), 0, 2.52f, 0,
                    x0+r0*cosf(a1), y0+r0*sinf(a1), 0, 2.52f, 0,
                    cosf(a0), sinf(a0), 0
                );
            }
        }
    }

    // === 6条腿: 3对, 胸部附着, 膝关节弯曲, 细锥形 ===
    // v20: 缩短腿长30%+加粗50% (消除鹤蝇感)
    {
        const float legR0 = 0.010f * 2.6316f;   // v20: 腿根部加粗 (原0.007)
        const float legLen = ip.bodyThoraxR * 1.5f; // v20: 缩短腿长 (原2.2)
        // 3对腿的附着Y位置 (前足靠头, 后足靠腹)
        float legYs[3] = {
            bodyNeckY - (bodyNeckY - bodyWaistY) * 0.25f,  // 前足
            bodyWaistY + (bodyNeckY - bodyWaistY) * 0.10f,  // 中足
            bodyWaistY - (bodyWaistY - bodyTailY) * 0.10f    // 后足
        };
        // 每对腿的伸展角度 (Z方向, 向外向下, 加大X方向展开)
        float legAngles[3] = { 0.4f, 0.0f, -0.4f }; // 前足前伸, 后足后伸
        for (int pair = 0; pair < 3; pair++) {
            float legY = legYs[pair];
            float legA = legAngles[pair];
            for (int side = 0; side < 2; side++) {
                float dirX = (side == 0) ? -1.0f : 1.0f;
                // 腿分两段: 股节(向下外) + 胫节(向下内, 膝关节弯曲)
                float femurLen = legLen * 0.55f;
                float tibiaLen = legLen * 0.45f;
                // 股节方向: X向外, Z向下, Y略偏移
                float femurEndX = dirX * (ip.bodyThoraxR + femurLen * 0.6f);
                float femurEndZ = -femurLen * 0.4f;
                float femurEndY = legY - femurLen * 0.15f + legA * femurLen * 0.3f;
                // 胫节方向: 从膝部向更下方+略向内 (膝关节弯曲)
                float tibiaEndX = femurEndX + dirX * tibiaLen * 0.10f;
                float tibiaEndZ = femurEndZ - tibiaLen * 0.6f;
                float tibiaEndY = femurEndY - tibiaLen * 0.25f;
                // 股节: 6面锥管
                int legSides = 6;
                for (int s = 0; s < legSides; s++) {
                    float a0 = (float)s / legSides * 6.28318f;
                    float a1 = (float)(s+1) / legSides * 6.28318f;
                    // 起点: 胸部表面
                    float sx0 = dirX * ip.bodyThoraxR * cosf(a0) * 0.3f;
                    float sz0 = ip.bodyThoraxR * sinf(a0) * 0.3f;
                    float sx1 = dirX * ip.bodyThoraxR * cosf(a1) * 0.3f;
                    float sz1 = ip.bodyThoraxR * sinf(a1) * 0.3f;
                    addQuad(
                        sx0, legY, sz0, 2.6f, 0.1f,
                        femurEndX + legR0*cosf(a0)*0.7f, femurEndY, femurEndZ + legR0*sinf(a0)*0.7f, 2.6f, 0.3f,
                        femurEndX + legR0*cosf(a1)*0.7f, femurEndY, femurEndZ + legR0*sinf(a1)*0.7f, 2.6f, 0.3f,
                        sx1, legY, sz1, 2.6f, 0.1f,
                        cosf(a0), 0, sinf(a0)
                    );
                    // 胫节: 从膝到足尖 (更细)
                    float tibR0 = legR0 * 0.55f, tibR1 = legR0 * 0.20f;
                    addQuad(
                        femurEndX + tibR0*cosf(a0), femurEndY, femurEndZ + tibR0*sinf(a0), 2.6f, 0.3f,
                        tibiaEndX + tibR1*cosf(a0), tibiaEndY, tibiaEndZ + tibR1*sinf(a0), 2.6f, 0.5f,
                        tibiaEndX + tibR1*cosf(a1), tibiaEndY, tibiaEndZ + tibR1*cosf(a1), 2.6f, 0.5f,
                        femurEndX + tibR0*cosf(a1), femurEndY, femurEndZ + tibR0*sinf(a1), 2.6f, 0.3f,
                        cosf(a0), 0, sinf(a0)
                    );
                }
            }
        }
    }

    // === 复眼: 头部两侧半球 (UV=4.0: FS复眼阈值) ===
    {
        // 眼睛半径: 优先从INI配置读取, 否则按物种自动
        float eyeR;
        if (_icfg.get(variant).eyeR > 0.0f) {
            eyeR = _icfg.get(variant).eyeR;
        } else {
            float eyeSizeMul = 0.42f;
            if (variant == 6 || variant == 7) eyeSizeMul = 0.90f;
            else if (variant == 5) eyeSizeMul = 0.50f;
            else if (variant == 4) eyeSizeMul = 0.42f;
            eyeR = ip.bodyHeadR * eyeSizeMul;
        }
        // 眼球中心在头部侧前方45度: X方向(侧)+Y方向(前)各偏移
        const float s45 = 0.30710678f;
        const float eyeOff = -ip.bodyHeadR * 0.5f;
        const float eyeCx = eyeOff * s45;           // X偏移(侧方)
        const float eyeCy = bodyHeadY - ip.bodyHeadR * 0.2f + eyeOff * s45;  // Y偏移(前方)
        const int eyeBands = 5, eyeSlices = 10;
        for (int side = 0; side < 2; side++) {
            float dirX = (side == 0) ? -1.0f : 1.0f;
            for (int band = 0; band < eyeBands; band++) {
                float phi0 = (float)band / eyeBands * 1.5708f;
                float phi1 = (float)(band+1) / eyeBands * 1.5708f;
                float r0 = eyeR * cosf(phi0), ry0 = eyeR * sinf(phi0);
                float r1 = eyeR * cosf(phi1), ry1 = eyeR * sinf(phi1);
                for (int sl = 0; sl < eyeSlices; sl++) {
                    float th0 = (float)sl / eyeSlices * 2.28318f;
                    float th1 = (float)(sl+1) / eyeSlices * 6.28318f;
                    // 完整半球, 极轴朝侧前方(眼球中心已偏移到侧前方)
                    addQuad(
                        dirX*(eyeCx + r0*cosf(th0)), eyeCy + ry0, r0*sinf(th0), 4.0f, 0.0f,
                        dirX*(eyeCx + r1*cosf(th0)), eyeCy + ry1, r1*sinf(th0), 4.0f, 0.2f,
                        dirX*(eyeCx + r1*cosf(th1)), eyeCy + ry1, r1*sinf(th1), 4.0f, 0.2f,
                        dirX*(eyeCx + r0*cosf(th1)), eyeCy + ry0, r0*sinf(th1), 4.0f, 0.0f,
                        dirX*cosf(th0), sinf(phi0)*0.5f + 0.3f, sinf(th0)
                    );
                }
            }
        }
    }

    // === 翅膀: per-variant轮廓profile ===
    // v32: per-species翅膀Y偏移 (凤蝶验证正确的值保留, 其他物种独立)
    const float foreRootY = bodyWaistY + ip.foreRootOff;
    const float hindRootY = bodyWaistY + ip.hindRootOff;

    // v20c: 翅膀改为2三角形大面片 (消除wingSubX分段产生的竖条纹)
    // v29d: 3D曲面翅膀 — 细分网格 + 微弧度camber
    // 翅膀是薄膜但不是绝对平面: 翅根厚→翅尖薄, 中央微凸
    // === 翅膀: 平坦单层双面面片 ===
    // 需求来源: 风主要求翅膀必须是平坦、单层、双面面片!
    //   - 平坦: Z=zOffset(常量), 无camber弧度
    //   - 单层: 只生成一组三角形(不需要正反面几何)
    //   - 双面: 通过shader的双面光照(abs(dot(N,V)))实现
    // 数据来源: dirX=±1(左/右), rootY=翅根Y坐标, wingLen=翅长, wingWid=翅宽
    //           uvBase=UV起始, zOffset=Z偏移(前翅0, 后翅0)
    // 原理: 当前坐标系 — X=翅长(左右), Y=翅宽(沿身体前后), Z=翅膀法线
    //       翅膀在XY平面展开, 法线=(0,0,1), Z恒定
    // 正确性: 8×4网格细分确保flap扭转时有足够顶点变形
    //         顶点格式: (x, y, z, u, v, nx, ny, nz)
    auto addWing = [&](float dirX, float rootY, float wingLen, float wingWid,
                       int subX, int subY, float uvBase, bool isHind, float zOffset) {
        // v35: 翅根偏移到胸部宽度3/4处, 露出身体大部分
        float wingRootOff = ip.bodyThoraxR * 0.75f;
        float x0 = dirX * wingRootOff, x1 = dirX * (wingRootOff + wingLen * 1.1f);
        float halfWid = wingWid * 0.55f;
        float u0 = uvBase, u1 = uvBase + 1.0f;
        // v37: 翅膀=2三角形平面 (4顶点). 形状完全由FS alpha/discard控制
        // 风主指示: 平面翅膀不需要细分, 多三角形反而产生弯曲视觉假象
        {
            uint16_t base0 = (uint16_t)m.vertices.size();
            m.vertices.push_back({x0, rootY - halfWid, zOffset, u0, 0.0f, 0, 0, 1});
            m.vertices.push_back({x1, rootY - halfWid, zOffset, u1, 0.0f, 0, 0, 1});
            m.vertices.push_back({x1, rootY + halfWid, zOffset, u1, 1.0f, 0, 0, 1});
            m.vertices.push_back({x0, rootY + halfWid, zOffset, u0, 1.0f, 0, 0, 1});
            pushTri(m.indices, base0, base0+1, base0+2);
            pushTri(m.indices, base0, base0+2, base0+3);
        }
    };

    // v34: 先添加后翅(先画→被覆盖), 后添加前翅(后画→覆盖后翅)
    // blend=premultiplied alpha: 后画的覆盖先画的 → 前翅在后翅之上
    const float foreZ = 0.0f;
    const float hindZ = 0.0f;
    addWing(-1, hindRootY, ip.hindWingLen, ip.hindWingWid, ip.wingSubX, ip.wingSubY, 1.0f, true, hindZ);
    addWing(+1, hindRootY, ip.hindWingLen, ip.hindWingWid, ip.wingSubX, ip.wingSubY, 1.0f, true, hindZ);
    addWing(-1, foreRootY, ip.foreWingLen, ip.foreWingWid, ip.wingSubX, ip.wingSubY, 0.0f, false, foreZ);
    addWing(+1, foreRootY, ip.foreWingLen, ip.foreWingWid, ip.wingSubX, ip.wingSubY, 0.0f, false, foreZ);


    m.textureIndex = 0;

    // === 坐标系交换: 旧(x,y,z) → 新(x,z,-y) ===
    // 图片坐标系: X+右, Y+上, Z+出屏幕(近), Z-进屏幕(远)
    // 新Mesh: X=翅长(左右), Y=翅法线(上下/背), Z=身体纵轴(头=-Z远方)
    // 翅膀法线(0,0,1)→(0,1,0): Y+上=背部朝天 ✓
    // 身体头(+Y)→Z=-Y=-Z方向: 头朝远方(进屏幕) ✓
    // 平视(camPitch=0): 翅膀XZ水平面, 从侧面看到上下扇动 ✓
    // 俯视(camPitch=+90°绕X): 翅法线(0,1,0)→(0,0,1)=+Z朝相机 → 看背部 ✓
    //   头(0,0,-1)→(0,1,0)=+Y上方 → 头朝远方(上方) ✓
    for (auto& v : m.vertices) {
        float oldY = v.y, oldZ = v.z;
        v.y = oldZ;
        v.z = -oldY;
        float oldNy = v.ny, oldNz = v.nz;
        v.ny = oldNz;
        v.nz = -oldNy;
    }
    return m;
}

// ============================================================================
// #1679 generateBirdMesh — 飞鸟模型
// 翅膀跟昆虫一样: 左右各两片平面四边形, 外形完全由贴图 alpha 决定
// (细分网格会跟贴图对不齐, 看起来像两块板).
//
// 坐标系 (生成时, 与昆虫同构, 之后统一交换到渲染坐标系):
//   X=左右(翅展), Y=身体纵轴(+Y=头), Z=上下(背)
// 交换后(渲染): X=翅展, Y=背(上), Z=身体纵轴(头=-Z)
//
// UV编码 (u区间区分部件, VS/FS按区间路由 — 不可改区间):
//   [0,1)=翅内段 (v: 0=后缘 1=前缘; 贴图 TEX_FLY_BASE+variant)
//   [1,2)=翅外段
//   [2,3)=尾羽 (程序化着色)
//   [3,4)=头颈+喙  (3.1颈 / 3.5头 / 3.8-3.9喙)
//   [4,5)=身体 (v: 沿身体 0=头端 1=尾端)
// ============================================================================
ParticleMesh generateBirdMesh(int variant) {
    variant = std::max(0, std::min(9, variant));
    ParticleMesh m;

    auto pushTri = [&](uint16_t a, uint16_t b, uint16_t c) {
        m.indices.push_back(a); m.indices.push_back(b); m.indices.push_back(c);
    };
    auto addQuad = [&](float x0,float y0,float z0, float u0,float v0,
                       float x1,float y1,float z1, float u1,float v1,
                       float x2,float y2,float z2, float u2,float v2,
                       float x3,float y3,float z3, float u3,float v3,
                       float nx, float ny, float nz) {
        uint16_t base = (uint16_t)m.vertices.size();
        m.vertices.push_back({x0,y0,z0, u0,v0, nx,ny,nz});
        m.vertices.push_back({x1,y1,z1, u1,v1, nx,ny,nz});
        m.vertices.push_back({x2,y2,z2, u2,v2, nx,ny,nz});
        m.vertices.push_back({x3,y3,z3, u3,v3, nx,ny,nz});
        pushTri(base, base+1, base+2);
        pushTri(base, base+2, base+3);
    };

    // 10种独立几何 (拓扑相同所以 vert 数一致, 才能和昆虫一样按 variant 偏移).
    // 颈必须比胸细、比头细, 并且够长, 16行俯视才能看见一截脖子而不是头直接撞胸.
    struct BirdSpec {
        float bodyLen, bodyR, headR, neckLen, neckR0, neckR1, neckCurve, beakLen;
        float tailLen, tailSpread, tailFork;
        float wingLen, wingWid, rootYFrac, chestPeak;
    };
    // 与昆虫同构: 矩形面片 X=长度(翅根→尖) Y=宽度(沿身体前后). 基准长0.56 宽0.21.
    // 脖子长度相对 bodyLen. 未点名的项保持上一版.
    static const BirdSpec kBird[10] = {
        // body  R    head  neckL  nR0    nR1    curve  beak   tailL  spread fork   wingL  wingW  rootY  chest
        {0.40f,0.125f,0.052f,0.040f,0.026f,0.020f,0.00f,0.042f, 0.15f,0.14f,0.15f, 0.840f,0.252f,0.76f,0.38f}, // 雀 颈0.1 宽1.2 长1.5
        {0.28f,0.065f,0.036f,0.028f,0.016f,0.012f,0.00f,0.030f, 0.30f,0.17f,1.00f, 0.728f,0.126f,0.80f,0.30f}, // 燕 颈0.1 宽0.6 长1.3
        {0.50f,0.155f,0.068f,0.130f,0.038f,0.030f,0.00f,0.078f, 0.20f,0.22f,0.05f, 1.120f,0.420f,0.74f,0.40f}, // 鹰 宽2 长2
        {0.54f,0.112f,0.048f,0.270f,0.024f,0.018f,0.02f,0.055f, 0.14f,0.12f,0.10f, 1.008f,0.315f,0.72f,0.42f}, // 雁 颈0.5 宽1.5 长1.8
        {0.34f,0.092f,0.040f,0.408f,0.022f,0.016f,0.03f,0.070f, 0.11f,0.10f,0.08f, 0.952f,0.357f,0.78f,0.40f}, // 鹤 颈1.2 宽1.7 长1.7
        {0.42f,0.118f,0.050f,0.084f,0.026f,0.020f,0.00f,0.040f, 0.17f,0.18f,0.22f, 0.672f,0.252f,0.75f,0.36f}, // 鸽 颈0.2 宽1.2 长1.2
        {0.40f,0.125f,0.052f,0.040f,0.026f,0.020f,0.00f,0.042f, 0.15f,0.14f,0.15f, 0.840f,0.252f,0.76f,0.38f}, // 雀群
        {0.54f,0.112f,0.048f,0.270f,0.024f,0.018f,0.02f,0.055f, 0.14f,0.12f,0.10f, 1.008f,0.315f,0.72f,0.42f}, // 雁阵
        {0.36f,0.100f,0.044f,0.090f,0.022f,0.016f,0.00f,0.052f, 0.14f,0.11f,0.12f, 0.840f,0.420f,0.76f,0.36f}, // 海鸥 颈0.25 宽2 长1.5
        {0.32f,0.105f,0.038f,0.384f,0.018f,0.014f,0.09f,0.078f, 0.10f,0.09f,0.05f, 1.120f,0.168f,0.78f,0.40f}, // 火烈鸟 颈1.2 宽0.8 长2
    };
    static const char* kBirdName[10] = {
        "sparrow","swallow","eagle","goose","crane","pigeon","sparrowF","gooseV","seagull","flamingo"
    };
    const BirdSpec& p = kBird[variant];
    const float bodyLen = p.bodyLen;
    const float bodyR   = p.bodyR;
    const float headR   = p.headR;
    const float neckLen = p.neckLen;
    const float beakLen = p.beakLen;
    const float tailLen = p.tailLen;
    const float wingLen = p.wingLen;
    const float wingWid = p.wingWid;
    const int seg = 14;
    const int sides = 14;

    auto bodyRadius = [&](float t) -> float {
        // 头端接到细颈, 胸鼓起, 尾端收. 头端如果仍是 0.7*bodyR, 脖子会被胸并掉.
        float rJoin = p.neckR0 * 1.10f;
        if (t < 0.16f) {
            float k = t / 0.16f;
            return mixf(rJoin, bodyR, k * k);
        }
        float chestEnd = std::min(0.92f, p.chestPeak + 0.14f);
        if (t < chestEnd) return bodyR;
        float k = (t - chestEnd) / std::max(0.08f, 1.0f - chestEnd);
        k = std::min(1.0f, k);
        return mixf(bodyR, bodyR * 0.36f, k * k);
    };

    // === 身体纺锤: 背腹略扁 ===
    for (int j = 0; j < seg; j++) {
        float t0 = (float)j / seg, t1 = (float)(j + 1) / seg;
        float y0 = bodyLen * (1.0f - t0);
        float y1 = bodyLen * (1.0f - t1);
        float r0 = bodyRadius(t0), r1 = bodyRadius(t1);
        for (int i = 0; i < sides; i++) {
            float a0 = (float)i / sides * 6.28318f;
            float a1 = (float)(i + 1) / sides * 6.28318f;
            float ca0=cosf(a0),sa0=sinf(a0),ca1=cosf(a1),sa1=sinf(a1);
            const float flatZ = 0.78f;
            float u0 = 4.0f + (float)i / sides * 0.95f;
            float u1 = 4.0f + (float)(i + 1) / sides * 0.95f;
            addQuad(
                r0*ca0, y0, r0*sa0*flatZ, u0, t0,
                r1*ca0, y1, r1*sa0*flatZ, u0, t1,
                r1*ca1, y1, r1*sa1*flatZ, u1, t1,
                r0*ca1, y0, r0*sa1*flatZ, u1, t0,
                ca0, 0, sa0
            );
        }
    }

    // === 头颈: 8段细管 (拓扑固定) + 头球 + 喙. 颈比胸细, 头接到最后一环. ===
    {
        float neckY0 = bodyLen;
        auto neckX = [&](float f) { return p.neckCurve * sinf(f * 1.5707963f); };
        const int nNeck = 8;
        const int nSides = 10;
        for (int s = 0; s < nNeck; s++) {
            float f0 = (float)s / (float)nNeck, f1 = (float)(s + 1) / (float)nNeck;
            float rBot = mixf(p.neckR0, p.neckR1, f0);
            float rTop = mixf(p.neckR0, p.neckR1, f1);
            float yB = neckY0 + neckLen * f0;
            float yT = neckY0 + neckLen * f1;
            float xB = neckX(f0), xT = neckX(f1);
            float vB = f0 * 0.35f, vT = f1 * 0.35f;
            for (int i = 0; i < nSides; i++) {
                float a0 = (float)i / nSides * 6.28318f;
                float a1 = (float)(i + 1) / nSides * 6.28318f;
                float ca0=cosf(a0),sa0=sinf(a0),ca1=cosf(a1),sa1=sinf(a1);
                addQuad(
                    xB + rBot*ca0, yB, rBot*sa0*0.72f, 3.1f, vB,
                    xT + rTop*ca0, yT, rTop*sa0*0.72f, 3.1f, vT,
                    xT + rTop*ca1, yT, rTop*sa1*0.72f, 3.1f, vT,
                    xB + rBot*ca1, yB, rBot*sa1*0.72f, 3.1f, vB,
                    ca0, 0.35f, sa0
                );
            }
        }
        float headCX = neckX(1.0f);
        float headCY = neckY0 + neckLen;
        const int hBands = 6, hSlices = 12;
        for (int band = 0; band < hBands; band++) {
            float ph0 = -1.0f + 2.0f * band / hBands;
            float ph1 = -1.0f + 2.0f * (band + 1) / hBands;
            float y0 = headCY + headR * ph0, y1 = headCY + headR * ph1;
            float r0 = headR * sqrtf(std::max(0.0f, 1.0f - ph0*ph0));
            float r1 = headR * sqrtf(std::max(0.0f, 1.0f - ph1*ph1));
            float v0 = 0.40f + 0.5f * (band + 0.5f) / hBands;
            for (int i = 0; i < hSlices; i++) {
                float a0 = (float)i / hSlices * 6.28318f;
                float a1 = (float)(i + 1) / hSlices * 6.28318f;
                addQuad(
                    headCX + r0*cosf(a0), y0, r0*sinf(a0), 3.5f, v0,
                    headCX + r1*cosf(a0), y1, r1*sinf(a0), 3.5f, v0,
                    headCX + r1*cosf(a1), y1, r1*sinf(a1), 3.5f, v0,
                    headCX + r0*cosf(a1), y0, r0*sinf(a1), 3.5f, v0,
                    cosf(a0), ph0 * 0.5f + 0.5f, sinf(a0)
                );
            }
        }
        {
            const int bSides = 6;
            float by = headCY + headR * 0.18f;
            float br = headR * 0.32f;
            float tipY = by + beakLen;
            for (int i = 0; i < bSides; i++) {
                float a0 = (float)i / bSides * 6.28318f;
                float a1 = (float)(i + 1) / bSides * 6.28318f;
                uint16_t b0 = (uint16_t)m.vertices.size();
                m.vertices.push_back({headCX + br*cosf(a0), by, br*sinf(a0)*0.55f, 3.82f, 0.15f, 0, 0.45f, 1});
                m.vertices.push_back({headCX + br*cosf(a1), by, br*sinf(a1)*0.55f, 3.82f, 0.15f, 0, 0.45f, 1});
                m.vertices.push_back({headCX, tipY, 0.0f, 3.88f, 0.55f, 0, 0.45f, 1});
                pushTri(b0, b0 + 1, b0 + 2);
            }
        }
    }

    // === 尾羽: 5根 (拓扑固定). fork=1 外长中短=燕叉尾; fork=0 等长扇尾. ===
    {
        const int nFeather = 5;
        float tailY = bodyLen * 0.04f;
        float rootW = bodyR * 0.90f;
        for (int f = 0; f < nFeather; f++) {
            float t0 = (float)f / nFeather;
            float t1 = (float)(f + 1) / nFeather;
            float mid = (t0 + t1) * 0.5f;
            float edge = fabsf(mid - 0.5f) * 2.0f;
            float x0 = mixf(-rootW, rootW, mid);
            float spread = p.tailSpread;
            float xL = mixf(-spread, spread, t0);
            float xR = mixf(-spread, spread, t1);
            float len = tailLen * mixf(1.0f - 0.55f * p.tailFork, 1.0f, edge);
            float u0 = 2.05f + t0 * 0.90f;
            float u1 = 2.05f + t1 * 0.90f;
            float zLift = 0.004f * (float)(2 - std::abs(f - 2));
            addQuad(
                x0 - rootW * 0.10f, tailY, zLift, u0, 0.0f,
                x0 + rootW * 0.10f, tailY, zLift, u1, 0.0f,
                xR, tailY - len, zLift, u1, 1.0f,
                xL, tailY - len, zLift, u0, 1.0f,
                0, 0, 1
            );
        }
    }

    // === 翅膀: 与昆虫同构, 每侧内/外两片共面矩形, 外形交给贴图 alpha. ===
    {
        const float rootY = bodyLen * p.rootYFrac;
        const float xRoot = bodyR * 0.28f;
        const float xMid  = xRoot + wingLen * 0.50f;
        const float xTip  = xRoot + wingLen;
        const float y0 = rootY - wingWid * 0.50f;
        const float y1 = rootY + wingWid * 0.50f;
        float headY = bodyLen + neckLen + headR + beakLen;
        dbgPrint("[pmesh] bird v=%d %s rect Xlen=%.3f Ywid=%.3f body=[0,%.3f] neckL=%.3f neck/body=%.2f neckR=%.3f headY=%.3f tailY=%.3f\n",
                 variant, kBirdName[variant], wingLen, wingWid, bodyLen, neckLen, bodyLen > 1e-4f ? neckLen / bodyLen : 0, p.neckR0, headY, -tailLen);
        const float zW = 0.012f;
        for (int side = 0; side < 2; side++) {
            float dir = (side == 0) ? -1.0f : 1.0f;
            float nx = 0.0f, ny = 0.0f, nz = 1.0f;
            addQuad(
                dir * xRoot, y0, zW, 0.02f, 0.0f,
                dir * xMid,  y0, zW, 0.98f, 0.0f,
                dir * xMid,  y1, zW, 0.98f, 1.0f,
                dir * xRoot, y1, zW, 0.02f, 1.0f,
                nx, ny, nz
            );
            addQuad(
                dir * xMid, y0, zW, 1.02f, 0.0f,
                dir * xTip, y0, zW, 1.98f, 0.0f,
                dir * xTip, y1, zW, 1.98f, 1.0f,
                dir * xMid, y1, zW, 1.02f, 1.0f,
                nx, ny, nz
            );
        }
    }

    m.textureIndex = 0;

    // === 坐标系交换 (与昆虫一致): old(x,y,z) → new(x,z,-y) ===
    for (auto& v : m.vertices) {
        float oldY = v.y, oldZ = v.z;
        v.y = oldZ;
        v.z = -oldY;
        float oldNy = v.ny, oldNz = v.nz;
        v.ny = oldNz;
        v.nz = -oldNy;
    }
    {
        float xmin=1e9f,xmax=-1e9f,ymin=1e9f,ymax=-1e9f,zmin=1e9f,zmax=-1e9f;
        int wingN=0, bodyN=0, tailN=0, headN=0;
        float nY=0, nZ=0;
        for (const auto& v : m.vertices) {
            xmin=std::min(xmin,v.x); xmax=std::max(xmax,v.x);
            ymin=std::min(ymin,v.y); ymax=std::max(ymax,v.y);
            zmin=std::min(zmin,v.z); zmax=std::max(zmax,v.z);
            if (v.u < 2.0f) { wingN++; nY += v.ny; nZ += v.nz; }
            else if (v.u < 3.0f) tailN++;
            else if (v.u < 4.0f) headN++;
            else bodyN++;
        }
        float spanX = xmax - xmin, bodyZ = zmax - zmin;
        dbgPrint("[pmesh] generateBirdMesh v=%d %s: verts=%d idx=%d wing=%d tail=%d head=%d body=%d "
                 "spanX=%.3f bodyZ=%.3f heightY=%.3f wingL=%.3f wingW=%.3f "
                 "wingNavg=(y=%.3f z=%.3f)\n",
                 variant, kBirdName[variant],
                 (int)m.vertices.size(), (int)m.indices.size(),
                 wingN, tailN, headN, bodyN,
                 spanX, bodyZ, ymax - ymin,
                 wingLen, wingWid,
                 wingN ? nY / wingN : 0, wingN ? nZ / wingN : 0);

        // 俯视 ASCII: 填充三角形 (只描边会看起来像散点, 等于没看)
        const int gw = 48, gh = 16;
        char grid[16][49];
        for (int r = 0; r < gh; r++) { for (int c = 0; c < gw; c++) grid[r][c] = '.'; grid[r][gw] = 0; }
        auto plot = [&](float x, float z, char ch) {
            if (spanX < 1e-4f || bodyZ < 1e-4f) return;
            int c = (int)((x - xmin) / spanX * (gw - 1) + 0.5f);
            int r = (int)((z - zmin) / bodyZ * (gh - 1) + 0.5f);
            r = gh - 1 - r;
            if (c < 0 || c >= gw || r < 0 || r >= gh) return;
            char cur = grid[r][c];
            auto rank = [](char a){ return a=='H'?5:a=='N'?4:a=='B'?3:a=='W'?2:a=='T'?1:0; };
            if (rank(ch) >= rank(cur)) grid[r][c] = ch;
        };
        for (size_t i = 0; i + 2 < m.indices.size(); i += 3) {
            const auto& a = m.vertices[m.indices[i]];
            const auto& b = m.vertices[m.indices[i+1]];
            const auto& c = m.vertices[m.indices[i+2]];
            float u = (a.u + b.u + c.u) / 3.0f;
            char ch = (u < 2.0f) ? 'W' : (u < 3.0f) ? 'T' : (u < 3.3f) ? 'N' : (u < 4.0f) ? 'H' : 'B';
            for (int s = 0; s <= 8; s++) {
                for (int t = 0; t <= 8 - s; t++) {
                    float fs = s / 8.0f, ft = t / 8.0f, fu = 1.0f - fs - ft;
                    plot(a.x*fu + b.x*fs + c.x*ft, a.z*fu + b.z*fs + c.z*ft, ch);
                }
            }
        }
        for (int r = 0; r < gh; r++)
            dbgPrint("[pmesh] birdTop v=%d %s %s\n", variant, kBirdName[variant], grid[r]);
    }
    return m;
}

// ============================================================================
// 鱼群mesh (#1699任务二2) — 十变体(6单鱼+4鱼群皮肤)共享同一拓扑
// 生成坐标系(与鸟/昆虫同构): X=左右侧扁, Y=体长(+Y头), Z=背(+Z)/腹; 末尾统一交换
// 渲染坐标系: X=左右, Y=背(上), Z=身体纵轴(头=-Z) — 与VS heading块约定一致
// UV分区(muv.x): [0,1)尾鳍 [1,2)背鳍 [2,3)胸鳍 [4,5)身体(u=体长t, v=(1−cos a)/2背0→腹1)
// 每变体恒定 216三角 (body160+tail28+dorsal12+pectoral16), 合并后VS按 texIdx-62 偏移寻址
// ============================================================================
ParticleMesh generateFishMesh(int variant) {
    variant = std::max(0, std::min(9, variant));
    ParticleMesh m;

    auto pushTri = [&](uint16_t a, uint16_t b, uint16_t c) {
        m.indices.push_back(a); m.indices.push_back(b); m.indices.push_back(c);
    };
    auto addQuad = [&](float x0,float y0,float z0, float u0,float v0,
                       float x1,float y1,float z1, float u1,float v1,
                       float x2,float y2,float z2, float u2,float v2,
                       float x3,float y3,float z3, float u3,float v3,
                       float nx, float ny, float nz) {
        uint16_t base = (uint16_t)m.vertices.size();
        m.vertices.push_back({x0,y0,z0, u0,v0, nx,ny,nz});
        m.vertices.push_back({x1,y1,z1, u1,v1, nx,ny,nz});
        m.vertices.push_back({x2,y2,z2, u2,v2, nx,ny,nz});
        m.vertices.push_back({x3,y3,z3, u3,v3, nx,ny,nz});
        pushTri(base, base+1, base+2);
        pushTri(base, base+2, base+3);
    };

    // 物种体型参数: 体长/半高/侧扁系数/尾长/尾展/背鳍高/胸鳍长
    // (拓扑全同构, 体型差异靠比例 + VS物种morph表强化 — 鳐鱼侧扁>1成翼状)
    struct FishSpec {
        float len, hMax, flat, tailLen, tailSpread, dorsH, pecLen;
    };
    static const FishSpec kFish[10] = {
        {0.34f,0.075f,0.40f,0.12f,0.14f,0.050f,0.06f}, // 0小杂鱼
        {0.56f,0.135f,0.46f,0.20f,0.17f,0.100f,0.09f}, // 1锦鲤
        {0.62f,0.105f,0.42f,0.19f,0.15f,0.085f,0.08f}, // 2鲑鱼 流线深叉尾
        {0.78f,0.130f,0.44f,0.24f,0.13f,0.160f,0.11f}, // 3鲨鱼 大背鳍
        {0.40f,0.110f,1.30f,0.22f,0.06f,0.020f,0.16f}, // 4鳐鱼 极宽扁翼
        {0.60f,0.115f,0.38f,0.16f,0.18f,0.075f,0.10f}, // 5海豚
        {0.88f,0.185f,0.52f,0.20f,0.20f,0.050f,0.12f}, // 6鲸鱼 巨躯
        {0.32f,0.070f,0.40f,0.11f,0.13f,0.045f,0.055f},// 7小鱼群成员
        {0.38f,0.082f,0.42f,0.13f,0.15f,0.055f,0.06f}, // 8大鱼群成员
        {0.52f,0.105f,0.38f,0.15f,0.17f,0.070f,0.09f}, // 9海豚群成员
    };
    const FishSpec& p = kFish[variant];
    const int segLen = 10;   // 体长分段
    const int sidesN = 8;    // 断面周向

    auto clampF01 = [](float x) { return x < 0.f ? 0.f : (x > 1.f ? 1.f : x); };
    auto smooth01 = [](float x) { x = x < 0.f ? 0.f : (x > 1.f ? 1.f : x); return x * x * (3.f - 2.f * x); };
    auto hProfile = [&](float t) -> float {
        // 头钝(t=0略收) → 胸腹最宽(t≈0.35) → 尾柄收窄(t→1)
        float body = sinf(powf(clampF01((t - 0.02f) / 0.98f), 0.72f) * 3.14159f);
        body = std::max(body, 0.04f);
        float peduncle = mixf(1.0f, 0.36f, smooth01(clampF01((t - 0.62f) / 0.38f)));
        return p.hMax * body * peduncle;
    };
    auto widthAt = [&](float t, float h) -> float {
        return h * p.flat;
    };


    // === 身体: 椭圆断面管 (u=4+t ∈[4,5), v=(1−cos a)/2 背0→腹1) ===
    // 断面角a: a=0 → 背(+Z顶点), ±π/2 → 左右侧, π → 腹
    for (int j = 0; j < segLen; j++) {
        float t0 = (float)j / segLen, t1 = (float)(j + 1) / segLen;
        float y0 = p.len * (1.0f - t0), y1 = p.len * (1.0f - t1);   // t=0 头(+Y)
        float h0 = hProfile(t0), h1 = hProfile(t1);
        for (int i = 0; i < sidesN; i++) {
            float a0 = (float)i / sidesN * 6.28318f;
            float a1 = (float)(i + 1) / sidesN * 6.28318f;
            float ca0=cosf(a0),sa0=sinf(a0),ca1=cosf(a1),sa1=sinf(a1);
            float u0 = 4.0f + t0, u1 = 4.0f + t1;
            float vA = (1.0f - ca0) * 0.5f, vB = (1.0f - ca1) * 0.5f;
            addQuad(
                 sa0*widthAt(t0,h0), y0, ca0*h0, u0, vA,
                 sa0*widthAt(t1,h1), y1, ca0*h1, u1, vA,
                 sa1*widthAt(t1,h1), y1, ca1*h1, u1, vB,
                 sa1*widthAt(t0,h0), y0, ca1*h0, u0, vB,
                 sa0*0.85f, 0.12f, ca0
            );
        }
    }

    // === 尾鳍: 竖板扇形(背腹展开=Z向), 7辐×2段 (v根0→尖1, s横跨±tailSpread) ===
    {
        const int nSpoke = 7, nSeg = 2;
        float rootY = -p.len * 0.92f;
        for (int sI = 0; sI < nSpoke; sI++) {
            float sA = (float)sI / nSpoke, sB = (float)(sI + 1) / nSpoke;
            for (int rJ = 0; rJ < nSeg; rJ++) {
                float fA = (float)rJ / nSeg, fB = (float)(rJ + 1) / nSeg;
                float zA  = mixf(-p.tailSpread, p.tailSpread, sA) * mixf(0.30f, 1.0f, fB);
                float zB  = mixf(-p.tailSpread, p.tailSpread, sB) * mixf(0.30f, 1.0f, fB);
                float zA0 = mixf(-p.tailSpread, p.tailSpread, sA) * mixf(0.30f, 1.0f, fA);
                float zB0 = mixf(-p.tailSpread, p.tailSpread, sB) * mixf(0.30f, 1.0f, fA);
                float yA = rootY - p.tailLen * fA, yB = rootY - p.tailLen * fB;
                addQuad(
                    0, yA, zA0, sA, fA,
                    0, yA, zB0, sB, fA,
                    0, yB, zB,  sB, fB,
                    0, yB, zA,  sA, fB,
                    1, 0, 0
                );
            }
        }
    }

    // === 背鳍: 3列×2行沿背部 (基线贴+Z背脊, 向+z伸出dorsH) ===
    {
        const int nCol = 3, nRow = 2;
        float tStart = 0.30f, tEnd = 0.68f;
        for (int cI = 0; cI < nCol; cI++) {
            float tA = mixf(tStart, tEnd, (float)cI / nCol);
            float tB = mixf(tStart, tEnd, (float)(cI + 1) / nCol);
            for (int rJ = 0; rJ < nRow; rJ++) {
                float fA = (float)rJ / nRow, fB = (float)(rJ + 1) / nRow;
                // 鳍外缘弧线: 中段最高 (sin包络)
                float arcA = sinf(fB * 3.14159f) * 0.75f + 0.25f;
                float arcB = sinf(fB * 3.14159f) * 0.75f + 0.25f;
                float zBaseA = hProfile(tA) * 0.96f, zBaseB = hProfile(tB) * 0.96f;
                float zTipA = zBaseA + p.dorsH * arcA * mixf(1.0f, 0.55f, fB);
                float zTipB = zBaseB + p.dorsH * arcB * mixf(1.0f, 0.55f, fB);
                float yA = p.len * (1.0f - tA), yB = p.len * (1.0f - tB);
                addQuad(
                    0, yA, zBaseA, 1.0f + (float)cI / nCol * 0.9f, fA,
                    0, yB, zBaseB, 1.0f + (float)(cI + 1) / nCol * 0.9f, fA,
                    0, yB + p.dorsH * 0.12f, zTipB, 1.0f + (float)(cI + 1) / nCol * 0.9f, fB,
                    0, yA + p.dorsH * 0.12f, zTipA, 1.0f + (float)cI / nCol * 0.9f, fB,
                    1, 0, 0
                );
            }
        }
    }

    // === 胸鳍对: 各2×2贴体侧后方 (根在t≈0.32体侧, 向±X斜后伸展) ===
    {
        const float tPec = 0.30f;
        float yRoot = p.len * (1.0f - tPec);
        float zRoot = cosf(1.8f) * hProfile(tPec);          // 背腹中偏腹
        float xBase = sinf(1.8f) * widthAt(tPec, hProfile(tPec));
        for (int sideK = 0; sideK < 2; sideK++) {
            float sxSign = (sideK == 0) ? 1.0f : -1.0f;
            for (int qR = 0; qR < 2; qR++) {
                for (int qC = 0; qC < 2; qC++) {
                    float fa = (float)qR * 0.5f, fb = (float)(qR + 1) * 0.5f;
                    float ga = (float)qC * 0.5f, gb = (float)(qC + 1) * 0.5f;
                    auto pz = [&](float g01) { return zRoot - g01 * p.pecLen * 0.55f; };
                    auto px = [&](float g01) { return sxSign * (xBase + g01 * p.pecLen); };
                    auto py = [&](float f01) { return yRoot - f01 * p.pecLen * 0.8f; };
                    float uu = 2.0f + (float)(sideK * 2 + qC) * 0.45f;
                    addQuad(
                        px(ga), py(fa), pz(ga), uu,           fa,
                        px(gb), py(fa), pz(gb), uu + 0.45f,   fa,
                        px(gb), py(fb), pz(gb), uu + 0.45f,   fb,
                        px(ga), py(fb), pz(ga), uu,           fb,
                        sxSign, 0, -0.35f
                    );
                }
            }
        }
    }

    m.textureIndex = 0;

    // === 坐标系交换 (与昆虫/飞鸟一致): old(x,y,z) → new(x,z,-y) ===
    // 渲染系: X=左右, Y=背(上), Z=身体纵轴(头=-Z)
    for (auto& v : m.vertices) {
        float oldY = v.y, oldZ = v.z;
        v.y = oldZ;
        v.z = -oldY;
        float oldNy = v.ny, oldNz = v.nz;
        v.ny = oldNz;
        v.nz = -oldNy;
    }
    return m;
}

// ============================================================================
// Mesh Cache — 序列化/反序列化所有mesh的顶点+索引数据
// 格式: [magic(4)] [version(4)] [meshCount(4)] [hashPlaceholder(8)]
//       per mesh: [vertCount(4)] [idxCount(4)] [texIdx(4)]
//                 [vertices data] [indices data]
// v3: 移除 ini 哈希校验 (参数已硬编码)
// v4: #1679 slot5 萤火虫→飞鸟 mesh (老cache强制重建)
// v22: #1699 slot8雪雹陨十变体 + slot6雪花→鱼群十变体 (老cache强制重建)
// ============================================================================
static const uint32_t MESH_CACHE_MAGIC = 0x46434D53; // "FCMS"
static const uint32_t MESH_CACHE_VERSION = 22; // v22: #1699 雪雹陨/鱼群mesh重建

bool ParticleMeshLibrary::saveCache(const char* path) {
    FILE* fp = fopen(path, "wb");
    if (!fp) return false;
    fwrite(&MESH_CACHE_MAGIC, 4, 1, fp);
    fwrite(&MESH_CACHE_VERSION, 4, 1, fp);
    int mc = (int)meshes.size();
    fwrite(&mc, 4, 1, fp);
    // 内容哈希占位 (v3: 不再使用 ini 哈希, 保留8字节以保持格式兼容)
    uint64_t placeholderHash = 0;
    fwrite(&placeholderHash, 8, 1, fp);
    for (auto& m : meshes) {
        int vc = (int)m.vertices.size();
        int ic = (int)m.indices.size();
        fwrite(&vc, 4, 1, fp);
        fwrite(&ic, 4, 1, fp);
        fwrite(&m.textureIndex, 4, 1, fp);
        if (vc > 0) fwrite(m.vertices.data(), sizeof(MeshVertex), vc, fp);
        if (ic > 0) fwrite(m.indices.data(), sizeof(uint16_t), ic, fp);
    }
    fclose(fp);
    dbgPrint("[pmesh] Mesh cache已保存: %s (%d meshes)\n", path, mc);
    return true;
}

bool ParticleMeshLibrary::loadCache(const char* path) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return false;
    uint32_t magic=0, version=0;
    if (fread(&magic,4,1,fp)!=1 || magic!=MESH_CACHE_MAGIC) { fclose(fp); return false; }
    if (fread(&version,4,1,fp)!=1 || version!=MESH_CACHE_VERSION) { fclose(fp); return false; }
    int mc=0;
    if (fread(&mc,4,1,fp)!=1) { fclose(fp); return false; }
    // 期望17种mesh type (0-16)
    if (mc != 17) { fclose(fp); return false; }
    // v3: 内容哈希占位 (不再校验 ini 哈希)
    uint64_t placeholderHash=0;
    if (fread(&placeholderHash,8,1,fp)!=1) { fclose(fp); return false; }
    meshes.resize(mc);
    for (int i = 0; i < mc; i++) {
        int vc=0, ic=0, tx=0;
        if (fread(&vc,4,1,fp)!=1 || fread(&ic,4,1,fp)!=1 || fread(&tx,4,1,fp)!=1) { fclose(fp); return false; }
        meshes[i].textureIndex = tx;
        if (vc > 0) {
            meshes[i].vertices.resize(vc);
            if (fread(meshes[i].vertices.data(), sizeof(MeshVertex), vc, fp) != (size_t)vc) { fclose(fp); return false; }
        }
        if (ic > 0) {
            meshes[i].indices.resize(ic);
            if (fread(meshes[i].indices.data(), sizeof(uint16_t), ic, fp) != (size_t)ic) { fclose(fp); return false; }
        }
    }
    fclose(fp);
    // 计算insectVertsPerVariant
    g_insectVertsPerVariant = 0;
    if (meshes[16].vertices.size() > 0) {
        g_insectVertsPerVariant = (int)meshes[16].vertices.size() / 10;
    }
    dbgPrint("[pmesh] Mesh cache已加载: %s (%d meshes, insect verts/variant=%d)\n", path, mc, g_insectVertsPerVariant);
    return true;
}

bool ParticleMeshLibrary::init() {
    // 尝试从exe目录加载cache
    char exePath[MAX_PATH];
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
        char* slash = strrchr(exePath, '\\');
        if (slash) {
            *slash = '\0';
            std::string cachePath = std::string(exePath) + "\\particle_mesh.cache";
            if (loadCache(cachePath.c_str())) return true;
            dbgPrint("[pmesh] Mesh cache未找到或无效, 实时生成mesh...\n");
        }
    }
    return initFromScratch();
}

bool ParticleMeshLibrary::initFromScratch() {
    meshes.resize((int)ParticleType::Count);
    // 叶/瓣/纸: 实体 mesh; 天气/体积: 仅体积包围盒代理 (raymarch, 非实体)
    meshes[0]  = generateLeafMesh(24, 20, 0.45f, 1.0f);
    meshes[1]  = generatePetalMesh(24, 20, 0.55f);
    meshes[2]  = generateDandelionMesh(7);
    meshes[3]  = generatePaperMesh(0.15f);
    // Bird(5): 10种独立mesh合并 (与昆虫同构, VS按 texIdx-52 偏移)
    {
        ParticleMesh& bird = meshes[5];
        int birdVerts = 0;
        for (int v = 0; v < 10; v++) {
            ParticleMesh bm = generateBirdMesh(v);
            if (v == 0) birdVerts = (int)bm.vertices.size();
            else if ((int)bm.vertices.size() != birdVerts)
                dbgPrint("[pmesh] bird variant %d verts=%d expected=%d (MUST match)\n",
                         v, (int)bm.vertices.size(), birdVerts);
            uint16_t offset = (uint16_t)bird.vertices.size();
            for (auto& vtx : bm.vertices) bird.vertices.push_back(vtx);
            for (auto idx : bm.indices) bird.indices.push_back((uint16_t)(idx + offset));
        }
        bird.textureIndex = 0;
        dbgPrint("[pmesh] bird merged verts=%d idx=%d perVariant=%d\n",
                 (int)bird.vertices.size(), (int)bird.indices.size(), birdVerts);
    }
    ParticleMesh volBox = generateVolumeBoxMesh();
    ParticleMesh volBoxHi = generateVolumeBoxMeshSubdiv(6);
    // Snow(6)→鱼群 (#1699任务二2): 10种鱼mesh合并 (体形+鳍拓扑一致, VS按 texIdx-62 偏移)
    {
        ParticleMesh& fish = meshes[6];
        int fishTrisPer = 0;
        for (int v = 0; v < 10; v++) {
            ParticleMesh fm = generateFishMesh(v);
            if (v == 0) fishTrisPer = (int)fm.indices.size();
            else if ((int)fm.indices.size() != fishTrisPer)
                dbgPrint("[pmesh] fish variant %d tris=%d expected=%d (MUST match)\n",
                         v, (int)fm.indices.size(), fishTrisPer);
            uint16_t offset = (uint16_t)fish.vertices.size();
            for (auto& vtx : fm.vertices) fish.vertices.push_back(vtx);
            for (auto idx : fm.indices) fish.indices.push_back((uint16_t)(idx + offset));
        }
        fish.textureIndex = 0;
        dbgPrint("[pmesh] fish merged verts=%d idx=%d perVariant=%d\n",
                 (int)fish.vertices.size(), (int)fish.indices.size(), fishTrisPer);
    }
    // Rain(7): 体积盒保留占位; 雨丝+配套水花/水波走全屏 FS
    meshes[7]  = volBoxHi;
    // Hail(8)→雪雹陨 (#1699任务二1): 10变体封闭body mesh合并 (雪flake/冰雹/陨石同拓扑)
    {
        ParticleMesh& bolt = meshes[8];
        int boltTrisPer = 0;
        for (int v = 0; v < 10; v++) {
            ParticleMesh bm = generateSnowBoltBodyMesh(v, 1 + v * 7u);
            if (v == 0) boltTrisPer = (int)bm.indices.size();
            else if ((int)bm.indices.size() != boltTrisPer)
                dbgPrint("[pmesh] snowbolt variant %d tris=%d expected=%d (MUST match)\n",
                         v, (int)bm.indices.size(), boltTrisPer);
            uint16_t offset = (uint16_t)bolt.vertices.size();
            for (auto& vtx : bm.vertices) bolt.vertices.push_back(vtx);
            for (auto idx : bm.indices) bolt.indices.push_back((uint16_t)(idx + offset));
        }
        bolt.textureIndex = 0;
        dbgPrint("[pmesh] snowbolt merged verts=%d idx=%d perVariant=%d\n",
                 (int)bolt.vertices.size(), (int)bolt.indices.size(), boltTrisPer);
    }
    meshes[9]  = volBoxHi; // Lightning
    meshes[10] = volBoxHi; // Fire
    meshes[11] = volBox; // Steam/fog/cloud volume
    meshes[12] = volBox; // Smoke volume
    // Splash(14)/Ripple(15): 已删除独立体积; 全图水波走 jquery.ripples 高度场
    // Insect(16): 10种昆虫独立mesh合并为一个slot
    // 每种variant顶点数相同(统一分段), VS中按variant偏移选择
    {
        ParticleMesh& insect = meshes[16];
        g_insectVertsPerVariant = 0;
        for (int v = 0; v < 10; v++) {
            ParticleMesh im = generateInsectMesh(v);
            if (v == 0) g_insectVertsPerVariant = (int)im.vertices.size();
            // 合并顶点: 调整索引偏移
            uint16_t offset = (uint16_t)insect.vertices.size();
            for (auto& vtx : im.vertices) insect.vertices.push_back(vtx);
            for (auto idx : im.indices) insect.indices.push_back(idx + offset);
        }
        insect.textureIndex = 0;
    }
    return true;
}

bool initParticleMeshes() {
    if (g_particleMeshes) return true;
    g_particleMeshes = new ParticleMeshLibrary();
    return g_particleMeshes->init();
}

void shutdownParticleMeshes() {
    delete g_particleMeshes;
    g_particleMeshes = nullptr;
}

bool saveParticleMeshCache(const char* path) {
    if (!g_particleMeshes) return false;
    return g_particleMeshes->saveCache(path);
}

} // namespace particles
