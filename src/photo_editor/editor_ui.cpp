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
};
static PanelSnapState s_leftPanel, s_rightPanel;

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
    float defX=imgL-pw-4; if(defX<8)defX=8;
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
// ============================================================================
static void renderRightPanel(){
    auto&ctx=editorCtx();auto&v=g_viewer;
    float imgL,imgT,imgR,imgB;getImageRect(imgL,imgT,imgR,imgB);
    float pw=220;
    float defX=imgR+4; if(defX+pw>v.screenW-8)defX=v.screenW-pw-8;
    float defY=imgT;

    ImGui::SetNextWindowSize(ImVec2(pw,0),ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(180,100),ImVec2(300,v.screenH-16));
    ImGuiWindowFlags wf=ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoTitleBar;
    if(!ImGui::Begin("##EdRight",nullptr,wf)){s_rightPanel.valid=false;ImGui::End();return;}
    updatePanelSnap("##EdRight",s_rightPanel,defX,defY);

    ImGui::Text("%s",_("图层"));ImGui::Separator();
    // 图层列表 (从上到下=从顶层到底层)
    float thumbSize=40;
    for(int i=(int)ctx.layers.size()-1;i>=0;i--){
        auto&layer=ctx.layers[i];ImGui::PushID(i);
        bool isSel=(i==ctx.activeLayerIdx);
        // 选中高亮边框
        if(isSel){
            ImVec2 p0=ImGui::GetCursorScreenPos();
            // 后面的控件会确定大小, 先绘制
        }
        // 缩略图: 用图层纹理
        if(layer->texDirty)layer->uploadTexture();
        ImTextureID tid=toImTex(layer->texHandle);
        // 行布局: [可见按钮] [缩略图] [名称/选中状态] [编辑按钮(选中时)]
        ImGuiWindow*lw=ImGui::GetCurrentWindow();
        // 可见性切换按钮
        {
            ImGuiID vid=lw->GetID("#vis");ImRect vbb(lw->DC.CursorPos,{lw->DC.CursorPos.x+24,lw->DC.CursorPos.y+24});
            ImGui::ItemSize(ImVec2(24,24));if(ImGui::ItemAdd(vbb,vid)){bool vh,vd;if(ImGui::ButtonBehavior(vbb,vid,&vh,&vd)){layer->visible=!layer->visible;ctx.markDirty();}ImDrawList*dl=lw->DrawList;ImU32 vc=layer->visible?IM_COL32(200,200,210,255):IM_COL32(120,120,130,255);ImVec2 c2=vbb.GetCenter();dl->AddEllipse(c2,{8,5},vc,16,vh?2.f:1.5f);if(layer->visible)dl->AddCircleFilled(c2,2.5f,vc,8);else dl->AddLine({vbb.Min.x+4,c2.y},{vbb.Max.x-4,c2.y},vc,2.f);}
        }
        ImGui::SameLine();
        // 缩略图
        ImGui::Image(tid,ImVec2(thumbSize,thumbSize));
        ImGui::SameLine();
        // 选中时显示编辑按钮
        if(isSel){
            ImGui::PushStyleColor(ImGuiCol_Button,ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
            if(ImGui::Button(_("↑"),ImVec2(22,22))){ctx.moveLayer(i,i+1);pushHistorySnapshot();}
            ImGui::SameLine();
            if(ImGui::Button(_("↓"),ImVec2(22,22))){ctx.moveLayer(i,i-1);pushHistorySnapshot();}
            ImGui::SameLine();
            if(i>0&&ImGui::Button(_("合"),ImVec2(22,22))){ctx.mergeDown(i);pushHistorySnapshot();}
            ImGui::SameLine();
            if(ctx.layers.size()>1&&ImGui::Button(_("删"),ImVec2(22,22))){ctx.deleteLayer(i);pushHistorySnapshot();}
            ImGui::PopStyleColor();
        } else {
            if(ImGui::Button((layer->name+"##ly").c_str(),ImVec2(-1,24)))ctx.activeLayerIdx=i;
        }
        // 选中状态边框
        if(isSel){
            ImVec2 rmin=ImGui::GetItemRectMin();ImVec2 rmax=ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddRect(rmin,rmax,IM_COL32(80,140,220,255),0,0,2.f);
        }
        ImGui::PopID();
    }
    ImGui::Separator();
    float bw=(pw-24)/4.f;
    if(ImGui::Button("+",ImVec2(bw,24))){ctx.addLayer("Layer "+std::to_string(ctx.layers.size()));pushHistorySnapshot();}
    ImGui::SameLine();if(ImGui::Button(_("复"),ImVec2(bw,24))){ctx.duplicateLayer(ctx.activeLayerIdx);pushHistorySnapshot();}
    ImGui::SameLine();if(ImGui::Button(_("合"),ImVec2(bw,24))){ctx.mergeDown(ctx.activeLayerIdx);pushHistorySnapshot();}
    ImGui::SameLine();if(ImGui::Button(_("删"),ImVec2(bw,24))){ctx.deleteLayer(ctx.activeLayerIdx);pushHistorySnapshot();}
    Layer*al=ctx.activeLayer();
    if(al){
        ImGui::Separator();
        ImGui::Text("%s",_("不透明度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##op",&al->opacity,0.f,1.f);
        ImGui::Text("%s",_("混合模式"));ImGui::SetNextItemWidth(-1);
        const char*bn[]={"Normal","Multiply","Screen","Overlay","Darken","Lighten","Color Dodge","Color Burn","Soft Light","Hard Light","Difference","Exclusion","Hue","Saturation","Color","Luminosity"};
        ImGui::Combo("##bl",&al->blendMode,bn,BlendCount);
    }
    ImGui::End();
}

// ============================================================================
// 画布交互: 在图片显示区域处理鼠标
// ============================================================================
static void handleCanvasInteraction(){
    auto&ctx=editorCtx();auto&v=g_viewer;
    if(!v.dimsLoaded||ctx.canvasW<=0)return;

    // 检测面板区域, 不在面板上时处理画布交互
    float mx=ImGui::GetIO().MousePos.x,my=ImGui::GetIO().MousePos.y;
    bool onImage=isMouseOnImage(mx,my);
    // 检查是否在面板上
    auto inPanel=[&](PanelSnapState&s)->bool{return s.valid&&mx>=s.pos_x&&mx<=s.pos_x+s.w&&my>=s.pos_y&&my<=s.pos_y+s.h;};
    if(inPanel(s_leftPanel)||inPanel(s_rightPanel))return;

    float cx,cy;screenToCanvas(mx,my,cx,cy);
    bool inCanvas=(cx>=0&&cx<ctx.canvasW&&cy>=0&&cy<ctx.canvasH);
    bool hasSel=ctx.selection.hasSelection();
    Selection*sp=hasSel?&ctx.selection:nullptr;
    Layer*l=ctx.activeLayer();

    bool lDown=ImGui::IsMouseDown(ImGuiMouseButton_Left)&&onImage;
    bool lClick=ImGui::IsMouseClicked(ImGuiMouseButton_Left)&&onImage;
    bool lRel=ImGui::IsMouseReleased(ImGuiMouseButton_Left);
    // Ctrl+左键 = 橡皮功能 (画笔状态下)
    bool ctrl=ImGui::GetIO().KeyCtrl;

    ImDrawList*dl=ImGui::GetForegroundDrawList();

    // 工具操作
    int ix=(int)cx,iy=(int)cy;
    switch(ctx.currentTool){
    case Tool::Brush:
        if(lDown&&inCanvas&&l){
            bool eraser=ctrl; // Ctrl+左键=橡皮
            if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;paintDot(l,cx,cy,ctx.brush.size*0.5f,ctx.brush.color,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,eraser,sp);}
            else{paintLine(l,s_paint.lx,s_paint.ly,cx,cy,ctx.brush.size*0.5f,ctx.brush.color,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,eraser,sp);s_paint.lx=cx;s_paint.ly=cy;}
            l->texDirty=true;ctx.markDirty();
        }
        break;
    case Tool::Eraser:
        if(lDown&&inCanvas&&l){
            uint8_t ec[4]={0,0,0,0};
            if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;paintDot(l,cx,cy,ctx.brush.size*0.5f,ec,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,true,sp);}
            else{paintLine(l,s_paint.lx,s_paint.ly,cx,cy,ctx.brush.size*0.5f,ec,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,true,sp);s_paint.lx=cx;s_paint.ly=cy;}
            l->texDirty=true;ctx.markDirty();
        }
        break;
    case Tool::Fill:
        if(lClick&&inCanvas&&l){floodFill(l,ix,iy,ctx.brush.color,ctx.fillParams.tolerance,ctx.fillParams.contiguous,sp);l->texDirty=true;ctx.markDirty();pushHistorySnapshot();}
        break;
    case Tool::Gradient:
        if(lClick&&inCanvas){s_grad.drag=true;s_grad.sx=cx;s_grad.sy=cy;}
        if(lRel&&s_grad.drag&&l){s_grad.drag=false;float ex,ey;screenToCanvas(ImGui::GetIO().MousePos.x,ImGui::GetIO().MousePos.y,ex,ey);drawGradient(l,s_grad.sx,s_grad.sy,ex,ey,ctx.gradient.c1,ctx.gradient.c2,ctx.gradient.type,sp);l->texDirty=true;ctx.markDirty();pushHistorySnapshot();}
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
        if(lDown&&s_sel.sel){float lx=s_sel.lasso[s_sel.lasso.size()-2],ly=s_sel.lasso[s_sel.lasso.size()-1];if((cx-lx)*(cx-lx)+(cy-ly)*(cy-ly)>16){s_sel.lasso.push_back(cx);s_sel.lasso.push_back(cy);}}
        break;
    case Tool::SelectMagic:
        if(lClick&&inCanvas&&l)selectMagicWand(ctx.selection,l,ix,iy,ctx.magicWand.tolerance,ctx.magicWand.contiguous,ctx.magicWand.feather);
        break;
    case Tool::Move:
        if(lDown&&l){
            if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;}
            else{l->offsetX+=cx-s_paint.lx;l->offsetY+=cy-s_paint.ly;s_paint.lx=cx;s_paint.ly=cy;ctx.markDirty();}
        }
        break;
    case Tool::Text:
        if(lClick&&inCanvas&&s_text.placing&&l&&!ctx.textParams.text.empty()){renderTextToLayer(l,cx,cy,ctx.textParams.text,ctx.textParams.fontSize,ctx.textParams.color,sp);s_text.placing=false;pushHistorySnapshot();}
        break;
    default:break;
    }

    // 释放处理
    if(lRel&&s_paint.painting&&(ctx.currentTool==Tool::Brush||ctx.currentTool==Tool::Eraser||ctx.currentTool==Tool::Move)){s_paint.painting=false;pushHistorySnapshot();}
    if(lRel&&s_sel.sel&&ctx.currentTool==Tool::SelectLasso){if(s_sel.lasso.size()>=6)selectLasso(ctx.selection,ctx.canvasW,ctx.canvasH,s_sel.lasso,ctx.selectionFeather);s_sel.sel=false;s_sel.lasso.clear();}
    if(lRel&&s_sel.sel&&ctx.currentTool!=Tool::SelectLasso){s_sel.sel=false;if(ctx.selection.hasSelection())pushHistorySnapshot();}

    // 画笔光标
    if(onImage&&(ctx.currentTool==Tool::Brush||ctx.currentTool==Tool::Eraser)){
        // 在屏幕坐标画笔刷圆圈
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
        static std::vector<uint8_t>snap;static int sL=-1,sT=-1;Layer*al=ctx.activeLayer();
        if(al&&(sL!=ctx.activeLayerIdx||sT!=tab)){snap=al->pixels;sL=ctx.activeLayerIdx;sT=tab;}
        static float sb=0,sc=0,sh=0,ss=0,sl=0,stemp=0,stint=0;static int sbp=0,swp=255;static float sgamma=1;
        ImGui::PushID(tab);
        switch(tab){case 0:ImGui::SliderFloat(_("亮度"),&sb,-100,100);ImGui::SliderFloat(_("对比度"),&sc,-100,100);break;case 1:ImGui::SliderFloat(_("色相"),&sh,-180,180);ImGui::SliderFloat(_("饱和度"),&ss,-100,100);ImGui::SliderFloat(_("明度"),&sl,-100,100);break;case 2:ImGui::SliderInt(_("黑场"),&sbp,0,254);ImGui::SliderInt(_("白场"),&swp,sbp+1,255);ImGui::SliderFloat(_("Gamma"),&sgamma,0.1f,9.99f);break;case 3:ImGui::SliderFloat(_("色温"),&stemp,-100,100);ImGui::SliderFloat(_("色调"),&stint,-100,100);break;}
        ImGui::Separator();Selection*sp=ctx.selection.hasSelection()?&ctx.selection:nullptr;
        static float p[9]={999,999,999,999,999,999,999,999,999};static int pt=-1;bool need=(pt!=tab);
        switch(tab){case 0:need=need||sb!=p[0]||sc!=p[1];break;case 1:need=need||sh!=p[2]||ss!=p[3]||sl!=p[4];break;case 2:need=need||sbp!=(int)p[5]||swp!=(int)p[6]||sgamma!=p[7];break;case 3:need=need||stemp!=p[8];break;}
        if(need&&al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());switch(tab){case 0:adjustBrightnessContrast(al,sb,sc,sp);break;case 1:adjustHSL(al,sh,ss,sl,sp);break;case 2:adjustLevels(al,sbp,swp,sgamma,sp);break;case 3:adjustColorBalance(al,stemp,stint,sp);break;}al->texDirty=true;p[0]=sb;p[1]=sc;p[2]=sh;p[3]=ss;p[4]=sl;p[5]=sbp;p[6]=swp;p[7]=sgamma;p[8]=stemp;pt=tab;}
        if(ImGui::Button(_("确定"),ImVec2(80,0))){pushHistorySnapshot();snap.clear();sL=-1;s_showAdjust=false;sb=sc=sh=ss=sl=stemp=stint=0;sbp=0;swp=255;sgamma=1;}
        ImGui::SameLine();if(ImGui::Button(_("取消"),ImVec2(80,0))){if(al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());al->texDirty=true;}snap.clear();sL=-1;s_showAdjust=false;}
        ImGui::PopID();ImGui::End();
    }
    // 滤镜
    if(s_showFilter){
        ImGui::SetNextWindowSize(ImVec2(340,200),ImGuiCond_FirstUseEver);
        if(!ImGui::Begin(_("滤镜"),&s_showFilter)){ImGui::End();return;}
        static int tab=0;if(ImGui::BeginTabBar("##FT")){if(ImGui::BeginTabItem(_("模糊"))){tab=0;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("锐化"))){tab=1;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("噪点"))){tab=2;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("暗角"))){tab=3;ImGui::EndTabItem();}ImGui::EndTabBar();}
        static float blurR=5,sharpA=1,noiseA=0.2f,vigA=0.5f,vigS=1;Layer*al=ctx.activeLayer();
        static std::vector<uint8_t>snap;static int sT=-1;
        if(al&&sT!=tab){snap=al->pixels;sT=tab;}
        Selection*sp=ctx.selection.hasSelection()?&ctx.selection:nullptr;ImGui::PushID(tab);
        switch(tab){case 0:ImGui::SliderFloat(_("半径"),&blurR,0.1f,50);break;case 1:ImGui::SliderFloat(_("锐化量"),&sharpA,0.1f,5);break;case 2:ImGui::SliderFloat(_("噪点量"),&noiseA,0,1);break;case 3:ImGui::SliderFloat(_("强度"),&vigA,0,2);ImGui::SliderFloat(_("大小"),&vigS,0.1f,5);break;}
        ImGui::Separator();
        static float p[5]={-1,-1,-1,-1,-1};static int pt=-1;bool need=(pt!=tab);
        switch(tab){case 0:need=need||blurR!=p[0];break;case 1:need=need||sharpA!=p[1];break;case 2:need=need||noiseA!=p[2];break;case 3:need=need||vigA!=p[3]||vigS!=p[4];break;}
        if(need&&al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());switch(tab){case 0:gaussianBlur(al,blurR,sp);break;case 1:sharpen(al,sharpA,sp);break;case 2:addNoise(al,noiseA,sp);break;case 3:vignette(al,vigA,vigS,sp);break;}al->texDirty=true;p[0]=blurR;p[1]=sharpA;p[2]=noiseA;p[3]=vigA;p[4]=vigS;pt=tab;}
        if(ImGui::Button(_("确定"),ImVec2(80,0))){pushHistorySnapshot();snap.clear();sT=-1;s_showFilter=false;}
        ImGui::SameLine();if(ImGui::Button(_("取消"),ImVec2(80,0))){if(al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());al->texDirty=true;}snap.clear();sT=-1;s_showFilter=false;}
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
    // 浮动面板
    renderFloatingPanels();
    // 选区蚂蚁线 (画在图片边缘区域)
    if(ctx.selection.hasSelection()&&!ctx.selection.mask.empty()){
        float imgL,imgT,imgR,imgB;getImageRect(imgL,imgT,imgR,imgB);
        ImDrawList*dl=ImGui::GetForegroundDrawList();
        dl->AddRect({imgL,imgT},{imgR,imgB},IM_COL32(0,0,0,200),0,0,1.5f);
        dl->AddRect({imgL+1,imgT+1},{imgR-1,imgB-1},IM_COL32(255,255,255,200),0,0,1.5f);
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
