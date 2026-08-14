// ============================================================================
// particle_system_opengl.cpp 鈥?绾疓PU绮掑瓙绯荤粺 OpenGL瀹炵幇
//
// 鎶€鏈鐐?
//   1. SSBO瀛樺偍鎵€鏈夌矑瀛愭暟鎹?(浣嶇疆/閫熷害/瀵垮懡/绫诲瀷/棰滆壊)
//   2. Compute Shader骞惰鐗╃悊: 閲嶅姏+椋庡満(Perlin)+闃诲姏+纰版挒
//   3. 绌洪棽鍒楄〃绠＄悊绮掑瓙鍥炴敹 (atomicAdd)
//   4. 瀹炰緥鍖栨覆鏌? 1涓猶uad per particle, billboard鏈濆悜鐩告満
//   5. 绾圭悊鍥鹃泦閲囨牱
// ============================================================================
#include "particle_system.h"
#include "particle_shaders.h"
#include "particle_mesh.h"
#include "particle_textures.h"
#include "firework_sfx.h"
#include "log.h"
#include "fcc_version.h"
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

// GL 4.3+ 鍑芥暟鎸囬拡 (compute shader, SSBO)
// imgui loader鍙彁渚涘熀鏈珿L鍑芥暟, compute shader鐩稿叧闇€鎵嬪姩鍔犺浇
namespace particles {

namespace {
bool isWindEmitBoostType(ParticleType t) {
    return t == ParticleType::Leaf || t == ParticleType::Petal
        || t == ParticleType::Dandelion || t == ParticleType::Paper
        || t == ParticleType::Spark;
}
// 浣庨煶鍐插嚮(6..32) 涓?寰(1..16) 鍙栬緝澶у€?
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

// ============================================================================
// EnvUBO — 环境参数 Uniform Buffer (std140, 与CS_Physics shader的Env block严格对齐)
// 定义在文件作用域, 供 ensureUBO() 和 update() 共同使用
// ============================================================================
struct EnvUBO {
    float windBase[4];         // uWindBase
    float windParams[4];       // uWindParams
    float ground[4];           // uGround
    float boundsMin[4];        // uBoundsMin
    float boundsMax[4];        // uBoundsMax
    float frameParams[4];      // uFrameParams
    float collision[4];        // uCollision
    float collision2[4];       // uCollision2
    float typePhysics[17*4];   // uTypePhysics[17] — per type: gravity, drag, windFactor, turbFactor
    float typeMass[20];        // uTypeMass[5] — per type mass, padded to vec4[5]
    float typeBuoyancy[20];    // uTypeBuoyancy[5] — per type buoyancy
    float breezeWind[4];       // uBreezeWind — 微风风力基础方向 xyz
    float airwaveWind[4];      // uAirwaveWind — 声浪风力基础方向 xyz
    float typeWindScale[9*4];  // uTypeWindScale[9] — per-type [breezeScale, airwaveScale] packed 2 types per vec4
    float mouseInteract[4];    // uMouse — xy=鼠标坐标, z=吸引强度, w=散开冲量
};

// 鎵嬪姩鍔犺浇鐨凣L4.3+鍑芥暟鎸囬拡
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

#ifndef GL_INTERLEAVED_ATTRIBS
#define GL_INTERLEAVED_ATTRIBS 0x8C8C
#endif
#ifndef GL_RASTERIZER_DISCARD
#define GL_RASTERIZER_DISCARD 0x8C89
#endif

// FBO (鍏ㄥ浘姘存尝楂樺害鍦?ping-pong)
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

// 缂哄け鐨凣L甯搁噺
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
#define GL_LEQUAL 0x0203  // was wrongly 0x0103 鈫?glDepthFunc GL_INVALID_ENUM every frame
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
// 鐫€鑹插櫒缂栬瘧杈呭姪 (鍚庡: glShaderCache 涓嶆敮鎸佹椂鐢卞叾鍐呴儴鐙珛瀹炵幇绛変环閫昏緫)
// 淇濈暀渚涜皟璇?澶栭儴娴嬭瘯绋嬪簭澶嶇敤, 榛樿璧?glShaderCache::buildProgram*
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
        // 濮嬬粓钀界洏, 渚夸簬鎺掓煡銆岀矑瀛愰潰鏉挎墦涓嶅紑銆?debug 鍏虫椂 dbgPrint 鍙兘琚悶)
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
// GPU璧勬簮
// ============================================================================
struct ParticleSystem::GPUResources {
    // 绮掑瓙鏁版嵁 SSBO (binding=0)
    GLuint particleSSBO = 0;
    // 绌洪棽鍒楄〃 SSBO (binding=1)
    GLuint freeListSSBO = 0;
    // 璁℃暟鍣?SSBO (binding=2): [freeCount, aliveCount, ...]
    GLuint counterSSBO = 0;
    // 鍙戝皠鍣ㄦ暟鎹?SSBO (binding=3)
    GLuint emitterSSBO = 0;

    // Compute shaders
    GLuint physicsProgram = 0;
    GLuint emitProgram = 0;

    // 娓叉煋绋嬪簭
    GLuint renderProgram = 0;
    // Quad VAO (绌篤AO, 椤剁偣鏁版嵁浠嶴SBO鐢熸垚)
    GLuint dummyVAO = 0;

    int maxParticles = 0;
    bool initialized = false;
};

// ============================================================================
// 绮掑瓙绯荤粺瀹炵幇
// ============================================================================

// 姣忕矑瀛?4瀛楄妭 (4*vec4)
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

    // ---- 鍒涘缓绮掑瓙SSBO ----
    glGenBuffers(1, &gpu_->particleSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    // 鍒濆鍖栨墍鏈夌矑瀛愪负"姝讳骸"鐘舵€?(life=0)
    std::vector<uint8_t> zeroData((size_t)maxParticles * PARTICLE_SIZE, 0);
    glBufferData(GL_SHADER_STORAGE_BUFFER, zeroData.size(), zeroData.data(), GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 鍒涘缓绌洪棽鍒楄〃SSBO ----
    glGenBuffers(1, &gpu_->freeListSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->freeListSSBO);
    // 鍒濆绌洪棽鍒楄〃鍖呭惈鎵€鏈夌矑瀛愮储寮?
    // 鍙嶅簭鍒濆鍖? freeIndices[0]=N-1, ..., freeIndices[N-1]=0
    // emit浠庢爤鏈熬pop 鈫?绗竴涓垎閰嶇殑鏄痜reeIndices[N-1]=0 (绱㈠紩0)
    // 杩欐牱娲昏穬绮掑瓙鑱氶泦鍦ㄤ綆绱㈠紩, 鎻愰珮閬嶅巻鏁堢巼(test_runner/render)
    std::vector<uint32_t> freeIndices(maxParticles);
    for (int i = 0; i < maxParticles; i++) freeIndices[i] = maxParticles - 1 - i;
    glBufferData(GL_SHADER_STORAGE_BUFFER, maxParticles * sizeof(uint32_t),
                 freeIndices.data(), GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 鍒涘缓璁℃暟鍣⊿SBO ----
    // [0]=freeCount, [1]=aliveCount, [2..33]=emitterAlive[32], [34..37]=fwSfx[4],
    // [38]=fwRing, [39..48]=fwKindAlive[10]  鈫?鍏?49 涓?uint
    glGenBuffers(1, &gpu_->counterSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
    std::vector<uint32_t> counters(56, 0); // 56 鐣欎綑閲?(鍘嗗彶鍚洿澶氬瓧娈? 涓嶇缉浠ュ厤褰卞搷瀛愮粨鏋?
    counters[0] = (uint32_t)maxParticles; // freeCount
    glBufferData(GL_SHADER_STORAGE_BUFFER, counters.size() * sizeof(uint32_t),
                 counters.data(), GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 鍒涘缓鍙戝皠鍣⊿SBO ----
    glGenBuffers(1, &gpu_->emitterSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->emitterSSBO);
    // 棰勫垎閰嶆渶澶?2涓彂灏勫櫒 (姣忎釜128瀛楄妭)
    glBufferData(GL_SHADER_STORAGE_BUFFER, 32 * 128, nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 缂栬瘧Compute Shaders (璧?GL program binary cache) ----
    gpu_->physicsProgram = glShaderCache::buildProgramCS("particle_physics", kCS_Physics);
    if (!gpu_->physicsProgram) { shutdown(); return false; }

    gpu_->emitProgram = glShaderCache::buildProgramCS("particle_emit", kCS_Emit);
    if (!gpu_->emitProgram) { shutdown(); return false; }

    // ---- 缂栬瘧娓叉煋鐫€鑹插櫒 ----
    gpu_->renderProgram = glShaderCache::buildProgramVSFS("particle_render", kVS_Particle, kFS_Particle);
    if (!gpu_->renderProgram) { shutdown(); return false; }

    // ---- 鍒涘缓绌篤AO ----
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
        glBufferData(GL_UNIFORM_BUFFER, sizeof(EnvUBO) + 64, nullptr, GL_DYNAMIC_DRAW); // 动态大小: EnvUBO + 安全余量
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
    dbgPrint("[particles] setMeshData called: meshes=%p count=%d\n", (void*)meshes, count);
    if (!meshes || count <= 0) return;
    // 灞曞钩鎵€鏈塵esh椤剁偣鍒颁竴涓ぇSSBO
    // 姣忛《鐐? 2涓獀ec4 = [xyz, u] [v, nx, ny, nz]
    struct GPUMeshVert { float x,y,z,u,v,nx,ny,nz; };
    std::vector<float> flatData;
    int totalVerts = 0;

    for (int i = 0; i < count && i < (int)ParticleType::Count; i++) {
        meshOffsets_[i] = totalVerts;
        // 鎸夌储寮曞睍寮€涓篺lat non-indexed椤剁偣 (glDrawArraysInstanced闇€瑕?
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
            // 鏃犵储寮? 鐩存帴鎸夐《鐐归『搴?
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

    // 鍒涘缓/鏇存柊椤剁偣SSBO
    if (!meshVertSSBO_) glGenBuffers(1, &meshVertSSBO_);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, meshVertSSBO_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, flatData.size() * sizeof(float),
                 flatData.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // 鍒涘缓/鏇存柊meshInfo SSBO (17涓猧vec4, 瀵瑰簲ParticleType::Count)
    if (!meshInfoSSBO_) glGenBuffers(1, &meshInfoSSBO_);
    int info[17*4] = {};
    for (int i = 0; i < (int)ParticleType::Count; i++) {
        info[i*4]   = meshOffsets_[i];
        info[i*4+1] = meshCounts_[i];
    }
    // 昆虫type=16: .z = 每variant展开顶点数 (meshVerts按indices展开, 必须用indices数而非顶点数!)
    info[16*4+2] = meshCounts_[16] / 10;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, meshInfoSSBO_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(info), info, GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // 缂栬瘧mesh娓叉煋鐫€鑹插櫒 (濡傛灉杩樻病缂栬瘧)
    if (!meshProgram_) {
        dbgPrint("[particles] compiling mesh shader...\n"); fflush(stderr);
        meshProgram_ = glShaderCache::buildProgramVSFS("particle_mesh", kVS_ParticleMesh, kFS_ParticleMesh);
        dbgPrint("[particles] mesh program: %d\n", (int)meshProgram_); fflush(stderr);
    }
    ensureRainProgram();
    // 鍏ㄥ浘姘存尝: DX11 鍚庡鐞? 涓嶅湪姝ゅ垵濮嬪寲 GL 楂樺害鍦?
    // 鎵撳嵃mesh鏁版嵁缁熻
    for (int i = 0; i < (int)ParticleType::Count; i++) {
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
        emitters_[id].type = ParticleType::Count; // 鏍囪涓烘棤鏁?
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
    // 閲嶅缓绌洪棽鍒楄〃: 鎵€鏈夌矑瀛愰兘鍙敤
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->freeListSSBO);
    // 鍙嶅簭鍒濆鍖? 涓巌nit()涓€鑷? 绗竴涓垎閰嶇殑鏄储寮?
    std::vector<uint32_t> freeIndices(maxParticles_);
    for (int i = 0; i < maxParticles_; i++) freeIndices[i] = maxParticles_ - 1 - i;
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                    maxParticles_ * sizeof(uint32_t), freeIndices.data());

    // 閲嶇疆璁℃暟鍣? freeCount=maxParticles, 鍏朵綑娓呴浂
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
    std::vector<uint32_t> counters(56, 0);
    counters[0] = (uint32_t)maxParticles_;
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                    counters.size() * sizeof(uint32_t), counters.data());

    // 娓呴浂绮掑瓙鏁版嵁 (life=0 鈫?姝讳骸鐘舵€?
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    std::vector<uint8_t> zeroData((size_t)maxParticles_ * PARTICLE_SIZE, 0);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, zeroData.size(), zeroData.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    stats_.activeParticles = 0;
    stats_.emitAccumulator = 0;
    // 鍒囧浘/閲嶅缓鍚庣姝㈡部鐢ㄦ棫绱Н, 鍚﹀垯棣栧抚鎸?maxParticles 鎵撳厜
    for (auto& em : emitters_)
        em.emitAccumulator = 0.0f;
    fwEmitSoftStart_ = true;
}

int ParticleSystem::recommendedCapacity() const {
    // 鎸夊彂灏勫櫒宄板€间及绠? 鐑熻姳鐖嗙偢瀛愮矑瀛愯繙澶т簬銆岀儫鑺变釜鏁般€嶉厤棰?
    long long need = 8192;
    for (const auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;
        int n = std::max(em.maxParticles, 1);
        if (em.type == ParticleType::Firework) {
            // 姣忓３: 鐖嗘槦+鎷栧熬楂樺嘲杩滃ぇ浜庡３閰嶉; 鎷夋弧鏃舵寜 ~2500/澹抽鐣?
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
    // 鍔ㄦ€佹墿瀹瑰凡绂佺敤: 淇濇寔 init 瀹归噺, 閬垮厤鎷夋弧鍚庡抚鐜囨棤娉曞洖鍗?
    (void)minParticles;
    return initialized_ && gpu_ && maxParticles_ > 0;
}

bool ParticleSystem::shrinkCapacity(int targetParticles) {
    (void)targetParticles;
    return true;
}

void ParticleSystem::uploadEmitterData() {
    if (!gpu_ || emitters_.empty()) return;

    // 鏋勫缓鍙戝皠鍣℅PU鏁版嵁 (姣忎釜鍙戝皠鍣?*vec4=128瀛楄妭)
    // 缁撴瀯: posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone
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
    const float emitBoost = particleEmitBoost(); // 寰1..16 / 浣庨煶6..32, 鍙栧ぇ
    const bool emitBoosting = emitBoost > 1.001f;
    // 鍒濆濉厖妫€娴? 娲昏穬绮掑瓙鏁颁綆浜庢€荤洰鏍囩殑80%鏃? 鏂扮矑瀛愪娇鐢ㄩ殢鏈哄垵濮嬪鍛?
    // 杩欐牱绗竴鎵圭矑瀛愬湪涓嶅悓鏃堕棿姝讳骸 鈫?杩炵画娴佸姩鏁堟灉, 鑰岄潪闆嗕腑娑岀幇鍚庨泦涓秷浜?
    uint32_t totalAliveLimit = 0;
    for (auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;
        if (emitBoosting)
            totalAliveLimit += (uint32_t)boostedMaxParticles(em, emitBoost, maxParticles_);
        else
            totalAliveLimit += (uint32_t)em.maxParticles;
    }
    bool initialFill = (uint32_t)stats_.activeParticles < (totalAliveLimit * 8 / 10);

    // 重置 per-type 像素碰撞标志 (由 emitter 循环中按需置 1)
    memset(typePixelCollision_, 0, sizeof(typePixelCollision_));
    // 重置 per-type 星尘开关
    memset(typeStardust_, 0, sizeof(typeStardust_));

    for (auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;

        TypeParams tp = getDefaultParams(em.type);

        // 瑕嗙洊鍙傛暟 (gravity涓嶅啀鍙痮verride 鈥?缁熶竴9.8甯搁噺)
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
        g.sizeDir[3] = em.colorAlpha; // alpha浼犻€掑埌Emit CS鐨剆izeDir.w
        g.velParams[0] = (float)effMaxP; // 姣忓彂灏勫櫒娲昏穬涓婇檺 (Emit CS)
        g.typeParams[0] = (float)em.type;
        // textureIndex: emitter涓瓨鍌ㄧ殑鏄浉瀵瑰彉浣撶储寮?0=绗竴绉? 1=绗簩绉?..)
        // tp.textureIndex鏄绫诲瀷鐨刟tlas鍩哄湴鍧€(濡俆EX_PETAL_BASE=10)
        // 缁濆妲戒綅 = 鍩哄湴鍧€ + 鐩稿绱㈠紩
        g.typeParams[1] = (float)(em.textureIndex >= 0 ? tp.textureIndex + em.textureIndex : tp.textureIndex);
        // 姣忕绫诲瀷鐨勯粯璁ら鑹?(hue/sat/lightness) 鈥?鏍戝彾/鑺辩摚澶栬蛋缁忓吀鑹茶〃
        float defHue = 90.0f, defSat = 0.5f, defLit = 0.5f;
        if (em.type == ParticleType::Leaf) {
            defHue = 90.0f; defSat = 0.70f; defLit = 0.45f;
        } else if (em.type == ParticleType::Petal) {
            defHue = 340.0f; defSat = 0.80f; defLit = 0.70f;
        } else {
            getParticleClassicColor(em.type, defHue, defSat, defLit);
        }
        // v41: textureIndex<0(随机) 或 colorHue<0(关闭自定义颜色) → 使用贴图自带颜色
        if (em.textureIndex < 0 || em.colorHue < 0.0f) {
            g.typeParams[2] = -1.0f;
            g.typeParams[3] = 1.0f;
        } else {
            float hue = em.colorHue >= 0 ? em.colorHue : defHue;
            float sat = em.colorSaturation >= 0 ? em.colorSaturation : defSat;
            // 楗卞拰搴︾紪鐮佸埌hue鐨勫皬鏁伴儴鍒? typeColor.z = hue(int) + saturation(0-0.99)
            g.typeParams[2] = floorf(hue) + std::min(std::max(sat, 0.0f), 0.99f);
            g.typeParams[3] = em.colorLightness >= 0 ? em.colorLightness : defLit;
        }

        g.lifeParams[0] = tp.lifeBase;
        g.lifeParams[1] = tp.lifeVariance;
        g.lifeParams[2] = tp.sizeBase;
        g.lifeParams[3] = tp.sizeVariance;

        // 鏈抚鍙戝皠鏁伴噺 = emitRate * dt + 灏忔暟绱Н (闃叉浣庡彂灏勭巼涓㈠抚)
        // 鍏ㄥ浘姘存尝/鏃ф按鑺? 涓嶅彂灏?GPU 绮掑瓙 (楂樺害鍦哄彟绠?; emitRate 浠呴┍鍔ㄨ惤鐐归鐜?
        const bool fullscreenWater = (em.type == ParticleType::Ripple || em.type == ParticleType::Splash);
        const bool isFirework = (em.type == ParticleType::Firework);
        // 鐑熻姳: 鍒囧浘/鍗￠】鍚?dt 鍙揪 0.25s; 鑻ユ寜婊?dt脳鍙戝皠鐜囩疮绉啀浠?maxParticles 灏侀《,
        // 棣栧抚浼氫竴娆℃墦鍑烘暣浠姐€岀儫鑺变釜鏁般€? 杩滆秴鍙戝皠鐜囪鎰?
        float emitDt = env_.deltaTime;
        if (emitDt < 0.0f) emitDt = 0.0f;
        if (isFirework && emitDt > (1.0f / 30.0f))
            emitDt = 1.0f / 30.0f;
        em.emitAccumulator += fullscreenWater ? 0.0f : em.emitRate * typeBoost * emitDt;
        int emitThisFrame = (int)em.emitAccumulator;
        em.emitAccumulator -= (float)emitThisFrame;
        if (emitThisFrame < 0) { emitThisFrame = 0; em.emitAccumulator = 0.0f; }
        if (fullscreenWater) emitThisFrame = 0;
        // 鐑熻姳: 寮逛綋鏁拌蛋浼氳瘽涓婇檺(涓?UI銆屽ぇ灏忋€嶆棤鍏?; 銆屽ぇ灏忋€?鐖嗘槦瀵垮懡绯绘暟鈫抰ypePhysics.w
        if (isFirework) {
            // 鍗曞抚鎸夊彂灏勭巼脳鏈抚 dt 灏侀《 (鑷冲皯 1), 绂佹鐢?maxParticles 褰撳崟甯т笂闄?
            int rateCap = (int)std::ceil((double)em.emitRate * (double)emitDt + 1e-9);
            if (rateCap < 1) rateCap = 1;
            emitThisFrame = std::min(emitThisFrame, rateCap);
            if (fwEmitSoftStart_)
                emitThisFrame = std::min(emitThisFrame, 1);
            emitThisFrame = std::min(emitThisFrame, std::max(em.maxParticles, 1));
            static float s_fwMaxSize = 160.0f; // 寮逛綋鏁颁細璇濅笂闄? 鍕夸粠杩囦綆璧风埇鍑哄姡璐ㄥご鍑犲彂
            float maxS = std::min(350.0f, s_fwMaxSize);
            g.lifeParams[2] = maxS;
            // lifeParams.w: 闅忔満鍚屾椂绉嶇被涓婇檺 (鍘?sizeVariance 瀵圭儫鑺辨棤鐢?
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
        // 鐑熻姳绂佺敤 initialFill (瀵垮懡闅忔満浼氳澶氬３銆岀湅璧锋潵銆嶅悓鏃跺湪绌?
        g.emitParams[3] = (initialFill && em.type != ParticleType::Firework) ? 1.0f : 0.0f;

        g.extraParams[0] = tp.rotationSpeed;
        g.extraParams[1] = tp.windFactor;
        g.extraParams[2] = (em.textureIndex >= 0) ? 1.0f : 0.0f; // 閿佸畾绾圭悊鍙樹綋鏍囧織
        g.extraParams[3] = (float)tp.textureIndex; // 璇ョ被鍨嬬殑atlas鍩虹绱㈠紩(typeBase), 渚泂hader璁＄畻鍙樹綋

        // 鐗规晥鍙傛暟 鈫?姣忕被鍨嬭〃 (娓叉煋/鐗╃悊璇诲彇)
        // w = 瀹炴椂澶у皬 (渚涚儫/闆?VS 绔嬪埢鍝嶅簲銆屽ぇ灏忋€嶆粦鏉? 涓嶇瓑浜虹矑瀛愰噸鐢?
        int ti = (int)em.type;
        if (ti >= 0 && ti < (int)ParticleType::Count) {
            typeVfx_[ti][0] = em.vfxA;
            typeVfx_[ti][1] = em.vfxB;
            typeVfx_[ti][2] = em.vfxC;
            typeVfx_[ti][3] = tp.sizeBase;
            // 闂數: w=閫掑綊娣卞害 (fl.html Detail); 澶у皬璧扮矑瀛?sizeOverride
            if (ti == (int)ParticleType::Lightning)
                typeVfx_[ti][3] = em.vfxD;
            // 鐑熻姳: w 浠呬綔銆屽凡鍒濆鍖栥€嶅摠鍏? 瀵垮懡绯绘暟璧?typePhysics.w (0 鍚堟硶)
            if (ti == (int)ParticleType::Firework)
                typeVfx_[ti][3] = 1.0f;
            // per-type 光照参数 (per-emitter → per-type, 渲染时着色器按vType索引)
            typeLight_[ti][0] = em.lightDirRoll;
            typeLight_[ti][1] = em.lightDirPitch;
            typeLight_[ti][2] = em.lightDirStr;
            typeLight_[ti][3] = em.envAmbientCoef;
            // per-type 菲涅耳参数
            typeFresnel_[ti][0] = em.fresnelR;
            typeFresnel_[ti][1] = em.fresnelG;
            typeFresnel_[ti][2] = em.fresnelB;
            typeFresnel_[ti][3] = em.fresnelStrength;
            // per-type 法线贴图 + 风力系数
            typeNormalWind_[ti][0] = em.normalMapEnabled ? 1.0f : 0.0f;
            typeNormalWind_[ti][1] = em.normalStrength;
            typeNormalWind_[ti][2] = em.breezeScale;
            typeNormalWind_[ti][3] = em.airwaveScale;
            // per-type 像素碰撞: 任一该类型emitter启用 → 该类型粒子执行像素碰撞
            if (em.pixelCollision) typePixelCollision_[ti] = 1.0f;
            // per-type 星尘开关: 任一该类型emitter启用 → 该类型昆虫散落星尘
            if (em.stardustEnabled) typeStardust_[ti] = 1.0f;
        }

        // 鏂瑰悜褰掍竴鍖?
        float dlen = sqrtf(em.dirX*em.dirX + em.dirY*em.dirY + em.dirZ*em.dirZ);
        if (dlen > 0.001f) {
            g.dirCone[0] = em.dirX / dlen;
            g.dirCone[1] = em.dirY / dlen;
            g.dirCone[2] = em.dirZ / dlen;
        } else {
            // 鏂瑰悜涓洪浂鏃? 鐞冨舰鎵╂暎 (濡傜儫鑺辩垎鐐?
            // 浣跨敤(0,1,0)+澶oneAngle璁╃矑瀛愬悜鎵€鏈夋柟鍚戝彂灏?
            g.dirCone[0] = 0.0f;
            g.dirCone[1] = 1.0f;
            g.dirCone[2] = 0.0f;
        }
        // coneAngle濮嬬粓涓婁紶 (涓嶅啀浠呴檺Cone shape)
        // shape鎺у埗鍙戝皠浣嶇疆鍒嗗竷, coneAngle鎺у埗閫熷害鏂瑰悜鎵╂暎 鈥?涓よ€呯嫭绔?
        g.dirCone[3] = em.coneAngle * 3.14159265f / 180.0f;

        gpuEmitters.push_back(g);
        totalEmit += emitThisFrame;
    }
    fwEmitSoftStart_ = false;

    stats_.emitAccumulator = (int)totalEmit;


    // 涓婁紶鍙戝皠鍣ㄦ暟鎹?(涓婇檺32涓? 涓庨鍒嗛厤缂撳啿鍖归厤)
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

    // 鍥哄畾瀹归噺: 绂佺敤杩愯鏃跺姩鎬佹墿/缂?(鍚﹀垯鎷夐珮鍚庢睜姘镐箙鍙樺ぇ, 甯х巼涓嶅洖鍗?
    // ensureCapacity(recommendedCapacity());

    env_.deltaTime = dt;
    env_.time += dt;

    // 闆ㄨ惤鍦板鐢?type14/15 dens: 鏃犵嫭绔嬫按鑺?姘存尝鍙戝皠鍣ㄦ椂涔熻鏈夐粯璁?VFX
    // typeVfx.w = sizeBase (鏈垵濮嬪寲鏃?<0.5)
    for (int i = 0; i < (int)ParticleType::Count; i++) {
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

    // ---- Pass 1: 鐗╃悊姝ヨ繘 ----
    glUseProgram(gpu_->physicsProgram);

    EnvUBO envUBO;

    envUBO.windBase[0] = env_.windBaseX;
    envUBO.windBase[1] = env_.windBaseY;
    envUBO.windBase[2] = env_.windBaseZ;
    envUBO.windBase[3] = env_.windTurbulence;
    envUBO.windParams[0] = env_.windScale;
    envUBO.windParams[1] = env_.windTimeScale;
    envUBO.windParams[2] = env_.time;
    envUBO.windParams[3] = env_.viewScale; // 鍥剧墖缂╂斁姣?鈫?CS 缁?pivot 鍙樻崲绮掑瓙
    envUBO.ground[0] = env_.groundY;
    envUBO.ground[1] = env_.groundBounce;
    // z=姘磋姳寮哄害(vfxC); w 浠嶄綔姘存尝鏃堕暱鍙傝€?
    envUBO.ground[2] = typeVfx_[7][2];
    envUBO.ground[3] = typeVfx_[7][2];
    envUBO.boundsMin[0] = env_.boundMinX;
    envUBO.boundsMin[1] = env_.boundMinY;
    envUBO.boundsMin[2] = env_.boundMinZ;
    envUBO.boundsMin[3] = env_.viewPivotX; // 缂╂斁鏋㈣酱 X
    envUBO.boundsMax[0] = env_.boundMaxX;
    envUBO.boundsMax[1] = env_.boundMaxY;
    envUBO.boundsMax[2] = env_.boundMaxZ;
    envUBO.boundsMax[3] = env_.viewPivotY; // 缂╂斁鏋㈣酱 Y
    // CS 澶勭悊鑼冨洿: 涓?renderInstanceCount_ 鍚岀悊
    // 鏃犵儫鑺辨椂娲昏穬绮掑瓙鍦ㄤ綆绱㈠紩锛屾寜鍙戝皠鍣ㄥ閲忚鍓彲閬垮厤姣忓抚鎵弧姹?1M
    // 鏈夌儫鑺辨椂鐜舰鎶㈡Ы浼氬啓楂樼储寮?鈫?蹇呴』婊℃睜 (鍚﹀垯 freeList 鍥炴敹浼氳 csRange 鎴柇)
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
    envUBO.frameParams[1] = (float)csRange; // CS鍙鐞哰0, csRange)鑼冨洿鐨勭矑瀛?
    envUBO.frameParams[2] = env_.viewDeltaX; // 瑙嗗浘鍋忕Щ澧為噺X (鍥剧墖鎷栧姩)
    envUBO.frameParams[3] = env_.viewDeltaY; // 瑙嗗浘鍋忕Щ澧為噺Y
    envUBO.collision[0] = 0.25f; // 澶氬昂搴obel姊害闃堝€?(v5: 澶氬昂搴?alpha, 闇€鏇撮珮闃堝€?
    envUBO.collision[1] = 0.3f;  // bounce factor
    envUBO.collision[2] = 0.7f;  // friction
    envUBO.collision[3] = (float)screenW_;
    envUBO.collision2[0] = (float)screenH_;
    // yz 澶嶇敤: 闆ㄥ瘑搴?vfxA) / 闆ㄤ笣绮楃粏(vfxB) 鈥?CS 姘磋姳鐢熸垚鐜囦笌姘存尝灏哄
    envUBO.collision2[1] = typeVfx_[7][0];
    envUBO.collision2[2] = typeVfx_[7][1];
    // uCollision2.w: 曾经的全局像素碰撞开关, 现已改为 per-type (uTypePixelCollision)
    // 保留为"任一类型启用"标志, 仅供诊断/调试参考 (shader不再读取此值做碰撞判断)
    bool anyPixelCollision = false;
    for (int i = 0; i < 17; i++) { if (typePixelCollision_[i] > 0.5f) { anyPixelCollision = true; break; } }
    envUBO.collision2[3] = (anyPixelCollision && collisionTexture_) ? 1.0f : 0.0f;
    // === 姣忕被鍨嬬墿鐞嗗弬鏁? 鐩存帴濉厖envUBO (淇CRITICAL: 涔嬪墠static鏁扮粍浠庢湭鎷疯礉鍒癳nvUBO!) ===
    // gravity = tp.gravity 脳 100 (m/s虏鈫抪x/s虏), 鎵€鏈夌被鍨嬬粺涓€9.8鈫?80
    // drag = 0 (搴熷純, shader浠巑ass璁＄畻: drag = AIR_CONST / max(|mass|, 0.3))
    // buoyancy = 0 (搴熷純, 鐢ㄨ礋璐ㄩ噺瀹炵幇娴姏涓婂崌)
    // 鏀堕泦emitter鐨刾er-type override (windFactor/mass)
    float overrideWind[17] = {};
    bool hasWindOverride[17] = {};
    float overrideMass[17] = {};
    bool hasMassOverride[17] = {};
    for (auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;
        int ti = (int)em.type;
        if (ti < 0 || ti >= (int)ParticleType::Count) continue;
        if (em.windFactorOverride >= 0) { overrideWind[ti] = em.windFactorOverride; hasWindOverride[ti] = true; }
        if (em.massOverride > -999.0f)  { overrideMass[ti] = em.massOverride;       hasMassOverride[ti] = true; }
    }
    for (int i = 0; i < (int)ParticleType::Count; i++) {
        if (i < (int)ParticleType::Count) {
            TypeParams tp = getDefaultParams((ParticleType)i);
            envUBO.typePhysics[i*4+0] = tp.gravity * 100.0f;   // 9.8 m/s虏 鈫?980 px/s虏
            envUBO.typePhysics[i*4+1] = tp.bounceFactor;       // 鍦伴潰/纰版挒鍙嶅脊 (鍐伴浌绛?
            envUBO.typePhysics[i*4+2] = hasWindOverride[i] ? overrideWind[i] : tp.windFactor;
            envUBO.typePhysics[i*4+3] = tp.turbulenceFactor;
            // 闆姳: bounce 妲戒綅绌洪棽 鈫?鍐欏叆缈绘粴 vfxC, 渚涚墿鐞?CS 椹卞姩鏃嬭浆
            if (i == (int)ParticleType::Snow && typeVfx_[i][3] >= 0.5f)
                envUBO.typePhysics[i*4+1] = typeVfx_[i][2];
            // 鐑熻姳: bounce鈫掓洺灏惧瘑搴? turb 妲解啋鐖嗘槦瀵垮懡绯绘暟(UI銆屽ぇ灏忋€?~3)
            if (i == (int)ParticleType::Firework && typeVfx_[i][3] >= 0.5f) {
                envUBO.typePhysics[i*4+1] = typeVfx_[i][1];
                float lifeScale = getDefaultParams(ParticleType::Firework).sizeBase;
                for (auto& em : emitters_) {
                    if ((int)em.type != i) continue;
                    if (em.sizeOverride >= 0.0f) lifeScale = em.sizeOverride;
                }
                envUBO.typePhysics[i*4+3] = std::clamp(lifeScale, 0.0f, 3.0f);
            }
            // 闂數: 鍒嗗舰鍑犱綍鍏ㄥ湪 FS (vfxA绮楃粏/B鎶栧姩/C鍒嗘敮/D娣卞害), 鍕挎妸澶ф暟鍊煎杩?bounce/turb
            // 鍐伴浌/闆? turb 妲戒綅 鈫?涓嬭惤閫熷害(px/s), 渚?CS 椹卞姩缁堢閫熷害 (閫熷害婊戞潯鐪熸鐢熸晥)
            if ((i == (int)ParticleType::Hail || i == (int)ParticleType::Rain)) {
                float fallSpd = tp.speedBase;
                for (auto& em : emitters_) {
                    if ((int)em.type != i) continue;
                    if (em.speedOverride >= 0.0f) fallSpd = em.speedOverride;
                }
                envUBO.typePhysics[i*4+3] = fallSpd;
            }
            // 钀ょ伀铏? 椋炶閫熷害 = vfxA (1=鍘熼€? 2=榛樿脳2, 鑼冨洿0~10)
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
        envUBO.typeBuoyancy[i] = 0.0f;
        // 昆虫(16): 复用废弃的 buoyancy 槽位传递 vfxA (翅膀频率) 到 CS 物理
        if (i == (int)ParticleType::Insect){
            envUBO.typeBuoyancy[i] = typeVfx_[i][0];
            // 星尘开关: 存入 uTypeBuoyancy[4].y (typeBuoyancy[17], 仅昆虫用)
            envUBO.typeBuoyancy[17] = typeStardust_[16];
        }
    }

    // 微风风力: 仅breeze力, CS端按uTypeWindScale[type].breezeScale放大
    envUBO.breezeWind[0] = env_.breezeWindX;
    envUBO.breezeWind[1] = env_.breezeWindY;
    envUBO.breezeWind[2] = 0.0f;
    // 声浪风力: directWind + clothWind, CS端按uTypeWindScale[type].airwaveScale放大
    envUBO.airwaveWind[0] = env_.airwaveWindX;
    envUBO.airwaveWind[1] = env_.airwaveWindY;
    envUBO.airwaveWind[2] = 0.0f;
    // per-type 风力系数: 2 types per vec4 [breeze0, airwave0, breeze1, airwave1]
    memset(envUBO.typeWindScale, 0, sizeof(envUBO.typeWindScale));
    for (int i = 0; i < 17; i++) {
        int vecIdx = i / 2;     // 0..8 (9 vec4 slots)
        int comp  = (i % 2) * 2; // 0 or 2
        int flat  = vecIdx * 4 + comp;
        envUBO.typeWindScale[flat]     = typeNormalWind_[i][2]; // breezeScale
        envUBO.typeWindScale[flat + 1] = typeNormalWind_[i][3]; // airwaveScale
    }

    // 鏄嗚櫕榧犳爣浜や簰
    envUBO.mouseInteract[0] = env_.mouseWorldX;
    envUBO.mouseInteract[1] = env_.mouseWorldY;
    envUBO.mouseInteract[2] = env_.mouseInside ? env_.attractStrength : 0.0f;
    envUBO.mouseInteract[3] = env_.scatterImpulse;
    // 鏁ｅ紑鍐查噺琛板噺 (CPU绔瘡甯?.85)
    env_.scatterImpulse *= 0.92f;
    if (env_.scatterImpulse < 0.01f) env_.scatterImpulse = 0.0f;

    // 鏇存柊棰勫垱寤篣BO (閬垮厤姣忓抚alloc/free)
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

        // 濮嬬粓缁戝畾鑳屾櫙鍥? 闆ㄩ厤濂楁按鑺辨殫閮ㄦ娴嬮渶瑕佷寒搴﹂噰鏍? 鍍忕礌纰版挒浠嶇敱 uCollision2.w 闂ㄦ帶
        // hasSceneBg_: 浠?ImageArea/楠屾敹鍥惧疄闄呬笂浼犲悗涓?true (绌洪粦绾圭悊涓嶅緱褰撴殫閮?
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

        // per-type 像素碰撞标志 (替代全局 uCollision2.w)
        {
            GLint pcLoc = myGetUniformLocation(gpu_->physicsProgram, "uTypePixelCollision[0]");
            if (pcLoc >= 0) {
                // 打包为 5 个 vec4 (4 types per vec4)
                float packed[5][4] = {};
                for (int i = 0; i < 17; i++) {
                    int row = i / 4, col = i % 4;
                    if (row < 5) packed[row][col] = typePixelCollision_[i];
                }
                myUniform4fv(pcLoc, 5, &packed[0][0]);
            }
        }

        int numGroups = (csRange + 63) / 64;

        // 设置uMaxParticlesPhys — fwAllocChild需要粒子池真实大小做边界检查
        // (csRange/uFrameParams.y在昆虫场景下被缩小, 不能用于freeCount边界)
        GLint mpLoc = myGetUniformLocation(gpu_->physicsProgram, "uMaxParticlesPhys");
        if (mpLoc >= 0) myUniform1i(mpLoc, maxParticles_);
        GLint tfLoc = myGetUniformLocation(gpu_->physicsProgram, "uTestFlags");
        if (tfLoc >= 0) myUniform1i(tfLoc, testFlags_);

        myDispatchCompute(numGroups, 1, 1);
        myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
    }

    // ---- Pass 2: 绮掑瓙鍙戝皠 ----
    if (totalEmit > 0) {
        glUseProgram(gpu_->emitProgram);

        GLuint emitBlockIdx = myGetUniformBlockIndex(gpu_->emitProgram, "EmitUniform");
        if (emitBlockIdx != GL_INVALID_INDEX) {
            struct EmitUBO {
                uint32_t emitterCount, maxParticles, aliveLimit, timeSeed;
                float elapsedTime;
            } emitUBO;
            emitUBO.emitterCount = 0;
            for (auto& em : emitters_)
                if (em.type < ParticleType::Count) emitUBO.emitterCount++;
            emitUBO.maxParticles = (uint32_t)maxParticles_;
            // aliveLimit: 鎵€鏈夊彂灏勫櫒maxParticles鐨勬€诲拰(闄愬埗娲昏穬绮掑瓙鎬绘暟)
            // 姣忎釜鍙戝皠鍣ㄧ殑maxParticles琛ㄧず"璇ュ彂灏勫櫒鏈熸湜鐨勭矑瀛愭暟"锛屽鍙戝皠鍣ㄥ満鏅€婚檺鍒?鍚勫彂灏勫櫒涔嬪拰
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
            // 鏃堕棿绉嶅瓙: 姣忓抚浣跨敤涓嶅悓鐨勭瀛愮‘淇滸PU鍙戝皠鐨勯殢鏈烘€?
            // xorshift鍒濆鐘舵€佷笉鑳戒负0, 鐢ㄥ崟璋冮€掑鐨勫抚璁℃暟+rand缁勫悎纭繚闈為浂涓旀瘡娆′笉鍚?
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

    // 娲昏穬绫诲瀷鎺╃爜: 鏈夊彂灏勫櫒鐨勭被鍨嬪繀鐢? 鍙︾敤 emitterAlive 绮樹綇浠嶅湪娑堜骸鐨勭矑瀛愮被鍨?
    // 鏍瑰洜淇: 鏃ц矾寰勫 16 绉?mesh脳婊℃睜瀹炰緥鍖?(鍙跺瓙2880tris脳512) 鈫?4K 涓?FPS 浠庢暟鍗冩帀鍒颁釜浣嶆暟
    uint32_t typeMask = 0;
    for (size_t i = 0; i < emitters_.size() && i < 32; ++i) {
        const auto& em = emitters_[i];
        if (em.type >= ParticleType::Count) continue;
        int ti = (int)em.type;
        if (ti < 0 || ti >= (int)ParticleType::Count) continue;
        // 鍙寜瀹為檯鍙戝皠鐜? 宸插彂鍑轰粛瀛樻椿鐨勯潬涓嬫柟 sticky (emitterAlive)
        if (em.emitRate > 0.0f)
            typeMask |= (1u << ti);
    }

    // 璇诲彇娲昏穬绮掑瓙璁℃暟 鈥?浠呬緵 UI 缁熻
    // Map 浼氬己鍒?GPU 鍚屾, 绂佹鐑矾寰勯珮棰戣皟鐢?(鏀逛负绾?2Hz)
    // 鐑熻姳闊虫晥璁℃暟鍣ㄩ渶鏇村嫟 (姣忓抚璇?fwSfx 骞舵竻闆?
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
                // 鍔ㄦ€佹墿/缂╁凡绂佺敤: 姹犲ぇ灏忎粎鐢?init() 鍐冲畾
                (void)fc;
                s_stickyTypes = 0;
                for (size_t i = 0; i < emitters_.size() && i < 32; ++i) {
                    uint32_t alive = cntSnap[2 + i];
                    if (alive == 0) continue;
                    const auto& em = emitters_[i];
                    if (em.type >= ParticleType::Count) continue;
                    int ti = (int)em.type;
                    if (ti >= 0 && ti < (int)ParticleType::Count) s_stickyTypes |= (1u << ti);
                }
                if (stats_.activeParticles <= 0) s_stickyTypes = 0;

                // DEBUG: 读取星尘计数器
                {
                    static int s_dustLog = 0;
                    if (s_dustLog < 30) {
                        s_dustLog++;
                        uint32_t dustTry = (49 < 56) ? cntSnap[49] : 0;
                        uint32_t dustOk = (50 < 56) ? cntSnap[50] : 0;
                        uint32_t dustFail = (51 < 56) ? cntSnap[51] : 0;
                        uint32_t fc = cntSnap[0];
                        FILE* df = nullptr;
                        fopen_s(&df, "particle_render_debug.log", "a");
                        if (df) {
                            fprintf(df, "DUST COUNTERS: try=%u ok=%u fail=%u freeCount=%u\n", dustTry, dustOk, dustFail, fc);
                            fclose(df);
                        }
                    }
                }

                unsigned mortar = cntSnap[34], lightB = cntSnap[35], heavyB = cntSnap[36], crackle = cntSnap[37];
                if (needSfx) fireworkSfxEnsureAsync(); // 鏈夌儫鑺卞彂灏勫櫒鍗抽鐑? 涓嶅繀绛夌涓€鍝?
                if (mortar | lightB | heavyB | crackle) {
                    // 澶?slot: 鍙栨椿璺冪儫鑺卞彂灏勫櫒鐨勬渶澶ч煶閲?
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
    // 涓庝笂鏂?CS csRange 鍚屼竴濂椾笂鐣?(鏃犵儫鑺辨椂浣庣储寮曞瘑闆?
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
        // 基于发射器配置容量(emCap) + 少量余量, 避免GPU处理大量无效instance
        // 原emCap*2+256对少量粒子(如昆虫20)浪费巨大(512 instance × 6936索引)
        // 昆虫星尘子粒子由fwAllocChild在池中任意位置分配, 需要额外余量
        bool hasInsect = false;
        for (const auto& em : emitters_) {
            if (em.type == ParticleType::Insect) { hasInsect = true; break; }
        }
        int extra = hasInsect ? 128 : 16; // 昆虫星尘需要更大余量
        int need = std::max(emCap, alive) + extra;
        if (need < 32) need = 32;
        if (!sparseOk || need > maxParticles_)
            need = maxParticles_;
        renderInstanceCount_ = need;
    }

    // DEBUG: 输出update状态
    {
        static int s_updFrame = 0;
        if (s_updFrame < 10) {
            s_updFrame++;
            FILE* f = nullptr;
            fopen_s(&f, "particle_render_debug.log", "a");
            if (!f) {
                // 后备: 系统临时目录
                char tmpPath[MAX_PATH];
                GetTempPathA(MAX_PATH, tmpPath);
                char logPath[MAX_PATH];
                snprintf(logPath, MAX_PATH, "%sparticle_render_debug.log", tmpPath);
                fopen_s(&f, logPath, "a");
            }
            if (f) {
                fprintf(f, "update %d: drawTypeMask_=0x%08X activeParticles=%d renderInstanceCount_=%d maxParticles=%d\n",
                        s_updFrame, drawTypeMask_, stats_.activeParticles, renderInstanceCount_, maxParticles_);
                fclose(f);
            }
        }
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
        // 鍏佽 0: 绂佹鐢?>0.01 鍥炶惤榛樿, 鍚﹀垯闈㈡澘鎷夊埌 0 浠嶅彲瑙?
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
    groundMaskDirty_ = true; // flush 鏃跺垹 GL 绾圭悊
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
    // 鍙樻崲姣忓抚鏇存柊; 鍍忕礌浠呭彉鍖栨椂鎷疯礉/鏍囪鑴?(閬垮厤鏄剧ず鍚庢瘡甯?GL 涓婁紶鍗￠】)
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
    atmosMaskDirty_ = true; // flush 鏃跺垹 GL 绾圭悊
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
            // res 鍙樺寲鏃堕噸寤?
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
    // 鐩存帴鐢ㄥ彂灏勫櫒銆屾按鑺卞己搴︺€? 鍏佽 0; 绂佹鍥炶惤鍒?0.65
    if (loc >= 0) myUniform1f(loc, splash);
    loc = myGetUniformLocation(rainProgram_, "uTestMode");
    if (loc >= 0) myUniform1i(loc, testMode ? 1 : 0);
    // 闈為殢鏈烘ā鍨? 闆ㄥ笜鐢ㄨ嚜瀹氫箟鑹?(鍙傝€冩爲鍙?
    {
        float rR = 0.72f, rG = 0.80f, rB = 0.90f;
        int useCustom = 0;
        for (const auto& e : emitters_) {
            if ((int)e.type != 7 || e.emitRate <= 0.0f) continue;
            if (e.textureIndex < 0 || e.colorHue < 0.0f) continue;
            float hue = e.colorHue;
            float sat = e.colorSaturation >= 0.0f ? e.colorSaturation : 0.45f;
            float lit = e.colorLightness >= 0.0f ? e.colorLightness : 0.55f;
            // 绠€鏄?HSL鈫扲GB (涓?shader hsl2rgb 涓€鑷? h鈭圼0,1], l,s)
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
    // 鍦烘櫙鑳屾櫙 鈫?钀藉湴姘磋姳鐪熸姌灏?
    glActiveTexture(GL_TEXTURE0 + 1);
    if (collisionTexture_) glBindTexture(GL_TEXTURE_2D, collisionTexture_);
    else glBindTexture(GL_TEXTURE_2D, 0);
    loc = myGetUniformLocation(rainProgram_, "uSceneTex");
    if (loc >= 0) myUniform1i(loc, 1);
    loc = myGetUniformLocation(rainProgram_, "uHasScene");
    // 浠呯湡瀹炰笂浼犵殑鍦烘櫙鍥惧惎鐢ㄦ殫閮ㄨ繃婊?(绌洪粦绾圭悊涓嶇畻)
    if (loc >= 0) myUniform1i(loc, (collisionTexture_ && hasSceneBg_) ? 1 : 0);
    // 鍦伴潰/atmos mask 绾圭悊椤诲湪绮掑瓙 GL 涓婁笅鏂囦笂浼犲悗鍐嶇粦瀹?
    flushMaskTextures();
    // 鍦伴潰 mask 鈫?钀藉湴姘磋姳/姘存尝钀界偣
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
    // 姘撮潰 mask 鈫?鍋囨按鑺遍伩寮€ (DX 鐪熸按娉㈠尯鍩?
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
    // 鐢熶骇鍏ㄥ浘姘存尝璧?DX11 dx11_ripples (鎵洸鍦烘櫙 RT), 涓嶅啀鍦ㄧ矑瀛?GL FBO 涓婅窇楂樺害鍦虹洊灞傘€?
    // auto-test/renderOnly 鑻ヤ粛璋冪敤 drawFullscreenRipples, 浼氬洜鏈氨缁€岀洿鎺ヨ烦杩囥€?
    rippleSimReady_ = false;
}

bool ParticleSystem::queryRippleActive() const {
    // 浠呫€屾按娉€嶅彂灏勫櫒婵€娲绘椂鎵嶇敾 鈥?绂佹璇激鏌斾綋/鍏跺畠绮掑瓙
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
    // UI: vfxA=姘撮潰杩滆繎, vfxB=鎶樺皠骞呭害, vfxC=娑熸吉寮哄害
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
    radiusPx = lerp(12.0f, 36.0f, a01);          // 榛樿 ~20
    perturbance = lerp(0.01f, 0.06f, b01);       // 榛樿 ~0.03
    strength = lerp(0.5f, 2.0f, c01);            // 榧犳爣钀界偣寮哄害鍊嶇巼
}

// 蹇犲疄绉绘 Ripples.prototype.drop(x, y, radius, strength)
void ParticleSystem::rippleDrop(float x, float y, float elW, float elH,
                                float radiusPx, float strength) {
    if (!rippleSimReady_ || !gpu_ || !gpu_->dummyVAO) return;
    if (elW < 1.0f || elH < 1.0f) return;

    const float longestSide = std::max(elW, elH);
    const float radius = radiusPx / longestSide;
    // dropPosition = [(2*x - elW)/L, (elH - 2*y)/L]  鈥?y 鍘熺偣鍦ㄥ厓绱犻《閮?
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

    // 鏃犲満鏅浘: 缁濅笉鐢?(閬垮厤榛戜笉閫忔槑鐩栦綇鏌斾綋/甯冩枡/鍏跺畠绮掑瓙)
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
        // jquery.ripples interactive: 榧犳爣杞ㄨ抗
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

    // 鍥炲埌璋冪敤鏂?FBO/瑙嗗彛 (绮掑瓙 overlay), 鍐嶇敾鎶樺皠灞?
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

    // 鎭㈠绾圭悊鍗曞厓, 閬垮厤姹℃煋鍚庣画 mesh/鏌斾綋鏃犲叧浣嗗悓 GL 涓婁笅鏂囩殑绮掑瓙 pass
    glActiveTexture(GL_TEXTURE0 + 1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture((GLenum)prevActiveTex);
    if (prevProg) glUseProgram((GLuint)prevProg);
}

void ParticleSystem::render(uint32_t textureAtlas) {
    if (!initialized_ || !gpu_) return;

    // DEBUG: 输出渲染状态到日志文件 (前30帧 或 有活跃粒子时每60帧记录一次)
    {
        static int s_logFrame = 0;
        static int s_logSkip = 0;
        static bool s_versionLogged = false;
        bool shouldLog = false;
        if (!s_versionLogged) shouldLog = true;
        if (drawTypeMask_ != 0 && s_logFrame < 20) shouldLog = true;
        if (drawTypeMask_ == 0 && s_logFrame < 3) shouldLog = true;
        s_logSkip++;
        if (drawTypeMask_ != 0 && s_logSkip >= 60) { s_logSkip = 0; shouldLog = true; }
        if (shouldLog) {
            s_logFrame++;
            s_versionLogged = true;
            FILE* f = nullptr;
            fopen_s(&f, "particle_render_debug.log", "a");
            if (!f) {
                // 后备: 系统临时目录
                char tmpPath[MAX_PATH];
                GetTempPathA(MAX_PATH, tmpPath);
                char logPath[MAX_PATH];
                snprintf(logPath, MAX_PATH, "%sparticle_render_debug.log", tmpPath);
                fopen_s(&f, logPath, "a");
            }
            if (f) {
                fprintf(f, "=== FCC %s build=%s ===\n", FCC_VERSION_STR, FCC_BUILD_TYPE);
                const uint32_t bbMask = (1u << 4) | (1u << 5) | (1u << 6) | (1u << 9) | (1u << 10) | (1u << 13);
                bool needBB = (drawTypeMask_ & bbMask) != 0 || (drawTypeMask_ & (1u << 16)) != 0;
                fprintf(f, "frame %d: drawTypeMask_=0x%08X renderInstanceCount_=%d needBillboard=%d\n",
                        s_logFrame, drawTypeMask_, renderInstanceCount_, needBB ? 1 : 0);
                // 列出所有emitter信息
                for (size_t i = 0; i < emitters_.size() && i < 8; i++) {
                    const auto& em = emitters_[i];
                    fprintf(f, "  emitter[%zu] type=%d emitRate=%.1f maxParticles=%d\n",
                            i, (int)em.type, em.emitRate, em.maxParticles);
                }
                // type=16的vfxB (发光强度)
                fprintf(f, "  typeVfx[16] = (%.2f, %.2f, %.2f, %.2f)\n",
                        typeVfx_[16][0], typeVfx_[16][1], typeVfx_[16][2], typeVfx_[16][3]);

                // 扫描粒子缓冲区，统计各type的存活粒子
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
                int scanCount = std::min(renderInstanceCount_, maxParticles_);
                std::vector<float> pdata((size_t)scanCount * 24);
                if (myGetBufferSubData)
                    myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, pdata.size() * sizeof(float), pdata.data());
                int typeCount[17] = {};
                int insectVariant[10] = {};
                int sparkWithTex42 = 0;
                for (int i = 0; i < scanCount; i++) {
                    float life = pdata[i * 24 + 7];
                    if (life <= 0.0f) continue;
                    int ptype = (int)pdata[i * 24 + 16];
                    if (ptype >= 0 && ptype < 17) typeCount[ptype]++;
                    if (ptype == 16) {
                        int texIdx = (int)pdata[i * 24 + 17];
                        int isv = texIdx - 148;
                        if (isv >= 0 && isv < 10) insectVariant[isv]++;
                    }
                    if (ptype == 4) {
                        int texIdx = (int)pdata[i * 24 + 17];
                        float hue = pdata[i * 24 + 18];
                        if (texIdx == 42) sparkWithTex42++;
                        if (s_logFrame <= 3)
                            fprintf(f, "  SPARK particle idx=%d texIdx=%d hue=%.1f life=%.2f size=%.1f\n",
                                    i, texIdx, hue, life, pdata[i * 24 + 3]);
                    }
                }
                fprintf(f, "  particle type counts: ");
                for (int t = 0; t < 17; t++) if (typeCount[t] > 0) fprintf(f, "t%d=%d ", t, typeCount[t]);
                fprintf(f, "\n  insect variants: ");
                for (int v = 0; v < 10; v++) if (insectVariant[v] > 0) fprintf(f, "v%d=%d ", v, insectVariant[v]);
                fprintf(f, "\n  spark tex42 count=%d\n", sparkWithTex42);
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
                fclose(f);
            }
        }
    }

    // 确保compute shader写入对vertex shader可见
    myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

    // 纭繚compute shader鍐欏叆瀵箆ertex shader鍙
    myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

    // 鏇茬嚎 mask 绾圭悊蹇呴』鍦ㄦ湰 GL 涓婁笅鏂囦笂浼?
    flushMaskTextures();

    // 璁剧疆娓叉煋鐘舵€?
    glViewport(0, 0, screenW_, screenH_);
    glEnable(GL_BLEND);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_DEPTH_TEST);
    if (myDepthFunc) myDepthFunc(GL_LEQUAL);
    if (myDepthMask) myDepthMask(GL_FALSE); // 閫忔槑绮掑瓙涓嶅啓娣卞害, 浠呮祴璇?
    glDisable(GL_CULL_FACE); // 纭繚鍙岄潰娓叉煋

    GLint loc;
    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textureAtlas);

    // ===== Pass 0: 鍏ㄥ睆绋嬪簭鍖栭洦涓?(闆?mesh, 鍚厤濂楁按鑺?姘存尝) =====
    if ((drawTypeMask_ & (1u << 7)) != 0)
        drawFullscreenRain(false);

    // ===== Pass 1: 3D Mesh娓叉煋 (鏈塵esh鏁版嵁鐨勭被鍨? =====
    // 涓ユ牸妯″紡: Leaf/Petal/Dandelion/Paper 蹇呴』璧癿esh璺緞, 涓嶅厑璁竍illboard fallback
    if (!meshProgram_ || !meshVertSSBO_ || meshTotalVerts_ <= 0) {
        // mesh娓叉煋绠＄嚎鏈氨缁?鈥?杩欐槸涓ラ噸閿欒!
        static int s_meshErrReported = 0;
        if (s_meshErrReported < 3) {
            s_meshErrReported++;
            dbgPrint("[particle_render] !!! MESH PIPELINE BROKEN: prog=%d ssbo=%d verts=%d 鈥?Leaf/Petal/Paper will be INVISIBLE!\n",
                     (int)meshProgram_, (int)meshVertSSBO_, meshTotalVerts_);
        }
        // 涓嶅洖閫€鍒癰illboard 鈥?璁╅棶棰樻毚闇?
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
        loc = myGetUniformLocation(meshProgram_, "uInsectDisplayMode");
        if (loc >= 0) myUniform1f(loc, insectDisplayMode_);
        loc = myGetUniformLocation(meshProgram_, "uTypeVfx[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeVfx_[0][0]);
        // per-type 光照/菲涅耳/法线数组 (per-emitter → per-type)
        loc = myGetUniformLocation(meshProgram_, "uTypeLight[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeLight_[0][0]);
        loc = myGetUniformLocation(meshProgram_, "uTypeFresnel[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeFresnel_[0][0]);
        loc = myGetUniformLocation(meshProgram_, "uTypeNormalWind[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeNormalWind_[0][0]);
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
        // 鏂瑰悜鍏夌収 (妫夎姳鐧戒簯鍚庡鐞嗙敤)
        loc = myGetUniformLocation(meshProgram_, "uLightDir");
        if (loc >= 0) myUniform3f(loc, lightDirRoll_, lightDirPitch_, lightDirStr_);
        // v50: 全局环境光颜色(图片平均色) + 环境光系数
        loc = myGetUniformLocation(meshProgram_, "uEnvAmbient");
        if (loc >= 0) myUniform3f(loc, envAmbientR_, envAmbientG_, envAmbientB_);
        loc = myGetUniformLocation(meshProgram_, "uEnvAmbientCoef");
        if (loc >= 0) myUniform1f(loc, envAmbientCoef_);
        // 鍦烘櫙鑳屾櫙 鈫?姘磋姳/姘存尝灞忓箷绌洪棿鎶樺皠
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
        // 独立Worley循环纹理 (TEXTURE3)
        glActiveTexture(GL_TEXTURE0 + 3);
        glBindTexture(GL_TEXTURE_2D, worleyCycleTex_);
        loc = myGetUniformLocation(meshProgram_, "uWorleyCycleTex");
        if (loc >= 0) myUniform1i(loc, 3);
        // Perlin法线贴图纹理 (TEXTURE4)
        glActiveTexture(GL_TEXTURE0 + 4);
        glBindTexture(GL_TEXTURE_2D, perlinNormalTex_);
        loc = myGetUniformLocation(meshProgram_, "uPerlinNormalTex");
        if (loc >= 0) myUniform1i(loc, 4);
        // v37: 菲涅耳散射参数 (从第一个emitter读取)
        {
          float fR=0, fG=0, fB=0, fS=0; bool nme=true; float nS=0.3f;
          if (!emitters_.empty()) { const auto& e0=emitters_[0]; fR=e0.fresnelR; fG=e0.fresnelG; fB=e0.fresnelB; fS=e0.fresnelStrength; nme=e0.normalMapEnabled; nS=e0.normalStrength; }
          loc = myGetUniformLocation(meshProgram_, "uFresnel");
          if (loc >= 0) { float fv[4]={fR,fG,fB,fS}; myUniform4fv(loc, 1, fv); }
          loc = myGetUniformLocation(meshProgram_, "uUseNormalMap");
          if (loc >= 0) myUniform1i(loc, nme ? 1 : 0);
          loc = myGetUniformLocation(meshProgram_, "uNormalStrength");
          if (loc >= 0) myUniform1f(loc, nS);
        }
        // auto-test调试uniform (renderOnly也有, render路径补上)
        loc = myGetUniformLocation(meshProgram_, "uDebugMode");
        if (loc >= 0) myUniform1i(loc, debugMode_);
        loc = myGetUniformLocation(meshProgram_, "uTestFlags");
        if (loc >= 0) myUniform1i(loc, testFlags_);
        glActiveTexture(GL_TEXTURE0);

        myBindVertexArray(gpu_->dummyVAO);
        const uint32_t mask = drawTypeMask_;
        // Pass 1a0: 鍐伴浌涓嶉€忔槑鍐欐繁搴?鈫?绔嬩綋閬尅 (鍫垫紡缂濊鎰?
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        if (myDepthMask) myDepthMask(GL_TRUE);
        if (meshCounts_[8] > 0 && (mask & (1u << 8)) != 0) {
            loc = myGetUniformLocation(meshProgram_, "uCurrentType");
            myUniform1i(loc, 8);
            myDrawArraysInstanced(GL_TRIANGLES, 0, meshCounts_[8], renderInstanceCount_);
        }
        if (myDepthMask) myDepthMask(GL_FALSE);
        // Pass 1a: 单draw-call渲染所有mesh类型 (shader中按粒子type自动选择mesh范围)
        // 合并前: 每种type一个draw call (最多9个), 合并后: 1个draw call
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        // v35b: 透明面Z-sort — 关闭深度写入(避免透明面闪烁)
        // 昆虫翅膀绘制顺序由mesh顶点顺序保证: 后翅先画→前翅后画→前翅覆盖
        if (myDepthMask) myDepthMask(GL_FALSE);
        glDisable(GL_DEPTH_TEST);
        {
            // 计算Pass 1a需要渲染的最大顶点数 (昆虫单变体最大)
            int maxDraw = 0;
            for (int t = 0; t < (int)ParticleType::Count; t++) {
                if (meshCounts_[t] <= 0) continue;
                if (t == 6 || t == 8 || t == 9 || t == 10 || t == 13 || t == 14 || t == 15) continue;
                if ((mask & (1u << t)) == 0) continue;
                int dc = meshCounts_[t];
                if (t == (int)ParticleType::Insect)
                    dc = meshCounts_[t] / 10;
                if (dc > maxDraw) maxDraw = dc;
            }
            if (maxDraw > 0) {
                // uCurrentType=-1: shader按粒子自身type选择mesh范围
                loc = myGetUniformLocation(meshProgram_, "uCurrentType");
                myUniform1i(loc, -1);

                // === 发光昆虫(isv>=8)光晕溢出: 先渲染放大halo mesh (over blend) ===
                // uHaloPass=1: mesh顶点放大1.8x, FS输出halo色低alpha → 溢出到mesh外
                // uHaloPass=0: 正常翅膀渲染
                // 非additive: GL_ONE,GL_ONE_MINUS_SRC_ALPHA (premultiplied over)
                loc = myGetUniformLocation(meshProgram_, "uHaloPass");
                if (loc >= 0) {
                    myUniform1i(loc, 1);
                    myDrawArraysInstanced(GL_TRIANGLES, 0, maxDraw, renderInstanceCount_);
                    myUniform1i(loc, 0);
                }
                myDrawArraysInstanced(GL_TRIANGLES, 0, maxDraw, renderInstanceCount_);
            }
        }
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        myBindVertexArray(0);
    }

    // ===== Pass 2: Billboard (Snow/Spark/Firefly/Lightning/Fire/Firework) =====
    const uint32_t bbMask = (1u << 4) | (1u << 5) | (1u << 6) | (1u << 9) | (1u << 10) | (1u << 13);
    // 昆虫(type=16)的星尘粒子是type=4 Spark，由compute shader动态生成
    // 当有昆虫emitter时，即使没有独立的Spark emitter，也需要渲染Pass 2的Spark粒子
    const bool needBillboard = (drawTypeMask_ & bbMask) != 0 || (drawTypeMask_ & (1u << 16)) != 0;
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
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeVfx_[0][0]);
        // per-type 光照/菲涅耳/法线数组 (per-emitter → per-type)
        loc = myGetUniformLocation(gpu_->renderProgram, "uTypeLight[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeLight_[0][0]);
        loc = myGetUniformLocation(gpu_->renderProgram, "uTypeFresnel[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeFresnel_[0][0]);
        loc = myGetUniformLocation(gpu_->renderProgram, "uTypeNormalWind[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeNormalWind_[0][0]);
        loc = myGetUniformLocation(gpu_->renderProgram, "uEnvWind");
        if (loc >= 0) myUniform2f(loc, env_.windBaseX + env_.breezeWindX + env_.airwaveWindX, env_.windBaseY + env_.breezeWindY + env_.airwaveWindY);
        loc = myGetUniformLocation(gpu_->renderProgram, "uFireWindFactor");
        if (loc >= 0) myUniform1f(loc, fireWindFactorFromEmitters(emitters_));
        loc = myGetUniformLocation(gpu_->renderProgram, "uFwTrail");
        if (loc >= 0) myUniform1f(loc, typeVfx_[13][1]);
        // 妫夎姳鐧戒簯鍏夌収鏂瑰悜
        loc = myGetUniformLocation(gpu_->renderProgram, "uLightDir");
        if (loc >= 0) myUniform3f(loc, lightDirRoll_, lightDirPitch_, lightDirStr_);
        loc = myGetUniformLocation(gpu_->renderProgram, "uEnvAmbient");
        if (loc >= 0) myUniform3f(loc, envAmbientR_, envAmbientG_, envAmbientB_);
        loc = myGetUniformLocation(gpu_->renderProgram, "uEnvAmbientCoef");
        if (loc >= 0) myUniform1f(loc, envAmbientCoef_);
        {
            // 闂數鍏夋檿: 鐩存帴鐢?emitter RGB (绂佽壊鐩稿線杩?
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
        // 独立Worley循环纹理 (TEXTURE3)
        glActiveTexture(GL_TEXTURE0 + 3);
        glBindTexture(GL_TEXTURE_2D, worleyCycleTex_);
        loc = myGetUniformLocation(gpu_->renderProgram, "uWorleyCycleTex");
        if (loc >= 0) myUniform1i(loc, 3);
        glActiveTexture(GL_TEXTURE0);

        // Pass 2a: 闈炲彂鍏?billboard
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        myBindVertexArray(gpu_->dummyVAO);
        myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, renderInstanceCount_);
        myBindVertexArray(0);

        // Pass 2b: 鍙戝厜 billboard additive
        loc = myGetUniformLocation(gpu_->renderProgram, "uSkipMeshTypes");
        myUniform1i(loc, 2);
        myBlendFunc(GL_SRC_ALPHA, GL_ONE);
        myBindVertexArray(gpu_->dummyVAO);
        myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, renderInstanceCount_);
        myBindVertexArray(0);
    }

    glDisable(GL_BLEND);
    glUseProgram(0);
}

// ============================================================================
// 娴嬭瘯鎺ュ彛: 娉ㄥ叆鍗曠矑瀛?+ 浠呮覆鏌?
// ============================================================================
void ParticleSystem::injectSingleParticle(int type, int texIdx, float hue,
                                          float lightness, float size, float posZ,
                                          float rollDeg, float pitchDeg) {
    if (!gpu_ || !initialized_) return;
    lastInjectType_ = type;
    // Particle甯冨眬: 6脳vec4 = 24 floats = 96 bytes
    //   posSize    xyz=3D pos, w=size
    //   velLife    xyz=3D vel, w=life
    //   rotation   x=roll, y=pitch, z=initLife, w=rollVel
    //   angVel     x=pitchVel, y=seed, z=flatness, w=yawVel
    //   typeColor  x=type, y=texIdx, z=hue, w=lightness
    //   extra      x=alpha, yzw=unused
    float particle[24] = {};
    particle[0] = 0.0f;       // pos.x = 灞忓箷涓績
    particle[1] = 0.0f;       // pos.y = 灞忓箷涓績
    particle[2] = posZ;       // pos.z
    particle[3] = size;       // size
    // 浣撶Н鐗规晥娉ㄥ叆鎴愮啛鎬?(涓瀵垮懡), 閬垮厤鍑虹敓甯?姝讳骸甯х硦寮勯獙鏀朵笌瑙傛劅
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
    else if (type == 16) { age01 = 0.5f; } // Insect: 中段寿命, 避免birthFade=0导致endFade=0
    particle[4] = velX;
    particle[5] = velY;
    particle[6] = velZ;
    particle[7] = initLife * (1.0f - age01); // remaining life
    particle[8] = rollDeg * 3.14159265f / 180.0f;   // roll (弧度)
    particle[9] = pitchDeg * 3.14159265f / 180.0f;  // pitch (弧度)
    particle[10] = initLife;
    particle[11] = 0.0f;      // rollVel = 0
    // shapeParam: 鍙剁摚=aspect; 浣撶Н鎾炲嚮寮哄害; 鍏朵粬=flatness
    float shapeParam = 0.0f;
    switch (type) {
        case 0: { // Leaf: 鏍规嵁texIdx鏌spect ratio
            float la[10]={0.35f,1.08f,0.40f,1.05f,1.28f,1.05f,1.14f,0.59f,0.55f,0.65f};
            int vi = texIdx; // 0-9 瀵瑰簲10绉嶅彾瀛?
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
        case 16: shapeParam = (float)std::max(0, texIdx - 148); break; // Insect: variant index (0~9)
    }
    particle[12] = 0.0f;      // pitchVel = 0
    particle[13] = (testSeed_ >= 0) ? (float)testSeed_ : (float)(rand() % 100000); // seed 鈥?auto-test鍥哄畾/杩愯鏃堕殢鏈?
    particle[14] = shapeParam; // shapeParam (aspect/flatness)
    particle[15] = 0.0f;      // yawVel
    // hue 缂栫爜灏忔暟閮ㄥ垎涓洪ケ鍜屽害 (涓庡彂灏勮矾寰勪竴鑷?
    // hue<0: 闅忔満妯″瀷鍝ㄥ叺 鈫?GPU 鐢ㄨ创鍥剧粡鍏歌壊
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
        particle[18] = -1.0f; // 闅忔満妯″瀷鍝ㄥ叺
        particle[19] = 1.0f;
    } else {
        particle[18] = floorf(hue) + std::min(sat, 0.99f);
        particle[19] = lightness;
    }
    particle[20] = 1.0f;       // extra.x = alpha (榛樿涓嶉€忔槑)
    particle[21] = 0.0f;
    particle[22] = 0.0f;
    // extra.w: 闆ㄧ浉浣?/ 鐙珛姘磋姳=1 / 鐙珛姘存尝=2
    if (type == 14) particle[23] = 1.0f;
    else if (type == 15) particle[23] = 2.0f;
    else particle[23] = 0.0f;

    // 鍐欏叆绮掑瓙0, 鍏朵綑绮掑瓙淇濇寔life=0(姝讳骸)
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    // 鍏堟竻闆舵暣涓猙uffer (纭繚鍙湁1涓椿璺冪矑瀛?
    std::vector<uint8_t> zeroData((size_t)maxParticles_ * PARTICLE_SIZE, 0);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, zeroData.size(), zeroData.data());
    // 鍐欏叆绮掑瓙0
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, PARTICLE_SIZE, particle);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void ParticleSystem::renderOnly(uint32_t textureAtlas) {
    if (!gpu_ || !initialized_) return;

    // 鍗曠矑瀛愭敞鍏ヨ矾寰? 浠?1 涓疄渚? 閬垮厤鎸夋弧姹犲疄渚嬪寲鎷栧灝 GPU
    renderInstanceCount_ = 1;

    // 无发射器时仍给特效默认值, 避免 uTypeVfx/uTypeLight 全0
    for (int i = 0; i < (int)ParticleType::Count; i++) {
        if (typeVfx_[i][3] < 0.5f) {
            float a, b, c;
            getDefaultVfx((ParticleType)i, a, b, c);
            typeVfx_[i][0] = a; typeVfx_[i][1] = b; typeVfx_[i][2] = c;
            if (i == (int)ParticleType::Lightning)
                typeVfx_[i][3] = getDefaultVfxD(ParticleType::Lightning);
            else
                typeVfx_[i][3] = getDefaultParams((ParticleType)i).sizeBase;
        }
        // per-type 光照默认值 (无emitter时用全局值, 确保renderOnly不黑)
        if (typeLight_[i][2] < 0.01f) {
            typeLight_[i][0] = lightDirRoll_;
            typeLight_[i][1] = lightDirPitch_;
            typeLight_[i][2] = lightDirStr_;
            typeLight_[i][3] = envAmbientCoef_;
        }
    }

    GLint loc;
    glViewport(0, 0, screenW_, screenH_);
    glEnable(GL_BLEND);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_CULL_FACE);
    // v35b: 透明面Z-sort — 关闭深度测试+写入, 纯靠mesh顶点顺序(painter's algorithm)
    glDisable(GL_DEPTH_TEST);
    if (myDepthMask) myDepthMask(GL_FALSE);

    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textureAtlas);

    flushMaskTextures();

    // ===== Pass 0a: 鍏ㄥ浘姘存尝 (楠屾敹/娉ㄥ叆) =====
    if (lastInjectType_ == 15 || lastInjectType_ == 14)
        drawFullscreenRipples(true);

    // ===== Pass 0b: 闆?鈥?绾叏灞?FS (楠屾敹/娉ㄥ叆) =====
    if (lastInjectType_ == 7)
        drawFullscreenRain(true);

    // ===== Pass 1: 3D Mesh (娉ㄥ叆绫诲瀷; 璺宠繃闆?鏃ф按鑺辨按娉? =====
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
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeVfx_[0][0]);
        // per-type 光照/菲涅耳/法线数组
        loc = myGetUniformLocation(meshProgram_, "uTypeLight[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeLight_[0][0]);
        loc = myGetUniformLocation(meshProgram_, "uTypeFresnel[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeFresnel_[0][0]);
        loc = myGetUniformLocation(meshProgram_, "uTypeNormalWind[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeNormalWind_[0][0]);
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
        // 鏂瑰悜鍏夌収 (妫夎姳鐧戒簯鍚庡鐞嗙敤)
        loc = myGetUniformLocation(meshProgram_, "uLightDir");
        if (loc >= 0) myUniform3f(loc, lightDirRoll_, lightDirPitch_, lightDirStr_);
        // v50: 全局环境光颜色(图片平均色) + 环境光系数
        loc = myGetUniformLocation(meshProgram_, "uEnvAmbient");
        if (loc >= 0) myUniform3f(loc, envAmbientR_, envAmbientG_, envAmbientB_);
        loc = myGetUniformLocation(meshProgram_, "uEnvAmbientCoef");
        if (loc >= 0) myUniform1f(loc, envAmbientCoef_);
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
        // 独立Worley循环纹理 (TEXTURE3)
        glActiveTexture(GL_TEXTURE0 + 3);
        glBindTexture(GL_TEXTURE_2D, worleyCycleTex_);
        loc = myGetUniformLocation(meshProgram_, "uWorleyCycleTex");
        if (loc >= 0) myUniform1i(loc, 3);
        // Perlin法线贴图纹理 (TEXTURE4)
        glActiveTexture(GL_TEXTURE0 + 4);
        // v37: 菲涅耳散射参数 (从第一个emitter读取)
        {
          float fR=0, fG=0, fB=0, fS=0; bool nme=true; float nS=0.3f;
          if (!emitters_.empty()) { const auto& e0=emitters_[0]; fR=e0.fresnelR; fG=e0.fresnelG; fB=e0.fresnelB; fS=e0.fresnelStrength; nme=e0.normalMapEnabled; nS=e0.normalStrength; }
          loc = myGetUniformLocation(meshProgram_, "uFresnel");
          if (loc >= 0) { float fv[4]={fR,fG,fB,fS}; myUniform4fv(loc, 1, fv); }
          loc = myGetUniformLocation(meshProgram_, "uUseNormalMap");
          if (loc >= 0) myUniform1i(loc, nme ? 1 : 0);
          loc = myGetUniformLocation(meshProgram_, "uNormalStrength");
          if (loc >= 0) myUniform1f(loc, nS);
        }
        loc = myGetUniformLocation(meshProgram_, "uDebugMode");
        if (loc >= 0) myUniform1i(loc, debugMode_);
        loc = myGetUniformLocation(meshProgram_, "uTestFlags");
        if (loc >= 0) myUniform1i(loc, testFlags_);
        glActiveTexture(GL_TEXTURE0);
        myBindVertexArray(gpu_->dummyVAO);
        // 单draw-call: 合并所有mesh类型的渲染
        // lastInjectType_ >= 0 时只渲染该type, 否则渲染所有type
        {
            int curType = -1; // -1 = 按粒子自身type渲染
            int maxDraw = 0;
            if (lastInjectType_ >= 0 && lastInjectType_ < (int)ParticleType::Count) {
                curType = lastInjectType_;
                int dc = meshCounts_[curType];
                if (curType == (int)ParticleType::Insect)
                    dc = meshCounts_[curType] / 10;
                maxDraw = dc;
            } else {
                for (int t = 0; t < (int)ParticleType::Count; t++) {
                    if (meshCounts_[t] <= 0) continue;
                    int dc = meshCounts_[t];
                    if (t == (int)ParticleType::Insect)
                        dc = meshCounts_[t] / 10;
                    if (dc > maxDraw) maxDraw = dc;
                }
            }
            if (maxDraw > 0) {
                myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                loc = myGetUniformLocation(meshProgram_, "uCurrentType");
                myUniform1i(loc, curType);

                // === 发光昆虫(isv>=8)光晕溢出: 先渲染放大halo mesh (over blend) ===
                // uHaloPass=1: mesh顶点放大1.6x, FS输出halo色低alpha → 溢出到mesh外
                // uHaloPass=0: 正常翅膀渲染
                // 非additive: 用GL_ONE,GL_ONE_MINUS_SRC_ALPHA (premultiplied over)
                {
                    loc = myGetUniformLocation(meshProgram_, "uHaloPass");
                    dbgPrint("[particle_render] uHaloPass loc=%d maxDraw=%d renderInst=%d\n",
                             loc, maxDraw, renderInstanceCount_);
                    if (loc >= 0) {
                        myUniform1i(loc, 1);
                        myDrawArraysInstanced(GL_TRIANGLES, 0, maxDraw, renderInstanceCount_);
                        myUniform1i(loc, 0);
                    }
                }
                myDrawArraysInstanced(GL_TRIANGLES, 0, maxDraw, renderInstanceCount_);
            }
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        myBindVertexArray(0);
    }
    }
    }
    // ===== Pass 2: Billboard娓叉煋 =====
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
    if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeVfx_[0][0]);
    // per-type 光照/菲涅耳/法线数组
    loc = myGetUniformLocation(gpu_->renderProgram, "uTypeLight[0]");
    if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeLight_[0][0]);
    loc = myGetUniformLocation(gpu_->renderProgram, "uTypeFresnel[0]");
    if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeFresnel_[0][0]);
    loc = myGetUniformLocation(gpu_->renderProgram, "uTypeNormalWind[0]");
    if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeNormalWind_[0][0]);
    loc = myGetUniformLocation(gpu_->renderProgram, "uEnvWind");
    if (loc >= 0) myUniform2f(loc, env_.windBaseX + env_.breezeWindX, env_.windBaseY + env_.breezeWindY);
    loc = myGetUniformLocation(gpu_->renderProgram, "uFireWindFactor");
    if (loc >= 0) myUniform1f(loc, fireWindFactorFromEmitters(emitters_));
    loc = myGetUniformLocation(gpu_->renderProgram, "uFwTrail");
    if (loc >= 0) myUniform1f(loc, typeVfx_[13][1]);
    loc = myGetUniformLocation(gpu_->renderProgram, "uLightDir");
    if (loc >= 0) myUniform3f(loc, lightDirRoll_, lightDirPitch_, lightDirStr_);
    loc = myGetUniformLocation(gpu_->renderProgram, "uEnvAmbient");
    if (loc >= 0) myUniform3f(loc, envAmbientR_, envAmbientG_, envAmbientB_);
    loc = myGetUniformLocation(gpu_->renderProgram, "uEnvAmbientCoef");
    if (loc >= 0) myUniform1f(loc, envAmbientCoef_);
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
    // 独立Worley循环纹理 (TEXTURE3)
    glActiveTexture(GL_TEXTURE0 + 3);
    glBindTexture(GL_TEXTURE_2D, worleyCycleTex_);
    loc = myGetUniformLocation(gpu_->renderProgram, "uWorleyCycleTex");
    if (loc >= 0) myUniform1i(loc, 3);
    // Perlin法线贴图纹理 (TEXTURE4)
    glActiveTexture(GL_TEXTURE0 + 4);
    glBindTexture(GL_TEXTURE_2D, perlinNormalTex_);
    loc = myGetUniformLocation(gpu_->renderProgram, "uPerlinNormalTex");
    if (loc >= 0) myUniform1i(loc, 4);
    glActiveTexture(GL_TEXTURE0);

    // Pass 2a: 闈炲彂鍏夌被鍨?(normal alpha blend)
    loc = myGetUniformLocation(gpu_->renderProgram, "uSkipMeshTypes");
    myUniform1i(loc, 1);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    myBindVertexArray(gpu_->dummyVAO);
    myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, renderInstanceCount_);
    myBindVertexArray(0);

    // Pass 2b: 鍙戝厜绫诲瀷 (additive blend)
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
