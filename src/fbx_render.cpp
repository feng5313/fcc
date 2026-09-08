// ============================================================================
// fbx_render.cpp — FBX CPU 软光栅化渲染器实现（#1773）
//
// 管线: ①顶点变换(world→view→proj→clip, job=mesh) ②三角形装配(剔除+AABB)
//   ③tile binning(单线程) ④tile 行并行光栅化(edge function 增量 +
//   透视校正插值 + early-z + 双线性 mip 采样 + 三点光照 Blinn-Phong)
// 输出预乘 alpha（透明背景 rgb=0）。
// ============================================================================
#include "fbx_render.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace fbxr {

// ----------------------------------------------------------------------------
// 轻量持久线程池（渲染/蒙皮共用; 懒启动, 进程级生命周期）
// ----------------------------------------------------------------------------
namespace {

struct ThreadPool {
  std::vector<std::thread> workers;
  std::mutex mtx;
  std::condition_variable cvWork, cvDone;
  int pendingJobs = 0;
  int totalJobs = 0;
  int nextJob = 0;
  void (*fn)(int, void*) = nullptr;
  void* ctx = nullptr;
  bool quitting = false;

  void lazyStart() {
    if (!workers.empty()) return;
    int hw = (int)std::thread::hardware_concurrency();
    if (hw <= 0) hw = 1;
    int n = std::min(8, std::max(1, hw - 1)); // 留 1 核给系统
    for (int i = 0; i < n; ++i) {
      workers.emplace_back([this] {
        for (;;) {
          int job;
          {
            std::unique_lock<std::mutex> lk(mtx);
            cvWork.wait(lk, [this] { return quitting || fn != nullptr; });
            if (quitting) return;
            if (nextJob >= totalJobs) continue;
            job = nextJob++;
          }
          fn(job, ctx);
          {
            std::lock_guard<std::mutex> lk(mtx);
            if (--pendingJobs == 0) cvDone.notify_all();
          }
        }
      });
    }
  }

  void run(void (*f)(int, void*), void* context, int jobsCount) {
    lazyStart();
    if (jobsCount <= 0) return;
    if (workers.empty()) {
      for (int i = 0; i < jobsCount; ++i) f(i, context);
      return;
    }
    {
      std::lock_guard<std::mutex> lk(mtx);
      fn = f; ctx = context;
      nextJob = 0; totalJobs = jobsCount; pendingJobs = jobsCount;
    }
    cvWork.notify_all();
    for (;;) { // 主线程参与
      int job;
      {
        std::lock_guard<std::mutex> lk(mtx);
        if (nextJob >= totalJobs) break;
        job = nextJob++;
      }
      f(job, context);
      {
        std::lock_guard<std::mutex> lk(mtx);
        if (--pendingJobs == 0) cvDone.notify_all();
      }
    }
    std::unique_lock<std::mutex> lk(mtx);
    cvDone.wait(lk, [this] { return pendingJobs == 0; });
    fn = nullptr; ctx = nullptr;
  }

  ~ThreadPool() {
    {
      std::lock_guard<std::mutex> lk(mtx);
      quitting = true;
    }
    cvWork.notify_all();
    for (auto& t : workers) if (t.joinable()) t.join();
  }
};

ThreadPool& pool() {
  static ThreadPool p;
  return p;
}

} // namespace

int workerThreadCount() {
  pool().lazyStart();
  return 1 + (int)pool().workers.size();
}

// ----------------------------------------------------------------------------
// 相机
// ----------------------------------------------------------------------------
fbxm::Vec3 Camera::eyePos() const {
  float cp = std::cos(pitch), sp = std::sin(pitch);
  float cy = std::cos(yaw), sy = std::sin(yaw);
  return target + fbxm::Vec3{dist * cp * sy, dist * sp, dist * cp * cy};
}

fbxm::Mat4 Camera::viewProj(float aspect, float zNear, float zFar) const {
  fbxm::Mat4 view = fbxm::mat4LookAt(eyePos(), target, {0, 1, 0});
  fbxm::Mat4 proj = fbxm::mat4Perspective(fovY, aspect, zNear, zFar);
  return fbxm::mat4Mul(proj, view);
}

// ----------------------------------------------------------------------------
// 光栅化数据
// ----------------------------------------------------------------------------
namespace {

constexpr int kTile = 32;

// 屏幕空间顶点（透视校正: 存 1/w 与 attr/w）
struct SVtx {
  float x, y;         // 像素坐标
  float invW;         // 1/w（0 = 近平面后方标记）
  float z;            // NDC 深度
  float u, v;         // uv * invW
  float nx, ny, nz;   // normal * invW
  uint32_t color;
};

struct TriRefs {
  uint32_t a, b, c;
  const fbx::FbxMaterial* mat;
  const fbx::FbxTexture* tex;
};

struct RastCtx {
  const std::vector<PosedMesh>* meshes = nullptr;
  const std::vector<fbx::FbxMaterial>* materials = nullptr;
  const std::vector<fbx::FbxTexture>* textures = nullptr;
  fbxm::Mat4 vp;
  fbxm::Vec3 camDir{0, 0, -1};
  int W = 0, H = 0;
  uint32_t* rgba = nullptr;
  float* zbuf = nullptr;
  std::vector<SVtx> verts;
  std::vector<TriRefs> tris;                       // 紧凑化后
  std::vector<std::pair<uint32_t, uint32_t>> meshVertRange; // 每 mesh 顶点区间
  std::vector<uint32_t> meshTriCount;              // 每 mesh 实际三角形数（job 填）
  std::vector<TriRefs> trisRaw;                    // 每 mesh 预留段（容量 n/3）
  std::vector<uint32_t> binOffsets;
  std::vector<uint32_t> binTris;
  int tilesX = 0, tilesY = 0;
};

// ---- 贴图双线性 + mip ----
struct TexSampler {
  const fbx::FbxTexture* t;
  inline uint32_t sample(float u, float v, float footprint) const {
    if (!t || t->w <= 0) return 0xFFFFFFFFu;
    int mip = 0;
    if (footprint > 1.0f && t->mipCount > 1) {
      float l = std::log2(footprint);
      mip = l > 0 ? std::min(t->mipCount - 1, (int)l) : 0;
    }
    int mw = std::max(1, t->w >> mip), mh = std::max(1, t->h >> mip);
    int off = t->mipOffsets[mip];
    float fx = u * mw - 0.5f;
    float fy = (1.0f - v) * mh - 0.5f; // FBX uv 左下原点 → 图像行序翻转
    int x0 = (int)fx, y0 = (int)fy;
    float ax = fx - x0, ay = fy - y0;
    auto px = [&](int x, int y) -> uint32_t {
      if (x < 0) x = 0; else if (x >= mw) x = mw - 1;
      if (y < 0) y = 0; else if (y >= mh) y = mh - 1;
      return t->rgba[(size_t)off + (size_t)y * mw + x];
    };
    uint32_t c00 = px(x0, y0), c10 = px(x0 + 1, y0);
    uint32_t c01 = px(x0, y0 + 1), c11 = px(x0 + 1, y0 + 1);
    auto lerp8 = [](uint32_t A, uint32_t B, float t) -> uint32_t {
      float s = 1.0f - t;
      uint32_t r = (uint32_t)((A & 0xFF) * s + (B & 0xFF) * t + 0.5f);
      uint32_t g = (uint32_t)(((A >> 8) & 0xFF) * s + ((B >> 8) & 0xFF) * t + 0.5f);
      uint32_t b = (uint32_t)(((A >> 16) & 0xFF) * s + ((B >> 16) & 0xFF) * t + 0.5f);
      uint32_t a = (uint32_t)(((A >> 24) & 0xFF) * s + ((B >> 24) & 0xFF) * t + 0.5f);
      return r | (g << 8) | (b << 16) | (a << 24);
    };
    uint32_t top = lerp8(c00, c10, ax);
    uint32_t bot = lerp8(c01, c11, ax);
    return lerp8(top, bot, ay);
  }
};

// ---- 三点光照 Blinn-Phong ----
inline uint32_t shadePixel(float nx, float ny, float nz, uint32_t texel,
                           uint32_t vcol, const fbx::FbxMaterial& mat,
                           const fbxm::Vec3& camDir) {
  float len = std::sqrt(nx * nx + ny * ny + nz * nz);
  if (len > 1e-9f) { float inv = 1.0f / len; nx *= inv; ny *= inv; nz *= inv; }
  auto c8 = [](uint32_t c, int sh) { return ((c >> sh) & 0xFF) * (1.0f / 255.0f); };
  float ar = mat.baseColor[0] * c8(texel, 0) * c8(vcol, 0);
  float ag = mat.baseColor[1] * c8(texel, 8) * c8(vcol, 8);
  float ab = mat.baseColor[2] * c8(texel, 16) * c8(vcol, 16);
  const fbxm::Vec3 L1 = fbxm::normalize({0.5f, 0.8f, 0.55f});
  const fbxm::Vec3 L2 = fbxm::normalize({-0.6f, 0.15f, 0.3f});
  const fbxm::Vec3 L3 = fbxm::normalize({-0.2f, 0.4f, -0.8f});
  float diff = 0, specSum = 0;
  float r1 = std::max(0.02f, 1.0f - mat.roughness);
  float shininess = 4.0f + 508.0f * r1 * r1;
  float specK = 0.30f * r1;
  auto addLight = [&](const fbxm::Vec3& L, float power, float sp) {
    float ndl = nx * L.x + ny * L.y + nz * L.z;
    if (ndl <= 0) return;
    diff += ndl * power;
    float hx = L.x + camDir.x, hy = L.y + camDir.y, hz = L.z + camDir.z;
    float hl = std::sqrt(hx * hx + hy * hy + hz * hz);
    if (hl > 1e-9f) {
      float ndh = (nx * hx + ny * hy + nz * hz) / hl;
      if (ndh > 0) specSum += sp * std::pow(ndh, shininess);
    }
  };
  addLight(L1, 0.95f, specK);
  addLight(L2, 0.30f, specK * 0.4f);
  addLight(L3, 0.35f, specK * 0.7f);
  float hemi = 0.26f + 0.09f * ny;
  float lr = ar * (hemi + diff) + specSum;
  float lg = ag * (hemi + diff) + specSum * 0.98f;
  float lb = ab * (hemi + diff) + specSum * 0.95f;
  auto fin = [](float x) { return (uint32_t)(fbxm::clampf(x, 0.0f, 1.0f) * 255.0f + 0.5f); };
  return fin(lr) | (fin(lg) << 8) | (fin(lb) << 16);
}

// ----------------------------------------------------------------------------
// 阶段1: 顶点变换 + 三角形装配（job = mesh; 写入各自预留段, 无锁）
// ----------------------------------------------------------------------------
void stage1Job(int job, void* context) {
  RastCtx* R = (RastCtx*)context;
  size_t meshCount = R->meshes->size();
  if ((size_t)job >= meshCount) return;
  const PosedMesh& pm = (*R->meshes)[job];
  const fbx::FbxMesh& m = *pm.mesh;
  const uint32_t vBegin = R->meshVertRange[job].first;
  const float* M = R->vp.m;
  const int W = R->W, H = R->H;
  const size_t n = m.px.size();
  // 变换
  for (size_t i = 0; i < n; ++i) {
    float x = pm.px[i], y = pm.py[i], z = pm.pz[i];
    float cx = M[0] * x + M[4] * y + M[8] * z + M[12];
    float cy = M[1] * x + M[5] * y + M[9] * z + M[13];
    float cz = M[2] * x + M[6] * y + M[10] * z + M[14];
    float cw = M[3] * x + M[7] * y + M[11] * z + M[15];
    SVtx& sv = R->verts[vBegin + i];
    if (cw > 1e-6f) {
      float invW = 1.0f / cw;
      sv.x = (cx * invW * 0.5f + 0.5f) * W;
      sv.y = (0.5f - cy * invW * 0.5f) * H;
      sv.invW = invW;
      sv.z = cz * invW;
      sv.u = m.u[i] * invW;
      sv.v = m.v[i] * invW;
      sv.nx = pm.nx[i] * invW;
      sv.ny = pm.ny[i] * invW;
      sv.nz = pm.nz[i] * invW;
      sv.color = m.color.empty() ? 0xFFFFFFFFu : m.color[i];
    } else {
      sv.invW = 0; // 近平面后方标记
      sv.x = sv.y = 0;
      sv.z = 2.0f;
      sv.u = sv.v = 0;
      sv.nx = sv.ny = sv.nz = 0;
      sv.color = 0xFFFFFFFFu;
    }
  }
  // 装配（局部列表 → 预留段）
  const fbx::FbxMaterial* mat =
      m.material >= 0 && m.material < (int)R->materials->size()
          ? &(*R->materials)[m.material] : nullptr;
  const fbx::FbxTexture* tex =
      mat && mat->texture >= 0 && mat->texture < (int)R->textures->size()
          ? &(*R->textures)[mat->texture] : nullptr;
  uint32_t triBase = 0;
  for (int i = 0; i < job; ++i) triBase += R->meshVertRange[i].second / 3;
  uint32_t emitted = 0;
  auto tryEmit = [&](uint32_t a, uint32_t b, uint32_t c) {
    const SVtx& A = R->verts[vBegin + a];
    const SVtx& B = R->verts[vBegin + b];
    const SVtx& C = R->verts[vBegin + c];
    if (A.invW <= 0 || B.invW <= 0 || C.invW <= 0) return; // 近平面后（保守）
    float mnx = std::min(A.x, std::min(B.x, C.x));
    float mxx = std::max(A.x, std::max(B.x, C.x));
    float mny = std::min(A.y, std::min(B.y, C.y));
    float mxy = std::max(A.y, std::max(B.y, C.y));
    if (mxx < -(float)kTile || mnx > W + kTile || mxy < -(float)kTile ||
        mny > H + kTile)
      return;
    TriRefs t{vBegin + a, vBegin + b, vBegin + c, mat, tex};
    R->trisRaw[triBase + emitted++] = t;
  };
  size_t nt = n / 3;
  for (size_t t = 0; t < nt; ++t) {
    uint32_t i0 = (uint32_t)(t * 3), i1 = (uint32_t)(t * 3 + 1),
             i2 = (uint32_t)(t * 3 + 2);
    const SVtx& A = R->verts[vBegin + i0];
    const SVtx& B = R->verts[vBegin + i1];
    const SVtx& C = R->verts[vBegin + i2];
    // 屏幕有向面积与背面剔除（#1813 修正面向约定）:
    // FBX 顶点绕序叉积方向 = 顶点法线方向（barbarian/dolphin/clownfish 实测
    // 100% 同向）。正面（法线朝相机）经 viewProj+像素 y 翻转后屏幕有向面积
    // 为「负」。旧代码剔除 area<=0 = 把正面全部剔除只画背面 → 用户看到
    // 模型内部（法线背离相机的面只有环境光, 灯光全灭, 明暗怪异）。
    float area = (B.x - A.x) * (C.y - A.y) - (B.y - A.y) * (C.x - A.x);
    if (area >= 0) continue; // 背面/退化（正面 area<0）
    tryEmit(i0, i1, i2);
  }
  R->meshTriCount[job] = emitted;
}

} // namespace

// ----------------------------------------------------------------------------
// tile binning（单线程: 数万三角形×百级 tile 亚毫秒）
// ----------------------------------------------------------------------------
namespace {

void buildBins(RastCtx& R) {
  const int tx = R.tilesX, ty = R.tilesY;
  const size_t tileCount = (size_t)tx * ty;
  std::vector<uint32_t> counts(tileCount + 1, 0);
  std::vector<int> bx0(R.tris.size()), bx1(R.tris.size());
  std::vector<int> by0(R.tris.size()), by1(R.tris.size());
  for (size_t i = 0; i < R.tris.size(); ++i) {
    const SVtx& A = R.verts[R.tris[i].a];
    const SVtx& B = R.verts[R.tris[i].b];
    const SVtx& C = R.verts[R.tris[i].c];
    int x0 = std::max(0, (int)(std::min(A.x, std::min(B.x, C.x)) / kTile));
    int x1 = std::min(tx - 1, (int)(std::max(A.x, std::max(B.x, C.x)) / kTile));
    int y0 = std::max(0, (int)(std::min(A.y, std::min(B.y, C.y)) / kTile));
    int y1 = std::min(ty - 1, (int)(std::max(A.y, std::max(B.y, C.y)) / kTile));
    bx0[i] = x0; bx1[i] = x1; by0[i] = y0; by1[i] = y1;
    for (int yy = y0; yy <= y1; ++yy)
      for (int xx = x0; xx <= x1; ++xx)
        ++counts[(size_t)yy * tx + xx];
  }
  uint32_t sum = 0;
  for (size_t t = 0; t < tileCount; ++t) {
    uint32_t c = counts[t];
    counts[t] = sum;
    sum += c;
  }
  counts[tileCount] = sum;
  R.binOffsets = std::move(counts);
  R.binTris.resize(sum);
  std::vector<uint32_t> cursor(R.binOffsets.begin(), R.binOffsets.end() - 1);
  for (size_t i = 0; i < R.tris.size(); ++i)
    for (int yy = by0[i]; yy <= by1[i]; ++yy)
      for (int xx = bx0[i]; xx <= bx1[i]; ++xx) {
        size_t t = (size_t)yy * tx + xx;
        R.binTris[cursor[t]++] = (uint32_t)i;
      }
}

// ----------------------------------------------------------------------------
// 阶段2: tile 行光栅化（job = tile 行）
// ----------------------------------------------------------------------------
void tileRowJob(int job, void* context) {
  RastCtx* R = (RastCtx*)context;
  const int tx = R->tilesX;
  if (job >= R->tilesY) return;
  const int rowY0 = job * kTile;
  const int rowY1 = std::min(R->H, rowY0 + kTile);
  const fbxm::Vec3 camDir = R->camDir;
  for (int tix = 0; tix < tx; ++tix) {
    const int tileX0 = tix * kTile;
    const int tileX1 = std::min(R->W, tileX0 + kTile);
    const size_t bin = (size_t)job * tx + tix;
    const uint32_t b0 = R->binOffsets[bin], b1 = R->binOffsets[bin + 1];
    if (b0 == b1) continue;
    for (uint32_t bi = b0; bi < b1; ++bi) {
      const TriRefs& tr = R->tris[R->binTris[bi]];
      const SVtx& A = R->verts[tr.a];
      const SVtx& B = R->verts[tr.b];
      const SVtx& C = R->verts[tr.c];
      // edge function: E(a,b,p) = (p-a)×(b-a) 的 z 分量
      // 权重: wA=E(B,C,P) wB=E(C,A,P) wC=E(A,B,P); 内部 = 与面积同号
      // 面积（顺时针 y-down 为负）: area = E(A,B,C)
      const float eABx = B.y - A.y, eABy = A.x - B.x; // ∂E(A,B,·)/∂x, ∂/∂y
      const float eBCx = C.y - B.y, eBCy = B.x - C.x;
      const float eCAx = A.y - C.y, eCAy = C.x - A.x;
      // 有向面积（与 stage1Job 同公式同号, 正面<0）; w0/w1/w2 为真 edge
      // （内部为正, 顶点处 = -area）→ b = w / (-area) ∈ [0,1]
      // #1813: 正面=area<0（与装配阶段同步翻转, 两阶段符号必须同构）
      const float area = (B.x - A.x) * (C.y - A.y) - (B.y - A.y) * (C.x - A.x);
      if (area >= -1e-12f) continue; // 背面/退化（防御）
      const float invArea = -1.0f / area;
      // clamp 像素范围 ∩ tile
      // #1813: 钳制值必须用像素"中心坐标"(tileX1-0.5)而非像素索引(tileX1-1)!
      // 旧代码钳到 tileX1-1 再经 px1=floor(mxx-0.5) 二次减半像素 → 每个 tile
      // 的最后一行/列像素永不光栅化 → 三角形跨 tile 边界处丢失 1px → 画面
      // 呈 32px 间距网格线（用户可见"棋盘网格"伪影）
      float mnx = std::max((float)tileX0, std::min(A.x, std::min(B.x, C.x)));
      float mxx = std::min((float)tileX1 - 0.5f, std::max(A.x, std::max(B.x, C.x)));
      float mny = std::max((float)rowY0, std::min(A.y, std::min(B.y, C.y)));
      float mxy = std::min((float)rowY1 - 0.5f, std::max(A.y, std::max(B.y, C.y)));
      int px0 = (int)std::ceil(mnx - 0.5f);
      int px1 = (int)std::floor(mxx - 0.5f + 1e-3f);
      int py0 = (int)std::ceil(mny - 0.5f);
      int py1 = (int)std::floor(mxy - 0.5f + 1e-3f);
      px0 = std::max(tileX0, px0); px1 = std::min(tileX1 - 1, px1);
      py0 = std::max(rowY0, py0); py1 = std::min(rowY1 - 1, py1);
      if (px0 > px1 || py0 > py1) continue;
      const bool hasTex = tr.tex && tr.tex->w > 0;
      const TexSampler sampler{tr.tex};
      const fbx::FbxMaterial& mat = tr.mat ? *tr.mat : fbx::FbxMaterial{};
      const float texMax = hasTex ? (float)std::max(tr.tex->w, tr.tex->h) : 1.0f;
      // uv 屏幕导数（屏幕空间近似, mip footprint）
      float duDx = 0, dvDy = 0;
      if (hasTex) {
        float ia2 = 2.0f * invArea; // 1/(2*有向面积) 的重心梯度系数
        // 还原线性 uv（顶点存的是 u/w）
        float uA = A.u / (A.invW + 1e-20f);
        float uB = B.u / (B.invW + 1e-20f);
        float uC = C.u / (C.invW + 1e-20f);
        float vA = A.v / (A.invW + 1e-20f);
        float vB = B.v / (B.invW + 1e-20f);
        float vC = C.v / (C.invW + 1e-20f);
        duDx = std::abs((eBCx * uA + eCAx * uB + eABx * uC) * ia2);
        dvDy = std::abs((eBCy * vA + eCAy * vB + eABy * vC) * ia2);
      }
      const float footConst = std::max(duDx, dvDy) * texMax;
      uint32_t* fbRow = R->rgba + (size_t)py0 * R->W + px0;
      float* zbRow = R->zbuf + (size_t)py0 * R->W + px0;
      for (int py = py0; py <= py1; ++py, fbRow += R->W, zbRow += R->W) {
        const float pcx = px0 + 0.5f, pcy = py + 0.5f;
        float w0 = eBCx * (pcx - B.x) + eBCy * (pcy - B.y); // E(B,C,P) → 权重A
        float w1 = eCAx * (pcx - C.x) + eCAy * (pcy - C.y); // E(C,A,P) → 权重B
        float w2 = eABx * (pcx - A.x) + eABy * (pcy - A.y); // E(A,B,P) → 权重C
        uint32_t* fb = fbRow;
        float* zb = zbRow;
        const float d0 = eBCx, d1 = eCAx, d2 = eABx; // ∂/∂x
        for (int px = px0; px <= px1; ++px, ++fb, ++zb,
             w0 += d0, w1 += d1, w2 += d2) {
          // 内部: 真 edge 与 -area 同号 — 正面 area<0 → 内部 w>0（含边界 0）
          // #1813: 随面向约定翻转（原剔除 w>0, 现剔除 w<0）
          if (w0 < 0 || w1 < 0 || w2 < 0) continue;
          float b0 = w0 * invArea, b1 = w1 * invArea, b2 = w2 * invArea;
          float iw = b0 * A.invW + b1 * B.invW + b2 * C.invW;
          if (iw <= 1e-12f) continue;
          float w = 1.0f / iw;
          float z = (b0 * A.z * A.invW + b1 * B.z * B.invW + b2 * C.z * C.invW) * w;
          if (z < -1.0f || z > 1.0f) continue;
          if (z >= *zb) continue; // early-z
          float u = (b0 * A.u + b1 * B.u + b2 * C.u) * w;
          float v = (b0 * A.v + b1 * B.v + b2 * C.v) * w;
          float nx = (b0 * A.nx + b1 * B.nx + b2 * C.nx) * w;
          float ny = (b0 * A.ny + b1 * B.ny + b2 * C.ny) * w;
          float nz = (b0 * A.nz + b1 * B.nz + b2 * C.nz) * w;
          uint32_t vcol = b0 >= b1 ? (b0 >= b2 ? A.color : C.color)
                                    : (b1 >= b2 ? B.color : C.color);
          uint32_t texel = 0xFFFFFFFFu;
          if (hasTex) texel = sampler.sample(u, v, footConst);
          float alpha = mat.baseColor[3];
          if (hasTex) alpha *= ((texel >> 24) & 0xFF) * (1.0f / 255.0f);
          alpha *= ((vcol >> 24) & 0xFF) * (1.0f / 255.0f);
          if (alpha < 0.004f) continue;
          uint32_t rgb = shadePixel(nx, ny, nz, texel, vcol, mat, camDir);
          if (alpha >= 0.996f) {
            *fb = rgb | 0xFF000000u;
          } else { // 预乘 over 混合
            uint32_t dst = *fb;
            float da = ((dst >> 24) & 0xFF) * (1.0f / 255.0f);
            float outA = alpha + da * (1.0f - alpha);
            if (outA <= 1e-5f) continue;
            float kS = alpha / outA, kD = da * (1.0f - alpha) / outA;
            auto mix = [&](int sh) {
              return (uint32_t)fbxm::clampf(
                  ((rgb >> sh) & 0xFF) * kS + ((dst >> sh) & 0xFF) * kD + 0.5f,
                  0.0f, 255.0f);
            };
            *fb = mix(0) | (mix(8) << 8) | (mix(16) << 16) |
                  ((uint32_t)(outA * 255.0f + 0.5f) << 24);
          }
          *zb = z;
        }
      }
    }
  }
}

} // namespace

// ----------------------------------------------------------------------------
// 主入口
// ----------------------------------------------------------------------------
void renderScene(const std::vector<PosedMesh>& meshes,
                 const std::vector<fbx::FbxMaterial>& materials,
                 const std::vector<fbx::FbxTexture>& textures,
                 const Camera& cam, uint32_t* rgba, int w, int h,
                 float* zbufScratch, RenderStats* stats, uint32_t clearColor) {
  // #1833: 进程级渲染互斥 — pool() 是进程级单例线程池且 run() 不可重入
  // (fn/ctx 单槽)。查看器主线程(FbxPlayer)与缩略图后台线程(renderFbxThumbnail)
  // 并发调用 renderScene 会互相践踏 job 上下文 → 花屏/崩溃。渲染本身毫秒级,
  // 锁开销可忽略。
  static std::mutex s_renderMutex;
  std::lock_guard<std::mutex> renderLock(s_renderMutex);
  if (!rgba || w <= 0 || h <= 0) return;
  // #1813: clearColor 支持不透明背景（FBX 查看器传 0xFF000000 黑底）
  if (clearColor == 0) {
    std::memset(rgba, 0, (size_t)w * h * 4);
  } else {
    for (int i = 0, n = w * h; i < n; ++i) rgba[i] = clearColor;
  }
  if (meshes.empty() || !zbufScratch) {
    if (stats) { stats->lastMs = 0; stats->drawnTriangles = 0; }
    return;
  }
  auto t0 = std::chrono::steady_clock::now();
  // posed 顶点包围球 → 近远平面
  fbxm::Bounds b;
  for (const PosedMesh& pm : meshes) {
    if (!pm.mesh || !pm.px) continue;
    size_t n = pm.mesh->px.size();
    for (size_t i = 0; i < n; ++i)
      b.add({pm.px[i], pm.py[i], pm.pz[i]});
  }
  float radius = b.valid() ? b.radius() : 1.0f;
  fbxm::Vec3 sceneCenter = b.valid() ? b.center() : cam.target;
  float zNear = std::max(0.005f, cam.dist * 0.008f);
  float zFar = cam.dist + radius * 3.0f + 10.0f;

  RastCtx R;
  R.meshes = &meshes;
  R.materials = &materials;
  R.textures = &textures;
  R.W = w; R.H = h;
  R.rgba = rgba;
  R.zbuf = zbufScratch;
  for (int i = 0, n = w * h; i < n; ++i) zbufScratch[i] = 1.0f;
  R.vp = cam.viewProj((float)w / (float)h, zNear, zFar);
  R.camDir = fbxm::normalize(cam.target - cam.eyePos());
  // 预分配
  size_t totalVerts = 0, totalTriCap = 0;
  R.meshVertRange.resize(meshes.size());
  R.meshTriCount.assign(meshes.size(), 0);
  for (size_t i = 0; i < meshes.size(); ++i) {
    size_t nv = meshes[i].mesh ? meshes[i].mesh->px.size() : 0;
    R.meshVertRange[i] = {(uint32_t)totalVerts, (uint32_t)nv};
    totalVerts += nv;
    totalTriCap += nv / 3;
  }
  R.verts.resize(totalVerts);
  R.trisRaw.resize(totalTriCap);
  // 阶段1: 变换+装配（每 mesh 一 job）
  pool().run(stage1Job, &R, (int)meshes.size());
  // 紧凑化三角形（按 mesh 段前移）
  R.tris.clear();
  R.tris.reserve(totalTriCap);
  {
    uint32_t base = 0;
    for (size_t i = 0; i < meshes.size(); ++i) {
      uint32_t cnt = R.meshTriCount[i];
      if (cnt) R.tris.insert(R.tris.end(), R.trisRaw.begin() + base,
                             R.trisRaw.begin() + base + cnt);
      base += R.meshVertRange[i].second / 3;
    }
  }
  if (R.tris.empty()) {
    if (stats) {
      auto t1 = std::chrono::steady_clock::now();
      stats->lastMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
      stats->drawnTriangles = 0;
    }
    return;
  }
  // 阶段2: binning（单线程）
  R.tilesX = (w + kTile - 1) / kTile;
  R.tilesY = (h + kTile - 1) / kTile;
  buildBins(R);
  // 阶段3: tile 行并行光栅化
  pool().run(tileRowJob, &R, R.tilesY);
  if (stats) {
    auto t1 = std::chrono::steady_clock::now();
    stats->lastMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    stats->drawnTriangles = R.tris.size();
  }
}

} // namespace fbxr

