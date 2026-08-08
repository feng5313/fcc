// ============================================================================
// FCC Photo Editor — Real Image Pipeline Test
// 直接调用API，不操作鼠标键盘
// 使用 temp/test.png (200x200 纯白) 进行完整流程测试
// ============================================================================
#include "editor.h"
#include "editor_paint.h"
#include "editor_history.h"
#include "../image_decoder.h"
#include "../render_backend.h"
#include "../log.h"
#include "stb_image.h"
#include "stb_image_write.h"
#ifdef _WIN32
#include <windows.h>
#endif
#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <filesystem>

namespace editor {

static int s_pass = 0, s_fail = 0;
static bool s_done = false;

#define RP(...) do { s_pass++; fprintf(stderr, "[PASS] " __VA_ARGS__); fprintf(stderr, "\n"); } while(0)
#define RF(name, ...) do { s_fail++; fprintf(stderr, "[FAIL] %s: ", name); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } while(0)

// 读取PNG文件像素
static bool readPNG(const char* path, int& w, int& h, std::vector<uint8_t>& rgba) {
    int ch;
    stbi_uc* px = stbi_load(path, &w, &h, &ch, 4);
    if (!px) return false;
    rgba.assign(px, px + (size_t)w * h * 4);
    stbi_image_free(px);
    return true;
}

// 检查像素颜色
static bool chkPx(const std::vector<uint8_t>& rgba, int w, int h, int x, int y,
                  int r, int g, int b, int tol = 15) {
    if (x < 0 || x >= w || y < 0 || y >= h) return false;
    const uint8_t* p = rgba.data() + ((size_t)y * w + x) * 4;
    return abs((int)p[0]-r) <= tol && abs((int)p[1]-g) <= tol && abs((int)p[2]-b) <= tol;
}

// ============================================================================
// 完整编辑流程测试
// ============================================================================
static void testFullPipeline() {
    fprintf(stderr, "\n===== 真实图片编辑流程测试 =====\n");
    auto& ctx = editorCtx();
    const char* testPath = "D:\\work\\fcc\\.peng\\editor\\temp\\test.png";
    const char* savePath = "D:\\work\\fcc\\temp\\editor_pipeline_test.png";

    // ── 1. 加载原始图片 ──
    int origW, origH;
    std::vector<uint8_t> origPx;
    if (!readPNG(testPath, origW, origH, origPx)) {
        RF("加载", "stbi_load失败");
        return;
    }
    fprintf(stderr, "原始图片: %dx%d\n", origW, origH);
    if (origW == 200 && origH == 200) RP("图片尺寸正确 200x200");
    else { RF("尺寸", "%dx%d", origW, origH); return; }

    // 验证原始图片是纯白
    bool allWhite = true;
    for (size_t i = 0; i < origPx.size(); i += 4) {
        if (origPx[i] < 250 || origPx[i+1] < 250 || origPx[i+2] < 250) { allWhite = false; break; }
    }
    if (allWhite) RP("原始图片纯白");
    else RF("原始图片", "非纯白");

    // ── 2. 进入编辑器 ──
    ctx.active = true;
    ctx.pendingImagePath.clear();
    ctx.loadFromRGBA(origPx.data(), origW, origH, testPath);
    if (isEditorActive()) RP("进入编辑器");
    else RF("进入编辑器", "失败");

    // ── 3. 验证0号图层 = 原图 ──
    if (ctx.layers.size() == 1) RP("初始1个图层(Background)");
    else RF("图层数", "%zu", ctx.layers.size());

    Layer* bg = ctx.layers[0].get();
    uint8_t p[4]; getPixel(bg, 100, 100, p);
    if (p[0] > 250 && p[1] > 250 && p[2] > 250) RP("0号图层=原图(白色)");
    else RF("0号图层", "RGB(%d,%d,%d)", p[0], p[1], p[2]);

    // ── 4. 画笔编辑 → 自动创建新图层 ──
    int layersBefore = (int)ctx.layers.size();
    Layer* editL;
    // 直接模拟ensureEditLayer逻辑
    if (ctx.layers.size() == 1 && ctx.activeLayerIdx == 0)
        editL = ctx.addLayer("Layer 1");
    else
        editL = ctx.activeLayer();

    if ((int)ctx.layers.size() == layersBefore + 1) RP("ensureEditLayer创建新图层 (%zu)", ctx.layers.size());
    else RF("ensureEditLayer", "%d→%zu", layersBefore, ctx.layers.size());

    // ── 5. 在新图层画黑色圆 ──
    uint8_t black[4] = {0, 0, 0, 255};
    paintDot(editL, 100, 100, 30, black, 0.9f, 1.0f, false);
    editL->texDirty = true;
    ctx.markDirty();

    // ── 6. 合成验证 ──
    std::vector<uint8_t> comp((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
    compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, comp.data());

    // 中心应该是黑色
    if (chkPx(comp, ctx.canvasW, ctx.canvasH, 100, 100, 0, 0, 0, 40)) RP("合成中心=黑色");
    else {
        const uint8_t* cp = comp.data() + (100*ctx.canvasW+100)*4;
        RF("合成中心", "RGB(%d,%d,%d)", cp[0], cp[1], cp[2]);
    }
    // 角落应该是白色
    if (chkPx(comp, ctx.canvasW, ctx.canvasH, 5, 5, 255, 255, 255, 10)) RP("合成角落=白色");
    else RF("合成角落", "非白色");

    // ── 7. 0号原图未被修改 ──
    getPixel(bg, 100, 100, p);
    if (p[0] > 250) RP("画笔后0号原图不变(白色)");
    else RF("0号原图", "被修改 RGB(%d,%d,%d)", p[0], p[1], p[2]);

    // ── 8. getCompositeTexture返回有效GPU纹理 ──
    uint32_t tex = getCompositeTexture();
    if (tex != 0) RP("GPU纹理: handle=%u", tex);
    else RF("GPU纹理", "返回0");

    // ── 9. 保存 ──
    stbi_write_png(savePath, ctx.canvasW, ctx.canvasH, 4, comp.data(), ctx.canvasW * 4);
    namespace fs = std::filesystem;
    if (fs::exists(savePath) && fs::file_size(savePath) > 100) RP("保存: %s (%zu bytes)", savePath, fs::file_size(savePath));
    else RF("保存", "失败");

    // ── 10. 重新读取保存的文件验证 ──
    int savedW, savedH;
    std::vector<uint8_t> savedPx;
    if (readPNG(savePath, savedW, savedH, savedPx)) {
        if (chkPx(savedPx, savedW, savedH, 100, 100, 0, 0, 0, 40)) RP("保存文件中心=黑色");
        else RF("保存文件", "中心非黑色");
        if (chkPx(savedPx, savedW, savedH, 5, 5, 255, 255, 255, 10)) RP("保存文件角落=白色");
        else RF("保存文件", "角落非白色");
    } else RF("重读保存文件", "失败");

    // ── 11. Undo/Redo ──
    pushHistorySnapshot(); // 保存画黑点状态(snapshot A)
    // 再画一个红点
    uint8_t red[4] = {255, 0, 0, 255};
    paintDot(editL, 50, 50, 15, red, 1.0f, 1.0f, false);
    pushHistorySnapshot(); // 保存画红点后状态(snapshot B)
    // 验证红点存在
    compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, comp.data());
    if (chkPx(comp, ctx.canvasW, ctx.canvasH, 50, 50, 255, 0, 0, 30)) RP("画红点后红点可见");
    else RF("红点", "不可见");
    // Undo → 回到snapshot A (无红点)
    undoHistory();
    compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, comp.data());
    if (!chkPx(comp, ctx.canvasW, ctx.canvasH, 50, 50, 255, 0, 0, 30)) RP("Undo后红点消失");
    else RF("Undo", "红点仍在");
    // Redo → 回到snapshot B (有红点)
    redoHistory();
    compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, comp.data());
    if (chkPx(comp, ctx.canvasW, ctx.canvasH, 50, 50, 255, 0, 0, 30)) RP("Redo后红点恢复");
    else RF("Redo", "红点未恢复");

    // ── 12. 多图层混合 ──
    // 添加半透明红色图层 (alpha=128 不透明度=1.0)
    ctx.addLayer("Red Overlay");
    Layer* redL = ctx.layers.back().get();
    uint8_t halfRed[4] = {255, 0, 0, 128};
    for (int y = 0; y < ctx.canvasH; y++)
        for (int x = 0; x < ctx.canvasW; x++)
            setPixel(redL, x, y, halfRed);
    // opacity=1.0, alpha=128/255≈0.5 → 白色背景上叠加半透明红 = ~(255,127,127)
    redL->texDirty = true;
    ctx.markDirty();
    compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, comp.data());
    // 白色(255,255,255) + alpha=128的红(255,0,0): result = (255*0.5 + 255*0.5, 0*0.5 + 255*0.5, 0*0.5 + 255*0.5) = (255,127,127)
    const uint8_t* mp = comp.data() + (10*ctx.canvasW+10)*4;
    // 选一个没有黑点/红点的区域(10,10附近应该只有白色+红色覆盖层)
    if (mp[0] > 240 && mp[1] > 80 && mp[1] < 200 && mp[2] > 80 && mp[2] < 200) RP("多图层混合: RGB(%d,%d,%d)", mp[0], mp[1], mp[2]);
    else RF("混合", "RGB(%d,%d,%d) 期望R>240, 80<G<200, 80<B<200", mp[0], mp[1], mp[2]);

    exitEditor();
    fprintf(stderr, "===== 真实图片测试完成 =====\n\n");
}

// ============================================================================
// 主入口
// ============================================================================
void runEditorRealTest() {
    if (!render::g_backend) { fprintf(stderr, "[ERROR] no render backend\n"); s_done = true; return; }
    testFullPipeline();
    fprintf(stderr, "\n总计: PASS=%d FAIL=%d\n", s_pass, s_fail);
    if (s_fail == 0) fprintf(stderr, "[REAL_TEST_RESULT] ALL PASSED (%d)\n", s_pass);
    else fprintf(stderr, "[REAL_TEST_RESULT] %d FAILED\n", s_fail);
    s_done = true;
}

bool realTestDone() { return s_done; }
int realTestPass() { return s_pass; }
int realTestFail() { return s_fail; }

} // namespace editor
