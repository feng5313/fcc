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
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // Sleep（同步load轮询）
#endif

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
  struct Posed {
    std::vector<float> px, py, pz, nx, ny, nz;
  };
  std::vector<Posed> posedBuf;
  std::vector<fbxr::PosedMesh> posedMeshes;
  fbxr::Camera cam;
  bool autoRotate = true;
  int lastAnimFrame = -1;
  int lastRotStep = -1;
  bool firstFrame = true;
  fbxr::RenderStats stats;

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
    fbx::evaluatePose(s, curAnim, time, worlds);
    fbx::computeSkinMatrices(s, worlds, vertXf);
    // 先蒙皮填充缓冲, 再取稳定指针构建 posedMeshes（顺序不可反: 空缓冲
    // data()=nullptr 且 resize 会改变指针）
    if (posedBuf.size() != s.meshes.size()) posedBuf.resize(s.meshes.size());
    for (size_t i = 0; i < s.meshes.size(); ++i) {
      if (s.meshes[i].skinned) {
        fbx::skinMesh(s.meshes[i], vertXf, posedBuf[i].px, posedBuf[i].py,
                      posedBuf[i].pz, posedBuf[i].nx, posedBuf[i].ny,
                      posedBuf[i].nz);
      }
    }
    posedMeshes.clear();
    posedMeshes.reserve(s.meshes.size());
    for (size_t i = 0; i < s.meshes.size(); ++i) {
      fbxr::PosedMesh pm;
      pm.mesh = &s.meshes[i];
      if (s.meshes[i].skinned) {
        pm.px = posedBuf[i].px.data();
        pm.py = posedBuf[i].py.data();
        pm.pz = posedBuf[i].pz.data();
        pm.nx = posedBuf[i].nx.data();
        pm.ny = posedBuf[i].ny.data();
        pm.nz = posedBuf[i].nz.data();
      } else {
        pm.px = s.meshes[i].px.data();
        pm.py = s.meshes[i].py.data();
        pm.pz = s.meshes[i].pz.data();
        pm.nx = s.meshes[i].nx.data();
        pm.ny = s.meshes[i].ny.data();
        pm.nz = s.meshes[i].nz.data();
      }
      posedMeshes.push_back(pm);
    }
    fbxr::renderScene(posedMeshes, s.materials, s.textures, cam, frame.data(),
                      W, H, zbuf.data(), &stats, 0xFF000000u); // #1813: 黑色背景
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
    bool ok = fbx::loadFbxScene(path, *sc, &impl->abortFlag);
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

double FbxPlayer::lastRenderMs() const { return m_impl->stats.lastMs; }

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
