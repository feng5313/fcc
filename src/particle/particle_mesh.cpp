// ============================================================================
// particle_mesh.cpp — 程序化粒子3D模型生成器实现
// ============================================================================
#include "particle_mesh.h"
#include "noise_engine.h"
#include "particle_system.h"
#include <cmath>
#include <algorithm>
#include <functional>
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
// 树叶模型: 弯曲椭圆叶片
// ============================================================================
ParticleMesh generateLeafMesh(int sx, int sy, float curl, float aspect, int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D perlin(seed);
    // 顶点: 椭圆参数化网格, 添加z弯曲和叶尖收窄
    for (int j = 0; j <= sy; j++) {
        for (int i = 0; i <= sx; i++) {
            float u = (float)i / sx * 2.0f - 1.0f; // [-1,1]
            float v = (float)j / sy * 2.0f - 1.0f; // [-1,1]
            // 椭圆轮廓: 宽度随|v|收窄
            float taper = sqrtf(std::max(0.0f, 1.0f - v*v*0.7f));
            float px = u * aspect * taper;
            float py = v;
            // Z方向弯曲: 中间凸起+边缘下垂
            float r = sqrtf(px*px + py*py);
            float pz = (1.0f - r*r) * curl;
            // 噪声微变形
            float n = perlin.noise(u*3, v*3) * 0.03f;
            pz += n;
            MeshVertex vtx;
            vtx.x = px; vtx.y = py; vtx.z = pz;
            vtx.u = (u + 1.0f) * 0.5f;
            vtx.v = (v + 1.0f) * 0.5f;
            // 法线 (近似)
            float dzdu = -2.0f*px*curl;
            float dzdv = -2.0f*py*curl;
            vtx.nx = -dzdu; vtx.ny = -dzdv; vtx.nz = 1.0f;
            float nlen = sqrtf(vtx.nx*vtx.nx + vtx.ny*vtx.ny + vtx.nz*vtx.nz);
            vtx.nx /= nlen; vtx.ny /= nlen; vtx.nz /= nlen;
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
// 花瓣模型: 卷曲水滴形曲面
// ============================================================================
ParticleMesh generatePetalMesh(int sx, int sy, float curl, int seed) {
    ParticleMesh m;
    ptex::PerlinNoise2D perlin(seed);
    for (int j = 0; j <= sy; j++) {
        for (int i = 0; i <= sx; i++) {
            float u = (float)i / sx * 2.0f - 1.0f;
            float v = (float)j / sy * 2.0f - 1.0f;
            // 水滴形: 底部宽, 尖端窄
            float shape = 1.0f - std::max(0.0f, v) * 0.6f;
            float px = u * shape;
            float py = v;
            // 卷曲: 两侧向上翘起
            float pz = u * u * curl + (v > 0.5f ? (v-0.5f)*0.3f : 0);
            pz += perlin.noise(u*4, v*4) * 0.02f;
            MeshVertex vtx = {px, py, pz, (u+1)*0.5f, (v+1)*0.5f};
            float dzdu = 2.0f*u*curl;
            vtx.nx = -dzdu; vtx.ny = 0; vtx.nz = 1;
            float nl = sqrtf(dzdu*dzdu+1); vtx.nx/=nl; vtx.nz/=nl;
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
// 蒲公英种子: 球体 + 辐射毛
// ============================================================================
ParticleMesh generateDandelionMesh(int rays, float rayLen, int seed) {
    ParticleMesh m;
    // 中心球 (低面数)
    int seg = 6;
    for (int j = 0; j <= seg; j++) {
        for (int i = 0; i <= seg; i++) {
            float phi = (float)j/seg * 3.14159f;
            float theta = (float)i/seg * 6.28318f;
            float r = 0.1f;
            MeshVertex v;
            v.x = r*sinf(phi)*cosf(theta); v.y = r*cosf(phi); v.z = r*sinf(phi)*sinf(theta);
            v.u = (float)i/seg; v.v = (float)j/seg;
            v.nx = sinf(phi)*cosf(theta); v.ny = cosf(phi); v.nz = sinf(phi)*sinf(theta);
            m.vertices.push_back(v);
        }
    }
    for (int j = 0; j < seg; j++) {
        for (int i = 0; i < seg; i++) {
            int a=j*(seg+1)+i, b=a+1, c=a+(seg+1), d=c+1;
            pushTri(m.indices, a, c, b);
            pushTri(m.indices, b, c, d);
        }
    }
    // 辐射毛 (细线段)
    uint16_t baseIdx = (uint16_t)m.vertices.size();
    for (int i = 0; i < rays; i++) {
        float theta = (float)i/rays * 6.28318f;
        float phi = ptex::hash01(seed + i*7) * 3.14159f;
        float dx = sinf(phi)*cosf(theta), dy = cosf(phi), dz = sinf(phi)*sinf(theta);
        // 起点(球面)和终点(远端)
        MeshVertex v0 = {dx*0.1f, dy*0.1f, dz*0.1f, 0, 0, dx, dy, dz};
        MeshVertex v1 = {dx*rayLen, dy*rayLen, dz*rayLen, 1, 0, dx, dy, dz};
        m.vertices.push_back(v0);
        m.vertices.push_back(v1);
        pushTri(m.indices, baseIdx + i*2, baseIdx + i*2, baseIdx + i*2 + 1); // 退化三角(线)
    }
    m.textureIndex = 5;
    return m;
}

// ============================================================================
// 纸片模型: 微弯四边形
// ============================================================================
ParticleMesh generatePaperMesh(float bend, int seed) {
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
        uint16_t base = (uint16_t)m.vertices.size();
        MeshVertex v0={x0,y0,z0,0,0,0,0,1}, v1={x1,y1,z1,1,0,0,0,1};
        m.vertices.push_back(v0); m.vertices.push_back(v1);
        // 用退化三角画线
        m.indices.push_back(base); m.indices.push_back(base); m.indices.push_back(base+1);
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
    meshes[0]  = generateLeafMesh(12, 8, 0.3f, 0.5f);
    meshes[1]  = generatePetalMesh(10, 8, 0.4f);
    meshes[2]  = generateDandelionMesh(12, 0.8f);
    meshes[3]  = generatePaperMesh(0.1f);
    meshes[4]  = generateSparkMesh(0.3f);
    meshes[5]  = generateSparkMesh(0.2f); // Firefly
    meshes[6]  = generateSnowflakeMesh(6, 3, 0.5f);
    meshes[7]  = generateRaindropMesh(8);
    meshes[8]  = generateHailMesh(0.4f, 8);
    meshes[9]  = generateQuadMesh(1.0f, 2.0f); // Lightning
    meshes[10] = generateQuadMesh(1.0f, 1.0f); // Fire
    meshes[11] = generateQuadMesh(1.5f, 1.5f); // Steam
    meshes[12] = generateQuadMesh(1.2f, 1.2f); // Smoke
    meshes[13] = generateSparkMesh(0.15f);      // Firework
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
