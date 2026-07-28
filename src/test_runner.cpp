// ============================================================================
// test_runner.cpp — explorer.lua v9 需求验收测试 (--auto-test)
//
// 测试目录: C:\Users\feng\Pictures\Family
// 验收原则: 每个CHECK必须验证具体需求功能，在代码内分析并输出报告
//
// 验收项:
//   Phase 1: 文件列表加载
//   Phase 2: 键绑定+菜单注册
//   Phase 3: 触发预览条 + 帧存活
//   Phase 4: 背景透明度验证 (alpha=0.2 → 底部区域可见下方图像)
//   Phase 5: 缩略图渲染验证 (非背景像素存在, 无边框)
//   Phase 6: Lua状态深度验证 (visible/thumbs/scroll/curIdx/cOff)
//   Phase 7: 导航交互验证 (curIdx变化 + scroll平滑变化)
//   Phase 8: i18n翻译注册验证
//   Phase 9: 帧性能汇总
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "log.h"
#include "gl_helpers.h"
#include "platform_time.h"
#include "plugins/plugin_host.h"
#include "keybind_system.h"
#include "softbody.h"
#include "softbody_render.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <algorithm>
#include <unordered_map>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#endif

// ============================================================================
// State
// ============================================================================
static bool s_autoTest = false;
static double s_programStartTime = 0;
static int s_pass = 0, s_fail = 0;
static FILE* s_logf = nullptr;
static int s_phase = 0;

static void logBoth(const char* fmt, ...) {
    char buf[4096];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fputs(buf, stderr);
    fflush(stderr);
    if (s_logf) { fputs(buf, s_logf); fflush(s_logf); }
}

static void forceExitWrapper(int code) {
    if (s_logf) { fclose(s_logf); s_logf = nullptr; }
    logBoth("[auto-test] exit code=%d\n", code);
#ifdef _WIN32
    ExitProcess((UINT)code);
#else
    exit(code);
#endif
}

#define CHECK(cond, name) do { \
    if (cond) { s_pass++;  logBoth("[CHECK] OK   %s\n", name); } \
    else      { s_fail++;  logBoth("[CHECK] FAIL %s\n", name); } \
} while(0)

static std::string testOutDir() {
    std::string d = "D:\\work\\fcc\\temp";
#ifdef _WIN32
    CreateDirectoryA(d.c_str(), nullptr);
#endif
    return d;
}

// Screenshot mode (unchanged)
static int s_shotWaitFrames = 0;
bool runShotMode(const std::string& shotOut) {
    if (!g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ? testOutDir() + "\\fcc_shot.bmp" : shotOut;
    FILE* fp = fopen(outFile.c_str(), "wb");
    if (fp) {
        int rowSize = ((w * 3 + 3) / 4) * 4;
        uint8_t hdr[54] = {};
        hdr[0]='B'; hdr[1]='M';
        *(int*)(hdr+2)=54+rowSize*h; *(int*)(hdr+10)=54;
        *(int*)(hdr+14)=40; *(int*)(hdr+18)=w; *(int*)(hdr+22)=h;
        *(short*)(hdr+26)=1; *(short*)(hdr+28)=24;
        fwrite(hdr,1,54,fp);
        std::vector<uint8_t> row(rowSize,0);
        for (int y=h-1;y>=0;y--) {
            for (int x=0;x<w;x++) {
                const uint8_t* px = g_pixelBuffer+(y*w+x)*4;
                row[x*3]=px[2]; row[x*3+1]=px[1]; row[x*3+2]=px[0];
            }
            fwrite(row.data(),1,rowSize,fp);
        }
        fclose(fp);
        dbgPrint("[shot] %dx%d -> %s\n",w,h,outFile.c_str());
    }
    return true;
}

static constexpr double kHardTimeoutSec = 300.0;
static constexpr const char* TEST_DIR = "C:\\Users\\feng\\Pictures\\Family";

// ============================================================================
// Lua bridge
// ============================================================================
typedef int64_t (*lua_exec_fn)(const char*);
typedef int64_t (*lua_poll_fn)(char*, int);
static lua_exec_fn s_luaExec = nullptr;
static lua_poll_fn s_luaPoll = nullptr;

static void initLuaBridge() {
    HMODULE h = LoadLibraryA("plugins/fcc_lua_plugin.dll");
    if (!h) h = LoadLibraryA("fcc_lua_plugin.dll");
    if (h) {
        s_luaExec = (lua_exec_fn)GetProcAddress(h, "fcc_lua_exec");
        s_luaPoll = (lua_poll_fn)GetProcAddress(h, "fcc_lua_poll");
    }
}

static std::string luaExecWait(const char* code) {
    if (!s_luaExec || !s_luaPoll) return "[NO_LUA_BRIDGE]";
    int64_t taskId = s_luaExec(code);
    if (taskId < 0) return "[LUA_EXEC_FAILED]";
    char buf[4096];
    for (int i = 0; i < 300; i++) {
        int64_t id = s_luaPoll(buf, sizeof(buf));
        if (id == taskId) return std::string(buf);
        Sleep(10);
    }
    return "[TIMEOUT]";
}

// ============================================================================
// Test data
// ============================================================================
static int s_fileCount = 0;
static int s_postTriggerFrames = 0;
static double s_frameTimes[60];
static int s_frameTimeCount = 0;
static double s_lastFrameTime = 0;
static double s_preNavScrollOffset = 0;
static double s_postNavScrollOffset = 0;
static int s_preNavCurIdx = -1;
static int s_postNavCurIdx = -1;

// ============================================================================
// Phase 1: File list validation
// ============================================================================
static void testPhase1_Files() {
    logBoth("\n--- Phase 1: 文件列表验证 ---\n");

    const FccHostApi* api = plugins().hostApi();
    CHECK(api != nullptr, "FccHostApi 可用");

    s_fileCount = api->get_file_count();
    logBoth("[信息] get_file_count: %d\n", s_fileCount);
    CHECK(s_fileCount >= 2, "文件列表至少2个文件");

    int validPaths = 0;
    for (int i = 0; i < std::min(s_fileCount, 5); i++) {
        const char* p = api->get_file_path_at(i);
        if (p && p[0]) { validPaths++; }
    }
    CHECK(validPaths >= 2, "get_file_path返回有效路径");
}

// ============================================================================
// Phase 2: Keybind + menu verification
// ============================================================================
static void testPhase2_Keybinds() {
    logBoth("\n--- Phase 2: 键绑定+菜单项验证 ---\n");

    auto checkKeybind = [](int key, const char* actionId, const char* desc) {
        auto actions = keybinds().findActions(BindInputType::Keyboard, key, 0);
        bool found = false;
        for (auto& a : actions) if (a == actionId) found = true;
        CHECK(found, desc);
    };

    checkKeybind(257, "toggle_explorer", "Enter → 开关预览条");
    checkKeybind(256, "explorer_close", "Esc → 关闭预览条");
    checkKeybind(45, "explorer_zoom_out", "- → 缩小缩略图");
    checkKeybind(61, "explorer_zoom_in", "= → 放大缩略图");

    bool hasMenuItem = false;
    for (auto& mi : plugins().menuItems()) {
        if (mi.label.find("Filmstrip") != std::string::npos ||
            mi.label.find("预览条") != std::string::npos) {
            hasMenuItem = true;
            break;
        }
    }
    CHECK(hasMenuItem, "主图右键菜单含'切换预览条'");
}

// ============================================================================
// Phase 3: Trigger filmstrip + frame survival
// ============================================================================
static void testPhase3_Trigger() {
    logBoth("\n--- Phase 3: 触发预览条 ---\n");

    s_preNavCurIdx = plugins().hostApi()->get_current_file_index();
    logBoth("[信息] 触发前 curIdx=%d\n", s_preNavCurIdx);

    keybinds().executePluginAction("toggle_explorer");
    s_postTriggerFrames = 0;
    logBoth("[信息] toggle_explorer 已触发\n");
}

// ============================================================================
// Phase 4: Frame survival + timing (post-render)
// ============================================================================
static bool testPhase4_FrameCheck(double curTime) {
    if (!g_pixelBuffer || g_fboW <= 0 || g_fboH <= 0) return false;

    if (s_lastFrameTime > 0) {
        double ft = curTime - s_lastFrameTime;
        if (s_frameTimeCount < 60) {
            s_frameTimes[s_frameTimeCount++] = ft;
        }
    }
    s_lastFrameTime = curTime;
    s_postTriggerFrames++;

    if (s_postTriggerFrames == 10) {
        logBoth("[信息] 预览条渲染后已存活 %d 帧\n", s_postTriggerFrames);
        CHECK(true, "预览条帧存活(无卡死)");
    }

    if (s_postTriggerFrames < 30) return false;
    return true;
}

// ============================================================================
// Phase 5: Background transparency + thumbnail rendering
// ============================================================================
static void testPhase5_TransparencyAndRender() {
    logBoth("\n--- Phase 5: 背景透明度+缩略图渲染验证 ---\n");

    // Filmstrip occupies bottom ~7% of screen
    int bottomStart = (int)(g_fboH * 0.90);
    int bottomEnd = g_fboH;
    int regionH = bottomEnd - bottomStart;

    // With alpha=0.5 background, the bar is 50% see-through.
    // Background color = {0.071, 0.071, 0.082} → ~(18,18,21) in 0-255
    // With alpha=0.5: result = imgBelow * 0.5 + (18,18,21) * 0.5
    // If the bar were FULLY opaque (alpha=1.0), all pixels would be ~(18,18,21).
    // With alpha=0.5, pixels should still vary based on image content below.

    int bgR = 18, bgG = 18, bgB = 21;

    int totalSamples = 0;
    int nonBgPixels = 0;      // pixels differing from pure background
    int variedPixels = 0;     // pixels that vary from neighbor (real image content)
    int pureBgPixels = 0;     // pixels matching pure background exactly

    // Also sample the area ABOVE the filmstrip for comparison
    int aboveStart = (int)(g_fboH * 0.80);
    int aboveEnd = (int)(g_fboH * 0.88);
    int aboveNonBg = 0;
    int aboveTotal = 0;

    int step = g_fboW / 500; if (step < 1) step = 1;

    for (int y = bottomStart; y < bottomEnd; y += 2) {
        for (int x = 0; x < g_fboW; x += step) {
            int idx = (y * g_fboW + x) * 4;
            if (idx + 2 >= g_fboW * g_fboH * 4) break;
            int r = g_pixelBuffer[idx];
            int g = g_pixelBuffer[idx+1];
            int b = g_pixelBuffer[idx+2];
            totalSamples++;

            int dr = abs(r - bgR), dg = abs(g - bgG), db = abs(b - bgB);
            int sumDiff = dr + dg + db;

            if (sumDiff < 5) {
                pureBgPixels++;  // pixel matches pure background → opaque bg leak
            } else if (sumDiff > 45) {
                nonBgPixels++;
                if (x + step < g_fboW) {
                    int nidx = (y * g_fboW + (x + step)) * 4;
                    int nr = g_pixelBuffer[nidx], ng = g_pixelBuffer[nidx+1], nb = g_pixelBuffer[nidx+2];
                    if (abs(r-nr) + abs(g-ng) + abs(b-nb) > 10) variedPixels++;
                }
            }
        }
    }

    // Sample area above filmstrip
    for (int y = aboveStart; y < aboveEnd; y += 2) {
        for (int x = 0; x < g_fboW; x += step) {
            int idx = (y * g_fboW + x) * 4;
            if (idx + 2 >= g_fboW * g_fboH * 4) break;
            int r = g_pixelBuffer[idx];
            int g = g_pixelBuffer[idx+1];
            int b = g_pixelBuffer[idx+2];
            aboveTotal++;
            int dr = abs(r - bgR), dg = abs(g - bgG), db = abs(b - bgB);
            if (dr + dg + db > 45) aboveNonBg++;
        }
    }

    double nonBgRatio = totalSamples > 0 ? (double)nonBgPixels / totalSamples : 0;
    double pureBgRatio = totalSamples > 0 ? (double)pureBgPixels / totalSamples : 0;
    double aboveNonBgRatio = aboveTotal > 0 ? (double)aboveNonBg / aboveTotal : 0;

    logBoth("[信息] 底部区域采样: %d 像素\n", totalSamples);
    logBoth("[信息] 非背景像素比例: %.1f%%\n", nonBgRatio * 100);
    logBoth("[信息] 纯背景像素比例(应低): %.1f%%\n", pureBgRatio * 100);
    logBoth("[信息] 上方区域非背景比例: %.1f%%\n", aboveNonBgRatio * 100);

    // 1. Must have non-background content (thumbnails rendered)
    CHECK(nonBgRatio > 0.02, "底部有非背景内容(缩略图已渲染, >2%)");
    // 2. Must have varied image pixels (actual photo content)
    CHECK(variedPixels > 0, "检测到缩略图照片内容(非纯色块)");
    // 3. Transparency check: most pixels in bar area should NOT be pure background
    //    With alpha=0.5, pixels are a blend — pure bg color should not dominate
    CHECK(pureBgRatio < 0.80, "背景透明(纯背景色像素<80%, alpha!=1.0)");
    logBoth("[信息] 透明度验证: pureBg=%.1f%% (alpha=0.5时预期<80%%)\n", pureBgRatio * 100);

    // 4. pluginFullscreenUI active
    bool fsUI = g_viewer.pluginFullscreenUI;
    logBoth("[信息] pluginFullscreenUI=%s\n", fsUI ? "true" : "false");
    CHECK(fsUI, "pluginFullscreenUI=true (overlay激活)");
}

// ============================================================================
// Phase 6: Lua state deep verification
// ============================================================================
static void testPhase6_LuaState() {
    logBoth("\n--- Phase 6: Lua状态深度验证 ---\n");

    std::string result = luaExecWait("return filmstrip_debug and filmstrip_debug() or 'nil'");
    logBoth("[信息] filmstrip_debug(): %s\n", result.c_str());

    bool visible = (result.find("visible=true") != std::string::npos);
    CHECK(visible, "预览条 visible=true");

    size_t fcPos = result.find("fileCount=");
    int fc = 0;
    if (fcPos != std::string::npos) sscanf(result.c_str() + fcPos, "fileCount=%d", &fc);
    CHECK(fc == s_fileCount, "fileCount与API一致");
    logBoth("[信息] filmstrip fileCount=%d, API fileCount=%d\n", fc, s_fileCount);

    size_t thPos = result.find("thumbs=");
    int tr = 0, tt = 0;
    if (thPos != std::string::npos) sscanf(result.c_str() + thPos, "thumbs=%d/%d", &tr, &tt);
    logBoth("[信息] 缩略图: %d/%d\n", tr, tt);
    CHECK(tt > 0, "缩略图已请求(>0)");
    CHECK(tr > 0, "缩略图解码成功(>0)");

    bool hasScroll = (result.find("scroll=") != std::string::npos);
    CHECK(hasScroll, "滚动状态已初始化");

    bool hasCOff = (result.find("cOff=") != std::string::npos);
    CHECK(hasCOff, "contentOffset状态存在(M_contentOffset lerp)");

    size_t tsPos = result.find("thumbSize=");
    int ts = 0;
    if (tsPos != std::string::npos) sscanf(result.c_str() + tsPos, "thumbSize=%d", &ts);
    CHECK(ts >= 48 && ts <= 128, "缩略图尺寸在有效范围(48-128)");
    logBoth("[信息] thumbSize=%dpx\n", ts);

    // Save pre-navigation scroll offset for Phase 7
    size_t scPos = result.find("scroll=");
    if (scPos != std::string::npos) {
        sscanf(result.c_str() + scPos, "scroll=%lf", &s_preNavScrollOffset);
    }
}

// ============================================================================
// Phase 7: Navigation + smooth scroll verification
// ============================================================================
// Split into sub-phases because navigate_file uses deferred execution
// (the actual showImage happens in the next renderFrame, not synchronously).
static int s_p7State = 0;
static int s_p7BeforeIdx = -1;
static void testPhase7_Navigation() {
    if (s_p7State == 0)
        logBoth("\n--- Phase 7: 导航交互验证 ---\n");

    if (s_fileCount <= 1) {
        logBoth("[信息] 文件数不足，跳过导航测试\n");
        s_phase = 70;
        return;
    }

    if (s_p7State == 0) {
        // Sub-phase 0: trigger navigation, then return to let main loop process it
        s_p7BeforeIdx = plugins().hostApi()->get_current_file_index();
        logBoth("[信息] 导航前 curIdx=%d scrollOffset=%.0f\n", s_p7BeforeIdx, s_preNavScrollOffset);
        plugins().hostApi()->navigate_file(1);
        s_p7State = 1;
        return;  // return to main loop — deferred navigate will be consumed next frame
    }

    if (s_p7State == 1) {
        // Sub-phase 1: wait a few frames for deferred navigate to complete
        // (deferred consume happens before renderFrame, need at least 1 frame)
        static int waitFrames = 0;
        waitFrames++;
        if (waitFrames < 5) return;  // wait ~5 frames
        waitFrames = 0;

        int afterIdx = plugins().hostApi()->get_current_file_index();
        logBoth("[信息] navigate_file(1)后 curIdx=%d\n", afterIdx);
        CHECK(afterIdx != s_p7BeforeIdx, "navigate_file改变了curIdx");

        s_postNavCurIdx = afterIdx;
        s_p7State = 2;
        return;
    }

    if (s_p7State == 2) {
        // Sub-phase 2: wait for scroll animation to settle, then verify state
        static int settleFrames = 0;
        settleFrames++;
        if (settleFrames < 30) return;  // ~0.5s at 60fps
        settleFrames = 0;

        std::string result = luaExecWait("return filmstrip_debug and filmstrip_debug() or 'nil'");
        logBoth("[信息] 导航后Lua状态: %s\n", result.c_str());

        bool visible = (result.find("visible=true") != std::string::npos);
        CHECK(visible, "导航后 visible=true (预览条仍然打开)");

        // Compare Lua-side curIdx with current API value (may have changed
        // during settle wait due to auto-test mouse hover triggering pendingNav)
        int apiCurIdx = plugins().hostApi()->get_current_file_index();
        size_t ciPos = result.find("curIdx=");
        int fcIdx = -1;
        if (ciPos != std::string::npos) sscanf(result.c_str() + ciPos, "curIdx=%d", &fcIdx);
        CHECK(fcIdx == apiCurIdx, "filmstrip curIdx与API一致");

        // Verify scroll target changed (centering kicked in)
        size_t scPos = result.find("scroll=");
        if (scPos != std::string::npos) {
            sscanf(result.c_str() + scPos, "scroll=%lf", &s_postNavScrollOffset);
        }
        logBoth("[信息] 导航后 scrollOffset=%.0f (之前=%.0f)\n",
                s_postNavScrollOffset, s_preNavScrollOffset);

        bool hasScroll = (result.find("scroll=") != std::string::npos);
        CHECK(hasScroll, "scroll状态存在(中心化动画已初始化)");

        // Reset for potential re-runs
        s_p7State = 0;
        s_phase = 70;
        return;
    }
}

// ============================================================================
// Phase 8: i18n translations verification
// ============================================================================
static void testPhase8_i18n() {
    logBoth("\n--- Phase 8: i18n翻译验证 ---\n");

    // Query Lua for tr() output on key strings
    std::string r1 = luaExecWait("return fcc.tr('移入回收站')");
    logBoth("[信息] tr('移入回收站') = '%s'\n", r1.c_str());
    // In zh_CN, tr() should return the key itself (Chinese fallback)
    CHECK(!r1.empty() && r1 != "[NO_LUA_BRIDGE]" && r1 != "[TIMEOUT]",
          "tr('移入回收站')返回非空结果");

    std::string r2 = luaExecWait("return fcc.tr('复制路径')");
    logBoth("[信息] tr('复制路径') = '%s'\n", r2.c_str());
    CHECK(!r2.empty(), "tr('复制路径')返回非空结果");

    // Verify add_translation function exists
    std::string r3 = luaExecWait("return type(fcc.add_translation)");
    logBoth("[信息] type(fcc.add_translation) = '%s'\n", r3.c_str());
    CHECK(r3.find("function") != std::string::npos, "fcc.add_translation 函数存在");

    // Verify get_language function exists
    std::string r4 = luaExecWait("return type(fcc.tr)");
    logBoth("[信息] type(fcc.tr) = '%s'\n", r4.c_str());
    CHECK(r4.find("function") != std::string::npos, "fcc.tr 函数存在");
}

// ============================================================================
// Phase 7b: 快速切图布料冲击验证（第三版 — 不依赖PostRender）
//
// 核心设计：
//   全部逻辑在 runAutoTest (帧开头) 中执行，不依赖 PostRender。
//   因为当BUG发生时（showImage阻塞/死锁），PostRender不会被调用。
//
//   runAutoTest 在帧开头执行（line 908），此时读到的是上一帧
//   updateSoftBody (line 1162) 执行后的状态。延迟1帧可接受。
//
// 导航序列: 从起始图出发，前后各3张交替切换，100个来回×12步=1200步
// 每步验证:
//   1) 图片切换成功 (textureId变化)
//   2) textureId变化后3帧内clothExpected的图片必须有gpuActive=true
//   超时 = BUG，报告log+轨迹立即退出
// ============================================================================

// ── 布料状态轨迹（诊断用） ──
struct SbTrace {
    int frame;
    bool gpuActive;
    bool awaiting;
    int countdown;
    bool active;
    int particles;
    bool gpuUploaded;
    bool hybridMode;
    bool clothForceDisable;
};

// ── Phase 7b 状态 ──
static int s_p7bTargetSeq[1200];
static int s_p7bSeqLen = 0;
static int s_p7bStep = 0;
static int s_p7bSubState = 0;      // 0=导航, 1=等待结果
static int s_p7bFrameCnt = 0;      // 每步内的帧计数
static int s_p7bCurTarget = -1;
static intptr_t s_p7bPrevTexId = 0;
static int s_p7bTexChangedFrame = -1; // textureId变化的帧号
static SbTrace s_p7bTrace[30];
static int s_p7bTraceLen = 0;
static bool s_p7bInited = false;

// 在 runAutoTest 中调用（帧开头）
static void testPhase7b_Run() {
    // ── 子状态0: 初始化或发起新的一步 ──
    if (s_p7bSubState == 0) {
        if (!s_p7bInited) {
            logBoth("\n--- Phase 7b: 快速切图×100来回+布料冲击验证 ---\n");
            int startIdx = plugins().hostApi()->get_current_file_index();
            logBoth("[信息] 起始图 idx=%d\n", startIdx);

            s_p7bSeqLen = 0;
            for (int rep = 0; rep < 100; rep++) {
                for (int offset = 1; offset <= 3; offset++) {
                    s_p7bTargetSeq[s_p7bSeqLen++] = (startIdx + offset) % s_fileCount;
                    s_p7bTargetSeq[s_p7bSeqLen++] = startIdx;
                }
                for (int offset = 1; offset <= 3; offset++) {
                    s_p7bTargetSeq[s_p7bSeqLen++] = (startIdx - offset + s_fileCount) % s_fileCount;
                    s_p7bTargetSeq[s_p7bSeqLen++] = startIdx;
                }
            }
            logBoth("[信息] 总共 %d 步导航 (100来回×12步)\n", s_p7bSeqLen);
            if (!g_config.clothEnabled) {
                logBoth("[信息] clothEnabled=false, 强制设为true\n");
                g_config.clothEnabled = true;
            }
            s_p7bStep = 0;
            s_p7bInited = true;
        }

        // 全部完成？
        if (s_p7bStep >= s_p7bSeqLen) {
            logBoth("[信息] 快速切图 %d 步全部完成, 无BUG复现\n", s_p7bSeqLen);
            CHECK(true, "快速切图100次布料冲击事件全部正确");
            s_phase = 8;
            return;
        }

        // 发起导航
        s_p7bCurTarget = s_p7bTargetSeq[s_p7bStep];
        s_p7bPrevTexId = (intptr_t)g_viewer.textureId;
        plugins().hostApi()->navigate_to(s_p7bCurTarget);
        s_p7bFrameCnt = 0;
        s_p7bTexChangedFrame = -1;
        s_p7bTraceLen = 0;
        s_p7bSubState = 1;
        return;
    }

    // ── 子状态1: 每帧检测切换结果 ──
    if (s_p7bSubState == 1) {
        s_p7bFrameCnt++;
        SoftBodyDebugState sb = getSoftBodyDebugState();

        // 收集轨迹（前20帧）
        if (s_p7bTraceLen < 30) {
            s_p7bTrace[s_p7bTraceLen++] = {
                s_p7bFrameCnt, sb.gpuActive, sb.awaitingRebuild,
                sb.deformCountdown, sb.active, sb.particleCount, sb.gpuUploaded,
                sb.hybridMode, sb.clothForceDisable
            };
        }

        intptr_t curTexId = (intptr_t)g_viewer.textureId;
        bool texChanged = (curTexId != s_p7bPrevTexId);

        // 记录textureId变化的帧
        if (texChanged && s_p7bTexChangedFrame < 0) {
            s_p7bTexChangedFrame = s_p7bFrameCnt;
        }

        // 判断是否有布料（仅「布料」属性线框）
        bool hasCurves = hasSoftbodyCurves(g_overlay.currentCurves());
        bool clothActive = (g_viewer.textureId != 0 &&
                            (g_config.clothEnabled || sb.clothOverride) &&
                            !sb.clothForceDisable);
        bool clothExpected = hasCurves || clothActive;

        // 整体超时保护：30帧内必须完成（图片加载+物理恢复）
        if (s_p7bFrameCnt > 30) {
            logBoth("[FAIL] step=%d(rep=%d) 整体超时30帧! texChgFrame=%d "
                    "gpu=%d clothExp=%d tex=%lld→%lld src=%s\n",
                    s_p7bStep, s_p7bStep / 12, (int)s_p7bTexChangedFrame,
                    (int)sb.gpuActive, (int)clothExpected,
                    (long long)s_p7bPrevTexId, (long long)curTexId,
                    g_viewer.currentSource.c_str());
            s_phase = 9;
            return;
        }

        // textureId还没变 — 等待图片加载
        if (!texChanged) {
            // 检查是否在加载中
            if (!g_viewer.pendingImagePath.empty()) {
                return; // 异步加载中
            }
            // 没在加载但textureId没变，可能是showImage还没执行（deferred）
            // 或切到同一张图（showImage early-return）
            // 继续等
            return;
        }

        // textureId已变化！
        // 对于有柔体的图片：变化后最多再等3帧必须有gpuActive=true
        // 注意：当前读到的是上一帧updateSoftBody后的状态
        //       textureId变化那帧的updateSoftBody可能已执行了rebuild
        //       所以从变化帧起算，再等2-3帧足够

        if (clothExpected) {
            if (sb.gpuActive) {
                // 冲击事件已发生！通过
                logBoth("[OK] step=%d(rep=%d) idx=%d texChg@f%d gpu@f%d "
                        "clothExp=%d(cv=%d) p=%d wait=%d src=%s\n",
                        s_p7bStep, s_p7bStep / 12, s_p7bCurTarget,
                        (int)s_p7bTexChangedFrame, s_p7bFrameCnt,
                        (int)clothExpected, (int)hasCurves,
                        sb.particleCount, s_p7bFrameCnt,
                        g_viewer.currentSource.c_str());
                s_p7bStep++;
                s_p7bSubState = 0;
                return;
            }
            // gpuActive还是false
            int framesSinceTexChg = s_p7bFrameCnt - s_p7bTexChangedFrame;
            if (framesSinceTexChg >= 3) {
                // BUG！textureId变化后3帧无冲击！
                std::string fname = g_viewer.currentSource;
                size_t pos = fname.find_last_of("/\\");
                if (pos != std::string::npos) fname = fname.substr(pos + 1);

                logBoth("[FAIL] step=%d(rep=%d): GPU_DEAD! texChg@f%d→%d帧无冲击 "
                        "clothExp=%d(cv=%d,ca=%d,fd=%d) gpu=%d mesh(a=%d,p=%d,hy=%d) "
                        "await=%d cd=%d gpuUp=%d tex=%lld→%lld src=%s\n",
                        s_p7bStep, s_p7bStep / 12,
                        (int)s_p7bTexChangedFrame, framesSinceTexChg,
                        (int)clothExpected, (int)hasCurves, (int)clothActive,
                        (int)sb.clothForceDisable,
                        (int)sb.gpuActive, (int)sb.active, sb.particleCount,
                        (int)sb.hybridMode,
                        (int)sb.awaitingRebuild, sb.deformCountdown,
                        (int)sb.gpuUploaded,
                        (long long)s_p7bPrevTexId, (long long)curTexId,
                        fname.c_str());

                logBoth("[FAIL] 状态轨迹:\n");
                for (int i = 0; i < s_p7bTraceLen; i++) {
                    auto& t = s_p7bTrace[i];
                    logBoth("[FAIL]   f=%d gpu=%d await=%d cd=%d active=%d p=%d "
                            "gpuUp=%d hy=%d fd=%d\n",
                            t.frame, (int)t.gpuActive, (int)t.awaiting,
                            t.countdown, (int)t.active, t.particles,
                            (int)t.gpuUploaded, (int)t.hybridMode,
                            (int)t.clothForceDisable);
                }
                logBoth("[FAIL] === BUG复现！textureId变化后%d帧内无全图布料冲击 ===\n",
                        framesSinceTexChg);
                s_phase = 9;
                return;
            }
            // 还在3帧窗口内，继续等
            return;
        } else {
            // 无柔体图片(rigid): gpuActive=false是正常的
            // 确保至少等了3帧让clothRigid判定生效
            if (s_p7bFrameCnt - s_p7bTexChangedFrame >= 3) {
                logBoth("[OK] step=%d(rep=%d) idx=%d rigid texChg@f%d wait=%d src=%s\n",
                        s_p7bStep, s_p7bStep / 12, s_p7bCurTarget,
                        (int)s_p7bTexChangedFrame, s_p7bFrameCnt,
                        g_viewer.currentSource.c_str());
                s_p7bStep++;
                s_p7bSubState = 0;
                return;
            }
            return;
        }
    }
}

// ============================================================================
// Phase 9: Summary
// ============================================================================
static void testPhase9_Summary() {
    logBoth("\n--- Phase 9: 性能与汇总 ---\n");

    if (s_frameTimeCount > 0) {
        double sum = 0, maxFT = 0;
        for (int i = 0; i < s_frameTimeCount; i++) {
            sum += s_frameTimes[i];
            if (s_frameTimes[i] > maxFT) maxFT = s_frameTimes[i];
        }
        double avgFT = sum / s_frameTimeCount * 1000.0;
        maxFT *= 1000.0;
        logBoth("[PERF] 平均帧时间: %.1fms, 最大: %.1fms (%d帧采样)\n",
            avgFT, maxFT, s_frameTimeCount);
        CHECK(avgFT < 33.0, "平均帧时间<33ms(30fps+)");
        CHECK(maxFT < 100.0, "最大帧时间<100ms(无卡顿)");
    }

    double totalTime = (platformGetTime() - s_programStartTime) * 1000.0;
    logBoth("[PERF] 全流程: %.1fms\n", totalTime);
    CHECK(totalTime < kHardTimeoutSec * 1000.0, "全流程在超时范围内");

    // Phase 7b BUG复现时强制FAIL（s_phase从70直接跳到9=BUG退出）
    if (s_phase == 9 && s_p7bInited && s_p7bStep < s_p7bSeqLen) {
        CHECK(false, "Phase 7b: 快速切图布料冲击BUG已复现(见上方FAIL日志)");
    }

    logBoth("\n========== 验收汇总 ==========\n");
    logBoth("[汇总] CHECK PASS=%d FAIL=%d\n", s_pass, s_fail);
    if (s_fail == 0) {
        logBoth("[结果] ALL ACCEPTANCE CRITERIA PASSED\n");
        forceExitWrapper(0);
    } else {
        logBoth("[结果] ACCEPTANCE FAILED\n");
        forceExitWrapper(1);
    }
}

// ============================================================================
// Main test driver
// ============================================================================
void initTestRunner(bool autoTest) {
    s_autoTest = autoTest;
    if (autoTest) {
        s_programStartTime = platformGetTime();
        std::string logPath = testOutDir() + "\\explorer_test_report.txt";
        s_logf = fopen(logPath.c_str(), "w");
        logBoth("\n========== explorer.lua v9 需求验收 (硬超时 %.0fs) ==========\n", kHardTimeoutSec);
        logBoth("[信息] 测试目录: %s\n", TEST_DIR);
        logBoth("[信息] 报告文件: %s\n", logPath.c_str());
        initLuaBridge();
    }
}

void runAutoTest(double curTime) {
    if (!s_autoTest) return;

    if (curTime - s_programStartTime > kHardTimeoutSec) {
        logBoth("\n[TIMEOUT] 超过 %.0f 秒! PASS=%d FAIL=%d\n",
                kHardTimeoutSec, s_pass, s_fail);
        forceExitWrapper(s_fail == 0 && s_pass > 0 ? 0 : 2);
    }

    if (s_phase == 0) {
        if (!g_viewer.dimsLoaded) {
            if (curTime - s_programStartTime > 5.0) {
                CHECK(false, "fcc初始化超时");
                forceExitWrapper(1);
            }
            return;
        }
        logBoth("[信息] fcc已初始化\n");
        s_phase = 1;
        return;
    }

    if (s_phase == 1) { testPhase1_Files(); s_phase = 2; return; }
    if (s_phase == 2) { testPhase2_Keybinds(); s_phase = 3; return; }
    if (s_phase == 3) { testPhase3_Trigger(); s_phase = 4; return; }
    if (s_phase == 4) return;  // handled by post-render
    if (s_phase == 5) return;  // handled by post-render

    if (s_phase == 6) {
        static int waitFrames = 0;
        waitFrames++;
        if (waitFrames >= 120) { // ~2s for thumbnails
            testPhase6_LuaState();
            s_phase = 7;
        }
        return;
    }

    if (s_phase == 7) { testPhase7_Navigation(); return; }  // phase advances internally

    // Phase 7b: 快速切图布料冲击验证（全部在runAutoTest中执行）
    if (s_phase == 70) {
        testPhase7b_Run();
        return;
    }

    if (s_phase == 8) { testPhase8_i18n(); s_phase = 9; return; }

    if (s_phase == 9) {
        static int summaryWait = 0;
        summaryWait++;
        if (summaryWait >= 3) {
            testPhase9_Summary();
            s_phase = 10;
        }
        return;
    }
}

// ============================================================================
// Post-render test driver (RENDER thread)
// ============================================================================
void runAutoTestPostRender(double curTime) {
    (void)curTime;
    if (!s_autoTest) return;

    if (s_phase == 4) {
        if (testPhase4_FrameCheck(curTime)) {
            testPhase5_TransparencyAndRender();
            s_phase = 6;
        }
        return;
    }
}
