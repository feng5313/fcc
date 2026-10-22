// ============================================================================
// gpu_scene_dx11.cpp — 通用GPU场景渲染架构实现 (DX11版, 译自 gpu_scene.cpp)
//
// 纯GPU渲染管线 (禁止CPU软光栅):
//   build:  顶点/蒙皮/材质/子网格 → StructuredBuffer; 贴图mip链 →
//           D3D11纹理(逐mip行翻转=GL同构: v=0=CPU底行; trilinear)
//   draw:   VS骨骼蒙皮+投影 → FS共享PBR核心(hlsl/common/pbr_core.hlsl)
//           → 离屏RT(RGBA8+D24) → staging回读(事件查询探询=PBO+fence等价)
//           → CPU直通缓冲(零像素级CPU处理) — 缩略图/离屏渲染(RPC出图)专用
//   #2319:  主设备直渲(架构统一基准, 风主令#10922) — FBX查看器显示路径
//           setMainDevice 绑定 g_dx11 设备/上下文, draw+RT全部主设备
//           (renderCore→自持mainOut RT, ss>1 时 GPU box下采样进mainOut),
//           mainOut SRV 经 dx11AdoptExternalSrv 直通消费端合成 —
//           零CPU像素、零CopyResource、零跨设备共享(铁证: 跨设备共享
//           大数据4096²ptex驱动AV 0xC0000409 各测3次全中)。
//   宿主:   双模式(同一份代码) — worker线程(离屏/RPC专用): Service持有
//           模块专用 ID3D11Device+immediate context; 主设备模式(显示路径):
//           service退场, build/draw全部主线程直跑(g_dx11 immediate context
//           单线程归主, #2217铁律: Create*Shader只在主线程 — 与粒子同构)。
//
// 线程模型 (与GL版语义逐项同构 — gpu_scene.h接口零改动):
//   SceneGpu全部GPU调用经servicePost/servicePostWait投递到本worker执行
//   (调用方: 主线程fbx_player / 缩略图后台线程 / model_rpc RPC线程 — 均只
//   投递不直触GPU)。D3D11 immediate context单线程不可并发, 主渲染
//   g_dx11.context归主线程粒子/主循环使用 → 本服务自建专用设备(先例:
//   contour_fit_gpu.cpp模块专用设备), 输出经共享纹理直通主设备(#2319)或
//   CPU像素回读(缩略图/RPC) — 即GL版"专用WGL上下文线程"的DX等价物。
//   "归一到主线程执行"方案被否定: servicePostWait自主线程内联+跨线程任务
//   需主循环泵钩子(外部文件改动)且postWait自RPC线程无执行者 → 死锁。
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
//     (#2319: 共享直通同样零翻转 — DX RT行0=top与CPU帧上传行序天然一致)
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

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // SetThreadPriority (worker优先级)
#include "dx11_context.h" // dx11CompileShader / dx11WaitD3dCreateDone / SAFE_RELEASE / g_dx11(主设备直渲)
#include <d3d11.h>

namespace gpuscene {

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
    // 进程内D3D先于本设备创建(#9640同型: 消除驱动内互踢; 超时照跑)
    dx11WaitD3dCreateDone(10000);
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
      if (sharedAd) { // 指定adapter → 任意类型(含WARP/微软适配器)直接落该卡
        hr = dx11CreateDeviceSerialized(sharedAd, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                        0, &want, 1, D3D11_SDK_VERSION, &dev,
                                        &got, &ctx);
        if (FAILED(hr)) {
          dbgPrint("[gpu_scene] 主设备adapter创建失败0x%08lX, 回退默认卡\n",
                   (unsigned long)hr);
          dev = nullptr;
          ctx = nullptr;
        }
      }
      if (FAILED(hr)) {
        hr = dx11CreateDeviceSerialized(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                        0, &want, 1, D3D11_SDK_VERSION, &dev,
                                        &got, &ctx);
      }
      if (FAILED(hr)) { // 无独显/驱动不可用 → WARP(功能可用, 速度受限)
        dbgPrint("[gpu_scene] 硬件D3D设备失败0x%08lX, 转WARP\n",
                 (unsigned long)hr);
        hr = dx11CreateDeviceSerialized(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &want,
                                        1, D3D11_SDK_VERSION, &dev, &got, &ctx);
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
          dbgPrint("[gpu_scene] job异常: %s\n", e.what());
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
};
static_assert(sizeof(SceneFrameCB) == 176, "b0布局须与HLSL一致");

// b1 子网格绘制常量 (每draw一次)
struct SceneDrawCB {
  int subVertOff;      // uSubVertOff
  int subMatIdx;       // uSubMatIdx
  int pass;            // uPass
  float pad0;
  float matBase[4];    // uMatBase
  float matRp[4];      // uMatRp [roughness, texFlag, -, -]
};
static_assert(sizeof(SceneDrawCB) == 48, "b1布局须与HLSL一致");

// ============================================================================
// #2319 SSAA下采样shader (内嵌源 — dx11_sway/ocean等模块同惯例, 零res清单
// 依赖)。与CPU downsampleBox逐项同构: 目标像素=源ss×ss块逐通道平均(ss≤4)。
// VS=SV_VertexID全屏三角(uv=(0,0)(2,0)(0,2)→clip=(-1,1)(3,1)(-1,-3) CW);
// PS=SV_Position目标像素坐标×ss精确Load(预乘alpha线性平均, 观感同构)。
// ============================================================================
static const char* kDsVsSrc() {
  return R"HLSL(
struct VSOut { float4 pos : SV_Position; };
VSOut main(uint id : SV_VertexID) {
  VSOut o;
  float2 uv = float2((id << 1) & 2, id & 2);
  o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  return o;
}
)HLSL";
}

static const char* kDsPsSrc() {
  return R"HLSL(
Texture2D<float4> srcTex : register(t0); // hi-res离屏RT
cbuffer cb : register(b0) { float4 uParam; } // x=ss
float4 main(float4 frag : SV_Position) : SV_Target {
  const int ss = (int)uParam.x;
  float4 acc = 0;
  [loop] for (int y = 0; y < 4; ++y) {
    if (y >= ss) break;
    [loop] for (int x = 0; x < 4; ++x) {
      if (x >= ss) break;
      acc += srcTex.Load(int3((int)frag.x * ss + x, (int)frag.y * ss + y, 0));
    }
  }
  return acc / (ss * ss);
}
)HLSL";
}

// ----------------------------------------------------------------------------
// #2217铁律镜像(与粒子init线程产blob同构, 架构统一配套): shader blob生产
// 预热 — 主设备模式的build/renderMain在主线程调buildProgram/
// ensureDownsampleProg, 而dx11CompileShader运行期主线程cache miss即拒绝
// (#2228防UI卡死)。本函数在worker线程预编译scene主shader+SSAA下采样
// shader落盘磁盘cache → 主线程后续调用全部cache命中(纯文件读零拒绝)。
// 幂等(cache命中零开销); 仅非主线程调用(worker经servicePost投递)。
// ----------------------------------------------------------------------------
void warmupShaders() {
  const char* vsSrc =
      shaderMgr::getSource("hlsl/scene/vs_scene_mesh.hlsl", "scene");
  const char* fsSrc =
      shaderMgr::getSource("hlsl/scene/fs_scene_mesh.hlsl", "scene");
  ID3DBlob* b = nullptr;
  if (vsSrc && dx11CompileShader(vsSrc, "VSMain", "vs_5_0", &b)) {
    if (b) b->Release();
  }
  b = nullptr;
  if (fsSrc && dx11CompileShader(fsSrc, "PSMain", "ps_5_0", &b)) {
    if (b) b->Release();
  }
  b = nullptr;
  if (dx11CompileShader(kDsVsSrc(), "main", "vs_5_0", &b)) {
    if (b) b->Release();
  }
  b = nullptr;
  if (dx11CompileShader(kDsPsSrc(), "main", "ps_5_0", &b)) {
    if (b) b->Release();
  }
}

// ============================================================================
// SceneGpu::Impl — GPU资源 + 渲染 (全部方法仅worker线程调用)
// ============================================================================
struct SceneGpu::Impl {
  // ---- StructuredBuffer (t0..t4; 见vs/fs_scene_mesh.hlsl绑定表) ----
  ID3D11Buffer* vertBuf = nullptr;       // t0: 2×float4/顶点
  ID3D11ShaderResourceView* vertSrv = nullptr;
  ID3D11Buffer* skinBuf = nullptr;       // t1: 2×float4/顶点 [bidx][w]
  ID3D11ShaderResourceView* skinSrv = nullptr;
  ID3D11Texture2D* matTex = nullptr;     // t2: 骨纹理4×N (每行1矩阵, #2316 NVIDIA动态索引标准通道)
  ID3D11ShaderResourceView* matSrv = nullptr;
  int matCapacity = 0;                   // 矩阵容量(不足重建; GL=orphan)
  int matSrvCount = 0;                   // SRV当前元素数(不变则复用免重建)
  ID3D11Buffer* subBuf = nullptr;        // t3: int4 (vertOffset,vertCount,matIdx,-)
  ID3D11ShaderResourceView* subSrv = nullptr;
  ID3D11Buffer* matParamBuf = nullptr;   // t4: 2×float4/材质
  ID3D11ShaderResourceView* matParamSrv = nullptr;
  // ---- 纹理 (t32; SRV持有纹理引用) ----
  std::vector<ID3D11ShaderResourceView*> texSrvs;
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
  // ---- #2319 主设备直渲输出 (架构统一基准, 风主令#10922: 与粒子同构 —
  // RT自持+SRV external adopt直通合成, 零跨设备共享/零fence/零CopyResource)。
  // mainMode=true: setMainDevice绑定g_dx11设备/上下文, 本实例全生命周期
  // 主线程直跑 (资源创建在主设备, 与worker实例资源互不相干)。
  // mainOut=展示分辨率恒尺寸 RT|SRV 纹理 (ss>1 下采样目标; ss=1 直渲目标),
  // 尺寸恒定→SRV指针稳定→消费端adopt零抖动。
  // worker模式(默认): service设备+staging回读 (缩略图/RPC出像素专用)。
  bool mainMode = false;
  ID3D11Device* mainDev = nullptr;        // setMainDevice绑定(g_dx11.device)
  ID3D11DeviceContext* mainCtx = nullptr; // 主设备immediate context(归主线程)
  struct MainOutTex {
    ID3D11Texture2D* tex = nullptr;       // 主设备自持 RT|SRV (本设备内存)
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11Texture2D* depthTex = nullptr;  // D24 (ss=1直渲深度; 与离屏RT同格式)
    ID3D11DepthStencilView* dsv = nullptr;
  };
  MainOutTex mainOut;
  int sharedW = 0, sharedH = 0;   // mainOut 当前尺寸(幂等重建判定)
  // ---- #2319 下采样pass (SSAA: hi-res RT → 展示分辨率GPU box平均) ----
  // 内嵌源(零res清单依赖); 与CPU downsampleBox逐项同构(目标像素=源ss×ss块
  // 平均, ss≤4)。prog失败自动降ss=1渲染(丢AA不冻结画面)。
  ID3D11VertexShader* dsVs = nullptr;
  ID3D11PixelShader* dsPs = nullptr;
  ID3D11Buffer* dsCb = nullptr;   // float4(ss,0,0,0)
  unsigned dsProgGen = 0;
  ID3D11ShaderResourceView* colorSrv = nullptr; // 离屏RT采样视图(下采样源)

  // ---- 程序 ----
  ID3D11VertexShader* vs = nullptr;
  ID3D11PixelShader* ps = nullptr;
  unsigned progGen = 0;             // shaderMgr version (热重载代数)
  // ---- 常量缓冲 ----
  ID3D11Buffer* cbFrame = nullptr;  // b0 (DYNAMIC)
  ID3D11Buffer* cbDraw = nullptr;   // b1 (DYNAMIC)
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
  // ---- 场景 (CPU镜像, 与GL版同构) ----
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

  ~Impl() { destroyDx(); }

  // ---- 双模式设备源 (架构统一: 一份代码, 主设备/worker) ----
  ID3D11Device* dev() { return mainMode ? mainDev : svc().dev; }
  ID3D11DeviceContext* ctx() { return mainMode ? mainCtx : svc().ctx; }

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
    matSrvCount = 0;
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
    // #2319 主设备直渲输出 (自持资源, 本设备创建本设备释放)
    SAFE_RELEASE(mainOut.rtv);
    SAFE_RELEASE(mainOut.srv);
    SAFE_RELEASE(mainOut.dsv);
    SAFE_RELEASE(mainOut.depthTex);
    SAFE_RELEASE(mainOut.tex);
    sharedW = sharedH = 0;
    SAFE_RELEASE(dsVs); SAFE_RELEASE(dsPs); SAFE_RELEASE(dsCb);
    dsProgGen = 0;
    SAFE_RELEASE(colorSrv);
    SAFE_RELEASE(vs);
    SAFE_RELEASE(ps);
    progGen = 0;
    SAFE_RELEASE(cbFrame);
    SAFE_RELEASE(cbDraw);
    SAFE_RELEASE(rsCull); SAFE_RELEASE(rsNone);
    SAFE_RELEASE(dsWrite); SAFE_RELEASE(dsTest);
    SAFE_RELEASE(bsOff); SAFE_RELEASE(bsOver);
    SAFE_RELEASE(smpWW); SAFE_RELEASE(smpWM);
    SAFE_RELEASE(smpMW); SAFE_RELEASE(smpMM);
  }

  // ---- StructuredBuffer SRV 工具 (本实例设备) ----
  // float4/int4缓冲: Format=UNKNOWN + 资源自带StructureByteStride
  ID3D11ShaderResourceView* makeStructSrv(ID3D11Buffer* buf,
                                          UINT structCount) {
    if (!buf) return nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0;
    sd.Buffer.NumElements = structCount;
    ID3D11ShaderResourceView* srv = nullptr;
    dev()->CreateShaderResourceView(buf, &sd, &srv);
    return srv;
  }

  ID3D11Buffer* makeStructBuffer(UINT byteWidth, UINT stride,
                                 const void* data) {
    D3D11_BUFFER_DESC bd{};
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.ByteWidth = byteWidth;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = stride;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = data;
    ID3D11Buffer* buf = nullptr;
    if (FAILED(dev()->CreateBuffer(&bd, data ? &init : nullptr, &buf)))
      return nullptr;
    return buf;
  }

  // ---------------------------------------------------------------- 纹理上传
  // 行翻转(CPU顶行在前 → DX v=0=底行): 与GL版逐mip翻转同构 — 保证同一vUV
  // 采样内容与GL一致 (GL纹理v=0=底行, DX v=0=mip行0; 直传会垂直镜像)。
  // mip链trilinear
  ID3D11ShaderResourceView* uploadTexture(const BuildTexture& bt) {
    if (!bt.rgba || bt.w <= 0 || bt.h <= 0 || bt.mipCount <= 0) return nullptr;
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
    if (FAILED(dev()->CreateTexture2D(&td, init.data(), &tex)) || !tex)
      return nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0;
    sd.Texture2D.MipLevels = (UINT)mipCount;
    ID3D11ShaderResourceView* srv = nullptr;
    dev()->CreateShaderResourceView(tex, &sd, &srv);
    tex->Release(); // SRV持有引用
    return srv;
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
           smpWM && smpMW && smpMM && cbFrame && cbDraw && evQuery;
  }

  // ---------------------------------------------------------------- 离屏RT
  // #2319: colorTex 加 BIND_SHADER_RESOURCE — 共享直通SSAA下采样pass的
  // 采样源(staging回读路径的CopyResource不受bind flags影响)
  bool ensureRt(int w, int h) {
    if (rtv && rtW == w && rtH == h) return true;
    SAFE_RELEASE(rtv); SAFE_RELEASE(colorTex); SAFE_RELEASE(colorSrv);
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
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    dev->CreateTexture2D(&td, nullptr, &colorTex);
    if (colorTex) {
      dev->CreateRenderTargetView(colorTex, nullptr, &rtv);
      dev->CreateShaderResourceView(colorTex, nullptr, &colorSrv);
    }
    D3D11_TEXTURE2D_DESC dd = td;
    dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    dev->CreateTexture2D(&dd, nullptr, &depthTex);
    if (depthTex) dev->CreateDepthStencilView(depthTex, nullptr, &dsv);
    if (!rtv || !dsv) {
      dbgPrint("[gpu_scene] 离屏RT创建失败 (%dx%d)\n", w, h);
      return false;
    }
    rtW = w;
    rtH = h;
    return true;
  }

  // ---------------------------------------------------------------- staging
  bool ensureStage(int w, int h) {
    if (stageTex && stageW == w && stageH == h) return true;
    SAFE_RELEASE(stageTex);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev()->CreateTexture2D(&td, nullptr, &stageTex)) ||
        !stageTex) {
      dbgPrint("[gpu_scene] staging纹理创建失败 (%dx%d)\n", w, h);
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
  // GL orphan+subData逐帧 → DX容量复用+UpdateSubresource (SRV仅矩阵数变化时
  // 重建, 逐帧只拷贝数据)
  // **#2316骨纹理**: 矩阵表改Texture2D(4×N RGBA32F) — 数据依赖索引的
  // StructuredBuffer在NVIDIA驱动行为未定义(读错行=蒙皮塌形); 纹理Load动态
  // 坐标=原生寻址, 全厂商标准(vs_scene_mesh.hlsl t2注)。每行16float=1矩阵
  // (列主序m[r*16+c*4..+3]=行r像素c), table字节序零重排直传。
  void uploadMatrices(const float* table, int count) {
    if (!matTex || matCapacity < count) {
      SAFE_RELEASE(matSrv);
      matSrvCount = 0;
      SAFE_RELEASE(matTex);
      int cap = std::max(count, std::max(matCapacity * 2, 1));
      D3D11_TEXTURE2D_DESC td{};
      td.Width = 4;  // 4列/矩阵
      td.Height = (UINT)cap;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      if (FAILED(dev()->CreateTexture2D(&td, nullptr, &matTex))) {
        matTex = nullptr;
        matCapacity = 0;
        return;
      }
      matCapacity = cap;
    }
    if (matSrvCount != count) {
      // SRV高度随矩阵数变 (越界行由纹理高度截断)
      SAFE_RELEASE(matSrv);
      D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
      sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
      sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      sd.Texture2D.MostDetailedMip = 0;
      sd.Texture2D.MipLevels = 1;
      dev()->CreateShaderResourceView(matTex, &sd, &matSrv);
      matSrvCount = matSrv ? count : 0;
    }
    D3D11_BOX box{0, 0, 0, 4, (UINT)count, 1};
    ctx()->UpdateSubresource(matTex, 0, &box, table, 4 * 16, 0);
  }

  // ---------------------------------------------------------------- 构建
  bool build(const BuildDesc& d) {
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
    // 预置1个单位阵(槽0)避免未绑定SRV未定义读; 逐帧上传走容量复用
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
      matSrvCount = matSrv ? 1 : 0;
    }
    if (!vertBuf || !vertSrv || !skinBuf || !skinSrv || !subBuf || !subSrv ||
        !matTex || !matSrv || !matParamBuf || !matParamSrv) {
      dbgPrint("[gpu_scene] 场景缓冲创建失败\n");
      destroyDx();
      return false;
    }
    // 贴图
    texSrvs.reserve(d.textures.size());
    for (const auto& bt : d.textures) texSrvs.push_back(uploadTexture(bt));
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
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx()->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
      return false;
    memcpy(m.pData, data, size);
    ctx()->Unmap(cb, 0);
    return true;
  }

  // ------------------------------------------------------------- 渲染核心
  // 相机→蒙皮上传→b0/b1→pass0/1/2 → 离屏RT(默认成员rtv/dsv; 可传目标视图
  // — renderMain 直渲 mainOut 用)。前置条件:
  // buildProgram + ensureRt(w,h)[或目标视图已备] + ensureStates 已满足;
  // 尾部解绑RT (供下采样pass/CopyResource/staging回读安全使用)。false=蒙皮
  // 上传/常量写失败(RT内容未定义, 调用方不得回读/发布)。
  bool renderCore(const float* skinTable, int matrixCount,
                  const OrbitCamera& cam, const PbrParams& p,
                  uint32_t clearColorArgb, int w, int h,
                  ID3D11RenderTargetView* rtvIn = nullptr,
                  ID3D11DepthStencilView* dsvIn = nullptr) {
    ID3D11DeviceContext* ctx = this->ctx();
    ID3D11RenderTargetView* rtv = rtvIn ? rtvIn : this->rtv;
    ID3D11DepthStencilView* dsv = dsvIn ? dsvIn : this->dsv;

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
      if (s.matIdx >= 0 && s.matIdx < (int)cpuMaterials.size()) {
        const CpuMaterial& m = cpuMaterials[s.matIdx];
        memcpy(baseColor, m.baseColor, sizeof(baseColor));
        roughness = m.roughness;
        texIdx = m.texture;
        doubleSided = m.doubleSided; // glTF doubleSided 禁背面剔除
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
      memcpy(cb1.matBase, baseColor, sizeof(cb1.matBase));
      cb1.matRp[0] = roughness;
      cb1.matRp[1] = hasTex ? 1.0f : 0.0f;
      writeCb(cbDraw, &cb1, sizeof(cb1));
      // 双面材质禁背面剔除; 单面恢复(材质间状态切换)
      ctx->RSSetState(doubleSided ? rsNone : rsCull);
      ctx->PSSetShaderResources(32, 1, &texSrv); // t32
      ctx->PSSetSamplers(0, 1, &smp);
      ctx->Draw((UINT)s.vertCount, 0);          // SV_VertexID+uSubVertOff取流
      tris += s.vertCount / 3;
    };

    // pass0: 不透明 (blend关, 深度写)
    for (int i = 0; i < opaqueCount; ++i) drawSub(drawOrder[i], 0);
    // pass1: 透明的不透明texel (blend关, 深度写 — 复刻CPU逐像素语义)
    for (SubmeshDraw* s : trans) drawSub(*s, 1);
    // pass2: 透明软alpha (预乘over, 深度只测不写)
    ctx->OMSetBlendState(bsOver, nullptr, 0xFFFFFFFF);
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

  // ---------------------------------------------------------------- 绘制
  // mode: 0=同步渲染+阻塞回读 1=异步渲染(先收集上一帧) 2=仅收集上一帧
  // (#2319: staging回读路径 — 缩略图/离屏渲染(RPC)专用; FBX查看器显示路径
  // 走 drawFrameShared 共享纹理直通, 零CPU像素)
  bool drawFrame(const float* skinTable, int matrixCount,
                 const OrbitCamera& cam, const PbrParams& p,
                 uint32_t clearColorArgb, int outW, int outH,
                 uint32_t* outPixels, int mode, RenderStats* stats) {
    if (mode == 2) return collectPrevFrame(); // 静态模型兜底收集
    ID3D11DeviceContext* ctx = svc().ctx;
    if (!svc().dev || !ctx) return false;
    auto t0 = std::chrono::steady_clock::now();
    bool gotFrame = collectPrevFrame(); // 异步路径顺带收集上一帧
    if ((!vs || !ps) && !buildProgram()) return gotFrame;
    if (!ensureRt(outW, outH)) return gotFrame;
    if (!ensureStage(outW, outH)) return gotFrame;
    if (!ensureStates()) return gotFrame;
    if (!renderCore(skinTable, matrixCount, cam, p, clearColorArgb, outW, outH))
      return gotFrame;

    // ---- 回读 (staging + 事件查询 = PBO+fence语义) ----
    ctx->CopyResource(stageTex, colorTex);
    if (mode == 0) {
      // 同步: 阻塞等GPU完成 → 拷贝 (首帧/缩略图); DX顶→底直拷(GL版翻转后同构)
      ctx->Flush();
      D3D11_MAPPED_SUBRESOURCE map{};
      if (SUCCEEDED(ctx->Map(stageTex, 0, D3D11_MAP_READ, 0, &map))) {
        if (outPixels)
          copyRows(outPixels, map.pData, (int)map.RowPitch, outW, outH);
        ctx->Unmap(stageTex, 0);
        gotFrame = outPixels != nullptr;
      }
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

  // ------------------------------------------------ #2319 下采样pass程序
  // 懒建一次(内嵌源, 热重载代数感知); 失败保留旧程序(全失败由调用方降ss=1)
  bool ensureDownsampleProg() {
    ID3D11Device* dev = this->dev();
    if (!dev) return false;
    unsigned gen = shaderMgr::version();
    if (dsVs && dsPs && dsCb && gen == dsProgGen) return true;
    ID3DBlob* vsB = nullptr;
    ID3DBlob* psB = nullptr;
    if (!dx11CompileShader(kDsVsSrc(), "main", "vs_5_0", &vsB) ||
        !dx11CompileShader(kDsPsSrc(), "main", "ps_5_0", &psB)) {
      dbgPrint("[gpu_scene] 下采样shader编译失败: %s\n", dx11LastShaderError());
      SAFE_RELEASE(vsB);
      SAFE_RELEASE(psB);
      return dsVs && dsPs && dsCb;
    }
    ID3D11VertexShader* nvs = nullptr;
    ID3D11PixelShader* nps = nullptr;
    dev->CreateVertexShader(vsB->GetBufferPointer(), vsB->GetBufferSize(),
                            nullptr, &nvs);
    dev->CreatePixelShader(psB->GetBufferPointer(), psB->GetBufferSize(),
                           nullptr, &nps);
    SAFE_RELEASE(vsB);
    SAFE_RELEASE(psB);
    if (!nvs || !nps) {
      dbgPrint("[gpu_scene] 下采样shader创建失败\n");
      SAFE_RELEASE(nvs);
      SAFE_RELEASE(nps);
      return dsVs && dsPs && dsCb;
    }
    SAFE_RELEASE(dsVs);
    SAFE_RELEASE(dsPs);
    dsVs = nvs;
    dsPs = nps;
    if (!dsCb) { // b0: float4(ss,0,0,0)
      D3D11_BUFFER_DESC cd{};
      cd.Usage = D3D11_USAGE_DYNAMIC;
      cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
      cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
      cd.ByteWidth = 16;
      dev->CreateBuffer(&cd, nullptr, &dsCb);
    }
    dsProgGen = gen;
    return dsVs && dsPs && dsCb;
  }

  // ------------------------------------------------ #2319 主设备输出建立
  // mainOut RT|SRV+D24 (本设备创建 — 主设备模式无跨设备共享, 零NT/fence)。
  // 幂等(尺寸变化先释放)。仅mainMode; 仅主线程(setMainDevice后本实例归主)。
  bool ensureMainOut(int w, int h) {
    if (mainOut.tex && sharedW == w && sharedH == h) return true;
    SAFE_RELEASE(mainOut.rtv); SAFE_RELEASE(mainOut.srv);
    SAFE_RELEASE(mainOut.dsv); SAFE_RELEASE(mainOut.depthTex);
    SAFE_RELEASE(mainOut.tex);
    sharedW = sharedH = 0;
    ID3D11Device* dev = this->dev();
    if (!dev || w <= 0 || h <= 0) return false;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &mainOut.tex)) ||
        !mainOut.tex) {
      dbgPrint("[gpu_scene] mainOut纹理创建失败 (%dx%d)\n", w, h);
      return false;
    }
    if (FAILED(dev->CreateRenderTargetView(mainOut.tex, nullptr, &mainOut.rtv)) ||
        FAILED(dev->CreateShaderResourceView(mainOut.tex, nullptr, &mainOut.srv))) {
      dbgPrint("[gpu_scene] mainOut视图创建失败\n");
      SAFE_RELEASE(mainOut.rtv); SAFE_RELEASE(mainOut.srv);
      SAFE_RELEASE(mainOut.tex);
      return false;
    }
    D3D11_TEXTURE2D_DESC dd = td;
    dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(dev->CreateTexture2D(&dd, nullptr, &mainOut.depthTex)) ||
        FAILED(dev->CreateDepthStencilView(mainOut.depthTex, nullptr,
                                           &mainOut.dsv))) {
      dbgPrint("[gpu_scene] mainOut深度创建失败\n");
      SAFE_RELEASE(mainOut.dsv); SAFE_RELEASE(mainOut.depthTex);
      SAFE_RELEASE(mainOut.rtv); SAFE_RELEASE(mainOut.srv);
      SAFE_RELEASE(mainOut.tex);
      return false;
    }
    sharedW = w;
    sharedH = h;
    return true;
  }

  // ------------------------------------------------ #2319 主设备直渲绘制(显示)
  // 架构统一基准(风主令#10922, 与粒子同构): 全部GPU命令入主设备队列
  // (同设备同队列=天然串行零同步, #2217铁律合规 — 主线程直调)。
  // ss=1: renderCore直渲进mainOut(零拷贝); ss>1: hi-res渲染+GPU box
  // 下采样进mainOut(内嵌shader, 与粒子下采样同构)。输出恒展示分辨率,
  // mainOut SRV归本实例自持, 消费端adopt登记直通合成 — 零CPU零CopyResource。
  bool renderMain(const float* skinTable, int matrixCount,
                  const OrbitCamera& cam, const PbrParams& p,
                  uint32_t clearColorArgb, int outW, int outH, int ss,
                  RenderStats* stats) {
    if (!mainMode || !mainDev || !mainCtx) return false;
    if (outW <= 0 || outH <= 0) return false;
    if (ss < 1) ss = 1;
    if (ss > 1 && !ensureDownsampleProg()) ss = 1; // prog失败降档(不冻结)
    auto t0 = std::chrono::steady_clock::now();
    if (!ensureMainOut(outW, outH)) return false;
    if ((!vs || !ps) && !buildProgram()) return false;
    if (!ensureStates()) return false;
    if (ss == 1) {
      // 直渲进mainOut (RT/D显式传入; 主设备状态由主循环渲染段每帧重设)
      if (!renderCore(skinTable, matrixCount, cam, p, clearColorArgb,
                      outW, outH, mainOut.rtv, mainOut.dsv))
        return false;
    } else {
      if (!ensureRt(outW * ss, outH * ss)) return false;
      if (!renderCore(skinTable, matrixCount, cam, p, clearColorArgb,
                      outW * ss, outH * ss))
        return false;
      // GPU box下采样: hi-res colorSrv → mainOut RTV (viewport=展示分辨率)
      float cbv[4] = {(float)ss, 0, 0, 0};
      writeCb(dsCb, cbv, sizeof(cbv));
      ID3D11DeviceContext* c = mainCtx;
      c->RSSetState(rsNone);
      D3D11_VIEWPORT vpD3D{};
      vpD3D.Width = (float)outW;
      vpD3D.Height = (float)outH;
      vpD3D.MaxDepth = 1.0f;
      c->RSSetViewports(1, &vpD3D);
      c->OMSetRenderTargets(1, &mainOut.rtv, nullptr);
      c->OMSetBlendState(bsOff, nullptr, 0xFFFFFFFF);
      c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      c->VSSetShader(dsVs, nullptr, 0);
      c->PSSetShader(dsPs, nullptr, 0);
      ID3D11Buffer* cb1[1] = {dsCb};
      c->PSSetConstantBuffers(0, 1, cb1);
      c->PSSetShaderResources(0, 1, &colorSrv);
      c->Draw(3, 0); // SV_VertexID全屏三角
      c->OMSetRenderTargets(0, nullptr, nullptr);
      ID3D11ShaderResourceView* nullSrv = nullptr;
      c->PSSetShaderResources(0, 1, &nullSrv); // 防下帧写colorTex读挂
    }
    auto t1 = std::chrono::steady_clock::now();
    lastMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (stats) {
      stats->lastMs = lastMs;
      stats->drawnTriangles = drawnTris;
    }
    return true;
  }
};

// ============================================================================
// SceneGpu 公共接口 — worker模式实例仅worker/GL线程调用(经servicePost投递);
// 主设备模式实例(setMainDevice后)仅主线程直调 (架构统一基准, 风主令#10922)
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

// #2319 主设备直渲模式 (创建时绑定, 之后本实例全部方法仅主线程)
void SceneGpu::setMainDevice(void* dev, void* ctx) {
  if (!impl_) impl_ = new Impl();
  impl_->mainMode = (dev != nullptr);
  impl_->mainDev = (ID3D11Device*)dev;
  impl_->mainCtx = (ID3D11DeviceContext*)ctx;
}

// 渲染一帧进mainOut(主线程直调; 尺寸=展示分辨率(幂等重建), ss=AA档)
bool SceneGpu::renderMain(const float* skinTable, int matrixCount,
                          const OrbitCamera& cam, const PbrParams& p,
                          uint32_t clearColorArgb, int outW, int outH, int ss,
                          RenderStats* stats) {
  if (!impl_) return false;
  return impl_->renderMain(skinTable, matrixCount, cam, p, clearColorArgb,
                           outW, outH, ss, stats);
}

// mainOut SRV(消费端adopt直通合成用); nullptr=未建。仅主线程。
void* SceneGpu::mainOutSrv() const {
  return impl_ ? (void*)impl_->mainOut.srv : nullptr;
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
