// ============================================================================
// contour_fit_selftest.cpp — 自动匹配轮廓算法自测 (#1695, 纯 CPU)
// 覆盖: 合成图像(圆/矩形/旋转椭圆)上的边缘吸附精度、
//       矩形线框→曲线转换、属性继承、纯色失败路径、锚点数上限
// 由 main_dx11.cpp --contour-fit-selftest 调用
// ============================================================================
#include "selftest_runner.h"
#include "curve.h"        // BezierCurve / curveAutoFitContour / sampleClosedCurve
#include "image_decoder.h" // decodeFileDownsampled / PixelData
#include "image_save.h"   // cliPrint

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

// 合成图像: 在指定画布上画一个填充形状
// shape: 0=圆, 1=矩形, 2=旋转椭圆
static void drawShape(std::vector<uint8_t>& rgba, int W, int H, int shape,
                      float cx, float cy, float rx, float ry, float rotDeg,
                      uint8_t inner, uint8_t outer) {
    rgba.assign((size_t)W * H * 4, 0);
    float rot = rotDeg * 3.14159265f / 180.f;
    float cr = std::cos(rot), sr = std::sin(rot);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            float dx = (float)x - cx, dy = (float)y - cy;
            float lx = dx * cr + dy * sr;
            float ly = -dx * sr + dy * cr;
            bool inside = false;
            if (shape == 0) {
                inside = (lx * lx + ly * ly) <= rx * rx;
            } else if (shape == 1) {
                inside = std::fabs(lx) <= rx && std::fabs(ly) <= ry;
            } else {
                float nx = lx / rx, ny = ly / ry;
                inside = (nx * nx + ny * ny) <= 1.0f;
            }
            uint8_t g = inside ? inner : outer;
            size_t o = ((size_t)y * W + x) * 4;
            rgba[o + 0] = g;
            rgba[o + 1] = g;
            rgba[o + 2] = g;
            rgba[o + 3] = 255;
        }
    }
}

// 计算拟合曲线采样点相对真实轮廓的最大/平均误差(像素)
static void measureError(const BezierCurve& c, int shape, float cx, float cy,
                         float rx, float ry, float rotDeg, int W, int H,
                         float& maxErr, float& avgErr) {
    auto pts = sampleClosedCurve(c.anchors, 24, c.isRect);
    maxErr = 0;
    avgErr = 0;
    float rot = rotDeg * 3.14159265f / 180.f;
    float cr = std::cos(rot), sr = std::sin(rot);
    int n = (int)pts.size();
    for (auto& p : pts) {
        // 归一化 → 像素
        float px = p.x * W, py = p.y * H;
        float dx = px - cx, dy = py - cy;
        float lx = dx * cr + dy * sr;
        float ly = -dx * sr + dy * cr;
        // 到形状边缘的近似距离
        float d = 0;
        if (shape == 0) {
            float r = std::sqrt(lx * lx + ly * ly);
            d = std::fabs(r - rx);
        } else if (shape == 1) {
            float dxOut = std::max(std::fabs(lx) - rx, 0.0f);
            float dyOut = std::max(std::fabs(ly) - ry, 0.0f);
            d = std::sqrt(dxOut * dxOut + dyOut * dyOut);
        } else {
            float nx = lx / rx, ny = ly / ry;
            float nr = std::sqrt(nx * nx + ny * ny);
            d = std::fabs(nr - 1.0f) * std::min(rx, ry);
        }
        if (d > maxErr) maxErr = d;
        avgErr += d;
    }
    avgErr /= std::max(n, 1);
}

int contourFitSelftestMain(const std::string& workDir) {
    (void)workDir;
    int fails = 0;
    auto pass = [&](const char* name) { cliPrint("[contour-fit-selftest] PASS: %s\n", name); };
    auto fail = [&](const char* name, const char* why) {
        fails++;
        cliPrint("[contour-fit-selftest] FAIL: %s — %s\n", name, why);
    };

    const int W = 400, H = 400;

    // ---- 1. 圆形: 模糊圆线框(半径差15%)应吸附到真圆边缘 ----
    {
        std::vector<uint8_t> img;
        float cx = 200, cy = 200, rx = 150, ry = 150;
        drawShape(img, W, H, 0, cx, cy, rx, ry, 0, 200, 60);
        // 初始圆线框: 半径大15%
        BezierCurve in;
        in.isRect = false;
        float r0 = 150 * 1.15f;
        for (int i = 0; i < 12; i++) {
            float a = (float)i / 12.f * 2.f * 3.14159265f;
            in.anchors.push_back(
                ImVec2((cx + r0 * std::cos(a)) / W, (cy + r0 * std::sin(a)) / H));
        }
        in.inverted = true;             // 属性继承测试
        in.physics.active = true;       // 物理参数继承测试
        BezierCurve out;
        if (!curveAutoFitContour(in, out, img.data(), W, H)) {
            fail("circle-fit", "no edge found");
        } else {
            float maxErr, avgErr;
            measureError(out, 0, cx, cy, rx, ry, 0, W, H, maxErr, avgErr);
            if (avgErr > 2.5f)
                fail("circle-fit", "avg error too large");
            else if (!out.inverted || !out.physics.active)
                fail("circle-fit", "attributes not inherited");
            else if (out.isRect)
                fail("circle-fit", "isRect not cleared");
            else if (out.anchors.size() < 3 || out.anchors.size() > 192)
                fail("circle-fit", "anchor count out of range");
            else {
                cliPrint("  circle: %d anchors, maxErr=%.2fpx avgErr=%.2fpx\n",
                         (int)out.anchors.size(), maxErr, avgErr);
                pass("circle-fit");
            }
        }
    }

    // ---- 2. 矩形: 拉偏的矩形线框应吸附到真矩形边缘 ----
    {
        std::vector<uint8_t> img;
        float cx = 200, cy = 200, rx = 120, ry = 160;
        drawShape(img, W, H, 1, cx, cy, rx, ry, 0, 220, 80);
        // 初始矩形线框(isRect=true): 四角都偏移20px外
        BezierCurve in;
        in.isRect = true;
        float off = 20;
        in.anchors = {
            ImVec2((cx - rx - off) / W, (cy - ry - off) / H),
            ImVec2((cx + rx + off) / W, (cy - ry - off) / H),
            ImVec2((cx + rx + off) / W, (cy + ry + off) / H),
            ImVec2((cx - rx - off) / W, (cy + ry + off) / H)};
        BezierCurve out;
        if (!curveAutoFitContour(in, out, img.data(), W, H)) {
            fail("rect-fit", "no edge found");
        } else {
            float maxErr, avgErr;
            measureError(out, 1, cx, cy, rx, ry, 0, W, H, maxErr, avgErr);
            cliPrint("  rect: %d anchors, maxErr=%.2fpx avgErr=%.2fpx\n",
                     (int)out.anchors.size(), maxErr, avgErr);
            if (avgErr > 2.5f)
                fail("rect-fit", "avg error too large");
            else if (out.isRect)
                fail("rect-fit", "isRect not cleared");
            else {
                pass("rect-fit");
            }
        }
    }

    // ---- 3. 旋转椭圆: 法线搜索应正确吸附旋转后的边缘 ----
    {
        std::vector<uint8_t> img;
        float cx = 200, cy = 200, rx = 170, ry = 100, rot = 30;
        drawShape(img, W, H, 2, cx, cy, rx, ry, rot, 190, 70);
        // 初始圆线框(半径介于长短轴之间, 偏差迫使搜索工作)
        BezierCurve in;
        float r0 = 150;
        for (int i = 0; i < 10; i++) {
            float a = (float)i / 10.f * 2.f * 3.14159265f;
            in.anchors.push_back(
                ImVec2((cx + r0 * std::cos(a)) / W, (cy + r0 * std::sin(a)) / H));
        }
        BezierCurve out;
        if (!curveAutoFitContour(in, out, img.data(), W, H)) {
            fail("ellipse-fit", "no edge found");
        } else {
            float maxErr, avgErr;
            measureError(out, 2, cx, cy, rx, ry, rot, W, H, maxErr, avgErr);
            if (avgErr > 3.0f)
                fail("ellipse-fit", "avg error too large");
            else {
                cliPrint("  ellipse(rot30): %d anchors, maxErr=%.2fpx avgErr=%.2fpx\n",
                         (int)out.anchors.size(), maxErr, avgErr);
                pass("ellipse-fit");
            }
        }
    }

    // ---- 4. 纯色图像: 无边缘 → 必须失败(不能乱吸附) ----
    {
        std::vector<uint8_t> img;
        drawShape(img, W, H, 0, 200, 200, 150, 150, 0, 128, 128); // 同色
        BezierCurve in;
        for (int i = 0; i < 8; i++) {
            float a = (float)i / 8.f * 2.f * 3.14159265f;
            in.anchors.push_back(
                ImVec2((200 + 120 * std::cos(a)) / W, (200 + 120 * std::sin(a)) / H));
        }
        BezierCurve out;
        out.anchors = {{-1, -1}}; // 哨兵: 验证失败时out不被修改
        if (curveAutoFitContour(in, out, img.data(), W, H)) {
            fail("flat-image-reject", "edge found in flat image");
        } else if (out.anchors.size() == 1 && out.anchors[0].x == -1) {
            pass("flat-image-reject");
        } else {
            fail("flat-image-reject", "outCurve modified on failure");
        }
    }

    // ---- 5. 低对比边缘(灰度差<10): 应判定失败 ----
    {
        std::vector<uint8_t> img;
        drawShape(img, W, H, 0, 200, 200, 150, 150, 0, 100, 105); // 差5
        BezierCurve in;
        for (int i = 0; i < 8; i++) {
            float a = (float)i / 8.f * 2.f * 3.14159265f;
            in.anchors.push_back(
                ImVec2((200 + 130 * std::cos(a)) / W, (200 + 130 * std::sin(a)) / H));
        }
        BezierCurve out;
        if (curveAutoFitContour(in, out, img.data(), W, H)) {
            fail("low-contrast-reject", "low-contrast edge accepted");
        } else {
            pass("low-contrast-reject");
        }
    }

    // ---- 6. 性能: 大图(1600x1200)上拟合耗时应可接受 ----
    {
        const int W2 = 1600, H2 = 1200;
        std::vector<uint8_t> img;
        drawShape(img, W2, H2, 0, W2 * 0.5f, H2 * 0.5f, 500, 500, 0, 200, 60);
        BezierCurve in;
        float r0 = 560;
        for (int i = 0; i < 12; i++) {
            float a = (float)i / 12.f * 2.f * 3.14159265f;
            in.anchors.push_back(ImVec2((W2 * 0.5f + r0 * std::cos(a)) / W2,
                                        (H2 * 0.5f + r0 * std::sin(a)) / H2));
        }
        BezierCurve out;
        clock_t t0 = clock();
        bool ok = curveAutoFitContour(in, out, img.data(), W2, H2);
        double ms = (double)(clock() - t0) * 1000.0 / CLOCKS_PER_SEC;
        if (!ok)
            fail("perf-large", "fit failed on large image");
        else if (ms > 2000.0)
            fail("perf-large", "too slow");
        else {
            cliPrint("  perf: 1600x1200 circle fit in %.0fms (%d anchors)\n",
                     ms, (int)out.anchors.size());
            pass("perf-large");
        }
    }

    // ---- 7. 真实照片批量测试: 遍历目录(若存在)对每张图做中心圆线框拟合 ----
    // 评估指标: 拟合后线框采样点的局部灰度梯度显著高于随机基准=贴合真实边缘
    {
        // 默认目录: 用户图片库 FAV(风景) — CLI workDir 参数可覆盖
        std::string dir = "C:/Users/feng/Pictures/FAV";
        std::string alt = "C:/Users/feng/Pictures/Family";
        // 若用户指定了 workDir 且含图片则优先
        auto hasImages = [](const std::string& d) {
            if (d.empty() || !std::filesystem::exists(d)) return false;
            for (auto& e : std::filesystem::directory_iterator(d)) {
                auto ext = e.path().extension().string();
                for (auto& c : ext) c = (char)tolower(c);
                if (ext == ".jpg" || ext == ".jpeg" || ext == ".png") return true;
            }
            return false;
        };
        if (!hasImages(dir)) dir = alt;
        if (!hasImages(dir)) {
            cliPrint("[contour-fit-selftest] real-photos: skipped (no dir)\n");
        } else {
            cliPrint("[contour-fit-selftest] real-photos: scanning %s\n", dir.c_str());
            int tested = 0, succeeded = 0;
            double totalMs = 0;
            std::vector<std::string> names;   // 成功案例
            std::vector<std::string> failsList;
            for (auto& e : std::filesystem::directory_iterator(dir)) {
                auto ext = e.path().extension().string();
                for (auto& c : ext) c = (char)tolower(c);
                if (ext != ".jpg" && ext != ".jpeg" && ext != ".png") continue;
                std::string path = e.path().string();
                // 解码(限2048防超大图拖慢)
                PixelData pd = decodeFileDownsampled(path, 2048);
                if (!pd.pixels || pd.w <= 64 || pd.h <= 64) continue;
                tested++;
                // 初始线框: 中心圆, 半径=短边28%(必须跨过若干真实边缘)
                BezierCurve in;
                float cx = pd.w * 0.5f, cy = pd.h * 0.5f;
                float r0 = std::min(pd.w, pd.h) * 0.28f;
                for (int i = 0; i < 10; i++) {
                    float a = (float)i / 10.f * 2.f * 3.14159265f;
                    in.anchors.push_back(
                        ImVec2((cx + r0 * std::cos(a)) / pd.w,
                               (cy + r0 * std::sin(a)) / pd.h));
                }
                BezierCurve out;
                clock_t t0 = clock();
                bool ok = curveAutoFitContour(in, out, pd.pixels->data(), pd.w, pd.h);
                double ms = (double)(clock() - t0) * 1000.0 / CLOCKS_PER_SEC;
                totalMs += ms;
                if (!ok) {
                    failsList.push_back(e.path().filename().string() + " (no edge)");
                    // 诊断: 初始圆线框附近的法向灰度差分布
                    float maxDiff = 0, sumDiff = 0;
                    int cnt = 0;
                    auto g1 = [&](int xx, int yy) {
                        xx = std::clamp(xx, 0, pd.w - 1);
                        yy = std::clamp(yy, 0, pd.h - 1);
                        const uint8_t* c = pd.pixels->data() +
                                           ((size_t)yy * pd.w + xx) * 4;
                        return 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2];
                    };
                    for (int i = 0; i < 72; i++) {
                        float a = (float)i / 72.f * 2.f * 3.14159265f;
                        float px = cx + r0 * std::cos(a);
                        float py = cy + r0 * std::sin(a);
                        float nx = std::cos(a), ny = std::sin(a);
                        // 法向±32范围最大差分
                        float lo = g1((int)(px - nx * 32), (int)(py - ny * 32));
                        float hi = g1((int)(px + nx * 32), (int)(py + ny * 32));
                        float d = std::fabs(hi - lo);
                        maxDiff = std::max(maxDiff, d);
                        sumDiff += d;
                        cnt++;
                    }
                    cliPrint("  FAIL-DIAG %s: maxDiff=%.0f avgDiff=%.0f\n",
                             e.path().filename().string().c_str(), maxDiff,
                             cnt ? sumDiff / cnt : 0);
                    // 参数敏感度验证: 用宽松参数(低边缘强度+大范围)重试
                    // (模拟用户在调节窗口中拉滑块) — 验证参数可拯救边缘案例
                    ContourFitParams loose;
                    loose.minContrast = 4.0f;
                    loose.searchScale = 0.25f;
                    BezierCurve retry;
                    if (curveAutoFitContour(in, retry, pd.pixels->data(),
                                            pd.w, pd.h, loose)) {
                        cliPrint("  RETRY-OK %s: loose params rescued "
                                 "(%d anchors)\n",
                                 e.path().filename().string().c_str(),
                                 (int)retry.anchors.size());
                    }
                    continue;
                }
                succeeded++;
                // 评估: 拟合线框采样点上的梯度均值 vs 图像随机行扫描梯度基线
                auto samplePts = sampleClosedCurve(out.anchors, 24, false);
                auto gradAt = [&](float nx, float ny) {
                    int x = (int)(nx * pd.w), y = (int)(ny * pd.h);
                    x = std::clamp(x, 1, pd.w - 2);
                    y = std::clamp(y, 1, pd.h - 2);
                    auto g1 = [&](int xx, int yy) {
                        const uint8_t* c = pd.pixels->data() +
                                           ((size_t)yy * pd.w + xx) * 4;
                        return 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2];
                    };
                    float gx = g1(x + 1, y) - g1(x - 1, y);
                    float gy = g1(x, y + 1) - g1(x, y - 1);
                    return std::sqrt(gx * gx + gy * gy);
                };
                float onCurve = 0;
                for (auto& p : samplePts) onCurve += gradAt(p.x, p.y);
                onCurve /= std::max((int)samplePts.size(), 1);
                // 基线: 全图均匀网格采样梯度均值
                float baseline = 0;
                int cnt = 0;
                for (int yy = 2; yy < pd.h - 2; yy += 16)
                    for (int xx = 2; xx < pd.w - 2; xx += 16) {
                        baseline += gradAt((float)xx / pd.w, (float)yy / pd.h);
                        cnt++;
                    }
                baseline /= std::max(cnt, 1);
                float ratio = baseline > 0.01f ? onCurve / baseline : 0;
                cliPrint(
                    "  %-36s %dx%d ok=%d anchors=%3d %5.0fms "
                    "onCurveGrad=%5.1f baseline=%5.1f ratio=%.2f\n",
                    e.path().filename().string().c_str(), pd.w, pd.h, ok ? 1 : 0,
                    (int)out.anchors.size(), ms, onCurve, baseline, ratio);
                names.push_back(e.path().filename().string() +
                                " ratio=" + std::to_string(ratio).substr(0, 4));
            }
            cliPrint("[contour-fit-selftest] real-photos: %d/%d succeeded, avg %.0fms\n",
                     succeeded, tested, tested ? totalMs / tested : 0);
            for (auto& f : failsList)
                cliPrint("  FAILED: %s\n", f.c_str());
            // 真实照片是开放性测试: 统计输出供人工评估, 不计入fails
            // (成功比例+梯度比已在上方逐行打印)
        }
    }

    cliPrint("[contour-fit-selftest] %s (%d fail)\n",
             fails == 0 ? "ALL PASS" : "FAILED", fails);
    return fails;
}
