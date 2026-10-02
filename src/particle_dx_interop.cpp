// ============================================================================
// GL ↔ DX11 零拷贝 (WGL_NV_DX_interop2) — NVIDIA 上粒子叠加无 CPU 回读
// ============================================================================
#ifdef FCC_USE_DX11

#include "particle_dx_interop.h"
#include "dx11_context.h"
#include "log.h"

#include <GLFW/glfw3.h>
#include <d3d11.h>
#include <cstring>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_RENDERBUFFER
#define GL_RENDERBUFFER 0x8D41
#endif
#ifndef GL_TEXTURE_2D
#define GL_TEXTURE_2D 0x0DE1
#endif
// interop FBO 深度附件 — 只挂 COLOR0 时无深度缓冲, 深度状态在 DX11 主路径
// 全部无效(透明/不透明粒子交叠闪烁)。挂 GL_DEPTH_COMPONENT24 renderbuffer
// (纯GL侧资源, 不参与DX共享)后深度语义全路径生效: 鱼群/纸片像素级硬遮挡
// 跨后端一致。
#ifndef GL_DEPTH_ATTACHMENT
#define GL_DEPTH_ATTACHMENT 0x8D00
#endif
#ifndef GL_DEPTH_COMPONENT24
#define GL_DEPTH_COMPONENT24 0x81A6
#endif
#ifndef WGL_ACCESS_WRITE_DISCARD_NV
#define WGL_ACCESS_READ_ONLY_NV 0x0000
#define WGL_ACCESS_READ_WRITE_NV 0x0001
#define WGL_ACCESS_WRITE_DISCARD_NV 0x0002
#endif

extern "C" uint32_t dx11CreateSharedColorTexture(int w, int h, void** outTex2D);
extern "C" void dx11DestroyTexture(uint32_t handle);
extern "C" void dx11WaitGpuIdle();

typedef void*(__stdcall* PFN_wglDXOpenDeviceNV)(void*);
typedef int(__stdcall* PFN_wglDXCloseDeviceNV)(void*);
typedef void*(__stdcall* PFN_wglDXRegisterObjectNV)(void*, void*, unsigned int, unsigned int, unsigned int);
typedef int(__stdcall* PFN_wglDXUnregisterObjectNV)(void*, void*);
typedef int(__stdcall* PFN_wglDXLockObjectsNV)(void*, int, void**);
typedef int(__stdcall* PFN_wglDXUnlockObjectsNV)(void*, int, void**);
typedef int(__stdcall* PFN_wglDXSetResourceShareHandleNV)(void*, void*);

static PFN_wglDXOpenDeviceNV pOpenDev = nullptr;
static PFN_wglDXCloseDeviceNV pCloseDev = nullptr;
static PFN_wglDXRegisterObjectNV pRegister = nullptr;
static PFN_wglDXUnregisterObjectNV pUnregister = nullptr;
static PFN_wglDXLockObjectsNV pLock = nullptr;
static PFN_wglDXUnlockObjectsNV pUnlock = nullptr;
static bool s_probeDone = false;
static bool s_probeOk = false;

typedef void (*PFN_glGenFramebuffers)(int, unsigned int*);
typedef void (*PFN_glDeleteFramebuffers)(int, const unsigned int*);
typedef void (*PFN_glBindFramebuffer)(unsigned int, unsigned int);
typedef void (*PFN_glFramebufferTexture2D)(unsigned int, unsigned int, unsigned int, unsigned int, int);
typedef void (*PFN_glGenTextures)(int, unsigned int*);
typedef void (*PFN_glDeleteTextures)(int, const unsigned int*);
typedef void (*PFN_glBindTexture)(unsigned int, unsigned int);
typedef void (*PFN_glTexParameteri)(unsigned int, unsigned int, int);
typedef void (*PFN_glFlush)(void);
// 深度附件 (GL 2.0+ 核心, 任何4.x上下文必有)
typedef void (*PFN_glGenRenderbuffers)(int, unsigned int*);
typedef void (*PFN_glDeleteRenderbuffers)(int, const unsigned int*);
typedef void (*PFN_glBindRenderbuffer)(unsigned int, unsigned int);
typedef void (*PFN_glRenderbufferStorage)(unsigned int, unsigned int, int, int);
typedef void (*PFN_glFramebufferRenderbuffer)(unsigned int, unsigned int, unsigned int, unsigned int);
typedef int (*PFN_glCheckFramebufferStatus)(unsigned int);

static PFN_glGenFramebuffers pGenFBO = nullptr;
static PFN_glDeleteFramebuffers pDelFBO = nullptr;
static PFN_glBindFramebuffer pBindFBO = nullptr;
static PFN_glFramebufferTexture2D pFBOTex = nullptr;
static PFN_glFlush pFlush = nullptr;
static PFN_glGenRenderbuffers pGenRb = nullptr;
static PFN_glDeleteRenderbuffers pDelRb = nullptr;
static PFN_glBindRenderbuffer pBindRb = nullptr;
static PFN_glRenderbufferStorage pRbStorage = nullptr;
static PFN_glFramebufferRenderbuffer pFboRb = nullptr;
static PFN_glCheckFramebufferStatus pCheckFbo = nullptr;

static HANDLE nvDxMutex() {
  static HANDLE h = CreateMutexW(nullptr, FALSE, L"Local\\fccNvDxLock");
  return h;
}

bool particleInteropProbe() {
  if (s_probeDone)
    return s_probeOk;
  s_probeDone = true;
  pOpenDev = (PFN_wglDXOpenDeviceNV)glfwGetProcAddress("wglDXOpenDeviceNV");
  pCloseDev = (PFN_wglDXCloseDeviceNV)glfwGetProcAddress("wglDXCloseDeviceNV");
  pRegister = (PFN_wglDXRegisterObjectNV)glfwGetProcAddress("wglDXRegisterObjectNV");
  pUnregister = (PFN_wglDXUnregisterObjectNV)glfwGetProcAddress("wglDXUnregisterObjectNV");
  pLock = (PFN_wglDXLockObjectsNV)glfwGetProcAddress("wglDXLockObjectsNV");
  pUnlock = (PFN_wglDXUnlockObjectsNV)glfwGetProcAddress("wglDXUnlockObjectsNV");
  pGenFBO = (PFN_glGenFramebuffers)glfwGetProcAddress("glGenFramebuffers");
  pDelFBO = (PFN_glDeleteFramebuffers)glfwGetProcAddress("glDeleteFramebuffers");
  pBindFBO = (PFN_glBindFramebuffer)glfwGetProcAddress("glBindFramebuffer");
  pFBOTex = (PFN_glFramebufferTexture2D)glfwGetProcAddress("glFramebufferTexture2D");
  pFlush = (PFN_glFlush)glfwGetProcAddress("glFlush");
  pGenRb = (PFN_glGenRenderbuffers)glfwGetProcAddress("glGenRenderbuffers");
  pDelRb = (PFN_glDeleteRenderbuffers)glfwGetProcAddress("glDeleteRenderbuffers");
  pBindRb = (PFN_glBindRenderbuffer)glfwGetProcAddress("glBindRenderbuffer");
  pRbStorage = (PFN_glRenderbufferStorage)glfwGetProcAddress("glRenderbufferStorage");
  pFboRb = (PFN_glFramebufferRenderbuffer)glfwGetProcAddress("glFramebufferRenderbuffer");
  pCheckFbo = (PFN_glCheckFramebufferStatus)glfwGetProcAddress("glCheckFramebufferStatus");
  s_probeOk = pOpenDev && pCloseDev && pRegister && pUnregister && pLock && pUnlock &&
              pGenFBO && pDelFBO && pBindFBO && pFBOTex;
  dbgPrint("[particle_interop] WGL_NV_DX_interop2 %s\n", s_probeOk ? "OK" : "unavailable (fallback PBO)");
  return s_probeOk;
}

bool particleInteropOpen(ParticleDxInterop& io) {
  particleInteropClose(io);
  if (!particleInteropProbe() || !g_dx11.device)
    return false;
  // 跨卡保护: WGL_NV_DX_interop 要求 GL 上下文与 D3D 设备同物理 GPU。
  // 跨卡时 wglDXOpenDeviceNV 可能成功而 Register/Lock 必失败(半失败态,
  // 实测双N卡); 主动禁用走 PBO 回读(调用方已有该回退路径)。
  const char* glRenderer = dx11CurrentGlRenderer();
  if (!dx11GlSameAdapter(glRenderer)) {
    static bool s_crossLogged = false;   // 防多路径重试刷屏
    if (!s_crossLogged) {
      s_crossLogged = true;
      dbgPrint("[particle_interop] GL卡(%s) != D3D卡(%s) → interop禁用, 走PBO回读"
               " (图形设置指定了无显示输出的卡; GL无法跨卡)\n",
               glRenderer ? glRenderer : "?", dx11DeviceAdapterName());
    }
    return false;
  }
  io.dxDevice = pOpenDev(g_dx11.device);
  if (!io.dxDevice) {
    dbgPrint("[particle_interop] wglDXOpenDeviceNV failed\n");
    return false;
  }
  io.available = true;
  return true;
}

void particleInteropClose(ParticleDxInterop& io) {
  particleInteropUnlock(io);
  if (io.dxObject && io.dxDevice && pUnregister) {
    pUnregister(io.dxDevice, io.dxObject);
    io.dxObject = nullptr;
  }
  // 先删深度renderbuffer再删FBO
  if (io.glDepthRb && pDelRb) {
    pDelRb(1, &io.glDepthRb);
    io.glDepthRb = 0;
  }
  if (io.glFbo && pDelFBO) {
    pDelFBO(1, &io.glFbo);
    io.glFbo = 0;
  }
  if (io.glTex) {
    typedef void (*PFN_delTex)(int, const unsigned int*);
    static PFN_delTex pDelTex = (PFN_delTex)glfwGetProcAddress("glDeleteTextures");
    if (pDelTex)
      pDelTex(1, &io.glTex);
    io.glTex = 0;
  }
  if (io.dxTexId) {
    dx11DestroyTexture(io.dxTexId);
    io.dxTexId = 0;
  }
  io.d3dTex = nullptr;
  io.w = io.h = 0;
  if (io.dxDevice && pCloseDev) {
    pCloseDev(io.dxDevice);
    io.dxDevice = nullptr;
  }
  io.available = false;
}

bool particleInteropEnsureSize(ParticleDxInterop& io, int w, int h) {
  if (!io.dxDevice || w < 1 || h < 1)
    return false;
  if (io.dxTexId && io.w == w && io.h == h && io.dxObject)
    return true;

  dx11WaitGpuIdle();

  // 注销旧 GL 注册与纹理
  if (io.dxObject && pUnregister) {
    pUnregister(io.dxDevice, io.dxObject);
    io.dxObject = nullptr;
  }
  if (io.glDepthRb && pDelRb) { // 旧深度附件
    pDelRb(1, &io.glDepthRb);
    io.glDepthRb = 0;
  }
  if (io.glFbo && pDelFBO) {
    pDelFBO(1, &io.glFbo);
    io.glFbo = 0;
  }
  if (io.glTex) {
    typedef void (*PFN_delTex)(int, const unsigned int*);
    static PFN_delTex pDelTex = (PFN_delTex)glfwGetProcAddress("glDeleteTextures");
    if (pDelTex)
      pDelTex(1, &io.glTex);
    io.glTex = 0;
  }
  if (io.dxTexId) {
    dx11DestroyTexture(io.dxTexId);
    io.dxTexId = 0;
  }
  io.d3dTex = nullptr;

  void* d3dTex = nullptr;
  uint32_t texId = dx11CreateSharedColorTexture(w, h, &d3dTex);
  if (!texId || !d3dTex) {
    dbgPrint("[particle_interop] create shared DX texture failed %dx%d\n", w, h);
    io.available = false;
    return false;
  }

  typedef void (*PFN_genTex)(int, unsigned int*);
  typedef void (*PFN_bindTex)(unsigned int, unsigned int);
  static PFN_genTex pGenTex = (PFN_genTex)glfwGetProcAddress("glGenTextures");
  static PFN_bindTex pBindTex = (PFN_bindTex)glfwGetProcAddress("glBindTexture");
  if (!pGenTex || !pBindTex) {
    dx11DestroyTexture(texId);
    return false;
  }

  unsigned int glName = 0;
  pGenTex(1, &glName);
  // 空名字即可，内容由 DX 资源提供
  pBindTex(GL_TEXTURE_2D, glName);

  void* obj = pRegister(io.dxDevice, d3dTex, glName, GL_TEXTURE_2D, WGL_ACCESS_WRITE_DISCARD_NV);
  if (!obj) {
    // 回退 READ_WRITE
    obj = pRegister(io.dxDevice, d3dTex, glName, GL_TEXTURE_2D, WGL_ACCESS_READ_WRITE_NV);
  }
  if (!obj) {
    dbgPrint("[particle_interop] wglDXRegisterObjectNV failed\n");
    typedef void (*PFN_delTex)(int, const unsigned int*);
    static PFN_delTex pDelTex = (PFN_delTex)glfwGetProcAddress("glDeleteTextures");
    if (pDelTex)
      pDelTex(1, &glName);
    dx11DestroyTexture(texId);
    io.available = false;
    return false;
  }

  unsigned int fbo = 0;
  pGenFBO(1, &fbo);
  pBindFBO(GL_FRAMEBUFFER, fbo);
  pFBOTex(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, glName, 0);

  // 挂24bit深度附件 — 深度是纯GL侧renderbuffer,
  // 不参与DX共享(WGL只锁颜色纹理), 对DX11零影响。挂上后:
  //  - 鱼群(t6)/纸片(t3)深度通道(glClear+LEQUAL+写深度硬遮挡)在本路径生效
  //  - renderToBoundFBO帧首清深度有真实落点
  bool depthOk = false;
  if (pGenRb && pDelRb && pBindRb && pRbStorage && pFboRb) {
    unsigned int depthRb = 0;
    pGenRb(1, &depthRb);
    pBindRb(GL_RENDERBUFFER, depthRb);
    pRbStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);
    pBindRb(GL_RENDERBUFFER, 0);
    pFboRb(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthRb);
    io.glDepthRb = depthRb;
    depthOk = true;
  }
  if (pCheckFbo) {
    unsigned int st = (unsigned int)pCheckFbo(GL_FRAMEBUFFER);
    dbgPrint("[particle_interop] fbo %dx%d depth=%s status=0x%X%s\n", w, h,
             depthOk ? "D24" : "none", st,
             st == 0x8CD5 ? "" : "  !!! INCOMPLETE");
  }
  pBindFBO(GL_FRAMEBUFFER, 0);

  io.dxTexId = texId;
  io.d3dTex = d3dTex;
  io.glTex = glName;
  io.glFbo = fbo;
  io.dxObject = obj;
  io.w = w;
  io.h = h;
  io.available = true;
  dbgPrint("[particle_interop] shared %dx%d ready (zero-copy)\n", w, h);
  return true;
}

bool particleInteropBegin(ParticleDxInterop& io) {
  if (!io.available || !io.dxObject || !io.dxDevice)
    return false;
  HANDLE mtx = nvDxMutex();
  if (mtx) WaitForSingleObject(mtx, INFINITE);
  io.mutexHeld = true;
  void* objs[1] = {io.dxObject};
  if (!pLock(io.dxDevice, 1, objs)) {
    if (mtx) ReleaseMutex(mtx);
    io.mutexHeld = false;
    return false;
  }
  pBindFBO(GL_FRAMEBUFFER, io.glFbo);
  return true;
}

void particleInteropEnd(ParticleDxInterop& io) {
  if (!io.dxObject || !io.dxDevice)
    return;
  pBindFBO(GL_FRAMEBUFFER, 0);
  if (pFlush)
    pFlush();
  void* objs[1] = {io.dxObject};
  pUnlock(io.dxDevice, 1, objs);
}

void particleInteropUnlock(ParticleDxInterop& io) {
  if (!io.mutexHeld)
    return;
  HANDLE mtx = nvDxMutex();
  if (mtx) ReleaseMutex(mtx);
  io.mutexHeld = false;
}

#endif // FCC_USE_DX11
