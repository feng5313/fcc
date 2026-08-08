// ============================================================================
// fcc Photo Editor — UI Rendering & Input Handling Implementation
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS

#include "editor_ui.h"
#include "editor_core.h"
#include "editor_tools.h"
#include "editor_history.h"
#include "editor_3d.h"
#include "../viewer.h"
#include "../config.h"
#include "../image_save.h"
#include "../image_decoder.h"
#include "../log.h"
#include "../i18n.h"
#include "../platform_win32.h"
#include "stb_image_write.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include "imgui.h"
#include "imgui_internal.h"

#ifdef FCC_USE_DX11
#include "../dx11_context.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

// 将 render::TexHandle (uint32_t) 转换为 ImGui 需要的 SRV 指针
extern "C" void* dx11GetTextureSRV(uint32_t handle);
static ImTextureID toImTex(uint32_t handle) {
    if (!handle) return (ImTextureID)nullptr;
    return (ImTextureID)dx11GetTextureSRV(handle);
}
#else
static ImTextureID toImTex(uint32_t handle) {
    return (ImTextureID)(intptr_t)handle;
}
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

namespace fs = std::filesystem;

namespace editor {

// 标记本帧编辑器ImGui是否已构建（供主循环判断是否可以RenderDrawData）
static bool s_editorFrameBuilt = false;

// 蚂蚁线绘制：在矩形边上绘制黑白交替的虚线
static void drawAntLine(ImDrawList* dl, const ImVec2& p0, const ImVec2& p1,
                        float dashOffset, ImU32 col1, ImU32 col2) {
    float dashLen = 8.0f;
    float gapLen = 8.0f;
    // 上边
    for (float x = p0.x; x < p1.x; x += dashLen + gapLen) {
        float sx = x + dashOffset;
        float sx2 = std::min(sx + dashLen, p1.x);
        if (sx < p1.x && sx2 > p0.x) {
            sx = std::max(sx, p0.x);
            ImU32 col = ((int)((x + dashOffset) / (dashLen + gapLen)) % 2 == 0) ? col1 : col2;
            dl->AddLine(ImVec2(sx, p0.y), ImVec2(sx2, p0.y), col, 1.5f);
        }
    }
    // 下边
    for (float x = p0.x; x < p1.x; x += dashLen + gapLen) {
        float sx = x + dashOffset;
        float sx2 = std::min(sx + dashLen, p1.x);
        if (sx < p1.x && sx2 > p0.x) {
            sx = std::max(sx, p0.x);
            ImU32 col = ((int)((x + dashOffset) / (dashLen + gapLen)) % 2 == 0) ? col1 : col2;
            dl->AddLine(ImVec2(sx, p1.y), ImVec2(sx2, p1.y), col, 1.5f);
        }
    }
    // 左边
    for (float y = p0.y; y < p1.y; y += dashLen + gapLen) {
        float sy = y + dashOffset;
        float sy2 = std::min(sy + dashLen, p1.y);
        if (sy < p1.y && sy2 > p0.y) {
            sy = std::max(sy, p0.y);
            ImU32 col = ((int)((y + dashOffset) / (dashLen + gapLen)) % 2 == 0) ? col1 : col2;
            dl->AddLine(ImVec2(p0.x, sy), ImVec2(p0.x, sy2), col, 1.5f);
        }
    }
    // 右边
    for (float y = p0.y; y < p1.y; y += dashLen + gapLen) {
        float sy = y + dashOffset;
        float sy2 = std::min(sy + dashLen, p1.y);
        if (sy < p1.y && sy2 > p0.y) {
            sy = std::max(sy, p0.y);
            ImU32 col = ((int)((y + dashOffset) / (dashLen + gapLen)) % 2 == 0) ? col1 : col2;
            dl->AddLine(ImVec2(p1.x, sy), ImVec2(p1.x, sy2), col, 1.5f);
        }
    }
}

// 触摸手势状态
TouchGestureState g_touch;
static const int kMaxTouchPoints = 10;
static struct {
    int id = 0;
    int x = 0, y = 0;
    bool active = false;
} s_touchPoints[kMaxTouchPoints];

// Win32 WM_TOUCH → 编辑器手势识别
extern "C" void editorOnTouchInput(const void* rawInputs, unsigned int count, void* hwndPtr) {
    if (!editor::isEditorActive()) return;
#ifdef _WIN32
    HWND hwnd = (HWND)hwndPtr;
    const TOUCHINPUT* inputs = (const TOUCHINPUT*)rawInputs;
    auto& ctx = editorCtx();
    auto& tg = g_touch;

    // 收集当前活跃触摸点
    int activePoints[10];
    int nActive = 0;
    for (unsigned int i = 0; i < count && i < 10; i++) {
        if (inputs[i].dwFlags & (TOUCHEVENTF_DOWN | TOUCHEVENTF_MOVE)) {
            // 转换触摸坐标到屏幕坐标
            POINT pt;
            pt.x = TOUCH_COORD_TO_PIXEL(inputs[i].x);
            pt.y = TOUCH_COORD_TO_PIXEL(inputs[i].y);
            ScreenToClient(hwnd, &pt);
            activePoints[nActive*2] = pt.x;
            activePoints[nActive*2+1] = pt.y;
            nActive++;
        }
    }

    if (nActive == 0) {
        tg.active = false;
        tg.panning = false;
        tg.zooming = false;
        tg.touchPoints = 0;
        return;
    }

    if (nActive == 1) {
        // 单指：平移画布
        if (!tg.active) {
            tg.active = true;
            tg.panning = true;
            tg.zooming = false;
            tg.touchPoints = 1;
            tg.startX = activePoints[0];
            tg.startY = activePoints[1];
            tg.startOffsetX = ctx.viewOffsetX;
            tg.startOffsetY = ctx.viewOffsetY;
        } else if (tg.panning) {
            ctx.viewOffsetX = tg.startOffsetX + (activePoints[0] - tg.startX);
            ctx.viewOffsetY = tg.startOffsetY + (activePoints[1] - tg.startY);
        }
    } else if (nActive >= 2) {
        // 双指：缩放
        float dx = activePoints[2] - activePoints[0];
        float dy = activePoints[3] - activePoints[1];
        float dist = std::sqrt(dx*dx + dy*dy);

        if (!tg.zooming) {
            tg.zooming = true;
            tg.panning = false;
            tg.startDist = dist;
            tg.startScale = ctx.viewScale;
            tg.touchPoints = 2;
        } else if (tg.startDist > 10) {
            float factor = dist / tg.startDist;
            ctx.viewScale = std::clamp(tg.startScale * factor, 0.05f, 32.0f);
        }
    }
#endif
}
static bool s_showAdjustPanel = false;
static bool s_showFilterPanel = false;
static bool s_showCanvasPanel = false;
static bool s_showAIPanel = false;
static bool s_showCropPanel = false;

// 绘画状态
struct PaintState {
    bool painting = false;
    float lastCanvasX = 0, lastCanvasY = 0;
    float lastTime = 0;
};
static PaintState s_paint;

// 选择状态
struct SelectState {
    bool selecting = false;
    float startX = 0, startY = 0;
    float curX = 0, curY = 0;
    std::vector<float> lassoPoints; // 套索点列表
};
static SelectState s_select;

// 剪贴板
static ClipboardData s_clipboard;

// 渐变状态
struct GradientState {
    bool dragging = false;
    float startX = 0, startY = 0;
};
static GradientState s_gradient;

// 文字输入状态
struct TextState {
    bool placing = false;
    float canvasX = 0, canvasY = 0;
};
static TextState s_text;

// 取色器回调
static bool s_eyedropperActive = false;

// 自动备份间隔（秒）
static constexpr double kAutoBackupInterval = 30.0;

// 自动备份实现：保存合成图到临时目录
static void doAutoBackup() {
    auto& ctx = editorCtx();
    if (ctx.canvasW <= 0 || ctx.canvasH <= 0) return;
    
    // 合成所有图层
    std::vector<uint8_t> compositeBuf((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
    compositeLayers(ctx.layers, ctx.canvasW, ctx.canvasH, compositeBuf.data());
    
    // 写入临时目录
    char tmpDir[MAX_PATH];
    GetTempPathA(MAX_PATH, tmpDir);
    std::string backupDir = std::string(tmpDir) + "fcc_editor_backup\\";
    CreateDirectoryA(backupDir.c_str(), nullptr);
    
    // 从源路径生成备份文件名
    std::string baseName = "untitled";
    if (!ctx.sourceImagePath.empty()) {
        auto slashPos = ctx.sourceImagePath.find_last_of("\\/");
        if (slashPos != std::string::npos)
            baseName = ctx.sourceImagePath.substr(slashPos + 1);
        else
            baseName = ctx.sourceImagePath;
    }
    std::string backupPath = backupDir + baseName + ".backup.png";
    
    stbi_write_png(backupPath.c_str(), ctx.canvasW, ctx.canvasH, 4, compositeBuf.data(), ctx.canvasW * 4);
    
    ctx.backupDir = backupDir;
    ctx.backupDirty = false;
    ctx.lastBackupTime = ImGui::GetTime();
    dbgPrint("[editor] 自动备份: %s\n", backupPath.c_str());
}

// ============================================================================
// 前向声明内部函数
// ============================================================================
static void renderCanvasInteraction();
static void handleToolAction(float canvasX, float canvasY, bool mouseDown, bool mouseClick);
static void updateAutoBackup();
static void handleKeyboardShortcuts();
static void ensureCanvasVisible();

// ============================================================================
// 画布缩放与平移
// ============================================================================
static void zoomCanvasAt(float screenX, float screenY, float factor) {
    auto& ctx = editorCtx();
    float cx, cy;
    ctx.screenToCanvas(screenX, screenY, cx, cy);
    ctx.viewScale *= factor;
    ctx.viewScale = std::clamp(ctx.viewScale, 0.05f, 32.0f);
    // 保持鼠标位置不变
    float sx, sy;
    ctx.canvasToScreen(cx, cy, sx, sy);
    ctx.viewOffsetX += screenX - sx;
    ctx.viewOffsetY += screenY - sy;
}

// ============================================================================
// 矢量图标按钮 — 参考 music_control_panel.cpp 的专业 ImDrawList 绘制方式
// 不用文字标签, 用几何图形绘制图标
// ============================================================================

// 编辑器图标类型
enum EdIcon {
    EDI_Brush,      // 画笔
    EDI_Eraser,     // 橡皮擦
    EDI_Fill,       // 油漆桶
    EDI_Gradient,   // 渐变
    EDI_Text,       // 文字
    EDI_Eyedropper, // 取色器
    EDI_SelectRect, // 矩形选择
    EDI_SelectLasso,// 套索
    EDI_SelectMagic,// 魔术棒
    EDI_SelectEllipse,// 椭圆选择
    EDI_Move,       // 移动
    EDI_Hand,       // 平移
    EDI_Zoom,       // 缩放
};

// 在指定区域内绘制编辑器图标 (使用ImDrawList几何图元)
static void drawEdIcon(ImDrawList* dl, EdIcon ic, const ImVec2& center, float s, ImU32 col) {
    float cx = center.x, cy = center.y;
    // P: 将24x24坐标系映射到实际坐标
    auto P = [&](float sx, float sy) -> ImVec2 {
        return { cx + (sx - 12.0f) / 12.0f * s, cy + (sy - 12.0f) / 12.0f * s };
    };
    float tk = s * 0.09f;

    switch (ic) {
    case EDI_Brush: {
        // 画笔: 杆(斜线) + 笔头(圆形)
        float tk2 = s * 0.14f;
        dl->AddLine(P(6, 18), P(15, 7), col, tk2);
        dl->AddCircleFilled(P(16, 6), s * 0.18f, col, 8);
        dl->AddCircleFilled(P(16, 6), s * 0.10f, IM_COL32(40,40,50,255), 6);
        break;
    }
    case EDI_Eraser: {
        // 橡皮擦: 斜置矩形
        float tk2 = s * 0.08f;
        dl->AddQuadFilled(P(5, 14), P(11, 8), P(18, 15), P(12, 21), col);
        dl->AddQuad(P(5, 14), P(11, 8), P(18, 15), P(12, 21), IM_COL32(40,40,50,255), tk2);
        // 橡皮擦底面
        dl->AddQuadFilled(P(5, 14), P(8, 11), P(9, 12), P(6, 15), IM_COL32(200,200,210,255));
        break;
    }
    case EDI_Fill: {
        // 油漆桶: 桶身(梯形) + 把手 + 液滴
        dl->AddQuadFilled(P(6, 10), P(18, 10), P(16, 20), P(8, 20), col);
        dl->AddLine(P(6, 10), P(18, 10), IM_COL32(40,40,50,255), tk);
        // 把手
        dl->AddLine(P(18, 10), P(20, 7), col, tk);
        dl->AddLine(P(20, 7), P(17, 5), col, tk);
        // 液滴
        dl->AddCircleFilled(P(8, 22), s * 0.10f, col, 6);
        break;
    }
    case EDI_Gradient: {
        // 渐变: 左到右明暗渐变方块 (用多个竖条模拟)
        int bands = 8;
        for (int i = 0; i < bands; i++) {
            float t = (float)i / bands;
            uint8_t v = (uint8_t)(60 + t * 180);
            ImU32 c = IM_COL32(v, v, v, 255);
            float x0 = 5.0f + i * (14.0f / bands);
            float x1 = 5.0f + (i + 1) * (14.0f / bands);
            dl->AddRectFilled(P(x0, 6), P(x1, 18), c);
        }
        dl->AddRect(P(5, 6), P(19, 18), IM_COL32(40, 40, 50, 255), 0, 0, tk);
        break;
    }
    case EDI_Text: {
        // 文字: 大写T
        // 横线
        dl->AddLine(P(5, 6), P(19, 6), col, tk * 1.5f);
        // 竖线
        dl->AddLine(P(12, 6), P(12, 19), col, tk * 1.5f);
        // 底座
        dl->AddLine(P(8, 19), P(16, 19), col, tk * 1.5f);
        break;
    }
    case EDI_Eyedropper: {
        // 取色器: 斜管 + 液滴
        float tk2 = s * 0.12f;
        dl->AddLine(P(7, 19), P(16, 8), col, tk2);
        dl->AddCircle(P(16, 8), s * 0.18f, col, 8, tk2 * 0.7f);
        dl->AddCircleFilled(P(7, 19), s * 0.10f, col, 6);
        break;
    }
    case EDI_SelectRect: {
        // 矩形选区: 虚线矩形
        float dash = s * 0.16f;
        float x0 = cx - s * 0.6f, x1 = cx + s * 0.6f;
        float y0 = cy - s * 0.55f, y1 = cy + s * 0.55f;
        // 四条边用虚线
        int n = (int)((x1 - x0) / dash);
        for (int i = 0; i < n; i += 2) {
            float xa = x0 + i * dash, xb = std::min(x0 + (i+1) * dash, x1);
            dl->AddLine({xa, y0}, {xb, y0}, col, tk);
            dl->AddLine({xa, y1}, {xb, y1}, col, tk);
        }
        n = (int)((y1 - y0) / dash);
        for (int i = 0; i < n; i += 2) {
            float ya = y0 + i * dash, yb = std::min(y0 + (i+1) * dash, y1);
            dl->AddLine({x0, ya}, {x0, yb}, col, tk);
            dl->AddLine({x1, ya}, {x1, yb}, col, tk);
        }
        break;
    }
    case EDI_SelectEllipse: {
        // 椭圆选区: 虚线椭圆
        int segs = 24;
        float rx = s * 0.6f, ry = s * 0.5f;
        for (int i = 0; i < segs; i += 2) {
            float a0 = i * 2.0f * 3.14159265f / segs;
            float a1 = (i + 1) * 2.0f * 3.14159265f / segs;
            dl->AddLine({cx + cosf(a0) * rx, cy + sinf(a0) * ry},
                        {cx + cosf(a1) * rx, cy + sinf(a1) * ry}, col, tk);
        }
        break;
    }
    case EDI_SelectLasso: {
        // 套索: 弯曲绳圈
        int segs = 20;
        dl->PathClear();
        for (int i = 0; i <= segs; i++) {
            float t = (float)i / segs;
            float a = t * 2.0f * 3.14159265f;
            float r = s * (0.5f + 0.08f * sinf(a * 3));
            float x = cx + cosf(a) * r * 0.9f;
            float y = cy + sinf(a) * r * 0.6f - s * 0.05f;
            dl->PathLineTo({x, y});
        }
        dl->PathStroke(col, ImDrawFlags_Closed, tk);
        break;
    }
    case EDI_SelectMagic: {
        // 魔术棒: 星形 + 杆
        float tk2 = s * 0.10f;
        dl->AddLine(P(12, 11), P(12, 21), col, tk2);
        // 星形顶部
        float starR = s * 0.28f;
        ImVec2 starC = P(12, 7);
        for (int i = 0; i < 5; i++) {
            float a0 = i * 2.0f * 3.14159265f / 5 - 3.14159265f / 2;
            float a1 = (i + 0.5f) * 2.0f * 3.14159265f / 5 - 3.14159265f / 2;
            dl->AddLine({starC.x + cosf(a0) * starR, starC.y + sinf(a0) * starR},
                        {starC.x + cosf(a1) * starR * 0.4f, starC.y + sinf(a1) * starR * 0.4f}, col, tk2);
        }
        break;
    }
    case EDI_Move: {
        // 移动: 四向箭头
        float tk2 = s * 0.12f;
        float a = s * 0.55f;
        // 十字
        dl->AddLine({cx - a, cy}, {cx + a, cy}, col, tk2);
        dl->AddLine({cx, cy - a}, {cx, cy + a}, col, tk2);
        // 箭头头
        float ah = s * 0.18f;
        dl->AddLine({cx - a, cy}, {cx - a + ah, cy - ah}, col, tk2);
        dl->AddLine({cx - a, cy}, {cx - a + ah, cy + ah}, col, tk2);
        dl->AddLine({cx + a, cy}, {cx + a - ah, cy - ah}, col, tk2);
        dl->AddLine({cx + a, cy}, {cx + a - ah, cy + ah}, col, tk2);
        dl->AddLine({cx, cy - a}, {cx - ah, cy - a + ah}, col, tk2);
        dl->AddLine({cx, cy - a}, {cx + ah, cy - a + ah}, col, tk2);
        dl->AddLine({cx, cy + a}, {cx - ah, cy + a - ah}, col, tk2);
        dl->AddLine({cx, cy + a}, {cx + ah, cy + a - ah}, col, tk2);
        break;
    }
    case EDI_Hand: {
        // 平移: 手掌轮廓
        float tk2 = s * 0.10f;
        // 手掌主体
        dl->AddRectFilled(P(7, 10), P(17, 20), col, 2.0f);
        // 手指
        float fw = s * 0.06f;
        for (int i = 0; i < 3; i++) {
            float fx = 9.0f + i * 3.0f;
            dl->AddRectFilled(P(fx - 0.8f, 5), P(fx + 0.8f, 12), col, 1.0f);
        }
        // 拇指
        dl->AddRectFilled(P(5, 13), P(8, 16), col, 1.0f);
        break;
    }
    case EDI_Zoom: {
        // 缩放: 放大镜 (圆+把手+加号)
        float tk2 = s * 0.10f;
        float lensR = s * 0.35f;
        ImVec2 lensC = { cx - s * 0.12f, cy - s * 0.12f };
        dl->AddCircle(lensC, lensR, col, 16, tk2);
        // 把手
        dl->AddLine({lensC.x + lensR * 0.7f, lensC.y + lensR * 0.7f},
                    {cx + s * 0.35f, cy + s * 0.35f}, col, tk2 * 1.3f);
        // 加号
        float ph = s * 0.13f;
        dl->AddLine({lensC.x - ph, lensC.y}, {lensC.x + ph, lensC.y}, col, tk2 * 0.8f);
        dl->AddLine({lensC.x, lensC.y - ph}, {lensC.x, lensC.y + ph}, col, tk2 * 0.8f);
        break;
    }
    }
}

// 矢量图标工具按钮
static bool toolButton(Tool tool, EdIcon icon, const char* tooltip) {
    auto& ctx = editorCtx();
    bool selected = ctx.currentTool == tool;
    ImVec2 btnSize(36, 36);
    ImGui::PushID((int)tool);
    
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    if (w->SkipItems) { ImGui::PopID(); return false; }
    
    ImGuiID gid = w->GetID("#toolbtn");
    ImRect bb(w->DC.CursorPos, {w->DC.CursorPos.x + btnSize.x, w->DC.CursorPos.y + btnSize.y});
    ImGui::ItemSize(btnSize, 0);
    if (!ImGui::ItemAdd(bb, gid)) { ImGui::PopID(); return false; }
    
    bool hov, held;
    bool clicked = ImGui::ButtonBehavior(bb, gid, &hov, &held);
    
    ImDrawList* dl = w->DrawList;
    // 背景
    if (selected) {
        dl->AddRectFilled(bb.Min, bb.Max, IM_COL32(80, 140, 220, 220), 4.0f);
    } else if (hov) {
        dl->AddRectFilled(bb.Min, bb.Max, IM_COL32(60, 60, 70, 200), 4.0f);
    }
    // 边框
    if (selected) {
        dl->AddRect(bb.Min, bb.Max, IM_COL32(100, 160, 240, 255), 4.0f);
    }
    // 图标
    ImVec2 center = bb.GetCenter();
    ImU32 iconCol = selected ? IM_COL32(255, 255, 255, 255) : IM_COL32(200, 200, 210, 255);
    drawEdIcon(dl, icon, center, 10.0f, iconCol);
    
    if (hov) ImGui::SetTooltip("%s", tooltip);
    if (clicked) ctx.currentTool = tool;
    
    ImGui::PopID();
    return clicked;
}

// ============================================================================
// 顶栏菜单
// ============================================================================
void renderMenuBar() {
    auto& ctx = editorCtx();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 4));
    ImGui::BeginMainMenuBar();
    if (ImGui::BeginMenu(_("文件"))) {
        if (ImGui::MenuItem(_("保存"), "Ctrl+S")) {
            editorSave(false);
        }
        if (ImGui::MenuItem(_("另存为..."), "Ctrl+Shift+S")) {
            editorSave(true);
        }
        ImGui::Separator();
        if (ImGui::MenuItem(_("导出为PNG"), nullptr)) {
            editorSave(true);
        }
        ImGui::Separator();
        if (ImGui::MenuItem(_("退出编辑器"), "Esc")) {
            exitEditor();
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu(_("编辑"))) {
        if (ImGui::MenuItem(_("撤销"), "Ctrl+Z", nullptr, canUndo())) {
            undoHistory();
        }
        if (ImGui::MenuItem(_("重做"), "Ctrl+Y", nullptr, canRedo())) {
            redoHistory();
        }
        ImGui::Separator();
        if (ImGui::MenuItem(_("复制"), "Ctrl+C")) {
            copySelection(ctx, s_clipboard);
        }
        if (ImGui::MenuItem(_("剪切"), "Ctrl+X")) {
            if (cutSelection(ctx, s_clipboard))
                pushHistorySnapshot();
        }
        if (ImGui::MenuItem(_("粘贴"), "Ctrl+V", nullptr, s_clipboard.w > 0)) {
            pasteSelection(ctx, s_clipboard);
        }
        ImGui::Separator();
        if (ImGui::MenuItem(_("全选"), "Ctrl+A")) {
            ctx.selection.selectAll(ctx.canvasW, ctx.canvasH);
        }
        if (ImGui::MenuItem(_("取消选区"), "Ctrl+D")) {
            ctx.selection.clear();
        }
        if (ImGui::MenuItem(_("反选"), "Ctrl+Shift+I")) {
            invertSelection(ctx.selection);
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu(_("图像"))) {
        if (ImGui::MenuItem(_("画布设置..."))) s_showCanvasPanel = !s_showCanvasPanel;
        if (ImGui::MenuItem(_("裁剪..."))) s_showCropPanel = !s_showCropPanel;
        ImGui::Separator();
        if (ImGui::MenuItem(_("水平翻转"))) {
            Layer* l = ctx.activeLayer();
            if (l) {
                // 逐行反转 (swap每行像素)
                for (int y = 0; y < l->h; y++) {
                    uint8_t* row = l->rowPtr(y);
                    for (int x = 0; x < l->w / 2; x++) {
                        uint8_t* a = row + x * 4;
                        uint8_t* b = row + (l->w - 1 - x) * 4;
                        uint32_t tmp; std::memcpy(&tmp, a, 4); std::memcpy(a, b, 4); std::memcpy(b, &tmp, 4);
                    }
                }
                l->texDirty = true;
                pushHistorySnapshot();
            }
        }
        if (ImGui::MenuItem(_("垂直翻转"))) {
            Layer* l = ctx.activeLayer();
            if (l) {
                // 整行交换, 用memcpy
                std::vector<uint8_t> tmpRow(l->w * 4);
                for (int y = 0; y < l->h / 2; y++) {
                    uint8_t* rowA = l->rowPtr(y);
                    uint8_t* rowB = l->rowPtr(l->h - 1 - y);
                    std::memcpy(tmpRow.data(), rowA, l->w * 4);
                    std::memcpy(rowA, rowB, l->w * 4);
                    std::memcpy(rowB, tmpRow.data(), l->w * 4);
                }
                l->texDirty = true;
                pushHistorySnapshot();
            }
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu(_("调整"))) {
        if (ImGui::MenuItem(_("亮度/对比度..."))) s_showAdjustPanel = true;
        if (ImGui::MenuItem(_("色相/饱和度..."))) s_showAdjustPanel = true;
        if (ImGui::MenuItem(_("色阶..."))) s_showAdjustPanel = true;
        if (ImGui::MenuItem(_("色彩平衡..."))) s_showAdjustPanel = true;
        ImGui::Separator();
        if (ImGui::MenuItem(_("反色"))) {
            if (ctx.activeLayer()) {
                invertColors(ctx.activeLayer(), ctx.selection.hasSelection() ? &ctx.selection : nullptr);
                pushHistorySnapshot();
            }
        }
        if (ImGui::MenuItem(_("灰度"))) {
            if (ctx.activeLayer()) {
                toGrayscale(ctx.activeLayer(), ctx.selection.hasSelection() ? &ctx.selection : nullptr);
                pushHistorySnapshot();
            }
        }
        if (ImGui::MenuItem(_("棕褐色"))) {
            if (ctx.activeLayer()) {
                sepia(ctx.activeLayer(), ctx.selection.hasSelection() ? &ctx.selection : nullptr);
                pushHistorySnapshot();
            }
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu(_("滤镜"))) {
        if (ImGui::MenuItem(_("高斯模糊..."))) s_showFilterPanel = true;
        if (ImGui::MenuItem(_("运动模糊..."))) s_showFilterPanel = true;
        if (ImGui::MenuItem(_("锐化..."))) s_showFilterPanel = true;
        if (ImGui::MenuItem(_("浮雕"))) {
            if (ctx.activeLayer()) {
                emboss(ctx.activeLayer(), ctx.selection.hasSelection() ? &ctx.selection : nullptr);
                pushHistorySnapshot();
            }
        }
        if (ImGui::MenuItem(_("边缘检测"))) {
            if (ctx.activeLayer()) {
                edgeDetect(ctx.activeLayer(), ctx.selection.hasSelection() ? &ctx.selection : nullptr);
                pushHistorySnapshot();
            }
        }
        if (ImGui::MenuItem(_("噪点..."))) s_showFilterPanel = true;
        if (ImGui::MenuItem(_("暗角..."))) s_showFilterPanel = true;
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu(_("AI编辑"))) {
        if (ImGui::MenuItem(_("AI面板..."))) s_showAIPanel = !s_showAIPanel;
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu(_("3D"))) {
        if (ImGui::MenuItem(_("3D图层变换..."))) editor::toggleTransform3DPanel();
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu(_("视图"))) {
        if (ImGui::MenuItem(_("放大"), "+")) zoomCanvasAt(ctx.screenW_val(), ctx.screenH_val(), 1.5f);
        if (ImGui::MenuItem(_("缩小"), "-")) zoomCanvasAt(ctx.screenW_val(), ctx.screenH_val(), 1.0f/1.5f);
        if (ImGui::MenuItem(_("适合屏幕"), "0")) {
            ctx.viewScale = std::min((float)ImGui::GetIO().DisplaySize.x / ctx.canvasW,
                                     (float)ImGui::GetIO().DisplaySize.y / ctx.canvasH) * 0.8f;
            ctx.viewOffsetX = 0;
            ctx.viewOffsetY = 0;
        }
        if (ImGui::MenuItem(_("实际尺寸(100%)"), "1")) {
            ctx.viewScale = 1.0f;
            ctx.viewOffsetX = 0;
            ctx.viewOffsetY = 0;
        }
        ImGui::Separator();
        if (ImGui::MenuItem(_("触摸模式"), nullptr, ctx.inputMode == InputMode::Touch)) {
            ctx.inputMode = (ctx.inputMode == InputMode::Touch) ? InputMode::MouseTouch : InputMode::Touch;
        }
        ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();
    ImGui::PopStyleVar();
}

// 临时缓冲（用于垂直翻转）
static std::vector<uint8_t> s_flipBuf;

// ============================================================================
// 工具栏
// ============================================================================
void renderToolbar() {
    auto& ctx = editorCtx();
    // 左侧工具栏窗口
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;

    float barW = 44;
    float barH = ImGui::GetIO().DisplaySize.y - 60; // 减去菜单栏和状态栏
    ImGui::SetNextWindowPos(ImVec2(0, 20));
    ImGui::SetNextWindowSize(ImVec2(barW, barH));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4, 4));
    ImGui::Begin("##Toolbar", nullptr, flags);

    toolButton(Tool::Brush, EDI_Brush, _("画笔 (B)"));
    toolButton(Tool::Eraser, EDI_Eraser, _("橡皮擦 (E)"));
    toolButton(Tool::Fill, EDI_Fill, _("填充 (F)"));
    toolButton(Tool::Gradient, EDI_Gradient, _("渐变 (G)"));
    toolButton(Tool::Text, EDI_Text, _("文字 (T)"));
    toolButton(Tool::Eyedropper, EDI_Eyedropper, _("取色器 (I)"));
    ImGui::Separator();
    toolButton(Tool::SelectRect, EDI_SelectRect, _("矩形选择 (R)"));
    toolButton(Tool::SelectLasso, EDI_SelectLasso, _("套索 (L)"));
    toolButton(Tool::SelectMagic, EDI_SelectMagic, _("魔术棒 (W)"));
    toolButton(Tool::SelectEllipse, EDI_SelectEllipse, _("椭圆选择 (O)"));
    ImGui::Separator();
    toolButton(Tool::Move, EDI_Move, _("移动 (M)"));
    toolButton(Tool::Hand, EDI_Hand, _("平移 (H)"));
    toolButton(Tool::Zoom, EDI_Zoom, _("缩放 (Z)"));

    ImGui::End();
    ImGui::PopStyleVar();
}

// ============================================================================
// 图层面板
// ============================================================================
void renderLayerPanel() {
    auto& ctx = editorCtx();
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;

    float panelW = 220;
    float panelH = ImGui::GetIO().DisplaySize.y - 60;
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x - panelW, 20));
    ImGui::SetNextWindowSize(ImVec2(panelW, panelH * 0.5f));
    ImGui::Begin("##Layers", nullptr, flags);

    ImGui::Text("%s", _("图层"));
    ImGui::Separator();

    // 图层列表（倒序，最上层在上面）
    for (int i = (int)ctx.layers.size() - 1; i >= 0; i--) {
        auto& layer = ctx.layers[i];
        ImGui::PushID(i);
        
        // 可见性图标按钮 (眼睛/闭合眼睛)
        ImGuiWindow* lw = ImGui::GetCurrentWindow();
        if (!lw->SkipItems) {
            ImGuiID vid = lw->GetID("#vis");
            ImRect vbb(lw->DC.CursorPos, {lw->DC.CursorPos.x + 24, lw->DC.CursorPos.y + 24});
            ImGui::ItemSize(ImVec2(24, 24));
            if (ImGui::ItemAdd(vbb, vid)) {
                bool vhov, vheld;
                if (ImGui::ButtonBehavior(vbb, vid, &vhov, &vheld)) {
                    layer->visible = !layer->visible;
                    ctx.markDirty();
                }
                ImDrawList* vdl = lw->DrawList;
                ImU32 vcol = layer->visible ? IM_COL32(200, 200, 210, 255) : IM_COL32(120, 120, 130, 255);
                ImVec2 vc = vbb.GetCenter();
                float vs = 8.0f;
                // 眼睛轮廓 (椭圆)
                vdl->AddEllipse(vc, {vs, vs * 0.6f}, vcol, 16, vhov ? 2.0f : 1.5f);
                // 瞳孔
                if (layer->visible) {
                    vdl->AddCircleFilled(vc, vs * 0.28f, vcol, 8);
                } else {
                    // 闭合眼睛: 横线
                    vdl->AddLine({vbb.Min.x + 4, vc.y}, {vbb.Max.x - 4, vc.y}, vcol, 2.0f);
                }
            }
        }
        
        ImGui::SameLine();

        bool selected = (i == ctx.activeLayerIdx);
        if (selected)
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        std::string label = layer->name + "##layer";
        if (ImGui::Button(label.c_str(), ImVec2(-1, 24))) {
            ctx.activeLayerIdx = i;
        }
        if (selected)
            ImGui::PopStyleColor();
        ImGui::PopID();
    }

    ImGui::Separator();
    // 图层操作按钮
    float btnW = (panelW - 24) / 4.0f;
    if (ImGui::Button("+", ImVec2(btnW, 24))) {
        ctx.addLayer("Layer " + std::to_string(ctx.layers.size()));
        pushHistorySnapshot();
    }
    ImGui::SameLine();
    if (ImGui::Button(_("复"), ImVec2(btnW, 24))) {
        ctx.duplicateLayer(ctx.activeLayerIdx);
        pushHistorySnapshot();
    }
    ImGui::SameLine();
    if (ImGui::Button(_("合"), ImVec2(btnW, 24))) {
        ctx.mergeDown(ctx.activeLayerIdx);
        pushHistorySnapshot();
    }
    ImGui::SameLine();
    if (ImGui::Button(_("删"), ImVec2(btnW, 24))) {
        ctx.deleteLayer(ctx.activeLayerIdx);
        pushHistorySnapshot();
    }

    // 活跃图层属性
    Layer* al = ctx.activeLayer();
    if (al) {
        ImGui::Separator();
        ImGui::Text("%s:", _("不透明度"));
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderFloat("##opacity", &al->opacity, 0.0f, 1.0f);
        ImGui::Text("%s:", _("混合模式"));
        ImGui::SetNextItemWidth(-1);
        const char* blendNames[] = {
            "Normal", "Multiply", "Screen", "Overlay",
            "Darken", "Lighten", "Color Dodge", "Color Burn",
            "Soft Light", "Hard Light", "Difference", "Exclusion",
            "Hue", "Saturation", "Color", "Luminosity"
        };
        ImGui::Combo("##blend", &al->blendMode, blendNames, BlendCount);
    }

    ImGui::End();
}

// ============================================================================
// 属性面板
// ============================================================================
void renderPropertiesPanel() {
    auto& ctx = editorCtx();
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;

    float panelW = 220;
    float panelH = ImGui::GetIO().DisplaySize.y - 60;
    float panelY = 20 + panelH * 0.5f + 4;
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x - panelW, panelY));
    ImGui::SetNextWindowSize(ImVec2(panelW, panelH * 0.5f - 4));
    ImGui::Begin("##Properties", nullptr, flags);

    ImGui::Text("%s", _("属性"));
    ImGui::Separator();

    switch (ctx.currentTool) {
    case Tool::Brush:
    case Tool::Eraser: {
        bool eraser = ctx.currentTool == Tool::Eraser;
        ImGui::Text("%s: %s", _("工具"), eraser ? _("橡皮擦") : _("画笔"));
        ImGui::Separator();
        ImGui::Text("%s:", _("大小"));
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderFloat("##brushSize", &ctx.brush.size, 1.0f, 500.0f, "%.0fpx");
        ImGui::Text("%s:", _("硬度"));
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderFloat("##brushHard", &ctx.brush.hardness, 0.0f, 1.0f);
        ImGui::Text("%s:", _("不透明度"));
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderFloat("##brushOpa", &ctx.brush.opacity, 0.0f, 1.0f);
        ImGui::Text("%s:", _("流量"));
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderFloat("##brushFlow", &ctx.brush.flow, 0.0f, 1.0f);
        if (!eraser) {
            ImGui::Text("%s:", _("颜色"));
            ImVec4 col(ctx.brush.color[0]/255.0f, ctx.brush.color[1]/255.0f,
                       ctx.brush.color[2]/255.0f, ctx.brush.color[3]/255.0f);
            ImGui::ColorEdit4("##brushColor", (float*)&col);
            ctx.brush.color[0] = (uint8_t)(col.x * 255);
            ctx.brush.color[1] = (uint8_t)(col.y * 255);
            ctx.brush.color[2] = (uint8_t)(col.z * 255);
            ctx.brush.color[3] = (uint8_t)(col.w * 255);
        }
        break;
    }
    case Tool::Fill: {
        ImGui::Text("%s", _("油漆桶"));
        ImGui::Separator();
        ImGui::Text("%s:", _("颜色"));
        ImVec4 col(ctx.brush.color[0]/255.0f, ctx.brush.color[1]/255.0f,
                   ctx.brush.color[2]/255.0f, ctx.brush.color[3]/255.0f);
        ImGui::ColorEdit4("##fillColor", (float*)&col);
        ctx.brush.color[0] = (uint8_t)(col.x * 255);
        ctx.brush.color[1] = (uint8_t)(col.y * 255);
        ctx.brush.color[2] = (uint8_t)(col.z * 255);
        ctx.brush.color[3] = (uint8_t)(col.w * 255);
        ImGui::Text("%s:", _("容差"));
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderFloat("##fillTol", &ctx.fillParams.tolerance, 0.0f, 255.0f);
        ImGui::Checkbox(_("连续填充"), &ctx.fillParams.contiguous);
        break;
    }
    case Tool::Gradient: {
        ImGui::Text("%s", _("渐变"));
        ImGui::Separator();
        const char* types[] = {"线性", "径向", "角度"};
        ImGui::Combo(_("类型"), &ctx.gradient.type, types, 3);
        ImGui::Text("%s:", _("起始色"));
        ImVec4 c1(ctx.gradient.color1[0]/255.0f, ctx.gradient.color1[1]/255.0f,
                  ctx.gradient.color1[2]/255.0f, ctx.gradient.color1[3]/255.0f);
        ImGui::ColorEdit4("##grad1", (float*)&c1);
        ctx.gradient.color1[0]=(uint8_t)(c1.x*255); ctx.gradient.color1[1]=(uint8_t)(c1.y*255);
        ctx.gradient.color1[2]=(uint8_t)(c1.z*255); ctx.gradient.color1[3]=(uint8_t)(c1.w*255);
        ImGui::Text("%s:", _("终止色"));
        ImVec4 c2(ctx.gradient.color2[0]/255.0f, ctx.gradient.color2[1]/255.0f,
                  ctx.gradient.color2[2]/255.0f, ctx.gradient.color2[3]/255.0f);
        ImGui::ColorEdit4("##grad2", (float*)&c2);
        ctx.gradient.color2[0]=(uint8_t)(c2.x*255); ctx.gradient.color2[1]=(uint8_t)(c2.y*255);
        ctx.gradient.color2[2]=(uint8_t)(c2.z*255); ctx.gradient.color2[3]=(uint8_t)(c2.w*255);
        break;
    }
    case Tool::Text: {
        ImGui::Text("%s", _("文字"));
        ImGui::Separator();
        ImGui::Text("%s:", _("内容"));
        ImGui::SetNextItemWidth(-1);
        char buf[256];
        strncpy(buf, ctx.textParams.text.c_str(), sizeof(buf)-1);
        buf[sizeof(buf)-1] = 0;
        if (ImGui::InputText("##textInput", buf, sizeof(buf)))
            ctx.textParams.text = buf;
        ImGui::Text("%s:", _("字号"));
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderFloat("##fontSize", &ctx.textParams.fontSize, 8.0f, 200.0f);
        ImGui::Text("%s:", _("颜色"));
        ImVec4 col(ctx.textParams.color[0]/255.0f, ctx.textParams.color[1]/255.0f,
                   ctx.textParams.color[2]/255.0f, ctx.textParams.color[3]/255.0f);
        ImGui::ColorEdit4("##textColor", (float*)&col);
        ctx.textParams.color[0]=(uint8_t)(col.x*255); ctx.textParams.color[1]=(uint8_t)(col.y*255);
        ctx.textParams.color[2]=(uint8_t)(col.z*255); ctx.textParams.color[3]=(uint8_t)(col.w*255);
        if (ImGui::Button(_("点击画布放置文字"), ImVec2(-1, 30))) {
            s_text.placing = true;
        }
        break;
    }
    case Tool::SelectMagic: {
        ImGui::Text("%s", _("魔术棒"));
        ImGui::Separator();
        ImGui::Text("%s:", _("容差"));
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderFloat("##mwTol", &ctx.magicWand.tolerance, 0.0f, 255.0f);
        ImGui::Checkbox(_("连续"), &ctx.magicWand.contiguous);
        ImGui::Text("%s:", _("羽化"));
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderFloat("##mwFeather", &ctx.magicWand.feather, 0.0f, 50.0f);
        break;
    }
    case Tool::SelectRect:
    case Tool::SelectEllipse:
    case Tool::SelectLasso: {
        ImGui::Text("%s", _("选择"));
        ImGui::Separator();
        ImGui::Text("%s:", _("羽化"));
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderFloat("##selFeather", &ctx.selectionFeather, 0.0f, 50.0f);
        break;
    }
    default:
        ImGui::Text("%s", _("无可用属性"));
        break;
    }

    // 选区信息
    if (ctx.selection.hasSelection()) {
        ImGui::Separator();
        ImGui::Text("%s: %s", _("选区"), _("活跃"));
        if (ImGui::Button(_("反选"), ImVec2(-1, 24)))
            invertSelection(ctx.selection);
    }

    ImGui::End();
}

// ============================================================================
// 底部状态栏
// ============================================================================
void renderStatusBar() {
    auto& ctx = editorCtx();
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;

    float barH = 24;
    ImGui::SetNextWindowPos(ImVec2(0, ImGui::GetIO().DisplaySize.y - barH));
    ImGui::SetNextWindowSize(ImVec2(ImGui::GetIO().DisplaySize.x, barH));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 2));
    ImGui::Begin("##StatusBar", nullptr, flags);

    float mx = ImGui::GetIO().MousePos.x;
    float my = ImGui::GetIO().MousePos.y;
    float cx, cy;
    ctx.screenToCanvas(mx, my, cx, cy);
    const char* toolName = "";
    switch (ctx.currentTool) {
        case Tool::Brush: toolName = _("画笔"); break;
        case Tool::Eraser: toolName = _("橡皮擦"); break;
        case Tool::Fill: toolName = _("填充"); break;
        case Tool::Gradient: toolName = _("渐变"); break;
        case Tool::Text: toolName = _("文字"); break;
        case Tool::Eyedropper: toolName = _("取色器"); break;
        case Tool::SelectRect: toolName = _("矩形选择"); break;
        case Tool::SelectLasso: toolName = _("套索"); break;
        case Tool::SelectMagic: toolName = _("魔术棒"); break;
        case Tool::SelectEllipse: toolName = _("椭圆选择"); break;
        case Tool::Move: toolName = _("移动"); break;
        case Tool::Hand: toolName = _("平移"); break;
        case Tool::Zoom: toolName = _("缩放"); break;
        default: break;
    }
    ImGui::Text("%s: %s | %s: %.0f%% | %s: %dx%d | (%d, %d)",
                _("工具"), toolName,
                _("缩放"), ctx.viewScale * 100,
                _("画布"), ctx.canvasW, ctx.canvasH,
                (int)cx, (int)cy);

    ImGui::SameLine();
    ImGui::Text(" | %s: %s",
                _("模式"), ctx.inputMode == InputMode::Touch ? _("触摸") : _("键鼠"));

    ImGui::End();
    ImGui::PopStyleVar();
}

// ============================================================================
// 调光调色面板
// ============================================================================
void renderAdjustPanel() {
    if (!s_showAdjustPanel) return;
    auto& ctx = editorCtx();

    ImGui::SetNextWindowSize(ImVec2(360, 280), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(200, 80), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(_("调光调色"), &s_showAdjustPanel)) {
        ImGui::End();
        return;
    }

    static int tab = 0;
    if (ImGui::BeginTabBar("##AdjTabs")) {
        if (ImGui::BeginTabItem(_("亮度/对比度"))) { tab = 0; ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem(_("色相/饱和度"))) { tab = 1; ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem(_("色阶"))) { tab = 2; ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem(_("色彩平衡"))) { tab = 3; ImGui::EndTabItem(); }
        ImGui::EndTabBar();
    }

    // 先拍快照（预览用）
    static std::vector<uint8_t> s_previewSnap;
    static int s_previewLayer = -1;
    static int s_previewTab = -1;
    Layer* al = ctx.activeLayer();
    if (al && (s_previewLayer != ctx.activeLayerIdx || s_previewTab != tab)) {
        s_previewSnap = al->pixels;
        s_previewLayer = ctx.activeLayerIdx;
        s_previewTab = tab;
    }

    static float s_b = 0, s_c = 0;
    static float s_h = 0, s_s = 0, s_l = 0;
    static int s_bp = 0, s_wp = 255;
    static float s_gamma = 1.0f;
    static float s_temp = 0, s_tint = 0;

    ImGui::PushID(tab);
    switch (tab) {
    case 0:
        ImGui::SliderFloat(_("亮度"), &s_b, -100, 100);
        ImGui::SliderFloat(_("对比度"), &s_c, -100, 100);
        break;
    case 1:
        ImGui::SliderFloat(_("色相"), &s_h, -180, 180);
        ImGui::SliderFloat(_("饱和度"), &s_s, -100, 100);
        ImGui::SliderFloat(_("明度"), &s_l, -100, 100);
        break;
    case 2:
        ImGui::SliderInt(_("黑场"), &s_bp, 0, 254);
        ImGui::SliderInt(_("白场"), &s_wp, s_bp+1, 255);
        ImGui::SliderFloat(_("Gamma"), &s_gamma, 0.1f, 9.99f);
        break;
    case 3:
        ImGui::SliderFloat(_("色温"), &s_temp, -100, 100);
        ImGui::SliderFloat(_("色调"), &s_tint, -100, 100);
        break;
    }

    ImGui::Separator();
    bool hasSel = ctx.selection.hasSelection();
    Selection* selPtr = hasSel ? &ctx.selection : nullptr;
    
    // 实时预览: 仅在滑块值变化时重新应用 (节流优化, 避免每帧全图滤镜)
    static float s_prev_b = 999, s_prev_c = 999, s_prev_h = 999;
    static float s_prev_s = 999, s_prev_l = 999;
    static int s_prev_bp = -1, s_prev_wp = -1;
    static float s_prev_gamma = 999, s_prev_temp = 999, s_prev_tint = 999;
    static int s_prev_tab = -1;
    
    bool needUpdate = (s_prev_tab != tab);
    switch (tab) {
    case 0: needUpdate = needUpdate || s_b != s_prev_b || s_c != s_prev_c; break;
    case 1: needUpdate = needUpdate || s_h != s_prev_h || s_s != s_prev_s || s_l != s_prev_l; break;
    case 2: needUpdate = needUpdate || s_bp != s_prev_bp || s_wp != s_prev_wp || s_gamma != s_prev_gamma; break;
    case 3: needUpdate = needUpdate || s_temp != s_prev_temp || s_tint != s_prev_tint; break;
    }
    
    if (needUpdate && al && !s_previewSnap.empty()) {
        std::memcpy(al->pixels.data(), s_previewSnap.data(), al->pixels.size());
        switch (tab) {
        case 0: adjustBrightnessContrast(al, s_b, s_c, selPtr); break;
        case 1: adjustHSL(al, s_h, s_s, s_l, selPtr); break;
        case 2: adjustLevels(al, s_bp, s_wp, s_gamma, selPtr); break;
        case 3: adjustColorBalance(al, s_temp, s_tint, selPtr); break;
        }
        al->texDirty = true;
        s_prev_b = s_b; s_prev_c = s_c;
        s_prev_h = s_h; s_prev_s = s_s; s_prev_l = s_l;
        s_prev_bp = s_bp; s_prev_wp = s_wp; s_prev_gamma = s_gamma;
        s_prev_temp = s_temp; s_prev_tint = s_tint;
        s_prev_tab = tab;
    }

    if (ImGui::Button(_("确定"), ImVec2(80, 0))) {
        pushHistorySnapshot();
        s_previewSnap.clear();
        s_previewLayer = -1;
        s_showAdjustPanel = false;
        // Reset sliders
        s_b = s_c = s_h = s_s = s_l = s_temp = s_tint = 0;
        s_bp = 0; s_wp = 255; s_gamma = 1.0f;
    }
    ImGui::SameLine();
    if (ImGui::Button(_("取消"), ImVec2(80, 0))) {
        // 恢复原始
        if (al && !s_previewSnap.empty()) {
            std::memcpy(al->pixels.data(), s_previewSnap.data(), al->pixels.size());
            al->texDirty = true;
        }
        s_previewSnap.clear();
        s_previewLayer = -1;
        s_showAdjustPanel = false;
    }
    ImGui::PopID();

    ImGui::End();
}

// ============================================================================
// 滤镜面板
// ============================================================================
void renderFilterPanel() {
    if (!s_showFilterPanel) return;
    auto& ctx = editorCtx();

    ImGui::SetNextWindowSize(ImVec2(340, 200), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(200, 80), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(_("滤镜"), &s_showFilterPanel)) {
        ImGui::End();
        return;
    }

    static int tab = 0;
    if (ImGui::BeginTabBar("##FilterTabs")) {
        if (ImGui::BeginTabItem(_("模糊"))) { tab = 0; ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem(_("锐化"))) { tab = 1; ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem(_("噪点"))) { tab = 2; ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem(_("暗角"))) { tab = 3; ImGui::EndTabItem(); }
        ImGui::EndTabBar();
    }

    static float s_blurR = 5.0f, s_motionR = 10.0f, s_motionA = 0;
    static float s_sharpAmt = 1.0f;
    static float s_noiseAmt = 0.2f;
    static float s_vignetteAmt = 0.5f, s_vignetteSize = 1.0f;

    Layer* al = ctx.activeLayer();
    static std::vector<uint8_t> s_filterSnap;
    static int s_filterTab = -1;

    if (al && s_filterTab != tab) {
        s_filterSnap = al->pixels;
        s_filterTab = tab;
    }

    bool hasSel = ctx.selection.hasSelection();
    Selection* selPtr = hasSel ? &ctx.selection : nullptr;

    ImGui::PushID(tab);
    switch (tab) {
    case 0:
        ImGui::SliderFloat(_("高斯半径"), &s_blurR, 0.1f, 50.0f);
        ImGui::SliderFloat(_("运动半径"), &s_motionR, 0.1f, 50.0f);
        ImGui::SliderFloat(_("运动角度"), &s_motionA, 0, 360);
        break;
    case 1:
        ImGui::SliderFloat(_("锐化量"), &s_sharpAmt, 0.1f, 5.0f);
        break;
    case 2:
        ImGui::SliderFloat(_("噪点量"), &s_noiseAmt, 0.0f, 1.0f);
        break;
    case 3:
        ImGui::SliderFloat(_("暗角强度"), &s_vignetteAmt, 0.0f, 2.0f);
        ImGui::SliderFloat(_("暗角大小"), &s_vignetteSize, 0.1f, 5.0f);
        break;
    }

    ImGui::Separator();
    
    // 节流: 仅在滑块值变化时重新应用滤镜
    static float s_prevBlurR = -1, s_prevSharpAmt = -1;
    static float s_prevNoiseAmt = -1, s_prevVignetteAmt = -1, s_prevVignetteSize = -1;
    static int s_prevFTab = -1;
    
    bool needUpdate = (s_prevFTab != tab);
    switch (tab) {
    case 0: needUpdate = needUpdate || s_blurR != s_prevBlurR; break;
    case 1: needUpdate = needUpdate || s_sharpAmt != s_prevSharpAmt; break;
    case 2: needUpdate = needUpdate || s_noiseAmt != s_prevNoiseAmt; break;
    case 3: needUpdate = needUpdate || s_vignetteAmt != s_prevVignetteAmt || s_vignetteSize != s_prevVignetteSize; break;
    }
    
    if (needUpdate && al && !s_filterSnap.empty()) {
        std::memcpy(al->pixels.data(), s_filterSnap.data(), al->pixels.size());
        switch (tab) {
        case 0:
            gaussianBlur(al, s_blurR, selPtr);
            break;
        case 1: sharpen(al, s_sharpAmt, selPtr); break;
        case 2: addNoise(al, s_noiseAmt, selPtr); break;
        case 3: vignette(al, s_vignetteAmt, s_vignetteSize, selPtr); break;
        }
        al->texDirty = true;
        s_prevBlurR = s_blurR;
        s_prevSharpAmt = s_sharpAmt;
        s_prevNoiseAmt = s_noiseAmt;
        s_prevVignetteAmt = s_vignetteAmt;
        s_prevVignetteSize = s_vignetteSize;
        s_prevFTab = tab;
    }

    if (ImGui::Button(_("确定"), ImVec2(80, 0))) {
        pushHistorySnapshot();
        s_filterSnap.clear();
        s_filterTab = -1;
        s_showFilterPanel = false;
    }
    ImGui::SameLine();
    if (ImGui::Button(_("取消"), ImVec2(80, 0))) {
        if (al && !s_filterSnap.empty()) {
            std::memcpy(al->pixels.data(), s_filterSnap.data(), al->pixels.size());
            al->texDirty = true;
        }
        s_filterSnap.clear();
        s_filterTab = -1;
        s_showFilterPanel = false;
    }
    ImGui::PopID();

    ImGui::End();
}

// ============================================================================
// 画布设置面板
// ============================================================================
void renderCanvasPanel() {
    if (!s_showCanvasPanel) return;
    auto& ctx = editorCtx();

    ImGui::SetNextWindowSize(ImVec2(340, 220), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(_("画布设置"), &s_showCanvasPanel)) {
        ImGui::End();
        return;
    }

    static int s_w = 0, s_h = 0;
    if (s_w == 0) { s_w = ctx.canvasW; s_h = ctx.canvasH; }

    ImGui::InputInt(_("宽度"), &s_w);
    ImGui::InputInt(_("高度"), &s_h);

    ImGui::Separator();
    const char* presets[] = {_("原图尺寸"), "1920x1080", "1280x720", "1080x1080", "A4 (2480x3508)"};
    int dims[][2] = {{ctx.canvasW, ctx.canvasH}, {1920,1080}, {1280,720}, {1080,1080}, {2480,3508}};
    for (int i = 0; i < 5; i++) {
        if (ImGui::Button(presets[i], ImVec2(-1, 24))) {
            s_w = dims[i][0];
            s_h = dims[i][1];
        }
    }

    ImGui::Separator();
    if (ImGui::Button(_("调整画布"), ImVec2(-1, 30))) {
        int newW = std::max(1, s_w);
        int newH = std::max(1, s_h);
        for (auto& layer : ctx.layers) {
            std::vector<uint8_t> newPixels((size_t)newW * newH * 4, 0);
            int copyW = std::min(layer->w, newW);
            int copyH = std::min(layer->h, newH);
            for (int y = 0; y < copyH; y++) {
                std::memcpy(newPixels.data() + (size_t)y * newW * 4,
                            layer->rowPtr(y), copyW * 4);
            }
            layer->pixels = std::move(newPixels);
            layer->w = newW;
            layer->h = newH;
            layer->texDirty = true;
            layer->releaseTexture();
        }
        ctx.canvasW = newW;
        ctx.canvasH = newH;
        ctx.selection.reset(newW, newH);
        pushHistorySnapshot();
        s_showCanvasPanel = false;
    }

    ImGui::End();
}

// ============================================================================
// 裁剪面板
// ============================================================================
void renderCropPanel() {
    if (!s_showCropPanel) return;
    auto& ctx = editorCtx();

    ImGui::SetNextWindowSize(ImVec2(300, 160), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(_("裁剪"), &s_showCropPanel)) {
        ImGui::End();
        return;
    }

    ImGui::Text("%s", _("在画布上拖拽选择裁剪区域"));
    ImGui::Separator();

    static int s_x = 0, s_y = 0, s_w = 0, s_h = 0;
    if (s_w == 0) { s_x = 0; s_y = 0; s_w = ctx.canvasW; s_h = ctx.canvasH; }

    ImGui::InputInt(_("X"), &s_x);
    ImGui::InputInt(_("Y"), &s_y);
    ImGui::InputInt(_("宽度"), &s_w);
    ImGui::InputInt(_("高度"), &s_h);

    if (ImGui::Button(_("裁剪"), ImVec2(-1, 30))) {
        s_x = std::max(0, s_x);
        s_y = std::max(0, s_y);
        s_w = std::min(s_w, ctx.canvasW - s_x);
        s_h = std::min(s_h, ctx.canvasH - s_y);
        if (s_w > 0 && s_h > 0) {
            for (auto& layer : ctx.layers) {
                std::vector<uint8_t> newPixels((size_t)s_w * s_h * 4, 0);
                int copyW = std::min(s_w, layer->w - s_x);
                int copyH = std::min(s_h, layer->h - s_y);
                if (s_x >= 0 && s_y >= 0 && copyW > 0 && copyH > 0) {
                    for (int y = 0; y < copyH; y++) {
                        std::memcpy(newPixels.data() + (size_t)y * s_w * 4,
                                    layer->rowPtr(s_y + y) + s_x * 4, copyW * 4);
                    }
                }
                layer->pixels = std::move(newPixels);
                layer->w = s_w;
                layer->h = s_h;
                layer->texDirty = true;
                layer->releaseTexture();
            }
            ctx.canvasW = s_w;
            ctx.canvasH = s_h;
            ctx.selection.reset(s_w, s_h);
            pushHistorySnapshot();
        }
        s_showCropPanel = false;
    }

    ImGui::End();
}

// ============================================================================
// AI编辑面板
// ============================================================================
void renderAIPanel() {
    if (!s_showAIPanel) return;

    ImGui::SetNextWindowSize(ImVec2(400, 320), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(_("AI图片编辑"), &s_showAIPanel)) {
        ImGui::End();
        return;
    }

    ImGui::TextWrapped("%s", _("AI编辑功能需要配置API接口。支持自动抠图、画质增强、智能填充等。"));

    ImGui::Separator();
    ImGui::Text("%s:", _("API端点"));
    static char s_apiUrl[256] = "";
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##apiUrl", s_apiUrl, sizeof(s_apiUrl));

    ImGui::Text("%s:", _("API密钥"));
    static char s_apiKey[128] = "";
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##apiKey", s_apiKey, sizeof(s_apiKey), ImGuiInputTextFlags_Password);

    ImGui::Separator();
    if (ImGui::Button(_("自动抠图 (Remove BG)"), ImVec2(-1, 30))) {
        ImGui::OpenPopup("##AIProcessing");
    }
    if (ImGui::Button(_("画质增强 (Upscale)"), ImVec2(-1, 30))) {
        ImGui::OpenPopup("##AIProcessing");
    }
    if (ImGui::Button(_("智能填充 (Inpaint)"), ImVec2(-1, 30))) {
        ImGui::OpenPopup("##AIProcessing");
    }

    if (ImGui::BeginPopup("##AIProcessing")) {
        ImGui::Text("%s", _("功能开发中..."));
        ImGui::EndPopup();
    }

    ImGui::End();
}

// ============================================================================
// 画布交互（核心鼠标/触摸处理）
// ============================================================================
static void renderCanvasInteraction() {
    auto& ctx = editorCtx();
    auto& io = ImGui::GetIO();

    // 全屏画布窗口（底层）
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoBringToFrontOnFocus;

    ImGui::SetNextWindowPos(ImVec2(44, 20)); // 左边留工具栏
    float rightPanel = 220; // 右侧图层面板+属性面板宽度
    ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x - 44 - rightPanel, io.DisplaySize.y - 20 - 24));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##Canvas", nullptr, flags);

    ImVec2 canvasPos = ImGui::GetCursorScreenPos();
    ImVec2 canvasSize = ImGui::GetContentRegionAvail();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // 获取合成纹理
    uint32_t compTex = ctx.getCompositeTexture();
    
    // 绘制深灰色背景
    dl->AddRectFilled(canvasPos, 
                      ImVec2(canvasPos.x + canvasSize.x, canvasPos.y + canvasSize.y),
                      IM_COL32(35, 35, 38, 255));

    if (compTex) {
        float dispX, dispY, dispW, dispH;
        ctx.getCanvasScreenRect(dispX, dispY, dispW, dispH);
        // 转换到canvas窗口局部坐标
        dispX -= canvasPos.x;
        dispY -= canvasPos.y;

        // 绘制透明度棋盘格背景 (仅在画布区域)
        float checkerSize = 12.0f;
        ImVec2 chkOrigin(canvasPos.x + dispX, canvasPos.y + dispY);
        int chkRows = (int)std::ceil(dispH / checkerSize);
        int chkCols = (int)std::ceil(dispW / checkerSize);
        for (int cy = 0; cy < chkRows; cy++) {
            for (int cx = 0; cx < chkCols; cx++) {
                bool light = ((cx + cy) % 2 == 0);
                ImU32 col = light ? IM_COL32(200, 200, 200, 255) : IM_COL32(150, 150, 150, 255);
                float x0 = chkOrigin.x + cx * checkerSize;
                float y0 = chkOrigin.y + cy * checkerSize;
                float x1 = std::min(x0 + checkerSize, chkOrigin.x + dispW);
                float y1 = std::min(y0 + checkerSize, chkOrigin.y + dispH);
                if (x1 > x0 && y1 > y0)
                    dl->AddRectFilled({x0, y0}, {x1, y1}, col);
            }
        }

        // 绘制合成图像
        ImGui::SetCursorScreenPos(ImVec2(canvasPos.x + dispX, canvasPos.y + dispY));
        ImGui::Image(toImTex(compTex), ImVec2(dispW, dispH));
        ImGui::SetCursorScreenPos(canvasPos);

        // 绘制画布边框
        dl->AddRect(ImVec2(canvasPos.x+dispX-1, canvasPos.y+dispY-1),
                    ImVec2(canvasPos.x+dispX+dispW+1, canvasPos.y+dispY+dispH+1),
                    IM_COL32(0,0,0,100));
    }

    // 鼠标/触摸交互
    ImVec2 mousePos = ImGui::GetMousePos();
    // 转换到全局屏幕坐标（与viewer坐标系一致）
    float screenX = mousePos.x;
    float screenY = mousePos.y;
    float canvasX_f, canvasY_f;
    ctx.screenToCanvas(screenX, screenY, canvasX_f, canvasY_f);
    int canvasX = (int)canvasX_f;
    int canvasY = (int)canvasY_f;

    bool isHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenOverlapped);
    bool isMouseDown = ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseDown(ImGuiMouseButton_Left);
    bool isMouseClicked = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    bool isMouseReleased = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
    bool isRightDown = ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseClicked(ImGuiMouseButton_Right);

    // 工具操作
    // mouseDown: 鼠标处于按下状态（持续，用于画笔连续绘制）
    // mouseClick: 本帧刚点击（单次，用于填充/取色等）
    bool mouseDown = isMouseDown && isHovered;
    bool mouseClick = isMouseClicked && isHovered;
    handleToolAction(canvasX_f, canvasY_f, mouseDown, mouseClick);

    // 释放
    if (isMouseReleased && s_paint.painting) {
        s_paint.painting = false;
        pushHistorySnapshot();
    }
    if (isMouseReleased && s_select.selecting) {
        s_select.selecting = false;
        // 选择完成后保存历史
        if (ctx.selection.hasSelection())
            pushHistorySnapshot();
    }
    if (isMouseReleased && s_gradient.dragging) {
        s_gradient.dragging = false;
        // 应用渐变到活动图层
        Layer* l = ctx.activeLayer();
        if (l) {
            float curCanvasX, curCanvasY;
            ImGuiIO& io = ImGui::GetIO();
            ctx.screenToCanvas(io.MousePos.x, io.MousePos.y, curCanvasX, curCanvasY);
            drawGradient(l, s_gradient.startX, s_gradient.startY,
                         curCanvasX, curCanvasY,
                         ctx.gradient.color1, ctx.gradient.color2,
                         ctx.gradient.type,
                         ctx.selection.hasSelection() ? &ctx.selection : nullptr);
            l->texDirty = true;
            ctx.markCompositeDirty();
        }
        pushHistorySnapshot();
    }

    // 右键平移画布
    if (isRightDown && isHovered && !s_paint.painting) {
        static float s_rmbStartX, s_rmbStartY;
        static float s_rmbStartOffX, s_rmbStartOffY;
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            s_rmbStartX = screenX;
            s_rmbStartY = screenY;
            s_rmbStartOffX = ctx.viewOffsetX;
            s_rmbStartOffY = ctx.viewOffsetY;
        }
        ctx.viewOffsetX = s_rmbStartOffX + (screenX - s_rmbStartX);
        ctx.viewOffsetY = s_rmbStartOffY + (screenY - s_rmbStartY);
    }

    // 滚轮缩放
    if (isHovered && io.MouseWheel != 0) {
        zoomCanvasAt(screenX, screenY, io.MouseWheel > 0 ? 1.15f : 1.0f/1.15f);
    }

    // 绘制选区边框（蚂蚁线效果）
    if (ctx.selection.hasSelection() && !ctx.selection.mask.empty()) {
        float bx, by, bw, bh;
        ctx.getCanvasScreenRect(bx, by, bw, bh);
        double t = ImGui::GetTime();
        float dashOffset = (float)fmod(t * 30.0, 16.0);
        ImU32 antCol1 = IM_COL32(0, 0, 0, 200);
        ImU32 antCol2 = IM_COL32(255, 255, 255, 200);
        drawAntLine(dl, ImVec2(bx, by), ImVec2(bx + bw, by + bh),
                    dashOffset, antCol1, antCol2);
    }

    // 绘制画笔光标预览
    if (isHovered && (ctx.currentTool == Tool::Brush || ctx.currentTool == Tool::Eraser) &&
        ctx.viewScale > 0) {
        float brushR = ctx.brush.size * 0.5f * ctx.viewScale;
        ImU32 cursorCol = ctx.currentTool == Tool::Eraser ? IM_COL32(255,100,100,200) : IM_COL32(255,255,255,200);
        dl->AddCircle(ImVec2(screenX, screenY), brushR, cursorCol, 32, 1.5f);
        dl->AddCircle(ImVec2(screenX, screenY), 1, IM_COL32(255,255,255,255), 4, 2);
    }

    ImGui::End();
    ImGui::PopStyleVar();
}

// ============================================================================
// 工具操作处理
// ============================================================================
static void handleToolAction(float canvasX, float canvasY, bool mouseDown, bool mouseClick) {
    auto& ctx = editorCtx();
    Layer* layer = ctx.activeLayer();
    if (!layer) return;

    int ix = (int)canvasX;
    int iy = (int)canvasY;
    bool inCanvas = (ix >= 0 && ix < ctx.canvasW && iy >= 0 && iy < ctx.canvasH);
    Selection* sel = ctx.selection.hasSelection() ? &ctx.selection : nullptr;

    switch (ctx.currentTool) {
    case Tool::Brush:
        if (mouseDown && inCanvas) {
            if (!s_paint.painting) {
                s_paint.painting = true;
                s_paint.lastCanvasX = canvasX;
                s_paint.lastCanvasY = canvasY;
                paintDot(layer, canvasX, canvasY, ctx.brush.size * 0.5f,
                         ctx.brush.color, ctx.brush.hardness, ctx.brush.opacity * ctx.brush.flow,
                         false, sel);
            } else {
                paintLine(layer, s_paint.lastCanvasX, s_paint.lastCanvasY,
                          canvasX, canvasY, ctx.brush.size * 0.5f,
                          ctx.brush.color, ctx.brush.hardness,
                          ctx.brush.opacity * ctx.brush.flow, false, sel);
                s_paint.lastCanvasX = canvasX;
                s_paint.lastCanvasY = canvasY;
            }
            layer->texDirty = true;
            ctx.markCompositeDirty();
        }
        break;

    case Tool::Eraser:
        if (mouseDown && inCanvas) {
            uint8_t eraseColor[4] = {0, 0, 0, 0};
            if (!s_paint.painting) {
                s_paint.painting = true;
                s_paint.lastCanvasX = canvasX;
                s_paint.lastCanvasY = canvasY;
                paintDot(layer, canvasX, canvasY, ctx.brush.size * 0.5f,
                         eraseColor, ctx.brush.hardness, ctx.brush.opacity * ctx.brush.flow,
                         true, sel);
            } else {
                paintLine(layer, s_paint.lastCanvasX, s_paint.lastCanvasY,
                          canvasX, canvasY, ctx.brush.size * 0.5f,
                          eraseColor, ctx.brush.hardness,
                          ctx.brush.opacity * ctx.brush.flow, true, sel);
                s_paint.lastCanvasX = canvasX;
                s_paint.lastCanvasY = canvasY;
            }
            layer->texDirty = true;
            ctx.markCompositeDirty();
        }
        break;

    case Tool::Fill:
        if (mouseClick && inCanvas) {
            floodFill(layer, ix, iy, ctx.brush.color,
                      ctx.fillParams.tolerance, ctx.fillParams.contiguous, sel);
            layer->texDirty = true;
            ctx.markCompositeDirty();
            pushHistorySnapshot();
        }
        break;

    case Tool::Gradient:
        if (mouseDown && inCanvas) {
            if (!s_gradient.dragging) {
                s_gradient.dragging = true;
                s_gradient.startX = canvasX;
                s_gradient.startY = canvasY;
            }
        }
        break;

    case Tool::Eyedropper:
        if (mouseClick && inCanvas && layer) {
            uint8_t pix[4];
            getPixel(layer, ix, iy, pix);
            ctx.brush.color[0] = pix[0];
            ctx.brush.color[1] = pix[1];
            ctx.brush.color[2] = pix[2];
            ctx.brush.color[3] = pix[3];
            s_eyedropperActive = false;
        }
        break;

    case Tool::SelectRect: {
        if (mouseClick && !s_select.selecting) {
            s_select.selecting = true;
            s_select.startX = canvasX;
            s_select.startY = canvasY;
        }
        if (mouseDown && s_select.selecting) {
            s_select.curX = canvasX;
            s_select.curY = canvasY;
            selectRect(ctx.selection, ctx.canvasW, ctx.canvasH,
                       (int)s_select.startX, (int)s_select.startY,
                       (int)s_select.curX, (int)s_select.curY,
                       ctx.selectionFeather);
        }
        break;
    }

    case Tool::SelectEllipse: {
        if (mouseClick && !s_select.selecting) {
            s_select.selecting = true;
            s_select.startX = canvasX;
            s_select.startY = canvasY;
        }
        if (mouseDown && s_select.selecting) {
            s_select.curX = canvasX;
            s_select.curY = canvasY;
            float cx = (s_select.startX + s_select.curX) * 0.5f;
            float cy = (s_select.startY + s_select.curY) * 0.5f;
            float rx = std::abs(s_select.curX - s_select.startX) * 0.5f;
            float ry = std::abs(s_select.curY - s_select.startY) * 0.5f;
            selectEllipse(ctx.selection, ctx.canvasW, ctx.canvasH,
                          (int)cx, (int)cy, rx, ry, ctx.selectionFeather);
        }
        break;
    }

    case Tool::SelectLasso: {
        if (mouseClick && !s_select.selecting) {
            s_select.selecting = true;
            s_select.lassoPoints.clear();
            s_select.lassoPoints.push_back(canvasX);
            s_select.lassoPoints.push_back(canvasY);
        }
        if (mouseDown && s_select.selecting) {
            float lastX = s_select.lassoPoints[s_select.lassoPoints.size()-2];
            float lastY = s_select.lassoPoints[s_select.lassoPoints.size()-1];
            float dx = canvasX - lastX, dy = canvasY - lastY;
            if (dx*dx + dy*dy > 16) {
                s_select.lassoPoints.push_back(canvasX);
                s_select.lassoPoints.push_back(canvasY);
            }
        }
        break;
    }

    case Tool::SelectMagic:
        if (mouseClick && inCanvas && layer) {
            selectMagicWand(ctx.selection, layer, ix, iy,
                            ctx.magicWand.tolerance, ctx.magicWand.contiguous,
                            ctx.magicWand.feather);
        }
        break;

    case Tool::Move: {
        if (mouseDown && layer) {
            if (!s_paint.painting) {
                s_paint.painting = true;
                s_paint.lastCanvasX = canvasX;
                s_paint.lastCanvasY = canvasY;
            } else {
                float dx = canvasX - s_paint.lastCanvasX;
                float dy = canvasY - s_paint.lastCanvasY;
                layer->offsetX += dx;
                layer->offsetY += dy;
                s_paint.lastCanvasX = canvasX;
                s_paint.lastCanvasY = canvasY;
                ctx.markDirty();
            }
        }
        break;
    }

    case Tool::Hand: {
        if (mouseDown) {
            if (!s_paint.painting) {
                s_paint.painting = true;
                s_paint.lastCanvasX = canvasX;
                s_paint.lastCanvasY = canvasY;
            } else {
                ImGuiIO& io = ImGui::GetIO();
                ctx.viewOffsetX += io.MouseDelta.x;
                ctx.viewOffsetY += io.MouseDelta.y;
            }
        }
        break;
    }

    case Tool::Zoom: {
        if (mouseClick) {
            float screenX = ImGui::GetMousePos().x;
            float screenY = ImGui::GetMousePos().y;
            zoomCanvasAt(screenX, screenY, 1.2f);
        }
        break;
    }

    case Tool::Text: {
        if (mouseClick && inCanvas && s_text.placing) {
            Layer* l = ctx.activeLayer();
            if (l && !ctx.textParams.text.empty()) {
                renderTextToLayer(l, canvasX, canvasY,
                                  ctx.textParams.text, ctx.textParams.fontSize,
                                  ctx.textParams.color, sel);
                s_text.placing = false;
                pushHistorySnapshot();
            }
        }
        break;
    }

    default:
        break;
    }

    // Lasso completion on mouse release
    if (!mouseDown && s_select.selecting && ctx.currentTool == Tool::SelectLasso) {
        if (s_select.lassoPoints.size() >= 6) {
            selectLasso(ctx.selection, ctx.canvasW, ctx.canvasH,
                        s_select.lassoPoints, ctx.selectionFeather);
        }
        s_select.selecting = false;
        s_select.lassoPoints.clear();
    }
}

// ============================================================================
// 键盘快捷键
// ============================================================================
static void handleKeyboardShortcuts() {
    auto& ctx = editorCtx();
    ImGuiIO& io = ImGui::GetIO();

    // Ctrl组合键
    if (io.KeyCtrl) {
        if (ImGui::IsKeyPressed(ImGuiKey_Z)) {
            if (io.KeyShift) redoHistory();
            else undoHistory();
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Y)) redoHistory();
        if (ImGui::IsKeyPressed(ImGuiKey_S)) editorSave(io.KeyShift);
        if (ImGui::IsKeyPressed(ImGuiKey_A)) {
            ctx.selection.selectAll(ctx.canvasW, ctx.canvasH);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_D)) {
            ctx.selection.clear();
        }
        if (ImGui::IsKeyPressed(ImGuiKey_C)) {
            copySelection(ctx, s_clipboard);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_X)) {
            if (cutSelection(ctx, s_clipboard)) pushHistorySnapshot();
        }
        if (ImGui::IsKeyPressed(ImGuiKey_V) && s_clipboard.w > 0) {
            pasteSelection(ctx, s_clipboard);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_I) && io.KeyShift) {
            invertSelection(ctx.selection);
        }
        return;
    }

    // 单键工具切换
    if (!io.WantTextInput) {
        if (ImGui::IsKeyPressed(ImGuiKey_B)) ctx.currentTool = Tool::Brush;
        if (ImGui::IsKeyPressed(ImGuiKey_E)) ctx.currentTool = Tool::Eraser;
        if (ImGui::IsKeyPressed(ImGuiKey_F)) ctx.currentTool = Tool::Fill;
        if (ImGui::IsKeyPressed(ImGuiKey_G)) ctx.currentTool = Tool::Gradient;
        if (ImGui::IsKeyPressed(ImGuiKey_T)) ctx.currentTool = Tool::Text;
        if (ImGui::IsKeyPressed(ImGuiKey_I)) ctx.currentTool = Tool::Eyedropper;
        if (ImGui::IsKeyPressed(ImGuiKey_R)) ctx.currentTool = Tool::SelectRect;
        if (ImGui::IsKeyPressed(ImGuiKey_L)) ctx.currentTool = Tool::SelectLasso;
        if (ImGui::IsKeyPressed(ImGuiKey_W)) ctx.currentTool = Tool::SelectMagic;
        if (ImGui::IsKeyPressed(ImGuiKey_O)) ctx.currentTool = Tool::SelectEllipse;
        if (ImGui::IsKeyPressed(ImGuiKey_M)) ctx.currentTool = Tool::Move;
        if (ImGui::IsKeyPressed(ImGuiKey_H)) ctx.currentTool = Tool::Hand;
        if (ImGui::IsKeyPressed(ImGuiKey_Z)) ctx.currentTool = Tool::Zoom;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) exitEditor();
        if (ImGui::IsKeyPressed(ImGuiKey_0)) {
            // 适合屏幕
            ctx.viewScale = std::min(io.DisplaySize.x / ctx.canvasW,
                                     io.DisplaySize.y / ctx.canvasH) * 0.8f;
            ctx.viewOffsetX = 0;
            ctx.viewOffsetY = 0;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_1)) {
            ctx.viewScale = 1.0f;
        }
    }
}

// ============================================================================
// 自动备份
// ============================================================================
static void updateAutoBackup() {
    auto& ctx = editorCtx();
    double now = ImGui::GetTime();
    if (ctx.backupDirty && (now - ctx.lastBackupTime) > kAutoBackupInterval) {
        doAutoBackup();
    }
}

// ============================================================================
// 主更新函数
// ============================================================================
void updateEditorInput() {
    if (!isEditorActive()) return;
    handleKeyboardShortcuts();
    updateAutoBackup();
}

// ============================================================================
// 主UI渲染入口
// ============================================================================
void renderEditorUI() {
    if (!isEditorActive()) return;
    renderMenuBar();
    renderToolbar();
    renderCanvasInteraction();
    renderLayerPanel();
    renderPropertiesPanel();
    renderStatusBar();

    // 浮动面板
    renderAdjustPanel();
    renderFilterPanel();
    renderCanvasPanel();
    renderCropPanel();
    renderAIPanel();
    renderTransform3DPanel();
}

// ============================================================================
// 占位：在editor_core.h声明的全局接口
// ============================================================================
void updateEditor() {
    s_editorFrameBuilt = false; // 每帧重置
    if (!isEditorActive()) return;
    
    // 延迟初始化（在主循环中解码大图，不阻塞右键菜单）
    if (!ensureEditorInitialized()) {
        // 解码失败，退出编辑器
        return;
    }
    // 如果刚完成初始化但画布还没数据，跳过本帧
    auto& ctx = editorCtx();
    if (ctx.canvasW <= 0 || ctx.layers.empty()) return;
    
    updateEditorInput();
    
    // ImGui 帧管理（替代 renderFrame）
    auto& v = g_viewer;
#ifdef FCC_USE_DX11
    ImGui_ImplWin32_NewFrame();
    ImGui_ImplDX11_NewFrame();
#else
    extern void ImGui_ImplGlfw_NewFrame();
    extern void ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui_ImplOpenGL3_NewFrame();
#endif
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(v.screenW, v.screenH);
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
    ImGui::NewFrame();
    
    // 设置字号（与正常viewer路径一致，使用dpi缩放）
    float uiSize = dpi((float)g_config.uiFontSize);
    ImGui::GetStyle().FontSizeBase = uiSize;
    ImGui::PushFont(nullptr, uiSize);
    
    // 渲染编辑器UI
    renderEditorUI();
    
    ImGui::PopFont();
    ImGui::Render();

    // 标记：本帧已成功构建ImGui DrawData，可以安全渲染
    s_editorFrameBuilt = true;
}

bool editorFrameBuilt() { return s_editorFrameBuilt; }

} // namespace editor
