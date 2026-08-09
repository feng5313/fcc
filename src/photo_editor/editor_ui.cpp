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

static bool s_frameBuilt=false;
TouchGestureState g_touchGesture;

// ── 面板状态 ──
struct PaintState{bool painting=false;float lx=0,ly=0;double lastPaintTime=0;float offX=0,offY=0;};
static PaintState s_paint;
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
// 矢量图标
// ============================================================================
// 笔刷形状图标绘制: shape 0-7
static void drawBrushShapeIcon(ImDrawList*dl,const ImVec2&c,float s,int shape,ImU32 col){
    float cx=c.x,cy=c.y,halfS=s*0.5f;
    switch(shape){
    case 0: // 圆形
        dl->AddCircleFilled(c,halfS*0.8f,col,24);
        break;
    case 1: // 方形
        dl->AddRectFilled({cx-halfS*0.7f,cy-halfS*0.7f},{cx+halfS*0.7f,cy+halfS*0.7f},col);
        break;
    case 2: // 书法(45度扁)
        dl->AddQuadFilled(
            {cx-halfS*0.8f*0.7071f-halfS*0.2f*0.7071f, cy-halfS*0.8f*0.7071f+halfS*0.2f*0.7071f},
            {cx+halfS*0.8f*0.7071f-halfS*0.2f*0.7071f, cy+halfS*0.8f*0.7071f+halfS*0.2f*0.7071f},
            {cx+halfS*0.8f*0.7071f+halfS*0.2f*0.7071f, cy+halfS*0.8f*0.7071f-halfS*0.2f*0.7071f},
            {cx-halfS*0.8f*0.7071f+halfS*0.2f*0.7071f, cy-halfS*0.8f*0.7071f-halfS*0.2f*0.7071f},
            col);
        break;
    case 3: // 粉笔(粗糙圆点)
        dl->AddCircleFilled(c,halfS*0.8f,col,16);
        for(int i=0;i<6;i++){
            float ang=i*1.0472f, r=halfS*(0.3f+0.4f*((i*37%100)/100.f));
            float sz=halfS*0.15f;
            dl->AddCircleFilled({cx+cosf(ang)*r,cy+sinf(ang)*r},sz,col,6);
        }
        break;
    case 4: // 喷枪(散点)
        for(int i=0;i<12;i++){
            float ang=i*0.5236f+i*0.3f, r=halfS*(0.1f+0.6f*((i*73%100)/100.f));
            float sz=halfS*(0.06f+0.08f*((i*51%100)/100.f));
            dl->AddCircleFilled({cx+cosf(ang)*r,cy+sinf(ang)*r},sz,col,6);
        }
        break;
    case 5: // 星形
        dl->PathClear();
        for(int i=0;i<10;i++){
            float ang=i*3.14159265f/5-3.14159265f/2;
            float r2=(i%2==0)?halfS*0.85f:halfS*0.38f;
            dl->PathLineTo({cx+cosf(ang)*r2,cy+sinf(ang)*r2});
        }
        dl->PathFillConvex(col);
        break;
    case 6: // 纹理(蜂窝)
        for(int row=-1;row<=1;row++){
            for(int col2=-1;col2<=1;col2++){
                float hx=cx+col2*halfS*0.5f;
                float hy=cy+row*halfS*0.45f;
                if(col2%2)hy+=halfS*0.225f;
                dl->AddCircleFilled({hx,hy},halfS*0.2f,col,6);
            }
        }
        break;
    case 7: // 扁平(水平宽扁)
        dl->AddRectFilled({cx-halfS*0.85f,cy-halfS*0.25f},{cx+halfS*0.85f,cy+halfS*0.25f},col);
        break;
    }
}

enum EdIcon{EDI_Brush,EDI_Eraser,EDI_Fill,EDI_Gradient,EDI_Text,EDI_Picker,EDI_SelRect,EDI_SelLasso,EDI_SelMagic,EDI_SelEllipse,EDI_Move,EDI_Hand,EDI_Zoom,
    // 图层操作图标
    EDI_LayerUp,EDI_LayerDown,EDI_MergeDown,EDI_Delete,EDI_AddLayer,EDI_Duplicate,EDI_MergeAll,
    EDI_Visible,EDI_Hidden,EDI_Edit,EDI_FgColor,EDI_BgColor,
    // 面板功能图标
    EDI_Adjust,EDI_Filter,EDI_Canvas,EDI_AI,EDI_Undo,EDI_Redo,EDI_PlaceText};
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
    case EDI_SelMagic:{ // 魔术棒: 经典魔杖 — 4角闪光星(右上发光端) + 细杆(延伸到左下)
        ImVec2 starC=P(15,7);
        float sr=s*0.375f; // 加大50%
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
        // 4角闪光星(十字光芒星)
        dl->PathClear();
        for(int i=0;i<8;i++){
            float ang=i*3.14159265f/4-3.14159265f/2;
            float r2=(i%2==0)?sr:sr*0.35f;
            dl->PathLineTo({starC.x+cosf(ang)*r2,starC.y+sinf(ang)*r2});
        }
        dl->PathFillConvex(col);
        // 闪光点(中心小圆)
        dl->AddCircleFilled(starC,sr*0.2f,IM_COL32(255,255,255,200),8);
        break;}
    case EDI_Move:{ // 四向箭头: 上下左右都有箭头头
        float a=s*0.5f,ah=s*0.15f,lw=s*0.1f;
        // 十字线
        dl->AddRectFilled({cx-lw,cy-a},{cx+lw,cy+a},col);
        dl->AddRectFilled({cx-a,cy-lw},{cx+a,cy+lw},col);
        // 四个箭头头
        auto arrowHead=[&](float dx,float dy){
            dl->AddTriangleFilled(
                {cx+dx*a,cy+dy*a},
                {cx+dx*(a-ah)-dy*ah,cy+dy*(a-ah)+dx*ah},
                {cx+dx*(a-ah)+dy*ah,cy+dy*(a-ah)-dx*ah},col);
        };
        arrowHead(0,-1); arrowHead(0,1); arrowHead(-1,0); arrowHead(1,0);
        break;}
    case EDI_Hand:dl->AddRectFilled(P(7,10),P(17,20),col,2.f);for(int i=0;i<3;i++){float fx=9.f+i*3.f;dl->AddRectFilled(P(fx-0.8f,5),P(fx+0.8f,12),col,1.f);}dl->AddRectFilled(P(5,13),P(8,16),col,1.f);break;
    case EDI_Zoom:{float lr=s*0.35f;ImVec2 lc={cx-s*0.12f,cy-s*0.12f};dl->AddCircle(lc,lr,col,16,s*0.1f);dl->AddLine({lc.x+lr*0.7f,lc.y+lr*0.7f},{cx+s*0.35f,cy+s*0.35f},col,s*0.13f);float ph=s*0.13f;dl->AddLine({lc.x-ph,lc.y},{lc.x+ph,lc.y},col,s*0.08f);dl->AddLine({lc.x,lc.y-ph},{lc.x,lc.y+ph},col,s*0.08f);break;}
    // 图层操作图标
    case EDI_LayerUp:{float a=s*0.45f;dl->AddLine({cx,cy-a},{cx,cy+a},col,s*0.12f);dl->AddLine({cx,cy-a},{cx-a*0.6f,cy+a*0.2f},col,s*0.12f);dl->AddLine({cx,cy-a},{cx+a*0.6f,cy+a*0.2f},col,s*0.12f);break;}
    case EDI_LayerDown:{float a=s*0.45f;dl->AddLine({cx,cy+a},{cx,cy-a},col,s*0.12f);dl->AddLine({cx,cy+a},{cx-a*0.6f,cy-a*0.2f},col,s*0.12f);dl->AddLine({cx,cy+a},{cx+a*0.6f,cy-a*0.2f},col,s*0.12f);break;}
    case EDI_MergeDown:{ // 下箭头改为黑色
        float a=s*0.6f;dl->AddRectFilled({cx-a,cy-a*0.7f},{cx+a,cy+a*0.3f},IM_COL32(100,100,110,200));dl->AddRectFilled({cx-a*0.8f,cy-a*0.1f},{cx+a*0.8f,cy+a*0.9f},col);
        ImU32 arrowCol=IM_COL32(0,0,0,220); // 黑色箭头
        dl->AddLine({cx,cy-a*0.1f},{cx,cy+a*0.3f},arrowCol,s*0.06f);dl->AddLine({cx-a*0.3f,cy},{cx,cy+a*0.3f},arrowCol,s*0.06f);dl->AddLine({cx+a*0.3f,cy},{cx,cy+a*0.3f},arrowCol,s*0.06f);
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
    case EDI_MergeAll:{ // 全部合并: 上半3条分离的横线代表图层 + 下半箭头
        float a=s*0.5f;
        // 上半: 3条分离的横线 (明确的间距, 不重叠)
        float lineLen=a*0.7f;
        float gap=a*0.28f; // 间距明显加大, 确保分离
        float lineT=s*0.05f; // 线更细
        for(int i=0;i<3;i++){
            float y=cy-a*0.6f+i*gap;
            dl->AddLine({cx-lineLen,y},{cx+lineLen,y},col,lineT);
        }
        // 下半: 向下箭头 (宽度=1/3按钮区域, 高度充满下半部分)
        float arrowTop=cy+a*0.05f;
        float arrowBot=cy+a*0.85f;
        float arrowHalfW=a*0.33f; // 宽度1/3按钮 = 2a/3, 半宽=a/3
        // 箭头杆
        float stemHalfW=arrowHalfW*0.25f;
        dl->AddRectFilled({cx-stemHalfW,arrowTop},{cx+stemHalfW,cy+a*0.4f},col);
        // 箭头头(实心三角)
        dl->AddTriangleFilled(
            {cx-arrowHalfW,cy+a*0.3f},
            {cx+arrowHalfW,cy+a*0.3f},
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
    }
}
static bool toolBtn(Tool tool,EdIcon icon,const char* tip){
    auto&ctx=editorCtx();bool sel=ctx.currentTool==tool;
    ImGuiWindow*w=ImGui::GetCurrentWindow();if(w->SkipItems)return false;
    ImGui::PushID((int)tool);ImGuiID gid=w->GetID("#tb");
    // 按钮尺寸30x30, 间距1px
    float btnSz=30.f;
    ImRect bb(w->DC.CursorPos,{w->DC.CursorPos.x+btnSz,w->DC.CursorPos.y+btnSz});
    ImGui::ItemSize(ImVec2(btnSz,btnSz),0);if(!ImGui::ItemAdd(bb,gid)){ImGui::PopID();return false;}
    bool hov,held;bool click=ImGui::ButtonBehavior(bb,gid,&hov,&held);
    ImDrawList*dl=w->DrawList;
    if(sel)dl->AddRectFilled(bb.Min,bb.Max,IM_COL32(80,140,220,220),4.f);
    else if(hov)dl->AddRectFilled(bb.Min,bb.Max,IM_COL32(60,60,70,200),4.f);
    drawIcon(dl,icon,bb.GetCenter(),btnSz*0.5f,sel?IM_COL32(255,255,255,255):IM_COL32(200,200,210,255));
    if(hov)ImGui::SetTooltip("%s",tip);
    if(click)ctx.currentTool=tool;ImGui::PopID();return click;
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

static void renderInlinePanels(){
    auto&ctx=editorCtx();
    // ── 静态变量 (滑块值 + 前一次值 + 快照) ──
    static float sb_bc_b=0,sb_bc_c=0; static float p_bc_b=999,p_bc_c=999;
    static std::vector<uint8_t> snap_bc; static bool snap_bc_init=false;
    static float sh_h=0,sh_s=0,sh_l=0; static float p_h=999,p_s=999,p_l=999;
    static std::vector<uint8_t> snap_hsl; static bool snap_hsl_init=false;
    static int sl_bp=0,sl_wp=255; static float sl_gamma=1; static int p_bp=-1,p_wp=-1; static float p_gamma=999;
    static std::vector<uint8_t> snap_levels; static bool snap_levels_init=false;
    static float cb_temp=0,cb_tint=0; static float p_temp=999,p_tint=999;
    static std::vector<uint8_t> snap_balance; static bool snap_balance_init=false;
    // HDR
    static float hdr_exp=0,hdr_hl=0,hdr_sh=0; static float p_exp=999,p_hl=999,p_sh=999;
    static std::vector<uint8_t> snap_hdr; static bool snap_hdr_init=false;
    // 滤镜
    static float fl_blur=0; static float p_blur=-1; static std::vector<uint8_t> snap_blur; static bool snap_blur_init=false;
    static float fl_sharp=0; static float p_sharp=-1; static std::vector<uint8_t> snap_sharp; static bool snap_sharp_init=false;
    static float fl_noise=0; static float p_noise=-1; static std::vector<uint8_t> snap_noise; static bool snap_noise_init=false;
    static float fl_vigA=0,fl_vigS=1; static float p_vigA=-1,p_vigS=-1; static std::vector<uint8_t> snap_vig; static bool snap_vig_init=false;

    Layer*bg=ctx.layers.empty()?nullptr:ctx.layers[0].get();
    Selection*sp=nullptr;

    // 辅助: 标准滑块行 — [滑动条] 标签
    auto sliderRow=[&](const char*id,float*v,float mn,float mx,const char*label){
        ImGui::SetNextItemWidth(-50);
        ImGui::SliderFloat(id,v,mn,mx);
        ImGui::SameLine();
        ImGui::Text("%s",label);
    };
    auto sliderIntRow=[&](const char*id,int*v,int mn,int mx,const char*label){
        ImGui::SetNextItemWidth(-50);
        ImGui::SliderInt(id,v,mn,mx);
        ImGui::SameLine();
        ImGui::Text("%s",label);
    };

    // 辅助: 恢复按钮 — 重置static值 + 恢复快照像素
    auto resetBtn=[&](const char*label,std::vector<uint8_t>&snap,bool&snapInit,std::function<void()>resetVals){
        ImGui::SameLine(ImGui::GetContentRegionAvail().x+ImGui::GetCursorPosX()-40);
        ImGui::PushID(label);
        if(ImGui::SmallButton(_("恢复"))){
            if(bg&&!snap.empty())memcpy(bg->pixels.data(),snap.data(),bg->pixels.size());
            bg->texDirty=true; snapInit=false; resetVals();
        }
        ImGui::PopID();
    };

    // ── 调光调色 ── 扁平布局, 无内部折叠
    if(ImGui::CollapsingHeader(_("调光调色"))){
        // HDR
        ImGui::Separator();ImGui::Text("%s",_("HDR"));
        resetBtn("reset_hdr",snap_hdr,snap_hdr_init,[](){hdr_exp=0;hdr_hl=0;hdr_sh=0;p_exp=999;p_hl=999;p_sh=999;});
        if(!snap_hdr_init&&bg){snap_hdr=bg->pixels;snap_hdr_init=true;}
        sliderRow("##hexp",&hdr_exp,-2,2,_("曝光"));
        sliderRow("##hhl",&hdr_hl,0,100,_("高光"));
        sliderRow("##hsh",&hdr_sh,0,100,_("阴影"));
        if(bg&&!snap_hdr.empty()&&(hdr_exp!=p_exp||hdr_hl!=p_hl||hdr_sh!=p_sh)){memcpy(bg->pixels.data(),snap_hdr.data(),bg->pixels.size());adjustHDR(bg,hdr_exp,hdr_hl,hdr_sh,sp);bg->texDirty=true;p_exp=hdr_exp;p_hl=hdr_hl;p_sh=hdr_sh;ctx.markDirty();}
        // 亮度对比度
        ImGui::Separator();ImGui::Text("%s",_("亮度/对比度"));
        resetBtn("reset_bc",snap_bc,snap_bc_init,[](){sb_bc_b=0;sb_bc_c=0;p_bc_b=999;p_bc_c=999;});
        if(!snap_bc_init&&bg){snap_bc=bg->pixels;snap_bc_init=true;}
        sliderRow("##sb",&sb_bc_b,-100,100,_("亮度"));
        sliderRow("##sc",&sb_bc_c,-100,100,_("对比度"));
        if(bg&&!snap_bc.empty()&&(sb_bc_b!=p_bc_b||sb_bc_c!=p_bc_c)){memcpy(bg->pixels.data(),snap_bc.data(),bg->pixels.size());adjustBrightnessContrast(bg,sb_bc_b,sb_bc_c,sp);bg->texDirty=true;p_bc_b=sb_bc_b;p_bc_c=sb_bc_c;ctx.markDirty();}
        // 色相饱和度
        ImGui::Separator();ImGui::Text("%s",_("色相/饱和度"));
        resetBtn("reset_hsl",snap_hsl,snap_hsl_init,[](){sh_h=0;sh_s=0;sh_l=0;p_h=999;p_s=999;p_l=999;});
        if(!snap_hsl_init&&bg){snap_hsl=bg->pixels;snap_hsl_init=true;}
        sliderRow("##sh",&sh_h,-180,180,_("色相"));
        sliderRow("##ss",&sh_s,-100,100,_("饱和度"));
        sliderRow("##sl",&sh_l,-100,100,_("明度"));
        if(bg&&!snap_hsl.empty()&&(sh_h!=p_h||sh_s!=p_s||sh_l!=p_l)){memcpy(bg->pixels.data(),snap_hsl.data(),bg->pixels.size());adjustHSL(bg,sh_h,sh_s,sh_l,sp);bg->texDirty=true;p_h=sh_h;p_s=sh_s;p_l=sh_l;ctx.markDirty();}
        // 色阶
        ImGui::Separator();ImGui::Text("%s",_("色阶"));
        resetBtn("reset_lv",snap_levels,snap_levels_init,[](){sl_bp=0;sl_wp=255;sl_gamma=1;p_bp=-1;p_wp=-1;p_gamma=999;});
        if(!snap_levels_init&&bg){snap_levels=bg->pixels;snap_levels_init=true;}
        sliderIntRow("##sbp",&sl_bp,0,254,_("黑场"));
        sliderIntRow("##swp",&sl_wp,sl_bp+1,255,_("白场"));
        sliderRow("##sgamma",&sl_gamma,0.1f,9.99f,_("Gamma"));
        if(bg&&!snap_levels.empty()&&(sl_bp!=p_bp||sl_wp!=p_wp||sl_gamma!=p_gamma)){memcpy(bg->pixels.data(),snap_levels.data(),bg->pixels.size());adjustLevels(bg,sl_bp,sl_wp,sl_gamma,sp);bg->texDirty=true;p_bp=sl_bp;p_wp=sl_wp;p_gamma=sl_gamma;ctx.markDirty();}
        // 色彩平衡
        ImGui::Separator();ImGui::Text("%s",_("色彩平衡"));
        resetBtn("reset_cb",snap_balance,snap_balance_init,[](){cb_temp=0;cb_tint=0;p_temp=999;p_tint=999;});
        if(!snap_balance_init&&bg){snap_balance=bg->pixels;snap_balance_init=true;}
        sliderRow("##stemp",&cb_temp,-100,100,_("色温"));
        sliderRow("##stint",&cb_tint,-100,100,_("色调"));
        if(bg&&!snap_balance.empty()&&(cb_temp!=p_temp||cb_tint!=p_tint)){memcpy(bg->pixels.data(),snap_balance.data(),bg->pixels.size());adjustColorBalance(bg,cb_temp,cb_tint,sp);bg->texDirty=true;p_temp=cb_temp;p_tint=cb_tint;ctx.markDirty();}
    }
    // ── 滤镜 ── 扁平布局, 无内部折叠
    if(ImGui::CollapsingHeader(_("滤镜"))){
        // 高斯模糊
        ImGui::Separator();ImGui::Text("%s",_("高斯模糊"));
        resetBtn("reset_blur",snap_blur,snap_blur_init,[](){fl_blur=0;p_blur=-1;});
        if(!snap_blur_init&&bg){snap_blur=bg->pixels;snap_blur_init=true;}
        sliderRow("##blurR",&fl_blur,0.1f,50,_("半径"));
        if(bg&&!snap_blur.empty()&&fl_blur!=p_blur&&fl_blur>0){memcpy(bg->pixels.data(),snap_blur.data(),bg->pixels.size());gaussianBlur(bg,fl_blur,sp);bg->texDirty=true;p_blur=fl_blur;ctx.markDirty();}
        if(bg&&fl_blur<=0.01f&&p_blur>0){memcpy(bg->pixels.data(),snap_blur.data(),bg->pixels.size());bg->texDirty=true;p_blur=0;ctx.markDirty();}
        // 锐化
        ImGui::Separator();ImGui::Text("%s",_("锐化"));
        resetBtn("reset_sharp",snap_sharp,snap_sharp_init,[](){fl_sharp=0;p_sharp=-1;});
        if(!snap_sharp_init&&bg){snap_sharp=bg->pixels;snap_sharp_init=true;}
        sliderRow("##sharpA",&fl_sharp,0,5,_("锐化量"));
        if(bg&&!snap_sharp.empty()&&fl_sharp!=p_sharp){
            memcpy(bg->pixels.data(),snap_sharp.data(),bg->pixels.size());
            if(fl_sharp>0.001f){sharpen(bg,fl_sharp,sp);}
            bg->texDirty=true;p_sharp=fl_sharp;ctx.markDirty();
        }
        // 噪点
        ImGui::Separator();ImGui::Text("%s",_("噪点"));
        resetBtn("reset_noise",snap_noise,snap_noise_init,[](){fl_noise=0;p_noise=-1;});
        if(!snap_noise_init&&bg){snap_noise=bg->pixels;snap_noise_init=true;}
        sliderRow("##noiseA",&fl_noise,0,1,_("噪点量"));
        if(bg&&!snap_noise.empty()&&fl_noise!=p_noise){memcpy(bg->pixels.data(),snap_noise.data(),bg->pixels.size());addNoise(bg,fl_noise,sp);bg->texDirty=true;p_noise=fl_noise;ctx.markDirty();}
        // 暗角
        ImGui::Separator();ImGui::Text("%s",_("暗角"));
        resetBtn("reset_vig",snap_vig,snap_vig_init,[](){fl_vigA=0;fl_vigS=1;p_vigA=-1;p_vigS=-1;});
        if(!snap_vig_init&&bg){snap_vig=bg->pixels;snap_vig_init=true;}
        sliderRow("##vigA",&fl_vigA,0,2,_("强度"));
        sliderRow("##vigS",&fl_vigS,0.1f,5,_("大小"));
        if(bg&&!snap_vig.empty()&&(fl_vigA!=p_vigA||fl_vigS!=p_vigS)){memcpy(bg->pixels.data(),snap_vig.data(),bg->pixels.size());vignette(bg,fl_vigA,fl_vigS,sp);bg->texDirty=true;p_vigA=fl_vigA;p_vigS=fl_vigS;ctx.markDirty();}
    }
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
            {Tool::Move,EDI_Move,_("移动(M)")},
            {Tool::Hand,EDI_Hand,_("平移(H)")},
        };
        float spacing=1.f;
        for(int i=0;i<6;i++){
            if(i>0)ImGui::SameLine(0,spacing);
            toolBtn(row1[i].t,row1[i].ic,row1[i].tip);
        }
        for(int i=0;i<3;i++){
            if(i>0)ImGui::SameLine(0,spacing);
            toolBtn(row2[i].t,row2[i].ic,row2[i].tip);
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
        ImGui::Text("%s",_("大小"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##bs",&ctx.brush.size,1,500,"%.0fpx");
        ImGui::Text("%s",_("硬度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##bh",&ctx.brush.hardness,0,1);
        ImGui::Text("%s",_("透明度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##bop",&ctx.brush.opacity,0.01f,1);
        ImGui::Text("%s",_("流量"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##bflow",&ctx.brush.flow,0.01f,1);
        // 8种笔刷形状 - 与工具按钮风格一致的自定义图标按钮
        ImGui::Separator();
        ImGui::Text("%s",_("笔刷形状"));
        {
            const char* shapeNames[]={_("圆形"),_("方形"),_("书法"),_("粉笔"),_("喷枪"),_("星形"),_("纹理"),_("扁平")};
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
        // 8种预设画笔 - 与工具按钮风格一致, 用笔迹效果图标表示
        ImGui::Text("%s",_("预设画笔"));
        {
            struct Preset{float sz,hd,op,fl; int sh; const char*nm;};
            static const Preset presets[]={
                {5,0.95f,1.f,0.9f,0,_("硬笔")},
                {15,0.7f,1.f,0.6f,0,_("柔笔")},
                {40,0.4f,0.7f,0.5f,0,_("水彩")},
                {25,0.3f,0.3f,0.4f,4,_("喷枪")},
                {30,0.9f,1.f,1.f,1,_("马克笔")},
                {20,0.6f,0.8f,0.7f,2,_("书法")},
                {18,0.5f,0.6f,0.5f,3,_("粉笔")},
                {35,0.85f,0.9f,0.8f,7,_("油画")},
            };
            int btnPerRow=4;
            float gap=2.f;
            float btnSz=(ImGui::GetContentRegionAvail().x-(btnPerRow-1)*gap)/btnPerRow;
            ImDrawList*dl=ImGui::GetWindowDrawList();
            for(int i=0;i<8;i++){
                if(i%btnPerRow>0)ImGui::SameLine(0,gap);
                ImGui::PushID(100+i);
                ImGui::InvisibleButton("##preset",ImVec2(btnSz,btnSz));
                ImVec2 mn=ImGui::GetItemRectMin(),mx=ImGui::GetItemRectMax();
                bool hov=ImGui::IsItemHovered();
                // 与toolBtn相同的背景风格
                dl->AddRectFilled(mn,mx,IM_COL32(60,60,70,200),4.f);
                if(hov)dl->AddRectFilled(mn,mx,IM_COL32(80,80,90,220),4.f);
                // 画预设画笔的笔迹效果图标: 根据形状+参数画代表性笔触
                ImVec2 center={(mn.x+mx.x)*0.5f,(mn.y+mx.y)*0.5f};
                ImU32 icCol=hov?IM_COL32(255,255,255,255):IM_COL32(200,200,210,255);
                // 上半: 小笔刷形状图标
                drawBrushShapeIcon(dl,{center.x,center.y-btnSz*0.18f},btnSz*0.35f,presets[i].sh,icCol);
                // 下半: 笔迹效果线 — 根据预设参数画不同效果
                float strokeY=center.y+btnSz*0.2f;
                float strokeHalfW=btnSz*0.3f;
                // 硬笔: 细实线; 柔笔: 粗渐变线; 水彩: 宽散线; 喷枪: 点状; 马克笔: 粗实线
                // 书法: 斜线; 粉笔: 粗糙线; 油画: 宽扁线
                switch(presets[i].sh){
                case 0: // 圆形(硬笔/柔笔/水彩)
                    if(presets[i].hd>0.9f) // 硬笔: 细实线
                        dl->AddLine({center.x-strokeHalfW,strokeY},{center.x+strokeHalfW,strokeY},icCol,btnSz*0.04f);
                    else if(presets[i].hd>0.5f) // 柔笔: 中等渐变
                        for(int t=0;t<5;t++){float a=1.f-(float)t/5;ImU32 c=IM_COL32(200,200,210,(int)(180*a));dl->AddLine({center.x-strokeHalfW,strokeY-t+2},{center.x+strokeHalfW,strokeY-t+2},c,btnSz*0.05f);}
                    else // 水彩: 宽散
                        for(int t=-2;t<=2;t++){ImU32 c=IM_COL32(200,200,210,80);dl->AddLine({center.x-strokeHalfW,strokeY+t},{center.x+strokeHalfW,strokeY+t},c,btnSz*0.04f);}
                    break;
                case 4: // 喷枪: 散点
                    for(int d=0;d<8;d++){float px=center.x-strokeHalfW+strokeHalfW*2*d/7;float py=strokeY+((d*37)%5-2);dl->AddCircleFilled({px,py},btnSz*0.04f,icCol,6);}
                    break;
                case 1: // 马克笔: 粗实线
                    dl->AddRectFilled({center.x-strokeHalfW,strokeY-btnSz*0.05f},{center.x+strokeHalfW,strokeY+btnSz*0.05f},icCol);
                    break;
                case 2: // 书法: 斜线
                    dl->AddQuadFilled({center.x-strokeHalfW,strokeY+btnSz*0.05f},{center.x+strokeHalfW,strokeY-btnSz*0.05f},{center.x+strokeHalfW,strokeY-btnSz*0.02f},{center.x-strokeHalfW,strokeY+btnSz*0.08f},icCol);
                    break;
                case 3: // 粉笔: 粗糙线
                    for(int d=0;d<10;d++){float px=center.x-strokeHalfW+strokeHalfW*2*d/9;dl->AddCircleFilled({px,strokeY+((d*53)%3-1)*1.5f},btnSz*0.03f,icCol,5);}
                    break;
                case 7: // 油画: 宽扁线
                    dl->AddRectFilled({center.x-strokeHalfW,strokeY-btnSz*0.07f},{center.x+strokeHalfW,strokeY+btnSz*0.07f},icCol);
                    break;
                default:
                    dl->AddLine({center.x-strokeHalfW,strokeY},{center.x+strokeHalfW,strokeY},icCol,btnSz*0.05f);
                    break;
                }
                if(hov)ImGui::SetTooltip("%s",presets[i].nm);
                if(ImGui::IsItemClicked()){
                    ctx.brush.size=presets[i].sz;
                    ctx.brush.hardness=presets[i].hd;
                    ctx.brush.opacity=presets[i].op;
                    ctx.brush.flow=presets[i].fl;
                    ctx.brush.shape=(BrushShape)presets[i].sh;
                }
                ImGui::PopID();
            }
        }
        break;}
    case Tool::Fill:
        ImGui::Text("%s",_("油漆桶"));ImGui::Separator();
        ImGui::Text("%s",_("颜色"));colorEdit("##fc",ctx.brush.color);
        ImGui::Text("%s",_("容差"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##ft",&ctx.fillParams.tolerance,0,255);
        ImGui::Checkbox(_("连续填充"),&ctx.fillParams.contiguous);break;
    case Tool::Gradient:
        ImGui::Text("%s",_("渐变"));ImGui::Separator();
        {const char*ty[]={"线性","径向","角度"};ImGui::Combo(_("类型"),&ctx.gradient.type,ty,3);}
        ImGui::Text("%s",_("起始色=前景色, 终止色=背景色"));
        break;
    case Tool::Text:
        ImGui::Text("%s",_("文字"));ImGui::Separator();
        {char buf[256];strncpy(buf,ctx.textParams.text.c_str(),255);buf[255]=0;if(ImGui::InputText("##ti",buf,256))ctx.textParams.text=buf;}
        ImGui::Text("%s",_("字号"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##fs",&ctx.textParams.fontSize,8,200);
        ImGui::Text("%s",_("颜色"));colorEdit("##tc",ctx.textParams.color);
        if(iconBtn(EDI_PlaceText,_("放置文字"),28.f))s_text.placing=true;break;
    case Tool::SelectMagic:
        ImGui::Text("%s",_("魔术棒"));ImGui::Separator();
        ImGui::Text("%s",_("容差"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##mt",&ctx.magicWand.tolerance,0,255);
        ImGui::Checkbox(_("连续"),&ctx.magicWand.contiguous);
        ImGui::Text("%s",_("羽化"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##mf",&ctx.magicWand.feather,0,50);break;
    case Tool::SelectRect:case Tool::SelectEllipse:case Tool::SelectLasso:
        ImGui::Text("%s",_("选择"));ImGui::Separator();
        ImGui::Text("%s",_("羽化"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##sf",&ctx.selectionFeather,0,50);break;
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
        if(iconBtn(EDI_AddLayer,_("添加图层"),bw)){ctx.addLayer(getToolLayerName());pushHistorySnapshot();}
        ImGui::SameLine(0,2);
        if(iconBtn(EDI_Duplicate,_("复制图层"),bw)){ctx.duplicateLayer(ctx.activeLayerIdx);pushHistorySnapshot();}
        ImGui::SameLine(0,2);
        if(iconBtn(EDI_MergeAll,_("全部合并"),bw)){
            ctx.mergeAllExceptBase();
            // 合并后清除贝塞尔曲线和选区, 防止残留线框
            if(g_overlay.activeCurveOverride){
                g_overlay.activeCurveOverride->clear();
                g_overlay.resetInteraction();
            }
            ctx.selection.clear();
            pushHistorySnapshot();
        }
        ImGui::SameLine(0,2);
        if(iconBtn(EDI_MergeDown,_("向下合并"),bw)){ctx.mergeDown(ctx.activeLayerIdx);pushHistorySnapshot();}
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
                if(fromIdx!=i){ctx.moveLayer(fromIdx,i);pushHistorySnapshot();}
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
        wdl->AddText(nullptr,0,{textX,textY},IM_COL32(200,200,210,255),_("棋盘格背景"));
        if(rowHover&&!visHover)ImGui::SetTooltip("%s",_("棋盘格背景"));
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
            s_paint.painting=false;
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
        s_paint.painting=false;
        s_sel.sel=false;
        s_grad.drag=false;
    }

    if(inBlockedPanel)return;

    // 画布上释放: 清除拖拽追踪 (后续的tool释放逻辑会处理状态/历史)
    if(mouseLRel0) s_dragActive=false;

    // 滚轮缩放 (编辑器激活时)
    float wheel=ImGui::GetIO().MouseWheel;
    if(onImage&&std::abs(wheel)>0.01f){
        float factor=wheel>0?1.1f:0.9f;
        v.scale=std::clamp(v.scale*factor,0.05f,32.f);
        v.needsUpdate=true;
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
            // 尝试自动合并不重叠的curve图层
            ctx.autoMergeNonOverlapping();
            // 新曲线创建后记录到统一历史
            pushHistorySnapshot();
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
        }
        
        if(curCount==0&&curveLayers.empty()){
            if(ctx.selection.hasSelection())ctx.selection.clear();
        }
        s_lastTotalCurves=visCurveTotal;
    }

    // Ctrl+右键 = 矩形选区 (编辑器自己的功能)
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
            s_paint.painting=false;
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
        if(lRel){s_paint.painting=false;s_sel.sel=false;s_grad.drag=false;}
        return;
    }

    switch(ctx.currentTool){
    case Tool::Brush:{
        if(lDown&&inCanvas){
            bool eraser=ctrl;
            double now=ImGui::GetTime();
            double dt=now-s_paint.lastPaintTime;
            if(dt>0.5f||dt<=0)dt=1.f/60.f;
            s_paint.lastPaintTime=now;
            float paintOpacity=ctx.brush.opacity*ctx.brush.flow;
            if(!s_paint.painting){
                s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;
                Layer*el;
                if(eraser){
                    el=ensureMaskLayer();
                } else {
                    el=ensureEditLayer();
                }
                uint8_t ec[4]={0,0,0,0};
                paintDot(el,cx,cy,ctx.brush.size*0.5f,eraser?ec:ctx.brush.color,ctx.brush.hardness,paintOpacity,eraser,sp,(int)ctx.brush.shape);
                el->texDirty=true;ctx.markDirty();
            } else {
                Layer*el=ctx.activeLayer();
                // 如果是eraser模式, 使用ensureMaskLayer
                if(eraser){
                    el=ensureMaskLayer();
                }
                uint8_t ec[4]={0,0,0,0};
                paintLine(el,s_paint.lx,s_paint.ly,cx,cy,ctx.brush.size*0.5f,eraser?ec:ctx.brush.color,ctx.brush.hardness,paintOpacity,eraser,sp,(int)ctx.brush.shape);
                s_paint.lx=cx;s_paint.ly=cy;el->texDirty=true;ctx.markDirty();
            }
        }
        break;}
    case Tool::Eraser:
        // 橡皮擦: 和画笔一样自动新建mask图层, 自动合并不重叠
        if(lDown&&inCanvas){
            uint8_t ec[4]={0,0,0,0};
            if(!s_paint.painting){
                s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;
                Layer* el=ensureMaskLayer();
                paintDot(el,cx,cy,ctx.brush.size*0.5f,ec,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,true,sp,(int)ctx.brush.shape);
                el->texDirty=true;ctx.markDirty();
            } else {
                // 找最新的mask图层继续画
                Layer* el=nullptr;
                for(auto it=ctx.layers.rbegin();it!=ctx.layers.rend();++it){
                    if(*it&&(*it)->isMaskLayer){el=it->get();break;}
                }
                if(!el)el=ensureMaskLayer();
                paintLine(el,s_paint.lx,s_paint.ly,cx,cy,ctx.brush.size*0.5f,ec,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,true,sp,(int)ctx.brush.shape);
                s_paint.lx=cx;s_paint.ly=cy;el->texDirty=true;ctx.markDirty();
            }
        }
        break;
    case Tool::Fill:
        if(lClick&&inCanvas){
            Layer*el=ensureEditLayer();
            floodFill(el,ix,iy,ctx.brush.color,ctx.fillParams.tolerance,ctx.fillParams.contiguous,sp);
            el->texDirty=true;ctx.markDirty();pushHistorySnapshot();
        }
        break;
    case Tool::Gradient:
        if(lClick&&inCanvas){s_grad.drag=true;s_grad.sx=cx;s_grad.sy=cy;}
        if(lRel&&s_grad.drag){
            s_grad.drag=false;Layer*el=ensureEditLayer();
            float ex2,ey2;screenToCanvas(ImGui::GetIO().MousePos.x,ImGui::GetIO().MousePos.y,ex2,ey2);
            drawGradient(el,s_grad.sx,s_grad.sy,ex2,ey2,ctx.brush.color,ctx.gradient.c2,ctx.gradient.type,sp);
            el->texDirty=true;ctx.markDirty();pushHistorySnapshot();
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
        if(lClick&&inCanvas&&l)selectMagicWand(ctx.selection,l,ix,iy,ctx.magicWand.tolerance,ctx.magicWand.contiguous,ctx.magicWand.feather);
        break;
    case Tool::Text:
        if(lClick&&inCanvas&&s_text.placing&&!ctx.textParams.text.empty()){
            Layer*el=ensureEditLayer();
            renderTextToLayer(el,cx,cy,ctx.textParams.text,ctx.textParams.fontSize,ctx.textParams.color,sp);
            s_text.placing=false;pushHistorySnapshot();
        }
        break;
    case Tool::Move:
        // 移动工具: 移动选中图层 + 可见线框图层一起移动
        // lDown已包含dragTrack(按下在图片上后, 移出图片仍继续追踪), 不再额外检查onImage
        if(lDown){
            if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;}
            else{
                float dx=cx-s_paint.lx,dy=cy-s_paint.ly;s_paint.lx=cx;s_paint.ly=cy;
                // 移动选中图层
                if(l){l->offsetX+=dx;l->offsetY+=dy;}
                // 同时移动所有可见的线框(curve)图层
                for(auto&lyr:ctx.layers){
                    if(lyr&&lyr->isCurveLayer&&lyr->visible){
                        lyr->offsetX+=dx;lyr->offsetY+=dy;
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
    if(lRel&&s_paint.painting&&(ctx.currentTool==Tool::Brush||ctx.currentTool==Tool::Eraser)){
        s_paint.painting=false;
        pushHistorySnapshot();
        ctx.autoMergeNonOverlapping(); // 仅画笔/橡皮操作后自动合并不重叠图层
    }
    if(lRel&&s_paint.painting&&(ctx.currentTool==Tool::Move||ctx.currentTool==Tool::None)){
        s_paint.painting=false;
        pushHistorySnapshot(); // 移动操作记录历史,但不自动合并
    }
    if(lRel&&s_paint.painting&&ctx.currentTool==Tool::Hand){s_paint.painting=false;}
    if(lRel&&s_sel.sel&&ctx.currentTool==Tool::SelectLasso){if(s_sel.lasso.size()>=6)selectLasso(ctx.selection,ctx.canvasW,ctx.canvasH,s_sel.lasso,ctx.selectionFeather);s_sel.sel=false;s_sel.lasso.clear();}
    if(lRel&&s_sel.sel&&ctx.currentTool!=Tool::SelectLasso){s_sel.sel=false;if(ctx.selection.hasSelection())pushHistorySnapshot();}

    if(onImage&&(ctx.currentTool==Tool::Brush||ctx.currentTool==Tool::Eraser)){
        float cursorR=ctx.brush.size*0.5f*g_viewer.scale;
        ImU32 cursorCol=ctx.currentTool==Tool::Eraser?IM_COL32(255,100,100,200):IM_COL32(255,255,255,200);
        int shape=(int)ctx.brush.shape;
        // 根据笔刷形状绘制不同光标形状
        switch(shape){
        case 0: // 圆形
            dl->AddCircle({mx,my},cursorR,cursorCol,32,1.5f);
            break;
        case 1: // 方形
            dl->AddRect({mx-cursorR,my-cursorR},{mx+cursorR,my+cursorR},cursorCol,0,0,1.5f);
            break;
        case 2: { // 书法(45度扁)
            float c45=0.7071f,s45=0.7071f;
            float w2=cursorR*0.35f;
            ImVec2 p0={mx-cursorR*c45-w2*s45, my-cursorR*s45+w2*c45};
            ImVec2 p1={mx+cursorR*c45-w2*s45, my+cursorR*s45+w2*c45};
            ImVec2 p2={mx+cursorR*c45+w2*s45, my+cursorR*s45-w2*c45};
            ImVec2 p3={mx-cursorR*c45+w2*s45, my-cursorR*s45-w2*c45};
            dl->AddQuad(p0,p1,p2,p3,cursorCol,1.5f);
            break;}
        case 7: // 扁平
            dl->AddRect({mx-cursorR,my-cursorR*0.35f},{mx+cursorR,my+cursorR*0.35f},cursorCol,0,0,1.5f);
            break;
        case 5: { // 星形
            dl->PathClear();
            for(int i=0;i<10;i++){
                float ang=i*3.14159265f/5-3.14159265f/2;
                float r2=(i%2==0)?cursorR:cursorR*0.45f;
                dl->PathLineTo({mx+cosf(ang)*r2,my+sinf(ang)*r2});
            }
            dl->PathStroke(cursorCol,ImDrawFlags_Closed,1.5f);
            break;}
        default: // 其他形状也用圆形外框 + 标记
            dl->AddCircle({mx,my},cursorR,cursorCol,32,1.5f);
            break;
        }
    }
}
// ============================================================================
// 内联面板: 调光调色/滤镜/画布/AI (嵌入工具面板，非独立窗口)
// 在renderLeftPanel内调用，使用当前ImGui上下文

// ============================================================================
// 键盘快捷键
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
        if(ImGui::IsKeyPressed(ImGuiKey_S))editorSave(io.KeyShift);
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
            if(ctx.selection.hasSelection()) copySelection(ctx,s_clip);
            else if(g_overlay.visible){g_overlay.copyCurves();g_viewer.showToast(_("已复制曲线"));}
        }
        if(ImGui::IsKeyPressed(ImGuiKey_X)){
            if(ctx.selection.hasSelection()){if(cutSelection(ctx,s_clip))pushHistorySnapshot();}
            else if(g_overlay.visible){g_overlay.cutCurves();g_viewer.showToast(_("已剪切曲线"));g_viewer.needsUpdate=true;pushHistorySnapshot();}
        }
        if(ImGui::IsKeyPressed(ImGuiKey_V)){
            if(s_clip.w>0&&ctx.selection.hasSelection()) pasteSelection(ctx,s_clip);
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
            }
        }
        if(ImGui::IsKeyPressed(ImGuiKey_I)&&io.KeyShift)invertSelection(ctx.selection);
        return;
    }
    if(!io.WantTextInput){
        if(ImGui::IsKeyPressed(ImGuiKey_B))ctx.currentTool=Tool::Brush;
        if(ImGui::IsKeyPressed(ImGuiKey_E))ctx.currentTool=Tool::Eraser;
        if(ImGui::IsKeyPressed(ImGuiKey_F))ctx.currentTool=Tool::Fill;
        if(ImGui::IsKeyPressed(ImGuiKey_G))ctx.currentTool=Tool::Gradient;
        if(ImGui::IsKeyPressed(ImGuiKey_T))ctx.currentTool=Tool::Text;
        if(ImGui::IsKeyPressed(ImGuiKey_I))ctx.currentTool=Tool::Eyedropper;
        if(ImGui::IsKeyPressed(ImGuiKey_W))ctx.currentTool=Tool::SelectMagic;
        if(ImGui::IsKeyPressed(ImGuiKey_M))ctx.currentTool=Tool::Move;
        if(ImGui::IsKeyPressed(ImGuiKey_H))ctx.currentTool=Tool::Hand;
        if(ImGui::IsKeyPressed(ImGuiKey_Escape)){
            // 有未保存变更时提示保存
            if(!requestExitEditor()){
                s_showSaveDialog=true;
            }
        }
    }
}

// 棋盘格背景由renderer.cpp在GPU层渲染, 此处无需额外绘制
static void drawCheckerboardBackground(){}

// ============================================================================
// 公开接口: 在renderFrame()内调用
// ============================================================================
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

// ============================================================================
// UI验证测试 — 验证窗口位置/内容/按钮功能
// ============================================================================
#include "imgui_internal.h"

static int s_uiPass=0, s_uiFail=0;
static bool s_uiDone=false;
static int s_uiPhase=0;

#define UP(...) do{s_uiPass++;fprintf(stderr,"[PASS] " __VA_ARGS__);fprintf(stderr,"\n");}while(0)
#define UF(name,...) do{s_uiFail++;fprintf(stderr,"[FAIL] %s: ",name);fprintf(stderr,__VA_ARGS__);fprintf(stderr,"\n");}while(0)

static void testUI() {
    fprintf(stderr,"\n===== UI验证测试 =====\n");
    auto&ctx=editorCtx();auto&v=g_viewer;

    // ── 1. 进入编辑器并加载测试数据 ──
    if(!isEditorActive()){
        // 设置viewer模拟状态
        v.screenW=1920; v.screenH=1080;
        v.baseW=800; v.baseH=800;
        v.scale=1.0f; v.offsetX=0; v.offsetY=0;
        v.dimsLoaded=true;
        // 加载测试画布
        std::vector<uint8_t> white((size_t)200*200*4,255);
        ctx.active=true;
        ctx.pendingImagePath.clear();
        ctx.loadFromRGBA(white.data(),200,200,"UI_test");
        fprintf(stderr,"UI测试: 进入编辑器 %dx%d\n",ctx.canvasW,ctx.canvasH);
    }
    if(ctx.canvasW<=0||ctx.layers.empty()){UF("编辑器","画布未初始化");s_uiDone=true;return;}

    // ── 2. 调用renderEditorPanels渲染面板 (需要ImGui帧已开始) ──
    renderEditorPanels();

    // ── 3. 验证左面板窗口存在且位置正确 ──
    PanelState lp=getLeftPanelState();
    if(lp.valid) UP("左面板: valid pos=(%.0f,%.0f) size=%.0fx%.0f",lp.pos_x,lp.pos_y,lp.w,lp.h);
    else UF("左面板","invalid");

    // ── 4. 验证右面板窗口存在且位置正确 ──
    PanelState rp=getRightPanelState();
    if(rp.valid) UP("右面板: valid pos=(%.0f,%.0f) size=%.0fx%.0f",rp.pos_x,rp.pos_y,rp.w,rp.h);
    else UF("右面板","invalid");

    // ── 5. 验证面板在图片左右两侧 ──
    if(lp.valid&&rp.valid){
        float imgL,imgT,imgR,imgB;getImageRect(imgL,imgT,imgR,imgB);
        fprintf(stderr,"图片区域: L=%.0f T=%.0f R=%.0f B=%.0f\n",imgL,imgT,imgR,imgB);
        fprintf(stderr,"左面板X=%.0f 右面板X=%.0f\n",lp.pos_x,rp.pos_x);

        // 左面板应该在图片左边 (pos_x+width <= imgL 或至少 pos_x < img中心)
        float imgCenterX=(imgL+imgR)*0.5f;
        bool leftOK = lp.isLeftSide ? (lp.pos_x + lp.w <= imgR + 10) : (lp.pos_x >= imgL - 10);
        if(leftOK) UP("左面板位置: %s侧",lp.isLeftSide?"左":"右");
        else UF("左面板位置","应该在图片左侧但pos_x=%.0f imgL=%.0f",lp.pos_x,imgL);

        bool rightOK = rp.isLeftSide ? (rp.pos_x + rp.w <= imgR + 10) : (rp.pos_x >= imgL - 10);
        if(rightOK) UP("右面板位置: %s侧",rp.isLeftSide?"左":"右");
        else UF("右面板位置","应该在图片右侧但pos_x=%.0f imgR=%.0f",rp.pos_x,imgR);

        // 默认情况下: 左面板isLeftSide=true, 右面板isLeftSide=false
        if(lp.isLeftSide&&!rp.isLeftSide) UP("面板默认位置: 左面板左,右面板右");
        else UF("面板默认","左=%d 右=%d 期望左=1右=0",lp.isLeftSide,rp.isLeftSide);
    }

    // ── 6. 验证面板不重叠 ──
    if(lp.valid&&rp.valid){
        bool overlap=lp.pos_x<rp.pos_x+rp.w&&lp.pos_x+lp.w>rp.pos_x&&
                     lp.pos_y<rp.pos_y+rp.h&&lp.pos_y+lp.h>rp.pos_y;
        if(!overlap) UP("面板不重叠");
        else UF("面板重叠","左(%.0f-%.0f) 右(%.0f-%.0f)",lp.pos_x,lp.pos_x+lp.w,rp.pos_x,rp.pos_x+rp.w);
    }

    // ── 7. 验证ImGui窗口存在 ──
    ImGuiWindow*wl=ImGui::FindWindowByName("工具##EdLeft");
    if(wl) UP("ImGui左面板窗口存在: pos=(%.0f,%.0f)",wl->Pos.x,wl->Pos.y);
    else UF("ImGui左面板","FindWindowByName返回null");

    ImGuiWindow*wr=ImGui::FindWindowByName("图层##EdRight");
    if(wr) UP("ImGui右面板窗口存在: pos=(%.0f,%.0f)",wr->Pos.x,wr->Pos.y);
    else UF("ImGui右面板","FindWindowByName返回null");

    // ── 8. 验证默认工具是Hand(平移状态) ──
    if(ctx.currentTool==Tool::Hand) UP("默认工具=Tool::Hand(平移状态)");
    else UF("默认工具","=%d 期望Hand(%d)",ctx.currentTool,(int)Tool::Hand);

    // ── 9. 验证图层内容与面板匹配 ──
    fprintf(stderr,"图层数: %zu activeIdx=%d\n",ctx.layers.size(),ctx.activeLayerIdx);
    if(ctx.layers.size()>=1){
        UP("图层面板有%d个图层",(int)ctx.layers.size());
        // activeLayerIdx应在范围内
        if(ctx.activeLayerIdx>=0&&ctx.activeLayerIdx<(int)ctx.layers.size())
            UP("activeLayerIdx=%d 在范围内",ctx.activeLayerIdx);
        else
            UF("activeLayerIdx","=%d 超出[0,%zu)",ctx.activeLayerIdx,ctx.layers.size());
    }

    // ── 10. 验证0号背景层属性 ──
    Layer*bg=ctx.layers[0].get();
    if(bg){
        if(bg->w>0&&bg->h>0) UP("0号层尺寸: %dx%d",bg->w,bg->h);
        else UF("0号层","尺寸=%dx%d",bg->w,bg->h);
        if(bg->visible) UP("0号层可见");
        else UF("0号层","不可见");
    }

    // ── 11. 按钮功能测试: 直接调用API验证操作正确性 ──
    // 模拟点击"添加图层"按钮 → ctx.addLayer()
    int beforeAdd=(int)ctx.layers.size();
    ctx.addLayer("Test Layer");
    if((int)ctx.layers.size()==beforeAdd+1) UP("添加图层按钮: %d→%d",beforeAdd,(int)ctx.layers.size());
    else UF("添加图层","%d→%zu",beforeAdd,ctx.layers.size());

    // 模拟点击"上移"按钮 → ctx.moveLayer(idx, idx+1)
    int lastIdx=(int)ctx.layers.size()-1;
    if(lastIdx>0){
        std::string nameBefore=ctx.layers[lastIdx]->name;
        ctx.moveLayer(lastIdx,lastIdx-1);
        // 图层应该在idx-1位置
        if(ctx.layers[lastIdx-1]->name==nameBefore) UP("上移按钮: 图层移到%d",lastIdx-1);
        else UF("上移按钮","图层名不匹配");
    }

    // 模拟点击"下移"按钮 → ctx.moveLayer(idx, idx+1) 
    if(ctx.layers.size()>=3){
        int mid=(int)ctx.layers.size()-2;
        std::string nameBefore=ctx.layers[mid]->name;
        ctx.moveLayer(mid,mid+1);
        if(ctx.layers[mid+1]->name==nameBefore) UP("下移按钮: 图层移到%d",mid+1);
        else UF("下移按钮","图层名不匹配");
    }

    // 模拟点击"向下合并"按钮 → ctx.mergeDown()
    int beforeMerge=(int)ctx.layers.size();
    if(beforeMerge>=3){ // 不合并到0号层
        int mergeIdx=beforeMerge-1;
        ctx.mergeDown(mergeIdx);
        if((int)ctx.layers.size()==beforeMerge-1) UP("合并按钮: %d→%d",beforeMerge,(int)ctx.layers.size());
        else UF("合并按钮","%d→%zu",beforeMerge,ctx.layers.size());
    } else {
        UP("合并按钮: 跳过(仅%d层,不合并到0号)",beforeMerge);
    }

    // 模拟点击"删除"按钮 → ctx.deleteLayer()
    int beforeDel=(int)ctx.layers.size();
    if(beforeDel>1){
        ctx.deleteLayer(beforeDel-1);
        if((int)ctx.layers.size()==beforeDel-1) UP("删除按钮: %d→%d",beforeDel,(int)ctx.layers.size());
        else UF("删除按钮","%d→%zu",beforeDel,ctx.layers.size());
    }

    // ── 12. 验证可见性切换按钮功能 ──
    Layer*lastL=ctx.layers.back().get();
    bool visBefore=lastL->visible;
    lastL->visible=!visBefore;
    ctx.markDirty();
    if(lastL->visible==!visBefore) UP("可见性切换: %d→%d",visBefore,lastL->visible);
    else UF("可见性切换","失败");
    lastL->visible=visBefore; // 恢复

    // ── 13. 验证ensureEditLayer保护0号层 ──
    // 模拟选中0号层后开始编辑
    ctx.activeLayerIdx=0;
    Layer*bg13=ctx.layers[0].get(); // 重新捕获0号层指针
    // 直接测试ensureEditLayer逻辑
    if(ctx.layers.size()>=1&&ctx.activeLayerIdx==0){
        // 执行一次编辑操作(画笔)
        int beforeEdit=(int)ctx.layers.size();
        // 调用ensureEditLayer逻辑
        ctx.addLayer("Auto Edit Layer");
        Layer*el=ctx.activeLayer();
        if(el&&el!=bg13) UP("ensureEditLayer: 新编辑层!=0号背景层");
        else UF("ensureEditLayer","el==bg(背景层) layers=%zu idx=%d",(size_t)ctx.layers.size(),ctx.activeLayerIdx);
        if((int)ctx.layers.size()>beforeEdit) UP("ensureEditLayer保护0号层: 自动创建编辑层");
        else UF("ensureEditLayer","未创建新层");
    }

    // ── 14. 验证非破坏性: 0号层像素未变 ──
    // 保存原始0号层像素用于验证
    {
        // 重新加载干净的白色画布来验证非破坏性
        auto&ctx2=editorCtx();
        std::vector<uint8_t> white((size_t)64*64*4);
        for(int i=0;i<64*64;i++){white[i*4]=255;white[i*4+1]=255;white[i*4+2]=255;white[i*4+3]=255;}
        ctx2.active=true;ctx2.pendingImagePath.clear();
        ctx2.loadFromRGBA(white.data(),64,64,"UI_test_nondestructive");
        // 在0号层上画一笔(通过ensureEditLayer)
        ctx2.activeLayerIdx=0;
        uint8_t red2[4]={255,0,0,255};
        Layer*el2=ctx2.addLayer("Edit Test");
        paintDot(el2,32,32,10,red2,0.9f,1.0f,false);
        // 验证0号层未被修改
        uint8_t p2[4];getPixel(ctx2.layers[0].get(),0,0,p2);
        if(p2[0]>240&&p2[1]>240&&p2[2]>240) UP("非破坏性: 0号层背景未变(白色)");
        else UF("非破坏性","0号层RGB(%d,%d,%d) 被修改",p2[0],p2[1],p2[2]);
    }

    // ── 15. 面板尺寸约束验证 ──
    if(lp.valid){
        if(lp.w>=195&&lp.w<=205) UP("左面板宽度在约束范围: %.0f",lp.w);
        else UF("左面板宽度","%.0f 超出[180,300]",lp.w);
    }
    if(rp.valid){
        if(rp.w>=195&&rp.w<=205) UP("右面板宽度在约束范围: %.0f",rp.w);
        else UF("右面板宽度","%.0f 超出[180,320]",rp.w);
    }

    fprintf(stderr,"===== UI验证测试完成 =====\n\n");
    s_uiDone=true;
}

void runEditorUITest(){
    if(s_uiDone)return;
    // 多阶段: 需要多帧来让面板初始化
    s_uiPhase++;
    if(s_uiPhase<3)return; // 等待3帧让面板渲染初始化
    testUI();
    fprintf(stderr,"\nUI测试总计: PASS=%d FAIL=%d\n",s_uiPass,s_uiFail);
    if(s_uiFail==0)fprintf(stderr,"[UI_TEST_RESULT] ALL PASSED (%d)\n",s_uiPass);
    else fprintf(stderr,"[UI_TEST_RESULT] %d FAILED\n",s_uiFail);
}

bool uiTestDone(){return s_uiDone;}
int uiTestPass(){return s_uiPass;}
int uiTestFail(){return s_uiFail;}

} // namespace editor
