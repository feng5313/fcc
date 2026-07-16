// ============================================================================
// test_runner.cpp — 音乐封面显示验证测试
//
// 测试流程：
//   1. 加载音乐文件，等待 mpv 插件初始化 + 封面列表构建
//   2. 获取原始封面像素 (RGBA) 和 FBO 渲染像素
//   3. 代码内对比 FBO 像素与原始封面像素，验证显示正确性
//   4. 5 秒内自动退出
//
// 禁止外部截图：所有对比在代码内完成，不保存文件。
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "config.h"
#include "image_ops.h"
#include "image_list.h"
#include "media_api.h"
#include "texture_cache.h"
#include "log.h"
#include "gl_helpers.h"
#include "plugins/plugin_host.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <cmath>
#include <vector>
#include <cstdint>

#ifdef _WIN32
#include <windows.h>
#endif

// ============================================================================
// 内部状态
// ============================================================================
static bool s_autoTest = false;
static bool s_shotMode = false;
static int  s_shotWaitFrames = 0;

void initTestRunner(bool /*testAll*/, bool autoTest, bool shotMode) {
    s_autoTest = autoTest;
    s_shotMode = shotMode;
}

// ============================================================================
// --shot 模式（保留，非测试功能）
// ============================================================================
static std::string tempDir() {
    return std::string(std::getenv("TEMP") ? std::getenv("TEMP") : "/tmp");
}

bool runShotMode(const std::string& shotOut) {
    if (!s_shotMode || !g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ? tempDir() + "\\icc_shot.png" : shotOut;
    std::vector<unsigned char> flipped(w * h * 4);
    for (int y = 0; y < h; y++)
        memcpy(flipped.data() + y * w * 4, g_pixelBuffer + (h - 1 - y) * w * 4, w * 4);
    stbi_write_png(outFile.c_str(), w, h, 4, flipped.data(), w * 4);
    dbgPrint("[截图] 已保存 %dx%d -> %s\n", w, h, outFile.c_str());
    return true;
}

// ============================================================================
// --auto-test: 音乐封面显示验证
// ============================================================================
static int    s_phase = 0;
static double s_startTime = 0;
static int    s_pass = 0, s_fail = 0;

#define CHECK(cond, name) do { \
    if (cond) { s_pass++;  dbgPrint("[测试] OK %s\n", name); } \
    else      { s_fail++;  dbgPrint("[测试] FAIL %s\n", name); } \
} while(0)

// DX11 模式：g_pixelBuffer 是 BGRA (backbuffer 格式 B8G8R8A8_UNORM)
// 封面像素来自插件：RGBA
// 对比时交换 R/B 通道
static int pixelDiff(const unsigned char* fboPx, const unsigned char* coverPx) {
    int dr = std::abs((int)fboPx[2] - (int)coverPx[0]);   // R: fbo[2] vs cover[0]
    int dg = std::abs((int)fboPx[1] - (int)coverPx[1]);   // G: fbo[1] vs cover[1]
    int db = std::abs((int)fboPx[0] - (int)coverPx[2]);   // B: fbo[0] vs cover[2]
    return std::max(dr, std::max(dg, db));
}

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;
    if (s_startTime == 0) s_startTime = curTime;
    double elapsed = curTime - s_startTime;

    // 5 秒超时
    if (elapsed > 5.0) {
        dbgPrint("\n[测试] 超时退出 pass:%d fail:%d (%.1fs)\n", s_pass, s_fail, elapsed);
        v.shouldExit = true;
        return;
    }

    // ---- Phase 0: 等待音乐加载 ----
    if (s_phase == 0) {
        if (!v.isMusic) {
            dbgPrint("[测试] 非音乐文件，跳过\n");
            s_phase = 99;
            return;
        }

        bool coverReady = media::available() && media::musicCoverAvailable()
                          && media::musicCoverCount() > 0;
        bool durReady   = media::available() && media::duration() > 0;

        if (!coverReady && !durReady) {
            if (elapsed > 4.0) {
                CHECK(false, "音乐文件加载（超时）");
                s_phase = 99;
            }
            return;
        }

        dbgPrint("\n========== 音乐封面显示验证测试 ==========\n");
        dbgPrint("[test] media::available=%d  isMusic=%d\n",
                 media::available() ? 1 : 0, v.isMusic ? 1 : 0);
        s_phase = 1;
        return;
    }

    // ---- Phase 1: 验证封面列表 ----
    if (s_phase == 1) {
        if (!media::musicCoverAvailable()) {
            if (elapsed > 3.5) { CHECK(false, "封面API可用"); s_phase = 99; }
            return;
        }

        int coverCount = media::musicCoverCount();
        char msg[256];
        snprintf(msg, sizeof(msg), "封面列表构建完成 (count=%d)", coverCount);
        CHECK(coverCount >= 1, msg);

        dbgPrint("[test] 当前封面: index=%d, label=%s\n",
                 media::musicCoverIndex(), media::musicCoverLabel().c_str());

        // display override 应该处于激活状态
        CHECK(plugins().isDisplayOverridden(), "display override 激活");

        v.needsUpdate = true;
        s_phase = 2;
        s_startTime = curTime;  // 重置计时器
        return;
    }

    // ---- Phase 2: 对比 FBO 像素与原始封面像素 ----
    if (s_phase == 2) {
        if (elapsed < 0.5) return;  // 等待渲染稳定

        // 获取原始封面像素
        const uint8_t* coverPx = nullptr;
        int coverW = 0, coverH = 0;
        bool gotPixels = media::musicCoverGetPixels(&coverPx, &coverW, &coverH);

        CHECK(gotPixels && coverPx && coverW > 0 && coverH > 0, "封面像素可获取");

        if (!gotPixels || !coverPx || coverW <= 0 || coverH <= 0) {
            s_phase = 99;
            return;
        }

        dbgPrint("[test] 原始封面: %dx%d\n", coverW, coverH);

        // 验证纹理尺寸
        CHECK(v.currentTexW > 0 && v.currentTexH > 0, "纹理尺寸有效");

        // 验证宽高比匹配
        if (v.currentTexW > 0 && v.currentTexH > 0) {
            float texAR   = (float)v.currentTexW / (float)v.currentTexH;
            float coverAR = (float)coverW / (float)coverH;
            float arDiff  = std::abs(texAR - coverAR) / std::max(texAR, coverAR);
            char arMsg[256];
            snprintf(arMsg, sizeof(arMsg),
                     "宽高比匹配 (tex %.3f vs cover %.3f, diff=%.4f) %dx%d",
                     texAR, coverAR, arDiff, v.currentTexW, v.currentTexH);
            CHECK(arDiff < 0.02f, arMsg);
        }

        // 验证不是 icc.png 占位图 (432x432)
        bool isIccPng = (v.currentTexW == 432 && v.currentTexH == 432);
        CHECK(!isIccPng, "非 icc.png 占位图");

        // FBO 像素对比
        if (!g_pixelBuffer || g_fboW <= 0 || g_fboH <= 0) {
            CHECK(false, "FBO 像素可用");
            s_phase = 99;
            return;
        }

        dbgPrint("[test] FBO: %dx%d, screen: %.0fx%.0f, baseW=%.1f baseH=%.1f scale=%.3f\n",
                 g_fboW, g_fboH, v.screenW, v.screenH, v.baseW, v.baseH, v.scale);

        // 计算图片在屏幕上的位置
        float imgCenterX = v.screenW * 0.5f + v.offsetX;
        float imgCenterY = v.screenH * 0.5f + v.offsetY;
        float dispW = v.baseW * v.scale;
        float dispH = v.baseH * v.scale;
        float imgLeft = imgCenterX - dispW * 0.5f;
        float imgTop  = imgCenterY - dispH * 0.5f;

        dbgPrint("[test] 图片中心: (%.0f, %.0f) 显示尺寸: %.0fx%.0f\n",
                 imgCenterX, imgCenterY, dispW, dispH);

        // 采样多个点，对比 FBO 和原始封面像素
        // UV 坐标，避开边缘（边缘可能有阴影/混合）
        struct Sample { float u, v; const char* label; };
        Sample samples[] = {
            {0.50f, 0.50f, "center"},
            {0.30f, 0.50f, "left"},
            {0.70f, 0.50f, "right"},
            {0.50f, 0.30f, "upper"},
            {0.50f, 0.70f, "lower"},
        };

        int matched = 0, total = 0;
        const int tolerance = 35;  // 容差：纹理过滤 + 颜色空间差异

        for (const auto& s : samples) {
            // 封面像素坐标
            int cx = (int)(s.u * (coverW - 1));
            int cy = (int)(s.v * (coverH - 1));
            int cidx = (cy * coverW + cx) * 4;

            // FBO 坐标（DX11 top-down）
            int fx = (int)(imgLeft + s.u * dispW);
            int fy = (int)(imgTop  + s.v * dispH);

            if (fx < 1 || fx >= g_fboW - 1 || fy < 1 || fy >= g_fboH - 1) {
                dbgPrint("[test] 采样 %s (%.2f,%.2f) -> FBO(%d,%d) 超出范围\n",
                         s.label, s.u, s.v, fx, fy);
                total++;
                continue;
            }

            // 取 3x3 平均值减少噪声
            int fR = 0, fG = 0, fB = 0, cnt = 0;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    int fidx = ((fy + dy) * g_fboW + (fx + dx)) * 4;
                    fB += g_pixelBuffer[fidx + 0];
                    fG += g_pixelBuffer[fidx + 1];
                    fR += g_pixelBuffer[fidx + 2];
                    cnt++;
                }
            }
            fR /= cnt; fG /= cnt; fB /= cnt;

            unsigned char fboRGB[4] = {(unsigned char)fB, (unsigned char)fG, (unsigned char)fR, 255};

            int diff = pixelDiff(fboRGB, coverPx + cidx);
            total++;

            if (diff <= tolerance) {
                matched++;
                dbgPrint("[test] 采样 %-7s (%.2f,%.2f): 封面R(%3d,%3d,%3d) vs FBO(%3d,%3d,%3d) diff=%d OK\n",
                         s.label, s.u, s.v,
                         coverPx[cidx], coverPx[cidx+1], coverPx[cidx+2],
                         fR, fG, fB, diff);
            } else {
                dbgPrint("[test] 采样 %-7s (%.2f,%.2f): 封面R(%3d,%3d,%3d) vs FBO(%3d,%3d,%3d) diff=%d 不匹配\n",
                         s.label, s.u, s.v,
                         coverPx[cidx], coverPx[cidx+1], coverPx[cidx+2],
                         fR, fG, fB, diff);
            }
        }

        char cmpMsg[256];
        snprintf(cmpMsg, sizeof(cmpMsg),
                 "FBO vs 封面像素匹配 (%d/%d 采样通过, 容差=%d)",
                 matched, total, tolerance);
        CHECK(matched >= total - 1, cmpMsg);  // 允许1个采样点失败

        // FBO 内容非空验证（中心区域平均亮度）
        bool hasContent = false;
        {
            int cx = g_fboW / 2, cy = g_fboH / 2;
            int r = (int)std::min(dispW, dispH) / 6;
            if (r < 4) r = 4;
            long long sum = 0;
            int cnt = 0;
            for (int y = cy - r; y <= cy + r; y += 3) {
                for (int x = cx - r; x <= cx + r; x += 3) {
                    if (x < 0 || x >= g_fboW || y < 0 || y >= g_fboH) continue;
                    int idx = (y * g_fboW + x) * 4;
                    sum += g_pixelBuffer[idx] + g_pixelBuffer[idx+1] + g_pixelBuffer[idx+2];
                    cnt++;
                }
            }
            double avg = cnt > 0 ? (double)sum / (cnt * 3) : 0;
            hasContent = avg > 5.0;
            dbgPrint("[test] FBO中心区域平均亮度: %.1f\n", avg);
        }
        CHECK(hasContent, "FBO 内容非空");

        s_phase = 3;
        s_startTime = curTime;  // 重置计时器
        return;
    }

    // ---- Phase 3: overlay key + 线框读写验证 ----
    if (s_phase == 3) {
        // 验证 overlay key 已正确设置
        const std::string& okey = g_overlay.currentImage;
        dbgPrint("[test] overlay key: %s\n", okey.c_str());

        bool keyValid = false;
        std::string srcPath = media::musicCoverSourcePath();
        if (!srcPath.empty()) {
            // DIRECTORY_FILE: key 应为图片实际路径
            std::string normSrc = srcPath;
            for (auto& c : normSrc) if (c == '\\') c = '/';
            keyValid = (okey == normSrc);
            CHECK(keyValid, "overlay key=外部图片路径(DIRECTORY_FILE)");
        } else {
            // EMBEDDED/DEFAULT: key 应含 musicPath#label
            keyValid = (okey.find('#') != std::string::npos);
            CHECK(keyValid, "overlay key=musicPath#label(EMBEDDED)");
        }

        // 线框读写roundtrip: 添加一条测试曲线 → save → 清空 → reload → 验证
        {
            std::vector<ImVec2> normPoints;
            // 一个简单的圆形
            for (int i = 0; i <= 20; i++) {
                float a = (float)i / 20.0f * 6.2831853f;
                normPoints.push_back(ImVec2(0.5f + 0.2f * cosf(a), 0.5f + 0.2f * sinf(a)));
            }
            bool added = g_overlay.addCurveFromFreehand(normPoints, 8);
            CHECK(added, "添加测试曲线");

            size_t savedCount = g_overlay.currentCurves().size();
            CHECK(savedCount >= 1, "曲线已添加到当前列表");

            // 保存
            g_overlay.save(g_overlay.currentImage);

            // 重新加载（从元数据/json文件读回）
            g_overlay.load(g_overlay.currentImage);
            size_t loadedCount = g_overlay.currentCurves().size();
            dbgPrint("[test] 曲线roundtrip: saved=%zu loaded=%zu\n", savedCount, loadedCount);
            CHECK(loadedCount >= 1, "线框保存后重新加载成功");

            // 清理测试曲线
            g_overlay.deleteCurrentCurves();
            g_overlay.save(g_overlay.currentImage);
        }

        s_phase = 99;
        return;
    }

    // ---- Phase 99: 结束 ----
    if (s_phase == 99) {
        int total = s_pass + s_fail;
        dbgPrint("\n========== 测试结果 ==========\n");
        dbgPrint("通过: %d/%d  失败: %d/%d  %s (%.1fs)\n",
                 s_pass, total, s_fail, total,
                 s_fail == 0 ? "ALL PASS ✓" : "HAS FAILURES ✗", elapsed);
        fflush(stderr);
        v.shouldExit = true;
        s_phase = 100;
    }
}
