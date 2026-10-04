#ifdef _WIN32
#include "video_gpu_dx11.h"
#include "../log.h"
#include "../gl_gpu_route.h"  // GL/D3D 同卡判定 + 显示器路由(header-only)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <GL/gl.h>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <string>
#include <mutex>
#include <condition_variable>

extern void pluginLog(const char* fmt, ...);
bool fccPluginWaitDx11Copies(int maxMs);

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_LINEAR
#define GL_LINEAR 0x2601
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_COLOR_BUFFER_BIT
#define GL_COLOR_BUFFER_BIT 0x00004000
#endif
#ifndef GL_NO_ERROR
#define GL_NO_ERROR 0
#endif
#ifndef GL_BLEND
#define GL_BLEND 0x0BE2
#endif
#ifndef GL_TEXTURE_2D
#define GL_TEXTURE_2D 0x0DE1
#endif
#ifndef GL_RGBA
#define GL_RGBA 0x1908
#endif
#ifndef GL_UNSIGNED_BYTE
#define GL_UNSIGNED_BYTE 0x1401
#endif
#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#endif
#ifndef GL_NEAREST
#define GL_NEAREST 0x2600
#endif
#ifndef GL_ALL_BARRIER_BITS
#define GL_ALL_BARRIER_BITS 0xFFFFFFFFu
#endif
#ifndef GL_TEXTURE_TILING_EXT
#define GL_TEXTURE_TILING_EXT 0x9580
#define GL_OPTIMAL_TILING_EXT 0x9584
#endif
#ifndef WGL_CONTEXT_MAJOR_VERSION_ARB
#define WGL_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB 0x2092
#define WGL_CONTEXT_PROFILE_MASK_ARB 0x9126
#define WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB 0x00000002
#endif
#ifndef WGL_ACCESS_READ_WRITE_NV
#define WGL_ACCESS_READ_ONLY_NV 0x0000
#define WGL_ACCESS_READ_WRITE_NV 0x0001
#define WGL_ACCESS_WRITE_DISCARD_NV 0x0002
#endif
#define GL_HANDLE_TYPE_D3D11_IMAGE_EXT 0x958B
#define GL_HANDLE_TYPE_D3D11_IMAGE_KMT_EXT 0x958C
#define GL_DEDICATED_MEMORY_OBJECT_EXT 0x9581
#ifndef DXGI_SHARED_RESOURCE_READ
#define DXGI_SHARED_RESOURCE_READ 0x80000000L
#define DXGI_SHARED_RESOURCE_WRITE 1
#endif

typedef unsigned long long GLuint64EXT;
typedef HGLRC (WINAPI *PFN_wglCreateContextAttribsARB)(HDC, HGLRC, const int*);
typedef void (APIENTRY *PFN_glGenTextures)(GLsizei, GLuint*);
typedef void (APIENTRY *PFN_glDeleteTextures)(GLsizei, const GLuint*);
typedef void (APIENTRY *PFN_glBindTexture)(GLenum, GLuint);
typedef void (APIENTRY *PFN_glTexParameteri)(GLenum, GLenum, GLint);
typedef void (APIENTRY *PFN_glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*);
typedef void (APIENTRY *PFN_glGenFramebuffers)(GLsizei, GLuint*);
typedef void (APIENTRY *PFN_glDeleteFramebuffers)(GLsizei, const GLuint*);
typedef void (APIENTRY *PFN_glBindFramebuffer)(GLenum, GLuint);
typedef void (APIENTRY *PFN_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (APIENTRY *PFN_glCheckFramebufferStatus)(GLenum);
typedef void (APIENTRY *PFN_glFlush)(void);
typedef void (APIENTRY *PFN_glFinish)(void);
typedef void (APIENTRY *PFN_glViewport)(GLint, GLint, GLsizei, GLsizei);
typedef void (APIENTRY *PFN_glClearColor)(float, float, float, float);
typedef void (APIENTRY *PFN_glClear)(GLbitfield);
typedef void (APIENTRY *PFN_glDisable)(GLenum);
typedef GLenum (APIENTRY *PFN_glGetError)(void);
typedef void (APIENTRY *PFN_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*);
typedef void (APIENTRY *PFN_glGenMemoryObjectsEXT)(GLsizei, GLuint*);
typedef void (APIENTRY *PFN_glDeleteMemoryObjectsEXT)(GLsizei, const GLuint*);
typedef void (APIENTRY *PFN_glMemoryObjectParameterivEXT)(GLuint, GLenum, const GLint*);
typedef void (APIENTRY *PFN_glImportMemoryWin32HandleEXT)(GLuint, GLuint64EXT, GLenum, void*);
typedef void (APIENTRY *PFN_glTexStorageMem2DEXT)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLuint, GLuint64EXT);
typedef void*(WINAPI *PFN_wglDXOpenDeviceNV)(void*);
typedef int (WINAPI *PFN_wglDXCloseDeviceNV)(void*);
typedef void*(WINAPI *PFN_wglDXRegisterObjectNV)(void*, void*, GLuint, GLenum, GLenum);
typedef int (WINAPI *PFN_wglDXUnregisterObjectNV)(void*, void*);
typedef int (WINAPI *PFN_wglDXLockObjectsNV)(void*, GLint, void**);
typedef int (WINAPI *PFN_wglDXUnlockObjectsNV)(void*, GLint, void**);
typedef int (WINAPI *PFN_wglDXSetResourceShareHandleNV)(void*, void*);
typedef void (APIENTRY *PFN_glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
typedef void (APIENTRY *PFN_glMemoryBarrier)(GLbitfield);
typedef struct __GLsync* GLsync;
typedef GLsync (APIENTRY *PFN_glFenceSync)(GLenum, GLbitfield);
typedef GLenum (APIENTRY *PFN_glClientWaitSync)(GLsync, GLbitfield, unsigned long long);
typedef void (APIENTRY *PFN_glDeleteSync)(GLsync);
#ifndef GL_SYNC_GPU_COMMANDS_COMPLETE
#define GL_SYNC_GPU_COMMANDS_COMPLETE 0x9117
#define GL_SYNC_FLUSH_COMMANDS_BIT 0x00000001
#define GL_ALREADY_SIGNALED 0x911A
#define GL_TIMEOUT_EXPIRED 0x911B
#define GL_CONDITION_SATISFIED 0x911C
#define GL_WAIT_FAILED 0x911D
#endif

static PFN_glGenTextures pGenTex = nullptr;
static PFN_glDeleteTextures pDelTex = nullptr;
static PFN_glBindTexture pBindTex = nullptr;
static PFN_glTexParameteri pTexParam = nullptr;
static PFN_glGenFramebuffers pGenFBO = nullptr;
static PFN_glDeleteFramebuffers pDelFBO = nullptr;
static PFN_glBindFramebuffer pBindFBO = nullptr;
static PFN_glFramebufferTexture2D pFBOTex = nullptr;
static PFN_glCheckFramebufferStatus pCheckFBO = nullptr;
static PFN_glFlush pFlush = nullptr;
static PFN_glFinish pFinish = nullptr;
static PFN_glViewport pViewport = nullptr;
static PFN_glClearColor pClearColor = nullptr;
static PFN_glClear pClear = nullptr;
static PFN_glDisable pDisable = nullptr;
static PFN_glGetError pGetError = nullptr;
static PFN_glReadPixels pReadPixels = nullptr;
static PFN_glGenMemoryObjectsEXT pGenMem = nullptr;
static PFN_glDeleteMemoryObjectsEXT pDelMem = nullptr;
static PFN_glMemoryObjectParameterivEXT pMemParam = nullptr;
static PFN_glImportMemoryWin32HandleEXT pImportMem = nullptr;
static PFN_glTexStorageMem2DEXT pTexStorageMem = nullptr;
static PFN_wglDXOpenDeviceNV pOpenDev = nullptr;
static PFN_wglDXCloseDeviceNV pCloseDev = nullptr;
static PFN_wglDXRegisterObjectNV pRegister = nullptr;
static PFN_wglDXUnregisterObjectNV pUnregister = nullptr;
static PFN_wglDXLockObjectsNV pLock = nullptr;
static PFN_wglDXUnlockObjectsNV pUnlock = nullptr;
static PFN_wglDXSetResourceShareHandleNV pSetShare = nullptr;
static PFN_glTexImage2D pTexImage2D = nullptr;
static PFN_glBlitFramebuffer pBlit = nullptr;
static PFN_glMemoryBarrier pMemoryBarrier = nullptr;
static PFN_glFenceSync pFenceSync = nullptr;
static PFN_glClientWaitSync pClientWaitSync = nullptr;
static PFN_glDeleteSync pDeleteSync = nullptr;

static FILE* gpuLogFile() {
    static FILE* f = nullptr;
    static bool once = false;
    if (!once) {
        once = true;
        char dir[MAX_PATH];
        if (!GetTempPathA(MAX_PATH, dir)) return nullptr;
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%sfcc_video_gpu.log", dir);
        // 追加模式（每进程重写会丢失跨运行证据）
        // 新建/空文件先写 UTF-8 BOM — 中文 Windows 记事本等默认按
        // ANSI(GBK) 解码无 BOM 的 UTF-8, 中文日志全乱码(报障现场无法阅读)。
        WIN32_FILE_ATTRIBUTE_DATA fad;
        bool fresh = !GetFileAttributesExA(path, GetFileExInfoStandard, &fad) ||
                     (fad.nFileSizeHigh == 0 && fad.nFileSizeLow == 0);
        f = fopen(path, "a");
        if (f) {
            if (fresh) fwrite("\xEF\xBB\xBF", 1, 3, f);
            time_t tNow = time(nullptr);
            struct tm lt;
            localtime_s(&lt, &tNow);
            fprintf(f, "\n======== fcc_video_gpu %04d-%02d-%02d %02d:%02d:%02d pid=%lu ========\n",
                    lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                    lt.tm_hour, lt.tm_min, lt.tm_sec, GetCurrentProcessId());
            fflush(f);
        }
    }
    return f;
}

static void gpuLog(const char* fmt, ...);

void videoGpuLog(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    gpuLog("%s", buf);
}

static void gpuLog(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    dbgPrint("%s", buf);
    pluginLog("%s", buf);
    if (FILE* f = gpuLogFile()) {
        fputs(buf, f);
        fflush(f);
    }
}

static void* loadGl(const char* name) {
    PROC p = wglGetProcAddress(name);
    if (p) return (void*)p;
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    if (!gl) gl = LoadLibraryW(L"opengl32.dll");
    return gl ? (void*)GetProcAddress(gl, name) : nullptr;
}

static void drainGlError() {
    if (!pGetError) return;
    while (pGetError() != GL_NO_ERROR) {}
}

static GLenum peekGlError() {
    return pGetError ? pGetError() : 0;
}

// 与粒子 NV lock 共用，避免同一 D3D 设备上两个 GL 上下文同时 lock 死锁
static HANDLE nvDxMutex() {
    static HANDLE h = CreateMutexW(nullptr, FALSE, L"Local\\fccNvDxLock");
    return h;
}
static void nvDxMutexEnter() {
    HANDLE h = nvDxMutex();
    if (h) WaitForSingleObject(h, INFINITE);
}
static bool nvDxMutexTry(DWORD timeoutMs) {
    HANDLE h = nvDxMutex();
    if (!h) return true;
    return WaitForSingleObject(h, timeoutMs) == WAIT_OBJECT_0;
}
static void nvDxMutexLeave() {
    HANDLE h = nvDxMutex();
    if (h) ReleaseMutex(h);
}

// ── 进程级 NV-DX 设备时序 ─────────────────────────────────────────────────
// 同一时刻只允许一个已打开的 wglDXOpenDeviceNV 设备存在: 双设备并行(旧槽未关
// +新槽已开)会把驱动 lock 楔死(快速连切必现)。升级/降级全部在
// 各自渲染线程执行, 由本时序锁保证「先关后开」全局顺序; 带超时防楔死线程
// 死等(超时则保持 lite, SW 消费管线继续播放, 无黑屏无冻结)。
static std::mutex g_nvSeqMu;
static std::condition_variable g_nvSeqCv;
static int g_nvSeqDevCount = 0; // 进程内当前打开的 NV-DX 设备数(0 或 1)

/// 等待设备数归零并占用「打开权」。超时返回 false(调用方保持 lite)。
static bool nvSeqAcquireForOpen(int timeoutMs) {
    std::unique_lock<std::mutex> lk(g_nvSeqMu);
    if (g_nvSeqDevCount == 0) {
        g_nvSeqDevCount = 1;
        return true;
    }
    bool ok = g_nvSeqCv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                                 [] { return g_nvSeqDevCount == 0; });
    if (!ok) return false;
    g_nvSeqDevCount = 1;
    return true;
}

/// 设备已关闭(占用者释放), 唤醒等待打开的线程。
static void nvSeqDeviceClosed() {
    {
        std::lock_guard<std::mutex> lk(g_nvSeqMu);
        if (g_nvSeqDevCount > 0) g_nvSeqDevCount--;
    }
    g_nvSeqCv.notify_all();
}

static ATOM s_wndClass = 0;
static ATOM ensureClass() {
    if (s_wndClass) return s_wndClass;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"fccMpvGlDummy";
    wc.style = CS_OWNDC;
    s_wndClass = RegisterClassExW(&wc);
    if (!s_wndClass && GetLastError() == ERROR_CLASS_ALREADY_EXISTS)
        s_wndClass = (ATOM)1;
    return s_wndClass;
}

// ── GL 卡与宿主 D3D 设备卡对齐 ─────────────────────────────────────────────
// WGL 无法选卡（NVIDIA 新驱动移除 WGL_NV_gpu_affinity），窗口 DC 所在显示器
// 决定 GL 上下文 GPU。宿主设备卡持有活动显示器时，dummy 窗口建在其上使
// GL 与设备同卡（interop 可用）；否则窗口落主显示器（跨卡由 probe 保护禁用）。
static std::string hostAdapterName(ID3D11Device* host) {
    std::string out;
    if (!host) return out;
    IDXGIDevice* dxgiDev = nullptr;
    if (FAILED(host->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) || !dxgiDev)
        return out;
    IDXGIAdapter* ad = nullptr;
    dxgiDev->GetAdapter(&ad);
    dxgiDev->Release();
    if (!ad) return out;
    DXGI_ADAPTER_DESC d = {};
    if (SUCCEEDED(ad->GetDesc(&d)) && d.Description[0]) {
        char n[128] = {};
        WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, n, sizeof(n) - 1,
                            nullptr, nullptr);
        out = n;
    }
    ad->Release();
    return out;
}

// 当前线程 GL 上下文的 GL_RENDERER（GL1.0 核心函数经 opengl32 导出表取）
static const char* currentGlRenderer() {
    typedef const char* (*PFN_glGetString_)(unsigned int);
    static PFN_glGetString_ p = nullptr;
    if (!p) {
        HMODULE ogl = GetModuleHandleW(L"opengl32.dll");
        if (!ogl) ogl = LoadLibraryW(L"opengl32.dll");
        p = ogl ? (PFN_glGetString_)GetProcAddress(ogl, "glGetString") : nullptr;
    }
    return p ? (const char*)p(0x1F01 /*GL_RENDERER*/) : nullptr;
}

static void setTexParams(unsigned tex) {
    pBindTex(GL_TEXTURE_2D, tex);
    if (pTexParam) {
        pTexParam(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        pTexParam(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        pTexParam(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)GL_CLAMP_TO_EDGE);
        pTexParam(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)GL_CLAMP_TO_EDGE);
    }
}

static bool attachFbo(unsigned* fbo, unsigned tex, int w, int h) {
    pGenFBO(1, fbo);
    pBindFBO(GL_FRAMEBUFFER, *fbo);
    pFBOTex(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (pCheckFBO) {
        GLenum st = pCheckFBO(GL_FRAMEBUFFER);
        if (st != GL_FRAMEBUFFER_COMPLETE) {
            gpuLog("[视频] GPU路径: FBO incomplete 0x%x %dx%d\n", (unsigned)st, w, h);
            pBindFBO(GL_FRAMEBUFFER, 0);
            return false;
        }
    }
    pBindFBO(GL_FRAMEBUFFER, 0);
    return true;
}

static bool makeD3dTex(ID3D11Device* dev, int w, int h, bool nt, ID3D11Texture2D** out) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = nt
        ? (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE)
        : D3D11_RESOURCE_MISC_SHARED;
    return SUCCEEDED(dev->CreateTexture2D(&td, nullptr, out)) && *out;
}

const char* VideoGpuDx11::interopName() const {
    if (m_mode == Mode::NvHost) return "NV-DX private device";
    if (m_mode == Mode::MemoryObject) return "DXGI-memory dedicated";
    return "none";
}

void VideoGpuDx11::loadGlFuncs() {
    pGenTex = (PFN_glGenTextures)loadGl("glGenTextures");
    pDelTex = (PFN_glDeleteTextures)loadGl("glDeleteTextures");
    pBindTex = (PFN_glBindTexture)loadGl("glBindTexture");
    pTexParam = (PFN_glTexParameteri)loadGl("glTexParameteri");
    pTexImage2D = (PFN_glTexImage2D)loadGl("glTexImage2D");
    pBlit = (PFN_glBlitFramebuffer)loadGl("glBlitFramebuffer");
    pMemoryBarrier = (PFN_glMemoryBarrier)loadGl("glMemoryBarrier");
    pFenceSync = (PFN_glFenceSync)loadGl("glFenceSync");
    pClientWaitSync = (PFN_glClientWaitSync)loadGl("glClientWaitSync");
    pDeleteSync = (PFN_glDeleteSync)loadGl("glDeleteSync");
    pGenFBO = (PFN_glGenFramebuffers)loadGl("glGenFramebuffers");
    pDelFBO = (PFN_glDeleteFramebuffers)loadGl("glDeleteFramebuffers");
    pBindFBO = (PFN_glBindFramebuffer)loadGl("glBindFramebuffer");
    pFBOTex = (PFN_glFramebufferTexture2D)loadGl("glFramebufferTexture2D");
    pCheckFBO = (PFN_glCheckFramebufferStatus)loadGl("glCheckFramebufferStatus");
    pFlush = (PFN_glFlush)loadGl("glFlush");
    pFinish = (PFN_glFinish)loadGl("glFinish");
    pViewport = (PFN_glViewport)loadGl("glViewport");
    pClearColor = (PFN_glClearColor)loadGl("glClearColor");
    pClear = (PFN_glClear)loadGl("glClear");
    pDisable = (PFN_glDisable)loadGl("glDisable");
    pGetError = (PFN_glGetError)loadGl("glGetError");
    pReadPixels = (PFN_glReadPixels)loadGl("glReadPixels");
    pGenMem = (PFN_glGenMemoryObjectsEXT)loadGl("glGenMemoryObjectsEXT");
    pDelMem = (PFN_glDeleteMemoryObjectsEXT)loadGl("glDeleteMemoryObjectsEXT");
    pMemParam = (PFN_glMemoryObjectParameterivEXT)loadGl("glMemoryObjectParameterivEXT");
    pImportMem = (PFN_glImportMemoryWin32HandleEXT)loadGl("glImportMemoryWin32HandleEXT");
    pTexStorageMem = (PFN_glTexStorageMem2DEXT)loadGl("glTexStorageMem2DEXT");
    pOpenDev = (PFN_wglDXOpenDeviceNV)loadGl("wglDXOpenDeviceNV");
    pCloseDev = (PFN_wglDXCloseDeviceNV)loadGl("wglDXCloseDeviceNV");
    pRegister = (PFN_wglDXRegisterObjectNV)loadGl("wglDXRegisterObjectNV");
    pUnregister = (PFN_wglDXUnregisterObjectNV)loadGl("wglDXUnregisterObjectNV");
    pLock = (PFN_wglDXLockObjectsNV)loadGl("wglDXLockObjectsNV");
    pUnlock = (PFN_wglDXUnlockObjectsNV)loadGl("wglDXUnlockObjectsNV");
    pSetShare = (PFN_wglDXSetResourceShareHandleNV)loadGl("wglDXSetResourceShareHandleNV");
}

bool VideoGpuDx11::isCrossCard() const {
    // #9621b: 与 probe() 跨卡保护段同源 — GL 上下文卡 != 宿主 D3D 设备卡
    // （图形设置指定了无显示输出的卡时, WGL 路由无效 GL 全落 AI 卡）。
    // 要求本线程 ctx current（调用方保证）。
    if (!m_hostDev) return false;
    const char* glr = currentGlRenderer();
    std::string hostName = hostAdapterName((ID3D11Device*)m_hostDev);
    return !glgpr::sameAdapter(glr, hostName.c_str());
}

bool VideoGpuDx11::probe() {
    // 跨卡保护: GL 上下文卡 ≠ 宿主 D3D 设备卡（图形设置指定了无显示输出
    // 的卡）时，NV-DX Register/Lock 与 memory_object 跨卡导入必失败（实测
    // 双 N 卡 OpenDevice 成功而 Register 失败的半失败态）→ 主动禁用，
    // 回退 SW 消费管线（已有能力）。
    if (m_hostDev) {
        const char* glr = currentGlRenderer();
        std::string hostName = hostAdapterName((ID3D11Device*)m_hostDev);
        if (!glgpr::sameAdapter(glr, hostName.c_str())) {
            static bool s_crossLogged = false;   // 防多实例重试刷屏
            if (!s_crossLogged) {
                s_crossLogged = true;
                gpuLog("[视频] GPU路径: GL卡(%s) != D3D卡(%s) → interop禁用, "
                       "SW消费管线 (图形设置指定了无显示输出的卡, GL无法跨卡)\n",
                       glr ? glr : "?", hostName.c_str());
            }
            return false;
        }
    }
    auto tryMode = [&](Mode mode) -> bool {
        m_mode = mode;
        Slot s{};
        bool ok = allocSlot(s, 64, 64);
        freeSlot(s);
        return ok;
    };
    // 禁止与粒子同时 wglDXOpenDeviceNV(同一 D3D 设备)：4K 约 2s 后 lock 全失败。
    // 视频优先 memory_object（不 OpenDevice）；NV 仅在扩展不可用时回退。
    if (pGenMem && pImportMem && pTexStorageMem && tryMode(Mode::MemoryObject)) {
        gpuLog("[视频] GPU路径: GL_EXT_memory_object_win32（不开 NV OpenDevice）\n");
        return true;
    }
    if (!(pGenMem && pImportMem && pTexStorageMem)) {
        // 区分"扩展函数缺失"与"试分配失败"两类原因(修复方向不同)
        gpuLog("[视频] GPU路径: memory_object 扩展函数缺失(%s%s%s)，回退 NV interop\n",
               pGenMem ? "" : " glGenMemoryObjectsEXT",
               pImportMem ? "" : " glImportMemoryWin32HandleEXT",
               pTexStorageMem ? "" : " glTexStorageMem2DEXT");
    } else {
        gpuLog("[视频] GPU路径: memory_object 探测失败(64x64 试分配)，回退 NV interop\n");
    }
    if (pOpenDev && pRegister && pLock && pUnlock && ensureVideoDevice()) {
        // 全局时序 — 等其它实例的 NV 设备关闭后再打开(双设备并行 lock 楔死)
        // 120ms 短等（probe 多在升级重试路径上跑，长等会冻结渲染线程；
        // 拿不到即回 lite，由升级重试机制再试）。
        if (!nvSeqAcquireForOpen(120)) {
            gpuLog("[视频] GPU路径: NV 设备时序等待超时(其它实例未释放), 回退 memory_object 失败即无 interop\n");
            m_mode = Mode::None;
            return false;
        }
        m_nvDxDev = pOpenDev(m_videoDev);
        if (m_nvDxDev && tryMode(Mode::NvHost)) {
            gpuLog("[视频] GPU路径: NV interop 私有 D3D 设备（不与 Present/粒子抢主机 lock）\n");
            return true;
        }
        gpuLog("[视频] GPU路径: NV 私有设备探测失败 err=%lu\n", GetLastError());
        if (m_nvDxDev && pCloseDev) { pCloseDev(m_nvDxDev); m_nvDxDev = nullptr; }
        nvSeqDeviceClosed();
    }
    m_mode = Mode::None;
    return false;
}

bool VideoGpuDx11::create(void* hostD3dDevice, bool lite) {
    destroy();
    if (!hostD3dDevice) {
        gpuLog("[视频] GPU路径: 无 D3D11 device\n");
        return false;
    }
    if (!LoadLibraryW(L"opengl32.dll") || !ensureClass()) {
        gpuLog("[视频] GPU路径: OpenGL 初始化失败\n");
        return false;
    }
    // dummy 窗口建在宿主设备卡的活动显示器上（有则路由，使 GL 上下文与
    // 设备同卡）；该卡无活动显示器时保持主显示器默认位置
    int wmx = 0, wmy = 0;
    {
        LONG mx = 0, my = 0;
        std::string hostName = hostAdapterName((ID3D11Device*)hostD3dDevice);
        if (!hostName.empty() && glgpr::adapterMonitorOrigin(hostName.c_str(), &mx, &my)) {
            wmx = (int)mx;
            wmy = (int)my;
        }
    }
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, L"fccMpvGlDummy", L"",
                                WS_POPUP, wmx, wmy, 8, 8,
                                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) return false;
    HDC hdc = GetDC(hwnd);
    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cAlphaBits = 8;
    pfd.cDepthBits = 16;
    pfd.iLayerType = PFD_MAIN_PLANE;
    int fmt = ChoosePixelFormat(hdc, &pfd);
    if (!fmt || !SetPixelFormat(hdc, fmt, &pfd)) {
        ReleaseDC(hwnd, hdc);
        DestroyWindow(hwnd);
        return false;
    }
    HGLRC tmp = wglCreateContext(hdc);
    if (!tmp || !wglMakeCurrent(hdc, tmp)) {
        if (tmp) wglDeleteContext(tmp);
        ReleaseDC(hwnd, hdc);
        DestroyWindow(hwnd);
        return false;
    }
    auto pCreate = (PFN_wglCreateContextAttribsARB)loadGl("wglCreateContextAttribsARB");
    HGLRC rc = tmp;
    if (pCreate) {
        static const int kVers[][2] = {{4, 5}, {4, 2}, {3, 3}};
        for (const auto& v : kVers) {
            const int attribs[] = {
                WGL_CONTEXT_MAJOR_VERSION_ARB, v[0],
                WGL_CONTEXT_MINOR_VERSION_ARB, v[1],
                WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB,
                0
            };
            HGLRC modern = pCreate(hdc, nullptr, attribs);
            if (!modern) continue;
            wglMakeCurrent(nullptr, nullptr);
            wglDeleteContext(tmp);
            if (!wglMakeCurrent(hdc, modern)) {
                wglDeleteContext(modern);
                ReleaseDC(hwnd, hdc);
                DestroyWindow(hwnd);
                return false;
            }
            rc = modern;
            gpuLog("[视频] GPU路径: WGL GL %d.%d\n", v[0], v[1]);
            break;
        }
    }
    m_hwnd = hwnd;
    m_hdc = hdc;
    m_hglrc = rc;
    m_hostDev = hostD3dDevice;
    ((ID3D11Device*)m_hostDev)->AddRef();
    ((ID3D11Device*)m_hostDev)->QueryInterface(__uuidof(ID3D11Device1), (void**)&m_hostDev1);
    loadGlFuncs();
    if (!pGenTex || !pFBOTex || !pBindFBO || !pTexImage2D) {
        gpuLog("[视频] GPU路径: FBO 入口不可用\n");
        destroy();
        return false;
    }
    if (lite) {
        // lite 模式：只持有 GL 上下文（预读槽首帧锁存/晋升免重建 render
        // context 用），不探测 interop、不开 NV 设备 — 多槽共存无双设备楔死风险。
        m_ok = true;
        m_lite = true;
        m_mode = Mode::None;
        gpuLog("[视频] GPU路径: lite-GL 上下文已建（interop 待晋升时升级）\n");
        return true;
    }
    if (!probe()) {
        gpuLog("[视频] GPU路径: 无可用 GL↔D3D 共享（NV-DX 或 memory_object）\n");
        destroy();
        return false;
    }
    if (m_mode == Mode::NvHost && !pBlit) {
        gpuLog("[视频] GPU路径: glBlitFramebuffer 不可用，无法短 lock\n");
        destroy();
        return false;
    }
    gpuLog("[视频] GPU路径: mpv 画进%s；主线程 mutex 下 Copy 到展示纹理\n",
           m_mode == Mode::NvHost ? "GL FBO（私有设备 blit 时 lock）" : interopName());
    return true;
}

void VideoGpuDx11::destroy() {
    if (m_hglrc && m_hdc)
        wglMakeCurrent((HDC)m_hdc, (HGLRC)m_hglrc);
    for (int i = 0; i < 3; ++i) freeSlot(m_slots[i]);
    for (int i = 0; i < m_retireN; ++i) freeSlot(m_retire[i]);
    m_retireN = 0;
    const bool hadNvDev = (m_nvDxDev != nullptr);
    if (m_nvDxDev && pCloseDev) { pCloseDev(m_nvDxDev); m_nvDxDev = nullptr; }
    if (hadNvDev) nvSeqDeviceClosed(); // 释放设备占用
    freeDrawTarget();
    wglMakeCurrent(nullptr, nullptr);
    if (m_hglrc) { wglDeleteContext((HGLRC)m_hglrc); m_hglrc = nullptr; }
    if (m_hdc && m_hwnd) { ReleaseDC((HWND)m_hwnd, (HDC)m_hdc); m_hdc = nullptr; }
    if (m_hwnd) { DestroyWindow((HWND)m_hwnd); m_hwnd = nullptr; }
    if (m_videoCtx) { ((ID3D11DeviceContext*)m_videoCtx)->Release(); m_videoCtx = nullptr; }
    if (m_videoDev) { ((ID3D11Device*)m_videoDev)->Release(); m_videoDev = nullptr; }
    if (m_hostDev1) { ((ID3D11Device1*)m_hostDev1)->Release(); m_hostDev1 = nullptr; }
    if (m_hostDev) { ((ID3D11Device*)m_hostDev)->Release(); m_hostDev = nullptr; }
    m_w = m_h = 0;
    m_ok = false;
    m_lite = false;
    m_mode = Mode::None;
}

bool VideoGpuDx11::upgradeNv(bool keepCurrent) {
    if (!m_ok) return false;
    m_lastAcquireBusy = false;
    if (!m_lite) return true; // 已是完整 interop
    if (m_mode != Mode::None) return true;
    if (!keepCurrent)
        makeCurrent();
    // 重置尺寸缓存。lite 期 ensureLatchTarget 曾把 m_w/m_h 设为
    // 锁存尺寸（且只分配了画目标，未分配 3 个 interop 共享槽）。若不重置，
    // 晋升后渲染线程 "m_gpu->width()==w" 判定尺寸已就绪 → 跳过 ensureSize →
    // 共享槽从未分配 → begin() 因 glFbo==0 静默失败死循环（直开2K场景：
    // 锁存1080x1920 == 渲染尺寸1080x1920 时必现；4K 因封顶后尺寸不同而侥幸）。
    m_w = m_h = 0;
    // 复用探测结果缓存 — A↔B 来回切换每次晋升都要 upgrade，跳过
    // probe 的 64x64 试分配（CreateTexture2D+共享句柄+register+lock+free，
    // 实测 ~5-15ms）。进程生命周期内驱动能力不变，缓存安全。
    if (m_knownMode == 1) {
        m_mode = Mode::MemoryObject;
        m_lite = false;
        if (!keepCurrent) unbind();
        gpuLog("[视频] GPU路径: 晋升升级 interop 完成（%s, 缓存模式）\n", interopName());
        return true;
    }
    if (m_knownMode == 2) {
        // 全局时序 — 等其它实例的 NV 设备关闭后再打开(双设备 lock 楔死);
        // 等待只给 60ms（本函数跑在渲染线程，长等=画面冻结；忙时由
        // handleGpuUpgradeInThread 短间隔重试，期间 lite 锁存帧持续发布）。
        if (!nvSeqAcquireForOpen(60)) {
            m_lastAcquireBusy = true;
            gpuLog("[视频] GPU路径: 晋升升级 NV 设备忙(60ms), 重试期间保持lite\n");
            if (!keepCurrent) unbind();
            return false;
        }
        if (ensureVideoDevice() && pOpenDev && (m_nvDxDev = pOpenDev(m_videoDev))) {
            m_mode = Mode::NvHost;
            m_lite = false;
            if (!keepCurrent) unbind();
            gpuLog("[视频] GPU路径: 晋升升级 interop 完成（%s, 缓存模式）\n", interopName());
            return true;
        }
        gpuLog("[视频] GPU路径: 缓存模式 NV 设备打开失败，回退完整探测\n");
        if (m_nvDxDev && pCloseDev) { pCloseDev(m_nvDxDev); m_nvDxDev = nullptr; }
        nvSeqDeviceClosed();
    }
    // probe(): memory_object 优先（主机设备纹理，无 NV 设备竞争）→ NV 私有设备。
    if (!probe()) {
        gpuLog("[视频] GPU路径: 晋升升级 interop 失败，保持 lite（SW 消费管线）\n");
        if (!keepCurrent) unbind(); // 释放上下文（调用方在主线程）
        return false;
    }
    m_knownMode = (m_mode == Mode::MemoryObject) ? 1 : 2;
    if (m_mode == Mode::NvHost && !pBlit) {
        gpuLog("[视频] GPU路径: 升级后无 glBlitFramebuffer，回退 lite\n");
        for (int i = 0; i < 3; ++i) { freeSlot(m_slots[i]); m_slots[i] = Slot{}; }
        if (m_nvDxDev && pCloseDev) { pCloseDev(m_nvDxDev); m_nvDxDev = nullptr; }
        nvSeqDeviceClosed();
        m_mode = Mode::None;
        if (!keepCurrent) unbind(); // 关键：主线程用完必须释放，渲染线程才能 makeCurrent（WGL 上下文同一时刻只属一个线程）
        return false;
    }
    m_lite = false;
    if (!keepCurrent) unbind(); // 关键：同上
    gpuLog("[视频] GPU路径: 晋升升级 interop 完成（%s）\n", interopName());
    return true;
}

void VideoGpuDx11::downgrade(bool keepCurrent) {
    if (!m_ok) return;
    if (m_lite) return; // 已是 lite
    if (!keepCurrent)
        makeCurrent();
    for (int i = 0; i < 3; ++i) { freeSlot(m_slots[i]); m_slots[i] = Slot{}; }
    for (int i = 0; i < m_retireN; ++i) freeSlot(m_retire[i]);
    m_retireN = 0;
    const bool hadNvDev = (m_nvDxDev != nullptr);
    if (m_nvDxDev && pCloseDev) { pCloseDev(m_nvDxDev); m_nvDxDev = nullptr; }
    if (hadNvDev) nvSeqDeviceClosed(); // 释放设备占用, 唤醒等待打开的其它实例
    freeDrawTarget();
    m_w = m_h = 0;
    m_skipBlit = 0;
    m_mode = Mode::None;
    m_lite = true; // 保留 GL 上下文/窗口/私有设备引用（下次升级免重建）
    if (!keepCurrent) unbind(); // 关键：主线程用完必须释放，渲染线程才能 makeCurrent
    gpuLog("[视频] GPU路径: interop 已降级为 lite（保留 GL ctx，render ctx 不动）\n");
}

bool VideoGpuDx11::ensureLatchTarget(int w, int h) {
    if (!m_ok || !m_lite || w < 2 || h < 2) return false;
    if (m_drawFbo && m_w == w && m_h == h) return true;
    freeDrawTarget();
    if (!allocDrawTarget(w, h)) return false;
    m_w = w;
    m_h = h;
    return true;
}

bool VideoGpuDx11::latchRead(int w, int h, void* outRgba) {
    if (!pReadPixels || !outRgba || !m_drawFbo) return false;
    // mpv render 结束后 FBO 绑定被恢复（通常 0）→ 读回前显式绑到画目标
    if (pBindFBO) pBindFBO(GL_READ_FRAMEBUFFER, m_drawFbo);
    drainGlError();
    pReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, outRgba);
    GLenum err = peekGlError();
    if (pBindFBO) pBindFBO(GL_FRAMEBUFFER, 0);
    if (err) {
        gpuLog("[视频] GPU路径: latchRead glReadPixels 失败 0x%x %dx%d\n",
               (unsigned)err, w, h);
        return false;
    }
    return true;
}

bool VideoGpuDx11::readFrameRgba(int slot, int w, int h, void* outRgbaTopDown) {
    if (!pReadPixels || !outRgbaTopDown || w <= 0 || h <= 0 || m_lite) return false;
    // 读回目标：NvHost=普通画目标 FBO（mpv 直画，blit 后内容保留）；
    // MemoryObject=槽共享 FBO（mpv 直画进共享纹理）。两者都是最近一次
    // 成功渲染的帧 — 暂停时无新渲染，FBO 仍保留最后帧（begin 的 clear
    // 只发生在下一次 render 之前）。
    unsigned srcFbo = 0;
    if (m_mode == Mode::NvHost) {
        srcFbo = m_drawFbo;
    } else if (slot >= 0 && slot < 3) {
        srcFbo = m_slots[slot].glFbo;
    }
    if (!srcFbo) return false;
    if (pBindFBO) pBindFBO(GL_READ_FRAMEBUFFER, srcFbo);
    drainGlError();
    pReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, outRgbaTopDown);
    GLenum err = peekGlError();
    if (pBindFBO) pBindFBO(GL_FRAMEBUFFER, 0);
    if (err) {
        gpuLog("[视频] GPU路径: readFrameRgba glReadPixels 失败 0x%x %dx%d\n",
               (unsigned)err, w, h);
        return false;
    }
    // 不做行序翻转：GPU 分支与 SW 分支同为 mpv 默认朝向(FLIP_Y=0)，glReadPixels
    // 直读结果与 SW_POINTER 帧语义一致（实测合成视频上红下蓝校验：翻转反而
    // 上下颠倒；lite 锁存路径 flipY=1 是独立约定，与此无关）。
    return true;
}

bool VideoGpuDx11::makeCurrent() const {
    if (!m_hdc || !m_hglrc) return false;
    return wglMakeCurrent((HDC)m_hdc, (HGLRC)m_hglrc) == TRUE;
}

void VideoGpuDx11::unbind() const {
    wglMakeCurrent(nullptr, nullptr);
}

void VideoGpuDx11::freeSlot(Slot& s) {
    if (s.nvObj && pUnregister && m_nvDxDev) {
        pUnregister(m_nvDxDev, s.nvObj);
        s.nvObj = nullptr;
    }
    if (s.glFbo && pDelFBO) { pDelFBO(1, &s.glFbo); s.glFbo = 0; }
    if (s.glTex && pDelTex) { pDelTex(1, &s.glTex); s.glTex = 0; }
    if (s.glMem && pDelMem) { pDelMem(1, &s.glMem); s.glMem = 0; }
    if (s.ntHandle) { CloseHandle((HANDLE)s.ntHandle); s.ntHandle = nullptr; }
    if (s.hostD3d) { ((ID3D11Texture2D*)s.hostD3d)->Release(); s.hostD3d = nullptr; }
    if (s.videoD3d) { ((ID3D11Texture2D*)s.videoD3d)->Release(); s.videoD3d = nullptr; }
    s.w = s.h = 0;
    s.age = 0;
}

void VideoGpuDx11::freeDrawTarget() {
    if (m_drawFbo && pDelFBO) { pDelFBO(1, &m_drawFbo); m_drawFbo = 0; }
    if (m_drawTex && pDelTex) { pDelTex(1, &m_drawTex); m_drawTex = 0; }
}

bool VideoGpuDx11::allocDrawTarget(int w, int h) {
    freeDrawTarget();
    if (!pTexImage2D) {
        gpuLog("[视频] GPU路径: glTexImage2D 不可用\n");
        return false;
    }
    pGenTex(1, &m_drawTex);
    pBindTex(GL_TEXTURE_2D, m_drawTex);
    drainGlError();
    pTexImage2D(GL_TEXTURE_2D, 0, (GLint)GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    if (peekGlError()) {
        gpuLog("[视频] GPU路径: 画目标 TexImage2D 失败 %dx%d\n", w, h);
        freeDrawTarget();
        return false;
    }
    setTexParams(m_drawTex);
    if (!attachFbo(&m_drawFbo, m_drawTex, w, h)) {
        gpuLog("[视频] GPU路径: 画目标 FBO 失败 %dx%d\n", w, h);
        freeDrawTarget();
        return false;
    }
    return true;
}

bool VideoGpuDx11::ensureVideoDevice() {
    if (m_videoDev) return true;
    auto* host = (ID3D11Device*)m_hostDev;
    if (!host) return false;
    IDXGIDevice* dxgiDev = nullptr;
    if (FAILED(host->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) || !dxgiDev)
        return false;
    IDXGIAdapter* adapter = nullptr;
    dxgiDev->GetAdapter(&adapter);
    dxgiDev->Release();
    if (!adapter) return false;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION,
                                   &dev, &fl, &ctx);
    adapter->Release();
    if (FAILED(hr) || !dev) {
        gpuLog("[视频] GPU路径: 私有 D3D 设备创建失败 hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }
    m_videoDev = dev;
    m_videoCtx = ctx;
    gpuLog("[视频] GPU路径: 私有 D3D 设备 FL=0x%x\n", (unsigned)fl);
    return true;
}

bool VideoGpuDx11::allocNv(Slot& s, int w, int h) {
    if (!m_videoDev) {
        gpuLog("[视频] GPU路径: 无私有 D3D 设备\n");
        return false;
    }
    auto* video = (ID3D11Device*)m_videoDev;
    auto* host = (ID3D11Device*)m_hostDev;
    ID3D11Texture2D* tex = nullptr;
    // 纹理建在私有设备上。主机 Present 不会让 NV lock 变成 ERROR_LOCK_FAILED。
    if (!makeD3dTex(video, w, h, false, &tex)) {
        gpuLog("[视频] GPU路径: 私有共享纹理创建失败 %dx%d\n", w, h);
        return false;
    }
    s.videoD3d = tex;

    HANDLE kmt = nullptr;
    IDXGIResource* r0 = nullptr;
    if (SUCCEEDED(tex->QueryInterface(__uuidof(IDXGIResource), (void**)&r0)) && r0) {
        r0->GetSharedHandle(&kmt);
        r0->Release();
    }
    if (!kmt) {
        gpuLog("[视频] GPU路径: GetSharedHandle 失败 %dx%d\n", w, h);
        freeSlot(s);
        return false;
    }
    if (pSetShare)
        pSetShare(tex, kmt);

    ID3D11Texture2D* hostTex = nullptr;
    HRESULT hr = host->OpenSharedResource(kmt, __uuidof(ID3D11Texture2D), (void**)&hostTex);
    if (FAILED(hr) || !hostTex) {
        gpuLog("[视频] GPU路径: OpenSharedResource 失败 %dx%d hr=0x%08lx\n",
               w, h, (unsigned long)hr);
        freeSlot(s);
        return false;
    }
    s.hostD3d = hostTex;

    pGenTex(1, &s.glTex);
    pBindTex(GL_TEXTURE_2D, s.glTex);
    void* obj = pRegister(m_nvDxDev, tex, s.glTex, GL_TEXTURE_2D, WGL_ACCESS_READ_WRITE_NV);
    if (!obj) {
        gpuLog("[视频] GPU路径: wglDXRegisterObjectNV 失败 %dx%d gle=0x%x err=%lu\n",
               w, h, (unsigned)peekGlError(), GetLastError());
        freeSlot(s);
        return false;
    }
    s.nvObj = obj;
    nvDxMutexEnter();
    bool locked = pLock(m_nvDxDev, 1, &s.nvObj) == TRUE;
    bool ok = false;
    if (locked)
        ok = attachFbo(&s.glFbo, s.glTex, w, h);
    if (locked)
        pUnlock(m_nvDxDev, 1, &s.nvObj);
    nvDxMutexLeave();
    if (!ok) {
        gpuLog("[视频] GPU路径: NV FBO 失败 %dx%d\n", w, h);
        freeSlot(s);
        return false;
    }
    s.w = w;
    s.h = h;
    return true;
}

bool VideoGpuDx11::allocMemoryObject(Slot& s, int w, int h) {
    auto* host = (ID3D11Device*)m_hostDev;
    ID3D11Texture2D* tex = nullptr;
    if (!makeD3dTex(host, w, h, true, &tex) && !makeD3dTex(host, w, h, false, &tex))
        return false;
    s.hostD3d = tex;

    HANDLE nt = nullptr;
    IDXGIResource1* r1 = nullptr;
    if (SUCCEEDED(tex->QueryInterface(__uuidof(IDXGIResource1), (void**)&r1)) && r1) {
        r1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                               nullptr, &nt);
        r1->Release();
    }
    HANDLE kmt = nullptr;
    IDXGIResource* r0 = nullptr;
    if (SUCCEEDED(tex->QueryInterface(__uuidof(IDXGIResource), (void**)&r0)) && r0) {
        r0->GetSharedHandle(&kmt);
        r0->Release();
    }

    struct Try { HANDLE h; GLenum type; bool ownNt; } tries[2];
    int n = 0;
    if (nt) tries[n++] = {nt, (GLenum)GL_HANDLE_TYPE_D3D11_IMAGE_EXT, true};
    if (kmt) tries[n++] = {kmt, (GLenum)GL_HANDLE_TYPE_D3D11_IMAGE_KMT_EXT, false};

    uint64_t pitch = ((uint64_t)w * 4ull + 255ull) & ~255ull;
    GLuint64EXT bytes = (GLuint64EXT)(((pitch * (uint64_t)h) + 65535ull) & ~65535ull);
    if (bytes < 65536) bytes = 65536;
    const GLuint64EXT sizes[2] = {0, bytes};
    const GLint deds[2] = {1, 0};

    bool ok = false;
    for (int i = 0; i < n && !ok; ++i) {
        for (int d = 0; d < 2 && !ok; ++d) {
            for (int z = 0; z < 2 && !ok; ++z) {
                drainGlError();
                unsigned mem = 0;
                pGenMem(1, &mem);
                if (pMemParam) {
                    GLint ded = deds[d];
                    pMemParam(mem, GL_DEDICATED_MEMORY_OBJECT_EXT, &ded);
                }
                drainGlError();
                pImportMem(mem, sizes[z], tries[i].type, tries[i].h);
                if (peekGlError()) {
                    pDelMem(1, &mem);
                    continue;
                }
                unsigned gltex = 0;
                pGenTex(1, &gltex);
                pBindTex(GL_TEXTURE_2D, gltex);
                if (pTexParam)
                    pTexParam(GL_TEXTURE_2D, GL_TEXTURE_TILING_EXT, (GLint)GL_OPTIMAL_TILING_EXT);
                setTexParams(gltex);
                drainGlError();
                pTexStorageMem(GL_TEXTURE_2D, 1, GL_RGBA8, w, h, mem, 0);
                GLenum err = peekGlError();
                if (err) {
                    if (w > 64 || h > 64)
                        gpuLog("[视频] GPU路径: TexStorageMem 失败 err=0x%x %dx%d ded=%d sz=%llu\n",
                               (unsigned)err, w, h, (int)deds[d],
                               (unsigned long long)sizes[z]);
                    pDelTex(1, &gltex);
                    pDelMem(1, &mem);
                    continue;
                }
                unsigned fbo = 0;
                if (!attachFbo(&fbo, gltex, w, h)) {
                    pDelTex(1, &gltex);
                    pDelMem(1, &mem);
                    continue;
                }
                s.glMem = mem;
                s.glTex = gltex;
                s.glFbo = fbo;
                if (tries[i].ownNt) { s.ntHandle = nt; nt = nullptr; }
                ok = true;
            }
        }
    }
    if (nt) CloseHandle(nt);
    if (!ok) {
        gpuLog("[视频] GPU路径: memory_object 分配失败 %dx%d\n", w, h);
        tex->Release();
        s.hostD3d = nullptr;
        return false;
    }
    s.w = w;
    s.h = h;
    return true;
}

bool VideoGpuDx11::allocSlot(Slot& s, int w, int h) {
    freeSlot(s);
    if (m_mode == Mode::NvHost) return allocNv(s, w, h);
    if (m_mode == Mode::MemoryObject) return allocMemoryObject(s, w, h);
    return false;
}

void VideoGpuDx11::tickRetire() {
    int keep = 0;
    for (int i = 0; i < m_retireN; ++i) {
        m_retire[i].age++;
        if (m_retire[i].age >= 4)
            freeSlot(m_retire[i]);
        else
            m_retire[keep++] = m_retire[i];
    }
    m_retireN = keep;
}

void VideoGpuDx11::noteSeek() {
    m_skipBlit = 4;
}

bool VideoGpuDx11::ensureSize(int w, int h) {
    if (!m_ok || w < 2 || h < 2) return false;
    if (m_w == w && m_h == h && m_slots[0].glFbo && m_slots[0].hostD3d &&
        (m_mode != Mode::NvHost || m_drawFbo))
        return true;
    Slot old[3];
    for (int i = 0; i < 3; ++i) { old[i] = m_slots[i]; m_slots[i] = Slot{}; }
    unsigned oldDrawTex = m_drawTex, oldDrawFbo = m_drawFbo;
    m_drawTex = m_drawFbo = 0;
    makeCurrent();
    bool drawOk = (m_mode != Mode::NvHost) || allocDrawTarget(w, h);
    if (!drawOk) {
        m_drawTex = oldDrawTex;
        m_drawFbo = oldDrawFbo;
        for (int j = 0; j < 3; ++j) m_slots[j] = old[j];
        gpuLog("[视频] GPU路径: 画目标分配失败 %dx%d\n", w, h);
        return false;
    }
    bool slotsOk = true;
    for (int i = 0; i < 3; ++i) {
        if (!allocSlot(m_slots[i], w, h)) {
            static int lastW = 0, lastH = 0;
            if (w != lastW || h != lastH) {
                gpuLog("[视频] GPU路径: 槽分配失败 %dx%d (%s)\n", w, h, interopName());
                lastW = w; lastH = h;
            }
            slotsOk = false;
            break;
        }
    }
    if (!slotsOk) {
        for (int j = 0; j < 3; ++j) freeSlot(m_slots[j]);
        freeDrawTarget();
        m_drawTex = oldDrawTex;
        m_drawFbo = oldDrawFbo;
        for (int j = 0; j < 3; ++j) m_slots[j] = old[j];
        return false;
    }
    if (oldDrawFbo || oldDrawTex) {
        unsigned dtex = oldDrawTex, dfbo = oldDrawFbo;
        if (dfbo && pDelFBO) pDelFBO(1, &dfbo);
        if (dtex && pDelTex) pDelTex(1, &dtex);
    }
    for (int i = 0; i < 3; ++i) {
        old[i].age = 0;
        if (m_retireN < 6) m_retire[m_retireN++] = old[i];
        else
            freeSlot(old[i]);
    }
    m_w = w;
    m_h = h;
    gpuLog("[视频] GPU路径: 共享纹理 %dx%d x3 (%s)%s\n", w, h, interopName(),
           m_mode == Mode::NvHost ? " +GL画目标" : "");
    return true;
}

static int s_lockOk = 0, s_lockFail = 0, s_drawn = 0;
static int s_skipCopy = 0, s_skipMutex = 0, s_skipGl = 0, s_consecLockFail = 0;
static int s_blitAv = 0;
static DWORD s_beatT = 0;
static void gpuBeat() {
    DWORD now = GetTickCount();
    if (!s_beatT) s_beatT = now;
    if (now - s_beatT < 1000) return;
    gpuLog("[视频] GPU路径: 1s lock成功=%d 失败=%d 画出=%d 跳过(copy忙=%d mutex=%d gl未完=%d) av=%d\n",
           s_lockOk, s_lockFail, s_drawn, s_skipCopy, s_skipMutex, s_skipGl, s_blitAv);
    s_lockOk = s_lockFail = s_drawn = s_skipCopy = s_skipMutex = s_skipGl = 0;
    s_beatT = now;
}

// glFinish 会把 nvdec/CUDA 和 NV-DX 锁在一起 → 0xC0000005。只等本上下文已提交命令。
static int waitGlDone(unsigned timeoutMs) {
    if (!pFenceSync || !pClientWaitSync || !pDeleteSync) {
        if (pFlush) pFlush();
        return 1;
    }
    GLsync sync = pFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!sync) {
        if (pFlush) pFlush();
        return 1;
    }
    GLenum r = pClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT,
                               (unsigned long long)timeoutMs * 1000000ull);
    pDeleteSync(sync);
    if (r == GL_TIMEOUT_EXPIRED) return 0;
    if (r == GL_WAIT_FAILED) return 0;
    return 1;
}

static int s_nvLocked = 0;
static void* s_nvLockDev = nullptr;
static void** s_nvLockObj = nullptr;

static int nvLockBlitUnlock(void* dev, void** obj, int w, int h,
                            unsigned srcFbo, unsigned dstFbo, DWORD* lockMs) {
    s_nvLockDev = dev;
    s_nvLockObj = obj;
    s_nvLocked = 0;
    const DWORD t0 = GetTickCount();
    if (!pLock || pLock(dev, 1, obj) != TRUE)
        return 1;
    s_nvLocked = 1;
    if (lockMs) *lockMs = GetTickCount() - t0;
    pBindFBO(GL_READ_FRAMEBUFFER, srcFbo);
    pBindFBO(GL_DRAW_FRAMEBUFFER, dstFbo);
    pBlit(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (!waitGlDone(8)) {
        if (pBindFBO) pBindFBO(GL_FRAMEBUFFER, 0);
        if (pUnlock) pUnlock(dev, 1, obj);
        s_nvLocked = 0;
        return 3;
    }
    if (pBindFBO) pBindFBO(GL_FRAMEBUFFER, 0);
    if (pFlush) pFlush();
    if (pUnlock) pUnlock(dev, 1, obj);
    s_nvLocked = 0;
    return 0;
}

#ifdef _MSC_VER
static int safeNvBlit(void* dev, void** obj, int w, int h,
                      unsigned srcFbo, unsigned dstFbo, DWORD* lockMs) {
    __try {
        return nvLockBlitUnlock(dev, obj, w, h, srcFbo, dstFbo, lockMs);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        s_blitAv++;
        gpuLog("[视频] GPU路径: NV blit 异常 code=0x%08lX locked=%d\n",
               GetExceptionCode(), s_nvLocked);
        if (s_nvLocked && pUnlock && s_nvLockDev && s_nvLockObj)
            pUnlock(s_nvLockDev, 1, s_nvLockObj);
        s_nvLocked = 0;
        return 2;
    }
}
#else
static int safeNvBlit(void* dev, void** obj, int w, int h,
                      unsigned srcFbo, unsigned dstFbo, DWORD* lockMs) {
    return nvLockBlitUnlock(dev, obj, w, h, srcFbo, dstFbo, lockMs);
}
#endif

bool VideoGpuDx11::begin(int slot) {
    if (!m_ok || slot < 0 || slot > 2 || !m_slots[slot].glFbo) return false;
    Slot& s = m_slots[slot];
    // NV：mpv 画进普通 GL FBO，不 lock。硬解(nvdec/CUDA) 期间 lock 共享纹理会把设备楔死。
    if (m_mode == Mode::NvHost) {
        if (!m_drawFbo) return false;
        pBindFBO(GL_FRAMEBUFFER, m_drawFbo);
        if (pViewport) pViewport(0, 0, m_w, m_h);
        if (pDisable) pDisable(GL_BLEND);
        if (pClearColor && pClear) {
            pClearColor(0.f, 0.f, 0.f, 1.f);
            pClear(GL_COLOR_BUFFER_BIT);
        }
        return true;
    }
    pBindFBO(GL_FRAMEBUFFER, s.glFbo);
    if (pViewport) pViewport(0, 0, s.w, s.h);
    if (pDisable) pDisable(GL_BLEND);
    if (pClearColor && pClear) {
        pClearColor(0.f, 0.f, 0.f, 1.f);
        pClear(GL_COLOR_BUFFER_BIT);
    }
    return true;
}

bool VideoGpuDx11::end(int slot) {
    if (slot < 0 || slot > 2) return false;
    Slot& s = m_slots[slot];
    if (m_mode == Mode::NvHost) {
        // nvObj 空时绝不能走后面的“成功”分支：那会假发布未 blit 的槽，画面冻住。
        if (!s.nvObj || !pLock || !pBlit || !m_drawFbo) {
            if (pBindFBO) pBindFBO(GL_FRAMEBUFFER, 0);
            return false;
        }
        if (m_skipBlit > 0) {
            m_skipBlit--;
            if (pBindFBO) pBindFBO(GL_FRAMEBUFFER, 0);
            return false;
        }
        // mpv/nvdec 写的是普通 FBO。先等 GPU 画完再碰 NV-DX，不要 glFinish。
        if (!waitGlDone(12)) {
            // GPU 偶发繁忙(系统合成高峰/其它任务)时 fence 短超时直接丢帧
            // 会形成恶性循环: 丢帧不清空已积压的 GL 命令 → 下一帧提交在更长队列
            // 上 → 更容易超时 → 全丢帧(4K60 表现为无画面只有声音)。帧已画完,
            // 追加一轮长等待把它 blit 出去比丢帧后重画便宜; 等待期间本线程阻塞
            // 不占 CPU, 同时天然形成背压让 GL 队列排空。
            if (!waitGlDone(40)) {
                s_skipGl++;
                // 12ms+40ms 双 fence 超时 — 本上下文先前提交的 GPU 命令
                // 在 52ms 内一个都没完成（4090D 上 mpv 一帧渲染本应 <5ms）。
                // 连击计数：连续发生 = GL 命令队列被驱动楔死（4K NV-DX interop
                // 实测：永久楔死，后续 ensureSize/丢帧均无法排空，画面冻在第1帧），
                // 由 VideoPlayer 渲染线程消费此计数触发 SW 自恢复。
                m_wedgeStreak++;
                gpuBeat();
                if (pBindFBO) pBindFBO(GL_FRAMEBUFFER, 0);
                return false;
            }
        }
        if (!fccPluginWaitDx11Copies(16)) {
            s_skipCopy++;
            gpuBeat();
            if (pBindFBO) pBindFBO(GL_FRAMEBUFFER, 0);
            return false;
        }
        if (!nvDxMutexTry(16)) {
            s_skipMutex++;
            gpuBeat();
            if (pBindFBO) pBindFBO(GL_FRAMEBUFFER, 0);
            return false;
        }
        const DWORD t0 = GetTickCount();
        DWORD lockMs = 0;
        const int rc = safeNvBlit(m_nvDxDev, &s.nvObj, s.w, s.h, m_drawFbo, s.glFbo, &lockMs);
        nvDxMutexLeave();
        if (pBindFBO) pBindFBO(GL_FRAMEBUFFER, 0);
        if (rc != 0) {
            if (rc == 1) {
                s_lockFail++;
                s_consecLockFail++;
                if (s_lockFail <= 8)
                    gpuLog("[视频] GPU路径: NV lock 失败 gle=0x%x err=%lu consec=%d\n",
                           (unsigned)peekGlError(), GetLastError(), s_consecLockFail);
                if (s_consecLockFail >= 8)
                    m_skipBlit = 8;
            } else if (rc == 3) {
                s_skipGl++;
            }
            gpuBeat();
            return false;
        }
        s_consecLockFail = 0;
        s_lockOk++;
        m_wedgeStreak = 0; // 成功 blit 出一帧 = 队列在正常流动，楔死连击归零
        const DWORD totalMs = GetTickCount() - t0;
        if (lockMs > 20 || totalMs > 32)
            gpuLog("[视频] GPU路径: blit慢 lock=%lums 总=%lums %dx%d\n",
                   (unsigned long)lockMs, (unsigned long)totalMs, s.w, s.h);
        s_drawn++;
        gpuBeat();
        return true;
    }
    if (pBindFBO) pBindFBO(GL_FRAMEBUFFER, 0);
    if (m_mode == Mode::MemoryObject && pMemoryBarrier)
        pMemoryBarrier(GL_ALL_BARRIER_BITS);
    if (pFlush) pFlush();
    if (m_mode == Mode::MemoryObject && pFinish)
        pFinish();
    s_drawn++;
    gpuBeat();
    return true;
}

void* VideoGpuDx11::d3dTex(int slot) const {
    if (slot < 0 || slot > 2) return nullptr;
    return m_slots[slot].hostD3d;
}

unsigned VideoGpuDx11::fbo(int slot) const {
    if (slot < 0 || slot > 2) return 0;
    return m_slots[slot].glFbo;
}

unsigned VideoGpuDx11::drawFbo() const {
    if (m_mode == Mode::NvHost && m_drawFbo)
        return m_drawFbo;
    return 0;
}

#endif
