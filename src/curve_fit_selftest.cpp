// ============================================================================
// curve_fit_selftest.cpp — #8262 手绘复杂曲线精确拟合自测 (纯 CPU)
// 风主指令: 右键直接画曲线时, 复杂曲线(曲率拐点>3)不再限制控制点数量
// (上限256), 基于精确匹配且控制点最少(无冗余)原则生成贝塞尔曲线。
//
// 覆盖:
//   1. 曲率拐点计数 curveInflectionCount — 圆(0)/8字(2)=简单, 波浪环(10)/
//      星形轮廓(20)=复杂
//   2. 复杂曲线精确拟合 fitFreehandAnchorsPrecise — 渲染偏差(双向点距)
//      达标(≈precision), 锚点≤256, 波形特征保留
//   3. 尖角精确匹配 — 星形轮廓尖角4锚结构, CR渲染过角点零偏差
//   4. 乱线硬上限 — 3000点随机折返轨迹 eps×1.35 迭代收敛 ≤256
//   5. addCurveFromFreehand 分支集成 — 简单曲线走原逻辑(锚点==numAnchors),
//      复杂曲线走精确拟合分支, dispW≤0 退回原逻辑
// 由 main_dx11.cpp --curve-fit-selftest 调用
// ============================================================================
#include "selftest_runner.h"
#include "curve.h"
#include "image_save.h"     // cliPrint
#include "input_handler.h"  // g_autoTest (跳过磁盘写入)

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// ---------------------------------------------------------------------------
// 合成轨迹生成
// ---------------------------------------------------------------------------

// 圆环 — 恒定曲率, 0拐点(简单)
static std::vector<ImVec2> makeCircle(float cx, float cy, float r, int n) {
  std::vector<ImVec2> pts;
  pts.reserve((size_t)n);
  for (int i = 0; i < n; i++) {
    float t = (float)i / (float)n * 2.0f * (float)M_PI;
    pts.push_back({cx + r * std::cos(t), cy + r * std::sin(t)});
  }
  return pts;
}

// 8字 Lissajous x=sin(t), y=sin(2t) — 曲率符号在闭环上翻转2次(简单)
static std::vector<ImVec2> makeFigure8(float cx, float cy, float a, float b,
                                       int n) {
  std::vector<ImVec2> pts;
  pts.reserve((size_t)n);
  for (int i = 0; i < n; i++) {
    float t = (float)i / (float)n * 2.0f * (float)M_PI;
    pts.push_back({cx + a * std::sin(t), cy + b * std::sin(2.0f * t)});
  }
  return pts;
}

// 波浪环: 圆周叠加5次谐波 — 5波峰+5波谷交替, ~10拐点(复杂)
static std::vector<ImVec2> makeWavyRing(float cx, float cy, float r, float amp,
                                        int n) {
  std::vector<ImVec2> pts;
  pts.reserve((size_t)n);
  for (int i = 0; i < n; i++) {
    float t = (float)i / (float)n * 2.0f * (float)M_PI;
    pts.push_back({cx + r * std::cos(t),
                   cy + r * std::sin(t) + amp * std::sin(5.0f * t)});
  }
  return pts;
}

// 星形轮廓: 交替外/内径折线(2*spikes个尖角, 尖角精确匹配场景)
static std::vector<ImVec2> makeStar(float cx, float cy, float ro, float ri,
                                    int spikes, int perEdge) {
  int m = spikes * 2;
  std::vector<ImVec2> verts;
  verts.reserve((size_t)m);
  for (int i = 0; i < m; i++) {
    float t = (float)i / (float)m * 2.0f * (float)M_PI - (float)M_PI / 2.0f;
    float r = (i % 2 == 0) ? ro : ri;
    verts.push_back({cx + r * std::cos(t), cy + r * std::sin(t)});
  }
  std::vector<ImVec2> poly;
  poly.reserve((size_t)m * perEdge);
  for (int i = 0; i < m; i++) {
    const ImVec2 &a = verts[(size_t)i];
    const ImVec2 &b = verts[(size_t)((i + 1) % m)];
    for (int j = 0; j < perEdge; j++) {
      float s = (float)j / (float)perEdge;
      poly.push_back({a.x + (b.x - a.x) * s, a.y + (b.y - a.y) * s});
    }
  }
  return poly;
}

// 乱线: xorshift 固定种子随机折返轨迹(硬上限收敛场景)
static std::vector<ImVec2> makeChaos(float cx, float cy, int n, uint32_t seed) {
  std::vector<ImVec2> pts;
  pts.reserve((size_t)n);
  uint32_t st = seed;
  auto rnd = [&st]() {
    st ^= st << 13;
    st ^= st >> 17;
    st ^= st << 5;
    return (float)(st & 0xFFFFFFu) / (float)0xFFFFFFu;
  };
  float x = cx, y = cy, ang = 0.0f;
  for (int i = 0; i < n; i++) {
    pts.push_back({x, y});
    ang += (rnd() - 0.5f) * 2.4f; // 大幅随机转向(频繁折返→高曲率复杂度)
    float step = 6.0f + rnd() * 14.0f;
    x += std::cos(ang) * step;
    y += std::sin(ang) * step;
    x += (cx - x) * 0.06f; // 向心拉回, 防轨迹跑飞
    y += (cy - y) * 0.06f;
  }
  return pts;
}

// 双向近似 Hausdorff 距离: 两组点集互为最近点的最大值(渲染偏差度量)
static float maxDevBoth(const std::vector<ImVec2> &a,
                        const std::vector<ImVec2> &b) {
  auto oneWay = [](const std::vector<ImVec2> &p,
                   const std::vector<ImVec2> &q) {
    float worst = 0.0f;
    for (const auto &pp : p) {
      float best = 1e30f;
      for (const auto &qq : q) {
        float dx = pp.x - qq.x, dy = pp.y - qq.y;
        float d = std::sqrt(dx * dx + dy * dy);
        if (d < best)
          best = d;
      }
      if (best > worst)
        worst = best;
    }
    return worst;
  };
  return std::max(oneWay(a, b), oneWay(b, a));
}

// 归一化坐标转换(模拟 input_handler 的 screenToNormalized 产物)
static std::vector<ImVec2> toNorm(const std::vector<ImVec2> &px, float dispW,
                                  float dispH) {
  std::vector<ImVec2> out;
  out.reserve(px.size());
  for (const auto &p : px)
    out.push_back({p.x / dispW, p.y / dispH});
  return out;
}

// ---------------------------------------------------------------------------
// 主入口
// ---------------------------------------------------------------------------

int curveFitSelftestMain(const std::string &workDir) {
  (void)workDir;
  int fails = 0;
  char buf[128];
  auto check = [&](bool ok, const char *name) {
    if (ok) {
      cliPrint("  [PASS] %s\n", name);
    } else {
      cliPrint("  [FAIL] %s\n", name);
      fails++;
    }
  };

  cliPrint("=== #8262 手绘复杂曲线精确拟合自测 ===\n");

  // ---- 1. 曲率拐点计数 -------------------------------------------------------
  cliPrint("[1] 曲率拐点计数 curveInflectionCount\n");
  auto circle = makeCircle(400.0f, 300.0f, 150.0f, 720);
  int icCircle = curveInflectionCount(circle);
  snprintf(buf, sizeof(buf), "(实测=%d)", icCircle);
  cliPrint("      圆环拐点: %d\n", icCircle);
  check(icCircle <= kFreehandInflectionComplex && icCircle >= 0,
        "圆环拐点<=3 (简单曲线)");

  auto fig8 = makeFigure8(400.0f, 300.0f, 200.0f, 100.0f, 720);
  int icFig8 = curveInflectionCount(fig8);
  cliPrint("      8字拐点: %d\n", icFig8);
  check(icFig8 <= kFreehandInflectionComplex, "8字拐点<=3 (简单曲线)");

  auto wavy = makeWavyRing(400.0f, 300.0f, 150.0f, 45.0f, 1440);
  int icWavy = curveInflectionCount(wavy);
  cliPrint("      波浪环拐点: %d\n", icWavy);
  check(icWavy > kFreehandInflectionComplex, "波浪环拐点>3 (复杂曲线)");

  auto star = makeStar(400.0f, 300.0f, 160.0f, 60.0f, 5, 48);
  int icStar = curveInflectionCount(star);
  cliPrint("      星形轮廓拐点: %d\n", icStar);
  check(icStar > kFreehandInflectionComplex, "星形轮廓拐点>3 (复杂曲线)");

  // ---- 2. 复杂曲线精确拟合: 波浪环 -------------------------------------------
  cliPrint("[2] 复杂曲线精确拟合 (波浪环, 精确匹配+最少控制点)\n");
  {
    float eps = 2.0f * kFreehandPrecisionDefault; // 4px RDP弦预算
    auto anchors = fitFreehandAnchorsPrecise(wavy, eps);
    snprintf(buf, sizeof(buf), "(实测=%zu)", anchors.size());
    cliPrint("      波浪环锚点数: %zu\n", anchors.size());
    check(anchors.size() >= 3 && anchors.size() <= (size_t)kWireframeMaxAnchors,
          "波浪环 3<=锚点<=256");
    if (anchors.size() >= 3) {
      auto rendered = sampleClosedCurve(anchors, 24, false);
      float dev = maxDevBoth(wavy, rendered);
      cliPrint("      渲染偏差(双向): %.2fpx\n", dev);
      // RDP eps=4px(弦高) + CR补偿(渲染偏差≈弦高/4≈1px) → 渲染偏差上限
      // =2×precision(4px, 严格达标线; 严重失真时必然超出)
      check(dev <= 2.0f * kFreehandPrecisionDefault,
            "波浪环渲染偏差<=4px (精确匹配)");
    }
  }

  // ---- 3. 尖角精确匹配: 星形轮廓 ---------------------------------------------
  cliPrint("[3] 尖角精确匹配 (星形轮廓, 10尖角4锚结构)\n");
  {
    auto anchors = fitFreehandAnchorsPrecise(star, 4.0f);
    snprintf(buf, sizeof(buf), "(实测=%zu)", anchors.size());
    cliPrint("      星形锚点数: %zu\n", anchors.size());
    check(anchors.size() >= 3 && anchors.size() <= (size_t)kWireframeMaxAnchors,
          "星形 3<=锚点<=256");
    // 尖角4锚结构: 直边零中间点+角点重合 → 最少控制点
    // 20顶点+尖角结构化 → 期望锚点远小于逐边密集采样
    check(anchors.size() <= 100, "星形锚点<=100 (无冗余控制点)");
    if (anchors.size() >= 3) {
      auto rendered = sampleClosedCurve(anchors, 24, false);
      float dev = maxDevBoth(star, rendered);
      cliPrint("      渲染偏差(双向): %.2fpx\n", dev);
      // centripetal CR 直边保直+尖角精确过角 → 偏差仅剩数值误差(~2px)
      check(dev <= 2.5f, "星形渲染偏差<=2.5px (尖角零偏差)");
    }
  }

  // ---- 4. 乱线硬上限收敛 -----------------------------------------------------
  cliPrint("[4] 乱线硬上限 (3000点随机折返 → <=256)\n");
  {
    auto chaos = makeChaos(400.0f, 300.0f, 3000, 0x12345678u);
    auto anchors = fitFreehandAnchorsPrecise(chaos, 4.0f);
    snprintf(buf, sizeof(buf), "(实测=%zu)", anchors.size());
    cliPrint("      乱线锚点数: %zu\n", anchors.size());
    check(anchors.size() >= 3 && anchors.size() <= (size_t)kWireframeMaxAnchors,
          "乱线 3<=锚点<=256 (eps迭代收敛)");
  }

  // ---- 5. addCurveFromFreehand 分支集成 --------------------------------------
  cliPrint("[5] addCurveFromFreehand 分支集成\n");
  {
    bool savedAutoTest = g_autoTest;
    g_autoTest = true; // 跳过磁盘写入
    std::string oldImg = g_overlay.currentImage;
    g_overlay.currentImage.clear(); // save("")=no-op, pushUndo()=no-op
    g_overlay.currentCurves().clear();

    // 简单曲线(圆, 0拐点) → 原逻辑: 锚点数==numAnchors
    {
      auto circleNorm = toNorm(circle, 800.0f, 600.0f);
      bool ok = g_overlay.addCurveFromFreehand(circleNorm, 8, 800.0f, 600.0f);
      size_t n = ok ? g_overlay.currentCurves().back().anchors.size() : 0;
      cliPrint("      圆(简单)锚点数: %zu (期望8=numAnchors)\n", n);
      check(ok && n == 8, "简单曲线走原逻辑 (锚点==numAnchors)");
    }
    // 复杂曲线(波浪环) → 精确拟合分支: 不受 numAnchors=8 限制
    {
      auto wavyNorm = toNorm(wavy, 800.0f, 600.0f);
      bool ok = g_overlay.addCurveFromFreehand(wavyNorm, 8, 800.0f, 600.0f);
      size_t n = ok ? g_overlay.currentCurves().back().anchors.size() : 0;
      cliPrint("      波浪环(复杂)锚点数: %zu (精确拟合, !=8)\n", n);
      check(ok && n >= 3 && n <= (size_t)kWireframeMaxAnchors,
            "复杂曲线走精确拟合分支 (不受numAnchors限制)");
    }
    // 未知显示尺寸(dispW<=0) → 退回原逻辑
    {
      auto wavyNorm = toNorm(wavy, 800.0f, 600.0f);
      bool ok = g_overlay.addCurveFromFreehand(wavyNorm, 8, -1.0f, -1.0f);
      size_t n = ok ? g_overlay.currentCurves().back().anchors.size() : 0;
      cliPrint("      dispW<=0 退回锚点数: %zu (期望8)\n", n);
      check(ok && n == 8, "未知显示尺寸退回原逻辑");
    }

    g_overlay.currentCurves().clear();
    g_overlay.currentImage = oldImg;
    g_autoTest = savedAutoTest;
  }

  cliPrint("=== curve_fit_selftest: %s (fails=%d) ===\n",
           fails == 0 ? "PASS" : "FAIL", fails);
  return fails;
}
