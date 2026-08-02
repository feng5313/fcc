// ============================================================================
// test_runner.cpp — 棉花白云粒子质量分析 (--auto-test)
//
// 测试目标:
//   1. 通过 ParticleUI::renderSingleParticleToPixels 渲染棉花白云单粒子
//   2. 像素级分析: 形状(团块聚合/椭球/乱抹布), 阴影条纹, 上边界硬度
//   3. 参数敏感性: 密度(vfxA), 体积(vfxB), 变化速度(vfxC), 光照方向
//   4. 输出详细log到 temp/cotton_cloud_test_report.txt + 保存BMP
//
// 云雾(Steam) type=11, texIdx基址TEX_STEAM_BASE=112
// 棉花白云 = variant 5 → texIdx = 112+5 = 117
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "log.h"
#include "gl_helpers.h"
#include "platform_time.h"
#include "particle/particle_ui.h"
#include "particle/particle_system.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <algorithm>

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

static constexpr int CLOUD_TYPE = 11;       // ParticleType::Steam
static constexpr int CLOUD_TEXIDX = 117;    // TEX_STEAM_BASE(112) + 5 = 棉花白云
static constexpr int RENDER_W = 512;
static constexpr int RENDER_H = 512;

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

// ============================================================================
// BMP 读写
// ============================================================================
static void saveBMP(const char* path, const unsigned char* rgba, int w, int h) {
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

// ============================================================================
// Screenshot mode (保持原有接口兼容)
// ============================================================================
static int s_shotWaitFrames = 0;
bool runShotMode(const std::string& shotOut) {
    if (!g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ? testOutDir() + "\\fcc_shot.bmp" : shotOut;
    saveBMP(outFile.c_str(), g_pixelBuffer, w, h);
    dbgPrint("[shot] %dx%d -> %s\n",w,h,outFile.c_str());
    return true;
}

static constexpr double kHardTimeoutSec = 120.0;

// ============================================================================
// 渲染辅助: 通过 ParticleUI 渲染棉花白云粒子
// ============================================================================
static bool renderCloudParticle(std::vector<uint8_t>& pixels, int w, int h) {
    if (!particles::g_particleUI) return false;
    pixels.resize((size_t)w * h * 4);
    // hue=-1 → 随机模型哨兵=贴图经典色
    return particles::g_particleUI->renderSingleParticleToPixels(
        pixels.data(), w, h, CLOUD_TYPE, CLOUD_TEXIDX, -1.0f, 1.0f, 200.0f);
}

static bool renderCloudParticleWithParams(std::vector<uint8_t>& pixels, int w, int h,
                                           float vfxA, float vfxB, float vfxC,
                                           float lightRoll, float lightPitch, float lightStr,
                                           float envTime) {
    if (!particles::g_particleUI) return false;
    pixels.resize((size_t)w * h * 4);
    particles::g_particleUI->clearTestOverrides();
    particles::g_particleUI->setTestVfx(vfxA, vfxB, vfxC);
    particles::g_particleUI->setTestLight(lightRoll, lightPitch, lightStr);
    particles::g_particleUI->setTestTime(envTime);
    bool ok = particles::g_particleUI->renderSingleParticleToPixels(
        pixels.data(), w, h, CLOUD_TYPE, CLOUD_TEXIDX, -1.0f, 1.0f, 200.0f);
    particles::g_particleUI->clearTestOverrides();
    return ok;
}

// ============================================================================
// 像素分析工具
// ============================================================================
struct PixelStats {
    int totalPixels = 0;
    int nonZeroPixels = 0;        // alpha>10 的像素
    float boundingFillRatio = 0;   // 非零像素 / 包围盒面积
    float bboxMinX, bboxMaxX, bboxMinY, bboxMaxY; // alpha>10 的包围盒
    float centerX, centerY;       // 亮度质心
    float aspectRatio = 1.0f;     // bbox 宽/高
    // 径向密度峰值统计
    int radialPeakCount = 0;      // 径向亮度剖面的峰数
    // 填充率: 非零像素在最小外接圆内的占比
    float circleFillRatio = 0;
    // 离心率: 1=纯线, 0=圆
    float eccentricity = 0;
    // 灰度均值/方差
    float meanLum = 0;
    float varLum = 0;
};

// 从 RGBA 像素提取亮度
static inline float pixelLum(const uint8_t* px) {
    return (px[0]*0.299f + px[1]*0.587f + px[2]*0.114f) / 255.0f;
}

static PixelStats analyzePixels(const std::vector<uint8_t>& rgba, int w, int h) {
    PixelStats s;
    s.totalPixels = w * h;
    s.bboxMinX = w; s.bboxMaxX = 0; s.bboxMinY = h; s.bboxMaxY = 0;

    double sumLum = 0, sumX = 0, sumY = 0;
    int alphaThresh = 10;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const uint8_t* px = &rgba[(y*w+x)*4];
            if (px[3] < alphaThresh) continue;
            s.nonZeroPixels++;
            if (x < s.bboxMinX) s.bboxMinX = x;
            if (x > s.bboxMaxX) s.bboxMaxX = x;
            if (y < s.bboxMinY) s.bboxMinY = y;
            if (y > s.bboxMaxY) s.bboxMaxY = y;
            float lum = pixelLum(px);
            sumLum += lum;
            sumX += (double)x * lum;
            sumY += (double)y * lum;
        }
    }

    if (s.nonZeroPixels == 0) return s;

    float bw = s.bboxMaxX - s.bboxMinX + 1;
    float bh = s.bboxMaxY - s.bboxMinY + 1;
    s.aspectRatio = (bh > 0.1f) ? bw / bh : 1.0f;
    s.boundingFillRatio = (float)s.nonZeroPixels / (bw * bh + 1e-3f);

    // 质心
    s.centerX = (float)(sumX / sumLum);
    s.centerY = (float)(sumY / sumLum);

    // 最小外接圆半径
    float maxR = 0;
    for (int y = (int)s.bboxMinY; y <= (int)s.bboxMaxY; y += 2) {
        for (int x = (int)s.bboxMinX; x <= (int)s.bboxMaxX; x += 2) {
            const uint8_t* px = &rgba[(y*w+x)*4];
            if (px[3] < alphaThresh) continue;
            float dx = x - s.centerX, dy = y - s.centerY;
            float r = sqrtf(dx*dx + dy*dy);
            if (r > maxR) maxR = r;
        }
    }
    float circleArea = 3.14159265f * maxR * maxR;
    s.circleFillRatio = (float)s.nonZeroPixels / (circleArea + 1.0f);

    // 离心率 (基于主成分分析简化: 用包围盒对角线比)
    float diag = sqrtf(bw*bw + bh*bh);
    if (diag > 0.1f) {
        // ecc = sqrt(1 - (短轴/长轴)^2)
        float major = std::max(bw, bh);
        float minor = std::min(bw, bh);
        float ratio = minor / major;
        s.eccentricity = sqrtf(1.0f - ratio*ratio);
    }

    s.meanLum = (float)(sumLum / s.nonZeroPixels);

    // 方差
    double sumSq = 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const uint8_t* px = &rgba[(y*w+x)*4];
            if (px[3] < alphaThresh) continue;
            float d = pixelLum(px) - s.meanLum;
            sumSq += d*d;
        }
    }
    s.varLum = (float)(sumSq / s.nonZeroPixels);

    // 径向密度剖面峰数统计
    // 以质心为中心, 分 20 个等距环, 统计每个环内 alpha>10 的像素占比
    int nRings = 20;
    std::vector<float> ringFill(nRings, 0.0f);
    std::vector<int> ringCount(nRings, 0);
    for (int y = (int)s.bboxMinY; y <= (int)s.bboxMaxY; y++) {
        for (int x = (int)s.bboxMinX; x <= (int)s.bboxMaxX; x++) {
            const uint8_t* px = &rgba[(y*w+x)*4];
            if (px[3] < alphaThresh) continue;
            float dx = x - s.centerX, dy = y - s.centerY;
            float r = sqrtf(dx*dx + dy*dy);
            int ringIdx = (int)(r / maxR * nRings);
            if (ringIdx >= nRings) ringIdx = nRings-1;
            ringFill[ringIdx] += pixelLum(px);
            ringCount[ringIdx]++;
        }
    }
    // 归一化
    for (int i = 0; i < nRings; i++) {
        if (ringCount[i] > 0) ringFill[i] /= ringCount[i];
    }
    // 统计峰值数 (局部极大值)
    int peaks = 0;
    for (int i = 2; i < nRings-2; i++) {
        if (ringFill[i] > ringFill[i-1] && ringFill[i] > ringFill[i+1] &&
            ringFill[i] > 0.02f) {
            peaks++;
        }
    }
    s.radialPeakCount = peaks;

    return s;
}

// ============================================================================
// 阴影分析: 检测横条纹 + 上边界硬度
// ============================================================================
struct ShadowAnalysis {
    // 逐行平均亮度数组
    std::vector<float> rowAvgLum;
    // 上边界 (alpha 从0突变的) 硬度: alpha 梯度最大值
    float topEdgeGradient = 0;
    int topEdgeY = -1;
    // 横条纹: 亮度一阶差分的振荡频率
    float stripeOscillation = 0;
    int stripeBandCount = 0;
    // 亮度剖面最大值/最小值比
    float lumContrast = 0;
};

static ShadowAnalysis analyzeShadow(const std::vector<uint8_t>& rgba, int w, int h,
                                     const PixelStats& ps) {
    ShadowAnalysis sa;
    int alphaThresh = 10;

    // 逐行平均亮度 (仅统计 alpha>thresh 的像素)
    sa.rowAvgLum.resize(h, 0.0f);
    std::vector<float> rowAlpha(h, 0.0f); // 行平均 alpha
    for (int y = 0; y < h; y++) {
        double sum = 0; int cnt = 0; double sumA = 0;
        for (int x = 0; x < w; x++) {
            const uint8_t* px = &rgba[(y*w+x)*4];
            if (px[3] < alphaThresh) continue;
            sum += pixelLum(px);
            sumA += px[3] / 255.0f;
            cnt++;
        }
        if (cnt > 0) {
            sa.rowAvgLum[y] = (float)(sum / cnt);
            rowAlpha[y] = (float)(sumA / cnt);
        }
    }

    // 上边界: 找到 alpha 从 0→有值 的第一个 Y (在 bbox 上界附近)
    // 测量 alpha 在顶部 10 行内的平均梯度
    if (ps.bboxMaxY > ps.bboxMinY + 2) {
        int by = (int)ps.bboxMinY;
        float maxGrad = 0; int maxGradY = by;
        for (int y = by; y < std::min(by + 30, h - 1); y++) {
            float g = fabsf(rowAlpha[y+1] - rowAlpha[y]);
            if (g > maxGrad) { maxGrad = g; maxGradY = y; }
        }
        // 顶边硬度: 理想软边应该多行渐变; 硬边 = 单行最大梯度接近 1.0
        // 软边度量: alpha 从 10% 到 90% 跨越的行数
        float alphaRef = 0;
        // 找区域内最大 alpha 作为参考
        for (int y = by; y < std::min(by + 50, h); y++) {
            if (rowAlpha[y] > alphaRef) alphaRef = rowAlpha[y];
        }
        if (alphaRef > 0.01f) {
            float lo = alphaRef * 0.1f, hi = alphaRef * 0.9f;
            int yLo = -1, yHi = -1;
            for (int y = by; y < h; y++) {
                if (yLo < 0 && rowAlpha[y] >= lo) yLo = y;
                if (yHi < 0 && rowAlpha[y] >= hi) { yHi = y; break; }
            }
            if (yLo >= 0 && yHi >= 0) {
                int transition = yHi - yLo;
                // 0行=极硬, 10+行=软
                sa.topEdgeGradient = 1.0f / (transition + 1); // 0~1, 越大越硬
            } else {
                sa.topEdgeGradient = 1.0f; // 无渐变=硬
            }
        }
        sa.topEdgeY = maxGradY;
    }

    // 横条纹: 检测行亮度的一阶差分是否有周期性振荡
    // 在 bbox 内, 计算 rowAvgLum 的一阶差分
    int by0 = (int)ps.bboxMinY, by1 = (int)ps.bboxMaxY;
    if (by1 - by0 > 10) {
        std::vector<float> diff;
        for (int y = by0 + 1; y <= by1; y++) {
            diff.push_back(sa.rowAvgLum[y] - sa.rowAvgLum[y-1]);
        }
        // 统计符号变化次数 (振荡频率)
        int signChanges = 0;
        int zeroThresh = 0; // 差分绝对值阈值
        for (size_t i = 1; i < diff.size(); i++) {
            if (fabsf(diff[i]) > 0.005f && fabsf(diff[i-1]) > 0.005f) {
                if ((diff[i] > 0) != (diff[i-1] > 0)) signChanges++;
            }
        }
        sa.stripeBandCount = signChanges;
        // 振荡指标 = 符号变化次数 / 亮度跨度 (行数)
        sa.stripeOscillation = (float)signChanges / (by1 - by0);

        // 亮度对比度
        float mx = 0, mn = 1.0f;
        for (int y = by0; y <= by1; y++) {
            if (sa.rowAvgLum[y] > mx) mx = sa.rowAvgLum[y];
            if (sa.rowAvgLum[y] > 0 && sa.rowAvgLum[y] < mn) mn = sa.rowAvgLum[y];
        }
        sa.lumContrast = (mx > 0.001f) ? (mx - mn) / mx : 0;
    }

    return sa;
}

// ============================================================================
// 云形分类
// ============================================================================
enum CloudShape {
    CLOUD_NORMAL,     // 正常棉花白云: 大团聚合, 边缘不规则, 多峰
    CLOUD_ELLIPSOID,  // 椭球状云: 高离心率, 单峰, 填充率高
    CLOUD_RAGGED,     // 乱抹布状: 填充率极低, 形状破碎
    CLOUD_EMPTY       // 几乎没有粒子
};

static const char* shapeName(CloudShape s) {
    switch(s) {
        case CLOUD_NORMAL:    return "正常棉花白云(大团聚合)";
        case CLOUD_ELLIPSOID: return "椭球状云(不合格)";
        case CLOUD_RAGGED:    return "乱抹布状云(不合格)";
        case CLOUD_EMPTY:     return "空/几乎不可见";
        default: return "未知";
    }
}

static CloudShape classifyShape(const PixelStats& ps) {
    if (ps.nonZeroPixels < 100) return CLOUD_EMPTY;

    // 椭球: 高填充率 + 低径向峰数(≤1) + 高离心率
    // 棉花白云应该: 中等填充率(0.4~0.7) + 径向峰数≥2 + 中等离心率
    // 乱抹布: 填充率<0.3 或 填充率>0.8但峰数=0

    if (ps.radialPeakCount <= 1 && ps.boundingFillRatio > 0.55 && ps.eccentricity < 0.55) {
        // 太圆太满 = 椭球
        return CLOUD_ELLIPSOID;
    }
    if (ps.radialPeakCount <= 1 && ps.aspectRatio > 1.3f) {
        // 拉长单峰 = 椭球
        return CLOUD_ELLIPSOID;
    }
    if (ps.boundingFillRatio < 0.25f && ps.radialPeakCount < 2) {
        // 太稀疏太碎
        return CLOUD_RAGGED;
    }
    if (ps.boundingFillRatio > 0.82f && ps.radialPeakCount < 2) {
        // 太满太平整 (抹布状实心)
        return CLOUD_RAGGED;
    }
    return CLOUD_NORMAL;
}

// ============================================================================
// 像素差异计算 (用于参数敏感性)
// ============================================================================
static float pixelDifference(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int w, int h) {
    long long sum = 0; int cnt = 0;
    for (int i = 0; i < w*h*4; i += 4) {
        int da = abs((int)a[i+3] - (int)b[i+3]);
        int dr = abs((int)a[i] - (int)b[i]);
        int dg = abs((int)a[i+1] - (int)b[i+1]);
        int db = abs((int)a[i+2] - (int)b[i+2]);
        sum += (dr+dg+db)/3 + da;
        cnt++;
    }
    return cnt > 0 ? (float)sum / cnt / 255.0f : 0;
}

// ============================================================================
// Phase 1: 渲染默认棉花白云 + 保存BMP
// ============================================================================
static std::vector<uint8_t> s_defaultPixels;

static void testPhase1_Render() {
    logBoth("\n========== Phase 1: 渲染默认棉花白云 ==========\n");
    logBoth("[信息] type=%d, texIdx=%d (棉花白云), size=200px\n", CLOUD_TYPE, CLOUD_TEXIDX);

    bool ok = renderCloudParticle(s_defaultPixels, RENDER_W, RENDER_H);
    if (!ok) {
        logBoth("[FAIL] 无法渲染棉花白云粒子 (g_particleUI 未初始化?)\n");
        CHECK(false, "棉花白云粒子渲染成功");
        s_phase = 99;
        return;
    }

    // 保存BMP (不覆盖原始 cotton_cloud.bmp, 保存为新文件)
    std::string bmpPath = testOutDir() + "\\cotton_cloud_rendered.bmp";
    saveBMP(bmpPath.c_str(), s_defaultPixels.data(), RENDER_W, RENDER_H);
    logBoth("[信息] BMP已保存: %s\n", bmpPath.c_str());

    // 统计非零像素
    int nz = 0;
    for (int i = 0; i < RENDER_W * RENDER_H; i++) {
        if (s_defaultPixels[i*4+3] > 10) nz++;
    }
    logBoth("[信息] 非零像素: %d / %d (%.1f%%)\n", nz, RENDER_W*RENDER_H, 100.0f*nz/(RENDER_W*RENDER_H));

    CHECK(nz > 200, "棉花白云粒子有可见像素 (>200)");
    s_phase = 2;
}

// ============================================================================
// Phase 2: 形状分析
// ============================================================================
static void testPhase2_Shape() {
    logBoth("\n========== Phase 2: 形状分析 ==========\n");

    PixelStats ps = analyzePixels(s_defaultPixels, RENDER_W, RENDER_H);

    logBoth("[形状] 非零像素: %d\n", ps.nonZeroPixels);
    logBoth("[形状] 包围盒: (%.0f,%.0f)-(%.0f,%.0f)\n", ps.bboxMinX, ps.bboxMinY, ps.bboxMaxX, ps.bboxMaxY);
    logBoth("[形状] 宽高比(aspectRatio): %.3f\n", ps.aspectRatio);
    logBoth("[形状] 包围盒填充率: %.3f (理想0.4~0.7)\n", ps.boundingFillRatio);
    logBoth("[形状] 外接圆填充率: %.3f\n", ps.circleFillRatio);
    logBoth("[形状] 离心率: %.3f (椭球<0.4, 棉花>0.5)\n", ps.eccentricity);
    logBoth("[形状] 径向密度峰数: %d (理想≥2, 椭球≤1)\n", ps.radialPeakCount);
    logBoth("[形状] 亮度均值: %.3f, 方差: %.4f\n", ps.meanLum, ps.varLum);

    CloudShape shape = classifyShape(ps);
    logBoth("[形状] 分类结果: %s\n", shapeName(shape));

    // CHECK 条目
    CHECK(shape == CLOUD_NORMAL, "棉花白云形状=正常大团聚合");
    CHECK(ps.radialPeakCount >= 2, "径向密度多峰(≥2) — 非椭球");
    CHECK(ps.aspectRatio < 2.5f, "宽高比<2.5 (非拉长椭球)");
    CHECK(ps.boundingFillRatio > 0.25f && ps.boundingFillRatio < 0.82f, "包围盒填充率适中(0.25~0.82)");

    s_phase = 3;
}

// ============================================================================
// Phase 3: 阴影分析
// ============================================================================
static void testPhase3_Shadow() {
    logBoth("\n========== Phase 3: 阴影分析 ==========\n");

    PixelStats ps = analyzePixels(s_defaultPixels, RENDER_W, RENDER_H);
    ShadowAnalysis sa = analyzeShadow(s_defaultPixels, RENDER_W, RENDER_H, ps);

    logBoth("[阴影] 上边界Y: %d\n", sa.topEdgeY);
    logBoth("[阴影] 上边界硬度: %.3f (0=软边多行过渡, 1=硬边单行突变)\n", sa.topEdgeGradient);
    logBoth("[阴影] 横条纹振荡次数: %d\n", sa.stripeBandCount);
    logBoth("[阴影] 横条纹振荡频率: %.4f (越低越平滑)\n", sa.stripeOscillation);
    logBoth("[阴影] 亮度对比度: %.3f\n", sa.lumContrast);

    // 打印逐行亮度剖面 (精简: 每10行一条)
    logBoth("[阴影] 逐行亮度剖面(每10行采样):\n");
    int by0 = (int)ps.bboxMinY, by1 = (int)ps.bboxMaxY;
    for (int y = by0; y <= by1; y += 10) {
        float lum = sa.rowAvgLum[y];
        // 用ASCII条形图直观显示
        int barLen = (int)(lum * 50);
        char bar[60] = {};
        for (int i = 0; i < barLen && i < 50; i++) bar[i] = '#';
        bar[barLen] = 0;
        logBoth("  y=%3d lum=%.3f %s\n", y, lum, bar);
    }

    CHECK(sa.topEdgeGradient < 0.8f, "上边界软过渡 (硬度<0.8)");
    CHECK(sa.stripeOscillation < 0.5f, "无严重横条纹 (振荡频率<0.5)");
    CHECK(sa.stripeBandCount < 15, "横条纹振荡次数<15");

    s_phase = 4;
}

// ============================================================================
// Phase 4: 参数敏感性测试
// ============================================================================
static void testPhase4_Params() {
    logBoth("\n========== Phase 4: 参数敏感性测试 ==========\n");

    // 默认参数渲染 (作为基准)
    float defA = 0.80f, defB = 0.85f, defC = 0.40f; // getDefaultVfx(Steam)
    std::vector<uint8_t> basePx;
    bool ok = renderCloudParticleWithParams(basePx, RENDER_W, RENDER_H,
        defA, defB, defC, 0.0f, 0.0f, 1.0f, 0.0f);
    if (!ok) { logBoth("[FAIL] 基准渲染失败\n"); s_phase = 5; return; }
    PixelStats basePs = analyzePixels(basePx, RENDER_W, RENDER_H);
    logBoth("[基准] 非零像素=%d, 平均亮度=%.3f, 填充率=%.3f\n",
        basePs.nonZeroPixels, basePs.meanLum, basePs.boundingFillRatio);

    // ── 4a: 密度(vfxA) ──
    // 期望: vfxA 控制稀薄程度 → vfxA=0.05 几乎不可见, vfxA=1.5 浓密
    {
        logBoth("\n--- 4a: 云雾密度(vfxA) ---\n");
        std::vector<uint8_t> loPx, hiPx;
        renderCloudParticleWithParams(loPx, RENDER_W, RENDER_H,
            0.05f, defB, defC, 0,0, 0.0f, 0.0f); // lightStr=0=无光照
        renderCloudParticleWithParams(hiPx, RENDER_W, RENDER_H,
            1.5f, defB, defC, 0,0, 0.0f, 0.0f);
        PixelStats loPs = analyzePixels(loPx, RENDER_W, RENDER_H);
        PixelStats hiPs = analyzePixels(hiPx, RENDER_W, RENDER_H);
        float diffLo = pixelDifference(basePx, loPx, RENDER_W, RENDER_H);
        float diffHi = pixelDifference(basePx, hiPx, RENDER_W, RENDER_H);
        logBoth("[密度] vfxA=0.05: 非零像素=%d, 平均亮度=%.3f, 与基准差异=%.4f\n",
            loPs.nonZeroPixels, loPs.meanLum, diffLo);
        logBoth("[密度] vfxA=1.50: 非零像素=%d, 平均亮度=%.3f, 与基准差异=%.4f\n",
            hiPs.nonZeroPixels, hiPs.meanLum, diffHi);
        // 密度应该影响 alpha/可见度, 不应改变包围盒大小
        float bboxRatio = 1.0f;
        float baseW = basePs.bboxMaxX - basePs.bboxMinX;
        float loW = loPs.bboxMaxX - loPs.bboxMinX;
        if (baseW > 1 && loW > 1) bboxRatio = loW / baseW;
        logBoth("[密度] vfxA=0.05 vs 0.80 包围盒宽度比: %.3f (理想≈1.0, 不应改变大小)\n", bboxRatio);
        CHECK(diffLo > 0.01f, "密度vfxA=0.05 与默认有显著差异");
        CHECK(bboxRatio < 2.0f, "密度参数不改变粒子大小(宽度比<2.0)");
    }

    // ── 4b: 体积(vfxB) ──
    // 期望: vfxB 控制厚度/体积 → vfxB=0 薄/少云, vfxB=1.5 厚/大
    {
        logBoth("\n--- 4b: 体积(vfxB) ---\n");
        std::vector<uint8_t> loPx, hiPx;
        renderCloudParticleWithParams(loPx, RENDER_W, RENDER_H,
            defA, 0.0f, defC, 0,0, 0.0f, 0.0f);
        renderCloudParticleWithParams(hiPx, RENDER_W, RENDER_H,
            defA, 1.5f, defC, 0,0, 0.0f, 0.0f);
        PixelStats loPs = analyzePixels(loPx, RENDER_W, RENDER_H);
        PixelStats hiPs = analyzePixels(hiPx, RENDER_W, RENDER_H);
        float diffLo = pixelDifference(basePx, loPx, RENDER_W, RENDER_H);
        float diffHi = pixelDifference(basePx, hiPx, RENDER_W, RENDER_H);
        logBoth("[体积] vfxB=0.00: 非零像素=%d, 平均亮度=%.3f, 与基准差异=%.4f\n",
            loPs.nonZeroPixels, loPs.meanLum, diffLo);
        logBoth("[体积] vfxB=1.50: 非零像素=%d, 平均亮度=%.3f, 与基准差异=%.4f\n",
            hiPs.nonZeroPixels, hiPs.meanLum, diffHi);
        CHECK(diffLo > 0.01f, "体积vfxB=0.00 与默认有显著差异");
        // 体积=0 应该显著减少可见云量
        int loRatio = basePs.nonZeroPixels > 0 ? (loPs.nonZeroPixels * 100 / basePs.nonZeroPixels) : 100;
        logBoth("[体积] vfxB=0 时非零像素占基准的 %d%% (理想<60%%)\n", loRatio);
    }

    // ── 4c: 变化速度(vfxC) ──
    // 期望: vfxC=0 应冻结云内部噪声动画 → t=0 和 t=5 的渲染结果应几乎相同
    {
        logBoth("\n--- 4c: 变化速度(vfxC) ---\n");
        std::vector<uint8_t> t0Px, t5Px_frozen, t5Px_normal;
        // vfxC=0: 时间不同但应无变化
        renderCloudParticleWithParams(t0Px, RENDER_W, RENDER_H,
            defA, defB, 0.0f, 0,0, 0.0f, 0.0f);
        renderCloudParticleWithParams(t5Px_frozen, RENDER_W, RENDER_H,
            defA, defB, 0.0f, 0,0, 0.0f, 5.0f);
        // vfxC=1.5: 时间不同应有明显变化
        renderCloudParticleWithParams(t5Px_normal, RENDER_W, RENDER_H,
            defA, defB, 1.5f, 0,0, 0.0f, 5.0f);
        float frozenDiff = pixelDifference(t0Px, t5Px_frozen, RENDER_W, RENDER_H);
        float normalDiff_t0_vs_t5 = 0;
        {
            std::vector<uint8_t> t0normalPx;
            renderCloudParticleWithParams(t0normalPx, RENDER_W, RENDER_H,
                defA, defB, 1.5f, 0,0, 0.0f, 0.0f);
            normalDiff_t0_vs_t5 = pixelDifference(t0normalPx, t5Px_normal, RENDER_W, RENDER_H);
        }
        logBoth("[变化速度] vfxC=0 时 t=0 vs t=5 像素差异: %.6f (理想<0.01=冻结)\n", frozenDiff);
        logBoth("[变化速度] vfxC=1.5 时 t=0 vs t=5 像素差异: %.6f (应>0.01=有变化)\n", normalDiff_t0_vs_t5);
        CHECK(frozenDiff < 0.02f, "变化速度vfxC=0 时云内部冻结(差异<0.02)");
        CHECK(normalDiff_t0_vs_t5 > 0.01f, "变化速度vfxC=1.5 时云内部有变化(差异>0.01)");
    }

    // ── 4d: 光照方向 ──
    // 期望: roll=0 vs roll=180 应有不同的高光分布
    {
        logBoth("\n--- 4d: 光照方向 ---\n");
        std::vector<uint8_t> light0Px, light90Px, light180Px;
        renderCloudParticleWithParams(light0Px, RENDER_W, RENDER_H,
            defA, defB, defC, 0.0f, 0.0f, 1.0f, 0.0f);   // 正上方
        renderCloudParticleWithParams(light90Px, RENDER_W, RENDER_H,
            defA, defB, defC, 90.0f, 90.0f, 1.0f, 0.0f);  // 右侧
        renderCloudParticleWithParams(light180Px, RENDER_W, RENDER_H,
            defA, defB, defC, 180.0f, 0.0f, 1.0f, 0.0f);  // 后方
        float diff0_90 = pixelDifference(light0Px, light90Px, RENDER_W, RENDER_H);
        float diff0_180 = pixelDifference(light0Px, light180Px, RENDER_W, RENDER_H);
        logBoth("[光照] roll=0 vs roll=90 像素差异: %.6f\n", diff0_90);
        logBoth("[光照] roll=0 vs roll=180 像素差异: %.6f\n", diff0_180);

        // 分析: 光照应使左右两侧亮度分布不同
        PixelStats ps0 = analyzePixels(light0Px, RENDER_W, RENDER_H);
        // 左右半区亮度对比
        float leftLum0 = 0, rightLum0 = 0; int leftCnt0=0, rightCnt0=0;
        for (int y = 0; y < RENDER_H; y++) {
            for (int x = 0; x < RENDER_W; x++) {
                const uint8_t* px = &light0Px[(y*RENDER_W+x)*4];
                if (px[3] < 10) continue;
                float lum = pixelLum(px);
                if (x < ps0.centerX) { leftLum0 += lum; leftCnt0++; }
                else { rightLum0 += lum; rightCnt0++; }
            }
        }
        if (leftCnt0 > 0) leftLum0 /= leftCnt0;
        if (rightCnt0 > 0) rightLum0 /= rightCnt0;
        logBoth("[光照] roll=0: 左半区亮度=%.3f, 右半区亮度=%.3f, 差=%.3f\n",
            leftLum0, rightLum0, fabsf(leftLum0 - rightLum0));

        CHECK(diff0_180 > 0.005f, "光照方向 roll=0 vs 180 有可辨识差异");
    }

    s_phase = 5;
}

// ============================================================================
// Phase 5: 汇总
// ============================================================================
static void testPhase5_Summary() {
    logBoth("\n========== Phase 5: 汇总 ==========\n");

    // 形状分类最终判定
    PixelStats ps = analyzePixels(s_defaultPixels, RENDER_W, RENDER_H);
    CloudShape shape = classifyShape(ps);

    logBoth("\n--- 最终分类 ---\n");
    logBoth("[判定] 棉花白云形状: %s\n", shapeName(shape));
    logBoth("  径向峰数=%d, 离心率=%.3f, 填充率=%.3f, 宽高比=%.3f\n",
        ps.radialPeakCount, ps.eccentricity, ps.boundingFillRatio, ps.aspectRatio);

    ShadowAnalysis sa = analyzeShadow(s_defaultPixels, RENDER_W, RENDER_H, ps);
    logBoth("[判定] 上边界硬度=%.3f, 横条纹振荡频率=%.4f\n",
        sa.topEdgeGradient, sa.stripeOscillation);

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
        std::string logPath = testOutDir() + "\\cotton_cloud_test_report.txt";
        s_logf = fopen(logPath.c_str(), "w");
        logBoth("\n========== 棉花白云粒子质量分析 (硬超时 %.0fs) ==========\n", kHardTimeoutSec);
        logBoth("[信息] 渲染尺寸: %dx%d\n", RENDER_W, RENDER_H);
        logBoth("[信息] 报告文件: %s\n", logPath.c_str());
    }
}

void runAutoTest(double curTime) {
    if (!s_autoTest) return;

    if (curTime - s_programStartTime > kHardTimeoutSec) {
        logBoth("\n[TIMEOUT] 超过 %.0f 秒! PASS=%d FAIL=%d\n",
                kHardTimeoutSec, s_pass, s_fail);
        forceExitWrapper(s_fail == 0 && s_pass > 0 ? 0 : 2);
    }

    // Phase 0: 等待粒子系统初始化
    if (s_phase == 0) {
        if (!particles::g_particleUI || !particles::g_particleUI->isActive()) {
            // 尝试触发初始化 — 粒子系统在主循环中自动初始化
            if (curTime - s_programStartTime > 10.0) {
                logBoth("[FAIL] 粒子系统初始化超时\n");
                CHECK(false, "粒子系统初始化");
                forceExitWrapper(1);
            }
            return;
        }
        // 还需要确保粒子系统 ready
        if (particles::g_particleSystem && particles::g_particleSystem->isReady()) {
            logBoth("[信息] 粒子系统已就绪\n");
            s_phase = 1;
        } else {
            if (curTime - s_programStartTime > 10.0) {
                logBoth("[FAIL] g_particleSystem 未就绪\n");
                CHECK(false, "g_particleSystem isReady");
                forceExitWrapper(1);
            }
        }
        return;
    }

    if (s_phase == 1) { testPhase1_Render(); return; }
    if (s_phase == 2) { testPhase2_Shape(); return; }
    if (s_phase == 3) { testPhase3_Shadow(); return; }
    if (s_phase == 4) { testPhase4_Params(); return; }
    if (s_phase == 5) {
        static int summaryWait = 0;
        summaryWait++;
        if (summaryWait >= 3) {
            testPhase5_Summary();
            s_phase = 10;
        }
        return;
    }
    if (s_phase == 99) {
        logBoth("\n========== 早期终止 (渲染失败) ==========\n");
        logBoth("[汇总] CHECK PASS=%d FAIL=%d\n", s_pass, s_fail);
        forceExitWrapper(s_fail == 0 ? 0 : 1);
    }
}

void runAutoTestPostRender(double curTime) {
    (void)curTime;
    // 不需要 post-render (所有测试都在主线程帧开头同步执行)
}
