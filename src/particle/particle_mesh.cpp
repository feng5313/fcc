// ============================================================================
// particle_mesh.cpp �?程序化粒�?D模型生成器实�?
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
#include <unordered_map>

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
// 树叶模型: �?��叶片网格
// 使用接近矩形的参数化网格(几乎不收�?, 贴图alpha控制实际叶形�?��
// 宽叶(�?梧�?/橡树)裂片�?��伸到贴图四�?, 故避免强力taper裁切
// ============================================================================
ParticleMesh generateLeafMesh(int sx, int sy, float curl, float aspect, int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D perlin(seed);
    ptex::PerlinNoise2D perlin2(seed+17);
    // 顶点: 近矩形网�? 让贴图alpha控制实际形状
    for (int j = 0; j <= sy; j++) {
        for (int i = 0; i <= sx; i++) {
            float u = (float)i / sx * 2.0f - 1.0f; // [-1,1]
            float v = (float)j / sy * 2.0f - 1.0f; // [-1,1]
            // 极轻�?���?仅极�??~3%), 保证掌状/羽状裂片不�?网格裁掉
            float taper = sqrtf(std::max(0.0f, 1.0f - v*v*0.06f));
            float px = u * aspect * taper;
            float py = v;
            // Z方向�?��组合:
            float crossCurl = u * u * curl * 1.5f;           // �?��卷曲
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
// 花瓣模型: 近矩形网�?+ 卷曲, �?��由贴图alpha决定 (与叶子一�? 避免菱形裁切)
// ============================================================================
ParticleMesh generatePetalMesh(int sx, int sy, float curl, int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D perlin(seed);
    ptex::PerlinNoise2D perlin2(seed+23);
    for (int j = 0; j <= sy; j++) {
        for (int i = 0; i <= sx; i++) {
            float u = (float)i / sx * 2.0f - 1.0f;
            float v = (float)j / sy * 2.0f - 1.0f;
            // 极轻�?���? 不�?切樱花�?�?凹缺等贴图轮�?
            float taper = sqrtf(std::max(0.0f, 1.0f - v * v * 0.05f));
            float px = u * taper;
            float py = v;
            // 卷曲: 两侧内折 + 尖�?外翻 + 边缘�?��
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
// 蒲公英�?�? 丰富superset mesh (8+形�?? VS按variant变形)
//
// 部位编码(在u坐标�?:
//   u �?[0,1):  绒毛顶点, u=0基部 u=1�??
//   u = 1.5:    核心�?
//   u = 2.5:    �?
//   u = 3.5:    种子
// 绒毛方向编码在法�?nx,ny,nz)�?
// ============================================================================
ParticleMesh generateDandelionMesh(int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D perlin(seed);
    const float PI = 3.14159265f;

    // --- 核心�?(�? 低面�? ---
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

    // --- �?(圆柱, 向下延伸) ---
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

    // --- 种子 (卵形, �?��) ---
    {
        int seg=5; float sr=0.045f;
        uint16_t seedBase=(uint16_t)m.vertices.size();
        for(int j=0;j<=seg;j++) for(int i=0;i<=seg;i++){
            float phi=(float)j/seg*PI, theta=(float)i/seg*2*PI;
            // 卵形: 下�?上窄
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

    // --- 120根辐射绒�?(Fibonacci球面分布) ---
    const int NUM_FIL = 120;
    const float goldenAngle = 2.39996323f; // radians
    for (int i = 0; i < NUM_FIL; i++) {
        float t = (float)(i + 0.5f) / NUM_FIL;
        float phi = acosf(1.0f - 2.0f * t);
        float theta = (float)i * goldenAngle;
        // 方向 + �?��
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
// 纸片模型: �?��四边�?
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
// �?��模型: �?��分形 (3D线条)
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
        // 子分�?
        float bl = len * 0.4f;
        float angle1 = 1.047f, angle2 = -1.047f;
        // 绕Z轴旋�?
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
// �?��/光点: 小球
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
// 雨滴: �?���?
// ============================================================================
ParticleMesh generateRaindropMesh(int subdiv) {
    ParticleMesh m;
    for (int j = 0; j <= subdiv; j++) {
        for (int i = 0; i <= subdiv; i++) {
            float phi = (float)j/subdiv * 3.14159f;
            float theta = (float)i/subdiv * 6.28318f;
            // �?��: y>0处收�?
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
// 冰雹: �?D 不�?则冰�?(�?��流形 + �?��晶面法线)
// 外�?�?mesh 几何 + 程序化冰面贴�? 禁�?体积�?面片
// ============================================================================
ParticleMesh generateHailMesh(float radius, int subdiv, int seed) {
    // �?��线封�?���?�?禁�?扁平�?��造成破面/漏缝观感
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
    // 索引网格 + 面积加权�?���?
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
// �?��陨封�?��mesh (#1699任务�?) �?十变体共�?���?球面网格拓扑
// rings=14 segs=28 �?每变体恒�?435顶点/784三�? (合并后VS�?texIdxF-82 偏移寻址)
// 家族造型 (#1699R3 形�?�分�? 风主#8090 "除�?色没�?��区别" 根因整改):
//   v0-3 雪flake: billboard�?VS quad+�?��星贴�?, mesh顶点不�? �?复用冰雹球占�?
//   v4 常�?冰雹: 深疙瘩皱缩团�?(强lump+折谷, 明确"冰块"�?��)
//   v5 玄幻冰雹: �?��双锥宝石晶簇 (真刻�? �?��柱身+锥顶, 面平直棱锐利)
//   v6 陨铁: 弹道长椭�?+ 3陨石坑凹�?(锅形dents)
//   v7 熔岩�? 强分瓣团�?(三叶草式lobes+深沟�?
//   v8 暗星�? 棱�?尖刺�?(脊状高�?凸起, angular)
//   v9 焰星: 烧蚀�?�� (鼻部圆钝+尾部拉长收尖, 大气烧蚀形�??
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
                // ---- v0-3 flake占位 / v4 常�?冰雹: 深疙瘩皱缩团�?----
                float n1 = perlin.noise(nx * 2.0f, ny * 2.0f, nz * 2.0f);
                float n2 = perlin2.noise(nx * 4.5f, ny * 4.5f, nz * 4.5f);
                if (variant == 4) {
                    // 深lump: 低�?大起�?+ �??折谷 (�?冰块"�? 非微拉伸�?
                    float n3 = perlin3.noise(nx * 3.1f + 23.0f, ny * 3.1f, nz * 3.1f);
                    float crease = smoothF((fabsf(n3) - 0.22f) * 7.0f);      // 谷底锐化
                    float r = radius * (0.82f + 0.24f * n1 + 0.09f * n2)
                            - crease * radius * 0.10f;
                    float sx = 1.0f + n2 * 0.05f;
                    float sy = 0.92f + n1 * 0.06f;                            // 纵向压扁
                    float sz = 1.0f - n1 * 0.04f;
                    v.x = r * nx * sx; v.y = r * ny * sy; v.z = r * nz * sz;
                } else {
                    // flake占位�?(VS billboard不�?mesh顶点)
                    float r = radius * (0.88f + 0.10f * n1 + 0.05f * n2);
                    v.x = r * nx; v.y = r * ny * 0.94f; v.z = r * nz;
                }
            } else if (variant == 5) {
                // ---- v5 玄幻冰雹: �?��双锥宝石晶簇 (真刻�? ----
                // �?��: 正六边形 (r = apothem/cos(fold60θ) �?面平�?;
                // 纵向: �??棱柱 + 两�?锥形收尖 (双锥p 分�?线�?? 棱锐�?;
                float PI3 = PI / 3.0f;
                float a6 = theta;
                a6 = fmodf(a6, TAU); if (a6 < 0) a6 += TAU;
                a6 = fmodf(a6, PI3);
                if (a6 > PI3 * 0.5f) a6 = PI3 - a6;
                float apothem = radius * 0.78f;
                float hexR = apothem / cosf(a6);                              // fold∈[0,π/6]
                // 双锥纵向�?��: |sinφ|<0.38 线�?�收�?(保留�?��晶尖刻面)
                float vert = clampF01(fabsf(sp) / 0.38f);
                vert = vert * vert * (3.0f - 2.0f * vert) * 0.35f + vert * 0.65f;
                float facetN = perlin.noise(nx * 8.0f, ny * 8.0f, nz * 8.0f);
                float r = hexR * (0.06f + 0.94f * vert) * (1.0f + facetN * 0.015f);
                v.x = r * ct;
                v.y = radius * 1.28f * cp * (0.62f + 0.38f * vert);           // c轴拉长晶�?
                v.z = r * st;
            } else {
                // ---- 陨石家族 v6-9: 四�?�?��不同�?�� (同拓扑参数化) ----
                float n1 = perlin.noise(nx * 2.3f, ny * 2.3f, nz * 2.3f);
                float n2 = perlin2.noise(nx * 5.0f, ny * 5.0f, nz * 5.0f);
                float ridge = fabsf(perlin3.noise(nx * 3.0f + 17.0f, ny * 3.0f, nz * 3.0f));
                float groove = smoothF((ridge - 0.28f) * 9.0f);               // 锐利熔流�?
                float ex, ez;
                rollAxis(nx, nz, ex, ez);
                float r;
                if (variant == 6) {
                    // 陨铁: 弹道长椭�?+ 锅形陨石坑�? (固定方向dents)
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
                    r -= radius * 0.22f * clampF01(dent);                     // �?径向凹陷
                } else if (variant == 7) {
                    // 熔岩�? 强分瓣三叶团�?�?低�?lump极化 + 深沟
                    float lobe = perlin.noise(nx * 1.35f + 41.0f, ny * 1.35f, nz * 1.35f);
                    float lobed = smoothF((lobe + 0.25f) * 2.2f);             // 0..1 分瓣�?
                    r = radius * (0.66f + 0.34f * lobed) + radius * 0.08f * n2;
                    r -= groove * radius * 0.16f;
                } else if (variant == 8) {
                    // 暗星�? 棱�?尖刺�?�?脊状高�?凸起 (1-|n| ridged)
                    float spikes = 1.0f - fabsf(perlin.noise(nx * 4.2f + 7.0f, ny * 4.2f, nz * 4.2f)) * 2.0f;
                    float spikes2 = 1.0f - fabsf(perlin2.noise(nx * 6.5f, ny * 6.5f, nz * 6.5f)) * 2.0f;
                    r = radius * (0.74f + 0.10f * n1)
                      + radius * 0.20f * powf(clampF01(spikes), 2.0f)
                      + radius * 0.10f * powf(clampF01(spikes2), 3.0f);
                } else {
                    // 焰星: 烧蚀�?�� �?鼻部(+ny)圆钝, 尾部(-ny)拉长收尖
                    // 径向�?ny收窄 + 尾向位移堆料 �?经典流星体形�?
                    float tailK = clampF01(-ny);                              // 0头→1�?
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
    // 面积加权�?���?(同generateHailMesh)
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
// 通用四边�?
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
// 胶囊�?(雨滴) �?�?Y �?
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



// 体积粒子包围盒代�?(仅作 raymarch �? 不是实体外�?)
ParticleMesh generateVolumeBoxMesh() {
    return generateVolumeBoxMeshSubdiv(1);
}

// subdiv>=1: 每面细分�?subdiv×subdiv 四边�?�?提高 FS 采样分辨�?(水波防像素块)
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
// 昆虫模型: 3D�?��(�?�?�?触�?) + 4片翅�?面片
// 每�?variant生成�?��的mesh (不同�?��比例/翅膀形状/大小)
// 10种昆�?��并到 slot[16] �? 每�?顶点数相�?
// ============================================================================
struct InsectParams {
    float bodyLen;    float bodyHeadR;  float bodyThoraxR; float bodyAbdomenR;
    float foreWingLen; float foreWingWid; float hindWingLen; float hindWingWid;
    float antLen;
    int   bodySeg, bodyRings, wingSubX, wingSubY;
    float bodyAspect;  // �?��纵横�? >1=细长(蜻蜓), <1=粗短(甲虫)
    float bodyCurve;   // �?���?���? 蜜蜂�?��, 蜻蜓�?
    float foreRootOff; // v32: 前翅根部Y偏移 (相�?bodyWaistY)
    float hindRootOff; // v32: 后翅根部Y偏移 (相�?bodyWaistY)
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
// widMul: 0~1, 控制翅膀在每�?���?��宽度比例 (0=无翅, 1=满�?)
// 基于真实昆虫翅膀形状特征, 但保持sin曲线骨架�?��边缘收窄
// t: 0=翅根 �?1=翅尖
struct WingProf { float widMul; float leadShift; float trailShift; float lengthMul; };

static WingProf getWingProfile(int variant, bool isHind, float t) {
    WingProf wp = {1.0f, 0.0f, 0.0f, 1.0f};
    // v10c: mesh�?��用sin曲线, 与texture alpha配合定义翅膀形状
    // 翅根窄→�??�?宽→翅尖收窄 (sin(t*π)骨架)
    switch (variant) {
        case 0: // �?��: 宽大圆翅
            wp.widMul = sinf(t * 3.14159f * 0.92f) * (1.0f - t * 0.08f);
            break;
        case 1: // 凤蝶: 前翅三�?, 后翅尾突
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
        case 4: // 蜜蜂: �?��窄翅
            wp.widMul = sinf(t * 3.14159f * 1.05f) * (1.0f - t * 0.05f) * 0.75f;
            break;
        case 5: // 甲虫: 鞘翅�?��
            wp.widMul = sinf(t * 3.14159f * 0.80f) * 0.92f;
            if (t > 0.85f) wp.widMul *= (1.0f - (t - 0.85f) / 0.15f * 0.6f);
            break;
        case 6: // 蜻蜓: 细长
            wp.widMul = sinf(t * 3.14159f * 0.85f) * (0.50f + 0.50f * (1.0f - t * 0.15f));
            break;
        case 7: // 豆�?: 更细
            wp.widMul = sinf(t * 3.14159f * 0.88f) * 0.40f;
            break;
        case 8: // �?���? 大翅
            wp.widMul = sinf(t * 3.14159f * 0.92f) * (1.0f - t * 0.08f);
            break;
        case 9: // 小精�? 瓣状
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

    // === �?��: 沿Y轴三段封�?��面�? (头球/胸粗/腹锥 �?明显形�?�区�? ===
    // �?求来�? 昆虫�?���?要头/�?腹三段明显区�? 体现物�?特征
    // 坐标�? 当前Mesh空间 �?X=�?��宽度, Y=�?��纵轴(+Y=头部), Z=�?��深度(腹部厚度)
    //         �?��圆参数化: X=r*cos(a), Z=r*sin(a)*bodyFlatZ
    // === 3段式�?��: 头球+胸球+尾胶囊体 ===
    // 规格严格按�?主指�?
    //   头部: 球形 半径R1=bodyHeadR
    //   胸部: 球形 半径R2=bodyThoraxR
    //   尾部: 胶囊�?半径R3=bodyAbdomenR 长度按ini bodyLen
    //   头胸交错深度=R1, 胸腹交错深度=R2
    
    const float R1 = ip.bodyHeadR;       // 头部半径
    const float R2 = ip.bodyThoraxR;     // 胸部半径
    const float R3 = ip.bodyAbdomenR;    // 腹部半径

    // Y轴关�?���?(供bodyRadius和后�?���?�?翅膀代码使用)
    const float bodyHeadY  = ip.bodyLen;           // 头顶

    // 头球�?��: 头顶在bodyHeadY, 球心下移R1
    float headCY = bodyHeadY - R1;
    // 头胸交错深度=min(R1,R2)/2 �?球心�?R1+R2-min(R1,R2)/2
    float headThoraxOverlap = std::min(R1, R2) * 0.5f;
    float thoraxCY = headCY - (R1 + R2 - headThoraxOverlap);
    // 胸腹交错深度=min(R2,R3)/2 �?胶囊体前�?��入胸球内min(R2,R3)/2
    float thoraxAbdOverlap = std::min(R2, R3) * 0.5f;
    float abdTopY = thoraxCY + thoraxAbdOverlap;  // 胶囊体前端Y

    // 腹部胶囊体长�? 优先从INI配置读取
    auto& _icfg0 = InsectConfigManager::instance();
    float abdLenCfg = _icfg0.get(variant).bodyAbdomenLen;
    const float bodyTailY = (abdLenCfg > 0.0f) ? (abdTopY - abdLenCfg) : (-ip.bodyLen * 0.72f);

    // 颈部和腰部位�?(供触�?�?翅膀代码使用)
    const float bodyNeckY  = headCY;   // 头胸交界 �?头球�?��
    const float bodyWaistY = thoraxCY; // 胸腹交界 �?胸球�?��

    
    auto bodyRadius = [&](float y) -> float {
        // === 头球 ===
        float dyH = y - headCY;
        float headR = (fabsf(dyH) < R1) ? sqrtf(R1*R1 - dyH*dyH) : 0.0f;
        
        // === 胸球 ===
        float dyT = y - thoraxCY;
        float thoraxR = (fabsf(dyT) < R2) ? sqrtf(R2*R2 - dyT*dyT) : 0.0f;
        
        // === 腹部胶囊�?===
        // Y�? �?�? �?�? abdTopY=前�?(�?, bodyTailY=尾尖(�?
        // 前�?半球�?��: abdTopY (在胸球内交错)
        // 尾�?半球�?��: bodyTailY + backR
        // 圆柱�? 在前�?��球中心和尾�?半球�?��之间
        float frontR = (_icfg0.get(variant).bodyAbdomenFrontR > 0.0f) ? _icfg0.get(variant).bodyAbdomenFrontR : R3;
        float backR  = (_icfg0.get(variant).bodyAbdomenBackR > 0.0f) ? _icfg0.get(variant).bodyAbdomenBackR : R3 * 0.4f;
        
        float frontCenterY = abdTopY;              // 前�?半球�?��
        float backCenterY  = bodyTailY + backR;    // 尾�?半球�?��
        
        float abdR = 0.0f;
        if (y <= frontCenterY && y >= backCenterY) {
            // 圆柱�? y在两�?��球中心之�? 半径线�?�渐�?
            float t = (frontCenterY - y) / (frontCenterY - backCenterY + 1e-5f); // 0=前�? 1=尾�?
            abdR = frontR + (backR - frontR) * t;
        } else if (y > frontCenterY && y < frontCenterY + frontR) {
            // 前�?半球: y在frontCenterY上方(头部方向), 球心=frontCenterY, 半径=frontR
            float dy = y - frontCenterY;
            abdR = sqrtf(std::max(0.0f, frontR*frontR - dy*dy));
        } else if (y < backCenterY && y > backCenterY - backR) {
            // 尾�?半球: y在backCenterY下方(尾部方向), 球心=backCenterY, 半径=backR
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
        // �?��纵横�? 头部球形(Z不压�?, 胸腹部可略扁
        float yMid = (y0 + y1) * 0.5f;
        float bodyFlatZ;
        if (yMid >= bodyNeckY) {
            bodyFlatZ = 1.0f;  // 头部: 完整球形
        } else {
            bodyFlatZ = 1.0f / ip.bodyAspect;  // 胸腹�? �?��
        }
        // �?���?��(蜜蜂): Y偏移随t变化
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

    // === 触�? (粗细从INI配置读取) ===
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
            // �??膨大 (凤蝶球杆状触�?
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

    // === 6条腿: 3�? 胸部附着, 膝关节弯�? 细锥�?===
    // v20: 缩短腿长30%+加粗50% (消除鹤蝇�?
    {
        const float legR0 = 0.010f * 2.6316f;   // v20: 腿根部加�?(�?.007)
        const float legLen = ip.bodyThoraxR * 1.5f; // v20: 缩短腿长 (�?.2)
        // 3对腿的附�?Y位置 (前足靠头, 后足靠腹)
        float legYs[3] = {
            bodyNeckY - (bodyNeckY - bodyWaistY) * 0.25f,  // 前足
            bodyWaistY + (bodyNeckY - bodyWaistY) * 0.10f,  // �?��
            bodyWaistY - (bodyWaistY - bodyTailY) * 0.10f    // 后足
        };
        // 每�?腿的伸展角度 (Z方向, 向�?向下, 加大X方向展开)
        float legAngles[3] = { 0.4f, 0.0f, -0.4f }; // 前足前伸, 后足后伸
        for (int pair = 0; pair < 3; pair++) {
            float legY = legYs[pair];
            float legA = legAngles[pair];
            for (int side = 0; side < 2; side++) {
                float dirX = (side == 0) ? -1.0f : 1.0f;
                // 腿分两�?: 股节(向下�? + �?��(向下�? 膝关节弯�?
                float femurLen = legLen * 0.55f;
                float tibiaLen = legLen * 0.45f;
                // 股节方向: X向�?, Z向下, Y略偏�?
                float femurEndX = dirX * (ip.bodyThoraxR + femurLen * 0.6f);
                float femurEndZ = -femurLen * 0.4f;
                float femurEndY = legY - femurLen * 0.15f + legA * femurLen * 0.3f;
                // �?��方向: 从膝部向更下�?略向�?(膝关节弯�?
                float tibiaEndX = femurEndX + dirX * tibiaLen * 0.10f;
                float tibiaEndZ = femurEndZ - tibiaLen * 0.6f;
                float tibiaEndY = femurEndY - tibiaLen * 0.25f;
                // 股节: 6面锥�?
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
                    // �?��: 从膝到足�?(更细)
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

    // === 复眼: 头部两侧半球 (UV=4.0: FS复眼阈�?? ===
    {
        // 眼睛半径: 优先从INI配置读取, 否则按物种自�?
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
        // 眼球�?��在头部侧前方45�? X方向(�?+Y方向(�?各偏�?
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
                    // 完整半球, 极轴朝侧前方(眼球�?��已偏移到侧前�?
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

    // === 翅膀: per-variant�?��profile ===
    // v32: per-species翅膀Y偏移 (凤蝶验证正确的�?�保�? 其他物�?�?��)
    const float foreRootY = bodyWaistY + ip.foreRootOff;
    const float hindRootY = bodyWaistY + ip.hindRootOff;

    // v20c: 翅膀改为2三�?形大面片 (消除wingSubX分�?产生的竖条纹)
    // v29d: 3D曲面翅膀 �?细分网格 + �?���?amber
    // 翅膀�?��膜但不是绝�?平面: 翅根厚→翅尖�? �?���?��
    // === 翅膀: 平坦单层双面面片 ===
    // �?求来�? 风主要求翅膀必须�?��坦�?�单层�?�双面面�?
    //   - 平坦: Z=zOffset(常量), 无camber弧度
    //   - 单层: �?��成一组三角形(不需要�?反面几何)
    //   - 双面: 通过shader的双面光�?abs(dot(N,V)))实现
    // 数据来源: dirX=±1(�?�?, rootY=翅根Y坐标, wingLen=翅长, wingWid=翅�?
    //           uvBase=UV起�?, zOffset=Z偏移(前翅0, 后翅0)
    // 原理: 当前坐标�?�?X=翅长(左右), Y=翅�?(沿身体前�?, Z=翅膀法线
    //       翅膀在XY平面展开, 法线=(0,0,1), Z恒定
    // 正确�? 8×4网格细分�?��flap�?��时有足�?顶点变形
    //         顶点格式: (x, y, z, u, v, nx, ny, nz)
    auto addWing = [&](float dirX, float rootY, float wingLen, float wingWid,
                       int subX, int subY, float uvBase, bool isHind, float zOffset) {
        // v35: 翅根偏移到胸部�?�?/4�? 露出�?��大部�?
        float wingRootOff = ip.bodyThoraxR * 0.75f;
        float x0 = dirX * wingRootOff, x1 = dirX * (wingRootOff + wingLen * 1.1f);
        float halfWid = wingWid * 0.55f;
        float u0 = uvBase, u1 = uvBase + 1.0f;
        // v37: 翅膀=2三�?形平�?(4顶点). 形状完全由FS alpha/discard控制
        // 风主指示: 平面翅膀不需要细�? 多三角形反�?�产生弯曲�?觉假�?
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

    // v34: 先添加后�?先画→�?覆盖), 后添加前�?后画→�?盖后�?
    // blend=premultiplied alpha: 后画的�?盖先画的 �?前翅在后翅之�?
    const float foreZ = 0.0f;
    const float hindZ = 0.0f;
    addWing(-1, hindRootY, ip.hindWingLen, ip.hindWingWid, ip.wingSubX, ip.wingSubY, 1.0f, true, hindZ);
    addWing(+1, hindRootY, ip.hindWingLen, ip.hindWingWid, ip.wingSubX, ip.wingSubY, 1.0f, true, hindZ);
    addWing(-1, foreRootY, ip.foreWingLen, ip.foreWingWid, ip.wingSubX, ip.wingSubY, 0.0f, false, foreZ);
    addWing(+1, foreRootY, ip.foreWingLen, ip.foreWingWid, ip.wingSubX, ip.wingSubY, 0.0f, false, foreZ);


    m.textureIndex = 0;

    // === 坐标系交�? �?x,y,z) �?�?x,z,-y) ===
    // 图片坐标�? X+�? Y+�? Z+出屏�?�?, Z-进屏�?�?
    // 新Mesh: X=翅长(左右), Y=翅法�?上下/�?, Z=�?��纵轴(�?-Z远方)
    // 翅膀法线(0,0,1)�?0,1,0): Y+�?背部朝天 �?
    // �?���?+Y)→Z=-Y=-Z方向: 头朝远方(进屏�? �?
    // 平�?(camPitch=0): 翅膀XZ水平�? 从侧面看到上下扇�?�?
    // �??(camPitch=+90°绕X): 翅法�?0,1,0)�?0,0,1)=+Z朝相�?�?看背�?�?
    //   �?0,0,-1)�?0,1,0)=+Y上方 �?头朝远方(上方) �?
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
// #1679 generateBirdMesh �?飞鸟模型
// 翅膀跟昆�?���? 左右各两片平面四边形, 外形完全由贴�?alpha 决定
// (细分网格会跟贴图对不�? 看起来像两块�?.
//
// 坐标�?(生成�? 与昆�?���? 之后统一交换到渲染坐标系):
//   X=左右(翅展), Y=�?��纵轴(+Y=�?, Z=上下(�?
// 交换�?渲染): X=翅展, Y=�?�?, Z=�?��纵轴(�?-Z)
//
// UV编码 (u区间区分部件, VS/FS按区间路�?�?不可改区�?:
//   [0,1)=翅内�?(v: 0=后缘 1=前缘; 贴图 TEX_FLY_BASE+variant)
//   [1,2)=翅�?�?
//   [2,3)=尾羽 (程序化着�?
//   [3,4)=头�?+�? (3.1�?/ 3.5�?/ 3.8-3.9�?
//   [4,5)=�?�� (v: 沿身�?0=头�? 1=尾�?)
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

    // 10种独立几�?(拓扑相同�?�?vert 数一�? 才能和昆�?��样按 variant 偏移).
    // 颈必须比胸细、比头细, 并且够长, 16行俯视才能看见一�?��子�?�不�?��直接撞胸.
    struct BirdSpec {
        float bodyLen, bodyR, headR, neckLen, neckR0, neckR1, neckCurve, beakLen;
        float tailLen, tailSpread, tailFork;
        float wingLen, wingWid, rootYFrac, chestPeak;
    };
    // 与昆�?���? 矩形面片 X=长度(翅根→尖) Y=宽度(沿身体前�?. 基准�?.56 �?.21.
    // 脖子长度相�? bodyLen. �?��名的项保持上�?�?
    static const BirdSpec kBird[10] = {
        // body  R    head  neckL  nR0    nR1    curve  beak   tailL  spread fork   wingL  wingW  rootY  chest
        {0.40f,0.125f,0.052f,0.040f,0.026f,0.020f,0.00f,0.042f, 0.15f,0.14f,0.15f, 0.840f,0.252f,0.76f,0.38f}, // �? �?.1 �?.2 �?.5
        {0.28f,0.065f,0.036f,0.028f,0.016f,0.012f,0.00f,0.030f, 0.30f,0.17f,1.00f, 0.728f,0.126f,0.80f,0.30f}, // �?�?.1 �?.6 �?.3
        {0.50f,0.155f,0.068f,0.130f,0.038f,0.030f,0.00f,0.078f, 0.20f,0.22f,0.05f, 1.120f,0.420f,0.74f,0.40f}, // �?�? �?
        {0.54f,0.112f,0.048f,0.270f,0.024f,0.018f,0.02f,0.055f, 0.14f,0.12f,0.10f, 1.008f,0.315f,0.72f,0.42f}, // �?�?.5 �?.5 �?.8
        {0.34f,0.092f,0.040f,0.408f,0.022f,0.016f,0.03f,0.070f, 0.11f,0.10f,0.08f, 0.952f,0.357f,0.78f,0.40f}, // �?�?.2 �?.7 �?.7
        {0.42f,0.118f,0.050f,0.084f,0.026f,0.020f,0.00f,0.040f, 0.17f,0.18f,0.22f, 0.672f,0.252f,0.75f,0.36f}, // �?�?.2 �?.2 �?.2
        {0.40f,0.125f,0.052f,0.040f,0.026f,0.020f,0.00f,0.042f, 0.15f,0.14f,0.15f, 0.840f,0.252f,0.76f,0.38f}, // �?�?
        {0.54f,0.112f,0.048f,0.270f,0.024f,0.018f,0.02f,0.055f, 0.14f,0.12f,0.10f, 1.008f,0.315f,0.72f,0.42f}, // 雁阵
        {0.36f,0.100f,0.044f,0.090f,0.022f,0.016f,0.00f,0.052f, 0.14f,0.11f,0.12f, 0.840f,0.420f,0.76f,0.36f}, // 海鸥 �?.25 �? �?.5
        {0.32f,0.105f,0.038f,0.384f,0.018f,0.014f,0.09f,0.078f, 0.10f,0.09f,0.05f, 1.120f,0.168f,0.78f,0.40f}, // �?���?�?.2 �?.8 �?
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
        // 头�?接到细�?, 胸鼓�? 尾�?�? 头�?如果仍是 0.7*bodyR, 脖子会�?胸并�?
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

    // === �?��纺锤: 背腹略扁 ===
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

    // === 头�?: 8段细�?(拓扑固定) + 头球 + �? 颈比胸细, 头接到最后一�? ===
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

    // === 尾羽: 5�?(拓扑固定). fork=1 外长�?��=燕叉�? fork=0 等长扇尾. ===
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

    // === 翅膀: 与昆�?���? 每侧�?外两片共面矩�? 外形交给贴图 alpha. ===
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

    // === 坐标系交�?(与昆�?���?: old(x,y,z) �?new(x,z,-y) ===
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

        // �?? ASCII: �?��三�?�?(�?��边会看起来像散点, 等于没看)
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
// 鱼群mesh #1699R9n69 (风主钦定全部删除完全重写)
// 架构: 数据驱动真值表(7张标准图逐点重描) + 体表面函数 + 鳍根表面锚定
//   身体: 20环×12边超椭圆截面放样(极点环塌轴) 456tri
//   尾鳍: 8列×3行(根行锚定尾柄环体表面内沉贴体) 竖叉/水平月牙/鞭尾 42tri
//   背鳍 16tri + 胸鳍×2 24tri + 二背/臀/腹×4 32tri → 总570tri(≤1000 #8181)
// 所有鳍根顶点=体表面函数bodyPt()求值 → 鳍身脱节(#8234)结构性根除
// 坐标系: x=左右, y=体轴(头+), z=背腹(背+); 输出交换(x,y,z)→(x,z,-y)头朝-Z
// UV分区: u<1尾鳍 [1,2)背鳍 [2,3)胸鳍 [3,4)腹/臀/二背 [4,5)身体(u=4+t)
//   vUV.y 身体=截面角(0背→1腹, 左右镜像); 鳍=弦向(0鳍根→1鳍尖)
// ============================================================================
ParticleMesh generateFishMesh(int variant) {
    variant = std::max(0, std::min(9, variant));
    ParticleMesh m;
    const float PI = 3.14159265f;

    auto pushTri = [&](uint16_t a, uint16_t b, uint16_t c) {
        m.indices.push_back(a); m.indices.push_back(b); m.indices.push_back(c);
    };

    // ═══ 物种真值表(标准图逐点重描, 单位=len比例) ═══
    // back: 背缘z / belly: 腹缘z(负) / wid: 半宽 — t=0吻端→1尾柄末, 18点CR样条
    static const float kBack[10][18] = {
        // R9n69j: z×len比例bug根治后全表高度重标定(×[真实L/H÷修后L/H]): 白条群1.24/锦鲤1.45/鲑1.33/鲨1.31/鳐盘厚1.6/海豚1.37/鲸1.24
        {0.010f,0.025f,0.050f,0.079f,0.104f,0.115f,0.124f,0.128f,0.126f,0.120f,0.110f,0.098f,0.082f,0.063f,0.046f,0.035f,0.027f,0.022f},//0白条(L/H4.8 尖吻凹弧头)
        {0.020f,0.042f,0.082f,0.112f,0.134f,0.152f,0.162f,0.168f,0.168f,0.162f,0.152f,0.139f,0.122f,0.100f,0.080f,0.064f,0.054f,0.044f},//1锦鲤(R9n99f: 头段圆锥根除+i2/i3加高0.082/0.112=圆钝吻)
        {0.028f,0.030f,0.058f,0.086f,0.117f,0.132f,0.141f,0.145f,0.145f,0.141f,0.133f,0.122f,0.109f,0.092f,0.073f,0.059f,0.049f,0.043f},//2鲑(R9n99m: 吻端i0 0.008→0.028圆钝化=剑尖根治; R9n99j: i1/i2 0.030/0.058楔形钝化)
        {0.008f,0.020f,0.039f,0.069f,0.094f,0.108f,0.113f,0.116f,0.116f,0.110f,0.102f,0.092f,0.080f,0.066f,0.054f,0.044f,0.039f,0.037f},//3鲨(R9n99m14: 全表×0.85瘦身=胖圆透镜根治27%→22%体高dbg26腹缘下垂实证; 真大白鲨L/H4.2-4.5; 曾被//注释吞噬致[3..9]全错位特大bug)
        {0.059f,0.079f,0.101f,0.119f,0.130f,0.137f,0.141f,0.144f,0.144f,0.139f,0.128f,0.111f,0.092f,0.077f,0.070f,0.062f,0.056f,0.050f},//4鳐(R9n100m7: 盘厚压薄i1-i9×0.79[0.223→0.176len=13%盘宽, 真鳐盘厚≈10-12%盘宽; 旧=m3h拱顶25-30%L斜视角实测误标定=侧视香蕉/土豆观感根因]; 拱形保持缓升圆顶)
        {0.020f,0.048f,0.070f,0.092f,0.102f,0.126f,0.132f,0.130f,0.122f,0.116f,0.108f,0.100f,0.091f,0.079f,0.058f,0.047f,0.039f,0.033f},//5海豚(R9n102b: 头部回调瘦身i0/i1/i2/i3 0.030/0.062/0.082/0.098→0.020/0.048/0.070/0.092=吻突窄于额隆[细喙=海豚vs鲸头关键区别, 上轮0.030圆钝过读作鲸头]; R9n100m9体深峰前移保持)
        {0.044f,0.060f,0.074f,0.088f,0.106f,0.107f,0.116f,0.112f,0.115f,0.106f,0.103f,0.091f,0.084f,0.073f,0.062f,0.055f,0.050f,0.045f},//6鲸(R9n102: 全表×0.80瘦身=蓝鲸L/H4.4→5.5[whale2标准实拍L/W≈7, 折中5.5兼侧视whale1观感]; 头箱形×0.80保持)
        {0.017f,0.030f,0.056f,0.081f,0.104f,0.115f,0.123f,0.125f,0.124f,0.118f,0.109f,0.097f,0.082f,0.063f,0.046f,0.035f,0.029f,0.024f},//7小鱼群
        {0.016f,0.029f,0.055f,0.079f,0.103f,0.114f,0.122f,0.124f,0.123f,0.117f,0.108f,0.095f,0.081f,0.062f,0.046f,0.035f,0.029f,0.025f},//8大鱼群沙丁
        {0.022f,0.040f,0.056f,0.073f,0.086f,0.095f,0.103f,0.110f,0.107f,0.104f,0.097f,0.088f,0.070f,0.053f,0.044f,0.036f,0.030f,0.024f},//9海豚群(R9n102b: 吻突细化同步海豚0.030/0.050→0.022/0.040=细喙区别鲸头)
    };
    static const float kBelly[10][18] = {
        {-0.015f,-0.032f,-0.047f,-0.060f,-0.069f,-0.076f,-0.079f,-0.081f,-0.079f,-0.076f,-0.069f,-0.061f,-0.051f,-0.040f,-0.030f,-0.022f,-0.017f,-0.015f},//0(R9n69j×1.24)
        {-0.014f,-0.030f,-0.058f,-0.080f,-0.096f,-0.106f,-0.112f,-0.117f,-0.116f,-0.112f,-0.104f,-0.094f,-0.081f,-0.065f,-0.052f,-0.042f,-0.035f,-0.029f},//1锦鲤(R9n99f: 头段下颌同步圆钝)
        {-0.015f,-0.028f,-0.042f,-0.061f,-0.072f,-0.080f,-0.085f,-0.088f,-0.088f,-0.085f,-0.080f,-0.072f,-0.063f,-0.052f,-0.041f,-0.035f,-0.029f,-0.025f},//2鲑(R9n77: 前段抬平-0.015/-0.028/-0.042=下颌端突出感根治)
        {-0.020f,-0.037f,-0.054f,-0.065f,-0.072f,-0.076f,-0.079f,-0.081f,-0.081f,-0.078f,-0.073f,-0.066f,-0.057f,-0.048f,-0.039f,-0.035f,-0.032f,-0.030f},//3鲨(R9n99m14: ×0.8同步瘦身=腹缘下垂根治)
        {-0.008f,-0.020f,-0.028f,-0.034f,-0.038f,-0.040f,-0.040f,-0.040f,-0.040f,-0.038f,-0.033f,-0.029f,-0.026f,-0.022f,-0.020f,-0.020f,-0.016f,-0.016f},//4鳐(R9n100m3g: 腹缘收平-0.046→-0.040=背拱腹平真鳐侧影)
        {-0.010f,-0.022f,-0.020f,-0.030f,-0.033f,-0.048f,-0.053f,-0.052f,-0.050f,-0.047f,-0.043f,-0.038f,-0.031f,-0.025f,-0.021f,-0.017f,-0.014f,-0.010f},//5海豚(R9n102b: 下颌同步瘦身-0.016/-0.028→-0.010/-0.022=细喙配合)
        {-0.046f,-0.060f,-0.068f,-0.076f,-0.076f,-0.081f,-0.084f,-0.086f,-0.086f,-0.083f,-0.078f,-0.071f,-0.062f,-0.052f,-0.042f,-0.036f,-0.032f,-0.029f},//6鲸(R9n102: ×0.80瘦身同步)
        {-0.014f,-0.031f,-0.046f,-0.057f,-0.067f,-0.073f,-0.077f,-0.078f,-0.077f,-0.073f,-0.067f,-0.058f,-0.048f,-0.037f,-0.029f,-0.021f,-0.017f,-0.014f},//7(×1.24)
        {-0.014f,-0.030f,-0.045f,-0.056f,-0.066f,-0.072f,-0.076f,-0.077f,-0.076f,-0.072f,-0.066f,-0.057f,-0.047f,-0.037f,-0.029f,-0.021f,-0.017f,-0.015f},//8(×1.24)
        {-0.004f,-0.007f,-0.015f,-0.034f,-0.060f,-0.070f,-0.075f,-0.078f,-0.079f,-0.077f,-0.071f,-0.063f,-0.054f,-0.043f,-0.028f,-0.022f,-0.018f,-0.014f},//9海豚群(R9n100m3: ×0.85同步海豚瘦身)
    };
    static const float kWid[10][18] = {
        // R9n69z: kWid同样是"bug态目测绝对值"产物(×len后系统性过窄) — 俯视全宽/体长真值重标定:
        // 白条13%×2.1/锦鲤21%×2.7/鲑14%×2.4/鲨19%×1.6/鳐盘宽长比1.35×2.2/海豚19%×2.4/鲸24%×2.3/群同步
        {0.021f,0.071f,0.105f,0.122f,0.130f,0.127f,0.121f,0.113f,0.101f,0.088f,0.077f,0.067f,0.058f,0.050f,0.043f,0.038f,0.033f,0.029f},//0白条(R9n89b: i8-17单调缓降——i10>i11回升锯齿=身体波浪真因)
        {0.043f,0.113f,0.167f,0.194f,0.208f,0.204f,0.197f,0.186f,0.170f,0.152f,0.134f,0.118f,0.103f,0.090f,0.079f,0.070f,0.062f,0.055f},//1锦鲤(R9n89b单调化)
        {0.055f,0.067f,0.101f,0.125f,0.139f,0.135f,0.129f,0.119f,0.104f,0.092f,0.081f,0.071f,0.062f,0.054f,0.047f,0.042f,0.037f,0.033f},//2鲑(R9n99m: 吻宽i0 0.019→0.055圆钝吻=剑尖根治, 同步kBack[2]i0)
        {0.088f,0.141f,0.168f,0.182f,0.189f,0.190f,0.185f,0.177f,0.165f,0.149f,0.134f,0.120f,0.107f,0.095f,0.085f,0.076f,0.068f,0.061f},//3鲨(R9n89b单调化)
        {0.075f,0.520f,0.930f,1.180f,1.300f,1.338f,1.352f,1.350f,1.320f,1.220f,1.070f,0.900f,0.740f,0.545f,0.385f,0.270f,0.190f,0.125f},//4鳐(R9n100m7e: 前缘再直线化i1-i4 0.425/0.840/1.115/1.265→0.520/0.930/1.180/1.300[筝形前缘近直线, m5曲线=斜视角镰刀月牙观感])
        {0.042f,0.090f,0.140f,0.182f,0.190f,0.191f,0.189f,0.186f,0.180f,0.164f,0.148f,0.133f,0.118f,0.105f,0.093f,0.083f,0.074f,0.066f},//5海豚(R9n102b: 头宽0.055/0.105→0.042/0.090=细喙+额隆收窄)
        {0.117f,0.149f,0.159f,0.163f,0.169f,0.167f,0.163f,0.155f,0.142f,0.131f,0.121f,0.110f,0.100f,0.091f,0.082f,0.074f,0.066f,0.060f},//6鲸(R9n102: ×0.75瘦身=顶视L/W4.4→5.9趋whale2标准7; U形宽吻轮廓保持)
        {0.034f,0.078f,0.107f,0.124f,0.130f,0.127f,0.121f,0.113f,0.101f,0.088f,0.077f,0.067f,0.058f,0.050f,0.043f,0.038f,0.033f,0.029f},//7小鱼群(R9n89b单调化)
        {0.032f,0.076f,0.105f,0.122f,0.128f,0.125f,0.118f,0.111f,0.099f,0.086f,0.075f,0.065f,0.056f,0.048f,0.041f,0.036f,0.031f,0.027f},//8大鱼群沙丁(R9n89b单调化)
        {0.072f,0.132f,0.163f,0.182f,0.192f,0.191f,0.189f,0.186f,0.180f,0.163f,0.147f,0.131f,0.116f,0.103f,0.091f,0.081f,0.072f,0.064f},//9海豚群(R9n89b单调化)
    };
    // 鳍真值表: tMode尾型 0竖叉尾/1水平月牙/2鞭尾
    //   uLen上叶/lLen下叶(len) tSweep尾展后掠 tNotch中央叉深 tFan尾叶外翻扇系数
    //   (R9n100m3: 旧硬编码0.24全物种外翻=鲨俯视lateral fan三角板根因, 真鲨垂直尾
    //    俯视应细窄; 锦鲤软尾才需要大外翻)
    //   背鳍 dT0/dT1/dH/dSwp · 二背d2 · 臀a · 胸pT/pLen/pDrop/pOut(外展)/pBase(基座)
    //   · 腹vT/vLen
    struct Fins {
        int   tMode; float uLen, lLen, tSweep, tNotch, tFan;
        float dT0, dT1, dH, dSwp;
        float d2T0, d2T1, d2H;
        float aT0, aT1, aH;
        float pT, pLen, pDrop, pOut, pBase;
        float vT, vLen;
    };
    static const Fins kFin[10] = {
        //              tMode uLen  lLen  tSwp  tNch  tFan   dT0  dT1   dH   dSwp  d2T0 d2T1 d2H   aT0  aT1   aH    pT   pLen pDrop pOut  pBase vT   vLen
        {0, 0.200f,0.150f,0.075f,0.320f,0.10f,  0.32f,0.47f,0.058f,0.030f, 0.62f,0.66f,0.020f, 0.56f,0.62f,0.035f, 0.26f,0.085f,0.065f,0.055f,0.050f, 0.38f,0.055f},//0白条 叉尾(R9n78叉口变浅; R9n100m3胸鳍宽基座翼面)
        {0, 0.260f,0.260f,0.090f,0.000f,0.24f,  0.34f,0.50f,0.012f,0.080f, 0.00f,0.00f,0.000f, 0.00f,0.00f,0.000f, 0.24f,0.095f,0.070f,0.050f,0.060f, 0.36f,0.060f},//1锦鲤(R10i: uLen/lLen0.20→0.26=尾扇26%体长[真锦鲤尾25-30%体长, 旧0.20扇偏小拘谨])
        {0, 0.190f,0.150f,0.042f,0.300f,0.10f,  0.55f,0.68f,0.072f,0.025f, 0.80f,0.83f,0.022f, 0.74f,0.80f,0.050f, 0.22f,0.085f,0.060f,0.050f,0.055f, 0.36f,0.052f},//2鲑(R10i对照salmon标准图: uLen0.24→0.19/lLen0.20→0.15紧凑短圆叶+tSweep0.06→0.042圆钝+tNotch0.55→0.30浅V叉[notchD=0.55span=真鲑浅凹])
        {0, 0.400f,0.200f,0.060f,0.600f,0.06f,  0.30f,0.44f,0.220f,0.090f, 0.78f,0.84f,0.026f, 0.72f,0.78f,0.032f, 0.24f,0.200f,0.045f,0.110f,0.085f, 0.44f,0.055f},//3鲨(R10f对照shark1: uLen0.31→0.40上叶更长真鲨1/3体长后掠; 背鳍dH0.16→0.22更大+dT0/1 0.36/0.48→0.30/0.44靠前+dSwp0.09镰刀弯)
        {2, 0.850f,0.000f,0.000f,0.000f,0.00f,  0.10f,0.16f,0.008f,0.004f, 0.00f,0.00f,0.000f, 0.00f,0.00f,0.000f, 0.20f,0.000f,0.000f,0.000f,0.000f, 0.00f,0.000f},//4鳐 鞭尾(R9n100m5: uLen1.10→0.85=鞭长0.85盘长≈真鞭魟尾/盘宽比[渲染实测鞭:盘长2.1×过支配=顶部观感失衡根因])
        {1, 0.115f,0.115f,0.060f,0.085f,0.00f,  0.42f,0.50f,0.075f,0.085f, 0.00f,0.00f,0.000f, 0.00f,0.00f,0.000f, 0.27f,0.075f,0.100f,0.060f,0.095f, 0.00f,0.000f},//5海豚(R9n102b: 背鳍dSwp0.145→0.085=近直立[旧45°后掠=鲨鳍观感, 真宽吻前缘约55°直立+深凹后缘]; 胸鳍pLen0.085→0.075/pDrop0.075→0.100/pOut0.075→0.060=体侧下后方短垂[旧上扬大三角=鲨胸观感])
        {1, 0.130f,0.130f,0.070f,0.095f,0.00f,  0.78f,0.86f,0.022f,0.018f, 0.00f,0.00f,0.000f, 0.00f,0.00f,0.000f, 0.26f,0.130f,0.200f,0.060f,0.050f, 0.00f,0.000f},//6蓝鲸(R9n102: 尾幅0.28→0.130=总幅28%体长[whale2标准实拍≈22%, 旧56%=2.6×过大]; 胸鳍细窄桨/背鳍小圆钩保持)
        {0, 0.180f,0.140f,0.070f,0.420f,0.10f,  0.30f,0.45f,0.066f,0.028f, 0.60f,0.64f,0.019f, 0.54f,0.60f,0.033f, 0.26f,0.080f,0.060f,0.050f,0.048f, 0.38f,0.052f},//7小鱼群
        {0, 0.190f,0.145f,0.072f,0.440f,0.10f,  0.31f,0.46f,0.068f,0.029f, 0.61f,0.65f,0.020f, 0.55f,0.61f,0.034f, 0.26f,0.082f,0.062f,0.052f,0.050f, 0.38f,0.054f},//8大鱼群
        {1, 0.115f,0.115f,0.055f,0.080f,0.00f,  0.38f,0.46f,0.108f,0.060f, 0.00f,0.00f,0.000f, 0.00f,0.00f,0.000f, 0.26f,0.105f,0.095f,0.050f,0.068f, 0.00f,0.000f},//9海豚群(R9n102b: 背鳍dSwp0.085直立/胸鳍短垂同步海豚)
    };
    static const float kLen[10] = {0.34f,0.60f,0.80f,0.90f,0.48f,0.62f,0.94f,0.30f,0.36f,0.52f};// R9n100m5: 鳐0.40→0.48(盘在帧内存在感)
    const Fins& F = kFin[variant];
    const float len = kLen[variant];

    // ── Fritsch-Carlson单调三次插值(#R9n69): CR样条在头段凸增序列过冲振荡→
    //    截面centerZ/halfH交替跳动→法线振荡→竖条纹(dbg28实锤); FC保形无过冲 ──
    struct MonoSpline {
        float y[18]; float m[18];
        void init(const float* pts) {
            for (int i = 0; i < 18; i++) y[i] = pts[i];
            float d[17];
            for (int i = 0; i < 17; i++) d[i] = y[i + 1] - y[i];
            m[0] = d[0]; m[17] = d[16];
            for (int i = 1; i < 17; i++) {
                if (d[i - 1] * d[i] <= 0.0f) { m[i] = 0.0f; continue; }
                m[i] = (d[i - 1] + d[i]) * 0.5f;
                if (fabsf(d[i - 1]) < 1e-9f || fabsf(d[i]) < 1e-9f) { m[i] = 0.0f; continue; }
                float a = m[i] / d[i - 1], b = m[i] / d[i];
                float s = a * a + b * b;
                if (s > 9.0f) { float tt = 3.0f / sqrtf(s); m[i] = tt * d[i - 1]; }
            }
            if (fabsf(d[0]) > 1e-9f && fabsf(m[0]) > 3.0f * fabsf(d[0])) m[0] = 3.0f * d[0];
            if (fabsf(d[16]) > 1e-9f && fabsf(m[17]) > 3.0f * fabsf(d[16])) m[17] = 3.0f * d[16];
        }
        float eval(float u) const {
            if (u < 0.0f) u = 0.0f; if (u > 1.0f) u = 1.0f;
            float s = u * 17.0f;
            int i = (int)s; if (i > 16) i = 16;
            float f = s - (float)i;
            float t2 = f * f, t3 = t2 * f;
            float h00 = 2.0f * t3 - 3.0f * t2 + 1.0f;
            float h10 = t3 - 2.0f * t2 + f;
            float h01 = -2.0f * t3 + 3.0f * t2;
            float h11 = t3 - t2;
            return h00 * y[i] + h10 * m[i] + h01 * y[i + 1] + h11 * m[i + 1];
        }
    };
    // 惰性初始化: 10变体×3表
    static MonoSpline gMono[10][3];
    static bool gMonoInit[10] = {};
    if (!gMonoInit[variant]) {
        gMono[variant][0].init(kBack[variant]);
        gMono[variant][1].init(kBelly[variant]);
        gMono[variant][2].init(kWid[variant]);
        gMonoInit[variant] = true;
    }
    const MonoSpline& spB = gMono[variant][0];
    const MonoSpline& spV = gMono[variant][1];
    const MonoSpline& spW = gMono[variant][2];

    // ── 体表面函数 bodyPt: 骨架样条×超椭圆截面 (#R9n69核心) ──
    // t=0吻→1尾柄, θ=0背中→±π腹→2π背; sink=径向内沉比例(鳍根埋入体表消缝隙)
    // 鲸豚尾柄上翘(t>0.78 bendUp²): 侧影尾部上扬=真鲸豚剪影关键(#R9n69补回)
    auto bendUp = [&](float t) -> float {
        if (F.tMode != 1 || t <= 0.78f) return 0.0f;
        float k = (t - 0.78f) / 0.22f;
        return 0.055f * len * k * k;
    };
    auto bodyPt = [&](float t, float th, float sink) {
        float b = spB.eval(t), be = spV.eval(t);
        float cz = (b + be) * 0.5f;
        float hh = (b - be) * 0.5f;
        float hw = spW.eval(t) * 0.5f;
        // 截面丰满指数: R9n102c 0.86+0.10→0.95+0.08 — 旧<1.0亚椭圆=平顶方肩区
        // 解析法线恒定→斜视角uniform着色=背部"灰色矩形板"伪影(dbg25洋红无轮廓凸出
        // =纯着色实锤, 全鱼种通用); ≥0.95近椭圆消除平顶区, 极值宽度不变(pow(1,e)=1)
        float e = 0.95f + 0.08f * sinf(t * PI);
        if (F.tMode == 1 && t > 0.80f) e = 0.90f;
        float s = sinf(th), c = cosf(th);
        // #R9n69j(比例bug根治): kBack/kBelly/kWid均为len比例, z/x必须×len!
        // 旧px/pz直用比例数值=背腹/宽度不随体长缩放(白条L/H设计5.96渲染2.0,
        // 体小膨胀3×=钝头#8246真根因; 尾鳍zPole已×len身体未乘=不一致实锤)
        float px = len * hw * ((s < 0) ? -powf(-s, e) : powf(s, e)) * (1.0f - sink);
        float pz = len * (cz + hh * ((c < 0) ? -powf(-c, e) : powf(c, e)) * (1.0f - sink));
        struct V3 { float x, y, z; } P = { px, t * len + bendUp(t), pz };
        return P;
    };
    using V3 = decltype(bodyPt(0.f, 0.f, 0.f));

    // ═══ 1. 身体放样: 24环×16边 (j0吻极点, j23尾柄极点, 极点环塌轴; 768tri) ═══
    // 法线解析化: 中心差分求体表面真法线 — 网格棱线(周向22.5°差)在低光交替
    // 过零=竖条纹(dbg28实锤), 解析法线与网格剖分密度无关=根治
    const int NR = 24, NS = 16;
    std::vector<V3> bodyNrm((size_t)NR * NS);   // 解析法线暂存(焊接后回写)
    // R9n96: 放样终点t=1.0→0.995(极点=尾鳍颈行齐平) — 极点锥(t0.995-1.0)顶光
    // 高光=俯视"白色楔形"真因且遮挡下叶内侧(#8255白点终解)
    const float tEnd = 0.995f;
    for (int j = 0; j < NR; j++) {
        float t;
        if (j == 0) t = 0.0f;
        else if (j == NR - 1) t = tEnd;
        else {
            // R9n71: 头段9环加密(原pow1.12头段仅4环, 瓶吻0.030/0.048/0.085台阶被FC平均=江豚头)
            // 前40%环数覆盖t0.02-0.16(吻突+额隆两级结构分辨率翻倍), tri数不变
            float tj = (float)(j - 1) / (float)(NR - 2);
            if (tj < 0.40f) t = 0.02f + 0.14f * powf(tj / 0.40f, 1.15f);
            else {
                // R9n97: 尾段显式环位 — 旧幂1.02近均匀分布末环t0.911→极点0.995
                // 跳0.084len(bendUp后0.12len轴向)=无环长锥面, 顶光下灰白楔形渐变
                // =俯视"白色楔形节点"真身(#8255, 极点前移/贴体/深埋均无效实锤);
                // 中段压缩+尾段间隔递减(0.06→0.055)=渐细锥面法线连续无灰楔
                static const float tTail[13] = { 0.16f,0.22f,0.28f,0.34f,0.40f,0.46f,
                                                 0.52f,0.60f,0.68f,0.76f,0.83f,0.89f,0.945f };
                t = tTail[j - 10];
            }
        }
        for (int i = 0; i < NS; i++) {
            float th = (float)i / (float)NS * 2.0f * PI;
            V3 P = bodyPt(t, th, 0.0f);
            float xx = P.x, zz = P.z;
            float back0 = spB.eval(0.0f), belly0 = spV.eval(0.0f);
            float back1 = spB.eval(1.0f), belly1 = spV.eval(1.0f);
            if (j == 0)      { xx = 0.0f; zz = len * ((back0 + belly0) * 0.5f + (back0 - belly0) * 0.5f * 0.04f); } // 吻极点(R9n69l: 偏背0.10→0.04 上下颌错位V形裂口根治#海豚10分)
            if (j == NR - 1) { xx = 0.0f; zz = len * (back1 + belly1) * 0.5f; }        // 尾柄极点(R9n69j ×len)
            // 解析法线: n = normalize(dP/dt × dP/dθ) 中心差分
            float eT = 0.004f, eH = 0.05f;
            V3 Pt = bodyPt(t + eT, th, 0.0f), Pb = bodyPt(t - eT, th, 0.0f);
            V3 Ph = bodyPt(t, th + eH, 0.0f), Pv = bodyPt(t, th - eH, 0.0f);
            float dtx = Pt.x - Pb.x, dty = Pt.y - Pb.y, dtz = Pt.z - Pb.z;
            float dpx = Ph.x - Pv.x, dpy = Ph.y - Pv.y, dpz = Ph.z - Pv.z;
            float nx0 = dpy * dtz - dpz * dty;
            float ny0 = dpz * dtx - dpx * dtz;
            float nz0 = dpx * dty - dpy * dtx;
            float nl0 = sqrtf(nx0 * nx0 + ny0 * ny0 + nz0 * nz0);
            if (nl0 > 1e-8f) { nx0 /= nl0; ny0 /= nl0; nz0 /= nl0; }
            bodyNrm[(size_t)j * NS + i] = V3{ nx0, ny0, nz0 };
            m.vertices.push_back({xx, P.y, zz, 4.0f + t, (1.0f - cosf(th)) * 0.5f, nx0, ny0, nz0});
        }
    }
    const uint16_t bodyBase = 0;
    for (int j = 0; j < NR - 1; j++)
        for (int i = 0; i < NS; i++) {
            uint16_t a = bodyBase + j * NS + i;
            uint16_t b = bodyBase + j * NS + (i + 1) % NS;
            uint16_t c2 = a + NS;
            uint16_t d = b + NS;
            pushTri(a, c2, d);
            pushTri(a, d, b);
        }

    // ═══ 通用鳍面: nCol列×3行(根行sink锚定体表面) 弦向v 0根→1尖 ═══
    // R9n99i3: yFull=true时中带y用几何中点(胸鳍叶宽=叶尖弧一半; 旧0.6系数把
    //          中带pinch向根=弯刀宽/长仅13%真宽吻45-55%实锤15:12图)
    auto finGrid = [&](int nCol, float uTag0, float uTag1,
                       const std::vector<V3>& roots, const std::vector<V3>& tips,
                       float midBlend, bool yFull = false) {
        const uint16_t base = (uint16_t)m.vertices.size();
        float yk = yFull ? 1.0f : 0.6f;
        for (int i = 0; i < nCol; i++) {
            float fc = (nCol > 1) ? (float)i / (float)(nCol - 1) : 0.0f;
            V3 R = roots[i];
            V3 T = tips[i];
            V3 Mv{ R.x * (1.0f - midBlend) + T.x * midBlend,
                   R.y * (1.0f - midBlend * yk) + T.y * midBlend * yk,
                   R.z * (1.0f - midBlend) + T.z * midBlend };
            float vs[3] = { 0.0f, 0.55f, 1.0f };
            V3 rows[3] = { R, Mv, T };
            float uu = uTag0 + (uTag1 - uTag0) * fc;
            for (int r = 0; r < 3; r++)
                m.vertices.push_back({rows[r].x, rows[r].y, rows[r].z, uu, vs[r], 0.f, 0.f, 0.f});
        }
        for (int i = 0; i < nCol - 1; i++)
            for (int r = 0; r < 2; r++) {
                uint16_t a = base + i * 3 + r;
                uint16_t b = base + (i + 1) * 3 + r;
                uint16_t c = a + 1;
                uint16_t d = b + 1;
                pushTri(a, b, d);
                pushTri(a, d, c);
            }
    };

    // ═══ 2. 尾鳍: 16列×5行 根行+根颈行锚定体表面(#8234/#8255根治) ═══
    {
        std::vector<V3> roots(16), necks(16), tips(16);
        std::vector<V3> tipLE(16), tipTE(16);   // R9n98: 月牙双轮廓带(前缘LE/后缘TE)
        std::vector<float> wdCol(16, 0.0f);     // R9n100m3f: 鞭尾每列半径(圆截面行用)
        // R9n96: 尾柄终点0.995(与放样终点/颈行齐平)
        float back1 = spB.eval(0.995f), belly1 = spV.eval(0.995f);
        float zPole = (back1 + belly1) * 0.5f * len;
        float yPole = 0.995f * len + bendUp(0.995f);
        // #R9n69: 月牙尾11°挥动相姿态 — 纯水平叶侧视=薄边铁丝鞭(旧#R9n66n教训),
        // 11°下挥侧视弦向轮廓可见+俯视cos11°=0.98月牙保留(18°实锤过垂成断尾钩)
        // R9n76: tailTilt整体旋转取消(0.62rad实锤: ①根部绕极点旋转35.5°与尾柄脱开
        // =白缝/断裂根因 ②俯视月牙投影被斜置毁形) → 叶面下垂由T.z梯度承担(侧视
        // 弦向可见性), 根部保持体表锚定=衔接无缝+俯视月牙全幅
        const float tailTilt = 0.0f;
        const float tcy = cosf(tailTilt), tsy = sinf(tailTilt);
        // (R10f: 旧aTab8/rTab8极坐标扇表+roundTail圆尾表已删 — 竖叉尾改双叶
        //  LE/TE贝塞尔轮廓拓扑, 无扇辐条/角度表; 历史见git R9n102c前版本)
        for (int s = 0; s < 16; s++) {
            float fs = (float)s / 15.0f;
            float thSpan = (F.tMode == 1) ? 1.35f : 1.40f;          // R9n76: 竖叉尾根θ展布1.05→1.40(尾柄上下缘全覆盖=衔接区加宽)
            // R10f(A1"抹布尾"根治): 竖叉尾双叶条带 — 上叶(s<8)根沿体表背侧半环
            // θ 0→+1.40, 下叶 0→-1.40 (旧16列全环扫描配合扇辐条尖端=两套角度系统
            // 映射不一致的折叠源); tMode1/2保持旧全环
            float thS;
            if (F.tMode == 0) {
                int   leafS = (s < 8) ? s : s - 8;
                float fLr = (float)leafS / 7.0f;
                thS = ((s < 8) ? 1.0f : -1.0f) * fLr * thSpan;
            } else {
                thS = thSpan - fs * thSpan * 2.0f;
            }
            // R9n86d: 根行t0.955→0.97/颈行0.985→0.995 — 尾柄极点锥与叶面之间的
            // 暴露缝压缩(白点观感#8255余留) + 根锚定更靠尾=尾鳍-尾柄过渡加宽
            // R9n88: 根行sink0.45→0.70深埋(根行环与体表交线的顶光高光白横带根治)
            V3 R = bodyPt(0.970f, thS, 0.70f);
            R.y -= 0.004f * len;
            roots[s] = R;
            necks[s] = bodyPt(0.995f, thS, 0.0f);   // R9n96: sink0.60→0.0贴体表面(叶面直接从体表伸出=楔形暴露白点根治)
            V3 T;
            if (F.tMode == 0) {
                // R10f(A1风主#8039"尾鳍像抹布"根治): 竖叉尾双叶条带 — 每叶8列
                // 独立闭合(上叶s<8 / 下叶s≥8), LE前缘/TE后缘反向参数化:
                //   LE: 尾柄背/腹缘(fL=0) → 叶尖(fL=1)  后掠直线微凸
                //   TE: 叶尖(fL=1) → 叉口底(fL=0)       凹弧后缘+V叉口
                // 旧aTab8极坐标扇辐条(尖角42→38→12°非单调+半径回折0.85→0.60→0.26
                // +弦向偏移vdir-0.94z)在侧视投影自折叠=两片碎裂三角"抹布"实锤。
                // 叶面=yz竖直平面, 厚度在x向(行生成处archX); tSweep调制后掠。
                // R10b(锦鲤圆尾语义恢复): tNotch<0.05=圆尾 — TE凹口项归零(叶面
                // 从尾柄平滑展到叶缘=半圆扇, 上下半扇拼合=整圆扇), 根缘收窄。
                // 旧R9n102c的aTab8R圆尾平滑拱表在本双叶拓扑中的等价表达。
                bool roundTail10 = (F.tNotch < 0.05f);
                int   leafS = (s < 8) ? s : s - 8;              // 叶内列0-7
                float fL = (float)leafS / 7.0f;                 // LE参数: 0=根缘 → 1=叶尖
                float sgnZ = (s < 8) ? 1.0f : -1.0f;            // 上叶z+ / 下叶z-
                float span = ((s < 8) ? F.uLen : F.lLen) * len; // 叶展(上/下独立)
                if (roundTail10) {
                    // R10b: 圆尾=辐射扇几何 — 列=辐射方向角(fL·85°从背缘扫向中缝),
                    // 行半径分层: r2外缘弧(1.0)/r3中带(0.62)/r4内缘(0.30)。
                    // 上下半扇在fL=1(中缝方向)处z=0自然衔接无缝, 无叉口无洞。
                    // (旧roundTail分支在叉尾TE凹弧上打补丁: 两半扇TE中段凸向叶外
                    //  =扇间月牙缝隙透黑背景"黑椭圆洞"实锤)
                    float aRad = fL * 1.4835f;                  // 0→85°
                    float ca = cosf(aRad), sa = sinf(aRad);
                    float edgeY = yPole + ca * 0.95f * span;    // 外缘弧(95%叶展)
                    float edgeZ = zPole + sgnZ * sa * span;
                    float innY  = yPole + ca * 0.30f * span;    // 内缘弧(30%)
                    float innZ  = zPole + sgnZ * sa * 0.30f * span;
                    tipLE[s] = V3{ 0.0f, edgeY, edgeZ };
                    tipTE[s] = V3{ 0.0f, innY, innZ };
                    T = tipLE[s];
                } else {
                float swF = F.tSweep / (std::max)(F.uLen, 0.05f); // 后掠比0.19~0.43
                float dyTip = 0.55f + 1.05f * swF;              // 尖端y外延(×span)
                // LE前缘: P0=(z0.16span贴尾柄, y-0.06span) → P1(z0.58span, y0.30·dyTip) → P2(z1.0span, ydyTip)
                float wmL = 1.0f - fL;
                float leZ = sgnZ * ((wmL*wmL*0.16f) + (2.0f*wmL*fL*0.58f) + (fL*fL)) * span;
                float leY = yPole + ((wmL*wmL*(-0.06f)) + (2.0f*wmL*fL*dyTip*0.30f) + (fL*fL*dyTip)) * span;
                // TE后缘(内缘): 从尾柄(0,0)呈V张出到叶尖 — R10i真鱼叉口=两叶
                // 内缘之间的V楔(尖朝尾柄), 不是"远端水平叉口点" — 旧画法TE贴
                // y=notchD水平线→尾柄到叉口点整段中缝透空=大洞实锤。
                // kTE=1.1-tNotch调制内缘斜率: 鲨0.60→0.50窄长深叉/鲑0.30→0.80宽V浅叉
                float wT = fL;                                  // 0=尾柄 → 1=叶尖
                float wmT = 1.0f - wT;
                float kTE = 1.1f - F.tNotch;
                float teZ = sgnZ * ((wmT*wmT*0.04f) + (2.0f*wmT*wT*kTE*0.62f) + (wT*wT)) * span;
                float teY = yPole + ((wmT*wmT*0.02f) + (2.0f*wmT*wT*0.34f) + (wT*wT*dyTip)) * span;
                tipLE[s] = V3{ 0.0f, leY, zPole + leZ };
                tipTE[s] = V3{ 0.0f, teY, zPole + teZ };
                T = tipTE[s];
                }
            } else if (F.tMode == 1) {
                // R9n98: 月牙尾双轮廓带重构 — 旧"辐射扇"拓扑(叶缘单tip行自极点辐射,
                // 叶面=尾柄→叶缘直插值)=俯视前缘直边三角形/蝴蝶结实锤(#1699 R9n97复验);
                // 新: LE前缘二次贝塞尔(尾柄前侧外凸展开→叶尖) + TE后缘二次贝塞尔
                // (中央凹口→凹弧→叶尖), r1=LE r2=中带 r3=TE → 俯视真月牙凸前缘+凹后缘
                // w: 0=凹口列 → 1=叶尖列; span=uLen×len=单侧叶展
                float w = (fs <= 0.5f) ? (0.5f - fs) * 2.0f : (fs - 0.5f) * 2.0f;
                float sgn = (fs <= 0.5f) ? -1.0f : 1.0f;
                float span = F.uLen * len;
                float wm = 1.0f - w;
                // LE: P0=(0.16,-0.28)span尾柄前侧根 P1=(0.50,-0.24)span外凸控制 P2=(1.0,+0.20)span叶尖
                //     (R9n102: 前缘控制0.62,-0.15→0.50,-0.24+尖端0.14→0.20=前缘前弓
                //      加深[旧直边三角翼感根治, whale2细长弯月叶], 叶根x0.12→0.16
                //      加宽基座盖住尾柄白斑)
                float leX = sgn * ((wm * wm * 0.16f) + (2.0f * wm * w * 0.50f) + (w * w)) * span;
                // R9n99h: 叶尖LE y +0.22→+0.18(与TE尖+0.26分离成短圆缘)
                // TE: P0=(0,+0.18)span凹口 P1=(0.26,+0.14)span凹弧控制 P2=(1.0,+0.30)span叶尖
                //     (R9n102: 旧凹口0.32>叶尖0.30=假凹口[中央凹口不可见=顶视单弯角根因]
                //      → 凹口0.24深于叶尖0.30=真V凹口+深S后缘, whale2标准双叶月牙;
                //      凹口0.24→0.18收紧V贴尾柄=尾柄末端白斑不外露, 凹弧控制0.10→0.14
                //      =S后缘平滑)
                float teX = sgn * ((2.0f * wm * w * 0.26f) + (w * w)) * span;
                float teY = yPole + ((wm * wm * 0.18f) + (2.0f * wm * w * 0.14f) + (w * w * 0.30f)) * span;
                float leY2 = yPole + ((wm * wm * -0.28f) + (2.0f * wm * w * -0.24f) + (w * w * 0.20f)) * span;
                // 叶面攻角: R9n99m5(风主#8259"鲸尾柔软面片删除重做"): 旧dropZ叶尖下垂
                // +(-0.030span)整叶俯角+TE(-0.04×span)梯度=侧视大面片软布垂尾实锤;
                // 真鲸尾叶=水平刚性翼(侧视只应见薄边) → 全部删除=纯水平叶.
                // 侧视可见性由中带背拱承担(俯视中央厚感+侧视窄条, 无下垂软布)
                tipLE[s] = V3{ leX, leY2, zPole };
                tipTE[s] = V3{ teX, teY, zPole };
                T = tipTE[s];
            } else {
                // 鞭尾: 细圆锥针沿轴延伸渐细微垂
                // R9n99m17(风主#8039"直鞭形而非面片"): 旧wd 0.007len根0.28%盘宽=渲染
                // 不可见(侧/俯视实测t0-0.38区0-15px无尾) → 根0.060len(6%盘宽可见细针)
                // 渐细到0.008len尖; 尾长uLen 0.55→1.10
                // m17b: 俯视61°轴向投影cos压缩+1px细线实测仍不可见 → wd根0.10len
                // (9%盘宽≈4px可见) + z下垂-0.28len弧线(俯视投影sin61°抬升=尾部
                // 离开盘体轴向线, 侧视自然弧形鞭尾)
                float ext = (0.10f + 0.90f * fs) * F.uLen * len;
                // R9n100m6: 鞭径根0.05→0.038len(细鞭)渐细0.004len尖;
                // z下垂0.02fs+0.26fs²→0.02fs+0.45fs²=渐增弧形下垂[尖端≈25-30°
                // 自然拖鞭角, 旧线性15°=直刀片观感根因]
                wdCol[s] = (0.038f - 0.034f * fs) * len;
                T.x = 0.0f;   // R9n100m3: 列x锯齿(2fs-1)×wd×0.25=侧视锯齿闪电根因, 鞭轴直线
                T.y = yPole + ext + 0.16f * len * fs * fs;
                T.z = zPole - (0.02f + 0.45f * fs) * len * fs;
            }
            tips[s] = T;
        }
        // R9n77: 尾鳍16列×5行弦向扩展带 — 3行单面=侧视薄叶+直边三角(俯/侧视实锤);
        // 行0=根(t0.955体表) 行1=根颈(t0.985贴体) 行2/3=弦向中带 行4=尖缘;
        // R9n78: 12→16列+rTab9档=叶缘折线根治(月牙弧缘16段采样)
        // R9n79: 根颈行填补锥形尾柄-鳍面楔形缺口(#8255断开根因)
        // 128tri(16×4×2), 顶点80(全变体一致)
        // (R10f: 旧vdir_y/vdir_z/kRad弦向偏移参数已删 — tMode0双叶轮廓带用x向
        //  厚度archX, tMode1用z向archZ, tMode2用±x圆截面, 无统一弦向向量)
        // R9n99: 统一5行 — r1=颈行(t0.995贴体表面)回归! R9n87改4行时necks算而
        // 未用=尾柄锥-鳍面楔形缺口重新暴露=俯视断开间隙+侧视碎片(#8255复发实锤)
        // r0根(埋锚t0.97)/r1颈(t0.995贴体)/月牙: LE中带TE 双轮廓贝塞尔;
        // 竖叉/鞭尾: 根/颈/上弦/下弦/尖
        {
            const uint16_t tbase = (uint16_t)m.vertices.size();
            for (int i = 0; i < 16; i++) {
                V3 R = roots[i], T = tips[i];
                float rx = T.x - R.x, ry = T.y - R.y, rz = T.z - R.z;
                float rl = sqrtf(rx * rx + ry * ry + rz * rz) + 1e-5f;
                for (int r = 0; r < 5; r++) {
                    V3 P;
                    if (r == 0)      P = R;
                    else if (r == 1) P = (F.tMode == 2) ? R : necks[i];   // R10f: 竖叉同鲸豚r1=颈行t0.995贴体(叶根从体表伸出无缝); 鞭尾保持根副本
                    else if (F.tMode == 0) {
                        // R10f: 双叶轮廓带 — r2=LE前缘带 r3=中带 r4=TE后缘带
                        // 厚度在x向(叶面=yz竖直面, 与tMode1水平叶的z向厚度互换):
                        // R10b: 两端(叶尖+叉口根)薄化0.006/中段0.056 — 叉口区厚面
                        // 与对侧叶交叉=黑洞观感根治(真尾鳍=根/缘薄+中带厚刀缘)
                        int   leafI = (i < 8) ? i : i - 8;
                        float fsI = (float)leafI / 7.0f;
                        float archX = (0.006f + 0.050f * sinf(fsI * PI))
                                    * (((i < 8) ? F.uLen : F.lLen) * len);
                        if (r == 2)      P = V3{ tipLE[i].x + 0.55f * archX,
                                                 tipLE[i].y, tipLE[i].z };
                        else if (r == 3) P = V3{ (tipLE[i].x + tipTE[i].x) * 0.5f + archX,
                                                 (tipLE[i].y + tipTE[i].y) * 0.5f,
                                                 (tipLE[i].z + tipTE[i].z) * 0.5f };
                        else             P = V3{ tipTE[i].x - 0.45f * archX,
                                                 tipTE[i].y, tipTE[i].z };
                    } else if (F.tMode == 1) {
                        // R9n98: 前缘LE/中带/后缘TE 双轮廓贝塞尔 = 俯视真月牙
                        // R9n102: 尾叶厚度剖面(弯度翼型) — 旧LE/TE/中带全贴zPole=
                        // 侧视薄铁丝圈+叶-柄"脱离感"根因(真鲸豚尾根截面厚≈尾柄深,
                        // 向叶尖渐薄); 新: 厚度中央列→叶尖渐变, LE+0.55/中带+1.0/
                        // TE-0.45=有弯度镜片截面 → 侧视叶根融合尾柄/俯视月牙不变
                        // R10c: 背拱增强0.055→0.28span(中带) — 侧视月牙叶薄边
                        // ≈4px不可见="尾鳍缺失"观感(sw ay帧实锤); 0.28span≈20px
                        // 侧视清晰弦向截面, 俯视投影(z向)月牙不变
                        float fsI = (float)i / 15.0f;
                        float archZ = (0.050f + 0.230f * sinf(fsI * PI))
                                    * F.uLen * len;
                        if (r == 2)      P = V3{ tipLE[i].x, tipLE[i].y,
                                                 tipLE[i].z + 0.55f * archZ };
                        else if (r == 3) P = V3{ (tipLE[i].x + tipTE[i].x) * 0.5f,
                                                 (tipLE[i].y + tipTE[i].y) * 0.5f,
                                                 tipLE[i].z + archZ };
                        else             P = V3{ tipTE[i].x, tipTE[i].y,
                                                 tipLE[i].z - 0.45f * archZ };
                    } else if (F.tMode == 2) {
                        // R9n100m3f: 鞭尾圆截面行 — 旧vdir(0.15,-0.99)弦带把截面折叠成
                        // 竖向锯齿带(r2下/r3上/r4更上)=侧视"刀刃锯齿"根因(行分析实锤);
                        // 新: r2/r3=±x横偏圆截面左右缘, r4=尖端 → 侧/俯视皆细线+圆针实体
                        if (r == 2 || r == 3) {
                            float fr2 = 0.62f;
                            V3 A{ R.x + rx * fr2, R.y + ry * fr2, R.z + rz * fr2 };
                            float wr = wdCol[i] * (1.0f - 0.35f * fr2) * 0.9f
                                     * ((r == 2) ? 1.0f : -1.0f);
                            P = V3{ A.x + wr, A.y, A.z };
                        } else {
                            P = T;   // r4尖端
                        }
                    }
                    // (R10f: 旧竖叉弦向行分支已删 — tMode0走上方双叶轮廓带分支)
                    float vv = (r == 0) ? 0.0f : (r == 1) ? 0.18f : (r == 2) ? 0.40f : (r == 3) ? 0.70f : 1.0f;
                    m.vertices.push_back({P.x, P.y, P.z, (float)i / 15.0f, vv, 0.f, 0.f, 0.f});
                }
            }
            for (int i = 0; i < 15; i++) {
                if (F.tMode == 0 && i == 7) continue;   // R10f: 双叶独立条带 — 上/下叶不跨缝连接(几何不连续)
                for (int r = 0; r < 4; r++) {
                    uint16_t a = tbase + i * 5 + r;
                    uint16_t b = tbase + (i + 1) * 5 + r;
                    uint16_t c = a + 1;
                    uint16_t d = b + 1;
                    pushTri(a, b, d);
                    pushTri(a, d, c);
                }
            }
        }
        // 月牙尾挥动相: 尾鳍顶点(u<1)绕尾柄极点X轴旋转tailTilt
        if (tailTilt > 0.0f) {
            for (auto& v : m.vertices) {
                if (v.u < 1.0f) {
                    float dy = v.y - yPole, dz2 = v.z - zPole;
                    v.y = yPole + tcy * dy - tsy * dz2;
                    v.z = zPole + tsy * dy + tcy * dz2;
                }
            }
        }
    }

    // ═══ 3. 背鳍: 13列×3行(R9n69w: 7→13列加密, 圆滑顶点在列间可表达) 根行背中线深锚定 ═══
    {
        std::vector<V3> roots(13), tips(13);
        // R9n69v: 海豚/群背鳍=前缘近直线微凸(LE)∩后缘深凹(TE)取小交汇 — min(le,te)
        // 自动产生圆滑顶点(直角帆根治); 真宽吻海豚前缘≈55°直线冲+顶部圆转折+后缘深凹
        const float pk = (F.tMode == 1 && (variant == 5 || variant == 9)) ? 0.38f : 0.30f;
        const float lePow = (variant == 5 || variant == 9) ? 0.78f : 0.7f;   // R9n99d: 0.92→0.78前缘外凸=镰刀弯(fsv5/9)
        const float tePow = (variant == 5 || variant == 9) ? 2.6f : 1.8f;    // R9n100m3j: 2.1→2.6后缘深凹=falcate钩
        // R9n100m24: 鲸背鳍圆化路径(真蓝鲸小圆钩非三角尖) — sin拱基+后缘快落
        const bool roundDorsal = (variant == 6 || variant == 1);
        for (int i = 0; i < 13; i++) {
            float fc = (float)i / 12.0f;
            // R9n102c: 根行sink 0.85→0.0 贴体表面 — 顶面朝上被仰视软件背面剔除时,
            // 体内任何深度的鳍片都透过"被剔除"的背部顶面显形=灰色矩形板伪影
            // (0.85→0.45板高减半仍残留, 根=θ0体表中线与体表相交=零体内几何根治,
            //  且根在轮廓线上=鳍基白隙不可能出现)
            roots[i] = bodyPt(F.dT0 + (F.dT1 - F.dT0) * fc, 0.0f, 0.0f);
            float triH;
            if (variant == 5 || variant == 9) {
                float le = powf(clampf(fc / pk, 0.0f, 1.0f), lePow);                            // 前缘近直线微凸
                float te = powf(clampf(1.0f - (fc - pk) / (1.0f - pk), 0.0f, 1.0f), tePow);     // 后缘深凹
                triH = std::min(le, te);                                                        // 交汇=圆滑顶点
            } else if (variant == 1 || roundDorsal) {
                // R9n100m3/m24: 锦鲤/鲸背鳍=光滑圆拱(旧三角profile在低dH下=矩形纸板观感根因);
                // sin拱无平顶+后缘渐落=真锦鲤小圆背鳍/真蓝鲸小圆钩
                triH = sinf(fc * PI);
            } else {
                triH = (fc < pk) ? (fc / pk) : clampf(1.0f - (fc - pk) / (1.0f - pk), 0.0f, 1.0f);
                triH = powf(triH, (fc < pk) ? lePow : tePow);        // 前缘形态/后缘深凹快落=镰刀弯钩
            }
            float t = F.dT0 + (F.dT1 - F.dT0) * fc
                    + F.dSwp * (0.55f + 0.45f * triH)
                            * ((variant == 1) ? 0.3f : 1.0f);   // R9n102c: 锦鲤扫掠×0.3 — 尖行骑扫掠背面=片桥大帆基线(dbg26 dH=0仍34px红块实锤), 真锦鲤小圆鳍贴背
            V3 R = bodyPt(t, 0.0f, 0.0f);
            float hh = F.dH * len * triH;
            tips[i].x = R.x; tips[i].y = R.y; tips[i].z = R.z + hh;
        }
        finGrid(13, 1.02f, 1.98f, roots, tips, 0.25f);   // R9n69w: 13列加密
    }
    // 二背/脂鳍 (d2H=0时退化零面积 — 全变体恒等拓扑约束)
    {
        std::vector<V3> roots(4), tips(4);
        for (int i = 0; i < 4; i++) {
            float fc = (float)i / 3.0f;
            roots[i] = bodyPt(F.d2T0 + (F.d2T1 - F.d2T0) * fc, 0.0f, 0.30f);
            float t = F.d2T0 + (F.d2T1 - F.d2T0) * fc + 0.012f;
            V3 R = bodyPt(t, 0.0f, 0.0f);
            tips[i].x = R.x; tips[i].y = R.y;
            tips[i].z = R.z + (F.d2H > 0.001f ? F.d2H * len * (0.5f + 0.5f * sinf(fc * PI)) : 0.0f);
            if (F.d2H <= 0.001f) tips[i] = roots[i];   // 退化=零面积
        }
        finGrid(4, 3.02f, 3.30f, roots, tips, 0.45f);
    }
    // 臀鳍 (同恒等约束)
    {
        std::vector<V3> roots(4), tips(4);
        for (int i = 0; i < 4; i++) {
            float fc = (float)i / 3.0f;
            roots[i] = bodyPt(F.aT0 + (F.aT1 - F.aT0) * fc, PI, 0.30f);
            if (F.aH <= 0.001f) { tips[i] = roots[i]; continue; }
            float t = F.aT0 + (F.aT1 - F.aT0) * fc + 0.014f;
            V3 R = bodyPt(t, PI, 0.0f);
            tips[i].x = R.x; tips[i].y = R.y; tips[i].z = R.z - F.aH * len * (0.45f + 0.55f * sinf(fc * PI));
        }
        finGrid(4, 3.34f, 3.62f, roots, tips, 0.45f);
    }
    // 胸鳍×2 (R9n100m3 宽基座三角翼面重建: 旧6列根行0.007len窄条带=发丝触须
    //   观感根因[俯视审计实锤] — 真鳍=宽基座(前缘根→后缘根沿体轴pBase)×扇形
    //   后掠翼面(前缘短掠+外展小 → 后缘长掠+外展大)] 8列; pLen=0退化[鳐盘即翼])
    for (int sd = 0; sd < 2; sd++) {
        float sgn = (sd == 0) ? 1.0f : -1.0f;
        const int PC = 8;
        std::vector<V3> roots(PC), tips(PC);
        for (int i = 0; i < PC; i++) {
            float fc = (float)i / (float)(PC - 1);
            // 根行: 基座沿体轴 pT(前缘根)→pT+pBase(后缘根), θ=±1.62体侧中线下
            // R9n99c: sink0.0贴体表面(鳍-体黑隙根除)
            roots[i] = bodyPt(F.pT + F.pBase * fc, sgn * 1.62f, 0.0f);
            if (F.pLen <= 0.001f) { tips[i] = roots[i]; continue; }   // 退化=零面积
            V3 R = roots[i];
            // 尖行: 后掠/外展随fc线性渐增=直边三角翼(前缘短直后缘长斜=真鳍剪影);
            // fc^0.75前缘微凸弧保留镰刀观感
            float swpF = (0.35f + 0.65f * fc);
            float outF = (0.45f + 0.55f * fc);
            float pSwp = (variant == 6) ? 0.85f : (F.tMode == 1) ? 0.55f : 0.85f;   // R9n102b: 海豚胸鳍后掠1.00→0.55(旧大三角后掠=鲨胸观感; 真宽吻胸鳍短桨近体侧)  // R9n100m7d: 鲸0.85后掠细长桨(m6的0.55近垂直下垂=方板观感)
            tips[i].y = R.y + F.pLen * len * pSwp * swpF;
            tips[i].x = R.x + sgn * F.pOut * len * outF;
            // R9n100m3i: 鲸豚下垂系数0.15→0.50且方向修正为-z(腹向) — mesh系+z=背侧,
            // 旧+0.15=微上翘平展(藏于剪影), m3c误改+0.50=鳍肢插背"翅膀"实锤(侧视背上
            // 深色梯形=鳍叶越背线); 真鲸鳍肢位于体侧下方向后下垂 → 负z方向
            tips[i].z = (F.tMode == 1) ? (R.z - F.pDrop * len * 0.50f)
                                       : (R.z + F.pDrop * len * 0.35f);
            // R9n100m23: 鲸鳍面camber — tips行中展下拱(弓度3%len)打破平贴片
            // (ruled surface均匀色=平行四边形贴纸观感根因, 弯面产生连续光影渐变)
            if (variant == 6) tips[i].z -= 0.030f * len * sinf(fc * PI);
        }
        finGrid(PC, 2.02f + sd * 0.02f, 2.92f + sd * 0.02f, roots, tips, 0.50f, true);
    }
    // 腹鳍×2 (vLen=0时退化零面积 — 全变体恒等拓扑约束; 斜后下垂非垂直杆)
    for (int sd = 0; sd < 2; sd++) {
        float sgn = (sd == 0) ? 1.0f : -1.0f;
        std::vector<V3> roots(3), tips(3);
        for (int i = 0; i < 3; i++) {
            roots[i] = bodyPt((F.vT > 0.001f ? F.vT : 0.5f) + 0.014f * (float)i, sgn * 2.5f, 0.30f);
            if (F.vLen <= 0.001f) { tips[i] = roots[i]; continue; }
            V3 R = bodyPt(F.vT + 0.014f * (float)i, sgn * 2.5f, 0.0f);
            tips[i].x = R.x + sgn * F.vLen * len * 0.35f;
            // R9n82: 同胸鳍 — +y=尾向后掠(旧减号前掠bug)
            tips[i].y = R.y + 0.008f * (float)i * len + F.vLen * len * 0.85f;
            tips[i].z = R.z - F.vLen * len * 0.55f;                                  // R9n69t: 下垂回调0.50
        }
        finGrid(3, 3.66f + sd * 0.02f, 3.94f + sd * 0.02f, roots, tips, 0.50f);
    }

    m.textureIndex = 0;

    // ═══ 法线: 位置焊接累积平滑(鳍根与体表重合顶点自动焊接=无缝着色) ═══
    {
        std::unordered_map<int64_t, uint32_t> weldMap;
        weldMap.reserve(m.vertices.size() * 2);
        std::vector<uint32_t> weldId(m.vertices.size());
        for (uint32_t vi = 0; vi < (uint32_t)m.vertices.size(); vi++) {
            auto& v = m.vertices[vi];
            int64_t qx = (int64_t)lroundf(v.x * 10000.0f);
            int64_t qy = (int64_t)lroundf(v.y * 10000.0f);
            int64_t qz = (int64_t)lroundf(v.z * 10000.0f);
            int64_t key = ((qx + 32768) & 0xFFFF)
                        | (((qy + 32768) & 0xFFFF) << 16)
                        | (((qz + 32768) & 0xFFFF) << 32);
            auto it = weldMap.find(key);
            if (it == weldMap.end()) { weldMap.emplace(key, vi); weldId[vi] = vi; }
            else weldId[vi] = it->second;
        }
        for (auto& v : m.vertices) { v.nx = v.ny = v.nz = 0.f; }
        for (size_t t = 0; t + 2 < m.indices.size(); t += 3) {
            uint32_t ia = weldId[m.indices[t]], ib = weldId[m.indices[t+1]], ic = weldId[m.indices[t+2]];
            auto& pa = m.vertices[m.indices[t]];
            auto& pb = m.vertices[m.indices[t+1]];
            auto& pc = m.vertices[m.indices[t+2]];
            float e1x=pb.x-pa.x, e1y=pb.y-pa.y, e1z=pb.z-pa.z;
            float e2x=pc.x-pa.x, e2y=pc.y-pa.y, e2z=pc.z-pa.z;
            float nx=e1y*e2z-e1z*e2y, ny=e1z*e2x-e1x*e2z, nz=e1x*e2y-e1y*e2x;
            m.vertices[ia].nx+=nx; m.vertices[ia].ny+=ny; m.vertices[ia].nz+=nz;
            m.vertices[ib].nx+=nx; m.vertices[ib].ny+=ny; m.vertices[ib].nz+=nz;
            m.vertices[ic].nx+=nx; m.vertices[ic].ny+=ny; m.vertices[ic].nz+=nz;
        }
        for (auto& v : m.vertices) {
            float len2 = sqrtf(v.nx*v.nx + v.ny*v.ny + v.nz*v.nz);
            if (len2 > 1e-6f) { v.nx/=len2; v.ny/=len2; v.nz/=len2; }
        }
        // 身体区回写解析法线(平滑着色与网格剖分无关, 棱线根治)
        for (size_t bi = 0; bi < bodyNrm.size(); bi++) {
            auto& bv = m.vertices[bodyBase + bi];
            bv.nx = bodyNrm[bi].x; bv.ny = bodyNrm[bi].y; bv.nz = bodyNrm[bi].z;
        }
        // R9n92b: 月牙尾列内法线渐变 — 行间法线独立突变=叶面"分片折纸"
        // 观感实锤(每行带法线方向不同→明暗分片); 列内5顶点法线按弦向线性
        // 过渡(根行法线→尖行法线), 光照连续=折纸感根治
        {
            size_t finBase = 24 * 16;
            for (int i = 0; i < 16; i++) {
                auto& n0 = m.vertices[finBase + i * 5 + 0];
                auto& n4 = m.vertices[finBase + i * 5 + 4];
                for (int r = 1; r < 4; r++) {
                    auto& v = m.vertices[finBase + i * 5 + r];
                    float tt = (float)r / 4.0f;
                    v.nx = n0.nx * (1.0f - tt) + n4.nx * tt;
                    v.ny = n0.ny * (1.0f - tt) + n4.ny * tt;
                    v.nz = n0.nz * (1.0f - tt) + n4.nz * tt;
                    float nl2 = sqrtf(v.nx * v.nx + v.ny * v.ny + v.nz * v.nz);
                    if (nl2 > 1e-6f) { v.nx /= nl2; v.ny /= nl2; v.nz /= nl2; }
                }
            }
        }
        // 极点法线覆盖(轴向) — 头尾放射条纹根治
        // R9n86c: 极点法线方向修正(生成系头=y0外向-y / 尾=y+len外向+y) —
        // 旧两极点法线全反=吻端高光点+尾柄末端白点根因
        for (int i = 0; i < NS; i++) {
            auto& vn0 = m.vertices[bodyBase + i];
            vn0.nx = 0.f; vn0.ny = -1.f; vn0.nz = 0.f;
            auto& vn1 = m.vertices[bodyBase + (NR - 1) * NS + i];
            vn1.nx = 0.f; vn1.ny = 1.f; vn1.nz = 0.f;
        }
        // 坐标变换后法线随变换修正 — 移到最终变换内统一处理
    }

    // ═══ 坐标变换: y居中 + (x,y,z)→(x,z,+y) 头朝-Z ═══
    // #R9n69: 新放样y=t*len(头0尾len)与旧代码(头len尾0)相反 — 变换取+z使头(0)在
    // -z侧尾(len)在+z侧, 与VS"头=-Z方向前进"约定吻合(旧-x.y翻转公式会让鱼倒游)
    {
        float yMid = 0.0f;
        for (const auto& v : m.vertices) yMid += v.y;
        yMid /= (float)m.vertices.size();
        for (auto& v : m.vertices) v.y -= yMid;
    }
    for (auto& v : m.vertices) {
        float oldY = v.y, oldZ = v.z;
        v.y = oldZ;
        v.z = oldY;
        float oldNy = v.ny, oldNz = v.nz;
        v.ny = oldNz;
        v.nz = oldNy;
    }
    // R9n99k BODYDUMP: 变换后身体每环y范围(背腹)×len → 体高/体长比几何真值
    // (侧视实测体高12.5-18.7% vs kBack+kBelly表spec 21.5% ~40%偏差核查:
    //  mesh dump逐环核对实际生成高度, 嫌疑VSsway/meshcache/测量误差三选一)
    // R9n99k2: 输出真实t+spB/spV求值 — 逐环直接对比表spec vs 实际顶点
    {
        float zmin = 1e9f, zmax = -1e9f;
        for (int j = 0; j < NR; j++) {
            float t;
            if (j == 0) t = 0.0f;
            else if (j == NR - 1) t = tEnd;
            else {
                float tj = (float)(j - 1) / (float)(NR - 2);
                if (tj < 0.40f) t = 0.02f + 0.14f * powf(tj / 0.40f, 1.15f);
                else {
                    static const float tTail2[13] = { 0.16f,0.22f,0.28f,0.34f,0.40f,0.46f,
                                                      0.52f,0.60f,0.68f,0.76f,0.83f,0.89f,0.945f };
                    t = tTail2[j - 10];
                }
            }
            float ymin = 1e9f, ymax = -1e9f, zMid = 0.f, xmin = 1e9f, xmax = -1e9f;
            for (int i = 0; i < NS; i++) {
                auto& v = m.vertices[bodyBase + (size_t)j * NS + i];
                if (v.y < ymin) ymin = v.y; if (v.y > ymax) ymax = v.y;
                if (v.x < xmin) xmin = v.x; if (v.x > xmax) xmax = v.x;
                zMid += v.z;
            }
            zMid /= (float)NS;
            if (zMid < zmin) zmin = zMid; if (zMid > zmax) zmax = zMid;
            dbgPrint("[BODYDUMP] v=%d j=%2d t=%.3f spB*len=%+.4f spV*len=%+.4f y=[%+.4f,%+.4f] h=%.4f hRatio=%.1f%% x=[%+.4f,%+.4f] w=%.4f zMid=%+.4f\n",
                     variant, j, t, spB.eval(t) * len, spV.eval(t) * len, ymin, ymax,
                     ymax - ymin, (ymax - ymin) / len * 100.f, xmin, xmax, xmax - xmin, zMid);
        }
        dbgPrint("[BODYDUMP] v=%d bodyZspan=%.4f len=%.4f\n", variant, zmax - zmin, len);
        // R9n99m12 FIN-DUMP: 各utag区最大背向y — 鳍高几何真值(鲨侧视背鳍仅spec一半+尾鳍隐形定位)
        {
            float finMaxY[5] = {0, 0, 0, 0, 0};
            for (size_t vi2 = 0; vi2 < m.vertices.size(); vi2++) {
                float uu = m.vertices[vi2].u;
                int band = (uu < 1.0f) ? 0 : (uu < 2.0f) ? 1 : (uu < 3.0f) ? 2 : (uu < 4.0f) ? 3 : 4;
                if (m.vertices[vi2].y > finMaxY[band]) finMaxY[band] = m.vertices[vi2].y;
            }
            dbgPrint("[FIN-DUMP] v=%d tailMax=%+.4f dorsalMax=%+.4f pectMax=%+.4f d2aMax=%+.4f bodyMax=%+.4f\n",
                     variant, finMaxY[0], finMaxY[1], finMaxY[2], finMaxY[3], finMaxY[4]);
        }
        // R9n99m15 TAILDUMP: 变体3鲨尾鳍(u<1)全顶点三轴范围+16列tip行顶点 —
        // 侧视9px/俯视147px(0.30单位) vs 公式推算0.12单位=2.5倍矛盾定位(纸面推演失效, mesh真值dump)
        if (variant == 3) {
            float xn = 1e9f, xx = -1e9f, yn = 1e9f, yx = -1e9f, zn = 1e9f, zx = -1e9f;
            int nTail = 0;
            for (size_t vi2 = 0; vi2 < m.vertices.size(); vi2++) {
                if (m.vertices[vi2].u >= 1.0f) continue;
                const auto& V = m.vertices[vi2];
                if (V.x < xn) xn = V.x; if (V.x > xx) xx = V.x;
                if (V.y < yn) yn = V.y; if (V.y > yx) yx = V.y;
                if (V.z < zn) zn = V.z; if (V.z > zx) zx = V.z;
                nTail++;
            }
            dbgPrint("[TAILDUMP] v=3 n=%d x=[%+.4f,%+.4f]w=%.4f y=[%+.4f,%+.4f]h=%.4f z=[%+.4f,%+.4f]d=%.4f\n",
                     nTail, xn, xx, xx - xn, yn, yx, yx - yn, zn, zx, zx - zn);
            for (size_t vi2 = 0; vi2 < m.vertices.size(); vi2++) {
                const auto& V = m.vertices[vi2];
                if (V.u >= 1.0f) continue;
                if (V.v > 0.999f)   // r4=tip轮廓行 16列
                    dbgPrint("[TAILDUMP] tip i=%d u=%.3f xyz=(%+.4f,%+.4f,%+.4f)\n",
                             (int)(V.u * 15.0f + 0.5f), V.u, V.x, V.y, V.z);
            }
        }
        // 数据点验证: FC样条必须精确过数据点(i/17) — 定位init/表错位
        dbgPrint("[BODYDUMP-DP] v=%d kBack:", variant);
        for (int i = 0; i < 18; i++)
            dbgPrint(" %.4f", spB.eval((float)i / 17.0f));
        dbgPrint("\n[BODYDUMP-DP] v=%d kBackRaw:", variant);
        for (int i = 0; i < 18; i++)
            dbgPrint(" %.4f", kBack[variant][i]);
        dbgPrint("\n[BODYDUMP-DP] v=%d kBelly:", variant);
        for (int i = 0; i < 18; i++)
            dbgPrint(" %.4f", spV.eval((float)i / 17.0f));
        dbgPrint("\n[BODYDUMP-DP] v=%d kWid:", variant);
        for (int i = 0; i < 18; i++)
            dbgPrint(" %.4f", spW.eval((float)i / 17.0f));
        dbgPrint("\n");
    }
    dbgPrint("[FISH-V2] v=%d verts=%zu tris=%zu\n", variant, m.vertices.size(), m.indices.size() / 3);
    return m;
}


// ============================================================================
// Mesh Cache �?序列�?反序列化�?有mesh的顶�?索引数据
// 格式: [magic(4)] [version(4)] [meshCount(4)] [hashPlaceholder(8)]
//       per mesh: [vertCount(4)] [idxCount(4)] [texIdx(4)]
//                 [vertices data] [indices data]
// v3: 移除 ini 哈希校验 (参数已硬编码)
// v4: #1679 slot5 萤火�?��飞鸟 mesh (老cache强制重建)
// v22: #1699 slot8�?��陨十变体 + slot6�?��→鱼群十变体 (老cache强制重建)
// v23: #1699R3 真鱼�?esh重做(封闭极点/尾型3�?鳍系完整) + �?��陨形态分�?(老cache强制重建)
// v24: #1699R3c 尾鳍连体单扇�?7辐V凹口) + 锦鲤胸鳍去长�?+ 鲨背鳍直�?+ 鳐菱形盘�?(老cache强制重建)
// v25: #1699R5(vision复�?) 鲑细长化0.74/鲨鳍比例收敛/鳐翼缘圆化disc^1.1/�?��17�??2边加�?�?化鳍跳过 (老cache强制重建)
// ============================================================================
static const uint32_t MESH_CACHE_MAGIC = 0x46434D53; // "FCMS"
static const uint32_t MESH_CACHE_VERSION = 302; // v302: R9n102c 背鳍根贴体sink0(体内零片=矩形板根除)+锦鲤dH0.012恢复
bool ParticleMeshLibrary::saveCache(const char* path) {
    FILE* fp = fopen(path, "wb");
    if (!fp) return false;
    fwrite(&MESH_CACHE_MAGIC, 4, 1, fp);
    fwrite(&MESH_CACHE_VERSION, 4, 1, fp);
    int mc = (int)meshes.size();
    fwrite(&mc, 4, 1, fp);
    // 内�?哈希占位 (v3: 不再使用 ini 哈希, 保留8字节以保持格式兼�?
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
    dbgPrint("[pmesh] Mesh cache已保�? %s (%d meshes)\n", path, mc);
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
    // v3: 内�?哈希占位 (不再校验 ini 哈希)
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
    dbgPrint("[pmesh] Mesh cache已加�? %s (%d meshes, insect verts/variant=%d)\n", path, mc, g_insectVertsPerVariant);
    return true;
}

bool ParticleMeshLibrary::init() {
    // 尝试从exe�?��加载cache
    char exePath[MAX_PATH];
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
        char* slash = strrchr(exePath, '\\');
        if (slash) {
            *slash = '\0';
            std::string cachePath = std::string(exePath) + "\\particle_mesh.cache";
            if (loadCache(cachePath.c_str())) return true;
            dbgPrint("[pmesh] Mesh cache�?��到或无效, 实时生成mesh...\n");
        }
    }
    return initFromScratch();
}

bool ParticleMeshLibrary::initFromScratch() {
    meshes.resize((int)ParticleType::Count);
    // �?�?�? 实体 mesh; 天气/体积: 仅体�?��围盒代理 (raymarch, 非实�?
    meshes[0]  = generateLeafMesh(24, 20, 0.45f, 1.0f);
    meshes[1]  = generatePetalMesh(24, 20, 0.55f);
    meshes[2]  = generateDandelionMesh(7);
    meshes[3]  = generatePaperMesh(0.15f);
    // Bird(5): 10种独立mesh合并 (与昆�?���? VS�?texIdx-52 偏移)
    {
        ParticleMesh& bird = meshes[5];
        int birdVerts = 0;
        for (int v = 0; v < 10; v++) {
            ParticleMesh bm = generateBirdMesh(v);
            if (v == 0) birdVerts = (int)bm.vertices.size();
            else if ((int)bm.vertices.size() != birdVerts)
                dbgPrint("[pmesh] bird variant %d verts=%d (first=%d, 非均匀允许)\n",
                         v, (int)bm.vertices.size(), birdVerts);
            bird.variantOffsets.push_back((int)bird.indices.size());  // R10f: 展开顶点流偏移
            uint16_t offset = (uint16_t)bird.vertices.size();
            for (auto& vtx : bm.vertices) bird.vertices.push_back(vtx);
            for (auto idx : bm.indices) bird.indices.push_back((uint16_t)(idx + offset));
        }
        bird.variantOffsets.push_back((int)bird.indices.size());
        bird.textureIndex = 0;
        dbgPrint("[pmesh] bird merged verts=%d idx=%d perVariant=%d\n",
                 (int)bird.vertices.size(), (int)bird.indices.size(), birdVerts);
    }
    ParticleMesh volBox = generateVolumeBoxMesh();
    ParticleMesh volBoxHi = generateVolumeBoxMeshSubdiv(6);
    // Snow(6)→鱼群(#1699任务二2): 10种鱼mesh合并
    // R10f(风主#8292指示): 废除"每变体tri数必须一致"限制 — variantOffsets记录
    // 每变体起始展开顶点偏移, VS按表寻址, 各变体顶点数/tri数完全自由
    {
        ParticleMesh& fish = meshes[6];
        int fishTrisPer = 0;
        for (int v = 0; v < 10; v++) {
            ParticleMesh fm = generateFishMesh(v);
            if (v == 0) fishTrisPer = (int)fm.indices.size();
            else if ((int)fm.indices.size() != fishTrisPer)
                dbgPrint("[pmesh] fish variant %d tris=%d (first=%d, 非均匀变体允许)\n",
                         v, (int)fm.indices.size(), fishTrisPer);
            fish.variantOffsets.push_back((int)fish.indices.size());  // 展开顶点流绝对偏移
            uint16_t offset = (uint16_t)fish.vertices.size();
            for (auto& vtx : fm.vertices) fish.vertices.push_back(vtx);
            for (auto idx : fm.indices) fish.indices.push_back((uint16_t)(idx + offset));
        }
        fish.variantOffsets.push_back((int)fish.indices.size());      // 末项=展开总数
        fish.textureIndex = 0;
        dbgPrint("[pmesh] fish merged verts=%d idx=%d perVarTris=[%d,%d,%d,%d,%d,%d,%d,%d,%d,%d]\n",
                 (int)fish.vertices.size(), (int)fish.indices.size(),
                 (fish.variantOffsets[1]-fish.variantOffsets[0])/3,
                 (fish.variantOffsets[2]-fish.variantOffsets[1])/3,
                 (fish.variantOffsets[3]-fish.variantOffsets[2])/3,
                 (fish.variantOffsets[4]-fish.variantOffsets[3])/3,
                 (fish.variantOffsets[5]-fish.variantOffsets[4])/3,
                 (fish.variantOffsets[6]-fish.variantOffsets[5])/3,
                 (fish.variantOffsets[7]-fish.variantOffsets[6])/3,
                 (fish.variantOffsets[8]-fish.variantOffsets[7])/3,
                 (fish.variantOffsets[9]-fish.variantOffsets[8])/3);
    }
    // Rain(7): 体积盒保留占�? 雨丝+配�?水花/水波走全�?FS
    meshes[7]  = volBoxHi;
    // Hail(8)→雪雹陨 (#1699任务�?): 10变体封闭body mesh合并 (雪flake/冰雹/陨石同拓�?
    {
        ParticleMesh& bolt = meshes[8];
        int boltTrisPer = 0;
        for (int v = 0; v < 10; v++) {
            ParticleMesh bm = generateSnowBoltBodyMesh(v, 1 + v * 7u);
            if (v == 0) boltTrisPer = (int)bm.indices.size();
            else if ((int)bm.indices.size() != boltTrisPer)
                dbgPrint("[pmesh] snowbolt variant %d tris=%d expected=%d (MUST match)\n",
                         v, (int)bm.indices.size(), boltTrisPer);
            bolt.variantOffsets.push_back((int)bolt.indices.size());  // R10f: 展开顶点流偏移
            uint16_t offset = (uint16_t)bolt.vertices.size();
            for (auto& vtx : bm.vertices) bolt.vertices.push_back(vtx);
            for (auto idx : bm.indices) bolt.indices.push_back((uint16_t)(idx + offset));
        }
        bolt.textureIndex = 0;
        bolt.variantOffsets.push_back((int)bolt.indices.size());  // R10f: 末项=展开总数
        dbgPrint("[pmesh] snowbolt merged verts=%d idx=%d perVariant=%d\n",
                 (int)bolt.vertices.size(), (int)bolt.indices.size(), boltTrisPer);
    }
    meshes[9]  = volBoxHi; // Lightning
    meshes[10] = volBoxHi; // Fire
    meshes[11] = volBox; // Steam/fog/cloud volume
    meshes[12] = volBox; // Smoke volume
    // Splash(14)/Ripple(15): 已删除独立体�? 全图水波�?jquery.ripples 高度�?
    // Insect(16): 10种昆�?��立mesh合并为一个slot
    // 每�?variant顶点数相�?统一分�?), VS�?��variant偏移选择
    {
        ParticleMesh& insect = meshes[16];
        g_insectVertsPerVariant = 0;
        for (int v = 0; v < 10; v++) {
            ParticleMesh im = generateInsectMesh(v);
            if (v == 0) g_insectVertsPerVariant = (int)im.vertices.size();
            // 合并顶点: 调整索引偏移
            uint16_t offset = (uint16_t)insect.vertices.size();
            for (auto& vtx : im.vertices) insect.vertices.push_back(vtx);
            insect.variantOffsets.push_back((int)insect.indices.size());  // R10f: 展开顶点流偏移
            for (auto idx : im.indices) insect.indices.push_back(idx + offset);
        }
        insect.textureIndex = 0;
        insect.variantOffsets.push_back((int)insect.indices.size());  // R10f: 末项=展开总数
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

