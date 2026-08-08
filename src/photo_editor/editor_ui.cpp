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
// 工具栏图标按钮
// ============================================================================
static bool toolButton(const char* label, Tool tool, const char* tooltip) {
    auto& ctx = editorCtx();
    bool selected = ctx.currentTool == tool;
    if (selected)
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    bool clicked = ImGui::Button(label, ImVec2(36, 36));
    if (selected)
        ImGui::PopStyleColor();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", tooltip);
    if (clicked) ctx.currentTool = tool;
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
            // 翻转当前图层
            Layer* l = ctx.activeLayer();
            if (l) {
                for (int y = 0; y < l->h; y++) {
                    for (int x = 0; x < l->w/2; x++) {
                        uint8_t* a = l->rowPtr(y) + x * 4;
                        uint8_t* b = l->rowPtr(y) + (l->w-1-x) * 4;
                        for (int c = 0; c < 4; c++) std::swap(a[c], b[c]);
                    }
                }
                l->texDirty = true;
                pushHistorySnapshot();
            }
        }
        if (ImGui::MenuItem(_("垂直翻转"))) {
            Layer* l = ctx.activeLayer();
            if (l) {
                std::vector<uint8_t> tmpRow(l->w * 4);
                for (int y = 0; y < l->h/2; y++) {
                    std::memcpy(tmpRow.data(), l->rowPtr(y), l->w * 4);
                    std::memcpy(l->rowPtr(y), l->rowPtr(l->h-1-y), l->w * 4);
                    std::memcpy(l->rowPtr(l->h-1-y), tmpRow.data(), l->w * 4);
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

    toolButton("B", Tool::Brush, _("画笔 (B)"));
    toolButton("E", Tool::Eraser, _("橡皮擦 (E)"));
    toolButton("F", Tool::Fill, _("填充 (F)"));
    toolButton("G", Tool::Gradient, _("渐变 (G)"));
    toolButton("T", Tool::Text, _("文字 (T)"));
    toolButton("I", Tool::Eyedropper, _("取色器 (I)"));
    ImGui::Separator();
    toolButton("R", Tool::SelectRect, _("矩形选择 (R)"));
    toolButton("L", Tool::SelectLasso, _("套索 (L)"));
    toolButton("W", Tool::SelectMagic, _("魔术棒 (W)"));
    toolButton("O", Tool::SelectEllipse, _("椭圆选择 (O)"));
    ImGui::Separator();
    toolButton("M", Tool::Move, _("移动 (M)"));
    toolButton("H", Tool::Hand, _("平移 (H)"));
    toolButton("Z", Tool::Zoom, _("缩放 (Z)"));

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
        char vis[32];
        snprintf(vis, sizeof(vis), "%s##vis", layer->visible ? "👁" : "  ");
        if (ImGui::Button(vis, ImVec2(24, 24))) {
            layer->visible = !layer->visible;
            ctx.markDirty();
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
    // 实时预览：从快照恢复后应用
    if (al && !s_previewSnap.empty()) {
        std::memcpy(al->pixels.data(), s_previewSnap.data(), al->pixels.size());
        switch (tab) {
        case 0: adjustBrightnessContrast(al, s_b, s_c, selPtr); break;
        case 1: adjustHSL(al, s_h, s_s, s_l, selPtr); break;
        case 2: adjustLevels(al, s_bp, s_wp, s_gamma, selPtr); break;
        case 3: adjustColorBalance(al, s_temp, s_tint, selPtr); break;
        }
        al->texDirty = true;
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
    if (al && !s_filterSnap.empty()) {
        std::memcpy(al->pixels.data(), s_filterSnap.data(), al->pixels.size());
        switch (tab) {
        case 0:
            gaussianBlur(al, s_blurR, selPtr);
            // 运动模糊需要单独按钮，避免同时应用
            break;
        case 1: sharpen(al, s_sharpAmt, selPtr); break;
        case 2: addNoise(al, s_noiseAmt, selPtr); break;
        case 3: vignette(al, s_vignetteAmt, s_vignetteSize, selPtr); break;
        }
        al->texDirty = true;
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
        // 创建新画布尺寸，扩展/裁剪各图层
        int newW = std::max(1, s_w);
        int newH = std::max(1, s_h);
        for (auto& layer : ctx.layers) {
            auto newPixels = std::make_unique<Layer>(layer->name, newW, newH);
            // 复制重叠区域
            for (int y = 0; y < std::min(layer->h, newH); y++) {
                for (int x = 0; x < std::min(layer->w, newW); x++) {
                    std::memcpy(newPixels->rowPtr(y) + x*4, layer->rowPtr(y) + x*4, 4);
                }
            }
            layer->pixels = std::move(newPixels->pixels);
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
                auto newLayer = std::make_unique<Layer>(layer->name, s_w, s_h);
                for (int y = 0; y < s_h; y++) {
                    for (int x = 0; x < s_w; x++) {
                        if (s_x+x < layer->w && s_y+y < layer->h)
                            std::memcpy(newLayer->rowPtr(y)+x*4, layer->rowPtr(s_y+y)+(s_x+x)*4, 4);
                    }
                }
                layer->pixels = std::move(newLayer->pixels);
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
    if (compTex) {
        float dispX, dispY, dispW, dispH;
        ctx.getCanvasScreenRect(dispX, dispY, dispW, dispH);
        // 转换到canvas窗口局部坐标
        dispX -= canvasPos.x;
        dispY -= canvasPos.y;

        // 绘制深灰色背景（替代逐格棋盘格，性能优化）
        dl->AddRectFilled(canvasPos, 
                          ImVec2(canvasPos.x + canvasSize.x, canvasPos.y + canvasSize.y),
                          IM_COL32(45, 45, 48, 255));

        // 绘制合成图像
        ImGui::SetCursorScreenPos(ImVec2(canvasPos.x + dispX, canvasPos.y + dispY));
        ImGui::Image(toImTex(compTex), ImVec2(dispW, dispH));
        ImGui::SetCursorScreenPos(canvasPos);

        // 绘制画布边框
        dl->AddRect(ImVec2(canvasPos.x+dispX-1, canvasPos.y+dispY-1),
                    ImVec2(canvasPos.x+dispX+dispW+1, canvasPos.y+dispY+dispH+1),
                    IM_COL32(0,0,0,128));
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
