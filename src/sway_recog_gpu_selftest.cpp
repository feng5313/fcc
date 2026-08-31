// ============================================================================
// sway_recog_gpu_selftest.cpp — #1694 v13 贝塞尔直算识别离线自测
//                              (--sway-recog-selftest)
//
// 无窗口 / 无 D3D / 无像素分析 — 合成【线框采样多边形】夹具 (模拟用户画的
//   Catmull-Rom 闭合采样输出) → recognize() → 数值断言:
//
//   风主核心规则: 线框有多少个上部凸起 → 就输出多少个树冠/草丛/草叶!
//
//   树线框1: 3 个尖峰 (直线斜坡) → 3 三角冠 (PT_Pine) + 3 树干
//   树线框2: 1 个圆弧峰           → 1 椭圆冠 (PT_Broadleaf) + 1 树干
//   草线框:  2 尖峰丛 + 1 圆弧丛 + 1 窄条叶 → 2 tuft-tri + 1 tuft-arc + 1 blade
//
// 断言: 实体数 == 凸起数 / 类型 / 几何 (峰x=中线, 底=线框底, 叶半宽) /
//       bez 非空 / JSON 导出。返回失败数 (0=全通过)
// ============================================================================

#include "selftest_runner.h"
#include "sway_recog_gpu.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_fails = 0;

void check(bool cond, const char* what) {
    if (!cond) {
        printf("  [FAIL] %s\n", what);
        fflush(stdout);
        g_fails++;
    }
}

/// 折线段 → 密集采样多边形 (每段 n 点, 模拟 Catmull-Rom 采样密度)
void densify(std::vector<swayrecog::Vec2>& poly, const swayrecog::Vec2* pts,
             int n, int perSeg = 24) {
    for (int i = 0; i + 1 < n; i++)
        for (int k = 0; k < perSeg; k++) {
            float t = (float)k / perSeg;
            poly.push_back({pts[i].x + (pts[i + 1].x - pts[i].x) * t,
                            pts[i].y + (pts[i + 1].y - pts[i].y) * t});
        }
    poly.push_back(pts[n - 1]);
}

} // namespace

int swayRecogGpuSelftestMain(const std::string &) {
    printf("=== sway_recog v13 selftest (pure bezier) ===\n");
    fflush(stdout);

    std::vector<std::vector<swayrecog::Vec2>> fPolys, gPolys;

    // ── 树线框1: 3 尖峰针叶树带 (顶缘锯齿 + 底边 0.80, 闭合) ──
    {
        std::vector<swayrecog::Vec2> poly;
        const swayrecog::Vec2 top[] = {
            {0.05f, 0.60f}, {0.15f, 0.40f}, {0.25f, 0.60f},
            {0.35f, 0.42f}, {0.45f, 0.60f}, {0.55f, 0.38f}, {0.65f, 0.60f}};
        densify(poly, top, 7);
        const swayrecog::Vec2 bot12[] = {{0.65f, 0.80f}, {0.05f, 0.80f}};
        densify(poly, bot12, 2, 64);
        poly.push_back(poly.front());   // 闭合
        fPolys.push_back(std::move(poly));
    }
    // ── 树线框2: 1 圆弧峰阔叶树 (半圆顶 + 底边, 闭合) ──
    {
        std::vector<swayrecog::Vec2> poly;
        for (int i = 0; i <= 48; i++) {
            float a = 3.14159265f * float(i) / 48.0f;
            poly.push_back({0.80f - 0.10f * cosf(a),
                            0.60f - 0.12f * sinf(a)});
        }
        const swayrecog::Vec2 arcBot[] = {{0.90f, 0.60f}, {0.90f, 0.80f},
                                          {0.70f, 0.80f}, {0.70f, 0.60f}};
        densify(poly, arcBot, 4, 32);
        poly.push_back(poly.front());
        fPolys.push_back(std::move(poly));
    }
    // ── 草线框: 2 尖丛 + 1 圆丛 + 1 窄条叶 (贴地 0.80) ──
    {
        std::vector<swayrecog::Vec2> poly;
        const swayrecog::Vec2 top[] = {
            {0.05f, 0.78f}, {0.09f, 0.55f}, {0.13f, 0.78f},    // 尖丛1
            {0.20f, 0.78f}, {0.24f, 0.58f}, {0.28f, 0.78f},    // 尖丛2
            {0.366f, 0.78f}, {0.370f, 0.52f}, {0.374f, 0.78f}, // 窄叶 (脚距0.008)
            {0.46f, 0.78f}};                                    // 弧丛起点
        densify(poly, top, 10);
        for (int i = 0; i <= 32; i++) {          // 圆弧丛 (半圆顶)
            float a = 3.14159265f * float(i) / 32.0f;
            poly.push_back({0.54f - 0.05f * cosf(a),
                            0.78f - 0.14f * sinf(a)});
        }
        const swayrecog::Vec2 bot2[] = {{0.59f, 0.80f}, {0.05f, 0.80f}};
        densify(poly, bot2, 2, 96);
        poly.push_back(poly.front());
        gPolys.push_back(std::move(poly));
    }

    // ── 识别 ──
    swayrecog::Result res;
    swayrecog::RecogParams rp;   // 默认: minDepth=0.006/bladeAspect=0.35/...
    bool ok = swayrecog::recognize(fPolys, gPolys, res, rp);
    check(ok, "recognize ok");

    // ── 风主核心规则: 凸起数 == 实体数 ──
    check(res.segTotal == 8, "segTotal == 8 (凸起数)");
    check(res.entities.size() == 8, "entities == 8 (一一对应)");

    // ── 树断言 ──
    int nPine = 0, nBroad = 0, nTrunk = 0, nCrownPine = 0, nCrownEll = 0;
    for (const auto& E : res.entities) {
        if (!E.isForest) continue;
        if (E.type == swayrecog::PT_Pine) nPine++;
        if (E.type == swayrecog::PT_Broadleaf) nBroad++;
    }
    check(nPine == 3, "tree pine-tri x3");
    check(nBroad == 1, "tree broadleaf-ell x1");

    // 树干显示曲线 (风主 #1694 03:36 指令恢复: 绿色树冠和黄色树干都要
    //    显示 — v26 曾删, 现每树 1 条 CK_Trunk 黄色竖线 = trunkX 支点轴);
    //    断言: 树干数 == 森林树冠数 (每树恰好 1 干 1 冠)
    {
        int nTrk = 0, nFCrown = 0;
        for (const auto& C : res.curves) {
            if (C.kind == swayrecog::CK_Trunk) {
                nTrk++;
                // 干线: 竖直线 (x0==x1), 单段
                check(!C.bez.empty(), "trunk has bez");
                if (!C.bez.empty()) {
                    const auto& B = C.bez.front();
                    check(fabsf(B.x0 - B.x1) < 1e-6f, "trunk vertical");
                }
            }
            if (C.kind == swayrecog::CK_Crown && C.isForest) nFCrown++;
        }
        check(nTrk == nFCrown && nTrk > 0,
              "trunk display restored: 1 per tree (#1694)");
    }

    for (const auto& C : res.curves) {
        if (C.kind != swayrecog::CK_Crown) continue;
        check(C.isForest && C.closed && !C.bez.empty(), "crown closed bez");
        if (C.species == swayrecog::PT_Pine) {
            nCrownPine++;
            check(C.u.size() == 3, "tri crown 3 pts");
            // 风主 #1694(04:12): 冠底 = 凸起自身基线 baseV (植株真实大小,
            //   不再延伸到线框底 — 山坡类线框产生与植株脱节的巨三角形)。
            //   断言: 冠底 ∈ (峰点, 线框底 0.80], 两侧底边等高 (对称)
            if (C.v.size() >= 3) {
                check(C.v[0] > C.v[1] + 1e-4f && C.v[0] <= 0.805f,
                      "tri crown bottom = bump baseline");
                check(C.v[2] > C.v[1] + 1e-4f && C.v[2] <= 0.805f,
                      "tri crown bottom2 = bump baseline");
                check(fabsf(C.v[0] - C.v[2]) < 1e-4f,
                      "tri crown symmetric baseline");
            }
        } else {
            nCrownEll++;
            check(C.u.size() >= 12, "ell crown closed pts");
            // 椭圆冠底 = 凸起基线 baseV (≤ 线框底), 且中心在冠内
            float vMax = -1e9f;
            for (float v : C.v) vMax = (std::max)(vMax, v);
            check(vMax > 0.55f && vMax <= 0.805f,
                  "ell crown bottom = bump baseline");
        }
    }
    check(nCrownPine == 3, "tri crowns x3");
    check(nCrownEll == 1, "ell crown x1");

    // 树干轴对齐树冠中心 (风主 #1694: 峰点x在斜凸起时歪, 轴=冠中心)
    for (const auto& E : res.entities) {
        if (!E.isForest) continue;
        bool aligned = false;
        for (const auto& C : res.curves) {
            if (C.kind != swayrecog::CK_Crown || !C.isForest) continue;
            if (C.species != E.type || C.u.empty()) continue;
            float a = 1e9f, b = -1e9f;
            for (float u : C.u) {
                a = (std::min)(a, u);
                b = (std::max)(b, u);
            }
            if (E.trunkX < a - 1e-4f || E.trunkX > b + 1e-4f)
                continue; // 不是这棵树的冠
            if (C.species == swayrecog::PT_Pine && C.u.size() == 3)
                aligned = fabsf(E.trunkX - 0.5f * (C.u[0] + C.u[2])) < 1e-4f;
            else
                aligned = true; // 椭圆: 中心即轴
            break;
        }
        check(aligned, "trunk axis at crown center (#1694)");
    }

    // 峰 x = 树干中线 (3 尖峰: 0.15/0.35/0.55)
    std::vector<float> expectX = {0.15f, 0.35f, 0.55f, 0.80f};
    std::vector<bool> hit(4, false);
    for (const auto& E : res.entities) {
        if (!E.isForest) continue;
        for (size_t i = 0; i < expectX.size(); i++) {
            if (fabsf(E.trunkX - expectX[i]) < 0.01f) hit[i] = true;
        }
    }
    for (size_t i = 0; i < expectX.size(); i++)
        check(hit[i], "trunk x at peak x");

    // ── 草断言 (#8237 终版) ──
    int nTuftTri = 0, nTuftArc = 0, nBlade = 0;
    for (const auto& E : res.entities) {
        if (E.isForest) continue;
        if (E.type == swayrecog::PT_GrassTuftTri) nTuftTri++;
        if (E.type == swayrecog::PT_GrassTuftArc) nTuftArc++;
        if (E.type == swayrecog::PT_GrassBlade) nBlade++;
    }
    check(nTuftTri == 2, "tuft-tri ent x2");
    check(nTuftArc == 1, "tuft-arc ent x1");
    check(nBlade == 1, "blade ent x1");

    // 每条草线框 = 1 条纯绿封闭贝塞尔轮廓曲线 + 每波谷 1 条茎线 (#8238)
    int nGrassOutline = 0, nStem = 0;
    for (const auto& C : res.curves) {
        if (C.isForest) continue;
        if (C.kind != swayrecog::CK_Tuft && C.kind != swayrecog::CK_Blade)
            continue;
        if (C.kind == swayrecog::CK_Blade && !C.closed) {
            // 波谷茎线: 开放贝塞尔, 从谷点平滑弯曲到线框底
            nStem++;
            check(!C.bez.empty(), "stem bez (#8238)");
            float vMax = -1e9f;
            for (float v : C.v) vMax = (std::max)(vMax, v);
            check(vMax <= 0.805f, "stem bottom within frame");
            continue;
        }
        check(C.closed && !C.bez.empty(), "grass outline closed bez (#8238)");
        float vMin = 1e9f, vMax = -1e9f;
        for (float v : C.v) {
            vMin = (std::min)(vMin, v);
            vMax = (std::max)(vMax, v);
        }
        check(fabsf(vMax - 0.80f) < 0.005f, "outline bottom = frame bottom");
        check(vMin < 0.70f, "outline tips follow peaks");  // 弧丛峰0.64
        nGrassOutline++;
    }
    check(nGrassOutline == 1, "grass outline x1 (per wireframe)");
    // 夹具: 4 凸起 → 3 谷 → 3 条茎线
    check(nStem == 3, "valley stem x3 (#8238)");

    for (const auto& E : res.entities) {
        if (E.isForest) continue;
        check(fabsf(E.rootY - 0.80f) < 0.005f, "grass root = frame bottom");
    }

    // ── 物理数据禁重叠 (#8232): 树冠水平投影两两不重叠; 草叶形相邻
    //    共享谷边界 (包围盒允许相邻) → 树冠断言保留 ──
    auto xspan = [](const swayrecog::Curve& C, float& a, float& b) {
        a = 1e9f; b = -1e9f;
        for (float u : C.u) { a = (std::min)(a, u); b = (std::max)(b, u); }
    };
    std::vector<const swayrecog::Curve*> crownC;
    for (const auto& C : res.curves) {
        if (C.bez.empty() || C.u.empty()) continue;
        if (C.isForest && C.kind == swayrecog::CK_Crown) crownC.push_back(&C);
    }
    auto noOverlap = [&](const std::vector<const swayrecog::Curve*>& v,
                         const char* what) {
        for (size_t i = 0; i < v.size(); i++)
            for (size_t j = i + 1; j < v.size(); j++) {
                float a0, a1, b0, b1;
                xspan(*v[i], a0, a1);
                xspan(*v[j], b0, b1);
                check((std::min)(a1, b1) - (std::max)(a0, b0) <= 1e-4f, what);
            }
    };
    noOverlap(crownC, "crowns x-no-overlap (#8232)");

    // ── 边界: 空 input ──
    {
        swayrecog::Result r2;
        check(swayrecog::recognize({}, {}, r2, rp), "empty ok");
        check(r2.entities.empty(), "empty -> zero entities");
    }

    // ── 风主 #1694: 线框重叠/嵌套 — 每条线框分别识别分别摆动 ──
    {
        swayrecog::Result r3;
        // 两条部分重叠的草线框: A x[0.05,0.45] 与 B x[0.35,0.75]
        // (重叠带 x[0.35,0.45]) — 各自独立分割凸起/实体
        std::vector<std::vector<swayrecog::Vec2>> g2;
        auto addTufts = [&](const swayrecog::Vec2* top, int nTop) {
            std::vector<swayrecog::Vec2> p;
            densify(p, top, nTop);
            float xLast = top[nTop - 1].x;
            const swayrecog::Vec2 bot[] = {{xLast, 0.80f},
                                           {top[0].x, 0.80f}};
            densify(p, bot, 2, 48);
            p.push_back(p.front());
            g2.push_back(std::move(p));
        };
        // 两条部分重叠的锯齿草线框 (重叠带 x[0.38,0.42]) — 各自独立
        // 分割凸起/实体, 分别摆动 (风主 #1694: 允许线框重叠/嵌套)
        const swayrecog::Vec2 tuftsA[] = {
            {0.05f, 0.78f}, {0.15f, 0.55f}, {0.24f, 0.78f},
            {0.32f, 0.58f}, {0.42f, 0.78f}};
        const swayrecog::Vec2 tuftsB[] = {
            {0.38f, 0.78f}, {0.50f, 0.52f}, {0.58f, 0.78f},
            {0.66f, 0.56f}, {0.78f, 0.78f}};
        addTufts(tuftsA, 5);
        addTufts(tuftsB, 5);
        check(swayrecog::recognize({}, g2, r3, rp), "overlap recognize ok");
        check(r3.segTotal >= 2, "overlap: both wireframes segmented");
        check((int)r3.entities.size() >= 2,
              "overlap: entities from both wireframes");
        // 两线框的实体 x 范围各自覆盖本框 (分别摆动, 无跨框吞并)
        float xmin = 1e9f, xmax = -1e9f;
        for (const auto& E : r3.entities) {
            xmin = (std::min)(xmin, E.cx);
            xmax = (std::max)(xmax, E.cx);
        }
        check(xmin < 0.45f && xmax > 0.35f,
              "overlap: entities span both regions");
    }

    // ── JSON 导出 ──
    check(swayrecog::exportJson(res, "synthetic",
                                "temp\\sway_recog_selftest.json"),
          "json export");

    printf("=== sway_recog v13 selftest: %s (%d fails) ===\n",
           g_fails == 0 ? "PASS" : "FAIL", g_fails);
    fflush(stdout);
    return g_fails;
}
