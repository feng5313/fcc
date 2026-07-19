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

// 保存BMP — 输入为BGRA字节序 (来自dx11Readback的DXGI_FORMAT_B8G8R8A8_UNORM)
static void saveBMP(const char* path, const uint8_t* bgra, int w, int h) {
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
            const uint8_t* px = bgra+(y*w+x)*4;
            // BMP存储BGR, 输入也是BGRA → 直接复制前3字节
            row[x*3]=px[0]; row[x*3+1]=px[1]; row[x*3+2]=px[2];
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

        // 使用图片区域模式 + 激活 (粒子限制在黑色图片范围内)
        particles::g_particleDemo->setActive(false);
        particles::g_particleDemo->setScope(particles::ParticleDemo::Scope::ImageArea);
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

        if (waitTime < 5.0) return;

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

        // g_pixelBuffer此时包含DX11 backbuffer读回(包含粒子叠加层)
        // 注意: dx11Readback 使用 DXGI_FORMAT_B8G8R8A8_UNORM
        // 所以 g_pixelBuffer 字节序是 BGRA, 不是 RGBA
        int w = g_dx11.width;
        int h = g_dx11.height;

        if (!g_pixelBuffer || w <= 0 || h <= 0) {
            dbgPrint("[测试] 错误: g_pixelBuffer为空或尺寸无效\n");
            s_phase = 99;
            return;
        }

        // 计算图片区域(屏幕坐标)用于聚焦分析
        float imgCx = v.screenW * 0.5f + v.offsetX;
        float imgCy = v.screenH * 0.5f + v.offsetY;
        float halfW = v.baseW * v.scale * 0.5f;
        float halfH = v.baseH * v.scale * 0.5f;
        int iaL = (int)std::max(0.0f, imgCx - halfW);
        int iaT = (int)std::max(0.0f, imgCy - halfH);
        int iaR = (int)std::min((float)w, imgCx + halfW);
        int iaB = (int)std::min((float)h, imgCy + halfH);
        int iaW = iaR - iaL, iaH = iaB - iaT;

        dbgPrint("\n[测试] === 像素分析 ===\n");
        dbgPrint("[测试] 图片区域: (%d,%d)-(%d,%d) = %dx%d (屏幕 %dx%d)\n",
                 iaL, iaT, iaR, iaB, iaW, iaH, w, h);

        // 分析全屏和图片区域
        int nonZeroFull = 0, nonZeroImg = 0;
        int coloredImg = 0, sampledImg = 0;
        int maxR = 0, maxG = 0, maxB = 0, maxA = 0;
        long long sumR = 0, sumG = 0, sumB = 0;

        // 全屏采样(步进8px) — 只检测非零
        int sampledFull = 0;
        for (int y = 0; y < h; y += 8) {
            for (int x = 0; x < w; x += 8) {
                int i = (y * w + x) * 4;
                sampledFull++;
                if (g_pixelBuffer[i] > 0 || g_pixelBuffer[i+1] > 0 ||
                    g_pixelBuffer[i+2] > 0 || g_pixelBuffer[i+3] > 0)
                    nonZeroFull++;
            }
        }

        // 图片区域采样(步进2px, 精细分析) — BGRA字节序
        if (iaW > 0 && iaH > 0) {
            for (int y = iaT; y < iaB; y += 2) {
                for (int x = iaL; x < iaR; x += 2) {
                    int i = (y * w + x) * 4;
                    sampledImg++;
                    // BGRA → RGB
                    int b = g_pixelBuffer[i];
                    int g = g_pixelBuffer[i+1];
                    int r = g_pixelBuffer[i+2];
                    int a = g_pixelBuffer[i+3];
                    if (r > 0 || g > 0 || b > 0 || a > 0) {
                        nonZeroImg++;
                        if (r > maxR) maxR = r;
                        if (g > maxG) maxG = g;
                        if (b > maxB) maxB = b;
                        if (a > maxA) maxA = a;
                        sumR += r; sumG += g; sumB += b;
                        if ((r + g + b) > 30)
                            coloredImg++;
                    }
                }
            }
        }

        double avgR = sampledImg > 0 ? (double)sumR / sampledImg : 0;
        double avgG = sampledImg > 0 ? (double)sumG / sampledImg : 0;
        double avgB = sampledImg > 0 ? (double)sumB / sampledImg : 0;

        dbgPrint("[测试] 全屏非零: %d/%d (%.2f%%)\n",
                 nonZeroFull, sampledFull, sampledFull > 0 ? 100.0*nonZeroFull/sampledFull : 0);
        dbgPrint("[测试] 图片区非零: %d/%d (%.2f%%)\n",
                 nonZeroImg, sampledImg, sampledImg > 0 ? 100.0*nonZeroImg/sampledImg : 0);
        dbgPrint("[测试] 图片区彩色: %d (%.2f%%)\n", coloredImg,
                 sampledImg > 0 ? 100.0*coloredImg/sampledImg : 0);
        dbgPrint("[测试] 图片区平均RGB: R=%.2f G=%.2f B=%.2f\n", avgR, avgG, avgB);
        dbgPrint("[测试] 图片区最大RGBA: (%d,%d,%d,%d)\n", maxR, maxG, maxB, maxA);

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

        CHECK(nonZeroImg > 10, "图片区域有粒子像素(>10)");
        CHECK(coloredImg > 5, "图片区域有彩色粒子(>5)");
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
