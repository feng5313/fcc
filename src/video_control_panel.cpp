// ============================================================================
// icc — 视频播放控制面板 (ImGui)
// 独立ImGui窗口，定位在视频底部，避免与InvisibleButton冲突
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS
#include "video_control_panel.h"
#include "viewer.h"
#include "config.h"
#include "video_player.h"
#include "image_ops.h"
#include "image_list.h"
#include "log.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <cstring>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// ── 状态 ──
static float s_alpha = 0.0f;
static float s_lastMX = 0, s_lastMY = 0;
static double s_lastMoveT = 0;
static float s_pX=0, s_pY=0, s_pW=0, s_pH=0;
static int s_loopMode = 1;       // 0=不循环, 1=文件循环, 2=列表循环
static bool s_loopApplied = false; // 首次应用循环状态
static bool s_seeking = false;
static double s_seekTarget = 0;
static int s_seekHoldFrames = 0; // seek后保持显示seekTarget的帧数

static void fmtTime(double sec, char* buf, int sz) {
    if (sec<0) sec=0;
    snprintf(buf, sz, "%d:%02d", (int)(sec/60), (int)sec%60);
}

static ImU32 cIc(int a){return IM_COL32(210,210,215,a);}
static ImU32 cIcHi(int a){return IM_COL32(180,180,190,a);}
static ImU32 cHov(int a){return IM_COL32(255,255,255,a*40/255);}
static ImU32 cAct(int a){return IM_COL32(255,255,255,a*70/255);}

enum IC{IC_Play,IC_Pause,IC_Prev,IC_Next,IC_RW,IC_FF,IC_FB,IC_FD,
        IC_LoopNone,IC_LoopFile,IC_LoopList,IC_FS,IC_Volume,IC_Mute};

static bool iconBtn(const char* id, IC ic, ImVec2 sz, int a, bool hl=false) {
    ImGuiWindow* w=ImGui::GetCurrentWindow();
    if(w->SkipItems) return false;
    ImGuiID gid=w->GetID(id);
    ImRect bb(w->DC.CursorPos,{w->DC.CursorPos.x+sz.x,w->DC.CursorPos.y+sz.y});
    ImGui::ItemSize(sz,0);
    if(!ImGui::ItemAdd(bb,gid)) return false;
    bool hov,held; bool p=ImGui::ButtonBehavior(bb,gid,&hov,&held);
    ImU32 bg=p?cAct(a):(hov?cHov(a):0);
    ImDrawList* dl=w->DrawList;
    if(bg) dl->AddRectFilled(bb.Min,bb.Max,bg,3.0f);
    ImU32 col=hl?cIcHi(a):cIc(a);
    float cx=bb.GetCenter().x,cy=bb.GetCenter().y;
    float s=std::min(sz.x,sz.y)*0.35f;
    // SVG 24x24 坐标 → 屏幕坐标转换器
    auto P=[&](float sx,float sy)->ImVec2{
        return {cx+(sx-12.0f)/12.0f*s, cy+(sy-12.0f)/12.0f*s};
    };
    auto tri=[&](float ox,float oy,bool r){
        float h=s*0.75f;
        if(r) dl->AddTriangleFilled({ox-s*0.5f,oy-h},{ox-s*0.5f,oy+h},{ox+s*0.6f,oy},col);
        else  dl->AddTriangleFilled({ox+s*0.5f,oy-h},{ox+s*0.5f,oy+h},{ox-s*0.6f,oy},col);
    };
    // 单帧步进专用窄三角形（宽度×0.67）
    auto triN=[&](float ox,float oy,bool r){
        float h=s*0.75f, hw=s*0.335f, tip=s*0.402f;
        if(r) dl->AddTriangleFilled({ox-hw,oy-h},{ox-hw,oy+h},{ox+tip,oy},col);
        else  dl->AddTriangleFilled({ox+hw,oy-h},{ox+hw,oy+h},{ox-tip,oy},col);
    };
    auto vb=[&](float x,float y,float h,float w){
        dl->AddRectFilled({x-w*0.5f,y-h},{x+w*0.5f,y+h},col);
    };
    switch(ic){
    case IC_Play: tri(cx,cy,true); break;
    case IC_Pause: vb(cx-s*0.3f,cy,s*0.6f,s*0.2f); vb(cx+s*0.3f,cy,s*0.6f,s*0.2f); break;
    case IC_Prev: vb(cx-s*0.6f,cy,s*0.6f,s*0.15f); tri(cx+s*0.2f,cy,false); break;
    case IC_Next: vb(cx+s*0.6f,cy,s*0.6f,s*0.15f); tri(cx-s*0.2f,cy,true); break;
    case IC_RW: tri(cx-s*0.25f,cy,false); tri(cx+s*0.25f,cy,false); break;
    case IC_FF: tri(cx-s*0.25f,cy,true); tri(cx+s*0.25f,cy,true); break;
    case IC_FB: triN(cx,cy,false); break;
    case IC_FD: triN(cx,cy,true); break;
    case IC_LoopNone:
    case IC_LoopFile:
    case IC_LoopList:{
        // Material Design "repeat" — 两个箭头组成环形
        // 上箭头（指向右）：右尖 + 水平条 + 左凸出
        // 右尖三角
        dl->AddTriangleFilled(P(21,6),P(17,2),P(17,10),col);
        // 上水平条
        dl->AddQuadFilled(P(5,5),P(17.15,5),P(17.15,7),P(5,7),col);
        // 左凸出
        dl->AddQuadFilled(P(5,7),P(7,7),P(7,11),P(5,11),col);
        // 下箭头（指向左）：左尖 + 水平条 + 右凸出
        // 左尖三角
        dl->AddTriangleFilled(P(3,18),P(7,14),P(7,22),col);
        // 下水平条
        dl->AddQuadFilled(P(6.85,17),P(19,17),P(19,19),P(6.85,19),col);
        // 右凸出
        dl->AddQuadFilled(P(17,13),P(19,13),P(19,17),P(17,17),col);
        // repeat_one：中心"1"
        if(ic==IC_LoopFile){
            float tk=s*0.085f;
            dl->AddLine(P(11.5,10.5),P(11.5,13.5),col,tk);
            dl->AddLine(P(11.5,13.5),P(13,13.5),col,tk);
        }
        // 不循环：红色斜线
        if(ic==IC_LoopNone){
            ImU32 red=IM_COL32(255,90,90,a);
            dl->AddLine(P(5,19),P(19,5),red,s*0.13f);
        }
        break;
    }
    case IC_FS:{
        float o=s*0.75f,l=s*0.4f,tk=s*0.12f;
        dl->AddLine({cx-o,cy-o+l},{cx-o,cy-o},col,tk); dl->AddLine({cx-o,cy-o},{cx-o+l,cy-o},col,tk);
        dl->AddLine({cx+o-l,cy-o},{cx+o,cy-o},col,tk); dl->AddLine({cx+o,cy-o},{cx+o,cy-o+l},col,tk);
        dl->AddLine({cx-o,cy+o-l},{cx-o,cy+o},col,tk); dl->AddLine({cx-o,cy+o},{cx-o+l,cy+o},col,tk);
        dl->AddLine({cx+o-l,cy+o},{cx+o,cy+o},col,tk); dl->AddLine({cx+o,cy+o-l},{cx+o,cy+o},col,tk);
        break;
    }
    case IC_Volume:{
        // Material Design "volume_down" — 喇叭体 + 声波弧
        float cy3=cy+3.0f; // 下移3像素
        auto P3=[&](float sx,float sy)->ImVec2{
            return {cx+(sx-12.0f)/12.0f*s, cy3+(sy-12.0f)/12.0f*s};
        };
        // 喇叭体（凸多边形）
        ImVec2 spk[]={P3(3,15),P3(3,9),P3(7,9),P3(12,4),P3(12,20),P3(7,15)};
        dl->AddConvexPolyFilled(spk,6,col);
        // 声波弧线1（小）
        int segs=6;
        for(int i=0;i<segs;i++){
            float a0=-0.5f+1.0f*i/segs, a1=-0.5f+1.0f*(i+1)/segs;
            float r=s*0.42f;
            ImVec2 c=P3(14.5,12);
            dl->AddLine({c.x+cosf(a0)*r,c.y+sinf(a0)*r},
                        {c.x+cosf(a1)*r,c.y+sinf(a1)*r},col,s*0.085f);
        }
        // 声波弧线2（大）
        for(int i=0;i<segs;i++){
            float a0=-0.5f+1.0f*i/segs, a1=-0.5f+1.0f*(i+1)/segs;
            float r=s*0.75f;
            ImVec2 c=P3(14.5,12);
            dl->AddLine({c.x+cosf(a0)*r,c.y+sinf(a0)*r},
                        {c.x+cosf(a1)*r,c.y+sinf(a1)*r},col,s*0.085f);
        }
        break;
    }
    case IC_Mute:{
        // Material Design "volume_off" — 喇叭体 + X
        float cy3=cy+3.0f; // 下移3像素
        auto P3=[&](float sx,float sy)->ImVec2{
            return {cx+(sx-12.0f)/12.0f*s, cy3+(sy-12.0f)/12.0f*s};
        };
        // 喇叭体
        ImVec2 spk[]={P3(3,15),P3(3,9),P3(7,9),P3(12,4),P3(12,20),P3(7,15)};
        dl->AddConvexPolyFilled(spk,6,col);
        // X 叉号（喇叭右侧）
        float tk=s*0.11f;
        dl->AddLine(P3(15,8),P3(20,16),col,tk);
        dl->AddLine(P3(15,16),P3(20,8),col,tk);
        break;
    }
    }
    return p;
}

// 进度条 — seek期间和seek后几帧都显示seekTarget，防闪烁
static bool seekBar(const char* id, ImVec2 sz, double pos, double dur, int a, double* outSeek) {
    ImGuiWindow* w=ImGui::GetCurrentWindow();
    if(w->SkipItems) return false;
    ImGuiID gid=w->GetID(id);
    ImVec2 p=w->DC.CursorPos;
    ImRect bb({p.x,p.y-6},{p.x+sz.x,p.y+sz.y+6});
    ImGui::ItemSize(sz,0);
    if(!ImGui::ItemAdd(bb,gid)) return false;
    bool hov,held;
    ImGui::ButtonBehavior(bb,gid,&hov,&held);
    ImDrawList* dl=w->DrawList;
    float ratio=(dur>0)?(float)(pos/dur):0; ratio=std::clamp(ratio,0.0f,1.0f);
    dl->AddRectFilled({p.x,p.y},{p.x+sz.x,p.y+sz.y},IM_COL32(60,60,70,a),sz.y*0.5f);
    if(ratio>0) dl->AddRectFilled({p.x,p.y},{p.x+sz.x*ratio,p.y+sz.y},IM_COL32(180,180,190,a),sz.y*0.5f);
    if(hov){float mx=ImGui::GetIO().MousePos.x;float hr=std::clamp((mx-p.x)/sz.x,0.0f,1.0f);
        dl->AddRectFilled({p.x+sz.x*hr-1,p.y-3},{p.x+sz.x*hr+1,p.y+sz.y+3},IM_COL32(255,255,255,a*60/255));}
    float kx=p.x+sz.x*ratio,kr=(hov||held)?sz.y*1.8f:sz.y*1.3f;
    dl->AddCircleFilled({kx,p.y+sz.y*0.5f},kr,IM_COL32(230,230,235,a));
    if(hov&&held&&dur>0&&outSeek){
        float mx=ImGui::GetIO().MousePos.x;
        *outSeek=std::clamp((mx-p.x)/sz.x,0.0f,1.0f)*dur;
        return true;
    }
    return false;
}

// 三角形音量条
static bool volTri(const char* id, ImVec2 sz, int vol, int a, int* outVol) {
    ImGuiWindow* w=ImGui::GetCurrentWindow();
    if(w->SkipItems) return false;
    ImGuiID gid=w->GetID(id);
    ImVec2 p=w->DC.CursorPos;
    ImRect bb(p,{p.x+sz.x,p.y+sz.y});
    ImGui::ItemSize(sz,0);
    if(!ImGui::ItemAdd(bb,gid)) return false;
    bool hov,held;
    ImGui::ButtonBehavior(bb,gid,&hov,&held);
    ImDrawList* dl=w->DrawList;
    float ratio=vol/100.0f;
    float topY=p.y+5;  // 上减3像素
    float btm=p.y+sz.y-4;  // 下减3像素
    // 背景
    dl->AddTriangleFilled({p.x+1,btm},{p.x+sz.x-1,topY},{p.x+sz.x-1,btm},IM_COL32(60,60,70,a));
    // 填充
    float fx=p.x+1+(sz.x-2)*ratio;
    float fillTopY=btm-(btm-topY)*ratio;
    if(ratio>0.01f)
        dl->AddTriangleFilled({p.x+1,btm},{fx,fillTopY},{fx,btm},IM_COL32(180,180,190,a));
    // 只在鼠标按住(held)时才调节
    if(held){
        float mx=ImGui::GetIO().MousePos.x;
        float nr=std::clamp((mx-p.x-1)/(sz.x-2),0.0f,1.0f);
        int nv=(int)(nr*100);
        if(nv!=vol&&outVol){*outVol=nv;return true;}
    }
    return false;
}

void videoControlPanelRect(float&ox,float&oy,float&ow,float&oh){ox=s_pX;oy=s_pY;ow=s_pW;oh=s_pH;}
bool videoControlPanelVisible(){return s_alpha>0.01f;}

static void toggleFS(){
    auto& v=g_viewer;
    v.videoFullscreen=!v.videoFullscreen;
    if(v.videoFullscreen){
        v.savedScale=v.scale;v.savedOffsetX=v.offsetX;v.savedOffsetY=v.offsetY;
        v.scale=1.0f;v.offsetX=0;v.offsetY=0;
        if(v.currentNaturalW>0&&v.currentNaturalH>0){
            float r=std::min(v.screenW/v.currentNaturalW,v.screenH/v.currentNaturalH);
            v.baseW=(float)v.currentNaturalW*r;v.baseH=(float)v.currentNaturalH*r;
        }
    }else{
        v.scale=v.savedScale;v.offsetX=v.savedOffsetX;v.offsetY=v.savedOffsetY;
        v.calcBaseSize(v.currentNaturalW,v.currentNaturalH);
    }
    v.targetScale=v.scale;v.needsUpdate=true;
}

bool renderVideoControlPanel() {
    auto& v=g_viewer;
    bool isMedia=(v.isVideo||v.isAnimatedGif)&&v.videoPlayer;
    if(!isMedia){s_alpha=0;s_loopApplied=false;return false;}
    // 注：s_anyPopupPrev 不在这里重置，因为需要保证 Begin/End 执行来关闭弹出框

    // 首次加载视频时应用默认循环模式（文件循环）
    if(!s_loopApplied){
        v.videoPlayer->setLoop(s_loopMode==1);
        s_loopApplied=true;
    }

    // 列表循环模式：视频结束时自动跳到下一个视频（跳过图片）
    if(s_loopMode==2){
        double dur=v.videoPlayer->duration();
        double pos=v.videoPlayer->position();
        if(dur>0 && pos>=dur-0.1 && !v.videoPlayer->isPaused()){
            dbgPrint("[面板] 列表循环：视频结束，跳到下一个视频\n");
            // 找下一个视频文件（跳过图片）
            int n=(int)v.images.size();
            int curIdx=v.images.currentIndex();
            for(int i=1;i<=n;i++){
                int ni=((curIdx+i)%n+n)%n;
                if(ImageList::isVideoFile(v.images.entry(ni).path)){
                    showImage(ni);
                    break;
                }
            }
        }
    }
    // 不循环模式：视频结束时暂停在最后一帧
    if(s_loopMode==0){
        double dur=v.videoPlayer->duration();
        double pos=v.videoPlayer->position();
        if(dur>0 && pos>=dur-0.1 && !v.videoPlayer->isPaused()){
            v.videoPlayer->setPaused(true);
        }
    }

    // 计算面板位置（视频底部）
    float dispW=v.baseW*v.scale, dispH=v.baseH*v.scale;
    float imgCX=v.screenW*0.5f+v.offsetX, imgCY=v.screenH*0.5f+v.offsetY;
    float panelX=imgCX-dispW*0.5f, panelW=dispW;
    float panelY=imgCY+dispH*0.5f;
    float panelH=(float)g_config.videoPanelHeight;

    if(panelY+panelH>v.screenH) panelY=v.screenH-panelH;
    if(panelY<0) panelY=0;
    if(panelX<0){panelW+=panelX;panelX=0;}
    if(panelX+panelW>v.screenW) panelW=v.screenW-panelX;
    if(panelW<100) panelW=100;

    s_pX=panelX; s_pY=panelY; s_pW=panelW; s_pH=panelH;

    float mx=(float)v.lastMouseX, my=(float)v.lastMouseY;
    float trigTop=panelY-panelH*0.8f;
    bool mouseInTrig=(mx>=panelX&&mx<=panelX+panelW&&my>=trigTop&&my<=panelY+panelH);

    if(std::abs(mx-s_lastMX)>1||std::abs(my-s_lastMY)>1) s_lastMoveT=v.currentTime;
    s_lastMX=mx; s_lastMY=my;

    bool shouldShow=mouseInTrig&&(v.currentTime-s_lastMoveT<3.0);
    float tgt=shouldShow?1.0f:0.0f, spd=shouldShow?8.0f:4.0f;
    s_alpha+=(tgt-s_alpha)*std::min(1.0f,spd*ImGui::GetIO().DeltaTime);
    if(s_alpha<0.001f)s_alpha=0; if(s_alpha>0.999f)s_alpha=1;
    // 弹出框状态：跟踪上一帧所有弹出框（速度/字幕/音轨），用于Begin前决定窗口是否需要交互
    static bool s_anyPopupPrev=false;

    float alpha=s_alpha;
    int a=(int)(255*alpha);

    // alpha≈0且无弹出框时，用NoMouseInputs让鼠标穿透——窗口保持在正确位置不移动，
    // 避免位置变化导致ImGui内部hover检测滞后，z-order丢失
    bool invisible = (s_alpha < 0.01f) && !s_anyPopupPrev;

    // ════════════════════════════════════════════════════
    // 使用独立ImGui窗口绘制面板（避免与##icc的InvisibleButton冲突）
    // 窗口始终保持在正确位置，invisible时仅添加NoMouseInputs标志
    // ════════════════════════════════════════════════════
    ImGui::SetNextWindowPos({panelX, panelY});
    ImGui::SetNextWindowSize({panelW, panelH});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0, 0});

    ImGuiWindowFlags panelFlags=
        ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|
        ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar|
        ImGuiWindowFlags_NoScrollWithMouse|ImGuiWindowFlags_NoCollapse|
        ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoFocusOnAppearing|
        ImGuiWindowFlags_NoBackground;
    if(invisible) panelFlags|=ImGuiWindowFlags_NoMouseInputs;

    ImGui::Begin("##vpanel", nullptr, panelFlags);

    if(invisible){
        ImGui::End();
        ImGui::PopStyleVar(4);
        return false;
    }

    // Begin之后检测所有弹出框实际状态（更新用于下一帧的判断）
    bool spdPop=ImGui::IsPopupOpen("##vspdpop");
    bool subPop=ImGui::IsPopupOpen("##vsubpop");
    bool aidPop=ImGui::IsPopupOpen("##vaidpop");
    s_anyPopupPrev=spdPop||subPop||aidPop;

    if(s_anyPopupPrev){
        s_alpha=1.0f;
        s_lastMoveT=v.currentTime;
        a=255; alpha=1.0f;
    }

    ImDrawList* dl=ImGui::GetWindowDrawList();

    // 背景
    dl->AddRectFilled({panelX,panelY},{panelX+panelW,panelY+panelH},IM_COL32(10,10,15,(int)(220*alpha)));
    dl->AddLine({panelX,panelY},{panelX+panelW,panelY},IM_COL32(80,80,90,(int)(120*alpha)),1.0f);

    // ── 进度条 ──
    float progY=panelY+3, progH=3, progPad=8;
    float progW=panelW-progPad*2;

    // 修复闪烁：seek后保持显示seekTarget直到position()追上
    double dur=v.videoPlayer->duration();
    double realPos=v.videoPlayer->position();
    double curPos;
    if(s_seeking){
        curPos=s_seekTarget;
    } else if(s_seekHoldFrames>0){
        // seek完成后保持几帧，等mpv的position()追上
        curPos=s_seekTarget;
        s_seekHoldFrames--;
        // 如果mpv的position已经接近target，提前结束保持
        if(std::abs(realPos-s_seekTarget)<0.5) s_seekHoldFrames=0;
    } else {
        curPos=realPos;
    }

    ImGui::SetCursorScreenPos({panelX+progPad,progY});
    double seekVal=-1;
    if(seekBar("##sk",{progW,progH},curPos,dur,a,&seekVal)){
        s_seeking=true; s_seekTarget=seekVal;
    }
    if(s_seeking&&!ImGui::IsMouseDown(ImGuiMouseButton_Left)){
        v.videoPlayer->seek(s_seekTarget);
        s_seeking=false;
        s_seekHoldFrames=10; // 保持10帧
        v.needsUpdate=true;
    }

    // ── 按钮行 ──
    float btnY=progY+progH+2;
    float availH=panelH-(progH+5);
    float btnS=availH;
    if(btnS<10) btnS=10;

    // 自适应缩小：总宽度需求约 10.2*btnS + 240(时间+速度+音量+静音+间距)
    float minBtnS = (panelW - 240) / 10.2f;
    if(minBtnS < btnS) btnS = minBtnS;
    if(btnS < 8) btnS = 8;

    float gap=2;
    float curX=panelX+6;
    bool paused=v.videoPlayer->isPaused();

    #define DO_BTN(nm,icon,act) { ImGui::SetCursorScreenPos({curX,btnY}); \
        if(iconBtn(nm,icon,{btnS,btnS},a)){act;v.needsUpdate=true;} curX+=btnS+gap; }

    DO_BTN("##vp",IC_Prev,showImageSkipSmall(-1))
    DO_BTN("##vr",IC_RW,v.videoPlayer->seekRelative(-5.0))
    DO_BTN("##vfb",IC_FB,v.videoPlayer->frameStep(false))
    // 播放/暂停
    {float pbS=btnS*1.15f; ImGui::SetCursorScreenPos({curX,btnY-(pbS-btnS)*0.5f});
     if(iconBtn("##vpl",paused?IC_Play:IC_Pause,{pbS,pbS},a,paused)){v.videoPlayer->togglePause();v.needsUpdate=true;}
     curX+=pbS+gap;}
    DO_BTN("##vfd",IC_FD,v.videoPlayer->frameStep(true))
    DO_BTN("##vff",IC_FF,v.videoPlayer->seekRelative(5.0))
    DO_BTN("##vn",IC_Next,showImageSkipSmall(1))
    curX+=6;

    // ── 时间（用ImFont + 指定size正确缩放渲染）──
    {char t1[16],t2[16],tf[48]; fmtTime(curPos,t1,sizeof(t1)); fmtTime(dur,t2,sizeof(t2));
     snprintf(tf,sizeof(tf),"%s/%s",t1,t2);
     ImFont* font=ImGui::GetFont();
     float fs=ImGui::GetFontSize()*0.85f;
     ImVec2 ts=font->CalcTextSizeA(fs,FLT_MAX,0.0f,tf);
     float centerY=btnY+btnS*0.5f;
     dl->AddText(font,fs,{curX,centerY-ts.y*0.5f},IM_COL32(190,190,200,a),tf);
     curX+=ts.x+8;}

    // ── 速度（弹出菜单选择式，向上弹出）──
    {static const double sp[]={0.25,0.5,0.75,1.0,1.25,1.5,2.0,3.0,4.0};
     static const char* sl[]={"0.25x","0.50x","0.75x","1.00x","1.25x","1.50x","2.00x","3.00x","4.00x"};
     double cur=v.videoPlayer->speed(); int si=3;
     for(int i=0;i<9;i++)if(std::abs(cur-sp[i])<0.01){si=i;break;}
     ImFont* font=ImGui::GetFont();
     float fs=ImGui::GetFontSize()*0.75f;
     ImVec2 maxSz=font->CalcTextSizeA(fs,FLT_MAX,0.0f,"0.25x");
     ImVec2 ssz=font->CalcTextSizeA(fs,FLT_MAX,0.0f,sl[si]);
     float btnW=maxSz.x+16;

     ImGuiID sgid=ImGui::GetID("##vspd");
     ImRect sbb({curX,btnY},{curX+btnW,btnY+btnS});
     ImGui::ItemSize({btnW,btnS},0);
     if(ImGui::ItemAdd(sbb,sgid)){
         bool shov,sheld; bool spressed=ImGui::ButtonBehavior(sbb,sgid,&shov,&sheld);
         ImU32 sbg=spressed?cAct(a):(shov?cHov(a):0);
         if(sbg) dl->AddRectFilled(sbb.Min,sbb.Max,sbg,3.0f);
         float tx=curX+(btnW-ssz.x)*0.5f;
         float centerY=btnY+btnS*0.5f;
         dl->AddText(font,fs,{tx,centerY-ssz.y*0.5f},
                     IM_COL32(190,190,200,a), sl[si]);
         if(spressed){
             ImGui::OpenPopup("##vspdpop");
         }
     }
     // 弹出菜单：贴着按钮顶部向上弹出，上大下小排序
     {float itemH=btnS; // 每项高度与按钮一致
      float popH=itemH*9; // 9个选项
      ImGui::SetNextWindowPos({curX, btnY-popH});
      ImGui::SetNextWindowSize({btnW, popH});
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{0,0});
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
      ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0);
      ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,0);
      ImGui::PushStyleColor(ImGuiCol_PopupBg,IM_COL32(10,10,15,(int)(220*alpha)));
      if(ImGui::BeginPopup("##vspdpop",ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|
           ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar)){
          for(int i=8;i>=0;i--){ // 上大下小：4.00x在最上
              bool isCur=(i==si);
              // 计算每项的位置和大小
              ImVec2 ipos=ImGui::GetCursorScreenPos();
              ImRect ibb(ipos,{ipos.x+btnW,ipos.y+itemH});
              ImGuiID iid=ImGui::GetID(sl[i]);
              ImGui::ItemSize({btnW,itemH},0);
              if(ImGui::ItemAdd(ibb,iid)){
                  bool ihov,iheld; bool iclicked=ImGui::ButtonBehavior(ibb,iid,&ihov,&iheld);
                  ImU32 ibg=iclicked?cAct(a):(ihov?cHov(a):0);
                  ImDrawList* idl=ImGui::GetWindowDrawList();
                  if(ibg) idl->AddRectFilled(ibb.Min,ibb.Max,ibg);
                  // 文字居中，颜色与按钮一致
                  ImVec2 itsz=font->CalcTextSizeA(fs,FLT_MAX,0.0f,sl[i]);
                  float itx=ibb.Min.x+(btnW-itsz.x)*0.5f;
                  float icy=ibb.Min.y+itemH*0.5f;
                  ImU32 icol=isCur?IM_COL32(255,255,255,a):IM_COL32(190,190,200,a);
                  idl->AddText(font,fs,{itx,icy-itsz.y*0.5f},icol,sl[i]);
                  if(iclicked){v.videoPlayer->setSpeed(sp[i]);v.needsUpdate=true;
                      ImGui::CloseCurrentPopup();}
              }
          }
          ImGui::EndPopup();
      }
      ImGui::PopStyleColor();
      ImGui::PopStyleVar(4);}
     curX+=btnW+gap;}

    // ── 循环按钮（三态：不循环/文件循环/列表循环）──
    {IC loopIc; const char* loopTip;
     switch(s_loopMode){
         default: case 0: loopIc=IC_LoopNone; loopTip="不循环"; break;
         case 1: loopIc=IC_LoopFile; loopTip="文件循环"; break;
         case 2: loopIc=IC_LoopList; loopTip="列表循环"; break;
     }
     ImGui::SetCursorScreenPos({curX,btnY});
     if(iconBtn("##vlp",loopIc,{btnS,btnS},a,(s_loopMode>0))){
         s_loopMode=(s_loopMode+1)%3;
         dbgPrint("[面板] 循环模式切换 -> %d (%s)\n", s_loopMode,
                  s_loopMode==0?"不循环":(s_loopMode==1?"文件循环":"列表循环"));
         // 应用到mpv
         if(s_loopMode==1) v.videoPlayer->setLoop(true);   // 文件循环
         else v.videoPlayer->setLoop(false);                 // 不循环/列表循环 都不设loop-file
         v.needsUpdate=true;
     }
     curX+=btnS+gap;}

    // ── 计算右侧区域宽度（提前算好，供中间区域判断可用空间）──
    float volW=std::min(50.0f, std::max(30.0f, panelW*0.08f));
    float rightUsed = btnS+gap + volW+gap + btnS+6;

    // ── 中间区域：文件名 + 字幕/音轨按钮（空间不够则隐藏）──
    {
     float midAvail = (panelX+panelW-6-rightUsed) - curX;
     
     // 获取轨道信息
     auto tracks = v.videoPlayer->getTracks();
     int subCount=0, audioCount=0;
     for(auto& t: tracks){
         if(strcmp(t.type,"sub")==0) subCount++;
         else if(strcmp(t.type,"audio")==0) audioCount++;
     }
     
     ImFont* font=ImGui::GetFont();
     float fs2=ImGui::GetFontSize()*0.7f;
     ImU32 txtCol=IM_COL32(160,160,170,a);
     
     // 字幕按钮（仅有多个字幕轨时显示）
     if(subCount>0 && midAvail>btnS*2){
         int curSid=v.videoPlayer->getSid();
         const char* subLabel = curSid>0 ? "SUB" : "无字幕";
         ImVec2 tsz=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,subLabel);
         float bw2=tsz.x+10;
         if(midAvail>bw2+btnS*2){
             ImGuiID sgid2=ImGui::GetID("##vsub");
             ImRect sbb2({curX,btnY},{curX+bw2,btnY+btnS});
             ImGui::ItemSize({bw2,btnS},0);
             if(ImGui::ItemAdd(sbb2,sgid2)){
                 bool sh2,he2; bool pr2=ImGui::ButtonBehavior(sbb2,sgid2,&sh2,&he2);
                 ImU32 bg2=pr2?cAct(a):(sh2?cHov(a):0);
                 if(bg2) dl->AddRectFilled(sbb2.Min,sbb2.Max,bg2,3.0f);
                 dl->AddText(font,fs2,{curX+5,btnY+btnS*0.5f-tsz.y*0.5f},txtCol,subLabel);
                 if(pr2) ImGui::OpenPopup("##vsubpop");
             }
             float itemH2=btnS;
             float popH2=itemH2*(subCount+1);
             ImGui::SetNextWindowPos({curX,btnY-popH2});
             ImGui::SetNextWindowSize({bw2+20,popH2});
             ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{0,0});
             ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
             ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0);
             ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,0);
             ImGui::PushStyleColor(ImGuiCol_PopupBg,IM_COL32(10,10,15,(int)(220*alpha)));
             if(ImGui::BeginPopup("##vsubpop",ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar)){
                 // "关闭字幕"选项
                 {ImVec2 ip2=ImGui::GetCursorScreenPos();
                  ImRect ib2(ip2,{ip2.x+bw2+20,ip2.y+itemH2});
                  ImGuiID iid2=ImGui::GetID("suboff");
                  ImGui::ItemSize({bw2+20,itemH2},0);
                  if(ImGui::ItemAdd(ib2,iid2)){
                      bool h2a,h2b; bool c2=ImGui::ButtonBehavior(ib2,iid2,&h2a,&h2b);
                      ImU32 b2g=c2?cAct(a):(h2a?cHov(a):0);
                      auto* i2dl=ImGui::GetWindowDrawList();
                      if(b2g) i2dl->AddRectFilled(ib2.Min,ib2.Max,b2g);
                      const char* offTxt="关闭字幕";
                      ImVec2 o2s=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,offTxt);
                      i2dl->AddText(font,fs2,{ib2.Min.x+(bw2+20-o2s.x)*0.5f,ib2.Min.y+itemH2*0.5f-o2s.y*0.5f},
                          curSid<=0?IM_COL32(255,255,255,a):txtCol,offTxt);
                      if(c2){v.videoPlayer->setSid(0);v.needsUpdate=true;ImGui::CloseCurrentPopup();}
                  }}
                 // 字幕轨列表
                 for(auto& t: tracks){
                     if(strcmp(t.type,"sub")!=0) continue;
                     ImVec2 ip2=ImGui::GetCursorScreenPos();
                     ImRect ib2(ip2,{ip2.x+bw2+20,ip2.y+itemH2});
                     ImGuiID iid2=ImGui::GetID(t.title[0]?t.title:(std::string("sub")+std::to_string(t.id)).c_str());
                     ImGui::ItemSize({bw2+20,itemH2},0);
                     if(ImGui::ItemAdd(ib2,iid2)){
                         bool h2a,h2b; bool c2=ImGui::ButtonBehavior(ib2,iid2,&h2a,&h2b);
                         ImU32 b2g=c2?cAct(a):(h2a?cHov(a):0);
                         auto* i2dl=ImGui::GetWindowDrawList();
                         if(b2g) i2dl->AddRectFilled(ib2.Min,ib2.Max,b2g);
                         char label[80];
                         if(t.title[0]) snprintf(label,sizeof(label),"#%d %s",t.id,t.title);
                         else if(t.lang[0]) snprintf(label,sizeof(label),"#%d [%s]",t.id,t.lang);
                         else snprintf(label,sizeof(label),"#%d",t.id);
                         ImVec2 l2s=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,label);
                         i2dl->AddText(font,fs2,{ib2.Min.x+5,ib2.Min.y+itemH2*0.5f-l2s.y*0.5f},
                             t.selected?IM_COL32(255,255,255,a):txtCol,label);
                         if(c2){v.videoPlayer->setSid(t.id);v.needsUpdate=true;ImGui::CloseCurrentPopup();}
                     }
                 }
                 ImGui::EndPopup();
             }
             ImGui::PopStyleColor();
             ImGui::PopStyleVar(4);
             curX+=bw2+4; midAvail-=bw2+4;
         }
     }
     
     // 音轨按钮（仅有多个音轨时显示）
     if(audioCount>1 && midAvail>btnS*2){
         int curAid=v.videoPlayer->getAid();
         const char* audLabel = curAid>0 ? "AUDIO" : "音轨";
         ImVec2 tsz=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,audLabel);
         float bw2=tsz.x+10;
         if(midAvail>bw2){
             ImGuiID agid=ImGui::GetID("##vaid");
             ImRect abb2({curX,btnY},{curX+bw2,btnY+btnS});
             ImGui::ItemSize({bw2,btnS},0);
             if(ImGui::ItemAdd(abb2,agid)){
                 bool ah2,ah3; bool ap=ImGui::ButtonBehavior(abb2,agid,&ah2,&ah3);
                 ImU32 abg=ap?cAct(a):(ah2?cHov(a):0);
                 if(abg) dl->AddRectFilled(abb2.Min,abb2.Max,abg,3.0f);
                 dl->AddText(font,fs2,{curX+5,btnY+btnS*0.5f-tsz.y*0.5f},txtCol,audLabel);
                 if(ap) ImGui::OpenPopup("##vaidpop");
             }
             float itemH2=btnS;
             float popH2=itemH2*audioCount;
             ImGui::SetNextWindowPos({curX,btnY-popH2});
             ImGui::SetNextWindowSize({bw2+40,popH2});
             ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{0,0});
             ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
             ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0);
             ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,0);
             ImGui::PushStyleColor(ImGuiCol_PopupBg,IM_COL32(10,10,15,(int)(220*alpha)));
             if(ImGui::BeginPopup("##vaidpop",ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar)){
                 for(auto& t: tracks){
                     if(strcmp(t.type,"audio")!=0) continue;
                     ImVec2 ip2=ImGui::GetCursorScreenPos();
                     ImRect ib2(ip2,{ip2.x+bw2+40,ip2.y+itemH2});
                     ImGuiID iid2=ImGui::GetID((std::string("aid")+std::to_string(t.id)).c_str());
                     ImGui::ItemSize({bw2+40,itemH2},0);
                     if(ImGui::ItemAdd(ib2,iid2)){
                         bool h2a,h2b; bool c2=ImGui::ButtonBehavior(ib2,iid2,&h2a,&h2b);
                         ImU32 b2g=c2?cAct(a):(h2a?cHov(a):0);
                         auto* i2dl=ImGui::GetWindowDrawList();
                         if(b2g) i2dl->AddRectFilled(ib2.Min,ib2.Max,b2g);
                         char label[80];
                         if(t.title[0]) snprintf(label,sizeof(label),"#%d %s",t.id,t.title);
                         else if(t.lang[0]) snprintf(label,sizeof(label),"#%d [%s]",t.id,t.lang);
                         else snprintf(label,sizeof(label),"#%d",t.id);
                         ImVec2 l2s=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,label);
                         i2dl->AddText(font,fs2,{ib2.Min.x+5,ib2.Min.y+itemH2*0.5f-l2s.y*0.5f},
                             t.selected?IM_COL32(255,255,255,a):txtCol,label);
                         if(c2){v.videoPlayer->setAid(t.id);v.needsUpdate=true;ImGui::CloseCurrentPopup();}
                     }
                 }
                 ImGui::EndPopup();
             }
             ImGui::PopStyleColor();
             ImGui::PopStyleVar(4);
             curX+=bw2+4; midAvail-=bw2+4;
         }
     }
     
     // 文件名（剩余空间显示）
     if(midAvail>40){
         // 取文件名
         const char* fname=v.currentSource.c_str();
         const char* slash=strrchr(fname,'/');
         const char* bslash=strrchr(fname,'\\');
         if(bslash>slash) slash=bslash;
         if(slash) fname=slash+1;
         ImVec2 tsz=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,fname);
         float maxW=midAvail-4;
         // 截断显示
         char disp[128];
         if(tsz.x<=maxW){
             strncpy(disp,fname,sizeof(disp)-1); disp[sizeof(disp)-1]=0;
         } else {
             // 截断+省略号
             int len=(int)strlen(fname);
             float ellW=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,"...").x;
             float avail=maxW-ellW;
             int cut=0;
             for(int i=1;i<=len;i++){
                 char tmp[128]; strncpy(tmp,fname,i); tmp[i]=0;
                 if(font->CalcTextSizeA(fs2,FLT_MAX,0.0f,tmp).x>avail){cut=i-1;break;}
                 cut=i;
             }
             snprintf(disp,sizeof(disp),"%.*s...",cut,fname);
         }
         ImVec2 dsz=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,disp);
         dl->AddText(font,fs2,{curX+2,btnY+btnS*0.5f-dsz.y*0.5f},IM_COL32(140,140,150,a),disp);
     }
    }

    // ── 右侧：静音按钮 + 音量三角形 + 全屏 ──
    float rX=panelX+panelW-6;
    // 全屏
    rX-=btnS;
    ImGui::SetCursorScreenPos({rX,btnY});
    if(iconBtn("##vfs",IC_FS,{btnS,btnS},a,v.videoFullscreen)) toggleFS();
    rX-=gap;
    // 音量三角形
    rX-=volW;
    ImGui::SetCursorScreenPos({rX,btnY});
    {int newVol=-1;
     volTri("##vt",{volW,btnS},v.videoVolume,a,&newVol);
     if(newVol>=0){v.videoVolume=newVol;v.videoPlayer->setVolume(newVol);v.needsUpdate=true;}}
    rX-=gap;
    // 静音按钮（音量三角形左边，静音时显示X图标）
    rX-=btnS;
    ImGui::SetCursorScreenPos({rX,btnY});
    if(iconBtn("##vmute",(v.videoVolume==0)?IC_Mute:IC_Volume,{btnS,btnS},a,(v.videoVolume==0))) {
        if(v.videoVolume>0){v.videoVolume=0;v.videoPlayer->setVolume(0);}
        else{v.videoVolume=50;v.videoPlayer->setVolume(50);}
        v.needsUpdate=true;
    }

    ImGui::End();
    ImGui::PopStyleVar(4);

    // 保持刷新
    if(mouseInTrig){v.needsUpdate=true;s_lastMoveT=v.currentTime;}

    return true;
}
