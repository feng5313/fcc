// ============================================================================
// particle_system_opengl.cpp — 纯GPU粒子系统 OpenGL实现
//
// 技术要点:
//   1. SSBO存储所有粒子数据 (位置/速度/寿命/类型/颜色)
//   2. Compute Shader并行物理: 重力+风场(Perlin)+阻力+碰撞
//   3. 空闲列表管理粒子回收 (atomicAdd)
//   4. 实例化渲染: 1个quad per particle, billboard朝向相机
//   5. 纹理图集采样
// ============================================================================
#include "particle_system.h"
#include "particle_shaders.h"
#include "particle_mesh.h"
#include "log.h"

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>

#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
#include <algorithm>
#include <initializer_list>

// GL 4.3+ 函数指针 (compute shader, SSBO)
// imgui loader只提供基本GL函数, compute shader相关需手动加载
namespace particles {

// 手动加载的GL4.3+函数指针
typedef void (*PFN_DISPATCHCOMPUTE)(GLuint, GLuint, GLuint);
typedef void (*PFN_MEMORYBARRIER)(GLbitfield);
typedef void (*PFN_BINDBUFFERBASE)(GLenum, GLuint, GLuint);
typedef void (*PFN_BINDBUFFERRANGE)(GLenum, GLuint, GLuint, GLintptr, GLsizeiptr);
typedef void (*PFN_DRAWARRAYSINSTANCED)(GLenum, GLint, GLsizei, GLsizei);
typedef void (*PFN_GENVERTEXARRAYS)(GLsizei, GLuint*);
typedef void (*PFN_BINDVERTEXARRAY)(GLuint);
typedef void (*PFN_DELETEVERTEXARRAYS)(GLsizei, const GLuint*);
typedef void (*PFN_GENERATEMIPMAP)(void);
typedef void* (*PFN_MAPBUFFER)(GLenum, GLenum);
typedef GLboolean (*PFN_UNMAPBUFFER)(GLenum);
typedef GLuint (*PFN_GETUNIFORMBLOCKINDEX)(GLuint, const GLchar*);
typedef void (*PFN_UNIFORMBLOCKBINDING)(GLuint, GLuint, GLuint);
typedef void (*PFN_UNIFORM2F)(GLint, GLfloat, GLfloat);
typedef void (*PFN_UNIFORM1F)(GLint, GLfloat);
typedef void (*PFN_UNIFORM1I)(GLint, GLint);
typedef void (*PFN_UNIFORMMATRIX4FV)(GLint, GLsizei, GLboolean, const GLfloat*);
typedef void (*PFN_BLENDFUNC)(GLenum, GLenum);
typedef void (*PFN_UNIFORM4FV)(GLint, GLsizei, const GLfloat*);
typedef void (*PFN_DEPTHMASK)(GLboolean);
typedef void (*PFN_DEPTHFUNC)(GLenum);
typedef GLint (*PFN_GETUNIFORMLOCATION)(GLuint, const GLchar*);

static PFN_DISPATCHCOMPUTE    myDispatchCompute = nullptr;
static PFN_MEMORYBARRIER      myMemoryBarrier = nullptr;
static PFN_BINDBUFFERBASE     myBindBufferBase = nullptr;
static PFN_DRAWARRAYSINSTANCED myDrawArraysInstanced = nullptr;
static PFN_GENVERTEXARRAYS    myGenVertexArrays = nullptr;
static PFN_BINDVERTEXARRAY    myBindVertexArray = nullptr;
static PFN_DELETEVERTEXARRAYS myDeleteVertexArrays = nullptr;
static PFN_GENERATEMIPMAP     myGenerateMipmap = nullptr;
static PFN_MAPBUFFER          myMapBuffer = nullptr;
static PFN_UNMAPBUFFER        myUnmapBuffer = nullptr;
static PFN_GETUNIFORMBLOCKINDEX myGetUniformBlockIndex = nullptr;
static PFN_UNIFORMBLOCKBINDING myUniformBlockBinding = nullptr;
static PFN_UNIFORM2F       myUniform2f = nullptr;
static PFN_UNIFORM1F       myUniform1f = nullptr;
static PFN_UNIFORM1I       myUniform1i = nullptr;
static PFN_UNIFORMMATRIX4FV myUniformMatrix4fv = nullptr;
static PFN_BLENDFUNC       myBlendFunc = nullptr;
static PFN_DEPTHMASK       myDepthMask = nullptr;
static PFN_DEPTHFUNC       myDepthFunc = nullptr;
static PFN_GETUNIFORMLOCATION myGetUniformLocation = nullptr;
static PFN_UNIFORM4FV       myUniform4fv = nullptr;

// 缺失的GL常量
#ifndef GL_COMPUTE_SHADER
#define GL_COMPUTE_SHADER 0x91B9
#endif
#ifndef GL_SHADER_STORAGE_BUFFER
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#endif
#ifndef GL_UNIFORM_BUFFER
#define GL_UNIFORM_BUFFER 0x8A11
#endif
#ifndef GL_SHADER_STORAGE_BARRIER_BIT
#define GL_SHADER_STORAGE_BARRIER_BIT 0x2000
#endif
#ifndef GL_UNIFORM_BARRIER_BIT
#define GL_UNIFORM_BARRIER_BIT 0x0004
#endif
#ifndef GL_DYNAMIC_COPY
#define GL_DYNAMIC_COPY 0x88EA
#endif
#ifndef GL_DYNAMIC_DRAW
#define GL_DYNAMIC_DRAW 0x88E8
#endif
#ifndef GL_READ_ONLY
#define GL_READ_ONLY 0x88B8
#endif
#ifndef GL_TRIANGLE_FAN
#define GL_TRIANGLE_FAN 0x0006
#endif
#ifndef GL_INVALID_INDEX
#define GL_INVALID_INDEX 0xFFFFFFFFu
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_COMPILE_STATUS
#define GL_COMPILE_STATUS 0x8B81
#endif
#ifndef GL_LINK_STATUS
#define GL_LINK_STATUS 0x8B82
#endif
#ifndef GL_TEXTURE_FETCH_BARRIER_BIT
#define GL_TEXTURE_FETCH_BARRIER_BIT 0x0008
#endif
#ifndef GL_TEXTURE_UPDATE_BARRIER_BIT
#define GL_TEXTURE_UPDATE_BARRIER_BIT 0x0100
#endif
#ifndef GL_DYNAMIC_READ
#define GL_DYNAMIC_READ 0x88E9
#endif
#ifndef GL_STATIC_DRAW
#define GL_STATIC_DRAW 0x88E4
#endif
#ifndef GL_TRIANGLES
#define GL_TRIANGLES 0x0004
#endif
#ifndef GL_LEQUAL
#define GL_LEQUAL 0x0103
#endif
#ifndef GL_DEPTH_TEST
#define GL_DEPTH_TEST 0x0B71
#endif

static bool glFuncsLoaded = false;

static void* getGLFunc(const char* name) {
    return (void*)glfwGetProcAddress(name);
}

static bool loadGLFuncs() {
    if (glFuncsLoaded) return true;
    myDispatchCompute = (PFN_DISPATCHCOMPUTE)getGLFunc("glDispatchCompute");
    myMemoryBarrier = (PFN_MEMORYBARRIER)getGLFunc("glMemoryBarrier");
    myBindBufferBase = (PFN_BINDBUFFERBASE)getGLFunc("glBindBufferBase");
    myDrawArraysInstanced = (PFN_DRAWARRAYSINSTANCED)getGLFunc("glDrawArraysInstanced");
    myGenVertexArrays = (PFN_GENVERTEXARRAYS)getGLFunc("glGenVertexArrays");
    myBindVertexArray = (PFN_BINDVERTEXARRAY)getGLFunc("glBindVertexArray");
    myDeleteVertexArrays = (PFN_DELETEVERTEXARRAYS)getGLFunc("glDeleteVertexArrays");
    myGenerateMipmap = (PFN_GENERATEMIPMAP)getGLFunc("glGenerateMipmap");
    myMapBuffer = (PFN_MAPBUFFER)getGLFunc("glMapBuffer");
    myUnmapBuffer = (PFN_UNMAPBUFFER)getGLFunc("glUnmapBuffer");
    myGetUniformBlockIndex = (PFN_GETUNIFORMBLOCKINDEX)getGLFunc("glGetUniformBlockIndex");
    myUniformBlockBinding = (PFN_UNIFORMBLOCKBINDING)getGLFunc("glUniformBlockBinding");
    myUniform2f = (PFN_UNIFORM2F)getGLFunc("glUniform2f");
    myUniform1f = (PFN_UNIFORM1F)getGLFunc("glUniform1f");
    myUniform1i = (PFN_UNIFORM1I)getGLFunc("glUniform1i");
    myUniformMatrix4fv = (PFN_UNIFORMMATRIX4FV)getGLFunc("glUniformMatrix4fv");
    myBlendFunc = (PFN_BLENDFUNC)getGLFunc("glBlendFunc");
    myDepthMask = (PFN_DEPTHMASK)getGLFunc("glDepthMask");
    myDepthFunc = (PFN_DEPTHFUNC)getGLFunc("glDepthFunc");
    myGetUniformLocation = (PFN_GETUNIFORMLOCATION)getGLFunc("glGetUniformLocation");
    myUniform4fv = (PFN_UNIFORM4FV)getGLFunc("glUniform4fv");

    dbgPrint("[particles] GL funcs: dispatch=%d barrier=%d bindBase=%d drawInst=%d vao=%d mapBuf=%d uniBlock=%d uniLoc=%d\n",
             (int)(myDispatchCompute!=nullptr), (int)(myMemoryBarrier!=nullptr),
             (int)(myBindBufferBase!=nullptr), (int)(myDrawArraysInstanced!=nullptr),
             (int)(myGenVertexArrays!=nullptr), (int)(myMapBuffer!=nullptr),
             (int)(myGetUniformBlockIndex!=nullptr), (int)(myGetUniformLocation!=nullptr));

    if (!myDispatchCompute || !myMemoryBarrier || !myBindBufferBase ||
        !myDrawArraysInstanced || !myGenVertexArrays || !myBindVertexArray ||
        !myGetUniformLocation || !myUniform1i || !myUniform1f || !myUniform2f || !myBlendFunc) {
        dbgPrint("[particles] GL 4.3 required functions not available\n");
        return false;
    }
    glFuncsLoaded = true;
    return true;
}

// ============================================================================
// 着色器编译辅助
// ============================================================================
static GLuint compileShader(GLenum type, const char* src) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        dbgPrint("[particles] Shader compile error:\n%s\n", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

static GLuint linkProgram(std::initializer_list<GLuint> shaders) {
    GLuint prog = glCreateProgram();
    for (auto s : shaders) glAttachShader(prog, s);
    glLinkProgram(prog);
    GLint ok = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        dbgPrint("[particles] Program link error:\n%s\n", log);
        glDeleteProgram(prog);
        prog = 0;
    }
    for (auto s : shaders) glDeleteShader(s);
    return prog;
}

// ============================================================================
// GPU资源
// ============================================================================
struct ParticleSystem::GPUResources {
    // 粒子数据 SSBO (binding=0)
    GLuint particleSSBO = 0;
    // 空闲列表 SSBO (binding=1)
    GLuint freeListSSBO = 0;
    // 计数器 SSBO (binding=2): [freeCount, aliveCount, ...]
    GLuint counterSSBO = 0;
    // 发射器数据 SSBO (binding=3)
    GLuint emitterSSBO = 0;

    // Compute shaders
    GLuint physicsProgram = 0;
    GLuint emitProgram = 0;

    // 渲染程序
    GLuint renderProgram = 0;
    // Quad VAO (空VAO, 顶点数据从SSBO生成)
    GLuint dummyVAO = 0;

    int maxParticles = 0;
    bool initialized = false;
};

// ============================================================================
// 粒子系统实现
// ============================================================================

// 每粒子64字节 (4*vec4)
static constexpr int PARTICLE_SIZE = 80; // 5 * vec4 = 80 bytes (v2: 3D aero)

ParticleSystem::~ParticleSystem() {
    shutdown();
}

bool ParticleSystem::init(int maxParticles) {
    if (initialized_) return true;
    if (!loadGLFuncs()) return false;

    maxParticles_ = maxParticles;
    gpu_ = new GPUResources();
    gpu_->maxParticles = maxParticles;

    // ---- 创建粒子SSBO ----
    glGenBuffers(1, &gpu_->particleSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    // 初始化所有粒子为"死亡"状态 (life=0)
    std::vector<uint8_t> zeroData((size_t)maxParticles * PARTICLE_SIZE, 0);
    glBufferData(GL_SHADER_STORAGE_BUFFER, zeroData.size(), zeroData.data(), GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 创建空闲列表SSBO ----
    glGenBuffers(1, &gpu_->freeListSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->freeListSSBO);
    // 初始空闲列表包含所有粒子索引
    // 反序初始化: freeIndices[0]=N-1, ..., freeIndices[N-1]=0
    // emit从栈末尾pop → 第一个分配的是freeIndices[N-1]=0 (索引0)
    // 这样活跃粒子聚集在低索引, 提高遍历效率(test_runner/render)
    std::vector<uint32_t> freeIndices(maxParticles);
    for (int i = 0; i < maxParticles; i++) freeIndices[i] = maxParticles - 1 - i;
    glBufferData(GL_SHADER_STORAGE_BUFFER, maxParticles * sizeof(uint32_t),
                 freeIndices.data(), GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 创建计数器SSBO ----
    glGenBuffers(1, &gpu_->counterSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
    uint32_t counters[4] = {(uint32_t)maxParticles, 0, 0, 0}; // freeCount=maxParticles
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(counters), counters, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 创建发射器SSBO ----
    glGenBuffers(1, &gpu_->emitterSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->emitterSSBO);
    // 预分配最多32个发射器 (每个128字节)
    glBufferData(GL_SHADER_STORAGE_BUFFER, 32 * 128, nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 编译Compute Shaders ----
    GLuint csPhysics = compileShader(GL_COMPUTE_SHADER, kCS_Physics);
    if (!csPhysics) { shutdown(); return false; }
    gpu_->physicsProgram = linkProgram({csPhysics});
    if (!gpu_->physicsProgram) { shutdown(); return false; }

    GLuint csEmit = compileShader(GL_COMPUTE_SHADER, kCS_Emit);
    if (!csEmit) { shutdown(); return false; }
    gpu_->emitProgram = linkProgram({csEmit});
    if (!gpu_->emitProgram) { shutdown(); return false; }

    // ---- 编译渲染着色器 ----
    GLuint vs = compileShader(GL_VERTEX_SHADER, kVS_Particle);
    GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFS_Particle);
    if (!vs || !fs) { shutdown(); return false; }
    gpu_->renderProgram = linkProgram({vs, fs});
    if (!gpu_->renderProgram) { shutdown(); return false; }

    // ---- 创建空VAO ----
    myGenVertexArrays(1, &gpu_->dummyVAO);

    gpu_->initialized = true;
    initialized_ = true;
    stats_.maxParticles = maxParticles;
    return true;
}

void ParticleSystem::shutdown() {
    if (!initialized_) return;
    if (gpu_) {
        if (gpu_->particleSSBO) glDeleteBuffers(1, &gpu_->particleSSBO);
        if (gpu_->freeListSSBO) glDeleteBuffers(1, &gpu_->freeListSSBO);
        if (gpu_->counterSSBO) glDeleteBuffers(1, &gpu_->counterSSBO);
        if (gpu_->emitterSSBO) glDeleteBuffers(1, &gpu_->emitterSSBO);
        if (gpu_->physicsProgram) glDeleteProgram(gpu_->physicsProgram);
        if (gpu_->emitProgram) glDeleteProgram(gpu_->emitProgram);
        if (gpu_->renderProgram) glDeleteProgram(gpu_->renderProgram);
        if (gpu_->dummyVAO) myDeleteVertexArrays(1, &gpu_->dummyVAO);
        delete gpu_;
        gpu_ = nullptr;
    }
    if (envUBO_) { glDeleteBuffers(1, &envUBO_); envUBO_ = 0; }
    if (emitUBO_) { glDeleteBuffers(1, &emitUBO_); emitUBO_ = 0; }
    if (meshVertSSBO_) { glDeleteBuffers(1, &meshVertSSBO_); meshVertSSBO_ = 0; }
    if (meshInfoSSBO_) { glDeleteBuffers(1, &meshInfoSSBO_); meshInfoSSBO_ = 0; }
    if (meshProgram_) { glDeleteProgram(meshProgram_); meshProgram_ = 0; }
    initialized_ = false;
    emitters_.clear();
    emitterFreeList_.clear();
}

void ParticleSystem::ensureUBO() {
    if (!envUBO_) {
        glGenBuffers(1, &envUBO_);
        glBindBuffer(GL_UNIFORM_BUFFER, envUBO_);
        glBufferData(GL_UNIFORM_BUFFER, 512, nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
    }
    if (!emitUBO_) {
        glGenBuffers(1, &emitUBO_);
        glBindBuffer(GL_UNIFORM_BUFFER, emitUBO_);
        glBufferData(GL_UNIFORM_BUFFER, 16, nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
    }
}

void ParticleSystem::setAtlasUVs(const float* uvs, int count) {
    if (count > 256) count = 256;
    memcpy(atlasUVs_, uvs, count * 4 * sizeof(float));
    atlasCount_ = count;
}

void ParticleSystem::setMeshData(const ParticleMesh* meshes, int count) {
    if (!meshes || count <= 0) return;
    // 展平所有mesh顶点到一个大SSBO
    // 每顶点: 2个vec4 = [xyz, u] [v, nx, ny, nz]
    struct GPUMeshVert { float x,y,z,u,v,nx,ny,nz; };
    std::vector<float> flatData;
    int totalVerts = 0;

    for (int i = 0; i < count && i < 16; i++) {
        meshOffsets_[i] = totalVerts;
        // 按索引展开为flat non-indexed顶点 (glDrawArraysInstanced需要)
        const auto& mesh = meshes[i];
        if (!mesh.indices.empty()) {
            meshCounts_[i] = (int)mesh.indices.size();
            for (uint16_t idx : mesh.indices) {
                if (idx < mesh.vertices.size()) {
                    auto& v = mesh.vertices[idx];
                    flatData.push_back(v.x); flatData.push_back(v.y); flatData.push_back(v.z);
                    flatData.push_back(v.u);
                    flatData.push_back(v.v); flatData.push_back(v.nx); flatData.push_back(v.ny);
                    flatData.push_back(v.nz);
                }
            }
        } else {
            // 无索引: 直接按顶点顺序
            meshCounts_[i] = (int)mesh.vertices.size();
            for (auto& v : mesh.vertices) {
                flatData.push_back(v.x); flatData.push_back(v.y); flatData.push_back(v.z);
                flatData.push_back(v.u);
                flatData.push_back(v.v); flatData.push_back(v.nx); flatData.push_back(v.ny);
                flatData.push_back(v.nz);
            }
        }
        totalVerts += meshCounts_[i];
    }
    meshTotalVerts_ = totalVerts;

    // 创建/更新顶点SSBO
    if (!meshVertSSBO_) glGenBuffers(1, &meshVertSSBO_);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, meshVertSSBO_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, flatData.size() * sizeof(float),
                 flatData.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // 创建/更新meshInfo SSBO (16个ivec4)
    if (!meshInfoSSBO_) glGenBuffers(1, &meshInfoSSBO_);
    int info[16*4] = {};
    for (int i = 0; i < 16; i++) {
        info[i*4]   = meshOffsets_[i];
        info[i*4+1] = meshCounts_[i];
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, meshInfoSSBO_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(info), info, GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // 编译mesh渲染着色器 (如果还没编译)
    if (!meshProgram_) {
        GLuint vs = compileShader(GL_VERTEX_SHADER, kVS_ParticleMesh);
        GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFS_ParticleMesh);
        dbgPrint("[particles] mesh shader: vs=%d fs=%d\n", (int)vs, (int)fs);
        if (vs && fs) {
            meshProgram_ = linkProgram({vs, fs});
            dbgPrint("[particles] mesh program: %d\n", (int)meshProgram_);
        }
    }
    // 打印mesh数据统计
    for (int i = 0; i < 16; i++) {
        if (meshCounts_[i] > 0)
            dbgPrint("[particles] mesh[%d]: offset=%d count=%d\n", i, meshOffsets_[i], meshCounts_[i]);
    }
    dbgPrint("[particles] mesh total verts=%d\n", meshTotalVerts_);
}
int ParticleSystem::addEmitter(const EmitterConfig& config) {
    int id;
    if (!emitterFreeList_.empty()) {
        id = emitterFreeList_.back();
        emitterFreeList_.pop_back();
        emitters_[id] = config;
    } else {
        id = (int)emitters_.size();
        emitters_.push_back(config);
    }
    return id;
}

void ParticleSystem::removeEmitter(int id) {
    if (id >= 0 && id < (int)emitters_.size()) {
        emitters_[id].type = ParticleType::Count; // 标记为无效
        emitters_[id].emitRate = 0;
        emitterFreeList_.push_back(id);
    }
}

void ParticleSystem::clearEmitters() {
    emitters_.clear();
    emitterFreeList_.clear();
}

void ParticleSystem::killAllParticles() {
    if (!gpu_) return;
    // 重建空闲列表: 所有粒子都可用
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->freeListSSBO);
    // 反序初始化: 与init()一致, 第一个分配的是索引0
    std::vector<uint32_t> freeIndices(maxParticles_);
    for (int i = 0; i < maxParticles_; i++) freeIndices[i] = maxParticles_ - 1 - i;
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                    maxParticles_ * sizeof(uint32_t), freeIndices.data());

    // 重置计数器: freeCount=maxParticles, aliveCount=0
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
    uint32_t counters[4] = {(uint32_t)maxParticles_, 0, 0, 0};
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(counters), counters);

    // 清零粒子数据 (life=0 → 死亡状态)
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    std::vector<uint8_t> zeroData((size_t)maxParticles_ * 80, 0);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, zeroData.size(), zeroData.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    stats_.activeParticles = 0;
    stats_.emitAccumulator = 0;
}

void ParticleSystem::uploadEmitterData() {
    if (!gpu_ || emitters_.empty()) return;

    // 构建发射器GPU数据 (每个发射器8*vec4=128字节)
    // 结构: posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone
    struct EmitterGPUData {
        float posShape[4];     // xyz=center, w=shape
        float sizeDir[4];      // xyz=size, w=0
        float velParams[4];    // unused
        float typeParams[4];   // x=type, y=texIdx, z=hue, w=lightness
        float lifeParams[4];   // x=lifeBase, y=lifeVar, z=sizeBase, w=sizeVar
        float emitParams[4];   // x=emitThisFrame, y=speedBase, z=speedVar, w=unused
        float extraParams[4];  // x=rotSpeed, y=windFactor, z,w=pad
        float dirCone[4];      // xyz=dir, w=coneAngleRad
    };

    std::vector<EmitterGPUData> gpuEmitters;
    float totalEmit = 0;
    // 初始填充检测: 活跃粒子数低于总目标的80%时, 新粒子使用随机初始寿命
    // 这样第一批粒子在不同时间死亡 → 连续流动效果, 而非集中涌现后集中消亡
    uint32_t totalAliveLimit = 0;
    for (auto& em : emitters_)
        if (em.type < ParticleType::Count) totalAliveLimit += (uint32_t)em.maxParticles;
    bool initialFill = (uint32_t)stats_.activeParticles < (totalAliveLimit * 8 / 10);

    for (auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;

        TypeParams tp = getDefaultParams(em.type);

        // 覆盖参数
        if (em.gravityOverride >= 0) tp.gravity = em.gravityOverride;
        if (em.windFactorOverride >= 0) tp.windFactor = em.windFactorOverride;
        if (em.sizeOverride >= 0) tp.sizeBase = em.sizeOverride;
        if (em.lifeOverride >= 0) tp.lifeBase = em.lifeOverride;

        EmitterGPUData g = {};
        g.posShape[0] = em.posX; g.posShape[1] = em.posY; g.posShape[2] = em.posZ;
        g.posShape[3] = (float)em.shape;
        g.sizeDir[0] = em.sizeX; g.sizeDir[1] = em.sizeY; g.sizeDir[2] = em.sizeZ;
        g.typeParams[0] = (float)em.type;
        // textureIndex: emitter中存储的是相对变体索引(0=第一种, 1=第二种...)
        // tp.textureIndex是该类型的atlas基地址(如TEX_PETAL_BASE=10)
        // 绝对槽位 = 基地址 + 相对索引
        g.typeParams[1] = (float)(em.textureIndex >= 0 ? tp.textureIndex + em.textureIndex : tp.textureIndex);
        // 每种类型的默认颜色 (hue/lightness)
        float defHue = 90.0f, defLit = 0.5f;
        switch (em.type) {
            case ParticleType::Leaf:      defHue=90.0f;  defLit=0.45f; break;
            case ParticleType::Petal:     defHue=340.0f; defLit=0.70f; break;
            case ParticleType::Dandelion: defHue=60.0f;  defLit=0.90f; break;
            case ParticleType::Paper:     defHue=40.0f;  defLit=0.80f; break;
            case ParticleType::Spark:     defHue=30.0f;  defLit=0.60f; break;
            case ParticleType::Firefly:   defHue=60.0f;  defLit=0.80f; break;
            case ParticleType::Snow:      defHue=0.0f;   defLit=0.95f; break;
            case ParticleType::Rain:      defHue=210.0f; defLit=0.70f; break;
            case ParticleType::Hail:      defHue=200.0f; defLit=0.80f; break;
            case ParticleType::Lightning: defHue=240.0f; defLit=0.90f; break;
            case ParticleType::Fire:      defHue=25.0f;  defLit=0.60f; break;
            case ParticleType::Steam:     defHue=0.0f;   defLit=0.90f; break;
            case ParticleType::Smoke:     defHue=0.0f;   defLit=0.30f; break;
            case ParticleType::Firework:  defHue=0.0f;   defLit=0.65f; break;
            default: break;
        }
        g.typeParams[2] = em.colorHue >= 0 ? em.colorHue : defHue;
        // 饱和度编码到hue的小数部分: typeColor.z = hue(int) + saturation(0-0.99)
        if (em.colorSaturation >= 0 && g.typeParams[2] >= 0)
            g.typeParams[2] = floor(g.typeParams[2]) + std::min(em.colorSaturation, 0.99f);
        g.typeParams[3] = em.colorLightness >= 0 ? em.colorLightness : defLit;

        g.lifeParams[0] = tp.lifeBase;
        g.lifeParams[1] = tp.lifeVariance;
        g.lifeParams[2] = tp.sizeBase;
        g.lifeParams[3] = tp.sizeVariance;

        // 本帧发射数量 = emitRate * dt + 小数累积 (防止低发射率丢帧)
        em.emitAccumulator += em.emitRate * env_.deltaTime;
        int emitThisFrame = (int)em.emitAccumulator;
        em.emitAccumulator -= (float)emitThisFrame;
        // 防御: clamp到非负, 防止uint(negative)在GPU端wrap成超大值
        if (emitThisFrame < 0) { emitThisFrame = 0; em.emitAccumulator = 0.0f; }
        g.emitParams[0] = (float)emitThisFrame;
        g.emitParams[1] = tp.speedBase;
        g.emitParams[2] = tp.speedVariance;
        g.emitParams[3] = initialFill ? 1.0f : 0.0f; // 初始填充标志: 寿命随机化

        g.extraParams[0] = tp.rotationSpeed;
        g.extraParams[1] = tp.windFactor;
        g.extraParams[2] = (em.textureIndex >= 0) ? 1.0f : 0.0f; // 锁定纹理变体标志

        // 方向归一化
        float dlen = sqrtf(em.dirX*em.dirX + em.dirY*em.dirY + em.dirZ*em.dirZ);
        if (dlen > 0.001f) {
            g.dirCone[0] = em.dirX / dlen;
            g.dirCone[1] = em.dirY / dlen;
            g.dirCone[2] = em.dirZ / dlen;
        } else {
            // 方向为零时: 球形扩散 (如烟花爆炸)
            // 使用(0,1,0)+大coneAngle让粒子向所有方向发射
            g.dirCone[0] = 0.0f;
            g.dirCone[1] = 1.0f;
            g.dirCone[2] = 0.0f;
        }
        // coneAngle始终上传 (不再仅限Cone shape)
        // shape控制发射位置分布, coneAngle控制速度方向扩散 — 两者独立
        g.dirCone[3] = em.coneAngle * 3.14159265f / 180.0f;

        gpuEmitters.push_back(g);
        totalEmit += emitThisFrame;
    }

    stats_.emitAccumulator = (int)totalEmit;

    // 诊断: 前20帧详细打印 + 每120帧概要
    static int s_uploadDiagFrame = 0;
    static double s_lastDiagTime = 0;
    s_uploadDiagFrame++;
    bool verboseDiag = (s_uploadDiagFrame <= 20);
    // 每秒打印一次(使用环境时间)
    if (env_.time - s_lastDiagTime > 1.0) {
        s_lastDiagTime = env_.time;
        verboseDiag = true;
    }
    if (verboseDiag) {
        int validCount = 0;
        float firstEmitRate = 0, firstAccum = 0;
        int firstType = -1;
        float firstMaxP = 0;
        for (auto& em : emitters_) {
            if (em.type < ParticleType::Count) {
                validCount++;
                if (firstType < 0) { firstEmitRate = em.emitRate; firstAccum = em.emitAccumulator; firstType = (int)em.type; firstMaxP = (float)em.maxParticles; }
            }
        }
        dbgPrint("[emit_diag] frame=%d t=%.1f emitters=%d/%d gpu=%d totalEmit=%d active=%d dt=%.4f first(type=%d rate=%.1f accum=%.3f maxP=%.0f)\n",
                 s_uploadDiagFrame, env_.time, validCount, (int)emitters_.size(), (int)gpuEmitters.size(),
                 (int)totalEmit, stats_.activeParticles, env_.deltaTime,
                 firstType, firstEmitRate, firstAccum, firstMaxP);
    }

    // 上传发射器数据 (上限32个, 与预分配缓冲匹配)
    int emitCount = (int)gpuEmitters.size();
    if (emitCount > 32) emitCount = 32;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->emitterSSBO);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                    emitCount * sizeof(EmitterGPUData),
                    gpuEmitters.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void ParticleSystem::update(float dt) {
    if (!initialized_ || !gpu_) return;

    env_.deltaTime = dt;
    env_.time += dt;

    ensureUBO();
    uploadEmitterData();

    // ---- Pass 1: 物理步进 ----
    glUseProgram(gpu_->physicsProgram);

    // 环境参数布局 (std140, 8*vec4 + 16*vec4 = 384 bytes)
    struct EnvUBO {
        float windBase[4];
        float windParams[4];
        float ground[4];
        float boundsMin[4];
        float boundsMax[4];
        float frameParams[4];
        float collision[4];
        float collision2[4];
        float typePhysics[16*4]; // per type: x=gravity, y=drag, z=windFactor, w=turbFactor
        float typeMass[16];      // per type mass (0=special floating), maps to vec4[4] in GLSL
        float typeBuoyancy[16];  // per type buoyancy (px/s², 正=上升), maps to vec4[4] in GLSL
    } envUBO;

    envUBO.windBase[0] = env_.windBaseX;
    envUBO.windBase[1] = env_.windBaseY;
    envUBO.windBase[2] = env_.windBaseZ;
    envUBO.windBase[3] = env_.windTurbulence;
    envUBO.windParams[0] = env_.windScale;
    envUBO.windParams[1] = env_.windTimeScale;
    envUBO.windParams[2] = env_.time;
    envUBO.windParams[3] = env_.worldScale;
    envUBO.ground[0] = env_.groundY;
    envUBO.ground[1] = env_.groundBounce;
    envUBO.ground[2] = envUBO.ground[3] = 0;
    envUBO.boundsMin[0] = env_.boundMinX;
    envUBO.boundsMin[1] = env_.boundMinY;
    envUBO.boundsMin[2] = env_.boundMinZ;
    envUBO.boundsMin[3] = 0;
    envUBO.boundsMax[0] = env_.boundMaxX;
    envUBO.boundsMax[1] = env_.boundMaxY;
    envUBO.boundsMax[2] = env_.boundMaxZ;
    envUBO.boundsMax[3] = 0;
    // CS处理范围: 处理全部粒子
    // 旧方案使用csRange优化(只处理活跃范围), 但当粒子死亡回收到高索引时,
    // freeList[slot]=idx 受 slot<csRange 保护导致索引丢失 → 第二批粒子无法发射
    // compute shader对死亡粒子(life<=0)立即return, 开销极小, 直接处理全部更安全
    int totalEmit = stats_.emitAccumulator;
    int csRange = maxParticles_;

    envUBO.frameParams[0] = dt;
    envUBO.frameParams[1] = (float)csRange; // CS只处理[0, csRange)范围的粒子
    envUBO.frameParams[2] = env_.viewDeltaX; // 视图偏移增量X (图片拖动)
    envUBO.frameParams[3] = env_.viewDeltaY; // 视图偏移增量Y
    envUBO.collision[0] = 0.25f; // 多尺度Sobel梯度阈值 (v5: 多尺度+alpha, 需更高阈值)
    envUBO.collision[1] = 0.3f;  // bounce factor
    envUBO.collision[2] = 0.7f;  // friction
    envUBO.collision[3] = (float)screenW_;
    envUBO.collision2[0] = (float)screenH_;
    envUBO.collision2[1] = (float)winX_;
    envUBO.collision2[2] = (float)winY_;
    envUBO.collision2[3] = enablePixelCollision_ ? 1.0f : 0.0f;

    // 每类型物理参数 (gravity统一980px/s², drag产生质量差异化终端速度)
    // 公式: v_t = sqrt(gravity / (drag * massInv))
    //   = sqrt(980 * mass / drag)
    // buoyancy在typeBuoyancyDefaults中单独定义
    static const float typePhys[14][4] = {
        // g=980统一, drag调整使终端速度合理
        // v_t=sqrt(980*mass/drag) for normal mass, v_t=sqrt(980/(drag*massInv)) for mass=0
        //   Leaf: sqrt(980*2/0.077)=159, Petal: sqrt(980*1.5/0.229)=80
        //   Dandelion(massInv=15): sqrt(980/(0.073*15))=30, Paper: sqrt(980*3/0.048)=248
        //   Spark: sqrt(980*1.25/0.005)=495, Firefly(massInv=15): sqrt(980/(0.041*15))=40
        //   Snow: sqrt(980*2/0.306)=80, Rain: sqrt(980*10/0.015)=808
        //   Hail: sqrt(980*15/0.007)=1458, Firework: sqrt(980*1/0.006)=404
        {980.0f,  0.077f, 2.5f, 1.5f},  // Leaf: v_t≈160
        {980.0f,  0.229f, 3.5f, 2.5f},  // Petal: v_t≈80
        {980.0f,  0.073f, 5.0f, 3.0f},  // Dandelion: v_t≈30 (massInv=15)
        {980.0f,  0.048f, 2.0f, 1.0f},  // Paper: v_t≈248
        {980.0f,  0.005f, 0.5f, 0.5f},  // Spark: v_t≈495
        {980.0f,  0.041f, 0.3f, 2.0f},  // Firefly: v_t≈40 (massInv=15)
        {980.0f,  0.306f, 1.5f, 1.2f},  // Snow: v_t≈80
        {980.0f,  0.015f, 0.5f, 0.1f},  // Rain: v_t≈808
        {980.0f,  0.007f, 0.3f, 0.3f},  // Hail: v_t≈1458
        {0.0f,    0.0f,   0.0f, 0.0f},  // Lightning: 不受物理
        {980.0f,  0.050f, 1.0f, 2.5f},  // Fire: buoyancy净↑
        {980.0f,  0.022f, 1.5f, 2.0f},  // Steam: buoyancy净↑
        {980.0f,  0.030f, 2.0f, 1.5f},  // Smoke: buoyancy净↑
        {980.0f,  0.006f, 0.5f, 0.5f},  // Firework: v_t≈404
    };
    // 检查emitter的override参数, 覆盖默认物理参数
    bool hasOverride[16] = {};
    float overridePhys[16][4] = {};
    for (auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;
        int ti = (int)em.type;
        if (ti < 0 || ti >= 16) continue;
        // 第一次遇到该类型: 复制默认值
        if (!hasOverride[ti]) {
            if (ti < 14) {
                overridePhys[ti][0] = typePhys[ti][0];
                overridePhys[ti][1] = typePhys[ti][1];
                overridePhys[ti][2] = typePhys[ti][2];
                overridePhys[ti][3] = typePhys[ti][3];
            }
            hasOverride[ti] = true;
        }
        // 应用override
        if (em.gravityOverride >= 0) {
            overridePhys[ti][0] = em.gravityOverride * 100.0f; // UI使用0-25, 放大到像素空间
        }
        if (em.windFactorOverride >= 0) {
            overridePhys[ti][2] = em.windFactorOverride;
        }
    }
    // 填充到UBO
    for (int i = 0; i < 16; i++) {
        if (i < 14 && hasOverride[i]) {
            envUBO.typePhysics[i*4+0] = overridePhys[i][0];
            envUBO.typePhysics[i*4+1] = overridePhys[i][1];
            envUBO.typePhysics[i*4+2] = overridePhys[i][2];
            envUBO.typePhysics[i*4+3] = overridePhys[i][3];
        } else if (i < 14) {
            envUBO.typePhysics[i*4+0] = typePhys[i][0];
            envUBO.typePhysics[i*4+1] = typePhys[i][1];
            envUBO.typePhysics[i*4+2] = typePhys[i][2];
            envUBO.typePhysics[i*4+3] = typePhys[i][3];
        } else {
            envUBO.typePhysics[i*4+0] = 0;
            envUBO.typePhysics[i*4+1] = 0;
            envUBO.typePhysics[i*4+2] = 0;
            envUBO.typePhysics[i*4+3] = 0;
        }
    }

    // 每类型惯性质量默认值 (0=特殊: 无重力, 最大漂浮感)
    // 从旧shader硬编码的typeMassInv倒数转换: mass = 1/massInv
    static const float typeMassDefaults[14] = {
        2.0f,   // Leaf (massInv=0.5)
        1.5f,   // Petal (massInv=0.667)
        0.0f,   // Dandelion (特殊: 无重力漂浮)
        3.0f,   // Paper (massInv=0.333)
        1.25f,  // Spark (massInv=0.8)
        0.0f,   // Firefly (特殊: 无重力漂浮)
        2.0f,   // Snow (massInv=0.5)
        10.0f,  // Rain (massInv=0.1)
        15.0f,  // Hail (massInv=0.067)
        1.0f,   // Lightning (massInv=1.0)
        0.4f,   // Fire (massInv=2.5)
        0.4f,   // Steam (massInv=2.5)
        0.4f,   // Smoke (massInv=2.5)
        1.0f,   // Firework (massInv=1.0)
    };
    // 收集emitter的mass override (按类型)
    float overrideMass[16] = {};
    bool hasMassOverride[16] = {};
    for (auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;
        int ti = (int)em.type;
        if (ti < 0 || ti >= 16) continue;
        if (em.massOverride >= 0.0f) {
            overrideMass[ti] = em.massOverride;
            hasMassOverride[ti] = true;
        }
    }
    for (int i = 0; i < 16; i++) {
        if (i < 14 && hasMassOverride[i]) {
            envUBO.typeMass[i] = overrideMass[i];
        } else if (i < 14) {
            envUBO.typeMass[i] = typeMassDefaults[i];
        } else {
            envUBO.typeMass[i] = 1.0f;
        }
    }

    // 每类型浮力 (px/s², 正=上升): buoyancy > gravity(980) 时净力向上
    static const float typeBuoyancyDefaults[14] = {
        0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
        1200.0f, // Fire (净↑220)
        1100.0f, // Steam (净↑120)
        1050.0f, // Smoke (净↑70)
        0.0f,    // Firework
    };
    for (int i = 0; i < 16; i++) {
        envUBO.typeBuoyancy[i] = (i < 14) ? typeBuoyancyDefaults[i] : 0.0f;
    }

    // 更新预创建UBO (避免每帧alloc/free)
    glBindBuffer(GL_UNIFORM_BUFFER, envUBO_);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(envUBO), &envUBO);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);

    GLuint envBlockIdx = myGetUniformBlockIndex(gpu_->physicsProgram, "Env");
    if (envBlockIdx != GL_INVALID_INDEX) {
        myUniformBlockBinding(gpu_->physicsProgram, envBlockIdx, 0);
        myBindBufferBase(GL_UNIFORM_BUFFER, 0, envUBO_);

        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gpu_->freeListSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gpu_->counterSSBO);

        if (collisionTexture_ && enablePixelCollision_) {
            glActiveTexture(GL_TEXTURE0 + 4);
            glBindTexture(GL_TEXTURE_2D, collisionTexture_);
            GLint colLoc = myGetUniformLocation(gpu_->physicsProgram, "uCollisionTex");
            if (colLoc >= 0) myUniform1i(colLoc, 4);
        }

        int numGroups = (csRange + 63) / 64;
        myDispatchCompute(numGroups, 1, 1);
        myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
    }

    // ---- Pass 2: 粒子发射 ----
    if (totalEmit > 0) {
        glUseProgram(gpu_->emitProgram);

        GLuint emitBlockIdx = myGetUniformBlockIndex(gpu_->emitProgram, "EmitUniform");
        static int s_emitDiagCount = 0;
        s_emitDiagCount++;
        if (s_emitDiagCount <= 5) {
            dbgPrint("[emit_pass] totalEmit=%d emitBlockIdx=%u INVALID=%u\n",
                     (int)totalEmit, emitBlockIdx, GL_INVALID_INDEX);
        }
        if (emitBlockIdx != GL_INVALID_INDEX) {
            struct EmitUBO {
                uint32_t emitterCount, maxParticles, aliveLimit, pad1;
            } emitUBO;
            emitUBO.emitterCount = 0;
            for (auto& em : emitters_)
                if (em.type < ParticleType::Count) emitUBO.emitterCount++;
            emitUBO.maxParticles = (uint32_t)maxParticles_;
            // aliveLimit: 所有发射器maxParticles的总和(限制活跃粒子总数)
            // 每个发射器的maxParticles表示"该发射器期望的粒子数"，多发射器场景总限制=各发射器之和
            uint32_t aliveLimit = 0;
            for (auto& em : emitters_)
                if (em.type < ParticleType::Count)
                    aliveLimit += (uint32_t)em.maxParticles;
            emitUBO.aliveLimit = aliveLimit;
            emitUBO.pad1 = 0;

            glBindBuffer(GL_UNIFORM_BUFFER, emitUBO_);
            glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(emitUBO), &emitUBO);
            glBindBuffer(GL_UNIFORM_BUFFER, 0);

            myUniformBlockBinding(gpu_->emitProgram, emitBlockIdx, 0);
            myBindBufferBase(GL_UNIFORM_BUFFER, 0, emitUBO_);

            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gpu_->freeListSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gpu_->counterSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);

            int emitGroups = (totalEmit + 63) / 64;
            myDispatchCompute(emitGroups, 1, 1);
            myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        }
    }

    // 读取活跃粒子计数 (每帧读取: counter SSBO仅16字节, myMemoryBarrier已确保数据可见)
    // 关键用途: render()中用此值限制myDrawArraysInstanced的实例数
    // 旧方案每60帧才读 → render()用maxParticles_=20000做实例数 → 1粒子时VS调用开销160000次
    {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
        uint32_t* cntPtr = (uint32_t*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
        if (cntPtr) {
            int fc = (int)cntPtr[0];
            stats_.activeParticles = (fc >= 0 && fc <= maxParticles_) ? (maxParticles_ - fc) : 0;
            static int s_cntDiagCount = 0;
            s_cntDiagCount++;
            if (s_cntDiagCount <= 10) {
                dbgPrint("[counter_readback] freeCount=%d active=%d maxP=%d\n",
                         fc, stats_.activeParticles, maxParticles_);
            }
            myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
        } else {
            static int s_mapFailCount = 0;
            s_mapFailCount++;
            if (s_mapFailCount <= 5)
                dbgPrint("[counter_readback] mapBuffer FAILED!\n");
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    // render()使用的实例数: 必须覆盖整个SSBO范围
    // 活跃粒子因LIFO空闲列表回收机制散布在 [0, maxParticles_) 任意索引，
    // 不能假设它们集中在低索引区间。使用 activeParticles+N 做上界会导致
    // 高索引存活粒子被截断→帧间activeCount波动时边界粒子反复出现/消失=闪烁
    // VS对死亡粒子(life<=0)做early-return，仅读取2个float即跳过，开销极小
    renderInstanceCount_ = maxParticles_;

    glUseProgram(0);
}

void ParticleSystem::render(uint32_t textureAtlas) {
    if (!initialized_ || !gpu_) return;

    // 确保compute shader写入对vertex shader可见
    myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

    // 设置渲染状态
    glViewport(0, 0, screenW_, screenH_);
    glEnable(GL_BLEND);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE); // 确保双面渲染

    GLint loc;
    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textureAtlas);

    // ===== Pass 1: 3D Mesh渲染 (有mesh数据的类型) =====
    // 严格模式: Leaf/Petal/Dandelion/Paper 必须走mesh路径, 不允许billboard fallback
    if (!meshProgram_ || !meshVertSSBO_ || meshTotalVerts_ <= 0) {
        // mesh渲染管线未就绪 — 这是严重错误!
        static int s_meshErrReported = 0;
        if (s_meshErrReported < 3) {
            s_meshErrReported++;
            dbgPrint("[particle_render] !!! MESH PIPELINE BROKEN: prog=%d ssbo=%d verts=%d — Leaf/Petal/Paper will be INVISIBLE!\n",
                     (int)meshProgram_, (int)meshVertSSBO_, meshTotalVerts_);
        }
        // 不回退到billboard — 让问题暴露
    } else {
    glUseProgram(meshProgram_);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, meshVertSSBO_);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, meshInfoSSBO_);

        loc = myGetUniformLocation(meshProgram_, "uScreenSize");
        myUniform2f(loc, (float)screenW_, (float)screenH_);
        loc = myGetUniformLocation(meshProgram_, "uTextureAtlas");
        myUniform1i(loc, 0);
        loc = myGetUniformLocation(meshProgram_, "uAtlasCount");
        myUniform1i(loc, atlasCount_ > 0 ? atlasCount_ : 1);
        loc = myGetUniformLocation(meshProgram_, "uAtlasUVs[0]");
        if (loc >= 0 && atlasCount_ > 0)
            myUniform4fv(loc, atlasCount_, atlasUVs_);
        loc = myGetUniformLocation(meshProgram_, "uTime");
        if (loc >= 0) myUniform1f(loc, env_.time);

        myBindVertexArray(gpu_->dummyVAO);
        for (int t = 0; t < 16; t++) {
            if (meshCounts_[t] <= 0) continue;
            loc = myGetUniformLocation(meshProgram_, "uCurrentType");
            myUniform1i(loc, t);
            myDrawArraysInstanced(GL_TRIANGLES, 0, meshCounts_[t], renderInstanceCount_);
        }
        myBindVertexArray(0);
    }

    // ===== Pass 2: Billboard渲染 (无mesh的类型) =====
    // 分两遍: 1)非发光类型(normal alpha blend) 2)发光类型(additive blend)
    glUseProgram(gpu_->renderProgram);
    loc = myGetUniformLocation(gpu_->renderProgram, "uScreenSize");
    myUniform2f(loc, (float)screenW_, (float)screenH_);
    loc = myGetUniformLocation(gpu_->renderProgram, "uTextureAtlas");
    myUniform1i(loc, 0);
    loc = myGetUniformLocation(gpu_->renderProgram, "uAtlasCount");
    myUniform1i(loc, atlasCount_ > 0 ? atlasCount_ : 1);
    loc = myGetUniformLocation(gpu_->renderProgram, "uAtlasUVs[0]");
    if (loc >= 0 && atlasCount_ > 0)
        myUniform4fv(loc, atlasCount_, atlasUVs_);
    loc = myGetUniformLocation(gpu_->renderProgram, "uSkipMeshTypes");
    myUniform1i(loc, meshTotalVerts_ > 0 ? 1 : 0);
    loc = myGetUniformLocation(gpu_->renderProgram, "uTime");
    if (loc >= 0) myUniform1f(loc, env_.time);

    // Pass 2a: 非发光类型 (Steam=11, Smoke=12 使用normal alpha blend)
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    myBindVertexArray(gpu_->dummyVAO);
    myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, renderInstanceCount_);
    myBindVertexArray(0);

    // Pass 2b: 发光类型 — additive blending叠加
    // 使用uniform控制只渲染发光类型
    loc = myGetUniformLocation(gpu_->renderProgram, "uSkipMeshTypes");
    myUniform1i(loc, 2); // 2=只渲染发光billboard类型
    myBlendFunc(GL_SRC_ALPHA, GL_ONE); // additive
    myBindVertexArray(gpu_->dummyVAO);
    myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, renderInstanceCount_);
    myBindVertexArray(0);

    // 轻量诊断: 每120帧输出一次渲染状态
    static int s_renderDiagCounter = 0;
    s_renderDiagCounter++;
    if (s_renderDiagCounter % 120 == 0) {
        GLenum err = glGetError();
        dbgPrint("[particle_render] tex=%d screen=%dx%d maxP=%d atlasCount=%d glErr=0x%x\n",
                 textureAtlas, screenW_, screenH_, maxParticles_, atlasCount_, err);
    }

    glDisable(GL_BLEND);
    glUseProgram(0);
}

// ============================================================================
// 测试接口: 注入单粒子 + 仅渲染
// ============================================================================
void ParticleSystem::injectSingleParticle(int type, int texIdx, float hue,
                                          float lightness, float size, float posZ) {
    if (!gpu_ || !initialized_) return;
    // Particle布局: 5×vec4 = 20 floats = 80 bytes
    //   posSize    xyz=3D pos, w=size
    //   velLife    xyz=3D vel, w=life
    //   rotation   x=roll, y=pitch, z=initLife, w=rollVel
    //   angVel     x=pitchVel, y=seed, z=flatness, w=yawVel
    //   typeColor  x=type, y=texIdx, z=hue, w=lightness
    float particle[20] = {};
    particle[0] = 0.0f;       // pos.x = 屏幕中心
    particle[1] = 0.0f;       // pos.y = 屏幕中心
    particle[2] = posZ;       // pos.z
    particle[3] = size;       // size
    particle[4] = 0;          // vel.x
    particle[5] = 0;          // vel.y
    particle[6] = 0;          // vel.z
    particle[7] = 100.0f;     // life = 100 (长寿命)
    particle[8] = 0.0f;       // roll = 0 (正面朝向)
    particle[9] = 0.0f;       // pitch = 0 (正面朝向)
    particle[10] = 100.0f;    // initLife
    particle[11] = 0.0f;      // rollVel = 0
    // shapeParam per type: 对叶子/花瓣=aspect ratio, 其他=flatness
    float shapeParam = 0.0f;
    switch (type) {
        case 0: { // Leaf: 根据texIdx查aspect ratio
            float la[10]={0.25f,0.95f,0.72f,0.20f,1.10f,1.28f,0.95f,0.77f,0.50f,0.55f};
            int vi = texIdx; // 0-9 对应10种叶子
            shapeParam = (vi >= 0 && vi < 10) ? la[vi] : 0.55f;
            break;
        }
        case 1: { // Petal
            float pa[12]={0.45f,0.7f,0.6f,0.9f,0.5f,0.55f,0.35f,0.8f,0.5f,0.7f,0.65f,0.5f};
            int vi = texIdx - 10;
            shapeParam = (vi >= 0 && vi < 12) ? pa[vi] : 0.6f;
            break;
        }
        case 2: shapeParam = 0.3f; break;  // Dandelion
        case 3: shapeParam = 1.0f; break;  // Paper
        case 4: shapeParam = 0.0f; break;  // Spark
        case 5: shapeParam = 0.0f; break;  // Firefly
        case 6: shapeParam = 0.9f; break;  // Snow
        case 7: shapeParam = 0.0f; break;  // Rain
        case 8: shapeParam = 0.2f; break;  // Hail
        case 9: shapeParam = 0.0f; break;  // Lightning
        case 10: shapeParam = 0.5f; break; // Fire
        case 11: shapeParam = 0.6f; break; // Steam
        case 12: shapeParam = 0.7f; break; // Smoke
        case 13: shapeParam = 0.0f; break; // Firework
    }
    particle[12] = 0.0f;      // pitchVel = 0
    particle[13] = 42.0f;     // seed
    particle[14] = shapeParam; // shapeParam (aspect/flatness)
    particle[15] = 0.0f;      // yawVel
    particle[16] = (float)type;
    particle[17] = (float)texIdx;
    particle[18] = hue;
    particle[19] = lightness;

    // 写入粒子0, 其余粒子保持life=0(死亡)
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    // 先清零整个buffer (确保只有1个活跃粒子)
    std::vector<uint8_t> zeroData((size_t)maxParticles_ * 80, 0);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, zeroData.size(), zeroData.data());
    // 写入粒子0
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 80, particle);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void ParticleSystem::renderOnly(uint32_t textureAtlas) {
    if (!gpu_ || !initialized_) return;

    GLint loc;
    glViewport(0, 0, screenW_, screenH_);
    glEnable(GL_BLEND);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_CULL_FACE);
    // 启用深度测试: mesh pass需要写入z-buffer用于3D验证
    glEnable(GL_DEPTH_TEST);
    if (myDepthFunc) myDepthFunc(GL_LEQUAL);
    if (myDepthMask) myDepthMask(GL_TRUE);

    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textureAtlas);

    // ===== Pass 1: 3D Mesh渲染 =====
    if (!meshProgram_ || !meshVertSSBO_ || meshTotalVerts_ <= 0) {
        dbgPrint("[particle_render] !!! renderOnly: MESH PIPELINE BROKEN!\n");
    } else {
        glUseProgram(meshProgram_);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, meshVertSSBO_);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, meshInfoSSBO_);
        loc = myGetUniformLocation(meshProgram_, "uScreenSize");
        myUniform2f(loc, (float)screenW_, (float)screenH_);
        loc = myGetUniformLocation(meshProgram_, "uTextureAtlas");
        myUniform1i(loc, 0);
        loc = myGetUniformLocation(meshProgram_, "uAtlasCount");
        myUniform1i(loc, atlasCount_ > 0 ? atlasCount_ : 1);
        loc = myGetUniformLocation(meshProgram_, "uAtlasUVs[0]");
        if (loc >= 0 && atlasCount_ > 0)
            myUniform4fv(loc, atlasCount_, atlasUVs_);
        loc = myGetUniformLocation(meshProgram_, "uTime");
        if (loc >= 0) myUniform1f(loc, env_.time);
        myBindVertexArray(gpu_->dummyVAO);
        for (int t = 0; t < 16; t++) {
            if (meshCounts_[t] <= 0) continue;
            loc = myGetUniformLocation(meshProgram_, "uCurrentType");
            myUniform1i(loc, t);
            myDrawArraysInstanced(GL_TRIANGLES, 0, meshCounts_[t], renderInstanceCount_);
        }
        myBindVertexArray(0);
    }

    // ===== Pass 2: Billboard渲染 (禁用深度写入, 仅深度测试) =====
    if (myDepthMask) myDepthMask(GL_FALSE); // billboard不写深度, 只测试
    glUseProgram(gpu_->renderProgram);
    loc = myGetUniformLocation(gpu_->renderProgram, "uScreenSize");
    myUniform2f(loc, (float)screenW_, (float)screenH_);
    loc = myGetUniformLocation(gpu_->renderProgram, "uTextureAtlas");
    myUniform1i(loc, 0);
    loc = myGetUniformLocation(gpu_->renderProgram, "uAtlasCount");
    myUniform1i(loc, atlasCount_ > 0 ? atlasCount_ : 1);
    loc = myGetUniformLocation(gpu_->renderProgram, "uAtlasUVs[0]");
    if (loc >= 0 && atlasCount_ > 0)
        myUniform4fv(loc, atlasCount_, atlasUVs_);
    loc = myGetUniformLocation(gpu_->renderProgram, "uTime");
    if (loc >= 0) myUniform1f(loc, env_.time);

    // Pass 2a: 非发光类型 (normal alpha blend)
    loc = myGetUniformLocation(gpu_->renderProgram, "uSkipMeshTypes");
    myUniform1i(loc, 1);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    myBindVertexArray(gpu_->dummyVAO);
    myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, renderInstanceCount_);
    myBindVertexArray(0);

    // Pass 2b: 发光类型 (additive blend)
    loc = myGetUniformLocation(gpu_->renderProgram, "uSkipMeshTypes");
    myUniform1i(loc, 2);
    myBlendFunc(GL_SRC_ALPHA, GL_ONE);
    myBindVertexArray(gpu_->dummyVAO);
    myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, renderInstanceCount_);
    myBindVertexArray(0);

    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    if (myDepthMask) myDepthMask(GL_TRUE);
    glUseProgram(0);
}

uint32_t ParticleSystem::getParticleSSBO() const {
    if (!gpu_) return 0;
    return gpu_->particleSSBO;
}

int ParticleSystem::readFirstAliveParticle(float out[20], int maxSearch) const {
    if (!gpu_ || !initialized_ || !myMapBuffer) return -1;

    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    float* ptr = (float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
    if (!ptr) {
        dbgPrint("[readFirstAlive] mapBuffer returned NULL!\n");
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        return -1;
    }
    // Search ALL particles (emit pops from freeList end, particle may be at index maxP-1)
    int mapCount = maxParticles_;
    if (maxSearch > 0) mapCount = std::min(maxSearch, maxParticles_);
    int foundIdx = -1;
    // Scan particles[0..maxSearch-1] for first with life>0
    // Particle layout: 20 floats per particle, life = float[7]
    for (int i = 0; i < mapCount; i++) {
        float life = ptr[i * 20 + 7];
        if (life > 0.0f) {
            memcpy(out, &ptr[i * 20], 80);
            foundIdx = i;
            break;
        }
    }
    if (foundIdx < 0 && mapCount > 0) {
        static int s_noAliveCount = 0;
        s_noAliveCount++;
        if (s_noAliveCount <= 2 || s_noAliveCount % 200 == 0)
            dbgPrint("[readFirstAlive] no alive found (%d times)\n", s_noAliveCount);
    }
    if (myUnmapBuffer) myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    return foundIdx;
}

} // namespace particles
