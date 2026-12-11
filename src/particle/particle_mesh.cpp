// ============================================================================
// particle_mesh.cpp — 程序化粒子3D模型生成器实现
// ============================================================================
#include "crt_safe.h"
#include "particle_mesh.h"
#include "noise_engine.h"
#include "particle_system.h"
#include "particle_registry.h"  // particleTypeTexBase(commitFbxVariants)
#include "insect_config.h"
#include "fish_mesh_data.h"
#include "bird_mesh_data.h"
#include "log.h"
#include "cache_paths.h"
#include "../fbx_model.h"   // fbx来源变体构建
#include "../media_gate.h"  // #2654 媒体前台期mesh重传让路
#include "particle_ui.h"    // particleRunOnOwner(owner路由)
#include <cmath>
#include <cstring>
#include <cstdio>   // #2572R2: _remove — 老格式cache文件直清
#include <algorithm>
#include <functional>
#include <tuple>
#include <string>
#include <unordered_map>
#include <atomic>   // #2654 s_meshUploadDirty

#ifdef _WIN32
#include <windows.h>
#endif

namespace particles {

ParticleMeshLibrary* g_particleMeshes = nullptr;

static inline float mixf(float a, float b, float t) { return a * (1.0f - t) + b * t; }
static inline float clampf(float v, float lo, float hi){ return v<lo?lo:(v>hi?hi:v); }
static inline float smoothstepT(float t) { t = clampf(t, 0.0f, 1.0f); return t * t * (3 - 2 * t); }

// 辅助函数
static void pushTri(std::vector<uint32_t>& idx, uint32_t a, uint32_t b, uint32_t c) {
    idx.push_back(a); idx.push_back(b); idx.push_back(c);
}

// 数值平滑法线(面积加权平均) + 同位置顶点焊接 — 实现见 particle_mesh.h 声明处注释
void recalcMeshNormals(ParticleMesh& m) {
    const size_t n = m.vertices.size();
    if (n < 4 || m.indices.size() < 3) return;
    // 1) 三角形面法线(×2面积)累加到3顶点
    std::vector<float> acc(n * 3, 0.0f);
    for (size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        uint32_t ia = m.indices[t], ib = m.indices[t + 1], ic = m.indices[t + 2];
        if (ia >= n || ib >= n || ic >= n) continue;
        const MeshVertex& a = m.vertices[ia];
        const MeshVertex& b = m.vertices[ib];
        const MeshVertex& c = m.vertices[ic];
        float e1x = b.x - a.x, e1y = b.y - a.y, e1z = b.z - a.z;
        float e2x = c.x - a.x, e2y = c.y - a.y, e2z = c.z - a.z;
        float fn[3] = { e1y * e2z - e1z * e2y,
                        e1z * e2x - e1x * e2z,
                        e1x * e2y - e1y * e2x };
        float* dst[3] = { &acc[(size_t)ia * 3], &acc[(size_t)ib * 3], &acc[(size_t)ic * 3] };
        for (auto* p : dst) { p[0] += fn[0]; p[1] += fn[1]; p[2] += fn[2]; }
    }
    // 2) 同位置焊接: 量化格(格宽1/512)空间哈希+27邻格扫描, 距离<5e-4判同点。
    //    向前合并(index<i), 找到即归入既有组; 浮点接缝误差(~1e-6)远小于
    //    eps, 真实不同顶点最小间距(≥0.02)远大于eps — 无漏焊无误焊
    const float inv = 512.0f;
    const float weldEps2 = 5e-4f * 5e-4f;
    auto cellKey = [](int64_t x, int64_t y, int64_t z) -> uint64_t {
        return (uint64_t)x * 73856093ull
             ^ (uint64_t)y * 19349663ull
             ^ (uint64_t)z * 83492791ull;
    };
    std::unordered_map<uint64_t, int32_t> cellHead;
    std::vector<int32_t> next(n, -1);   // 同格顶点链表
    std::vector<int32_t> group(n, -1);  // 顶点→组代表
    for (size_t i = 0; i < n; i++) {
        const MeshVertex& v = m.vertices[i];
        int64_t gx = (int64_t)floorf(v.x * inv);
        int64_t gy = (int64_t)floorf(v.y * inv);
        int64_t gz = (int64_t)floorf(v.z * inv);
        int32_t rep = -1;
        for (int dz = -1; dz <= 1 && rep < 0; dz++)
            for (int dy = -1; dy <= 1 && rep < 0; dy++)
                for (int dx = -1; dx <= 1 && rep < 0; dx++) {
                    auto it = cellHead.find(cellKey(gx + dx, gy + dy, gz + dz));
                    if (it == cellHead.end()) continue;
                    for (int32_t j = it->second; j >= 0; j = next[j]) {
                        float ddx = v.x - m.vertices[j].x;
                        float ddy = v.y - m.vertices[j].y;
                        float ddz = v.z - m.vertices[j].z;
                        if (ddx * ddx + ddy * ddy + ddz * ddz < weldEps2) {
                            rep = group[j];
                            break;
                        }
                    }
                }
        if (rep < 0) rep = (int32_t)i;
        group[i] = rep;
        uint64_t own = cellKey(gx, gy, gz);
        next[i] = cellHead.count(own) ? cellHead[own] : -1;
        cellHead[own] = (int32_t)i;
    }
    // 3) 组内法线聚合 → 归一化回写(零长度保留原法线, 如未索引孤立顶点)
    std::vector<float> gacc(n * 3, 0.0f);
    for (size_t i = 0; i < n; i++) {
        int32_t r = group[i];
        gacc[(size_t)r * 3 + 0] += acc[i * 3 + 0];
        gacc[(size_t)r * 3 + 1] += acc[i * 3 + 1];
        gacc[(size_t)r * 3 + 2] += acc[i * 3 + 2];
    }
    // 4) 封闭体整体朝向校正(signed volume): 绕序产内向法线时体积为负 →
    //    全部法线取反(数据自洽朝外, 不再依赖FS双面翻转链补救)。
    //    开放面片(绳带/碎片)体积≈0 → 不翻(平面法线由绕序决定, FS双面兼容)
    double svol = 0.0;
    for (size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        uint32_t ia = m.indices[t], ib = m.indices[t + 1], ic = m.indices[t + 2];
        if (ia >= n || ib >= n || ic >= n) continue;
        const MeshVertex& a = m.vertices[ia];
        const MeshVertex& b = m.vertices[ib];
        const MeshVertex& c = m.vertices[ic];
        svol += (double)a.x * ((double)b.y * c.z - (double)b.z * c.y)
              - (double)a.y * ((double)b.x * c.z - (double)b.z * c.x)
              + (double)a.z * ((double)b.x * c.y - (double)b.y * c.x);
    }
    float sgn = (svol < -1e-9) ? -1.0f : 1.0f;
    for (size_t i = 0; i < n; i++) {
        MeshVertex& v = m.vertices[i];
        const float* g = &gacc[(size_t)group[i] * 3];
        float L = sgn * sqrtf(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]);
        if (L > 1e-6f || L < -1e-6f) { v.nx = g[0] / L; v.ny = g[1] / L; v.nz = g[2] / L; }
    }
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
        int seg = 3; float r = 0.06f;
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
        float stemLen=0.35f, stemR=0.012f; int segs=3, sides=3;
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
        int seg=3; float sr=0.045f;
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
    const int NUM_FIL = 60;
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

// 轻飘物家族11变体合并 (initFromScratch/restoreBuiltin共用, #2432/#2439/#2503)
// v0-2 蒲公英=延用原superset generateDandelionMesh(#11462, VS按variant选形态
//          半球/盘形/扇形, 三段复制供变体表独立寻址)
// v3-5 羽毛 v6-8 气球 v9 肥皂泡(#2439泡泡类别并入)
// v10 气球破裂乳胶碎片(#2503, b2b_pop直生, generateLatexShardMesh@meshes3)
// variantOffsets变体表模式
static void buildDandelionFamily(ParticleMesh& fam) {
    fam = ParticleMesh{};
    for (int v = 0; v < 11; v++) {
        ParticleMesh vm;
        if (v < 3)       vm = generateDandelionMesh(7 + v);   // 原superset延用
        else if (v < 6)  vm = generateFeatherMesh(v - 3, 31 + v);
        else if (v < 9)  vm = generateBalloonMesh(v - 6, 71 + v);
        else if (v == 9) vm = generateBubbleMesh(13 + v);      // v9 肥皂泡(#2439并入)
        else             vm = generateLatexShardMesh(97 + v);  // v10 乳胶碎片(#2503)
        fam.variantOffsets.push_back((int)fam.indices.size());
        uint32_t offset = (uint32_t)fam.vertices.size();
        for (auto& vtx : vm.vertices) fam.vertices.push_back(vtx);
        for (auto idx : vm.indices) fam.indices.push_back((uint32_t)idx + offset);
    }
    fam.variantOffsets.push_back((int)fam.indices.size());  // 末项=展开总数
    fam.textureIndex = 5;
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
        float len = radius * powf(0.6f, (float)(depth - d));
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
    // 重算法线: 面积加权+同位置焊接(UV球极点/经线接缝重复顶点共享平滑法线)
    recalcMeshNormals(m);
    m.textureIndex = 8;
    return m;
}

// ============================================================================
// 雪雹封闭体mesh 十变体 (非均匀表寻址, 各变体tri数自由)
// #2527 分密度: v0-3 flake占位2tris(mesh不被VS消费, nv=6恰覆盖quad角点)
//   v4-5 冰雹 7环/12段=168三角(常驻几px~数十px) / v6-9 陨石 10环/16段=320三角(大尺寸)
// 家族造型:
//   v0-3 雪flake: billboard化(VS quad+雪花星贴图), mesh顶点不用 → 退化占位
//   v4 常规冰雹: 深疙瘩皱缩团块(强lump+折谷, 明确"冰块"质感)
//   v5 玄幻冰雹: 六棱双锥宝石晶簇 (真刻面: 棱柱身+锥顶, 面平直棱锐利)
//   v6 陨铁: 弹道长椭球 + 3陨石坑凹陷(锅形dents)
//   v7 熔岩核: 强分瓣团块(三叶草式lobes+深沟壑)
//   v8 暗星核: 棱角尖刺体(脊状高度凸起, angular)
//   v9 焰星: 烧蚀弹头 (鼻部圆钝+尾部拉长收尖, 大气烧蚀形貌)
// ============================================================================
ParticleMesh generateSnowBoltBodyMesh(int variant, uint32_t seed) {
    variant = std::max(0, std::min(9, variant));
    ParticleMesh m;
    ptex::PerlinNoise3D perlin(seed + variant * 53);
    ptex::PerlinNoise3D perlin2(seed + variant * 53 + 91);
    ptex::PerlinNoise3D perlin3(seed + variant * 53 + 197);
    // #2527 按变体分密度 (冰雹I=1.0渲染预算2080Ti≤0.5ms):
    //   v0-3 flake占位: VS billboard化不消费mesh顶点 → 2三角退化块
    //        (展开nv=6 恰好覆盖flake quad的vi<6门)
    //   v4-5 冰雹: 常驻尺寸几px~数十px → 7环/12段(168三角/展开504)
    //        (v5六棱刻面: segs=12=6×2 六边形折角对齐)
    //   v6-9 陨石: 面板大尺寸(默认3颗) → 保持10/16(320三角/展开960)
    int rings, segs;
    if (variant <= 3)      { rings = 1;  segs = 1;  }
    else if (variant <= 5) { rings = 7;  segs = 12; }
    else                   { rings = 10; segs = 16; }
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
    // 面积加权+同位置焊接(UV球极点/经线接缝重复顶点共享平滑法线;
    // v5刻面宝石参数化本身共享角顶点已平均, 焊接使第6条棱与其余5条一致)
    recalcMeshNormals(m);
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

    // per-species 翅根Y偏移(相对腰部基准)
    const float foreRootY = bodyWaistY + ip.foreRootOff;
    const float hindRootY = bodyWaistY + ip.hindRootOff;

    // === 翅膀: 平坦单层双面面片 ===
    //   - 平坦: Z=zOffset(常量), 无camber弧度
    //   - 单层: �?��成一组三角形(不需要�?反面几何)
    //   - 双面: 通过shader的双面光�?abs(dot(N,V)))实现
    // 数据来源: dirX=±1(�?�?, rootY=翅根Y坐标, wingLen=翅长, wingWid=翅�?
    //           uvBase=UV起�?, zOffset=Z偏移(前翅0, 后翅0)
    // 原理: 当前坐标�?�?X=翅长(左右), Y=翅�?(沿身体前�?, Z=翅膀法线
    //       翅膀在XY平面展开, 法线=(0,0,1), Z恒定
    auto addWing = [&](float dirX, float rootY, float wingLen, float wingWid,
                       int subX, int subY, float uvBase, bool isHind, float zOffset) {
        // 翅根偏移到胸部半径的3/4处, 露出大部分翅膀
        float wingRootOff = ip.bodyThoraxR * 0.75f;
        float x0 = dirX * wingRootOff, x1 = dirX * (wingRootOff + wingLen * 1.1f);
        float halfWid = wingWid * 0.55f;
        float u0 = uvBase, u1 = uvBase + 1.0f;
        // 翅膀=2三角形平面(4顶点), 形状完全由FS alpha/discard控制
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

    // blend=premultiplied alpha: 后画的�?盖先画的 �?前翅在后翅之�?
    const float foreZ = 0.0f;
    const float hindZ = 0.0f;
    addWing(-1, hindRootY, ip.hindWingLen, ip.hindWingWid, ip.wingSubX, ip.wingSubY, 1.0f, true, hindZ);
    addWing(+1, hindRootY, ip.hindWingLen, ip.hindWingWid, ip.wingSubX, ip.wingSubY, 1.0f, true, hindZ);
    addWing(-1, foreRootY, ip.foreWingLen, ip.foreWingWid, ip.wingSubX, ip.wingSubY, 0.0f, false, foreZ);
    addWing(+1, foreRootY, ip.foreWingLen, ip.foreWingWid, ip.wingSubX, ip.wingSubY, 0.0f, false, foreZ);


    m.textureIndex = 0;
    // 极点法线焊接: 头顶/尾尖 r=0 处整环重复顶点(位置同为轴线端点)的径向法线
    // (ca,0,sa)逐方位扇形分布 → 统一为体轴方向, 消除极帽放射状明暗条痕。
    // 触角/腿/翅顶点均不在轴线端点(x=z=0 且 y=头顶/尾尖), 不受影响。
    for (auto& v : m.vertices) {
        if (fabsf(v.x) > 1e-5f || fabsf(v.z) > 1e-5f) continue;
        if (fabsf(v.y - bodyHeadY) < 1e-5f) { v.nx = 0.f; v.ny = 1.f; v.nz = 0.f; }
        else if (fabsf(v.y - bodyTailY) < 1e-5f) { v.nx = 0.f; v.ny = -1.f; v.nz = 0.f; }
    }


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
// generateBirdMesh — 飞鸟模型 (通用真模型 + 物种morph)
// 通用模型: bird_mesh_data.h — birds.glb bird-1 展翅滑翔姿势提取
//   (322+16蒙皮顶点焊接81点薄壳(上下翼面/背腹壳) + 尾下双脚三棱柱,
//    头-Z尾+Z翅±X, 展幅归一2.0)。
// 10物种: 按真实生物学比例morph部位(z链remap: 喙/头/颈/躯干/尾 绕枢轴伸缩,
//   x: 翼展绕翼根/躯干围度/尾展, y: 颈S曲线/头高/喙深/脚厚; 平滑混合无缝),
//   再按morph后几何重算UV分区与法线。
// UV分区 (VS/FS约定不可改): [0,2)翅(utag*0.5=展向0翅根..1翅尖, v: 1前缘0后缘)
//   [2,3)尾(u横向 v根0..1梢) [3,4)头颈喙(3.1颈 3.5头 3.82-3.88喙 3.9脚)
//   [4,5)身体(v: 0头端1尾端)
// ============================================================================
namespace {

// 物种morph参数 — 通用模型=雀形目基准(span 2.0), 相对值
//   wingSpan翼展 (翼平面形状=前缘/弦长曲线由bird_mesh_data.h的kSpLE/kSpCH
//   参考图表独立精确控制, 不再用标量近似)
//   neckLen颈长 neckDroop颈S下垂 headS头长(z) headThin头粗细(x/y截面)
//   beakLen喙长 beakDepth喙深
//   bodyLen躯干长 girth躯干围度(x宽+y厚)
//   tailLen尾长 tailSpread尾展 tailFork尾叉深
//   footLen脚后伸 footSize脚粗细
//   overallScale整体体型(所有轴均匀, 展幅0.5~2.7拉开辨识度; 均匀缩放不改法线)
struct BirdMorph {
    const char* name;
    float wingSpan;
    float neckLen, neckThin, neckDroop, headS, headThin;
    float beakLen, beakDepth;
    float bodyLen, girth;
    float tailLen, tailSpread, tailFork;
    float footLen, footSize;
    float overallScale;
};
// 生物学依据(L/展幅): 雀0.64 燕0.47 鹰0.40 雁0.51 鹤0.55 鸽0.53 鸥0.38 火烈鸟0.80
// 长颈物种(鹤/火烈鸟/雁): neckLen大 + neckThin细 (长脖鸟颈细, 不缩细=香肠)
// 长腿物种(鹤/火烈鸟): footLen长 + footSize细, 腿后伸超尾尖(真实飞行姿态)
// 翼平面形状(照参考图俯视): kSpLE前缘后掠曲线/kSpCH弦长分布 — 燕镰刀锐尖/
//   鹰宽板恒弦/鸥长尖/鸽雀短圆/火烈鸟圆头, 生成脚本描点CR采样17站
const BirdMorph kBirdMorph[10] = {
    // name      span  neck  thin droop  head hThin beakL beakD  body girth tailL tailS fork  footL footS scale
    // sparrow/sparrowF: 麻雀=雀形目基准, head/headThin须为1.00(#10654: 曾误设1.90
    //   头部x/y×1.9倍且y以0锚点缩放→喉部下缘压低1.9倍, 颈头过渡带下突=脖子下坠)
    {"sparrow",   1.00f, 1.00f, 1.00f, 0.00f, 1.00f, 1.00f, 0.80f, 1.00f, 1.00f, 1.00f, 0.85f, 0.95f, 0.10f, 0.60f, 1.00f, 0.42f},
    {"swallow",   1.25f, 0.80f, 0.80f, 0.00f, 0.85f, 0.85f, 0.45f, 0.55f, 1.00f, 1.00f, 1.70f, 1.15f, 0.55f, 0.50f, 0.80f, 0.48f},
    // eagle: 除翅膀外整体粗细减半(girth/neckThin/headThin/beakD/tailS/footS ×0.5)
    {"eagle",     1.28f, 1.05f, 0.50f, 0.00f, 1.30f, 0.65f, 1.00f, 0.80f, 1.00f, 0.75f, 0.80f, 0.40f, 0.05f, 1.10f, 0.625f, 1.50f},
    // goose/gooseV: 脖子连头改细一半(neckThin/headThin/beakD ×0.5)
    {"goose",     1.50f, 2.60f, 0.36f, 0.02f, 0.90f, 0.45f, 1.15f, 0.60f, 1.00f, 1.00f, 0.55f, 0.90f, 0.05f, 1.00f, 1.00f, 1.15f},
    // crane/flamingo: 风主#10654 脖子/头部改细50% (neckThin/headThin ×0.5)
    // #2336白鹤: 颈×1.2(6.00→7.20)/腿长×2(7.80→15.60)/腿细50%(footS→0.50)
    {"crane",     1.63f, 7.20f, 0.225f, 0.06f, 0.85f, 0.425f, 1.70f, 0.80f, 1.00f, 1.00f, 0.55f, 0.90f, 0.05f, 15.60f, 0.50f, 1.55f},
    {"pigeon",    1.05f, 1.20f, 0.90f, 0.00f, 1.00f, 1.00f, 0.70f, 0.90f, 1.00f, 1.00f, 0.85f, 0.95f, 0.10f, 0.70f, 1.00f, 0.70f},
    {"sparrowF",  1.00f, 1.00f, 1.00f, 0.00f, 1.00f, 1.00f, 0.80f, 1.00f, 1.00f, 1.00f, 1.25f, 1.10f, 0.10f, 0.60f, 1.00f, 0.42f},
    // starling(#2327 雁阵→椋鸟): 参数复制鸽子(pigeon行), 头/颈/身体粗细×0.7
    // (纤细30%: neckThin 0.90→0.63, headThin 1.00→0.70, girth 1.00→0.70)
    {"starling",  1.05f, 1.20f, 0.63f, 0.00f, 1.00f, 0.70f, 0.70f, 0.90f, 1.00f, 0.70f, 0.85f, 0.95f, 0.10f, 0.70f, 1.00f, 0.70f},
    {"seagull",   1.79f, 1.30f, 0.85f, 0.02f, 0.95f, 0.95f, 1.40f, 1.00f, 1.00f, 1.00f, 0.80f, 1.00f, 0.10f, 1.00f, 1.00f, 1.00f},
    // #2336火烈鸟: 颈×1.5(7.50→11.25)/腿长×2(10.20→20.40)
    {"flamingo",  1.46f, 11.25f, 0.200f, 0.10f, 0.75f, 0.375f, 1.30f, 0.90f, 1.00f, 1.00f, 0.45f, 1.00f, 0.05f, 20.40f, 0.90f, 1.30f},
};

float birdSs(float a, float b, float x) {          // smoothstep
    float t = (x - a) / (b - a);
    t = t < 0 ? 0 : (t > 1 ? 1 : t);
    return t * t * (3 - 2 * t);
}
float birdChainZ(const float* xs, const float* ys, float x) {  // 单调分段线性
    if (x <= xs[0]) return ys[0];
    for (int i = 1; i < 7; i++)
        if (x <= xs[i]) return ys[i - 1] + (x - xs[i - 1]) / (xs[i] - xs[i - 1]) * (ys[i] - ys[i - 1]);
    return ys[6];
}

// 通用模型解码(进程内一次)
struct BirdUniversal {
    bool init = false;
    std::vector<std::array<float, 3>> pos;
    std::vector<int> part;
    std::vector<uint32_t> idx;
};
const BirdUniversal& birdUniversal() {
    static BirdUniversal u;
    if (u.init) return u;
    u.pos.resize(birddata::kVertCount);
    u.part.resize(birddata::kVertCount);
    for (int i = 0; i < birddata::kVertCount; i++) {
        float f[6];
        for (int j = 0; j < 6; j++)
            memcpy(&f[j], &birddata::kVerts[i * 6 + j], 4);
        u.pos[i] = {f[0], f[1], f[2]};
        u.part[i] = birddata::kPart[i];
    }
    u.idx.assign(birddata::kIndices, birddata::kIndices + birddata::kIndexCount);
    u.init = true;
    return u;
}

} // namespace

ParticleMesh generateBirdMesh(int variant) {
    variant = std::max(0, std::min(9, variant));
    const BirdUniversal& U = birdUniversal();
    const BirdMorph& sp = kBirdMorph[variant];

    // 脊柱控制点(通用) → morph后(链式: 颈根=锚, 各区绕枢轴伸缩)
    const float p0 = birddata::kBeakTipZ, p1 = birddata::kBeakBaseZ;
    const float p2 = birddata::kHeadBackZ, p3 = birddata::kNeckBaseZ;
    const float p4 = birddata::kTorsoEndZ, p5 = birddata::kTailRootZ, p6 = birddata::kTailTipZ;
    const float q3 = p3;
    const float q4 = q3 + (p4 - p3) * sp.bodyLen;
    const float q5 = q4 + (p5 - p4);
    const float q6 = q5 + (p6 - p5) * sp.tailLen;
    const float q2 = q3 - (p3 - p2) * sp.neckLen;
    const float q1 = q2 - (p2 - p1) * sp.headS;
    const float q0 = q1 - (p1 - p0) * sp.beakLen;
    const float xsC[7] = {p0, p1, p2, p3, p4, p5, p6};
    const float ysC[7] = {q0, q1, q2, q3, q4, q5, q6};
    const float spreadNow = birddata::kTailSpreadX * sp.tailSpread;

    const int nv = (int)U.pos.size();
    std::vector<std::array<float, 3>> V(nv);
    // 翼根链式位移(翼随躯干morph刚性平移; 表t=0锚定GLB翼根包络)
    const float wingRootShift = birdChainZ(xsC, ysC, birddata::kSpTab[0][0][0]) - birddata::kSpTab[0][0][0];
    for (int i = 0; i < nv; i++) {
        const float x = U.pos[i][0], y = U.pos[i][1], z = U.pos[i][2];
        const float ax = fabsf(x);
        const int part = U.part[i];
        // 空间混合权重(原始坐标) — 保证morph场连续无裂缝
        const float wWing = birdSs(birddata::kWingBlendX0, birddata::kWingBlendX1, ax);
        const float wTail = birdSs(p4 - 0.04f, p5 + 0.02f, z);
        const float wHead = birdSs(p1 - 0.02f, p1 + 0.03f, z) * (1 - birdSs(p2 - 0.03f, p2 + 0.06f, z));
        const float wNeck = birdSs(p2 - 0.03f, p2 + 0.03f, z) * (1 - birdSs(p3 - 0.03f, p3 + 0.05f, z));
        const float wTorso = birdSs(p3 - 0.03f, p3 + 0.05f, z) * (1 - birdSs(p4 - 0.05f, p4 + 0.03f, z));
        const float wBeak = 1 - birdSs(p1 - 0.02f, p1 + 0.02f, z);
        const float wFoot = (part == birddata::P_FootL || part == birddata::P_FootR) ? 1.0f : 0.0f;

        // z: 脊柱链remap
        float zn = birdChainZ(xsC, ysC, z);
        // x: 翼展(绕翼根)/头宽/颈缩细/躯干围度/尾展 (顺序混合)
        float xw = (x >= 0 ? 1.0f : -1.0f) * (birddata::kWingRootX + (ax - birddata::kWingRootX) * sp.wingSpan);
        float xnew = x * sp.girth * (1 - wWing) + xw * wWing;
        xnew = xnew * (1 - wHead) + x * sp.headThin * wHead;
        xnew = xnew * (1 - wNeck) + x * sp.neckThin * wNeck;
        xnew = xnew * (1 - wTail) + x * sp.tailSpread * wTail;
        xnew = xnew * (1 - wFoot) + x * sp.footSize * wFoot;   // 脚横细
        // y: 躯干厚(围度各向同性=截面圆)/颈缩细+颈S下垂/头高/喙深/脚粗
        float ynew = y * (1 + (sp.girth - 1) * 1.0f * wTorso);
        {
            // 颈缩细: 绕颈部中轴高度中心缩放
            float neckY0 = birddata::kBodyBotY * 0.25f;
            float yThin = neckY0 + (y - neckY0) * sp.neckThin;
            ynew = ynew * (1 - wNeck) + yThin * wNeck;
        }
        if (sp.neckDroop > 0) {
            float t = (q3 - zn) / std::max(q3 - q2, 1e-4f);
            t = t < 0 ? 0 : (t > 1 ? 1 : t);
            ynew -= sp.neckDroop * 0.35f * sinf(3.14159f * t) * wNeck;
        }
        ynew = ynew * (1 - wHead) + y * sp.headThin * wHead;
        ynew = ynew * (1 - wBeak) + y * sp.beakDepth * wBeak;
        const float footG = 1.0f + (sp.girth - 1);        // 腿随躯干围度等比, 保持贴腹面
        const float footY0 = birddata::kFootTopY * footG; // 缩细锚点=腿根(腹面)
        float yFoot = (y * footG - footY0) * sp.footSize + footY0;
        ynew = ynew * (1 - wFoot) + yFoot * wFoot;
        // z: 翼平面形状 — mesh翼顶点(kSlot=站*6+f序)直查物种表(kSpTab:
        // 17站×6弦向槽, 照参考图9控制点PCHIP采样+翼指锯齿, 生成脚本单一真源),
        // +rootShift随躯干平移; 非翼顶点走链式remap
        if (birddata::kSlot[i] >= 0) {
            zn = birddata::kSpTab[variant][birddata::kSlot[i] / 6][birddata::kSlot[i] % 6]
                 + wingRootShift;
        }
        zn += sp.tailFork * fabsf(xnew) / std::max(spreadNow, 1e-4f) * 0.25f * wTail * (1 - wFoot);
        // 腿: 前端锚定尾根=翅根后端(身体后侧腹面伸出, 照参考图), footLen倍向后延伸
        // 必须用原始z(U.pos)而非链式映射后的zn — 腿几何域[kFootFrontZ,kFootBackZ]
        // 定义在原始空间, 吃链式值会把腿前端映射进颈区、后大半截埋进躯干/尾内
        {
            const float footAnchor = q5 + 0.02f;
            zn = zn * (1 - wFoot) + (footAnchor + (z - birddata::kFootFrontZ) * sp.footLen) * wFoot;
        }

        V[i] = {xnew, ynew, zn};
    }

    const float tipXm = birddata::kWingRootX + (birddata::kWingTipX - birddata::kWingRootX) * sp.wingSpan;

    // 顶点 + UV分区
    ParticleMesh m;
    m.vertices.resize(nv);
    for (int i = 0; i < nv; i++) {
        const float x = V[i][0], y = V[i][1], z = V[i][2];
        const float ax = fabsf(x);
        const int part = U.part[i];
        float u, v;
        if (part == birddata::P_WingL || part == birddata::P_WingR) {
            // 翅: u=2×展向(0根..0.999尖), v=1-f (f=弦向槽序/5, 1前缘0后缘)
            float t = (ax - birddata::kWingRootX) / std::max(tipXm - birddata::kWingRootX, 1e-4f);
            t = t < 0 ? 0 : (t > 0.999f ? 0.999f : t);
            float sv = 1.0f - (birddata::kSlot[i] % 6) / 5.0f;
            u = 2.0f * t; v = sv < 0 ? 0 : (sv > 1 ? 1 : sv);
        } else if (part == birddata::P_Tail || (z > q5 - 0.02f && part != birddata::P_FootL && part != birddata::P_FootR)) {
            // 尾: u横向(2.05..2.95) v根0..梢1
            float tu = 0.5f + x / (2 * std::max(spreadNow, 1e-4f));
            tu = tu < 0 ? 0 : (tu > 1 ? 1 : tu);
            float tv = (z - q5) / std::max(q6 - q5, 1e-4f);
            u = 2.05f + 0.9f * tu; v = tv < 0 ? 0 : (tv > 1 ? 1 : tv);
        } else if (part == birddata::P_Beak || z < q1) {
            // 喙: u=3.82..3.88 (根→尖)
            float t = (q1 - z) / std::max(q1 - q0, 1e-4f);
            u = 3.82f + 0.06f * (t < 0 ? 0 : (t > 1 ? 1 : t)); v = 0.5f;
        } else if (z < q2) {
            // 头: u=3.5, v: 0.4喙侧..0.9颈侧(鹤红冠带0.55-0.78=头顶后部)
            float t = (q1 - z) / std::max(q1 - q2, 1e-4f);
            u = 3.5f; v = 0.4f + 0.5f * (t < 0 ? 0 : (t > 1 ? 1 : t));
        } else if (part == birddata::P_FootL || part == birddata::P_FootR) {
            u = 3.9f; v = 0.5f;
        } else if (z < q3 + 0.03f) {
            // 颈: u=3.1, v: 0根..0.35头侧
            float t = (q3 - z) / std::max(q3 - q2, 1e-4f);
            u = 3.1f; v = 0.35f * (t < 0 ? 0 : (t > 1 ? 1 : t));
        } else {
            // 躯干: u=4.5, v: 0头端..1尾端
            float t = (q3 - z) / std::max(q3 - q4, 1e-4f);
            u = 4.5f; v = t < 0 ? 0 : (t > 1 ? 1 : t);
        }
        // overallScale: UV分区判定已按未缩放几何算完, 均匀缩放只改xyz不改法线
        m.vertices[i] = {x * sp.overallScale, y * sp.overallScale, z * sp.overallScale, u, v, 0, 1, 0};
    }
    m.indices.assign(U.idx.begin(), U.idx.end());

    // 法线: 面积加权平滑(索引mesh, 位置唯一)
    {
        std::vector<std::array<float, 3>> nrm(nv, {0, 0, 0});
        for (size_t k = 0; k + 2 < m.indices.size(); k += 3) {
            const auto& a = V[m.indices[k]];
            const auto& b = V[m.indices[k + 1]];
            const auto& c = V[m.indices[k + 2]];
            float e1[3] = {b[0]-a[0], b[1]-a[1], b[2]-a[2]};
            float e2[3] = {c[0]-a[0], c[1]-a[1], c[2]-a[2]};
            float fn[3] = {e1[1]*e2[2]-e1[2]*e2[1], e1[2]*e2[0]-e1[0]*e2[2], e1[0]*e2[1]-e1[1]*e2[0]};
            for (int j = 0; j < 3; j++) {
                auto& n = nrm[m.indices[k + j]];
                n[0] += fn[0]; n[1] += fn[1]; n[2] += fn[2];
            }
        }
        for (int i = 0; i < nv; i++) {
            float L = sqrtf(nrm[i][0]*nrm[i][0] + nrm[i][1]*nrm[i][1] + nrm[i][2]*nrm[i][2]);
            if (L < 1e-12f) L = 1;
            m.vertices[i].nx = nrm[i][0] / L;
            m.vertices[i].ny = nrm[i][1] / L;
            m.vertices[i].nz = nrm[i][2] / L;
        }
    }

    m.textureIndex = 0;

    // 调试: 尺寸统计 + 俯视ASCII
    {
        float xmin=1e9f,xmax=-1e9f,ymin=1e9f,ymax=-1e9f,zmin=1e9f,zmax=-1e9f;
        for (const auto& v : m.vertices) {
            xmin=std::min(xmin,v.x); xmax=std::max(xmax,v.x);
            ymin=std::min(ymin,v.y); ymax=std::max(ymax,v.y);
            zmin=std::min(zmin,v.z); zmax=std::max(zmax,v.z);
        }
        dbgPrint("[pmesh] bird v=%d %s: verts=%d idx=%d span=%.3f bodyZ=%.3f L/span=%.2f "
                 "neck=[%.3f,%.3f] tail=[%.3f,%.3f] feet=[%.3f,%.3f]\n",
                 variant, sp.name, nv, (int)m.indices.size(),
                 xmax - xmin, zmax - zmin, (zmax - zmin) * 0.5f,
                 q2, q3, q5, q6, q5 + 0.03f * sp.footLen, q5 + 0.28f * sp.footLen);

        const int gw = 56, gh = 18;
        char grid[18][57];
        for (int r = 0; r < gh; r++) { for (int c = 0; c < gw; c++) grid[r][c] = '.'; grid[r][gw] = 0; }
        float spanX = xmax - xmin, bodyZ = zmax - zmin;
        if (spanX > 1e-4f && bodyZ > 1e-4f) {
            auto plot = [&](float x, float z, char ch) {
                int c = (int)((x - xmin) / spanX * (gw - 1) + 0.5f);
                int r = (int)((z - zmin) / bodyZ * (gh - 1) + 0.5f);
                r = gh - 1 - r;
                if (c < 0 || c >= gw || r < 0 || r >= gh) return;
                auto rank = [](char a){ return a=='H'?5:a=='N'?4:a=='B'?3:a=='W'?2:a=='T'?1:(a=='F'?1:0); };
                if (rank(ch) >= rank(grid[r][c])) grid[r][c] = ch;
            };
            for (size_t k = 0; k + 2 < m.indices.size(); k += 3) {
                const auto& a = m.vertices[m.indices[k]];
                const auto& b = m.vertices[m.indices[k + 1]];
                const auto& c = m.vertices[m.indices[k + 2]];
                int pa = U.part[m.indices[k]];
                char ch = (pa==birddata::P_WingL||pa==birddata::P_WingR) ? 'W'
                        : (pa==birddata::P_Beak) ? 'H'
                        : (pa==birddata::P_Neck) ? 'N'
                        : (pa==birddata::P_Tail) ? 'T'
                        : (pa==birddata::P_FootL||pa==birddata::P_FootR) ? 'F' : 'B';
                for (int s = 0; s <= 10; s++)
                    for (int t = 0; t <= 10 - s; t++) {
                        float fs = s / 10.0f, ft = t / 10.0f, fu = 1 - fs - ft;
                        plot(a.x*fu + b.x*fs + c.x*ft, a.z*fu + b.z*fs + c.z*ft, ch);
                    }
            }
            for (int r = 0; r < gh; r++)
                dbgPrint("[pmesh] birdTop v=%d %s %s\n", variant, sp.name, grid[r]);
        }
    }
    return m;
}

// ============================================================================
// 鱼群基础mesh (内嵌数据, 不依赖外部FBX素材)
// 数据: fish_mesh_data.h 头文件内嵌 — 原小鱼群素材(fish_fsv7)经fishfbx
//       转换管线(朝向归一头=-Z/脊柱站点/尾鳍UV标签/全长0.432归一/环绕序
//       修正)一次性导出的678顶点+226三角, temp/gen_fish_header.py生成。
// 10种鱼/鱼群 = 本基础mesh + VS按物种表kFishScale(x/y/z)缩放/拉长/加宽/
// 压扁(vs_particle_mesh与fullLenF/rootZTab三表严格同源), 皮肤=程序化贴图。
// ============================================================================
static ParticleMesh generateFishBaseMesh() {
    ParticleMesh m;
    static_assert(sizeof(float) == sizeof(uint32_t), "float必须32位");
    m.vertices.resize(fishdata::kVertCount);
    for (int i = 0; i < fishdata::kVertCount; i++) {
        MeshVertex& v = m.vertices[i];
        const uint32_t* w = &fishdata::kVerts[i * 8];   // IEEE-754位模式直拷
        std::memcpy(&v.x,  &w[0], 4);
        std::memcpy(&v.y,  &w[1], 4);
        std::memcpy(&v.z,  &w[2], 4);
        std::memcpy(&v.u,  &w[3], 4);
        std::memcpy(&v.v,  &w[4], 4);
        std::memcpy(&v.nx, &w[5], 4);
        std::memcpy(&v.ny, &w[6], 4);
        std::memcpy(&v.nz, &w[7], 4);
    }
    m.indices.assign(fishdata::kIdx, fishdata::kIdx + fishdata::kIndexCount);
    m.textureIndex = 0;
    return m;
}


// ============================================================================
// Mesh Cache — 序列化/反序列化所有mesh的顶点/索引数据
// v4(#2572R2): 每条目[nameLen(4)][name utf8][vertCount(4)][idxCount(4)]
//       [texIdx(4)][vertices data][indices data][nvo(4)][offsets data]
//       (name键=稳定标识: 内置段=编译期slug表, 动态段=注册原名;
//        v3及更早=条目顺序即type id数字键 — 动态id每会话按注册顺序重分配,
//        跨会话绑错属主(实测:warmup落盘扩展cube mesh运行期绑到查看器=立方体);
//        老格式拒收直删文件, 不必兼容)
// ============================================================================
static const uint32_t MESH_CACHE_MAGIC = 0x46434D53; // "FCMS"
// 改动任何mesh生成逻辑/变体布局必须 bump MESH_CACHE_VERSION, 否则旧cache
// 会被继续加载且新mesh不生效; cache内每mesh含variantOffsets, 缺失会导致
// 非均匀变体(鱼/鸟/雹/昆虫各变体tri数不同)按均匀步长寻址错位。
static const uint32_t MESH_CACHE_VERSION = 395; // #2600R4: recalcMeshNormals加signed volume整体朝向校正(绕序内向法线翻正朝外, 不再依赖FS翻转链); R3: 接缝噪声同参; R2: 枕形共享轮廓; R1: 位置焊接; #2572R2: v4 name键格式(拒收直删v≤390 id键老数据); 390:#2572R1持久化收窄内置段; 389:#2527b; 388=#2527a; 387:#2510R16金羽片; 385=R14; 381=R10; 380=R9; 379=R8; 378=R7; 377=R6; 376=R5; 375=R4; 374=R3; 373=R2; 372=R1(baseline); 371:#2506R2; 370:#2506; 369:#2503; 368:#2439R23; 367:R22; 366:R21; 365:R20; 361:R18; 358=R16; 354:v3; 348:R7; 343:R3; 341:R1

// #2572R2: 内置段稳定键表(编译期固定ASCII slug=枚举名小写, 禁i18n本地化名);
// name→槽位映射只依赖此表, 与注册时序无关。
// 槽9 "lightning"=退役闪电占位(#2919独立类别删除, 枚举槽保留 → cache键表不漂移)
static const char* kBuiltinMeshSlug[(int)ParticleType::Count] = {
    "leaf", "petal", "dandelion", "paper", "spark", "bird", "fish", "rain",
    "snowhail", "lightning", "fire", "cloudmist", "smoke", "firework",
    "splash", "ripple", "insect", "bubble"
};
static int builtinSlotFromSlug(const char* name) {
    for (int i = 0; i < (int)ParticleType::Count; i++)
        if (strcmp(kBuiltinMeshSlug[i], name) == 0) return i;
    return -1;
}

// 写一个mesh条目(name + 数据块); false=IO失败
static bool writeCacheEntry(FILE* fp, const char* name, const ParticleMesh& m) {
    uint32_t nl = (uint32_t)strlen(name);
    if (nl == 0 || nl > 255) return false;
    fwrite(&nl, 4, 1, fp);
    fwrite(name, 1, nl, fp);
    int vc = (int)m.vertices.size();
    int ic = (int)m.indices.size();
    fwrite(&vc, 4, 1, fp);
    fwrite(&ic, 4, 1, fp);
    fwrite(&m.textureIndex, 4, 1, fp);
    if (vc > 0) fwrite(m.vertices.data(), sizeof(MeshVertex), vc, fp);
    if (ic > 0) fwrite(m.indices.data(), sizeof(uint32_t), ic, fp);
    // variantOffsets入cache — 不存则加载后空→均匀步长错位(见上)
    int nvo = (int)m.variantOffsets.size();
    fwrite(&nvo, 4, 1, fp);
    if (nvo > 0) fwrite(m.variantOffsets.data(), 4, (size_t)nvo, fp);
    return !ferror(fp);
}

// 读一个mesh条目数据块(name已被调用方消费) → dst; false=损坏/IO失败
static bool readCacheEntryData(FILE* fp, ParticleMesh& dst) {
    int vc = 0, ic = 0, tx = 0;
    if (fread(&vc, 4, 1, fp) != 1 || fread(&ic, 4, 1, fp) != 1 ||
        fread(&tx, 4, 1, fp) != 1) return false;
    // 上限校验防损坏文件巨分配 + 缓冲有效性防御(同atlas cache null写防御)
    if (vc < 0 || vc > (4 << 20) || ic < 0 || ic > (16 << 20)) return false;
    dst.textureIndex = tx;
    if (vc > 0) {
        dst.vertices.resize(vc);
        if (!dst.vertices.data() ||
            fread(dst.vertices.data(), sizeof(MeshVertex), vc, fp) != (size_t)vc)
            return false;
    }
    if (ic > 0) {
        dst.indices.resize(ic);
        if (!dst.indices.data() ||
            fread(dst.indices.data(), sizeof(uint32_t), ic, fp) != (size_t)ic)
            return false;
    }
    // 读回variantOffsets (非均匀变体mesh缺它=均匀步长错位)
    int nvo = 0;
    if (fread(&nvo, 4, 1, fp) != 1 || nvo < 0 || nvo > 64) return false;
    if (nvo > 0) {
        dst.variantOffsets.resize(nvo);
        if (!dst.variantOffsets.data() ||
            fread(dst.variantOffsets.data(), 4, (size_t)nvo, fp) != (size_t)nvo)
            return false;
    }
    return true;
}

bool ParticleMeshLibrary::saveCache(const char* path) {
    // #2572R2: v4 name键 — 内置段按slug表落盘; 动态段name从注册表回查
    // (注册名稳定=跨会话同键), name不可解析的条目跳过(属主运行期自持)
    if ((int)meshes.size() < (int)ParticleType::Count) return false;
    // #3311: name按值持有(旧版tm->name.c_str()裸指针逃逸, 快照销毁后悬垂)
    std::vector<std::pair<std::string, const ParticleMesh*>> items;
    auto& reg = ParticleRegistry::instance();
    for (size_t i = 0; i < meshes.size(); i++) {
        const ParticleMesh& m = meshes[i];
        if (m.vertices.empty() && m.indices.empty()) continue;   // 空槽不落盘
        std::string name;
        if ((int)i < (int)ParticleType::Count)
            name = kBuiltinMeshSlug[i];
        else if (auto tm = reg.getTypeMeta((int)i))
            name = tm->name;
        if (name.empty()) continue;
        items.emplace_back(std::move(name), &m);
    }
    FILE* fp = fcc::fileOpen(path, "wb");
    if (!fp) return false;
    fwrite(&MESH_CACHE_MAGIC, 4, 1, fp);
    fwrite(&MESH_CACHE_VERSION, 4, 1, fp);
    int mc = (int)items.size();
    fwrite(&mc, 4, 1, fp);
    for (auto& [name, m] : items)
        if (!writeCacheEntry(fp, name.c_str(), *m)) { fclose(fp); return false; }
    fclose(fp);
    dbgPrint("[pmesh] Mesh cache已保存: %s (%d meshes)\n", path, mc);
    return true;
}

bool ParticleMeshLibrary::loadCache(const char* path) {
    FILE* fp = fcc::fileOpen(path, "rb");
    if (!fp) return false;
    uint32_t magic = 0, version = 0;
    if (fread(&magic, 4, 1, fp) != 1 || magic != MESH_CACHE_MAGIC) { fclose(fp); return false; }
    if (fread(&version, 4, 1, fp) != 1 || version != MESH_CACHE_VERSION) {
        fclose(fp);
        // #2572R2: 老格式(v≤390=id键)直接清除, 不必兼容(重建=initFromScratch)
        if (std::remove(path) == 0)
            dbgPrint("[pmesh] Mesh cache老格式(v%u,id键)已清除(R2直清): %s\n",
                     version, path);
        return false;
    }
    int mc = 0;
    if (fread(&mc, 4, 1, fp) != 1 || mc < 0 || mc > 4096) { fclose(fp); return false; }
    meshes.resize(kMaxParticleTypes);
    pending_.clear();
    for (int i = 0; i < mc; i++) {
        uint32_t nl = 0;
        char name[256] = {0};
        if (fread(&nl, 4, 1, fp) != 1 || nl == 0 || nl > 255) { fclose(fp); return false; }
        if (fread(name, 1, nl, fp) != nl) { fclose(fp); return false; }
        name[nl] = 0;
        // 内置段name→编译期slug表直接回填; 动态段→pending(属主注册/提交按键取回)
        int slot = builtinSlotFromSlug(name);
        ParticleMesh* dst = nullptr;
        if (slot >= 0) {
            dst = &meshes[(size_t)slot];
        } else {
            if (pending_.size() < kMaxParticleTypes)
                dst = &pending_[name];   // map扩容无引用失效(逐条填充, 数据即本条目)
        }
        if (!dst) { fclose(fp); return false; }   // 不可解析name(老数据残留)=拒收
        if (!readCacheEntryData(fp, *dst)) { fclose(fp); return false; }
    }
    fclose(fp);
    // 计算insectVertsPerVariant
    g_insectVertsPerVariant = 0;
    if (meshes[16].vertices.size() > 0) {
        g_insectVertsPerVariant = (int)meshes[16].vertices.size() / 10;
    }
    dbgPrint("[pmesh] Mesh cache已加载: %s (%d meshes, pending=%zu, insect verts/variant=%d)\n",
             path, mc, pending_.size(), g_insectVertsPerVariant);
    return true;
}

// #2572R2: 动态条目按键取回 — registerType成功(且在本库owner路由上下文)后调用;
// 命中时数据写入meshes[type](调用方负责setMeshData重传)。true=命中
bool ParticleMeshLibrary::applyPendingMesh(const std::string& name, int type) {
    if (type < 0 || type >= (int)meshes.size()) return false;
    auto it = pending_.find(name);
    if (it == pending_.end()) return false;
    meshes[(size_t)type] = std::move(it->second);
    pending_.erase(it);
    dbgPrint("[pmesh] pending mesh按键取回: %s → type %d\n", name.c_str(), type);
    return true;
}

bool ParticleMeshLibrary::init() {
    std::string cacheDir = fccCacheDir();
    fccEnsureCacheDir();
    if (!cacheDir.empty()) {
            std::string cachePath = cacheDir + "/particle_mesh.cache";
            if (loadCache(cachePath.c_str())) return true;
            std::string legacyPath = fccExeDir() + "/particle_mesh.cache";
            if (loadCache(legacyPath.c_str())) return true;
            dbgPrint("[pmesh] Mesh cache未找到或无效, 实时生成mesh...\n");
            bool ok = initFromScratch();
            if (ok) {
                if (saveCache(cachePath.c_str()))
                    dbgPrint("[pmesh] Mesh cache运行期已保存: %s\n", cachePath.c_str());
            }
            return ok;
    }
    return initFromScratch();
}

bool ParticleMeshLibrary::initFromScratch() {
    // 容量=kMaxParticleTypes(64) — 动态注册类型(register_type id≥Count)
    // 的 set_mesh/set_mesh_fbx 需要自有mesh槽位
    meshes.resize(kMaxParticleTypes);
    // (原注释: 实体mesh/体积包围盒代理)
    meshes[0]  = generateLeafMesh(24, 20, 0.45f, 1.0f);
    meshes[1]  = generatePetalMesh(24, 20, 0.55f);
    // Dandelion(2)=蒲公英家族 (#2432): 9变体独立mesh合并变体表 —
    //   v0-2 蒲公英(半球绒球/盘形/扇形, 全带种子) v3-5 轻羽毛(绒羽/小羽/尖翎羽)
    //   v6-8 形状气球(普通/心形/星形); 泡泡独立类型(17)
    // 变体纹理槽 TEX_DAND_BASE(22)+v; VS fvidx=texIdx-22→meshVarOff寻址
    buildDandelionFamily(meshes[2]);
    dbgPrint("[pmesh] dandelion family merged verts=%d idx=%d\n",
             (int)meshes[2].vertices.size(), (int)meshes[2].indices.size());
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
    // Fish(6)=鱼群: 基础mesh=头文件内嵌数据(fish_mesh_data.h,
    // 原小鱼群FBX素材转换导出), 10物种=单一mesh chunk + VS per-物种scale表
    // kFishScale(x/y/z)缩放/拉长/加宽/压扁(vs_particle_mesh与fullLenF/rootZTab
    // 严格同源)。variantOffsets={0,total}单变体表 → VS fvidx=0直寻(不再十变体合并)。
    {
        ParticleMesh& fish = meshes[6];
        fish = generateFishBaseMesh();
        fish.variantOffsets.push_back(0);                                  // 单chunk起始
        fish.variantOffsets.push_back((int)fish.indices.size());           // 末项=展开总数
        fish.textureIndex = 0;
        dbgPrint("[pmesh] fish base mesh verts=%d idx=%d tris=%d (fish_mesh_data.h, 全长=%.3f rootZ=%.4f)\n",
                 (int)fish.vertices.size(), (int)fish.indices.size(),
                 (int)fish.indices.size() / 3, fishdata::kFullLen, fishdata::kRootZ);
    }
    // Rain(7): 体积盒保留占�? 雨丝+配�?水花/水波走全�?FS
    meshes[7]  = volBoxHi;
    // SnowHail(8)=雪雹: 10变体封闭body mesh合并 (雪flake/冰雹/陨石;
    // #2527: 按变体分密度 — flake占位2tris/雹168tris/陨石320tris,
    // variantOffsets非均匀表寻址天然支持)
    {
        ParticleMesh& bolt = meshes[8];
        for (int v = 0; v < 10; v++) {
            ParticleMesh bm = generateSnowBoltBodyMesh(v, 1 + v * 7u);
            bolt.variantOffsets.push_back((int)bolt.indices.size());  // R10f: 展开顶点流偏移
            uint16_t offset = (uint16_t)bolt.vertices.size();
            for (auto& vtx : bm.vertices) bolt.vertices.push_back(vtx);
            for (auto idx : bm.indices) bolt.indices.push_back((uint16_t)(idx + offset));
        }
        bolt.textureIndex = 0;
        bolt.variantOffsets.push_back((int)bolt.indices.size());  // R10f: 末项=展开总数
        dbgPrint("[pmesh] snowbolt merged verts=%d idx=%d (#2527分密度: flake6/雹504/陨石960展开)\n",
                 (int)bolt.vertices.size(), (int)bolt.indices.size());
    }
    meshes[9]  = volBoxHi; // 槽9退役(#2919旧闪电独立类别删除, 归一化流光后不再取用)
    meshes[10] = volBoxHi; // Fire
    meshes[11] = volBox; // CloudMist(云雾) 体积盒
    meshes[12] = volBox; // Smoke volume
    // Splash(14)/Ripple(15): 无独立实体mesh; 全图水波走 jquery.ripples 高度场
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
    // Bubble(17): (#2439)泡泡并入轻飘物家族v9(buildDandelionFamily); 独立类别删除,
    // meshes[17]保留空槽(行为域/Count不漂移)
    return true;
}

bool initParticleMeshes() {
    if (g_particleMeshes) return true;
    g_particleMeshes = new ParticleMeshLibrary();
    return g_particleMeshes->init();
}

// 恢复指定type的内置程序mesh — 与 initFromScratch 同源逐type重建
// (撤销 Lua set_mesh 的整type替换; restore_mesh rpc op 后端)。volBox 系每帧
// 重新生成一次成本可忽略(仅restore时调用)。
bool ParticleMeshLibrary::restoreBuiltin(int type) {
    if (type < 0 || type >= (int)ParticleType::Count) return false;
    if ((int)meshes.size() != kMaxParticleTypes) meshes.resize(kMaxParticleTypes);
    switch (type) {
        case 0: meshes[0] = generateLeafMesh(24, 20, 0.45f, 1.0f); return true;
        case 1: meshes[1] = generatePetalMesh(24, 20, 0.55f); return true;
        case 2: buildDandelionFamily(meshes[2]); return true;  // 蒲公英家族9变体(#2432)
        case 3: meshes[3] = generatePaperMesh(0.15f); return true;
        case 5: {   // Bird: 10变体合并(与initFromScratch同构)
            ParticleMesh& bird = meshes[5];
            bird = ParticleMesh{};
            for (int v = 0; v < 10; v++) {
                ParticleMesh bm = generateBirdMesh(v);
                bird.variantOffsets.push_back((int)bird.indices.size());
                uint16_t offset = (uint16_t)bird.vertices.size();
                for (auto& vtx : bm.vertices) bird.vertices.push_back(vtx);
                for (auto idx : bm.indices)
                    bird.indices.push_back((uint16_t)(idx + offset));
            }
            bird.variantOffsets.push_back((int)bird.indices.size());
            bird.textureIndex = 0;
            return true;
        }
        case 6: {   // 鱼群: 单chunk基础mesh(fish_mesh_data.h)
            ParticleMesh& fish = meshes[6];
            fish = generateFishBaseMesh();
            fish.variantOffsets.push_back(0);
            fish.variantOffsets.push_back((int)fish.indices.size());
            fish.textureIndex = 0;
            return true;
        }
        case 7: case 9: case 10:
            meshes[type] = generateVolumeBoxMeshSubdiv(6); return true;
        case 8: {   // 雪雹: 10变体合并
            ParticleMesh& bolt = meshes[8];
            bolt = ParticleMesh{};
            for (int v = 0; v < 10; v++) {
                ParticleMesh bm = generateSnowBoltBodyMesh(v, 1 + v * 7u);
                bolt.variantOffsets.push_back((int)bolt.indices.size());
                uint16_t offset = (uint16_t)bolt.vertices.size();
                for (auto& vtx : bm.vertices) bolt.vertices.push_back(vtx);
                for (auto idx : bm.indices)
                    bolt.indices.push_back((uint16_t)(idx + offset));
            }
            bolt.textureIndex = 0;
            bolt.variantOffsets.push_back((int)bolt.indices.size());
            return true;
        }
        case 11: case 12:
            meshes[type] = generateVolumeBoxMesh(); return true;
        case 16: {  // 昆虫: 10变体合并
            ParticleMesh& insect = meshes[16];
            insect = ParticleMesh{};
            g_insectVertsPerVariant = 0;
            for (int v = 0; v < 10; v++) {
                ParticleMesh im = generateInsectMesh(v);
                if (v == 0) g_insectVertsPerVariant = (int)im.vertices.size();
                uint16_t offset = (uint16_t)insect.vertices.size();
                for (auto& vtx : im.vertices) insect.vertices.push_back(vtx);
                insect.variantOffsets.push_back((int)insect.indices.size());
                for (auto idx : im.indices) insect.indices.push_back(idx + offset);
            }
            insect.textureIndex = 0;
            insect.variantOffsets.push_back((int)insect.indices.size());
            return true;
        }
        case 17: {  // 泡泡(#2432): UV球单chunk
            ParticleMesh& bub = meshes[17];
            bub = generateBubbleMesh(13);
            bub.variantOffsets.push_back(0);
            bub.variantOffsets.push_back((int)bub.indices.size());
            return true;
        }
        default: return false;   // 4/13/14/15 无实体mesh
    }
}

void shutdownParticleMeshes() {
    delete g_particleMeshes;
    g_particleMeshes = nullptr;
}

bool saveParticleMeshCache(const char* path) {
    if (!g_particleMeshes) return false;
    return g_particleMeshes->saveCache(path);
}

// ============================================================================
// fbx 来源变体构建 — mesh库原生支持外部fbx模型(声明见头文件)
// ============================================================================
bool buildFbxVariants(const fbx::FbxSceneData& scene,
                      const FbxMeshBuildParams& p,
                      const std::vector<FbxMeshVarSpec>& specs,
                      std::vector<FbxMeshVarResult>& out,
                      FbxSkinBuild* skinOut) {
    out.clear();
    // 变体数上限=kMaxVariantsPerType(256, 数据驱动 — 动态类型
    // register_type容量内的多变体集合; rpc层已按registry容量预校验)
    if (specs.empty() || specs.size() > (size_t)kMaxVariantsPerType) return false;
    const bool skinOn = p.skeletal && skinOut;
    GpuSkinAsset skinAsset;
    float skinRoot[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    fbxm::Mat4 skinRootM = fbxm::mat4Identity();
    std::vector<fbxm::Mat4> vertXf, rigid;
    int skinNodes = 0;
    if (skinOn) {
        if (!buildGpuSkinAsset(scene, skinAsset)) return false;
        std::vector<fbxm::Mat4> worlds;
        fbx::evaluatePose(scene, -1, 0.0, worlds);
        fbx::computeSkinMatrices(scene, worlds, vertXf);
        rigid.assign(scene.meshes.size(), fbxm::mat4Identity());
        for (size_t mi = 0; mi < scene.meshes.size(); ++mi) {
            const fbx::FbxMesh& m = scene.meshes[mi];
            bool weighted = m.skinned && !m.boneIdx.empty();
            if (weighted) continue;
            if (m.node >= 0 && m.node < (int)vertXf.size())
                rigid[mi] = fbxm::mat4Mul(vertXf[(size_t)m.node], m.geometryToWorld);
            else
                rigid[mi] = m.geometryToWorld;
        }
        float bxn = scene.boundsMin.x, byn = scene.boundsMin.y, bzn = scene.boundsMin.z;
        float bxx = scene.boundsMax.x, byx = scene.boundsMax.y, bzx = scene.boundsMax.z;
        bool boundsOk = (bxx > bxn + 1e-5f) || (byx > byn + 1e-5f) || (bzx > bzn + 1e-5f);
        float span = boundsOk ? std::max(bxx - bxn, 1e-6f) : 1.f;
        float sc = p.fitLength > 0 ? p.fitLength / span : 1.f;
        float cx = boundsOk ? 0.5f * (bxn + bxx) : 0.f;
        float cy = boundsOk ? 0.5f * (byn + byx) : 0.f;
        float cz = boundsOk ? 0.5f * (bzn + bzx) : 0.f;
        skinRootFromBounds(cx, cy, cz, sc, p.yawQuarters, p.flipY, skinRoot);
        memcpy(skinRootM.m, skinRoot, sizeof(skinRoot));
        skinNodes = (int)scene.nodes.size();
    }
    // 绕Y轴 yawQ×90°: q=-1 → (x,y,z)→(-z,y,x) (det=+1, 法线同变换)
    const int q = ((p.yawQuarters % 4) + 4) % 4;   // 归一到 0..3
    const float ca = (q & 1) ? 0.0f : 1.0f;
    const float sa = (q == 1) ? 1.0f : (q == 3) ? -1.0f : 0.0f;
    auto rotP = [&](float x, float y, float z, float& ox, float& oy, float& oz) {
        ox = ca * x + sa * z;
        oy = y;
        oz = -sa * x + ca * z;
    };
    for (const FbxMeshVarSpec& spec : specs) {
        out.push_back({});
        FbxMeshVarResult& vo = out.back();
        vo.variant = spec.variant;
        vo.uvRaw = p.uvRaw;   // 来源原生UV(渲染端跳过内置分区路径)
        if (spec.variant < 0 || spec.variant >= kMaxVariantsPerType) return false;
        // 占位变体: 3顶点微三角(渲染路径不采样的群槽占位)
        if (spec.placeholder) {
            const float ph[3 * 8] = {
                0, 0, -0.1f, 4.5f, 0.5f, 0, 0, 1,
                0.005f, 0, -0.1f, 4.5f, 0.5f, 0, 0, 1,
                0, 0.005f, -0.1f, 4.5f, 0.5f, 0, 0, 1};
            for (int k = 0; k < 3; ++k) {
                MeshVertex mv;
                mv.x = ph[k*8]; mv.y = ph[k*8+1]; mv.z = ph[k*8+2];
                mv.u = ph[k*8+3]; mv.v = ph[k*8+4];
                mv.nx = ph[k*8+5]; mv.ny = ph[k*8+6]; mv.nz = ph[k*8+7];
                vo.verts.push_back(mv);
            }
            continue;
        }
        // 定位部件集: 按材质贴图名聚合 或 按材质索引聚合(纯色组) 或 指定单部件
        std::vector<const fbx::FbxMesh*> parts;
        // #2432合并: 每part归属组索引/纯色标志(与parts并行; 非merge时-1/统一)
        std::vector<int> partGroup;
        std::vector<char> partSolid;
        // uvTile解码需该变体贴图原生尺寸(瓦片/tex比值逐贴图不同)
        int texW = 0, texH = 0;
        // 纯色材质组(材质无贴图) → 顶点UV取1x1纯色槽中心0.5: 模型常为常量UV,
        // 落在纹素边界会采到邻居槽黑边(查看器fbx_player同源做法)。
        bool solidUv = false;
        // #2432纯色键前缀(与registry kSolidKeyPrefix同值; 本地定义避免反向include)
        static const char kSolidPre[] = "@mat:";
        if (!spec.mergeGroups.empty()) {
            // 合并导入: 多组并集(贴图名/@mat:N)聚合为单mesh; UV按uvRects
            // 重映射进图集子矩形(solidUv部件的0.5→rect中心自动正确)。
            if (spec.mergeGroups.size() != spec.uvRects.size() &&
                !spec.uvRects.empty())
                return false;
            for (const auto& m : scene.meshes) {
                if (m.vertexCount < 3) continue;
                int ti = (m.material >= 0 &&
                          m.material < (int)scene.materials.size())
                             ? scene.materials[m.material].texture : -1;
                std::string tn = (ti >= 0 && ti < (int)scene.textures.size())
                                     ? scene.textures[ti].name
                                     : std::string();
                if (!tn.empty()) {
                    for (size_t gi = 0; gi < spec.mergeGroups.size(); ++gi)
                        if (spec.mergeGroups[gi] == tn) {
                            parts.push_back(&m);
                            partGroup.push_back((int)gi);
                            partSolid.push_back(0);
                            break;
                        }
                } else {
                    for (size_t gi = 0; gi < spec.mergeGroups.size(); ++gi) {
                        const std::string& g = spec.mergeGroups[gi];
                        if (g.compare(0, sizeof(kSolidPre) - 1, kSolidPre) != 0)
                            continue;
                        int mi = atoi(g.c_str() + sizeof(kSolidPre) - 1);
                        if (mi == m.material) {
                            parts.push_back(&m);
                            partGroup.push_back((int)gi);
                            partSolid.push_back(1);
                            break;
                        }
                    }
                }
            }
            if (parts.empty()) return false;
        } else if (!spec.texture.empty()) {
            for (const auto& m : scene.meshes) {
                int ti = (m.material >= 0 && m.material < (int)scene.materials.size())
                             ? scene.materials[m.material].texture : -1;
                if (ti >= 0 && ti < (int)scene.textures.size() &&
                    scene.textures[ti].name == spec.texture) {
                    parts.push_back(&m);
                    if (texW <= 0 || texH <= 0) {
                        texW = scene.textures[ti].w;
                        texH = scene.textures[ti].h;
                    }
                }
            }
            if (parts.empty()) return false;
        } else if (spec.matIdx >= -1) {
            // 材质聚合组(含无材质mesh组matIdx=-1, 反照率默认灰由调用方供应)
            int ti = -1;
            if (spec.matIdx >= 0 && spec.matIdx < (int)scene.materials.size())
                ti = scene.materials[spec.matIdx].texture;
            if (ti >= 0 && ti < (int)scene.textures.size()) {
                texW = scene.textures[ti].w;
                texH = scene.textures[ti].h;
            } else {
                solidUv = true;
            }
            for (const auto& m : scene.meshes)
                if (m.material == spec.matIdx && m.vertexCount >= 3) parts.push_back(&m);
            if (parts.empty()) return false;
        } else if (spec.meshIdx >= 0 &&
                   spec.meshIdx < (int)scene.meshes.size()) {
            const fbx::FbxMesh& m = scene.meshes[spec.meshIdx];
            parts.push_back(&m);
            int ti = (m.material >= 0 && m.material < (int)scene.materials.size())
                         ? scene.materials[m.material].texture : -1;
            if (ti >= 0 && ti < (int)scene.textures.size()) {
                texW = scene.textures[ti].w;
                texH = scene.textures[ti].h;
            }
        } else {
            return false;
        }
        // 展开顶点(geometryToWorld后; maxTris均匀抽样) + 全件bounds
        // skeletal: p/n 留在 mesh local, rp=根变换后的蒙皮位置(只用于部件包围盒)
        struct Part {
            std::vector<float> p, n, uv, rp;
            std::vector<uint16_t> bi;
            std::vector<float> bw;
        };
        std::vector<Part> pv;
        float bxn = 1e30f, byn = 1e30f, bzn = 1e30f;
        float bxx = -1e30f, byx = -1e30f, bzz = -1e30f;
        for (const fbx::FbxMesh* m : parts) {
            pv.push_back({});
            Part& dst = pv.back();
            size_t nTris = m->vertexCount / 3;
            size_t stride = 1;
            if (p.maxTris > 0 && nTris > (size_t)p.maxTris)
                stride = (nTris + p.maxTris - 1) / p.maxTris;
            for (size_t t = 0; t < nTris; t += stride) {
                for (int k = 0; k < 3; ++k) {
                    size_t i = t * 3 + k;
                    fbxm::Vec3 pos;
                    fbxm::Vec3 nn;
                    if (skinOn) {
                        float lx = m->px[i], ly = m->py[i], lz = m->pz[i];
                        nn = {m->nx.empty() ? 0.f : m->nx[i],
                              m->ny.empty() ? 0.f : m->ny[i],
                              m->nz.empty() ? 1.f : m->nz[i]};
                        int meshIndex = (int)(m - scene.meshes.data());
                        bool weighted = m->skinned && !m->boneIdx.empty() &&
                                        m->boneIdx.size() >= (i + 1) * 4 &&
                                        m->boneW.size() >= (i + 1) * 4;
                        uint16_t bi[4] = {};
                        float bw[4] = {};
                        float wsum = 0;
                        if (weighted) {
                            for (int b = 0; b < 4; ++b) {
                                bi[b] = m->boneIdx[i * 4 + b];
                                bw[b] = m->boneW[i * 4 + b];
                                wsum += bw[b];
                            }
                        }
                        fbxm::Vec3 lp{lx, ly, lz};
                        if (!weighted || wsum < 1e-6f) {
                            bi[0] = (uint16_t)(skinNodes + meshIndex);
                            bi[1] = bi[2] = bi[3] = 0;
                            bw[0] = 1.f; bw[1] = bw[2] = bw[3] = 0.f;
                            pos = fbxm::mat4TransformPoint(rigid[(size_t)meshIndex], lp);
                        } else {
                            pos = {0, 0, 0};
                            for (int b = 0; b < 4; ++b) {
                                if (bw[b] <= 0.f || bi[b] >= vertXf.size()) continue;
                                pos = pos + fbxm::mat4TransformPoint(vertXf[bi[b]], lp) * bw[b];
                            }
                        }
                        fbxm::Vec3 rp = fbxm::mat4TransformPoint(skinRootM, pos);
                        dst.p.push_back(lx); dst.p.push_back(ly); dst.p.push_back(lz);
                        dst.rp.push_back(rp.x); dst.rp.push_back(rp.y); dst.rp.push_back(rp.z);
                        for (int b = 0; b < 4; ++b) {
                            dst.bi.push_back(bi[b]);
                            dst.bw.push_back(bw[b]);
                        }
                        pos = rp;
                    } else {
                        pos = fbxm::mat4TransformPoint(
                            m->geometryToWorld, {m->px[i], m->py[i], m->pz[i]});
                        nn = fbxm::mat4TransformDir(
                            m->geometryToWorld,
                            {m->nx.empty() ? 0.f : m->nx[i],
                             m->ny.empty() ? 0.f : m->ny[i],
                             m->nz.empty() ? 1.f : m->nz[i]});
                        dst.p.push_back(pos.x); dst.p.push_back(pos.y);
                        dst.p.push_back(pos.z);
                    }
                    float nl = std::sqrt(nn.x*nn.x + nn.y*nn.y + nn.z*nn.z);
                    if (nl > 1e-9f) { nn.x /= nl; nn.y /= nl; nn.z /= nl; }
                    dst.uv.push_back(m->u.empty() ? 0.f : m->u[i]);
                    dst.uv.push_back(m->v.empty() ? 0.f : m->v[i]);
                    dst.n.push_back(nn.x); dst.n.push_back(nn.y);
                    dst.n.push_back(nn.z);
                    bxn = std::min(bxn, pos.x); bxx = std::max(bxx, pos.x);
                    byn = std::min(byn, pos.y); byx = std::max(byx, pos.y);
                    bzn = std::min(bzn, pos.z); bzz = std::max(bzz, pos.z);
                }
            }
        }
        // 归一化基准: 旋转前X跨度=全长; 中心=全件bounds中心
        const float span = std::max(bxx - bxn, 1e-6f);
        const float s = p.fitLength > 0 ? p.fitLength / span : 1.0f;
        const float cx = (bxn + bxx) * 0.5f, cy = (byn + byx) * 0.5f,
                    cz = (bzn + bzz) * 0.5f;
        // 该变体的体型morph预补偿(VS端 mpos*=fs3 还原, 保持FBX原生体型)
        float fs[3] = {1.0f, 1.0f, 1.0f};
        if (!p.fsScale.empty()) {
            int fi = std::min(spec.variant, (int)p.fsScale.size() - 1);
            fs[0] = p.fsScale[fi][0];
            fs[1] = p.fsScale[fi][1];
            fs[2] = p.fsScale[fi][2];
        }
        // 逐部件变换 → 顶点流 + 归一化域per-part bounds(动画分类)
        std::vector<std::array<float, 6>> partBb(pv.size());
        for (size_t pi = 0; pi < pv.size(); ++pi) {
            Part& src = pv[pi];
            const size_t nv = src.p.size() / 3;
            float pmn[3] = {1e30f, 1e30f, 1e30f};
            float pmx[3] = {-1e30f, -1e30f, -1e30f};
            float uvmn[2] = {1e30f, 1e30f};      // 最终UV域(含wrap/平移) AABB
            float uvMx[2] = {-1e30f, -1e30f};
            for (size_t i = 0; i < nv; ++i) {
                float ox, oy, oz, nx, ny, nz;
                float sx = 0, sy = 0, sz = 0, snx = 0, sny = 0, snz = 1;
                if (skinOn) {
                    ox = src.rp[i * 3]; oy = src.rp[i * 3 + 1]; oz = src.rp[i * 3 + 2];
                    sx = src.p[i * 3]; sy = src.p[i * 3 + 1]; sz = src.p[i * 3 + 2];
                    snx = src.n[i * 3]; sny = src.n[i * 3 + 1]; snz = src.n[i * 3 + 2];
                    nx = snx; ny = sny; nz = snz;
                } else {
                rotP(src.p[i*3] - cx, src.p[i*3+1] - cy,
                     src.p[i*3+2] - cz, ox, oy, oz);
                ox *= s; oy *= s; oz *= s;
                rotP(src.n[i*3], src.n[i*3+1], src.n[i*3+2], nx, ny, nz);
                // flipY背腹翻转 — 背部对齐引擎+Y约定(camPitch
                // 俯仰/顶光语义正确化), 法线ny同步翻转, UV不随动
                if (p.flipY) {
                    oy = -oy;
                    ny = -ny;
                }
                }
                // bounds用补偿前归一化域(与动画阈值语义一致)
                float* vals[3] = {&ox, &oy, &oz};
                for (int c = 0; c < 3; ++c) {
                    pmn[c] = std::min(pmn[c], *vals[c]);
                    pmx[c] = std::max(pmx[c], *vals[c]);
                }
                float uu = src.uv[i*2], vv = src.uv[i*2+1];
                const bool solidPt = partSolid.empty()
                                         ? solidUv
                                         : partSolid[pi] != 0;
                if (solidPt) {
                    uu = 0.5f;   // 纯色1x1槽中心(查看器同源)
                    vv = 0.5f;
                } else if (!p.uvRaw) {
                    // 非uvRaw(内置鱼群皮肤图等"v=0=图顶"瓦片约定素材):
                    // 显式uvTile声明按 fract(uv×tile/tex) 解码;
                    // 否则uvWrap按整图fract。
                    float tileW = (float)p.uvTile[0];
                    float tileH = (float)p.uvTile[1];
                    if (tileW > 0 && tileH > 0 && texW > 0 && texH > 0) {
                        uu *= tileW / (float)texW;  uu -= std::floor(uu);
                        vv *= tileH / (float)texH;  vv -= std::floor(vv);
                    } else if (p.uvWrap) {
                        uu -= std::floor(uu);
                        vv -= std::floor(vv);
                    }
                    uu += p.uvBodyU;
                }
                // #2432合并: UV重映射进图集子矩形(fract折回 — 合并图集下
                // tile域语义自然退化为[0,1]域; 纯色0.5→子块中心)
                if (!spec.uvRects.empty()) {
                    const auto& r = spec.uvRects[partGroup[pi]];
                    uu = r[0] + (uu - std::floor(uu)) * r[2];
                    vv = r[1] + (vv - std::floor(vv)) * r[3];
                }
                // uvRaw: UV完全原样保留(fbx原始tile域值, 如v∈[1,1.5])。
                // 唯一事实源=fbx数据; 采样语义由各渲染端按自己的贴图上传方式
                // 适配: gpuscene链(翻转上传+REPEAT wrap)天然逐像素对齐查看器;
                // atlas槽FS注入(row0=图顶直传)用 row=(1-fract(v))×H 同公式。
                uvmn[0] = std::min(uvmn[0], uu); uvMx[0] = std::max(uvMx[0], uu);
                uvmn[1] = std::min(uvmn[1], vv); uvMx[1] = std::max(uvMx[1], vv);
                // 体型morph预补偿(除法) + 法线*fs归一。skeletal 顶点留在
                // mesh local, 根变换(含 yaw/flip/fit)在骨骼矩阵里。
                MeshVertex mv;
                if (skinOn) {
                    mv.x = sx; mv.y = sy; mv.z = sz;
                    mv.nx = snx; mv.ny = sny; mv.nz = snz;
                } else {
                    mv.x = ox / fs[0]; mv.y = oy / fs[1]; mv.z = oz / fs[2];
                    float fx = nx * fs[0], fy = ny * fs[1], fz = nz * fs[2];
                    float fl = std::sqrt(fx*fx + fy*fy + fz*fz);
                    if (fl > 1e-9f) { fx /= fl; fy /= fl; fz /= fl; }
                    mv.nx = fx; mv.ny = fy; mv.nz = fz;
                }
                mv.u = uu; mv.v = vv;
                vo.verts.push_back(mv);
                if (skinOn && src.bi.size() >= (i + 1) * 4 &&
                    src.bw.size() >= (i + 1) * 4) {
                    for (int b = 0; b < 4; ++b) {
                        vo.skinIdx.push_back(src.bi[i * 4 + b]);
                        vo.skinW.push_back(src.bw[i * 4 + b]);
                    }
                }
            }
            partBb[pi] = {pmn[0], pmn[1], pmn[2], pmx[0], pmx[1], pmx[2]};
            // 部件分段清单(名+顶点区间+归一化域bounds) — 供注入端
            // 按部件名(眼/鳃/背鳍/胸鳍/尾鳍)定位自绘动画域, 而非bounds启发式。
            {
                FbxMeshVarResult::PartSpan ps;
                // 部件名=实例节点名(ufbx mesh 节点名, 同 fbx.mesh_groups 输出;
                // FbxMesh 本身无序名 — 名称在节点表上)。越界/无名=空串。
                if (parts[pi] && parts[pi]->node >= 0 &&
                    parts[pi]->node < (int)scene.nodes.size())
                    ps.name = scene.nodes[parts[pi]->node].name;
                ps.start = (int)(vo.verts.size()) - (int)nv;
                ps.count = (int)nv;
                for (int c = 0; c < 3; ++c) {
                    ps.bmin[c] = pmn[c];
                    ps.bmax[c] = pmx[c];
                }
                ps.uvmin[0] = uvmn[0]; ps.uvmin[1] = uvmn[1];
                ps.uvmax[0] = uvMx[0]; ps.uvmax[1] = uvMx[1];
                vo.parts.push_back(std::move(ps));
            }
        }
        // 动画阈值分类(归一化域): 身体=最大包围盒体积部件;
        // 尾鳍=尾部35%区非身体部件(枢轴取其z下界); 胸鳍=中段横向宽部件
        if (p.wantAnim && !pv.empty()) {
            float fmn[3] = {1e30f, 1e30f, 1e30f};
            float fmx[3] = {-1e30f, -1e30f, -1e30f};
            for (auto& b : partBb)
                for (int c = 0; c < 3; ++c) {
                    fmn[c] = std::min(fmn[c], b[c]);
                    fmx[c] = std::max(fmx[c], b[c + 3]);
                }
            const float zSpan = fmx[2] - fmn[2];
            size_t bodyIdx = 0;
            float bestVol = -1;
            for (size_t pi = 0; pi < partBb.size(); ++pi) {
                auto& b = partBb[pi];
                float vol = (b[3]-b[0]) * (b[4]-b[1]) * (b[5]-b[2]);
                if (vol > bestVol) { bestVol = vol; bodyIdx = pi; }
            }
            float tailZ = fmx[2] - zSpan * 0.30f;
            float pz0 = 1e30f, pz1 = -1e30f, pX = 0;
            for (size_t pi = 0; pi < partBb.size(); ++pi) {
                if (pi == bodyIdx) continue;
                auto& b = partBb[pi];
                if (b[5] > fmx[2] - zSpan * 0.35f)
                    tailZ = std::min(tailZ, b[2]);
                float zc = (b[2] + b[5]) * 0.5f;
                if (std::fabs(zc) < zSpan * 0.3f &&
                    (b[3] - b[0]) > zSpan * 0.06f) {
                    pz0 = std::min(pz0, b[2]);
                    pz1 = std::max(pz1, b[5]);
                    pX = std::max(pX, std::max(std::fabs(b[0]),
                                               std::fabs(b[3])));
                }
            }
            float bodyHalfW = std::max(std::fabs(partBb[bodyIdx][0]),
                                       std::fabs(partBb[bodyIdx][3]));
            if (pX < bodyHalfW * 1.05f) pX = bodyHalfW * 1.05f;
            if (pz0 > pz1) { pz0 = -0.05f; pz1 = 0.05f; }
            vo.tailZ = std::max(tailZ, fmn[2] + zSpan * 0.55f);
            vo.pectZ0 = pz0; vo.pectZ1 = pz1; vo.pectX = pX;
            vo.bodyHalfW = bodyHalfW;
        }
        if (vo.verts.size() >= 1u << 20) return false;   // uint32域防御(单变体上限1M)
    }
    if (skinOn) {
        skinOut->valid = true;
        skinOut->asset = std::move(skinAsset);
        memcpy(skinOut->root, skinRoot, sizeof(skinRoot));
    }
    return true;
}

bool commitFbxVariants(int type, const std::vector<FbxMeshVarResult>& builds) {
    ParticleMesh* dst = g_particleMeshes ? g_particleMeshes->mutableMesh(type)
                                         : nullptr;
    if (!dst || builds.empty()) {
        // 失败必须落日志(静默失败会导致登记ok但渲染无物, 难以排查)
        dbgPrint("[pmesh] commitFbxVariants type=%d FAIL: %s\n", type,
                 !g_particleMeshes ? "mesh library not ready"
                                   : "type out of mesh capacity or empty builds");
        return false;
    }
    dst->vertices.clear();
    dst->indices.clear();
    dst->variantOffsets.clear();
    dst->skinIdx.clear();
    dst->skinW.clear();
    // 全变体同源 → uvRaw 由首个变体决定(上传端写meshInfo.w,
    // VS/FS据此跳过内置UV分区动画/皮肤路径)
    dst->uvRaw = builds.front().uvRaw;
    int off = 0;
    // 变体号升序写入(与 set_mesh 槽序同构, VS按variantOffsets寻址)
    std::vector<const FbxMeshVarResult*> seq;
    for (const auto& b : builds) seq.push_back(&b);
    std::sort(seq.begin(), seq.end(),
              [](const FbxMeshVarResult* a, const FbxMeshVarResult* b2) {
                  return a->variant < b2->variant;
              });
    bool anySkin = false;
    for (const FbxMeshVarResult* vo : seq) {
        if (!vo->skinIdx.empty() && vo->skinIdx.size() == vo->verts.size() * 4 &&
            vo->skinW.size() == vo->skinIdx.size())
            anySkin = true;
    }
    for (const FbxMeshVarResult* vo : seq) {
        dst->variantOffsets.push_back(off);
        for (size_t i = 0; i < vo->verts.size(); ++i) {
            dst->indices.push_back((uint32_t)(off + (uint32_t)i));  // type内全局索引
            dst->vertices.push_back(vo->verts[i]);
            if (anySkin) {
                if (vo->skinIdx.size() == vo->verts.size() * 4) {
                    for (int b = 0; b < 4; ++b) {
                        dst->skinIdx.push_back(vo->skinIdx[i * 4 + b]);
                        dst->skinW.push_back(vo->skinW[i * 4 + b]);
                    }
                } else {
                    for (int b = 0; b < 4; ++b) {
                        dst->skinIdx.push_back(0);
                        dst->skinW.push_back(0.f);
                    }
                }
            }
        }
        off += (int)vo->verts.size();
    }
    dst->variantOffsets.push_back(off);
    dst->textureIndex = particleTypeTexBase(type);
    requestMeshLibraryUpload();   // #2654: 媒体期排队让路, 非媒体期owner立即重传
    return true;
}

// === #2654 mesh库GPU重传: 媒体前台期让路 + 多次请求合并 ===
namespace {
std::atomic<bool> s_meshUploadDirty{false};

void uploadMeshLibraryNow() {   // owner线程(DX域=主线程)
    if (!g_particleMeshes || !g_particleSystem) return;
    const ParticleMesh* all = g_particleMeshes->getAllMeshes();
    const int n = g_particleMeshes->getMeshCount();
    if (n <= 0) return;
    // (#3082 P0 开图卡顿根除) 两阶段化: 拷贝输入(与mesh库更新同线程=顺序安全,
    // ~30ms) → 工作线程build(29MB CPU, ~200-400ms 不阻塞) → 主线程帧泵
    // flushDeferredMeshUpload 内 apply(主+FS共享blob, 快提交~20ms×2)。
    // 原 setMeshData 直调路径(主+FS各29MB一次性) = SLOW帧982ms根因, 退役。
    std::vector<ParticleMesh> snapshot(all, all + n);
    g_particleSystem->kickMeshBlobBuild(std::move(snapshot));
}
} // namespace

// #2654风主令·按需: mesh库VB只在粒子真要渲染时上传(有活跃发射器=主或FS系统
// 任一在场); 0发射器场景整库重传毫无意义(内置库915k顶点≈29MB白烧)。
static bool meshNeededNow() {
    if (!g_particleUI) return false;
    return g_particleUI->hasMainEmitters() || g_particleUI->hasFsEmitters();
}

void requestMeshLibraryUpload() {
    if (mediaForegroundBusy() || !meshNeededNow()) {
        s_meshUploadDirty.store(true);   // 媒体期/无需求: 只排队, 不占主线程帧时间
        return;
    }
    particleRunOnOwner([] { uploadMeshLibraryNow(); });
}

void flushDeferredMeshUpload() {
    // (#3082 P0) blob就绪→主+FS各自快提交(~20ms, 本帧内完成); FS共享主系统blob
    if (g_particleSystem) {
        ParticleSystem::MeshUploadBlob* blob = g_particleSystem->takeMeshBlobIfReady();
        if (blob) {
            std::unique_ptr<ParticleSystem::MeshUploadBlob> own(blob);
            g_particleSystem->applyMeshUploadBlob(*own);
            if (g_particleSystemFS) g_particleSystemFS->applyMeshUploadBlob(*own);
            // 取用即消化: 再排队时由 kickMeshBlobBuild 重新构建
            s_meshUploadDirty.store(false);
        }
    }
    if (!s_meshUploadDirty.load()) return;
    if (mediaForegroundBusy() || !meshNeededNow()) return;   // 仍未需要 → 继续让路
    s_meshUploadDirty.store(false);      // 合并: 排队的多次请求一次重传消化
    particleRunOnOwner([] { uploadMeshLibraryNow(); });
}
bool meshLibraryUploadDeferred() { return s_meshUploadDirty.load(); }

} // namespace particles

