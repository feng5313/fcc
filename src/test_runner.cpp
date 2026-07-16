// ============================================================================
// test_runner.cpp — 切歌跳过切图自动测试
//
// 加载D:\downloads目录的音乐，切歌到另一首。
// 验证：切歌后正在播放新歌曲（文件路径/播放进度变化），
// 且相同封面未触发 set_display_override（version未变化）。
//
// 全局 5 秒超时
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "media_api.h"
#include "image_ops.h"
#include "image_list.h"
#include "gl_helpers.h"
#include "plugins/plugin_host.h"
#include "log.h"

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
// --shot 模式（截图功能，非测试）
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
// --auto-test: 切歌跳过切图测试
// ============================================================================
static const double TIMEOUT = 5.0;

static int    s_phase = 0;
static double s_startTime = 0;
static double s_phaseStartTime = 0;
static int    s_pass = 0, s_fail = 0;
static uint64_t s_versionBeforeSwitch = 0;
static std::string s_songBefore;
static double s_durationBefore = 0;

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
        dbgPrint("\n[测试] === 超时退出 phase=%d pass:%d fail:%d (%.1fs)\n",
                 s_phase, s_pass, s_fail, elapsed);
        fflush(stderr);
        v.shouldExit = true;
        return;
    }

    // ---- Phase 0: 等待音乐加载和封面显示 ----
    if (s_phase == 0) {
        if (!v.isMusic) {
            dbgPrint("[测试] 非音乐文件，跳过\n");
            s_phase = 99;
            return;
        }
        bool coverReady = media::available() && media::musicCoverAvailable()
                          && media::musicCoverCount() > 0;
        if (!coverReady || !plugins().isDisplayOverridden()) {
            if (phaseElapsed > 3.0) {
                dbgPrint("[测试] FAIL Phase0超时 coverReady=%d override=%d\n",
                         (int)coverReady, (int)plugins().isDisplayOverridden());
                s_phase = 99;
            }
            return;
        }

        dbgPrint("\n========== 切歌跳过切图测试 ==========\n");
        dbgPrint("[测试] 歌曲列表数=%d 当前idx=%d\n",
                 (int)v.images.size(), v.images.currentIndex());
        for (size_t i = 0; i < v.images.size(); i++) {
            dbgPrint("[测试]   [%zu] %s\n", i, v.images.source((int)i).c_str());
        }
        if (v.images.size() < 2) {
            dbgPrint("[测试] FAIL 目录中只有1首歌，无法测试切歌\n");
            s_phase = 99;
            return;
        }

        s_phase = 1;
        s_phaseStartTime = curTime;
        return;
    }

    // ---- Phase 1: 记录切歌前的状态 ----
    if (s_phase == 1) {
        if (phaseElapsed < 0.5) return;

        s_versionBeforeSwitch = plugins().displayOverrideVersion();
        s_songBefore = v.currentSource;
        s_durationBefore = media::duration();

        dbgPrint("[测试] Phase1 切歌前:\n");
        dbgPrint("[测试]   播放文件: %s\n", s_songBefore.c_str());
        dbgPrint("[测试]   时长: %.1fs\n", s_durationBefore);
        dbgPrint("[测试]   displayOverrideVersion=%llu\n",
                 (unsigned long long)s_versionBeforeSwitch);
        dbgPrint("[测试]   封面: %s\n", media::musicCoverLabel().c_str());

        CHECK(plugins().isDisplayOverridden(), "切歌前 display override 活跃");

        s_phase = 2;
        s_phaseStartTime = curTime;
        return;
    }

    // ---- Phase 2: 切歌 ----
    if (s_phase == 2) {
        int curIdx = v.images.currentIndex();
        int nextIdx = (curIdx + 1) % (int)v.images.size();
        std::string nextSong = v.images.source(nextIdx);

        dbgPrint("[测试] Phase2: 切歌 '%s' → '%s'\n",
                 v.currentSource.c_str(), nextSong.c_str());

        showImage(nextIdx);

        dbgPrint("[测试] showImage后 currentSource='%s'\n", v.currentSource.c_str());

        s_phase = 3;
        s_phaseStartTime = curTime;
        return;
    }

    // ---- Phase 3: 验证切歌发生 + 切图被跳过 ----
    if (s_phase == 3) {
        // 等待切歌完成
        if (phaseElapsed < 1.0) return;

        std::string songAfter = v.currentSource;
        double durationAfter = media::duration();
        uint64_t versionAfter = plugins().displayOverrideVersion();
        bool versionChanged = (versionAfter != s_versionBeforeSwitch);

        dbgPrint("[测试] Phase3 切歌后:\n");
        dbgPrint("[测试]   播放文件: %s (之前: %s)\n",
                 songAfter.c_str(), s_songBefore.c_str());
        dbgPrint("[测试]   时长: %.1fs (之前: %.1fs)\n",
                 durationAfter, s_durationBefore);
        dbgPrint("[测试]   displayOverrideVersion=%llu (之前: %llu) changed=%d\n",
                 (unsigned long long)versionAfter,
                 (unsigned long long)s_versionBeforeSwitch, (int)versionChanged);

        // 1. 验证切歌确实发生：播放文件已改变
        CHECK(songAfter != s_songBefore, "切歌成功: 播放文件已改变");
        // 2. 验证新歌曲在播放（时长>0说明mpv已加载新文件）
        CHECK(durationAfter > 0, "新歌曲已加载: duration>0");
        // 3. 验证相同封面跳过了切图：version未变化 = 没有调用set_display_override
        CHECK(!versionChanged, "相同封面跳过切图: displayOverrideVersion未变化");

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
