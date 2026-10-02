// ============================================================================
// gpu_scene.cpp — 通用GPU场景渲染架构实现
//
// 纯GPU渲染管线 (禁止CPU软光栅):
//   build:  顶点/蒙皮/材质/子网格 → SSBO; 贴图mip链 → GL纹理(行翻转+trilinear)
//   draw:   VS骨骼蒙皮+投影 → FS共享PBR核心(common/pbr_core.glsl) → FBO
//           → PBO异步回读 → CPU直通缓冲(零像素级CPU处理)
//   宿主:   专用WGL GL4.3 core线程 (raw WGL, 零GLFW依赖 — 避免glfwInit
//           多线程竞争粒子worker; 懒启动, 闲置零开销)
//
// 绘制语义与 CPU光栅逐项同构:
//   - 背面剔除 CCW(等价CPU屏幕面积<0正面), 双面着色NdotV翻转
//   - 不透明 pass0 深度写入; 透明批次视深远→近排序,
//     pass1(不透明texel写深, blend关) + pass2(软alpha预乘over, 深度只测不写)
//   - alpha<cutoff discard; trilinear mip; REPEAT/MIRROR寻址; 水下波纹UV扰动
//   - zNear/zFar/相机/光照方向重建 = renderScene 同公式
// ============================================================================
#include "gpu_scene.h"

#include "fbx_math.h"
#include "shader_manager.h"
#include "log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <condition_variable>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef FCC_USE_DX11
#include "dx11_context.h"   // dx11RenderAdapterMonitorOrigin: GL跟随渲染卡
#endif
#endif

namespace gpuscene {

// ============================================================================
// GL 函数动态加载 (零链接依赖: opengl32.dll 动态解析 + wglGetProcAddress)
// ============================================================================
// GL 调用约定: Windows opengl32 入口均为 __stdcall (WIN32_LEAN_AND_MEAN
// 排除 gl.h, GLAPIENTRY 本地定义 — 不拉 GL 头避免类型污染)
// GLFP 声明静态函数指针变量(零初始化; loadAllGlFuncs 逐个解析赋值)
#ifndef GLAPIENTRY
#define GLAPIENTRY __stdcall
#endif
#define GLFP static
GLFP void(GLAPIENTRY* PFN_glEnable)(unsigned);
GLFP void(GLAPIENTRY* PFN_glDisable)(unsigned);
GLFP void(GLAPIENTRY* PFN_glViewport)(int, int, int, int);
GLFP void(GLAPIENTRY* PFN_glClear)(unsigned);
GLFP void(GLAPIENTRY* PFN_glClearColor)(float, float, float, float);
GLFP void(GLAPIENTRY* PFN_glDepthFunc)(unsigned);
GLFP void(GLAPIENTRY* PFN_glDepthMask)(unsigned char);
GLFP void(GLAPIENTRY* PFN_glBlendFunc)(unsigned, unsigned);
GLFP void(GLAPIENTRY* PFN_glCullFace)(unsigned);
GLFP void(GLAPIENTRY* PFN_glFrontFace)(unsigned);
GLFP void(GLAPIENTRY* PFN_glReadPixels)(int, int, int, int, unsigned, unsigned, void*);
GLFP void(GLAPIENTRY* PFN_glPixelStorei)(unsigned, int);
GLFP unsigned(GLAPIENTRY* PFN_glGetError)(void);
GLFP const unsigned char*(GLAPIENTRY* PFN_glGetString)(unsigned);
GLFP void(GLAPIENTRY* PFN_glDrawArrays)(unsigned, int, int);
GLFP void(GLAPIENTRY* PFN_glFlush)(void);

GLFP void(GLAPIENTRY* PFN_glGenBuffers)(int, unsigned*);
GLFP void(GLAPIENTRY* PFN_glDeleteBuffers)(int, const unsigned*);
GLFP void(GLAPIENTRY* PFN_glBindBuffer)(unsigned, unsigned);
GLFP void(GLAPIENTRY* PFN_glBufferData)(unsigned, long long, const void*, unsigned);
GLFP void(GLAPIENTRY* PFN_glBufferSubData)(unsigned, long long, long long, const void*);
GLFP void(GLAPIENTRY* PFN_glBindBufferBase)(unsigned, unsigned, unsigned);
GLFP void*(GLAPIENTRY* PFN_glMapBuffer)(unsigned, unsigned);
GLFP unsigned char(GLAPIENTRY* PFN_glUnmapBuffer)(unsigned);

GLFP unsigned(GLAPIENTRY* PFN_glCreateShader)(unsigned);
GLFP void(GLAPIENTRY* PFN_glShaderSource)(unsigned, int, const char* const*, const int*);
GLFP void(GLAPIENTRY* PFN_glCompileShader)(unsigned);
GLFP unsigned(GLAPIENTRY* PFN_glCreateProgram)(void);
GLFP void(GLAPIENTRY* PFN_glAttachShader)(unsigned, unsigned);
GLFP void(GLAPIENTRY* PFN_glLinkProgram)(unsigned);
GLFP void(GLAPIENTRY* PFN_glUseProgram)(unsigned);
GLFP void(GLAPIENTRY* PFN_glDeleteShader)(unsigned);
GLFP void(GLAPIENTRY* PFN_glDeleteProgram)(unsigned);
GLFP void(GLAPIENTRY* PFN_glGetShaderiv)(unsigned, unsigned, int*);
GLFP void(GLAPIENTRY* PFN_glGetProgramiv)(unsigned, unsigned, int*);
GLFP void(GLAPIENTRY* PFN_glGetShaderInfoLog)(unsigned, int, int*, char*);
GLFP void(GLAPIENTRY* PFN_glGetProgramInfoLog)(unsigned, int, int*, char*);
GLFP int(GLAPIENTRY* PFN_glGetUniformLocation)(unsigned, const char*);
GLFP void(GLAPIENTRY* PFN_glUniform1i)(int, int);
GLFP void(GLAPIENTRY* PFN_glUniform1f)(int, float);
GLFP void(GLAPIENTRY* PFN_glUniform2f)(int, float, float);
GLFP void(GLAPIENTRY* PFN_glUniform3f)(int, float, float, float);
GLFP void(GLAPIENTRY* PFN_glUniform4f)(int, float, float, float, float);
GLFP void(GLAPIENTRY* PFN_glUniformMatrix4fv)(int, int, unsigned char, const float*);

GLFP void(GLAPIENTRY* PFN_glGenVertexArrays)(int, unsigned*);
GLFP void(GLAPIENTRY* PFN_glBindVertexArray)(unsigned);
GLFP void(GLAPIENTRY* PFN_glGenFramebuffers)(int, unsigned*);
GLFP void(GLAPIENTRY* PFN_glDeleteFramebuffers)(int, const unsigned*);
GLFP void(GLAPIENTRY* PFN_glBindFramebuffer)(unsigned, unsigned);
GLFP void(GLAPIENTRY* PFN_glFramebufferTexture2D)(unsigned, unsigned, unsigned, unsigned, int);
GLFP void(GLAPIENTRY* PFN_glGenRenderbuffers)(int, unsigned*);
GLFP void(GLAPIENTRY* PFN_glDeleteRenderbuffers)(int, const unsigned*);
GLFP void(GLAPIENTRY* PFN_glBindRenderbuffer)(unsigned, unsigned);
GLFP void(GLAPIENTRY* PFN_glRenderbufferStorage)(unsigned, unsigned, int, int);
GLFP void(GLAPIENTRY* PFN_glFramebufferRenderbuffer)(unsigned, unsigned, unsigned, unsigned);
GLFP unsigned(GLAPIENTRY* PFN_glCheckFramebufferStatus)(unsigned);
GLFP void(GLAPIENTRY* PFN_glGenTextures)(int, unsigned*);
GLFP void(GLAPIENTRY* PFN_glDeleteTextures)(int, const unsigned*);
GLFP void(GLAPIENTRY* PFN_glBindTexture)(unsigned, unsigned);
GLFP void(GLAPIENTRY* PFN_glTexImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*);
GLFP void(GLAPIENTRY* PFN_glTexParameteri)(unsigned, unsigned, int);
GLFP void(GLAPIENTRY* PFN_glActiveTexture)(unsigned);
GLFP void*(GLAPIENTRY* PFN_glFenceSync)(unsigned, int);
GLFP void(GLAPIENTRY* PFN_glDeleteSync)(void*);
GLFP unsigned(GLAPIENTRY* PFN_glClientWaitSync)(void*, unsigned, unsigned long long);
#undef GLFP

namespace {

// GL 常量 (本地定义, 避免头依赖)
constexpr unsigned GL_COMPILE_STATUS = 0x8B81;
constexpr unsigned GL_LINK_STATUS = 0x8B82;
constexpr unsigned GL_VERTEX_SHADER = 0x8B31;
constexpr unsigned GL_FRAGMENT_SHADER = 0x8B30;
constexpr unsigned GL_STATIC_DRAW = 0x88E4;
constexpr unsigned GL_STREAM_DRAW = 0x88E0;
constexpr unsigned GL_STREAM_READ = 0x88E1;
constexpr unsigned GL_SHADER_STORAGE_BUFFER = 0x90D2;
constexpr unsigned GL_PIXEL_PACK_BUFFER = 0x88EB;
constexpr unsigned GL_READ_ONLY = 0x88B8;
constexpr unsigned GL_FRAMEBUFFER = 0x8D40;
constexpr unsigned GL_RENDERBUFFER = 0x8D41;
constexpr unsigned GL_COLOR_ATTACHMENT0 = 0x8CE0;
constexpr unsigned GL_DEPTH_ATTACHMENT = 0x8D00;
constexpr unsigned GL_FRAMEBUFFER_COMPLETE = 0x8CD5;
constexpr unsigned GL_DEPTH_COMPONENT24 = 0x81A6;
constexpr unsigned GL_DEPTH_TEST = 0x0B71;
constexpr unsigned GL_DEPTH_BUFFER_BIT = 0x00000100;
constexpr unsigned GL_COLOR_BUFFER_BIT = 0x00004000;
constexpr unsigned GL_LESS = 0x0201;
constexpr unsigned GL_BACK = 0x0405;
constexpr unsigned GL_CULL_FACE = 0x0B44;
constexpr unsigned GL_CCW = 0x0901;
constexpr unsigned GL_BLEND = 0x0BE2;
constexpr unsigned GL_ONE = 1;
constexpr unsigned GL_ONE_MINUS_SRC_ALPHA = 0x0303;
constexpr unsigned GL_RGBA = 0x1908;
constexpr unsigned GL_RGBA8 = 0x8058;
constexpr unsigned GL_UNSIGNED_BYTE = 0x1401;
constexpr unsigned GL_UNSIGNED_INT = 0x1405;
constexpr unsigned GL_TEXTURE_2D = 0x0DE1;
constexpr unsigned GL_TEXTURE0 = 0x84C0;
constexpr unsigned GL_TEXTURE_MIN_FILTER = 0x2801;
constexpr unsigned GL_TEXTURE_MAG_FILTER = 0x2800;
constexpr unsigned GL_TEXTURE_WRAP_S = 0x2802;
constexpr unsigned GL_TEXTURE_WRAP_T = 0x2803;
constexpr unsigned GL_LINEAR = 0x2601;
constexpr unsigned GL_LINEAR_MIPMAP_LINEAR = 0x2703;
constexpr unsigned GL_REPEAT = 0x2901;
constexpr unsigned GL_MIRRORED_REPEAT = 0x8370;
constexpr unsigned GL_SYNC_GPU_COMMANDS_COMPLETE = 0x9117;
constexpr unsigned GL_SYNC_FLUSH_COMMANDS_BIT = 0x00000001;
constexpr unsigned GL_ALREADY_SIGNALED = 0x911A;
constexpr unsigned GL_CONDITION_SATISFIED = 0x911C;
constexpr unsigned GL_VERSION = 0x1F02;
constexpr unsigned GL_TRIANGLES = 0x0004;
constexpr unsigned GL_TIMEOUT_EXPIRED = 0x911B;

void* loadGl(const char* name) {
  static HMODULE ogl = LoadLibraryW(L"opengl32.dll");
  if (!ogl) return nullptr;
  void* p = (void*)GetProcAddress(ogl, name);
  if (p) return p;
  using WglGetProcAddrFn = PROC(WINAPI*)(LPCSTR);
  static WglGetProcAddrFn wglGetProc =
      (WglGetProcAddrFn)GetProcAddress(ogl, "wglGetProcAddress");
  if (!wglGetProc) return nullptr;
  return (void*)wglGetProc(name);
}

// wgl 核心4函数 (GetProcAddress 解析 — 零 opengl32.lib 链接依赖)
static HGLRC(WINAPI* wglCreateContextFn)(HDC);
static BOOL(WINAPI* wglDeleteContextFn)(HGLRC);
static BOOL(WINAPI* wglMakeCurrentFn)(HDC, HGLRC);
static PROC(WINAPI* wglGetProcAddressFn)(LPCSTR);

bool loadWglCore() {
  static HMODULE ogl = LoadLibraryW(L"opengl32.dll");
  if (!ogl) return false;
  wglCreateContextFn = (HGLRC(WINAPI*)(HDC))GetProcAddress(ogl, "wglCreateContext");
  wglDeleteContextFn = (BOOL(WINAPI*)(HGLRC))GetProcAddress(ogl, "wglDeleteContext");
  wglMakeCurrentFn = (BOOL(WINAPI*)(HDC, HGLRC))GetProcAddress(ogl, "wglMakeCurrent");
  wglGetProcAddressFn = (PROC(WINAPI*)(LPCSTR))GetProcAddress(ogl, "wglGetProcAddress");
  return wglCreateContextFn && wglDeleteContextFn && wglMakeCurrentFn &&
         wglGetProcAddressFn;
}

bool loadAllGlFuncs() {
  void** const table[] = {
    (void**)&PFN_glEnable,
    (void**)&PFN_glDisable,
    (void**)&PFN_glViewport,
    (void**)&PFN_glClear,
    (void**)&PFN_glClearColor,
    (void**)&PFN_glDepthFunc,
    (void**)&PFN_glDepthMask,
    (void**)&PFN_glBlendFunc,
    (void**)&PFN_glCullFace,
    (void**)&PFN_glFrontFace,
    (void**)&PFN_glReadPixels,
    (void**)&PFN_glPixelStorei,
    (void**)&PFN_glGetError,
    (void**)&PFN_glGetString,
    (void**)&PFN_glDrawArrays,
    (void**)&PFN_glFlush,
    (void**)&PFN_glGenBuffers,
    (void**)&PFN_glDeleteBuffers,
    (void**)&PFN_glBindBuffer,
    (void**)&PFN_glBufferData,
    (void**)&PFN_glBufferSubData,
    (void**)&PFN_glBindBufferBase,
    (void**)&PFN_glMapBuffer,
    (void**)&PFN_glUnmapBuffer,
    (void**)&PFN_glCreateShader,
    (void**)&PFN_glShaderSource,
    (void**)&PFN_glCompileShader,
    (void**)&PFN_glCreateProgram,
    (void**)&PFN_glAttachShader,
    (void**)&PFN_glLinkProgram,
    (void**)&PFN_glUseProgram,
    (void**)&PFN_glDeleteShader,
    (void**)&PFN_glDeleteProgram,
    (void**)&PFN_glGetShaderiv,
    (void**)&PFN_glGetProgramiv,
    (void**)&PFN_glGetShaderInfoLog,
    (void**)&PFN_glGetProgramInfoLog,
    (void**)&PFN_glGetUniformLocation,
    (void**)&PFN_glUniform1i,
    (void**)&PFN_glUniform1f,
    (void**)&PFN_glUniform2f,
    (void**)&PFN_glUniform3f,
    (void**)&PFN_glUniform4f,
    (void**)&PFN_glUniformMatrix4fv,
    (void**)&PFN_glGenVertexArrays,
    (void**)&PFN_glBindVertexArray,
    (void**)&PFN_glGenFramebuffers,
    (void**)&PFN_glDeleteFramebuffers,
    (void**)&PFN_glBindFramebuffer,
    (void**)&PFN_glFramebufferTexture2D,
    (void**)&PFN_glGenRenderbuffers,
    (void**)&PFN_glDeleteRenderbuffers,
    (void**)&PFN_glBindRenderbuffer,
    (void**)&PFN_glRenderbufferStorage,
    (void**)&PFN_glFramebufferRenderbuffer,
    (void**)&PFN_glCheckFramebufferStatus,
    (void**)&PFN_glGenTextures,
    (void**)&PFN_glDeleteTextures,
    (void**)&PFN_glBindTexture,
    (void**)&PFN_glTexImage2D,
    (void**)&PFN_glTexParameteri,
    (void**)&PFN_glActiveTexture,
    (void**)&PFN_glFenceSync,
    (void**)&PFN_glDeleteSync,
    (void**)&PFN_glClientWaitSync,
  };
  static const char* const names[] = {
    "glEnable", "glDisable", "glViewport", "glClear", "glClearColor",
    "glDepthFunc", "glDepthMask", "glBlendFunc", "glCullFace", "glFrontFace",
    "glReadPixels", "glPixelStorei", "glGetError", "glGetString",
    "glDrawArrays", "glFlush",
    "glGenBuffers", "glDeleteBuffers", "glBindBuffer", "glBufferData",
    "glBufferSubData", "glBindBufferBase", "glMapBuffer", "glUnmapBuffer",
    "glCreateShader", "glShaderSource", "glCompileShader", "glCreateProgram",
    "glAttachShader", "glLinkProgram", "glUseProgram", "glDeleteShader",
    "glDeleteProgram", "glGetShaderiv", "glGetProgramiv", "glGetShaderInfoLog",
    "glGetProgramInfoLog", "glGetUniformLocation", "glUniform1i",
    "glUniform1f", "glUniform2f", "glUniform3f", "glUniform4f",
    "glUniformMatrix4fv",
    "glGenVertexArrays", "glBindVertexArray",
    "glGenFramebuffers", "glDeleteFramebuffers", "glBindFramebuffer",
    "glFramebufferTexture2D",
    "glGenRenderbuffers", "glDeleteRenderbuffers", "glBindRenderbuffer",
    "glRenderbufferStorage", "glFramebufferRenderbuffer",
    "glCheckFramebufferStatus",
    "glGenTextures", "glDeleteTextures", "glBindTexture", "glTexImage2D",
    "glTexParameteri", "glActiveTexture",
    "glFenceSync", "glDeleteSync", "glClientWaitSync",
  };
  constexpr int N = sizeof(table) / sizeof(table[0]);
  static_assert(sizeof(names) / sizeof(names[0]) == N, "GL loader table mismatch");
  for (int i = 0; i < N; ++i) {
    *table[i] = loadGl(names[i]);
    if (!*table[i]) {
      dbgPrint("[gpu_scene] 缺失GL函数: %s\n", names[i]);
      return false;
    }
  }
  return true;
}

// ============================================================================
// WGL GL worker 服务 (懒启动单例)
// ============================================================================
struct Job {
  std::function<void()> fn;
  std::shared_ptr<std::promise<bool>> done;  // 非空=同步等待
};

struct Service {
  std::thread* workerThread = nullptr;
  std::mutex mtx;
  std::condition_variable cv;
  std::deque<Job> jobs;
  std::atomic<bool> stop{false};
  std::atomic<bool> glReady{false};
  std::atomic<bool> started{false};

  bool start() {
    bool expect = false;
    if (!started.compare_exchange_strong(expect, true))
      return glReady.load(); // 已启动: 直接报状态 (调用方轮询)
    workerThread = new std::thread([this] { workerMain(); });
    for (int i = 0; i < 500 && !glReady.load() && !stop.load(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return glReady.load();
  }

  void workerMain() {
#ifdef _WIN32
    // NORMAL — 本服务只承载 FBX 查看器/缩略图 GL 任务(粒子系统不依赖
    // 本服务, 见 gpu_scene.h)。BELOW_NORMAL 时被全速主循环(空闲也可 1400fps,
    // 每轮 Present)抢占 → 拖拽交互 mode0 job(渲染+fence等待+PBO回读)单程
    // 膨胀到 ~290ms(拖拽仅~3fps 更新)。NORMAL 与
    // 主线程同级按时间片轮转, 单 job 回到 ~10ms 级。
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
#endif
    // ---- 隐藏 1×1 Win32 窗口 + WGL 4.3 core (raw WGL, 零GLFW依赖) ----
    bool ok = false;
    HWND hwnd = nullptr;
    HDC hdc = nullptr;
    HGLRC ctx = nullptr;
    do {
      static ATOM clsAtom = 0;
      LPCWSTR clsName = L"fcc_gpu_scene_wgl";
      if (!clsAtom) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_OWNDC;
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = clsName;
        clsAtom = RegisterClassExW(&wc);
      }
      if (!clsAtom) break;
      // 隐藏窗口建在渲染卡的活动显示器上（图形设置指定卡持有显示器时
      // GL 上下文与 D3D 设备同卡；无活动显示器保持默认主显示器位置）
      int gsx = 0, gsy = 0;
#ifdef FCC_USE_DX11
      {
        LONG mx = 0, my = 0;
        if (dx11RenderAdapterMonitorOrigin(&mx, &my)) { gsx = (int)mx; gsy = (int)my; }
      }
#endif
      hwnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, clsName,
                             L"", WS_POPUP, gsx, gsy, 1, 1, nullptr, nullptr,
                             GetModuleHandleW(nullptr), nullptr);
      if (!hwnd) break;
      hdc = GetDC(hwnd);
      if (!hdc) break;
      PIXELFORMATDESCRIPTOR pfd{};
      pfd.nSize = sizeof(pfd);
      pfd.nVersion = 1;
      pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
      pfd.iPixelType = PFD_TYPE_RGBA;
      pfd.cColorBits = 32;
      pfd.cDepthBits = 24;
      pfd.cStencilBits = 8;
      pfd.iLayerType = PFD_MAIN_PLANE;
      int pf = ChoosePixelFormat(hdc, &pfd);
      if (!pf || !SetPixelFormat(hdc, pf, &pfd)) break;
      if (!loadWglCore()) break;
      HGLRC tmp = wglCreateContextFn(hdc);
      if (!tmp || !wglMakeCurrentFn(hdc, tmp)) {
        if (tmp) wglDeleteContextFn(tmp);
        break;
      }
      using WglCreateContextAttribsFn = HGLRC(WINAPI*)(HDC, HGLRC, const int*);
      auto wglCreateContextAttribs =
          (WglCreateContextAttribsFn)(void*)wglGetProcAddressFn(
              "wglCreateContextAttribsARB");
      if (wglCreateContextAttribs) {
        int attribs[] = {0x2091 /*WGL_CONTEXT_MAJOR_VERSION_ARB*/, 4,
                         0x2092 /*WGL_CONTEXT_MINOR_VERSION_ARB*/, 3,
                         0x9126 /*WGL_CONTEXT_PROFILE_MASK_ARB*/,
                         0x0001 /*WGL_CONTEXT_CORE_PROFILE_BIT_ARB*/, 0};
        ctx = wglCreateContextAttribs(hdc, nullptr, attribs);
      }
      wglMakeCurrentFn(hdc, nullptr);
      wglDeleteContextFn(tmp);
      if (!ctx || !wglMakeCurrentFn(hdc, ctx)) {
        if (ctx) { wglDeleteContextFn(ctx); ctx = nullptr; }
        break;
      }
      if (!loadAllGlFuncs()) break;
      const char* ver =
          PFN_glGetString ? (const char*)PFN_glGetString(GL_VERSION) : nullptr;
      int major = ver ? atoi(ver) : 0;
      if (major < 4) {
        dbgPrint("[gpu_scene] GL版本过低: %s (需4.3+)\n", ver ? ver : "?");
        break;
      }
      ok = true;
      dbgPrint("[gpu_scene] GL worker就绪: %s | %s\n",
               (const char*)PFN_glGetString(0x1F01 /*RENDERER*/), ver);
    } while (false);

    glReady.store(ok);
    if (!ok) {
      dbgPrint("[gpu_scene] GL上下文创建失败 — FBX GPU渲染不可用(无CPU回退)\n");
      if (hdc) ReleaseDC(hwnd, hdc);
      if (hwnd) DestroyWindow(hwnd);
      for (;;) { // 排空队列(报失败)
        Job j;
        {
          std::unique_lock<std::mutex> lk(mtx);
          if (jobs.empty()) return;
          j = std::move(jobs.front());
          jobs.pop_front();
        }
        if (j.done) j.done->set_value(false);
      }
    }

    // ---- 常驻作业循环 (进程退出走TerminateProcess, 与粒子worker同约定) ----
    for (;;) {
      std::deque<Job> batch;
      {
        std::unique_lock<std::mutex> lk(mtx);
        cv.wait_for(lk, std::chrono::milliseconds(200), [this] {
          return stop.load() || !jobs.empty();
        });
        if (stop.load() && jobs.empty()) break;
        batch.swap(jobs);
      }
#ifdef _WIN32
      MSG msg;
      while (PeekMessageW(&msg, (HWND)-1, 0, 0, PM_REMOVE))
        DispatchMessageW(&msg);
#endif
      for (auto& j : batch) {
        try {
          j.fn();
          if (j.done) j.done->set_value(true);
        } catch (const std::exception& e) {
          dbgPrint("[gpu_scene] job异常: %s\n", e.what());
          if (j.done) j.done->set_value(false);
        } catch (...) {
          dbgPrint("[gpu_scene] job未知异常\n");
          if (j.done) j.done->set_value(false);
        }
      }
    }
    if (ctx) wglDeleteContextFn(ctx);
    if (hdc) ReleaseDC(hwnd, hdc);
    if (hwnd) DestroyWindow(hwnd);
  }
};

Service& svc() {
  static Service s;
  return s;
}

} // namespace

bool ensureService() {
  if (svc().glReady.load()) return true;
  return svc().start();
}

bool serviceReady() { return svc().glReady.load(); }

void servicePost(std::function<void()> f) {
  {
    std::lock_guard<std::mutex> lk(svc().mtx);
    svc().jobs.push_back({std::move(f), nullptr});
  }
  svc().cv.notify_all();
}

bool servicePostWait(std::function<void()> f, int timeoutMs) {
  auto pr = std::make_shared<std::promise<bool>>();
  auto fut = pr->get_future();
  {
    std::lock_guard<std::mutex> lk(svc().mtx);
    svc().jobs.push_back({std::move(f), pr});
  }
  svc().cv.notify_all();
  return fut.wait_for(std::chrono::milliseconds(timeoutMs)) ==
             std::future_status::ready &&
         fut.get();
}

void serviceShutdown() {
  svc().stop.store(true);
  svc().cv.notify_all();
}

// ============================================================================
// SceneGpu::Impl — GPU资源 + 渲染
// ============================================================================
struct SceneGpu::Impl {
  // ---- SSBO ----
  unsigned vertSSBO = 0;     // binding0: 2×vec4/顶点
  unsigned skinSSBO = 0;     // binding1: 2×vec4/顶点 [bidx][w]
  unsigned matSSBO = 0;      // binding2: 蒙皮/槽矩阵 mat4[] (逐帧stream)
  unsigned subSSBO = 0;      // binding3: ivec4 (vertOffset, vertCount, matIdx, -)
  unsigned matParamSSBO = 0; // binding4: 材质 [baseColor4, roughness, texIdx, 0, 0]
  // ---- 纹理 ----
  std::vector<unsigned> texs;
  unsigned whiteTex = 0;
  // ---- FBO ----
  unsigned fbo = 0, colorRb = 0, depthRb = 0;
  int fboW = 0, fboH = 0;
  // ---- PBO回读 ----
  unsigned pbo = 0;
  long long pboSize = 0;
  void* prevFence = nullptr;   // 异步帧围栏
  uint32_t* prevOut = nullptr;
  int prevW = 0, prevH = 0;
  // ---- 程序 ----
  unsigned prog = 0;
  unsigned progGen = 0;        // shaderMgr version (热重载代数)
  unsigned vao = 0;
  // ---- 场景 ----
  struct CpuMaterial {
    float baseColor[4];
    float roughness;
    int texture;
    bool doubleSided;
  };
  std::vector<CpuMaterial> cpuMaterials;
  struct SubmeshDraw {
    int vertOffset, vertCount, matIdx;
    float centroid[3];
    bool transparent;
    float viewDepth;
  };
  std::vector<SubmeshDraw> drawOrder;
  int opaqueCount = 0;
  float boundsCenter[3] = {0, 0, 0};
  float boundsRadius = 1.0f;
  // ---- 统计 ----
  double lastMs = 0;
  long long drawnTris = 0;

  ~Impl() { destroyGl(); }

  // ---------------------------------------------------------------- 程序
  bool buildProgram() {
    unsigned gen = shaderMgr::version();
    if (prog && gen == progGen) return true;
    const char* vsSrc = shaderMgr::getSource("glsl/scene/vs_scene_mesh.glsl", "scene");
    const char* fsSrc = shaderMgr::getSource("glsl/scene/fs_scene_mesh.glsl", "scene");
    if (!vsSrc || !fsSrc) {
      dbgPrint("[gpu_scene] scene shader源缺失\n");
      return prog != 0; // 失败保留旧程序
    }
    unsigned vs = PFN_glCreateShader(GL_VERTEX_SHADER);
    unsigned fs = PFN_glCreateShader(GL_FRAGMENT_SHADER);
    PFN_glShaderSource(vs, 1, &vsSrc, nullptr);
    PFN_glShaderSource(fs, 1, &fsSrc, nullptr);
    PFN_glCompileShader(vs);
    PFN_glCompileShader(fs);
    unsigned newProg = PFN_glCreateProgram();
    PFN_glAttachShader(newProg, vs);
    PFN_glAttachShader(newProg, fs);
    PFN_glLinkProgram(newProg);
    int okVs = 0, okFs = 0, okLink = 0;
    PFN_glGetShaderiv(vs, GL_COMPILE_STATUS, &okVs);
    PFN_glGetShaderiv(fs, GL_COMPILE_STATUS, &okFs);
    PFN_glGetProgramiv(newProg, GL_LINK_STATUS, &okLink);
    PFN_glDeleteShader(vs);
    PFN_glDeleteShader(fs);
    if (!okVs || !okFs || !okLink) {
      char log[2048] = {};
      PFN_glGetProgramInfoLog(newProg, sizeof(log), nullptr, log);
      dbgPrint("[gpu_scene] scene program编译失败: %s\n", log);
      PFN_glDeleteProgram(newProg);
      return prog != 0;
    }
    if (prog) PFN_glDeleteProgram(prog);
    prog = newProg;
    progGen = gen;
    uni.uVP = PFN_glGetUniformLocation(prog, "uVP");
    uni.uSubVertOff = PFN_glGetUniformLocation(prog, "uSubVertOff");
    uni.uSubMatIdx = PFN_glGetUniformLocation(prog, "uSubMatIdx");
    uni.uPass = PFN_glGetUniformLocation(prog, "uPass");
    uni.uCamDir = PFN_glGetUniformLocation(prog, "uCamDir");
    uni.uLight = PFN_glGetUniformLocation(prog, "uLight");
    uni.uEnv = PFN_glGetUniformLocation(prog, "uEnv");
    uni.uAniso = PFN_glGetUniformLocation(prog, "uAniso");
    uni.uNorm = PFN_glGetUniformLocation(prog, "uNorm");
    uni.uPbr2 = PFN_glGetUniformLocation(prog, "uPbr2");
    uni.uPbr3 = PFN_glGetUniformLocation(prog, "uPbr3");
    uni.uMatBase = PFN_glGetUniformLocation(prog, "uMatBase");
    uni.uMatRp = PFN_glGetUniformLocation(prog, "uMatRp");
    return true;
  }

  struct ProgUniforms {
    int uVP = -1, uSubVertOff = -1, uSubMatIdx = -1, uPass = -1;
    int uCamDir = -1, uLight = -1, uEnv = -1, uAniso = -1, uNorm = -1;
    int uPbr2 = -1, uPbr3 = -1, uMatBase = -1, uMatRp = -1;
  } uni;

  // ---------------------------------------------------------------- 释放
  void destroyGl() {
    auto delBuf = [](unsigned& b) {
      if (b) { PFN_glDeleteBuffers(1, &b); b = 0; }
    };
    delBuf(vertSSBO); delBuf(skinSSBO); delBuf(matSSBO);
    delBuf(subSSBO); delBuf(matParamSSBO);
    for (unsigned& t : texs)
      if (t) { PFN_glDeleteTextures(1, &t); t = 0; }
    texs.clear();
    if (whiteTex) { PFN_glDeleteTextures(1, &whiteTex); whiteTex = 0; }
    if (fbo) { PFN_glDeleteFramebuffers(1, &fbo); fbo = 0; }
    if (colorRb) { PFN_glDeleteRenderbuffers(1, &colorRb); colorRb = 0; }
    if (depthRb) { PFN_glDeleteRenderbuffers(1, &depthRb); depthRb = 0; }
    fboW = fboH = 0;
    delBuf(pbo);
    pboSize = 0;
    if (prevFence) { PFN_glDeleteSync(prevFence); prevFence = nullptr; }
    prevOut = nullptr;
    if (prog) { PFN_glDeleteProgram(prog); prog = 0; }
    progGen = 0;
    vao = 0;
  }

  // ---------------------------------------------------------------- 纹理上传
  unsigned uploadTexture(const BuildTexture& bt) {
    if (!bt.rgba || bt.w <= 0 || bt.h <= 0 || bt.mipCount <= 0) return 0;
    unsigned tex = 0;
    PFN_glGenTextures(1, &tex);
    PFN_glBindTexture(GL_TEXTURE_2D, tex);
    // 逐 mip 上传 (行翻转: CPU顶行在前 → GL v=0在底; 各mip独立翻转)
    // mipOffsets为空=mip0单层连续存储(粒子槽像素路径), 偏移取0
    std::vector<uint32_t> flipped;
    for (int m = 0; m < bt.mipCount; ++m) {
      int mw = bt.w >> m; if (mw < 1) mw = 1;
      int mh = bt.h >> m; if (mh < 1) mh = 1;
      const uint32_t* src =
          bt.rgba + (bt.mipOffsets ? bt.mipOffsets[m] : 0);
      flipped.resize((size_t)mw * mh);
      for (int y = 0; y < mh; ++y) {
        memcpy(&flipped[(size_t)y * mw], &src[(size_t)(mh - 1 - y) * mw],
               (size_t)mw * 4);
      }
      PFN_glTexImage2D(GL_TEXTURE_2D, m, GL_RGBA8, mw, mh, 0, GL_RGBA,
                       GL_UNSIGNED_BYTE, flipped.data());
    }
    // 单层mip禁用mipmap过滤(链不完整→严格驱动采样为黑)
    PFN_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                        bt.mipCount > 1 ? GL_LINEAR_MIPMAP_LINEAR
                                        : GL_LINEAR);
    PFN_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    PFN_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    PFN_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    PFN_glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
  }

  // ---------------------------------------------------------------- FBO
  bool ensureFbo(int w, int h) {
    if (fbo && fboW == w && fboH == h) return true;
    if (fbo) { PFN_glDeleteFramebuffers(1, &fbo); fbo = 0; }
    if (colorRb) { PFN_glDeleteRenderbuffers(1, &colorRb); colorRb = 0; }
    if (depthRb) { PFN_glDeleteRenderbuffers(1, &depthRb); depthRb = 0; }
    PFN_glGenRenderbuffers(1, &colorRb);
    PFN_glBindRenderbuffer(GL_RENDERBUFFER, colorRb);
    PFN_glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
    PFN_glGenRenderbuffers(1, &depthRb);
    PFN_glBindRenderbuffer(GL_RENDERBUFFER, depthRb);
    PFN_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);
    PFN_glBindRenderbuffer(GL_RENDERBUFFER, 0);
    PFN_glGenFramebuffers(1, &fbo);
    PFN_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    PFN_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                  GL_RENDERBUFFER, colorRb);
    PFN_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                  GL_RENDERBUFFER, depthRb);
    unsigned st = PFN_glCheckFramebufferStatus(GL_FRAMEBUFFER);
    PFN_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
      dbgPrint("[gpu_scene] FBO不完整: 0x%X (%dx%d)\n", st, w, h);
      return false;
    }
    fboW = w; fboH = h;
    return true;
  }

  // ---------------------------------------------------------------- 回读收集
  // GL回读为底→顶行序; CPU消费管线(dx11UpdateTexture/缩略图下采样)期望
  // 顶→底 → 行翻转拷贝 (纯字节重排, 非像素处理)
  static void copyRowsFlipped(uint32_t* dst, const void* src, int w, int h) {
    const uint32_t* s = (const uint32_t*)src;
    for (int y = 0; y < h; ++y)
      memcpy(dst + (size_t)y * w, s + (size_t)(h - 1 - y) * w,
             (size_t)w * 4);
  }
  // #2055: 丢弃挂起的异步回读 (prevOut指向的buffer即将失效/尺寸将变 —
  // 防悬空写入与尺寸不匹配越界)。仅GL线程调用。
  void invalidatePendingReadback() {
    if (prevFence) {
      PFN_glDeleteSync(prevFence);
      prevFence = nullptr;
    }
    prevOut = nullptr;
  }
  // 返回是否收集到了新帧(围栏已signal → PBO→outPixels)
  bool collectPrevFrame() {
    if (!prevFence) return false;
    unsigned r = PFN_glClientWaitSync(prevFence, 0, 0); // 零超时探测
    if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED) return false;
    PFN_glDeleteSync(prevFence);
    prevFence = nullptr;
    if (!prevOut || !pbo) { prevOut = nullptr; return false; }
    PFN_glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    void* ptr = PFN_glMapBuffer(GL_PIXEL_PACK_BUFFER, GL_READ_ONLY);
    bool ok = false;
    if (ptr) {
      copyRowsFlipped(prevOut, ptr, prevW, prevH);
      PFN_glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
      ok = true;
    }
    PFN_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    prevOut = nullptr;
    return ok;
  }

  // ---------------------------------------------------------------- 构建
  bool build(const BuildDesc& d) {
    destroyGl();
    if (!d.verts8 || d.vertexCount <= 0 || d.submeshes.empty()) return false;
    // 顶点 SSBO (统一8float布局 — 与粒子mesh SSBO同构)
    PFN_glGenBuffers(1, &vertSSBO);
    PFN_glBindBuffer(GL_SHADER_STORAGE_BUFFER, vertSSBO);
    PFN_glBufferData(GL_SHADER_STORAGE_BUFFER,
                     (long long)d.vertexCount * 8 * sizeof(float), d.verts8,
                     GL_STATIC_DRAW);
    // 蒙皮 SSBO (8float: bidx0..3, w0..3; 缺省=slot0 权重(1,0,0,0))
    std::vector<float> defaultSkin;
    const float* skin = d.skin8;
    if (!skin) {
      defaultSkin.assign((size_t)d.vertexCount * 8, 0.0f);
      for (int i = 0; i < d.vertexCount; ++i)
        defaultSkin[(size_t)i * 8 + 4] = 1.0f; // w0=1 → slot0(bidx全0)
      skin = defaultSkin.data();
    }
    PFN_glGenBuffers(1, &skinSSBO);
    PFN_glBindBuffer(GL_SHADER_STORAGE_BUFFER, skinSSBO);
    PFN_glBufferData(GL_SHADER_STORAGE_BUFFER,
                     (long long)d.vertexCount * 8 * sizeof(float), skin,
                     GL_STATIC_DRAW);
    // 材质参数 SSBO: [baseColor(4), roughness, texIdx, 0, 0]
    if (!d.materials.empty()) {
      std::vector<float> mats((size_t)d.materials.size() * 8, 0.0f);
      for (size_t i = 0; i < d.materials.size(); ++i) {
        const BuildMaterial& m = d.materials[i];
        memcpy(&mats[i * 8], m.baseColor, 4 * sizeof(float));
        mats[i * 8 + 4] = m.roughness;
        mats[i * 8 + 5] = (float)m.texture;
      }
      PFN_glGenBuffers(1, &matParamSSBO);
      PFN_glBindBuffer(GL_SHADER_STORAGE_BUFFER, matParamSSBO);
      PFN_glBufferData(GL_SHADER_STORAGE_BUFFER,
                       (long long)mats.size() * sizeof(float), mats.data(),
                       GL_STATIC_DRAW);
    }
    // 子网格 SSBO: ivec4(vertOffset, vertCount, matIdx, -1)
    {
      std::vector<int> subs((size_t)d.submeshes.size() * 4);
      for (size_t i = 0; i < d.submeshes.size(); ++i) {
        const BuildSubMesh& s = d.submeshes[i];
        subs[i * 4] = s.vertexOffset;
        subs[i * 4 + 1] = s.vertexCount;
        subs[i * 4 + 2] = s.material;
        subs[i * 4 + 3] = -1;
      }
      PFN_glGenBuffers(1, &subSSBO);
      PFN_glBindBuffer(GL_SHADER_STORAGE_BUFFER, subSSBO);
      PFN_glBufferData(GL_SHADER_STORAGE_BUFFER,
                       (long long)subs.size() * sizeof(int), subs.data(),
                       GL_STATIC_DRAW);
    }
    // 蒙皮矩阵表 SSBO 兜底: 静态场景(skinTable=空)时 VS 仍读 mats[] →
    // 预置1个单位阵(槽0)避免未绑定 SSBO 未定义读; 逐帧上传走 orphan+subData
    if (!matSSBO) {
      float ident[16];
      fbxm::Mat4 I = fbxm::mat4Identity();
      memcpy(ident, I.m, sizeof(ident));
      PFN_glGenBuffers(1, &matSSBO);
      PFN_glBindBuffer(GL_SHADER_STORAGE_BUFFER, matSSBO);
      PFN_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(ident), ident,
                       GL_STREAM_DRAW);
    }
    PFN_glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // 贴图
    texs.reserve(d.textures.size());
    for (const auto& bt : d.textures) texs.push_back(uploadTexture(bt));
    // 白色兜底纹理 (无贴图材质)
    PFN_glGenTextures(1, &whiteTex);
    PFN_glBindTexture(GL_TEXTURE_2D, whiteTex);
    uint32_t white = 0xFFFFFFFFu;
    PFN_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, &white);
    PFN_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    PFN_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    PFN_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    PFN_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    PFN_glBindTexture(GL_TEXTURE_2D, 0);
    // PBO (按查看器最大档预留)
    pboSize = (long long)1920 * 1080 * 4;
    PFN_glGenBuffers(1, &pbo);
    PFN_glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    PFN_glBufferData(GL_PIXEL_PACK_BUFFER, pboSize, nullptr, GL_STREAM_READ);
    PFN_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    // VAO (core profile 必绑; 无attributes — 顶点全SSBO取)
    PFN_glGenVertexArrays(1, &vao);
    // 绘制顺序 + 包围
    drawOrder.clear();
    for (const auto& s : d.submeshes) {
      SubmeshDraw sd{s.vertexOffset, s.vertexCount, s.material,
                     {s.centroid[0], s.centroid[1], s.centroid[2]},
                     s.transparent, 0.0f};
      drawOrder.push_back(sd);
    }
    opaqueCount = d.opaqueCount > 0 ? d.opaqueCount : 0;
    memcpy(boundsCenter, d.boundsCenter, sizeof(boundsCenter));
    boundsRadius = d.boundsRadius > 1e-6f ? d.boundsRadius : 1.0f;
    if (!buildProgram()) return false;
    dbgPrint("[gpu_scene] build: %d顶点 %zu子网格(%d不透明) %zu贴图 prog=%d\n",
             d.vertexCount, d.submeshes.size(), opaqueCount, d.textures.size(),
             (int)prog);
    return true;
  }

  // ---------------------------------------------------------------- 相机
  static fbxm::Vec3 eyePos(const OrbitCamera& c) {
    float cp = std::cos(c.pitch), sp = std::sin(c.pitch);
    float cy = std::cos(c.yaw), sy = std::sin(c.yaw);
    return fbxm::Vec3{c.target[0] + c.dist * cp * sy,
                      c.target[1] + c.dist * sp,
                      c.target[2] + c.dist * cp * cy};
  }

  // ---------------------------------------------------------------- 绘制
  // mode: 0=同步渲染+阻塞回读 1=异步渲染(先收集上一帧) 2=仅收集上一帧
  bool drawFrame(const float* skinTable, int matrixCount,
                 const OrbitCamera& cam, const PbrParams& p,
                 uint32_t clearColorArgb, int outW, int outH,
                 uint32_t* outPixels, int mode, RenderStats* stats) {
    if (mode == 2) return collectPrevFrame(); // 静态模型兜底收集
    auto t0 = std::chrono::steady_clock::now();
    bool gotFrame = collectPrevFrame();       // 异步路径顺带收集上一帧
    if (!prog && !buildProgram()) return gotFrame;
    if (!ensureFbo(outW, outH)) return gotFrame;

    // ---- 状态 ----
    PFN_glBindVertexArray(vao);
    PFN_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    PFN_glViewport(0, 0, outW, outH);
    float ca = ((clearColorArgb >> 24) & 0xFF) / 255.0f;
    float cr = ((clearColorArgb >> 16) & 0xFF) / 255.0f * ca; // 预乘
    float cg = ((clearColorArgb >> 8) & 0xFF) / 255.0f * ca;
    float cb = (clearColorArgb & 0xFF) / 255.0f * ca;
    PFN_glClearColor(cr, cg, cb, ca);
    PFN_glDepthMask(1);
    PFN_glDisable(GL_BLEND);
    PFN_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    PFN_glEnable(GL_DEPTH_TEST);
    PFN_glDepthFunc(GL_LESS);
    PFN_glEnable(GL_CULL_FACE);
    PFN_glCullFace(GL_BACK);
    PFN_glFrontFace(GL_CCW);

    // ---- 相机 (与 fbxr::renderScene 同公式) ----
    float aspect = (float)outW / (float)outH;
    float zNear = fbxm::clampf(cam.dist * 0.008f, 0.005f, 1e9f);
    float zFar = cam.dist + boundsRadius * 3.0f + 10.0f;
    fbxm::Vec3 eye = eyePos(cam);
    fbxm::Mat4 view = fbxm::mat4LookAt(
        eye, {cam.target[0], cam.target[1], cam.target[2]}, {0, 1, 0});
    fbxm::Mat4 proj = fbxm::mat4Perspective(cam.fovY, aspect, zNear, zFar);
    fbxm::Mat4 vp = fbxm::mat4Mul(proj, view);
    fbxm::Vec3 camDir =
        fbxm::normalize(fbxm::Vec3{cam.target[0], cam.target[1],
                                   cam.target[2]} - eye);

    // ---- 程序 + 全局 uniform ----
    PFN_glUseProgram(prog);
    if (uni.uVP >= 0) PFN_glUniformMatrix4fv(uni.uVP, 1, 0, vp.m);
    if (uni.uCamDir >= 0)
      PFN_glUniform3f(uni.uCamDir, camDir.x, camDir.y, camDir.z);
    if (uni.uLight >= 0)
      PFN_glUniform4f(uni.uLight, p.lightRoll, p.lightPitch,
                      fbxm::clampf(p.lightStr, 0.0f, 2.0f), p.envAmbientCoef);
    if (uni.uEnv >= 0)
      PFN_glUniform3f(uni.uEnv, p.envAmbient[0], p.envAmbient[1],
                      p.envAmbient[2]);
    if (uni.uAniso >= 0)
      PFN_glUniform4f(uni.uAniso, p.anisoColor[0], p.anisoColor[1],
                      p.anisoColor[2], p.anisoStrength);
    if (uni.uNorm >= 0)
      PFN_glUniform4f(uni.uNorm, p.useNormalMap ? 1.0f : 0.0f,
                      p.normalStrength, p.normalFreq, p.specScale);
    if (uni.uPbr2 >= 0)
      PFN_glUniform4f(uni.uPbr2, p.metallic, p.alphaCutoff,
                      p.rippleOn ? 1.0f : 0.0f, p.rippleAmp);
    if (uni.uPbr3 >= 0)
      PFN_glUniform4f(uni.uPbr3, p.rippleScale, (float)p.uvWrapU,
                      (float)p.uvWrapV, 0.0f);
    if (uni.uMatBase >= 0) PFN_glUniform4f(uni.uMatBase, 1, 1, 1, 1);
    if (uni.uMatRp >= 0) PFN_glUniform4f(uni.uMatRp, 0.75f, 0, 0, 0);

    // ---- SSBO绑定 ----
    PFN_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, vertSSBO);
    PFN_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, skinSSBO);
    PFN_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, matSSBO);
    PFN_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, subSSBO);
    if (matParamSSBO)
      PFN_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, matParamSSBO);

    // ---- 蒙皮矩阵表上传 (orphan+stream, 每帧小数据) ----
    if (skinTable && matrixCount > 0) {
      PFN_glBindBuffer(GL_SHADER_STORAGE_BUFFER, matSSBO);
      PFN_glBufferData(GL_SHADER_STORAGE_BUFFER,
                       (long long)matrixCount * 16 * sizeof(float), nullptr,
                       GL_STREAM_DRAW);
      PFN_glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                          (long long)matrixCount * 16 * sizeof(float),
                          skinTable);
      PFN_glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }

    // ---- 透明批次视深排序 (远→近; 质心视线深度) ----
    for (size_t i = (size_t)opaqueCount; i < drawOrder.size(); ++i) {
      SubmeshDraw& s = drawOrder[i];
      s.viewDepth = (s.centroid[0] - eye.x) * camDir.x +
                    (s.centroid[1] - eye.y) * camDir.y +
                    (s.centroid[2] - eye.z) * camDir.z;
    }
    std::vector<SubmeshDraw*> trans;
    trans.reserve(drawOrder.size() - (size_t)opaqueCount);
    for (size_t i = (size_t)opaqueCount; i < drawOrder.size(); ++i)
      trans.push_back(&drawOrder[i]);
    std::sort(trans.begin(), trans.end(),
              [](const SubmeshDraw* a, const SubmeshDraw* b) {
                return a->viewDepth > b->viewDepth; // 远(深度大)先画
              });

    // ---- 绘制 ----
    long long tris = 0;
    auto drawSub = [&](const SubmeshDraw& s, int pass) {
      float baseColor[4] = {0.8f, 0.8f, 0.8f, 1.0f};
      float roughness = 0.75f;
      int texIdx = -1;
      if (s.matIdx >= 0 && s.matIdx < (int)cpuMaterials.size()) {
        const CpuMaterial& m = cpuMaterials[s.matIdx];
        memcpy(baseColor, m.baseColor, sizeof(baseColor));
        roughness = m.roughness;
        texIdx = m.texture;
        // 双面材质(glTF doubleSided)禁背面剔除; 单面恢复(材质间状态切换)
        if (m.doubleSided)
          PFN_glDisable(GL_CULL_FACE);
        else
          PFN_glEnable(GL_CULL_FACE);
      }
      unsigned tex = whiteTex;
      bool hasTex = false;
      if (texIdx >= 0 && texIdx < (int)texs.size() && texs[texIdx]) {
        tex = texs[texIdx];
        hasTex = true;   // CPU光栅语义: 有贴图=texel直出覆盖diffuse色
      }
      PFN_glActiveTexture(GL_TEXTURE0);
      PFN_glBindTexture(GL_TEXTURE_2D, tex);
      PFN_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
                          p.uvWrapU ? GL_MIRRORED_REPEAT : GL_REPEAT);
      PFN_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
                          p.uvWrapV ? GL_MIRRORED_REPEAT : GL_REPEAT);
      if (uni.uSubVertOff >= 0) PFN_glUniform1i(uni.uSubVertOff, s.vertOffset);
      if (uni.uSubMatIdx >= 0) PFN_glUniform1i(uni.uSubMatIdx, s.matIdx);
      if (uni.uPass >= 0) PFN_glUniform1i(uni.uPass, pass);
      if (uni.uMatBase >= 0)
        PFN_glUniform4f(uni.uMatBase, baseColor[0], baseColor[1], baseColor[2],
                        baseColor[3]);
      if (uni.uMatRp >= 0)
        PFN_glUniform4f(uni.uMatRp, roughness, hasTex ? 1.0f : 0.0f, 0, 0);
      PFN_glDrawArrays(GL_TRIANGLES, 0, s.vertCount);
      tris += s.vertCount / 3;
    };

    // pass0: 不透明 (blend关, 深度写)
    for (int i = 0; i < opaqueCount; ++i) drawSub(drawOrder[i], 0);
    // pass1: 透明的不透明texel (blend关, 深度写 — 复刻CPU逐像素语义)
    for (SubmeshDraw* s : trans) drawSub(*s, 1);
    // pass2: 透明软alpha (预乘over, 深度只测不写)
    PFN_glEnable(GL_BLEND);
    PFN_glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    PFN_glDepthMask(0);
    for (SubmeshDraw* s : trans) drawSub(*s, 2);
    PFN_glDepthMask(1);
    PFN_glDisable(GL_BLEND);
    drawnTris = tris;

    // ---- 回读 (PBO异步DMA) ----
    long long need = (long long)outW * outH * 4;
    if (need > pboSize) {
      PFN_glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
      PFN_glBufferData(GL_PIXEL_PACK_BUFFER, need, nullptr, GL_STREAM_READ);
      PFN_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
      pboSize = need;
    }
    PFN_glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    PFN_glReadPixels(0, 0, outW, outH, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    PFN_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);

    if (mode == 0) {
      // 同步: 阻塞等GPU完成 → 拷贝(行翻转: GL底→顶 → CPU顶→底) (首帧/缩略图)
      void* fence = PFN_glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
      if (fence) {
        for (;;) {
          unsigned r = PFN_glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT,
                                            3000000000ULL);
          if (r == GL_ALREADY_SIGNALED || r == GL_CONDITION_SATISFIED ||
              r == GL_TIMEOUT_EXPIRED || r == 0)
            break;
        }
        PFN_glDeleteSync(fence);
      }
      PFN_glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
      void* ptr = PFN_glMapBuffer(GL_PIXEL_PACK_BUFFER, GL_READ_ONLY);
      if (ptr && outPixels) {
        copyRowsFlipped(outPixels, ptr, outW, outH);
        gotFrame = true;
      }
      if (ptr) PFN_glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
      PFN_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
      PFN_glFlush();
    } else {
      // 异步: 围栏挂起, 下次调用收集进 outPixels
      if (prevFence) PFN_glDeleteSync(prevFence);
      prevFence = PFN_glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
      prevOut = outPixels;
      prevW = outW;
      prevH = outH;
    }

    PFN_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    PFN_glBindVertexArray(0);
    auto t1 = std::chrono::steady_clock::now();
    lastMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (stats) { stats->lastMs = lastMs; stats->drawnTriangles = drawnTris; }
    return gotFrame;
  }
};

// ============================================================================
// SceneGpu 公共接口 (仅GL线程调用)
// ============================================================================
SceneGpu::~SceneGpu() { destroy(); }

bool SceneGpu::build(const BuildDesc& desc) {
  if (!impl_) impl_ = new Impl();
  // CPU材质镜像 (drawSub贴图绑定)
  impl_->cpuMaterials.clear();
  impl_->cpuMaterials.reserve(desc.materials.size());
  for (const auto& m : desc.materials) {
    Impl::CpuMaterial cm;
    memcpy(cm.baseColor, m.baseColor, sizeof(cm.baseColor));
    cm.roughness = m.roughness;
    cm.texture = m.texture;
    cm.doubleSided = m.doubleSided;
    impl_->cpuMaterials.push_back(cm);
  }
  return impl_->build(desc);
}

bool SceneGpu::drawFrame(const float* skinTable, int matrixCount,
                         const OrbitCamera& cam, const PbrParams& pbr,
                         uint32_t clearColorArgb, int outW, int outH,
                         uint32_t* outPixels, int mode, RenderStats* stats) {
  if (!impl_) return false;
  return impl_->drawFrame(skinTable, matrixCount, cam, pbr, clearColorArgb,
                          outW, outH, outPixels, mode, stats);
}

void SceneGpu::invalidatePendingReadback() {
  if (impl_) impl_->invalidatePendingReadback();
}

void SceneGpu::destroy() {
  if (impl_) {
    impl_->destroyGl();
    delete impl_;
    impl_ = nullptr;
  }
}

} // namespace gpuscene
