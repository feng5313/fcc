// ============================================================================
// fcc — 截屏工具 (Screenshot Tool) 完整实现
// 使用 DX11 + ImGui 渲染截屏 UI（与主程序风格一致）
// ============================================================================
#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00

#include "screenshot_tool.h"
#include "color_popup.h"   // ColorPopupButton4WithPresets
#include "config.h"
#include "viewer.h"        // fileDialogInitialDir
#include "log.h"
#include "dx11_context.h"
#include "render_backend.h"
#include "platform_win32.h"
#include "font_registry.h"
#include "settings_ui.h"
#include "i18n.h"
#include "ui_slider.h"  // 统一滑条控件(#2679): 微调步进=10幂 + 数值归整到步进倍数
#include "zoom_step.h"     // 滚轮缩放像素步进(Shift=1屏幕像素)

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <commdlg.h>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "msimg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "comdlg32.lib")

#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <atomic>  // #2304 截屏启动时间戳(双入口去重)
#include <string>
#include <vector>
#include <algorithm>
#include <filesystem>
#include <chrono>
#include <unordered_map>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// stb_image_write: implementation already provided by image_save.cpp
#include "vendored_stb_write.h"

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "imgui_freetype.h"
#include "ui_tooltip.h"  // uiTip: 悬浮提示自动换行(#2829)
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif

// 热键 ID
#define FCC_SCREENSHOT_HOTKEY_ID 0xFCC1

// main_dx11.cpp 提供（截屏模式查询命令行日志开关 --debug/--log 等）
void getAppArgs(int* outArgc, char*** outArgv);

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

// DX11 纹理管理接口（定义在 render_backend_dx11.cpp 中）
extern "C" void* dx11GetTextureSRV(uint32_t handle);
extern "C" uint32_t dx11CreateTexture(const uint8_t* rgba, int w, int h);
extern "C" void dx11DestroyTexture(uint32_t handle);
extern "C" void dx11UpdateTexture(uint32_t handle, const uint8_t* rgba, int w, int h);
// DX11 纹理绘制接口
void dx11DrawFullscreen(uint32_t texId, bool alphaBlend, bool flipY);

// 截屏模式直接创建D3D11纹理并注册到render::g_dx11Textures（供dx11DrawFullscreen使用）
namespace render {
    struct DX11Tex { ID3D11Texture2D* tex=nullptr; ID3D11ShaderResourceView* srv=nullptr; int w=0,h=0; bool dynamic=false; };
    extern std::unordered_map<uint32_t, DX11Tex> g_dx11Textures;
    extern uint32_t g_nextTexId;
}

static uint32_t s_createScreenshotTexture(const uint8_t* rgba, int w, int h) {
    if (!g_dx11.device || w <= 0 || h <= 0 || !rgba) return 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w; td.Height = (UINT)h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA srd = {};
    srd.pSysMem = rgba;
    srd.SysMemPitch = (UINT)(w * 4);
    render::DX11Tex e;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, &srd, &e.tex)))
        return 0;
    D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
    svd.Format = td.Format;
    svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    svd.Texture2D.MipLevels = 1;
    if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) {
        e.tex->Release();
        return 0;
    }
    e.w = w; e.h = h;
    uint32_t id = render::g_nextTexId++;
    render::g_dx11Textures[id] = e;
    return id;
}

// ============================================================================
// 注解数据结构
// ============================================================================
enum class AnnoType { Arrow, Line, Rect, Ellipse, Text, Brush };

struct Annotation {
    AnnoType type;
    float x1, y1, x2, y2;    // 屏幕坐标
    ImU32 color;
    float lineWidth;
    std::string text;
    std::vector<ImVec2> points;  // 画笔自由绘制点序列
    std::string fontFamily = "Microsoft YaHei UI";  // 文字字体
    float fontSize = 20.0f;  // 文字大小
};

// ============================================================================
// 截屏状态
// ============================================================================
enum class ScreenshotState {
    Selecting,   // 用户正在拖拽选择区域
    Selected,    // 已选好区域
    Editing      // 标注模式
};

// 选择模式：矩形拖拽 vs 窗口点击 vs 贝塞尔曲线 vs 魔术棒
enum class SelectMode {
    RectDrag,    // 左键拖拽矩形
    WindowPick,  // Ctrl+左键点击窗口
    Curve,       // 右键画贝塞尔曲线
    MagicWand    // Ctrl+右键魔术棒
};

// 截屏线框（屏幕坐标，不需要归一化）— 矩形和曲线统一
struct ShotCurve {
    std::vector<ImVec2> anchors;  // 控制点（屏幕坐标），矩形=4角
    bool isRect = false;          // true=矩形线框，false=曲线线框
};

struct ScreenshotCtx {
    // 截屏位图
    int     screenW = 0;
    int     screenH = 0;
    uint8_t* screenRGBA = nullptr;
    uint8_t* screenBGRA = nullptr;  // 预转换的 BGRA 数据（用于 UpdateSubresource）
    uint32_t screenTexId = 0;  // DX11 纹理ID

    // 选择区域
    ImVec2 selStart = {0, 0};
    ImVec2 selCur = {0, 0};
    bool   isDragging = false;
    bool   hasSelection = false;
    ImVec4 selRect = {0,0,0,0}; // x,y,w,h (归一化)

    // 标注
    std::vector<Annotation> annotations;
    AnnoType currentTool = AnnoType::Arrow;
    ImU32 currentColor = IM_COL32(255, 0, 0, 255);
    float currentLineWidth = 3.0f;
    bool isAnnotating = false;
    ImVec2 annoStart = {0,0};
    ImVec2 annoCur = {0,0};
    std::vector<ImVec2> brushPoints;  // 画笔正在绘制的点序列
    char textInput[512] = {};
    bool textInputActive = false;
    ImVec2 textPos = {0,0};
    std::string textFontFamily = "Microsoft YaHei UI";
    int textFontSize = 20;

    // 窗口
    HWND hwnd = nullptr;
    HINSTANCE hInst = nullptr;

    // 状态机
    ScreenshotState state = ScreenshotState::Selecting;

    // 选择模式
    SelectMode selectMode = SelectMode::RectDrag;

    // --- 贝塞尔曲线选择 ---
    std::vector<ShotCurve> curves;          // 所有曲线框
    bool isDrawingCurve = false;             // 右键正在绘制
    std::vector<ImVec2> curveDrawPoints;     // 右键绘制中的屏幕坐标点
    int hoverCurveIdx = -1;                  // 悬停的曲线索引
    int hoverAnchorIdx = -1;                 // 悬停的控制点索引
    int dragCurveIdx = -1;                   // 正在拖拽的曲线索引
    int dragAnchorIdx = -1;                  // 正在拖拽的控制点索引
    bool isDraggingCurveBody = false;        // 左键拖拽曲线整体
    ImVec2 dragCurveLastPos = {0,0};         // 拖拽曲线整体的上一次位置
    bool showCurveMenu = false;              // 右键菜单显示
    ImVec2 curveMenuPos = {0,0};            // 右键菜单位置
    int menuCurveIdx = -1;                   // 右键菜单对应的曲线
    // 曲线undo/redo
    std::vector<std::vector<ShotCurve>> curveUndoStack;
    std::vector<std::vector<ShotCurve>> curveRedoStack;
    // 曲线剪贴板
    std::vector<ShotCurve> curveClipboard;
    // 曲线选区缓存（外接矩形）
    bool hasCurveSelection = false;
    ImVec4 curveBBox = {0,0,0,0};

    // --- 帮助窗口 ---
    bool showHelp = true;
    ImVec4 helpWinRect = {0,0,0,0};  // 帮助窗口区域（排除被截取）

    // 提示
    bool showSavedMsg = false;
    bool showCopiedMsg = false;
    double msgTimer = 0;

    // DPI
    float dpiScale = 1.0f;

    // 退出标记
    bool shouldQuit = false;

    std::wstring lastSavedPath;
};

static ScreenshotCtx g_ctx;

// ============================================================================
// 曲线操作辅助函数（复用 curve.h 的 catmullRom/sampleClosedCurve/fitAnchors）
// ============================================================================
#include "curve.h"

// 截屏线框采样（屏幕坐标）
// 矩形线框: 4角anchor直接作为多边形顶点
// 曲线线框: 用catmullRom采样为平滑闭合曲线
static std::vector<ImVec2> sampleShotCurve(const ShotCurve& c, int segmentsPerArc = 24) {
    // 统一走 sampleClosedCurve — isRect 4角输入自动升级为每直角
    // 4控制点的贝塞尔结构后 CR 采样(直边/直角精确, 禁折线)
    return sampleClosedCurve(c.anchors, segmentsPerArc, c.isRect);
}
// overload for raw anchors (used by curve-only code paths)
static std::vector<ImVec2> sampleShotCurve(const std::vector<ImVec2>& anchors, int segmentsPerArc = 24) {
    return sampleClosedCurve(anchors, segmentsPerArc);
}

// 点是否在闭合多边形内（射线法）
static bool pointInPolygon(const ImVec2& pt, const std::vector<ImVec2>& poly) {
    int n = (int)poly.size();
    if (n < 3) return false;
    bool inside = false;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        float yi = poly[i].y, yj = poly[j].y;
        float xi = poly[i].x, xj = poly[j].x;
        if ((yi > pt.y) != (yj > pt.y)) {
            float xIntersect = (xj - xi) * (pt.y - yi) / (yj - yi) + xi;
            if (pt.x < xIntersect) inside = !inside;
        }
    }
    return inside;
}

// 计算曲线框外接矩形
static ImVec4 curveBoundingBox(const std::vector<ImVec2>& sampledPoints) {
    if (sampledPoints.empty()) return {0,0,0,0};
    float minX = sampledPoints[0].x, maxX = minX;
    float minY = sampledPoints[0].y, maxY = minY;
    for (auto& p : sampledPoints) {
        minX = std::min(minX, p.x); maxX = std::max(maxX, p.x);
        minY = std::min(minY, p.y); maxY = std::max(maxY, p.y);
    }
    return {minX, minY, maxX - minX, maxY - minY};
}

// 曲线undo/redo
static void pushCurveUndo() {
    g_ctx.curveUndoStack.push_back(g_ctx.curves);
    if (g_ctx.curveUndoStack.size() > 50) g_ctx.curveUndoStack.erase(g_ctx.curveUndoStack.begin());
    g_ctx.curveRedoStack.clear();
}
static bool curveUndo() {
    if (g_ctx.curveUndoStack.empty()) return false;
    g_ctx.curveRedoStack.push_back(g_ctx.curves);
    g_ctx.curves = g_ctx.curveUndoStack.back();
    g_ctx.curveUndoStack.pop_back();
    return true;
}
static bool curveRedo() {
    if (g_ctx.curveRedoStack.empty()) return false;
    g_ctx.curveUndoStack.push_back(g_ctx.curves);
    g_ctx.curves = g_ctx.curveRedoStack.back();
    g_ctx.curveRedoStack.pop_back();
    return true;
}

// 找到最近的控制点
static bool findNearestCurveAnchor(float mx, float my, float grabRadius,
                                    int& outCurveIdx, int& outAnchorIdx) {
    float grabR = g_config.bezierHandleRadius * g_ctx.dpiScale;
    float bestDist2 = grabR * grabR;
    bool found = false;
    for (size_t ci = 0; ci < g_ctx.curves.size(); ci++) {
        for (size_t ai = 0; ai < g_ctx.curves[ci].anchors.size(); ai++) {
            const ImVec2& a = g_ctx.curves[ci].anchors[ai];
            float dx = a.x - mx, dy = a.y - my;
            float d2 = dx * dx + dy * dy;
            if (d2 < bestDist2) {
                bestDist2 = d2;
                outCurveIdx = (int)ci;
                outAnchorIdx = (int)ai;
                found = true;
            }
        }
    }
    return found;
}

// 找到鼠标所在的线框（通过采样点hit-test）
static int findCurveAtPoint(float mx, float my) {
    for (int ci = (int)g_ctx.curves.size() - 1; ci >= 0; ci--) {
        auto samples = sampleShotCurve(g_ctx.curves[ci]);
        if (pointInPolygon(ImVec2(mx, my), samples))
            return ci;
    }
    return -1;
}

// ============================================================================
// 工具函数
// ============================================================================
static ImVec4 normalizeSelection(const ImVec2& s, const ImVec2& e) {
    float x1 = std::min(s.x, e.x);
    float y1 = std::min(s.y, e.y);
    float x2 = std::max(s.x, e.x);
    float y2 = std::max(s.y, e.y);
    return {x1, y1, x2 - x1, y2 - y1};
}

static bool pointInRect(float px, float py, const ImVec4& r) {
    return px >= r.x && px <= r.x + r.z && py >= r.y && py <= r.y + r.w;
}

// BGRA → RGBA swap + 强制 alpha=255（GDI BitBlt 32bit 输出第4字节X=0）
static void bgraToRgba(uint8_t* data, int w, int h) {
    for (int i = 0; i < w * h; i++) {
        std::swap(data[i*4], data[i*4+2]);
        data[i*4+3] = 255;
    }
}

// ============================================================================
// 截取全屏（多显示器虚拟桌面）
// ============================================================================
static bool captureScreen() {
    g_ctx.screenW = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    g_ctx.screenH = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    int xOrigin = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int yOrigin = GetSystemMetrics(SM_YVIRTUALSCREEN);

    HDC hdcScreen = GetDC(nullptr);
    HDC hdcMem = CreateCompatibleDC(hdcScreen);
    HBITMAP hBmp = CreateCompatibleBitmap(hdcScreen, g_ctx.screenW, g_ctx.screenH);
    HGDIOBJ oldObj = SelectObject(hdcMem, hBmp);

    BitBlt(hdcMem, 0, 0, g_ctx.screenW, g_ctx.screenH,
           hdcScreen, xOrigin, yOrigin, SRCCOPY);

    // 转为 RGBA
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = g_ctx.screenW;
    bi.bmiHeader.biHeight = -g_ctx.screenH; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    g_ctx.screenRGBA = new uint8_t[(size_t)g_ctx.screenW * g_ctx.screenH * 4];
    GetDIBits(hdcScreen, hBmp, 0, g_ctx.screenH, g_ctx.screenRGBA, &bi, DIB_RGB_COLORS);
    bgraToRgba(g_ctx.screenRGBA, g_ctx.screenW, g_ctx.screenH);

    SelectObject(hdcMem, oldObj);
    DeleteObject(hBmp);
    DeleteDC(hdcMem);
    ReleaseDC(nullptr, hdcScreen);

    return g_ctx.screenRGBA != nullptr;
}

// ============================================================================
// 保存/复制/编辑辅助函数
// ============================================================================
// ============================================================================
// 曲线选区像素输出：曲线内保留，曲线外透明，边缘AA柔化
// 画布为所有曲线外接矩形
// ============================================================================
static uint8_t* cropCurveSelectionWithAnnotations() {
    if (g_ctx.curves.empty()) return nullptr;

    // 1. 计算所有曲线采样点的全局外接矩形
    std::vector<std::vector<ImVec2>> allSamples;
    float minX = FLT_MAX, minY = FLT_MAX, maxX = -FLT_MAX, maxY = -FLT_MAX;
    for (auto& c : g_ctx.curves) {
        if (c.anchors.size() < 3) continue;
        auto pts = sampleShotCurve(c, 32);
        allSamples.push_back(pts);
        for (auto& p : pts) {
            minX = std::min(minX, p.x); minY = std::min(minY, p.y);
            maxX = std::max(maxX, p.x); maxY = std::max(maxY, p.y);
        }
    }
    if (allSamples.empty()) return nullptr;

    int sx = (int)floorf(minX), sy = (int)floorf(minY);
    int ex = (int)ceilf(maxX), ey = (int)ceilf(maxY);
    sx = std::max(0, sx); sy = std::max(0, sy);
    ex = std::min(g_ctx.screenW, ex); ey = std::min(g_ctx.screenH, ey);
    int sw = ex - sx, sh = ey - sy;
    if (sw <= 0 || sh <= 0) return nullptr;

    // 2. 构建mask（每像素: 是否在任何曲线内）
    // 用超采样（2x2子像素）实现AA
    const int SUB = 2; // 2x2 = 4 subpixels
    std::vector<float> mask((size_t)sw * sh, 0.0f); // 0~1 coverage

    for (auto& poly : allSamples) {
        // For each pixel, test subpixel centers against polygon
        for (int y = 0; y < sh; y++) {
            for (int x = 0; x < sw; x++) {
                float coverage = 0;
                for (int sy_i = 0; sy_i < SUB; sy_i++) {
                    for (int sx_i = 0; sx_i < SUB; sx_i++) {
                        float fx = sx + x + (sx_i + 0.5f) / SUB;
                        float fy = sy + y + (sy_i + 0.5f) / SUB;
                        if (pointInPolygon(ImVec2(fx, fy), poly))
                            coverage += 1.0f / (SUB * SUB);
                    }
                }
                mask[(size_t)y * sw + x] = std::max(mask[(size_t)y * sw + x], coverage);
            }
        }
    }

    // 3. 提取像素并应用alpha mask
    uint8_t* rgba = new uint8_t[(size_t)sw * sh * 4];
    for (int y = 0; y < sh; y++) {
        for (int x = 0; x < sw; x++) {
            int srcIdx = ((size_t)(sy + y) * g_ctx.screenW + (sx + x)) * 4;
            int dstIdx = ((size_t)y * sw + x) * 4;
            rgba[dstIdx]   = g_ctx.screenRGBA[srcIdx];
            rgba[dstIdx+1] = g_ctx.screenRGBA[srcIdx+1];
            rgba[dstIdx+2] = g_ctx.screenRGBA[srcIdx+2];
            float cov = mask[(size_t)y * sw + x];
            // AA柔化边缘：coverage平滑映射到alpha
            rgba[dstIdx+3] = (uint8_t)(cov * 255.0f);
        }
    }

    // 4. GDI绘制标注（与cropSelectionWithAnnotations相同逻辑）
    HDC hdc = GetDC(nullptr);
    HDC memDC = CreateCompatibleDC(hdc);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = sw;
    bi.bmiHeader.biHeight = -sh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HBITMAP memBmp = CreateCompatibleBitmap(hdc, sw, sh);
    HGDIOBJ oldBmp = SelectObject(memDC, memBmp);
    {
        uint8_t* bgra = new uint8_t[(size_t)sw * sh * 4];
        memcpy(bgra, rgba, (size_t)sw * sh * 4);
        for (int i = 0; i < sw * sh; i++)
            std::swap(bgra[i*4], bgra[i*4+2]);
        SetDIBits(hdc, memBmp, 0, sh, bgra, &bi, DIB_RGB_COLORS);
        delete[] bgra;
    }

    for (const auto& a : g_ctx.annotations) {
        float rx1 = a.x1 - sx, ry1 = a.y1 - sy;
        float rx2 = a.x2 - sx, ry2 = a.y2 - sy;
        COLORREF c = RGB((a.color >> 0) & 0xFF, (a.color >> 8) & 0xFF, (a.color >> 16) & 0xFF);
        HPEN pen = CreatePen(PS_SOLID, (int)a.lineWidth, c);
        HGDIOBJ oldPen = SelectObject(memDC, pen);
        switch (a.type) {
            case AnnoType::Line:
                MoveToEx(memDC, (int)rx1, (int)ry1, nullptr);
                LineTo(memDC, (int)rx2, (int)ry2);
                break;
            case AnnoType::Arrow: {
                MoveToEx(memDC, (int)rx1, (int)ry1, nullptr);
                LineTo(memDC, (int)rx2, (int)ry2);
                double angle = atan2((double)(ry2-ry1), (double)(rx2-rx1));
                int arrowLen = 12 + (int)a.lineWidth * 2;
                double a1 = angle + M_PI * 155.0 / 180.0;
                double a2 = angle - M_PI * 155.0 / 180.0;
                MoveToEx(memDC, (int)rx2, (int)ry2, nullptr);
                LineTo(memDC, (int)(rx2+cos(a1)*arrowLen), (int)(ry2+sin(a1)*arrowLen));
                MoveToEx(memDC, (int)rx2, (int)ry2, nullptr);
                LineTo(memDC, (int)(rx2+cos(a2)*arrowLen), (int)(ry2+sin(a2)*arrowLen));
                break;
            }
            case AnnoType::Rect: {
                HGDIOBJ oldB = SelectObject(memDC, GetStockObject(NULL_BRUSH));
                Rectangle(memDC, std::min((int)rx1,(int)rx2), std::min((int)ry1,(int)ry2),
                          std::max((int)rx1,(int)rx2), std::max((int)ry1,(int)ry2));
                SelectObject(memDC, oldB);
                break;
            }
            case AnnoType::Ellipse: {
                HGDIOBJ oldB = SelectObject(memDC, GetStockObject(NULL_BRUSH));
                Ellipse(memDC, std::min((int)rx1,(int)rx2), std::min((int)ry1,(int)ry2),
                        std::max((int)rx1,(int)rx2)+1, std::max((int)ry1,(int)ry2)+1);
                SelectObject(memDC, oldB);
                break;
            }
            case AnnoType::Brush: {
                if (a.points.size() >= 2) {
                    std::vector<POINT> pts(a.points.size());
                    for (size_t i = 0; i < a.points.size(); i++) {
                        pts[i].x = (LONG)(a.points[i].x - sx);
                        pts[i].y = (LONG)(a.points[i].y - sy);
                    }
                    Polyline(memDC, pts.data(), (int)pts.size());
                }
                break;
            }
            case AnnoType::Text: {
                SetBkMode(memDC, TRANSPARENT);
                SetTextColor(memDC, c);
                int wlen0 = MultiByteToWideChar(CP_UTF8, 0, a.fontFamily.c_str(), -1, nullptr, 0);
                std::wstring wf(wlen0, 0);
                MultiByteToWideChar(CP_UTF8, 0, a.fontFamily.c_str(), -1, wf.data(), wlen0);
                HFONT tf = CreateFontW((int)a.fontSize, 0, 0, 0, FW_NORMAL, 0, 0, 0,
                    DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, wf.c_str());
                HGDIOBJ oldTf = SelectObject(memDC, tf);
                RECT tr = {(int)rx1, (int)ry1, sw, sh};
                int wlen = MultiByteToWideChar(CP_UTF8, 0, a.text.c_str(), -1, nullptr, 0);
                std::wstring wt(wlen, 0);
                MultiByteToWideChar(CP_UTF8, 0, a.text.c_str(), -1, wt.data(), wlen);
                DrawTextW(memDC, wt.c_str(), -1, &tr, DT_LEFT | DT_TOP | DT_WORDBREAK);
                SelectObject(memDC, oldTf);
                DeleteObject(tf);
                break;
            }
        }
        SelectObject(memDC, oldPen);
        DeleteObject(pen);
    }

    // Read back with GDI annotations (preserving alpha from mask)
    // GDI GetDIBits will overwrite alpha, so we need to merge
    {
        uint8_t* gdiOut = new uint8_t[(size_t)sw * sh * 4];
        GetDIBits(hdc, memBmp, 0, sh, gdiOut, &bi, DIB_RGB_COLORS);
        bgraToRgba(gdiOut, sw, sh);
        // Merge: keep RGB from GDI (includes annotations), alpha from mask
        for (int i = 0; i < sw * sh; i++) {
            rgba[i*4]   = gdiOut[i*4];
            rgba[i*4+1] = gdiOut[i*4+1];
            rgba[i*4+2] = gdiOut[i*4+2];
            // alpha stays from mask (rgba[i*4+3])
        }
        delete[] gdiOut;
    }

    SelectObject(memDC, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDC);
    ReleaseDC(nullptr, hdc);

    return rgba;
}

// Store curve selection bbox for save/copy functions
static ImVec4 g_curveOutBBox = {0,0,0,0};

static uint8_t* cropSelectionWithAnnotations() {
    int sx = (int)g_ctx.selRect.x;
    int sy = (int)g_ctx.selRect.y;
    int sw = (int)g_ctx.selRect.z;
    int sh = (int)g_ctx.selRect.w;
    if (sw <= 0 || sh <= 0) return nullptr;

    uint8_t* rgba = new uint8_t[(size_t)sw * sh * 4];
    for (int y = 0; y < sh; y++) {
        memcpy(rgba + (size_t)y * sw * 4,
               g_ctx.screenRGBA + ((size_t)(sy + y) * g_ctx.screenW + sx) * 4,
               (size_t)sw * 4);
    }

    // GDI 绘制标注到 rgba
    HDC hdc = GetDC(nullptr);
    HDC memDC = CreateCompatibleDC(hdc);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = sw;
    bi.bmiHeader.biHeight = -sh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HBITMAP memBmp = CreateCompatibleBitmap(hdc, sw, sh);
    HGDIOBJ oldBmp = SelectObject(memDC, memBmp);
    // GDI SetDIBits 期望 BGRA 字节序，但 rgba 是 RGBA，需先转换
    // 用临时缓冲区避免修改原始数据
    {
        uint8_t* bgra = new uint8_t[(size_t)sw * sh * 4];
        memcpy(bgra, rgba, (size_t)sw * sh * 4);
        for (int i = 0; i < sw * sh; i++)
            std::swap(bgra[i*4], bgra[i*4+2]);
        SetDIBits(hdc, memBmp, 0, sh, bgra, &bi, DIB_RGB_COLORS);
        delete[] bgra;
    }

    for (const auto& a : g_ctx.annotations) {
        float rx1 = a.x1 - sx, ry1 = a.y1 - sy;
        float rx2 = a.x2 - sx, ry2 = a.y2 - sy;
        COLORREF c = RGB((a.color >> 0) & 0xFF, (a.color >> 8) & 0xFF, (a.color >> 16) & 0xFF);
        HPEN pen = CreatePen(PS_SOLID, (int)a.lineWidth, c);
        HGDIOBJ oldPen = SelectObject(memDC, pen);
        switch (a.type) {
            case AnnoType::Line:
                MoveToEx(memDC, (int)rx1, (int)ry1, nullptr);
                LineTo(memDC, (int)rx2, (int)ry2);
                break;
            case AnnoType::Arrow: {
                MoveToEx(memDC, (int)rx1, (int)ry1, nullptr);
                LineTo(memDC, (int)rx2, (int)ry2);
                double angle = atan2((double)(ry2-ry1), (double)(rx2-rx1));
                int arrowLen = 12 + (int)a.lineWidth * 2;
                double a1 = angle + M_PI * 155.0 / 180.0;
                double a2 = angle - M_PI * 155.0 / 180.0;
                MoveToEx(memDC, (int)rx2, (int)ry2, nullptr);
                LineTo(memDC, (int)(rx2+cos(a1)*arrowLen), (int)(ry2+sin(a1)*arrowLen));
                MoveToEx(memDC, (int)rx2, (int)ry2, nullptr);
                LineTo(memDC, (int)(rx2+cos(a2)*arrowLen), (int)(ry2+sin(a2)*arrowLen));
                break;
            }
            case AnnoType::Rect: {
                HGDIOBJ oldB = SelectObject(memDC, GetStockObject(NULL_BRUSH));
                Rectangle(memDC, std::min((int)rx1,(int)rx2), std::min((int)ry1,(int)ry2),
                          std::max((int)rx1,(int)rx2), std::max((int)ry1,(int)ry2));
                SelectObject(memDC, oldB);
                break;
            }
            case AnnoType::Ellipse: {
                HGDIOBJ oldB = SelectObject(memDC, GetStockObject(NULL_BRUSH));
                Ellipse(memDC, std::min((int)rx1,(int)rx2), std::min((int)ry1,(int)ry2),
                        std::max((int)rx1,(int)rx2)+1, std::max((int)ry1,(int)ry2)+1);
                SelectObject(memDC, oldB);
                break;
            }
            case AnnoType::Brush: {
                // 用Polyline或逐段LineTo绘制自由曲线
                if (a.points.size() >= 2) {
                    std::vector<POINT> pts(a.points.size());
                    for (size_t i = 0; i < a.points.size(); i++) {
                        pts[i].x = (LONG)(a.points[i].x - sx);
                        pts[i].y = (LONG)(a.points[i].y - sy);
                    }
                    Polyline(memDC, pts.data(), (int)pts.size());
                }
                break;
            }
            case AnnoType::Text: {
                SetBkMode(memDC, TRANSPARENT);
                SetTextColor(memDC, c);
                HFONT tf = CreateFontW(20, 0, 0, 0, FW_NORMAL, 0, 0, 0,
                    DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
                HGDIOBJ oldTf = SelectObject(memDC, tf);
                RECT tr = {(int)rx1, (int)ry1, sw, sh};
                // wide string
                int wlen = MultiByteToWideChar(CP_UTF8, 0, a.text.c_str(), -1, nullptr, 0);
                std::wstring wt(wlen, 0);
                MultiByteToWideChar(CP_UTF8, 0, a.text.c_str(), -1, wt.data(), wlen);
                DrawTextW(memDC, wt.c_str(), -1, &tr, DT_LEFT | DT_TOP | DT_WORDBREAK);
                SelectObject(memDC, oldTf);
                DeleteObject(tf);
                break;
            }
        }
        SelectObject(memDC, oldPen);
        DeleteObject(pen);
    }

    GetDIBits(hdc, memBmp, 0, sh, rgba, &bi, DIB_RGB_COLORS);
    bgraToRgba(rgba, sw, sh);

    SelectObject(memDC, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDC);
    ReleaseDC(nullptr, hdc);

    return rgba;
}

static bool saveSelectionToImage(const std::wstring& path) {
    bool useCurve = !g_ctx.curves.empty();
    int sw, sh;
    uint8_t* rgba;

    if (useCurve) {
        // Compute bbox from curves
        float minX = FLT_MAX, minY = FLT_MAX, maxX = -FLT_MAX, maxY = -FLT_MAX;
        for (auto& c : g_ctx.curves) {
            if (c.anchors.size() < 3) continue;
            auto pts = sampleShotCurve(c, 32);
            for (auto& p : pts) {
                minX = std::min(minX, p.x); minY = std::min(minY, p.y);
                maxX = std::max(maxX, p.x); maxY = std::max(maxY, p.y);
            }
        }
        sw = (int)ceilf(maxX) - (int)floorf(minX);
        sh = (int)ceilf(maxY) - (int)floorf(minY);
        if (sw <= 0 || sh <= 0) return false;
        rgba = cropCurveSelectionWithAnnotations();
    } else {
        sw = (int)g_ctx.selRect.z;
        sh = (int)g_ctx.selRect.w;
        if (sw <= 0 || sh <= 0) return false;
        rgba = cropSelectionWithAnnotations();
    }
    if (!rgba) return false;

    std::wstring ext = path.substr(path.find_last_of(L'.'));
    for (auto& ch : ext) ch = towlower(ch);
    std::string pathUtf8 = std::filesystem::path(path).string();

    int ok = 0;
    if (ext == L".jpg" || ext == L".jpeg")
        ok = stbi_write_jpg(pathUtf8.c_str(), sw, sh, 4, rgba, 95);
    else
        ok = stbi_write_png(pathUtf8.c_str(), sw, sh, 4, rgba, sw * 4);

    delete[] rgba;
    return ok != 0;
}

static bool copySelectionToClipboard() {
    bool useCurve = !g_ctx.curves.empty();
    int sw, sh;
    uint8_t* rgba;

    if (useCurve) {
        float minX = FLT_MAX, minY = FLT_MAX, maxX = -FLT_MAX, maxY = -FLT_MAX;
        for (auto& c : g_ctx.curves) {
            if (c.anchors.size() < 3) continue;
            auto pts = sampleShotCurve(c, 32);
            for (auto& p : pts) {
                minX = std::min(minX, p.x); minY = std::min(minY, p.y);
                maxX = std::max(maxX, p.x); maxY = std::max(maxY, p.y);
            }
        }
        sw = (int)ceilf(maxX) - (int)floorf(minX);
        sh = (int)ceilf(maxY) - (int)floorf(minY);
        if (sw <= 0 || sh <= 0) return false;
        rgba = cropCurveSelectionWithAnnotations();
    } else {
        sw = (int)g_ctx.selRect.z;
        sh = (int)g_ctx.selRect.w;
        if (sw <= 0 || sh <= 0) return false;
        rgba = cropSelectionWithAnnotations();
    }
    if (!rgba) return false;

    // Check if image has transparency (alpha < 255)
    bool hasAlpha = false;
    for (int i = 0; i < sw * sh; i++) {
        if (rgba[i * 4 + 3] < 255) { hasAlpha = true; break; }
    }

    if (!OpenClipboard(g_ctx.hwnd)) { delete[] rgba; return false; }
    EmptyClipboard();

    if (hasAlpha) {
        // For transparency: provide both PNG format (modern) and 32-bit CF_DIB
        // 1. PNG format: write to temp file, read back
        wchar_t tempPath[MAX_PATH];
        GetTempPathW(MAX_PATH, tempPath);
        wchar_t tempPng[MAX_PATH];
        swprintf_s(tempPng, L"%sfcc_clip_%d.png", tempPath, (int)GetTickCount());
        std::string tempPngA = std::filesystem::path(tempPng).string();
        if (stbi_write_png(tempPngA.c_str(), sw, sh, 4, rgba, sw * 4)) {
            // Read file into memory
            FILE* fp = nullptr;
            fopen_s(&fp, tempPngA.c_str(), "rb");
            if (fp) {
                fseek(fp, 0, SEEK_END);
                long pngSize = ftell(fp);
                fseek(fp, 0, SEEK_SET);
                if (pngSize > 0) {
                    uint8_t* pngData = (uint8_t*)malloc(pngSize);
                    if (pngData && fread(pngData, 1, pngSize, fp) == (size_t)pngSize) {
                        UINT pngFmt = RegisterClipboardFormatA("PNG");
                        if (pngFmt) {
                            HGLOBAL hPng = GlobalAlloc(GMEM_MOVEABLE, pngSize);
                            if (hPng) {
                                memcpy(GlobalLock(hPng), pngData, pngSize);
                                GlobalUnlock(hPng);
                                SetClipboardData(pngFmt, hPng);
                            }
                        }
                    }
                    if (pngData) free(pngData);
                }
                fclose(fp);
                _wremove(tempPng);
            }
        }
        // 2. 32-bit CF_DIB — pre-composite alpha onto white background
        //    Apps like Windows Paint (mspaint) ignore alpha, so we blend transparent areas with white
        int rowSize32 = sw * 4; // 32-bit is always DWORD-aligned
        size_t dibSize = sizeof(BITMAPINFOHEADER) + (size_t)rowSize32 * sh;
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, dibSize);
        if (hMem) {
            uint8_t* p = (uint8_t*)GlobalLock(hMem);
            BITMAPINFOHEADER* bih = (BITMAPINFOHEADER*)p;
            bih->biSize = sizeof(BITMAPINFOHEADER);
            bih->biWidth = sw;
            bih->biHeight = sh;
            bih->biPlanes = 1;
            bih->biBitCount = 32;
            bih->biCompression = BI_RGB;
            bih->biSizeImage = (DWORD)((size_t)rowSize32 * sh);
            bih->biXPelsPerMeter = 0;
            bih->biYPelsPerMeter = 0;
            bih->biClrUsed = 0;
            bih->biClrImportant = 0;
            uint8_t* dst = p + sizeof(BITMAPINFOHEADER);
            for (int y = sh - 1; y >= 0; y--) {
                for (int x = 0; x < sw; x++) {
                    const uint8_t* px = rgba + (y * sw + x) * 4;
                    uint8_t a = px[3];
                    // Pre-composite onto white: result = src*alpha/255 + white*(1-alpha/255)
                    dst[x * 4]     = (uint8_t)((px[2] * a + 255 * (255 - a) + 127) / 255); // B
                    dst[x * 4 + 1] = (uint8_t)((px[1] * a + 255 * (255 - a) + 127) / 255); // G
                    dst[x * 4 + 2] = (uint8_t)((px[0] * a + 255 * (255 - a) + 127) / 255); // R
                    dst[x * 4 + 3] = 255; // A: fully opaque (white background)
                }
                dst += rowSize32;
            }
            GlobalUnlock(hMem);
            SetClipboardData(CF_DIB, hMem);
        }
    } else {
        // No transparency: standard 24-bit CF_DIB
        int rowSize = ((sw * 3 + 3) / 4) * 4;
        size_t dibSize = sizeof(BITMAPINFOHEADER) + (size_t)rowSize * sh;
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, dibSize);
        if (!hMem) { CloseClipboard(); delete[] rgba; return false; }
        uint8_t* p = (uint8_t*)GlobalLock(hMem);
        BITMAPINFOHEADER* bih = (BITMAPINFOHEADER*)p;
        bih->biSize = sizeof(BITMAPINFOHEADER);
        bih->biWidth = sw;
        bih->biHeight = sh;
        bih->biPlanes = 1;
        bih->biBitCount = 24;
        bih->biCompression = BI_RGB;
        bih->biSizeImage = (DWORD)((size_t)rowSize * sh);
        bih->biXPelsPerMeter = 0;
        bih->biYPelsPerMeter = 0;
        bih->biClrUsed = 0;
        bih->biClrImportant = 0;
        uint8_t* dst = p + sizeof(BITMAPINFOHEADER);
        for (int y = sh - 1; y >= 0; y--) {
            for (int x = 0; x < sw; x++) {
                const uint8_t* px = rgba + (y * sw + x) * 4;
                dst[x * 3] = px[2];
                dst[x * 3 + 1] = px[1];
                dst[x * 3 + 2] = px[0];
            }
            dst += rowSize;
        }
        GlobalUnlock(hMem);
        SetClipboardData(CF_DIB, hMem);
    }

    CloseClipboard();
    delete[] rgba;
    return true;
}

static bool openInSystemEditor() {
    wchar_t tempPath[MAX_PATH];
    GetTempPathW(MAX_PATH, tempPath);
    auto now = std::chrono::system_clock::now();
    time_t t = std::chrono::system_clock::to_time_t(now);
    struct tm lt; localtime_s(&lt, &t);
    wchar_t filename[MAX_PATH];
    swprintf_s(filename, L"%sfcc_screenshot_%04d%02d%02d_%02d%02d%02d.png",
               tempPath, lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
               lt.tm_hour, lt.tm_min, lt.tm_sec);

    if (!saveSelectionToImage(filename)) return false;
    g_ctx.lastSavedPath = filename;

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.hwnd = g_ctx.hwnd;
    sei.lpVerb = L"edit";
    sei.lpFile = filename;
    sei.nShow = SW_SHOWNORMAL;

    if (!ShellExecuteExW(&sei) || (intptr_t)sei.hInstApp <= 32) {
        sei.lpVerb = L"open";
        sei.fMask = 0;
        if (!ShellExecuteExW(&sei) || (intptr_t)sei.hInstApp <= 32)
            return false;
    }
    return true;
}

// ============================================================================
// ImGui 截屏渲染
// ============================================================================

// 绘制标注（ImGui 坐标 = 屏幕坐标，因为窗口全屏）
static void drawAnnotation(ImDrawList* dl, const Annotation& a) {
    switch (a.type) {
        case AnnoType::Line:
            dl->AddLine(ImVec2(a.x1, a.y1), ImVec2(a.x2, a.y2), a.color, a.lineWidth);
            break;
        case AnnoType::Arrow: {
            dl->AddLine(ImVec2(a.x1, a.y1), ImVec2(a.x2, a.y2), a.color, a.lineWidth);
            float dx = a.x2 - a.x1, dy = a.y2 - a.y1;
            float len = sqrtf(dx*dx + dy*dy);
            if (len > 1) {
                float ux = dx / len, uy = dy / len;
                float arrowLen = 12 + a.lineWidth * 2;
                float px = -uy, py = ux; // perpendicular
                ImVec2 tip(a.x2, a.y2);
                ImVec2 w1(a.x2 - ux * arrowLen + px * arrowLen * 0.4f,
                          a.y2 - uy * arrowLen + py * arrowLen * 0.4f);
                ImVec2 w2(a.x2 - ux * arrowLen - px * arrowLen * 0.4f,
                          a.y2 - uy * arrowLen - py * arrowLen * 0.4f);
                dl->AddTriangleFilled(tip, w1, w2, a.color);
            }
            break;
        }
        case AnnoType::Rect:
            dl->AddRect(ImVec2(std::min(a.x1,a.x2), std::min(a.y1,a.y2)),
                        ImVec2(std::max(a.x1,a.x2), std::max(a.y1,a.y2)),
                        a.color, 0, a.lineWidth, 0);
            break;
        case AnnoType::Text: {
            // 按需加载字体（懒加载），fallback to default
            ImFont* font = ImGui::GetFont();
            if (!a.fontFamily.empty()) {
                ImFont* f = ensureFontLoaded(a.fontFamily);
                if (f) font = f;
            }
            dl->AddText(font, a.fontSize, ImVec2(a.x1, a.y1), a.color, a.text.c_str());
            break;
        }
        case AnnoType::Brush: {
            if (a.points.size() < 2) break;
            for (size_t i = 1; i < a.points.size(); i++)
                dl->AddLine(a.points[i - 1], a.points[i], a.color, a.lineWidth);
            dl->AddCircleFilled(a.points[0], a.lineWidth * 0.5f, a.color);
            dl->AddCircleFilled(a.points.back(), a.lineWidth * 0.5f, a.color);
            break;
        }
        case AnnoType::Ellipse: {
            // 使用PathArcFast绘制椭圆
            ImVec2 cmin(std::min(a.x1, a.x2), std::min(a.y1, a.y2));
            ImVec2 cmax(std::max(a.x1, a.x2), std::max(a.y1, a.y2));
            float cx = (cmin.x + cmax.x) * 0.5f;
            float cy = (cmin.y + cmax.y) * 0.5f;
            float rx = (cmax.x - cmin.x) * 0.5f;
            float ry = (cmax.y - cmin.y) * 0.5f;
            if (rx > 0.5f && ry > 0.5f) {
                const int NUM_SEG = 48;
                dl->PathClear();
                for (int i = 0; i < NUM_SEG; i++) {
                    float ang = (float)i / NUM_SEG * 2.0f * (float)M_PI;
                    dl->PathLineTo(ImVec2(cx + cosf(ang) * rx, cy + sinf(ang) * ry));
                }
                dl->PathStroke(a.color, a.lineWidth, ImDrawFlags_Closed);
            }
            break;
        }
    }
}

// 颜色主题
// ===== Professional Screenshot Color Palette (Snipaste-inspired) =====
static const ImU32 MASK_COL = IM_COL32(0, 0, 0, 120);
static const ImU32 BORDER_OUTER = IM_COL32(0, 0, 0, 200);    // selection outer shadow
static const ImU32 BORDER_INNER = IM_COL32(255, 255, 255, 255); // selection white border
static const ImU32 HANDLE_COL = IM_COL32(255, 255, 255, 255);  // resize handle fill
static const ImU32 HANDLE_BORDER = IM_COL32(0, 120, 215, 255);  // resize handle border accent
static const ImU32 ACCENT_COL = IM_COL32(0, 120, 215, 255);   // accent blue
static const ImU32 ACCENT_DIM = IM_COL32(0, 90, 170, 255);    // accent dimmer
static const ImU32 TOOLBAR_BG = IM_COL32(32, 32, 38, 250);
static const ImU32 TOOLBAR_BORDER = IM_COL32(55, 55, 65, 255);
static const ImU32 TOOLBAR_SHADOW = IM_COL32(0, 0, 0, 100);
static const ImU32 BTN_HOVER = IM_COL32(55, 55, 65, 255);
static const ImU32 BTN_ACTIVE = IM_COL32(0, 120, 215, 255);
static const ImU32 LABEL_BG = IM_COL32(0, 0, 0, 200);
static const ImU32 MAG_BORDER = IM_COL32(100, 100, 110, 255);
static const ImU32 MAG_BG = IM_COL32(20, 20, 24, 255);
static const ImU32 MAG_CROSS = IM_COL32(255, 255, 255, 100);
static const ImU32 MAG_CENTER_BOX = IM_COL32(0, 120, 215, 200);
// ============================================================================
// Professional Screenshot UI (Snipaste-inspired)
// ============================================================================

// --- Magnifier with GPU texture sampling ---
static void drawMagnifier(ImDrawList* dl, const ImVec2& mouse) {
    if (!g_ctx.screenRGBA || g_ctx.screenW <= 0 || g_ctx.screenH <= 0) return;
    int mx = (int)mouse.x, my = (int)mouse.y;
    if (mx < 0 || my < 0 || mx >= g_ctx.screenW || my >= g_ctx.screenH) return;

    float d = g_ctx.dpiScale;
    float magSize = 144.0f * d;
    float zoom = 8.0f;
    int sampleRadius = (int)(magSize / zoom / 2.0f);

    // Position: right-bottom of cursor, flip if near screen edge
    ImVec2 pos(mx + 20 * d, my + 20 * d);
    if (pos.x + magSize > g_ctx.screenW) pos.x = mx - magSize - 20 * d;
    if (pos.y + magSize > g_ctx.screenH) pos.y = my - magSize - 20 * d;
    if (pos.x < 0) pos.x = 0;
    if (pos.y < 0) pos.y = 0;

    // Shadow
    dl->AddRectFilled(ImVec2(pos.x + 2, pos.y + 2),
                      ImVec2(pos.x + magSize + 2, pos.y + magSize + 2),
                      IM_COL32(0, 0, 0, 80), 8.0f);
    // Background (in case source has alpha)
    dl->AddRectFilled(pos, ImVec2(pos.x + magSize, pos.y + magSize),
                      MAG_BG, 6.0f);

    // Pixel-sampled enlarged view (optimized: row-based memcpy)
    int sx0 = mx - sampleRadius, sy0 = my - sampleRadius;
    float pixSize = zoom;

    for (int dy = 0; dy < sampleRadius * 2; dy++) {
        int sy = sy0 + dy;
        if (sy < 0) sy = 0;
        if (sy >= g_ctx.screenH) sy = g_ctx.screenH - 1;
        for (int dx = 0; dx < sampleRadius * 2; dx++) {
            int sx = sx0 + dx;
            if (sx < 0) sx = 0;
            if (sx >= g_ctx.screenW) sx = g_ctx.screenW - 1;
            const uint8_t* px = g_ctx.screenRGBA + ((size_t)sy * g_ctx.screenW + sx) * 4;
            ImU32 col = IM_COL32(px[0], px[1], px[2], 255);
            float x0 = pos.x + dx * pixSize, y0 = pos.y + dy * pixSize;
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pixSize + 1, y0 + pixSize + 1), col);
        }
    }

    // Crosshair lines
    float cx = pos.x + magSize * 0.5f, cy = pos.y + magSize * 0.5f;
    dl->AddLine(ImVec2(cx, pos.y), ImVec2(cx, pos.y + magSize), MAG_CROSS, 1.0f);
    dl->AddLine(ImVec2(pos.x, cy), ImVec2(pos.x + magSize, cy), MAG_CROSS, 1.0f);

    // Center pixel highlight box
    float halfPix = pixSize * 0.5f;
    dl->AddRect(ImVec2(cx - halfPix, cy - halfPix),
                ImVec2(cx + halfPix + 1, cy + halfPix + 1),
                MAG_CENTER_BOX, 0, 2.0f, 0);

    // Border
    dl->AddRect(pos, ImVec2(pos.x + magSize, pos.y + magSize),
                MAG_BORDER, 6.0f, 2.0f, 0);

    // Coordinate + RGB label
    const uint8_t* cpx = g_ctx.screenRGBA + ((size_t)my * g_ctx.screenW + mx) * 4;
    char info[128];
    snprintf(info, sizeof(info), "%d, %d  RGB(%d, %d, %d)", mx, my, cpx[0], cpx[1], cpx[2]);
    ImVec2 ts = ImGui::CalcTextSize(info);
    float labelW = ts.x + 12 * d, labelH = ts.y + 6 * d;
    float labelY = pos.y + magSize + 4 * d;
    if (labelY + labelH > g_ctx.screenH) labelY = pos.y - labelH - 4 * d;
    dl->AddRectFilled(ImVec2(pos.x, labelY), ImVec2(pos.x + labelW, labelY + labelH),
                      LABEL_BG, 4.0f);
    dl->AddText(ImVec2(pos.x + 6 * d, labelY + 3 * d),
                IM_COL32(255, 255, 255, 240), info);
}

// --- Resize handle hit-testing ---
enum class HandleId { None, TL, TM, TR, ML, MR, BL, BM, BR, Body };

static const float HANDLE_SIZE = 10.0f;

static ImVec4 getHandleRect(HandleId id, const ImVec4& r) {
    float hs = HANDLE_SIZE;
    float cx = r.x + r.z * 0.5f, cy = r.y + r.w * 0.5f;
    switch (id) {
        case HandleId::TL: return {r.x - hs*0.5f, r.y - hs*0.5f, hs, hs};
        case HandleId::TM: return {cx - hs*0.5f, r.y - hs*0.5f, hs, hs};
        case HandleId::TR: return {r.x + r.z - hs*0.5f, r.y - hs*0.5f, hs, hs};
        case HandleId::ML: return {r.x - hs*0.5f, cy - hs*0.5f, hs, hs};
        case HandleId::MR: return {r.x + r.z - hs*0.5f, cy - hs*0.5f, hs, hs};
        case HandleId::BL: return {r.x - hs*0.5f, r.y + r.w - hs*0.5f, hs, hs};
        case HandleId::BM: return {cx - hs*0.5f, r.y + r.w - hs*0.5f, hs, hs};
        case HandleId::BR: return {r.x + r.z - hs*0.5f, r.y + r.w - hs*0.5f, hs, hs};
        default: return {0, 0, 0, 0};
    }
}

static HandleId hitTestHandles(const ImVec2& mouse, const ImVec4& r) {
    HandleId handles[] = {HandleId::TL, HandleId::TM, HandleId::TR,
                          HandleId::ML, HandleId::MR,
                          HandleId::BL, HandleId::BM, HandleId::BR};
    for (auto h : handles) {
        ImVec4 hr = getHandleRect(h, r);
        if (pointInRect(mouse.x, mouse.y, hr)) return h;
    }
    if (pointInRect(mouse.x, mouse.y, r)) return HandleId::Body;
    return HandleId::None;
}

// Use explicit wide resource IDs for LoadCursorW compatibility
static int cursorResId(HandleId id) {
    switch (id) {
        case HandleId::TL: case HandleId::BR: return 32642; // IDC_SIZENWSE
        case HandleId::TR: case HandleId::BL: return 32643; // IDC_SIZENESW
        case HandleId::TM: case HandleId::BM: return 32645; // IDC_SIZENS
        case HandleId::ML: case HandleId::MR: return 32644; // IDC_SIZEWE
        case HandleId::Body: return 32646; // IDC_SIZEALL
        default: return 32512; // IDC_ARROW
    }
}

// Draw 8 resize handles on selection
static void drawHandles(ImDrawList* dl, const ImVec4& r) {
    HandleId handles[] = {HandleId::TL, HandleId::TM, HandleId::TR,
                          HandleId::ML, HandleId::MR,
                          HandleId::BL, HandleId::BM, HandleId::BR};
    for (auto h : handles) {
        ImVec4 hr = getHandleRect(h, r);
        dl->AddRectFilled(ImVec2(hr.x, hr.y), ImVec2(hr.x + hr.z, hr.y + hr.w),
                          HANDLE_COL);
        dl->AddRect(ImVec2(hr.x, hr.y), ImVec2(hr.x + hr.z, hr.y + hr.w),
                    HANDLE_BORDER, 0, 1.0f, 0);
    }
}

// Draw size label near selection
static void drawSizeLabel(ImDrawList* dl, const ImVec4& r) {
    if (r.z < 2 || r.w < 2) return;
    char sizeText[64];
    snprintf(sizeText, sizeof(sizeText), "%d x %d", (int)r.z, (int)r.w);
    ImVec2 ts = ImGui::CalcTextSize(sizeText);
    float pw = ts.x + 12, ph = ts.y + 6;
    float tx = r.x + r.z - pw, ty = r.y - ph - 6;
    if (ty < 2) ty = r.y + 6;
    if (tx < 2) tx = r.x + 2;
    // Shadow + bg + text
    dl->AddRectFilled(ImVec2(tx + 1, ty + 1), ImVec2(tx + pw + 1, ty + ph + 1),
                      IM_COL32(0, 0, 0, 100), 4.0f);
    dl->AddRectFilled(ImVec2(tx, ty), ImVec2(tx + pw, ty + ph),
                      LABEL_BG, 4.0f);
    dl->AddText(ImVec2(tx + 6, ty + 3), IM_COL32(255, 255, 255, 255), sizeText);
}

// --- Toolbar button helper ---
static bool toolbarButton(const char* id, const char* icon, const char* tooltip,
                          bool selected, ImU32 accentColor, ImVec2 size) {
    if (selected) {
        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(0, 120, 215, 255));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(0, 140, 240, 255));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(0, 100, 190, 255));
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 255, 255, 255));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, BTN_HOVER);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(80, 80, 90, 255));
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(220, 220, 230, 255));
    }
    // Center text vertically: use empty button + manual text rendering
    ImVec2 pos = ImGui::GetCursorScreenPos();
    // Draw the button background (empty label to avoid double text)
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));
    // Use unique ID for the button
    ImGui::PushID(id);
    bool clicked = ImGui::Button("", size);
    ImGui::PopID();
    ImGui::PopStyleVar();
    // Overlay text centered on the button
    if (id && id[0]) {
        ImVec2 textSize = ImGui::CalcTextSize(id);
        float textX = pos.x + (size.x - textSize.x) * 0.5f;
        float textY = pos.y + (size.y - textSize.y) * 0.5f;
        ImU32 textColor = selected ? IM_COL32(255, 255, 255, 255) : IM_COL32(220, 220, 230, 255);
        ImGui::GetWindowDrawList()->AddText(ImVec2(textX, textY), textColor, id);
    }
    if (ImGui::IsItemHovered()) uiTip("%s", tooltip);
    ImGui::PopStyleColor(4);
    return clicked;
}

// Color swatch button
static bool colorSwatch(ImU32 color, bool selected, float size) {
    float r = ((color >> 0) & 0xFF) / 255.0f;
    float g = ((color >> 8) & 0xFF) / 255.0f;
    float b = ((color >> 16) & 0xFF) / 255.0f;
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(r, g, b, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(r * 0.8f + 0.2f, g * 0.8f + 0.2f, b * 0.8f + 0.2f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(r * 0.6f, g * 0.6f, b * 0.6f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, selected ? 3.0f : 16.0f);
    char id[16]; snprintf(id, sizeof(id), "##col_%08X", color);
    bool clicked = ImGui::Button(id, ImVec2(size, size));
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);
    return clicked;
}

// ============================================================================
// Render Screenshot UI
// ============================================================================
static int g_dragHandle = (int)HandleId::None;  // current dragging handle
static ImVec2 g_dragStartMouse = {0, 0};
static ImVec4 g_dragStartRect = {0, 0, 0, 0};

// Helper: get bbox of all curves
static ImVec4 getAllCurvesBBox() {
    if (g_ctx.curves.empty()) return {0,0,0,0};
    float minX = FLT_MAX, minY = FLT_MAX, maxX = -FLT_MAX, maxY = -FLT_MAX;
    for (auto& c : g_ctx.curves) {
        auto pts = sampleShotCurve(c);
        for (auto& p : pts) {
            minX = std::min(minX, p.x); minY = std::min(minY, p.y);
            maxX = std::max(maxX, p.x); maxY = std::max(maxY, p.y);
        }
    }
    return {minX, minY, maxX - minX, maxY - minY};
}

static void renderScreenshotUI(double dt) {
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* bgDL = ImGui::GetBackgroundDrawList();
    ImVec2 mouse = io.MousePos;
    ImVec2 dispSize = io.DisplaySize;
    float dpi = g_ctx.dpiScale;

    // --- 1. Dark mask + clear frame interiors (scanline polygon mask) ---
    // Strategy: fill full screen with mask, then for each frame polygon,
    // use scanline to draw screenshot pixels (AddRectFilled per scanline segment inside polygon)
    bgDL->AddRectFilled(ImVec2(0, 0), dispSize, MASK_COL);
    void* srv = dx11GetTextureSRV(g_ctx.screenTexId);
    if (srv) {
        // For each frame, scanline-render the interior to show screenshot pixels
        for (auto& c : g_ctx.curves) {
            auto pts = sampleShotCurve(c);
            if (pts.size() < 3) continue;
            // Scanline fill: for each Y, find X intersections of polygon edges
            float minY = pts[0].y, maxY = pts[0].y;
            for (auto& p : pts) { minY = std::min(minY, p.y); maxY = std::max(maxY, p.y); }
            int y0 = (int)floorf(minY), y1 = (int)ceilf(maxY);
            for (int y = y0; y <= y1; y++) {
                float yc = y + 0.5f;
                // Find all X intersections
                float xs[64]; int nx = 0;
                int np = (int)pts.size();
                for (int i = 0; i < np && nx < 64; i++) {
                    int j = (i + 1) % np;
                    float yi = pts[i].y, yj = pts[j].y;
                    if ((yi <= yc && yj > yc) || (yj <= yc && yi > yc)) {
                        float t = (yc - yi) / (yj - yi);
                        xs[nx++] = pts[i].x + t * (pts[j].x - pts[i].x);
                    }
                }
                // Sort intersections
                for (int a = 0; a < nx - 1; a++)
                    for (int b = a + 1; b < nx; b++)
                        if (xs[a] > xs[b]) std::swap(xs[a], xs[b]);
                // Fill between pairs (inside polygon)
                for (int k = 0; k + 1 < nx; k += 2) {
                    float x0 = xs[k], x1 = xs[k + 1];
                    bgDL->AddImage(srv,
                        ImVec2(x0, (float)y), ImVec2(x1, (float)y + 1),
                        ImVec2(x0 / dispSize.x, (float)y / dispSize.y),
                        ImVec2(x1 / dispSize.x, ((float)y + 1) / dispSize.y));
                }
            }
        }
        // Rect drag preview
        if (g_ctx.isDragging) {
            ImVec4 r = normalizeSelection(g_ctx.selStart, g_ctx.selCur);
            bgDL->AddImage(srv,
                ImVec2(r.x, r.y), ImVec2(r.x + r.z, r.y + r.w),
                ImVec2(r.x / dispSize.x, r.y / dispSize.y),
                ImVec2((r.x + r.z) / dispSize.x, (r.y + r.w) / dispSize.y));
        }
    }

    // --- 1b. Help window — drawn early on bgDL so curves/toolbar render ON TOP ---
    {
        bool autoHideHelp = g_ctx.isDragging || g_ctx.isDrawingCurve;
        if (g_ctx.showHelp && !autoHideHelp) {
            float winW = 320.0f * dpi;
            const char* helpLines[] = {
                _("左键拖拽 — 矩形线框"),
                _("Ctrl+左键点击 — 选择程序窗口"),
                _("右键拖拽 — 画贝塞尔曲线线框"),
                _("Ctrl+右键点击 — 魔术棒自动轮廓"),
                _("线框内左键拖拽 — 移动线框"),
                _("线框内滚轮 — 缩放线框"),
                _("控制点左键拖拽 — 移动控制点"),
                _("线框内右键 — 菜单"),
                _("Enter — 复制到剪贴板"),
                _("ESC — 取消退出"),
                _("H — 开关帮助窗口"),
            };
            int numLines = sizeof(helpLines) / sizeof(helpLines[0]);
            float lineH = ImGui::GetTextLineHeightWithSpacing();
            float padX = 16.0f * dpi, padY = 12.0f * dpi;
            float winH = padY * 2 + lineH * numLines;
            float helpX = (dispSize.x - winW) * 0.5f;
            float helpY = (dispSize.y - winH) * 0.5f;

            bgDL->AddRectFilled(ImVec2(helpX, helpY), ImVec2(helpX + winW, helpY + winH),
                                IM_COL32(28, 28, 34, 200), 8.0f);
            bgDL->AddRect(ImVec2(helpX, helpY), ImVec2(helpX + winW, helpY + winH),
                          IM_COL32(60, 60, 72, 220), 8.0f, 1.0f, 0);
            for (int i = 0; i < numLines; i++) {
                float ly = helpY + padY + i * lineH;
                bgDL->AddText(ImVec2(helpX + padX, ly),
                              IM_COL32(255, 255, 255, 230), helpLines[i]);
            }
            g_ctx.helpWinRect = {helpX, helpY, winW, winH};
        } else {
            g_ctx.helpWinRect = {0, 0, 0, 0};
        }
    }

    // --- 2. Magnifier (only during drag-create) ---
    if (g_ctx.isDragging) {
        drawMagnifier(bgDL, mouse);
    }

    // --- 3. Completed annotations ---
    for (const auto& a : g_ctx.annotations)
        drawAnnotation(bgDL, a);

    // --- 3b. Frame rendering (unified: rect + curve, same style) ---
    {
        float grabR = g_config.bezierHandleRadius * dpi;
        ImU32 frameCol = IM_COL32(0, 200, 255, 220);
        ImU32 anchorCol = IM_COL32(255, 255, 255, 230);
        ImU32 hoverCol = IM_COL32(255, 193, 7, 255);
        for (size_t ci = 0; ci < g_ctx.curves.size(); ci++) {
            auto& c = g_ctx.curves[ci];
            if (c.anchors.size() < 3) continue;
            auto samples = sampleShotCurve(c, 24);
            if (samples.size() >= 2) {
                bgDL->AddPolyline(samples.data(), (int)samples.size(),
                    IM_COL32(0, 0, 0, 160), 4.0f, ImDrawFlags_Closed);
                bgDL->AddPolyline(samples.data(), (int)samples.size(),
                    frameCol, 2.0f, ImDrawFlags_Closed);
            }
            for (size_t ai = 0; ai < c.anchors.size(); ai++) {
                bool active = ((int)ci == g_ctx.dragCurveIdx && (int)ai == g_ctx.dragAnchorIdx) ||
                              ((int)ci == g_ctx.hoverCurveIdx && (int)ai == g_ctx.hoverAnchorIdx);
                float r = active ? grabR : 4.5f;
                bgDL->AddCircleFilled(c.anchors[ai], r, active ? hoverCol : anchorCol);
                bgDL->AddCircle(c.anchors[ai], r, frameCol, 0, 2.0f);
            }
            if (c.isRect) {
                ImVec4 bb = curveBoundingBox(samples);
                if (bb.z > 5 && bb.w > 5) drawSizeLabel(bgDL, bb);
            }
        }
        if (g_ctx.isDrawingCurve && g_ctx.curveDrawPoints.size() > 1) {
            bgDL->AddPolyline(g_ctx.curveDrawPoints.data(),
                              (int)g_ctx.curveDrawPoints.size(),
                              IM_COL32(0, 200, 255, 180), 2.0f, 0);
        }
        if (g_ctx.isDragging) {
            ImVec4 r = normalizeSelection(g_ctx.selStart, g_ctx.selCur);
            bgDL->AddRect(ImVec2(r.x - 1, r.y - 1), ImVec2(r.x + r.z + 1, r.y + r.w + 1),
                          IM_COL32(0, 0, 0, 160), 0, 4.0f, 0);
            bgDL->AddRect(ImVec2(r.x, r.y), ImVec2(r.x + r.z, r.y + r.w),
                          frameCol, 0, 2.0f, 0);
            if (r.z > 5 && r.w > 5) drawSizeLabel(bgDL, r);
        }
    }

    // --- 4. In-progress annotation preview ---
    if (g_ctx.isAnnotating) {
        if (g_ctx.currentTool == AnnoType::Brush) {
            Annotation preview;
            preview.type = AnnoType::Brush;
            preview.color = g_ctx.currentColor;
            preview.lineWidth = g_ctx.currentLineWidth;
            preview.points = g_ctx.brushPoints;
            drawAnnotation(bgDL, preview);
        } else {
            Annotation preview;
            preview.type = g_ctx.currentTool;
            preview.x1 = g_ctx.annoStart.x; preview.y1 = g_ctx.annoStart.y;
            preview.x2 = g_ctx.annoCur.x;   preview.y2 = g_ctx.annoCur.y;
            preview.color = g_ctx.currentColor;
            preview.lineWidth = g_ctx.currentLineWidth;
            drawAnnotation(bgDL, preview);
        }
    }

    // --- 5. (Help window moved to step 1b) ---

    // --- 6. Success message ---
    if (g_ctx.msgTimer > 0) {
        g_ctx.msgTimer -= dt;
        const char* msg = g_ctx.showSavedMsg ? _("已保存") : _("已复制到剪贴板");
        ImVec2 ts = ImGui::CalcTextSize(msg);
        float pw = ts.x + 48, ph = ts.y + 24;
        ImVec2 pos((dispSize.x - pw) * 0.5f, dispSize.y * 0.5f - ph * 0.5f);
        bgDL->AddRectFilled(ImVec2(pos.x + 2, pos.y + 3), ImVec2(pos.x + pw + 2, pos.y + ph + 3),
                            IM_COL32(0, 0, 0, 100), 10.0f);
        bgDL->AddRectFilled(pos, ImVec2(pos.x + pw, pos.y + ph),
                            IM_COL32(20, 140, 60, 240), 10.0f);
        bgDL->AddText(ImVec2((dispSize.x - ts.x) * 0.5f, pos.y + 12),
                      IM_COL32(220, 255, 220, 255), msg);
    }

    // --- 7. Action toolbar (shown when frames exist) ---
    if (!g_ctx.curves.empty() && !g_ctx.isDragging && !g_ctx.isDrawingCurve) {
        bool editing = (g_ctx.state == ScreenshotState::Editing);
        // (#2581) 超大字体自适应：按钮随UI字号放大(36px基准)，按钮文字均为2字汉字，
        // 按2字实测宽+内边距预留，工具栏高度/宽度全联动，防止文字溢出按钮重叠
        float fontSz = ImGui::GetFontSize();
        float btnSz = (std::max)(36.0f, fontSz * 2.0f + 12.0f);
        float btnW2 = (std::max)(btnSz * 1.3f, fontSz * 2.0f + 20.0f);
        float swatchSz = ImGui::GetTextLineHeight() + 4.0f; // 调色板按钮(同ColorPopupButton4WithPresets自适应)
        float sep = 4.0f;
        float toolbarH = btnSz + 8.0f;
        float toolbarW;
        if (editing) {
            toolbarW = (std::max)(36.0f, swatchSz) + sep + sep + 6 * (btnSz + sep) + sep + 2 * (btnSz + sep) + 12;
        } else {
            // 5 buttons (removed "清空"): 标注/保存/复制/编辑/取消
            toolbarW = 5 * (btnW2 + sep) + 12;
        }
        ImVec4 allBB = getAllCurvesBBox();
        float barX = allBB.x + allBB.z * 0.5f - toolbarW * 0.5f;
        float barY = allBB.y + allBB.w + 12;
        // If toolbar goes below screen, clamp to bottom (don't jump above bbox)
        if (barX < 4) barX = 4;
        if (barX + toolbarW > dispSize.x - 4) barX = dispSize.x - toolbarW - 4;
        if (barY + toolbarH > dispSize.y - 4) barY = dispSize.y - toolbarH - 4;
        if (barY < 4) barY = 4;
        // Draw shadow + bg + 1px gray-white border
        bgDL->AddRectFilled(ImVec2(barX + 2, barY + 4), ImVec2(barX + toolbarW + 2, barY + toolbarH + 4),
                            TOOLBAR_SHADOW, 8.0f);
        bgDL->AddRect(ImVec2(barX, barY), ImVec2(barX + toolbarW, barY + toolbarH),
                      IM_COL32(120, 120, 130, 200), 8.0f, 1.0f, 0);
        ImGui::SetNextWindowPos(ImVec2(barX, barY));
        ImGui::SetNextWindowSize(ImVec2(toolbarW, toolbarH));
        // Center buttons vertically within toolbar: WindowPadding.y = (toolbarH - btnSz) / 2
        float padY = (toolbarH - btnSz) * 0.5f;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6, padY));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(sep, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, TOOLBAR_BG);
        ImGui::PushStyleColor(ImGuiCol_Border, TOOLBAR_BORDER);
        const char* winName = editing ? "##shot_toolbar_edit" : "##shot_toolbar_action";
        ImGui::Begin(winName, nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBackground);
        if (editing) {
            ImVec4 curColorVec = ImGui::ColorConvertU32ToFloat4(g_ctx.currentColor);
            // 统一弹出调色板: 与粒子面板完全一致的 HSV 色轮 + 预设色块
            {
                static const float s_presets[][4] = {
                    {1.0f,0.314f,0.314f,1},{1.0f,0.549f,0.0f,1},{1.0f,0.843f,0.0f,1},
                    {0.196f,0.784f,0.314f,1},{0.0f,0.784f,0.784f,1},{0.157f,0.510f,1.0f,1},
                    {0.706f,0.314f,1.0f,1},{1.0f,0.412f,0.706f,1},{1.0f,1.0f,1.0f,1},
                    {0.502f,0.502f,0.502f,1},{0.235f,0.235f,0.235f,1},{0.0f,0.0f,0.0f,1},
                };
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f);
                float col4[4] = {curColorVec.x, curColorVec.y, curColorVec.z, curColorVec.w};
                if (ColorPopupButton4WithPresets("##shot_palette", col4,
                        _("选择颜色"), s_presets, 12, 6)) {
                    g_ctx.currentColor = ImGui::ColorConvertFloat4ToU32(
                        ImVec4(col4[0], col4[1], col4[2], 1.0f));
                }
                ImGui::PopStyleVar();
            }
            curColorVec = ImGui::ColorConvertU32ToFloat4(g_ctx.currentColor);
            ImGui::SameLine(0, sep * 3);
            struct ToolBtn { AnnoType type; const char* icon; const char* tip; };
            ToolBtn tools[] = {
                {AnnoType::Arrow,   _("箭头"), _("箭头")},
                {AnnoType::Line,    _("直线"), _("直线")},
                {AnnoType::Rect,    _("矩形"), _("矩形")},
                {AnnoType::Ellipse, _("椭圆"), _("椭圆")},
                {AnnoType::Brush,   _("画笔"), _("画笔")},
                {AnnoType::Text,    _("文字"), _("文字")},
            };
            for (auto& t : tools) {
                bool sel = (g_ctx.currentTool == t.type);
                if (toolbarButton(t.icon, nullptr, t.tip, sel, ACCENT_COL, ImVec2(btnSz, btnSz)))
                    g_ctx.currentTool = t.type;
                ImGui::SameLine();
            }
            ImGui::SameLine(0, sep * 3);
            if (toolbarButton(_("撤销"), nullptr, _("撤销 (Ctrl+Z)"), false, 0, ImVec2(btnSz, btnSz))) {
                if (!g_ctx.annotations.empty()) g_ctx.annotations.pop_back();
            }
            ImGui::SameLine();
            if (toolbarButton(_("完成"), nullptr, _("完成"), true, ACCENT_COL, ImVec2(btnSz, btnSz))) {
                g_ctx.state = ScreenshotState::Selected;
            }
        } else {
            float btnW = (std::max)(btnSz * 1.3f, fontSz * 2.0f + 20.0f); // (#2581) 2字文字完整预留
            if (toolbarButton(_("标注"), nullptr, _("标注工具"), false, 0, ImVec2(btnW, btnSz)))
                g_ctx.state = ScreenshotState::Editing;
            ImGui::SameLine();
            if (toolbarButton(_("保存"), nullptr, _("保存为文件"), false, 0, ImVec2(btnW, btnSz))) {
                wchar_t filename[MAX_PATH] = {};
                auto now = std::chrono::system_clock::now();
                time_t t2 = std::chrono::system_clock::to_time_t(now);
                struct tm lt; localtime_s(&lt, &t2);
                swprintf_s(filename, L"fcc_screenshot_%04d%02d%02d_%02d%02d%02d.png",
                           lt.tm_year+1900, lt.tm_mon+1, lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec);
                // 初始目录=当前查看/编辑图片目录
                std::string initDir = fileDialogInitialDir();
                std::wstring initDirW;
                if (!initDir.empty()) {
                    int wl = MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, nullptr, 0);
                    if (wl > 1) { initDirW.resize(wl - 1);
                        MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, initDirW.data(), wl); }
                }
                OPENFILENAMEW ofn = {};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = g_ctx.hwnd;
                ofn.lpstrFilter = L"PNG (*.png)\0*.png\0JPEG (*.jpg)\0*.jpg\0\0";
                ofn.lpstrFile = filename;
                ofn.nMaxFile = MAX_PATH;
                ofn.lpstrInitialDir = initDirW.empty() ? nullptr : initDirW.c_str();
                ofn.lpstrDefExt = L"png";
                ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
                if (GetSaveFileNameW(&ofn)) {
                    if (saveSelectionToImage(filename)) {
                        g_ctx.lastSavedPath = filename;
                        g_ctx.showSavedMsg = true; g_ctx.msgTimer = 1.0;
                    }
                }
            }
            ImGui::SameLine();
            if (toolbarButton(_("复制"), nullptr, _("复制到剪贴板 (Enter)"), false, 0, ImVec2(btnW, btnSz))) {
                if (copySelectionToClipboard()) {
                    g_ctx.showCopiedMsg = true; g_ctx.msgTimer = 1.0;
                }
            }
            ImGui::SameLine();
            if (toolbarButton(_("编辑"), nullptr, _("打开系统编辑器"), false, 0, ImVec2(btnW, btnSz))) {
                if (openInSystemEditor()) g_ctx.shouldQuit = true;
            }
            ImGui::SameLine();
            if (toolbarButton(_("取消"), nullptr, _("取消 (ESC)"), false, 0, ImVec2(btnW, btnSz)))
                g_ctx.shouldQuit = true;
        }
        ImGui::End();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(4);
    }

    // --- 8. Text annotation input window ---
    if (g_ctx.textInputActive) {
        ImGui::OpenPopup("##shot_text_input");
        g_ctx.textInputActive = false;
    }
    // Use centered modal-style popup
    if (ImGui::BeginPopupModal("##shot_text_input", nullptr,
        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::TextUnformatted(_("输入标注文字:"));
        ImGui::Spacing();
        // Font family combo with search filter — reuse g_fontFamilies
        ImGui::TextUnformatted(_("字体"));
        ImGui::SameLine();
        const char* curFont = g_ctx.textFontFamily.c_str();
        if (g_ctx.textFontFamily.empty()) curFont = "Default";
        // (#2581) 超大字体自适应：combo宽度随当前字体名实测扩展，避免截断
        ImGui::SetNextItemWidth((std::max)(180.0f * g_ctx.dpiScale,
            ImGui::CalcTextSize(curFont).x +
                ImGui::GetFrameHeight() + 20.0f));
        if (ImGui::BeginCombo("##fontfam", curFont)) {
            // Search filter input
            static char fontFilter[128] = "";
            ImGui::SetNextItemWidth(-1);
            ImGui::InputTextWithHint("##fontfilter", _("搜索字体..."), fontFilter, sizeof(fontFilter));
            ImGui::Separator();
            if (ImGui::Selectable("Default", g_ctx.textFontFamily.empty())) {
                g_ctx.textFontFamily.clear();
            }
            if (g_ctx.textFontFamily.empty()) ImGui::SetItemDefaultFocus();
            for (int i = 0; i < (int)g_fontFamilies.size(); i++) {
                // Apply search filter (case-insensitive)
                if (fontFilter[0]) {
                    std::string name = g_fontFamilies[i].name;
                    std::string filter = fontFilter;
                    // Simple case-insensitive substring search
                    auto toLower = [](std::string s) {
                        for (auto& c : s) c = (char)tolower((unsigned char)c);
                        return s;
                    };
                    auto nl = toLower(name), fl = toLower(filter);
                    if (nl.find(fl) == std::string::npos) continue;
                }
                bool isSelected = (g_fontFamilies[i].name == g_ctx.textFontFamily);
                if (ImGui::Selectable(g_fontFamilies[i].name.c_str(), isSelected)) {
                    g_ctx.textFontFamily = g_fontFamilies[i].name;
                }
                if (isSelected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        ImGui::TextUnformatted(_("大小"));
        ImGui::SameLine();
        // 带左右微调按钮 (统一实现 uisl, 长按按KeyRepeatRate重复; 步进1=10^0)
        // (#2581) 超大字体自适应：按钮变大时保底滑条可交互宽度
        float fsBtnW = ImGui::GetFrameHeight() * 0.7f;
        float fsSliderW = (std::max)(80.0f * g_ctx.dpiScale, fsBtnW * 2.0f + 46.0f)
                          - 2 * fsBtnW - 4;
        uisl::Opts fo;
        fo.width = fsSliderW;
        fo.labelRight = false;   // 可见"大小"标签已由上方绘制
        uisl::sliderInt("##fontsize", &g_ctx.textFontSize, 8, 96, fo);
        ImGui::Separator();
        // Only set focus on first frame so Combo/DragInt can receive clicks
        if (ImGui::IsWindowAppearing())
            ImGui::SetKeyboardFocusHere();
        if (ImGui::InputText("##text", g_ctx.textInput, sizeof(g_ctx.textInput),
                             ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll)) {
            if (g_ctx.textInput[0]) {
                Annotation a;
                a.type = AnnoType::Text;
                a.x1 = g_ctx.textPos.x; a.y1 = g_ctx.textPos.y;
                a.x2 = g_ctx.textPos.x + 400; a.y2 = g_ctx.textPos.y + (float)g_ctx.textFontSize + 4;
                a.color = g_ctx.currentColor;
                a.lineWidth = g_ctx.currentLineWidth;
                a.text = g_ctx.textInput;
                a.fontFamily = g_ctx.textFontFamily;
                a.fontSize = (float)g_ctx.textFontSize;
                g_ctx.annotations.push_back(std::move(a));
            }
            g_ctx.textInput[0] = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::Spacing();
        if (ImGui::Button(_("确定"), ImVec2(0, 0))) {
            if (g_ctx.textInput[0]) {
                Annotation a;
                a.type = AnnoType::Text;
                a.x1 = g_ctx.textPos.x; a.y1 = g_ctx.textPos.y;
                a.x2 = g_ctx.textPos.x + 400; a.y2 = g_ctx.textPos.y + (float)g_ctx.textFontSize + 4;
                a.color = g_ctx.currentColor;
                a.lineWidth = g_ctx.currentLineWidth;
                a.text = g_ctx.textInput;
                a.fontFamily = g_ctx.textFontFamily;
                a.fontSize = (float)g_ctx.textFontSize;
                g_ctx.annotations.push_back(std::move(a));
            }
            g_ctx.textInput[0] = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(_("取消"), ImVec2(0, 0))) {
            g_ctx.textInput[0] = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // --- 9. Frame context menu (right-click inside any frame) ---
    if (g_ctx.showCurveMenu) {
        ImGui::OpenPopup("##shot_curve_menu");
        g_ctx.showCurveMenu = false;
    }
    if (ImGui::BeginPopup("##shot_curve_menu")) {
        int ci = g_ctx.menuCurveIdx;
        if (ImGui::MenuItem(_("复制线框"), "Ctrl+C")) {
            if (ci >= 0 && ci < (int)g_ctx.curves.size())
                g_ctx.curveClipboard.push_back(g_ctx.curves[ci]);
        }
        if (ImGui::MenuItem(_("剪切线框"), "Ctrl+X")) {
            if (ci >= 0 && ci < (int)g_ctx.curves.size()) {
                pushCurveUndo();
                g_ctx.curveClipboard.push_back(g_ctx.curves[ci]);
                g_ctx.curves.erase(g_ctx.curves.begin() + ci);
            }
        }
        if (ImGui::MenuItem(_("粘贴线框"), "Ctrl+V", nullptr, !g_ctx.curveClipboard.empty())) {
            if (!g_ctx.curveClipboard.empty()) {
                pushCurveUndo();
                ShotCurve pasted = g_ctx.curveClipboard.back();
                ImVec2 ctr(0, 0);
                for (auto& a : pasted.anchors) { ctr.x += a.x; ctr.y += a.y; }
                ctr.x /= pasted.anchors.size(); ctr.y /= pasted.anchors.size();
                for (auto& a : pasted.anchors) { a.x += g_ctx.curveMenuPos.x - ctr.x; a.y += g_ctx.curveMenuPos.y - ctr.y; }
                g_ctx.curves.push_back(pasted);
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem(_("删除线框"), "Del")) {
            if (ci >= 0 && ci < (int)g_ctx.curves.size()) {
                pushCurveUndo();
                g_ctx.curves.erase(g_ctx.curves.begin() + ci);
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem(_("撤销"), "Ctrl+Z", nullptr, !g_ctx.curveUndoStack.empty()))
            curveUndo();
        if (ImGui::MenuItem(_("重做"), "Ctrl+Y", nullptr, !g_ctx.curveRedoStack.empty()))
            curveRedo();
        ImGui::EndPopup();
    }

    // --- 10. (Help window is drawn in step 1b, before curves/toolbar) ---
}

// ============================================================================
// Input handling
// ============================================================================
static void handleScreenshotInput() {
    ImGuiIO& io = ImGui::GetIO();
    ImVec2 mouse = io.MousePos;

    // ESC cancel
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        g_ctx.shouldQuit = true;
        return;
    }
    // H = toggle help
    if (ImGui::IsKeyPressed(ImGuiKey_H)) {
        g_ctx.showHelp = !g_ctx.showHelp;
        return;
    }
    // Ctrl+Z undo (annotations or curves depending on mode)
    if (ImGui::IsKeyPressed(ImGuiKey_Z) && (io.KeyCtrl)) {
        if (g_ctx.state == ScreenshotState::Editing) {
            if (!g_ctx.annotations.empty()) g_ctx.annotations.pop_back();
        } else {
            curveUndo();
        }
        return;
    }
    // Ctrl+Y redo curves
    if (ImGui::IsKeyPressed(ImGuiKey_Y) && (io.KeyCtrl)) {
        if (g_ctx.state != ScreenshotState::Editing) {
            curveRedo();
            return;
        }
    }
    // Ctrl+C: copy frame under mouse
    if (ImGui::IsKeyPressed(ImGuiKey_C) && io.KeyCtrl) {
        int ci = findCurveAtPoint(mouse.x, mouse.y);
        if (ci >= 0 && ci < (int)g_ctx.curves.size())
            g_ctx.curveClipboard.push_back(g_ctx.curves[ci]);
        return;
    }
    // Ctrl+X: cut frame under mouse
    if (ImGui::IsKeyPressed(ImGuiKey_X) && io.KeyCtrl) {
        int ci = findCurveAtPoint(mouse.x, mouse.y);
        if (ci >= 0 && ci < (int)g_ctx.curves.size()) {
            pushCurveUndo();
            g_ctx.curveClipboard.push_back(g_ctx.curves[ci]);
            g_ctx.curves.erase(g_ctx.curves.begin() + ci);
        }
        return;
    }
    // Ctrl+V: paste frame at mouse position
    if (ImGui::IsKeyPressed(ImGuiKey_V) && io.KeyCtrl && !g_ctx.curveClipboard.empty()) {
        pushCurveUndo();
        ShotCurve pasted = g_ctx.curveClipboard.back();
        ImVec2 ctr(0, 0);
        for (auto& a : pasted.anchors) { ctr.x += a.x; ctr.y += a.y; }
        ctr.x /= pasted.anchors.size(); ctr.y /= pasted.anchors.size();
        for (auto& a : pasted.anchors) { a.x += mouse.x - ctr.x; a.y += mouse.y - ctr.y; }
        g_ctx.curves.push_back(pasted);
        return;
    }
    // Delete: delete frame under mouse
    if (ImGui::IsKeyPressed(ImGuiKey_Delete)) {
        int ci = findCurveAtPoint(mouse.x, mouse.y);
        if (ci >= 0 && ci < (int)g_ctx.curves.size()) {
            pushCurveUndo();
            g_ctx.curves.erase(g_ctx.curves.begin() + ci);
        }
        return;
    }
    // Enter = copy
    if (ImGui::IsKeyPressed(ImGuiKey_Enter) && !g_ctx.curves.empty()) {
        if (copySelectionToClipboard()) {
            g_ctx.showCopiedMsg = true; g_ctx.msgTimer = 0.8;
        }
    }

    // Ignore input consumed by ImGui toolbar/popup/help
    if (io.WantCaptureMouse && (!g_ctx.curves.empty() || g_ctx.showHelp))
        return;

    bool lmbDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    bool lmbClicked = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    bool lmbReleased = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
    bool rmbDown = ImGui::IsMouseDown(ImGuiMouseButton_Right);
    bool rmbClicked = ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    bool rmbReleased = ImGui::IsMouseReleased(ImGuiMouseButton_Right);
    float wheel = io.MouseWheel;

    // ===== Ctrl+Left Click: Window Selection (PrintWindow — no activation needed) =====
    if (lmbClicked && io.KeyCtrl && g_ctx.state != ScreenshotState::Editing) {
        // Use EnumWindows to find the window under the cursor in z-order
        POINT pt = {(LONG)mouse.x, (LONG)mouse.y};

        struct EnumData {
            POINT pt;
            HWND hwndSelf;
            HWND best;
        } ed{pt, g_ctx.hwnd, nullptr};

        EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
            EnumData* ed = (EnumData*)lp;
            if (hwnd == ed->hwndSelf) return TRUE;
            if (!IsWindowVisible(hwnd)) return TRUE;
            LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if (exStyle & WS_EX_NOACTIVATE) return TRUE;
            if (exStyle & WS_EX_TOOLWINDOW) return TRUE;
            // Filter out desktop/progman/worker windows
            wchar_t clsName[64] = {};
            GetClassNameW(hwnd, clsName, 64);
            if (_wcsicmp(clsName, L"Progman") == 0) return TRUE;
            if (_wcsicmp(clsName, L"WorkerW") == 0) return TRUE;
            RECT rc;
            GetWindowRect(hwnd, &rc);
            if (PtInRect(&rc, ed->pt)) {
                int w = rc.right - rc.left, h = rc.bottom - rc.top;
                if (w < 10 || h < 10) return TRUE;
                ed->best = hwnd;
                return FALSE;
            }
            return TRUE;
        }, (LPARAM)&ed);

        HWND target = ed.best;
        if (target) {
            HWND parent = target;
            while (GetParent(parent)) parent = GetParent(parent);
            target = parent;
        }

        if (target && target != g_ctx.hwnd) {
            // Get window rect (full including borders) and client rect
            RECT wr;
            GetWindowRect(target, &wr);
            RECT cr;
            GetClientRect(target, &cr);
            // Client rect in screen coordinates
            POINT crTL = {cr.left, cr.top};
            ClientToScreen(target, &crTL);
            int clW = cr.right - cr.left;
            int clH = cr.bottom - cr.top;

            // Calculate screen-relative positions
            int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
            int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);

            // Capture client area only using PrintWindow
            HDC hdcScreen = GetDC(nullptr);
            HDC hdcMem = CreateCompatibleDC(hdcScreen);
            HBITMAP hBmp = CreateCompatibleBitmap(hdcScreen, clW, clH);
            HGDIOBJ oldObj = SelectObject(hdcMem, hBmp);

            // PrintWindow renders the window content into the bitmap
            // We use a bitmap sized to the full window rect, then only copy client area
            // Actually, let's render at (0,0) with window size and extract client region
            DeleteObject(hBmp);
            hBmp = CreateCompatibleBitmap(hdcScreen, wr.right - wr.left, wr.bottom - wr.top);
            SelectObject(hdcMem, hBmp);

            BOOL pwOk = PrintWindow(target, hdcMem, PW_RENDERFULLCONTENT);
            if (!pwOk) {
                pwOk = PrintWindow(target, hdcMem, 0);
            }

            if (pwOk) {
                // Extract pixels — only client area
                BITMAPINFO bi = {};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = wr.right - wr.left;
                bi.bmiHeader.biHeight = -(wr.bottom - wr.top); // top-down
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;

                int fullW = wr.right - wr.left;
                int fullH = wr.bottom - wr.top;
                uint8_t* winPixels = new uint8_t[(size_t)fullW * fullH * 4];
                GetDIBits(hdcScreen, hBmp, 0, fullH, winPixels, &bi, DIB_RGB_COLORS);
                // Convert BGRA → RGBA
                for (int i = 0; i < fullW * fullH; i++)
                    std::swap(winPixels[i*4], winPixels[i*4+2]);

                // Client area offset within the full window bitmap
                int clOffX = crTL.x - wr.left;  // client left offset in window bitmap
                int clOffY = crTL.y - wr.top;   // client top offset in window bitmap
                // Screen-relative position of client area
                int dstSX = crTL.x - vx;
                int dstSY = crTL.y - vy;

                // Copy only client area pixels into screenRGBA
                for (int y = 0; y < clH; y++) {
                    int dstY = dstSY + y;
                    if (dstY < 0 || dstY >= g_ctx.screenH) continue;
                    int srcY = clOffY + y;
                    if (srcY < 0 || srcY >= fullH) continue;
                    for (int x = 0; x < clW; x++) {
                        int dstX = dstSX + x;
                        if (dstX < 0 || dstX >= g_ctx.screenW) continue;
                        int srcX = clOffX + x;
                        if (srcX < 0 || srcX >= fullW) continue;
                        int dstIdx = (dstY * g_ctx.screenW + dstX) * 4;
                        int srcIdx = (srcY * fullW + srcX) * 4;
                        // Only copy non-black pixels (PrintWindow leaves shadow as black)
                        // Check if pixel is not pure black
                        if (winPixels[srcIdx] > 0 || winPixels[srcIdx+1] > 0 || winPixels[srcIdx+2] > 0) {
                            g_ctx.screenRGBA[dstIdx]   = winPixels[srcIdx];
                            g_ctx.screenRGBA[dstIdx+1] = winPixels[srcIdx+1];
                            g_ctx.screenRGBA[dstIdx+2] = winPixels[srcIdx+2];
                            g_ctx.screenRGBA[dstIdx+3] = 255;
                        }
                    }
                }
                delete[] winPixels;

                // Rebuild screenBGRA from screenRGBA
                for (int i = 0; i < g_ctx.screenW * g_ctx.screenH; i++) {
                    g_ctx.screenBGRA[i*4]   = g_ctx.screenRGBA[i*4+2];
                    g_ctx.screenBGRA[i*4+1] = g_ctx.screenRGBA[i*4+1];
                    g_ctx.screenBGRA[i*4+2] = g_ctx.screenRGBA[i*4];
                    g_ctx.screenBGRA[i*4+3] = 255;
                }

                // Update DX11 texture
                dx11UpdateTexture(g_ctx.screenTexId, g_ctx.screenRGBA, g_ctx.screenW, g_ctx.screenH);
            }

            SelectObject(hdcMem, oldObj);
            DeleteObject(hBmp);
            DeleteDC(hdcMem);
            ReleaseDC(nullptr, hdcScreen);

            // Create rect frame from target window's CLIENT area (screen-relative coords)
            int frameX = crTL.x - vx;
            int frameY = crTL.y - vy;
            pushCurveUndo();
            ShotCurve rc;
            rc.isRect = true;
            rc.anchors = {
                {(float)frameX, (float)frameY},
                {(float)(frameX + clW), (float)frameY},
                {(float)(frameX + clW), (float)(frameY + clH)},
                {(float)frameX, (float)(frameY + clH)}
            };
            g_ctx.curves.push_back(rc);
        }
        return;
    }

    // ===== Ctrl+Right Click: Magic Wand =====
    if (rmbClicked && io.KeyCtrl && g_ctx.state != ScreenshotState::Editing) {
        int mx = (int)mouse.x, my = (int)mouse.y;
        if (mx >= 0 && my >= 0 && mx < g_ctx.screenW && my < g_ctx.screenH) {
            // Flood fill from clicked pixel using weighted color distance
            const uint8_t* seed = g_ctx.screenRGBA + ((size_t)my * g_ctx.screenW + mx) * 4;
            int seedR = seed[0], seedG = seed[1], seedB = seed[2];
            int threshold = 48; // squared color distance threshold (Euclidean-ish)
            int sw = g_ctx.screenW, sh = g_ctx.screenH;
            std::vector<uint8_t> mask((size_t)sw * sh, 0);
            std::vector<std::pair<int,int>> queue;
            queue.push_back({mx, my});
            mask[(size_t)my * sw + mx] = 1;
            int minX = mx, maxX = mx, minY = my, maxY = my;
            size_t maxPixels = (size_t)sw * sh / 4;
            size_t filled = 0;
            int dirs[4][2] = {{1,0},{-1,0},{0,1},{0,-1}};
            for (size_t qi = 0; qi < queue.size() && filled < maxPixels; qi++) {
                int cx = queue[qi].first, cy = queue[qi].second;
                filled++;
                for (int d = 0; d < 4; d++) {
                    int nx = cx + dirs[d][0], ny = cy + dirs[d][1];
                    if (nx < 0 || ny < 0 || nx >= sw || ny >= sh) continue;
                    if (mask[(size_t)ny * sw + nx]) continue;
                    const uint8_t* px = g_ctx.screenRGBA + ((size_t)ny * sw + nx) * 4;
                    int dr = (int)px[0] - seedR, dg = (int)px[1] - seedG, db = (int)px[2] - seedB;
                    // Weighted color distance (accounts for human perception weighting)
                    int distSq = dr*dr*3 + dg*dg*4 + db*db*2; // weighted, /9 ~ Euclidean
                    if (distSq <= threshold * 9) {
                        mask[(size_t)ny * sw + nx] = 1;
                        queue.push_back({nx, ny});
                        minX = std::min(minX, nx); maxX = std::max(maxX, nx);
                        minY = std::min(minY, ny); maxY = std::max(maxY, ny);
                    }
                }
            }

            if (filled > 10) {
                // Morphological close: dilate then erode to fill AA gaps
                int bw0 = maxX - minX + 1, bh0 = maxY - minY + 1;
                int padM = 2; // padding for morphological ops
                int mW = bw0 + 2 * padM, mH = bh0 + 2 * padM;
                std::vector<uint8_t> subMask((size_t)mW * mH, 0);
                for (int y = minY; y <= maxY; y++)
                    for (int x = minX; x <= maxX; x++)
                        if (mask[(size_t)y * sw + x])
                            subMask[(size_t)(y - minY + padM) * mW + (x - minX + padM)] = 1;

                // Dilate by 1px (8-connectivity)
                std::vector<uint8_t> dilated = subMask;
                for (int y = 1; y < mH - 1; y++)
                    for (int x = 1; x < mW - 1; x++)
                        if (subMask[(size_t)y * mW + x])
                            for (int dy = -1; dy <= 1; dy++)
                                for (int dx = -1; dx <= 1; dx++)
                                    dilated[(size_t)(y+dy) * mW + (x+dx)] = 1;
                // Erode by 1px (8-connectivity): only keep if all 8 neighbors are set
                std::vector<uint8_t> closed = dilated;
                for (int y = 1; y < mH - 1; y++)
                    for (int x = 1; x < mW - 1; x++) {
                        bool allSet = true;
                        for (int dy = -1; dy <= 1 && allSet; dy++)
                            for (int dx = -1; dx <= 1; dx++)
                                if (!dilated[(size_t)(y+dy) * mW + (x+dx)]) { allSet = false; break; }
                        if (!allSet) closed[(size_t)y * mW + x] = 0;
                    }

                // Use closed mask for analysis
                // Recalculate bbox from closed mask
                int cMinX = mW, cMaxX = -1, cMinY = mH, cMaxY = -1;
                int filledCount = 0;
                for (int y = 0; y < mH; y++)
                    for (int x = 0; x < mW; x++)
                        if (closed[(size_t)y * mW + x]) {
                            cMinX = std::min(cMinX, x); cMaxX = std::max(cMaxX, x);
                            cMinY = std::min(cMinY, y); cMaxY = std::max(cMaxY, y);
                            filledCount++;
                        }
                if (cMaxX < 0) { return; } // empty
                int cbw = cMaxX - cMinX + 1, cbh = cMaxY - cMinY + 1;
                float fillRatio = (float)filledCount / ((float)cbw * cbh);

                // --- Rectangular region detection ---
                // Check if all 4 edges of bbox are fully filled (straight edges)
                bool isRectRegion = false;
                if (cbw > 5 && cbh > 5 && fillRatio > 0.92f) {
                    // Check top edge row, bottom edge row, left edge col, right edge col
                    int topCnt = 0, botCnt = 0, leftCnt = 0, rightCnt = 0;
                    for (int x = cMinX; x <= cMaxX; x++) {
                        if (closed[(size_t)cMinY * mW + x]) topCnt++;
                        if (closed[(size_t)cMaxY * mW + x]) botCnt++;
                    }
                    for (int y = cMinY; y <= cMaxY; y++) {
                        if (closed[(size_t)y * mW + cMinX]) leftCnt++;
                        if (closed[(size_t)y * mW + cMaxX]) rightCnt++;
                    }
                    float edgeFillTop = (float)topCnt / cbw;
                    float edgeFillBot = (float)botCnt / cbw;
                    float edgeFillLeft = (float)leftCnt / cbh;
                    float edgeFillRight = (float)rightCnt / cbh;
                    // All 4 edges must be >90% filled = rectangle
                    if (edgeFillTop > 0.90f && edgeFillBot > 0.90f &&
                        edgeFillLeft > 0.90f && edgeFillRight > 0.90f)
                        isRectRegion = true;
                }

                // Map back to screen coordinates
                int absMinX = minX + cMinX - padM;
                int absMinY = minY + cMinY - padM;
                int absMaxX = minX + cMaxX - padM;
                int absMaxY = minY + cMaxY - padM;

                if (isRectRegion) {
                    pushCurveUndo();
                    ShotCurve rc;
                    rc.isRect = true;
                    rc.anchors = {
                        {(float)absMinX, (float)absMinY},
                        {(float)absMaxX + 1, (float)absMinY},
                        {(float)absMaxX + 1, (float)absMaxY + 1},
                        {(float)absMinX, (float)absMaxY + 1}
                    };
                    g_ctx.curves.push_back(rc);
                } else {
                    // Extract contour from closed mask using boundary following
                    std::vector<ImVec2> contour;
                    int sx = -1, sy = -1;
                    for (int y = cMinY; y <= cMaxY && sx < 0; y++)
                        for (int x = cMinX; x <= cMaxX; x++)
                            if (closed[(size_t)y * mW + x]) { sx = x; sy = y; break; }
                    if (sx >= 0) {
                        int dx8[8] = {1, 1, 0, -1, -1, -1, 0, 1};
                        int dy8[8] = {0, 1, 1, 1, 0, -1, -1, -1};
                        int dir = 0;
                        int cx = sx, cy = sy;
                        int maxIter = 50000;
                        for (int iter = 0; iter < maxIter; iter++) {
                            // Map to screen coordinates
                            contour.push_back(ImVec2(
                                (float)(minX + cx - padM) + 0.5f,
                                (float)(minY + cy - padM) + 0.5f));
                            bool found = false;
                            for (int i = 0; i < 8; i++) {
                                int d = (dir + 6 + i) % 8;
                                int nx = cx + dx8[d], ny = cy + dy8[d];
                                if (nx < cMinX || ny < cMinY || nx > cMaxX || ny > cMaxY) continue;
                                if (closed[(size_t)ny * mW + nx]) {
                                    cx = nx; cy = ny;
                                    dir = d;
                                    found = true;
                                    break;
                                }
                            }
                            if (!found) break;
                            if (cx == sx && cy == sy) break;
                        }
                        if (contour.size() >= 3) {
                            int numAnchors = std::min((int)g_config.bezierControlPoints, (int)contour.size());
                            auto anchors = fitAnchors(contour, numAnchors);
                            if (anchors.size() >= 3) {
                                pushCurveUndo();
                                ShotCurve sc;
                                sc.anchors = anchors;
                                g_ctx.curves.push_back(sc);
                            }
                        }
                    }
                }
            }
        }
        return;
    }

    // ===== Right Click Drag: Bezier Curve Drawing =====
    if (g_ctx.state != ScreenshotState::Editing && !g_ctx.isDragging) {
        if (rmbClicked && !io.KeyCtrl) {
            // Don't start curve draw if clicking inside a frame (context menu handled elsewhere)
            float grabR = g_config.bezierHandleRadius * g_ctx.dpiScale;
            int ci2, ai2;
            bool onAnchor = findNearestCurveAnchor(mouse.x, mouse.y, grabR, ci2, ai2);
            int hitC = onAnchor ? -1 : findCurveAtPoint(mouse.x, mouse.y);
            if (!onAnchor && hitC < 0) {
                g_ctx.isDrawingCurve = true;
                g_ctx.curveDrawPoints.clear();
                g_ctx.curveDrawPoints.push_back(mouse);
            }
        }
        if (g_ctx.isDrawingCurve) {
            if (rmbDown) {
                const ImVec2& last = g_ctx.curveDrawPoints.back();
                float dx = mouse.x - last.x, dy = mouse.y - last.y;
                if (dx * dx + dy * dy >= 4.0f)
                    g_ctx.curveDrawPoints.push_back(mouse);
            }
            if (rmbReleased) {
                g_ctx.isDrawingCurve = false;
                if (g_ctx.curveDrawPoints.size() >= 8) {
                    int numAnchors = g_config.bezierControlPoints;
                    // 复杂曲线(曲率拐点>3)精确拟合 —
                    // 不限控制点数(≤256), 精确匹配+最少控制点; 截图屏幕
                    // 空间即像素空间(无旋转/无归一化), 直接复用共享拟合
                    std::vector<ImVec2> anchors;
                    if (curveInflectionCount(g_ctx.curveDrawPoints) >
                        kFreehandInflectionComplex) {
                        anchors = fitFreehandAnchorsPrecise(
                            g_ctx.curveDrawPoints,
                            2.0f * kFreehandPrecisionDefault);
                    }
                    // 简单曲线(拐点≤3)/拟合失败: 原逻辑
                    if (anchors.empty())
                        anchors = fitAnchors(g_ctx.curveDrawPoints, numAnchors);
                    if (anchors.size() >= 3) {
                        pushCurveUndo();
                        ShotCurve sc;
                        sc.anchors = anchors;
                        g_ctx.curves.push_back(sc);
                    }
                }
                g_ctx.curveDrawPoints.clear();
            }
        }
    }

    // ===== Standard Left-drag: creates rect frames (coexists with curve frames) =====
    if (g_ctx.state != ScreenshotState::Editing && !g_ctx.isDrawingCurve) {
        // Check if clicking on existing anchor/frame body first
        float grabR = g_config.bezierHandleRadius * g_ctx.dpiScale;
        
        if (lmbClicked && !io.KeyCtrl) {
            // Check anchor hit first
            int ci, ai;
            if (findNearestCurveAnchor(mouse.x, mouse.y, grabR, ci, ai)) {
                pushCurveUndo();
                g_ctx.dragCurveIdx = ci;
                g_ctx.dragAnchorIdx = ai;
            } else {
                // Check frame body hit
                int hitCurve = findCurveAtPoint(mouse.x, mouse.y);
                if (hitCurve >= 0) {
                    pushCurveUndo();
                    g_ctx.isDraggingCurveBody = true;
                    g_ctx.dragCurveIdx = hitCurve;
                    g_ctx.dragCurveLastPos = mouse;
                } else {
                    // Start new rect drag
                    g_ctx.selStart = mouse;
                    g_ctx.selCur = mouse;
                    g_ctx.isDragging = true;
                }
            }
        }
        
        // Update rect drag
        if (g_ctx.isDragging) {
            g_ctx.selCur = mouse;
            if (lmbReleased) {
                g_ctx.isDragging = false;
                ImVec4 r = normalizeSelection(g_ctx.selStart, g_ctx.selCur);
                if (r.z > 5 && r.w > 5) {
                    pushCurveUndo();
                    ShotCurve rc;
                    rc.isRect = true;
                    rc.anchors = {
                        {r.x, r.y},
                        {r.x + r.z, r.y},
                        {r.x + r.z, r.y + r.w},
                        {r.x, r.y + r.w}
                    };
                    g_ctx.curves.push_back(rc);
                }
            }
        }
        
        // Update anchor drag
        if (lmbDown && g_ctx.dragCurveIdx >= 0 && g_ctx.dragAnchorIdx >= 0) {
            auto& anchors = g_ctx.curves[g_ctx.dragCurveIdx].anchors;
            // 仅4角矩形走对角约束; 16点直角贝塞尔矩形逐点自由编辑
            if (g_ctx.curves[g_ctx.dragCurveIdx].isRect && anchors.size() == 4) {
                // For rect: maintain rectangle shape when dragging a corner
                int di = g_ctx.dragAnchorIdx;
                anchors[di] = mouse;
                // Enforce rect constraint: opposite corner stays fixed
                int opp = (di + 2) % 4;
                ImVec2& o = anchors[opp];
                ImVec2& cur = anchors[di];
                if (di == 0) { anchors[1].x = cur.x; anchors[1].y = o.y; anchors[3].x = o.x; anchors[3].y = cur.y; anchors[2] = o; }
                else if (di == 1) { anchors[0].x = cur.x; anchors[0].y = o.y; anchors[2].x = o.x; anchors[2].y = cur.y; anchors[3] = o; }
                else if (di == 2) { anchors[3].x = cur.x; anchors[3].y = o.y; anchors[1].x = o.x; anchors[1].y = cur.y; anchors[0] = o; }
                else if (di == 3) { anchors[2].x = cur.x; anchors[2].y = o.y; anchors[0].x = o.x; anchors[0].y = cur.y; anchors[1] = o; }
            } else {
                anchors[g_ctx.dragAnchorIdx] = mouse;
            }
        }
        if (lmbReleased && g_ctx.dragCurveIdx >= 0) {
            g_ctx.dragCurveIdx = -1;
            g_ctx.dragAnchorIdx = -1;
        }
        
        // Update curve body drag
        if (lmbDown && g_ctx.isDraggingCurveBody && g_ctx.dragCurveIdx >= 0) {
            float dx = mouse.x - g_ctx.dragCurveLastPos.x;
            float dy = mouse.y - g_ctx.dragCurveLastPos.y;
            for (auto& a : g_ctx.curves[g_ctx.dragCurveIdx].anchors) { a.x += dx; a.y += dy; }
            g_ctx.dragCurveLastPos = mouse;
        }
        if (lmbReleased && g_ctx.isDraggingCurveBody) {
            g_ctx.isDraggingCurveBody = false;
            g_ctx.dragCurveIdx = -1;
        }
        
        // Wheel zoom on hovered frame (Shift=1屏幕像素步进, 按包围盒长边精确±1px)
        if (wheel != 0) {
            int hitCurve = findCurveAtPoint(mouse.x, mouse.y);
            if (hitCurve >= 0) {
                pushCurveUndo();
                auto& anchors = g_ctx.curves[hitCurve].anchors;
                float baseScale = (wheel > 0) ? 1.01f : 0.99f;
                float scale = baseScale;
                if (io.KeyShift && anchors.size() >= 2) {
                    float bMinX = 1e30f, bMinY = 1e30f, bMaxX = -1e30f, bMaxY = -1e30f;
                    for (const auto& a : anchors) {
                        bMinX = std::min(bMinX, a.x); bMinY = std::min(bMinY, a.y);
                        bMaxX = std::max(bMaxX, a.x); bMaxY = std::max(bMaxY, a.y);
                    }
                    float spanPx = std::max(bMaxX - bMinX, bMaxY - bMinY);
                    scale = wheelPixelZoomFactor(spanPx, wheel > 0 ? 1 : -1, baseScale);
                }
                ImVec2 ctr(0, 0);
                for (auto& a : anchors) { ctr.x += a.x; ctr.y += a.y; }
                ctr.x /= anchors.size(); ctr.y /= anchors.size();
                for (auto& a : anchors) { a.x = ctr.x + (a.x - ctr.x) * scale; a.y = ctr.y + (a.y - ctr.y) * scale; }
            }
        }
        
        // Right-click inside any frame → context menu
        if (rmbClicked && !io.KeyCtrl && !g_ctx.isDrawingCurve) {
            int ci2, ai2;
            if (findNearestCurveAnchor(mouse.x, mouse.y, grabR, ci2, ai2)) {
                g_ctx.showCurveMenu = true;
                g_ctx.menuCurveIdx = ci2;
                g_ctx.curveMenuPos = mouse;
            } else {
                int hitCurve = findCurveAtPoint(mouse.x, mouse.y);
                if (hitCurve >= 0) {
                    g_ctx.showCurveMenu = true;
                    g_ctx.menuCurveIdx = hitCurve;
                    g_ctx.curveMenuPos = mouse;
                }
            }
        }
        
        // Hover detection
        if (!lmbDown && !rmbDown) {
            g_ctx.hoverCurveIdx = -1;
            g_ctx.hoverAnchorIdx = -1;
            int ci3, ai3;
            if (findNearestCurveAnchor(mouse.x, mouse.y, grabR, ci3, ai3)) {
                g_ctx.hoverCurveIdx = ci3;
                g_ctx.hoverAnchorIdx = ai3;
            }
        }
    }

    // --- Editing mode: draw annotations (constrained to all frames bbox) ---
    if (g_ctx.state == ScreenshotState::Editing && !g_ctx.curves.empty()) {
        ImVec4 editRect = getAllCurvesBBox();
        if (editRect.z > 0 && editRect.w > 0) {
            if (lmbClicked && pointInRect(mouse.x, mouse.y, editRect)) {
                if (g_ctx.currentTool == AnnoType::Text) {
                    g_ctx.textPos = mouse;
                    g_ctx.textInputActive = true;
                    g_ctx.textInput[0] = 0;
                } else if (g_ctx.currentTool == AnnoType::Brush) {
                    g_ctx.brushPoints.clear();
                    g_ctx.brushPoints.push_back(mouse);
                    g_ctx.isAnnotating = true;
                } else {
                    g_ctx.annoStart = mouse;
                    g_ctx.annoCur = mouse;
                    g_ctx.isAnnotating = true;
                }
            }
            if (g_ctx.isAnnotating) {
                if (g_ctx.currentTool == AnnoType::Brush) {
                    ImVec2 c = mouse;
                    c.x = std::clamp(c.x, editRect.x, editRect.x + editRect.z);
                    c.y = std::clamp(c.y, editRect.y, editRect.y + editRect.w);
                    const ImVec2& last = g_ctx.brushPoints.back();
                    float dx = c.x - last.x, dy = c.y - last.y;
                    if (dx * dx + dy * dy >= 4.0f)
                        g_ctx.brushPoints.push_back(c);
                    if (lmbReleased) {
                        g_ctx.isAnnotating = false;
                        if (g_ctx.brushPoints.size() >= 2) {
                            Annotation a;
                            a.type = AnnoType::Brush;
                            a.color = g_ctx.currentColor;
                            a.lineWidth = g_ctx.currentLineWidth;
                            a.points = g_ctx.brushPoints;
                            ImVec2 pmin = g_ctx.brushPoints[0], pmax = g_ctx.brushPoints[0];
                            for (auto& p : g_ctx.brushPoints) {
                                pmin.x = std::min(pmin.x, p.x); pmin.y = std::min(pmin.y, p.y);
                                pmax.x = std::max(pmax.x, p.x); pmax.y = std::max(pmax.y, p.y);
                            }
                            a.x1 = pmin.x; a.y1 = pmin.y; a.x2 = pmax.x; a.y2 = pmax.y;
                            g_ctx.annotations.push_back(std::move(a));
                        }
                        g_ctx.brushPoints.clear();
                    }
                } else {
                    ImVec2 c = mouse;
                    c.x = std::clamp(c.x, editRect.x, editRect.x + editRect.z);
                    c.y = std::clamp(c.y, editRect.y, editRect.y + editRect.w);
                    g_ctx.annoCur = c;
                    if (lmbReleased) {
                        g_ctx.isAnnotating = false;
                        g_ctx.annotations.push_back({
                            g_ctx.currentTool,
                            g_ctx.annoStart.x, g_ctx.annoStart.y,
                            g_ctx.annoCur.x, g_ctx.annoCur.y,
                            g_ctx.currentColor, g_ctx.currentLineWidth, ""
                        });
                    }
                }
            }
        }
    }
}

// ============================================================================
// 窗口过程
// ============================================================================
static LRESULT CALLBACK ScreenshotWndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp) {
    // ESC must work in ALL cases — intercept BEFORE ImGui can consume it
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        if (wp == VK_ESCAPE) { g_ctx.shouldQuit = true; return 0; }
    }
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wp, lp))
        return true;
    switch (msg) {
    case WM_CREATE:
        g_ctx.hwnd = hWnd;
        g_ctx.hInst = ((LPCREATESTRUCT)lp)->hInstance;
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wp, lp);
}

// ============================================================================
// 全局热键
// ============================================================================
static bool g_screenshotHotkeyRegistered = false;

// 格式化截屏热键为可读字符串（如 "Ctrl+Alt+X"）
// vk: Win32 虚拟键码, mods: Win32 MOD_ 标志位
std::string formatScreenshotHotkeyStr(int vk, int mods) {
    std::string s;
    if (mods & MOD_CONTROL) s += "Ctrl+";
    if (mods & MOD_SHIFT)   s += "Shift+";
    if (mods & MOD_ALT)     s += "Alt+";
    if (mods & MOD_WIN)     s += "Win+";
    // VK → 名称
    if (vk >= 'A' && vk <= 'Z') {
        s += (char)vk;
    } else if (vk >= '0' && vk <= '9') {
        s += (char)vk;
    } else if (vk >= VK_F1 && vk <= VK_F12) {
        s += "F" + std::to_string(vk - VK_F1 + 1);
    } else {
        switch (vk) {
        case VK_INSERT:      s += "Insert"; break;
        case VK_DELETE:      s += "Delete"; break;
        case VK_HOME:        s += "Home"; break;
        case VK_END:         s += "End"; break;
        case VK_PRIOR:       s += "PageUp"; break;
        case VK_NEXT:        s += "PageDown"; break;
        case VK_SPACE:       s += "Space"; break;
        case VK_PRINT:       s += "PrintScreen"; break;
        case VK_SCROLL:      s += "ScrollLock"; break;
        case VK_PAUSE:       s += "Pause"; break;
        default:             s += "?"; break;
        }
    }
    return s;
}

// 从 g_config 获取当前截屏热键的可读字符串
std::string getCurrentScreenshotHotkeyStr() {
    return formatScreenshotHotkeyStr(g_config.screenshotHotkeyVk,
                                     g_config.screenshotHotkeyMods);
}

bool registerScreenshotHotkey(int hotkeyId, int vk, int mods) {
    DWORD winMods = (DWORD)mods | MOD_NOREPEAT;
    return RegisterHotKey(nullptr, hotkeyId, winMods, vk) != 0;
}

void unregisterScreenshotHotkey(int hotkeyId) {
    UnregisterHotKey(nullptr, hotkeyId);
}

bool registerScreenshotHotkeyFromConfig() {
    if (!g_config.screenshotEnabled || !g_config.screenshotRegisterGlobal)
        return false;
    if (g_screenshotHotkeyRegistered) {
        unregisterScreenshotHotkey(FCC_SCREENSHOT_HOTKEY_ID);
        g_screenshotHotkeyRegistered = false;
    }
    bool ok = registerScreenshotHotkey(FCC_SCREENSHOT_HOTKEY_ID,
                                       g_config.screenshotHotkeyVk,
                                       g_config.screenshotHotkeyMods);
    if (ok) {
        g_screenshotHotkeyRegistered = true;
        dbgPrint("[screenshot] 全局热键已注册: vk=0x%02X mods=0x%X\n",
                 g_config.screenshotHotkeyVk, g_config.screenshotHotkeyMods);
    } else {
        dbgPrint("[screenshot] 全局热键注册失败: vk=0x%02X mods=0x%X err=%lu\n",
                 g_config.screenshotHotkeyVk, g_config.screenshotHotkeyMods, GetLastError());
    }
    return ok;
}

bool registerScreenshotHotkeyInRegistry() {
    HKEY hKey;
    DWORD disp;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\FanSeeSee", 0, nullptr, 0,
                        KEY_WRITE, nullptr, &hKey, &disp) != ERROR_SUCCESS)
        return false;
    DWORD vk = (DWORD)g_config.screenshotHotkeyVk;
    DWORD mods = (DWORD)g_config.screenshotHotkeyMods;
    DWORD enabled = g_config.screenshotEnabled ? 1 : 0;
    RegSetValueExW(hKey, L"ScreenshotHotkeyVk", 0, REG_DWORD, (BYTE*)&vk, sizeof(vk));
    RegSetValueExW(hKey, L"ScreenshotHotkeyMods", 0, REG_DWORD, (BYTE*)&mods, sizeof(mods));
    RegSetValueExW(hKey, L"ScreenshotEnabled", 0, REG_DWORD, (BYTE*)&enabled, sizeof(enabled));
    RegCloseKey(hKey);
    return true;
}

// #2304: 最近一次启动截屏子进程时刻(秒, steady_clock; 两入口共用去重)
namespace {
std::atomic<double> g_lastLaunchSec{0.0};
double steadySec() {
    using namespace std::chrono;
    return duration_cast<duration<double>>(steady_clock::now().time_since_epoch())
        .count();
}
bool firedRecently() {
    double last = g_lastLaunchSec.load(std::memory_order_relaxed);
    return last > 0 && steadySec() - last < 0.250;
}
}  // namespace

void launchScreenshotTool() {
    g_lastLaunchSec = steadySec();  // 记录启动时刻(双入口去重)
    wchar_t exePath[MAX_PATH];
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring cmd = std::wstring(exePath) + L" --screenshot";
    STARTUPINFOW si = {}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        dbgPrint("[screenshot] 已启动截屏子进程\n");
    } else {
        dbgPrint("[screenshot] 启动截屏子进程失败: %lu\n", GetLastError());
    }
}

bool handleScreenshotHotkey(WPARAM wParam, LPARAM lParam) {
    if ((int)wParam == FCC_SCREENSHOT_HOTKEY_ID) {
        launchScreenshotTool();
        return true;
    }
    return false;
}

// #2304: 键位动作路径查询(250ms内热键路径已启动过则动作侧静默)
bool screenshotHotkeyFiredRecently() { return firedRecently(); }

// ============================================================================
// ============================================================================
// 主入口
// ============================================================================
int runScreenshotMode() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // 截屏模式独立日志（仅命令行带日志开关时启用）
    {
        int argc = 0; char** argv = nullptr;
        getAppArgs(&argc, &argv);
        bool logOn = false;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--debug") || !strcmp(argv[i], "--log")) {
                logOn = true; break;
            }
        }
        setDebugEnabled(logOn, "D:/work/fcc/.peng/shot");
    }
    dbgPrint("[screenshot] === 截屏模式启动 ===\n");

    // 加载用户配置（fcc.json）以获取字体设置等
    {
        wchar_t exePath[MAX_PATH];
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring exeDirW(exePath);
        size_t pos = exeDirW.find_last_of(L"\\/");
        if (pos != std::wstring::npos) exeDirW = exeDirW.substr(0, pos);
        char exeDirA[MAX_PATH];
        WideCharToMultiByte(CP_UTF8, 0, exeDirW.c_str(), -1, exeDirA, MAX_PATH, nullptr, nullptr);
        // 语言初始化与主程序 main 相同顺序：init() 以系统UI语言为默认，
        // settingsInit 内 fcc.json "language" 显式设置覆盖。截屏子进程经
        // --screenshot 拦截进入，跳过了 main 的 I18n::init()；不补则 I18n
        // 停留在单例构造默认 en_US，UI 文字全英文不跟随用户语言设置(#3429)
        I18n::instance().init();
        settingsInit(exeDirA);
    }

    // 设置 COM 单线程公寓（DComp 需要）
    HRESULT comInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    if (!captureScreen()) {
        dbgPrint("[screenshot] 截屏失败!\n");
        // MB_TOPMOST: 本进程尚无窗口; 主查看器实例顶置时不被盖住
        MessageBoxW(nullptr, L"截屏失败", L"错误", MB_ICONERROR | MB_TOPMOST);
        return 1;
    }
    dbgPrint("[screenshot] 截屏成功: %dx%d\n", g_ctx.screenW, g_ctx.screenH);

    // 预转换 BGRA 数据（backbuffer 格式是 DXGI_FORMAT_B8G8R8A8_UNORM）
    g_ctx.screenBGRA = new uint8_t[(size_t)g_ctx.screenW * g_ctx.screenH * 4];
    memcpy(g_ctx.screenBGRA, g_ctx.screenRGBA, (size_t)g_ctx.screenW * g_ctx.screenH * 4);
    for (int i = 0; i < g_ctx.screenW * g_ctx.screenH; i++)
        std::swap(g_ctx.screenBGRA[i*4], g_ctx.screenBGRA[i*4+2]);
    g_ctx.hInst = GetModuleHandleW(nullptr);

    // 注册窗口类（普通弹出窗口，不透明）
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ScreenshotWndProc;
    wc.hInstance = g_ctx.hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_CROSS);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"fccScreenshotClass";
    RegisterClassExW(&wc);

    // 创建全屏置顶窗口（普通 WS_POPUP，不使用 WS_EX_NOREDIRECTIONBITMAP）
    // 截屏窗口不需要透明 — 截图纹理作为不透明背景覆盖全屏
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = g_ctx.screenW;
    int vh = g_ctx.screenH;
    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST,
        L"fccScreenshotClass", L"fcc Screenshot",
        WS_POPUP,
        vx, vy, vw, vh,
        nullptr, nullptr, g_ctx.hInst, nullptr);
    if (!hwnd) return 1;

    // 窗口稍后在首帧渲染完成后显示（避免黑屏闪烁）

    // 截屏模式独立 DX11 初始化（使用 CreateSwapChainForHwnd，不依赖 DComp）
    // 这样窗口内容可以被 GDI BitBlt 捕获，也不需要 WS_EX_NOREDIRECTIONBITMAP
    {
        // 通过项目已有路径创建 D3D11 设备（确保 loadDLLs + shader compiler 已加载）
        dx11WaitDevice();  // 尝试异步设备（如果主进程已初始化）
        if (!g_dx11.device) {
            // 独立进程模式：手动创建
            dx11CreateDeviceAsync();
            dx11WaitDevice();
        }
        if (!g_dx11.device) {
            // owner=截屏topmost窗: 对话框共享topmost band不被盖住
            MessageBoxW(hwnd, L"D3D11设备创建失败", L"截屏错误", MB_ICONERROR);
            return 1;
        }

        // DXGI Factory
        IDXGIDevice* dxgiDev = nullptr;
        g_dx11.device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev);
        IDXGIAdapter* adapter = nullptr;
        dxgiDev->GetParent(__uuidof(IDXGIAdapter), (void**)&adapter);
        IDXGIFactory1* factory1 = nullptr;
        adapter->GetParent(__uuidof(IDXGIFactory1), (void**)&factory1);
        adapter->Release();

        IDXGIFactory2* factory2 = nullptr;
        factory1->QueryInterface(__uuidof(IDXGIFactory2), (void**)&factory2);
        factory1->Release();
        g_dx11.dxgiFactory = factory2;  // 保存供 dx11Shutdown 释放
        g_dx11.dxgiDevice = dxgiDev;     // 保存供 dx11Shutdown 释放

        // SwapChain (CreateSwapChainForHwnd — 普通窗口模式，不需要 DComp)
        DXGI_SWAP_CHAIN_DESC1 scd = {};
        scd.Width = vw; scd.Height = vh;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;  // 不透明窗口
        HRESULT hr = factory2->CreateSwapChainForHwnd(
            (IUnknown*)g_dx11.device, hwnd, &scd, nullptr, nullptr, &g_dx11.swapChain);
        if (FAILED(hr)) {
            // owner=截屏topmost窗: 对话框共享topmost band不被盖住
            MessageBoxW(hwnd, L"SwapChain创建失败", L"截屏错误", MB_ICONERROR);
            return 1;
        }

        // RTV
        ID3D11Texture2D* backBuf = nullptr;
        g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuf);
        g_dx11.device->CreateRenderTargetView(backBuf, nullptr, &g_dx11.rtv);
        backBuf->Release();

        g_dx11.width = vw;
        g_dx11.height = vh;
    }

    // 上传截屏像素到 DX11 纹理（直接创建，不依赖render::g_backend）
    g_ctx.screenTexId = s_createScreenshotTexture(g_ctx.screenRGBA, g_ctx.screenW, g_ctx.screenH);
    if (!g_ctx.screenTexId) {
        dbgPrint("[screenshot] 截屏纹理创建失败\n");
        return 1;
    }

    // ImGui init (same as main_dx11.cpp)
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImGuiStyle& style = ImGui::GetStyle();
    if (dpiScale() != 1.0f)
        style.ScaleAllSizes(dpiScale());
    g_ctx.dpiScale = dpiScale();
    loadDefaultFont();

    // Start async font scan so g_fontFamilies gets populated for font selection
    startFontScan();

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_dx11.device, g_dx11.context);

    ImGui::GetIO().Fonts->Build();
    ImGui_ImplDX11_CreateDeviceObjects();

    // 首帧：先将截图像素写入backbuffer，再显示窗口（避免黑屏闪烁）
    if (g_ctx.screenBGRA) {
        D3D11_TEXTURE2D_DESC initTd = {};
        initTd.Width = g_ctx.screenW; initTd.Height = g_ctx.screenH;
        initTd.MipLevels = 1; initTd.ArraySize = 1;
        initTd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        initTd.SampleDesc.Count = 1;
        initTd.Usage = D3D11_USAGE_DEFAULT;
        initTd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture2D* initTex = nullptr;
        g_dx11.device->CreateTexture2D(&initTd, nullptr, &initTex);
        if (initTex) {
            g_dx11.context->UpdateSubresource(initTex, 0, nullptr, g_ctx.screenBGRA, g_ctx.screenW * 4, 0);
            ID3D11Texture2D* initBackBuf = nullptr;
            g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&initBackBuf);
            if (initBackBuf) {
                g_dx11.context->CopyResource(initBackBuf, initTex);
                initBackBuf->Release();
            }
            initTex->Release();
        }
    }
    // 直接present已写入截图的backbuffer（不清除，避免覆盖截图像素）
    dx11Present(0);
    // 现在backbuffer已有截图内容，显示窗口
    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);

    void* srv = dx11GetTextureSRV(g_ctx.screenTexId);
    dbgPrint("[screenshot] texture SRV=%p\n", srv);

    // 主循环
    LARGE_INTEGER freq, prev;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&prev);
    MSG msg;
    int frameCount = 0;

    while (!g_ctx.shouldQuit) {
        // 消息泵
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) { g_ctx.shouldQuit = true; break; }
        }
        if (g_ctx.shouldQuit) break;

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        double dt = (double)(now.QuadPart - prev.QuadPart) / (double)freq.QuadPart;
        prev = now;
        frameCount++;

        // 退出条件：提示显示完毕后退出
        if (g_ctx.msgTimer <= 0 && (g_ctx.showSavedMsg || g_ctx.showCopiedMsg)) {
            g_ctx.showSavedMsg = false;
            g_ctx.showCopiedMsg = false;
            g_ctx.shouldQuit = true;
            break;
        }

        // Write screenshot to backbuffer FIRST (before setting RTV)
        // (refine3 项18e) screenBGRA 静态内容仅上传一次(GPU纹理常驻),
        // 每帧只做 GPU-GPU CopyResource — 旧实现每帧 CPU→GPU UpdateSubresource
        // 4K≈33MB×帧率 纯浪费(提示窗存活期数百次冗余上传)。
        if (g_ctx.screenBGRA) {
            static ID3D11Texture2D* s_stagingTex = nullptr;
            static int s_stagingW = 0, s_stagingH = 0;
            static bool s_stagingUploaded = false;
            if (!s_stagingTex || s_stagingW != g_ctx.screenW || s_stagingH != g_ctx.screenH) {
                if (s_stagingTex) s_stagingTex->Release();
                D3D11_TEXTURE2D_DESC td = {};
                td.Width = g_ctx.screenW; td.Height = g_ctx.screenH;
                td.MipLevels = 1; td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                g_dx11.device->CreateTexture2D(&td, nullptr, &s_stagingTex);
                s_stagingW = g_ctx.screenW; s_stagingH = g_ctx.screenH;
                s_stagingUploaded = false;   // 新纹理需首次上传
            }
            if (s_stagingTex) {
                if (!s_stagingUploaded) {
                    g_dx11.context->UpdateSubresource(s_stagingTex, 0, nullptr, g_ctx.screenBGRA, g_ctx.screenW * 4, 0);
                    s_stagingUploaded = true;
                }
                ID3D11Texture2D* backBuf = nullptr;
                g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuf);
                if (backBuf) {
                    g_dx11.context->CopyResource(backBuf, s_stagingTex);
                    backBuf->Release();
                }
            }
        }

        // Setup render target (AFTER screenshot is written to backbuffer)
        dx11BeginFrame();
        // ImGui UI overlay
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGuiIO& io2 = ImGui::GetIO();
        io2.DisplaySize = ImVec2((float)g_ctx.screenW, (float)g_ctx.screenH);
        io2.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
        ImGui::NewFrame();
        // 每帧NewFrame后立即设置字号（完全复制renderer.cpp的做法）
        {
            float uiSize = dpi((float)g_config.uiFontSize);
            ImGui::GetStyle().FontSizeBase = uiSize;
            ImGui::PushFont(nullptr, uiSize);
        }
        handleScreenshotInput();
        // Poll async font scan results (populates g_fontFamilies for font combo, lazy loading)
        pollFontLoading(0);
        renderScreenshotUI(dt);
        ImGui::PopFont();
        ImGui::Render();
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        dx11Present(0);
    }

    // 清理
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    if (g_ctx.screenTexId) {
        dx11DestroyTexture(g_ctx.screenTexId);
        g_ctx.screenTexId = 0;
    }
    if (g_ctx.screenRGBA) delete[] g_ctx.screenRGBA;
    if (g_ctx.screenBGRA) delete[] g_ctx.screenBGRA;
    dx11Shutdown();
    DestroyWindow(hwnd);
    if (SUCCEEDED(comInit)) CoUninitialize();

    return 0;
}

#endif // _WIN32
