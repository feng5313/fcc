// ============================================================================
// test_runner.cpp — Auto-test: particle rendering verification
//
// 测试流程:
//   1. 等待黑色测试图片加载
//   2. 激活粒子系统 (FullScreen模式)
//   3. 等待3秒粒子发射和渲染
//   4. 分析FBO读回的像素 (非DX11 backbuffer, 直接分析GL FBO输出)
//   5. 报告非零像素数, 活跃粒子数, GL错误
//   6. 保存诊断BMP
//
// 用法: fcc --auto-test
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "gl_helpers.h"
#include "log.h"

#ifdef _WIN32
#include "dx11_context.h"
#include "platform_win32.h"
#include <windows.h>
#endif

#include "particle/particle_demo.h"
#include "particle/particle_system.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>

// stb_image_write implementation — 定义在此处供image_save.cpp等链接
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

// ============================================================================
static bool s_autoTest = false;
static bool s_shotMode = false;
static int  s_shotWaitFrames = 0;

void initTestRunner(bool, bool autoTest, bool shotMode) {
    s_autoTest = autoTest;
    s_shotMode = shotMode;
}

static std::string testOutDir() {
    std::string d = "D:\\work\\fcc\\temp";
    CreateDirectoryA(d.c_str(), nullptr);
    return d;
}

static void saveBMP(const char* path, const uint8_t* rgba, int w, int h) {
    FILE* fp = fopen(path, "wb");
    if (!fp) return;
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
            const uint8_t* px = rgba+(y*w+x)*4;
            row[x*3]=px[2]; row[x*3+1]=px[1]; row[x*3+2]=px[0];
        }
        fwrite(row.data(),1,rowSize,fp);
    }
    fclose(fp);
}

bool runShotMode(const std::string& shotOut) {
    if (!s_shotMode || !g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ? testOutDir() + "\\fcc_shot.bmp" : shotOut;
    saveBMP(outFile.c_str(), g_pixelBuffer, w, h);
    dbgPrint("[截图] %dx%d -> %s\n",w,h,outFile.c_str());
    return true;
}

// ============================================================================
// --auto-test: Particle rendering test
// ============================================================================
static const double TIMEOUT = 15.0;
static int    s_phase = 0;
static double s_startTime = 0;
static double s_phaseTime = 0;
static int    s_pass = 0, s_fail = 0;
static int    s_testFrame = 0;

#define CHECK(cond, name) do { \
    if (cond) { s_pass++;  dbgPrint("[测试] OK   %s\n", name); } \
    else      { s_fail++;  dbgPrint("[测试] FAIL %s\n", name); } \
} while(0)

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;

    if (s_startTime == 0) s_startTime = curTime;
    double elapsed = curTime - s_startTime;

    if (elapsed > TIMEOUT) {
        dbgPrint("\n[测试] === 超时退出 phase=%d pass:%d fail:%d (%.1fs)\n",
                 s_phase, s_pass, s_fail, elapsed);
        fflush(stderr);
        v.shouldExit = true;
        return;
    }

    // Phase 0: 等待图片加载
    if (s_phase == 0) {
        if (!v.dimsLoaded || v.currentTexW == 0) return;
        dbgPrint("\n========== 粒子渲染测试 ==========\n");
        dbgPrint("[测试] 图片: %s  尺寸: %dx%d  屏幕: %dx%d\n",
                 v.currentSource.c_str(), v.currentNaturalW, v.currentNaturalH,
                 (int)v.screenW, (int)v.screenH);
        dbgPrint("[测试] DX11: %dx%d\n", g_dx11.width, g_dx11.height);
        s_phaseTime = curTime;
        s_phase = 1;
        return;
    }

    // Phase 1: 激活粒子系统
    if (s_phase == 1) {
        if (!particles::g_particleDemo) {
            dbgPrint("[测试] 粒子系统未初始化! 等待...\n");
            return;
        }
        dbgPrint("[测试] 粒子系统已初始化, 激活秋日落叶预设...\n");

        // 确保全屏模式 + 激活
        particles::g_particleDemo->setActive(false);
        particles::g_particleDemo->setPreset(particles::PresetEffect::AutumnLeaves);
        particles::g_particleDemo->setActive(true);

        if (particles::g_particleSystem) {
            const auto& stats = particles::g_particleSystem->getStats();
            dbgPrint("[测试] 初始状态: maxP=%d active=%d emit=%d\n",
                     stats.maxParticles, stats.activeParticles, stats.emitAccumulator);
        }
        if (particles::g_particleTextures) {
            dbgPrint("[测试] 纹理atlas: handle=%u count=%d\n",
                     particles::g_particleTextures->getTextureHandle(),
                     particles::g_particleTextures->getAtlasCount());
        }

        dbgPrint("[测试] 等待粒子发射 (3秒)...\n");
        s_phaseTime = curTime;
        s_phase = 2;
        return;
    }

    // Phase 2: 等待粒子发射并定时打印状态
    if (s_phase == 2) {
        double waitTime = curTime - s_phaseTime;

        if (s_testFrame % 30 == 0 && particles::g_particleSystem) {
            const auto& stats = particles::g_particleSystem->getStats();
            dbgPrint("[测试] frame=%d t=%.1fs: active=%d/%d emit=%d\n",
                     s_testFrame, waitTime, stats.activeParticles,
                     stats.maxParticles, stats.emitAccumulator);
        }
        s_testFrame++;

        if (waitTime < 3.0) return;

        dbgPrint("[测试] 发射完成, 开始像素分析...\n");
        s_testFrame = 0;
        s_phaseTime = curTime;
        s_phase = 3;
        return;
    }

    // Phase 3: 等待几帧让渲染管线完成, 然后分析g_pixelBuffer
    if (s_phase == 3) {
        s_testFrame++;
        if (s_testFrame < 10) return; // 等待10帧确保管线完成

        // g_pixelBuffer此时包含最新一帧的粒子渲染结果
        // (main_dx11.cpp每帧用renderToPixels填充g_pixelBuffer)
        int w = g_dx11.width;
        int h = g_dx11.height;

        if (!g_pixelBuffer || w <= 0 || h <= 0) {
            dbgPrint("[测试] 错误: g_pixelBuffer为空或尺寸无效\n");
            s_phase = 99;
            return;
        }

        // 分析像素 — 采样整个缓冲区(步进4px加速)
        int nonZero = 0, coloredPx = 0, maxAlpha = 0;
        int maxR = 0, maxG = 0, maxB = 0;
        int sampled = 0;
        long long sumR = 0, sumG = 0, sumB = 0;

        for (int y = 0; y < h; y += 4) {
            for (int x = 0; x < w; x += 4) {
                int i = (y * w + x) * 4;
                sampled++;
                int r = g_pixelBuffer[i];
                int g = g_pixelBuffer[i+1];
                int b = g_pixelBuffer[i+2];
                int a = g_pixelBuffer[i+3];
                if (a > 0 || r > 0 || g > 0 || b > 0) {
                    nonZero++;
                    if (a > maxAlpha) maxAlpha = a;
                    if (r > maxR) maxR = r;
                    if (g > maxG) maxG = g;
                    if (b > maxB) maxB = b;
                    sumR += r; sumG += g; sumB += b;
                    // 排除纯黑和纯白
                    if ((r + g + b) > 30 && !(r > 240 && g > 240 && b > 240)) {
                        coloredPx++;
                    }
                }
            }
        }

        double avgR = sampled > 0 ? (double)sumR / sampled : 0;
        double avgG = sampled > 0 ? (double)sumG / sampled : 0;
        double avgB = sampled > 0 ? (double)sumB / sampled : 0;
        double pct = sampled > 0 ? 100.0 * nonZero / sampled : 0;

        dbgPrint("\n[测试] === 像素分析结果 ===\n");
        dbgPrint("[测试]   采样: %d / %d (%.1f%%覆盖)\n", sampled, w*h, 100.0*sampled/(w*h));
        dbgPrint("[测试]   非零像素: %d / %d (%.2f%%)\n", nonZero, sampled, pct);
        dbgPrint("[测试]   彩色像素(非黑非白): %d (%.2f%%)\n", coloredPx, 100.0*coloredPx/sampled);
        dbgPrint("[测试]   平均RGB: R=%.2f G=%.2f B=%.2f\n", avgR, avgG, avgB);
        dbgPrint("[测试]   最大RGBA: (%d,%d,%d,%d)\n", maxR, maxG, maxB, maxAlpha);

        // 保存BMP
        std::string bmpPath = testOutDir() + "\\particle_test.bmp";
        saveBMP(bmpPath.c_str(), g_pixelBuffer, w, h);
        dbgPrint("[测试] 保存BMP: %s\n", bmpPath.c_str());

        // 检查结果
        CHECK(particles::g_particleDemo != nullptr, "粒子系统实例存在");
        CHECK(particles::g_particleDemo->isActive(), "粒子系统已激活");
        CHECK(particles::g_particleSystem != nullptr, "GPU粒子系统已初始化");

        if (particles::g_particleSystem) {
            const auto& stats = particles::g_particleSystem->getStats();
            dbgPrint("[测试] 最终粒子统计: active=%d/%d emit=%d\n",
                     stats.activeParticles, stats.maxParticles, stats.emitAccumulator);
            CHECK(stats.activeParticles > 0, "有活跃粒子(active>0)");
        }

        CHECK(nonZero > 50, "backbuffer有可见像素(>50)");
        CHECK(coloredPx > 20, "backbuffer有彩色像素(>20)");
        CHECK(maxR > 0 || maxG > 0 || maxB > 0, "存在非零颜色通道");

        s_phase = 99;
        return;
    }

    // Phase 99: 最终结果
    if (s_phase == 99) {
        int total = s_pass + s_fail;
        dbgPrint("\n========== 粒子测试结果 ==========\n");
        dbgPrint("通过: %d/%d  失败: %d/%d  %s (%.1fs)\n",
                 s_pass, total, s_fail, total,
                 s_fail == 0 ? "ALL PASS" : "HAS FAILURES", elapsed);
        dbgPrint("===================================\n\n");

        std::string logPath = testOutDir() + "\\particle_test_log.txt";
        FILE* logf = fopen(logPath.c_str(), "w");
        if (logf) {
            fprintf(logf, "pass=%d fail=%d total=%d elapsed=%.1f\n",
                    s_pass, s_fail, total, elapsed);
            fclose(logf);
        }

        fflush(stderr);
        v.shouldExit = true;
        s_phase = 100;
    }
}
