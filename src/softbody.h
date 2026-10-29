#pragma once
// ============================================================================
// softbody.h — CPU 质点-弹簧布料物理引擎
//
// 物理模型 (SI单位, 参照D:\work\softbodies的FEM方法):
//   - 每个网格顶点 = 质点, 有质量(kg), 位置(m), 速度(m/s)
//   - NDC坐标 ↔ 物理坐标(m): physMeters = ndc * sbScale
//   - Verlet积分: x(t+dt) = x + v*dt + 0.5*a*dt²
//   - 外力: F=mg (重力), 拖拽惯性力
//   - PBD距离约束: 保持相邻质点间距=restLength → 弹性恢复+力传导
//   - 边缘质点 invMass=∞ (固定), 内部自由
//   - 静止: 物理位置=rest → 渲染=原图, 无畸变
//
// 力传导路径:
//   重力/拖拽→内部质点位移→PBD保持间距→传播到邻居→边缘(固定)→反射→振荡
//
// 渲染: NDC = physMeters / sbScale, 直接写入顶点缓冲
// ============================================================================

#include "curve.h" // CurvePhysicsParams
#include "imgui.h"
#include <cmath>
#include <cstdint>
#include <mutex>
#include <vector>

// ---- 曲线区域信息 ----
struct SoftBodyCurve {
  std::vector<ImVec2> densePath;
  ImVec2 bbMin, bbMax;
  ImVec2 centroid;
  float radiusX = 0, radiusY = 0;
  ImVec2 centerNDC;
  CurvePhysicsParams physics; // 线框独立物理参数
};

// ---- 曲线归属动态位集 (不限条数; hybrid 时 bit0=全图布料) ----
struct CurveBitMask {
  std::vector<uint64_t> w;
  void clear() { w.clear(); }
  bool any() const {
    for (uint64_t x : w)
      if (x)
        return true;
    return false;
  }
  void set(int bit) {
    if (bit < 0)
      return;
    size_t i = (size_t)bit >> 6;
    if (i >= w.size())
      w.resize(i + 1, 0);
    w[i] |= (uint64_t)1 << (bit & 63);
  }
  bool test(int bit) const {
    if (bit < 0)
      return false;
    size_t i = (size_t)bit >> 6;
    return i < w.size() && ((w[i] >> (bit & 63)) & 1ull) != 0;
  }
  CurveBitMask &operator|=(const CurveBitMask &o) {
    if (o.w.size() > w.size())
      w.resize(o.w.size(), 0);
    for (size_t i = 0; i < o.w.size(); ++i)
      w[i] |= o.w[i];
    return *this;
  }
  bool intersects(const CurveBitMask &o) const {
    size_t n = w.size() < o.w.size() ? w.size() : o.w.size();
    for (size_t i = 0; i < n; ++i)
      if (w[i] & o.w[i])
        return true;
    return false;
  }
  CurveBitMask &operator=(uint64_t v) {
    if (v == 0)
      w.clear();
    else
      w.assign(1, v);
    return *this;
  }
};
inline bool operator==(const CurveBitMask &m, int z) {
  return z == 0 ? !m.any() : false;
}
inline bool operator!=(const CurveBitMask &m, int z) { return !(m == z); }

// ---- 质点状态 (物理坐标=米, SI单位) ----
struct SBParticle {
  // 静止位置(物理空间, 米)
  float restX, restY;
  // 当前位置(物理空间, 米)
  float px, py;
  // 上一帧位置(Verlet)
  float prevX, prevY;
  // 逆质量(1/mass, 0=无穷大=固定)
  float invMass;
  // 静止NDC坐标(用于渲染)
  float ndcX, ndcY;
  // 所属曲线(-1=外部)
  int curveIdx;
  // 人脸/静物绑定区索引(>=0); -1=非绑定。混合/全图布料下刚性跟随布料整体位移
  int bindRegionId = -1;
  // 到曲线边界的归一化距离(0=边缘, 1=中心)
  float boundaryFade;
  // 预计算的穹顶z高度(rebuild时计算, 每帧不变)
  float domeZ = 0;
  // 曲线归属位掩码 (不限条数)
  CurveBitMask curveMask;
  // rebuild时按线框烘焙的物理参数 (update不再查曲线表)
  float physSpringK = 0;  // kEff = springK*stiffness (已含网格缩放)
  float physDampRate = 0; // zeta*omega → damping=exp(-rate*dt)
  float physGravity = 0;  // 已含 gravityFactor * massSign
  float physActive = 0;   // >0.5 使用烘焙参数
};

// ---- PBD距离约束 (2D, 保持相邻质点间距) ----
struct SBConstraint {
  int p0, p1;
  float restLength; // 静止距离(米)
  float kCorr;      // 预计算的PBD刚度修正因子(rebuild时计算)
};

// ============================================================================
// 布料变形器
// ============================================================================
struct SoftBodyDeformer {
  int meshDiv = 0;       // 渲染网格细分数（可能=1024）
  int vertexCount = 0;   // 渲染顶点数 = meshDiv²（vertexBuffer大小）
  int physDiv = 0;       // 物理网格细分数（≤meshDiv，全图模式时子采样）
  int particleCount = 0; // 物理质点数 = physDiv²

  std::vector<SoftBodyCurve> curves;
  // 人脸/静物线框: 区域内布料类型+刚性投影(整体跟随全图布料, 内部不变形)
  std::vector<SoftBodyCurve> bindCurves;
  bool active = false;
  bool fullMeshMode = false; // 无曲线时: 整张图片mesh作为布料(全图布料效果)
  bool hybridMode =
      false; // 有曲线+全图布料开关开: 曲线区域布料 + 曲线外全图布料同时运行
  bool applyImpulse =
      false; // 仅切图/首次加载时为true, 线框编辑触发的rebuild为false
  bool firstImpulseStep =
      false; // rebuild完成后的首物理步: 用零dt推进, 防止大dt耗散冲击能量

  std::vector<SBParticle> particles; // [particleCount]
  std::vector<SBConstraint> constraints;
  std::vector<int> activeIndices;

  // PBD 约束图着色: 同色约束不共享粒子 → 可并行
  std::vector<int> constraintsByColor; // 按颜色重排的约束索引
  std::vector<int> conColorStarts;
  std::vector<int> conColorCounts;

  std::vector<float> vertexBuffer; // [ndcX,ndcY,0,u,v]*vertexCount

  // mesh UV ↔ 图片归一化坐标 转换参数
  // mesh UV [0,1] 覆盖 图片+阴影区域；图片实际占 mesh UV [imgMinX, imgMaxX]
  float imgMinX = 0.0f, imgMaxX = 1.0f;
  float imgMinY = 0.0f, imgMaxY = 1.0f;

  void rebuild(int meshDiv);
  void rebuildFullMesh();
  void rebuildHybrid(int div);
  /// rebuild后: 把线框独立物理参数烘焙到粒子 (不限条数)
  void bakeParticlePhysics();
  /// rebuild后: 约束图贪心着色 (同色可并行求解)
  void buildConstraintColors();
  void setCurves(const std::vector<struct BezierCurve> &inCurves);
  void setBindCurves(const std::vector<struct BezierCurve> &inCurves);
  /// 人脸/静物区域: 全图布料/混合下转为布料类型并标记绑定区; 纯柔体仍钉死
  void pinBindRegions(int *freeCount = nullptr);
  /// 绑定区刚性投影: 区内统一位移(跟随布料整体, 内部不变形)
  void projectBindRegionsRigid();
  void setImageBounds(float minX, float maxX, float minY, float maxY);
  void update(float dt, float imageVelX, float imageVelY, float mouseU = -1.0f,
              float mouseV = -1.0f);
  void poke(float normU, float normV, float strength);
  void pokeDepth(float normU, float normV, float impulse);
  // 右键拖拽质点 (overlay隐藏时) — 范围柔性拖动
  int grabNearest(float normU, float normV, float maxRadius);
  void dragGrabbed(float normU, float normV);
  void releaseGrabbed();
  // 拖拽状态
  int draggedIdx = -1;   // 中心质点索引
  float dragCenterU = 0; // 抓取时的归一化UV
  float dragCenterV = 0;
  // 全图布料模式4个锚点索引(固定点)
  int clothAnchors[4] = {-1, -1, -1, -1};
  // 全图布料拖拽: 上一帧的累计位移(物理坐标), 用于实时更新rest
  float clothDragLastX = 0;
  float clothDragLastY = 0;
  void reset();
  void clear();
  void initFlatMesh();
  float maxDisplacement() const;
  void computeRenderVertices();
  void computeDomeZ();
  void resolveCollisions();
};

extern SoftBodyDeformer g_softbody;

// g_softbody 跨线程数据互斥 — lua worker(host physics cb)/异步rebuild线程/
// 主线程(update/clear/move应用点)共享。锁序铁律: s_rebuildMutex → g_sbDataMutex
// 单向不得反向。SoftBodyDeformer 方法(update/poke/reset/clear等)内已持锁(递归);
// 直接访问 particles/constraints/vertexBuffer 容器的调用点必须自行持锁；
// 返回内部裸指针的API(get_positions)必须锁内快照拷贝，禁止裸指针出锁。
extern std::recursive_mutex g_sbDataMutex;

bool pointInPolygon(float x, float y, const std::vector<ImVec2> &polygon);
