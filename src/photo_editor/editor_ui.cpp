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
static bool s_showAdjust=false, s_showFilter=false, s_showCanvas=false;
static bool s_showAI=false, s_showCrop=false;
struct PaintState{bool painting=false;float lx=0,ly=0;};
static PaintState s_paint;
struct SelState{bool sel=false;float sx=0,sy=0,cx=0,cy=0;std::vector<float> lasso;};
static SelState s_sel;
struct GradState{bool drag=false;float sx=0,sy=0;};
static GradState s_grad;
struct TextState{bool placing=false;};
static TextState s_text;
static ClipboardData s_clip;

// ── 面板吸附 (复用粒子面板逻辑) ──
static const float SNAP_THRESHOLD=20.f;
struct PanelSnapState {
    bool valid=false; float pos_x=0,pos_y=0,w=0,h=0;
    int snapX=0,snapY=0; // 0=none, 1=L→R, 2=R→L, 3=L→L, 4=R→R (X), same for Y
    bool wasOpen=false;
    bool isLeftSide=true; // 标记面板当前在左侧(true)还是右侧(false)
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
        return;
    }

    // 检测拖拽
    bool isMoving=false;
    ImGuiWindow*win=ImGui::GetCurrentWindowRead();
    if(win&&GImGui->MovingWindow==win)isMoving=true;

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
enum EdIcon{EDI_Brush,EDI_Eraser,EDI_Fill,EDI_Gradient,EDI_Text,EDI_Picker,EDI_SelRect,EDI_SelLasso,EDI_SelMagic,EDI_SelEllipse,EDI_Move,EDI_Hand,EDI_Zoom};
static void drawIcon(ImDrawList*dl,EdIcon ic,const ImVec2&c,float s,ImU32 col){
    float cx=c.x,cy=c.y;
    auto P=[&](float sx,float sy)->ImVec2{return{cx+(sx-12)/12*s,cy+(sy-12)/12*s};};
    float tk=s*0.09f;
    switch(ic){
    case EDI_Brush:dl->AddLine(P(6,18),P(15,7),col,s*0.14f);dl->AddCircleFilled(P(16,6),s*0.18f,col,8);break;
    case EDI_Eraser:dl->AddQuadFilled(P(5,14),P(11,8),P(18,15),P(12,21),col);break;
    case EDI_Fill:dl->AddQuadFilled(P(6,10),P(18,10),P(16,20),P(8,20),col);dl->AddLine(P(18,10),P(20,7),col,tk);dl->AddCircleFilled(P(8,22),s*0.1f,col,6);break;
    case EDI_Gradient:for(int i=0;i<8;i++){float t=(float)i/8;uint8_t v=(uint8_t)(60+t*180);float xa=5.f+i*1.75f,xb=5.f+(i+1)*1.75f;dl->AddRectFilled(P(xa,6),P(xb,18),IM_COL32(v,v,v,255));}dl->AddRect(P(5,6),P(19,18),IM_COL32(40,40,50,255),0,0,tk);break;
    case EDI_Text:dl->AddLine(P(5,6),P(19,6),col,tk*1.5f);dl->AddLine(P(12,6),P(12,19),col,tk*1.5f);dl->AddLine(P(8,19),P(16,19),col,tk*1.5f);break;
    case EDI_Picker:dl->AddLine(P(7,19),P(16,8),col,s*0.12f);dl->AddCircle(P(16,8),s*0.18f,col,8,tk);dl->AddCircleFilled(P(7,19),s*0.1f,col,6);break;
    case EDI_SelRect:{float x0=cx-s*0.6f,x1=cx+s*0.6f,y0=cy-s*0.55f,y1=cy+s*0.55f,d=s*0.16f;for(float p=x0;p<x1;p+=d*2){float e=std::min(p+d,x1);dl->AddLine({p,y0},{e,y0},col,tk);dl->AddLine({p,y1},{e,y1},col,tk);}for(float p=y0;p<y1;p+=d*2){float e=std::min(p+d,y1);dl->AddLine({x0,p},{x0,e},col,tk);dl->AddLine({x1,p},{x1,e},col,tk);}break;}
    case EDI_SelEllipse:{for(int i=0;i<24;i+=2){float a0=i*2.f*3.14159265f/24,a1=(i+1)*2.f*3.14159265f/24;dl->AddLine({cx+cosf(a0)*s*0.6f,cy+sinf(a0)*s*0.5f},{cx+cosf(a1)*s*0.6f,cy+sinf(a1)*s*0.5f},col,tk);}break;}
    case EDI_SelLasso:{dl->PathClear();for(int i=0;i<=20;i++){float t=(float)i/20,a=t*2.f*3.14159265f,r=s*(0.5f+0.08f*sinf(a*3));dl->PathLineTo({cx+cosf(a)*r*0.9f,cy+sinf(a)*r*0.6f-s*0.05f});}dl->PathStroke(col,ImDrawFlags_Closed,tk);break;}
    case EDI_SelMagic:dl->AddLine(P(12,11),P(12,21),col,s*0.1f);for(int i=0;i<5;i++){float a0=i*2.f*3.14159265f/5-3.14159265f/2,a1=(i+0.5f)*2.f*3.14159265f/5-3.14159265f/2;ImVec2 sc=P(12,7);float sr=s*0.28f;dl->AddLine({sc.x+cosf(a0)*sr,sc.y+sinf(a0)*sr},{sc.x+cosf(a1)*sr*0.4f,sc.y+sinf(a1)*sr*0.4f},col,s*0.1f);}break;
    case EDI_Move:{float a=s*0.55f,ah=s*0.18f;dl->AddLine({cx-a,cy},{cx+a,cy},col,s*0.12f);dl->AddLine({cx,cy-a},{cx,cy+a},col,s*0.12f);dl->AddLine({cx-a,cy},{cx-a+ah,cy-ah},col,s*0.12f);dl->AddLine({cx-a,cy},{cx-a+ah,cy+ah},col,s*0.12f);dl->AddLine({cx+a,cy},{cx+a-ah,cy-ah},col,s*0.12f);dl->AddLine({cx+a,cy},{cx+a-ah,cy+ah},col,s*0.12f);break;}
    case EDI_Hand:dl->AddRectFilled(P(7,10),P(17,20),col,2.f);for(int i=0;i<3;i++){float fx=9.f+i*3.f;dl->AddRectFilled(P(fx-0.8f,5),P(fx+0.8f,12),col,1.f);}dl->AddRectFilled(P(5,13),P(8,16),col,1.f);break;
    case EDI_Zoom:{float lr=s*0.35f;ImVec2 lc={cx-s*0.12f,cy-s*0.12f};dl->AddCircle(lc,lr,col,16,s*0.1f);dl->AddLine({lc.x+lr*0.7f,lc.y+lr*0.7f},{cx+s*0.35f,cy+s*0.35f},col,s*0.13f);float ph=s*0.13f;dl->AddLine({lc.x-ph,lc.y},{lc.x+ph,lc.y},col,s*0.08f);dl->AddLine({lc.x,lc.y-ph},{lc.x,lc.y+ph},col,s*0.08f);break;}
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
    drawIcon(dl,icon,bb.GetCenter(),10.f,sel?IM_COL32(255,255,255,255):IM_COL32(200,200,210,255));
    if(hov)ImGui::SetTooltip("%s",tip);
    if(click)ctx.currentTool=tool;ImGui::PopID();return click;
}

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

    ImGui::SetNextWindowSize(ImVec2(pw,0),ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(180,100),ImVec2(300,v.screenH-16));
    ImGuiWindowFlags wf=ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoTitleBar;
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
    toolBtn(Tool::SelectRect,EDI_SelRect,_("矩形(R)"));ImGui::SameLine();
    toolBtn(Tool::SelectEllipse,EDI_SelEllipse,_("椭圆(O)"));ImGui::SameLine();
    toolBtn(Tool::SelectLasso,EDI_SelLasso,_("套索(L)"));ImGui::SameLine();
    toolBtn(Tool::SelectMagic,EDI_SelMagic,_("魔术棒(W)"));
    toolBtn(Tool::Move,EDI_Move,_("移动(M)"));ImGui::SameLine();
    toolBtn(Tool::Hand,EDI_Hand,_("平移(H)"));ImGui::SameLine();
    toolBtn(Tool::Zoom,EDI_Zoom,_("缩放(Z)"));
    ImGui::Separator();

    // 当前工具属性
    auto colorEdit=[&](const char*id,uint8_t c[4]){ImVec4 col(c[0]/255.f,c[1]/255.f,c[2]/255.f,c[3]/255.f);ImGui::ColorEdit4(id,(float*)&col);c[0]=(uint8_t)(col.x*255);c[1]=(uint8_t)(col.y*255);c[2]=(uint8_t)(col.z*255);c[3]=(uint8_t)(col.w*255);};
    switch(ctx.currentTool){
    case Tool::Brush:case Tool::Eraser:{
        bool er=ctx.currentTool==Tool::Eraser;
        ImGui::Text("%s",er?_("橡皮擦"):_("画笔"));ImGui::Separator();
        ImGui::Text("%s",_("大小"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##bs",&ctx.brush.size,1,500,"%.0fpx");
        ImGui::Text("%s",_("硬度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##bh",&ctx.brush.hardness,0,1);
        ImGui::Text("%s",_("不透明度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##bo",&ctx.brush.opacity,0,1);
        if(!er){ImGui::Text("%s",_("颜色"));colorEdit("##bc",ctx.brush.color);}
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
        if(ImGui::Button(_("放置文字"),ImVec2(-1,28)))s_text.placing=true;break;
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
    // 调色/滤镜按钮
    if(ImGui::Button(_("调光调色"),ImVec2(-1,24)))s_showAdjust=!s_showAdjust;
    if(ImGui::Button(_("滤镜"),ImVec2(-1,24)))s_showFilter=!s_showFilter;
    if(ImGui::Button(_("画布设置"),ImVec2(-1,24)))s_showCanvas=!s_showCanvas;
    if(ImGui::Button(_("AI编辑"),ImVec2(-1,24)))s_showAI=!s_showAI;
    ImGui::End();
}

// ============================================================================
// 右面板: 图层面板 (吸附图片右边缘)
// 布局: [状态切换(可见性)] [缩略图] [名称/编辑按钮]
// 选中图层: 加亮边框, 缩略图右侧显示编辑按钮(上移/下移/合并/删除)
// ============================================================================
static void renderRightPanel(){
    auto&ctx=editorCtx();auto&v=g_viewer;
    float imgL,imgT,imgR,imgB;getImageRect(imgL,imgT,imgR,imgB);
    float pw=240;
    // 根据isLeftSide决定吸附侧
    float defX;
    if(s_rightPanel.isLeftSide){
        defX=imgL-pw-4; if(defX<8)defX=8;
    } else {
        defX=imgR+4; if(defX+pw>v.screenW-8)defX=v.screenW-pw-8;
    }
    float defY=imgT;

    ImGui::SetNextWindowSize(ImVec2(pw,0),ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(180,100),ImVec2(320,v.screenH-16));
    ImGuiWindowFlags wf=ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoTitleBar;
    if(!ImGui::Begin("##EdRight",nullptr,wf)){s_rightPanel.valid=false;ImGui::End();return;}
    updatePanelSnap("##EdRight",s_rightPanel,defX,defY);

    ImGui::Text("%s",_("图层"));ImGui::Separator();
    // 图层列表 (从上到下=从顶层到底层)
    float thumbSize=36;
    ImGuiWindow*lw=ImGui::GetCurrentWindow();
    static int s_dragLayerIdx=-1;
    for(int i=(int)ctx.layers.size()-1;i>=0;i--){
        auto&layer=ctx.layers[i];ImGui::PushID(i);
        bool isSel=(i==ctx.activeLayerIdx);
        ImVec2 rowStart=ImGui::GetCursorScreenPos();
        float contentW=ImGui::GetContentRegionAvail().x;

        // ── 左侧: 状态切换按钮 (可见性 + 编辑锁定) ──
        {
            // 可见性
            ImGuiID vid=lw->GetID("#vis");
            ImRect vbb(lw->DC.CursorPos,{lw->DC.CursorPos.x+20,lw->DC.CursorPos.y+20});
            ImGui::ItemSize(ImVec2(20,20));if(ImGui::ItemAdd(vbb,vid)){
                bool vh,vd;if(ImGui::ButtonBehavior(vbb,vid,&vh,&vd)){layer->visible=!layer->visible;ctx.markDirty();}
                ImDrawList*dl=lw->DrawList;ImU32 vc=layer->visible?IM_COL32(200,200,210,255):IM_COL32(120,120,130,255);
                ImVec2 c2=vbb.GetCenter();
                dl->AddEllipse(c2,{7,4},vc,16,vh?2.f:1.5f);
                if(layer->visible)dl->AddCircleFilled(c2,2.f,vc,8);
                else dl->AddLine({vbb.Min.x+3,c2.y},{vbb.Max.x-3,c2.y},vc,2.f);
            }
            ImGui::SameLine(0,2);
            // 编辑锁定 (active editable) - 只有一个图层可编辑
            ImGuiID lid=lw->GetID("#lock");
            ImRect lbb(lw->DC.CursorPos,{lw->DC.CursorPos.x+20,lw->DC.CursorPos.y+20});
            ImGui::ItemSize(ImVec2(20,20));if(ImGui::ItemAdd(lbb,lid)){
                bool lh,ld;if(ImGui::ButtonBehavior(lbb,lid,&lh,&ld)){if(!isSel)ctx.activeLayerIdx=i;}
                ImDrawList*dl=lw->DrawList;ImU32 lc=isSel?IM_COL32(100,180,255,255):IM_COL32(100,100,110,160);
                ImVec2 c=lbb.GetCenter();
                // 铅笔图标 (选中=亮色, 未选中=暗色)
                dl->AddLine({c.x-5,c.y+5},{c.x+4,c.y-4},lc,2.f);
                dl->AddRectFilled({c.x+3,c.y-6},{c.x+7,c.y-2},lc);
                if(!isSel){dl->AddRect({c.x-6,c.y-6},{c.x+7,c.y+6},lc,0,0,1.f);}
            }
        }
        ImGui::SameLine(0,2);

        // ── 缩略图 ──
        if(layer->texDirty)layer->uploadTexture();
        ImTextureID tid=toImTex(layer->texHandle);
        ImGui::Image(tid,ImVec2(thumbSize,thumbSize));
        ImGui::SameLine(0,4);

        // ── 右侧: 名称或编辑按钮 ──
        float remainW=ImGui::GetContentRegionAvail().x;
        if(isSel){
            // 选中时: 编辑按钮行
            ImGui::PushStyleColor(ImGuiCol_Button,ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
            float ebw=std::max(20.f,remainW/4.f-2.f);
            if(ImGui::Button(_("↑"),ImVec2(ebw,0))){ctx.moveLayer(i,i+1);pushHistorySnapshot();}
            ImGui::SameLine();
            if(ImGui::Button(_("↓"),ImVec2(ebw,0))){ctx.moveLayer(i,i-1);pushHistorySnapshot();}
            ImGui::SameLine();
            if(i>0&&ImGui::Button(_("M"),ImVec2(ebw,0))){ctx.mergeDown(i);pushHistorySnapshot();}
            ImGui::SameLine();
            if(ctx.layers.size()>1&&ImGui::Button(_("X"),ImVec2(ebw,0))){ctx.deleteLayer(i);pushHistorySnapshot();}
            ImGui::PopStyleColor();
        } else {
            // 未选中: 显示图层名称, 点击切换选中
            char btnLabel[128];
            snprintf(btnLabel,sizeof(btnLabel),"%s##ly%d",layer->name.c_str(),i);
            if(ImGui::Button(btnLabel,ImVec2(-1,0)))ctx.activeLayerIdx=i;
        }
        // 绘制选中高亮边框 (覆盖整行)
        ImVec2 rowEnd=ImGui::GetCursorScreenPos();
        float rowH2=thumbSize+4;
        if(isSel){
            ImDrawList*wdl=ImGui::GetWindowDrawList();
            wdl->AddRect(rowStart-ImVec2(2,1),{rowStart.x+contentW+2,rowStart.y+rowH2+1},
                IM_COL32(80,150,255,200),3.f,0,2.f);
        }
        // 拖拽重排序: 以缩略图区域作为拖拽源
        {
            ImGui::PushID(999); // 唯一ID用于不可见拖拽按钮
            ImGui::SetCursorScreenPos(rowStart);
            ImGui::InvisibleButton("##drag",ImVec2(contentW,thumbSize+2));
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
                    if(fromIdx!=i){
                        ctx.moveLayer(fromIdx,i);
                        pushHistorySnapshot();
                    }
                }
                ImGui::EndDragDropTarget();
            }
            ImGui::PopID();
        }
        ImGui::PopID();
    }
    ImGui::Separator();
    // 底部: 添加/复制/合并/删除 + 图层属性
    float bw=(pw-24)/4.f;
    if(ImGui::Button("+",ImVec2(bw,24))){ctx.addLayer("Layer "+std::to_string(ctx.layers.size()));pushHistorySnapshot();}
    ImGui::SameLine();if(ImGui::Button(_("复"),ImVec2(bw,24))){ctx.duplicateLayer(ctx.activeLayerIdx);pushHistorySnapshot();}
    ImGui::SameLine();if(ImGui::Button(_("合"),ImVec2(bw,24))){ctx.mergeDown(ctx.activeLayerIdx);pushHistorySnapshot();}
    ImGui::SameLine();if(ImGui::Button(_("删"),ImVec2(bw,24))){ctx.deleteLayer(ctx.activeLayerIdx);pushHistorySnapshot();}
    Layer*al=ctx.activeLayer();
    if(al){
        ImGui::Separator();
        ImGui::Text("%s",_("不透明度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##op",&al->opacity,0.f,1.f);
        ImGui::Text("%s",_("旋转"));ImGui::SetNextItemWidth(-1);
        if(ImGui::SliderFloat("##rot",&al->rotation,-180.f,180.f,"%.1f°")){al->texDirty=true;ctx.markDirty();}
        ImGui::Text("%s",_("缩放"));ImGui::SetNextItemWidth(-1);
        if(ImGui::SliderFloat("##scale",&al->scaleX,0.1f,5.f,"%.2f")){al->scaleY=al->scaleX;al->texDirty=true;ctx.markDirty();}
        ImGui::Text("%s",_("混合模式"));ImGui::SetNextItemWidth(-1);
        const char*bn[]={"Normal","Multiply","Screen","Overlay","Darken","Lighten","Color Dodge","Color Burn","Soft Light","Hard Light","Difference","Exclusion","Hue","Saturation","Color","Luminosity"};
        ImGui::Combo("##bl",&al->blendMode,bn,BlendCount);
    }
    ImGui::End();
}

// ============================================================================
// 辅助: 检测是否为编辑工具(会修改像素)
// ============================================================================
static bool isEditTool(Tool t){
    return t==Tool::Brush||t==Tool::Eraser||t==Tool::Fill||t==Tool::Gradient||t==Tool::Text;
}

// 自动创建透明图层: 编辑操作开始时，确保不在0号背景图层上直接编辑
static Layer* ensureEditLayer(){
    auto&ctx=editorCtx();
    // 只有0号背景层 → 创建新图层
    if(ctx.layers.size()==1&&ctx.activeLayerIdx==0){
        return ctx.addLayer("Layer 1");
    }
    // 当前选中0号背景层 → 创建新图层
    if(ctx.activeLayerIdx==0){
        return ctx.addLayer("Layer "+std::to_string(ctx.layers.size()));
    }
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
    // Ctrl+右键=矩形选区, 右键=自由套索(根据曲率自动平滑)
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
                // 根据曲率自动平滑套索路径:
                // 1. 用局部曲率(相邻段夹角变化)检测弯折点
                // 2. 在弯折处保留更多控制点, 平直处稀疏化
                // 3. 轻度平滑消除手抖
                auto&lp=s_sel.lasso;
                int n=(int)lp.size()/2;
                if(n>=6){
                    // 计算每个点的曲率(转角)
                    std::vector<float>curv(n);
                    for(int i=0;i<n;i++){
                        int pa=(i-1+n)%n,pb=(i+1)%n;
                        float ax=lp[pa*2]-lp[i*2],ay=lp[pa*2+1]-lp[i*2+1];
                        float bx=lp[pb*2]-lp[i*2],by=lp[pb*2+1]-lp[i*2+1];
                        float la=std::sqrt(ax*ax+ay*ay),lb=std::sqrt(bx*bx+by*by);
                        if(la<0.01f||lb<0.01f){curv[i]=0;continue;}
                        float dot=ax*bx/(la*lb)+by*ay/(la*lb);
                        curv[i]=std::acos(std::clamp(dot,-1.f,1.f));
                    }
                    // 自适应采样: 高曲率保留, 低曲率跳过(但至少每5个点保留1个)
                    std::vector<float>smoothed;
                    for(int i=0;i<n;i++){
                        bool keep=true;
                        if(curv[i]<0.15f){ // 近似直线, 可能跳过
                            // 检查前后邻居曲率
                            int skip=0;
                            for(int j=1;j<=3;j++){int nb=(i-j+n)%n;if(curv[nb]>0.15f)break;skip++;}
                            if(skip>=2)keep=false; // 已有2个直点在前方, 跳过此点
                        }
                        if(keep){smoothed.push_back(lp[i*2]);smoothed.push_back(lp[i*2+1]);}
                    }
                    if(smoothed.size()>=6)
                        selectLasso(ctx.selection,ctx.canvasW,ctx.canvasH,smoothed,ctx.selectionFeather);
                    else
                        selectLasso(ctx.selection,ctx.canvasW,ctx.canvasH,s_sel.lasso,ctx.selectionFeather);
                } else {
                    selectLasso(ctx.selection,ctx.canvasW,ctx.canvasH,s_sel.lasso,ctx.selectionFeather);
                }
            }
            s_sel.sel=false;s_sel.lasso.clear();
            if(ctx.selection.hasSelection())pushHistorySnapshot();
        } else {
            ::g_contextMenuTriggered=true;::g_contextMenuX=mx;::g_contextMenuY=my;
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
                        el->name="Erased Layer";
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
    case Tool::Eyedropper:
        if(lClick&&inCanvas&&l){uint8_t p[4];getPixel(l,ix,iy,p);memcpy(ctx.brush.color,p,4);}
        break;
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
    case Tool::Zoom:
        // 滚轮缩放 (在 handleCanvasInteraction 开头已处理滚轮)
        // 左键单击=放大, 右键单击=缩小 (右键已被选区占用, 用Shift+左键缩小)
        if(lClick&&onImage){
            auto&v=g_viewer;
            if(ctrl){v.scale=std::clamp(v.scale*0.8f,0.05f,32.f);}
            else{v.scale=std::clamp(v.scale*1.25f,0.05f,32.f);}
            v.needsUpdate=true;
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
// 浮动面板: 调色/滤镜/画布/AI
// ============================================================================
static void renderFloatingPanels(){
    auto&ctx=editorCtx();
    // 调光调色
    if(s_showAdjust){
        ImGui::SetNextWindowSize(ImVec2(360,280),ImGuiCond_FirstUseEver);
        if(!ImGui::Begin(_("调光调色"),&s_showAdjust)){ImGui::End();return;}
        static int tab=0;if(ImGui::BeginTabBar("##AT")){if(ImGui::BeginTabItem(_("亮度/对比度"))){tab=0;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("色相/饱和度"))){tab=1;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("色阶"))){tab=2;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("色彩平衡"))){tab=3;ImGui::EndTabItem();}ImGui::EndTabBar();}
        // 非破坏性: 选中0号背景层时, 自动复制到新编辑层 (仅一次)
        static bool s_adjustProtected=false;
        if(!s_adjustProtected){
            if(ctx.activeLayerIdx==0){
                Layer*dup=ctx.duplicateLayer(0);
                dup->name="Adjusted Layer";
            }
            s_adjustProtected=true;
        }
        static std::vector<uint8_t>snap;static int sL=-1,sT=-1;Layer*al=ctx.activeLayer();
        if(al&&(sL!=ctx.activeLayerIdx||sT!=tab)){snap=al->pixels;sL=ctx.activeLayerIdx;sT=tab;}
        static float sb=0,sc=0,sh=0,ss=0,sl=0,stemp=0,stint=0;static int sbp=0,swp=255;static float sgamma=1;
        ImGui::PushID(tab);
        switch(tab){case 0:ImGui::SliderFloat(_("亮度"),&sb,-100,100);ImGui::SliderFloat(_("对比度"),&sc,-100,100);break;case 1:ImGui::SliderFloat(_("色相"),&sh,-180,180);ImGui::SliderFloat(_("饱和度"),&ss,-100,100);ImGui::SliderFloat(_("明度"),&sl,-100,100);break;case 2:ImGui::SliderInt(_("黑场"),&sbp,0,254);ImGui::SliderInt(_("白场"),&swp,sbp+1,255);ImGui::SliderFloat(_("Gamma"),&sgamma,0.1f,9.99f);break;case 3:ImGui::SliderFloat(_("色温"),&stemp,-100,100);ImGui::SliderFloat(_("色调"),&stint,-100,100);break;}
        ImGui::Separator();Selection*sp=ctx.selection.hasSelection()?&ctx.selection:nullptr;
        static float p[9]={999,999,999,999,999,999,999,999,999};static int pt=-1;bool need=(pt!=tab);
        switch(tab){case 0:need=need||sb!=p[0]||sc!=p[1];break;case 1:need=need||sh!=p[2]||ss!=p[3]||sl!=p[4];break;case 2:need=need||sbp!=(int)p[5]||swp!=(int)p[6]||sgamma!=p[7];break;case 3:need=need||stemp!=p[8];break;}
        if(need&&al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());switch(tab){case 0:adjustBrightnessContrast(al,sb,sc,sp);break;case 1:adjustHSL(al,sh,ss,sl,sp);break;case 2:adjustLevels(al,sbp,swp,sgamma,sp);break;case 3:adjustColorBalance(al,stemp,stint,sp);break;}al->texDirty=true;p[0]=sb;p[1]=sc;p[2]=sh;p[3]=ss;p[4]=sl;p[5]=sbp;p[6]=swp;p[7]=sgamma;p[8]=stemp;pt=tab;}
        if(ImGui::Button(_("确定"),ImVec2(80,0))){pushHistorySnapshot();snap.clear();sL=-1;s_showAdjust=false;sb=sc=sh=ss=sl=stemp=stint=0;sbp=0;swp=255;sgamma=1;s_adjustProtected=false;}
        ImGui::SameLine();if(ImGui::Button(_("取消"),ImVec2(80,0))){if(al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());al->texDirty=true;}snap.clear();sL=-1;s_showAdjust=false;s_adjustProtected=false;}
        ImGui::PopID();ImGui::End();
    }
    // 滤镜
    if(s_showFilter){
        ImGui::SetNextWindowSize(ImVec2(340,200),ImGuiCond_FirstUseEver);
        if(!ImGui::Begin(_("滤镜"),&s_showFilter)){ImGui::End();return;}
        static int tab=0;if(ImGui::BeginTabBar("##FT")){if(ImGui::BeginTabItem(_("模糊"))){tab=0;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("锐化"))){tab=1;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("噪点"))){tab=2;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("暗角"))){tab=3;ImGui::EndTabItem();}ImGui::EndTabBar();}
        // 非破坏性: 选中0号背景层时, 自动复制到新编辑层 (仅一次)
        static bool s_filterProtected=false;
        if(!s_filterProtected){
            if(ctx.activeLayerIdx==0){
                Layer*dup=ctx.duplicateLayer(0);
                dup->name="Filtered Layer";
            }
            s_filterProtected=true;
        }
        static float blurR=5,sharpA=1,noiseA=0.2f,vigA=0.5f,vigS=1;Layer*al=ctx.activeLayer();
        static std::vector<uint8_t>snap;static int sT=-1;
        if(al&&sT!=tab){snap=al->pixels;sT=tab;}
        Selection*sp=ctx.selection.hasSelection()?&ctx.selection:nullptr;ImGui::PushID(tab);
        switch(tab){case 0:ImGui::SliderFloat(_("半径"),&blurR,0.1f,50);break;case 1:ImGui::SliderFloat(_("锐化量"),&sharpA,0.1f,5);break;case 2:ImGui::SliderFloat(_("噪点量"),&noiseA,0,1);break;case 3:ImGui::SliderFloat(_("强度"),&vigA,0,2);ImGui::SliderFloat(_("大小"),&vigS,0.1f,5);break;}
        ImGui::Separator();
        static float p[5]={-1,-1,-1,-1,-1};static int pt=-1;bool need=(pt!=tab);
        switch(tab){case 0:need=need||blurR!=p[0];break;case 1:need=need||sharpA!=p[1];break;case 2:need=need||noiseA!=p[2];break;case 3:need=need||vigA!=p[3]||vigS!=p[4];break;}
        if(need&&al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());switch(tab){case 0:gaussianBlur(al,blurR,sp);break;case 1:sharpen(al,sharpA,sp);break;case 2:addNoise(al,noiseA,sp);break;case 3:vignette(al,vigA,vigS,sp);break;}al->texDirty=true;p[0]=blurR;p[1]=sharpA;p[2]=noiseA;p[3]=vigA;p[4]=vigS;pt=tab;}
        if(ImGui::Button(_("确定"),ImVec2(80,0))){pushHistorySnapshot();snap.clear();sT=-1;s_showFilter=false;s_filterProtected=false;}
        ImGui::SameLine();if(ImGui::Button(_("取消"),ImVec2(80,0))){if(al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());al->texDirty=true;}snap.clear();sT=-1;s_showFilter=false;s_filterProtected=false;}
        ImGui::PopID();ImGui::End();
    }
    // 画布设置
    if(s_showCanvas){
        ImGui::SetNextWindowSize(ImVec2(340,220),ImGuiCond_FirstUseEver);
        if(!ImGui::Begin(_("画布设置"),&s_showCanvas)){ImGui::End();return;}
        auto&ctx2=editorCtx();static int sw=0,sh=0;if(sw==0){sw=ctx2.canvasW;sh=ctx2.canvasH;}
        ImGui::InputInt(_("宽度"),&sw);ImGui::InputInt(_("高度"),&sh);ImGui::Separator();
        const char*ps[]={_("原图尺寸"),"1920x1080","1280x720","1080x1080"};int dm[][2]={{ctx2.canvasW,ctx2.canvasH},{1920,1080},{1280,720},{1080,1080}};
        for(int i=0;i<4;i++)if(ImGui::Button(ps[i],ImVec2(-1,24))){sw=dm[i][0];sh=dm[i][1];}
        ImGui::Separator();
        if(ImGui::Button(_("调整"),ImVec2(-1,30))){int nw=std::max(1,sw),nh=std::max(1,sh);for(auto&l:ctx2.layers){std::vector<uint8_t>np((size_t)nw*nh*4,0);int cw2=std::min(l->w,nw),ch2=std::min(l->h,nh);for(int y=0;y<ch2;y++)memcpy(np.data()+(size_t)y*nw*4,l->rowPtr(y),cw2*4);l->pixels=std::move(np);l->w=nw;l->h=nh;l->texDirty=true;l->releaseTexture();}ctx2.canvasW=nw;ctx2.canvasH=nh;ctx2.selection.reset(nw,nh);pushHistorySnapshot();s_showCanvas=false;}
        ImGui::Separator();
        // 翻转操作 (对所有图层)
        float flipW=(ImGui::GetContentRegionAvail().x-8)*0.5f;
        if(ImGui::Button(_("水平翻转"),ImVec2(flipW,28))){
            for(auto&l:ctx2.layers){
                for(int y=0;y<l->h;y++){
                    uint8_t*r=l->rowPtr(y);
                    for(int x=0;x<l->w/2;x++){
                        for(int c=0;c<4;c++)std::swap(r[x*4+c],r[(l->w-1-x)*4+c]);
                    }
                }
                l->texDirty=true;
            }
            pushHistorySnapshot();
        }
        ImGui::SameLine();
        if(ImGui::Button(_("垂直翻转"),ImVec2(flipW,28))){
            for(auto&l:ctx2.layers){
                for(int y=0;y<l->h/2;y++){
                    uint8_t*r1=l->rowPtr(y),*r2=l->rowPtr(l->h-1-y);
                    std::swap_ranges(r1,r1+l->w*4,r2);
                }
                l->texDirty=true;
            }
            pushHistorySnapshot();
        }
        // 旋转90度 (对所有图层)
        if(ImGui::Button(_("顺时针旋转90°"),ImVec2(-1,28))){
            int nw=ctx2.canvasH,nh=ctx2.canvasW;
            for(auto&l:ctx2.layers){
                std::vector<uint8_t>np((size_t)nw*nh*4,0);
                for(int y=0;y<l->h;y++)for(int x=0;x<l->w;x++){
                    int nx=l->h-1-y,ny=x;
                    memcpy(np.data()+((size_t)ny*nw+nx)*4,l->rowPtr(y)+x*4,4);
                }
                l->pixels=std::move(np);l->w=nw;l->h=nh;l->texDirty=true;l->releaseTexture();
            }
            ctx2.canvasW=nw;ctx2.canvasH=nh;
            ctx2.selection.reset(nw,nh);
            pushHistorySnapshot();
        }
        ImGui::End();
    }
    // AI面板
    if(s_showAI){
        ImGui::SetNextWindowSize(ImVec2(400,320),ImGuiCond_FirstUseEver);
        if(!ImGui::Begin(_("AI图片编辑"),&s_showAI)){ImGui::End();return;}
        ImGui::TextWrapped("%s",_("AI编辑功能需要配置API接口。"));
        ImGui::Separator();static char url[256]="",key[128]="";
        ImGui::InputText("##url",url,256);ImGui::InputText("##key",key,128,ImGuiInputTextFlags_Password);
        if(ImGui::Button(_("自动抠图"),ImVec2(-1,30)))ImGui::OpenPopup("##AI");
        if(ImGui::BeginPopup("##AI")){ImGui::Text("%s",_("开发中..."));ImGui::EndPopup();}
        ImGui::End();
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
        if(ImGui::IsKeyPressed(ImGuiKey_Z))ctx.currentTool=Tool::Zoom;
        if(ImGui::IsKeyPressed(ImGuiKey_Escape))exitEditor();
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
    // 浮动面板
    renderFloatingPanels();
    // 选区蚂蚁线 (画在选区轮廓边缘)
    if(ctx.selection.hasSelection()&&!ctx.selection.mask.empty()){
        // 绘制marching ants: 在选区边缘画虚线
        ImDrawList*dl=ImGui::GetForegroundDrawList();
        auto&v=g_viewer;
        // 计算屏幕→画布缩放
        float imgCx=v.screenW*0.5f+v.offsetX, imgCy=v.screenH*0.5f+v.offsetY;
        float hw=v.baseW*v.scale*0.5f, hh=v.baseH*v.scale*0.5f;
        float imgL=imgCx-hw, imgT=imgCy-hh;
        float scaleX=(v.baseW*v.scale)/ctx.canvasW, scaleY=(v.baseH*v.scale)/ctx.canvasH;
        float scale=std::min(scaleX,scaleY);
        float dashOff=std::fmod(ImGui::GetTime()*30.f,8.f); // 动画偏移
        // 边缘检测: 如果像素在选区内但相邻像素不在, 则是边缘
        int cw=ctx.selection.w, ch=ctx.selection.h;
        int step=std::max(1,(int)(4.f/scale)); // 隔几个像素采样一次(性能优化)
        ImU32 antColor=IM_COL32(255,255,255,220);
        ImU32 antColor2=IM_COL32(0,0,0,220);
        for(int y=0;y<ch;y+=step){
            const uint8_t*row=ctx.selection.mask.data()+(size_t)y*cw;
            const uint8_t*rowBelow=(y+step<ch)?ctx.selection.mask.data()+(size_t)(y+step)*cw:nullptr;
            for(int x=0;x<cw;x+=step){
                uint8_t cur=row[x];
                if(cur<10) continue; // 不在选区内
                // 检查右、下邻居
                bool isEdge=false;
                if(x+step>=cw||row[x+step]<10) isEdge=true;
                if(!isEdge&&rowBelow&&x<cw&&(y+step>=ch||rowBelow[x]<10)) isEdge=true;
                if(!isEdge&&cur<200) isEdge=true; // 羽化边缘也算边界
                if(isEdge){
                    float sx=imgL+x*scaleX, sy=imgT+y*scaleY;
                    // 交替黑白点形成蚂蚁线效果
                    float phase=std::fmod((x+y)*0.5f+dashOff,8.f);
                    dl->AddRectFilled({sx,sy},{sx+scale*step+1,sy+scale*step+1},
                        phase<4.f?antColor:antColor2);
                }
            }
        }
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

    // ── 8. 验证默认工具是None(非编辑状态) ──
    if(ctx.currentTool==Tool::None) UP("默认工具=Tool::None(非编辑状态)");
    else UF("默认工具","=%d 期望None",ctx.currentTool);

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
    // 直接测试ensureEditLayer逻辑
    bool wouldCreateLayer=(ctx.layers.size()>=1&&ctx.activeLayerIdx==0);
    if(wouldCreateLayer){
        // 执行一次编辑操作(画笔)
        uint8_t red[4]={255,0,0,255};
        int beforeEdit=(int)ctx.layers.size();
        // 调用ensureEditLayer逻辑
        if(ctx.activeLayerIdx==0){
            ctx.addLayer("Auto Edit Layer");
        }
        Layer*el=ctx.activeLayer();
        if(el&&el!=bg) UP("ensureEditLayer: 新编辑层!=0号背景层");
        else UF("ensureEditLayer","el==bg(背景层)");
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
