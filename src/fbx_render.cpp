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
#include <algorithm>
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
  const RenderPbrParams* pbr = nullptr;   // #1873: 粒子对齐 PBR 参数
};

// ---- 贴图双线性 + trilinear mip + 预乘 alpha 采样 ----
// #1873(风主"渲染粗糙"根治, 两项):
// 1) 旧代码 floor(log2(fp)) 只取单一 mip → 鱼身曲面 footprint 逐像素变化时
//    mip 级别整数跳变 → 锐度斑块状突变(GPU 标准 trilinear 按小数部分混合
//    相邻两级)。CPU 光栅的 mip 跳变比 GPU 更显眼(GPU 驱动一律 trilinear)。
// 2) 旧 lerp8 直混 RGBA: chroma 背景 texel(alpha=0 的蓝/绿底) 以 100% 颜色
//    权重混入边缘半透明像素 → 鱼体边缘蓝绿渗色斑点(参考图无)。
//    预乘采样: 权重 = 双线性权重 × alpha, 再除回 alpha 还原 straight 色 —
//    透明背景对边缘颜色贡献为零 → 抠图边缘干净(离线渲染/合成标准做法)。
//    mip 链构建(fbx_model.cpp buildMips)本就 alpha 加权, 预乘语义一致。
struct TexSampler {
  const fbx::FbxTexture* t;
  int mirU = 0, mirV = 0;   // #1873: UV 寻址 0=REPEAT 1=MIRROR (P.uvWrapU/V)
  // MIRRORED_REPEAT: |t| 折返, 奇数整数段取 1-f (通用 GPU 寻址语义)
  static inline float uvMirror(float v) {
    float a = std::fabs(v);
    float fl = std::floor(a);
    float f = a - fl;
    return (((int)fl) & 1) ? 1.0f - f : f;
  }
  // 单级双线性(预乘色): out = [r*a, g*a, b*a, a] (0..255 域)
  inline void bilinearPremul(int mip, float u, float v, float out[4]) const {
    int mw = std::max(1, t->w >> mip), mh = std::max(1, t->h >> mip);
    int off = t->mipOffsets[mip];
    if (mirU) u = uvMirror(u);
    if (mirV) v = uvMirror(v);
    float fx = u * mw - 0.5f;
    float fy = (1.0f - v) * mh - 0.5f; // FBX uv 左下原点 → 图像行序翻转
    int x0 = (int)fx, y0 = (int)fy;
    float ax = fx - x0, ay = fy - y0;
    // #1873: repeat wrap 语义 (对齐 3DMax/标准管线) — 素材部件带 tile 列
    // 负u/v (实测 fish.fbx: u=[-0.274,-0.006] = wrap 后 0.726 的皮肤区)。
    // 旧 clamp 把越界采样钉死在边缘像素 → 部件渲染成蓝背景纯色块。
    auto px = [&](int x, int y) -> uint32_t {
      x %= mw; if (x < 0) x += mw;
      y %= mh; if (y < 0) y += mh;
      return t->rgba[(size_t)off + (size_t)y * mw + x];
    };
    uint32_t c00 = px(x0, y0), c10 = px(x0 + 1, y0);
    uint32_t c01 = px(x0, y0 + 1), c11 = px(x0 + 1, y0 + 1);
    auto ch = [](uint32_t c, int sh) { return (float)((c >> sh) & 0xFF); };
    float a00 = ch(c00, 24), a10 = ch(c10, 24), a01 = ch(c01, 24), a11 = ch(c11, 24);
    // 权重 = 双线性 × alpha/255 (预乘): 透明 chroma 底零贡献
    const float k = 1.0f / 255.0f;
    float w00 = (1.0f - ax) * (1.0f - ay) * a00 * k;
    float w10 = ax * (1.0f - ay) * a10 * k;
    float w01 = (1.0f - ax) * ay * a01 * k;
    float w11 = ax * ay * a11 * k;
    out[0] = ch(c00, 0) * w00 + ch(c10, 0) * w10 + ch(c01, 0) * w01 + ch(c11, 0) * w11;
    out[1] = ch(c00, 8) * w00 + ch(c10, 8) * w10 + ch(c01, 8) * w01 + ch(c11, 8) * w11;
    out[2] = ch(c00, 16) * w00 + ch(c10, 16) * w10 + ch(c01, 16) * w01 + ch(c11, 16) * w11;
    out[3] = a00 * (1.0f - ax) * (1.0f - ay) * k + a10 * ax * (1.0f - ay) * k
           + a01 * (1.0f - ax) * ay * k + a11 * ax * ay * k;
  }
  inline uint32_t sample(float u, float v, float footprint) const {
    if (!t || t->w <= 0) return 0xFFFFFFFFu;
    // trilinear LOD: 连续小数级混合 (GPU 标准; 旧 floor 单级 = 斑块状跳变)
    float mipF = footprint > 1.0f ? std::log2(footprint) : 0.0f;
    if (!(mipF > 0.0f)) mipF = 0.0f;   // NaN/负/0 → mip0
    int m0 = (int)mipF;
    float frac = mipF - m0;
    if (m0 >= t->mipCount - 1) { m0 = t->mipCount - 1; frac = 0.0f; }
    if (m0 < 0) m0 = 0;
    float c0[4], c1[4], out[4];
    bilinearPremul(m0, u, v, c0);
    if (frac > 1e-4f && m0 + 1 < t->mipCount) {
      bilinearPremul(m0 + 1, u, v, c1);
      float s = 1.0f - frac;
      out[0] = c0[0] * s + c1[0] * frac;
      out[1] = c0[1] * s + c1[1] * frac;
      out[2] = c0[2] * s + c1[2] * frac;
      out[3] = c0[3] * s + c1[3] * frac;
    } else {
      out[0] = c0[0]; out[1] = c0[1]; out[2] = c0[2]; out[3] = c0[3];
    }
    float A = out[3];
    if (A <= 0.004f) return 0x00000000u;   // 全透明
    float inv = 1.0f / A;                   // 预乘 → straight 色
    auto q = [&](float c) -> uint32_t {
      return (uint32_t)fbxm::clampf(c * inv, 0.0f, 255.0f);
    };
    return q(out[0]) | (q(out[1]) << 8) | (q(out[2]) << 16) |
           ((uint32_t)(fbxm::clampf(A, 0.0f, 1.0f) * 255.0f + 0.5f) << 24);
  }
};

// ----------------------------------------------------------------------------
// #1873(风主): pbrShadeFbx — 与粒子系统鱼群/昆虫 fs_particle_mesh.glsl 的
// pbrShadeMesh 同构的 PBR 着色 (CPU 光栅版): wrap 双面漫反射 + 环境光黑图
// 兜底 0.30 + GGX 双叶高光 + Schlick/Smith + 各向异性 HSV 结构色 + 法线贴图
// 噪声扰动(仅高光) + 波纹 UV 扰动开关。粒子 V=(0,0,1) 视图空间的 CPU 等价
// = 世界空间真实视线 camDir。
// ----------------------------------------------------------------------------

// value-noise 梯度 (等效 uPerlinNormalTex 的 dhdx/dhdy 解码 — 平滑连续)
static inline float fbxMixf(float a, float b, float t) { return a + (b - a) * t; }
static inline float fbxValueNoise(float x, float y, uint32_t seed) {
  auto hash = [](float fx, float fy, uint32_t s) {
    uint32_t xi = (uint32_t)(int)std::floor(fx);
    uint32_t yi = (uint32_t)(int)std::floor(fy);
    uint32_t h = xi * 374761393u + yi * 668265263u + s * 1274126177u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return ((h ^ (h >> 16)) & 0xFFFFFFu) * (1.0f / 16777216.0f);
  };
  float xi = std::floor(x), yi = std::floor(y);
  float xf = x - xi, yf = y - yi;
  float u = xf * xf * (3.0f - 2.0f * xf);
  float v = yf * yf * (3.0f - 2.0f * yf);
  float a = hash(xi, yi, seed), b = hash(xi + 1, yi, seed);
  float c = hash(xi, yi + 1, seed), d = hash(xi + 1, yi + 1, seed);
  return (a * (1 - u) + b * u) * (1 - v) + (c * (1 - u) + d * u) * v;
}

// rgb<->hsv (对齐 pbrShadeMesh 的 rgb2hsv/hsv2rgb — 各向异性色相偏移用)
static inline void fbxRgb2Hsv(float r, float g, float b, float out[3]) {
  float cmax = std::max(r, std::max(g, b));
  float cmin = std::min(r, std::min(g, b));
  float delta = cmax - cmin;
  if (cmax < 1e-6f) { out[0] = out[1] = out[2] = 0; return; }
  float h = 0;
  if (delta > 1e-6f) {
    if (cmax == r) h = 60.0f * std::fmod((g - b) / delta, 6.0f);
    else if (cmax == g) h = 60.0f * ((b - r) / delta + 2.0f);
    else h = 60.0f * ((r - g) / delta + 4.0f);
    h /= 360.0f;
    if (h < 0) h += 1.0f;
  }
  out[0] = h;
  out[1] = (cmax > 1e-6f) ? delta / cmax : 0.0f;
  out[2] = cmax;
}
static inline void fbxHsv2Rgb(const float hsv[3], float out[3]) {
  float h = hsv[0] * 360.0f, s = hsv[1], v = hsv[2];
  float c = v * s;
  float x = c * (1.0f - std::fabs(std::fmod(h / 60.0f, 2.0f) - 1.0f));
  float m = v - c;
  if (h < 60)       { out[0]=c; out[1]=x; out[2]=0; }
  else if (h < 120) { out[0]=x; out[1]=c; out[2]=0; }
  else if (h < 180) { out[0]=0; out[1]=c; out[2]=x; }
  else if (h < 240) { out[0]=0; out[1]=x; out[2]=c; }
  else if (h < 300) { out[0]=x; out[1]=0; out[2]=c; }
  else              { out[0]=c; out[1]=0; out[2]=x; }
  out[0] += m; out[1] += m; out[2] += m;
}

inline uint32_t pbrShadeFbx(float nx, float ny, float nz, uint32_t texel,
                            uint32_t vcol, const fbx::FbxMaterial& mat,
                            const fbxm::Vec3& camDir, bool hasTex,
                            const fbxr::RenderPbrParams& P,
                            float hitU, float hitV) {
  float len = std::sqrt(nx * nx + ny * ny + nz * nz);
  if (len > 1e-9f) { float inv = 1.0f / len; nx *= inv; ny *= inv; nz *= inv; }
  auto c8 = [](uint32_t c, int sh) { return ((c >> sh) & 0xFF) * (1.0f / 255.0f); };
  // 有贴图时 texel 直出 (3DMax/标准管线语义=贴图覆盖 diffuse 色)
  float baseR, baseG, baseB;
  if (hasTex) { baseR = c8(texel, 0); baseG = c8(texel, 8); baseB = c8(texel, 16); }
  else { baseR = mat.baseColor[0] * c8(vcol, 0);
         baseG = mat.baseColor[1] * c8(vcol, 8);
         baseB = mat.baseColor[2] * c8(vcol, 16); }

  // 光照方向: fsLightDir 同构 — L0=(0.3,0.4,0.8) 绕Z(roll)再绕X(pitch)归一
  float rr = fbxm::radians(P.lightRoll), pr = fbxm::radians(P.lightPitch);
  float cr = std::cos(rr), sr = std::sin(rr);
  float Lx0 = cr * 0.3f - sr * 0.4f, Ly0 = sr * 0.3f + cr * 0.4f;
  float cp = std::cos(pr), sp = std::sin(pr);
  fbxm::Vec3 L = fbxm::normalize({Lx0,
                                  Ly0 * cp - 0.8f * sp,
                                  Ly0 * sp + 0.8f * cp});
  float lStr = fbxm::clampf(P.lightStr, 0.0f, 2.0f);

  // 环境光: 黑图兜底 0.30 (对齐 envA=max(uEnvAmbient,vec3(0.30,0.31,0.33)))
  float ambCoef = std::max(P.envAmbientCoef, 0.0f);
  float envAr = std::max(P.envAmbient[0], 0.30f);
  float envAg = std::max(P.envAmbient[1], 0.31f);
  float envAb = std::max(P.envAmbient[2], 0.33f);
  float ambientStrength = 0.08f + 0.22f * fbxm::clampf(lStr, 0.0f, 1.0f);
  float ambMul = (ambientStrength + std::min(ambCoef, 1.0f)) * fbxm::clampf(ambCoef, 0.0f, 1.0f);
  float ambWhite = std::max(ambCoef - 1.0f, 0.0f);
  float ambR = envAr * ambMul + ambWhite;
  float ambG = envAg * ambMul + ambWhite;
  float ambB = envAb * ambMul + ambWhite;

  // 法线: 双面翻转 (粒子 N.z<0 视图判定 转 CPU 光栅 dot(N,V)<0 等价)
  fbxm::Vec3 V = camDir;
  float NdotV0 = nx * V.x + ny * V.y + nz * V.z;
  if (NdotV0 < 0.0f) { nx = -nx; ny = -ny; nz = -nz; }
  const float gx = nx, gy = ny, gz = nz;   // 平滑几何法线(各向异性/漫反射用)

  // 法线贴图: 噪声梯度扰动 N_spec (仅高光; 漫反射保持平滑)
  float roughness = fbxm::clampf(mat.roughness, 0.02f, 1.0f);
  float nStr = (P.useNormalMap != 0) ? P.normalStrength : 0.0f;
  float Nsx = nx, Nsy = ny, Nsz = nz;
  if (nStr > 0.001f) {
    float tx, ty, tz;
    if (std::fabs(nx) < 0.7f) { tx = 0; ty = -nz; tz = ny; }
    else                      { ty = 0; tx = -nz; tz = nx; }
    float tl = std::sqrt(tx * tx + ty * ty + tz * tz);
    tx /= tl; ty /= tl; tz /= tl;
    float bx = ny * tz - nz * ty, by = nz * tx - nx * tz, bz = nx * ty - ny * tx;
    float fs = P.normalFreq * 0.125f;
    float nU = hitU * fs, nV = hitV * fs;
    float e = 0.06f;
    float h0 = fbxValueNoise(nU, nV, 7u);
    float dhdx = (fbxValueNoise(nU + e, nV, 7u) - h0) / e;
    float dhdy = (fbxValueNoise(nU, nV + e, 7u) - h0) / e;
    dhdx = fbxm::clampf(dhdx, -2.0f, 2.0f);
    dhdy = fbxm::clampf(dhdy, -2.0f, 2.0f);
    float k = nStr * 0.8f;
    Nsx = nx + (tx * dhdx + bx * dhdy) * k;
    Nsy = ny + (ty * dhdx + by * dhdy) * k;
    Nsz = nz + (tz * dhdx + bz * dhdy) * k;
    float nl2 = std::sqrt(Nsx*Nsx + Nsy*Nsy + Nsz*Nsz);
    if (nl2 > 1e-9f) { Nsx/=nl2; Nsy/=nl2; Nsz/=nl2; }
  }

  // BRDF 向量 (wrap 双面)
  float Hx = L.x + V.x, Hy = L.y + V.y, Hz = L.z + V.z;
  float hl = std::sqrt(Hx*Hx + Hy*Hy + Hz*Hz);
  if (hl > 1e-9f) { Hx/=hl; Hy/=hl; Hz/=hl; }
  float facingDot = nx * V.x + ny * V.y + nz * V.z;
  float facingMul = (facingDot >= 0.0f) ? 1.0f
      : fbxMixf(1.0f, 0.55f, fbxm::clampf(-facingDot * 2.5f, 0.0f, 1.0f));
  float ndlRaw = nx*L.x + ny*L.y + nz*L.z;
  float NdotL = std::max(std::fabs(ndlRaw) * 0.5f + 0.5f * std::max(ndlRaw, 0.0f), 0.0f);
  float NdotV = std::max(std::fabs(nx*V.x + ny*V.y + nz*V.z), 0.001f);
  float NdotH = std::max(Nsx*Hx + Nsy*Hy + Nsz*Hz, 0.0f);
  float VdotH = std::max(V.x*Hx + V.y*Hy + V.z*Hz, 0.001f);

  // GGX 双叶高光 (窄叶 roughness + 宽叶 0.75; Smith height-correlated Vis)
  float metallic = P.metallic;
  float F0 = 0.04f + 0.30f * metallic;   // 标量 F0(白光); 色彩能量经 kd 保持
  float a = roughness * roughness, a2 = a * a;
  float snlRaw = Nsx*L.x + Nsy*L.y + Nsz*L.z;
  float specNdotL = std::max(std::fabs(snlRaw) * 0.5f + 0.5f * std::max(snlRaw, 0.0f), 0.0f);
  float specNdotV = std::max(std::fabs(Nsx*V.x + Nsy*V.y + Nsz*V.z), 0.001f);
  auto ggx = [](float ndh, float av) {
    float a2v = av * av;
    float f = (ndh * a2v - ndh) * ndh + 1.0f;
    return a2v / std::max(f * f, 1e-8f);
  };
  auto smithVis = [](float ndv, float ndl, float a2v) {
    float gv = ndl * std::sqrt(ndv * ndv * (1.0f - a2v) + a2v);
    float gl = ndv * std::sqrt(ndl * ndl * (1.0f - a2v) + a2v);
    return 0.5f / std::max(gv + gl, 1e-8f);
  };
  auto schlick = [](float vh, float f0) {
    return f0 + (1.0f - f0) * std::pow(1.0f - vh, 5.0f);
  };
  float D = ggx(NdotH, a);
  float Vis = smithVis(specNdotV, specNdotL, a2);
  float F = schlick(VdotH, F0);
  float lGate = fbxm::clampf(lStr, 0.0f, 1.0f);
  float specular = D * Vis * F * specNdotL * P.specScale * 3.0f * lGate;
  float aWide = 0.75f * 0.75f, a2Wide = aWide * aWide;
  float D_w = ggx(NdotH, aWide);
  float Vis_w = smithVis(specNdotV, specNdotL, a2Wide);
  specular += D_w * Vis_w * F * specNdotL * P.specScale * 1.0f * lGate;

  // 漫反射 (能量守恒 kd; 环境光不吃 kd/facingMul — 对齐粒子注释语义)
  float kd = (1.0f - F) * (1.0f - metallic);
  float lit = facingMul * kd * NdotL * lStr * 0.70f;
  float dr = baseR * (ambR + lit);
  float dg = baseG * (ambG + lit);
  float db = baseB * (ambB + lit);

  // 各向异性结构色: baseColor HSV 到 aniso 色, 掠射角 blend (对齐 624-685 行)
  if (P.anisoStrength > 0.001f) {
    float signedNdotV = gx*V.x + gy*V.y + gz*V.z;
    float geoNdotL = gx*L.x + gy*L.y + gz*L.z;
    float anisoFactor = 1.0f - geoNdotL * geoNdotL;
    anisoFactor *= 0.4f + 0.6f * (1.0f - std::fabs(signedNdotV));
    if (anisoFactor > 0.001f) {
      float baseHSV[3], anisoHSV[3];
      fbxRgb2Hsv(baseR, baseG, baseB, baseHSV);
      fbxRgb2Hsv(P.anisoColor[0], P.anisoColor[1], P.anisoColor[2], anisoHSV);
      float hueDiff = anisoHSV[0] - baseHSV[0];
      if (hueDiff > 0.5f) hueDiff -= 1.0f;
      if (hueDiff < -0.5f) hueDiff += 1.0f;
      float blend = anisoFactor * fbxm::clampf(P.anisoStrength, 0.0f, 1.0f);
      float shiftedHue = std::fmod(baseHSV[0] + hueDiff * blend + 1.0f, 1.0f);
      float sc[3];
      float scHSV[3] = {shiftedHue, baseHSV[1], baseHSV[2]};
      fbxHsv2Rgb(scHSV, sc);
      dr = fbxMixf(dr, sc[0], blend);
      dg = fbxMixf(dg, sc[1], blend);
      db = fbxMixf(db, sc[2], blend);
    }
  }

  float lr = dr + specular;
  float lg = dg + specular * 0.98f;
  float lb = db + specular * 0.95f;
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
  const RenderPbrParams& P = R->pbr ? *R->pbr : RenderPbrParams{};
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
      const TexSampler sampler{tr.tex, P.uvWrapU ? 1 : 0, P.uvWrapV ? 1 : 0};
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
          if (hasTex) {
            // #1873: 水下波纹开关 — UV 波纹扰动 (对齐粒子 FS 折射 twOff 语义)
            if (P.rippleOn != 0) {
              float wu = std::sin((u * P.rippleScale + v * P.rippleScale * 0.7f) * 6.2831853f + P.rippleScale);
              float wv2 = std::cos((v * P.rippleScale * 1.3f - u * P.rippleScale * 0.6f) * 6.2831853f);
              u += wu * P.rippleAmp * 0.02f;
              v += wv2 * P.rippleAmp * 0.02f;
            }
            texel = sampler.sample(u, v, footConst);
          }
          float alpha = mat.baseColor[3];
          if (hasTex) alpha *= ((texel >> 24) & 0xFF) * (1.0f / 255.0f);
          alpha *= ((vcol >> 24) & 0xFF) * (1.0f / 255.0f);
          // #1873(风主): 显式 alpha-test 档 — alpha<cutoff 的像素丢弃
          // (不写色不写深度), 硬边抠图/chroma 贴图不再留半透明垃圾边。
          if (alpha < std::max(P.alphaCutoff, 0.004f)) continue;
          uint32_t rgb = pbrShadeFbx(nx, ny, nz, texel, vcol, mat, camDir, hasTex, P, u, v);
          if (alpha >= 0.996f) {
            *fb = rgb | 0xFF000000u;
            // #1873(风主"zbuffer深度没用对"根治): 仅不透明像素写深度。
            // 旧代码混合分支也写 *zb → 半透明鳍/装饰件先渲染时把深度占住,
            // 后续不透明鱼身被 early-z 剔除 → 透出背景/错误层叠。
            *zb = z;
          } else { // 预乘 over 混合(不写深度; 批次已按视深远→近排序, 半透明
                   // 面间顺序正确)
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
                 float* zbufScratch, RenderStats* stats, uint32_t clearColor,
                 const RenderPbrParams* pbr) {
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
  R.pbr = pbr;   // #1873: 粒子对齐 PBR 参数 (空指针=出厂默认)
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
  // 紧凑化三角形（按 mesh 段前移）+ 半透明批次分类 (#1873 风主深度问题)
  // 分类: 材质 opacity<1 或 贴图含 alpha 语义(hasAlpha) → 半透明批次。
  R.tris.clear();
  R.tris.reserve(totalTriCap);
  std::vector<TriRefs> transTris;
  {
    uint32_t base = 0;
    for (size_t i = 0; i < meshes.size(); ++i) {
      uint32_t cnt = R.meshTriCount[i];
      for (uint32_t k = 0; k < cnt; ++k) {
        const TriRefs& t = R.trisRaw[base + k];
        const fbx::FbxMaterial* mat = t.mat;
        const fbx::FbxTexture* tex = t.tex;
        bool trans = (mat && mat->baseColor[3] < 0.996f) ||
                     (tex && tex->hasAlpha);
        if (trans) transTris.push_back(t);
        else       R.tris.push_back(t);
      }
      base += R.meshVertRange[i].second / 3;
    }
  }
  // #1873(风主): 半透明面间深度排序 — 按三顶点 NDC z 均值(单调于视深)降序
  // (远的先画)。批次排在全部不透明面之后, 每像素仅归属一个 tile → tile 内
  // binTris 序即全局排序序, tile 并行不破坏顺序。配合 over 混合不写深度,
  // 半透明面间混合顺序确定且正确。
  if (!transTris.empty()) {
    std::sort(transTris.begin(), transTris.end(),
              [&R](const TriRefs& A, const TriRefs& B) {
                const SVtx& a0 = R.verts[A.a];
                const SVtx& a1 = R.verts[A.b];
                const SVtx& a2 = R.verts[A.c];
                const SVtx& b0 = R.verts[B.a];
                const SVtx& b1 = R.verts[B.b];
                const SVtx& b2 = R.verts[B.c];
                float za = (a0.z + a1.z + a2.z) * (1.0f / 3.0f);
                float zb = (b0.z + b1.z + b2.z) * (1.0f / 3.0f);
                return za > zb;   // 远(z大)先画
              });
    R.tris.insert(R.tris.end(), transTris.begin(), transTris.end());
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

