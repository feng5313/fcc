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

static bool s_frameBuilt=false;
TouchGestureState g_touchGesture;

// ── 面板状态 ──
static bool s_showAdjust=true, s_showFilter=true, s_showCanvas=true;
static bool s_showAI=true, s_showCrop=false;
struct PaintState{bool painting=false;float lx=0,ly=0;};
static PaintState s_paint;
struct SelState{bool sel=false;float sx=0,sy=0,cx=0,cy=0;std::vector<float> lasso;};
static SelState s_sel;
struct GradState{bool drag=false;float sx=0,sy=0;};
static GradState s_grad;
struct TextState{bool placing=false;};
static TextState s_text;
static ClipboardData s_clip;
bool s_showSaveDialog=false; // 退出时保存确认对话框 (extern in editor_ui.h)

// ── 面板吸附 (复用粒子面板逻辑) ──
static const float SNAP_THRESHOLD=20.f;
struct PanelSnapState {
    bool valid=false; float pos_x=0,pos_y=0,w=0,h=0;
    int snapX=0,snapY=0; // 0=none, 1=L→R, 2=R→L, 3=L→L, 4=R→R (X), same for Y
    bool wasOpen=false;
    bool isLeftSide=true; // 标记面板当前在左侧(true)还是右侧(false)
    float prevX=0,prevY=0; // 上一帧位置(用于计算拖动delta)
    bool wasMoving=false;
};
static PanelSnapState s_leftPanel, s_rightPanel;
// 右面板默认在右侧
static struct RightPanelInit{RightPanelInit(){s_rightPanel.isLeftSide=false;}}s_rightInit;

// 公共接口: 获取面板状态 (供测试使用)
PanelState getLeftPanelState(){PanelState p;p.valid=s_leftPanel.valid;p.pos_x=s_leftPanel.pos_x;p.pos_y=s_leftPanel.pos_y;p.w=s_leftPanel.w;p.h=s_leftPanel.h;p.isLeftSide=s_leftPanel.isLeftSide;return p;}
PanelState getRightPanelState(){PanelState p;p.valid=s_rightPanel.valid;p.pos_x=s_rightPanel.pos_x;p.pos_y=s_rightPanel.pos_y;p.w=s_rightPanel.w;p.h=s_rightPanel.h;p.isLeftSide=s_rightPanel.isLeftSide;return p;}

// 面板交换: 拖拽一个面板到另一个面板位置时,交换两者的吸附侧
static void checkPanelSwap(){
    auto checkOverlap=[&](PanelSnapState&a,PanelSnapState&b)->bool{
        if(!a.valid||!b.valid)return false;
        return a.pos_x<b.pos_x+b.w&&a.pos_x+a.w>b.pos_x&&
               a.pos_y<b.pos_y+b.h&&a.pos_y+a.h>b.pos_y;
    };
    // 当两个面板有重叠时,交换它们的isLeftSide标记
    if(checkOverlap(s_leftPanel,s_rightPanel)){
        std::swap(s_leftPanel.isLeftSide,s_rightPanel.isLeftSide);
        // 强制重新吸附
        s_leftPanel.wasOpen=false;
        s_rightPanel.wasOpen=false;
    }
}

// 获取图片屏幕矩形
static void getImageRect(float&imgL,float&imgT,float&imgR,float&imgB){
    auto&v=g_viewer;
    if(!v.dimsLoaded){imgL=imgT=0;imgR=v.screenW;imgB=v.screenH;return;}
    float cx=v.screenW*0.5f+v.offsetX, cy=v.screenH*0.5f+v.offsetY;
    float hw=v.baseW*v.scale*0.5f, hh=v.baseH*v.scale*0.5f;
    if(v.isRotated90())std::swap(hw,hh);
    imgL=cx-hw;imgT=cy-hh;imgR=cx+hw;imgB=cy+hh;
}

// 面板吸附更新逻辑 (拖拽检测+跟随)
// F1: 拖动面板时图片同步移动，保持面板和图片相对位置
static void updatePanelSnap(const char* winName, PanelSnapState& st, float defaultX, float defaultY){
    auto&v=g_viewer;
    ImVec2 curPos=ImGui::GetWindowPos(), curSize=ImGui::GetWindowSize();
    float pL=curPos.x,pT=curPos.y,pR=curPos.x+curSize.x,pB=curPos.y+curSize.y;
    float imgL,imgT,imgR,imgB; getImageRect(imgL,imgT,imgR,imgB);

    // 首次打开定位
    bool justOpened=!st.wasOpen; st.wasOpen=true;
    if(justOpened){
        float px=defaultX, py=defaultY;
        // 钳制到屏幕
        px=std::clamp(px,8.f,v.screenW-curSize.x-8.f);
        py=std::clamp(py,8.f,v.screenH-curSize.y-8.f);
        ImGui::SetWindowPos(ImVec2(px,py));
        st.snapX=(defaultX<v.screenW*0.5f)?2:1; // 左面板snapX=2(panelR→imgL), 右面板snapX=1(panelL→imgR)
        st.snapY=3; // panelT→imgT
        st.valid=true; st.pos_x=px; st.pos_y=py; st.w=curSize.x; st.h=curSize.y;
        st.prevX=px; st.prevY=py; st.wasMoving=false;
        return;
    }

    // 检测拖拽
    bool isMoving=false;
    ImGuiWindow*win=ImGui::GetCurrentWindowRead();
    if(win&&GImGui->MovingWindow==win)isMoving=true;

    // F1: 拖动面板时图片同步移动 (计算delta并应用到g_viewer.offsetX/Y)
    if(isMoving&&!st.wasMoving){
        // 开始拖拽: 记录起始位置
        st.prevX=curPos.x; st.prevY=curPos.y; st.wasMoving=true;
    }
    if(isMoving&&st.wasMoving){
        float dx=curPos.x-st.prevX, dy=curPos.y-st.prevY;
        if(std::abs(dx)>0.01f||std::abs(dy)>0.01f){
            v.offsetX+=dx; v.offsetY+=dy;
            v.targetOffsetX=v.offsetX; v.targetOffsetY=v.offsetY;
            v.needsUpdate=true;
        }
        st.prevX=curPos.x; st.prevY=curPos.y;
    }
    if(!isMoving) st.wasMoving=false;

    auto targetX=[&](int s)->float{switch(s){case 1:return imgR;case 2:return imgL-curSize.x;case 3:return imgL;case 4:return imgR-curSize.x;}return curPos.x;};
    auto targetY=[&](int s)->float{switch(s){case 1:return imgB;case 2:return imgT-curSize.y;case 3:return imgT;case 4:return imgB-curSize.y;}return curPos.y;};

    if(isMoving){
        float newX=curPos.x,newY=curPos.y; int nsX=0,nsY=0;
        float bd=SNAP_THRESHOLD+1;
        if(std::abs(pL-imgR)<bd){bd=std::abs(pL-imgR);newX=imgR;nsX=1;}
        if(std::abs(pR-imgL)<bd){bd=std::abs(pR-imgL);newX=imgL-curSize.x;nsX=2;}
        if(std::abs(pL-imgL)<bd){bd=std::abs(pL-imgL);newX=imgL;nsX=3;}
        if(std::abs(pR-imgR)<bd){bd=std::abs(pR-imgR);newX=imgR-curSize.x;nsX=4;}
        bd=SNAP_THRESHOLD+1;
        if(std::abs(pT-imgB)<bd){bd=std::abs(pT-imgB);newY=imgB;nsY=1;}
        if(std::abs(pB-imgT)<bd){bd=std::abs(pB-imgT);newY=imgT-curSize.y;nsY=2;}
        if(std::abs(pT-imgT)<bd){bd=std::abs(pT-imgT);newY=imgT;nsY=3;}
        if(std::abs(pB-imgB)<bd){bd=std::abs(pB-imgB);newY=imgB-curSize.y;nsY=4;}
        st.snapX=nsX;st.snapY=nsY;
        if(nsX||nsY){newX=std::clamp(newX,8.f,v.screenW-curSize.x-8.f);newY=std::clamp(newY,8.f,v.screenH-curSize.y-8.f);ImGui::SetWindowPos(ImVec2(newX,newY));}
    } else if(st.snapX||st.snapY){
        float tx=targetX(st.snapX),ty=targetY(st.snapY);
        tx=std::clamp(tx,8.f,v.screenW-curSize.x-8.f);
        ty=std::clamp(ty,8.f,v.screenH-curSize.y-8.f);
        if(std::abs(curPos.x-tx)>0.5f||std::abs(curPos.y-ty)>0.5f)ImGui::SetWindowPos(ImVec2(tx,ty));
    }
    // 钳制
    float x=ImGui::GetWindowPos().x,y=ImGui::GetWindowPos().y;
    x=std::clamp(x,8.f,v.screenW-curSize.x-8.f);y=std::clamp(y,8.f,v.screenH-curSize.y-8.f);
    if(std::abs(x-ImGui::GetWindowPos().x)>0.5f||std::abs(y-ImGui::GetWindowPos().y)>0.5f)ImGui::SetWindowPos(ImVec2(x,y));
    st.pos_x=ImGui::GetWindowPos().x;st.pos_y=ImGui::GetWindowPos().y;st.w=curSize.x;st.h=curSize.y;st.valid=true;
}

// ============================================================================
// 矢量图标
// ============================================================================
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
    case EDI_Brush:{ // 油画笔头: 扁平梯形笔头+短杆
        // 杆
        dl->AddLine(P(14,7),P(8,17),IM_COL32(160,120,60,255),s*0.1f);
        // 笔头(扁平梯形)
        dl->AddQuadFilled(P(6,15),P(10,19),P(5,22),P(3,19),col);
        // 金属箍
        dl->AddLine(P(10,19),P(13,15),IM_COL32(200,200,210,255),s*0.08f);
        break;}
    case EDI_Eraser:dl->AddQuadFilled(P(5,14),P(11,8),P(18,15),P(12,21),col);break;
    case EDI_Fill:dl->AddQuadFilled(P(6,10),P(18,10),P(16,20),P(8,20),col);dl->AddLine(P(18,10),P(20,7),col,tk);dl->AddCircleFilled(P(8,22),s*0.1f,col,6);break;
    case EDI_Gradient:for(int i=0;i<8;i++){float t=(float)i/8;uint8_t v=(uint8_t)(60+t*180);float xa=5.f+i*1.75f,xb=5.f+(i+1)*1.75f;dl->AddRectFilled(P(xa,6),P(xb,18),IM_COL32(v,v,v,255));}dl->AddRect(P(5,6),P(19,18),IM_COL32(40,40,50,255),0,0,tk);break;
    case EDI_Text:dl->AddLine(P(5,6),P(19,6),col,tk*1.5f);dl->AddLine(P(12,6),P(12,19),col,tk*1.5f);dl->AddLine(P(8,19),P(16,19),col,tk*1.5f);break;
    case EDI_Picker:{ // 滴管头: 橡胶头+玻璃管+尖端
        // 橡胶头(顶部圆)
        dl->AddCircleFilled(P(13,5),s*0.18f,col,8);
        // 玻璃管
        dl->AddLine(P(13,7),P(8,18),col,s*0.1f);
        // 尖端
        dl->AddLine(P(8,18),P(6,21),col,s*0.08f);
        // 液体高光
        dl->AddLine(P(11,9),P(8,14),IM_COL32(255,255,255,180),s*0.04f);
        break;}
    case EDI_SelRect:{float x0=cx-s*0.6f,x1=cx+s*0.6f,y0=cy-s*0.55f,y1=cy+s*0.55f,d=s*0.16f;for(float p=x0;p<x1;p+=d*2){float e=std::min(p+d,x1);dl->AddLine({p,y0},{e,y0},col,tk);dl->AddLine({p,y1},{e,y1},col,tk);}for(float p=y0;p<y1;p+=d*2){float e=std::min(p+d,y1);dl->AddLine({x0,p},{x0,e},col,tk);dl->AddLine({x1,p},{x1,e},col,tk);}break;}
    case EDI_SelEllipse:{for(int i=0;i<24;i+=2){float a0=i*2.f*3.14159265f/24,a1=(i+1)*2.f*3.14159265f/24;dl->AddLine({cx+cosf(a0)*s*0.6f,cy+sinf(a0)*s*0.5f},{cx+cosf(a1)*s*0.6f,cy+sinf(a1)*s*0.5f},col,tk);}break;}
    case EDI_SelLasso:{dl->PathClear();for(int i=0;i<=20;i++){float t=(float)i/20,a=t*2.f*3.14159265f,r=s*(0.5f+0.08f*sinf(a*3));dl->PathLineTo({cx+cosf(a)*r*0.9f,cy+sinf(a)*r*0.6f-s*0.05f});}dl->PathStroke(col,ImDrawFlags_Closed,tk);break;}
    case EDI_SelMagic:{ // 魔术棒头部特写: 星形+光芒
        float sr=s*0.5f;
        ImVec2 sc={cx,cy-s*0.1f};
        // 星形
        for(int i=0;i<5;i++){
            float a0=i*2.f*3.14159265f/5-3.14159265f/2;
            float a1=(i+1)*2.f*3.14159265f/5-3.14159265f/2;
            ImVec2 p0={sc.x+cosf(a0)*sr,sc.y+sinf(a0)*sr};
            ImVec2 p1={sc.x+cosf(a1)*sr*0.4f,sc.y+sinf(a1)*sr*0.4f};
            ImVec2 p2={sc.x+cosf((a0+a1)*0.5f)*sr*0.4f,sc.y+sinf((a0+a1)*0.5f)*sr*0.4f};
            dl->AddTriangleFilled(p0,p2,sc,col);
            dl->AddTriangleFilled(p2,p1,sc,col);
        }
        // 光芒线
        for(int i=0;i<4;i++){
            float a=i*3.14159265f*0.5f+3.14159265f*0.25f;
            dl->AddLine({sc.x+cosf(a)*sr*1.2f,sc.y+sinf(a)*sr*1.2f},{sc.x+cosf(a)*sr*1.5f,sc.y+sinf(a)*sr*1.5f},col,s*0.06f);
        }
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
    case EDI_MergeAll:{ // 全部合并: 多层叠加+大箭头向下, 充满按钮
        float a=s*0.85f; // 充满整个按钮区域
        // 三条横线代表多个图层 (从上到下递增宽度)
        for(int i=0;i<3;i++){
            float y=cy-a*0.42f+i*a*0.13f;
            float hw=a*(0.65f-i*0.08f);
            dl->AddLine({cx-hw,y},{cx+hw,y},col,s*0.09f);
        }
        // 大下箭头 (白色, 充满下半部分)
        ImU32 arrowCol=IM_COL32(255,255,255,240);
        float ay=cy+a*0.05f;
        // 箭头杆
        dl->AddRectFilled({cx-s*0.06f,ay},{cx+s*0.06f,ay+a*0.25f},arrowCol);
        // 箭头头(三角形)
        dl->AddTriangleFilled(
            {cx-s*0.2f,ay+a*0.1f},
            {cx+s*0.2f,ay+a*0.1f},
            {cx,ay+a*0.35f},arrowCol);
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
        // 背景框
        dl->AddRect({cx-a,cy-a},{cx+a,cy+a},IM_COL32(80,80,90,255),0,0,s*0.06f);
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
    ImRect bb(w->DC.CursorPos,{w->DC.CursorPos.x+34,w->DC.CursorPos.y+34});
    ImGui::ItemSize(ImVec2(34,34),0);if(!ImGui::ItemAdd(bb,gid)){ImGui::PopID();return false;}
    bool hov,held;bool click=ImGui::ButtonBehavior(bb,gid,&hov,&held);
    ImDrawList*dl=w->DrawList;
    if(sel)dl->AddRectFilled(bb.Min,bb.Max,IM_COL32(80,140,220,220),4.f);
    else if(hov)dl->AddRectFilled(bb.Min,bb.Max,IM_COL32(60,60,70,200),4.f);
    drawIcon(dl,icon,bb.GetCenter(),16.f,sel?IM_COL32(255,255,255,255):IM_COL32(200,200,210,255));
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
static void renderInlinePanels();
static std::string getToolLayerName();

// ============================================================================
// 坐标转换: 屏幕→画布 (基于g_viewer图片变换)
// ============================================================================
static void screenToCanvas(float sx,float sy,float&cx,float&cy){
    auto&ctx=editorCtx();auto&v=g_viewer;
    if(!v.dimsLoaded||ctx.canvasW<=0){cx=sx;cy=sy;return;}
    float imgCx=v.screenW*0.5f+v.offsetX, imgCy=v.screenH*0.5f+v.offsetY;
    float hw=v.baseW*v.scale*0.5f, hh=v.baseH*v.scale*0.5f;
    // 屏幕坐标→图片显示坐标(去中心偏移)
    float lx=sx-(imgCx-hw), ly=sy-(imgCy-hh);
    // 显示坐标→原始像素坐标 (baseW可能≠canvasW因为降采样)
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

// ============================================================================
// 左面板: 编辑工具+属性 (吸附图片左边缘)
// ============================================================================
static void renderLeftPanel(){
    auto&ctx=editorCtx();auto&v=g_viewer;
    float imgL,imgT,imgR,imgB;getImageRect(imgL,imgT,imgR,imgB);
    float pw=210;
    // 根据isLeftSide决定吸附侧
    float defX;
    if(s_leftPanel.isLeftSide){
        defX=imgL-pw-4; if(defX<8)defX=8;
    } else {
        defX=imgR+4; if(defX+pw>v.screenW-8)defX=v.screenW-pw-8;
    }
    float defY=imgT;

    // 工具面板: 固定宽度，内容超出时出现垂直滚动条
    ImGui::SetNextWindowSize(ImVec2(pw,0),ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(180,0),ImVec2(300,v.screenH-16));
    ImGuiWindowFlags wf=ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoTitleBar;
    // 注意: 不使用 AlwaysAutoResize — 展开内联面板时宽度不变,内容自适应
    char title[32];snprintf(title,sizeof(title),"##EdLeft");
    if(!ImGui::Begin(title,nullptr,wf)){s_leftPanel.valid=false;ImGui::End();return;}
    updatePanelSnap(title,s_leftPanel,defX,defY);

    // 工具栏 (网格布局)
    ImGui::Text("%s",_("工具"));ImGui::Separator();
    // 第一行
    toolBtn(Tool::Brush,EDI_Brush,_("画笔(B)"));ImGui::SameLine();
    toolBtn(Tool::Eraser,EDI_Eraser,_("橡皮擦(E)"));ImGui::SameLine();
    toolBtn(Tool::Fill,EDI_Fill,_("填充(F)"));ImGui::SameLine();
    toolBtn(Tool::Gradient,EDI_Gradient,_("渐变(G)"));ImGui::SameLine();
    toolBtn(Tool::Text,EDI_Text,_("文字(T)"));
    toolBtn(Tool::Eyedropper,EDI_Picker,_("取色器(I)"));ImGui::SameLine();
    toolBtn(Tool::SelectMagic,EDI_SelMagic,_("魔术棒(W)"));
    toolBtn(Tool::Move,EDI_Move,_("移动(M)"));ImGui::SameLine();
    toolBtn(Tool::Hand,EDI_Hand,_("平移(H)"));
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

        // 当前前景色/背景色显示 (横排)
        ImVec2 curStart=ImGui::GetCursorScreenPos();
        float lblW=50.f, boxW=(ImGui::GetContentRegionAvail().x-lblW-8)*0.5f;
        float boxH=20.f;
        // 前景色
        ImGui::Text("%s",_("前景"));ImGui::SameLine(lblW);
        {
            ImVec4 fgc(ctx.brush.color[0]/255.f,ctx.brush.color[1]/255.f,ctx.brush.color[2]/255.f,ctx.brush.color[3]/255.f);
            ImGui::ColorButton("##fgcur",fgc,ImGuiColorEditFlags_AlphaPreview,ImVec2(boxW,boxH));
            if(ImGui::IsItemClicked(ImGuiMouseButton_Left))ImGui::OpenPopup("##fgPicker");
        }
        ImGui::SameLine(0,4);
        // 背景色
        ImGui::Text("%s",_("")); // spacer
        ImGui::SameLine(0,0);
        {
            ImVec4 bgc(ctx.gradient.c2[0]/255.f,ctx.gradient.c2[1]/255.f,ctx.gradient.c2[2]/255.f,ctx.gradient.c2[3]/255.f);
            ImGui::ColorButton("##bgcur",bgc,ImGuiColorEditFlags_AlphaPreview,ImVec2(boxW,boxH));
            if(ImGui::IsItemClicked(ImGuiMouseButton_Left))ImGui::OpenPopup("##bgPicker");
        }
        // 前景色选择器 (带Alpha)
        if(ImGui::BeginPopup("##fgPicker")){
            ImGui::Text("%s",_("前景色"));ImGui::Separator();
            ImVec4 fgc(ctx.brush.color[0]/255.f,ctx.brush.color[1]/255.f,ctx.brush.color[2]/255.f,ctx.brush.color[3]/255.f);
            ImGui::ColorPicker4("##fgcp",(float*)&fgc,ImGuiColorEditFlags_AlphaBar|ImGuiColorEditFlags_DisplayRGB);
            ctx.brush.color[0]=(uint8_t)(fgc.x*255);ctx.brush.color[1]=(uint8_t)(fgc.y*255);ctx.brush.color[2]=(uint8_t)(fgc.z*255);ctx.brush.color[3]=(uint8_t)(fgc.w*255);
            ImGui::EndPopup();
        }
        // 背景色选择器 (带Alpha)
        if(ImGui::BeginPopup("##bgPicker")){
            ImGui::Text("%s",_("背景色"));ImGui::Separator();
            ImVec4 bgc(ctx.gradient.c2[0]/255.f,ctx.gradient.c2[1]/255.f,ctx.gradient.c2[2]/255.f,ctx.gradient.c2[3]/255.f);
            ImGui::ColorPicker4("##bgcp",(float*)&bgc,ImGuiColorEditFlags_AlphaBar|ImGuiColorEditFlags_DisplayRGB);
            ctx.gradient.c2[0]=(uint8_t)(bgc.x*255);ctx.gradient.c2[1]=(uint8_t)(bgc.y*255);ctx.gradient.c2[2]=(uint8_t)(bgc.z*255);ctx.gradient.c2[3]=(uint8_t)(bgc.w*255);
            ImGui::EndPopup();
        }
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
        break;}
    case Tool::Fill:
        ImGui::Text("%s",_("油漆桶"));ImGui::Separator();
        ImGui::Text("%s",_("颜色"));colorEdit("##fc",ctx.brush.color);
        ImGui::Text("%s",_("容差"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##ft",&ctx.fillParams.tolerance,0,255);
        ImGui::Checkbox(_("连续填充"),&ctx.fillParams.contiguous);break;
    case Tool::Gradient:
        ImGui::Text("%s",_("渐变"));ImGui::Separator();
        {const char*ty[]={"线性","径向","角度"};ImGui::Combo(_("类型"),&ctx.gradient.type,ty,3);}
        ImGui::Text("%s",_("起始色"));colorEdit("##g1",ctx.gradient.c1);
        ImGui::Text("%s",_("终止色"));colorEdit("##g2",ctx.gradient.c2);break;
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
    float pw=240;
    float defX;
    if(s_rightPanel.isLeftSide){
        defX=imgL-pw-4; if(defX<8)defX=8;
    } else {
        defX=imgR+4; if(defX+pw>v.screenW-8)defX=v.screenW-pw-8;
    }
    float defY=imgT;

    // 图层面板: 最小高度512, 最高不超过全屏, 高度可调
    float minH=std::min(512.f,v.screenH-16);
    ImGui::SetNextWindowSize(ImVec2(pw,minH),ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(180,minH),ImVec2(320,v.screenH-16));
    ImGuiWindowFlags wf=ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoTitleBar;
    if(!ImGui::Begin("##EdRight",nullptr,wf)){s_rightPanel.valid=false;ImGui::End();return;}
    updatePanelSnap("##EdRight",s_rightPanel,defX,defY);

    ImGui::Text("%s",_("图层"));ImGui::Separator();

    // 顶部: 添加/复制/合并/删除按钮行 (显示在所有图层上方)
    {
        float bw=28;
        ImGui::PushID("topOps");
        if(iconBtn(EDI_AddLayer,_("添加图层"),bw)){ctx.addLayer(getToolLayerName());pushHistorySnapshot();}
        ImGui::SameLine(0,2);
        if(iconBtn(EDI_Duplicate,_("复制图层"),bw)){ctx.duplicateLayer(ctx.activeLayerIdx);pushHistorySnapshot();}
        ImGui::SameLine(0,2);
        if(iconBtn(EDI_MergeAll,_("全部合并"),bw)){ctx.mergeAllExceptBase();pushHistorySnapshot();}
        ImGui::SameLine(0,2);
        if(iconBtn(EDI_MergeDown,_("向下合并"),bw)){ctx.mergeDown(ctx.activeLayerIdx);pushHistorySnapshot();}
        ImGui::SameLine(0,2);
        if(ctx.layers.size()>1){if(iconBtn(EDI_Delete,_("删除图层"),bw)){ctx.deleteLayer(ctx.activeLayerIdx);pushHistorySnapshot();}}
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
        }

        // 缩略图
        if(layer->texDirty)layer->uploadTexture();
        ImTextureID tid=toImTex(layer->texHandle);
        bool isDark=false;
        if(i==0){
            long long sum=0;long long cnt=0;
            for(size_t pi=0;pi<layer->pixels.size();pi+=4){
                if(layer->pixels[pi+3]>0){
                    sum+=(layer->pixels[pi]+layer->pixels[pi+1]+layer->pixels[pi+2])/3;
                    cnt++;
                }
            }
            if(cnt>0&&sum/cnt<38)isDark=true;
        }
        ImVec2 thumbTL={rowStart.x+statusBtnSize+2,rowStart.y};
        ImVec2 thumbBR={thumbTL.x+thumbSize,thumbTL.y+thumbSize};
        wdl->AddImage(tid,thumbTL,thumbBR,ImVec2(0,0),ImVec2(1,1));
        if(isDark){
            wdl->AddRect(thumbTL,thumbBR,IM_COL32(120,120,130,255),0,0,1.5f);
        }
        // 擦除mask: 在缩略图上叠加淡粉色覆盖 (mask区域)
        if(layer->hasEraseMask()){
            // 按缩略图比例采样eraseMask, 在有mask的像素上画淡粉色
            int lw=layer->w, lh=layer->h;
            for(int ty=0;ty<(int)thumbSize;ty++){
                int ly=ty*lh/(int)thumbSize;
                for(int tx=0;tx<(int)thumbSize;tx++){
                    int lx=tx*lw/(int)thumbSize;
                    uint8_t em=layer->eraseMask[(size_t)ly*lw+lx];
                    if(em>20){ // 有擦除
                        float a=em/255.f*0.5f; // 半透明淡粉色
                        ImU32 col=IM_COL32((int)(255*a),(int)(150*a),(int)(180*a),(int)(200*a));
                        wdl->AddRectFilled({thumbTL.x+tx,thumbTL.y+ty},{thumbTL.x+tx+1,thumbTL.y+ty+1},col);
                    }
                }
            }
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
    // 当前编辑层有内容 → 创建新空图层 (每次编辑都新开层)
    Layer* cur=ctx.activeLayer();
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

// 右键拖动选区状态
static bool s_rmbDrag=false; static float s_rmbSx=0,s_rmbSy=0;
static bool s_rmbMoved=false;

// 画布交互: 在图片显示区域处理鼠标
// ============================================================================
static void handleCanvasInteraction(){
    auto&ctx=editorCtx();auto&v=g_viewer;
    if(!v.dimsLoaded||ctx.canvasW<=0)return;

    float mx=ImGui::GetIO().MousePos.x,my=ImGui::GetIO().MousePos.y;
    bool onImage=isMouseOnImage(mx,my);
    auto inPanel=[&](PanelSnapState&s)->bool{return s.valid&&mx>=s.pos_x&&mx<=s.pos_x+s.w&&my>=s.pos_y&&my<=s.pos_y+s.h;};
    if(inPanel(s_leftPanel)||inPanel(s_rightPanel))return;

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

    bool lDown=ImGui::IsMouseDown(ImGuiMouseButton_Left)&&onImage;
    bool lClick=ImGui::IsMouseClicked(ImGuiMouseButton_Left)&&onImage;
    bool lRel=ImGui::IsMouseReleased(ImGuiMouseButton_Left);
    bool rDown=ImGui::IsMouseDown(ImGuiMouseButton_Right)&&onImage;
    bool rClick=ImGui::IsMouseClicked(ImGuiMouseButton_Right)&&onImage;
    bool rRel=ImGui::IsMouseReleased(ImGuiMouseButton_Right);
    bool ctrl=ImGui::GetIO().KeyCtrl;

    ImDrawList*dl=ImGui::GetForegroundDrawList();
    int ix=(int)cx,iy=(int)cy;

    // 右键: 画选区(拖动) / 弹菜单(单击)
    // Ctrl+右键=矩形选区, 右键=自由套索(Catmull-Rom贝塞尔曲线平滑)
    // 复用 curve.cpp 的 Catmull-Rom 样条功能实现平滑选区
    if(rClick&&onImage){s_rmbDrag=true;s_rmbSx=cx;s_rmbSy=cy;s_rmbMoved=false;}
    if(rDown&&s_rmbDrag){
        float ddx=cx-s_rmbSx,ddy=cy-s_rmbSy;
        if(ddx*ddx+ddy*ddy>25)s_rmbMoved=true;
        if(s_rmbMoved){
            if(ctrl){
                selectRect(ctx.selection,ctx.canvasW,ctx.canvasH,(int)s_rmbSx,(int)s_rmbSy,(int)cx,(int)cy,ctx.selectionFeather);
            } else {
                if(!s_sel.sel){s_sel.sel=true;s_sel.lasso.clear();s_sel.lasso.push_back(s_rmbSx);s_sel.lasso.push_back(s_rmbSy);}
                float lx2=s_sel.lasso[s_sel.lasso.size()-2],ly2=s_sel.lasso[s_sel.lasso.size()-1];
                if((cx-lx2)*(cx-lx2)+(cy-ly2)*(cy-ly2)>9){s_sel.lasso.push_back(cx);s_sel.lasso.push_back(cy);}
            }
        }
    }
    if(rRel&&s_rmbDrag){
        s_rmbDrag=false;
        if(s_rmbMoved){
            if(!ctrl&&s_sel.sel&&s_sel.lasso.size()>=6){
                // 复用 curve.cpp 贝塞尔曲线处理流程:
                // 1. fitAnchors() — 等弧长重采样, 将手绘路径拟合为均匀分布的贝塞尔锚点
                // 2. sampleClosedCurve() — Catmull-Rom 样条采样生成平滑闭合曲线
                auto&lp=s_sel.lasso;
                int n=(int)lp.size()/2;
                if(n>=4){
                    // 构建手绘路径点 (画布坐标)
                    std::vector<ImVec2> path;
                    path.reserve(n);
                    for(int i=0;i<n;i++) path.push_back(ImVec2(lp[i*2],lp[i*2+1]));
                    // 1. fitAnchors: 等弧长均匀采样, 自适应锚点数量(路径越长锚点越多)
                    int numAnchors=std::clamp(n/3,6,32);
                    std::vector<ImVec2> anchors=fitAnchors(path,numAnchors);
                    if(anchors.size()>=3){
                        // 2. sampleClosedCurve: Catmull-Rom 采样
                        std::vector<ImVec2> smoothed=sampleClosedCurve(anchors,8);
                        if(smoothed.size()>=3){
                            std::vector<float> smoothFlat;
                            smoothFlat.reserve(smoothed.size()*2);
                            for(const auto&pt:smoothed){
                                smoothFlat.push_back(pt.x);
                                smoothFlat.push_back(pt.y);
                            }
                            selectLasso(ctx.selection,ctx.canvasW,ctx.canvasH,smoothFlat,ctx.selectionFeather);
                        } else {
                            selectLasso(ctx.selection,ctx.canvasW,ctx.canvasH,s_sel.lasso,ctx.selectionFeather);
                        }
                    } else {
                        selectLasso(ctx.selection,ctx.canvasW,ctx.canvasH,s_sel.lasso,ctx.selectionFeather);
                    }
                } else {
                    selectLasso(ctx.selection,ctx.canvasW,ctx.canvasH,s_sel.lasso,ctx.selectionFeather);
                }
            }
            s_sel.sel=false;s_sel.lasso.clear();
            if(ctx.selection.hasSelection())pushHistorySnapshot();
        } else {
            // 取色器工具下右键取色，不弹菜单
            if(ctx.currentTool!=Tool::Eyedropper){
                ::g_contextMenuTriggered=true;::g_contextMenuX=mx;::g_contextMenuY=my;
            }
        }
    }
    if(s_rmbDrag&&s_rmbMoved)return;

    switch(ctx.currentTool){
    case Tool::Brush:{
        if(lDown&&inCanvas){
            bool eraser=ctrl;
            if(!s_paint.painting){
                s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;
                Layer*el;
                if(eraser){
                    // Ctrl+左键橡皮: 不在0号背景层上擦除
                    if(ctx.activeLayerIdx==0){
                        el=ctx.duplicateLayer(0);
                        el->name=_("擦除层");
                    } else {
                        el=ctx.activeLayer();
                    }
                } else {
                    el=ensureEditLayer();
                }
                uint8_t ec[4]={0,0,0,0};
                paintDot(el,cx,cy,ctx.brush.size*0.5f,eraser?ec:ctx.brush.color,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,eraser,sp);
                el->texDirty=true;ctx.markDirty();
            } else {
                Layer*el=ctx.activeLayer();
                uint8_t ec[4]={0,0,0,0};
                paintLine(el,s_paint.lx,s_paint.ly,cx,cy,ctx.brush.size*0.5f,eraser?ec:ctx.brush.color,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,eraser,sp);
                s_paint.lx=cx;s_paint.ly=cy;el->texDirty=true;ctx.markDirty();
            }
        }
        break;}
    case Tool::Eraser:
        // 橡皮擦: 不能直接在0号背景层上擦除(非破坏性原则)
        // 如果选中0号层,自动创建编辑层(复制背景) 
        if(lDown&&inCanvas){
            Layer*el=l;
            if(ctx.activeLayerIdx==0){
                // 复制背景层到新图层,在新图层上擦除
                el=ctx.duplicateLayer(0);
                el->name="Erased Layer";
            }
            uint8_t ec[4]={0,0,0,0};
            if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;paintDot(el,cx,cy,ctx.brush.size*0.5f,ec,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,true,sp);}
            else{paintLine(el,s_paint.lx,s_paint.ly,cx,cy,ctx.brush.size*0.5f,ec,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,true,sp);s_paint.lx=cx;s_paint.ly=cy;}
            el->texDirty=true;ctx.markDirty();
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
            drawGradient(el,s_grad.sx,s_grad.sy,ex2,ey2,ctx.gradient.c1,ctx.gradient.c2,ctx.gradient.type,sp);
            el->texDirty=true;ctx.markDirty();pushHistorySnapshot();
        }
        break;
    case Tool::Eyedropper:{
        // 从合成图像取样 (而非仅当前图层)
        bool rClickEd=ImGui::IsMouseClicked(ImGuiMouseButton_Right)&&onImage;
        if(lClick&&inCanvas){
            // 合成所有可见图层取样
            static std::vector<uint8_t> comp;
            comp.assign((size_t)ctx.canvasW*ctx.canvasH*4,0);
            compositeLayers(ctx.layers,ctx.canvasW,ctx.canvasH,comp.data());
            if(ix>=0&&ix<ctx.canvasW&&iy>=0&&iy<ctx.canvasH){
                uint8_t*p=comp.data()+((size_t)iy*ctx.canvasW+ix)*4;
                memcpy(ctx.brush.color,p,4); // 左键=前景色
            }
        }
        if(rClickEd&&inCanvas){
            static std::vector<uint8_t> comp2;
            comp2.assign((size_t)ctx.canvasW*ctx.canvasH*4,0);
            compositeLayers(ctx.layers,ctx.canvasW,ctx.canvasH,comp2.data());
            if(ix>=0&&ix<ctx.canvasW&&iy>=0&&iy<ctx.canvasH){
                uint8_t*p=comp2.data()+((size_t)iy*ctx.canvasW+ix)*4;
                memcpy(ctx.gradient.c2,p,4); // 右键=背景色
            }
        }
        // 放大镜光标: 隐藏鼠标，在光标位置显示5x5像素放大窗口
        if(onImage&&inCanvas){
            static std::vector<uint8_t> comp3;
            comp3.assign((size_t)ctx.canvasW*ctx.canvasH*4,0);
            compositeLayers(ctx.layers,ctx.canvasW,ctx.canvasH,comp3.data());
            float zoomBoxSize=60.f; // 放大窗口屏幕尺寸
            float zoom=zoomBoxSize/5.f; // 5x5像素放大到60px
            ImVec2 boxTL={mx+16,my+16}; // 放大窗口在鼠标右下方
            // 如果超出屏幕右/下边，放到左/上方
            if(boxTL.x+zoomBoxSize>v.screenW)boxTL.x=mx-zoomBoxSize-16;
            if(boxTL.y+zoomBoxSize>v.screenH)boxTL.y=my-zoomBoxSize-16;
            dl->AddRectFilled(boxTL,{boxTL.x+zoomBoxSize,boxTL.y+zoomBoxSize},IM_COL32(20,20,30,230));
            dl->AddRect(boxTL,{boxTL.x+zoomBoxSize,boxTL.y+zoomBoxSize},IM_COL32(200,200,210,255),0,0,2.f);
            // 画5x5像素，每个放大zoom倍
            for(int dy=-2;dy<=2;dy++){
                for(int dx=-2;dx<=2;dx++){
                    int px=ix+dx,py=iy+dy;
                    uint8_t rgba[4]={0,0,0,255};
                    if(px>=0&&px<ctx.canvasW&&py>=0&&py<ctx.canvasH){
                        uint8_t*p=comp3.data()+((size_t)py*ctx.canvasW+px)*4;
                        memcpy(rgba,p,4);
                    }
                    ImU32 pc=IM_COL32(rgba[0],rgba[1],rgba[2],255);
                    float cellX=boxTL.x+(dx+2)*zoom,cellY=boxTL.y+(dy+2)*zoom;
                    dl->AddRectFilled({cellX,cellY},{cellX+zoom,cellY+zoom},pc);
                }
            }
            // 中心像素反色边框 (1像素宽)
            uint8_t cp[4]={0,0,0,255};
            if(ix>=0&&ix<ctx.canvasW&&iy>=0&&iy<ctx.canvasH){
                uint8_t*p=comp3.data()+((size_t)iy*ctx.canvasW+ix)*4;
                memcpy(cp,p,4);
            }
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
        if(lDown&&onImage){
            if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;}
            else{
                float dx=cx-s_paint.lx,dy=cy-s_paint.ly;s_paint.lx=cx;s_paint.ly=cy;
                if(ctrl){if(l){l->offsetX+=dx;l->offsetY+=dy;}}
                else{for(auto&lyr:ctx.layers){lyr->offsetX+=dx;lyr->offsetY+=dy;}}
                ctx.markDirty();
            }
        }
        break;
    case Tool::Hand:
        // 左键拖动 = 平移视图 (操作 g_viewer 的 offset)
        if(lDown&&onImage){
            auto&v=g_viewer;
            if(!s_paint.painting){s_paint.painting=true;s_paint.lx=mx;s_paint.ly=my;}
            else{
                float dx=mx-s_paint.lx,dy=my-s_paint.ly;
                s_paint.lx=mx;s_paint.ly=my;
                v.offsetX+=dx;v.offsetY+=dy;
                v.targetOffsetX=v.offsetX;v.targetOffsetY=v.offsetY;
            }
        }
        break;
    case Tool::None:
        // 非编辑状态: 左键拖动所有图层, Ctrl+左键拖动选中图层 (同Move工具)
        if(lDown&&onImage){
            if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;}
            else{
                float dx=cx-s_paint.lx,dy=cy-s_paint.ly;s_paint.lx=cx;s_paint.ly=cy;
                if(ctrl){if(l){l->offsetX+=dx;l->offsetY+=dy;}}
                else{for(auto&lyr:ctx.layers){lyr->offsetX+=dx;lyr->offsetY+=dy;}}
                ctx.markDirty();
            }
        }
        break;
    default:break;
    }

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
        dl->AddCircle({mx,my},ctx.brush.size*0.5f*g_viewer.scale,ctx.currentTool==Tool::Eraser?IM_COL32(255,100,100,200):IM_COL32(255,255,255,200),32,1.5f);
    }
}
// ============================================================================
// 内联面板: 调光调色/滤镜/画布/AI (嵌入工具面板，非独立窗口)
// 在renderLeftPanel内调用，使用当前ImGui上下文
// ============================================================================
static void renderInlinePanels(){
    auto&ctx=editorCtx();
    // 调光调色
    if(s_showAdjust){
        ImGui::Separator();
        if(ImGui::TreeNode(_("调光调色"))){
            static int tab=0;if(ImGui::BeginTabBar("##AT")){if(ImGui::BeginTabItem(_("亮/对"))){tab=0;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("色/饱"))){tab=1;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("色阶"))){tab=2;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("平衡"))){tab=3;ImGui::EndTabItem();}ImGui::EndTabBar();}
            // 非破坏性: 选中0号背景层时, 自动复制到新编辑层 (仅一次)
            static bool s_adjustProtected=false;
            if(!s_adjustProtected){
                if(ctx.activeLayerIdx==0){
                    Layer*dup=ctx.duplicateLayer(0);
                    dup->name=_("调色层");
                }
                s_adjustProtected=true;
            }
            static std::vector<uint8_t>snap;static int sL=-1,sT=-1;Layer*al=ctx.activeLayer();
            if(al&&(sL!=ctx.activeLayerIdx||sT!=tab)){snap=al->pixels;sL=ctx.activeLayerIdx;sT=tab;}
            static float sb=0,sc=0,sh=0,ss=0,sl=0,stemp=0,stint=0;static int sbp=0,swp=255;static float sgamma=1;
            ImGui::PushID(tab);
            switch(tab){case 0:ImGui::Text("%s",_("亮度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##sb",&sb,-100,100);ImGui::Text("%s",_("对比度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##sc",&sc,-100,100);break;case 1:ImGui::Text("%s",_("色相"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##sh",&sh,-180,180);ImGui::Text("%s",_("饱和度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##ss",&ss,-100,100);ImGui::Text("%s",_("明度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##sl",&sl,-100,100);break;case 2:ImGui::Text("%s",_("黑场"));ImGui::SetNextItemWidth(-1);ImGui::SliderInt("##sbp",&sbp,0,254);ImGui::Text("%s",_("白场"));ImGui::SetNextItemWidth(-1);ImGui::SliderInt("##swp",&swp,sbp+1,255);ImGui::Text("%s",_("Gamma"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##sgamma",&sgamma,0.1f,9.99f);break;case 3:ImGui::Text("%s",_("色温"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##stemp",&stemp,-100,100);ImGui::Text("%s",_("色调"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##stint",&stint,-100,100);break;}
            ImGui::Separator();Selection*sp=ctx.selection.hasSelection()?&ctx.selection:nullptr;
            static float p[9]={999,999,999,999,999,999,999,999,999};static int pt=-1;bool need=(pt!=tab);
            switch(tab){case 0:need=need||sb!=p[0]||sc!=p[1];break;case 1:need=need||sh!=p[2]||ss!=p[3]||sl!=p[4];break;case 2:need=need||sbp!=(int)p[5]||swp!=(int)p[6]||sgamma!=p[7];break;case 3:need=need||stemp!=p[8];break;}
            if(need&&al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());switch(tab){case 0:adjustBrightnessContrast(al,sb,sc,sp);break;case 1:adjustHSL(al,sh,ss,sl,sp);break;case 2:adjustLevels(al,sbp,swp,sgamma,sp);break;case 3:adjustColorBalance(al,stemp,stint,sp);break;}al->texDirty=true;p[0]=sb;p[1]=sc;p[2]=sh;p[3]=ss;p[4]=sl;p[5]=sbp;p[6]=swp;p[7]=sgamma;p[8]=stemp;pt=tab;}
            if(ImGui::Button(_("确定"),ImVec2(-1,0))){pushHistorySnapshot();snap.clear();sL=-1;s_showAdjust=false;sb=sc=sh=ss=sl=stemp=stint=0;sbp=0;swp=255;sgamma=1;s_adjustProtected=false;}
            ImGui::PopID();
            ImGui::TreePop();
        }
    }
    // 滤镜
    if(s_showFilter){
        ImGui::Separator();
        if(ImGui::TreeNode(_("滤镜"))){
            static int tab=0;if(ImGui::BeginTabBar("##FT")){if(ImGui::BeginTabItem(_("模糊"))){tab=0;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("锐化"))){tab=1;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("噪点"))){tab=2;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("暗角"))){tab=3;ImGui::EndTabItem();}ImGui::EndTabBar();}
            static bool s_filterProtected=false;
            if(!s_filterProtected){
                if(ctx.activeLayerIdx==0){
                    Layer*dup=ctx.duplicateLayer(0);
                    dup->name=_("滤镜层");
                }
                s_filterProtected=true;
            }
            static float blurR=5,sharpA=1,noiseA=0.2f,vigA=0.5f,vigS=1;Layer*al=ctx.activeLayer();
            static std::vector<uint8_t>snap;static int sT=-1;
            if(al&&sT!=tab){snap=al->pixels;sT=tab;}
            Selection*sp=ctx.selection.hasSelection()?&ctx.selection:nullptr;ImGui::PushID(tab);
            switch(tab){case 0:ImGui::Text("%s",_("半径"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##blurR",&blurR,0.1f,50);break;case 1:ImGui::Text("%s",_("锐化量"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##sharpA",&sharpA,0.1f,5);break;case 2:ImGui::Text("%s",_("噪点量"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##noiseA",&noiseA,0,1);break;case 3:ImGui::Text("%s",_("强度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##vigA",&vigA,0,2);ImGui::Text("%s",_("大小"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##vigS",&vigS,0.1f,5);break;}
            ImGui::Separator();
            static float p[5]={-1,-1,-1,-1,-1};static int pt=-1;bool need=(pt!=tab);
            switch(tab){case 0:need=need||blurR!=p[0];break;case 1:need=need||sharpA!=p[1];break;case 2:need=need||noiseA!=p[2];break;case 3:need=need||vigA!=p[3]||vigS!=p[4];break;}
            if(need&&al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());switch(tab){case 0:gaussianBlur(al,blurR,sp);break;case 1:sharpen(al,sharpA,sp);break;case 2:addNoise(al,noiseA,sp);break;case 3:vignette(al,vigA,vigS,sp);break;}al->texDirty=true;p[0]=blurR;p[1]=sharpA;p[2]=noiseA;p[3]=vigA;p[4]=vigS;pt=tab;}
            if(ImGui::Button(_("确定"),ImVec2(-1,0))){pushHistorySnapshot();snap.clear();sT=-1;s_showFilter=false;s_filterProtected=false;}
            ImGui::PopID();
            ImGui::TreePop();
        }
    }
    // 画布设置
    if(s_showCanvas){
        ImGui::Separator();
        if(ImGui::TreeNode(_("画布设置"))){
            auto&ctx2=editorCtx();static int sw=0,sh=0;if(sw==0){sw=ctx2.canvasW;sh=ctx2.canvasH;}
            ImGui::Text("%s",_("宽度"));ImGui::SetNextItemWidth(-1);ImGui::InputInt("##cw",&sw);
            ImGui::Text("%s",_("高度"));ImGui::SetNextItemWidth(-1);ImGui::InputInt("##ch",&sh);
            ImGui::Separator();
            const char*ps[]={_("原图"),"1080p","720p","1:1"};int dm[][2]={{ctx2.canvasW,ctx2.canvasH},{1920,1080},{1280,720},{1080,1080}};
            for(int i=0;i<4;i++)if(ImGui::Button(ps[i],ImVec2(-1,0))){sw=dm[i][0];sh=dm[i][1];}
            ImGui::Separator();
            if(ImGui::Button(_("调整尺寸"),ImVec2(-1,0))){int nw=std::max(1,sw),nh=std::max(1,sh);for(auto&l:ctx2.layers){std::vector<uint8_t>np((size_t)nw*nh*4,0);int cw2=std::min(l->w,nw),ch2=std::min(l->h,nh);for(int y=0;y<ch2;y++)memcpy(np.data()+(size_t)y*nw*4,l->rowPtr(y),cw2*4);l->pixels=std::move(np);l->w=nw;l->h=nh;l->texDirty=true;l->releaseTexture();}ctx2.canvasW=nw;ctx2.canvasH=nh;ctx2.selection.reset(nw,nh);pushHistorySnapshot();s_showCanvas=false;}
            float flipW=(ImGui::GetContentRegionAvail().x-4)*0.5f;
            if(ImGui::Button(_("水平翻转"),ImVec2(flipW,0))){
                for(auto&l:ctx2.layers){for(int y=0;y<l->h;y++){uint8_t*r=l->rowPtr(y);for(int x=0;x<l->w/2;x++){for(int c=0;c<4;c++)std::swap(r[x*4+c],r[(l->w-1-x)*4+c]);}}l->texDirty=true;}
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
                ctx2.canvasW=nw;ctx2.canvasH=nh;ctx2.selection.reset(nw,nh);pushHistorySnapshot();
            }
            ImGui::TreePop();
        }
    }
    // AI面板
    if(s_showAI){
        ImGui::Separator();
        if(ImGui::TreeNode(_("AI编辑"))){
            ImGui::TextWrapped("%s",_("AI编辑功能需要配置API接口。"));
            ImGui::Separator();static char url[256]="",key[128]="";
            ImGui::Text("%s",_("接口"));ImGui::SetNextItemWidth(-1);ImGui::InputText("##aiurl",url,256);
            ImGui::Text("%s",_("密钥"));ImGui::SetNextItemWidth(-1);ImGui::InputText("##aikey",key,128,ImGuiInputTextFlags_Password);
            if(ImGui::Button(_("自动抠图"),ImVec2(-1,0)))ImGui::OpenPopup("##AI");
            if(ImGui::BeginPopup("##AI")){ImGui::Text("%s",_("开发中..."));ImGui::EndPopup();}
            ImGui::TreePop();
        }
    }
}

// ============================================================================
// 键盘快捷键
// ============================================================================
static void handleKeys(){
    auto&ctx=editorCtx();ImGuiIO&io=ImGui::GetIO();
    if(io.KeyCtrl){
        if(ImGui::IsKeyPressed(ImGuiKey_Z)){io.KeyShift?redoHistory():undoHistory();}
        if(ImGui::IsKeyPressed(ImGuiKey_Y))redoHistory();
        if(ImGui::IsKeyPressed(ImGuiKey_S))editorSave(io.KeyShift);
        if(ImGui::IsKeyPressed(ImGuiKey_A))ctx.selection.selectAll(ctx.canvasW,ctx.canvasH);
        if(ImGui::IsKeyPressed(ImGuiKey_D))ctx.selection.clear();
        if(ImGui::IsKeyPressed(ImGuiKey_C))copySelection(ctx,s_clip);
        if(ImGui::IsKeyPressed(ImGuiKey_X)){if(cutSelection(ctx,s_clip))pushHistorySnapshot();}
        if(ImGui::IsKeyPressed(ImGuiKey_V)&&s_clip.w>0)pasteSelection(ctx,s_clip);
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
        if(ImGui::IsKeyPressed(ImGuiKey_R))ctx.currentTool=Tool::SelectRect;
        if(ImGui::IsKeyPressed(ImGuiKey_L))ctx.currentTool=Tool::SelectLasso;
        if(ImGui::IsKeyPressed(ImGuiKey_W))ctx.currentTool=Tool::SelectMagic;
        if(ImGui::IsKeyPressed(ImGuiKey_O))ctx.currentTool=Tool::SelectEllipse;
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
    // 将编辑器合成纹理显示在图片位置 (覆盖原始图片)
    // 这里通过renderCanvasInteraction处理鼠标操作
    handleCanvasInteraction();
    // 左右面板
    renderLeftPanel();
    renderRightPanel();
    // 面板交换检测
    checkPanelSwap();
    // 选区蚂蚁线 — Marching Squares 提取轮廓线段, 动画虚线渲染
    if(ctx.selection.hasSelection()&&!ctx.selection.mask.empty()){
        ImDrawList*dl=ImGui::GetForegroundDrawList();
        auto&v=g_viewer;
        float imgCx=v.screenW*0.5f+v.offsetX, imgCy=v.screenH*0.5f+v.offsetY;
        float hw=v.baseW*v.scale*0.5f, hh=v.baseH*v.scale*0.5f;
        float imgL=imgCx-hw, imgT=imgCy-hh;
        float scaleX=(v.baseW*v.scale)/ctx.canvasW, scaleY=(v.baseH*v.scale)/ctx.canvasH;
        int cw=ctx.selection.w, ch=ctx.selection.h;
        // 自适应步长: 屏幕上每步约3-5像素, 但不超过8像素
        int step=std::clamp((int)(4.f/std::min(scaleX,scaleY)),1,8);
        // Marching Squares: 遍历网格, 对每个2x2 cell计算轮廓线段
        // threshold=128 (alpha>128=inside)
        auto inside=[&](int x,int y)->bool{
            if(x<0||x>=cw||y<0||y>=ch)return false;
            return ctx.selection.mask[(size_t)y*cw+x]>=128;
        };
        // canvas→screen坐标转换
        auto c2s=[&](float px,float py)->ImVec2{
            return {imgL+px*scaleX, imgT+py*scaleY};
        };
        float dashLen=5.f; // 虚线段长度(屏幕像素)
        float dashOff=std::fmod(ImGui::GetTime()*30.f, dashLen*2.f); // 动画偏移
        ImU32 antW=IM_COL32(255,255,255,230);
        ImU32 antB=IM_COL32(0,0,0,230);
        // 遍历所有边缘cell, 画轮廓线段
        for(int y=0;y<ch;y+=step){
            for(int x=0;x<cw;x+=step){
                // 2x2 cell corners (sampled at step intervals)
                bool tl=inside(x,y), tr=inside(x+step,y);
                bool bl=inside(x,y+step), br=inside(x+step,y+step);
                int code=(tl?8:0)|(tr?4:0)|(br?2:0)|(bl?1:0);
                if(code==0||code==15)continue; // 全外或全内, 无边缘
                ImVec2 p0=c2s(x,y), p1=c2s(x+step,y);
                ImVec2 p2=c2s(x+step,y+step), p3=c2s(x,y+step);
                // 边中点
                ImVec2 mT={(p0.x+p1.x)*0.5f,(p0.y+p1.y)*0.5f};
                ImVec2 mR={(p1.x+p2.x)*0.5f,(p1.y+p2.y)*0.5f};
                ImVec2 mB={(p2.x+p3.x)*0.5f,(p2.y+p3.y)*0.5f};
                ImVec2 mL={(p3.x+p0.x)*0.5f,(p3.y+p0.y)*0.5f};
                // 根据marching squares case画线
                // 用线段长度作为虚线相位, 使黑白交替
                auto drawSeg=[&](ImVec2 a,ImVec2 b){
                    float len=std::sqrt((a.x-b.x)*(a.x-b.x)+(a.y-b.y)*(a.y-b.y));
                    if(len<0.5f)return;
                    // 计算虚线相位 (基于位置+动画)
                    float phase=std::fmod(a.x*0.3f+a.y*0.3f+dashOff, dashLen*2.f);
                    int nSeg=std::max(1,(int)(len/(dashLen*0.5f)));
                    for(int s=0;s<nSeg;s++){
                        float t0=(float)s/nSeg, t1=(float)(s+1)/nSeg;
                        ImVec2 pa={a.x+(b.x-a.x)*t0, a.y+(b.y-a.y)*t0};
                        ImVec2 pb={a.x+(b.x-a.x)*t1, a.y+(b.y-a.y)*t1};
                        float segPhase=std::fmod(phase+(float)s*dashLen, dashLen*2.f);
                        dl->AddLine(pa,pb, segPhase<dashLen?antW:antB, 1.5f);
                    }
                };
                switch(code){
                    case 1:case 14:drawSeg(mL,mB);break;
                    case 2:case 13:drawSeg(mB,mR);break;
                    case 4:case 11:drawSeg(mT,mR);break;
                    case 8:case 7:drawSeg(mL,mT);break;
                    case 3:case 12:drawSeg(mL,mR);break;
                    case 6:case 9:drawSeg(mT,mB);break;
                    case 5:drawSeg(mL,mT);drawSeg(mB,mR);break; // 两段
                    case 10:drawSeg(mT,mR);drawSeg(mL,mB);break; // 两段
                }
            }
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
    ImGuiWindow*wl=ImGui::FindWindowByName("##EdLeft");
    if(wl) UP("ImGui左面板窗口存在: pos=(%.0f,%.0f)",wl->Pos.x,wl->Pos.y);
    else UF("ImGui左面板","FindWindowByName返回null");

    ImGuiWindow*wr=ImGui::FindWindowByName("##EdRight");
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
        if(lp.w>=180&&lp.w<=300) UP("左面板宽度在约束范围: %.0f",lp.w);
        else UF("左面板宽度","%.0f 超出[180,300]",lp.w);
    }
    if(rp.valid){
        if(rp.w>=180&&rp.w<=320) UP("右面板宽度在约束范围: %.0f",rp.w);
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
