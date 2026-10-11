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
#include "particle_registry.h"   // per-variant参数registry快照/typeTexBase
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
#include <cstdlib>   // getenv/atof (FCC_RIPPLE_MAX_HZ 水波更新频率)
#include <cstring>
#include <cmath>
#include <climits>
#include <chrono>
#include <vector>
#include <string>
#include <algorithm>
#include <initializer_list>

// GL 4.3+ 鍑芥暟鎸囬拡 (compute shader, SSBO)
// imgui loader只提供基础GL函数, compute shader相关需手动加载
namespace particles {

namespace {
bool isWindEmitBoostType(ParticleType t) {
    // 落叶/花瓣/纸片/火星的boost豁免统一在uploadEmitterData的
    // emitFidelity 处理(与云雾/烟雾/流星同类), 此处保留判定供其余类型使用
    return t == ParticleType::Leaf || t == ParticleType::Petal
        || t == ParticleType::Dandelion || t == ParticleType::Paper
        || t == ParticleType::Spark;
}
// 「最大粒子数」是硬上限 — 所有类型(含落叶/花瓣/蒲公英/纸片/
// 火星五大加速类)活粒子数恒 ≤ em.maxParticles, 任何情况不得膨胀。
// boost只加速发射率(补员速度, 发射率<1严格不加速/流星不加速),
// 数量上限严格=参数值。
float particleEmitBoost() {
    float bass = plugins().bassBurstEmitMult();
    float breeze = getBreezeEmitMult();
    return (bass > breeze) ? bass : breeze;
}
// 发射随机数 (xorshift32; 主线程 uploadEmitterData 单点调用)
static uint32_t s_emitRng = 0x9E3779B9u;
float s_emitRand01() {
    s_emitRng ^= s_emitRng << 13; s_emitRng ^= s_emitRng >> 17; s_emitRng ^= s_emitRng << 5;
    return (float)(s_emitRng >> 8) / 16777216.0f;
}
float fireWindFactorFromEmitters(const std::vector<EmitterConfig>& emitters) {
    float wf = 0.2f;
    for (const auto& em : emitters) {
        if (em.type != (int)ParticleType::Fire) continue;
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
    float mouseRadiusScale[4]; // uMouseRadiusScale — x=鼠标吸引/驱离影响半径倍率
                               // (主系统1.0, FS全屏2.0; std140末尾追加
                               //  不破坏现有字段偏移, 其他shader的Env block较小无妨)
    float viewScale2[4];       // uViewScale2 — x=viewScaleY(RT高比例; 宽高
                               // 独立量化跳变时y须按高比跟随, std140末尾追加同理)
    float imgContent[4];       // uImgContent — 图片内容矩形(居中世界系
                               // min.xy+size.zw); b1p钉住粒子锚点绝对定位
                               // 基准(幂等), spawn侧写锚同源。std140尾部追加
    float screenRT[4];         // uScreenRT — xy=RT宽高(px)。b1p钉住粒子尺寸
                               // 锚消费(显示∝图片高: size=锚×h×1080/rtH),
                               // 消除VS端screenScale(rtH/1080)与格距(∝imgRect.h)
                               // 的解耦漂移。std140尾部追加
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
typedef void (*PFN_UNIFORM1FV)(GLint, GLsizei, const GLfloat*); // uTypeWindFactor[17]
typedef void (*PFN_UNIFORM1IV)(GLint, GLsizei, const GLint*);   // uTexBase[17] / uKillEmitters[8]
typedef void (*PFN_UNIFORM1UI)(GLint, GLuint);                  // uVarTabMask
typedef void (*PFN_UNIFORM1UIV)(GLint, GLsizei, const GLuint*); // uBehaviorAlias[64]
typedef void (*PFN_DEPTHMASK)(GLboolean);
typedef void (*PFN_DEPTHFUNC)(GLenum);
typedef GLint (*PFN_GETUNIFORMLOCATION)(GLuint, const GLchar*);
typedef void (*PFN_CLEARBUFFERSUBDATA)(GLenum, GLenum, GLintptr, GLsizeiptr, GLenum, GLenum, const void*);
// RG32F等GL3.0+内部格式必须走驱动入口 — 直接符号调用在Windows上是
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
static PFN_UNIFORM1FV       myUniform1fv = nullptr; // uTypeWindFactor
static PFN_UNIFORM1IV       myUniform1iv = nullptr; // uTexBase[17] / uKillEmitters[8]
static PFN_UNIFORM1UI       myUniform1ui = nullptr; // uVarTabMask
static PFN_UNIFORM1UIV      myUniform1uiv = nullptr; // uBehaviorAlias[64]
static PFN_CLEARBUFFERSUBDATA myClearBufferSubData = nullptr;
static PFN_TEXIMAGE2D       myTexImage2D = nullptr; // 驱动入口 (RG32F)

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
typedef void (*PFN_GETFBATTACHPARAMIV)(GLenum, GLenum, GLenum, GLint*);
static PFN_GENFRAMEBUFFERS myGenFramebuffers = nullptr;
static PFN_DELETEFRAMEBUFFERS myDeleteFramebuffers = nullptr;
static PFN_BINDFRAMEBUFFER myBindFramebuffer = nullptr;
static PFN_FRAMEBUFFERTEXTURE2D myFramebufferTexture2D = nullptr;
static PFN_CHECKFRAMEBUFFERSTATUS myCheckFramebufferStatus = nullptr;
static PFN_GETFBATTACHPARAMIV myGetFramebufferAttachmentParameteriv = nullptr;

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
// warmupCompute 代理mask纹理所需常量 (imgl3w loader 未覆盖)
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
// fence 非阻塞探测 (compact计数异步回读)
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
// 分页atlas绑定点(2D数组纹理, 层=页)
#ifndef GL_TEXTURE_2D_ARRAY
#define GL_TEXTURE_2D_ARRAY 0x8C1A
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
    myUniform1fv = (PFN_UNIFORM1FV)getGLFunc("glUniform1fv"); // uTypeWindFactor
    myUniform1iv = (PFN_UNIFORM1IV)getGLFunc("glUniform1iv"); // uTexBase/uKillEmitters
    myUniform1ui = (PFN_UNIFORM1UI)getGLFunc("glUniform1ui"); // uVarTabMask
    myUniform1uiv = (PFN_UNIFORM1UIV)getGLFunc("glUniform1uiv"); // uBehaviorAlias
    myGenFramebuffers = (PFN_GENFRAMEBUFFERS)getGLFunc("glGenFramebuffers");
    myDeleteFramebuffers = (PFN_DELETEFRAMEBUFFERS)getGLFunc("glDeleteFramebuffers");
    myBindFramebuffer = (PFN_BINDFRAMEBUFFER)getGLFunc("glBindFramebuffer");
    myFramebufferTexture2D = (PFN_FRAMEBUFFERTEXTURE2D)getGLFunc("glFramebufferTexture2D");
    myCheckFramebufferStatus = (PFN_CHECKFRAMEBUFFERSTATUS)getGLFunc("glCheckFramebufferStatus");
    myGetFramebufferAttachmentParameteriv = (PFN_GETFBATTACHPARAMIV)getGLFunc("glGetFramebufferAttachmentParameteriv");
    myTexImage2D = (PFN_TEXIMAGE2D)getGLFunc("glTexImage2D"); // RG32F必须驱动入口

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
// 落盘仅在日志开启时（--debug/--log/--test-all/--auto-test）
        if (logDebugEnabled()) {
            FILE* ef = fopen((getLogDir() + "\\particle_shader_error.txt").c_str(), "ab");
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
            FILE* ef = fopen((getLogDir() + "\\particle_shader_error.txt").c_str(), "ab");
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
    // 鱼群(t6)专属索引 — 同冰雹理由: meshIdx共享链(bitonic sort/sentinel)对新类型顺序不稳定,
    // 特写/正式场景下偶发整鱼不可见; 独立列表绕开共享排序链, compact直写→直绘
    GLuint fishIndexSSBO = 0;   // binding=10
    GLuint counterAliveSSBO = 0; // binding=7: [meshAlive, bbAlive, hailAlive, fishAlive] (帧首回读)
    // 2Hz统计回读异步中转 — GPU端copy入此buffer(命令流异步),
    // CPU读上一次拷贝(零等待), 消除直接回读counterSSBO的GPU排空阻塞(500ms尖峰)
    GLuint counterReadSSBO = 0;
    bool counterCopyIssued = false; // 首个周期无旧拷贝可读(随init/shutdown复位)
    // compact分类计数异步回读 — GPU端copy到中转buffer,
    // 下帧帧首fence非阻塞探测(GL_CLIENT_WAIT timeout=0)完成后才读; 未完成沿用
    // 旧last*(GPU侧fillSentinel按真实alive填哨兵+VS cull, 多画槽全为哨兵, 无闪烁)。
    // v59的每帧glGetBufferSubData同步回读在GL+DX混载场景(布料CS+4K合成interop
    // 共享GPU)每帧强制CPU等GPU排空全部队列 → part=33ms, fps 176→25。
    GLuint counterAliveReadSSBO = 0;
    void* compactFence = nullptr; // GLsync (探测一次消费一次)
    // 异步warmup fence — stage1提交dispatch序列后由stage37轮询,
    // GPU侧per-thread绑定(~2s)消化完成后signaled, 粒子开跑(主循环零冻结)
    void* warmFence = nullptr;

    // Compute shaders
    GLuint physicsProgram = 0;
    GLuint emitProgram = 0;
    GLuint defragProgram = 0; // 帧首 freeList 全量重建 CS
    GLuint luaSpawnProgram = 0; // Lua精确批出生 CS (staging→粒子槽)
    GLuint luaClearProgram = 0; // Lua快照清场 CS (type匹配→死态+orphan标记)
    GLuint luaSetStateProgram = 0; // Lua活粒子属性批更新 CS (set_state)
    // 娓叉煋绋嬪簭
    GLuint renderProgram = 0;
    // Quad VAO (空VAO, 顶点数据从SSBO生成)
    GLuint dummyVAO = 0;

    int maxParticles = 0;
    // 每槽epoch SSBO — 安全环抢索取bump + 槽主写回比对(防128B撕裂)
    GLuint slotEpochSSBO = 0;
    // 生物粒子空间网格 SSBO (binding=15): 64³格×4槽(ids+info各uvec4, 8MB)
    // + bioOwner[maxParticles]槽位归属表(4MB@1M)。鱼行为域6专用; killAll整块清零。
    GLuint bioGridSSBO = 0;
    // 水面事件SSBO (binding=16, #9888): 粒子触水→(iuv,rad,str)→DX水波注入
    GLuint waterEventsSSBO = 0;
    // Lua出生staging SSBO (binding=17): [0]=count + 2048项×20f;
    // CPU批量SubData后单dispatch消费
    GLuint luaSpawnSSBO = 0;
    // Lua set_state staging SSBO (binding=18): [0]=count + 2048项×8f
    GLuint luaSetStateSSBO = 0;
    bool initialized = false;
};

// ============================================================================
// 绮掑瓙绯荤粺瀹炵幇
// ============================================================================

// 每粒子 128字节 (8*vec4; 6*vec4=96B + extra2/extra3 自定义状态槽)
// 现有24 float语义/顺序零改变, extra2/extra3仅尾部追加 — 与GLSL Particle结构
// (cs_physics/cs_emit等6处struct声明)及vs_particle*/base=pi*32严格一致
// (常量单一来源=particle_system.h kParticleSlotBytes/kParticleSlotFloats)
static constexpr int PARTICLE_SIZE = kParticleSlotBytes;     // 8 * vec4 = 128 bytes
static constexpr int PARTICLE_FLOATS = kParticleSlotFloats;  // 32f/粒子

// 弹体数会话上限 —
// 成长按活跃发射时间 +20/s (对齐~1发/s的maxSize+=20节奏); 无烟花发射器时回落
// 160, 重开烟花/切图重新渐进。
static float s_fwMaxSize = 160.0f; // 勿从过低起步爬出劣质头几发

ParticleSystem::~ParticleSystem() {
    shutdown();
}

// 前置声明(定义于文件后部热重载段): init 收尾签名基准需先使用
static bool psrcCopy(const char* relPath, std::string& out);
static std::string progsSigFor(bool mesh, bool rain, bool ripple);

bool ParticleSystem::init(int maxParticles) {
    if (initialized_) return true;
    if (!loadGLFuncs()) return false;
    // 快照注入代数 — lua 插件加载(提交注入)与粒子系统 init 的时序
    // 竞争: 若 lua 在 init 中途提交注入, reloadPrograms 会被 pollHotReload
    // 提前触发并因 !initialized_ 静默 return, injectDirty 已清 → 注入丢失
    // 且无重试。init 尾部比对代数补一次 reload。
    unsigned initInjectGen = shaderMgr::injectGen();

    maxParticles_ = maxParticles;
    // kill脉冲槽位清空 (-1=无; 默认零初始化的0是合法发射器ID, 禁当空槽)
    for (int &k : pendingKillEmitters_)
        k = -1;
    gpu_ = new GPUResources();
    gpu_->maxParticles = maxParticles;

    // ---- 创建粒子SSBO ----
    glGenBuffers(1, &gpu_->particleSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    // 初始化所有粒子为"死亡"状态(life=0)
    // GPU端清零(128MB CPU memset+上传在启动关键路径,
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
    // [0]=freeCount, [1]=aliveCount, [2..65]=emitterAlive[64], [66..69]=fwSfx[4],
    // [70]=fwRing, [71..80]=fwKindAlive[10], [81]=maxLiveSlot, [82]=liveCount
    // [83..86]=bio统计, [87]=schoolDisband, [88..501]=头鱼槽: 物种×9空间zone
    // (#2100多群: 内置0..9→9槽/种, 动态speciesQ256..291→9槽/种), [502..505]留余量.
    // emitterAlive 64槽与发射器SSBO容量同步(否则动态类型36变体分组
    // 发射器 em≥32 越界写踩 fwSfx/fwRing = 配额门控失效超发)。
    glGenBuffers(1, &gpu_->counterSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
std::vector<uint32_t> counters(506, 0); // 506=头鱼槽414(46物种×9zone)+余量(快照cntSnap[88]路径不动, 不缩减)
    counters[0] = (uint32_t)maxParticles; // freeCount
    glBufferData(GL_SHADER_STORAGE_BUFFER, counters.size() * sizeof(uint32_t),
                 counters.data(), GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 每槽epoch SSBO (全零, 单调递增永不清零) ----
    glGenBuffers(1, &gpu_->slotEpochSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->slotEpochSSBO);
    std::vector<uint32_t> zeroEpoch((size_t)maxParticles, 0);
    glBufferData(GL_SHADER_STORAGE_BUFFER, zeroEpoch.size() * sizeof(uint32_t),
                 zeroEpoch.data(), GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 生物粒子空间网格 SSBO (binding=15) ----
    // 布局与 common/bio_grid.glsl 严格一致:
    //   bioCells[64³×32B] = 8388608B (每格 uvec4 ids + uvec4 info)
    //   bioOwner[maxParticles×4B] 紧随 (std430 16B对齐, 8MB已对齐)
    // 全零=全部槽位空+全部owner无 — 粒子出生后由物理CS首帧claim。
    // GPU端清零(12MB CPU memset不上传; R32UI零值字节等价全零)
    {
        glGenBuffers(1, &gpu_->bioGridSSBO);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->bioGridSSBO);
        // bioOwnerN每粒子BIO_SEGS(8)段(大鱼体轴分段多格占用) → 32MB@1M池
        const GLsizeiptr bioCellBytes = 64 * 64 * 64 * 32;
        const GLsizeiptr bioTotal = bioCellBytes + (GLsizeiptr)maxParticles * 4 * 8;
        glBufferData(GL_SHADER_STORAGE_BUFFER, bioTotal, nullptr, GL_DYNAMIC_COPY);
        if (myClearBufferSubData) {
            static const uint32_t zero = 0;
            myClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, 0, bioTotal,
                                 GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);
        } else {
            std::vector<uint8_t> zeroBio((size_t)bioTotal, 0);
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, zeroBio.size(), zeroBio.data());
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }

    // ---- Lua出生staging SSBO (binding=17) ----
    // 布局与 cs_lua_spawn.glsl 严格一致: [0]=count(u32) [1..3]=pad +
    // 2048项×80B(20f); owner线程update消费: 批SubData→dispatch→清count。
    {
        glGenBuffers(1, &gpu_->luaSpawnSSBO);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->luaSpawnSSBO);
        const GLsizeiptr lsTotal = 16 + (GLsizeiptr)2048 * 80;
        glBufferData(GL_SHADER_STORAGE_BUFFER, lsTotal, nullptr, GL_DYNAMIC_DRAW);
        static const uint32_t lsZero[4] = {0, 0, 0, 0};
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 16, lsZero);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }

    // ---- Lua set_state staging SSBO (binding=18) ----
    // 布局与 cs_lua_setstate.glsl 严格一致: [0]=count(u32) [1..3]=pad +
    // 2048项×48B(12f); owner线程update消费(Pass0c): 批SubData→dispatch。
    {
        glGenBuffers(1, &gpu_->luaSetStateSSBO);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->luaSetStateSSBO);
        const GLsizeiptr ssTotal = 16 + (GLsizeiptr)2048 * 48;
        glBufferData(GL_SHADER_STORAGE_BUFFER, ssTotal, nullptr, GL_DYNAMIC_DRAW);
        static const uint32_t ssZero[4] = {0, 0, 0, 0};
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 16, ssZero);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }

    // ---- 创建发射器SSBO ----
    glGenBuffers(1, &gpu_->emitterSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->emitterSSBO);
// 预分配最大64个发射器 (每个224字节: 14×vec4, 含风场+光照/各向异性/法线+emitShift+视角/水面标志)
// 稳定槽位: 64=槽位数(含死槽占位记录) — GPU下标恒==CPU数组下标, 记录
// 数=数组大小(增删不移位); 槽只增不减(freelist复用), 上限=会话内并发发射器峰值。
// 64容量: 动态类型36变体分组发射器+背景特效并发时32顶格, 33+会被静默
// 丢弃(emitters.add成功但GPU不可见=「鱼不出」幽灵配置)。CS端emitters[]
// 运行时索引无固定上限, 仅预分配容量需同步。
    glBufferData(GL_SHADER_STORAGE_BUFFER, 64 * 224, nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 编译Compute Shaders (走GL program binary cache) ----
    // physics(485KB bin解析~35ms)懒加载 — physDeferred窗口内
    // update()的glUseProgram(0)/uniform查询均为no-op, 真正加载推迟到
    // warmupComputeImpl(stage=2, part2 phys JIT前) — 不占启动关键路径
    gpu_->emitProgram = glShaderCache::buildProgramCS("particle_emit", kCS_Emit());
    if (!gpu_->emitProgram) { shutdown(); return false; }

    // Lua精确批出生 CS (staging→粒子槽, 与emit协议同源)
    gpu_->luaSpawnProgram = glShaderCache::buildProgramCS("particle_lua_spawn", kCS_LuaSpawn());
    if (!gpu_->luaSpawnProgram) { shutdown(); return false; }
    // Lua快照清场 CS (type匹配→死态+orphan标记, 与b1_recycle配套)
    gpu_->luaClearProgram = glShaderCache::buildProgramCS("particle_lua_clear", kCS_LuaClear());
    if (!gpu_->luaClearProgram) { shutdown(); return false; }
    // Lua活粒子属性批更新 CS (set_state, 长寿粒子零respawn重绘)
    gpu_->luaSetStateProgram = glShaderCache::buildProgramCS("particle_lua_setstate", kCS_LuaSetState());
    if (!gpu_->luaSetStateProgram) { shutdown(); return false; }

    // 帧首 freeList 全量重建 CS (排水困境, 详见 cs_defrag.glsl)
    gpu_->defragProgram = glShaderCache::buildProgramCS("particle_defrag", kCS_Defrag());
    if (!gpu_->defragProgram) { shutdown(); return false; }

    // ---- GPU-driven compact CS + 资源 ----
    gpu_->compactProgram = glShaderCache::buildProgramCS("particle_compact", kCS_Compact());
    if (!gpu_->compactProgram) { shutdown(); return false; }
    // mesh pass 深度排序 CS (bitonic, 消除透明交叠闪烁)
    gpu_->sortProgram = glShaderCache::buildProgramCS("particle_meshsort", kCS_MeshSort());
    if (!gpu_->sortProgram) { shutdown(); return false; }
    // billboard pass 深度排序 CS (雪花/火焰/烟花等交叠闪烁同理)
    gpu_->bbSortProgram = glShaderCache::buildProgramCS("particle_bbsort", kCS_BbSort());
    if (!gpu_->bbSortProgram) { shutdown(); return false; }
    // fillSentinelProgram: bitonic排序的哨兵填充CS, 必须真实创建 —
    // render()排序块条件 (sortProgram && fillSentinelProgram && alive>1)
    // 缺任一项恒false, 排序管线永不执行 → 透明粒子绘制顺序=compact的
    // atomicAdd竞争序=每帧随机 → 落叶/花瓣/纸片重叠z-fighting。
    gpu_->fillSentinelProgram = glShaderCache::buildProgramCS("particle_fill_sentinel", kCS_FillSentinel());
    if (!gpu_->fillSentinelProgram) { shutdown(); return false; }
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
    // 冰雹专属索引列表 (排序后 meshIdx 前 N 槽不再保证是冰雹)
    glGenBuffers(1, &gpu_->hailIndexSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->hailIndexSSBO);
    glBufferData(GL_SHADER_STORAGE_BUFFER, (size_t)maxParticles * sizeof(uint32_t),
                 nullptr, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // 鱼群(t6)专属索引列表 (binding=10)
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
    // 2Hz统计异步读中转buffer (506 uint, 与counterSSBO同构;
    // 头鱼槽[88..501]物种×9空间zone(#2100多群)+余量4 → 506)
    glGenBuffers(1, &gpu_->counterReadSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterReadSSBO);
    glBufferData(GL_SHADER_STORAGE_BUFFER, 506 * sizeof(uint32_t), nullptr, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // compact分类计数异步回读中转 [meshAlive,bbAlive,hailAlive,fishAlive]
    glGenBuffers(1, &gpu_->counterAliveReadSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterAliveReadSSBO);
    uint32_t initAliveRead[4] = {};
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(initAliveRead), initAliveRead, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // 水面事件SSBO (binding=16, #9888): [0]=count+pad, [4..]=64×vec4(iuv.xy,radPx,str)
    // 物理CS触水事件原子append; render()与compact计数同点回读→主线程injectDropAt
    glGenBuffers(1, &gpu_->waterEventsSSBO);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->waterEventsSSBO);
    uint32_t initWE[4] = {};   // 16B头(count+pad3)清零, 事件体无需初始化
    glBufferData(GL_SHADER_STORAGE_BUFFER, 16 + 64 * 16, initWE, GL_DYNAMIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // ---- 渲染着色器 ----
    // renderProgram(279KB bin)懒加载 — billboard pass仅
    // bb类型场景使用(鱼/水波走mesh pass); ensure在render()用点
    // (needBillboard时), 不占启动关键路径
    // gpu_->renderProgram = glShaderCache::buildProgramVSFS(...) — 懒加载

    // ---- 创建空VAO ----
    myGenVertexArrays(1, &gpu_->dummyVAO);

    // ---- per-variant参数SSBO(registry快照=内置默认/零回归基准) ----
    // init线程即GL owner线程(粒子SSBO均在此创建), warmup前就绪
    initVariantParamsFromRegistry();
    ensureVariantSSBO();
    if (variantSSBO_ && variantDirty_.exchange(false))
        uploadVariantParamsGL();

    gpu_->initialized = true;
    initialized_ = true;
    stats_.maxParticles = maxParticles;
    // init程序集签名基准 — 此后任何 reloadPrograms(init泵/stage36泵/
    // 热重载派发/兜底多重触发)先比对签名, 内容未变零成本跳过。
    {
        std::string sig = progsSigFor(meshProgram_ != 0, rainProgram_ != 0,
                                      rippleSimReady_);
        if (!sig.empty()) {
            std::lock_guard<std::mutex> lk(progsSigMtx_);
            progsSig_ = std::move(sig);
        }
    }
    // base init 成功 →
    // last-good快照推进(记录本次init实际所用的base源码 — 保证"快照内容
    // 必有过成功base init"不变式, serve它驱动GLCache必热秒显; servedStale
    // 服役中零推进=快照即该内容)。下次启动盘上源码若有改动, serveLastGood
    // 先用本快照init秒显, 新源码走热重载后台编译静默换装。
    shaderMgr::snapshotLastGood();
    // init 完成后比对注入代数 — lua 提交晚于本 init 各 getSource 首调
    // (或中途提交 — 未init时rebuild早退被跳过)时, 主动补一次全组重建,
    // 此时 initialized_=true, reloadPrograms 真正执行(含最新注入的重编译)。
    if (shaderMgr::injectGen() != initInjectGen) {
        dbgPrint("[particles] init: injectGen %u→%u 前进, 补跑 reloadPrograms\n",
                 initInjectGen, shaderMgr::injectGen());
        reloadPrograms();
    }
    if (logDebugEnabled()) {
        FILE* ef = fopen((getLogDir() + "\\particle_shader_error.txt").c_str(), "wb");
        if (ef) {
            fprintf(ef, "OK particle shaders compiled (maxP=%d)\n", maxParticles);
            fclose(ef);
        }
    }
    return true;
}

void ParticleSystem::shutdown() {
    if (!initialized_) return;
    // 页号表SSBO清理
    if (atlasPagesSSBO_) { glDeleteBuffers(1, &atlasPagesSSBO_); atlasPagesSSBO_ = 0; }
    if (gpu_) {
        if (gpu_->particleSSBO) glDeleteBuffers(1, &gpu_->particleSSBO);
        if (gpu_->freeListSSBO) glDeleteBuffers(1, &gpu_->freeListSSBO);
        if (gpu_->counterSSBO) glDeleteBuffers(1, &gpu_->counterSSBO);
        if (gpu_->slotEpochSSBO) glDeleteBuffers(1, &gpu_->slotEpochSSBO);
        if (gpu_->bioGridSSBO) glDeleteBuffers(1, &gpu_->bioGridSSBO);
        if (gpu_->luaSpawnSSBO) glDeleteBuffers(1, &gpu_->luaSpawnSSBO);
        if (gpu_->luaSetStateSSBO) glDeleteBuffers(1, &gpu_->luaSetStateSSBO);
        if (gpu_->emitterSSBO) glDeleteBuffers(1, &gpu_->emitterSSBO);
        if (gpu_->meshIndexSSBO) glDeleteBuffers(1, &gpu_->meshIndexSSBO);
        if (gpu_->bbIndexSSBO) glDeleteBuffers(1, &gpu_->bbIndexSSBO);
        if (gpu_->hailIndexSSBO) glDeleteBuffers(1, &gpu_->hailIndexSSBO);
        if (gpu_->counterAliveSSBO) glDeleteBuffers(1, &gpu_->counterAliveSSBO);
        if (gpu_->counterReadSSBO) glDeleteBuffers(1, &gpu_->counterReadSSBO);
        if (gpu_->counterAliveReadSSBO) glDeleteBuffers(1, &gpu_->counterAliveReadSSBO);
        if (gpu_->waterEventsSSBO) glDeleteBuffers(1, &gpu_->waterEventsSSBO);
        if (gpu_->compactFence && myDeleteSync) { myDeleteSync(gpu_->compactFence); gpu_->compactFence = nullptr; }
        if (gpu_->warmFence && myDeleteSync) { myDeleteSync(gpu_->warmFence); gpu_->warmFence = nullptr; }
        if (gpu_->compactProgram) glDeleteProgram(gpu_->compactProgram);
        if (gpu_->sortProgram) glDeleteProgram(gpu_->sortProgram);
        if (gpu_->bbSortProgram) glDeleteProgram(gpu_->bbSortProgram);
        if (gpu_->fillSentinelProgram) glDeleteProgram(gpu_->fillSentinelProgram);
        if (gpu_->physicsProgram) glDeleteProgram(gpu_->physicsProgram);
        if (gpu_->emitProgram) glDeleteProgram(gpu_->emitProgram);
        if (gpu_->defragProgram) glDeleteProgram(gpu_->defragProgram);
        if (gpu_->luaSpawnProgram) glDeleteProgram(gpu_->luaSpawnProgram);
        if (gpu_->luaClearProgram) glDeleteProgram(gpu_->luaClearProgram);
        if (gpu_->luaSetStateProgram) glDeleteProgram(gpu_->luaSetStateProgram);
        if (gpu_->renderProgram) glDeleteProgram(gpu_->renderProgram);
        if (gpu_->dummyVAO) myDeleteVertexArrays(1, &gpu_->dummyVAO);
        delete gpu_;
        gpu_ = nullptr;
    }
    if (envUBO_) { glDeleteBuffers(1, &envUBO_); envUBO_ = 0; }
    if (emitUBO_) { glDeleteBuffers(1, &emitUBO_); emitUBO_ = 0; }
    if (meshVertSSBO_) { glDeleteBuffers(1, &meshVertSSBO_); meshVertSSBO_ = 0; }
    if (meshInfoSSBO_) { glDeleteBuffers(1, &meshInfoSSBO_); meshInfoSSBO_ = 0; }
    if (variantSSBO_) { glDeleteBuffers(1, &variantSSBO_); variantSSBO_ = 0; }
    if (meshProgram_) { glDeleteProgram(meshProgram_); meshProgram_ = 0; }
    if (rainProgram_) { glDeleteProgram(rainProgram_); rainProgram_ = 0; }
    luaPipelines_.shutdown();   // xgl管线清场(程序+SSBO)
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
    if (count > 512) count = 512;   // 512槽(TEX_SLOT_CAPACITY)
    memcpy(atlasUVs_, uvs, count * 4 * sizeof(float));
    atlasCount_ = count;
}

void ParticleSystem::setAtlasPages(const int* pages, int count) {
    // 页号表同步(单页全0无害 — 层0)
    if (count > 512) count = 512;
    if (count > 0) memcpy(atlasPages_, pages, count * sizeof(int));
}

// ============================================================================
// per-variant Shader 参数(动态注册/修改; binding=13 SSBO)
// ============================================================================
void ParticleSystem::setVariantParams(int type, int variantIdx,
                                       const float shape[4], const float fallA[4],
                                       const float fallB[4], const float user[4]) {
    if (type < 0 || type >= kMaxParticleTypes || variantIdx < 0 ||
        variantIdx >= kMaxVariantsPerType) return;
    int off = (type * kMaxVariantsPerType + variantIdx) * 4 * 4;   // 4×vec4/变体(+user通道)
    {
        std::lock_guard<std::mutex> lk(variantMtx_);
        if (shape) memcpy(&variantParams_[off + 0],  shape,  4 * sizeof(float));
        if (fallA) memcpy(&variantParams_[off + 4],  fallA,  4 * sizeof(float));
        if (fallB) memcpy(&variantParams_[off + 8],  fallB,  4 * sizeof(float));
        if (user)  memcpy(&variantParams_[off + 12], user,   4 * sizeof(float));
    }
    variantDirty_.store(true);
}

// per-type uniform 公共上传(uTexBase/uBehaviorAlias/uDynTexBase)
// — 动态类型注册表数据驱动(shader零槽位硬编码); 未声明的uniform自动跳过
static void uploadTypeUniforms(GLuint prog) {
    if (!prog) return;
    GLint loc = myGetUniformLocation(prog, "uTexBase[0]");
    if (loc >= 0 && myUniform1iv) {
        int tb[kMaxParticleTypes];
        for (int i = 0; i < kMaxParticleTypes; i++) tb[i] = particleTypeTexBase(i);
        myUniform1iv(loc, kMaxParticleTypes, tb);
    }
    loc = myGetUniformLocation(prog, "uBehaviorAlias[0]");
    if (loc >= 0 && myUniform1uiv) {
        unsigned int ba[kMaxParticleTypes];
        for (int i = 0; i < kMaxParticleTypes; i++)
            ba[i] = (unsigned int)ParticleRegistry::instance().behaviorOf(i);
        myUniform1uiv(loc, kMaxParticleTypes, ba);
    }
    loc = myGetUniformLocation(prog, "uDynTexBase");
    if (loc >= 0) myUniform1i(loc, TEX_DYN_BASE);
    // uTypeVariantCount必须单源上传到所有声明它的程序(emit CS/mesh VS) —
    // 若只在cs_emit dispatch块单独上传, vs_particle_mesh的fvidx own-domain
    // 判定(L186 varDom)所在mesh程序收不到该表(恒0) → 动态注册类型(≥17,
    // 如鱼缸36物种)变体号一律落入共享池回退clamp(texIdx-dynBase+10,10,15)
    // = 错物种参数(尺寸/动画/行为全错)。
    // 缓存失效=registry版本号驱动(注册/注销/变体定义即时刷新):
    // 旧TTL缓存(64次≈0.3s)滞后窗口内新注册类型uTypeVariantCount=0
    // → cs_lua_spawn静默拒生(条目消费=批数据永久丢失)。
    // 全部调用点在粒子GL owner线程(单线程, static无竞争)。
    loc = myGetUniformLocation(prog, "uTypeVariantCount[0]");
    if (loc >= 0 && myUniform1iv) {
        static int vcCache[kMaxParticleTypes];
        static uint32_t vcVer = 0xFFFFFFFFu;
        uint32_t regVer = ParticleRegistry::instance().version();
        if (vcVer != regVer) {
            vcVer = regVer;
            auto& reg = ParticleRegistry::instance();
            for (int i = 0; i < kMaxParticleTypes; i++)
                vcCache[i] = reg.variantDomainCount(i);
        }
        myUniform1iv(loc, kMaxParticleTypes, vcCache);
    }
    // 类型mesh深度模式表(版本缓存失效; set_mesh_depth_mode RPC设置) —
    // VS按粒子type分流: depthMode类型的不透明粒子(alpha≥0.5)走真深度
    // pass(uCurrentType==-3), 合并pass剔除防双绘; 半透明仍走合并pass
    loc = myGetUniformLocation(prog, "uTypeDepthMode[0]");
    if (loc >= 0 && myUniform1iv) {
        static int dmCache[kMaxParticleTypes];
        static uint32_t dmVer = 0xFFFFFFFFu;
        uint32_t regVerDm = ParticleRegistry::instance().version();
        if (dmVer != regVerDm) {
            dmVer = regVerDm;
            auto& regDm = ParticleRegistry::instance();
            for (int i = 0; i < kMaxParticleTypes; i++)
                dmCache[i] = regDm.meshDepthModeOf(i);
        }
        myUniform1iv(loc, kMaxParticleTypes, dmCache);
    }
}

void ParticleSystem::initVariantParamsFromRegistry() {
    auto& reg = ParticleRegistry::instance();
    std::lock_guard<std::mutex> lk(variantMtx_);
    for (int t = 0; t < kMaxParticleTypes; t++) {
        VariantParams snap[kMaxVariantsPerType];
        reg.snapshotParams(t, snap);
        // 未注册类型 snapshot 填默认 VariantParams{} = 零回归基准
        // (shape=(0,1,1,0) / fallA=(1,1,0,0) / fallB=(0,0,1,1) / user=(0,0,0,0))
        int off = t * kMaxVariantsPerType * 4 * 4;   // 4×vec4/变体
        for (int v = 0; v < kMaxVariantsPerType; v++) {
            memcpy(&variantParams_[off + v * 16 + 0],  snap[v].shape,  16);
            memcpy(&variantParams_[off + v * 16 + 4],  snap[v].fallA,  16);
            memcpy(&variantParams_[off + v * 16 + 8],  snap[v].fallB,  16);
            memcpy(&variantParams_[off + v * 16 + 12], snap[v].user,   16);
        }
    }
    variantDirty_.store(true);
}


void ParticleSystem::ensureVariantSSBO() {
    if (variantSSBO_) return;
    std::lock_guard<std::mutex> lk(variantMtx_);
    if (variantSSBO_) return;   // 双检
    glGenBuffers(1, &variantSSBO_);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, variantSSBO_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(variantParams_),
                 variantParams_, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void ParticleSystem::uploadVariantParamsGL() {
    if (!variantSSBO_) return;
    std::lock_guard<std::mutex> lk(variantMtx_);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, variantSSBO_);
    // orphan式重分配(与EnvUBO同理: 避免in-use buffer隐式同步)
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(variantParams_),
                 variantParams_, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

// GPU SSBO回读诊断 — meshVarOff表[type*258..+257]+本type首顶点(2×vec4)
// (表布局[type*258+v] 256变体域, 与setMeshData上传同源)
// 仅owner线程(GL上下文)可调
void ParticleSystem::debugMeshReadback(int type, int* varOff18, float* sample8) {
    for (int i = 0; i < 18; i++) varOff18[i] = -777;
    for (int i = 0; i < 8; i++) sample8[i] = -777.0f;
    if (type < 0 || type >= 64) return;
    if (meshVarOffSSBO_ && myGetBufferSubData) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, meshVarOffSSBO_);
        myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)(type * 258 * 4),
                           (GLsizeiptr)(18 * 4), varOff18);
    }
    if (meshVertSSBO_ && myGetBufferSubData && meshOffsets_[type] >= 0) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, meshVertSSBO_);
        myGetBufferSubData(GL_SHADER_STORAGE_BUFFER,
                           (GLintptr)(meshOffsets_[type] * 2 * 16),
                           (GLsizeiptr)(2 * 16), sample8);
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void ParticleSystem::setMeshData(const ParticleMesh* meshes, int count) {
    if (!meshes || count <= 0) return;
// 展平所有mesh顶点到一个大SSBO
// 每顶点 2个vec4 = [xyz, u] [v, nx, ny, nz]
    struct GPUMeshVert { float x,y,z,u,v,nx,ny,nz; };
    std::vector<float> flatData;
    int totalVerts = 0;

    for (int i = 0; i < count && i < kMaxParticleTypes; i++) {
        meshOffsets_[i] = totalVerts;
// 按索引展开为flat non-indexed顶点 (glDrawArraysInstanced需要)
        const auto& mesh = meshes[i];
        if (!mesh.indices.empty()) {
            meshCounts_[i] = (int)mesh.indices.size();
            // type内全局索引(uint32域, 97K+顶点fbx来源) —
            // 展开流=按索引顺序重排的顶点(直通索引时=顶点原序)
            for (uint32_t idx : mesh.indices) {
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

    // 创建/更新meshInfo SSBO (kMaxParticleTypes个ivec4 — 动态类型)
    if (!meshInfoSSBO_) glGenBuffers(1, &meshInfoSSBO_);
    int info[kMaxParticleTypes*4] = {};
    // 非均匀变体偏移表 — 各变体tri数自由, 不要求一致!
    // 表布局 18项/变体×16变体:
    //   [type*18+v] (v=0..15)=各变体展开顶点流起始偏移
    //   [type*18+16]=末项(=本type展开总数), [type*18+17]=max变体展开数(draw count)
    // VS寻址同步 *12→*18 (旧10变体布局是16变体的前缀, 数据迁移零回归)
    // 变体域256(动态类型大变体域) — [type*258+v](v=0..255)+
    //   [256]=总数+[257]=max; VS寻址*258
    if (!meshVarOffSSBO_) glGenBuffers(1, &meshVarOffSSBO_);
    {
        int vOff[kMaxParticleTypes*258];
        for (int i = 0; i < kMaxParticleTypes*258; i++) vOff[i] = 0;
        for (int i = 0; i < count && i < kMaxParticleTypes; i++) {
            const auto& mesh = meshes[i];
            if (mesh.variantOffsets.size() >= 2) {
                int nVar = (int)mesh.variantOffsets.size() - 1;   // 末项=总数
                if (nVar > kMaxVariantsPerType) nVar = kMaxVariantsPerType;
                int maxV = 0;
                for (int v = 0; v <= nVar; v++) {
                    int start = mesh.variantOffsets[v];
                    int end = (v < nVar) ? mesh.variantOffsets[v + 1]
                                         : mesh.variantOffsets[nVar];
                    if (v < kMaxVariantsPerType) vOff[i*258 + v] = start;
                    int span = end - start;
                    if (span > maxV) maxV = span;
                }
                vOff[i*258 + 256] = mesh.variantOffsets[nVar];
                vOff[i*258 + 257] = maxV;
                meshVarMaxVerts_[i] = maxV;                      // draw count上限
                if (i >= 17 && logDebugEnabled()) {   // #2077诊断: 动态类型表上传
                    std::string os;
                    for (int k = 0; k <= nVar && k < 8; ++k)
                        os += std::to_string(mesh.variantOffsets[k]) + ",";
                    dbgPrint("[pmesh] smd t=%d idx=%d nvo=%d offs=%s varMax=%d\n",
                             i, meshCounts_[i], (int)mesh.variantOffsets.size(),
                             os.c_str(), maxV);
                }
                // 负值=VS偏移表模式+mesh变体数(VS钳mvidx防越表) —
                // 鱼群=单chunk基础mesh(1变体)而粒子携带物种texIdx62-66,
                // fvidx=texIdx-base须钳界, 否则fvidx≥1查零宽偏移(nv≤0)
                // 只有小鱼显示; z≤0表模式门控语义(0=无表默认)
                info[i*4+2] = -nVar;
            } else {
                meshVarMaxVerts_[i] = 0;                          // 均匀模式
            }
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, meshVarOffSSBO_);
        glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(vOff), vOff, GL_STATIC_DRAW);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    for (int i = 0; i < kMaxParticleTypes; i++) {
        info[i*4]   = meshOffsets_[i];
        info[i*4+1] = meshCounts_[i];
        // .w = uvRaw标志(1=来源原生UV, VS/FS跳过内置UV分区动画/
        // 皮肤路径, 由注入代码按原生UV自绘) — 上传端单源写, 渲染端只读。
        if (i < count) info[i*4+3] = meshes[i].uvRaw ? 1 : 0;
    }
    // 昆虫type=16: .z = 每variant展开顶点数 (meshVerts按indices展开, 必须用indices数而非顶点数!)
    // variantOffsets非空时.z=0 (VS走偏移表模式, 下方已置0)
    if (meshVarMaxVerts_[5]  == 0) info[5*4+2]  = meshCounts_[5] / 10;   // 飞鸟: 10种独立mesh
    if (meshVarMaxVerts_[16] == 0) info[16*4+2] = meshCounts_[16] / 10;
    // 雪雹(t8)/鱼群(t6) 同构十变体合并mesh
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
    for (int i = 0; i < kMaxParticleTypes; i++) {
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
        // 稳定槽位: 槽复用 → 残留emitterAlive[id]计数清零登记
        // (uploadEmitterData消费; GPU侧出生/死亡同槽加减恒配平, 复用时旧计数
        // 属于已消亡配置, 不清零会让新发射器继承幽灵配额=莫名停发)
        pendingAliveReset_.push_back(id);
    } else {
        id = (int)emitters_.size();
        emitters_.push_back(config);
    }
    // 发射器ID被复用 → 撤销该ID的待清除脉冲 (防误杀新发射器的粒子)
    for (int &k : pendingKillEmitters_) {
        if (k == id)
            k = -1;
    }
    return id;
}

void ParticleSystem::removeEmitter(int id) {
    if (id >= 0 && id < (int)emitters_.size()) {
        // 火焰发射器销毁 → 无限寿命火焰粒子须随之消亡 (下一帧CS清除)
        if (emitters_[id].type == (int)ParticleType::Fire)
            pendingKillFire_ = true;
        // 鸟顶格30=无限寿命同理 — 销毁鸟发射器时清除鸟粒子(火焰同语义,
        // 防孤儿永生鸟; killTypeParticles排队清除, 存量鸟发射器按配额即时重发)
        if (emitters_[id].type == (int)ParticleType::Bird)
            killTypeParticles((int)ParticleType::Bird);
emitters_[id].type = -1; // 标记为无效(禁用Count当哨兵: 与动态类型17冲突)
        emitters_[id].emitRate = 0;
        emitterFreeList_.push_back(id);
    }
}

// 清除火焰粒子 (发射器销毁/隐藏) — 置标志, 下一帧物理CS执行
void ParticleSystem::killFireParticles() {
    pendingKillFire_ = true;
}

// 清除指定类型所有粒子 — 参数变更时旧参数粒子即时消亡, 新参数重发
// (水波15/雨7 无需清除: 水波无持久粒子, 雨是全屏程序化)
void ParticleSystem::killTypeParticles(int typeIdx) {
    // 动态类型合法(kill_type 经此路径)
    if (typeIdx < 0 || typeIdx >= kMaxParticleTypes) return;
    if (typeIdx == (int)ParticleType::Ripple || typeIdx == (int)ParticleType::Splash ||
        typeIdx == (int)ParticleType::Rain)
        return;
    {
        std::lock_guard<std::mutex> lk(killTypeMtx_);
        // 当前槽命中: 重置重发窗口(持续spawn的兜杀窗口延长)
        if (pendingKillType_ == typeIdx) {
            pendingKillRepeat_ = 3;
        } else {
            // 已排队同type: 重置其重发窗口; 否则队尾入队 — 连发多type
            // 不再互相覆盖(每帧消费一个type, 依次清场)
            bool queued = false;
            for (auto& k : pendingKillQueue_) {
                if (k.first == typeIdx) { k.second = 3; queued = true; break; }
            }
            if (!queued) pendingKillQueue_.push_back({typeIdx, 3});
        }
    }
    // 同步清spawn出生类型渲染位(该类全灭后不再参与渲染pass)
    luaSpawnTypeMask_ &= ~(1ull << typeIdx);
}

// 清除指定发射器所有存量粒子 — 面板删除slot时立刻清除该slot粒子显示
// (发射器移除只停发射; 已发射粒子会存活到自然消亡, 鱼/鸟等长寿命类型残留明显)
// 置pendingKillEmitters_空槽; 下一帧物理CS对extra.y=命中ID的粒子置life=0,
// 走统一死亡回收(写死态+入freeList+counter清账)。
void ParticleSystem::killEmitterParticles(const std::vector<int> &ids) {
    for (int id : ids) {
        if (id < 0)
            continue;
        bool already = false;
        for (int &k : pendingKillEmitters_) {
            if (k == id) { already = true; break; }
            if (k < 0) { k = id; already = true; break; }
        }
        // 64槽=emitterAlive槽位上界, 唯一id恒容纳
        // (语义见cs_physics uKillEmitters)
        (void)already;
    }
}

// === Lua精确出生staging / 标签击杀 / 生物网格信息 ===
int ParticleSystem::setLuaSpawnBatch(const std::vector<float>& items) {
    if (items.empty()) return 0;
    static constexpr int kItemFloats = 20;
    int n = (int)(items.size() / kItemFloats);
    int queued = 0, dropped = 0;
    // spawn_batch出生的类型并入渲染typeMask — typeMask按emitters构建,
    // 无emitter的出生类型不在掩码→渲染pass跳过="粒子在但不显示"。
    // 置位保持到killAll/killType。
    {
        int maskN = std::min(n, (int)items.size() / kItemFloats);
        for (int i = 0; i < maskN; i++) {
            int ty = (int)items[(size_t)i * kItemFloats + 8];
            if (ty >= 0 && ty < 64) luaSpawnTypeMask_ |= (1ull << ty);
        }
    }
    std::lock_guard<std::mutex> lk(luaSpawnMtx_);
    for (int i = 0; i < n; i += 2048) {
        int cnt = std::min(2048, n - i);
        // 排队上限16批(32768项): 防owner停滞无限堆积(调用方按负数感知丢弃)
        if ((int)luaSpawnPending_.size() >= 16) { dropped += cnt; continue; }
        LuaSpawnEntry e;
        e.items.assign(items.begin() + (size_t)i * kItemFloats,
                       items.begin() + (size_t)(i + cnt) * kItemFloats);
        luaSpawnPending_.push_back(std::move(e));
        queued += cnt;
    }
    return dropped ? -dropped : queued;
}

int ParticleSystem::snapshotBatch(const std::vector<float>& items,
                                  const std::vector<int>& clearTypes) {
    static constexpr int kItemFloats = 20;
    if (items.size() / kItemFloats > 2048) return 0;   // 快照必须单批原子
    // 快照type渲染掩码置位(同spawn) + 清staging/kill队列旧项 + 取消
    // kill重发 — 全部在锁内原子完成, 防旧快照项/旧kill与新快照交错
    {
        std::lock_guard<std::mutex> klk(luaKillMtx_);
        for (int ty : clearTypes) {
            if (ty < 0 || ty >= 64) continue;
            // 1. kill队列同type项剔除(tag kill会杀新快照块)
            luaKillPending_.erase(
                std::remove_if(luaKillPending_.begin(), luaKillPending_.end(),
                               [ty](const LuaKillTag& k) {
                                   return (int)k.type == ty;
                               }),
                luaKillPending_.end());
            // 2. kill_type重发取消(重发兜杀会误杀新快照块) — 当前槽+排队项
            // (锁序: luaKillMtx_→killTypeMtx_, 与消费端单锁无环)
            {
                std::lock_guard<std::mutex> klk2(killTypeMtx_);
                if (pendingKillType_ == ty) { pendingKillRepeat_ = 0; }
                pendingKillQueue_.erase(
                    std::remove_if(pendingKillQueue_.begin(),
                                   pendingKillQueue_.end(),
                                   [ty](const std::pair<int, int>& k) {
                                       return k.first == ty;
                                   }),
                    pendingKillQueue_.end());
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(luaSpawnMtx_);
        for (int ty : clearTypes) {
            if (ty < 0 || ty >= 64) continue;
            // 3. staging旧批同type项剔除(旧快照/普通项晚出生=残留)
            for (auto& ent : luaSpawnPending_) {
                if (ent.clearTypes.empty()) continue;   // 普通批fx等: 剔除同type项
                std::vector<float> keep;
                keep.reserve(ent.items.size());
                for (size_t i = 0; i + kItemFloats <= ent.items.size();
                     i += kItemFloats) {
                    if ((int)ent.items[i + 8] == ty) continue;
                    keep.insert(keep.end(), ent.items.begin() + i,
                                ent.items.begin() + i + kItemFloats);
                }
                // 快照批整体丢弃(被更新的快照取代, 清场由新批负责)
                ent.items.swap(keep);
            }
            // 旧快照批(含同clearType)整体移除
            luaSpawnPending_.erase(
                std::remove_if(luaSpawnPending_.begin(), luaSpawnPending_.end(),
                               [ty](const LuaSpawnEntry& e) {
                                   for (int ct : e.clearTypes)
                                       if (ct == ty) return true;
                                   return false;
                               }),
                luaSpawnPending_.end());
            luaSpawnTypeMask_ |= (1ull << ty);
        }
        // 4. 前插(优先消费, 下一Pass0b即生效)
        LuaSpawnEntry e;
        e.items = items;
        e.clearTypes = clearTypes;
        luaSpawnPending_.insert(luaSpawnPending_.begin(), std::move(e));
    }
    return (int)(items.size() / kItemFloats);
}

int ParticleSystem::killTagged(int type, uint32_t tag, uint32_t mask,
                               int exGen, float spawnSeq) {
    if (type < 0 || type >= kMaxParticleTypes) return 0;
    std::lock_guard<std::mutex> lk(luaKillMtx_);
    // 队列上限64: 每帧消费kLuaKillBatch条(480/s), 正常需求远低于此;
    // 溢出丢弃由返回0感知(调用方降级/重试)
    if (luaKillPending_.size() >= 64) return 0;
    // 重发3帧: 兜杀spawn出生落在窗口外的高位槽(窗口下帧才扩展)
    luaKillPending_.push_back({(float)type, (float)tag, (float)mask, 1.0f,
                                3, exGen & 0xFF, spawnSeq});
    return (int)luaKillPending_.size();
}

int ParticleSystem::moveTagged(int type, uint32_t tag, uint32_t mask,
                               float dx, float dy, float scale,
                               float px, float py, float sizeScale,
                               float spawnSeq) {
    if (type < 0 || type >= kMaxParticleTypes) return 0;
    std::lock_guard<std::mutex> lk(luaMoveMtx_);
    // 与kill同容量; 每帧消费4条(240/s); spawnSeq=出生批水位门栏
    if (luaMovePending_.size() >= 64) return 0;
    luaMovePending_.push_back({(float)type, (float)tag, (float)mask, 1.0f,
                                dx, dy, scale, px, py, sizeScale, spawnSeq});
    return (int)luaMovePending_.size();
}

int ParticleSystem::setStateBatch(const std::vector<float>& items) {
    if (items.empty() || items.size() % 12 != 0) return 0;
    std::lock_guard<std::mutex> lk(luaSetStateMtx_);
    // 队列上限16批: 每帧消费一批(2048条); 溢出整批丢弃由返回0感知
    if (luaSetStatePending_.size() >= 16) return 0;
    int n = (int)(items.size() / 12);
    if (n > 2048) n = 2048;
    luaSetStatePending_.push_back(std::vector<float>(
        items.begin(), items.begin() + (size_t)n * 12));
    return n;
}

ParticleSystem::BioGridInfo ParticleSystem::getBioGridInfo() const {
    BioGridInfo b;
    b.enabled = false;
    auto& reg = ParticleRegistry::instance();
    for (const auto& em : emitters_) {
        if (em.type < 0) continue;
        if (reg.behaviorOf(em.type) == (int)ParticleType::Fish) {
            b.enabled = true;
            break;
        }
    }
    for (int i = 0; i < 3; i++) {
        b.dim[i] = bioDim_[i];
        b.min[i] = bioDomMin_[i];
        b.max[i] = bioDomMax_[i];
        b.cell[i] = (bioDomMax_[i] - bioDomMin_[i]) /
                    std::max(bioDim_[i], 1.0f);
    }
    b.cellDiag = std::sqrt(b.cell[0] * b.cell[0] + b.cell[1] * b.cell[1] +
                           b.cell[2] * b.cell[2]);
    return b;
}

void ParticleSystem::clearEmitters() {
    // 含火焰发射器时, 无限寿命火焰粒子须随之消亡
    // 鸟顶格30=无限寿命同理 — 含鸟发射器时鸟粒子须随之消亡
    for (const auto& em : emitters_) {
        if (em.type == (int)ParticleType::Fire) pendingKillFire_ = true;
        if (em.type == (int)ParticleType::Bird)
            killTypeParticles((int)ParticleType::Bird);
    }
    emitters_.clear();
    emitterFreeList_.clear();
    // 稳定槽位: 槽位体系整体复位 — 冻结快照/待清计数随槽一起消亡
    lastLiveEmitter_.clear();
    pendingAliveReset_.clear();
}

void ParticleSystem::killAllParticles() {
    if (!gpu_) return;
    luaSpawnTypeMask_ = 0;   // 全灭清spawn出生渲染位
// 重建空闲列表: 所有粒子都可用
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->freeListSSBO);
// 逆序初始化, 与init()一致; 第一个分配的是索引0
    std::vector<uint32_t> freeIndices(maxParticles_);
    for (int i = 0; i < maxParticles_; i++) freeIndices[i] = maxParticles_ - 1 - i;
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                    maxParticles_ * sizeof(uint32_t), freeIndices.data());

// 重置计数器: freeCount=maxParticles, 其余清零(含头鱼槽[88..501])
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
    std::vector<uint32_t> counters(506, 0);
    counters[0] = (uint32_t)maxParticles_;
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                    counters.size() * sizeof(uint32_t), counters.data());

// 清零粒子数据 (life=0 → 死亡状态)
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    if (myClearBufferSubData) {
        // GPU端清零: 避免 CPU 分配+memset+上传 128MB 大块传输卡顿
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

    // 生物网格整块清零: 全粒子即灭 → 槽位(ids)+归属表(owner)全部归空。
    // 槽位id是粒子idx+1, 槽位复用时idx会被重新分配 → 不清零=幽灵槽位指向
    // 新生粒子(其首帧读到非零owner误认旧槽=错格迁移)。GPU端清零(含
    // bioOwnerN 8段表 40MB@1M池)。
    clearBioGridLocked();

    stats_.activeParticles = 0;
    stats_.emitAccumulator = 0;
    // 鍒囧浘/閲嶅缓鍚庣姝㈡部鐢ㄦ棫绱Н, 鍚﹀垯棣栧抚鎸?maxParticles 鎵撳厜
    for (auto& em : emitters_)
        em.emitAccumulator = 0.0f;
    fwEmitSoftStart_ = true;
    // 全池清零后无任何活粒子 → 窗口下限同步归零, 恢复按需扩窗
    csRangeFloor_ = 0;
    fwMaxLiveSlot_ = 0; // 窗口安全下限同步归零 (counters[81]/[82]已被上方全量重置覆盖)
    // 全灭(清空/切图/重开) → 烟花弹体会话上限同步回落
    s_fwMaxSize = 160.0f;
    // 渲染实例数同步归零 (否则下帧仍按旧值 draw 死槽)
    lastMeshAlive_ = 0;
    lastBbAlive_ = 0;
    lastHailAlive_ = 0;
    lastFishAlive_ = 0;
}

// === #2073/#9361: 生物网格整块清零(格槽ids+归属表owner) ===
// killAll(全粒子即灭)与维度跳变(旧owner索引按旧布局编码=错格)共用。
void ParticleSystem::clearBioGridLocked() {
    if (!gpu_ || !gpu_->bioGridSSBO) return;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->bioGridSSBO);
    // 格槽段=262144格×32B(格数守恒上限), 归属表段=maxParticles×8槽×4B
    const GLsizeiptr bioTotal = 64 * 64 * 64 * (GLsizeiptr)32
                              + (GLsizeiptr)maxParticles_ * 4 * 8;
    if (myClearBufferSubData) {
        static const uint32_t zeroB = 0;
        myClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, 0, bioTotal,
                             GL_RED_INTEGER, GL_UNSIGNED_INT, &zeroB);
    } else {
        std::vector<uint8_t> zeroBio((size_t)bioTotal, 0);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, zeroBio.size(), zeroBio.data());
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

// === #2073/#9361: 鱼群取景域+生物网格维度计算(每帧bio上传前, GL线程) ===
// ①内置鱼群(type=Fish槽)且发射位置=全图(0)/全屏(5)在场 → 网格x/y域收紧
//   到±RT×0.94、z域收紧到±min(RT_W,RT_H)×0.94(域盒三轴随图片/屏幕比例,
//   原env±15%margin的x/y域越出图片+固定z域在横向小图时z>x域=旋转视角
//   纵深主导反转)。出生钳制(cs_emit)/目标域(f1)/网格划分同源。
// ②维度xy按域长宽比、z=min(nx,ny)(#9361); 总格数守恒≤64³=262144(SSBO
//   不扩容): k=cbrt(262144/max(a,1/a)), nx=k·max(a,1), ny=k·max(1/a,1),
//   取整溢出同缩; k下限24(nAx邻域扫描17格上限/边缘带5格语义安全);
//   z域尺寸=min(W,H)×0.94配合z=min格数 → 格深=格宽(格子近似立方)。
// ③维度跳变 → clearBioGridLocked(布局编码变化); 域min/max微变不清零
//   (布局不变, 下一帧迁移自愈)。鱼出生后emit域钳制即按新域。
void ParticleSystem::computeFishDomain() {
    bool fullFish = false;
    for (const auto& em : emitters_) {
        if (em.type != (int)ParticleType::Fish) continue;   // 仅内置鱼群槽
        if (em.emitPositionMode == 0 || em.emitPositionMode == 5) {
            fullFish = true;
            break;
        }
    }
    float mn[3] = {env_.boundMinX, env_.boundMinY, env_.boundMinZ};
    float mx[3] = {env_.boundMaxX, env_.boundMaxY, env_.boundMaxZ};
    if (fullFish) {
        // 域x/y=±0.56×RT — persp中位内缩补偿+半条出界裕量: 相机1:1平面
        // 在域z最近端(persp(zMax)=1), z<zMax投影内缩 → 域缘取1.12倍
        // (风主钦定"半条红鲤出图片/屏幕"且复检"不够"加大): 域缘鱼
        // z=zMax投影0.56W出界60px≈红鲤半条+(全长~85px), z中位出界38px,
        // z=−zMax内缩贴边 — 出界量随深度梯度。巡航带由f1目标域0.455
        // 系数钳在±0.5W(贴边), 出界主体=过冲/域缘鱼。整条出界仅z深
        // 过冲+贴域缘的罕见瞬态(越域回返拉回)。
        const float hx = screenW_ * 0.56f, hy = screenH_ * 0.56f;
        mn[0] = std::max(mn[0], -hx); mx[0] = std::min(mx[0], hx);
        mn[1] = std::max(mn[1], -hy); mx[1] = std::min(mx[1], hy);
        // z域=min(W,H)全幅 — 域盒三轴随图片/屏幕比例(风主#9361复检:
        // 原env固定±500/±800不随图缩放, 横向小图时z域(1000px)>x域
        // (940px)>y域(627px), 旋转视角鱼群纵深主导=观感y>x反转);
        // 配合nz=min(nx,ny)格数, 格深=格宽=格子近似立方
        // #9936/#9938: 鱼世界系z=0即3D水面平面(水面xy+z水深, 锚90°) —
        // 旧对称域[-hz,+hz]半群z<0悬在水面上方(斜视角实测50/100条出水);
        // z域改为水下深度带[8%·hz, hz](近水面8%留波峰穿越裕量)
        const float hz = std::min(screenW_, screenH_) * 0.50f;
        mn[2] = std::max(mn[2], hz * 0.08f); mx[2] = std::min(mx[2], hz);
        // === #9951 海洋斜视域扩展 — 深度带上移补偿 ===
        // 鱼屏位=py·ce+pz·|se|(b3视补偿链同源, 锚90°): 深度带z>0把鱼整体
        // 推上屏(最多|se|·zMax≈207px@tV0.2) — 对称±0.56·RT域(Δ=0俯视
        // 设计)在斜视下图底水带几何不可达: 可达屏y下限≈ce·(-hy)+|se|·zMin
        // ≈-275, 图底带[-352,-275]永远无鱼(风主: 鼠标驱离完全无法把鱼赶
        // 到图底海洋)。按倾斜水面鱼发射器扩y域: 覆盖可见水域屏y
        // [水顶线, 图底]×全深度带[zMin,zMax]的投影盒。
        float yLoE = 0.0f, yHiE = 0.0f;
        bool yExt = false;
        const float hhY = screenH_ * 0.5f;
        const float margY = hhY * 0.12f;   // 与0.56(=1.12×hh)出界裕量同源
        const float scrTopY = (waterMaskActive_ && waterMaskRes_ >= 8)
                            ? (0.5f - waterSpanTop_) * screenH_ : hhY;
        for (const auto& em : emitters_) {
            if (em.type != (int)ParticleType::Fish) continue;
            if (em.closeupStatic > 0.5f) continue;   // 特写展台静态, 域无关
            const float wf = computeEmitterWaterFish(em.posX, em.posY,
                                                     em.sizeX, em.sizeY);
            if (wf < 0.5f) continue;
            float tV = std::clamp(em.viewAngle, 0.0f, 1.0f);
            if (std::fabs(tV - 0.5f) < 0.001f) tV = 0.0f; // 未动滑条=俯视(同b3)
            const float angV = (tV < 0.5f)
                ? (1.5708f * (1.0f - tV * 2.0f))
                : (-1.5708f * ((tV - 0.5f) * 2.0f));
            const float dVc = angV - 1.5708f;          // 鱼=环绕相机(b3同源)
            const float aSe = std::fabs(std::sinf(dVc));
            if (aSe < 1e-4f) continue;                 // 无倾斜: 旧域已覆盖
            const float aCe = std::max(std::fabs(std::cosf(dVc)), 0.15f);
            // 屏y=py·ce−pz·se(se<0) → py=(屏y−pz·|se|)/ce
            float loE = (-hhY - margY - aSe * mx[2]) / aCe;
            float hiE = (scrTopY + margY - aSe * mn[2]) / aCe;
            // 近侧视(ce→0)域爆炸防御: |py|≤2.2·hh(0.15钳=shader vCeC同源)
            loE = std::max(loE, -2.2f * hhY);
            hiE = std::min(hiE, 2.2f * hhY);
            if (!yExt || loE < yLoE) yLoE = loE;
            if (!yExt || hiE > yHiE) yHiE = hiE;
            yExt = true;
        }
        if (yExt) {
            mn[1] = std::min(mn[1], yLoE);   // 下探扩出env界(图底水带可达)
            mx[1] = std::min(mx[1], yHiE);   // 上界收到水顶线(省死格)
        }
    }
    fishCamBack_ = fullFish ? mx[2] : 0.0f;   // 1:1平面推至收紧后域z最近端
    // #9361 维度
    const float wDom = std::max(mx[0] - mn[0], 1.0f);
    const float hDom = std::max(mx[1] - mn[1], 1.0f);
    const float aspect = wDom / hDom;
    const float amax = std::max(aspect, 1.0f / aspect);
    float k = std::cbrt(262144.0f / amax);
    k = std::clamp(k, 24.0f, 64.0f);
    float nx = std::round(k * std::max(aspect, 1.0f));
    float ny = std::round(k * std::max(1.0f / aspect, 1.0f));
    float nz = std::min(nx, ny);
    double total = (double)nx * (double)ny * (double)nz;   // 取整溢出防御
    if (total > 262144.0) {
        const float shrink = (float)(262144.0 / total);
        const float c3 = std::cbrt(shrink);
        nx = std::max(std::floor(nx * c3), 24.0f);
        ny = std::max(std::floor(ny * c3), 24.0f);
        nz = std::min(nx, ny);
    }
    const bool dimChanged = (int)nx != (int)bioDim_[0]
                         || (int)ny != (int)bioDim_[1]
                         || (int)nz != (int)bioDim_[2];
    bioDim_[0] = nx; bioDim_[1] = ny; bioDim_[2] = nz;
    bioDomMin_[0] = mn[0]; bioDomMin_[1] = mn[1]; bioDomMin_[2] = mn[2];
    bioDomMax_[0] = mx[0]; bioDomMax_[1] = mx[1]; bioDomMax_[2] = mx[2];
    if (dimChanged) clearBioGridLocked();
}

int ParticleSystem::recommendedCapacity() const {
// 按发射器峰值估算; 烟花爆炸子粒子远大于「烟花个数」配额
    long long need = 8192;
    for (const auto& em : emitters_) {
        if (em.type < 0) continue;
        int n = std::max(em.maxParticles, 1);
        if (em.type == (int)ParticleType::Firework) {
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
// — 统一为"仅空槽填充"
void ParticleSystem::fillDefaultTypeVfx() {
    // 动态类型槽也填默认(getDefaultVfx default分支; 注册后由
    // uploadEmitterData 按行为域写槽覆盖)
    for (int i = 0; i < kMaxParticleTypes; i++) {
        if (typeVfx_[i][3] >= 0.5f) continue; // 已初始化
        float a, b, c;
        getDefaultVfx((ParticleType)i, a, b, c);
        typeVfx_[i][0] = a; typeVfx_[i][1] = b; typeVfx_[i][2] = c;
        typeVfx_[i][3] = (i == (int)ParticleType::Lightning)
            ? getDefaultVfxD(ParticleType::Lightning)   // 闪电: w=递归深度
            : getDefaultParams((ParticleType)i).sizeBase;
    }
}


// ── 发射器水面范围判定 ──
// 判定优先级:
//   1) 水面线框mask(Ripple slot)激活 → 锚点+发射域5×5采样, 任一点在水内=水面鱼
//      (锚点单点判定扩展为发射域采样 — mode0全图发射锚点=屏心,
//       锚点可能在框外但发射域覆盖水面线框, 鱼会出生/游进水内必须限制;
//       锚点在框外的小域mode4发射器若不触水→9/25点全岸→不限制)
//   2) 无线框但GL水波sim激活 → 图片显示矩形=水面 (全图水波语义)
//   3) 都没有 → 非水面鱼 (无折射/不变暗/不强制俯视/无mask限制)
// 自uploadEmitterData内lambda抽取为私有方法(诊断dumpFishDiagnostics
// 复用同源实现, 避免判定逻辑双份漂移)。
// 采样统一图片矩形域(中心+disp+旋转, 与shader同源); 样本**贴边钳入**
// 图片矩形再采样(图外发射域→最近图边采样=该发射域是否触达图片水域, 与
// cs_physics waterAt3贴边求值同哲学) — 逆风侧穿越线必触水域=水面鱼。
float ParticleSystem::computeEmitterWaterFish(float posX, float posY, float halfW, float halfH) const {
    // 世界域尺寸(渲染路径把screenW_覆写成RT尺寸, 发射器坐标是世界域)
    const float ewW = (float)(worldW_ > 0 ? worldW_ : screenW_);
    const float ewH = (float)(worldH_ > 0 ? worldH_ : screenH_);
    if (ewW < 1.0f || ewH < 1.0f) return 0.0f;
    // 图片显示矩形(桌面系y下): 中心(centerX,centerY)+disp — mask纹理域
    // (uvLocal与非uvLocal统一: RT=图矩形, 中心/disp恒有效单一来源)
    const float hwImg = waterMaskDispW_ * 0.5f, hhImg = waterMaskDispH_ * 0.5f;
    // 单点采样: frag坐标(y向下) → 水内1 / 岸或域外0 / 无mask体系-1
    // 优先图片矩形域(center/disp桌面像素系+旋转); 退化矩形(disp<8px)
    // 回退世界全域映射(mask=全屏语义)
    const bool imgRectOk = (waterMaskDispW_ >= 8.0f && waterMaskDispH_ >= 8.0f);
    auto maskSample = [&](float fx, float fy) -> int {
        if (waterMaskActive_ && waterMaskRes_ >= 8 && !waterMaskCpu_.empty()) {
            float u, v;
            if (imgRectOk) {
                // 图片局部坐标(含旋转) + 贴边钳入矩形(图外发射域采样最近图边)
                float dx = fx - waterMaskCenterX_, dy = fy - waterMaskCenterY_;
                float lx = waterMaskCosR_ * dx + waterMaskSinR_ * dy;
                float ly = -waterMaskSinR_ * dx + waterMaskCosR_ * dy;
                lx = std::clamp(lx, -hwImg, hwImg);
                ly = std::clamp(ly, -hhImg, hhImg);
                u = lx / (2.0f * hwImg) + 0.5f;
                v = ly / (2.0f * hhImg) + 0.5f;
            } else {
                // 旧uvLocal世界全域语义(mask矩形=全屏)
                u = fx / std::max(ewW, 1.0f);
                v = fy / std::max(ewH, 1.0f);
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
    // 锚点+发射域5×5采样 (halfW/H=发射域半宽高; 全图发射域=屏幕 → 角点=屏4角;
    // 图外域贴边钳到图边=近图边采样, 见函数头注记)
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
}

void ParticleSystem::uploadEmitterData() {
    if (!gpu_ || emitters_.empty()) return;

// 构建发射器GPU数据 (每个发射器 14*vec4=224字节)
    // 结构: posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone, windEnv,
    //       lightParams, anisoParams, normalWind, emitShift, viewParams
    // ⚠ GLSL端 struct EmitterGPU 必须与本文严格一致 (14×vec4; 勿加占位成员!)
    // 稳定槽位映射 — 死槽(type<0)上传"冻结占位记录"而非跳过,
    // GPU数组下标恒==CPU emitters_下标。粒子extra.y(出生槽位)终身有效:
    // 参数读取(大小/视角/vfx)/配额计数emitterAlive(出生+1死亡-1同槽)/kill脉冲
    // (CPU id==GPU index)全部键稳定。"活列表压缩序"下任何发射器增删都令后续
    // 发射器GPU序移位 → 永生鱼读错发射器=参数跳变疯狂抖动 + 配额泄漏 + 清场失效。
    // 占位=死槽最后一次活配置快照(优雅降级: 存量粒子继续读到原参数), emitRate=0。
    struct EmitterGPUData {
        float posShape[4];     // xyz=center, w=shape
        float sizeDir[4];      // xyz=size, w=alpha
        float velParams[4];    // x=effMaxP(发射CS), y=vfxB(发光), z=vfxC(鼠标吸引), w=vfxA(翅膀频率) — 昆虫per-emitter
        float typeParams[4];   // x=type, y=texIdx, z=hue, w=lightness
        float lifeParams[4];   // x=lifeBase, y=lifeVar, z=sizeBase, w=sizeVar
        float emitParams[4];   // x=emitThisFrame, y=speedBase, z=speedVar, w=vfxF(昆虫飞行速度倍率/火焰喷射方向角)
        float extraParams[4];  // x=rotSpeed(飞鸟=emitPositionMode), y=windFactor, z=锁变体, w=typeBase
        float dirCone[4];      // xyz=dir, w=coneAngleRad
        float windEnv[4];      // per-emitter 风: x=windBaseX, y=windBaseY, z=windTurbulence, w=pad
        float lightParams[4];  // per-emitter 光照: x=roll, y=pitch, z=strength, w=ambientCoef
        float anisoParams[4];  // per-emitter 各向异性: x=R, y=G, z=B, w=strength
        float normalWind[4];   // per-emitter 法线+风: x=normalMapOn, y=normalStrength, z=breeze, w=airwave
        float emitShift[4];    // 一次性平移增量: xy=shift, 已有粒子GPU端pos+=shift后CPU清零
        float viewParams[4];   // x=视角(0俯视~0.5平视~1仰视, per-emitter),
                               // y=水面鱼标志(发射器锚点在水面范围→折射/俯视/变暗),
                               // z=水面线y(发射器中心y, FS变暗深度用), w=预留
    };

    std::vector<EmitterGPUData> gpuEmitters;
    float totalEmit = 0;
    bool burstConsumed = false; // GPU burst本帧是否已消费(循环尾置0)
const float emitBoost = particleEmitBoost(); // 微风1..16 / 低音6..32, 取大
    const bool emitBoosting = emitBoost > 1.001f;

    // 重置 per-type 像素碰撞标志 (由 emitter 循环中按需置 1)
    memset(typePixelCollision_, 0, sizeof(typePixelCollision_));
    // 重置 per-type 星尘开关
    memset(typeStardust_, 0, sizeof(typeStardust_));

    anyWaterFish_ = false; // 每帧重算水面鱼存在标志

    bool sawFireworkEmitter = false; // 无烟花发射器→s_fwMaxSize回落重渐进

    const int emSlotCount = (int)emitters_.size();
    if ((int)lastLiveEmitter_.size() < emSlotCount)
        lastLiveEmitter_.resize(emSlotCount);
    for (int ei = 0; ei < emSlotCount; ++ei) {
        const bool dead = emitters_[ei].type < 0;
        EmitterConfig emLocal;
        if (dead) {
            emLocal = lastLiveEmitter_[ei];
            if (emLocal.type < 0) { // 从未活过的槽(防御; freelist只含曾活槽)
                gpuEmitters.push_back(EmitterGPUData{});
                continue;
            }
            emLocal.emitRate = 0.0f; // 占位不发射 (emitParams.x=0)
        } else {
            emLocal = emitters_[ei];
        }
        EmitterConfig& em = emLocal;

        TypeParams tp = getDefaultParams((ParticleType)em.type);

// 覆盖参数 (gravity不再受override → 统一9.8常量)
        if (em.windFactorOverride >= 0) tp.windFactor = em.windFactorOverride;
        if (em.sizeOverride >= 0) tp.sizeBase = em.sizeOverride;
        if (em.sizeVariance >= 0) tp.sizeVariance = em.sizeVariance; // 按物种体长派生的方差
        if (em.lifeOverride >= 0) tp.lifeBase = em.lifeOverride;

        // 发射率保真 — 落叶/花瓣/纸片/云雾/
        // 烟雾/火星(含流星全部变体)实际发射率=「发射率(/秒)」参数值, 任何情况
        // (微风/低音/任意发射率档位)都不加速 (流星豁免语义推广到全部
        // 飘落类, 参照流星"参数0.3/秒=实际0.3/秒"的守恒标准); 蒲公英等其余类型
        // 保留微风/低音加速(仅发射率≥1时生效)。配额满时拒发(流星同款
        // 最大粒子数量控制, 见下方effMaxP)。
        const bool emitFidelity =
            em.type == (int)ParticleType::Leaf || em.type == (int)ParticleType::Petal ||
            em.type == (int)ParticleType::Paper || em.type == (int)ParticleType::CloudMist ||
            em.type == (int)ParticleType::Smoke || em.type == (int)ParticleType::Spark;
        // typeBoost只加速发射率(见下方emitExpected), 不膨胀配额;
        // 保真类完全豁免boost(否则"实际发射率≠参数")
        const float typeBoost =
            (emitBoosting && isWindEmitBoostType((ParticleType)em.type) && !emitFidelity && em.emitRate >= 1.0f)
                ? emitBoost : 1.0f;
        // 「最大粒子数」=活粒子数硬上限, 参照流星的最大
        // 粒子数量控制 — 流星(sv8) 0.3/s×1.8s稳态0.54颗≪配额20, 恒不触顶, 故流星
        // 的发射率保真(参数0.3/s=实际0.3/s)与存量≤20两者天然兼得; 配额满时cs_emit
        // 的emMax门拒发(流星拉高发射率同样被压, 即流星语义)。
        // 保真类不扩配额(扩至ceil(rate×life)+1会使实际存量远超面板值),
        // 发射率保真保留泊松薄化+
        // boost豁免(上方typeBoost), 仅在配额未满时生效。
        const int effMaxP = std::max(em.maxParticles, 1);

        EmitterGPUData g = {};
        // 鱼与昆虫/渲染同原生语义 pos.xy=屏幕/z=纵深, 全链无特殊轴
        // (不交换y↔z)
        g.posShape[0] = em.posX; g.posShape[1] = em.posY; g.posShape[2] = em.posZ;
        g.sizeDir[0] = em.sizeX; g.sizeDir[1] = em.sizeY; g.sizeDir[2] = em.sizeZ;
        g.posShape[3] = (float)em.shape;
        g.sizeDir[3] = em.colorAlpha; // alpha浼犻€佸埌Emit CS鐨剆izeDir.w
        g.velParams[0] = (float)effMaxP; // 每发射器活跃上限 (Emit CS)
        g.typeParams[0] = (float)em.type;
// textureIndex: emitter中存储的是相对变体索引(0=第一种, 1=第二种..)
// tp.textureIndex是该类型的atlas基地址(如TEX_PETAL_BASE=10)
// 绝对槽位 = 基地址 + 相对索引; 变体10-15映射动态域(72-77与
// 其他类型内置槽冲突 — 见particle_textures.h variantAtlasSlot)
        g.typeParams[1] = (float)(em.textureIndex >= 0
            ? variantAtlasSlot(tp.textureIndex, em.textureIndex)
            : tp.textureIndex);
// 每种类型的默认颜色(hue/sat/lightness) → 树叶/花瓣外走经典色表
        float defHue = 90.0f, defSat = 0.5f, defLit = 0.5f;
        if (em.type == (int)ParticleType::Leaf) {
            defHue = 90.0f; defSat = 0.70f; defLit = 0.45f;
        } else if (em.type == (int)ParticleType::Petal) {
            defHue = 340.0f; defSat = 0.80f; defLit = 0.70f;
        } else {
            getParticleClassicColor((ParticleType)em.type, defHue, defSat, defLit);
        }
        // textureIndex<0(随机) 或 colorHue<0(关闭自定义颜色) → 使用贴图自带颜色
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

// 本帧发射数量 = 泊松薄化 (随机时间间隔, 禁固定间隔):
//   整数部分 floor(rate*dt) 必发 + 小数部分作为本帧独立伯努利概率
//   → 每帧期望恰=rate*dt, 平均间隔=1/rate (0.1/s=平均10秒1颗, 间隔指数分布随机)
//   ⚠ 禁用跨帧累加器: 跨帧携带小数再伯努利会使实际间隔∝√(2/rate·dt),
//     发射率<1时远快于参数值
// 全图水波/旧水花 不发射GPU粒子 (高度场另算; emitRate仅驱动落点频率)
        const bool fullscreenWater = (em.type == (int)ParticleType::Ripple || em.type == (int)ParticleType::Splash);
        const bool isFirework = (em.type == (int)ParticleType::Firework);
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
        // 未注册动态类型的发射器禁发 — 启动窗口期(sidecar/面板
        // 先于扩展register_type)getDefaultParams回退TypeParams{}(texIdx=0),
        // 出生即错槽错模且life顶格=永不消失。保GPU槽位稳定只冻结发射, 注册
        // 后下帧自动开闸。
        if (em.type >= (int)ParticleType::Count &&
            !ParticleRegistry::instance().getTypeMeta(em.type)) {
            emitThisFrame = 0;
            emitFrac = 0.0f;
        }
        em.emitAccumulator = 0.0f; // 泊松薄化不再使用累加器 (字段保留兼容存档)
// 烟花: 弹体数走会话上限(与UI「大小」无关); 「大小」→爆星寿命系数→typePhysics.w
        if (isFirework) {
            if (!dead) sawFireworkEmitter = true; // 死槽占位不算活烟花发射器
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
        // GPU鱼群burst — CPU只调度本帧发射数量(本就是CPU职责),
        // 出生采样/水域rejection/初速全部由cs_emit GPU单源执行
        // (单源保证出生与水域判定同步); waitMask场景等
        // 水面mask就绪帧才消费(burst必经水域采样, 杜绝屏外/岸上出生)
        // 扩展到动态鱼类行为域6(鱼缸) + variantDomainCount>0出生门开
        // 才消费(门未开时cs_emit拒生=burst白吞, 保留pending下帧重试)
        bool fishLikeBurst =
            em.type == (int)ParticleType::Fish ||
            ((int)em.type >= (int)ParticleType::Count &&
             ParticleRegistry::instance().behaviorOf((int)em.type) == 6);
        // 场景水面mask在路上
        // (waterMaskExpected_)但未激活 → 冻结鱼类出生(常规发射+burst): GPU侧
        // 出生水域rejection仅mask激活后生效, 防止启动窗口sidecar发射器恢复
        // 早于mask同步造成鱼在发射域全域乱生。mask激活帧
        // 自动开闸(与未注册冻结同构, 存档零影响); 无水域场景主线程不置
        // expected=无mask语义立即消费。
        const bool maskWaitBirth =
            fishLikeBurst &&
            waterMaskExpected_.load(std::memory_order_relaxed) && !waterMaskActive_;
        if (maskWaitBirth) emitThisFrame = 0;
        if (!dead && fishLikeBurst && gpuBurstPending_ > 0 && !maskWaitBirth &&
            ParticleRegistry::instance().variantDomainCount((int)em.type) > 0 &&
            (!gpuBurstWaitMask_ || waterMaskActive_)) {
            int burstN = std::min(gpuBurstPending_, std::max(em.maxParticles, 1));
            if (emitThisFrame < burstN) emitThisFrame = burstN;
            burstConsumed = true;
        }
        g.emitParams[0] = (float)emitThisFrame;
        g.emitParams[1] = (em.speedOverride >= 0.0f) ? em.speedOverride : tp.speedBase;
        g.emitParams[2] = tp.speedVariance;
        // emitParams.w 复用 — 昆虫=飞行速度倍率vfxF(1=原生, 0~3);
        // 火焰=喷射方向vfxE(角度0~360°, 0=上,90=右,顺时针); 其余类型暂未使用
        if (em.type == (int)ParticleType::Fire)
            g.emitParams[3] = em.vfxE;
        else
            g.emitParams[3] = em.vfxF;

        // 昆虫per-emitter特效参数: velParams.yzw = vfxB(发光)/vfxC(鼠标吸引)/vfxA(翅膀频率)
        // 发射CS用velParams.x(上限), yzw空闲 → 复用透传, VS/物理CS按粒子extra.y(发射器索引)取
        g.velParams[1] = em.vfxB;
        g.velParams[2] = em.vfxC;
        g.velParams[3] = em.vfxA;

        // 动态鱼类别(行为域6)同Fish转发emitPositionMode(CS出生模式消费)
        bool fishLikeEm = (em.type == (int)ParticleType::Bird ||
                           em.type == (int)ParticleType::Insect ||
                           em.type == (int)ParticleType::Fish ||
                           ((int)em.type >= (int)ParticleType::Count &&
                            ParticleRegistry::instance().behaviorOf((int)em.type) == 6));
        g.extraParams[0] = fishLikeEm
                               ? (float)em.emitPositionMode
                               : tp.rotationSpeed;
        g.extraParams[1] = tp.windFactor;
        g.extraParams[2] = (em.textureIndex >= 0) ? 1.0f : 0.0f; // 锁定纹理变体标志
g.extraParams[3] = (float)tp.textureIndex; // 该类型的atlas基础索引(typeBase), 供shader计算变体

// 特效参数 → 每类型表 (渲染/物理读取)
// w = 实时大小 (供烟/雪VS立即响应「大小」滑条, 不等粒子重用)
// 动态类型(≥Count)写行为域槽(registry behaviorOf查表) —
// shader消费经uBehaviorAlias重映射到行为域, 与此对齐
// 死槽占位不聚合per-type表 — 冻结值会覆盖同类型活发射器
        int ti = (int)em.type;
        if (!dead && ti >= 0 && ti < kMaxParticleTypes) {
            int tiEff = (ti >= (int)ParticleType::Count)
                          ? ParticleRegistry::instance().behaviorOf(ti) : ti;
            ti = tiEff;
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
            // 雪雹vfxD=自发光强度 (FS hv3/hv5/陨石发光分支按此缩放, 0.6默认)
            if (ti == (int)ParticleType::SnowHail)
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

        // per-emitter 风场: 面板值已由applyEmitterPose每帧写入emitter;
        // windBaseX/Y/Turbulence使用NaN哨兵(NAN=未设置→0)。禁止数值哨兵(-1):
        // windEnv[0]/[1]=面板风力×风向向量,
        // [0]/[1]不写入→GPU emWindBase恒0→全部类型粒子面板风力/风向完全无效
        // (雪雹t8只有这条通用风路→完全无风感)
        g.windEnv[0] = std::isnan(em.windBaseX) ? 0.0f : em.windBaseX;
        g.windEnv[1] = std::isnan(em.windBaseY) ? 0.0f : em.windBaseY;
        g.windEnv[2] = std::isnan(em.windTurbulence) ? 0.0f : em.windTurbulence;
        // windEnv.w 按类型复用 (鱼群/雪雹无星尘语义):
        //   鱼群(t6)   = 群游间距类型物理标定恒1.0(强制1.0防旧存档残留值隐形生效,
        //                CS消费已同步移除编队紧凑度)
        //   雪雹(t8) = vfxF 旋转翻滚倍率(恒1.0标定)
        //   叶族(0-3) = emitPositionMode 转发 — cs_emit反推块读真实发射位置
        //               模式(盒几何推断对RPC/扩展emitters.add自建发射器不可靠,
        //               其盒不走applyEmitterPose可为任意几何)。昆虫星尘消费有
        //               type==16门控/d3星尘分支, 叶族写入互不干扰; mode0=w=0与
        //               现状pad一致零回归
        //   其他类型   = 星尘开关
        if (em.type == (int)ParticleType::Fish)
            g.windEnv[3] = 1.0f; // 编队紧凑度已标定恒1.0
        else if (em.type == (int)ParticleType::SnowHail)
            g.windEnv[3] = 1.0f; // 旋转翻滚已标定恒1.0,
                                 // 防旧存档vfxF残留值隐形生效(面板已无可调项)
        else {
            // 行为域判定(与shader uBehaviorAlias重映射同源: 内置=自身,
            // 动态类型=注册behavior) — 叶族0-3含动态别名
            int bevL = ParticleRegistry::instance().behaviorOf((int)em.type);
            if ((int)ParticleType::Leaf <= bevL &&
                bevL <= (int)ParticleType::Paper)
                g.windEnv[3] = (float)em.emitPositionMode; // 叶族出生区域模式转发
            else
                g.windEnv[3] = em.stardustEnabled ? 1.0f : 0.0f; // w=星尘开关 (昆虫per-emitter, CS读取)
        }

        // per-emitter 光照/各向异性/法线+风系数 (昆虫多发射器不再互串)
        g.lightParams[0] = em.lightDirRoll;
        g.lightParams[1] = em.lightDirPitch;
        g.lightParams[2] = em.lightDirStr;
        g.lightParams[3] = em.envAmbientCoef;
        g.anisoParams[0] = em.anisoR;
        g.anisoParams[1] = em.anisoG;
        g.anisoParams[2] = em.anisoB;
        // anisoParams.w=strength必须打包 — 不上传则GPU端strength恒0,
        // per-emitter各向异性全链失效。
        g.anisoParams[3] = em.anisoStrength;
        // normalWind[4]同理必须逐项打包 — 漏写GPU恒读栈值/0: 法线贴图开关无效 +
        // 云雾/烟雾(t11/12)per-emitter微风/声浪系数失效(vs_type_deform
        // 从SSBO读z/w)。
        g.normalWind[0] = em.normalMapEnabled ? 1.0f : 0.0f;
        g.normalWind[1] = em.normalStrength;
        g.normalWind[2] = em.breezeScale;
        g.normalWind[3] = em.airwaveScale;
        // 一次性平移增量 (十字星拖动/位置滑条变化) — GPU应用后CPU清零
        g.emitShift[0] = em.shiftX;
        g.emitShift[1] = em.shiftY;
        // 鱼群: emitShift.z 复用 = 水波透视强度(vfxE, 上小下大/水下扭曲幅度)
        // (z=固定位置发射器VS透视; w=雪雹vfxE坠速倍率, CS消费;
        //  鱼群独立透视vfxE已停用, 复用水波透视参数)
        g.emitShift[2] = 0.0f;
        // 坠落速度已标定 — 雪雹vfxE强制1.0,
        // 防旧存档残留值隐形生效(面板已无可调项); flake坠速走质量物理不受此槽影响
        g.emitShift[3] = (em.type == (int)ParticleType::SnowHail) ? 1.0f : 0.0f;
        // per-emitter 视角 + 水面鱼标志:
        //   x=视角(鱼群水面鱼在VS强制俯视, 其余类型用户滑条per-slot值)
        //   y=水面鱼(发射器锚点在水面范围→折射/俯视/变暗, 仅鱼群消费)
        //   z=水面线y(发射器中心y, FS水下变暗深度渐变)
        // 水面鱼判定通用化到鱼行为域(behaviorOf==6,
        // 覆盖所有注册为behavior=6的动态类型, 禁特化具体类型id) — 动态鱼
        // viewParams.y=1后折射/俯视/暗度/FS扭曲链自动生效(shader端type经
        // uBehaviorAlias已重映射域6, 渲染链零改动)。VS渲染透视(fishWaterF单一
        // 门)与本判定同源。
        const bool fishWaterType =
            (em.type == (int)ParticleType::Fish ||
             ((int)em.type >= (int)ParticleType::Count &&
              ParticleRegistry::instance().behaviorOf((int)em.type) == 6));
        const float waterFish = (!dead && fishWaterType)
            ? computeEmitterWaterFish(em.posX, em.posY, em.sizeX, em.sizeY) : 0.0f;
        if (waterFish > 0.5f) anyWaterFish_ = true; // 本帧存在水面鱼 (诊断/聚合)
        g.viewParams[0] = em.viewAngle;
        g.viewParams[1] = waterFish;
        g.viewParams[2] = em.posY;
        // w=特写静态展台标志 — 特写API(vfxF=0静态展示)专用, 生产恒0:
        // cs_emit vfxF8钳制读windEnv.w, 而CPU对SnowHail强制windEnv[3]=1.0
        // → 钳制不生效, 特写mesh陨石全速弹道飞行=拖尾火星与岩体分离残骸拼图
        g.viewParams[3] = em.closeupStatic;
        // 稳定槽位: shift清零作用于真身(防下帧重复平移);
        // 快照在清零后保存(冻结占位不重复施加平移脉冲)。
        if (!dead) {
            emitters_[ei].shiftX = 0.0f; // 本帧已打包进GPU数据, 立即清零防下帧重复平移
            emitters_[ei].shiftY = 0.0f;
            em.shiftX = 0.0f; em.shiftY = 0.0f;
            lastLiveEmitter_[ei] = emitters_[ei];
        } else {
            g.emitShift[0] = 0.0f; // 占位防御: 快照shift恒0, 双保险
            g.emitShift[1] = 0.0f;
        }

        gpuEmitters.push_back(g);
        totalEmit += emitThisFrame;
    }
    fwEmitSoftStart_ = false;
    // GPU burst一次性消费(burstConsumed在鱼群发射器调度处置位)
    if (burstConsumed) gpuBurstPending_ = 0;
    // 无烟花发射器→s_fwMaxSize回落160, 重开烟花重新渐进。
    // 有→按活跃时间+20/s成长(每帧累加, 非仅发射帧): 1发/s下与「每发+20」节奏等效,
    // 高发射率时上限20/s不再加速。
    // ⚠ 成长必须按每帧累加(非仅emitThisFrame>0的帧):
    //   仅发射帧+20*emitDt时1发/s有效成长仅~0.33/s → bombSize长期<250 →
    //   普通末期crackle门(cs_physics bombSize>250, 对齐原版fireworks.js)永不触发。
    if (sawFireworkEmitter) {
        float gdt = env_.deltaTime;
        if (gdt < 0.0f) gdt = 0.0f;
        if (gdt > 1.0f / 30.0f) gdt = 1.0f / 30.0f;
        s_fwMaxSize = std::min(350.0f, s_fwMaxSize + 20.0f * gdt);
    } else {
        s_fwMaxSize = 160.0f;
    }

    stats_.emitAccumulator = (int)totalEmit;

    // 上传发射器数据 (上限64个, 与预分配缓冲区匹配)
    // 稳定槽位: 记录数=数组槽位数(含死槽占位), GPU下标==CPU下标
    int emitCount = (int)gpuEmitters.size();
    if (emitCount > 64) emitCount = 64;
    emitterWindCount_ = emitCount; // physics CS per-emitter 风场有效上界
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->emitterSSBO);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                    emitCount * sizeof(EmitterGPUData),
                    gpuEmitters.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    // 稳定槽位: 槽复用 → 残留emitterAlive计数清零 (GPU计数器布局:
    // [0]=freeCount [1]=aliveCount [2+id]=emitterAlive[id], 与cs_physics一致)。
    // 在本帧任何dispatch前写, 无竞态; 旧槽存量粒子后续死亡递减有old==0守卫。
    if (!pendingAliveReset_.empty() && gpu_->counterSSBO) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
        for (int id : pendingAliveReset_) {
            if (id >= 0 && id < 64) {
                const uint32_t zero = 0;
                glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                                (2 + id) * sizeof(uint32_t),
                                sizeof(zero), &zero);
            }
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        pendingAliveReset_.clear();
    }
}

void ParticleSystem::update(float dt) {
    if (!initialized_ || !gpu_) return;
    // 慢帧探针: dispatch序列(含帧末回读同步)>200ms即打印 —
    // 出图后卡死监控 (warmup缺位时驱动SASS JIT会在这里爆~2s冻结)
    auto updClock0 = std::chrono::steady_clock::now();
    // 首帧分段计时(一次性, 每系统一次) — 出鱼关键路径构成定位
    // (区分defrag/phys懒载/emit/compact/回读各占多少)
    const bool tFirst = !firstFrameTimed_;
    auto tMs = [&]() {
        return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - updClock0)
            .count();
    };
    auto tTag = [&](const char* tag) {
        if (tFirst) dbgPrint("[updT] %s %.0fms\n", tag, tMs());
    };

// 固定容量: 禁用运行时动态扩/缩(否则拉高后池永久变大, 帧率不回降)
    // ensureCapacity(recommendedCapacity());

    env_.deltaTime = dt;
    env_.time += dt;

// 雨落地复用type14/15 dens: 无独立水花/水波发射器时也要有默认VFX
    fillDefaultTypeVfx(); // 统一兜底: 未初始化槽位填权威默认值 (getDefaultVfx/Params)

    ensureUBO();
    uploadEmitterData();
    // #2073/#9361: 鱼域收紧+网格维度计算(emit/physics上传共用单源;
    // 维度跳变清零bio grid)。emit可独立于physics dispatch执行,
    // 必须先于两者计算。
    computeFishDomain();

    // ---- per-variant参数SSBO 懒创建 + 脏标记上传(物理/发射/渲染全消费方前置) ----
    ensureVariantSSBO();
    if (variantSSBO_ && variantDirty_.exchange(false))
        uploadVariantParamsGL();

    // ---- emit UBO 提前到所有dispatch之前上传 —
    // physics dispatch提交之后的首个buffer操作会承担驱动deferred验证
    // (秒级阻塞), dispatch之前则零成本。语义等价: emitUBO
    // 只需在emit dispatch前就绪。
    {
        int totalEmitPre = stats_.emitAccumulator; // uploadEmitterData已更新
        (void)totalEmitPre; // 无条件预上传(32B orphan零同步), totalEmit=0时无人消费
        struct EmitUBOPre {
            uint32_t emitterCount, maxParticles, aliveLimit, timeSeed;
            float elapsedTime;
        } emitUBOPre;
        // 稳定槽位: uEmitterCount=上传记录数(含死槽占位, 与emitterWindCount_
        // 同源) — cs_emit按GPU下标选槽(==CPU数组下标), 死槽emitParams.x=0自然零发射。
        // (若按活发射器计数会与SSBO压缩序耦合, 增删后下标错位=参数/配额错乱)
        {
            int recN = (int)emitters_.size();
            if (recN > 64) recN = 64;
            emitUBOPre.emitterCount = (uint32_t)recN;
        }
        emitUBOPre.maxParticles = (uint32_t)maxParticles_;
        uint32_t aliveLimitPre = 0;
        for (auto& em : emitters_) {
            if (em.type < 0) continue;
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

    // ---- Pass 0: freeList 重建 + 窗口安全下限收集 (详见cs_defrag.glsl) ----
    // 上一帧 emit/physics 已 barrier 完成 = 粒子数据静态快照: CPU清零
    // freeCount/maxLiveSlot[81]/liveCount[82] → defrag CS 扫描窗口:
    //   ①死槽(预算内低索引)入栈 ②maxLiveSlot=窗口内最大活/待回收索引 ③liveCount=真活数
    // liveCount替代伪active计数(防窗口反馈假平衡), maxLiveSlot作窗口回落硬下限,
    //   uDefragBudget低索引聚集(分配不再散布全窗, 窗口随粒子消亡自然回落)。
    tTag("pre-defrag");
    if (gpu_->defragProgram && csRangeFloor_ > 0) {
        glUseProgram(gpu_->defragProgram);
        uint32_t zeros[2] = {0, 0};
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, zeros);              // freeCount
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 81 * sizeof(uint32_t),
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

    // ---- Pass 0b: Lua精确批出生 (defrag重建freeList后/物理前) ----
    // 消费staging队列一批/帧(2048项): SubData→dispatch→count清零由本批重写。
    // 出生即入池: 同帧物理可处理(b1p钉住分支当帧claim生物格)。
    // 快照批(clearTypes非空): 先cs_lua_clear逐type清场(死态+orphan标记→
    // 同帧physics的b1_recycle统一回收bio槽/配额/freeList)再出生 —
    // 同帧原子"清+写", 渲染层数据纯函数快照。
    {
        LuaSpawnEntry entry;
        {
            std::lock_guard<std::mutex> lk(luaSpawnMtx_);
            if (!luaSpawnPending_.empty()) {
                entry = std::move(luaSpawnPending_.front());
                luaSpawnPending_.erase(luaSpawnPending_.begin());
                luaSpawnConsumed_++;   // 水位: move脉冲消费的门栏
            }
        }
        if (!entry.clearTypes.empty() && gpu_->luaClearProgram) {
            glUseProgram(gpu_->luaClearProgram);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
            GLint lcLoc = myGetUniformLocation(gpu_->luaClearProgram,
                                               "uMaxParticles");
            if (lcLoc >= 0) myUniform1i(lcLoc, maxParticles_);
            for (int ct : entry.clearTypes) {
                GLint ctLoc = myGetUniformLocation(gpu_->luaClearProgram,
                                                   "uClearType");
                if (ctLoc >= 0) myUniform1i(ctLoc, ct);
                int clearGroups = (maxParticles_ + 63) / 64;
                myDispatchCompute(clearGroups, 1, 1);
                myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            }
            glUseProgram(0);
        }
        const std::vector<float>& batch = entry.items;
        if (!batch.empty() && gpu_->luaSpawnProgram && gpu_->luaSpawnSSBO) {
            int cnt = (int)(batch.size() / 20);
            if (cnt > 2048) cnt = 2048;
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->luaSpawnSSBO);
            uint32_t hdr[4] = {(uint32_t)cnt, 0, 0, 0};
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 16, hdr);
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, 16,
                            (GLsizeiptr)cnt * 80, batch.data());
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

            glUseProgram(gpu_->luaSpawnProgram);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gpu_->freeListSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gpu_->counterSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 17, gpu_->luaSpawnSSBO);
            if (variantSSBO_) {
                myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 13, variantSSBO_);
                uploadTypeUniforms(gpu_->luaSpawnProgram);
            }
            GLint lsLoc;
            lsLoc = myGetUniformLocation(gpu_->luaSpawnProgram, "uMaxParticles");
            if (lsLoc >= 0) myUniform1i(lsLoc, maxParticles_);
            lsLoc = myGetUniformLocation(gpu_->luaSpawnProgram, "uPhysRange");
            if (lsLoc >= 0) myUniform1i(lsLoc, std::max(csRangeFloor_, 512));
            lsLoc = myGetUniformLocation(gpu_->luaSpawnProgram, "uTimeSeedLS");
            if (lsLoc >= 0)
                myUniform1ui(lsLoc,
                             (GLuint)(env_.time * 1000.0) ^ 0x9E3779B9u);
            // 图片内容矩形 — 钉住粒子出生锚点基准(与b1p消费同源)
            lsLoc = myGetUniformLocation(gpu_->luaSpawnProgram, "uImgContent");
            if (lsLoc >= 0) myUniform4fv(lsLoc, 1, imgContentRect_);
            // RT尺寸 — 钉住粒子出生尺寸直接消费式(显示∝图片高, 首帧即对)
            lsLoc = myGetUniformLocation(gpu_->luaSpawnProgram, "uScreenRT");
            if (lsLoc >= 0) {
                const float srt[4] = {(float)screenW_, (float)screenH_,
                                      0.0f, 0.0f};
                myUniform4fv(lsLoc, 1, srt);
            }
            int lsGroups = (cnt + 63) / 64;
            myDispatchCompute(lsGroups, 1, 1);
            myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            glUseProgram(0);
        }
    }

    // ---- Pass 0c: Lua活粒子属性批更新 (set_state, 出生后/物理前) ----
    // 消费staging一批/帧(2048条): SubData→全池扫描dispatch→命中窄写。
    // 同帧物理按新pin/bio语义运行(钉住↔休眠切换即占格/让格)。
    {
        std::vector<float> batch;
        {
            std::lock_guard<std::mutex> lk(luaSetStateMtx_);
            if (!luaSetStatePending_.empty()) {
                batch = std::move(luaSetStatePending_.front());
                luaSetStatePending_.erase(luaSetStatePending_.begin());
            }
        }
        if (!batch.empty() && gpu_->luaSetStateProgram && gpu_->luaSetStateSSBO) {
            int cnt = (int)(batch.size() / 12);
            if (cnt > 2048) cnt = 2048;
            if (cnt > 0) {
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->luaSetStateSSBO);
                uint32_t hdr[4] = {(uint32_t)cnt, 0, 0, 0};
                glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 16, hdr);
                glBufferSubData(GL_SHADER_STORAGE_BUFFER, 16,
                                (GLsizeiptr)cnt * 48, batch.data());
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

                glUseProgram(gpu_->luaSetStateProgram);
                myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
                myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 18, gpu_->luaSetStateSSBO);
                if (variantSSBO_) {
                    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 13, variantSSBO_);
                    uploadTypeUniforms(gpu_->luaSetStateProgram);
                }
                GLint ssLoc =
                    myGetUniformLocation(gpu_->luaSetStateProgram, "uMaxParticles");
                if (ssLoc >= 0) myUniform1i(ssLoc, maxParticles_);
                int ssGroups = (maxParticles_ + 63) / 64;
                myDispatchCompute(ssGroups, 1, 1);
                myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
                glUseProgram(0);
            }
        }
    }

    // ---- Pass 1: 物理步进 ----
    // phys懒加载后, 不走warmup的路径(--test-particle-gl e2e
    // 在主循环前退出, 两条warmup调用均未执行)physicsProgram恒0 → glUseProgram(0)
    // + dispatch 静默no-op = e2e物理测试在"无物理"下运行(鱼静止/鼠标交互
    // 失效假FAIL)。update()首帧自愈懒加载; 失败则跳过本帧物理(发射/渲染不受累)。
    tTag("post-defrag");
    if (!gpu_->physicsProgram) {
        gpu_->physicsProgram =
            glShaderCache::buildProgramCS("particle_physics", kCS_Physics());
        dbgPrint("[particles] physics程序update懒加载: prog=%d\n",
                 (int)gpu_->physicsProgram);
        tTag("phys-load");
    }
    if (!gpu_->physicsProgram) return;
    glUseProgram(gpu_->physicsProgram);

    EnvUBO envUBO;

    // 全局面板风消灭 — uWindBase恒0 (越界/无归属粒子回退=无风;
    // 正常粒子走per-emitter emitters[em].windEnv)。粒子面板无全局风参数
    envUBO.windBase[0] = 0.0f;
    envUBO.windBase[1] = 0.0f;
    envUBO.windBase[2] = 0.0f;
    envUBO.windBase[3] = 0.0f;
    envUBO.windParams[0] = env_.windScale;
    envUBO.windParams[1] = env_.windTimeScale;
    envUBO.windParams[2] = env_.time;
envUBO.windParams[3] = env_.viewScale; // 图片缩放比 → CS 绕pivot变换粒子
    envUBO.viewScale2[0] = env_.viewScaleY; // RT高比例(y分量独立跟随)
    // 图片内容矩形(居中世界系) — b1p锚点绝对定位/spawn写锚同源
    envUBO.imgContent[0] = imgContentRect_[0];
    envUBO.imgContent[1] = imgContentRect_[1];
    envUBO.imgContent[2] = imgContentRect_[2];
    envUBO.imgContent[3] = imgContentRect_[3];
    // RT尺寸 — b1p尺寸锚消费(显示∝图片高, 与格距同源)
    envUBO.screenRT[0] = (float)screenW_;
    envUBO.screenRT[1] = (float)screenH_;
    envUBO.screenRT[2] = 0.0f;
    envUBO.screenRT[3] = 0.0f;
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
    // 窗口上界也严格按maxParticles累加, 不随boost膨胀
    for (const auto& em : emitters_) {
        if (em.type < 0) continue;
        emCap += std::max(em.maxParticles, 0);
    }
    int alive = std::max(stats_.activeParticles, 0);
    // 窗口公式: computed(计数×2) 只是量级估计 — 活粒子"索引"可远超 alive×2
    // (freeList随机序分配散布全窗)。fwMaxLiveSlot_(defrag帧首收集的
    // 最大活/待回收索引 ∪ emit新分配索引, post-emit回读)作硬下限 — 窗口永不
    // 低于任何活/待回收/新分配粒子的索引(否则渐进回落切活粒子: 冻结壳配额
    // 泄漏=停止发射, 冻结群随窗口摆动整批隐现=同步频闪)。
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
    // uCollision2.w: 已废弃的全局像素碰撞开关, 现为 per-type (uTypePixelCollision)
    // 保留为"任一类型启用"标志, 仅供诊断/调试参考 (shader不再读取此值做碰撞判断)
    bool anyPixelCollision = false;
    for (int i = 0; i < kMaxParticleTypes; i++) { if (typePixelCollision_[i] > 0.5f) { anyPixelCollision = true; break; } }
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
        if (em.type < 0) continue;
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
// 鱼: bounce槽位空闲 → 复用透传per-type vfxC(鱼鼠标吸引走per-emitter力块, 此表不消费)
            if (i == (int)ParticleType::Fish && typeVfx_[i][3] >= 0.5f)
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
            if ((i == (int)ParticleType::SnowHail || i == (int)ParticleType::Rain)) {
                float fallSpd = tp.speedBase;
                for (auto& em : emitters_) {
                    if ((int)em.type != i) continue;
                    if (em.speedOverride >= 0.0f) fallSpd = em.speedOverride;
                }
                envUBO.typePhysics[i*4+3] = fallSpd;
            }
            // (type5=飞鸟, 飞行由专用CS块驱动; 无萤火虫vfxA传参)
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
            // 飞行速度倍率 vfxF → uTypeBuoyancy[4].z (typeBuoyancy[19], per-type回退:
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
        // 飞鸟(5): vfxA(扇翅频率Hz) → typeBuoyancy[5]=uTypeBuoyancy[1].y (CS物理回退槽);
        // per-emitter vfxA 由 emitters[].velParams.w 直读 (无归属时回退此槽)
        if (i == (int)ParticleType::Bird){
            envUBO.typeBuoyancy[i] = std::clamp(typeVfx_[i][0], 0.0f, 30.0f);
        }
    }
    // 烟雾(升腾系): 传「升腾速度」vfxC→typeBuoyancy[12]=uTypeBuoyancy[3].x,「扩散速度」vfxB→typeBuoyancy[13]=uTypeBuoyancy[3].y
    // 放循环外: typeBuoyancy[13]会被 i==13 迭代清零, 若循环内设置会被覆盖
    {
        int smokeI = (int)ParticleType::Smoke;
        envUBO.typeBuoyancy[smokeI]   = std::clamp(typeVfx_[smokeI][2], 0.0f, 10.0f); // vfxC升腾速度(0~10)
        envUBO.typeBuoyancy[smokeI+1] = std::clamp(typeVfx_[smokeI][1], 0.0f, 3.0f); // vfxB扩散速度
    }
    // 火焰: 「火焰强度」vfxA(0~1.5) → typeBuoyancy[10]=uTypeBuoyancy[2].z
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
    // uMouse.z 传「归一化激活度」(符号=操作极性, 幅度=动态调制: cooldown/长按渐变),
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
    // 鼠标吸引/驱离影响半径倍率 (主系统1.0; FS全屏粒子2.0)
    // yzw未用补零 — envUBO为栈变量无整体memset, 防垃圾值
    envUBO.mouseRadiusScale[0] = env_.mouseRadiusScale;
    envUBO.mouseRadiusScale[1] = envUBO.mouseRadiusScale[2] = envUBO.mouseRadiusScale[3] = 0.0f;
    // uMouse调试覆盖 — 激活时四分量取覆盖值(z绕过mouseInside门控,
    // w与真实散开冲量取大), 每次update消耗1帧, 耗尽恢复真实鼠标。
    {
        MouseDebugOverride md;
        if (particleConsumeMouseDebug(md)) {
            // 翻转显示下调试覆盖同轴镜像 — 注入值按"视觉位置"
            // 语义换算到未镜像世界域(真实鼠标同款处理, 见particle_ui env构建)
            if (env_.mouseFlipH)
                md.x = 2.0f * env_.mouseFlipAxisWorldX - md.x;
            envUBO.mouseInteract[0] = md.x;
            envUBO.mouseInteract[1] = md.y;
            envUBO.mouseInteract[2] = md.attract;
            envUBO.mouseInteract[3] = std::max(envUBO.mouseInteract[3], md.scatter);
        }
    }
// 散开冲量衰减 (CPU端每帧×0.85)
    env_.scatterImpulse *= 0.92f;
    if (env_.scatterImpulse < 0.01f) env_.scatterImpulse = 0.0f;

    // 更新预创建UBO (避免每帧alloc/free)
    // glBufferSubData→glBufferData(orphan重分配) — subData对
    // in-use buffer隐式同步等待GPU排空, 主循环无vsync全速空转时GPU队列积压
    // 数百帧, 首帧粒子update的首次subData会承担全部积压=秒级卡死。
    // orphan由驱动重分配存储+延迟回收旧存储, CPU零等待, 每帧UBO上传语义不变。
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
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, gpu_->slotEpochSSBO); // 安全环抢epoch
        // per-emitter 风场 (emitterSSBO binding=3, 与 cs_emit 共用;
        // physics端只读 windEnv 分量, 粒子 extra.y = emitter索引)
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);
        // 生物粒子空间网格 (binding=15): 域=鱼域收紧值(#2073, 全图/全屏
        // 内置鱼群在场=x/y收紧到RT×0.94); 无鱼发射器时uBioGrid.x=0全路径
        // 旁路(零回归)。计数器[83..85]帧首清零供本帧统计。
        if (gpu_->bioGridSSBO) {
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 15, gpu_->bioGridSSBO);
            bool anyFishBio = false;
            auto& regBio = ParticleRegistry::instance();
            for (const auto& em : emitters_) {
                if (em.type < 0) continue;
                if (regBio.behaviorOf(em.type) == (int)ParticleType::Fish) {
                    anyFishBio = true;
                    break;
                }
            }
            // (#2073/#9361: 域/维度已在update开头computeFishDomain单源计算)
            GLint bgLoc = myGetUniformLocation(gpu_->physicsProgram, "uBioGrid");
            if (bgLoc >= 0 && myUniform4fv) {
                // z=悬殊体长倍率(邻居体长≥2×自身=小鱼逃离/大鱼可捕食
                // — 取2.0); w=eatScale捕食判定
                // 距离=威胁体长×w, 0.35保证<威胁感知半径(4格clamp)无死亡盲区
                float bgParam[4] = {anyFishBio ? 1.0f : 0.0f, 1.0f, 2.0f, 0.35f};
                myUniform4fv(bgLoc, 1, bgParam);
            }
            GLint bgMinLoc = myGetUniformLocation(gpu_->physicsProgram, "uBioGridMin");
            GLint bgMaxLoc = myGetUniformLocation(gpu_->physicsProgram, "uBioGridMax");
            if (bgMinLoc >= 0 && myUniform3f)
                myUniform3f(bgMinLoc, bioDomMin_[0], bioDomMin_[1], bioDomMin_[2]);
            if (bgMaxLoc >= 0 && myUniform3f)
                myUniform3f(bgMaxLoc, bioDomMax_[0], bioDomMax_[1], bioDomMax_[2]);
            GLint bgDimLoc = myGetUniformLocation(gpu_->physicsProgram, "uBioDim");
            if (bgDimLoc >= 0 && myUniform3f)
                myUniform3f(bgDimLoc, bioDim_[0], bioDim_[1], bioDim_[2]);
            if (anyFishBio) {
                uint32_t bioZeros[4] = {0, 0, 0, 0};   // [83-85]计数+[86]slotsPeak
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
                glBufferSubData(GL_SHADER_STORAGE_BUFFER, 83 * sizeof(uint32_t),
                                sizeof(bioZeros), bioZeros);
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            }
        }
        {
            GLint wcLoc = myGetUniformLocation(gpu_->physicsProgram, "uEmitterWindCount");
            if (wcLoc >= 0) myUniform1i(wcLoc, emitterWindCount_);
        }
        // per-variant Shader参数(binding=13; 纸片per-variant飘落物理)
        // uTexBase[64]/uBehaviorAlias公共上传(动态类型数据驱动)
        if (variantSSBO_) {
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 13, variantSSBO_);
            uploadTypeUniforms(gpu_->physicsProgram);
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

        // 水面线框mask → CS (鱼群活动域限制, TEXTURE7; 鱼群出生rejection在emit端)
        bindWaterMaskUniforms(gpu_->physicsProgram, 7);

        // 海洋3D对齐 → 物理CS (#2100: waterAt3Scr图外=岸; #9888: 水面交互物理)
        // A=(enable,camH,k,cPx相机距离px); B=(horizonV,fovV,aspect,波高m);
        // C=粒子域px→图片UV仿射(与VS同源) — oceanSurfPx水面投影线消费
        {
            GLint oaLocP = myGetUniformLocation(gpu_->physicsProgram,
                                                "uOceanAlignA");
            if (oaLocP >= 0) myUniform4fv(oaLocP, 1, oceanAlignA_);
            GLint oaLocB = myGetUniformLocation(gpu_->physicsProgram,
                                                "uOceanAlignB");
            if (oaLocB >= 0) myUniform4fv(oaLocB, 1, oceanAlignB_);
            GLint oaLocC = myGetUniformLocation(gpu_->physicsProgram,
                                                "uOceanAlignC");
            if (oaLocC >= 0) myUniform4fv(oaLocC, 1, oceanAlignC_);
            // #9964 浮叶随波漂移: d=(云风向xy, 峰波相速m/s, 0) — c2消费
            GLint oaLocD = myGetUniformLocation(gpu_->physicsProgram,
                                                "uOceanAlignD");
            if (oaLocD >= 0) myUniform4fv(oaLocD, 1, oceanAlignD_);
            // 视角滑条全局回退值 — c2海洋块视投影(无归属粒子回退,
            // mesh家族A/billboard角度与VS同源; sortProgram同款上传)
            GLint vaLocP = myGetUniformLocation(gpu_->physicsProgram,
                                                "uViewAngle");
            if (vaLocP >= 0) myUniform1f(vaLocP, viewAngle_);
        }
        // #9888 水面事件SSBO (binding=16): 帧首清零count(物理CS原子append,
        // render()回读); 浮叶随波起伏采样GL水波高度场(TEXTURE9, R=height)
        if (gpu_->waterEventsSSBO) {
            const uint32_t weZero[4] = {};
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->waterEventsSSBO);
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(weZero), weZero);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 16, gpu_->waterEventsSSBO);
        }
        {
            const bool rActPhy = rippleSimReady_ && queryRippleActive();
            glActiveTexture(GL_TEXTURE0 + 9);
            if (rActPhy) glBindTexture(GL_TEXTURE_2D, rippleTex_[rippleRead_]);
            else glBindTexture(GL_TEXTURE_2D, 0);
            GLint hfLoc = myGetUniformLocation(gpu_->physicsProgram, "uRippleHFPhy");
            if (hfLoc >= 0) myUniform1i(hfLoc, 9);
            GLint hfoLoc = myGetUniformLocation(gpu_->physicsProgram, "uRippleHFOn");
            if (hfoLoc >= 0) myUniform1f(hfoLoc, rActPhy ? 1.0f : 0.0f);
            glActiveTexture(GL_TEXTURE0);
        }

        // per-type 像素碰撞标志 (替代全局 uCollision2.w)
        {
            GLint pcLoc = myGetUniformLocation(gpu_->physicsProgram, "uTypePixelCollision[0]");
            if (pcLoc >= 0) {
                // 打包为 16 个 vec4 (4 types per vec4; 64类型)
                float packed[16][4] = {};
                for (int i = 0; i < kMaxParticleTypes; i++) {
                    int row = i / 4, col = i % 4;
                    if (row < 16) packed[row][col] = typePixelCollision_[i];
                }
                myUniform4fv(pcLoc, 16, &packed[0][0]);
            }
        }

        int numGroups = (csRange + 63) / 64;

        // 设置uMaxParticlesPhys — fwAllocChild需要粒子池真实大小做边界检查
        // (csRange/uFrameParams.y在昆虫场景下被缩小, 不能用于freeCount边界)
        GLint mpLoc = myGetUniformLocation(gpu_->physicsProgram, "uMaxParticlesPhys");
        if (mpLoc >= 0) myUniform1i(mpLoc, maxParticles_);
        // 清除火焰粒子 (发射器销毁/隐藏 → 无限寿命火焰消亡)
        GLint kfLoc = myGetUniformLocation(gpu_->physicsProgram, "uKillFire");
        if (kfLoc >= 0) myUniform1i(kfLoc, pendingKillFire_ ? 1 : 0);
        pendingKillFire_ = false; // 本帧已消费
        // 清除指定类型粒子 (参数变更 → 即时重发射)
        // 队列: 当前槽空闲时出队一个type(带重发窗口) — 连发多kill_type
        // 依次清场, 不互相覆盖(俄罗斯方块restart叠层根因修复)
        if (pendingKillType_ < 0) {
            std::lock_guard<std::mutex> lk(killTypeMtx_);
            if (!pendingKillQueue_.empty()) {
                pendingKillType_ = pendingKillQueue_.front().first;
                pendingKillRepeat_ = pendingKillQueue_.front().second;
                pendingKillQueue_.erase(pendingKillQueue_.begin());
            }
        }
        GLint ktLoc = myGetUniformLocation(gpu_->physicsProgram, "uKillType");
        if (ktLoc >= 0) myUniform1i(ktLoc, pendingKillType_);
        // killType(烟花)参数变更即时重发 — 本帧烟花粒子全灭。残留fwSfx
        // 事件(上次同步消费后的同帧尾差/未消费积累)在dispatch前清零丢弃;
        // 命令序: 清零→physics杀粒子(不再产生新事件), 无合法事件丢失。
        // 否则改参数瞬间残留boom/crackle被当帧同步读消费 = 突兀爆响。
        if (pendingKillType_ == (int)ParticleType::Firework && gpu_->counterSSBO) {
            uint32_t zeros[4] = {0, 0, 0, 0};
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, 66 * sizeof(uint32_t),
                            sizeof(zeros), zeros);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        }
        // 仅在phys dispatch实际执行时消费(physDeferred启动收尾帧跳过
        // dispatch → 保留到下帧, 与uKillEmitters同语义); 重发帧兜杀
        // spawn出生落在窗口外高位槽。
        if (!physDeferred_) {
            if (pendingKillRepeat_ > 1) {
                pendingKillRepeat_--;     // 重发帧: 窗口扩展后兜杀高位槽
            } else {
                pendingKillType_ = -1;    // 本帧已消费(或重发次数用尽)
            }
        }
        // 清除指定发射器存量粒子 (面板删除slot → 立刻清除该slot粒子显示)
        {
            GLint keLoc = myGetUniformLocation(gpu_->physicsProgram, "uKillEmitters[0]");
            if (keLoc >= 0 && myUniform1iv) {
                int keArr[kMaxKillEmitters];
                bool kePending = false;
                for (int i = 0; i < kMaxKillEmitters; i++) {
                    keArr[i] = pendingKillEmitters_[i];
                    if (keArr[i] >= 0) kePending = true;
                }
                myUniform1iv(keLoc, kMaxKillEmitters, keArr);
                // 仅在phys dispatch实际执行时消费; physDeferred帧(启动收尾)
                // 跳过dispatch → 保留到下帧 (删除操作发生在启动收尾后, 兜底正确性)
                if (!physDeferred_ && kePending) {
                    for (int &k : pendingKillEmitters_)
                        k = -1;
                }
            } else {
                // program无此uniform(旧缓存shader?) → 直接丢弃防永久滞留
                for (int &k : pendingKillEmitters_)
                    k = -1;
            }
        }
        // Lua标签击杀脉冲批量(每帧最多kLuaKillBatch=8条连续填充,
        // [i].w>0.5=有效, 首个w<0.5即止); 消费时repeat>1的条目排尾重发
        // (兜杀窗口外高位槽, 不阻塞新鲜kill — 批量8槽下重发与新鲜并容)
        {
            float killTag[8][4] = {};
            int nKill = 0;
            {
                std::lock_guard<std::mutex> lk(luaKillMtx_);
                std::vector<LuaKillTag> repush;   // 帧后回队=跨帧重发
                while (nKill < kLuaKillBatch && !luaKillPending_.empty()) {
                    const LuaKillTag k = luaKillPending_.front();
                    // 水位门栏: 队头spawnSeq>已消费出生批数→保留到下帧
                    // (关联出生批尚未消费, 先行kill会杀旧代空窗闪烁);
                    // physDeferred帧不dispatch同样保留。
                    if (physDeferred_
                        || k.spawnSeq > (float)luaSpawnConsumed_ + 0.5f)
                        break;
                    luaKillPending_.erase(luaKillPending_.begin());
                    // 重发仅在队列空闲时(机会主义)+跨帧: 高频消行场景
                    // 需求可达~6条/帧, 无条件×3重发会挤占批量容量反致
                    // 丢弃; 同帧重复消费无意义(状态未变)。
                    // 窗口覆盖(keep emitter配额)下单帧命中已足够。
                    if (k.repeat > 1 && luaKillPending_.empty())
                        repush.push_back(
                            {(float)k.type, (float)k.tag, (float)k.mask,
                             1.0f, k.repeat - 1, k.exGen, k.spawnSeq});
                    killTag[nKill][0] = k.type;
                    killTag[nKill][1] = k.tag;
                    killTag[nKill][2] = k.mask;
                    // w=1+排除代/256: shader解析(floor((w-1)*256+0.5)),
                    // 排除代∈[0,15]时gen位等于该代的命中块跳过(换血
                    // 不误杀紧随出生的新代); 255(无排除)解析>15.5=全杀
                    killTag[nKill][3] =
                        1.0f + (float)(k.exGen & 0xFF) / 256.0f;
                    nKill++;
                }
                for (const auto& rk : repush)
                    luaKillPending_.push_back(rk);
            }
            GLint ltLoc2 = myGetUniformLocation(gpu_->physicsProgram, "uLuaKillTag");
            if (ltLoc2 >= 0 && myUniform4fv)
                myUniform4fv(ltLoc2, 8, (const float*)killTag);
            // move_tagged脉冲批量(4槽×3vec4, 每帧drain 4条=240/s):
            // [i*3+0]=(type,tag,mask,enable) [i*3+1]=(dx,dy,scale,pivotX)
            // [i*3+2]=(pivotY,sizeScale,0,0); 首个[i*3].w<=0.5即止(shader同序)。
            // 水位门栏: 队头条目spawnSeq>已消费出生批数→保留到下帧
            // (其关联出生批尚未消费, 先行move会no-op=出生落旧位错位);
            // physDeferred帧不dispatch同样保留。
            {
                float moveTag[48] = {};
                int nMove = 0;
                {
                    std::lock_guard<std::mutex> lk(luaMoveMtx_);
                    while (nMove < 4 && !luaMovePending_.empty()) {
                        const LuaMoveTag& m = luaMovePending_.front();
                        if (physDeferred_
                            || m.spawnSeq > (float)luaSpawnConsumed_ + 0.5f)
                            break;
                        float* dst = moveTag + nMove * 12;
                        dst[0] = m.type;  dst[1] = m.tag;
                        dst[2] = m.mask;  dst[3] = m.enable;
                        dst[4] = m.dx;    dst[5] = m.dy;
                        dst[6] = m.scale; dst[7] = m.px;
                        dst[8] = m.py;    dst[9] = m.sizeScale;
                        luaMovePending_.erase(luaMovePending_.begin());
                        nMove++;
                    }
                }
                GLint mvLoc = myGetUniformLocation(gpu_->physicsProgram, "uLuaMove");
                if (mvLoc >= 0 && myUniform4fv)
                    myUniform4fv(mvLoc, 12, moveTag);
            }
        }

        // physDeferred(收尾job首帧先出窗口) — 跳过phys dispatch,
        // UBO/绑定/uniform照常(零成本); 仅启动收尾几秒内使用, 期间kill脉冲
        // 恒零(applySettingsList的killAll走renderToPixels直清, 非本处flag)
        if (!physDeferred_) {
            tTag("pre-phys-dispatch");
            myDispatchCompute(numGroups, 1, 1);
            myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            tTag("post-phys-dispatch");
        }
    }

    // ---- Pass 2: 粒子发射 ----
    // emit CS JIT仅~4ms(warmup prePhys已预热), 无需defer;
    // 出生由GPU cs_emit单源(单源保证出生与水域判定同步)
    if (totalEmit > 0) {
        glUseProgram(gpu_->emitProgram);

        GLuint emitBlockIdx = myGetUniformBlockIndex(gpu_->emitProgram, "EmitUniform");
        if (emitBlockIdx != GL_INVALID_INDEX) {
            // UBO内容已在update开头预上传(dispatch之前的buffer操作
            // 不触发驱动deferred验证) — 此处只做绑定+uniform+dispatch
            myUniformBlockBinding(gpu_->emitProgram, emitBlockIdx, 0);
            myBindBufferBase(GL_UNIFORM_BUFFER, 0, emitUBO_);

            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gpu_->freeListSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gpu_->counterSSBO);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, gpu_->slotEpochSSBO);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);
            // 生物网格: 出生满格拒绝 (域与physics同源env bounds)
            if (gpu_->bioGridSSBO) {
                myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 15, gpu_->bioGridSSBO);
                bool anyFishEm = false;
                auto& regEm = ParticleRegistry::instance();
                for (const auto& em : emitters_) {
                    if (em.type < 0) continue;
                    if (regEm.behaviorOf(em.type) == (int)ParticleType::Fish) {
                        anyFishEm = true;
                        break;
                    }
                }
                GLint bgLocE = myGetUniformLocation(gpu_->emitProgram, "uBioGrid");
                if (bgLocE >= 0 && myUniform4fv) {
                    // z=悬殊槽位倍率(与physics端同源; emit端仅消费x门控)
                    float bgParamE[4] = {anyFishEm ? 1.0f : 0.0f, 1.0f, 2.0f, 0.35f};
                    myUniform4fv(bgLocE, 1, bgParamE);
                }
                GLint bgMinE = myGetUniformLocation(gpu_->emitProgram, "uBioGridMin");
                GLint bgMaxE = myGetUniformLocation(gpu_->emitProgram, "uBioGridMax");
                if (bgMinE >= 0 && myUniform3f)
                    myUniform3f(bgMinE, bioDomMin_[0], bioDomMin_[1], bioDomMin_[2]);
                if (bgMaxE >= 0 && myUniform3f)
                    myUniform3f(bgMaxE, bioDomMax_[0], bioDomMax_[1], bioDomMax_[2]);
                GLint bgDimE = myGetUniformLocation(gpu_->emitProgram, "uBioDim");
                if (bgDimE >= 0 && myUniform3f)
                    myUniform3f(bgDimE, bioDim_[0], bioDim_[1], bioDim_[2]);
            }
            // 变体参数(纸片aspect发射) + 变体域动态扩域(注册变体可被随机发射)
            // uTexBase/uBehaviorAlias/uDynTexBase公共上传
            // uTypeVariantCount并入uploadTypeUniforms单源
            // (否则VS mesh程序漏收=动态类型fvidx错位)
            if (variantSSBO_) {
                myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 13, variantSSBO_);
                uploadTypeUniforms(gpu_->emitProgram);
            }

            // 环抢范围=物理CS窗口: 保证fwAllocChild分配的索引恒<csRange
            GLint prLoc = myGetUniformLocation(gpu_->emitProgram, "uPhysRange");
            if (prLoc >= 0) myUniform1i(prLoc, csRange);

            // 水面线框mask → CS (鱼群出生rejection采样, TEXTURE7)
            bindWaterMaskUniforms(gpu_->emitProgram, 7);
            // 海洋3D对齐开关 → 出生CS (#2100: 同物理CS, 备用;
            // #9954 B=(horizonV,fovV)=叶族出生落点逆投影消费)
            {
                GLint oaLocE = myGetUniformLocation(gpu_->emitProgram,
                                                    "uOceanAlignA");
                if (oaLocE >= 0) myUniform4fv(oaLocE, 1, oceanAlignA_);
                GLint oaLocEB = myGetUniformLocation(gpu_->emitProgram,
                                                    "uOceanAlignB");
                if (oaLocEB >= 0) myUniform4fv(oaLocEB, 1, oceanAlignB_);
            }

            int emitGroups = (totalEmit + 63) / 64;
            myDispatchCompute(emitGroups, 1, 1);
            myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        }
    }

    // ---- 帧末回读窗口安全下限/真活数 ----
    // [81]=maxLiveSlot (defrag帧首: 窗口内全部活/待回收索引max ∪ emit本帧: 新分配
    // 索引max — 完整覆盖"下帧仍存在的粒子"的索引上界), [82]=liveCount (defrag真活数,
    // 替代 max-free 伪active: 该公式把窗外死槽全当活 → 窗口~700k假平衡永不回落)。
    // 供下帧 uploadEmitterData: floor=max(computed, maxLive+64) — 窗口永不切活粒子。
    tTag("post-emit");
    {
        uint32_t hb[2] = {0, 0};
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
        if (myGetBufferSubData)
            myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 81 * sizeof(uint32_t),
                               sizeof(hb), hb);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        fwMaxLiveSlot_ = hb[0];
        stats_.activeParticles =
            (hb[1] <= (uint32_t)maxParticles_) ? (int)hb[1] : 0;
    }

// 活跃类型掩码: 有发射器的类型必画; 另用emitterAlive粘住仍在消亡的粒子类型
// (满池全类型实例化会把FPS拖到个位数, 故按掩码跳过无发射器/无存活类型)
// uint64 — 动态类型(17-63)全位域
    uint64_t typeMask = 0;
    for (size_t i = 0; i < emitters_.size(); ++i) {
        const auto& em = emitters_[i];
        if (em.type < 0) continue;
        int ti = (int)em.type;
        if (ti < 0 || ti >= kMaxParticleTypes) continue;
// 只按实际发射率+已发出仍存活的靠下方sticky(emitterAlive)
        if (em.emitRate > 0.0f)
            typeMask |= (1ull << ti);
    }

// 读取活跃粒子计数 — 仅供UI统计
// 异步双缓冲 — 直接glGetBufferSubData回读counterSSBO需等GPU排空
// (浓烟raymarch帧队列~10ms) → 每500ms一次part尖峰。
// 新路径: GPU端glCopyBufferSubData拷到中转SSBO(命令流异步, CPU零等待),
// 本tick读上一次拷贝(早已完成); 数据滞后一个周期(500ms)对统计/stickyTypes完全够用。
// 例外: 烟花needSfx需当帧事件计数(音效实时性), 保留同步读。
// Map会强制GPU同步, 禁止热路径高频调用
    {
        static int s_counterReadAge = 0;
        static uint64_t s_stickyTypes = 0;  // 64类型位域
        const int kReadEvery = 30; // ~2Hz at 60Hz particle update
        bool needSfx = (drawTypeMask_ & (1ull << 13)) != 0;
        for (auto& em : emitters_) {
            if (em.type == (int)ParticleType::Firework && em.emitRate > 0.0f) { needSfx = true; break; }
        }
        if (++s_counterReadAge >= kReadEvery || stats_.activeParticles < 0 || needSfx) {
            if (!needSfx) s_counterReadAge = 0;
            else s_counterReadAge = std::min(s_counterReadAge, kReadEvery);
            uint32_t cntSnap[88] = {};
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
                // active=max-free 公式已废除 — 窗口化defrag下free只含窗口内
                // 死槽, 窗外死槽全被误当"活" → 窗口反馈假平衡(~700k)+槽泄漏。
                // stats_.activeParticles 改由 post-emit 回读 defrag liveCount(真活数)。
                (void)fc;
                s_stickyTypes = 0;
                for (size_t i = 0; i < emitters_.size() && i < 64; ++i) {
                    uint32_t alive = cntSnap[2 + i];
                    if (alive == 0) continue;
                    const auto& em = emitters_[i];
                    if (em.type < 0) continue;
                    int ti = (int)em.type;
                    if (ti >= 0 && ti < kMaxParticleTypes) s_stickyTypes |= (1ull << ti);
                }
                if (stats_.activeParticles <= 0) s_stickyTypes = 0;
                // 残弹音画同步: 发射器删除(type=Count死槽不置sticky)后天上
                // 残弹仍在演 — fwKindAlive[39..48]是壳/hold占位计数(归还成对,
                // cs_physics:256带下溢守卫) = "烟花演出未结束"精确信号。
                // 只要壳还活着就保持烟花sticky位: 残弹爆开/crackle照常发声且继续
                // 绘制, 壳死光后位自清 → 事件回归上方丢弃路径, 不累积不幽灵响。
                if (!(s_stickyTypes & (1ull << 13))) {
                    uint32_t kindAlive = 0;
                    for (int k = 0; k < 10; ++k) kindAlive |= cntSnap[71 + k];
                    if (kindAlive) s_stickyTypes |= (1ull << 13);
                }


                // fwSfx事件跨窗口残留会累积。
                // 烟花弹体/爆星寿命(升空3.5s+hold3.25s+爆星曳尾)独立于发射器:
                // 发射器删除/切换(type=Count)或killType(13)后天上残弹继续爆,
                // GPU持续atomicAdd而无人消费; 下次needSfx变true时首次同步读
                // 一次性消费全部残留 = 与画面完全不同步的莫名连响。
                // 处理: 统计路径读到非零事件 → 无烟花播放语义, 一律丢弃+清零源
                // counterSSBO[34..37]。残留事件最多延迟~1s(2拍stale)被丢弃, 不再
                // 跨窗口累积。(needSfx=true恒走同步分支, 与此互斥不吞合法事件)
                if (!needSfx &&
                    (cntSnap[66] | cntSnap[67] | cntSnap[68] | cntSnap[69])) {
                    uint32_t zeros[4] = {0, 0, 0, 0};
                    // 显式绑定源counterSSBO (本路径当前绑定counterReadSSBO)
                    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
                    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 66 * sizeof(uint32_t),
                                    sizeof(zeros), zeros);
                }
                // fwSfx事件只由同步路径消费: 异步快照是~500ms前旧数据,
                // 消费会重复触发音效
                unsigned mortar = needSfx ? cntSnap[66] : 0,
                         lightB = needSfx ? cntSnap[67] : 0,
                         heavyB = needSfx ? cntSnap[68] : 0,
                         crackle = needSfx ? cntSnap[69] : 0;
if (needSfx) fireworkSfxEnsureAsync(); // 有烟花发射器即预热, 不必等第一响
                if (mortar | lightB | heavyB | crackle) {
                    // 大slot: 取活跃烟花发射器的最大音量+其位置(3D声源#2077)
                    float vol = 1.0f;
                    float fx = 0.f, fy = 0.f;
                    bool gotVol = false;
                    for (size_t ei = 0; ei < emitters_.size(); ++ei) {
                        const auto& em = emitters_[ei];
                        if (em.type != (int)ParticleType::Firework || em.emitRate <= 0.0f) continue;
                        float v = em.sfxVolume;
                        if (v < 0.0f) v = 0.0f;
                        if (v > 1.0f) v = 1.0f;
                        if (!gotVol || v > vol) {
                            vol = v; gotVol = true;
                            fx = em.posX; fy = em.posY;   // 最大音量者定位
                        }
                    }
                    fireworkSfxSetMasterVolume(vol);
                    fireworkSfxConsumeEvents(mortar, lightB, heavyB, crackle, fx, fy);
                    uint32_t zeros[4] = {0, 0, 0, 0};
                    // 显式绑定源counterSSBO (异步路径可能改过当前绑定)
                    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
                    glBufferSubData(GL_SHADER_STORAGE_BUFFER, 66 * sizeof(uint32_t), sizeof(zeros), zeros);
                }
                if (needSfx) s_counterReadAge = 0;
            }
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        }
        typeMask |= s_stickyTypes;
    }
    // spawn_batch出生类型并入(无emitter的类型渲染掩码缺口)
    typeMask |= luaSpawnTypeMask_;
    drawTypeMask_ = typeMask ? typeMask : 0ull;
    // 慢帧探针输出 (">200ms=卡死级冻结, 正常稳态<5ms)
    {
        double updMs = std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - updClock0).count();
        if (updMs > 200.0)
            dbgPrint("[upd-slow] dispatch序列=%.0fms (alive=%d em=%d)\n",
                     updMs, stats_.activeParticles, (int)emitters_.size());
    }
    // 渲染实例数 ≥ 本帧物理CS窗口 (csRangeFloor_): fwAllocChild分配限制在窗口内,
    // 活粒子索引恒 < csRange → 烟花/昆虫星尘不再触发满池1M实例化 (满池=2fps)
    {
        int alive = std::max(stats_.activeParticles, 0);
        // 基于发射器配置容量(emCap) + 少量余量, 避免GPU处理大量无效instance
        // 原emCap*2+256对少量粒子(如昆虫20)浪费巨大(512 instance × 6936索引)
        int emCap = 0;
        for (const auto& em : emitters_) {
            if (em.type < 0) continue;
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

    // 轨迹记录: 分隔采样(owner线程, CS写回后的SSBO状态)
    if (trackActive_) {
        trackAccum_ += dt;
        trackElapsed_ += dt;
        if (trackAccum_ >= trackInterval_) {
            trackAccum_ = 0.0f;
            trackSample();
        }
    }

    if (tFirst) {
        tTag("update-end");
        firstFrameTimed_ = true;
    }
    // Lua自注册管线 — 帧首消费跨线程上传队列(worker逐帧push不阻塞),
    // 随后CS dispatch(update末 — 粒子物理后, 消费/生产Lua实例SSBO;
    // binding 20..23与粒子域正交)
    if (!luaPipelines_.empty()) {
        luaPipelines_.drainUploads();
        luaPipelines_.dispatchCS(env_.time);
    }
    glUseProgram(0);
}

// === compute program 预热 ===
// warmupCompute()同步版(gen-shader-cache/诊断);
// warmupComputeAsync()异步版(stage1) — 提交dispatch序列+glFenceSync立即返回
// (dispatch提交近零耗时, ~2s成本全在GPU侧per-thread绑定等待), stage37每帧
// 非阻塞轮询 warmupFenceSignaled(), 主循环期间正常渲染, 零冻结帧。
void ParticleSystem::warmupCompute()      { warmupComputeImpl(false, 0); }
void ParticleSystem::warmupComputeAsync() { warmupComputeImpl(true,  0); }
// 分段warmup — prePhys先行(emit/compact~0.25s)支持首帧先出鱼,
// physOnly(2.2s specialization账)随后单独付; 均为sync模式(含段间glFinish)
void ParticleSystem::warmupComputePrePhys()  { warmupComputeImpl(false, 1); }
void ParticleSystem::warmupComputePhysOnly() { warmupComputeImpl(false, 2); }

void ParticleSystem::warmupComputeImpl(bool asyncMode, int stage) {
    if (!initialized_ || !gpu_) return;
    // physics程序懒加载(485KB bin解析不在启动关键路径;
    // 仅phys JIT前需要 — stage=2=physOnly / stage=0=全量同步warmup)
    if (stage != 1 && !gpu_->physicsProgram) {
        gpu_->physicsProgram =
            glShaderCache::buildProgramCS("particle_physics", kCS_Physics());
        dbgPrint("[particles] physics程序懒加载: prog=%d\n",
                 (int)gpu_->physicsProgram);
    }
    // warmup分段计时 — 定位驱动lazy成本的实际收取点
    auto wuClock0 = std::chrono::steady_clock::now();
    auto wuSeg = [wuClock0](double& s, double& prev) {
        s = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - wuClock0).count();
        prev = s;
    };
    double wuT[6] = {0,0,0,0,0,0}, wuPrev = 0;  // [0]ensure [1]defrag [2]phys [3]emit [4]compact [5]finish
    (void)wuPrev;

    // 基线glFinish (区分"等DX/GPU队列"vs"等JIT") — 仅同步模式
    if (!asyncMode && stage != 2) {
        typedef void (*PFN_FINISH)(void);
        static PFN_FINISH pF0 = (PFN_FINISH)getGLFunc("glFinish");
        if (pF0) pF0();
        wuT[0] = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - wuClock0).count();
    }
    // TEXTURE7采样路径必须带有效纹理JIT — warmup若绑定纹理0
    // (mask未上传), 驱动对无有效绑定的采样管线跳过完整编译, 正式首帧带
    // 真实mask纹理dispatch时才完成剩余JIT(emit段1900ms固定代价)。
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
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 49 * sizeof(uint32_t),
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
    // phys段细粒度计时 — 逐调用定位耗时GL调用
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
        // 生物网格: warmup绑定(binding15引用完整性=驱动完整JIT; uniform
        // 默认0=disabled, 窗口64全死槽本就early-return)
        if (gpu_->bioGridSSBO)
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 15, gpu_->bioGridSSBO);
        // 变体参数SSBO(warmup期绑定, shader编译期引用binding13)
        if (variantSSBO_)
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 13, variantSSBO_);
        GLint wcLoc = myGetUniformLocation(gpu_->physicsProgram, "uEmitterWindCount");
        if (wcLoc >= 0) myUniform1i(wcLoc, 0);                               wuPTick("getUL+set uEmitterWindCount");
        GLint mpLoc = myGetUniformLocation(gpu_->physicsProgram, "uMaxParticlesPhys");
        if (mpLoc >= 0) myUniform1i(mpLoc, maxParticles_);                   wuPTick("getUL+set uMaxParticlesPhys");
        GLint kfLoc = myGetUniformLocation(gpu_->physicsProgram, "uKillFire");
        if (kfLoc >= 0) myUniform1i(kfLoc, 0);                               wuPTick("getUL+set uKillFire");
        GLint ktLoc = myGetUniformLocation(gpu_->physicsProgram, "uKillType");
        if (ktLoc >= 0) myUniform1i(ktLoc, -1);                              wuPTick("getUL+set uKillType");
        // kill脉冲哨兵 — GL新program uniform默认0=合法发射器ID, 必须显式置-1
        // 防warmup的phys dispatch按默认0误杀发射器0的全部粒子
        {
            GLint keLoc = myGetUniformLocation(gpu_->physicsProgram, "uKillEmitters[0]");
            if (keLoc >= 0 && myUniform1iv) {
                int keArr[kMaxKillEmitters];
                for (int i = 0; i < kMaxKillEmitters; i++) keArr[i] = -1;
                myUniform1iv(keLoc, kMaxKillEmitters, keArr);
            }
        }
        // TEXTURE7 mask uniform复刻正式激活态 + warmMaskTex有效绑定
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
            // === phys dispatch = 本线程最后一个GL调用 ===
            // phys dispatch提交后驱动立刻锁ctx做~2s内部工作(per-thread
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
        // 生物网格: warmup绑定(JIT完整性; uniform默认0=disabled)
        if (gpu_->bioGridSSBO)
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 15, gpu_->bioGridSSBO);
        GLint prLoc = myGetUniformLocation(gpu_->emitProgram, "uPhysRange");
        if (prLoc >= 0) myUniform1i(prLoc, 64);
        // TEXTURE7 mask uniform复刻正式激活态 + warmMaskTex有效绑定
        {
            GLint wmaLoc = myGetUniformLocation(gpu_->emitProgram, "uWaterMaskActive");
            if (wmaLoc >= 0) myUniform1f(wmaLoc, 1.0f);
            GLint wmlLoc = myGetUniformLocation(gpu_->emitProgram, "uWaterMaskUvLocal");
            if (wmlLoc >= 0) myUniform1i(wmlLoc, 1);
            GLint wmsLoc = myGetUniformLocation(gpu_->emitProgram, "uWaterMaskScreen");
            if (wmsLoc >= 0) myUniform2f(wmsLoc, 512.0f, 512.0f);
            // warmup假矩形(哑帧结果丢弃, 仅付JIT账)
            GLint fmrLoc = myGetUniformLocation(gpu_->emitProgram, "uFishMaskRect");
            if (fmrLoc >= 0) {
                float fv[4] = { 0.0f, 0.0f, 256.0f, 256.0f };
                myUniform4fv(fmrLoc, 1, fv);
            }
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

    // (async路径已在phys段dispatch后直接return, 此处仅sync模式可达)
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

// 热重载 — 全部 GL program 用新源码重建; SSBO/纹理/UBO 保留。
// 先建新再删旧: 任一失败保留旧 program 继续渲染。
// 必须在持有 GL context 的线程调用 (主循环 pollHotReload 回调内)。
// 后台线程安全源码获取 — 与 particle_shaders.h kCS_* 同源(relPath/
// group 一致)但锁内拷贝串; 编译期间并发热重载不会使源码指针悬挂。
static bool psrcCopy(const char* relPath, std::string& out) {
    return shaderMgr::getSourceCopy(relPath, "particles", out);
}

// 当前程序集内容签名 — 与 buildReloadProgs 同源选取(核心8+可选按
// 状态标志), 经 glShaderCache::keyFor* 与 buildProgram 的 cache key 同构。
// 空串=源缺失/不可比对(调用方不跳过)。持 GL context 线程可调(纯CPU)。
static std::string progsSigFor(bool mesh, bool rain, bool ripple) {
    std::string acc, s, s2;
    auto addCS = [&](const char* name, const char* rel) -> bool {
        if (!psrcCopy(rel, s)) return false;
        acc += glShaderCache::keyForCS(name, s.c_str());
        acc += ';';
        return true;
    };
    auto addVSFS = [&](const char* name, const char* vsRel,
                       const char* fsRel) -> bool {
        if (!psrcCopy(vsRel, s) || !psrcCopy(fsRel, s2)) return false;
        acc += glShaderCache::keyForVSFS(name, s.c_str(), s2.c_str());
        acc += ';';
        return true;
    };
    if (!addCS("particle_physics", "glsl/particle/cs_physics.glsl") ||
        !addCS("particle_emit", "glsl/particle/cs_emit.glsl") ||
        !addCS("particle_defrag", "glsl/particle/cs_defrag.glsl") ||
        !addCS("particle_lua_spawn", "glsl/particle/cs_lua_spawn.glsl") ||
        !addCS("particle_lua_clear", "glsl/particle/cs_lua_clear.glsl") ||
        !addCS("particle_lua_setstate", "glsl/particle/cs_lua_setstate.glsl") ||
        !addCS("particle_compact", "glsl/particle/cs_compact.glsl") ||
        !addCS("particle_meshsort", "glsl/particle/cs_mesh_sort.glsl") ||
        !addCS("particle_bbsort", "glsl/particle/cs_bb_sort.glsl") ||
        !addCS("particle_fill_sentinel", "glsl/particle/cs_fill_sentinel.glsl"))
        return std::string();
    if (!addVSFS("particle_render", "glsl/particle/vs_particle.glsl",
                 "glsl/particle/fs_particle.glsl"))
        return std::string();
    if (mesh && !addVSFS("particle_mesh", "glsl/particle/vs_particle_mesh.glsl",
                         "glsl/particle/fs_particle_mesh.glsl"))
        return std::string();
    if (rain && !addVSFS("particle_rain", "glsl/particle/vs_fullscreen_rain.glsl",
                         "glsl/particle/fs_fullscreen_rain.glsl"))
        return std::string();
    if (ripple) {
        // VS 复用全屏雨 VS (kVS_FullscreenRain 同源; rain=false时独立获取)
        if (!psrcCopy("glsl/particle/vs_fullscreen_rain.glsl", s))
            return std::string();
        if (!psrcCopy("glsl/particle/fs_ripple_drop.glsl", s2))
            return std::string();
        acc += glShaderCache::keyForVSFS("particle_ripple_drop", s.c_str(),
                                         s2.c_str());
        acc += ';';
        if (!psrcCopy("glsl/particle/fs_ripple_update.glsl", s2))
            return std::string();
        acc += glShaderCache::keyForVSFS("particle_ripple_update", s.c_str(),
                                         s2.c_str());
        acc += ';';
        if (!psrcCopy("glsl/particle/fs_ripple_render.glsl", s2))
            return std::string();
        acc += glShaderCache::keyForVSFS("particle_ripple_render", s.c_str(),
                                         s2.c_str());
        acc += ';';
    }
    return acc;
}

// 编译全部程序 — 任意持有共享 GL context 的线程可调 (后台热重载线程)。
// 失败返回 false; n 内已建对象由调用方(adopt 或丢弃路径)清理 — 本函数失败时
// 自行删除已建部分, n 归零。
bool ParticleSystem::buildReloadProgs(ReloadProgs& n) {
    // 内容签名先行比对 — 与已采纳集一致(源码+可选程序状态均未变)
    // 时跳过全部构建(13×磁盘bin读+glProgramBinary+换装), 启动期init泵/
    // stage泵/热重载派发等冗余触发收敛为亚毫秒no-op; handles全0+sig=skip标记。
    const bool wantMesh = meshProgram_ || meshTotalVerts_ > 0;
    const bool wantRain = rainProgram_ != 0;
    const bool wantRipple = rippleSimReady_;
    std::string sig = progsSigFor(wantMesh, wantRain, wantRipple);
    if (!sig.empty()) {
        std::lock_guard<std::mutex> lk(progsSigMtx_);
        if (sig == progsSig_) {
            n.sig = std::move(sig);
            dbgPrint("[particles] 热重载: 程序内容未变, 跳过重建\n");
            return true;
        }
    }
    // MEM去重后 buildProgram 产物可能是本系统或另一系统
    // 正在使用的同一对象 — 丢弃前互查, 在用则交还持有方(不删);
    // 无人持有才 forget+delete。
    auto cleanup = [&n]() {
        ParticleSystem* sys[2] = {g_particleSystem, g_particleSystemFS};
        auto discard = [&](unsigned int prog) {
            if (!prog) return;
            for (ParticleSystem* s : sys)
                if (s && s->holdsProgram(prog)) return;   // 在用: 不删
            glShaderCache::forgetProgram(prog);
            glDeleteProgram(prog);
        };
        discard(n.physics);
        discard(n.emit);
        discard(n.defrag);
        discard(n.luaSpawn);
        discard(n.luaClear);
        discard(n.luaSetState);
        discard(n.compact);
        discard(n.sort);
        discard(n.bbSort);
        discard(n.fillSentinel);
        discard(n.render);
        discard(n.mesh);
        discard(n.rain);
        discard(n.rippleDrop);
        discard(n.rippleUpdate);
        discard(n.rippleRender);
        n = ReloadProgs{};
    };
    std::string sPhys, sEmit, sDefrag, sCompact, sSort, sBbSort, sFill,
        sVS, sFS, sMeshVS, sMeshFS, sRainVS, sRainFS,
        sRDrop, sRUpd, sRRender, sLuaSpawn, sLuaClear, sLuaSetState;
    if (!psrcCopy("glsl/particle/cs_physics.glsl", sPhys) ||
        !psrcCopy("glsl/particle/cs_emit.glsl", sEmit) ||
        !psrcCopy("glsl/particle/cs_defrag.glsl", sDefrag) ||
        !psrcCopy("glsl/particle/cs_lua_spawn.glsl", sLuaSpawn) ||
        !psrcCopy("glsl/particle/cs_lua_clear.glsl", sLuaClear) ||
        !psrcCopy("glsl/particle/cs_lua_setstate.glsl", sLuaSetState) ||
        !psrcCopy("glsl/particle/cs_compact.glsl", sCompact) ||
        !psrcCopy("glsl/particle/cs_mesh_sort.glsl", sSort) ||
        !psrcCopy("glsl/particle/cs_bb_sort.glsl", sBbSort) ||
        !psrcCopy("glsl/particle/cs_fill_sentinel.glsl", sFill) ||
        !psrcCopy("glsl/particle/vs_particle.glsl", sVS) ||
        !psrcCopy("glsl/particle/fs_particle.glsl", sFS)) {
        dbgPrint("[particles] buildReloadProgs: shader 源文件缺失\n");
        cleanup();
        return false;
    }
    // 各程序传源文件路径作失败定位
    // 标签 → glShaderCache 失败文本 "compile error [particle/xx.glsl]: ..."
    n.physics = glShaderCache::buildProgramCS("particle_physics", sPhys.c_str(),
                                              "glsl/particle/cs_physics.glsl");
    n.emit = glShaderCache::buildProgramCS("particle_emit", sEmit.c_str(),
                                           "glsl/particle/cs_emit.glsl");
    n.defrag = glShaderCache::buildProgramCS("particle_defrag", sDefrag.c_str(),
                                             "glsl/particle/cs_defrag.glsl");
    n.luaSpawn = glShaderCache::buildProgramCS("particle_lua_spawn", sLuaSpawn.c_str(),
                                                "glsl/particle/cs_lua_spawn.glsl");
    n.luaClear = glShaderCache::buildProgramCS("particle_lua_clear", sLuaClear.c_str(),
                                                "glsl/particle/cs_lua_clear.glsl");
    n.luaSetState = glShaderCache::buildProgramCS("particle_lua_setstate",
                                                  sLuaSetState.c_str(),
                                                  "glsl/particle/cs_lua_setstate.glsl");
    n.compact = glShaderCache::buildProgramCS("particle_compact", sCompact.c_str(),
                                               "glsl/particle/cs_compact.glsl");
    n.sort = glShaderCache::buildProgramCS("particle_meshsort", sSort.c_str(),
                                            "glsl/particle/cs_mesh_sort.glsl");
    n.bbSort = glShaderCache::buildProgramCS("particle_bbsort", sBbSort.c_str(),
                                              "glsl/particle/cs_bb_sort.glsl");
    n.fillSentinel = glShaderCache::buildProgramCS("particle_fill_sentinel", sFill.c_str(),
                                                    "glsl/particle/cs_fill_sentinel.glsl");
    n.render = glShaderCache::buildProgramVSFS("particle_render", sVS.c_str(), sFS.c_str(),
                                                "glsl/particle/vs_particle.glsl",
                                                "glsl/particle/fs_particle.glsl");
    if (!n.physics || !n.emit || !n.defrag || !n.luaSpawn || !n.luaClear ||
        !n.luaSetState ||
        !n.compact || !n.sort || !n.bbSort || !n.fillSentinel || !n.render) {
        cleanup();
        return false;
    }
    // 可选程序: 按系统当前状态决定 (标志一次读取=与签名选择一致)
    if (wantMesh) {
        if (!psrcCopy("glsl/particle/vs_particle_mesh.glsl", sMeshVS) ||
            !psrcCopy("glsl/particle/fs_particle_mesh.glsl", sMeshFS)) {
            cleanup();
            return false;
        }
        n.mesh = glShaderCache::buildProgramVSFS("particle_mesh", sMeshVS.c_str(), sMeshFS.c_str(),
                                                 "glsl/particle/vs_particle_mesh.glsl",
                                                 "glsl/particle/fs_particle_mesh.glsl");
        if (!n.mesh) { cleanup(); return false; }
    }
    if (wantRain) {
        if (!psrcCopy("glsl/particle/vs_fullscreen_rain.glsl", sRainVS) ||
            !psrcCopy("glsl/particle/fs_fullscreen_rain.glsl", sRainFS)) {
            cleanup();
            return false;
        }
        n.rain = glShaderCache::buildProgramVSFS("particle_rain", sRainVS.c_str(), sRainFS.c_str(),
                                                 "glsl/particle/vs_fullscreen_rain.glsl",
                                                 "glsl/particle/fs_fullscreen_rain.glsl");
        if (!n.rain) { cleanup(); return false; }
    }
    // GL水波sim program (仅sim已就绪时重建)
    if (wantRipple) {
        if (!psrcCopy("glsl/particle/fs_ripple_drop.glsl", sRDrop) ||
            !psrcCopy("glsl/particle/fs_ripple_update.glsl", sRUpd) ||
            !psrcCopy("glsl/particle/fs_ripple_render.glsl", sRRender)) {
            cleanup();
            return false;
        }
        // VS 复用全屏雨 VS (kVS_FullscreenRain 同源)
        if (sRainVS.empty() &&
            !psrcCopy("glsl/particle/vs_fullscreen_rain.glsl", sRainVS)) {
            cleanup();
            return false;
        }
        n.rippleDrop = glShaderCache::buildProgramVSFS("particle_ripple_drop", sRainVS.c_str(), sRDrop.c_str(),
                                                       "glsl/particle/vs_fullscreen_rain.glsl",
                                                       "glsl/particle/fs_ripple_drop.glsl");
        n.rippleUpdate = glShaderCache::buildProgramVSFS("particle_ripple_update", sRainVS.c_str(), sRUpd.c_str(),
                                                         "glsl/particle/vs_fullscreen_rain.glsl",
                                                         "glsl/particle/fs_ripple_update.glsl");
        n.rippleRender = glShaderCache::buildProgramVSFS("particle_ripple_render", sRainVS.c_str(), sRRender.c_str(),
                                                         "glsl/particle/vs_fullscreen_rain.glsl",
                                                         "glsl/particle/fs_ripple_render.glsl");
        if (!n.rippleDrop || !n.rippleUpdate || !n.rippleRender) {
            cleanup();
            return false;
        }
    }
    n.sig = std::move(sig);   // 构建产物签名(adopt成功时采纳为基准)
    return true;
}

// base 形态程序集构建 — 全量13程序(getSourceCopyBase 源码,
// 无注入拼接), 覆盖 serve 窗口内可能发生的全部编译形态(init核心8 + render/
// mesh/rain/ripple 各懒加载点)。产物仅入 glShaderCache(内容寻址, 磁盘缓存
// 落盘)后即丢弃, 不换装不持有 — 供快照推进前确认"该源码 base 形态可编译且
// 已入缓存"。已编内容全 HIT(无注入场景与注入版构建同源=纯零成本)。
bool ParticleSystem::buildBaseProgramSet() {
    auto srcB = [](const char* rel, std::string& out) {
        return shaderMgr::getSourceCopyBase(rel, out);
    };
    std::string sPhys, sEmit, sDefrag, sCompact, sSort, sBbSort, sFill,
        sVS, sFS, sMeshVS, sMeshFS, sRainVS, sRainFS,
        sRDrop, sRUpd, sRRender, sLuaSpawnB, sLuaClearB, sLuaSetStateB;
    if (!srcB("glsl/particle/cs_physics.glsl", sPhys) ||
        !srcB("glsl/particle/cs_emit.glsl", sEmit) ||
        !srcB("glsl/particle/cs_defrag.glsl", sDefrag) ||
        !srcB("glsl/particle/cs_lua_spawn.glsl", sLuaSpawnB) ||
        !srcB("glsl/particle/cs_lua_clear.glsl", sLuaClearB) ||
        !srcB("glsl/particle/cs_lua_setstate.glsl", sLuaSetStateB) ||
        !srcB("glsl/particle/cs_compact.glsl", sCompact) ||
        !srcB("glsl/particle/cs_mesh_sort.glsl", sSort) ||
        !srcB("glsl/particle/cs_bb_sort.glsl", sBbSort) ||
        !srcB("glsl/particle/cs_fill_sentinel.glsl", sFill) ||
        !srcB("glsl/particle/vs_particle.glsl", sVS) ||
        !srcB("glsl/particle/fs_particle.glsl", sFS) ||
        !srcB("glsl/particle/vs_particle_mesh.glsl", sMeshVS) ||
        !srcB("glsl/particle/fs_particle_mesh.glsl", sMeshFS) ||
        !srcB("glsl/particle/vs_fullscreen_rain.glsl", sRainVS) ||
        !srcB("glsl/particle/fs_fullscreen_rain.glsl", sRainFS) ||
        !srcB("glsl/particle/fs_ripple_drop.glsl", sRDrop) ||
        !srcB("glsl/particle/fs_ripple_update.glsl", sRUpd) ||
        !srcB("glsl/particle/fs_ripple_render.glsl", sRRender)) {
        dbgPrint("[particles] buildBaseProgramSet: shader 源文件缺失\n");
        return false;
    }
    struct Prog { unsigned int id; const char* name; };
    Prog progs[18];
    int n = 0;
    progs[n++] = {glShaderCache::buildProgramCS("particle_physics", sPhys.c_str(),
                                                "glsl/particle/cs_physics.glsl"),
                  "cs_physics"};
    progs[n++] = {glShaderCache::buildProgramCS("particle_emit", sEmit.c_str(),
                                                "glsl/particle/cs_emit.glsl"),
                  "cs_emit"};
    progs[n++] = {glShaderCache::buildProgramCS("particle_defrag", sDefrag.c_str(),
                                                "glsl/particle/cs_defrag.glsl"),
                  "cs_defrag"};
    progs[n++] = {glShaderCache::buildProgramCS("particle_lua_spawn", sLuaSpawnB.c_str(),
                                                 "glsl/particle/cs_lua_spawn.glsl"),
                   "cs_lua_spawn"};
    progs[n++] = {glShaderCache::buildProgramCS("particle_lua_clear", sLuaClearB.c_str(),
                                                 "glsl/particle/cs_lua_clear.glsl"),
                    "cs_lua_clear"};
    progs[n++] = {glShaderCache::buildProgramCS("particle_lua_setstate",
                                                 sLuaSetStateB.c_str(),
                                                 "glsl/particle/cs_lua_setstate.glsl"),
                    "cs_lua_setstate"};
    progs[n++] = {glShaderCache::buildProgramCS("particle_compact", sCompact.c_str(),
                                                "glsl/particle/cs_compact.glsl"),
                  "cs_compact"};
    progs[n++] = {glShaderCache::buildProgramCS("particle_meshsort", sSort.c_str(),
                                                "glsl/particle/cs_mesh_sort.glsl"),
                  "cs_mesh_sort"};
    progs[n++] = {glShaderCache::buildProgramCS("particle_bbsort", sBbSort.c_str(),
                                                "glsl/particle/cs_bb_sort.glsl"),
                  "cs_bb_sort"};
    progs[n++] = {glShaderCache::buildProgramCS("particle_fill_sentinel",
                                                sFill.c_str(),
                                                "glsl/particle/cs_fill_sentinel.glsl"),
                  "cs_fill_sentinel"};
    progs[n++] = {glShaderCache::buildProgramVSFS("particle_render", sVS.c_str(),
                                                  sFS.c_str(),
                                                  "glsl/particle/vs_particle.glsl",
                                                  "glsl/particle/fs_particle.glsl"),
                  "vs/fs_particle"};
    progs[n++] = {glShaderCache::buildProgramVSFS("particle_mesh", sMeshVS.c_str(),
                                                  sMeshFS.c_str(),
                                                  "glsl/particle/vs_particle_mesh.glsl",
                                                  "glsl/particle/fs_particle_mesh.glsl"),
                  "vs/fs_particle_mesh"};
    progs[n++] = {glShaderCache::buildProgramVSFS("particle_rain", sRainVS.c_str(),
                                                  sRainFS.c_str(),
                                                  "glsl/particle/vs_fullscreen_rain.glsl",
                                                  "glsl/particle/fs_fullscreen_rain.glsl"),
                  "vs/fs_fullscreen_rain"};
    progs[n++] = {glShaderCache::buildProgramVSFS("particle_ripple_drop",
                                                  sRainVS.c_str(), sRDrop.c_str(),
                                                  "glsl/particle/vs_fullscreen_rain.glsl",
                                                  "glsl/particle/fs_ripple_drop.glsl"),
                  "fs_ripple_drop"};
    progs[n++] = {glShaderCache::buildProgramVSFS("particle_ripple_update",
                                                  sRainVS.c_str(), sRUpd.c_str(),
                                                  "glsl/particle/vs_fullscreen_rain.glsl",
                                                  "glsl/particle/fs_ripple_update.glsl"),
                  "fs_ripple_update"};
    progs[n++] = {glShaderCache::buildProgramVSFS("particle_ripple_render",
                                                  sRainVS.c_str(), sRRender.c_str(),
                                                  "glsl/particle/vs_fullscreen_rain.glsl",
                                                  "glsl/particle/fs_ripple_render.glsl"),
                  "fs_ripple_render"};
    bool ok = true;
    for (int i = 0; i < n; i++) {
        if (!progs[i].id) {
            dbgPrint("[particles] buildBaseProgramSet: %s 失败: %s\n",
                     progs[i].name, glShaderCache::lastBuildError());
            ok = false;
        }
    }
    // 产物不持有: 全部交还缓存簿记后删除(build仅为了编译+缓存落盘;
    // MEM去重下对象可能正被某系统使用 → forget+delete 走互查规则)
    ParticleSystem* sys[2] = {g_particleSystem, g_particleSystemFS};
    for (int i = 0; i < n; i++) {
        unsigned int p = progs[i].id;
        if (!p) continue;
        bool inUse = false;
        for (ParticleSystem* s : sys)
            if (s && s->holdsProgram(p)) { inUse = true; break; }
        if (inUse) continue;
        glShaderCache::forgetProgram(p);
        glDeleteProgram(p);
    }
    return ok;
}

// 本系统是否正持有该program对象(供热重载adopt/cleanup互查 —
// glShaderCache MEM去重后主/FS两系统可能共享同一program对象)
bool ParticleSystem::holdsProgram(unsigned int prog) const {
    if (!prog) return false;
    if (gpu_) {
        if (gpu_->physicsProgram == prog || gpu_->emitProgram == prog ||
            gpu_->defragProgram == prog || gpu_->luaSpawnProgram == prog ||
            gpu_->luaClearProgram == prog || gpu_->luaSetStateProgram == prog ||
            gpu_->compactProgram == prog ||
            gpu_->sortProgram == prog || gpu_->bbSortProgram == prog ||
            gpu_->fillSentinelProgram == prog || gpu_->renderProgram == prog)
            return true;
    }
    return meshProgram_ == prog || rainProgram_ == prog ||
           rippleDropProgram_ == prog || rippleUpdateProgram_ == prog ||
           rippleRenderProgram_ == prog;
}

// 换装 — 仅粒子owner线程调用 (pw job); 校验→采纳新→删除旧, 失败保留旧。
void ParticleSystem::adoptReloadProgs(ReloadProgs& n) {
    // buildReloadProgs"内容未变"跳过产物(handles全0)且签名与当前
    // 已采纳集一致 — 无对象可换装, 直接确认(内容即生效版本); 其余全0产物
    // (编译失败占位)仍走下方失败分支。
    if (!n.sig.empty() && !n.physics && !n.emit && !n.defrag && !n.compact &&
        !n.sort && !n.bbSort && !n.fillSentinel && !n.render && !n.mesh &&
        !n.rain && !n.rippleDrop && !n.rippleUpdate && !n.rippleRender &&
        !n.luaSpawn && !n.luaSetState) {
        std::lock_guard<std::mutex> lk(progsSigMtx_);
        if (n.sig == progsSig_) {
            lastReloadOk_.store(true);   // 编译状态回报(lua注入验证)
            setReloadError("");          // 成功清空编译错误
            return;
        }
    }
    // 失败丢弃与adopt同规则 — MEM产物可能是任一系统在用对象, 互查防误删
    auto discardN = [&n]() {
        ParticleSystem* sys[2] = {g_particleSystem, g_particleSystemFS};
        auto one = [&](unsigned int prog) {
            if (!prog) return;
            for (ParticleSystem* s : sys)
                if (s && s->holdsProgram(prog)) return;
            glShaderCache::forgetProgram(prog);
            glDeleteProgram(prog);
        };
        one(n.physics); one(n.emit); one(n.defrag); one(n.luaSpawn);
        one(n.compact);
        one(n.sort); one(n.bbSort); one(n.fillSentinel); one(n.render);
        one(n.mesh); one(n.rain);
        one(n.rippleDrop); one(n.rippleUpdate); one(n.rippleRender);
        n = ReloadProgs{};
    };
    if (!n.physics || !n.emit || !n.defrag || !n.luaSpawn || !n.compact ||
        !n.sort || !n.bbSort || !n.fillSentinel || !n.render) {
        lastReloadOk_.store(false);   // 编译状态回报(lua注入验证)
        setReloadError(glShaderCache::lastBuildError());
        dbgPrint("[particles] 热重载: 新 program 编译失败, 保留旧 shader\n");
        discardN();
        return;
    }
    if ((meshProgram_ || meshTotalVerts_ > 0) && !n.mesh) {
        lastReloadOk_.store(false);
        setReloadError(glShaderCache::lastBuildError());
        dbgPrint("[particles] 热重载: mesh program 编译失败, 保留旧 shader\n");
        discardN();
        return;
    }
    if (rainProgram_ && !n.rain) {
        lastReloadOk_.store(false);
        setReloadError(glShaderCache::lastBuildError());
        dbgPrint("[particles] 热重载: rain program 编译失败, 保留旧 shader\n");
        discardN();
        return;
    }
    // 竞争窗口: wantRipple在bg构建期读取, rippleSimReady_在owner
    // adopt期读取 — part2 ensureRippleSim恰好落在两时点之间时,
    // n.ripple*=0但sim已就绪=假"编译失败"(误报toast+错误
    // 状态)。未构建≠失败: 静默保留旧program(内容若真变了, 稍后inject
    // 重派发会带上ripple重建)。
    if (rippleSimReady_ && n.rippleDrop && n.rippleUpdate && n.rippleRender) {
        // 全部已建且成功 → 正常采纳(上方swapProg)
    } else if (n.rippleDrop || n.rippleUpdate || n.rippleRender) {
        // 部分构建=真编译失败(buildReloadProgs已拦截, 防御性兜底)
        lastReloadOk_.store(false);
        setReloadError(glShaderCache::lastBuildError());
        dbgPrint("[particles] 热重载: ripple sim program 编译失败, 保留旧 shader\n");
        discardN();
        return;
    } // else: 未构建(wantRipple=false) → 保留旧, 静默跳过
    // 全部成功 → 采纳新, 删除旧
    // glShaderCache MEM去重后 buildProgram 可能返回本系统(或另一系统)
    // 正在使用的同一对象 — 无条件glDeleteProgram(gpu_->X)
    // 再赋值 = 删除在用程序再安装已删除id(悬垂dispatch)。规则:
    //   ① n.X == gpu_->X: MEM复用同对象, 已安装, 零操作;
    //   ② 旧程序仍被另一系统持有(holdsProgram互查): 只forget不delete
    //      (对方adopt时安全删除, 双方都换装后自然释放, 不泄漏)。
    ParticleSystem* other = (this == g_particleSystem) ? g_particleSystemFS
                                                       : g_particleSystem;
    auto swapProg = [&](unsigned int& cur, unsigned int nu) {
        if (nu && nu == cur) return;   // ①同对象: 已生效
        if (cur) {
            glShaderCache::forgetProgram(cur);
            if (!(other && other != this && other->holdsProgram(cur)))
                glDeleteProgram(cur);
        }
        cur = nu;
    };
    swapProg(gpu_->physicsProgram, n.physics);
    swapProg(gpu_->emitProgram, n.emit);
    swapProg(gpu_->defragProgram, n.defrag);
    swapProg(gpu_->luaSpawnProgram, n.luaSpawn);
    swapProg(gpu_->luaClearProgram, n.luaClear);
    swapProg(gpu_->luaSetStateProgram, n.luaSetState);
    swapProg(gpu_->compactProgram, n.compact);
    swapProg(gpu_->sortProgram, n.sort);
    swapProg(gpu_->bbSortProgram, n.bbSort);
    swapProg(gpu_->fillSentinelProgram, n.fillSentinel);
    swapProg(gpu_->renderProgram, n.render);
    swapProg(meshProgram_, n.mesh);
    swapProg(rainProgram_, n.rain);
    // ripple sim program 采纳 — sim就绪且三个都构建了才换装
    // (未构建=wantRipple竞争窗口, 保留旧; 见上方竞争窗口注释)
    if (rippleSimReady_ && n.rippleDrop && n.rippleUpdate && n.rippleRender) {
        swapProg(rippleDropProgram_, n.rippleDrop);
        swapProg(rippleUpdateProgram_, n.rippleUpdate);
        swapProg(rippleRenderProgram_, n.rippleRender);
    } else if (n.rippleDrop || n.rippleUpdate || n.rippleRender) {
        // 系统未启用 ripple 但编了: 丢弃防泄漏(可能是MEM共享对象, 互查)
        unsigned int rip[3] = {n.rippleDrop, n.rippleUpdate, n.rippleRender};
        for (unsigned int rp : rip) {
            if (!rp) continue;
            if (other && other->holdsProgram(rp)) continue;
            glShaderCache::forgetProgram(rp);
            glDeleteProgram(rp);
        }
    }
    std::string sigAdopt;               // 采纳签名(先取, 下方n所有权重置)
    if (!n.sig.empty()) sigAdopt = std::move(n.sig);
    n = ReloadProgs{};   // 所有权已转移, 防调用方重复删除
    lastReloadOk_.store(true);   // 编译状态回报(lua注入验证)
    setReloadError("");          // 成功清空编译错误
    if (!sigAdopt.empty()) {     // 采纳签名(此后冗余触发零成本跳过)
        std::lock_guard<std::mutex> lk(progsSigMtx_);
        progsSig_ = std::move(sigAdopt);
    }
    // 注意: 此处不推进 last-good快照 — adopt构建的是注入版变体,
    // 其源码的base变体(启动init所编形态)可能从未编译 → 快照若推进到该
    // 内容, 下次启动serve它时init的base编译=12s级冷编译卡关键路径。
    // 快照唯一推进点=init成功(保证"快照内容必有过成功base init"
    // 不变式 → serve恒热)。新版源码经disengage静默派发, 每次启动由热重载
    // 后台重建(注入版, 首次12s/后续缓存热)adopt换装。
    dbgPrint("[particles] 热重载: 全部 program 重建成功\n");
}

void ParticleSystem::reloadPrograms() {
    if (!gpu_ || !initialized_) return;
    ReloadProgs n;
    if (!buildReloadProgs(n)) {
        lastReloadOk_.store(false);   // 编译状态回报(lua注入验证)
        setReloadError(glShaderCache::lastBuildError());   // 失败原因(RPC可查)
        return;
    }
    adoptReloadProgs(n);
}

void ParticleSystem::ensureRainShader() { ensureRainProgram(); }

// billboard pass 渲染程序预编译 — 离线gen场景无bb类型发射器,
// render() 内懒加载(needBillboard)不会触发 → 安装后首跑现场编译。
// 与 ensureRainShader 同模式(幂等: 已有程序直接跳过)。
void ParticleSystem::ensureRenderProgram() {
    if (!gpu_ || gpu_->renderProgram) return;
    gpu_->renderProgram = glShaderCache::buildProgramVSFS(
        "particle_render", kVS_Particle(), kFS_Particle());
}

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
        bool sticky = (drawTypeMask_ & (1ull << 7)) != 0;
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
    // 水点场随mask一起失效
    waterFieldHasWater_ = false;
    waterFieldCpu_.clear();
    waterFieldDirty_ = true;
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

// 最近水点场重建 — 多源BFS(8连通)对mask全域求"每cell最近水点"。
// 两源集: any=raw>127(水内判定与全代码一致), deep=raw≥217(0.85深水, 锚点
// 0.85/回水0.75双阈值统一为场查询参数); 无深水源时deep别名any。BFS FIFO队列
// 次序=Chebyshev距离环递增 → 首达源即最近水点。输出RGBA32F(每cell:
// xy=any水点uv, zw=deep水点uv, uv=cell中心/res) — uv存储使场与显示缩放/平移/
// 旋转解耦(shader查询时经maskLocal19正逆变换), 任意图尺寸/缩放零失效。
// 纯CPU(仅像素变更时调用, O(N)≈65k cell亚毫秒), 无GL调用(线程协议: GL worker)。
// 无任何水cell → waterFieldHasWater_=false(shader侧waterFieldOk()禁用, 消费
// 路径退回各自兜底/流浪者消散)。
void ParticleSystem::rebuildWaterFieldLocked_() {
    const int res = waterMaskRes_;
    waterFieldHasWater_ = false;
    waterFieldDirty_ = true;
    if (res < 8 || waterMaskCpu_.size() != (size_t)res * (size_t)res) {
        waterFieldCpu_.clear();
        return;
    }
    const int n = res * res;
    const uint8_t* m = waterMaskCpu_.data();
    std::vector<int> srcAny, srcDeep;
    srcAny.reserve(n / 4);
    srcDeep.reserve(n / 8);
    for (int i = 0; i < n; i++) {
        if (m[i] > 127) srcAny.push_back(i);
        if (m[i] >= 217) srcDeep.push_back(i);
    }
    if (srcAny.empty()) {          // mask激活但无水: 场禁用(shader退回自身兜底)
        waterFieldCpu_.clear();
        return;
    }
    if (srcDeep.empty()) srcDeep = srcAny;
    waterFieldHasWater_ = true;
    waterFieldCpu_.assign((size_t)n * 4, 0.0f);
    float* out = waterFieldCpu_.data();
    // bfs: from[cell]=首达源cell(-1=未访问); 8连通FIFO=Chebyshev环序
    auto bfs = [&](const std::vector<int>& src, float* xy) {
        std::vector<int> q;
        q.reserve(n);
        std::vector<int> from(n, -1);
        for (int s : src) {
            from[s] = s;
            q.push_back(s);
        }
        for (size_t h = 0; h < q.size(); h++) {
            const int c = q[h];
            const int cx = c % res, cy = c / res;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if (!dx && !dy) continue;
                    const int nx = cx + dx, ny = cy + dy;
                    if (nx < 0 || ny < 0 || nx >= res || ny >= res) continue;
                    const int nc = ny * res + nx;
                    if (from[nc] >= 0) continue;
                    from[nc] = from[c];
                    q.push_back(nc);
                }
            }
        }
        for (int i = 0; i < n; i++) {
            const int s2 = from[i];
            xy[(size_t)4 * i] = ((float)(s2 % res) + 0.5f) / (float)res;
            xy[(size_t)4 * i + 1] = ((float)(s2 / res) + 0.5f) / (float)res;
        }
    };
    bfs(srcAny, out);
    bfs(srcDeep, out + 2);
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
        // 水域纵向范围扫描(行=mask局部v, row0=图顶) — 首末含水行
        // 归一化为v∈[0,1]区间; 无水行兜底[0,1](全图透视, 消费端clamp安全)
        int rowTop = -1, rowBot = -1;
        for (int y = 0; y < res; y++) {
            const uint8_t* row = waterMaskCpu_.data() + (size_t)y * res;
            for (int x = 0; x < res; x++) {
                if (row[x] > 127) { if (rowTop < 0) rowTop = y; rowBot = y; break; }
            }
        }
        if (rowTop >= 0) {
            waterSpanTop_ = std::clamp((float)rowTop / (float)res, 0.0f, 0.95f);
            waterSpanBot_ = std::clamp((float)(rowBot + 1) / (float)res,
                                       waterSpanTop_ + 0.05f, 1.0f);
        } else {
            waterSpanTop_ = 0.0f;
            waterSpanBot_ = 1.0f;
        }
        // 像素变更(线框编辑/重栅格化) → 重建最近水点场
        rebuildWaterFieldLocked_();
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

#ifndef GL_RGBA32F
#define GL_RGBA32F 0x8814
#endif
    // 最近水点场上传(与mask同dirty协议; texelFetch精确取cell,
    // NEAREST+CLAMP足够)。消费=cs_physics/cs_emit水域钳制/出生域(见
    // water_mask.glsl waterFieldAt)。
    if (!waterFieldHasWater_ || waterFieldCpu_.empty() || waterMaskRes_ < 1) {
        if (waterFieldTex_) {
            glDeleteTextures(1, &waterFieldTex_);
            waterFieldTex_ = 0;
        }
        waterFieldDirty_ = false;
    } else if (waterFieldDirty_) {
        if (!waterFieldTex_) {
            glGenTextures(1, &waterFieldTex_);
            glBindTexture(GL_TEXTURE_2D, waterFieldTex_);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, waterMaskRes_, waterMaskRes_,
                         0, GL_RGBA, GL_FLOAT, waterFieldCpu_.data());
        } else {
            glBindTexture(GL_TEXTURE_2D, waterFieldTex_);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, waterMaskRes_, waterMaskRes_,
                         0, GL_RGBA, GL_FLOAT, waterFieldCpu_.data());
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        waterFieldDirty_ = false;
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

// 水面线框mask → CS uniforms+纹理绑定 (鱼群出生rejection+活动域限制)
// 语义与fs_fullscreen_rain的screenGlUvToImageUv严格一致:
//   粒子中心化px(y向上) → fx=posX+W/2, fy=H/2-posY(y向下);
//   uvLocal(ImageArea): uv=(fx/W, 1-fy/H); 常规: 旋转(R = [[c,s],[-s,c]])+中心+dW/dH+0.5
//   v=0=纹理首行=图顶 (GL texImage2D首行=v0; CPU waterMaskCpu_[row*res+col]同序)
// mask矩形用鱼模拟域坐标单源 — 鱼域=VS渲染域(ndc=pos/(uScreenSize/2)):
// ImageArea=图片AABB RT局部(原点图心, RT有2x屏像素封顶+256x64块量化滞回),
// FullScreen=全屏RT局部(原点屏心)。所有mask消费点
// (waterMaskAt/maskRectIn/waterAt3/oob/rc3/cs_emit出生域/VS鱼透视)
// 统一消费本矩形。ImageArea: 矩形=RT边界本身(0,0,RT/2) — 天然免疫封顶/
// 量化/图心偏移; FullScreen: center/disp转鱼域坐标(鱼域==世界)。
void ParticleSystem::computeFishMaskRect(float &rcx, float &rcy,
                                         float &rhw, float &rhh) const {
    const float fw = (screenW_ > 0) ? (float)screenW_
                    : (float)((worldW_ > 0) ? worldW_ : 1);
    const float fh = (screenH_ > 0) ? (float)screenH_
                    : (float)((worldH_ > 0) ? worldH_ : 1);
    if (maskUvLocal_) {
        rcx = 0.0f; rcy = 0.0f;
        rhw = fw * 0.5f; rhh = fh * 0.5f;
    } else {
        const float W = (worldW_ > 0) ? (float)worldW_ : fw;
        const float H = (worldH_ > 0) ? (float)worldH_ : fh;
        rcx = waterMaskCenterX_ - W * 0.5f;
        rcy = H * 0.5f - waterMaskCenterY_;
        rhw = waterMaskDispW_ * 0.5f;
        rhh = waterMaskDispH_ * 0.5f;
    }
}

// mesh VS消费的矩形+旋转绑定(无纹理单元占用)
void ParticleSystem::bindFishMaskRectUniforms(uint32_t program) {
    if (!program) return;
    float rcx, rcy, rhw, rhh;
    computeFishMaskRect(rcx, rcy, rhw, rhh);
    GLint loc = myGetUniformLocation(program, "uFishMaskRect");
    if (loc >= 0) {
        float fv[4] = { rcx, rcy, rhw, rhh };
        myUniform4fv(loc, 1, fv);
    }
    loc = myGetUniformLocation(program, "uWaterMaskCosSin");
    if (loc >= 0) myUniform2f(loc, waterMaskCosR_, waterMaskSinR_);
    // 水域纵向范围(mask局部v域) — 鱼透视上小下大参考域
    loc = myGetUniformLocation(program, "uFishPerspSpan");
    if (loc >= 0) myUniform2f(loc, waterSpanTop_, waterSpanBot_);
}

void ParticleSystem::bindWaterMaskUniforms(uint32_t program, int texUnit) {
    if (!program) return;
    flushMaskTextures();
    const bool wmActive = waterMaskActive_ && waterMaskTex_ != 0 && waterMaskRes_ >= 8;
    // mask矩形鱼域坐标(单源计算, bindFishMaskRectUniforms共享)
    float rcx = 0, rcy = 0, rhw = 0, rhh = 0;
    computeFishMaskRect(rcx, rcy, rhw, rhh);
    // mask采样域=世界域(非RT尺寸) — shader假设"pos域==uWaterMaskScreen域"
    // (fx=pos+W/2), 窗口/桌面模式RT(渲染降采样)≠世界域会错位致mask判定
    // 失效。uWaterMaskUvLocal强制0(废弃uv直通分支):
    // 统一走center/disp图矩形公式 — center/disp=桌面系=世界域系的图位置,
    // 窗口/桌面模式单源一致。
    GLint loc = myGetUniformLocation(program, "uWaterMaskActive");
    if (loc >= 0) myUniform1f(loc, wmActive ? 1.0f : 0.0f);
    loc = myGetUniformLocation(program, "uWaterMaskUvLocal");
    if (loc >= 0) myUniform1i(loc, maskUvLocal_ ? 1 : 0);
    loc = myGetUniformLocation(program, "uWaterMaskScreen");
    if (loc >= 0) {
        int mw = (worldW_ > 0 && worldH_ > 0) ? worldW_ : screenW_;
        int mh = (worldW_ > 0 && worldH_ > 0) ? worldH_ : screenH_;
        myUniform2f(loc, (float)mw, (float)mh);
    }
    loc = myGetUniformLocation(program, "uWaterMaskCenter");
    if (loc >= 0) myUniform2f(loc, waterMaskCenterX_, waterMaskCenterY_);
    loc = myGetUniformLocation(program, "uWaterMaskDisp");
    if (loc >= 0) myUniform2f(loc, waterMaskDispW_, waterMaskDispH_);
    loc = myGetUniformLocation(program, "uWaterMaskCosSin");
    if (loc >= 0) myUniform2f(loc, waterMaskCosR_, waterMaskSinR_);
    loc = myGetUniformLocation(program, "uFishMaskRect");
    if (loc >= 0) {
        float fv[4] = { rcx, rcy, rhw, rhh };
        myUniform4fv(loc, 1, fv);
    }
    // 水波透视T — mode3/fsv9/mode4鱼速随图深衰减(图顶×(1-T))。
    // 权威生产链: Ripple emitter vfxE → main_dx11 rp.perspective(max) →
    // dx11ripples::frame → getWindParams → setRippleWindParams → ripplePersp_
    // (与mesh VS鱼折射/透视渲染uRippleB.x同源单一来源); rAct门控(与renderMesh
    // L3554同公式)=水波未激活→0(无水波不透视)
    loc = myGetUniformLocation(program, "uFishPerspT");
    if (loc >= 0) {
        const bool rActPt = rippleSimReady_ && queryRippleActive();
        myUniform1f(loc, rActPt ? ripplePersp_ : 0.0f);
    }
    // 水域纵向范围(mask局部v域[0,1]) — 鱼速透视衰减参考域
    loc = myGetUniformLocation(program, "uFishPerspSpan");
    if (loc >= 0) myUniform2f(loc, waterSpanTop_, waterSpanBot_);
    // 世界屏幕尺寸(显示空间=粒子世界坐标域) — 供mode3出屏判定/
    // 半对角wrap等几何语义; uCollision保持RT语义(巡航速度=FBO尺度校准,
    // 现状速度, 勿动!)。worldW_≤0回退screenW_。
    loc = myGetUniformLocation(program, "uWorldScreen");
    if (loc >= 0) myUniform2f(loc, (float)(worldW_ > 0 ? worldW_ : screenW_),
                                       (float)(worldH_ > 0 ? worldH_ : screenH_));
    loc = myGetUniformLocation(program, "uWaterMaskTex");
    if (loc >= 0) myUniform1i(loc, texUnit);
    glActiveTexture(GL_TEXTURE0 + texUnit);
    glBindTexture(GL_TEXTURE_2D, wmActive ? waterMaskTex_ : 0);
    // 最近水点场绑定(mask紧邻unit) — uWaterFieldInfo=(分辨率,有水);
    // 无场/无水绑0(shader侧uWaterFieldInfo.y门控禁用, 不读空纹理)
    loc = myGetUniformLocation(program, "uWaterFieldTex");
    if (loc >= 0) myUniform1i(loc, texUnit + 1);
    glActiveTexture(GL_TEXTURE0 + texUnit + 1);
    glBindTexture(GL_TEXTURE_2D,
                  (wmActive && waterFieldHasWater_ && waterFieldTex_)
                      ? waterFieldTex_ : 0);
    loc = myGetUniformLocation(program, "uWaterFieldInfo");
    if (loc >= 0)
        myUniform2f(loc, (float)((wmActive && waterFieldHasWater_)
                                     ? waterMaskRes_ : 0),
                    (wmActive && waterFieldHasWater_) ? 1.0f : 0.0f);
    // sampler无绑定状态时采样返回黑=0 → 上游must以uWaterMaskActive门控, 双保险
    // mask坐标系诊断输出 — 前4次bind各打一行(含旋转,
    // 判框/oob/边界几何全依赖的关键观测量)。
    {
        static int s_maskDiagN = 0;
        if (s_maskDiagN < 4) {
            s_maskDiagN++;
            float rotDeg = 0.0f;
            if (waterMaskCosR_ != 0.0f || waterMaskSinR_ != 0.0f)
                rotDeg = std::atan2(waterMaskSinR_, waterMaskCosR_) * 57.2957795f;
            float rcx, rcy, rhw, rhh;
            computeFishMaskRect(rcx, rcy, rhw, rhh);
            dbgPrint("[maskDiag#%d] active=%d uvLocal=%d world=%dx%d screen(RT)=%dx%d "
                     "center=(%.2f,%.2f) disp=(%.2f,%.2f) res=%d cosR=%.6f sinR=%.6f rot=%.2fdeg "
                     "fishRect=(%.1f,%.1f,%.1f,%.1f)\n",
                     s_maskDiagN, wmActive ? 1 : 0, maskUvLocal_ ? 1 : 0,
                     worldW_, worldH_, screenW_, screenH_,
                     waterMaskCenterX_, waterMaskCenterY_,
                     waterMaskDispW_, waterMaskDispH_, waterMaskRes_,
                     waterMaskCosR_, waterMaskSinR_, rotDeg,
                     rcx, rcy, rhw, rhh);
        }
    }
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
    // 全屏雨风 = 首个雨emitter的per-emitter面板风 (无则0 —
    // 禁止回退全局env_, 粒子面板没有全局参数)
    if (loc >= 0) {
        float rwx = 0.0f, rwy = 0.0f;
        for (const auto& e : emitters_) {
            if (e.type != (int)ParticleType::Rain || e.emitRate <= 0.0f) continue;
            // NaN哨兵 — 负风(9点/6点方向)是合法值, 仅NaN视为无效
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
// === 雨「固定位置」=彩虹 — 圆心(XY)+半径圆上GPU画拱形彩虹 ===
// 每条mode4雨emitter一条弧(≤4): 圆心=世界坐标(原点屏幕中心,Y上)→DX像素(y下);
// 半径=em.sizeX(applyEmitterPose case4雨分支恒DiskXY真值);
// 弧占比=大小参数%/100; 清晰度α=0.5*(1-不透明度参数) 线性 (0最清晰, 1不可见)
// 光照强度=额外清晰度系数 f(L)=max(0,1-|L-1|) — L=1最清晰, 0/2线性衰减到不可见
// 视角参数=弧中心方位: 0.5=顶部; 0/1=底部; 0~0.5经左侧线性; 0.5~1经右侧线性
//   v≤0.5: θ=−π/2−2πv (0=底→0.25=左→0.5=顶);  v≥0.5: θ=π/2−2π(v−0.5) (0.5=顶→0.75=右→1=底)
    {
        float rbArc[4][4] = {};
        float rbAlpha[4] = {};
        float rbTheta[4] = {};
        int rbCount = 0;
        for (const auto& e : emitters_) {
            if (e.type != (int)ParticleType::Rain || e.emitRate <= 0.0f) continue;
            if (e.emitPositionMode != 4 || rbCount >= 4) continue;
            rbArc[rbCount][0] = (float)screenW_ * 0.5f + e.posX;
            rbArc[rbCount][1] = (float)screenH_ * 0.5f - e.posY;
            rbArc[rbCount][2] = std::max(e.sizeX, 0.0f);
            rbArc[rbCount][3] = std::clamp(e.sizeOverride, 0.0f, 100.0f) / 100.0f;
            float lightK = (std::max)(0.0f, 1.0f - std::fabs(e.lightDirStr - 1.0f));
            rbAlpha[rbCount] = 0.5f * (1.0f - std::clamp(e.colorAlpha, 0.0f, 1.0f)) * lightK;
            float v = std::clamp(e.viewAngle, 0.0f, 1.0f);
            // 系数=2π: 半个视角域走半圆 (4π会让v0.5落到底部)
            rbTheta[rbCount] = (v <= 0.5f)
                ? (-1.5707964f - v * 6.2831853f)
                : (1.5707964f - (v - 0.5f) * 6.2831853f);
            rbCount++;
        }
        loc = myGetUniformLocation(rainProgram_, "uRainbowCount");
        if (loc >= 0) myUniform1i(loc, rbCount);
        loc = myGetUniformLocation(rainProgram_, "uRainbowArc[0]");
        if (loc >= 0 && myUniform4fv) myUniform4fv(loc, 4, &rbArc[0][0]);
        loc = myGetUniformLocation(rainProgram_, "uRainbowAlpha[0]");
        if (loc >= 0 && myUniform1fv) myUniform1fv(loc, 4, rbAlpha);
        loc = myGetUniformLocation(rainProgram_, "uRainbowTheta[0]");
        if (loc >= 0 && myUniform1fv) myUniform1fv(loc, 4, rbTheta);
    }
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
    // 昼夜/天气光照色 (#10077): 雨丝/水花受光, FS 出口相乘
    loc = myGetUniformLocation(rainProgram_, "uWeatherLight");
    if (loc >= 0) myUniform3f(loc, weatherLightR_, weatherLightG_, weatherLightB_);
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
// GL自有水波模拟器 (jquery.ripples 语义移植, 256² RG32F 双FBO乒乓)。
// 鱼群折射 (vs_particle_mesh mode4) 直采 sim 纹理, 零CPU回读上传
// (D3D高度场→CPU staging→GL上传链路每帧 res²×8B 开销过大)。
// 生产全图水波折射仍走 DX11 dx11ripples; 本 sim 是鱼群折射的 GL 侧同源波场,
// 落点由 dx11ripples 转发钩子排队注入 (雨/雹/微风/鼠标/声浪全事件统一)。
#ifndef GL_RG32F
#define GL_RG32F 0x8230  // 注意: 0x8230才是RG32F; 误写0x8270(无效enum)会致纹理创建静默失败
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
    if ((drawTypeMask_ & (1ull << 15)) != 0) return true;
    for (const auto& e : emitters_) {
        if (e.type == (int)ParticleType::Ripple && e.emitRate > 0.0f)
            return true;
    }
    return false;
}

void ParticleSystem::queryRippleDrawParams(float& dropRate, float& strength, float& perturbance,
                                           float& radiusPx) const {
    // jquery.ripples DEFAULTS: dropRadius=20, perturbance=0.03
    // mousemove strength=0.01, mousedown=0.14
    // UI: vfxA=水面远近, vfxB=折射幅度, vfxC=涟漪强度
    float rateSum = 0.0f, aSum = 0.0f, bSum = 0.0f, cSum = 0.0f;
    int n = 0;
    for (const auto& e : emitters_) {
        if (e.type != (int)ParticleType::Ripple && e.type != (int)ParticleType::Splash) continue;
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
    // center=[0,1]域 (fs_ripple_drop: coord=gl_FragCoord/res, v向上);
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

// DX落点桥队列 (dx11ripples::dropSegAtImageUV 转发钩子调用, 任意线程安全)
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

// 模拟驱动 (render() mesh pass前调用, GL上下文内):
//   - queryRippleActive() 门控: 无水波emitter零开销 (sim停步, uRippleE.z=0鱼折射关)
//   - 消费DX转发落点队列 → 多点drop (线段插值, 连续线状) + 每帧 updateSim×1
//   - testOn (testFlags 0x100 / testMode): 验收注入固定3 drops+12 update
void ParticleSystem::rippleStepSim() {
    // 首帧跳过水面sim初始化(3程序编译+FBO ~50ms移出关键路径) —
    // part2的ensureRippleSim再启; queryRippleActive也免(避免早探)
    if (rippleSimDeferred_) return;
    const bool active = queryRippleActive();
    if (!active) {
        if (rippleSimWasActive_) rippleSimWasActive_ = false; // 下降沿: 下次激活清残留波场
        return;
    }
    ensureRippleSim();
    if (!rippleSimReady_ || !gpu_ || !gpu_->dummyVAO) return;
    // 无场景图不跑 (避免无背景时浪费)
    if (!(collisionTexture_ && hasSceneBg_)) return;

    // 水波更新频率节流 — 高帧率(>maxHz)时 updateSim/落点消费降频。
    // 无限帧率场景(1300-2000fps)下 sim 每秒跑上千次全屏 pass(256²RG32F),
    // 视觉上 120Hz 已远超人眼对波纹传播的感知上限, 纯属 GPU 浪费。
    // sim 是持久乒乓 FBO 状态: 跳步仅延迟波场推进(渲染继续采旧波场), 无闪烁。
    // DX11 主波场(dx11_ripples)模拟步进已是固定 60Hz(kSimDt), 天然满足 ≤120。
    // Env FCC_RIPPLE_MAX_HZ: 默认 120; >0=更新频率上限(封顶1000防呆); ≤0=禁用更新(波场冻结)。
    static float s_maxHz = -1.0f;
    if (s_maxHz < 0.0f) {
        s_maxHz = 120.0f;
        const char* e = getenv("FCC_RIPPLE_MAX_HZ");
        if (e && e[0]) {
            float v = (float)atof(e);
            s_maxHz = (v > 0.0f) ? (std::min)(v, 1000.0f) : 0.0f;
        }
    }
    if (s_maxHz <= 0.0f) return;
    static double s_lastStepT = -1.0;
    const double nowS = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (s_lastStepT >= 0.0 && (nowS - s_lastStepT) < 1.0 / (double)s_maxHz) return;
    s_lastStepT = nowS;

    // 保存GL状态 (在mesh program uniform设置序列中被调用)
    GLint prevFbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    GLint prevVp[4] = {};
    glGetIntegerv(GL_VIEWPORT, prevVp);
    GLint prevProg = 0;
    glGetIntegerv(0x8B8D /*GL_CURRENT_PROGRAM*/, &prevProg);
    GLint prevActiveTex = 0;
    glGetIntegerv(0x84E0 /*GL_ACTIVE_TEXTURE*/, &prevActiveTex);
    // sim内部drop/update会把TEXTURE0换成水波纹理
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
    {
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
    if (!rippleSimDeferred_) ensureRippleSim(); // 首帧延后(同rippleStepSim)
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

// compact分类计数异步消费 — 已废弃恒返回false(保留接口防外部引用)。
// fence异步方案在无限帧率/auto-test场景CPU大幅超前GPU时fence永不到达,
// draw=0全黑; 其他每帧同步点消除后同步回读已不构成帧率瓶颈。
bool ParticleSystem::tryConsumeCompactCounters() {
    return false;
}

void ParticleSystem::render(uint32_t textureAtlas) {
    if (!initialized_ || !gpu_) return;
    // render()首3帧分段计时(head/sorts/mesh/bb) — 观测render JIT 310ms构成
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
    // (GPU CS 写入 + CPU 直写两条路径均 0 像素), 改用已被雨/水波
    // 验证可见的 instanced draw。GPU 负载与 indirect 完全相同: 实例数=活粒子数
    // 零死槽, 死粒子由 VS life<=0 cull; 爆发帧 1 帧滞后(下帧补上)。
    {
        // === 本帧compact后回读本帧真实分类活数 ===
        // draw实例数/排序范围基址/compact计数/有效条目必须同帧一致:
        // 若沿用上一帧回读值, count越过上帧pow2边界时[padded..]槽未排序
        // 未填哨兵→读到stale→"消失又闪现"。
        // 流程：先清零→compact→回读本帧计数写入last*_，使 fill起点
        // (counter.meshAlive本帧)/padded基址(last*_本帧)/draw实例数
        // (last*_本帧)/有效条目(meshIdx[0..meshAlive_current))四者同帧
        // 严格一致。代价：每帧多一次小回读同步(已有同类回读模式)。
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
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10, gpu_->fishIndexSSBO); // 鱼群专属列表
        GLint crLoc = myGetUniformLocation(gpu_->compactProgram, "uScanRange");
        if (crLoc >= 0) myUniform1i(crLoc, renderInstanceCount_);
        // uBehaviorAlias(动态类型pass分类查表)
        uploadTypeUniforms(gpu_->compactProgram);
        int compactGroups = (renderInstanceCount_ + 63) / 64;
        myDispatchCompute(compactGroups, 1, 1);
        myMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        glUseProgram(0);

        // C) compact后同步回读本帧真实分类活数。
        // 性能注: 本回读是每帧CPU↔GPU同步点(其余每帧同步点均已消除: 水波
        // 高度场Map加鱼群门控/柔体补步梯度防死循环), 单独此点在GPU-bound
        // 稳态下等价于帧节流。fence异步消费(零等待)在无限帧率/auto-test
        // 场景CPU大幅超前GPU时fence永不到达→draw=0全黑, 故采用同步语义。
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
        // #9888 水面事件回读 (与compact计数同点=共享同一GPU排空等待, 零新增
        // 同步点): 物理CS本帧append的触水事件(浮叶/雹/陨) → 队列 →
        // 主线程drainWaterDrops→dx11ripples::injectDropAt注入DX水波场
        if (gpu_->waterEventsSSBO) {
            uint32_t weHdr[4] = {};
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->waterEventsSSBO);
            if (myGetBufferSubData)
                myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(weHdr), weHdr);
            uint32_t nEv = weHdr[0];
            if (nEv > 64) nEv = 64;
            if (nEv > 0 && myGetBufferSubData) {
                float ev[64 * 4];
                myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 16, sizeof(ev), ev);
                std::lock_guard<std::mutex> lk(waterDropMtx_);
                for (uint32_t e = 0; e < nEv; e++)
                    pendingWaterDrops_.push_back(
                        {ev[e * 4], ev[e * 4 + 1], ev[e * 4 + 2], ev[e * 4 + 3]});
            }
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        }
        // 每60帧打印活数趋势 (env FCC_PARTDBG=1启用)
        static int s_partDbgAge = 0; static bool s_partDbgInit = false; static bool s_partDbgOn = false;
        if (!s_partDbgInit) { s_partDbgInit = true; const char* e = getenv("FCC_PARTDBG"); s_partDbgOn = (e && e[0] == '1'); }
        if (s_partDbgOn && ++s_partDbgAge >= 60) {
            s_partDbgAge = 0;
            printf("[partCountDiag] statsActive=%d meshAlive=%d bbAlive=%d hailAlive=%d fishAlive=%d inst=%d csRangeFloor=%d\n",
                   (int)stats_.activeParticles, lastMeshAlive_, lastBbAlive_, lastHailAlive_, lastFishAlive_,
                   renderInstanceCount_, csRangeFloor_);
            fflush(stdout);
        }

        // 3b) meshIdx 深度排序 (bitonic) — 消除透明粒子交叠闪烁:
        //   compact 用 atomicAdd 并行 append → meshIdx 顺序每帧随机
        //   → 交叠透明 over 混合顺序跳变 → 闪烁。
        //   流程约束(读侧虚拟化哨兵会因bitonic降序run把有效条目挤出
        //   有效区永久丢失→粒子"消失又闪现"): ①fill CS物理填哨兵 ②纯排序
        //   条目只在数组内重排, 最终升序哨兵沉尾, 零丢失。
        //   键=-z升序=z降序=远(z大)先画, over混合正确。
        //   家族A(叶/瓣/蒲/纸/鸟/雹/昆虫/动态非鱼)键=环绕相机(场景中心
        //   旋转半径cameraDist, 恒朝向中心≈世界绕中心Rx(camPitchAng))旋转后深度
        //   (与vs_particle_mesh旋转pos同键, 参照烟花bbsort); 鱼/体积类保持-z。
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
            // 家族A键=相机旋转后深度(per-emitter视角) — 与bbSort同源:
            // 绑emitter SSBO + 上传uViewAngle/uEmitterWindCount/uBehaviorAlias
            // (uploadTypeUniforms含uBehaviorAlias; 未声明uniform自动跳过)
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);
            uploadTypeUniforms(gpu_->sortProgram);
            GLint scLoc = myGetUniformLocation(gpu_->sortProgram, "uCount");
            GLint stLoc = myGetUniformLocation(gpu_->sortProgram, "uStage");
            GLint spLoc = myGetUniformLocation(gpu_->sortProgram, "uPass");
            GLint vaLocM = myGetUniformLocation(gpu_->sortProgram, "uViewAngle");
            GLint wcLocM = myGetUniformLocation(gpu_->sortProgram, "uEmitterWindCount");
            if (scLoc >= 0) myUniform1i(scLoc, padded);
            if (vaLocM >= 0) myUniform1f(vaLocM, viewAngle_);
            if (wcLocM >= 0) myUniform1i(wcLocM, emitterWindCount_);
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

        // 3c) bbIdx 深度排序 (bitonic) — 雪花/火焰/烟花/萤火虫交叠闪烁同理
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
            // per-emitter 视角 — 排序CS按粒子归属emitter读viewParams.x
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

    // 设置渲染状态
    glViewport(0, 0, screenW_, screenH_);
    glEnable(GL_BLEND);
    myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_DEPTH_TEST);
    if (myDepthFunc) myDepthFunc(GL_LEQUAL);
    // 帧首统一清深度(防z-fighting) — 目标FBO(interop D24/PBO FBO
    // D24/默认帧缓冲)挂深度附件后此处清真实生效; 消除跨帧stale深度对鱼/纸片
    // LEQUAL的毒害(上帧位置≠本帧→片元残迹丢失)。
    // ⚠ GL规范: DepthMask(FALSE)时glClear(DEPTH)被门控为NO-OP
    // → 必须先置TRUE清完再恢复FALSE。
    if (myDepthMask) myDepthMask(GL_TRUE);
    glClear(0x00000100 /*GL_DEPTH_BUFFER_BIT*/);
    if (myDepthMask) myDepthMask(GL_FALSE); // 透明粒子不写深度, 仅测试
glDisable(GL_CULL_FACE); // 确保双面渲染

    GLint loc;
    myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gpu_->particleSSBO);
    glActiveTexture(GL_TEXTURE0);
    // atlas为GL_TEXTURE_2D_ARRAY(层=页) — 绑定点同步
    glBindTexture(GL_TEXTURE_2D_ARRAY, textureAtlas);
    // 槽→页号表SSBO(binding14, FS读uAtlasPages[]) — uniform数组
    // 512int打爆常量寄存器(C6020); 每帧2KB SubData(owner线程, 可忽略开销)
    {
        if (!atlasPagesSSBO_) {
            glGenBuffers(1, &atlasPagesSSBO_);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, atlasPagesSSBO_);
            glBufferData(GL_SHADER_STORAGE_BUFFER, 512 * sizeof(int), nullptr, GL_DYNAMIC_DRAW);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, atlasPagesSSBO_);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 512 * sizeof(int), atlasPages_);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 14, atlasPagesSSBO_);
    }

// ===== Pass 0: 全屏程序化雨丝(零mesh, 含配套水花/水波) =====
    if ((drawTypeMask_ & (1ull << 7)) != 0)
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
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 11, meshVarOffSSBO_); // 非均匀变体偏移表
        // per-variant Shader参数(uTexBase变体寻址/SSBO外形+飘落)
        // varTab判定=meshInfo.z<0(无uVarTabMask uniform);
        // uTexBase/uBehaviorAlias/uDynTexBase公共上传(动态类型数据驱动)
        if (variantSSBO_) {
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 13, variantSSBO_);
            uploadTypeUniforms(meshProgram_);
        }

        loc = myGetUniformLocation(meshProgram_, "uScreenSize");
        myUniform2f(loc, (float)screenW_, (float)screenH_);
        // 海洋3D对齐 (#9888): VS水下判定 uniforms
        loc = myGetUniformLocation(meshProgram_, "uOceanAlignA");
        if (loc >= 0) myUniform4fv(loc, 1, oceanAlignA_);
        loc = myGetUniformLocation(meshProgram_, "uOceanAlignB");
        if (loc >= 0) myUniform4fv(loc, 1, oceanAlignB_);
        loc = myGetUniformLocation(meshProgram_, "uOceanAlignC");
        if (loc >= 0) myUniform4fv(loc, 1, oceanAlignC_);
        // 世界域尺寸 — VS鱼群透视cameraDist/focalLen消费
        // (pos是世界域坐标, RT尺寸≠世界尺寸时persp跳变; worldW_≤0回退RT)
        loc = myGetUniformLocation(meshProgram_, "uWorldScreen");
        if (loc >= 0) myUniform2f(loc,
                                  (float)(worldW_ > 0 ? worldW_ : screenW_),
                                  (float)(worldH_ > 0 ? worldH_ : screenH_));
        // #2073: 鱼域取景相机后移量 — VS鱼群全图/全屏1:1平面推至域z最近端
        loc = myGetUniformLocation(meshProgram_, "uFishCamBack");
        if (loc >= 0) myUniform1f(loc, fishCamBack_);
        loc = myGetUniformLocation(meshProgram_, "uTextureAtlas");
        myUniform1i(loc, 0);
        loc = myGetUniformLocation(meshProgram_, "uAtlasCount");
        myUniform1i(loc, atlasCount_ > 0 ? atlasCount_ : 1);
        loc = myGetUniformLocation(meshProgram_, "uAtlasUVs[0]");
        if (loc >= 0 && atlasCount_ > 0)
            myUniform4fv(loc, atlasCount_, atlasUVs_);
        // 页号表=SSBO binding14(render开头统一上传绑定)
        loc = myGetUniformLocation(meshProgram_, "uTime");
        if (loc >= 0) myUniform1f(loc, env_.time);
        loc = myGetUniformLocation(meshProgram_, "uViewAngle");
        if (loc >= 0) myUniform1f(loc, viewAngle_);
        loc = myGetUniformLocation(meshProgram_, "uInsectDisplayMode");
        if (loc >= 0) myUniform1f(loc, insectDisplayMode_);
        loc = myGetUniformLocation(meshProgram_, "uTypeVfx[0]");
        if (loc >= 0) myUniform4fv(loc, kMaxParticleTypes, &typeVfx_[0][0]);
        // 昆虫per-emitter参数 (vfx/光照/各向异性/法线) — VS按粒子发射器索引读取
        loc = myGetUniformLocation(meshProgram_, "uEmitterWindCount");
        if (loc >= 0) myUniform1i(loc, emitterWindCount_);
        myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gpu_->emitterSSBO);
        // 云雾/烟雾 per-emitter 风致平流 — VS按粒子归属emitter计算
        // drive/风向(vWindDrv/vWindDir varying), FS密度场滚动不用全局uniform。
        // 仅需补传 per-type 风感度回退表(无归属粒子用)。
        {
            float wfTable[kMaxParticleTypes];
            for (int i = 0; i < kMaxParticleTypes; i++) {
                TypeParams tp = getDefaultParams((ParticleType)i);
                wfTable[i] = tp.windFactor;
            }
            for (const auto& em : emitters_) {
                int ti = (int)em.type;
                if (ti < 0 || ti >= kMaxParticleTypes) continue;
                if (em.windFactorOverride >= 0.0f)
                    wfTable[ti] = em.windFactorOverride;
            }
            loc = myGetUniformLocation(meshProgram_, "uTypeWindFactor[0]");
            if (loc >= 0) myUniform1fv(loc, kMaxParticleTypes, wfTable);
        }
        // per-type 光照/各向异性/法线数组 (per-emitter → per-type)
        loc = myGetUniformLocation(meshProgram_, "uTypeLight[0]");
        if (loc >= 0) myUniform4fv(loc, kMaxParticleTypes, &typeLight_[0][0]);
        loc = myGetUniformLocation(meshProgram_, "uTypeAniso[0]");
        if (loc >= 0) myUniform4fv(loc, kMaxParticleTypes, &typeAniso_[0][0]);
        loc = myGetUniformLocation(meshProgram_, "uTypeNormalWind[0]");
        if (loc >= 0) myUniform4fv(loc, kMaxParticleTypes, &typeNormalWind_[0][0]);
        {
            float gr = 0.2196f, gg = 0.7412f, gb = 0.9725f;
            for (auto& em : emitters_) {
                if (em.type != (int)ParticleType::Lightning) continue;
                gr = em.glowR; gg = em.glowG; gb = em.glowB;
                break;
            }
            loc = myGetUniformLocation(meshProgram_, "uLtGlow");
            if (loc >= 0) myUniform3f(loc, gr, gg, gb);
        }
        // 鏂瑰悜鍏夌収 (妫夎姳鐧戒簯鍚庡鐞嗙敤)
        loc = myGetUniformLocation(meshProgram_, "uLightDir");
        if (loc >= 0) myUniform3f(loc, lightDirRoll_, lightDirPitch_, lightDirStr_);
        // 全局环境光颜色(图片平均色) + 环境光系数
        loc = myGetUniformLocation(meshProgram_, "uEnvAmbient");
        if (loc >= 0) myUniform3f(loc, envAmbientR_, envAmbientG_, envAmbientB_);
        loc = myGetUniformLocation(meshProgram_, "uEnvAmbientCoef");
        if (loc >= 0) myUniform1f(loc, envAmbientCoef_);
        // 昼夜/天气光照色 (#10077): 方向光强度×亮度(VS) + PBR环境光色调
        // (装配处乘) + 受光出口×色调(FS)
        loc = myGetUniformLocation(meshProgram_, "uWeatherLight");
        if (loc >= 0) myUniform3f(loc, weatherLightR_, weatherLightG_, weatherLightB_);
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
        // 鱼群水波折射 (mode4固定位置) — 直采GL自有水波sim纹理 (零CPU上传)
        // 驱动模拟: 消费DX转发落点 + updateSim×1 (无水波emitter时零开销跳过)
        rippleStepSim();
        {
            const bool rAct = rippleSimReady_ && queryRippleActive();
            glActiveTexture(GL_TEXTURE0 + 5);
            if (rAct) glBindTexture(GL_TEXTURE_2D, rippleTex_[rippleRead_]);
            else glBindTexture(GL_TEXTURE_2D, 0);
            loc = myGetUniformLocation(meshProgram_, "uRippleHF");
            if (loc >= 0) myUniform1i(loc, 5);
            // B=[水波透视vfxE, 折射幅度perturbance, 0, 0] (main_dx11同源传入)
            float rB[4] = { ripplePersp_, ripplePerturbance_, 0.0f, 0.0f };
            loc = myGetUniformLocation(meshProgram_, "uRippleB");
            if (loc >= 0) myUniform4fv(loc, 1, rB);
            // C=[windDirX, windDirY, windAmp, 0] (风生微波, dx11ripples同源)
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
        // 鱼透视上小下大 — mesh VS消费uFishMaskRect
        // (鱼域→图片v坐标, 与physics maskLocal19同源)
        bindFishMaskRectUniforms(meshProgram_);
        // 各向异性参数 (从第一个emitter读取)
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
        glActiveTexture(GL_TEXTURE0);

        myBindVertexArray(gpu_->dummyVAO);
        const uint64_t mask = drawTypeMask_;  // 64类型位域
// Pass 1a0: 雪雹(t8)专属通道 — 二分draw
//   flake quad(billboard)与深度缓冲互相冲突 — LEQUAL对旧帧深度失败
//   (粒子漂移后新深度>旧深度) → 片元永久丢失。
//   flake是平面billboard无立体遮挡语义 → 独立无深度通道;
//   冰雹/陨石mesh(hv4-9)保留写深度(立体遮挡fish语义不变)。
//   无深度通道时flake全部确定性可见; 开深度→随机残迹。
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        if (meshCounts_[8] > 0 && (mask & (1ull << 8)) != 0) {
            // meshIdx已按深度bitonic排序, 前lastHailAlive_槽不保证是冰雹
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
// Pass 1a00: 鱼群(t6)专属通道 — 复刻冰雹机制: meshIdx共享链(sort/sentinel)对新类型
// 在部分帧序下不稳定导致整鱼不可见; fishIdx由compact直写不受sort影响, 直绘最稳。
// 守卫=行为域6的全部类型(registry查表: 内置鱼群+动态注册鱼类别);
// uCurrentType=-1(VS按粒子自身type寻址meshInfo[17+]自有mesh命名空间);
// draw=max(各鱼类单变体展开顶点数); 动态鱼已在VS合并pass剔除(防双绘)
        bool anyFishPass = false;
        int fishDrawVerts = 0;
        {
            auto& fishReg = ParticleRegistry::instance();
            for (int t = 0; t < kMaxParticleTypes; t++) {
                if (t != 6 && fishReg.behaviorOf(t) != 6) continue;
                if (meshCounts_[t] > 0 && (mask & (1ull << t)) != 0) {
                    anyFishPass = true;
                    int dc = (meshVarMaxVerts_[t] > 0) ? meshVarMaxVerts_[t]
                                                       : meshCounts_[t] / 10;
                    if (dc > fishDrawVerts) fishDrawVerts = dc;
                }
            }
        }
        if (anyFishPass) {
            // 临时把鱼群专属列表fishIdx(binding=10)绑到binding=6供VS读取, 画完恢复
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->fishIndexSSBO);
            loc = myGetUniformLocation(meshProgram_, "uCurrentType");
            myUniform1i(loc, -2);   // -2=鱼类专属pass混合模式(VS按粒子type寻址, 豁免动态鱼剔除)
            myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            // ── 鱼pass真z-test ──
            // ①清深度: 消stale跨帧深度毒害(旧帧鱼位置≠新帧, LEQUAL下边缘残迹闪烁;
            //   冰雹跨类型遮挡语义让位于鱼自身像素级正确遮挡)
            // ②显式enable test+LEQUAL+写深度: 背腹片投影重叠/鳍根埋入/眼球嵌体的
            //   真实像素遮挡, 配合FS背面剔除双保险
            glClear(0x00000100 /*GL_DEPTH_BUFFER_BIT*/);
            glEnable(GL_DEPTH_TEST);
            if (myDepthFunc) myDepthFunc(GL_LEQUAL);
            if (myDepthMask) myDepthMask(GL_TRUE);
            // 绘制范围=各鱼类最大单变体展开顶点数 (VS按粒子type+texIdxF偏移+nv裁剪)
            myDrawArraysInstanced(GL_TRIANGLES, 0, fishDrawVerts, lastFishAlive_);
            glDisable(GL_DEPTH_TEST);   // 恢复透明pass默认(不测不写)
            if (myDepthMask) myDepthMask(GL_FALSE);
            myBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gpu_->meshIndexSSBO);
        }
        // ===== Pass 1a00c: 不透明mesh类型真深度通道 (per-type数据驱动,
        // registry set_mesh_depth_mode=1; 先例=鱼pass/纸片Pass 1a01) =====
        // 场景: 静态布局粒子(如棋盘格)排序键(-z)全等 → bitonic结果随compact
        // 顺序逐帧翻转 → 粒子间交替覆盖遮挡错乱。本pass对该类类型的不透明
        // 粒子(VS按alpha≥0.5分流, uCurrentType=-3)清深度+LEQUAL+写深度
        // 硬遮挡=顺序无关像素级正确; 半透明粒子(玻璃等)仍走Pass 1a透明
        // 混合(材质透明度自动分流, 材质切换零同步)。放在合并pass前: 透明
        // 粒子(云雾/fx)后画恒浮于不透明块上, 层序语义与既有pass一致。
        {
            int opqDraw = 0;
            bool anyOpq = false;
            auto& regOpq = ParticleRegistry::instance();
            for (int t = 0; t < kMaxParticleTypes; t++) {
                if (meshCounts_[t] <= 0 || (mask & (1ull << t)) == 0) continue;
                // 专属pass类型/行为域6鱼不参与(自有深度通道)
                if (t == 3 || t == 8 || t == 9 || t == 10 || t == 13 ||
                    t == 14 || t == 15) continue;
                if (regOpq.behaviorOf(t) == 6) continue;
                if (!regOpq.meshDepthModeOf(t)) continue;
                anyOpq = true;
                int dc = (meshVarMaxVerts_[t] > 0) ? meshVarMaxVerts_[t]
                                                   : meshCounts_[t];
                if (dc > opqDraw) opqDraw = dc;
            }
            if (anyOpq) {
                loc = myGetUniformLocation(meshProgram_, "uCurrentType");
                myUniform1i(loc, -3);
                myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                glClear(0x00000100 /*GL_DEPTH_BUFFER_BIT*/);
                glEnable(GL_DEPTH_TEST);
                if (myDepthFunc) myDepthFunc(GL_LEQUAL);
                if (myDepthMask) myDepthMask(GL_TRUE);
                // GPU-driven: 实例数=lastMeshAlive_, VS按-3+alpha分流裁剪
                myDrawArraysInstanced(GL_TRIANGLES, 0, opqDraw, lastMeshAlive_);
                if (myDepthMask) myDepthMask(GL_FALSE);
                glDisable(GL_DEPTH_TEST);
                myUniform1i(loc, -1);
            }
        }
        // Pass 1a: 单draw-call渲染所有mesh类型 (shader中按粒子type自动选择mesh范围)
        // 合并前: 每种type一个draw call (最多9个), 合并后: 1个 draw call
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        // 透明面Z-sort — 关闭深度写入(避免透明面闪烁)
        // 昆虫翅膀绘制顺序由mesh顶点顺序保证: 后翅先画→前翅后画→前翅覆盖
        if (myDepthMask) myDepthMask(GL_FALSE);
        glDisable(GL_DEPTH_TEST);
        {
            // 计算Pass 1a需要渲染的最大顶点数 (合并变体type取单variant数)
            int maxDraw = 0;
            auto& regMerge = ParticleRegistry::instance();
            for (int t = 0; t < kMaxParticleTypes; t++) {
                if (meshCounts_[t] <= 0) continue;
                // t6鱼群改走mesh pass, 从排他列表移除 (t8仍由深度pass专属绘制)
                // t3纸片移出合并pass → 下方Pass 1a01真深度通道(防排序翻转闪烁)
                if (t == 3 || t == 8 || t == 9 || t == 10 || t == 13 || t == 14 || t == 15) continue;
                // 行为域6(内置t6+动态鱼类别)全由鱼类专属pass(真z-test)绘制,
                // 合并pass(无深度)再画一遍=远侧胸鳍/尾盖回身体上方(深度错乱) → 统一排除
                if (regMerge.behaviorOf(t) == 6) continue;
                if ((mask & (1ull << t)) == 0) continue;
                int dc = meshCounts_[t];
        if (t == (int)ParticleType::Insect || t == (int)ParticleType::Bird
         || t == (int)ParticleType::Fish || t == (int)ParticleType::SnowHail)
                    dc = (meshVarMaxVerts_[t] > 0) ? meshVarMaxVerts_[t] : meshCounts_[t] / 10; // 非均匀变体draw count=max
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
                // 正常pass (uHaloPass=0): 合并mesh类型主体绘制
                myDrawArraysInstanced(GL_TRIANGLES, 0, maxDraw, lastMeshAlive_);
            }
        }

        // ===== Pass 1a01: 纸片(t3)真深度通道 (防z-fighting) =====
        // 合并pass纯画家算法(cs_mesh_sort键=-z), 深折V形纸片间z接近→排序键
        // 几乎相等→bitonic结果随compact顺序每帧翻转→交替覆盖闪烁。
        // 纸片材质不透明→FS cutout(uPaperDepthPass=1,
        // a<0.5 discard)+写深度硬遮挡=顺序无关帧间稳定; 单纸两翼深度差极小时
        // LEQUAL+固定顶点序亦稳定。放合并pass后: 云雾(键-1e6沉底先画)仍在纸片
        // 颜色之下, 层序不变; 叶/瓣(不测深度)被纸片覆盖(罕见同场景, 记录)。
        // draw count=meshCounts_[3]全量: 纸片=单quad+VS shape变换架构(非10变体合并流)
        if (meshCounts_[3] > 0 && (mask & (1ull << 3)) != 0) {
            loc = myGetUniformLocation(meshProgram_, "uCurrentType");
            myUniform1i(loc, 3);
            GLint pdpLoc = myGetUniformLocation(meshProgram_, "uPaperDepthPass");
            if (pdpLoc >= 0) myUniform1i(pdpLoc, 1);
            // 清stale跨帧深度(纸片翻滚每帧位置变, LEQUAL对旧帧深度失败→残迹
            // 丢失, 雪flake同因); 雹/鱼像素已画入颜色缓冲, 清深度不影响
            glClear(0x00000100 /*GL_DEPTH_BUFFER_BIT*/);
            glEnable(GL_DEPTH_TEST);
            if (myDepthFunc) myDepthFunc(GL_LEQUAL);
            if (myDepthMask) myDepthMask(GL_TRUE);
            // GPU-driven: 实例数=lastMeshAlive_, VS按uCurrentType=3裁剪非纸片
            // draw count: 变体表模式取max变体宽(未来set_mesh), 均匀模式=单quad全量
            myDrawArraysInstanced(GL_TRIANGLES, 0,
                (meshVarMaxVerts_[3] > 0) ? meshVarMaxVerts_[3] : meshCounts_[3],
                lastMeshAlive_);
            if (myDepthMask) myDepthMask(GL_FALSE);
            glDisable(GL_DEPTH_TEST);
            if (pdpLoc >= 0) myUniform1i(pdpLoc, 0);
            myUniform1i(loc, -1);
        }
        myBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        myBindVertexArray(0);
    }
    rMark2(2);   // mesh pass完成(含t15体积raymarch)

    // ===== Pass 2: Billboard (Spark/Lightning/Fire/Firework; 飞鸟/鱼群走mesh pass) =====
    const uint64_t bbMask = (1ull << 4) | (1ull << 9) | (1ull << 10) | (1ull << 13);
    // 昆虫(type=16)的星尘粒子是type=4 Spark，由compute shader动态生成
    // 当有昆虫emitter时，即使没有独立的Spark emitter，也需要渲染Pass 2的Spark粒子
    // 飞鸟(type=5)同理走mesh pass, 不触发bbPass (除非并存火星/雪花等)
    // 雪雹(t8)的飞行拖尾/落地爆炸子粒子是type4(由cs_physics动态
    // fwAllocChild spawn) —
    // 纯陨石场景drawTypeMask只有bit8, 不开bb pass → 拖尾/爆炸火星永不渲染!
    const bool needBoltFx = (drawTypeMask_ & (1ull << 8)) != 0;
    const bool needBillboard = (drawTypeMask_ & bbMask) != 0 || (drawTypeMask_ & (1ull << 16)) != 0 || needBoltFx;
    // renderProgram懒加载(首用即载, 非启动关键路径)
    if (needBillboard && !gpu_->renderProgram)
        gpu_->renderProgram = glShaderCache::buildProgramVSFS(
            "particle_render", kVS_Particle(), kFS_Particle());
    if (needBillboard && gpu_->renderProgram) {
        glUseProgram(gpu_->renderProgram);
        loc = myGetUniformLocation(gpu_->renderProgram, "uScreenSize");
        myUniform2f(loc, (float)screenW_, (float)screenH_);
        // 海洋3D对齐 (#9888): VS水下判定 uniforms + 世界域尺寸
        loc = myGetUniformLocation(gpu_->renderProgram, "uOceanAlignA");
        if (loc >= 0) myUniform4fv(loc, 1, oceanAlignA_);
        loc = myGetUniformLocation(gpu_->renderProgram, "uOceanAlignB");
        if (loc >= 0) myUniform4fv(loc, 1, oceanAlignB_);
        loc = myGetUniformLocation(gpu_->renderProgram, "uOceanAlignC");
        if (loc >= 0) myUniform4fv(loc, 1, oceanAlignC_);
        loc = myGetUniformLocation(gpu_->renderProgram, "uWorldScreen");
        if (loc >= 0) myUniform2f(loc,
                                  (float)(worldW_ > 0 ? worldW_ : screenW_),
                                  (float)(worldH_ > 0 ? worldH_ : screenH_));
        loc = myGetUniformLocation(gpu_->renderProgram, "uTextureAtlas");
        myUniform1i(loc, 0);
        loc = myGetUniformLocation(gpu_->renderProgram, "uAtlasCount");
        myUniform1i(loc, atlasCount_ > 0 ? atlasCount_ : 1);
        loc = myGetUniformLocation(gpu_->renderProgram, "uAtlasUVs[0]");
        if (loc >= 0 && atlasCount_ > 0)
            myUniform4fv(loc, atlasCount_, atlasUVs_);
        // 页号表=SSBO binding14(render开头统一上传绑定)
        loc = myGetUniformLocation(gpu_->renderProgram, "uSkipMeshTypes");
        myUniform1i(loc, meshTotalVerts_ > 0 ? 1 : 0);
        loc = myGetUniformLocation(gpu_->renderProgram, "uTime");
        if (loc >= 0) myUniform1f(loc, env_.time);
        loc = myGetUniformLocation(gpu_->renderProgram, "uViewAngle");
        if (loc >= 0) myUniform1f(loc, viewAngle_);
        loc = myGetUniformLocation(gpu_->renderProgram, "uTypeVfx[0]");
        if (loc >= 0) myUniform4fv(loc, kMaxParticleTypes, &typeVfx_[0][0]);
        // per-type 光照/各向异性/法线数组 (per-emitter → per-type)
        loc = myGetUniformLocation(gpu_->renderProgram, "uTypeLight[0]");
        if (loc >= 0) myUniform4fv(loc, kMaxParticleTypes, &typeLight_[0][0]);
        loc = myGetUniformLocation(gpu_->renderProgram, "uTypeAniso[0]");
        if (loc >= 0) myUniform4fv(loc, kMaxParticleTypes, &typeAniso_[0][0]);
        loc = myGetUniformLocation(gpu_->renderProgram, "uTypeNormalWind[0]");
        if (loc >= 0) myUniform4fv(loc, kMaxParticleTypes, &typeNormalWind_[0][0]);
        // uTexBase等 per-type uniform(fs变体槽位查表零硬编码)
        uploadTypeUniforms(gpu_->renderProgram);
        loc = myGetUniformLocation(gpu_->renderProgram, "uEnvWind");
        // 面板风已per-emitter(VS读emitters[em].windEnv); uEnvWind仅传
        // 外部风(越界兜底=纯外部风)。env_.windBase恒0 — 粒子面板没有全局参数
        if (loc >= 0) myUniform2f(loc, env_.breezeWindX + env_.airwaveWindX, env_.breezeWindY + env_.airwaveWindY);
        // per-emitter 风: VS火焰歪斜按粒子所属emitter取面板风; 外部风(微风+声浪)全局叠加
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
        // 昼夜/天气光照色 (#10077; billboard 发光粒子 FS 不消费, 防御性上传)
        loc = myGetUniformLocation(gpu_->renderProgram, "uWeatherLight");
        if (loc >= 0) myUniform3f(loc, weatherLightR_, weatherLightG_, weatherLightB_);
        {
// 闪电光晕: 直接用emitter RGB (禁色相往返)
            float gr = 0.2196f, gg = 0.7412f, gb = 0.9725f;
            for (auto& em : emitters_) {
                if (em.type != (int)ParticleType::Lightning) continue;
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
        // 火焰细分网格pass — 单列×12行=72顶点 TRIANGLES, 弧线弯曲逐顶点求值
        // (单列禁中缝劈裂; 单quad对角线折角 → 多三角形平滑过渡)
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
    // Lua自注册管线渲染(render末 — mesh/bb pass后;
    // 各管线自管混合/深度状态, count[0]实例化绘制)
    if (!luaPipelines_.empty())
        luaPipelines_.renderVSFS(gpu_->dummyVAO, screenW_, screenH_,
                                 env_.time);
    // FXAA后处理(3D渲染抗锯齿, 默认开启) — 全部pass完成后对当前FBO
    // 颜色附件定向边滤波(messh硬边/方块棱线锯齿), interop/PBO两条上屏
    // 路径通吃(取当前绑定FBO自识别)
    if (fxaaEnabled_.load(std::memory_order_relaxed))
        applyFxaaPass(screenW_, screenH_);
    rMark2(3);   // bb pass完成
    if (rIdx <= 3 || (s_rT2[3] - s_rT2[0]) > 50.0)
        dbgPrint("[rndr#%d] head=%.1f sorts=%.1f mesh=%.1f bb=%.1f total=%.1f (meshAlive=%d bbAlive=%d)\n",
                 rIdx, s_rT2[4] - s_rT2[0], s_rT2[1] - s_rT2[4],
                 s_rT2[2] - s_rT2[1], s_rT2[3] - s_rT2[2],
                 s_rT2[3] - s_rT2[0], lastMeshAlive_, lastBbAlive_);

}

// ============================================================================
// FXAA后处理(3D渲染抗锯齿, 默认开启; FCC_FXAA=0可关)
// render()末对当前FBO颜色附件做FXAA 3.11 console定向边滤波:
//   Pass1: 目标纹理 →(fxaa)→ scratch FBO
//   Pass2: scratch  →(拷回)→ 原FBO
// 自识别当前绑定FBO(interop共享纹理/PBO回读FBO两条上屏路径通吃);
// 预乘RGBA整vec4滤波(采样各自带alpha权重, 混合一致无光晕);
// 平坦区直通(lMax-lMin阈值)零损耗; RT尺寸变化scratch惰性重建。
// 开销=2个全屏pass(RGBA采样×5+混合), 1080p≈0.3ms/2080Ti。
// ============================================================================
static const char* kFxaaVS = R"(#version 330 core
out vec2 vUV;
void main() {
    // 属性化无关全屏大三角: 3顶点(0,0)(2,0)(0,2), 屏内插值uv∈[0,1]
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    vUV = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
static const char* kFxaaFS = R"(#version 330 core
in vec2 vUV;
uniform sampler2D uTex;
uniform vec2 uInvSize;   // 1/宽, 1/高
out vec4 frag;
float fxLuma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
void main() {
    vec4 cM = texture(uTex, vUV);
    vec3 rgbNW = texture(uTex, vUV + vec2(-1.0, -1.0) * uInvSize).rgb;
    vec3 rgbNE = texture(uTex, vUV + vec2( 1.0, -1.0) * uInvSize).rgb;
    vec3 rgbSW = texture(uTex, vUV + vec2(-1.0,  1.0) * uInvSize).rgb;
    vec3 rgbSE = texture(uTex, vUV + vec2( 1.0,  1.0) * uInvSize).rgb;
    float lNW = fxLuma(rgbNW), lNE = fxLuma(rgbNE);
    float lSW = fxLuma(rgbSW), lSE = fxLuma(rgbSE);
    float lM  = fxLuma(cM.rgb);
    float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));
    float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
    // 平坦区直通(保alpha/颜色精确零损耗)
    if (lMax - lMin < max(0.0625 * lMax, 1.0 / 384.0)) { frag = cM; return; }
    vec2 dir = vec2(-((lNW + lNE) - (lSW + lSE)),
                     ((lNW + lSW) - (lNE + lSE)));
    float dirReduce = max((lNW + lNE + lSW + lSE) * 0.03125, 1.0 / 128.0);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, vec2(-8.0), vec2(8.0)) * uInvSize;
    vec4 rgbA = 0.5 * (texture(uTex, vUV + dir * (1.0 / 3.0 - 0.5))
                     + texture(uTex, vUV + dir * (2.0 / 3.0 - 0.5)));
    vec4 rgbB = rgbA * 0.5 + 0.25 * (texture(uTex, vUV + dir * -0.5)
                                   + texture(uTex, vUV + dir *  0.5));
    float lB = fxLuma(rgbB.rgb);
    frag = (lB < lMin || lB > lMax) ? rgbA : rgbB;
}
)";
static const char* kFxaaCopyFS = R"(#version 330 core
in vec2 vUV;
uniform sampler2D uTex;
out vec4 frag;
void main() { frag = texture(uTex, vUV); }
)";

void ParticleSystem::applyFxaaPass(int w, int h) {
    if (fxaaBroken_ || !gpu_ || w < 128 || h < 128) return;
    // 自识别当前draw FBO(默认帧缓冲0无颜色纹理→跳过)
    GLint curFbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &curFbo);
    if (curFbo == 0) return;
    GLint attType = 0, texId = 0;
    if (!myGetFramebufferAttachmentParameteriv) return;
    myGetFramebufferAttachmentParameteriv(
        GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        0x8210 /*GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE*/, &attType);
    if (attType != 0x1702 /*GL_TEXTURE*/) return;
    myGetFramebufferAttachmentParameteriv(
        GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        0x8211 /*GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME*/, &texId);
    if (!texId) return;
    // 程序惰性构建(失败一次永久停用, 防每帧报错刷屏)
    if (!fxaaProg_) {
        GLuint vs = compileShader(0x8B31 /*GL_VERTEX_SHADER*/, kFxaaVS);
        GLuint fs = compileShader(0x8B30 /*GL_FRAGMENT_SHADER*/, kFxaaFS);
        fxaaProg_ = (vs && fs) ? linkProgram({vs, fs}) : 0;
        GLuint cs = compileShader(0x8B30 /*GL_FRAGMENT_SHADER*/, kFxaaCopyFS);
        fxaaCopyProg_ = (vs && cs) ? linkProgram({vs, cs}) : 0;
        if (!fxaaProg_ || !fxaaCopyProg_) {
            fxaaBroken_ = true;
            dbgPrint("[particles] FXAA program build FAILED — disabled\n");
            return;
        }
        static bool s_fxaaEnvInit = false;
        if (!s_fxaaEnvInit) {
            s_fxaaEnvInit = true;
            const char* e = getenv("FCC_FXAA");
            if (e && e[0] == '0') fxaaEnabled_.store(false);
        }
    }
    // scratch纹理/FBO惰性重建(RT尺寸变化)
    if (fxaaW_ != w || fxaaH_ != h) {
        if (!fxaaTex_) glGenTextures(1, &fxaaTex_);
        if (!fxaaFbo_) myGenFramebuffers(1, &fxaaFbo_);
        glBindTexture(GL_TEXTURE_2D, fxaaTex_);
        myTexImage2D(GL_TEXTURE_2D, 0, 0x8058 /*GL_RGBA8*/, w, h, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812F /*CLAMP*/);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x812F /*CLAMP*/);
        myBindFramebuffer(GL_FRAMEBUFFER, fxaaFbo_);
        myFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, fxaaTex_, 0);
        myBindFramebuffer(GL_FRAMEBUFFER, (GLuint)curFbo);
        glBindTexture(GL_TEXTURE_2D, 0);
        fxaaW_ = w;
        fxaaH_ = h;
    }
    // 保存状态
    GLint prevVp[4];
    glGetIntegerv(GL_VIEWPORT, prevVp);
    GLint prevProg = 0, prevActive = 0, prevTex0 = 0;
    glGetIntegerv(0x8B8D /*GL_CURRENT_PROGRAM*/, &prevProg);
    glGetIntegerv(0x84E0 /*GL_ACTIVE_TEXTURE*/, &prevActive);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex0);
    GLboolean prevBlend = glIsEnabled(GL_BLEND);
    GLboolean prevDepth = glIsEnabled(GL_DEPTH_TEST);
    GLint prevDepthMask = 0;
    glGetIntegerv(0x0B72 /*GL_DEPTH_WRITEMASK*/, &prevDepthMask);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    if (myDepthMask) myDepthMask(GL_FALSE);
    // Pass1: 目标纹理 →(FXAA)→ scratch
    myBindFramebuffer(GL_FRAMEBUFFER, fxaaFbo_);
    glViewport(0, 0, w, h);
    glUseProgram(fxaaProg_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)texId);
    GLint loc = myGetUniformLocation(fxaaProg_, "uTex");
    if (loc >= 0) myUniform1i(loc, 0);
    loc = myGetUniformLocation(fxaaProg_, "uInvSize");
    if (loc >= 0) myUniform2f(loc, 1.0f / (float)w, 1.0f / (float)h);
    myBindVertexArray(gpu_->dummyVAO);
    myDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
    // Pass2: scratch →(拷回)→ 原FBO
    myBindFramebuffer(GL_FRAMEBUFFER, (GLuint)curFbo);
    glViewport(0, 0, w, h);
    glUseProgram(fxaaCopyProg_);
    glBindTexture(GL_TEXTURE_2D, fxaaTex_);
    loc = myGetUniformLocation(fxaaCopyProg_, "uTex");
    if (loc >= 0) myUniform1i(loc, 0);
    myDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
    myBindVertexArray(0);
    // 恢复状态
    glUseProgram((GLuint)prevProg);
    if (prevBlend) glEnable(GL_BLEND);
    if (prevDepth) glEnable(GL_DEPTH_TEST);
    if (myDepthMask) myDepthMask((GLboolean)prevDepthMask);
    glActiveTexture((GLenum)prevActive);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex0);
    glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
    myBindFramebuffer(GL_FRAMEBUFFER, (GLuint)curFbo);
}

// 回读type6鱼状态 — 每粒子8 floats
// (px,py,pz, vx,vy,vz, yaw, beatE); 全池拷贝后按type过滤(与上面两个读数同源)
int ParticleSystem::readFishStates(std::vector<float>& out, int maxN) const {
    out.clear();
    if (!gpu_ || !initialized_) return 0;
    int cnt = maxParticles_;
    int bytes = cnt * PARTICLE_FLOATS * (int)sizeof(float);
    std::vector<float> buf((size_t)cnt * PARTICLE_FLOATS, 0.0f);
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
        const float* pf = &buf[(size_t)i * PARTICLE_FLOATS];   // 32f/粒子
        if (pf[7] > 0.0f && pf[16] == 6.0f) {
            out.push_back(pf[0]);
            out.push_back(pf[1]);
            out.push_back(pf[2]);
            out.push_back(pf[4]);
            out.push_back(pf[5]);
            out.push_back(pf[6]);
            out.push_back(pf[15]);
            out.push_back(pf[9]);   // beatE(rotation.y)
        }
    }
    return (int)out.size() / 8;
}

// 生物网格统计回读: counterSSBO[83..86](CPU帧首清零, 本帧GPU累计)
int ParticleSystem::readBioStats(uint32_t outStats[4]) const {
    outStats[0] = outStats[1] = outStats[2] = outStats[3] = 0;
    if (!gpu_ || !initialized_) return 0;
    uint32_t cnt[4] = {0, 0, 0, 0};
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
    bool ok = false;
    if (myGetBufferSubData) {
        myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 83 * sizeof(uint32_t),
                           sizeof(cnt), cnt);
        ok = true;
    } else if (myMapBuffer) {
        uint32_t* ptr = (uint32_t*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
        if (ptr) {
            memcpy(cnt, ptr + 83, sizeof(cnt));
            if (myUnmapBuffer) myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
            ok = true;
        }
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (!ok) return 0;
    outStats[0] = cnt[0];   // gridless: 占位失败(满格新生儿)
    outStats[1] = cnt[1];   // blocked: 满格移动拒绝(滑动/回退)
    outStats[2] = cnt[2];   // eaten: 被捕食消亡
    outStats[3] = cnt[3];   // slotsPeak: 最大单鱼占用格数(大鱼分段指标)
    return 4;
}

// 行为域6粒子状态dump: 过滤behaviorOf(type)==6(内置鱼群+动态鱼缸),
// 回读pos/vel/size/type/texIdx — 邻近感知/逃离/群游行为诊断(RPC fish_dump)。
// 布局32f/粒子([0..23]主数据+[24..27]extra2+[28..31]extra3):
// [0..3]=posSize [4..7]=velLife [16]=typeColor.x [17]=typeColor.y
// maxScan=回读窗口上限(粒子数) — 活鱼集中在池前段(defrag有序), 8192窗口
// =1MB回读<1ms; 全池1M=128MB既慢又易撞rpcOnOwnerSync 10s超时。
int ParticleSystem::readFishDump(std::vector<FishDumpRow>& out, int maxN,
                                 int maxScan) const {
    out.clear();
    if (!gpu_ || !initialized_) return 0;
    int cnt = maxParticles_;
    if (maxScan > 0 && maxScan < cnt) {
        // 窗口精确化: 回读counter[81]=maxLiveSlot(活/待回收粒子索引上界,
        // defrag帧首收集) — 活鱼集中在[0,maxLive], 回读窗口=maxLive+1与
        // maxScan取大; 池1M全量=128MB回读既慢又易撞rpcOnOwnerSync 10s超时
        uint32_t ml = 0;
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->counterSSBO);
        if (myGetBufferSubData)
            myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 81 * sizeof(uint32_t),
                               sizeof(uint32_t), &ml);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        int win = (int)ml + 1 + 1024;   // +1024: defrag帧首与本帧emit出生的余量
        cnt = win < maxScan ? win : maxScan;
        if (cnt < 8192) cnt = 8192;
        if (cnt > maxParticles_) cnt = maxParticles_;
    }
    int bytes = cnt * PARTICLE_FLOATS * (int)sizeof(float);
    std::vector<float> buf((size_t)cnt * PARTICLE_FLOATS, 0.0f);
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
    auto& reg = ParticleRegistry::instance();
    for (int i = 0; i < cnt && (int)out.size() < maxN; i++) {
        float* pf = &buf[(size_t)i * PARTICLE_FLOATS];   // 32f/粒子
        if (pf[7] <= 0.0f) continue;                       // velLife.w=死亡
        if (pf[16] < 0.0f || pf[16] >= (float)kMaxParticleTypes) continue;
        int t = (int)pf[16];
        if (reg.behaviorOf(t) != (int)ParticleType::Fish) continue;   // 行为域6
        FishDumpRow r;
        r.x = pf[0]; r.y = pf[1]; r.z = pf[2];
        r.vx = pf[4]; r.vy = pf[5]; r.vz = pf[6];
        r.sz = pf[3];
        r.type = t;
        r.tex = pf[17];
        r.idx = i;          // 槽位号
        r.life = pf[7];     // 寿命
        r.extra3x = pf[28]; // 航点/年龄槽
        out.push_back(r);
    }
    return (int)out.size();
}

bool ParticleSystem::hasExternalWindConsumers() const {
    if (!initialized_) return false;
    for (const auto& em : emitters_) {
        if (em.type < 0) continue;
        // 火焰(type10)在外部风路径被豁免(仅VS歪斜), 不算消费者
        if (em.type == (int)ParticleType::Fire) continue;
        if (em.breezeScale > 0.0f || em.airwaveScale > 0.0f) return true;
    }
    return false;
}

// VS鱼尺寸公式全部输入单源快照(诊断用)
int ParticleSystem::dumpFishDiagnostics(std::vector<float>& out, int typeFilter,
                                        int maxFish, int* nTotal) const {
    out.clear();
    if (!gpu_ || !initialized_) return 0;
    if (maxFish < 1) maxFish = 1;
    if (maxFish > 20000) maxFish = 20000;
    const int cnt = maxParticles_;
    std::vector<float> buf((size_t)cnt * PARTICLE_FLOATS, 0.0f);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    bool ok = false;
    if (myGetBufferSubData) {
        myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, cnt * PARTICLE_FLOATS * (int)sizeof(float), buf.data());
        ok = true;
    } else if (myMapBuffer) {
        float* ptr = (float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
        if (ptr) {
            memcpy(buf.data(), ptr, (size_t)cnt * PARTICLE_FLOATS * sizeof(float));
            if (myUnmapBuffer) myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
            ok = true;
        }
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (!ok) return 0;
    // 活粒子槽: velLife.w>0, typeFilter>=0只留该type(测量无截断假象,
    // nTotal=过滤后总数不受maxFish截断), 每粒子原样拷32f(含尾部
    // extra2/extra3自定义状态槽, RPC报stride=32)
    int nFish = 0;
    int nAll = 0;
    for (int i = 0; i < cnt; i++) {
        if (buf[(size_t)i * PARTICLE_FLOATS + 7] > 0.0f) {
            if (typeFilter >= 0) {
                int ty = (int)(buf[(size_t)i * PARTICLE_FLOATS + 16] + 0.5f);
                if (ty != typeFilter) continue;
            }
            nAll++;
            if (nFish >= maxFish) continue;
            for (int k = 0; k < PARTICLE_FLOATS; k++)
                out.push_back(buf[(size_t)i * PARTICLE_FLOATS + k]);
            nFish++;
        }
    }
    if (nTotal) *nTotal = nAll;
    // env/uniform块(19): time, dt, ripplePersp, perturb, rAct, maskActive,
    // cx, cy, dw, dh, cosR, sinR, rtW, rtH, worldW, worldH, uvLocal, imgRectW, imgRectH
    out.push_back((float)env_.time);
    out.push_back(env_.deltaTime);
    out.push_back(ripplePersp_);
    out.push_back(ripplePerturbance_);
    out.push_back((rippleSimReady_ && queryRippleActive()) ? 1.0f : 0.0f);
    out.push_back(waterMaskActive_ ? 1.0f : 0.0f);
    out.push_back(waterMaskCenterX_);
    out.push_back(waterMaskCenterY_);
    out.push_back(waterMaskDispW_);
    out.push_back(waterMaskDispH_);
    out.push_back(waterMaskCosR_);
    out.push_back(waterMaskSinR_);
    out.push_back((float)screenW_);
    out.push_back((float)screenH_);
    out.push_back((float)worldW_);
    out.push_back((float)worldH_);
    out.push_back(maskUvLocal_ ? 1.0f : 0.0f);
    out.push_back(imgRectFbo_[2] > 1.0f ? imgRectFbo_[2] : 0.0f);
    out.push_back(imgRectFbo_[3] > 1.0f ? imgRectFbo_[3] : 0.0f);
    out.push_back(waterSpanTop_);   // env块19..20: 水域v区间
    out.push_back(waterSpanBot_);
    // env块21..32: 海洋3D对齐参数 (#9888 — CPU侧复算期望水线验证用)
    // A=(enable,camH,k,cPx) B=(horizonV,fovV,aspect,waveH) C=RT→图片UV仿射
    for (int i = 0; i < 4; i++) out.push_back(oceanAlignA_[i]);
    for (int i = 0; i < 4; i++) out.push_back(oceanAlignB_[i]);
    for (int i = 0; i < 4; i++) out.push_back(oceanAlignC_[i]);
    // Fish emitter块: [nEm] + 每emitter 11f(idx,mode,px,py,pz,sx,sy,sz,view,rate,vfxE,waterFish→12f)
    // 过滤门与uploadEmitterData waterFish判定同源(behaviorOf==6含动态
    // 鱼类型) — 动态鱼发射器位姿/水面鱼标志可dump验证。
    int nEm = 0;
    std::vector<float> emBlock;
    for (size_t ei = 0; ei < emitters_.size(); ei++) {
        const auto& em = emitters_[ei];
        if (em.type != (int)ParticleType::Fish &&
            !((int)em.type >= (int)ParticleType::Count &&
              ParticleRegistry::instance().behaviorOf((int)em.type) == 6))
            continue;
        emBlock.push_back((float)ei);
        emBlock.push_back((float)em.emitPositionMode);
        emBlock.push_back(em.posX); emBlock.push_back(em.posY); emBlock.push_back(em.posZ);
        emBlock.push_back(em.sizeX); emBlock.push_back(em.sizeY); emBlock.push_back(em.sizeZ);
        emBlock.push_back(em.viewAngle);
        emBlock.push_back(em.emitRate);
        emBlock.push_back(em.vfxE);
        emBlock.push_back(computeEmitterWaterFish(em.posX, em.posY, em.sizeX, em.sizeY));
        nEm++;
    }
    out.push_back((float)nEm);
    out.insert(out.end(), emBlock.begin(), emBlock.end());
    // 全发射器紧凑尾块(#9888视投影验证): [nEmAll] + 每emitter 3f
    // (idx, type, viewAngle) — 非鱼类发射器(叶/鸟/雹等)视角滑条离线
    // 复算Rx(Δ)渲染屏幕位置(粒子槽extra.y→emitter映射)
    out.push_back((float)emitters_.size());
    for (size_t ei = 0; ei < emitters_.size(); ei++) {
        out.push_back((float)ei);
        out.push_back((float)emitters_[ei].type);
        out.push_back(emitters_[ei].viewAngle);
    }
    return nFish;
}

// === 粒子轨迹记录器 ===
// 帧流: [tSec, n] + n×22f (pos3, vel3, yaw, pitch, roll, size, life, seed,
// variant, type, slot, angVel.x, shapeParam, rollVel, initLife, hue, 0,
// alignDeg=速度与头部朝向水平夹角(带符号°), spd3=3D速率, 保留)
bool ParticleSystem::trackStart(float intervalSec, float maxSec,
                                int typeFilter, int maxFrames) {
    if (!gpu_ || !initialized_) return false;
    trackInterval_ = std::max(intervalSec, 0.016f);
    trackMaxSec_ = maxSec > 0.0f ? maxSec : 60.0f;
    trackTypeFilter_ = typeFilter;
    trackMaxFrames_ = maxFrames > 0 ? maxFrames : 600;
    trackData_.clear();
    trackFrames_ = 0;
    trackAccum_ = 0.0f;
    trackElapsed_ = 0.0;
    trackActive_ = true;
    return true;
}

bool ParticleSystem::trackStop() {
    trackActive_ = false;
    return true;
}

bool ParticleSystem::trackStatus(int& frames, float& elapsedSec, bool& active) const {
    frames = trackFrames_;
    elapsedSec = (float)trackElapsed_;
    active = trackActive_;
    return true;
}

bool ParticleSystem::trackExport(std::vector<float>& out, int& frames) const {
    out = trackData_;
    frames = trackFrames_;
    return true;
}

void ParticleSystem::trackSample() {
    if (!trackActive_ || !gpu_ || !initialized_) return;
    const int cnt = maxParticles_;
    std::vector<float> buf((size_t)cnt * PARTICLE_FLOATS, 0.0f);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, gpu_->particleSSBO);
    bool ok = false;
    if (myGetBufferSubData) {
        myGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                           cnt * PARTICLE_FLOATS * (int)sizeof(float), buf.data());
        ok = true;
    } else if (myMapBuffer) {
        float* ptr = (float*)myMapBuffer(GL_SHADER_STORAGE_BUFFER, GL_READ_ONLY);
        if (ptr) {
            memcpy(buf.data(), ptr, (size_t)cnt * PARTICLE_FLOATS * sizeof(float));
            if (myUnmapBuffer) myUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
            ok = true;
        }
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (!ok) return;

    const size_t kStride = 25;
    std::vector<float> frame;
    frame.reserve(2 + (size_t)cnt * kStride);
    frame.push_back((float)trackElapsed_);
    frame.push_back(0.0f);                              // n占位(frame[1]回填)
    int n = 0;
    for (int i = 0; i < cnt; i++) {
        const float* b = &buf[(size_t)i * PARTICLE_FLOATS];  // 32f/粒子
        if (b[7] <= 0.0f) continue;                       // velLife.w=life
        int type = (int)b[16];                            // typeColor.x
        if (trackTypeFilter_ >= 0 && type != trackTypeFilter_) continue;
        frame.push_back(b[0]);  frame.push_back(b[1]);  frame.push_back(b[2]);
        frame.push_back(b[4]);  frame.push_back(b[5]);  frame.push_back(b[6]);
        frame.push_back(b[15]);                          // yaw = angVel.w
        frame.push_back(b[9]);                           // rotation.y(鱼=beatE尾摆能量)
        frame.push_back(b[8]);                           // roll = rotation.x
        frame.push_back(b[3]);                           // size = posSize.w
        frame.push_back(b[7]);                           // life
        frame.push_back(b[13]);                          // seed = angVel.y
        frame.push_back(b[17]);                          // variant = typeColor.y
        frame.push_back(b[16]);                          // type
        frame.push_back((float)i);                       // slot
        frame.push_back(b[12]);                          // angVel.x = yawEMA cos
        frame.push_back(b[14]);                          // shapeParam = angVel.z
        frame.push_back(b[11]);                          // rotation.w = yawEMA sin
        frame.push_back(b[10]);                          // initLife = rotation.z
        frame.push_back(b[18]);                          // typeColor.z(鱼=pitchEMA-4编码)
        // 速度与头部朝向水平夹角(带符号°): 头=(−sin yaw,−cos yaw),
        // cos=点积, sin=叉积符号; 速度水平分量过小时记0°
        {
            float vx = b[4], vz = b[6], yaw = b[15];
            float hx = -std::sin(yaw), hz = -std::cos(yaw);
            float sxz = std::sqrt(vx * vx + vz * vz);
            float aDeg = 0.0f;
            if (sxz > 1e-4f) {
                float cs = (vx * hx + vz * hz) / sxz;
                float sn = (vx * hz - vz * hx) / sxz;
                aDeg = std::atan2(sn, cs) * (180.0f / 3.14159265f);
            }
            frame.push_back(aDeg);
        }
        float spd3 = std::sqrt(b[4] * b[4] + b[5] * b[5] + b[6] * b[6]);
        frame.push_back(spd3);
        // 状态机状态: yawEMA=atan2(sin槽,cos槽)(权威朝向EMA), pitchEMA=typeColor.z+4
        frame.push_back(std::atan2(b[11], b[12]) * (180.0f / 3.14159265f));
        frame.push_back(b[18] + 4.0f);
        // 真实渲染朝向与速度的3D夹角: 渲染头=Ry(yaw)Rx(pEMA)(0,0,-1)
        //   =(−cosP·sinYaw, sinP, −cosP·cosYaw), pEMA编码域守卫与VS一致
        {
            float rawH = b[18];
            float pE = (rawH > -6.0f && rawH < -2.6f)
                     ? std::max(-1.30f, std::min(1.30f, rawH + 4.0f)) : 0.0f;
            float spE = std::sin(pE), cpE = std::cos(pE);
            float yawH = b[15];
            float nx = -cpE * std::sin(yawH);
            float ny = spE;
            float nz = -cpE * std::cos(yawH);
            float rDeg = 0.0f;
            if (spd3 > 1e-4f) {
                float dot = (b[4] * nx + b[5] * ny + b[6] * nz) / spd3;
                dot = std::max(-1.0f, std::min(1.0f, dot));
                rDeg = std::acos(dot) * (180.0f / 3.14159265f);
            }
            frame.push_back(rDeg);
        }
        n++;
    }
    frame[1] = (float)n;
    trackData_.insert(trackData_.end(), frame.begin(), frame.end());
    trackFrames_++;
    if (trackFrames_ >= trackMaxFrames_ || trackElapsed_ >= trackMaxSec_)
        trackActive_ = false;
}

} // namespace particles
