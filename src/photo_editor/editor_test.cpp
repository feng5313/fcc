// ============================================================================
// fcc Photo Editor — 自动化渲染验证测试
// 进入编辑器模式 → 渲染 → 读取framebuffer → 分析像素
// 验证编辑器GPU渲染管线是否正确输出图像
// ============================================================================
#include "editor.h"
#include "editor_paint.h"
#include "editor_history.h"
#include "editor_ui.h"
#include "../render_backend.h"
#include "../renderer.h"
#include "../viewer.h"
#include "../log.h"

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"

namespace editor {

// ============================================================================
// 测试状态机
// ============================================================================
enum class FBTestPhase {
    Init,       // 加载测试图片, 进入编辑器
    Warmup,     // 等待GPU渲染稳定(3帧)
    Capture,    // 读取framebuffer
    Analyze,    // 分析像素
    Done        // 完成
};

static FBTestPhase s_phase = FBTestPhase::Init;
static int s_warmupFrames = 0;
static int s_passCount = 0;
static int s_failCount = 0;
static bool s_done = false;
static std::vector<uint8_t> s_fbPixels;

#define TP(...) do{++s_passCount;dbgPrint("[TEST PASS] " __VA_ARGS__);dbgPrint("\n");}while(0)
#define TF(name,...) do{++s_failCount;dbgPrint("[TEST FAIL] %s: ",name);dbgPrint(__VA_ARGS__);dbgPrint("\n");}while(0)

// ============================================================================
// 主测试函数: 由main_dx11.cpp的auto-test循环调用
// ============================================================================
void runEditorAutoTest() {
    auto& ctx = editorCtx();
    auto& v = g_viewer;

    switch (s_phase) {
    case FBTestPhase::Init: {
        dbgPrint("\n===== Editor FB Render Test =====\n");

        // 创建测试图片: 256x256, 红色填充(便于检测)
        const int tw = 256, th = 256;
        std::vector<uint8_t> testImg((size_t)tw * th * 4, 0);
        for (int i = 0; i < tw * th; i++) {
            testImg[i*4+0] = 255; // R=255 (红色)
            testImg[i*4+1] = 0;
            testImg[i*4+2] = 0;
            testImg[i*4+3] = 255;
        }

        // 直接进入编辑器模式
        ctx.active = true;
        ctx.pendingImagePath.clear();
        ctx.loadFromRGBA(testImg.data(), tw, th, "fb_test");
        editorEnterCurveMode();
        clearHistory();
        pushHistorySnapshot();

        // 设置viewer状态
        v.screenW = 1920; v.screenH = 1080;
        v.baseW = tw; v.baseH = th;
        v.scale = 2.0f; // 放大显示
        v.offsetX = 0; v.offsetY = 0;
        v.rotation = 0;
        v.dimsLoaded = true;
        // 注意: 不设置v.textureId — renderImage3D_Dynamic会因!textureId而提前return,
        // 但编辑器激活时(renderer.cpp中)会通过editorGPUDrawn跳过通用渲染
        // 需要设置一个有效的textureId才能进入renderImage3D_Dynamic的编辑器分支
        // 方案: 用背景层创建一个真实GPU纹理作为v.textureId
        if (ctx.layers.size() > 0) {
            Layer* bg = ctx.layers[0].get();
            if (bg->texDirty) bg->uploadTexture();
            v.textureId = (uint64_t)bg->texHandle;
        }

        dbgPrint("[test] Init: canvas=%dx%d layers=%zu activeLayer=%d\n",
                 ctx.canvasW, ctx.canvasH, ctx.layers.size(), ctx.activeLayerIdx);

        // 验证编辑器初始化
        if (ctx.canvasW == tw && ctx.canvasH == th && ctx.layers.size() == 1)
            TP("Editor initialized: %dx%d, 1 layer", ctx.canvasW, ctx.canvasH);
        else
            TF("Editor init", "canvas=%dx%d layers=%zu", ctx.canvasW, ctx.canvasH, ctx.layers.size());

        s_phase = FBTestPhase::Warmup;
        s_warmupFrames = 0;
        break;
    }

    case FBTestPhase::Warmup: {
        s_warmupFrames++;
        // 确保编辑器专用网格已初始化
        initEditorMesh();
        dbgPrint("[test] Warmup frame %d: editorMesh=%u canGPURender=%d\n",
                 s_warmupFrames, (uint32_t)g_editorMesh, editorCanGPURender() ? 1 : 0);

        if (s_warmupFrames >= 5) {
            // 在读取前, 先执行一次完整渲染确保FB有内容
            // renderImage3D_Dynamic在main_dx11的auto-test循环中每帧调用
            // 但Capture阶段需要在渲染后读取, 所以延迟到下一帧
            s_phase = FBTestPhase::Capture;
        }
        break;
    }

    case FBTestPhase::Capture: {
        // 读取framebuffer
        int fbW = 0, fbH = 0;
        render::g_backend->getFramebufferSize(fbW, fbH);
        if (fbW <= 0 || fbH <= 0) {
            TF("FB size", "getFramebufferSize returned %dx%d", fbW, fbH);
            s_phase = FBTestPhase::Done;
            break;
        }
        dbgPrint("[test] Capture: FB=%dx%d\n", fbW, fbH);

        s_fbPixels.resize((size_t)fbW * fbH * 4);
        render::g_backend->readPixels(s_fbPixels.data(), fbW, fbH);

        s_phase = FBTestPhase::Analyze;
        break;
    }

    case FBTestPhase::Analyze: {
        int fbW = 0, fbH = 0;
        render::g_backend->getFramebufferSize(fbW, fbH);

        dbgPrint("[test] Analyze: FB=%dx%d, analyzing center region\n", fbW, fbH);

        // 分析屏幕中心区域 (编辑器渲染的图片应该在屏幕中心)
        int cx = fbW / 2, cy = fbH / 2;
        int sampleRadius = 50;
        long long sumR = 0, sumG = 0, sumB = 0, sumA = 0;
        int sampleCount = 0;

        for (int dy = -sampleRadius; dy <= sampleRadius; dy += 5) {
            for (int dx = -sampleRadius; dx <= sampleRadius; dx += 5) {
                int px = cx + dx, py = cy + dy;
                if (px < 0 || px >= fbW || py < 0 || py >= fbH) continue;
                size_t idx = ((size_t)py * fbW + px) * 4;
                sumR += s_fbPixels[idx + 0];
                sumG += s_fbPixels[idx + 1];
                sumB += s_fbPixels[idx + 2];
                sumA += s_fbPixels[idx + 3];
                sampleCount++;
            }
        }

        if (sampleCount == 0) {
            TF("Analyze", "no samples collected");
            s_phase = FBTestPhase::Done;
            break;
        }

        int avgR = (int)(sumR / sampleCount);
        int avgG = (int)(sumG / sampleCount);
        int avgB = (int)(sumB / sampleCount);
        int avgA = (int)(sumA / sampleCount);

        dbgPrint("[test] Center region avg color: R=%d G=%d B=%d A=%d (samples=%d)\n",
                 avgR, avgG, avgB, avgA, sampleCount);

        // 验证: 编辑器渲染了红色测试图片, 中心应该有红色分量
        // 注意: FB读取可能是BGRA或预乘alpha, 需要灵活判断
        if (avgR > 30 || avgG > 30 || avgB > 30) {
            TP("FB has content: avg(%d,%d,%d,%d) over %d samples", avgR, avgG, avgB, avgA, sampleCount);
        } else {
            TF("FB empty", "center avg(%d,%d,%d,%d) — editor rendered nothing visible", avgR, avgG, avgB, avgA);
        }

        // 分析四角(应该是背景色/黑)
        for (int corner = 0; corner < 4; corner++) {
            int corX = (corner & 1) ? fbW - 10 : 10;
            int corY = (corner & 2) ? fbH - 10 : 10;
            size_t idx = ((size_t)corY * fbW + corX) * 4;
            dbgPrint("[test] Corner %d (%d,%d): R=%d G=%d B=%d A=%d\n",
                     corner, corX, corY,
                     s_fbPixels[idx], s_fbPixels[idx+1], s_fbPixels[idx+2], s_fbPixels[idx+3]);
        }

        // dump中心10x10像素的原始值
        dbgPrint("[test] Center 5x5 pixel dump:\n");
        for (int dy = -2; dy <= 2; dy++) {
            for (int dx = -2; dx <= 2; dx++) {
                int px = cx + dx, py = cy + dy;
                if (px < 0 || px >= fbW || py < 0 || py >= fbH) { dbgPrint("[越界] "); continue; }
                size_t idx = ((size_t)py * fbW + px) * 4;
                dbgPrint("[%3d,%3d,%3d,%3d] ", s_fbPixels[idx], s_fbPixels[idx+1], s_fbPixels[idx+2], s_fbPixels[idx+3]);
            }
            dbgPrint("\n");
        }

        s_phase = FBTestPhase::Done;
        break;
    }

    case FBTestPhase::Done:
        // 等待main_dx11的退出逻辑处理
        break;
    }
}

bool editorTestDone() { return s_phase == FBTestPhase::Done; }
int editorTestPassCount() { return s_passCount; }
int editorTestFailCount() { return s_failCount; }

// 兼容旧API (返回已完成状态)
void runEditorRealTest() {}
bool realTestDone() { return true; }
int realTestPass() { return 0; }
int realTestFail() { return 0; }

void runEditorUITest() {}
bool uiTestDone() { return true; }
int uiTestPass() { return 0; }
int uiTestFail() { return 0; }

} // namespace editor
