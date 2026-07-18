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
typedef void (*PFN_UNIFORM1I)(GLint, GLint);
typedef void (*PFN_UNIFORMMATRIX4FV)(GLint, GLsizei, GLboolean, const GLfloat*);
typedef void (*PFN_BLENDFUNC)(GLenum, GLenum);
typedef void (*PFN_DEPTHMASK)(GLboolean);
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
static PFN_UNIFORM1I       myUniform1i = nullptr;
static PFN_UNIFORMMATRIX4FV myUniformMatrix4fv = nullptr;
static PFN_BLENDFUNC       myBlendFunc = nullptr;
static PFN_DEPTHMASK       myDepthMask = nullptr;
static PFN_GETUNIFORMLOCATION myGetUniformLocation = nullptr;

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
    myUniform1i = (PFN_UNIFORM1I)getGLFunc("glUniform1i");
    myUniformMatrix4fv = (PFN_UNIFORMMATRIX4FV)getGLFunc("glUniformMatrix4fv");
    myBlendFunc = (PFN_BLENDFUNC)getGLFunc("glBlendFunc");
    myDepthMask = (PFN_DEPTHMASK)getGLFunc("glDepthMask");
    myGetUniformLocation = (PFN_GETUNIFORMLOCATION)getGLFunc("glGetUniformLocation");

    if (!myDispatchCompute || !myMemoryBarrier || !myBindBufferBase) {
        fprintf(stderr, "[particles] GL 4.3 compute shader not available\n");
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
        fprintf(stderr, "[particles] Shader compile error:\n%s\n", log);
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
        fprintf(stderr, "[particles] Program link error:\n%s\n", log);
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
    std::vector<uint32_t> freeIndices(maxParticles);
    for (int i = 0; i < maxParticles; i++) freeIndices[i] = i;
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
    initialized_ = false;
    emitters_.clear();
    emitterFreeList_.clear();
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
        g.typeParams[1] = (float)em.textureIndex;
        g.typeParams[2] = em.colorHue >= 0 ? em.colorHue : 
                         (em.type == ParticleType::Leaf ? 90.0f :
                          em.type == ParticleType::Petal ? 340.0f :
                          em.type == ParticleType::Fire ? 25.0f : 0.0f);
        g.typeParams[3] = em.colorLightness >= 0 ? em.colorLightness : 0.5f;

        g.lifeParams[0] = tp.lifeBase;
        g.lifeParams[1] = tp.lifeVariance;
        g.lifeParams[2] = tp.sizeBase;
        g.lifeParams[3] = tp.sizeVariance;

        // 本帧发射数量 = emitRate * dt
        float emitThisFrame = em.emitRate * env_.deltaTime;
        g.emitParams[0] = emitThisFrame;
        g.emitParams[1] = tp.speedBase;
        g.emitParams[2] = tp.speedVariance;
        g.emitParams[3] = tp.gravity;

        g.extraParams[0] = tp.rotationSpeed;
        g.extraParams[1] = tp.windFactor;

        // 方向归一化
        float dlen = sqrtf(em.dirX*em.dirX + em.dirY*em.dirY + em.dirZ*em.dirZ);
        if (dlen > 0.001f) {
            g.dirCone[0] = em.dirX / dlen;
            g.dirCone[1] = em.dirY / dlen;
            g.dirCone[2] = em.dirZ / dlen;
        } else {
            g.dirCone[1] = -1.0f; // 默认向下
        }
        g.dirCone[3] = em.shape == EmitterShape::Cone ? em.coneAngle * 3.14159265f / 180.0f : 0.0f;

        gpuEmitters.push_back(g);
        totalEmit += emitThisFrame;
    }

    stats_.emitAccumulator = (int)totalEmit;

    // 上传发射器数据
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->emitterSSBO);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                    gpuEmitters.size() * sizeof(EmitterGPUData),
                    gpuEmitters.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void ParticleSystem::update(float dt) {
    if (!initialized_ || !gpu_) return;

    env_.deltaTime = dt;
    env_.time += dt;

    // 上传发射器数据
    uploadEmitterData();

    // ---- Pass 1: 物理步进 ----
    glUseProgram(gpu_->physicsProgram);

    // 设置环境uniform
    GLint loc;
    glUseProgram(gpu_->physicsProgram);

    // UBO: 环境参数 (std140 uniform block "Env")
    // 我们用 uniform 变量直接设置
    // 实际上, GLSL中用了 layout(std140) uniform, 需要用UBO或单独设置uniform
    // 为了简化, 我们改用单独的uniform位置
    // 但上面的shader用了 uniform block, 让我改用直接uniform

    // 由于着色器使用了 uniform block, 我们需要创建一个UBO
    // 或者改用非block uniform
    // 让我用一个简化的方式: 直接设置各个uniform

    // 重新设计: 着色器中改用单独uniform更简单
    // 但已经写成了 uniform block... 让我创建UBO

    // 环境参数布局 (std140, 5*vec4 = 80 bytes)
    struct EnvUBO {
        float windBase[4];
        float windParams[4];
        float ground[4];
        float boundsMin[4];
        float boundsMax[4];
        float frameParams[4];
        float collision[4];   // x=alphaThreshold, y=bounce, z=friction, w=screenW
        float collision2[4];  // x=screenH, y=windowX, z=windowY, w=enablePixelCollision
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
    envUBO.frameParams[0] = dt;
    envUBO.frameParams[1] = (float)maxParticles_;
    envUBO.frameParams[2] = envUBO.frameParams[3] = 0;
    // 碰撞参数
    envUBO.collision[0] = 0.1f;   // alphaThreshold
    envUBO.collision[1] = 0.3f;   // bounce
    envUBO.collision[2] = 0.7f;   // friction
    envUBO.collision[3] = (float)screenW_;
    envUBO.collision2[0] = (float)screenH_;
    envUBO.collision2[1] = 0; // windowX (由demo更新)
    envUBO.collision2[2] = 0; // windowY
    envUBO.collision2[3] = enablePixelCollision_ ? 1.0f : 0.0f;

    // 用 glBufferData 创建临时UBO并绑定到该block
    // 更简单: 使用单独uniform代替UBO
    // 由于我们的着色器声明了 layout(std140) uniform Env, 编译器会分配一个binding point
    // 我们需要查询block index和binding point

    // 查询Env block index
    GLuint envBlockIdx = myGetUniformBlockIndex(gpu_->physicsProgram, "Env");
    if (envBlockIdx != GL_INVALID_INDEX) {
        GLuint envUBOName;
        glGenBuffers(1, &envUBOName);
        glBindBuffer(GL_UNIFORM_BUFFER, envUBOName);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(envUBO), &envUBO, GL_DYNAMIC_DRAW);
        myBindBufferBase(GL_UNIFORM_BUFFER, 0, envUBOName); // binding=0
        myUniformBlockBinding(gpu_->physicsProgram, envBlockIdx, 0);

        // 绑定SSBOs
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gpu_->freeListSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gpu_->counterSSBO);

        // 绑定碰撞纹理 (如果有)
        if (collisionTexture_ && enablePixelCollision_) {
            glActiveTexture(GL_TEXTURE0 + 4);
            glBindTexture(GL_TEXTURE_2D, collisionTexture_);
            GLint colLoc = myGetUniformLocation(gpu_->physicsProgram, "uCollisionTex");
            if (colLoc >= 0) myUniform1i(colLoc, 4);
        }

        // Dispatch
        int numGroups = (maxParticles_ + 63) / 64;
        myDispatchCompute(numGroups, 1, 1);

        // 等待完成
        myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_UNIFORM_BARRIER_BIT);

        // 清理临时UBO
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
        glDeleteBuffers(1, &envUBOName);
    }

    // ---- Pass 2: 粒子发射 ----
    // 计算总发射数
    int totalEmit = stats_.emitAccumulator;
    if (totalEmit > 0) {
        glUseProgram(gpu_->emitProgram);

        // 设置发射uniform
        GLuint emitBlockIdx = myGetUniformBlockIndex(gpu_->emitProgram, "EmitUniform");
        if (emitBlockIdx != GL_INVALID_INDEX) {
            struct EmitUBO {
                uint32_t emitterCount;
                uint32_t maxParticles;
                uint32_t pad0, pad1;
            } emitUBO;
            // 计算活跃发射器数
            emitUBO.emitterCount = 0;
            for (auto& em : emitters_) {
                if (em.type < ParticleType::Count) emitUBO.emitterCount++;
            }
            emitUBO.maxParticles = (uint32_t)maxParticles_;
            emitUBO.pad0 = emitUBO.pad1 = 0;

            GLuint emitUBOName;
            glGenBuffers(1, &emitUBOName);
            glBindBuffer(GL_UNIFORM_BUFFER, emitUBOName);
            glBufferData(GL_UNIFORM_BUFFER, sizeof(emitUBO), &emitUBO, GL_DYNAMIC_DRAW);
            myBindBufferBase(GL_UNIFORM_BUFFER, 0, emitUBOName);
            myUniformBlockBinding(gpu_->emitProgram, emitBlockIdx, 0);

            // 绑定SSBOs
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gpu_->freeListSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gpu_->counterSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);

            int emitGroups = (totalEmit + 63) / 64;
            myDispatchCompute(emitGroups, 1, 1);
            myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

            glBindBuffer(GL_UNIFORM_BUFFER, 0);
            glDeleteBuffers(1, &emitUBOName);
        }
    }

    // ---- 重置计数器 (下一帧开始前) ----
    // 读取统计信息
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
    uint32_t* cntPtr = (uint32_t*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
    if (cntPtr) {
        // freeCount = 空闲槽位数, aliveCount = 本帧死亡数
        stats_.activeParticles = maxParticles_ - (int)cntPtr[0];
        myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    glUseProgram(0);
}

void ParticleSystem::render(uint32_t textureAtlas) {
    if (!initialized_ || !gpu_) return;

    glUseProgram(gpu_->renderProgram);

    // 绑定粒子SSBO
    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);

    // 设置uniforms
    GLint loc;

    // 投影矩阵 (正交, 屏幕→NDC)
    // 简单的正交投影: [-screenW/2, screenW/2] × [-screenH/2, screenH/2]
    float proj[16] = {0};
    proj[0] = 2.0f / screenW_; proj[5] = 2.0f / screenH_;
    proj[10] = -1.0f; proj[15] = 1.0f;
    loc = myGetUniformLocation(gpu_->renderProgram, "uProjection");
    myUniformMatrix4fv(loc, 1, GL_FALSE, proj);

    loc = myGetUniformLocation(gpu_->renderProgram, "uScreenSize");
    myUniform2f(loc, (float)screenW_, (float)screenH_);

    loc = myGetUniformLocation(gpu_->renderProgram, "uMaxParticles");
    myUniform1i(loc, maxParticles_);

    // 绑定纹理图集
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textureAtlas);
    loc = myGetUniformLocation(gpu_->renderProgram, "uTextureAtlas");
    myUniform1i(loc, 0);

    // 设置图集UV (默认全图)
    float atlasUVs[16 * 4] = {0};
    atlasUVs[0] = 0; atlasUVs[1] = 0; atlasUVs[2] = 1; atlasUVs[3] = 1;
    loc = myGetUniformLocation(gpu_->renderProgram, "uAtlasCount");
    myUniform1i(loc, 1);

    // 混合模式
    glEnable(GL_BLEND);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); // 预乘alpha
    myDepthMask(GL_FALSE); // 不写深度

    // 实例化渲染: 每粒子4个顶点 (quad)
    myBindVertexArray(gpu_->dummyVAO);
    myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, maxParticles_);
    myBindVertexArray(0);

    myDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glUseProgram(0);
}

} // namespace particles
