// ============================================================================
// particle_system_opengl.cpp 鈥?绾疓PU绮掑瓙绯荤粺 OpenGL瀹炵幇
//
// 鎶€鏈鐐?
//   1. SSBO存储所有粒子数据 (位置/速度/寿命/类型/颜色)
//   2. Compute Shader并行物理: 重力+风场(Perlin)+阻力+碰撞
//   3. 空闲列表管理粒子回收 (atomicAdd)
//   4. 实例化渲染 1个Quad per particle, billboard朝向相机
//   5. 纹理图集采样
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
#include <chrono>
#include <vector>
#include <algorithm>
#include <initializer_list>

// GL 4.3+ 鍑芥暟鎸囬拡 (compute shader, SSBO)
// imgui loader只提供基础GL函数, compute shader相关需手动加载
namespace particles {

namespace {
bool isWindEmitBoostType(ParticleType t) {
    return t == ParticleType::Leaf || t == ParticleType::Petal
        || t == ParticleType::Dandelion || t == ParticleType::Paper
        || t == ParticleType::Spark;
}
// #1755(风主#8298): 「最大粒子数」是硬上限 — 所有类型(含落叶/花瓣/蒲公英/纸片/
// 火星五大加速类)活粒子数恒 ≤ em.maxParticles, 任何情况不得膨胀。
// 旧#1726把微风/低音boost(×1..32)同时乘进每发射器配额/aliveLimit/csRange →
// 音浪期间活粒子最高32倍于面板值(8→256)。现在boost只加速发射率(补员速度,
// 且保留#1726b发射率<1严格不加速/流星不加速门控), 数量上限严格=参数值。
float particleEmitBoost() {
    float bass = plugins().bassBurstEmitMult();
    float breeze = getBreezeEmitMult();
    return (bass > breeze) ? bass : breeze;
}
// #1726: 发射随机数 (xorshift32; 主线程 uploadEmitterData 单点调用)
static uint32_t s_emitRng = 0x9E3779B9u;
float s_emitRand01() {
    s_emitRng ^= s_emitRng << 13; s_emitRng ^= s_emitRng >> 17; s_emitRng ^= s_emitRng << 5;
    return (float)(s_emitRng >> 8) / 16777216.0f;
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
typedef void (*PFN_UNIFORM1FV)(GLint, GLsizei, const GLfloat*); // #1686b: uTypeWindFactor[17]
typedef void (*PFN_DEPTHMASK)(GLboolean);
typedef void (*PFN_DEPTHFUNC)(GLenum);
typedef GLint (*PFN_GETUNIFORMLOCATION)(GLuint, const GLchar*);
typedef void (*PFN_CLEARBUFFERSUBDATA)(GLenum, GLenum, GLintptr, GLsizeiptr, GLenum, GLenum, const void*);
// #1699R6h9: RG32F等GL3.0+内部格式必须走驱动入口 — 直接符号调用在Windows上是
// opengl32.dll 的 GL1.1 generic dispatch, 不认识新 enum → GL_INVALID_ENUM + 纹理无storage
typedef void (*PFN_TEXIMAGE2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*);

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
static PFN_UNIFORM1FV       myUniform1fv = nullptr; // #1686b
static PFN_CLEARBUFFERSUBDATA myClearBufferSubData = nullptr;
static PFN_TEXIMAGE2D       myTexImage2D = nullptr; // #1699R6h9: 驱动入口 (RG32F)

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
#ifndef GL_COMMAND_BARRIER_BIT
#define GL_COMMAND_BARRIER_BIT 0x0040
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
#ifndef GL_R32UI
#define GL_R32UI 0x8236
#endif
#ifndef GL_RED_INTEGER
#define GL_RED_INTEGER 0x8D94
#endif
#ifndef GL_UNSIGNED_INT
#define GL_UNSIGNED_INT 0x1405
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
// #1778: warmupCompute 代理mask纹理所需常量 (imgl3w loader 未覆盖)
#ifndef GL_R8
#define GL_R8 0x8229
#endif
#ifndef GL_RED
#define GL_RED 0x1903
#endif
#ifndef GL_TEXTURE7
#define GL_TEXTURE7 0x84C7
#endif

typedef void (*PFN_COPYBUFFERSUBDATA)(GLenum, GLenum, GLintptr, GLintptr, GLsizeiptr);
static PFN_COPYBUFFERSUBDATA myCopyBufferSubData = nullptr;
// R3d: fence 非阻塞探测 (#8090 compact计数异步回读)
#ifndef GL_SYNC_GPU_COMMANDS_COMPLETE
#define GL_SYNC_GPU_COMMANDS_COMPLETE 0x9117
#endif
#ifndef GL_ALREADY_SIGNALED
#define GL_ALREADY_SIGNALED 0x911A
#endif
#ifndef GL_CONDITION_SATISFIED
#define GL_CONDITION_SATISFIED 0x911B
#endif
#ifndef GL_TIMEOUT_EXPIRED
#define GL_TIMEOUT_EXPIRED 0x911C
#endif
#ifndef GL_WAIT_FAILED
#define GL_WAIT_FAILED 0x911D
#endif
typedef void*  (*PFN_FENCESYNC)(GLenum, GLbitfield);
typedef GLenum (*PFN_CLIENTWAITSYNC)(void*, GLbitfield, unsigned long long);
typedef void   (*PFN_DELETESYNC)(void*);
static PFN_FENCESYNC myFenceSync = nullptr;
static PFN_CLIENTWAITSYNC myClientWaitSync = nullptr;
static PFN_DELETESYNC myDeleteSync = nullptr;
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
    myFenceSync = (PFN_FENCESYNC)getGLFunc("glFenceSync");
    myClientWaitSync = (PFN_CLIENTWAITSYNC)getGLFunc("glClientWaitSync");
    myDeleteSync = (PFN_DELETESYNC)getGLFunc("glDeleteSync");
    myClearBufferSubData = (PFN_CLEARBUFFERSUBDATA)getGLFunc("glClearBufferSubData");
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
    myUniform1fv = (PFN_UNIFORM1FV)getGLFunc("glUniform1fv"); // #1686b
    myGenFramebuffers = (PFN_GENFRAMEBUFFERS)getGLFunc("glGenFramebuffers");
    myDeleteFramebuffers = (PFN_DELETEFRAMEBUFFERS)getGLFunc("glDeleteFramebuffers");
    myBindFramebuffer = (PFN_BINDFRAMEBUFFER)getGLFunc("glBindFramebuffer");
    myFramebufferTexture2D = (PFN_FRAMEBUFFERTEXTURE2D)getGLFunc("glFramebufferTexture2D");
    myCheckFramebufferStatus = (PFN_CHECKFRAMEBUFFERSTATUS)getGLFunc("glCheckFramebufferStatus");
    myTexImage2D = (PFN_TEXIMAGE2D)getGLFunc("glTexImage2D"); // #1699R6h9: RG32F必须驱动入口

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
// 保留以便调试; 外部测试程序复用, 默认走 glShaderCache::buildProgram*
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
// #1591: 落盘仅在日志开启时（--debug/--log/--test-all/--auto-test）
        if (logDebugEnabled()) {
            FILE* ef = fopen("C:\\Tools\\fcc\\particle_shader_error.txt", "ab");
            if (ef) {
                fprintf(ef, "\n---- type=0x%x ----\n%s\n", (unsigned)type, log);
                fclose(ef);
            }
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
        if (logDebugEnabled()) {
            FILE* ef = fopen("C:\\Tools\\fcc\\particle_shader_error.txt", "ab");
            if (ef) {
                fprintf(ef, "\n---- LINK ----\n%s\n", log);
                fclose(ef);
            }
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
    // 粒子数据 SSBO (binding=0)
    GLuint particleSSBO = 0;
    // 绌洪棽鍒楄〃 SSBO (binding=1)
    GLuint freeListSSBO = 0;
    // 璁℃暟鍣?SSBO (binding=2): [freeCount, aliveCount, ...]
    GLuint counterSSBO = 0;
    // 収灏鍣ㄦ暟鎹?SSBO (binding=3)
    GLuint emitterSSBO = 0;

    // GPU-driven compact 渲染: 活粒子索引分类压缩 (mesh/billboard双列表)
    GLuint compactProgram = 0;        // CS: 扫描窗口→双索引列表+分类计数(下帧回读)
    GLuint sortProgram = 0;           // CS: v58b meshIdx bitonic深度排序 (纯排序)
    GLuint bbSortProgram = 0;         // CS: v58b bbIdx bitonic深度排序 (键含视角俯仰旋转)
    GLuint fillSentinelProgram = 0;   // CS: v58b 排序前物理填0xffffffff哨兵 (防条目丢失)
    GLuint meshIndexSSBO = 0;   // binding=6: mesh pass 活粒子索引 (t0,1,2,3,8,11,12,16)
    GLuint bbIndexSSBO = 0;     // binding=8: billboard pass 活粒子索引 (t4,5,6,9,10,13)
    GLuint hailIndexSSBO = 0;   // binding=9: v58 冰雹专属索引 (排序后meshIdx顺序≠分类顺序)
    // #1699: 鱼群(t6)专属索引 — 同冰雹理由: meshIdx共享链(bitonic sort/sentinel)对新类型顺序不稳定,
    // 特写/正式场景下偶发整鱼不可见; 独立列表绕开共享排序链, compact直写→直绘
    GLuint fishIndexSSBO = 0;   // binding=10
    GLuint counterAliveSSBO = 0; // binding=7: [meshAlive, bbAlive, hailAlive, fishAlive] (帧首回读)
    // #1683: 2Hz统计回读异步中转 — GPU端copy入此buffer(命令流异步),
    // CPU读上一次拷贝(零等待), 消除直接回读counterSSBO的GPU排空阻塞(500ms尖峰)
    GLuint counterReadSSBO = 0;
    bool counterCopyIssued = false; // 首个周期无旧拷贝可读(随init/shutdown复位)
    // R3d(#8090 50fps断崖修复): compact分类计数异步回读 — GPU端copy到中转buffer,
    // 下帧帧首fence非阻塞探测(GL_CLIENT_WAIT timeout=0)完成后才读; 未完成沿用
    // 旧last*(GPU侧fillSentinel按真实alive填哨兵+VS cull, 多画槽全为哨兵, 无闪烁)。
    // v59的每帧glGetBufferSubData同步回读在GL+DX混载场景(布料CS+4K合成interop
    // 共享GPU)每帧强制CPU等GPU排空全部队列 → part=33ms, fps 176→25。
    GLuint counterAliveReadSSBO = 0;
    void* compactFence = nullptr; // GLsync (探测一次消费一次)
    // #1778-R2: 异步warmup fence — stage1提交dispatch序列后由stage37轮询,
    // GPU侧per-thread绑定(~2s)消化完成后signaled, 粒子开跑(主循环零冻结)
    void* warmFence = nullptr;

    // Compute shaders
    GLuint physicsProgram = 0;
    GLuint emitProgram = 0;
    GLuint defragProgram = 0; // #1766-R6: 帧首 freeList 全量重建 CS

    // 娓叉煋绋嬪簭
    GLuint renderProgram = 0;
    // Quad VAO (空VAO, 顶点数据从SSBO生成)
    GLuint dummyVAO = 0;

    int maxParticles = 0;
    // #1766-R3: 每槽epoch SSBO — 安全环抢索取bump + 槽主写回比对(防96B撕裂)
    GLuint slotEpochSSBO = 0;
    bool initialized = false;
};

// ============================================================================
// 绮掑瓙绯荤粺瀹炵幇
// ============================================================================

// 每粒子 96字节 (6*vec4)
static constexpr int PARTICLE_SIZE = 96; // 6 * vec4 = 96 bytes (v3: +extra.alpha)

// #1766(风主#8321"第一/二批烟花巨量爆发crackle"): 弹体数会话上限 —
// 成长改按活跃发射时间 +20/s (对齐原版~1发/s的maxSize+=20节奏; 旧+20/发在
// 发射率3-30/s时160→350只要0.3-3.3s=首两批即出350巨弹); 无烟花发射器时回落
// 160, 重开烟花/切图重新渐进 (旧static永不回落→重开即满350)。
static float s_fwMaxSize = 160.0f; // 勿从过低起步爬出劣质头几发

// #1766(风主#8321) 探针: fwSfx事件会话累计 (update消费点累加)
static uint32_t s_fwSfxTotals[4] = {0, 0, 0, 0};
void ParticleSystem::getFwSfxTotals(uint32_t out[4]) {
    for (int i = 0; i < 4; i++) out[i] = s_fwSfxTotals[i];
}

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
    // 初始化所有粒子为"死亡"状态(life=0)
    // #1778 Z6c-v2: GPU端清零(96MB CPU memset+上传约50ms在启动关键路径,
    // 拖慢worker GL就绪; GL_R32UI清零值=0对任意字节布局等价全零)
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 (GLsizeiptr)maxParticles * PARTICLE_SIZE, nullptr,
                 GL_DYNAMIC_COPY);
    if (myClearBufferSubData) {
        static const uint32_t zero = 0;
        myClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, 0,
                             (GLsizeiptr)maxParticles * PARTICLE_SIZE,
                             GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);
    } else {
        // 回退路径 (GL<4.3 或函数指针缺失)
        std::vector<uint8_t> zeroData((size_t)maxParticles * PARTICLE_SIZE, 0);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, zeroData.size(), zeroData.data());
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // ---- 鍒涘缓绌洪棽鍒楄〃SSBO ----
    glGenBuffers(1, &gpu_->freeListSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->freeListSSBO);
// 初始空闲列表包含所有粒子索引
// 逆序初始化: freeIndices[0]=N-1, ..., freeIndices[N-1]=0
// emit从栈末尾pop → 第一个分配的是freeIndices[N-1]=0 (索引0)
    // 这样活跃粒子聚集在低索引, 提高遍历效率(test_runner/render)
    std::vector<uint32_t> freeIndices(maxParticles);
    for (int i = 0; i < maxParticles; i++) freeIndices[i] = maxParticles - 1 - i;
    glBufferData(GL_SHADER_STORAGE_BUFFER, maxParticles * sizeof(uint32_t),
                 freeIndices.data(), GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 创建计数器SSBO ----
    // [0]=freeCount, [1]=aliveCount, [2..33]=emitterAlive[32], [34..37]=fwSfx[4],
// [38]=fwRing, [39..48]=fwKindAlive[10] → 共49个uint
    glGenBuffers(1, &gpu_->counterSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
std::vector<uint32_t> counters(56, 0); // 56留余量(历史含多字段, 不缩减免影响子程序)
    counters[0] = (uint32_t)maxParticles; // freeCount
    glBufferData(GL_SHADER_STORAGE_BUFFER, counters.size() * sizeof(uint32_t),
                 counters.data(), GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- #1766-R3: 每槽epoch SSBO (全零, 单调递增永不清零) ----
    glGenBuffers(1, &gpu_->slotEpochSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->slotEpochSSBO);
    std::vector<uint32_t> zeroEpoch((size_t)maxParticles, 0);
    glBufferData(GL_SHADER_STORAGE_BUFFER, zeroEpoch.size() * sizeof(uint32_t),
                 zeroEpoch.data(), GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 创建发射器SSBO ----
    glGenBuffers(1, &gpu_->emitterSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->emitterSSBO);
// 预分配最大32个发射器 (每个224字节: 14×vec4, 含#1655风场+#1667光照/各向异性/法线+#7949 emitShift+#1699R6视角/水面标志)
    glBufferData(GL_SHADER_STORAGE_BUFFER, 32 * 224, nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 编译Compute Shaders (走GL program binary cache) ----
    // #1778 Z6c-v2: physics(485KB bin解析~35ms)懒加载 — physDeferred窗口内
    // update()的glUseProgram(0)/uniform查询均为no-op, 真正加载推迟到
    // warmupComputeImpl(stage=2, part2 phys JIT前) — 不占启动关键路径
    gpu_->emitProgram = glShaderCache::buildProgramCS("particle_emit", kCS_Emit());
    if (!gpu_->emitProgram) { shutdown(); return false; }

    // #1766-R6: 帧首 freeList 全量重建 CS (排水困境根治, 详见 cs_defrag.glsl)
    gpu_->defragProgram = glShaderCache::buildProgramCS("particle_defrag", kCS_Defrag());
    if (!gpu_->defragProgram) { shutdown(); return false; }

    // ---- GPU-driven compact CS + 资源 ----
    gpu_->compactProgram = glShaderCache::buildProgramCS("particle_compact", kCS_Compact());
    if (!gpu_->compactProgram) { shutdown(); return false; }
    // v58: mesh pass 深度排序 CS (bitonic, 消除透明交叠闪烁)
    gpu_->sortProgram = glShaderCache::buildProgramCS("particle_meshsort", kCS_MeshSort());
    if (!gpu_->sortProgram) { shutdown(); return false; }
    // v58: billboard pass 深度排序 CS (雪花/火焰/烟花等交叠闪烁同理)
    gpu_->bbSortProgram = glShaderCache::buildProgramCS("particle_bbsort", kCS_BbSort());
    if (!gpu_->bbSortProgram) { shutdown(); return false; }
    // drawIndices: 双列表各=窗口最大值(maxParticles, 安全侧)
    glGenBuffers(1, &gpu_->meshIndexSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->meshIndexSSBO);
    glBufferData(GL_SHADER_STORAGE_BUFFER, (size_t)maxParticles * sizeof(uint32_t),
                 nullptr, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    glGenBuffers(1, &gpu_->bbIndexSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->bbIndexSSBO);
    glBufferData(GL_SHADER_STORAGE_BUFFER, (size_t)maxParticles * sizeof(uint32_t),
                 nullptr, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // v58: 冰雹专属索引列表 (排序后 meshIdx 前 N 槽不再保证是冰雹)
    glGenBuffers(1, &gpu_->hailIndexSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->hailIndexSSBO);
    glBufferData(GL_SHADER_STORAGE_BUFFER, (size_t)maxParticles * sizeof(uint32_t),
                 nullptr, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // #1699: 鱼群(t6)专属索引列表 (binding=10)
    glGenBuffers(1, &gpu_->fishIndexSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->fishIndexSSBO);
    glBufferData(GL_SHADER_STORAGE_BUFFER, (size_t)maxParticles * sizeof(uint32_t),
                 nullptr, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // 分类活数计数SSBO (binding=7): [meshAlive, bbAlive, hailAlive, fishAlive], render()帧首回读
    glGenBuffers(1, &gpu_->counterAliveSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterAliveSSBO);
    uint32_t initAlive[16] = {}; // 全零
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(initAlive), initAlive, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // #1683: 2Hz统计异步读中转buffer (56 uint, 与counterSSBO同构)
    glGenBuffers(1, &gpu_->counterReadSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterReadSSBO);
    glBufferData(GL_SHADER_STORAGE_BUFFER, 56 * sizeof(uint32_t), nullptr, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // R3d(#8090): compact分类计数异步回读中转 [meshAlive,bbAlive,hailAlive,fishAlive]
    glGenBuffers(1, &gpu_->counterAliveReadSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterAliveReadSSBO);
    uint32_t initAliveRead[4] = {};
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(initAliveRead), initAliveRead, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 渲染着色器 ----
    // #1778 Z6c-v2: renderProgram(279KB bin)懒加载 — billboard pass仅
    // bb类型场景使用(鱼/水波走mesh pass); ensure在render()/renderOnly()用点
    // (needBillboard时), 不占启动关键路径
    // gpu_->renderProgram = glShaderCache::buildProgramVSFS(...) — 懒加载

    // ---- 创建空VAO ----
    myGenVertexArrays(1, &gpu_->dummyVAO);

    gpu_->initialized = true;
    initialized_ = true;
    stats_.maxParticles = maxParticles;
    if (logDebugEnabled()) {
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
        if (gpu_->slotEpochSSBO) glDeleteBuffers(1, &gpu_->slotEpochSSBO); // #1766-R3
        if (gpu_->emitterSSBO) glDeleteBuffers(1, &gpu_->emitterSSBO);
        if (gpu_->meshIndexSSBO) glDeleteBuffers(1, &gpu_->meshIndexSSBO);
        if (gpu_->bbIndexSSBO) glDeleteBuffers(1, &gpu_->bbIndexSSBO);
        if (gpu_->hailIndexSSBO) glDeleteBuffers(1, &gpu_->hailIndexSSBO);
        if (gpu_->counterAliveSSBO) glDeleteBuffers(1, &gpu_->counterAliveSSBO);
        if (gpu_->counterReadSSBO) glDeleteBuffers(1, &gpu_->counterReadSSBO);
        if (gpu_->counterAliveReadSSBO) glDeleteBuffers(1, &gpu_->counterAliveReadSSBO);
        if (gpu_->compactFence && myDeleteSync) { myDeleteSync(gpu_->compactFence); gpu_->compactFence = nullptr; }
        if (gpu_->warmFence && myDeleteSync) { myDeleteSync(gpu_->warmFence); gpu_->warmFence = nullptr; } // #1778-R2
        if (gpu_->compactProgram) glDeleteProgram(gpu_->compactProgram);
        if (gpu_->sortProgram) glDeleteProgram(gpu_->sortProgram);
        if (gpu_->bbSortProgram) glDeleteProgram(gpu_->bbSortProgram);
        if (gpu_->physicsProgram) glDeleteProgram(gpu_->physicsProgram);
        if (gpu_->emitProgram) glDeleteProgram(gpu_->emitProgram);
        if (gpu_->defragProgram) glDeleteProgram(gpu_->defragProgram); // #1766-R6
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
// 展平所有mesh顶点到一个大SSBO
// 每顶点 2个vec4 = [xyz, u] [v, nx, ny, nz]
    struct GPUMeshVert { float x,y,z,u,v,nx,ny,nz; };
    std::vector<float> flatData;
    int totalVerts = 0;

    for (int i = 0; i < count && i < (int)ParticleType::Count; i++) {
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
// 无索引, 直接按顶点顺序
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

    // 创建/更新meshInfo SSBO (17个ivec4, 对应ParticleType::Count)
    if (!meshInfoSSBO_) glGenBuffers(1, &meshInfoSSBO_);
    int info[17*4] = {};
    // R10f(风主#8292指示): 非均匀变体偏移表 — 各变体tri数自由, 不再要求一致!
    // variantOffSSBO布局: [type*12+variant]=展开顶点流起始偏移,
    //                     [type*12+10]=末项(=本type展开总数), [+11]=max变体展开数
    if (!meshVarOffSSBO_) glGenBuffers(1, &meshVarOffSSBO_);
    {
        int vOff[17*12];
        for (int i = 0; i < 17*12; i++) vOff[i] = 0;
        for (int i = 0; i < count && i < (int)ParticleType::Count; i++) {
            const auto& mesh = meshes[i];
            if (mesh.variantOffsets.size() >= 2) {
                int nVar = (int)mesh.variantOffsets.size() - 1;   // 末项=总数
                if (nVar > 10) nVar = 10;
                int maxV = 0;
                for (int v = 0; v <= nVar; v++) {
                    int start = mesh.variantOffsets[v];
                    int end = (v < nVar) ? mesh.variantOffsets[v + 1]
                                         : mesh.variantOffsets[nVar];
                    if (v < 10) vOff[i*12 + v] = start;
                    int span = end - start;
                    if (span > maxV) maxV = span;
                }
                vOff[i*12 + 10] = mesh.variantOffsets[nVar];
                vOff[i*12 + 11] = maxV;
                meshVarMaxVerts_[i] = maxV;                      // draw count上限
                info[i*4+2] = 0;                                  // 0=VS切偏移表模式
            } else {
                meshVarMaxVerts_[i] = 0;                          // 旧均匀模式
            }
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, meshVarOffSSBO_);
        glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(vOff), vOff, GL_STATIC_DRAW);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    for (int i = 0; i < (int)ParticleType::Count; i++) {
        info[i*4]   = meshOffsets_[i];
        info[i*4+1] = meshCounts_[i];
    }
    // 昆虫type=16: .z = 每variant展开顶点数 (meshVerts按indices展开, 必须用indices数而非顶点数!)
    // R10f: variantOffsets非空时.z=0 (VS走偏移表模式, 下方已置0)
    if (meshVarMaxVerts_[5]  == 0) info[5*4+2]  = meshCounts_[5] / 10;   // 飞鸟: 10种独立mesh
    if (meshVarMaxVerts_[16] == 0) info[16*4+2] = meshCounts_[16] / 10;
    // #1699: 雪雹陨(t8)/鱼群(t6) 同构十变体合并mesh
    if (meshVarMaxVerts_[8]  == 0) info[8*4+2]  = meshCounts_[8] / 10;
    if (meshVarMaxVerts_[6]  == 0) info[6*4+2]  = meshCounts_[6] / 10;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, meshInfoSSBO_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(info), info, GL_STATIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

// 编译mesh渲染着色器 (如果还没编译)
    if (!meshProgram_) {
        dbgPrint("[particles] compiling mesh shader...\n"); fflush(stderr);
        meshProgram_ = glShaderCache::buildProgramVSFS("particle_mesh", kVS_ParticleMesh(), kFS_ParticleMesh());
        dbgPrint("[particles] mesh program: %d\n", (int)meshProgram_); fflush(stderr);
    }
    ensureRainProgram();
// 全图水波: DX11 后处理, 不在此初始化 GL 高度场
// 打印mesh数据统计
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
        // #1674: 火焰发射器销毁 → 无限寿命火焰粒子须随之消亡 (下一帧CS清除)
        if (emitters_[id].type == ParticleType::Fire)
            pendingKillFire_ = true;
        // #1749R3: 鸟顶格30=无限寿命同理 — 销毁鸟发射器时清除鸟粒子(火焰同语义,
        // 防孤儿永生鸟; uKillType整型清除, 存量鸟发射器按配额即时重发)
        if (emitters_[id].type == ParticleType::Bird)
            pendingKillType_ = (int)ParticleType::Bird;
emitters_[id].type = ParticleType::Count; // 标记为无效
        emitters_[id].emitRate = 0;
        emitterFreeList_.push_back(id);
    }
}

// #1674: 清除火焰粒子 (发射器销毁/隐藏) — 置标志, 下一帧物理CS执行
void ParticleSystem::killFireParticles() {
    pendingKillFire_ = true;
}

// #1675: 清除指定类型所有粒子 — 参数变更时旧参数粒子即时消亡, 新参数重发
// (水波15/雨7 无需清除: 水波无持久粒子, 雨是全屏程序化)
void ParticleSystem::killTypeParticles(int typeIdx) {
    if (typeIdx < 0 || typeIdx >= (int)ParticleType::Count) return;
    if (typeIdx == (int)ParticleType::Ripple || typeIdx == (int)ParticleType::Splash ||
        typeIdx == (int)ParticleType::Rain)
        return;
    pendingKillType_ = typeIdx;
}

void ParticleSystem::clearEmitters() {
    // #1674: 含火焰发射器时, 无限寿命火焰粒子须随之消亡
    // #1749R3: 鸟顶格30=无限寿命同理 — 含鸟发射器时鸟粒子须随之消亡
    for (const auto& em : emitters_) {
        if (em.type == ParticleType::Fire) pendingKillFire_ = true;
        if (em.type == ParticleType::Bird) pendingKillType_ = (int)ParticleType::Bird;
    }
    emitters_.clear();
    emitterFreeList_.clear();
}

void ParticleSystem::killAllParticles() {
    if (!gpu_) return;
// 重建空闲列表: 所有粒子都可用
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->freeListSSBO);
// 逆序初始化, 与init()一致; 第一个分配的是索引0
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
    if (myClearBufferSubData) {
        // GPU端清零: 避免 CPU 分配+memset+上传 96MB (切换类型/种类卡顿的根因)
        // GL_R32UI(4字节) 清零值=0, 对所有浮点/整数字节布局等价于全零
        static const uint32_t zero = 0;
        myClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, 0,
                             (GLsizeiptr)maxParticles_ * PARTICLE_SIZE,
                             GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);
    } else {
        // 回退路径 (GL<4.3 或函数指针缺失)
        std::vector<uint8_t> zeroData((size_t)maxParticles_ * PARTICLE_SIZE, 0);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, zeroData.size(), zeroData.data());
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    stats_.activeParticles = 0;
    stats_.emitAccumulator = 0;
    // 鍒囧浘/閲嶅缓鍚庣姝㈡部鐢ㄦ棫绱Н, 鍚﹀垯棣栧抚鎸?maxParticles 鎵撳厜
    for (auto& em : emitters_)
        em.emitAccumulator = 0.0f;
    fwEmitSoftStart_ = true;
    // 全池清零后无任何活粒子 → 窗口下限同步归零, 恢复按需扩窗
    csRangeFloor_ = 0;
    fwMaxLiveSlot_ = 0; // #1766-R10: 窗口安全下限同步归零 (counters[52]/[53]已被上方全量重置覆盖)
    // #1766: 全灭(清空/切图/重开) → 烟花弹体会话上限同步回落 (重开首批不出350巨弹)
    s_fwMaxSize = 160.0f;
    // 渲染实例数同步归零 (否则下帧仍按旧值 draw 死槽)
    lastMeshAlive_ = 0;
    lastBbAlive_ = 0;
    lastHailAlive_ = 0;
    lastFishAlive_ = 0;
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
// 动态扩容已禁用: 保持init容量, 避免拉满后帧环无法回收
    (void)minParticles;
    return initialized_ && gpu_ && maxParticles_ > 0;
}

bool ParticleSystem::shrinkCapacity(int targetParticles) {
    (void)targetParticles;
    return true;
}

// 统一兜底: 未初始化的 typeVfx_[i] 槽位填权威默认值
// 唯一默认值来源 = getDefaultVfx*/getDefaultParams (particle_system.h)
// 之前 update()/renderOnly()/injectSingleParticle 三处各写一份且语义不一
// (后者无条件覆盖, 会冲掉 auto-test 注入值) — 统一为"仅空槽填充"
void ParticleSystem::fillDefaultTypeVfx() {
    for (int i = 0; i < (int)ParticleType::Count; i++) {
        if (typeVfx_[i][3] >= 0.5f) continue; // 已初始化
        float a, b, c;
        getDefaultVfx((ParticleType)i, a, b, c);
        typeVfx_[i][0] = a; typeVfx_[i][1] = b; typeVfx_[i][2] = c;
        typeVfx_[i][3] = (i == (int)ParticleType::Lightning)
            ? getDefaultVfxD(ParticleType::Lightning)   // 闪电: w=递归深度
            : getDefaultParams((ParticleType)i).sizeBase;
    }
}


void ParticleSystem::uploadEmitterData() {
    if (!gpu_ || emitters_.empty()) return;

// 构建发射器GPU数据 (每个发射器 14*vec4=224字节)
    // 结构: posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone, windEnv,
    //       lightParams, anisoParams, normalWind, emitShift, viewParams
    // ⚠ GLSL端 struct EmitterGPU 必须与本文严格一致 (14×vec4; 勿加占位成员!)
    struct EmitterGPUData {
        float posShape[4];     // xyz=center, w=shape
        float sizeDir[4];      // xyz=size, w=alpha
        float velParams[4];    // x=effMaxP(发射CS), y=vfxB(发光), z=vfxC(鼠标吸引), w=vfxA(翅膀频率) — #1667 昆虫per-emitter
        float typeParams[4];   // x=type, y=texIdx, z=hue, w=lightness
        float lifeParams[4];   // x=lifeBase, y=lifeVar, z=sizeBase, w=sizeVar
        float emitParams[4];   // x=emitThisFrame, y=speedBase, z=speedVar, w=vfxF(昆虫飞行速度倍率/火焰喷射方向角)
        float extraParams[4];  // x=rotSpeed(飞鸟=emitPositionMode), y=windFactor, z=锁变体, w=typeBase
        float dirCone[4];      // xyz=dir, w=coneAngleRad
        float windEnv[4];      // #1655 per-emitter 风: x=windBaseX, y=windBaseY, z=windTurbulence, w=pad
        float lightParams[4];  // #1667 per-emitter 光照: x=roll, y=pitch, z=strength, w=ambientCoef
        float anisoParams[4];  // #1667 per-emitter 各向异性: x=R, y=G, z=B, w=strength
        float normalWind[4];   // #1667 per-emitter 法线+风: x=normalMapOn, y=normalStrength, z=breeze, w=airwave
        float emitShift[4];    // #7949 一次性平移增量: xy=shift, 已有粒子GPU端pos+=shift后CPU清零
        float viewParams[4];   // #1699R6: x=视角(0俯视~0.5平视~1仰视, per-emitter),
                               // y=水面鱼标志(发射器锚点在水面范围→折射/俯视/变暗),
                               // z=水面线y(发射器中心y, FS变暗深度用), w=预留
    };

    std::vector<EmitterGPUData> gpuEmitters;
    float totalEmit = 0;
const float emitBoost = particleEmitBoost(); // 微风1..16 / 低音6..32, 取大
    const bool emitBoosting = emitBoost > 1.001f;

    // 重置 per-type 像素碰撞标志 (由 emitter 循环中按需置 1)
    memset(typePixelCollision_, 0, sizeof(typePixelCollision_));
    // 重置 per-type 星尘开关
    memset(typeStardust_, 0, sizeof(typeStardust_));

    // ── #1699R6: 发射器水面范围判定 (风主#8110+#8151"还是会游到水面以外") ──
    // 判定优先级:
    //   1) 水面线框mask(Ripple slot)激活 → 锚点+发射域5×5采样, 任一点在水内=水面鱼
    //      (#1699R6h9g: 锚点单点判定扩展为发射域采样 — mode0全图发射锚点=屏心,
    //       锚点可能在框外但发射域覆盖水面线框, 鱼会出生/游进水内必须限制;
    //       锚点在框外的小域mode4发射器若不触水→9/25点全岸→不限制, 保持#8110语义)
    //   2) 无线框但GL水波sim激活 → 图片显示矩形=水面 (全图水波语义)
    //   3) 都没有 → 非水面鱼 (无折射/不变暗/不强制俯视/无mask限制)
    auto emitterWaterFish = [&](float posX, float posY, float halfW, float halfH) -> float {
        // #1778R7: 世界域尺寸(渲染路径把screenW_覆写成RT尺寸, 发射器坐标是世界域)
        const float ewW = (float)(worldW_ > 0 ? worldW_ : screenW_);
        const float ewH = (float)(worldH_ > 0 ? worldH_ : screenH_);
        if (ewW < 1.0f || ewH < 1.0f) return 0.0f;
        // 单点采样: frag坐标(y向下) → 水内1 / 岸或域外0 / 无mask体系-1
        auto maskSample = [&](float fx, float fy) -> int {
            if (waterMaskActive_ && waterMaskRes_ >= 8 && !waterMaskCpu_.empty()) {
                float u, v;
                if (maskUvLocal_) {
                    // ImageArea: FBO即图片矩形, UV直接归一化
                    // #1699R6h9f: v=fy/H直通 (fy已y向下0=顶; mask row0=曲线v=0=图顶) —
                    // 旧1.0-fy/H上下镜像=限制到镜像区域(鱼游出真实水面)
                    u = fx / std::max(ewW, 1.0f);
                    v = fy / std::max(ewH, 1.0f);
                } else {
                    float dx = fx - waterMaskCenterX_, dy = fy - waterMaskCenterY_;
                    float lx = waterMaskCosR_ * dx + waterMaskSinR_ * dy;
                    float ly = -waterMaskSinR_ * dx + waterMaskCosR_ * dy;
                    u = lx / std::max(waterMaskDispW_, 1.0f) + 0.5f;
                    v = ly / std::max(waterMaskDispH_, 1.0f) + 0.5f;
                }
                if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return 0;
                int mx = std::min((int)(u * waterMaskRes_), waterMaskRes_ - 1);
                int my = std::min((int)(v * waterMaskRes_), waterMaskRes_ - 1);
                return waterMaskCpu_[(size_t)my * waterMaskRes_ + mx] > 127 ? 1 : 0;
            }
            // 无线框但GL水波sim激活 → 图片显示矩形=水面
            if (rippleSimReady_ && queryRippleActive() &&
                imgRectFbo_[2] > 1.0f && imgRectFbo_[3] > 1.0f) {
                const float fyUp = ewH - fy;
                return (fx >= imgRectFbo_[0] && fx <= imgRectFbo_[0] + imgRectFbo_[2] &&
                        fyUp >= imgRectFbo_[1] && fyUp <= imgRectFbo_[1] + imgRectFbo_[3]) ? 1 : 0;
            }
            return -1;
        };
        // 锚点+发射域5×5采样 (halfW/H=发射域半宽高; 全图发射域=屏幕 → 角点=屏4角)
        int water = 0, unknown = 0;
        for (int sy = -2; sy <= 2; sy++) {
            for (int sx = -2; sx <= 2; sx++) {
                float fx = posX + ewW * 0.5f + (float)sx * halfW * 0.5f;
                float fy = ewH * 0.5f - (posY + (float)sy * halfH * 0.5f);
                int r = maskSample(fx, fy);
                if (r > 0) water++;
                else if (r < 0) unknown++;
            }
        }
        if (unknown == 25) return 0.0f; // 无任何水面mask体系 → 非水面鱼
        return water > 0 ? 1.0f : 0.0f;
    };
    anyWaterFish_ = false; // #1699R6h8: 每帧重算水面鱼存在标志
    bool sawFireworkEmitter = false; // #1766: 无烟花发射器→s_fwMaxSize回落重渐进

    for (auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;

        TypeParams tp = getDefaultParams(em.type);

// 覆盖参数 (gravity不再受override → 统一9.8常量)
        if (em.windFactorOverride >= 0) tp.windFactor = em.windFactorOverride;
        if (em.sizeOverride >= 0) tp.sizeBase = em.sizeOverride;
        if (em.lifeOverride >= 0) tp.lifeBase = em.lifeOverride;

        const bool meteorEmit = (em.type == ParticleType::Spark && em.textureIndex == 8);
        // #1726b: 微风/低音发射加速仅在发射率≥1时生效 —
        //   发射率<1时实际发射率必须严格=参数值 (风主指示: 所有粒子 0.1/s=平均10秒1颗);
        //   流星=罕见天象, 任何情况都不加速
        // #1755(风主#8298): typeBoost只加速发射率(见下方emitExpected), 不再膨胀配额 —
        //   effMaxP恒=maxParticles, Emit CS配额/aliveLimit/csRange全部严格
        const float typeBoost =
            (emitBoosting && isWindEmitBoostType(em.type) && !meteorEmit && em.emitRate >= 1.0f)
                ? emitBoost : 1.0f;
        const int effMaxP = std::max(em.maxParticles, 1);

        EmitterGPUData g = {};
        // R17(风主#8311"坐标系完全错误,参照昆虫重写"): 撤销R16鱼y↔z交换 —
        // 鱼与昆虫/渲染同原生语义 pos.xy=屏幕/z=纵深, 全链无特殊轴
        g.posShape[0] = em.posX; g.posShape[1] = em.posY; g.posShape[2] = em.posZ;
        g.sizeDir[0] = em.sizeX; g.sizeDir[1] = em.sizeY; g.sizeDir[2] = em.sizeZ;
        g.posShape[3] = (float)em.shape;
        g.sizeDir[3] = em.colorAlpha; // alpha浼犻€佸埌Emit CS鐨剆izeDir.w
        g.velParams[0] = (float)effMaxP; // 每发射器活跃上限 (Emit CS)
        g.typeParams[0] = (float)em.type;
// textureIndex: emitter中存储的是相对变体索引(0=第一种, 1=第二种..)
// tp.textureIndex是该类型的atlas基地址(如TEX_PETAL_BASE=10)
// 绝对槽位 = 基地址 + 相对索引
        g.typeParams[1] = (float)(em.textureIndex >= 0 ? tp.textureIndex + em.textureIndex : tp.textureIndex);
// 每种类型的默认颜色(hue/sat/lightness) → 树叶/花瓣外走经典色表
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
// 饱和度编码到hue的小数部分: typeColor.z = hue(int) + saturation(0-0.99)
            g.typeParams[2] = floorf(hue) + std::min(std::max(sat, 0.0f), 0.99f);
            g.typeParams[3] = em.colorLightness >= 0 ? em.colorLightness : defLit;
        }

        g.lifeParams[0] = tp.lifeBase;
        g.lifeParams[1] = tp.lifeVariance;
        g.lifeParams[2] = tp.sizeBase;
        g.lifeParams[3] = tp.sizeVariance;

// 本帧发射数量 = 泊松薄化 (#1726b 风主指示: 随机时间间隔, 禁固定间隔):
//   整数部分 floor(rate*dt) 必发 + 小数部分作为本帧独立伯努利概率
//   → 每帧期望恰=rate*dt, 平均间隔=1/rate (0.1/s=平均10秒1颗, 间隔指数分布随机)
//   ⚠ 禁用跨帧累加器: 旧累积式把小数跨帧携带再伯努利, 实际间隔∝√(2/rate·dt),
//     发射率<1时远快于参数值 (仿真证实 0.1/s 实测0.51s/颗)
// 全图水波/旧水花 不发射GPU粒子 (高度场另算; emitRate仅驱动落点频率)
        const bool fullscreenWater = (em.type == ParticleType::Ripple || em.type == ParticleType::Splash);
        const bool isFirework = (em.type == ParticleType::Firework);
// 烟花: 切图/卡顿后dt可達0.25s; 若按满dt×发射率累积再以maxParticles封顶,
// 首帧会一次性打出整份「烟花个数」。超远发射率观感差。
        float emitDt = env_.deltaTime;
        if (emitDt < 0.0f) emitDt = 0.0f;
        if (isFirework && emitDt > (1.0f / 30.0f))
            emitDt = 1.0f / 30.0f;
        float emitExpected = em.emitRate * typeBoost * emitDt;
        if (fullscreenWater) emitExpected = 0.0f;
        int emitThisFrame = (int)emitExpected;
        float emitFrac = emitExpected - (float)emitThisFrame;
        if (emitFrac > 1e-6f && s_emitRand01() < emitFrac)
            emitThisFrame += 1;
        em.emitAccumulator = 0.0f; // 泊松薄化不再使用累加器 (字段保留兼容存档)
// 烟花: 弹体数走会话上限(与UI「大小」无关); 「大小」→爆星寿命系数→typePhysics.w
        if (isFirework) {
            sawFireworkEmitter = true;
// 单帧按发射率×本帧dt封顶(至少1), 禁止用maxParticles当作单帧上限
            int rateCap = (int)std::ceil((double)em.emitRate * (double)emitDt + 1e-9);
            if (rateCap < 1) rateCap = 1;
            emitThisFrame = std::min(emitThisFrame, rateCap);
            if (fwEmitSoftStart_)
                emitThisFrame = std::min(emitThisFrame, 1);
            emitThisFrame = std::min(emitThisFrame, std::max(em.maxParticles, 1));
            float maxS = std::min(350.0f, s_fwMaxSize);
            g.lifeParams[2] = maxS;
// lifeParams.w: 随机同时种类上限 (原sizeVariance对烟花无用)
            int maxKinds = em.fwMaxRandomKinds;
            if (maxKinds < 1) maxKinds = 1;
            if (maxKinds > 10) maxKinds = 10;
            g.lifeParams[3] = (float)maxKinds;
        }
        g.emitParams[0] = (float)emitThisFrame;
        g.emitParams[1] = (em.speedOverride >= 0.0f) ? em.speedOverride : tp.speedBase;
        g.emitParams[2] = tp.speedVariance;
        // #1674: emitParams.w 复用 — 昆虫=飞行速度倍率vfxF(1=原生, 0~3);
        // 火焰=喷射方向vfxE(角度0~360°, 0=上,90=右,顺时针); 其余类型暂未使用
        if (em.type == ParticleType::Fire)
            g.emitParams[3] = em.vfxE;
        else
            g.emitParams[3] = em.vfxF;

        // #1667 昆虫per-emitter特效参数: velParams.yzw = vfxB(发光)/vfxC(鼠标吸引)/vfxA(翅膀频率)
        // 发射CS用velParams.x(上限), yzw空闲 → 复用透传, VS/物理CS按粒子extra.y(发射器索引)取
        g.velParams[1] = em.vfxB;
        g.velParams[2] = em.vfxC;
        g.velParams[3] = em.vfxA;

        g.extraParams[0] = (em.type == ParticleType::Bird ||
                            em.type == ParticleType::Insect ||
                            em.type == ParticleType::Snow)
                               ? (float)em.emitPositionMode
                               : tp.rotationSpeed;
        g.extraParams[1] = tp.windFactor;
        g.extraParams[2] = (em.textureIndex >= 0) ? 1.0f : 0.0f; // 锁定纹理变体标志
g.extraParams[3] = (float)tp.textureIndex; // 该类型的atlas基础索引(typeBase), 供shader计算变体

// 特效参数 → 每类型表 (渲染/物理读取)
// w = 实时大小 (供烟/雪VS立即响应「大小」滑条, 不等粒子重用)
        int ti = (int)em.type;
        if (ti >= 0 && ti < (int)ParticleType::Count) {
            typeVfx_[ti][0] = em.vfxA;
            typeVfx_[ti][1] = em.vfxB;
            typeVfx_[ti][2] = em.vfxC;
            typeVfx_[ti][3] = tp.sizeBase;
            // 闪电: w=递归深度 (fl.html Detail); 大小走粒子sizeOverride
            if (ti == (int)ParticleType::Lightning)
                typeVfx_[ti][3] = em.vfxD;
// 烟花: w仅作「已初始化」哨兵; 寿命系数走typePhysics.w (0合法)
            if (ti == (int)ParticleType::Firework)
                typeVfx_[ti][3] = 1.0f;
            // #1699R3c: 雪雹陨vfxD=自发光强度 (原sizeBase槽t8无shader消费 → 面板拖动无效;
            // FS hv3/hv5/陨石发光分支按此缩放, 0.6默认≈R3已验收观感)
            if (ti == (int)ParticleType::Hail)
                typeVfx_[ti][3] = em.vfxD;
            // per-type 光照参数 (per-emitter → per-type, 渲染时着色器按vType索引)
            typeLight_[ti][0] = em.lightDirRoll;
            typeLight_[ti][1] = em.lightDirPitch;
            typeLight_[ti][2] = em.lightDirStr;
            typeLight_[ti][3] = em.envAmbientCoef;
            // per-type 各向异性参数
            typeAniso_[ti][0] = em.anisoR;
            typeAniso_[ti][1] = em.anisoG;
            typeAniso_[ti][2] = em.anisoB;
            typeAniso_[ti][3] = em.anisoStrength;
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
// 方向为零时 球形扩散 (如花瓣分点)
            // 浣跨敤(0,1,0)+澶oneAngle璁╃矑瀛愬悜鎵€鏈夋柟鍚戝彂灏?
            g.dirCone[0] = 0.0f;
            g.dirCone[1] = 1.0f;
            g.dirCone[2] = 0.0f;
        }
        // coneAngle始终上传 (不再仅限Cone shape)
// shape控制发射位置分布, coneAngle控制速度方向扩散 → 两者独立
        g.dirCone[3] = em.coneAngle * 3.14159265f / 180.0f;

        // #1686f per-emitter 风场: 面板值已由applyEmitterPose每帧写入emitter;
        // windBaseX/Y/Turbulence使用NaN哨兵(NAN=未设置→0)。禁止数值哨兵(-1):
        // #1699R6f(风主#8039): windEnv[0]/[1]=面板风力×风向向量 — 旧版只上传[2]湍流,
        // [0]/[1]从未写入→GPU emWindBase恒0→全部类型粒子面板风力/风向完全无效
        // (雪雹陨t8只有这条通用风路→完全无风感; 根因=uploadEmitterData漏打包)
        g.windEnv[0] = std::isnan(em.windBaseX) ? 0.0f : em.windBaseX;
        g.windEnv[1] = std::isnan(em.windBaseY) ? 0.0f : em.windBaseY;
        g.windEnv[2] = std::isnan(em.windTurbulence) ? 0.0f : em.windTurbulence;
        // #1699R3c: windEnv.w 按类型复用 (鱼群/雪雹陨无星尘语义):
        //   鱼群(t6)   = 编队紧凑度vfxD已删除(#1776风主#8343: 群游间距类型物理
        //                标定恒1.0, 强制1.0防旧存档vfxD残留值隐形生效, CS消费同步移除)
        //   雪雹陨(t8) = vfxF 旋转翻滚倍率 (#1699R6h4: 滑条已删, 恒1.0标定)
        //   其他类型   = 星尘开关 (#1667 原语义不变)
        if (em.type == ParticleType::Snow)
            g.windEnv[3] = 1.0f; // #1776(风主#8343): 编队紧凑度滑条已删除 — 强制标定1.0
        else if (em.type == ParticleType::Hail)
            g.windEnv[3] = 1.0f; // #1699R6h4(风主#8139): 旋转翻滚滑条已删除 — 强制标定1.0,
                                 // 防旧存档vfxF残留值隐形生效(面板已无可调项)
        else
            g.windEnv[3] = em.stardustEnabled ? 1.0f : 0.0f; // #1667: w=星尘开关 (昆虫per-emitter, CS读取)

        // #1667 per-emitter 光照/各向异性/法线+风系数 (昆虫多发射器不再互串)
        g.lightParams[0] = em.lightDirRoll;
        g.lightParams[1] = em.lightDirPitch;
        g.lightParams[2] = em.lightDirStr;
        g.lightParams[3] = em.envAmbientCoef;
        g.anisoParams[0] = em.anisoR;
        g.anisoParams[1] = em.anisoG;
        g.anisoParams[2] = em.anisoB;
        // #7949: 一次性平移增量 (十字星拖动/位置滑条变化) — GPU应用后CPU清零
        g.emitShift[0] = em.shiftX;
        g.emitShift[1] = em.shiftY;
        // #1699 鱼群: emitShift.z 复用 = 水波透视强度(vfxE, 上小下大/水下扭曲幅度)
        // (zw: z=固定位置发射器VS透视; #1699R3c w=雪雹陨vfxE坠速倍率, CS消费)
        // #1699R6: 鱼群独立透视vfxE已删除(风主#8039: 复用水波透视参数) — emitShift.z停用
        g.emitShift[2] = 0.0f;
        // #1699R6h4(风主#8139): 坠落速度滑条已删除 — 雪雹陨vfxE强制标定1.0,
        // 防旧存档残留值隐形生效(面板已无可调项); flake坠速走质量物理不受此槽影响
        g.emitShift[3] = (em.type == ParticleType::Hail) ? 1.0f : 0.0f;
        // #1699R6 per-emitter 视角 + 水面鱼标志:
        //   x=视角(鱼群水面鱼在VS强制俯视, 其余类型用户滑条per-slot值)
        //   y=水面鱼(发射器锚点在水面范围→折射/俯视/变暗, 仅鱼群消费)
        //   z=水面线y(发射器中心y, FS水下变暗深度渐变)
        const float waterFish = (em.type == ParticleType::Snow)
            ? emitterWaterFish(em.posX, em.posY, em.sizeX, em.sizeY) : 0.0f;
        if (waterFish > 0.5f) anyWaterFish_ = true; // #1699R6h8: 本帧存在水面鱼 (诊断/聚合)
        g.viewParams[0] = em.viewAngle;
        g.viewParams[1] = waterFish;
        g.viewParams[2] = em.posY;
        // #1699R8: w=特写静态展台标志 — 特写API(vfxF=0静态展示)专用, 生产恒0:
        // 旧cs_emit vfxF8钳制读windEnv.w, 而CPU对Hail强制windEnv[3]=1.0(L1156)
        // → 钳制从未生效, 特写mesh陨石全速弹道飞行=拖尾火星与岩体分离残骸拼图
        g.viewParams[3] = em.closeupStatic;
        em.shiftX = 0.0f; // 本帧已打包进GPU数据, 立即清零防下帧重复平移
        em.shiftY = 0.0f;

        gpuEmitters.push_back(g);
        totalEmit += emitThisFrame;
    }
    fwEmitSoftStart_ = false;
    // #1766: 无烟花发射器→s_fwMaxSize回落160, 重开烟花重新渐进 (旧static永不回落→重开即满350巨弹)。
    // 有→按活跃时间+20/s成长(每帧累加, 非仅发射帧): 1发/s下与原版「每发+20」节奏完全等效,
    // 高发射率时上限20/s不再加速(旧+20/发在3-30/s时0.3-3.3s即满350)。
    // ⚠回归教训(#8321续"完全无crackle"): 上一版仅在emitThisFrame>0的帧+20*emitDt,
    //   1发/s时有效成长仅~0.33/s → bombSize长期<250 → 普通末期crackle门
    //   (cs_physics bombSize>250, 对齐原版fireworks.js)永不触发。
    if (sawFireworkEmitter) {
        float gdt = env_.deltaTime;
        if (gdt < 0.0f) gdt = 0.0f;
        if (gdt > 1.0f / 30.0f) gdt = 1.0f / 30.0f;
        s_fwMaxSize = std::min(350.0f, s_fwMaxSize + 20.0f * gdt);
    } else {
        s_fwMaxSize = 160.0f;
    }

    stats_.emitAccumulator = (int)totalEmit;

    // 上传发射器数据 (上限32个, 与预分配缓冲区匹配)
    int emitCount = (int)gpuEmitters.size();
    if (emitCount > 32) emitCount = 32;
    emitterWindCount_ = emitCount; // #1655: physics CS per-emitter 风场有效上界
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->emitterSSBO);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                    emitCount * sizeof(EmitterGPUData),
                    gpuEmitters.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void ParticleSystem::update(float dt) {
    if (!initialized_ || !gpu_) return;
    // #1778 慢帧探针: dispatch序列(含帧末回读同步)>200ms即打印 —
    // 出图后卡死监控 (warmup缺位时驱动SASS JIT会在这里爆~2s冻结)
    auto updClock0 = std::chrono::steady_clock::now();

// 固定容量: 禁用运行时动态扩/缩(否则拉高后池永久变大, 帧率不回降)
    // ensureCapacity(recommendedCapacity());

    env_.deltaTime = dt;
    env_.time += dt;

// 雨落地复用type14/15 dens: 无独立水花/水波发射器时也要有默认VFX
    fillDefaultTypeVfx(); // 统一兜底: 未初始化槽位填权威默认值 (getDefaultVfx/Params)

    ensureUBO();
    uploadEmitterData();

    // ---- #1778: emit UBO 提前到所有dispatch之前上传 —
    // 实测[upd-slow]分段: physics dispatch提交之后的首个buffer操作会承担
    // 驱动deferred验证(实测1.9s), dispatch之前则零成本。语义等价: emitUBO
    // 只需在emit dispatch前就绪。
    {
        int totalEmitPre = stats_.emitAccumulator; // uploadEmitterData已更新
        (void)totalEmitPre; // 无条件预上传(32B orphan零同步), totalEmit=0时无人消费
        struct EmitUBOPre {
            uint32_t emitterCount, maxParticles, aliveLimit, timeSeed;
            float elapsedTime;
        } emitUBOPre;
        emitUBOPre.emitterCount = 0;
        for (auto& em : emitters_)
            if (em.type < ParticleType::Count) emitUBOPre.emitterCount++;
        emitUBOPre.maxParticles = (uint32_t)maxParticles_;
        uint32_t aliveLimitPre = 0;
        for (auto& em : emitters_) {
            if (em.type >= ParticleType::Count) continue;
            aliveLimitPre += (uint32_t)std::max(em.maxParticles, 0);
        }
        emitUBOPre.aliveLimit = aliveLimitPre;
        static uint32_t s_frameSeedPre = 0;
        s_frameSeedPre++;
        emitUBOPre.timeSeed = s_frameSeedPre * 2654435761u + (uint32_t)(rand() << 8) + 1u;
        emitUBOPre.elapsedTime = (float)env_.time;
        glBindBuffer(GL_UNIFORM_BUFFER, emitUBO_);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(emitUBOPre), &emitUBOPre, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
    }

    // ---- Pass 0: #1766-R10 freeList 重建 + 窗口安全下限收集 (详见cs_defrag.glsl) ----
    // 上一帧 emit/physics 已 barrier 完成 = 粒子数据静态快照: CPU清零
    // freeCount/maxLiveSlot[52]/liveCount[53] → defrag CS 扫描窗口:
    //   ①死槽(预算内低索引)入栈 ②maxLiveSlot=窗口内最大活/待回收索引 ③liveCount=真活数
    // #1766-R10(fwprobe16 STUCK实证): R6的active=max-free伪计数+窗口回落低于最大活索引
    // = 30万槽泄漏+壳弹冻结配额泄漏(停止发射)+冻结群整批隐现(同步频闪) — 本Pass根治:
    //   liveCount替代伪active(窗口反馈假平衡消灭), maxLiveSlot作窗口回落硬下限,
    //   uDefragBudget低索引聚集(分配不再散布全窗, 窗口随粒子消亡自然回落)。
    if (gpu_->defragProgram && csRangeFloor_ > 0) {
        glUseProgram(gpu_->defragProgram);
        uint32_t zeros[2] = {0, 0};
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, zeros);              // freeCount
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 52 * sizeof(uint32_t),
                        sizeof(zeros), zeros);                               // maxLiveSlot/liveCount
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gpu_->freeListSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gpu_->counterSSBO);
        GLint drLoc = myGetUniformLocation(gpu_->defragProgram, "uDefragRange");
        if (drLoc >= 0) myUniform1i(drLoc, csRangeFloor_);
        // 预算: 真活数×3+2048 (下限4096, 上限窗口) — 分配聚集低索引 → 窗口可回落;
        // 爆发期饥饿由环抢(偷活拖尾)兜底
        int aliveEst = std::max(stats_.activeParticles, 0);
        int budget = aliveEst * 3 + 2048;
        if (budget < 4096) budget = 4096;
        if (budget > csRangeFloor_) budget = csRangeFloor_;
        GLint dbLoc = myGetUniformLocation(gpu_->defragProgram, "uDefragBudget");
        if (dbLoc >= 0) myUniform1i(dbLoc, budget);
        int defragGroups = (csRangeFloor_ + 63) / 64;
        myDispatchCompute(defragGroups, 1, 1);
        myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    }

    // ---- Pass 1: 鐗╃悊姝ヨ繘 ----
    glUseProgram(gpu_->physicsProgram);

    EnvUBO envUBO;

    // #1686: 全局面板风消灭 — uWindBase恒0 (越界/无归属粒子回退=无风;
    // 正常粒子走per-emitter emitters[em].windEnv)。粒子面板没有全局参数(#7985)
    envUBO.windBase[0] = 0.0f;
    envUBO.windBase[1] = 0.0f;
    envUBO.windBase[2] = 0.0f;
    envUBO.windBase[3] = 0.0f;
    envUBO.windParams[0] = env_.windScale;
    envUBO.windParams[1] = env_.windTimeScale;
    envUBO.windParams[2] = env_.time;
envUBO.windParams[3] = env_.viewScale; // 图片缩放比 → CS 绕pivot变换粒子
    envUBO.ground[0] = env_.groundY;
    envUBO.ground[1] = env_.groundBounce;
// z=水花强度(vfxC); w仍作水波时长参考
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
    // CS 处理范围: 与 renderInstanceCount_ 同理, 活跃粒子按需扩窗
    // fwAllocChild 环抢/候选均限制在 [0, csRange) 内 → 活粒子索引恒 < csRange,
    // 烟花不再需要满池 (旧"有烟花必须满池1M"导致昆虫mesh满实例化→GPU饱和2fps)
    int totalEmit = stats_.emitAccumulator;
    int emCap = 0;
    // #1755(风主#8298): 窗口上界也严格按maxParticles累加, 不随boost膨胀
    for (const auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;
        emCap += std::max(em.maxParticles, 0);
    }
    int alive = std::max(stats_.activeParticles, 0);
    // 窗口公式: computed(计数×2) 只是量级估计 — 活粒子"索引"可远超 alive×2
    // (freeList随机序分配散布全窗)。#1766-R10: fwMaxLiveSlot_(defrag帧首收集的
    // 最大活/待回收索引 ∪ emit新分配索引, post-emit回读)作硬下限 — 窗口永不
    // 低于任何活/待回收/新分配粒子的索引, R6"渐进回落切活粒子"缺陷(冻结壳配额
    // 泄漏=停止发射, 冻结群随窗口摆动整批隐现=同步频闪, fwprobe16 STUCK实证)根治。
    // 窗口回落由 maxLive 自然驱动: 高索引粒子死亡→defrag回收→maxLive下降→窗口缩。
    int csRange = std::max(emCap, alive) * 2 + 512;
    if (csRange < 512) csRange = 512;
    {
        int mlFloor = (int)fwMaxLiveSlot_ + 64;
        if (csRange < mlFloor) csRange = mlFloor;
    }
    if (csRange > maxParticles_) csRange = maxParticles_;
    csRangeFloor_ = csRange;

    envUBO.frameParams[0] = dt;
envUBO.frameParams[1] = (float)csRange; // CS只处理[0,csRange)范围的粒子
    envUBO.frameParams[2] = env_.viewDeltaX; // 视图偏移增量X (图片拖动)
    envUBO.frameParams[3] = env_.viewDeltaY; // 瑙嗗浘鍋忕Щ澧為噺Y
    envUBO.collision[0] = 0.25f; // 澶氬昂搴obel姊害闃堝€?(v5: 澶氬昂搴?alpha, 闇€鏇撮珮闃堝€?
    envUBO.collision[1] = 0.3f;  // bounce factor
    envUBO.collision[2] = 0.7f;  // friction
    envUBO.collision[3] = (float)screenW_;
    envUBO.collision2[0] = (float)screenH_;
// yz复用: 雨密度(vfxA) / 雨丝粗细(vfxB) → CS 水花生成环与水波尺寸
    envUBO.collision2[1] = typeVfx_[7][0];
    envUBO.collision2[2] = typeVfx_[7][1];
    // uCollision2.w: 曾经的全局像素碰撞开关, 现已改为 per-type (uTypePixelCollision)
    // 保留为"任一类型启用"标志, 仅供诊断/调试参考 (shader不再读取此值做碰撞判断)
    bool anyPixelCollision = false;
    for (int i = 0; i < 17; i++) { if (typePixelCollision_[i] > 0.5f) { anyPixelCollision = true; break; } }
    envUBO.collision2[3] = (anyPixelCollision && collisionTexture_) ? 1.0f : 0.0f;
// === 每类型物理参数 → 直接填充envUBO (修复CRITICAL: 之前static数组从未拷贝到envUBO!) ===
// gravity = tp.gravity × 100 (m/s²→px/s²), 所有类型统一9.8→980
    // drag = 0 (废弃, shader从mass计算: drag = AIR_CONST / max(|mass|, 0.3))
// buoyancy = 0 (废弃, 用负质量实现浮力上升)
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
envUBO.typePhysics[i*4+1] = tp.bounceFactor;       // 地面/碰撞反弹 (冰雹等)
            envUBO.typePhysics[i*4+2] = hasWindOverride[i] ? overrideWind[i] : tp.windFactor;
            envUBO.typePhysics[i*4+3] = tp.turbulenceFactor;
// 雪花: bounce槽位空闲 → 写入翻滚vfxC, 供物理CS驱动旋转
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
// 闪电: 分形几何全在FS (vfxA粗细/B抖动/C分支/D深度), 勿把大数值塞进bounce/turb
// 冰雹/雪 turb槽位 → 下落速度(px/s), 供CS驱动终端速度 (速度滑条真正生效)
            if ((i == (int)ParticleType::Hail || i == (int)ParticleType::Rain)) {
                float fallSpd = tp.speedBase;
                for (auto& em : emitters_) {
                    if ((int)em.type != i) continue;
                    if (em.speedOverride >= 0.0f) fallSpd = em.speedOverride;
                }
                envUBO.typePhysics[i*4+3] = fallSpd;
            }
            // (#1679: 旧萤火虫飞行速度vfxA传参已删除 — type5现为飞鸟, 飞行由专用CS块驱动)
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
            // #1674: 飞行速度倍率 vfxF → uTypeBuoyancy[4].z (typeBuoyancy[19], per-type回退:
            // 第一个昆虫emitter的vfxF; 首帧update在uploadEmitterData后, 槽位已初始化)
            {
                float f19 = 1.0f;
                for (auto& em : emitters_) {
                    if ((int)em.type != i) continue;
                    f19 = std::clamp(em.vfxF, 0.0f, 3.0f);
                    break;
                }
                envUBO.typeBuoyancy[19] = f19;
            }
        }
        // #1679 飞鸟(5): vfxA(扇翅频率Hz) → typeBuoyancy[5]=uTypeBuoyancy[1].y (CS物理回退槽);
        // per-emitter vfxA 由 emitters[].velParams.w 直读 (无归属时回退此槽)
        if (i == (int)ParticleType::Bird){
            envUBO.typeBuoyancy[i] = std::clamp(typeVfx_[i][0], 0.0f, 30.0f);
        }
    }
    // v58烟雾(升腾系): 传「升腾速度」vfxC→typeBuoyancy[12]=uTypeBuoyancy[3].x,「扩散速度」vfxB→typeBuoyancy[13]=uTypeBuoyancy[3].y
    // 放循环外: typeBuoyancy[13]会被 i==13 迭代清零, 若循环内设置会被覆盖
    {
        int smokeI = (int)ParticleType::Smoke;
        envUBO.typeBuoyancy[smokeI]   = std::clamp(typeVfx_[smokeI][2], 0.0f, 10.0f); // vfxC升腾速度(0~10)
        envUBO.typeBuoyancy[smokeI+1] = std::clamp(typeVfx_[smokeI][1], 0.0f, 3.0f); // vfxB扩散速度
    }
    // #1675 火焰: 「火焰强度」vfxA(0~1.5) → typeBuoyancy[10]=uTypeBuoyancy[2].z
    // (物理CS读: 喷枪射流速度/喷射火舌维持度 — 强度=喷射长度与平直度)
    envUBO.typeBuoyancy[10] = std::clamp(typeVfx_[10][0], 0.0f, 1.5f);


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

    // 昆虫鼠标交互
    // #1667: uMouse.z 改传「归一化激活度」(符号=操作极性, 幅度=动态调制: cooldown/长按渐变),
    //        实际吸引强度 = 激活度 × 各emitter |vfxC| (物理CS按粒子归属emitter取) — 多昆虫发射器不互串
    envUBO.mouseInteract[0] = env_.mouseWorldX;
    envUBO.mouseInteract[1] = env_.mouseWorldY;
    float mouseAttractNorm = env_.attractStrength;
    {
        // 除数=面板当前slot的|vfxC|(mouseAttractBase, 默认0.2) — 单发射器时激活度≈原语义
        float vfxCMag = fabsf(env_.mouseAttractBase);
        if (vfxCMag > 0.001f && fabsf(env_.attractStrength) > 0.001f)
            mouseAttractNorm = copysignf(fminf(fabsf(env_.attractStrength) / vfxCMag, 1.0f), env_.attractStrength);
    }
    envUBO.mouseInteract[2] = env_.mouseInside ? mouseAttractNorm : 0.0f;
    envUBO.mouseInteract[3] = env_.scatterImpulse;
// 散开冲量衰减 (CPU端每帧×0.85)
    env_.scatterImpulse *= 0.92f;
    if (env_.scatterImpulse < 0.01f) env_.scatterImpulse = 0.0f;

    // 更新预创建UBO (避免每帧alloc/free)
    // #1778 卡死根修: glBufferSubData→glBufferData(orphan重分配) — subData对
    // in-use buffer隐式同步等待GPU排空, 主循环无vsync全速空转时GPU队列积压
    // 数百帧, 首帧粒子update的首次subData承担全部积压=实测2.1s卡死
    // (auto-test探针[upd-slow] emit段subData=1900ms实锤)。orphan由驱动重
    // 分配存储+延迟回收旧存储, CPU零等待, 每帧UBO上传语义不变。
    glBindBuffer(GL_UNIFORM_BUFFER, envUBO_);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(envUBO), &envUBO, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);

    GLuint envBlockIdx = myGetUniformBlockIndex(gpu_->physicsProgram, "Env");
    if (envBlockIdx != GL_INVALID_INDEX) {
        myUniformBlockBinding(gpu_->physicsProgram, envBlockIdx, 0);
        myBindBufferBase(GL_UNIFORM_BUFFER, 0, envUBO_);

        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gpu_->freeListSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gpu_->counterSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, gpu_->slotEpochSSBO); // #1766-R3: 安全环抢epoch
        // #1655: per-emitter 风场 (emitterSSBO binding=3, 与 cs_emit 共用;
        // physics端只读 windEnv 分量, 粒子 extra.y = emitter索引)
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);
        {
            GLint wcLoc = myGetUniformLocation(gpu_->physicsProgram, "uEmitterWindCount");
            if (wcLoc >= 0) myUniform1i(wcLoc, emitterWindCount_);
        }

// 始终绑定背景图: 雨配套水花暗部检测需要亮度采样; 像素碰撞仍由uCollision2.w门控
// hasSceneBg_: 从ImageArea/验收图实际上传后为true (纯黑纹理不得当暗部)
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

        // #1699R6: 水面线框mask → CS (鱼群活动域限制, TEXTURE7; 鱼群出生rejection在emit端)
        bindWaterMaskUniforms(gpu_->physicsProgram, 7);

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
        // #1674: 清除火焰粒子 (发射器销毁/隐藏 → 无限寿命火焰消亡)
        GLint kfLoc = myGetUniformLocation(gpu_->physicsProgram, "uKillFire");
        if (kfLoc >= 0) myUniform1i(kfLoc, pendingKillFire_ ? 1 : 0);
        pendingKillFire_ = false; // 本帧已消费
        // #1675: 清除指定类型粒子 (参数变更 → 即时重发射)
        GLint ktLoc = myGetUniformLocation(gpu_->physicsProgram, "uKillType");
        if (ktLoc >= 0) myUniform1i(ktLoc, pendingKillType_);
        pendingKillType_ = -1; // 本帧已消费

        // #1778 Z6b: physDeferred(Z6a收尾job首帧先出窗口) — 跳过phys dispatch,
        // UBO/绑定/uniform照常(零成本); 仅启动收尾几秒内使用, 期间kill脉冲
        // 恒零(applySettingsList的killAll走renderToPixels直清, 非本处flag)
        if (!physDeferred_) {
            myDispatchCompute(numGroups, 1, 1);
            myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
        }
    }

    // ---- Pass 2: 粒子发射 ----
    // #1778 Z6c-v2: emitDeferred — 首帧哑帧跳过emit dispatch(emit CS JIT ~150ms
    // 移出出鱼关键路径), 鱼群由cpuBurstEmitFish在updateAndRender内CPU直写SSBO
    if (totalEmit > 0 && !emitDeferred_) {
        glUseProgram(gpu_->emitProgram);

        GLuint emitBlockIdx = myGetUniformBlockIndex(gpu_->emitProgram, "EmitUniform");
        if (emitBlockIdx != GL_INVALID_INDEX) {
            // #1778: UBO内容已在update开头预上传(dispatch之前的buffer操作
            // 不触发驱动deferred验证) — 此处只做绑定+uniform+dispatch
            myUniformBlockBinding(gpu_->emitProgram, emitBlockIdx, 0);
            myBindBufferBase(GL_UNIFORM_BUFFER, 0, emitUBO_);

            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gpu_->freeListSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gpu_->counterSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, gpu_->slotEpochSSBO); // #1766-R3
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);

            // 环抢范围=物理CS窗口: 保证fwAllocChild分配的索引恒<csRange
            GLint prLoc = myGetUniformLocation(gpu_->emitProgram, "uPhysRange");
            if (prLoc >= 0) myUniform1i(prLoc, csRange);

            // #1699R6: 水面线框mask → CS (鱼群出生rejection采样, TEXTURE7)
            bindWaterMaskUniforms(gpu_->emitProgram, 7);

            int emitGroups = (totalEmit + 63) / 64;
            myDispatchCompute(emitGroups, 1, 1);
            myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        }
    }

    // ---- #1766-R10: 帧末回读窗口安全下限/真活数 ----
    // [52]=maxLiveSlot (defrag帧首: 窗口内全部活/待回收索引max ∪ emit本帧: 新分配
    // 索引max — 完整覆盖"下帧仍存在的粒子"的索引上界), [53]=liveCount (defrag真活数,
    // 替代 max-free 伪active: 旧公式把窗外死槽全当活 → 窗口~700k假平衡永不回落)。
    // 供下帧 uploadEmitterData: floor=max(computed, maxLive+64) — 窗口永不切活粒子。
    {
        uint32_t hb[2] = {0, 0};
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
        if (myGetBufferSubData)
            myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 52 * sizeof(uint32_t),
                               sizeof(hb), hb);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        fwMaxLiveSlot_ = hb[0];
        stats_.activeParticles =
            (hb[1] <= (uint32_t)maxParticles_) ? (int)hb[1] : 0;
    }

// 活跃类型掩码: 有发射器的类型必画; 另用emitterAlive粘住仍在消亡的粒子类型
// 根因修复: 旧路径对16种mesh×满池实例化(叶子2880tris×512) → 4K下FPS从数千掉到个位数
    uint32_t typeMask = 0;
    for (size_t i = 0; i < emitters_.size() && i < 32; ++i) {
        const auto& em = emitters_[i];
        if (em.type >= ParticleType::Count) continue;
        int ti = (int)em.type;
        if (ti < 0 || ti >= (int)ParticleType::Count) continue;
// 只按实际发射率+已发出仍存活的靠下方sticky(emitterAlive)
        if (em.emitRate > 0.0f)
            typeMask |= (1u << ti);
    }

// 读取活跃粒子计数 — 仅供UI统计
// #1683: 改异步双缓冲 — 旧路径每kReadEvery帧glGetBufferSubData直接回读counterSSBO,
// 需等GPU排空(浓烟raymarch帧队列~10ms) → 每500ms一次part尖峰(用户报告"particles短暂占用50%+")
// 新路径: GPU端glCopyBufferSubData拷到中转SSBO(命令流异步, CPU零等待),
// 本tick读上一次拷贝(早已完成); 数据滞后一个周期(500ms)对统计/stickyTypes完全够用。
// 例外: 烟花needSfx需当帧事件计数(音效实时性), 保留同步读。
// Map会强制GPU同步, 禁止热路径高频调用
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
            uint32_t cntSnap[56] = {};
            bool snapValid = true; // 首拍异步路径: 快照无效, 跳过消费(保持上次stats)
            if (needSfx || !myCopyBufferSubData) {
                // 烟花音效: 当帧事件必须同步读(fwSfx消费后清零, 滞后会丢事件)
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
                if (myGetBufferSubData)
                    myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(cntSnap), cntSnap);
                else if (myMapBuffer && myUnmapBuffer) {
                    uint32_t* p = (uint32_t*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
                    if (p) { memcpy(cntSnap, p, sizeof(cntSnap)); myUnmapBuffer(GL_SHADER_STORAGE_BUFFER); }
                }
            } else {
                // 统计路径: GPU端异步拷贝 + 读上次拷贝 (双缓冲, 延迟一拍)
                glBindBuffer(GL_COPY_READ_BUFFER, gpu_->counterSSBO);
                glBindBuffer(GL_COPY_WRITE_BUFFER, gpu_->counterReadSSBO);
                myCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0,
                                    sizeof(cntSnap));
                glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
                glBindBuffer(GL_COPY_READ_BUFFER, 0);
                // 首拍只发copy不消费: 读未完成的拷贝会得到stale(可能全0)快照,
                // freeCount=0被当成"满池" → csRangeFloor_单调抬到maxParticles不回落
                if (gpu_->counterCopyIssued) {
                    glBindBuffer(GL_COPY_READ_BUFFER, gpu_->counterReadSSBO);
                    if (myGetBufferSubData)
                        myGetBufferSubData(GL_COPY_READ_BUFFER, 0, sizeof(cntSnap), cntSnap);
                    else if (myMapBuffer && myUnmapBuffer) {
                        uint32_t* p = (uint32_t*)myMapBuffer(GL_COPY_READ_BUFFER, GL_READ_ONLY);
                        if (p) { memcpy(cntSnap, p, sizeof(cntSnap)); myUnmapBuffer(GL_COPY_READ_BUFFER); }
                    }
                    glBindBuffer(GL_COPY_READ_BUFFER, 0);
                } else {
                    snapValid = false;
                }
                gpu_->counterCopyIssued = true;
            }
            if (snapValid) {
                int fc = (int)cntSnap[0];
                // #1766-R10: active=max-free 公式废除 — 窗口化defrag下free只含窗口内
                // 死槽, 窗外死槽全被误当"活" → 窗口反馈假平衡(~700k)+槽泄漏。
                // stats_.activeParticles 改由 post-emit 回读 defrag liveCount(真活数)。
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


                // fwSfx事件只由同步路径消费: 异步快照是~500ms前旧数据,
                // 消费会重复触发音效; needSfx=false时发射器已无事件可清
                unsigned mortar = needSfx ? cntSnap[34] : 0,
                         lightB = needSfx ? cntSnap[35] : 0,
                         heavyB = needSfx ? cntSnap[36] : 0,
                         crackle = needSfx ? cntSnap[37] : 0;
                // #1766 探针: fwSfx事件会话累计 (getFwSfxTotals读取, 诊断专用)
                if (mortar) s_fwSfxTotals[0] += mortar;
                if (lightB) s_fwSfxTotals[1] += lightB;
                if (heavyB) s_fwSfxTotals[2] += heavyB;
                if (crackle) s_fwSfxTotals[3] += crackle;
if (needSfx) fireworkSfxEnsureAsync(); // 有烟花发射器即预热, 不必等第一响
                if (mortar | lightB | heavyB | crackle) {
// 大slot: 取活跃烟花发射器的最大音量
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
                    // 显式绑定源counterSSBO (异步路径可能改过当前绑定)
                    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
                    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 34 * sizeof(uint32_t), sizeof(zeros), zeros);
                }
                if (needSfx) s_counterReadAge = 0;
            }
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        }
        typeMask |= s_stickyTypes;
    }
    drawTypeMask_ = typeMask ? typeMask : 0u;
    // #1778 慢帧探针输出 (">200ms=卡死级冻结, 正常稳态<5ms)
    {
        double updMs = std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - updClock0).count();
        if (updMs > 200.0)
            dbgPrint("[upd-slow] dispatch序列=%.0fms (alive=%d em=%d)\n",
                     updMs, stats_.activeParticles, (int)emitters_.size());
    }
    // 渲染实例数 ≥ 本帧物理CS窗口 (csRangeFloor_): fwAllocChild分配限制在窗口内,
    // 活粒子索引恒 < csRange → 烟花/昆虫星尘不再触发满池1M实例化 (2fps根因)
    {
        int alive = std::max(stats_.activeParticles, 0);
        // 基于发射器配置容量(emCap) + 少量余量, 避免GPU处理大量无效instance
        // 原emCap*2+256对少量粒子(如昆虫20)浪费巨大(512 instance × 6936索引)
        int emCap = 0;
        for (const auto& em : emitters_) {
            if (em.type >= ParticleType::Count) continue;
            emCap += std::max(em.maxParticles, 0);
        }
        // 昆虫星尘/烟花爆星子粒子窗口由 csRangeFloor_ 保证覆盖
        int extra = 64;
        int need = std::max(emCap, alive) + extra;
        if (need < 32) need = 32;
        if (need < csRangeFloor_) need = csRangeFloor_;
        if (need > maxParticles_) need = maxParticles_;
        renderInstanceCount_ = need;
    }

    glUseProgram(0);
}

// === #1778 出图后卡死根治: compute program 预热 ===
// R2(fence分帧版): warmupCompute()同步版(gen-shader-cache/诊断);
// warmupComputeAsync()异步版(stage1) — 提交dispatch序列+glFenceSync立即返回
// (实测dispatch提交0ms, 2s成本全在GPU侧per-thread绑定等待), stage37每帧
// 非阻塞轮询 warmupFenceSignaled(), 主循环期间正常渲染, 零冻结帧。
void ParticleSystem::warmupCompute()      { warmupComputeImpl(false, 0); }
void ParticleSystem::warmupComputeAsync() { warmupComputeImpl(true,  0); }
// #1778 Z6b: 分段warmup — prePhys先行(emit/compact~0.25s)支持首帧先出鱼,
// physOnly(2.2s specialization账)随后单独付; 均为sync模式(含段间glFinish)
void ParticleSystem::warmupComputePrePhys()  { warmupComputeImpl(false, 1); }
void ParticleSystem::warmupComputePhysOnly() { warmupComputeImpl(false, 2); }

void ParticleSystem::warmupComputeImpl(bool asyncMode, int stage) {
    if (!initialized_ || !gpu_) return;
    // Z6c-v2: physics程序懒加载(485KB bin解析不在启动关键路径;
    // 仅phys JIT前需要 — stage=2=physOnly / stage=0=全量同步warmup)
    if (stage != 1 && !gpu_->physicsProgram) {
        gpu_->physicsProgram =
            glShaderCache::buildProgramCS("particle_physics", kCS_Physics());
        dbgPrint("[particles] physics程序懒加载: prog=%d\n",
                 (int)gpu_->physicsProgram);
    }
    // #1778: warmup分段计时 — 定位驱动lazy成本的实际收取点
    auto wuClock0 = std::chrono::steady_clock::now();
    auto wuSeg = [wuClock0](double& s, double& prev) {
        s = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - wuClock0).count();
        prev = s;
    };
    double wuT[6] = {0,0,0,0,0,0}, wuPrev = 0;  // [0]ensure [1]defrag [2]phys [3]emit [4]compact [5]finish
    (void)wuPrev;

    // #1778 实验: 基线glFinish (区分"等DX/GPU队列"vs"等JIT") — 仅同步模式
    if (!asyncMode && stage != 2) {
        typedef void (*PFN_FINISH)(void);
        static PFN_FINISH pF0 = (PFN_FINISH)getGLFunc("glFinish");
        if (pF0) pF0();
        wuT[0] = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - wuClock0).count();
    }
    // #1778 关键2: TEXTURE7采样路径必须带有效纹理JIT — 旧版warmup绑定纹理0
    // (mask未上传), 驱动对无有效绑定的采样管线跳过完整编译, 正式首帧带
    // 真实mask纹理dispatch时才完成剩余JIT(实测emit段1900ms固定代价)。
    // 创建1×1 R8代理纹理复刻正式绑定状态(格式同flushMaskTextures的R8)。
    GLuint warmMaskTex = 0;
    {
        glGenTextures(1, &warmMaskTex);
        glBindTexture(GL_TEXTURE_2D, warmMaskTex);
        uint8_t px1 = 255;
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 1, 1, 0, GL_RED, GL_UNSIGNED_BYTE, &px1);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glActiveTexture(GL_TEXTURE7);
        glBindTexture(GL_TEXTURE_2D, warmMaskTex);
    }

    // ---- defrag: 帧首计数清零(与update Pass0同) → 1-group扫描[0,64)死槽 ----
    if (gpu_->defragProgram && stage != 2) {
        glUseProgram(gpu_->defragProgram);
        uint32_t zeros[2] = {0, 0};
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, zeros);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 52 * sizeof(uint32_t),
                        sizeof(zeros), zeros);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gpu_->freeListSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gpu_->counterSSBO);
        GLint drLoc = myGetUniformLocation(gpu_->defragProgram, "uDefragRange");
        if (drLoc >= 0) myUniform1i(drLoc, 64);
        GLint dbLoc = myGetUniformLocation(gpu_->defragProgram, "uDefragBudget");
        if (dbLoc >= 0) myUniform1i(dbLoc, 64);
        myDispatchCompute(1, 1, 1);
        myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        glUseProgram(0);
    }
        if (!asyncMode) {
            typedef void (*PFN_FINISH)(void);
            static PFN_FINISH pF1 = (PFN_FINISH)getGLFunc("glFinish");
            if (pF1) pF1();
            wuT[1] = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - wuClock0).count();
        }

    // ---- physics: 最小Env UBO(窗口64=全死槽early-return) + 无发射器 ----
    // #1778-R2: phys段细粒度计时 — 外部探针证明纯dispatch(1,1,1)+finish=0ms,
    // 1.9s冻结真凶藏在本段某个GL调用里, 逐调用计时定位
    double wuPT0 = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    double wuPPrev = wuPT0;
    auto wuPTick = [&](const char* tag) {
        double n = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (n - wuPPrev > 3.0)  // 只打印>3ms的重调用, 避免日志噪音
            dbgPrint("[particles] warmupPhys细粒度: %s Δ%.1fms\n", tag, n - wuPPrev);
        wuPPrev = n;
    };
    if (gpu_->physicsProgram && stage != 1) {   // Z6b: prePhys模式跳过phys段
        glUseProgram(gpu_->physicsProgram);                                  wuPTick("useProgram");
        EnvUBO envUBO;
        memset(&envUBO, 0, sizeof(envUBO));
        envUBO.frameParams[1] = 64.0f;   // 扫描窗口=[0,64) 全死槽
        glBindBuffer(GL_UNIFORM_BUFFER, envUBO_);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(envUBO), &envUBO, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);                                  wuPTick("envUBO bufferData");
        GLuint blockIdx = myGetUniformBlockIndex(gpu_->physicsProgram, "Env"); wuPTick("getUniformBlockIndex");
        if (blockIdx != GL_INVALID_INDEX) {
            myUniformBlockBinding(gpu_->physicsProgram, blockIdx, 0);
            myBindBufferBase(GL_UNIFORM_BUFFER, 0, envUBO_);                 wuPTick("uniformBlockBinding+base");
        }
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);  wuPTick("bindBase SSBO0 particle");
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gpu_->freeListSSBO);  wuPTick("bindBase SSBO1 freeList");
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gpu_->counterSSBO);   wuPTick("bindBase SSBO2 counter");
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, gpu_->slotEpochSSBO); wuPTick("bindBase SSBO12 epoch");
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);   wuPTick("bindBase SSBO3 emitter");
        GLint wcLoc = myGetUniformLocation(gpu_->physicsProgram, "uEmitterWindCount");
        if (wcLoc >= 0) myUniform1i(wcLoc, 0);                               wuPTick("getUL+set uEmitterWindCount");
        GLint mpLoc = myGetUniformLocation(gpu_->physicsProgram, "uMaxParticlesPhys");
        if (mpLoc >= 0) myUniform1i(mpLoc, maxParticles_);                   wuPTick("getUL+set uMaxParticlesPhys");
        GLint tfLoc = myGetUniformLocation(gpu_->physicsProgram, "uTestFlags");
        if (tfLoc >= 0) myUniform1i(tfLoc, 0);                               wuPTick("getUL+set uTestFlags");
        GLint kfLoc = myGetUniformLocation(gpu_->physicsProgram, "uKillFire");
        if (kfLoc >= 0) myUniform1i(kfLoc, 0);                               wuPTick("getUL+set uKillFire");
        GLint ktLoc = myGetUniformLocation(gpu_->physicsProgram, "uKillType");
        if (ktLoc >= 0) myUniform1i(ktLoc, -1);                              wuPTick("getUL+set uKillType");
        // #1778: TEXTURE7 mask uniform复刻正式激活态 + warmMaskTex有效绑定
        // (不调bindWaterMaskUniforms — 它会绑回纹理0破坏JIT完整性)
        {
            GLint wmaLoc = myGetUniformLocation(gpu_->physicsProgram, "uWaterMaskActive");
            if (wmaLoc >= 0) myUniform1f(wmaLoc, 1.0f);
            GLint wmlLoc = myGetUniformLocation(gpu_->physicsProgram, "uWaterMaskUvLocal");
            if (wmlLoc >= 0) myUniform1i(wmlLoc, 1);
            GLint wmsLoc = myGetUniformLocation(gpu_->physicsProgram, "uWaterMaskScreen");
            if (wmsLoc >= 0) myUniform2f(wmsLoc, 512.0f, 512.0f);
            GLint wmtLoc = myGetUniformLocation(gpu_->physicsProgram, "uWaterMaskTex");
            if (wmtLoc >= 0) myUniform1i(wmtLoc, 7);
        }
        wuPTick("getUL+set waterMask x4");
        myDispatchCompute(1, 1, 1);                                          wuPTick("dispatchCompute");
        myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
        glUseProgram(0);                                                     wuPTick("memoryBarrier");
        if (asyncMode) {
            // === #1778-R3(Z3): phys dispatch = 本线程最后一个GL调用 ===
            // 实测: phys dispatch提交后驱动立刻锁ctx做~2s内部工作(per-thread
            // 绑定), 任何后续GL调用(含MakeCurrent(null)/fence/flush)阻塞等锁。
            // 故async模式phys放最后, 提交后直接return, 主线程3.5s内零GL调用
            // (DX11渲染不受GL锁影响, stage37纯计时gate), 锁释放后粒子开跑。
            // emit/compact(~0.2s)留粒子首帧付 — 0.2s级单帧无感。
            // warmMaskTex(1×1)泄漏: GL语义已绑定纹理delete后orphan仍有效,
            // 正式帧bindWaterMaskUniforms重绑TEXTURE7, 1字节GPU内存零影响。
            double tSubmit = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - wuClock0).count();
            dbgPrint("[particles] warmupComputeAsync(Z3): phys最后提交完毕 总%.1fms — 后续2s由stage37计时gate等待(主循环零GL)\n",
                     tSubmit);
            return;
        }
    }
        if (!asyncMode) {
            typedef void (*PFN_FINISH)(void);
            static PFN_FINISH pF2 = (PFN_FINISH)getGLFunc("glFinish");
            if (pF2) pF2();
            wuT[2] = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - wuClock0).count();
        }

    // ---- emit: emitterCount=0 → main全线程立即return (完成JIT即可) ----
    if (gpu_->emitProgram && stage != 2) {
        glUseProgram(gpu_->emitProgram);
        struct {
            uint32_t emitterCount, maxParticles, aliveLimit, timeSeed;
            float elapsedTime;
        } emitUBO;
        emitUBO.emitterCount = 0;
        emitUBO.maxParticles = (uint32_t)maxParticles_;
        emitUBO.aliveLimit = 0;
        emitUBO.timeSeed = 1;
        emitUBO.elapsedTime = 0.0f;
        glBindBuffer(GL_UNIFORM_BUFFER, emitUBO_);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(emitUBO), &emitUBO, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_UNIFORM_BUFFER, 0);
        GLuint blockIdxE = myGetUniformBlockIndex(gpu_->emitProgram, "EmitUniform");
        if (blockIdxE != GL_INVALID_INDEX) {
            myUniformBlockBinding(gpu_->emitProgram, blockIdxE, 0);
            myBindBufferBase(GL_UNIFORM_BUFFER, 0, emitUBO_);
        }
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gpu_->freeListSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gpu_->counterSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, gpu_->slotEpochSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);
        GLint prLoc = myGetUniformLocation(gpu_->emitProgram, "uPhysRange");
        if (prLoc >= 0) myUniform1i(prLoc, 64);
        // #1778: TEXTURE7 mask uniform复刻正式激活态 + warmMaskTex有效绑定
        {
            GLint wmaLoc = myGetUniformLocation(gpu_->emitProgram, "uWaterMaskActive");
            if (wmaLoc >= 0) myUniform1f(wmaLoc, 1.0f);
            GLint wmlLoc = myGetUniformLocation(gpu_->emitProgram, "uWaterMaskUvLocal");
            if (wmlLoc >= 0) myUniform1i(wmlLoc, 1);
            GLint wmsLoc = myGetUniformLocation(gpu_->emitProgram, "uWaterMaskScreen");
            if (wmsLoc >= 0) myUniform2f(wmsLoc, 512.0f, 512.0f);
            GLint wmtLoc = myGetUniformLocation(gpu_->emitProgram, "uWaterMaskTex");
            if (wmtLoc >= 0) myUniform1i(wmtLoc, 7);
        }
        myDispatchCompute(1, 1, 1);
        myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        glUseProgram(0);
    }

        if (!asyncMode) {
            typedef void (*PFN_FINISH)(void);
            static PFN_FINISH pF3 = (PFN_FINISH)getGLFunc("glFinish");
            if (pF3) pF3();
            wuT[3] = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - wuClock0).count();
        }

    // ---- compact: 渲染帧首压缩CS — uScanRange=64死槽零输出 ----
    // (counterAliveSSBO已全零, compact后保持全零; 下帧render帧首重新清零)
    if (gpu_->compactProgram && stage != 2) {
        glUseProgram(gpu_->compactProgram);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->meshIndexSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, gpu_->counterAliveSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, gpu_->bbIndexSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 9, gpu_->hailIndexSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10, gpu_->fishIndexSSBO);
        GLint crLoc = myGetUniformLocation(gpu_->compactProgram, "uScanRange");
        if (crLoc >= 0) myUniform1i(crLoc, 64);
        myDispatchCompute(1, 1, 1);
        myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        glUseProgram(0);
        if (!asyncMode) {
            typedef void (*PFN_FINISH)(void);
            static PFN_FINISH pF4 = (PFN_FINISH)getGLFunc("glFinish");
            if (pF4) pF4();
            wuT[4] = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - wuClock0).count();
        }
    }

    // (#1778-R3: async路径已在phys段dispatch后直接return, 此处仅sync模式可达)
    {
        typedef void (*PFN_FINISH)(void);
        static PFN_FINISH pFinish = (PFN_FINISH)getGLFunc("glFinish");
        if (pFinish) pFinish();
        wuT[5] = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - wuClock0).count();
        dbgPrint("[particles] warmupCompute分段(ms): 基线=%.0f defrag=%.0f phys=%.0f emit=%.0f compact=%.0f finish=%.0f\n",
                 wuT[0], wuT[1], wuT[2], wuT[3], wuT[4], wuT[5]);
    }
    // 释放1×1代理纹理 (解绑TEXTURE7防止悬挂引用; GL语义: 已绑定纹理delete后
    // orphan保持有效, 在途dispatch采样不受影响)
    if (warmMaskTex) {
        glActiveTexture(GL_TEXTURE7);
        glBindTexture(GL_TEXTURE_2D, 0);
        glDeleteTextures(1, &warmMaskTex);
    }
    dbgPrint("[particles] warmupCompute(%s): compute program 预热序列完成\n",
             asyncMode ? "async" : "sync");
}

void ParticleSystem::ensureRainProgram() {
    if (rainProgram_) return;
    rainProgram_ = glShaderCache::buildProgramVSFS("particle_rain", kVS_FullscreenRain(), kFS_FullscreenRain());
    dbgPrint("[particles] rain program: %d\n", (int)rainProgram_);
}

// #1632: 热重载 — 全部 GL program 用新源码重建; SSBO/纹理/UBO 保留。
// 先建新再删旧: 任一失败保留旧 program 继续渲染。
// 必须在持有 GL context 的线程调用 (主循环 pollHotReload 回调内)。
void ParticleSystem::reloadPrograms() {
    if (!gpu_ || !initialized_) return;
    struct NewProgs {
        GLuint physics = 0, emit = 0, defrag = 0, compact = 0, sort = 0, bbSort = 0, render = 0;
        GLuint mesh = 0, rain = 0;
        GLuint rippleDrop = 0, rippleUpdate = 0, rippleRender = 0; // #1699R6h9
        ~NewProgs() {
            // 失败路径兜底: 未采纳的新对象直接删除
            if (physics) glDeleteProgram(physics);
            if (emit) glDeleteProgram(emit);
            if (compact) glDeleteProgram(compact);
            if (sort) glDeleteProgram(sort);
            if (bbSort) glDeleteProgram(bbSort);
            if (render) glDeleteProgram(render);
            if (mesh) glDeleteProgram(mesh);
            if (rain) glDeleteProgram(rain);
            if (rippleDrop) glDeleteProgram(rippleDrop);
            if (rippleUpdate) glDeleteProgram(rippleUpdate);
            if (rippleRender) glDeleteProgram(rippleRender);
        }
    } n;
    n.physics = glShaderCache::buildProgramCS("particle_physics", kCS_Physics());
    n.emit = glShaderCache::buildProgramCS("particle_emit", kCS_Emit());
    n.defrag = glShaderCache::buildProgramCS("particle_defrag", kCS_Defrag()); // #1766-R6
    n.compact = glShaderCache::buildProgramCS("particle_compact", kCS_Compact());
    n.sort = glShaderCache::buildProgramCS("particle_meshsort", kCS_MeshSort());
    n.bbSort = glShaderCache::buildProgramCS("particle_bbsort", kCS_BbSort());
    n.render = glShaderCache::buildProgramVSFS("particle_render", kVS_Particle(), kFS_Particle());
    if (meshProgram_ || meshTotalVerts_ > 0)
        n.mesh = glShaderCache::buildProgramVSFS("particle_mesh", kVS_ParticleMesh(), kFS_ParticleMesh());
    if (rainProgram_)
        n.rain = glShaderCache::buildProgramVSFS("particle_rain", kVS_FullscreenRain(), kFS_FullscreenRain());
    // #1699R6h9: GL水波sim program (仅sim已就绪时重建)
    if (rippleSimReady_) {
        n.rippleDrop = glShaderCache::buildProgramVSFS("particle_ripple_drop", kVS_FullscreenRain(), kFS_RippleDrop());
        n.rippleUpdate = glShaderCache::buildProgramVSFS("particle_ripple_update", kVS_FullscreenRain(), kFS_RippleUpdate());
        n.rippleRender = glShaderCache::buildProgramVSFS("particle_ripple_render", kVS_FullscreenRain(), kFS_RippleRender());
    }

    if (!n.physics || !n.emit || !n.defrag || !n.compact || !n.sort || !n.bbSort || !n.render) {
        dbgPrint("[particles] 热重载: 新 program 编译失败, 保留旧 shader\n");
        return;  // 析构兜底删除新对象
    }
    if ((meshProgram_ || meshTotalVerts_ > 0) && !n.mesh) {
        dbgPrint("[particles] 热重载: mesh program 编译失败, 保留旧 shader\n");
        return;
    }
    if (rainProgram_ && !n.rain) {
        dbgPrint("[particles] 热重载: rain program 编译失败, 保留旧 shader\n");
        return;
    }
    if (rippleSimReady_ && (!n.rippleDrop || !n.rippleUpdate || !n.rippleRender)) {
        dbgPrint("[particles] 热重载: ripple sim program 编译失败, 保留旧 shader\n");
        return;
    }
    // 全部成功 → 采纳新, 删除旧
    if (gpu_->physicsProgram) glDeleteProgram(gpu_->physicsProgram);
    if (gpu_->emitProgram) glDeleteProgram(gpu_->emitProgram);
    if (gpu_->defragProgram) glDeleteProgram(gpu_->defragProgram); // #1766-R6
    if (gpu_->compactProgram) glDeleteProgram(gpu_->compactProgram);
    if (gpu_->sortProgram) glDeleteProgram(gpu_->sortProgram);
    if (gpu_->bbSortProgram) glDeleteProgram(gpu_->bbSortProgram);
    if (gpu_->renderProgram) glDeleteProgram(gpu_->renderProgram);
    if (meshProgram_) glDeleteProgram(meshProgram_);
    if (rainProgram_) glDeleteProgram(rainProgram_);
    gpu_->physicsProgram = n.physics;
    gpu_->emitProgram = n.emit;
    gpu_->defragProgram = n.defrag; // #1766-R6
    gpu_->compactProgram = n.compact;
    gpu_->sortProgram = n.sort;
    gpu_->bbSortProgram = n.bbSort;
    gpu_->renderProgram = n.render;
    meshProgram_ = n.mesh;
    rainProgram_ = n.rain;
    // #1699R6h9: ripple sim program 采纳
    if (rippleSimReady_) {
        if (rippleDropProgram_) glDeleteProgram(rippleDropProgram_);
        if (rippleUpdateProgram_) glDeleteProgram(rippleUpdateProgram_);
        if (rippleRenderProgram_) glDeleteProgram(rippleRenderProgram_);
        rippleDropProgram_ = n.rippleDrop;
        rippleUpdateProgram_ = n.rippleUpdate;
        rippleRenderProgram_ = n.rippleRender;
    }
    // 置零防析构兜底误删已采纳对象
    n.physics = n.emit = n.defrag = n.compact = n.sort = n.bbSort = n.render = 0;
    n.mesh = n.rain = 0;
    n.rippleDrop = n.rippleUpdate = n.rippleRender = 0;
    dbgPrint("[particles] 热重载: 全部 program 重建成功\n");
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
// 允许0: 禁止用>0.01回落默认, 否则面板拉到0仍可见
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
// 变换每帧更新; 像素仅变化时拷贝/标记脏(避免显示后每帧GL上传卡顿)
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

// #1699R6: 水面线框mask → CS uniforms+纹理绑定 (鱼群出生rejection+活动域限制)
// 语义与fs_fullscreen_rain的screenGlUvToImageUv严格一致:
//   粒子中心化px(y向上) → fx=posX+W/2, fy=H/2-posY(y向下);
//   uvLocal(ImageArea): uv=(fx/W, 1-fy/H); 常规: 旋转(R = [[c,s],[-s,c]])+中心+dW/dH+0.5
//   v=0=纹理首行=图顶 (GL texImage2D首行=v0; CPU waterMaskCpu_[row*res+col]同序)
void ParticleSystem::bindWaterMaskUniforms(uint32_t program, int texUnit) {
    if (!program) return;
    flushMaskTextures();
    const bool wmActive = waterMaskActive_ && waterMaskTex_ != 0 && waterMaskRes_ >= 8;
    GLint loc = myGetUniformLocation(program, "uWaterMaskActive");
    if (loc >= 0) myUniform1f(loc, wmActive ? 1.0f : 0.0f);
    loc = myGetUniformLocation(program, "uWaterMaskUvLocal");
    if (loc >= 0) myUniform1i(loc, maskUvLocal_ ? 1 : 0);
    loc = myGetUniformLocation(program, "uWaterMaskScreen");
    if (loc >= 0) myUniform2f(loc, (float)screenW_, (float)screenH_);
    loc = myGetUniformLocation(program, "uWaterMaskCenter");
    if (loc >= 0) myUniform2f(loc, waterMaskCenterX_, waterMaskCenterY_);
    loc = myGetUniformLocation(program, "uWaterMaskDisp");
    if (loc >= 0) myUniform2f(loc, waterMaskDispW_, waterMaskDispH_);
    loc = myGetUniformLocation(program, "uWaterMaskCosSin");
    if (loc >= 0) myUniform2f(loc, waterMaskCosR_, waterMaskSinR_);
    // #1778R7: 世界屏幕尺寸(显示空间=粒子世界坐标域) — 供mode3出屏判定/
    // 半对角wrap等几何语义; uCollision保持RT语义(巡航速度=FBO尺度校准,
    // 风主钦定现状速度, 勿动!)。worldW_≤0回退screenW_。
    loc = myGetUniformLocation(program, "uWorldScreen");
    if (loc >= 0) myUniform2f(loc, (float)(worldW_ > 0 ? worldW_ : screenW_),
                                       (float)(worldH_ > 0 ? worldH_ : screenH_));
    loc = myGetUniformLocation(program, "uWaterMaskTex");
    if (loc >= 0) myUniform1i(loc, texUnit);
    glActiveTexture(GL_TEXTURE0 + texUnit);
    glBindTexture(GL_TEXTURE_2D, wmActive ? waterMaskTex_ : 0);
    // sampler无绑定状态时采样返回黑=0 → 上游must以uWaterMaskActive门控, 双保险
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
    // #1655/#1686: 全屏雨风 = 首个雨emitter的per-emitter面板风 (无则0 —
    // 禁止回退全局env_, 粒子面板没有全局参数)
    if (loc >= 0) {
        float rwx = 0.0f, rwy = 0.0f;
        for (const auto& e : emitters_) {
            if (e.type != ParticleType::Rain || e.emitRate <= 0.0f) continue;
            // #1686f: NaN哨兵 — 负风(9点/6点方向)是合法值, 旧>=0判断误清零
            if (!std::isnan(e.windBaseX) || !std::isnan(e.windBaseY)) {
                rwx = e.windBaseX;
                rwy = e.windBaseY;
            }
            break;
        }
        myUniform2f(loc, rwx, rwy);
    }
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
// 直接用发射器「水花强度」; 允许0; 禁止回落到0.65
    if (loc >= 0) myUniform1f(loc, splash);
    loc = myGetUniformLocation(rainProgram_, "uTestMode");
    if (loc >= 0) myUniform1i(loc, testMode ? 1 : 0);
// 非随机模型: 雨丝用自定义色(参考向量)
    {
        float rR = 0.72f, rG = 0.80f, rB = 0.90f;
        int useCustom = 0;
        for (const auto& e : emitters_) {
            if ((int)e.type != 7 || e.emitRate <= 0.0f) continue;
            if (e.textureIndex < 0 || e.colorHue < 0.0f) continue;
            float hue = e.colorHue;
            float sat = e.colorSaturation >= 0.0f ? e.colorSaturation : 0.45f;
            float lit = e.colorLightness >= 0.0f ? e.colorLightness : 0.55f;
// 简易HSL→RGB (与shader hsl2rgb一致 h∈[0,1], l,s)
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
// 仅真实上传的场景图启用暗部过滤(纯黑纹理不算)
    if (loc >= 0) myUniform1i(loc, (collisionTexture_ && hasSceneBg_) ? 1 : 0);
// 地面/atmos mask纹理须在粒子GL上下文上传后再绑定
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
// 水面mask → 假水花避让 (DX真水波区域)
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
// #1699R6h9: GL自有水波模拟器 (jquery.ripples 语义移植, 256² RG32F 双FBO乒乓)。
// 鱼群折射 (vs_particle_mesh mode4) 直采 sim 纹理 — 废除 D3D高度场→CPU staging
// 回读→GL上传 链路 (每帧 res²×8B 上传是水波+鱼群共存帧率暴降根因, 风主#8151)。
// 生产全图水波折射仍走 DX11 dx11ripples; 本 sim 是鱼群折射的 GL 侧同源波场,
// 落点由 dx11ripples 转发钩子排队注入 (雨/雹/微风/鼠标/声浪全事件统一)。
#ifndef GL_RG32F
#define GL_RG32F 0x8230  // 注意: 0x8230才是RG32F! 旧代码误写0x8270(无效enum)→纹理创建一直静默失败
#endif
#ifndef GL_RG
#define GL_RG 0x8227
#endif
    if (rippleSimReady_) return;
    if (!gpu_ || !gpu_->dummyVAO || !myGenFramebuffers || !myBindFramebuffer ||
        !myFramebufferTexture2D || !myTexImage2D) return;
    // 失败冷却: 连续失败3次后停止重试 (防每帧重试刷屏+白付创建开销; 热重载时destroy清零)
    if (rippleSimFailCnt_ >= 3) return;

    rippleDropProgram_ = glShaderCache::buildProgramVSFS("particle_ripple_drop", kVS_FullscreenRain(), kFS_RippleDrop());
    rippleUpdateProgram_ = glShaderCache::buildProgramVSFS("particle_ripple_update", kVS_FullscreenRain(), kFS_RippleUpdate());
    rippleRenderProgram_ = glShaderCache::buildProgramVSFS("particle_ripple_render", kVS_FullscreenRain(), kFS_RippleRender());
    if (!rippleDropProgram_ || !rippleUpdateProgram_ || !rippleRenderProgram_) {
        dbgPrint("[particles] ripple sim: program build FAILED (drop=%d update=%d render=%d)\n",
                 (int)rippleDropProgram_, (int)rippleUpdateProgram_, (int)rippleRenderProgram_);
        destroyRippleSim();
        return;
    }

    glGenTextures(2, rippleTex_);
    myGenFramebuffers(2, rippleFbo_);
    GLint prevTexBinding = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTexBinding);
    GLint prevFbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    bool ok = rippleTex_[0] && rippleTex_[1] && rippleFbo_[0] && rippleFbo_[1];
    if (!ok)
        dbgPrint("[particles] ripple sim: gen FAILED tex=(%u,%u) fbo=(%u,%u) err=0x%X\n",
                 rippleTex_[0], rippleTex_[1], rippleFbo_[0], rippleFbo_[1], (unsigned)glGetError());
    for (int i = 0; ok && i < 2; i++) {
        GLenum e0 = glGetError(); // 清历史残留
        glBindTexture(GL_TEXTURE_2D, rippleTex_[i]);
        GLenum e1 = glGetError();
        myTexImage2D(GL_TEXTURE_2D, 0, GL_RG32F, rippleResolution_, rippleResolution_, 0,
                     GL_RG, GL_FLOAT, nullptr);
        GLenum e2 = glGetError();
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        GLenum e3 = glGetError();
        myBindFramebuffer(GL_FRAMEBUFFER, rippleFbo_[i]);
        myFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                               rippleTex_[i], 0);
        GLenum e4 = glGetError();
        const GLenum st = myCheckFramebufferStatus(GL_FRAMEBUFFER);
        GLenum e5 = glGetError();
        dbgPrint("[particles] ripple sim FBO[%d]: stale=0x%X bind=0x%X teximg=0x%X param=0x%X fbattach=0x%X afterchk=0x%X status=0x%X\n",
                 i, (unsigned)e0, (unsigned)e1, (unsigned)e2, (unsigned)e3, (unsigned)e4,
                 (unsigned)e5, (unsigned)st);
        if (st != 0x8CD5 /*GL_FRAMEBUFFER_COMPLETE*/) ok = false;
        // 初始静止水面 h=0,v=0 (粒子GL上下文所有glClear点均自设clearColor,
        // 此处改写clearColor状态无持久影响)
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    myBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prevFbo);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prevTexBinding);
    if (!ok) {
        dbgPrint("[particles] ripple sim: FBO/tex create FAILED\n");
        destroyRippleSim();
        ++rippleSimFailCnt_;
        return;
    }
    rippleWrite_ = 0;
    rippleRead_ = 1;
    rippleSimReady_ = true;
    rippleSimFailCnt_ = 0;
    dbgPrint("[particles] ripple sim ready: res=%d RG32F ping-pong (GL自有波场, 零CPU上传)\n",
             rippleResolution_);
}

bool ParticleSystem::queryRippleActive() const {
// 仅「水波」发射器激活时才画 → 禁止误染萤火虫/其它粒子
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
    radiusPx = lerp(12.0f, 36.0f, a01);          // 榛樿 ~20
    perturbance = lerp(0.01f, 0.06f, b01);       // 榛樿 ~0.03
    strength = lerp(0.5f, 2.0f, c01);            // 鼠标落点强度倍率
}

// 忠实移植 Ripples.prototype.drop(x, y, radius, strength)
void ParticleSystem::rippleDrop(float x, float y, float elW, float elH,
                                float radiusPx, float strength) {
    if (!rippleSimReady_ || !gpu_ || !gpu_->dummyVAO) return;
    if (elW < 1.0f || elH < 1.0f) return;

    const float longestSide = std::max(elW, elH);
    const float radius = radiusPx / longestSide;
    // #1699R6h9: center=[0,1]域 (fs_ripple_drop: coord=gl_FragCoord/res, v向上);
    // y 原点在元素顶部; 半径长边归一 (纹理空间圆, 与 DX dropSegAtImageUV 同语义)
    const float cx = x / elW;
    const float cy = 1.0f - y / elH;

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

// #1699R6h9: DX落点桥队列 (dx11ripples::dropSegAtImageUV 转发钩子调用, 任意线程安全)
// iu/iv: 图片UV (v=0顶, 与 DX imageUVToHf 同域); radiusPx/strength: DX 透视衰减后值
void ParticleSystem::rippleQueueDrop(float iu0, float iv0, float iu1, float iv1,
                                     float radiusPx, float strength) {
    if (radiusPx < 0.05f || strength < 1e-6f) return;
    std::lock_guard<std::mutex> lk(rippleDropMtx_);
    // 队列上限 (DX每帧≤~2落点, 正常远小于此; 溢出丢弃最旧防无界增长)
    if (pendingGlDrops_.size() > 64)
        pendingGlDrops_.erase(pendingGlDrops_.begin());
    pendingGlDrops_.push_back({ iu0, iv0, iu1, iv1, radiusPx, strength });
}

// #1699R6h9: 模拟驱动 (render() mesh pass前调用, GL上下文内):
//   - queryRippleActive() 门控: 无水波emitter零开销 (sim停步, uRippleE.z=0鱼折射关)
//   - 消费DX转发落点队列 → 多点drop (线段插值, 连续线状) + 每帧 updateSim×1
//   - testOn (testFlags 0x100 / testMode): 验收注入固定3 drops+12 update
void ParticleSystem::rippleStepSim(bool testMode) {
    // #1778 Z6c-v2: 首帧跳过水面sim初始化(3程序编译+FBO ~50ms移出关键路径) —
    // part2的ensureRippleSim再启; queryRippleActive也免(避免早探)
    if (rippleSimDeferred_) return;
    const bool testOn = testMode || (testFlags_ & 0x100) != 0;
    const bool active = testOn || queryRippleActive();
    if (!active) {
        if (rippleSimWasActive_) rippleSimWasActive_ = false; // 下降沿: 下次激活清残留波场
        return;
    }
    ensureRippleSim();
    if (!rippleSimReady_ || !gpu_ || !gpu_->dummyVAO) return;
    // 无场景图不跑 (避免无背景时浪费; testOn验收路径除外)
    if (!testOn && !(collisionTexture_ && hasSceneBg_)) return;

    // 保存GL状态 (在mesh program uniform设置序列中被调用)
    GLint prevFbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    GLint prevVp[4] = {};
    glGetIntegerv(GL_VIEWPORT, prevVp);
    GLint prevProg = 0;
    glGetIntegerv(0x8B8D /*GL_CURRENT_PROGRAM*/, &prevProg);
    GLint prevActiveTex = 0;
    glGetIntegerv(0x84E0 /*GL_ACTIVE_TEXTURE*/, &prevActiveTex);
    // #1699R6h9b(风主: 所有粒子全黑): sim内部drop/update把TEXTURE0换成水波纹理
    // → 污染render()入口绑定的粒子图集(uTextureAtlas=unit0) → mesh+billboard
    // 全部粒子采样全黑。出口必须恢复TEXTURE0绑定。
    glActiveTexture(GL_TEXTURE0);
    GLint prevTex0Binding = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex0Binding);

    // active上升沿: 清残留波场 (停机期间波场冻结, 重启时旧波闪现)
    if (!rippleSimWasActive_) {
        for (int i = 0; i < 2; i++) {
            myBindFramebuffer(GL_FRAMEBUFFER, rippleFbo_[i]);
            glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        myBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prevFbo);
        rippleSimWasActive_ = true;
    }

    const float elW = (float)screenW_, elH = (float)screenH_;
    if (testOn) {
        // 0x100验收: 边沿一次性注入 (每帧重复会无限抬升水位)
        if (!rippleTestInjected_) {
            float dropRate = 12.0f, strength = 1.0f, perturbance = 0.03f, radiusPx = 20.0f;
            queryRippleDrawParams(dropRate, strength, perturbance, radiusPx);
            rippleDrop(elW * 0.50f, elH * 0.50f, elW, elH, radiusPx, 0.14f);
            rippleDrop(elW * 0.35f, elH * 0.40f, elW, elH, radiusPx * 0.8f, 0.01f);
            rippleDrop(elW * 0.65f, elH * 0.55f, elW, elH, radiusPx * 1.2f, 0.01f);
            rippleTestInjected_ = true;
        }
        for (int i = 0; i < 12; i++) rippleUpdateSim();
    } else {
        // 消费DX转发落点: 图片UV(v=0顶)→FBO fragcoord px(y向上)→元素内px(y向下)
        std::vector<RippleDropSeg> segs;
        {
            std::lock_guard<std::mutex> lk(rippleDropMtx_);
            segs.swap(pendingGlDrops_);
        }
        for (const auto& s : segs) {
            if (imgRectFbo_[2] < 1.0f || imgRectFbo_[3] < 1.0f) break; // 无图片矩形
            const float fx0 = imgRectFbo_[0] + s.iu0 * imgRectFbo_[2];
            const float fy0 = imgRectFbo_[1] + (1.0f - s.iv0) * imgRectFbo_[3]; // fragcoord y向上
            const float fx1 = imgRectFbo_[0] + s.iu1 * imgRectFbo_[2];
            const float fy1 = imgRectFbo_[1] + (1.0f - s.iv1) * imgRectFbo_[3];
            // 线段插值多点drop (步长≈半径一半, 快速鼠标移动仍连续线状)
            const float segLen = std::sqrt((fx1 - fx0) * (fx1 - fx0) + (fy1 - fy0) * (fy1 - fy0));
            int nSteps = (int)(segLen / (std::max)(s.radiusPx * 0.5f, 1.0f)) + 1;
            if (nSteps > 64) nSteps = 64;
            if (nSteps < 1) nSteps = 1;
            for (int k = 0; k < nSteps; k++) {
                const float t = (nSteps > 1) ? (float)k / (float)(nSteps - 1) : 0.0f;
                const float fx = fx0 + (fx1 - fx0) * t;
                const float fy = fy0 + (fy1 - fy0) * t;
                rippleDrop(fx, elH - fy, elW, elH, s.radiusPx, s.strength); // 元素内y向下
            }
        }
        rippleUpdateSim();
    }

    // 恢复状态 (含TEXTURE0绑定 — sim曾把图集绑定污染为水波纹理)
    myBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prevFbo);
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
    if (prevProg) glUseProgram((GLuint)prevProg);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex0Binding);
    glActiveTexture((GLenum)prevActiveTex);
}

void ParticleSystem::drawFullscreenRipples(bool testMode) {
    if (!rippleSimDeferred_) ensureRippleSim(); // #1778 Z6c-v2: 首帧延后(同rippleStepSim)
    if (!rippleSimReady_ || !gpu_ || !gpu_->dummyVAO) return;

// 无场景图: 绝不用(避免黑不透明盖住萤火虫/布料/其它粒子)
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

// 回到调用方FBO/视口(粒子overlay), 再画折射层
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

// 恢复纹理单元, 避免渲染后续mesh/萤火虫无关但同GL上下文的粒子pass
    glActiveTexture(GL_TEXTURE0 + 1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture((GLenum)prevActiveTex);
    if (prevProg) glUseProgram((GLuint)prevProg);
}

// R3d: compact分类计数异步消费 — 已废弃(保留接口防外部引用)。
// fence异步方案在无限帧率/auto-test场景CPU大幅超前GPU时fence永不到达,
// draw=0全黑; 同步回读经#1699R3d消除其他同步点(水波Map门控+柔体梯度)后
// 不再构成帧率瓶颈, 回归v59同步语义。
bool ParticleSystem::tryConsumeCompactCounters() {
    return false;
}

void ParticleSystem::render(uint32_t textureAtlas) {
    if (!initialized_ || !gpu_) return;
    // #1778 Z6c-v2诊断: render()首3帧分段(head/sorts/mesh/bb) — 定位render JIT 310ms构成
    static int s_rN2 = 0;
    static double s_rT2[6] = {0, 0, 0, 0, 0, 0};
    int rIdx = ++s_rN2;
    auto rMark2 = [&](int k) {
        s_rT2[k] = std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
    };
    rMark2(0);

    // 确保compute shader写入对vertex shader可见
    myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    // ===== GPU-driven compact: 压缩活粒子索引 → drawIndices =====
    // 渲染实例数=上一帧分类活数 (本帧帧首回读), draw 走普通 instanced:
    // indirect draw (glDrawArraysIndirect) 在本机 NVIDIA 驱动上静默失效
    // (GPU CS 写入 + renderOnly CPU 直写两条路径均 0 像素), 改用已被雨/水波
    // 验证可见的 instanced draw。GPU 负载与 indirect 完全相同: 实例数=活粒子数
    // 零死槽, 死粒子由 VS life<=0 cull; 爆发帧 1 帧滞后(下帧补上)。
    {
        // === v59闪烁根治: 本帧compact后回读本帧真实分类活数 ===
        // 旧逻辑用"上一帧回读值"作本帧draw实例数/排序范围基址 → 本帧有效条目数(meshAlive_current)
        // 与draw/排序范围基址(上帧值)跨帧错位；当count越过上帧pow2边界时[padded..]槽未排序未填哨兵→读到stale→"消失又闪现"。
        // 新逻辑：先清零→compact→回读本帧计数写入last*_，使 fill起点(counter.meshAlive本帧)/padded基址(last*_本帧)/draw实例数(last*_本帧)/有效条目(meshIdx[0..meshAlive_current))四者同帧严格一致，彻底消除跨帧错位。代价：每帧多一次小回读同步(已有同类回读模式)。
        // A) CPU清零计数(必须在compact atomicAdd前清零，令其从0起累加本帧计数)
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterAliveSSBO);
        uint32_t zeros[16] = {}; // ≥shader block 64B
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(zeros), zeros);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

        // B) compact: 窗口扫描→分类压缩索引+计数(写入counterAliveSSBO供本帧回读)
        glUseProgram(gpu_->compactProgram);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->meshIndexSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, gpu_->counterAliveSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, gpu_->bbIndexSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 9, gpu_->hailIndexSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10, gpu_->fishIndexSSBO); // #1699 鱼群专属列表
        GLint crLoc = myGetUniformLocation(gpu_->compactProgram, "uScanRange");
        if (crLoc >= 0) myUniform1i(crLoc, renderInstanceCount_);
        int compactGroups = (renderInstanceCount_ + 63) / 64;
        myDispatchCompute(compactGroups, 1, 1);
        myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        glUseProgram(0);

        // C) #1699R3d: compact后同步回读本帧真实分类活数(v59语义保留)。
        // 性能注: 本回读是每帧CPU↔GPU同步点, 但 #1699R3d 已消除全部其他每帧
        // 同步点(水波高度场Map加鱼群门控/柔体补步梯度防死循环), 单独此点在
        // GPU-bound稳态下等价于帧节流, 实测marronbells全特效场景1300-2000fps,
        // 不再是#8090帧率断崖的组成成分。曾试fence异步消费(零等待), 但
        // 无限帧率/auto-test场景CPU大幅超前GPU导致fence永不到达→draw=0全黑,
        // 兜底(v2统计/v3窗口上界)均无法完全覆盖, 故回归同步语义求稳。
        {
            uint32_t curAlive[4] = {};
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterAliveSSBO);
            if (myGetBufferSubData)
                myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(curAlive), curAlive);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            lastMeshAlive_ = (curAlive[0] <= (uint32_t)maxParticles_) ? (int)curAlive[0] : 0;
            lastBbAlive_   = (curAlive[1] <= (uint32_t)maxParticles_) ? (int)curAlive[1] : 0;
            lastHailAlive_ = (curAlive[2] <= (uint32_t)maxParticles_) ? (int)curAlive[2] : 0;
            lastFishAlive_ = (curAlive[3] <= (uint32_t)maxParticles_) ? (int)curAlive[3] : 0;
        }
        // #1683临时诊断: 每60帧打印活数趋势 (env FCC_PARTDBG=1启用)
        static int s_partDbgAge = 0; static bool s_partDbgInit = false; static bool s_partDbgOn = false;
        if (!s_partDbgInit) { s_partDbgInit = true; const char* e = getenv("FCC_PARTDBG"); s_partDbgOn = (e && e[0] == '1'); }
        if (s_partDbgOn && ++s_partDbgAge >= 60) {
            s_partDbgAge = 0;
            printf("[partCountDiag] statsActive=%d meshAlive=%d bbAlive=%d hailAlive=%d fishAlive=%d inst=%d csRangeFloor=%d\n",
                   (int)stats_.activeParticles, lastMeshAlive_, lastBbAlive_, lastHailAlive_, lastFishAlive_,
                   renderInstanceCount_, csRangeFloor_);
            fflush(stdout);
        }

        // 3b) v58b: meshIdx 深度排序 (bitonic) — 消除透明粒子交叠闪烁
        //   根因: compact 用 atomicAdd 并行 append → meshIdx 顺序每帧随机
        //   → 交叠透明 over 混合顺序跳变 → 闪烁。
        //   正确流程(教训: 读侧虚拟化哨兵会因bitonic降序run把有效条目挤出
        //   有效区永久丢失→粒子"消失又闪现"): ①fill CS物理填哨兵 ②纯排序
        //   条目只在数组内重排, 最终升序哨兵沉尾, 零丢失。
        //   键=-z升序=z降序=远(z大)先画, over混合正确。
        //   排序范围=nextPow2(max(lastMeshAlive_, 本帧实例数上限…))覆盖VS读取
        //   的全部槽位 [0, lastMeshAlive_), 哨兵槽VS端过滤。
        rMark2(4);   // head+compact+回读完成
        if (gpu_->sortProgram && gpu_->fillSentinelProgram && lastMeshAlive_ > 1) {
            int nReal = lastMeshAlive_;
            int padded = 1;
            while (padded < nReal) padded <<= 1;      // 补到2的幂
            // ① fill: [meshAlive(本帧GPU活数), padded) 物理写哨兵
            glUseProgram(gpu_->fillSentinelProgram);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->meshIndexSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, gpu_->counterAliveSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, gpu_->bbIndexSSBO);
            GLint fpLoc = myGetUniformLocation(gpu_->fillSentinelProgram, "uPadded");
            GLint fmLoc = myGetUniformLocation(gpu_->fillSentinelProgram, "uMode");
            if (fpLoc >= 0) myUniform1i(fpLoc, padded);
            if (fmLoc >= 0) myUniform1i(fmLoc, 0);
            int fillGroups = (padded + 255) / 256;
            myDispatchCompute(fillGroups, 1, 1);
            myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            glUseProgram(0);
            // ② 纯 bitonic 排序全范围
            glUseProgram(gpu_->sortProgram);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->meshIndexSSBO);
            GLint scLoc = myGetUniformLocation(gpu_->sortProgram, "uCount");
            GLint stLoc = myGetUniformLocation(gpu_->sortProgram, "uStage");
            GLint spLoc = myGetUniformLocation(gpu_->sortProgram, "uPass");
            if (scLoc >= 0) myUniform1i(scLoc, padded);
            int sortGroups = (padded + 255) / 256;
            for (int k = 2; k <= padded; k <<= 1) {
                for (int j = k >> 1; j > 0; j >>= 1) {
                    if (stLoc >= 0) myUniform1i(stLoc, k);
                    if (spLoc >= 0) myUniform1i(spLoc, j);
                    myDispatchCompute(sortGroups, 1, 1);
                    myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
                }
            }
            glUseProgram(0);
        }

        // 3c) v58b: bbIdx 深度排序 (bitonic) — 雪花/火焰/烟花/萤火虫交叠闪烁同理
        //   键 = 视角俯仰旋转后 -z2 升序 = z2降序 = 远→近 (与绘制深度同键)
        if (gpu_->bbSortProgram && gpu_->fillSentinelProgram && lastBbAlive_ > 1) {
            int nReal = lastBbAlive_;
            int padded = 1;
            while (padded < nReal) padded <<= 1;
            // ① fill: [bbAlive, padded) 物理写哨兵
            glUseProgram(gpu_->fillSentinelProgram);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->meshIndexSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, gpu_->counterAliveSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, gpu_->bbIndexSSBO);
            GLint fpLoc = myGetUniformLocation(gpu_->fillSentinelProgram, "uPadded");
            GLint fmLoc = myGetUniformLocation(gpu_->fillSentinelProgram, "uMode");
            if (fpLoc >= 0) myUniform1i(fpLoc, padded);
            if (fmLoc >= 0) myUniform1i(fmLoc, 1);
            int fillGroups = (padded + 255) / 256;
            myDispatchCompute(fillGroups, 1, 1);
            myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            glUseProgram(0);
            // ② 纯 bitonic 排序全范围
            glUseProgram(gpu_->bbSortProgram);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, gpu_->bbIndexSSBO);
            // #1699R6: per-emitter 视角 — 排序CS按粒子归属emitter读viewParams.x
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);
            GLint scLoc = myGetUniformLocation(gpu_->bbSortProgram, "uCount");
            GLint stLoc = myGetUniformLocation(gpu_->bbSortProgram, "uStage");
            GLint spLoc = myGetUniformLocation(gpu_->bbSortProgram, "uPass");
            GLint vaLoc = myGetUniformLocation(gpu_->bbSortProgram, "uViewAngle");
            GLint wcLocS = myGetUniformLocation(gpu_->bbSortProgram, "uEmitterWindCount");
            if (scLoc >= 0) myUniform1i(scLoc, padded);
            if (vaLoc >= 0) myUniform1f(vaLoc, viewAngle_);
            if (wcLocS >= 0) myUniform1i(wcLocS, emitterWindCount_);
            int sortGroups = (padded + 255) / 256;
            for (int k = 2; k <= padded; k <<= 1) {
                for (int j = k >> 1; j > 0; j >>= 1) {
                    if (stLoc >= 0) myUniform1i(stLoc, k);
                    if (spLoc >= 0) myUniform1i(spLoc, j);
                    myDispatchCompute(sortGroups, 1, 1);
                    myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
                }
            }
            glUseProgram(0);
        }
        rMark2(1);   // sorts完成(fillSentinel+meshsort+bbsort)
    }
    // VS读取分类索引: mesh pass=6, billboard pass=8
    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->meshIndexSSBO);
    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, gpu_->bbIndexSSBO);
// 曲线mask纹理必须在本GL上下文上传
    flushMaskTextures();

    // 璁剧疆娓叉煋鐘舵€?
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

// ===== Pass 0: 全屏程序化雨丝(零mesh, 含配套水花/水波) =====
    if ((drawTypeMask_ & (1u << 7)) != 0)
        drawFullscreenRain(false);

// ===== Pass 1: 3D Mesh渲染 (有mesh数据的类型) =====
// 严格模式: Leaf/Petal/Dandelion/Paper 必须走mesh路径, 不允许billboard fallback
    if (!meshProgram_ || !meshVertSSBO_ || meshTotalVerts_ <= 0) {
// mesh渲染管线未就绪 → 这是严重错误!
        static int s_meshErrReported = 0;
        if (s_meshErrReported < 3) {
            s_meshErrReported++;
            dbgPrint("[particle_render] !!! MESH PIPELINE BROKEN: prog=%d ssbo=%d verts=%d 鈥?Leaf/Petal/Paper will be INVISIBLE!\n",
                     (int)meshProgram_, (int)meshVertSSBO_, meshTotalVerts_);
        }
// 不回退到billboard → 让问题暴露
    } else {
    glUseProgram(meshProgram_);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, meshVertSSBO_);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, meshInfoSSBO_);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 11, meshVarOffSSBO_); // R10f: 非均匀变体偏移表

        loc = myGetUniformLocation(meshProgram_, "uScreenSize");
        myUniform2f(loc, (float)screenW_, (float)screenH_);
        loc = myGetUniformLocation(meshProgram_, "uTestOrtho");
        if (loc >= 0) myUniform1f(loc, testOrtho_);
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
        // #1667: 昆虫per-emitter参数 (vfx/光照/各向异性/法线) — VS按粒子发射器索引读取
        loc = myGetUniformLocation(meshProgram_, "uEmitterWindCount");
        if (loc >= 0) myUniform1i(loc, emitterWindCount_);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);
        // #1686b: 云雾/烟雾 per-emitter 风致平流 — VS按粒子归属emitter计算
        // drive/风向(vWindDrv/vWindDir varying), FS密度场滚动不再用全局uniform
        // (旧uEnvWindMesh/uCloudWindDrv 取首个emitter → 类型间互串, 已删)。
        // 仅需补传 per-type 风感度回退表(无归属粒子用)。
        {
            float wfTable[17];
            for (int i = 0; i < 17; i++) {
                TypeParams tp = getDefaultParams((ParticleType)i);
                wfTable[i] = tp.windFactor;
            }
            for (const auto& em : emitters_) {
                int ti = (int)em.type;
                if (ti < 0 || ti >= 17) continue;
                if (em.windFactorOverride >= 0.0f)
                    wfTable[ti] = em.windFactorOverride;
            }
            loc = myGetUniformLocation(meshProgram_, "uTypeWindFactor[0]");
            if (loc >= 0) myUniform1fv(loc, 17, wfTable);
        }
        // per-type 光照/各向异性/法线数组 (per-emitter → per-type)
        loc = myGetUniformLocation(meshProgram_, "uTypeLight[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeLight_[0][0]);
        loc = myGetUniformLocation(meshProgram_, "uTypeAniso[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeAniso_[0][0]);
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
        // Perlin法线贴图纹理 (TEXTURE4)
        glActiveTexture(GL_TEXTURE0 + 4);
        glBindTexture(GL_TEXTURE_2D, perlinNormalTex_);
        loc = myGetUniformLocation(meshProgram_, "uPerlinNormalTex");
        if (loc >= 0) myUniform1i(loc, 4);
        // #1699R6h9: 鱼群水波折射 (mode4固定位置) — 直采GL自有水波sim纹理 (零CPU上传)
        // 驱动模拟: 消费DX转发落点 + updateSim×1 (无水波emitter时零开销跳过)
        rippleStepSim(false);
        {
            const bool rAct = rippleSimReady_ &&
                (queryRippleActive() || (testFlags_ & 0x100) != 0);
            glActiveTexture(GL_TEXTURE0 + 5);
            if (rAct) glBindTexture(GL_TEXTURE_2D, rippleTex_[rippleRead_]);
            else glBindTexture(GL_TEXTURE_2D, 0);
            loc = myGetUniformLocation(meshProgram_, "uRippleHF");
            if (loc >= 0) myUniform1i(loc, 5);
            // B=[水波透视vfxE, 折射幅度perturbance, 0, 0] (main_dx11同源传入)
            float rB[4] = { ripplePersp_, ripplePerturbance_, 0.0f, 0.0f };
            loc = myGetUniformLocation(meshProgram_, "uRippleB");
            if (loc >= 0) myUniform4fv(loc, 1, rB);
            // C=[windDirX, windDirY, windAmp, 0] (#1652 风生微波, dx11ripples同源)
            float rC[4] = { rippleWindDirX_, rippleWindDirY_, rippleWindAmp_, 0.0f };
            loc = myGetUniformLocation(meshProgram_, "uRippleC");
            if (loc >= 0) myUniform4fv(loc, 1, rC);
            float rD[4] = { rippleTurbAmp_, rippleWindPhase_, rippleTurbPhase_, rippleGustAmp_ };
            loc = myGetUniformLocation(meshProgram_, "uRippleD");
            if (loc >= 0) myUniform4fv(loc, 1, rD);
            // E=[0,0,active,0] (sim域=全FBO, VS直接由uScreenSize换算UV)
            float rE[4] = { 0.0f, 0.0f, rAct ? 1.0f : 0.0f, 0.0f };
            loc = myGetUniformLocation(meshProgram_, "uRippleE");
            if (loc >= 0) myUniform4fv(loc, 1, rE);
        }
        // v37: 各向异性参数 (从第一个emitter读取)
        {
          float fR=0, fG=0, fB=0, fS=0; bool nme=true; float nS=0.3f;
          if (!emitters_.empty()) { const auto& e0=emitters_[0]; fR=e0.anisoR; fG=e0.anisoG; fB=e0.anisoB; fS=e0.anisoStrength; nme=e0.normalMapEnabled; nS=e0.normalStrength; }
          loc = myGetUniformLocation(meshProgram_, "uAniso");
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
// Pass 1a0: 雪雹陨(t8)专属通道 — 二分draw (#1699R2 根因修复)
//   根因: flake quad(billboard)与深度缓冲互相冲突 — LEQUAL对旧帧深度失败
//   (粒子漂移后新深度>旧深度) → 片元永久丢失(实测跨测试随机仅3~385px存活)。
//   flake是平面billboard无立体遮挡语义 → 独立无深度通道;
//   冰雹/陨石mesh(hv4-9)保留写深度(立体遮挡fish语义不变)。
//   诊断实证: NODEPTH=1 → flake全部确定性可见(1.4~1.7%); depth on → 随机残迹。
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        if (meshCounts_[8] > 0 && (mask & (1u << 8)) != 0) {
            // v58: meshIdx已按深度bitonic排序, 前lastHailAlive_槽不再保证是冰雹
            // → 临时把冰雹专属列表hailIdx(binding=9)绑到binding=6供VS读取, 画完恢复
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->hailIndexSSBO);
            loc = myGetUniformLocation(meshProgram_, "uCurrentType");
            myUniform1i(loc, 8);
            GLint hpmLoc = myGetUniformLocation(meshProgram_, "uHailPassMode");

            // ── 子pass A: 雪flake billboard (hv0-3) — 无深度测试/写入 ──
            if (hpmLoc >= 0) myUniform1i(hpmLoc, 1);
            bool depthWasOn = glIsEnabled(GL_DEPTH_TEST) != 0;
            glDisable(GL_DEPTH_TEST);
            if (myDepthMask) myDepthMask(GL_FALSE);
            myDrawArraysInstanced(GL_TRIANGLES, 0, (meshVarMaxVerts_[8] > 0) ? meshVarMaxVerts_[8] : meshCounts_[8] / 10, lastHailAlive_);

            // ── 子pass B: 冰雹/陨石mesh (hv4-9) — 关深度测试(stale深度毒害同源)
            //    但保留深度写入 → 后续fish pass深度测试仍被球体遮挡(立体遮挡语义保留) ──
            if (hpmLoc >= 0) myUniform1i(hpmLoc, 2);
            glDisable(GL_DEPTH_TEST);
            if (myDepthMask) myDepthMask(GL_TRUE);
            myDrawArraysInstanced(GL_TRIANGLES, 0, (meshVarMaxVerts_[8] > 0) ? meshVarMaxVerts_[8] : meshCounts_[8] / 10, lastHailAlive_);
            if (depthWasOn) glEnable(GL_DEPTH_TEST); // 恢复给fish pass深度测试
            if (hpmLoc >= 0) myUniform1i(hpmLoc, 0);
            if (myDepthMask) myDepthMask(GL_FALSE); // 恢复透明pass默认(不写深度)
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->meshIndexSSBO);
        }
        if (myDepthMask) myDepthMask(GL_FALSE);
// Pass 1a00: #1699 鱼群(t6)专属通道 — 复刻冰雹机制: meshIdx共享链(sort/sentinel)对新类型
// 在部分帧序下不稳定导致整鱼不可见; fishIdx由compact直写不受sort影响, 直绘最稳。
        if (meshCounts_[6] > 0 && (mask & (1u << 6)) != 0) {
            // 临时把鱼群专属列表fishIdx(binding=10)绑到binding=6供VS读取, 画完恢复
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->fishIndexSSBO);
            loc = myGetUniformLocation(meshProgram_, "uCurrentType");
            myUniform1i(loc, 6);
            // R9n99m15: VS顶点dump — 鲨变体3实例0全变换rp写binding=7, 画完回读temp/meshdump.bin
            if (meshDumpArmed_) {
                if (!dbgDumpSSBO_) glGenBuffers(1, &dbgDumpSSBO_);
                myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, dbgDumpSSBO_);
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, dbgDumpSSBO_);
                glBufferData(GL_SHADER_STORAGE_BUFFER, 5904 * 16, nullptr, GL_DYNAMIC_READ);
                loc = myGetUniformLocation(meshProgram_, "uDbgDumpOn");
                if (loc >= 0) myUniform1i(loc, 1);
                dbgPrint("[MESH-DUMP] arm: loc=%d alive=%d\n", loc, lastFishAlive_);
            }
            myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            // ── #8202 鱼pass真z-test (风主明确要求) ──
            // ①清深度: 消stale跨帧深度毒害(旧帧鱼位置≠新帧, LEQUAL下边缘残迹闪烁;
            //   冰雹跨类型遮挡语义让位于鱼自身像素级正确遮挡)
            // ②显式enable test+LEQUAL+写深度: 背腹片投影重叠/鳍根埋入/眼球嵌体的
            //   真实像素遮挡, 配合FS背面剔除双保险
            glClear(0x00000100 /*GL_DEPTH_BUFFER_BIT*/);
            glEnable(GL_DEPTH_TEST);
            if (myDepthFunc) myDepthFunc(GL_LEQUAL);
            if (myDepthMask) myDepthMask(GL_TRUE);
            // 绘制范围=单变体展开顶点数 (VS按texIdxF-62偏移+nv裁剪)
            myDrawArraysInstanced(GL_TRIANGLES, 0, (meshVarMaxVerts_[6] > 0) ? meshVarMaxVerts_[6] : meshCounts_[6] / 10, lastFishAlive_);
            // R9n99m15: dump回读 → temp/meshdump.bin (一次)
            // m15b: 回读守卫lastFishAlive_>0 — armed期间空绘制帧(粒子未emit,
            // instanceCount=0空跑)不消耗armed, 否则首帧空跑即回读全0buffer+清armed
            // (m15实测meshdump.bin全0的根因: warmup首帧lastFishAlive_=0)
            if (meshDumpArmed_ && lastFishAlive_ > 0) {
                if (myGetBufferSubData) {
                    glBindBuffer(GL_SHADER_STORAGE_BUFFER, dbgDumpSSBO_);
                    static std::vector<float> dumpBuf;
                    dumpBuf.resize(5904 * 4);
                    myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 5904 * 16, dumpBuf.data());
                    FILE* df = fopen("temp/meshdump.bin", "wb");
                    if (df) { fwrite(dumpBuf.data(), 4, 5904 * 4, df); fclose(df);
                        dbgPrint("[MESH-DUMP] saved temp/meshdump.bin (%d verts)\n", 2952); }
                }
                meshDumpArmed_ = 0;
                myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, 0);
            }
            glDisable(GL_DEPTH_TEST);   // 恢复透明pass默认(不测不写)
            if (myDepthMask) myDepthMask(GL_FALSE);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->meshIndexSSBO);
        }
        // Pass 1a: 单draw-call渲染所有mesh类型 (shader中按粒子type自动选择mesh范围)
        // 合并前: 每种type一个draw call (最多9个), 合并后: 1个 draw call
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        // v35b: 透明面Z-sort — 关闭深度写入(避免透明面闪烁)
        // 昆虫翅膀绘制顺序由mesh顶点顺序保证: 后翅先画→前翅后画→前翅覆盖
        if (myDepthMask) myDepthMask(GL_FALSE);
        glDisable(GL_DEPTH_TEST);
        {
            // 计算Pass 1a需要渲染的最大顶点数 (合并变体type取单variant数)
            int maxDraw = 0;
            for (int t = 0; t < (int)ParticleType::Count; t++) {
                if (meshCounts_[t] <= 0) continue;
                // #1699: t6鱼群改走mesh pass, 从排他列表移除 (t8仍由深度pass专属绘制)
                if (t == 8 || t == 9 || t == 10 || t == 13 || t == 14 || t == 15) continue;
                if ((mask & (1u << t)) == 0) continue;
                int dc = meshCounts_[t];
        if (t == (int)ParticleType::Insect || t == (int)ParticleType::Bird
         || t == (int)ParticleType::Snow || t == (int)ParticleType::Hail)
                    dc = (meshVarMaxVerts_[t] > 0) ? meshVarMaxVerts_[t] : meshCounts_[t] / 10; // R10f: 非均匀变体draw count=max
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
                    // GPU-driven: 实例数=lastMeshAlive_ (compact分类索引+VS cull)
                    myDrawArraysInstanced(GL_TRIANGLES, 0, maxDraw, lastMeshAlive_);
                    myUniform1i(loc, 0);
                }
                myDrawArraysInstanced(GL_TRIANGLES, 0, maxDraw, lastMeshAlive_);
            }
        }
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        myBindVertexArray(0);
    }
    rMark2(2);   // mesh pass完成(含t15体积raymarch)

    // ===== Pass 2: Billboard (Spark/Lightning/Fire/Firework; #1679飞鸟/#1699鱼群已移mesh pass) =====
    const uint32_t bbMask = (1u << 4) | (1u << 9) | (1u << 10) | (1u << 13);
    // 昆虫(type=16)的星尘粒子是type=4 Spark，由compute shader动态生成
    // 当有昆虫emitter时，即使没有独立的Spark emitter，也需要渲染Pass 2的Spark粒子
    // #1679: 飞鸟(type=5)同理走mesh pass, 不触发bbPass (除非并存火星/雪花等)
    // #1699R5(总根因): 雪雹陨(t8)的飞行拖尾/落地爆炸子粒子是type4(由cs_physics动态
    // fwAllocChild spawn, #8090 风主"陨石拖尾/落地爆炸为什么不实现"观感) —
    // 纯陨石场景drawTypeMask只有bit8, 不开bb pass → 拖尾/爆炸火星永不渲染!
    const bool needBoltFx = (drawTypeMask_ & (1u << 8)) != 0;
    const bool needBillboard = (drawTypeMask_ & bbMask) != 0 || (drawTypeMask_ & (1u << 16)) != 0 || needBoltFx;
    // Z6c-v2: renderProgram懒加载(首用即载, 非启动关键路径)
    if (needBillboard && !gpu_->renderProgram)
        gpu_->renderProgram = glShaderCache::buildProgramVSFS(
            "particle_render", kVS_Particle(), kFS_Particle());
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
        // per-type 光照/各向异性/法线数组 (per-emitter → per-type)
        loc = myGetUniformLocation(gpu_->renderProgram, "uTypeLight[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeLight_[0][0]);
        loc = myGetUniformLocation(gpu_->renderProgram, "uTypeAniso[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeAniso_[0][0]);
        loc = myGetUniformLocation(gpu_->renderProgram, "uTypeNormalWind[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeNormalWind_[0][0]);
        loc = myGetUniformLocation(gpu_->renderProgram, "uEnvWind");
        // #1686: 面板风已per-emitter(VS读emitters[em].windEnv); uEnvWind仅传
        // 外部风(越界兜底=纯外部风)。env_.windBase恒0 — 粒子面板没有全局参数
        if (loc >= 0) myUniform2f(loc, env_.breezeWindX + env_.airwaveWindX, env_.breezeWindY + env_.airwaveWindY);
        // #1655 per-emitter 风: VS火焰歪斜按粒子所属emitter取面板风; 外部风(微风+声浪)全局叠加
        loc = myGetUniformLocation(gpu_->renderProgram, "uEnvWindExt");
        if (loc >= 0) myUniform2f(loc, env_.breezeWindX + env_.airwaveWindX, env_.breezeWindY + env_.airwaveWindY);
        loc = myGetUniformLocation(gpu_->renderProgram, "uEmitterWindCount");
        if (loc >= 0) myUniform1i(loc, emitterWindCount_);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);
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
// 闪电光晕: 直接用emitter RGB (禁色相往返)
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

        // Pass 2a: 闈炲彂鍏?billboard
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        myBindVertexArray(gpu_->dummyVAO);
        // GPU-driven: 实例数=lastBbAlive_ (compact分类索引+VS cull)
        myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, lastBbAlive_);
        // #7917: 火焰细分网格pass — 单列×12行=72顶点 TRIANGLES, 弧线弯曲逐顶点求值
        // (单列禁中缝劈裂; 单quad对角线折角 → 多三角形平滑过渡; 风主指示)
        loc = myGetUniformLocation(gpu_->renderProgram, "uSkipMeshTypes");
        myUniform1i(loc, 3);
        myDrawArraysInstanced(GL_TRIANGLES, 0, 1 * 48 * 6, lastBbAlive_);
        myUniform1i(loc, 1);
        myBindVertexArray(0);

        // Pass 2b: 发光 billboard additive
        loc = myGetUniformLocation(gpu_->renderProgram, "uSkipMeshTypes");
        myUniform1i(loc, 2);
        myBlendFunc(GL_SRC_ALPHA, GL_ONE);
        myBindVertexArray(gpu_->dummyVAO);
        // GPU-driven: 实例数=lastBbAlive_ (compact分类索引+VS cull)
        myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, lastBbAlive_);
        myBindVertexArray(0);
    }

    glDisable(GL_BLEND);
    glUseProgram(0);
    rMark2(3);   // bb pass完成
    if (rIdx <= 3 || (s_rT2[3] - s_rT2[0]) > 50.0)
        dbgPrint("[rndr#%d] head=%.1f sorts=%.1f mesh=%.1f bb=%.1f total=%.1f (meshAlive=%d bbAlive=%d)\n",
                 rIdx, s_rT2[4] - s_rT2[0], s_rT2[1] - s_rT2[4],
                 s_rT2[2] - s_rT2[1], s_rT2[3] - s_rT2[2],
                 s_rT2[3] - s_rT2[0], lastMeshAlive_, lastBbAlive_);

}

// ============================================================================
// 测试接口: 注入单粒子+仅渲染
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
particle[0] = 0.0f;       // pos.x = 屏幕中心
particle[1] = 0.0f;       // pos.y = 屏幕中心
    particle[2] = posZ;       // pos.z
    particle[3] = size;       // size
// 体积特效注入成熟态(中段寿命), 避免出生帧死亡帧糊弄验收与观感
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
    else if (type == 5) { age01 = 0.5f; initLife = 60.0f; } // Bird(#1679): 中段寿命+长寿命(同昆虫)
    // #7934: 测试寿命比覆盖 (火焰快熄灭态注入: 暗核收敛验证)
    if (testLifeRatio_ >= 0.0f) age01 = 1.0f - testLifeRatio_;
    particle[4] = velX;
    particle[5] = velY;
    particle[6] = velZ;
    particle[7] = initLife * (1.0f - age01); // remaining life
    particle[8] = rollDeg * 3.14159265f / 180.0f;   // roll (弧度)
    particle[9] = pitchDeg * 3.14159265f / 180.0f;  // pitch (弧度)
    particle[10] = initLife;
    particle[11] = 0.0f;      // rollVel = 0
    // shapeParam: 叶瓣=aspect; 体积撞击强度; 其他=flatness
    float shapeParam = 0.0f;
    switch (type) {
case 0: { // Leaf: 根据texIdx查aspect ratio
            float la[10]={0.35f,1.08f,0.40f,1.05f,1.28f,1.05f,1.14f,0.59f,0.55f,0.65f};
int vi = texIdx; // 0-9 对应10种树叶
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
        case 4: shapeParam = 0.0f; break;  // Spark (萤火虫发光小光点已并入火星 #1679)
        case 5: shapeParam = (float)std::max(0, std::min(9, texIdx - 52)); break; // Bird: variant 0~9 (#1679)
        case 6: shapeParam = (float)std::max(0, std::min(9, texIdx - 62)); break; // Fish: variant 0~9 (#1699)
        case 7: shapeParam = 0.0f; break;  // Rain
        case 8: shapeParam = 0.2f; break;  // SnowBolt (#1699 squash语义, 变体走texIdxF-82)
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
particle[13] = (testSeed_ >= 0) ? (float)testSeed_ : (float)(rand() % 100000); // seed → auto-test固定/运行时随机
    particle[14] = shapeParam; // shapeParam (aspect/flatness)
    particle[15] = 0.0f;      // yawVel
// hue编码小数部分为饱和度 (与发射路径一致)
// hue<0: 随机模型哨兵 → GPU用贴图经典色
    float sat = 0.8f;
    fillDefaultTypeVfx(); // 统一兜底: 仅未初始化时填权威默认值 (禁无条件覆盖测试注入值)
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
particle[20] = 1.0f;       // extra.x = alpha (默认不透明)
    particle[21] = 0.0f;
    particle[22] = 0.0f;
    // extra.w: 闆ㄧ浉浣?/ 鐙珛姘磋姳=1 / 鐙珛姘存尝=2
    if (type == 14) particle[23] = 1.0f;
    else if (type == 15) particle[23] = 2.0f;
    else particle[23] = 0.0f;

    // 鍐欏叆绮掑瓙0, 鍏朵綑绮掑瓙淇濇寔life=0(姝讳骸)
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
// 先清零整个buffer (确保只有1个活跃粒子)
    if (myClearBufferSubData) {
        static const uint32_t zero = 0;
        myClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, 0,
                             (GLsizeiptr)maxParticles_ * PARTICLE_SIZE,
                             GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);
    } else {
        std::vector<uint8_t> zeroData((size_t)maxParticles_ * PARTICLE_SIZE, 0);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, zeroData.size(), zeroData.data());
    }
    // 鍐欏叆绮掑瓙0
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, PARTICLE_SIZE, particle);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

// ============================================================================
// #1778 Z6c-v2: CPU端鱼群爆发注入 — 精确复刻cs_emit type6路径
// (res/shaders/particle/cs_emit.glsl), 把emit CS JIT(~150ms)移出出鱼关键路径:
// 首帧哑帧只付defrag+render JIT, 鱼由CPU直写particleSSBO(纯SubData零JIT),
// 与GPU发射字节级等价(同水面mask rejection采样/同初速cruiseDir3视角公式/
// 同寿命钳制/同swimPhase均匀随机)。簿记仿cs_emit: 配额emitterAlive/freeList
// 弹出/freeCount/aliveCount/maxLiveSlot/liveCount — 下帧defrag全量重建自愈。
// 调用点: ParticleUI::updateAndRender内syncAllEmitterTransforms之后update(dt)
// 之前(发射器已按当前scope/RT重摆, screenW_/H_已对齐哑帧RT)。
// 返回: 实际注入总条数(各鱼群发射器min(count, 配额余量)之和)
// ============================================================================
int ParticleSystem::cpuBurstEmitFish(int count) {
    if (!gpu_ || !initialized_ || count <= 0) return 0;
    // 1) 找全部鱼群发射器 (Snow槽位=鱼群 #1699; 上限32与emitterSSBO/配额表一致)
    std::vector<int> fishEm;
    for (size_t i = 0; i < emitters_.size() && i < 32; ++i)
        if (emitters_[i].type == ParticleType::Snow) fishEm.push_back((int)i);
    if (fishEm.empty()) return 0;

    // 2) 发射器数据上GPU (dt临时=0: emitThisFrame=0零副作用; 纯SubData零JIT;
    //    apply后emitters_已就绪但emitterSSBO可能从未上传过)
    float savedDt = env_.deltaTime;
    env_.deltaTime = 0.0f;
    uploadEmitterData();
    env_.deltaTime = savedDt;

    // 3) 读回发射器14×vec4打包数据 (与GPU cs_emit完全同源输入)
    int emitCnt = (int)std::min<size_t>(emitters_.size(), 32);
    std::vector<float> ed((size_t)emitCnt * 56);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->emitterSSBO);
    bool gotEm = false;
    if (myGetBufferSubData) {
        myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, ed.size() * sizeof(float),
                           ed.data());
        gotEm = true;
    } else if (myMapBuffer && myUnmapBuffer) {
        float* p = (float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
        if (p) { memcpy(ed.data(), p, ed.size() * sizeof(float)); myUnmapBuffer(GL_SHADER_STORAGE_BUFFER); gotEm = true; }
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (!gotEm) return 0;

    // 4) 读回计数器 ([0]freeCount [1]aliveCount [2..33]emitterAlive [52]maxLiveSlot [53]liveCount)
    uint32_t cnt[56] = {};
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
    bool gotCnt = false;
    if (myGetBufferSubData) {
        myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(cnt), cnt);
        gotCnt = true;
    } else if (myMapBuffer && myUnmapBuffer) {
        uint32_t* p = (uint32_t*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
        if (p) { memcpy(cnt, p, sizeof(cnt)); myUnmapBuffer(GL_SHADER_STORAGE_BUFFER); gotCnt = true; }
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (!gotCnt) return 0;

    // 水面mask采样 (与cs_emit waterMaskAt同源: 粒子中心化px(y向上)→mask UV;
    // uvLocal(ImageArea): u=fx/W, v=fy/H; 否则旋转+中心+dW/dH映射)
    const bool wmOn = waterMaskActive_ && waterMaskRes_ >= 8 && !waterMaskCpu_.empty();
    auto maskIn = [&](float px, float py) -> bool {
        if (!wmOn) return false;
        const float bW7 = (float)(worldW_ > 0 ? worldW_ : screenW_);   // #1778R7世界域
        const float bH7 = (float)(worldH_ > 0 ? worldH_ : screenH_);
        const float fx = px + bW7 * 0.5f;
        const float fy = bH7 * 0.5f - py;
        float u, v;
        if (maskUvLocal_) {
            u = fx / std::max(bW7, 1.0f);
            v = fy / std::max(bH7, 1.0f);
        } else {
            float dx = fx - waterMaskCenterX_, dy = fy - waterMaskCenterY_;
            float lx = waterMaskCosR_ * dx + waterMaskSinR_ * dy;
            float ly = -waterMaskSinR_ * dx + waterMaskCosR_ * dy;
            u = lx / std::max(waterMaskDispW_, 1.0f) + 0.5f;
            v = ly / std::max(waterMaskDispH_, 1.0f) + 0.5f;
        }
        if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return false;
        int mx = std::min((int)(u * waterMaskRes_), waterMaskRes_ - 1);
        int my = std::min((int)(v * waterMaskRes_), waterMaskRes_ - 1);
        return waterMaskCpu_[(size_t)my * waterMaskRes_ + mx] > 127;
    };

    // xorshift32 RNG (与cs_emit xs()/rnd()同族, 结果分布等价即可)
    uint32_t rngS = (uint32_t)(env_.time * 1000.0f) ^ 0x9E3779B9u + 1u;
    auto xs = [&]() -> uint32_t {
        rngS ^= rngS << 13; rngS ^= rngS >> 17; rngS ^= rngS << 5;
        return rngS;
    };
    auto rnd = [&]() -> float { return (float)xs() / 4294967296.0f; };
    if (!rngS) rngS = 1u;

    // 5) 逐发射器注入: 配额检查(emitterAlive[2+em]<emMax) + freeList弹栈取死槽
    //    (弹栈序与GPU一致: freeIndices[freeCount-1]向下; 候选须<512=窗口最小值
    //    且粒子life<=0 — 陈旧活槽跳过, 下帧defrag全量重建自愈)
    const uint32_t spanE = 512u; // csRange恒≥512 (update L1472-1473)
    int totalInjected = 0;
    uint32_t maxSlotUsed = cnt[52];
    std::vector<float> part(24);
    std::vector<float> snap;               // 粒子快照[0,spanE)×24f (一次读回)
    bool snapValid = false;
    std::vector<uint32_t> outSlots;        // 待写槽(全局累积, 尾部连续段合并写)
    std::vector<float> outParts;           // 待写粒子数据(与outSlots同序)
    for (int em : fishEm) {
        const float* P = ed.data() + (size_t)em * 56; // 14×vec4
        const float* posShape  = P + 0;   // xyz=center, w=shape
        const float* sizeDir   = P + 4;   // xyz=size, w=alpha
        const float* velParams = P + 8;   // x=effMaxP
        const float* typeParams= P + 12;  // x=type, y=texIdx, z=hue, w=lightness
        const float* lifeParams= P + 16;  // x=lifeBase y=lifeVar z=sizeBase w=sizeVar
        const float* emitParams= P + 20;  // x=emitThisFrame y=speedBase z=speedVar w=vfxF
        const float* extraParams=P + 24;  // x=emitPositionMode y=windFactor z=锁变体 w=typeBase
        const float* dirCone   = P + 28;  // xyz=dir, w=coneAngleRad
        const float* viewParams= P + 52;  // x=viewAngle y=waterFish z=posY w=closeupStatic

        const int emMax = (int)(velParams[0] + 0.5f);
        uint32_t emAlive = cnt[2 + em];
        int quotaLeft = (emMax > 0) ? (emMax - (int)emAlive) : count;
        if (quotaLeft <= 0) continue;
        int want = std::min(count, quotaLeft);

        // ---- 批量取槽: freeList顶一批256条一次读回 + 粒子快照[0,spanE)一次
        //      读回(48KB) — 逐槽4B读回实测12.7ms(64次驱动往返), 批量~0.2ms;
        //      快照标记防同槽复用(freeList陈旧重复条目), 收满want即止 ----
        int got = 0;
        uint32_t fc = cnt[0]; // 本发射器弹栈的局部游标(读侧)
        if (!snapValid) {
            snap.assign((size_t)spanE * 24, 0.0f);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
            myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                               snap.size() * sizeof(float), snap.data());
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            snapValid = true;
        }
        while (got < want && fc > 0 && fc <= (uint32_t)maxParticles_) {
            // 弹栈一批freeList条目 (栈顶向下, 与GPU弹序一致)
            int batch = (int)std::min<uint32_t>(fc, 256);
            if (batch < 1) break;
            uint32_t fl[256];
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->freeListSSBO);
            myGetBufferSubData(GL_SHADER_STORAGE_BUFFER,
                               (GLintptr)((fc - (uint32_t)batch) * sizeof(uint32_t)),
                               (GLsizeiptr)(batch * sizeof(uint32_t)), fl);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            fc -= (uint32_t)batch;
            for (int bi = batch - 1; bi >= 0 && got < want; bi--) {
                uint32_t cand = fl[bi];
                if (cand >= spanE || cand >= (uint32_t)maxParticles_) continue;
                if (snap[(size_t)cand * 24 + 7] > 0.0f) continue; // 活槽/已用
                // ---- 出生 (cs_emit L114-120通用shape + L499-570鱼群mode块) ----
            float pos[3] = { posShape[0], posShape[1], posShape[2] };
            const int sh = (int)(posShape[3] + 0.5f);
            if (sh == 1) {
                pos[0] += (rnd() - 0.5f) * sizeDir[0];
                pos[1] += (rnd() - 0.5f) * sizeDir[1];
                pos[2] += (rnd() - 0.5f) * sizeDir[2];
            } else if (sh == 2) {
                float t = rnd() * 6.2832f, ph = acosf(2.0f * rnd() - 1.0f),
                      r = powf(rnd(), 1.0f / 3.0f);
                pos[0] += r * sinf(ph) * cosf(t) * sizeDir[0];
                pos[1] += r * sinf(ph) * sinf(t) * sizeDir[1];
                pos[2] += r * cosf(ph) * sizeDir[2];
            } else if (sh == 3) {
                float a = rnd() * 6.2832f, r = sqrtf(rnd());
                pos[0] += cosf(a) * r * sizeDir[0];
                pos[2] += sinf(a) * r * sizeDir[2];
            } else if (sh == 5) {
                float a = rnd() * dirCone[3], az = rnd() * 6.2832f,
                      r = tanf(a) * sizeDir[1];
                pos[0] += cosf(az) * r; pos[2] += sinf(az) * r;
            } else if (sh == 6) {
                float a = rnd() * 6.2832f, r = sqrtf(rnd());
                pos[0] += cosf(a) * r * sizeDir[0];
                pos[1] += sinf(a) * r * sizeDir[1];
            }
            // ---- 初速 (cs_emit L121-187鱼群路径, mode3=逆风侧cruiseDir3同源) ----
            float dir[3] = { dirCone[0], dirCone[1], dirCone[2] };
            const float cr = dirCone[3];
            if (cr > 0.0f) {
                float t = rnd() * cr, ph = rnd() * 6.2832f;
                float jx = sinf(t) * cosf(ph) * 0.5f, jy = sinf(t) * sinf(ph) * 0.5f,
                      jz = cosf(t) * 0.5f;
                float dn = sqrtf((dir[0] + jx) * (dir[0] + jx) +
                                 (dir[1] + jy) * (dir[1] + jy) +
                                 (dir[2] + jz) * (dir[2] + jz));
                if (dn > 1e-6f) { dir[0] = (dir[0] + jx) / dn; dir[1] = (dir[1] + jy) / dn; dir[2] = (dir[2] + jz) / dn; }
            }
            float sp = emitParams[1] + (rnd() - 0.5f) * 2.0f * emitParams[2];
            const float flyMulF = std::min(std::max(emitParams[3], 0.0f), 3.0f);
            sp = std::max(sp, 1.0f) * flyMulF;
            const int emitModeF = (int)(extraParams[0] + 0.5f);
            if (emitModeF == 3) {
                float d2x = dirCone[0], d2y = dirCone[1];
                float d2len = sqrtf(d2x * d2x + d2y * d2y);
                if (d2len * d2len > 0.01f) {
                    d2x /= d2len; d2y /= d2len;
                    float tCpF = std::min(std::max(viewParams[0], 0.0f), 1.0f);
                    if (viewParams[1] > 0.5f && fabsf(viewParams[0] - 0.5f) < 0.001f)
                        tCpF = 0.16f;
                    if (viewParams[3] > 0.5f) tCpF = 0.5f;
                    float cpAF = (tCpF < 0.5f)
                        ? (1.5708f + (0.0f - 1.5708f) * (tCpF * 2.0f))
                        : (0.0f + (-1.5708f - 0.0f) * ((tCpF - 0.5f) * 2.0f));
                    float vy3F = d2y * cosf(cpAF);
                    // #1778R6b: vy保底0.35→0.70 与cs_emit/cs_physics同步(俯视全速穿越)
                    vy3F = (fabsf(d2y) > 0.01f)
                        ? ((d2y > 0 ? 1.0f : -1.0f) *
                           std::max(fabsf(vy3F), 0.70f * fabsf(d2y)))
                        : 0.0f;
                    float dx3 = d2x, dy3 = vy3F,
                          dz3 = -d2y * sinf(cpAF) + (rnd() - 0.5f) * 0.35f;
                    float dn = sqrtf(dx3 * dx3 + dy3 * dy3 + dz3 * dz3);
                    if (dn > 1e-6f) { dir[0] = dx3 / dn; dir[1] = dy3 / dn; dir[2] = dz3 / dn; }
                } else {
                    float dirXF = (fabsf(dirCone[0]) > 0.01f)
                        ? ((dirCone[0] > 0) ? 1.0f : -1.0f) : 1.0f;
                    float dx3 = dirXF, dy3 = (rnd() - 0.5f) * 0.18f,
                          dz3 = (rnd() - 0.5f) * 0.35f;
                    float dn = sqrtf(dx3 * dx3 + dy3 * dy3 + dz3 * dz3);
                    dir[0] = dx3 / dn; dir[1] = dy3 / dn; dir[2] = dz3 / dn;
                }
                sp = std::max(sp, 40.0f);
            } else if (sp > 0.5f) {
                float hAngF = rnd() * 6.28318f;
                float dx3 = cosf(hAngF), dy3 = (rnd() - 0.5f) * 0.3f,
                      dz3 = (rnd() - 0.5f) * 0.7f;
                float dn = sqrtf(dx3 * dx3 + dy3 * dy3 + dz3 * dz3);
                dir[0] = dx3 / dn; dir[1] = dy3 / dn; dir[2] = dz3 / dn;
            } else if (dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2] < 0.01f) {
                dir[0] = 1.0f; dir[1] = 0.0f; dir[2] = 0.0f;
            }
            // ---- 出生水域限制 (cs_emit L499-570: mode3图内水域rejection/
            //      mode2盒内重投/mode4圆盘重投; mask未激活=保持盒采样同GPU) ----
            const int emModeS = (int)(extraParams[0] + 0.5f);
            if (wmOn) {
                if (emModeS == 3) {
                    // #1778R6c(风主"没严格遵照风向/满屏乱线"根治): 采样域=水面
                    // 线框矩形(图片显示区) — 旧全屏均匀采样在图片占屏比例小时
                    // (4K屏1000x667图≈8%)8试全败率≈77% → fallback图中心±随机
                    // =大量鱼出生在岸上/图外乱穿(GPU cs_emit同步修); burst是
                    // 初始鱼群唯一来源(无限寿命无重生), 必须与GPU同源。
                    float sW6 = (float)std::max(worldW_ > 0 ? worldW_ : screenW_, 1);
                    float sH6 = (float)std::max(worldH_ > 0 ? worldH_ : screenH_, 1);
                    float wW6 = sW6, wH6 = sH6, cx6 = 0.0f, cy6 = 0.0f;
                    if (!maskUvLocal_) {
                        wW6 = std::max(waterMaskDispW_, 1.0f);
                        wH6 = std::max(waterMaskDispH_, 1.0f);
                        cx6 = waterMaskCenterX_ - sW6 * 0.5f;
                        cy6 = sH6 * 0.5f - waterMaskCenterY_;
                    }
                    const float rz3 = std::max(fabsf(sizeDir[2]) * 0.20f, 88.0f);
                    bool bornW = false;
                    for (int tR = 0; tR < 8; tR++) {
                        float pTx = cx6 + (rnd() - 0.5f) * wW6,
                              pTy = cy6 + (rnd() - 0.5f) * wH6;
                        if (maskIn(pTx, pTy)) {
                            pos[0] = pTx; pos[1] = pTy;
                            pos[2] = (rnd() * 2.0f - 1.0f) * rz3;
                            bornW = true;
                            break;
                        }
                    }
                    if (!bornW) {
                        pos[0] = cx6 + (rnd() - 0.5f) * wW6 * 0.6f;
                        pos[1] = cy6 + (rnd() - 0.5f) * wH6 * 0.6f;
                        pos[2] = (rnd() * 2.0f - 1.0f) * rz3;
                    }
                } else if (emModeS == 2) {
                    for (int tR = 0; tR < 6; tR++) {
                        if (maskIn(pos[0], pos[1])) break;
                        pos[0] = posShape[0] + (rnd() - 0.5f) * sizeDir[0];
                        pos[1] = posShape[1] + (rnd() - 0.5f) * sizeDir[1];
                        pos[2] = posShape[2] + (rnd() - 0.5f) * sizeDir[2];
                    }
                } else if (emModeS == 4 && maskIn(posShape[0], posShape[1])) {
                    // #1778R5: 半径语义统一 — sizeDir=半径全量(与UI圈一致, 原×0.5)
                    const float rxS = sizeDir[0], ryS = sizeDir[1];
                    const float rzS = std::max(fabsf(sizeDir[2]) * 0.20f, 88.0f);
                    for (int tR = 0; tR < 6; tR++) {
                        if (maskIn(pos[0], pos[1])) break;
                        float a4 = rnd() * 6.2831853f, r4 = sqrtf(rnd());
                        pos[0] = posShape[0] + cosf(a4) * r4 * rxS;
                        pos[1] = posShape[1] + sinf(a4) * r4 * ryS;
                        pos[2] = (rnd() * 2.0f - 1.0f) * rzS;
                    }
                }
            }
            // ---- 寿命/尺寸/变体 (cs_emit L191-198, L334-347, L499) ----
            float life = std::max(lifeParams[0], 0.1f); // fish=lifeExact禁随机
            // #1778R7(风主#8358): 与GPU cs_emit同步 [0.3,30]精确遵守设置
            // (旧[25,60]=寿命参数形同虚设观感无限); 顶格30=无限(#1752钦定)
            life = std::min(std::max(life, 0.3f), 30.0f);
            if (life >= 29.9f) life = 100000.0f; // 滑条顶格=无限寿命(#1752)
            const float initLife = life;
            float psize = lifeParams[2] + (rnd() - 0.5f) * 2.0f * lifeParams[3];
            psize = std::min(std::max(psize, 10.0f), 800.0f);
            float texIdx = (extraParams[2] > 0.5f)
                ? typeParams[1]
                : typeParams[1] + floorf(rnd() * 10.0f);
            const int variant = std::min(std::max(
                (int)(texIdx - extraParams[3] + 0.5f), 0), 9);
            // ---- 组装24 floats (Particle布局同injectSingleParticle;
            //      yaw=0由CS状态机首帧贴合速度方向, roll/pitch=0禁随机翻转) ----
            part[0] = pos[0]; part[1] = pos[1]; part[2] = pos[2];
            part[3] = psize;
            part[4] = dir[0] * sp; part[5] = dir[1] * sp; part[6] = dir[2] * sp;
            part[7] = life;
            part[8] = 0.0f;  part[9] = 0.0f;
            part[10] = initLife; part[11] = 0.0f;
            part[12] = 0.0f; part[13] = rnd() * 1000.0f;
            part[14] = (float)variant; part[15] = 0.0f; // iyv=0 (cs_emit L569)
            part[16] = (float)(int)ParticleType::Snow;
            part[17] = texIdx;
            part[18] = typeParams[2]; part[19] = typeParams[3];
            part[20] = sizeDir[3];    // alpha
            part[21] = (float)em;     // 发射器索引
            // #1778(风主#8346问题1/2): extra.z=出生墙钟时间戳(+0.6偏移编码,
            // 与cs_emit鱼路径同构; VS growW消费(uTime+0.6-stamp)≡真实年龄,
            // 1px→全尺寸0.9s; +0.6保配额语义: 全代码extra.z仅布尔">0.5=已计额",
            // burst时env_.time≈0.02s直接存会<0.5导致死亡不归还配额泄漏)
            part[22] = env_.time + 0.6f;
            part[23] = 6.2831853f * rnd(); // swimPhase均匀随机
            // 收集待写(按槽合并连续段批量SubData) + 快照标记防同槽复用
            outSlots.push_back(cand);
            outParts.insert(outParts.end(), part.begin(), part.end());
            memcpy(&snap[(size_t)cand * 24], part.data(), 24 * sizeof(float));
            if (cand > maxSlotUsed) maxSlotUsed = cand;
            cnt[2 + em]++;
            got++;
            }
        }
        cnt[0] -= (uint32_t)got;
        cnt[1] += (uint32_t)got;
        cnt[53] += (uint32_t)got;
        totalInjected += got;
    }
    if (totalInjected > 0) {
        cnt[52] = maxSlotUsed;
        // 连续段合并写回particleSSBO (新鲜freeList槽0..N-1 → 单次SubData)
        std::vector<uint32_t> order(outSlots.size());
        for (size_t i = 0; i < order.size(); i++) order[i] = (uint32_t)i;
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            return outSlots[a] < outSlots[b];
        });
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
        size_t i = 0;
        while (i < order.size()) {
            size_t j = i;
            uint32_t s0 = outSlots[order[i]], s1 = s0;
            while (j + 1 < order.size() && outSlots[order[j + 1]] == s1 + 1) {
                j++; s1++;
            }
            glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                            (GLintptr)((size_t)s0 * 24 * sizeof(float)),
                            (GLsizeiptr)((size_t)(s1 - s0 + 1) * 24 * sizeof(float)),
                            &outParts[(size_t)order[i] * 24]);
            i = j + 1;
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(cnt), cnt);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        fwMaxLiveSlot_ = std::max(fwMaxLiveSlot_, maxSlotUsed);
        stats_.activeParticles += totalInjected;
    }
    return totalInjected;
}

void ParticleSystem::renderOnly(uint32_t textureAtlas) {
    if (!gpu_ || !initialized_) return;

// 单粒子注入路径: 1个实例, 避免按满池实例化拖垮GPU
    // 单粒子注入路径: 1个实例 (索引0=注入槽), 用drawIndices直接模式等效
    renderInstanceCount_ = 1;

    // 单粒子注入路径: 1个实例 (注入槽0), 普通 instanced draw
    // (indirect draw 在本机 NVIDIA 驱动静默失效, 见 render() compact 块注释)
    renderInstanceCount_ = 1;
    lastMeshAlive_ = 1; lastBbAlive_ = 1; lastHailAlive_ = (lastInjectType_ == 8) ? 1 : 0;
    {
        // 注入槽0 → 双索引列表头 (mesh+bb都写, VS按uCurrentType/type自身cull)
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->meshIndexSSBO);
        uint32_t di = 0;
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(di), &di);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->bbIndexSSBO);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(di), &di);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    // #1699R5: 子粒子(fwAllocChild: 陨石拖尾火星/落地爆炸溅射 type4, 烟花拖尾 t13)
    // 渲染支持 — 旧版只画注入槽0(bbIdx=[0], instance=1): 子粒子spawn成功但永不在
    // 绘制列表 → 单粒子验证图中陨石拖尾/爆炸不可见(主路径render()由cs_compact
    // 分类无此问题)。CPU扫描物理窗口[0,scanN)内alive的type4/13子粒子追加到
    // bbIdx尾并扩实例数(vs_particle L91 cull表保证注入槽t8在bb pass被cull无
    // 重影; type4/13走Pass 2b additive发光)。renderOnly为单粒子特写/auto-test
    // 专用路径(每帧map一次可接受); 扫描窗口=csRangeFloor_(物理CS窗口, 活粒子
    // 索引恒<该值, 与fwAllocChild分配范围一致)。
    int bbExtra = 0;
    {
        int scanN = csRangeFloor_ > 0 ? csRangeFloor_ : 512;
        if (scanN > maxParticles_) scanN = maxParticles_;
        if (scanN > 4096) scanN = 4096;   // 单粒子测试安全上限
        if (scanN > 1 && myMapBuffer && myUnmapBuffer) {
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
            const float* ptr = (const float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
            if (ptr) {
                uint32_t extra[256];
                int nExtra = 0;
                for (int i = 1; i < scanN && nExtra < 256; i++) {
                    const float* p = ptr + i * 24;   // Particle=24 floats
                    if (p[7] > 0.0f) {               // velLife.w = life
                        float ptype = p[16];         // typeColor.x
                        if (ptype == 4.0f || ptype == 13.0f)
                            extra[nExtra++] = (uint32_t)i;
                    }
                }
                if (nExtra > 0) {
                    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->bbIndexSSBO);
                    glBufferSubData(GL_SHADER_STORAGE_BUFFER, sizeof(uint32_t),
                                    (GLsizeiptr)nExtra * sizeof(uint32_t), extra);
                    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
                    bbExtra = nExtra;
                }
                // #1699R5 诊断: 限流打印子粒子扫描结果 (每会话前12次, unmap前取值)
                static int s_dbgCnt = 0;
                if (s_dbgCnt < 12) {
                    float dbgLife = (nExtra > 0) ? ptr[extra[0] * 24 + 7] : -1.0f;
                    float dbgType = (nExtra > 0) ? ptr[extra[0] * 24 + 16] : -1.0f;
                    uint32_t dbgIdx = (nExtra > 0) ? extra[0] : 0;
                    dbgPrint("[renderOnly] scanN=%d bbExtra=%d firstIdx=%u life=%.2f type=%.0f\n",
                             scanN, nExtra, dbgIdx, dbgLife, dbgType);
                    s_dbgCnt++;
                }
                myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
            } else {
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            }
        }
    }
    const int bbInstances = 1 + bbExtra;
    // VS读取分类索引: mesh pass=6, billboard pass=8
    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->meshIndexSSBO);
    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, gpu_->bbIndexSSBO);

    // 无发射器时仍给特效默认值, 避免 uTypeVfx/uTypeLight 全0
    fillDefaultTypeVfx();
    for (int i = 0; i < (int)ParticleType::Count; i++) {
        // per-type 光照默认值 (无emitter时用全局值, 确保renderOnly不黑)
        // R9n76: typeLightTestSet_[i]=test已注入(全黑用例lr/lp/ls=0)跳过兜底
        if (typeLight_[i][2] < 0.01f && !typeLightTestSet_[i]) {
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
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 11, meshVarOffSSBO_); // R10f: 非均匀变体偏移表
        loc = myGetUniformLocation(meshProgram_, "uScreenSize");
        myUniform2f(loc, (float)screenW_, (float)screenH_);
        loc = myGetUniformLocation(meshProgram_, "uTestOrtho");
        if (loc >= 0) myUniform1f(loc, testOrtho_);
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
        // #1667: 昆虫per-emitter参数 (vfx/光照/各向异性/法线) — VS按粒子发射器索引读取
        loc = myGetUniformLocation(meshProgram_, "uEmitterWindCount");
        if (loc >= 0) myUniform1i(loc, emitterWindCount_);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);
        // #1686b: per-type 风感度回退表 (同 render() 主路径)
        {
            float wfTable[17];
            for (int i = 0; i < 17; i++) {
                TypeParams tp = getDefaultParams((ParticleType)i);
                wfTable[i] = tp.windFactor;
            }
            for (const auto& em : emitters_) {
                int ti = (int)em.type;
                if (ti < 0 || ti >= 17) continue;
                if (em.windFactorOverride >= 0.0f)
                    wfTable[ti] = em.windFactorOverride;
            }
            loc = myGetUniformLocation(meshProgram_, "uTypeWindFactor[0]");
            if (loc >= 0) myUniform1fv(loc, 17, wfTable);
        }
        // per-type 光照/各向异性/法线数组
        loc = myGetUniformLocation(meshProgram_, "uTypeLight[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeLight_[0][0]);
        loc = myGetUniformLocation(meshProgram_, "uTypeAniso[0]");
        if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeAniso_[0][0]);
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
        // Perlin法线贴图纹理 (TEXTURE4)
        glActiveTexture(GL_TEXTURE0 + 4);
        // v37: 各向异性参数 (从第一个emitter读取)
        {
          float fR=0, fG=0, fB=0, fS=0; bool nme=true; float nS=0.3f;
          if (!emitters_.empty()) { const auto& e0=emitters_[0]; fR=e0.anisoR; fG=e0.anisoG; fB=e0.anisoB; fS=e0.anisoStrength; nme=e0.normalMapEnabled; nS=e0.normalStrength; }
          loc = myGetUniformLocation(meshProgram_, "uAniso");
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
                // #1699: 雪雹陨(8)/鱼群(6)十变体合并mesh — 每实例顶点数=总数/10
                // R10f: 非均匀变体表模式下=max变体展开顶点数
                if (curType == (int)ParticleType::Insect || curType == (int)ParticleType::Bird ||
                    curType == (int)ParticleType::Hail || curType == (int)ParticleType::Snow)
                    dc = (meshVarMaxVerts_[curType] > 0) ? meshVarMaxVerts_[curType] : meshCounts_[curType] / 10;
                maxDraw = dc;
            } else {
                for (int t = 0; t < (int)ParticleType::Count; t++) {
                    if (meshCounts_[t] <= 0) continue;
                    int dc = meshCounts_[t];
                    if (t == (int)ParticleType::Insect || t == (int)ParticleType::Bird ||
                        t == (int)ParticleType::Hail || t == (int)ParticleType::Snow)
                        dc = (meshVarMaxVerts_[t] > 0) ? meshVarMaxVerts_[t] : meshCounts_[t] / 10;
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
    // Z6c-v2: renderProgram懒加载(renderOnly为测试路径)
    if (!gpu_->renderProgram)
        gpu_->renderProgram = glShaderCache::buildProgramVSFS(
            "particle_render", kVS_Particle(), kFS_Particle());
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
    // per-type 光照/各向异性/法线数组
    loc = myGetUniformLocation(gpu_->renderProgram, "uTypeLight[0]");
    if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeLight_[0][0]);
    loc = myGetUniformLocation(gpu_->renderProgram, "uTypeAniso[0]");
    if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeAniso_[0][0]);
    loc = myGetUniformLocation(gpu_->renderProgram, "uTypeNormalWind[0]");
    if (loc >= 0) myUniform4fv(loc, (int)ParticleType::Count, &typeNormalWind_[0][0]);
    loc = myGetUniformLocation(gpu_->renderProgram, "uEnvWind");
    // #1686: 面板风已per-emitter; uEnvWind仅传外部风(env_.windBase恒0) — 与render()一致
    if (loc >= 0) myUniform2f(loc, env_.breezeWindX + env_.airwaveWindX, env_.breezeWindY + env_.airwaveWindY); // #1666: 与 render() 一致(含声浪)
    // #1655 per-emitter 风: VS火焰歪斜按粒子所属emitter取面板风; 外部风(微风+声浪)全局叠加
    loc = myGetUniformLocation(gpu_->renderProgram, "uEnvWindExt");
    if (loc >= 0) myUniform2f(loc, env_.breezeWindX + env_.airwaveWindX, env_.breezeWindY + env_.airwaveWindY);
    loc = myGetUniformLocation(gpu_->renderProgram, "uEmitterWindCount");
    if (loc >= 0) myUniform1i(loc, emitterWindCount_);
    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);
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
    // Perlin法线贴图纹理 (TEXTURE4)
    // Pass 2a: 闈炲彂鍏夌被鍨?(normal alpha blend)
    loc = myGetUniformLocation(gpu_->renderProgram, "uSkipMeshTypes");
    myUniform1i(loc, 1);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    myBindVertexArray(gpu_->dummyVAO);
    // #1699R5: 实例数=bbInstances(注入槽+alive子粒子), 子粒子(fwAllocChild)进列表
    if (myDrawArraysInstanced) myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, bbInstances);
    else myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, bbInstances);
    // #7917: 火焰细分网格pass — 72顶点TRIANGLES平滑弧线弯曲 (单列禁中缝; 禁quad折角)
    myUniform1i(loc, 3);
    if (myDrawArraysInstanced) myDrawArraysInstanced(GL_TRIANGLES, 0, 1 * 48 * 6, bbInstances);
    else myDrawArraysInstanced(GL_TRIANGLES, 0, 1 * 48 * 6, bbInstances);
    myUniform1i(loc, 1);
    myBindVertexArray(0);


    // Pass 2b: 发光类型 (additive blend)
    loc = myGetUniformLocation(gpu_->renderProgram, "uSkipMeshTypes");
    myUniform1i(loc, 2);
    myBlendFunc(GL_SRC_ALPHA, GL_ONE);
    myBindVertexArray(gpu_->dummyVAO);
    if (myDrawArraysInstanced) myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, bbInstances);
    else myDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, bbInstances);
    myBindVertexArray(0);

    glDisable(GL_BLEND);
    if (myDepthMask) myDepthMask(GL_TRUE);
    glUseProgram(0);
}

uint32_t ParticleSystem::getParticleSSBO() const {
    if (!gpu_) return 0;
    return gpu_->particleSSBO;
}

// #1699R5 诊断: 全池alive粒子按type统计 + 第一颗type4(火星)详情
void ParticleSystem::debugScanTypeCounts(int counts[17], float firstType4[8], float firstType8[8]) const {
    for (int i = 0; i < 17; i++) counts[i] = 0;
    for (int i = 0; i < 8; i++) firstType4[i] = -1.0f;
    if (firstType8) for (int i = 0; i < 8; i++) firstType8[i] = -1.0f;
    if (!gpu_ || !initialized_ || !myMapBuffer || !myUnmapBuffer) return;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    float* ptr = (float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
    if (!ptr) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        return;
    }
    bool got4 = false, got8 = false;
    for (int i = 0; i < maxParticles_; i++) {
        const float* p = ptr + i * 24;
        if (p[7] <= 0.0f) continue;              // velLife.w = life
        int t = (int)p[16];                      // typeColor.x
        if (t < 0 || t >= 17) continue;
        counts[t]++;
        if (t == 4 && !got4) {
            got4 = true;
            firstType4[0] = (float)i;            // idx
            firstType4[1] = p[0];                // x
            firstType4[2] = p[1];                // y
            firstType4[3] = p[3];                // size
            firstType4[4] = p[7];                // life
            firstType4[5] = p[17];               // texIdx (typeColor.y)
            firstType4[6] = p[4];                // vx
            firstType4[7] = p[5];                // vy
        }
        // #1699R8: 0x400弹道调试 — 首颗type8陨石 pos/life/hv/vy
        if (t == 8 && !got8 && firstType8) {
            got8 = true;
            firstType8[0] = (float)i;            // idx
            firstType8[1] = p[0];                // x
            firstType8[2] = p[1];                // y
            firstType8[3] = p[3];                // size
            firstType8[4] = p[7];                // life
            firstType8[5] = p[17] - 82.0f;       // hv (typeColor.y-82)
            firstType8[6] = p[4];                // vx
            firstType8[7] = p[5];                // vy
        }
    }
    myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

// #1766 探针: 爆星桶seedT分解 + counters回读 + 壳弹槽位采样
void ParticleSystem::debugScanFireworkPhases(int out[6], float& outMaxBomb, int outSeedStar[10],
                                             uint32_t outCnt[4], int outShellInfo[16],
                                             float outGhost[24], int* outGhostSlot,
                                             int outShellSeed[8], float outBadShell[24],
                                             int* outBadShellSlot, int outHealth[8]) const {
    for (int i = 0; i < 6; i++) out[i] = 0;
    for (int i = 0; i < 10; i++) outSeedStar[i] = 0;
    for (int i = 0; i < 4; i++) outCnt[i] = 0;
    if (outHealth) for (int i = 0; i < 8; i++) outHealth[i] = 0;
    int hAliveAll = 0, hAliveNon13 = 0, hMaxLive = -1, hMaxLive13 = -1, hPend = 0, hMaxPend = -1;
    if (outShellSeed) for (int i = 0; i < 8; i++) outShellSeed[i] = 0;
    int nShellInfo = 0;
    bool gotGhost = false, gotBad = false;
    if (outShellInfo)
        for (int i = 0; i < 16; i++) outShellInfo[i] = -1;
    if (outGhost)
        for (int i = 0; i < 24; i++) outGhost[i] = -1e9f;
    if (outBadShell)
        for (int i = 0; i < 24; i++) outBadShell[i] = -1e9f;
    if (outGhostSlot) *outGhostSlot = -1;
    if (outBadShellSlot) *outBadShellSlot = -1;
    if (!gpu_ || !initialized_ || !myMapBuffer || !myUnmapBuffer) return;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    float* ptr = (float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
    if (!ptr) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        return;
    }
    for (int i = 0; i < maxParticles_; i++) {
        const float* p = ptr + i * 24;
        // #1766-R9 池健康: 全槽分类 (活all/活非13/最大活索引/待回收orphan)
        if (p[7] > 0.0f) {
            hAliveAll++;
            if (i > hMaxLive) hMaxLive = i;
            if ((int)p[16] != 13) { hAliveNon13++; continue; }
            if (i > hMaxLive13) hMaxLive13 = i;
        } else {
            if (p[10] > 0.0f) { hPend++; if (i > hMaxPend) hMaxPend = i; } // rotation.z>0 orphan待回收
            continue;
        }
        float phase = p[23];
        float bomb = p[14];
        int seedT = (int)(p[15] + 0.5f);   // angVel.w
        out[5]++;
        if (phase >= 2.9f) out[4]++;
        else if (phase > 2.4f) out[3]++;
        else if (phase > 1.5f) out[2]++;
        else if (phase >= 0.5f) {
            out[1]++;
            if (seedT >= 0 && seedT < 10) outSeedStar[seedT]++;
        } else {
            out[0]++;
            // 前4个壳弹: (slot, pitch=已喷计数p[9], life*100, initLife*100)
            if (outShellInfo && nShellInfo < 4) {
                int k = nShellInfo * 4;
                outShellInfo[k] = i;
                outShellInfo[k + 1] = (int)(p[9] + 0.5f);
                outShellInfo[k + 2] = (int)(p[7] * 100.0f);
                outShellInfo[k + 3] = (int)(p[10] * 100.0f);
                nShellInfo++;
            }
            // 幽灵槽位: phase<0.5 且 initLife<0.01 (真壳initLife=20) — 记录完整24 floats
            // #1766-R5: 槽号走 outGhostSlot, 不再覆盖 outGhost[0](pos.x) — 探针字段对齐
            if (outGhost && !gotGhost && p[10] < 0.01f) {
                gotGhost = true;
                for (int k = 0; k < 24; k++) outGhost[k] = p[k];
                if (outGhostSlot) *outGhostSlot = i;
            }
            // #1766-R6: 真喷子壳(phase<0.5 且 initLife>1e-4 → cs_physics 2659门通过
            // 会执行升空/爆星逻辑) — 按 seedT 直方图 + 首个完整dump(出生指纹鉴定)
            if (p[10] > 1e-4f) {
                if (outShellSeed) {
                    int st = (int)(p[15] + 0.5f);
                    if (st < 0) st = 0;
                    if (st > 7) st = 7;
                    outShellSeed[st]++;
                }
                if (outBadShell && !gotBad) {
                    gotBad = true;
                    for (int k = 0; k < 24; k++) outBadShell[k] = p[k];
                    if (outBadShellSlot) *outBadShellSlot = i;
                }
            }
        }
        if (phase < 1.5f && bomb > outMaxBomb) outMaxBomb = bomb;
    }
    myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (outHealth) {
        outHealth[0] = hAliveAll; outHealth[1] = hAliveNon13;
        outHealth[2] = hMaxLive;  outHealth[3] = hPend;
        outHealth[4] = hMaxPend;  outHealth[5] = hMaxLive13;
        outHealth[6] = maxParticles_ - hAliveAll - hPend; // 可回收死槽(defrag应全入栈)
        outHealth[7] = std::max(hMaxLive, hMaxPend);      // 窗口必须≥此值+余量
    }
    // counters: freeCount(0) aliveCount(1) emitterAlive[0](2) fwRing(38)
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
    uint32_t* cp = (uint32_t*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
    if (cp) {
        outCnt[0] = cp[0]; outCnt[1] = cp[1]; outCnt[2] = cp[2];
        outCnt[3] = cp[38];
        myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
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

// #1699R3: auto-test鱼群编队验收 — 回读全部活粒子位置(xyz三元组平铺)
int ParticleSystem::readAliveParticlePositions(std::vector<float>& out, int maxN) const {
    out.clear();
    if (!gpu_ || !initialized_) return 0;
    int cnt = maxParticles_;
    int bytes = cnt * 24 * (int)sizeof(float);
    std::vector<float> buf((size_t)cnt * 24, 0.0f);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    bool ok = false;
    if (myGetBufferSubData) {
        myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, bytes, buf.data());
        ok = true;
    } else if (myMapBuffer) {
        float* ptr = (float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
        if (ptr) {
            memcpy(buf.data(), ptr, bytes);
            if (myUnmapBuffer) myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
            ok = true;
        }
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (!ok) return 0;
    for (int i = 0; i < cnt && (int)out.size() / 3 < maxN; i++) {
        if (buf[(size_t)i * 24 + 7] > 0.0f) {
            out.push_back(buf[(size_t)i * 24 + 0]);
            out.push_back(buf[(size_t)i * 24 + 1]);
            out.push_back(buf[(size_t)i * 24 + 2]);
        }
    }
    return (int)out.size() / 3;
}

// #1699R12 A2游动行为验收: pos+vel+yaw 快照 (槽索引顺序, 同窗内无死亡=配对稳定)
int ParticleSystem::readAliveParticleStates(std::vector<float>& out, int maxN) const {
    out.clear();
    if (!gpu_ || !initialized_) return 0;
    int cnt = maxParticles_;
    int bytes = cnt * 24 * (int)sizeof(float);
    std::vector<float> buf((size_t)cnt * 24, 0.0f);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    bool ok = false;
    if (myGetBufferSubData) {
        myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, bytes, buf.data());
        ok = true;
    } else if (myMapBuffer) {
        float* ptr = (float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
        if (ptr) {
            memcpy(buf.data(), ptr, bytes);
            if (myUnmapBuffer) myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
            ok = true;
        }
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (!ok) return 0;
    for (int i = 0; i < cnt && (int)out.size() / 7 < maxN; i++) {
        if (buf[(size_t)i * 24 + 7] > 0.0f) {
            out.push_back(buf[(size_t)i * 24 + 0]);   // px
            out.push_back(buf[(size_t)i * 24 + 1]);   // py
            out.push_back(buf[(size_t)i * 24 + 2]);   // pz
            out.push_back(buf[(size_t)i * 24 + 4]);   // vx
            out.push_back(buf[(size_t)i * 24 + 5]);   // vy
            out.push_back(buf[(size_t)i * 24 + 6]);   // vz
            out.push_back(buf[(size_t)i * 24 + 15]);  // yaw (angVel.w)
        }
    }
    return (int)out.size() / 7;
}

// #1699R16 鱼轨迹诊断(#8308): 带SSBO槽索引的活粒子状态回读 (每粒子8 floats)
// (slot,px,py,pz,vx,vy,vz,yaw); maxSlots>0时只扫描前maxSlots个槽(高频每帧调用省带宽)
int ParticleSystem::readAliveParticleStatesSlot(std::vector<float>& out, int maxN,
                                                int maxSlots) const {
    out.clear();
    if (!gpu_ || !initialized_) return 0;
    int cnt = maxParticles_;
    if (maxSlots > 0 && maxSlots < cnt) cnt = maxSlots;
    int bytes = cnt * 24 * (int)sizeof(float);
    std::vector<float> buf((size_t)cnt * 24, 0.0f);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    bool ok = false;
    if (myGetBufferSubData) {
        myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, bytes, buf.data());
        ok = true;
    } else if (myMapBuffer) {
        float* ptr = (float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
        if (ptr) {
            memcpy(buf.data(), ptr, bytes);
            if (myUnmapBuffer) myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
            ok = true;
        }
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (!ok) return 0;
    for (int i = 0; i < cnt && (int)out.size() / 8 < maxN; i++) {
        if (buf[(size_t)i * 24 + 7] > 0.0f) {
            out.push_back((float)i);             // SSBO槽索引(出生→销毁全程配对)
            out.push_back(buf[(size_t)i * 24 + 0]);
            out.push_back(buf[(size_t)i * 24 + 1]);
            out.push_back(buf[(size_t)i * 24 + 2]);
            out.push_back(buf[(size_t)i * 24 + 4]);
            out.push_back(buf[(size_t)i * 24 + 5]);
            out.push_back(buf[(size_t)i * 24 + 6]);
            out.push_back(buf[(size_t)i * 24 + 15]);
        }
    }
    return (int)out.size() / 8;
}

// #1762R19b 漂移诊断(风主"鱼整体漂移"): 回读type6鱼状态 — 每粒子8 floats
// (px,py,pz, vx,vy,vz, yaw, beatE); 全池拷贝后按type过滤(与上面两个读数同源)
int ParticleSystem::readFishStates(std::vector<float>& out, int maxN) const {
    out.clear();
    if (!gpu_ || !initialized_) return 0;
    int cnt = maxParticles_;
    int bytes = cnt * 24 * (int)sizeof(float);
    std::vector<float> buf((size_t)cnt * 24, 0.0f);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    bool ok = false;
    if (myGetBufferSubData) {
        myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, bytes, buf.data());
        ok = true;
    } else if (myMapBuffer) {
        float* ptr = (float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
        if (ptr) {
            memcpy(buf.data(), ptr, bytes);
            if (myUnmapBuffer) myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
            ok = true;
        }
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (!ok) return 0;
    for (int i = 0; i < cnt && (int)out.size() / 8 < maxN; i++) {
        if (buf[(size_t)i * 24 + 7] > 0.0f && buf[(size_t)i * 24 + 16] == 6.0f) {
            out.push_back(buf[(size_t)i * 24 + 0]);
            out.push_back(buf[(size_t)i * 24 + 1]);
            out.push_back(buf[(size_t)i * 24 + 2]);
            out.push_back(buf[(size_t)i * 24 + 4]);
            out.push_back(buf[(size_t)i * 24 + 5]);
            out.push_back(buf[(size_t)i * 24 + 6]);
            out.push_back(buf[(size_t)i * 24 + 15]);
            out.push_back(buf[(size_t)i * 24 + 9]);   // beatE(rotation.y)
        }
    }
    return (int)out.size() / 8;
}

bool ParticleSystem::hasExternalWindConsumers() const {
    if (!initialized_) return false;
    for (const auto& em : emitters_) {
        if (em.type >= ParticleType::Count) continue;
        // 火焰(type10)在外部风路径被豁免(仅VS歪斜), 不算消费者
        if (em.type == ParticleType::Fire) continue;
        if (em.breezeScale > 0.0f || em.airwaveScale > 0.0f) return true;
    }
    return false;
}

void ParticleSystem::computeCloudWindDrive(float& drvSteam, float& drvSmoke) const {
    auto clampf = [](float v, float lo, float hi){ return v < lo ? lo : (v > hi ? hi : v); };
    // #1686: 面板风per-emitter — 首个云雾/烟雾emitter的windEnv代表本类型面板风
    // (全局env_.windBase恒0, 粒子面板没有全局参数)
    float wx = env_.breezeWindX + env_.airwaveWindX;
    float wy = env_.breezeWindY + env_.airwaveWindY;
    float wMag = sqrtf(wx * wx + wy * wy);
    // #1686: wMag 按类型各自的emitter面板风计算(与CS/VS同公式) —
    // 首个Steam emitter的风只驱动drvSteam, 首个Smoke emitter的风只驱动drvSmoke
    auto typePanelWind = [this](ParticleType t, float& ox, float& oy) {
        ox = 0.0f; oy = 0.0f;
        for (const auto& em : emitters_) {
            if (em.type != t) continue;
            if (!std::isnan(em.windBaseX)) ox = em.windBaseX; // #1686f: NaN=未设置(负风合法)
            if (!std::isnan(em.windBaseY)) oy = em.windBaseY;
            break;
        }
    };
    float extN = 0.0f;
    for (const auto& em : emitters_) {
        if (em.type != ParticleType::Steam && em.type != ParticleType::Smoke) continue;
        float bN = clampf(em.breezeScale / 80000.0f, 0.0f, 1.0f) *
                   clampf(sqrtf(env_.breezeWindX * env_.breezeWindX +
                                env_.breezeWindY * env_.breezeWindY) * 10.0f, 0.0f, 1.0f);
        float aN = clampf(em.airwaveScale / 30000.0f, 0.0f, 1.0f) *
                   clampf(sqrtf(env_.airwaveWindX * env_.airwaveWindX +
                                env_.airwaveWindY * env_.airwaveWindY) * 2.5f, 0.0f, 1.0f);
        extN = (std::max)(extN, (std::max)(bN, aN));
        break; // 首个云雾/烟雾emitter即可代表
    }
    auto typeDrive = [&](ParticleType t) -> float {
        float wf = getDefaultParams(t).windFactor;
        float pwx = 0.0f, pwy = 0.0f;
        for (const auto& em : emitters_) {
            if (em.type != t) continue;
            if (em.windFactorOverride >= 0.0f) wf = em.windFactorOverride;
            break;
        }
        typePanelWind(t, pwx, pwy);
        float panelMag = sqrtf(pwx * pwx + pwy * pwy);
        // #1686h: 面板风drive倍率与GPU一致 — 烟雾(12)×5, 云雾(11)×2
        float driveMul = ((int)t == 12) ? 5.0f : 2.0f;
        float d = clampf((std::max)(panelMag * driveMul, wMag) * wf / 12.0f, 0.0f, 1.0f);
        return (std::max)(d, extN);
    };
    drvSteam = typeDrive(ParticleType::Steam);
    drvSmoke = typeDrive(ParticleType::Smoke);
}

bool ParticleSystem::readFirstAliveOfType(int type, float out[5], int maxSearch) const {
    if (!gpu_ || !initialized_ || !myMapBuffer) return false;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    float* ptr = (float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
    if (!ptr) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        return false;
    }
    int mapCount = maxParticles_;
    if (maxSearch > 0) mapCount = std::min(maxSearch, maxParticles_);
    bool found = false;
    // Particle: 24 floats; type=float[16]; life=float[7];
    // out: [posX, posY, velX, velY, extraY(emitterId)]
    for (int i = 0; i < mapCount; i++) {
        float lf = ptr[i * 24 + 7];
        if (lf <= 0.0f) continue;
        int tp = (int)ptr[i * 24 + 16];
        if (tp != type) continue;
        out[0] = ptr[i * 24 + 0];
        out[1] = ptr[i * 24 + 1];
        out[2] = ptr[i * 24 + 4];
        out[3] = ptr[i * 24 + 5];
        out[4] = ptr[i * 24 + 21];
        found = true;
        break;
    }
    if (myUnmapBuffer) myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    return found;
}

} // namespace particles
