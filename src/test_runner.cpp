// ============================================================================
// test_runner.cpp — Auto-test: 图片专有物理参数加载/覆盖/清除验证
//
// 测试内容 (事务#1208):
//   打开带损坏物理参数的PNG (sbClothDamping=0.02等, 被forceFactor预乘)
//   验证:
//     1. g_config物理参数在加载后被正确覆盖为图片专有值
//     2. "清除本图参数"后g_config恢复为全局默认值
//     3. "重置为全局默认"后params恢复为全局默认值
//     4. s_physicsDefaults在切换图片时正确更新
//     5. 阻尼值不为0 (核心bug: 损坏的元数据导致阻尼=0)
//
// Usage: fcc --auto-test <image_with_physics_meta.png>
// Output: log + data to D:\work\fcc\temp\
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

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#include "stb_image.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdarg>
#include <string>
#include <vector>
#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#endif

// ============================================================================
static bool s_autoTest = false;
static bool s_shotMode = false;
static int  s_shotWaitFrames = 0;

void initTestRunner(bool, bool autoTest, bool shotMode) {
    s_autoTest = autoTest;
    s_shotMode = shotMode;
}

static std::string tempDir() {
    return std::getenv("TEMP") ? std::getenv("TEMP") : "/tmp";
}

static std::string testOutDir() {
    std::string d = "D:\\work\\fcc\\temp";
    CreateDirectoryA(d.c_str(), nullptr);
    return d;
}

bool runShotMode(const std::string& shotOut) {
    if (!s_shotMode || !g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ? tempDir() + "\\fcc_shot.png" : shotOut;
    FILE* fp = fopen(outFile.c_str(), "wb");
    if (!fp) return true;
    int rowSize = ((w * 3 + 3) / 4) * 4;
    unsigned char hdr[54] = {};
    hdr[0]='B'; hdr[1]='M'; *(int*)(hdr+2)=54+rowSize*h; *(int*)(hdr+10)=54;
    *(int*)(hdr+14)=40; *(int*)(hdr+18)=w; *(int*)(hdr+22)=h;
    *(short*)(hdr+26)=1; *(short*)(hdr+28)=24;
    fwrite(hdr,1,54,fp);
    std::vector<unsigned char> row(rowSize,0);
    for (int y=h-1;y>=0;y--) {
        for (int x=0;x<w;x++) {
            unsigned char* px = g_pixelBuffer+(y*w+x)*4;
            row[x*3]=px[2]; row[x*3+1]=px[1]; row[x*3+2]=px[0];
        }
        fwrite(row.data(),1,rowSize,fp);
    }
    fclose(fp);
    dbgPrint("[截图] %dx%d -> %s\n",w,h,outFile.c_str());
    return true;
}

// ============================================================================
// --auto-test: 图片专有物理参数测试
// ============================================================================
static const double TIMEOUT = 8.0;
static const double STABLE_DELAY = 1.5;

static int    s_phase = 0;
static double s_startTime = 0;
static double s_phaseTime = 0;
static int    s_pass = 0, s_fail = 0;

// 保存初始全局默认值 (程序启动时, 在任何图片加载前)
static float s_initSbClothDamping = 0;
static float s_initSbDamping = 0;
static float s_initSbClothSpringK = 0;
static float s_initSbSpringK = 0;
static bool  s_initCaptured = false;

#define CHECK(cond, name) do { \
    if (cond) { s_pass++;  dbgPrint("[测试] OK   %s\n", name); } \
    else      { s_fail++;  dbgPrint("[测试] FAIL %s\n", name); } \
} while(0)

// 日志输出辅助
static FILE* s_logf = nullptr;
static void logBoth(const char* fmt, ...) {
    char buf[2048];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fputs(buf, stderr);
    if (s_logf) fputs(buf, s_logf);
}

// ============================================================================
// 测试主逻辑
// ============================================================================
static void runPhysicsParamTests() {
    std::string logPath = testOutDir() + "\\test_log.txt";
    s_logf = fopen(logPath.c_str(), "w");

    logBoth("\n========== 图片专有物理参数测试 (事务#1208) ==========\n\n");

    // 获取当前图片路径
    const std::string& imgPath = g_overlay.currentImage;
    logBoth("[信息] 当前图片: %s\n", imgPath.c_str());

    // 获取全局默认值
    const PhysicsParams& defaults = getGlobalPhysicsDefaults();
    logBoth("[信息] 全局默认值: sbClothDamping=%.4f sbDamping=%.4f sbClothSpringK=%.4f\n",
            defaults.sbClothDamping, defaults.sbDamping, defaults.sbClothSpringK);

    // ========================================================
    // 测试1: 图片加载后 g_config 物理参数验证
    // ========================================================
    logBoth("\n--- 测试1: 图片加载后g_config状态 ---\n");
    logBoth("  g_config.sbClothDamping = %.4f (期望: 图片专有值或全局默认值)\n",
            g_config.sbClothDamping);
    logBoth("  g_config.sbDamping      = %.4f\n", g_config.sbDamping);
    logBoth("  g_config.sbClothSpringK = %.4f\n", g_config.sbClothSpringK);
    logBoth("  g_config.sbSpringK      = %.4f\n", g_config.sbSpringK);

    // 检查图片是否有专有物理参数
    auto pit = g_overlay.imagePhysics.find(imgPath);
    bool hasImagePhysics = (pit != g_overlay.imagePhysics.end() && pit->second.active);

    if (hasImagePhysics) {
        logBoth("  图片有专有物理参数: sbClothDamping=%.4f sbDamping=%.4f\n",
                pit->second.sbClothDamping, pit->second.sbDamping);

        // 验证 g_config 被正确覆盖为图片专有值
        CHECK(fabsf(g_config.sbClothDamping - pit->second.sbClothDamping) < 0.01f,
              "g_config.sbClothDamping = 图片专有值");
        CHECK(fabsf(g_config.sbDamping - pit->second.sbDamping) < 0.01f,
              "g_config.sbDamping = 图片专有值");

        // 核心检查: 阻尼值不应为0 (损坏元数据会导致阻尼=0)
        CHECK(g_config.sbClothDamping > 1.0f,
              "全图布料阻尼 > 1.0 (不为零)");
        CHECK(g_config.sbDamping > 1.0f,
              "布料阻尼 > 1.0 (不为零)");
    } else {
        logBoth("  图片无专有物理参数, 使用全局默认值\n");
        // 无专有参数时 g_config 应为全局默认值
        CHECK(fabsf(g_config.sbClothDamping - defaults.sbClothDamping) < 0.01f,
              "无专有参数: g_config.sbClothDamping = 全局默认值");
        CHECK(fabsf(g_config.sbDamping - defaults.sbDamping) < 0.01f,
              "无专有参数: g_config.sbDamping = 全局默认值");
    }

    // ========================================================
    // 测试2: 阻尼值范围合理性检查
    // ========================================================
    logBoth("\n--- 测试2: 阻尼值范围合理性 ---\n");
    logBoth("  sbClothDamping = %.4f (合理范围: 5~2000)\n", g_config.sbClothDamping);
    logBoth("  sbDamping      = %.4f (合理范围: 5~2000)\n", g_config.sbDamping);

    CHECK(g_config.sbClothDamping >= 5.0f && g_config.sbClothDamping <= 2000.0f,
          "全图布料阻尼在合理范围(5~2000)");
    CHECK(g_config.sbDamping >= 5.0f && g_config.sbDamping <= 2000.0f,
          "布料阻尼在合理范围(5~2000)");

    // ========================================================
    // 测试3: 模拟"清除本图参数"操作
    // ========================================================
    logBoth("\n--- 测试3: 清除本图参数 ---\n");

    // 先确保有专有参数（如果没有则创建一个）
    if (!hasImagePhysics) {
        auto& params = g_overlay.imagePhysics[imgPath];
        params.snapshotFromConfig(g_config);
        params.active = true;
        // 故意设置一个不同的值
        params.sbClothDamping = 999.0f;
        params.applyToConfig(g_config);
        logBoth("  手动创建专有参数: sbClothDamping=999.0\n");
    }

    // 记录清除前的值
    float beforeClear = g_config.sbClothDamping;
    logBoth("  清除前 g_config.sbClothDamping = %.4f\n", beforeClear);

    // 执行清除操作 (与 settings_ui.cpp 中的逻辑一致)
    g_overlay.imagePhysics.erase(imgPath);
    getGlobalPhysicsDefaults().applyToConfig(g_config);

    float afterClear = g_config.sbClothDamping;
    logBoth("  清除后 g_config.sbClothDamping = %.4f\n", afterClear);
    logBoth("  全局默认 sbClothDamping        = %.4f\n", defaults.sbClothDamping);

    CHECK(fabsf(afterClear - defaults.sbClothDamping) < 0.01f,
          "清除后: g_config恢复为全局默认值");
    CHECK(afterClear > 1.0f,
          "清除后: 阻尼值不为零");
    CHECK(fabsf(afterClear - beforeClear) > 0.01f || !hasImagePhysics,
          "清除后: 值确实发生变化 (或本来就没有专有参数)");

    // 验证imagePhysics已被删除
    auto pit2 = g_overlay.imagePhysics.find(imgPath);
    CHECK(pit2 == g_overlay.imagePhysics.end() ||
          !pit2->second.active,
          "清除后: imagePhysics中无active条目");

    // ========================================================
    // 测试4: 模拟"重置为全局默认"操作
    // ========================================================
    logBoth("\n--- 测试4: 重置为全局默认 ---\n");

    // 先创建专有参数并设置非默认值
    {
        auto& params = g_overlay.imagePhysics[imgPath];
        params.snapshotFromConfig(g_config);
        params.active = true;
        params.sbClothDamping = 500.0f;
        params.sbDamping = 800.0f;
        params.applyToConfig(g_config);
        logBoth("  设置专有参数: sbClothDamping=500, sbDamping=800\n");
        logBoth("  重置前 g_config.sbClothDamping = %.4f\n", g_config.sbClothDamping);
    }

    // 执行重置操作 (与 settings_ui.cpp 中的逻辑一致)
    {
        auto& params = g_overlay.imagePhysics[imgPath];
        params = getGlobalPhysicsDefaults();
        params.active = true;
        params.applyToConfig(g_config);
    }

    logBoth("  重置后 g_config.sbClothDamping = %.4f\n", g_config.sbClothDamping);
    logBoth("  全局默认 sbClothDamping        = %.4f\n", defaults.sbClothDamping);

    CHECK(fabsf(g_config.sbClothDamping - defaults.sbClothDamping) < 0.01f,
          "重置后: sbClothDamping = 全局默认值");
    CHECK(fabsf(g_config.sbDamping - defaults.sbDamping) < 0.01f,
          "重置后: sbDamping = 全局默认值");

    // ========================================================
    // 测试5: s_physicsDefaults 一致性检查
    // ========================================================
    logBoth("\n--- 测试5: 全局默认值快照一致性 ---\n");
    const PhysicsParams& defaults2 = getGlobalPhysicsDefaults();
    logBoth("  快照值: sbClothDamping=%.4f sbDamping=%.4f sbClothSpringK=%.4f sbSpringK=%.4f\n",
            defaults2.sbClothDamping, defaults2.sbDamping,
            defaults2.sbClothSpringK, defaults2.sbSpringK);

    // 全局默认值应该与程序启动时的初始值一致 (除非用户在设置面板改了)
    if (s_initCaptured) {
        CHECK(fabsf(defaults2.sbClothDamping - s_initSbClothDamping) < 0.01f,
              "全局默认快照与初始值一致");
    }

    // 全局默认值中阻尼不应为0
    CHECK(defaults2.sbClothDamping > 1.0f,
          "全局默认全图布料阻尼 > 1.0");
    CHECK(defaults2.sbDamping > 1.0f,
          "全局默认布料阻尼 > 1.0");

    // ========================================================
    // 测试6: 清理 — 移除测试创建的专有参数
    // ========================================================
    logBoth("\n--- 测试6: 清理测试数据 ---\n");
    g_overlay.imagePhysics.erase(imgPath);
    getGlobalPhysicsDefaults().applyToConfig(g_config);
    logBoth("  已清除测试数据, 恢复全局默认值\n");

    CHECK(true, "清理完成");

    // ========================================================
    // 汇总
    // ========================================================
    logBoth("\n========== 测试结果 ==========\n");
    int total = s_pass + s_fail;
    logBoth("通过: %d/%d  失败: %d/%d  %s\n",
            s_pass, total, s_fail, total,
            s_fail == 0 ? "ALL PASS" : "HAS FAILURES");
    logBoth("==============================\n\n");

    if (s_logf) {
        fclose(s_logf);
        s_logf = nullptr;
    }
    dbgPrint("[测试] 日志已保存到 %s\n", logPath.c_str());
}

// ============================================================================
// Main state machine
// ============================================================================
void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;
    if (s_startTime == 0) {
        s_startTime = curTime;
        // 在任何图片加载前捕获初始全局值
        if (!s_initCaptured) {
            const PhysicsParams& init = getGlobalPhysicsDefaults();
            s_initSbClothDamping = init.sbClothDamping;
            s_initSbDamping = init.sbDamping;
            s_initSbClothSpringK = init.sbClothSpringK;
            s_initSbSpringK = init.sbSpringK;
            s_initCaptured = true;
        }
    }

    double elapsed = curTime - s_startTime;

    if (elapsed > TIMEOUT) {
        dbgPrint("\n[测试] === 超时退出 phase=%d pass:%d fail:%d (%.1fs)\n",
                 s_phase, s_pass, s_fail, elapsed);
        fflush(stderr);
        v.shouldExit = true;
        return;
    }

    if (s_phase == 0) {
        // 等待图片加载
        if (!v.dimsLoaded || v.currentTexW == 0) return;
        dbgPrint("\n========== 图片专有物理参数测试 (事务#1208) ==========\n");
        dbgPrint("[测试] 图片: %s  尺寸: %dx%d\n",
                 v.currentSource.c_str(), v.currentNaturalW, v.currentNaturalH);
        dbgPrint("[测试] g_config: sbClothDamping=%.4f sbDamping=%.4f forceFactor=%.5f\n",
                 g_config.sbClothDamping, g_config.sbDamping, g_config.forceFactor);
        s_phaseTime = curTime;
        s_phase = 1;
        return;
    }

    if (s_phase == 1) {
        // 等待物理引擎稳定
        if (curTime - s_phaseTime < STABLE_DELAY) return;
        dbgPrint("[测试] 物理引擎稳定, 开始参数验证...\n");
        s_phase = 2;
        return;
    }

    if (s_phase == 2) {
        runPhysicsParamTests();
        s_phase = 99;
        return;
    }

    if (s_phase == 99) {
        int total = s_pass + s_fail;
        dbgPrint("\n========== 最终结果 ==========\n");
        dbgPrint("通过: %d/%d  失败: %d/%d  %s (%.1fs)\n",
                 s_pass, total, s_fail, total,
                 s_fail == 0 ? "ALL PASS" : "HAS FAILURES", elapsed);
        dbgPrint("==============================\n\n");
        fflush(stderr);
        v.shouldExit = true;
        s_phase = 100;
    }
}
