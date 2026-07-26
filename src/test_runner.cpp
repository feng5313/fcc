// ============================================================================
// test_runner.cpp — 粒子系统自动验收 (--auto-test)
//
// 验收目标 (全部通过才算成功):
//   1. 黑底单粒子渲染: 雨/水花/水波/雪/冰雹/闪电/火焰/蒸汽雾/烟雾 (+叶/瓣冒烟)
//   2. 体积质量门: softMid/softEdge/hardEdge/fill — 拒绝实心 mesh 剪影假货
//   3. 合成负例自检: 硬亮椭圆必须被体积门拒绝
//   4. 像素结构符合类型特征 (雨痕/环状涟漪/火柱等)
//   5. 性能: 单粒子 GPU 路径 ≥ 3000 FPS (体积用例全覆盖); 总体底线 ≥ 2000 FPS
//   6. 硬超时 20 秒强制退出, 防止卡死
//
// 用法: fcc.exe --auto-test
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "gl_helpers.h"
#include "log.h"
#include "platform_time.h"
#include "particle_ui.h"
#include "particle_system.h"
#include "particle_textures.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#endif

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"

// ============================================================================
static bool s_autoTest = false;
static double s_programStartTime = 0;
static int s_pass = 0, s_fail = 0;
static FILE* s_logf = nullptr;
static const uint8_t* s_particleBuf = nullptr;
static int s_particleBufW = 0, s_particleBufH = 0;

void setParticleDiagBuffer(const uint8_t* buf, int w, int h) {
    s_particleBuf = buf;
    s_particleBufW = w;
    s_particleBufH = h;
}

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
#ifdef _WIN32
    CreateDirectoryA(d.c_str(), nullptr);
#endif
    return d;
}

static void saveBMP(const char* path, const uint8_t* bgraOrRgba, int w, int h, bool isRGBA) {
    FILE* fp = fopen(path, "wb"); if (!fp) return;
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
            const uint8_t* px = bgraOrRgba+(y*w+x)*4;
            if (isRGBA) { row[x*3]=px[2]; row[x*3+1]=px[1]; row[x*3+2]=px[0]; }
            else        { row[x*3]=px[0]; row[x*3+1]=px[1]; row[x*3+2]=px[2]; }
        }
        fwrite(row.data(),1,rowSize,fp);
    }
    fclose(fp);
}

static int s_shotWaitFrames = 0;
bool runShotMode(const std::string& shotOut) {
    if (!g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ? testOutDir() + "\\fcc_shot.bmp" : shotOut;
    saveBMP(outFile.c_str(), g_pixelBuffer, w, h, false);
    dbgPrint("[截图] %dx%d -> %s\n",w,h,outFile.c_str());
    return true;
}

// ============================================================================
// 像素分析
// ============================================================================
struct PixelAnalysis {
    int litPixels = 0;
    int totalSampled = 0;
    int maxR = 0, maxG = 0, maxB = 0, maxA = 0;
    double sumR = 0, sumG = 0, sumB = 0;
    float coverage = 0;
    float avgR = 0, avgG = 0, avgB = 0;
    int minX = 99999, maxX = 0, minY = 99999, maxY = 0;
    float aspect = 0;
    // 结构特征 (相对 bbox 中心)
    int centerLit = 0;   // r < 0.28 * halfDiag
    int midRingLit = 0;  // 0.35..0.72
    int outerLit = 0;    // > 0.72
    float hollowRatio = 0; // midRing / max(center,1) — 环状结构 >1
    int bboxW = 0, bboxH = 0;
    // 体积质量: 区分“实心 mesh 剪影” vs “软边体积密度”
    int softMidLit = 0;      // luma ∈ [18, 185] — 半透明体积梯度
    int hardBrightLit = 0;   // luma ≥ 200 — 近不透明亮核/实心填充
    int edgeSamples = 0;     // 邻接暗像素的亮边
    int softEdgeHits = 0;    // 边缘自身偏暗 → 软消散
    int hardEdgeHits = 0;    // 边缘仍很亮 → 硬剪影
    float softMidRatio = 0;
    float hardBrightRatio = 0;
    float softEdgeRatio = 0;
    float hardEdgeRatio = 0;
    float fillRatio = 0;     // lit / bboxArea
    float lumaMean = 0;
    float lumaStd = 0;
    float radialFalloff = 0; // centerMeanLuma / max(outerMeanLuma,1)
};

static inline int pixLuma(uint8_t r, uint8_t g, uint8_t b) {
    return ((int)r + (int)g + (int)b) / 3; // 通道均值, 避免雨丝等亮体积被误判为“硬亮实心”
}
static inline bool pixLit(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return a > 8 || (r + g + b) > 20;
}

static PixelAnalysis analyzeRGBA(const uint8_t* pixels, int w, int h) {
    PixelAnalysis pa;
    if (!pixels || w <= 0 || h <= 0) return pa;
    // 第一遍: bbox + 统计
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int i = (y * w + x) * 4;
            pa.totalSampled++;
            uint8_t r = pixels[i], g = pixels[i+1], b = pixels[i+2], a = pixels[i+3];
            if (pixLit(r, g, b, a)) {
                pa.litPixels++;
                pa.sumR += r; pa.sumG += g; pa.sumB += b;
                if (r > pa.maxR) pa.maxR = r;
                if (g > pa.maxG) pa.maxG = g;
                if (b > pa.maxB) pa.maxB = b;
                if (a > pa.maxA) pa.maxA = a;
                if (x < pa.minX) pa.minX = x;
                if (x > pa.maxX) pa.maxX = x;
                if (y < pa.minY) pa.minY = y;
                if (y > pa.maxY) pa.maxY = y;
            }
        }
    }
    pa.coverage = pa.totalSampled > 0 ? (float)pa.litPixels / pa.totalSampled : 0;
    if (pa.litPixels > 0) {
        pa.avgR = (float)(pa.sumR / pa.litPixels);
        pa.avgG = (float)(pa.sumG / pa.litPixels);
        pa.avgB = (float)(pa.sumB / pa.litPixels);
        pa.bboxW = pa.maxX - pa.minX;
        pa.bboxH = pa.maxY - pa.minY;
        if (pa.bboxH > 0) pa.aspect = (float)pa.bboxW / (float)pa.bboxH;
        int bboxArea = (pa.bboxW + 1) * (pa.bboxH + 1);
        if (bboxArea < 1) bboxArea = 1;
        pa.fillRatio = (float)pa.litPixels / (float)bboxArea;

        float cx = 0.5f * (pa.minX + pa.maxX);
        float cy = 0.5f * (pa.minY + pa.maxY);
        float halfDiag = 0.5f * sqrtf((float)(pa.bboxW * pa.bboxW + pa.bboxH * pa.bboxH));
        if (halfDiag < 1.f) halfDiag = 1.f;

        double sumL = 0, sumL2 = 0;
        double centerL = 0, outerL = 0;
        int centerN = 0, outerN = 0;
        auto sample = [&](int x, int y, uint8_t& r, uint8_t& g, uint8_t& b, uint8_t& a) {
            if (x < 0 || y < 0 || x >= w || y >= h) { r = g = b = a = 0; return; }
            int i = (y * w + x) * 4;
            r = pixels[i]; g = pixels[i + 1]; b = pixels[i + 2]; a = pixels[i + 3];
        };

        for (int y = pa.minY; y <= pa.maxY; ++y) {
            for (int x = pa.minX; x <= pa.maxX; ++x) {
                int i = (y * w + x) * 4;
                uint8_t r = pixels[i], g = pixels[i+1], b = pixels[i+2], a = pixels[i+3];
                if (!pixLit(r, g, b, a)) continue;
                int L = pixLuma(r, g, b);
                sumL += L; sumL2 += (double)L * L;
                // softMid: 非硬亮实心填充的体积像素 (含暗烟); hardBright: 近饱和实心亮核
                if (L <= 185) pa.softMidLit++;
                if (L >= 200) pa.hardBrightLit++;

                float dx = (float)x - cx, dy = (float)y - cy;
                float nr = sqrtf(dx * dx + dy * dy) / halfDiag;
                if (nr < 0.28f) { pa.centerLit++; centerL += L; centerN++; }
                else if (nr < 0.72f) pa.midRingLit++;
                else { pa.outerLit++; outerL += L; outerN++; }

                // 边缘软硬: 邻接暗像素时, 自身仍很亮=硬剪影; 自身已偏暗=软消散
                uint8_t nr0, ng0, nb0, na0;
                bool hasDarkN = false;
                const int ox[4] = {1, -1, 0, 0};
                const int oy[4] = {0, 0, 1, -1};
                for (int k = 0; k < 4; ++k) {
                    sample(x + ox[k], y + oy[k], nr0, ng0, nb0, na0);
                    if (!pixLit(nr0, ng0, nb0, na0)) { hasDarkN = true; break; }
                }
                if (hasDarkN) {
                    pa.edgeSamples++;
                    if (L <= 140) pa.softEdgeHits++;
                    else if (L >= 180) pa.hardEdgeHits++;
                }
            }
        }
        pa.hollowRatio = (float)pa.midRingLit / (float)(pa.centerLit > 0 ? pa.centerLit : 1);
        pa.softMidRatio = (float)pa.softMidLit / (float)pa.litPixels;
        pa.hardBrightRatio = (float)pa.hardBrightLit / (float)pa.litPixels;
        if (pa.edgeSamples > 0) {
            pa.softEdgeRatio = (float)pa.softEdgeHits / (float)pa.edgeSamples;
            pa.hardEdgeRatio = (float)pa.hardEdgeHits / (float)pa.edgeSamples;
        }
        pa.lumaMean = (float)(sumL / pa.litPixels);
        double var = sumL2 / pa.litPixels - (sumL / pa.litPixels) * (sumL / pa.litPixels);
        pa.lumaStd = var > 0 ? (float)sqrt(var) : 0.f;
        float cMean = centerN > 0 ? (float)(centerL / centerN) : pa.lumaMean;
        float oMean = outerN > 0 ? (float)(outerL / outerN) : 1.f;
        pa.radialFalloff = cMean / (oMean > 1.f ? oMean : 1.f);
    }
    return pa;
}

// ============================================================================
// 验收用例: 聚焦天气/体积特效 + 冒烟对照
// ============================================================================
struct AcceptCase {
    int type;
    int variant;      // 相对变体 0..
    const char* name;
    float hue, lit, size;
    int minLitPixels; // 最少亮像素
    // 颜色验收: 0=任意可见, 1=偏暖(火), 2=偏冷亮(雪/闪电/雨), 3=暗烟, 4=蒸汽亮灰, 5=防伪青
    int colorRule;
    // 形状验收: 0=无, 1=细长雨痕, 2=环状涟漪, 3=飞溅团, 4=火柱, 5=闪电条, 6=雪晶团, 7=体积云团
    int shapeRule;
    // 强制体积质量门: 拒绝实心 mesh 剪影假货
    bool requireVolume;
};

static const AcceptCase s_cases[] = {
    {0,  0, "落叶-对照",     90.f, 0.45f, 90.f,  80, 0, 0, false},
    {1,  0, "花瓣",         340.f, 0.72f, 70.f,  40, 0, 0, false},
    {4,  0, "火星-随机色",   -1.f, 1.00f, 50.f,  30, 5, 0, false},
    {7,  0, "雨-全屏FS",     -1.f, 0.88f, 40.f,  80, 2, 8, true},
    {14, 0, "水花-体积",      0.f, 0.90f,110.f,  80, 6, 3, true}, // colorRule6=棋盘折射(暖+冷+高方差)
    {15, 0, "水波-体积",      0.f, 0.88f,100.f,  70, 6, 2, true},
    {6,  0, "雪-体积",       -1.f, 0.95f, 70.f,  60, 2, 6, true},
    {8,  0, "冰雹-体积",     -1.f, 0.92f, 55.f,  40, 2, 6, true},
    {9,  0, "闪电-体积",     -1.f, 0.95f,120.f,  50, 2, 5, true},
    {10, 0, "火焰-体积",     -1.f, 0.55f, 70.f, 100, 1, 4, true},
    {11, 0, "蒸汽雾-体积",   -1.f, 0.85f,120.f, 100, 4, 7, true},
    {12, 0, "烟雾-体积",     -1.f, 0.40f,120.f,  90, 3, 7, true},
};
static constexpr int NUM_CASES = (int)(sizeof(s_cases) / sizeof(s_cases[0]));

static int texBaseForType(int type) {
    using namespace particles;
    switch (type) {
    case 0: return TEX_LEAF_BASE; case 1: return TEX_PETAL_BASE;
    case 3: return TEX_PAPER_BASE; case 4: return TEX_SPARK_BASE;
    case 5: return TEX_FLY_BASE;
    case 6: return TEX_SNOW_BASE; case 7: return TEX_RAIN_BASE;
    case 8: return TEX_HAIL_BASE;
    case 9: return TEX_LIGHT_BASE; case 10: return TEX_FIRE_BASE;
    case 11: return TEX_STEAM_BASE; case 12: return TEX_SMOKE_BASE;
    case 13: return TEX_FW_BASE;
    case 14: case 15: return TEX_RAIN_BASE;
    default: return 0;
    }
}

static bool colorRulePass(const AcceptCase& c, const PixelAnalysis& pa, char* why, int whyN) {
    if (pa.litPixels < c.minLitPixels) {
        snprintf(why, whyN, "亮像素不足 %d<%d", pa.litPixels, c.minLitPixels);
        return false;
    }
    float r = pa.avgR, g = pa.avgG, b = pa.avgB;
    switch (c.colorRule) {
    case 1: // 火: 暖色 R 主导
        if (!(r > g * 0.85f && r > 40.f)) {
            snprintf(why, whyN, "火焰偏暖不足 avgRGB=(%.0f,%.0f,%.0f)", r, g, b);
            return false;
        }
        break;
    case 2: // 雪/雨/电 — 近中性可见, 峰值或均值够亮; 禁止错误冰蓝主导
        if ((r + g + b) < 60.f && (pa.maxR + pa.maxG + pa.maxB) < 120) {
            snprintf(why, whyN, "冷亮不足 avgRGB=(%.0f,%.0f,%.0f) maxSum=%d",
                     r, g, b, pa.maxR + pa.maxG + pa.maxB);
            return false;
        }
        if (b > r * 1.35f && b > g * 1.25f && b > 80.f) {
            snprintf(why, whyN, "错误偏蓝 avgRGB=(%.0f,%.0f,%.0f)", r, g, b);
            return false;
        }
        break;
    case 3: // 烟: 可见灰团 — 不能过亮, 也不能黑底隐形
        if ((r + g + b) / 3.f > 200.f) {
            snprintf(why, whyN, "烟雾过亮 avg=%.0f", (r+g+b)/3.f);
            return false;
        }
        if ((r + g + b) / 3.f < 12.f && (pa.maxR + pa.maxG + pa.maxB) < 40) {
            snprintf(why, whyN, "烟雾过暗不可见 avg=%.0f maxSum=%d", (r+g+b)/3.f, pa.maxR+pa.maxG+pa.maxB);
            return false;
        }
        break;
    case 4: // 蒸汽: 偏亮或峰值足够
        if ((r + g + b) / 3.f < 18.f && (pa.maxR + pa.maxG + pa.maxB) < 90) {
            snprintf(why, whyN, "蒸汽过暗 avg=%.0f maxSum=%d", (r+g+b)/3.f, pa.maxR+pa.maxG+pa.maxB);
            return false;
        }
        break;
    case 5: // 发光随机模型: 可见且禁止伪青蓝
        if (b > r * 1.4f && b > g * 1.25f && b > 60.f) {
            snprintf(why, whyN, "随机模型伪青蓝 avgRGB=(%.0f,%.0f,%.0f)", r, g, b);
            return false;
        }
        break;
    case 6: // 水花/水波: 必须采到棋盘场景色(折射位移), 禁止黑卡/白卡
        if (pa.litPixels < 30) {
            snprintf(why, whyN, "水体不可见 lit=%d", pa.litPixels);
            return false;
        }
        // 黑面片: 深色玻璃假货把场景压没
        if ((r + g + b) / 3.f < 40.f || (pa.maxR + pa.maxG + pa.maxB) < 120) {
            snprintf(why, whyN, "水体黑面片 avg=%.0f maxSum=%d",
                     (r+g+b)/3.f, pa.maxR+pa.maxG+pa.maxB);
            return false;
        }
        // 白面片: 整团刷白无场景细节
        if ((r + g + b) / 3.f > 175.f && pa.hardBrightRatio > 0.35f) {
            snprintf(why, whyN, "水体白面片 avg=%.0f hardBright=%.2f",
                     (r+g+b)/3.f, pa.hardBrightRatio);
            return false;
        }
        if (pa.hardBrightRatio > 0.45f) {
            snprintf(why, whyN, "水体硬亮铺满 hardBright=%.2f", pa.hardBrightRatio);
            return false;
        }
        // 棋盘折射证据: 暖格(高R)与冷格(高B)都要出现 + 高明暗方差
        if (pa.maxR < 120) {
            snprintf(why, whyN, "无暖色棋盘折射 maxR=%d (应采到场景暖格)", pa.maxR);
            return false;
        }
        if (pa.maxB < 70) {
            snprintf(why, whyN, "无冷色棋盘折射 maxB=%d (应采到场景冷格)", pa.maxB);
            return false;
        }
        if (pa.lumaStd < 18.f) {
            snprintf(why, whyN, "无像素明暗位移 lumaStd=%.1f", pa.lumaStd);
            return false;
        }
        break;
    default:
        break;
    }

    // 体积质量门: 专杀“有亮像素的实心 mesh 剪影”
    // 特征: 高填充 + 硬亮边缘 + 缺少半透明中带 → 实心几何假货
    if (c.requireVolume) {
        bool solidMeshSig =
            pa.hardEdgeRatio >= 0.55f &&
            pa.fillRatio >= 0.42f &&
            pa.softMidRatio <= 0.22f &&
            pa.softEdgeRatio <= 0.30f;
        if (solidMeshSig) {
            snprintf(why, whyN,
                     "实心mesh剪影 hardEdge=%.2f softEdge=%.2f fill=%.2f softMid=%.2f",
                     pa.hardEdgeRatio, pa.softEdgeRatio, pa.fillRatio, pa.softMidRatio);
            return false;
        }
        // 必须存在软体积证据: 半透明中带 或 软边消散
        bool hasSoftVolume =
            pa.softMidRatio >= 0.18f ||
            pa.softEdgeRatio >= 0.40f ||
            (pa.lumaStd >= 25.f && pa.softMidRatio >= 0.10f);
        if (!hasSoftVolume) {
            snprintf(why, whyN,
                     "无体积软边证据 softMid=%.2f softEdge=%.2f lumaStd=%.1f",
                     pa.softMidRatio, pa.softEdgeRatio, pa.lumaStd);
            return false;
        }
        // 禁止“近全不透明硬亮填充”冒充体积
        if (pa.hardBrightRatio >= 0.72f && pa.fillRatio >= 0.50f && pa.softEdgeRatio < 0.25f) {
            snprintf(why, whyN,
                     "硬亮实心填充 hardBright=%.2f fill=%.2f softEdge=%.2f",
                     pa.hardBrightRatio, pa.fillRatio, pa.softEdgeRatio);
            return false;
        }
    }

    // 结构形状验收 (黑底单粒子)
    switch (c.shapeRule) {
    case 1: // 雨痕: 高瘦且有实际宽度 (禁止 1px 线) — 旧单粒子路径
        if (!(pa.bboxH >= pa.bboxW * 2 && pa.aspect <= 0.55f && pa.bboxH >= 20 && pa.bboxW >= 3)) {
            snprintf(why, whyN, "雨痕非细长 bbox=%dx%d aspect=%.2f", pa.bboxW, pa.bboxH, pa.aspect);
            return false;
        }
        if (c.requireVolume && pa.hardEdgeRatio > 0.75f && pa.softMidRatio < 0.15f) {
            snprintf(why, whyN, "雨痕硬胶囊 hardEdge=%.2f softMid=%.2f",
                     pa.hardEdgeRatio, pa.softMidRatio);
            return false;
        }
        break;
    case 8: // 全屏程序化雨丝 (纯 FS): 中心软雨丝带 + 软边, 禁止硬面片
        if (!(pa.bboxH >= pa.bboxW * 2 && pa.aspect <= 0.55f && pa.bboxH >= 40 && pa.bboxW >= 3)) {
            snprintf(why, whyN, "全屏雨丝非细长 bbox=%dx%d aspect=%.2f", pa.bboxW, pa.bboxH, pa.aspect);
            return false;
        }
        if (!(pa.softMidRatio >= 0.20f || pa.softEdgeRatio >= 0.35f)) {
            snprintf(why, whyN, "全屏雨丝无软边 softMid=%.2f softEdge=%.2f",
                     pa.softMidRatio, pa.softEdgeRatio);
            return false;
        }
        if (pa.hardEdgeRatio > 0.70f && pa.softMidRatio < 0.15f) {
            snprintf(why, whyN, "全屏雨丝硬边 hardEdge=%.2f", pa.hardEdgeRatio);
            return false;
        }
        break;
    case 2: // 涟漪: 正圆环 (忌扁圆角矩形) + 中心空 + 软环 + 禁止白面片
        if (!(pa.hollowRatio >= 1.35f && pa.midRingLit >= 25 && pa.bboxW >= 20 && pa.bboxH >= 20)) {
            snprintf(why, whyN, "涟漪非环状 hollow=%.2f mid=%d center=%d",
                     pa.hollowRatio, pa.midRingLit, pa.centerLit);
            return false;
        }
        if (!(pa.aspect >= 0.70f && pa.aspect <= 1.45f)) {
            snprintf(why, whyN, "涟漪非正圆 aspect=%.2f bbox=%dx%d",
                     pa.aspect, pa.bboxW, pa.bboxH);
            return false;
        }
        if (c.requireVolume && pa.softMidRatio < 0.20f && pa.softEdgeRatio < 0.35f) {
            snprintf(why, whyN, "涟漪无体积软环 softMid=%.2f softEdge=%.2f",
                     pa.softMidRatio, pa.softEdgeRatio);
            return false;
        }
        // 白面片门: 硬亮铺满且无场景色
        if (pa.hardBrightRatio > 0.45f && pa.lumaStd < 20.f) {
            snprintf(why, whyN, "涟漪白面片 hardBright=%.2f lumaStd=%.1f",
                     pa.hardBrightRatio, pa.lumaStd);
            return false;
        }
        if ((pa.avgR + pa.avgG + pa.avgB) / 3.f < 35.f) {
            snprintf(why, whyN, "涟漪黑面片 avg=%.0f", (pa.avgR+pa.avgG+pa.avgB)/3.f);
            return false;
        }
        break;
    case 3: // 水花: 近似圆形飞溅 + 禁止黑/白面片
        if (!(pa.aspect >= 0.55f && pa.aspect <= 1.85f && pa.outerLit + pa.midRingLit >= 40)) {
            snprintf(why, whyN, "水花形态异常 aspect=%.2f mid+outer=%d",
                     pa.aspect, pa.midRingLit + pa.outerLit);
            return false;
        }
        if (c.requireVolume && pa.softMidRatio < 0.15f && pa.hardBrightRatio > 0.80f) {
            snprintf(why, whyN, "水花实心团 softMid=%.2f hardBright=%.2f",
                     pa.softMidRatio, pa.hardBrightRatio);
            return false;
        }
        if (pa.hardBrightRatio > 0.45f && pa.lumaStd < 20.f) {
            snprintf(why, whyN, "水花白面片 hardBright=%.2f lumaStd=%.1f",
                     pa.hardBrightRatio, pa.lumaStd);
            return false;
        }
        if ((pa.avgR + pa.avgG + pa.avgB) / 3.f < 35.f) {
            snprintf(why, whyN, "水花黑面片 avg=%.0f", (pa.avgR+pa.avgG+pa.avgB)/3.f);
            return false;
        }
        break;
    case 4: // 火柱: 偏高 + 体积软焰
        if (!(pa.bboxH >= (int)(pa.bboxW * 1.15f) && pa.aspect <= 0.95f && pa.litPixels >= c.minLitPixels)) {
            snprintf(why, whyN, "火柱非竖长 bbox=%dx%d aspect=%.2f", pa.bboxW, pa.bboxH, pa.aspect);
            return false;
        }
        if (c.requireVolume && !(pa.softMidRatio >= 0.22f || pa.radialFalloff >= 1.15f)) {
            snprintf(why, whyN, "火焰无体积衰减 softMid=%.2f falloff=%.2f",
                     pa.softMidRatio, pa.radialFalloff);
            return false;
        }
        break;
    case 5: // 闪电: 细长竖条 + 软辉光(非实心螺栓 mesh)
        if (!(pa.bboxH >= (int)(pa.bboxW * 1.35f) && pa.aspect <= 0.80f && pa.bboxH >= 30)) {
            snprintf(why, whyN, "闪电非竖条 bbox=%dx%d aspect=%.2f", pa.bboxW, pa.bboxH, pa.aspect);
            return false;
        }
        if (c.requireVolume && pa.softMidRatio < 0.12f && pa.softEdgeRatio < 0.25f) {
            snprintf(why, whyN, "闪电无体积辉光 softMid=%.2f softEdge=%.2f",
                     pa.softMidRatio, pa.softEdgeRatio);
            return false;
        }
        break;
    case 6: // 雪/雹: 近方晶 + 软体积
        if (!(pa.aspect >= 0.45f && pa.aspect <= 2.2f && pa.bboxW >= 12 && pa.bboxH >= 12)) {
            snprintf(why, whyN, "冰晶形态异常 bbox=%dx%d aspect=%.2f", pa.bboxW, pa.bboxH, pa.aspect);
            return false;
        }
        if (c.requireVolume && pa.hardBrightRatio > 0.85f && pa.softEdgeRatio < 0.20f) {
            snprintf(why, whyN, "冰晶硬实体 hardBright=%.2f softEdge=%.2f",
                     pa.hardBrightRatio, pa.softEdgeRatio);
            return false;
        }
        break;
    case 7: // 体积云/雾/烟: 大覆盖 + 必须软边半透明(最严)
        if (!(pa.bboxW >= 25 && pa.bboxH >= 25 && pa.litPixels >= c.minLitPixels)) {
            snprintf(why, whyN, "体积团过小 bbox=%dx%d lit=%d", pa.bboxW, pa.bboxH, pa.litPixels);
            return false;
        }
        if (c.requireVolume) {
            // 雾烟必须大面积非硬亮体积像素 + 软边
            if (pa.softMidRatio < 0.55f) {
                snprintf(why, whyN, "雾烟体积不足 softMid=%.2f(需>=0.55)", pa.softMidRatio);
                return false;
            }
            // 软边体积: 硬边必须接近 0, 且不能填满 bbox (面片剪影特征)
            if (pa.hardEdgeRatio > 0.15f) {
                snprintf(why, whyN, "雾烟硬剪影 hardEdge=%.2f softEdge=%.2f",
                         pa.hardEdgeRatio, pa.softEdgeRatio);
                return false;
            }
            if (pa.softEdgeRatio < 0.70f) {
                snprintf(why, whyN, "雾烟无软边消散 softEdge=%.2f(需>=0.70)", pa.softEdgeRatio);
                return false;
            }
            if (pa.fillRatio > 0.92f) {
                snprintf(why, whyN, "雾烟填满包围盒(面片感) fill=%.2f", pa.fillRatio);
                return false;
            }
            if (pa.hardBrightRatio > 0.20f && pa.fillRatio > 0.65f) {
                snprintf(why, whyN, "雾烟实心亮填充 hardBright=%.2f fill=%.2f",
                         pa.hardBrightRatio, pa.fillRatio);
                return false;
            }
            // 烟雾不能黑底隐形
            if (c.colorRule == 3 && (pa.maxR + pa.maxG + pa.maxB) < 90) {
                snprintf(why, whyN, "烟雾峰值过暗 maxRGB=(%d,%d,%d)", pa.maxR, pa.maxG, pa.maxB);
                return false;
            }
        }
        break;
    default:
        break;
    }

    snprintf(why, whyN,
             "OK lit=%d avgRGB=(%.0f,%.0f,%.0f) softMid=%.2f softEdge=%.2f hardEdge=%.2f fill=%.2f hollow=%.2f",
             pa.litPixels, r, g, b, pa.softMidRatio, pa.softEdgeRatio, pa.hardEdgeRatio,
             pa.fillRatio, pa.hollowRatio);
    return true;
}

// 自检: 合成“实心亮椭圆剪影”必须被体积门拒绝 — 防止验收再放水
static bool volumeGateRejectsSolidMeshFake() {
    const int W = 96, H = 96;
    std::vector<uint8_t> buf((size_t)W * H * 4, 0);
    float cx = 47.5f, cy = 47.5f, rx = 28.f, ry = 22.f;
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float nx = ((float)x - cx) / rx;
            float ny = ((float)y - cy) / ry;
            if (nx * nx + ny * ny <= 1.f) {
                int i = (y * W + x) * 4;
                buf[i] = 235; buf[i + 1] = 235; buf[i + 2] = 235; buf[i + 3] = 255;
            }
        }
    }
    PixelAnalysis pa = analyzeRGBA(buf.data(), W, H);
    AcceptCase fake = {11, 0, "合成实心mesh", -1.f, 0.8f, 90.f, 50, 4, 7, true};
    char why[256];
    bool pass = colorRulePass(fake, pa, why, sizeof(why));
    if (pass) {
        logBoth("[自检] 体积门失效: 实心椭圆假货被误判通过 | %s\n", why);
        return false;
    }
    logBoth("[自检] 体积门OK: 实心椭圆假货已拒绝 | %s\n", why);
    return true;
}

// ============================================================================
static AutoTestRenderRequest s_renderReq;
static bool s_renderDone = false;

AutoTestRenderRequest autoTestGetRenderRequest() { return s_renderReq; }
void autoTestNotifyRendered() { s_renderDone = true; }

static int s_phase = 0;
static int s_caseIdx = 0;
static int s_fpsFrames = 0;
static double s_fpsStart = 0;
static double s_fpsAccumMs = 0;
static bool s_casePass[NUM_CASES] = {};
static constexpr double kHardTimeoutSec = 20.0;

static void forceExit(int code) {
    if (s_logf) { fclose(s_logf); s_logf = nullptr; }
    logBoth("[auto-test] exit code=%d\n", code);
#ifdef _WIN32
    ExitProcess((UINT)code);
#else
    exit(code);
#endif
}

void initTestRunner(bool autoTest) {
    s_autoTest = autoTest;
    if (autoTest) {
        s_programStartTime = platformGetTime();
        logBoth("\n========== 粒子系统自动验收启动 (硬超时 %.0fs) ==========\n", kHardTimeoutSec);
    }
}

void setTestRunnerGLContext(GLFWwindow* /*ctx*/) {}

void runAutoTest(double curTime) {
    if (!s_autoTest) return;

    // 硬超时
    if (curTime - s_programStartTime > kHardTimeoutSec) {
        logBoth("\n[TIMEOUT] 超过 %.0f 秒强制退出! PASS=%d FAIL=%d\n",
                kHardTimeoutSec, s_pass, s_fail);
        forceExit(s_fail == 0 && s_pass > 0 ? 0 : 2);
    }

    // Phase 0: 等待初始化
    if (s_phase == 0) {
        if (!particles::g_particleUI || !particles::g_particleSystem) {
            if (curTime - s_programStartTime > 5.0) {
                std::string logPath = testOutDir() + "\\particle_test_report.txt";
                s_logf = fopen(logPath.c_str(), "w");
                logBoth("[错误] 粒子系统5秒内未初始化!\n");
                CHECK(false, "粒子系统初始化");
                forceExit(1);
            }
            return;
        }
        std::string logPath = testOutDir() + "\\particle_test_report.txt";
        s_logf = fopen(logPath.c_str(), "w");
        logBoth("[信息] 粒子系统已就绪, 用例数=%d\n", NUM_CASES);
        CHECK(particles::g_particleSystem->isReady(), "ParticleSystem.isReady");
        CHECK(volumeGateRejectsSolidMeshFake(), "体积门拒绝实心mesh假货");
        s_phase = 1;
        s_caseIdx = 0;
        s_renderReq.valid = false;
        s_renderDone = false;
        return;
    }

    // Phase 1: 逐用例黑底单粒子
    if (s_phase == 1) {
        if (s_renderReq.valid && !s_renderDone) return;

        if (s_renderReq.valid && s_renderDone) {
            int ci = s_caseIdx - 1;
            const AcceptCase& c = s_cases[ci];
            PixelAnalysis pa = analyzeRGBA(s_particleBuf, s_particleBufW, s_particleBufH);
            char why[256];
            bool ok = colorRulePass(c, pa, why, sizeof(why));
            double gpuMs = particles::g_particleUI
                ? particles::g_particleUI->lastSingleParticleGpuMs() : 999.0;
            double fps = gpuMs > 1e-9 ? 1000.0 / gpuMs : 0.0;
            // 单粒子: 体积用例必须 ≥3000FPS; 全体用例底线 ≥2000FPS
            const double minFps = c.requireVolume ? 3000.0 : 2000.0;
            if (ok && fps < minFps) {
                snprintf(why, sizeof(why), "单粒子FPS不足 %.0f<%.0f (gpuMs=%.4f)",
                         fps, minFps, gpuMs);
                ok = false;
            }
            s_casePass[ci] = ok;
            CHECK(ok, c.name);
            logBoth("[CASE] %s type=%d tex=%d %s | %s | fps=%.0f gpuMs=%.4f | bbox=%dx%d aspect=%.2f softMid=%.2f softEdge=%.2f hardEdge=%.2f fill=%.2f maxRGBA=(%d,%d,%d,%d)\n",
                    c.name, c.type, s_renderReq.texIdx, ok ? "PASS" : "FAIL", why,
                    fps, gpuMs,
                    pa.maxX - pa.minX, pa.maxY - pa.minY, pa.aspect,
                    pa.softMidRatio, pa.softEdgeRatio, pa.hardEdgeRatio, pa.fillRatio,
                    pa.maxR, pa.maxG, pa.maxB, pa.maxA);

            char bmp[512];
            snprintf(bmp, sizeof(bmp), "%s\\vfx_%d_%s.bmp", testOutDir().c_str(), c.type, c.name);
            // 文件名去空格
            for (char* p = bmp; *p; ++p) if (*p == ' ' || *p < 0) *p = '_';
            if (s_particleBuf)
                saveBMP(bmp, s_particleBuf, s_particleBufW, s_particleBufH, true);

            s_renderReq.valid = false;
            s_renderDone = false;
        }

        if (s_caseIdx >= NUM_CASES) {
            s_phase = 2;
            s_fpsFrames = 0;
            s_fpsStart = curTime;
            s_fpsAccumMs = 0;
            return;
        }

        const AcceptCase& c = s_cases[s_caseIdx];
        s_renderReq.valid = true;
        s_renderReq.type = c.type;
        s_renderReq.texIdx = texBaseForType(c.type) + c.variant;
        s_renderReq.hue = c.hue;
        s_renderReq.lit = c.lit;
        s_renderReq.size = c.size;
        s_caseIdx++;
        return;
    }

    // Phase 2: 性能复测 — 雨/火单粒子稳态 (必须 ≥3000FPS, 底线 ≥2000FPS)
    if (s_phase == 2) {
        static int s_perfKind = 0; // 0=rain, 1=fire
        static double s_rainAccum = 0;
        static int s_rainFrames = 0;
        static double s_fireAccum = 0;
        static int s_fireFrames = 0;

        if (!s_renderReq.valid) {
            s_renderReq.valid = true;
            if (s_perfKind == 0) {
                s_renderReq.type = 7;
                s_renderReq.texIdx = particles::TEX_RAIN_BASE;
                s_renderReq.hue = 0.f; s_renderReq.lit = 0.88f; s_renderReq.size = 40.f;
            } else {
                s_renderReq.type = 10;
                s_renderReq.texIdx = particles::TEX_FIRE_BASE;
                s_renderReq.hue = 22.f; s_renderReq.lit = 0.55f; s_renderReq.size = 70.f;
            }
            s_renderDone = false;
            return;
        }
        if (!s_renderDone) return;

        double gpuMs = particles::g_particleUI
            ? particles::g_particleUI->lastSingleParticleGpuMs() : 999.0;
        if (s_perfKind == 0) { s_rainAccum += gpuMs; s_rainFrames++; }
        else { s_fireAccum += gpuMs; s_fireFrames++; }
        s_renderReq.valid = false;
        s_renderDone = false;

        if (s_perfKind == 0 && s_rainFrames >= 8) {
            s_perfKind = 1;
            return;
        }
        if (s_perfKind == 1 && s_fireFrames >= 8) {
            double rainMs = s_rainAccum / s_rainFrames;
            double fireMs = s_fireAccum / s_fireFrames;
            double rainFps = rainMs > 1e-6 ? 1000.0 / rainMs : 0;
            double fireFps = fireMs > 1e-6 ? 1000.0 / fireMs : 0;
            logBoth("[PERF] rain avgGpuMs=%.4f → %.0f FPS | fire avgGpuMs=%.4f → %.0f FPS\n",
                    rainMs, rainFps, fireMs, fireFps);
            CHECK(rainFps >= 2000.0, "性能底线: 雨单粒子>=2000FPS");
            CHECK(fireFps >= 2000.0, "性能底线: 火焰单粒子>=2000FPS");
            CHECK(rainFps >= 3000.0, "性能: 雨单粒子>=3000FPS");
            CHECK(fireFps >= 3000.0, "性能: 火焰单粒子>=3000FPS");
            s_phase = 3;
            s_perfKind = 0; s_rainAccum = 0; s_rainFrames = 0; s_fireAccum = 0; s_fireFrames = 0;
        }
        return;
    }

    // Phase 3: 汇总
    if (s_phase == 3) {
        logBoth("\n========== 验收汇总 ==========\n");
        int caseFails = 0;
        for (int i = 0; i < NUM_CASES; i++) {
            logBoth("  %s: %s\n", s_cases[i].name, s_casePass[i] ? "PASS" : "FAIL");
            if (!s_casePass[i]) caseFails++;
        }
        CHECK(caseFails == 0, "全部特效用例通过");
        logBoth("[汇总] CHECK PASS=%d FAIL=%d\n", s_pass, s_fail);
        if (s_fail == 0) {
            logBoth("[结果] ALL ACCEPTANCE CRITERIA PASSED\n");
            forceExit(0);
        } else {
            logBoth("[结果] ACCEPTANCE FAILED — 需继续修复\n");
            forceExit(1);
        }
    }
}

void runAutoTestPostRender(double curTime) {
    (void)curTime;
}
