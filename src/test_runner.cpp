// ============================================================================
// test_runner.cpp — 音乐播放列表循环自动切歌测试
//
// 测试流程：
//   1. 等待音乐文件加载（mpv 插件 + duration 就绪）
//   2. seek 到最后 1 秒，等待 EOF 触发
//   3. 检测是否自动切换到下一首歌
//   4. 验证封面也跟着更新
//   5. 5 秒内自动退出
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
// --auto-test: 音乐播放列表循环自动切歌测试
// ============================================================================
static int    s_phase = 0;
static double s_startTime = 0;
static double s_phaseStartTime = 0;
static int    s_pass = 0, s_fail = 0;
static std::string s_initialSource;     // 第一首歌路径
static std::string s_sourceAfterSeek;   // seek 后的路径（应该是同一首歌）
static bool   s_seekDone = false;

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

    // 全局 5 秒超时
    if (elapsed > 5.0) {
        dbgPrint("\n[测试] === 超时退出 === pass:%d fail:%d (%.1fs)\n", s_pass, s_fail, elapsed);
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

        bool durReady = media::available() && media::duration() > 0;
        if (!durReady) {
            if (phaseElapsed > 3.0) {
                CHECK(false, "音乐文件加载（duration 超时）");
                s_phase = 99;
            }
            return;
        }

        s_initialSource = v.currentSource;
        dbgPrint("\n========== 音乐播放列表循环测试 ==========\n");
        dbgPrint("[测试] 初始歌曲: %s\n", s_initialSource.c_str());
        dbgPrint("[测试] duration=%.2f pos=%.2f eof=%d\n",
                 media::duration(), media::position(), (int)media::eofReached());
        s_phase = 1;
        s_phaseStartTime = curTime;
        return;
    }

    // ---- Phase 1: seek 到最后 1 秒 ----
    if (s_phase == 1) {
        double dur = media::duration();
        if (dur <= 0) {
            CHECK(false, "duration 有效");
            s_phase = 99;
            return;
        }

        double seekTarget = dur - 1.0;
        if (seekTarget < 0) seekTarget = 0;

        dbgPrint("[测试] seek 到 %.2f (dur=%.2f)\n", seekTarget, dur);
        media::seek(seekTarget);
        s_seekDone = true;
        s_sourceAfterSeek = v.currentSource;

        // 等待 seek 完成 + EOF 触发
        s_phase = 2;
        s_phaseStartTime = curTime;
        return;
    }

    // ---- Phase 2: 等待 EOF + 自动切歌 ----
    if (s_phase == 2) {
        double dur = media::duration();
        double pos = media::position();
        bool eof = media::eofReached();

        // 每 0.3 秒输出一次状态
        static double s_lastLog = 0;
        if (curTime - s_lastLog > 0.3) {
            s_lastLog = curTime;
            dbgPrint("[测试] 等待切歌: pos=%.2f dur=%.2f eof=%d paused=%d src=%s\n",
                     pos, dur, (int)eof, (int)media::isPaused(),
                     v.currentSource.c_str());
        }

        // 检测是否已切换到下一首歌
        if (v.currentSource != s_initialSource) {
            dbgPrint("[测试] 检测到切歌！新歌曲: %s\n", v.currentSource.c_str());
            CHECK(true, "自动切歌成功");
            dbgPrint("[测试] 切歌耗时: %.2fs\n", phaseElapsed);
            s_phase = 3;
            s_phaseStartTime = curTime;
            return;
        }

        // 超时检查（给 2.5 秒等待 EOF + 切歌）
        if (phaseElapsed > 2.5) {
            dbgPrint("[测试] 等待切歌超时！pos=%.2f dur=%.2f eof=%d paused=%d\n",
                     pos, dur, (int)eof, (int)media::isPaused());
            CHECK(false, "自动切歌（超时未切换）");
            // 输出诊断信息
            dbgPrint("[测试] 诊断: loopMode 应为2(列表循环), loop-file=%s\n",
                     media::loop() ? "inf" : "no");
            s_phase = 99;
            return;
        }
    }

    // ---- Phase 3: 验证封面已更新 ----
    if (s_phase == 3) {
        // 给封面更新 0.5 秒时间
        if (phaseElapsed < 0.5) return;

        // display override 应处于激活状态（封面通过 override 显示）
        bool ovrActive = plugins().isDisplayOverridden();
        dbgPrint("[测试] 封面验证: displayOverride=%d texW=%d texH=%d\n",
                 (int)ovrActive, v.currentTexW, v.currentTexH);
        CHECK(ovrActive, "切歌后封面 display override 激活");

        if (media::musicCoverAvailable()) {
            int cnt = media::musicCoverCount();
            dbgPrint("[测试] 新歌曲封面数: %d, label=%s\n",
                     cnt, media::musicCoverLabel().c_str());
            CHECK(cnt >= 1, "新歌曲封面列表已构建");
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
                 s_fail == 0 ? "ALL PASS" : "HAS FAILURES", elapsed);
        fflush(stderr);
        v.shouldExit = true;
        s_phase = 100;
    }
}
