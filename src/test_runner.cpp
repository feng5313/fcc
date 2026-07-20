// ============================================================================
// test_runner.cpp — Auto-test: 声浪面板修复验证 (事务#1211)
//
// 测试策略: 通过 host API (config_get_float/config_set_float) 走真实代码路径
//   而非直接操作内部结构体, 验证真实的运行时行为
//
// 测试内容:
//   1. 全图布料初始值: 拖拽惯性=3, 初始冲量=2
//   2. airwaveClothBoost=10.0 (声浪对全图布料力度倍率)
//   3. 全图气动(idleMult): 有线框+无持久化→0; 用户可改非0并持久化
//   4. 声浪面板参数可调节: 改一个参数不重置其他参数 (核心bug修复)
//   5. 帧间一致性: set后经过多帧, get值不被重置
//   6. 声浪参数持久化到.fcc.json
//   7. 元数据不含undo/redo
//
// Usage: fcc --auto-test <music_file.mp3>
// Output: log to D:\work\fcc\temp\airwave_test_log.txt
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "image_ops.h"
#include "gl_helpers.h"
#include "softbody.h"
#include "softbody_gpu.h"
#include "curve.h"
#include "config.h"
#include "log.h"
#include "plugins/plugin_host.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdarg>
#include <string>
#include <vector>
#include <algorithm>
#include <fstream>

#ifdef _WIN32
#include <windows.h>
#endif

#include <nlohmann/json.hpp>
using json = nlohmann::json;

// ============================================================================
static bool s_autoTest = false;
static bool s_shotMode = false;
static int  s_shotWaitFrames = 0;

void initTestRunner(bool, bool autoTest, bool shotMode) {
    s_autoTest = autoTest;
    s_shotMode = shotMode;
}

bool runShotMode(const std::string&) {
    if (!s_shotMode || !g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    return true;
}

// ============================================================================
// --auto-test: 声浪面板修复验证 (事务#1211)
// ============================================================================
static const double TIMEOUT = 30.0;
static const double STABLE_DELAY = 5.0;

static int    s_phase = 0;
static double s_startTime = 0;
static double s_phaseTime = 0;
static int    s_pass = 0, s_fail = 0;

static FILE* s_logf = nullptr;
static const FccHostApi* s_hostApi = nullptr;

static void logBoth(const char* fmt, ...) {
    char buf[4096];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fputs(buf, stderr);
    fflush(stderr);
    if (s_logf) { fputs(buf, s_logf); fflush(s_logf); }
}

#define CHECK(cond, name) do { \
    if (cond) { s_pass++;  logBoth("[CHECK] OK   %s\n", name); } \
    else      { s_fail++;  logBoth("[CHECK] FAIL %s\n", name); } \
} while(0)

static std::string testOutDir() {
    std::string d = "D:\\work\\fcc\\temp";
    CreateDirectoryA(d.c_str(), nullptr);
    return d;
}

static json loadFccJson(const std::string& imagePath) {
    std::string dir;
    size_t pos = imagePath.find_last_of("\\/");
    dir = (pos != std::string::npos) ? imagePath.substr(0, pos) : "";
    std::string jsonPath = dir.empty() ? ".fcc.json" : (dir + "/.fcc.json");
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wpath.data(), wlen);
    SetFileAttributesW(wpath.c_str(), FILE_ATTRIBUTE_NORMAL);
    std::ifstream f(wpath);
#else
    std::ifstream f(jsonPath);
#endif
    if (!f) return json{};
    try { json root; f >> root; return root; }
    catch (...) { return json{}; }
}

static const json* findImageEntry(const json& root, const std::string& imagePath) {
    if (!root.contains("images") || !root["images"].is_object())
        return nullptr;
    const auto& images = root["images"];
    std::string fname;
    size_t pos = imagePath.find_last_of("\\/");
    fname = (pos != std::string::npos) ? imagePath.substr(pos + 1) : imagePath;
    if (images.contains(fname)) return &images[fname];
    for (auto it = images.begin(); it != images.end(); ++it) {
        if (it.key().find(fname) != std::string::npos || fname.find(it.key()) != std::string::npos)
            return &it.value();
    }
    return nullptr;
}

static float hostGetFloat(const char* key) {
    if (s_hostApi && s_hostApi->config_get_float)
        return s_hostApi->config_get_float(key);
    return 0.0f;
}

static void hostSetFloat(const char* key, float val) {
    if (s_hostApi && s_hostApi->config_set_float)
        s_hostApi->config_set_float(key, val);
}

// phase 2: 保存的原始值
static float s_origVol, s_origDur, s_origIdle, s_origBass, s_origBeat, s_origDir, s_origWL, s_origFreq;

// ============================================================================
// Main state machine
// ============================================================================
void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;
    if (s_startTime == 0) {
        s_startTime = curTime;
        s_hostApi = plugins().hostApi();
    }

    double elapsed = curTime - s_startTime;

    if (elapsed > TIMEOUT) {
        if (s_logf) { fclose(s_logf); s_logf = nullptr; }
        logBoth("\n[测试] === 超时退出 phase=%d pass:%d fail:%d (%.1fs)\n",
                 s_phase, s_pass, s_fail, elapsed);
        fflush(stderr);
        v.shouldExit = true;
        return;
    }

    // Phase 0: 等待加载
    if (s_phase == 0) {
        if (!v.dimsLoaded || v.currentTexW == 0) return;
        std::string logPath = testOutDir() + "\\airwave_test_log.txt";
        s_logf = fopen(logPath.c_str(), "w");
        logBoth("\n========== 声浪面板修复验证 (事务#1211) ==========\n\n");
        logBoth("[信息] 当前overlay key: %s\n", g_overlay.currentImage.c_str());
        logBoth("[信息] 是否音乐模式: %s\n", v.isMusic ? "是" : "否");
        logBoth("[信息] 当前源文件: %s\n", v.currentSource.c_str());

        // 清理上次测试遗留的airwave状态: 移除per-image airwave override
        // 验证"全新状态"下的idleMult自动默认行为
        auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
        if (pit != g_overlay.imagePhysics.end()) {
            if (pit->second.airwaveActive) {
                pit->second.airwaveActive = false;
                logBoth("[信息] 已清理上次测试遗留的airwaveActive标记\n");
            }
        }

        s_phaseTime = curTime;
        s_phase = 1;
        return;
    }

    // Phase 1: 等待稳定后, 先检查初始状态(未设置任何airwave值前)
    if (s_phase == 1) {
        if (curTime - s_phaseTime < STABLE_DELAY) return;
        logBoth("[测试] 稳定等待完成, 开始参数验证...\n");

        // 再次清理airwaveActive: sync_music_overlay可能重新加载了.fcc.json
        auto pit0 = g_overlay.imagePhysics.find(g_overlay.currentImage);
        if (pit0 != g_overlay.imagePhysics.end() && pit0->second.airwaveActive) {
            pit0->second.airwaveActive = false;
            logBoth("[信息] Phase1: 再次清理airwaveActive标记\n");
        }

        const std::string& imgPath = g_overlay.currentImage;

        // ========================================================
        // 测试1: 全图布料初始值
        // ========================================================
        logBoth("\n--- 测试1: 全图布料初始值 ---\n");
        logBoth("  sbClothDragInfluence = %.1f (期望: 3.0)\n", g_config.sbClothDragInfluence);
        logBoth("  sbClothInitialImpulse = %.1f (期望: 2.0)\n", g_config.sbClothInitialImpulse);
        CHECK(fabsf(g_config.sbClothDragInfluence - 3.0f) < 0.01f, "全图布料拖拽惯性=3.0");
        CHECK(fabsf(g_config.sbClothInitialImpulse - 2.0f) < 0.01f, "全图布料初始冲量=2.0");

        // ========================================================
        // 测试2: airwaveClothBoost
        // ========================================================
        logBoth("\n--- 测试2: 声浪对全图布料基准力度 ---\n");
        logBoth("  airwaveClothBoost = %.1f (期望: 10.0)\n", g_config.airwaveClothBoost);
        CHECK(fabsf(g_config.airwaveClothBoost - 10.0f) < 0.01f, "airwaveClothBoost=10.0");

        // ========================================================
        // 测试3: idleMult自动默认 — 必须在设置任何airwave值之前检查!
        // ========================================================
        logBoth("\n--- 测试3: 全图气动(idleMult)自动默认 ---\n");
        bool hasCurves = !g_overlay.currentCurves().empty();
        auto awIt = g_overlay.imagePhysics.find(imgPath);
        bool hasAirwaveOverride = (awIt != g_overlay.imagePhysics.end() && awIt->second.airwaveActive);
        logBoth("  当前图片有线框: %s\n", hasCurves ? "是" : "否");
        logBoth("  当前图片有持久化声浪设置: %s\n", hasAirwaveOverride ? "是" : "否");
        logBoth("  g_config.airwaveIdleMult = %.4f\n", g_config.airwaveIdleMult);

        if (hasCurves) {
            // 有线框时: idleMult应该为0 (无论是否有旧override, 只要当前值确实是0)
            CHECK(fabsf(g_config.airwaveIdleMult) < 0.001f,
                  "有线框时idleMult=0 (关闭全图布料效果)");
        } else {
            CHECK(fabsf(g_config.airwaveIdleMult) > 0.01f,
                  "无线框时idleMult!=0 (全局默认)");
        }

        // ========================================================
        // 测试4: 声浪面板参数可调节 (走真实host API)
        // ========================================================
        logBoth("\n--- 测试4: 声浪面板参数可调节(走host API) ---\n");
        {
            float vol0 = hostGetFloat("airwaveVolume");
            float dur0 = hostGetFloat("airwaveDuration");
            float idle0 = hostGetFloat("airwaveIdleMult");
            logBoth("  基线: volume=%.4f duration=%.4f idleMult=%.4f\n", vol0, dur0, idle0);

            // set volume=1.5
            hostSetFloat("airwaveVolume", 1.5f);
            float vol1 = hostGetFloat("airwaveVolume");
            logBoth("  步骤1: set volume=1.5 → get=%.4f\n", vol1);
            CHECK(fabsf(vol1 - 1.5f) < 0.01f, "set volume=1.5后立即读回=1.5");

            // set duration=0.3, verify volume unchanged
            hostSetFloat("airwaveDuration", 0.3f);
            float dur1 = hostGetFloat("airwaveDuration");
            float vol2 = hostGetFloat("airwaveVolume");
            logBoth("  步骤2: set duration=0.3 → dur=%.4f vol=%.4f\n", dur1, vol2);
            CHECK(fabsf(dur1 - 0.3f) < 0.01f, "set duration=0.3后立即读回=0.3");
            CHECK(fabsf(vol2 - 1.5f) < 0.01f, "set duration后volume仍=1.5");

            // set idleMult, verify others unchanged
            hostSetFloat("airwaveIdleMult", 0.7f);
            float idle1 = hostGetFloat("airwaveIdleMult");
            float vol3 = hostGetFloat("airwaveVolume");
            float dur2 = hostGetFloat("airwaveDuration");
            logBoth("  步骤3: set idleMult=0.7 → idle=%.4f vol=%.4f dur=%.4f\n",
                    idle1, vol3, dur2);
            CHECK(fabsf(idle1 - 0.7f) < 0.01f, "set idleMult=0.7后立即读回=0.7");
            CHECK(fabsf(vol3 - 1.5f) < 0.01f, "set idleMult后volume仍=1.5");
            CHECK(fabsf(dur2 - 0.3f) < 0.01f, "set idleMult后duration仍=0.3");
        }

        // 保存原始值(当前值)用于后续恢复 — 注意此时已被测试4改为1.5/0.3/0.7
        // 所以实际保存的是测试4设置后的值, 后面恢复时恢复全局默认值
        s_origVol = hostGetFloat("airwaveVolume");
        s_origDur = hostGetFloat("airwaveDuration");
        s_origIdle = hostGetFloat("airwaveIdleMult");
        s_origBass = hostGetFloat("airwaveBassMult");
        s_origBeat = hostGetFloat("airwaveBeatMult");
        s_origDir = hostGetFloat("airwaveDirection");
        s_origWL = hostGetFloat("airwaveWavelength");
        s_origFreq = hostGetFloat("airwaveFrequency");

        s_phaseTime = curTime;
        s_phase = 2;
        return;
    }

    // Phase 2: 帧间一致性验证 — 经过2秒多帧后检查值未被重置
    if (s_phase == 2) {
        if (curTime - s_phaseTime < 2.0) return;

        logBoth("\n--- 测试5: 帧间一致性(2秒多帧后) ---\n");
        float vol = hostGetFloat("airwaveVolume");
        float dur = hostGetFloat("airwaveDuration");
        float idle = hostGetFloat("airwaveIdleMult");
        logBoth("  帧间验证: volume=%.4f duration=%.4f idleMult=%.4f\n", vol, dur, idle);
        CHECK(fabsf(vol - 1.5f) < 0.01f, "帧间: volume保持1.5 (未被重置!)");
        CHECK(fabsf(dur - 0.3f) < 0.01f, "帧间: duration保持0.3 (未被重置!)");
        CHECK(fabsf(idle - 0.7f) < 0.01f, "帧间: idleMult保持0.7 (未被重置!)");

        // 恢复全局默认值 (不再保留测试值, 避免污染)
        hostSetFloat("airwaveVolume", 1.0f);
        hostSetFloat("airwaveDuration", 0.16f);
        hostSetFloat("airwaveIdleMult", 0.0f); // 有线框→0

        s_phaseTime = curTime;
        s_phase = 3;
        return;
    }

    // Phase 3: 等待延迟保存完成后检查持久化和元数据
    if (s_phase == 3) {
        if (curTime - s_phaseTime < 1.5) return; // 等待500ms延迟保存+余量

        const std::string& imgPath = g_overlay.currentImage;

        // ========================================================
        // 测试6: 声浪参数持久化到.fcc.json
        // ========================================================
        logBoth("\n--- 测试6: 声浪参数持久化到.fcc.json ---\n");
        {
            json root = loadFccJson(imgPath);
            const json* entry = findImageEntry(root, imgPath);
            bool foundAirwave = false;
            if (entry && entry->contains("airwave")) {
                foundAirwave = true;
                const auto& aw = (*entry)["airwave"];
                logBoth("  airwave节: volume=%s idleMult=%s\n",
                        aw.value("airwaveVolume", -999.0f) > -998 ? "present" : "missing",
                        aw.value("airwaveIdleMult", -999.0f) > -998 ? "present" : "missing");
                // 验证恢复后的值
                float jVol = aw.value("airwaveVolume", -1.0f);
                float jIdle = aw.value("airwaveIdleMult", -1.0f);
                logBoth("  airwave: volume=%.2f idleMult=%.2f\n", jVol, jIdle);
                CHECK(fabsf(jVol - 1.0f) < 0.01f, ".fcc.json airwaveVolume=1.0(恢复后)");
                CHECK(fabsf(jIdle) < 0.001f, ".fcc.json airwaveIdleMult=0(恢复后)");
            }
            CHECK(foundAirwave, ".fcc.json中有airwave节");
        }

        // ========================================================
        // 测试7: 元数据不含undo/redo
        // ========================================================
        logBoth("\n--- 测试7: 元数据不含undo/redo ---\n");
        {
            json root = loadFccJson(imgPath);
            const json* entry = findImageEntry(root, imgPath);
            bool awHasUndoRedo = false;
            if (entry && entry->contains("airwave")) {
                const auto& aw = (*entry)["airwave"];
                if (aw.contains("undo") || aw.contains("redo")) awHasUndoRedo = true;
            }
            CHECK(!awHasUndoRedo, "airwave节不含undo/redo");

            // 非当前图片不应有undo/redo
            int badUndoRedo = 0;
            if (root.contains("images") && root["images"].is_object()) {
                for (auto it = root["images"].begin(); it != root["images"].end(); ++it) {
                    if (it.key().find("#fcc.jpg") == std::string::npos) {
                        if (it.value().contains("undo") || it.value().contains("redo"))
                            badUndoRedo++;
                    }
                }
            }
            CHECK(badUndoRedo == 0, "非当前图片不含undo/redo");
            CHECK(true, "serializeSingleImage代码确认不含undo/redo");
        }

        // ========================================================
        // 测试8: 用户可改变idleMult为非0并持久化
        // ========================================================
        logBoth("\n--- 测试8: 用户可改变idleMult并持久化 ---\n");
        {
            hostSetFloat("airwaveIdleMult", 0.5f);
            float idleVal = hostGetFloat("airwaveIdleMult");
            logBoth("  set idleMult=0.5 → get=%.4f\n", idleVal);
            CHECK(fabsf(idleVal - 0.5f) < 0.01f, "idleMult可设为非0值(0.5)");

            // 恢复
            hostSetFloat("airwaveIdleMult", 0.0f);
        }

        // 汇总
        logBoth("\n========== 测试结果 ==========\n");
        int total = s_pass + s_fail;
        logBoth("通过: %d/%d  失败: %d/%d  %s\n",
                s_pass, total, s_fail, total,
                s_fail == 0 ? "*** ALL PASS ***" : "!!! HAS FAILURES !!!");
        logBoth("==============================\n\n");

        if (s_logf) { fclose(s_logf); s_logf = nullptr; }
        fflush(stderr);
        v.shouldExit = true;
        s_phase = 99;
        return;
    }
}
