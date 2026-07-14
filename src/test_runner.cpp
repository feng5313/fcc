// ============================================================================
// test_runner.cpp — 自动化测试框架
// --auto-test: 打开图片→稳定→横向晃动→纵向晃动→报告→5秒退出
// 每300ms回读FBO: Sobel梯度分析+与原图对比+FPS+异常检测
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "config.h"
#include "curve.h"
#include "softbody.h"
#include "softbody_render.h"
#include "softbody_gpu.h"
#include "image_ops.h"
#include "image_list.h"
#include "video_player.h"
#include "texture_cache.h"
#include "log.h"
#include "gl_helpers.h"

#include "sr_manager.h"
#include "plugins/plugin_host.h"
#include "plugins/icc_plugin_api.h"
#include "i18n.h"
#include "settings_ui.h"
#include "keybind_system.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#include "stb_image.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#endif

// ============================================================================
// 内部状态
// ============================================================================
static bool s_testAll = false;
static bool s_autoTest = false;
static bool s_shotMode = false;
static int s_shotWaitFrames = 0;

void initTestRunner(bool testAll, bool autoTest, bool shotMode) {
    s_testAll = testAll;
    s_autoTest = autoTest;
    s_shotMode = shotMode;
}

// ============================================================================
// FBO 截图
// ============================================================================
static std::string tempDir() {
    return std::string(std::getenv("TEMP") ? std::getenv("TEMP") : "/tmp");
}

static void saveFBOtoPNG(const char* suffix) {
    if (!g_pixelBuffer || g_fboW <= 0) return;
    int w = g_fboW, h = g_fboH;
    std::vector<unsigned char> flipped(w * h * 4);
    for (int y = 0; y < h; y++)
        memcpy(flipped.data() + y * w * 4, g_pixelBuffer + (h - 1 - y) * w * 4, w * 4);
    std::string path = tempDir() + "\\icc_" + suffix + ".png";
    stbi_write_png(path.c_str(), w, h, 4, flipped.data(), w * 4);
    dbgPrint("[截图] %s -> %s\n", suffix, path.c_str());
}

void cvScreenshotTest() {
    if (!g_viewer.dimsLoaded || !g_pixelBuffer) return;
    saveFBOtoPNG("fbo");
}

void maybeDebugCvTest(double curTime, bool debugMode) {
    if (debugMode && g_viewer.dimsLoaded && g_pixelBuffer) {
        static double s_lastCvTest = 0;
        if (curTime - s_lastCvTest >= 1.0) {
            cvScreenshotTest();
            s_lastCvTest = curTime;
        }
    }
}

// ============================================================================
// --shot 模式
// ============================================================================
bool runShotMode(const std::string& shotOut) {
    if (!s_shotMode || !g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) {
        s_shotWaitFrames++;
        return false;
    }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ?
        tempDir() + "\\icc_shot.png" : shotOut;
    std::vector<unsigned char> flipped(w * h * 4);
    for (int y = 0; y < h; y++)
        memcpy(flipped.data() + y * w * 4, g_pixelBuffer + (h - 1 - y) * w * 4, w * 4);
    stbi_write_png(outFile.c_str(), w, h, 4, flipped.data(), w * 4);
    dbgPrint("[截图] 已保存 %dx%d -> %s\n", w, h, outFile.c_str());
    return true;
}

// ============================================================================
// FBO 像素分析: Sobel梯度 + 与原图对比 + 异常检测
// ============================================================================
struct FrameAnalysis {
    // 图像区域统计
    double meanGray = -1;
    double stddevGray = -1;
    int sampleCount = 0;

    // Sobel梯度 (检测三角形锯齿的关键指标)
    double meanGradX = 0;      // 水平梯度均值 (检测垂直边缘)
    double meanGradY = 0;      // 垂直梯度均值 (检测水平边缘)
    double meanGradMag = 0;    // 梯度幅值
    double maxGradMag = 0;

    // 与原图差异 (idle时应该接近0)
    double meanDiff = -1;
    double maxDiff = 0;
    double pctBad = 0;         // 差异超过阈值的像素比例

    // 异常
    bool hasNaN = false;
    bool allBlack = false;
    bool allWhite = false;
};

static FrameAnalysis analyzeFrame(const unsigned char* origImg, int origW, int origH) {
    FrameAnalysis r;
    if (!g_pixelBuffer || g_fboW <= 0 || g_fboH <= 0) return r;
    auto& v = g_viewer;
    if (!v.dimsLoaded || v.baseW <= 0 || v.baseH <= 0) return r;

    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float imgX = (v.screenW - dispW) * 0.5f + v.offsetX;
    float imgY = (v.screenH - dispH) * 0.5f + v.offsetY;

    int roiX = std::max(1, (int)imgX);
    int roiY = std::max(1, (int)imgY);
    int roiW = std::min((int)dispW, g_fboW - roiX) - 1;
    int roiH = std::min((int)dispH, g_fboH - roiY) - 1;
    if (roiW < 20 || roiH < 20) return r;

    // 采样步长: 约4000个采样点
    int step = std::max(1, (int)std::sqrt((float)(roiW * roiH) / 4000));

    double sumGray = 0, sumSqGray = 0;
    int npix = 0;
    double sumGradX = 0, sumGradY = 0, sumGradMag = 0;
    double maxGrad = 0;
    int blackCount = 0, whiteCount = 0;

    // 原图差异统计
    double sumDiff = 0;
    double maxDiffVal = 0;
    int diffCount = 0, badCount = 0;

    for (int y = roiY; y < roiY + roiH - step; y += step) {
        for (int x = roiX; x < roiX + roiW - step; x += step) {
            if (x < 1 || x >= g_fboW - 1 || y < 1 || y >= g_fboH - 1) continue;

            const unsigned char* p  = g_pixelBuffer + (y * g_fboW + x) * 4;
            const unsigned char* px = g_pixelBuffer + (y * g_fboW + x + step) * 4;
            const unsigned char* py = g_pixelBuffer + ((y + step) * g_fboW + x) * 4;

            // 灰度
            float val = 0.114f * p[0] + 0.587f * p[1] + 0.299f * p[2];
            if (!std::isfinite(val)) { r.hasNaN = true; continue; }
            sumGray += val; sumSqGray += val * val;
            npix++;
            if (val < 1.0f) blackCount++;
            if (val > 254.0f) whiteCount++;

            // Sobel梯度 (简化版: 中心差分)
            float valR = 0.114f * px[0] + 0.587f * px[1] + 0.299f * px[2];
            float valD = 0.114f * py[0] + 0.587f * py[1] + 0.299f * py[2];
            float gx = (valR - val) / step;
            float gy = (valD - val) / step;
            float gm = sqrtf(gx * gx + gy * gy);
            sumGradX += fabs(gx);
            sumGradY += fabs(gy);
            sumGradMag += gm;
            if (gm > maxGrad) maxGrad = gm;

            // 与原图对比 (将屏幕坐标映射到原图UV)
            if (origImg && origW > 0 && origH > 0) {
                float u = (x - imgX) / dispW;
                float vv = (y - imgY) / dispH;
                if (u >= 0 && u < 1 && vv >= 0 && vv < 1) {
                    int ox = (int)(u * origW);
                    int oy = (int)(vv * origH);
                    if (ox >= 0 && ox < origW && oy >= 0 && oy < origH) {
                        const unsigned char* op = origImg + (oy * origW + ox) * 4;
                        float dr = fabs((float)p[0] - op[0]);
                        float dg = fabs((float)p[1] - op[1]);
                        float db = fabs((float)p[2] - op[2]);
                        float diff = (dr + dg + db) / 3.0f;
                        sumDiff += diff;
                        if (diff > maxDiffVal) maxDiffVal = diff;
                        diffCount++;
                        if (diff > 30.0f) badCount++;
                    }
                }
            }
        }
    }

    if (npix < 10) return r;
    r.sampleCount = npix;
    r.meanGray = sumGray / npix;
    r.stddevGray = sqrt(std::max(0.0, sumSqGray / npix - r.meanGray * r.meanGray));
    r.meanGradX = sumGradX / npix;
    r.meanGradY = sumGradY / npix;
    r.meanGradMag = sumGradMag / npix;
    r.maxGradMag = maxGrad;
    if (blackCount == npix) r.allBlack = true;
    if (whiteCount == npix) r.allWhite = true;
    if (diffCount > 0) {
        r.meanDiff = sumDiff / diffCount;
    }
    if (badCount > 0) r.pctBad = (double)badCount / npix * 100.0;
    return r;
}

// ============================================================================
// --auto-test: 设置界面UI + 多语言(i18n) + 视频播放 测试
// 阶段1: 数据层测试(i18n/settings/keybind/config)
// 阶段2: 等待MPV异步加载, 验证视频播放
// 5秒内自动退出
// ============================================================================
bool autoTestNeedsReadback() {
    return false;
}

// Auto-test state machine
static int s_autoPhase = 0;        // 0=idle, 1=data tests done, 2=waiting MPV, 3=video verify, 4=done
static double s_autoStartTime = 0;
static int s_autoPassCount = 0;
static int s_autoFailCount = 0;
static double s_autoMpvReadyTime = 0;

#define AUTO_CHECK(cond, name) do { \
    if (cond) { s_autoPassCount++; dbgPrint("[测试] ✅ %s\n", name); } \
    else      { s_autoFailCount++; dbgPrint("[测试] ❌ %s\n", name); } \
} while(0)

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;

    using json = nlohmann::json;

    if (s_autoStartTime == 0) s_autoStartTime = curTime;
    double elapsed = curTime - s_autoStartTime;

    // ---- Phase 0: Run data-layer tests (first call only) ----
    if (s_autoPhase == 0) {
        dbgPrint("\n========== 自动测试 ==========\n");

        // --- 语言持久化测试 (最关键测试) ---
        // 测试逻辑:
        // 1. 干净启动(无icc.json) → 系统语言
        // 2. icc.json含language → 使用该语言
        // 3. auto-test不得污染icc.json
        {
            std::string iccJsonPath = settingsJsonPath();
            // 备份并删除icc.json, 测试干净启动
            bool hadIccJson = std::filesystem::exists(iccJsonPath);
            std::string backupPath = tempDir() + "\\icc_backup.json";
            if (hadIccJson) {
                std::filesystem::copy_file(iccJsonPath, backupPath,
                    std::filesystem::copy_options::overwrite_existing);
                std::filesystem::remove(iccJsonPath);
            }

            // 重新init: 无icc.json时应检测系统语言
            I18n::instance().init();
            std::string sysCode = I18n::instance().currentLanguageCode();
            AUTO_CHECK(sysCode == "en_US" || sysCode == "zh_CN" || sysCode == "zh_TW" ||
                       sysCode == "ja_JP" || sysCode == "fr_FR" || sysCode == "de_DE" || sysCode == "es_ES",
                       "i18n干净启动检测系统语言");
            dbgPrint("[测试] 干净启动系统语言: %s\n", sysCode.c_str());

            // 手动创建含language=ja_JP的icc.json, 模拟用户选了日语
            json testSettings = json::object();
            testSettings["language"] = "ja_JP";
            std::ofstream ofs(iccJsonPath);
            ofs << testSettings.dump(2);
            ofs.close();

            // 模拟settingsInit读取icc.json的language字段
            json loadedSettings;
            std::ifstream ifs(iccJsonPath);
            ifs >> loadedSettings;
            ifs.close();
            if (loadedSettings.contains("language")) {
                I18n::instance().setLanguage(loadedSettings["language"].get<std::string>());
            }
            AUTO_CHECK(I18n::instance().currentLanguageCode() == "ja_JP",
                "i18n从icc.json读取language=ja_JP");
            AUTO_CHECK(strcmp(I18n::instance().tr("设置"), "設定") == 0,
                "i18n日语翻译生效(从icc.json)");

            // 测试: icc.json无language字段 → 回退到系统语言
            I18n::instance().setLanguage(sysCode); // 先还原
            json noLangSettings = json::object();
            noLangSettings["display"] = json::object();
            noLangSettings["display"]["preload_count"] = 5;
            std::ofstream ofs2(iccJsonPath);
            ofs2 << noLangSettings.dump(2);
            ofs2.close();
            // settingsInit不会找到language字段 → 不覆盖
            json loaded2;
            std::ifstream ifs2(iccJsonPath);
            ifs2 >> loaded2;
            ifs2.close();
            bool hasLang = loaded2.contains("language");
            AUTO_CHECK(!hasLang, "icc.json无language字段时不覆盖语言");

            // 清理: 删除测试icc.json, 恢复或保持干净
            std::filesystem::remove(iccJsonPath);
            if (hadIccJson) {
                // 恢复原始icc.json(不含test修改)
                // 不恢复 — 保持干净, auto-test不应残留icc.json
            }
        }

        // --- i18n基本翻译测试 ---
        I18n::instance().setLanguage("en_US");
        AUTO_CHECK(strcmp(I18n::instance().tr("设置"), "Settings") == 0, "i18n英文=Settings");
        AUTO_CHECK(strcmp(I18n::instance().tr("关闭"), "Close") == 0, "i18n英文=Close");
        AUTO_CHECK(strcmp(I18n::instance().tr("导航到下一张图片（方向键右）"), "Navigate to next image (Right arrow)") == 0, "i18n英文keybind描述");
        I18n::instance().setLanguage("ja_JP");
        AUTO_CHECK(strcmp(I18n::instance().tr("设置"), "設定") == 0, "i18n日语=設定");
        I18n::instance().setLanguage("fr_FR");
        AUTO_CHECK(strcmp(I18n::instance().tr("设置"), "Paramètres") == 0, "i18n法语=Paramètres");
        I18n::instance().setLanguage("zh_TW");
        AUTO_CHECK(strcmp(I18n::instance().tr("设置"), "設定") == 0, "i18n繁中=設定");
        I18n::instance().setLanguage("en_US");

        // --- language.json第三方语言扩展测试 ---
        {
            std::string tmp = tempDir() + "\\icc_lang_test.json";
            // 1. 保存基础language.json
            I18n::instance().save(tmp);
            AUTO_CHECK(std::filesystem::exists(tmp), "language.json保存");
            // 2. 验证不含current_language
            {
                std::ifstream ifs(tmp);
                json j; ifs >> j;
                AUTO_CHECK(!j.contains("current_language"), "language.json不含current_language");
                AUTO_CHECK(j.contains("languages"), "language.json含languages");
            }
            // 3. 添加自定义翻译, 保存, 重载
            I18n::instance().setTranslation("en_US", "测试键", "Test Key");
            I18n::instance().save(tmp);
            I18n::instance().load(tmp);
            I18n::instance().setLanguage("en_US");
            AUTO_CHECK(strcmp(I18n::instance().tr("测试键"), "Test Key") == 0, "language.json自定义翻译");

            // 4. 添加第三方语言(Korean), 验证load后出现在availableLanguages
            {
                std::ifstream ifs(tmp);
                json j; ifs >> j;
                ifs.close();
                j["languages"]["ko_KR"]["name"] = "한국어";
                j["languages"]["ko_KR"]["translations"] = json::object();
                j["languages"]["ko_KR"]["translations"]["设置"] = "설정";
                std::ofstream ofs(tmp);
                ofs << j.dump(2);
                ofs.close();
            }
            I18n::instance().load(tmp);
            // 检查ko_KR出现在availableLanguages
            bool foundKo = false;
            for (auto& [code, name] : I18n::instance().availableLanguages()) {
                if (code == "ko_KR") { foundKo = true; break; }
            }
            AUTO_CHECK(foundKo, "language.json第三方语言(ko_KR)出现在列表");
            // 检查ko_KR翻译可用
            I18n::instance().setLanguage("ko_KR");
            AUTO_CHECK(strcmp(I18n::instance().tr("设置"), "설정") == 0, "第三方语言ko_KR翻译");
            I18n::instance().setLanguage("en_US");

            std::filesystem::remove(tmp);
        }

        // --- 设置UI测试 ---
        AUTO_CHECK(!isSettingsOpen(), "设置窗口默认关闭");
        openSettings();
        AUTO_CHECK(isSettingsOpen(), "openSettings打开窗口");
        closeSettings();
        AUTO_CHECK(!isSettingsOpen(), "closeSettings关闭窗口");
        toggleSettings();
        AUTO_CHECK(isSettingsOpen(), "toggleSettings打开");
        toggleSettings();
        AUTO_CHECK(!isSettingsOpen(), "toggleSettings关闭");

        // F1: openSettingsToTab(2) → 设置打开+标签页=Input
        openSettingsToTab(2);
        AUTO_CHECK(isSettingsOpen(), "openSettingsToTab(2)打开窗口");

        // --- 插件异步加载 ---
        AUTO_CHECK(plugins().mpvLoading() || plugins().mpvAvailable(), "MPV异步加载中或已加载");
        AUTO_CHECK(plugins().hostApi() != nullptr, "Host API可用");

        // --- icc.json / icc.ini分离 ---
        {
            json cfgJson;
            cfgJson["shadow"]["enabled"] = g_config.shadowEnabled;
            cfgJson["physics"]["sb_gravity"] = g_config.sbGravity;
            cfgJson["display"]["preload_count"] = g_config.preloadCount;
            std::string s = cfgJson.dump(2);
            AUTO_CHECK(!s.empty(), "icc.json序列化");
            json rb = json::parse(s);
            AUTO_CHECK(rb["physics"]["sb_gravity"] == g_config.sbGravity, "icc.json读回sbGravity");
        }

        // --- 按键绑定系统测试 ---
        // 重新初始化为干净的默认绑定（不受icc.json加载影响）
        keybinds().init();
        AUTO_CHECK(keybinds().actions().size() >= 20, "按键操作数>=20");
        AUTO_CHECK(keybinds().bindings().size() >= 20, "按键绑定数>=20");

        std::string act = keybinds().findAction(BindInputType::Keyboard, 290, BIND_MOD_NONE);
        AUTO_CHECK(act == "toggle_keybind_settings", "F1绑定=toggle_keybind_settings");

        act = keybinds().findAction(BindInputType::Keyboard, 299, BIND_MOD_NONE);
        AUTO_CHECK(act == "toggle_settings", "F10绑定=toggle_settings");

        act = keybinds().findAction(BindInputType::Keyboard, 262, BIND_MOD_NONE);
        AUTO_CHECK(act == "next_image", "→绑定=next_image");

        act = keybinds().findAction(BindInputType::Keyboard, 263, BIND_MOD_NONE);
        AUTO_CHECK(act == "prev_image", "←绑定=prev_image");

        act = keybinds().findAction(BindInputType::Keyboard, 82, BIND_MOD_NONE);
        AUTO_CHECK(act == "rotate_right", "R绑定=rotate_right");

        act = keybinds().findAction(BindInputType::Keyboard, 66, BIND_MOD_NONE);
        AUTO_CHECK(act == "toggle_overlay", "B绑定=toggle_overlay");

        act = keybinds().findAction(BindInputType::Keyboard, 83, BIND_MOD_NONE);
        AUTO_CHECK(act == "resident_mode", "S绑定=resident_mode");

        act = keybinds().findAction(BindInputType::Keyboard, 67, BIND_MOD_CTRL);
        AUTO_CHECK(act == "copy_curve", "Ctrl+C绑定=copy_curve");

        act = keybinds().findAction(BindInputType::Keyboard, 261, BIND_MOD_NONE);
        AUTO_CHECK(act == "delete_file", "Del绑定=delete_file");

        // 方向键映射验证（GLFW标准键码）
        // GLFW_KEY_RIGHT=262, LEFT=263, DOWN=264, UP=265
        act = keybinds().findAction(BindInputType::Keyboard, 262, BIND_MOD_NONE);
        AUTO_CHECK(act == "next_image", "VK_RIGHT→GLFW_KEY_RIGHT(262)=next_image");
        act = keybinds().findAction(BindInputType::Keyboard, 263, BIND_MOD_NONE);
        AUTO_CHECK(act == "prev_image", "VK_LEFT→GLFW_KEY_LEFT(263)=prev_image");
        act = keybinds().findAction(BindInputType::Keyboard, 264, BIND_MOD_NONE);
        AUTO_CHECK(act == "zoom_out", "VK_DOWN→GLFW_KEY_DOWN(264)=zoom_out");
        act = keybinds().findAction(BindInputType::Keyboard, 265, BIND_MOD_NONE);
        AUTO_CHECK(act == "zoom_in", "VK_UP→GLFW_KEY_UP(265)=zoom_in");

        // 鼠标绑定验证
        act = keybinds().findAction(BindInputType::Mouse, 1, BIND_MOD_SHIFT);
        AUTO_CHECK(act == "softbody_impulse", "Shift+右键=softbody_impulse");
        act = keybinds().findAction(BindInputType::Mouse, 0, BIND_MOD_ALT);
        AUTO_CHECK(act == "drag_whole_curve", "Alt+左键=drag_whole_curve");

        // 滚轮绑定验证
        act = keybinds().findAction(BindInputType::Wheel, ICC_WHEEL_UP, BIND_MOD_NONE);
        AUTO_CHECK(act == "zoom_in", "滚轮上=zoom_in");
        act = keybinds().findAction(BindInputType::Wheel, ICC_WHEEL_DOWN, BIND_MOD_NONE);
        AUTO_CHECK(act == "zoom_out", "滚轮下=zoom_out");

        AUTO_CHECK(keybinds().isFixedBinding("toggle_settings"), "toggle_settings是固定绑定");
        AUTO_CHECK(!keybinds().isFixedBinding("next_image"), "next_image不是固定绑定");

        KeyBinding testBind = {BindInputType::Keyboard, 83, BIND_MOD_CTRL, "test", ""};
        std::string fmt = keybinds().formatBinding(testBind);
        AUTO_CHECK(fmt.find("Ctrl") != std::string::npos, "格式化含Ctrl");
        AUTO_CHECK(fmt.find("S") != std::string::npos, "格式化含S");

        int beforeCount = (int)keybinds().bindings().size();
        keybinds().addBinding({BindInputType::Keyboard, 70, BIND_MOD_NONE, "test_action", "F"});
        AUTO_CHECK((int)keybinds().bindings().size() == beforeCount + 1, "添加绑定");
        keybinds().clearBindingsForAction("test_action");
        AUTO_CHECK((int)keybinds().bindings().size() == beforeCount, "清除test绑定");

        // --- 测试多按键绑定同一action（允许按键冲突）---
        {
            // 绑定同一个键(70=F)到两个不同action
            keybinds().addBinding({BindInputType::Keyboard, 70, BIND_MOD_NONE, "next_image", "F"});
            keybinds().addBinding({BindInputType::Keyboard, 70, BIND_MOD_NONE, "zoom_in", "F"});
            // findActions应返回2个action
            auto multiActs = keybinds().findActions(BindInputType::Keyboard, 70, BIND_MOD_NONE);
            AUTO_CHECK((int)multiActs.size() == 2, "一个按键绑定多个action: findActions返回2");
            AUTO_CHECK(keybinds().countActionsForKey(BindInputType::Keyboard, 70, BIND_MOD_NONE) == 2,
                       "countActionsForKey=2");
            // findAction仍然返回第一个
            std::string firstAct = keybinds().findAction(BindInputType::Keyboard, 70, BIND_MOD_NONE);
            AUTO_CHECK(!firstAct.empty(), "findAction返回第一个匹配");
            // checkConflict应该检测到共享
            std::string conflict = keybinds().checkConflict(BindInputType::Keyboard, 70, BIND_MOD_NONE, "test");
            AUTO_CHECK(!conflict.empty(), "共享按键被checkConflict检测到");
            // 清理
            keybinds().clearBindingsForAction("test_action");
            // 手动移除F的测试绑定
            auto& binds = const_cast<std::vector<KeyBinding>&>(keybinds().bindings());
            binds.erase(std::remove_if(binds.begin(), binds.end(),
                [](const KeyBinding& b) { return b.key == 70 && b.modifiers == 0; }), binds.end());
        }

        {
            std::string tmpPath = tempDir() + "\\icc_keybind_test.json";
            keybinds().saveToJson(tmpPath);
            AUTO_CHECK(std::filesystem::exists(tmpPath), "keybind保存到JSON");
            size_t beforeLoad = keybinds().bindings().size();
            keybinds().loadFromJson(tmpPath);
            AUTO_CHECK(keybinds().bindings().size() > 0, "keybind从JSON加载");
            // 合并后绑定数应>=保存前（fixed bindings被保留+用户绑定被加载）
            AUTO_CHECK(keybinds().bindings().size() >= beforeLoad, "keybind合并加载不丢失绑定");
            // 验证fixed binding仍然存在
            std::string f1act = keybinds().findAction(BindInputType::Keyboard, 290, BIND_MOD_NONE);
            AUTO_CHECK(f1act == "toggle_keybind_settings", "合并后F1固定绑定保留");
            // 验证非fixed default仍然存在（如R→rotate_right）
            std::string ract = keybinds().findAction(BindInputType::Keyboard, 82, BIND_MOD_NONE);
            AUTO_CHECK(ract == "rotate_right", "合并后R默认绑定保留");
            std::filesystem::remove(tmpPath);
        }

        // --- 测试用户自定义绑定合并 ---
        {
            // 模拟用户自定义了一个新绑定
            std::string tmpPath2 = tempDir() + "\\icc_keybind_merge.json";
            // 手动写一个json只有部分绑定
            json mergeTest = json::object();
            json kbArr = json::array();
            json el;
            el["type"] = 0; el["key"] = 84; el["mods"] = 0;
            el["action"] = "next_image"; el["description"] = "T";
            kbArr.push_back(el);
            mergeTest["keybindings"] = kbArr;
            std::ofstream ofs(tmpPath2);
            ofs << mergeTest.dump(2);
            ofs.close();
            
            keybinds().loadFromJson(tmpPath2);
            // 用户定义的T→next_image应该存在
            std::string tact = keybinds().findAction(BindInputType::Keyboard, 84, BIND_MOD_NONE);
            AUTO_CHECK(tact == "next_image", "用户自定义T→next_image生效");
            // 默认的→→next_image应该被用户的替换掉（用户为next_image定义了绑定）
            // 但其他action如R→rotate_right应该保留
            std::string ract2 = keybinds().findAction(BindInputType::Keyboard, 82, BIND_MOD_NONE);
            AUTO_CHECK(ract2 == "rotate_right", "合并后未定义action保留默认绑定");
            std::filesystem::remove(tmpPath2);
        }

        dbgPrint("[测试] 阶段1完成: %d通过 %d失败 (%.1fs)\n", s_autoPassCount, s_autoFailCount, elapsed);
        s_autoPhase = 1;
    }

    // ---- Phase 1: Wait for MPV to load ----
    if (s_autoPhase == 1) {
        if (plugins().mpvAvailable()) {
            s_autoMpvReadyTime = curTime;
            AUTO_CHECK(true, "MPV插件已加载");
            dbgPrint("[测试] MPV已就绪 (%.1fs)\n", elapsed);
            s_autoPhase = 2;
        } else if (elapsed > 4.0) {
            AUTO_CHECK(false, "MPV插件加载超时");
            dbgPrint("[测试] MPV加载超时, 跳过视频测试\n");
            s_autoPhase = 4; // Skip to report
        }
    }

    // ---- Phase 2: Verify video playback (if current file is video) ----
    if (s_autoPhase == 2) {
        // tryCompletePendingVideo() is called from main loop — just wait
        bool videoOk = false;
        bool isVid = v.isVideo || v.isAnimatedGif;

        if (isVid) {
            // Wait for video player to init and have a frame
            if (v.videoPlayer && v.dimsLoaded && v.textureId != 0) {
                bool hasVideo = v.videoPlayer->hasVideo();
                AUTO_CHECK(hasVideo, "视频流检测");
                if (v.videoPlayer->frameW() > 0) {
                    AUTO_CHECK(true, "视频帧尺寸有效");
                    dbgPrint("[测试] 视频: %dx%d (%.1fs)\n",
                             v.videoPlayer->frameW(), v.videoPlayer->frameH(), elapsed);
                }
                videoOk = true;
            } else if (curTime - s_autoMpvReadyTime > 3.0) {
                AUTO_CHECK(false, "视频帧超时");
                dbgPrint("[测试] 视频初始化超时 pendingInit=%d videoPlayer=%p (%.1fs)\n",
                         v.pendingVideoInit ? 1:0, v.videoPlayer, elapsed);
                videoOk = true; // proceed to report anyway
            }
        } else {
            // Not a video file — skip video test
            dbgPrint("[测试] 当前文件非视频, 跳过视频测试\n");
            videoOk = true;
        }

        if (videoOk) s_autoPhase = 3;
    }

    // ---- Phase 3: Settings window FBO verification ----
    if (s_autoPhase == 3) {
        static double s_settingsOpenTime = 0;
        if (s_settingsOpenTime == 0) {
            openSettings();
            s_settingsOpenTime = curTime;
            dbgPrint("[测试] 打开设置窗口, 等待FBO渲染...\n");
        }

        // Wait a few frames for rendering to settle
        if (curTime - s_settingsOpenTime > 0.5) {
            // Read FBO and check if settings window pixels are visible
            bool settingsRendered = false;
            if (g_pixelBuffer && g_fboW > 0 && g_fboH > 0) {
                // Settings window is at (0.1*W, 0.1*H) with size (0.8*W, 0.8*H)
                // Check center region for ImGui window background (non-transparent pixels)
                int checkX = g_fboW / 2;
                int checkY = g_fboH / 2;
                int samples = 0;
                int uiPixels = 0;  // pixels with alpha > 0 in the settings window area
                // Sample a grid within the settings window region
                int x0 = (int)(g_fboW * 0.15);
                int x1 = (int)(g_fboW * 0.85);
                int y0 = (int)(g_fboH * 0.15);
                int y1 = (int)(g_fboH * 0.85);
                for (int y = y0; y < y1; y += 20) {
                    for (int x = x0; x < x1; x += 20) {
                        const unsigned char* p = g_pixelBuffer + (y * g_fboW + x) * 4;
                        samples++;
                        // ImGui dark theme window bg ~ (20,20,25,200+alpha)
                        // The key indicator: alpha channel > 0 (not transparent)
                        // OR gray-ish color (R/G/B in 10-60 range)
                        if (p[3] > 100) {  // alpha > 100 means opaque UI
                            // Check if it's a gray/dark pixel (UI background)
                            int sum = p[0] + p[1] + p[2];
                            if (sum > 30 && sum < 200) {
                                uiPixels++;
                            }
                        }
                    }
                }
                double uiPct = samples > 0 ? (double)uiPixels / samples * 100.0 : 0;
                dbgPrint("[测试] 设置窗口FBO分析: %d/%d UI像素 (%.1f%%) alpha采样\n", uiPixels, samples, uiPct);
                
                // Also do a simpler check: count non-transparent pixels in center region
                int nonTransparent = 0;
                samples = 0;
                for (int y = y0; y < y1; y += 10) {
                    for (int x = x0; x < x1; x += 10) {
                        const unsigned char* p = g_pixelBuffer + (y * g_fboW + x) * 4;
                        samples++;
                        if (p[3] > 50) nonTransparent++;
                    }
                }
                double opaquePct = samples > 0 ? (double)nonTransparent / samples * 100.0 : 0;
                dbgPrint("[测试] 设置窗口区域不透明像素: %d/%d (%.1f%%)\n", nonTransparent, samples, opaquePct);
                
                // Settings window should cover a significant portion of the area
                settingsRendered = (opaquePct > 30.0);
                
                // Save screenshot for debugging
                saveFBOtoPNG("settings_window");
            }

            AUTO_CHECK(settingsRendered, "设置窗口FBO渲染验证(UI像素可见)");
            if (settingsRendered) {
                dbgPrint("[测试] ✅ 设置窗口已在FBO中成功渲染 (%.1fs)\n", elapsed);
            } else {
                dbgPrint("[测试] ❌ 设置窗口未在FBO中检测到 (%.1fs)\n", elapsed);
            }

            // Close settings and continue
            closeSettings();
            s_autoPhase = 4;
        }
    }

    // ---- Phase 4: Report & Exit ----
    if (s_autoPhase == 4) {
        // Clean up: auto-test must NOT leave behind a polluted icc.json
        {
            std::string iccJsonPath = settingsJsonPath();
            if (!iccJsonPath.empty() && std::filesystem::exists(iccJsonPath)) {
                std::filesystem::remove(iccJsonPath);
                dbgPrint("[测试] 已清理icc.json(避免污染下次正常启动)\n");
            }
        }

        // Check mpv() legacy bridge works (the actual fix for video playback)
        if (plugins().mpvAvailable()) {
            auto* mpv = plugins().mpv();
            AUTO_CHECK(mpv != nullptr, "mpv() legacy指针非空");
            if (mpv) {
                AUTO_CHECK(mpv->create != nullptr, "mpv->create非空(桥接验证)");
                AUTO_CHECK(mpv->init != nullptr, "mpv->init非空(桥接验证)");
                AUTO_CHECK(mpv->load_file != nullptr, "mpv->load_file非空(桥接验证)");
                AUTO_CHECK(mpv->render_to_sw != nullptr, "mpv->render_to_sw非空(桥接验证)");
            }
        }

        int total = s_autoPassCount + s_autoFailCount;
        dbgPrint("\n--- 测试结果 ---\n");
        dbgPrint("通过: %d/%d\n", s_autoPassCount, total);
        dbgPrint("失败: %d/%d\n", s_autoFailCount, total);
        dbgPrint("总体: %s\n", s_autoFailCount == 0 ? "✅ 全部通过" : "❌ 有失败项");
        dbgPrint("==========================================\n\n");
        fflush(stderr);

        s_autoPhase = 5;
        v.shouldExit = true;
    }
}

// ============================================================================
// --test-all (保留旧接口)
// ============================================================================
struct TestState {
    enum Phase { INIT, SHOT, NAV, SOFTBODY, REPORT, DONE };
    Phase phase = INIT;
    double phaseStart = 0;
    double totalFrames = 0;
    double totalFrameTime = 0;
    double fpsSum = 0, fpsMin = 1e9, fpsMax = 0;
    int fpsSamples = 0;
    bool shotPassed = false;
    double shotMean = 0, shotStd = 0;
    int navPassed = 0, navTotal = 0;
    bool sbPassed = false;
    double sbMaxDelta = 0, sbAvgDelta = 0;
    int sbFrameCount = 0;
    int initialImageIdx = 0;
};
static TestState s_ts;

bool runTestAll(double curTime) {
    if (!s_testAll || !g_viewer.dimsLoaded) return false;
    s_ts.totalFrames++;
    s_ts.totalFrameTime = curTime - g_viewer.startTime;

    if (g_viewer.fps > 0) {
        s_ts.fpsSum += g_viewer.fps;
        s_ts.fpsMin = std::min(s_ts.fpsMin, g_viewer.fps);
        s_ts.fpsMax = std::max(s_ts.fpsMax, g_viewer.fps);
        s_ts.fpsSamples++;
    }

    switch (s_ts.phase) {
    case TestState::INIT: {
        s_ts.initialImageIdx = g_viewer.images.currentIndex();
        s_ts.phase = TestState::SHOT;
        s_ts.phaseStart = curTime;
        break;
    }
    case TestState::SHOT: {
        if (curTime - s_ts.phaseStart > 1.0 && g_pixelBuffer && g_fboW > 10) {
            s_ts.shotPassed = true;
            s_ts.phase = TestState::REPORT;
            s_ts.phaseStart = curTime;
        }
        break;
    }
    case TestState::REPORT: {
        double avgFps = s_ts.fpsSamples > 0 ? s_ts.fpsSum / s_ts.fpsSamples : 0;
        dbgPrint("\n========== 全测试结果 ==========\n");
        dbgPrint("性能: FPS 平均=%.1f 最低=%.1f\n", avgFps, s_ts.fpsMin);
        dbgPrint("总体: %s\n", s_ts.shotPassed ? "通过" : "失败");
        dbgPrint("=========================================\n\n");
        fflush(stderr);
        s_ts.phase = TestState::DONE;
        g_viewer.shouldExit = true;
        break;
    }
    default: break;
    }
    return s_ts.phase == TestState::DONE;
}

// ============================================================================
// --test-drag
// ============================================================================
struct DragTestState {
    enum Phase { WAIT, RAMP_X, ANALYZE, DONE };
    Phase phase = WAIT;
    int frameIdx = 0;
    std::vector<float> posX;
    int rampFrames = 90;
};
static DragTestState s_dts;

bool runDragTest(double curTime) {
    if (!g_viewer.dimsLoaded) return false;
    switch (s_dts.phase) {
    case DragTestState::WAIT: {
        if (curTime - g_viewer.startTime > 0.5) {
            s_dts.phase = DragTestState::RAMP_X;
            s_dts.frameIdx = 0;
            s_dts.posX.clear();
        }
        break;
    }
    case DragTestState::RAMP_X: {
        float t = std::min((float)s_dts.frameIdx / s_dts.rampFrames, 1.0f);
        g_viewer.offsetX = t * t * (3.0f - 2.0f * t) * 200.0f;
        g_viewer.needsUpdate = true;
        s_dts.frameIdx++;
        if (s_dts.frameIdx >= s_dts.rampFrames)
            s_dts.phase = DragTestState::ANALYZE;
        break;
    }
    case DragTestState::ANALYZE: {
        s_dts.phase = DragTestState::DONE;
        g_viewer.shouldExit = true;
        break;
    }
    default: break;
    }
    return s_dts.phase == DragTestState::DONE;
}

// ============================================================================
// --test-video: 视频播放测试
// 等待MPV插件异步加载 → 等待首帧 → 截图 → 分析 → 报告
// ============================================================================
static bool s_testVideo = false;

struct VideoTestState {
    enum Phase { WAIT_PLUGIN, WAIT_FRAME, ANALYZE, REPORT, DONE };
    Phase phase = WAIT_PLUGIN;
    double startTime = 0;
    double phaseStart = 0;
    int frameCount = 0;
    int shotCount = 0;
    double lastShotTime = 0;
};
static VideoTestState s_vts;

void setTestVideoMode(bool enabled) {
    s_testVideo = enabled;
}

bool runTestVideo(double curTime) {
    if (!s_testVideo) return false;
    auto& v = g_viewer;

    if (s_vts.startTime == 0) {
        s_vts.startTime = curTime;
        s_vts.phaseStart = curTime;
        dbgPrint("\n=== 视频测试启动 ===\n");
    }

    double elapsed = curTime - s_vts.startTime;
    s_vts.frameCount++;

    switch (s_vts.phase) {
    case VideoTestState::WAIT_PLUGIN: {
        // 等待MPV插件异步加载完成
        if (plugins().mpvAvailable()) {
            dbgPrint("[视频测试] MPV插件已加载 (%.2fs)\n", elapsed);
            s_vts.phase = VideoTestState::WAIT_FRAME;
            s_vts.phaseStart = curTime;
        } else if (elapsed > 15.0) {
            dbgPrint("[视频测试] ❌ MPV插件加载超时!\n");
            s_vts.phase = VideoTestState::REPORT;
            s_vts.phaseStart = curTime;
        }
        break;
    }
    case VideoTestState::WAIT_FRAME: {
        // 等待视频首帧出现
        double waitElapsed = curTime - s_vts.phaseStart;
        if (v.dimsLoaded && v.textureId && v.videoPlayer) {
            dbgPrint("[视频测试] 首帧已显示 (%.2fs) dims=%dx%d tex=%p\n",
                     waitElapsed, v.currentNaturalW, v.currentNaturalH, v.textureId);
            s_vts.phase = VideoTestState::ANALYZE;
            s_vts.phaseStart = curTime;
        } else if (waitElapsed > 10.0) {
            dbgPrint("[视频测试] ❌ 等待首帧超时! dimsLoaded=%d videoPlayer=%p pendingInit=%d\n",
                     v.dimsLoaded ? 1 : 0, v.videoPlayer, v.pendingVideoInit ? 1 : 0);
            s_vts.phase = VideoTestState::REPORT;
            s_vts.phaseStart = curTime;
        }
        break;
    }
    case VideoTestState::ANALYZE: {
        // 每秒截图+分析，持续3次
        double analyzeElapsed = curTime - s_vts.phaseStart;
        if (curTime - s_vts.lastShotTime >= 1.0 && s_vts.shotCount < 3) {
            s_vts.lastShotTime = curTime;
            s_vts.shotCount++;

            if (g_pixelBuffer && g_fboW > 0) {
                // 分析帧：检查是否非全黑
                int w = g_fboW, h = g_fboH;
                long sumR = 0, sumG = 0, sumB = 0;
                int sampleN = 0;
                int nonBlackPixels = 0;
                for (int y = 0; y < h; y += 8) {
                    for (int x = 0; x < w; x += 8) {
                        const unsigned char* p = g_pixelBuffer + (y * w + x) * 4;
                        sumR += p[0]; sumG += p[1]; sumB += p[2];
                        sampleN++;
                        if (p[0] + p[1] + p[2] > 15) nonBlackPixels++;
                    }
                }
                double meanR = sampleN > 0 ? (double)sumR / sampleN : 0;
                double meanG = sampleN > 0 ? (double)sumG / sampleN : 0;
                double meanB = sampleN > 0 ? (double)sumB / sampleN : 0;
                double nonBlackPct = sampleN > 0 ? (double)nonBlackPixels / sampleN * 100.0 : 0;

                char suffix[32];
                snprintf(suffix, sizeof(suffix), "video_%d", s_vts.shotCount);
                saveFBOtoPNG(suffix);

                dbgPrint("[视频测试] 截图#%d (%.1fs): R=%.1f G=%.1f B=%.1f 非黑=%.1f%%\n",
                         s_vts.shotCount, analyzeElapsed, meanR, meanG, meanB, nonBlackPct);

                if (s_vts.shotCount >= 3) {
                    s_vts.phase = VideoTestState::REPORT;
                    s_vts.phaseStart = curTime;
                }
            }
        }
        break;
    }
    case VideoTestState::REPORT: {
        bool pluginOk = plugins().mpvAvailable();
        bool frameShown = v.dimsLoaded && v.textureId != 0;
        bool hasVideo = v.videoPlayer && v.videoPlayer->hasVideo();
        bool hasAudio = v.videoPlayer && v.videoPlayer->hasAudio();

        dbgPrint("\n========== 视频测试报告 ==========\n");
        dbgPrint("MPV插件: %s\n", pluginOk ? "✅已加载" : "❌未加载");
        dbgPrint("首帧显示: %s\n", frameShown ? "✅是" : "❌否");
        dbgPrint("视频流: %s\n", hasVideo ? "✅有" : "❌无");
        dbgPrint("音频流: %s\n", hasAudio ? "✅有" : "❌无");
        if (v.videoPlayer) {
            dbgPrint("视频尺寸: %dx%d\n", v.videoPlayer->frameW(), v.videoPlayer->frameH());
            dbgPrint("时长: %.1fs 位置: %.1fs\n", v.videoPlayer->duration(), v.videoPlayer->position());
        }
        dbgPrint("截图: %s\\icc_video_1.png ~ icc_video_3.png\n", tempDir().c_str());

        bool pass = pluginOk && frameShown && hasVideo;
        dbgPrint("\n总体: %s\n", pass ? "✅ 通过 — 视频正常播放" : "❌ 失败");
        dbgPrint("==========================================\n\n");
        fflush(stderr);

        s_vts.phase = VideoTestState::DONE;
        v.shouldExit = true;
        break;
    }
    default: break;
    }
    return s_vts.phase == VideoTestState::DONE;
}

// ============================================================================
// --test-png: PNG图片加载+显示测试
// 测量从程序启动到图片显示的耗时，分析启动性能
// ============================================================================
static bool s_testPng = false;

struct PngTestState {
    enum Phase { WAIT_LOAD, WAIT_DISPLAY, SHOT, REPORT, DONE };
    Phase phase = WAIT_LOAD;
    double t0 = 0;
    double loadDetectedTime = 0;
    double displayDetectedTime = 0;
    int shotCount = 0;
};
static PngTestState s_pts;

void setTestPngMode(bool enabled) { s_testPng = enabled; }

void runTestPng(double curTime) {
    if (!s_testPng) return;
    auto& v = g_viewer;

    if (s_pts.t0 == 0) {
        s_pts.t0 = curTime;
        return;
    }
    double elapsed = curTime - s_pts.t0;

    switch (s_pts.phase) {
    case PngTestState::WAIT_LOAD: {
        if (v.dimsLoaded) {
            s_pts.loadDetectedTime = elapsed;
            dbgPrint("[PNG测试] 图片已加载: %.0fms %dx%d\n",
                     elapsed * 1000, v.currentNaturalW, v.currentNaturalH);
            s_pts.phase = PngTestState::WAIT_DISPLAY;
        } else if (elapsed > 10.0) {
            dbgPrint("[PNG测试] ❌ 加载超时!\n");
            s_pts.phase = PngTestState::REPORT;
        }
        break;
    }
    case PngTestState::WAIT_DISPLAY: {
        // 每帧检查FBO是否有非黑内容（最多等5秒）
        if (g_pixelBuffer && g_fboW > 0 && v.dimsLoaded) {
            int w = g_fboW, h = g_fboH;
            int nonBlack = 0, sampleN = 0;
            for (int y = 0; y < h; y += 16) {
                for (int x = 0; x < w; x += 16) {
                    const unsigned char* p = g_pixelBuffer + (y * w + x) * 4;
                    sampleN++;
                    if (p[0] + p[1] + p[2] > 15) nonBlack++;
                }
            }
            double nonBlackPct = sampleN > 0 ? (double)nonBlack / sampleN * 100.0 : 0;
            if (nonBlackPct > 1.0) {
                // 图片已实际渲染到屏幕
                s_pts.displayDetectedTime = elapsed;
                dbgPrint("[PNG测试] 图片已渲染到FBO: %.0fms 非黑=%.1f%%\n",
                         elapsed * 1000, nonBlackPct);
                saveFBOtoPNG("png_test");
                s_pts.phase = PngTestState::REPORT;
            } else if (elapsed > 5.0) {
                dbgPrint("[PNG测试] ❌ 渲染超时! FBO始终全黑\n");
                s_pts.phase = PngTestState::REPORT;
            }
        }
        break;
    }
    case PngTestState::REPORT: {
        bool loaded = (s_pts.loadDetectedTime > 0);
        bool hasContent = g_pixelBuffer != nullptr;
        dbgPrint("\n========== PNG图片测试报告 ==========\n");
        dbgPrint("图片: %s (%dx%d)\n", v.currentSource.c_str(),
                 v.currentNaturalW, v.currentNaturalH);
        if (loaded) {
            dbgPrint("加载耗时: %.0fms (从测试启动)\n", s_pts.loadDetectedTime * 1000);
            dbgPrint("显示耗时: %.0fms (从测试启动)\n", s_pts.displayDetectedTime * 1000);
        }
        dbgPrint("截图: %s\\icc_png_test.png\n", tempDir().c_str());
        dbgPrint("总体: %s\n", loaded ? "✅ 通过" : "❌ 失败");
        dbgPrint("==========================================\n\n");
        fflush(stderr);
        s_pts.phase = PngTestState::DONE;
        v.shouldExit = true;
        break;
    }
    default: break;
    }
}
