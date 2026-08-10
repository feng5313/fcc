// ============================================================================
// fcc Photo Editor — UI (Rewritten 2026-08-09: 非全屏吸附面板模式)
//
// 架构变更:
// - 放弃全屏编辑模式，面板直接在renderFrame()内渲染
// - 左面板(编辑面板): 工具+属性+调色滤镜，吸附图片左边缘
// - 右面板(图层面板): 缩略图+状态按钮，吸附图片右边缘
// - 画布交互直接在图片显示区域(g_viewer坐标)
// - 右键弹编辑菜单(不再拖动平移)
// - 无独立ImGui帧管理，由renderFrame()统一管理
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS
#include "editor_ui.h"
#include "editor.h"
#include "editor_paint.h"
#include "editor_history.h"
#include "../viewer.h"
#include "../config.h"
#include "../i18n.h"
#include "../settings_ui.h"
#include "../curve.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "../render_backend.h"
#include "../keybind_system.h"
#include "stb_image.h"

#ifdef FCC_USE_DX11
#include "../dx11_context.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
extern "C" void* dx11GetTextureSRV(uint32_t);
static ImTextureID toImTex(uint32_t h){return h?(ImTextureID)dx11GetTextureSRV(h):(ImTextureID)nullptr;}
#else
static ImTextureID toImTex(uint32_t h){return (ImTextureID)(intptr_t)h;}
#endif

#ifdef _WIN32
#include <windows.h>
#endif
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
namespace fs=std::filesystem;

namespace editor {

// 编辑器专用贝塞尔曲线集 (与物体区域曲线分离)
// enterEditor时设置g_overlay.activeCurveOverride指向此向量
// exitEditor时清除override
static std::vector<BezierCurve> s_editorCurves;

// 曲线mask脏标志: 文件作用域, 供renderRightPanel可见性切换设置
static bool s_curveMaskDirty=true;
// 曲线计数(跨帧状态): 文件作用域, 供enter/exit reset
static int s_lastTotalCurves=0;

// 进入/退出编辑器曲线模式 (供editor.cpp调用)
// 完全隔离编辑器曲线数据与看图模式overlay状态
static bool s_savedOverlayVisible = false; // 看图模式的overlay.visible备份
static bool s_hasSavedOverlay = false;

void editorEnterCurveMode() {
    // 保存看图模式的overlay状态
    s_savedOverlayVisible = g_overlay.visible;
    s_hasSavedOverlay = true;
    s_editorCurves.clear();
    g_overlay.activeCurveOverride = &s_editorCurves;
    g_overlay.resetInteraction();
    s_curveMaskDirty = true;
    s_lastTotalCurves = 0;
    clearHistory(); // 统一历史, 清空
}
void editorExitCurveMode() {
    g_overlay.activeCurveOverride = nullptr;
    s_editorCurves.clear();
    g_overlay.resetInteraction();
    // 恢复看图模式的overlay状态 (不残留编辑器的影响)
    if (s_hasSavedOverlay) {
        g_overlay.visible = s_savedOverlayVisible;
        s_hasSavedOverlay = false;
    }
    clearHistory(); // 统一历史, 清空
    // 重置编辑器曲线同步的static状态
    s_curveMaskDirty = true;
    s_lastTotalCurves = 0;
}


// 从curve图层重建overlay曲线(用于合并/undo/redo后同步)
static void syncOverlayFromCurveLayers(){
    auto&ctx=editorCtx();
    auto&curves=g_overlay.currentCurves();
    curves.clear();
    for(auto&lyr:ctx.layers){
        if(!lyr||!lyr->isCurveLayer||!lyr->visible)continue;
        for(const auto&curvePts:lyr->curveAnchors){
            if(curvePts.size()<3)continue;
            BezierCurve bc;
            bc.anchors.reserve(curvePts.size());
            for(const auto&pt:curvePts)bc.anchors.push_back({pt.x,pt.y});
            curves.push_back(std::move(bc));
        }
    }
    int visCurveTotal=0;
    for(auto&lyr:ctx.layers){
        if(lyr&&lyr->isCurveLayer&&lyr->visible)visCurveTotal+=(int)lyr->curveAnchors.size();
    }
    s_lastTotalCurves=visCurveTotal;
    s_curveMaskDirty=true;
    g_overlay.resetInteraction();
}

static bool s_frameBuilt=false;
TouchGestureState g_touchGesture;

// ── 面板状态 ──
struct PaintState{bool painting=false;float lx=0,ly=0;double lastPaintTime=0;float offX=0,offY=0;
    // GPU画笔: 追踪上次已绘制的GPU坐标
    bool gpuActive=false;        // 正在使用GPU画笔
    float gpuLX=0,gpuLY=0;       // 上次GPU绘制坐标(画布像素坐标)
    Layer* gpuLayer=nullptr;     // 当前GPU绘制的目标图层
    bool gpuErase=false;         // 是否擦除模式
};
static PaintState s_paint;

// 图层缩放参数: 合并到Move工具的滚轮缩放
static float s_layerScaleSpeed = 10.f; // 滚轮缩放步进像素 (1~100, 默认10)

// 另存为文件路径 (持久化到内存, 空时需要先浏览)
static std::string s_saveAsPath;
// 自动合并开关 (默认开, 图层编辑结束时自动执行mergeAllExceptBase)
static bool s_autoMergeOn = true;
// 自动合并脏标志: 仅在图层结构变化时置true, renderRightPanel检测后执行一次合并即清除
// 避免每帧无条件执行mergeAllExceptBase导致帧率暴降
static bool s_autoMergeDirty = false;

// GPU画笔: Krita-style dab spacing
// CPU计算dab位置(仅浮点运算), GPU渲染所有dab像素
// 沿路径以spacing=radius*0.1间距放置dab, 保证笔迹完全连续
static float s_remDist = 0.f; // 跨帧残留距离

// GPU选区纹理: 从EditorContext::selection上传到GPU, 供画笔shader裁剪
static render::TexHandle s_selTex = render::INVALID_TEX;
static int s_selTexW = 0, s_selTexH = 0;
static uint32_t s_selTexVersion = 0;

// 获取或更新选区GPU纹理, 无选区时返回INVALID_TEX
static render::TexHandle getSelectionTexture() {
    auto& ctx = editorCtx();
    if (!ctx.selection.hasSelection() || ctx.canvasW <= 0 || ctx.canvasH <= 0) {
        return render::INVALID_TEX;
    }
    // 选区变化(version不匹配)时重建纹理
    if (s_selTexVersion != ctx.selection.version ||
        s_selTexW != ctx.canvasW || s_selTexH != ctx.canvasH ||
        s_selTex == render::INVALID_TEX) {
        if (s_selTex != render::INVALID_TEX && render::g_backend) {
            render::g_backend->destroyTexture(s_selTex);
            s_selTex = render::INVALID_TEX;
        }
        if (render::g_backend) {
            // selection.mask是灰度数组, 转为RGBA (A=mask值)
            std::vector<uint8_t> selRGBA((size_t)ctx.canvasW * ctx.canvasH * 4);
            for (size_t i = 0; i < (size_t)ctx.canvasW * ctx.canvasH; i++) {
                selRGBA[i*4+0] = 0;
                selRGBA[i*4+1] = 0;
                selRGBA[i*4+2] = 0;
                selRGBA[i*4+3] = ctx.selection.mask[i];
            }
            s_selTex = render::g_backend->createTexture(selRGBA.data(), ctx.canvasW, ctx.canvasH);
            s_selTexW = ctx.canvasW;
            s_selTexH = ctx.canvasH;
            s_selTexVersion = ctx.selection.version;
        }
    }
    return s_selTex;
}

static void gpuPaintSegment(Layer* l, float lx, float ly, float cx, float cy,
                            float radius, float hardness, float opacity,
                            const uint8_t color[4], bool eraser, float flow,
                            int shape,
                            render::TexHandle selTex = render::INVALID_TEX) {
    if (!l || !render::g_backend || l->w <= 0 || l->h <= 0) return;
    bool isMask = l->isMaskLayer || l->isCurveLayer;
    // 确保图层纹理存在(首次绘制时创建)
    render::TexHandle tex = isMask ? (render::TexHandle)l->maskTexHandle : (render::TexHandle)l->texHandle;
    if (!tex) {
        if (isMask) { l->uploadMaskTexture(); }
        else { l->uploadTexture(); }
        tex = isMask ? (render::TexHandle)l->maskTexHandle : (render::TexHandle)l->texHandle;
        if (!tex) return;
    }

    // 流量(flow)实现真实效果:
    // flow控制每dab的alpha上限 — 低flow=颜色逐渐堆积(需多次dab叠加才饱和)
    // 间距保持恒定(基于radius), 不随flow变化 — 避免断续效果
    // 这是Photoshop/Krita的标准flow行为
    float dabOpacity = opacity * flow; // 每dab实际透明度 = opacity * flow
    float dx = cx - lx, dy = cy - ly;
    float segLen = std::sqrt(dx*dx + dy*dy);
    // 恒定间距: Krita标准 = radius * 0.1 (紧密, 保证笔迹连续)
    float spacing = std::max(1.0f, radius * 0.1f);

    // 计算dab位置
    std::vector<float> dabX, dabY;
    if (segLen < 0.001f) {
        // 零长度: 单个dab
        dabX.push_back(cx);
        dabY.push_back(cy);
        s_remDist = 0.f;
    } else {
        // 沿路径放置dab, 考虑跨帧残留距离
        float nx = dx / segLen, ny = dy / segLen;
        float dist = s_remDist;
        while (dist <= segLen) {
            dabX.push_back(lx + nx * dist);
            dabY.push_back(ly + ny * dist);
            dist += spacing;
        }
        s_remDist = dist - segLen;
        // 确保至少有一个dab
        if (dabX.empty()) {
            dabX.push_back(cx);
            dabY.push_back(cy);
            s_remDist = 0.f;
        }
    }

    // GPU: 进入RT → 绘制所有dab → 退出RT
    render::g_backend->beginPaintTarget(tex);
    float r = color[0] / 255.f, g = color[1] / 255.f, b = color[2] / 255.f;
    // 对mask图层: 用paint模式(0)在mask上画擦除强度
    // 对普通图层: 画笔用paint(0), Ctrl擦除用erase(1)
    int blendMode = isMask ? 0 : (eraser ? 1 : 0);
    render::g_backend->paintDabs(dabX.data(), dabY.data(), (int)dabX.size(),
                                 radius, hardness, dabOpacity,
                                 r, g, b, blendMode, l->w, l->h, selTex, shape);
    render::g_backend->endPaintTarget();
    if (isMask) l->maskTexDirty = false;
    else l->texDirty = false;
}

// GPU画笔: 笔画结束 — 回读GPU数据供撤销/保存 (仅鼠标释放时调用一次)
static void gpuPaintEnd(Layer* l, bool eraser) {
    if (!l || !render::g_backend || l->w <= 0 || l->h <= 0) return;
    bool isMask = l->isMaskLayer || l->isCurveLayer;
    render::TexHandle tex = isMask ? (render::TexHandle)l->maskTexHandle : (render::TexHandle)l->texHandle;
    if (!tex) return;
    if (isMask) {
        static thread_local std::vector<uint8_t> tmp;
        tmp.resize((size_t)l->w * l->h * 4);
        render::g_backend->readbackTexture(tex, tmp.data(), 0, 0, l->w, l->h);
        if (l->eraseMask.size() != (size_t)l->w * l->h) l->initEraseMask();
        for (size_t i = 0; i < (size_t)l->w * l->h; i++) {
            l->eraseMask[i] = tmp[i * 4 + 3];
        }
        l->maskTexDirty = false;
        l->invalidateMaskDirtyRect();
    } else {
        render::g_backend->readbackTexture(tex, l->pixels.data(), 0, 0, l->w, l->h);
        l->texDirty = false;
        l->invalidateDirtyRect();
    }
}
struct SelState{bool sel=false;float sx=0,sy=0,cx=0,cy=0;std::vector<float> lasso;};
static SelState s_sel;
struct GradState{bool drag=false;float sx=0,sy=0;};
static GradState s_grad;
struct TextState{bool placing=false;};
static TextState s_text;
static ClipboardData s_clip;
bool s_showSaveDialog=false; // 退出时保存确认对话框 (extern in editor_ui.h)
// 颜色选择器窗口状态
static bool s_fgPickerOpen=false,s_bgPickerOpen=false;
static ImVec2 s_fgPickerPos(0,0), s_bgPickerPos(0,0); // 按钮位置(选择器弹出处)

// ── 面板吸附状态机 (完全照搬master粒子面板架构) ──
// snap编码: 0=none, 1=panelLeft→imgRight, 2=panelRight→imgLeft, 3=panelLeft→imgLeft, 4=panelRight→imgRight
// 同理snapY: 1=panelTop→imgBottom, 2=panelBottom→imgTop, 3=panelTop→imgTop, 4=panelBottom→imgBottom
static const float SNAP_THRESHOLD = 20.f;

struct PanelSnapState {
    bool valid = false;
    bool wasOpen = false;
    int snapX = 0, snapY = 0;
    bool isLeftSide = true;
    int repositionFrames = 0;
    float lastWinH = 0, lastWinBottom = 0;
    // 面板区域 (供hit-test)
    float pos_x = 0, pos_y = 0, w = 0, h = 0;
};
static PanelSnapState s_leftPanel, s_rightPanel;
static struct RightPanelInit{RightPanelInit(){s_rightPanel.isLeftSide=false;}}s_rightInit;

// 公共接口: 获取面板状态
PanelState getLeftPanelState(){PanelState p;p.valid=s_leftPanel.valid;p.pos_x=s_leftPanel.pos_x;p.pos_y=s_leftPanel.pos_y;p.w=s_leftPanel.w;p.h=s_leftPanel.h;p.isLeftSide=s_leftPanel.isLeftSide;return p;}
PanelState getRightPanelState(){PanelState p;p.valid=s_rightPanel.valid;p.pos_x=s_rightPanel.pos_x;p.pos_y=s_rightPanel.pos_y;p.w=s_rightPanel.w;p.h=s_rightPanel.h;p.isLeftSide=s_rightPanel.isLeftSide;return p;}

// 面板不可交换 — 保持相对位置永远不变
static void checkPanelSwap(){}

// 获取图片屏幕矩形
static void getImageRect(float&imgL,float&imgT,float&imgR,float&imgB){
    auto&v=g_viewer;
    if(!v.dimsLoaded){imgL=imgT=0;imgR=v.screenW;imgB=v.screenH;return;}
    float cx=v.screenW*0.5f+v.offsetX, cy=v.screenH*0.5f+v.offsetY;
    float hw=v.baseW*v.scale*0.5f, hh=v.baseH*v.scale*0.5f;
    if(v.isRotated90())std::swap(hw,hh);
    imgL=cx-hw;imgT=cy-hh;imgR=cx+hw;imgB=cy+hh;
}

// clampPanelToScreen: 面板不得露出窗口外
static void clampPanelToScreen(float&x,float&y,float w,float h){
    auto&v=g_viewer;
    float realSW=v.screenW>0?v.screenW:1920.f;
    float realSH=v.screenH>0?v.screenH:1080.f;
    const float m=8.f;
    float maxX=std::max(m,realSW-w-m);
    float maxY=std::max(m,realSH-h-m);
    if(x<m)x=m; if(y<m)y=m;
    if(x>maxX)x=maxX; if(y>maxY)y=maxY;
}

// ── 面板吸附+图片跟随: 完全照搬master粒子面板renderUI中的逻辑 ──
// 三阶段: 1) 打开前N帧精确定位 2) 用户拖动面板时图片跟随 3) 吸附后跟随图片移动
static void updatePanelSnap(const char* winName, PanelSnapState& st, float defaultX, float defaultY){
    auto& v = g_viewer;
    ImVec2 curPos = ImGui::GetWindowPos();
    ImVec2 curSize = ImGui::GetWindowSize();

    // ── 首次打开: 初始化吸附状态 ──
    if(!st.wasOpen){
        st.wasOpen = true;
        st.snapX = st.isLeftSide ? 2 : 1;
        st.snapY = 3;
        st.repositionFrames = 3;
        st.lastWinH = curSize.y;
        st.lastWinBottom = curPos.y + curSize.y;
        st.valid = true;
        st.pos_x = curPos.x; st.pos_y = curPos.y;
        st.w = curSize.x; st.h = curSize.y;
        return;
    }

    // 图片屏幕矩形
    float cx = v.screenW*0.5f+v.offsetX, cy = v.screenH*0.5f+v.offsetY;
    float hw = v.baseW*v.scale*0.5f, hh = v.baseH*v.scale*0.5f;
    if(v.isRotated90()) std::swap(hw,hh);
    float imgL = cx-hw, imgT = cy-hh, imgR = cx+hw, imgB = cy+hh;

    float pL = curPos.x, pT = curPos.y;
    float pR = curPos.x + curSize.x, pB = curPos.y + curSize.y;

    // 检测用户是否正在拖拽本面板
    bool isMoving = false;
    {
        ImGuiWindow* win = ImGui::GetCurrentWindowRead();
        if(win && GImGui->MovingWindow == win) isMoving = true;
    }

    // 根据吸附类型计算目标X
    auto targetXForSnap = [&](int snap)->float{
        switch(snap){
        case 1: return imgR;
        case 2: return imgL - curSize.x;
        case 3: return imgL;
        case 4: return imgR - curSize.x;
        default: return curPos.x;
        }
    };
    auto targetYForSnap = [&](int snap)->float{
        switch(snap){
        case 1: return imgB;
        case 2: return imgT - curSize.y;
        case 3: return imgT;
        case 4: return imgB - curSize.y;
        default: return curPos.y;
        }
    };

    // 打开后前N帧: 精确定位 (AlwaysAutoResize需要数帧收敛)
    if(st.repositionFrames > 0 && v.dimsLoaded){
        float tx = targetXForSnap(st.snapX);
        float ty = targetYForSnap(st.snapY);
        clampPanelToScreen(tx, ty, curSize.x, curSize.y);
        ImGui::SetWindowPos(ImVec2(tx, ty));
        st.repositionFrames--;
        st.lastWinH = curSize.y;
        st.lastWinBottom = ty + curSize.y;
    }
    // 检测高度变化(展开/折叠): 无吸附时保持底部固定
    else if(st.lastWinH > 0 && !st.snapX && !st.snapY){
        if(fabs(curSize.y - st.lastWinH) > 0.5f){
            float newY = st.lastWinBottom - curSize.y;
            float newX = curPos.x;
            clampPanelToScreen(newX, newY, curSize.x, curSize.y);
            ImGui::SetWindowPos(ImVec2(newX, newY));
            st.lastWinBottom = newY + curSize.y;
        } else {
            st.lastWinBottom = curPos.y + curSize.y;
        }
        st.lastWinH = curSize.y;
    }

    // ── 吸附逻辑 + 图片跟随 (只在图片加载后执行) ──
    if(v.dimsLoaded && st.repositionFrames <= 0){
        if(isMoving){
            // ── 用户拖拽面板: 图片跟随移动 (维持面板与图片的相对位置关系) ──
            // ImGui拖拽窗口时MouseDelta即为面板移动量, 图片施加相同位移
            float dx = ImGui::GetIO().MouseDelta.x;
            float dy = ImGui::GetIO().MouseDelta.y;
            if(dx != 0.f || dy != 0.f){
                v.offsetX += dx;
                v.offsetY += dy;
                // 同步targetOffset并关闭动画插值, 防止renderer的offsetAnimating覆盖offset
                v.targetOffsetX = v.offsetX;
                v.targetOffsetY = v.offsetY;
                v.offsetAnimating = false;
                v.needsUpdate = true;
            }

            // 拖拽后重新读取图片矩形 (offsetX/Y已变化)
            cx = v.screenW*0.5f+v.offsetX; cy = v.screenH*0.5f+v.offsetY;
            hw = v.baseW*v.scale*0.5f; hh = v.baseH*v.scale*0.5f;
            if(v.isRotated90()) std::swap(hw,hh);
            imgL = cx-hw; imgT = cy-hh; imgR = cx+hw; imgB = cy+hh;
            curPos = ImGui::GetWindowPos();
            pL = curPos.x; pT = curPos.y;
            pR = curPos.x+curSize.x; pB = curPos.y+curSize.y;

            // ── 用户拖拽面板: 检测吸附 ──
            float newX = curPos.x, newY = curPos.y;
            int newSnapX = 0, newSnapY = 0;

            float bestDX = SNAP_THRESHOLD + 1;
            if(std::abs(pL - imgR) < bestDX){bestDX=std::abs(pL-imgR);newX=imgR;newSnapX=1;}
            if(std::abs(pR - imgL) < bestDX){bestDX=std::abs(pR-imgL);newX=imgL-curSize.x;newSnapX=2;}
            if(std::abs(pL - imgL) < bestDX){bestDX=std::abs(pL-imgL);newX=imgL;newSnapX=3;}
            if(std::abs(pR - imgR) < bestDX){bestDX=std::abs(pR-imgR);newX=imgR-curSize.x;newSnapX=4;}

            float bestDY = SNAP_THRESHOLD + 1;
            if(std::abs(pT - imgB) < bestDY){bestDY=std::abs(pT-imgB);newY=imgB;newSnapY=1;}
            if(std::abs(pB - imgT) < bestDY){bestDY=std::abs(pB-imgT);newY=imgT-curSize.y;newSnapY=2;}
            if(std::abs(pT - imgT) < bestDY){bestDY=std::abs(pT-imgT);newY=imgT;newSnapY=3;}
            if(std::abs(pB - imgB) < bestDY){bestDY=std::abs(pB-imgB);newY=imgB-curSize.y;newSnapY=4;}

            st.snapX = newSnapX; st.snapY = newSnapY;
            if(newSnapX==1||newSnapX==3) st.isLeftSide=false;
            else if(newSnapX==2||newSnapX==4) st.isLeftSide=true;
            if(newSnapX||newSnapY){
                clampPanelToScreen(newX, newY, curSize.x, curSize.y);
                ImGui::SetWindowPos(ImVec2(newX, newY));
            }
        } else if(st.snapX || st.snapY){
            // ── 面板未被拖拽但已吸附: 跟随图片移动/缩放 ──
            float tx = targetXForSnap(st.snapX);
            float ty = targetYForSnap(st.snapY);
            clampPanelToScreen(tx, ty, curSize.x, curSize.y);
            if(std::abs(curPos.x - tx) > 0.5f || std::abs(curPos.y - ty) > 0.5f)
                ImGui::SetWindowPos(ImVec2(tx, ty));
            st.lastWinH = curSize.y;
            st.lastWinBottom = ty + curSize.y;
        }
    }

    // 最终钳制: 不露出屏幕外
    {
        ImVec2 p = ImGui::GetWindowPos();
        float x = p.x, y = p.y;
        clampPanelToScreen(x, y, curSize.x, curSize.y);
        if(std::abs(x-p.x) > 0.5f || std::abs(y-p.y) > 0.5f)
            ImGui::SetWindowPos(ImVec2(x, y));
    }

    // 更新面板区域记录 (供hit-test使用)
    ImVec2 finalPos = ImGui::GetWindowPos();
    st.pos_x = finalPos.x; st.pos_y = finalPos.y;
    st.w = curSize.x; st.h = curSize.y;
}

// ============================================================================
// 笔迹预览: 用真实paintLine在offscreen Layer上渲染笔迹, 上传GPU纹理, ImGui::Image显示
// 缓存纹理, 仅参数变化时重新渲染
// ============================================================================
struct BrushPreviewCache {
    render::TexHandle tex = render::INVALID_TEX;
    int w = 0, h = 0;
    // 参数指纹: 检测参数是否变化
    float sz=0, hd=0, op=0, fl=0;
    int sh=-1;
    uint8_t col[4]={0,0,0,0};
    bool valid=false;
};
static BrushPreviewCache s_brushPreviewCache;
static BrushPreviewCache s_presetPreviewCache[8]; // 预设画笔图标缓存

static void renderBrushPreviewTexture(BrushPreviewCache& cache, float brushSize, float hardness,
                                       float opacity, float flow, int shape, const uint8_t color[4],
                                       int texW, int texH, bool horizontal=true) {
    // 检查是否需要重新渲染
    bool needRerender = !cache.valid || cache.w != texW || cache.h != texH ||
        cache.sz != brushSize || cache.hd != hardness || cache.op != opacity ||
        cache.fl != flow || cache.sh != shape ||
        cache.col[0]!=color[0] || cache.col[1]!=color[1] || cache.col[2]!=color[2] || cache.col[3]!=color[3];
    if(!needRerender && cache.tex != render::INVALID_TEX) return;

    // 创建临时图层用于真实画笔渲染
    Layer tmpLayer("preview", texW, texH);
    // 画一条波浪线模拟笔迹
    // 缩放画笔大小到预览纹理尺寸: 大画笔不超过纹理高度的50%
    float maxR = texH * 0.3f;
    float renderRadius = std::clamp(brushSize * 0.5f * 0.4f, 2.0f, maxR);
    // 流量真实效果: 每dab透明度 = opacity * flow (与GPU一致)
    float dabOpacity = opacity * flow;
    // flow控制dab间距: flow=1紧密, flow=0.01稀疏
    float dabSpacing = std::max(1.0f, renderRadius * 2.0f * (0.1f + (1.0f - flow) * 0.9f));

    if(horizontal) {
        // 水平波浪笔迹 — 曲率加倍 (4π周期, 增强波浪感)
        float midY = texH * 0.5f;
        float prevX = 2.f, prevY = midY;
        bool first = true;
        for(float x = 2.f; x < texW - 2.f; x += dabSpacing) {
            float t = x / (float)(texW - 4);
            float y = midY + sinf(t * 3.14159265f * 4.f) * texH * 0.2f;
            if(!first) {
                paintLine(&tmpLayer, prevX, prevY, x, y, renderRadius, color, hardness, dabOpacity, false, nullptr, shape);
            } else {
                paintDot(&tmpLayer, x, y, renderRadius, color, hardness, dabOpacity, false, nullptr, shape);
                first = false;
            }
            prevX = x; prevY = y;
        }
        // 末端dab
        paintDot(&tmpLayer, prevX, prevY, renderRadius, color, hardness, dabOpacity, false, nullptr, shape);
    } else {
        // 短垂直笔迹 (用于预设图标) — 曲率加倍
        float midX = texW * 0.5f;
        float prevX = midX, prevY = 2.f;
        bool first = true;
        for(float y = 2.f; y < texH - 2.f; y += dabSpacing) {
            float t = y / (float)(texH - 4);
            float x = midX + sinf(t * 3.14159265f * 4.f) * texW * 0.15f;
            if(!first) {
                paintLine(&tmpLayer, prevX, prevY, x, y, renderRadius, color, hardness, dabOpacity, false, nullptr, shape);
            } else {
                paintDot(&tmpLayer, x, y, renderRadius, color, hardness, dabOpacity, false, nullptr, shape);
                first = false;
            }
            prevX = x; prevY = y;
        }
        paintDot(&tmpLayer, prevX, prevY, renderRadius, color, hardness, dabOpacity, false, nullptr, shape);
    }

    // 上传GPU纹理
    if(!render::g_backend) return;
    if(cache.tex != render::INVALID_TEX) {
        render::g_backend->destroyTexture(cache.tex);
        cache.tex = render::INVALID_TEX;
    }
    cache.tex = render::g_backend->createTexture(tmpLayer.pixels.data(), texW, texH);
    cache.w = texW;
    cache.h = texH;
    cache.sz = brushSize; cache.hd = hardness; cache.op = opacity;
    cache.fl = flow; cache.sh = shape;
    cache.col[0]=color[0]; cache.col[1]=color[1]; cache.col[2]=color[2]; cache.col[3]=color[3];
    cache.valid = true;
}

static void cleanupBrushPreviewCache() {
    if(render::g_backend) {
        if(s_brushPreviewCache.tex != render::INVALID_TEX) {
            render::g_backend->destroyTexture(s_brushPreviewCache.tex);
            s_brushPreviewCache.tex = render::INVALID_TEX;
        }
        for(int i=0;i<8;i++) {
            if(s_presetPreviewCache[i].tex != render::INVALID_TEX) {
                render::g_backend->destroyTexture(s_presetPreviewCache[i].tex);
                s_presetPreviewCache[i].tex = render::INVALID_TEX;
            }
        }
    }
    s_brushPreviewCache.valid = false;
    for(int i=0;i<8;i++) s_presetPreviewCache[i].valid = false;
}

// ============================================================================
// 矢量图标
// ============================================================================
// 笔刷形状图标绘制: shape 0-7
static void drawBrushShapeIcon(ImDrawList*dl,const ImVec2&c,float s,int shape,ImU32 col){
    float cx=c.x,cy=c.y,halfS=s*0.5f;
    switch(shape){
    case 0: // 圆形: 实心圆 + 硬度环
        dl->AddCircleFilled(c,halfS*0.7f,col,24);
        dl->AddCircle(c,halfS*0.9f,col,24,1.5f);
        break;
    case 1: // 方形: 实心方形
        dl->AddRectFilled({cx-halfS*0.7f,cy-halfS*0.7f},{cx+halfS*0.7f,cy+halfS*0.7f},col);
        break;
    case 2: { // 斜条: 45度扁菱形 (水平翻转)
        float c45=0.7071f,s45=0.7071f;
        float len=halfS*0.8f, wd=halfS*0.2f;
        // 水平翻转: x坐标取负
        dl->AddQuadFilled(
            {cx-(-len*c45-wd*s45), cy-len*s45+wd*c45},
            {cx-(-len*c45+wd*s45), cy+len*s45-wd*c45},
            {cx-(len*c45+wd*s45), cy+len*s45-wd*c45},
            {cx-(len*c45-wd*s45), cy-len*s45+wd*c45},
            col);
        break;}
    case 3: { // 粉笔: Krita风格 - 不规则实心块 + 边缘粗糙碎片
        // 主体: 略不规则的多边形块 (粉笔有磨损边缘)
        dl->PathClear();
        const float chalkShape[][2] = {
            {-0.55f,-0.5f},{-0.2f,-0.65f},{0.3f,-0.6f},{0.6f,-0.3f},
            {0.65f,0.1f},{0.45f,0.5f},{0.1f,0.6f},{-0.3f,0.55f},{-0.6f,0.2f},
        };
        for(int i=0;i<9;i++){
            dl->PathLineTo({cx+chalkShape[i][0]*halfS, cy+chalkShape[i][1]*halfS});
        }
        dl->PathFillConvex(col);
        // 边缘粗糙碎片 (粉笔颗粒感)
        const float chalkDots[][3] = {
            {-0.75f,-0.3f,0.10f},{0.68f,-0.55f,0.08f},{-0.5f,0.72f,0.12f},{0.8f,0.35f,0.07f},
            {0.2f,-0.85f,0.09f},{-0.85f,0.15f,0.08f},{0.55f,0.78f,0.10f},{-0.35f,-0.78f,0.07f},
            {0.85f,-0.15f,0.06f},{-0.65f,-0.6f,0.05f},
        };
        for(int i=0;i<10;i++){
            float dx=chalkDots[i][0]*halfS, dy=chalkDots[i][1]*halfS, r=chalkDots[i][2]*halfS;
            dl->AddCircleFilled({cx+dx,cy+dy},r,col,5);
        }
        break;}
    case 4: { // 喷枪: Krita风格 - 中心渐实 + 向外渐散的密集小点
        // 中心渐变圆 (喷枪中心密集区)
        for(int r2=5;r2>=1;r2--){
            float alpha=(6-r2)/6.f;
            ImU32 dCol = (col & 0x00FFFFFFu) | ((uint32_t)((col>>24)*alpha) << 24);
            dl->AddCircleFilled(c,halfS*(0.1f+r2*0.07f),dCol,16);
        }
        // 外围散点 (喷枪散射颗粒, 密度随距离递减)
        const float airDots[][3] = {
            {0.0f,-0.45f,0.06f},{0.35f,-0.25f,0.05f},{-0.4f,-0.15f,0.055f},
            {0.5f,0.2f,0.045f},{-0.55f,0.3f,0.04f},{0.15f,0.5f,0.05f},
            {-0.2f,0.55f,0.04f},{0.7f,0.0f,0.035f},{-0.65f,-0.05f,0.035f},
            {0.0f,0.75f,0.03f},{0.75f,0.45f,0.025f},{-0.7f,0.55f,0.025f},
            {0.6f,-0.4f,0.03f},{-0.55f,-0.5f,0.03f},{0.3f,0.7f,0.025f},
            {-0.35f,-0.65f,0.025f},
        };
        for(int i=0;i<16;i++){
            float dx=airDots[i][0]*halfS, dy=airDots[i][1]*halfS, r=airDots[i][2]*halfS;
            float dist=sqrtf(airDots[i][0]*airDots[i][0]+airDots[i][1]*airDots[i][1]);
            float a=std::max(0.2f,1.f-dist*1.2f);
            ImU32 dCol = (col & 0x00FFFFFFu) | ((uint32_t)((col>>24)*a) << 24);
            dl->AddCircleFilled({cx+dx,cy+dy},r,dCol,5);
        }
        break;}
    case 5: { // 星形: Krita风格 - 5角星 + 清晰锐利的尖角
        dl->PathClear();
        float sr=halfS*0.9f, sir=halfS*0.35f;
        for(int i=0;i<10;i++){
            float ang=i*3.14159265f/5-3.14159265f/2;
            float r2=(i%2==0)?sr:sir;
            dl->PathLineTo({cx+cosf(ang)*r2,cy+sinf(ang)*r2});
        }
        dl->PathFillConvex(col);
        // 中心高光 (星形核心更亮)
        ImU32 brightCol = (col & 0x00FFFFFFu) | ((uint32_t)((col>>24)*1.0f) << 24);
        // 用稍亮的颜色画小核心
        dl->AddCircleFilled(c,halfS*0.15f,brightCol,8);
        break;}
    case 6: { // 纹理: Krita风格 - 蜂窝六边形网格
        float cellR=halfS*0.18f;
        float dx2=cellR*1.732f;  // sqrt(3)
        float dy2=cellR*1.5f;
        // 中心六边形
        dl->PathClear();
        for(int i=0;i<6;i++){
            float a=i*3.14159265f/3;
            dl->PathLineTo({cx+cosf(a)*cellR,cy+sinf(a)*cellR});
        }
        dl->PathFillConvex(col);
        // 环绕六边形 (蜂窝结构)
        for(int ring=1;ring<=2;ring++){
            for(int side=0;side<6;side++){
                float baseA=side*3.14159265f/3;
                for(int off=0;off<ring;off++){
                    float frac=(float)off/ring;
                    // 六边形蜂巢位置
                    float a1=baseA, a2=((side+1)%6)*3.14159265f/3;
                    float px=cosf(a1)*dx2*ring + frac*(cosf(a2)*dx2*ring-cosf(a1)*dx2*ring);
                    float py=sinf(a1)*dy2*ring*1.1547f + frac*(sinf(a2)*dy2*ring*1.1547f-sinf(a1)*dy2*ring*1.1547f);
                    float dd=sqrtf(px*px+py*py);
                    if(dd<=halfS*0.8f){
                        float a=std::max(0.3f,1.f-dd/(halfS*0.9f));
                        ImU32 dCol=(col & 0x00FFFFFFu)|((uint32_t)((col>>24)*a)<<24);
                        dl->PathClear();
                        float hx=cx+px, hy=cy+py;
                        for(int vi=0;vi<6;vi++){
                            float va=vi*3.14159265f/3;
                            dl->PathLineTo({hx+cosf(va)*cellR*0.7f,hy+sinf(va)*cellR*0.7f});
                        }
                        dl->PathFillConvex(dCol);
                    }
                }
            }
        }
        break;}
    case 7: // 扁平: 水平宽矩形
        dl->AddRectFilled({cx-halfS*0.85f,cy-halfS*0.3f},{cx+halfS*0.85f,cy+halfS*0.3f},col);
        break;
    }
}
enum EdIcon{EDI_Brush,EDI_Eraser,EDI_Fill,EDI_Gradient,EDI_Text,EDI_Picker,EDI_SelRect,EDI_SelLasso,EDI_SelMagic,EDI_SelEllipse,EDI_Move,EDI_Hand,EDI_Zoom,
    // 图层操作图标
    EDI_LayerUp,EDI_LayerDown,EDI_MergeDown,EDI_Delete,EDI_AddLayer,EDI_Duplicate,EDI_MergeAll,
    EDI_Visible,EDI_Hidden,EDI_Edit,EDI_FgColor,EDI_BgColor,
    // 面板功能图标
    EDI_Adjust,EDI_Filter,EDI_Canvas,EDI_AI,EDI_Undo,EDI_Redo,EDI_PlaceText,
    // 新增功能图标
    EDI_LayerScale, // 滚轮缩放图层: 平行四边形+上下箭头
    EDI_SaveAs,     // 另存为: 软盘图标
    EDI_Curve,      // 线框工具: 贝塞尔曲线
};
static void drawIcon(ImDrawList*dl,EdIcon ic,const ImVec2&c,float s,ImU32 col){
    float cx=c.x,cy=c.y;
    auto P=[&](float sx,float sy)->ImVec2{return{cx+(sx-12)/12*s,cy+(sy-12)/12*s};};
    float tk=s*0.09f;
    switch(ic){
    case EDI_Brush:{ // 画笔: 经典画笔图标 — 宽扁笔头(左下) + 细长笔杆(右上) + 金属箍
        // 笔头(梯形, 宽端在下, 窄端在上)
        ImVec2 bTip=P(5,21), bTip2=P(9,21); // 笔头底边(接触面)
        ImVec2 bTop1=P(8,16), bTop2=P(11,16); // 笔头顶端(连接金属箍)
        dl->AddQuadFilled(bTip,bTip2,bTop2,bTop1,col);
        // 金属箍(矩形, 稍浅色)
        ImU32 metalCol=IM_COL32(160,165,175,255);
        dl->AddRectFilled(P(8,13),P(11.5f,16),metalCol);
        // 笔杆(细长矩形, 从金属箍到右上)
        dl->AddRectFilled(P(8.5f,5),P(11,13),col);
        break;}
    case EDI_Eraser:dl->AddQuadFilled(P(5,14),P(11,8),P(18,15),P(12,21),col);break;
    case EDI_Fill:dl->AddQuadFilled(P(6,10),P(18,10),P(16,20),P(8,20),col);dl->AddLine(P(18,10),P(20,7),col,tk);dl->AddCircleFilled(P(8,22),s*0.1f,col,6);break;
    case EDI_Gradient:for(int i=0;i<8;i++){float t=(float)i/8;uint8_t v=(uint8_t)(60+t*180);float xa=5.f+i*1.75f,xb=5.f+(i+1)*1.75f;dl->AddRectFilled(P(xa,6),P(xb,18),IM_COL32(v,v,v,255));}dl->AddRect(P(5,6),P(19,18),IM_COL32(40,40,50,255),0,0,tk);break;
    case EDI_Text:dl->AddLine(P(5,6),P(19,6),col,tk*1.5f);dl->AddLine(P(12,6),P(12,19),col,tk*1.5f);dl->AddLine(P(8,19),P(16,19),col,tk*1.5f);break;
    case EDI_Picker:{ // 取色器: 经典滴管 — 粗圆头(右上) + 渐缩管身 + 尖头(左下)
        // 滴管管身: 从右上的圆头到左下的尖头, 用多段渐缩矩形填充
        ImVec2 headC=P(16,8); // 球头中心
        ImVec2 tip=P(7,16);   // 尖端 (管子缩短1/4)
        float headR=s*0.2f;
        // 方向
        float dx=tip.x-headC.x, dy=tip.y-headC.y;
        float dlen=sqrtf(dx*dx+dy*dy);
        float nx=dx/dlen, ny=dy/dlen;
        float px=-ny, py=nx; // 垂直方向
        // 管身用3段渐缩四边形
        float w0=s*0.09f, w1=s*0.06f, w2=s*0.03f, w3=s*0.01f;
        ImVec2 p0={headC.x+nx*headR*0.5f, headC.y+ny*headR*0.5f};
        ImVec2 p1={p0.x+nx*dlen*0.3f, p0.y+ny*dlen*0.3f};
        ImVec2 p2={p0.x+nx*dlen*0.65f, p0.y+ny*dlen*0.65f};
        ImVec2 p3=tip;
        dl->AddQuadFilled(
            {p0.x+px*w0,p0.y+py*w0},{p0.x-px*w0,p0.y-py*w0},
            {p1.x-px*w1,p1.y-py*w1},{p1.x+px*w1,p1.y+py*w1},col);
        dl->AddQuadFilled(
            {p1.x+px*w1,p1.y+py*w1},{p1.x-px*w1,p1.y-py*w1},
            {p2.x-px*w2,p2.y-py*w2},{p2.x+px*w2,p2.y+py*w2},col);
        dl->AddQuadFilled(
            {p2.x+px*w2,p2.y+py*w2},{p2.x-px*w2,p2.y-py*w2},
            {p3.x-px*w3,p3.y-py*w3},{p3.x+px*w3,p3.y+py*w3},col);
        // 球头(橡胶头)
        dl->AddCircleFilled(headC,headR,col,16);
        // 尖端高亮线
        dl->AddLine(p2,tip,col,tk*0.8f);
        break;}
    case EDI_SelRect:{float x0=cx-s*0.6f,x1=cx+s*0.6f,y0=cy-s*0.55f,y1=cy+s*0.55f,d=s*0.16f;for(float p=x0;p<x1;p+=d*2){float e=std::min(p+d,x1);dl->AddLine({p,y0},{e,y0},col,tk);dl->AddLine({p,y1},{e,y1},col,tk);}for(float p=y0;p<y1;p+=d*2){float e=std::min(p+d,y1);dl->AddLine({x0,p},{x0,e},col,tk);dl->AddLine({x1,p},{x1,e},col,tk);}break;}
    case EDI_SelEllipse:{for(int i=0;i<24;i+=2){float a0=i*2.f*3.14159265f/24,a1=(i+1)*2.f*3.14159265f/24;dl->AddLine({cx+cosf(a0)*s*0.6f,cy+sinf(a0)*s*0.5f},{cx+cosf(a1)*s*0.6f,cy+sinf(a1)*s*0.5f},col,tk);}break;}
    case EDI_SelLasso:{dl->PathClear();for(int i=0;i<=20;i++){float t=(float)i/20,a=t*2.f*3.14159265f,r=s*(0.5f+0.08f*sinf(a*3));dl->PathLineTo({cx+cosf(a)*r*0.9f,cy+sinf(a)*r*0.6f-s*0.05f});}dl->PathStroke(col,ImDrawFlags_Closed,tk);break;}
    case EDI_SelMagic:{ // 魔术棒: 经典魔杖 — 4条短线闪光(右上发光端) + 细杆(延伸到左下)
        ImVec2 starC=P(15,7);
        float sr=s*0.4875f; // 加大30% (0.375*1.3)
        // 棒子: 从星形下方延伸到左下
        ImVec2 stickEnd=P(6,18);
        float sdx=stickEnd.x-starC.x, sdy=stickEnd.y-starC.y;
        float sdlen=sqrtf(sdx*sdx+sdy*sdy);
        float snx=sdx/sdlen, sny=sdy/sdlen;
        float spx=-sny, spy=snx;
        // 棒子从星形边缘开始, 3段渐缩
        ImVec2 s0={starC.x+snx*sr*0.4f, starC.y+sny*sr*0.4f};
        ImVec2 s1={s0.x+snx*sdlen*0.3f, s0.y+sny*sdlen*0.3f};
        ImVec2 s2={s0.x+snx*sdlen*0.7f, s0.y+sny*sdlen*0.7f};
        float bw0=s*0.05f, bw1=s*0.04f, bw2=s*0.03f;
        dl->AddQuadFilled(
            {s0.x+spx*bw0,s0.y+spy*bw0},{s0.x-spx*bw0,s0.y-spy*bw0},
            {s1.x-spx*bw1,s1.y-spy*bw1},{s1.x+spx*bw1,s1.y+spy*bw1},col);
        dl->AddQuadFilled(
            {s1.x+spx*bw1,s1.y+spy*bw1},{s1.x-spx*bw1,s1.y-spy*bw1},
            {s2.x-spx*bw2,s2.y-spy*bw2},{s2.x+spx*bw2,s2.y+spy*bw2},col);
        dl->AddQuadFilled(
            {s2.x+spx*bw2,s2.y+spy*bw2},{s2.x-spx*bw2,s2.y-spy*bw2},
            {stickEnd.x-spx*bw2*0.5f,stickEnd.y-spy*bw2*0.5f},
            {stickEnd.x+spx*bw2*0.5f,stickEnd.y+spy*bw2*0.5f},col);
        // 4条短线闪光 (十字光芒: 水平、垂直、两条对角)
        float fl=sr*0.9f;  // 线长度
        float fw=s*0.07f;  // 线宽
        dl->AddLine({starC.x-fl,starC.y},{starC.x+fl,starC.y},col,fw); // 水平
        dl->AddLine({starC.x,starC.y-fl},{starC.x,starC.y+fl},col,fw); // 垂直
        float d=fl*0.7071f; // 对角线投影
        dl->AddLine({starC.x-d,starC.y-d},{starC.x+d,starC.y+d},col,fw*0.7f); // 右上-左下
        dl->AddLine({starC.x-d,starC.y+d},{starC.x+d,starC.y-d},col,fw*0.7f); // 左上-右下
        break;}
    case EDI_Move:{ // 移动+缩放图层: 平行四边形(图层) + 十字4方向箭头
        float a=s*0.5f;
        // 背景平行四边形 (表示图层)
        float pSkew=a*0.12f;
        ImU32 dimCol=(col&0x00FFFFFFu)|((uint32_t)((col>>24)*0.4f)<<24);
        dl->AddQuadFilled(
            {cx-a*0.55f+pSkew,cy-a*0.4f},
            {cx+a*0.55f+pSkew,cy-a*0.4f},
            {cx+a*0.55f-pSkew,cy+a*0.4f},
            {cx-a*0.55f-pSkew,cy+a*0.4f},dimCol);
        // 十字4方向箭头
        float lw=s*0.10f;
        float armLen=a*0.75f;
        float ah=a*0.28f;
        float aw=a*0.20f;
        dl->AddLine({cx-armLen,cy},{cx+armLen,cy},col,lw);
        dl->AddLine({cx,cy-armLen},{cx,cy+armLen},col,lw);
        dl->AddTriangleFilled({cx-armLen,cy},{cx-armLen+ah,cy-aw},{cx-armLen+ah,cy+aw},col);
        dl->AddTriangleFilled({cx+armLen,cy},{cx+armLen-ah,cy-aw},{cx+armLen-ah,cy+aw},col);
        dl->AddTriangleFilled({cx,cy-armLen},{cx-aw,cy-armLen+ah},{cx+aw,cy-armLen+ah},col);
        dl->AddTriangleFilled({cx,cy+armLen},{cx-aw,cy+armLen-ah},{cx+aw,cy+armLen-ah},col);
        break;}
    case EDI_Hand:{ // 平移: 4方向箭头(与Move区分: 无平行四边形, 纯十字箭头充满)
        float a=s*0.5f, lw=s*0.11f;
        float armLen=a*0.9f; // 充满整个图标
        float ah=a*0.32f;   // 箭头头部长度
        float aw=a*0.24f;   // 箭头头部半宽
        // 十字线
        dl->AddLine({cx-armLen,cy},{cx+armLen,cy},col,lw);
        dl->AddLine({cx,cy-armLen},{cx,cy+armLen},col,lw);
        // 4个箭头头 — 精确对称
        dl->AddTriangleFilled({cx-armLen,cy},{cx-armLen+ah,cy-aw},{cx-armLen+ah,cy+aw},col);
        dl->AddTriangleFilled({cx+armLen,cy},{cx+armLen-ah,cy-aw},{cx+armLen-ah,cy+aw},col);
        dl->AddTriangleFilled({cx,cy-armLen},{cx-aw,cy-armLen+ah},{cx+aw,cy-armLen+ah},col);
        dl->AddTriangleFilled({cx,cy+armLen},{cx-aw,cy+armLen-ah},{cx+aw,cy+armLen-ah},col);
        break;}
    case EDI_Zoom:{float lr=s*0.35f;ImVec2 lc={cx-s*0.12f,cy-s*0.12f};dl->AddCircle(lc,lr,col,16,s*0.1f);dl->AddLine({lc.x+lr*0.7f,lc.y+lr*0.7f},{cx+s*0.35f,cy+s*0.35f},col,s*0.13f);float ph=s*0.13f;dl->AddLine({lc.x-ph,lc.y},{lc.x+ph,lc.y},col,s*0.08f);dl->AddLine({lc.x,lc.y-ph},{lc.x,lc.y+ph},col,s*0.08f);break;}
    // 图层操作图标
    case EDI_LayerUp:{float a=s*0.45f;dl->AddLine({cx,cy-a},{cx,cy+a},col,s*0.12f);dl->AddLine({cx,cy-a},{cx-a*0.6f,cy+a*0.2f},col,s*0.12f);dl->AddLine({cx,cy-a},{cx+a*0.6f,cy+a*0.2f},col,s*0.12f);break;}
    case EDI_LayerDown:{float a=s*0.45f;dl->AddLine({cx,cy+a},{cx,cy-a},col,s*0.12f);dl->AddLine({cx,cy+a},{cx-a*0.6f,cy-a*0.2f},col,s*0.12f);dl->AddLine({cx,cy+a},{cx+a*0.6f,cy-a*0.2f},col,s*0.12f);break;}
    case EDI_MergeDown:{ // 向下合并: 上灰横线 + 中间下箭头 + 下白横线
        float a=s*0.5f;
        ImU32 grayCol=IM_COL32(100,100,110,255); // 灰色
        ImU32 whiteCol=col; // 白色(使用传入色)
        float lineLen=a*0.7f;
        float lineT=s*0.08f;
        // 上方: 灰色横线
        float topY=cy-a*0.55f;
        dl->AddLine({cx-lineLen,topY},{cx+lineLen,topY},grayCol,lineT);
        // 中间: 向下箭头
        float arrowTop=cy-a*0.25f;
        float arrowBot=cy+a*0.25f;
        float arrowHalfW=a*0.4f;
        float stemHalfW=arrowHalfW*0.25f;
        dl->AddRectFilled({cx-stemHalfW,arrowTop},{cx+stemHalfW,arrowBot-a*0.15f},whiteCol);
        dl->AddTriangleFilled(
            {cx-arrowHalfW,arrowBot-a*0.2f},
            {cx+arrowHalfW,arrowBot-a*0.2f},
            {cx,arrowBot},whiteCol);
        // 下方: 白色横线
        float botY=cy+a*0.55f;
        dl->AddLine({cx-lineLen,botY},{cx+lineLen,botY},whiteCol,lineT);
        break;}
    case EDI_Delete:{ // 去除圆圈，大叉改小20%
        float a=s*0.44f; // 原来0.55*0.8=0.44
        dl->AddLine({cx-a,cy-a},{cx+a,cy+a},col,s*0.1f);
        dl->AddLine({cx+a,cy-a},{cx-a,cy+a},col,s*0.1f);
        break;}
    case EDI_AddLayer:{ // 无边框十字，80%大小
        float a=s*0.44f; // 0.55*0.8
        dl->AddLine({cx,cy-a},{cx,cy+a},col,s*0.12f);
        dl->AddLine({cx-a,cy},{cx+a,cy},col,s*0.12f);
        break;}
    case EDI_Duplicate:{float a=s*0.5f;dl->AddRect({cx-a*0.5f,cy-a*0.8f},{cx+a,cy+a*0.8f},IM_COL32(120,120,130,200),0,0,s*0.05f);dl->AddRectFilled({cx-a,cy-a*0.4f},{cx+a*0.5f,cy+a},col);break;}
    case EDI_MergeAll:{ // 自动合并: 上半3条分离的横线(加宽2倍)代表图层 + 下半箭头(箭头下移2px, 宽度减20%)
        float a=s*0.5f;
        // 上半: 3条分离的横线 (线宽加宽2倍)
        float lineLen=a*0.7f;
        float gap=a*0.28f;
        float lineT=s*0.10f; // 原0.05f * 2 = 0.10f
        for(int i=0;i<3;i++){
            float y=cy-a*0.6f+i*gap;
            dl->AddLine({cx-lineLen,y},{cx+lineLen,y},col,lineT);
        }
        // 下半: 向下箭头 (宽度减20%: 0.66→0.528, 箭头下移2px)
        float downShift=s*0.083f; // 2px (在24px基准下)
        float arrowTop=cy+a*0.05f+downShift;
        float arrowBot=cy+a*0.85f+downShift;
        float arrowHalfW=a*0.528f; // 减20%: 0.66*0.8
        // 箭头杆 (居中, 宽度=arrowHalfW*0.38)
        float stemHalfW=arrowHalfW*0.19f;
        dl->AddRectFilled({cx-stemHalfW,arrowTop},{cx+stemHalfW,cy+a*0.3f+downShift},col);
        // 箭头头(实心三角, 居中)
        dl->AddTriangleFilled(
            {cx-arrowHalfW,cy+a*0.2f+downShift},
            {cx+arrowHalfW,cy+a*0.2f+downShift},
            {cx,arrowBot},col);
        break;}
    case EDI_Visible:{ // 眼睛: 上下弧线+瞳孔
        float ew=s*0.55f,eh=s*0.35f;
        // 上弧线 (从左到右弧形)
        dl->PathClear();
        for(int i=0;i<=12;i++){
            float t=(float)i/12,ang=t*3.14159265f;
            dl->PathLineTo({cx-ew+2*ew*t,cy-eh*sinf(ang)});
        }
        dl->PathStroke(col,0,s*0.08f);
        // 下弧线
        dl->PathClear();
        for(int i=0;i<=12;i++){
            float t=(float)i/12,ang=t*3.14159265f;
            dl->PathLineTo({cx-ew+2*ew*t,cy+eh*sinf(ang)});
        }
        dl->PathStroke(col,0,s*0.08f);
        // 瞳孔
        dl->AddCircleFilled(c,s*0.13f,col,10);
        break;}
    case EDI_Hidden:{ // 眼睛划线
        float ew=s*0.55f,eh=s*0.35f;
        ImU32 dimCol=IM_COL32(120,120,130,200);
        // 上弧线
        dl->PathClear();
        for(int i=0;i<=12;i++){float t=(float)i/12,ang=t*3.14159265f;dl->PathLineTo({cx-ew+2*ew*t,cy-eh*sinf(ang)});}
        dl->PathStroke(dimCol,0,s*0.06f);
        // 下弧线
        dl->PathClear();
        for(int i=0;i<=12;i++){float t=(float)i/12,ang=t*3.14159265f;dl->PathLineTo({cx-ew+2*ew*t,cy+eh*sinf(ang)});}
        dl->PathStroke(dimCol,0,s*0.06f);
        // 划线
        dl->AddLine({cx-ew*0.9f,cy-eh*1.1f},{cx+ew*0.9f,cy+eh*1.1f},col,s*0.09f);
        break;}
    case EDI_Edit:{float a=s*0.55f;dl->AddLine({cx-a*0.6f,cy+a*0.6f},{cx+a*0.4f,cy-a*0.4f},col,s*0.11f);dl->AddTriangleFilled({cx+a*0.4f,cy-a*0.4f},{cx+a*0.7f,cy-a*0.1f},{cx+a*0.1f,cy+a*0.7f},col);break;}
    case EDI_FgColor:case EDI_BgColor:{
        float a=s*0.42f;
        // 加亮灰色边框 (alpha=0.5 → 128)
        dl->AddRect({cx-a,cy-a},{cx+a,cy+a},IM_COL32(180,180,190,128),0,0,s*0.06f);
        break;}
    case EDI_Adjust:{ // 三条滑块线 (调光调色)
        for(int i=0;i<3;i++){
            float y=cy-s*0.4f+i*s*0.4f;
            dl->AddLine({cx-s*0.55f,y},{cx+s*0.55f,y},col,s*0.07f);
            dl->AddCircleFilled({cx-s*0.15f+i*s*0.35f,y},s*0.1f,col,8);
        } break;}
    case EDI_Filter:{ // 漏斗形状 (滤镜)
        dl->AddLine({cx-s*0.55f,cy-s*0.45f},{cx+s*0.55f,cy-s*0.45f},col,s*0.08f);
        dl->AddLine({cx-s*0.55f,cy-s*0.45f},{cx-s*0.08f,cy+s*0.12f},col,s*0.08f);
        dl->AddLine({cx+s*0.55f,cy-s*0.45f},{cx+s*0.08f,cy+s*0.12f},col,s*0.08f);
        dl->AddLine({cx-s*0.08f,cy+s*0.12f},{cx-s*0.08f,cy+s*0.45f},col,s*0.08f);
        dl->AddLine({cx+s*0.08f,cy+s*0.12f},{cx+s*0.08f,cy+s*0.45f},col,s*0.08f);
        dl->AddLine({cx-s*0.08f,cy+s*0.45f},{cx+s*0.08f,cy+s*0.45f},col,s*0.08f);
        break;}
    case EDI_Canvas:{ // 画框 + 中心十字 (画布设置)
        dl->AddRect({cx-s*0.55f,cy-s*0.45f},{cx+s*0.55f,cy+s*0.45f},col,0,0,s*0.06f);
        dl->AddLine({cx,cy-s*0.2f},{cx,cy+s*0.2f},col,s*0.06f);
        dl->AddLine({cx-s*0.2f,cy},{cx+s*0.2f,cy},col,s*0.06f);
        break;}
    case EDI_AI:{ // 星星+火花 (AI编辑)
        dl->AddLine({cx,cy-s*0.45f},{cx,cy+s*0.45f},col,s*0.08f);
        dl->AddLine({cx-s*0.45f,cy},{cx+s*0.45f,cy},col,s*0.08f);
        for(int i=0;i<4;i++){float a0=i*3.14159265f*0.5f;dl->AddLine({cx,cy},{cx+cosf(a0)*s*0.45f,cy+sinf(a0)*s*0.45f},col,s*0.06f);} 
        break;}
    case EDI_Undo:{ // 左转弧形箭头
        float r=s*0.5f;dl->PathArcTo({cx+r*0.3f,cy},r,-2.4f,-0.7f,12);dl->PathStroke(col,0,s*0.1f);
        dl->AddTriangleFilled({cx-r,cy-r*0.2f},{cx-r*1.5f,cy+r*0.6f},{cx-r*0.5f,cy+r*0.6f},col);
        break;}
    case EDI_Redo:{ // 右转弧形箭头
        float r=s*0.5f;dl->PathArcTo({cx-r*0.3f,cy},r,0.7f,2.4f,12);dl->PathStroke(col,0,s*0.1f);
        dl->AddTriangleFilled({cx+r,cy-r*0.2f},{cx+r*1.5f,cy+r*0.6f},{cx+r*0.5f,cy+r*0.6f},col);
        break;}
    case EDI_PlaceText:{ // T + 向下箭头 (放置文字)
        dl->AddLine(P(5,6),P(19,6),col,tk*1.3f);dl->AddLine(P(12,6),P(12,14),col,tk*1.3f);
        dl->AddLine(P(9,17),P(12,21),col,tk);dl->AddLine(P(12,21),P(15,17),col,tk);break;}
    case EDI_LayerScale:{ // 滚轮缩放图层: 平行四边形 + 上下箭头
        float a=s*0.5f;
        float lw=s*0.09f;
        // 平行四边形(图层)
        float pY1=cy+a*0.15f, pY2=cy+a*0.6f;
        float pHalfW=a*0.55f;
        float pSkew=a*0.1f;
        dl->AddQuadFilled(
            {cx-pHalfW+pSkew,pY1},
            {cx+pHalfW+pSkew,pY1},
            {cx+pHalfW-pSkew,pY2},
            {cx-pHalfW-pSkew,pY2},col);
        // 上方上下双向箭头
        float aY=cy-a*0.25f;
        float aHalfH=a*0.5f;
        float ah=a*0.16f; // 箭头头
        // 垂直线
        dl->AddRectFilled({cx-lw*0.5f,aY-aHalfH},{cx+lw*0.5f,aY+aHalfH},col);
        // 上箭头头
        dl->AddTriangleFilled(
            {cx,aY-aHalfH},
            {cx-ah*0.7f,aY-aHalfH+ah},
            {cx+ah*0.7f,aY-aHalfH+ah},col);
        // 下箭头头
        dl->AddTriangleFilled(
            {cx,aY+aHalfH},
            {cx-ah*0.7f,aY+aHalfH-ah},
            {cx+ah*0.7f,aY+aHalfH-ah},col);
        break;}
    case EDI_SaveAs:{ // 另存为: 经典软盘图标
        float a=s*0.5f;
        // 主体: 外框
        dl->AddRect({cx-a,cy-a},{cx+a,cy+a},col,0,0,s*0.07f);
        // 上部金属滑片(矩形)
        float slY1=cy-a*0.15f, slY2=cy-a*0.7f;
        dl->AddRectFilled({cx-a*0.65f,slY2},{cx+a*0.65f,slY1},col);
        // 标签区(下部内框)
        float lbY1=cy+a*0.15f, lbY2=cy+a*0.8f;
        dl->AddRect({cx-a*0.6f,lbY1},{cx+a*0.6f,lbY2},col,0,0,s*0.05f);
        // 标签上的横线(文字模拟)
        dl->AddLine({cx-a*0.35f,cy+a*0.4f},{cx+a*0.35f,cy+a*0.4f},col,s*0.05f);
        dl->AddLine({cx-a*0.35f,cy+a*0.6f},{cx+a*0.35f,cy+a*0.6f},col,s*0.05f);
        break;}
    case EDI_Curve:{ // 线框工具: 曲线框 — 4条明显弯曲的边形成闭合区域
        float a=s*0.5f, tk2=s*0.08f;
        dl->PathClear();
        // 4条S形曲线边, 弯曲控制点偏离很大, 形成明显的曲线框(不是四边形)
        float x0=cx-a*0.65f, y0=cy-a*0.45f;
        float x1=cx+a*0.65f, y1=cy+a*0.45f;
        // 上边: 左上→右上, 中间明显向上弯(控制点偏移a*0.5)
        for(int i=0;i<=24;i++){
            float t=(float)i/24,u=1-t;
            float bx=u*u*u*x0 + 3*t*u*u*(cx-a*0.15f) + 3*t*t*u*(cx+a*0.15f) + t*t*t*x1;
            float by=u*u*u*y0 + 3*t*u*u*(cy-a*0.5f) + 3*t*t*u*(cy-a*0.5f) + t*t*t*y0;
            dl->PathLineTo({bx,by});
        }
        // 右边: 右上→右下, 中间明显向右弯
        for(int i=1;i<=24;i++){
            float t=(float)i/24,u=1-t;
            float bx=u*u*u*x1 + 3*t*u*u*(cx+a*0.5f) + 3*t*t*u*(cx+a*0.5f) + t*t*t*x1;
            float by=u*u*u*y0 + 3*t*u*u*(cy-a*0.15f) + 3*t*t*u*(cy+a*0.15f) + t*t*t*y1;
            dl->PathLineTo({bx,by});
        }
        // 下边: 右下→左下, 中间明显向下弯
        for(int i=1;i<=24;i++){
            float t=(float)i/24,u=1-t;
            float bx=u*u*u*x1 + 3*t*u*u*(cx+a*0.15f) + 3*t*t*u*(cx-a*0.15f) + t*t*t*x0;
            float by=u*u*u*y1 + 3*t*u*u*(cy+a*0.5f) + 3*t*t*u*(cy+a*0.5f) + t*t*t*y1;
            dl->PathLineTo({bx,by});
        }
        // 左边: 左下→左上, 中间明显向左弯
        for(int i=1;i<=24;i++){
            float t=(float)i/24,u=1-t;
            float bx=u*u*u*x0 + 3*t*u*u*(cx-a*0.5f) + 3*t*t*u*(cx-a*0.5f) + t*t*t*x0;
            float by=u*u*u*y1 + 3*t*u*u*(cy+a*0.15f) + 3*t*t*u*(cy-a*0.15f) + t*t*t*y0;
            dl->PathLineTo({bx,by});
        }
        dl->PathStroke(col,ImDrawFlags_Closed,tk2);
        break;}
    }
}
// 右键功能分配: 默认线框(Curve), 可通过右键点击工具按钮切换
static Tool s_rightClickTool = Tool::Curve;
static const char* getToolName(Tool t){
    switch(t){
    case Tool::Brush:return "画笔";case Tool::Eraser:return "橡皮擦";
    case Tool::Fill:return "填充";case Tool::Gradient:return "渐变";
    case Tool::Text:return "文字";case Tool::Eyedropper:return "取色器";
    case Tool::SelectMagic:return "魔术棒";case Tool::Move:return "左键移动/滚轮缩放图层";
    case Tool::Hand:return "平移";case Tool::Curve:return "线框";
    default:return "无";
    }
}

// ── 带步进箭头的滑动条 ──
// 左右各加一个小箭头按钮, 步进 = (max-min)/1000
// 文件级函数: 标签在滑动条后面(同行), 供renderLeftPanel和renderInlinePanels共用
static bool sliderRow(const char*id,float*v,float mn,float mx,const char* label){
    float lblW=ImGui::CalcTextSize(label).x+ImGui::GetStyle().ItemSpacing.x+8.f;
    ImGui::PushID(id);
    float btnW=ImGui::GetFrameHeight()*0.7f;
    float step=(mx-mn)*0.001f;
    if(ImGui::Button("<",{btnW,0})){*v=std::clamp(*v-step,mn,mx);}
    ImGui::SameLine(0,2);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-lblW-btnW-2);
    ImGui::SliderFloat(id,v,mn,mx);
    ImGui::SameLine(0,2);
    if(ImGui::Button(">",{btnW,0})){*v=std::clamp(*v+step,mn,mx);}
    ImGui::SameLine();
    ImGui::Text("%s",label);
    ImGui::PopID();
    return true;
}
static bool sliderIntRow(const char*id,int*v,int mn,int mx,const char* label){
    float lblW=ImGui::CalcTextSize(label).x+ImGui::GetStyle().ItemSpacing.x+8.f;
    ImGui::PushID(id);
    float btnW=ImGui::GetFrameHeight()*0.7f;
    int step=std::max(1,(int)((mx-mn)*0.001f+0.5f));
    if(ImGui::Button("<",{btnW,0})){*v=std::clamp(*v-step,mn,mx);}
    ImGui::SameLine(0,2);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-lblW-btnW-2);
    ImGui::SliderInt(id,v,mn,mx);
    ImGui::SameLine(0,2);
    if(ImGui::Button(">",{btnW,0})){*v=std::clamp(*v+step,mn,mx);}
    ImGui::SameLine();
    ImGui::Text("%s",label);
    ImGui::PopID();
    return true;
}
// 返回true表示值被改变
static bool sliderFloatStepped(const char* id,float*v,float mn,float mx,const char* fmt=nullptr){
    bool changed=false;
    float step=(mx-mn)*0.001f;
    float btnW=ImGui::GetFrameHeight()*0.7f;
    ImGui::PushID((ImGuiID)(intptr_t)(id+1));
    if(ImGui::Button("<",{btnW,0})){
        *v=std::clamp(*v-step,mn,mx);changed=true;
    }
    ImGui::PopID();
    ImGui::SameLine(0,2);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-btnW-2);
    changed=ImGui::SliderFloat(id,v,mn,mx,fmt?fmt:"%.3f")||changed;
    ImGui::SameLine(0,2);
    ImGui::PushID((ImGuiID)(intptr_t)(id+2));
    if(ImGui::Button(">",{btnW,0})){
        *v=std::clamp(*v+step,mn,mx);changed=true;
    }
    ImGui::PopID();
    return changed;
}

static bool sliderIntStepped(const char* id,int*v,int mn,int mx){
    bool changed=false;
    int step=std::max(1,(int)((mx-mn)*0.001f+0.5f));
    float btnW=ImGui::GetFrameHeight()*0.7f;
    ImGui::PushID((ImGuiID)(intptr_t)(id+1));
    if(ImGui::Button("<",{btnW,0})){
        *v=std::clamp(*v-step,mn,mx);changed=true;
    }
    ImGui::PopID();
    ImGui::SameLine(0,2);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-btnW-2);
    changed=ImGui::SliderInt(id,v,mn,mx)||changed;
    ImGui::SameLine(0,2);
    ImGui::PushID((ImGuiID)(intptr_t)(id+2));
    if(ImGui::Button(">",{btnW,0})){
        *v=std::clamp(*v+step,mn,mx);changed=true;
    }
    ImGui::PopID();
    return changed;
}
static bool toolBtn(Tool tool,EdIcon icon,const char* tip){
    auto&ctx=editorCtx();bool sel=ctx.currentTool==tool;
    ImGuiWindow*w=ImGui::GetCurrentWindow();if(w->SkipItems)return false;
    ImGui::PushID((int)tool);ImGuiID gid=w->GetID("#tb");
    float btnSz=30.f;
    ImRect bb(w->DC.CursorPos,{w->DC.CursorPos.x+btnSz,w->DC.CursorPos.y+btnSz});
    ImGui::ItemSize(ImVec2(btnSz,btnSz),0);if(!ImGui::ItemAdd(bb,gid)){ImGui::PopID();return false;}
    bool hov,held;bool click=ImGui::ButtonBehavior(bb,gid,&hov,&held);
    ImDrawList*dl=w->DrawList;
    if(sel)dl->AddRectFilled(bb.Min,bb.Max,IM_COL32(80,140,220,220),4.f);
    else if(hov)dl->AddRectFilled(bb.Min,bb.Max,IM_COL32(60,60,70,200),4.f);
    drawIcon(dl,icon,bb.GetCenter(),btnSz*0.5f,sel?IM_COL32(255,255,255,255):IM_COL32(200,200,210,255));
    // 右键点击工具按钮: 分配为右键功能
    bool rclk=ImGui::IsItemClicked(ImGuiMouseButton_Right);
    if(hov)ImGui::SetTooltip("%s",tip);
    if(click){if(ctx.currentTool!=tool){ctx.currentTool=tool;editorResetInteractionState();}}
    if(rclk){s_rightClickTool=tool;}
    ImGui::PopID();return click;
}

// 通用图标按钮 (用于图层面板等) — 返回true=点击
static bool iconBtn(EdIcon icon,const char* tip,float size=24.f,bool active=false,ImU32 customCol=0){
    ImGuiWindow*w=ImGui::GetCurrentWindow();if(w->SkipItems)return false;
    ImGuiID gid=w->GetID(tip);
    ImRect bb(w->DC.CursorPos,{w->DC.CursorPos.x+size,w->DC.CursorPos.y+size});
    ImGui::ItemSize(ImVec2(size,size),0);if(!ImGui::ItemAdd(bb,gid))return false;
    bool hov,held;bool click=ImGui::ButtonBehavior(bb,gid,&hov,&held);
    ImDrawList*dl=w->DrawList;
    if(active)dl->AddRectFilled(bb.Min,bb.Max,IM_COL32(80,140,220,200),3.f);
    else if(hov)dl->AddRectFilled(bb.Min,bb.Max,IM_COL32(60,60,70,180),3.f);
    ImU32 col=customCol?customCol:(active?IM_COL32(255,255,255,255):IM_COL32(200,200,210,255));
    drawIcon(dl,icon,bb.GetCenter(),size*0.72f,col);
    if(hov)ImGui::SetTooltip("%s",tip);
    return click;
}

// 前向声明
static std::string getToolLayerName();

// ============================================================================
// 内联面板: 调光调色/滤镜/画布/AI (嵌入工具面板，非独立窗口)
// ============================================================================

// GPU调光调色 static变量 (文件级, 供cleanupEditorUIResources清理)
static std::vector<uint8_t> s_adjBaseSnapshot;
static std::string s_adjBaseSnapshotPath;
static EditorAdjustData s_adjPrevAdjust;
static bool s_adjPrevInit = false;
static render::TexHandle s_adjBaseGpuTex = render::INVALID_TEX;
static render::TexHandle s_adjTempTexA = render::INVALID_TEX;
static render::TexHandle s_adjTempTexB = render::INVALID_TEX;

static void renderInlinePanels(){
    auto&ctx=editorCtx();

    Layer*bg=ctx.layers.empty()?nullptr:ctx.layers[0].get();

    // sliderRow/sliderIntRow 已提升为文件级函数

    // ===== GPU调光调色/滤镜 Pipeline =====
    // 使用文件级static变量 (s_adjBaseGpuTex等), 供cleanupEditorUIResources清理
    // Pipeline: s_adjBaseGpuTex → [blur H→V] → pointAdjust → bg->texHandle
    auto& s_baseSnapshot = s_adjBaseSnapshot;
    auto& s_baseSnapshotPath = s_adjBaseSnapshotPath;
    auto& s_prevAdjust = s_adjPrevAdjust;
    auto& s_prevInit = s_adjPrevInit;
    auto& s_baseGpuTex = s_adjBaseGpuTex;
    auto& s_tempTexA = s_adjTempTexA;
    auto& s_tempTexB = s_adjTempTexB;

    auto ensureGpuTex=[&](render::TexHandle& h, int w, int hgt)->render::TexHandle{
        if(h==render::INVALID_TEX) h=render::g_backend->createStagingTexture(w,hgt);
        return h;
    };

    // 基线快照: 首次或图片切换时初始化
    if(bg && (s_baseSnapshotPath != ctx.sourceImagePath || s_baseSnapshot.size() != bg->pixels.size())) {
        s_baseSnapshot = bg->pixels;
        s_baseSnapshotPath = ctx.sourceImagePath;
        s_prevInit = false;
        // 创建/重建GPU基线纹理
        if(s_baseGpuTex != render::INVALID_TEX) { render::g_backend->destroyTexture(s_baseGpuTex); s_baseGpuTex=render::INVALID_TEX; }
        if(s_tempTexA != render::INVALID_TEX) { render::g_backend->destroyTexture(s_tempTexA); s_tempTexA=render::INVALID_TEX; }
        if(s_tempTexB != render::INVALID_TEX) { render::g_backend->destroyTexture(s_tempTexB); s_tempTexB=render::INVALID_TEX; }
        s_baseGpuTex = render::g_backend->createStagingTexture(bg->w, bg->h);
        render::g_backend->updateTextureData(s_baseGpuTex, s_baseSnapshot.data(), bg->w, bg->h);
        // 确保bg有GPU纹理
        if(!bg->texHandle) bg->uploadTexture();
    }

    auto resetBtnAdj=[&](const char* label, std::function<void()> resetVals){
        ImGui::SameLine(ImGui::GetContentRegionAvail().x+ImGui::GetCursorPosX()-40);
        ImGui::PushID(label);
        if(ImGui::SmallButton(_("恢复"))){
            resetVals();
            s_prevInit = false;
        }
        ImGui::PopID();
    };

    auto applyAllIfNeeded=[&](){
        if(!bg || s_baseSnapshot.empty() || s_baseGpuTex==render::INVALID_TEX) return;
        if(!render::g_backend) return;
        bool changed = !s_prevInit;
        if(!changed) {
            auto& a = ctx.adjustData;
            auto& p = s_prevAdjust;
            changed = a.hdr_exposure!=p.hdr_exposure || a.hdr_highlight!=p.hdr_highlight || a.hdr_shadow!=p.hdr_shadow ||
                a.bc_brightness!=p.bc_brightness || a.bc_contrast!=p.bc_contrast ||
                a.hsl_hue!=p.hsl_hue || a.hsl_saturation!=p.hsl_saturation || a.hsl_lightness!=p.hsl_lightness ||
                a.levels_black!=p.levels_black || a.levels_white!=p.levels_white || a.levels_gamma!=p.levels_gamma ||
                a.cb_temp!=p.cb_temp || a.cb_tint!=p.cb_tint ||
                a.blur_radius!=p.blur_radius || a.sharpen_amount!=p.sharpen_amount ||
                a.noise_amount!=p.noise_amount || a.vignette_amount!=p.vignette_amount || a.vignette_size!=p.vignette_size;
        }
        if(!changed) return;

        auto& a = ctx.adjustData;
        int w=bg->w, h=bg->h;
        render::TexHandle bgTex = bg->texHandle;
        if(!bgTex) { bg->uploadTexture(); bgTex=bg->texHandle; }
        if(!bgTex) return;

        // 填充AdjustParams
        render::Backend::AdjustParams ap = {};
        ap.hdrExposure = a.hdr_exposure;
        ap.hdrHighlight = a.hdr_highlight;
        ap.hdrShadow = a.hdr_shadow;
        ap.bcBrightness = a.bc_brightness;
        ap.bcContrast = a.bc_contrast;
        ap.hslHue = a.hsl_hue;
        ap.hslSaturation = a.hsl_saturation;
        ap.hslLightness = a.hsl_lightness;
        ap.levelsBlack = (float)a.levels_black;
        ap.levelsWhite = (float)a.levels_white;
        ap.levelsGamma = a.levels_gamma;
        ap.cbTemp = a.cb_temp;
        ap.cbTint = a.cb_tint;
        ap.sharpenAmount = a.sharpen_amount;
        ap.noiseAmount = a.noise_amount;
        ap.vignetteAmount = a.vignette_amount;
        ap.vignetteSize = a.vignette_size;
        ap.imgW = (float)w;
        ap.imgH = (float)h;

        if(a.blur_radius > 0.5f) {
            // 有模糊: base → blurH → tempA → blurV → tempB → pointAdjust → bgTex
            ensureGpuTex(s_tempTexA, w, h);
            ensureGpuTex(s_tempTexB, w, h);
            render::g_backend->applyBlurPass(s_baseGpuTex, s_tempTexA, w, h, a.blur_radius, 0); // 水平
            render::g_backend->applyBlurPass(s_tempTexA, s_tempTexB, w, h, a.blur_radius, 1);   // 垂直
            render::g_backend->applyAdjustments(s_tempTexB, bgTex, w, h, ap);
        } else if(a.isDefault()) {
            // 无任何调整: 直接拷贝基线
            render::g_backend->copyTexture(bgTex, s_baseGpuTex);
        } else {
            // 有点调整无模糊: base → pointAdjust → bgTex
            render::g_backend->applyAdjustments(s_baseGpuTex, bgTex, w, h, ap);
        }

        // readback到CPU pixels (供保存使用), 不设texDirty (GPU纹理已是最新)
        render::g_backend->readbackTexture(bgTex, bg->pixels.data(), 0, 0, w, h);
        bg->texDirty = false; // GPU纹理已更新, 不需要再upload

        ctx.markDirty();
        ctx.adjustData.hasData = !ctx.adjustData.isDefault();
        s_prevAdjust = ctx.adjustData;
        s_prevInit = true;
    };

    if(ImGui::CollapsingHeader(_("调光调色"))){
        ImGui::Separator();ImGui::Text("%s",_("HDR"));
        resetBtnAdj("reset_hdr",[&](){ctx.adjustData.hdr_exposure=0;ctx.adjustData.hdr_highlight=0;ctx.adjustData.hdr_shadow=0;});
        sliderRow("##hexp",&ctx.adjustData.hdr_exposure,-2,2,_("曝光"));
        sliderRow("##hhl",&ctx.adjustData.hdr_highlight,0,100,_("高光"));
        sliderRow("##hsh",&ctx.adjustData.hdr_shadow,0,100,_("阴影"));
        ImGui::Separator();ImGui::Text("%s",_("亮度/对比度"));
        resetBtnAdj("reset_bc",[&](){ctx.adjustData.bc_brightness=0;ctx.adjustData.bc_contrast=0;});
        sliderRow("##sb",&ctx.adjustData.bc_brightness,-100,100,_("亮度"));
        sliderRow("##sc",&ctx.adjustData.bc_contrast,-100,100,_("对比度"));
        ImGui::Separator();ImGui::Text("%s",_("色相/饱和度"));
        resetBtnAdj("reset_hsl",[&](){ctx.adjustData.hsl_hue=0;ctx.adjustData.hsl_saturation=0;ctx.adjustData.hsl_lightness=0;});
        sliderRow("##sh",&ctx.adjustData.hsl_hue,-180,180,_("色相"));
        sliderRow("##ss",&ctx.adjustData.hsl_saturation,-100,100,_("饱和度"));
        sliderRow("##sl",&ctx.adjustData.hsl_lightness,-100,100,_("明度"));
        ImGui::Separator();ImGui::Text("%s",_("色阶"));
        resetBtnAdj("reset_lv",[&](){ctx.adjustData.levels_black=0;ctx.adjustData.levels_white=255;ctx.adjustData.levels_gamma=1.0f;});
        sliderRow("##sbp",&ctx.adjustData.levels_black,0,254,_("黑场"));
        sliderRow("##swp",&ctx.adjustData.levels_white,ctx.adjustData.levels_black+1,255,_("白场"));
        sliderRow("##sgamma",&ctx.adjustData.levels_gamma,0.1f,9.99f,_("Gamma"));
        ImGui::Separator();ImGui::Text("%s",_("色彩平衡"));
        resetBtnAdj("reset_cb",[&](){ctx.adjustData.cb_temp=0;ctx.adjustData.cb_tint=0;});
        sliderRow("##stemp",&ctx.adjustData.cb_temp,-100,100,_("色温"));
        sliderRow("##stint",&ctx.adjustData.cb_tint,-100,100,_("色调"));
    }
    if(ImGui::CollapsingHeader(_("滤镜"))){
        ImGui::Separator();ImGui::Text("%s",_("高斯模糊"));
        resetBtnAdj("reset_blur",[&](){ctx.adjustData.blur_radius=0;});
        sliderRow("##blurR",&ctx.adjustData.blur_radius,0.1f,50,_("半径"));
        ImGui::Separator();ImGui::Text("%s",_("锐化"));
        resetBtnAdj("reset_sharp",[&](){ctx.adjustData.sharpen_amount=0;});
        sliderRow("##sharpA",&ctx.adjustData.sharpen_amount,0,5,_("锐化量"));
        ImGui::Separator();ImGui::Text("%s",_("噪点"));
        resetBtnAdj("reset_noise",[&](){ctx.adjustData.noise_amount=0;});
        sliderRow("##noiseA",&ctx.adjustData.noise_amount,0,1,_("噪点量"));
        ImGui::Separator();ImGui::Text("%s",_("暗角"));
        resetBtnAdj("reset_vig",[&](){ctx.adjustData.vignette_amount=0;ctx.adjustData.vignette_size=1;});
        sliderRow("##vigA",&ctx.adjustData.vignette_amount,0,2,_("强度"));
        sliderRow("##vigS",&ctx.adjustData.vignette_size,0.1f,5,_("大小"));
    }
    applyAllIfNeeded();
    // ── 画布设置 ──
    if(ImGui::CollapsingHeader(_("画布设置"))){
        auto&ctx2=editorCtx();
        static int sw=0,sh=0;
        if(sw==0){sw=ctx2.canvasW;sh=ctx2.canvasH;}
        static bool keepAspect=false;
        static bool scaleOriginal=false;
        static int anchorCol=1, anchorRow=1;

        ImGui::Text("%s",_("宽度"));ImGui::SetNextItemWidth(-1);ImGui::InputInt("##cw",&sw);
        ImGui::Text("%s",_("高度"));ImGui::SetNextItemWidth(-1);ImGui::InputInt("##ch",&sh);
        ImGui::Checkbox(_("保持宽高比"),&keepAspect);
        ImGui::Checkbox(_("缩放原图"),&scaleOriginal);

        ImGui::Separator();
        ImGui::Text("%s",_("扩展方向"));
        // 九宫格: 锚点格高亮(蓝色), 非锚点格画粗大箭头指向锚点(表示扩展方向)
        // 参考Krita: 从锚点向各方向扩展
        {
            float cellSize=24.f;
            ImVec2 gridStart=ImGui::GetCursorScreenPos();
            ImDrawList*dl=ImGui::GetWindowDrawList();
            for(int r=0;r<3;r++){
                for(int c=0;c<3;c++){
                    if(c>0)ImGui::SameLine(0,3);
                    float x=gridStart.x+c*(cellSize+3), y=gridStart.y+r*(cellSize+3);
                    ImGui::SetCursorScreenPos({x,y});
                    int cellId=r*3+c+1;
                    ImGui::PushID(cellId);
                    bool isAnchor=(anchorCol==c&&anchorRow==r);
                    if(isAnchor)ImGui::PushStyleColor(ImGuiCol_Button,ImVec4(0.3f,0.55f,0.86f,0.9f));
                    if(ImGui::Button("##anc",ImVec2(cellSize,cellSize))){anchorCol=c;anchorRow=r;}
                    if(isAnchor)ImGui::PopStyleColor();
                    if(!isAnchor){
                        // 非锚点格: 画从中心指向锚点的粗大箭头
                        float ccx=x+cellSize*0.5f, ccy=y+cellSize*0.5f;
                        int dirX=anchorCol-c, dirY=anchorRow-r;
                        float arrowLen=cellSize*0.55f;
                        float dx=(float)dirX, dy=(float)dirY;
                        if(dx!=0||dy!=0){
                            float len=std::sqrt(dx*dx+dy*dy);
                            dx/=len; dy/=len;
                            ImVec2 aStart={ccx-dx*arrowLen*0.5f, ccy-dy*arrowLen*0.5f};
                            ImVec2 aEnd={ccx+dx*arrowLen*0.5f, ccy+dy*arrowLen*0.5f};
                            dl->AddLine(aStart, aEnd, IM_COL32(100,180,255,220), 2.5f);
                            float ah=cellSize*0.18f;
                            dl->AddTriangleFilled(
                                {aEnd.x, aEnd.y},
                                {aEnd.x-dx*ah-dy*ah*0.7f, aEnd.y-dy*ah+dx*ah*0.7f},
                                {aEnd.x-dx*ah+dy*ah*0.7f, aEnd.y-dy*ah-dx*ah*0.7f},
                                IM_COL32(100,180,255,220));
                        }
                    } else {
                        float ccx=x+cellSize*0.5f, ccy=y+cellSize*0.5f;
                        dl->AddRectFilled({ccx-4,ccy-4},{ccx+4,ccy+4},IM_COL32(255,255,255,220));
                    }
                    ImGui::PopID();
                }
            }
            ImGui::SetCursorScreenPos({gridStart.x,gridStart.y+3*(cellSize+3)+4});
        }

        ImGui::Separator();
        if(ImGui::Button(_("应用"),ImVec2(-1,0))){
            int nw=std::max(1,sw),nh=std::max(1,sh);
            for(auto&l:ctx2.layers){
                std::vector<uint8_t>np((size_t)nw*nh*4,0);
                if(scaleOriginal){
                    for(int y=0;y<nh;y++)for(int x=0;x<nw;x++){
                        int sx2=x*l->w/nw,sy2=y*l->h/nh;
                        memcpy(np.data()+((size_t)y*nw+x)*4,l->rowPtr(sy2)+sx2*4,4);
                    }
                } else {
                    int dstX=0,dstY=0;
                    if(anchorCol==0)dstX=0; else if(anchorCol==1)dstX=(nw-l->w)/2; else dstX=nw-l->w;
                    if(anchorRow==0)dstY=0; else if(anchorRow==1)dstY=(nh-l->h)/2; else dstY=nh-l->h;
                    int cw2=std::min(l->w,nw),ch2=std::min(l->h,nh);
                    int srcX=std::max(0,-dstX),srcY=std::max(0,-dstY);
                    dstX=std::max(0,dstX);dstY=std::max(0,dstY);
                    for(int y=0;y<ch2;y++){
                        if(y+dstY>=nh)break;
                        int copyW=std::min(cw2-srcX,nw-dstX);
                        if(copyW>0)memcpy(np.data()+((size_t)(y+dstY)*nw+dstX)*4,l->rowPtr(y+srcY)+srcX*4,copyW*4);
                    }
                }
                l->pixels=std::move(np);l->w=nw;l->h=nh;l->texDirty=true;l->releaseTexture();
            }
            ctx2.canvasW=nw;ctx2.canvasH=nh;ctx2.selection.reset(nw,nh);
            g_viewer.baseW=nw;g_viewer.baseH=nh;
            g_viewer.currentNaturalW=nw;g_viewer.currentNaturalH=nh;
            g_viewer.needsUpdate=true;
            pushHistorySnapshot();
        }
        float flipW=(ImGui::GetContentRegionAvail().x-4)*0.5f;
        if(ImGui::Button(_("水平翻转"),ImVec2(flipW,0))){
            for(auto&l:ctx2.layers){for(int y=0;y<l->h;y++){uint8_t*r=l->rowPtr(y);for(int x=0;x<l->w/2;x++){for(int c2=0;c2<4;c2++)std::swap(r[x*4+c2],r[(l->w-1-x)*4+c2]);}}l->texDirty=true;}
            pushHistorySnapshot();
        }
        ImGui::SameLine();
        if(ImGui::Button(_("垂直翻转"),ImVec2(flipW,0))){
            for(auto&l:ctx2.layers){for(int y=0;y<l->h/2;y++){uint8_t*r1=l->rowPtr(y),*r2=l->rowPtr(l->h-1-y);std::swap_ranges(r1,r1+l->w*4,r2);}l->texDirty=true;}
            pushHistorySnapshot();
        }
        if(ImGui::Button(_("旋转90°"),ImVec2(-1,0))){
            int nw=ctx2.canvasH,nh=ctx2.canvasW;
            for(auto&l:ctx2.layers){std::vector<uint8_t>np((size_t)nw*nh*4,0);for(int y=0;y<l->h;y++)for(int x=0;x<l->w;x++){int nx=l->h-1-y,ny=x;memcpy(np.data()+((size_t)ny*nw+nx)*4,l->rowPtr(y)+x*4,4);}l->pixels=std::move(np);l->w=nw;l->h=nh;l->texDirty=true;l->releaseTexture();}
            ctx2.canvasW=nw;ctx2.canvasH=nh;ctx2.selection.reset(nw,nh);
            g_viewer.baseW=nw;g_viewer.baseH=nh;
            g_viewer.currentNaturalW=nw;g_viewer.currentNaturalH=nh;
            g_viewer.needsUpdate=true;
            pushHistorySnapshot();
        }
    }
    // AI编辑功能未实现, 不显示
}

// ============================================================================
// 坐标转换: 屏幕→画布 (基于g_viewer图片变换)
// ============================================================================
static void screenToCanvas(float sx,float sy,float&cx,float&cy){
    auto&ctx=editorCtx();auto&v=g_viewer;
    if(!v.dimsLoaded||ctx.canvasW<=0){cx=sx;cy=sy;return;}
    float imgCx=v.screenW*0.5f+v.offsetX, imgCy=v.screenH*0.5f+v.offsetY;
    float hw=v.baseW*v.scale*0.5f, hh=v.baseH*v.scale*0.5f;
    float lx=sx-(imgCx-hw), ly=sy-(imgCy-hh);
    float scaleX=ctx.canvasW/(v.baseW*v.scale);
    float scaleY=ctx.canvasH/(v.baseH*v.scale);
    cx=lx*scaleX; cy=ly*scaleY;
}

static bool isMouseOnImage(float sx,float sy){
    auto&v=g_viewer;
    if(!v.dimsLoaded)return false;
    float imgL,imgT,imgR,imgB;getImageRect(imgL,imgT,imgR,imgB);
    return sx>=imgL&&sx<=imgR&&sy>=imgT&&sy<=imgB;
}

// 面板宽度锁定回调数据
struct PanelLockW{float pw;float sh;};
static void panelLockWidthCb(ImGuiSizeCallbackData*data){
    auto*d=(PanelLockW*)data->UserData;
    data->DesiredSize.x=d->pw;
    if(data->DesiredSize.y<50)data->DesiredSize.y=50;
    if(data->DesiredSize.y>d->sh)data->DesiredSize.y=d->sh;
}

// 另存为逻辑: 有路径直接保存, 无路径先浏览
#ifdef _WIN32
static void handleSaveAs(){
    if(!s_saveAsPath.empty()){
        // 有路径: 异步保存
        editorSaveToPathAsync(s_saveAsPath);
    } else {
        // 无路径: 先浏览
        std::string baseName;
        auto& ctx = editorCtx();
        if(!ctx.sourceImagePath.empty()){
            auto slashPos = ctx.sourceImagePath.find_last_of("/\\");
            baseName = (slashPos!=std::string::npos)?ctx.sourceImagePath.substr(slashPos+1):ctx.sourceImagePath;
            auto dotPos = baseName.find_last_of('.');
            if(dotPos!=std::string::npos) baseName = baseName.substr(0,dotPos);
        }
        if(baseName.empty()) baseName = "image";
        std::string defName = baseName + ".ora";
        wchar_t szFile[MAX_PATH] = {};
        MultiByteToWideChar(CP_UTF8, 0, defName.c_str(), -1, szFile, MAX_PATH);
        OPENFILENAMEW ofn = {}; ofn.lStructSize = sizeof(ofn);
        ofn.lpstrFilter = L"OpenRaster(多层)\0*.ora\0PNG\0*.png\0JPEG\0*.jpg\0BMP\0*.bmp\0All\0*.*\0";
        ofn.lpstrFile = szFile; ofn.nMaxFile = MAX_PATH;
        ofn.lpstrDefExt = L"ora"; ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
        if(!GetSaveFileNameW(&ofn)) return;
        std::wstring ws(szFile);
        s_saveAsPath.resize(WideCharToMultiByte(CP_UTF8,0,ws.c_str(),-1,nullptr,0,nullptr,nullptr)-1);
        WideCharToMultiByte(CP_UTF8,0,ws.c_str(),-1,s_saveAsPath.data(),(int)s_saveAsPath.size()+1,nullptr,nullptr);
        editorSaveToPathAsync(s_saveAsPath);
    }
}

// 浏览另存为路径
static void browseSaveAsPath(){
    auto& ctx = editorCtx();
    std::string baseName;
    if(!ctx.sourceImagePath.empty()){
        auto slashPos = ctx.sourceImagePath.find_last_of("/\\");
        baseName = (slashPos!=std::string::npos)?ctx.sourceImagePath.substr(slashPos+1):ctx.sourceImagePath;
        auto dotPos = baseName.find_last_of('.');
        if(dotPos!=std::string::npos) baseName = baseName.substr(0,dotPos);
    }
    if(baseName.empty()) baseName = "image";
    std::string defName = baseName + ".ora";
    wchar_t szFile[MAX_PATH] = {};
    MultiByteToWideChar(CP_UTF8,0,defName.c_str(),-1,szFile,MAX_PATH);
    OPENFILENAMEW ofn = {}; ofn.lStructSize = sizeof(ofn);
    ofn.lpstrFilter = L"OpenRaster(多层)\0*.ora\0PNG\0*.png\0JPEG\0*.jpg\0BMP\0*.bmp\0All\0*.*\0";
    ofn.lpstrFile = szFile; ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"ora"; ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if(GetSaveFileNameW(&ofn)){
        std::wstring ws(szFile);
        s_saveAsPath.resize(WideCharToMultiByte(CP_UTF8,0,ws.c_str(),-1,nullptr,0,nullptr,nullptr)-1);
        WideCharToMultiByte(CP_UTF8,0,ws.c_str(),-1,s_saveAsPath.data(),(int)s_saveAsPath.size()+1,nullptr,nullptr);
    }
}
#else
static void handleSaveAs(){ editorSave(true); }
static void browseSaveAsPath(){}
#endif

// ============================================================================
// 左面板: 编辑工具+属性 (吸附图片左边缘)
// ============================================================================
static void renderLeftPanel(){
    auto&ctx=editorCtx();auto&v=g_viewer;
    float imgL,imgT,imgR,imgB;getImageRect(imgL,imgT,imgR,imgB);
    float pw=200; // 固定宽度200像素
    // 根据isLeftSide决定吸附侧
    float defX;
    if(s_leftPanel.isLeftSide){
        defX=imgL-pw-4; if(defX<8)defX=8;
    } else {
        defX=imgR+4; if(defX+pw>v.screenW-8)defX=v.screenW-pw-8;
    }
    float defY=imgT;

    // 工具面板: 固定宽度200px, 高度自适应内容, 有标题栏可拖动
    // 照搬粒子面板: SizeConstraints限制宽度范围, 不用锁定回调
    if(!s_leftPanel.valid){
        ImGui::SetNextWindowPos(ImVec2(defX,defY),ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(pw,400),ImGuiCond_FirstUseEver);
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(pw,80),ImVec2(pw,g_viewer.screenH));
    ImGuiWindowFlags wf=ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_AlwaysAutoResize;
    char title[32];snprintf(title,sizeof(title),"%s##EdLeft",_("工具"));
    if(!ImGui::Begin(title,nullptr,wf)){s_leftPanel.valid=false;ImGui::End();return;}
    updatePanelSnap(title,s_leftPanel,defX,defY);

    // 工具栏: 固定2行, 上6个下3个, 不自动换行
    ImGui::Separator();
    {
        struct ToolBtn{Tool t;EdIcon ic;const char* tip;};
        const ToolBtn row1[]={
            {Tool::Brush,EDI_Brush,_("画笔(B)")},
            {Tool::Eraser,EDI_Eraser,_("橡皮擦(E)")},
            {Tool::Fill,EDI_Fill,_("填充(F)")},
            {Tool::Gradient,EDI_Gradient,_("渐变(G)")},
            {Tool::Text,EDI_Text,_("文字(T)")},
            {Tool::Eyedropper,EDI_Picker,_("取色器(I)")},
        };
        const ToolBtn row2[]={
            {Tool::SelectMagic,EDI_SelMagic,_("魔术棒(W)")},
            {Tool::Move,EDI_Move,_("移动/缩放图层(M)")},
            {Tool::Hand,EDI_Hand,_("平移(H)")},
            {Tool::Curve,EDI_Curve,_("线框(Q)")},
        };
        float spacing=1.f;
        for(int i=0;i<6;i++){
            if(i>0)ImGui::SameLine(0,spacing);
            toolBtn(row1[i].t,row1[i].ic,row1[i].tip);
        }
        for(int i=0;i<4;i++){
            if(i>0)ImGui::SameLine(0,spacing);
            toolBtn(row2[i].t,row2[i].ic,row2[i].tip);
        }
        // 第三行: 另存为按钮 (异步保存时显示进度掩模)
        {
            // 检查异步保存状态
            bool saving = editorIsSaving();
            float saveProgress = editorGetSaveProgress();
            // 保存完成时清理
            static bool s_saveDoneNotified = false;
            if(!saving && saveProgress >= 1.f) {
                if(!s_saveDoneNotified) {
                    s_saveDoneNotified = true;
                    if(editorSaveSucceeded()) {
                        g_viewer.showToast(_("保存完成"));
                    } else {
                        g_viewer.showToast(_("保存失败"));
                    }
                }
            } else {
                s_saveDoneNotified = false;
            }

            if(saving) {
                // 保存中: 显示带进度掩模的图标按钮(不可点击)
                ImGui::PushID("##saveBtnSaving");
                ImGui::InvisibleButton("##saveBtn", ImVec2(30,30));
                ImVec2 mn=ImGui::GetItemRectMin(), mx=ImGui::GetItemRectMax();
                ImDrawList*dl=ImGui::GetWindowDrawList();
                dl->AddRectFilled(mn,mx,IM_COL32(60,60,70,200),4.f);
                // 先画完整图标(暗淡)
                ImVec2 center={(mn.x+mx.x)*0.5f,(mn.y+mx.y)*0.5f};
                drawIcon(dl,EDI_SaveAs,center,15.f,IM_COL32(120,120,130,255));
                // 50%透明度掩模从左到右清除
                float clearX = mn.x + (mx.x-mn.x)*saveProgress;
                if(clearX < mx.x) {
                    dl->AddRectFilled({clearX,mn.y},mx,IM_COL32(0,0,0,128),0);
                }
                ImGui::PopID();
            } else {
                if(iconBtn(EDI_SaveAs,_("另存为"),30.f)){
                    handleSaveAs();
                }
            }
        }
    }
    // 右键功能下拉框 (常态显示, 默认线框) — 自适应宽度
    {
        const char* rmbTools[]={
            _("线框"),_("画笔"),_("橡皮擦"),_("填充"),_("渐变"),
            _("文字"),_("取色器"),_("魔术棒"),_("左键移动/滚轮缩放"),_("平移")
        };
        const Tool rmbEnums[]={
            Tool::Curve,Tool::Brush,Tool::Eraser,Tool::Fill,Tool::Gradient,
            Tool::Text,Tool::Eyedropper,Tool::SelectMagic,Tool::Move,Tool::Hand
        };
        int rmbIdx=0;
        for(int i=0;i<10;i++){if(s_rightClickTool==rmbEnums[i]){rmbIdx=i;break;}}
        // 自适应宽度: 用剩余空间减去标签宽度, 不超出面板
        float labelW=ImGui::CalcTextSize(_("右键")).x+ImGui::GetStyle().ItemSpacing.x;
        float availW=ImGui::GetContentRegionAvail().x-labelW;
        // 最长选项宽度 + 箭头
        float maxItemW=0.f;
        for(int i=0;i<10;i++){float w=ImGui::CalcTextSize(rmbTools[i]).x;if(w>maxItemW)maxItemW=w;}
        float comboW=std::min(maxItemW+ImGui::GetFrameHeight(), availW);
        ImGui::SetNextItemWidth(comboW);
        if(ImGui::Combo(_("右键"),&rmbIdx,rmbTools,10)){
            s_rightClickTool=rmbEnums[rmbIdx];
        }
    }
    // 另存为路径 + 浏览按钮 (常态显示, 无标签文字)
    {
        ImGui::Separator();
        char pathDisp[256];
        strncpy(pathDisp, s_saveAsPath.c_str(), 255); pathDisp[255]=0;
        ImGui::SetNextItemWidth(-50);
        ImGui::InputText("##savepath", pathDisp, 256, ImGuiInputTextFlags_EnterReturnsTrue);
        s_saveAsPath = pathDisp;
        ImGui::SameLine(0, 2);
        if(ImGui::Button(_("浏览"), {-1, 0})){
            browseSaveAsPath();
        }
    }
    ImGui::Separator();

    // ── 调色板 + 当前颜色 (工具按钮下方) ──
    // 左键=选前景色, 右键=选背景色
    {
        // 常用色板 (HSV色环内圈+黑白灰)
        static const uint8_t palette[][4]={
            {0,0,0,255},{80,80,80,255},{160,160,160,255},{255,255,255,255},
            {255,0,0,255},{255,128,0,255},{255,255,0,255},{128,255,0,255},
            {0,255,0,255},{0,255,128,255},{0,255,255,255},{0,128,255,255},
            {0,0,255,255},{128,0,255,255},{255,0,255,255},{255,0,128,255},
            {128,64,0,255},{64,128,0,255},{0,128,64,255},{0,64,128,255},
            {64,0,128,255},{128,0,64,255},{200,100,50,255},{50,100,200,255},
        };
        int cols=8;
        float cs=(ImGui::GetContentRegionAvail().x-(cols-1)*2.f)/cols;
        cs=std::clamp(cs,14.f,26.f);
        ImDrawList*dl=ImGui::GetWindowDrawList();
        ImVec2 gridStart=ImGui::GetCursorScreenPos();
        for(int i=0;i<(int)(sizeof(palette)/sizeof(palette[0]));i++){
            int col=i%cols,row=i/cols;
            float x=gridStart.x+col*(cs+2.f),y=gridStart.y+row*(cs+2.f);
            ImU32 pc=IM_COL32(palette[i][0],palette[i][1],palette[i][2],palette[i][3]);
            dl->AddRectFilled({x,y},{x+cs,y+cs},pc,2.f);
            dl->AddRect({x,y},{x+cs,y+cs},IM_COL32(60,60,70,200),2.f,0,1.f);
            // InvisibleButton per swatch
            ImGui::SetCursorScreenPos({x,y});
            ImGui::PushID(i);
            ImGui::InvisibleButton("##sw",ImVec2(cs,cs));
            if(ImGui::IsItemClicked(ImGuiMouseButton_Left)){
                memcpy(ctx.brush.color,palette[i],4);
            }
            if(ImGui::IsItemClicked(ImGuiMouseButton_Right)){
                memcpy(ctx.gradient.c2,palette[i],4);
            }
            if(ImGui::IsItemHovered())ImGui::SetTooltip("%s",_("左键=前景色 右键=背景色"));
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos({gridStart.x,gridStart.y+((int)(sizeof(palette)/sizeof(palette[0]))-1)/cols*(cs+2.f)+cs+4.f});

        // 当前前景色/背景色显示 (横排) - 带灰色边框(alpha=0.5)
        ImVec2 curStart=ImGui::GetCursorScreenPos();
        float lblW=50.f, boxW=(ImGui::GetContentRegionAvail().x-lblW-8)*0.5f;
        float boxH=22.f;
        // 前景色
        ImGui::Text("%s",_("颜色"));ImGui::SameLine(lblW);
        {
            ImVec4 fgc(ctx.brush.color[0]/255.f,ctx.brush.color[1]/255.f,ctx.brush.color[2]/255.f,ctx.brush.color[3]/255.f);
            ImGui::PushStyleColor(ImGuiCol_Border,ImVec4(0.5f,0.5f,0.5f,0.5f));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,1.0f);
            ImGui::ColorButton("##fgcur",fgc,ImGuiColorEditFlags_AlphaPreview|ImGuiColorEditFlags_NoTooltip,ImVec2(boxW,boxH));
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
            if(ImGui::IsItemClicked(ImGuiMouseButton_Left)){s_fgPickerOpen=!s_fgPickerOpen;s_bgPickerOpen=false;ImVec2 r=ImGui::GetItemRectMin();s_fgPickerPos={r.x+r.y*0+r.x*0+ImGui::GetItemRectSize().x,r.y};}
        }
        ImGui::SameLine(0,4);
        // 背景色
        ImGui::Text("%s",_("")); // spacer
        ImGui::SameLine(0,0);
        {
            ImVec4 bgc(ctx.gradient.c2[0]/255.f,ctx.gradient.c2[1]/255.f,ctx.gradient.c2[2]/255.f,ctx.gradient.c2[3]/255.f);
            ImGui::PushStyleColor(ImGuiCol_Border,ImVec4(0.5f,0.5f,0.5f,0.5f));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,1.0f);
            ImGui::ColorButton("##bgcur",bgc,ImGuiColorEditFlags_AlphaPreview|ImGuiColorEditFlags_NoTooltip,ImVec2(boxW,boxH));
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
            if(ImGui::IsItemClicked(ImGuiMouseButton_Left)){s_bgPickerOpen=!s_bgPickerOpen;s_fgPickerOpen=false;ImVec2 r=ImGui::GetItemRectMin();s_bgPickerPos={r.x,r.y};}
        }
        // 颜色选择器窗口由renderEditorPanels单独渲染(最高z-order)
        ImGui::Separator();
    }

    // 当前工具属性
    auto colorEdit=[&](const char*id,uint8_t c[4]){ImVec4 col(c[0]/255.f,c[1]/255.f,c[2]/255.f,c[3]/255.f);ImGui::ColorEdit4(id,(float*)&col);c[0]=(uint8_t)(col.x*255);c[1]=(uint8_t)(col.y*255);c[2]=(uint8_t)(col.z*255);c[3]=(uint8_t)(col.w*255);};
    switch(ctx.currentTool){
    case Tool::Brush:case Tool::Eraser:{
        bool er=ctx.currentTool==Tool::Eraser;
        ImGui::Text("%s",er?_("橡皮擦"):_("画笔"));ImGui::Separator();
        sliderRow("##bs",&ctx.brush.size,1,200,_("大小"));
        sliderRow("##bh",&ctx.brush.hardness,0,1,_("硬度"));
        sliderRow("##bop",&ctx.brush.opacity,0.01f,1,_("透明度"));
        sliderRow("##bflow",&ctx.brush.flow,0.01f,1,_("流量"));
        // 8种笔刷形状 - 与工具按钮风格一致的自定义图标按钮
        ImGui::Separator();
        ImGui::Text("%s",_("笔刷形状"));
        {
            const char* shapeNames[]={_("圆形"),_("方形"),_("斜条"),_("粉笔"),_("喷枪"),_("星形"),_("纹理"),_("扁平")};
            int btnPerRow=4;
            float gap=2.f;
            float btnSz=(ImGui::GetContentRegionAvail().x-(btnPerRow-1)*gap)/btnPerRow;
            ImDrawList*dl=ImGui::GetWindowDrawList();
            for(int i=0;i<8;i++){
                if(i%btnPerRow>0)ImGui::SameLine(0,gap);
                bool sel=((int)ctx.brush.shape==i);
                ImGui::PushID(200+i);
                ImGui::InvisibleButton("##bs",ImVec2(btnSz,btnSz));
                ImVec2 mn=ImGui::GetItemRectMin(),mx=ImGui::GetItemRectMax();
                bool hov=ImGui::IsItemHovered();
                // 与toolBtn相同的背景风格
                if(sel)dl->AddRectFilled(mn,mx,IM_COL32(80,140,220,220),4.f);
                else if(hov)dl->AddRectFilled(mn,mx,IM_COL32(60,60,70,200),4.f);
                ImVec2 center={(mn.x+mx.x)*0.5f,(mn.y+mx.y)*0.5f};
                drawBrushShapeIcon(dl,center,btnSz*0.7f,i,sel?IM_COL32(255,255,255,255):IM_COL32(200,200,210,255));
                if(hov)ImGui::SetTooltip("%s",shapeNames[i]);
                if(ImGui::IsItemClicked())ctx.brush.shape=(BrushShape)i;
                ImGui::PopID();
            }
        }
        // 8种预设画笔 - 以实际笔迹为图标, 右键菜单(复原/换画笔), 持久化到fcc.json
        // 悬浮预设时, 修改顶部笔迹预览显示该预设效果
        static int s_hoveredPreset = -1; // 当前悬浮的预设索引 (-1=无)
        struct HoverPresetParams{ float sz=0,hd=0,op=0,fl=0; int sh=0; };
        static HoverPresetParams s_hoverPresetParams; // 悬浮预设的参数缓存
        ImGui::Text("%s",_("预设画笔"));
        {
            struct Preset{float sz,hd,op,fl; int sh;};
            // 默认预设(初始值, "复原"时恢复)
            static const Preset defaultPresets[8]={
                {5,0.95f,1.f,0.9f,0},
                {15,0.7f,1.f,0.6f,0},
                {40,0.4f,0.7f,0.5f,0},
                {25,0.3f,0.3f,0.4f,4},
                {30,0.9f,1.f,1.f,1},
                {20,0.6f,0.8f,0.7f,2},
                {18,0.5f,0.6f,0.5f,3},
                {35,0.85f,0.9f,0.8f,7},
            };
            static const char* presetNames[8]={
                _("硬笔"),_("柔笔"),_("水彩"),_("喷枪"),
                _("马克笔"),_("斜条"),_("粉笔"),_("油画"),
            };
            // 可变预设(从持久化加载或使用默认)
            static Preset presets[8];
            static bool presetsLoaded=false;
            if(!presetsLoaded){
                std::vector<BrushPreset> loaded;
                editorLoadBrushPresets(loaded);
                if(loaded.size()==8){
                    for(int i=0;i<8;i++){
                        presets[i]={loaded[i].sz,loaded[i].hd,loaded[i].op,loaded[i].fl,loaded[i].sh};
                    }
                } else {
                    memcpy(presets,defaultPresets,sizeof(presets));
                }
                presetsLoaded=true;
            }

            int btnPerRow=4;
            float gap=2.f;
            float btnSz=(ImGui::GetContentRegionAvail().x-(btnPerRow-1)*gap)/btnPerRow;
            ImDrawList*dl=ImGui::GetWindowDrawList();
            s_hoveredPreset = -1;
            for(int i=0;i<8;i++){
                if(i%btnPerRow>0)ImGui::SameLine(0,gap);
                ImGui::PushID(100+i);
                ImGui::InvisibleButton("##preset",ImVec2(btnSz,btnSz));
                ImVec2 mn=ImGui::GetItemRectMin(),mx=ImGui::GetItemRectMax();
                bool hov=ImGui::IsItemHovered();
                if(hov) s_hoveredPreset = i;
                // 背景
                dl->AddRectFilled(mn,mx,IM_COL32(60,60,70,200),4.f);
                if(hov)dl->AddRectFilled(mn,mx,IM_COL32(80,80,90,220),4.f);
                // 以实际笔迹作为图标: 用白色画笔渲染真实笔迹纹理
                uint8_t iconColor[4]={255,255,255,255};
                int iconSize=(int)btnSz;
                renderBrushPreviewTexture(s_presetPreviewCache[i],
                    presets[i].sz, presets[i].hd, presets[i].op, presets[i].fl,
                    presets[i].sh, iconColor, iconSize, iconSize, false);
                // 背景
                dl->AddRectFilled(mn,mx,IM_COL32(50,50,58,255),4.f);
                if(hov)dl->AddRectFilled(mn,mx,IM_COL32(70,70,80,255),4.f);
                // 用clip rect限制笔迹在按钮范围内
                if(s_presetPreviewCache[i].tex != render::INVALID_TEX) {
                    ImTextureID tid=toImTex(s_presetPreviewCache[i].tex);
                    if(tid) dl->AddImage(tid, mn, mx, ImVec2(0,0), ImVec2(1,1));
                }
                // 边框
                dl->AddRect(mn,mx,IM_COL32(100,100,110,180),4.f,0,1.f);
                if(hov)ImGui::SetTooltip("%s",presetNames[i]);
                // 左键: 应用预设到当前画笔
                if(ImGui::IsItemClicked(ImGuiMouseButton_Left)){
                    ctx.brush.size=presets[i].sz;
                    ctx.brush.hardness=presets[i].hd;
                    ctx.brush.opacity=presets[i].op;
                    ctx.brush.flow=presets[i].fl;
                    ctx.brush.shape=(BrushShape)presets[i].sh;
                }
                // 右键: 上下文菜单
                if(ImGui::IsItemClicked(ImGuiMouseButton_Right)){
                    ImGui::OpenPopup("##presetMenu");
                }
                if(ImGui::BeginPopup("##presetMenu")){
                    ImGui::Text("%s",presetNames[i]);
                    ImGui::Separator();
                    if(ImGui::MenuItem(_("复原"))){
                        // 恢复程序初始值
                        presets[i]=defaultPresets[i];
                        std::vector<BrushPreset> toSave;
                        for(int j=0;j<8;j++) toSave.push_back({presets[j].sz,presets[j].hd,presets[j].op,presets[j].fl,presets[j].sh});
                        editorSaveBrushPresets(toSave);
                    }
                    if(ImGui::MenuItem(_("换画笔"))){
                        // 使用当前画笔参数, 更新笔迹图标
                        presets[i].sz=ctx.brush.size;
                        presets[i].hd=ctx.brush.hardness;
                        presets[i].op=ctx.brush.opacity;
                        presets[i].fl=ctx.brush.flow;
                        presets[i].sh=(int)ctx.brush.shape;
                        std::vector<BrushPreset> toSave;
                        for(int j=0;j<8;j++) toSave.push_back({presets[j].sz,presets[j].hd,presets[j].op,presets[j].fl,presets[j].sh});
                        editorSaveBrushPresets(toSave);
                    }
                    ImGui::EndPopup();
                }
                ImGui::PopID();
            }
            // 将当前预设数据缓存到s_hoveredPresetParams, 供笔迹预览使用
            if(s_hoveredPreset >= 0) {
                s_hoverPresetParams.sz = presets[s_hoveredPreset].sz;
                s_hoverPresetParams.hd = presets[s_hoveredPreset].hd;
                s_hoverPresetParams.op = presets[s_hoveredPreset].op;
                s_hoverPresetParams.fl = presets[s_hoveredPreset].fl;
                s_hoverPresetParams.sh = presets[s_hoveredPreset].sh;
            }
        }
        // 笔迹预览: 用真实paintLine渲染到GPU纹理显示
        // 悬浮预设时显示该预设的效果, 否则显示当前画笔效果
        ImGui::Separator();
        ImGui::Text("%s",_("笔迹"));
        {
            float previewH=100.f;
            float previewW=ImGui::GetContentRegionAvail().x;
            ImVec2 pos=ImGui::GetCursorScreenPos();
            ImDrawList*dl=ImGui::GetWindowDrawList();
            // 背景: 深色棋盘格
            dl->AddRectFilled(pos,{pos.x+previewW,pos.y+previewH},IM_COL32(40,40,48,255),3.f);
            // 用真实渲染的笔迹纹理
            int texW=(int)previewW, texH=(int)previewH;
            if(s_hoveredPreset >= 0) {
                // 悬浮预设: 显示该预设的笔迹效果 (不改变实际画笔参数)
                renderBrushPreviewTexture(s_brushPreviewCache,
                    s_hoverPresetParams.sz, s_hoverPresetParams.hd,
                    s_hoverPresetParams.op, s_hoverPresetParams.fl,
                    s_hoverPresetParams.sh, ctx.brush.color, texW, texH, true);
            } else {
                renderBrushPreviewTexture(s_brushPreviewCache,
                    ctx.brush.size, ctx.brush.hardness, ctx.brush.opacity, ctx.brush.flow,
                    (int)ctx.brush.shape, ctx.brush.color, texW, texH, true);
            }
            if(s_brushPreviewCache.tex != render::INVALID_TEX) {
                ImTextureID tid=toImTex(s_brushPreviewCache.tex);
                if(tid) dl->AddImage(tid, pos, {pos.x+previewW, pos.y+previewH}, ImVec2(0,0), ImVec2(1,1));
            }
            ImGui::Dummy(ImVec2(previewW,previewH));
        }
        break;}
    case Tool::Fill:
        ImGui::Text("%s",_("油漆桶"));ImGui::Separator();
        ImGui::Text("%s",_("使用前景色"));
        sliderRow("##ft",&ctx.fillParams.tolerance,0,255,_("容差"));
        ImGui::Checkbox(_("连续填充"),&ctx.fillParams.contiguous);break;
    case Tool::Gradient:
        ImGui::Text("%s",_("渐变"));ImGui::Separator();
        {const char*ty[]={"线性","径向","角度"};ImGui::Combo(_("类型"),&ctx.gradient.type,ty,3);}
        ImGui::Text("%s",_("起始色=前景色, 终止色=背景色"));
        break;
    case Tool::Text:
        ImGui::Text("%s",_("文字"));ImGui::Separator();
        {char buf[256];strncpy(buf,ctx.textParams.text.c_str(),255);buf[255]=0;if(ImGui::InputText("##ti",buf,256))ctx.textParams.text=buf;}
        sliderRow("##fs",&ctx.textParams.fontSize,8,200,_("字号"));
        ImGui::Text("%s",_("颜色"));colorEdit("##tc",ctx.textParams.color);
        if(iconBtn(EDI_PlaceText,_("放置文字"),28.f))s_text.placing=true;break;
    case Tool::SelectMagic:
        ImGui::Text("%s",_("魔术棒"));ImGui::Separator();
        sliderRow("##mt",&ctx.magicWand.tolerance,0,255,_("容差"));
        ImGui::Checkbox(_("连续"),&ctx.magicWand.contiguous);
        sliderRow("##mf",&ctx.magicWand.feather,0,50,_("羽化"));break;
    case Tool::SelectRect:case Tool::SelectEllipse:case Tool::SelectLasso:
        ImGui::Text("%s",_("选择"));ImGui::Separator();
        sliderRow("##sf",&ctx.selectionFeather,0,50,_("羽化"));break;
    case Tool::Move:{
        ImGui::Text("%s",_("左键移动/滚轮缩放图层"));
        if(ImGui::IsItemHovered())ImGui::SetTooltip("%s",_("左键拖动=移动图层\n滚轮=缩放图层(以鼠标位置为中心)"));
        ImGui::Separator();
        sliderRow("##lsspeed",&s_layerScaleSpeed,1.f,100.f,_("缩放步进"));
        {
            Layer* al=ctx.activeLayer();
            if(al){
                float scalePct=al->scaleX*100.f;
                float prev=scalePct;
                ImGui::PushID("##lsscale");
                float btnW=ImGui::GetFrameHeight()*0.7f;
                float lblW=ImGui::CalcTextSize(_("缩放图层")).x+ImGui::GetStyle().ItemSpacing.x+8.f;
                float step=(200.f-1.f)*0.001f;
                if(ImGui::Button("<",{btnW,0})){scalePct=std::clamp(scalePct-step,1.f,200.f);}
                ImGui::SameLine(0,2);
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-lblW-btnW-2);
                ImGui::SliderFloat("##lssl",&scalePct,1.f,200.f,"%.0f%%");
                ImGui::SameLine(0,2);
                if(ImGui::Button(">",{btnW,0})){scalePct=std::clamp(scalePct+step,1.f,200.f);}
                ImGui::SameLine();
                ImGui::Text("%s",_("缩放图层"));
                ImGui::PopID();
                if(std::abs(scalePct-prev)>0.01f){
                    float factor=scalePct/prev;
                    al->scaleX*=factor;al->scaleY*=factor;
                    al->scaleX=std::max(al->scaleX,0.01f);
                    al->scaleY=std::max(al->scaleY,0.01f);
                    ctx.markDirty();
                }
            }
        }
        break;}
    case Tool::Curve:
        ImGui::Text("%s",_("线框"));ImGui::Separator();
        ImGui::Text("%s",_("左键拖动绘制曲线"));
        break;
    default:ImGui::Text("%s",_("无属性"));break;
    }
    ImGui::Separator();
    // 内联面板 (调光调色/滤镜/画布/AI) — 默认显示且折叠，嵌入工具面板
    renderInlinePanels();
    ImGui::End();
}

// ============================================================================
// 右面板: 图层面板 (吸附图片右边缘)
// 布局: [可见性图标] [编辑图标] [缩略图] [名称/编辑按钮(矢量图标)]
// 选中图层: 加亮边框, 缩略图右侧显示编辑按钮(上移/下移/合并/删除 — 全矢量图标)
// ============================================================================
static void renderRightPanel(){
    auto&ctx=editorCtx();auto&v=g_viewer;
    float imgL,imgT,imgR,imgB;getImageRect(imgL,imgT,imgR,imgB);
    float pw=200; // 固定宽度200像素
    float defX;
    if(s_rightPanel.isLeftSide){
        defX=imgL-pw-4; if(defX<8)defX=8;
    } else {
        defX=imgR+4; if(defX+pw>v.screenW-8)defX=v.screenW-pw-8;
    }
    float defY=imgT;

    // 图层面板: 固定宽度200px, 高度自适应内容, 有标题栏可拖动
    // 照搬粒子面板: SizeConstraints限制宽度范围, 不用锁定回调
    if(!s_rightPanel.valid){
        ImGui::SetNextWindowPos(ImVec2(defX,defY),ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(pw,400),ImGuiCond_FirstUseEver);
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(pw,80),ImVec2(pw,g_viewer.screenH));
    ImGuiWindowFlags wf=ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_AlwaysAutoResize;
    if(!ImGui::Begin(_("图层##EdRight"),nullptr,wf)){s_rightPanel.valid=false;ImGui::End();return;}
    updatePanelSnap("图层##EdRight",s_rightPanel,defX,defY);

    ImGui::Separator();

    // 顶部: 添加/复制/合并/删除按钮行 + 棋盘格背景开关
    {
        float bw=28;
        ImGui::PushID("topOps");
        if(iconBtn(EDI_AddLayer,_("添加图层"),bw)){ctx.addLayer(getToolLayerName());pushHistorySnapshot();s_autoMergeDirty=true;}
        ImGui::SameLine(0,2);
        // 自动合并开启时禁用复制图层 (合并会消除多图层结构)
        if(iconBtn(EDI_Duplicate,s_autoMergeOn?_("自动合并时不可复制"):_("复制图层"),bw,!s_autoMergeOn)){
            if(!s_autoMergeOn){ctx.duplicateLayer(ctx.activeLayerIdx);pushHistorySnapshot();s_autoMergeDirty=true;}
        }
        ImGui::SameLine(0,2);
        // 自动合并开关: 默认开, 蓝色底色=开, 点击切换
        if(iconBtn(EDI_MergeAll,_("自动合并"),bw,s_autoMergeOn)){
            s_autoMergeOn=!s_autoMergeOn;
            if(s_autoMergeOn) s_autoMergeDirty=true; // 刚开启时执行一次
        }
        // 开启时仅在脏标志置位时执行一次合并 (而非每帧执行)
        if(s_autoMergeOn&&s_autoMergeDirty){
            ctx.mergeAllExceptBase();
            syncOverlayFromCurveLayers();
            s_autoMergeDirty=false;
        }
        ImGui::SameLine(0,2);
        if(iconBtn(EDI_MergeDown,_("向下合并"),bw)){ctx.mergeDown(ctx.activeLayerIdx);pushHistorySnapshot();s_autoMergeDirty=true;}
        ImGui::SameLine(0,2);
        if(ctx.layers.size()>1){if(iconBtn(EDI_Delete,_("删除图层"),bw)){
            // 删除curve图层时同步删除贝塞尔曲线
            Layer* dl=ctx.activeLayer();
            if(dl&&dl->isCurveLayer){
                if(g_overlay.activeCurveOverride){
                    g_overlay.activeCurveOverride->clear();
                    g_overlay.resetInteraction();
                }
                ctx.selection.clear();
            }
            ctx.deleteLayer(ctx.activeLayerIdx);
            pushHistorySnapshot();
            s_autoMergeDirty=true;
        }}
        ImGui::PopID();
    }
    ImGui::Separator();

    float thumbSize=36;
    float statusBtnSize=24.f; // 所有按钮统一尺寸
    ImGuiWindow*lw=ImGui::GetCurrentWindow();
    static int s_dragLayerIdx=-1;
    for(int i=(int)ctx.layers.size()-1;i>=0;i--){
        auto&layer=ctx.layers[i];ImGui::PushID(i);
        bool isSel=(i==ctx.activeLayerIdx);
        ImVec2 rowStart=ImGui::GetCursorScreenPos();
        float contentW=ImGui::GetContentRegionAvail().x;
        float rowH=thumbSize+4;

        // 先放一个整行InvisibleButton用于点击/拖拽
        ImGui::InvisibleButton("##row",ImVec2(contentW,rowH));
        bool rowHover=ImGui::IsItemHovered();
        bool rowClick=ImGui::IsItemClicked();
        bool rowActive=ImGui::IsItemActive();
        ImVec2 rowEnd=ImGui::GetItemRectMax();

        // 点击选中
        if(rowClick)ctx.activeLayerIdx=i;

        // 拖拽重排序
        if(ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)){
            s_dragLayerIdx=i;
            int payload=i;
            ImGui::SetDragDropPayload("LAYER_REORDER",&payload,sizeof(int));
            ImGui::Text("%s",layer->name.c_str());
            ImGui::EndDragDropSource();
        }
        if(ImGui::BeginDragDropTarget()){
            if(const ImGuiPayload*pl=ImGui::AcceptDragDropPayload("LAYER_REORDER")){
                int fromIdx=*(const int*)pl->Data;
                if(fromIdx!=i){ctx.moveLayer(fromIdx,i);pushHistorySnapshot();s_autoMergeDirty=true;}
            }
            ImGui::EndDragDropTarget();
        }

        ImDrawList*wdl=ImGui::GetWindowDrawList();
        // 选中高亮边框
        if(isSel){
            wdl->AddRect(rowStart-ImVec2(2,1),{rowStart.x+contentW+2,rowStart.y+rowH+1},
                IM_COL32(80,150,255,200),3.f,0,2.f);
        } else if(rowHover){
            wdl->AddRect(rowStart-ImVec2(2,1),{rowStart.x+contentW+2,rowStart.y+rowH+1},
                IM_COL32(60,60,70,120),3.f,0,1.f);
        }

        // 可见性按钮 (检测鼠标是否在可见性按钮区域, 不触发选中)
        float visBtnOffset=(thumbSize-statusBtnSize)*0.5f;
        ImVec2 visBtnTL={rowStart.x, rowStart.y+visBtnOffset};
        ImVec2 visBtnBR={rowStart.x+statusBtnSize, rowStart.y+visBtnOffset+statusBtnSize};
        bool visHover = rowHover && ImGui::GetIO().MousePos.x>=visBtnTL.x && ImGui::GetIO().MousePos.x<=visBtnBR.x
                       && ImGui::GetIO().MousePos.y>=visBtnTL.y && ImGui::GetIO().MousePos.y<=visBtnBR.y;
        // 绘制可见性图标
        EdIcon visIcon=layer->visible?EDI_Visible:EDI_Hidden;
        ImU32 visCol=visHover?IM_COL32(255,255,255,255):IM_COL32(200,200,210,255);
        if(visHover)wdl->AddRectFilled(visBtnTL,visBtnBR,IM_COL32(60,60,70,180),3.f);
        drawIcon(wdl,visIcon,{(visBtnTL.x+visBtnBR.x)*0.5f,(visBtnTL.y+visBtnBR.y)*0.5f},statusBtnSize*0.72f,visCol);
        if(visHover)ImGui::SetTooltip("%s",_("可见性"));
        // 可见性按钮点击 (检测在InvisibleButton的click中, 但位于可见性区域则切换可见性而非选中)
        if(rowClick&&visHover){
            layer->visible=!layer->visible;ctx.markDirty();
            // curve图层可见性切换: 重建overlay曲线列表 + 标记mask需要重建
            if(layer->isCurveLayer){
                // 重建overlay曲线: 仅包含可见curve图层的曲线
                auto&editorCurves=g_overlay.currentCurves();
                editorCurves.clear();
                for(auto&lyr:ctx.layers){
                    if(!lyr||!lyr->isCurveLayer||!lyr->visible)continue;
                    for(const auto&curvePts:lyr->curveAnchors){
                        if(curvePts.size()<3)continue;
                        BezierCurve bc;
                        for(const auto&pt:curvePts)bc.anchors.push_back({pt.x,pt.y});
                        editorCurves.push_back(std::move(bc));
                    }
                }
                g_overlay.resetInteraction();
                s_curveMaskDirty=true;
            }
        }

        // 缩略图
        if(layer->texDirty)layer->uploadTexture();
        // mask/curve图层用mask纹理显示缩略图
        uint32_t thumbTex = layer->texHandle;
        if(!thumbTex && (layer->isMaskLayer || layer->isCurveLayer))
            thumbTex = layer->maskTexHandle;
        ImTextureID tid=toImTex(thumbTex);
        bool isDark=false;
        if(i==0){
            // 缓存isDark计算, 避免每帧扫描所有像素
            static bool s_isDarkCached=false;
            static bool s_isDarkValid=false;
            if(layer->texDirty)s_isDarkValid=false;
            if(!s_isDarkValid){
                long long sum=0;long long cnt=0;
                for(size_t pi=0;pi<layer->pixels.size();pi+=4){
                    if(layer->pixels[pi+3]>0){
                        sum+=(layer->pixels[pi]+layer->pixels[pi+1]+layer->pixels[pi+2])/3;
                        cnt++;
                    }
                }
                s_isDarkCached=(cnt>0&&sum/cnt<38);
                s_isDarkValid=true;
            }
            isDark=s_isDarkCached;
        }
        ImVec2 thumbTL={rowStart.x+statusBtnSize+2,rowStart.y};
        ImVec2 thumbBR={thumbTL.x+thumbSize,thumbTL.y+thumbSize};
        // 棋盘格透明背景 — 预渲染纹理替代逐格绘制
        {
            static uint32_t s_checkerHandle=0;
            if(!s_checkerHandle&&render::g_backend){
                s_checkerHandle=render::g_backend->createStreamingTexture(8,8);
                uint8_t ck[8*8*4];
                for(int yy=0;yy<8;yy++)for(int xx=0;xx<8;xx++){
                    uint8_t v=((xx+yy)&1)?153:204;
                    int idx=(yy*8+xx)*4;
                    ck[idx]=v;ck[idx+1]=v;ck[idx+2]=v;ck[idx+3]=255;
                }
                render::g_backend->updateTextureData(s_checkerHandle,ck,8,8);
            }
            if(s_checkerHandle)wdl->AddImage(toImTex(s_checkerHandle),thumbTL,thumbBR,ImVec2(0,0),ImVec2(1,1));
        }
        wdl->AddImage(tid,thumbTL,thumbBR,ImVec2(0,0),ImVec2(1,1));
        if(isDark){
            wdl->AddRect(thumbTL,thumbBR,IM_COL32(120,120,130,255),0,0,1.5f);
        }
        // 擦除mask: 简化为单个半透明矩形覆盖
        if(layer->hasEraseMask()){
            wdl->AddRectFilled(thumbTL,thumbBR,IM_COL32(180,130,220,60));
        }

        // 图层名称
        float textX=thumbBR.x+4;
        const char* nameBuf=layer->name.c_str();
        float textY=rowStart.y+(thumbSize-ImGui::GetTextLineHeight())*0.5f;
        ImVec2 textSize=ImGui::CalcTextSize(nameBuf);
        float maxTextW=rowStart.x+contentW-textX;
        if(textSize.x>maxTextW){
            // 截断显示
            wdl->AddText(nullptr,0,{textX,textY},isSel?IM_COL32(255,255,255,255):IM_COL32(200,200,210,255),nameBuf);
        } else {
            wdl->AddText(nullptr,0,{textX,textY},isSel?IM_COL32(255,255,255,255):IM_COL32(200,200,210,255),nameBuf);
        }
        if(rowHover&&!visHover){
            ImGui::SetTooltip("%s\n%s",nameBuf,_("点击设为编辑图层"));
        }

        // 推进光标到下一行
        ImGui::Dummy(ImVec2(0,0)); // 已经被InvisibleButton推进了
        ImGui::PopID();
    }
    // ── 棋盘格背景伪图层行 (在最底部, 带可见性按钮) ──
    {
        float thumbSize=36;
        float statusBtnSize=24.f;
        float rowH=thumbSize+4;
        float contentW=ImGui::GetContentRegionAvail().x;
        ImVec2 rowStart=ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##chkrow",ImVec2(contentW,rowH));
        bool rowHover=ImGui::IsItemHovered();
        bool rowClick=ImGui::IsItemClicked();
        ImVec2 rowEnd=ImGui::GetItemRectMax();
        ImDrawList*wdl=ImGui::GetWindowDrawList();
        // 背景行
        if(rowHover)wdl->AddRect(rowStart-ImVec2(2,1),{rowStart.x+contentW+2,rowStart.y+rowH+1},IM_COL32(60,60,70,120),3.f,0,1.f);
        // 可见性按钮
        float visBtnOffset=(thumbSize-statusBtnSize)*0.5f;
        ImVec2 visBtnTL={rowStart.x, rowStart.y+visBtnOffset};
        ImVec2 visBtnBR={rowStart.x+statusBtnSize, rowStart.y+visBtnOffset+statusBtnSize};
        bool visHover = rowHover && ImGui::GetIO().MousePos.x>=visBtnTL.x && ImGui::GetIO().MousePos.x<=visBtnBR.x
                       && ImGui::GetIO().MousePos.y>=visBtnTL.y && ImGui::GetIO().MousePos.y<=visBtnBR.y;
        EdIcon visIcon=ctx.showCheckerBg?EDI_Visible:EDI_Hidden;
        ImU32 visCol=visHover?IM_COL32(255,255,255,255):IM_COL32(200,200,210,255);
        if(visHover)wdl->AddRectFilled(visBtnTL,visBtnBR,IM_COL32(60,60,70,180),3.f);
        drawIcon(wdl,visIcon,{(visBtnTL.x+visBtnBR.x)*0.5f,(visBtnTL.y+visBtnBR.y)*0.5f},statusBtnSize*0.72f,visCol);
        if(rowClick&&visHover){ctx.showCheckerBg=!ctx.showCheckerBg;ctx.markDirty();}
        if(visHover)ImGui::SetTooltip("%s",_("可见性"));
        // 棋盘格缩略图 — 预渲染纹理
        ImVec2 thumbTL={rowStart.x+statusBtnSize+2,rowStart.y};
        ImVec2 thumbBR={thumbTL.x+thumbSize,thumbTL.y+thumbSize};
        {
            static uint32_t s_chkHandle2=0;
            if(!s_chkHandle2&&render::g_backend){
                s_chkHandle2=render::g_backend->createStreamingTexture(8,8);
                uint8_t ck[8*8*4];
                for(int yy=0;yy<8;yy++)for(int xx=0;xx<8;xx++){
                    uint8_t v=((xx+yy)&1)?153:204;
                    int idx=(yy*8+xx)*4;
                    ck[idx]=v;ck[idx+1]=v;ck[idx+2]=v;ck[idx+3]=255;
                }
                render::g_backend->updateTextureData(s_chkHandle2,ck,8,8);
            }
            if(s_chkHandle2)wdl->AddImage(toImTex(s_chkHandle2),thumbTL,thumbBR,ImVec2(0,0),ImVec2(1,1));
        }
        // 名称
        float textX=thumbBR.x+4;
        float textY=rowStart.y+(thumbSize-ImGui::GetTextLineHeight())*0.5f;
        wdl->AddText(nullptr,0,{textX,textY},IM_COL32(200,200,210,255),_("背景"));
        if(rowHover&&!visHover)ImGui::SetTooltip("%s",_("背景"));
        ImGui::Dummy(ImVec2(0,0));
    }
    ImGui::End();
}

// ============================================================================
// 辅助: 检测是否为编辑工具(会修改像素)
// ============================================================================
static bool isEditTool(Tool t){
    return t==Tool::Brush||t==Tool::Eraser||t==Tool::Fill||t==Tool::Gradient||t==Tool::Text;
}

// 辅助: 根据当前工具生成图层名称前缀
static std::string getToolLayerName(){
    auto&ctx=editorCtx();
    const char*prefix=_("图层");
    switch(ctx.currentTool){
        case Tool::Brush: prefix=_("画笔"); break;
        case Tool::Eraser: prefix=_("橡皮"); break;
        case Tool::Fill: prefix=_("填充"); break;
        case Tool::Gradient: prefix=_("渐变"); break;
        case Tool::Text: prefix=_("文字"); break;
        case Tool::Eyedropper: prefix=_("取色"); break;
        case Tool::SelectMagic: prefix=_("选区"); break;
        case Tool::Move: prefix=_("移动"); break;
        case Tool::Hand: prefix=_("平移"); break;
        default: break;
    }
    return std::string(prefix)+std::to_string(ctx.layers.size());
}

// 自动创建透明图层: 每次编辑操作开始时创建新空透明图层
// 确保不在0号背景图层上直接编辑，且每次编辑都产生独立图层
// 编辑结束后由autoMergeNonOverlapping自动合并不重叠的图层
static Layer* ensureEditLayer(){
    auto&ctx=editorCtx();
    // 当前选中0号背景层 → 创建新图层
    if(ctx.activeLayerIdx==0){
        return ctx.addLayer(getToolLayerName());
    }
    Layer* cur=ctx.activeLayer();
    // 如果当前层是mask/curve图层 → 创建新编辑层
    if(cur&&(cur->isMaskLayer||cur->isCurveLayer)){
        return ctx.addLayer(getToolLayerName());
    }
    // 当前编辑层有内容 → 创建新空图层 (每次编辑都新开层)
    if(cur){
        bool hasContent=false;
        for(size_t i=3;i<cur->pixels.size();i+=4){
            if(cur->pixels[i]>0){hasContent=true;break;}
        }
        if(hasContent){
            return ctx.addLayer(getToolLayerName());
        }
    }
    // 当前编辑层为空 → 复用
    return ctx.activeLayer();
}

// 自动创建mask图层: 和画笔图层一样的逻辑
// 每次橡皮擦操作开始时创建新mask图层(如果当前mask层已有内容)
// 编辑结束后由autoMergeNonOverlapping自动合并不重叠的mask图层
static Layer* ensureMaskLayer(){
    auto&ctx=editorCtx();
    // 查找当前激活的mask图层
    Layer* cur=nullptr;
    for(auto&lyr:ctx.layers){
        if(lyr&&lyr->isMaskLayer){cur=lyr.get();break;}
    }
    // 当前mask层有内容 → 创建新空mask图层
    if(cur){
        bool hasContent=false;
        for(size_t i=0;i<cur->eraseMask.size();i++){
            if(cur->eraseMask[i]>0){hasContent=true;break;}
        }
        if(hasContent){
            auto* el=ctx.addLayer(_("橡皮擦mask"));
            el->isMaskLayer=true;
            el->initEraseMask();
            return el;
        }
        return cur; // 当前mask层为空 → 复用
    }
    // 没有mask层 → 创建
    auto* el=ctx.addLayer(_("橡皮擦mask"));
    el->isMaskLayer=true;
    el->initEraseMask();
    return el;
}

// 右键拖动选区状态
static bool s_rmbDrag=false; static float s_rmbSx=0,s_rmbSy=0;
static bool s_rmbMoved=false;

// 左键拖动持续追踪: 一旦鼠标按下在图片上开始拖动, 即使鼠标移出图片区域也继续追踪
// 移到文件作用域, 以便在inPanel检查前也能重置释放状态
static bool s_dragActive=false;
static Tool s_dragTool=Tool::None;

// 画布交互: 在图片显示区域处理鼠标
// ============================================================================
static void handleCanvasInteraction(){
    auto&ctx=editorCtx();auto&v=g_viewer;
    if(!v.dimsLoaded||ctx.canvasW<=0)return;

    float mx=ImGui::GetIO().MousePos.x,my=ImGui::GetIO().MousePos.y;
    bool onImage=isMouseOnImage(mx,my);
    auto inPanel=[&](PanelSnapState&s)->bool{return s.valid&&mx>=s.pos_x&&mx<=s.pos_x+s.w&&my>=s.pos_y&&my<=s.pos_y+s.h;};

    // 鼠标释放: 无论在面板内还是画布上释放, 都必须清除拖拽追踪状态
    bool mouseLRel0=ImGui::IsMouseReleased(ImGuiMouseButton_Left);

    // ★ 关键修复: 当ImGui正在拖动窗口(面板)时, 完全跳过画布交互
    // 防止面板拖动(MouseDelta改offset)和Hand拖动(绝对delta改offset)同时执行导致位置混乱
    // 注意: MovingWindow检测比inBlockedPanel更可靠, 因为面板位置是上一帧的, 
    // 而MovingWindow反映当前帧的真实拖动状态
    if(GImGui->MovingWindow!=nullptr){
        if(mouseLRel0){
            s_dragActive=false;
            s_paint.painting=false; s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
            s_sel.sel=false;
            s_grad.drag=false;
        }
        return;
    }

    // 检测鼠标是否在任何有焦点的ImGui窗口内(编辑器面板/选择器/对话框等)
    // 非画布交互窗口都应阻止鼠标消息透传给画布
    bool inBlockedPanel = inPanel(s_leftPanel)||inPanel(s_rightPanel);
    // 遍历所有活跃的ImGui窗口, 检测鼠标是否在其中
    {
        ImGuiContext*g=ImGui::GetCurrentContext();
        for(ImGuiWindow*win:g->Windows){
            if(!win->WasActive)continue;
            // 跳过无尺寸的宿主窗口(如保存对话框的宿主)
            if(win->Size.x<2||win->Size.y<2)continue;
            // 跳过隐藏窗口
            if(win->Hidden)continue;
            // 跳过全屏宿主窗口(##fcc覆盖整个屏幕, 不应阻挡画布交互)
            if(win->Flags & ImGuiWindowFlags_NoBackground)continue;
            if(strcmp(win->Name,"##fcc")==0)continue;
            if(strcmp(win->Name,"##EdSaveDlgHost")==0)continue;
            ImVec2 wMin=win->Pos, wMax={win->Pos.x+win->Size.x,win->Pos.y+win->Size.y};
            if(mx>=wMin.x&&mx<=wMax.x&&my>=wMin.y&&my<=wMax.y){inBlockedPanel=true;break;}
        }
    }
    // 面板内释放: 清除所有拖拽状态, 不提交历史快照
    if(mouseLRel0&&inBlockedPanel){
        s_dragActive=false;
        s_paint.painting=false; s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
        s_sel.sel=false;
        s_grad.drag=false;
    }

    if(inBlockedPanel)return;

    // 画布上释放: 清除拖拽追踪 (后续的tool释放逻辑会处理状态/历史)
    if(mouseLRel0) s_dragActive=false;

    // 滚轮缩放: 编辑器激活时
    float wheel=ImGui::GetIO().MouseWheel;
    if(onImage&&std::abs(wheel)>0.01f){
        if(ctx.currentTool==Tool::Move){
            // Move工具: 滚轮缩放选中图层, 以鼠标位置为缩放中心
            // 步进 = s_layerScaleSpeed像素; Shift=1像素
            int stepPx=ImGui::GetIO().KeyShift?1:(int)s_layerScaleSpeed;
            bool ctrl=ImGui::GetIO().KeyCtrl;
            Layer* al=ctx.activeLayer();
            if(al){
                float refSize=(float)std::max(al->w,al->h);
                if(refSize<1.f)refSize=1.f;
                float stepScale=(float)stepPx/refSize;
                float factor=wheel>0?(1.f+stepScale):(1.f/(1.f+stepScale));
                // 以图层中心为缩放原点: 调整offset使鼠标对应的图层像素位置不变
                // 鼠标画布坐标 → 图层本地坐标: (cx - offsetX, cy - offsetY)
                // 缩放后: mouseCanvasLocal_new = mouseCanvasLocal_old * factor
                // 要保持: mouseCanvas - newOffset = mouseCanvasLocal_old * factor
                // newOffset = mouseCanvas - mouseCanvasLocal_old * factor
                float mouseCXL, mouseCYL;
                ctx.screenToCanvas(mx, my, mouseCXL, mouseCYL);
                float localX = mouseCXL - al->offsetX;
                float localY = mouseCYL - al->offsetY;
                al->scaleX*=factor;
                al->scaleY*=factor;
                al->scaleX=std::max(al->scaleX,0.01f);
                al->scaleY=std::max(al->scaleY,0.01f);
                al->offsetX = mouseCXL - localX*factor;
                al->offsetY = mouseCYL - localY*factor;
                // Ctrl: 同时缩放所有可见线框(curve)图层
                if(ctrl){
                    for(auto&lyr:ctx.layers){
                        if(lyr&&lyr.get()!=al&&lyr->isCurveLayer&&lyr->visible){
                            float rs=(float)std::max(lyr->w,lyr->h);
                            if(rs<1.f)rs=1.f;
                            float ss=(float)stepPx/rs;
                            float f2=wheel>0?(1.f+ss):(1.f/(1.f+ss));
                            float lx2=mouseCXL-lyr->offsetX;
                            float ly2=mouseCYL-lyr->offsetY;
                            lyr->scaleX*=f2;
                            lyr->scaleY*=f2;
                            lyr->scaleX=std::max(lyr->scaleX,0.01f);
                            lyr->scaleY=std::max(lyr->scaleY,0.01f);
                            lyr->offsetX=mouseCXL-lx2*f2;
                            lyr->offsetY=mouseCYL-ly2*f2;
                        }
                    }
                }
                ctx.markDirty();
            }
        } else {
            float factor=wheel>0?1.1f:0.9f;
            v.scale=std::clamp(v.scale*factor,0.05f,32.f);
            v.needsUpdate=true;
        }
    }

    float cx,cy;screenToCanvas(mx,my,cx,cy);
    bool inCanvas=(cx>=0&&cx<ctx.canvasW&&cy>=0&&cy<ctx.canvasH);
    bool hasSel=ctx.selection.hasSelection();
    Selection*sp=hasSel?&ctx.selection:nullptr;
    Layer*l=ctx.activeLayer();

    bool lDown,lClick,lRel;
    {
        // s_dragActive/s_dragTool 已移到文件作用域, 在inPanel检查前也能重置
        bool mouseLDown=ImGui::IsMouseDown(ImGuiMouseButton_Left);
        bool mouseLClick=ImGui::IsMouseClicked(ImGuiMouseButton_Left);
        if(mouseLClick&&onImage&&!s_dragActive&&!inBlockedPanel){s_dragActive=true;s_dragTool=ctx.currentTool;}
        // mouseLRel0已在函数开头处理过s_dragActive=false
        bool dragTrack=s_dragActive&&!inBlockedPanel;
        lDown=mouseLDown&&(onImage||dragTrack);
        lClick=mouseLClick&&onImage;
        lRel=mouseLRel0;
    }
    bool rDown=ImGui::IsMouseDown(ImGuiMouseButton_Right)&&onImage;
    bool rClick=ImGui::IsMouseClicked(ImGuiMouseButton_Right)&&onImage;
    bool rRel=ImGui::IsMouseReleased(ImGuiMouseButton_Right);
    bool ctrl=ImGui::GetIO().KeyCtrl;

    ImDrawList*dl=ImGui::GetForegroundDrawList();
    int ix=(int)cx,iy=(int)cy;

    // 编辑器曲线关联: overlay曲线 ↔ curve图层
    // 一个curve图层可包含多条曲线(union), overlay曲线按所有可见curve图层的顺序展开
    // curve图层拥有自己的锚点数据(curveAnchors: vector<vector<CurvePt>>), 从锚点生成mask(并集)
    // 性能优化: mask只在锚点变化时重新生成, 选区只在mask变化时重建
    {
        // s_lastTotalCurves 和 s_curveMaskDirty 已在文件作用域声明
        
        // 统计当前curve图层
        std::vector<Layer*> curveLayers;
        for(auto&lyr:ctx.layers){
            if(lyr&&lyr->isCurveLayer)curveLayers.push_back(lyr.get());
        }
        
        // overlay显示 = 有任何可见curve图层 (或无curve图层时允许新建)
        bool anyVis=false;
        for(auto*cl:curveLayers) if(cl->visible){anyVis=true;break;}
        // 无curve图层时保持overlay可见, 允许右键绘制新曲线
        g_overlay.visible=anyVis||curveLayers.empty();
        
        // 计算所有可见curve图层中的总曲线数
        int visCurveTotal=0;
        for(auto*cl:curveLayers){
            if(cl->visible)visCurveTotal+=(int)cl->curveAnchors.size();
        }
        
        int curCount=(int)g_overlay.currentCurves().size();
        auto&curves=g_overlay.currentCurves();
        
        // undo/redo恢复后: 跳过一帧的curve-layer sync, 仅更新计数, 但标记mask需要重建
        if(isHistoryJustRestored()){
            s_lastTotalCurves=visCurveTotal;
            s_curveMaskDirty=true;
        }
        // 曲线增加: overlay中新增了曲线 → 创建新curve图层(每条overlay曲线→一个新图层)
        else if(curCount>s_lastTotalCurves&&!g_overlay.isDrawing){
            int savedIdx=ctx.activeLayerIdx;
            for(int ci=s_lastTotalCurves;ci<curCount;ci++){
                if(curves[ci].anchors.size()<3)continue;
                Layer* nL=ctx.addLayer(std::string(_("线框"))+std::to_string(ci+1));
                nL->isCurveLayer=true;
                nL->initEraseMask();
                // 保存锚点到图层: 单条曲线
                nL->curveAnchors.clear();
                std::vector<Layer::CurvePt> singleCurve;
                for(const auto&a:curves[ci].anchors){
                    singleCurve.push_back({a.x,a.y});
                }
                nL->curveAnchors.push_back(std::move(singleCurve));
            }
            ctx.activeLayerIdx=savedIdx;
            // 曲线创建后: 自动合并只合并同类curve图层(无CPU像素合成开销)
            pushHistorySnapshot();
            s_autoMergeDirty=true;
            // 更新统计
            curveLayers.clear();
            for(auto&lyr:ctx.layers){
                if(lyr&&lyr->isCurveLayer)curveLayers.push_back(lyr.get());
            }
            visCurveTotal=0;
            for(auto*cl:curveLayers){
                if(cl->visible)visCurveTotal+=(int)cl->curveAnchors.size();
            }
            s_curveMaskDirty=true; // 新曲线 → mask需要重建
        }
        
        // 曲线数量减少(overlay删除了曲线): 删除对应数量的curve图层
        // 策略: 从最顶部的curve图层开始删除, 直到总数匹配
        if(curCount<s_lastTotalCurves&&!isHistoryJustRestored()){
            int toRemove=s_lastTotalCurves-curCount;
            for(int ri=(int)ctx.layers.size()-1;ri>=1&&toRemove>0;ri--){
                if(ctx.layers[ri]&&ctx.layers[ri]->isCurveLayer){
                    // 删除此层的曲线: 如果只有一条曲线, 删图层; 否则删最后一条曲线
                    if(ctx.layers[ri]->curveAnchors.size()<=1){
                        bool wasVisible=ctx.layers[ri]->visible;
                        ctx.layers.erase(ctx.layers.begin()+ri);
                        if(ctx.activeLayerIdx>=ri)ctx.activeLayerIdx--;
                        if(wasVisible)toRemove--;
                    } else {
                        ctx.layers[ri]->curveAnchors.pop_back();
                        if(ctx.layers[ri]->visible)toRemove--;
                    }
                }
            }
            ctx.markDirty();
            // 更新统计
            curveLayers.clear();
            for(auto&lyr:ctx.layers){
                if(lyr&&lyr->isCurveLayer)curveLayers.push_back(lyr.get());
            }
            visCurveTotal=0;
            for(auto*cl:curveLayers){
                if(cl->visible)visCurveTotal+=(int)cl->curveAnchors.size();
            }
            s_curveMaskDirty=true; // 曲线删除 → mask需要重建
        }

        // 每帧: 同步overlay曲线→curve图层锚点(检测用户拖拽编辑)
        // overlay曲线与图层曲线的映射: 按可见图层顺序展开
        if(!g_overlay.isDrawing){
            int overlayIdx=0;
            for(auto*cl:curveLayers){
                if(!cl->visible)continue;
                for(int ci=0;ci<(int)cl->curveAnchors.size()&&overlayIdx<curCount;ci++,overlayIdx++){
                    const auto&overlayCurve=curves[overlayIdx];
                    auto&layerCurve=cl->curveAnchors[ci];
                    if(overlayCurve.anchors.size()<3)continue;
                    // 检测锚点变化
                    bool changed=(int)layerCurve.size()!=(int)overlayCurve.anchors.size();
                    if(!changed){
                        for(int ai=0;ai<(int)overlayCurve.anchors.size();ai++){
                            if(std::abs(layerCurve[ai].x-overlayCurve.anchors[ai].x)>0.0001f||
                               std::abs(layerCurve[ai].y-overlayCurve.anchors[ai].y)>0.0001f){
                                changed=true;break;
                            }
                        }
                    }
                    if(changed){
                        layerCurve.clear();
                        for(const auto&a:overlayCurve.anchors)layerCurve.push_back({a.x,a.y});
                        s_curveMaskDirty=true; // 锚点变化 → mask需要重建
                    }
                }
            }
        }
        
        // 只在mask脏时才重新生成 (性能关键: selectLasso是逐像素O(W*H))
        if(s_curveMaskDirty&&!g_overlay.isDrawing){
            s_curveMaskDirty=false;
            
            // 1. 从curve图层锚点重新生成mask (并集: 同一图层内所有曲线取OR)
            for(auto*cl:curveLayers){
                if(!cl->visible)continue;
                if(cl->eraseMask.size()!=(size_t)ctx.canvasW*ctx.canvasH){
                    cl->initEraseMask();
                }
                // 先清零mask
                std::fill(cl->eraseMask.begin(),cl->eraseMask.end(),0);
                // 对每条曲线生成mask并取并集
                for(const auto&curvePts:cl->curveAnchors){
                    if(curvePts.size()<3)continue;
                    // 构建ImVec2锚点用于sampleClosedCurve
                    std::vector<ImVec2> anchors;
                    anchors.reserve(curvePts.size());
                    for(const auto&pt:curvePts)anchors.push_back({pt.x,pt.y});
                    std::vector<ImVec2> sampled=sampleClosedCurve(anchors,8);
                    std::vector<float> flat;
                    flat.reserve(sampled.size()*2);
                    for(const auto&pt:sampled){
                        flat.push_back(pt.x*ctx.canvasW);
                        flat.push_back(pt.y*ctx.canvasH);
                    }
                    Selection tmp;
                    selectLasso(tmp,ctx.canvasW,ctx.canvasH,flat,ctx.selectionFeather);
                    if(tmp.hasSelection()){
                        // 并集: 取最大值
                        for(size_t si=0;si<(size_t)ctx.canvasW*ctx.canvasH;si++){
                            cl->eraseMask[si]=(uint8_t)std::max(cl->eraseMask[si],tmp.mask[si]);
                        }
                    }
                }
                cl->texDirty=true;
                cl->maskTexDirty=true;  // GPU erase blend需要新mask纹理
                cl->invalidateMaskDirtyRect(); // 全量上传(非局部)
            }

            // 2. 重建编辑选区 = 所有可见curve图层的mask并集
            ctx.selection.reset(ctx.canvasW,ctx.canvasH);
            bool anySel=false;
            for(auto*cl:curveLayers){
                if(!cl->visible||!cl->hasEraseMask())continue;
                for(int si=0;si<ctx.canvasW*ctx.canvasH;si++){
                    ctx.selection.mask[si]=std::max(ctx.selection.mask[si],cl->eraseMask[si]);
                    if(cl->eraseMask[si]>0)anySel=true;
                }
            }
            ctx.selection.isEmpty=!anySel;
            ++ctx.selection.version; // GPU选区纹理需要更新
        }
        
        if(curCount==0&&curveLayers.empty()){
            if(ctx.selection.hasSelection())ctx.selection.clear();
        }
        s_lastTotalCurves=visCurveTotal;
    }

    // Ctrl+右键 = 矩形选区 (编辑器自己的功能)
    // 右键单击画布: 临时使用 s_rightClickTool 的功能
    // 当s_rightClickTool=Curve时, input_handler的右键绘制曲线机制自然生效
    static Tool s_rmbPrevTool=Tool::None;
    static bool s_rmbActive=false;
    if(rClick&&onImage&&!ctrl&&!s_rmbActive){
        s_rmbPrevTool=ctx.currentTool;
        s_rmbActive=true;
        if(s_rightClickTool!=ctx.currentTool&&s_rightClickTool!=Tool::Curve){
            // 非Curve工具: 临时切换 (Curve由input_handler处理, 不需切换)
            ctx.currentTool=s_rightClickTool;
            editorResetInteractionState();
        }
    }
    if(rRel&&s_rmbActive){
        s_rmbActive=false;
        if(s_rmbPrevTool!=Tool::None&&s_rightClickTool!=Tool::Curve&&ctx.currentTool!=s_rmbPrevTool){
            ctx.currentTool=s_rmbPrevTool;
            editorResetInteractionState();
        }
    }
    if(rClick&&onImage&&ctrl){s_rmbDrag=true;s_rmbSx=cx;s_rmbSy=cy;s_rmbMoved=false;}
    if(rDown&&s_rmbDrag&&ctrl){
        float ddx=cx-s_rmbSx,ddy=cy-s_rmbSy;
        if(ddx*ddx+ddy*ddy>25)s_rmbMoved=true;
        if(s_rmbMoved) selectRect(ctx.selection,ctx.canvasW,ctx.canvasH,(int)s_rmbSx,(int)s_rmbSy,(int)cx,(int)cy,ctx.selectionFeather);
    }
    if(rRel&&s_rmbDrag&&ctrl){
        s_rmbDrag=false;
        if(s_rmbMoved&&ctx.selection.hasSelection())pushHistorySnapshot();
    }
    // 右键单击(非拖动)=弹菜单/取色
    if(rRel&&!s_rmbDrag&&!ctrl&&!s_rmbMoved){
        // 仅在未拖动时弹出
        if(!g_overlay.isDrawing&&ctx.currentTool!=Tool::Eyedropper&&onImage){
            // 右键菜单由input_handler触发,这里不重复
        }
    }
    if(s_rmbDrag&&ctrl)return; // Ctrl矩形选区时阻塞其他工具

    // 贝塞尔曲线控制点拖拽中: 阻塞所有编辑工具，避免画笔/橡皮/取色/填充等误触发
    if(g_overlay.isDraggingPoint||g_overlay.isDraggingCurve) {
        // 仅处理释放逻辑
        if(lRel){
            s_paint.painting=false; s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
            s_sel.sel=false;
            s_grad.drag=false;
            // 控制点拖拽结束: 记录到统一历史(同时快照图层+曲线)
            pushHistorySnapshot();
        }
        return;
    }

    // 左键点击在贝塞尔控制点上时: 也阻塞编辑工具 (让input_handler接管控制点拖拽)
    bool onBezierAnchor=false;
    if(g_overlay.visible&&lDown) {
        float dispW=v.baseW*v.scale, dispH=v.baseH*v.scale;
        float ccx=v.screenW*0.5f+v.offsetX, ccy=v.screenH*0.5f+v.offsetY;
        int ci,ai;
        if(findNearestAnchor(mx,my,ccx,ccy,dispW,dispH,(float)v.rotation,g_config.bezierHandleRadius,ci,ai))
            onBezierAnchor=true;
    }
    if(onBezierAnchor) {
        if(lRel){s_paint.painting=false;s_paint.gpuActive=false;s_paint.gpuLayer=nullptr;s_sel.sel=false;s_grad.drag=false;}
        return;
    }

    switch(ctx.currentTool){
    case Tool::Brush:{
        bool eraser=ctrl;
        // flow控制每dab透明度上限和间距, opacity控制整体最大不透明度
        float paintOpacity=ctx.brush.opacity;
        float radius=ctx.brush.size*0.5f;
        int brushShape=(int)ctx.brush.shape;
        if(lDown&&inCanvas){
            render::TexHandle selTex = getSelectionTexture();
            if(!s_paint.painting){
                // 笔画开始
                s_paint.painting=true; s_paint.lx=cx; s_paint.ly=cy;
                Layer* el = eraser ? ensureMaskLayer() : ensureEditLayer();
                s_paint.gpuActive=true; s_paint.gpuLayer=el;
                s_paint.gpuErase=eraser; s_paint.gpuLX=cx; s_paint.gpuLY=cy;
                s_remDist = 0.f; // 重置dab残留距离
                uint8_t ec[4]={0,0,0,0};
                gpuPaintSegment(el, cx, cy, cx, cy, radius, ctx.brush.hardness, paintOpacity,
                                eraser?ec:ctx.brush.color, eraser, ctx.brush.flow, brushShape, selTex);
            } else if(s_paint.gpuActive) {
                Layer* el = s_paint.gpuLayer;
                if(!el) el = eraser ? ensureMaskLayer() : ensureEditLayer();
                uint8_t ec[4]={0,0,0,0};
                gpuPaintSegment(el, s_paint.gpuLX, s_paint.gpuLY, cx, cy, radius,
                                ctx.brush.hardness, paintOpacity,
                                eraser?ec:ctx.brush.color, eraser, ctx.brush.flow, brushShape, selTex);
                s_paint.gpuLX=cx; s_paint.gpuLY=cy;
                s_paint.lx=cx; s_paint.ly=cy;
            }
        }
        // 笔画结束: 回读GPU数据, 提交历史
        if(lRel&&s_paint.painting){
            s_paint.painting=false;
            if(s_paint.gpuActive&&s_paint.gpuLayer){
                gpuPaintEnd(s_paint.gpuLayer, s_paint.gpuErase);
            }
            s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
            pushHistorySnapshot();
            s_autoMergeDirty=true;
        }
        break;}
    case Tool::Eraser:{
        float radius=ctx.brush.size*0.5f;
        float paintOpacity=ctx.brush.opacity;
        int brushShape=(int)ctx.brush.shape;
        if(lDown&&inCanvas){
            render::TexHandle selTex = getSelectionTexture();
            if(!s_paint.painting){
                s_paint.painting=true; s_paint.lx=cx; s_paint.ly=cy;
                Layer* el=ensureMaskLayer();
                s_paint.gpuActive=true; s_paint.gpuLayer=el;
                s_paint.gpuErase=true; s_paint.gpuLX=cx; s_paint.gpuLY=cy;
                s_remDist = 0.f;
                uint8_t ec[4]={0,0,0,0};
                gpuPaintSegment(el, cx, cy, cx, cy, radius, ctx.brush.hardness, paintOpacity, ec, true, ctx.brush.flow, brushShape, selTex);
            } else if(s_paint.gpuActive) {
                Layer* el=s_paint.gpuLayer;
                if(!el||!el->isMaskLayer){
                    el=ensureMaskLayer();
                    s_paint.gpuLayer=el;
                }
                uint8_t ec[4]={0,0,0,0};
                gpuPaintSegment(el, s_paint.gpuLX, s_paint.gpuLY, cx, cy, radius,
                                ctx.brush.hardness, paintOpacity, ec, true, ctx.brush.flow, brushShape, selTex);
                s_paint.gpuLX=cx; s_paint.gpuLY=cy;
                s_paint.lx=cx; s_paint.ly=cy;
            }
        }
        if(lRel&&s_paint.painting){
            s_paint.painting=false;
            if(s_paint.gpuActive&&s_paint.gpuLayer){
                gpuPaintEnd(s_paint.gpuLayer, true);
            }
            s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
            pushHistorySnapshot();
            s_autoMergeDirty=true;
        }
        break;}
    case Tool::Fill:
        if(lClick&&inCanvas){
            Layer*el=ensureEditLayer();
            floodFill(el,ix,iy,ctx.brush.color,ctx.fillParams.tolerance,ctx.fillParams.contiguous,sp);
            el->texDirty=true;ctx.markDirty();pushHistorySnapshot();s_autoMergeDirty=true;
        }
        break;
    case Tool::Gradient:
        if(lClick&&inCanvas){s_grad.drag=true;s_grad.sx=cx;s_grad.sy=cy;}
        if(lRel&&s_grad.drag){
            s_grad.drag=false;Layer*el=ensureEditLayer();
            float ex2,ey2;screenToCanvas(ImGui::GetIO().MousePos.x,ImGui::GetIO().MousePos.y,ex2,ey2);
            drawGradient(el,s_grad.sx,s_grad.sy,ex2,ey2,ctx.brush.color,ctx.gradient.c2,ctx.gradient.type,sp);
            el->texDirty=true;ctx.markDirty();pushHistorySnapshot();s_autoMergeDirty=true;
        }
        break;
    case Tool::Eyedropper:{
        // 局部像素采样: 从各图层直接计算单个像素的合成颜色, 避免全量compositeLayers
        // 对鼠标周围5x5区域逐像素采样, 仅需 25 * numLayers 次像素查找
        bool rClickEd=ImGui::IsMouseClicked(ImGuiMouseButton_Right)&&onImage;
        // 辅助lambda: 从所有可见图层采样单个像素的合成结果
        auto samplePixel=[&](int px,int py,uint8_t out[4]){
            out[0]=out[1]=out[2]=out[3]=0;
            for(auto&lyr:ctx.layers){
                if(!lyr||!lyr->visible||lyr->opacity<=0.f)continue;
                if(lyr->isCurveLayer)continue; // curve图层不参与显示合成
                // mask图层: 擦除已合成内容
                if(lyr->isMaskLayer){
                    if(!lyr->hasEraseMask())continue;
                    int ox=(int)lyr->offsetX,oy=(int)lyr->offsetY;
                    int lx=px-ox,ly=py-oy;
                    if(lx<0||lx>=lyr->w||ly<0||ly>=lyr->h)continue;
                    float eraseStrength=(lyr->eraseMask[(size_t)ly*lyr->w+lx]/255.f)*lyr->opacity;
                    if(eraseStrength>0.001f){
                        float f=1.f-eraseStrength;
                        out[0]=(uint8_t)std::clamp(out[0]*f,0.f,255.f);
                        out[1]=(uint8_t)std::clamp(out[1]*f,0.f,255.f);
                        out[2]=(uint8_t)std::clamp(out[2]*f,0.f,255.f);
                        out[3]=(uint8_t)std::clamp(out[3]*f,0.f,255.f);
                    }
                    continue;
                }
                // 普通图层: alpha混合
                int ox=(int)lyr->offsetX,oy=(int)lyr->offsetY;
                int lx=px-ox,ly=py-oy;
                if(lx<0||lx>=lyr->w||ly<0||ly>=lyr->h)continue;
                const uint8_t*src=lyr->rowPtr(ly)+lx*4;
                float sa=(src[3]/255.f)*lyr->opacity;
                if(lyr->hasEraseMask()){
                    uint8_t em=lyr->eraseMask[(size_t)ly*lyr->w+lx];
                    if(em>0)sa*=(1.f-em/255.f);
                }
                if(sa<=0.f)continue;
                float da=out[3]/255.f;
                float outA=sa+da*(1.f-sa);
                if(outA<1e-6f)continue;
                float invOutA=1.f/outA;
                for(int c=0;c<3;c++){
                    float s=src[c]/255.f,d=out[c]/255.f;
                    out[c]=(uint8_t)std::clamp((s*sa+d*da*(1.f-sa))*invOutA*255.f,0.f,255.f);
                }
                out[3]=(uint8_t)std::clamp(outA*255.f,0.f,255.f);
            }
        };
        if(lClick&&inCanvas){
            uint8_t rgba[4]; samplePixel(ix,iy,rgba);
            memcpy(ctx.brush.color,rgba,4); // 左键=前景色
        }
        if(rClickEd&&inCanvas){
            uint8_t rgba[4]; samplePixel(ix,iy,rgba);
            memcpy(ctx.gradient.c2,rgba,4); // 右键=背景色
        }
        // 放大镜光标: 隐藏鼠标，在光标位置显示5x5像素放大窗口
        if(onImage&&inCanvas){
            float zoomBoxSize=60.f; // 放大窗口屏幕尺寸
            float zoom=zoomBoxSize/5.f; // 5x5像素放大到60px
            ImVec2 boxTL={mx+16,my+16}; // 放大窗口在鼠标右下方
            // 如果超出屏幕右/下边，放到左/上方
            if(boxTL.x+zoomBoxSize>v.screenW)boxTL.x=mx-zoomBoxSize-16;
            if(boxTL.y+zoomBoxSize>v.screenH)boxTL.y=my-zoomBoxSize-16;
            dl->AddRectFilled(boxTL,{boxTL.x+zoomBoxSize,boxTL.y+zoomBoxSize},IM_COL32(20,20,30,230));
            dl->AddRect(boxTL,{boxTL.x+zoomBoxSize,boxTL.y+zoomBoxSize},IM_COL32(200,200,210,255),0,0,2.f);
            // 画5x5像素，每个放大zoom倍 (局部采样, 无需全量合成)
            for(int dy=-2;dy<=2;dy++){
                for(int dx=-2;dx<=2;dx++){
                    int px=ix+dx,py=iy+dy;
                    uint8_t rgba[4]={0,0,0,255};
                    if(px>=0&&px<ctx.canvasW&&py>=0&&py<ctx.canvasH){
                        samplePixel(px,py,rgba);
                    }
                    ImU32 pc=IM_COL32(rgba[0],rgba[1],rgba[2],255);
                    float cellX=boxTL.x+(dx+2)*zoom,cellY=boxTL.y+(dy+2)*zoom;
                    dl->AddRectFilled({cellX,cellY},{cellX+zoom,cellY+zoom},pc);
                }
            }
            // 中心像素反色边框 (1像素宽)
            uint8_t cp[4]={0,0,0,255};
            samplePixel(ix,iy,cp);
            ImU32 invCol=IM_COL32(255-cp[0],255-cp[1],255-cp[2],255);
            float cX=boxTL.x+2*zoom,cY=boxTL.y+2*zoom;
            dl->AddRect({cX,cY},{cX+zoom,cY+zoom},invCol,0,0,1.f);
        }
        break;}
    case Tool::SelectRect:
        if(lClick&&!s_sel.sel){s_sel.sel=true;s_sel.sx=cx;s_sel.sy=cy;}
        if(lDown&&s_sel.sel){s_sel.cx=cx;s_sel.cy=cy;selectRect(ctx.selection,ctx.canvasW,ctx.canvasH,(int)s_sel.sx,(int)s_sel.sy,(int)s_sel.cx,(int)s_sel.cy,ctx.selectionFeather);}
        break;
    case Tool::SelectEllipse:
        if(lClick&&!s_sel.sel){s_sel.sel=true;s_sel.sx=cx;s_sel.sy=cy;}
        if(lDown&&s_sel.sel){s_sel.cx=cx;s_sel.cy=cy;float tcx=(s_sel.sx+s_sel.cx)*0.5f,tcy=(s_sel.sy+s_sel.cy)*0.5f,rx=std::abs(s_sel.cx-s_sel.sx)*0.5f,ry=std::abs(s_sel.cy-s_sel.sy)*0.5f;selectEllipse(ctx.selection,ctx.canvasW,ctx.canvasH,(int)tcx,(int)tcy,rx,ry,ctx.selectionFeather);}
        break;
    case Tool::SelectLasso:
        if(lClick&&!s_sel.sel){s_sel.sel=true;s_sel.lasso.clear();s_sel.lasso.push_back(cx);s_sel.lasso.push_back(cy);}
        if(lDown&&s_sel.sel){float lx3=s_sel.lasso[s_sel.lasso.size()-2],ly3=s_sel.lasso[s_sel.lasso.size()-1];if((cx-lx3)*(cx-lx3)+(cy-ly3)*(cy-ly3)>16){s_sel.lasso.push_back(cx);s_sel.lasso.push_back(cy);}}
        break;
    case Tool::SelectMagic:
        if(lClick&&inCanvas){
            // 魔术棒在所有可见图层合成的像素上操作(而非单个图层)
            // 修复: 之前使用activeLayer, 当活动层为空透明层时无法选中任何区域
            selectMagicWandComposite(ctx.selection,ctx.layers,ctx.canvasW,ctx.canvasH,ix,iy,
                ctx.magicWand.tolerance,ctx.magicWand.contiguous,ctx.magicWand.feather);
            // 从选区自动生成贝塞尔曲线
            if(ctx.selection.hasSelection()){
                auto contourList=magicWandToAnchors(ctx.selection,ctx.canvasW,ctx.canvasH);
                for(auto&anchors:contourList){
                    if(anchors.size()<3)continue;
                    // 添加到overlay曲线系统 (pair<float,float> → ImVec2)
                    BezierCurve bc;
                    bc.anchors.reserve(anchors.size());
                    for(const auto&[px,py]:anchors)
                        bc.anchors.push_back(ImVec2(px,py));
                    g_overlay.currentCurves().push_back(std::move(bc));
                }
                if(!contourList.empty()){
                    g_overlay.resetInteraction();
                    s_curveMaskDirty=true;
                    pushHistorySnapshot();
                }
            }
        }
        break;
    case Tool::Text:
        if(lClick&&inCanvas&&s_text.placing&&!ctx.textParams.text.empty()){
            Layer*el=ensureEditLayer();
            renderTextToLayer(el,cx,cy,ctx.textParams.text,ctx.textParams.fontSize,ctx.textParams.color,sp);
            s_text.placing=false;pushHistorySnapshot();s_autoMergeDirty=true;
        }
        break;
    case Tool::Move:
        // 移动工具: 左键拖动移动选中图层, 滚轮缩放图层(在滚轮处理中)
        // lDown已包含dragTrack(按下在图片上后, 移出图片仍继续追踪), 不再额外检查onImage
        if(lDown){
            if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;}
            else{
                float dx=cx-s_paint.lx,dy=cy-s_paint.ly;s_paint.lx=cx;s_paint.ly=cy;
                // 移动选中图层
                if(l){l->offsetX+=dx;l->offsetY+=dy;}
                // Ctrl按下时: 同时移动所有可见的线框(curve)图层
                // 非Ctrl时: 仅移动选中图层
                if(ctrl){
                    for(auto&lyr:ctx.layers){
                        if(lyr&&lyr.get()!=l&&lyr->isCurveLayer&&lyr->visible){
                            lyr->offsetX+=dx;lyr->offsetY+=dy;
                        }
                    }
                }
                ctx.markDirty();
            }
        }
        break;
    case Tool::Hand:
        // 左键拖动 = 平移视图 (操作 g_viewer 的 offset)
        // 采用非编辑模式的绝对delta机制: 记录按下时的offset和鼠标位置, 每帧 offset = dragOff + delta
        // 绝对delta不依赖逐帧MouseDelta, 即使丢帧/鼠标移出图片也不会跳变或中断
        if(lDown){
            auto&v=g_viewer;
            if(!s_paint.painting){
                s_paint.painting=true;
                s_paint.lx=mx; s_paint.ly=my;
                s_paint.offX=v.offsetX; s_paint.offY=v.offsetY;
            } else {
                v.offsetX=s_paint.offX+(mx-s_paint.lx);
                v.offsetY=s_paint.offY+(my-s_paint.ly);
                v.targetOffsetX=v.offsetX; v.targetOffsetY=v.offsetY;
            }
        }
        break;
    case Tool::Curve:{
        // 线框工具: 左键拖动绘制贝塞尔曲线(同右键绘制功能)
        // 使用overlay的isDrawing机制, 与input_handler的右键绘制共用代码
        if(lClick&&onImage&&g_overlay.visible&&!onBezierAnchor){
            g_overlay.isDrawing=true;
            g_overlay.drawPoints.clear();
            g_overlay.drawPoints.push_back(ImVec2((float)mx,(float)my));
            g_viewer.needsUpdate=true;
        }
        if(lDown&&g_overlay.isDrawing&&!onBezierAnchor){
            g_overlay.drawPoints.push_back(ImVec2((float)mx,(float)my));
            g_viewer.needsUpdate=true;
        }
        break;}
    case Tool::None:
        // 非编辑状态: 左键拖动选中图层 (同Move工具)
        // lDown已包含dragTrack, 不再额外检查onImage
        if(lDown){
            if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;}
            else{
                float dx=cx-s_paint.lx,dy=cy-s_paint.ly;s_paint.lx=cx;s_paint.ly=cy;
                if(l){l->offsetX+=dx;l->offsetY+=dy;}
                ctx.markDirty();
            }
        }
        break;
    default:break;
    }

    // 鼠标释放处理 (面板外/图片区域内的正常释放)
    // 面板内释放已在函数开头处理(直接清除状态, 不提交快照)
    // 注意: Brush/Eraser的lRel已在switch内部处理(gpuPaintFinish+pushHistory)
    // 自动合并已移除: mergeAllExceptBase会触发CPU全像素合成导致卡死
    if(lRel&&s_paint.gpuActive){
        s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
    }
    if(lRel&&s_paint.painting&&(ctx.currentTool==Tool::Move||ctx.currentTool==Tool::None)){
        s_paint.painting=false;
        pushHistorySnapshot(); // 移动操作记录历史,但不自动合并
    }
    if(lRel&&s_paint.painting&&ctx.currentTool==Tool::Hand){s_paint.painting=false;s_paint.gpuActive=false;s_paint.gpuLayer=nullptr;}
    // Curve工具释放: 将手绘点转为贝塞尔曲线 (同input_handler右键绘制逻辑)
    if(lRel&&g_overlay.isDrawing&&ctx.currentTool==Tool::Curve){
        if(g_overlay.drawPoints.size()>=5){
            auto&v=g_viewer;
            float dispW=v.baseW*v.scale,dispH=v.baseH*v.scale;
            float ocx=v.screenW*0.5f+v.offsetX,ocy=v.screenH*0.5f+v.offsetY;
            auto screenToNorm=[&](const ImVec2&sp)->ImVec2{
                float dx=(sp.x-ocx)/(dispW*0.5f),dy=(sp.y-ocy)/(dispH*0.5f);
                float rotRad=(float)v.rotation*3.14159265f/180.f;
                return{dx*cosf(rotRad)+dy*sinf(rotRad),-dx*sinf(rotRad)+dy*cosf(rotRad)};
            };
            std::vector<ImVec2> normPoints;
            normPoints.reserve(g_overlay.drawPoints.size());
            for(const auto&sp:g_overlay.drawPoints) normPoints.push_back(screenToNorm(sp));
            if(g_overlay.addCurveFromFreehand(normPoints,g_config.bezierControlPoints))
                g_viewer.showToast(_("已添加曲线"));
        }
        g_overlay.isDrawing=false;
        g_overlay.drawPoints.clear();
        g_viewer.needsUpdate=true;
    }
    if(lRel&&s_sel.sel&&ctx.currentTool==Tool::SelectLasso){if(s_sel.lasso.size()>=6)selectLasso(ctx.selection,ctx.canvasW,ctx.canvasH,s_sel.lasso,ctx.selectionFeather);s_sel.sel=false;s_sel.lasso.clear();}
    if(lRel&&s_sel.sel&&ctx.currentTool!=Tool::SelectLasso){s_sel.sel=false;if(ctx.selection.hasSelection())pushHistorySnapshot();}

    if(onImage&&(ctx.currentTool==Tool::Brush||ctx.currentTool==Tool::Eraser)){
        float cursorR=ctx.brush.size*0.5f*g_viewer.scale;
        ImU32 cursorCol=ctx.currentTool==Tool::Eraser?IM_COL32(255,100,100,200):IM_COL32(255,255,255,200);
        int shape=(int)ctx.brush.shape;
        // 光标轮廓与paintDot的brushShapeStrength精确一致
        switch(shape){
        case 0: // 圆形
            dl->AddCircle({mx,my},cursorR,cursorCol,32,1.5f);
            break;
        case 1: // 方形: max(|dx|,|dy|)<=r
            dl->AddRect({mx-cursorR,my-cursorR},{mx+cursorR,my+cursorR},cursorCol,0,0,1.5f);
            break;
        case 2: { // 斜条: 45度窄矩形 (水平翻转), 与GPU shader一致
            // 旋转45度的矩形: 宽=cursorR*1.4*2, 高=cursorR*0.5*2
            float hw=cursorR*1.4f, hh=cursorR*0.5f;
            float c45=0.7071f, s45=0.7071f;
            // 矩形4个角(局部坐标), 旋转到屏幕坐标
            ImVec2 corners[4]={{-hw,-hh},{hw,-hh},{hw,hh},{-hw,hh}};
            dl->PathClear();
            for(int i=0;i<4;i++){
                // 水平翻转: x取负
                float lx=-corners[i].x, ly=corners[i].y;
                float rx2=lx*c45+ly*s45, ry2=-lx*s45+ly*c45;
                dl->PathLineTo({mx+rx2,my+ry2});
            }
            dl->PathStroke(cursorCol,ImDrawFlags_Closed,1.5f);
            break;}
        case 3: // 粉笔: 圆形外框(粉笔区域=圆, 边缘随机扰动但不影响光标轮廓)
            dl->AddCircle({mx,my},cursorR,cursorCol,32,1.5f);
            break;
        case 4: // 喷枪: 圆形外框(散点半径=r)
            dl->AddCircle({mx,my},cursorR,cursorCol,32,1.5f);
            break;
        case 5: { // 星形: 5角星轮廓 r*(0.5+0.5*cos(5*ang))
            dl->PathClear();
            int N=60;
            for(int i=0;i<=N;i++){
                float a=i*2.f*3.14159265f/N;
                float sr=cursorR*(0.5f+0.5f*cosf(a*5.f));
                dl->PathLineTo({mx+cosf(a)*sr,my+sinf(a)*sr});
            }
            dl->PathStroke(cursorCol,ImDrawFlags_Closed,1.5f);
            break;}
        case 6: // 纹理: 圆形外框(蜂窝纹理不影响光标形状)
            dl->AddCircle({mx,my},cursorR,cursorCol,32,1.5f);
            break;
        case 7: // 扁平: 水平宽矩形 (fy=dy/(r*0.5), 水平全宽=r)
            dl->AddRect({mx-cursorR,my-cursorR*0.5f},{mx+cursorR,my+cursorR*0.5f},cursorCol,0,0,1.5f);
            break;
        }
    }
}
// ============================================================================
// 内联面板: 调光调色/滤镜/画布/AI (嵌入工具面板，非独立窗口)
// 在renderLeftPanel内调用，使用当前ImGui上下文

// ============================================================================
// 系统剪贴板: 支持透明通道的复制/粘贴
// 使用CF_DIBV5 (32位BGRA, 支持alpha通道)
// ============================================================================
#ifdef _WIN32
static void copyToSystemClipboard(const uint8_t* rgba, int w, int h) {
    if (!OpenClipboard(nullptr)) return;
    EmptyClipboard();
    
    // 使用CF_DIB (32位BGRA, biCompression=BI_RGB)
    // 32位DIB中第4字节为alpha, 大多数应用支持
    size_t pixelDataSize = (size_t)w * h * 4;
    size_t headerSize = sizeof(BITMAPINFOHEADER);
    size_t totalSize = headerSize + pixelDataSize;
    
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, totalSize);
    if (!hMem) { CloseClipboard(); return; }
    
    uint8_t* pMem = (uint8_t*)GlobalLock(hMem);
    if (!pMem) { GlobalFree(hMem); CloseClipboard(); return; }
    
    BITMAPINFOHEADER* bih = (BITMAPINFOHEADER*)pMem;
    bih->biSize = sizeof(BITMAPINFOHEADER);
    bih->biWidth = w;
    bih->biHeight = -h; // 自上而下
    bih->biPlanes = 1;
    bih->biBitCount = 32;
    bih->biCompression = BI_RGB;
    bih->biSizeImage = (DWORD)pixelDataSize;
    bih->biXPelsPerMeter = 2835; // 72 DPI
    bih->biYPelsPerMeter = 2835;
    bih->biClrUsed = 0;
    bih->biClrImportant = 0;
    
    // RGBA → BGRA (Windows DIB格式)
    uint8_t* pPixels = pMem + headerSize;
    for (int i = 0; i < w * h; i++) {
        pPixels[i*4+0] = rgba[i*4+2]; // B
        pPixels[i*4+1] = rgba[i*4+1]; // G
        pPixels[i*4+2] = rgba[i*4+0]; // R
        pPixels[i*4+3] = rgba[i*4+3]; // A
    }
    
    GlobalUnlock(hMem);
    SetClipboardData(CF_DIB, hMem);
    CloseClipboard();
    // hMem所有权转移给系统, 不需GlobalFree
}

// 从系统剪贴板读取图像(返回RGBA像素, 支持alpha)
static bool decodePngFromMemory(const uint8_t* data, size_t dataSize,
                                 std::vector<uint8_t>& outRgba, int& outW, int& outH) {
    int w = 0, h = 0, comp = 0;
    stbi_uc* pPixels = stbi_load_from_memory(data, (int)dataSize, &w, &h, &comp, 4);
    if (!pPixels || w <= 0 || h <= 0) { if (pPixels) stbi_image_free(pPixels); return false; }
    outRgba.assign(pPixels, pPixels + (size_t)w * h * 4);
    stbi_image_free(pPixels);
    outW = w;
    outH = h;
    return true;
}

static bool pasteFromSystemClipboard(std::vector<uint8_t>& outRgba, int& outW, int& outH) {
    if (!OpenClipboard(nullptr)) return false;

    // 优先尝试读取PNG格式(大多数现代应用通过PNG格式支持透明通道)
    // 很多截图工具/浏览器只写PNG不写32位DIB
    UINT pngFormat = RegisterClipboardFormatA("PNG");
    if (pngFormat && IsClipboardFormatAvailable(pngFormat)) {
        HANDLE hPng = GetClipboardData(pngFormat);
        if (hPng) {
            uint8_t* pPng = (uint8_t*)GlobalLock(hPng);
            SIZE_T pngSize = GlobalSize(hPng);
            if (pPng && pngSize > 0) {
                bool ok = decodePngFromMemory(pPng, pngSize, outRgba, outW, outH);
                GlobalUnlock(hPng);
                CloseClipboard();
                if (ok) return true;
            } else {
                if (pPng) GlobalUnlock(hPng);
            }
        }
    }

    // 回退到CF_DIB
    HANDLE hData = GetClipboardData(CF_DIB);
    if (!hData) { CloseClipboard(); return false; }
    
    uint8_t* pMem = (uint8_t*)GlobalLock(hData);
    if (!pMem) { CloseClipboard(); return false; }
    
    bool result = false;
    BITMAPINFOHEADER* bih = (BITMAPINFOHEADER*)pMem;
    
    if (bih->biBitCount == 32) {
        int w = bih->biWidth;
        int h = (bih->biHeight < 0) ? -bih->biHeight : bih->biHeight;
        bool topDown = (bih->biHeight < 0);
        const uint8_t* src = pMem + sizeof(BITMAPINFOHEADER);
        
        outRgba.resize((size_t)w * h * 4);
        for (int y = 0; y < h; y++) {
            int srcY = topDown ? y : (h - 1 - y);
            for (int x = 0; x < w; x++) {
                const uint8_t* s = src + ((size_t)srcY * w + x) * 4;
                uint8_t* d = outRgba.data() + ((size_t)y * w + x) * 4;
                d[0] = s[2]; // R
                d[1] = s[1]; // G
                d[2] = s[0]; // B
                d[3] = s[3]; // A
            }
        }
        outW = w;
        outH = h;
        result = true;
    } else if (bih->biBitCount == 24) {
        int w = bih->biWidth;
        int h = (bih->biHeight < 0) ? -bih->biHeight : bih->biHeight;
        bool topDown = (bih->biHeight < 0);
        int rowBytes = ((w * 3 + 3) / 4) * 4; // 4字节对齐
        const uint8_t* src = pMem + sizeof(BITMAPINFOHEADER);
        
        outRgba.resize((size_t)w * h * 4);
        for (int y = 0; y < h; y++) {
            int srcY = topDown ? y : (h - 1 - y);
            for (int x = 0; x < w; x++) {
                const uint8_t* s = src + (size_t)srcY * rowBytes + x * 3;
                uint8_t* d = outRgba.data() + ((size_t)y * w + x) * 4;
                d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255;
            }
        }
        outW = w;
        outH = h;
        result = true;
    }
    
    GlobalUnlock(hData);
    CloseClipboard();
    return result;
}
#endif // _WIN32

// ============================================================================
// 键盘快捷键 — 工具切换/退出由keybind系统(input_handler)处理
// 这里只处理编辑器内部数据操作(Ctrl+Z/Y/A/D/C/X/V), 因为需要访问编辑器私有状态
// ============================================================================
static void handleKeys(){
    auto&ctx=editorCtx();ImGuiIO&io=ImGui::GetIO();
    if(io.KeyCtrl){
        // 统一Undo/Redo: undoHistory()/redoHistory()同时恢复图层和曲线
        if(ImGui::IsKeyPressed(ImGuiKey_Z)){
            if(io.KeyShift){redoHistory();}
            else{undoHistory();}
        }
        if(ImGui::IsKeyPressed(ImGuiKey_Y)){redoHistory();}
        if(ImGui::IsKeyPressed(ImGuiKey_A))ctx.selection.selectAll(ctx.canvasW,ctx.canvasH);
        if(ImGui::IsKeyPressed(ImGuiKey_D)){
            ctx.selection.clear();
            if(g_overlay.activeCurveOverride){
                g_overlay.activeCurveOverride->clear();
                g_overlay.resetInteraction();
            }
            for(auto&lyr:ctx.layers){
                if(lyr&&lyr->isCurveLayer){
                    std::fill(lyr->eraseMask.begin(),lyr->eraseMask.end(),0);
                    lyr->texDirty=true;
                }
            }
            ctx.markDirty();
            pushHistorySnapshot();
        }
        // Ctrl+C/X/V: 有选区时操作选区, 无选区时操作曲线
        if(ImGui::IsKeyPressed(ImGuiKey_C)){
            if(ctx.selection.hasSelection()) {
                copySelection(ctx,s_clip);
#ifdef _WIN32
                // 同时复制到系统剪贴板(带透明通道)
                if(s_clip.w>0&&s_clip.h>0&&!s_clip.pixels.empty()){
                    copyToSystemClipboard(s_clip.pixels.data(),s_clip.w,s_clip.h);
                }
#endif
            }
            else if(g_overlay.visible){g_overlay.copyCurves();g_viewer.showToast(_("已复制曲线"));}
        }
        if(ImGui::IsKeyPressed(ImGuiKey_X)){
            if(ctx.selection.hasSelection()){if(cutSelection(ctx,s_clip)){
#ifdef _WIN32
                if(s_clip.w>0&&s_clip.h>0&&!s_clip.pixels.empty()){
                    copyToSystemClipboard(s_clip.pixels.data(),s_clip.w,s_clip.h);
                }
#endif
                pushHistorySnapshot();
            }}
            else if(g_overlay.visible){g_overlay.cutCurves();g_viewer.showToast(_("已剪切曲线"));g_viewer.needsUpdate=true;pushHistorySnapshot();}
        }
        if(ImGui::IsKeyPressed(ImGuiKey_V)){
            bool pastedInternal=false;
            if(s_clip.w>0&&ctx.selection.hasSelection()) {pasteSelection(ctx,s_clip);pastedInternal=true;}
            else if(g_overlay.visible&&!g_overlay.clipboard.empty()){
                // 粘贴曲线到鼠标位置
                auto&v=g_viewer;
                float dispW=v.baseW*v.scale,dispH=v.baseH*v.scale;
                float cx2=v.screenW*0.5f+v.offsetX,cy2=v.screenH*0.5f+v.offsetY;
                ImVec2 mouseNorm=ImVec2((io.MousePos.x-cx2)/(dispW*0.5f),(io.MousePos.y-cy2)/(dispH*0.5f));
                // 考虑旋转
                float rotRad=(float)v.rotation*3.14159265f/180.f;
                float rx=mouseNorm.x*cosf(rotRad)+mouseNorm.y*sinf(rotRad);
                float ry=-mouseNorm.x*sinf(rotRad)+mouseNorm.y*cosf(rotRad);
                if(g_overlay.pasteCurves(ImVec2(rx,ry))){g_viewer.showToast(_("已粘贴曲线"));g_viewer.needsUpdate=true;pushHistorySnapshot();}
                pastedInternal=true;
            }
#ifdef _WIN32
            if(!pastedInternal){
                // 尝试从系统剪贴板粘贴图像(支持透明通道)
                std::vector<uint8_t> clipRgba;
                int clipW=0,clipH=0;
                if(pasteFromSystemClipboard(clipRgba,clipW,clipH)&&clipW>0&&clipH>0){
                    auto&ctx2=editorCtx();
                    auto* l=ctx2.addLayer(_("粘贴(剪贴板)"),clipW,clipH);
                    std::memcpy(l->pixels.data(),clipRgba.data(),clipRgba.size());
                    l->texDirty=true;
                    ctx2.currentTool=Tool::Move;
                    pushHistorySnapshot();
                    s_autoMergeDirty=true;
                    g_viewer.showToast(_("已粘贴剪贴板图像"));
                }
            }
#endif
        }
        if(ImGui::IsKeyPressed(ImGuiKey_I)&&io.KeyShift)invertSelection(ctx.selection);
    }
}

// 棋盘格背景由renderer.cpp在GPU层渲染, 此处无需额外绘制
static void drawCheckerboardBackground(){}

// ============================================================================
// 公开接口: 在renderFrame()内调用
// ============================================================================
// 通知图层结构变化(ora加载/外部修改), 从curve图层重建overlay
void notifyLayersChanged(){
    syncOverlayFromCurveLayers();
}

// 重置编辑器交互状态(工具切换时调用)
// 清除拖拽/绘画/选区等临时状态, 防止上个工具的残留状态干扰新工具
void editorResetInteractionState(){
    s_paint.painting=false; s_paint.gpuActive=false; s_paint.gpuLayer=nullptr;
    s_sel.sel=false; s_sel.lasso.clear();
    s_grad.drag=false;
    s_text.placing=false;
    s_rmbDrag=false; s_rmbMoved=false;
    s_dragActive=false;
    s_remDist=0.f;
    g_overlay.isDrawing=false; g_overlay.drawPoints.clear();
}

void cleanupEditorUIResources(){
    if (s_selTex != render::INVALID_TEX && render::g_backend) {
        render::g_backend->destroyTexture(s_selTex);
        s_selTex = render::INVALID_TEX;
    }
    s_selTexW = 0; s_selTexH = 0; s_selTexVersion = 0;
    cleanupBrushPreviewCache();
    // 清理GPU调光调色临时纹理
    if (s_adjBaseGpuTex != render::INVALID_TEX && render::g_backend) {
        render::g_backend->destroyTexture(s_adjBaseGpuTex);
        s_adjBaseGpuTex = render::INVALID_TEX;
    }
    if (s_adjTempTexA != render::INVALID_TEX && render::g_backend) {
        render::g_backend->destroyTexture(s_adjTempTexA);
        s_adjTempTexA = render::INVALID_TEX;
    }
    if (s_adjTempTexB != render::INVALID_TEX && render::g_backend) {
        render::g_backend->destroyTexture(s_adjTempTexB);
        s_adjTempTexB = render::INVALID_TEX;
    }
    s_adjBaseSnapshot.clear();
    s_adjBaseSnapshotPath.clear();
    s_adjPrevInit = false;
}

void renderEditorPanels(){
    if(!isEditorActive())return;
    if(!ensureEditorInitialized())return;
    auto&ctx=editorCtx();
    if(ctx.canvasW<=0||ctx.layers.empty())return;
    handleKeys();
    editorAutoBackup();
    // 棋盘格背景底色 (在合成图像之下)
    drawCheckerboardBackground();
    // 将编辑器合成纹理显示在图片位置 (覆盖原始图片)
    // 这里通过renderCanvasInteraction处理鼠标操作
    handleCanvasInteraction();
    // 左右面板
    renderLeftPanel();
    renderRightPanel();
    // 面板交换检测
    checkPanelSwap();

    // 颜色选择器 (独立顶层窗口, 不被图片遮挡, 从按钮附近弹出)
    // 点击外部自动关闭 (跳过刚打开前几帧)
    {
        auto&ctx2=editorCtx();
        static int s_pickerOpenFrames=0;
        if(s_fgPickerOpen||s_bgPickerOpen) s_pickerOpenFrames++;
        else s_pickerOpenFrames=0;
        if(ImGui::IsMouseClicked(ImGuiMouseButton_Left)&&(s_fgPickerOpen||s_bgPickerOpen)&&s_pickerOpenFrames>2){
            bool onPicker=false;
            ImGuiContext*g=ImGui::GetCurrentContext();
            for(ImGuiWindow*win:g->Windows){
                if(win->WasActive&&win->Name&&strstr(win->Name,"选择器")){
                    ImVec2 wMin=win->Pos, wMax={win->Pos.x+win->Size.x,win->Pos.y+win->Size.y};
                    if(ImGui::GetIO().MousePos.x>=wMin.x&&ImGui::GetIO().MousePos.x<=wMax.x&&
                       ImGui::GetIO().MousePos.y>=wMin.y&&ImGui::GetIO().MousePos.y<=wMax.y){
                        onPicker=true;break;
                    }
                }
            }
            if(!onPicker){
                auto inPanelRect=[&](PanelSnapState&s)->bool{return s.valid&&ImGui::GetIO().MousePos.x>=s.pos_x&&ImGui::GetIO().MousePos.x<=s.pos_x+s.w&&ImGui::GetIO().MousePos.y>=s.pos_y&&ImGui::GetIO().MousePos.y<=s.pos_y+s.h;};
                if(inPanelRect(s_leftPanel)||inPanelRect(s_rightPanel))onPicker=true;
            }
            if(!onPicker){s_fgPickerOpen=false;s_bgPickerOpen=false;}
        }
        if(s_fgPickerOpen){
            ImGui::SetNextWindowSize(ImVec2(280,340));
            // 从按钮右侧弹出, 超出屏幕则从左侧
            float px=s_fgPickerPos.x+30.f, py=s_fgPickerPos.y;
            if(px+280>g_viewer.screenW)px=s_fgPickerPos.x-280-10.f;
            if(py+340>g_viewer.screenH)py=g_viewer.screenH-340-4.f;
            if(py<4.f)py=4.f;
            ImGui::SetNextWindowPos(ImVec2(px,py));
            if(ImGui::Begin(_("前景色选择器"),&s_fgPickerOpen,ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoResize)){
                ImGui::Text("%s",_("前景色"));ImGui::Separator();
                ImVec4 fgc(ctx2.brush.color[0]/255.f,ctx2.brush.color[1]/255.f,ctx2.brush.color[2]/255.f,ctx2.brush.color[3]/255.f);
                ImGui::ColorPicker4("##fgcp2",(float*)&fgc,ImGuiColorEditFlags_AlphaBar|ImGuiColorEditFlags_DisplayRGB);
                ctx2.brush.color[0]=(uint8_t)(fgc.x*255);ctx2.brush.color[1]=(uint8_t)(fgc.y*255);ctx2.brush.color[2]=(uint8_t)(fgc.z*255);ctx2.brush.color[3]=(uint8_t)(fgc.w*255);
            }
            ImGui::End();
        }
        if(s_bgPickerOpen){
            ImGui::SetNextWindowSize(ImVec2(280,340));
            float px=s_bgPickerPos.x+30.f, py=s_bgPickerPos.y;
            if(px+280>g_viewer.screenW)px=s_bgPickerPos.x-280-10.f;
            if(py+340>g_viewer.screenH)py=g_viewer.screenH-340-4.f;
            if(py<4.f)py=4.f;
            ImGui::SetNextWindowPos(ImVec2(px,py));
            if(ImGui::Begin(_("背景色选择器"),&s_bgPickerOpen,ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoResize)){
                ImGui::Text("%s",_("背景色"));ImGui::Separator();
                ImVec4 bgc(ctx2.gradient.c2[0]/255.f,ctx2.gradient.c2[1]/255.f,ctx2.gradient.c2[2]/255.f,ctx2.gradient.c2[3]/255.f);
                ImGui::ColorPicker4("##bgcp2",(float*)&bgc,ImGuiColorEditFlags_AlphaBar|ImGuiColorEditFlags_DisplayRGB);
                ctx2.gradient.c2[0]=(uint8_t)(bgc.x*255);ctx2.gradient.c2[1]=(uint8_t)(bgc.y*255);ctx2.gradient.c2[2]=(uint8_t)(bgc.z*255);ctx2.gradient.c2[3]=(uint8_t)(bgc.w*255);
            }
            ImGui::End();
        }
    }

    // 退出保存确认对话框 (需要ImGui窗口上下文)
    {
        ImGui::SetNextWindowPos(ImVec2(0,0));
        ImGui::SetNextWindowSize(ImVec2(0,0));
        ImGui::Begin("##EdSaveDlgHost",nullptr,ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoBackground|ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoSavedSettings);
        bool isOpen=s_showSaveDialog;
        if(s_showSaveDialog){
            ImGui::OpenPopup("##SaveDialog");
            s_showSaveDialog=false;
        }
        if(ImGui::BeginPopupModal("##SaveDialog",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
            ImGui::Text("%s",_("图片已修改，是否保存？"));
            ImGui::Separator();
            float bw=80;
            if(ImGui::Button(_("保存"),ImVec2(bw,0))){
                editorSave(false);
                editorCtx().backupDirty=false;
                ImGui::CloseCurrentPopup();
                exitEditor();
            }
            ImGui::SameLine();
            if(ImGui::Button(_("不保存"),ImVec2(bw,0))){
                ImGui::CloseCurrentPopup();
                exitEditor();
            }
            ImGui::SameLine();
            if(ImGui::Button(_("取消"),ImVec2(bw,0))){
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        ImGui::End();
    }

    s_frameBuilt=true;
}

// ── 旧接口兼容 (主循环不再调用updateEditor, 但保留接口) ──
void updateEditor(){
    // 新架构: 不再独立管理ImGui帧，面板在renderFrame()内渲染
    // 此函数保留兼容但实际不执行帧管理
}
bool editorFrameBuilt(){return s_frameBuilt;}

// 触摸输入回调
extern "C" void editorOnTouchInput(const void* rawInputs, unsigned int count, void* hwndPtr){
    if(!isEditorActive())return;
#ifdef _WIN32
    HWND hwnd=(HWND)hwndPtr;
    const TOUCHINPUT* inputs=(const TOUCHINPUT*)rawInputs;
    auto&ctx=editorCtx();auto&tg=g_touchGesture;
    int ap[20];int n=0;
    for(unsigned int i=0;i<count&&i<10;i++){
        if(inputs[i].dwFlags&(TOUCHEVENTF_DOWN|TOUCHEVENTF_MOVE)){
            POINT pt;pt.x=TOUCH_COORD_TO_PIXEL(inputs[i].x);pt.y=TOUCH_COORD_TO_PIXEL(inputs[i].y);
            ScreenToClient(hwnd,&pt);ap[n*2]=pt.x;ap[n*2+1]=pt.y;n++;}}
    if(n==0){tg.active=false;tg.panning=false;tg.zooming=false;tg.touchPoints=0;return;}
    if(n==1){if(!tg.active){tg.active=true;tg.panning=true;tg.zooming=false;tg.touchPoints=1;tg.startX=ap[0];tg.startY=ap[1];tg.startOffsetX=g_viewer.offsetX;tg.startOffsetY=g_viewer.offsetY;}else if(tg.panning){g_viewer.offsetX=tg.startOffsetX+(ap[0]-tg.startX);g_viewer.offsetY=tg.startOffsetY+(ap[1]-tg.startY);g_viewer.targetOffsetX=g_viewer.offsetX;g_viewer.targetOffsetY=g_viewer.offsetY;}}
    else if(n>=2){float dx=ap[2]-ap[0],dy=ap[3]-ap[1],dist=std::sqrt(dx*dx+dy*dy);if(!tg.zooming){tg.zooming=true;tg.panning=false;tg.startDist=dist;tg.startScale=g_viewer.scale;tg.touchPoints=2;}else if(tg.startDist>10){float f=dist/tg.startDist;g_viewer.scale=std::clamp(tg.startScale*f,0.05f,32.f);g_viewer.needsUpdate=true;}}
#endif
}

} // namespace editor
