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
      // 锚点总数: 保留原锚点14 + 2交点 + 交点保护点≤4 ≈ 20;
      // 旧版(#1702b)对45°跨角原锚点无差别插保护点 → 30+
      if (m.anchors.size() <= 22)
        pass("merge-circle-anchors-few");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "anchors=%zu expect <=22",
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
      // 锚点总数: 5原锚点+2交点+交点保护点≤4 ≈ 11;
      // 旧版对45°跨角原锚点无差别插保护点 → 17+
      if (trimmed.anchors.size() <= 12)
        pass("dedup-circle-anchors-few");
      else {
        static char buf[80];
        std::snprintf(buf, sizeof(buf), "anchors=%zu expect <=12",
                      trimmed.anchors.size());
        fail("dedup-circle-anchors-few", buf);
      }
      // (#1708) 整条曲线无污染验证: 远离交叉处的渲染采样必须与原线框一致 —
      // Catmull-Rom 每段由4邻域锚点决定 → 交点只影响其±2段(过渡区):
      //   污染段=段1→2/2→J1/J1→J2/J2→6/6→7; 干净段=段7→0/段0→1
      // 干净段的 Hermite 参数 (锚点7,0,1,2) 裁剪前后完全相同 → 采样逐点
      // 相等(容差1e-10, 环方向反转的浮点对称误差~1e-7可忽略)
      {
        auto newPts = sampleClosedCurve(trimmed.anchors, 24, trimmed.isRect);
        auto oldPts = sampleClosedCurve(bCopy.anchors, 24, bCopy.isRect);
        int miss = 0;
        float maxDiff = 0.0f;
        for (int sgi : {7, 0})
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
                        "%d/48 far samples differ, maxDiff=%.2e", miss, maxDiff);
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


  cliPrint("[curve-bool-selftest] %s (%d fails)\n", fails == 0 ? "ALL PASS" : "FAILED",
           fails);
  return fails;
}
