// ============================================================================
// fbx_player.cpp — FBX 模型查看播放器实现（#1773）
// ============================================================================
#include "fbx_player.h"

#include "fbx_model.h"
#include "fbx_render.h"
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
// #1833: 姿态评估 + 蒙皮 + posed mesh 流组装 — renderFrame 与离屏缩略图共用
// （单一事实源; clipIdx<0 = bind pose）
// 注意: 先蒙皮填充 scratch, 再取稳定指针组装 out（空缓冲 data()=nullptr
// 且 resize 会改变指针, 顺序不可反）
// ----------------------------------------------------------------------------
namespace {
struct PosedScratch {
  std::vector<float> px, py, pz, nx, ny, nz;
};
void buildPosedMeshes(const fbx::FbxSceneData& s, int clipIdx, double time,
                      std::vector<fbxm::Mat4>& worlds,
                      std::vector<fbxm::Mat4>& vertXf,
                      std::vector<PosedScratch>& scratch,
                      std::vector<fbxr::PosedMesh>& out) {
  fbx::evaluatePose(s, clipIdx, time, worlds);
  fbx::computeSkinMatrices(s, worlds, vertXf);
  if (scratch.size() != s.meshes.size()) scratch.resize(s.meshes.size());
  for (size_t i = 0; i < s.meshes.size(); ++i) {
    if (s.meshes[i].skinned) {
      fbx::skinMesh(s.meshes[i], vertXf, scratch[i].px, scratch[i].py,
                    scratch[i].pz, scratch[i].nx, scratch[i].ny,
                    scratch[i].nz);
    }
  }
  out.clear();
  out.reserve(s.meshes.size());
  for (size_t i = 0; i < s.meshes.size(); ++i) {
    fbxr::PosedMesh pm;
    pm.mesh = &s.meshes[i];
    if (s.meshes[i].skinned) {
      pm.px = scratch[i].px.data();
      pm.py = scratch[i].py.data();
      pm.pz = scratch[i].pz.data();
      pm.nx = scratch[i].nx.data();
      pm.ny = scratch[i].ny.data();
      pm.nz = scratch[i].nz.data();
    } else {
      pm.px = s.meshes[i].px.data();
      pm.py = s.meshes[i].py.data();
      pm.pz = s.meshes[i].pz.data();
      pm.nx = s.meshes[i].nx.data();
      pm.ny = s.meshes[i].ny.data();
      pm.nz = s.meshes[i].nz.data();
    }
    out.push_back(pm);
  }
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

  // 渲染
  int W = 768, H = 432;
  std::vector<uint32_t> frame;
  std::vector<float> zbuf;
  std::vector<fbxm::Mat4> worlds, vertXf;
  std::vector<PosedScratch> posedBuf;   // #1833: 与 buildPosedMeshes 共用类型
  std::vector<fbxr::PosedMesh> posedMeshes;
  fbxr::Camera cam;
  bool autoRotate = true;
  int lastAnimFrame = -1;
  int lastRotStep = -1;
  bool firstFrame = true;
  fbxr::RenderStats stats;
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

  void consumeScene() {
    // 加载完成 → 相机自适应 + 首帧
    time = 0;
    firstFrame = true;
    lastAnimFrame = -1;
    lastRotStep = -1;
    cycleAllAnims = true;
    curAnim = scene && !scene->animations.empty() ? 0 : -1;
    if (scene) {
      cam.target = scene->boundsCenter;
      // #1813: AABB 宽高双拟合（替代球面半径拟合）— 长条模型（如海豚
      // 身长≫身高）不再被推到 3~4 倍远导致"画面里只有一小块"。
      // 水平取 x/z 较大者覆盖任意 orbit 角度; 1.18 余量吸收动画摆动。
      float halfH = 0.5f * std::max(scene->boundsMax.y - scene->boundsMin.y,
                                    0.02f);
      float halfW = 0.5f * std::max(std::max(scene->boundsMax.x - scene->boundsMin.x,
                                             scene->boundsMax.z - scene->boundsMin.z),
                                    0.02f);
      // 软渲染分辨率: 按三角形数自适应（大屏 fit 显示更大; 性能保护降档）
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
      frame.assign((size_t)W * H, 0);
      zbuf.assign((size_t)W * H, 1.0f);
      posedBuf.clear();
      posedMeshes.clear();
    }
  }

  void renderFrame() {
    if (!scene) return;
    const fbx::FbxSceneData& s = *scene;
    // #1833: 姿态评估+蒙皮+组装 提取到 buildPosedMeshes（与离屏缩略图共用）
    buildPosedMeshes(s, curAnim, time, worlds, vertXf, posedBuf, posedMeshes);
    fbxr::renderScene(posedMeshes, s.materials, s.textures, cam, frame.data(),
                      W, H, zbuf.data(), &stats, clearColor, &pbr); // #1873: 清屏色 rpc 可设(默认黑底)
  }

  void stopWorker() {
    abortFlag.store(true);
    if (worker.joinable()) worker.join();
    loading.store(false);
    done.store(false);
    abortFlag.store(false);
    pendingPath.clear();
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
  m_impl->scene.reset();
  m_impl->loadedPath.clear();
  m_impl->posedBuf.clear();
  m_impl->posedMeshes.clear();
  m_impl->frame.clear();
  m_impl->zbuf.clear();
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
  // 帧内容变化检测（30fps 等效节流: 动画帧号 / 旋转步进任一变化才渲染;
  // #1813: 旋转步进 6°→2° — 自转提速后 6° 步进仅 8.5fps 会明显卡顿）
  int animFrame = animated && I.curAnim >= 0
                      ? (int)(I.time * I.scene->animations[I.curAnim].fps) : 0;
  int rotStep = (int)(I.cam.yaw / fbxm::radians(2.0f));
  bool needRender = I.firstFrame || animFrame != I.lastAnimFrame ||
                    rotStep != I.lastRotStep;
  if (needRender) {
    I.renderFrame();
    I.lastAnimFrame = animFrame;
    I.lastRotStep = rotStep;
    I.firstFrame = false;
    return true;
  }
  // #1813: 无新帧恒返回 false — 旧实现返回 changed=true 使主循环把重复帧
  // 当新帧全速空转(数千轮/秒), 渲染后 currentTime 立即刷新令 dtFb 碎片化,
  // 既白耗 CPU 又把动画时间基切碎(与 dt 时钟修复配套)
  return false;
}

const uint8_t* FbxPlayer::getFrameRGBA() const {
  return m_impl->frame.empty() ? nullptr : (const uint8_t*)m_impl->frame.data();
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
  I.cam.target = {x, y, z};
  I.firstFrame = true;
}
void FbxPlayer::getCamTarget(float out[3]) const {
  const Impl& I = *m_impl;
  out[0] = I.cam.target.x;
  out[1] = I.cam.target.y;
  out[2] = I.cam.target.z;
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

// #1873(风主): 清屏色 (默认黑底; 参考图灰底对齐/鱼缸嵌入透明用)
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
    for (int k = 0; k < 3; k++) {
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
    for (size_t t = 0; t < meshTris; t++, triCursor++) {
      if ((triCursor % stride) == 0) emitTri(m, t * 3);
    }
  }
  return !verts8.empty();
}

// ----------------------------------------------------------------------------
// #1833: 离屏 FBX 缩略图（预览条/缩略图后台线程; 独立临时场景, 不碰 FbxPlayer）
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

  // 输出 16:9（与查看器同 aspect; 预览条 MAX_ASPECT=2.5 之内）
  const int oH = maxDim;
  const int oW = oH * 16 / 9;
  // 超采样: ≤10万三角形 2x（软光栅无 MSAA, 缩略图下边缘锯齿明显 → 4x SSAA
  // + 2x2 box）; 大模型 1x（渲染成本保护, 细节密锯齿反而不显）
  const int ss = s.totalTriangles <= 100000 ? 2 : 1;
  const int W = oW * ss, H = oH * ss;

  // 相机取景: 与 Impl::consumeScene 完全同参 — AABB 宽高双拟合 + 1.18 余量
  // （长条模型不被推远）+ 固定 yaw/pitch/fovY, 缩略图与查看器观感一致
  fbxr::Camera cam;
  cam.target = s.boundsCenter;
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
  std::vector<fbxm::Mat4> worlds, vertXf;
  std::vector<PosedScratch> scratch;
  std::vector<fbxr::PosedMesh> posed;
  buildPosedMeshes(s, clip, 0.0, worlds, vertXf, scratch, posed);

  std::vector<uint32_t> frame((size_t)W * H);
  std::vector<float> zbuf((size_t)W * H, 1.0f);
  // 与查看器一致的黑底不透明（renderScene 进程级互斥, 可与主线程渲染并发）
  fbxr::renderScene(posed, s.materials, s.textures, cam, frame.data(), W, H,
                    zbuf.data(), nullptr, 0xFF000000u);

  // 输出 RGBA8 字节流（uint32 小端内存序 = [R,G,B,A] → 直通上传纹理）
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
