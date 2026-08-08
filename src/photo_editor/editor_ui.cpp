// fcc Photo Editor — UI part 1: icons, toolbar, menu, layers
#define IMGUI_DEFINE_MATH_OPERATORS
#include "editor_ui.h"
#include "editor.h"
#include "editor_paint.h"
#include "editor_history.h"
#include "../viewer.h"
#include "../config.h"
#include "../platform_win32.h"
#include "../log.h"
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
static bool s_showAdjust=false,s_showFilter=false,s_showCanvas=false,s_showAI=false,s_showCrop=false;
struct PaintState{bool painting=false;float lx=0,ly=0;};
static PaintState s_paint;
struct SelState{bool sel=false;float sx=0,sy=0,cx=0,cy=0;std::vector<float> lasso;};
static SelState s_sel;
struct GradState{bool drag=false;float sx=0,sy=0;};
static GradState s_grad;
struct TextState{bool placing=false;};
static TextState s_text;
static ClipboardData s_clip;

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
    ImRect bb(w->DC.CursorPos,{w->DC.CursorPos.x+36,w->DC.CursorPos.y+36});
    ImGui::ItemSize(ImVec2(36,36),0);if(!ImGui::ItemAdd(bb,gid)){ImGui::PopID();return false;}
    bool hov,held;bool click=ImGui::ButtonBehavior(bb,gid,&hov,&held);
    ImDrawList*dl=w->DrawList;
    if(sel)dl->AddRectFilled(bb.Min,bb.Max,IM_COL32(80,140,220,220),4.f);
    else if(hov)dl->AddRectFilled(bb.Min,bb.Max,IM_COL32(60,60,70,200),4.f);
    drawIcon(dl,icon,bb.GetCenter(),10.f,sel?IM_COL32(255,255,255,255):IM_COL32(200,200,210,255));
    if(hov)ImGui::SetTooltip("%s",tip);
    if(click)ctx.currentTool=tool;ImGui::PopID();return click;
}
static float scrW(){return g_viewer.screenW;}
static float scrH(){return g_viewer.screenH;}
static void zoomAt(float sx,float sy,float f){
    auto&ctx=editorCtx();float cx,cy;ctx.screenToCanvas(sx,sy,cx,cy);
    ctx.viewScale=std::clamp(ctx.viewScale*f,0.05f,32.f);
    float nsx,nsy;ctx.canvasToScreen(cx,cy,nsx,nsy);
    ctx.viewOffsetX+=sx-nsx;ctx.viewOffsetY+=sy-nsy;
}
static void renderMenuBar(){
    auto&ctx=editorCtx();ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,ImVec2(8,4));ImGui::BeginMainMenuBar();
    if(ImGui::BeginMenu(_("文件"))){
        if(ImGui::MenuItem(_("保存"),"Ctrl+S"))editorSave(false);
        if(ImGui::MenuItem(_("另存为..."),"Ctrl+Shift+S"))editorSave(true);
        ImGui::Separator();if(ImGui::MenuItem(_("退出编辑器"),"Esc"))exitEditor();ImGui::EndMenu();}
    if(ImGui::BeginMenu(_("编辑"))){
        if(ImGui::MenuItem(_("撤销"),"Ctrl+Z",nullptr,canUndo()))undoHistory();
        if(ImGui::MenuItem(_("重做"),"Ctrl+Y",nullptr,canRedo()))redoHistory();
        ImGui::Separator();
        if(ImGui::MenuItem(_("复制"),"Ctrl+C"))copySelection(ctx,s_clip);
        if(ImGui::MenuItem(_("剪切"),"Ctrl+X")){if(cutSelection(ctx,s_clip))pushHistorySnapshot();}
        if(ImGui::MenuItem(_("粘贴"),"Ctrl+V",nullptr,s_clip.w>0))pasteSelection(ctx,s_clip);
        ImGui::Separator();
        if(ImGui::MenuItem(_("全选"),"Ctrl+A"))ctx.selection.selectAll(ctx.canvasW,ctx.canvasH);
        if(ImGui::MenuItem(_("取消选区"),"Ctrl+D"))ctx.selection.clear();
        if(ImGui::MenuItem(_("反选"),"Ctrl+Shift+I"))invertSelection(ctx.selection);
        ImGui::EndMenu();}
    if(ImGui::BeginMenu(_("图像"))){
        if(ImGui::MenuItem(_("画布设置...")))s_showCanvas=!s_showCanvas;
        if(ImGui::MenuItem(_("裁剪...")))s_showCrop=!s_showCrop;
        ImGui::Separator();
        if(ImGui::MenuItem(_("水平翻转"))){Layer*l=ctx.activeLayer();if(l){for(int y=0;y<l->h;y++){uint8_t*r=l->rowPtr(y);for(int x=0;x<l->w/2;x++){uint8_t*a=r+x*4,*b=r+(l->w-1-x)*4;uint32_t t;memcpy(&t,a,4);memcpy(a,b,4);memcpy(b,&t,4);}}l->texDirty=true;pushHistorySnapshot();}}
        if(ImGui::MenuItem(_("垂直翻转"))){Layer*l=ctx.activeLayer();if(l){std::vector<uint8_t>t(l->w*4);for(int y=0;y<l->h/2;y++){uint8_t*a=l->rowPtr(y),*b=l->rowPtr(l->h-1-y);memcpy(t.data(),a,l->w*4);memcpy(a,b,l->w*4);memcpy(b,t.data(),l->w*4);}l->texDirty=true;pushHistorySnapshot();}}
        ImGui::EndMenu();}
    if(ImGui::BeginMenu(_("调整"))){
        if(ImGui::MenuItem(_("亮度/对比度...")))s_showAdjust=true;
        if(ImGui::MenuItem(_("色相/饱和度...")))s_showAdjust=true;
        if(ImGui::MenuItem(_("色阶...")))s_showAdjust=true;
        if(ImGui::MenuItem(_("色彩平衡...")))s_showAdjust=true;
        ImGui::Separator();
        if(ImGui::MenuItem(_("反色"))){Layer*l=ctx.activeLayer();if(l){invertColors(l,ctx.selection.hasSelection()?&ctx.selection:nullptr);pushHistorySnapshot();}}
        if(ImGui::MenuItem(_("灰度"))){Layer*l=ctx.activeLayer();if(l){toGrayscale(l,ctx.selection.hasSelection()?&ctx.selection:nullptr);pushHistorySnapshot();}}
        if(ImGui::MenuItem(_("棕褐色"))){Layer*l=ctx.activeLayer();if(l){sepia(l,ctx.selection.hasSelection()?&ctx.selection:nullptr);pushHistorySnapshot();}}
        ImGui::EndMenu();}
    if(ImGui::BeginMenu(_("滤镜"))){
        if(ImGui::MenuItem(_("高斯模糊...")))s_showFilter=true;
        if(ImGui::MenuItem(_("运动模糊...")))s_showFilter=true;
        if(ImGui::MenuItem(_("锐化...")))s_showFilter=true;
        if(ImGui::MenuItem(_("浮雕"))){Layer*l=ctx.activeLayer();if(l){emboss(l,ctx.selection.hasSelection()?&ctx.selection:nullptr);pushHistorySnapshot();}}
        if(ImGui::MenuItem(_("边缘检测"))){Layer*l=ctx.activeLayer();if(l){edgeDetect(l,ctx.selection.hasSelection()?&ctx.selection:nullptr);pushHistorySnapshot();}}
        if(ImGui::MenuItem(_("噪点...")))s_showFilter=true;
        if(ImGui::MenuItem(_("暗角...")))s_showFilter=true;
        ImGui::EndMenu();}
    if(ImGui::BeginMenu(_("AI编辑"))){if(ImGui::MenuItem(_("AI面板...")))s_showAI=!s_showAI;ImGui::EndMenu();}
    if(ImGui::BeginMenu(_("视图"))){
        if(ImGui::MenuItem(_("放大"),"+"))zoomAt(scrW(),scrH(),1.5f);
        if(ImGui::MenuItem(_("缩小"),"-"))zoomAt(scrW(),scrH(),1.f/1.5f);
        if(ImGui::MenuItem(_("适合屏幕"),"0")){ctx.viewScale=std::min(ImGui::GetIO().DisplaySize.x/ctx.canvasW,ImGui::GetIO().DisplaySize.y/ctx.canvasH)*0.8f;ctx.viewOffsetX=0;ctx.viewOffsetY=0;}
        if(ImGui::MenuItem(_("实际尺寸"),"1")){ctx.viewScale=1.f;ctx.viewOffsetX=0;ctx.viewOffsetY=0;}
        ImGui::Separator();
        if(ImGui::MenuItem(_("触摸模式"),nullptr,ctx.inputMode==InputMode::Touch))ctx.inputMode=(ctx.inputMode==InputMode::Touch)?InputMode::MouseTouch:InputMode::Touch;
        ImGui::EndMenu();}
    ImGui::EndMainMenuBar();ImGui::PopStyleVar();
}
static void renderToolbar(){
    ImGuiWindowFlags f=ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings;
    ImGui::SetNextWindowPos(ImVec2(0,20));ImGui::SetNextWindowSize(ImVec2(44,ImGui::GetIO().DisplaySize.y-60));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,ImVec2(4,4));ImGui::Begin("##Toolbar",nullptr,f);
    toolBtn(Tool::Brush,EDI_Brush,_("画笔(B)"));toolBtn(Tool::Eraser,EDI_Eraser,_("橡皮擦(E)"));
    toolBtn(Tool::Fill,EDI_Fill,_("填充(F)"));toolBtn(Tool::Gradient,EDI_Gradient,_("渐变(G)"));
    toolBtn(Tool::Text,EDI_Text,_("文字(T)"));toolBtn(Tool::Eyedropper,EDI_Picker,_("取色器(I)"));
    ImGui::Separator();
    toolBtn(Tool::SelectRect,EDI_SelRect,_("矩形选择(R)"));toolBtn(Tool::SelectLasso,EDI_SelLasso,_("套索(L)"));
    toolBtn(Tool::SelectMagic,EDI_SelMagic,_("魔术棒(W)"));toolBtn(Tool::SelectEllipse,EDI_SelEllipse,_("椭圆选择(O)"));
    ImGui::Separator();
    toolBtn(Tool::Move,EDI_Move,_("移动(M)"));toolBtn(Tool::Hand,EDI_Hand,_("平移(H)"));toolBtn(Tool::Zoom,EDI_Zoom,_("缩放(Z)"));
    ImGui::End();ImGui::PopStyleVar();
}
static void renderLayerPanel(){
    auto&ctx=editorCtx();ImGuiWindowFlags f=ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings;
    float pw=220;ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x-pw,20));
    ImGui::SetNextWindowSize(ImVec2(pw,ImGui::GetIO().DisplaySize.y*0.5f-30));ImGui::Begin("##Layers",nullptr,f);
    ImGui::Text("%s",_("图层"));ImGui::Separator();
    for(int i=(int)ctx.layers.size()-1;i>=0;i--){
        auto&layer=ctx.layers[i];ImGui::PushID(i);
        ImGuiWindow*lw=ImGui::GetCurrentWindow();
        if(!lw->SkipItems){ImGuiID vid=lw->GetID("#vis");ImRect vbb(lw->DC.CursorPos,{lw->DC.CursorPos.x+24,lw->DC.CursorPos.y+24});ImGui::ItemSize(ImVec2(24,24));if(ImGui::ItemAdd(vbb,vid)){bool vh,vd;if(ImGui::ButtonBehavior(vbb,vid,&vh,&vd)){layer->visible=!layer->visible;ctx.markDirty();}ImDrawList*dl=lw->DrawList;ImU32 vc=layer->visible?IM_COL32(200,200,210,255):IM_COL32(120,120,130,255);ImVec2 c2=vbb.GetCenter();dl->AddEllipse(c2,{8,5},vc,16,vh?2.f:1.5f);if(layer->visible)dl->AddCircleFilled(c2,2.5f,vc,8);else dl->AddLine({vbb.Min.x+4,c2.y},{vbb.Max.x-4,c2.y},vc,2.f);}}
        ImGui::SameLine();bool sel=(i==ctx.activeLayerIdx);
        if(sel)ImGui::PushStyleColor(ImGuiCol_Button,ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        if(ImGui::Button((layer->name+"##ly").c_str(),ImVec2(-1,24)))ctx.activeLayerIdx=i;
        if(sel)ImGui::PopStyleColor();ImGui::PopID();
    }
    ImGui::Separator();float bw=(pw-24)/4.f;
    if(ImGui::Button("+",ImVec2(bw,24))){ctx.addLayer("Layer "+std::to_string(ctx.layers.size()));pushHistorySnapshot();}
    ImGui::SameLine();if(ImGui::Button(_("复"),ImVec2(bw,24))){ctx.duplicateLayer(ctx.activeLayerIdx);pushHistorySnapshot();}
    ImGui::SameLine();if(ImGui::Button(_("合"),ImVec2(bw,24))){ctx.mergeDown(ctx.activeLayerIdx);pushHistorySnapshot();}
    ImGui::SameLine();if(ImGui::Button(_("删"),ImVec2(bw,24))){ctx.deleteLayer(ctx.activeLayerIdx);pushHistorySnapshot();}
    Layer*al=ctx.activeLayer();if(al){ImGui::Separator();ImGui::Text("%s:",_("不透明度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##op",&al->opacity,0.f,1.f);
    ImGui::Text("%s:",_("混合模式"));ImGui::SetNextItemWidth(-1);const char*bn[]={"Normal","Multiply","Screen","Overlay","Darken","Lighten","Color Dodge","Color Burn","Soft Light","Hard Light","Difference","Exclusion","Hue","Saturation","Color","Luminosity"};ImGui::Combo("##bl",&al->blendMode,bn,BlendCount);}
    ImGui::End();
}

// ============================================================================
// 属性面板 + 状态栏 + 画布交互 + 浮动面板 + 主入口
// ============================================================================
static void renderPropsPanel(){
    auto&ctx=editorCtx();ImGuiWindowFlags f=ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings;
    float pw=220;float ph=ImGui::GetIO().DisplaySize.y;float py=20+ph*0.5f+4;
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x-pw,py));
    ImGui::SetNextWindowSize(ImVec2(pw,ph*0.5f-4));ImGui::Begin("##Props",nullptr,f);
    ImGui::Text("%s",_("属性"));ImGui::Separator();
    auto colorEdit=[&](const char*id,uint8_t c[4]){ImVec4 col(c[0]/255.f,c[1]/255.f,c[2]/255.f,c[3]/255.f);ImGui::ColorEdit4(id,(float*)&col);c[0]=(uint8_t)(col.x*255);c[1]=(uint8_t)(col.y*255);c[2]=(uint8_t)(col.z*255);c[3]=(uint8_t)(col.w*255);};
    switch(ctx.currentTool){
    case Tool::Brush:case Tool::Eraser:{
        bool er=ctx.currentTool==Tool::Eraser;
        ImGui::Text("%s: %s",_("工具"),er?_("橡皮擦"):_("画笔"));ImGui::Separator();
        ImGui::Text("%s:",_("大小"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##bs",&ctx.brush.size,1,500,"%.0fpx");
        ImGui::Text("%s:",_("硬度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##bh",&ctx.brush.hardness,0,1);
        ImGui::Text("%s:",_("不透明度"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##bo",&ctx.brush.opacity,0,1);
        ImGui::Text("%s:",_("流量"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##bf",&ctx.brush.flow,0,1);
        if(!er){ImGui::Text("%s:",_("颜色"));colorEdit("##bc",ctx.brush.color);}break;}
    case Tool::Fill:
        ImGui::Text("%s",_("油漆桶"));ImGui::Separator();ImGui::Text("%s:",_("颜色"));colorEdit("##fc",ctx.brush.color);
        ImGui::Text("%s:",_("容差"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##ft",&ctx.fillParams.tolerance,0,255);
        ImGui::Checkbox(_("连续填充"),&ctx.fillParams.contiguous);break;
    case Tool::Gradient:
        ImGui::Text("%s",_("渐变"));ImGui::Separator();{const char*ty[]={"线性","径向","角度"};ImGui::Combo(_("类型"),&ctx.gradient.type,ty,3);}
        ImGui::Text("%s:",_("起始色"));colorEdit("##g1",ctx.gradient.c1);ImGui::Text("%s:",_("终止色"));colorEdit("##g2",ctx.gradient.c2);break;
    case Tool::Text:
        ImGui::Text("%s",_("文字"));ImGui::Separator();ImGui::Text("%s:",_("内容"));ImGui::SetNextItemWidth(-1);
        {char buf[256];strncpy(buf,ctx.textParams.text.c_str(),255);buf[255]=0;if(ImGui::InputText("##ti",buf,256))ctx.textParams.text=buf;}
        ImGui::Text("%s:",_("字号"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##fs",&ctx.textParams.fontSize,8,200);
        ImGui::Text("%s:",_("颜色"));colorEdit("##tc",ctx.textParams.color);
        if(ImGui::Button(_("点击画布放置"),ImVec2(-1,30)))s_text.placing=true;break;
    case Tool::SelectMagic:
        ImGui::Text("%s",_("魔术棒"));ImGui::Separator();ImGui::Text("%s:",_("容差"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##mt",&ctx.magicWand.tolerance,0,255);
        ImGui::Checkbox(_("连续"),&ctx.magicWand.contiguous);ImGui::Text("%s:",_("羽化"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##mf",&ctx.magicWand.feather,0,50);break;
    case Tool::SelectRect:case Tool::SelectEllipse:case Tool::SelectLasso:
        ImGui::Text("%s",_("选择"));ImGui::Separator();ImGui::Text("%s:",_("羽化"));ImGui::SetNextItemWidth(-1);ImGui::SliderFloat("##sf",&ctx.selectionFeather,0,50);break;
    default:ImGui::Text("%s",_("无可用属性"));break;
    }
    if(ctx.selection.hasSelection()){ImGui::Separator();if(ImGui::Button(_("反选"),ImVec2(-1,24)))invertSelection(ctx.selection);}
    ImGui::End();
}
static void renderStatusBar(){
    auto&ctx=editorCtx();ImGuiWindowFlags f=ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings;
    float bh=24;ImGui::SetNextWindowPos(ImVec2(0,ImGui::GetIO().DisplaySize.y-bh));ImGui::SetNextWindowSize(ImVec2(ImGui::GetIO().DisplaySize.x,bh));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,ImVec2(8,2));ImGui::Begin("##SB",nullptr,f);
    float mx=ImGui::GetIO().MousePos.x,my=ImGui::GetIO().MousePos.y,cx,cy;ctx.screenToCanvas(mx,my,cx,cy);
    const char*tn="";switch(ctx.currentTool){case Tool::Brush:tn=_("画笔");break;case Tool::Eraser:tn=_("橡皮擦");break;case Tool::Fill:tn=_("填充");break;case Tool::Gradient:tn=_("渐变");break;case Tool::Text:tn=_("文字");break;case Tool::Eyedropper:tn=_("取色器");break;case Tool::SelectRect:tn=_("矩形");break;case Tool::SelectLasso:tn=_("套索");break;case Tool::SelectMagic:tn=_("魔术棒");break;case Tool::SelectEllipse:tn=_("椭圆");break;case Tool::Move:tn=_("移动");break;case Tool::Hand:tn=_("平移");break;case Tool::Zoom:tn=_("缩放");break;default:break;}
    ImGui::Text("%s:%s|%s:%.0f%%|%s:%dx%d|(%d,%d)|%s:%s",_("工具"),tn,_("缩放"),ctx.viewScale*100,_("画布"),ctx.canvasW,ctx.canvasH,(int)cx,(int)cy,_("模式"),ctx.inputMode==InputMode::Touch?_("触摸"):_("键鼠"));
    ImGui::End();ImGui::PopStyleVar();
}

static void handleToolAction(float cx,float cy,bool mDown,bool mClick){
    auto&ctx=editorCtx();Layer*l=ctx.activeLayer();if(!l)return;
    int ix=(int)cx,iy=(int)cy;bool inCanvas=(ix>=0&&ix<ctx.canvasW&&iy>=0&&iy<ctx.canvasH);
    Selection*sp=ctx.selection.hasSelection()?&ctx.selection:nullptr;
    switch(ctx.currentTool){
    case Tool::Brush:if(mDown&&inCanvas){if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;paintDot(l,cx,cy,ctx.brush.size*0.5f,ctx.brush.color,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,false,sp);}else{paintLine(l,s_paint.lx,s_paint.ly,cx,cy,ctx.brush.size*0.5f,ctx.brush.color,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,false,sp);s_paint.lx=cx;s_paint.ly=cy;}l->texDirty=true;ctx.markDirty();}break;
    case Tool::Eraser:if(mDown&&inCanvas){uint8_t ec[4]={0,0,0,0};if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;paintDot(l,cx,cy,ctx.brush.size*0.5f,ec,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,true,sp);}else{paintLine(l,s_paint.lx,s_paint.ly,cx,cy,ctx.brush.size*0.5f,ec,ctx.brush.hardness,ctx.brush.opacity*ctx.brush.flow,true,sp);s_paint.lx=cx;s_paint.ly=cy;}l->texDirty=true;ctx.markDirty();}break;
    case Tool::Fill:if(mClick&&inCanvas){floodFill(l,ix,iy,ctx.brush.color,ctx.fillParams.tolerance,ctx.fillParams.contiguous,sp);l->texDirty=true;ctx.markDirty();pushHistorySnapshot();}break;
    case Tool::Gradient:if(mDown&&inCanvas){if(!s_grad.drag){s_grad.drag=true;s_grad.sx=cx;s_grad.sy=cy;}}break;
    case Tool::Eyedropper:if(mClick&&inCanvas){uint8_t p[4];getPixel(l,ix,iy,p);memcpy(ctx.brush.color,p,4);}break;
    case Tool::SelectRect:if(mClick&&!s_sel.sel){s_sel.sel=true;s_sel.sx=cx;s_sel.sy=cy;}if(mDown&&s_sel.sel){s_sel.cx=cx;s_sel.cy=cy;selectRect(ctx.selection,ctx.canvasW,ctx.canvasH,(int)s_sel.sx,(int)s_sel.sy,(int)s_sel.cx,(int)s_sel.cy,ctx.selectionFeather);}break;
    case Tool::SelectEllipse:if(mClick&&!s_sel.sel){s_sel.sel=true;s_sel.sx=cx;s_sel.sy=cy;}if(mDown&&s_sel.sel){s_sel.cx=cx;s_sel.cy=cy;float tcx=(s_sel.sx+s_sel.cx)*0.5f,tcy=(s_sel.sy+s_sel.cy)*0.5f,rx=std::abs(s_sel.cx-s_sel.sx)*0.5f,ry=std::abs(s_sel.cy-s_sel.sy)*0.5f;selectEllipse(ctx.selection,ctx.canvasW,ctx.canvasH,(int)tcx,(int)tcy,rx,ry,ctx.selectionFeather);}break;
    case Tool::SelectLasso:if(mClick&&!s_sel.sel){s_sel.sel=true;s_sel.lasso.clear();s_sel.lasso.push_back(cx);s_sel.lasso.push_back(cy);}if(mDown&&s_sel.sel){float lx=s_sel.lasso[s_sel.lasso.size()-2],ly=s_sel.lasso[s_sel.lasso.size()-1];if((cx-lx)*(cx-lx)+(cy-ly)*(cy-ly)>16){s_sel.lasso.push_back(cx);s_sel.lasso.push_back(cy);}}break;
    case Tool::SelectMagic:if(mClick&&inCanvas&&l)selectMagicWand(ctx.selection,l,ix,iy,ctx.magicWand.tolerance,ctx.magicWand.contiguous,ctx.magicWand.feather);break;
    case Tool::Move:if(mDown&&l){if(!s_paint.painting){s_paint.painting=true;s_paint.lx=cx;s_paint.ly=cy;}else{l->offsetX+=cx-s_paint.lx;l->offsetY+=cy-s_paint.ly;s_paint.lx=cx;s_paint.ly=cy;ctx.markDirty();}}break;
    case Tool::Hand:if(mDown){ImGuiIO&io=ImGui::GetIO();ctx.viewOffsetX+=io.MouseDelta.x;ctx.viewOffsetY+=io.MouseDelta.y;}break;
    case Tool::Zoom:if(mClick)zoomAt(ImGui::GetMousePos().x,ImGui::GetMousePos().y,1.2f);break;
    case Tool::Text:if(mClick&&inCanvas&&s_text.placing){if(l&&!ctx.textParams.text.empty()){renderTextToLayer(l,cx,cy,ctx.textParams.text,ctx.textParams.fontSize,ctx.textParams.color,sp);s_text.placing=false;pushHistorySnapshot();}}break;
    default:break;
    }
    if(!mDown&&s_sel.sel&&ctx.currentTool==Tool::SelectLasso){if(s_sel.lasso.size()>=6)selectLasso(ctx.selection,ctx.canvasW,ctx.canvasH,s_sel.lasso,ctx.selectionFeather);s_sel.sel=false;s_sel.lasso.clear();}
}

static void renderCanvas(){
    auto&ctx=editorCtx();auto&io=ImGui::GetIO();
    ImGuiWindowFlags f=ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoBackground|ImGuiWindowFlags_NoBringToFrontOnFocus;
    ImGui::SetNextWindowPos(ImVec2(44,20));float rp=220;
    ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x-44-rp,io.DisplaySize.y-20-24));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,ImVec2(0,0));ImGui::Begin("##Canvas",nullptr,f);
    ImVec2 cp=ImGui::GetCursorScreenPos();ImVec2 cs=ImGui::GetContentRegionAvail();ImDrawList*dl=ImGui::GetWindowDrawList();
    dl->AddRectFilled(cp,{cp.x+cs.x,cp.y+cs.y},IM_COL32(35,35,38,255));
    uint32_t ct=getCompositeTexture();
    if(ct){float dx,dy,dw,dh;ctx.getCanvasScreenRect(dx,dy,dw,dh);dx-=cp.x;dy-=cp.y;
        // 棋盘格
        float chk=12.f;int cr=(int)std::ceil(dh/chk),cc=(int)std::ceil(dw/chk);
        for(int y=0;y<cr;y++)for(int x=0;x<cc;x++){ImU32 col=((x+y)%2==0)?IM_COL32(200,200,200,255):IM_COL32(150,150,150,255);float x0=cp.x+dx+x*chk,y0=cp.y+dy+y*chk;dl->AddRectFilled({x0,y0},{std::min(x0+chk,cp.x+dx+dw),std::min(y0+chk,cp.y+dy+dh)},col);}
        ImGui::SetCursorScreenPos({cp.x+dx,cp.y+dy});ImGui::Image(toImTex(ct),ImVec2(dw,dh));ImGui::SetCursorScreenPos(cp);
        dl->AddRect({cp.x+dx-1,cp.y+dy-1},{cp.x+dx+dw+1,cp.y+dy+dh+1},IM_COL32(0,0,0,100));
    }
    ImVec2 mp=ImGui::GetMousePos();float sx=mp.x,sy=mp.y,cx,cy;ctx.screenToCanvas(sx,sy,cx,cy);
    bool hov=ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenOverlapped);
    bool mDown=ImGui::IsMouseDown(ImGuiMouseButton_Left)&&hov;
    bool mClick=ImGui::IsMouseClicked(ImGuiMouseButton_Left)&&hov;
    bool mRel=ImGui::IsMouseReleased(ImGuiMouseButton_Left);
    handleToolAction(cx,cy,mDown,mClick);
    if(mRel&&s_paint.painting){s_paint.painting=false;pushHistorySnapshot();}
    if(mRel&&s_sel.sel&&ctx.currentTool!=Tool::SelectLasso){s_sel.sel=false;if(ctx.selection.hasSelection())pushHistorySnapshot();}
    if(mRel&&s_grad.drag){s_grad.drag=false;Layer*l=ctx.activeLayer();if(l){float ccx,ccy;ctx.screenToCanvas(io.MousePos.x,io.MousePos.y,ccx,ccy);drawGradient(l,s_grad.sx,s_grad.sy,ccx,ccy,ctx.gradient.c1,ctx.gradient.c2,ctx.gradient.type,ctx.selection.hasSelection()?&ctx.selection:nullptr);l->texDirty=true;ctx.markDirty();}pushHistorySnapshot();}
    // 右键平移
    if(ImGui::IsMouseDown(ImGuiMouseButton_Right)&&hov&&!s_paint.painting){static float rsx,rsy,rox,roy;if(ImGui::IsMouseClicked(ImGuiMouseButton_Right)){rsx=sx;rsy=sy;rox=ctx.viewOffsetX;roy=ctx.viewOffsetY;}ctx.viewOffsetX=rox+(sx-rsx);ctx.viewOffsetY=roy+(sy-rsy);}
    // 滚轮缩放
    if(hov&&io.MouseWheel!=0)zoomAt(sx,sy,io.MouseWheel>0?1.15f:1.f/1.15f);
    // 蚂蚁线
    if(ctx.selection.hasSelection()&&!ctx.selection.mask.empty()){float bx,by,bw,bh;ctx.getCanvasScreenRect(bx,by,bw,bh);double t=ImGui::GetTime();float off=(float)fmod(t*30,16);dl->AddRect({bx,by},{bx+bw,by+bh},IM_COL32(0,0,0,200),0,0,1.5f);dl->AddRect({bx+1,by+1},{bx+bw-1,by+bh-1},IM_COL32(255,255,255,200),0,0,1.5f);}
    // 画笔光标
    if(hov&&(ctx.currentTool==Tool::Brush||ctx.currentTool==Tool::Eraser)&&ctx.viewScale>0){float br=ctx.brush.size*0.5f*ctx.viewScale;dl->AddCircle({sx,sy},br,ctx.currentTool==Tool::Eraser?IM_COL32(255,100,100,200):IM_COL32(255,255,255,200),32,1.5f);}
    ImGui::End();ImGui::PopStyleVar();
}

static void handleKeys(){
    auto&ctx=editorCtx();ImGuiIO&io=ImGui::GetIO();
    if(io.KeyCtrl){if(ImGui::IsKeyPressed(ImGuiKey_Z)){io.KeyShift?redoHistory():undoHistory();}if(ImGui::IsKeyPressed(ImGuiKey_Y))redoHistory();if(ImGui::IsKeyPressed(ImGuiKey_S))editorSave(io.KeyShift);if(ImGui::IsKeyPressed(ImGuiKey_A))ctx.selection.selectAll(ctx.canvasW,ctx.canvasH);if(ImGui::IsKeyPressed(ImGuiKey_D))ctx.selection.clear();if(ImGui::IsKeyPressed(ImGuiKey_C))copySelection(ctx,s_clip);if(ImGui::IsKeyPressed(ImGuiKey_X)){if(cutSelection(ctx,s_clip))pushHistorySnapshot();}if(ImGui::IsKeyPressed(ImGuiKey_V)&&s_clip.w>0)pasteSelection(ctx,s_clip);if(ImGui::IsKeyPressed(ImGuiKey_I)&&io.KeyShift)invertSelection(ctx.selection);return;}
    if(!io.WantTextInput){if(ImGui::IsKeyPressed(ImGuiKey_B))ctx.currentTool=Tool::Brush;if(ImGui::IsKeyPressed(ImGuiKey_E))ctx.currentTool=Tool::Eraser;if(ImGui::IsKeyPressed(ImGuiKey_F))ctx.currentTool=Tool::Fill;if(ImGui::IsKeyPressed(ImGuiKey_G))ctx.currentTool=Tool::Gradient;if(ImGui::IsKeyPressed(ImGuiKey_T))ctx.currentTool=Tool::Text;if(ImGui::IsKeyPressed(ImGuiKey_I))ctx.currentTool=Tool::Eyedropper;if(ImGui::IsKeyPressed(ImGuiKey_R))ctx.currentTool=Tool::SelectRect;if(ImGui::IsKeyPressed(ImGuiKey_L))ctx.currentTool=Tool::SelectLasso;if(ImGui::IsKeyPressed(ImGuiKey_W))ctx.currentTool=Tool::SelectMagic;if(ImGui::IsKeyPressed(ImGuiKey_O))ctx.currentTool=Tool::SelectEllipse;if(ImGui::IsKeyPressed(ImGuiKey_M))ctx.currentTool=Tool::Move;if(ImGui::IsKeyPressed(ImGuiKey_H))ctx.currentTool=Tool::Hand;if(ImGui::IsKeyPressed(ImGuiKey_Z))ctx.currentTool=Tool::Zoom;if(ImGui::IsKeyPressed(ImGuiKey_Escape))exitEditor();}
}

static void renderAdjustPanel(){
    if(!s_showAdjust)return;auto&ctx=editorCtx();
    ImGui::SetNextWindowSize(ImVec2(360,280),ImGuiCond_FirstUseEver);
    if(!ImGui::Begin(_("调光调色"),&s_showAdjust)){ImGui::End();return;}
    static int tab=0;if(ImGui::BeginTabBar("##AT")){if(ImGui::BeginTabItem(_("亮度/对比度"))){tab=0;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("色相/饱和度"))){tab=1;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("色阶"))){tab=2;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("色彩平衡"))){tab=3;ImGui::EndTabItem();}ImGui::EndTabBar();}
    static std::vector<uint8_t> snap;static int snapL=-1,snapT=-1;Layer*al=ctx.activeLayer();
    if(al&&(snapL!=ctx.activeLayerIdx||snapT!=tab)){snap=al->pixels;snapL=ctx.activeLayerIdx;snapT=tab;}
    static float sb=0,sc=0,sh=0,ss=0,sl=0,stemp=0,stint=0;static int sbp=0,swp=255;static float sgamma=1;
    ImGui::PushID(tab);
    switch(tab){case 0:ImGui::SliderFloat(_("亮度"),&sb,-100,100);ImGui::SliderFloat(_("对比度"),&sc,-100,100);break;case 1:ImGui::SliderFloat(_("色相"),&sh,-180,180);ImGui::SliderFloat(_("饱和度"),&ss,-100,100);ImGui::SliderFloat(_("明度"),&sl,-100,100);break;case 2:ImGui::SliderInt(_("黑场"),&sbp,0,254);ImGui::SliderInt(_("白场"),&swp,sbp+1,255);ImGui::SliderFloat(_("Gamma"),&sgamma,0.1f,9.99f);break;case 3:ImGui::SliderFloat(_("色温"),&stemp,-100,100);ImGui::SliderFloat(_("色调"),&stint,-100,100);break;}
    ImGui::Separator();Selection*sp=ctx.selection.hasSelection()?&ctx.selection:nullptr;
    static float p0=999,p1=999,p2=999,p3=999,p4=999,p5=999,p6=999,p7=999,p8=999;static int pt=-1;bool need=(pt!=tab);
    switch(tab){case 0:need=need||sb!=p0||sc!=p1;break;case 1:need=need||sh!=p2||ss!=p3||sl!=p4;break;case 2:need=need||sbp!=(int)p5||swp!=(int)p6||sgamma!=p7;break;case 3:need=need||stemp!=p8;break;}
    if(need&&al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());switch(tab){case 0:adjustBrightnessContrast(al,sb,sc,sp);break;case 1:adjustHSL(al,sh,ss,sl,sp);break;case 2:adjustLevels(al,sbp,swp,sgamma,sp);break;case 3:adjustColorBalance(al,stemp,stint,sp);break;}al->texDirty=true;p0=sb;p1=sc;p2=sh;p3=ss;p4=sl;p5=sbp;p6=swp;p7=sgamma;p8=stemp;pt=tab;}
    if(ImGui::Button(_("确定"),ImVec2(80,0))){pushHistorySnapshot();snap.clear();snapL=-1;s_showAdjust=false;sb=sc=sh=ss=sl=stemp=stint=0;sbp=0;swp=255;sgamma=1;}
    ImGui::SameLine();if(ImGui::Button(_("取消"),ImVec2(80,0))){if(al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());al->texDirty=true;}snap.clear();snapL=-1;s_showAdjust=false;}
    ImGui::PopID();ImGui::End();
}
static void renderFilterPanel(){
    if(!s_showFilter)return;auto&ctx=editorCtx();
    ImGui::SetNextWindowSize(ImVec2(340,200),ImGuiCond_FirstUseEver);
    if(!ImGui::Begin(_("滤镜"),&s_showFilter)){ImGui::End();return;}
    static int tab=0;if(ImGui::BeginTabBar("##FT")){if(ImGui::BeginTabItem(_("模糊"))){tab=0;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("锐化"))){tab=1;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("噪点"))){tab=2;ImGui::EndTabItem();}if(ImGui::BeginTabItem(_("暗角"))){tab=3;ImGui::EndTabItem();}ImGui::EndTabBar();}
    static float blurR=5,sharpA=1,noiseA=0.2f,vigA=0.5f,vigS=1;Layer*al=ctx.activeLayer();
    static std::vector<uint8_t> snap;static int sTab=-1;
    if(al&&sTab!=tab){snap=al->pixels;sTab=tab;}
    Selection*sp=ctx.selection.hasSelection()?&ctx.selection:nullptr;ImGui::PushID(tab);
    switch(tab){case 0:ImGui::SliderFloat(_("半径"),&blurR,0.1f,50);break;case 1:ImGui::SliderFloat(_("锐化量"),&sharpA,0.1f,5);break;case 2:ImGui::SliderFloat(_("噪点量"),&noiseA,0,1);break;case 3:ImGui::SliderFloat(_("强度"),&vigA,0,2);ImGui::SliderFloat(_("大小"),&vigS,0.1f,5);break;}
    ImGui::Separator();
    static float p0=-1,p1=-1,p2=-1,p3=-1,p4=-1;static int pt2=-1;bool need=(pt2!=tab);
    switch(tab){case 0:need=need||blurR!=p0;break;case 1:need=need||sharpA!=p1;break;case 2:need=need||noiseA!=p2;break;case 3:need=need||vigA!=p3||vigS!=p4;break;}
    if(need&&al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());switch(tab){case 0:gaussianBlur(al,blurR,sp);break;case 1:sharpen(al,sharpA,sp);break;case 2:addNoise(al,noiseA,sp);break;case 3:vignette(al,vigA,vigS,sp);break;}al->texDirty=true;p0=blurR;p1=sharpA;p2=noiseA;p3=vigA;p4=vigS;pt2=tab;}
    if(ImGui::Button(_("确定"),ImVec2(80,0))){pushHistorySnapshot();snap.clear();sTab=-1;s_showFilter=false;}
    ImGui::SameLine();if(ImGui::Button(_("取消"),ImVec2(80,0))){if(al&&!snap.empty()){memcpy(al->pixels.data(),snap.data(),al->pixels.size());al->texDirty=true;}snap.clear();sTab=-1;s_showFilter=false;}
    ImGui::PopID();ImGui::End();
}
static void renderCanvasPanel(){
    if(!s_showCanvas)return;auto&ctx=editorCtx();
    ImGui::SetNextWindowSize(ImVec2(340,220),ImGuiCond_FirstUseEver);
    if(!ImGui::Begin(_("画布设置"),&s_showCanvas)){ImGui::End();return;}
    static int sw=0,sh=0;if(sw==0){sw=ctx.canvasW;sh=ctx.canvasH;}
    ImGui::InputInt(_("宽度"),&sw);ImGui::InputInt(_("高度"),&sh);ImGui::Separator();
    const char*ps[]={_("原图尺寸"),"1920x1080","1280x720","1080x1080"};int dm[][2]={{ctx.canvasW,ctx.canvasH},{1920,1080},{1280,720},{1080,1080}};
    for(int i=0;i<4;i++)if(ImGui::Button(ps[i],ImVec2(-1,24))){sw=dm[i][0];sh=dm[i][1];}
    ImGui::Separator();
    if(ImGui::Button(_("调整"),ImVec2(-1,30))){int nw=std::max(1,sw),nh=std::max(1,sh);for(auto&l:ctx.layers){std::vector<uint8_t>np((size_t)nw*nh*4,0);int cw2=std::min(l->w,nw),ch2=std::min(l->h,nh);for(int y=0;y<ch2;y++)memcpy(np.data()+(size_t)y*nw*4,l->rowPtr(y),cw2*4);l->pixels=std::move(np);l->w=nw;l->h=nh;l->texDirty=true;l->releaseTexture();}ctx.canvasW=nw;ctx.canvasH=nh;ctx.selection.reset(nw,nh);pushHistorySnapshot();s_showCanvas=false;}
    ImGui::End();
}
static void renderCropPanel(){
    if(!s_showCrop)return;auto&ctx=editorCtx();
    ImGui::SetNextWindowSize(ImVec2(300,160),ImGuiCond_FirstUseEver);
    if(!ImGui::Begin(_("裁剪"),&s_showCrop)){ImGui::End();return;}
    static int sx=0,sy=0,sw=0,sh=0;if(sw==0){sw=ctx.canvasW;sh=ctx.canvasH;}
    ImGui::InputInt(_("X"),&sx);ImGui::InputInt(_("Y"),&sy);ImGui::InputInt(_("宽度"),&sw);ImGui::InputInt(_("高度"),&sh);
    if(ImGui::Button(_("裁剪"),ImVec2(-1,30))){sx=std::max(0,sx);sy=std::max(0,sy);sw=std::min(sw,ctx.canvasW-sx);sh=std::min(sh,ctx.canvasH-sy);
        if(sw>0&&sh>0){for(auto&l:ctx.layers){std::vector<uint8_t>np((size_t)sw*sh*4,0);int cw2=std::min(sw,l->w-sx),ch2=std::min(sh,l->h-sy);if(sx>=0&&sy>=0&&cw2>0&&ch2>0)for(int y=0;y<ch2;y++)memcpy(np.data()+(size_t)y*sw*4,l->rowPtr(sy+y)+sx*4,cw2*4);l->pixels=std::move(np);l->w=sw;l->h=sh;l->texDirty=true;l->releaseTexture();}ctx.canvasW=sw;ctx.canvasH=sh;ctx.selection.reset(sw,sh);pushHistorySnapshot();}
        s_showCrop=false;}
    ImGui::End();
}
static void renderAIPanel(){
    if(!s_showAI)return;ImGui::SetNextWindowSize(ImVec2(400,320),ImGuiCond_FirstUseEver);
    if(!ImGui::Begin(_("AI图片编辑"),&s_showAI)){ImGui::End();return;}
    ImGui::TextWrapped("%s",_("AI编辑功能需要配置API接口。"));
    ImGui::Separator();static char url[256]="",key[128]="";
    ImGui::InputText("##url",url,256);ImGui::InputText("##key",key,128,ImGuiInputTextFlags_Password);
    if(ImGui::Button(_("自动抠图"),ImVec2(-1,30)))ImGui::OpenPopup("##AI");
    if(ImGui::BeginPopup("##AI")){ImGui::Text("%s",_("开发中..."));ImGui::EndPopup();}
    ImGui::End();
}

void renderEditorUI(){
    if(!isEditorActive())return;
    renderMenuBar();renderToolbar();renderCanvas();renderLayerPanel();renderPropsPanel();renderStatusBar();
    renderAdjustPanel();renderFilterPanel();renderCanvasPanel();renderCropPanel();renderAIPanel();
}

void updateEditor(){
    s_frameBuilt=false;if(!isEditorActive())return;
    if(!ensureEditorInitialized())return;
    auto&ctx=editorCtx();if(ctx.canvasW<=0||ctx.layers.empty())return;
    handleKeys();
    editorAutoBackup();
    auto&v=g_viewer;
#ifdef FCC_USE_DX11
    ImGui_ImplWin32_NewFrame();ImGui_ImplDX11_NewFrame();
#else
    extern void ImGui_ImplGlfw_NewFrame();extern void ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();ImGui_ImplOpenGL3_NewFrame();
#endif
    ImGuiIO&io=ImGui::GetIO();io.DisplaySize=ImVec2(v.screenW,v.screenH);io.DisplayFramebufferScale=ImVec2(1,1);
    ImGui::NewFrame();float uiSize=dpi((float)g_config.uiFontSize);
    ImGui::GetStyle().FontSizeBase=uiSize;ImGui::PushFont(nullptr,uiSize);
    renderEditorUI();ImGui::PopFont();ImGui::Render();s_frameBuilt=true;
}
bool editorFrameBuilt(){return s_frameBuilt;}

// 触摸输入回调 (Win32 WM_TOUCH → 编辑器手势)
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
    if(n==1){if(!tg.active){tg.active=true;tg.panning=true;tg.zooming=false;tg.touchPoints=1;tg.startX=ap[0];tg.startY=ap[1];tg.startOffsetX=ctx.viewOffsetX;tg.startOffsetY=ctx.viewOffsetY;}else if(tg.panning){ctx.viewOffsetX=tg.startOffsetX+(ap[0]-tg.startX);ctx.viewOffsetY=tg.startOffsetY+(ap[1]-tg.startY);}}
    else if(n>=2){float dx=ap[2]-ap[0],dy=ap[3]-ap[1],dist=std::sqrt(dx*dx+dy*dy);if(!tg.zooming){tg.zooming=true;tg.panning=false;tg.startDist=dist;tg.startScale=ctx.viewScale;tg.touchPoints=2;}else if(tg.startDist>10){float f=dist/tg.startDist;ctx.viewScale=std::clamp(tg.startScale*f,0.05f,32.f);}}
#endif
}
} // namespace editor
