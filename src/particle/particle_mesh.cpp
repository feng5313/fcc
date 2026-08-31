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
// 鱼群mesh (#1699任务�?) �?十变�?6单鱼+4鱼群�?��)共享同一拓扑 (#1699R3真鱼形重�?
// 生成坐标�? X=左右, Y=体长(+Y�?, Z=�?+Z); �?��交换(x,y,z)�?x,z,-y) �?�?-Z
// 统一拓扑(全变体恒�?258顶点/380三�?, 合并后VS�?texIdx-62 偏移寻址):
//   body 13�??0�?两极点封�?旧版�?放�?=狗屎头形根因) 240tri
//   + 尾鳍双叶 4辐�?段�?(叉尾/鲸平�?鲨�?�?鳐鞭�?同拓扑参数化) 48tri
//   + 背鳍 4列�?�?24tri + �?��背鳍/脂鳍 2×2 8tri + �?�?2×2 8tri
//   + 胸鳍 3×3×2 36tri + 腹鳍 2×2×2 16tri
// 形�?�分�? 吻突(海豚)/平截箱头(�?/尖吻(�?/隆腹(锦鲤)/圆盘�?鳐超�?方截�?;
//           尾型3�? 竖叉�?水平尾鲸海豚(基因学�?�?鲸豚类竖直运�?/�?���?
//           背鳍: 鲨高三�?后掠/海豚镰刀前弯/锦鲤低长; 胸鳍: 鳐巨�?锦鲤飘带
// UV分区: [0,1)尾鳍(上半0-0.5下半0.5-1) [1,2)背鳍 [2,3)胸鳍 [3,4)腹鳍+二背+�? [4,5)�?��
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

    // �?�? 物�?形�?�参数表 (#1709 v26 真鱼�?.0) �?�?
    // vision判决(风主#8090): v25鲨鱼"压扁土豆�?纸板直鳍+板片拼接叉尾"
    // �?非�?称鱼雷躯�?峰位tPeak/头部饱满�?eadK�?��)+圆筒�?lat提升+
    //   镰刀�?��+�?���?上叶长下�?+眼球凸起网格+全变体等顶点�?修v25切片串扰)
    struct FishSpec2 {
        float len, hMax, flat;          // 体长/半高/侧扁宽系�?半�?=hMax*flat)
        float tPeak, headK;             // 剖面峰位/头部饱满指数(�?钝头, �?尖头)
        float headBlunt, beak, hump;    // 钝头(鲸�?�?/吻凹(海豚额隆)/隆腹(锦鲤)
        float flatBody;                 // 体盘�?�? z压扁+�?��方化+宽化)
        int   tailMode;                 // 0竖叉�?1水平�?鲸豚) 2�?��(�?
        float tailLen, upLen, loLen;    // 尾长/上叶/下叶�?鲨�?尾up>>lo)
        float sweepU, forkD;            // 上叶后掠角�?�?叉深(0平扇~0.75深叉)
        float dH, dPos, dLen, dSwp;     // 背鳍�?×hMax)/位置t/弦长t/后掠
        float d2H, d2Pos, aH, aPos;     // 二背/脂鳍�?�? �?鳍高+�?(�?��零面�???�?
        float pecLen, pecSweep, pecDrop, pelLen; // 胸鳍�?×len)/后掠/下垂, 腹鳍
        float eyeT, eyeR;               // 眼位置t/眼半�?×len) �?网格凸起眼球
    };
    static const FishSpec2 kFish2[10] = {
        {0.34f,0.071f,0.55f,0.33f,0.78f,0.00f,0.00f,0.00f,0.0f, 0, 0.30f,0.85f,0.78f,0.45f,0.45f, 0.62f,0.30f,0.17f,0.24f, 0.20f,0.82f,0.28f,0.74f, 0.20f,0.62f,0.35f,0.03f, 0.105f,0.032f},//0小杂�?白条 (#R9n61aj: eyeR0.020�?.026全变体眼�??�?渲染实锤9px不可�?)
        {0.60f,0.075f,0.54f,0.34f,0.50f,0.62f,0.00f,0.06f,0.0f, 0, 0.38f,0.78f,0.96f,0.45f,0.22f, 0.55f,0.30f,0.19f,0.20f, 0.10f,0.80f,0.24f,0.72f, 0.12f,0.48f,0.62f,0.04f, 0.150f,0.030f},//1锦鲤 圆尾 (#R9n61ab: hMax0.085�?.075(渲染实锤L/H2.8胖圆再瘦, 真锦�?/H3.5-4))
        {0.80f,0.115f,0.58f,0.33f,0.50f,0.20f,0.02f,0.15f,0.0f, 0, 0.36f,0.90f,0.72f,0.42f,0.42f, 0.62f,0.40f,0.18f,0.30f, 0.05f,0.84f,0.32f,0.72f, 0.16f,0.55f,0.35f,0.12f, 0.075f,0.026f},//2鲑鱼 大西洋鲑 (#R9n63: headBlunt0.62→0.20 — 0.62越>0.6阈值拿鲸式0.82平头平台=纸筒头; 0.45圆顶仍管状; 0.20微填充配合skBack头段重排, salmon.jpg锥形吻) (#R9n64: eyeR0.036→0.026真鲑眼≈1.4%体长)
        {0.90f,0.155f,0.95f,0.42f,0.70f,0.00f,0.00f,0.00f,0.0f, 0, 0.50f,0.80f,0.58f,0.30f,0.55f, 1.40f,0.48f,0.15f,0.24f, 0.12f,0.80f,0.30f,0.70f, 0.33f,0.42f,0.12f,0.06f, 0.085f,0.020f},//3鲨鱼 大白鲨 (#R9n68b: 背鳍dH1.00→1.40高大化(渲染实锤背鳍28%体高, 真大白鲨背鳍醒目≈体高80% shark1.jpg))
        {0.40f,0.130f,3.20f,0.40f,0.70f,0.45f,0.00f,0.00f,1.0f, 2, 2.20f,1.00f,1.00f,0.10f,0.10f, 0.06f,0.48f,0.20f,0.20f, 0.00f,0.85f,0.00f,0.75f, 0.00f,0.35f,0.15f,0.00f, 0.10f,0.018f},//4鳐鱼 盘体+鞭尾+背面眼 (#R9n50c: tailLen2.20鞭尾加长(标准图实锤鞭尾≈1.5倍盘宽 *R9n63: 1.3倍回调)) (#R9n64: eyeR0.026→0.018鳐眼小黑点)
        {0.62f,0.062f,0.85f,0.30f,0.80f,0.52f,0.90f,0.00f,0.0f, 1, 0.30f,0.90f,0.80f,0.30f,0.35f, 0.58f,0.45f,0.17f,0.60f, 0.00f,0.85f,0.06f,0.74f, 0.08f,0.55f,0.55f,0.03f, 0.180f,0.024f},//5海豚 (#R9n66i: dSwp0.45→0.60加强背鳍镰刀后掠(渲染实锤直角梯形)) (#R9n66: dH0.70→0.58) (#R9n64: eyeR0.032→0.024)
        {0.94f,0.088f,0.80f,0.30f,1.05f,0.00f,0.00f,0.00f,0.0f, 1, 0.30f,0.75f,0.65f,0.30f,0.32f, 0.25f,0.67f,0.12f,0.26f, 0.00f,0.85f,0.08f,0.74f, 0.14f,0.52f,0.38f,0.06f, 0.13f,0.012f},//6鲸 蓝鲸 (#R9n66u: 钝头根治 — headK0.75→1.05(rise=sin^1.05标准略尖弧线, 旧0.75=超圆拱钝头) + headBlunt0.55→0(删圆头平台混合, 真蓝鲸无钝圆混合)) (#R9n66: hMax0.088瘦身) (#R9n64: eyeR0.012)
        {0.30f,0.063f,0.55f,0.33f,0.78f,0.00f,0.00f,0.00f,0.0f, 0, 0.28f,0.85f,0.78f,0.45f,0.55f, 0.58f,0.30f,0.16f,0.24f, 0.20f,0.82f,0.28f,0.74f, 0.26f,0.62f,0.35f,0.12f, 0.105f,0.026f},//7小鱼�?(#R9n58: tailLen0.28同�?�?���?背鳍前移0.30)
        {0.36f,0.072f,0.55f,0.33f,0.80f,0.00f,0.00f,0.00f,0.0f, 0, 0.30f,0.82f,0.80f,0.45f,0.58f, 0.52f,0.30f,0.16f,0.24f, 0.20f,0.82f,0.28f,0.74f, 0.28f,0.62f,0.35f,0.12f, 0.105f,0.026f},//8大鱼�?沙丁 (#R9n58: tailLen0.30同�?�?���?叶比纠�?+背鳍前移0.30)
        {0.52f,0.062f,0.68f,0.30f,0.80f,0.52f,0.50f,0.00f,0.0f, 1, 0.27f,1.00f,0.62f,0.30f,0.35f, 0.95f,0.42f,0.17f,0.55f, 0.00f,0.85f,0.18f,0.74f, 0.17f,0.45f,0.75f,0.05f, 0.115f,0.024f},//9海豚群 (#R9n64: eyeR0.030→0.024同海豚)
    };
    const FishSpec2& p = kFish2[variant];

    // �?�? 贝�?尔�?�? 背缘/腹缘/半�? Catmull-Rom 样条 (风主#8181方�?) �?�?
    // 真实物�?照片�?��重建: 背缘+腹缘双曲线定义体�? �?��=(�?�?/2 �?��成形,
    // �?��剖面沿中轴扫�?(半厚×cosφ, 半�?×sinφ)。均�? 6 控制�?(t=0,0.2..1.0)�?
    static const float skBack[10][18] = {
        {0.013f,0.024f,0.031f,0.038f,0.045f,0.048f,0.051f,0.055f,0.059f,0.056f,0.052f,0.048f,0.044f,0.032f,0.019f,0.014f,0.011f,0.009f},
        {0.032f,0.053f,0.064f,0.071f,0.074f,0.077f,0.080f,0.080f,0.077f,0.074f,0.068f,0.061f,0.053f,0.041f,0.029f,0.021f,0.015f,0.012f},//1锦鲤 (#R9n61ac: 全�?×0.75膨胀补偿 �?渲染实锤CR过冲+体高膨胀1.85×(设�?0.164len渲染0.30len=L/H2.6胖�?�?, 统一�?5%保轮廓形�?
        // #R9n55b: 鲑�?架峰加高0.095�?.110(体高14%偏瘦, 标准图salmon.jpg H/L28%)
        {0.014f,0.052f,0.082f,0.100f,0.110f,0.115f,0.117f,0.115f,0.110f,0.100f,0.093f,0.084f,0.072f,0.056f,0.040f,0.030f,0.024f,0.021f},//2鲑 (#R9n63: 头段重排 — 旧等差直线0.032→0.070(每步+0.010)=背缘直线入吻=纸筒头根因; 新凹形快升0.014→0.082→0.117峰值i6(u0.35≈tPeak), salmon.jpg标准图背缘吻部陡升圆弧)
        {0.060f,0.100f,0.112f,0.122f,0.130f,0.138f,0.145f,0.150f,0.150f,0.145f,0.132f,0.115f,0.098f,0.082f,0.062f,0.048f,0.042f,0.040f},//3鲨 (#R9n68全删重画: shark1.jpg侧视描点 — 粗壮L/H3.9(峰半高0.150), 吻端开口楔形0.060/-0.030(嘴), 头部高占峰85%(非钝圆球), 背缘平直缓拱, 尾柄细0.048-0.062)
        {0.030f,0.042f,0.054f,0.064f,0.072f,0.077f,0.080f,0.078f,0.072f,0.062f,0.052f,0.042f,0.034f,0.028f,0.024f,0.022f,0.020f,0.018f},//4鳐 (盘体背缘)
        {0.016f,0.041f,0.048f,0.052f,0.056f,0.060f,0.072f,0.080f,0.080f,0.073f,0.067f,0.055f,0.043f,0.032f,0.026f,0.022f,0.019f,0.017f},//5海豚 (#R9n66x: i2-i4 0.050/0.045/0.051→0.048/0.052/0.056 单调拉直(W形凹陷被CR过冲放大=体中后横向环沟实锤)) (#R9n65c: 回滚尾柄收细实验)
        // #R9n46: 鲸头段饱满化 �?旧头�?.028起�?�?��(size18特写实锤吻�?尖钩斜坡,
        // 真蓝鲸吻宽平�?头部占体1/4饱满), 头�?×1.6箱头平滑
        // #R9n46b: i4-i5�?��0.120�?.118被CR放大=背缘�?��凹坑(渲染图实�?形坑), 平台�?
        // #R9n46c: 峰区压平(蓝鲸背缘近直线缓弧无驼峰)+尾�?缓降(�?.130�?.028急降=尾柄塌陷斜坡)
        {0.045f,0.068f,0.078f,0.083f,0.086f,0.086f,0.082f,0.075f,0.065f,0.055f,0.045f,0.036f,0.030f,0.026f,0.024f,0.026f,0.028f,0.024f},//6鲸 (#R9n66u: 钝头根治 — 头段0.078/0.082/0.084/0.085全平=吻端齐平无尖(风主怒斥钝头); 新吻端0.045低起向峰缓升=尖吻流线(真蓝鲸吻尖背缘直whale1.jpg))
        {0.020f,0.029f,0.037f,0.043f,0.047f,0.049f,0.050f,0.051f,0.052f,0.049f,0.046f,0.043f,0.039f,0.028f,0.017f,0.013f,0.010f,0.008f},//7小鱼群 (#R9n65c: 恢复被whale-B顶掉的本行)
        {0.013f,0.023f,0.032f,0.039f,0.046f,0.050f,0.053f,0.057f,0.060f,0.057f,0.053f,0.049f,0.045f,0.033f,0.020f,0.015f,0.011f,0.009f},
        {0.020f,0.035f,0.049f,0.055f,0.061f,0.063f,0.065f,0.066f,0.067f,0.064f,0.060f,0.054f,0.048f,0.037f,0.026f,0.018f,0.012f,0.008f},
    }; // #R9n34: 18点控�?风主: 控制点x3! 6/9点CR无法表达真鲨复杂�?��) u=0,1/17..1
    static const float skBelly[10][18] = {
        {-0.011f,-0.012f,-0.014f,-0.017f,-0.020f,-0.024f,-0.028f,-0.031f,-0.033f,-0.033f,-0.032f,-0.030f,-0.027f,-0.021f,-0.013f,-0.009f,-0.006f,-0.004f},//0白条 (#R9n58j: 腹线调直-0.037/-0.038�?0.033(渲染图实锤腹�? 白条体侧扁腹线直))
        {-0.020f,-0.032f,-0.042f,-0.048f,-0.052f,-0.054f,-0.056f,-0.058f,-0.056f,-0.054f,-0.052f,-0.050f,-0.048f,-0.037f,-0.024f,-0.017f,-0.012f,-0.009f},//1锦鲤 (#R9n61r: 腹峰-0.056/-0.058折中回调)
        {-0.024f,-0.030f,-0.036f,-0.042f,-0.047f,-0.051f,-0.055f,-0.058f,-0.060f,-0.058f,-0.056f,-0.052f,-0.047f,-0.036f,-0.024f,-0.017f,-0.012f,-0.009f},//2�?(#R9n58: 腹缘同�?圆滑纺锤)
        {-0.030f,-0.062f,-0.070f,-0.078f,-0.086f,-0.094f,-0.102f,-0.108f,-0.108f,-0.104f,-0.096f,-0.085f,-0.072f,-0.058f,-0.042f,-0.032f,-0.028f,-0.026f},//3鲨 (#R9n68全删重画描点: 吻端腹缘-0.030=嘴开口楔形(旧-0.029同背缘点=圆球钝头根因), 腹峰-0.108, 全高峰0.258len L/H3.9)
        {-0.030f,-0.036f,-0.042f,-0.049f,-0.056f,-0.059f,-0.062f,-0.064f,-0.065f,-0.062f,-0.058f,-0.052f,-0.045f,-0.035f,-0.025f,-0.016f,-0.010f,-0.005f},
        {-0.010f,-0.014f,-0.018f,-0.022f,-0.025f,-0.033f,-0.036f,-0.039f,-0.039f,-0.037f,-0.033f,-0.028f,-0.023f,-0.019f,-0.015f,-0.012f,-0.010f,-0.008f},//5海豚 (#R9n66x: i5-i6 -0.027/-0.037跳0.010→-0.033/-0.036缓变(腹缘跳变CR过冲=环沟另一源)) (#R9n65c: 回滚尾柄收细实验)
        {-0.015f,-0.020f,-0.027f,-0.034f,-0.039f,-0.045f,-0.050f,-0.056f,-0.060f,-0.055f,-0.049f,-0.042f,-0.035f,-0.024f,-0.021f,-0.018f,-0.015f,-0.012f},//6鲸 (#R9n66e: 尾段i13-17 -0.027..-0.007急上收=尾柄下缘折角(侧视实锤断折观感)→-0.024..-0.012平行渐收与尾叶下根平滑相续)
        {-0.010f,-0.011f,-0.012f,-0.015f,-0.018f,-0.023f,-0.028f,-0.031f,-0.033f,-0.033f,-0.033f,-0.030f,-0.026f,-0.019f,-0.012f,-0.009f,-0.006f,-0.005f},
        {-0.011f,-0.012f,-0.014f,-0.018f,-0.021f,-0.026f,-0.031f,-0.038f,-0.045f,-0.043f,-0.041f,-0.035f,-0.028f,-0.020f,-0.013f,-0.010f,-0.008f,-0.005f},
        {-0.015f,-0.018f,-0.021f,-0.025f,-0.028f,-0.031f,-0.034f,-0.036f,-0.038f,-0.036f,-0.034f,-0.030f,-0.026f,-0.019f,-0.012f,-0.009f,-0.007f,-0.005f},
    };
    static const float skWidth[10][18] = {
        {0.008f,0.024f,0.038f,0.047f,0.054f,0.051f,0.047f,0.036f,0.025f,0.020f,0.016f,0.013f,0.009f,0.008f,0.008f,0.008f,0.009f,0.009f},
        {0.008f,0.026f,0.042f,0.052f,0.060f,0.055f,0.050f,0.038f,0.027f,0.022f,0.018f,0.014f,0.010f,0.009f,0.008f,0.008f,0.009f,0.010f},
        {0.007f,0.023f,0.036f,0.044f,0.050f,0.047f,0.043f,0.033f,0.023f,0.018f,0.014f,0.010f,0.007f,0.006f,0.006f,0.006f,0.007f,0.007f},
        // #R9n49: 大白鲨�?扁头 �?旧头�?.015-0.070锥形(渲染图实锤头�?, 真大白鲨
        // 头�?=体中�?5-90%且背�? 头�?加�?
        {0.160f,0.190f,0.205f,0.225f,0.215f,0.195f,0.175f,0.155f,0.135f,0.115f,0.095f,0.080f,0.068f,0.058f,0.052f,0.054f,0.056f,0.052f},//3鲨 (#R9n68全删重画: shark2.jpg俯视描点 — 宽铲头0.225len(旧0.078窄头差3倍), 体最宽胸鳍位, 尾柄0.052+龙骨i15-16微扩)
        // #R9n50: 风主标准�?ray.jpg)重�? �?鸢魟形�?筝盘: 前缘直线斜收+翼尖u0.47
        // 尖锐+后缘深凹�?��+吻突(标准图实�? 非蓝斑魟卵形! 深�?无斑风筝�?;
        // �?9n45系列按蓝斑魟卵形重�?已�?标准图推�?
        // #R9n56: 后缘深凹加深 �?鸢魟后缘深凹弧强�?85-90�?2+冲刺, 尾根收细)
        {0.030f,0.120f,0.220f,0.320f,0.410f,0.480f,0.530f,0.560f,0.580f,0.550f,0.460f,0.350f,0.250f,0.170f,0.110f,0.075f,0.055f,0.045f},
        {0.008f,0.026f,0.040f,0.052f,0.062f,0.059f,0.055f,0.042f,0.030f,0.024f,0.019f,0.014f,0.010f,0.010f,0.016f,0.020f,0.023f,0.025f},//5海豚 (#R9n66: 尾段i14-17加宽=尾柄侧扁龙骨(真宽吻海豚尾柄侧扁, 渲染实锤细棍))
        {0.030f,0.058f,0.072f,0.080f,0.086f,0.086f,0.082f,0.075f,0.065f,0.055f,0.045f,0.036f,0.030f,0.026f,0.024f,0.026f,0.028f,0.024f},//6鲸 (#R9n66瘦身配套: 全行重排 — 头段0.010/0.036/0.060→0.030/0.058/0.072 U形宽头(蓝鲸头俯视宽圆, 旧0.007半宽=刀刃头), 峰0.086移前(t0.22-0.28), 尾段i14-17龙骨0.024-0.028侧扁)
        // #R9n60o: 6鲸�?(上�?)体�?�?��段�?陷修�?�?�?.092/0.085/0.064/0.042(i5-i8
        // 体�?崩半)=背脊"屋脊棱线"+侧斜�?渲染图实�?, 真鲸体中后�?≈体�?5%
        // �?.095/0.088/0.078/0.062圆纺�?
        {0.007f,0.022f,0.034f,0.043f,0.049f,0.046f,0.042f,0.032f,0.022f,0.018f,0.014f,0.011f,0.008f,0.007f,0.007f,0.007f,0.008f,0.008f},
        {0.008f,0.025f,0.040f,0.050f,0.057f,0.053f,0.049f,0.038f,0.026f,0.021f,0.017f,0.013f,0.009f,0.008f,0.008f,0.008f,0.009f,0.009f},
        {0.008f,0.026f,0.041f,0.051f,0.059f,0.056f,0.052f,0.040f,0.028f,0.022f,0.017f,0.013f,0.009f,0.009f,0.016f,0.020f,0.023f,0.025f},//9海豚群 (#R9n66: 尾段龙骨同海豚)
    };
    // 均匀 18 �?Catmull-Rom 求�??(u∈[0,1], �?��复制) �?#R9n34 适配18点控�?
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
    // 骨架求�?�封�? 背缘/腹缘/半�? (len 比例)
    auto skBackZ  = [&](float t) { return crEval(skBack[variant], t); };
    auto skBellyZ = [&](float t) { return crEval(skBelly[variant], t); };
    auto skHalfW  = [&](float t) { return crEval(skWidth[variant], t) * 0.5f; };

    // �?�? 体形剖面: 非�?称鱼�?(#1709 v26) �?�?
    // �?in^0.72对称钟形=压扁土豆; �? 头部饱满�?��(rise^headK) + 峰后长锥缓降
    // (fall=1-v^1.45)^0.62 �?真鱼�?��: 钝圆�?峰在tPeak/尾柄�?
    auto hProf = [&](float t) -> float {
        float u = clampF01(t / p.tPeak);
        float rise = powf(sinf(u * 1.5708f), p.headK);
        float v = clampF01((t - p.tPeak) / (0.96f - p.tPeak));
        // #1699R9k15: fall v指数1.45�?.20 �?v=0.3(�?0%�?高度85%�?6%,
        // 收敛"腹中段下�?大肚�?海豚亲�?); 线�?��?�?1.0)保持
        float fall = powf(std::max(0.0f, 1.0f - powf(v, 1.20f)), 1.0f);
        float h = rise * fall;
        // 鲸�?�?海豚额隆 (#1699R9f3 分物种曲�?: headBlunt>0.6(�?=0.88平台
        // 箱头(蓝鲸吻�?宽平, �??方头=特征�?; �?.6(海豚)=额隆渐降�?�?
        // target从头�?.60到吻�?.88连续�?旧统�?平台=海豚方头+颈圈切面,
        // 侧�?"香肠�?根因, dbg26�??方头实锤)
        if (t < 0.34f && p.headBlunt > 0.01f){
            float hb = smooth01(clampF01((0.34f - t) / 0.34f));
            // #1699R9i4: 头�?fade �?headBlunt混合若填到t=0会把rise曲线压平�?
            // 垂直�?��切面(鲸�?头切面实�?; 混合系数在头�?%内线性归�?
            // 让rise曲线�?��收口成圆弧吻�?
            float headEndFade = smooth01(clampF01(t / 0.14f));
            if (p.headBlunt > 0.6f)
                h = mixf(h, 0.82f, 0.72f * p.headBlunt * hb * headEndFade);
            else
                // #R9f7: 0.92�?.62 �?旧强混合把头部原始弧线压平成"平顶+棱线"
                // #R9n58o: else分支�?eadEndFade �?渲染图实锤锦鲤吻�?��角切�?
                // (else分支无fade=�?��全量混合突变棱线), �?ade=圆弧�?��收口
                h = mixf(h, mixf(0.88f, 0.66f, hb), 0.62f * p.headBlunt * hb * headEndFade);
        }
        // #1699R9k16(风主亲�?"鸟喙"): 喙收缩归�?�?0.20×0.08len仍呈"尖细下弯
        // 鸟喙"(rise曲线前�?+喙收缩叠加成针状); 宽吻海豚吻短�? 额隆�?吻沟
        // 凹槽(下方高斯)已足够表�?�?喙收缩�?�? 头部=圆�?隆平滑过�?
        // (如需恢�?: 0.20深度×0.08len段bk收缩)
        if (false && p.beak > 0.5f && t < 0.08f){
            float bk = 1.0f - smooth01(clampF01(t / 0.08f));
            h *= 1.0f - 0.20f * bk;
        }
        // 海豚吻沟凹槽 (额隆后缝 t�?.075)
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
        // #R9n65c: 回滚0.30实验 — 0.30+样条收细让尾柄细到隐=尾叶视觉脱节(R9n62基线0.40)
        // #R9n9i4: pedB 0.30→0.10 — 渐降终点0.30=尾端恒高平头(管口残留);
        // #1699R9i4: pedB 0.30�?.10 �?渐降终点�?.30=尾�?恒高平头(管口残留);
        // 0.10×hMax�?px细尖(真海豚尾柄末�?-3%len�?
        float pedB = (p.tailMode == 1) ? 0.18f : 0.06f; // #R9n66: 鲸豚0.10→0.18 尾柄末端半高0.011-0.016len(渲染实锤尾柄末端细到黑缝不可见=与尾叶"断开"共犯)
        float pedFloor = (t > 0.7f) ? mixf(pedA, pedB, smooth01(clampF01((t - 0.7f) / 0.3f))) : 0.0f;
        return std::max(h, pedFloor) * p.hMax * humpT;
    };
    auto wProf = [&](float t) -> float {
        // 鳐鱼盘形: 前缘突圆+后缘内收菱形�? 翼尖在中后�?t�?.55, 翼展�?.4倍体�?
        if (p.flatBody > 0.01f) {
            float u = clampF01((t - 0.02f) / 0.96f);
            // #1699R9n31: 后掠回调+�?锋全�?�?v102正俯视实锤构图本�??�?���?
            // "45°斜翼"观感=翼尖u0.74+后缘55%强收=过度后掠(真蓝斑魟后掠�?5°);
            // 峰回0.65/内收0.35/�?.9=轻微后掠圆翼; �?锋阈�?.55�?.85(disc>0.55
            // 区域全厚=前缘V折剪影条纹仍�?
            float discF = powf(sinf(clampF01(u * 1.55f) * 1.5708f), 0.9f);
            float discB = 1.0f - 0.35f * smooth01(clampF01((u - 0.65f) / 0.35f));
            float disc = discF * mixf(1.0f, discB, smooth01(clampF01((u - 0.60f) / 0.10f)));
            disc = (std::max)(disc, 0.28f * smooth01(u / 0.12f));
            float sweep = 1.0f - 0.10f * smooth01(clampF01((u - 0.55f) / 0.45f));
            // #1699R9k7: 盘体重构 �?�?hProf(t)×flat×(0.55+0.85disc): rise^0.7
            // �?��高度0.33不收�?盘体"圆�?矩形"(DEBUG实锤非菱�?; �?disc 菱形
            // 主�?+�?��体腔�?头胸部圆�?, 盘�?收尖成真翼形
            // #1699R9n10: 体腔�?.15�?.30 �?v79渲染图实锤盘体太薄两面�?�色
            // (远翼背面蓝紫+近翼腹面白同帧可�?分色�?��), 加厚后俯视以背面为主
            return p.hMax * p.flat * disc * sweep + hProf(t) * p.flat * 0.06f; // #R9n14: 0.30�?.06 体腔隆起窄条�?��台阶=盘前缘梳齿锯齿根�?0.96宽vs盘�?仅SN16�?-2�?
        }
        // 宽度峰略后于高度�?(鱼最宽�?在胸鳍后�? �?头部圆润不呈楔形
        // #8202: 头�?宽度收口 �?�?w=mixf(t,tPeak,0.18)在t�?时tw=0.061>0=
        // 头�?�?��宽度不减(高清帧实锤海�?鲸头�?垂直切面�?), 平切感的宽度
        // 维度根源! t<0.03-0.18段平滑过渡到t(宽度随高度同步收�?, 之后恢�?前移
        // #R9n60f: 前移系数0.18�?.28(鲸帧实锤头部扁喙�?头�?仅体�?0%, 真座
        // 头鲸头�?≈体�? 头�?宽度更饱�?
        float tw = mixf(t, p.tPeak, ((variant == 6) ? 0.28f : 0.18f) * smooth01(clampF01((t - 0.03f) / 0.15f)));
        return hProf(tw) * p.flat;
    };


    // �?�? 尾鳍: #1709 v26 连体单扇�?11辐�?�?�?�?
    // vision判决: 7×3辐�?=板片拼接多边形感 �?11×4加密+双叶平滑半径包络(凹口圆滑无折�?
    // 鲨�?形尾: upLen1.68≫loLen0.56 (真鲨heterocercal上叶�?; 鲸豚水平�? 展向±X;
    // 鳐鞭�? 窄幅细长渐尖
    {
        // �?�? #R9n61ae: 水平�?鲸豚)�?小可靠几�?�?辐条扇面系统反�?失败
        // (�?��镰刀/双板分�?/深蓝细鞭 全部渲染实锤), 改尾柄极点双叶三角翼:
        // 内根埋尾柄末�?y0.10len, 侧影高rootThick)+外尖(±xr, 尾后0.06len,
        // 下反0.10len), 每叶3顶点1三�?, 侧影=月牙三�?/�??=双三角翼
        // ══ #1699R9n66(#8234鳍尾脱节根治): 鲸豚尾叶=真实月牙双叶带式曲面 ══
        // 旧4顶点三角翼实锤(俯视渲染图): 两根细长棍V形展开, 无月牙轮廓/无弦向宽度/
        // 无中央凹口/叶尖无后掠(yTipE仅-0.05len几乎不后伸)=尺状脱节根因。
        // 真海豚/蓝鲸尾鳍(dolphin.jpg/whale1.jpg): 尾柄极点连续展开的月牙双叶:
        // 叶尖后掠0.26len+弦长月牙包络(根0.045->峰0.13->尖0.045len)+中央凹口+
        // 叶尖缓下反(真尾叶近水平, 旧26度过陡)。拓扑恒定: 每叶span8xchord2=
        // 16quads/32tri, 双叶64tri + 零quad32个(64tri) = 128tri/256v(与扇面分支对齐)
        if (p.tailMode == 1) {
            bool isDolphinTailE = (variant == 5 || variant == 9);
            float xrE   = (isDolphinTailE ? 0.200f : 0.160f) * p.len; // 叶尖展向半长(#R9n66q: 0.195→0.16 62°斜视弦压缩0.47×=显示长宽比3.5:1剪刀实锤, 收展+扩弦=真月牙1.5:1)
            float yBase = 0.083f * p.len;            // 叶根锚定尾柄上翘末端(身体尾柄极点y=len×0.09×0.92=bendUp, #R9n66修渲染实锤断开悬浮)
            float swK   = 0.26f * p.len;             // 叶尖后掠总量(#R9n66m: 0.20→0.26 俯视实锤两叶夹角100°过大(真鲸≈60-70°), 加强后掠收夹角+成月牙尖角)
            const int nSE = 8;                       // span段数
            auto leafVert = [&](float f, int cK, float sx, float* o) {
                // cK: 0=前缘LE 1=中弦MID 2=后缘TE
                // #R9n66c: 叶根spanX归0(旧wPedT外移=叶根与尾柄轴线间12px黑楔缝实锤);
                // 左右叶从轴线对称展开侧视拼成连续带, 完全贴合尾柄末端
                // #R9n66f: 叶尖圆弧收口(0.80→1.0收25%)消除末端锯齿(侧视实锤LE/MID/TE
                // 深度交错在8span离散下=锯齿碎叉观感; 真叶尖=圆弧收口)
                float spanX = xrE * powf(f, 0.85f) * (1.0f - 0.40f * smooth01((f - 0.80f) / 0.20f > 1.0f ? 1.0f : ((f - 0.80f) / 0.20f < 0.0f ? 0.0f : (f - 0.80f) / 0.20f)));
                // 前缘: 根部前伸0.025len埋入尾柄内(f=0处体内) → 后掠弧线到叶尖
                float yLE = yBase + 0.025f * p.len * (1.0f - f) - swK * powf(f, 1.15f);
                // 弦长月牙包络: 根0.055 -> f约0.5峰0.16 -> 尖0.055(len比例)
                // (#R9n66d: 0.045/0.115→0.055/0.145加宽 — 俯视实锤叶窄直弱月牙,
                // 真蓝鲸俯视尾叶=宽阔月牙whale1.jpg)
                // 弦长月牙包络: 峰值靠根(f≈0.3)向外渐收=真月牙"凹口外连续变宽再收尖"
                // (#R9n66t: 旧sinf峰f=0.53=梭形叶中段宽两头尖=剪刀叶实锤)
                float chord = p.len * (0.070f + 0.260f * powf(f, 0.35f) * (1.0f - f * 0.75f));
                // 中央凹口: 近中缝(f<0.34)后缘上提(凹口深0.090len=俯视清晰深V)
                float notch = (f < 0.34f) ? powf((0.34f - f) / 0.34f, 1.5f) * 0.090f * p.len : 0.0f;
                // 下反: 恒+0.016len完全平展(#R9n66p: 尖部下倾-0.015实锤62°斜视=叶朝
                // 下垂甩"兔耳"; 真蓝鲸俯拍尾叶=完全平展月牙, 侧视薄边由倾角自然呈现)
                float dipZ = p.len * 0.016f;
                float yv, zv;
                if (cK == 0)      { yv = yLE;                zv = dipZ; }
                else if (cK == 1) { yv = yLE - chord * 0.5f; zv = dipZ; } // MID(#R9n66r: 拱度归零纯平叶面 — 0.020拱在62°斜视投影=MID点错位交叉X节点实锤, 纯平=俯视完整月牙)
                else              { yv = yLE - chord + notch; zv = dipZ; }
                // (#R9n66k: 尾叶默认25°下挥姿态 — 绕叶根X轴旋转: 真实鲸豚游动照
                // 片尾叶多处于挥动相(上/下举30-60°), 平游静帧水平叶=物理薄边4px
                // =铁丝鞭观感实锤; 下挥25°后侧视弦向月牙轮廓全展现chord×sin25°≈12px,
                // 俯视月牙仅×cos25°=0.91保留)
                // (#R9n66n: 下挥15°证伪 — 俯视实锤叶面投影扭曲成"兔耳"两片分离椭圆,
                // 月牙轮廓全毁; 真蓝鲸俯拍=平展完整月牙whale1.jpg, 恢复0°平展,
                // 侧视薄边=物理真实(侧平视鲸尾叶本就薄))
                const float tiltR = 0.0f;
                float uu = 0.02f + 0.96f * f;
                float vv = (cK == 0) ? 0.05f : ((cK == 1) ? 0.45f : 0.90f);
                float yr = yv - yBase;
                o[0] = sx * spanX;
                o[1] = yBase + yr * cosf(tiltR) - zv * sinf(tiltR);
                o[2] = yr * sinf(tiltR) + zv * cosf(tiltR);
                o[3] = uu; o[4] = vv;
            };
            static float vA0[5], vA1[5], vA2[5], vA3[5], vB0[5], vB1[5], vB2[5], vB3[5];
            for (int sideK = 0; sideK < 2; sideK++) {
                float sx = (sideK == 0) ? 1.0f : -1.0f;
                for (int si = 0; si < nSE; si++) {
                    float f0 = (float)si / nSE, f1 = (float)(si + 1) / nSE;
                    // LE-MID quad
                    leafVert(f0, 0, sx, vA0); leafVert(f0, 1, sx, vA1);
                    leafVert(f1, 1, sx, vA2); leafVert(f1, 0, sx, vA3);
                    addQuad(vA0[0],vA0[1],vA0[2], vA0[3],vA0[4],
                            vA1[0],vA1[1],vA1[2], vA1[3],vA1[4],
                            vA2[0],vA2[1],vA2[2], vA2[3],vA2[4],
                            vA3[0],vA3[1],vA3[2], vA3[3],vA3[4],  0,0,1);
                    // MID-TE quad
                    leafVert(f0, 1, sx, vB0); leafVert(f0, 2, sx, vB1);
                    leafVert(f1, 2, sx, vB2); leafVert(f1, 1, sx, vB3);
                    addQuad(vB0[0],vB0[1],vB0[2], vB0[3],vB0[4],
                            vB1[0],vB1[1],vB1[2], vB1[3],vB1[4],
                            vB2[0],vB2[1],vB2[2], vB2[3],vB2[4],
                            vB3[0],vB3[1],vB3[2], vB3[3],vB3[4],  0,0,1);
                }
            }
            // 等拓扑补齐: (128tri - 64tri)/2 = 32零quad(4重合顶点在叶根, 零面积无像素)
            // (架构约束: 变体间顶点/索引数必须恒等, 否则VS固定偏移寻址错位读邻变体几何)
            for (int zQ = 0; zQ < 32; zQ++) {
                uint16_t zB = (uint16_t)m.vertices.size();
                for (int k = 0; k < 4; k++)
                    m.vertices.push_back({0.0f, yBase, 0.0f, 0.0f, 0.5f, 0.f, 0.f, 1.f});
                pushTri(zB, zB + 1, zB + 2);
                pushTri(zB, zB + 2, zB + 3);
            }
        } else {
        // #R9n60p: nSpoke 11�?7 �?z-test实锤尾叶"碎片�?(11辐在侧�?投影下辐�?
        // 边缘�??=碎蓝�?, 17�?碎片细化到�?觉连�? 三�?预算+48tris�?68<1000�?
        const int nSpoke = 17, nSeg = 4;
        // #1699R9f: 水平�?鲸豚)根深 �?侧�?时根部�?�?��画身体�?�? �?埋入无断�?
        // #R9n60r: 水平尾埋�?.10�?.03len �?真实渲染图实�?�?��体形"=尾叶�?
        // 在t0.84过早长出�?��尾柄渐细�?尾柄细部全�?叶盖�?! 浅埋0.03=叶根
        // 贴尾�?���?t0.95), 尾柄长渐细完全可�?真海豚剪�?
        float yRoot = ((p.tailMode == 1) ? 0.03f : 0.100f) * p.len;
        // #1699R9f2: 鲸豚尾�?上翘 �?真海�?鲸尾柄末段向上弯(侧影尾部上扬�?��),
        // 尾鳍根严格挂在与�?���?��相同的上翘量之上, 保持原yRoot体内埋深 �?无断�?
        // #R9n61ad: 尾叶根锚定尾柄极�?�?14:13渲染实锤尾叶"蓝色镰刀�?��脱�?"
        // (bendRoot²插�?�锚点与尾柄极点�?��终点错位+渐细尾锥细尖=黑缝); 直接�?
        // 尾柄极点y(0.09len×bend1.0)+rootFwd前伸覆盖尾柄�??
        float tRoot = 1.0f - yRoot / p.len;
        float bendRoot = smooth01(clampF01((tRoot - 0.78f) / 0.22f));
        float yRootUp = p.len * 0.09f * 0.92f;
        // #R9n58: 鲨上叶根锚高×1.8 �?�??/侧�?渲染实锤上叶"细长柳叶�?"(根高仅尾�?
        // 半厚0.029len), 真大白鲨上叶根部覆盖整个背半�?�?.058len)后渐细上�?宽新�?
        // #1699R9m: 尾鳍根锚定切骨架 �?hPed/halfH 用尾柄�?骨架半厚(背腹�?2),
        // 与身体环�?��剖面同源(�?hProf 与�?架脱�?
        float hPed = (skBackZ(0.94f) - skBellyZ(0.94f)) * 0.5f, wPed = skHalfW(0.94f) * 2.0f;
        // #R9n60n: ×3.0→�?.4根锚贴背�?�?渲染图实锤上叶根�?��背线上方0.06len
        // (3.0×hPed=0.087len vs 背缘0.024len=�?��观感), 宽新月�?义应由叶辐�?/
        // 弦长承担而非根位�?��; 1.4×=根略盖背�?
        float zRootU = (variant == 3) ? hPed * 1.4f : hPed, zRootL = -hPed;
        // #1699R6: 鲸豚水平尾叶展向宽度基于体长(真鲸尾叶半�?�?.12×体长) �?
        // hMax现实化下调后wPed塌缩把尾叶拖成细�?vision: 鲸尾细尖≠�?尾叶)
        // #1699R9e: 0.125�?.16 展�?(蓝鲸宽圆尾叶, 细长尖叶观感�??)
        // #1699R9n41: 0.19�?.24 尾叶再展�?真�?吻海豚全展≈0.24len, 61°�??�?
        // 尾叶深度投影压缩后仍明显�??)
        // #R9n51: 0.24�?.30 �?标准图dolphin.jpg实锤大月牙尾�?侧�?投影压缩�?
        // 仍需显著), 0.24偏小
        float lenU = p.upLen * p.tailLen * p.len;
        float lenL = p.loLen * p.tailLen * p.len;
        // #R9n61ab: 0.24�?.28(xr0.24+rootThick0.16渲染实锤细鞭, 0.28+下反0.22=月牙侧影)
        float xr = (p.tailMode == 1) ? 0.28f * p.len : wPed * 0.35f;
        // #R9n66: 凹口半径重推导 — 旧(1-forkD)×max×0.55+0.45avg(1-forkD)实锤叉过深
        // (鲑rNotch0.27len=叶长52%=尾鳍两根细须根因; 真叉尾凹口深仅叶长20-28%)。
        // 新: rNotch=max×(1-forkD×0.55) 鲑0.40len(凹口23%)/锦鲤0.395(圆尾浅凹)/杂鱼0.065
        float rNotch = std::max(lenU, lenL) * (1.0f - p.forkD * 0.55f);
        // 辐�?: 上叶→凹口→下叶连续 (#1699R6: aTop 0.50+0.25s�?.22+0.14s �?
        // �?7°上翘×upLen1.68=�?��巨剑(vision判决); 新上叶主轴贴近体轴延长线,
        // 尾尖上翘由sin(ang)×ln小�?度提�?= 真鲨�?贴体后伸+尾部上翘")
        // #R9n61a: �?.30�?.55rad(31°) �?shark1.jpg实锤真大白鲨上叶轴≈35-40°上翘,
        // �?.30(17°)上叶近水平细�?两根细叉观感; 配合弦向宽度CW(�?成�?阔新�?
        float aTop = (p.tailMode == 2) ? 0.0f : ((variant == 3) ? 0.55f : (0.22f + 0.14f * p.sweepU));
        // #R9n61a: 鲨下�?0.20�?0.42rad(-24°) �?shark1.jpg下叶朝后下伸清晰�?��
        float aBot = (p.tailMode == 2) ? 0.0f : ((variant == 3) ? -0.42f : -0.32f);
        float notchK = 0.5f;
        auto lobeR2 = [&](float f) -> float {
            if (p.tailMode == 2)
                return mixf(lenU * 0.22f, lenU, f);            // �?��: 渐尖长刺
            if (f <= notchK)
                return mixf(lenU, rNotch, powf(smooth01(f / notchK), 1.25f));
            return mixf(rNotch, lenL, powf(smooth01((f - notchK) / (1.0f - notchK)), 1.0f));
        };
        for (int sI = 0; sI < nSpoke - 1; sI++)
        for (int rJ = 0; rJ < nSeg; rJ++) {
            float fA = (float)sI / (nSpoke - 1), fB = (float)(sI + 1) / (nSpoke - 1);
            float gA = (float)rJ / nSeg, gB = (float)(rJ + 1) / nSeg;
            auto vert = [&](float fSpan, float g) -> float* {
                float ang = mixf(aTop, aBot, fSpan);           // 辐�?: 上叶→下叶连�?
                float ln = lobeR2(fSpan);
                static float out[3];
                if (p.tailMode == 1) {
                    // 水平�?鲸豚): 水平板面(法线Z) 展向±X对称
                    // #1699R9e(风主#8039"尾部脱�?�?��"根因): �?out[0]=xr+cos(ang)ln·g
                    // 全部顶点从X=+0.125len起�?, 而身体半宽仅~0.008 �?尾鳍整体�?��
                    // 体侧11%len, 侧�?X压缩看不�? �??(0.16)完全暴露=�?��的三角片�?
                    // �? 展向 spanS∈[-1,1] 对称, 根部X=±wPed(尾柄半�?贴体), 叶尖全展;
                    //     弦向-Y后伸: �?���?凹口rNotch)/叶尖�?lobeR2)+叶尖后掠�?
                    // #1699R9f2(侧�?尾鳍消失根治): �?out[2]=(zRootU+zRootL)*0.5*(...)
                    // �?0(zRootU=-zRootL) �?尾叶全部顶点z=0, 侧�?(z=屏幕垂直)
                    // 投影成一条线, �??正常侧�?消失(DEBUG26分区图实�?!
                    // �? 叶尖下反角spanS²·0.30xr(真海豚尾叶浅V下垂, 侧�?=下后�?
                    // 叶尖) + 根部厚度过渡0.45·zRootU(1-g)(与尾柄截面�?�?
                    float spanS = fSpan * 2.0f - 1.0f;             // -1左叶尖..0中部..+1右叶尖
                    float chord = lobeR2(fSpan);                   // 展向位弦长
                    float sweepC = 0.18f + 0.18f * p.sweepU;       // 叶尖后掠比例
                    float spanTip = xr * 0.45f + chord * 0.85f;    // 叶尖半展
                    out[0] = spanS * mixf(wPed, spanTip, g);       // 根±wPed贴体 → 尖全展
                    float chordMix = chord;
                    if (fSpan < 0.45f)      chordMix = mixf(chord, lenU, smooth01(g) * clampF01((0.45f - fSpan) / 0.15f));
                    else if (fSpan > 0.55f) chordMix = mixf(chord, lenL, smooth01(g) * clampF01((fSpan - 0.55f) / 0.15f));
                    // #R9n65: 回滚R9n64b/c实验参数(0.12/0.50等) — 该分支只服务
                    // tailMode0/2竖尾鱼(锦鲤圆尾/鲑叉尾/鲨新月), 0.55弦=验收过形态;
                    // R9n64b/c误把鲸豚尾叶问题修到了这里(鲸豚实际走L1868紧凑翼)
                    float rootFwd = 0.14f * p.len;
                    out[1] = yRootUp + rootFwd * (1.0f - g * g)
                           - g * chordMix * (0.55f + sweepC * fabsf(spanS))
                           - 0.04f * chordMix * g;
                    bool isDolphinTail = (variant == 5 || variant == 9);
                    float rootThick = (p.tailMode == 1) ? (isDolphinTail ? 0.160f : 0.125f) * p.len : zRootU * 1.3f;
                    out[2] = -(spanS * spanS) * xr * 0.15f * g
                           + spanS * chordMix * 0.01f * (1.0f - g)
                           + rootThick * (0.5f - g * g * g * 0.55f);
                } else {
                    // 竖尾/�?��: 连体扇面展向±Z, 指向-Y, 板面法线X
                    // #1699R9n25: �?��(tailMode2)zLine幅度×2.5 �?�?���?薄边"朝相�?
                    // �?px�?v93实锤), 真鳐�?��基粗�?.03len圆柱渐细
                    // #R9n45: ×2.5�?0 �?61°�??�?��板侧对相机只见板缘细�?渲染图实�?-2px)
                    // #R9n45e: 10�?.5 �?FishBase尾基粗≈盘�?4%(0.034单位�?3px), 10×根半�?
                    // =35px�??�?倍过�?渲染图实锤�?裙边); tapering保留
                    // #R9n45f: 保持粗�?再渐�?�?真魟尾基粗保持前1/3再渐�?stout tapering
                    // FishBase), 旧线性渐细从盘缘即细=全程细针(渲染图实�?
                    float zLine = mixf(zRootU, zRootL, fSpan) * ((p.tailMode == 2) ? 3.5f * (1.0f - 0.85f * smooth01(clampF01((g - 0.15f) / 0.75f))) : 1.0f);
                    out[0] = 0.0f;
                    // #1699R9n2(渲染图实锤鲨/�?锦鲤尾鳍与尾柄黑�?�?��): 根部�?
                    // y=yRoot单线改根弦带 �?前缘0.06len/后缘0.04len向头侧前伸�?�?
                    // 尾柄�??(真鲨尾鳍根弦�?.08-0.12len包住尾柄), �?��处归零保凹口,
                    // |fSpan-0.5|×2 V形谷: �?��全量前伸/�?��0, g�?线�?�归零不影响叶形
                    // #1699R9n18: �?��(tailMode2)恒定根弦0.05len �?�?��连续渐尖无凹�?
                    // V形谷�?��在中缝归零致�?��根细=与盘体�?接缺�?v87�??实锤)
                    // #R9n45: 鳐鞭尾(tailMode2)恒定根弦0.025len(渲染图实锤鞭尾根宽板,
                    // FishBase: 尾stout渐细根应细出))
                    // #R9n66: 竖尾根弦=基础0.030+两侧增量 — 旧中缝|fSpan-0.5|×2归零
                    // 实锤尾鳍与尾柄中缝断开=细须脱节根因; 真鱼尾根弦带连续包住
                    // 尾柄(凹口只应出现在后缘不在根部)
                    float rootExt = (p.tailMode == 2)
                                  ? 0.025f * p.len
                                  : (0.030f + mixf(0.060f, 0.030f, fSpan) * fabsf(fSpan - 0.5f) * 2.0f) * p.len;
                    // #R9n61a: 竖尾弦向宽度CW �?旧辐条式单轴扇面(每辐条沿叶轴�?�?
                    // 无垂直展�?=鲨尾"两根细叉+大豁�?根因(shark1.jpg实锤真大白鲨
                    // 上下叶均为�?阔月�? 弦长�?.5-0.6×叶长)。新: 每辐条垂直叶轴加
                    // 弦�?包络(�?���?根尖收尖 pow(g,.35)×(1-g^3.2)), 凹口�?��条按
                    // 叶长比例缩窄保V形凹口清晰�?�弦向朝凹口�?上叶CCW/下叶CW)
                    float cwEnv = 0.0f;
                    // #R9n61i: CW弦�?forkD门控 �?渲染实锤锦鲤圆尾(forkD0.22)加CW�?
                    // 凹口区辐条细丝乱�?"�?���?; 真圆�?浅叉=连续扇面无需弦�?,
                    // forkD>0.3渐入�?��(杂鱼0.45/�?.42/鲨走专用两叶�?��)
                    float cwGate = clampF01((p.forkD - 0.30f) / 0.20f);
                    if (p.tailMode != 2 && cwGate > 0.01f) {
                        bool upLobe = (fSpan < 0.5f);
                        float lobeLen = upLobe ? lenU : lenL;
                        float wMax = upLobe ? 0.50f * lenU : 0.55f * lenL;
                        cwEnv = wMax * (1.0f - powf(g, 3.2f)) * powf(g, 0.35f)
                              * (ln / std::max(0.001f, lobeLen)) * cwGate;
                    }
                    float chordY, chordZ;
                    if (fSpan < 0.5f) { chordY = -sinf(ang) * cwEnv; chordZ = -cosf(ang) * cwEnv; }
                    else              { chordY =  sinf(ang) * cwEnv; chordZ =  cosf(ang) * cwEnv; }
                    // #R9n61g: 大白鲨尾=两片�?��厚叶 �?通用扇面辐条角连�?���?
                    // (aTop→aBot)+CW弦�?随辐条扭�?渲染实锤"�?���?���?; shark1.jpg
                    // 实锤真鲨�?上叶(�?5°上翘)+下叶(�?25°)两片共向厚叶, 根弦�?
                    // 尾柄分布, 凹口=两叶凹口侧叶尖间V缺口
                    if (variant == 3 && p.tailMode == 0) {
                        bool up = (fSpan < 0.5f);
                        float f2 = up ? fSpan * 2.0f : (fSpan - 0.5f) * 2.0f; // 0=缘侧 1=凹口�?
                        // #R9n61o: 上叶细长�?�?渲染实锤帆状(0.55rad×0.36len全辐�?
                        // 竖帆): 真大白鲨上叶=后伸为主长弯�?(aTop0.42=24°)+凹口�?
                        // 强衰�?.55+根弦�?.020
                        float band = 0.045f * p.len; // #R9n66: 0.020→0.045 两叶根弦加宽包住尾柄(渲染实锤尾两薄片与细腰断点)
                        float y0 = yRoot + rootExt * (1.0f - g);
                        float z0 = up ? (zRootU - f2 * band) : (zRootL + f2 * band);
                        float angF = up ? (0.42f - f2 * 0.28f) : (-0.42f + f2 * 0.30f);
                        float lnF = up ? lenU * (1.0f - f2 * 0.55f) : lenL * (1.0f - f2 * 0.40f);
                        out[1] = y0 - cosf(angF) * lnF * g;
                        out[2] = z0 + sinf(angF) * lnF * g;
                        return out;
                    }
                    out[1] = yRoot + rootExt * (1.0f - g) - cosf(ang) * ln * g + chordY;
                    out[2] = mixf(zLine, sinf(ang) * ln, g) + chordZ;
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
            // #1699R9e: 水平�?鲸豚)板面在XZ �?法线必须朝Z(上下) �?
            // 旧传(1,0,0)=法线朝侧, �??NdotL=0尾叶全黑("尾部脱�?"伴生观感)
            if (p.tailMode == 1)
                addQuad(x00,y00,z00, u0,vA,  x01,y01,z01, u0,vB2,
                        x11,y11,z11, u1,vB2, x10,y10,z10, u1,vA,  0,0,1);
            else
                addQuad(x00,y00,z00, u0,vA,  x01,y01,z01, u0,vB2,
                        x11,y11,z11, u1,vB2, x10,y10,z10, u1,vA,  1,0,0);
        }
        } // #R9n61ae else: 竖尾/�?��旧扇�?水平尾走上方三�?翼新几何)
    }

    // �?�? 背鳍: 9列�?�?镰刀�?�� (#1699R6: 5×3�?×4 �?�?列在镰刀包络剧变�?
    // 呈阶�??�?vision: �?��碎片); 加密后高度连�?���?整体连续曲面�? �?�?
    {
        const int nCol = 9, nRow = 4;
        for (int cI = 0; cI < nCol; cI++)
        for (int rJ = 0; rJ < nRow; rJ++) {
            float fA = (float)cI / nCol, fB = (float)(cI + 1) / nCol;
            float gA = (float)rJ / nRow, gB = (float)(rJ + 1) / nRow;
            auto vert = [&](float fcol, float g) -> float* {
                float tc = std::min(p.dPos + p.dLen * fcol, 0.90f);
                float yc = p.len * (1.0f - tc);
                // #1699R6: 鳍根深扎体表(hProf*0.80) �?�?��鳍根(vision: 背鳍碎片漂浮)根因
                // #1699R9m: 鳍根锚定切�?架背�?(略埋入�?.90)
                // #1699R9n6: 0.90�?.78 �?v75渲染图实锤背�?蘑菇�?��"(鳍底平线段贴
                // �?��弧两�?���?, 深埋0.78让鳍根完全没入体�?
                // #8202: 0.78�?.95贴背�?�?风主"鳍与�?��脱节", 深埋贴背�?
                float zc = skBackZ(tc) * 0.95f;
                // #1699R6: 镰刀包络 �?峰位0.30+前缘^0.5陡直前缘
                // #1699R9g: 后缘指数1.5�?.2+0.8�?.65 �?后缘�??�收�?真镰�?后凹�?
                // #R9n50: 前缘指数per-species �?�?.62陡直三�?尖顶(大白鲨背�?;
                // 海豚�?.35�?��凸前�?标准图dolphin.jpg�?��背鳍, 旧全�?0.62�?
                // 海豚背鳍变方帆实�?
                // �?�? #8202 背鳍=三�?�?风主明确要求) �?�?
                // �?pk(sinf�?×dp2(凹弧)镰刀包络=渲染圆帽/�?��观感;
                // �?线�?�三�?�?前缘直线升至顶点(pkPeak)+后缘直线降回,
                // dSwp整体后掠=风主�?��"背鳍�?��角形"
                // #R9n60: �?海豚顶点后移0.55(�?��背鳍顶点偏后, 三�?形�?义不�?
                const float pkPeak = (variant==5||variant==9) ? 0.50f : ((variant==6) ? 0.55f : 0.40f);
                float triH = (fcol < pkPeak) ? (fcol / pkPeak)
                                             : clampF01(1.0f - (fcol - pkPeak) / (1.0f - pkPeak));
                float H = p.dH * p.hMax * triH;
                bool degen = (H < 0.004f);              // �?��零面�???�?恒定顶点�?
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

    // �?�? �?��背鳍/脂鳍 + �?�? �?×2 (鲑脂�?鲨二�?鲑臀�? �?�?
    {
        const int nC = 2, nR = 2;
        for (int finK = 0; finK < 2; finK++) {   // 0=二背(背侧) 1=�?(腹侧)
            float hFin = (finK == 0) ? p.d2H : p.aH;
            float tPos = (finK == 0) ? p.d2Pos : p.aPos;
            // #1709(v26): 不再continue跳过! v25跳过导致变体间顶点数不匹�?
            // (实测fsv4/6=1488 vs fsv0=1536) �?合并mesh按均�?切片�?�?fsv4/5/6/9
            // 顶点串扰读进相邻变体几何=鱼形崩坏根因之一。矮鳍改为零面积�?�?
            // (g塌缩同点→零面积→无光栅化→无z-fighting), 顶点数恒�?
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
                    // #1699R9m: 二背/�?鳍锚定切骨架 (背鳍面→背缘/�?鳍面→腹�?
                    float zc = sideZ * (finK == 0 ? skBackZ(tc) : skBellyZ(tc)) * 0.88f;
                    float hH = degen2 ? 0.0f : hFin * p.hMax * 0.8f;
                    float zTip = zc + sideZ * hH;
                    float yTip = yc - hH * 0.5f;
                    static float out[3];
                    float gg = degen2 ? 0.0f : g;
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

    // �?�? 胸鳍�? 3×3×2 (�?巨翼主体; 锦鲤=飘带长垂; �?刚硬后掠) �?�?
    {
        const int nC = 3, nR = 3;
        float tPec = (variant == 6) ? 0.15f : 0.26f; // #R9n66m: 鲸0.26→0.15 俯视实锤胸鳍在体中后(真蓝鲸胸鳍位于体前1/4头后whale1.jpg) (#R9n38: 0.30→0.26 鲨胸鳍鳃裂前)
        float y0 = p.len * (1.0f - tPec);
        // #1699R9m: 胸鳍根锚定切骨架腹缘/半�?
        float z0 = skBellyZ(tPec) * 0.80f;
        for (int sideK = 0; sideK < 2; sideK++) {
            float sx = (sideK == 0) ? 1.0f : -1.0f;
            // #8202: 根部x 1.8�?.9半�? �?旧根部悬空体�?.8半�?=鳍与�?��脱节
            // (风主点名"和身体脱�?), 0.9=根部埋入体内�?��长出
            float xRoot = sx * skHalfW(tPec) * 0.9f;
            float uBase = 2.02f + 0.48f * sideK;
            for (int cI = 0; cI < nC; cI++)
            for (int rJ = 0; rJ < nR; rJ++) {
                float fA = (float)cI / nC, fB = (float)(cI + 1) / nC;
                float gA = (float)rJ / nR, gB = (float)(rJ + 1) / nR;
                auto vert = [&](float fcol, float g) -> float* {
                    float span = p.pecLen * p.len;
                    // 展向: 外±X+�?Y+�?Z; 弦向: 略后掠变�?
                    float ux = sx * cosf(p.pecSweep * 0.9f);
                    float uy = -sinf(p.pecSweep * 0.9f) * 1.1f;
                    // #1699R9n2(渲染图实锤全变体"胸鳍细�?"): pecDrop×0.55+弦向0.22span
                    // 下垂使鳍面近垂直下挂 �?斜俯�?61°)�??刃状窄条。真�?鲑胸鳍游�?
                    // �?��水平外展(下�??5-30°), �??�??宽三角翼 �?下垂系数0.55�?.20/
                    // 弦向z�?.22�?.08, 鳐flatBody巨翼仍用原�??盘面即翼)
                    // #R9n59c: �?海豚(tailMode1)dropK 0.20�?.45 �?渲染实锤侧�?水平
                    // 大翼(透�?下X展开翼面全可�?, 真鲸豚胸�?体侧斜下45°垂叶
                    float dropK = (p.flatBody > 0.5f) ? 0.55f : ((p.tailMode == 1) ? 0.45f : 0.20f);
                    float uz = -p.pecDrop * dropK;
                    // #1709 v26 �?��翼状: 展向2次卷�?翼尖后掠下弯) + 弦向camber凹弧
                    // (旧纯平面quad=纸板直鳍)
                    // #1699R9e(风主"胸鳍细黑�?): 旧弦向仅0.22span起伏=带状非叶�?�?
                    // 新�?弦向后伸0.25~0.45span(根部�?尖部�?=真实叶状鳍面
                    static float out[3];
                    out[0] = xRoot + ux * span * fcol;
                    // #R9n59d: 弦向纵深0.50�?.28(鲸帧实锤胸鳍�?.14len=巨镰,
                    // 真座头鲸胸鳍窄叶宽≈0.06len)
                    // #R9n60: 后缘波浪sin(fcol×9)×0.05span �?高清帧实锤胸�?�?��
                    // 边菜�?"(真鲸胸鳍�?柔软波浪, FishBase: scalloped trailing edge)
                    out[1] = y0 + uy * span * fcol - 0.30f * span * g * sinf(p.pecSweep)
                           - 0.20f * span * fcol * fcol
                           - g * span * 0.28f * (0.55f + 0.45f * fcol)
                           - 0.30f * span * sinf(fcol * 3.5f) * g;
                    // #R9n59b: 弦向camber 0.12�?.35×span(非鳐) �?侧�?胸鳍"窄直�?"
                    // 根因=弦向无弯�?静�?�帧实锤), 真鲸胸鳍侧�?=宽弯月叶(叶�?来自
                    // 弦向曲面投影); 0.35×0.34len=0.12len�?��
                    // #R9n59c: camber 0.35�?.18 �?0.35�?��过�?(渲染实锤胸鳍巨大
                    // 叶片≈体�?, 0.18折中=侧�?叶�?�??且不喧�?夺主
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

    // �?�? 腹鳍�? 2×2×2 (腹侧小鳍) �?�?
    {
        const int nC = 2, nR = 2;
        float tPel = 0.45f;
        float y0 = p.len * (1.0f - tPel);
        // #1699R9m: 腹鳍根锚定切骨架腹缘/半�?
        float z0 = skBellyZ(tPel) * 0.85f;
        for (int sideK = 0; sideK < 2; sideK++) {
            float sx = (sideK == 0) ? 1.0f : -1.0f;
            // #8202: 腹鳍根同胸鳍 1.8�?.9半�?贴体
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

    // ═══ 身体网格 ═══
    // �?�? �?��网格 (20�??2�? �?#1699R9e�?��鳍之后生�?绘制: 绘制顺序=indices
    //    push顺序, 鳍根埋入体内的面片�?后画的身体盖�?根治穿模条纹) �?�?
    // #1699R9m(风主#8181): 贝�?尔�?�?�?��剖面 �?背缘/腹缘 Catmull-Rom 样条,
    // �?��=(�?�?/2 �?��成形, 半厚=(�?�?/2, �?���?�?��+半厚×cosφ;
    // 三�?形�?�? �?��19×12×2=456 tris, 全鱼�?000
    uint16_t bodyBase = 0; int bodyRN = 26, bodySN = 28;
    // #R9n66v修正: 环14实验证伪(环纹更大更粗) 回滚26环×28边 — 三角25×28×2=1400
    // 超#8181的1000上限, 环纹根因另寻(specular pow18放大环间法线噪声, 非几何)
    // #R9n66v: 环26×边16→环14×边28(等面积减棱线) — 侧视实锤体中段横向环状褶皱
    // (16边形圆柱几何棱线在平滑着色下仍产生22.5°法线差的明暗环纹, 鸟笼观感;
    // 28边=12.9°棱线差减半, 环14配合CR平滑骨架轮廓无损, 三角784+鳍180<1000 #8181)
    // #1699R9n5: bodySN 10�?6 �?渲染图实锤背�?等距�?��三�?"间距=体长/10=�?��
    // 剖分�?�?�?���?��(背脊圆弧�?0边切�?6°V折线), 非着色折�?对�?线交�?
    // 不能�?�?6�?22.5°/�?�?��平滑。tris 25×16×2=800+鳍眼�?20<1000�?#8181)
    {
        bodyBase = (uint16_t)m.vertices.size();     // 动�?�基�? (�?��后非0)
        for (int j = 0; j < bodyRN; j++) {
            // #1699R9n13: �?fsv4)非均�?�?���?�?盘前缘曲率大�?t0-0.5)加密15�?
            // 后�?�?��10�?�?前缘"梳齿�?���?��"根治(v82渲染图实�? 均匀26�?��
            // 曲率大区�?��过大=V形折�?
            // #R9n59: 头�?�?���?�?均匀26�?��头部曲率大区(t<0.15)�?��过大,
            // j0极点(收口�?��)与j1大截面环间形成斜切面=头部"平切�?垂直切面"
            // (鲸�?头切�?锦鲤�?切头特写实锤)。幂1.45分布把环向头部聚�?
            // (首环�?.038�?.0016), 头�?�?��渐变平滑无跳�? 三�?形数不变
            float tj = (variant == 4) ? ((j < 15) ? (float)j / 15.0f * 0.5f
                                                  : 0.5f + (float)(j - 15) / 10.0f * 0.5f)
                                      : (float)j / (float)(bodyRN - 1);
            float t = (variant == 4) ? tj : powf(tj, 1.45f);
            float y = p.len * (1.0f - t);
            // #1699R9n5: 吻�?圆弧dome �?头侧前伸消除平截面斜切侧影�??
            // #1699R9n9: 覆盖t<0.16(�?.08在j2�??形成"�?��跳变"=垂直切面船头,
            // v78渲染图实�?+K=0.10len �?从吻极点到t0.16整�?圆弧渐变无跳变�??
            // #1699R9n11: 衰减(1-u²)�?1+cos(uπ))/2 �?v80实锤u²在t=0.16处�?�?
            // 不连�?���?额隆后白带折角高�?, cos弧�?数两�?��零平滑�?�?
            // #R9n59: dome全变体启�?鲸减�?�?旧鲸(headBlunt0.85)跳过dome�?尖钩",
            // 但跳过后头�?�?��骨架收口+�?��斜切=平切切面(特写实锤面包头平�?�?
            // 根因实为跳过dome时头�?��前伸弧线; 鲸减半domeK(0.033)保持宽平�?
            // 不拉尖钩, 同时极点→�?�?��弧线过渡无平�?
            if (t < 0.16f) {
                float u = t / 0.16f;
                // #R9n61y: domeK量级×2 �?13:34渲染实锤吻�?垂直平切�?���?�?���?
                // �?.45让j0→j1�?.0044len, dome0.065�??架主�?平切); dome0.13
                float domeK = (p.headBlunt >= 0.75f) ? 0.060f : ((variant == 5 || variant == 9) ? 0.02f : ((variant == 6) ? 0.033f : 0.13f)); // #R9n66c: 鲸0.13→0.033(旧走else通用0.13=吻端前伸尖钩+白边竖线实锤, 恢复R9n59注释原意鲸减半)
                y += p.len * domeK * (1.0f + cosf(u * 3.14159265f)) * 0.5f;
            }
            // #1699R9f2: 鲸豚尾�?上翘 (尾柄�??向上�? 侧影尾部上扬=真海�?鲸剪�?
            // 关键特征; 上翘�?.09len×bend²与尾鳍根yRootUp衔接)
            if (p.tailMode == 1) {
                float bendK = smooth01(clampF01((t - 0.78f) / 0.22f));
                y += 0.09f * p.len * bendK * bendK;
            }
            float backZ = skBackZ(t), bellyZ = skBellyZ(t);
            float centerZ = (backZ + bellyZ) * 0.5f;
            float halfH = (backZ - bellyZ) * 0.5f;
            float halfW = skHalfW(t);
            // #1699R9n8: 鲸豚尾�?"保高塌�?" �?真鲸豚尾柄左右压扁�??*高度保持**
            // (侧�?全高�?%len直�?�尾�?, 旧�?架t>0.85塌高度→平�?尾柄�?px黑细�?
            // +尾叶视�?�?��(渲染图实�?。tailMode1: t>0.78 halfH�?0.78值×渐�?
            // 保底(恒定�?"等�?�?�?v79实锤, 改渐�?.0�?.55), halfW×0.30塌�?
            if (p.tailMode == 1 && t > 0.78f) {
                float back85 = skBackZ(0.78f), belly85 = skBellyZ(0.78f);
                float uT = (t - 0.78f) / 0.22f;
                // #1699R9n11: 保底0.55�?.30×uT^1.5 �?v80渲染图实锤恒定保�?"白色
                // �?���?�?(顶面法线朝上全亮+无渐�?, 加�?�渐变出尾柄锥形
                float halfHmin = (back85 - belly85) * 0.5f * mixf(1.0f, 0.30f, powf(uT, 1.5f));
                if (halfH < halfHmin) halfH = halfHmin;
                centerZ = mixf(centerZ, (back85 + belly85) * 0.5f, uT * 0.5f);
                // #R9n66: 塌宽0.30→0.45 — 配合skWidth尾段龙骨加宽, 尾柄侧扁龙骨保留
                // (真鲸豚尾柄左右压扁成龙骨而非细棍; 渲染实锤0.30塌宽=尾端2px细线)
                halfW *= mixf(1.0f, 0.45f, smooth01(clampF01(uT)));
            }
            for (int i = 0; i < bodySN; i++) {
                // #1699R9n33: �?��非均�?分布 �?�?腹顶(φ=0/π)加密�?.4(9.4°/�?,
                // 侧腰�?34°/�? �?正俯视下背脊"�?��板阵�?�?��(鲨top图实�?6�?
                // 均匀分布圆筒�?��上仍�?根治, 三�?形成�?��
                float uu = (float)i / (float)bodySN;
                float seg = uu * 4.0f;
                int quad = (int)seg; float fq = seg - (float)quad;
                static const float qb[4] = {0.0f, 1.5707964f, 3.1415927f, 4.7123890f};
                float fo = (quad % 2 == 0) ? powf(fq, 1.4f) : 1.0f - powf(1.0f - fq, 1.4f);
                float phi = qb[quad] + fo * 1.5707964f;
                float s = sinf(phi), c = cosf(phi);
                float xx = halfW * 2.0f * s;
                // #1699R9n15: 鳐�?�镜�?�� �?盘缘厚度随|cosφ|^0.7收刃(真鳐盘截�?
                // 透镜�?�?R9n22: v91实锤�?��写反�?! |sinφ|在翼�?φ=±90°)=1全厚
                // /背脊=0削平→盘�?锐利折边"�?��投影=梳齿条纹; 改|cosφ|翼缘c=0
                // 收刃/�?��c=±1全厚=真�?�镜
                float hh = (variant == 4) ? halfH * powf(fabsf(c), 0.7f) : halfH;
                // #1699R9n25: �?�?�?厚度随盘宽收�?�?前后缘盘宽小处厚度归�?
                // (v93实锤�?锋full�?上下表面折线�?��=竖条纹根�?, 圆弧过渡无棱
                if (variant == 4) {
                    float wNow = wProf(t);
                    float wMax = p.hMax * p.flat;
                    hh *= smooth01(clampF01(wNow / (wMax * 0.85f)));
                }
                float zz = centerZ + hh * c;
                // #1699R9n19: 鳐腹面压�?�?v88�??实锤盘面"人字折线帐�?"(�?��剖面
                // 背顶腹底→脊线在�?��两翼下斜=帐�?), 真鳐=上表面缓�?下表面近平�?�镜
                if (variant == 4 && c < 0.0f) zz = centerZ + hh * c * 0.15f;
                // #R9n39: 吻极点收�?.02�?.22 �?钝圆吻�?(真鲨吻截面圆钝非尖点;
                // dome前伸覆盖产生圆抛物线头部)
                // #R9n59: 0.22�?.05 �?极点偏背造成"斜切�?(特写实锤: 鲸头�?��背缘
                // 斜切到腹�?白边观感=垂直切面残留); 0.05≈截�?��心均�?收锥=圆钝�?
                if (j == 0) { xx = 0.f; zz = centerZ + halfH * 0.05f; } // 吻极�?圆钝收口)
                if (j == bodyRN - 1) { xx = 0.f; zz = centerZ + halfH * 0.10f; } // 尾柄极点(细收�?
                m.vertices.push_back({xx, y, zz, 4.0f + t, (1.0f - c) * 0.5f, 0.f, 0.f, 0.f});
            }
        }
        for (int j = 0; j < bodyRN - 1; j++)
            for (int i = 0; i < bodySN; i++) {
                uint16_t a = (uint16_t)(bodyBase + j * bodySN + i);
                uint16_t b = (uint16_t)(bodyBase + j * bodySN + (i + 1) % bodySN);
                uint16_t c2 = (uint16_t)(a + bodySN);
                uint16_t d = (uint16_t)(b + bodySN);
                // #1699R9n5: 对�?线交替剖�?已废�? �?#R9n61an: 统一对�?线方�?
                // �?��克真因实�? (j+i)&1交替对�?线�?相邻tri对�?线方向不�?
                // pbr法线扰动的dFdx(vLocalPos)方向逐tri翻转=黑白三�?�?���?
                // 16边密度下统一对�?线的背脊�?��已不�??
                pushTri(a, c2, d);
                pushTri(a, d, b);
            }
    }

    // ═══ 眼睛mesh quad已删除(#R9n65 风主#8233钦定: 程序化贴图画眼) ═══
    // 旧mesh眼球历经60+轮修复(凸起小球→贴片quad→X外移×3悬浮→×1.2→×1.05镀铬球
    // →远侧剔除v2+深度偏置), 特写下仍是"色块球"。贴图眼天然优势: u=体长与eyeT
    // 同参照系/v=截面角双侧镜像→近侧可见远侧自然遮挡/正面双眼=轮廓缘, 零凸出
    // 零z-fight零剔除非零成本。眼绘制: generateFishSkinVariant kEyeU/kEyeR表
    m.textureIndex = 0;

    // #R9n64c: 位置焊接法线 — addQuad重复顶点(不共享index), 旧按index累积=
    // 每quad平面着色 → 特写斜射光下面片棱线暴露(背脊暗线/体侧横纹实锤)。
    // 按量化位置(1e-4, 48bit无碰撞打包)焊接累积法线, 共享角点连续=平滑着色;
    // 顶点/索引数不变(只影响法线), 拓扑守恒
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
    }

    // �?�? #1699R9e: 极点重合顶点法线轴向覆盖 (头部�?��状条纹根�? �?�?
    // �?尾柄极点�?��20�?��点空间重�? 面积加权�?��出沿�?��向的"�?��"法线�?
    // (DEBUG30法线�??化实�? 头�?放射状条�? �?显式覆盖为长度轴±Y
    // �? 背脊/腹缝法线�?��实验失败(强制纯Z与邻点插值跳变加剧锯�?, 已回�?�?
    // 背脊�?��正解=mesh pass粒子内depth test(架构�? 待独立验证轮�?
    for (int i = 0; i < bodySN; i++) {
        auto& vn0 = m.vertices[bodyBase + i];
        vn0.nx = 0.f; vn0.ny = 1.f; vn0.nz = 0.f;          // 吻极�?朝头 +Y
        auto& vn1 = m.vertices[bodyBase + (bodyRN-1)*bodySN + i];
        vn1.nx = 0.f; vn1.ny = -1.f; vn1.nz = 0.f;         // 尾柄极点 朝尾 -Y
    }

    // === 坐标系交�?(与昆�?飞鸟�?�?: old(x,y,z) �?new(x,z,-y) ===
    // 渲染�? X=左右, Y=�?�?, Z=�?��纵轴(�?-Z)
    // #1699R9j: mesh原点居中�?�?旧原�?尾�?(y=0), 鱼体向头侧单向延�?
    // ①特写构图鱼整体偏右(头贴画布�? ②鱼群场�?��条鱼同向偏移=群中�?
    // 偏移+排列不居�?饵球实拍); 居中到bbox�?��(-0.19..0.62len→�?.405len)
    // �? 游动锚点从尾到中�? 编队�?��间距∝size不变, 视�?仅重心居�?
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
    // TEMP-DBG #R9n30: mesh轴向验证(渲染�? �?定位翼展45°斜真�?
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
static const uint32_t MESH_CACHE_VERSION = 168; // v168: #R9n68 鲨全删重画 — shark1/2.jpg描点真值骨架(skBack峰0.150 L/H3.9粗壮+吻端开口楔形0.060/-0.030+skWidth宽铲头0.225) + headBlunt清除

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
    // Snow(6)→鱼�?(#1699任务�?): 10种鱼mesh合并 (体形+鳍拓扑一�? VS�?texIdx-62 偏移)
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

