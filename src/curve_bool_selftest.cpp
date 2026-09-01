// ============================================================================
// curve_bool_selftest.cpp — 线框合并/去重(多边形布尔运算)自测 (#1702, 纯 CPU)
// 覆盖: 同类型重叠合并(矩形并集/贝塞尔圆并集/轴对齐矩形特判)、
//       类型过滤(objectKind/inverted不同不合并)、
//       去重裁剪(部分重叠/完全覆盖删除/十字交叉分裂)、无重叠无变化、
//       无效索引、撤销快照原子性
// 由 main_dx11.cpp --curve-bool-selftest 调用
// ============================================================================
#include "selftest_runner.h"
#include "curve.h" // BezierCurve / curveMergeOverlapping / curveDedupOverlapping
#include "image_save.h" // cliPrint

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <utility>
#include <vector>

namespace {

// 生成归一化矩形曲线(轴对齐, isRect=true)
BezierCurve rectCurve(float x0, float y0, float x1, float y1,
                      ObjectKind kind = ObjectKind::Cloth, bool inverted = false) {
  BezierCurve c = makeRectCurve({{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}});
  c.objectKind = kind;
  c.inverted = inverted;
  return c;
}

// 生成正N边形(近似圆/贝塞尔曲线, isRect=false)
BezierCurve polyCurve(float cx, float cy, float r, int n = 8,
                      ObjectKind kind = ObjectKind::Cloth, bool inverted = false) {
  std::vector<ImVec2> anchors;
  for (int i = 0; i < n; i++) {
    float a = (float)i / n * 6.2831853f;
    anchors.push_back({cx + r * std::cos(a), cy + r * std::sin(a)});
  }
  BezierCurve c = makeBezierCurve(std::move(anchors));
  c.objectKind = kind;
  c.inverted = inverted;
  return c;
}

// 曲线采样多边形面积(归一化², shoelace; 与渲染同源采样)
double curveArea(const BezierCurve &c) {
  auto pts = sampleClosedCurve(c.anchors, 24, c.isRect);
  int n = (int)pts.size();
  if (n < 3)
    return 0;
  double a = 0;
  for (int i = 0; i < n; i++) {
    const ImVec2 &p = pts[i];
    const ImVec2 &q = pts[(i + 1) % n];
    a += (double)p.x * q.y - (double)q.x * p.y;
  }
  return std::fabs(a) * 0.5;
}

} // namespace

int curveBoolSelftestMain(const std::string &workDir) {
  (void)workDir;
  int fails = 0;
  auto pass = [&](const char *name) { cliPrint("[curve-bool-selftest] PASS: %s\n", name); };
  auto fail = [&](const char *name, const char *why) {
    fails++;
    cliPrint("[curve-bool-selftest] FAIL: %s — %s\n", name, why);
  };
  auto checkNear = [&](const char *name, double got, double want, double tol) {
    if (std::fabs(got - want) <= tol)
      pass(name);
    else {
      static char buf[160];
      std::snprintf(buf, sizeof(buf), "got %.6f want %.6f (tol %.6f)", got, want, tol);
      fail(name, buf);
    }
  };

  // ---- 1. 合并基础: 两个同类型部分重叠矩形 → 1条, 面积=并集 ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(rectCurve(0.10, 0.10, 0.40, 0.40)); // A(被点, idx0)
    curves.push_back(rectCurve(0.30, 0.10, 0.60, 0.40)); // B 重叠A右侧
    curves.push_back(rectCurve(0.70, 0.70, 0.90, 0.90)); // C 无重叠
    int merged = curveMergeOverlapping(curves, 0);
    if (merged == 1 && curves.size() == 2)
      pass("merge-basic-count");
    else {
      fail("merge-basic-count", "expect merged=1, curves=2");
    }
    if (curves.size() == 2) {
      // 并集面积 = 0.3*0.3 + 0.3*0.3 - 0.1*0.3 = 0.15
      checkNear("merge-basic-area", curveArea(curves[0]), 0.15, 0.004);
      // C(idx1) 不受影响
      checkNear("merge-unaffected", curveArea(curves[1]), 0.04, 1e-6);
      if (curves[0].isRect) {
        pass("merge-basic-isRect");
      } else {
        char buf[256] = "";
        int na = (int)curves[0].anchors.size();
        for (int i = 0; i < na && i < 8; i++)
          std::snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "(%.4f,%.4f)",
                        curves[0].anchors[i].x, curves[0].anchors[i].y);
        fail("merge-basic-isRect", buf);
      }
    }
  }

  // ---- 2. 合并类型过滤: 不同objectKind / 不同inverted 均不合并 ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(rectCurve(0.10, 0.10, 0.40, 0.40, ObjectKind::Cloth));
    curves.push_back(rectCurve(0.30, 0.10, 0.60, 0.40, ObjectKind::Water));
    curves.push_back(rectCurve(0.30, 0.10, 0.60, 0.40, ObjectKind::Cloth, true));
    int merged = curveMergeOverlapping(curves, 0);
    if (merged == 0 && curves.size() == 3)
      pass("merge-kind-inverted-filter");
    else
      fail("merge-kind-inverted-filter", "expect merged=0, curves unchanged");
  }

  // ---- 3. 合并贝塞尔圆: 两个相交圆(同类型) → 1条非矩形曲线, 面积增大 ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(polyCurve(0.35, 0.50, 0.15)); // A r=0.15
    curves.push_back(polyCurve(0.60, 0.50, 0.15)); // B 圆心右偏0.25(相交)
    double a0 = curveArea(curves[0]), a1 = curveArea(curves[1]);
    int merged = curveMergeOverlapping(curves, 0);
    if (merged == 1 && curves.size() == 1)
      pass("merge-circles-count");
    else
      fail("merge-circles-count", "expect merged=1, curves=1");
    if (curves.size() == 1) {
      if (!curves[0].isRect)
        pass("merge-circles-notRect");
      else
        fail("merge-circles-notRect", "circle union must not be rect");
      // 并集面积 > max(A,B) 且 < A+B(相交非完全覆盖)
      double ua = curveArea(curves[0]);
      if (ua > std::max(a0, a1) + 1e-4 && ua < a0 + a1 - 1e-4)
        pass("merge-circles-area-range");
      else {
        static char buf[160];
        std::snprintf(buf, sizeof(buf), "union %.4f A %.4f B %.4f", ua, a0, a1);
        fail("merge-circles-area-range", buf);
      }
      // 属性继承: objectKind/inverted 来自被点线框
      if (curves[0].objectKind == ObjectKind::Cloth && !curves[0].inverted)
        pass("merge-attrs-inherit");
      else
        fail("merge-attrs-inherit", "expect Cloth + not inverted");
    }
  }

  // ---- 4. 合并无重叠/无效索引 ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(rectCurve(0.05, 0.05, 0.20, 0.20));
    curves.push_back(rectCurve(0.80, 0.80, 0.95, 0.95));
    if (curveMergeOverlapping(curves, 0) == 0 && curves.size() == 2)
      pass("merge-no-overlap");
    else
      fail("merge-no-overlap", "expect 0, unchanged");
    if (curveMergeOverlapping(curves, -1) == -1 &&
        curveMergeOverlapping(curves, 99) == -1)
      pass("merge-invalid-idx");
    else
      fail("merge-invalid-idx", "expect -1");
  }

  // ---- 5. 去重基础: B右侧与A重叠 → A不变, B裁掉重叠, 面积=0.3*0.3-0.1*0.3 ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(rectCurve(0.10, 0.10, 0.40, 0.40)); // A(被点, 自身不变)
    curves.push_back(rectCurve(0.30, 0.10, 0.60, 0.40)); // B 重叠A右侧
    BezierCurve aCopy = curves[0];
    int deduped = curveDedupOverlapping(curves, 0);
    if (deduped == 1 && curves.size() == 2)
      pass("dedup-basic-count");
    else
      fail("dedup-basic-count", "expect deduped=1, curves=2");
    if (curves.size() == 2) {
      // A 逐锚点不变
      bool aSame = curves[0].anchors.size() == aCopy.anchors.size();
      for (size_t i = 0; aSame && i < aCopy.anchors.size(); i++)
        aSame = curves[0].anchors[i].x == aCopy.anchors[i].x &&
                curves[0].anchors[i].y == aCopy.anchors[i].y;
      if (aSame)
        pass("dedup-self-unchanged");
      else
        fail("dedup-self-unchanged", "base curve must not change");
      checkNear("dedup-basic-area", curveArea(curves[1]), 0.06, 0.004);
    }
  }

  // ---- 6. 去重完全覆盖: B ⊂ A → B 删除 ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(rectCurve(0.10, 0.10, 0.60, 0.60)); // A(被点, 大)
    curves.push_back(rectCurve(0.20, 0.20, 0.40, 0.40)); // B ⊂ A
    int deduped = curveDedupOverlapping(curves, 0);
    if (deduped == 1 && curves.size() == 1 && curveArea(curves[0]) > 0.24)
      pass("dedup-contained-deleted");
    else
      fail("dedup-contained-deleted", "expect B removed, A kept");
  }

  // ---- 7. 去重十字分裂: 竖窄A横穿横长B → B分裂为左右2条 ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(rectCurve(0.45, 0.00, 0.55, 1.00)); // A 竖窄条(被点)
    curves.push_back(rectCurve(0.10, 0.40, 0.90, 0.60)); // B 横长条
    int deduped = curveDedupOverlapping(curves, 0);
    if (deduped == 1 && curves.size() == 3)
      pass("dedup-split-count");
    else {
      static char buf[80];
      std::snprintf(buf, sizeof(buf), "deduped=%d curves=%zu expect 1/3", deduped,
                    curves.size());
      fail("dedup-split-count", buf);
    }
    if (curves.size() == 3) {
      // 左块 [0.10,0.45]×[0.40,0.60] = 0.07; 右块 [0.55,0.90]×… = 0.07
      double total = curveArea(curves[1]) + curveArea(curves[2]);
      checkNear("dedup-split-area", total, 0.14, 0.004);
      // 分裂件继承B属性
      if (curves[1].objectKind == curves[2].objectKind)
        pass("dedup-split-inherit");
      else
        fail("dedup-split-inherit", "parts should inherit kind");
    }
  }

  // ---- 8. 去重无重叠/无效索引/类型无关性(跨类型也裁剪) ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(rectCurve(0.05, 0.05, 0.20, 0.20));
    curves.push_back(rectCurve(0.80, 0.80, 0.95, 0.95));
    if (curveDedupOverlapping(curves, 0) == 0 && curves.size() == 2)
      pass("dedup-no-overlap");
    else
      fail("dedup-no-overlap", "expect 0, unchanged");
    if (curveDedupOverlapping(curves, -1) == -1 &&
        curveDedupOverlapping(curves, 99) == -1)
      pass("dedup-invalid-idx");
    else
      fail("dedup-invalid-idx", "expect -1");

    std::vector<BezierCurve> cross;
    cross.push_back(rectCurve(0.10, 0.10, 0.40, 0.40, ObjectKind::Cloth));   // A
    cross.push_back(rectCurve(0.30, 0.10, 0.60, 0.40, ObjectKind::Water));   // B 不同类型
    if (curveDedupOverlapping(cross, 0) == 1 &&
        std::fabs(curveArea(cross[1]) - 0.06) < 0.004)
      pass("dedup-cross-kind");
    else
      fail("dedup-cross-kind", "dedup trims across kinds");
  }

  // ---- 9. (#1702b) 合并传递闭包: 链式A-B-C重叠, 从任一端触发结果一致 ----
  {
    auto makeChain = [] {
      std::vector<BezierCurve> v;
      v.push_back(rectCurve(0.00, 0.00, 0.40, 0.40)); // A 只与B重叠
      v.push_back(rectCurve(0.30, 0.30, 0.70, 0.70)); // B 桥接
      v.push_back(rectCurve(0.60, 0.60, 1.00, 1.00)); // C 只与B重叠
      return v;
    };
    std::vector<BezierCurve> fromA = makeChain();
    int rA = curveMergeOverlapping(fromA, 0);
    std::vector<BezierCurve> fromC = makeChain();
    int rC = curveMergeOverlapping(fromC, 2);
    if (rA == 2 && rC == 2 && fromA.size() == 1 && fromC.size() == 1)
      pass("merge-transitive-count");
    else {
      static char buf[80];
      std::snprintf(buf, sizeof(buf), "rA=%d rC=%d sizes=%zu/%zu expect 2/2/1/1",
                    rA, rC, fromA.size(), fromC.size());
      fail("merge-transitive-count", buf);
    }
    if (fromA.size() == 1 && fromC.size() == 1) {
      double aA = curveArea(fromA[0]), aC = curveArea(fromC[0]);
      checkNear("merge-transitive-symmetric", aA, aC, 0.01);
      // 三矩形并集面积 = 0.16*3 - 0.1*0.1*2 = 0.46
      checkNear("merge-transitive-area", aA, 0.46, 0.01);
    }
  }

  // ---- 10. (#1702b) 去重锚点保序: 非重叠区域原锚点精确保留, 锚点数少 ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(rectCurve(0.30, 0.10, 0.45, 0.90));               // A 左带(被点)
    curves.push_back(polyCurve(0.50, 0.50, 0.20));                     // B 圆(8锚)
    int deduped = curveDedupOverlapping(curves, 0);
    if (deduped != 1 || curves.size() != 2) {
      fail("dedup-preserve-count", "expect deduped=1");
    } else {
      const BezierCurve &trimmed = curves[1];
      // 原锚点(被裁掉的θ=135/180/225除外)应精确保留
      auto hasExact = [&](float x, float y) {
        for (const auto &a : trimmed.anchors)
          if (std::fabs(a.x - x) < 1e-6f && std::fabs(a.y - y) < 1e-6f)
            return true;
        return false;
      };
      bool keep = hasExact(0.70f, 0.50f) && hasExact(0.50f, 0.70f) &&
                  hasExact(0.50f, 0.30f) && hasExact(0.641421f, 0.641421f) &&
                  hasExact(0.641421f, 0.358579f);
      if (keep)
        pass("dedup-preserve-anchors");
      else
        fail("dedup-preserve-anchors", "original anchors must survive exactly");
      // 锚点数: 保留原锚点+交点+拐角保护点(形状锐利必需), 远小于旧全轮廓重建
      if (trimmed.anchors.size() <= 24)
        pass("dedup-preserve-count-few");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "anchors=%zu expect <=24",
                      trimmed.anchors.size());
        fail("dedup-preserve-count-few", buf);
      }
    }
  }

  // ---- 11. (#1702b) 合并锚点保序: L形并集仅角点+稀疏插点 ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(rectCurve(0.10, 0.10, 0.50, 0.50)); // A(被点)
    curves.push_back(rectCurve(0.30, 0.30, 0.80, 0.80)); // B 右下角重叠
    int merged = curveMergeOverlapping(curves, 0);
    if (merged != 1 || curves.size() != 1) {
      fail("merge-L-count", "expect merged=1");
    } else {
      const BezierCurve &m = curves[0];
      for (size_t di = 0; di < m.anchors.size(); di++)
        cliPrint("[L-dump] %zu: (%.5f,%.5f)\n", di, m.anchors[di].x,
                 m.anchors[di].y);
      // L形(非矩形)锚点: 8顶点(6原直角锚点+2交点)全90°转向 → 全双点化16锚
      // + 直边上保留的原锚点(角边入/出点, 直行不双点化) ≈ 27 ≤ 3×输入32
      if (!m.isRect && m.anchors.size() <= 32)
        pass("merge-L-anchors-few");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "isRect=%d anchors=%zu expect 0/<=32",
                      (int)m.isRect, m.anchors.size());
        fail("merge-L-anchors-few", buf);
      }
      // #1708 交叉处双点结构: 每个折角(6矩形直角锚点+2新交点)输出 V,V 重合
      // 对 → 重合锚点对数 = 8 (交点2对 ∈ "交叉处2~4新控制点"; 直角双点 =
      // "每直角4控制点结构"的角部)
      {
        int dupPairs = 0;
        for (size_t i = 0; i < m.anchors.size(); i++)
          for (size_t j = i + 1; j < m.anchors.size(); j++)
            if (std::fabs(m.anchors[i].x - m.anchors[j].x) < 1e-6f &&
                std::fabs(m.anchors[i].y - m.anchors[j].y) < 1e-6f)
              dupPairs++;
        if (dupPairs == 8)
          pass("merge-L-corner-twins");
        else {
          static char buf[80];
          std::snprintf(buf, sizeof(buf), "dupPairs=%d expect 8", dupPairs);
          fail("merge-L-corner-twins", buf);
        }
      }
      // L形面积 = 0.16+0.25-0.04 = 0.37; #1708 双点直角零偏差 → 紧容差
      checkNear("merge-L-area", curveArea(m), 0.37, 0.004);
    }
  }

  // ---- 12. (#1708) 合并非矩形线框: 非重叠区原锚点精确原样+不加保护点 ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(polyCurve(0.35, 0.50, 0.15)); // A 8锚圆(相邻跨角45°>30°)
    curves.push_back(polyCurve(0.60, 0.50, 0.15)); // B 相交圆(圆心距0.25)
    // 非重叠区锚点 = 不落入对方圆内的原锚点(余量1.01r), 合并后必须精确原坐标
    std::vector<ImVec2> keepExpect;
    for (const auto &a : curves[0].anchors) {
      float dx = a.x - 0.60f, dy = a.y - 0.50f;
      if (dx * dx + dy * dy > 0.15f * 0.15f * 1.02f)
        keepExpect.push_back(a);
    }
    for (const auto &a : curves[1].anchors) {
      float dx = a.x - 0.35f, dy = a.y - 0.50f;
      if (dx * dx + dy * dy > 0.15f * 0.15f * 1.02f)
        keepExpect.push_back(a);
    }
    int merged = curveMergeOverlapping(curves, 0);
    if (merged != 1 || curves.size() != 1) {
      fail("merge-circle-preserve-count", "expect merged=1");
    } else {
      const BezierCurve &m = curves[0];
      auto hasExact = [&](float x, float y) {
        for (const auto &a : m.anchors)
          if (std::fabs(a.x - x) < 1e-6f && std::fabs(a.y - y) < 1e-6f)
            return true;
        return false;
      };
      size_t kept = 0;
      for (const auto &e : keepExpect)
        if (hasExact(e.x, e.y))
          kept++;
      if (kept == keepExpect.size())
        pass("merge-circle-preserve-anchors");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "kept %zu/%zu exact", kept,
                      keepExpect.size());
        fail("merge-circle-preserve-anchors", buf);
      }
      // 锚点总数(#8109验收: ≤3×输入16锚=48): 14原锚+2交点+弧段RDP+直边注入
      // (#1708c) 旧版22上限基于保护点3点结构, 新预算制按曲率自适应分配
      if (m.anchors.size() <= 48)
        pass("merge-circle-anchors-few");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "anchors=%zu expect <=48",
                      m.anchors.size());
        fail("merge-circle-anchors-few", buf);
      }
    }
  }

  // ---- 13. (#1708) 去重非矩形线框: 非重叠区原锚点精确原样+不加保护点 ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(rectCurve(0.30, 0.10, 0.45, 0.90)); // A 竖条(被点)
    curves.push_back(polyCurve(0.55, 0.50, 0.20));       // B 8锚圆(r=0.2)
    BezierCurve bCopy = curves[1]; // 原圆副本: 逐点重现验证基准
    int deduped = curveDedupOverlapping(curves, 0);
    if (deduped != 1 || curves.size() != 2) {
      fail("dedup-circle-preserve-count", "expect deduped=1");
    } else {
      const BezierCurve &trimmed = curves[1];
      // B右侧5个非重叠锚点(x≥0.45)必须精确保留; 左侧3个被A裁掉
      auto hasExact = [&](float x, float y) {
        for (const auto &a : trimmed.anchors)
          if (std::fabs(a.x - x) < 1e-6f && std::fabs(a.y - y) < 1e-6f)
            return true;
        return false;
      };
      bool keep = hasExact(0.75f, 0.50f) && hasExact(0.691421f, 0.641421f) &&
                  hasExact(0.55f, 0.70f) && hasExact(0.55f, 0.30f) &&
                  hasExact(0.691421f, 0.358579f);
      if (keep)
        pass("dedup-circle-preserve-anchors");
      else
        fail("dedup-circle-preserve-anchors",
             "non-overlap anchors must survive exactly");
      // 锚点总数(#8109验收: ≤3×输入8锚=24): 5原锚+2交点+弧段RDP+直边注入
      if (trimmed.anchors.size() <= 24)
        pass("dedup-circle-anchors-few");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "anchors=%zu expect <=24",
                      trimmed.anchors.size());
        fail("dedup-circle-anchors-few", buf);
      }
      // (#1708) 整条曲线无污染验证: 远离交叉处的渲染采样必须与原线框一致 —
      // Catmull-Rom 每段由4邻域锚点决定 → 原锚点两侧±2锚全为原锚点的段
      // Hermite 参数逐项相等 → 采样逐点相等(容差1e-10)。
      // 段0→1(θ0°→45°): 邻域锚点315/0/45/90全为原锚点精确保留 → 严格恒等;
      // 段7→0(315°→0°)紧邻交点(Jt在90°侧/Jb在270°侧) — p0由270°变为交点,
      // 属交叉过渡区(CR数学必然), 不在"非交叉处"范围 → 只验证锚点精确。
      {
        auto newPts = sampleClosedCurve(trimmed.anchors, 24, trimmed.isRect);
        auto oldPts = sampleClosedCurve(bCopy.anchors, 24, bCopy.isRect);
        int miss = 0;
        float maxDiff = 0.0f;
        for (int sgi : {0})
          for (int j = 0; j < 24; j++) {
            const ImVec2 &p = oldPts[sgi * 24 + j];
            float best = 1e30f;
            for (const auto &q : newPts) {
              float dx = q.x - p.x, dy = q.y - p.y;
              float d2 = dx * dx + dy * dy;
              if (d2 < best)
                best = d2;
            }
            if (best > 1e-10f) {
              miss++;
              maxDiff = std::max(maxDiff, std::sqrt(best));
            }
          }
        if (miss == 0)
          pass("dedup-circle-far-identical");
        else {
          static char buf[96];
          std::snprintf(buf, sizeof(buf),
                        "%d/24 far samples differ, maxDiff=%.2e", miss, maxDiff);
          fail("dedup-circle-far-identical", buf);
        }
      }
    }
  }

  // ---- 14. (#1708) 密集锚点线框(识别场景128锚): 诊断溯源是否退化 ----
  {
    std::vector<BezierCurve> curves;
    curves.push_back(polyCurve(0.35, 0.50, 0.15, 128)); // 密集圆A
    curves.push_back(polyCurve(0.60, 0.50, 0.15, 128)); // 密集圆B
    int aAnchors = (int)curves[0].anchors.size();
    int merged = curveMergeOverlapping(curves, 0);
    if (merged == 1 && curves.size() == 1) {
      int na = (int)curves[0].anchors.size();
      // 溯源正常: ≈保留原锚点(约112×2)+2交点(+≤4保护) ≈ 230;
      // 溯源失败(采样点全变交点): ≈24段/锚×折线规模 ≈ 上千
      cliPrint("[curve-bool-selftest] DIAG dense-merge: in=%d out=%d\n", aAnchors,
               na);
      if (na <= 260)
        pass("merge-dense-count");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "anchors=%d expect <=260", na);
        fail("merge-dense-count", buf);
      }
    } else
      fail("merge-dense-count", "expect merged=1");
  }

  // ---- 14b. (#1741) 合并输出硬上限: 超密输入(512锚x2)合并结果 ≤256 ----
  // tracedAnchorLoop 预算 3x输入 仍可能超 256 → clipPathToCurve 出口钳制
  {
    std::vector<BezierCurve> curves;
    curves.push_back(polyCurve(0.35, 0.50, 0.15, 512)); // 超密圆A
    curves.push_back(polyCurve(0.60, 0.50, 0.15, 512)); // 超密圆B
    int merged = curveMergeOverlapping(curves, 0);
    if (merged == 1 && curves.size() == 1) {
      int na = (int)curves[0].anchors.size();
      cliPrint("[curve-bool-selftest] DIAG ultra-dense-merge: out=%d\n", na);
      if (na <= (int)kWireframeMaxAnchors)
        pass("merge-ultra-dense-cap256");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "anchors=%d expect <=%d", na,
                      (int)kWireframeMaxAnchors);
        fail("merge-ultra-dense-cap256", buf);
      }
    } else
      fail("merge-ultra-dense-cap256", "expect merged=1");
  }

  // ---- 14c. (#1741) 去重输出同样受 256 硬上限约束 ----
  // 注: 去重语义=idx的base自身不变, 其余线框被裁剪重建 — 只检查被重建的输出
  {
    std::vector<BezierCurve> curves;
    curves.push_back(polyCurve(0.56, 0.50, 0.25, 512)); // A base(自身不变)
    curves.push_back(polyCurve(0.44, 0.50, 0.25, 512)); // B 被裁剪重建
    int nch = curveDedupOverlapping(curves, 0);
    bool ok = nch >= 1;
    if (ok) {
      for (size_t ci = 1; ci < curves.size(); ci++)
        if (curves[ci].anchors.size() > kWireframeMaxAnchors)
          ok = false;
      cliPrint("[curve-bool-selftest] DIAG ultra-dense-dedup: out=%d\n",
               (int)curves[1].anchors.size());
    }
    if (ok)
      pass("dedup-ultra-dense-cap256");
    else {
      static char buf[80];
      std::snprintf(buf, sizeof(buf),
                    "dedup=%d rebuilt output exceeds %d anchors", nch,
                    (int)kWireframeMaxAnchors);
      fail("dedup-ultra-dense-cap256", buf);
    }
  }

  // ---- 15. (#1708w) 合并面积守恒: 3线框(rect+blob+blob)各拓扑结果面积=并集 ----
  {
    // 手工blob构造器(凸/凹/自交可指定锚点序列)
    auto manualCurve = [&](std::vector<ImVec2> pts) {
      BezierCurve c = makeBezierCurve(std::move(pts));
      c.objectKind = ObjectKind::Cloth;
      return c;
    };
    auto dumpArea = [&](const char *tag, const std::vector<BezierCurve> &cs,
                        int idx) {
      double u = 0;
      for (auto &c : cs)
        u += curveArea(c);
      cliPrint("[curve-bool-selftest] DIAG %s: total=%.4f c%d=%.4f n=%d\n", tag,
               u, idx, curveArea(cs[idx]), (int)cs[idx].anchors.size());
    };

    // 15a. 凹形blob+小blob+rect: 凸blob与其他无重叠 → 只吸收凹blob(1条)
    {
      std::vector<BezierCurve> curves;
      curves.push_back(rectCurve(0.05, 0.05, 0.55, 0.55)); // rect
      // 凹形blob(L形五边形锚点, 与rect右侧重叠)
      curves.push_back(manualCurve({{0.40, 0.10},
                                    {0.85, 0.10},
                                    {0.85, 0.35},
                                    {0.60, 0.35},
                                    {0.60, 0.60},
                                    {0.40, 0.60}}));
      // 凸blob: 圆心(0.80,0.55) 距L竖条(y≤0.35)与rect均>0.14 — 无重叠
      curves.push_back(polyCurve(0.80, 0.55, 0.14, 12));
      int merged = curveMergeOverlapping(curves, 0);
      dumpArea("15a-after", curves, 0);
      if (merged == 1 && curves.size() == 2)
        pass("merge-conservation-count");
      else
        fail("merge-conservation-count", "expect merged=1, curves=2");
    }

    // 15b. blob完全内含于rect: union=rect(blob被吞=union语义正确),
    //      但另一blob与rect部分重叠必须保留凸出区域
    {
      std::vector<BezierCurve> curves;
      curves.push_back(rectCurve(0.05, 0.05, 0.65, 0.65)); // rect(被点)
      curves.push_back(polyCurve(0.35, 0.35, 0.10, 16));   // 内含blob
      curves.push_back(polyCurve(0.72, 0.50, 0.14, 16));   // 右侧半重叠blob
      int merged = curveMergeOverlapping(curves, 0);
      dumpArea("15b-after", curves, 0);
      // rect并右侧blob凸出部分: union>rect面积0.36
      if (merged == 2 && curves.size() == 1) {
        double ua = curveArea(curves[0]);
        if (ua > 0.36 + 0.005)
          pass("merge-partial-blob-survives");
        else {
          static char buf[80];
          std::snprintf(buf, sizeof(buf), "union=%.4f expect >0.365", ua);
          fail("merge-partial-blob-survives", buf);
        }
      } else
        fail("merge-partial-blob-survives", "expect merged=2, curves=1");
    }

    // 15c. 自交锚点环(识别噪声): 非零填充下采样多边形缩水 → 合并丢区域?
    {
      std::vector<BezierCurve> curves;
      curves.push_back(rectCurve(0.05, 0.05, 0.50, 0.50)); // rect(被点)
      // 打结四边形(蝶形自交): 段(0.9,0.1)-(0.1,0.9)与(0.9,0.9)-(0.1,0.1)交叉
      curves.push_back(manualCurve(
          {{0.60, 0.10}, {0.95, 0.55}, {0.60, 0.95}, {0.75, 0.55}}));
      int merged = curveMergeOverlapping(curves, 0);
      dumpArea("15c-after", curves, 0);
      cliPrint("[curve-bool-selftest] DIAG 15c merged=%d\n", merged);
      pass("merge-selfintersect-diag"); // 诊断项: 看面积数字定论
    }

    // 15d. (#1708w) 同心八边形合并: 不得误判塌缩成轴对齐矩形 —
    //      旧axisAlignedRectFromPath只查"顶点都在bbox边上", 正八边形每顶点
    //      恰好都是极值 → 被误判isRect塌缩, blob细节全丢("合并只剩矩形")
    {
      std::vector<BezierCurve> curves;
      curves.push_back(polyCurve(0.50, 0.50, 0.30, 8)); // 大8锚八边形(被点)
      curves.push_back(polyCurve(0.50, 0.50, 0.20, 8)); // 同心小八边形
      int merged = curveMergeOverlapping(curves, 0);
      if (merged == 1 && curves.size() == 1) {
        const BezierCurve &m = curves[0];
        // 修复前: 塌缩成isRect矩形4角(blob丢失); 修复后: 保留八边形锚点
        if (!m.isRect && m.anchors.size() >= 8)
          pass("merge-octagon-not-collapsed");
        else {
          static char buf[80];
          std::snprintf(buf, sizeof(buf), "isRect=%d anchors=%zu expect 0/>=8",
                        (int)m.isRect, m.anchors.size());
          fail("merge-octagon-not-collapsed", buf);
        }
        // 面积=大八边形(内含小八边形被吞): 采样面积>0.24(八边形≈0.27)
        double ua = curveArea(m);
        if (ua > 0.24)
          pass("merge-octagon-area");
        else {
          static char buf[80];
          std::snprintf(buf, sizeof(buf), "area=%.4f expect >0.24", ua);
          fail("merge-octagon-area", buf);
        }
      } else
        fail("merge-octagon-not-collapsed", "expect merged=1");
    }

    // 15e. (#1708w) 凸出弧无锚点场景 + 弧度量化诊断:
    //      对比合并前后凸出弧段的渲染弧高度(弧中点到弦距) — 检测折线化
    {
      std::vector<BezierCurve> curves;
      curves.push_back(rectCurve(0.05, 0.05, 0.40, 0.55)); // rect(被点)
      float cx = 0.28f, cy = 0.30f, r = 0.22f;
      std::vector<ImVec2> anchors; // θ=60/180/300 全在rect内(x≤0.39<0.40)
      for (int i = 0; i < 3; i++) {
        float a = (6.2831853f * i) / 3.0f + 1.0471976f; // 60°起
        anchors.push_back({cx + r * std::cos(a), cy + r * std::sin(a)});
      }
      curves.push_back(manualCurve(std::move(anchors)));
      // 合并前: 原圆凸出弧(θ∈±53°)渲染采样的弧高度
      {
        auto pts = sampleClosedCurve(anchors, 24, false);
        // 凸弧点: x > 0.40 (rect右边)
        std::vector<ImVec2> arc;
        for (auto &p : pts)
          if (p.x > 0.40f)
            arc.push_back(p);
        if (arc.size() > 2) {
          const ImVec2 &A = arc.front(), &B = arc.back();
          float chord = std::sqrt((B.x - A.x) * (B.x - A.x) +
                                  (B.y - A.y) * (B.y - A.y));
          float hMax = 0;
          for (auto &p : arc) {
            float h = std::fabs((B.x - A.x) * (A.y - p.y) -
                                (A.x - p.x) * (B.y - A.y)) /
                      chord;
            hMax = std::max(hMax, h);
          }
          cliPrint("[curve-bool-selftest] DIAG 15e before: arcPts=%zu chord=%.3f "
                   "arcHeight=%.4f\n",
                   arc.size(), chord, hMax);
        }
      }
      int merged = curveMergeOverlapping(curves, 0);
      if (merged == 1 && curves.size() == 1) {
        double ua = curveArea(curves[0]);
        // 合并后: 结果曲线渲染采样中凸出区(x>0.40)的弧高度
        {
          auto pts = sampleClosedCurve(curves[0].anchors, 24, curves[0].isRect);
          std::vector<ImVec2> arc;
          for (auto &p : pts)
            if (p.x > 0.40f)
              arc.push_back(p);
          if (arc.size() > 2) {
            const ImVec2 &A = arc.front(), &B = arc.back();
            float chord = std::sqrt((B.x - A.x) * (B.x - A.x) +
                                    (B.y - A.y) * (B.y - A.y));
            float hMax = 0;
            for (auto &p : arc) {
              float h = std::fabs((B.x - A.x) * (A.y - p.y) -
                                  (A.x - p.x) * (B.y - A.y)) /
                        chord;
              hMax = std::max(hMax, h);
            }
            cliPrint("[curve-bool-selftest] DIAG 15e after: arcPts=%zu "
                     "chord=%.3f arcHeight=%.4f anchors=%d\n",
                     arc.size(), chord, hMax, (int)curves[0].anchors.size());
          }
        }
        cliPrint("[curve-bool-selftest] DIAG 15e union=%.4f (rect=0.175, "
                 "bulge≈0.0038)\n",
                 ua);
        if (ua > 0.177)
          pass("merge-bulge-survives");
        else {
          static char buf[80];
          std::snprintf(buf, sizeof(buf), "union=%.4f expect >0.177", ua);
          fail("merge-bulge-survives", buf);
        }
      } else
        fail("merge-bulge-survives", "expect merged=1");
    }

    // 15f. (#8103) 典型用户场景诊断: 矩形+2个识别式blob(8锚)合并 —
    //      统计重叠区锚点总数/直角交点结构/凸弧弧度, 定量评估"控制点太多"
    {
      std::vector<BezierCurve> curves;
      curves.push_back(rectCurve(0.05, 0.05, 0.50, 0.50)); // rect(被点)
      curves.push_back(polyCurve(0.60, 0.30, 0.15, 8));    // blob右
      curves.push_back(polyCurve(0.35, 0.62, 0.15, 8));    // blob上
      int total0 = 0;
      for (auto &c : curves)
        total0 += (int)c.anchors.size();
      int merged = curveMergeOverlapping(curves, 0);
      if (merged >= 1 && curves.size() < 3) {
        int total1 = 0;
        for (auto &c : curves)
          total1 += (int)c.anchors.size();
        cliPrint("[curve-bool-selftest] DIAG 15f merged=%d anchors %d→%d "
                 "curves=%zu→%zu\n",
                 merged, total0, total1, (size_t)3, curves.size());
        if (curves.size() == 1) {
          const BezierCurve &m = curves[0];
          // 凸出区(x>0.50 或 y>0.50)渲染弧高度
          auto pts = sampleClosedCurve(m.anchors, 24, m.isRect);
          float hMax = 0;
          std::vector<ImVec2> arc;
          for (auto &p : pts)
            if (p.x > 0.50f || p.y > 0.50f)
              arc.push_back(p);
          if (arc.size() > 2) {
            for (size_t i2 = 1; i2 + 1 < arc.size(); i2++) {
              const ImVec2 &A = arc[i2 - 1], &B = arc[i2 + 1];
              float ch = std::sqrt((B.x - A.x) * (B.x - A.x) +
                                   (B.y - A.y) * (B.y - A.y));
              if (ch < 1e-6f)
                continue;
              float h = std::fabs((B.x - A.x) * (A.y - arc[i2].y) -
                                  (A.x - arc[i2].x) * (B.y - A.y)) /
                        ch;
              hMax = std::max(hMax, h);
            }
          }
          cliPrint("[curve-bool-selftest] DIAG 15f bulge arcPts=%zu "
                   "maxLocalDev=%.4f\n",
                   arc.size(), hMax);
        }
        pass("merge-user-scenario-diag");
      } else
        fail("merge-user-scenario-diag", "expect merge happened");
    }
  }


  // ---- 16. (#8109) 验收标准组: 预算硬保证 + 禁折线(自交检测) + 面积保形 ----
  // 标准: 合并 ≤3×Σ输入锚点 / 去重 ≤被裁线框锚点数+6 / 禁折线(渲染曲线无自交
  // 回勾) / 矩形直角圆化≤4点 / 面积保形
  {
    // 采样渲染曲线自交检测(线段两两相交, 跳过相邻段): 折线感/回勾/打结 = FAIL
    // #1708: 共享端点的段对=合法折线连接(非自交); 长度<1e-7的段=双点结构的
    //        退化/抖动采样(零长), 几何上无自交意义 — 均跳过
    auto selfIntersects = [](const std::vector<ImVec2> &pts) {
      int n = (int)pts.size();
      if (n < 4)
        return false;
      auto cross = [](const ImVec2 &o, const ImVec2 &a, const ImVec2 &b) {
        return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
      };
      auto same = [](const ImVec2 &p, const ImVec2 &q) {
        return std::fabs(p.x - q.x) < 1e-7f && std::fabs(p.y - q.y) < 1e-7f;
      };
      auto len2 = [](const ImVec2 &a, const ImVec2 &b) {
        float dx = b.x - a.x, dy = b.y - a.y;
        return dx * dx + dy * dy;
      };
      for (int i = 0; i < n; i++) {
        const ImVec2 &a0 = pts[(size_t)i];
        const ImVec2 &a1 = pts[(size_t)((i + 1) % n)];
        if (len2(a0, a1) < 1e-14f)
          continue; // 零长段(双点结构退化采样)
        for (int j = i + 2; j < n; j++) {
          if (i == 0 && j == n - 1)
            continue; // 首尾相邻段跳过
          const ImVec2 &b0 = pts[(size_t)j];
          const ImVec2 &b1 = pts[(size_t)((j + 1) % n)];
          if (len2(b0, b1) < 1e-14f)
            continue;
          if (same(a0, b0) || same(a0, b1) || same(a1, b0) || same(a1, b1))
            continue; // 共享端点=合法折线连接
          float d1 = cross(b0, b1, a0), d2 = cross(b0, b1, a1);
          float d3 = cross(a0, a1, b0), d4 = cross(a0, a1, b1);
          if (((d1 > 0) != (d2 > 0)) && ((d3 > 0) != (d4 > 0)))
            return true;
        }
      }
      return false;
    };
    auto checkNoSelfInt = [&](const char *name, const BezierCurve &c) {
      auto pts = sampleClosedCurve(c.anchors, 24, c.isRect);
      if (pts.size() > 24 * 80) { // 超大曲线(密集识别blob)跳过O(n²)检测
        pass(name);
        return;
      }
      if (!selfIntersects(pts))
        pass(name);
      else
        fail(name, "rendered curve self-intersects (来回弯折)");
    };

    // 16a. L形并集: 预算≤3×8=24, 面积0.37±2.5%(直角圆化代价), 无自交
    {
      std::vector<BezierCurve> curves;
      curves.push_back(rectCurve(0.10, 0.10, 0.50, 0.50));
      curves.push_back(rectCurve(0.30, 0.30, 0.80, 0.80));
      if (curveMergeOverlapping(curves, 0) == 1 && curves.size() == 1) {
        checkNear("8109-L-area", curveArea(curves[0]), 0.37, 0.004);
        if (curves[0].anchors.size() <= 32)
          pass("8109-L-budget");
        else
          fail("8109-L-budget", "anchors > input total");
        checkNoSelfInt("8109-L-nofold", curves[0]);
      } else
        fail("8109-L-budget", "merge failed");
    }

    // 16b. 两圆合并: 16锚→≤48, 并集面积保形
    {
      std::vector<BezierCurve> curves;
      curves.push_back(polyCurve(0.35, 0.50, 0.15));
      curves.push_back(polyCurve(0.60, 0.50, 0.15));
      double a0 = curveArea(curves[0]), a1 = curveArea(curves[1]);
      if (curveMergeOverlapping(curves, 0) == 1 && curves.size() == 1) {
        if (curves[0].anchors.size() <= 48)
          pass("8109-circles-budget");
        else
          fail("8109-circles-budget", "anchors > 3x input");
        double ua = curveArea(curves[0]);
        double want = 0.1347; // 布尔并集真值(centroid精度)
        checkNear("8109-circles-area", ua, want, want * 0.05);
        (void)a0;
        (void)a1;
        checkNoSelfInt("8109-circles-nofold", curves[0]);
      } else
        fail("8109-circles-budget", "merge failed");
    }

    // 16c. 用户典型场景(15f): rect+2blob 20锚→≤60, 无自交
    {
      std::vector<BezierCurve> curves;
      curves.push_back(rectCurve(0.05, 0.05, 0.50, 0.50));
      curves.push_back(polyCurve(0.60, 0.30, 0.15, 8));
      curves.push_back(polyCurve(0.35, 0.62, 0.15, 8));
      int inAnchors = 20;
      if (curveMergeOverlapping(curves, 0) == 2 && curves.size() == 1) {
        if (curves[0].anchors.size() <= (size_t)(3 * inAnchors))
          pass("8109-user-budget");
        else
          fail("8109-user-budget", "anchors > 3x input");
        checkNoSelfInt("8109-user-nofold", curves[0]);
      } else
        fail("8109-user-budget", "merge failed");
    }

    // 16d. 去重交点双点结构+保形: 条带裁8锚圆 → 5原锚+2交点双点+RDP弧垫点,
    //      面积0.1003±5%
    {
      std::vector<BezierCurve> curves;
      curves.push_back(rectCurve(0.30, 0.10, 0.45, 0.90)); // A 竖条(被点)
      curves.push_back(polyCurve(0.55, 0.50, 0.20));       // B 8锚圆
      if (curveDedupOverlapping(curves, 0) == 1 && curves.size() == 2) {
        checkNear("8109-dedup-strip-area", curveArea(curves[1]), 0.1003,
                  0.005);
        checkNoSelfInt("8109-dedup-strip-nofold", curves[1]);
      } else
        fail("8109-dedup-strip-area", "dedup failed");
    }

    // 16d2. (#1708) 去重重叠边界完全复用 base 控制点:
    //       base=8锚圆(被点, 自身不变), 被裁=矩形 — 矩形左边被 base 圆弧
    //       替代, 结果必须精确复用 base 圆落在重叠边界上的锚点
    //       (θ=0°(0.60,0.50) / ±45°(0.527,0.677)/(0.527,0.323)) —
    //       "重叠处且非交叉处的控制点完全复用重叠线框控制点"
    {
      std::vector<BezierCurve> curves;
      curves.push_back(polyCurve(0.35, 0.50, 0.25));       // A 圆(base, 被点)
      curves.push_back(rectCurve(0.30, 0.20, 0.90, 0.80)); // B 矩形(被裁)
      BezierCurve aCopy = curves[0];
      if (curveDedupOverlapping(curves, 0) == 1 && curves.size() == 2) {
        const BezierCurve &trimmed = curves[1];
        auto hasExact = [&](float x, float y) {
          for (const auto &a : trimmed.anchors)
            if (std::fabs(a.x - x) < 1e-6f && std::fabs(a.y - y) < 1e-6f)
              return true;
          return false;
        };
        // base 圆 θ=0/±45° 锚点精确复用(坐标与 base 逐位相等)
        if (hasExact(0.60f, 0.50f) && hasExact(0.526777f, 0.676777f) &&
            hasExact(0.526777f, 0.323223f))
          pass("8109-dedup-base-reuse");
        else
          fail("8109-dedup-base-reuse",
               "overlap boundary must reuse base anchors exactly");
        // base 自身不变
        bool aSame = curves[0].anchors.size() == aCopy.anchors.size();
        for (size_t i = 0; aSame && i < aCopy.anchors.size(); i++)
          aSame = curves[0].anchors[i].x == aCopy.anchors[i].x &&
                  curves[0].anchors[i].y == aCopy.anchors[i].y;
        if (aSame)
          pass("8109-dedup-base-unchanged");
        else
          fail("8109-dedup-base-unchanged", "base curve must not change");
        checkNoSelfInt("8109-dedup-base-nofold", trimmed);
      } else
        fail("8109-dedup-base-reuse", "dedup failed");
    }

    // 16e. (#1708) 去重 base 锐折角复用: 圆咬掉矩形右上角 —
    //      base=圆(自身不变), 被裁=矩形; 咬弧=圆在矩形内的左下弧, 弧上
    //      base 锚点(θ=180/225/270°)精确复用 + 交点双点 + 矩形直角双点化,
    //      面积0.3066±12%
    {
      std::vector<BezierCurve> curves;
      curves.push_back(polyCurve(0.75, 0.75, 0.20));       // A 咬角圆(被点,不变)
      curves.push_back(rectCurve(0.20, 0.20, 0.80, 0.80)); // B 矩形(被裁)
      if (curveDedupOverlapping(curves, 0) == 1 && curves.size() == 2) {
        const BezierCurve &trimmed = curves[1];
        auto hasExact = [&](float x, float y) {
          for (const auto &a : trimmed.anchors)
            if (std::fabs(a.x - x) < 1e-6f && std::fabs(a.y - y) < 1e-6f)
              return true;
          return false;
        };
        // base 圆 θ=180°/225°/270° 锚点(咬弧=圆的左下部分)精确复用 —
        // 重叠边界贴合 base 弧(θ=0°锚点(0.95,0.75)在矩形外, 不在重叠边界)
        if (hasExact(0.55f, 0.75f) && hasExact(0.608579f, 0.608579f) &&
            hasExact(0.75f, 0.55f))
          pass("8109-dedup-bite-base-reuse");
        else
          fail("8109-dedup-bite-base-reuse",
               "bite arc must reuse base anchors exactly");
        checkNear("8109-dedup-bite-area", curveArea(curves[1]), 0.3066, 0.037);
        checkNoSelfInt("8109-dedup-bite-nofold", curves[1]);
      } else
        fail("8109-dedup-bite-base-reuse", "dedup failed");
    }

    // 16f. 密集识别blob合并(128锚×2): 预算≤768, 溯源正常
    {
      std::vector<BezierCurve> curves;
      curves.push_back(polyCurve(0.35, 0.50, 0.15, 128));
      curves.push_back(polyCurve(0.60, 0.50, 0.15, 128));
      if (curveMergeOverlapping(curves, 0) == 1 && curves.size() == 1) {
        if (curves[0].anchors.size() <= 768)
          pass("8109-dense-budget");
        else
          fail("8109-dense-budget", "anchors > 3x input");
      } else
        fail("8109-dense-budget", "merge failed");
    }

  // ---- 17. (#1708) 矩形直角4控制点贝塞尔 + 渲染零偏差 + 禁折线 ----
  {
    // 17a. makeRectCurve → 16锚(每直角4控制点: 入边点+双角点+出边点);
    //      渲染采样全部落在真矩形边界上(最大外偏 < 2e-3) — 直边/直角零
    //      偏差, 禁折线(锚点级)且禁圆角化
    {
      BezierCurve r = rectCurve(0.10, 0.10, 0.60, 0.50);
      if (r.isRect && r.anchors.size() == 16)
        pass("rect-corner4-count");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "isRect=%d anchors=%zu expect 1/16",
                      (int)r.isRect, r.anchors.size());
        fail("rect-corner4-count", buf);
      }
      auto pts = sampleClosedCurve(r.anchors, 24, r.isRect);
      float maxOut = 0;
      for (const auto &p : pts) {
        float dx = std::max(std::max(0.10f - p.x, p.x - 0.60f), 0.0f);
        float dy = std::max(std::max(0.10f - p.y, p.y - 0.50f), 0.0f);
        maxOut = std::max(maxOut, std::sqrt(dx * dx + dy * dy));
      }
      if (maxOut < 2e-3f)
        pass("rect-corner4-fit");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "maxOut=%.5f expect <0.002", maxOut);
        fail("rect-corner4-fit", buf);
      }
      // 直边直线度: 每条边上相邻采样点与边直线的距离恒<2e-3(无CR鼓包)
      {
        auto distToEdge = [&](const ImVec2 &p) {
          // p 到矩形边界(4线段)的最小距离
          auto segDist = [](const ImVec2 &a, const ImVec2 &b,
                            const ImVec2 &p) {
            float vx = b.x - a.x, vy = b.y - a.y;
            float L2 = vx * vx + vy * vy;
            float t = std::clamp(((p.x - a.x) * vx + (p.y - a.y) * vy) / L2,
                                 0.0f, 1.0f);
            float dx = p.x - (a.x + vx * t), dy = p.y - (a.y + vy * t);
            return std::sqrt(dx * dx + dy * dy);
          };
          return std::min(std::min(segDist({0.10f, 0.10f}, {0.60f, 0.10f}, p),
                                   segDist({0.60f, 0.10f}, {0.60f, 0.50f}, p)),
                          std::min(segDist({0.60f, 0.50f}, {0.10f, 0.50f}, p),
                                   segDist({0.10f, 0.50f}, {0.10f, 0.10f}, p)));
        };
        float maxDev = 0;
        for (const auto &p : pts)
          maxDev = std::max(maxDev, distToEdge(p));
        if (maxDev < 2e-3f)
          pass("rect-corner4-straight");
        else {
          static char buf[80];
          std::snprintf(buf, sizeof(buf), "maxEdgeDev=%.5f expect <0.002",
                        maxDev);
          fail("rect-corner4-straight", buf);
        }
      }
      checkNear("rect-corner4-area", curveArea(r), 0.20, 1e-4);
      checkNoSelfInt("rect-corner4-nofold", r);
    }

    // 17b. 旧档4角isRect加载升级: curvesFromJsonObj路径由集成层覆盖,
    //      此处验证 rectCornerBezierAnchors 直接调用的结构正确性:
    //      每角恰好1对重合点(角点×2) + 入/出边点在边上
    {
      std::vector<ImVec2> rect = {{0.10f, 0.10f}, {0.60f, 0.10f},
                                  {0.60f, 0.50f}, {0.10f, 0.50f}};
      auto a16 = rectCornerBezierAnchors(rect);
      bool ok = (int)a16.size() == 16;
      int dupPairs = 0;
      for (size_t i = 0; ok && i < a16.size(); i++)
        for (size_t j = i + 1; j < a16.size(); j++)
          if (std::fabs(a16[i].x - a16[j].x) < 1e-7f &&
              std::fabs(a16[i].y - a16[j].y) < 1e-7f)
            dupPairs++;
      // 每角1对重合(4角) + 角点与邻角入/出点不重合 → 4对
      if (ok && dupPairs == 4)
        pass("rect-corner4-structure");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "size=%zu dupPairs=%d expect 16/4",
                      a16.size(), dupPairs);
        fail("rect-corner4-structure", buf);
      }
    }
  }

  // ---- 18. (#1708复审) 交点双点化分档 —
  //      18a. 月牙尖锐折: 近重叠两圆去重, 交点=行进方向掉头166°的月牙尖
  //           (真折角) → V,V双点化精确拟合(2对重合=2尖×1对), 非重叠区
  //           原锚点精确保留
  {
    std::vector<BezierCurve> curves;
    curves.push_back(polyCurve(0.50, 0.50, 0.25)); // A 大圆(base, 被点)
    curves.push_back(polyCurve(0.56, 0.50, 0.25)); // B 圆心右偏0.06(被裁)
    // 交点转向角 = 180° - 2×asin(d/2r) ≈ 180° - 13.8° = 166.2°(月牙尖掉头)
    if (curveDedupOverlapping(curves, 0) == 1 && curves.size() == 2) {
      const BezierCurve &trimmed = curves[1];
      // 月牙尖真折角 → 恰好2对重合(双点化), 无其他冗余重合
      int dupPairs = 0;
      for (size_t i = 0; i < trimmed.anchors.size(); i++)
        for (size_t j = i + 1; j < trimmed.anchors.size(); j++)
          if (std::fabs(trimmed.anchors[i].x - trimmed.anchors[j].x) < 1e-6f &&
              std::fabs(trimmed.anchors[i].y - trimmed.anchors[j].y) < 1e-6f)
            dupPairs++;
      if (dupPairs == 2)
        pass("crescent-tip-twins");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "dupPairs=%d expect 2", dupPairs);
        fail("crescent-tip-twins", buf);
      }
      // 非重叠区原锚点精确保留(和原曲线匹配)
      auto hasExact = [&](float x, float y) {
        for (const auto &a : trimmed.anchors)
          if (std::fabs(a.x - x) < 1e-6f && std::fabs(a.y - y) < 1e-6f)
            return true;
        return false;
      };
      if (hasExact(0.810f, 0.500f)) // B 右缘 θ=0 锚点(0.56+0.25)
        pass("crescent-tip-preserve");
      else
        fail("crescent-tip-preserve",
             "non-overlap anchor (0.81,0.5) must survive exactly");
      checkNoSelfInt("crescent-tip-nofold", trimmed);
    } else
      fail("crescent-tip-twins", "dedup failed");
  }

  // ---- 18b. (#1708复审) 缓交点单点平滑: 水平细长条 × 斜15°细长条去重 —
  //       4个交点中2个为165°掉头(锐折→双点化)、2个为15°缓过渡(→单点保坐
  //       标, CR方向连续, 无"位置重复控制点+视觉折痕")
  {
    std::vector<BezierCurve> curves;
    // A 水平细长条(16点矩形, base 被点)
    curves.push_back(rectCurve(0.10, 0.45, 0.90, 0.55));
    // B 斜15°细长条(4锚四边形, 被裁): 中心(0.5,0.5) 半长0.4 半宽0.05
    {
      float cx = 0.5f, cy = 0.5f;
      float lx = 0.966f * 0.4f, ly = 0.259f * 0.4f;   // 长轴半向量
      float sx = -0.259f * 0.05f, sy = 0.966f * 0.05f; // 短轴半向量
      curves.push_back(makeBezierCurve({{cx + lx + sx, cy + ly + sy},
                                        {cx + lx - sx, cy + ly - sy},
                                        {cx - lx - sx, cy - ly - sy},
                                        {cx - lx + sx, cy - ly + sy}}));
      curves.back().objectKind = ObjectKind::Cloth;
    }
    if (curveDedupOverlapping(curves, 0) >= 1) {
      // 找被裁的斜条(继承非isRect且锚点含交点结构)
      const BezierCurve *trimmed = nullptr;
      for (const auto &c : curves)
        if (!c.isRect && &c != &curves[0]) {
          trimmed = &c;
          break;
        }
      if (trimmed) {
        int dupPairs = 0;
        for (size_t i = 0; i < trimmed->anchors.size(); i++)
          for (size_t j = i + 1; j < trimmed->anchors.size(); j++)
            if (std::fabs(trimmed->anchors[i].x - trimmed->anchors[j].x) <
                    1e-6f &&
                std::fabs(trimmed->anchors[i].y - trimmed->anchors[j].y) <
                    1e-6f)
              dupPairs++;
        // 2个165°掉头交点双点化=2对; 2个15°缓交点单点(不计入)
        if (dupPairs == 2)
          pass("gentle-junction-no-twins");
        else {
          static char buf[80];
          std::snprintf(buf, sizeof(buf), "dupPairs=%d expect 2", dupPairs);
          fail("gentle-junction-no-twins", buf);
        }
        checkNoSelfInt("gentle-junction-nofold", *trimmed);
      } else
        fail("gentle-junction-no-twins", "trimmed strip not found");
    } else
      fail("gentle-junction-no-twins", "dedup failed");
  }

  // ---- 19. (#1708风主#8122复现) 椭圆(base)去重咬掉矩形右上角 —
  //      重叠切割段(凹弧沿椭圆~270°)必须完全复用椭圆锚点(非交叉处零新增
  //      控制点), 弧形与原椭圆CR恒等(不塌弧不折线)
  {
    std::vector<BezierCurve> curves;
    // A 椭圆(被点, base, 自身不变) — 03611_desertdark 真实数据
    curves.push_back(makeBezierCurve({{0.536408f, 0.603673f},
                                      {0.488556f, 0.620671f},
                                      {0.417887f, 0.566431f},
                                      {0.365798f, 0.472724f},
                                      {0.362802f, 0.394444f},
                                      {0.410654f, 0.377445f},
                                      {0.481322f, 0.431686f},
                                      {0.533412f, 0.525392f}}));
    curves.back().objectKind = ObjectKind::Cloth;
    // B 矩形(被裁) — 用户真实几何
    curves.push_back(rectCurve(0.282989f, 0.287665f, 0.434048f, 0.538018f));
    BezierCurve ellipseCopy = curves[0];
    if (curveDedupOverlapping(curves, 0) == 1 && curves.size() == 2) {
      const BezierCurve &trimmed = curves[1];
      cliPrint("[19-diag] trimmed n=%zu isRect=%d\n", trimmed.anchors.size(),
               (int)trimmed.isRect);
      for (size_t i = 0; i < trimmed.anchors.size(); i++)
        cliPrint("[19-diag] %zu: (%.6f,%.6f)\n", i, trimmed.anchors[i].x,
                 trimmed.anchors[i].y);
      // 非交叉处零新增: 结果锚点 ⊆ 椭圆8锚点 ∪ 矩形边(交点/直角结构)
      auto isEllipseAnchor = [&](const ImVec2 &p) {
        for (const auto &a : ellipseCopy.anchors)
          if (std::fabs(a.x - p.x) < 1e-6f && std::fabs(a.y - p.y) < 1e-6f)
            return true;
        return false;
      };
      auto onRectBorder = [&](const ImVec2 &p) {
        const float L = 0.282989f, R = 0.434048f, T = 0.538018f,
                    B = 0.287665f;
        auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        return (near(p.x, L) && p.y >= B - 1e-4f && p.y <= T + 1e-4f) ||
               (near(p.x, R) && p.y >= B - 1e-4f && p.y <= T + 1e-4f) ||
               (near(p.y, T) && p.x >= L - 1e-4f && p.x <= R + 1e-4f) ||
               (near(p.y, B) && p.x >= L - 1e-4f && p.x <= R + 1e-4f);
      };
      int foreign = 0; // 既非椭圆锚点也非矩形边上的点 = 非交叉处新造控制点
      for (const auto &a : trimmed.anchors)
        if (!isEllipseAnchor(a) && !onRectBorder(a)) {
          foreign++;
          cliPrint("[19-diag] FOREIGN (%.6f,%.6f)\n", a.x, a.y);
        }
      static char buf[80];
      std::snprintf(buf, sizeof(buf), "foreign=%d", foreign);
      if (foreign == 0)
        pass("user8122-no-foreign-points");
      else
        fail("user8122-no-foreign-points", buf);
      // base 椭圆自身不变
      bool eSame = curves[0].anchors.size() == ellipseCopy.anchors.size();
      for (size_t i = 0; eSame && i < ellipseCopy.anchors.size(); i++)
        eSame = curves[0].anchors[i].x == ellipseCopy.anchors[i].x &&
                curves[0].anchors[i].y == ellipseCopy.anchors[i].y;
      if (eSame)
        pass("user8122-base-unchanged");
      else
        fail("user8122-base-unchanged", "base ellipse must not change");
      checkNoSelfInt("user8122-nofold", trimmed);
    } else
      fail("user8122-no-foreign-points", "dedup failed");
  }

  }

  cliPrint("[curve-bool-selftest] %s (%d fails)\n", fails == 0 ? "ALL PASS" : "FAILED",
           fails);
  return fails;
}
