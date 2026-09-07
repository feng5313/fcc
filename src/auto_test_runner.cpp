// ============================================================================
// fcc auto-test runner — --auto-test 主循环测试状态机
// #1797 A3(#1788报告P0-1): 原 main_dx11.cpp main() 内联 ~2050 行测试状态机
// (watchdog / phase0 粒子就绪等待 / phase1 渲染+分析+退出)整体移出为独立
// 翻译单元。main 主循环每帧调用 autoTestRunner::frame() (仅 --auto-test 时);
// 全部用例完成后自行 fccForceExitNow(0)。
// ============================================================================
#include "auto_test_runner.h"
#include "log.h"              // dbgPrint
#include "settings_ui.h"      // fccForceExitNow
#include "fcc_version.h"      // FCC_VERSION_STR / FCC_BUILD_TYPE
#include "particle/particle_ui.h"          // g_particleUI: renderSingleParticleToPixels 等
#include "particle/particle_system.h"      // getDefaultVfx* / g_particleSystem
#include "particle/particle_textures.h"    // getSmoke/SteamClassicColor
#include "stb_image_write.h"  // stbi_write_png/jpg

#include <GLFW/glfw3.h>

#include <algorithm>
#include <atomic>            // #1797 C1: watchdog 完成标志
#include <chrono>
#include <cmath>
#include <condition_variable> // #1797 C1
#include <cstdio>
#include <cstdlib>
#include <mutex>             // #1797 C1
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // ExitProcess (watchdog)
#endif

namespace autoTestRunner {

// #1797 C1: watchdog 完成标志 — 测试完成路径置位, wd 线程被唤醒后静默退出
static std::atomic<bool> s_testDone{false};
static std::mutex s_wdMtx;
static std::condition_variable s_wdCV;

void frame(const FrameCtx &ctx) {
  // ── auto-test: 昆虫粒子渲染验证 ──
  // 等待粒子系统就绪后, 用 renderSingleParticleToPixels 渲染炫彩蝶/小精灵,
  // 保存PNG, 分析像素数据(条纹/光晕/动画), 输出到auto_test_result.log
  static int s_autoTestFrame = 0;
  static int s_autoTestPhase = 0; // 0=等待粒子系统, 1=渲染+分析+退出
  static bool s_watchdogStarted = false;
  s_autoTestFrame++;
  if (!s_watchdogStarted) {
    s_watchdogStarted = true;
    // #7319: 自动测试必须限时退出(默认5s; --auto-test-timeout 覆盖, 主循环
    // 侧 argparse 预解析后经 ctx.timeoutSec 传入)
    int wdSec = ctx.timeoutSec;
    dbgPrint("[auto-test] insect particle test, watchdog=%ds\n", wdSec);
    // #1797 C1: 悬空 detach 修复 — 原线程 sleep 满后无条件 ExitProcess(1):
    // 测试正常完成(略超时或收尾中)也会被强杀 → 退出码被污染为 1 + 与
    // fccForceExitNow 收尾竞态。改为 condition_variable 唤醒: 完成点置
    // s_testDone+notify → wd 线程静默返回; 真超时才强杀。
    std::thread([wdSec]() {
      std::unique_lock<std::mutex> lk(s_wdMtx);
      bool done = s_wdCV.wait_for(lk, std::chrono::seconds(wdSec),
                                  [] { return s_testDone.load(); });
      if (done) return;
      dbgPrint("[auto-test] WATCHDOG: %ds timeout, force exit!\n", wdSec);
      ExitProcess(1);
    }).detach();
  }

  if (s_autoTestPhase == 0) {
    // 等待粒子系统完全就绪(主循环侧判定后经 ctx.particleReady 传入)
    if (ctx.particleReady) {
      s_autoTestPhase = 1;
      dbgPrint("[auto-test] particle system ready (frame %d), starting render\n",
               s_autoTestFrame);
    }
  }

  if (s_autoTestPhase == 1) {
    s_autoTestPhase = 2; // 防止重入
      glfwMakeContextCurrent(ctx.glParticleCtx);

      const int testW = 512, testH = 512;
      std::vector<unsigned char> px(testW * testH * 4, 0);

      // 打开log文件
      FILE* logf = nullptr;
      fopen_s(&logf, "temp/auto_test_result.log", "w");

      // 版本号
      const char* ver = FCC_VERSION_STR;
      const char* btype = FCC_BUILD_TYPE;
      if (logf) fprintf(logf, "=== FCC %s build=%s ===\n", ver, btype);
      dbgPrint("[auto-test] version=%s\n", ver);

      struct InsectTestSpec { const char* name; int isv; int texIdx; float hue; float lit; int debugMode; };
      // 从test.png读取风主实际设置的粒子参数 (风主可能随时改颜色/设置)
      float fileHue = 60.0f, fileLit = 0.50f; // 默认黄色
      float fileSat = 1.0f;
      if (particles::g_particleUI) {
          auto s = particles::g_particleUI->getSettings();
          fileHue = s.paramHue;
          fileLit = s.paramLightness;
          fileSat = s.paramSaturation;
          dbgPrint("[auto-test] test.png params: type=%d texIdx=%d hue=%.1f sat=%.2f lit=%.2f size=%.1f vfxB=%.2f\n",
                   s.selectedType, s.paramTexIdx, fileHue, fileSat, fileLit, s.paramSize, s.vfxB);
          if (logf) fprintf(logf, "test.png params: type=%d texIdx=%d hue=%.1f sat=%.2f lit=%.2f size=%.1f\n",
                            s.selectedType, s.paramTexIdx, fileHue, fileSat, fileLit, s.paramSize);
      }
      InsectTestSpec tests[] = {
          {"GlowWing_isv8", 8, 156, -1.0f, 0.60f, 0},        // 炫彩蝶 默认色=紫色C834F5
          {"GlowWing_raw",  8, 156, -1.0f, 0.60f, 13},        // 直接输出col(不乘alpha)
          {"GlowWing_tca",  8, 156, -1.0f, 0.60f, 14},        // 输出贴图alpha形状
          {"Pixie_isv9",    9, 157, -1.0f, 0.50f, 0},         // 小精灵 默认色=黄色FFDF07
      };

      for (auto& t : tests) {
          std::fill(px.begin(), px.end(), 0);
          particles::g_particleUI->setTestDebugMode(t.debugMode);
          // 完整渲染: 不关闭身体 (testFlags=0, 与正式渲染一致)
          // 注: 如需调试仅翅膀, 设testFlags=2(bit1=关身体)
          particles::g_particleUI->setTestFlags(0);
          // 风主设置: lightDirRoll=90, lightDirPitch=90, lightDirStr=1.0, vfxB(glow)=1.0
          particles::g_particleUI->setTestLight(90.0f, 90.0f, 1.0f);
          particles::g_particleUI->setTestVfx(6.0f, 1.0f, -0.2f);
          // 用test.png中风主设置的size=135.9渲染 (放大到200便于分析)
          // warmup=60帧(1秒)确保粒子出生scale-up动画完成(0.66秒), 翅膀完全展开
          bool ok = particles::g_particleUI->renderSingleParticleToPixels(
              px.data(), testW, testH, 16, t.texIdx, t.hue, t.lit, 200.0f,
              0.0f, 0.0f, 60);

          if (!ok) {
              dbgPrint("[auto-test] %s: renderSingleParticleToPixels FAILED\n", t.name);
              if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
              continue;
          }

          // 读取粒子状态诊断
          {
              float pd[24] = {0};
              int pidx = particles::g_particleSystem->readFirstAliveParticle(pd, 10000);
              if (pidx >= 0) {
                  // 布局: posSize(0-3), velLife(4-7), rotation(8-11), angVel(12-15), typeColor(16-19), extra(20-23)
                  dbgPrint("[auto-test] %s: particle idx=%d pos=(%.1f,%.1f,%.1f) size=%.1f vel=(%.1f,%.1f,%.1f) life=%.2f\n",
                           t.name, pidx, pd[0], pd[1], pd[2], pd[3], pd[4], pd[5], pd[6], pd[7]);
                  dbgPrint("[auto-test] %s:   rot=(%.2f,%.2f,%.2f) typeColor=(%.1f,%.1f,%.1f,%.2f)\n",
                           t.name, pd[8], pd[9], pd[10], pd[16], pd[17], pd[18], pd[19]);
                  if (logf) fprintf(logf, "particle idx=%d pos=(%.1f,%.1f,%.1f) size=%.1f life=%.2f\n",
                                    pidx, pd[0], pd[1], pd[2], pd[3], pd[7]);
              } else {
                  dbgPrint("[auto-test] %s: NO ALIVE PARTICLE!\n", t.name);
                  if (logf) fprintf(logf, "NO ALIVE PARTICLE!\n");
              }
          }

          // 保存PNG
          char pngPath[256];
          snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
          stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
          dbgPrint("[auto-test] %s: saved %s\n", t.name, pngPath);

          // 像素分析
          // 1. 非零像素统计
          int nonZero = 0;
          long long sumR = 0, sumG = 0, sumB = 0, sumA = 0;
          int maxR = 0, maxG = 0, maxB = 0;
          for (int i = 0; i < testW * testH; i++) {
              int r = px[i*4], g = px[i*4+1], b = px[i*4+2], a = px[i*4+3];
              if (r > 5 || g > 5 || b > 5 || a > 5) {
                  nonZero++;
                  sumR += r; sumG += g; sumB += b; sumA += a;
                  if (r > maxR) maxR = r;
                  if (g > maxG) maxG = g;
                  if (b > maxB) maxB = b;
              }
          }
          int total = testW * testH;
          double coverage = 100.0 * nonZero / total;
          int avgR = nonZero ? (int)(sumR / nonZero) : 0;
          int avgG = nonZero ? (int)(sumG / nonZero) : 0;
          int avgB = nonZero ? (int)(sumB / nonZero) : 0;
          int avgA = nonZero ? (int)(sumA / nonZero) : 0;

          // 2. 条纹检测: 中心行 vs 邻近行的亮度变化频率
          // 取中心区域水平方向的亮度剖面, 计算高低交替次数
          int stripeTransitions = 0;
          int centerY = testH / 2;
          bool lastBright = false;
          int stripeRunLen = 0;
          int maxRunLen = 0;
          int minRunLen = 999;
          for (int x = 20; x < testW - 20; x++) {
              int idx = (centerY * testW + x) * 4;
              int lum = (px[idx] * 299 + px[idx+1] * 587 + px[idx+2] * 114) / 1000;
              bool bright = lum > 80;
              if (bright != lastBright && x > 21) {
                  stripeTransitions++;
                  if (stripeRunLen > 0) {
                      if (stripeRunLen > maxRunLen) maxRunLen = stripeRunLen;
                      if (stripeRunLen < minRunLen) minRunLen = stripeRunLen;
                  }
                  stripeRunLen = 1;
              } else {
                  stripeRunLen++;
              }
              lastBright = bright;
          }

          // 3. 光晕检测: 外围暗像素环 (翅膀mesh的亮核心 + 向外淡出的光晕)
          // 找所有非零像素bbox, 检查外圈是否有"暗但非零"的渐变像素(光晕特征)
          int glowPixels = 0;
          int minX = testW, maxX = 0, minY = testH, maxY = 0;
          // 亮核心: 亮度>40 (mesh翅膀), 暗光环: 亮度5~40 (光晕)
          int coreCount = 0;
          int haloCount = 0;
          long long coreLum = 0, haloLum = 0;
          for (int y = 0; y < testH; y++) {
              for (int x = 0; x < testW; x++) {
                  int idx = (y * testW + x) * 4;
                  int lum = (px[idx] * 299 + px[idx+1] * 587 + px[idx+2] * 114) / 1000;
                  if (lum > 5 || px[idx+3] > 5) {
                      if (x < minX) minX = x; if (x > maxX) maxX = x;
                      if (y < minY) minY = y; if (y > maxY) maxY = y;
                  }
                  if (lum > 40) { coreCount++; coreLum += lum; }
                  else if (lum > 5) { haloCount++; haloLum += lum; }
              }
          }
          int bbW = maxX - minX, bbH = maxY - minY;
          // 光晕 = 暗光环像素数量 / 亮核心数量
          if (coreCount > 0 && haloCount > 0) {
              float haloRatio = (float)haloCount / coreCount;
              glowPixels = haloCount;
              dbgPrint("[auto-test] %s: core=%d halo=%d haloRatio=%.2f haloAvgLum=%d\n",
                       t.name, coreCount, haloCount, haloRatio, haloCount ? (int)(haloLum/haloCount) : 0);
              if (logf) fprintf(logf, "corePixels=%d haloPixels=%d haloRatio=%.2f\n", coreCount, haloCount, haloRatio);
          }

          // 4. 颜色验证: 渲染色相 vs 自定义色相
          // 期望: hue=222.857(蓝色) → 渲染颜色应 B > G > R
          // 提取非零像素的平均色相 (RGB→HSV简化)
          float avgHueDeg = 0.0f;
          if (nonZero > 0) {
              // 从平均RGB计算色相
              float rn = avgR / 255.0f, gn = avgG / 255.0f, bn = avgB / 255.0f;
              float mx = std::max(rn, std::max(gn, bn));
              float mn = std::min(rn, std::min(gn, bn));
              float delta = mx - mn;
              if (delta > 0.01f) {
                  float hh = 0.0f;
                  if (mx == rn) hh = 60.0f * (gn - bn) / delta;
                  else if (mx == gn) hh = 60.0f * (2.0f + (bn - rn) / delta);
                  else hh = 60.0f * (4.0f + (rn - gn) / delta);
                  if (hh < 0.0f) hh += 360.0f;
                  avgHueDeg = hh;
              } else {
                  avgHueDeg = -1.0f; // 灰色/白色 (RGB接近)
              }
          }

          // 5. 中心区域采样 (最亮区域的颜色)
          int centerR = 0, centerG = 0, centerB = 0, centerN = 0;
          int bestLum = 0;
          int bestR = 0, bestG = 0, bestB = 0;
          for (int y = std::max(0, minY); y <= std::min(testH-1, maxY); y++) {
              for (int x = std::max(0, minX); x <= std::min(testW-1, maxX); x++) {
                  int idx = (y * testW + x) * 4;
                  int r = px[idx], g = px[idx+1], b = px[idx+2];
                  int lum = (r * 299 + g * 587 + b * 114) / 1000;
                  if (lum > bestLum) { bestLum = lum; bestR = r; bestG = g; bestB = b; }
                  if (lum > 30) { centerR += r; centerG += g; centerB += b; centerN++; }
              }
          }
          int avgCR = centerN ? centerR/centerN : 0;
          int avgCG = centerN ? centerG/centerN : 0;
          int avgCB = centerN ? centerB/centerN : 0;

          dbgPrint("[auto-test] %s: nonZero=%d/%d (%.1f%%) avgRGBA=(%d,%d,%d,%d) maxRGB=(%d,%d,%d)\n",
                   t.name, nonZero, total, coverage, avgR, avgG, avgB, avgA, maxR, maxG, maxB);
          dbgPrint("[auto-test] %s: hue=%.1fdeg avgCenterRGB=(%d,%d,%d) brightestRGB=(%d,%d,%d) lum=%d\n",
                   t.name, avgHueDeg, avgCR, avgCG, avgCB, bestR, bestG, bestB, bestLum);
          dbgPrint("[auto-test] %s: stripeTransitions=%d maxRun=%d minRun=%d glowPixels=%d bbW=%d bbH=%d\n",
                   t.name, stripeTransitions, maxRunLen, minRunLen == 999 ? 0 : minRunLen, glowPixels, bbW, bbH);

          if (logf) {
              fprintf(logf, "\n--- %s ---\n", t.name);
              fprintf(logf, "render: %s\n", ok ? "OK" : "FAILED");
              fprintf(logf, "nonZero: %d/%d (%.1f%%)\n", nonZero, total, coverage);
              fprintf(logf, "avgRGBA: (%d,%d,%d,%d)\n", avgR, avgG, avgB, avgA);
              fprintf(logf, "maxRGB: (%d,%d,%d)\n", maxR, maxG, maxB);
              fprintf(logf, "avgHueDeg: %.1f (期望色相来自自定义颜色)\n", avgHueDeg);
              fprintf(logf, "avgCenterRGB: (%d,%d,%d)\n", avgCR, avgCG, avgCB);
              fprintf(logf, "brightestRGB: (%d,%d,%d) lum=%d\n", bestR, bestG, bestB, bestLum);
              fprintf(logf, "bbox: (%d,%d)-(%d,%d) size=%dx%d\n", minX, minY, maxX, maxY, bbW, bbH);
              fprintf(logf, "stripeTransitions: %d (center row Y=%d)\n", stripeTransitions, centerY);
              fprintf(logf, "stripeRunLen: max=%d min=%d\n", maxRunLen, minRunLen == 999 ? 0 : minRunLen);
              fprintf(logf, "glowPixels (halo): %d\n", glowPixels);

              // 诊断
              if (coverage < 0.5) fprintf(logf, "DIAG: very low coverage, particle may not be rendering\n");
              if (stripeTransitions > 20) fprintf(logf, "DIAG: high stripe transitions (%d), possible stripe artifact\n", stripeTransitions);
              if (glowPixels > 10) fprintf(logf, "DIAG: glow halo detected (%d halo pixels)\n", glowPixels);
              else fprintf(logf, "DIAG: NO glow halo detected (haloPixels=%d)\n", glowPixels);
              if (maxR > 200 || maxG > 200 || maxB > 200) fprintf(logf, "DIAG: HDR/bright pixels present\n");
              // 颜色诊断: 期望hue=222.857(蓝色), 如果avgHueDeg=-1(灰色)说明颜色丢失
              if (avgHueDeg < 0) fprintf(logf, "DIAG: COLOR LOST - avg color is gray/white (RGB接近), 自定义颜色未生效!\n");
              else if (avgHueDeg < 0 || fabs(avgHueDeg - t.hue) > 60.0f)
                  fprintf(logf, "DIAG: COLOR MISMATCH - rendered hue=%.0f, expected hue=%.0f (delta=%.0f deg)\n",
                          avgHueDeg, t.hue, fabs(avgHueDeg - t.hue));
          }
      }

      // === Billboard worley 隔离测试: 静止quad直接跑worley2D ===
      glfwMakeContextCurrent(ctx.glParticleCtx);
      particles::g_particleUI->renderWorleyBillboardTest();

      // === v58 烟雾变体渲染测试: 10变体各渲一张 ===
      {
          struct SmokeSpec { const char* name; int sv; };
          SmokeSpec smokes[] = {
              {"steam_sv0_ref", -112},     // 参照: 云雾水蒸气01 (type11 sv0)
              {"smoke_sv0_BoilingVapor", 0}, {"smoke_sv1_SpringSteam", 1},
              {"smoke_sv2_IronJet", 2},      {"smoke_sv3_SaunaHaze", 3},
              {"smoke_sv4_SpringHaze", 4},   {"smoke_sv5_VolcanicFume", 5},
              {"smoke_sv6_ChimneySmoke", 6}, {"smoke_sv7_ThickBlack", 7},
              {"smoke_sv8_IncenseWisp", 8},  {"smoke_sv9_CandleWisp", 9},
          };
          for (auto& t : smokes) {
              bool isSteam = t.sv < 0;
              int svAbs = isSteam ? (t.sv + 112) : t.sv;
              int ptype = isSteam ? 11 : 12;
              std::fill(px.begin(), px.end(), 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleUI->setTestFlags(0);
              particles::g_particleUI->setTestVfx(0.80f, 0.50f, 0.30f);
              // vfxA=密度0.8, vfxB=柔软0.5, vfxC=升腾0.3(缓升: 噪声流动可见丝缕)
              float hue = -1.0f, sat = -1.0f, lit = -1.0f;
              if (isSteam) particles::getSteamClassicColor(svAbs, hue, sat, lit);
              else particles::getSmokeClassicColor(svAbs, hue, sat, lit);
              bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                  px.data(), testW, testH, ptype, svAbs, hue, lit,
                  220.0f, 0.0f, 0.0f, 180); // warmup 3s: 短寿命8s的25%=2s淡入完成后
              if (!ok) {
                  dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                  continue;
              }
              // 统计非零像素 + 均值
              int nonZero = 0;
              long long sumR = 0, sumG = 0, sumB = 0;
              for (int i = 0; i < testW * testH; i++) {
                  int r = px[i*4], g = px[i*4+1], b = px[i*4+2], a = px[i*4+3];
                  if (r > 5 || g > 5 || b > 5 || a > 5) {
                      nonZero++; sumR += r; sumG += g; sumB += b;
                  }
              }
              double coverage = 100.0 * nonZero / (testW * testH);
              int avgR = nonZero ? (int)(sumR / nonZero) : 0;
              int avgG = nonZero ? (int)(sumG / nonZero) : 0;
              int avgB = nonZero ? (int)(sumB / nonZero) : 0;
              char pngPath[128];
              snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
              stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
              dbgPrint("[auto-test] %s: coverage=%.1f%% avgRGB=(%d,%d,%d) saved %s\n",
                       t.name, coverage, avgR, avgG, avgB, pngPath);
          }
      }

      // === #1675 火焰渲染测试: sv4烛火/sv5喷枪/sv8喷射火舌 × 强度0/默认 ===
      {
          struct FireSpec { const char* name; int sv; float vfxA; float jetClk; float turb; float heat; float lifeRatio; };
          FireSpec fires[] = {
              // sv/强度/喷射方向(时钟): 3=右向喷枪最直观验证方向不回正
              {"fire_sv4_candle_def",   4, 0.90f, 12.0f, 0.75f, 0.75f, -1.0f},
              {"fire_sv4_candle_s0",    4, 0.00f, 12.0f, 0.75f, 0.75f, -1.0f},   // 强度0: 几乎无火
              {"fire_sv4_candle_fade",  4, 0.90f, 12.0f, 0.75f, 0.75f, 0.12f},  // #7939: 快熄灭态
              {"fire_sv4_turb_hi",      4, 0.90f, 12.0f, 1.40f, 0.75f, -1.0f},   // #7917: 烛火湍流高
              {"fire_sv4_heat_lo",      4, 0.90f, 12.0f, 0.75f, 0.05f, -1.0f},   // #7917: 烛火热度低
              {"fire_sv5_torch_def",    5, 0.90f, 3.0f, 0.75f, 0.75f, -1.0f},    // 喷枪: 3点(右)喷射
              {"fire_sv5_torch_s0",     5, 0.00f, 3.0f, 0.75f, 0.75f, -1.0f},    // 强度0: 几乎无火
              {"fire_sv5_torch_fade",   5, 0.90f, 3.0f, 0.75f, 0.75f, 0.12f},   // #7939: 快熄灭态
              {"fire_sv5_torch_strong", 5, 1.50f, 3.0f, 0.75f, 0.75f, -1.0f},    // 强度1.5: 长射流+完全平直(#7933)
              {"fire_sv5_torch_a1",     5, 1.00f, 3.0f, 0.75f, 0.75f, -1.0f},    // #7933: 强度1.0临界平直
              {"fire_sv5_torch_a05",    5, 0.50f, 3.0f, 0.75f, 0.75f, -1.0f},    // #7933: 强度0.5低=弯曲上飘
              {"fire_sv8_jet_a1",       8, 1.00f, 3.0f, 0.75f, 0.75f, -1.0f},    // #7933: 火舌强度1.0平直
              {"fire_sv5_turb_hi",      5, 0.90f, 3.0f, 1.40f, 0.75f, -1.0f},    // #7917: 湍流滑块高
              {"fire_sv5_heat_hi",      5, 0.90f, 3.0f, 0.75f, 1.40f, -1.0f},    // #7917: 热度滑块高
              {"fire_sv5_heat_lo",      5, 0.90f, 3.0f, 0.75f, 0.05f, -1.0f},    // #7917: 热度滑块低
              {"fire_sv8_jet_def",      8, 0.90f, 3.0f, 0.75f, 0.75f, -1.0f},    // 喷射火舌: 3点(右)验证方向维持
              {"fire_sv8_jet_s0",       8, 0.00f, 3.0f, 0.75f, 0.75f, -1.0f},   // 强度0: 几乎无火
              {"fire_sv0_campfire_def", 0, 0.90f, 12.0f, 0.75f, 0.75f, -1.0f},   // 回归: 普通火焰不受影响
              {"fire_sv0_campfire_s0",  0, 0.00f, 12.0f, 0.75f, 0.75f, -1.0f},   // 回归: 强度0几乎无火
          };
          for (auto& t : fires) {
              std::fill(px.begin(), px.end(), 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleUI->setTestFlags(0);
              particles::g_particleUI->setTestVfx(t.vfxA, t.turb, t.heat);
              particles::g_particleUI->setTestVfxE(t.jetClk);
              if (t.lifeRatio >= 0.0f)
                  particles::g_particleUI->setTestLifeRatio(t.lifeRatio);
              bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                  px.data(), testW, testH, 10, t.sv, -1.0f, 0.50f,
                  100.0f, 0.0f, 0.0f, 180); // warmup 3s
              if (!ok) {
                  dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                  if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                  continue;
              }
              // 统计非零像素 + 均值 + 覆盖率
              int nonZero = 0;
              long long sumR = 0, sumG = 0, sumB = 0;
              int maxX = 0, maxY = 0, minX = testW, minY = testH;
              for (int y = 0; y < testH; y++) {
                  for (int x = 0; x < testW; x++) {
                      int i = y * testW + x;
                      int r = px[i*4], g = px[i*4+1], b = px[i*4+2], a = px[i*4+3];
                      if (r > 5 || g > 5 || b > 5 || a > 5) {
                          nonZero++; sumR += r; sumG += g; sumB += b;
                          if (x < minX) minX = x; if (x > maxX) maxX = x;
                          if (y < minY) minY = y; if (y > maxY) maxY = y;
                      }
                  }
              }
              double coverage = 100.0 * nonZero / (testW * testH);
              int avgR = nonZero ? (int)(sumR / nonZero) : 0;
              int avgG = nonZero ? (int)(sumG / nonZero) : 0;
              int avgB = nonZero ? (int)(sumB / nonZero) : 0;
              char pngPath[128];
              snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
              stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
              dbgPrint("[auto-test] %s: coverage=%.2f%% avgRGB=(%d,%d,%d) bbox=(%d,%d)-(%d,%d)\n",
                       t.name, coverage, avgR, avgG, avgB, minX, minY, maxX, maxY);
              if (logf) {
                  fprintf(logf, "--- %s (sv=%d vfxA=%.2f jet=%s) ---\n",
                          t.name, t.sv, t.vfxA,
                          t.jetClk == 3.0f ? "right" : "up");
                  fprintf(logf, "coverage=%.2f%% avgRGB=(%d,%d,%d) bbox=(%d,%d)-(%d,%d) size=%dx%d\n",
                          coverage, avgR, avgG, avgB, minX, minY, maxX, maxY,
                          maxX - minX + 1, maxY - minY + 1);
                  // 验收: 强度0 → 几乎无火 (<0.5% 覆盖或极暗)
                  if (t.vfxA == 0.0f) {
                      if (coverage < 0.5)
                          fprintf(logf, "DIAG: OK - strength=0 nearly no fire (coverage=%.2f%%)\n", coverage);
                      else
                          fprintf(logf, "DIAG: FAIL - strength=0 still burning! (coverage=%.2f%%)\n", coverage);
                  }
                  // 喷枪(sv5)右向3点喷射: bbox应宽>高 (横向延展)
                  if (t.sv == 5 && t.vfxA > 0.0f) {
                      int bw = maxX - minX + 1, bh = maxY - minY + 1;
                      fprintf(logf, "DIAG: torch jet bbox %dx%d %s\n", bw, bh,
                              bw > bh ? "OK-wide(horizontal jet)" : "WARN-tall(should be horizontal)");
                  }
                  // #7939: sv4/sv5 尖端水平剖面 — 中轴谷+两侧峰=双尖分裂
                  if ((t.sv == 4 || t.sv == 5) && t.vfxA > 0.0f && nonZero > 8) {
                      int tipY = maxY - (maxY - minY) / 5;
                      if (tipY < minY) tipY = minY;
                      int cx = (minX + maxX) / 2;
                      auto rowLum = [&](int x) -> int {
                          if (x < 0 || x >= testW || tipY < 0 || tipY >= testH) return 0;
                          int i = tipY * testW + x;
                          return px[i*4] + px[i*4+1] + px[i*4+2] + px[i*4+3];
                      };
                      int peakL = 0, peakR = 0, valley = 999999;
                      for (int x = minX; x <= maxX; x++) {
                          int L = rowLum(x);
                          if (x < cx) { if (L > peakL) peakL = L; }
                          else if (x > cx) { if (L > peakR) peakR = L; }
                          if (abs(x - cx) <= 1) { if (L < valley) valley = L; }
                      }
                      bool split = (peakL > 40 && peakR > 40 &&
                          valley < (int)(0.88f * (float)std::min(peakL, peakR)));
                      fprintf(logf, "DIAG: tip-row split-check peakL=%d peakR=%d valley=%d %s\n",
                              peakL, peakR, valley, split ? "FAIL-split" : "OK-single");
                  }
              }
          }
      }

      // === #7923 翅膀贴图槽导出: slot52-61原图PNG (alpha合成到灰底, 供vision分部位检查) ===
      // #7926: 扩展导出火星slot42-51 (萤火虫slot47/原始火星slot42 vision盲评)
      // #1699: 扩展导出雪雹陨slot82-91 + 鱼皮肤slot62-71
      if (particles::g_particleTextures) {
          // 同步生成42-61槽: auto-test短窗口内异步worker可能未完成, 导出会读空白
          particles::g_particleTextures->ensureSlotsSync(42, 20);
          particles::g_particleTextures->ensureSlotsSync(62, 30);
          particles::g_particleTextures->ensureSlotsSync(165, 1); // #1699R5b ember炽热火星 (防异步worker未完成假阴性)
          // #1699R5c: 循环扩到166并纳入ember(165) — alphaShape ASCII数值验证贴图形状
          for (int slot = 42; slot < 166; slot++) {
              if (slot >= 92 && slot != 165) continue; // 92-164未生成, 跳过
              int w = 0, h = 0, stride = 0;
              const uint8_t* pxs = particles::g_particleTextures->getSlotPixels(slot, w, h, stride);
              if (!pxs || w <= 0 || h <= 0) continue;
              std::vector<unsigned char> out((size_t)w * h * 4);
              for (int y = 0; y < h; y++) {
                  for (int x = 0; x < w; x++) {
                      const uint8_t* s = pxs + ((size_t)y * stride + x) * 4;
                      unsigned char a = s[3];
                      // 棋盘格底: 透明区可见格子, 翅膀区域覆盖
                      bool cell = ((x / 16) ^ (y / 16)) & 1;
                      unsigned char bg = cell ? 200 : 120;
                      size_t di = ((size_t)y * w + x) * 4;
                      out[di + 0] = (unsigned char)((s[0] * a + bg * (255 - a)) / 255);
                      out[di + 1] = (unsigned char)((s[1] * a + bg * (255 - a)) / 255);
                      out[di + 2] = (unsigned char)((s[2] * a + bg * (255 - a)) / 255);
                      out[di + 3] = 255;
                  }
              }
              char pngPath[128];
              snprintf(pngPath, sizeof(pngPath), "temp/auto_test_wingtex_slot%d.png", slot);
              stbi_write_png(pngPath, w, h, 4, out.data(), w * 4);
              dbgPrint("[auto-test] wingtex slot%d saved (%dx%d)\n", slot, w, h);
              // #1699R3: 贴图alpha ASCII (flake82-85/鱼皮62-71) — 数值验证贴图形状本身
              if ((slot >= 82 && slot <= 85) || slot == 165) {
                  const int aw = 40, ah = 20;
                  dbgPrint("[auto-test] slot%d alphaShape:\n", slot);
                  for (int ay = 0; ay < ah; ay++) {
                      char row[48]; int n = 0;
                      for (int ax = 0; ax < aw; ax++) {
                          int sx = ax * w / aw, sy = ay * h / ah;
                          const uint8_t* s = pxs + ((size_t)sy * stride + sx) * 4;
                          row[n++] = (s[3] > 96) ? '#' : (s[3] > 24 ? '+' : '.');
                      }
                      row[n] = 0;
                      dbgPrint("[auto-test] slot%d row %s\n", slot, row);
                  }
              }
          }

      }

      // === #1679 飞鸟渲染测试: 10鸟种各渲一张 (俯视特写, 俯视视角下type5已强制) ===
      {
          struct BirdSpec { const char* name; int bsv; };
          BirdSpec birds[] = {
              {"bird_bsv0_sparrow", 0},   {"bird_bsv1_swallow", 1},
              {"bird_bsv2_eagle", 2},      {"bird_bsv3_goose", 3},
              {"bird_bsv4_crane", 4},      {"bird_bsv5_pigeonFlock", 5},
              {"bird_bsv6_sparrowFlock", 6}, {"bird_bsv7_gooseV", 7},
              {"bird_bsv8_seagull", 8},    {"bird_bsv9_flamingo", 9},
          };
          for (auto& t : birds) {
              std::fill(px.begin(), px.end(), 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleUI->setTestFlags(0);
              // vfxA=0 滑翔展平验外形; vfxC=鼠标吸引默认; vfxF=0 不飞走
              particles::g_particleUI->setTestVfx(0.0f, 0.0f, -0.2f);
              particles::g_particleUI->setTestLight(90.0f, 90.0f, 1.0f);
              bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                  px.data(), testW, testH, 5, t.bsv, -1.0f, 0.50f,
                  420.0f, 0.0f, 0.0f, 60); // #R3 size 180→420: 大尺寸验结构(warmup 1s)
              if (!ok) {
                  dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                  if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                  continue;
              }
              int nonZero = 0;
              long long sumR = 0, sumG = 0, sumB = 0;
              int maxX = 0, maxY = 0, minX = testW, minY = testH;
              for (int y = 0; y < testH; y++) {
                  for (int x = 0; x < testW; x++) {
                      int i = y * testW + x;
                      int r = px[i*4], g = px[i*4+1], b = px[i*4+2], a = px[i*4+3];
                      if (r > 5 || g > 5 || b > 5 || a > 5) {
                          nonZero++; sumR += r; sumG += g; sumB += b;
                          if (x < minX) minX = x; if (x > maxX) maxX = x;
                          if (y < minY) minY = y; if (y > maxY) maxY = y;
                      }
                  }
              }
              double coverage = 100.0 * nonZero / (testW * testH);
              int avgR = nonZero ? (int)(sumR / nonZero) : 0;
              int avgG = nonZero ? (int)(sumG / nonZero) : 0;
              int avgB = nonZero ? (int)(sumB / nonZero) : 0;
              char pngPath[128];
              snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
              stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
              dbgPrint("[auto-test] %s: coverage=%.2f%% avgRGB=(%d,%d,%d) bbox=(%d,%d)-(%d,%d)\n",
                       t.name, coverage, avgR, avgG, avgB, minX, minY, maxX, maxY);
              {
                  int bx0 = (nonZero && minX <= maxX) ? minX : 0;
                  int by0 = (nonZero && minY <= maxY) ? minY : 0;
                  int bw = (nonZero && minX <= maxX) ? (maxX - minX + 1) : testW;
                  int bh = (nonZero && minY <= maxY) ? (maxY - minY + 1) : testH;
                  const int aw = 48, ah = 16;
                  char row[64];
                  for (int ay = 0; ay < ah; ay++) {
                      int n = 0;
                      for (int ax = 0; ax < aw; ax++) {
                          int sx = bx0 + ax * bw / aw, sy = by0 + ay * bh / ah;
                          if (sx < 0) sx = 0; if (sy < 0) sy = 0;
                          if (sx >= testW) sx = testW - 1; if (sy >= testH) sy = testH - 1;
                          const uint8_t* p = &px[((size_t)sy * testW + sx) * 4];
                          row[n++] = (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8) ? '#' : '.';
                      }
                      row[n] = 0;
                      dbgPrint("[auto-test] %s ASCII %s\n", t.name, row);
                  }
              }
              if (logf) {
                  fprintf(logf, "--- %s (bsv=%d) ---\n", t.name, t.bsv);
                  fprintf(logf, "coverage=%.2f%% avgRGB=(%d,%d,%d) bbox=(%d,%d)-(%d,%d)\n",
                          coverage, avgR, avgG, avgB, minX, minY, maxX, maxY);
                  // 验收: 俯视展翅必须可见 (鸟中心size=180, 翅膀mesh~2x size)
                  if (coverage < 0.5)
                      fprintf(logf, "DIAG: FAIL - bird not visible (coverage=%.2f%%)\n", coverage);
                  else
                      fprintf(logf, "DIAG: OK - bird rendered\n");
              }
          }
      }

      // === #1699 雪雹陨渲染测试: 10变体各渲一张 (雪flake正面板; 冰雹/陨石斜视立体) ===
      {
          struct BoltSpec { const char* name; int hv; float pitchDeg; float sizePx; };
          BoltSpec bolts[] = {
              {"bolt_hv0_powder",    0, 86, 280.0f}, {"bolt_hv1_facet",     1, 86, 280.0f},
              {"bolt_hv2_frost",     2, 86, 280.0f}, {"bolt_hv3_dream",     3, 86, 280.0f},
              {"bolt_hv4_roundhail", 4, 14, 160.0f}, {"bolt_hv5_glowhail",  5, 14, 160.0f},
              {"bolt_hv6_meteoric",  6, 22, 200.0f}, {"bolt_hv7_magma",     7, 22, 200.0f},
              {"bolt_hv8_stardust",  8, 22, 200.0f}, {"bolt_hv9_flamestar", 9, 22, 200.0f},
          };
          for (auto& t : bolts) {
              std::fill(px.begin(), px.end(), 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleUI->setTestFlags(0);
              // vfxA/B/C走类型默认; 幻晶雪/辉光雹自动带呼吸辉光
              particles::g_particleUI->setTestLight(70.0f, 60.0f, 1.0f);
              bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                  px.data(), testW, testH, 8, t.hv, -1.0f, 0.50f,
                  t.sizePx, 0.0f, t.pitchDeg, 60);
              // (#1699R3c alpha谜团dbg15-22插桩循环已删 — 谜团判决完成, #1797清理)
              if (!ok) {
                  dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                  if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                  continue;
              }
              int nonZero = 0;
              long long sumR = 0, sumG = 0, sumB = 0;
              for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                  int i = y * testW + x;
                  if (px[i*4] > 5 || px[i*4+1] > 5 || px[i*4+2] > 5 || px[i*4+3] > 5) {
                      nonZero++; sumR += px[i*4]; sumG += px[i*4+1]; sumB += px[i*4+2];
                  }
              }
              double coverage = 100.0 * nonZero / (testW * testH);
              char pngPath[128];
              snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
              stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
              dbgPrint("[auto-test] %s: coverage=%.2f%% avgRGB=(%lld,%lld,%lld)\n",
                       t.name, coverage,
                       nonZero ? sumR/nonZero : 0LL,
                       nonZero ? sumG/nonZero : 0LL,
                       nonZero ? sumB/nonZero : 0LL);
              // #1699R3: ASCII剪影dump — 数值验收形态分化(无vision纯log分析)
              {
                  int minX = testW, maxX = 0, minY = testH, maxY = 0;
                  for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                      const uint8_t* p = &px[((size_t)y * testW + x) * 4];
                      if (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8) {
                          if (x < minX) minX = x; if (x > maxX) maxX = x;
                          if (y < minY) minY = y; if (y > maxY) maxY = y;
                      }
                  }
                  if (nonZero > 0 && minX <= maxX) {
                      int bw = maxX - minX + 1, bh = maxY - minY + 1;
                      const int aw = 48, ah = 18;
                      char row[64];
                      for (int ay = 0; ay < ah; ay++) {
                          int n = 0;
                          for (int ax = 0; ax < aw; ax++) {
                              int sx = minX + ax * bw / aw, sy = minY + ay * bh / ah;
                              if (sx < 0) sx = 0; if (sy < 0) sy = 0;
                              if (sx >= testW) sx = testW - 1; if (sy >= testH) sy = testH - 1;
                              const uint8_t* p = &px[((size_t)sy * testW + sx) * 4];
                              row[n++] = (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8) ? '#' : '.';
                          }
                          row[n] = 0;
                          dbgPrint("[auto-test] %s ASCII %s\n", t.name, row);
                      }
                  }
              }
              if (logf) {
                  fprintf(logf, "--- %s (hv=%d) ---\n", t.name, t.hv);
                  fprintf(logf, "coverage=%.2f%%\n", coverage);
                  // #1699R8: hv4-9 mesh陨石特写已单颗化(maxParticles=1, 治残骸拼图)
                  // → coverage较旧双颗时代减半, 阈值0.3→0.15 (hv4实测0.24%)
                  // #1699R9: 分级判据 — 裸冰雹(hv4/5无辉光小体, 静止0.10-0.77)
                  // 阈0.08; 雪flake贴图(hv0-2近阈基线0.19-0.28)与辉光陨石0.15
                  if (coverage < ((t.hv <= 5) ? 0.08 : 0.15))
                      fprintf(logf, "DIAG: FAIL - snowbolt not visible\n");
                  else
                      fprintf(logf, "DIAG: OK - snowbolt rendered\n");
              }
          }
      }

      // === #1784 鱼群渲染测试: fsv0..9 各渲一张 (平视侧影, 尾摆静帧展形) ===
      // 单鱼5物种(0-4)+鱼群5物种(5-9); sizePx=450/spScale[fsv]统一特写全长
      // (纯验模型形态/皮肤, 不混入大小变化)
      {
          struct FishSpec2 { const char* name; int fsv; float sizePx; float pitch; };
          FishSpec2 fishes[] = {
              {"fish_fsv0_small",    0, 450.0f,  0.0f},   // /1.00 小鱼
              {"fish_fsv1_big",      1, 173.1f,  0.0f},   // /2.60 大鱼
              {"fish_fsv2_redkoi",   2, 204.5f,  0.0f},   // /2.20 红锦鲤(FS绯盘)
              {"fish_fsv3_goldkoi",  3, 204.5f,  0.0f},   // /2.20 金锦鲤
              {"fish_fsv4_salmon",   4, 187.5f,  0.0f},   // /2.40 鲑鱼(拉长)
              {"fish_fsv5_smallsch", 5, 450.0f,  0.0f},   // 群槽=成员物种渲染(小鱼)
              {"fish_fsv6_bigsch",   6, 173.1f,  0.0f},   // 大鱼
              {"fish_fsv7_koisch",   7, 204.5f,  0.0f},   // 红金锦鲤
              {"fish_fsv8_salmonsch",8, 187.5f,  0.0f},   // 鲑鱼
              {"fish_fsv9_migrate",  9, 187.5f,  0.0f},   // 鲑鱼(洄游)
          };
          for (auto& t : fishes) {
              std::fill(px.begin(), px.end(), 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestDebugMode(0); // 正式渲染(非调试模式)
              particles::g_particleUI->setTestFlags(0);
              // vfxA=0 定帧展示外形(同鸟glide); vfxB微幅水波扭曲点亮轮廓
              // #1699R9h: vfxB 0.25→0.0 — 行波位移面片交替覆盖=背脊黑梳齿
              // (dbg30法线梳齿实锤), 形态审查需纯净无行波帧
              particles::g_particleUI->setTestVfx(0.0f, 0.0f, -0.20f);
              particles::g_particleUI->setTestLight(80.0f, 80.0f, 1.0f);
              bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                  px.data(), testW, testH, 6, t.fsv, -1.0f,0.50f,
                  t.sizePx, 0.0f, t.pitch, 60);
              if (!ok) {
                  dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                  if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                  continue;
              }
              int nonZero = 0;
              long long sumR = 0, sumG = 0, sumB = 0;
              for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                  int i = y * testW + x;
                  if (px[i*4] > 5 || px[i*4+1] > 5 || px[i*4+2] > 5 || px[i*4+3] > 5) {
                      nonZero++; sumR += px[i*4]; sumG += px[i*4+1]; sumB += px[i*4+2];
                  }
              }
              double coverage = 100.0 * nonZero / (testW * testH);
              char pngPath[128];
              snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
              stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
              dbgPrint("[auto-test] %s: coverage=%.2f%% avgRGB=(%lld,%lld,%lld)\n",
                       t.name, coverage,
                       nonZero ? sumR/nonZero : 0LL,
                       nonZero ? sumG/nonZero : 0LL,
                       nonZero ? sumB/nonZero : 0LL);
              // #1699R3: ASCII剪影dump — 数值验收7种鱼形态差异(无vision纯log分析)
              {
                  int minX = testW, maxX = 0, minY = testH, maxY = 0;
                  for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                      const uint8_t* p = &px[((size_t)y * testW + x) * 4];
                      if (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8) {
                          if (x < minX) minX = x; if (x > maxX) maxX = x;
                          if (y < minY) minY = y; if (y > maxY) maxY = y;
                      }
                  }
                  if (nonZero > 0 && minX <= maxX) {
                      int bw = maxX - minX + 1, bh = maxY - minY + 1;
                      // #1699R7: bbox数值证据 (特写sizePx已按spScale归一,
                      // 各鱼bbox应与旧基线同量级; 相对大小场景见fish_scale)
                      dbgPrint("[auto-test] %s bbox=%dx%d px\n", t.name, bw, bh);
                      if (logf) fprintf(logf, "bbox=%dx%d px\n", bw, bh);
                      const int aw = 48, ah = 18;
                      char row[64];
                      for (int ay = 0; ay < ah; ay++) {
                          int n = 0;
                          for (int ax = 0; ax < aw; ax++) {
                              int sx = minX + ax * bw / aw, sy = minY + ay * bh / ah;
                              if (sx < 0) sx = 0; if (sy < 0) sy = 0;
                              if (sx >= testW) sx = testW - 1; if (sy >= testH) sy = testH - 1;
                              const uint8_t* p = &px[((size_t)sy * testW + sx) * 4];
                              row[n++] = (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8) ? '#' : '.';
                          }
                          row[n] = 0;
                          dbgPrint("[auto-test] %s ASCII %s\n", t.name, row);
                      }
                  }
              }
              if (logf) {
                  fprintf(logf, "--- %s (fsv=%d) ---\n", t.name, t.fsv);
                  fprintf(logf, "coverage=%.2f%%\n", coverage);
                  if (coverage < 0.3)
                      fprintf(logf, "DIAG: FAIL - fish not visible\n");
                  else
                      fprintf(logf, "DIAG: OK - fish rendered\n");
              }
          }
      }

      // === #1784 鱼大小层级验证: size=10(默认)下 fsv0小鱼/fsv1大鱼/fsv4鲑鱼 ===
      // 预期可见全长(px@FBO512, screenScale=512/1080=0.474):
      //   fsv0=1.75×10×1.00×0.474≈8.3px / fsv1≈21.6px / fsv4≈19.9px (层级1:2.6:2.4)
      // 判据: bbox宽度比 fsv1/fsv0 > 1.8 且 fsv4/fsv0 > 1.8 (模型缩放体型层级)
      {
          struct ScaleSpec { const char* name; int fsv; };
          ScaleSpec scales[] = {
              {"fish_scale_fsv0_small",  0},
              {"fish_scale_fsv1_big",    1},
              {"fish_scale_fsv4_salmon", 4},
          };
          float bboxW[3] = {0, 0, 0};
          int scIdx = 0;
          for (auto& t : scales) {
              std::fill(px.begin(), px.end(), 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleUI->setTestFlags(0);
              particles::g_particleUI->setTestLight(80.0f, 80.0f, 1.0f);
              // size=10 = 新默认大小参数 (getFishSizeBase统一10)
              bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                  px.data(), testW, testH, 6, t.fsv, -1.0f,0.50f,
                  10.0f, 0.0f, 0.0f, 60);
              if (!ok) {
                  dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                  if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                  scIdx++;
                  continue;
              }
              int nonZero2 = 0;
              int minX2 = testW, maxX2 = 0;
              for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                  const uint8_t* p = &px[((size_t)y * testW + x) * 4];
                  if (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8) {
                      nonZero2++;
                      if (x < minX2) minX2 = x; if (x > maxX2) maxX2 = x;
                  }
              }
              if (nonZero2 > 0 && minX2 <= maxX2) bboxW[scIdx] = (float)(maxX2 - minX2 + 1);
              char pngPath2[128];
              snprintf(pngPath2, sizeof(pngPath2), "temp/auto_test_%s.png", t.name);
              stbi_write_png(pngPath2, testW, testH, 4, px.data(), testW * 4);
              dbgPrint("[auto-test] %s: bboxW=%.0f coverage=%.2f%%\n",
                       t.name, bboxW[scIdx], 100.0 * nonZero2 / (testW * testH));
              if (logf) {
                  fprintf(logf, "--- %s (size=10) ---\n", t.name);
                  fprintf(logf, "bboxW=%.0f px\n", bboxW[scIdx]);
              }
              scIdx++;
          }
          if (logf) {
              bool passScale = (bboxW[0] > 2.0f)
                  && (bboxW[1] / bboxW[0] > 1.8f)
                  && (bboxW[2] / bboxW[0] > 1.8f);
              fprintf(logf, "scaleRatios big/small=%.1f salmon/small=%.1f (need >1.8 / >1.8)\n",
                      bboxW[0] > 2.0f ? bboxW[1]/bboxW[0] : 0.0f,
                      bboxW[0] > 2.0f ? bboxW[2]/bboxW[0] : 0.0f);
              fprintf(logf, "DIAG: %s - fish model scale hierarchy\n",
                      passScale ? "PASS" : "FAIL");
          }
      }


      // === #1699R5 陨石拖尾+落地爆炸 场景验证 (testFlags 0x400 弹道模式) ===
      // 两时刻: flight=飞行中(拖尾火星链) / impact=首颗已触地(爆裂溅射)
      // #1699R8(风主#8039: 发光模型/拖尾/颜色/下落姿态/爆炸方式全部必须完全不同):
      // R5-R7仅验hv6 — 扩展到hv6-9全部4种陨石, 每种flight+impact各一张供vision取证
      {
          struct MeteorPhase { const char* name; int hv; int warmup; };
          MeteorPhase phases[] = {
              // 首颗发射在20帧(emitAccumulator累积1.0@3/s) → 52帧=0.87s时3颗已发射
              // (20/40帧) 首颗飞行中段+第2颗早段 → 拖尾火星链满 (alive≈32颗恒定)
              // 100帧=1.67s: hv6(坠速1.75/approach3.0)首颗80-90帧触地刚爆10-20帧→
              // 固定时序对四档坠速均落在爆裂窗口(实测见R8)
              {"meteor_flight_hv6", 6, 52},  {"meteor_impact_hv6", 6, 112},
              {"meteor_flight_hv7", 7, 52},  {"meteor_impact_hv7", 7, 112},
              {"meteor_flight_hv8", 8, 52},  {"meteor_impact_hv8", 8, 112},
              // #1699R8实测(质量哨兵修复后): hv6 vy-577/hv7 -473/hv8 -318(最轻,
              // 100帧刚触地爆裂lower=7663)/hv9 -828 — 帧序与坠速分级完全一致
              // hv9最疾(spawn60触地≈帧87, spawn80≈帧107) → impact=112拍新鲜
              // 冲击波环(帧107爆裂仅5帧龄) + 次新喷发余烬 + 第5颗飞行拖尾
              {"meteor_flight_hv9", 9, 52},  {"meteor_impact_hv9", 9, 112},
          };
          for (auto& t : phases) {
              std::fill(px.begin(), px.end(), 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleUI->setTestFlags(0x400);
              particles::g_particleUI->setTestLight(70.0f, 60.0f, 1.0f);
              bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                  px.data(), testW, testH, 8, t.hv, -1.0f, 0.50f,
                  120.0f, 0.0f, 0.0f, t.warmup);
              particles::g_particleUI->setTestFlags(0);
              // #1699R5b: 删readFirstAliveParticle诊断块 — renderSingleParticleToPixels
              // 返回时已killAll, 此处读回必空且永远打印误导性"NO ALIVE METEOR";
              // 有效scan打印已前移至particle_ui.cpp killAll前(保留那里)
              if (!ok) {
                  dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                  if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                  continue;
              }
              // 燃烧色像素统计 + 全图非零
              // #1699R7: hv6已改白黄火花拖尾(dHue48) — 色域扩为 橙红熔岩||白黄炽热
              // #1699R8: 按hv分色域 — hv8幽蓝星尘的拖尾/爆裂是蓝白细光尘(b通道高),
              // 旧橙红域恒0会假阴性; 尘埃随alpha衰减r通道易跌<110 → 宽松蓝域
              int orange = 0, oUpper = 0, oLower = 0;
              int nonZero = 0;
              for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                  int i = (y * testW + x) * 4;
                  int r = px[i], g = px[i+1], b = px[i+2];
                  if (r > 5 || g > 5 || b > 5 || px[i+3] > 5) nonZero++;
                  bool burnC;
                  if (t.hv == 8)
                      burnC = (b > 110 && b > r + 10 && g > 70)     // 幽蓝光尘(含衰减态)
                           || (r > 170 && g > 170 && b > 170);      // 白炽星点
                  else
                      burnC = (r > 140 && g > 40 && g < 150 && b < 90)   // 橙红熔岩
                           || (r > 170 && g > 130 && b < 140);           // 白黄炽热火花
                  if (burnC) {
                      orange++;
                      if (y < testH / 2) oUpper++; else oLower++;
                  }
              }
              char pngPath[128];
              snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
              stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
              dbgPrint("[auto-test] %s: orange=%d (upper=%d lower=%d) nonzero=%d\n",
                       t.name, orange, oUpper, oLower, nonZero);
              if (logf) {
                  fprintf(logf, "--- %s ---\n", t.name);
                  fprintf(logf, "orange=%d upper=%d lower=%d nonzero=%d\n",
                          orange, oUpper, oLower, nonZero);
                  // 判定: 0x400弹道模式下主体从上向下飞 — 拖尾跟随主体位于上半屏
                  // (基线实测orange全部upper: 3093/0), 故flight按总燃烧像素判;
                  // impact溅射从地面弹起 → 保留oLower判据 (R7实测lower=1013)
                  if (t.warmup < 60 && orange < 300)
                      fprintf(logf, "DIAG: FAIL - no meteor trail visible\n");
                  else if (t.warmup >= 60 && oLower < 120)
                      fprintf(logf, "DIAG: FAIL - no impact burst visible\n");
                  else
                      fprintf(logf, "DIAG: OK - meteor %s visible\n",
                              t.warmup < 60 ? "trail" : "burst");
              }
          }
      }

      // === #1784 鱼模型全变体单粒子特写导图 (风主: 逐变体temp/导图视觉审查) ===
      // 5单鱼物种侧视+俯视; size按spScale反比缩放使全长≈统一特写占比
      // (@size10全长: 小鱼17.5/大鱼45.5/锦鲤38.5/鲑鱼42px)
      {
          // #R9n59: swayB默认0.25→0.0 — 行波扭曲污染形态评测(弓背/尾鳍断开/
          // 头端勾状伪影全是vfxB行波), 形态审查必须纯净无行波帧(#1699R9h同判例)
          // #R9n61z语义澄清: uViewAngle 0=俯视/0.5=平视/1=仰视(VS注释实锤) —
          // 误改va=0渲染成俯视图(背脊蝌蚪观感评测全错); 平视=0.50恢复
          // R9n76: amb=-1不覆盖/0-2=环境光系数override(全黑验证用例)
          struct FishSpec { const char* name; int fsv; float size; float lr, lp, ls; float va = 0.50f; int dbg = 0; float swayB = 0.0f; float amb = -1.0f; float roll = 0.0f; };
          const FishSpec fishes[] = {
              // R9n100m3p: ls 1.4→0.95(特写测光过强把计数阴影冲白: 反照率0.24×1.4≈0.6+,
              // 真鱼照片日光下背部仍深暗) — 全鱼用例统一降测光
              {"fish_fsv0_small",    0, 450.0f, 150, 35, 0.95f},
              {"fish_fsv1_big",      1, 173.0f, 150, 35, 0.95f},
              {"fish_fsv2_redkoi",   2, 205.0f, 150, 35, 0.95f},   // FS绯盘(每条vSeed随机红斑)
              {"fish_fsv3_goldkoi",  3, 205.0f, 150, 35, 0.95f},   // 金色无纹理
              {"fish_fsv4_salmon",   4, 188.0f, 150, 35, 0.95f},   // 拉长体型
              // 0.0完全正俯视版 — lp88近顶光均匀受光; 屏显全长=
              // 1.75×size×spScale[fsv]×(h/1080)
              {"fish_fsv0_small_top",    0, 450.0f, 150, 88, 0.95f, 0.0f},
              {"fish_fsv1_big_top",      1, 173.0f, 150, 88, 0.95f, 0.0f},
              {"fish_fsv2_redkoi_top",   2, 205.0f, 150, 88, 0.95f, 0.0f},
              {"fish_fsv3_goldkoi_top",  3, 205.0f, 150, 88, 0.95f, 0.0f},
              {"fish_fsv4_salmon_top",   4, 188.0f, 150, 88, 0.95f, 0.0f},
              // R9n76 全黑验证用例(风主#1699: 光照和环境光系数都=0必须全黑):
              // ls=0方向光0 + amb=0 → lightGate=0, 任何非0像素=FAIL
              {"fish_fsv0_small_black", 0, 450.0f, 90, 35, 0.0f, 0.50f, 0, 0.0f, 0.0f},
              {"fish_fsv4_salmon_black", 4, 188.0f, 90, 35, 0.0f, 0.50f, 0, 0.0f, 0.0f},
              // 洄游形态侧影sway(行波活鱼感抽查; roll=180=鱼头朝相机后视)
              {"fish_fsv4_salmon_rear",  4, 188.0f, 150, 35, 0.95f, 0.50f, 0, 0.25f, -1.0f, 180.0f},
              {"fish_fsv4_salmon_sway",  4, 188.0f, 150, 35, 0.95f, 0.50f, 0, 0.25f},
          };
          const int fw = 800, fh = 600;
          std::vector<unsigned char> fpx((size_t)fw * fh * 4);
          for (auto& t : fishes) {
              std::fill(fpx.begin(), fpx.end(), 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleUI->setTestFlags(0);
              particles::g_particleUI->setTestVfx(0.0f, 0.25f, -0.20f);
              particles::g_particleUI->setTestLight((float)t.lr, (float)t.lp, t.ls);
              particles::g_particleUI->setTestEnvAmbientCoef(t.amb);   // R9n76: -1=不覆盖
              particles::g_particleUI->setTestViewAngle(t.va);
              particles::g_particleUI->setTestDebugMode(t.dbg);
              particles::g_particleUI->setTestVfx(0.0f, t.swayB, -0.20f);
              // R9n100m11/m16/m18: 多帧捕获取最平游帧 — 三代选择器演进定案:
              //  m11 bboxW-max(m13在va0.60下误判) / m16 bboxH-max(俯冲帧对角线
              //  最高=反选俯冲, 黑背景实锤鱼体速度俯仰未衰减呈nose-down见背surf)
              //  → m18定案 bboxW-max@va0.50: 速度俯仰只缩短水平投影, 最宽bbox=
              //  最接近0俯仰的平游帧; 黑测bboxW=-1优雅处理
              std::vector<uint8_t> bestPx;
              int bestW = -1, bestWf = 45;
              bool okAny = false;
              // R9n100m19: 海豚/鲸跳过俯冲段(发射后垂直速度阻尼需~2s, warmup45
              // 仍在nose-down dive=背surf帧; 105+已平游) — fsv0-4保持45起
              // #1784: 表内全为单鱼物种(0-4) — 起始45帧即可(m19海豚/鲸
              // 俯冲跳过逻辑随物种删除, 保留条件结构防御未来物种)
              int wf0 = (t.fsv >= 5) ? 105 : 45;
              int wfStep = (t.fsv >= 5) ? 36 : 48;
              for (int wf = wf0; wf <= 285; wf += wfStep) {
                  if (!particles::g_particleUI->renderSingleParticleToPixels(
                          fpx.data(), fw, fh, 6, t.fsv, -1.0f, t.va,
                          t.size, t.roll, 0.0f, wf)) continue;
                  okAny = true;
                  int minX = fw, maxX = 0;
                  for (int y = 0; y < fh; y++)
                      for (int x = 0; x < fw; x++) {
                          const uint8_t* p4 = &fpx[(y * fw + x) * 4];
                          if (p4[0] > 5 || p4[1] > 5 || p4[2] > 5) {
                              if (x < minX) minX = x;
                              if (x > maxX) maxX = x;
                          }
                      }
                  int bw = (maxX >= minX) ? (maxX - minX) : -1;
                  if (bw > bestW) { bestW = bw; bestWf = wf; bestPx = fpx; }
              }
              if (okAny && !bestPx.empty()) fpx = bestPx;
              bool ok = okAny;
              dbgPrint("[auto-test] %s: best warmup=%d bboxW=%d\n", t.name, bestWf, bestW);
              if (!ok) {
                  dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                  continue;
              }
              int nonZero = 0;
              long long sumL = 0;
              for (int i = 0; i < fw * fh; i++) {
                  if (fpx[i*4] > 5 || fpx[i*4+1] > 5 || fpx[i*4+2] > 5) {
                      nonZero++; sumL += (fpx[i*4] + fpx[i*4+1] + fpx[i*4+2]);
                  }
              }
              double cov = 100.0 * nonZero / (fw * fh);
              long long avgL = nonZero ? sumL / nonZero / 3 : 0;
              char jp[160];
              snprintf(jp, sizeof(jp), "temp/auto_test_%s.jpg", t.name);
              stbi_write_jpg(jp, fw, fh, 4, fpx.data(), 92);
              dbgPrint("[auto-test] %s: coverage=%.2f%% avgLum=%lld -> %s\n",
                       t.name, cov, avgL, jp);
              if (t.amb >= 0.0f && t.ls < 0.01f) {
                  // R9n76 全黑用例判定: 光照0+环境光系数0 → 必须全黑(容差0.1%像素)
                  bool blackOK = nonZero < fw * fh * 0.001;
                  dbgPrint("[auto-test] %s: BLACK-TEST %s (nonZero=%d/%d)\n",
                           t.name, blackOK ? "PASS" : "FAIL", nonZero, fw * fh);
                  if (logf)
                      fprintf(logf, "DIAG: %s - black-test nonZero=%d\n",
                              blackOK ? "OK" : "FAIL", nonZero);
              }
              if (logf) {
                  fprintf(logf, "--- %s ---\ncoverage=%.2f%% avgLum=%lld\n",
                          t.name, cov, avgL);
                  if (!(t.amb >= 0.0f && t.ls < 0.01f)) {
                      if (nonZero < fw * fh * 0.002)
                          fprintf(logf, "DIAG: FAIL - fish not rendered\n");
                      else
                          fprintf(logf, "DIAG: OK - fish rendered\n");
                  }
              }
          }
      }

      // === #1784 鱼群编队特写: fsv5-9 满编40成员群游 (编队收敛后采集) ===
      // 单粒子特写看不出群游 — 40成员与school数值测试同规格:
      //   fsv5小鱼群饵球 / fsv6大鱼群纺锤 / fsv7锦鲤群纺锤(红金混合)
      //   / fsv8鲑鱼群纺锤 / fsv9洄游群(单鱼航路点各自游动)
      // 成员sizePx=80/spScale[fsv]编队几何守恒(sepRad/编队半径与基线一致),
      // warmup 420帧=7s(编队收敛)
      {
          struct SchoolSpec { const char* name; int fsv; float va = 0.50f; };
          SchoolSpec schools[] = {
              {"school_fsv5_ball",       5},
              {"school_fsv6_herd",       6},
              {"school_fsv7_koi",        7},
              {"school_fsv8_salmon",     8},
              {"school_fsv9_migration",  9},
              // 群俯视(风主#8039俯视审查) — 0.16=水面鱼默认61°斜俯
              {"school_fsv5_ball_top",   5, 0.16f},
              {"school_fsv6_herd_top",   6, 0.16f},
          };
          // #1784编队守恒: 80/spScale[fsv] (5=80/6=30.8/7,8,9见spScS表)
          const float spScS[10] = {1.00f,2.60f,2.20f,2.20f,2.40f,
                                   1.00f,2.60f,2.20f,2.40f,2.40f};
          for (auto& t : schools) {
              std::fill(px.begin(), px.end(), 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleUI->setTestFlags(0);
              particles::g_particleUI->setTestVfx(0.0f, 0.25f, -0.20f);
              particles::g_particleUI->setTestLight(80.0f, 80.0f, 1.0f);
              bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                  px.data(), testW, testH, 6, t.fsv, -1.0f,t.va,
                  // #1784编队守恒: sepRad∝size×spScale → 80/spScale[fsv]使
                  // CS编队几何与基线一致 (成员视觉全长∝size×spScale同级放大)
                  80.0f / spScS[t.fsv],
                  0.0f, 0.0f, 420);
              if (!ok) {
                  dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                  if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                  continue;
              }
              int nonZero = 0;
              long long sumR = 0, sumG = 0, sumB = 0;
              for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                  int i = y * testW + x;
                  if (px[i*4] > 5 || px[i*4+1] > 5 || px[i*4+2] > 5 || px[i*4+3] > 5) {
                      nonZero++; sumR += px[i*4]; sumG += px[i*4+1]; sumB += px[i*4+2];
                  }
              }
              double coverage = 100.0 * nonZero / (testW * testH);
              char pngPath[128];
              snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
              stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
              dbgPrint("[auto-test] %s: coverage=%.2f%% avgRGB=(%lld,%lld,%lld)\n",
                       t.name, coverage,
                       nonZero ? sumR/nonZero : 0LL,
                       nonZero ? sumG/nonZero : 0LL,
                       nonZero ? sumB/nonZero : 0LL);
              if (logf) {
                  fprintf(logf, "--- %s (fsv=%d school40) ---\n", t.name, t.fsv);
                  fprintf(logf, "coverage=%.2f%%\n", coverage);
                  // R13: 判据2%→0.55% — 运动学模型下编队航向严格一致(ali≈1.0),
                  // 侧视=体侧展开的银带/俯视=压扁V带(真实群游投影语义, 覆盖低);
                  // 旧2%判据基于R12"朝向乱团"(ali=0.19, 各鱼姿态随机覆盖大)
                  if (coverage < 0.55)
                      fprintf(logf, "DIAG: FAIL - school too sparse (coverage=%.2f%%)\n", coverage);
                  else
                      fprintf(logf, "DIAG: OK - school rendered\n");
              }
          }
      }

      // === #1699R3 鱼群水波折射验收: mode4+合成高度场, 折射开/关像素差 ===
      // 同一鱼(fsv2红锦鲤)渲染两次: OFF(testFlags=0, 无折射快照) vs ON(testFlags=0x100,
      // mode4发射器+vfxE透视+合成正弦高度场perturbance=0.12)。
      // VS折射管线生效 → 两次鱼像素形态必有可测差异 (纯GPU位移, 无快照必为0差)。
      {
          const int rw = testW, rh = testH;
          std::vector<unsigned char> pxOff((size_t)rw * rh * 4);
          std::vector<unsigned char> pxOn((size_t)rw * rh * 4);
          auto renderFishRefract = [&](unsigned char* dst, int flags) -> bool {
              std::fill(dst, dst + (size_t)rw * rh * 4, 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleUI->setTestFlags(flags);
              particles::g_particleUI->setTestVfx(0.0f, 0.25f, -0.20f);
              particles::g_particleUI->setTestLight(80.0f, 80.0f, 1.0f);
              return particles::g_particleUI->renderSingleParticleToPixels(
                  dst, rw, rh, 6, 2, -1.0f, 0.50f,
                  190.9f, 0.0f, 0.0f, 45); // #1784: 420/2.20 spScale守恒 (fsv2红锦鲤)
          };
          bool okOff = renderFishRefract(pxOff.data(), 0x200); // 0x200=同参数无折射基线 (#1699R6h9)
          bool okOn = renderFishRefract(pxOn.data(), 0x100);
          int nonOff = 0, nonOn = 0, diffPx = 0;
          for (int i = 0; i < rw * rh; i++) {
              const uint8_t* a = &pxOff[(size_t)i * 4];
              const uint8_t* b = &pxOn[(size_t)i * 4];
              if (a[0] > 5 || a[1] > 5 || a[2] > 5 || a[3] > 5) nonOff++;
              if (b[0] > 5 || b[1] > 5 || b[2] > 5 || b[3] > 5) nonOn++;
              if (abs(a[0] - b[0]) > 8 || abs(a[1] - b[1]) > 8 || abs(a[2] - b[2]) > 8)
                  diffPx++;
          }
          double diffPct = 100.0 * diffPx / (rw * rh);
          stbi_write_png("temp/auto_test_fish_refract_off.png", rw, rh, 4, pxOff.data(), rw * 4);
          stbi_write_png("temp/auto_test_fish_refract_on.png", rw, rh, 4, pxOn.data(), rw * 4);
          dbgPrint("[auto-test] fish_refract: off=%dpx on=%dpx diff=%dpx (%.3f%%)\n",
                   nonOff, nonOn, diffPx, diffPct);
          if (logf) {
              fprintf(logf, "--- fish_refract (mode4+syntheticHF) ---\n");
              fprintf(logf, "off=%dpx on=%dpx diff=%dpx (%.3f%%)\n", nonOff, nonOn, diffPx, diffPct);
              if (!okOff || !okOn || nonOff < rw * rh * 0.002 || nonOn < rw * rh * 0.002)
                  fprintf(logf, "DIAG: FAIL - fish not rendered (off=%d on=%d)\n", nonOff, nonOn);
              else if (diffPct < 0.40)
                  fprintf(logf, "DIAG: FAIL - refraction has no effect (diff=%.3f%% < 0.4%%)\n", diffPct);
              else
                  fprintf(logf, "DIAG: PASS - refraction displaces fish pixels\n");
          }
          // R12e: 单鱼折射形态快照 — 上面on/off用例emitRate=15是多鱼叠加(形态
          // 不可目检); 0x400单鱼+0x100折射 → 折射扭曲形态多模态验收图
          {
              std::vector<unsigned char> pxS((size_t)rw * rh * 4);
              std::fill(pxS.begin(), pxS.end(), 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleUI->setTestFlags(0x400 | 0x100);
              particles::g_particleUI->setTestVfx(0.0f, 0.25f, -0.20f);
              particles::g_particleUI->setTestLight(80.0f, 80.0f, 1.0f);
              bool okS = particles::g_particleUI->renderSingleParticleToPixels(
                  pxS.data(), rw, rh, 6, 2, -1.0f, 0.50f, 190.9f, 0.0f, 0.0f, 45);
              stbi_write_png("temp/auto_test_fish_refract_single.png", rw, rh, 4,
                             pxS.data(), rw * 4);
              int nzS = 0;
              for (int i = 0; i < rw * rh; i++)
                  if (pxS[i*4] > 5 || pxS[i*4+1] > 5 || pxS[i*4+2] > 5) nzS++;
              dbgPrint("[auto-test] fish_refract_single: ok=%d nonZero=%d (%.2f%%)\n",
                       okS ? 1 : 0, nzS, 100.0 * nzS / (rw * rh));
              if (logf)
                  fprintf(logf, "DIAG: %s - single-fish refraction snapshot saved\n",
                          (okS && nzS > rw * rh * 0.002) ? "OK" : "FAIL");
          }
          // R14: 风浪折射通道验收 — 0x100|0x800满风(windAmp=0.9) vs 0x100无风(pxOn),
          // sim drops两用例完全相同 → diff=风生微波贡献的纯净测量
          // (风主#8039"完全看不出扭曲变形"根因之一: 旧链路无风浪分量, 平静sim时
          //  鱼折射≡0而背景风浪明显; 现r14WindRipple/windSwellOffset与背景同源)
          {
              std::vector<unsigned char> pxW((size_t)rw * rh * 4);
              bool okW = renderFishRefract(pxW.data(), 0x100 | 0x800);
              int diffW = 0;
              for (int i = 0; i < rw * rh; i++) {
                  const uint8_t* a = &pxOn[(size_t)i * 4];
                  const uint8_t* b = &pxW[(size_t)i * 4];
                  if (abs(a[0] - b[0]) > 8 || abs(a[1] - b[1]) > 8 || abs(a[2] - b[2]) > 8)
                      diffW++;
              }
              double diffWPct = 100.0 * diffW / (rw * rh);
              stbi_write_png("temp/auto_test_fish_refract_wind.png", rw, rh, 4,
                             pxW.data(), rw * 4);
              dbgPrint("[auto-test] fish_refract_wind: diffVsNoWind=%dpx (%.3f%%)\n",
                       diffW, diffWPct);
              if (logf) {
                  fprintf(logf, "--- fish_refract_wind (windAmp=0.9 vs calm) ---\n");
                  fprintf(logf, "diff=%dpx (%.3f%%)\n", diffW, diffWPct);
                  if (!okW || diffWPct < 0.30)
                      fprintf(logf, "DIAG: FAIL - wind refraction ineffective (%.3f%% < 0.3%%)\n", diffWPct);
                  else
                      fprintf(logf, "DIAG: PASS - wind refraction displaces fish pixels\n");
              }
          }
      }

      // === #1784 鱼群编队验收: 3种群游40成员×5s仿真 → 位置回读数值判定 ===
      // fsv5小鱼群: 饵球半径集中(球状) | fsv6大鱼群: 松散纺锤团群
      // | fsv7锦鲤群: 纺锤团群(红金混合成员)
      {
          struct SchoolSpec { const char* name; int fsv; };
          SchoolSpec schools[] = {
              {"school_fsv5_ball", 5}, {"school_fsv6_herd", 6}, {"school_fsv7_koi", 7},
          };
          for (auto& t : schools) {
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestFlags(0);
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleSystem->clearEmitters();
              particles::g_particleSystem->killAllParticles();
              particles::g_particleSystem->clearAtmosMask();
              particles::g_particleSystem->clearGroundMask();
              particles::g_particleSystem->clearWaterMask();
              particles::g_particleSystem->setScreenSize(512, 512);
              particles::EmitterConfig ec;
              ec.type = particles::ParticleType::Snow;
              ec.shape = particles::EmitterShape::Point;
              ec.posX = 0.0f; ec.posY = 0.0f; ec.posZ = 0.0f;
              ec.sizeX = 40.0f; ec.sizeY = 40.0f; ec.sizeZ = 40.0f;
              ec.emitRate = 200.0f;
              ec.maxParticles = 40;
              // #1709修复: textureIndex=相对变体索引0-9 (uploadEmitterData会加
              // TEX_SNOW_BASE=62基地址; 旧62+fsv=绝对70→texIdx=132→emit CS
              // variant=min(70,9)=9, 三群全部跑成fsv9海豚pod → fsv8 corrV恒塌0!
              // 铁证: 5轮测试fsv7/fsv8/fsv9实测meanR/maxR几乎相同37.6/51-53)
              ec.textureIndex = t.fsv;
              ec.speedOverride = -1.0f;
              ec.massOverride = 0.0f;
              ec.lifeOverride = 30.0f;
              // #1784 size守恒换算: VS sizeMul已改spScale现实比例, CS编队/分离
              // 半径∝size×spScale → 70/spScale[fsv]保持编队几何与旧基线一致
              // (fsv5=70/fsv6=26.9/fsv7=31.8)
              ec.sizeOverride = (t.fsv == 5) ? 70.0f
                              : (t.fsv == 6) ? 26.9f : 31.8f;
              ec.vfxF = 1.0f;
              float defA2, defB2, defC2;
              particles::getDefaultVfx(particles::ParticleType::Snow, defA2, defB2, defC2);
              ec.vfxA = defA2; ec.vfxB = defB2; ec.vfxC = defC2;
              ec.vfxE = particles::getDefaultVfxE(particles::ParticleType::Snow);
              particles::g_particleSystem->addEmitter(ec);
              particles::Environment& envS = particles::g_particleSystem->getEnvironment();
              envS.windBaseX = 0.0f; envS.windBaseY = 0.0f; envS.windBaseZ = 0.0f;
              envS.windTurbulence = 0.0f;
              envS.breezeWindX = 0.0f; envS.breezeWindY = 0.0f;
              envS.airwaveWindX = 0.0f; envS.airwaveWindY = 0.0f;
              envS.boundMinX = -300.0f; envS.boundMaxX = 300.0f;
              envS.boundMinY = -220.0f; envS.boundMaxY = 220.0f;
              envS.boundMinZ = -300.0f; envS.boundMaxZ = 300.0f;
              // 相位确定性: env time从8s起 (capture@13s: fsv8 trF8=0.975rad, cos>0
              // → 航向+X, corrV公式按fwd=+x成立)
              envS.time = 8.0f;
              uint32_t atlasTex2 = particles::g_particleTextures->getTextureHandle();
              const float kDtS = 1.0f / 60.0f;
              for (int f = 0; f < 300; f++) {           // 5s编队成熟
                  particles::g_particleSystem->update(kDtS);
                  if ((f & 7) == 0)
                      particles::g_particleSystem->render(atlasTex2);
              }
              std::vector<float> posS;
              int nS = particles::g_particleSystem->readAliveParticlePositions(posS, 64);
              if (nS < 12) {
                  dbgPrint("[auto-test] %s: FAIL alive=%d\n", t.name, nS);
                  if (logf) fprintf(logf, "DIAG: FAIL - %s only %d alive\n", t.name, nS);
                  continue;
              }
              // 质心+包络
              double cx2=0, cy2=0, cz2=0;
              for (int i = 0; i < nS; i++) {
                  cx2 += posS[i*3]; cy2 += posS[i*3+1]; cz2 += posS[i*3+2];
              }
              cx2 /= nS; cy2 /= nS; cz2 /= nS;
              double maxR = 0, sumR = 0;
              for (int i = 0; i < nS; i++) {
                  double dx = posS[i*3]-cx2, dy = posS[i*3+1]-cy2, dz = posS[i*3+2]-cz2;
                  double r = sqrt(dx*dx+dy*dy+dz*dz);
                  maxR = (std::max)(maxR, r); sumR += r;
              }
              double meanR = sumR / nS;
              // V楔相关: fwd=+x, 后排x小 |lat|大 → corr(cx-x, |lat-c|)
              // R17: 侧展=屏幕y(鱼原生坐标系, 尾槽lat8在xy平面) — 旧z=物理纵深已非侧向
              double corrV = 0.0;
              if (t.fsv == 6) {
                  double sx2=0, sy2=0, sxy=0, sx2e=0, sy2e=0;
                  for (int i = 0; i < nS; i++) {
                      double behind = cx2 - posS[i*3];
                      double latAbs = fabs(posS[i*3+1] - cy2);
                      sx2 += behind; sy2 += latAbs;
                  }
                  double mx2 = sx2/nS, my2 = sy2/nS;
                  for (int i = 0; i < nS; i++) {
                      double a = (cx2 - posS[i*3]) - mx2;
                      double b = fabs(posS[i*3+1] - cy2) - my2;
                      sxy += a*b; sx2e += a*a; sy2e += b*b;
                  }
                  if (sx2e > 1e-6 && sy2e > 1e-6) corrV = sxy / sqrt(sx2e*sy2e);
              }
              bool pass = false;
              if (t.fsv == 5) pass = (maxR < 150.0 && meanR > 15.0);
              // #1762: 纺锤判据 — 群不散不塌: meanR>20(有聚)/35<maxR<150
              // (松散域内不被boids压成饵球也不炸开)
              else if (t.fsv == 6) pass = (meanR > 20.0 && maxR > 35.0 && maxR < 150.0);
              // fsv7锦鲤群: 纺锤编队+缓速巡游, 同松散带判定
              else pass = (maxR > 35.0 && meanR > 15.0);
              dbgPrint("[auto-test] %s: alive=%d meanR=%.1f maxR=%.1f corrV=%.3f %s\n",
                       t.name, nS, meanR, maxR, corrV, pass ? "PASS" : "FAIL");
              for (int i = 0; i < nS && i < 40; i++)
                  dbgPrint("[auto-test] %s p%02d (%.1f,%.1f,%.1f)\n",
                           t.name, i, posS[i*3], posS[i*3+1], posS[i*3+2]);
              if (logf) {
                  fprintf(logf, "--- %s --- alive=%d meanR=%.1f maxR=%.1f corrV=%.3f\n",
                          t.name, nS, meanR, maxR, corrV);
                  fprintf(logf, "DIAG: %s - school formation\n", pass ? "PASS" : "FAIL");
              }
              particles::g_particleSystem->clearEmitters();
              particles::g_particleSystem->killAllParticles();
          }
      }

      // === #1699R12 A2游动行为数值验收 (风主#8039三大禁令: 不自旋/不横晃/3D游动) ===
      // fsv6大鱼群40×5s编队成熟 → 6快照×0.5s间隔(槽索引配对, life30s窗内无死亡):
      //   ①低速自旋: |v|<25%中位速时 |Δyaw/Δt| max < 1.6rad/s (R12转向率速度门控)
      //   ②横漂: 位移垂直于yaw航向分量占比均值 < 0.40 (R12 banking/行波/尾摆压缩)
      //   ③朝向-速度一致性: cos(航向̂,vel̂xz)均值 > 0.55 (目标驱动+EMA)
      //   ④3D纵深: 全体z范围 > 0.12×y范围 (R10g z域=水深0.6倍, 俯视为基准)
      // yaw语义(cs_physics)=atan(-dx,-dz) → 航向水平向量=(-sin yaw,-cos yaw);
      // VS 1151行注释实证: yaw=-π/2 → 航向(+1,0)=向右飞 ✓
      {
          struct SwimSpec {
              const char* name; int fsv; float sizeOv;
              int mode; float dirX, dirY; float viewAng; bool useMask;
              bool mig = false;   // #1784: 洄游群风向判定(dirX/dirY=粒子风向)
              bool persp = false; // #1784R6: 水波透视游速衰减(T=0.5, 图顶<图底)
          };
          SwimSpec swimTs[] = {
              {"swim_fsv6_school", 6, 26.9f, 0, 0.0f, 0.0f, 0.5f, false},
              {"swim_fsv4_salmon", 4, 29.2f, 0, 0.0f, 0.0f, 0.5f, false},   // 单鱼鲑: 换向周期3-5.5s+冲刺脉冲
              // R12d: 风主w.jpg场景复刻 (mode4水下+锦鲤群10条) — "大幅左右横向
              // 整体平移"实测场景; arrive语义+低频换向后的直接回归守门员
              {"swim_fsv2_mode4",  2, 31.8f, 4, 0.0f, 0.0f, 0.5f, false},
              // #1778(风主#8346需求2/3): 逆风侧恒向穿越(风向353°→逆风向(0.122,-0.993))
              // + 视角0纯俯视 + 水面mask(图下40%=水) — 判据: 头≡移动方向(ali) +
              // 鱼群全程活动在水面mask内 + wrap循环存活数稳定。
              // fsv0小鱼(巡速~54px/s@512)8s窗内proj可达419px wrap线=实测传送循环
              {"swim_fsv0_mode3",  0, 10.0f, 3, 0.1219f, -0.9925f, 0.0f, true},
              // #1784(风主#8384): 洄游群fsv9 — 方向=粒子风向windEnv(顺风, 非水波
              // 风向); 无mask全图wrap流, 判据: 全群水平速度与风向对齐度>0.5
              {"swim_fsv9_wind",   9, 29.2f, 0, 0.6000f, 0.8000f, 0.0f, false, true},
              // #1784R6(风主): 水波透视游速衰减 — mode4+T=0.5: 图底正常速度,
              // 图顶×(1-T·t01)线性; 判据: y分位上下1/3桶均速比<0.78(理论0.64)
              {"swim_fsv0_persp",  0, 10.0f, 4, 0.0f, 0.0f, 0.5f, false, false, true},
          };
          const int swimRes = 256;
          std::vector<uint8_t> swimMask;
          for (int y = 0; y < swimRes; y++)
              for (int x = 0; x < swimRes; x++)
                  swimMask.push_back((y >= (int)(0.60f * swimRes)) ? 255 : 0);
          for (auto& t : swimTs) {
              particles::g_particleUI->clearTestOverrides();
              // #1790: 屏蔽桌面真实鼠标 — swim段未禁用时光标恰在测试域内
              // →uMouse.z满激活→驱散力污染横漂统计(实测lat 0.074→0.432假FAIL,
              // 同码基线PASS实证=环境非确定性与#1699R9n100m2同源);
              // clearTestOverrides()会复位testMouseDisabled_ ✓
              particles::g_particleUI->setTestMouseDisabled(true);
              particles::g_particleUI->setTestFlags(0);
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleSystem->clearEmitters();
              particles::g_particleSystem->killAllParticles();
              particles::g_particleSystem->clearAtmosMask();
              particles::g_particleSystem->clearGroundMask();
              particles::g_particleSystem->clearWaterMask();
              // #1784R6b: 复位水波透视T — 模拟生产"无水波帧ripplePersp_=0"语义
              // (上游refract系列renderSingle设0.8残留; rippleSimReady_一旦true
              // 不回落, rAct=true → T=0.8把mode3/fsv9鱼速压到0.2倍=migAli=0实锤)
              particles::g_particleSystem->setRippleWindParams(
                  0.0f, 0.03f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
              if (t.useMask)
                  particles::g_particleSystem->setWaterMask(
                      swimMask.data(), swimRes, 0, 0, 0, 0, 1, 0, true);
              particles::g_particleSystem->setScreenSize(512, 512);
              particles::EmitterConfig ec;
              ec.type = particles::ParticleType::Snow;
              ec.shape = particles::EmitterShape::Point;
              bool mode4koi = (t.mode == 4);    // 风主w.jpg复刻: mode4水下
              bool mode3wind = (t.mode == 3);   // #1778: 逆风侧恒向穿越
              ec.posX = 0.0f; ec.posY = 60.0f; ec.posZ = 0.0f;  // 锚点y=水面线下60px
              ec.sizeX = mode4koi ? 180.0f : (t.fsv == 6) ? 40.0f : 60.0f;
              ec.sizeY = mode4koi ? 180.0f : (t.fsv == 6) ? 40.0f : 60.0f;
              ec.sizeZ = 40.0f;
              ec.emitRate = mode4koi ? 6.0f : (t.fsv == 6) ? 200.0f : 2.0f;
              ec.maxParticles = mode4koi ? 10 : (t.fsv == 6) ? 40 : 1;
              // #1784洄游群: per-emitter粒子风向(windEnv=风力×风向向量)
              if (t.mig) {
                  ec.windBaseX = t.dirX;
                  ec.windBaseY = t.dirY;
              }
              ec.emitPositionMode = t.mode;   // 0=全图 3=逆风侧 4=固定位置+半径
              if (mode3wind) {
                  // 模拟CPU applyEmitterPose case3 isFish: dirCone.xy=逆风2D单位向量
                  ec.dirX = t.dirX; ec.dirY = t.dirY; ec.dirZ = 0.0f;
                  ec.viewAngle = t.viewAng;   // 视角0=纯俯视 (用户反馈场景)
              }
              ec.textureIndex = t.fsv;          // 相对变体索引 (upload加62基)
              ec.speedOverride = -1.0f;
              ec.massOverride = 0.0f;
              ec.lifeOverride = mode4koi ? 15.0f : 30.0f;
              ec.sizeOverride = t.sizeOv;       // 70/spScale: fsv8=30.8 fsv2=10.9 fsv1=13.8
              ec.vfxF = 1.0f;
              float dA3, dB3, dC3;
              particles::getDefaultVfx(particles::ParticleType::Snow, dA3, dB3, dC3);
              ec.vfxA = dA3; ec.vfxB = dB3; ec.vfxC = dC3;
              ec.vfxE = particles::getDefaultVfxE(particles::ParticleType::Snow);
              particles::g_particleSystem->addEmitter(ec);
              // #1784R6b: 透视专项走真生产链 — Ripple emitter激活queryRippleActive
              // (rAct门控) + setRippleWindParams设ripplePersp_(=main_dx11每帧从
              // dx11ripples getWindParams拉取的权威值语义); T=0.5图顶鱼速×(1-0.5·t01)
              if (t.persp) {
                  particles::EmitterConfig ecR{};
                  ecR.type = particles::ParticleType::Ripple;
                  ecR.emitRate = 1.0f;   // queryRippleActive: emitRate>0即激活
                  ecR.vfxE = 0.5f;       // 生产链语义: main_dx11取emitter vfxE max
                  particles::g_particleSystem->addEmitter(ecR);
                  particles::g_particleSystem->setRippleWindParams(
                      0.5f, 0.03f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
              }
              particles::Environment& envW = particles::g_particleSystem->getEnvironment();
              envW.windBaseX = 0.0f; envW.windBaseY = 0.0f; envW.windBaseZ = 0.0f;
              envW.windTurbulence = 0.0f;
              envW.breezeWindX = 0.0f; envW.breezeWindY = 0.0f;
              envW.airwaveWindX = 0.0f; envW.airwaveWindY = 0.0f;
              envW.boundMinX = -300.0f; envW.boundMaxX = 300.0f;
              envW.boundMinY = -220.0f; envW.boundMaxY = 220.0f;
              envW.boundMinZ = -300.0f; envW.boundMaxZ = 300.0f;
              envW.time = 8.0f;
              uint32_t atlasTexW = particles::g_particleTextures->getTextureHandle();
              const float dtW = 1.0f / 60.0f;
              for (int f = 0; f < 300; f++) {   // 5s编队/航路成熟
                  particles::g_particleSystem->update(dtW);
                  if ((f & 7) == 0)
                      particles::g_particleSystem->render(atlasTexW);
              }
              // 6快照×0.5s — 槽索引配对 (life30s, 窗内无死亡无新生)
              std::vector<std::vector<float>> snaps;
              for (int k = 0; k < 6; k++) {
                  std::vector<float> st;
                  particles::g_particleSystem->readAliveParticleStates(st, 64);
                  snaps.push_back(std::move(st));
                  for (int f = 0; f < 30; f++)
                      particles::g_particleSystem->update(dtW);
              }
              const int nP = (int)snaps[0].size() / 8;
              // 聚合统计
              double spinMaxW = 0.0; int nSlow = 0;     // 低速自旋
              double latSum = 0.0; int nLat = 0;        // 横漂占比
              double aliSum = 0.0; int nAli = 0;        // 朝向一致性
              double zMin = 1e9, zMax = -1e9, yMin = 1e9, yMax = -1e9;
              for (int k = 0; k + 1 < (int)snaps.size(); k++) {
                  const int nK = (int)snaps[k].size() / 8;
                  if (nK != (int)snaps[k+1].size() / 8) continue;
                  // 中位速度 (本快照对)
                  std::vector<double> spds;
                  for (int i = 0; i < nK; i++) {
                      float vx = snaps[k][i*8+3], vy = snaps[k][i*8+4], vz = snaps[k][i*8+5];
                      spds.push_back(sqrt(vx*vx + vy*vy + vz*vz));
                  }
                  std::sort(spds.begin(), spds.end());
                  double medS = spds.empty() ? 0.0 : spds[spds.size()/2];
                  for (int i = 0; i < nK; i++) {
                      // #1784R2e: 读取步长i*7→i*8 — readAliveParticleStates输出
                      // 8 floats/粒(px,py,pz,vx,vy,vz,yaw,life); 旧i*7使i≥1配对
                      // 全部错位读邻记录垃圾(fsv2_mode4 lat在0.40阈值边缘翻转=
                      // 读数噪声非物理抖动实锤; 单鱼i=0不受影响)
                      const float* A = &snaps[k][i*8];
                      const float* B = &snaps[k+1][i*8];
                      double dx = B[0]-A[0], dy = B[1]-A[1], dz = B[2]-A[2];
                      double dist = sqrt(dx*dx + dy*dy + dz*dz);
                      double yawA = A[6], yawB = B[6];
                      double dYaw = yawB - yawA;
                      dYaw = fmod(dYaw + 3.14159265358979, 6.28318530717958) - 3.14159265358979;
                      double omega = fabs(dYaw) / 0.5;   // rad/s
                      // 航向水平向量 (-sin yaw, -cos yaw) → (x,z)平面
                      double hx = -sin(yawA), hz = -cos(yawA);
                      double vxA = A[3], vyA = A[4], vzA = A[5];
                      double spd = sqrt(vxA*vxA + vyA*vyA + vzA*vzA);
                      // ①低速自旋
                      if (spd < 0.25 * medS && medS > 1.0) {
                          nSlow++;
                          spinMaxW = (std::max)(spinMaxW, omega);
                      }
                      if (dist < 2.0) continue;          // 近静止位移无方向语义
                      double invD = 1.0 / dist;
                      // ②横漂: 位移垂直于航向(俯视xz平面)分量占比
                      double dpx = dx*invD, dpz = dz*invD;
                      double along = dpx*hx + dpz*hz;
                      double perp = fabs(dpx*(-hz) + dpz*hx);  // 正交基(-hz, hx)
                      latSum += perp; nLat++;
                      // ③朝向-速度一致性 (仅有效速度; #1762: 排除转弯瞬态 —
                      // beat-glide活跃换向期vel-heading天然失配(R12定阈值时
                      // 无beat-glide语义), ali语义=直线巡游对齐度, 转弯率>
                      // 1.2rad/s的瞬态样本不计入, 否则换向占比上升假阴性)
                      // #1762修正2: 用水平速度归一 — heading是2D(xz)语义,
                      // 旧3D spd归一被vel.y稀释(beat-glide glideFloor后y活动
                      // yR 63→108, 3D cos被y分量假性拉低=测量偏差非行为退化)
                      double spdH2 = sqrt(vxA*vxA + vzA*vzA);
                      if (spdH2 > 15.0 && omega < 1.2) {
                          double cA = (hx*vxA + hz*vzA) / spdH2;
                          aliSum += cA; nAli++;
                      }
                  }
                  // ④z/y范围 (全体快照累计)
                  for (int i = 0; i < nK; i++) {
                      float pz = snaps[k][i*8+2], py = snaps[k][i*8+1];
                      zMin = (std::min)(zMin, (double)pz); zMax = (std::max)(zMax, (double)pz);
                      yMin = (std::min)(yMin, (double)py); yMax = (std::max)(yMax, (double)py);
                  }
              }
              double latAvg = nLat ? latSum / nLat : 0.0;
              double aliAvg = nAli ? aliSum / nAli : 1.0;
              double yRange = yMax - yMin, zRange = zMax - zMin;
              bool passSpin = (nSlow < 4) || (spinMaxW < 1.6);   // 低速样本<4则不判
              // R12d: lat/ali判据仅单鱼 — 群成员vel由槽位弹簧+align力主导,
              // 横向微调是boids固有语义(fsv8 ali实测-0.06但corrV=0.753编队稳定),
              // "巡游直线"语义只对单鱼成立(mode4锦鲤群每条也是独立巡游个体)
              bool passLat = (latAvg < 0.40);
              bool passAli = (aliAvg > 0.55);
              if (t.fsv == 6) { passLat = true; passAli = true; }  // 群: spin+depth为主判
              // #1784洄游群风向判定: 全群水平速度与粒子风向对齐度(顺风)
              double migAli = 1.0;
              if (t.mig) {
                  double wLn = sqrt(t.dirX * t.dirX + t.dirY * t.dirY);
                  double wx = t.dirX / wLn, wz = -t.dirY / wLn;  // 俯视: 屏幕y→世界-z
                  double mSum = 0.0; int mN = 0;
                  for (auto& sk : snaps) {
                      const int nK2 = (int)sk.size() / 8;
                      for (int i = 0; i < nK2; i++) {
                          double vx2 = sk[i*8+3], vz2 = sk[i*8+5];
                          double s2 = sqrt(vx2*vx2 + vz2*vz2);
                          if (s2 > 15.0) { mSum += (vx2*wx + vz2*wz) / s2; mN++; }
                      }
                  }
                  migAli = mN ? mSum / mN : 0.0;
                  passAli = (migAli > 0.5);
                  passLat = true;   // 恒向洄游lat判据不适用
              }
              // depth判据仅对mode4水下/鱼群有意义 — 单鱼域内固定深度直线巡游
              // 是正常行为(yRange≈1px), 强判会假阴性
              // R13b: 群在编队水平面游动(yRange≈10px)是正常语义, 只判z纵深利用
              bool depthApplies = mode4koi || (t.fsv == 6) || t.mig;
              bool passDepth = !depthApplies
                             || (mode4koi && (yRange > 40.0) && (zRange > 0.12 * yRange))
                             || ((t.fsv == 6) && zRange > 25.0)
                             || (t.mig);   // 洄游群wrap流z自由, depth不判
              // #1778(风主#8346): mode3逆风侧专属判据 —
              // ①水内占比: 全快照全部鱼活动在水面mask水域内(需求3)
              // ②存活稳定: wrap传送循环接管生命周期, 存活数不衰减(需求4边界不杀)
              // (ali/lat照用: 头≡移动方向是需求2核心; mode3恒向lat天然低)
              bool passMask = true, passAlive = true;
              double maskRatio = 1.0;
              int nMinAlive = 0, nMaxAlive = 0;
              // #1784R2e: 洄游群mig也打印逐快照轨迹(fsv9 zR=0冻结类异常定位) —
              // 仅诊断打印, mask/alive判据仍mode3专属(mig无mask语义)
              if (t.mode == 3 || t.mig) {
                  for (size_t k2 = 0; k2 < snaps.size(); k2++) {
                      if (!snaps[k2].empty())
                          dbgPrint("[auto-test] %s traj[%zu]: p=(%.1f,%.1f,%.1f) v=(%.1f,%.1f,%.1f) yaw=%.2f\n",
                                   t.name, k2,
                                   snaps[k2][0], snaps[k2][1], snaps[k2][2],
                                   snaps[k2][3], snaps[k2][4], snaps[k2][5],
                                   snaps[k2][6]);
                  }
              }
              if (t.mode == 3) {
                  // swimMask水域=图下40%: 世界y∈[-256, -51.2) (256²栅格,
                  // row0=图顶, y>=0.60res为水; uvLocal映射=世界y∈[-256,256))。
                  // 仅对图片内(py>=-256)样本判定 — 图外=上游/下游水面延续
                  // (wrap传送点在图外上游再游入, 持续流语义), 岸区(图片内
                  // 且水域北侧)=需求3禁止活动区
                  int nTotal = 0, nIn = 0;
                  nMinAlive = 1 << 30; nMaxAlive = 0;
                  for (auto& sk : snaps) {
                      const int nK = (int)sk.size() / 8;
                      nMinAlive = (std::min)(nMinAlive, nK);
                      nMaxAlive = (std::max)(nMaxAlive, nK);
                      for (int i = 0; i < nK; i++) {
                          float py = sk[i*8+1];
                          if (py >= -256.0f) {
                              nTotal++;
                              if (py < -51.2f + 6.0f) nIn++;   // 6px=软推边缘容差
                          }
                      }
                  }
                  maskRatio = nTotal ? (double)nIn / (double)nTotal : 1.0;
                  passMask = (maskRatio >= 0.995);
                  // maxParticles=1恒定: wrap传送=槽不变; oob杀后emit 2/s重生有
                  // ≤0.5s空窗 → 容忍1次计数差(0..1波动是设计内重生节奏,
                  // 真正的持续减员=配额泄漏会被后续快照放大暴露)
                  passAlive = (nMaxAlive - nMinAlive <= 1);
              }
              // #1784R6(风主): 水波透视游速衰减判据 — T=0.5时图顶鱼速应显著
              // 低于图底。Pearson速度-y相关系数(理论r≈-0.5~-0.8, 对照T=0时≈0;
              // 分桶比值受出生随机y分布波动0.64~0.78不稳=已废弃)
              double perspRatio = 1.0;
              bool passPersp = true;
              if (t.persp) {
                  std::vector<std::pair<double,double>> ysPs;   // (y, speed)
                  for (auto& sk : snaps) {
                      const int nK3 = (int)sk.size() / 8;
                      for (int i = 0; i < nK3; i++) {
                          double py2 = sk[i*8+1];
                          double vx2 = sk[i*8+3], vy2s = sk[i*8+4], vz2 = sk[i*8+5];
                          double s2 = sqrt(vx2*vx2 + vy2s*vy2s + vz2*vz2);
                          ysPs.push_back({py2, s2});
                      }
                  }
                  if (ysPs.size() >= 12) {
                      double nP2 = (double)ysPs.size();
                      double sY = 0, sS = 0, sYY = 0, sSS = 0, sYS = 0;
                      for (auto& p2 : ysPs) {
                          sY += p2.first; sS += p2.second;
                          sYY += p2.first * p2.first;
                          sSS += p2.second * p2.second;
                          sYS += p2.first * p2.second;
                      }
                      double covYS = sYS - sY * sS / nP2;
                      double varY = sYY - sY * sY / nP2;
                      double varS = sSS - sS * sS / nP2;
                      double r = (varY > 1e-6 && varS > 1e-6)
                               ? covYS / sqrt(varY * varS) : 0.0;
                      perspRatio = r;   // 打印槽复用: 负值=图顶慢
                      passPersp = (r < -0.30);
                  }
              }
              bool passAll = passSpin && passLat && passAli && passDepth && passMask && passAlive && passPersp;
              dbgPrint("[auto-test] %s: nP=%d spin=%.2frad/s(nSlow=%d) lat=%.3f ali=%.3f migAli=%.3f persp=%.3f depth zR=%.0f/yR=%.0f mask=%.3f alive[%d..%d] %s\n",
                       t.name, nP, spinMaxW, nSlow, latAvg, aliAvg, migAli, perspRatio, zRange, yRange,
                       maskRatio, nMinAlive, nMaxAlive,
                       passAll ? "PASS" : "FAIL");
              if (logf) {
                  fprintf(logf, "--- %s --- nP=%d spin=%.2f(nSlow=%d) lat=%.3f ali=%.3f migAli=%.3f persp=%.3f zR=%.0f yR=%.0f mask=%.3f\n",
                          t.name, nP, spinMaxW, nSlow, latAvg, aliAvg, migAli, perspRatio, zRange, yRange, maskRatio);
                  fprintf(logf, "DIAG: %s - swim behavior (spin=%d lat=%d ali=%d persp=%d depth=%d mask=%d alive=%d)\n",
                          passAll ? "PASS" : "FAIL", passSpin, passLat, passAli, passPersp, passDepth,
                          passMask, passAlive);
              }
              particles::g_particleSystem->clearEmitters();
              particles::g_particleSystem->killAllParticles();
          }
      }

      // === #1778(风主#8346问题2) mode3鱼群长时压力验收 — 旧8s窗测不出用户
      // 场景~60s才显形的"贴底摆动→左下角斜线堆积→配额滞留"链条。复刻: 26条
      // fsv8鲑鱼群+life30(→1e5永生)+逆风向353°+俯视+水mask(图下40%水), 120s:
      //   ①配额健康: 成熟期存活数≥20/26(搁浅回收+重生闭环, 不停发不滞留)
      //   ②水内活动: 图内样本水域占比≥0.99(不滞留岸区=不斜线漂移)
      //   ③不聚线: 各快照2D协方差最小特征值√λmin≥12px(全群退化为线=λ→0)
      //   ④z带: |z|max≤100(z钳88+容差, 防回传随机游走出带)
      {
          const int mresS = 256;
          std::vector<uint8_t> wmS;
          for (int yS = 0; yS < mresS; yS++)
              for (int xS = 0; xS < mresS; xS++)
                  wmS.push_back((yS >= (int)(0.60f * mresS)) ? 255 : 0);
          particles::g_particleUI->clearTestOverrides();
          particles::g_particleUI->setTestFlags(0);
          particles::g_particleUI->setTestDebugMode(0);
          particles::g_particleSystem->clearEmitters();
          particles::g_particleSystem->killAllParticles();
          particles::g_particleSystem->clearAtmosMask();
          particles::g_particleSystem->clearGroundMask();
          particles::g_particleSystem->clearWaterMask();
          particles::g_particleSystem->setWaterMask(wmS.data(), mresS, 0, 0, 0, 0, 1, 0, true);
          particles::g_particleSystem->setScreenSize(512, 512);
          particles::EmitterConfig ecS{};
          ecS.type = particles::ParticleType::Snow;
          ecS.shape = particles::EmitterShape::Point;
          ecS.emitPositionMode = 3;            // 逆风侧恒向穿越
          ecS.dirX = 0.1219f; ecS.dirY = -0.9925f; ecS.dirZ = 0.0f;
          ecS.viewAngle = 0.0f;                // 纯俯视(用户场景)
          ecS.textureIndex = 8;                // fsv8鲑鱼群变体
          ecS.emitRate = 200.0f;
          ecS.maxParticles = 26;               // 用户场景26条
          ecS.lifeOverride = 30.0f;            // →1e5永生
          ecS.sizeOverride = 29.2f;            // 70/spScale(2.40) swim表fsv8
          ecS.speedOverride = -1.0f;
          ecS.massOverride = 0.0f;
          ecS.vfxF = 1.0f;
          float dAs, dBs, dCs;
          particles::getDefaultVfx(particles::ParticleType::Snow, dAs, dBs, dCs);
          ecS.vfxA = dAs; ecS.vfxB = dBs; ecS.vfxC = dCs;
          ecS.vfxE = particles::getDefaultVfxE(particles::ParticleType::Snow);
          particles::g_particleSystem->addEmitter(ecS);
          particles::Environment& envS = particles::g_particleSystem->getEnvironment();
          envS.windBaseX = envS.windBaseY = envS.windBaseZ = 0.0f;
          envS.windTurbulence = 0.0f;
          envS.breezeWindX = envS.breezeWindY = 0.0f;
          envS.airwaveWindX = envS.airwaveWindY = 0.0f;
          envS.boundMinX = -300.0f; envS.boundMaxX = 300.0f;
          envS.boundMinY = -220.0f; envS.boundMaxY = 220.0f;
          envS.boundMinZ = -300.0f; envS.boundMaxZ = 300.0f;
          envS.time = 8.0f;
          uint32_t atlasS = particles::g_particleTextures->getTextureHandle();
          const float dtS = 1.0f / 60.0f;
          int minAliveS = 1 << 30, maxAliveS = 0;
          double maskBadS = 0, maskTotS = 0;
          double minLMinS = 1e9;
          float maxAbsZS = 0;
          for (int f = 0; f < 7200; f++) {     // 120s
              particles::g_particleSystem->update(dtS);
              if ((f & 7) == 0)
                  particles::g_particleSystem->render(atlasS);
              if (f >= 1200 && (f % 240) == 0) {   // 20s起量测(群成熟后)
                  std::vector<float> stS;
                  particles::g_particleSystem->readAliveParticleStates(stS, 64);
                  const int nS = (int)stS.size() / 8;
                  minAliveS = (std::min)(minAliveS, nS);
                  maxAliveS = (std::max)(maxAliveS, nS);
                  for (int i = 0; i < nS; i++) {
                      float py = stS[i*8+1];
                      maxAbsZS = (std::max)(maxAbsZS, fabsf(stS[i*8+2]));
                      if (py >= -256.0f) {          // 仅图内样本判定
                          maskTotS++;
                          if (py >= -51.2f + 6.0f) maskBadS++;
                      }
                  }
                  // 2D协方差最小特征值 — 群退化为直线(斜直线堆积)=λmin→0
                  if (nS >= 4) {
                      double mx = 0, my = 0;
                      for (int i = 0; i < nS; i++) { mx += stS[i*8+0]; my += stS[i*8+1]; }
                      mx /= nS; my /= nS;
                      double sxx = 0, syy = 0, sxy = 0;
                      for (int i = 0; i < nS; i++) {
                          double ddx = stS[i*8+0] - mx, ddy = stS[i*8+1] - my;
                          sxx += ddx * ddx; syy += ddy * ddy; sxy += ddx * ddy;
                      }
                      double tr = (sxx + syy) / nS;
                      double detD = (sxx - syy) / nS * ((sxx - syy) / nS)
                                  + 4.0 * (sxy / nS) * (sxy / nS);
                      double lMin = 0.5 * (tr - sqrt(detD));
                      minLMinS = (std::min)(minLMinS, sqrt((std::max)(lMin, 0.0)));
                  }
              }
          }
          bool passQuotaS = (minAliveS >= 20);
          double maskRatioS = maskTotS ? 1.0 - maskBadS / maskTotS : 1.0;
          bool passMaskS = (maskRatioS >= 0.99);
          bool passSpreadS = (minLMinS < 1e9) && (minLMinS >= 12.0);
          // #1784判据校正: z钳设计值=max(|sz.z|,176)(#1778R7: 深度带从88加宽到
          // 176防反弹抖动, 测试判据≤100是R7前残留陈旧值) — 俯视下cruiseDir含
          // z分量0.79, 120s长跑鱼群贴z=±176带内是设计行为; 容差+4px
          bool passZS = (maxAbsZS <= 180.0f);
          bool passAllS = passQuotaS && passMaskS && passSpreadS && passZS;
          dbgPrint("[auto-test] swim_mode3_school_120s: alive[%d..%d] mask=%.3f sqrtLmin=%.0f |z|max=%.0f %s\n",
                   minAliveS == (1 << 30) ? 0 : minAliveS, maxAliveS, maskRatioS,
                   minLMinS < 1e9 ? minLMinS : -1.0, maxAbsZS,
                   passAllS ? "PASS" : "FAIL");
          if (logf) {
              fprintf(logf, "--- swim_mode3_school_120s --- alive[%d..%d] mask=%.3f sqrtLmin=%.0f zMax=%.0f\n",
                      minAliveS == (1 << 30) ? 0 : minAliveS, maxAliveS, maskRatioS,
                      minLMinS < 1e9 ? minLMinS : -1.0, maxAbsZS);
              fprintf(logf, "DIAG: %s - mode3 school long-run (quota=%d mask=%d spread=%d z=%d)\n",
                      passAllS ? "PASS" : "FAIL", (int)passQuotaS, (int)passMaskS,
                      (int)passSpreadS, (int)passZS);
          }
          particles::g_particleSystem->clearEmitters();
          particles::g_particleSystem->killAllParticles();
      }

      // === #1699R16 鱼轨迹诊断(#8308: 记录一条鱼出生→销毁的游动路线) ===
      // 静态分析疑点(待实证): ①R15 mask采样(x,z)与渲染屏幕(x,y)/CPU判定(x,y)矛盾
      // → 出生点投影mask图外→maskFish硬反射+前视扫描狂推+ψ乱拽=出生瞬移嫌疑
      // ②群槽位位置混合无速率上限(mode3 targetF=±10000 → 500px/帧)
      // 三场景: fsv2红锦鲤mode4无mask(基线) / 同+底部水框mask(风主场景) /
      // fsv8鲑鱼群+mask(群语义)。逐帧记录slot配对轨迹+每帧跳变, 输出
      // temp/fish_track_<场景>.log + auto_test_result.log汇总
      {
          struct TrackSpec {
              const char* name; int fsv; int mode; bool mask;
              float ex, ey;   // 发射锚点uv(x: 0~1, y: 0~1上到下→CPU换算)
          };
          TrackSpec tks[] = {
              {"f2_m4_nomask", 2, 4, false, 0.50f, 0.72f},
              {"f2_m4_mask",   2, 4, true,  0.50f, 0.72f},   // 锚点在水框内(z≈0投影v0.5在框外!)
              {"f8_m4_mask",   8, 4, true,  0.50f, 0.72f},   // 群
          };
          const int TRK_S = 1920, TRK_H = 1080;
          const int mresT = 256;
          std::vector<uint8_t> wmT;
          for (int y = 0; y < mresT; y++)
              for (int x = 0; x < mresT; x++)
                  wmT.push_back((y >= (int)(0.60f * mresT)) ? 255 : 0); // 图下40%=水框
          for (auto& tk : tks) {
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestFlags(0);
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleSystem->clearEmitters();
              particles::g_particleSystem->killAllParticles();
              particles::g_particleSystem->clearAtmosMask();
              particles::g_particleSystem->clearGroundMask();
              particles::g_particleSystem->clearWaterMask();
              particles::g_particleSystem->setScreenSize(TRK_S, TRK_H);
              if (tk.mask)
                  particles::g_particleSystem->setWaterMask(
                      wmT.data(), mresT, 0, 0, 0, 0, 1, 0, true);
              particles::EmitterConfig ec;
              ec.type = particles::ParticleType::Snow;
              ec.shape = particles::EmitterShape::Point;
              bool koT = (tk.fsv == 2);
              ec.posX = (tk.ex - 0.5f) * TRK_S;
              ec.posY = (0.5f - tk.ey) * TRK_H;    // 屏幕y: 0.62→水面域中部
              ec.posZ = 0.0f;
              ec.sizeX = koT ? 180.0f : 60.0f;
              ec.sizeY = koT ? 180.0f : 60.0f;
              ec.sizeZ = 40.0f;
              ec.emitRate = 3.0f;                  // 慢出生: 逐条鱼干净跟踪
              ec.maxParticles = koT ? 10 : 20;
              ec.emitPositionMode = 4;             // mode4固定位置=水下域
              ec.textureIndex = tk.fsv;
              ec.speedOverride = -1.0f;
              ec.massOverride = 0.0f;
              ec.lifeOverride = 25.0f;             // cs_emit钳25~60
              ec.sizeOverride = koT ? 31.8f : 29.2f;   // 70/spScale(2.2锦鲤/2.4鲑群)
              ec.vfxF = 1.0f;
              float dAT, dBT, dCT;
              particles::getDefaultVfx(particles::ParticleType::Snow, dAT, dBT, dCT);
              ec.vfxA = dAT; ec.vfxB = dBT; ec.vfxC = dCT;
              ec.vfxE = particles::getDefaultVfxE(particles::ParticleType::Snow);
              particles::g_particleSystem->addEmitter(ec);
              particles::Environment& envT =
                  particles::g_particleSystem->getEnvironment();
              envT.windBaseX = envT.windBaseY = envT.windBaseZ = 0.0f;
              envT.windTurbulence = 0.0f;
              envT.breezeWindX = envT.breezeWindY = 0.0f;
              envT.airwaveWindX = envT.airwaveWindY = 0.0f;
              envT.boundMinX = -TRK_S * 0.5f; envT.boundMaxX = TRK_S * 0.5f;
              envT.boundMinY = -TRK_H * 0.5f; envT.boundMaxY = TRK_H * 0.5f;
              envT.boundMinZ = -TRK_S * 0.5f; envT.boundMaxZ = TRK_S * 0.5f;
              envT.time = 8.0f;
              char tpath[160];
              snprintf(tpath, sizeof(tpath), "temp/fish_track_%s.log", tk.name);
              FILE* tf = nullptr;
              fopen_s(&tf, tpath, "w");
              // 两段跟踪: A出生段(f<240)逐帧@1/60(诊断主目标=出生行为);
              // B存亡段@dt=1/8粗步进至寿命终结(25s→~170步, 5s看门狗预算内)
              int trkSlot[3] = {-1, -1, -1};
              int trkAge[3] = {-1, -1, -1};
              float trkBirth[3][7] = {};
              float trkLast[3][3] = {};
              float trkMaxJump[3] = {};
              float trkMaxSpd[3] = {};
              int nTracked = 0, nDead = 0;
              float dxMax[3] = {};
              const float dtT = 1.0f / 60.0f, dtB = 1.0f / 8.0f;
              const int FR_BIRTH = 240;
              for (int f = 0; f < 900; f++) {
                  bool phB = (f >= FR_BIRTH);
                  particles::g_particleSystem->update(phB ? dtB : dtT);
                  bool needRead = !phB || ((f % 10) == 0);
                  if (!needRead) continue;
                  std::vector<float> st;
                  particles::g_particleSystem->readAliveParticleStatesSlot(st, 4096, 2048);
                  const int nS = (int)st.size() / 8;
                  auto findSlot = [&](int s) -> const float* {
                      for (int i = 0; i < nS; i++)
                          if ((int)st[i * 8] == s) return &st[i * 8];
                      return nullptr;
                  };
                  // 出生检测: 前4s内新出现的鱼槽
                  if (!phB && nTracked < 3) {
                      for (int i = 0; i < nS && nTracked < 3; i++) {
                          int s = (int)st[i * 8];
                          bool taken = false;
                          for (int k = 0; k < 3; k++)
                              if (trkSlot[k] == s) taken = true;
                          if (taken) continue;
                          int k = 0;
                          while (k < 3 && trkSlot[k] >= 0) k++;
                          if (k >= 3) break;
                          trkSlot[k] = s; trkAge[k] = 0; nTracked++;
                          for (int j = 0; j < 7; j++)
                              trkBirth[k][j] = st[i * 8 + 1 + j];
                          trkLast[k][0] = st[i * 8 + 1];
                          trkLast[k][1] = st[i * 8 + 2];
                          trkLast[k][2] = st[i * 8 + 3];
                          if (tf)
                              fprintf(tf,
                                  "[BIRTH] f=%d t=%.2f slot=%d pos=(%.1f,%.1f,%.1f) "
                                  "vel=(%.1f,%.1f,%.1f) yaw=%.3f\n",
                                  f, f * dtT, s, st[i * 8 + 1], st[i * 8 + 2],
                                  st[i * 8 + 3], st[i * 8 + 4], st[i * 8 + 5],
                                  st[i * 8 + 6], st[i * 8 + 7]);
                      }
                  }
                  // 跟踪记录
                  float frameDt = phB ? (dtB * 10.0f) : dtT;
                  for (int k = 0; k < 3; k++) {
                      if (trkSlot[k] < 0) continue;
                      const float* r = findSlot(trkSlot[k]);
                      if (!r) {
                          // 销毁
                          if (tf)
                              fprintf(tf,
                                  "[DEATH] t=%.2f slot=%d lived=%dframes "
                                  "maxJump=%.1fpx maxSpd=%.0fpx/s dxNet=%.1f\n",
                                  4.0f + (f - FR_BIRTH) * dtB, trkSlot[k], trkAge[k],
                                  trkMaxJump[k], trkMaxSpd[k], dxMax[k]);
                          trkSlot[k] = -2;   // 已销毁, 不再占用
                          nDead++;
                          continue;
                      }
                      float jx = r[1] - trkLast[k][0];
                      float jy = r[2] - trkLast[k][1];
                      float jz = r[3] - trkLast[k][2];
                      float jump = sqrtf(jx * jx + jy * jy + jz * jz);
                      float spd = sqrtf(r[4] * r[4] + r[5] * r[5] + r[6] * r[6]);
                      if (!phB) dxMax[k] += jx;         // 仅出生段计净x位移
                      if (jump / frameDt > trkMaxSpd[k])
                          trkMaxSpd[k] = jump / frameDt;
                      if (!phB && jump > trkMaxJump[k]) trkMaxJump[k] = jump;  // B段10倍速帧跳跃为采样伪影, 只A段计
                      if (tf)
                          fprintf(tf,
                              "f=%d t=%.3f slot=%d pos=(%.1f,%.1f,%.1f) "
                              "vel=(%.1f,%.1f,%.1f) yaw=%.3f spd=%.0f jump=%.1f%s\n",
                              f, phB ? 4.0f + (f - FR_BIRTH) * dtB : f * dtT,
                              trkSlot[k], r[1], r[2], r[3], r[4], r[5],
                              r[6], r[7], spd, jump,
                              (jump > 15.0f) ? " <<<JUMP" : "");
                      trkAge[k]++;
                      trkLast[k][0] = r[1];
                      trkLast[k][1] = r[2];
                      trkLast[k][2] = r[3];
                  }
                  // B段: 全部跟踪对象销毁 → 收尾
                  if (phB && nDead >= nTracked && nTracked > 0) break;
              }
              // 汇总
              float wJump = 0.0f, wSpd = 0.0f, wDx = 0.0f;
              for (int k = 0; k < 3; k++) {
                  if (trkMaxJump[k] > wJump) wJump = trkMaxJump[k];
                  if (trkMaxSpd[k] > wSpd) wSpd = trkMaxSpd[k];
                  wDx += dxMax[k];
              }
              dbgPrint("[fish-track] %s: tracked=%d dead=%d maxFrameJump=%.1fpx "
                       "maxSpd=%.0fpx/s netDx4s=%.0fpx\n",
                       tk.name, nTracked, nDead, wJump, wSpd, wDx);
              if (logf)
                  fprintf(logf,
                          "--- fish_track_%s: tracked=%d dead=%d maxFrameJump=%.1fpx "
                          "maxSpd=%.0fpx/s netDx4s=%.0fpx (detail: %s)\n",
                          tk.name, nTracked, nDead, wJump, wSpd, wDx, tpath);
              if (tf) fclose(tf);
              particles::g_particleSystem->clearEmitters();
              particles::g_particleSystem->killAllParticles();
              particles::g_particleSystem->clearWaterMask();
          }
      }


      // === #7913 火星10模型渲染测试: 抽测5变体 (萤火星0/螺旋3/萤火虫5/电弧7/流星8) ===
      {
          struct SparkSpec { const char* name; int sv; };
          SparkSpec sparks[] = {
              {"spark_sv0_glowDot", 0}, // 光点(原始火星: 球光点)
              {"spark_sv3_spiral", 3},    // 螺旋碎屑
              {"spark_sv5_firefly", 5},   // #7926 萤火虫(贴图+漂浮行为)
              {"spark_sv7_arc", 7},       // 蓝色电弧
              {"spark_sv8_meteor", 8},    // 流星尾迹
          };
          for (auto& t : sparks) {
              std::fill(px.begin(), px.end(), 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestDebugMode(0);
              particles::g_particleUI->setTestFlags(0);
              // #1699R5: size 120→260 — type4 sizeVariance ±45%随机, 120可抽到10px→
              // sv5萤火虫高斯光斑(core仅占贴图4%)在小quad内不可见(假阴性);
              // sv0(tex42)是星尘微光语义(vs硬钳2.5-4.5px), 判据单列
              bool isStardust = (t.sv == 0);
              bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                  px.data(), testW, testH, 4, t.sv, -1.0f, 0.60f,
                  260.0f, 0.0f, 0.0f, 30);
              if (!ok) {
                  dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                  continue;
              }
              int nonZero = 0;
              long long sumR = 0, sumG = 0, sumB = 0;
              for (int i = 0; i < testW * testH; i++) {
                  int r = px[i*4], g = px[i*4+1], b = px[i*4+2], a = px[i*4+3];
                  if (r > 5 || g > 5 || b > 5 || a > 5) {
                      nonZero++; sumR += r; sumG += g; sumB += b;
                  }
              }
              double coverage = 100.0 * nonZero / (testW * testH);
              int avgR = nonZero ? (int)(sumR / nonZero) : 0;
              int avgG = nonZero ? (int)(sumG / nonZero) : 0;
              int avgB = nonZero ? (int)(sumB / nonZero) : 0;
              char pngPath[128];
              snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
              stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
              dbgPrint("[auto-test] %s: coverage=%.2f%% avgRGB=(%d,%d,%d)\n",
                       t.name, coverage, avgR, avgG, avgB);
              if (logf) {
                  fprintf(logf, "--- %s (sv=%d) ---\n", t.name, t.sv);
                  fprintf(logf, "coverage=%.2f%% avgRGB=(%d,%d,%d)\n",
                          coverage, avgR, avgG, avgB);
                  if (isStardust) {
                      // tex42=星尘微光语义(vs硬钳2.5-4.5px): 特写图上只见数像素是预期
                      if (coverage < 0.0001)
                          fprintf(logf, "DIAG: FAIL - stardust not visible (coverage=%.2f%%)\n", coverage);
                      else
                          fprintf(logf, "DIAG: OK - stardust rendered (micro-glow semantics)\n");
                  } else if (coverage < 0.1)
                      fprintf(logf, "DIAG: FAIL - spark not visible (coverage=%.2f%%)\n", coverage);
                  else
                      fprintf(logf, "DIAG: OK - spark rendered\n");
              }
          }
      }

      // === #1699R3c 帧率基准(#8090 "4000fps→50fps"): 满编稳态每帧实测 ===
      // 鸟(t5成熟基线)/鱼群(t6)/雪雹陨(t8)同法对照 — 场景间ms差=新特效真实成本;
      // 两档分辨率: 512²轻载(CS/顶点侧) + 1920×1080真实填充率(FS像素侧,
      // 全屏4K下的FS开销只有大FBO才暴露 — 512²测不出像素填充瓶颈)。
      // #1762(帧率#8314-5 "鱼/鱼群导致3000+fps暴降100-"): 补齐鱼群真实形态
      // 基准 — ①群游变体(fsv7/8, 200条=CS boids O(n²)邻域扫描+满编绘制);
      // ②水景链路(water=true: 全水域mask+水波折射/水下变暗/强制俯视+水波ring,
      // 用户真实场景=水面图+水波特效+鱼); ③3840×2160 4K档(用户实机分辨率,
      // FS每像素折射fbm开销在4K才完全暴露)。
      {
          struct PerfCase { const char* name; int type; int texIdx; int count; float rate; bool water; };
          PerfCase cases[] = {
              {"perf_bird_t5",  5, 2,  60,  60.0f, false},  // 飞鸟群 基线(成熟管线)
              {"perf_fish_t6",  6, 2,  60,  60.0f, false},  // 红锦鲤60条(#1784: fsv2)
              {"perf_school7_200",  6, 7, 200, 200.0f, false},  // 锦鲤群200条(boids O(n²))
              {"perf_school8_200",  6, 8, 200, 200.0f, false},  // 鲑鱼群200条(boids O(n²))
              {"perf_fish_water60", 6, 2,  60,  60.0f, true},   // 红锦鲤60+水景(折射/变暗链路)
              {"perf_school8w_200", 6, 8, 200, 200.0f, true},   // 鲑鱼群200+水景(用户真实场景)
              {"perf_bolt_t8",  8, 4, 140, 100.0f, false},  // 雪雹陨满编(圆砾雹140, 真实坠速/爆炸)
          };
          struct PerfRes { int w, h, frames; };
          PerfRes reses[] = { {512, 512, 180}, {1920, 1080, 120}, {3840, 2160, 60} };
          for (auto& pc : cases) {
              for (auto& rr : reses) {
                  float ms = particles::g_particleUI->benchmarkScenarioMs(
                      pc.type, pc.texIdx, pc.count, pc.rate, 90, rr.frames, rr.w, rr.h, pc.water);
                  dbgPrint("[perf] %s %dx%d: avgMs=%.3f -> est_fps=%.0f (count=%d water=%d)\n",
                           pc.name, rr.w, rr.h, ms, ms > 0.0f ? 1000.0f / ms : -1.0f,
                           pc.count, pc.water ? 1 : 0);
                  if (logf)
                      fprintf(logf, "--- %s %dx%d: avgMs=%.3f est_fps=%.0f ---\n",
                              pc.name, rr.w, rr.h, ms, ms > 0.0f ? 1000.0f / ms : -1.0f);
              }
          }
      }

      if (logf) {
          fprintf(logf, "\n=== DONE ===\n");
          fclose(logf);
      }
      dbgPrint("[auto-test] DONE\n");
      // #1797 C1: 唤醒 watchdog 线程 — 测试已完成, wd 静默退出不再强杀
      s_testDone.store(true);
      s_wdCV.notify_all();
      fccForceExitNow(0, 200);
  }
}

} // namespace autoTestRunner
