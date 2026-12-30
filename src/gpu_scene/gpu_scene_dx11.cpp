// ============================================================================
// gpu_scene_dx11.cpp — 通用GPU场景渲染架构实现 (DX11版, 译自 gpu_scene.cpp)
//
// 纯GPU渲染管线 (禁止CPU软光栅) — 离屏出像素专用(缩略图/model.render RPC):
//   build:  顶点/蒙皮/材质/子网格 → StructuredBuffer; 贴图mip链 →
//           D3D11纹理(逐mip行翻转=GL同构: v=0=CPU底行; trilinear)
//   draw:   VS骨骼蒙皮+投影 → FS共享PBR核心(hlsl/common/pbr_core.hlsl)
//           → 离屏RT(RGBA8+D24) → staging回读(事件查询探询=PBO+fence等价)
//           → CPU直通缓冲(零像素级CPU处理)
//   #2343:  原主设备直渲显示路径(setMainDevice/renderMain/mainOut SRV
//           adopt直通)已删除 — 3D模型查看器显示已完全迁移粒子系统
//           静态mesh域架构(见fbx_player.cpp), 本模块仅服务离屏出像素。
//
// 线程模型:
//   SceneGpu全部GPU调用经servicePost/servicePostWait投递到本worker执行
//   (调用方: 缩略图后台线程 / model_rpc RPC线程 — 均只投递不直触GPU)。
//   D3D11 immediate context单线程不可并发, 主渲染g_dx11.context归主线程
//   粒子/主循环使用 → 本服务自建专用设备(先例: contour_fit_gpu.cpp
//   模块专用设备), 输出经CPU像素回读(缩略图/RPC)。
//
// 绘制语义与 CPU光栅/GL版逐项同构:
//   - 背面剔除: GL(y-up)CCW正面 ≡ DX(y-down)默认CW=front(坐标系翻转抵消),
//     CullBack; 双面材质CullNone; 双面着色NdotV翻转(FS)
//   - 不透明 pass0 深度写入; 透明批次视深远→近排序,
//     pass1(不透明texel写深, blend关) + pass2(软alpha预乘over, 深度只测不写)
//   - alpha<cutoff discard; trilinear mip; REPEAT/MIRROR寻址; 水下波纹UV扰动
//   - zNear/zFar/相机/光照方向重建 = renderScene 同公式
//   - GL NDC z∈[-1,1] → D3D [0,1]: CPU侧一次性 zFix 矩阵左乘VP
//     (z'=0.5z+0.5w, 单点处理, shader零改动); GL FBO(y-up)回读行翻转 ≡
//     DX(top-left)staging顶→底直读 — 最终CPU像素逐字节同构, 无V翻转
// ============================================================================
#include "gpu_scene.h"

#include "fbx_math.h"
#include "shader_manager.h"
#include "log.h"
#include "model_ibl.h"      // #2566 IBL环境bake
#include "weather_system.h" // #2566 天空状态(太阳方向/浑浊度)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <condition_variable>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // SetThreadPriority (worker优先级)
#include "dx11_context.h" // dx11CompileShader / dx11WaitD3dCreateDone / SAFE_RELEASE / g_dx11(主设备直渲)
#include <d3d11.h>
#include "math_const.h"   // refine4 P1-4: PI 常量单源

namespace gpuscene {

namespace {
// #2343: SEH包裹的D3D调用 — 本机headless+WARP下大Texture2D创建/UDS会遭遇
// 外来异常(NV驱动链上抛, C++ catch接不住首抛点); SEH在EH之前触发, 就地吞掉
// 可防异常穿帧扩大损失。__try块内禁C++对象(C2713), 故拆薄函数。
static HRESULT SafeCreateTex2D(ID3D11Device* d, const D3D11_TEXTURE2D_DESC* td,
                               ID3D11Texture2D** out) {
  __try { return d->CreateTexture2D(td, nullptr, out); }
  __except (EXCEPTION_EXECUTE_HANDLER) { return E_FAIL; }
}
static void SafeUpdateSub(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub,
                          const void* src, UINT pitch) {
  __try { c->UpdateSubresource(r, sub, nullptr, src, pitch, 0); }
  __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static HRESULT SafeCreateSRV(ID3D11Device* d, ID3D11Resource* r,
                             const D3D11_SHADER_RESOURCE_VIEW_DESC* sd,
                             ID3D11ShaderResourceView** out) {
  __try { return d->CreateShaderResourceView(r, sd, out); }
  __except (EXCEPTION_EXECUTE_HANDLER) { return E_FAIL; }
}

// #2343: 异常消息安全提取 — NV驱动(nvwgf2umx)内部C++异常逃逸到本worker时,
// 异常对象本身可能已悬空(vtable坏): what()虚调用即AV, catch块内二次异常
// →EH嵌套违规→terminate→fastfail 0xC0000409(实测gen-thumb崩溃链)。
// SEH __try/__except全程兜底: 虚调用+逐字节读串任何违例都吞掉返回false。
static bool exceptionWhatSeh(const void* eobj, char* out, size_t cap) {
  __try {
    const std::exception* e = (const std::exception*)eobj;
    const char* s = e->what();
    if (!s) return false;
    size_t n = 0;
    while (n + 1 < cap) {
      char c = s[n];  // 越界页由SEH兜底(悬空串无NUL)
      if (!c) { out[n] = 0; return true; }
      out[n++] = c;
    }
    out[cap - 1] = 0;
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}
} // namespace

// #2343诊断: FCC_GS_TRACE=1时逐关键D3D调用写fcc_gs_trace.log(轻量独立
// 文件IO, 定位驱动逃逸异常的首个触发调用; 平时零开销一次env查询)
static void gsTrace(const char* fmt, ...) {
  static const bool on = [] {
    char v[8] = {};
    GetEnvironmentVariableA("FCC_GS_TRACE", v, sizeof(v));
    return v[0] == '1';
  }();
  if (!on) return;
  static FILE* f = nullptr;
  if (!f) fopen_s(&f, "fcc_gs_trace.log", "a");
  if (!f) return;
  va_list ap;
  va_start(ap, fmt);
  vfprintf(f, fmt, ap);
  va_end(ap);
  fflush(f);
}

// ============================================================================
// D3D11 worker 服务 (懒启动单例; 模块专用设备)
// ============================================================================
namespace {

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
  std::atomic<bool> d3dReady{false};
  std::atomic<bool> started{false};
  // worker线程专用 (创建/使用/释放全在worker — 零跨线程竞争)
  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* ctx = nullptr;

  bool start() {
    bool expect = false;
    if (!started.compare_exchange_strong(expect, true))
      return d3dReady.load(); // 已启动: 直接报状态 (调用方轮询)
    workerThread = new std::thread([this] { workerMain(); });
    for (int i = 0; i < 500 && !d3dReady.load() && !stop.load(); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return d3dReady.load();
  }

  void workerMain() {
    // NORMAL — 本服务只承载 FBX 查看器/缩略图 GPU 任务(粒子系统不依赖
    // 本服务, 见 gpu_scene.h)。BELOW_NORMAL 时被全速主循环(空闲也可 1400fps,
    // 每轮 Present)抢占 → 拖拽交互 mode0 job(渲染+回读等待)单程膨胀。
    // NORMAL 与主线程同级按时间片轮转, 单 job 回到 ~10ms 级。
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    // 进程内D3D先于本设备创建(#9640同型: 消除驱动内互踢)。#2343: 仅在
    // 主设备创建真正进行中才等待 — 无头路径(--gen-thumb)从未发起创建,
    // 事件永不置位, 傻等10s会吃掉start()的5s就绪窗口(服务不可用假失败)。
    if (dx11DeviceCreatePending()) dx11WaitD3dCreateDone(10000);
    // ---- 模块专用设备 (输出=共享纹理直通(#2319)/CPU像素回读) ----
    // #2319: 优先用主渲染设备的adapter创建(同卡硬约束 — 跨卡
    // OpenSharedResource失败/性能灾难; video_gpu_dx11 ensureVideoDevice同构,
    // 主设备WARP时随之同WARP adapter)。取不到adapter时回退默认卡路径。
    IDXGIAdapter* sharedAd = nullptr;
    if (g_dx11.device) {
      IDXGIDevice* dxgiDev = nullptr;
      if (SUCCEEDED(g_dx11.device->QueryInterface(__uuidof(IDXGIDevice),
                                                  (void**)&dxgiDev)) &&
          dxgiDev) {
        dxgiDev->GetAdapter(&sharedAd);
        dxgiDev->Release();
      }
    }
    bool ok = false;
    const bool sameAdapter = sharedAd != nullptr; // 主设备adapter对齐成功
    do {
      D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0, got = D3D_FEATURE_LEVEL_11_0;
      HRESULT hr = E_FAIL;
      // #2343根修: 设备选择分流 — GUI(有主设备)=同adapter原语义(历史行为,
      // 已验证稳定); headless(--gen-thumb)=WARP软件驱动(NV驱动nvwgf2umx在
      // 本机headless硬件设备上对大Texture2D创建抛外来异常, 实测flags/数据
      // 路径/debug layer组合均排不掉; WARP实测干净)。WARP兜底也在链中;
      // flags统一对齐主设备(VIDEO_SUPPORT|BGRA_SUPPORT)。
      const UINT devFlags = 0x8 | 0x20;  // VIDEO_SUPPORT|BGRA_SUPPORT
      const bool headless = (sharedAd == nullptr);
      if (headless) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, devFlags,
                               &want, 1, D3D11_SDK_VERSION, &dev, &got, &ctx);
      } else {
        hr = D3D11CreateDevice(sharedAd, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                               devFlags, &want, 1, D3D11_SDK_VERSION, &dev,
                               &got, &ctx);
        if (FAILED(hr) || !dev) {  // 同卡失败 → WARP兜底
          dbgPrint("[gpu_scene] 主设备adapter创建失败0x%08lX, 转WARP\n",
                   (unsigned long)hr);
          dev = nullptr;
          ctx = nullptr;
          hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                 devFlags, &want, 1, D3D11_SDK_VERSION, &dev,
                                 &got, &ctx);
        }
      }
      if (FAILED(hr) || !dev) {  // WARP也不可用 → 默认硬件卡最终兜底
        dev = nullptr;
        ctx = nullptr;
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               devFlags, &want, 1, D3D11_SDK_VERSION, &dev,
                               &got, &ctx);
      }
      if (sharedAd) sharedAd->Release();
      if (FAILED(hr) || !dev || !ctx) {
        dev = nullptr;
        ctx = nullptr;
        break;
      }
      ok = true;
      dbgPrint("[gpu_scene] DX11 worker就绪: FL=0x%X%s\n", (unsigned)got,
               sameAdapter ? " (主设备同卡)" : "");
    } while (false);

    d3dReady.store(ok);
    if (!ok) {
      dbgPrint("[gpu_scene] D3D设备创建失败 — FBX GPU渲染不可用(无CPU回退)\n");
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

    // ---- 常驻作业循环 (进程退出走TerminateProcess, 与GL版同约定) ----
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
      for (auto& j : batch) {
        try {
          j.fn();
          if (j.done) j.done->set_value(true);
        } catch (const std::exception& e) {
          // #2343: 驱动逃逸异常对象可能已坏(what()虚调用即AV) — SEH提取,
          // 失败打固定文案, 绝不在catch内触发二次异常
          char w[96];
          const bool got = exceptionWhatSeh(&e, w, sizeof(w));
          dbgPrint("[gpu_scene] job异常: %s\n", got && w[0] ? w : "(对象不可读)");
          if (j.done) j.done->set_value(false);
        } catch (...) {
          dbgPrint("[gpu_scene] job未知异常\n");
          if (j.done) j.done->set_value(false);
        }
      }
    }
    if (ctx) { ctx->Release(); ctx = nullptr; }
    if (dev) { dev->Release(); dev = nullptr; }
  }
};

Service& svc() {
  static Service s;
  return s;
}

} // namespace

bool ensureService() {
  if (svc().d3dReady.load()) return true;
  return svc().start();
}

bool serviceReady() { return svc().d3dReady.load(); }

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
// 常量布局 — 与 hlsl/scene/vs_scene_mesh.hlsl 头注释/b0/b1 逐字段一致
// ============================================================================
// b0 帧常量 (每drawFrame一次)
struct SceneFrameCB {
  float vp[16];        // uVP (列主序; 已含GL→D3D z重映射)
  float camDir[3];     // uCamDir
  float pad0;
  float light[4];      // uLight [roll°,pitch°,lightStr,envAmbientCoef]
  float env[3];        // uEnv
  float pad1;
  float aniso[4];      // uAniso
  float norm[4];       // uNorm
  float pbr2[4];       // uPbr2
  float pbr3[4];       // uPbr3
  // ---- #2566: IBL/阴影 (fs/vs_scene_mesh.hlsl镜像; 176→256B) ----
  float lightVP[16];   // uLightVP0..3 光空间VP(行主序; pass3深度/FS投影共用)
  float ibl[4];        // uIbl [iblOn, iblStrength, shadowOn, shadowStrength]
};
static_assert(sizeof(SceneFrameCB) == 256, "b0布局须与HLSL一致(#2566扩展)");

// b1 子网格绘制常量 (每draw一次)
struct SceneDrawCB {
  int subVertOff;      // uSubVertOff
  int subMatIdx;       // uSubMatIdx
  int pass;            // uPass
  int matrixCount;     // uMatrixCount: 蒙皮矩阵表当前行数 — VS guard (#2517)
  float matBase[4];    // uMatBase
  float matRp[4];      // uMatRp [roughness, texFlag, -, -]
};
static_assert(sizeof(SceneDrawCB) == 48, "b1布局须与HLSL一致");

// ============================================================================
// SceneGpu::Impl — GPU资源 + 渲染 (全部方法仅worker线程调用)
// ============================================================================
struct SceneGpu::Impl {
  // ---- StructuredBuffer (t0..t4; 见vs/fs_scene_mesh.hlsl绑定表) ----
  ID3D11Buffer* vertBuf = nullptr;       // t0: 2×float4/顶点
  ID3D11ShaderResourceView* vertSrv = nullptr;
  ID3D11Buffer* skinBuf = nullptr;       // t1: 2×float4/顶点 [bidx][w]
  ID3D11ShaderResourceView* skinSrv = nullptr;
  ID3D11Texture2D* matTex = nullptr;     // t2: 骨纹理(4N×1单行线性, #2316+#2517)
  ID3D11ShaderResourceView* matSrv = nullptr;
  int matCapacity = 0;                   // 矩阵容量(不足重建; GL=orphan)
  ID3D11Buffer* subBuf = nullptr;        // t3: int4 (vertOffset,vertCount,matIdx,-)
  ID3D11ShaderResourceView* subSrv = nullptr;
  ID3D11Buffer* matParamBuf = nullptr;   // t4: 2×float4/材质
  ID3D11ShaderResourceView* matParamSrv = nullptr;
  // ---- 纹理 (t32; SRV持有纹理引用) ----
  std::vector<ID3D11ShaderResourceView*> texSrvs;
  std::vector<float> texMinLods;   // 图集等效分辨率minLOD(BLEND毛壳FS采样钳制)
  ID3D11ShaderResourceView* whiteSrv = nullptr; // 白色兜底(无贴图材质)
  // ---- 离屏RT (RT+D24 DS) ----
  ID3D11Texture2D* colorTex = nullptr;
  ID3D11RenderTargetView* rtv = nullptr;
  ID3D11Texture2D* depthTex = nullptr;
  ID3D11DepthStencilView* dsv = nullptr;
  int rtW = 0, rtH = 0;
  // ---- staging回读 (PBO等价物) ----
  ID3D11Texture2D* stageTex = nullptr;
  int stageW = 0, stageH = 0;
  ID3D11Query* evQuery = nullptr;   // 持久事件查询(End复用; GL fence等价)
  bool prevPending = false;         // 有挂起的异步回读
  uint32_t* prevOut = nullptr;
  int prevW = 0, prevH = 0;
  // #2343: 原主设备直渲输出(mainMode/mainOut/SSAA下采样)已删除 —
  // 3D模型查看器显示已迁移粒子系统静态mesh域架构, 本模块仅worker离屏。

  // ---- 程序 ----
  ID3D11VertexShader* vs = nullptr;
  ID3D11PixelShader* ps = nullptr;
  unsigned progGen = 0;             // shaderMgr version (热重载代数)
  // ---- 常量缓冲 ----
  ID3D11Buffer* cbFrame = nullptr;  // b0 (DYNAMIC)
  ID3D11Buffer* cbDraw = nullptr;   // b1 (DYNAMIC)
  ID3D11Buffer* cbInst = nullptr;   // b2 (#2772 粒子实例模式SceneInstanceCB)
  // ---- 管线状态对象 (懒建一次) ----
  ID3D11RasterizerState* rsCull = nullptr;   // 剔背面(GL CCW≡DX默认CW=front)
  ID3D11RasterizerState* rsNone = nullptr;   // 双面材质
  ID3D11DepthStencilState* dsWrite = nullptr; // 深度测试+写 (pass0/1)
  ID3D11DepthStencilState* dsTest = nullptr;  // 深度只测不写 (pass2)
  ID3D11BlendState* bsOff = nullptr;
  ID3D11BlendState* bsOver = nullptr;          // 预乘over (ONE,INV_SRC_ALPHA)
  ID3D11SamplerState* smpWW = nullptr; // (wrap,wrap)
  ID3D11SamplerState* smpWM = nullptr; // (wrap,mirror)
  ID3D11SamplerState* smpMW = nullptr; // (mirror,wrap)
  ID3D11SamplerState* smpMM = nullptr; // (mirror,mirror)
  ID3D11SamplerState* smpPoint = nullptr; // s1: #2566 阴影图PCF点采样
  // ---- #2566 模型IBL+方向光阴影 ----
  ID3D11Texture2D* shadowTex = nullptr; // 1024² R32_TYPELESS(D32)深度图
  ID3D11DepthStencilView* shadowDsv = nullptr;
  ID3D11ShaderResourceView* shadowSrv = nullptr; // R32_FLOAT读
  ID3D11RasterizerState* rsShadowCull = nullptr; // 剔正面(减少receiver acne)
  modelibl::Env envOwn;   // worker设备实例(mainDev时共用modelibl::main())
  long long frameCounter = 0; // bake同帧去重用
  // ---- 场景 (CPU镜像, 与GL版同构) ----
  struct CpuMaterial {
    float baseColor[4];
    float roughness;
    int texture;
    bool doubleSided;
    int alphaMode;          // glTF声明: 0=无 1=BLEND 2=MASK (uMatRp.z)
    float alphaMaskCutoff;  // MASK声明cutoff (uMatRp.w)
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

  ~Impl() { destroyDx(); }

  // (#2517) 后台编译自愈: 主线程运行期 cache-miss 被 #2228 拒绝时 kick
  // 后台线程 D3DCompile+落盘缓存, 下次 buildProgram 缓存命中(纯文件读,
  // 不受 #2228 拒) → 主线程 Create*Shader 正常 — sky/sway/particle 同构。
  // (win10 WARP 实测: shader 源更新后主线程 warpSubmit 每帧被拒 ok=0
  //  死循环, 模型永不渲染)
  static std::atomic<bool>& bgInflight() {
    static std::atomic<bool> s{false};
    return s;
  }
  static int& bgTriedGen() {
    static int g = -1;
    return g;
  }
  static void kickSceneBgCompile() {
    unsigned v = shaderMgr::version();
    if (bgTriedGen() == (int)v) return;   // 本代已 kick
    bool idle = false;
    if (!bgInflight().compare_exchange_strong(idle, true)) return;
    bgTriedGen() = (int)v;
    std::thread([] {
      dx11ApplyBgCompilePriority();   // bg 编译线程降优先级(#11678后续令)
      const char* items[][3] = {
          {"hlsl/scene/vs_scene_mesh.hlsl", "VSMain", "vs_5_0"},
          {"hlsl/scene/fs_scene_mesh.hlsl", "PSMain", "ps_5_0"}};
      for (const auto& it : items) {
        std::string src;
        if (!shaderMgr::getSourceCopy(it[0], "scene", src)) continue;
        ID3DBlob* b = nullptr;
        if (dx11CompileShader(src.c_str(), it[1], it[2], &b))
          SAFE_RELEASE(b);   // 编好即落盘, 主线程下帧缓存命中
      }
      bgInflight().store(false);
    }).detach();
  }

  // ---- 设备源 (worker模式 — 模块专用设备; mainDev=主设备同步渲染) ----
  // (#2517) WARP: 双device互锁实测 → 主设备模式由主线程独占使用立即context
  bool mainDev = false;
  ID3D11Device* dev() { return mainDev ? g_dx11.device : svc().dev; }
  ID3D11DeviceContext* ctx() {
    return mainDev ? g_dx11.context : svc().ctx;
  }

  // ---- #3108 设备层失败退避 ----
  // SEH 吞掉的驱动异常(#2343 NV链 AV, 实测 VEH 31.17万条风暴)后, 上游
  // 0.5s 重试环(particle_scene_models import重放)每轮全量重建贴图对象
  // = 逐帧重试风暴(每帧一次驱动AV+一次VEH磁盘IO)。任一 D3D 创建/上传
  // 失败进入 5s 退避: 期间上传/构建快速失败不碰 D3D → 风暴源静默; 5s 后
  // 放行一次自愈重试(#2517 后台编译自愈同窗哲学)。worker/mainDev 两模式
  // 各自 Impl 实例独立退避。
  std::chrono::steady_clock::time_point d3dBackoffUntil{};
  bool d3dInBackoff() const {
    return std::chrono::steady_clock::now() < d3dBackoffUntil;
  }
  void d3dEnterBackoff() {
    d3dBackoffUntil = std::chrono::steady_clock::now() +
                      std::chrono::seconds(5);
  }

  // ---------------------------------------------------------------- 程序
  bool buildProgram() {
    ID3D11Device* dev = this->dev();
    if (!dev) return false;
    unsigned gen = shaderMgr::version();
    if (vs && ps && gen == progGen) return true;
    const char* vsSrc =
        shaderMgr::getSource("hlsl/scene/vs_scene_mesh.hlsl", "scene");
    const char* fsSrc =
        shaderMgr::getSource("hlsl/scene/fs_scene_mesh.hlsl", "scene");
    if (!vsSrc || !fsSrc) {
      dbgPrint("[gpu_scene] scene shader源缺失\n");
      return vs != nullptr; // 失败保留旧程序
    }
    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* fsBlob = nullptr;
    if (!dx11CompileShader(vsSrc, "VSMain", "vs_5_0", &vsBlob) ||
        !dx11CompileShader(fsSrc, "PSMain", "ps_5_0", &fsBlob)) {
      dbgPrint("[gpu_scene] scene shader编译失败: %s\n", dx11LastShaderError());
      SAFE_RELEASE(vsBlob);
      SAFE_RELEASE(fsBlob);
      kickSceneBgCompile();   // (#2517) 后台编译落盘, 下帧缓存命中自愈
      return vs != nullptr;
    }
    ID3D11VertexShader* nvs = nullptr;
    ID3D11PixelShader* nps = nullptr;
    dev->CreateVertexShader(vsBlob->GetBufferPointer(),
                            vsBlob->GetBufferSize(), nullptr, &nvs);
    dev->CreatePixelShader(fsBlob->GetBufferPointer(),
                           fsBlob->GetBufferSize(), nullptr, &nps);
    SAFE_RELEASE(vsBlob);
    SAFE_RELEASE(fsBlob);
    if (!nvs || !nps) {
      dbgPrint("[gpu_scene] scene shader创建失败\n");
      SAFE_RELEASE(nvs);
      SAFE_RELEASE(nps);
      return vs != nullptr;
    }
    SAFE_RELEASE(vs);
    SAFE_RELEASE(ps);
    vs = nvs;
    ps = nps;
    progGen = gen;
    return true;
  }

  // ---------------------------------------------------------------- 释放
  void destroyDx() {
    SAFE_RELEASE(vertBuf); SAFE_RELEASE(vertSrv);
    SAFE_RELEASE(skinBuf); SAFE_RELEASE(skinSrv);
    SAFE_RELEASE(matTex); SAFE_RELEASE(matSrv);
    matCapacity = 0;
    SAFE_RELEASE(subBuf); SAFE_RELEASE(subSrv);
    SAFE_RELEASE(matParamBuf); SAFE_RELEASE(matParamSrv);
    for (auto& s : texSrvs) SAFE_RELEASE(s);
    texSrvs.clear();
    SAFE_RELEASE(whiteSrv);
    SAFE_RELEASE(rtv); SAFE_RELEASE(colorTex);
    SAFE_RELEASE(dsv); SAFE_RELEASE(depthTex);
    rtW = rtH = 0;
    SAFE_RELEASE(stageTex);
    stageW = stageH = 0;
    SAFE_RELEASE(evQuery);
    prevPending = false;
    prevOut = nullptr;
    SAFE_RELEASE(vs);
    SAFE_RELEASE(ps);
    progGen = 0;
    SAFE_RELEASE(cbFrame);
    SAFE_RELEASE(cbDraw);
    SAFE_RELEASE(cbInst);
    SAFE_RELEASE(rsCull); SAFE_RELEASE(rsNone);
    SAFE_RELEASE(dsWrite); SAFE_RELEASE(dsTest);
    SAFE_RELEASE(bsOff); SAFE_RELEASE(bsOver);
    SAFE_RELEASE(smpWW); SAFE_RELEASE(smpWM);
    SAFE_RELEASE(smpMW); SAFE_RELEASE(smpMM);
    SAFE_RELEASE(smpPoint);
    SAFE_RELEASE(shadowTex); SAFE_RELEASE(shadowDsv);
    SAFE_RELEASE(shadowSrv);
    SAFE_RELEASE(rsShadowCull);
  }

  // ---- StructuredBuffer SRV 工具 (本实例设备) ----
  // float4/int4缓冲: Format=UNKNOWN + 资源自带StructureByteStride
  // #3108: dev()前置守卫(失败/退避期dev()为null或调用方未判) +
  // 创建失败进退避(上游0.5s重试环防逐帧重试)
  ID3D11ShaderResourceView* makeStructSrv(ID3D11Buffer* buf,
                                          UINT structCount) {
    if (!buf) return nullptr;
    ID3D11Device* dev = this->dev();
    if (!dev) return nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0;
    sd.Buffer.NumElements = structCount;
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(dev->CreateShaderResourceView(buf, &sd, &srv)) || !srv) {
      d3dEnterBackoff();
      return nullptr;
    }
    return srv;
  }

  ID3D11Buffer* makeStructBuffer(UINT byteWidth, UINT stride,
                                 const void* data) {
    ID3D11Device* dev = this->dev();
    if (!dev) return nullptr;
    D3D11_BUFFER_DESC bd{};
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.ByteWidth = byteWidth;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = stride;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = data;
    // #2343: NV驱动异常逃逸隔离实验 — 数据经UDS上传(空创建+UpdateSubresource),
    // 不走CreateBuffer的pSysMem初始化路径(与uploadTexture同法)
    ID3D11Buffer* buf = nullptr;
    if (FAILED(dev->CreateBuffer(&bd, data ? nullptr : &init, &buf)) || !buf) {
      gsTrace("  makeStructBuffer CreateBuffer FAIL\n");
      d3dEnterBackoff();
      return nullptr;
    }
    if (data) {
      ID3D11DeviceContext* c = this->ctx();
      if (!c) {   // #3108 前置守卫: null调用被SEH吞=假崩溃VEH日志
        buf->Release();
        d3dEnterBackoff();
        return nullptr;
      }
      c->UpdateSubresource(buf, 0, nullptr, data, byteWidth, 0);
      gsTrace("    StructBuffer UDS ok\n");
    }
    return buf;
  }

  // ---------------------------------------------------------------- 纹理上传
  // 行翻转(CPU顶行在前 → DX v=0=底行): 与GL版逐mip翻转同构 — 保证同一vUV
  // 采样内容与GL一致 (GL纹理v=0=底行, DX v=0=mip行0; 直传会垂直镜像)。
  // mip链trilinear
  ID3D11ShaderResourceView* uploadTexture(const BuildTexture& bt) {
    try {  // #2343: 首抛点就手catch(直穿EH的fastfail在此层之下)
    // #3108: 退避期快速失败(不碰D3D防逐帧重试风暴) + dev/ctx前置守卫
    // (null传入Safe*被SEH吞=假崩溃VEH日志; 守卫后归为普通失败进退避)
    if (d3dInBackoff()) return nullptr;
    if (!bt.rgba || bt.w <= 0 || bt.h <= 0 || bt.mipCount <= 0) return nullptr;
    if (!dev() || !ctx()) return nullptr;
    // D3D11 MipLevels上限钳制 (GL可传多个1x1尾mip, DX拒绝越界)
    int maxMips = 1;
    for (int mw = bt.w, mh = bt.h; mw > 1 || mh > 1; ++maxMips) {
      mw >>= 1; if (mw < 1) mw = 1;
      mh >>= 1; if (mh < 1) mh = 1;
    }
    const int mipCount = std::min(bt.mipCount, maxMips);
    // 各mip行翻转至连续scratch (mipOffsets为空=mip0单层, 偏移取0)
    std::vector<uint32_t> flipped;
    std::vector<D3D11_SUBRESOURCE_DATA> init(mipCount);
    gsTrace("  upTex src ptr=%p mipCount=%d(clamped %d) offsets:", (void*)bt.rgba,
            bt.mipCount, mipCount);
    for (int m = 0; m < bt.mipCount && m < 16; ++m)
      gsTrace(" [%d]=%d", m, bt.mipOffsets ? bt.mipOffsets[m] : -1);
    gsTrace("\n");
    for (int m = 0; m < mipCount; ++m) {
      int mw = bt.w >> m; if (mw < 1) mw = 1;
      int mh = bt.h >> m; if (mh < 1) mh = 1;
      const uint32_t* src =
          bt.rgba + (bt.mipOffsets ? bt.mipOffsets[m] : 0);
      const size_t base = flipped.size();
      flipped.resize(base + (size_t)mw * mh);
      uint32_t* dst = flipped.data() + base;
      for (int y = 0; y < mh; ++y)
        memcpy(&dst[(size_t)y * mw], &src[(size_t)(mh - 1 - y) * mw],
               (size_t)mw * 4);
      init[m].pSysMem = dst;
      init[m].SysMemPitch = (UINT)mw * 4;
      init[m].SysMemSlicePitch = 0;
      gsTrace("  mip%d %dx%d src=%p dst=%p ok\n", m, mw, mh, (void*)src, (void*)dst);
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)bt.w;
    td.Height = (UINT)bt.h;
    td.MipLevels = (UINT)mipCount;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D* tex = nullptr;
    // #2343根修: SEH包裹创建+UDS逐mip上传(见Safe*函数注释) — 本机WARP无
    // layer下大纹理创建/UDS会遭遇外来异常, 就地吞掉=本贴图降级白底, job不碎
    if (FAILED(SafeCreateTex2D(dev(), &td, &tex)) || !tex) {
      gsTrace("  upTex %dx%d CreateTexture2D FAIL(SEH)\n", bt.w, bt.h);
      d3dEnterBackoff();   // #3108: 失败退避, 防0.5s重试环逐帧重抛
      return nullptr;
    }
    {
      ID3D11DeviceContext* dctx = ctx();
      for (int m = 0; m < mipCount; ++m) {
        SafeUpdateSub(dctx, tex, (UINT)m, init[m].pSysMem, init[m].SysMemPitch);
        gsTrace("    UDS mip%d\n", m);
      }
      gsTrace("  upTex %dx%d mips=%d create+UDS ok\n", bt.w, bt.h, mipCount);
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0;
    sd.Texture2D.MipLevels = (UINT)mipCount;
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(SafeCreateSRV(dev(), tex, &sd, &srv)) || !srv) {
      gsTrace("  upTex CreateSRV FAIL(SEH)\n");
      d3dEnterBackoff();   // #3108: 失败退避
      tex->Release();
      return nullptr;
    }
    tex->Release(); // SRV持有引用
    return srv;
    } catch (...) {  // #2343: 首抛点就手接(见入口try注释), 防异常上抛穿驱动帧
      gsTrace("  uploadTexture CATCH(...) fired\n");
      d3dEnterBackoff();   // #3108: 异常路径同样进退避
      return nullptr;
    }
  }

  // ---------------------------------------------------------------- 状态对象
  bool ensureStates() {
    if (rsCull) return true; // 一次性
    ID3D11Device* dev = this->dev();
    if (!dev) return false;
    // 光栅: GL(y-up)的CCW正面在DX(y-down)光栅系中为CW — 坐标系翻转恰好
    // 抵消, 默认FrontCounterClockwise=FALSE(CW=front)与GL cullBack同构;
    // 双面材质运行时切 CullNone
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_BACK;
    rd.FrontCounterClockwise = FALSE;
    rd.DepthClipEnable = TRUE;
    dev->CreateRasterizerState(&rd, &rsCull);
    rd.CullMode = D3D11_CULL_NONE;
    dev->CreateRasterizerState(&rd, &rsNone);
    // 深度: glDepthFunc(LESS); pass2 深度只测不写 (glDepthMask(0))
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = TRUE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dd.DepthFunc = D3D11_COMPARISON_LESS;
    dev->CreateDepthStencilState(&dd, &dsWrite);
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dev->CreateDepthStencilState(&dd, &dsTest);
    // 混合: glBlendFunc(ONE, ONE_MINUS_SRC_ALPHA) 预乘over (alpha通道同)
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    dev->CreateBlendState(&bd, &bsOff);
    D3D11_BLEND_DESC bo{};
    bo.RenderTarget[0].BlendEnable = TRUE;
    bo.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bo.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bo.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bo.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bo.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bo.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bo.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    dev->CreateBlendState(&bo, &bsOver);
    // 采样器: uvWrapU/V四组合 (GL per-draw glTexParameteri → DX静态对象
    // 四选一绑定s0); 全trilinear (1-mip纹理LOD clamp到mip0, GL同观感)
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MinLOD = 0;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
    dev->CreateSamplerState(&sd, &smpWW);
    sd.AddressV = D3D11_TEXTURE_ADDRESS_MIRROR;
    dev->CreateSamplerState(&sd, &smpWM);
    sd.AddressU = D3D11_TEXTURE_ADDRESS_MIRROR;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_MIRROR;
    dev->CreateSamplerState(&sd, &smpMW);
    sd.AddressV = D3D11_TEXTURE_ADDRESS_MIRROR;
    dev->CreateSamplerState(&sd, &smpMM);
    // s1: 阴影图PCF点采样 (深度值禁双线性)
    D3D11_SAMPLER_DESC sp = sd;
    sp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sp.AddressU = sp.AddressV = sp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    dev->CreateSamplerState(&sp, &smpPoint);
    // #2566 阴影深度图: 1024² R32_TYPELESS(D32) + 正面剔除光栅态
    D3D11_TEXTURE2D_DESC st{};
    st.Width = st.Height = 1024;
    st.MipLevels = 1;
    st.ArraySize = 1;
    st.Format = DXGI_FORMAT_R32_TYPELESS;
    st.SampleDesc.Count = 1;
    st.Usage = D3D11_USAGE_DEFAULT;
    st.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(dev->CreateTexture2D(&st, nullptr, &shadowTex)) && shadowTex) {
      D3D11_DEPTH_STENCIL_VIEW_DESC ddsv{};
      ddsv.Format = DXGI_FORMAT_D32_FLOAT;
      ddsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
      dev->CreateDepthStencilView(shadowTex, &ddsv, &shadowDsv);
      D3D11_SHADER_RESOURCE_VIEW_DESC dsv2{};
      dsv2.Format = DXGI_FORMAT_R32_FLOAT;
      dsv2.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      dsv2.Texture2D.MostDetailedMip = 0;
      dsv2.Texture2D.MipLevels = 1;
      dev->CreateShaderResourceView(shadowTex, &dsv2, &shadowSrv);
    }
    D3D11_RASTERIZER_DESC rsd = rd;   // 上方opq光栅描述(Solid/DepthClip)
    rsd.CullMode = D3D11_CULL_FRONT;  // 深度pass画背面(收端自阴影减阴影 acne)
    dev->CreateRasterizerState(&rsd, &rsShadowCull);
    // 常量缓冲 (DYNAMIC+WRITE_DISCARD逐帧/逐draw写)
    D3D11_BUFFER_DESC cd{};
    cd.Usage = D3D11_USAGE_DYNAMIC;
    cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    cd.ByteWidth = sizeof(SceneFrameCB);
    dev->CreateBuffer(&cd, nullptr, &cbFrame);
    cd.ByteWidth = sizeof(SceneDrawCB);
    dev->CreateBuffer(&cd, nullptr, &cbDraw);
    // 事件查询 (GL fence等价; 持久复用)
    D3D11_QUERY_DESC qd{};
    qd.Query = D3D11_QUERY_EVENT;
    dev->CreateQuery(&qd, &evQuery);
    return rsCull && rsNone && dsWrite && dsTest && bsOff && bsOver && smpWW &&
           smpWM && smpMW && smpMM && smpPoint && cbFrame && cbDraw && evQuery;
  }

  // ---------------------------------------------------------------- 离屏RT
  bool ensureRt(int w, int h) {
    if (rtv && rtW == w && rtH == h) return true;
    if (d3dInBackoff()) return false;   // #3108: 退避期不重创建(逐帧重试防)
    SAFE_RELEASE(rtv); SAFE_RELEASE(colorTex);
    SAFE_RELEASE(dsv); SAFE_RELEASE(depthTex);
    ID3D11Device* dev = this->dev();
    if (!dev) return false;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    // #3108: CreateTexture2D走Safe*(同#2343大纹理路径 — 无SEH直调遇驱动
    // RaiseException外抛无人接=进程崩, 12/04安装实例三连崩此型)
    if (FAILED(SafeCreateTex2D(dev, &td, &colorTex)) || !colorTex)
      colorTex = nullptr;
    if (colorTex) {
      dev->CreateRenderTargetView(colorTex, nullptr, &rtv);
    }
    D3D11_TEXTURE2D_DESC dd = td;
    dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(SafeCreateTex2D(dev, &dd, &depthTex)) || !depthTex)
      depthTex = nullptr;
    if (depthTex) dev->CreateDepthStencilView(depthTex, nullptr, &dsv);
    if (!rtv || !dsv) {
      dbgPrint("[gpu_scene] 离屏RT创建失败 (%dx%d)\n", w, h);
      d3dEnterBackoff();   // #3108: 失败退避
      return false;
    }
    rtW = w;
    rtH = h;
    return true;
  }

  // ---------------------------------------------------------------- staging
  bool ensureStage(int w, int h) {
    if (stageTex && stageW == w && stageH == h) return true;
    if (d3dInBackoff()) return false;   // #3108: 退避期不重创建
    SAFE_RELEASE(stageTex);
    ID3D11Device* dev = this->dev();
    if (!dev) return false;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(SafeCreateTex2D(dev, &td, &stageTex)) || !stageTex) {
      dbgPrint("[gpu_scene] staging纹理创建失败 (%dx%d)\n", w, h);
      d3dEnterBackoff();   // #3108: 失败退避
      return false;
    }
    stageW = w;
    stageH = h;
    return true;
  }

  // ---------------------------------------------------------------- 回读收集
  // DX staging行序=顶行在前, 直拷(注意RowPitch硬件对齐); GL版底→顶行翻转
  // +拷贝后与CPU消费管线(顶→底)逐字节同构
  static void copyRows(uint32_t* dst, const void* src, int srcPitchBytes,
                       int w, int h) {
    const uint8_t* s = (const uint8_t*)src;
    for (int y = 0; y < h; ++y)
      memcpy(dst + (size_t)y * w, s + (size_t)y * srcPitchBytes,
             (size_t)w * 4);
  }

  // #2055: 丢弃挂起的异步回读 (prevOut指向的buffer即将失效/尺寸将变 —
  // 防悬空写入与尺寸不匹配越界)。仅worker线程调用。
  void invalidatePendingReadback() {
    prevPending = false;
    prevOut = nullptr;
  }

  // 返回是否收集到了新帧 (事件查询已signal → staging→outPixels)
  bool collectPrevFrame() {
    if (!prevPending || !evQuery) return false;
    // 非阻塞探询 (GL ClientWaitSync(0,0)等价; S_FALSE=GPU未完成)
    BOOL done = FALSE;
    if (ctx()->GetData(evQuery, &done, sizeof(done), 0) != S_OK)
      return false;
    prevPending = false;
    if (!prevOut || !stageTex) {
      prevOut = nullptr;
      return false;
    }
    D3D11_MAPPED_SUBRESOURCE map{};
    if (SUCCEEDED(ctx()->Map(stageTex, 0, D3D11_MAP_READ, 0, &map))) {
      copyRows(prevOut, map.pData, (int)map.RowPitch, prevW, prevH);
      ctx()->Unmap(stageTex, 0);
      prevOut = nullptr;
      return true;
    }
    prevOut = nullptr;
    return false;
  }

  // ---------------------------------------------------------------- 蒙皮表上传
  // GL orphan+subData逐帧 → DX容量复用+UpdateSubresource (纹理容量不变则SRV复用)
  // **#2316骨纹理+#2517布局对齐**: Texture2D(4N×1 RGBA32F)单行线性 — 矩阵m
  // 第c列=像素(m*4+c,0), 与粒子链loadBone同构(动态索引=同行连续寻址, 全厂商
  // 长期验证); 旧4×N布局(动态索引=跨行y寻址)实测anim蒙皮NVIDIA崩坏/WARP扭曲。
  // CPU table字节序零重排直传; 越界由VS端uMatrixCount guard防护(SRV=全纹理视图)。
  void uploadMatrices(const float* table, int count) {
    // #3108: dev/ctx前置守卫 + 退避期快速失败 — 逐帧蒙皮上传撞设备
    // 异常(容量重建CreateTexture2D)每帧重试=VEH风暴源之一
    ID3D11Device* dev = this->dev();
    ID3D11DeviceContext* c = this->ctx();
    if (!dev || !c || d3dInBackoff()) return;
    if (!matTex || matCapacity < count) {
      SAFE_RELEASE(matSrv);
      SAFE_RELEASE(matTex);
      int cap = std::max(count, std::max(matCapacity * 2, 1));
      D3D11_TEXTURE2D_DESC td{};
      td.Width = (UINT)cap * 4;  // 单行: 矩阵m列c → 像素(m*4+c, 0)
      td.Height = 1;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      // #3108: 走Safe*(驱动RaiseException外抛防进程崩) + 失败退避
      if (FAILED(SafeCreateTex2D(dev, &td, &matTex)) || !matTex) {
        matTex = nullptr;
        matCapacity = 0;
        d3dEnterBackoff();
        return;
      }
      matCapacity = cap;
      D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
      sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
      sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      sd.Texture2D.MostDetailedMip = 0;
      sd.Texture2D.MipLevels = 1;
      if (FAILED(SafeCreateSRV(dev, matTex, &sd, &matSrv)) || !matSrv)
        d3dEnterBackoff();
    }
    if (!matTex) return;
    D3D11_BOX box{0, 0, 0, (UINT)count * 4, 1, 1};
    c->UpdateSubresource(matTex, 0, &box, table, (UINT)count * 4 * 16, 0);
  }

  // ---------------------------------------------------------------- 构建
  bool build(const BuildDesc& d) {
    if (d3dInBackoff()) return false;   // #3108: 退避期快速失败(上游0.5s重试环)
    gsTrace("build start verts=%d submesh=%zu tex=%zu\n", d.vertexCount,
            d.submeshes.size(), d.textures.size());
    destroyDx();
    ID3D11Device* dev = this->dev();
    if (!dev) return false;
    if (!d.verts8 || d.vertexCount <= 0 || d.submeshes.empty()) return false;
    // 顶点缓冲 (统一8float布局 — 与粒子mesh同构; 2×float4/顶点)
    vertBuf = makeStructBuffer(
        (UINT)((size_t)d.vertexCount * 8 * sizeof(float)), 16, d.verts8);
    vertSrv = makeStructSrv(vertBuf, (UINT)d.vertexCount * 2);
    // 蒙皮缓冲 (8float: bidx0..3, w0..3; 缺省=slot0 权重(1,0,0,0))
    std::vector<float> defaultSkin;
    const float* skin = d.skin8;
    if (!skin) {
      defaultSkin.assign((size_t)d.vertexCount * 8, 0.0f);
      for (int i = 0; i < d.vertexCount; ++i)
        defaultSkin[(size_t)i * 8 + 4] = 1.0f; // w0=1 → slot0(bidx全0)
      skin = defaultSkin.data();
    }
    skinBuf = makeStructBuffer(
        (UINT)((size_t)d.vertexCount * 8 * sizeof(float)), 16, skin);
    skinSrv = makeStructSrv(skinBuf, (UINT)d.vertexCount * 2);
    // 材质参数: [baseColor(4), roughness, texIdx, 0, 0] — 空表也建1×float4
    // (FS GetDimensions无条件执行, SRV须恒绑定; 越界由 mi/count 守卫)
    {
      std::vector<float> mats(std::max<size_t>(d.materials.size() * 2, 1) * 4,
                              0.0f);
      for (size_t i = 0; i < d.materials.size(); ++i) {
        const BuildMaterial& m = d.materials[i];
        memcpy(&mats[i * 8], m.baseColor, 4 * sizeof(float));
        mats[i * 8 + 4] = m.roughness;
        mats[i * 8 + 5] = (float)m.texture;
      }
      matParamBuf = makeStructBuffer(
          (UINT)mats.size() * sizeof(float), 16, mats.data());
      matParamSrv = makeStructSrv(matParamBuf, (UINT)(mats.size() / 4));
    }
    // 子网格: int4(vertOffset, vertCount, matIdx, -1)
    {
      std::vector<int> subs(d.submeshes.size() * 4);
      for (size_t i = 0; i < d.submeshes.size(); ++i) {
        const BuildSubMesh& s = d.submeshes[i];
        subs[i * 4] = s.vertexOffset;
        subs[i * 4 + 1] = s.vertexCount;
        subs[i * 4 + 2] = s.material;
        subs[i * 4 + 3] = -1;
      }
      subBuf = makeStructBuffer((UINT)subs.size() * sizeof(int), 16,
                                subs.data());
      subSrv = makeStructSrv(subBuf, (UINT)d.submeshes.size());
    }
    // 蒙皮矩阵表兜底: 静态场景(skinTable=空)时 VS 仍读 mats[] →
    // 预置1个单位阵(槽0=像素0..3)避免未绑定SRV未定义读; 逐帧上传走容量复用
    // (4×1布局与新单行线性布局等价: 矩阵0列c=像素(0*4+c,0))
    {
      float ident[16];
      fbxm::Mat4 I = fbxm::mat4Identity();
      memcpy(ident, I.m, sizeof(ident));
      D3D11_TEXTURE2D_DESC td{};
      td.Width = 4;
      td.Height = 1;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      D3D11_SUBRESOURCE_DATA init{};
      init.pSysMem = ident;
      init.SysMemPitch = 4 * 16;
      if (FAILED(dev->CreateTexture2D(&td, &init, &matTex))) matTex = nullptr;
      matCapacity = matTex ? 1 : 0;
      if (matTex) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0;
        sd.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(matTex, &sd, &matSrv);
      }
    }
    if (!vertBuf || !vertSrv || !skinBuf || !skinSrv || !subBuf || !subSrv ||
        !matTex || !matSrv || !matParamBuf || !matParamSrv) {
      dbgPrint("[gpu_scene] 场景缓冲创建失败\n");
      destroyDx();
      return false;
    }
    // 贴图
    texSrvs.reserve(d.textures.size());
    texMinLods.assign(d.textures.size(), 0.0f);
    for (size_t ti = 0; ti < d.textures.size(); ++ti) {
      gsTrace("upTex loop begin\n");
      texSrvs.push_back(uploadTexture(d.textures[ti]));
      // BLEND毛壳材质FS用: 图集等效分辨率minLOD=log2(maxDim/256)
      // (≤256图集尺寸贴图=0钳制无效)
      const int mx = std::max(d.textures[ti].w, d.textures[ti].h);
      texMinLods[ti] = mx > 256
          ? std::log2f((float)mx / 256.0f)
          : 0.0f;
      gsTrace("upTex loop end\n");
    }
    // 白色兜底纹理 (无贴图材质)
    {
      D3D11_TEXTURE2D_DESC td{};
      td.Width = td.Height = 1;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      uint32_t white = 0xFFFFFFFFu;
      D3D11_SUBRESOURCE_DATA init{&white, 4, 0};
      ID3D11Texture2D* tex = nullptr;
      if (SUCCEEDED(dev->CreateTexture2D(&td, &init, &tex)) && tex) {
        dev->CreateShaderResourceView(tex, nullptr, &whiteSrv);
        tex->Release();
      }
    }
    // 绘制顺序 + 包围 (与GL同构)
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
    gsTrace("build done (program ok)\n");
    dbgPrint("[gpu_scene] build: %d顶点 %zu子网格(%d不透明) %zu贴图\n",
             d.vertexCount, d.submeshes.size(), opaqueCount,
             d.textures.size());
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

  // cbuffer写入 (DYNAMIC+WRITE_DISCARD)
  bool writeCb(ID3D11Buffer* cb, const void* data, size_t size) {
    ID3D11DeviceContext* c = this->ctx();
    if (!cb || !c) return false;   // #3108: ctx前置守卫(mainDev设备丢失)
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(c->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
      return false;
    memcpy(m.pData, data, size);
    c->Unmap(cb, 0);
    return true;
  }

  // ------------------------------------------------------------- 渲染核心
  // 相机→蒙皮上传→b0/b1→pass0/1/2 → 离屏RT(成员rtv/dsv)。前置条件:
  // buildProgram + ensureRt(w,h) + ensureStates 已满足; 尾部解绑RT (供
  // CopyResource/staging回读安全使用)。false=蒙皮上传/常量写失败(RT内容
  // 未定义, 调用方不得回读/发布)。
  bool renderCore(const float* skinTable, int matrixCount,
                  const OrbitCamera& cam, const PbrParams& p,
                  uint32_t clearColorArgb, int w, int h) {
    ID3D11DeviceContext* ctx = this->ctx();
    ID3D11RenderTargetView* rtv = this->rtv;
    ID3D11DepthStencilView* dsv = this->dsv;

    // ---- 相机 (与 fbxr::renderScene 同公式) ----
    float aspect = (float)w / (float)h;
    float zNear = fbxm::clampf(cam.dist * 0.008f, 0.005f, 1e9f);
    float zFar = cam.dist + boundsRadius * 3.0f + 10.0f;
    fbxm::Vec3 eye = eyePos(cam);
    fbxm::Mat4 view = fbxm::mat4LookAt(
        eye, {cam.target[0], cam.target[1], cam.target[2]}, {0, 1, 0});
    fbxm::Mat4 proj = fbxm::mat4Perspective(cam.fovY, aspect, zNear, zFar);
    fbxm::Mat4 vp = fbxm::mat4Mul(proj, view);
    // GL NDC z∈[-1,1] → D3D z∈[0,1]: z'=0.5z+0.5w (单点重映射, 不改shader)
    fbxm::Mat4 zFix = fbxm::mat4Identity();
    zFix.m[10] = 0.5f;
    zFix.m[14] = 0.5f;
    fbxm::Mat4 vpDx = fbxm::mat4Mul(zFix, vp);
    fbxm::Vec3 camDir =
        fbxm::normalize(fbxm::Vec3{cam.target[0], cam.target[1],
                                   cam.target[2]} - eye);

    // ---- 蒙皮矩阵表上传 (逐帧小数据) ----
    if (skinTable && matrixCount > 0) uploadMatrices(skinTable, matrixCount);
    if (!matSrv) return false; // 上传失败兜底

    // ---- b0 帧常量 ----
    SceneFrameCB cb0{};
    memcpy(cb0.vp, vpDx.m, sizeof(cb0.vp));
    cb0.camDir[0] = camDir.x; cb0.camDir[1] = camDir.y; cb0.camDir[2] = camDir.z;
    cb0.light[0] = p.lightRoll;
    cb0.light[1] = p.lightPitch;
    cb0.light[2] = fbxm::clampf(p.lightStr, 0.0f, 2.0f);
    cb0.light[3] = p.envAmbientCoef;
    memcpy(cb0.env, p.envAmbient, sizeof(cb0.env));
    cb0.aniso[0] = p.anisoColor[0]; cb0.aniso[1] = p.anisoColor[1];
    cb0.aniso[2] = p.anisoColor[2]; cb0.aniso[3] = p.anisoStrength;
    cb0.norm[0] = p.useNormalMap ? 1.0f : 0.0f;
    cb0.norm[1] = p.normalStrength;
    cb0.norm[2] = p.normalFreq;
    cb0.norm[3] = p.specScale;
    cb0.pbr2[0] = p.metallic;
    cb0.pbr2[1] = p.alphaCutoff;
    cb0.pbr2[2] = p.rippleOn ? 1.0f : 0.0f;
    cb0.pbr2[3] = p.rippleAmp;
    cb0.pbr3[0] = p.rippleScale;
    cb0.pbr3[1] = (float)p.uvWrapU;
    cb0.pbr3[2] = (float)p.uvWrapV;
    cb0.pbr3[3] = 0.0f;

    // ---- #2566 光空间VP + IBL bake + 常量 ----
    // 光源方向(世界): roll/pitch球坐标(=fs_scene_mesh sceneLightDir同构);
    // sunFromWeather=1时取weather太阳方位/仰角(可选项默认关)
    float Lw[3];
    if (p.sunFromWeather) {
      const float* sd = weather::state().sunDir;
      Lw[0] = sd[0]; Lw[1] = sd[1]; Lw[2] = sd[2];
      float len = std::sqrt(Lw[0] * Lw[0] + Lw[1] * Lw[1] + Lw[2] * Lw[2]);
      if (len > 1e-5f) {
        Lw[0] /= len; Lw[1] /= len; Lw[2] /= len;
      } else {
        Lw[0] = 0.0f; Lw[1] = 1.0f; Lw[2] = 0.0f;
      }
    } else {
      const float rr = p.lightRoll * (kPi / 180.0f);
      const float pr = p.lightPitch * (kPi / 180.0f);
      Lw[0] = std::sin(rr) * std::cos(pr);
      Lw[1] = std::sin(pr);
      Lw[2] = std::cos(rr) * std::cos(pr);
    }
    // 包围球正交箱(稳定: bounds固定, 光向变化才旋转; z∈[0,1]沿-L)
    {
      float up[3] = {0.0f, 1.0f, 0.0f};
      if (std::fabs(Lw[1]) > 0.99f) { up[0] = 1.0f; up[1] = 0.0f; }
      float rx = up[1] * Lw[2] - up[2] * Lw[1];
      float ry = up[2] * Lw[0] - up[0] * Lw[2];
      float rz = up[0] * Lw[1] - up[1] * Lw[0];
      float rl = std::sqrt(rx * rx + ry * ry + rz * rz);
      if (rl < 1e-5f) { rx = 1.0f; ry = 0.0f; rz = 0.0f; rl = 1.0f; }
      rx /= rl; ry /= rl; rz /= rl;
      float ux = Lw[1] * rz - Lw[2] * ry;
      float uy = Lw[2] * rx - Lw[0] * rz;
      float uz = Lw[0] * ry - Lw[1] * rx;
      const float r = boundsRadius > 1e-4f ? boundsRadius : 1.0f;
      const float ir = 1.0f / r;
      const float dc = Lw[0] * boundsCenter[0] + Lw[1] * boundsCenter[1] +
                       Lw[2] * boundsCenter[2];
      // 行主序: lclip = M_row × (p,1); xy∈[-1,1], z∈[0,1]
      cb0.lightVP[0] = rx * ir;
      cb0.lightVP[1] = ry * ir;
      cb0.lightVP[2] = rz * ir;
      cb0.lightVP[3] = -(rx * boundsCenter[0] + ry * boundsCenter[1] +
                         rz * boundsCenter[2]) * ir;
      cb0.lightVP[4] = ux * ir;
      cb0.lightVP[5] = uy * ir;
      cb0.lightVP[6] = uz * ir;
      cb0.lightVP[7] = -(ux * boundsCenter[0] + uy * boundsCenter[1] +
                         uz * boundsCenter[2]) * ir;
      cb0.lightVP[8] = -Lw[0] * 0.5f * ir;
      cb0.lightVP[9] = -Lw[1] * 0.5f * ir;
      cb0.lightVP[10] = -Lw[2] * 0.5f * ir;
      cb0.lightVP[11] = (dc + r) * 0.5f * ir;
      cb0.lightVP[12] = 0.0f; cb0.lightVP[13] = 0.0f;
      cb0.lightVP[14] = 0.0f; cb0.lightVP[15] = 1.0f;
    }
    // IBL: 天空已配置且开启时bake环境立方图(worker设备自有实例;
    // mainDev时与粒子查看器共用modelibl::main())
    bool iblActive = false;
    const modelibl::Settings& mset = modelibl::settings();
    if (p.iblOn && mset.iblEnabled.load()) {
      const weather::State& st = weather::state();
      modelibl::Env& env = mainDev ? modelibl::main() : envOwn;
      // this->显式: renderCore局部ctx(指针)遮蔽同名成员方法
      iblActive = env.maybeBake(this->dev(), this->ctx(), st.sunDir,
                                weather::params().turbidity, st.moonColor,
                                st.moonI, ++frameCounter);
    }
    const bool shadowActive = p.shadowOn != 0;
    const float iblStr = p.iblStrength * mset.iblStrength.load();
    cb0.ibl[0] = iblActive ? 1.0f : 0.0f;
    cb0.ibl[1] = iblStr < 0.0f ? 0.0f : iblStr;
    cb0.ibl[2] = shadowActive ? 1.0f : 0.0f;
    cb0.ibl[3] = p.shadowStrength;   // 离屏强度=渲染参数直传(RPC可控)
    if (!writeCb(cbFrame, &cb0, sizeof(cb0))) return false;

    // ---- 清屏 (预乘) + 管线状态 ----
    float ca = ((clearColorArgb >> 24) & 0xFF) / 255.0f;
    float cr = ((clearColorArgb >> 16) & 0xFF) / 255.0f * ca; // 预乘
    float cg = ((clearColorArgb >> 8) & 0xFF) / 255.0f * ca;
    float cb = (clearColorArgb & 0xFF) / 255.0f * ca;
    const float clearRgba[4] = {cr, cg, cb, ca};
    ctx->OMSetBlendState(bsOff, nullptr, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(dsWrite, 0);
    ctx->RSSetState(rsCull);
    D3D11_VIEWPORT vpD3D{};
    vpD3D.Width = (float)w;
    vpD3D.Height = (float)h;
    vpD3D.MaxDepth = 1.0f;
    ctx->RSSetViewports(1, &vpD3D);
    ctx->OMSetRenderTargets(1, &rtv, dsv);
    ctx->ClearRenderTargetView(rtv, clearRgba);
    ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ID3D11Buffer* cbs[2] = {cbFrame, cbDraw};
    ctx->VSSetConstantBuffers(0, 2, cbs);
    ctx->PSSetConstantBuffers(0, 2, cbs);
    // t0..t4 (VS取t0..t3, FS取t0..t4)
    ID3D11ShaderResourceView* srvs[5] = {vertSrv, skinSrv, matSrv, subSrv,
                                         matParamSrv};
    ctx->VSSetShaderResources(0, 4, srvs);
    ctx->PSSetShaderResources(0, 5, srvs);
    // 采样器按uvWrap组合四选一 (GL per-draw glTexParameteri等价)
    ID3D11SamplerState* smp = p.uvWrapU ? (p.uvWrapV ? smpMM : smpMW)
                                         : (p.uvWrapV ? smpWM : smpWW);

    // ---- #2566 方向光阴影深度pass (shadowOn=0零开销早退; 全子网格cast) ----
    // depth-only: 无FS(null PS)+只绑DSV; 正面剔除减少receiver acne
    // (doubleSided薄壳走CullNone防漏光); VS uPass=3输出光空间clip。
    if (shadowActive && shadowDsv && rsShadowCull) {
      ctx->ClearDepthStencilView(shadowDsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
      D3D11_VIEWPORT svp1024{0, 0, 1024.0f, 1024.0f, 0.0f, 1.0f};
      ctx->RSSetViewports(1, &svp1024);
      ctx->OMSetRenderTargets(0, nullptr, shadowDsv);
      ctx->OMSetDepthStencilState(dsWrite, 0);
      ctx->OMSetBlendState(bsOff, nullptr, 0xFFFFFFFF);
      ctx->PSSetShader(nullptr, nullptr, 0);   // 无像素着色器
      for (const auto& s : drawOrder) {
        bool doubleSided = false;
        if (s.matIdx >= 0 && s.matIdx < (int)cpuMaterials.size())
          doubleSided = cpuMaterials[s.matIdx].doubleSided;
        SceneDrawCB cb1{};
        cb1.subVertOff = s.vertOffset;
        cb1.subMatIdx = s.matIdx;
        cb1.pass = 3;                  // #2566: 光空间深度pass
        cb1.matrixCount = matrixCount;
        writeCb(cbDraw, &cb1, sizeof(cb1));
        ctx->RSSetState(doubleSided ? rsNone : rsShadowCull);
        ctx->Draw((UINT)s.vertCount, 0);
      }
      ctx->PSSetShader(ps, nullptr, 0);        // 恢复
      ctx->OMSetRenderTargets(1, &rtv, dsv);
      ctx->RSSetViewports(1, &vpD3D);
      ctx->RSSetState(rsCull);
    }

    // ---- #2566 IBL/阴影SRV绑定 (t45环境cubemap / t46深度图 / s1点采样) ----
    // (IBL关=绑null; drawSub只碰s0/t32, 此三槽全程保持)
    {
      modelibl::Env& env = mainDev ? modelibl::main() : envOwn;
      ID3D11ShaderResourceView* envSrv = iblActive ? env.srv() : nullptr;
      ID3D11ShaderResourceView* shSrv =
          (shadowActive && shadowSrv) ? shadowSrv : nullptr;
      ctx->PSSetShaderResources(45, 1, &envSrv);
      ctx->PSSetShaderResources(46, 1, &shSrv);
      ctx->PSSetSamplers(1, 1, &smpPoint);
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
      bool doubleSided = false;
      int alphaMode = 0;            // glTF声明: 0=无 1=BLEND 2=MASK
      float alphaMaskCutoff = 0.5f;
      if (s.matIdx >= 0 && s.matIdx < (int)cpuMaterials.size()) {
        const CpuMaterial& m = cpuMaterials[s.matIdx];
        memcpy(baseColor, m.baseColor, sizeof(baseColor));
        roughness = m.roughness;
        texIdx = m.texture;
        doubleSided = m.doubleSided; // glTF doubleSided 禁背面剔除
        alphaMode = m.alphaMode;
        alphaMaskCutoff = m.alphaMaskCutoff;
      }
      ID3D11ShaderResourceView* texSrv = whiteSrv;
      bool hasTex = false;
      if (texIdx >= 0 && texIdx < (int)texSrvs.size() && texSrvs[texIdx]) {
        texSrv = texSrvs[texIdx];
        hasTex = true; // CPU光栅语义: 有贴图=texel直出覆盖diffuse色
      }
      SceneDrawCB cb1{};
      cb1.subVertOff = s.vertOffset;
      cb1.subMatIdx = s.matIdx;
      cb1.pass = pass;
      cb1.matrixCount = matrixCount;   // VS蒙皮guard上限 (#2517)
      memcpy(cb1.matBase, baseColor, sizeof(cb1.matBase));
      cb1.matRp[0] = roughness;
      cb1.matRp[1] = hasTex ? 1.0f : 0.0f;
      cb1.matRp[2] = (float)alphaMode;        // glTF alphaMode声明(FS语义分流)
      // BLEND=图集等效minLOD(FS近看采样钳制); 其余=MASK声明cutoff
      cb1.matRp[3] = (alphaMode == 1 && hasTex && texIdx < (int)texMinLods.size())
                         ? texMinLods[texIdx]
                         : alphaMaskCutoff;
      writeCb(cbDraw, &cb1, sizeof(cb1));
      // 双面材质禁背面剔除; 单面恢复(材质间状态切换)
      ctx->RSSetState(doubleSided ? rsNone : rsCull);
      ctx->PSSetShaderResources(32, 1, &texSrv); // t32
      ctx->PSSetSamplers(0, 1, &smp);
      ctx->Draw((UINT)s.vertCount, 0);          // SV_VertexID+uSubVertOff取流
      tris += s.vertCount / 3;
    };

    // pass0: 不透明批 (风主令#12536: 真alpha预乘over混合+写深 — FS全pass
    // 预乘输出, 硬texel a≈1≈不透明语义连续, 软texel羽状; a<0.005守卫不写深,
    // 壳面alpha=0区由背壳填充=无洞)
    ctx->OMSetBlendState(bsOver, nullptr, 0xFFFFFFFF);
    for (int i = 0; i < opaqueCount; ++i) drawSub(drawOrder[i], 0);
    // pass1: 透明批硬texel (预乘over+深度写; a≈1等价原不透明)
    for (SubmeshDraw* s : trans) drawSub(*s, 1);
    // pass2: 透明软alpha (预乘over, 深度只测不写)
    ctx->OMSetDepthStencilState(dsTest, 0);
    for (SubmeshDraw* s : trans) drawSub(*s, 2);
    ctx->OMSetBlendState(bsOff, nullptr, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(dsWrite, 0);
    drawnTris = tris;

    // 解绑RT (GL bindFramebuffer(0)对应; 亦避免CopyResource源仍绑RTV的使用
    // 危害告警; 设备专用无外扰)
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    return true;
  }

  // --------------------------------------------- 粒子实例模式绘制 (#2772)
  // vs/fs_scene_mesh.hlsl实例分支: 每实例=一个活粒子(meshIdx紧凑表→粒子池
  // →发射器参数)。彩色模式绘入调用方当前RT(不碰OM绑定/viewport, 深度状态
  // 本方法内切换: pass0/1写深LEQUAL、pass2只测); caster模式输出到casterDsv
  // (1024²视口自设, 无PS)。subs按drawOrder索引; 透明子网格自动pass1+2。
  bool drawInstancesCore(ID3D11DeviceContext* ctx, const SceneGpu::FrameData& b0,
                         const SceneGpu::InstCB& b2,
                         const SceneGpu::InstanceExternal& ext,
                         const int* subs, int nSub, int instanceCount,
                         ID3D11DepthStencilView* casterDsv) {
    if (!ctx || instanceCount <= 0 || !subs || nSub <= 0) return false;
    if (!dev()) return false;   // #3108: cbInst懒建解引用dev()前置守卫
    if (!buildProgram() || !ensureStates()) return false;
    if (!cbInst) {
      D3D11_BUFFER_DESC cd{};
      cd.Usage = D3D11_USAGE_DYNAMIC;
      cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
      cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
      cd.ByteWidth = sizeof(b2);
      dev()->CreateBuffer(&cd, nullptr, &cbInst);
      if (!cbInst) return false;
    }
    static_assert(sizeof(SceneGpu::FrameData) == sizeof(SceneFrameCB),
                  "FrameData与SceneFrameCB布局须一致");
    if (!writeCb(cbFrame, &b0, sizeof(b0))) return false;
    if (!writeCb(cbInst, &b2, sizeof(b2))) return false;

    const bool caster = casterDsv != nullptr;
    // ---- 管线状态 ----
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(caster ? nullptr : ps, nullptr, 0);
    ID3D11Buffer* cbs[4] = {cbFrame, cbDraw, cbInst, ext.cbSkin};
    ctx->VSSetConstantBuffers(0, 4, cbs);
    ctx->PSSetConstantBuffers(0, 4, cbs);   // FS只读b0/b1(b2/b3无害)
    // SRV: t0..t4=场景资源; t5/t6/t7=粒子表; t38=骨调色板
    ID3D11ShaderResourceView* srvs[5] = {vertSrv, skinSrv, matSrv, subSrv,
                                         matParamSrv};
    ctx->VSSetShaderResources(0, 5, srvs);
    ID3D11ShaderResourceView* ext3[3] = {ext.instIdxSrv, ext.instPoolSrv,
                                         ext.emittersSrv};
    ctx->VSSetShaderResources(5, 3, ext3);
    ctx->VSSetShaderResources(38, 1, &ext.boneSrv);
    if (!caster) {
      ctx->PSSetShaderResources(0, 5, srvs);
      // t45 IBL天空 / t46 阴影深度 / s1 点采样(与renderCore同槽)
      ctx->PSSetShaderResources(45, 1, &ext.envRadSrv);
      ctx->PSSetShaderResources(46, 1, &ext.shadowSrv);
      ctx->PSSetSamplers(1, 1, &smpPoint);
      ctx->OMSetBlendState(bsOver, nullptr, 0xFFFFFFFF);
      ctx->RSSetState(rsCull);
    } else {
      // caster: 1024²视口+写深+无混合(调用方已清深度图)
      D3D11_VIEWPORT svp{0, 0, 1024.0f, 1024.0f, 0.0f, 1.0f};
      ctx->RSSetViewports(1, &svp);
      ctx->OMSetRenderTargets(0, nullptr, casterDsv);
      ctx->OMSetDepthStencilState(dsWrite, 0);
      ctx->OMSetBlendState(bsOff, nullptr, 0xFFFFFFFF);
      ctx->RSSetState(rsShadowCull);
    }

    // ---- 逐子网格绘制 ----
    int drawn = 0;
    auto drawSubI = [&](const SubmeshDraw& s, int pass) {
      float baseColor[4] = {0.8f, 0.8f, 0.8f, 1.0f};
      float roughness = 0.75f;
      int texIdx = -1;
      bool doubleSided = false;
      int alphaMode = 0;
      float alphaMaskCutoff = 0.5f;
      if (s.matIdx >= 0 && s.matIdx < (int)cpuMaterials.size()) {
        const CpuMaterial& m = cpuMaterials[s.matIdx];
        memcpy(baseColor, m.baseColor, sizeof(baseColor));
        roughness = m.roughness;
        texIdx = m.texture;
        doubleSided = m.doubleSided;
        alphaMode = m.alphaMode;
        alphaMaskCutoff = m.alphaMaskCutoff;
      }
      ID3D11ShaderResourceView* texSrv = whiteSrv;
      bool hasTex = false;
      if (texIdx >= 0 && texIdx < (int)texSrvs.size() && texSrvs[texIdx]) {
        texSrv = texSrvs[texIdx];
        hasTex = true;
      }
      SceneDrawCB cb1{};
      cb1.subVertOff = s.vertOffset;
      cb1.subMatIdx = s.matIdx;
      cb1.pass = pass;
      cb1.matrixCount = 0;               // 实例模式VS不读(蒙皮走b3骨调色板)
      memcpy(cb1.matBase, baseColor, sizeof(cb1.matBase));
      cb1.matRp[0] = roughness;
      cb1.matRp[1] = hasTex ? 1.0f : 0.0f;
      cb1.matRp[2] = (float)alphaMode;
      cb1.matRp[3] = (alphaMode == 1 && hasTex && texIdx < (int)texMinLods.size())
                         ? texMinLods[texIdx]
                         : alphaMaskCutoff;
      writeCb(cbDraw, &cb1, sizeof(cb1));
      ctx->RSSetState(caster
                          ? (doubleSided ? rsNone : rsShadowCull)
                          : (doubleSided ? rsNone : rsCull));
      ctx->PSSetShaderResources(32, 1, &texSrv);   // t32
      ctx->PSSetSamplers(0, 1, &smpWW);            // wrap采样(uvWrap由CPU端统一)
      // 每实例=一个活粒子(SV_InstanceID→meshIdx→粒子池; VS过滤哨兵/类型/变体)
      ctx->DrawInstanced((UINT)s.vertCount, (UINT)instanceCount, 0, 0);
      ++drawn;
    };
    if (caster) {
      for (int k = 0; k < nSub; ++k) {
        int si = subs[k];
        if (si < 0 || si >= (int)drawOrder.size()) continue;
        drawSubI(drawOrder[si], 3);
      }
    } else {
      // pass0不透明(写深); pass1透明硬texel(写深); pass2软alpha(只测)
      ctx->OMSetDepthStencilState(dsWrite, 0);
      for (int k = 0; k < nSub; ++k) {
        int si = subs[k];
        if (si < 0 || si >= (int)drawOrder.size()) continue;
        if (drawOrder[si].transparent) continue;
        drawSubI(drawOrder[si], 0);
      }
      for (int k = 0; k < nSub; ++k) {
        int si = subs[k];
        if (si < 0 || si >= (int)drawOrder.size()) continue;
        if (!drawOrder[si].transparent) continue;
        drawSubI(drawOrder[si], 1);
      }
      ctx->OMSetDepthStencilState(dsTest, 0);
      for (int k = 0; k < nSub; ++k) {
        int si = subs[k];
        if (si < 0 || si >= (int)drawOrder.size()) continue;
        if (!drawOrder[si].transparent) continue;
        drawSubI(drawOrder[si], 2);
      }
    }
    // 归位(调用方后续pass各自重设; 视口交还调用方语义=自恢复)
    if (caster) {
      ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
    return drawn > 0;
  }

  // ---------------------------------------------------------------- 绘制
  // mode: 0=同步渲染+阻塞回读 1=异步渲染(先收集上一帧) 2=仅收集上一帧
  // (#2319: staging回读路径 — 缩略图/离屏渲染(RPC)专用; FBX查看器显示路径
  // 走 drawFrameShared 共享纹理直通, 零CPU像素)
  bool drawFrame(const float* skinTable, int matrixCount,
                 const OrbitCamera& cam, const PbrParams& p,
                 uint32_t clearColorArgb, int outW, int outH,
                 uint32_t* outPixels, int mode, RenderStats* stats) {
    if (mode == 2) {   // #3108: 移守卫后 — collectPrevFrame的ctx()探询
                       // 在设备null时也无谓解引用
      ID3D11DeviceContext* c = this->ctx();
      if (!c || !dev()) return false;
      return collectPrevFrame();
    }
    ID3D11DeviceContext* ctx = this->ctx();
    if (!dev() || !ctx) return false;
    auto t0 = std::chrono::steady_clock::now();
    auto msNow = [&]() {
      return std::chrono::duration<double, std::milli>(
                 std::chrono::steady_clock::now() - t0)
          .count();
    };
    // (#2517诊断) WARP下逐阶段耗时 — 定位"离屏渲染把主线程拖住17s"发生在
    // 编译/资源创建/光栅/回读哪一段(只首个WARP帧打)
    static std::atomic<int> s_warpDbgFrames{0};
    const bool warpDbg =
        dx11IsWarpSoftwareAdapter() && s_warpDbgFrames.fetch_add(1) < 3;
    gsTrace("drawFrame begin %dx%d\n", outW, outH);
    bool gotFrame = collectPrevFrame();
    const double mCollect = msNow();
    if ((!vs || !ps) && !buildProgram()) return gotFrame;
    const double mProg = msNow();
    if (!ensureRt(outW, outH)) return gotFrame;
    const double mRt = msNow();
    if (!ensureStage(outW, outH)) return gotFrame;
    const double mStage = msNow();
    if (!ensureStates()) return gotFrame;
    const double mStates = msNow();
    gsTrace("drawFrame pre-ok, renderCore...\n");
    if (!renderCore(skinTable, matrixCount, cam, p, clearColorArgb, outW, outH))
      return gotFrame;
    const double mRender = msNow();

    // ---- 回读 (staging + 事件查询 = PBO+fence语义) ----
    ctx->CopyResource(stageTex, colorTex);
    const double mCopy = msNow();
    if (mode == 0) {
      // 同步: 阻塞等GPU完成 → 拷贝 (首帧/缩略图); DX顶→底直拷(GL版翻转后同构)
      gsTrace("drawFrame flush+map...\n");
      ctx->Flush();
      const double mFlush = msNow();
      D3D11_MAPPED_SUBRESOURCE map{};
      if (SUCCEEDED(ctx->Map(stageTex, 0, D3D11_MAP_READ, 0, &map))) {
        gsTrace("drawFrame map ok, copyRows...\n");
        if (outPixels)
          copyRows(outPixels, map.pData, (int)map.RowPitch, outW, outH);
        ctx->Unmap(stageTex, 0);
        gsTrace("drawFrame unmap ok\n");
        gotFrame = outPixels != nullptr;
      }
      if (warpDbg)
        dbgPrint("[gpu_scene] WARP阶段 %dx%d: collect=%.0f prog=%.0f rt=%.0f "
                 "stage=%.0f states=%.0f render=%.0f copy=%.0f flush=%.0f map=%.0f\n",
                 outW, outH, mCollect, mProg, mRt, mStage, mStates, mRender,
                 mCopy, mFlush, msNow());
    } else {
      // 异步: 事件查询挂起, 下次调用收集进 outPixels (旧挂起帧丢弃)
      ctx->End(evQuery);
      ctx->Flush(); // 提交查询 (GL fence由驱动自动冲刷)
      prevPending = true;
      prevOut = outPixels;
      prevW = outW;
      prevH = outH;
    }

    auto t1 = std::chrono::steady_clock::now();
    lastMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (stats) {
      stats->lastMs = lastMs;
      stats->drawnTriangles = drawnTris;
    }
    return gotFrame;
  }

};

// ============================================================================
// SceneGpu 公共接口 — 仅worker线程调用(经servicePost投递)
// ============================================================================
SceneGpu::~SceneGpu() { destroy(); }

bool SceneGpu::build(const BuildDesc& desc) {
  if (!impl_) impl_ = new Impl();
  // CPU材质镜像 (drawSub贴图/剔除状态选择)
  impl_->cpuMaterials.clear();
  impl_->cpuMaterials.reserve(desc.materials.size());
  for (const auto& m : desc.materials) {
    Impl::CpuMaterial cm;
    memcpy(cm.baseColor, m.baseColor, sizeof(cm.baseColor));
    cm.roughness = m.roughness;
    cm.texture = m.texture;
    cm.doubleSided = m.doubleSided;
    cm.alphaMode = m.alphaMode;
    cm.alphaMaskCutoff = m.alphaMaskCutoff;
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

// ---- #2772 粒子实例模式公共入口(主线程+主设备; 见gpu_scene.h注释) ----
bool SceneGpu::drawInstances(ID3D11DeviceContext* ctx, const FrameData& b0,
                             const InstCB& b2, const InstanceExternal& ext,
                             const int* subs, int nSub, int instanceCount,
                             ID3D11DepthStencilView* casterDsv) {
  if (!impl_ || !ctx) return false;
  return impl_->drawInstancesCore(ctx, b0, b2, ext, subs, nSub, instanceCount,
                                  casterDsv);
}

int SceneGpu::submeshCount() const {
  return impl_ ? (int)impl_->drawOrder.size() : 0;
}

void SceneGpu::useMainDevice(bool on) {
  if (!impl_) impl_ = new Impl();
  impl_->mainDev = on;
}

void SceneGpu::invalidatePendingReadback() {
  if (impl_) impl_->invalidatePendingReadback();
}

void SceneGpu::destroy() {
  if (impl_) {
    impl_->destroyDx();
    delete impl_;
    impl_ = nullptr;
  }
}

} // namespace gpuscene
