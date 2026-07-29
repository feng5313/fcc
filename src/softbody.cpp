// ============================================================================
// softbody.cpp — CPU 质点-弹簧布料物理引擎
//
// SI单位物理: 位置=米, 质量=kg, 力=牛顿, 重力g=9.8m/s²
// NDC↔米换算: meters = ndc * sbScale
//
// Verlet积分 (位置式):
//   x(t+dt) = x + (x - prevX) * (1-damping) + a * dt²
//   其中 a = F/m (加速度)
//
// PBD (Position Based Dynamics) 距离约束:
//   保持相邻质点间距=restLength
//   多次迭代求解: 每次按invMass分配修正量
//   固定质点(invMass=0)不移动 → 力传导终止点 → 边缘反弹
// ============================================================================

#define IMGUI_DEFINE_MATH_OPERATORS
#include "softbody.h"
#include "config.h"
#include "curve.h"
#include "log.h"
#include "viewer.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <chrono>
#include <thread>
#include <vector>

SoftBodyDeformer g_softbody;

// ============================================================================
// 时间种子: 每次启动FCC时产生不同的随机初始值
// 用于柔体/布料/全图布料的初始冲量角度随机化
// ============================================================================
static unsigned int sbTimeSeed() {
    static unsigned int s_seed = []() -> unsigned int {
        auto now = std::chrono::high_resolution_clock::now();
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      now.time_since_epoch()).count();
        unsigned int s = (unsigned int)(ns & 0xFFFFFFFFu);
        // 确保非零 (xorshift初始状态不能为0)
        return s | 1u;
    }();
    return s_seed;
}

// ============================================================================
// 几何工具
// ============================================================================

bool pointInPolygon(float x, float y, const std::vector<ImVec2> &polygon) {
  int n = (int)polygon.size();
  if (n < 3)
    return false;
  bool inside = false;
  for (int i = 0, j = n - 1; i < n; j = i++) {
    float yi = polygon[i].y, yj = polygon[j].y;
    float xi = polygon[i].x, xj = polygon[j].x;
    if ((yi > y) != (yj > y)) {
      float xIntersect = (xj - xi) * (y - yi) / (yj - yi) + xi;
      if (x < xIntersect)
        inside = !inside;
    }
  }
  return inside;
}

static float distToPolygon(float x, float y,
                           const std::vector<ImVec2> &polygon) {
  float minDist2 = 1e9f;
  int n = (int)polygon.size();
  for (int i = 0, j = n - 1; i < n; j = i++) {
    float ax = polygon[j].x, ay = polygon[j].y;
    float bx = polygon[i].x, by = polygon[i].y;
    float dx = bx - ax, dy = by - ay;
    float len2 = dx * dx + dy * dy;
    if (len2 < 1e-12f)
      continue;
    float t = std::clamp(((x - ax) * dx + (y - ay) * dy) / len2, 0.0f, 1.0f);
    float ppx = ax + t * dx, ppy = ay + t * dy;
    float ddx = x - ppx, ddy = y - ppy;
    float d2 = ddx * ddx + ddy * ddy;
    if (d2 < minDist2)
      minDist2 = d2;
  }
  return sqrtf(minDist2);
}

// 最近点投影: 返回多边形边界上离(x,y)最近的点(归一化坐标)
static ImVec2 nearestPointOnPolygon(float x, float y,
                                    const std::vector<ImVec2> &polygon) {
  float minDist2 = 1e9f;
  ImVec2 best(x, y);
  int n = (int)polygon.size();
  for (int i = 0, j = n - 1; i < n; j = i++) {
    float ax = polygon[j].x, ay = polygon[j].y;
    float bx = polygon[i].x, by = polygon[i].y;
    float dx = bx - ax, dy = by - ay;
    float len2 = dx * dx + dy * dy;
    if (len2 < 1e-12f)
      continue;
    float t = std::clamp(((x - ax) * dx + (y - ay) * dy) / len2, 0.0f, 1.0f);
    float ppx = ax + t * dx, ppy = ay + t * dy;
    float ddx = x - ppx, ddy = y - ppy;
    float d2 = ddx * ddx + ddy * ddy;
    if (d2 < minDist2) {
      minDist2 = d2;
      best = ImVec2(ppx, ppy);
    }
  }
  return best;
}

// ============================================================================
// 曲线归属加速: 每条曲线只在BB格子上做PIP，再用chamfer距离场近似
// 内部距边界距离。Pass1/boundaryFade/嵌套质量共用，避免重复扫边。
// ============================================================================
struct CurveAttrGrids {
  int pdiv = 0;
  int nCurves = 0;
  std::vector<CurveBitMask> mask; // 每格包含的曲线位 (不限条数)
  std::vector<int> bestCurve;  // 内部距最大的曲线, -1=外
  std::vector<float> bestDist; // 对应内部距 (图片UV)
  std::vector<float> curveDist; // [ci * pdiv² + idx], 外=-1

  int cellCount() const { return pdiv * pdiv; }
  float dist(int ci, int idx) const {
    return curveDist[(size_t)ci * (size_t)cellCount() + (size_t)idx];
  }
};

// 二值mask → 内部到外部的近似欧氏距离 (图片UV单位)
static void interiorDistChamfer(const std::vector<uint8_t> &inside, int w,
                                int h, float cellW, float cellH,
                                std::vector<float> &outDist) {
  const float INF = 1e20f;
  const size_t n = (size_t)w * (size_t)h;
  outDist.assign(n, -1.0f);
  std::vector<float> d(n);
  for (size_t i = 0; i < n; i++)
    d[i] = inside[i] ? INF : 0.0f;

  const float diag = sqrtf(cellW * cellW + cellH * cellH);
  auto at = [&](int i, int j) -> float & { return d[(size_t)j * w + i]; };

  for (int j = 0; j < h; j++) {
    for (int i = 0; i < w; i++) {
      if (!inside[(size_t)j * w + i])
        continue;
      float best = at(i, j);
      if (i > 0)
        best = std::min(best, at(i - 1, j) + cellW);
      if (j > 0)
        best = std::min(best, at(i, j - 1) + cellH);
      if (i > 0 && j > 0)
        best = std::min(best, at(i - 1, j - 1) + diag);
      if (i + 1 < w && j > 0)
        best = std::min(best, at(i + 1, j - 1) + diag);
      at(i, j) = best;
    }
  }
  for (int j = h - 1; j >= 0; j--) {
    for (int i = w - 1; i >= 0; i--) {
      if (!inside[(size_t)j * w + i])
        continue;
      float best = at(i, j);
      if (i + 1 < w)
        best = std::min(best, at(i + 1, j) + cellW);
      if (j + 1 < h)
        best = std::min(best, at(i, j + 1) + cellH);
      if (i + 1 < w && j + 1 < h)
        best = std::min(best, at(i + 1, j + 1) + diag);
      if (i > 0 && j + 1 < h)
        best = std::min(best, at(i - 1, j + 1) + diag);
      at(i, j) = best;
    }
  }

  for (size_t i = 0; i < n; i++) {
    if (inside[i])
      outDist[i] = (d[i] >= INF * 0.5f) ? 0.0f : d[i];
  }
}

// bitShift=1 → hybrid mask bit=(ci+1); bitShift=0 → bit=ci
static void buildCurveAttrGrids(CurveAttrGrids &out,
                                const std::vector<SoftBodyCurve> &curves,
                                int pdiv, float imgMinX, float imgMaxX,
                                float imgMinY, float imgMaxY, int bitShift) {
  out.pdiv = pdiv;
  out.nCurves = (int)curves.size();
  const int cells = pdiv * pdiv;
  out.mask.assign((size_t)cells, CurveBitMask{});
  out.bestCurve.assign((size_t)cells, -1);
  out.bestDist.assign((size_t)cells, -1.0f);
  out.curveDist.assign((size_t)out.nCurves * (size_t)cells, -1.0f);
  if (pdiv < 2 || curves.empty())
    return;

  float rangeX = imgMaxX - imgMinX;
  float rangeY = imgMaxY - imgMinY;
  if (rangeX < 1e-6f)
    rangeX = 1e-6f;
  if (rangeY < 1e-6f)
    rangeY = 1e-6f;
  const float cellW = (1.0f / (float)(pdiv - 1)) / rangeX;
  const float cellH = (1.0f / (float)(pdiv - 1)) / rangeY;

  auto iuToPi = [&](float iu) -> float {
    return (iu * rangeX + imgMinX) * (float)(pdiv - 1);
  };
  auto ivToPj = [&](float iv) -> float {
    return (iv * rangeY + imgMinY) * (float)(pdiv - 1);
  };

  std::atomic<int> nextCi{0};
  unsigned nThreads = (unsigned)std::max(
      1, std::min((int)curves.size(),
                  (int)std::max(1u, std::thread::hardware_concurrency())));

  auto worker = [&]() {
    std::vector<uint8_t> inside((size_t)cells, 0);
    std::vector<float> distLocal;
    for (;;) {
      int ci = nextCi.fetch_add(1, std::memory_order_relaxed);
      if (ci >= (int)curves.size())
        break;
      const auto &curve = curves[ci];
      std::fill(inside.begin(), inside.end(), (uint8_t)0);

      int pi0 = (int)std::floor(iuToPi(curve.bbMin.x)) - 1;
      int pi1 = (int)std::ceil(iuToPi(curve.bbMax.x)) + 1;
      int pj0 = (int)std::floor(ivToPj(curve.bbMin.y)) - 1;
      int pj1 = (int)std::ceil(ivToPj(curve.bbMax.y)) + 1;
      pi0 = std::clamp(pi0, 0, pdiv - 1);
      pi1 = std::clamp(pi1, 0, pdiv - 1);
      pj0 = std::clamp(pj0, 0, pdiv - 1);
      pj1 = std::clamp(pj1, 0, pdiv - 1);

      for (int pj = pj0; pj <= pj1; pj++) {
        float v = (float)pj / (float)(pdiv - 1);
        float iv = (v - imgMinY) / rangeY;
        for (int pi = pi0; pi <= pi1; pi++) {
          float u = (float)pi / (float)(pdiv - 1);
          float iu = (u - imgMinX) / rangeX;
          if (pointInPolygon(iu, iv, curve.densePath))
            inside[(size_t)pj * pdiv + pi] = 1;
        }
      }

      interiorDistChamfer(inside, pdiv, pdiv, cellW, cellH, distLocal);
      float *dst = out.curveDist.data() + (size_t)ci * (size_t)cells;
      for (int i = 0; i < cells; i++)
        dst[i] = inside[i] ? distLocal[i] : -1.0f;
    }
  };

  if (nThreads <= 1) {
    worker();
  } else {
    std::vector<std::thread> pool;
    pool.reserve(nThreads);
    for (unsigned t = 0; t < nThreads; t++)
      pool.emplace_back(worker);
    for (auto &th : pool)
      th.join();
  }

  // 合并: mask / bestCurve / bestDist
  for (int ci = 0; ci < out.nCurves; ci++) {
    const int bit = ci + bitShift;
    const float *src = out.curveDist.data() + (size_t)ci * (size_t)cells;
    for (int idx = 0; idx < cells; idx++) {
      float d = src[idx];
      if (d < 0.0f)
        continue;
      out.mask[idx].set(bit);
      if (d > out.bestDist[idx]) {
        out.bestDist[idx] = d;
        out.bestCurve[idx] = ci;
      }
    }
  }
}

// ============================================================================
// initFlatMesh — 初始化平坦网格 (NDC坐标)
// ============================================================================
void SoftBodyDeformer::initFlatMesh() {
  int div = meshDiv;
  if (div < 2)
    return;
  vertexBuffer.resize(vertexCount * 5);
  for (int j = 0; j < div; j++) {
    for (int i = 0; i < div; i++) {
      int idx = (j * div + i) * 5;
      float u = (float)i / (div - 1);
      float v = (float)j / (div - 1);
      vertexBuffer[idx + 0] = u * 2.0f - 1.0f; // NDC x
      vertexBuffer[idx + 1] = v * 2.0f - 1.0f; // NDC y
      vertexBuffer[idx + 2] = 0.0f;
      vertexBuffer[idx + 3] = u;
      vertexBuffer[idx + 4] = v;
    }
  }
}

// ============================================================================
// computeDomeZ — 预计算每个粒子的穹顶z高度 (rebuild时调用一次)
// 球冠模型: R=0.1m, h=sb_dome_height, z=(h-R)+sqrt(R²-r²)
// 重叠区域: 纺锤形(中线z=0, 边缘max, smoothstep过渡)
// ============================================================================
void SoftBodyDeformer::computeDomeZ() {
  float h = g_config.sbDomeHeight;
  if (h <= 0.0f || curves.empty()) {
    for (int idx : activeIndices)
      particles[idx].domeZ = 0.0f;
    return;
  }
  const float SPHERE_R = 0.1f;
  const float R2 = SPHERE_R * SPHERE_R;
  float scale = g_config.sbScale;

  for (int idx : activeIndices) {
    auto &p = particles[idx];
    p.domeZ = 0.0f;
    float bf = p.boundaryFade;
    if (bf <= 0.01f)
      continue;

    // 用rest NDC位置计算(静态, 不随物理变形变化)
    float ndcX = p.ndcX;
    float ndcY = p.ndcY;

    int hitCount = 0;
    float dome1 = 0, distB1 = 0, dome2 = 0, distB2 = 0;
    for (const auto &curve : curves) {
      float ddx = ndcX - curve.centerNDC.x;
      float ddy = ndcY - curve.centerNDC.y;
      float dx_m = ddx * scale;
      float dy_m = ddy * scale;
      float r2 = dx_m * dx_m + dy_m * dy_m;
      if (r2 >= R2)
        continue;
      float dome = (h - SPHERE_R) + sqrtf(R2 - r2);
      if (dome <= 0.0f)
        continue;
      dome *= bf;
      float rx = std::max(curve.radiusX * 2.0f, 1e-6f);
      float ry = std::max(curve.radiusY * 2.0f, 1e-6f);
      float dc = sqrtf((ddx / rx) * (ddx / rx) + (ddy / ry) * (ddy / ry));
      float distB = 1.0f - std::min(dc, 1.0f);
      hitCount++;
      if (hitCount == 1) {
        dome1 = dome;
        distB1 = distB;
      } else if (hitCount == 2) {
        dome2 = dome;
        distB2 = distB;
      }
    }
    if (hitCount <= 1) {
      p.domeZ = dome1;
    } else {
      float t = fabsf(distB1 - distB2) / (distB1 + distB2 + 1e-6f);
      float smoothT = t * t * (3.0f - 2.0f * t);
      p.domeZ = std::max(dome1, dome2) * smoothT;
    }
  }
}

// ============================================================================
// computeRenderVertices — 物理坐标(米) → NDC坐标 + 读取预计算的穹顶z
//
// 穹顶效果(伪3D凸起):
//   1. 计算每个质点到曲线中心的归一化距离 d∈[0,1]
//   2. 球冠高度: z = domeHeight × sqrt(1 - d²)  (中心最高, 边缘为0)
//   3. 伪透视放大: 以曲线中心为原点, 按z放大XY间距
//      mag = 1 + z × perspectiveFactor
//      效果: 中心区域纹理被放大 → 凸起视觉
// ============================================================================
void SoftBodyDeformer::computeRenderVertices() {
  float *vb = vertexBuffer.data();
  float invScale = 1.0f / g_config.sbScale;
  float domeHeight = g_config.sbDomeHeight;
  const float perspectiveDist = 3.0f;

  // ====================================================================
  // 全图布料/混合模式: 物理网格 → 渲染网格 双线性插值
  // ====================================================================
  if ((fullMeshMode || hybridMode) && physDiv > 0 && physDiv < meshDiv) {
    int pdiv = physDiv;
    int rdiv = meshDiv;

    // 1. 计算每个物理质点的渲染NDC坐标
    //    使用栈上数组避免每帧分配
    static thread_local std::vector<float> pnx, pny;
    pnx.resize(particleCount);
    pny.resize(particleCount);

    for (int idx : activeIndices) {
      const auto &p = particles[idx];
      float bf = p.boundaryFade;
      float physNdcX = p.px * invScale;
      float physNdcY = p.py * invScale;
      if (p.invMass <= 0) {
        // 锚点: 直接用rest NDC (不变形)
        pnx[idx] = p.ndcX;
        pny[idx] = p.ndcY;
      } else {
        // 自由质点: 按boundaryFade混合 (1.0=完全物理变形)
        pnx[idx] = p.ndcX + (physNdcX - p.ndcX) * bf;
        pny[idx] = p.ndcY + (physNdcY - p.ndcY) * bf;
      }
    }

    // 2. 双线性插值填充整个渲染网格
    float scaleF = (float)(pdiv - 1) / (float)(rdiv - 1);
    for (int j = 0; j < rdiv; j++) {
      for (int i = 0; i < rdiv; i++) {
        float fx = (float)i * scaleF;
        float fy = (float)j * scaleF;
        int pix = (int)fx, piy = (int)fy;
        float tx = fx - pix, ty = fy - piy;
        if (pix >= pdiv - 1) {
          pix = pdiv - 2;
          tx = 1.0f;
        }
        if (piy >= pdiv - 1) {
          piy = pdiv - 2;
          ty = 1.0f;
        }

        int i00 = piy * pdiv + pix;
        int i10 = piy * pdiv + (pix + 1);
        int i01 = (piy + 1) * pdiv + pix;
        int i11 = (piy + 1) * pdiv + (pix + 1);

        float w00 = (1.0f - tx) * (1.0f - ty);
        float w10 = tx * (1.0f - ty);
        float w01 = (1.0f - tx) * ty;
        float w11 = tx * ty;

        int ridx = (j * rdiv + i) * 5;
        vb[ridx + 0] =
            pnx[i00] * w00 + pnx[i10] * w10 + pnx[i01] * w01 + pnx[i11] * w11;
        vb[ridx + 1] =
            pny[i00] * w00 + pny[i10] * w10 + pny[i01] * w01 + pny[i11] * w11;
        vb[ridx + 2] = 0.0f;
      }
    }
    return;
  }

  // ====================================================================
  // 曲线模式: 1:1 映射 (物理顶点 = 渲染顶点)
  // z = 预计算的domeZ (rebuild时算好, 每帧不变)
  //
  // 重力补偿: 物理空间中粒子受重力下垂 offsetY = g*mass/k
  // 渲染时从py减去offsetY → 静止时渲染=原图(无永久下垂)
  // 动态交互时重力仍影响运动(果冻效果), 仅补偿稳态偏移
  // 负质量(sbMass<0): 重力反转=浮力, offsetY为负→粒子上浮
  // ====================================================================
  float massSign = (g_config.sbMass >= 0.0f) ? 1.0f : -1.0f;
  // 弹簧刚度按网格分辨率缩放 (与update()一致)
  float k_curve_ref = g_config.sbSpringK * g_config.sbStiffness;
  float k_curve = k_curve_ref;
  if (physDiv > 0) {
    float sr = 16.0f / (float)physDiv;
    k_curve = k_curve_ref * sr * sr;
  }
  float gravEff = g_config.sbGravity * g_config.gravityFactor * massSign;

  for (int idx : activeIndices) {
    const auto &p = particles[idx];
    float bf = p.boundaryFade;
    float physNdcX = p.px * invScale;
    // 不做重力补偿: 让重力下垂在稳态时可见 (果冻/布料自然下垂效果)
    float physNdcY = p.py * invScale;

    float ndcX = p.ndcX + (physNdcX - p.ndcX) * bf;
    float ndcY = p.ndcY + (physNdcY - p.ndcY) * bf;

    vb[idx * 5 + 0] = ndcX;
    vb[idx * 5 + 1] = ndcY;
    vb[idx * 5 + 2] = p.domeZ;
  }
}

// ============================================================================
// setImageBounds — 设置 mesh UV ↔ 图片归一化坐标的转换参数
//
// mesh UV [0,1] 覆盖 图片+阴影区域
// 图片实际占据 mesh UV [imgMinX, imgMaxX] × [imgMinY, imgMaxY]
// 图片归一化坐标 c ↔ mesh UV: meshUV = imgMin + c * (imgMax - imgMin)
// ============================================================================
void SoftBodyDeformer::setImageBounds(float minX, float maxX, float minY,
                                      float maxY) {
  imgMinX = minX;
  imgMaxX = maxX;
  imgMinY = minY;
  imgMaxY = maxY;
}

// ============================================================================
// rebuild — 从曲线重建质点系统
//
// 关键: mesh UV ≠ 图片归一化坐标 (因MVP含阴影padding)
//   mesh UV → 图片坐标: imgC = (meshUV - imgMin) / (imgMax - imgMin)
//   图片坐标 → mesh UV: meshUV = imgMin + imgC * (imgMax - imgMin)
//
// 1. mesh UV → 图片坐标 → 曲线相交测试
// 2. NDC坐标→物理坐标(米): meters = ndc * sbScale
// 3. 边缘质点固定(invMass=0), 内部按距边缘比例赋质量
// 4. PBD距离约束: 相邻质点, restLength=物理距离(米)
// ============================================================================
void SoftBodyDeformer::rebuild(int div) {
  meshDiv = div;
  vertexCount = div * div;

  // 物理网格分辨率: 不超过256 (更高分辨率由渲染网格bilinear插值覆盖)
  // 物理在256×256=65536粒子已经足够精确, 渲染用1024×1024产生平滑视觉效果
  if (fullMeshMode && curves.empty()) {
    physDiv = g_config.sbClothMeshDivisions;
  } else {
    physDiv = std::min(div, 256);
  }
  particleCount = physDiv * physDiv;

  vertexBuffer.resize(vertexCount * 5);
  initFlatMesh();
  particles.resize(particleCount);

  float scale = g_config.sbScale;

  // 初始化所有质点为不活跃，但设置正确的NDC坐标(用于GPU渲染输出)
  for (int j2 = 0; j2 < physDiv; j2++) {
    for (int i2 = 0; i2 < physDiv; i2++) {
      int idx = j2 * physDiv + i2;
      float u2 = (float)i2 / (physDiv - 1);
      float v2 = (float)j2 / (physDiv - 1);
      float ndcX2 = u2 * 2.0f - 1.0f;
      float ndcY2 = v2 * 2.0f - 1.0f;
      float mx2 = ndcX2 * scale;
      float my2 = ndcY2 * scale;
      particles[idx].invMass = 0;
      particles[idx].curveIdx = -1;
      particles[idx].restX = mx2; // 正确的静止位置
      particles[idx].restY = my2;
      particles[idx].px = mx2;
      particles[idx].py = my2;
      particles[idx].prevX = mx2;
      particles[idx].prevY = my2;
      particles[idx].ndcX = ndcX2;
      particles[idx].ndcY = ndcY2;
      particles[idx].curveMask = 0;
      particles[idx].boundaryFade = 0;
    }
  }
  activeIndices.clear();

  if (curves.empty()) {
    if (fullMeshMode) {
      rebuildFullMesh();
      return;
    }
    active = false;
    constraints.clear();
    return;
  }

  // 混合模式: 有曲线 + fullMeshMode=true → 曲线布料 + 全图布料同时运行
  if (hybridMode && fullMeshMode) {
    rebuildHybrid(div);
    return;
  }

  // mesh UV → 图片坐标 转换参数
  float rangeX = imgMaxX - imgMinX;
  float rangeY = imgMaxY - imgMinY;
  if (rangeX < 1e-6f)
    rangeX = 1e-6f;
  if (rangeY < 1e-6f)
    rangeY = 1e-6f;

  int pdiv = physDiv;               // 物理网格细分
  bool needBilinear = (pdiv < div); // 物理网格<渲染网格时需要双线性插值

  CurveAttrGrids attr;
  buildCurveAttrGrids(attr, curves, pdiv, imgMinX, imgMaxX, imgMinY, imgMaxY,
                      /*bitShift=*/0);

  // 遍历物理网格, 用预计算归属网格激活质点
  for (int j = 0; j < pdiv; j++) {
    for (int i = 0; i < pdiv; i++) {
      int idx = j * pdiv + i;
      // mesh UV (物理网格坐标 → 映射到渲染网格UV范围)
      float mu = (float)i / (pdiv - 1);
      float mv = (float)j / (pdiv - 1);

      bool insideAny = attr.bestCurve[idx] >= 0;
      float ndcX = mu * 2.0f - 1.0f;
      float ndcY = mv * 2.0f - 1.0f;
      float mx = ndcX * scale;
      float my = ndcY * scale;

      // 混合模式: 曲线外的粒子也激活(作为全图布料)
      bool activateAsCloth = hybridMode;

      if (insideAny || activateAsCloth) {
        auto &p = particles[idx];
        p.ndcX = ndcX;
        p.ndcY = ndcY;
        p.restX = mx;
        p.restY = my;
        p.px = mx;
        p.py = my;
        p.prevX = mx;
        p.prevY = my;
        p.curveIdx = attr.bestCurve[idx];
        p.boundaryFade = 0;
        p.curveMask = attr.mask[idx];

        // 混合模式: 全图布料锚点
        if (hybridMode && !insideAny) {
          p.curveMask = 1; // 全局全图布料mask
        }

        activeIndices.push_back(idx);
      }
    }
  }

  // ================================================================
  // 边缘检测: 邻居不活跃(不在任何曲线内) = 边缘
  // ================================================================
  auto isEdgeVertex = [&](int i, int j) -> bool {
    auto checkNeighbor = [&](int ni, int nj) -> bool {
      if (ni < 0 || ni >= pdiv || nj < 0 || nj >= pdiv)
        return true;
      return particles[nj * pdiv + ni].curveMask == 0;
    };
    return checkNeighbor(i - 1, j) || checkNeighbor(i + 1, j) ||
           checkNeighbor(i, j - 1) || checkNeighbor(i, j + 1);
  };

  // ================================================================
  // 初始冲量随机方向 (XY平面, 每次rebuild随机一次)
  // 种子按时间初始化: 每次启动FCC效果不同
  // ================================================================
  static unsigned int s_rngCurve = sbTimeSeed();
  s_rngCurve ^= s_rngCurve << 13;
  s_rngCurve ^= s_rngCurve >> 17;
  s_rngCurve ^= s_rngCurve << 5;
  float impulseAngle = (s_rngCurve / 4294967296.0f) * 6.2831853f;

  // ================================================================
  // 标记边缘/内部
  // ================================================================
  int freeCount = 0;
  int snappedCount = 0;

  // 混合模式全图布料锚点
  int clothAx0 = 0, clothAx1 = 0, clothAy0 = 0, clothAy1 = 0;
  if (hybridMode) {
    float shrinkRatio = 0.60f;
    clothAx0 = (int)std::round((0.5f - 0.5f * shrinkRatio) * pdiv);
    clothAx1 = (int)std::round((0.5f + 0.5f * shrinkRatio) * pdiv);
    clothAy0 = (int)std::round((0.5f - 0.5f * shrinkRatio) * pdiv);
    clothAy1 = (int)std::round((0.5f + 0.5f * shrinkRatio) * pdiv);
  }

  for (int idx : activeIndices) {
    int j = idx / pdiv;
    int i = idx % pdiv;
    auto &p = particles[idx];

    // 混合模式: 全图布料粒子(curveIdx<0)使用全图布料锚点逻辑
    if (hybridMode && p.curveIdx < 0) {
      bool isAnchor = ((i == clothAx0 || i == clothAx1) &&
                       (j == clothAy0 || j == clothAy1));
      if (isAnchor) {
        p.invMass = 0;
        p.boundaryFade = 0;
      } else {
        p.invMass = 1.0f;
        freeCount++;
        p.boundaryFade = -1.0f; // 待计算
      }
      continue;
    }

    // 曲线内粒子: 重叠区域取各曲线fade的平均值
    float fadeSum = 0;
    int curveHitCount = 0;
    for (int ci2 = 0; ci2 < (int)curves.size(); ci2++) {
      float dB2 = attr.dist(ci2, idx);
      if (dB2 < 0.0f)
        continue;
      const auto &curve2 = curves[ci2];
      float refR2 = std::max(curve2.radiusX, curve2.radiusY);
      float cellSizeImg = 1.0f / ((pdiv - 1) * std::max(rangeX, rangeY));
      float fadeRange2 = std::max(refR2 * 0.3f, cellSizeImg * 12.0f);
      float rawFade2 = std::min(dB2 / fadeRange2, 1.0f);
      fadeSum += rawFade2 * rawFade2 * (3.0f - 2.0f * rawFade2);
      curveHitCount++;
    }
    if (curveHitCount > 0) {
      p.boundaryFade = fadeSum / curveHitCount;
      // 物理边界条件: 边缘粒子(bf低)固定(invMass=0)
      // 形成四面均匀的边界框架，中心粒子在重力下弯曲变形
      float edgeThreshold = 0.05f;
      if (p.boundaryFade < edgeThreshold) {
        p.invMass = 0.0f; // 固定: 边缘框架不动
      } else {
        p.invMass = 1.0f;
        freeCount++;
        // 初始冲量: XY平面随机方向, 全值不衰减
        if (applyImpulse && g_config.sbInitialImpulse > 0.0f) {
          float imp = g_config.sbInitialImpulse * g_config.forceFactor;
          p.prevX = p.restX - cosf(impulseAngle) * imp;
          p.prevY =
              p.restY - sinf(impulseAngle) * imp * 0.5f;
        }
      }
    }
  }

  // 混合模式: 计算全图布料粒子的boundaryFade (到锚点距离)
  if (hybridMode) {
    float anchorNdcX[4], anchorNdcY[4];
    int validAnchors = 0;
    for (int a = 0; a < 4; a++) {
      int ai = clothAnchors[a];
      if (ai >= 0 && ai < particleCount) {
        anchorNdcX[validAnchors] = particles[ai].ndcX;
        anchorNdcY[validAnchors] = particles[ai].ndcY;
        validAnchors++;
      }
    }
    float maxAnchorDist = 1e-6f;
    for (int idx : activeIndices) {
      if (particles[idx].boundaryFade < 0) {
        auto &p = particles[idx];
        float minD2 = 1e9f;
        for (int a = 0; a < validAnchors; a++) {
          float dx = p.ndcX - anchorNdcX[a];
          float dy = p.ndcY - anchorNdcY[a];
          float d2 = dx * dx + dy * dy;
          if (d2 < minD2)
            minD2 = d2;
        }
        float dist = sqrtf(minD2);
        if (dist > maxAnchorDist)
          maxAnchorDist = dist;
      }
    }
    for (int idx : activeIndices) {
      if (particles[idx].boundaryFade < 0) {
        auto &p = particles[idx];
        float minD2 = 1e9f;
        for (int a = 0; a < validAnchors; a++) {
          float dx = p.ndcX - anchorNdcX[a];
          float dy = p.ndcY - anchorNdcY[a];
          float d2 = dx * dx + dy * dy;
          if (d2 < minD2)
            minD2 = d2;
        }
        float normDist = std::min(sqrtf(minD2) / maxAnchorDist, 1.0f);
        p.boundaryFade =
            std::max(0.05f, normDist * normDist * (3.0f - 2.0f * normDist));
      }
    }
  }

  // 质量设置: 嵌套曲线 — 内框粒子总质量 = mult × 外框粒子总质量(基础)
  // 平滑过渡最后计算, 只增加不减小: 每层独立贡献, 取max
  float gridCells = (float)(physDiv * physDiv);
  // sbMinMass钳制总质量(除以gridCells之前), 保证每粒子质量 = max(|总质量|,sbMinMass)/gridCells
  float massPerCurve = std::max(fabsf(g_config.sbMass), g_config.sbMinMass) / gridCells;
  float massPerCloth = std::max(g_config.sbClothMass, g_config.sbMinMass) / gridCells;
  float invMassCloth = 1.0f / massPerCloth;

  // 预计算每条曲线的粒子数
  std::vector<int> curveParticleCount(curves.size(), 0);
  for (int idx : activeIndices) {
    const auto &mask = particles[idx].curveMask;
    for (int ci = 0; ci < (int)curves.size(); ci++)
      if (mask.test(ci))
        curveParticleCount[ci]++;
  }

  // 嵌套质量倍率: 每个内层曲线独立计算贡献, 取max
  // layer_ratio = 1.0 + fade_k * (target_k - 1.0)
  // target_k = mult * N_{k-1} / N_k (外层基础粒子数, 非递归)
  auto nestingMassRatio = [&](int idx) -> float {
    struct Entry {
      float fade;
      int count;
    };
    std::vector<Entry> entries;
    entries.reserve(curves.size());
    for (int ci = 0; ci < (int)curves.size(); ci++) {
      float dB = attr.dist(ci, idx);
      if (dB < 0.0f)
        continue;
      const auto &c = curves[ci];
      float refR = std::max(c.radiusX, c.radiusY);
      float cellSizeImg = 1.0f / ((pdiv - 1) * std::max(rangeX, rangeY));
      float fadeRange = std::max(refR * 0.3f, cellSizeImg * 12.0f);
      float raw = std::min(dB / fadeRange, 1.0f);
      entries.push_back({raw * raw * (3.0f - 2.0f * raw), curveParticleCount[ci]});
    }
    int n = (int)entries.size();
    if (n <= 1)
      return 1.0f;
    // 按粒子数降序 (外层在前)
    std::sort(entries.begin(), entries.end(),
              [](const Entry &a, const Entry &b) { return a.count > b.count; });
    // 每个内层独立贡献, 取max — 只增加不减小
    float ratio = 1.0f;
    float mult = g_config.sbNestingMassMult;
    for (int k = 1; k < n; k++) {
      float N_outer = (float)entries[k - 1].count;
      float N_inner = (float)entries[k].count;
      if (N_inner < 1.0f)
        continue;
      float targetRatio = mult * N_outer / N_inner;
      float layerRatio = 1.0f + entries[k].fade * (targetRatio - 1.0f);
      ratio = std::max(ratio, layerRatio);
    }
    return ratio;
  };

  for (int idx : activeIndices) {
    if (particles[idx].invMass > 0) {
      if (hybridMode && particles[idx].curveIdx < 0)
        particles[idx].invMass = invMassCloth;
      else {
        // 线框独立物理参数: 覆盖嵌套质量叠加规则
        int ci = particles[idx].curveIdx;
        if (ci >= 0 && ci < (int)curves.size() &&
            curves[ci].physics.active) {
          float cMassMult = curves[ci].physics.massMult;
          float cEffMult = fabsf(cMassMult);
          float cMass =
              std::max(massPerCurve * nestingMassRatio(idx) * cEffMult, g_config.sbMinMass / gridCells);
          particles[idx].invMass = 1.0f / cMass;
        } else {
          float curveMass = massPerCurve * nestingMassRatio(idx);
          particles[idx].invMass = 1.0f / curveMass;
        }
      }
    }
  }

  // PBD kCorr 预计算表: 每条曲线独立stiffness → kCorr
  int sbIters = std::max(1, g_config.sbIterations);
  std::vector<float> kCorrTable(curves.size() + 1);
  kCorrTable[0] =
      1.0f - powf(1.0f - g_config.sbStiffness, 1.0f / sbIters);
  for (size_t ci = 0; ci < curves.size(); ci++)
    kCorrTable[ci + 1] = curves[ci].physics.active
                             ? 1.0f - powf(1.0f - curves[ci].physics.stiffness,
                                           1.0f / sbIters)
                             : kCorrTable[0];

  // PBD距离约束: 所有活跃粒子相邻即连接 (一个mesh一个整体)
  constraints.clear();
  for (int j = 0; j < pdiv; j++) {
    for (int i = 0; i < pdiv; i++) {
      int idx = j * pdiv + i;
      if (particles[idx].curveMask == 0)
        continue;

      auto addCon = [&](int i2, int j2) {
        if (i2 < 0 || i2 >= pdiv || j2 < 0 || j2 >= pdiv)
          return;
        int idx2 = j2 * pdiv + i2;
        if (particles[idx2].curveMask == 0)
          return;
        float dx = particles[idx2].restX - particles[idx].restX;
        float dy = particles[idx2].restY - particles[idx].restY;
        float dist = sqrtf(dx * dx + dy * dy);
        if (dist > 1e-8f) {
          // per-constraint kCorr: 同曲线且有自定义参数→用该曲线stiffness
          float conKCorr = kCorrTable[0];
          int ci = particles[idx].curveIdx;
          if (ci >= 0 && ci == particles[idx2].curveIdx &&
              ci < (int)curves.size() && curves[ci].physics.active)
            conKCorr = kCorrTable[ci + 1];
          constraints.push_back({idx, idx2, dist, conKCorr});
        }
      };
      addCon(i + 1, j);
      addCon(i, j + 1);
      addCon(i + 1, j + 1);
      addCon(i - 1, j + 1);
    }
  }

  active = !constraints.empty();
  pinBindRegions(&freeCount);
  computeDomeZ();
  computeRenderVertices();
  dbgPrint("[布料] rebuild: pdiv=%d(渲染=%d), 质点=%zu(自由=%d), 约束=%zu, "
           "hybrid=%d\n",
           pdiv, div, activeIndices.size(), freeCount, constraints.size(),
           hybridMode ? 1 : 0);
}
// ============================================================================
// rebuildHybrid — 混合模式: 曲线布料 + 全图布料同时运行
//
// 所有粒子活跃(全图布料), 曲线内粒子额外标记curveMask
// 全图布料锚点在中心, 曲线边缘不固定(与全图布料共享PBD约束)
// 右键交互: 曲线内影响布料参数, 曲线外影响全图布料参数
// ============================================================================
void SoftBodyDeformer::rebuildHybrid(int div) {
  int pdiv = physDiv;
  if (pdiv < 4) {
    active = false;
    return;
  }

  float scale = g_config.sbScale;
  int freeCount = 0;

  // 初始冲量随机方向 (XY平面, 每次rebuild随机一次)
  // 种子按时间初始化: 每次启动FCC效果不同
  static unsigned int s_rngHybrid = sbTimeSeed() * 3 + 7;
  s_rngHybrid ^= s_rngHybrid << 13;
  s_rngHybrid ^= s_rngHybrid >> 17;
  s_rngHybrid ^= s_rngHybrid << 5;
  float hybridImpulseAngle = (s_rngHybrid / 4294967296.0f) * 6.2831853f;

  // 全图布料锚点: 图片中心区域
  float shrinkRatio = 0.60f;
  int ax0 = (int)std::round((0.5f - 0.5f * shrinkRatio) * pdiv);
  int ax1 = (int)std::round((0.5f + 0.5f * shrinkRatio) * pdiv);
  int ay0 = (int)std::round((0.5f - 0.5f * shrinkRatio) * pdiv);
  int ay1 = (int)std::round((0.5f + 0.5f * shrinkRatio) * pdiv);

  // mesh UV → 图片坐标
  float rangeX = imgMaxX - imgMinX;
  float rangeY = imgMaxY - imgMinY;
  if (rangeX < 1e-6f)
    rangeX = 1e-6f;
  if (rangeY < 1e-6f)
    rangeY = 1e-6f;

  // 曲线归属网格 (并行PIP + 距离场)，供Pass1/fade/嵌套质量复用
  CurveAttrGrids attr;
  {
    auto t0 = std::chrono::high_resolution_clock::now();
    buildCurveAttrGrids(attr, curves, pdiv, imgMinX, imgMaxX, imgMinY, imgMaxY,
                        /*bitShift=*/1);
    auto t1 = std::chrono::high_resolution_clock::now();
    double ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    dbgPrint("[混合] 曲线归属网格: %.1fms curves=%zu physDiv=%d\n", ms,
             curves.size(), pdiv);
  }

  // Pass 1: Mark curveIdx for ALL particles (must complete before edge detection)
  for (int pj = 0; pj < pdiv; pj++) {
    for (int pi = 0; pi < pdiv; pi++) {
      int idx = pj * pdiv + pi;
      float u = (float)pi / (pdiv - 1);
      float v = (float)pj / (pdiv - 1);
      float ndcX = u * 2.0f - 1.0f;
      float ndcY = v * 2.0f - 1.0f;
      float mx = ndcX * scale;
      float my = ndcY * scale;

      auto &p = particles[idx];
      p.ndcX = ndcX;
      p.ndcY = ndcY;
      p.restX = mx;
      p.restY = my;
      p.px = mx;
      p.py = my;
      p.prevX = mx;
      p.prevY = my;
      p.curveIdx = attr.bestCurve[idx];
      p.curveMask = attr.mask[idx];
      p.curveMask.set(0); // bit0=全图布料 + 曲线bits
    }
  }

  // Pass 2: Edge detection + invMass/bf assignment
  for (int pj = 0; pj < pdiv; pj++) {
    for (int pi = 0; pi < pdiv; pi++) {
      int idx = pj * pdiv + pi;
      auto &p = particles[idx];
      int curveHitCount = (p.curveIdx >= 0) ? 1 : 0;

      auto checkNbEdge = [&](int ni, int nj) -> bool {
        if (ni < 0 || ni >= pdiv || nj < 0 || nj >= pdiv)
          return true;
        return particles[nj * pdiv + ni].curveIdx < 0;
      };
      bool isCurveEdge = (curveHitCount > 0 &&
                          (checkNbEdge(pi - 1, pj) || checkNbEdge(pi + 1, pj) ||
                           checkNbEdge(pi, pj - 1) || checkNbEdge(pi, pj + 1)));

      bool isAnchor = ((pi == ax0 || pi == ax1) && (pj == ay0 || pj == ay1));
      if (isAnchor) {
        p.invMass = 0;
        p.boundaryFade = 0;
        int anchorSlot = (pi == ax0 ? 0 : 1) + (pj == ay0 ? 0 : 2);
        if (anchorSlot >= 0 && anchorSlot < 4)
          clothAnchors[anchorSlot] = idx;
      } else if (isCurveEdge) {
        // 曲线边缘: 固定(invMass=0), 形成刚性线框边界
        p.invMass = 0.0f;
        p.boundaryFade = 0.0f;
      } else {
        p.invMass = 1.0f;
        freeCount++;
        p.boundaryFade = -1.0f; // 待计算

        if (curveHitCount > 0) {
          if (applyImpulse && g_config.sbInitialImpulse > 0.0f) {
            float imp = g_config.sbInitialImpulse * g_config.forceFactor;
            p.prevX = p.restX - cosf(hybridImpulseAngle) * imp;
            p.prevY = p.restY - sinf(hybridImpulseAngle) * imp * 0.5f;
          }
        } else if (g_config.sbClothInitialImpulse > 0.0f && applyImpulse) {
          float imp = g_config.sbClothInitialImpulse * g_config.forceFactor;
          p.prevX = p.restX - cosf(hybridImpulseAngle) * imp;
          p.prevY = p.restY - sinf(hybridImpulseAngle) * imp * 0.5f;
        }
      }

      activeIndices.push_back(idx);
    }
  }
  // Pass 2b: 曲线边缘粒子转为布料类型 — 跟随全图布料晃动
  // 原设计: 边缘粒子固定(invMass=0) → 布料晃动时边缘不动 → 可见错位
  // 修复: 边缘粒子作为布料类型参与物理, 跟随全图布料位移
  //   curveIdx=-1 → uploadToGPU中bf取负 → GPU端识别为布料(无重力,布料弹簧)
  //   PBD单向约束: 布料(边缘)不被曲线带动, 但曲线可被边缘带动
  //   → 布料晃动 → 边缘跟随 → 曲线内部通过PBD跟随边缘
  for (int pj = 0; pj < pdiv; pj++) {
    for (int pi = 0; pi < pdiv; pi++) {
      int idx = pj * pdiv + pi;
      auto &p = particles[idx];
      // 锚点保持固定
      bool isAnchor = false;
      for (int a = 0; a < 4; a++) {
        if (clothAnchors[a] == idx) { isAnchor = true; break; }
      }
      if (isAnchor) continue;
      // 曲线边缘粒子: invMass=0, bf=0, curveIdx>=0 (Pass 2设置)
      if (p.invMass <= 0.0f && p.boundaryFade == 0.0f && p.curveIdx >= 0) {
        p.curveIdx = -1;       // 布料类型
        p.invMass = 1.0f;      // 动态(后续设为布料质量)
        p.boundaryFade = -1.0f; // 待计算(布料类型bf)
        freeCount++;
      }
    }
  }
  // 计算boundaryFade: 到锚点距离 (全图布料) 或到曲线边界距离 (布料)
  float anchorNdcX[4], anchorNdcY[4];
  int validAnchors = 0;
  for (int a = 0; a < 4; a++) {
    int ai = clothAnchors[a];
    if (ai >= 0 && ai < particleCount) {
      anchorNdcX[validAnchors] = particles[ai].ndcX;
      anchorNdcY[validAnchors] = particles[ai].ndcY;
      validAnchors++;
    }
  }
  float maxAnchorDist = 1e-6f;
  for (int idx : activeIndices) {
    auto &p = particles[idx];
    if (p.boundaryFade < 0) {
      float minD2 = 1e9f;
      for (int a = 0; a < validAnchors; a++) {
        float dx = p.ndcX - anchorNdcX[a];
        float dy = p.ndcY - anchorNdcY[a];
        float d2 = dx * dx + dy * dy;
        if (d2 < minD2)
          minD2 = d2;
      }
      float dist = sqrtf(minD2);
      if (dist > maxAnchorDist)
        maxAnchorDist = dist;
    }
  }
  for (int idx : activeIndices) {
    auto &p = particles[idx];
    if (p.boundaryFade < 0) {
      if (p.curveIdx >= 0) {
        // 曲线内粒子: bf=到曲线边界的smoothstep(重叠区域取平均值=融合)
        float fadeSum = 0;
        int hitCount = 0;
        for (int ci = 0; ci < (int)curves.size(); ci++) {
          float dB = attr.dist(ci, idx);
          if (dB < 0.0f)
            continue;
          float refR = std::max(curves[ci].radiusX, curves[ci].radiusY);
          float cellSizeImg = 1.0f / ((pdiv - 1) * std::max(rangeX, rangeY));
          float fadeRange = std::max(refR * 0.3f, cellSizeImg * 12.0f);
          float rawFade = std::min(dB / fadeRange, 1.0f);
          fadeSum += rawFade * rawFade * (3.0f - 2.0f * rawFade);
          hitCount++;
        }
        float curveBF =
            hitCount > 0 ? fadeSum / hitCount : 0.0f;
        // 混合模式: 曲线粒子bf不低于同位置的布料bf
        // 确保布料晃动通过PBD传播到曲线后, 渲染能正确显示位移
        // 否则曲线边缘bf过低(0.05) → 抑制95%的布料传播位移 → 可见错位
        float minD2c = 1e9f;
        for (int a = 0; a < validAnchors; a++) {
          float dx = p.ndcX - anchorNdcX[a];
          float dy = p.ndcY - anchorNdcY[a];
          float d2 = dx * dx + dy * dy;
          if (d2 < minD2c)
            minD2c = d2;
        }
        float distC = sqrtf(minD2c);
        float normDistC = std::min(distC / maxAnchorDist, 1.0f);
        float clothBF = normDistC * normDistC * (3.0f - 2.0f * normDistC);
        p.boundaryFade = std::max(curveBF, clothBF);
      } else {
        // 全图布料粒子: 用到锚点距离做bf
        float minD2 = 1e9f;
        for (int a = 0; a < validAnchors; a++) {
          float dx = p.ndcX - anchorNdcX[a];
          float dy = p.ndcY - anchorNdcY[a];
          float d2 = dx * dx + dy * dy;
          if (d2 < minD2)
            minD2 = d2;
        }
        float dist = sqrtf(minD2);
        float normDist = std::min(dist / maxAnchorDist, 1.0f);
        float fade = normDist * normDist * (3.0f - 2.0f * normDist);
        p.boundaryFade = std::max(0.05f, fade);
      }
    }
  }

  // 质量设置: 嵌套曲线 — 内框粒子总质量 = mult × 外框粒子总质量(基础)
  float gridCells = (float)(physDiv * physDiv);
  float massPerCurve = std::max(fabsf(g_config.sbMass), g_config.sbMinMass) / gridCells;
  float massPerCloth = std::max(g_config.sbClothMass, g_config.sbMinMass) / gridCells;
  float invMassCloth = 1.0f / massPerCloth;

  // 预计算每条曲线的粒子数 (hybrid: bit0=布料, bit(ci+1)=曲线ci)
  std::vector<int> curveParticleCountH(curves.size(), 0);
  for (int idx : activeIndices) {
    const auto &mask = particles[idx].curveMask;
    for (int ci = 0; ci < (int)curves.size(); ci++)
      if (mask.test(ci + 1))
        curveParticleCountH[ci]++;
  }

  auto nestingMassRatioH = [&](int idx) -> float {
    struct Entry {
      float fade;
      int count;
    };
    std::vector<Entry> entries;
    entries.reserve(curves.size());
    for (int ci = 0; ci < (int)curves.size(); ci++) {
      float dB = attr.dist(ci, idx);
      if (dB < 0.0f)
        continue;
      const auto &c = curves[ci];
      float refR = std::max(c.radiusX, c.radiusY);
      float cellSizeImg = 1.0f / ((pdiv - 1) * std::max(rangeX, rangeY));
      float fadeRange = std::max(refR * 0.3f, cellSizeImg * 12.0f);
      float raw = std::min(dB / fadeRange, 1.0f);
      entries.push_back({raw * raw * (3.0f - 2.0f * raw), curveParticleCountH[ci]});
    }
    int n = (int)entries.size();
    if (n <= 1)
      return 1.0f;
    std::sort(entries.begin(), entries.end(),
              [](const Entry &a, const Entry &b) { return a.count > b.count; });
    float ratio = 1.0f;
    float mult = g_config.sbNestingMassMult;
    for (int k = 1; k < n; k++) {
      float N_outer = (float)entries[k - 1].count;
      float N_inner = (float)entries[k].count;
      if (N_inner < 1.0f)
        continue;
      float targetRatio = mult * N_outer / N_inner;
      float layerRatio = 1.0f + entries[k].fade * (targetRatio - 1.0f);
      ratio = std::max(ratio, layerRatio);
    }
    return ratio;
  };

  for (int idx : activeIndices) {
    if (particles[idx].invMass > 0) {
      if (particles[idx].curveIdx >= 0) {
        // 线框独立物理参数: 覆盖嵌套质量叠加规则
        int ci = particles[idx].curveIdx;
        if (ci < (int)curves.size() && curves[ci].physics.active) {
          float cMassMult = curves[ci].physics.massMult;
          float cEffMult = fabsf(cMassMult);
          float cMass =
              std::max(massPerCurve * nestingMassRatioH(idx) * cEffMult, g_config.sbMinMass / gridCells);
          particles[idx].invMass = 1.0f / cMass;
        } else {
          float curveMass = massPerCurve * nestingMassRatioH(idx);
          particles[idx].invMass = 1.0f / curveMass;
        }
      } else
        particles[idx].invMass = invMassCloth;
    }
  }

  // PBD kCorr 预计算表
  // 曲线内约束使用低刚度(允许弯曲→穹顶形), 全图布料使用高刚度(刚性网格)
  int sbIters = std::max(1, g_config.sbIterations);
  float clothStiffEff = g_config.sbClothStiffness; // 高: 全图布料=钢丝网
  float curveStiffEff = g_config.sbStiffness; // 曲线PBD刚度=用户配置值
  std::vector<float> kCorrTable(curves.size() + 1);
  kCorrTable[0] = 1.0f - powf(1.0f - clothStiffEff, 1.0f / sbIters); // 全图布料
  for (size_t ci = 0; ci < curves.size(); ci++)
    kCorrTable[ci + 1] = curves[ci].physics.active
                             ? 1.0f - powf(1.0f - curves[ci].physics.stiffness,
                                           1.0f / sbIters)
                             : 1.0f - powf(1.0f - curveStiffEff, 1.0f / sbIters);

  // PBD约束: 全网格相邻
  constraints.clear();
  for (int pj = 0; pj < pdiv; pj++) {
    for (int pi = 0; pi < pdiv; pi++) {
      int idx = pj * pdiv + pi;
      auto addCon = [&](int pi2, int pj2, bool isDiag) {
        if (pi2 < 0 || pi2 >= pdiv || pj2 < 0 || pj2 >= pdiv)
          return;
        int idx2 = pj2 * pdiv + pi2;
        float dx = particles[idx2].restX - particles[idx].restX;
        float dy = particles[idx2].restY - particles[idx].restY;
        float dist = sqrtf(dx * dx + dy * dy);
        if (dist > 1e-8f) {
          float conKCorr = kCorrTable[0];
          int ci = particles[idx].curveIdx;
          if (ci >= 0 && ci == particles[idx2].curveIdx &&
              ci < (int)curves.size() && curves[ci].physics.active)
            conKCorr = kCorrTable[ci + 1];
          // 对角约束(bending)弱于对齐约束(stretch):
          // stretch保持距离, bending允许弯曲 → 穹顶形变形
          // 两者都rigid → 平底锅(刚性网格)
          if (isDiag) conKCorr *= 0.15f;
          constraints.push_back({idx, idx2, dist, conKCorr});
        }
      };
      addCon(pi + 1, pj, false);   // horizontal stretch
      addCon(pi, pj + 1, false);   // vertical stretch
      addCon(pi + 1, pj + 1, true);  // diagonal bending
      addCon(pi - 1, pj + 1, true);  // diagonal bending
    }
  }

  active = !constraints.empty();
  pinBindRegions(&freeCount);
  computeDomeZ();
  computeRenderVertices();
  dbgPrint("[混合] rebuildHybrid: physDiv=%d, 质点=%zu(自由=%d), 约束=%zu, "
           "曲线=%zu 绑定=%zu\n",
           pdiv, activeIndices.size(), freeCount, constraints.size(),
           curves.size(), bindCurves.size());
}

// ============================================================================
// rebuildFullMesh — 无曲线时: 整张图片作为全图布料布料
//
// 物理网格 sbClothMeshDivisions × sbClothMeshDivisions
// 渲染网格 meshDiv × meshDiv (通过双线性插值从物理网格生成)
//
// 全部质点自由 — 无边固定, 整体像一块全图布料
// boundaryFade: 所有质点=1.0 (全部自由变形)
// ============================================================================
void SoftBodyDeformer::rebuildFullMesh() {
  int pdiv = physDiv;
  if (pdiv < 4) {
    active = false;
    return;
  }

  float scale = g_config.sbScale;
  int freeCount = 0;
  // 每粒子质量 = sbClothMass / physDiv² (与rebuildHybrid一致)
  float perParticleMass = std::max(g_config.sbClothMass, g_config.sbMinMass) / (float)(pdiv * pdiv);
  float invMassCloth = 1.0f / perParticleMass;

  // 整体随机方向: 所有质点共用同一个冲量方向（每次rebuild随机一次）
  // 种子按时间初始化: 每次启动FCC效果不同
  static unsigned int s_rngState = sbTimeSeed() * 5 + 13;
  s_rngState ^= s_rngState << 13;
  s_rngState ^= s_rngState >> 17;
  s_rngState ^= s_rngState << 5;
  float clothImpulseAngle = (s_rngState / 4294967296.0f) * 6.2831853f;

  for (int pj = 0; pj < pdiv; pj++) {
    for (int pi = 0; pi < pdiv; pi++) {
      int idx = pj * pdiv + pi;
      float u = (float)pi / (pdiv - 1);
      float v = (float)pj / (pdiv - 1);
      float ndcX = u * 2.0f - 1.0f;
      float ndcY = v * 2.0f - 1.0f;
      float mx = ndcX * scale;
      float my = ndcY * scale;

      auto &p = particles[idx];
      p.ndcX = ndcX;
      p.ndcY = ndcY;
      p.restX = mx;
      p.restY = my;
      p.px = mx;
      p.py = my;
      p.prevX = mx;
      p.prevY = my;
      p.curveIdx = -1; // 无曲线
      p.curveMask = 1; // 单一布料

      // 4个锚点固定: 图片矩形以中心缩小15%后的4个顶点
      // 防止整体漂移，同时允许更自然的全图布料变形
      float shrinkRatio = 0.60f; // 锚点向内移动20% (中心60%区域的四角)
      float bx0 = (0.5f - 0.5f * shrinkRatio) * pdiv;
      float bx1 = (0.5f + 0.5f * shrinkRatio) * pdiv;
      float by0 = (0.5f - 0.5f * shrinkRatio) * pdiv;
      float by1 = (0.5f + 0.5f * shrinkRatio) * pdiv;
      // 取最近的网格点作为锚点
      int ax0 = (int)std::round(bx0), ax1 = (int)std::round(bx1);
      int ay0 = (int)std::round(by0), ay1 = (int)std::round(by1);
      bool isAnchor = ((pi == ax0 || pi == ax1) && (pj == ay0 || pj == ay1));
      if (isAnchor) {
        p.invMass = 0;      // 固定锚点
        p.boundaryFade = 0; // 固定点不变形
        // 记录4个锚点索引
        int anchorSlot = (pi == ax0 ? 0 : 1) + (pj == ay0 ? 0 : 2);
        if (anchorSlot >= 0 && anchorSlot < 4)
          clothAnchors[anchorSlot] = idx;
      } else {
        p.invMass = invMassCloth;
        freeCount++;
        // boundaryFade临时设为-1标记"待计算"，后面统一根据到锚点距离设置
        p.boundaryFade = -1.0f;

        // 初始冲量: XY平面随机方向, 水平分量提高(Y减半)
        // 只偏 prev → Verlet 首步即产生速度；切图同路径已验证无延迟
        if (g_config.sbClothInitialImpulse > 0.0f && applyImpulse) {
          float imp = g_config.sbClothInitialImpulse * g_config.forceFactor;
          p.prevX = p.restX - cosf(clothImpulseAngle) * imp;
          p.prevY = p.restY - sinf(clothImpulseAngle) * imp * 0.5f;
        }
      }

      activeIndices.push_back(idx);
    }
  }

  // ================================================================
  // 计算每个自由质点到最近锚点的归一化距离 → boundaryFade
  // 近锚点 boundaryFade≈0: 渲染位置≈rest（跟随锚点，不变形）
  // 远锚点 boundaryFade≈1: 渲染位置≈physics（自由变形，产生波浪感）
  // 这使力从锚点向外波浪式传播，而非整块铁板一起动
  // ================================================================
  {
    // 计算所有锚点的NDC坐标
    float anchorNdcX[4], anchorNdcY[4];
    int validAnchors = 0;
    for (int a = 0; a < 4; a++) {
      int ai = clothAnchors[a];
      if (ai >= 0 && ai < particleCount) {
        anchorNdcX[validAnchors] = particles[ai].ndcX;
        anchorNdcY[validAnchors] = particles[ai].ndcY;
        validAnchors++;
      }
    }
    // 找最大距离作为归一化分母
    float maxAnchorDist = 1e-6f;
    for (int idx : activeIndices) {
      auto &p = particles[idx];
      if (p.boundaryFade < 0) { // 自由质点
        float minD2 = 1e9f;
        for (int a = 0; a < validAnchors; a++) {
          float dx = p.ndcX - anchorNdcX[a];
          float dy = p.ndcY - anchorNdcY[a];
          float d2 = dx * dx + dy * dy;
          if (d2 < minD2)
            minD2 = d2;
        }
        float dist = sqrtf(minD2);
        p.curveIdx = -2; // 临时存储距离值（滥用curveIdx字段）
        if (dist > maxAnchorDist)
          maxAnchorDist = dist;
      }
    }
    // 归一化 + smoothstep平滑
    for (int idx : activeIndices) {
      auto &p = particles[idx];
      if (p.boundaryFade < 0) {
        float dist = (p.curveIdx == -2) ? sqrtf([&]() {
          float minD2 = 1e9f;
          for (int a = 0; a < validAnchors; a++) {
            float dx = p.ndcX - anchorNdcX[a];
            float dy = p.ndcY - anchorNdcY[a];
            float d2 = dx * dx + dy * dy;
            if (d2 < minD2)
              minD2 = d2;
          }
          return minD2;
        }())
                                        : 0;
        p.curveIdx = -1; // 恢复
        float normDist = std::min(dist / maxAnchorDist, 1.0f);
        // smoothstep使过渡更自然
        float fade = normDist * normDist * (3.0f - 2.0f * normDist);
        p.boundaryFade = std::max(0.05f, fade); // 最小0.05保证一定变形
      }
    }
  }

  // 设置每质点质量: 基于固定物理网格密度
  float gridCells = (float)(physDiv * physDiv);
  float massPer = std::max(g_config.sbClothMass, g_config.sbMinMass) / gridCells;
  float invMassPerParticle = 1.0f / massPer;
  for (int idx : activeIndices) {
    if (particles[idx].invMass > 0)
      particles[idx].invMass = invMassPerParticle;
  }

  // PBD距离约束: 物理网格相邻质点
  int sbItersFM = std::max(1, g_config.sbIterations);
  float kCorrFM =
      1.0f - powf(1.0f - g_config.sbClothStiffness, 1.0f / sbItersFM);
  constraints.clear();
  for (int pj = 0; pj < pdiv; pj++) {
    for (int pi = 0; pi < pdiv; pi++) {
      int idx = pj * pdiv + pi;
      auto addCon = [&](int pi2, int pj2) {
        if (pi2 < 0 || pi2 >= pdiv || pj2 < 0 || pj2 >= pdiv)
          return;
        int idx2 = pj2 * pdiv + pi2;
        float dx = particles[idx2].restX - particles[idx].restX;
        float dy = particles[idx2].restY - particles[idx].restY;
        float dist = sqrtf(dx * dx + dy * dy);
        if (dist > 1e-8f)
          constraints.push_back({idx, idx2, dist, kCorrFM});
      };
      addCon(pi + 1, pj);     // 右
      addCon(pi, pj + 1);     // 下
      addCon(pi + 1, pj + 1); // 右下对角
      addCon(pi - 1, pj + 1); // 左下对角
    }
  }

  active = !constraints.empty();
  pinBindRegions(&freeCount);
  computeRenderVertices();
  dbgPrint("[全图布料] rebuildFullMesh: physDiv=%d, 质点=%zu(自由=%d), "
           "约束=%zu, scale=%.3f, renderDiv=%d 绑定=%zu\n",
           pdiv, activeIndices.size(), freeCount, constraints.size(), scale,
           meshDiv, bindCurves.size());
}

// ============================================================================
// setCurves / setBindCurves / pinBindRegions
// ============================================================================
static SoftBodyCurve makeSoftBodyCurveFromBezier(const BezierCurve &c) {
  SoftBodyCurve sc;
  sc.physics = c.physics;
  sc.densePath = sampleClosedCurve(c.anchors, 16);
  sc.bbMin = ImVec2(1e9f, 1e9f);
  sc.bbMax = ImVec2(-1e9f, -1e9f);
  sc.centroid = ImVec2(0, 0);
  for (const auto &a : sc.densePath) {
    sc.bbMin.x = std::min(sc.bbMin.x, a.x);
    sc.bbMax.x = std::max(sc.bbMax.x, a.x);
    sc.bbMin.y = std::min(sc.bbMin.y, a.y);
    sc.bbMax.y = std::max(sc.bbMax.y, a.y);
  }
  for (const auto &a : c.anchors) {
    sc.centroid.x += a.x;
    sc.centroid.y += a.y;
  }
  int n = (int)c.anchors.size();
  sc.centroid.x /= n;
  sc.centroid.y /= n;
  sc.radiusX = (sc.bbMax.x - sc.bbMin.x) * 0.5f;
  sc.radiusY = (sc.bbMax.y - sc.bbMin.y) * 0.5f;
  sc.centerNDC =
      ImVec2(sc.centroid.x * 2.0f - 1.0f, sc.centroid.y * 2.0f - 1.0f);
  return sc;
}

void SoftBodyDeformer::setCurves(const std::vector<BezierCurve> &inCurves) {
  curves.clear();
  for (const auto &c : inCurves) {
    // 非布料属性线框不参与柔体计算
    if (!curveParticipatesInSoftbody(c) || c.anchors.size() < 3)
      continue;
    curves.push_back(makeSoftBodyCurveFromBezier(c));
  }
}

void SoftBodyDeformer::setBindCurves(const std::vector<BezierCurve> &inCurves) {
  bindCurves.clear();
  for (const auto &c : inCurves) {
    if (!curveBindsSoftbodyParticles(c) || c.anchors.size() < 3)
      continue;
    bindCurves.push_back(makeSoftBodyCurveFromBezier(c));
  }
}

void SoftBodyDeformer::pinBindRegions(int *freeCount) {
  if (bindCurves.empty() || physDiv < 2 || particles.empty())
    return;
  CurveAttrGrids attr;
  buildCurveAttrGrids(attr, bindCurves, physDiv, imgMinX, imgMaxX, imgMinY,
                      imgMaxY, /*bitShift=*/0);
  for (int idx = 0; idx < particleCount; idx++) {
    if (attr.bestCurve[idx] < 0)
      continue;
    auto &p = particles[idx];
    if (freeCount && p.invMass > 0)
      (*freeCount)--;
    p.invMass = 0;
    p.boundaryFade = 0;
    p.px = p.restX;
    p.py = p.restY;
    p.prevX = p.restX;
    p.prevY = p.restY;
  }
}

// ============================================================================
// update — Verlet积分 + PBD距离约束
//
// 物理模型:
//   边缘质点(invMass=0): 固定在rest位置（MVP统一处理图片位移）
//   内部质点(invMass>0): Verlet惯性 + 位置弹簧 + 重力 + 拖拽惯性力 + PBD约束
//
//   重力: 始终向下施加 g=9.8m/s²
//     rest位置已预补偿: restY = origY + gravityOffset
//     稳态时弹簧力 = -k * gravityOffset 抵消重力 → pos = rest(原图)
//     拖拽时惯性打破平衡 → 内部下垂变形(果冻)
//   拖拽惯性力: F = -imageVel * dragInfluence
//     拖拽时内部质点滞后于边缘 → 变形
//     停止时弹簧拉回rest → 振荡衰减
// ============================================================================
void SoftBodyDeformer::update(float frameDt, float imageVelX, float imageVelY,
                              float mouseU, float mouseV) {
  if (!active || meshDiv < 2) {
    initFlatMesh();
    return;
  }

  // 固定时间步长(物理稳定性), 限制子步数避免卡顿
  const float targetDt = 1.0f / 60.0f; // 60Hz物理
  int SUBSTEPS = std::max(1, (int)std::ceil(frameDt / targetDt));
  if (SUBSTEPS > 4)
    SUBSTEPS = 4; // 最多4子步
  const float actualDt = frameDt / SUBSTEPS;
  const float dt2 = actualDt * actualDt;

  // sb_damping是真正的阻尼系数(0=无阻尼/永振荡, 1=临界阻尼/瞬间停止)
  // 转换为Verlet速度保留因子: retention = 1 - damping
  // mass影响有效阻尼: mass越大 → 阻尼越低 → 振荡越多恢复越慢
  // 这样mass参数有实际效果且不会导致数值不稳定
  // 全图布料模式: 使用独立全图布料参数
  float clothMass, clothDamping, clothSpringK, clothStiffness, clothDragInf;
  if (fullMeshMode) {
    clothMass = g_config.sbClothMass;
    clothDamping = g_config.sbClothDamping * g_config.forceFactor;
    clothSpringK = g_config.sbClothSpringK;
    clothStiffness = g_config.sbClothStiffness;
    clothDragInf = g_config.sbClothDragInfluence;
  } else {
    clothMass = g_config.sbMass;
    clothDamping = g_config.sbDamping * g_config.forceFactor;
    clothSpringK = g_config.sbSpringK;
    clothStiffness = g_config.sbStiffness;
    clothDragInf = g_config.sbDragInfluence;
  }

  // 每质点质量基于固定物理网格密度, 与曲线面积无关
  // 负质量: 用绝对值计算物理质量(保证invMass>0), 用符号控制重力方向
  float perParticleMass = std::max(fabsf(clothMass), g_config.sbMinMass) / (float)(physDiv * physDiv);

  // 弹簧刚度按网格分辨率缩放: 使omega=sqrt(k/m)与physDiv无关
  // 参考分辨率=16 (即16x16网格), 实际physDiv越大每个粒子质量越小,
  // 弹簧k需要按 (ref/div)² 缩放才能保持相同的振荡频率
  const float REF_DIV = 16.0f;
  float springKScaled = clothSpringK;
  if (physDiv > 0) {
    float scaleRatio = REF_DIV / (float)physDiv;
    springKScaled = clothSpringK * scaleRatio * scaleRatio;
  }
  // 保留旧的clothSpringKScaled名给全图布料用
  float clothSpringKScaled = springKScaled;

  // 物理: omega = sqrt(k_eff/mass), damping = exp(-zeta*omega*dt)
  float kEffCPU = clothSpringKScaled * clothStiffness;
  float omegaCPU = sqrtf(kEffCPU / perParticleMass);
  float zetaCPU = std::clamp(clothDamping, 0.0f, 1.0f);
  float damping = expf(-zetaCPU * omegaCPU * actualDt);
  // 重力: 曲线模式有效, 全图布料/混合模式=0
  // 负质量→浮力: 重力反转(向上)
  float massSign = (clothMass >= 0.0f) ? 1.0f : -1.0f;
  float g = (fullMeshMode && !hybridMode) ? 0.0f
                                         : g_config.sbGravity * g_config.gravityFactor * massSign;
  int iterations = g_config.sbIterations;
  float stiffness = clothStiffness;
  float scale = g_config.sbScale;
  float dragInf = clothDragInf;
  float domeHeight =
      (fullMeshMode || hybridMode) ? 0.0f : g_config.sbDomeHeight;

  // 混合模式: 全图布料参数(曲线外)和布料参数(曲线内)各自独立
  // 全图布料弹簧刚度已按网格分辨率缩放(见上面clothSpringKScaled)
  float clothSpringK_h = clothSpringKScaled;
  float clothStiffness_h = g_config.sbClothStiffness;
  float clothMass_h = g_config.sbClothMass;
  float clothDamping_h = g_config.sbClothDamping * g_config.forceFactor;
  float clothDragInf_h = g_config.sbClothDragInfluence;

  // Müller et al. 2008 刚度映射: 使stiffness与迭代次数无关
  // 直接用stiffness做每次迭代乘数时: N次迭代后总效果 = 1-(1-s)^N
  //   例如 s=0.5,N=6 → 总效果=98.4%, 几乎等于s=1.0, 参数失效
  // 正确做法: k_corr = 1-(1-s)^(1/N), 使总效果恰好=s
  float k_corr = 1.0f - powf(1.0f - stiffness, 1.0f / std::max(1, iterations));

  // 线框独立物理参数: 预计算每条曲线的damping/springK/massSign
  struct CurvePhysCache {
    float damping;
    float kEff;     // springK * stiffness
    float massSign;
    bool active;
  };
  std::vector<CurvePhysCache> curvePhys(curves.size());
  for (int ci = 0; ci < (int)curves.size(); ci++) {
    if (curves[ci].physics.active) {
      float cMass = fabsf(curves[ci].physics.massMult);
      float cPerMass = std::max(cMass * fabsf(g_config.sbMass), g_config.sbMinMass) / (float)(physDiv * physDiv);
      float cSpringK = curves[ci].physics.springK;
      // 线框独立参数也需网格分辨率缩放
      if (physDiv > 0) {
        float sr = REF_DIV / (float)physDiv;
        cSpringK *= sr * sr;
      }
      float cStiffness = curves[ci].physics.stiffness;
      float cKEff = cSpringK * cStiffness;
      float cOmega = sqrtf(cKEff / cPerMass);
      float cZeta = std::clamp(curves[ci].physics.damping * g_config.forceFactor, 0.0f, 1.0f);
      curvePhys[ci].damping = expf(-cZeta * cOmega * actualDt);
      curvePhys[ci].kEff = cKEff;
      curvePhys[ci].massSign = (curves[ci].physics.massMult >= 0.0f) ? 1.0f : -1.0f;
      curvePhys[ci].active = true;
    } else {
      curvePhys[ci].damping = damping;
      curvePhys[ci].kEff = springKScaled * stiffness;
      curvePhys[ci].massSign = massSign;
      curvePhys[ci].active = false;
    }
  }

  for (int step = 0; step < SUBSTEPS; step++) {
    // ================================================================
    // 步骤1: Verlet积分
    // ================================================================
    for (int idx : activeIndices) {
      if (particles[idx].invMass <= 0)
        continue;
      auto &p = particles[idx];

      // 线框独立物理参数: 查找当前粒子所属曲线的自定义参数
      float pDamping = damping;
      float pKEff = springKScaled * stiffness;
      float pMassSign = massSign;
      int ci = p.curveIdx;
      if (ci >= 0 && ci < (int)curves.size() &&
          curvePhys[ci].active) {
        pDamping = curvePhys[ci].damping;
        pKEff = curvePhys[ci].kEff;
        pMassSign = curvePhys[ci].massSign;
      }

      // Verlet速度: v = (pos - prevPos) * damping
      float vx = (p.px - p.prevX) * pDamping;
      float vy = (p.py - p.prevY) * pDamping;

      float invM = p.invMass;

      // ================================================================
      // 全图布料模式: 弱弹簧恢复 + 拖拽惯性力 + PBD约束
      // 图片位置由offsetX/offsetY驱动, 全图布料物理叠加惯性变形
      // 拖拽时: 速度力使质点滞后于图片位移 → 全图布料变形
      // 释放后: 弱弹簧拉回rest → 全图布料回弹
      // ================================================================
      // 混合模式: 曲线外粒子用全图布料物理,
      // 曲线内粒子用布料物理(下面的curve分支) 纯全图布料模式:
      // 全部用全图布料物理
      if ((fullMeshMode && !hybridMode) || (hybridMode && p.curveIdx < 0)) {
        // 全图布料模式: 弱弹簧恢复 + 拖拽惯性力
        float k = clothSpringK_h * clothStiffness_h;
        float dragEff = clothDragInf_h * p.boundaryFade;
        float ax = -k * (p.px - p.restX) * invM - imageVelX * dragEff;
        float ay = -k * (p.py - p.restY) * invM - imageVelY * dragEff;
        p.prevX = p.px;
        p.prevY = p.py;
        p.px += vx + ax * dt2;
        p.py += vy + ay * dt2;
        continue;
      }

      // ================================================================
      // 曲线模式: 位置弹簧 + 重力 + 拖拽惯性力（果冻效果）
      // 弹簧力统一k, 不用bf/dome调制
      // 重力直接施加, 不用gravityOffset预补偿
      // 线框独立物理参数: pKEff/pMassSign 已按曲线覆盖
      //
      // Z依赖边缘支撑: domeHeight(→domeZ)越小, 边缘xy支撑越强
      // 物理意义: 平坦布料边缘支撑好(不易下垂), 凸起布料边缘支撑差
      // 实现: 近边缘粒子(bf低)获得额外弹簧刚度, 增量与domeHeight反比
      // ================================================================

      float k_curve = pKEff;
      float g_curve = (fullMeshMode && !hybridMode)
                          ? 0.0f
                          : g_config.sbGravity * g_config.gravityFactor * pMassSign;

      // Z依赖边缘支撑: domeHeight越小, domeInv越大 → 边缘支撑越强
      // domeHeight=0 → domeInv=1.0 (全支撑); domeHeight=0.10 → domeInv≈0.5
      float domeInv = 1.0f / (1.0f + domeHeight * 10.0f);
      float edgeSupport = 1.0f + (1.0f - p.boundaryFade) * domeInv;
      k_curve *= edgeSupport;

      float dragEff = dragInf * p.boundaryFade;

      float ax = -k_curve * (p.px - p.restX) * invM - imageVelX * dragEff;
      float ay =
          -k_curve * (p.py - p.restY) * invM + g_curve - imageVelY * dragEff;

      p.prevX = p.px;
      p.prevY = p.py;
      p.px += vx + ax * dt2;
      p.py += vy + ay * dt2;
    }

    // ================================================================
    // 步骤2: PBD距离约束 (保持相邻质点间距)
    // 单向约束: 混合模式下z=0(全图布料)不被z≠0(布料)带动, 反向可以
    // ================================================================
    for (int iter = 0; iter < iterations; iter++) {
      for (const auto &c : constraints) {
        auto &pa = particles[c.p0];
        auto &pb = particles[c.p1];

        float dx = pb.px - pa.px;
        float dy = pb.py - pa.py;
        float dist = sqrtf(dx * dx + dy * dy);
        if (dist < 1e-10f)
          continue;

        float wa = pa.invMass;
        float wb = pb.invMass;

        // 混合模式单向: 全图布料不被布料通过PBD带动, 反向可以
        if (hybridMode) {
          bool aIsCloth = (pa.boundaryFade < 0);
          bool bIsCloth = (pb.boundaryFade < 0);
          if (aIsCloth && !bIsCloth)
            wa = 0;
          else if (bIsCloth && !aIsCloth)
            wb = 0;
        }

        float wSum = wa + wb;
        if (wSum < 1e-10f)
          continue;
        wa /= wSum;
        wb /= wSum;

        // 最大拉伸限制: 选择对应类型的maxStretch
        float maxStretch = g_config.sbMaxStretch;
        if (fullMeshMode && !hybridMode) {
          maxStretch = g_config.sbClothMaxStretch;
        } else if (hybridMode) {
          bool aIsCloth = (pa.boundaryFade < 0);
          bool bIsCloth = (pb.boundaryFade < 0);
          if (aIsCloth && bIsCloth)
            maxStretch = g_config.sbClothMaxStretch;
          else if (aIsCloth || bIsCloth)
            maxStretch =
                std::min(g_config.sbMaxStretch, g_config.sbClothMaxStretch);
        } else if (fullMeshMode) {
          maxStretch = g_config.sbClothMaxStretch;
        }

        // 拉伸超过上限时硬性钳制
        float maxLen = c.restLength * maxStretch;
        if (dist > maxLen) {
          float correction = (dist - maxLen) / dist;
          pa.px += dx * correction * wa;
          pa.py += dy * correction * wa;
          pb.px -= dx * correction * wb;
          pb.py -= dy * correction * wb;
          continue;
        }

        float correction = (dist - c.restLength) / dist * c.kCorr;

        pa.px += dx * correction * wa;
        pa.py += dy * correction * wa;
        pb.px -= dx * correction * wb;
        pb.py -= dy * correction * wb;
      }
    }
  }

  // ================================================================
  // 布料间碰撞 (参考 softbodies project solveCollisions)
  // ================================================================
  resolveCollisions();

  // NaN保护 + 位移-静止硬钳制
  float maxDisp = scale * 0.20f; // 最大位移=20%物理尺度
  for (int idx : activeIndices) {
    auto &p = particles[idx];
    if (!std::isfinite(p.px)) {
      p.px = p.restX;
      p.prevX = p.restX;
    }
    if (!std::isfinite(p.py)) {
      p.py = p.restY;
      p.prevY = p.restY;
    }
    // 位移-静止硬钳制: 防止累积漂移导致乱模
    float dx = p.px - p.restX;
    float dy = p.py - p.restY;
    float dLen2 = dx * dx + dy * dy;
    if (dLen2 > maxDisp * maxDisp) {
      float dLen = sqrtf(dLen2);
      float ratio = maxDisp / dLen;
      p.px = p.restX + dx * ratio;
      p.py = p.restY + dy * ratio;
    }
  }

  computeRenderVertices();

  static int s_dbgCount = 0;
  if (s_dbgCount++ % 300 == 0) {
    float maxD = maxDisplacement();
    dbgPrint(
        "[布料DBG] maxDisp=%.5f米(%.3fNDC) vel=(%.2f,%.2f) 质点=%zu dt=%.4fs\n",
        maxD, maxD / scale, imageVelX, imageVelY, activeIndices.size(),
        frameDt);
  }
}

// ============================================================================
// poke — 点击施加冲量 (在物理空间位移prev位置 → Verlet速度)
// ============================================================================
void SoftBodyDeformer::poke(float normU, float normV, float strength) {
  if (!active || strength <= 0)
    return;
  float force = g_config.sbPokeStrength * g_config.forceFactor * strength;

  // 混合模式: 判断点击位置
  bool clickInCurve = false;
  if (hybridMode) {
    for (int idx : activeIndices) {
      float du = particles[idx].ndcX * 0.5f + 0.5f - normU;
      float dv = particles[idx].ndcY * 0.5f + 0.5f - normV;
      if (du * du + dv * dv < 0.001f && particles[idx].curveIdx >= 0) {
        clickInCurve = true;
        break;
      }
    }
  }

  for (int idx : activeIndices) {
    if (particles[idx].invMass <= 0)
      continue;
    auto &p = particles[idx];
    // 混合模式: 只影响对应区域 (全图布料交互允许影响曲线边缘 bf<=0.6)
    if (hybridMode) {
      if (clickInCurve && p.curveIdx < 0)
        continue;
      if (!clickInCurve && p.curveIdx >= 0 && p.boundaryFade > 0.6f)
        continue;
    }
    float du = p.ndcX * 0.5f + 0.5f - normU;
    float dv = p.ndcY * 0.5f + 0.5f - normV;
    float dist = sqrtf(du * du + dv * dv);
    float radius = 0.15f;
    float falloff = expf(-(dist * dist) / (radius * radius * 0.5f));
    // impulse单位=米, 用单位方向
    if (dist > 1e-10f) {
      p.prevX += (du / dist) * force * falloff;
      p.prevY += (dv / dist) * force * falloff;
    }
  }
}

// ============================================================================
// pokeDepth — 由画面外向画面里的深度冲量 (径向向外推开质点)
// 模拟从屏幕背后戳入 → 质点从点击点向四周散开 → 局部凸起
// ============================================================================
void SoftBodyDeformer::pokeDepth(float normU, float normV, float impulse) {
  if (!active || impulse <= 0)
    return;

  // 混合模式: 判断点击位置在曲线内还是曲线外
  // 曲线内→只影响布料粒子(curveIdx>=0), 曲线外→只影响全图布料粒子(curveIdx<0)
  bool clickInCurve = false;
  if (hybridMode) {
    for (int idx : activeIndices) {
      float du = particles[idx].ndcX * 0.5f + 0.5f - normU;
      float dv = particles[idx].ndcY * 0.5f + 0.5f - normV;
      if (du * du + dv * dv < 0.001f && particles[idx].curveIdx >= 0) {
        clickInCurve = true;
        break;
      }
    }
  }

  for (int idx : activeIndices) {
    if (particles[idx].invMass <= 0)
      continue;
    auto &p = particles[idx];

    // 混合模式: 只影响对应区域的粒子
    if (hybridMode) {
      if (clickInCurve && p.curveIdx < 0)
        continue; // 点在曲线内, 跳过全图布料粒子
      if (!clickInCurve && p.curveIdx >= 0)
        continue; // 点在曲线外, 跳过布料粒子
    }

    float du = p.ndcX * 0.5f + 0.5f - normU;
    float dv = p.ndcY * 0.5f + 0.5f - normV;
    float dist = sqrtf(du * du + dv * dv);
    // 混合模式下根据点击区域选择参数 (曲线内→布料, 曲线外→全图布料)
    float radius;
    if (hybridMode) {
      radius = clickInCurve ? g_config.sbRmbImpulseRadius
                            : g_config.sbClothRmbImpulseRadius;
    } else {
      radius = fullMeshMode ? g_config.sbClothRmbImpulseRadius
                            : g_config.sbRmbImpulseRadius;
    }
    // 圆形修正: 按图像长宽比缩放du, 使冲击区域在屏幕上为圆形
    float imgAspect = 1.0f;
    if (g_viewer.baseH > 0)
      imgAspect = g_viewer.baseW / g_viewer.baseH;
    float duScaled = du * imgAspect;
    float distCircular = sqrtf(duScaled * duScaled + dv * dv);
    // radius单位=米, 平顶衰减 (1-(d/r)^2)
    float sbScale = g_config.sbScale;
    float distPhys = distCircular * 2.0f * sbScale;
    float radiusM = radius;
    float dOverR = std::clamp(distPhys / std::max(radiusM, 1e-8f), 0.0f, 1.0f);
    float falloff = 1.0f - dOverR * dOverR;
    // 冲量=位移, 直接修改prev产生Verlet速度
    float disp = impulse * falloff;
    if (dist > 1e-10f) {
      p.prevX = p.px + (du / dist) * disp;
      p.prevY = p.py + (dv / dist) * disp;
    }
  }
}

// ============================================================================
// grabNearest — 抓取离点击位置最近的自由质点
// 返回质点索引, -1=未找到
// ============================================================================
int SoftBodyDeformer::grabNearest(float normU, float normV, float maxRadius) {
  if (!active)
    return -1;
  // 混合模式: 判断点击位置在曲线内还是曲线外
  bool clickInCurve = false;
  if (hybridMode) {
    for (int idx : activeIndices) {
      float du = particles[idx].ndcX * 0.5f + 0.5f - normU;
      float dv = particles[idx].ndcY * 0.5f + 0.5f - normV;
      if (du * du + dv * dv < 0.001f && particles[idx].curveIdx >= 0) {
        clickInCurve = true;
        break;
      }
    }
  }

  float bestDist2 = maxRadius * maxRadius;
  int bestIdx = -1;
  for (int idx : activeIndices) {
    if (particles[idx].invMass <= 0)
      continue;
    // 混合模式: 只抓取对应区域的粒子
    if (hybridMode) {
      if (clickInCurve && particles[idx].curveIdx < 0)
        continue;
      if (!clickInCurve && particles[idx].curveIdx >= 0)
        continue;
    }
    float du = particles[idx].ndcX * 0.5f + 0.5f - normU;
    float dv = particles[idx].ndcY * 0.5f + 0.5f - normV;
    float d2 = du * du + dv * dv;
    if (d2 < bestDist2) {
      bestDist2 = d2;
      bestIdx = idx;
    }
  }
  draggedIdx = bestIdx;
  dragCenterU = normU;
  dragCenterV = normV;
  return bestIdx;
}

// ============================================================================
// dragGrabbed — 拖拽：PBD pin方式, 仅pin抓取点附近粒子, 由PBD传播
// 与GPU drag一致: pin半径=2-3网格单元, 不再对整个dragRadius施加刚性位移
// ============================================================================
void SoftBodyDeformer::dragGrabbed(float normU, float normV) {
  if (draggedIdx < 0 || draggedIdx >= (int)particles.size()) {
    draggedIdx = -1;
    return;
  }

  float scale = g_config.sbScale;
  float targetX = (normU * 2.0f - 1.0f) * scale;
  float targetY = (normV * 2.0f - 1.0f) * scale;

  auto &center = particles[draggedIdx];
  if (center.invMass <= 0) {
    draggedIdx = -1;
    return;
  }

  // 拖拽参数
  bool dragInCurve = hybridMode && center.curveIdx >= 0;
  float dragBreak;
  if (dragInCurve) {
    dragBreak = g_config.sbRmbDragBreak;
  } else if (fullMeshMode || (hybridMode && center.curveIdx < 0)) {
    dragBreak = g_config.sbClothRmbDragBreak;
  } else {
    dragBreak = g_config.sbRmbDragBreak;
  }

  // 截断检查
  float grabX = (dragCenterU * 2.0f - 1.0f) * scale;
  float grabY = (dragCenterV * 2.0f - 1.0f) * scale;
  float dragDX = targetX - grabX;
  float dragDY = targetY - grabY;
  float dispNDC = sqrtf(dragDX * dragDX + dragDY * dragDY) / scale;
  if (dispNDC > dragBreak) {
    draggedIdx = -1;
    return;
  }

  // 拖拽参数: 全半径smoothstep位移 + 中心pin + 速度传播
  // (与GPU Verlet shader一致)
  // 使用物理网格间距(physDiv)而非渲染网格(meshDiv)
  float gridSpacing = scale * 2.0f / std::max(1, physDiv);
  float pinRadius = gridSpacing * 3.0f;
  float pinRadius2 = pinRadius * pinRadius;

  // 全拖拽半径(物理空间): 从配置的归一化半径转换
  float dragRadiusNDC = 0;
  float dragStrength;
  if (dragInCurve) {
    dragRadiusNDC = g_config.sbRmbDragRadius;
    dragStrength = g_config.sbRmbDragStrength;
  } else if (fullMeshMode) {
    dragRadiusNDC = g_config.sbClothRmbDragRadius;
    dragStrength = g_config.sbClothRmbDragStrength;
  } else {
    dragRadiusNDC = g_config.sbRmbDragRadius;
    dragStrength = g_config.sbRmbDragStrength;
  }
  float dragRadiusPhys = dragRadiusNDC * 2.0f * scale; // 归一化→物理空间
  float dragRadiusPhys2 = dragRadiusPhys * dragRadiusPhys;

  for (int idx : activeIndices) {
    if (particles[idx].invMass <= 0)
      continue;
    auto &p = particles[idx];

    // 混合模式: 只拖动同区域的粒子
    if (hybridMode) {
      if (dragInCurve && p.curveIdx < 0)
        continue;
      // 全图布料拖动: 允许影响曲线边缘粒子(bf<=0.6), 跳过曲线内部(bf>0.6)
      if (!dragInCurve && p.curveIdx >= 0 && p.boundaryFade > 0.6f)
        continue;
    }

    // 粒子到抓取中心的物理空间距离(用rest位置, 稳定不变)
    float dx = p.restX - grabX;
    float dy = p.restY - grabY;
    float dist2 = dx * dx + dy * dy;
    if (dist2 > dragRadiusPhys2)
      continue; // drag半径外不拖动

    // smoothstep权重: 中心=1, 边缘=0
    float distVal = sqrtf(dist2);
    float t = 1.0f - distVal / dragRadiusPhys;
    float w = t * t * (3.0f - 2.0f * t);

    // 目标 = rest + 拖拽位移 * 权重
    float goalX = p.restX + dragDX * w;
    float goalY = p.restY + dragDY * w;

    // 限制每帧移动量
    float maxStep = scale * 0.05f;
    float toGoalX = goalX - p.px;
    float toGoalY = goalY - p.py;
    float toGoalLen = sqrtf(toGoalX * toGoalX + toGoalY * toGoalY);
    if (toGoalLen > maxStep) {
      toGoalX *= maxStep / toGoalLen;
      toGoalY *= maxStep / toGoalLen;
    }

    // 安全钳制: 乘以dragStrength后位移可能极大(如28.8→0.388m/帧)
    // 限制为2个物理网格单元/帧, 防止PBD约束系统被极端拉伸击溃
    float dispX = toGoalX * dragStrength;
    float dispY = toGoalY * dragStrength;
    float physGridSpacing = scale * 2.0f / std::max(1, physDiv);
    float maxDisp = physGridSpacing * 2.0f;
    float dispLen = sqrtf(dispX * dispX + dispY * dispY);
    if (dispLen > maxDisp) {
      dispX *= maxDisp / dispLen;
      dispY *= maxDisp / dispLen;
    }

    // 移动粒子
    p.px += dispX;
    p.py += dispY;

    // 中心pin(3格): 零速度, 精确跟随鼠标
    float dxCur = p.restX - grabX;
    float dyCur = p.restY - grabY;
    if (dxCur * dxCur + dyCur * dyCur < pinRadius2) {
      p.prevX = p.px; // pinned: zero velocity
      p.prevY = p.py;
    }
    // else: 保留prev(由update()设置), 速度传播→弹簧网络波动
  }
}

// ============================================================================
// releaseGrabbed — 释放被拖拽的质点
// ============================================================================
void SoftBodyDeformer::releaseGrabbed() { draggedIdx = -1; }

// ============================================================================
// reset
// ============================================================================
void SoftBodyDeformer::reset() {
  for (int idx : activeIndices) {
    auto &p = particles[idx];
    p.px = p.restX;
    p.py = p.restY;
    p.prevX = p.restX;
    p.prevY = p.restY;
  }
  computeRenderVertices();
}

// ============================================================================
// clear
// ============================================================================
void SoftBodyDeformer::clear() {
  curves.clear();
  bindCurves.clear();
  constraints.clear();
  activeIndices.clear();
  active = false;
  fullMeshMode = false;
  hybridMode = false;
  if (meshDiv > 0) {
    for (auto &p : particles) {
      p.invMass = 0;
      p.curveIdx = -1;
    }
    initFlatMesh();
  }
}

// ============================================================================
// resolveCollisions — 布料间碰撞 (参考 softbodies solveCollisions)
//
// 算法:
//   1. 构建均匀空间哈希网格 (物理坐标空间)
//   2. 对每个活跃顶点, 检查3x3邻域中不共享曲线的其他顶点
//   3. 球-球碰撞: 若距离 < 2*collRadius, 按PBD方式推开
//   4. 迭代求解提高稳定性
// ============================================================================
void SoftBodyDeformer::resolveCollisions() {
  if (curves.size() < 2 || activeIndices.empty())
    return;
  if (g_config.sbCollisionIterations <= 0)
    return;

  const int CGRID = 48;
  const float scale = g_config.sbScale;
  const float invScale = 1.0f / scale;
  const float cCellNDC = 2.0f / CGRID;
  const float meshCellPhys = (2.0f / (meshDiv - 1)) * scale;
  const float collRadius = meshCellPhys * 1.5f;
  const float minDist = collRadius * 2.0f;
  const float minDist2 = minDist * minDist;

  // 复用静态缓冲区避免每帧分配
  static std::vector<int> cellHead;
  static std::vector<int> cellNext;
  cellHead.assign(CGRID * CGRID, -1);
  cellNext.assign(activeIndices.size(), -1);

  for (int iter = 0; iter < g_config.sbCollisionIterations; iter++) {
    // 构建空间哈希
    std::fill(cellHead.begin(), cellHead.end(), -1);
    for (int i = 0; i < (int)activeIndices.size(); i++) {
      const auto &p = particles[activeIndices[i]];
      int cx = (int)((p.px * invScale + 1.0f) / cCellNDC);
      int cy = (int)((p.py * invScale + 1.0f) / cCellNDC);
      cx = std::clamp(cx, 0, CGRID - 1);
      cy = std::clamp(cy, 0, CGRID - 1);
      int h = cy * CGRID + cx;
      cellNext[i] = cellHead[h];
      cellHead[h] = i;
    }

    // 碰撞检测与响应
    for (int i = 0; i < (int)activeIndices.size(); i++) {
      int idx = activeIndices[i];
      const auto &pa = particles[idx];
      if (pa.invMass <= 0 && iter == 0) {
      } // 固定点也参与(推对方)

      int cx = (int)((pa.px * invScale + 1.0f) / cCellNDC);
      int cy = (int)((pa.py * invScale + 1.0f) / cCellNDC);
      cx = std::clamp(cx, 0, CGRID - 1);
      cy = std::clamp(cy, 0, CGRID - 1);

      for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
          int nx = cx + dx, ny = cy + dy;
          if (nx < 0 || nx >= CGRID || ny < 0 || ny >= CGRID)
            continue;
          int h = ny * CGRID + nx;
          for (int j = cellHead[h]; j >= 0; j = cellNext[j]) {
            if (j <= i)
              continue; // 避免重复检测
            int idx2 = activeIndices[j];
            const auto &pb = particles[idx2];

            // 跳过共享曲线的对(同布料或重叠融合区)
            if (pa.curveMask.intersects(pb.curveMask))
              continue;

            float ddx = pb.px - pa.px;
            float ddy = pb.py - pa.py;
            float d2 = ddx * ddx + ddy * ddy;
            if (d2 >= minDist2 || d2 < 1e-12f)
              continue;

            float d = sqrtf(d2);
            float overlap = (minDist - d) * 0.5f;
            float dirX = ddx / d, dirY = ddy / d;

            float w0 = pa.invMass;
            float w1 = pb.invMass;
            float wSum = w0 + w1;
            if (wSum < 1e-10f)
              continue;

            float pushA = overlap * (w0 / wSum);
            float pushB = overlap * (w1 / wSum);

            particles[idx].px -= dirX * pushA;
            particles[idx].py -= dirY * pushA;
            particles[idx2].px += dirX * pushB;
            particles[idx2].py += dirY * pushB;
          }
        }
      }
    }
  }

  static int s_collDbg = 0;
  if (s_collDbg++ % 120 == 0) {
    dbgPrint(
        "[碰撞DBG] iters=%d, 顶点=%zu, cellSize=%.4fNDC, collRadius=%.5fm\n",
        g_config.sbCollisionIterations, activeIndices.size(), cCellNDC,
        collRadius);
  }
}

// ============================================================================
// maxDisplacement — 最大物理位移(米)
// ============================================================================
float SoftBodyDeformer::maxDisplacement() const {
  float maxD = 0;
  for (int idx : activeIndices) {
    const auto &p = particles[idx];
    float dx = p.px - p.restX;
    float dy = p.py - p.restY;
    if (!std::isfinite(dx) || !std::isfinite(dy))
      continue;
    float d = sqrtf(dx * dx + dy * dy);
    if (d > maxD)
      maxD = d;
  }
  return maxD;
}
