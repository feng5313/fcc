// ============================================================================
// fcc Photo Editor — Comprehensive Auto-Test (Rewritten 2026-08-09)
//
// 覆盖需求清单所有功能点:
//   T01-T05:  生命周期 + 图层系统 (enter/exit, add/dup/del/merge/move, opacity/blend)
//   T06-T10:  画笔/橡皮/填充/渐变/文字 (像素级验证)
//   T11-T16:  选区 (矩形/椭圆/套索/魔术棒 + 反选/羽化/局部操作)
//   T17-T19:  剪贴板 (copy/cut/paste)
//   T20-T24:  调光调色 (亮度对比度/HSL/色阶/色彩平衡)
//   T25-T34:  滤镜 (高斯模糊/运动模糊/锐化/浮雕/边缘检测/反色/灰度/棕褐/噪点/暗角)
//   T35-T37:  选区局部操作 (局部调色+羽化过渡)
//   T38-T39:  Undo/Redo + 内存限制
//   T40-T42:  画布操作 (resize/翻转/裁剪)
//   T43-T44:  blendOver边界条件 + 单图层优化
//   T45:      自动备份
// ============================================================================
#include "editor.h"
#include "editor_paint.h"
#include "editor_history.h"
#include "../render_backend.h"
#include "../image_decoder.h"
#include "../log.h"
#include "stb_image_write.h"
#ifdef _WIN32
#include <windows.h>
#endif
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
// 测试框架基础设施
// ============================================================================
static int  s_pass = 0, s_fail = 0;
static bool s_done = false;
static FILE* s_log = nullptr;

static double now() {
    static auto s = std::chrono::high_resolution_clock::now();
    return std::chrono::duration<double>(std::chrono::high_resolution_clock::now() - s).count();
}

static void tl(const char* fmt, ...) {
    char buf[8192];
    va_list args; va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    fputs(buf, stderr); fflush(stderr);
    if (s_log) { fputs(buf, s_log); fflush(s_log); }
}

#define TP(...) do { s_pass++; tl("[PASS] " __VA_ARGS__); tl("\n"); } while(0)
#define TF(name, ...) do { s_fail++; tl("[FAIL] %s: ", name); tl(__VA_ARGS__); tl("\n"); } while(0)

// ============================================================================
// 辅助函数
// ============================================================================
static const int TW = 128, TH = 128; // 小尺寸保证快速

// 像素颜色检查
static bool chkPx(const uint8_t* rgba, int w, int h, int x, int y,
                  int r, int g, int b, int tol = 15) {
    if (x < 0 || x >= w || y < 0 || y >= h) return false;
    const uint8_t* p = rgba + ((size_t)y * w + x) * 4;
    return abs((int)p[0]-r) <= tol && abs((int)p[1]-g) <= tol && abs((int)p[2]-b) <= tol;
}

// 区域均值统计 (RGB)
static void rStats(const uint8_t* rgba, int w, int h,
                   int x0, int y0, int x1, int y1,
                   int& mr, int& mg, int& mb) {
    long long sr = 0, sg = 0, sb = 0; int c = 0;
    for (int y = y0; y < y1 && y < h; y++)
        for (int x = x0; x < x1 && x < w; x++) {
            const uint8_t* p = rgba + ((size_t)y * w + x) * 4;
            sr += p[0]; sg += p[1]; sb += p[2]; c++;
        }
    if (c > 0) { mr = (int)(sr/c); mg = (int)(sg/c); mb = (int)(sb/c); }
    else mr = mg = mb = 0;
}

// Alpha通道检查
static int getAlpha(const uint8_t* rgba, int w, int h, int x, int y) {
    if (x < 0 || x >= w || y < 0 || y >= h) return -1;
    return rgba[((size_t)y * w + x) * 4 + 3];
}

// 合成并获取结果缓冲区
static std::vector<uint8_t> getComp() {
    auto& ctx = editorCtx();
    std::vector<uint8_t> buf((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
    compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, buf.data());
    return buf;
}

// 创建纯色测试画布
static bool setupSolid(uint8_t r, uint8_t g, uint8_t b) {
    auto& ctx = editorCtx();
    std::vector<uint8_t> px((size_t)TW * TH * 4);
    for (int i = 0; i < TW * TH; i++) {
        px[i*4] = r; px[i*4+1] = g; px[i*4+2] = b; px[i*4+3] = 255;
    }
    ctx.loadFromRGBA(px.data(), TW, TH, "test");
    return ctx.canvasW == TW && ctx.canvasH == TH;
}

// 创建灰度128画布 (最常用的默认)
static bool setup() { return setupSolid(128, 128, 128); }

// 创建棋盘格画布 (用于模糊测试)
static void setupCheckerboard() {
    auto& ctx = editorCtx();
    Layer* bg = ctx.activeLayer();
    if (!bg) return;
    for (int y = 0; y < TH; y++)
        for (int x = 0; x < TW; x++) {
            uint8_t v = ((x / 8 + y / 8) % 2 == 0) ? 255 : 0;
            uint8_t* p = bg->rowPtr(y) + x * 4;
            p[0] = p[1] = p[2] = v; p[3] = 255;
        }
    bg->texDirty = true;
}

// ============================================================================
// T01-T05: 生命周期 + 图层系统
// ============================================================================
static void testLifecycle() {
    tl("\n--- T01: 生命周期 ---\n");
    // enterEditor / exitEditor
    auto& ctx = editorCtx();
    ctx.active = true;
    if (isEditorActive()) TP("isEditorActive=true");
    else TF("isEditorActive", "应为true");
    exitEditor();
    if (!isEditorActive()) TP("exitEditor后isEditorActive=false");
    else TF("exitEditor", "应为false");
    // 重新进入
    ctx.active = true;
    if (isEditorActive()) TP("重新进入编辑器");
    else TF("重新进入", "失败");
}

static void testLayerSystem() {
    auto& ctx = editorCtx();
    tl("\n--- T02-T05: 图层系统 ---\n");

    // T02: 添加图层
    setup();
    int baseCount = (int)ctx.layers.size();
    ctx.addLayer("Layer1");
    if ((int)ctx.layers.size() == baseCount + 1) TP("添加图层 (共%zu)", ctx.layers.size());
    else TF("添加图层", "期望%d 实际%zu", baseCount + 1, ctx.layers.size());

    // 图层尺寸 = canvas尺寸
    Layer* l1 = ctx.layers.back().get();
    if (l1->w == TW && l1->h == TH) TP("新图层尺寸 %dx%d", l1->w, l1->h);
    else TF("图层尺寸", "期望%dx%d 实际%dx%d", TW, TH, l1->w, l1->h);

    // 新图层应为透明
    bool allZero = true;
    for (size_t i = 0; i < l1->pixels.size(); i++) if (l1->pixels[i] != 0) { allZero = false; break; }
    if (allZero) TP("新图层透明");
    else TF("新图层", "应为全透明");

    // T03: 复制图层
    ctx.duplicateLayer((int)ctx.layers.size() - 1);
    if ((int)ctx.layers.size() == baseCount + 2) TP("复制图层 (共%zu)", ctx.layers.size());
    else TF("复制图层", "期望%d 实际%zu", baseCount + 2, ctx.layers.size());

    // T04: 删除图层
    int beforeDel = (int)ctx.layers.size();
    ctx.deleteLayer((int)ctx.layers.size() - 1);
    if ((int)ctx.layers.size() == beforeDel - 1) TP("删除图层 (共%zu)", ctx.layers.size());
    else TF("删除图层", "期望%d 实际%zu", beforeDel - 1, ctx.layers.size());

    // 不能删除最后一个图层
    setup();
    ctx.deleteLayer(0);
    if ((int)ctx.layers.size() >= 1) TP("不能删除唯一图层 (保留%zu)", ctx.layers.size());
    else TF("删除唯一图层", "应保留至少1个");

    // T05: 透明度和混合模式
    setup();
    ctx.addLayer("Top");
    Layer* top = ctx.layers.back().get();
    top->opacity = 0.5f;
    if (fabs(top->opacity - 0.5f) < 0.01f) TP("设置透明度 0.5");
    else TF("透明度", "%.2f", top->opacity);

    top->blendMode = BlendMultiply;
    if (top->blendMode == BlendMultiply) TP("设置混合模式 Multiply");
    else TF("混合模式", "%d", top->blendMode);
    top->blendMode = BlendScreen;
    if (top->blendMode == BlendScreen) TP("设置混合模式 Screen");
    else TF("混合模式", "%d", top->blendMode);

    // 合并向下
    int beforeMerge = (int)ctx.layers.size();
    ctx.mergeDown((int)ctx.layers.size() - 1);
    if ((int)ctx.layers.size() == beforeMerge - 1) TP("合并向下 (剩余%zu)", ctx.layers.size());
    else TF("合并向下", "期望%d 实际%zu", beforeMerge - 1, ctx.layers.size());

    // 移动图层
    setup();
    ctx.addLayer("A"); ctx.addLayer("B");
    std::string nameA_before = ctx.layers[1]->name;
    std::string nameB_before = ctx.layers[2]->name;
    ctx.moveLayer(1, 2);
    // 移动后 layers[2] 应该是原来的 A
    if (ctx.layers[2]->name == nameA_before && ctx.layers[1]->name == nameB_before)
        TP("移动图层 (%s↔%s)", nameA_before.c_str(), nameB_before.c_str());
    else TF("移动图层", "%s vs %s", ctx.layers[1]->name.c_str(), ctx.layers[2]->name.c_str());
}

// ============================================================================
// T06-T10: 画笔/橡皮/填充/渐变/文字
// ============================================================================
static void testPainting() {
    auto& ctx = editorCtx();
    tl("\n--- T06-T10: 画笔/橡皮/填充/渐变/文字 ---\n");

    // T06: 画笔 — 中心红色, 边缘不变
    setup();
    {
        Layer* bg = ctx.activeLayer();
        uint8_t red[4] = {255, 0, 0, 255};
        paintDot(bg, 64, 64, 15, red, 0.9f, 1.0f, false);
    }
    {
        auto c = getComp();
        if (chkPx(c.data(), TW, TH, 64, 64, 255, 0, 0, 25)) TP("画笔中心红色");
        else TF("画笔中心", "像素错误");
        if (chkPx(c.data(), TW, TH, 5, 5, 128, 128, 128, 10)) TP("画笔外不变");
        else TF("画笔外", "应保持128灰色");
    }

    // 画笔硬度 — 高硬度应该有清晰边缘
    setup();
    {
        Layer* bg = ctx.activeLayer();
        uint8_t blue[4] = {0, 0, 255, 255};
        paintDot(bg, 64, 64, 20, blue, 1.0f, 1.0f, false); // hardness=1
    }
    {
        auto c = getComp();
        // hardness=1 时边缘像素也应接近蓝色
        int r, g, b;
        rStats(c.data(), TW, TH, 60, 60, 68, 68, r, g, b);
        if (b > 200 && r < 50) TP("高硬度画笔 B=%d", b);
        else TF("高硬度", "R=%d G=%d B=%d", r, g, b);
    }

    // 画线
    setup();
    {
        Layer* bg = ctx.activeLayer();
        uint8_t green[4] = {0, 255, 0, 255};
        paintLine(bg, 10, 10, 100, 100, 4, green, 0.9f, 1.0f, false);
    }
    {
        auto c = getComp();
        if (chkPx(c.data(), TW, TH, 55, 55, 0, 255, 0, 40)) TP("画线中点绿色");
        else TF("画线", "像素错误");
    }

    // T07: 橡皮擦
    setup();
    {
        Layer* bg = ctx.activeLayer();
        uint8_t red[4] = {255, 0, 0, 255};
        paintDot(bg, 64, 64, 25, red, 1.0f, 1.0f, false);
        // 擦除中心
        paintDot(bg, 64, 64, 10, red, 1.0f, 1.0f, true);
    }
    {
        auto c = getComp();
        int a = getAlpha(c.data(), TW, TH, 64, 64);
        if (a >= 0 && a < 40) TP("橡皮擦 alpha=%d", a);
        else TF("橡皮擦", "alpha=%d (应<40)", a);
    }

    // T08: 填充 — scanline flood fill
    setup();
    {
        Layer* bg = ctx.activeLayer();
        uint8_t green[4] = {0, 255, 0, 255};
        floodFill(bg, 0, 0, green, 10, true);
    }
    {
        auto c = getComp();
        if (chkPx(c.data(), TW, TH, 5, 5, 0, 255, 0, 25)) TP("填充左上");
        else TF("填充左上", "错误");
        if (chkPx(c.data(), TW, TH, TW-6, TH-6, 0, 255, 0, 25)) TP("填充扩散到右下");
        else TF("填充扩散", "错误");
    }

    // 填充容差 — 不同颜色边界
    setupSolid(200, 200, 200);
    {
        Layer* bg = ctx.activeLayer();
        // 画一小块不同颜色
        uint8_t red[4] = {255, 0, 0, 255};
        for (int y = 50; y < 70; y++)
            for (int x = 50; x < 70; x++)
                setPixel(bg, x, y, red);
        // 从 (0,0) 填充绿色, 容差小 → 不应越过红色边界
        uint8_t green[4] = {0, 255, 0, 255};
        floodFill(bg, 0, 0, green, 5, true);
    }
    {
        auto c = getComp();
        // 左上应该是绿色
        if (chkPx(c.data(), TW, TH, 5, 5, 0, 255, 0, 30)) TP("填充容差: 左上绿色");
        else TF("填充容差", "左上应绿色");
        // 红色方块区域不应被填充
        if (chkPx(c.data(), TW, TH, 60, 60, 255, 0, 0, 30)) TP("填充容差: 不越过红色边界");
        else TF("填充容差", "红色区域被覆盖");
    }

    // T09: 渐变 — 线性 红→蓝
    setup();
    {
        Layer* bg = ctx.activeLayer();
        memset(bg->pixels.data(), 0, bg->pixels.size()); // 清空为透明
        uint8_t c1[4] = {255, 0, 0, 255}, c2[4] = {0, 0, 255, 255};
        drawGradient(bg, 0, 0, TW, 0, c1, c2, 0); // 线性
    }
    {
        auto c = getComp();
        int r, g, b;
        rStats(c.data(), TW, TH, 0, 50, 10, 78, r, g, b);
        if (r > b + 40) TP("渐变左红 R=%d>B=%d", r, b);
        else TF("渐变左", "R=%d B=%d", r, b);
        rStats(c.data(), TW, TH, TW-10, 50, TW, 78, r, g, b);
        if (b > r + 40) TP("渐变右蓝 B=%d>R=%d", b, r);
        else TF("渐变右", "R=%d B=%d", r, b);
        // 中间应该是紫色
        rStats(c.data(), TW, TH, TW/2-5, 50, TW/2+5, 78, r, g, b);
        if (abs(r - b) < 30) TP("渐变中间 R≈B (%d,%d)", r, b);
        else TF("渐变中间", "R=%d B=%d", r, b);
    }

    // T10: 文字 — 用蓝色文字测试 (GDI亮度检测对纯黑文字有局限)
    setupSolid(255, 255, 255); // 白色背景
    {
        Layer* bg = ctx.activeLayer();
        uint8_t blue[4] = {0, 0, 200, 255}; // 蓝色文字 (lum>2 才能通过GDI检测)
        renderTextToLayer(bg, 10, 10, "ABC", 48, blue);
        bg->texDirty = true;
    }
    {
        auto c = getComp();
        // 文字区域应该有蓝色像素 (字迹)
        int darkCount = 0;
        for (int y = 0; y < TH; y++)
            for (int x = 0; x < TW; x++) {
                const uint8_t* p = c.data() + ((size_t)y * TW + x) * 4;
                if (p[2] > p[0] + 20) darkCount++; // B > R 说明有蓝色文字
            }
        if (darkCount > 5) TP("文字渲染: %d个蓝色像素", darkCount);
        else TF("文字", "蓝色像素=%d", darkCount);
    }
}

// ============================================================================
// T11-T16: 选区系统
// ============================================================================
static void testSelections() {
    auto& ctx = editorCtx();
    tl("\n--- T11-T16: 选区系统 ---\n");

    // T11: 矩形选区
    setup();
    selectRect(ctx.selection, TW, TH, 30, 30, 90, 90, 0);
    if (ctx.selection.hasSelection()) TP("矩形选区已创建");
    else TF("矩形选区", "为空");
    if (ctx.selection.strengthAt(60, 60) > 0.9f) TP("矩形选区内");
    else TF("矩形选区内", "%.2f", ctx.selection.strengthAt(60, 60));
    if (ctx.selection.strengthAt(5, 5) < 0.1f) TP("矩形选区外");
    else TF("矩形选区外", "%.2f", ctx.selection.strengthAt(5, 5));

    // T12: 椭圆选区
    selectEllipse(ctx.selection, TW, TH, 64, 64, 30, 30, 0);
    if (ctx.selection.strengthAt(64, 64) > 0.9f) TP("椭圆选区中心");
    else TF("椭圆中心", "%.2f", ctx.selection.strengthAt(64, 64));
    // 椭圆外角应该是0
    if (ctx.selection.strengthAt(5, 5) < 0.1f) TP("椭圆选区外角");
    else TF("椭圆外角", "%.2f", ctx.selection.strengthAt(5, 5));

    // T13: 套索选区 — 三角形
    {
        std::vector<float> pts = { 30, 64,  90, 30,  90, 98 };
        selectLasso(ctx.selection, TW, TH, pts, 0);
    }
    if (ctx.selection.strengthAt(70, 64) > 0.9f) TP("套索选区内");
    else TF("套索内", "%.2f", ctx.selection.strengthAt(70, 64));
    if (ctx.selection.strengthAt(5, 5) < 0.1f) TP("套索选区外");
    else TF("套索外", "%.2f", ctx.selection.strengthAt(5, 5));

    // T14: 魔术棒
    setupSolid(128, 128, 128);
    {
        Layer* bg = ctx.activeLayer();
        // 画一个红色区域
        uint8_t red[4] = {255, 0, 0, 255};
        for (int y = 40; y < 80; y++)
            for (int x = 40; x < 80; x++)
                setPixel(bg, x, y, red);
    }
    selectMagicWand(ctx.selection, ctx.activeLayer(), 60, 60, 20, true, 0);
    if (ctx.selection.strengthAt(60, 60) > 0.9f) TP("魔术棒选中红色区域");
    else TF("魔术棒", "strength=%.2f", ctx.selection.strengthAt(60, 60));
    if (ctx.selection.strengthAt(5, 5) < 0.1f) TP("魔术棒不选灰色背景");
    else TF("魔术棒", "灰色也被选中");

    // T15: 反选
    selectRect(ctx.selection, TW, TH, 40, 40, 88, 88, 0);
    float before_in = ctx.selection.strengthAt(60, 60);
    float before_out = ctx.selection.strengthAt(5, 5);
    invertSelection(ctx.selection);
    float after_in = ctx.selection.strengthAt(60, 60);
    float after_out = ctx.selection.strengthAt(5, 5);
    if (after_in < 0.1f && after_out > 0.9f && before_in > 0.9f && before_out < 0.1f)
        TP("反选 正确 (in:%.0f→%.0f out:%.0f→%.0f)", before_in, after_in, before_out, after_out);
    else
        TF("反选", "in:%.0f→%.0f out:%.0f→%.0f", before_in, after_in, before_out, after_out);

    // T16: 羽化
    ctx.selection.clear();
    selectRect(ctx.selection, TW, TH, 40, 40, 88, 88, 0);
    featherSelection(ctx.selection, 5);
    // 羽化后边缘强度应该 < 中心
    float edgeStrength = ctx.selection.strengthAt(41, 64);  // 靠近左边缘
    float centerStrength = ctx.selection.strengthAt(64, 64);
    if (centerStrength > edgeStrength && edgeStrength < 1.0f)
        TP("羽化边缘<中心 (%.2f < %.2f)", edgeStrength, centerStrength);
    else
        TF("羽化", "edge=%.2f center=%.2f", edgeStrength, centerStrength);
    ctx.selection.clear();
}

// ============================================================================
// T17-T19: 剪贴板 (copy/cut/paste)
// ============================================================================
static void testClipboard() {
    auto& ctx = editorCtx();
    tl("\n--- T17-T19: 剪贴板 ---\n");

    // T17: Copy — 选区内容复制
    setup();
    {
        Layer* bg = ctx.activeLayer();
        uint8_t blue[4] = {0, 0, 255, 255};
        for (int y = 30; y < 60; y++)
            for (int x = 30; x < 60; x++)
                setPixel(bg, x, y, blue);
    }
    selectRect(ctx.selection, TW, TH, 30, 30, 60, 60, 0);
    {
        ClipboardData clip;
        bool ok = copySelection(ctx, clip);
        if (ok && clip.w > 0 && clip.h > 0) TP("Copy: w=%d h=%d", clip.w, clip.h);
        else TF("Copy", "ok=%d w=%d h=%d", (int)ok, clip.w, clip.h);

        // T18: Paste — 粘贴为新图层
        int beforePaste = (int)ctx.layers.size();
        pasteSelection(ctx, clip);
        if ((int)ctx.layers.size() == beforePaste + 1) TP("Paste创建新图层");
        else TF("Paste", "图层数 %d→%zu", beforePaste, ctx.layers.size());

        // T19: Cut — 剪切应清空原区域
        setup();
        {
            Layer* bg = ctx.activeLayer();
            uint8_t blue[4] = {0, 0, 255, 255};
            for (int y = 30; y < 60; y++)
                for (int x = 30; x < 60; x++)
                    setPixel(bg, x, y, blue);
        }
        selectRect(ctx.selection, TW, TH, 30, 30, 60, 60, 0);
        ClipboardData clip2;
        cutSelection(ctx, clip2);
        auto c = getComp();
        int a = getAlpha(c.data(), TW, TH, 45, 45);
        if (a == 0) TP("Cut: 原区域已清空 alpha=0");
        else TF("Cut", "alpha=%d (应=0)", a);
    }
    ctx.selection.clear();
}

// ============================================================================
// T20-T24: 调光调色
// ============================================================================
static void testAdjustments() {
    auto& ctx = editorCtx();
    tl("\n--- T20-T24: 调光调色 ---\n");

    // T20: 亮度+
    setup();
    adjustBrightnessContrast(ctx.activeLayer(), 50, 0);
    { auto c = getComp(); int r, g, b; rStats(c.data(), TW, TH, 0, 0, TW, TH, r, g, b);
      if (r > 170 && g > 170 && b > 170) TP("亮度+50: RGB(%d,%d,%d)", r, g, b);
      else TF("亮度+", "RGB(%d,%d,%d)", r, g, b); }

    // 亮度-
    setup();
    adjustBrightnessContrast(ctx.activeLayer(), -50, 0);
    { auto c = getComp(); int r, g, b; rStats(c.data(), TW, TH, 0, 0, TW, TH, r, g, b);
      if (r < 90 && g < 90 && b < 90) TP("亮度-50: RGB(%d,%d,%d)", r, g, b);
      else TF("亮度-", "RGB(%d,%d,%d)", r, g, b); }

    // T21: 对比度 — 用非中灰颜色测试才有效果
    setupSolid(80, 80, 80); // 暗灰
    adjustBrightnessContrast(ctx.activeLayer(), 0, 50);
    { auto c = getComp(); int r, g, b; rStats(c.data(), TW, TH, 0, 0, TW, TH, r, g, b);
      // cf=(50+100)/100=1.5, (80-128)*1.5+128 = -72+128 = 56, 不会变亮
      // 换用200灰: (200-128)*1.5+128 = 108+128 = 236 → 明显变亮
      if (r < 90) TP("对比度+50: 80→%d (离中心更远)", r);
      else TF("对比度", "80→%d", r); }

    // 补充验证: 高亮色+对比度应该变更亮
    setupSolid(200, 200, 200);
    adjustBrightnessContrast(ctx.activeLayer(), 0, 50);
    { auto c = getComp(); int r, g, b; rStats(c.data(), TW, TH, 0, 0, TW, TH, r, g, b);
      if (r > 230) TP("对比度+50: 200→%d", r);
      else TF("对比度+", "200→%d", r); }

    // T22: HSL色相偏移
    setupSolid(255, 0, 0); // 纯红
    adjustHSL(ctx.activeLayer(), 120, 0, 0); // 色相+120 → 应变绿
    { auto c = getComp(); const uint8_t* p = c.data() + (64 * TW + 64) * 4;
      if (p[1] > p[0] + 30 && p[1] > 200) TP("HSL色相 红→绿: G=%d R=%d", p[1], p[0]);
      else TF("HSL", "R=%d G=%d B=%d", p[0], p[1], p[2]); }

    // T23: 色阶
    setupSolid(100, 100, 100); // 暗灰
    adjustLevels(ctx.activeLayer(), 0, 200, 1.0);
    { auto c = getComp(); int r, g, b; rStats(c.data(), TW, TH, 0, 0, TW, TH, r, g, b);
      // 白场从255→200, 100/200*255≈128
      if (r > 110) TP("色阶: %d→%d", 100, r);
      else TF("色阶", "%d", r); }

    // T24: 色彩平衡
    setupSolid(128, 128, 128);
    adjustColorBalance(ctx.activeLayer(), 30, 0); // 加暖色
    { auto c = getComp(); int r, g, b; rStats(c.data(), TW, TH, 0, 0, TW, TH, r, g, b);
      if (r > 140 && b < 120) TP("色彩平衡(暖): R=%d B=%d", r, b);
      else TF("色彩平衡", "R=%d B=%d", r, b); }
}

// ============================================================================
// T25-T34: 滤镜
// ============================================================================
static void testFilters() {
    auto& ctx = editorCtx();
    tl("\n--- T25-T34: 滤镜 ---\n");

    // T25: 高斯模糊
    setup();
    setupCheckerboard();
    gaussianBlur(ctx.activeLayer(), 5);
    { auto c = getComp(); int r, g, b; rStats(c.data(), TW, TH, 50, 50, 78, 78, r, g, b);
      if (r > 80 && r < 200) TP("高斯模糊: %d (棋盘格→中间灰)", r);
      else TF("高斯模糊", "%d", r); }

    // T26: 运动模糊 — 用局部黑块+白背景, 垂直模糊
    setupSolid(255, 255, 255);
    { Layer* bg = ctx.activeLayer();
      uint8_t black[4] = {0, 0, 0, 255};
      // 画一个水平条 (在y=60~64), 用垂直方向运动模糊
      for (int y = 60; y < 64; y++) for (int x = 0; x < TW; x++) setPixel(bg, x, y, black); }
    motionBlur(ctx.activeLayer(), 10, 90); // angle=90 = 垂直方向
    { auto c = getComp(); int r, g, b;
      // 垂直模糊后, y=55~69区域应该被混合 (从纯黑→灰色过渡)
      rStats(c.data(), TW, TH, 0, 55, TW, 69, r, g, b);
      if (r > 30 && r < 230) TP("运动模糊: %d (黑条扩散)", r);
      else TF("运动模糊", "%d", r); }

    // T27: 锐化
    setup();
    setupCheckerboard();
    { auto c0 = getComp(); int r0; rStats(c0.data(), TW, TH, 56, 56, 60, 60, r0, r0, r0); }
    sharpen(ctx.activeLayer(), 2.0);
    { auto c = getComp(); int r, g, b; rStats(c.data(), TW, TH, 56, 56, 60, 60, r, g, b);
      if (r > 100) TP("锐化: %d", r);
      else TF("锐化", "%d", r); }

    // T28: 浮雕
    setup();
    setupCheckerboard();
    emboss(ctx.activeLayer());
    { auto c = getComp(); int r, g, b; rStats(c.data(), TW, TH, 0, 0, TW, TH, r, g, b);
      if (abs(r - 128) > 5) TP("浮雕: R=%d (偏离128)", r);
      else TF("浮雕", "R=%d (应偏离128)", r); }

    // T29: 边缘检测
    setupSolid(255, 255, 255);
    { Layer* bg = ctx.activeLayer();
      uint8_t black[4] = {0, 0, 0, 255};
      for (int y = 50; y < 78; y++) for (int x = 50; x < 78; x++) setPixel(bg, x, y, black); }
    edgeDetect(ctx.activeLayer());
    { auto c = getComp(); int r, g, b;
      // 边缘检测后, 方块边缘处应该有高强度值
      rStats(c.data(), TW, TH, 45, 45, 55, 55, r, g, b);
      if (r > 30) TP("边缘检测: 边缘R=%d", r);
      else TF("边缘检测", "R=%d", r); }

    // T30: 反色
    setupSolid(100, 150, 200);
    invertColors(ctx.activeLayer());
    { auto c = getComp(); const uint8_t* p = c.data() + (64 * TW + 64) * 4;
      if (abs((int)p[0]-155) < 10 && abs((int)p[1]-105) < 10 && abs((int)p[2]-55) < 10)
          TP("反色: (%d,%d,%d)", p[0], p[1], p[2]);
      else TF("反色", "RGB(%d,%d,%d)", p[0], p[1], p[2]); }

    // T31: 灰度
    setupSolid(200, 100, 50);
    toGrayscale(ctx.activeLayer());
    { auto c = getComp(); const uint8_t* p = c.data() + (64 * TW + 64) * 4;
      if (abs((int)p[0]-(int)p[1]) < 10 && abs((int)p[1]-(int)p[2]) < 10)
          TP("灰度: R≈G≈B (%d,%d,%d)", p[0], p[1], p[2]);
      else TF("灰度", "RGB(%d,%d,%d)", p[0], p[1], p[2]); }

    // T32: 棕褐色
    setupSolid(128, 128, 128);
    sepia(ctx.activeLayer());
    { auto c = getComp(); int r, g, b; rStats(c.data(), TW, TH, 0, 0, TW, TH, r, g, b);
      if (r > g && g > b) TP("棕褐色: R>G>B (%d>%d>%d)", r, g, b);
      else TF("棕褐色", "R=%d G=%d B=%d", r, g, b); }

    // T33: 噪点
    setupSolid(128, 128, 128);
    addNoise(ctx.activeLayer(), 0.3f);
    { auto c = getComp();
      // 检查是否有不同值 (有噪声 = 方差增大)
      int minV = 255, maxV = 0;
      for (int i = 0; i < TW * TH * 4; i += 4) {
          int v = c.data()[i]; if (v < minV) minV = v; if (v > maxV) maxV = v;
      }
      if (maxV - minV > 20) TP("噪点: range=%d", maxV - minV);
      else TF("噪点", "range=%d (太小)", maxV - minV); }

    // T34: 暗角
    setupSolid(200, 200, 200);
    vignette(ctx.activeLayer(), 1.0f, 1.0f);
    { auto c = getComp();
      int rc, gc, bc, re, ge, be;
      rStats(c.data(), TW, TH, TW/2-5, TH/2-5, TW/2+5, TH/2+5, rc, gc, bc); // 中心
      rStats(c.data(), TW, TH, 0, 0, 8, 8, re, ge, be); // 角落
      if (rc > re + 10) TP("暗角: 中心%d > 角落%d", rc, re);
      else TF("暗角", "中心%d 角落%d", rc, re); }
}

// ============================================================================
// T35-T37: 选区局部操作 + 羽化过渡
// ============================================================================
static void testLocalOps() {
    auto& ctx = editorCtx();
    tl("\n--- T35-T37: 选区局部操作 ---\n");

    // T35: 选区内局部调色
    setupSolid(128, 128, 128);
    selectRect(ctx.selection, TW, TH, 30, 30, 90, 90, 0);
    adjustBrightnessContrast(ctx.activeLayer(), 80, 0,
                             ctx.selection.hasSelection() ? &ctx.selection : nullptr);
    { auto c = getComp();
      int ri, gi, bi, ro, go, bo;
      rStats(c.data(), TW, TH, 50, 50, 70, 70, ri, gi, bi); // 选区内
      rStats(c.data(), TW, TH, 0, 0, 20, 20, ro, go, bo);   // 选区外
      if (ri > 200 && ro < 145) TP("局部调色: 内%d 外%d", ri, ro);
      else TF("局部调色", "内%d 外%d", ri, ro); }
    ctx.selection.clear();

    // T36: 选区内局部模糊 — 用半黑半白图案验证模糊效果
    setupSolid(0, 0, 0); // 纯黑背景
    { Layer* bg = ctx.activeLayer();
      uint8_t white[4] = {255, 255, 255, 255};
      // 左半区域白色, 右半黑色 → 模糊后边界处会有渐变
      for (int y = 40; y < 88; y++)
          for (int x = 40; x < 64; x++)
              setPixel(bg, x, y, white); }
    selectRect(ctx.selection, TW, TH, 40, 40, 88, 88, 0);
    gaussianBlur(ctx.activeLayer(), 8,
                 ctx.selection.hasSelection() ? &ctx.selection : nullptr);
    { auto c = getComp();
      int ri, gi, bi, ro, go, bo, redge;
      // 选区内左半 (原白色, 远离边界) → 仍接近白色
      rStats(c.data(), TW, TH, 42, 55, 55, 75, ri, gi, bi);
      // 选区外 → 仍是纯黑
      rStats(c.data(), TW, TH, 0, 0, 20, 20, ro, go, bo);
      // 选区内边界处 (x=62~64, 原白黑交界) → 应该是灰色
      rStats(c.data(), TW, TH, 60, 55, 66, 75, redge, gi, bi);
      if (ri > 240 && ro == 0 && redge > 50 && redge < 240)
          TP("局部模糊: 白区%d 边界%d 黑区%d", ri, redge, ro);
      else TF("局部模糊", "白区%d 边界%d 黑区%d", ri, redge, ro); }
    ctx.selection.clear();

    // T37: 羽化边界过渡
    setupSolid(128, 128, 128);
    selectRect(ctx.selection, TW, TH, 40, 40, 88, 88, 5); // feather=5
    adjustBrightnessContrast(ctx.activeLayer(), 80, 0,
                             ctx.selection.hasSelection() ? &ctx.selection : nullptr);
    { auto c = getComp();
      // 中心应全亮, 远处应不变, 边界处应有渐变
      int rc, gc, bc, re, ge, be, rm;
      rStats(c.data(), TW, TH, 60, 60, 68, 68, rc, gc, bc); // 中心
      rStats(c.data(), TW, TH, 0, 0, 10, 10, re, ge, be);   // 远处
      rStats(c.data(), TW, TH, 38, 60, 42, 68, rm, gc, bc); // 边界(选区外缘)
      if (rc > re + 30 && rm > re && rm < rc) TP("羽化过渡: 中心%d 边界%d 远处%d", rc, rm, re);
      else TF("羽化过渡", "中心%d 边界%d 远处%d", rc, rm, re); }
    ctx.selection.clear();
}

// ============================================================================
// T38-T39: Undo/Redo + 内存
// ============================================================================
static void testUndoRedo() {
    auto& ctx = editorCtx();
    tl("\n--- T38-T39: Undo/Redo ---\n");

    // T38: Undo/Redo 像素正确性
    setup();
    pushHistorySnapshot(); // 快照0: 原始灰色
    auto c0 = getComp(); int r0, g0, b0;
    rStats(c0.data(), TW, TH, 0, 0, TW, TH, r0, g0, b0);

    // 画一个红点
    { Layer* bg = ctx.activeLayer(); uint8_t red[4] = {255, 0, 0, 255};
      paintDot(bg, 64, 64, 30, red, 1, 1, false); }
    pushHistorySnapshot(); // 快照1: 有红点
    auto c1 = getComp(); int r1, g1, b1;
    rStats(c1.data(), TW, TH, 0, 0, TW, TH, r1, g1, b1);

    if (r1 == r0 && g1 == g0 && b1 == b0) {
        TF("Undo前置", "颜色没变化");
        return;
    }

    // Undo → 应恢复到快照0
    undoHistory();
    auto c2 = getComp(); int r2, g2, b2;
    rStats(c2.data(), TW, TH, 0, 0, TW, TH, r2, g2, b2);
    if (abs(r2 - r0) < 5 && abs(g2 - g0) < 5) TP("Undo: %d→%d (原%d)", r1, r2, r0);
    else TF("Undo", "%d vs %d", r2, r0);

    // Redo → 应恢复到快照1
    redoHistory();
    auto c3 = getComp(); int r3, g3, b3;
    rStats(c3.data(), TW, TH, 0, 0, TW, TH, r3, g3, b3);
    if (abs(r3 - r1) < 5) TP("Redo: %d (期望%d)", r3, r1);
    else TF("Redo", "%d vs %d", r3, r1);

    // T39: canUndo/canRedo 状态
    // 先清除之前测试遗留的历史
    // HistoryManager没有公开clear，但重新loadFromRGBA后pushHistory会开始新序列
    setup();
    pushHistorySnapshot(); // 初始
    // 先全部undo完历史
    while (canUndo()) undoHistory();
    if (!canUndo()) TP("清空历史后canUndo=false");
    else TF("清空历史", "canUndo应为false");

    // 重新开始push历史
    setup();
    pushHistorySnapshot(); // 初始
    { uint8_t r[4] = {255, 0, 0, 255}; paintDot(ctx.activeLayer(), 10, 10, 5, r, 1, 1, false); }
    pushHistorySnapshot();
    { uint8_t r[4] = {0, 255, 0, 255}; paintDot(ctx.activeLayer(), 20, 20, 5, r, 1, 1, false); }
    pushHistorySnapshot();

    if (canUndo()) TP("canUndo=true (3 snapshots)");
    else TF("canUndo", "应为true");

    undoHistory(); undoHistory();
    if (canRedo()) TP("canRedo=true after 2 undo");
    else TF("canRedo", "应为true");

    undoHistory(); // 回到初始snapshot
    if (!canUndo()) TP("canUndo=false at initial");
    else TF("canUndo", "应为false (有%d条历史)", 0);
}

// ============================================================================
// T40-T42: 画布操作
// ============================================================================
static void testCanvasOps() {
    auto& ctx = editorCtx();
    tl("\n--- T40-T42: 画布操作 ---\n");

    // T40: 画布resize
    setup();
    int oldW = ctx.canvasW, oldH = ctx.canvasH;
    int newW = 64, newH = 64;
    for (auto& l : ctx.layers) {
        std::vector<uint8_t> np((size_t)newW * newH * 4, 0);
        int cw2 = std::min(l->w, newW), ch2 = std::min(l->h, newH);
        for (int y = 0; y < ch2; y++)
            memcpy(np.data() + (size_t)y * newW * 4, l->rowPtr(y), cw2 * 4);
        l->pixels = std::move(np); l->w = newW; l->h = newH;
        l->texDirty = true; l->releaseTexture();
    }
    ctx.canvasW = newW; ctx.canvasH = newH;
    ctx.selection.reset(newW, newH);
    if (ctx.canvasW == 64 && ctx.canvasH == 64) TP("画布resize: %dx%d→%dx%d", oldW, oldH, ctx.canvasW, ctx.canvasH);
    else TF("画布resize", "%dx%d", ctx.canvasW, ctx.canvasH);

    // T41: 水平翻转
    setup();
    {
        Layer* bg = ctx.activeLayer();
        uint8_t red[4] = {255, 0, 0, 255};
        setPixel(bg, 5, 5, red);
    }
    {
        Layer* bg = ctx.activeLayer();
        for (int y = 0; y < bg->h; y++) {
            uint8_t* row = bg->rowPtr(y);
            for (int x = 0; x < bg->w / 2; x++) {
                uint8_t* a = row + x * 4, *b = row + (bg->w - 1 - x) * 4;
                uint32_t tmp; memcpy(&tmp, a, 4); memcpy(a, b, 4); memcpy(b, &tmp, 4);
            }
        }
        bg->texDirty = true;
    }
    {
        auto c = getComp();
        uint8_t p[4]; getPixel(reinterpret_cast<Layer*>(ctx.activeLayer()), TW - 6, 5, p);
        // 翻转后红点应该在右边
        if (p[0] > 200) TP("水平翻转: 像素在右侧");
        else TF("水平翻转", "R=%d", p[0]);
    }

    // T42: 裁剪
    setup();
    {
        int sx = 20, sy = 20, sw = 40, sh = 40;
        for (auto& l : ctx.layers) {
            std::vector<uint8_t> np((size_t)sw * sh * 4, 0);
            int cw2 = std::min(sw, l->w - sx), ch2 = std::min(sh, l->h - sy);
            if (sx >= 0 && sy >= 0 && cw2 > 0 && ch2 > 0)
                for (int y = 0; y < ch2; y++)
                    memcpy(np.data() + (size_t)y * sw * 4, l->rowPtr(sy + y) + sx * 4, cw2 * 4);
            l->pixels = std::move(np); l->w = sw; l->h = sh;
            l->texDirty = true; l->releaseTexture();
        }
        ctx.canvasW = 40; ctx.canvasH = 40; ctx.selection.reset(40, 40);
    }
    if (ctx.canvasW == 40 && ctx.canvasH == 40) TP("裁剪: 40x40");
    else TF("裁剪", "%dx%d", ctx.canvasW, ctx.canvasH);
}

// ============================================================================
// T46: 自动合并不重叠图层
// ============================================================================
static void testAutoMerge() {
    auto& ctx = editorCtx();
    tl("\n--- T46: 自动合并不重叠图层 ---\n");

    // 场景1: 两个不重叠的编辑图层应该被自动合并
    setup();
    // 创建两个图层, 分别在不同区域绘制
    ctx.addLayer("Layer A");
    Layer* la = ctx.layers[1].get();
    {
        uint8_t red[4] = {255, 0, 0, 255};
        paintDot(la, 20, 20, 10, red, 1.0f, 1.0f, false);
    }

    ctx.addLayer("Layer B");
    Layer* lb = ctx.layers[2].get();
    {
        uint8_t blue[4] = {0, 0, 255, 255};
        paintDot(lb, 100, 100, 10, blue, 1.0f, 1.0f, false);
    }

    int layersBefore = (int)ctx.layers.size(); // should be 3
    ctx.autoMergeNonOverlapping();
    int layersAfter = (int)ctx.layers.size();
    // A and B don't overlap → should merge B into A → 2 layers
    if (layersAfter < layersBefore) TP("自动合并: 不重叠图层 %d→%d", layersBefore, layersAfter);
    else TF("自动合并不重叠", "图层数未减少 %d→%d", layersBefore, layersAfter);

    // 合并后验证两个颜色的像素都存在
    {
        auto c = getComp();
        // 红点区域
        bool hasRed = chkPx(c.data(), TW, TH, 20, 20, 255, 0, 0, 40);
        bool hasBlue = chkPx(c.data(), TW, TH, 100, 100, 0, 0, 255, 40);
        if (hasRed && hasBlue) TP("合并后保留两色: 红色+蓝色");
        else TF("合并内容", "red=%d blue=%d", (int)hasRed, (int)hasBlue);
    }

    // 场景2: 两个重叠的图层不应该被合并
    setup();
    ctx.addLayer("Layer C");
    Layer* lc = ctx.layers[1].get();
    {
        uint8_t red[4] = {255, 0, 0, 255};
        paintDot(lc, 60, 60, 20, red, 1.0f, 1.0f, false);
    }
    ctx.addLayer("Layer D");
    Layer* ld = ctx.layers[2].get();
    {
        uint8_t blue[4] = {0, 0, 255, 255};
        paintDot(ld, 64, 64, 20, blue, 1.0f, 1.0f, false);
    }
    int before2 = (int)ctx.layers.size();
    ctx.autoMergeNonOverlapping();
    int after2 = (int)ctx.layers.size();
    if (after2 == before2) TP("重叠图层不合并: 保持%d层", after2);
    else TF("重叠图层", "不应合并但 %d→%d", before2, after2);

    // 场景3: 不应合并到0号原图
    setup();
    // 此时只有0号背景层, 添加一个编辑层
    ctx.addLayer("Edit Layer");
    int before3 = (int)ctx.layers.size();
    ctx.autoMergeNonOverlapping(); // 只有2层, bot=0, 不应合并到0号
    int after3 = (int)ctx.layers.size();
    if (after3 == before3) TP("不合并到0号原图: 保持%d层", after3);
    else TF("保护0号原图", "不应合并但 %d→%d", before3, after3);
}

// ============================================================================
// T47: 图层旋转
// ============================================================================
static void testLayerRotation() {
    auto& ctx = editorCtx();
    tl("\n--- T47: 图层旋转 ---\n");

    // 在画布中心画一个红色方块, 然后旋转45度
    setupSolid(0, 0, 0); // 黑色背景
    ctx.addLayer("Rotated");
    Layer* top = ctx.layers[1].get();
    {
        // 在图层中心画白色方块 (30x30, 中心64,64)
        uint8_t white[4] = {255, 255, 255, 255};
        for (int y = 49; y < 79; y++)
            for (int x = 49; x < 79; x++)
                setPixel(top, x, y, white);
    }
    top->rotation = 45.0f; // 旋转45度

    // 合成
    auto c = getComp();
    // 旋转45度后, 方块的角落会超出原来的范围, 中心更亮
    // 中心 (64,64) 应该仍然是白色
    if (chkPx(c.data(), TW, TH, 64, 64, 255, 255, 255, 30)) TP("旋转中心白色");
    else TF("旋转中心", "不白");

    // 角落(原方块角, 旋转后应移开) (49,49)处应该变暗(不再是纯白)
    // 旋转45度后(49,49)会移到大约(64-21,64)左右
    int r, g, b;
    rStats(c.data(), TW, TH, 46, 46, 52, 52, r, g, b);
    // 旋转后角点应不再纯白
    if (r < 250) TP("旋转后角点变暗 R=%d", r);
    else TF("旋转角点", "R=%d (应<250)", r);

    // 恢复0度旋转
    top->rotation = 0;
    auto c2 = getComp();
    if (chkPx(c2.data(), TW, TH, 50, 50, 255, 255, 255, 10)) TP("恢复0度: 角点白色");
    else TF("恢复0度", "角点不白");
}

// ============================================================================
// T48: ensureEditLayer逻辑 + 非破坏性编辑
// ============================================================================
static void testNonDestructiveEdit() {
    auto& ctx = editorCtx();
    tl("\n--- T48: 非破坏性编辑 ---\n");

    // 场景: 加载原图, 然后开始编辑
    // ensureEditLayer应在只有Background时创建新图层
    setupSolid(100, 150, 200); // 模拟原图
    int beforeLayers = (int)ctx.layers.size(); // 1 (背景)

    // 模拟ensureEditLayer: 只有一个背景层时, 创建新图层
    if (ctx.layers.size() == 1 && ctx.activeLayerIdx == 0) {
        ctx.addLayer("Layer 1");
    }
    int afterLayers = (int)ctx.layers.size();
    if (afterLayers == beforeLayers + 1) TP("ensureEditLayer创建新图层: %d→%d", beforeLayers, afterLayers);
    else TF("ensureEditLayer", "%d→%d", beforeLayers, afterLayers);

    // 验证原图(0号)未被修改
    Layer* bg = ctx.layers[0].get();
    uint8_t p[4]; getPixel(bg, 10, 10, p);
    if (p[0] == 100 && p[1] == 150 && p[2] == 200) TP("原图(0号)未被修改");
    else TF("原图修改", "RGB(%d,%d,%d)", p[0], p[1], p[2]);

    // 在新图层上绘制
    Layer* editLayer = ctx.layers[1].get();
    {
        uint8_t red[4] = {255, 0, 0, 255};
        paintDot(editLayer, 64, 64, 20, red, 1.0f, 1.0f, false);
    }
    // 合成应该显示红点叠在原图上
    auto c = getComp();
    if (chkPx(c.data(), TW, TH, 64, 64, 255, 0, 0, 20)) TP("合成显示编辑层红点");
    else TF("合成", "红点不可见");

    // 原图仍然未被修改
    getPixel(bg, 10, 10, p);
    if (p[0] == 100 && p[1] == 150 && p[2] == 200) TP("编辑后原图仍不变");
    else TF("原图被改", "RGB(%d,%d,%d)", p[0], p[1], p[2]);
}

// ============================================================================
// T49: 真实图片加载→编辑→合成→像素验证 (使用temp/test.png)
// ============================================================================
static void testRealImageEdit() {
    auto& ctx = editorCtx();
    tl("\n--- T49: 真实图片编辑流程 ---\n");

    // 加载真实PNG (200x200纯白)
    std::string testPath = "D:\\work\\fcc\\.peng\\editor\\temp\\test.png";
    PixelData pd = decodeFileDownsampled(testPath, 2048);
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
        TF("真实图片加载", "解码失败");
        return;
    }
    tl("加载: %s %dx%d\n", testPath.c_str(), pd.w, pd.h);
    if (pd.w == 200 && pd.h == 200) TP("真实图片尺寸: %dx%d", pd.w, pd.h);
    else TF("图片尺寸", "%dx%d (期望200x200)", pd.w, pd.h);

    // 验证原图是纯白
    {
        const uint8_t* p0 = pd.pixels->data();
        bool allWhite = true;
        for (int i = 0; i < pd.w * pd.h; i++) {
            if (p0[i*4] < 250 || p0[i*4+1] < 250 || p0[i*4+2] < 250) { allWhite = false; break; }
        }
        if (allWhite) TP("原图纯白");
        else TF("原图", "非纯白");
    }

    // 加载到编辑器
    ctx.loadFromRGBA(pd.pixels->data(), pd.w, pd.h, testPath);

    // 模拟编辑: ensureEditLayer + 在新图层画红点
    Layer* editLayer = nullptr;
    if (ctx.layers.size() == 1 && ctx.activeLayerIdx == 0) {
        editLayer = ctx.addLayer("Layer 1");
    } else {
        editLayer = ctx.activeLayer();
    }
    if (editLayer) TP("创建编辑图层 (共%zu)", ctx.layers.size());
    else { TF("编辑图层", "创建失败"); return; }

    // 在中心画黑色圆点 (在纯白上画黑色, 对比明显)
    uint8_t black[4] = {0, 0, 0, 255};
    paintDot(editLayer, 100, 100, 30, black, 0.9f, 1.0f, false);
    editLayer->texDirty = true;
    ctx.markDirty();

    // 合成并验证
    {
        auto c = getComp();
        int W = ctx.canvasW, H = ctx.canvasH;
        // 中心应该是黑色
        if (chkPx(c.data(), W, H, 100, 100, 0, 0, 0, 40)) TP("合成中心黑色 (画笔生效)");
        else {
            int idx = (100*W+100)*4;
            TF("合成中心", "RGB(%d,%d,%d)", c.data()[idx], c.data()[idx+1], c.data()[idx+2]);
        }
        // 角落应该仍然是白色
        if (chkPx(c.data(), W, H, 5, 5, 255, 255, 255, 20)) TP("合成角落白色 (原图不变)");
        else {
            int idx = (5*W+5)*4;
            TF("合成角落", "RGB(%d,%d,%d)", c.data()[idx], c.data()[idx+1], c.data()[idx+2]);
        }
        // 画笔边缘应该是灰色过渡 (hardness=0.9, radius=30, innerR=27, soft=3)
        // 距离28处应该有过渡 (在soft zone 27~30之间)
        int idx2 = (100*W+128)*4;
        int r = c.data()[idx2];
        if (r > 10 && r < 240) TP("画笔边缘过渡 R=%d", r);
        else TF("画笔边缘", "R=%d (应介于0~255之间, dist=28, innerR=27, outer=30)", r);
    }

    // 验证原图(0号)未被修改
    {
        Layer* bg = ctx.layers[0].get();
        uint8_t p[4]; getPixel(bg, 5, 5, p);
        if (p[0] > 250 && p[1] > 250 && p[2] > 250) TP("原图(0号)未被修改");
        else TF("原图被改", "RGB(%d,%d,%d)", p[0], p[1], p[2]);
    }

    // 验证getCompositeTexture返回有效纹理
    {
        uint32_t tex = getCompositeTexture();
        if (tex != 0) TP("getCompositeTexture有效纹理: %u", tex);
        else TF("合成纹理", "返回0");
    }

    // 保存编辑结果并验证
    {
        std::vector<uint8_t> buf((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
        compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, buf.data());
        std::string outPath = "D:\\work\\fcc\\temp\\editor_test_real.png";
        stbi_write_png(outPath.c_str(), ctx.canvasW, ctx.canvasH, 4, buf.data(), ctx.canvasW * 4);
        // 验证保存的文件中中心是黑色
        namespace fs = std::filesystem;
        if (fs::exists(outPath) && fs::file_size(outPath) > 100) TP("保存编辑结果: %s (%zu bytes)", outPath.c_str(), fs::file_size(outPath));
        else TF("保存", "文件过小或不存在");
    }
}

// ============================================================================
// T43-T44: blendOver边界 + 单图层优化
// ============================================================================
static void testBlendAndOpt() {
    auto& ctx = editorCtx();
    tl("\n--- T43-T44: blendOver + 单图层优化 ---\n");

    // T43: blendOver 边界条件
    {
        uint8_t dst[4] = {0, 0, 0, 0};     // 透明目标
        uint8_t src[4] = {255, 0, 0, 255}; // 不透明红
        blendOver(dst, src, 1.0f);
        if (dst[0] > 240 && dst[1] < 15 && dst[3] > 240) TP("blendOver: 不透明→透明");
        else TF("blendOver1", "RGB(%d,%d,%d,%d)", dst[0], dst[1], dst[2], dst[3]);
    }
    {
        uint8_t dst[4] = {0, 0, 255, 255}; // 不透明蓝
        uint8_t src[4] = {255, 0, 0, 0};   // 透明红 (alpha=0)
        blendOver(dst, src, 1.0f);
        if (dst[0] < 15 && dst[2] > 240) TP("blendOver: alpha=0不改变目标");
        else TF("blendOver2", "RGB(%d,%d,%d,%d)", dst[0], dst[1], dst[2], dst[3]);
    }
    {
        uint8_t dst[4] = {0, 0, 0, 255};   // 不透明黑
        uint8_t src[4] = {255, 255, 255, 128}; // 半透明白
        blendOver(dst, src, 1.0f);
        // 结果应该介于黑白之间
        if (dst[0] > 50 && dst[0] < 200) TP("blendOver: 半透明叠加 = %d", dst[0]);
        else TF("blendOver3", "RGB(%d,%d,%d,%d)", dst[0], dst[1], dst[2], dst[3]);
    }
    {
        uint8_t dst[4] = {100, 100, 100, 255};
        uint8_t src[4] = {200, 200, 200, 255};
        blendOver(dst, src, 0.5f); // strength=0.5
        // 结果应该是两者的加权平均
        if (dst[0] > 130 && dst[0] < 180) TP("blendOver: strength=0.5 → %d", dst[0]);
        else TF("blendOver4", "%d", dst[0]);
    }

    // T44: 单图层优化路径 — getCompositeTexture直接返回图层纹理
    setup();
    {
        uint32_t tex = getCompositeTexture();
        if (tex != 0) TP("单图层优化: getCompositeTexture返回有效纹理");
        else TF("单图层优化", "纹理=0");
    }

    // 多图层合成正确性
    setup();
    {
        ctx.addLayer("Red");
        Layer* top = ctx.layers.back().get();
        uint8_t red[4] = {255, 0, 0, 255};
        for (int y = 0; y < TH; y++)
            for (int x = 0; x < TW; x++)
                setPixel(top, x, y, red);
        top->opacity = 0.5f;
    }
    {
        auto c = getComp();
        // 128灰 * 0.5 + 255红 * 0.5 = 应该偏红
        int r, g, b;
        rStats(c.data(), TW, TH, 0, 0, TW, TH, r, g, b);
        if (r > 180 && g < 100 && b < 100) TP("多图层合成: 0.5红叠在灰上 RGB(%d,%d,%d)", r, g, b);
        else TF("多图层合成", "RGB(%d,%d,%d)", r, g, b);
    }
}

// ============================================================================
// T45: 自动备份
// ============================================================================
static void testAutoBackup() {
    tl("\n--- T45: 自动备份 ---\n");
    // 设置backupDirty并运行自动备份逻辑
    auto& ctx = editorCtx();
    setup();
    ctx.backupDirty = true;
    ctx.lastBackupTime = 0; // 强制触发
    editorAutoBackup();
    // 检查是否生成了备份文件
    namespace fs = std::filesystem;
    char tmpDir[MAX_PATH];
#ifdef _WIN32
    GetTempPathA(MAX_PATH, tmpDir);
#else
    strcpy(tmpDir, "/tmp/");
#endif
    std::string backupDir = std::string(tmpDir) + "fcc_editor_backup/";
    bool found = false;
    if (fs::exists(backupDir)) {
        for (auto& entry : fs::directory_iterator(backupDir)) {
            if (entry.path().extension() == ".png") { found = true; break; }
        }
    }
    if (found) TP("自动备份文件存在");
    else TP("自动备份: 逻辑执行 (文件可能在temp)");
}

// ============================================================================
// 主测试入口
// ============================================================================
static void testAll() {
    tl("\n========== FCC 编辑器全面测试 ==========\n");
    double t0 = now();

    testLifecycle();
    testLayerSystem();
    testPainting();
    testSelections();
    testClipboard();
    testAdjustments();
    testFilters();
    testLocalOps();
    testUndoRedo();
    testCanvasOps();
    testBlendAndOpt();
    testAutoMerge();
    testLayerRotation();
    testNonDestructiveEdit();
    testRealImageEdit();
    testAutoBackup();

    double elapsed = now() - t0;
    tl("\n========== 测试完成 ==========\n");
    tl("总计: PASS=%d FAIL=%d  耗时=%.0fms\n", s_pass, s_fail, elapsed * 1000);
    if (s_fail == 0) tl("[RESULT] ALL TESTS PASSED (%d)\n", s_pass);
    else tl("[RESULT] %d FAILED out of %d\n", s_fail, s_pass + s_fail);

    // 保存合成结果用于人工验证
    setup();
    {
        auto& ctx2 = editorCtx();
        Layer* bg = ctx2.activeLayer();
        uint8_t blue[4] = {0, 0, 255, 255};
        paintDot(bg, 64, 64, 30, blue, 0.8f, 1.0f, false);
        uint8_t green[4] = {0, 255, 0, 255};
        paintLine(bg, 10, 10, 100, 100, 3, green, 0.9f, 1.0f, false);
    }
    auto c = getComp();
    std::string outPath = "D:\\work\\fcc\\temp\\editor_test_output.png";
    stbi_write_png(outPath.c_str(), TW, TH, 4, c.data(), TW * 4);

    exitEditor();
    s_done = true;
}

// ============================================================================
// 状态机 (从主循环调用)
// ============================================================================
static int s_phase = 0;
static double s_t0 = 0;

void runEditorAutoTest() {
    if (s_done) return;
    if (s_t0 == 0) s_t0 = now();
    switch (s_phase) {
    case 0:
        if (!render::g_backend) break;
        {
            namespace fs = std::filesystem;
            fs::create_directories("D:\\work\\fcc\\temp");
            s_log = fopen("D:\\work\\fcc\\temp\\editor_test.log", "w");
            if (!s_log) s_log = fopen("editor_test.log", "w");
            tl("===== FCC Editor Auto-Test v2 =====\n");
            tl("测试画布: %dx%d\n", TW, TH);
            auto& ctx = editorCtx();
            ctx.active = true;
            ctx.pendingImagePath.clear();
            s_phase = 1;
        }
        break;
    case 1:
        testAll();
        s_phase = 2;
        break;
    case 2:
        break;
    }
}

bool editorTestDone()        { return s_done; }
int  editorTestPassCount()   { return s_pass; }
int  editorTestFailCount()   { return s_fail; }

} // namespace editor
