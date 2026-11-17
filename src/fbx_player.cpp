// ============================================================================
// fbx_player.cpp — 3D 模型查看器实现（#2343 粒子系统架构重构）
//
// 渲染完全复用粒子系统的 3D模型显示架构（风主令#11009/#11010）:
//   consumeScene:  FbxSceneData → 材质分组 + 相机取景(全局归一化域)
//   注入(主线程): register_type(静态mesh域, hidden) + 全局归一化多变体
//                 顶点流(commitFbxVariants) + 材质贴图(atlas槽: 有贴图直传/
//                 纯色材质1x1 baseColor) + setMeshDepthMode(1)真深度遮挡
//                 + 隐形emitter(emitRate=0, 光照/PBR参数载体)
//   显示:         钉住粒子(snapshotBatch: 每材质组1粒子, pin=1,
//                  fx=(yaw,pitch)轨道姿态 — VS beh17分支Ry·Rx旋转);
//                  渲染走 vs/fs_particle_mesh 粒子管线(与鱼/鸟/扩展模型
//                  同一条链), 粒子RT直通叠加在黑底图上。
//   背景:         1x1 clearColor 纹理当图片(viewer.textureId)。
// 骨骼动画在 GPU 上播放; 本文件只提交绑定空间顶点、权重和时钟。
// 原gpuscene查看器渲染管线(主设备直渲/adopt/帧双缓冲/PBO回读)已删除;
// 文件尾部保留缩略图/离屏渲染(worker路径, 与查看器显示解耦)。
// ============================================================================
#include "fbx_player.h"

#include "fbx_model.h"
#include "fbx_render.h"
#include "log.h"

// #2517: 无GPU(纯软件适配器/WARP)环境判定 — 查看器切轻量离屏渲染路径依据
// (GL参考实现无此层, 编译期隔离)
#ifdef FCC_USE_DX11
#include "dx11_context.h"
#endif

#include "particle/particle_mesh.h"       // buildFbxVariants域/commitFbxVariants
#include "particle/particle_registry.h"   // registerType/setMeshDepthMode
#include "particle/particle_system.h"     // g_particleSystem
#include "particle/particle_textures.h"   // g_particleTextures/setSlotFromRGBA
#include "particle/particle_ui.h"         // particleRouteActive

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // Sleep（同步load轮询）
#endif

#include "gpu_scene/gpu_scene.h"   // (#2517) WARP查看器离屏PBR渲染(轻量管线)

// DX纹理桥（render_backend_dx11.cpp公共层 — 黑底图1x1纹理创建/注销）
#ifdef FCC_USE_DX11
extern "C" uint32_t dx11CreateTexture(const uint8_t* rgba, int w, int h);
extern "C" void dx11UpdateTexture(uint32_t handle, const uint8_t* rgba, int w,
                                  int h);
extern "C" void dx11DestroyTexture(uint32_t h);
#endif

// ============================================================================
// 查看器专用类型名（registry register_type 按名复活/复用槽段）
// ============================================================================
static const char* kViewerTypeName = "3D模型查看器";
// 查看器粒子标签（killTagged 清场匹配; 固定值 — snapshotBatch清+写原子）
static constexpr uint32_t kViewerTag = 0x3D4D4F44u;   // "3DMO"

// ============================================================================
// (#2517) WARP低性能机查看器渲染作业状态 — gpu_scene worker线程(servicePost)
// 与主线程共享。任务只持有本状态(不碰 Impl), player 销毁/换代后结果按 gen
// 丢弃, 无悬空。
// 背景(实测 2026-10-30 win10 WARP VM): 粒子管线在 WARP 上首帧 mesh draw 的
// DXBC→x86 JIT 需 15.4s(fs/vs_particle_mesh 内联全部type模块), 且 JIT 无
// 跨device/跨进程缓存(独立device预热实测无效) — 巨型shader是WARP天敌;
// 而 gpu_scene 的 vs/fs_scene_mesh 轻量PBR管线在 WARP 上 build16ms/draw15ms
// 且与真GPU输出逐像素一致(0.1%舍入差), 故WARP查看器改用该管线出帧,
// 像素上传为查看器纹理(ImGui直接显示), 完全绕开粒子编译/JIT。
// ============================================================================
struct FbxWarpRender {
  std::mutex m;
  uint64_t gen = 0;                  // 会话代号: 换代后旧在飞结果丢弃
  bool busy = false;                 // worker渲染中(主线程据此节流, 不排队)
  // 结果槽(worker写, 主线程update消费)
  std::vector<uint32_t> pix;         // W*H ARGB(=RGBA字节序)
  int pw = 0, ph = 0;
  bool ready = false;
  gpuscene::OrbitCamera fitCam;      // camAuto fit结果(首帧算一次→后续相对增量)
  bool fitValid = false;
  double costMs = 0;                 // 最近一帧渲染耗时(诊断)
};

// worker侧离屏渲染(定义见文件尾部; servicePost任务内调用 — 不嵌套投递)
namespace fbxwarp {
bool render(const fbx::FbxSceneData& s, int meshIdx, int clipIdx, double time,
            const gpuscene::OrbitCamera& cam, bool camAuto,
            const gpuscene::PbrParams& pbr, uint32_t clearColorArgb, int outW,
            int outH, uint32_t* outPixels, gpuscene::OrbitCamera* camOut,
            bool useMainDev = false,
            gpuscene::SceneGpu** persist = nullptr);   // (#2665) persist复用
}

struct FbxPlayer::Impl {
  // ---- 异步加载状态机（语义与旧版一致）----
  std::atomic<bool> loading{false};
  std::atomic<bool> abortFlag{false};
  std::atomic<bool> done{false};
  std::atomic<bool> loadOk{false};
  // 加载世代闩锁 — unload/abortLoad/新loadAsync均++loadGen, 在飞工作线程
  // 发布/退出store前在pubMtx临界区内校验世代, 已换代则静默自弃。
  std::atomic<uint64_t> loadGen{0};
  std::mutex pubMtx;          // 串行化 scene发布 与 loadGen换代
  std::string pendingPath;
  // #2517: 最近一次加载失败原因(空=无) — 无GPU(软件渲染)环境拒绝加载时给
  // UI层用户可见提示(解析器失败原因同源)
  std::string loadError;
  mutable std::mutex errMtx;
  void setLoadError(const std::string& e) {
    std::lock_guard<std::mutex> lk(errMtx);
    loadError = e;
  }
  std::string loadErrorSnapshot() const {
    std::lock_guard<std::mutex> lk(errMtx);
    return loadError;
  }

  // (#2517) shared_ptr: WARP离屏渲染任务需在 unload/换代后仍保活场景读访问
  std::shared_ptr<fbx::FbxSceneData> scene;
  std::string loadedPath;


  // ---- (#2517) WARP查看器: gpu_scene轻量PBR离屏渲染(替代粒子管线) ----
  bool warpScene = false;                       // 本会话走WARP离屏渲染
  std::shared_ptr<FbxWarpRender> warp;          // 作业状态(任务保活)
  int warpW = 0, warpH = 0;                     // 渲染尺寸(纹理尺寸=显示逻辑尺寸)
  uint32_t warpTexW = 0, warpTexH = 0;          // bgTex当前内容尺寸
  // 上次提交签名(相机/时间/尺寸) — 变化才重渲
  fbxr::Camera warpSigCam;
  double warpSigTime = -1.0;
  int warpSigClip = -2;
  // (#2665) WARP动画渲染节流+失败退避 — 每帧渲染走 fbxwarp::render 全周期
  // (make_unique SceneGpu+build顶点/StructuredBuffer churn+drawFrame WARP CPU
  // 软光栅+destroy), 动画播放时30ms/帧无限循环(xin实测birds.glb 14s资源耗尽
  // 进程死亡)。限20fps(动画时钟仍真实推进, 帧率低时间正确); 渲染失败(shader
  // 编译期ok=0)指数退避250ms→500ms, 防编译窗口期重试风暴。
  ULONGLONG warpLastSubmitT = 0;
  int warpFailStreak = 0;
  // (#2665) persist复用实例 — render首次build后移交持有, 逐帧drawFrame复用;
  // scene换代(unload/load新模型)时释放重建。消除每帧build+destroy的D3D churn。
  gpuscene::SceneGpu* warpGpu = nullptr;
  std::shared_ptr<fbx::FbxSceneData> warpGpuScene;

  // ---- 播放状态 ----
  double time = 0;
  bool paused = false;
  double speed = 1.0;
  bool loop = true;
  int curAnim = -1;
  bool gpuSkin = false;

  // ---- 粒子注入 ----
  bool injected = false;        // 注入完成(粒子在场, 背景图就绪)
  bool injectQueued = false;    // 待注入(scene就绪, 等粒子系统init)
  bool relayoutWait = false;    // 贴图relayout挂起 → 下帧重试注入
  int ptype = -1;               // 查看器动态类型id
  int texBase = -1;             // 贴图槽段基址
  int emitId = -1;              // 隐形emitter id(光照参数载体)
  // 材质组（按材质内容签名分组: 贴图+baseColor+uvXf — glb/gltf加载器每
  // prim独立材质条目(material索引≠材质种类), 同签名mesh合组共用变体;
  // 变体号=组序）
  struct MatGroup {
    float baseColor[4] = {0.8f, 0.8f, 0.8f, 1.0f};
    int tex = -1;                 // 场景贴图表索引
    bool hasUvXf = false;
    float uvXf[6] = {1, 0, 0, 0, 1, 0};
    int texIdx = -1;              // atlas槽(注入后填)
    float alpha = 1.0f;
  };
  std::vector<MatGroup> groups;
  std::vector<int> meshToGroup;   // 每mesh归属组号(-1=空几何未入组)
  // 全局归一化域（mesh构建基准 — 各材质组共用, 保证拼装对齐）
  fbxm::Vec3 normCenter{0, 0, 0};
  float normScale = 1.0f;       // 归一化系数(世界→[-0.5,0.5]域)
  float spanX = 1, spanY = 1, spanZ = 1;   // 归一化域各轴跨度

  // ---- 相机 ----
  fbxr::Camera cam;
  bool keyMove[4] = {false, false, false, false}; // WASD 持续移动状态
  bool autoRotate = true;
  bool needResend = false;      // 姿态/位置变化 → 重发粒子
  int lastRotStep = -1;         // 自动旋转2°步进节流(30fps等效)

  // ---- 背景/显示 ----
  uint32_t bgTex = 0;           // 1x1 clearColor 纹理(归player注销)
  uint32_t clearColor = 0xFF000000u;
  int aaScale = 1;              // #2055面板AA超采样倍率(1=关/2/4) — 通知粒子系统(Pass1a0S消费)
  int W = 1920, H = 1080;       // 黑底图逻辑尺寸(16:9)
  bool bgDirty = false;         // 背景纹理待重建(update返回true消费)

  // ---- PBR（映射隐形emitter: 光源角/强度/环境光系数/各向异性/法线）----
  fbxr::RenderPbrParams pbr;
  // 色度键参数 + UV集（load 线程读取/主线程写入 → 互斥保护）
  std::mutex ckMtx;
  fbx::FbxTextureKeyParams texKeys;
  int uvSetIdx = -1;
  fbx::FbxTextureKeyParams texKeysCopy() {
    std::lock_guard<std::mutex> lk(ckMtx);
    return texKeys;
  }
  void texKeysKeep(fbx::FbxTextureKeyParams p, int uvSet) {
    std::lock_guard<std::mutex> lk(ckMtx);
    texKeys = p;
    uvSetIdx = uvSet;
  }

  void stopWorker() {
    // 非阻塞中止 — pubMtx内++loadGen令在飞job发布自弃; abortFlag粘滞到
    // 下次loadAsync复位。
    {
      std::lock_guard<std::mutex> lk(pubMtx);
      ++loadGen;
    }
    abortFlag.store(true);
    loading.store(false);
    done.store(false);
    pendingPath.clear();
  }

  // ---- 黑底纹理（1x1 clearColor; 首次创建置bgDirty供update上报, 此后原地更新内容）----
  // #2343: 亮度/clearColor调节每tick调用 — 若销毁重建texture则textureId变化
  // →布料全图rebuild风暴=调节时疯狂闪烁根因. 同ID原地UpdateTexture内容,
  // textureId不变→不触发rebuild(与hi-res内容替换同源语义).
  void rebuildBgTex() {
#ifdef FCC_USE_DX11
    uint32_t px = clearColor;
    uint8_t rgba[4] = {(uint8_t)(px & 0xFF), (uint8_t)((px >> 8) & 0xFF),
                       (uint8_t)((px >> 16) & 0xFF), 0xFF};
    if (bgTex) {
      dx11UpdateTexture(bgTex, rgba, 1, 1);   // 原地更新, ID不变
      return;
    }
    uint32_t nt = dx11CreateTexture(rgba, 1, 1);
    if (!nt) return;
    bgTex = nt;
    bgDirty = true;
#endif
  }

  // ---- (#2517) WARP查看器: 相机fit快照(worker写/主线程读, 锁内) ----
  gpuscene::OrbitCamera warpFitSnapshot(bool& valid) {
    gpuscene::OrbitCamera c{};
    valid = false;
    if (!warp) return c;
    std::lock_guard<std::mutex> lk(warp->m);
    valid = warp->fitValid;
    c = warp->fitCam;
    return c;
  }

  // ---- (#2517) WARP查看器: 渲染一帧离屏画面(主线程同步; 主设备) ----
  // 签名门控(相机/动画时钟未变=零开销); 像素由 warpConsume 上传为查看器纹理。
  void warpSubmit(bool force) {
#ifdef FCC_USE_DX11
    if (!warpScene || !scene || !warp) return;
    if (warpW < 8 || warpH < 8) return;
    // (#2665) 节流+失败退避(见字段注释) — force(手动操作/参数变更)不受限
    const ULONGLONG nowT = GetTickCount64();
    const int fs = std::min(warpFailStreak, 4);   // 封顶防溢出
    const ULONGLONG minGap = fs > 0 ? (ULONGLONG)(250 * fs) : 50;
    if (!force && nowT - warpLastSubmitT < minGap) return;
    warpLastSubmitT = nowT;
    const int clip = (curAnim >= 0 && curAnim < (int)scene->animations.size())
                         ? curAnim
                         : -1;
    const double t = clip >= 0 ? time : 0.0;
    if (!force && warpSigClip == clip && warpSigTime == t &&
        warpSigCam.yaw == cam.yaw && warpSigCam.pitch == cam.pitch &&
        warpSigCam.dist == cam.dist &&
        warpSigCam.target[0] == cam.target[0] &&
        warpSigCam.target[1] == cam.target[1] &&
        warpSigCam.target[2] == cam.target[2]) {
      return;
    }
    {
      std::lock_guard<std::mutex> lk(warp->m);
      if (warp->busy) return;   // 渲染中不排队, 下帧签名再现即渲
      warp->busy = true;
    }
    warpSigCam = cam;
    warpSigTime = t;
    warpSigClip = clip;
    bool fitValid = false;
    gpuscene::OrbitCamera oc = warpFitSnapshot(fitValid);
    if (fitValid) {   // fit后: 渲染相机=fit基座(target/dist/fov) + 查看器增量
      oc.yaw = cam.yaw;
      oc.pitch = cam.pitch;
      oc.dist *= cam.dist;
      const float k = oc.dist * 0.5f;   // WASD平移: 归一化增量→世界偏移
      oc.target[0] += cam.target[0] * k;
      oc.target[1] += cam.target[1] * k;
      oc.target[2] += cam.target[2] * k;
    }   // 否则 camAuto=true: 渲染端按场景包围体自行取景(首帧)
    const gpuscene::PbrParams cp = pbr;
    const int oW = warpW, oH = warpH;
    const uint32_t clear = clearColor;
    std::shared_ptr<FbxWarpRender> st = warp;
    const uint64_t gen = st->gen;
    // (#2517) WARP: 主设备 + 主线程同步渲染。WARP软件光栅器是单一执行引擎,
    // 第二个device并发执行会让引擎互锁(实测: worker 的 drawFrame 2.5 分钟不
    // 返回 + 主线程 present 被拖死 17s); 主设备单线程顺序执行零竞争。
    // 签名门控保证无变化不重渲; 自动旋转/动画播放开启时每帧渲染(风主令: 低性能机无限制)。
    std::vector<uint32_t> px((size_t)oW * oH);
    gpuscene::OrbitCamera camOut;
    const ULONGLONG t0 = GetTickCount64();
    // (#2665) persist实例换代: scene换代(新load/unload)时销毁重建
    if (warpGpu && warpGpuScene != scene) {
      delete warpGpu;
      warpGpu = nullptr;
      warpGpuScene.reset();
    }
    const bool ok = fbxwarp::render(*scene, -1, clip, t, oc, !fitValid, cp, clear,
                                    oW, oH, px.data(), &camOut,
                                    /*useMainDev=*/true, &warpGpu);
    if (warpGpu && !warpGpuScene) warpGpuScene = scene;   // 首次build后记scene
    const double ms = (double)(GetTickCount64() - t0);
    if (!ok)
      ++warpFailStreak;   // (#2665) 失败连击→下次提交退避250ms起
    else
      warpFailStreak = 0;
    {
      std::lock_guard<std::mutex> lk(st->m);
      st->busy = false;
      if (st->gen == gen && ok) {
        st->pix = std::move(px);
        st->pw = oW;
        st->ph = oH;
        st->ready = true;
        st->costMs = ms;
        if (!fitValid) {
          st->fitCam = camOut;
          st->fitValid = true;
        }
      }
    }
    static int s_warpLogN = 0;
    if (s_warpLogN < 6 || ms > 500.0) {
      ++s_warpLogN;
      dbgPrint("[fbx] WARP离屏渲染: %dx%d %.0fms ok=%d\n", oW, oH, ms,
               ok ? 1 : 0);
    }
#endif
  }

  // ---- (#2517) 消费worker结果 → 背景纹理(内容=模型画面) ----
  bool warpConsume() {
    if (!warp) return false;
    std::vector<uint32_t> px;
    int w = 0, h = 0;
    double ms = 0;
    {
      std::lock_guard<std::mutex> lk(warp->m);
      if (!warp->ready) return false;
      px.swap(warp->pix);
      w = warp->pw;
      h = warp->ph;
      ms = warp->costMs;
      warp->ready = false;
    }
    if (w <= 0 || h <= 0 || px.size() < (size_t)w * (size_t)h) return false;
#ifdef FCC_USE_DX11
    const uint8_t* rgba = (const uint8_t*)px.data();
    if (bgTex && warpTexW == (uint32_t)w && warpTexH == (uint32_t)h) {
      dx11UpdateTexture(bgTex, rgba, w, h);   // 同ID原地更新(纹理ID稳定)
    } else {
      if (bgTex) dx11DestroyTexture(bgTex);
      bgTex = dx11CreateTexture(rgba, w, h);
      warpTexW = (uint32_t)w;
      warpTexH = (uint32_t)h;
    }
#endif
    static int s_consumeLogN = 0;
    if (s_consumeLogN < 5 || ms > 200.0) {
      if (s_consumeLogN < 5) ++s_consumeLogN;
      dbgPrint("[fbx] WARP离屏帧: %dx%d 渲染%.0fms tex=%u\n", w, h, ms, bgTex);
    }
    bgDirty = bgTex != 0;
    return bgDirty;
  }

  // ------------------------------------------------------------------
  // 相机取景（全局归一化域; 与旧版AABB双拟合+1.18余量同构 — 正交显示下
  // dist仅作缩放比例基准: size = fitSize × fitDist/dist, fitDist≡1）
  // ------------------------------------------------------------------
  void fitCamera() {
    // 有动画时用加载器的 bind 蒙皮 AABB。逐顶点乘 geometryToWorld
    // 对带权重的 FBX 不是蒙皮位置。
    float bxn = 1e30f, byn = 1e30f, bzn = 1e30f;
    float bxx = -1e30f, byx = -1e30f, bzx = -1e30f;
    bool any = false;
    if (!scene->animations.empty()) {
      bxn = scene->boundsMin.x; byn = scene->boundsMin.y; bzn = scene->boundsMin.z;
      bxx = scene->boundsMax.x; byx = scene->boundsMax.y; bzx = scene->boundsMax.z;
      float span = std::max({bxx - bxn, byx - byn, bzx - bzn, 0.f});
      any = span > 1e-5f;
    }
    if (!any) {
      bxn = 1e30f; byn = 1e30f; bzn = 1e30f;
      bxx = -1e30f; byx = -1e30f; bzx = -1e30f;
      for (const auto& m : scene->meshes) {
      if (m.vertexCount == 0 || m.px.empty()) continue;
      const size_t n = std::min<size_t>(m.vertexCount, m.px.size());
      const size_t stride = std::max<size_t>(n / 16384, 1);
      for (size_t v = 0; v < n; v += stride) {
        fbxm::Vec3 p = fbxm::mat4TransformPoint(
            m.geometryToWorld, {m.px[v], m.py[v], m.pz[v]});
        bxn = std::min(bxn, p.x); bxx = std::max(bxx, p.x);
        byn = std::min(byn, p.y); byx = std::max(byx, p.y);
        bzn = std::min(bzn, p.z); bzx = std::max(bzx, p.z);
        any = true;
      }
    }
    }
    if (!any) {  // 退化: 无几何
      normCenter = {0, 0, 0}; normScale = 1;
      spanX = spanY = spanZ = 1;
    } else {
      normCenter = {0.5f * (bxn + bxx), 0.5f * (byn + byx), 0.5f * (bzn + bzx)};
      spanX = std::max(bxx - bxn, 1e-6f);
      spanY = std::max(byx - byn, 1e-6f);
      spanZ = std::max(bzx - bzn, 1e-6f);
      normScale = 1.0f / std::max({spanX, spanY, spanZ});
      spanX *= normScale; spanY *= normScale; spanZ *= normScale;
    }
    cam.target[0] = cam.target[1] = cam.target[2] = 0;
    cam.dist = 1.0f;
    cam.yaw = 0.7f;
    cam.pitch = 0.32f;
    // 渲染逻辑尺寸: 按三角形数降档(黑底图仅1x1 — 纯逻辑尺寸)
    if (scene->totalTriangles > 1000000) { W = 960; H = 540; }
    else if (scene->totalTriangles > 300000) { W = 1280; H = 720; }
    else { W = 1920; H = 1080; }
  }

  // ------------------------------------------------------------------
  // 取景尺寸（世界px — 图片内容矩形; 无效时退避重试）
  // ------------------------------------------------------------------
  bool fitSize(float& out) const {
    float iw = 0, ih = 0;
    if (particles::g_particleSystem) {
      const float* r = particles::g_particleSystem->imgContentRect();
      if (r[2] > 1 && r[3] > 1) { iw = r[2]; ih = r[3]; }
    }
    if (iw <= 1 || ih <= 1) { iw = 1777; ih = 1000; }   // 未就绪近似
    const float maxW = std::max({spanX, spanZ, 1e-6f});
    const float sz = std::min(0.88f * iw / maxW, 0.88f * ih / std::max(spanY, 1e-6f));
    out = std::max(sz, 1.0f);
    return true;
  }

  // ------------------------------------------------------------------
  // 粒子系统就绪（init完成+owner路由激活 — 未就绪时update下帧重试）
  // ------------------------------------------------------------------
  static bool particlesReady() {
    bool r = particles::g_particleSystem && particles::g_particleMeshes &&
             particles::g_particleTextures &&
             particles::particleRouteActive();
    // (#2517诊断) 就绪态翻转追踪 — 初始注入时机定位
    static int s_last = -1;
    int v = r ? 1 : 0;
    if (v != s_last) {
      s_last = v;
      dbgPrint("[fbx] particlesReady=%d (sys=%d mesh=%d tex=%d route=%d)\n", v,
               particles::g_particleSystem ? 1 : 0,
               particles::g_particleMeshes ? 1 : 0,
               particles::g_particleTextures ? 1 : 0,
               particles::particleRouteActive() ? 1 : 0);
    }
    return r;
  }

  // ------------------------------------------------------------------
  // 注入: 类型注册 + mesh构建 + 贴图 + 深度模式 + 隐形emitter + 首批粒子
  // （主线程=owner直调; relayout挂起返回false → update下帧重试）
  // ------------------------------------------------------------------
  bool injectParticles() {
    auto& reg = particles::ParticleRegistry::instance();
    // 1) 类型注册（同名复活: 容量不同自动重分配槽段; hidden不进面板）
    std::string err;
    int variants = std::max<int>((int)groups.size(), 1);
    int type = reg.registerType(kViewerTypeName,
                                particles::kBehaviorStaticMesh,
                                variants, -1, err);
    if (type < 0) {
      dbgPrint("[fbx] 查看器类型注册失败: %s\n", err.c_str());
      return false;
    }
    reg.setTypeHidden(type, true);
    ptype = type;
    {
      const particles::TypeMeta* m = reg.getTypeMeta(type);
      if (!m) return false;
      texBase = m->texBase;
    }
    // 1.5) 变体注册(defineVariant — GPU uTypeVariantCount门控数据源:
    // getVariantNames只数slot≥0的变体, 仅registerType=容量占位域0
    // → cs_emit/cs_lua_spawn拒生=粒子永不出。每材质组一变体, 槽段内
    // 按组序寻址(slot=texBase+gi, 与贴图variantAtlasSlot同式))
    for (size_t gi = 0; gi < groups.size(); ++gi) {
      char vn[32];
      snprintf(vn, sizeof(vn), "材质组%zu", gi);
      if (reg.defineVariant(type, texBase + (int)gi, vn, vn, vn, {}) < 0)
        return false;
    }
    particles::publishGpuSkin(ptype, nullptr, nullptr, false);
    gpuSkin = false;

    // 1.8) 贴图槽尺寸批量预声明+同帧relayout — 全组declare完(排队幂等
    //      去重: relayoutPending_为bool)后立即同步落定布局, mesh构建/上传
    //      同帧一次完成。旧逻辑逐组declare+遇pending即return → N组=N帧全
    //      图集relayout串行(glb 10材质组实测1.7s), 且每帧重试全量重建顶点流。
    {
      auto* ptexPre = particles::g_particleTextures;
      for (size_t gi = 0; gi < groups.size(); ++gi) {
        const MatGroup& grp = groups[gi];
        const fbx::FbxTexture* tex =
            grp.tex >= 0 && grp.tex < (int)scene->textures.size()
                ? &scene->textures[grp.tex] : nullptr;
        int w = 1, h = 1;   // 纯色材质=1x1槽, 与下方上传循环同源
        if (tex && tex->w > 0 && tex->h > 0 && !tex->rgba.empty()) {
          w = tex->w; h = tex->h;
        }
        int slot = particles::variantAtlasSlot(texBase, (int)gi);
        int sw = 0, sh = 0;
        ptexPre->getSlotDim(slot, sw, sh);
        if (sw > 0 && sh > 0 && (w != sw || h != sh)) {
          // #2572R2: name键声明(查看器动态类型) — segOffset=段内组号gi
          ptexPre->declareDynSlotDims(reg.typeName(ptype), (int)gi, 1, w, h);
        }
      }
      // 声明已全部落盘 — 同帧同步执行relayout(owner主线程合法, 幂等),
      // 布局立即就位, 下方mesh构建/上传同帧完成; 不跨帧等flush(启动收尾
      // stage泵的帧不走flushPendingUploads, 跨帧实测拖~300ms)。
      ptexPre->flushRelayoutNow();
    }

    particles::GpuSkinAsset skinAsset;
    float skinRoot[16];
    bool useSkin = false;
    const int skinNodes = (int)scene->nodes.size();
    if (!scene->animations.empty() &&
        particles::buildGpuSkinAsset(*scene, skinAsset)) {
      particles::skinRootFromBounds(normCenter.x, normCenter.y, normCenter.z,
                                    normScale, 0, false, skinRoot);
      useSkin = true;
    }

    // 2) mesh构建: 材质组 → 全局归一化多变体顶点流(uvRaw — 原生UV透传)
    std::vector<particles::FbxMeshVarResult> builds;
    if (!groups.empty()) {
      builds.reserve(groups.size());
      const fbx::FbxSceneData& s = *scene;
      for (size_t gi = 0; gi < groups.size(); ++gi) {
        builds.push_back({});
        particles::FbxMeshVarResult& vo = builds.back();
        vo.variant = (int)gi;
        vo.uvRaw = true;
        const MatGroup& grp = groups[gi];
        for (size_t mi = 0; mi < s.meshes.size(); ++mi) {
          const auto& m = s.meshes[mi];
          if (mi >= meshToGroup.size() || meshToGroup[mi] != (int)gi ||
              m.px.empty())
            continue;
          const size_t nTris = m.vertexCount / 3;
          for (size_t t = 0; t < nTris; ++t) {
            for (int k = 0; k < 3; ++k) {
              size_t i = t * 3 + k;
              float px, py, pz, nx, ny, nz;
              uint16_t bi[4] = {};
              float bw[4] = {};
              if (useSkin) {
                px = m.px[i]; py = m.py[i]; pz = m.pz[i];
                nx = m.nx.empty() ? 0.f : m.nx[i];
                ny = m.ny.empty() ? 0.f : m.ny[i];
                nz = m.nz.empty() ? 1.f : m.nz[i];
                bool weighted = m.skinned && !m.boneIdx.empty() &&
                                m.boneIdx.size() >= (i + 1) * 4 &&
                                m.boneW.size() >= (i + 1) * 4;
                float wsum = 0;
                if (weighted) {
                  for (int b = 0; b < 4; ++b) {
                    bi[b] = m.boneIdx[i * 4 + b];
                    bw[b] = m.boneW[i * 4 + b];
                    wsum += bw[b];
                  }
                }
                if (!weighted || wsum < 1e-6f) {
                  bi[0] = (uint16_t)(skinNodes + (int)mi);
                  bi[1] = bi[2] = bi[3] = 0;
                  bw[0] = 1.f; bw[1] = bw[2] = bw[3] = 0.f;
                }
              } else {
                fbxm::Vec3 p = fbxm::mat4TransformPoint(
                    m.geometryToWorld, {m.px[i], m.py[i], m.pz[i]});
                fbxm::Vec3 nn = fbxm::mat4TransformDir(
                    m.geometryToWorld,
                    {m.nx.empty() ? 0.f : m.nx[i],
                     m.ny.empty() ? 0.f : m.ny[i],
                     m.nz.empty() ? 1.f : m.nz[i]});
                px = (p.x - normCenter.x) * normScale;
                py = (p.y - normCenter.y) * normScale;
                pz = (p.z - normCenter.z) * normScale;
                nx = nn.x; ny = nn.y; nz = nn.z;
              }
              float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
              if (nl > 1e-9f) { nx /= nl; ny /= nl; nz /= nl; }
              // KHR_texture_transform: 采样前UV仿射(材质uvXf, 组内一致)
              float uu = m.u.empty() ? 0.f : m.u[i];
              float vv = m.v.empty() ? 0.f : m.v[i];
              if (grp.tex < 0) {
                // 纯色 1x1 槽。模型 UV 常为常量 (0,1)，落在纹素边界=采到槽外黑边。
                uu = 0.5f;
                vv = 0.5f;
              } else if (grp.hasUvXf) {
                float nu = grp.uvXf[0] * uu + grp.uvXf[1] * vv + grp.uvXf[2];
                vv = grp.uvXf[3] * uu + grp.uvXf[4] * vv + grp.uvXf[5];
                uu = nu;
              }
              particles::MeshVertex mv;
              mv.x = px; mv.y = py; mv.z = pz;
              mv.u = uu; mv.v = vv;
              mv.nx = nx; mv.ny = ny; mv.nz = nz;
              vo.verts.push_back(mv);
              if (useSkin) {
                for (int b = 0; b < 4; ++b) {
                  vo.skinIdx.push_back(bi[b]);
                  vo.skinW.push_back(bw[b]);
                }
              }
            }
          }
        }
        if (vo.verts.empty()) return false;   // 空组防御
        if (vo.verts.size() >= (1u << 20)) return false;

      }
    }
    if (!particles::commitFbxVariants(ptype, builds)) return false;

    // 3) 深度模式: 不透明真深度通道(材质组间像素级正确遮挡)
    reg.setMeshDepthMode(ptype, 1);

    // 4) 贴图: 有贴图→mip0直传; 纯色材质→1x1 baseColor; relayout挂起重试
    auto* ptex = particles::g_particleTextures;
    for (size_t gi = 0; gi < groups.size(); ++gi) {
      const MatGroup& grp = groups[gi];
      const fbx::FbxTexture* tex =
          grp.tex >= 0 && grp.tex < (int)scene->textures.size()
              ? &scene->textures[grp.tex] : nullptr;
      int slot = particles::variantAtlasSlot(texBase, (int)gi);
      int w = 1, h = 1;
      std::vector<uint32_t> px;
      if (tex && tex->w > 0 && tex->h > 0 && !tex->rgba.empty()) {
        w = tex->w; h = tex->h;
        px.assign(tex->rgba.begin(),
                  tex->rgba.begin() + (size_t)w * (size_t)h);
      } else {
        // 纯色材质 → 1x1 baseColor（材质因子语义）
        float bc[4] = {0.8f, 0.8f, 0.8f, 1.0f};
        memcpy(bc, grp.baseColor, sizeof(bc));
        uint32_t r8 = (uint32_t)fbxm::clampf(bc[0], 0.f, 1.f) * 255 + 0.5f;
        uint32_t g8 = (uint32_t)fbxm::clampf(bc[1], 0.f, 1.f) * 255 + 0.5f;
        uint32_t b8 = (uint32_t)fbxm::clampf(bc[2], 0.f, 1.f) * 255 + 0.5f;
        px.push_back(r8 | (g8 << 8) | (b8 << 16) | 0xFF000000u);
      }
      // 槽尺寸已在1.8)批量预声明就位(同帧或relayout完成后的重试帧);
      // 个别declare未生效的边界(如槽未注册)由setSlotFromRGBA内部
      // box-filter适配当前槽尺寸兜底, 不会失败。
      if (!ptex->setSlotFromRGBA(slot, (const uint8_t*)px.data(), w, h)) {
        dbgPrint("[fbx] 查看器贴图上传失败: 组%zu %dx%d\n", gi, w, h);
        return false;
      }
      groups[gi].texIdx = slot;
    }
    // atlas槽UV+页号推送(与set_texture_fbx同源 — 槽rect对渲染可见)
    {
      auto* pt = particles::g_particleTextures;
      int cnt = pt->getAtlasCount();
      if (particles::g_particleSystem) {
        particles::g_particleSystem->setAtlasUVs(pt->getAtlasUVs(), cnt);
        particles::g_particleSystem->setAtlasPages(pt->getAtlasPages(), cnt);
      }
      if (particles::g_particleSystemFS) {
        particles::g_particleSystemFS->setAtlasUVs(pt->getAtlasUVs(), cnt);
        particles::g_particleSystemFS->setAtlasPages(pt->getAtlasPages(), cnt);
      }
    }

    // 5) 隐形emitter(emitRate=0 — 光照/PBR参数载体; 粒子归属读取vEmLight)
    if (emitId < 0 ||
        emitId >= (int)particles::g_particleSystem->getEmitterCount()) {
      particles::EmitterConfig ec;
      ec.type = ptype;
      ec.emitRate = 0;
      ec.maxParticles = (int)groups.size();
      applyPbrToEmitter(ec);
      emitId = particles::g_particleSystem->addEmitter(ec);
    }

    // 6) 首批钉住粒子
    if (useSkin) {
      particles::publishGpuSkin(ptype, &skinAsset, skinRoot, false);
      int clip = curAnim >= 0 ? curAnim : 0;
      particles::publishGpuSkinTime(ptype, clip, (float)time, loop);
      gpuSkin = true;
    }
    resendParticles(true);
    injected = true;
    // (#2517诊断) 注入完成锚点 — 与spawnDiag成对核对初始批去向
    dbgPrint("[fbx] 查看器注入完成: type=%d groups=%zu solid=%zu emitId=%d\n",
             ptype, groups.size(),
             (size_t)std::count_if(groups.begin(), groups.end(),
                                   [](const MatGroup& g) { return g.tex < 0; }),
             emitId);
    if (!bgTex) rebuildBgTex();
    return true;
  }

  // PBR参数 → emitter光照字段（vEmLight/typeLight双通道消费）
  void applyPbrToEmitter(particles::EmitterConfig& ec) {
    ec.lightDirRoll = pbr.lightRoll;
    ec.lightDirPitch = pbr.lightPitch;
    ec.lightDirStr = pbr.lightStr;
    ec.envAmbientCoef = pbr.envAmbientCoef;
    ec.anisoR = pbr.anisoColor[0];
    ec.anisoG = pbr.anisoColor[1];
    ec.anisoB = pbr.anisoColor[2];
    ec.anisoStrength = pbr.anisoStrength;
    ec.normalMapEnabled = pbr.useNormalMap != 0;
    ec.normalStrength = pbr.normalStrength;
  }
  void syncPbrEmitter() {
    if (emitId < 0 || !particles::g_particleSystem ||
        emitId >= (int)particles::g_particleSystem->getEmitterCount())
      return;
    particles::EmitterConfig& ec =
        particles::g_particleSystem->getEmitter(emitId);
    applyPbrToEmitter(ec);
  }

  // ------------------------------------------------------------------
  // 重发钉住粒子（snapshotBatch清+写原子 — 相机/姿态变化零kill零残留）
  // fx=(yaw,pitch): VS beh17分支Ry·Rx轨道旋转
  // ------------------------------------------------------------------
  void resendParticles(bool first) {
    if (ptype < 0 || groups.empty() || !particles::g_particleSystem) return;
    float size;
    if (!fitSize(size)) return;
    size *= 1.0f / std::max(cam.dist, 0.02f);   // dist=1基准 → 拉远缩小
    // target(归一化域) → 世界px偏移: 模型点target显示于屏心
    const float offX = -cam.target[0] * size;
    const float offY = -cam.target[1] * size;
    std::vector<float> items;
    items.reserve(groups.size() * 20);
    for (size_t gi = 0; gi < groups.size(); ++gi) {
      float a = groups[gi].alpha;
      // 纯色材质：extra2.z = RGB8 打包，extra2.w = 1。网格着色直接拿它当反照率。
      float packed = 0.f, solid = 0.f;
      if (groups[gi].tex < 0) {
        const float* bc = groups[gi].baseColor;
        uint32_t r8 = (uint32_t)(fbxm::clampf(bc[0], 0.f, 1.f) * 255.f + 0.5f);
        uint32_t g8 = (uint32_t)(fbxm::clampf(bc[1], 0.f, 1.f) * 255.f + 0.5f);
        uint32_t b8 = (uint32_t)(fbxm::clampf(bc[2], 0.f, 1.f) * 255.f + 0.5f);
        packed = (float)(r8 | (g8 << 8) | (b8 << 16));
        solid = 1.f;
      }
      // 20f/项: pos(xyz,size) vel(0,0,0,life) misc(type,variant,emitter,tag)
      //         flags(pin,hue,light,alpha) fx(yaw,pitch,rgb,solid)
      float it[20] = {offX, offY, 0, size,
                      0, 0, 0, 1e9f,
                      (float)ptype, (float)gi, (float)emitId,
                      (float)kViewerTag,
                      1, -1, 1, a,
                      cam.yaw, cam.pitch, packed, solid};
      items.insert(items.end(), it, it + 20);
    }
    std::vector<int> clear{ptype};
    (void)first;
    particles::g_particleSystem->snapshotBatch(items, clear);
    lastRotStep = (int)(cam.yaw / fbxm::radians(2.0f));
  }

  // ---- 清场（杀钉住粒子; 类型/槽段复用 — 下次加载覆盖）----
  void killViewerParticles() {
    if (ptype >= 0 && particles::g_particleSystem)
      particles::g_particleSystem->killTagged(ptype, kViewerTag, 0xFFFFFFFFu);
  }

  // ------------------------------------------------------------------
  // 场景消费（主线程, done发布后）: 材质分组 + 相机取景 → 排队注入
  // ------------------------------------------------------------------
  void consumeScene() {
    time = 0;
    paused = false;
    loop = true;
    curAnim = scene->animations.empty() ? -1 : 0;
#ifdef FCC_USE_DX11
    if (warpScene) {
      // (#2517) WARP低性能机: 粒子管线首帧要付15s+的巨型shader WARP JIT
      // (无跨device/跨进程缓存), 改走 gpu_scene 轻量PBR离屏渲染(实测
      // build16ms/draw15ms, 与真GPU输出逐像素一致) — 完全不进粒子编译/JIT链。
      // 渲染尺寸=纹理=显示逻辑尺寸(1280x720, ImGui按窗口缩放); 相机/动画时钟
      // 变化由 update 的签名门控触发重渲(自动旋转/动画播放时每帧均变)。
      warpW = W = 1280;
      warpH = H = 720;
      warp = std::make_shared<FbxWarpRender>();
      warpTexW = warpTexH = 0;
      warpSigTime = -1.0;
      warpSigClip = -2;
      injected = false;
      injectQueued = false;
      relayoutWait = false;
      // fitCamera归位cam缩放基准(dist=1.0=fit基座/yaw/pitch默认) — warpSubmit
      // 第2帧起用fitCam基座×cam.dist, 漏调则cam.dist=结构初值3.0 → 画面×3缩小
      fitCamera();
      rebuildBgTex();     // 立即挂黑底(1x1) → UI/取景先就绪, 离屏帧到达即替换
      warpSubmit(true);   // 场景解析完即出首帧
      dbgPrint("[fbx] WARP查看器: gpu_scene轻量管线 %dx%d (静态/动画首帧)\n",
               warpW, warpH);
      return;
    }
#endif
    // 材质内容签名分组: glb/gltf每prim独立材质条目(material值=prim序),
    // 按内容(贴图+baseColor位+uvXf位)去重合组 — 鸽子glb 10材质→10组
    groups.clear();
    meshToGroup.assign(scene->meshes.size(), -1);
    {
      const int kMaxGroups = 64;   // 变体域256/atlas槽段预算内; 超出并入末组保几何完整
      std::map<std::vector<uint32_t>, int> sigMap;
      for (size_t mi = 0; mi < scene->meshes.size(); ++mi) {
        const auto& m = scene->meshes[mi];
        if (m.vertexCount == 0 || m.px.empty()) continue;
        const fbx::FbxMaterial* fm =
            m.material >= 0 && m.material < (int)scene->materials.size()
                ? &scene->materials[m.material] : nullptr;
        std::vector<uint32_t> sig;
        sig.push_back(fm ? (uint32_t)fm->texture : 0xFFFFFFFFu);
        uint32_t bits[4];
        if (fm) memcpy(bits, fm->baseColor, sizeof(bits));
        else {
          float d[4] = {0.8f, 0.8f, 0.8f, 1.0f};
          memcpy(bits, d, sizeof(bits));
        }
        sig.insert(sig.end(), bits, bits + 4);
        uint32_t xf[7];
        xf[0] = m.hasUvXf ? 1u : 0u;
        memcpy(xf + 1, m.uvXf, sizeof(float) * 6);
        sig.insert(sig.end(), xf, xf + 7);
        auto it = sigMap.find(sig);
        if (it == sigMap.end()) {
          if ((int)groups.size() >= kMaxGroups) {
            meshToGroup[mi] = kMaxGroups - 1;   // 组满: 并入末组(几何完整优先)
            continue;
          }
          MatGroup g;
          if (fm) {
            memcpy(g.baseColor, fm->baseColor, sizeof(g.baseColor));
            g.tex = fm->texture;
          }
          g.hasUvXf = m.hasUvXf;
          memcpy(g.uvXf, m.uvXf, sizeof(g.uvXf));
          g.alpha = fbxm::clampf(g.baseColor[3], 0.f, 1.f);
          groups.push_back(g);
          it = sigMap.emplace(std::move(sig), (int)groups.size() - 1).first;
        }
        meshToGroup[mi] = it->second;
      }
    }
    fitCamera();
    // 旧粒子清场（同名类型复用时残留）
    if (ptype >= 0 && particles::g_particleSystem)
      particles::g_particleSystem->killTypeParticles(ptype);
    injected = false;
    injectQueued = true;
    relayoutWait = false;
    needResend = false;
    lastRotStep = -1;
    // #2343: 面板AA设置随载入同步(系统级单值 — 本player为唯一查看器)
    if (particles::g_particleSystem)
      particles::g_particleSystem->setViewerAaScale(aaScale);
    dbgPrint("[fbx] 场景就绪: meshes=%zu 材质组=%zu 三角形=%zu → 粒子注入排队\n",
             scene->meshes.size(), groups.size(), scene->totalTriangles);
  }
};

// ============================================================================
// FbxPlayer 公开接口
// ============================================================================
FbxPlayer::FbxPlayer() : m_impl(std::make_unique<Impl>()) {}
FbxPlayer::~FbxPlayer() { unload(); }

bool FbxPlayer::loadAsync(const std::string& pathUtf8) {
  // 先unload顶掉在飞job(世代闩锁保证其晚到也不发布/不clobber)
  unload();
#ifdef FCC_USE_DX11
  // #2638(风主令#12463): 3D查看器不需要特效 → gpu_scene轻量PBR直渲**常开**
  // (直渲管线与真GPU输出逐像素一致, #2517行为无低性能限制/风主令#11784;
  // 彻底脱离粒子管线注入链: dyn_slots动态段/全图集relayout/粒子init等待,
  // 实测省~2s+)。原#2517仅WARP软显门控, 现全平台统一直渲。
  m_impl->warpScene = true;
  dbgPrint("[fbx] 3D查看器: gpu_scene轻量直渲(不依赖粒子管线): %s\n",
           pathUtf8.c_str());
#endif
  auto scene = std::make_shared<fbx::FbxSceneData>();
  Impl* impl = m_impl.get();
  uint64_t g0;
  {
    std::lock_guard<std::mutex> lk(impl->pubMtx);
    g0 = ++impl->loadGen;     // 本job世代
    impl->abortFlag.store(false);
    impl->done.store(false);
    impl->loadOk.store(false);
    impl->loading.store(true);
  }
  impl->pendingPath = pathUtf8;
  std::string path = pathUtf8;
  std::thread([impl, path, p = scene, g0]() mutable {
    std::shared_ptr<fbx::FbxSceneData> sc = p;
    fbx::FbxTextureKeyParams tk = impl->texKeysCopy();
    int uvSet = 0;
    {
      std::lock_guard<std::mutex> lk(impl->ckMtx);
      uvSet = impl->uvSetIdx;
    }
    bool ok = fbx::loadFbxScene(path, *sc, &impl->abortFlag, nullptr, uvSet);
    // 色度键素材适配 — 参数由 lua/RPC 预先设置, 加载完成后应用
    if (ok && tk.on) fbx::applyTextureKeys(*sc, tk);
    // 发布/退出store临界区 — 世代校验, 已换代则静默自弃
    std::lock_guard<std::mutex> lk(impl->pubMtx);
    if (impl->loadGen.load() != g0) return;
    if (!ok) impl->setLoadError(sc->loadError);   // #2517: 解析器诊断→UI toast
    impl->scene = sc;
    impl->loadOk.store(ok);
    impl->loading.store(false);
    impl->done.store(true);
  }).detach();
  return true;
}

bool FbxPlayer::load(const std::string& pathUtf8) {
  if (!loadAsync(pathUtf8)) return false;
  while (m_impl->loading.load() || !m_impl->done.load())
    Sleep(10);
  return isLoaded();
}

void FbxPlayer::unload() {
  Impl& I = *m_impl;
  I.stopWorker();
  I.setLoadError(std::string());   // #2517: 失败原因随场景一并清理
#ifdef FCC_USE_DX11
  // WARP离屏渲染会话作废: 代号++(在飞任务结果按gen自弃), 状态释放
  I.warpScene = false;
  if (I.warp) {
    std::lock_guard<std::mutex> lk(I.warp->m);
    ++I.warp->gen;
    I.warp->busy = false;
    I.warp->ready = false;
    I.warp->fitValid = false;
    I.warp->pix.clear();
  }
  I.warp.reset();
  I.warpTexW = I.warpTexH = 0;
  // (#2665) persist复用实例随场景一并释放(下一load换代重建)
  delete I.warpGpu;
  I.warpGpu = nullptr;
  I.warpGpuScene.reset();
#endif
  // 杀查看器粒子（类型/槽段保留复用 — registerType同名容量自适应）
  I.killViewerParticles();
  if (I.ptype >= 0)
    particles::publishGpuSkin(I.ptype, nullptr, nullptr, false);
  I.gpuSkin = false;
  I.scene.reset();
  I.loadedPath.clear();
  I.injected = false;
  I.injectQueued = false;
  I.relayoutWait = false;
  I.groups.clear();
  I.ptype = -1;
  I.texBase = -1;
  I.time = 0;
  I.curAnim = -1;
  I.needResend = false;
  if (I.bgTex) {
    // 双销毁防护: viewer动画纹理归viewer, 此处只销毁player纹理
#ifdef FCC_USE_DX11
    dx11DestroyTexture(I.bgTex);
#endif
    I.bgTex = 0;
  }
}

void FbxPlayer::abortLoad() { unload(); }

bool FbxPlayer::isLoading() const { return m_impl->loading.load(); }

std::string FbxPlayer::loadErrorMessage() const { return m_impl->loadErrorSnapshot(); }

bool FbxPlayer::update(double dtSeconds) {
  Impl& I = *m_impl;
  bool bgChanged = false;
  // 加载完成消费点（主线程）: 相机取景 + 材质分组 → 排队注入
  if (I.done.exchange(false)) {
    I.loadedPath = I.loadOk.load() ? I.pendingPath : std::string();
    if (!I.loadOk.load()) {
      I.scene.reset();
      return false;
    }
    I.consumeScene();
  }
  // (#2517) WARP: 消费离屏渲染结果 → 背景纹理(=模型画面, ImGui直显)
  if (I.warpScene && I.warpConsume()) bgChanged = true;
  // 待注入（粒子系统就绪后执行; relayout挂起/未就绪 → 下帧重试）
  if (I.injectQueued || I.relayoutWait) {
    if (I.relayoutWait) I.relayoutWait = false;
    if (Impl::particlesReady()) {
      if (I.injectParticles()) {
        I.injectQueued = false;
        bgChanged = I.bgTex != 0;
      }
      // 失败保持injectQueued下帧重试（relayoutWait已按需置位）
    }
  }
  if (!I.scene) { I.bgDirty = false; return false; }
  // 自动旋转（独立于动画暂停 — 暂停时可继续转模型观察）
  if (I.autoRotate) {
    I.cam.yaw += (float)(dtSeconds * 0.9);
    if (I.cam.yaw > fbxm::kPi * 2) I.cam.yaw -= fbxm::kPi * 2;
  }
  // WASD 游戏式持续移动: 前后=视距缩放(W拉近/S拉远), 左右=目标水平平移
  if (I.keyMove[0] || I.keyMove[1] || I.keyMove[2] || I.keyMove[3]) {
    const float dt = (float)dtSeconds;
    const float lo = 0.05f, hi = 200.0f;
    if (I.keyMove[0] || I.keyMove[1]) {
      const float dz = (I.keyMove[0] ? -0.6f : 0.0f) + (I.keyMove[1] ? 0.6f : 0.0f);
      I.cam.dist = fbxm::clampf(I.cam.dist * std::exp(dz * dt), lo, hi);
    }
    if (I.keyMove[2] || I.keyMove[3]) {
      const float k = (I.keyMove[2] ? 1.0f : 0.0f) - (I.keyMove[3] ? 1.0f : 0.0f);
      I.cam.target[0] += k * 0.8f * dt;   // 每秒平移 0.8 归一化单位
    }
    I.needResend = true;
  }
  // (#2517) WARP: 动画时钟(播放中按speed/loop推进; 时钟变化由尾部签名门控
  // 触发离屏重渲 — 与真GPU机行为一致, 无低性能限制)
  if (I.warpScene && !I.paused && I.curAnim >= 0 && I.scene &&
      I.curAnim < (int)I.scene->animations.size()) {
    double dur = I.scene->animations[(size_t)I.curAnim].duration;
    I.time += dtSeconds * I.speed;
    if (dur > 1e-8) {
      if (I.loop) {
        I.time = std::fmod(I.time, dur);
        if (I.time < 0) I.time += dur;
      } else if (I.time > dur) {
        I.time = dur;
      } else if (I.time < 0) {
        I.time = 0;
      }
    }
  }
  if (I.injected && I.gpuSkin && I.curAnim >= 0 && I.scene &&
      I.curAnim < (int)I.scene->animations.size()) {
    if (!I.paused) {
      double dur = I.scene->animations[(size_t)I.curAnim].duration;
      I.time += dtSeconds * I.speed;
      if (dur > 1e-8) {
        if (I.loop) {
          I.time = std::fmod(I.time, dur);
          if (I.time < 0) I.time += dur;
        } else if (I.time > dur) {
          I.time = dur;
        } else if (I.time < 0) {
          I.time = 0;
        }
      }
    }
    particles::publishGpuSkinTime(I.ptype, I.curAnim, (float)I.time, I.loop);
  }
  // 姿态重发: 显式请求 或 自动旋转2°步进(30fps等效节流)
  int rotStep = (int)(I.cam.yaw / fbxm::radians(2.0f));
  if (I.injected &&
      (I.needResend || (I.autoRotate && rotStep != I.lastRotStep))) {
    I.resendParticles(false);
    I.needResend = false;
  }
  // (#2517) WARP: 相机/动画变化 → 离屏重渲(签名门控; 在飞任务自动合并)
  if (I.warpScene) I.warpSubmit(false);
  // 背景纹理变化上报（重建后viewer更新textureId）
  if (I.bgDirty) {
    I.bgDirty = false;
    bgChanged = I.bgTex != 0;
  }
  return bgChanged;
}

unsigned FbxPlayer::backgroundTexId() const { return m_impl->bgTex; }
int FbxPlayer::getWidth() const { return m_impl->W; }
int FbxPlayer::getHeight() const { return m_impl->H; }
bool FbxPlayer::isAnimated() const {
  return m_impl->scene && !m_impl->scene->animations.empty();
}
bool FbxPlayer::isLoaded() const { return m_impl->scene != nullptr; }
bool FbxPlayer::isWarpSceneMode() const { return m_impl->warpScene; }
void FbxPlayer::reset() { unload(); }

// ---- 播放控制 ----
void FbxPlayer::setPaused(bool p) { m_impl->paused = p; }
bool FbxPlayer::isPaused() const { return m_impl->paused; }
void FbxPlayer::setSpeed(double s) {
  m_impl->speed = s < 0.25 ? 0.25 : (s > 4.0 ? 4.0 : s);
}
double FbxPlayer::getSpeed() const { return m_impl->speed; }
void FbxPlayer::setLoop(bool on) {
  m_impl->loop = on;
  if (m_impl->gpuSkin && m_impl->curAnim >= 0)
    particles::publishGpuSkinTime(m_impl->ptype, m_impl->curAnim,
                                  (float)m_impl->time, on);
}
bool FbxPlayer::isLooped() const { return m_impl->loop; }
double FbxPlayer::duration() const {
  const Impl& I = *m_impl;
  if (!I.scene || I.curAnim < 0 || I.curAnim >= (int)I.scene->animations.size())
    return 0;
  return I.scene->animations[(size_t)I.curAnim].duration;
}
double FbxPlayer::position() const { return m_impl->time; }
void FbxPlayer::seek(double t) {
  Impl& I = *m_impl;
  if (t < 0) t = 0;
  double dur = duration();
  if (dur > 0 && t > dur) t = dur;
  I.time = t;
  if (I.gpuSkin && I.curAnim >= 0)
    particles::publishGpuSkinTime(I.ptype, I.curAnim, (float)I.time, I.loop);
}
void FbxPlayer::stepFrame(int dir) {
  if (dir == 0) return;
  double t = position() + (double)dir / 30.0;
  double dur = duration();
  if (m_impl->loop && dur > 1e-8) {
    t = std::fmod(t, dur);
    if (t < 0) t += dur;
  }
  seek(t);
}
int FbxPlayer::currentFrame() const {
  int tot = totalFrames();
  int f = (int)(position() * 30.0);
  if (f < 0) f = 0;
  if (tot > 0 && f >= tot) f = tot - 1;
  return f;
}
int FbxPlayer::totalFrames() const {
  double d = duration();
  if (d <= 0) return 1;
  int n = (int)(d * 30.0 + 0.5);
  return n > 0 ? n : 1;
}

// ---- 模型信息 ----
int FbxPlayer::meshCount() const {
  return m_impl->scene ? (int)m_impl->scene->meshes.size() : 0;
}
int FbxPlayer::boneCount() const {
  if (!m_impl->scene) return 0;
  int n = 0;
  for (auto& node : m_impl->scene->nodes)
    if (node.isBone) ++n;
  return n;
}
int FbxPlayer::triangleCount() const {
  return m_impl->scene ? (int)m_impl->scene->totalTriangles : 0;
}
int FbxPlayer::vertexCount() const {
  return m_impl->scene ? (int)m_impl->scene->totalVertices : 0;
}
int FbxPlayer::animCount() const {
  return m_impl->scene ? (int)m_impl->scene->animations.size() : 0;
}
const char* FbxPlayer::animName(int i) const {
  if (!m_impl->scene || i < 0 || i >= (int)m_impl->scene->animations.size())
    return nullptr;
  return m_impl->scene->animations[i].name.c_str();
}
void FbxPlayer::selectAnim(int i) {
  Impl& I = *m_impl;
  if (!I.scene || I.scene->animations.empty()) {
    I.curAnim = -1;
    return;
  }
  if (i < 0) i = 0;
  if (i >= (int)I.scene->animations.size())
    i = (int)I.scene->animations.size() - 1;
  I.curAnim = i;
  I.time = 0;
  if (I.gpuSkin)
    particles::publishGpuSkinTime(I.ptype, I.curAnim, 0.f, I.loop);
}
int FbxPlayer::currentAnim() const { return m_impl->curAnim; }

// ---- 相机 ----
void FbxPlayer::setAutoRotate(bool on) { m_impl->autoRotate = on; }
bool FbxPlayer::isAutoRotate() const { return m_impl->autoRotate; }
void FbxPlayer::orbitDrag(float dx, float dy) {
  Impl& I = *m_impl;
  if (!I.scene) return;
  I.cam.yaw += dx * 0.008f;
  I.cam.pitch = fbxm::clampf(I.cam.pitch + dy * 0.006f, -1.45f, 1.45f);
  I.needResend = true;
}

void FbxPlayer::setCam(float dist, float yaw, float pitch, float fovYDeg) {
  Impl& I = *m_impl;
  if (!I.scene) return;
  if (dist > 0.0f) I.cam.dist = fbxm::clampf(dist, 0.02f, 200.0f);
  I.cam.yaw = yaw;
  I.cam.pitch = fbxm::clampf(pitch, -1.45f, 1.45f);
  if (fovYDeg > 1.0f && fovYDeg < 179.0f)
    I.cam.fovY = fbxm::radians(fovYDeg);   // 正交显示 — 仅保留状态量
  I.needResend = true;
}
void FbxPlayer::getCam(float out[4]) const {
  const Impl& I = *m_impl;
  out[0] = I.cam.dist;
  out[1] = I.cam.yaw;
  out[2] = I.cam.pitch;
  out[3] = fbxm::degrees(I.cam.fovY);
}
void FbxPlayer::setCamTarget(float x, float y, float z) {
  Impl& I = *m_impl;
  if (!I.scene) return;
  // 世界坐标 → 归一化域
  I.cam.target[0] = (x - I.normCenter.x) * I.normScale;
  I.cam.target[1] = (y - I.normCenter.y) * I.normScale;
  I.cam.target[2] = (z - I.normCenter.z) * I.normScale;
  I.needResend = true;
}
void FbxPlayer::getCamTarget(float out[3]) const {
  const Impl& I = *m_impl;
  // 归一化域 → 世界坐标（API语义与旧版一致）
  out[0] = I.cam.target[0] / I.normScale + I.normCenter.x;
  out[1] = I.cam.target[1] / I.normScale + I.normCenter.y;
  out[2] = I.cam.target[2] / I.normScale + I.normCenter.z;
}
void FbxPlayer::setKeyMove(int dir, bool down) {
  Impl& I = *m_impl;
  if (!I.scene || dir < 0 || dir > 3) return;
  I.keyMove[dir] = down;
}

double FbxPlayer::lastRenderMs() const { return 0; }

// ---- 网格快照（bind pose 合并网格 — 粒子特效用, 语义不变）----
bool FbxPlayer::meshSnapshot(std::vector<float>& verts8, int maxTris) const {
  Impl& I = *m_impl;
  verts8.clear();
  if (!I.scene || I.scene->meshes.empty()) return false;
  const auto& s = *I.scene;
  fbxm::Vec3 c = s.boundsCenter;
  float r = s.boundsRadius > 1e-6f ? s.boundsRadius : 1.0f;
  float inv = 0.5f / r;
  size_t totalTris = 0;
  for (const auto& m : s.meshes) totalTris += m.vertexCount / 3;
  if (totalTris == 0) return false;
  size_t stride = 1;
  if (maxTris > 0 && totalTris > (size_t)maxTris)
    stride = (totalTris + maxTris - 1) / maxTris;
  verts8.reserve((totalTris / stride + 1) * 3 * 8);
  size_t triCursor = 0;
  auto emitTri = [&](const fbx::FbxMesh& m, size_t base) {
    for (int k = 0; k < 3; ++k) {
      size_t i = base + k;
      fbxm::Vec3 p = fbxm::mat4TransformPoint(m.geometryToWorld,
                                              {m.px[i], m.py[i], m.pz[i]});
      verts8.push_back((p.x - c.x) * inv);
      verts8.push_back((p.y - c.y) * inv);
      verts8.push_back((p.z - c.z) * inv);
      verts8.push_back(m.u.empty() ? 0.f : m.u[i]);
      verts8.push_back(m.v.empty() ? 0.f : m.v[i]);
      verts8.push_back(m.nx.empty() ? 0.f : m.nx[i]);
      verts8.push_back(m.ny.empty() ? 0.f : m.ny[i]);
      verts8.push_back(m.nz.empty() ? 1.f : m.nz[i]);
    }
  };
  for (const auto& m : s.meshes) {
    size_t meshTris = m.vertexCount / 3;
    for (size_t t = 0; t < meshTris; ++t, triCursor++) {
      if ((triCursor % stride) == 0) emitTri(m, t * 3);
    }
  }
  return !verts8.empty();
}

// ---- PBR / 清屏色 / 查看器渲染调节 ----
void FbxPlayer::setPbrParams(const fbxr::RenderPbrParams& p) {
  Impl& I = *m_impl;
  I.pbr = p;
  I.syncPbrEmitter();   // 光照参数实时（emitter每帧上传）
}
const fbxr::RenderPbrParams& FbxPlayer::pbrParams() const {
  return m_impl->pbr;
}

void FbxPlayer::setClearColor(uint32_t argb) {
  Impl& I = *m_impl;
  // #2736: 滑杆按%.2f取整, 读回的却是1/255量化值, 两值永不相等 → 按住
  // 滑块不动也每帧重设; 同值早退杀每帧rebuild/重渲振荡
  if (I.clearColor == argb) return;
  I.clearColor = argb;
  // WARP模式bgTex=离屏模型画面(w×h非1x1) — 1x1更新触发尺寸重建=全屏
  // 灰闪; clearColor由warp渲染器直接消费, 只需force重渲
  if (!I.warpScene && I.bgTex) I.rebuildBgTex();
  // 直渲管线签名门控不含clear → force重渲即时生效
  if (I.warpScene && I.scene) I.warpSubmit(true);
}
uint32_t FbxPlayer::getClearColor() const { return m_impl->clearColor; }

void FbxPlayer::setBgBrightness(float b) {
  Impl& I = *m_impl;
  b = fbxm::clampf(b, 0.0f, 1.0f);
  uint32_t g = (uint32_t)(b * 255.0f + 0.5f);
  const uint32_t nc = 0xFF000000u | (g << 16) | (g << 8) | g;
  if (I.clearColor == nc) return;   // #2736: 同值早退(见setClearColor注)
  I.clearColor = nc;
  if (!I.warpScene && I.bgTex) I.rebuildBgTex();   // WARP: 见setClearColor注
  if (I.warpScene && I.scene) I.warpSubmit(true);   // 直渲: force重渲生效
}
float FbxPlayer::getBgBrightness() const {
  return (float)((m_impl->clearColor >> 8) & 0xFF) / 255.0f;
}
void FbxPlayer::setLightIntensity(float s) {
  Impl& I = *m_impl;
  I.pbr.lightStr = fbxm::clampf(s, 0.0f, 2.0f);
  I.syncPbrEmitter();
  if (I.warpScene && I.scene) I.warpSubmit(true);   // 直渲: force重渲生效
}
float FbxPlayer::getLightIntensity() const {
  return m_impl->pbr.lightStr;
}
void FbxPlayer::setAaScale(int ss) {
  Impl& I = *m_impl;
  if (ss < 1) ss = 1;
  if (ss > 4) ss = 4; // 1x/2x/4x (#9297风主: 加4x档; #2343粒子管线语义=静态mesh域超采样)
  if (ss != I.aaScale) {
    I.aaScale = ss;
    // 渲染链路消费点(render Pass1a0S) — 主线程直调(owner模式同snapshotBatch);
    // 几何不变, 下帧渲染自动按新倍率离屏重画
    if (particles::g_particleSystem)
      particles::g_particleSystem->setViewerAaScale(ss);
  }
}
int FbxPlayer::getAaScale() const { return m_impl->aaScale; }

// ---- 色度键 / UV集（加载线程消费 — 语义与旧版一致）----
void FbxPlayer::setTextureKeys(const fbx::FbxTextureKeyParams& p) {
  Impl& I = *m_impl;
  fbx::FbxTextureKeyParams cur = I.texKeysCopy();
  bool changed = cur.on != p.on || cur.nkeys != p.nkeys || cur.dilate != p.dilate;
  if (!changed) {
    for (int k = 0; k < p.nkeys && k < 8; ++k) {
      for (int c = 0; c < 3; ++c)
        if (cur.keys[k].rgb[c] != p.keys[k].rgb[c]) changed = true;
      if (cur.keys[k].tol != p.keys[k].tol ||
          cur.keys[k].soft != p.keys[k].soft)
        changed = true;
    }
  }
  I.texKeysKeep(p, uvSet());
  // 参数变更且已注入 → 重新加载场景应用（key处理在加载期）
  if (changed && I.scene && p.on && !I.loadedPath.empty())
    loadAsync(I.loadedPath);
}
fbx::FbxTextureKeyParams FbxPlayer::textureKeyParams() const {
  return m_impl->texKeysCopy();
}
void FbxPlayer::setUvSet(int idx) {
  Impl& I = *m_impl;
  std::lock_guard<std::mutex> lk(I.ckMtx);
  I.uvSetIdx = idx;
}
int FbxPlayer::uvSet() const {
  Impl& I = *m_impl;
  std::lock_guard<std::mutex> lk(I.ckMtx);
  return I.uvSetIdx;
}
void FbxPlayer::texKeysSet(const fbx::FbxTextureKeyParams& p, int uvIdx) {
  Impl& I = *m_impl;
  fbx::FbxTextureKeyParams cur = I.texKeysCopy();
  int curUv = uvSet();
  bool changed = cur.on != p.on || cur.nkeys != p.nkeys || cur.dilate != p.dilate ||
                 curUv != uvIdx;
  if (!changed) {
    for (int k = 0; k < p.nkeys && k < 8; ++k) {
      for (int c = 0; c < 3; ++c)
        if (cur.keys[k].rgb[c] != p.keys[k].rgb[c]) changed = true;
      if (cur.keys[k].tol != p.keys[k].tol ||
          cur.keys[k].soft != p.keys[k].soft)
        changed = true;
    }
  }
  I.texKeysKeep(p, uvIdx);
  if (changed && I.scene && p.on && !I.loadedPath.empty())
    loadAsync(I.loadedPath);
}

// ============================================================================
// 离屏渲染（缩略图/model.render — gpuscene worker路径, 与查看器显示解耦）
// ============================================================================
#include "gpu_scene/gpu_scene.h"

namespace {

// FbxSceneData → GPU BuildDesc（离屏渲染装配 — 顶点/蒙皮/材质/子网格）
struct GpuSceneData {
  std::vector<float> verts8;  // 8N: x,y,z,u,v,nx,ny,nz (bind pose, mesh local)
  std::vector<float> skin8;   // 8N: bidx0..3, w0..3
  gpuscene::BuildDesc desc;
  // #2343: 缩略图job的worker侧消费数据(超时引用计数保活用; renderFbxSceneOffline不用)
  std::vector<float> table;                 // 蒙皮矩阵表(drawFrame入参)
  std::vector<uint32_t> frame;              // 回读帧缓冲(drawFrame出参)
  std::unique_ptr<gpuscene::SceneGpu> gpu;  // 渲染器(析构幂等destroy)
};

void buildGpuDesc(const fbx::FbxSceneData& s, GpuSceneData& out,
                  int meshIdx = -1) {
  const int N = (int)s.nodes.size();
  const int M = (int)s.meshes.size();
  size_t totalV = 0;
  for (int i = 0; i < M; ++i) {
    if (meshIdx >= 0 && i != meshIdx) continue;
    totalV += s.meshes[i].vertexCount;
  }
  out.verts8.clear();
  out.skin8.clear();
  out.verts8.reserve(totalV * 8);
  out.skin8.reserve(totalV * 8);

  struct SubRec {
    int off, cnt, mat;
    fbxm::Vec3 centroid;
    bool trans;
  };
  std::vector<SubRec> opaque, transparent;
  opaque.reserve(s.meshes.size());

  int off = 0;
  for (int i = 0; i < M; ++i) {
    if (meshIdx >= 0 && i != meshIdx) continue;   // 单模型过滤
    const fbx::FbxMesh& m = s.meshes[i];
    const size_t n = m.vertexCount;
    const bool weighted = m.skinned && !m.boneIdx.empty();
    double cx = 0, cy = 0, cz = 0;
    for (size_t v = 0; v < n; ++v) {
      float px = m.px[v], py = m.py[v], pz = m.pz[v];
      float uu = m.u.empty() ? 0.f : m.u[v];
      float vv = m.v.empty() ? 0.f : m.v[v];
      float nx = m.nx.empty() ? 0.f : m.nx[v];
      float ny = m.ny.empty() ? 0.f : m.ny[v];
      float nz = m.nz.empty() ? 1.f : m.nz[v];
      float rec[8] = {px, py, pz, uu, vv, nx, ny, nz};
      out.verts8.insert(out.verts8.end(), rec, rec + 8);
      if (weighted) {
        for (int k = 0; k < 4; ++k)
          out.skin8.push_back((float)m.boneIdx[v * 4 + k]);
        for (int k = 0; k < 4; ++k)
          out.skin8.push_back(m.boneW[v * 4 + k]);
      } else {
        float sk[8] = {(float)(N + i), 0, 0, 0, 1, 0, 0, 0};
        out.skin8.insert(out.skin8.end(), sk, sk + 8);
      }
      cx += px; cy += py; cz += pz;
    }
    fbxm::Vec3 c{0, 0, 0};
    if (n > 0)
      c = fbxm::mat4TransformPoint(m.geometryToWorld,
                                    {(float)(cx / n), (float)(cy / n),
                                     (float)(cz / n)});
    const fbx::FbxMaterial* mat =
        m.material >= 0 && m.material < (int)s.materials.size()
            ? &s.materials[m.material] : nullptr;
    const fbx::FbxTexture* tex =
        mat && mat->texture >= 0 && mat->texture < (int)s.textures.size()
            ? &s.textures[mat->texture] : nullptr;
    bool trans = (mat && mat->baseColor[3] < 0.996f) ||
                 (tex && tex->softAlphaRatio >= 0.05f) ||
                 (mat && mat->alphaBlend);  // glTF BLEND声明→透明批(pass1硬写深+pass2软混合)
    SubRec r{off, (int)n, m.material, c, trans};
    (trans ? transparent : opaque).push_back(r);
    off += (int)n;
  }

  out.desc = gpuscene::BuildDesc{};
  out.desc.verts8 = out.verts8.data();
  out.desc.vertexCount = (int)totalV;
  out.desc.skin8 = out.skin8.data();
  out.desc.opaqueCount = (int)opaque.size();
  out.desc.submeshes.clear();
  out.desc.submeshes.reserve(opaque.size() + transparent.size());
  for (bool transPass : {false, true}) {
    const auto& list = transPass ? transparent : opaque;
    for (const SubRec& r : list) {
      gpuscene::BuildSubMesh b;
      b.vertexOffset = r.off;
      b.vertexCount = r.cnt;
      b.material = r.mat;
      b.centroid[0] = r.centroid.x;
      b.centroid[1] = r.centroid.y;
      b.centroid[2] = r.centroid.z;
      b.transparent = r.trans;
      out.desc.submeshes.push_back(b);
    }
  }
  out.desc.materials.clear();
  out.desc.materials.reserve(s.materials.size());
    for (const auto& fm : s.materials) {
      gpuscene::BuildMaterial bm;
      memcpy(bm.baseColor, fm.baseColor, sizeof(bm.baseColor));
      bm.roughness = fm.roughness;
      bm.texture = fm.texture;
      bm.doubleSided = fm.doubleSided;
      bm.alphaMode = fm.alphaBlend ? 1 : (fm.alphaMask ? 2 : 0);
      bm.alphaMaskCutoff = fm.alphaMaskCutoff;
      out.desc.materials.push_back(bm);
    }
  out.desc.textures.clear();
  out.desc.textures.reserve(s.textures.size());
  for (const auto& ft : s.textures) {
    gpuscene::BuildTexture bt;
    bt.w = ft.w;
    bt.h = ft.h;
    bt.rgba = ft.rgba.data();
    bt.mipOffsets = ft.mipOffsets.data();
    bt.mipCount = ft.mipCount;
    out.desc.textures.push_back(bt);
  }
  out.desc.boundsCenter[0] = s.boundsCenter.x;
  out.desc.boundsCenter[1] = s.boundsCenter.y;
  out.desc.boundsCenter[2] = s.boundsCenter.z;
  out.desc.boundsRadius = s.boundsRadius;
}

// 蒙皮矩阵表（CPU姿态评估 — 离屏渲染姿态）
int buildSkinTable(const fbx::FbxSceneData& s, int clipIdx, double time,
                   std::vector<fbxm::Mat4>& worlds,
                   std::vector<fbxm::Mat4>& vertXf,
                   std::vector<float>& table) {
  fbx::evaluatePose(s, clipIdx, time, worlds);
  fbx::computeSkinMatrices(s, worlds, vertXf);
  const int N = (int)s.nodes.size();
  const int M = (int)s.meshes.size();
  table.assign((size_t)(N + M) * 16, 0.0f);
  for (int i = 0; i < N; ++i)
    memcpy(&table[(size_t)i * 16], vertXf[i].m, 16 * sizeof(float));
  for (int i = 0; i < M; ++i) {
    const fbx::FbxMesh& m = s.meshes[i];
    fbxm::Mat4 xf = fbxm::mat4Identity();
    if (!(m.skinned && !m.boneIdx.empty())) {
      const fbxm::Mat4& base =
          m.node >= 0 && m.node < N ? vertXf[m.node] : fbxm::mat4Identity();
      xf = fbxm::mat4Mul(base, m.geometryToWorld);
    }
    memcpy(&table[(size_t)(N + i) * 16], xf.m, 16 * sizeof(float));
  }
  return N + M;
}

} // namespace

// ----------------------------------------------------------------------------
// 离屏 FBX 缩略图（预览条/缩略图后台线程; 独立临时场景, 不碰 FbxPlayer）
// GPU渲染 (gpuscene worker; 纯GPU, GPU不可用返回 false)
// ----------------------------------------------------------------------------
bool renderFbxThumbnail(const std::string& pathUtf8, int maxDim,
                        std::vector<uint8_t>& outRgba, int& outW, int& outH,
                        const std::atomic<bool>* abortFlag) {
  outRgba.clear();
  outW = outH = 0;
  if (maxDim < 96) maxDim = 96;
  if (maxDim > 256) maxDim = 256;

#ifdef FCC_USE_DX11
  // #2517: 无GPU(软件渲染)环境拒绝 — worker设备在VM上同为WARP, 实测产出≈空帧
  // 垃圾(230400px仅~1%非黑), 明确失败好过垃圾缩略图(gpu_scene.h铁律同源)。
  if (dx11IsWarpSoftwareAdapter()) {
    dbgPrint("[fbx缩略图] 无GPU(软件渲染)环境不支持模型渲染, 拒绝: %s\n",
             pathUtf8.c_str());
    return false;
  }
#endif

  // #2343: 场景与worker消费数据全部shared_ptr — servicePostWait超时后
  // 主线程返回析构栈对象而worker可能仍在跑, desc持有指向s/data内部
  // vector的裸指针(见buildGpuDesc), 引用计数保活消除悬空窗口(worker用完自析构)。
  auto scene = std::make_shared<fbx::FbxSceneData>();
  fbx::FbxSceneData& s = *scene;
  if (!fbx::loadFbxScene(pathUtf8, s, abortFlag)) return false;
  if (s.meshes.empty() || s.totalTriangles == 0) return false;
  if (!gpuscene::ensureService()) {
    dbgPrint("[fbx缩略图] GPU渲染服务不可用: %s\n", pathUtf8.c_str());
    return false;
  }

  const int oH = maxDim;
  const int oW = oH * 16 / 9;
  const int ss = s.totalTriangles <= 100000 ? 2 : 1;
  const int W = oW * ss, H = oH * ss;

  fbxr::Camera cam;
  cam.target[0] = s.boundsCenter.x;
  cam.target[1] = s.boundsCenter.y;
  cam.target[2] = s.boundsCenter.z;
  cam.fovY = fbxm::radians(40.0f);
  const float halfH = 0.5f * std::max(s.boundsMax.y - s.boundsMin.y, 0.02f);
  const float halfW = 0.5f * std::max(std::max(s.boundsMax.x - s.boundsMin.x,
                                               s.boundsMax.z - s.boundsMin.z),
                                      0.02f);
  const float aspect = (float)W / (float)H;
  const float tanY = std::tan(cam.fovY * 0.5f);
  const float tanX = tanY * aspect;
  cam.dist = std::max(halfH / tanY, halfW / tanX) * 1.18f;
  cam.yaw = 0.7f;
  cam.pitch = 0.32f;

  const int clip = s.animations.empty() ? -1 : 0;
  auto job = std::make_shared<GpuSceneData>();
  std::vector<fbxm::Mat4> worlds, vertXf;
  std::vector<float> table;
  int mc = buildSkinTable(s, clip, 0.0, worlds, vertXf, table);
  job->table = std::move(table);
  job->frame.assign((size_t)W * H, 0);
  job->gpu = std::make_unique<gpuscene::SceneGpu>();
  buildGpuDesc(s, *job);
  gpuscene::PbrParams pbrDft;
  bool ok = gpuscene::servicePostWait([job, scene, mc, cam, W, H, pbrDft]() {
    if (!job->gpu->build(job->desc)) { job->gpu->destroy(); return; }
    gpuscene::RenderStats st;
    job->gpu->drawFrame(job->table.data(), mc, cam, pbrDft, 0xFF000000u, W, H,
                        job->frame.data(), 0, &st);
    job->gpu->destroy();
  }, 8000);
  if (!ok) {
    dbgPrint("[fbx缩略图] GPU渲染失败/超时: %s\n", pathUtf8.c_str());
    return false;
  }
  const std::vector<uint32_t>& frame = job->frame;

  outRgba.resize((size_t)oW * oH * 4);
  if (ss == 1) {
    std::memcpy(outRgba.data(), frame.data(), outRgba.size());
  } else {
    uint8_t* dst = outRgba.data();
    for (int y = 0; y < oH; ++y) {
      const uint32_t* r0 = frame.data() + (size_t)(y * 2) * W;
      const uint32_t* r1 = r0 + W;
      for (int x = 0; x < oW; ++x) {
        const uint32_t a = r0[x * 2], b = r0[x * 2 + 1];
        const uint32_t c = r1[x * 2], d = r1[x * 2 + 1];
        uint32_t px = 0;
        for (int sh = 0; sh <= 24; sh += 8) {
          const uint32_t v = ((a >> sh) & 0xFF) + ((b >> sh) & 0xFF)
                           + ((c >> sh) & 0xFF) + ((d >> sh) & 0xFF);
          px |= (v >> 2) << sh;
        }
        std::memcpy(dst, &px, 4);
        dst += 4;
      }
    }
  }
  outW = oW;
  outH = oH;
  return true;
}

// ----------------------------------------------------------------------------
// 单模型/全场景离屏渲染 — model.render 核心实现
// ----------------------------------------------------------------------------
// ----------------------------------------------------------------------------
// (#2517) worker侧渲染核心 — 必须在 gpu_scene worker 线程执行(内部不再投递)。
// 两个调用方共用: ①renderFbxSceneOffline(model.render RPC/缩略图, 外层
// servicePostWait包裹) ②WARP查看器离屏帧(servicePost 任务内直调)。
// ----------------------------------------------------------------------------
namespace fbxwarp {

bool render(const fbx::FbxSceneData& s, int meshIdx, int clipIdx, double time,
            const gpuscene::OrbitCamera& camIn, bool camAuto,
            const gpuscene::PbrParams& pbr, uint32_t clearColorArgb, int outW,
            int outH, uint32_t* outPixels, gpuscene::OrbitCamera* camOut,
            bool useMainDev, gpuscene::SceneGpu** persist) {
  if (!outPixels) return false;
  if (outW < 8 || outH < 8 || outW > 4096 || outH > 4096) return false;
  if (s.meshes.empty() || s.totalTriangles == 0) return false;
  if (meshIdx < -1 || meshIdx >= (int)s.meshes.size()) return false;
  if (clipIdx >= (int)s.animations.size()) return false;
  gpuscene::OrbitCamera cam = camIn;

  std::vector<fbxm::Mat4> worlds, vertXf;
  std::vector<float> table;
  int mc = buildSkinTable(s, clipIdx, time, worlds, vertXf, table);

  if (camAuto) {
    const int N = (int)s.nodes.size();
    auto slotMat = [&](int slot) -> fbxm::Mat4 {
      if (slot >= 0 && slot < mc) {
        fbxm::Mat4 r;
        memcpy(r.m, &table[(size_t)slot * 16], 16 * sizeof(float));
        return r;
      }
      return fbxm::mat4Identity();
    };
    float bxn = 1e30f, byn = 1e30f, bzn = 1e30f;
    float bxx = -1e30f, byx = -1e30f, bzx = -1e30f;
    bool any = false;
    size_t totalV = 0;
    for (int i = 0; i < (int)s.meshes.size(); ++i) {
      if (meshIdx >= 0 && i != meshIdx) continue;
      totalV += s.meshes[i].vertexCount;
    }
    const size_t stride = std::max<size_t>(totalV / 65536, 1);
    size_t seen = 0;
    for (int i = 0; i < (int)s.meshes.size(); ++i) {
      if (meshIdx >= 0 && i != meshIdx) continue;
      const fbx::FbxMesh& m = s.meshes[i];
      const bool weighted = m.skinned && !m.boneIdx.empty();
      const fbxm::Mat4 slot = slotMat(N + i);
      for (size_t v = 0; v < m.vertexCount; ++v, ++seen) {
        if (stride > 1 && seen % stride) continue;
        fbxm::Vec3 p{m.px[v], m.py[v], m.pz[v]};
        fbxm::Vec3 w;
        if (weighted) {
          fbxm::Vec3 acc{0, 0, 0};
          float tw = 0;
          for (int k = 0; k < 4; ++k) {
            float wgt = m.boneW[v * 4 + k];
            if (wgt <= 0) continue;
            int bi = m.boneIdx[v * 4 + k];
            acc += fbxm::mat4TransformPoint(slotMat(bi), p) * wgt;
            tw += wgt;
          }
          if (tw <= 0) continue;
          w = acc;
        } else {
          // 非蒙皮: 几何→世界 = 节点链预计算矩阵(#1877同源 — 无动画clip时
          // slotMat回退identity会丢节点变换, fit包围体虚胖致取景偏远)
          w = fbxm::mat4TransformPoint(m.geometryToWorld, p);
        }
        bxn = std::min(bxn, w.x); bxx = std::max(bxx, w.x);
        byn = std::min(byn, w.y); byx = std::max(byx, w.y);
        bzn = std::min(bzn, w.z); bzx = std::max(bzx, w.z);
        any = true;
      }
    }
    if (any) {
      cam.target[0] = 0.5f * (bxn + bxx);
      cam.target[1] = 0.5f * (byn + byx);
      cam.target[2] = 0.5f * (bzn + bzx);
      const float halfH = 0.5f * std::max(byx - byn, 0.02f);
      const float halfW = 0.5f * std::max(std::max(bxx - bxn, bzx - bzn), 0.02f);
      const float aspect = (float)outW / (float)outH;
      const float tanY = std::tan(cam.fovY * 0.5f);
      const float tanX = tanY * aspect;
      cam.dist = std::max(halfH / tanY, halfW / tanX) * 1.18f;
    }
  }

#ifdef FCC_USE_DX11
  // (#2517) 主设备模式: 渲染前保存/渲染后恢复主渲染状态(共用立即context,
  // 与主循环imgui/overlay管线互不破坏)
  struct MainCtxSave {
    ID3D11DeviceContext* c = nullptr;
    ID3D11RenderTargetView* rtvs[2] = {nullptr, nullptr};
    ID3D11DepthStencilView* dsv = nullptr;
    UINT nVp = 1;
    D3D11_VIEWPORT vp{};
    ID3D11BlendState* bs = nullptr;
    FLOAT bc[4] = {0, 0, 0, 0};
    UINT mask = 0;
    ID3D11DepthStencilState* dss = nullptr;
    UINT sref = 0;
    ID3D11RasterizerState* rs = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11InputLayout* il = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    void save(ID3D11DeviceContext* ctx) {
      c = ctx;
      if (!c) return;
      c->OMGetRenderTargets(2, rtvs, &dsv);
      c->RSGetViewports(&nVp, &vp);
      c->OMGetBlendState(&bs, bc, &mask);
      c->OMGetDepthStencilState(&dss, &sref);
      c->RSGetState(&rs);
      c->VSGetShader(&vs, nullptr, nullptr);
      c->PSGetShader(&ps, nullptr, nullptr);
      c->IAGetInputLayout(&il);
      c->IAGetPrimitiveTopology(&topo);
    }
    void restore() {
      if (!c) return;
      c->OMSetRenderTargets(2, rtvs, dsv);
      c->RSSetViewports(nVp, &vp);
      c->OMSetBlendState(bs, bc, mask);
      c->OMSetDepthStencilState(dss, sref);
      c->RSSetState(rs);
      c->VSSetShader(vs, nullptr, 0);
      c->PSSetShader(ps, nullptr, 0);
      c->IASetInputLayout(il);
      c->IASetPrimitiveTopology(topo);
      if (rtvs[0]) rtvs[0]->Release();
      if (rtvs[1]) rtvs[1]->Release();
      if (dsv) dsv->Release();
      if (bs) bs->Release();
      if (dss) dss->Release();
      if (rs) rs->Release();
      if (vs) vs->Release();
      if (ps) ps->Release();
      if (il) il->Release();
      c = nullptr;
    }
  } saved;
  if (useMainDev) saved.save(g_dx11.context);
#else
  struct MainCtxSave { void save(void*) {} void restore() {} } saved;
#endif
  // (#2665) persist复用: WARP动画查看器逐帧渲染复用调用方持有的已build实例,
  // 跳过make_unique+build+destroy全周期(D3D对象churn, xin实测14s资源耗尽)。
  // persist=nullptr=旧行为(一次性离屏: RPC/缩略图); *persist为空时build并
  // release移交调用方, 非空时直接drawFrame。调用方负责换代时delete。
  gpuscene::SceneGpu* gpuP = nullptr;
  std::unique_ptr<gpuscene::SceneGpu> owned;
  if (persist && *persist) {
    gpuP = *persist;
  } else {
    GpuSceneData data;
    buildGpuDesc(s, data, meshIdx);
    owned = std::make_unique<gpuscene::SceneGpu>();
    if (useMainDev) owned->useMainDevice(true);
    if (!owned->build(data.desc)) {
      if (persist) *persist = nullptr;
      saved.restore();
      return false;
    }
    gpuP = owned.get();
    if (persist) *persist = owned.release();   // 移交所有权给调用方
  }
  gpuscene::RenderStats st;
  const bool ok = gpuP->drawFrame(table.data(), mc, cam, pbr, clearColorArgb,
                                  outW, outH, outPixels, 0, &st);
  if (owned) owned->destroy();   // 仅一次性路径销毁; persist路径调用方管理
  saved.restore();
  if (ok && camOut) *camOut = cam;
  return ok;
}

} // namespace fbxwarp

// ----------------------------------------------------------------------------
// 单模型/全场景离屏渲染 — model.render 核心实现(投递到gpu_scene worker)
// ----------------------------------------------------------------------------
bool renderFbxSceneOffline(const fbx::FbxSceneData& s, int meshIdx,
                           int clipIdx, double time,
                           gpuscene::OrbitCamera cam, bool camAuto,
                           const gpuscene::PbrParams& pbr,
                           uint32_t clearColorArgb, int outW, int outH,
                           std::vector<uint32_t>& outPixels,
                           gpuscene::OrbitCamera* camOut) {
  outPixels.clear();
  if (outW < 8 || outH < 8 || outW > 4096 || outH > 4096) return false;
  if (s.meshes.empty() || s.totalTriangles == 0) return false;
  if (meshIdx < -1 || meshIdx >= (int)s.meshes.size()) return false;
  if (clipIdx >= (int)s.animations.size()) return false;
#ifdef FCC_USE_DX11
  // (#2517) WARP: 本路径经 worker 专用WARP设备执行, 与主线程present并发时
  // WARP引擎互锁(实测 drawFrame 2.5分钟不返回) — 明确拒绝。查看器显示不走
  // 本路径(主设备+主线程渲染, 见 fbx_player.cpp 的 warpSubmit)。
  if (dx11IsWarpSoftwareAdapter()) {
    dbgPrint("[model.render] WARP(软件渲染)不支持离屏worker渲染, 拒绝\n");
    return false;
  }
#endif
  if (!gpuscene::ensureService()) {
    dbgPrint("[model.render] GPU渲染服务不可用\n");
    return false;
  }
  outPixels.assign((size_t)outW * outH, 0);
  std::atomic<bool> ok{false};
  gpuscene::OrbitCamera camFit;
  const bool done = gpuscene::servicePostWait([&]() {
    ok.store(fbxwarp::render(s, meshIdx, clipIdx, time, cam, camAuto, pbr,
                             clearColorArgb, outW, outH, outPixels.data(),
                             &camFit));
  }, 15000);
  if (dx11IsWarpSoftwareAdapter())
    dbgPrint("[model.render] WARP离屏: ok=%d posted=%d %dx%d\n",
             ok.load() ? 1 : 0, done ? 1 : 0, outW, outH);
  if (ok.load() && camOut) *camOut = camFit;
  return ok.load();
}

