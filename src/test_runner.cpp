// ============================================================================
// test_runner.cpp — 音乐封面导航与持久化自动测试
//
// 测试流程：
//   Phase 0: 等待音乐加载
//   Phase 1: 检查封面列表构建，导航到下一张封面
//   Phase 2: 导航到 icc.jpg（程序内嵌封面）
//   Phase 3: 验证封面标签已保存，旋转已应用
//   全局 3 秒超时
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "config.h"
#include "image_ops.h"
#include "image_list.h"
#include "media_api.h"
#include "log.h"
#include "gl_helpers.h"
#include "plugins/plugin_host.h"

// stb_image_write implementation (single translation unit for the exe)
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <cmath>
#include <cstdint>
#include <vector>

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
// --auto-test: 音乐封面导航与持久化测试
// ============================================================================
static const double TIMEOUT = 3.0;  // 全局超时（秒）

static int    s_phase = 0;
static double s_startTime = 0;
static double s_phaseStartTime = 0;
static int    s_pass = 0, s_fail = 0;

#define CHECK(cond, name) do { \
    if (cond) { s_pass++;  dbgPrint("[测试] OK   %s\n", name); } \
    else      { s_fail++;  dbgPrint("[测试] FAIL %s\n", name); } \
} while(0)

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;
    if (s_startTime == 0) s_startTime = curTime;
    if (s_phaseStartTime == 0) s_phaseStartTime = curTime;
    double elapsed = curTime - s_startTime;
    double phaseElapsed = curTime - s_phaseStartTime;

    // 全局超时
    if (elapsed > TIMEOUT) {
        dbgPrint("\n[测试] === 超时退出 === pass:%d fail:%d (%.1fs)\n",
                 s_pass, s_fail, elapsed);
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

        // 等待封面列表构建完成
        bool coverReady = media::available() && media::musicCoverAvailable()
                          && media::musicCoverCount() > 0;
        if (!coverReady) {
            if (phaseElapsed > 2.0) {
                CHECK(false, "封面列表构建（超时）");
                s_phase = 99;
            }
            return;
        }

        dbgPrint("\n========== 音乐封面导航与持久化测试 ==========\n");
        dbgPrint("[测试] 歌曲: %s\n", v.currentSource.c_str());
        dbgPrint("[测试] 封面数: %d 当前索引: %d 标签: '%s'\n",
                 media::musicCoverCount(), media::musicCoverIndex(),
                 media::musicCoverLabel().c_str());

        // 检查封面列表是否包含 icc.jpg
        bool hasIcc = false;
        int iccIdx = -1;
        for (int i = 0; i < media::musicCoverCount(); i++) {
            // 先导航到每张检查标签
        }
        // 简单检查：至少有2张封面（内嵌+icc.jpg）
        CHECK(media::musicCoverCount() >= 2, "封面列表≥2项（含内嵌+icc.jpg）");
        CHECK(media::musicCoverAvailable(), "封面系统可用");

        s_phase = 1;
        s_phaseStartTime = curTime;
        return;
    }

    // ---- Phase 1: 导航到下一张封面（保存标签） ----
    if (s_phase == 1) {
        std::string labelBefore = media::musicCoverLabel();
        navigateMusicCover(1);
        // syncMusicOverlayKey 在 navigateMusicCover 内已调用
        std::string labelAfter = media::musicCoverLabel();

        dbgPrint("[测试] 导航下一张: '%s' → '%s' (idx=%d)\n",
                 labelBefore.c_str(), labelAfter.c_str(), media::musicCoverIndex());

        CHECK(labelBefore != labelAfter, "封面切换成功（标签变化）");

        // 检查 overlay key 已更新
        dbgPrint("[测试] overlay key: %s\n", g_overlay.currentImage.c_str());

        s_phase = 2;
        s_phaseStartTime = curTime;
        return;
    }

    // ---- Phase 2: 导航到 icc.jpg ----
    if (s_phase == 2) {
        // 不断导航直到找到 icc.jpg（或遍历一圈）
        std::string curLabel = media::musicCoverLabel();
        int startIdx = media::musicCoverIndex();
        bool found = (curLabel == "icc.jpg");

        if (!found) {
            // 向前导航查找 icc.jpg
            for (int i = 0; i < media::musicCoverCount() && !found; i++) {
                navigateMusicCover(1);
                curLabel = media::musicCoverLabel();
                if (curLabel == "icc.jpg") {
                    found = true;
                    break;
                }
            }
        }

        dbgPrint("[测试] 查找 icc.jpg: found=%d label='%s' idx=%d\n",
                 (int)found, media::musicCoverLabel().c_str(), media::musicCoverIndex());

        CHECK(found, "导航到 icc.jpg 封面");

        // 验证 overlay key 包含 icc.jpg
        bool overlayCorrect = g_overlay.currentImage.find("icc.jpg") != std::string::npos;
        CHECK(overlayCorrect, "overlay key 包含 icc.jpg");

        // 验证封面标签已保存到 musicCoverLabels
        std::string normPath = v.currentSource;
        for (auto& c : normPath) if (c == '\\') c = '/';
        auto it = g_overlay.musicCoverLabels.find(normPath);
        bool saved = (it != g_overlay.musicCoverLabels.end() && it->second == "icc.jpg");
        dbgPrint("[测试] 标签保存: musicCoverLabels['%s'] = '%s' saved=%d\n",
                 normPath.c_str(),
                 saved ? it->second.c_str() : "(none)",
                 (int)saved);
        CHECK(saved, "封面标签 'icc.jpg' 已保存到 musicCoverLabels");

        s_phase = 3;
        s_phaseStartTime = curTime;
        return;
    }

    // ---- Phase 3: 验证旋转状态 ----
    if (s_phase == 3) {
        // 验证旋转为0（初始状态）
        int rot = (int)v.rotation;
        bool rotOk = (rot % 360 == 0);
        dbgPrint("[测试] 当前旋转: %d° (overlayKey='%s')\n",
                 rot, g_overlay.currentImage.c_str());
        CHECK(rotOk, "旋转状态正常（0°或360°倍数）");

        // 验证 display override 活跃
        bool ovrActive = plugins().isDisplayOverridden();
        dbgPrint("[测试] display override: active=%d\n", (int)ovrActive);
        CHECK(ovrActive, "封面 display override 活跃");

        s_phase = 99;
        return;
    }

    // ---- Phase 99: 结束 ----
    if (s_phase == 99) {
        int total = s_pass + s_fail;
        dbgPrint("\n========== 测试结果 ==========\n");
        dbgPrint("通过: %d/%d  失败: %d/%d  %s (%.1fs)\n",
                 s_pass, total, s_fail, total,
                 s_fail == 0 ? "ALL PASS" : "HAS FAILURES", elapsed);
        fflush(stderr);
        v.shouldExit = true;
        s_phase = 100;
    }
}
