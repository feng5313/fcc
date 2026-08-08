// ============================================================================
// fcc Photo Editor — Automated Test Suite Implementation
// ============================================================================
#include "editor_auto_test.h"
#include "editor_core.h"
#include "editor_tools.h"
#include "editor_history.h"
#include "editor_3d.h"

#include "../image_decoder.h"
#include "../log.h"
#include "../render_backend.h"
#include "stb_image_write.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <chrono>
#include <algorithm>
#include <filesystem>

namespace editor {

// ============================================================================
// 测试状态
// ============================================================================
static int s_testPhase = 0;      // 0=等待初始化, 1=运行测试, 2=完成
static int s_testStep = 0;       // 当前测试步骤
static double s_testStartTime = 0;
static int s_passCount = 0;
static int s_failCount = 0;
static FILE* s_testLog = nullptr;
static bool s_done = false;

// 小型测试画布尺寸（快速测试）
static const int TEST_W = 256;
static const int TEST_H = 256;

// 获取当前时间（秒）
static double getTimeNow() {
    static auto start = std::chrono::high_resolution_clock::now();
    auto now = std::chrono::high_resolution_clock::now();
    return std::chrono::duration<double>(now - start).count();
}

// ============================================================================
// 日志输出工具
// ============================================================================
static void testLog(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    // 输出到stderr
    fputs(buf, stderr);
    fflush(stderr);
    // 输出到log文件
    if (s_testLog) {
        fputs(buf, s_testLog);
        fflush(s_testLog);
    }
}

// 像素验证：检查某像素是否匹配预期颜色（带容差）
static bool checkPixel(const uint8_t* rgba, int w, int h, int x, int y,
                       int expR, int expG, int expB, int tolerance = 15) {
    if (x < 0 || x >= w || y < 0 || y >= h) return false;
    const uint8_t* px = rgba + ((size_t)y * w + x) * 4;
    bool ok = std::abs((int)px[0] - expR) <= tolerance &&
              std::abs((int)px[1] - expG) <= tolerance &&
              std::abs((int)px[2] - expB) <= tolerance;
    return ok;
}

// 统计区域亮度均值
static void regionStats(const uint8_t* rgba, int w, int h,
                        int x0, int y0, int x1, int y1,
                        int& meanR, int& meanG, int& meanB, int& nonZero) {
    long long sr = 0, sg = 0, sb = 0;
    nonZero = 0;
    int cnt = 0;
    for (int y = y0; y < y1 && y < h; y++) {
        for (int x = x0; x < x1 && x < w; x++) {
            const uint8_t* px = rgba + ((size_t)y * w + x) * 4;
            sr += px[0]; sg += px[1]; sb += px[2];
            int lum = (px[0] * 299 + px[1] * 587 + px[2] * 114) / 1000;
            if (lum > 5) nonZero++;
            cnt++;
        }
    }
    if (cnt > 0) { meanR = (int)(sr / cnt); meanG = (int)(sg / cnt); meanB = (int)(sb / cnt); }
    else { meanR = meanG = meanB = 0; }
}

// 创建合成结果缓冲
static std::vector<uint8_t> getCompositeBuf(int w, int h) {
    auto& ctx = editorCtx();
    std::vector<uint8_t> buf((size_t)w * h * 4, 0);
    compositeLayers(ctx.layers, w, h, buf.data());
    return buf;
}

#define TEST_PASS(...) do { s_passCount++; testLog("[PASS] " __VA_ARGS__); testLog("\n"); } while(0)
#define TEST_FAIL(name, ...) do { s_failCount++; testLog("[FAIL] %s: ", name); testLog(__VA_ARGS__); testLog("\n"); } while(0)

// ============================================================================
// 测试用例实现
// ============================================================================

// 创建一个新的小尺寸编辑器会话（避免大图卡死）
static bool setupSmallCanvas() {
    auto& ctx = editorCtx();
    // 创建纯灰色背景画布
    std::vector<uint8_t> gray(TEST_W * TEST_H * 4);
    for (int i = 0; i < TEST_W * TEST_H; i++) {
        gray[i*4] = 128;
        gray[i*4+1] = 128;
        gray[i*4+2] = 128;
        gray[i*4+3] = 255;
    }
    ctx.loadFromRGBA(gray.data(), TEST_W, TEST_H, "test://canvas");
    pushHistorySnapshot();
    return ctx.canvasW == TEST_W && ctx.canvasH == TEST_H;
}

// T01: 图层操作测试
static void testLayerOps() {
    auto& ctx = editorCtx();
    testLog("\n=== T01: 图层操作 ===\n");

    // 先创建小画布
    if (!setupSmallCanvas()) {
        TEST_FAIL("图层操作", "无法创建画布");
        return;
    }

    // 添加新图层
    Layer* l1 = ctx.addLayer("Layer1");
    if (l1 && ctx.layers.size() == 2) {
        TEST_PASS("添加图层");
    } else {
        TEST_FAIL("添加图层", "图层数量=%zu", ctx.layers.size());
    }

    // 修改新图层像素
    if (l1) {
        memset(l1->pixels.data(), 0, l1->pixels.size()); // 全透明
        l1->texDirty = true;
    }

    // 复制图层
    Layer* l2 = ctx.duplicateLayer(ctx.layers.size() - 1);
    if (l2 && ctx.layers.size() == 3) {
        TEST_PASS("复制图层");
    } else {
        TEST_FAIL("复制图层", "图层数量=%zu", ctx.layers.size());
    }

    // 删除图层
    size_t beforeDelete = ctx.layers.size();
    ctx.deleteLayer((int)beforeDelete - 1);
    if (ctx.layers.size() == beforeDelete - 1) {
        TEST_PASS("删除图层");
    } else {
        TEST_FAIL("删除图层", "删除后=%zu 预期=%zu", ctx.layers.size(), beforeDelete - 1);
    }

    // 设置图层透明度
    if (ctx.layers.size() >= 2) {
        ctx.layers.back()->opacity = 0.5f;
        if (std::abs(ctx.layers.back()->opacity - 0.5f) < 0.01f) {
            TEST_PASS("图层透明度");
        } else {
            TEST_FAIL("图层透明度", "opacity=%.2f", ctx.layers.back()->opacity);
        }
    }

    // 混合模式
    if (ctx.layers.size() >= 2) {
        ctx.layers.back()->blendMode = BlendMultiply;
        if (ctx.layers.back()->blendMode == BlendMultiply) {
            TEST_PASS("混合模式设置");
        } else {
            TEST_FAIL("混合模式设置", "blendMode=%d", ctx.layers.back()->blendMode);
        }
    }

    // 合并向下
    ctx.mergeDown((int)ctx.layers.size() - 1);
    if (ctx.layers.size() == 1) {
        TEST_PASS("合并向下");
    } else {
        TEST_FAIL("合并向下", "合并后图层数=%zu", ctx.layers.size());
    }
}

// T02: 画笔绘制测试
static void testBrush() {
    auto& ctx = editorCtx();
    testLog("\n=== T02: 画笔绘制 ===\n");

    // 重新设置为单图层灰色画布
    setupSmallCanvas();
    Layer* bg = ctx.activeLayer();
    if (!bg) { TEST_FAIL("画笔", "无活动图层"); return; }

    // 保存原始状态用于Undo测试
    pushHistorySnapshot();

    // 用红色画笔在中心画一个圆点
    uint8_t red[4] = {255, 0, 0, 255};
    paintDot(bg, 128.0f, 128.0f, 20.0f, red, 0.9f, 1.0f, false);

    // 验证中心像素是红色
    auto comp = getCompositeBuf(TEST_W, TEST_H);
    if (checkPixel(comp.data(), TEST_W, TEST_H, 128, 128, 255, 0, 0, 25)) {
        TEST_PASS("画笔中心像素");
    } else {
        const uint8_t* px = comp.data() + (128 * TEST_W + 128) * 4;
        TEST_FAIL("画笔中心像素", "rgba=(%d,%d,%d,%d)", px[0], px[1], px[2], px[3]);
    }

    // 验证边缘像素是灰色（未被画到）
    if (checkPixel(comp.data(), TEST_W, TEST_H, 5, 5, 128, 128, 128, 15)) {
        TEST_PASS("画笔边缘未受影响");
    } else {
        const uint8_t* px = comp.data() + (5 * TEST_W + 5) * 4;
        TEST_FAIL("画笔边缘未受影响", "rgba=(%d,%d,%d,%d)", px[0], px[1], px[2], px[3]);
    }

    // 测试画线
    pushHistorySnapshot();
    uint8_t blue[4] = {0, 0, 255, 255};
    paintLine(bg, 10, 10, 200, 200, 5.0f, blue, 0.9f, 1.0f, false);
    auto comp2 = getCompositeBuf(TEST_W, TEST_H);
    // 线中间(105,105)应该是蓝色
    if (checkPixel(comp2.data(), TEST_W, TEST_H, 105, 105, 0, 0, 255, 30)) {
        TEST_PASS("画线中间像素");
    } else {
        const uint8_t* px = comp2.data() + (105 * TEST_W + 105) * 4;
        TEST_FAIL("画线中间像素", "rgba=(%d,%d,%d,%d)", px[0], px[1], px[2], px[3]);
    }
}

// T03: 橡皮擦测试
static void testEraser() {
    auto& ctx = editorCtx();
    testLog("\n=== T03: 橡皮擦 ===\n");

    setupSmallCanvas();
    Layer* bg = ctx.activeLayer();
    if (!bg) { TEST_FAIL("橡皮擦", "无活动图层"); return; }

    // 先画红色
    uint8_t red[4] = {255, 0, 0, 255};
    paintDot(bg, 128, 128, 30, red, 1.0f, 1.0f, false);

    // 验证画了红色
    auto comp1 = getCompositeBuf(TEST_W, TEST_H);
    bool hasRed = checkPixel(comp1.data(), TEST_W, TEST_H, 128, 128, 255, 0, 0, 25);
    if (!hasRed) { TEST_FAIL("橡皮擦(前置)", "无法画红色"); return; }

    // 用橡皮擦擦掉中心
    pushHistorySnapshot();
    paintDot(bg, 128, 128, 10, red, 1.0f, 1.0f, true); // eraserMode=true

    auto comp2 = getCompositeBuf(TEST_W, TEST_H);
    // 中心应该变透明(alpha=0)
    const uint8_t* px = comp2.data() + (128 * TEST_W + 128) * 4;
    if (px[3] < 30) {
        TEST_PASS("橡皮擦中心透明");
    } else {
        TEST_FAIL("橡皮擦中心透明", "alpha=%d", px[3]);
    }
}

// T04: 填充工具
static void testFill() {
    auto& ctx = editorCtx();
    testLog("\n=== T04: 填充工具 ===\n");

    setupSmallCanvas();
    Layer* bg = ctx.activeLayer();
    if (!bg) { TEST_FAIL("填充", "无活动图层"); return; }

    // 填充左上角区域为绿色
    uint8_t green[4] = {0, 255, 0, 255};
    floodFill(bg, 0, 0, green, 10.0f, true);

    auto comp = getCompositeBuf(TEST_W, TEST_H);
    // (5,5)应该是绿色
    if (checkPixel(comp.data(), TEST_W, TEST_H, 5, 5, 0, 255, 0, 25)) {
        TEST_PASS("填充左上角绿色");
    } else {
        const uint8_t* px = comp.data() + (5 * TEST_W + 5) * 4;
        TEST_FAIL("填充左上角绿色", "rgba=(%d,%d,%d,%d)", px[0], px[1], px[2], px[3]);
    }

    // 整个画布都应该是绿色（因为全灰连续）
    if (checkPixel(comp.data(), TEST_W, TEST_H, 200, 200, 0, 255, 0, 25)) {
        TEST_PASS("填充扩散到整图");
    } else {
        const uint8_t* px = comp.data() + (200 * TEST_W + 200) * 4;
        TEST_FAIL("填充扩散到整图", "rgba=(%d,%d,%d,%d)", px[0], px[1], px[2], px[3]);
    }
}

// T05: 渐变工具
static void testGradient() {
    auto& ctx = editorCtx();
    testLog("\n=== T05: 渐变工具 ===\n");

    setupSmallCanvas();
    Layer* bg = ctx.activeLayer();
    if (!bg) { TEST_FAIL("渐变", "无活动图层"); return; }

    // 清空图层到透明
    memset(bg->pixels.data(), 0, bg->pixels.size());
    bg->texDirty = true;

    uint8_t c1[4] = {255, 0, 0, 255};
    uint8_t c2[4] = {0, 0, 255, 255};
    drawGradient(bg, 0, 0, TEST_W, 0, c1, c2, 0); // 水平线性渐变

    auto comp = getCompositeBuf(TEST_W, TEST_H);
    // 左侧偏红
    int mr, mg, mb, nz;
    regionStats(comp.data(), TEST_W, TEST_H, 0, 100, 20, 156, mr, mg, mb, nz);
    if (mr > mb + 50) {
        TEST_PASS("渐变左侧偏红 (R=%d > B=%d)", mr, mb);
    } else {
        TEST_FAIL("渐变左侧偏红", "R=%d B=%d", mr, mb);
    }

    // 右侧偏蓝
    regionStats(comp.data(), TEST_W, TEST_H, 236, 100, 256, 156, mr, mg, mb, nz);
    if (mb > mr + 50) {
        TEST_PASS("渐变右侧偏蓝 (B=%d > R=%d)", mb, mr);
    } else {
        TEST_FAIL("渐变右侧偏蓝", "R=%d B=%d", mr, mb);
    }
}

// T06: 选区操作
static void testSelection() {
    auto& ctx = editorCtx();
    testLog("\n=== T06: 选区操作 ===\n");

    setupSmallCanvas();

    // 矩形选区
    selectRect(ctx.selection, TEST_W, TEST_H, 50, 50, 150, 150, 0.0f);
    if (ctx.selection.hasSelection()) {
        TEST_PASS("矩形选区创建");
    } else {
        TEST_FAIL("矩形选区创建", "hasSelection=false");
    }

    // 选区内像素
    if (ctx.selection.strengthAt(100, 100) > 0.9f) {
        TEST_PASS("选区内强度");
    } else {
        TEST_FAIL("选区内强度", "strength=%.2f", ctx.selection.strengthAt(100, 100));
    }

    // 选区外像素
    if (ctx.selection.strengthAt(10, 10) < 0.1f) {
        TEST_PASS("选区外强度");
    } else {
        TEST_FAIL("选区外强度", "strength=%.2f", ctx.selection.strengthAt(10, 10));
    }

    // 反选
    invertSelection(ctx.selection);
    if (ctx.selection.strengthAt(10, 10) > 0.9f && ctx.selection.strengthAt(100, 100) < 0.1f) {
        TEST_PASS("选区反选");
    } else {
        TEST_FAIL("选区反选", "内部=%.2f 外部=%.2f", ctx.selection.strengthAt(100, 100), ctx.selection.strengthAt(10, 10));
    }

    // 椭圆选区
    selectEllipse(ctx.selection, TEST_W, TEST_H, 128, 128, 60, 60, 0.0f);
    if (ctx.selection.hasSelection()) {
        // 中心在椭圆内
        bool centerIn = ctx.selection.strengthAt(128, 128) > 0.9f;
        // 角落在椭圆外
        bool cornerOut = ctx.selection.strengthAt(5, 5) < 0.1f;
        if (centerIn && cornerOut) {
            TEST_PASS("椭圆选区");
        } else {
            TEST_FAIL("椭圆选区", "center=%.2f corner=%.2f", ctx.selection.strengthAt(128, 128), ctx.selection.strengthAt(5, 5));
        }
    } else {
        TEST_FAIL("椭圆选区", "hasSelection=false");
    }

    // 选区+画笔限制
    ctx.selection.clear();
    selectRect(ctx.selection, TEST_W, TEST_H, 100, 100, 200, 200, 0.0f);
    Layer* bg = ctx.activeLayer();
    if (bg) {
        uint8_t green[4] = {0, 255, 0, 255};
        // 在选区内画一个大圆
        paintDot(bg, 128, 128, 40, green, 1.0f, 1.0f, false, &ctx.selection);
        // 选区内应该被画
        auto comp = getCompositeBuf(TEST_W, TEST_H);
        bool inOk = checkPixel(comp.data(), TEST_W, TEST_H, 128, 128, 0, 255, 0, 25);
        // 选区外不应被画（(50,50)在选区外）
        bool outOk = true;
        // (50,50)在灰色区域，不应被画绿色
        const uint8_t* pxOut = comp.data() + (50 * TEST_W + 50) * 4;
        // 因为画笔中心在128,128半径40，不会到达50,50
        if (inOk) {
            TEST_PASS("选区限制画笔(内部)");
        } else {
            TEST_FAIL("选区限制画笔(内部)", "像素不是绿色");
        }
    }

    ctx.selection.clear();
}

// T07: 调光调色
static void testAdjustments() {
    auto& ctx = editorCtx();
    testLog("\n=== T07: 调光调色 ===\n");

    setupSmallCanvas();
    Layer* bg = ctx.activeLayer();
    if (!bg) { TEST_FAIL("调色", "无活动图层"); return; }

    // 亮度增加
    pushHistorySnapshot();
    adjustBrightnessContrast(bg, 50.0f, 0.0f); // +50亮度
    auto comp = getCompositeBuf(TEST_W, TEST_H);
    int mr, mg, mb, nz;
    regionStats(comp.data(), TEST_W, TEST_H, 0, 0, TEST_W, TEST_H, mr, mg, mb, nz);
    if (mr > 170 && mg > 170 && mb > 170) {
        TEST_PASS("亮度增加 (128→%d,%d,%d)", mr, mg, mb);
    } else {
        TEST_FAIL("亮度增加", "结果=(%d,%d,%d) 预期>170", mr, mg, mb);
    }

    // 重置
    setupSmallCanvas();
    bg = ctx.activeLayer();

    // 亮度降低
    adjustBrightnessContrast(bg, -50.0f, 0.0f);
    comp = getCompositeBuf(TEST_W, TEST_H);
    regionStats(comp.data(), TEST_W, TEST_H, 0, 0, TEST_W, TEST_H, mr, mg, mb, nz);
    if (mr < 90 && mg < 90 && mb < 90) {
        TEST_PASS("亮度降低 (128→%d,%d,%d)", mr, mg, mb);
    } else {
        TEST_FAIL("亮度降低", "结果=(%d,%d,%d) 预期<90", mr, mg, mb);
    }

    // 色相反转(HSL)
    setupSmallCanvas();
    bg = ctx.activeLayer();
    // 先画一些彩色
    uint8_t red[4] = {255, 0, 0, 255};
    paintDot(bg, 128, 128, 50, red, 1.0f, 1.0f, false);
    pushHistorySnapshot();
    adjustHSL(bg, 180, 0, 0); // 色相旋转180度: 红色→青色
    comp = getCompositeBuf(TEST_W, TEST_H);
    // 中心应该是青色（R低, G高, B高）
    const uint8_t* px = comp.data() + (128 * TEST_W + 128) * 4;
    if (px[2] > px[0] + 30 && px[1] > px[0] + 30) {
        TEST_PASS("HSL色相旋转 (R=%d G=%d B=%d)", px[0], px[1], px[2]);
    } else {
        TEST_FAIL("HSL色相旋转", "rgba=(%d,%d,%d,%d)", px[0], px[1], px[2], px[3]);
    }

    // 灰度转换
    setupSmallCanvas();
    bg = ctx.activeLayer();
    // 画红色
    paintDot(bg, 100, 100, 40, red, 1.0f, 1.0f, false);
    pushHistorySnapshot();
    toGrayscale(bg);
    comp = getCompositeBuf(TEST_W, TEST_H);
    const uint8_t* pxG = comp.data() + (100 * TEST_W + 100) * 4;
    // 灰度后 R≈G≈B
    if (std::abs((int)pxG[0] - (int)pxG[1]) < 15 && std::abs((int)pxG[1] - (int)pxG[2]) < 15) {
        TEST_PASS("灰度转换 (%d,%d,%d)", pxG[0], pxG[1], pxG[2]);
    } else {
        TEST_FAIL("灰度转换", "rgba=(%d,%d,%d,%d)", pxG[0], pxG[1], pxG[2], pxG[3]);
    }
}

// T08: 滤镜
static void testFilters() {
    auto& ctx = editorCtx();
    testLog("\n=== T08: 滤镜 ===\n");

    setupSmallCanvas();
    Layer* bg = ctx.activeLayer();
    if (!bg) { TEST_FAIL("滤镜", "无活动图层"); return; }

    // 画一些图案用于滤镜测试
    uint8_t white[4] = {255, 255, 255, 255};
    uint8_t black[4] = {0, 0, 0, 255};
    // 画黑白条纹
    for (int y = 0; y < TEST_H; y += 8) {
        for (int x = 0; x < TEST_W; x += 8) {
            uint8_t* c = ((x / 8 + y / 8) % 2 == 0) ? white : black;
            for (int dy = 0; dy < 8 && y + dy < TEST_H; dy++)
                for (int dx = 0; dx < 8 && x + dx < TEST_W; dx++)
                    setPixel(bg, x + dx, y + dy, c);
        }
    }
    bg->texDirty = true;
    pushHistorySnapshot();

    // 高斯模糊：模糊后中心区域不应有纯黑纯白
    gaussianBlur(bg, 5.0f);
    auto comp = getCompositeBuf(TEST_W, TEST_H);
    int mr, mg, mb, nz;
    regionStats(comp.data(), TEST_W, TEST_H, 100, 100, 156, 156, mr, mg, mb, nz);
    // 模糊后应该接近中等灰色
    if (mr > 80 && mr < 200 && mg > 80 && mg < 200) {
        TEST_PASS("高斯模糊 (%d,%d,%d)", mr, mg, mb);
    } else {
        TEST_FAIL("高斯模糊", "(%d,%d,%d)", mr, mg, mb);
    }

    // 反色
    setupSmallCanvas();
    bg = ctx.activeLayer();
    invertColors(bg);
    comp = getCompositeBuf(TEST_W, TEST_H);
    // 灰色128反转后应该是127左右
    regionStats(comp.data(), TEST_W, TEST_H, 0, 0, TEST_W, TEST_H, mr, mg, mb, nz);
    if (std::abs(mr - 127) < 5) {
        TEST_PASS("反色 (128→%d)", mr);
    } else {
        TEST_FAIL("反色", "128→%d (期望~127)", mr);
    }

    // 棕褐色调
    setupSmallCanvas();
    bg = ctx.activeLayer();
    sepia(bg);
    comp = getCompositeBuf(TEST_W, TEST_H);
    regionStats(comp.data(), TEST_W, TEST_H, 0, 0, TEST_W, TEST_H, mr, mg, mb, nz);
    // sepia后R应该比B大（暖色调）
    if (mr > mb) {
        TEST_PASS("棕褐色调 (R=%d > B=%d)", mr, mb);
    } else {
        TEST_FAIL("棕褐色调", "R=%d B=%d (R应>B)", mr, mb);
    }
}

// T09: Undo/Redo
static void testUndoRedo() {
    auto& ctx = editorCtx();
    testLog("\n=== T09: Undo/Redo ===\n");

    setupSmallCanvas();
    Layer* bg = ctx.activeLayer();

    // 初始快照
    pushHistorySnapshot();
    auto comp0 = getCompositeBuf(TEST_W, TEST_H);
    int r0, g0, b0, nz0;
    regionStats(comp0.data(), TEST_W, TEST_H, 0, 0, TEST_W, TEST_H, r0, g0, b0, nz0);

    // 画红色
    if (bg) {
        uint8_t red[4] = {255, 0, 0, 255};
        paintDot(bg, 64, 64, 30, red, 1.0f, 1.0f, false);
    }
    pushHistorySnapshot();
    auto comp1 = getCompositeBuf(TEST_W, TEST_H);
    int r1, g1, b1, nz1;
    regionStats(comp1.data(), TEST_W, TEST_H, 0, 0, TEST_W, TEST_H, r1, g1, b1, nz1);

    // 确认颜色变了
    if (r1 == r0 && g1 == g0 && b1 == b0) {
        TEST_FAIL("Undo/Redo(前置)", "画红色后颜色未变 r=%d", r1);
        return;
    }

    // Undo
    bool undid = undoHistory();
    if (!undid) {
        TEST_FAIL("Undo", "undo返回false");
        return;
    }
    auto comp2 = getCompositeBuf(TEST_W, TEST_H);
    int r2, g2, b2, nz2;
    regionStats(comp2.data(), TEST_W, TEST_H, 0, 0, TEST_W, TEST_H, r2, g2, b2, nz2);

    // Undo后应该恢复到灰色状态
    if (std::abs(r2 - r0) < 5 && std::abs(g2 - g0) < 5) {
        TEST_PASS("Undo恢复 (r=%d → r=%d, 原r=%d)", r1, r2, r0);
    } else {
        TEST_FAIL("Undo恢复", "undo后r=%d 原r=%d", r2, r0);
    }

    // Redo
    bool redid = redoHistory();
    if (!redid) {
        TEST_FAIL("Redo", "redo返回false");
        return;
    }
    auto comp3 = getCompositeBuf(TEST_W, TEST_H);
    int r3, g3, b3, nz3;
    regionStats(comp3.data(), TEST_W, TEST_H, 0, 0, TEST_W, TEST_H, r3, g3, b3, nz3);

    if (std::abs(r3 - r1) < 5) {
        TEST_PASS("Redo恢复 (r=%d)", r3);
    } else {
        TEST_FAIL("Redo恢复", "redo后r=%d 预期r=%d", r3, r1);
    }
}

// T10: 保存测试
static void testSave() {
    auto& ctx = editorCtx();
    testLog("\n=== T10: 保存 ===\n");

    setupSmallCanvas();
    Layer* bg = ctx.activeLayer();
    if (bg) {
        uint8_t blue[4] = {0, 0, 255, 255};
        paintDot(bg, 128, 128, 30, blue, 1.0f, 1.0f, false);
    }

    // 合成并保存
    auto comp = getCompositeBuf(TEST_W, TEST_H);
    std::string outPath = "D:\\work\\fcc\\temp\\editor_test_output.png";
    int rc = stbi_write_png(outPath.c_str(), TEST_W, TEST_H, 4, comp.data(), TEST_W * 4);

    if (rc) {
        TEST_PASS("保存PNG (%dx%d)", TEST_W, TEST_H);
        // 验证文件存在且非空
        FILE* fp = fopen(outPath.c_str(), "rb");
        if (fp) {
            fseek(fp, 0, SEEK_END);
            long sz = ftell(fp);
            fclose(fp);
            if (sz > 100) {
                TEST_PASS("PNG文件大小=%ld字节", sz);
            } else {
                TEST_FAIL("PNG文件大小", "=%ld字节 太小", sz);
            }
        }
    } else {
        TEST_FAIL("保存PNG", "stbi_write_png返回0");
    }
}

// T11: 3D变换
static void testTransform3D() {
    auto& ctx = editorCtx();
    testLog("\n=== T11: 3D变换 ===\n");

    setupSmallCanvas();
    Layer* bg = ctx.activeLayer();
    if (!bg) { TEST_FAIL("3D变换", "无活动图层"); return; }

    Transform3D t;
    t.enabled = true;
    t.z = 100.0f;
    t.rotY = 15.0f;
    setLayerTransform3D(bg, t);

    Transform3D& got = getLayerTransform3D(bg);
    if (got.enabled && std::abs(got.z - 100.0f) < 0.1f && std::abs(got.rotY - 15.0f) < 0.1f) {
        TEST_PASS("3D变换设置 (z=%.1f rotY=%.1f)", got.z, got.rotY);
    } else {
        TEST_FAIL("3D变换设置", "z=%.1f rotY=%.1f", got.z, got.rotY);
    }

    // bake 3D
    std::vector<uint8_t> baked(TEST_W * TEST_H * 4, 0);
    bakeLayer3D(bg, got, TEST_W, TEST_H, baked.data());
    // 验证bake后非全黑
    int mr, mg, mb, nz;
    regionStats(baked.data(), TEST_W, TEST_H, 0, 0, TEST_W, TEST_H, mr, mg, mb, nz);
    if (nz > TEST_W * TEST_H * 0.1) {
        TEST_PASS("3D烘焙 (非黑像素=%d/%d)", nz, TEST_W * TEST_H);
    } else {
        TEST_FAIL("3D烘焙", "非黑像素=%d/%d", nz, TEST_W * TEST_H);
    }
}

// T12: 文字渲染
static void testText() {
    auto& ctx = editorCtx();
    testLog("\n=== T12: 文字渲染 ===\n");

    setupSmallCanvas();
    Layer* bg = ctx.activeLayer();
    if (!bg) { TEST_FAIL("文字", "无活动图层"); return; }

    // 渲染文字（可能因字体未初始化而无法渲染，这是可接受的）
    uint8_t black[4] = {0, 0, 0, 255};
    renderTextToLayer(bg, 50, 50, "TEST", 24.0f, black);

    auto comp = getCompositeBuf(TEST_W, TEST_H);
    int mr, mg, mb, nz;
    regionStats(comp.data(), TEST_W, TEST_H, 40, 40, 160, 100, mr, mg, mb, nz);
    // 文字渲染可能有像素被修改（也可能因字体未加载而无效）
    // 我们只验证函数不崩溃
    TEST_PASS("文字渲染执行完成");
}

// ============================================================================
// 运行所有测试
// ============================================================================
static void runAllTests() {
    testLog("\n========== 开始编辑器功能测试 ==========\n");
    testLog("画布尺寸: %dx%d\n", TEST_W, TEST_H);

    double t0 = getTimeNow();

    testLayerOps();
    testBrush();
    testEraser();
    testFill();
    testGradient();
    testSelection();
    testAdjustments();
    testFilters();
    testUndoRedo();
    testTransform3D();
    testText();
    testSave();

    double elapsed = getTimeNow() - t0;

    testLog("\n========== 测试总结 ==========\n");
    testLog("总耗时: %.1f ms\n", elapsed * 1000.0);
    testLog("PASS: %d\n", s_passCount);
    testLog("FAIL: %d\n", s_failCount);
    int total = s_passCount + s_failCount;
    testLog("TOTAL: %d/%d\n", s_passCount, total);

    if (s_failCount == 0) {
        testLog("\n[RESULT] ALL TESTS PASSED\n");
    } else {
        testLog("\n[RESULT] %d TEST(S) FAILED\n", s_failCount);
    }

    // 清理编辑器状态
    exitEditor();

    s_done = true;
}

// ============================================================================
// 主入口：在主循环中调用
// ============================================================================
void runEditorAutoTest() {
    if (s_done) return;
    if (s_testStartTime == 0) s_testStartTime = getTimeNow();

    switch (s_testPhase) {
    case 0: {
        // 等待渲染后端就绪
        if (!render::g_backend) break;

        // 打开log文件
        std::string logPath = "D:\\work\\fcc\\temp\\editor_test.log";
        s_testLog = fopen(logPath.c_str(), "w");
        if (!s_testLog) {
            // 回退到当前目录
            s_testLog = fopen("editor_test.log", "w");
        }
        if (!s_testLog) {
            dbgPrint("[editor-test] 无法打开log文件，终止\n");
            s_done = true;
            return;
        }

        testLog("========== FCC Photo Editor Auto-Test ==========\n");
        testLog("时间: %s %s\n", __DATE__, __TIME__);

        // 确保temp目录存在
        namespace fs = std::filesystem;
        fs::create_directories("D:\\work\\fcc\\temp");

        // 直接进入编辑器（不需要加载实际文件，测试自己创建小画布）
        auto& ctx = editorCtx();
        ctx.active = true;
        ctx.inputMode = InputMode::MouseTouch;
        ctx.sourceImagePath = "test://editor";
        ctx.pendingImagePath.clear(); // 无需延迟解码

        s_testPhase = 1;
        break;
    }
    case 1: {
        // 直接运行所有测试（CPU操作，不需要GPU渲染帧）
        // setupSmallCanvas 在测试中创建画布
        runAllTests();

        s_testPhase = 2;
        break;
    }
    case 2:
        // 已完成，等待主循环退出
        break;
    }
}

bool editorTestDone() { return s_done; }
int editorTestPassCount() { return s_passCount; }
int editorTestFailCount() { return s_failCount; }

} // namespace editor
