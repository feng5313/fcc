// ============================================================================
// particle_mesh.cpp — 程序化粒子3D模型生成器实现
// ============================================================================
#include "particle_mesh.h"
#include "noise_engine.h"
#include "particle_system.h"
#include <cmath>
#include <algorithm>
#include <functional>

namespace particles {

ParticleMeshLibrary* g_particleMeshes = nullptr;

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
// 冰雹: 不规则球体
// ============================================================================
ParticleMesh generateHailMesh(float radius, int subdiv, int seed) {
    ParticleMesh m;
    ptex::PerlinNoise3D perlin(seed);
    for (int j = 0; j <= subdiv; j++) {
        for (int i = 0; i <= subdiv; i++) {
            float phi = (float)j/subdiv * 3.14159f;
            float theta = (float)i/subdiv * 6.28318f;
            float r = radius + perlin.noise(sinf(phi)*cosf(theta)*3, cosf(phi)*3, sinf(phi)*sinf(theta)*3) * 0.05f;
            MeshVertex v;
            v.x = r*sinf(phi)*cosf(theta); v.y = r*cosf(phi); v.z = r*sinf(phi)*sinf(theta);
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
bool ParticleMeshLibrary::init() {
    meshes.resize((int)ParticleType::Count);
    // 只为需要真实3D形状的类型生成网格:
    // 叶(0), 花瓣(1), 蒲公英(2), 纸片(3), 雪花(6), 雨滴(7), 冰雹(8)
    // 其余类型(火星/萤火虫/闪电/火/蒸汽/烟/烟花)使用billboard渲染(效果更好)
    meshes[0]  = generateLeafMesh(24, 20, 0.45f, 1.0f);   // Leaf: 近矩形网格, alpha控制叶形
    meshes[1]  = generatePetalMesh(24, 20, 0.55f);         // Petal: 与叶同级细分, alpha定形
    meshes[2]  = generateDandelionMesh(7);               // Dandelion: superset mesh, VS按variant变形
    meshes[3]  = generatePaperMesh(0.15f);                   // Paper: 微弯
    meshes[6]  = generateSnowflakeMesh(6, 3, 0.5f);          // Snowflake
    // meshes[7] removed — Rain uses billboard (streak texture) not 3D mesh
    // 3D mesh makes rain look like blue petals falling; billboard streaks look like real rain
    meshes[8]  = generateHailMesh(0.4f, 8);                  // Hail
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

} // namespace particles
