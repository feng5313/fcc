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
// 家族造型 (#1699R3 形态分化: 风主#8090 "除颜色没本质区别" 根因整改):
//   v0-3 雪flake: billboard化(VS quad+六芒星贴图), mesh顶点不读 — 复用冰雹球占位
//   v4 常见冰雹: 深疙瘩皱缩团块 (强lump+折谷, 明确"冰块"剪影)
//   v5 玄幻冰雹: 六方双锥宝石晶簇 (真刻面: 六棱柱身+锥顶, 面平直棱锐利)
//   v6 陨铁: 弹道长椭球 + 3陨石坑凹陷 (锅形dents)
//   v7 熔岩核: 强分瓣团块 (三叶草式lobes+深沟壑)
//   v8 暗星尘: 棱角尖刺岩 (脊状高频凸起, angular)
//   v9 焰星: 烧蚀泪滴 (鼻部圆钝+尾部拉长收尖, 大气烧蚀形态)
// ============================================================================
ParticleMesh generateSnowBoltBodyMesh(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    ParticleMesh m;
    ptex::PerlinNoise3D perlin(seed + variant * 53);
    ptex::PerlinNoise3D perlin2(seed + variant * 53 + 91);
    ptex::PerlinNoise3D perlin3(seed + variant * 53 + 197);
    const int rings = 14;
    const int segs = 28;
    const float TAU = 6.2831853f;
    const float PI = 3.14159265f;
    const float radius = 0.42f;

    auto clampF01 = [](float x) { return x < 0.f ? 0.f : (x > 1.f ? 1.f : x); };
    auto smoothF = [&](float x) { x = clampF01(x); return x * x * (3.f - 2.f * x); };

    // 每变体固定拉伸轴相位 (陨石家族朝向各异, seed驱动)
    auto rollAxis = [&](float nx, float nz, float& ex, float& ez) {
        float rollA = (float)((seed + variant * 61u) % 100u) / 100.0f * PI;
        float ca = cosf(rollA), sa = sinf(rollA);
        ex = nx * ca - nz * sa;
        ez = nx * sa + nz * ca;
    };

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
            v.u = 0.02f + 0.96f * ((float)i / (float)segs);
            v.v = 0.02f + 0.96f * ((float)j / (float)rings);
            if (variant <= 3 || variant == 4) {
                // ---- v0-3 flake占位 / v4 常见冰雹: 深疙瘩皱缩团块 ----
                float n1 = perlin.noise(nx * 2.0f, ny * 2.0f, nz * 2.0f);
                float n2 = perlin2.noise(nx * 4.5f, ny * 4.5f, nz * 4.5f);
                if (variant == 4) {
                    // 深lump: 低频大起伏 + 中频折谷 (真"冰块"感, 非微拉伸球)
                    float n3 = perlin3.noise(nx * 3.1f + 23.0f, ny * 3.1f, nz * 3.1f);
                    float crease = smoothF((fabsf(n3) - 0.22f) * 7.0f);      // 谷底锐化
                    float r = radius * (0.82f + 0.24f * n1 + 0.09f * n2)
                            - crease * radius * 0.10f;
                    float sx = 1.0f + n2 * 0.05f;
                    float sy = 0.92f + n1 * 0.06f;                            // 纵向压扁
                    float sz = 1.0f - n1 * 0.04f;
                    v.x = r * nx * sx; v.y = r * ny * sy; v.z = r * nz * sz;
                } else {
                    // flake占位球 (VS billboard不读mesh顶点)
                    float r = radius * (0.88f + 0.10f * n1 + 0.05f * n2);
                    v.x = r * nx; v.y = r * ny * 0.94f; v.z = r * nz;
                }
            } else if (variant == 5) {
                // ---- v5 玄幻冰雹: 六方双锥宝石晶簇 (真刻面) ----
                // 截面: 正六边形 (r = apothem/cos(fold60θ) → 面平直);
                // 纵向: 中段棱柱 + 两端锥形收尖 (双锥p 分段线性, 棱锐利);
                float PI3 = PI / 3.0f;
                float a6 = theta;
                a6 = fmodf(a6, TAU); if (a6 < 0) a6 += TAU;
                a6 = fmodf(a6, PI3);
                if (a6 > PI3 * 0.5f) a6 = PI3 - a6;
                float apothem = radius * 0.78f;
                float hexR = apothem / cosf(a6);                              // fold∈[0,π/6]
                // 双锥纵向轮廓: |sinφ|<0.38 线性收尖 (保留微小晶尖刻面)
                float vert = clampF01(fabsf(sp) / 0.38f);
                vert = vert * vert * (3.0f - 2.0f * vert) * 0.35f + vert * 0.65f;
                float facetN = perlin.noise(nx * 8.0f, ny * 8.0f, nz * 8.0f);
                float r = hexR * (0.06f + 0.94f * vert) * (1.0f + facetN * 0.015f);
                v.x = r * ct;
                v.y = radius * 1.28f * cp * (0.62f + 0.38f * vert);           // c轴拉长晶柱
                v.z = r * st;
            } else {
                // ---- 陨石家族 v6-9: 四种本质不同轮廓 (同拓扑参数化) ----
                float n1 = perlin.noise(nx * 2.3f, ny * 2.3f, nz * 2.3f);
                float n2 = perlin2.noise(nx * 5.0f, ny * 5.0f, nz * 5.0f);
                float ridge = fabsf(perlin3.noise(nx * 3.0f + 17.0f, ny * 3.0f, nz * 3.0f));
                float groove = smoothF((ridge - 0.28f) * 9.0f);               // 锐利熔流沟
                float ex, ez;
                rollAxis(nx, nz, ex, ez);
                float r;
                if (variant == 6) {
                    // 陨铁: 弹道长椭球 + 锅形陨石坑×3 (固定方向dents)
                    r = radius * (0.86f + 0.10f * n1 + 0.05f * n2);
                    float dent = 0.0f;
                    for (int d = 0; d < 3; d++) {
                        float fd = (float)d;
                        float dnx = sinf(1.1f + fd * 2.09f) * cosf(fd * 1.7f + 0.5f);
                        float dny = cosf(1.1f + fd * 2.09f);
                        float dnz = sinf(1.1f + fd * 2.09f) * sinf(fd * 1.7f + 0.5f);
                        float dd = (nx - dnx) * (nx - dnx) + (ny - dny) * (ny - dny)
                                 + (nz - dnz) * (nz - dnz);
                        dent += expf(-dd * 22.0f);
                    }
                    r -= radius * 0.22f * clampF01(dent);                     // 坑=径向凹陷
                } else if (variant == 7) {
                    // 熔岩核: 强分瓣三叶团块 — 低频lump极化 + 深沟
                    float lobe = perlin.noise(nx * 1.35f + 41.0f, ny * 1.35f, nz * 1.35f);
                    float lobed = smoothF((lobe + 0.25f) * 2.2f);             // 0..1 分瓣场
                    r = radius * (0.66f + 0.34f * lobed) + radius * 0.08f * n2;
                    r -= groove * radius * 0.16f;
                } else if (variant == 8) {
                    // 暗星尘: 棱角尖刺岩 — 脊状高频凸起 (1-|n| ridged)
                    float spikes = 1.0f - fabsf(perlin.noise(nx * 4.2f + 7.0f, ny * 4.2f, nz * 4.2f)) * 2.0f;
                    float spikes2 = 1.0f - fabsf(perlin2.noise(nx * 6.5f, ny * 6.5f, nz * 6.5f)) * 2.0f;
                    r = radius * (0.74f + 0.10f * n1)
                      + radius * 0.20f * powf(clampF01(spikes), 2.0f)
                      + radius * 0.10f * powf(clampF01(spikes2), 3.0f);
                } else {
                    // 焰星: 烧蚀泪滴 — 鼻部(+ny)圆钝, 尾部(-ny)拉长收尖
                    // 径向随-ny收窄 + 尾向位移堆料 → 经典流星体形态
                    float tailK = clampF01(-ny);                              // 0头→1尾
                    r = radius * (0.80f + 0.10f * n1 + 0.05f * n2)
                      * (1.0f - 0.42f * tailK * tailK);
                    float ax, az;
                    rollAxis(nx, nz, ax, az);
                    v.x = r * ax * (1.0f + 0.28f * tailK);
                    v.y = (radius * (0.92f * ny + 0.55f * tailK * tailK)) - radius * 0.18f * tailK;
                    v.z = r * az * (1.0f - 0.10f * tailK);
                    v.u = 0.02f + 0.96f * ((float)i / (float)segs);
                    v.v = 0.02f + 0.96f * ((float)j / (float)rings);
                    grid.push_back(v);
                    continue;
                }
                v.x = r * ex * 1.20f;
                v.y = r * ny * 0.92f;
                v.z = r * ez * 0.98f;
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
// 鱼群mesh (#1699任务二2) — 十变体(6单鱼+4鱼群皮肤)共享同一拓扑 (#1699R3真鱼形重做)
// 生成坐标系: X=左右, Y=体长(+Y头), Z=背(+Z); 末尾交换(x,y,z)→(x,z,-y) → 头=-Z
// 统一拓扑(全变体恒定 258顶点/380三角, 合并后VS按 texIdx-62 偏移寻址):
//   body 13环×10边(两极点封口!旧版开放管=狗屎头形根因) 240tri
//   + 尾鳍双叶 4辐×3段×2(叉尾/鲸平尾/鲨歪尾/鳐鞭尾 同拓扑参数化) 48tri
//   + 背鳍 4列×3行 24tri + 第二背鳍/脂鳍 2×2 8tri + 臀鳍 2×2 8tri
//   + 胸鳍 3×3×2 36tri + 腹鳍 2×2×2 16tri
// 形态分化: 吻突(海豚)/平截箱头(鲸)/尖吻(鲨)/隆腹(锦鲤)/圆盘体(鳐超扁+方截面);
//           尾型3模: 竖叉尾/水平尾鲸海豚(基因学正确:鲸豚类竖直运动)/鞭尾鳐;
//           背鳍: 鲨高三角后掠/海豚镰刀前弯/锦鲤低长; 胸鳍: 鳐巨翼/锦鲤飘带
// UV分区: [0,1)尾鳍(上半0-0.5下半0.5-1) [1,2)背鳍 [2,3)胸鳍 [3,4)腹鳍+二背+臀 [4,5)身体
// ============================================================================
ParticleMesh generateFishMesh(int variant) {
    variant = std::max(0, std::min(9, variant));
    ParticleMesh m;
    const float PI = 3.14159265f;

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

    auto clampF01 = [](float x) { return x < 0.f ? 0.f : (x > 1.f ? 1.f : x); };
    auto smooth01 = [](float x) { x = x < 0.f ? 0.f : (x > 1.f ? 1.f : x); return x * x * (3.f - 2.f * x); };

    // ── 物种形态参数表 (#1709 v26 真鱼形2.0) ──
    // vision判决(风主#8090): v25鲨鱼"压扁土豆身+纸板直鳍+板片拼接叉尾"
    // → 非对称鱼雷躯干(峰位tPeak/头部饱满度headK可控)+圆筒度flat提升+
    //   镰刀弯鳍+歪形尾(上叶长下短)+眼球凸起网格+全变体等顶点数(修v25切片串扰)
    struct FishSpec2 {
        float len, hMax, flat;          // 体长/半高/侧扁宽系数(半宽=hMax*flat)
        float tPeak, headK;             // 剖面峰位/头部饱满指数(低=钝头, 高=尖头)
        float headBlunt, beak, hump;    // 钝头(鲸箱头)/吻凹(海豚额隆)/隆腹(锦鲤)
        float flatBody;                 // 体盘化(鳐: z压扁+截面方化+宽化)
        int   tailMode;                 // 0竖叉尾 1水平尾(鲸豚) 2鞭尾(鳐)
        float tailLen, upLen, loLen;    // 尾长/上叶/下叶比(鲨歪尾up>>lo)
        float sweepU, forkD;            // 上叶后掠角增益/叉深(0平扇~0.75深叉)
        float dH, dPos, dLen, dSwp;     // 背鳍高(×hMax)/位置t/弦长t/后掠
        float d2H, d2Pos, aH, aPos;     // 二背/脂鳍高+位, 臀鳍高+位 (矮鳍零面积退化)
        float pecLen, pecSweep, pecDrop, pelLen; // 胸鳍长(×len)/后掠/下垂, 腹鳍
        float eyeT, eyeR;               // 眼位置t/眼半径(×len) — 网格凸起眼球
    };
    static const FishSpec2 kFish2[10] = {
        {0.34f,0.071f,0.55f,0.33f,0.78f,0.00f,0.00f,0.00f,0.0f, 0, 0.30f,0.85f,0.78f,0.45f,0.45f, 0.62f,0.30f,0.17f,0.24f, 0.20f,0.82f,0.28f,0.74f, 0.20f,0.62f,0.35f,0.03f, 0.105f,0.020f},//0小杂鱼 白条 (#R9n58k: 背鳍dPos0.36→0.30前移(渲染图实锤背鳍在体55%, 真白条背鳍起点体40%))
        {0.55f,0.140f,0.54f,0.34f,0.55f,0.58f,0.00f,0.06f,0.0f, 0, 0.38f,0.78f,0.96f,0.45f,0.22f, 0.55f,0.36f,0.19f,0.20f, 0.10f,0.80f,0.24f,0.72f, 0.17f,0.48f,0.68f,0.14f, 0.140f,0.026f},//1锦鲤 圆尾+飘带胸鳍 (#R9n59d: eyeT0.115→0.14+eyeR0.036→0.026(仰视帧实锤眼球突出头端成方黑块 — 眼应嵌头中部深埋)) (#R9n59: 背鳍dH0.55)
        {0.80f,0.115f,0.58f,0.33f,0.62f,0.62f,0.02f,0.15f,0.0f, 0, 0.36f,0.90f,0.72f,0.42f,0.42f, 0.62f,0.40f,0.18f,0.30f, 0.05f,0.84f,0.32f,0.72f, 0.16f,0.55f,0.35f,0.12f, 0.085f,0.022f},//2鲑鱼 大西洋鲑 (#R9n59d: eyeT0.105→0.085(特写实锤吻端到眼距离25%头长, 真鲑眼距吻端≈头1/3)) (#R9n58m: headK0.62头部饱满)
        {0.90f,0.155f,0.95f,0.62f,0.70f,0.62f,0.00f,0.00f,0.0f, 0, 0.50f,0.80f,0.58f,0.30f,0.55f, 1.40f,0.48f,0.15f,0.24f, 0.12f,0.80f,0.30f,0.70f, 0.28f,0.42f,0.12f,0.08f, 0.085f,0.016f},//3鲨鱼 大白鲨 (#8214: 背鳍dPos0.33→0.48身体居中(风主#8214: 背鳍在身体居中位置, 不是靠近头部/尾部)) (#R9n59f: upLen0.80宽新月尾)
        {0.40f,0.130f,3.20f,0.40f,0.70f,0.45f,0.00f,0.00f,1.0f, 2, 2.20f,1.00f,1.00f,0.10f,0.10f, 0.06f,0.48f,0.20f,0.20f, 0.00f,0.85f,0.00f,0.75f, 0.00f,0.35f,0.15f,0.00f, 0.10f,0.016f},//4鳐鱼 盘体+鞭尾+背面眼 (#R9n50c: tailLen2.20鞭尾加长(标准图实锤鞭尾≈1.5倍盘长, 旧1.3太短))
        {0.62f,0.055f,0.85f,0.30f,0.80f,0.52f,0.90f,0.00f,0.0f, 1, 0.30f,0.90f,0.80f,0.30f,0.35f, 1.05f,0.50f,0.17f,0.25f, 0.00f,0.85f,0.06f,0.74f, 0.08f,0.55f,0.55f,0.03f, 0.180f,0.009f},//5海豚 (#R9n60q: pelLen0.16→0.08(腹鳍黑刺退化 — 渲染实锤腹中黑刺))
        {0.94f,0.185f,0.80f,0.30f,0.75f,0.55f,0.00f,0.00f,0.0f, 1, 0.30f,0.75f,0.65f,0.30f,0.32f, 0.32f,0.68f,0.14f,0.26f, 0.00f,0.85f,0.08f,0.74f, 0.30f,0.52f,0.38f,0.06f, 0.13f,0.012f},//6鲸鱼 座头鲸 (#R9n60w: headBlunt0.85→0.55(渲染实锤平头圆柱 — 0.85箱头平台mix0.82把头压平, 那是蓝鲸特征; 座头鲸=圆头曲线额隆圆顶, else分支圆头+dome0.065全量圆拱)) (#R9n60o: 背鳍dH0.32)
        {0.30f,0.063f,0.55f,0.33f,0.78f,0.00f,0.00f,0.00f,0.0f, 0, 0.28f,0.85f,0.78f,0.45f,0.55f, 0.58f,0.30f,0.16f,0.24f, 0.20f,0.82f,0.28f,0.74f, 0.26f,0.62f,0.35f,0.12f, 0.105f,0.016f},//7小鱼群 (#R9n58: tailLen0.28同步短粗化+背鳍前移0.30)
        {0.36f,0.072f,0.55f,0.33f,0.80f,0.00f,0.00f,0.00f,0.0f, 0, 0.30f,0.82f,0.80f,0.45f,0.58f, 0.52f,0.30f,0.16f,0.24f, 0.20f,0.82f,0.28f,0.74f, 0.28f,0.62f,0.35f,0.12f, 0.105f,0.016f},//8大鱼群 沙丁 (#R9n58: tailLen0.30同步短粗化+叶比纠正+背鳍前移0.30)
        {0.52f,0.062f,0.68f,0.30f,0.80f,0.52f,0.50f,0.00f,0.0f, 1, 0.27f,1.00f,0.62f,0.30f,0.35f, 0.95f,0.50f,0.17f,0.55f, 0.00f,0.85f,0.18f,0.74f, 0.17f,0.45f,0.75f,0.05f, 0.115f,0.018f},//9海豚群 (#R9n58b: pelLen同步退化)
    };
    const FishSpec2& p = kFish2[variant];

    // ── 贝塞尔骨架: 背缘/腹缘/半宽 Catmull-Rom 样条 (风主#8181方案) ──
    // 真实物种照片轮廓重建: 背缘+腹缘双曲线定义体形, 中轴=(背+腹)/2 自然成形,
    // 椭圆剖面沿中轴扫掠 (半厚×cosφ, 半宽×sinφ)。均匀 6 控制点 (t=0,0.2..1.0)。
    static const float skBack[10][18] = {
        {0.013f,0.024f,0.031f,0.038f,0.045f,0.048f,0.051f,0.055f,0.059f,0.056f,0.052f,0.048f,0.044f,0.032f,0.019f,0.014f,0.011f,0.009f},
        {0.050f,0.080f,0.096f,0.104f,0.108f,0.110f,0.112f,0.112f,0.110f,0.104f,0.096f,0.085f,0.074f,0.056f,0.038f,0.028f,0.020f,0.016f},//1锦鲤 (#R9n59f: 头短圆钝终修 — 完整帧实锤: 头段爬升慢=长楔+头端大截面=垂直切面; 真锦鲤头占22-25%且吻端小截面圆钝: i0=0.050(45%峰小截面)+i1-i3快速0.080/0.096/0.104(t0.18已达93%峰=头短)+峰前移t0.41(0.112)+体高峰饱满蛋形)
        // #R9n55b: 鲑骨架峰加高0.095→0.110(体高14%偏瘦, 标准图salmon.jpg H/L28%)
        {0.032f,0.042f,0.052f,0.062f,0.070f,0.078f,0.086f,0.096f,0.105f,0.100f,0.093f,0.084f,0.072f,0.056f,0.040f,0.030f,0.024f,0.021f},//2鲑 (#R9n58: 蝌蚪形根治 — 旧头段0.026-0.050低斜坡+体47%突变隆峰=蝌蚪头(渲染图实锤), 重排渐进纺锤流线)
        {0.045f,0.066f,0.082f,0.094f,0.101f,0.108f,0.112f,0.115f,0.110f,0.102f,0.092f,0.080f,0.078f,0.058f,0.036f,0.024f,0.021f,0.023f},//3鲨 (#R9n58m: 头段0.034→0.045吻粗壮化(严格评测81%: 吻端细尖-2, 真大白鲨粗圆锥吻))
        {0.030f,0.042f,0.054f,0.064f,0.072f,0.077f,0.080f,0.078f,0.072f,0.062f,0.052f,0.042f,0.034f,0.028f,0.024f,0.022f,0.020f,0.018f},
        {0.020f,0.052f,0.064f,0.056f,0.066f,0.072f,0.077f,0.080f,0.080f,0.076f,0.068f,0.058f,0.046f,0.034f,0.024f,0.017f,0.012f,0.008f},//5海豚 (#R9n60s 额隆造型(风主#8214"海豚的额头呢"): 吻端0.020细→额隆前坡0.052→额隆顶0.064(80%峰圆鼓)→颈凹0.056→回升体峰0.080 — 真宽吻海豚头侧影三段式: 细喙+圆额隆+颈凹; 旧三段式失败因幅度仅0.052-0.056差8%被CR抹平, 新幅度14%+真实视觉闭环验证)
        // #R9n46: 鲸头段饱满化 — 旧头段0.028起步太细(size18特写实锤吻端尖钩斜坡,
        // 真蓝鲸吻宽平钝+头部占体1/4饱满), 头段×1.6箱头平滑
        // #R9n46b: i4-i5微降0.120→0.118被CR放大=背缘中央凹坑(渲染图实锤V形坑), 平台化
        // #R9n46c: 峰区压平(蓝鲸背缘近直线缓弧无驼峰)+尾段缓降(旧0.130→0.028急降=尾柄塌陷斜坡)
        {0.075f,0.088f,0.096f,0.100f,0.102f,0.104f,0.106f,0.106f,0.106f,0.098f,0.088f,0.078f,0.068f,0.056f,0.044f,0.034f,0.026f,0.018f},//6鲸 (#R9n60t 真实图重设: 头部高起步平背线0.075(55%峰吻端)/0.088/0.096/0.100 — 渲染实锤细流线尖吻=蓝鲸头, 座头鲸头占体1/3吻端宽平圆钝背线近平; 吻端圆角由极点收口+dome0.033承担)
        {0.020f,0.029f,0.037f,0.043f,0.047f,0.049f,0.050f,0.051f,0.052f,0.049f,0.046f,0.043f,0.039f,0.028f,0.017f,0.013f,0.010f,0.008f},//0白条 (#R9n58k: 头背线弧化0.013-0.035→0.020-0.043(渲染图实锤吻端箭头斜切=背缘头端长直线, 真白条头背圆弧过渡尖吻))
        {0.013f,0.023f,0.032f,0.039f,0.046f,0.050f,0.053f,0.057f,0.060f,0.057f,0.053f,0.049f,0.045f,0.033f,0.020f,0.015f,0.011f,0.009f},
        {0.020f,0.035f,0.049f,0.055f,0.061f,0.063f,0.065f,0.066f,0.067f,0.064f,0.060f,0.054f,0.048f,0.037f,0.026f,0.018f,0.012f,0.008f},
    }; // #R9n34: 18点控制(风主: 控制点x3! 6/9点CR无法表达真鲨复杂轮廓) u=0,1/17..1
    static const float skBelly[10][18] = {
        {-0.011f,-0.012f,-0.014f,-0.017f,-0.020f,-0.024f,-0.028f,-0.031f,-0.033f,-0.033f,-0.032f,-0.030f,-0.027f,-0.021f,-0.013f,-0.009f,-0.006f,-0.004f},//0白条 (#R9n58j: 腹线调直-0.037/-0.038→-0.033(渲染图实锤腹鼓, 白条体侧扁腹线直))
        {-0.020f,-0.032f,-0.042f,-0.048f,-0.052f,-0.056f,-0.058f,-0.062f,-0.066f,-0.062f,-0.058f,-0.054f,-0.050f,-0.037f,-0.024f,-0.017f,-0.012f,-0.009f},//1锦鲤 (#R9n59f: 头段腹线圆弧-0.024/-0.034/-0.042→-0.020/-0.032/-0.042头腹圆钝) (#R9n59e: 腹缘同步圆胖-0.066峰)
        {-0.024f,-0.030f,-0.036f,-0.042f,-0.047f,-0.051f,-0.055f,-0.058f,-0.060f,-0.058f,-0.056f,-0.052f,-0.047f,-0.036f,-0.024f,-0.017f,-0.012f,-0.009f},//2鲑 (#R9n58: 腹缘同步圆滑纺锤)
        {-0.022f,-0.032f,-0.040f,-0.046f,-0.050f,-0.052f,-0.054f,-0.054f,-0.052f,-0.048f,-0.043f,-0.037f,-0.030f,-0.022f,-0.014f,-0.009f,-0.006f,-0.005f},//3鲨 (#R9n58: 腹缘饱满同步(大白鲨圆胖腹, 头端腹-0.012→-0.022))
        {-0.030f,-0.036f,-0.042f,-0.049f,-0.056f,-0.059f,-0.062f,-0.064f,-0.065f,-0.062f,-0.058f,-0.052f,-0.045f,-0.035f,-0.025f,-0.016f,-0.010f,-0.005f},
        {-0.013f,-0.018f,-0.023f,-0.028f,-0.032f,-0.035f,-0.038f,-0.039f,-0.039f,-0.038f,-0.036f,-0.033f,-0.030f,-0.024f,-0.017f,-0.012f,-0.009f,-0.006f},//5海豚 (#R9n60k: 尾段腹缘渐细加强i13-17=-0.024~-0.006(配skBack尾尖0.008=真尾柄细)) (#R9n59: 头端腹缘上收下颌内收)
        {-0.015f,-0.020f,-0.027f,-0.034f,-0.039f,-0.045f,-0.050f,-0.056f,-0.060f,-0.055f,-0.049f,-0.042f,-0.035f,-0.027f,-0.020f,-0.014f,-0.010f,-0.007f},//6鲸 (#R9n60u: 头段下颌弧线-0.017/-0.020/-0.025平直→-0.020/-0.027/-0.034渐进下弯(渲染实锤头端下缘直线切边, 真座头鲸下颌=圆弧线)) (#R9n59b: 腹缘回收-0.066峰纺锤)
        {-0.010f,-0.011f,-0.012f,-0.015f,-0.018f,-0.023f,-0.028f,-0.031f,-0.033f,-0.033f,-0.033f,-0.030f,-0.026f,-0.019f,-0.012f,-0.009f,-0.006f,-0.005f},
        {-0.011f,-0.012f,-0.014f,-0.018f,-0.021f,-0.026f,-0.031f,-0.038f,-0.045f,-0.043f,-0.041f,-0.035f,-0.028f,-0.020f,-0.013f,-0.010f,-0.008f,-0.005f},
        {-0.015f,-0.018f,-0.021f,-0.025f,-0.028f,-0.031f,-0.034f,-0.036f,-0.038f,-0.036f,-0.034f,-0.030f,-0.026f,-0.019f,-0.012f,-0.009f,-0.007f,-0.005f},
    };
    static const float skWidth[10][18] = {
        {0.008f,0.024f,0.038f,0.047f,0.054f,0.051f,0.047f,0.036f,0.025f,0.020f,0.016f,0.013f,0.009f,0.008f,0.008f,0.008f,0.009f,0.009f},
        {0.008f,0.026f,0.042f,0.052f,0.060f,0.055f,0.050f,0.038f,0.027f,0.022f,0.018f,0.014f,0.010f,0.009f,0.008f,0.008f,0.009f,0.010f},
        {0.007f,0.023f,0.036f,0.044f,0.050f,0.047f,0.043f,0.033f,0.023f,0.018f,0.014f,0.010f,0.007f,0.006f,0.006f,0.006f,0.007f,0.007f},
        // #R9n49: 大白鲨宽扁头 — 旧头段0.015-0.070锥形(渲染图实锤头锥), 真大白鲨
        // 头宽=体中段85-90%且背扁, 头段加宽
        {0.030f,0.062f,0.072f,0.078f,0.075f,0.078f,0.072f,0.070f,0.070f,0.068f,0.064f,0.058f,0.048f,0.032f,0.020f,0.012f,0.008f,0.007f},
        // #R9n50: 风主标准图(ray.jpg)重塑 — 鸢魟形风筝盘: 前缘直线斜收+翼尖u0.47
        // 尖锐+后缘深凹快收+吻突(标准图实锤: 非蓝斑魟卵形! 深褐无斑风筝形);
        // 旧R9n45系列按蓝斑魟卵形重塑已被标准图推翻
        // #R9n56: 后缘深凹加深 — 鸢魟后缘深凹弧强化(85-90→92+冲刺, 尾根收细)
        {0.030f,0.120f,0.220f,0.320f,0.410f,0.480f,0.530f,0.560f,0.580f,0.550f,0.460f,0.350f,0.250f,0.170f,0.110f,0.075f,0.055f,0.045f},
        {0.008f,0.026f,0.040f,0.052f,0.062f,0.059f,0.055f,0.042f,0.030f,0.024f,0.019f,0.014f,0.010f,0.008f,0.008f,0.008f,0.009f,0.010f},
        {0.010f,0.036f,0.060f,0.078f,0.098f,0.095f,0.088f,0.078f,0.062f,0.048f,0.038f,0.028f,0.020f,0.014f,0.011f,0.009f,0.009f,0.010f},
        // #R9n60o: 6鲸行(上行)体宽中后段塌陷修复 — 旧0.092/0.085/0.064/0.042(i5-i8
        // 体宽崩半)=背脊"屋脊棱线"+侧斜面(渲染图实锤), 真鲸体中后宽≈体前85%
        // →0.095/0.088/0.078/0.062圆纺锤
        {0.007f,0.022f,0.034f,0.043f,0.049f,0.046f,0.042f,0.032f,0.022f,0.018f,0.014f,0.011f,0.008f,0.007f,0.007f,0.007f,0.008f,0.008f},
        {0.008f,0.025f,0.040f,0.050f,0.057f,0.053f,0.049f,0.038f,0.026f,0.021f,0.017f,0.013f,0.009f,0.008f,0.008f,0.008f,0.009f,0.009f},
        {0.008f,0.026f,0.041f,0.051f,0.059f,0.056f,0.052f,0.040f,0.028f,0.022f,0.017f,0.013f,0.009f,0.008f,0.008f,0.008f,0.009f,0.009f},
    };
    // 均匀 18 点 Catmull-Rom 求值 (u∈[0,1], 端点复制) — #R9n34 适配18点控制
    auto crEval = [](const float* z, float u) -> float {
        if (u < 0.0f) u = 0.0f; if (u > 1.0f) u = 1.0f;
        float s = u * 17.0f;
        int i = (int)s; if (i > 16) i = 16;
        float f = s - (float)i;
        const float& p0 = z[i > 0 ? i - 1 : 0];
        const float& p1 = z[i];
        const float& p2 = z[i + 1];
        const float& p3 = z[i < 16 ? i + 2 : 17];
        return 0.5f * ((2.0f*p1) + (-p0+p2)*f + (2.0f*p0-5.0f*p1+4.0f*p2-p3)*f*f + (-p0+3.0f*p1-3.0f*p2+p3)*f*f*f);
    };
    // 骨架求值封装: 背缘/腹缘/半宽 (len 比例)
    auto skBackZ  = [&](float t) { return crEval(skBack[variant], t); };
    auto skBellyZ = [&](float t) { return crEval(skBelly[variant], t); };
    auto skHalfW  = [&](float t) { return crEval(skWidth[variant], t) * 0.5f; };

    // ── 体形剖面: 非对称鱼雷 (#1709 v26) ──
    // 旧sin^0.72对称钟形=压扁土豆; 新: 头部饱满快升(rise^headK) + 峰后长锥缓降
    // (fall=1-v^1.45)^0.62 → 真鱼轮廓: 钝圆头/峰在tPeak/尾柄细
    auto hProf = [&](float t) -> float {
        float u = clampF01(t / p.tPeak);
        float rise = powf(sinf(u * 1.5708f), p.headK);
        float v = clampF01((t - p.tPeak) / (0.96f - p.tPeak));
        // #1699R9k15: fall v指数1.45→1.20 — v=0.3(体60%处)高度85%→76%,
        // 收敛"腹中段下坠"大肚腩(海豚亲见); 线性外层(1.0)保持
        float fall = powf(std::max(0.0f, 1.0f - powf(v, 1.20f)), 1.0f);
        float h = rise * fall;
        // 鲸箱头/海豚额隆 (#1699R9f3 分物种曲线): headBlunt>0.6(鲸)=0.88平台
        // 箱头(蓝鲸吻端宽平, 俯视方头=特征✓); ≤0.6(海豚)=额隆渐降弧 —
        // target从头端0.60到吻根0.88连续弧(旧统一平台=海豚方头+颈圈切面,
        // 侧视"香肠头"根因, dbg26俯视方头实锤)
        if (t < 0.34f && p.headBlunt > 0.01f){
            float hb = smooth01(clampF01((0.34f - t) / 0.34f));
            // #1699R9i4: 头端fade — headBlunt混合若填到t=0会把rise曲线压平成
            // 垂直悬崖切面(鲸箱头切面实测); 混合系数在头端8%内线性归零,
            // 让rise曲线自然收口成圆弧吻端
            float headEndFade = smooth01(clampF01(t / 0.14f));
            if (p.headBlunt > 0.6f)
                h = mixf(h, 0.82f, 0.72f * p.headBlunt * hb * headEndFade);
            else
                // #R9f7: 0.92→0.62 — 旧强混合把头部原始弧线压平成"平顶+棱线"
                // #R9n58o: else分支补headEndFade — 渲染图实锤锦鲤吻端折角切面
                // (else分支无fade=端点全量混合突变棱线), 补fade=圆弧自然收口
                h = mixf(h, mixf(0.88f, 0.66f, hb), 0.62f * p.headBlunt * hb * headEndFade);
        }
        // #1699R9k16(风主亲见"鸟喙"): 喙收缩归零 — 0.20×0.08len仍呈"尖细下弯
        // 鸟喙"(rise曲线前端+喙收缩叠加成针状); 宽吻海豚吻短平, 额隆弧+吻沟
        // 凹槽(下方高斯)已足够表意 → 喙收缩禁用, 头部=圆额隆平滑过渡
        // (如需恢复: 0.20深度×0.08len段bk收缩)
        if (false && p.beak > 0.5f && t < 0.08f){
            float bk = 1.0f - smooth01(clampF01(t / 0.08f));
            h *= 1.0f - 0.20f * bk;
        }
        // 海豚吻沟凹槽 (额隆后缝 t≈0.075)
        if (p.beak > 0.01f) {
            float dN = (t - 0.075f) / 0.05f;
            h *= 1.0f - 0.50f * p.beak * expf(-dN * dN);
        }
        float humpT = 1.0f;
        if (p.hump > 0.01f) {
            float dH2 = (t - 0.40f) / 0.24f;
            humpT = 1.0f + 0.30f * p.hump * expf(-dH2 * dH2);
        }
        float pedA = (p.tailMode == 1) ? 0.40f : 0.16f;
        // #1699R9i4: pedB 0.30→0.10 — 渐降终点仍0.30=尾端恒高平头(管口残留);
        // 0.10×hMax≈2px细尖(真海豚尾柄末梢2-3%len高)
        float pedB = (p.tailMode == 1) ? 0.10f : 0.06f;
        float pedFloor = (t > 0.7f) ? mixf(pedA, pedB, smooth01(clampF01((t - 0.7f) / 0.3f))) : 0.0f;
        return std::max(h, pedFloor) * p.hMax * humpT;
    };
    auto wProf = [&](float t) -> float {
        // 鳐鱼盘形: 前缘突圆+后缘内收菱形盘, 翼尖在中后段t≈0.55, 翼展≈2.4倍体长
        if (p.flatBody > 0.01f) {
            float u = clampF01((t - 0.02f) / 0.96f);
            // #1699R9n31: 后掠回调+刀锋全收 — v102正俯视实锤构图本是正确十字,
            // "45°斜翼"观感=翼尖u0.74+后缘55%强收=过度后掠(真蓝斑魟后掠仅25°);
            // 峰回0.65/内收0.35/幂0.9=轻微后掠圆翼; 刀锋阈值0.55→0.85(disc>0.55
            // 区域全厚=前缘V折剪影条纹仍在)
            float discF = powf(sinf(clampF01(u * 1.55f) * 1.5708f), 0.9f);
            float discB = 1.0f - 0.35f * smooth01(clampF01((u - 0.65f) / 0.35f));
            float disc = discF * mixf(1.0f, discB, smooth01(clampF01((u - 0.60f) / 0.10f)));
            disc = (std::max)(disc, 0.28f * smooth01(u / 0.12f));
            float sweep = 1.0f - 0.10f * smooth01(clampF01((u - 0.55f) / 0.45f));
            // #1699R9k7: 盘体重构 — 旧 hProf(t)×flat×(0.55+0.85disc): rise^0.7
            // 端点高度0.33不收尖=盘体"圆角矩形"(DEBUG实锤非菱形); 新 disc 菱形
            // 主导+微量体腔宽(头胸部圆腔), 盘端收尖成真翼形
            // #1699R9n10: 体腔厚0.15→0.30 — v79渲染图实锤盘体太薄两面透色
            // (远翼背面蓝紫+近翼腹面白同帧可见=分色怪异), 加厚后俯视以背面为主
            return p.hMax * p.flat * disc * sweep + hProf(t) * p.flat * 0.06f; // #R9n14: 0.30→0.06 体腔隆起窄条环间台阶=盘前缘梳齿锯齿根源(0.96宽vs盘宽仅SN16边1-2边)
        }
        // 宽度峰略后于高度峰 (鱼最宽处在胸鳍后方) → 头部圆润不呈楔形
        // #8202: 头端宽度收口 — 旧tw=mixf(t,tPeak,0.18)在t→0时tw=0.061>0=
        // 头端截面宽度不减(高清帧实锤海豚/鲸头端"垂直切面柱"), 平切感的宽度
        // 维度根源! t<0.03-0.18段平滑过渡到t(宽度随高度同步收口), 之后恢复前移
        // #R9n60f: 前移系数0.18→0.28(鲸帧实锤头部扁喙钳=头宽仅体宽70%, 真座
        // 头鲸头宽≈体宽, 头段宽度更饱满)
        float tw = mixf(t, p.tPeak, ((variant == 6) ? 0.28f : 0.18f) * smooth01(clampF01((t - 0.03f) / 0.15f)));
        return hProf(tw) * p.flat;
    };


    // ── 尾鳍: #1709 v26 连体单扇面 11辐×4段 ──
    // vision判决: 7×3辐段=板片拼接多边形感 → 11×4加密+双叶平滑半径包络(凹口圆滑无折角)
    // 鲨歪形尾: upLen1.68≫loLen0.56 (真鲨heterocercal上叶长); 鲸豚水平尾: 展向±X;
    // 鳐鞭尾: 窄幅细长渐尖
    {
        // #R9n60p: nSpoke 11→17 — z-test实锤尾叶"碎片化"(11辐在侧视投影下辐条
        // 边缘可见=碎蓝片), 17辐=碎片细化到视觉连续; 三角预算+48tris总968<1000✓
        const int nSpoke = 17, nSeg = 4;
        // #1699R9f: 水平尾(鲸豚)根深 — 侧视时根部段被后画身体覆盖, 需埋入无断缝
        // #R9n60r: 水平尾埋深0.10→0.03len — 真实渲染图实锤"雪茄体形"=尾叶根
        // 在t0.84过早长出遮蔽尾柄渐细区(尾柄细部全被叶盖住)! 浅埋0.03=叶根
        // 贴尾端极点(t0.95), 尾柄长渐细完全可见=真海豚剪影
        float yRoot = ((p.tailMode == 1) ? 0.03f : 0.100f) * p.len;
        // #1699R9f2: 鲸豚尾椎上翘 — 真海豚/鲸尾柄末段向上弯(侧影尾部上扬轮廓),
        // 尾鳍根严格挂在与身体末环相同的上翘量之上, 保持原yRoot体内埋深 → 无断缝
        // #R9n59: 锚定bug根治 — 旧yRootUp=yRoot+0.09len写死全量上翘, 但根处(t≈0.89)
        // bendK²仅0.28→实际上翘0.025len; 锚点悬空在尾柄上方0.065len=衔接缝+尾叶
        // 偏上(渲染实锤). 新: 精确取根处体轴的上翘量
        float tRoot = 1.0f - yRoot / p.len;
        float bendRoot = smooth01(clampF01((tRoot - 0.78f) / 0.22f));
        float yRootUp = yRoot + 0.09f * p.len * bendRoot * bendRoot;
        // #R9n58: 鲨上叶根锚高×1.8 — 俯视/侧视渲染实锤上叶"细长柳叶刀"(根高仅尾柄
        // 半厚0.029len), 真大白鲨上叶根部覆盖整个背半高(≈0.058len)后渐细上翘=宽新月
        // #1699R9m: 尾鳍根锚定切骨架 — hPed/halfH 用尾柄处骨架半厚(背腹差/2),
        // 与身体环椭圆剖面同源(旧 hProf 与骨架脱节)
        float hPed = (skBackZ(0.94f) - skBellyZ(0.94f)) * 0.5f, wPed = skHalfW(0.94f) * 2.0f;
        // #R9n60n: ×3.0→×1.4根锚贴背缘 — 渲染图实锤上叶根悬空背线上方0.06len
        // (3.0×hPed=0.087len vs 背缘0.024len=断开观感), 宽新月语义应由叶辐角/
        // 弦长承担而非根位抬高; 1.4×=根略盖背缘
        float zRootU = (variant == 3) ? hPed * 1.4f : hPed, zRootL = -hPed;
        // #1699R6: 鲸豚水平尾叶展向宽度基于体长(真鲸尾叶半宽≈0.12×体长) —
        // hMax现实化下调后wPed塌缩把尾叶拖成细尖(vision: 鲸尾细尖≠宽尾叶)
        // #1699R9e: 0.125→0.16 展宽(蓝鲸宽圆尾叶, 细长尖叶观感修正)
        // #1699R9n41: 0.19→0.24 尾叶再展宽(真宽吻海豚全展≈0.24len, 61°俯视下
        // 尾叶深度投影压缩后仍明显可见)
        // #R9n51: 0.24→0.30 — 标准图dolphin.jpg实锤大月牙尾叶(侧视投影压缩后
        // 仍需显著), 0.24偏小
        float xr = (p.tailMode == 1) ? 0.30f * p.len : wPed * 0.35f;
        float lenU = p.upLen * p.tailLen * p.len;
        float lenL = p.loLen * p.tailLen * p.len;
        // 凹口半径: forkD深叉→凹口浅半径比
        float rNotch = (1.0f - p.forkD) * std::max(lenU, lenL) * 0.55f
                     + 0.45f * (lenU + lenL) * 0.5f * (1.0f - p.forkD);
        // 辐角: 上叶→凹口→下叶连续 (#1699R6: aTop 0.50+0.25s→0.22+0.14s —
        // 旧37°上翘×upLen1.68=悬空巨剑(vision判决); 新上叶主轴贴近体轴延长线,
        // 尾尖上翘由sin(ang)×ln小角度提供 = 真鲨尾"贴体后伸+尾部上翘")
        float aTop = (p.tailMode == 2) ? 0.0f : ((variant == 3) ? 0.30f : (0.22f + 0.14f * p.sweepU)); // #R9n60t: 鲨0.42→0.30(渲染图实锤尾上叶旗尖上翘过度, 真大白鲨上叶=厚实直叶微翘)
        // #R9n58: 鲨上叶0.05→0.35rad(20°上翘) — 渲染图实锤上叶"等高细长棍"根因=
        // sin(aTop)×lenU≈zRootU巧合等高无渐细; 真大白鲨上叶新月形后伸+上翘渐细
        // #R9n50: 鲨上叶0.13→0.05rad — 渲染图实锤上叶30°上翘弯刀(真大白鲨上叶沿背线后伸)
        float aBot = (p.tailMode == 2) ? 0.0f : ((variant == 3) ? -0.20f : -0.32f); // #R9n50b: 鲨下叶-0.38→-0.20微垂(渲染图实锤尾鳍下拖22°上下叶观感反了, 真大白鲨下叶仅微垂); 非鲨-0.32
        float notchK = 0.5f;
        auto lobeR2 = [&](float f) -> float {
            if (p.tailMode == 2)
                return mixf(lenU * 0.22f, lenU, f);            // 鞭尾: 渐尖长刺
            if (f <= notchK)
                return mixf(lenU, rNotch, powf(smooth01(f / notchK), 1.25f));
            return mixf(rNotch, lenL, powf(smooth01((f - notchK) / (1.0f - notchK)), 1.0f));
        };
        for (int sI = 0; sI < nSpoke - 1; sI++)
        for (int rJ = 0; rJ < nSeg; rJ++) {
            float fA = (float)sI / (nSpoke - 1), fB = (float)(sI + 1) / (nSpoke - 1);
            float gA = (float)rJ / nSeg, gB = (float)(rJ + 1) / nSeg;
            auto vert = [&](float fSpan, float g) -> float* {
                float ang = mixf(aTop, aBot, fSpan);           // 辐角: 上叶→下叶连续
                float ln = lobeR2(fSpan);
                static float out[3];
                if (p.tailMode == 1) {
                    // 水平尾(鲸豚): 水平板面(法线Z) 展向±X对称
                    // #1699R9e(风主#8039"尾部脱离身体"根因): 旧 out[0]=xr+cos(ang)ln·g
                    // 全部顶点从X=+0.125len起步, 而身体半宽仅~0.008 → 尾鳍整体悬空
                    // 体侧11%len, 侧视X压缩看不出, 俯视(0.16)完全暴露=断开的三角片。
                    // 新: 展向 spanS∈[-1,1] 对称, 根部X=±wPed(尾柄半宽贴体), 叶尖全展;
                    //     弦向-Y后伸: 中缝短(凹口rNotch)/叶尖长(lobeR2)+叶尖后掠。
                    // #1699R9f2(侧视尾鳍消失根治): 旧 out[2]=(zRootU+zRootL)*0.5*(...)
                    // 恒=0(zRootU=-zRootL) → 尾叶全部顶点z=0, 侧视(z=屏幕垂直)
                    // 投影成一条线, 俯视正常侧视消失(DEBUG26分区图实锤)!
                    // 新: 叶尖下反角spanS²·0.30xr(真海豚尾叶浅V下垂, 侧视=下后斜
                    // 叶尖) + 根部厚度过渡0.45·zRootU(1-g)(与尾柄截面衔接)
                    float spanS = fSpan * 2.0f - 1.0f;             // -1左叶尖..0中缝..+1右叶尖
                    float chord = lobeR2(fSpan);                   // 展向位弦长(叶尖长/中缝短)
                    // #1699R9f5: 叶尖弦向后掠系数 0.35+0.35sweepU→0.18+0.18sweepU —
                    // 旧叶尖弦长达0.67chord=0.15len=45px侧视"黑针"(dbg26暗黄长刺实锤)
                    float sweepC = 0.18f + 0.18f * p.sweepU;       // 叶尖后掠比例
                    float spanTip = xr * 0.45f + chord * 0.85f;    // 叶尖半展
                    out[0] = spanS * mixf(wPed, spanTip, g);       // 根±wPed贴体 → 尖全展
                    // #R9n59c: chord系数0.85→0.55 — 静态帧实锤侧视尾梢"细长鞭"
                    // (0.29len后伸), 真鲸月牙尾侧影=短粗叶
                    // #R9n60j: 根弦带前伸 — 渲染图实锤尾鳍与身体完全断开(风主#8039
                    // "尾部脱离身体"的真正残余!): 旧根(g=0)仅yRootUp一条横线+叶向后
                    // 伸, 中缝区从尾柄极点向后留出0.05-0.07len空隙=断开观感;
                    // #R9n60k: rootFwd 0.05→0.08+(1-g²)衰减 — 渲染复验实锤中缝区
                    // (g≈0.5)仍断(V谷从极点就分开), (1-g)在g=0.5仅剩50%, (1-g²)=75%
                    // 加深覆盖
                    float rootFwd = 0.08f * p.len;
                    out[1] = yRootUp + rootFwd * (1.0f - g * g)
                           - g * chord * (0.55f + sweepC * fabsf(spanS))
                           - 0.04f * chord * g;
                    // #1699R9f4: 侧视叶形强化 — 下反角0.30→0.45xr+根部厚度
                    // 0.45→0.75zRootU: 侧视尾叶轮廓高度≈25px(旧0.30/0.45=黑针)
                    // #1699R9h4: 侧视叶形强化 — 下反角0.45xr+根部厚度0.75zRootU
                    // #1699R9i2: 根厚0.75→1.3 — 侧视叶根宽盖住尾柄管口
                    // #1699R9i5: 鲸豚根厚改绝对值0.045len(渐变保底后zRootU塌缩
                    // 致根厚仅4px=细线尾) — 侧视叶根13px真尾叶厚度
                    // #1699R9n58m: 海豚(fsv5/9)尾叶变薄0.085→0.065len — 严格评测70%:
                    // 渲染尾端下垂蓝片过大不自然(标准图侧视尾叶几乎不可见)
                    bool isDolphinTail = (variant == 5 || variant == 9);
                    // #R9n60q: 海豚尾叶短厚宽月牙 — 渲染实锤鞭梢(长0.35×宽0.03),
                    // 真海豚尾叶=短厚宽(长0.20×宽0.10): rootThick 0.070→0.095厚
                    float rootThick = (p.tailMode == 1) ? (isDolphinTail ? 0.095f : 0.100f) * p.len : zRootU * 1.3f;
                    // #1699R9k: 根厚三次缓出 (1-g³) — 线性衰减根部3px即细线;
                    // 缓出保持根部厚度到中段, 尖部快速收细=真尾叶轮廓
                    // #1699R9n6: 下反角0.45→0.25xr — v75渲染图实锤侧视(平视camPitch=0)
                    // 水平板面只见板缘, 0.45xr下反把尾叶扭成V形螺旋片=侧视细线鞭;
                    // #1699R9n14: 0.25→0.12 — v83实锤叶尖下垂片在尾柄末端呈"黑色下
                    // 弯钩"(受光背向+深灰化), 0.12浅角保持侧视叶形又受光
                    // #R9n59: 根z中心化 — 旧z=+rootThick全量偏背(rootThick0.10len≫
                    // 尾柄半高0.0105len)=尾鳍根悬空在尾柄上方0.06len(静态帧实锤黑色
                    // 断缝+尾叶整体偏上)。新: 根z对称跨尾柄中心±0.5rootThick
                    // #R9n59b: 下反0.08→0.20xr — 静态帧实锤侧视尾叶"细棒"(水平尾侧视
                    // 只显chord×thick, 真鲸月牙尾侧影=宽三角); 加大叶尖下垂=侧视叶高
                    // #R9n59d: 0.20→0.14 — 平视帧实锤上叶尖翘过弯(鞭卷感)
                    // #R9n60: 展向扭转spanS×chord×0.10 — z-test实锤纯平面尾叶侧视
                    // =线段集合(左右叶投影重合被深度剔成两根针, roll=0后暴露);
                    // 真鲸豚尾叶有螺距扭转(侧视照片=有厚度月牙), 左右叶弦线错开
                    // 0.10×chord=侧影厚度自然形成
                    out[2] = -(spanS * spanS) * xr * 0.22f * g
                           + spanS * chord * 0.06f * (1.0f - g)
                           + rootThick * (0.5f - g * g * g * 0.55f);
                } else {
                    // 竖尾/鞭尾: 连体扇面展向±Z, 指向-Y, 板面法线X
                    // #1699R9n25: 鞭尾(tailMode2)zLine幅度×2.5 — 鞭尾板"薄边"朝相机
                    // 仅1px线(v93实锤), 真鳐鞭尾基粗≈0.03len圆柱渐细
                    // #R9n45: ×2.5→10 — 61°俯视鞭尾板侧对相机只见板缘细线(渲染图实锤1-2px)
                    // #R9n45e: 10→3.5 — FishBase尾基粗≈盘宽4%(0.034单位→13px), 10×根半厚
                    // =35px俯视宽3倍过粗(渲染图实锤宽裙边); tapering保留
                    // #R9n45f: 保持粗段再渐细 — 真魟尾基粗保持前1/3再渐细(stout tapering
                    // FishBase), 旧线性渐细从盘缘即细=全程细针(渲染图实锤)
                    float zLine = mixf(zRootU, zRootL, fSpan) * ((p.tailMode == 2) ? 3.5f * (1.0f - 0.85f * smooth01(clampF01((g - 0.15f) / 0.75f))) : 1.0f);
                    out[0] = 0.0f;
                    // #1699R9n2(渲染图实锤鲨/鲑/锦鲤尾鳍与尾柄黑缝=悬空): 根部从
                    // y=yRoot单线改根弦带 — 前缘0.06len/后缘0.04len向头侧前伸覆盖
                    // 尾柄末段(真鲨尾鳍根弦≈0.08-0.12len包住尾柄), 中缝处归零保凹口,
                    // |fSpan-0.5|×2 V形谷: 端点全量前伸/中缝0, g→1线性归零不影响叶形
                    // #1699R9n18: 鞭尾(tailMode2)恒定根弦0.05len — 鞭尾连续渐尖无凹口,
                    // V形谷公式在中缝归零致鞭尾根细=与盘体衔接缺口(v87俯视实锤)
                    // #R9n45: 0.05→0.025len — 渲染图实锤鞭尾根"宽楔形三角"(FishBase:
                    // 尾stout渐细, 根应细出), 半根弦收窄
                    float rootExt = (p.tailMode == 2)
                                  ? 0.025f * p.len
                                  // #R9n58: 0.06/0.04→0.09/0.06 — 渲染图实锤白条/鲑尾
                                  // 叉根部窄(根弦带前伸量小), 真鱼尾根宽包尾柄
                                  : mixf(0.09f, 0.06f, fSpan) * fabsf(fSpan - 0.5f) * 2.0f * p.len;
                    out[1] = yRoot + rootExt * (1.0f - g) - cosf(ang) * ln * g;
                    out[2] = mixf(zLine, sinf(ang) * ln, g);   // 根在尾柄线上, 展开到辐向
                }
                return out;
            };
            float u0 = 0.02f + 0.96f * fA;
            float u1 = 0.02f + 0.96f * fB;
            float* P00 = vert(fA, gA); float x00=P00[0],y00=P00[1],z00=P00[2];
            float* P01 = vert(fA, gB); float x01=P01[0],y01=P01[1],z01=P01[2];
            float* P11 = vert(fB, gB); float x11=P11[0],y11=P11[1],z11=P11[2];
            float* P10 = vert(fB, gA); float x10=P10[0],y10=P10[1],z10=P10[2];
            float vA = gA, vB2 = gB;
            // #1699R9e: 水平尾(鲸豚)板面在XZ → 法线必须朝Z(上下) —
            // 旧传(1,0,0)=法线朝侧, 俯视NdotL=0尾叶全黑("尾部脱离"伴生观感)
            if (p.tailMode == 1)
                addQuad(x00,y00,z00, u0,vA,  x01,y01,z01, u0,vB2,
                        x11,y11,z11, u1,vB2, x10,y10,z10, u1,vA,  0,0,1);
            else
                addQuad(x00,y00,z00, u0,vA,  x01,y01,z01, u0,vB2,
                        x11,y11,z11, u1,vB2, x10,y10,z10, u1,vA,  1,0,0);
        }
    }

    // ── 背鳍: 9列×4行 镰刀轮廓 (#1699R6: 5×3→9×4 — 旧5列在镰刀包络剧变处
    // 呈阶梯碎片(vision: 悬浮碎片); 加密后高度连续过渡=整体连续曲面鳍) ──
    {
        const int nCol = 9, nRow = 4;
        for (int cI = 0; cI < nCol; cI++)
        for (int rJ = 0; rJ < nRow; rJ++) {
            float fA = (float)cI / nCol, fB = (float)(cI + 1) / nCol;
            float gA = (float)rJ / nRow, gB = (float)(rJ + 1) / nRow;
            auto vert = [&](float fcol, float g) -> float* {
                float tc = std::min(p.dPos + p.dLen * fcol, 0.90f);
                float yc = p.len * (1.0f - tc);
                // #1699R6: 鳍根深扎体表(hProf*0.80) — 悬浮鳍根(vision: 背鳍碎片漂浮)根因
                // #1699R9m: 鳍根锚定切骨架背缘 (略埋入×0.90)
                // #1699R9n6: 0.90→0.78 — v75渲染图实锤背鳍"蘑菇悬浮"(鳍底平线段贴
                // 椭圆弧两端翘出), 深埋0.78让鳍根完全没入体面
                // #8202: 0.78→0.95贴背缘 — 风主"鳍与身体脱节", 深埋贴背线
                float zc = skBackZ(tc) * 0.95f;
                // #1699R6: 镰刀包络 — 峰位0.30+前缘^0.5陡直前缘
                // #1699R9g: 后缘指数1.5→2.2+0.8→0.65 — 后缘快速收尖=真镰刀后凹弧
                // #R9n50: 前缘指数per-species — 鲨0.62陡直三角尖顶(大白鲨背鳍);
                // 海豚等0.35弯镰凸前缘(标准图dolphin.jpg弯镰背鳍, 旧全局0.62把
                // 海豚背鳍变方帆实锤)
                // ── #8202 背鳍=三角形(风主明确要求) ──
                // 旧:pk(sinf幂)×dp2(凹弧)镰刀包络=渲染圆帽/弯镰观感;
                // 新:线性三角 — 前缘直线升至顶点(pkPeak)+后缘直线降回,
                // dSwp整体后掠=风主语义"背鳍是三角形"
                // #R9n60: 鲸/海豚顶点后移0.55(弯镰背鳍顶点偏后, 三角形语义不变)
                const float pkPeak = (variant==5||variant==9) ? 0.50f : ((variant==6) ? 0.55f : 0.40f);
                float triH = (fcol < pkPeak) ? (fcol / pkPeak)
                                             : clampF01(1.0f - (fcol - pkPeak) / (1.0f - pkPeak));
                float H = p.dH * p.hMax * triH;
                bool degen = (H < 0.004f);              // 矮鳍零面积退化(恒定顶点数)
                float yTip = yc - p.dSwp * H - H * 0.08f;
                float zTip = zc + H;
                static float out[3];
                float gz = degen ? 0.0f : smooth01(g);
                float gy = degen ? 0.0f : g;
                out[0] = 0.0f;
                out[1] = mixf(yc, degen ? yc : yTip, gy);
                out[2] = mixf(zc, degen ? zc : zTip, gz);
                return out;
            };
            float u0 = 1.02f + 0.96f * fA * 0.48f, u1 = 1.02f + 0.96f * fB * 0.48f;
            float* P00=vert(fA,gA); float x00=P00[0],y00=P00[1],z00=P00[2];
            float* P01=vert(fA,gB); float x01=P01[0],y01=P01[1],z01=P01[2];
            float* P11=vert(fB,gB); float x11=P11[0],y11=P11[1],z11=P11[2];
            float* P10=vert(fB,gA); float x10=P10[0],y10=P10[1],z10=P10[2];
            addQuad(x00,y00,z00, u0,gA,  x01,y01,z01, u0,gB,
                    x11,y11,z11, u1,gB,  x10,y10,z10, u1,gA,  1,0,0);
        }
    }

    // ── 第二背鳍/脂鳍 + 臀鳍: 各2×2 (鲑脂鳍/鲨二背/鲑臀鳍) ──
    {
        const int nC = 2, nR = 2;
        for (int finK = 0; finK < 2; finK++) {   // 0=二背(背侧) 1=臀(腹侧)
            float hFin = (finK == 0) ? p.d2H : p.aH;
            float tPos = (finK == 0) ? p.d2Pos : p.aPos;
            // #1709(v26): 不再continue跳过! v25跳过导致变体间顶点数不匹配
            // (实测fsv4/6=1488 vs fsv0=1536) → 合并mesh按均一切片读 → fsv4/5/6/9
            // 顶点串扰读进相邻变体几何=鱼形崩坏根因之一。矮鳍改为零面积退化
            // (g塌缩同点→零面积→无光栅化→无z-fighting), 顶点数恒定
            bool degen2 = (hFin * p.hMax < 0.006f);
            float uBase = (finK == 0) ? 3.02f : 3.52f;
            float sideZ = (finK == 0) ? 1.0f : -1.0f;
            float dLen2 = 0.10f * p.len;
            for (int cI = 0; cI < nC; cI++)
            for (int rJ = 0; rJ < nR; rJ++) {
                float fA = (float)cI / nC, fB = (float)(cI + 1) / nC;
                float gA = (float)rJ / nR, gB = (float)(rJ + 1) / nR;
                auto vert = [&](float fcol, float g) -> float* {
                    float tc = std::min(tPos + dLen2 * fcol, 0.97f);
                    float yc = p.len * (1.0f - tc);
                    // #1699R9m: 二背/臀鳍锚定切骨架 (背鳍面→背缘/臀鳍面→腹缘)
                    float zc = sideZ * (finK == 0 ? skBackZ(tc) : skBellyZ(tc)) * 0.88f;
                    float hH = degen2 ? 0.0f : hFin * p.hMax * 0.8f;
                    float zTip = zc + sideZ * hH;
                    float yTip = yc - hH * 0.5f;
                    static float out[3];
                    float gg = degen2 ? 0.0f : g;
                    out[0] = 0.0f;
                    out[1] = mixf(yc, degen2 ? yc : yTip, gg);
                    out[2] = mixf(zc, degen2 ? zc : zTip, degen2 ? 0.0f : smooth01(g));
                    return out;
                };
                float u0 = uBase + 0.44f * fA, u1 = uBase + 0.44f * fB;
                float* P00=vert(fA,gA); float x00=P00[0],y00=P00[1],z00=P00[2];
                float* P01=vert(fA,gB); float x01=P01[0],y01=P01[1],z01=P01[2];
                float* P11=vert(fB,gB); float x11=P11[0],y11=P11[1],z11=P11[2];
                float* P10=vert(fB,gA); float x10=P10[0],y10=P10[1],z10=P10[2];
                addQuad(x00,y00,z00, u0,gA,  x01,y01,z01, u0,gB,
                        x11,y11,z11, u1,gB,  x10,y10,z10, u1,gA,  1,0,0);
            }
        }
    }

    // ── 胸鳍对: 3×3×2 (鳐=巨翼主体; 锦鲤=飘带长垂; 鲨=刚硬后掠) ──
    {
        const int nC = 3, nR = 3;
        float tPec = 0.26f; // #R9n38: 0.30→0.26 胸鳍前移至鳃裂正后(真鲨胸鳍位)
        float y0 = p.len * (1.0f - tPec);
        // #1699R9m: 胸鳍根锚定切骨架腹缘/半宽
        float z0 = skBellyZ(tPec) * 0.80f;
        for (int sideK = 0; sideK < 2; sideK++) {
            float sx = (sideK == 0) ? 1.0f : -1.0f;
            // #8202: 根部x 1.8→0.9半宽 — 旧根部悬空体外0.8半宽=鳍与身体脱节
            // (风主点名"和身体脱节"), 0.9=根部埋入体内自然长出
            float xRoot = sx * skHalfW(tPec) * 0.9f;
            float uBase = 2.02f + 0.48f * sideK;
            for (int cI = 0; cI < nC; cI++)
            for (int rJ = 0; rJ < nR; rJ++) {
                float fA = (float)cI / nC, fB = (float)(cI + 1) / nC;
                float gA = (float)rJ / nR, gB = (float)(rJ + 1) / nR;
                auto vert = [&](float fcol, float g) -> float* {
                    float span = p.pecLen * p.len;
                    // 展向: 外±X+后-Y+下-Z; 弦向: 略后掠变薄
                    float ux = sx * cosf(p.pecSweep * 0.9f);
                    float uy = -sinf(p.pecSweep * 0.9f) * 1.1f;
                    // #1699R9n2(渲染图实锤全变体"胸鳍细棍"): pecDrop×0.55+弦向0.22span
                    // 下垂使鳍面近垂直下挂 — 斜俯视(61°)只见刃状窄条。真鲨/鲑胸鳍游动
                    // 中近水平外展(下倾15-30°), 俯视可见宽三角翼 → 下垂系数0.55→0.20/
                    // 弦向z垂0.22→0.08, 鳐flatBody巨翼仍用原值(盘面即翼)
                    // #R9n59c: 鲸/海豚(tailMode1)dropK 0.20→0.45 — 渲染实锤侧视水平
                    // 大翼(透视下X展开翼面全可见), 真鲸豚胸鳍=体侧斜下45°垂叶
                    float dropK = (p.flatBody > 0.5f) ? 0.55f : ((p.tailMode == 1) ? 0.45f : 0.20f);
                    float uz = -p.pecDrop * dropK;
                    // #1709 v26 弯曲翼状: 展向2次卷曲(翼尖后掠下弯) + 弦向camber凹弧
                    // (旧纯平面quad=纸板直鳍)
                    // #1699R9e(风主"胸鳍细黑刺"): 旧弦向仅0.22span起伏=带状非叶状 —
                    // 新增弦向后伸0.25~0.45span(根部短/尖部长)=真实叶状鳍面
                    static float out[3];
                    out[0] = xRoot + ux * span * fcol;
                    // #R9n59d: 弦向纵深0.50→0.28(鲸帧实锤胸鳍宽0.14len=巨镰,
                    // 真座头鲸胸鳍窄叶宽≈0.06len)
                    // #R9n60: 后缘波浪sin(fcol×9)×0.05span — 高清帧实锤胸鳍"硬直
                    // 边菜刀"(真鲸胸鳍缘=柔软波浪, FishBase: scalloped trailing edge)
                    out[1] = y0 + uy * span * fcol - 0.30f * span * g * sinf(p.pecSweep)
                           - 0.20f * span * fcol * fcol
                           - g * span * 0.28f * (0.55f + 0.45f * fcol)
                           - 0.30f * span * sinf(fcol * 3.5f) * g;
                    // #R9n59b: 弦向camber 0.12→0.35×span(非鳐) — 侧视胸鳍"窄直刀"
                    // 根因=弦向无弯曲(静态帧实锤), 真鲸胸鳍侧视=宽弯月叶(叶宽来自
                    // 弦向曲面投影); 0.35×0.34len=0.12len弯深
                    // #R9n59c: camber 0.35→0.18 — 0.35矫枉过正(渲染实锤胸鳍巨大
                    // 叶片≈体大), 0.18折中=侧视叶宽可见且不喧宾夺主
                    out[2] = z0 + uz * span * fcol - 0.08f * span * g
                           - ((p.flatBody > 0.5f) ? 0.12f : 0.18f) * span * sinf(g * 3.14159f) * fcol;
                    return out;
                };
                float u0 = uBase + 0.96f * fA * 0.48f, u1 = uBase + 0.96f * fB * 0.48f;
                float* P00=vert(fA,gA); float x00=P00[0],y00=P00[1],z00=P00[2];
                float* P01=vert(fA,gB); float x01=P01[0],y01=P01[1],z01=P01[2];
                float* P11=vert(fB,gB); float x11=P11[0],y11=P11[1],z11=P11[2];
                float* P10=vert(fB,gA); float x10=P10[0],y10=P10[1],z10=P10[2];
                addQuad(x00,y00,z00, u0,gA,  x01,y01,z01, u0,gB,
                        x11,y11,z11, u1,gB,  x10,y10,z10, u1,gA,  sx,0,-0.3f);
            }
        }
    }

    // ── 腹鳍对: 2×2×2 (腹侧小鳍) ──
    {
        const int nC = 2, nR = 2;
        float tPel = 0.45f;
        float y0 = p.len * (1.0f - tPel);
        // #1699R9m: 腹鳍根锚定切骨架腹缘/半宽
        float z0 = skBellyZ(tPel) * 0.85f;
        for (int sideK = 0; sideK < 2; sideK++) {
            float sx = (sideK == 0) ? 1.0f : -1.0f;
            // #8202: 腹鳍根同胸鳍 1.8→0.9半宽贴体
            float xRoot = sx * skHalfW(tPel) * 0.9f;
            float uBase = 3.06f + 0.44f * sideK;
            for (int cI = 0; cI < nC; cI++)
            for (int rJ = 0; rJ < nR; rJ++) {
                float fA = (float)cI / nC, fB = (float)(cI + 1) / nC;
                float gA = (float)rJ / nR, gB = (float)(rJ + 1) / nR;
                auto vert = [&](float fcol, float g) -> float* {
                    float span = p.pelLen * p.len;
                    static float out[3];
                    out[0] = xRoot + sx * span * fcol * 0.8f;
                    out[1] = y0 - span * fcol * 0.55f - span * g * 0.25f;
                    out[2] = z0 - span * fcol * 0.45f - span * g * 0.30f;
                    return out;
                };
                float u0 = uBase + 0.44f * fA, u1 = uBase + 0.44f * fB;
                float* P00=vert(fA,gA); float x00=P00[0],y00=P00[1],z00=P00[2];
                float* P01=vert(fA,gB); float x01=P01[0],y01=P01[1],z01=P01[2];
                float* P11=vert(fB,gB); float x11=P11[0],y11=P11[1],z11=P11[2];
                float* P10=vert(fB,gA); float x10=P10[0],y10=P10[1],z10=P10[2];
                addQuad(x00,y00,z00, u0,gA,  x01,y01,z01, u0,gB,
                        x11,y11,z11, u1,gB,  x10,y10,z10, u1,gA,  sx,0,-0.4f);
            }
        }
    }

    // ── 身体网格 (20环×12边) — #1699R9e挪到鳍之后生成/绘制: 绘制顺序=indices
    //    push顺序, 鳍根埋入体内的面片被后画的身体盖住(根治穿模条纹) ──
    // #1699R9m(风主#8181): 贝塞尔骨架+椭圆剖面 — 背缘/腹缘 Catmull-Rom 样条,
    // 中轴=(背+腹)/2 自然成形, 半厚=(背-腹)/2, 环顶点=中轴+半厚×cosφ;
    // 三角形预算: 身体19×12×2=456 tris, 全鱼≤1000
    uint16_t bodyBase = 0; int bodyRN = 26, bodySN = 16;
    // #1699R9n5: bodySN 10→16 — 渲染图实锤背脊"等距锯齿三角"间距=体长/10=环向
    // 剖分数 → 轮廓锯齿(背脊圆弧被10边切成36°V折线), 非着色折痕(对角线交替
    // 不能治)。16边=22.5°/边 轮廓平滑。tris 25×16×2=800+鳍眼≈920<1000✓(#8181)
    {
        bodyBase = (uint16_t)m.vertices.size();     // 动态基址 (挪块后非0)
        for (int j = 0; j < bodyRN; j++) {
            // #1699R9n13: 鳐(fsv4)非均匀环分布 — 盘前缘曲率大区(t0-0.5)加密15环,
            // 后段鞭尾10环 — 前缘"梳齿锯齿轮廓"根治(v82渲染图实锤, 均匀26环在
            // 曲率大区环距过大=V形折齿)
            // #R9n59: 头端环加密 — 均匀26环在头部曲率大区(t<0.15)环距过大,
            // j0极点(收口中轴)与j1大截面环间形成斜切面=头部"平切面/垂直切面"
            // (鲸箱头切面/锦鲤刀切头特写实锤)。幂1.45分布把环向头部聚集
            // (首环距0.038→0.0016), 头端截面渐变平滑无跳变; 三角形数不变
            float tj = (variant == 4) ? ((j < 15) ? (float)j / 15.0f * 0.5f
                                                  : 0.5f + (float)(j - 15) / 10.0f * 0.5f)
                                      : (float)j / (float)(bodyRN - 1);
            float t = (variant == 4) ? tj : powf(tj, 1.45f);
            float y = p.len * (1.0f - t);
            // #1699R9n5: 吻端圆弧dome — 头侧前伸消除平截面斜切侧影。
            // #1699R9n9: 覆盖t<0.16(旧0.08在j2环处形成"端面跳变"=垂直切面船头,
            // v78渲染图实锤)+K=0.10len — 从吻极点到t0.16整段圆弧渐变无跳变。
            // #1699R9n11: 衰减(1-u²)→(1+cos(uπ))/2 — v80实锤u²在t=0.16处导数
            // 不连续产生"额隆后白带折角高光", cos弧导数两端归零平滑衔接
            // #R9n59: dome全变体启用+鲸减半 — 旧鲸(headBlunt0.85)跳过dome治"尖钩",
            // 但跳过后头端只剩骨架收口+环间斜切=平切切面(特写实锤面包头平切)。
            // 根因实为跳过dome时头端无前伸弧线; 鲸减半domeK(0.033)保持宽平吻
            // 不拉尖钩, 同时极点→首环有弧线过渡无平切
            if (t < 0.16f) {
                float u = t / 0.16f;
                // #R9n60s: dome per-species — 鲸0.033箱头/海豚0.02(风主"吻部呢":
                // 喙=细长突出, dome0.065圆弧把喙抹成圆头 — 极小dome保喙尖)/其余0.065
                float domeK = (p.headBlunt >= 0.75f) ? 0.033f : ((variant == 5 || variant == 9) ? 0.02f : 0.065f);
                y += p.len * domeK * (1.0f + cosf(u * 3.14159265f)) * 0.5f;
            }
            // #1699R9f2: 鲸豚尾椎上翘 (尾柄末段向上弯, 侧影尾部上扬=真海豚/鲸剪影
            // 关键特征; 上翘量0.09len×bend²与尾鳍根yRootUp衔接)
            if (p.tailMode == 1) {
                float bendK = smooth01(clampF01((t - 0.78f) / 0.22f));
                y += 0.09f * p.len * bendK * bendK;
            }
            float backZ = skBackZ(t), bellyZ = skBellyZ(t);
            float centerZ = (backZ + bellyZ) * 0.5f;
            float halfH = (backZ - bellyZ) * 0.5f;
            float halfW = skHalfW(t);
            // #1699R9n8: 鲸豚尾段"保高塌宽" — 真鲸豚尾柄左右压扁而**高度保持**
            // (侧视全高≈5%len直通尾叶), 旧骨架t>0.85塌高度→平视尾柄成4px黑细线
            // +尾叶视觉断开(渲染图实锤)。tailMode1: t>0.78 halfH以t0.78值×渐降
            // 保底(恒定值="等宽刀柄"v79实锤, 改渐降1.0→0.55), halfW×0.30塌宽
            if (p.tailMode == 1 && t > 0.78f) {
                float back85 = skBackZ(0.78f), belly85 = skBellyZ(0.78f);
                float uT = (t - 0.78f) / 0.22f;
                // #1699R9n11: 保底0.55→0.30×uT^1.5 — v80渲染图实锤恒定保底="白色
                // 横杆刀柄"(顶面法线朝上全亮+无渐细), 加速渐变出尾柄锥形
                float halfHmin = (back85 - belly85) * 0.5f * mixf(1.0f, 0.30f, powf(uT, 1.5f));
                if (halfH < halfHmin) halfH = halfHmin;
                centerZ = mixf(centerZ, (back85 + belly85) * 0.5f, uT * 0.5f);
                halfW *= mixf(1.0f, 0.30f, smooth01(clampF01(uT)));
            }
            for (int i = 0; i < bodySN; i++) {
                // #1699R9n33: 环向非均匀分布 — 背/腹顶(φ=0/π)加密幂1.4(9.4°/边),
                // 侧腰疏(34°/边) — 正俯视下背脊"梯形板阵列"锯齿(鲨top图实锤16边
                // 均匀分布圆筒躯干上仍显)根治, 三角形成本零
                float uu = (float)i / (float)bodySN;
                float seg = uu * 4.0f;
                int quad = (int)seg; float fq = seg - (float)quad;
                static const float qb[4] = {0.0f, 1.5707964f, 3.1415927f, 4.7123890f};
                float fo = (quad % 2 == 0) ? powf(fq, 1.4f) : 1.0f - powf(1.0f - fq, 1.4f);
                float phi = qb[quad] + fo * 1.5707964f;
                float s = sinf(phi), c = cosf(phi);
                float xx = halfW * 2.0f * s;
                // #1699R9n15: 鳐透镜截面 — 盘缘厚度随|cosφ|^0.7收刃(真鳐盘截面=
                // 透镜形)。#R9n22: v91实锤公式写反了!! |sinφ|在翼缘(φ=±90°)=1全厚
                // /背脊=0削平→盘缘"锐利折边"剪影投影=梳齿条纹; 改|cosφ|翼缘c=0
                // 收刃/中央c=±1全厚=真透镜
                float hh = (variant == 4) ? halfH * powf(fabsf(c), 0.7f) : halfH;
                // #1699R9n25: 盘"刀锋"厚度随盘宽收缩 — 前后缘盘宽小处厚度归零
                // (v93实锤刀锋full厚=上下表面折线剪影=竖条纹根源), 圆弧过渡无棱
                if (variant == 4) {
                    float wNow = wProf(t);
                    float wMax = p.hMax * p.flat;
                    hh *= smooth01(clampF01(wNow / (wMax * 0.85f)));
                }
                float zz = centerZ + hh * c;
                // #1699R9n19: 鳐腹面压平 — v88俯视实锤盘面"人字折线帐篷"(椭圆剖面
                // 背顶腹底→脊线在中央两翼下斜=帐篷), 真鳐=上表面缓凸+下表面近平透镜
                if (variant == 4 && c < 0.0f) zz = centerZ + hh * c * 0.15f;
                // #R9n39: 吻极点收口0.02→0.22 — 钝圆吻端(真鲨吻截面圆钝非尖点;
                // dome前伸覆盖产生圆抛物线头部)
                // #R9n59: 0.22→0.05 — 极点偏背造成"斜切面"(特写实锤: 鲸头端从背缘
                // 斜切到腹缘+白边观感=垂直切面残留); 0.05≈截面中心均匀收锥=圆钝吻
                if (j == 0) { xx = 0.f; zz = centerZ + halfH * 0.05f; } // 吻极点(圆钝收口)
                if (j == bodyRN - 1) { xx = 0.f; zz = centerZ + halfH * 0.10f; } // 尾柄极点(细收口)
                m.vertices.push_back({xx, y, zz, 4.0f + t, (1.0f - c) * 0.5f, 0.f, 0.f, 0.f});
            }
        }
        for (int j = 0; j < bodyRN - 1; j++)
            for (int i = 0; i < bodySN; i++) {
                uint16_t a = (uint16_t)(bodyBase + j * bodySN + i);
                uint16_t b = (uint16_t)(bodyBase + j * bodySN + (i + 1) % bodySN);
                uint16_t c2 = (uint16_t)(a + bodySN);
                uint16_t d = (uint16_t)(b + bodySN);
                // #1699R9n5: 对角线交替剖分 — 全部同向对角线=平行四边形网格,
                // 背脊折痕沿对角线方向产生等距锯齿三角(sway0静止对照实锤几何
                // 问题非行波)。j+i奇偶交替对角线方向→折痕互相抵消=表面平滑
                if ((j + i) & 1) {
                    pushTri(a, c2, b);
                    pushTri(c2, d, b);
                } else {
                    pushTri(a, c2, d);
                    pushTri(a, d, b);
                }
            }
    }

    // ── 眼球: 网格凸起小球 ×2 (#1709 v26) ──
    // vision判决"明显眼": UV贴图眼在吻极点UV拉伸区不可见 → 改实体几何:
    // 半嵌入头部的小球, UV tag=6.x, FS按极角画瞳孔/湿亮环; 鳐(flatBody)眼在背面
    {
        const int eN = 6, eM = 8;                   // 极环×方位
        float tE = p.eyeT;
        float yE = p.len * (1.0f - tE);
        // #R9n59d: 眼位系数0.55→0.40 — 暗光帧实锤鲨/锦鲤眼贴背线(真鱼眼在头侧
        // 中部≈40%高度), 眼过于靠上=身位观感错误
        float hE = skBackZ(tE) * 0.40f, wE2 = skHalfW(tE) * 2.0f;
        float rE = p.eyeR * p.len;
        for (int sideK = 0; sideK < 2; sideK++) {
            float sx = (sideK == 0) ? 1.0f : -1.0f;
            float ax[3], cPos[3], pp1[3], pp2[3];
            if (p.flatBody > 0.5f) {                // 鳐: 背面眼 (极轴+Z)
                ax[0]=0; ax[1]=0; ax[2]=1;
                cPos[0]=sx*wE2*0.30f; cPos[1]=yE; cPos[2]=hE*0.55f;
                pp1[0]=1; pp1[1]=0; pp2[2]=0; pp1[2]=0; pp2[0]=0; pp2[1]=1;
            } else {                                // 常规: 侧眼 (极轴±X)
                ax[0]=sx; ax[1]=0; ax[2]=0;
                // #1699R9n13: 0.18→0.35rE — v82海豚眼球嵌入过深呈"黑逗号"(瞳孔极角
                // 被体面裁剪), 0.35露出更多球面=圆眼点; 仍远小于旧0.5的外挂黑球
                // #8202: 0.35→0.05深埋 — 仰视帧实锤眼球突出头外成"贴纸黑球"与身体
                // 脱节, 0.05rE=仅瞳孔弧面微露出体表
                cPos[0]=sx*(wE2 + rE*0.05f); cPos[1]=yE; cPos[2]=hE*0.45f;
                pp1[0]=0; pp1[1]=1; pp1[2]=0;
                pp2[0]=0; pp2[1]=0; pp2[2]=1;
            }
            uint16_t eBase = (uint16_t)m.vertices.size();
            for (int jr = 0; jr <= eN; jr++) {
                float th = (float)jr / eN * 3.14159265f;
                float st = sinf(th), ct = cosf(th);
                for (int ir = 0; ir <= eM; ir++) {
                    float ph = (float)ir / eM * 6.2831853f;
                    float lx = ax[0]*ct + pp1[0]*cosf(ph)*st + pp2[0]*sinf(ph)*st;
                    float ly = ax[1]*ct + pp1[1]*cosf(ph)*st + pp2[1]*sinf(ph)*st;
                    float lz = ax[2]*ct + pp1[2]*cosf(ph)*st + pp2[2]*sinf(ph)*st;
                    MeshVertex v;
                    v.x = cPos[0] + lx*rE; v.y = cPos[1] + ly*rE*0.92f;
                    v.z = cPos[2] + lz*rE;
                    v.u = 6.0f + 0.9f * ir / eM;    // UV tag6: FS眼着色分支
                    v.v = (float)jr / eN;           // v=极角0(外极点瞳孔)→1(嵌入端)
                    v.nx = lx; v.ny = ly; v.nz = lz;
                    m.vertices.push_back(v);
                }
            }
            for (int jr = 0; jr < eN; jr++)
            for (int ir = 0; ir < eM; ir++) {
                uint16_t a = (uint16_t)(eBase + jr*(eM+1) + ir);
                uint16_t b = (uint16_t)(a + 1);
                uint16_t c2 = (uint16_t)(a + eM + 1);
                uint16_t d = (uint16_t)(c2 + 1);
                pushTri(a, c2, d);
                pushTri(a, d, b);
            }
        }
    }
    m.textureIndex = 0;

    // ── 面积加权软法线 (鳍板/体面统一) ──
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
        float len2 = sqrtf(v.nx*v.nx + v.ny*v.ny + v.nz*v.nz);
        if (len2 > 1e-6f) { v.nx/=len2; v.ny/=len2; v.nz/=len2; }
    }

    // ── #1699R9e: 极点重合顶点法线轴向覆盖 (头部轮辐状条纹根治) ──
    // 吻/尾柄极点环的20个顶点空间重合, 面积加权累加出沿环切向的"轮辐"法线场
    // (DEBUG30法线可视化实锤: 头端放射状条纹) → 显式覆盖为长度轴±Y
    // 注: 背脊/腹缝法线纯化实验失败(强制纯Z与邻点插值跳变加剧锯齿), 已回滚 —
    // 背脊锯齿正解=mesh pass粒子内depth test(架构级, 待独立验证轮次)
    for (int i = 0; i < bodySN; i++) {
        auto& vn0 = m.vertices[bodyBase + i];
        vn0.nx = 0.f; vn0.ny = 1.f; vn0.nz = 0.f;          // 吻极点 朝头 +Y
        auto& vn1 = m.vertices[bodyBase + (bodyRN-1)*bodySN + i];
        vn1.nx = 0.f; vn1.ny = -1.f; vn1.nz = 0.f;         // 尾柄极点 朝尾 -Y
    }

    // === 坐标系交换 (与昆虫/飞鸟一致): old(x,y,z) → new(x,z,-y) ===
    // 渲染系: X=左右, Y=背(上), Z=身体纵轴(头=-Z)
    // #1699R9j: mesh原点居中化 — 旧原点=尾端(y=0), 鱼体向头侧单向延伸:
    // ①特写构图鱼整体偏右(头贴画布缘) ②鱼群场景每条鱼同向偏移=群中心
    // 偏移+排列不居中(饵球实拍); 居中到bbox中点(-0.19..0.62len→±0.405len)
    // 注: 游动锚点从尾到中心, 编队语义间距∝size不变, 视觉仅重心居中
    {
        float yMid = 0.0f;
        for (const auto& v : m.vertices) yMid += v.y;
        yMid /= (float)m.vertices.size();
        for (auto& v : m.vertices) v.y -= yMid;
    }
    for (auto& v : m.vertices) {
        float oldY = v.y, oldZ = v.z;
        v.y = oldZ;
        v.z = -oldY;
        float oldNy = v.ny, oldNz = v.nz;
        v.ny = oldNz;
        v.nz = -oldNy;
    }
    // TEMP-DBG #R9n30: mesh轴向验证(渲染系) — 定位翼展45°斜真因
    {
        float mX=-1e9f, mY=-1e9f, mZ=-1e9f; float pX[3]={0},pY[3]={0},pZ[3]={0};
        for (auto& v : m.vertices) {
            if (v.x > mX) { mX = v.x; pX[0]=v.x; pX[1]=v.y; pX[2]=v.z; }
            if (v.y > mY) { mY = v.y; pY[0]=v.x; pY[1]=v.y; pY[2]=v.z; }
            if (v.z > mZ) { mZ = v.z; pZ[0]=v.x; pZ[1]=v.y; pZ[2]=v.z; }
        }
        dbgPrint("[MESH-AXIS] +X=(%.3f,%.3f,%.3f) +Y=(%.3f,%.3f,%.3f) +Z=(%.3f,%.3f,%.3f)\n",
                 pX[0],pX[1],pX[2], pY[0],pY[1],pY[2], pZ[0],pZ[1],pZ[2]);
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
// v23: #1699R3 真鱼形mesh重做(封闭极点/尾型3模/鳍系完整) + 雪雹陨形态分化 (老cache强制重建)
// v24: #1699R3c 尾鳍连体单扇面(7辐V凹口) + 锦鲤胸鳍去长剑 + 鲨背鳍直立 + 鳐菱形盘体 (老cache强制重建)
// v25: #1699R5(vision复审) 鲑细长化0.74/鲨鳍比例收敛/鳐翼缘圆化disc^1.1/身体17环×12边加密/退化鳍跳过 (老cache强制重建)
// ============================================================================
static const uint32_t MESH_CACHE_MAGIC = 0x46434D53; // "FCMS"
static const uint32_t MESH_CACHE_VERSION = 105; // v105: #R9n60 鲸头宽大化0.060/0.082/0.092+体宽0.095系列+海豚额隆0.052/0.064/0.056+鲨根锚1.4+尾鳍螺距17辐+rootFwd根弦+浅埋0.03+鳍根贴体0.9+背鳍三角+眼位0.40+dome per-species — ⚠️纪律: 每次mesh改动必须递增(cache命中即return不实时生成)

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
