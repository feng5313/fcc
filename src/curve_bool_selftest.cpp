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

#include <cmath>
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
      // L形(非矩形)锚点: 8顶点(6原锚点+2交点) + 拐角保护点(锐利必需)
      if (!m.isRect && m.anchors.size() <= 26)
        pass("merge-L-anchors-few");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "isRect=%d anchors=%zu expect 0/<=26",
                      (int)m.isRect, m.anchors.size());
        fail("merge-L-anchors-few", buf);
      }
      // L形面积 = 0.16+0.25-0.04 = 0.37
      checkNear("merge-L-area", curveArea(m), 0.37, 0.006);
    }
  }

  cliPrint("[curve-bool-selftest] %s (%d fails)\n", fails == 0 ? "ALL PASS" : "FAILED",
           fails);
  return fails;
}
