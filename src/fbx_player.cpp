// ============================================================================
// fbx_player.cpp — FBX 模型查看播放器实现（#1773; #1876 GPU化）
//
// #1876(风主): 渲染统一走通用GPU渲染架构 gpuscene (纯GPU铁律):
//   consumeScene: FbxSceneData → BuildDesc(顶点8f流/GPU蒙皮权重/材质/子网格)
//                 → GL线程 build + 首帧同步渲染(mode 0)
//   每帧:         evaluatePose+computeSkinMatrices(CPU, N节点小开销) →
//                 蒙皮矩阵表SSBO上传 → GPU骨骼蒙皮+PBR渲染 → PBO异步回读
//   交付:         双缓冲帧 + delivered 原子标志 — steady态每update收集上一帧
//                 (标准GPU双缓冲1帧延迟); 强制重渲(拖拽/seek/PBR变更)走
//                 同步mode 0 保证交互即时反馈。
// 无CPU回退 — GPU服务不可用时渲染不可用(元数据查询仍有效)。
// ============================================================================
#include "fbx_player.h"

#include "fbx_model.h"
#include "fbx_render.h"
#include "gpu_scene/gpu_scene.h"
#include "log.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // Sleep（同步load轮询）
#endif

// ----------------------------------------------------------------------------
// GPU场景装配 (查看器与缩略图共用 — 单一事实源)
// ----------------------------------------------------------------------------
namespace {

struct GpuSceneData {
  std::vector<float> verts8;  // 8N: x,y,z,u,v,nx,ny,nz (bind pose, mesh local)
  std::vector<float> skin8;   // 8N: bidx0..3, w0..3
  gpuscene::BuildDesc desc;
};

// FbxSceneData → GPU BuildDesc。
// 顶点流: mesh序拼接 (mesh local / 静态场景=已烘焙世界顶点, geometryToWorld=I)
// 蒙皮权重: weighted(真蒙皮) → 节点表索引 boneIdx/boneW;
//           非weighted → 槽位 N+meshIdx (矩阵=vertXf[node]×geometryToWorld)
//           (与 CPU skinMesh 两分支逐项同构)
// 子网格: 不透明在前([0..opaqueCount)), 透明在后; 质心=geometryToWorld×
//         顶点均值 (透明批次视深排序键)
// meshIdx: #1877 -1=全部; >=0=只装配该网格(蒙皮索引保持全场景语义 —
//          weighted顶点boneIdx=节点表索引不变, 非weighted槽位=N+原meshIdx,
//          buildSkinTable仍按全场景生成矩阵表 → 单模型渲染零重映射)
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
    if (meshIdx >= 0 && i != meshIdx) continue;   // #1877 单模型过滤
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
    // 半透明分类: 与CPU光栅同判据 (材质opacity<1 或 贴图含alpha语义)
    bool trans = (mat && mat->baseColor[3] < 0.996f) || (tex && tex->hasAlpha);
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

// 蒙皮矩阵表 (CPU姿态评估 — N节点插值, 小开销; 与skinMesh同构):
//   [0..N)      = computeSkinMatrices 输出 (骨骼=world×geometryToBone;
//                节点驱动mesh=world×inv(bindNodeWorld); 其余=identity)
//   [N+i]       = weighted mesh → identity(VS不读); 否则
//                vertXf[node] × geometryToWorld (静态场景=identity,
//                顶点加载时已烘焙世界空间)
// 返回矩阵总数 N+M。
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

struct FbxPlayer::Impl {
  // 异步加载状态机: idle → loading → done(loadOk?) → 消费(isLoaded)
  std::atomic<bool> loading{false};
  std::atomic<bool> abortFlag{false};
  std::atomic<bool> done{false};
  std::atomic<bool> loadOk{false};
  std::thread worker;
  std::string pendingPath;

  std::unique_ptr<fbx::FbxSceneData> scene;
  std::string loadedPath;

  // 播放状态
  double time = 0;
  bool paused = false;
  double speed = 1.0;
  bool loop = true;
  int curAnim = 0;              // #1813: 从头循环轮播全部剪辑（不再只选最长）
  bool cycleAllAnims = true;    // #1813: 循环播放"所有"动画剪辑

  // GPU渲染 (#1876) ----
  gpuscene::SceneGpu* gpu = nullptr;
  uint64_t gen = 0;             // 场景代数: 卸载/重载后旧job自弃
  GpuSceneData gpuData;         // build数据 (指针指向自身vector与scene)
  std::vector<fbxm::Mat4> worlds, vertXf;
  std::vector<float> skinTable;
  int matrixCount = 0;
  std::vector<uint32_t> frame[2]; // 双缓冲: GL收集写back, 主线程读front
  int frameIdx = 0;             // 受 frameMtx 保护 (交付的最新帧buffer)
  int pendBuf = -1;             // 挂起fence的目标buffer(仅GL线程; -1=无)
  int nextBuf = 1;              // 下次渲染目标buffer(仅GL线程, 交替)
  mutable std::mutex frameMtx;  // 保护 frameIdx (const查询方法亦锁)
  std::atomic<bool> delivered{false}; // 有新帧待主线程上传
  std::atomic<bool> fencePending{false};
  std::atomic<bool> collectPosted{false}; // mode2收集job在途去重(防队列洪泛)
  // #1884: mode0强制重渲job在途去重 — 拖拽/seek时orbitDrag每轮主循环置
  // firstFrame, 旧实现每轮无条件servicePost一个mode0 job(含fence同步等待+
  // PBO回读, 实测单job~50ms), 主循环入队速度(60~数千/s) >> GL线程消费速度
  // (~19/s) → 无界FIFO队列持续积压 → 画面滞后鼠标数秒且双缓冲交替交付来回
  // 跳变、松手后模型继续转(#1876异步化回归)。置位后job在途期间不再投递,
  // 保持firstFrame=true下轮用最新相机重投 → 队列至多1个强制帧, 延迟≤1帧。
  std::atomic<bool> syncJobPending{false};

  int W = 768, H = 432;
  fbxr::Camera cam;
  float sceneRadius = 1.0f;     // 场景包围球半径 (键盘移动限幅参考)
  bool keyMove[4] = {false, false, false, false}; // WASD 持续移动状态(前后右左)
  bool autoRotate = true;
  int lastAnimFrame = -1;
  int lastRotStep = -1;
  bool firstFrame = true;
  gpuscene::RenderStats stats;  // GL线程写/主线程读 (诊断量, 撕裂无害)
  fbxr::RenderPbrParams pbr;   // #1873: 粒子对齐 PBR 参数 (rpc 可设置)
  uint32_t clearColor = 0xFF000000u;  // #1873: 清屏色 (rpc 可设置, 默认黑底)
  // #1873: 通用色度键素材适配参数 + UV 集选择 (默认 off/-1=忠实素材数据;
  // lua 按素材声明)。load 线程读取 / 主线程写入 → 互斥保护。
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
    abortFlag.store(true);
    if (worker.joinable()) worker.join();
    loading.store(false);
    done.store(false);
    abortFlag.store(false);
    pendingPath.clear();
  }

  // GL线程job公共段: 代数校验 + drawFrame + 双缓冲交付
  // skin/cam/pbr/cc/WH 按值捕获(异步安全); mode 0=同步 1=异步 2=仅收集
  void postDraw(std::vector<float> skin, gpuscene::OrbitCamera camC,
                gpuscene::PbrParams pbrC, uint32_t cc, int w, int h,
                int mode) {
    Impl* self = this;
    uint64_t g = gen;
    int mc = matrixCount;
    gpuscene::servicePost([self, g, skin = std::move(skin), camC, pbrC, cc,
                           w, h, mode, mc]() mutable {
      // #1884: mode0在途标志守卫 — 本job结束(含gen失效return/异常传播)必清,
      // 保证拖拽更新链永不卡死(update靠它判断能否投下一帧)
      struct SyncFlagGuard {
        std::atomic<bool>* f;
        ~SyncFlagGuard() { if (f) f->store(false); }
      } guard{mode == 0 ? &self->syncJobPending : nullptr};
      if (g != self->gen || !self->gpu) {
        self->fencePending.store(false);
        self->collectPosted.store(false);
        return;
      }
      gpuscene::RenderStats st;
      // deliverFrom = 本次drawFrame内部收集写入的buffer(上次mode1渲染目标)
      int deliverFrom = self->pendBuf;
      int buf = self->nextBuf;      // 本次渲染写入buffer(mode2不渲染)
      if (mode != 2) self->nextBuf = buf ^ 1;
      uint32_t* dst = mode == 2 ? nullptr : self->frame[buf].data();
      bool got = self->gpu->drawFrame(
          mode == 2 || skin.empty() || mc <= 0 ? nullptr : skin.data(), mc,
          camC, pbrC, cc, w, h, dst, mode, &st);
      self->stats = st;
      if (mode == 0) {
        self->pendBuf = -1;
        self->fencePending.store(false);
        // 同步帧直接写入buf — 即为最新
        if (got) {
          std::lock_guard<std::mutex> lk(self->frameMtx);
          self->frameIdx = buf;
          self->delivered.store(true);
        }
      } else if (mode == 1) {
        self->pendBuf = buf;
        self->fencePending.store(true);
        if (got && deliverFrom >= 0) {
          // 收集到上一帧 → 交付 (deliverFrom缓冲)
          std::lock_guard<std::mutex> lk(self->frameMtx);
          self->frameIdx = deliverFrom;
          self->delivered.store(true);
        }
      } else { // mode 2: 仅收集 — 成功则fence清零
        self->fencePending.store(!got);
        self->collectPosted.store(false);
        if (got && deliverFrom >= 0) {
          std::lock_guard<std::mutex> lk(self->frameMtx);
          self->frameIdx = deliverFrom;
          self->delivered.store(true);
        }
      }
    });
  }

  void consumeScene() {
    // 加载完成 → 相机自适应 + GPU build + 首帧同步渲染
    time = 0;
    firstFrame = true;
    lastAnimFrame = -1;
    lastRotStep = -1;
    cycleAllAnims = true;
    curAnim = scene && !scene->animations.empty() ? 0 : -1;
    frame[0].clear();
    frame[1].clear();
    {
      std::lock_guard<std::mutex> lk(frameMtx);
      frameIdx = 0;
    }
    pendBuf = -1;
    nextBuf = 1;
    fencePending.store(false);
    collectPosted.store(false);
    syncJobPending.store(false); // #1884: ++gen已使旧job自弃(其guard也会清)
    delivered.store(false);
    stats = gpuscene::RenderStats{};
    gpu = nullptr; // unload 已销毁旧实例
    if (!scene) return;
    cam.target[0] = scene->boundsCenter.x;
    cam.target[1] = scene->boundsCenter.y;
    cam.target[2] = scene->boundsCenter.z;
    // #1813: AABB 宽高双拟合（替代球面半径拟合）— 长条模型（如海豚
    // 身长≫身高）不再被推到 3~4 倍远导致"画面里只有一小块"。
    // 水平取 x/z 较大者覆盖任意 orbit 角度; 1.18 余量吸收动画摆动。
    float halfH = 0.5f * std::max(scene->boundsMax.y - scene->boundsMin.y,
                                  0.02f);
    float halfW = 0.5f * std::max(std::max(scene->boundsMax.x - scene->boundsMin.x,
                                           scene->boundsMax.z - scene->boundsMin.z),
                                  0.02f);
    // 渲染分辨率: 按三角形数自适应（大屏 fit 显示更大; 性能保护降档）
    if (scene->totalTriangles > 300000) { W = 960; H = 540; }
    else if (scene->totalTriangles > 50000) { W = 1280; H = 720; }
    else { W = 1920; H = 1080; }
    if (scene->totalTriangles > 1000000) { W = 640; H = 360; }
    float aspect = (float)W / (float)H;
    float tanY = std::tan(cam.fovY * 0.5f);
    float tanX = tanY * aspect; // fovX/2 的 tan
    float distV = halfH / tanY;
    float distH = halfW / tanX;
    cam.dist = std::max(distV, distH) * 1.18f;
    cam.yaw = 0.7f;
    cam.pitch = 0.32f;
    sceneRadius = scene->boundsRadius > 1e-6f ? scene->boundsRadius : 1.0f;
    frame[0].assign((size_t)W * H, 0);
    frame[1].assign((size_t)W * H, 0);

    // ---- GPU: build + 首帧同步渲染 (纯GPU, 无CPU回退) ----
    ++gen; // 使旧job全部自弃
    buildGpuDesc(*scene, gpuData);
    matrixCount = buildSkinTable(*scene, curAnim, time, worlds, vertXf,
                                 skinTable);
    if (!gpuscene::ensureService()) {
      dbgPrint("[fbx] GPU渲染服务不可用 — 无CPU回退, 渲染禁用 (元数据查询"
               "仍有效): %s\n", pendingPath.c_str());
      return; // gpu=null → getFrameRGBA空, 主循环走加载失败分支
    }
    uint64_t g = gen;
    Impl* self = this;
    gpuscene::BuildDesc* desc = &gpuData.desc;
    int mc = matrixCount;
    bool ok = gpuscene::servicePostWait([self, g, desc, mc]() {
      if (g != self->gen) return;
      self->gpu = new gpuscene::SceneGpu();
      if (!self->gpu->build(*desc)) {
        delete self->gpu;
        self->gpu = nullptr;
      }
    }, 8000);
    if (!ok || !gpu) {
      if (!ok) ++gen; // 超时: 作废迟到job (build失败已由gpu_scene内部日志)
      gpu = nullptr;
      dbgPrint("[fbx] GPU场景构建失败: %s\n", pendingPath.c_str());
      return;
    }
    // 首帧同步渲染 (mode 0) — 阻塞至像素就绪(main_dx11 update(0)后立即取帧)
    // 写入frame[0]; 主线程等待返回后自己置frameIdx=0 (无跨线程frameIdx读)
    std::vector<float> skin = skinTable;
    ok = gpuscene::servicePostWait([self, g, skin = std::move(skin),
                                    camC = cam, pbrC = pbr, cc = clearColor,
                                    w = W, h = H, mc]() mutable {
      if (g != self->gen || !self->gpu) return;
      gpuscene::RenderStats st;
      bool got = self->gpu->drawFrame(skin.data(), mc, camC, pbrC, cc, w, h,
                                      self->frame[0].data(), 0, &st);
      self->stats = st;
      if (got) self->delivered.store(true);
    }, 8000);
    if (!ok) {
      ++gen; // 迟到的首帧job自弃(其delivered置位无害但帧内容未定 → 弃)
      delivered.store(false);
      dbgPrint("[fbx] GPU首帧渲染超时: %s\n", pendingPath.c_str());
      return;
    }
    {
      std::lock_guard<std::mutex> lk(frameMtx);
      frameIdx = 0; // 首帧在frame[0]
    }
    pendBuf = -1;
    nextBuf = 1;
    firstFrame = false;
    lastAnimFrame = 0;
    lastRotStep = (int)(cam.yaw / fbxm::radians(2.0f));
  }

  void renderFrame(bool sync) {
    if (!scene || !gpu) return;
    buildSkinTable(*scene, curAnim, time, worlds, vertXf, skinTable);
    postDraw(skinTable, cam, pbr, clearColor, W, H, sync ? 0 : 1);
  }
};

FbxPlayer::FbxPlayer() : m_impl(std::make_unique<Impl>()) {}
FbxPlayer::~FbxPlayer() { unload(); }

bool FbxPlayer::loadAsync(const std::string& pathUtf8) {
  if (m_impl->loading.load()) return false;
  unload();
  auto scene = std::make_unique<fbx::FbxSceneData>();
  Impl* impl = m_impl.get();
  impl->pendingPath = pathUtf8;
  impl->abortFlag.store(false);
  impl->done.store(false);
  impl->loadOk.store(false);
  impl->loading.store(true);
  std::string path = pathUtf8;
  std::thread([impl, path, p = std::move(scene)]() mutable {
    std::unique_ptr<fbx::FbxSceneData> sc = std::move(p);
    fbx::FbxTextureKeyParams tk = impl->texKeysCopy();
    int uvSet = 0;
    {
      std::lock_guard<std::mutex> lk(impl->ckMtx);
      uvSet = impl->uvSetIdx;
    }
    bool ok = fbx::loadFbxScene(path, *sc, &impl->abortFlag, nullptr, uvSet);
    // #1873: 色度键素材适配 — 参数由 lua/RPC 预先设置, 加载完成后应用
    // (off 时零成本直通)
    if (ok && tk.on) fbx::applyTextureKeys(*sc, tk);
    if (impl->abortFlag.load()) {
      impl->loading.store(false);
      impl->done.store(true);
      impl->loadOk.store(false);
      return;
    }
    impl->scene = std::move(sc); // 仅本线程与消费点互斥（done 发布前）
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
  m_impl->stopWorker();
  ++m_impl->gen;                // 旧job自弃
  if (m_impl->gpu) {
    gpuscene::SceneGpu* p = m_impl->gpu;
    m_impl->gpu = nullptr;
    gpuscene::servicePost([p] { delete p; }); // FIFO: 在全部绘制job之后
  }
  m_impl->scene.reset();
  m_impl->loadedPath.clear();
  m_impl->frame[0].clear();
  m_impl->frame[1].clear();
  m_impl->gpuData = GpuSceneData{};
  m_impl->skinTable.clear();
  m_impl->matrixCount = 0;
  {
    std::lock_guard<std::mutex> lk(m_impl->frameMtx);
    m_impl->frameIdx = 0;
  }
  m_impl->pendBuf = -1;
  m_impl->nextBuf = 1;
  m_impl->fencePending.store(false);
  m_impl->collectPosted.store(false);
  m_impl->syncJobPending.store(false); // #1884: ++gen已使旧job自弃
  m_impl->delivered.store(false);
  m_impl->stats = gpuscene::RenderStats{};
  m_impl->time = 0;
  m_impl->firstFrame = true;
  m_impl->curAnim = -1;
}

void FbxPlayer::abortLoad() { m_impl->stopWorker(); }

bool FbxPlayer::isLoading() const { return m_impl->loading.load(); }

bool FbxPlayer::update(double dtSeconds) {
  Impl& I = *m_impl;
  // 加载完成消费点（主线程）
  if (I.done.exchange(false)) {
    I.loadedPath = I.loadOk.load() ? I.pendingPath : std::string();
    if (!I.loadOk.load()) {
      I.scene.reset();
      return false;
    }
    I.consumeScene();
  }
  if (!I.scene) return false;
  const bool animated = !I.scene->animations.empty();
  if (!I.paused && animated && I.curAnim >= 0) {
    const int nClips = (int)I.scene->animations.size();
    double dur = I.scene->animations[I.curAnim].duration;
    I.time += dtSeconds * I.speed;
    if (dur > 0) {
      if (I.loop) {
        // #1813: 循环轮播全部剪辑 — 当前剪辑播完自动进位下一剪辑
        // （clip0→clip1→…→clipN-1→clip0…）, 溢出时间跨剪辑进位不丢帧;
        // cycleAllAnims=false（手动 selectAnim 定格）时单剪辑环绕
        int guard = nClips + 1; // 防零时长剪辑死循环
        while (dur > 0 && I.time >= dur && guard-- > 0) {
          if (I.cycleAllAnims && nClips > 1) {
            I.time -= dur;
            I.curAnim = (I.curAnim + 1) % nClips;
            dur = I.scene->animations[I.curAnim].duration;
          } else {
            I.time -= dur * std::floor(I.time / dur);
          }
        }
        if (I.time < 0) I.time += dur;
      } else if (I.time > dur) {
        I.time = dur;
        I.paused = true;
      }
    }
  }
  if (I.autoRotate) { // 自动旋转独立于动画暂停（暂停时可继续转模型观察）
    // #1813: 0.45 rad/s(71s/圈)观感几乎静止("动画过慢"), 提速一倍 7s/圈
    I.cam.yaw += (float)(dtSeconds * 0.9);
    if (I.cam.yaw > fbxm::kPi * 2) I.cam.yaw -= fbxm::kPi * 2;
  }
  // WASD 游戏式持续移动(#1951): 按住每帧按 dt 推进(与帧率无关), 抬起停止。
  // 前后=视距指数缩放(W拉近/S拉远), 左右=视点沿屏幕水平轴平移(A左/D右)。
  if (I.keyMove[0] || I.keyMove[1] || I.keyMove[2] || I.keyMove[3]) {
    const float dt = (float)dtSeconds;
    const float lo = I.sceneRadius * 0.05f, hi = I.sceneRadius * 200.0f;
    if (I.keyMove[0] || I.keyMove[1]) {
      // 0.6/s → 按住1秒视距 ×e^0.6≈1.82 (拉近/拉远对称)
      const float dz = (I.keyMove[0] ? -0.6f : 0.0f) + (I.keyMove[1] ? 0.6f : 0.0f);
      I.cam.dist = fbxm::clampf(I.cam.dist * std::exp(dz * dt), lo, hi);
    }
    if (I.keyMove[2] || I.keyMove[3]) {
      const float cp = std::cos(I.cam.pitch), sp = std::sin(I.cam.pitch);
      const float cy = std::cos(I.cam.yaw), sy = std::sin(I.cam.yaw);
      const fbxm::Vec3 fwd = fbxm::normalize(fbxm::Vec3{-cp * sy, -sp, -cp * cy});
      const fbxm::Vec3 right = fbxm::normalize(fbxm::cross(fwd, {0, 1, 0}));
      const float k = (I.keyMove[2] ? 1.0f : 0.0f) - (I.keyMove[3] ? 1.0f : 0.0f);
      const float step = k * 0.8f * I.cam.dist * dt; // 每秒平移 0.8 视距
      I.cam.target[0] += right.x * step;
      I.cam.target[1] += right.y * step;
      I.cam.target[2] += right.z * step;
    }
    I.firstFrame = true; // needRender 每帧成立 → 按住期间持续重渲
  }
  // 帧内容变化检测（30fps 等效节流: 动画帧号 / 旋转步进任一变化才渲染;
  // #1813: 旋转步进 6°→2° — 自转提速后 6° 步进仅 8.5fps 会明显卡顿）
  int animFrame = animated && I.curAnim >= 0
                      ? (int)(I.time * I.scene->animations[I.curAnim].fps) : 0;
  int rotStep = (int)(I.cam.yaw / fbxm::radians(2.0f));
  bool needRender = I.firstFrame || animFrame != I.lastAnimFrame ||
                    rotStep != I.lastRotStep;
  if (needRender && I.gpu) {
    if (I.firstFrame) {
      // 强制重渲(拖拽/seek/PBR/相机变更 firstFrame=true) → 同步mode 0 即时
      // 反馈; steady态(动画/自动旋转) → 异步mode 1 (收集上一帧+渲染新帧)
      // #1884: mode0在途去重 — 上一个强制job未完成时本轮不投递(保持
      // firstFrame/lastAnimFrame/lastRotStep 原值), job完成后下一轮用最新
      // cam/skin重投 → GL队列至多1个强制帧, 拖拽延迟≤1帧GPU耗时(~50ms),
      // 根治高频投递洪泛队列导致的"画面滞后鼠标数秒/松手后继续转/迟钝"
      if (!I.syncJobPending.exchange(true)) {
        I.renderFrame(true);
        I.lastAnimFrame = animFrame;
        I.lastRotStep = rotStep;
        I.firstFrame = false;
      }
    } else {
      I.renderFrame(false);
      I.lastAnimFrame = animFrame;
      I.lastRotStep = rotStep;
    }
  } else if (!needRender && I.gpu && I.fencePending.load() &&
             !I.collectPosted.load()) {
    // 渲染停止(暂停/静态)且有挂起fence → 投收集job交付最后一帧
    // (在途去重: 主循环空转数千轮/秒时防GL队列洪泛)
    I.collectPosted.store(true);
    I.postDraw(std::vector<float>(), I.cam, I.pbr, I.clearColor, I.W, I.H, 2);
  }
  // #1813: 无新帧恒返回 false — 旧实现返回 changed=true 使主循环把重复帧
  // 当新帧全速空转(数千轮/秒), 渲染后 currentTime 立即刷新令 dtFb 碎片化,
  // 既白耗 CPU 又把动画时间基切碎(与 dt 时钟修复配套)
  return I.delivered.exchange(false);
}

const uint8_t* FbxPlayer::getFrameRGBA() const {
  Impl& I = *m_impl;
  std::lock_guard<std::mutex> lk(I.frameMtx);
  return I.frame[I.frameIdx].empty() ? nullptr
                                     : (const uint8_t*)I.frame[I.frameIdx].data();
}
int FbxPlayer::getWidth() const { return m_impl->W; }
int FbxPlayer::getHeight() const { return m_impl->H; }
bool FbxPlayer::isAnimated() const {
  return m_impl->scene && !m_impl->scene->animations.empty();
}
bool FbxPlayer::isLoaded() const { return m_impl->scene != nullptr; }
void FbxPlayer::reset() { unload(); }

void FbxPlayer::setPaused(bool p) { m_impl->paused = p; }
bool FbxPlayer::isPaused() const { return m_impl->paused; }
void FbxPlayer::setSpeed(double s) {
  m_impl->speed = s < 0.25 ? 0.25 : (s > 4.0 ? 4.0 : s);
}
double FbxPlayer::getSpeed() const { return m_impl->speed; }
void FbxPlayer::setLoop(bool on) { m_impl->loop = on; }
bool FbxPlayer::isLooped() const { return m_impl->loop; }
double FbxPlayer::duration() const {
  if (!m_impl->scene || m_impl->curAnim < 0 ||
      m_impl->curAnim >= (int)m_impl->scene->animations.size())
    return 0;
  return m_impl->scene->animations[m_impl->curAnim].duration;
}
double FbxPlayer::position() const { return m_impl->time; }
void FbxPlayer::seek(double tSeconds) {
  double d = duration();
  m_impl->time = d > 0 ? fbxm::clampf((float)tSeconds, 0.0f, (float)d) : 0;
  m_impl->firstFrame = true; // 立即重渲染
}
void FbxPlayer::stepFrame(int dir) {
  double step = 1.0 / 30.0;
  double d = duration();
  double t = m_impl->time + dir * step;
  m_impl->time = d > 0 ? fbxm::clampf((float)t, 0.0f, (float)d) : 0;
  m_impl->firstFrame = true;
}
int FbxPlayer::currentFrame() const { return (int)(m_impl->time * 30.0); }
int FbxPlayer::totalFrames() const {
  double d = duration();
  return d > 0 ? (int)(d * 30.0) + 1 : 1;
}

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
  if (!m_impl->scene) return;
  int n = (int)m_impl->scene->animations.size();
  if (i >= n) i = n - 1;
  if (i < -1) i = n > 0 ? 0 : -1;
  if (i != m_impl->curAnim) {
    m_impl->curAnim = i;
    m_impl->time = 0;
    m_impl->firstFrame = true;
  }
  // #1813: 手动选择定格单剪辑; selectAnim(-1)=bind pose 后恢复轮播由
  // consumeScene（重载文件）负责
  m_impl->cycleAllAnims = i < 0;
}
int FbxPlayer::currentAnim() const { return m_impl->curAnim; }

void FbxPlayer::setAutoRotate(bool on) { m_impl->autoRotate = on; }
bool FbxPlayer::isAutoRotate() const { return m_impl->autoRotate; }
void FbxPlayer::orbitDrag(float dx, float dy) {
  Impl& I = *m_impl;
  if (!I.scene) return;
  I.cam.yaw += dx * 0.008f;
  I.cam.pitch = fbxm::clampf(I.cam.pitch + dy * 0.006f, -1.45f, 1.45f);
  I.firstFrame = true;
}

// #1873(风主"固定角度对齐参考图"): 相机绝对定位 — dist/yaw/pitch/fovY 一次设置,
// 与 consumeScene 的 fit 相机独立(手动设置后 update 不再覆盖, fit 仅在加载时)。
void FbxPlayer::setCam(float dist, float yaw, float pitch, float fovYDeg) {
  Impl& I = *m_impl;
  if (!I.scene) return;
  if (dist > 0.0f) I.cam.dist = dist;
  I.cam.yaw = yaw;
  I.cam.pitch = fbxm::clampf(pitch, -1.45f, 1.45f);
  if (fovYDeg > 1.0f && fovYDeg < 179.0f)
    I.cam.fovY = fbxm::radians(fovYDeg);
  I.firstFrame = true;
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
  I.cam.target[0] = x;
  I.cam.target[1] = y;
  I.cam.target[2] = z;
  I.firstFrame = true;
}
void FbxPlayer::setKeyMove(int dir, bool down) {
  Impl& I = *m_impl;
  if (!I.scene || dir < 0 || dir > 3) return;
  I.keyMove[dir] = down;
}

void FbxPlayer::getCamTarget(float out[3]) const {
  const Impl& I = *m_impl;
  out[0] = I.cam.target[0];
  out[1] = I.cam.target[1];
  out[2] = I.cam.target[2];
}

double FbxPlayer::lastRenderMs() const { return m_impl->stats.lastMs; }

// #1873(风主): PBR 参数设置 — fbx 渲染 PS 与粒子系统鱼群/昆虫一致化
void FbxPlayer::setPbrParams(const fbxr::RenderPbrParams& p) {
  Impl& I = *m_impl;
  I.pbr = p;
  I.firstFrame = true;
}
const fbxr::RenderPbrParams& FbxPlayer::pbrParams() const {
  return m_impl->pbr;
}

// #1873(风主): 清屏色 (默认黑底; 参考图灰底对齐/嵌入合成透明用)
void FbxPlayer::setClearColor(uint32_t argb) {
  Impl& I = *m_impl;
  I.clearColor = argb;
  I.firstFrame = true;
}
uint32_t FbxPlayer::getClearColor() const { return m_impl->clearColor; }

// #1873(风主): 通用色度键素材适配 — 已加载场景时立即重处理(key+dilate+mip
// 重建); 加载中则仅存参数(load 线程完成解析后应用)。参数未变不重处理。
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
  if (changed && I.scene && p.on) fbx::applyTextureKeys(*I.scene, p);
  if (changed) I.firstFrame = true;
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
  if (changed && I.scene && p.on) fbx::applyTextureKeys(*I.scene, p);
  if (changed) I.firstFrame = true;
}

// #1815: 网格快照 — bind pose 合并网格 → 归一化8分量顶点流(粒子特效用)
bool FbxPlayer::meshSnapshot(std::vector<float>& verts8, int maxTris) const {
  Impl& I = *m_impl;
  verts8.clear();
  if (!I.scene || I.scene->meshes.empty()) return false;
  const auto& s = *I.scene;
  // 归一化域: 世界包围球 → [-0.5, 0.5]³ (与粒子mesh单位空间一致)
  fbxm::Vec3 c = s.boundsCenter;
  float r = s.boundsRadius > 1e-6f ? s.boundsRadius : 1.0f;
  float inv = 0.5f / r;
  // 总三角形数(meshes求和)
  size_t totalTris = 0;
  for (const auto& m : s.meshes) totalTris += m.vertexCount / 3;
  if (totalTris == 0) return false;
  // 均匀抽样步长(maxTris=0 → 全量)
  size_t stride = 1;
  if (maxTris > 0 && totalTris > (size_t)maxTris)
    stride = (totalTris + maxTris - 1) / maxTris;
  verts8.reserve((totalTris / stride + 1) * 3 * 8);
  size_t triCursor = 0;      // 全局三角形游标(抽样对齐)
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

// ----------------------------------------------------------------------------
// #1833: 离屏 FBX 缩略图（预览条/缩略图后台线程; 独立临时场景, 不碰 FbxPlayer）
// #1876: GPU渲染 (通用架构 gpuscene; 纯GPU, GPU不可用返回 false)
// ----------------------------------------------------------------------------
bool renderFbxThumbnail(const std::string& pathUtf8, int maxDim,
                        std::vector<uint8_t>& outRgba, int& outW, int& outH,
                        const std::atomic<bool>* abortFlag) {
  outRgba.clear();
  outW = outH = 0;
  // 输出高度封顶 [96,256]: 预览条最大档 256（1:1 无放大显示）, 下限防滥用
  if (maxDim < 96) maxDim = 96;
  if (maxDim > 256) maxDim = 256;

  fbx::FbxSceneData s;
  if (!fbx::loadFbxScene(pathUtf8, s, abortFlag)) return false;
  if (s.meshes.empty() || s.totalTriangles == 0) return false;
  if (!gpuscene::ensureService()) {
    dbgPrint("[fbx缩略图] GPU渲染服务不可用: %s\n", pathUtf8.c_str());
    return false;
  }

  // 输出 16:9（与查看器同 aspect; 预览条 MAX_ASPECT=2.5 之内）
  const int oH = maxDim;
  const int oW = oH * 16 / 9;
  // 超采样: ≤10万三角形 2x + 2x2 box 下采样抗锯齿; 大模型 1x（成本保护,
  // 细节密锯齿反而不显）
  const int ss = s.totalTriangles <= 100000 ? 2 : 1;
  const int W = oW * ss, H = oH * ss;

  // 相机取景: 与 Impl::consumeScene 完全同参 — AABB 宽高双拟合 + 1.18 余量
  // （长条模型不被推远）+ 固定 yaw/pitch/fovY, 缩略图与查看器观感一致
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
  const float tanX = tanY * aspect; // fovX/2 的 tan
  cam.dist = std::max(halfH / tanY, halfW / tanX) * 1.18f;
  cam.yaw = 0.7f;
  cam.pitch = 0.32f;

  // 首帧姿态: 有动画取 clip0 t=0（= 查看器打开时的首帧）, 无动画 bind pose
  const int clip = s.animations.empty() ? -1 : 0;
  GpuSceneData data;
  buildGpuDesc(s, data);
  std::vector<fbxm::Mat4> worlds, vertXf;
  std::vector<float> table;
  int mc = buildSkinTable(s, clip, 0.0, worlds, vertXf, table);

  // GPU渲染一帧（同步; 与查看器一致的黑底不透明）
  std::vector<uint32_t> frame((size_t)W * H);
  // #1954: 建毁均在GL线程内 — 原栈对象在调用线程(无GL上下文)析构时
  // destroyGl 调 glDelete*, NVIDIA驱动入口解引用空上下文 → nvoglv64崩溃
  // (读0xEE0, 每次--gen-thumb确定性复现); 同 renderSceneOffscreen 模式
  auto gpu = std::make_unique<gpuscene::SceneGpu>();
  gpuscene::PbrParams pbrDft; // 出厂默认 (原 renderScene pbr=nullptr 同义)
  bool ok = gpuscene::servicePostWait([&]() {
    if (!gpu->build(data.desc)) { gpu->destroy(); return; }
    gpuscene::RenderStats st;
    gpu->drawFrame(table.data(), mc, cam, pbrDft, 0xFF000000u, W, H,
                   frame.data(), 0, &st);
    gpu->destroy();
  }, 8000);
  if (!ok) {
    // 超时时迟到job可能仍在GL线程使用impl_ — 此处析构会与之竞态,
    // release放行(迟到job结束时自行gpu->destroy(), 壳对象泄漏无害)
    gpu.release();
    dbgPrint("[fbx缩略图] GPU渲染失败/超时: %s\n", pathUtf8.c_str());
    return false;
  }

  // 输出 RGBA8 字节流（uint32 小端内存序 = [R,G,B,A] → 直通上传纹理;
  // 帧为预乘alpha, 不透明背景下采样与直通等价, DX11预乘混合语义正确）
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
        for (int sh = 0; sh <= 24; sh += 8) { // 2x2 box: 逐通道平均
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
// #1877(风主): 单模型/全场景离屏渲染 — model.render 核心实现
// (头注释见 fbx_player.h; 场景来自共享缓存, 与查看器/缩略图同一GPU管线)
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
  if (!gpuscene::ensureService()) {
    dbgPrint("[model.render] GPU渲染服务不可用\n");
    return false;
  }

  // 姿态评估(全场景矩阵表 — 单模型蒙皮索引直通)
  std::vector<fbxm::Mat4> worlds, vertXf;
  std::vector<float> table;
  int mc = buildSkinTable(s, clipIdx, time, worlds, vertXf, table);

  // 自动取景: 过滤后网格的**真实渲染包围** — 与VS蒙皮逐项同构的CPU精确
  // 计算(矩阵表已含骨骼蒙皮/节点姿态×geometryToWorld全语义):
  //   weighted顶点 → Σw·M[boneIdx]·p (同vs_scene_mesh 4权重展开)
  //   非weighted顶点 → M[N+meshIdx]·p (槽位矩阵)
  // (#1877修复: 旧实现 worlds[node]×bindWorldCenter — bindWorldCenter已是
  //  世界空间(fbx_model.cpp绑定段), 静态场景worlds非identity → 双重变换
  //  → 取景瞄空 → 单mesh渲染全clear色)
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
    const size_t stride = std::max<size_t>(totalV / 65536, 1); // 大场景采样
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
          if (tw <= 0) continue;   // 零权重退化顶点(VS处P=0)不参与取景
          w = acc;
        } else {
          w = fbxm::mat4TransformPoint(slot, p);
        }
        bxn = std::min(bxn, w.x); bxx = std::max(bxx, w.x);
        byn = std::min(byn, w.y); byx = std::max(byx, w.y);
        bzn = std::min(bzn, w.z); bzx = std::max(bzx, w.z);
        any = true;
      }
    }
    if (any) {
      // 宽高双拟合 + 1.18 余量(与查看器consumeScene/renderFbxThumbnail同参)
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

  GpuSceneData data;
  buildGpuDesc(s, data, meshIdx);

  // GPU渲染一帧(同步mode0; SceneGpu建/毁均在GL线程内 — 资源生命周期正确)
  outPixels.assign((size_t)outW * outH, 0);
  auto gpu = std::make_unique<gpuscene::SceneGpu>();
  gpuscene::RenderStats st;
  bool ok = gpuscene::servicePostWait([&]() {
    if (!gpu->build(data.desc)) { gpu->destroy(); return; }
    gpu->drawFrame(table.data(), mc, cam, pbr, clearColorArgb, outW, outH,
                   outPixels.data(), 0, &st);
    gpu->destroy();
  }, 15000);
  if (ok && camOut) *camOut = cam;
  return ok;
}
