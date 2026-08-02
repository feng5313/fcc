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
#include "particle_textures.h"
#include "firework_sfx.h"
#include "log.h"
#include "gl_shader_cache.h"
#include "../plugins/plugin_host.h"
#include "../softbody_render.h" // getBreezeEmitMult

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>

#include <cstdio>
#include <cstring>
#include <cmath>
#include <climits>
#include <vector>
#include <algorithm>
#include <initializer_list>

// GL 4.3+ 函数指针 (compute shader, SSBO)
// imgui loader只提供基本GL函数, compute shader相关需手动加载
namespace particles {

namespace {
bool isWindEmitBoostType(ParticleType t) {
    return t == ParticleType::Leaf || t == ParticleType::Petal
        || t == ParticleType::Dandelion || t == ParticleType::Paper
        || t == ParticleType::Spark;
}
// 低音冲击(6..32) 与 微风(1..16) 取较大值
float particleEmitBoost() {
    float bass = plugins().bassBurstEmitMult();
    float breeze = getBreezeEmitMult();
    return (bass > breeze) ? bass : breeze;
}
int boostedMaxParticles(const EmitterConfig& em, float boost, int poolCap) {
    if (boost <= 1.001f || !isWindEmitBoostType(em.type))
        return std::max(em.maxParticles, 1);
    int n = (int)(em.maxParticles * boost + 0.5f);
    if (n < 1) n = 1;
    if (n > poolCap) n = poolCap;
    return n;
}
float fireWindFactorFromEmitters(const std::vector<EmitterConfig>& emitters) {
    float wf = 0.2f;
    for (const auto& em : emitters) {
        if (em.type != ParticleType::Fire) continue;
        if (em.windFactorOverride >= 0.0f) wf = em.windFactorOverride;
        break;
    }
    return std::clamp(wf, 0.0f, 1.0f);
}
} // namespace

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
typedef void (*PFN_GETBUFFERSUBDATA)(GLenum, GLintptr, GLsizeiptr, void*);
typedef GLuint (*PFN_GETUNIFORMBLOCKINDEX)(GLuint, const GLchar*);
typedef void (*PFN_UNIFORMBLOCKBINDING)(GLuint, GLuint, GLuint);
typedef void (*PFN_UNIFORM2F)(GLint, GLfloat, GLfloat);
typedef void (*PFN_UNIFORM3F)(GLint, GLfloat, GLfloat, GLfloat);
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
static PFN_GETBUFFERSUBDATA   myGetBufferSubData = nullptr;
static PFN_GETUNIFORMBLOCKINDEX myGetUniformBlockIndex = nullptr;
static PFN_UNIFORMBLOCKBINDING myUniformBlockBinding = nullptr;
static PFN_UNIFORM2F       myUniform2f = nullptr;
static PFN_UNIFORM3F       myUniform3f = nullptr;
static PFN_UNIFORM1F       myUniform1f = nullptr;
static PFN_UNIFORM1I       myUniform1i = nullptr;
static PFN_UNIFORMMATRIX4FV myUniformMatrix4fv = nullptr;
static PFN_BLENDFUNC       myBlendFunc = nullptr;
static PFN_DEPTHMASK       myDepthMask = nullptr;
static PFN_DEPTHFUNC       myDepthFunc = nullptr;
static PFN_GETUNIFORMLOCATION myGetUniformLocation = nullptr;
static PFN_UNIFORM4FV       myUniform4fv = nullptr;

// FBO (全图水波高度场 ping-pong)
typedef void (*PFN_GENFRAMEBUFFERS)(GLsizei, GLuint*);
typedef void (*PFN_DELETEFRAMEBUFFERS)(GLsizei, const GLuint*);
typedef void (*PFN_BINDFRAMEBUFFER)(GLenum, GLuint);
typedef void (*PFN_FRAMEBUFFERTEXTURE2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (*PFN_CHECKFRAMEBUFFERSTATUS)(GLenum);
static PFN_GENFRAMEBUFFERS myGenFramebuffers = nullptr;
static PFN_DELETEFRAMEBUFFERS myDeleteFramebuffers = nullptr;
static PFN_BINDFRAMEBUFFER myBindFramebuffer = nullptr;
static PFN_FRAMEBUFFERTEXTURE2D myFramebufferTexture2D = nullptr;
static PFN_CHECKFRAMEBUFFERSTATUS myCheckFramebufferStatus = nullptr;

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
#ifndef GL_READ_WRITE
#define GL_READ_WRITE 0x88BA
#endif
#ifndef GL_WRITE_ONLY
#define GL_WRITE_ONLY 0x88B9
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
#define GL_LEQUAL 0x0203  // was wrongly 0x0103 → glDepthFunc GL_INVALID_ENUM every frame
#endif
#ifndef GL_DEPTH_TEST
#define GL_DEPTH_TEST 0x0B71
#endif
#ifndef GL_RGBA32F
#define GL_RGBA32F 0x8814
#endif
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_BINDING
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#endif
#ifndef GL_VIEWPORT
#define GL_VIEWPORT 0x0BA2
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_NO_ERROR
#define GL_NO_ERROR 0
#endif
#ifndef GL_COPY_READ_BUFFER
#define GL_COPY_READ_BUFFER 0x8F36
#endif
#ifndef GL_COPY_WRITE_BUFFER
#define GL_COPY_WRITE_BUFFER 0x8F37
#endif

typedef void (*PFN_COPYBUFFERSUBDATA)(GLenum, GLenum, GLintptr, GLintptr, GLsizeiptr);
static PFN_COPYBUFFERSUBDATA myCopyBufferSubData = nullptr;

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
    myGetBufferSubData = (PFN_GETBUFFERSUBDATA)getGLFunc("glGetBufferSubData");
    myCopyBufferSubData = (PFN_COPYBUFFERSUBDATA)getGLFunc("glCopyBufferSubData");
    myGetUniformBlockIndex = (PFN_GETUNIFORMBLOCKINDEX)getGLFunc("glGetUniformBlockIndex");
    myUniformBlockBinding = (PFN_UNIFORMBLOCKBINDING)getGLFunc("glUniformBlockBinding");
    myUniform2f = (PFN_UNIFORM2F)getGLFunc("glUniform2f");
    myUniform3f = (PFN_UNIFORM3F)getGLFunc("glUniform3f");
    myUniform1f = (PFN_UNIFORM1F)getGLFunc("glUniform1f");
    myUniform1i = (PFN_UNIFORM1I)getGLFunc("glUniform1i");
    myUniformMatrix4fv = (PFN_UNIFORMMATRIX4FV)getGLFunc("glUniformMatrix4fv");
    myBlendFunc = (PFN_BLENDFUNC)getGLFunc("glBlendFunc");
    myDepthMask = (PFN_DEPTHMASK)getGLFunc("glDepthMask");
    myDepthFunc = (PFN_DEPTHFUNC)getGLFunc("glDepthFunc");
    myGetUniformLocation = (PFN_GETUNIFORMLOCATION)getGLFunc("glGetUniformLocation");
    myUniform4fv = (PFN_UNIFORM4FV)getGLFunc("glUniform4fv");
    myGenFramebuffers = (PFN_GENFRAMEBUFFERS)getGLFunc("glGenFramebuffers");
    myDeleteFramebuffers = (PFN_DELETEFRAMEBUFFERS)getGLFunc("glDeleteFramebuffers");
    myBindFramebuffer = (PFN_BINDFRAMEBUFFER)getGLFunc("glBindFramebuffer");
    myFramebufferTexture2D = (PFN_FRAMEBUFFERTEXTURE2D)getGLFunc("glFramebufferTexture2D");
    myCheckFramebufferStatus = (PFN_CHECKFRAMEBUFFERSTATUS)getGLFunc("glCheckFramebufferStatus");

    dbgPrint("[particles] GL funcs: dispatch=%d barrier=%d bindBase=%d drawInst=%d vao=%d mapBuf=%d uniBlock=%d uniLoc=%d fbo=%d\n",
             (int)(myDispatchCompute!=nullptr), (int)(myMemoryBarrier!=nullptr),
             (int)(myBindBufferBase!=nullptr), (int)(myDrawArraysInstanced!=nullptr),
             (int)(myGenVertexArrays!=nullptr), (int)(myMapBuffer!=nullptr),
             (int)(myGetUniformBlockIndex!=nullptr), (int)(myGetUniformLocation!=nullptr),
             (int)(myGenFramebuffers!=nullptr));

    if (!myDispatchCompute || !myMemoryBarrier || !myBindBufferBase ||
        !myDrawArraysInstanced || !myGenVertexArrays || !myBindVertexArray ||
        !myGetUniformLocation || !myUniform1i || !myUniform1f || !myUniform2f || !myBlendFunc ||
        !myGenFramebuffers || !myBindFramebuffer || !myFramebufferTexture2D) {
        dbgPrint("[particles] GL 4.3 required functions not available\n");
        return false;
    }
    glFuncsLoaded = true;
    return true;
}

// ============================================================================
// 着色器编译辅助 (后备: glShaderCache 不支持时由其内部独立实现等价逻辑)
// 保留供调试/外部测试程序复用, 默认走 glShaderCache::buildProgram*
// ============================================================================
[[maybe_unused]] static GLuint compileShader(GLenum type, const char* src) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        dbgPrint("[particles] Shader compile error:\n%s\n", log);
        // 始终落盘, 便于排查「粒子面板打不开」(debug 关时 dbgPrint 可能被吞)
        FILE* ef = fopen("C:\\Tools\\fcc\\particle_shader_error.txt", "ab");
        if (ef) {
            fprintf(ef, "\n---- type=0x%x ----\n%s\n", (unsigned)type, log);
            fclose(ef);
        }
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

[[maybe_unused]] static GLuint linkProgram(std::initializer_list<GLuint> shaders) {
    GLuint prog = glCreateProgram();
    for (auto s : shaders) glAttachShader(prog, s);
    glLinkProgram(prog);
    GLint ok = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        dbgPrint("[particles] Program link error:\n%s\n", log);
        FILE* ef = fopen("C:\\Tools\\fcc\\particle_shader_error.txt", "ab");
        if (ef) {
            fprintf(ef, "\n---- LINK ----\n%s\n", log);
            fclose(ef);
        }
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
static constexpr int PARTICLE_SIZE = 96; // 6 * vec4 = 96 bytes (v3: +extra.alpha)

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
    // [0]=freeCount, [1]=aliveCount, [2..33]=emitterAlive[32], [34..37]=fwSfx[4],
    // [38]=fwRing, [39..48]=fwKindAlive[10]  → 共 49 个 uint
    glGenBuffers(1, &gpu_->counterSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
    std::vector<uint32_t> counters(56, 0); // 56 留余量 (历史含更多字段, 不缩以免影响子结构)
    counters[0] = (uint32_t)maxParticles; // freeCount
    glBufferData(GL_SHADER_STORAGE_BUFFER, counters.size() * sizeof(uint32_t),
                 counters.data(), GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 创建发射器SSBO ----
    glGenBuffers(1, &gpu_->emitterSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->emitterSSBO);
    // 预分配最多32个发射器 (每个128字节)
    glBufferData(GL_SHADER_STORAGE_BUFFER, 32 * 128, nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 编译Compute Shaders (走 GL program binary cache) ----
    gpu_->physicsProgram = glShaderCache::buildProgramCS("particle_physics", kCS_Physics);
    if (!gpu_->physicsProgram) { shutdown(); return false; }

    gpu_->emitProgram = glShaderCache::buildProgramCS("particle_emit", kCS_Emit);
    if (!gpu_->emitProgram) { shutdown(); return false; }

    // ---- 编译渲染着色器 ----
    gpu_->renderProgram = glShaderCache::buildProgramVSFS("particle_render", kVS_Particle, kFS_Particle);
    if (!gpu_->renderProgram) { shutdown(); return false; }

    // ---- 创建空VAO ----
    myGenVertexArrays(1, &gpu_->dummyVAO);

    gpu_->initialized = true;
    initialized_ = true;
    stats_.maxParticles = maxParticles;
    {
        FILE* ef = fopen("C:\\Tools\\fcc\\particle_shader_error.txt", "wb");
        if (ef) {
            fprintf(ef, "OK particle shaders compiled (maxP=%d)\n", maxParticles);
            fclose(ef);
        }
    }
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
    if (rainProgram_) { glDeleteProgram(rainProgram_); rainProgram_ = 0; }
    clearGroundMask();
    clearWaterMask();
    clearAtmosMask();
    destroyRippleSim();
    initialized_ = false;
    emitters_.clear();
    emitterFreeList_.clear();
}

void ParticleSystem::ensureUBO() {
    if (!envUBO_) {
        glGenBuffers(1, &envUBO_);
        glBindBuffer(GL_UNIFORM_BUFFER, envUBO_);
        glBufferData(GL_UNIFORM_BUFFER, 528, nullptr, GL_DYNAMIC_DRAW); // +16 bytes for uBreezeWind
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
    }
    if (!emitUBO_) {
        glGenBuffers(1, &emitUBO_);
        glBindBuffer(GL_UNIFORM_BUFFER, emitUBO_);
        glBufferData(GL_UNIFORM_BUFFER, 32, nullptr, GL_DYNAMIC_DRAW); // 16 uint + 1 float + padding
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
        meshProgram_ = glShaderCache::buildProgramVSFS("particle_mesh", kVS_ParticleMesh, kFS_ParticleMesh);
        dbgPrint("[particles] mesh program: %d\n", (int)meshProgram_);
    }
    ensureRainProgram();
    // 全图水波: DX11 后处理, 不在此初始化 GL 高度场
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

    // 重置计数器: freeCount=maxParticles, 其余清零
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
    std::vector<uint32_t> counters(56, 0);
    counters[0] = (uint32_t)maxParticles_;
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                    counters.size() * sizeof(uint32_t), counters.data());

    // 清零粒子数据 (life=0 → 死亡状态)
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    std::vector<uint8_t> zeroData((size_t)maxParticles_ * PARTICLE_SIZE, 0);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, zeroData.size(), zeroData.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    stats_.activeParticles = 0;
    stats_.emitAccumulator = 0;
    // 切图/重建后禁止沿用旧累积, 否则首帧按 maxParticles 打光
    for (auto& em : emitters_)
        em.emitAccumulator = 0.0f;
    fwEmitSoftStart_ = true;
}

int ParticleSystem::recommendedCapacity() const {
    // 按发射器峰值估算; 烟花爆炸子粒子远大于「烟花个数」配额
    long long need = 8192;
    for (const auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;
        int n = std::max(em.maxParticles, 1);
        if (em.type == ParticleType::Firework) {
            // 每壳: 爆星+拖尾高峰远大于壳配额; 拉满时按 ~2500/壳预留
            need = std::max(need, (long long)n * 2500LL);
        } else {
            need += (long long)n * 3LL;
        }
    }
    need += need / 4; // 25% headroom
    if (need < 8192) need = 8192;
    if (need > INT_MAX / 2) need = INT_MAX / 2;
    return (int)need;
}

bool ParticleSystem::ensureCapacity(int minParticles) {
    // 动态扩容已禁用: 保持 init 容量, 避免拉满后帧率无法回升
    (void)minParticles;
    return initialized_ && gpu_ && maxParticles_ > 0;
}

bool ParticleSystem::shrinkCapacity(int targetParticles) {
    (void)targetParticles;
    return true;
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
    const float emitBoost = particleEmitBoost(); // 微风1..16 / 低音6..32, 取大
    const bool emitBoosting = emitBoost > 1.001f;
    // 初始填充检测: 活跃粒子数低于总目标的80%时, 新粒子使用随机初始寿命
    // 这样第一批粒子在不同时间死亡 → 连续流动效果, 而非集中涌现后集中消亡
    uint32_t totalAliveLimit = 0;
    for (auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;
        if (emitBoosting)
            totalAliveLimit += (uint32_t)boostedMaxParticles(em, emitBoost, maxParticles_);
        else
            totalAliveLimit += (uint32_t)em.maxParticles;
    }
    bool initialFill = (uint32_t)stats_.activeParticles < (totalAliveLimit * 8 / 10);

    for (auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;

        TypeParams tp = getDefaultParams(em.type);

        // 覆盖参数 (gravity不再可override — 统一9.8常量)
        if (em.windFactorOverride >= 0) tp.windFactor = em.windFactorOverride;
        if (em.sizeOverride >= 0) tp.sizeBase = em.sizeOverride;
        if (em.lifeOverride >= 0) tp.lifeBase = em.lifeOverride;

        const float typeBoost = (emitBoosting && isWindEmitBoostType(em.type)) ? emitBoost : 1.0f;
        const int effMaxP = emitBoosting
            ? boostedMaxParticles(em, emitBoost, maxParticles_)
            : std::max(em.maxParticles, 1);

        EmitterGPUData g = {};
        g.posShape[0] = em.posX; g.posShape[1] = em.posY; g.posShape[2] = em.posZ;
        g.posShape[3] = (float)em.shape;
        g.sizeDir[0] = em.sizeX; g.sizeDir[1] = em.sizeY; g.sizeDir[2] = em.sizeZ;
        g.sizeDir[3] = em.colorAlpha; // alpha传递到Emit CS的sizeDir.w
        g.velParams[0] = (float)effMaxP; // 每发射器活跃上限 (Emit CS)
        g.typeParams[0] = (float)em.type;
        // textureIndex: emitter中存储的是相对变体索引(0=第一种, 1=第二种...)
        // tp.textureIndex是该类型的atlas基地址(如TEX_PETAL_BASE=10)
        // 绝对槽位 = 基地址 + 相对索引
        g.typeParams[1] = (float)(em.textureIndex >= 0 ? tp.textureIndex + em.textureIndex : tp.textureIndex);
        // 每种类型的默认颜色 (hue/sat/lightness) — 树叶/花瓣外走经典色表
        float defHue = 90.0f, defSat = 0.5f, defLit = 0.5f;
        if (em.type == ParticleType::Leaf) {
            defHue = 90.0f; defSat = 0.70f; defLit = 0.45f;
        } else if (em.type == ParticleType::Petal) {
            defHue = 340.0f; defSat = 0.80f; defLit = 0.70f;
        } else {
            getParticleClassicColor(em.type, defHue, defSat, defLit);
        }
        // 随机模型(textureIndex<0): 使用贴图自带经典色, 忽略用户色设置 (hue=-1 哨兵)
        if (em.textureIndex < 0) {
            g.typeParams[2] = -1.0f;
            g.typeParams[3] = 1.0f;
        } else {
            float hue = em.colorHue >= 0 ? em.colorHue : defHue;
            float sat = em.colorSaturation >= 0 ? em.colorSaturation : defSat;
            // 饱和度编码到hue的小数部分: typeColor.z = hue(int) + saturation(0-0.99)
            g.typeParams[2] = floorf(hue) + std::min(std::max(sat, 0.0f), 0.99f);
            g.typeParams[3] = em.colorLightness >= 0 ? em.colorLightness : defLit;
        }

        g.lifeParams[0] = tp.lifeBase;
        g.lifeParams[1] = tp.lifeVariance;
        g.lifeParams[2] = tp.sizeBase;
        g.lifeParams[3] = tp.sizeVariance;

        // 本帧发射数量 = emitRate * dt + 小数累积 (防止低发射率丢帧)
        // 全图水波/旧水花: 不发射 GPU 粒子 (高度场另算); emitRate 仅驱动落点频率
        const bool fullscreenWater = (em.type == ParticleType::Ripple || em.type == ParticleType::Splash);
        const bool isFirework = (em.type == ParticleType::Firework);
        // 烟花: 切图/卡顿后 dt 可达 0.25s; 若按满 dt×发射率累积再以 maxParticles 封顶,
        // 首帧会一次打出整份「烟花个数」, 远超发射率观感
        float emitDt = env_.deltaTime;
        if (emitDt < 0.0f) emitDt = 0.0f;
        if (isFirework && emitDt > (1.0f / 30.0f))
            emitDt = 1.0f / 30.0f;
        em.emitAccumulator += fullscreenWater ? 0.0f : em.emitRate * typeBoost * emitDt;
        int emitThisFrame = (int)em.emitAccumulator;
        em.emitAccumulator -= (float)emitThisFrame;
        if (emitThisFrame < 0) { emitThisFrame = 0; em.emitAccumulator = 0.0f; }
        if (fullscreenWater) emitThisFrame = 0;
        // 烟花: 弹体数走会话上限(与 UI「大小」无关); 「大小」=爆星寿命系数→typePhysics.w
        if (isFirework) {
            // 单帧按发射率×本帧 dt 封顶 (至少 1), 禁止用 maxParticles 当单帧上限
            int rateCap = (int)std::ceil((double)em.emitRate * (double)emitDt + 1e-9);
            if (rateCap < 1) rateCap = 1;
            emitThisFrame = std::min(emitThisFrame, rateCap);
            if (fwEmitSoftStart_)
                emitThisFrame = std::min(emitThisFrame, 1);
            emitThisFrame = std::min(emitThisFrame, std::max(em.maxParticles, 1));
            static float s_fwMaxSize = 160.0f; // 弹体数会话上限; 勿从过低起爬出劣质头几发
            float maxS = std::min(350.0f, s_fwMaxSize);
            g.lifeParams[2] = maxS;
            // lifeParams.w: 随机同时种类上限 (原 sizeVariance 对烟花无用)
            int maxKinds = em.fwMaxRandomKinds;
            if (maxKinds < 1) maxKinds = 1;
            if (maxKinds > 10) maxKinds = 10;
            g.lifeParams[3] = (float)maxKinds;
            if (emitThisFrame > 0)
                s_fwMaxSize = std::min(350.0f, s_fwMaxSize + 20.0f * (float)emitThisFrame);
        }
        g.emitParams[0] = (float)emitThisFrame;
        g.emitParams[1] = (em.speedOverride >= 0.0f) ? em.speedOverride : tp.speedBase;
        g.emitParams[2] = tp.speedVariance;
        // 烟花禁用 initialFill (寿命随机会让多壳「看起来」同时在空)
        g.emitParams[3] = (initialFill && em.type != ParticleType::Firework) ? 1.0f : 0.0f;

        g.extraParams[0] = tp.rotationSpeed;
        g.extraParams[1] = tp.windFactor;
        g.extraParams[2] = (em.textureIndex >= 0) ? 1.0f : 0.0f; // 锁定纹理变体标志
        g.extraParams[3] = (float)tp.textureIndex; // 该类型的atlas基础索引(typeBase), 供shader计算变体

        // 特效参数 → 每类型表 (渲染/物理读取)
        // w = 实时大小 (供烟/雾 VS 立刻响应「大小」滑条, 不等人粒子重生)
        int ti = (int)em.type;
        if (ti >= 0 && ti < 16) {
            typeVfx_[ti][0] = em.vfxA;
            typeVfx_[ti][1] = em.vfxB;
            typeVfx_[ti][2] = em.vfxC;
            typeVfx_[ti][3] = tp.sizeBase;
            // 闪电: w=递归深度 (fl.html Detail); 大小走粒子 sizeOverride
            if (ti == (int)ParticleType::Lightning)
                typeVfx_[ti][3] = em.vfxD;
            // 烟花: w 仅作「已初始化」哨兵; 寿命系数走 typePhysics.w (0 合法)
            if (ti == (int)ParticleType::Firework)
                typeVfx_[ti][3] = 1.0f;
        }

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
    fwEmitSoftStart_ = false;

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

    // 固定容量: 禁用运行时动态扩/缩 (否则拉高后池永久变大, 帧率不回升)
    // ensureCapacity(recommendedCapacity());

    env_.deltaTime = dt;
    env_.time += dt;

    // 雨落地复用 type14/15 dens: 无独立水花/水波发射器时也要有默认 VFX
    // typeVfx.w = sizeBase (未初始化时 <0.5)
    for (int i = 0; i < 16; i++) {
        if (typeVfx_[i][3] < 0.5f) {
            float a, b, c;
            getDefaultVfx((ParticleType)i, a, b, c);
            typeVfx_[i][0] = a; typeVfx_[i][1] = b; typeVfx_[i][2] = c;
            if (i == (int)ParticleType::Lightning)
                typeVfx_[i][3] = getDefaultVfxD(ParticleType::Lightning);
            else
                typeVfx_[i][3] = getDefaultParams((ParticleType)i).sizeBase;
        }
    }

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
        float breezeWind[4];     // 微风/声浪风力 xyz + w=unused (与面板风分离)
    } envUBO;

    envUBO.windBase[0] = env_.windBaseX;
    envUBO.windBase[1] = env_.windBaseY;
    envUBO.windBase[2] = env_.windBaseZ;
    envUBO.windBase[3] = env_.windTurbulence;
    envUBO.windParams[0] = env_.windScale;
    envUBO.windParams[1] = env_.windTimeScale;
    envUBO.windParams[2] = env_.time;
    envUBO.windParams[3] = env_.viewScale; // 图片缩放比 → CS 绕 pivot 变换粒子
    envUBO.ground[0] = env_.groundY;
    envUBO.ground[1] = env_.groundBounce;
    // z=水花强度(vfxC); w 仍作水波时长参考
    envUBO.ground[2] = typeVfx_[7][2];
    envUBO.ground[3] = typeVfx_[7][2];
    envUBO.boundsMin[0] = env_.boundMinX;
    envUBO.boundsMin[1] = env_.boundMinY;
    envUBO.boundsMin[2] = env_.boundMinZ;
    envUBO.boundsMin[3] = env_.viewPivotX; // 缩放枢轴 X
    envUBO.boundsMax[0] = env_.boundMaxX;
    envUBO.boundsMax[1] = env_.boundMaxY;
    envUBO.boundsMax[2] = env_.boundMaxZ;
    envUBO.boundsMax[3] = env_.viewPivotY; // 缩放枢轴 Y
    // CS 处理范围: 与 renderInstanceCount_ 同理
    // 无烟花时活跃粒子在低索引，按发射器容量裁剪可避免每帧扫满池 1M
    // 有烟花时环形抢槽会写高索引 → 必须满池 (否则 freeList 回收会被 csRange 截断)
    int totalEmit = stats_.emitAccumulator;
    int emCap = 0;
    bool sparseOk = true;
    const float emitBoostCs = particleEmitBoost();
    const bool emitBoostingCs = emitBoostCs > 1.001f;
    for (const auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;
        if (emitBoostingCs)
            emCap += boostedMaxParticles(em, emitBoostCs, maxParticles_);
        else
            emCap += std::max(em.maxParticles, 0);
        if (em.type == ParticleType::Firework && em.emitRate > 0.0f)
            sparseOk = false;
    }
    int alive = std::max(stats_.activeParticles, 0);
    int csRange = maxParticles_;
    if (sparseOk) {
        csRange = std::max(emCap, alive) * 2 + 256;
        if (csRange < 512) csRange = 512;
        if (csRange > maxParticles_) csRange = maxParticles_;
    }

    envUBO.frameParams[0] = dt;
    envUBO.frameParams[1] = (float)csRange; // CS只处理[0, csRange)范围的粒子
    envUBO.frameParams[2] = env_.viewDeltaX; // 视图偏移增量X (图片拖动)
    envUBO.frameParams[3] = env_.viewDeltaY; // 视图偏移增量Y
    envUBO.collision[0] = 0.25f; // 多尺度Sobel梯度阈值 (v5: 多尺度+alpha, 需更高阈值)
    envUBO.collision[1] = 0.3f;  // bounce factor
    envUBO.collision[2] = 0.7f;  // friction
    envUBO.collision[3] = (float)screenW_;
    envUBO.collision2[0] = (float)screenH_;
    // yz 复用: 雨密度(vfxA) / 雨丝粗细(vfxB) — CS 水花生成率与水波尺寸
    envUBO.collision2[1] = typeVfx_[7][0];
    envUBO.collision2[2] = typeVfx_[7][1];
    envUBO.collision2[3] = (enablePixelCollision_ && collisionTexture_) ? 1.0f : 0.0f;
    // === 每类型物理参数: 直接填充envUBO (修复CRITICAL: 之前static数组从未拷贝到envUBO!) ===
    // gravity = tp.gravity × 100 (m/s²→px/s²), 所有类型统一9.8→980
    // drag = 0 (废弃, shader从mass计算: drag = AIR_CONST / max(|mass|, 0.3))
    // buoyancy = 0 (废弃, 用负质量实现浮力上升)
    // 收集emitter的per-type override (windFactor/mass)
    float overrideWind[16] = {};
    bool hasWindOverride[16] = {};
    float overrideMass[16] = {};
    bool hasMassOverride[16] = {};
    for (auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;
        int ti = (int)em.type;
        if (ti < 0 || ti >= 16) continue;
        if (em.windFactorOverride >= 0) { overrideWind[ti] = em.windFactorOverride; hasWindOverride[ti] = true; }
        if (em.massOverride > -999.0f)  { overrideMass[ti] = em.massOverride;       hasMassOverride[ti] = true; }
    }
    for (int i = 0; i < 16; i++) {
        if (i < (int)ParticleType::Count) {
            TypeParams tp = getDefaultParams((ParticleType)i);
            envUBO.typePhysics[i*4+0] = tp.gravity * 100.0f;   // 9.8 m/s² → 980 px/s²
            envUBO.typePhysics[i*4+1] = tp.bounceFactor;       // 地面/碰撞反弹 (冰雹等)
            envUBO.typePhysics[i*4+2] = hasWindOverride[i] ? overrideWind[i] : tp.windFactor;
            envUBO.typePhysics[i*4+3] = tp.turbulenceFactor;
            // 雪花: bounce 槽位空闲 → 写入翻滚 vfxC, 供物理 CS 驱动旋转
            if (i == (int)ParticleType::Snow && typeVfx_[i][3] >= 0.5f)
                envUBO.typePhysics[i*4+1] = typeVfx_[i][2];
            // 烟花: bounce→曳尾密度; turb 槽→爆星寿命系数(UI「大小」0~3)
            if (i == (int)ParticleType::Firework && typeVfx_[i][3] >= 0.5f) {
                envUBO.typePhysics[i*4+1] = typeVfx_[i][1];
                float lifeScale = getDefaultParams(ParticleType::Firework).sizeBase;
                for (auto& em : emitters_) {
                    if ((int)em.type != i) continue;
                    if (em.sizeOverride >= 0.0f) lifeScale = em.sizeOverride;
                }
                envUBO.typePhysics[i*4+3] = std::clamp(lifeScale, 0.0f, 3.0f);
            }
            // 闪电: 分形几何全在 FS (vfxA粗细/B抖动/C分支/D深度), 勿把大数值塞进 bounce/turb
            // 冰雹/雨: turb 槽位 → 下落速度(px/s), 供 CS 驱动终端速度 (速度滑条真正生效)
            if ((i == (int)ParticleType::Hail || i == (int)ParticleType::Rain)) {
                float fallSpd = tp.speedBase;
                for (auto& em : emitters_) {
                    if ((int)em.type != i) continue;
                    if (em.speedOverride >= 0.0f) fallSpd = em.speedOverride;
                }
                envUBO.typePhysics[i*4+3] = fallSpd;
            }
            // 萤火虫: 飞行速度 = vfxA (1=原速, 2=默认×2, 范围0~10)
            if (i == (int)ParticleType::Firefly && typeVfx_[i][3] >= 0.5f) {
                float flySpd = std::clamp(typeVfx_[i][0], 0.0f, 10.0f);
                envUBO.typePhysics[i*4+3] = tp.turbulenceFactor * flySpd;
                float baseWind = hasWindOverride[i] ? overrideWind[i] : tp.windFactor;
                envUBO.typePhysics[i*4+2] = baseWind * flySpd;
            }
            envUBO.typeMass[i] = hasMassOverride[i] ? overrideMass[i] : getDefaultMass((ParticleType)i);
        } else {
            envUBO.typePhysics[i*4+0] = 0;
            envUBO.typePhysics[i*4+1] = 0;
            envUBO.typePhysics[i*4+2] = 0;
            envUBO.typePhysics[i*4+3] = 0;
            envUBO.typeMass[i] = 1.0f;
        }
        envUBO.typeBuoyancy[i] = 0.0f;  // 废弃, 统一用负质量实现浮力
    }

    // 微风/声浪风力 (与面板风分离, GPU端对雨/云雾等免疫类型不施加)
    envUBO.breezeWind[0] = env_.breezeWindX;
    envUBO.breezeWind[1] = env_.breezeWindY;
    envUBO.breezeWind[2] = 0.0f;
    envUBO.breezeWind[3] = 0.0f;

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

        // 始终绑定背景图: 雨配套水花暗部检测需要亮度采样; 像素碰撞仍由 uCollision2.w 门控
        // hasSceneBg_: 仅 ImageArea/验收图实际上传后为 true (空黑纹理不得当暗部)
        {
            GLint hasLoc = myGetUniformLocation(gpu_->physicsProgram, "uHasSceneBg");
            if (hasLoc >= 0) myUniform1f(hasLoc, (collisionTexture_ && hasSceneBg_) ? 1.0f : 0.0f);
        }
        if (collisionTexture_) {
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
                uint32_t emitterCount, maxParticles, aliveLimit, timeSeed;
                float elapsedTime;
            } emitUBO;
            emitUBO.emitterCount = 0;
            for (auto& em : emitters_)
                if (em.type < ParticleType::Count) emitUBO.emitterCount++;
            emitUBO.maxParticles = (uint32_t)maxParticles_;
            // aliveLimit: 所有发射器maxParticles的总和(限制活跃粒子总数)
            // 每个发射器的maxParticles表示"该发射器期望的粒子数"，多发射器场景总限制=各发射器之和
            uint32_t aliveLimit = 0;
            const float emitBoostAlive = particleEmitBoost();
            const bool emitBoostingAlive = emitBoostAlive > 1.001f;
            for (auto& em : emitters_) {
                if (em.type >= ParticleType::Count) continue;
                if (emitBoostingAlive)
                    aliveLimit += (uint32_t)boostedMaxParticles(em, emitBoostAlive, maxParticles_);
                else
                    aliveLimit += (uint32_t)em.maxParticles;
            }
            emitUBO.aliveLimit = aliveLimit;
            // 时间种子: 每帧使用不同的种子确保GPU发射的随机性
            // xorshift初始状态不能为0, 用单调递增的帧计数+rand组合确保非零且每次不同
            static uint32_t s_frameSeed = 0;
            s_frameSeed++;
            emitUBO.timeSeed = s_frameSeed * 2654435761u + (uint32_t)(rand() << 8) + 1u;
            emitUBO.elapsedTime = (float)env_.time;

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

    // 活跃类型掩码: 有发射器的类型必画; 另用 emitterAlive 粘住仍在消亡的粒子类型
    // 根因修复: 旧路径对 16 种 mesh×满池实例化 (叶子2880tris×512) → 4K 下 FPS 从数千掉到个位数
    uint32_t typeMask = 0;
    for (size_t i = 0; i < emitters_.size() && i < 32; ++i) {
        const auto& em = emitters_[i];
        if (em.type >= ParticleType::Count) continue;
        int ti = (int)em.type;
        if (ti < 0 || ti >= 16) continue;
        // 只按实际发射率; 已发出仍存活的靠下方 sticky (emitterAlive)
        if (em.emitRate > 0.0f)
            typeMask |= (1u << ti);
    }

    // 读取活跃粒子计数 — 仅供 UI 统计
    // Map 会强制 GPU 同步, 禁止热路径高频调用 (改为约 2Hz)
    // 烟花音效计数器需更勤 (每帧读 fwSfx 并清零)
    {
        static int s_counterReadAge = 0;
        static uint32_t s_stickyTypes = 0;
        const int kReadEvery = 30; // ~2Hz at 60Hz particle update
        bool needSfx = (drawTypeMask_ & (1u << 13)) != 0;
        for (auto& em : emitters_) {
            if (em.type == ParticleType::Firework && em.emitRate > 0.0f) { needSfx = true; break; }
        }
        if (++s_counterReadAge >= kReadEvery || stats_.activeParticles < 0 || needSfx) {
            if (!needSfx) s_counterReadAge = 0;
            else s_counterReadAge = std::min(s_counterReadAge, kReadEvery);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
            uint32_t cntSnap[56] = {};
            if (myGetBufferSubData)
                myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(cntSnap), cntSnap);
            else if (myMapBuffer && myUnmapBuffer) {
                uint32_t* p = (uint32_t*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
                if (p) { memcpy(cntSnap, p, sizeof(cntSnap)); myUnmapBuffer(GL_SHADER_STORAGE_BUFFER); }
            }
            {
                int fc = (int)cntSnap[0];
                stats_.activeParticles = (fc >= 0 && fc <= maxParticles_) ? (maxParticles_ - fc) : 0;
                // 动态扩/缩已禁用: 池大小仅由 init() 决定
                (void)fc;
                s_stickyTypes = 0;
                for (size_t i = 0; i < emitters_.size() && i < 32; ++i) {
                    uint32_t alive = cntSnap[2 + i];
                    if (alive == 0) continue;
                    const auto& em = emitters_[i];
                    if (em.type >= ParticleType::Count) continue;
                    int ti = (int)em.type;
                    if (ti >= 0 && ti < 16) s_stickyTypes |= (1u << ti);
                }
                if (stats_.activeParticles <= 0) s_stickyTypes = 0;
                unsigned mortar = cntSnap[34], lightB = cntSnap[35], heavyB = cntSnap[36], crackle = cntSnap[37];
                if (needSfx) fireworkSfxEnsureAsync(); // 有烟花发射器即预热, 不必等第一响
                if (mortar | lightB | heavyB | crackle) {
                    // 多 slot: 取活跃烟花发射器的最大音量
                    float vol = 1.0f;
                    bool gotVol = false;
                    for (size_t ei = 0; ei < emitters_.size(); ++ei) {
                        const auto& em = emitters_[ei];
                        if (em.type != ParticleType::Firework || em.emitRate <= 0.0f) continue;
                        float v = em.sfxVolume;
                        if (v < 0.0f) v = 0.0f;
                        if (v > 1.0f) v = 1.0f;
                        if (!gotVol) { vol = v; gotVol = true; }
                        else if (v > vol) vol = v;
                    }
                    fireworkSfxSetMasterVolume(vol);
                    fireworkSfxConsumeEvents(mortar, lightB, heavyB, crackle);
                    uint32_t zeros[4] = {0, 0, 0, 0};
                    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 34 * sizeof(uint32_t), sizeof(zeros), zeros);
                }
                if (needSfx) s_counterReadAge = 0;
            }
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        }
        typeMask |= s_stickyTypes;
    }
    drawTypeMask_ = typeMask ? typeMask : 0u;
    // 与上方 CS csRange 同一套上界 (无烟花时低索引密集)
    {
        int emCap = 0;
        bool sparseOk = true;
        for (const auto& em : emitters_) {
            if (em.type >= ParticleType::Count) continue;
            emCap += std::max(em.maxParticles, 0);
            if (em.type == ParticleType::Firework && em.emitRate > 0.0f)
                sparseOk = false;
        }
        if ((typeMask & (1u << 13)) != 0)
            sparseOk = false;
        int alive = std::max(stats_.activeParticles, 0);
        int need = std::max(emCap, alive) * 2 + 256;
        if (need < 512) need = 512;
        if (!sparseOk || need > maxParticles_)
            need = maxParticles_;
        renderInstanceCount_ = need;
    }

    glUseProgram(0);
}

void ParticleSystem::ensureRainProgram() {
    if (rainProgram_) return;
    rainProgram_ = glShaderCache::buildProgramVSFS("particle_rain", kVS_FullscreenRain, kFS_FullscreenRain);
    dbgPrint("[particles] rain program: %d\n", (int)rainProgram_);
}

void ParticleSystem::ensureRainShader() { ensureRainProgram(); }

float ParticleSystem::queryRainIntensity() const {
    float inten = 0.0f, fall = 0.0f, opac = 0.0f, wf = 0.0f, dens = 0.0f, streak = 0.0f, splash = 0.0f;
    queryRainDrawParams(inten, fall, opac, wf, dens, streak, splash);
    return inten;
}

void ParticleSystem::queryRainDrawParams(float& intensity, float& fallSpeedPx, float& opacity,
                                         float& windFactor, float& density, float& streak,
                                         float& splash) const {
    float rate = 0.0f;
    float alphaSum = 0.0f;
    float densSum = 0.0f;
    float streakSum = 0.0f;
    float splashSum = 0.0f;
    float speedSum = 0.0f;
    float windSum = 0.0f;
    int n = 0;
    TypeParams rainDef = getDefaultParams(ParticleType::Rain);
    for (const auto& e : emitters_) {
        if ((int)e.type != 7 || e.emitRate <= 0.0f) continue;
        rate += e.emitRate;
        alphaSum += std::clamp(e.colorAlpha, 0.0f, 1.0f);
        densSum += e.vfxA;
        streakSum += e.vfxB;
        splashSum += e.vfxC;
        float sp = (e.speedOverride >= 0.0f) ? e.speedOverride : rainDef.speedBase;
        speedSum += sp;
        float wf = (e.windFactorOverride >= 0.0f) ? e.windFactorOverride : rainDef.windFactor;
        windSum += wf;
        n++;
    }
    if (n <= 0) {
        bool sticky = (lastInjectType_ == 7 || (drawTypeMask_ & (1u << 7)) != 0);
        intensity = sticky ? 1.0f : 0.0f;
        fallSpeedPx = rainDef.speedBase;
        opacity = sticky ? 1.0f : 0.0f;
        windFactor = rainDef.windFactor;
        // 允许 0: 禁止用 >0.01 回落默认, 否则面板拉到 0 仍可见
        if (typeVfx_[7][3] >= 0.5f) {
            density = typeVfx_[7][0];
            streak = typeVfx_[7][1];
            splash = typeVfx_[7][2];
        } else {
            density = 0.85f;
            streak = 0.70f;
            splash = 0.65f;
        }
        return;
    }
    intensity = std::clamp(rate / 40.0f, 0.35f, 2.2f);
    fallSpeedPx = std::clamp(speedSum / (float)n, 40.0f, 1200.0f);
    opacity = std::clamp(alphaSum / (float)n, 0.05f, 1.0f);
    windFactor = std::clamp(windSum / (float)n, 0.0f, 15.0f);
    density = std::clamp(densSum / (float)n, 0.0f, 1.5f);
    streak = std::clamp(streakSum / (float)n, 0.0f, 1.5f);
    splash = std::clamp(splashSum / (float)n, 0.0f, 1.5f);
}

void ParticleSystem::clearGroundMask() {
    groundMaskActive_ = false;
    groundMaskCpu_.clear();
    groundMaskRes_ = 0;
    groundMaskDirty_ = true; // flush 时删 GL 纹理
}

void ParticleSystem::clearWaterMask() {
    waterMaskActive_ = false;
    waterMaskCpu_.clear();
    waterMaskRes_ = 0;
    waterMaskDirty_ = true;
}

void ParticleSystem::setGroundMask(const uint8_t* r8, int res,
                                   float centerX, float centerY, float dispW, float dispH,
                                   float cosR, float sinR, bool uvLocal) {
    if (!r8 || res < 8) {
        clearGroundMask();
        return;
    }
    // 变换每帧更新; 像素仅变化时拷贝/标记脏 (避免显示后每帧 GL 上传卡顿)
    groundMaskCenterX_ = centerX;
    groundMaskCenterY_ = centerY;
    groundMaskDispW_ = dispW > 1.0f ? dispW : 1.0f;
    groundMaskDispH_ = dispH > 1.0f ? dispH : 1.0f;
    groundMaskCosR_ = cosR;
    groundMaskSinR_ = sinR;
    maskUvLocal_ = uvLocal;
    size_t n = (size_t)res * (size_t)res;
    bool same = groundMaskActive_ && groundMaskRes_ == res &&
                groundMaskCpu_.size() == n &&
                std::memcmp(groundMaskCpu_.data(), r8, n) == 0;
    if (!same) {
        groundMaskCpu_.assign(r8, r8 + n);
        groundMaskRes_ = res;
        groundMaskDirty_ = true;
    }
    groundMaskActive_ = true;
}

void ParticleSystem::setWaterMask(const uint8_t* r8, int res,
                                  float centerX, float centerY, float dispW, float dispH,
                                  float cosR, float sinR, bool uvLocal) {
    if (!r8 || res < 8) {
        clearWaterMask();
        return;
    }
    waterMaskCenterX_ = centerX;
    waterMaskCenterY_ = centerY;
    waterMaskDispW_ = dispW > 1.0f ? dispW : 1.0f;
    waterMaskDispH_ = dispH > 1.0f ? dispH : 1.0f;
    waterMaskCosR_ = cosR;
    waterMaskSinR_ = sinR;
    maskUvLocal_ = uvLocal;
    size_t n = (size_t)res * (size_t)res;
    bool same = waterMaskActive_ && waterMaskRes_ == res &&
                waterMaskCpu_.size() == n &&
                std::memcmp(waterMaskCpu_.data(), r8, n) == 0;
    if (!same) {
        waterMaskCpu_.assign(r8, r8 + n);
        waterMaskRes_ = res;
        waterMaskDirty_ = true;
    }
    waterMaskActive_ = true;
}

void ParticleSystem::clearAtmosMask() {
    atmosMaskMode_ = 0;
    atmosMaskCpu_.clear();
    atmosMaskCpuRes_ = 0;
    atmosMaskDirty_ = true; // flush 时删 GL 纹理
}

void ParticleSystem::setAtmosMask(const uint8_t* r8, int res, int mode,
                                  float centerX, float centerY, float dispW, float dispH,
                                  float cosR, float sinR, bool uvLocal) {
    if (!r8 || res < 8 || mode <= 0) {
        clearAtmosMask();
        return;
    }
    atmosMaskCenterX_ = centerX;
    atmosMaskCenterY_ = centerY;
    atmosMaskDispW_ = dispW > 1.0f ? dispW : 1.0f;
    atmosMaskDispH_ = dispH > 1.0f ? dispH : 1.0f;
    atmosMaskCosR_ = cosR;
    atmosMaskSinR_ = sinR;
    maskUvLocal_ = uvLocal;
    size_t n = (size_t)res * (size_t)res;
    bool same = atmosMaskMode_ == mode && atmosMaskCpuRes_ == res &&
                atmosMaskCpu_.size() == n &&
                std::memcmp(atmosMaskCpu_.data(), r8, n) == 0;
    if (!same) {
        atmosMaskCpu_.assign(r8, r8 + n);
        atmosMaskCpuRes_ = res;
        atmosMaskDirty_ = true;
    }
    atmosMaskMode_ = mode;
}

void ParticleSystem::flushMaskTextures() {
#ifndef GL_R8
#define GL_R8 0x8229
#endif
#ifndef GL_RED
#define GL_RED 0x1903
#endif
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    if (!groundMaskActive_ || groundMaskCpu_.empty() || groundMaskRes_ < 1) {
        if (groundMaskTex_) {
            glDeleteTextures(1, &groundMaskTex_);
            groundMaskTex_ = 0;
        }
        groundMaskDirty_ = false;
    } else if (groundMaskDirty_) {
        if (!groundMaskTex_) {
            glGenTextures(1, &groundMaskTex_);
            glBindTexture(GL_TEXTURE_2D, groundMaskTex_);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, groundMaskRes_, groundMaskRes_, 0,
                         GL_RED, GL_UNSIGNED_BYTE, groundMaskCpu_.data());
        } else {
            glBindTexture(GL_TEXTURE_2D, groundMaskTex_);
            // res 变化时重建
            glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, groundMaskRes_, groundMaskRes_, 0,
                         GL_RED, GL_UNSIGNED_BYTE, groundMaskCpu_.data());
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        groundMaskDirty_ = false;
    }

    if (!waterMaskActive_ || waterMaskCpu_.empty() || waterMaskRes_ < 1) {
        if (waterMaskTex_) {
            glDeleteTextures(1, &waterMaskTex_);
            waterMaskTex_ = 0;
        }
        waterMaskDirty_ = false;
    } else if (waterMaskDirty_) {
        if (!waterMaskTex_) {
            glGenTextures(1, &waterMaskTex_);
            glBindTexture(GL_TEXTURE_2D, waterMaskTex_);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, waterMaskRes_, waterMaskRes_, 0,
                         GL_RED, GL_UNSIGNED_BYTE, waterMaskCpu_.data());
        } else {
            glBindTexture(GL_TEXTURE_2D, waterMaskTex_);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, waterMaskRes_, waterMaskRes_, 0,
                         GL_RED, GL_UNSIGNED_BYTE, waterMaskCpu_.data());
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        waterMaskDirty_ = false;
    }

    if (atmosMaskMode_ <= 0 || atmosMaskCpu_.empty() || atmosMaskCpuRes_ < 1) {
        if (atmosMaskTex_) {
            glDeleteTextures(1, &atmosMaskTex_);
            atmosMaskTex_ = 0;
        }
        atmosMaskRes_ = 0;
        atmosMaskDirty_ = false;
    } else if (atmosMaskDirty_) {
        if (!atmosMaskTex_ || atmosMaskRes_ != atmosMaskCpuRes_) {
            if (atmosMaskTex_) {
                glDeleteTextures(1, &atmosMaskTex_);
                atmosMaskTex_ = 0;
            }
            glGenTextures(1, &atmosMaskTex_);
            glBindTexture(GL_TEXTURE_2D, atmosMaskTex_);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, atmosMaskCpuRes_, atmosMaskCpuRes_, 0,
                         GL_RED, GL_UNSIGNED_BYTE, atmosMaskCpu_.data());
            atmosMaskRes_ = atmosMaskCpuRes_;
        } else {
            glBindTexture(GL_TEXTURE_2D, atmosMaskTex_);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, atmosMaskCpuRes_, atmosMaskCpuRes_,
                            GL_RED, GL_UNSIGNED_BYTE, atmosMaskCpu_.data());
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        atmosMaskDirty_ = false;
    }
}

void ParticleSystem::bindMaskUvUniforms(uint32_t program) {
    if (!program) return;
    GLint loc = myGetUniformLocation(program, "uMaskUvLocal");
    if (loc >= 0) myUniform1i(loc, maskUvLocal_ ? 1 : 0);
}

void ParticleSystem::bindAtmosMaskUniforms(uint32_t program, int texUnit) {
    if (!program) return;
    flushMaskTextures();
    bindMaskUvUniforms(program);
    GLint loc = myGetUniformLocation(program, "uAtmosMask");
    if (loc >= 0) myUniform1i(loc, texUnit);
    loc = myGetUniformLocation(program, "uAtmosMode");
    if (loc >= 0) myUniform1i(loc, atmosMaskMode_);
    loc = myGetUniformLocation(program, "uAtmosCenter");
    if (loc >= 0) myUniform2f(loc, atmosMaskCenterX_, atmosMaskCenterY_);
    loc = myGetUniformLocation(program, "uAtmosDisp");
    if (loc >= 0) myUniform2f(loc, atmosMaskDispW_, atmosMaskDispH_);
    loc = myGetUniformLocation(program, "uAtmosCosSin");
    if (loc >= 0) myUniform2f(loc, atmosMaskCosR_, atmosMaskSinR_);
    glActiveTexture(GL_TEXTURE0 + texUnit);
    if (atmosMaskMode_ > 0 && atmosMaskTex_)
        glBindTexture(GL_TEXTURE_2D, atmosMaskTex_);
    else
        glBindTexture(GL_TEXTURE_2D, 0);
}

void ParticleSystem::drawFullscreenRain(bool testMode) {
    ensureRainProgram();
    if (!rainProgram_ || !gpu_ || !gpu_->dummyVAO) return;
    float inten = 0.0f, fallPx = 500.0f, opac = 1.0f, wF = 0.25f, dens = 0.85f, streak = 0.7f, splash = 0.65f;
    queryRainDrawParams(inten, fallPx, opac, wF, dens, streak, splash);
    if (testMode) {
        inten = 1.0f;
        opac = 1.0f;
        dens = 0.85f;
    }
    glUseProgram(rainProgram_);
    GLint loc = myGetUniformLocation(rainProgram_, "uScreenSize");
    if (loc >= 0) myUniform2f(loc, (float)screenW_, (float)screenH_);
    loc = myGetUniformLocation(rainProgram_, "uTime");
    if (loc >= 0) myUniform1f(loc, env_.time);
    loc = myGetUniformLocation(rainProgram_, "uIntensity");
    if (loc >= 0) myUniform1f(loc, inten);
    loc = myGetUniformLocation(rainProgram_, "uWind");
    if (loc >= 0) myUniform2f(loc, env_.windBaseX, env_.windBaseY);
    loc = myGetUniformLocation(rainProgram_, "uWindFactor");
    if (loc >= 0) myUniform1f(loc, wF);
    loc = myGetUniformLocation(rainProgram_, "uFallSpeed");
    if (loc >= 0) myUniform1f(loc, fallPx);
    loc = myGetUniformLocation(rainProgram_, "uOpacity");
    if (loc >= 0) myUniform1f(loc, opac);
    loc = myGetUniformLocation(rainProgram_, "uDensity");
    if (loc >= 0) myUniform1f(loc, dens);
    loc = myGetUniformLocation(rainProgram_, "uStreak");
    if (loc >= 0) myUniform1f(loc, streak);
    loc = myGetUniformLocation(rainProgram_, "uSplash");
    // 直接用发射器「水花强度」, 允许 0; 禁止回落到 0.65
    if (loc >= 0) myUniform1f(loc, splash);
    loc = myGetUniformLocation(rainProgram_, "uTestMode");
    if (loc >= 0) myUniform1i(loc, testMode ? 1 : 0);
    // 非随机模型: 雨帘用自定义色 (参考树叶)
    {
        float rR = 0.72f, rG = 0.80f, rB = 0.90f;
        int useCustom = 0;
        for (const auto& e : emitters_) {
            if ((int)e.type != 7 || e.emitRate <= 0.0f) continue;
            if (e.textureIndex < 0 || e.colorHue < 0.0f) continue;
            float hue = e.colorHue;
            float sat = e.colorSaturation >= 0.0f ? e.colorSaturation : 0.45f;
            float lit = e.colorLightness >= 0.0f ? e.colorLightness : 0.55f;
            // 简易 HSL→RGB (与 shader hsl2rgb 一致: h∈[0,1], l,s)
            float h = std::fmod(hue, 360.0f) / 360.0f;
            if (h < 0.0f) h += 1.0f;
            float C = (1.0f - std::fabs(2.0f * lit - 1.0f)) * sat;
            float X = C * (1.0f - std::fabs(std::fmod(h * 6.0f, 2.0f) - 1.0f));
            float M = lit - C * 0.5f;
            float rr = 0, gg = 0, bb = 0;
            float H6 = h * 6.0f;
            if (H6 < 1.0f)      { rr = C; gg = X; bb = 0; }
            else if (H6 < 2.0f) { rr = X; gg = C; bb = 0; }
            else if (H6 < 3.0f) { rr = 0; gg = C; bb = X; }
            else if (H6 < 4.0f) { rr = 0; gg = X; bb = C; }
            else if (H6 < 5.0f) { rr = X; gg = 0; bb = C; }
            else                { rr = C; gg = 0; bb = X; }
            float boost = 1.0f + lit * 0.5f;
            rR = (rr + M) * boost; rG = (gg + M) * boost; rB = (bb + M) * boost;
            useCustom = 1;
            break;
        }
        loc = myGetUniformLocation(rainProgram_, "uRainColor");
        if (loc >= 0) myUniform3f(loc, rR, rG, rB);
        loc = myGetUniformLocation(rainProgram_, "uUseCustomColor");
        if (loc >= 0) myUniform1i(loc, useCustom);
    }
    // 场景背景 → 落地水花真折射
    glActiveTexture(GL_TEXTURE0 + 1);
    if (collisionTexture_) glBindTexture(GL_TEXTURE_2D, collisionTexture_);
    else glBindTexture(GL_TEXTURE_2D, 0);
    loc = myGetUniformLocation(rainProgram_, "uSceneTex");
    if (loc >= 0) myUniform1i(loc, 1);
    loc = myGetUniformLocation(rainProgram_, "uHasScene");
    // 仅真实上传的场景图启用暗部过滤 (空黑纹理不算)
    if (loc >= 0) myUniform1i(loc, (collisionTexture_ && hasSceneBg_) ? 1 : 0);
    // 地面/atmos mask 纹理须在粒子 GL 上下文上传后再绑定
    flushMaskTextures();
    // 地面 mask → 落地水花/水波落点
    glActiveTexture(GL_TEXTURE0 + 2);
    if (groundMaskActive_ && groundMaskTex_) glBindTexture(GL_TEXTURE_2D, groundMaskTex_);
    else glBindTexture(GL_TEXTURE_2D, 0);
    loc = myGetUniformLocation(rainProgram_, "uGroundMask");
    if (loc >= 0) myUniform1i(loc, 2);
    loc = myGetUniformLocation(rainProgram_, "uUseGroundMask");
    if (loc >= 0) myUniform1i(loc, (groundMaskActive_ && groundMaskTex_) ? 1 : 0);
    loc = myGetUniformLocation(rainProgram_, "uImgCenter");
    if (loc >= 0) myUniform2f(loc, groundMaskCenterX_, groundMaskCenterY_);
    loc = myGetUniformLocation(rainProgram_, "uImgDisp");
    if (loc >= 0) myUniform2f(loc, groundMaskDispW_, groundMaskDispH_);
    loc = myGetUniformLocation(rainProgram_, "uImgCosSin");
    if (loc >= 0) myUniform2f(loc, groundMaskCosR_, groundMaskSinR_);
    // 水面 mask → 假水花避开 (DX 真水波区域)
    glActiveTexture(GL_TEXTURE0 + 4);
    if (waterMaskActive_ && waterMaskTex_) glBindTexture(GL_TEXTURE_2D, waterMaskTex_);
    else glBindTexture(GL_TEXTURE_2D, 0);
    loc = myGetUniformLocation(rainProgram_, "uWaterMask");
    if (loc >= 0) myUniform1i(loc, 4);
    loc = myGetUniformLocation(rainProgram_, "uUseWaterMask");
    if (loc >= 0) myUniform1i(loc, (waterMaskActive_ && waterMaskTex_) ? 1 : 0);
    loc = myGetUniformLocation(rainProgram_, "uWaterCenter");
    if (loc >= 0) myUniform2f(loc, waterMaskCenterX_, waterMaskCenterY_);
    loc = myGetUniformLocation(rainProgram_, "uWaterDisp");
    if (loc >= 0) myUniform2f(loc, waterMaskDispW_, waterMaskDispH_);
    loc = myGetUniformLocation(rainProgram_, "uWaterCosSin");
    if (loc >= 0) myUniform2f(loc, waterMaskCosR_, waterMaskSinR_);
    bindMaskUvUniforms(rainProgram_);
    bindAtmosMaskUniforms(rainProgram_, 3);
    glActiveTexture(GL_TEXTURE0);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    myBindVertexArray(gpu_->dummyVAO);
    myDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
    myBindVertexArray(0);
}

void ParticleSystem::destroyRippleSim() {
    if (rippleDropProgram_) { glDeleteProgram(rippleDropProgram_); rippleDropProgram_ = 0; }
    if (rippleUpdateProgram_) { glDeleteProgram(rippleUpdateProgram_); rippleUpdateProgram_ = 0; }
    if (rippleRenderProgram_) { glDeleteProgram(rippleRenderProgram_); rippleRenderProgram_ = 0; }
    if (rippleTex_[0] || rippleTex_[1]) {
        GLuint tex[2] = { rippleTex_[0], rippleTex_[1] };
        glDeleteTextures(2, tex);
        rippleTex_[0] = rippleTex_[1] = 0;
    }
    if ((rippleFbo_[0] || rippleFbo_[1]) && myDeleteFramebuffers) {
        GLuint fbo[2] = { rippleFbo_[0], rippleFbo_[1] };
        myDeleteFramebuffers(2, fbo);
        rippleFbo_[0] = rippleFbo_[1] = 0;
    }
    rippleSimReady_ = false;
    rippleDropAccum_ = 0.0f;
    rippleWrite_ = 0;
    rippleRead_ = 1;
}

void ParticleSystem::ensureRippleSim() {
    // 生产全图水波走 DX11 dx11_ripples (扭曲场景 RT), 不再在粒子 GL FBO 上跑高度场盖层。
    // auto-test/renderOnly 若仍调用 drawFullscreenRipples, 会因未就绪而直接跳过。
    rippleSimReady_ = false;
}

bool ParticleSystem::queryRippleActive() const {
    // 仅「水波」发射器激活时才画 — 禁止误伤柔体/其它粒子
    if ((drawTypeMask_ & (1u << 15)) != 0) return true;
    for (const auto& e : emitters_) {
        if (e.type == ParticleType::Ripple && e.emitRate > 0.0f)
            return true;
    }
    return lastInjectType_ == 15;
}

void ParticleSystem::queryRippleDrawParams(float& dropRate, float& strength, float& perturbance,
                                           float& radiusPx) const {
    // jquery.ripples DEFAULTS: dropRadius=20, perturbance=0.03
    // mousemove strength=0.01, mousedown=0.14
    // UI: vfxA=水面远近, vfxB=折射幅度, vfxC=涟漪强度
    float rateSum = 0.0f, aSum = 0.0f, bSum = 0.0f, cSum = 0.0f;
    int n = 0;
    for (const auto& e : emitters_) {
        if (e.type != ParticleType::Ripple && e.type != ParticleType::Splash) continue;
        if (e.emitRate <= 0.0f) continue;
        rateSum += e.emitRate;
        aSum += e.vfxA; bSum += e.vfxB; cSum += e.vfxC;
        n++;
    }
    float va = 0.30f, vb = 0.30f, vc = 0.30f;
    if (n > 0) {
        dropRate = std::clamp(rateSum / (float)n, 1.0f, 80.0f);
        va = aSum / (float)n; vb = bSum / (float)n; vc = cSum / (float)n;
    } else if (typeVfx_[15][3] >= 0.5f) {
        dropRate = 12.0f;
        va = typeVfx_[15][0]; vb = typeVfx_[15][1]; vc = typeVfx_[15][2];
    } else {
        getDefaultVfx(ParticleType::Ripple, va, vb, vc);
        dropRate = 12.0f;
    }
    float a01 = std::clamp(va / 1.5f, 0.0f, 1.0f);
    float b01 = std::clamp(vb / 1.5f, 0.0f, 1.0f);
    float c01 = std::clamp(vc / 1.5f, 0.0f, 1.0f);
    auto lerp = [](float a, float b, float t) { return a + (b - a) * t; };
    radiusPx = lerp(12.0f, 36.0f, a01);          // 默认 ~20
    perturbance = lerp(0.01f, 0.06f, b01);       // 默认 ~0.03
    strength = lerp(0.5f, 2.0f, c01);            // 鼠标落点强度倍率
}

// 忠实移植 Ripples.prototype.drop(x, y, radius, strength)
void ParticleSystem::rippleDrop(float x, float y, float elW, float elH,
                                float radiusPx, float strength) {
    if (!rippleSimReady_ || !gpu_ || !gpu_->dummyVAO) return;
    if (elW < 1.0f || elH < 1.0f) return;

    const float longestSide = std::max(elW, elH);
    const float radius = radiusPx / longestSide;
    // dropPosition = [(2*x - elW)/L, (elH - 2*y)/L]  — y 原点在元素顶部
    const float cx = (2.0f * x - elW) / longestSide;
    const float cy = (elH - 2.0f * y) / longestSide;

    GLint prevFbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    GLint prevVp[4] = {};
    glGetIntegerv(GL_VIEWPORT, prevVp);

    myBindFramebuffer(GL_FRAMEBUFFER, rippleFbo_[rippleWrite_]);
    glViewport(0, 0, rippleResolution_, rippleResolution_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, rippleTex_[rippleRead_]);
    glUseProgram(rippleDropProgram_);
    GLint loc = myGetUniformLocation(rippleDropProgram_, "texture0");
    if (loc >= 0) myUniform1i(loc, 0);
    loc = myGetUniformLocation(rippleDropProgram_, "center");
    if (loc >= 0) myUniform2f(loc, cx, cy);
    loc = myGetUniformLocation(rippleDropProgram_, "radius");
    if (loc >= 0) myUniform1f(loc, radius);
    loc = myGetUniformLocation(rippleDropProgram_, "strength");
    if (loc >= 0) myUniform1f(loc, strength);
    myBindVertexArray(gpu_->dummyVAO);
    myDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
    myBindVertexArray(0);
    // swapBufferIndices
    std::swap(rippleWrite_, rippleRead_);

    myBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prevFbo);
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
}

void ParticleSystem::rippleUpdateSim() {
    if (!rippleSimReady_ || !gpu_ || !gpu_->dummyVAO) return;
    GLint prevFbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    GLint prevVp[4] = {};
    glGetIntegerv(GL_VIEWPORT, prevVp);

    const float delta = 1.0f / (float)rippleResolution_;
    myBindFramebuffer(GL_FRAMEBUFFER, rippleFbo_[rippleWrite_]);
    glViewport(0, 0, rippleResolution_, rippleResolution_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, rippleTex_[rippleRead_]);
    glUseProgram(rippleUpdateProgram_);
    GLint loc = myGetUniformLocation(rippleUpdateProgram_, "texture0");
    if (loc >= 0) myUniform1i(loc, 0);
    loc = myGetUniformLocation(rippleUpdateProgram_, "delta");
    if (loc >= 0) myUniform2f(loc, delta, delta);
    myBindVertexArray(gpu_->dummyVAO);
    myDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
    myBindVertexArray(0);
    std::swap(rippleWrite_, rippleRead_);

    myBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prevFbo);
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
}

void ParticleSystem::setRipplePointer(float x, float y, bool inside, bool buttonDown) {
    ripplePtrX_ = x;
    ripplePtrY_ = y;
    ripplePtrInside_ = inside;
    ripplePtrDown_ = buttonDown;
}

void ParticleSystem::drawFullscreenRipples(bool testMode) {
    ensureRippleSim();
    if (!rippleSimReady_ || !gpu_ || !gpu_->dummyVAO) return;

    // 无场景图: 绝不画 (避免黑不透明盖住柔体/布料/其它粒子)
    if (!testMode && !(collisionTexture_ && hasSceneBg_)) return;

    float elW = (float)screenW_, elH = (float)screenH_;

    float dropRate = 12.0f, strength = 1.0f, perturbance = 0.03f, radiusPx = 20.0f;
    queryRippleDrawParams(dropRate, strength, perturbance, radiusPx);

    GLint prevFbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    GLint prevVp[4] = {};
    glGetIntegerv(GL_VIEWPORT, prevVp);
    GLint prevProg = 0;
    glGetIntegerv(0x8B8D /*GL_CURRENT_PROGRAM*/, &prevProg);
    GLint prevActiveTex = 0;
    glGetIntegerv(0x84E0 /*GL_ACTIVE_TEXTURE*/, &prevActiveTex);

    if (testMode) {
        strength = 1.0f;
        perturbance = 0.03f;
        radiusPx = 20.0f;
        rippleDrop(elW * 0.50f, elH * 0.50f, elW, elH, radiusPx, 0.14f);
        rippleDrop(elW * 0.35f, elH * 0.40f, elW, elH, radiusPx * 0.8f, 0.01f);
        rippleDrop(elW * 0.65f, elH * 0.55f, elW, elH, radiusPx * 1.2f, 0.01f);
        for (int i = 0; i < 12; i++) rippleUpdateSim();
    } else {
        // jquery.ripples interactive: 鼠标轨迹
        if (ripplePtrInside_ && ripplePtrX_ >= 0.0f && ripplePtrY_ >= 0.0f) {
            const bool moved = (ripplePrevX_ < 0.0f) ||
                (std::fabs(ripplePtrX_ - ripplePrevX_) + std::fabs(ripplePtrY_ - ripplePrevY_) > 0.5f);
            if (ripplePtrDown_ && !ripplePrevDown_) {
                rippleDrop(ripplePtrX_, ripplePtrY_, elW, elH, radiusPx * 1.5f, 0.14f * strength);
            } else if (moved) {
                rippleDrop(ripplePtrX_, ripplePtrY_, elW, elH, radiusPx, 0.01f * strength);
            }
        }
        ripplePrevX_ = ripplePtrX_;
        ripplePrevY_ = ripplePtrY_;
        ripplePrevDown_ = ripplePtrDown_;
        rippleUpdateSim();
    }

    // 回到调用方 FBO/视口 (粒子 overlay), 再画折射层
    myBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prevFbo);
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);

    const float maxSide = std::max(elW, elH);
    const float containerRatio[2] = { elW / maxSide, elH / maxSide };
    const float delta = 1.0f / (float)rippleResolution_;

    glUseProgram(rippleRenderProgram_);
    GLint loc = myGetUniformLocation(rippleRenderProgram_, "containerRatio");
    if (loc >= 0) myUniform2f(loc, containerRatio[0], containerRatio[1]);
    loc = myGetUniformLocation(rippleRenderProgram_, "delta");
    if (loc >= 0) myUniform2f(loc, delta, delta);
    loc = myGetUniformLocation(rippleRenderProgram_, "perturbance");
    if (loc >= 0) myUniform1f(loc, perturbance);
    loc = myGetUniformLocation(rippleRenderProgram_, "uHasScene");
    if (loc >= 0) myUniform1i(loc, (collisionTexture_ && hasSceneBg_) ? 1 : (testMode && collisionTexture_ ? 1 : 0));

    glActiveTexture(GL_TEXTURE0);
    if (collisionTexture_) glBindTexture(GL_TEXTURE_2D, collisionTexture_);
    else glBindTexture(GL_TEXTURE_2D, 0);
    loc = myGetUniformLocation(rippleRenderProgram_, "samplerBackground");
    if (loc >= 0) myUniform1i(loc, 0);

    glActiveTexture(GL_TEXTURE0 + 1);
    glBindTexture(GL_TEXTURE_2D, rippleTex_[rippleRead_]);
    loc = myGetUniformLocation(rippleRenderProgram_, "samplerRipples");
    if (loc >= 0) myUniform1i(loc, 1);
    glActiveTexture(GL_TEXTURE0);

    glEnable(GL_BLEND);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    myBindVertexArray(gpu_->dummyVAO);
    myDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
    myBindVertexArray(0);

    // 恢复纹理单元, 避免污染后续 mesh/柔体无关但同 GL 上下文的粒子 pass
    glActiveTexture(GL_TEXTURE0 + 1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture((GLenum)prevActiveTex);
    if (prevProg) glUseProgram((GLuint)prevProg);
}

void ParticleSystem::render(uint32_t textureAtlas) {
    if (!initialized_ || !gpu_) return;

    // 确保compute shader写入对vertex shader可见
    myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

    // 曲线 mask 纹理必须在本 GL 上下文上传
    flushMaskTextures();

    // 设置渲染状态
    glViewport(0, 0, screenW_, screenH_);
    glEnable(GL_BLEND);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_DEPTH_TEST);
    if (myDepthFunc) myDepthFunc(GL_LEQUAL);
    if (myDepthMask) myDepthMask(GL_FALSE); // 透明粒子不写深度, 仅测试
    glDisable(GL_CULL_FACE); // 确保双面渲染

    GLint loc;
    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textureAtlas);

    // ===== Pass 0: 全屏程序化雨丝 (零 mesh, 含配套水花/水波) =====
    if ((drawTypeMask_ & (1u << 7)) != 0)
        drawFullscreenRain(false);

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
        loc = myGetUniformLocation(meshProgram_, "uViewAngle");
        if (loc >= 0) myUniform1f(loc, viewAngle_);
        loc = myGetUniformLocation(meshProgram_, "uTypeVfx[0]");
        if (loc >= 0) myUniform4fv(loc, 16, &typeVfx_[0][0]);
        {
            float gr = 0.2196f, gg = 0.7412f, gb = 0.9725f;
            for (auto& em : emitters_) {
                if (em.type != ParticleType::Lightning) continue;
                gr = em.glowR; gg = em.glowG; gb = em.glowB;
                break;
            }
            loc = myGetUniformLocation(meshProgram_, "uLtGlow");
            if (loc >= 0) myUniform3f(loc, gr, gg, gb);
        }
        // 方向光照 (棉花白云后处理用)
        loc = myGetUniformLocation(meshProgram_, "uLightDir");
        if (loc >= 0) myUniform3f(loc, lightDirRoll_, lightDirPitch_, lightDirStr_);
        // 场景背景 → 水花/水波屏幕空间折射
        glActiveTexture(GL_TEXTURE0 + 1);
        if (collisionTexture_) glBindTexture(GL_TEXTURE_2D, collisionTexture_);
        else glBindTexture(GL_TEXTURE_2D, 0);
        loc = myGetUniformLocation(meshProgram_, "uSceneTex");
        if (loc >= 0) myUniform1i(loc, 1);
        loc = myGetUniformLocation(meshProgram_, "uHasScene");
        if (loc >= 0) myUniform1i(loc, collisionTexture_ ? 1 : 0);
        loc = myGetUniformLocation(meshProgram_, "uSceneUVMode");
        if (loc >= 0) myUniform1i(loc, sceneUVMode_);
        loc = myGetUniformLocation(meshProgram_, "uImgRect");
        if (loc >= 0) myUniform4fv(loc, 1, imgRectFbo_);
        bindAtmosMaskUniforms(meshProgram_, 2);
        glActiveTexture(GL_TEXTURE0);

        myBindVertexArray(gpu_->dummyVAO);
        const uint32_t mask = drawTypeMask_;
        // Pass 1a0: 冰雹不透明写深度 → 立体遮挡 (堵漏缝观感)
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        if (myDepthMask) myDepthMask(GL_TRUE);
        if (meshCounts_[8] > 0 && (mask & (1u << 8)) != 0) {
            loc = myGetUniformLocation(meshProgram_, "uCurrentType");
            myUniform1i(loc, 8);
            myDrawArraysInstanced(GL_TRIANGLES, 0, meshCounts_[8], renderInstanceCount_);
        }
        if (myDepthMask) myDepthMask(GL_FALSE);
        // Pass 1a: 预乘 alpha (含火焰 — 禁止 additive 冲成白桶)
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        for (int t = 0; t < 16; t++) {
            if (meshCounts_[t] <= 0) continue;
            // 雨 mesh discard; 冰雹已单独 pass; 独立水花/水波已改全图高度场
            // 冰雹单独; 雪花/闪电/火焰/烟花走 billboard; 水花/水波全图
            if (t == 6 || t == 8 || t == 9 || t == 10 || t == 13 || t == 14 || t == 15) continue;
            if ((mask & (1u << t)) == 0) continue;
            loc = myGetUniformLocation(meshProgram_, "uCurrentType");
            myUniform1i(loc, t);
            myDrawArraysInstanced(GL_TRIANGLES, 0, meshCounts_[t], renderInstanceCount_);
        }
        // 闪电已改 CS 链式 billboard, 不再画体积 mesh 白盒
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        myBindVertexArray(0);
    }

    // ===== Pass 2: Billboard — Snow/Spark/Firefly/Lightning/Fire/Firework =====
    // Snow: 双面贴图面片; Fire: 椭球体积步进; 禁止 mesh 立方体面片
    const uint32_t bbMask = (1u << 4) | (1u << 5) | (1u << 6) | (1u << 9) | (1u << 10) | (1u << 13);
    const bool needBillboard = (drawTypeMask_ & bbMask) != 0;
    if (needBillboard && gpu_->renderProgram) {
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
        loc = myGetUniformLocation(gpu_->renderProgram, "uViewAngle");
        if (loc >= 0) myUniform1f(loc, viewAngle_);
        loc = myGetUniformLocation(gpu_->renderProgram, "uTypeVfx[0]");
        if (loc >= 0) myUniform4fv(loc, 16, &typeVfx_[0][0]);
        loc = myGetUniformLocation(gpu_->renderProgram, "uEnvWind");
        if (loc >= 0) myUniform2f(loc, env_.windBaseX + env_.breezeWindX, env_.windBaseY + env_.breezeWindY);
        loc = myGetUniformLocation(gpu_->renderProgram, "uFireWindFactor");
        if (loc >= 0) myUniform1f(loc, fireWindFactorFromEmitters(emitters_));
        loc = myGetUniformLocation(gpu_->renderProgram, "uFwTrail");
        if (loc >= 0) myUniform1f(loc, typeVfx_[13][1]);
        // 棉花白云光照方向
        loc = myGetUniformLocation(gpu_->renderProgram, "uLightDir");
        if (loc >= 0) myUniform3f(loc, lightDirRoll_, lightDirPitch_, lightDirStr_);
        {
            // 闪电光晕: 直接用 emitter RGB (禁色相往返)
            float gr = 0.2196f, gg = 0.7412f, gb = 0.9725f;
            for (auto& em : emitters_) {
                if (em.type != ParticleType::Lightning) continue;
                gr = em.glowR; gg = em.glowG; gb = em.glowB;
                break;
            }
            loc = myGetUniformLocation(gpu_->renderProgram, "uLtGlow");
            if (loc >= 0) myUniform3f(loc, gr, gg, gb);
        }
        bindAtmosMaskUniforms(gpu_->renderProgram, 2);
        glActiveTexture(GL_TEXTURE0);

        // Pass 2a: 非发光 billboard
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        myBindVertexArray(gpu_->dummyVAO);
        myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, renderInstanceCount_);
        myBindVertexArray(0);

        // Pass 2b: 发光 billboard additive
        loc = myGetUniformLocation(gpu_->renderProgram, "uSkipMeshTypes");
        myUniform1i(loc, 2);
        myBlendFunc(GL_SRC_ALPHA, GL_ONE);
        myBindVertexArray(gpu_->dummyVAO);
        myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, renderInstanceCount_);
        myBindVertexArray(0);
    }

    // 轻量诊断: 每120帧输出一次渲染状态
    static int s_renderDiagCounter = 0;
    s_renderDiagCounter++;
    if (s_renderDiagCounter % 120 == 0) {
        GLenum err = glGetError();
        dbgPrint("[particle_render] tex=%d screen=%dx%d maxP=%d mask=0x%x atlas=%d glErr=0x%x\n",
                 textureAtlas, screenW_, screenH_, maxParticles_, (unsigned)drawTypeMask_,
                 atlasCount_, err);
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
    lastInjectType_ = type;
    // Particle布局: 6×vec4 = 24 floats = 96 bytes
    //   posSize    xyz=3D pos, w=size
    //   velLife    xyz=3D vel, w=life
    //   rotation   x=roll, y=pitch, z=initLife, w=rollVel
    //   angVel     x=pitchVel, y=seed, z=flatness, w=yawVel
    //   typeColor  x=type, y=texIdx, z=hue, w=lightness
    //   extra      x=alpha, yzw=unused
    float particle[24] = {};
    particle[0] = 0.0f;       // pos.x = 屏幕中心
    particle[1] = 0.0f;       // pos.y = 屏幕中心
    particle[2] = posZ;       // pos.z
    particle[3] = size;       // size
    // 体积特效注入成熟态 (中段寿命), 避免出生帧/死亡帧糊弄验收与观感
    float initLife = 100.0f;
    float age01 = 0.0f;
    float velX = 0.0f, velY = 0.0f, velZ = 0.0f;
    if (type == 7) { velY = -180.0f; initLife = 2.0f; age01 = 0.25f; }
    else if (type == 9) { initLife = 0.28f; age01 = 0.15f; }
    else if (type == 10) { velY = 40.0f; initLife = 1.2f; age01 = 0.4f; }
    else if (type == 11 || type == 12) { velY = 10.0f; initLife = 1.2f; age01 = 0.42f; }
    else if (type == 14) { initLife = 0.45f; age01 = 0.4f; }
    else if (type == 15) { initLife = 0.7f; age01 = 0.45f; }
    else if (type == 6 || type == 8) { initLife = 2.0f; age01 = 0.3f; }
    particle[4] = velX;
    particle[5] = velY;
    particle[6] = velZ;
    particle[7] = initLife * (1.0f - age01); // remaining life
    particle[8] = 0.0f;       // roll = 0 (正面朝向)
    particle[9] = 0.0f;       // pitch = 0 (正面朝向)
    particle[10] = initLife;
    particle[11] = 0.0f;      // rollVel = 0
    // shapeParam: 叶瓣=aspect; 体积撞击强度; 其他=flatness
    float shapeParam = 0.0f;
    switch (type) {
        case 0: { // Leaf: 根据texIdx查aspect ratio
            float la[10]={0.35f,1.08f,0.40f,1.05f,1.28f,1.05f,1.14f,0.59f,0.55f,0.65f};
            int vi = texIdx; // 0-9 对应10种叶子
            shapeParam = (vi >= 0 && vi < 10) ? la[vi] : 0.55f;
            break;
        }
        case 1: { // Petal
            float pa[12]={1.05f,0.78f,0.78f,0.42f,0.88f,0.18f,0.22f,0.48f,0.68f,1.05f,0.95f,0.82f};
            int vi = texIdx - 10;
            shapeParam = (vi >= 0 && vi < 12) ? pa[vi] : 0.6f;
            break;
        }
        case 2: shapeParam = 0.3f; break;  // Dandelion
        case 3: shapeParam = 1.0f; break;  // Paper
        case 4: shapeParam = 0.0f; break;  // Spark
        case 5: shapeParam = 0.0f; break;  // Firefly
        case 6: shapeParam = 0.9f; break;  // Snow billboard (flat aero)
        case 7: shapeParam = 0.0f; break;  // Rain
        case 8: shapeParam = 0.2f; break;  // Hail
        case 9: shapeParam = 0.0f; break;  // Lightning
        case 10: shapeParam = 0.85f; break; // Fire mature
        case 11: shapeParam = 0.7f; break; // Steam billow
        case 12: shapeParam = 0.75f; break; // Smoke billow
        case 13: shapeParam = 0.0f; break; // Firework
        case 14: shapeParam = 1.1f; break; // Splash impact
        case 15: shapeParam = 1.0f; break; // Ripple impact
    }
    particle[12] = 0.0f;      // pitchVel = 0
    particle[13] = (testSeed_ >= 0) ? (float)testSeed_ : (float)(rand() % 100000); // seed — auto-test固定/运行时随机
    particle[14] = shapeParam; // shapeParam (aspect/flatness)
    particle[15] = 0.0f;      // yawVel
    // hue 编码小数部分为饱和度 (与发射路径一致)
    // hue<0: 随机模型哨兵 → GPU 用贴图经典色
    float sat = 0.8f;
    getDefaultVfx((ParticleType)type, typeVfx_[type][0], typeVfx_[type][1], typeVfx_[type][2]);
    typeVfx_[type][3] = getDefaultParams((ParticleType)type).sizeBase;
    if (type == 6) sat = 0.00f;
    else if (type == 7) sat = 0.04f;
    else if (type == 9) sat = 0.10f;
    else if (type == 10) sat = 0.95f;
    else if (type == 11) sat = 0.04f;
    else if (type == 12) sat = 0.08f;
    else if (type == 4) sat = 0.95f;
    else if (type == 5) sat = 0.95f;
    else if (type == 13) sat = 0.95f;
    particle[16] = (float)type;
    particle[17] = (float)texIdx;
    if (hue < 0.0f) {
        particle[18] = -1.0f; // 随机模型哨兵
        particle[19] = 1.0f;
    } else {
        particle[18] = floorf(hue) + std::min(sat, 0.99f);
        particle[19] = lightness;
    }
    particle[20] = 1.0f;       // extra.x = alpha (默认不透明)
    particle[21] = 0.0f;
    particle[22] = 0.0f;
    // extra.w: 雨相位 / 独立水花=1 / 独立水波=2
    if (type == 14) particle[23] = 1.0f;
    else if (type == 15) particle[23] = 2.0f;
    else particle[23] = 0.0f;

    // 写入粒子0, 其余粒子保持life=0(死亡)
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    // 先清零整个buffer (确保只有1个活跃粒子)
    std::vector<uint8_t> zeroData((size_t)maxParticles_ * PARTICLE_SIZE, 0);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, zeroData.size(), zeroData.data());
    // 写入粒子0
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, PARTICLE_SIZE, particle);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void ParticleSystem::renderOnly(uint32_t textureAtlas) {
    if (!gpu_ || !initialized_) return;

    // 单粒子注入路径: 仅 1 个实例, 避免按满池实例化拖垮 GPU
    renderInstanceCount_ = 1;

    // 无发射器时仍给特效默认值, 避免 uTypeVfx 全 0
    for (int i = 0; i < 16; i++) {
        if (typeVfx_[i][3] < 0.5f) {
            float a, b, c;
            getDefaultVfx((ParticleType)i, a, b, c);
            typeVfx_[i][0] = a; typeVfx_[i][1] = b; typeVfx_[i][2] = c;
            if (i == (int)ParticleType::Lightning)
                typeVfx_[i][3] = getDefaultVfxD(ParticleType::Lightning);
            else
                typeVfx_[i][3] = getDefaultParams((ParticleType)i).sizeBase;
        }
    }

    GLint loc;
    glViewport(0, 0, screenW_, screenH_);
    glEnable(GL_BLEND);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_CULL_FACE);
    glDisable(GL_DEPTH_TEST);
    if (myDepthMask) myDepthMask(GL_FALSE);

    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textureAtlas);

    flushMaskTextures();

    // ===== Pass 0a: 全图水波 (验收/注入) =====
    if (lastInjectType_ == 15 || lastInjectType_ == 14)
        drawFullscreenRipples(true);

    // ===== Pass 0b: 雨 — 纯全屏 FS (验收/注入) =====
    if (lastInjectType_ == 7)
        drawFullscreenRain(true);

    // ===== Pass 1: 3D Mesh (注入类型; 跳过雨/旧水花水波) =====
    if (lastInjectType_ != 7 && lastInjectType_ != 14 && lastInjectType_ != 15) {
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
        loc = myGetUniformLocation(meshProgram_, "uViewAngle");
        if (loc >= 0) myUniform1f(loc, viewAngle_);
        loc = myGetUniformLocation(meshProgram_, "uTypeVfx[0]");
        if (loc >= 0) myUniform4fv(loc, 16, &typeVfx_[0][0]);
        {
            float gr = 0.2196f, gg = 0.7412f, gb = 0.9725f;
            for (auto& em : emitters_) {
                if (em.type != ParticleType::Lightning) continue;
                gr = em.glowR; gg = em.glowG; gb = em.glowB;
                break;
            }
            loc = myGetUniformLocation(meshProgram_, "uLtGlow");
            if (loc >= 0) myUniform3f(loc, gr, gg, gb);
        }
        // 方向光照 (棉花白云后处理用)
        loc = myGetUniformLocation(meshProgram_, "uLightDir");
        if (loc >= 0) myUniform3f(loc, lightDirRoll_, lightDirPitch_, lightDirStr_);
        glActiveTexture(GL_TEXTURE0 + 1);
        if (collisionTexture_) glBindTexture(GL_TEXTURE_2D, collisionTexture_);
        else glBindTexture(GL_TEXTURE_2D, 0);
        loc = myGetUniformLocation(meshProgram_, "uSceneTex");
        if (loc >= 0) myUniform1i(loc, 1);
        loc = myGetUniformLocation(meshProgram_, "uHasScene");
        if (loc >= 0) myUniform1i(loc, collisionTexture_ ? 1 : 0);
        loc = myGetUniformLocation(meshProgram_, "uSceneUVMode");
        if (loc >= 0) myUniform1i(loc, sceneUVMode_);
        loc = myGetUniformLocation(meshProgram_, "uImgRect");
        if (loc >= 0) myUniform4fv(loc, 1, imgRectFbo_);
        bindAtmosMaskUniforms(meshProgram_, 2);
        glActiveTexture(GL_TEXTURE0);
        myBindVertexArray(gpu_->dummyVAO);
        int t0 = (lastInjectType_ >= 0 && lastInjectType_ < 16) ? lastInjectType_ : 0;
        int t1 = (lastInjectType_ >= 0 && lastInjectType_ < 16) ? lastInjectType_ + 1 : 16;
        for (int t = t0; t < t1; t++) {
            if (meshCounts_[t] <= 0) continue;
            // 全类型预乘; 禁闪电 mesh additive 残留
            myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            loc = myGetUniformLocation(meshProgram_, "uCurrentType");
            myUniform1i(loc, t);
            myDrawArraysInstanced(GL_TRIANGLES, 0, meshCounts_[t], renderInstanceCount_);
        }
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        myBindVertexArray(0);
    }
    }

    // ===== Pass 2: Billboard渲染 =====
    glUseProgram(gpu_->renderProgram);
    if (!gpu_->renderProgram) {
        dbgPrint("[particle_render] !!! renderOnly: renderProgram=0 (shader compile failed?)\n");
        return;
    }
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
    loc = myGetUniformLocation(gpu_->renderProgram, "uViewAngle");
    if (loc >= 0) myUniform1f(loc, viewAngle_);
    loc = myGetUniformLocation(gpu_->renderProgram, "uTypeVfx[0]");
    if (loc >= 0) myUniform4fv(loc, 16, &typeVfx_[0][0]);
    loc = myGetUniformLocation(gpu_->renderProgram, "uEnvWind");
    if (loc >= 0) myUniform2f(loc, env_.windBaseX + env_.breezeWindX, env_.windBaseY + env_.breezeWindY);
    loc = myGetUniformLocation(gpu_->renderProgram, "uFireWindFactor");
    if (loc >= 0) myUniform1f(loc, fireWindFactorFromEmitters(emitters_));
    loc = myGetUniformLocation(gpu_->renderProgram, "uFwTrail");
    if (loc >= 0) myUniform1f(loc, typeVfx_[13][1]);
    loc = myGetUniformLocation(gpu_->renderProgram, "uLightDir");
    if (loc >= 0) myUniform3f(loc, lightDirRoll_, lightDirPitch_, lightDirStr_);
    {
        float gr = 0.2196f, gg = 0.7412f, gb = 0.9725f;
        for (auto& em : emitters_) {
            if (em.type != ParticleType::Lightning) continue;
            gr = em.glowR; gg = em.glowG; gb = em.glowB;
            break;
        }
        loc = myGetUniformLocation(gpu_->renderProgram, "uLtGlow");
        if (loc >= 0) myUniform3f(loc, gr, gg, gb);
    }
    bindAtmosMaskUniforms(gpu_->renderProgram, 2);
    glActiveTexture(GL_TEXTURE0);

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
    if (myDepthMask) myDepthMask(GL_TRUE);
    glUseProgram(0);
}

uint32_t ParticleSystem::getParticleSSBO() const {
    if (!gpu_) return 0;
    return gpu_->particleSSBO;
}

int ParticleSystem::readFirstAliveParticle(float out[24], int maxSearch) const {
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
    // Particle layout: 24 floats per particle, life = float[7]
    for (int i = 0; i < mapCount; i++) {
        float life = ptr[i * 24 + 7];
        if (life > 0.0f) {
            memcpy(out, &ptr[i * 24], 96);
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

int ParticleSystem::getParticleSizeStats(float& outMin, float& outMax, float& outAvg) const {
    outMin = 1e9f; outMax = 0; outAvg = 0;
    if (!gpu_ || !initialized_) return 0;
    int cnt = maxParticles_;
    int bytes = cnt * 24 * (int)sizeof(float);
    std::vector<float> buf(cnt * 24, 0.0f);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    bool ok = false;
    if (myGetBufferSubData) {
        myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, bytes, buf.data());
        ok = true;
    } else if (myMapBuffer) {
        float* ptr = (float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
        if (ptr) { memcpy(buf.data(), ptr, bytes); if (myUnmapBuffer) myUnmapBuffer(GL_SHADER_STORAGE_BUFFER); ok = true; }
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (!ok) return 0;
    // Particle layout: 24 floats/particle, life=float[7], size=float[3]
    float sum = 0.0f; int n = 0;
    for (int i = 0; i < cnt; i++) {
        float life = buf[i * 24 + 7];
        if (life > 0.0f) {
            float sz = buf[i * 24 + 3];
            if (sz > 0.0f) {
                if (sz < outMin) outMin = sz;
                if (sz > outMax) outMax = sz;
                sum += sz; n++;
            }
        }
    }
    if (n > 0) outAvg = sum / n;
    else { outMin = 0; outMax = 0; outAvg = 0; }
    return n;
}

} // namespace particles
