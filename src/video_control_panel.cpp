// ============================================================================
// fcc — 视频播放控制面板 (ImGui)
// 独立ImGui窗口，定位在视频底部，避免与InvisibleButton冲突
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS
#include "video_control_panel.h"
#include "viewer.h"
#include "config.h"
#include "media_api.h"
#include "image_ops.h"
#include "image_list.h"
#include "platform_win32.h"
#include "input_handler.h" // applyResidentMode
#include "log.h"
#include "i18n.h"
#include "corner_about.h"   // #15559 「风吹吹+版本」式样/悬浮特效与图片左下角同源
#include "fcc_version.h"
#include "photo_editor/editor.h"   // editorPreviewPlayer(预览模式动画控制)
#include "fcp_anim_player.h"       // fcp动画播放控制
#include "svg_anim.h"              // (#3085 F11) 矢量帧动画统一链时钟(面板VecFrame路由)
#include "gif_player.h"            // GIF动画播放控制
#include "webp_player.h"           // WebP动画播放控制
#include "cursor_player.h"         // ANI动画播放控制
#include "webm_player.h"           // WebM(AV1)动画播放控制
#include "fbx_player.h"           // FBX 骨骼动画播放控制
#include "ui_theme.h"             // 媒体面板主题色
#include "settings_ui.h"          // openSettingsToAbout: 面板应用名+版本点击入口
#include "ui_slider.h"            // 统一滑条控件(#2679): 微调步进=10幂 + 数值归整到步进倍数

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

// ============================================================================
// 内置动画播放器统一控制适配器 —
// FcpAnimPlayer/GifPlayer/WebpPlayer/CursorPlayer 提供同名控制接口
// (setPaused/isPaused/setSpeed/getSpeed/setLoop/isLooped/duration/position/
//  seek/stepFrame), 轻量结构体switch分发(无虚表开销, 面板每帧一次判定)
// (#3085 F11) VecFrame = .fcc 矢量帧动画统一链(位图播放器被旁路): 控件路由到
// svganim 文档时钟(同一求值源, 只换渲染源不改控件契约); 时长/帧时刻由统一链
// 装载时 registerFrameAnim 登记。
// ============================================================================
static int s_vecFrameCtlTag = 0;   // VecFrame 无播放器对象(状态在 svganim), 非空标记

struct AnimCtl {
    enum Kind { None = 0, Fcp, Gif, Webp, Cursor, Webm, Fbx, VecFrame } kind = None;
    void* p = nullptr;
    bool valid() const { return kind != None && p != nullptr; }

    void setPaused(bool x) {
        switch (kind) {
        case Fcp:    static_cast<FcpAnimPlayer*>(p)->setPaused(x); break;
        case Gif:    static_cast<GifPlayer*>(p)->setPaused(x); break;
        case Webp:   static_cast<WebpPlayer*>(p)->setPaused(x); break;
        case Cursor: static_cast<CursorPlayer*>(p)->setPaused(x); break;
        case Webm:   static_cast<WebmPlayer*>(p)->setPaused(x); break;
        case Fbx:    static_cast<FbxPlayer*>(p)->setPaused(x); break;
        case VecFrame: svganim::setPaused(x); break;
        default: break;
        }
    }
    bool isPaused() const {
        switch (kind) {
        case Fcp:    return static_cast<FcpAnimPlayer*>(p)->isPaused();
        case Gif:    return static_cast<GifPlayer*>(p)->isPaused();
        case Webp:    return static_cast<WebpPlayer*>(p)->isPaused();
        case Cursor: return static_cast<CursorPlayer*>(p)->isPaused();
        case Webm:    return static_cast<WebmPlayer*>(p)->isPaused();
        case Fbx:    return static_cast<FbxPlayer*>(p)->isPaused();
        case VecFrame: return svganim::paused();
        default: return false;
        }
    }
    void setSpeed(double s) {
        switch (kind) {
        case Fcp:    static_cast<FcpAnimPlayer*>(p)->setSpeed(s); break;
        case Gif:    static_cast<GifPlayer*>(p)->setSpeed(s); break;
        case Webp:   static_cast<WebpPlayer*>(p)->setSpeed(s); break;
        case Cursor: static_cast<CursorPlayer*>(p)->setSpeed(s); break;
        case Webm:   static_cast<WebmPlayer*>(p)->setSpeed(s); break;
        case Fbx:    static_cast<FbxPlayer*>(p)->setSpeed(s); break;
        case VecFrame: svganim::setSpeed(s); break;
        default: break;
        }
    }
    double getSpeed() const {
        switch (kind) {
        case Fcp:    return static_cast<FcpAnimPlayer*>(p)->getSpeed();
        case Gif:    return static_cast<GifPlayer*>(p)->getSpeed();
        case Webp:   return static_cast<WebpPlayer*>(p)->getSpeed();
        case Cursor: return static_cast<CursorPlayer*>(p)->getSpeed();
        case Webm:   return static_cast<WebmPlayer*>(p)->getSpeed();
        case Fbx:    return static_cast<FbxPlayer*>(p)->getSpeed();
        case VecFrame: return svganim::speed();
        default: return 1.0;
        }
    }
    void setLoop(bool on) {
        switch (kind) {
        case Fcp:    static_cast<FcpAnimPlayer*>(p)->setLoop(on); break;
        case Gif:    static_cast<GifPlayer*>(p)->setLoop(on); break;
        case Webp:   static_cast<WebpPlayer*>(p)->setLoop(on); break;
        case Cursor: static_cast<CursorPlayer*>(p)->setLoop(on); break;
        case Webm:   static_cast<WebmPlayer*>(p)->setLoop(on); break;
        case Fbx:    static_cast<FbxPlayer*>(p)->setLoop(on); break;
        case VecFrame: break;   // 循环=轨道 repeatCount 固有(帧动画恒循环)
        default: break;
        }
    }
    bool isLooped() const {
        switch (kind) {
        case Fcp:    return static_cast<FcpAnimPlayer*>(p)->isLooped();
        case Gif:    return static_cast<GifPlayer*>(p)->isLooped();
        case Webp:   return static_cast<WebpPlayer*>(p)->isLooped();
        case Cursor: return static_cast<CursorPlayer*>(p)->isLooped();
        case Webm:   return static_cast<WebmPlayer*>(p)->isLooped();
        case Fbx:    return static_cast<FbxPlayer*>(p)->isLooped();
        case VecFrame: return true;
        default: return true;
        }
    }
    double duration() const {
        switch (kind) {
        case Fcp:    return static_cast<FcpAnimPlayer*>(p)->duration();
        case Gif:    return static_cast<GifPlayer*>(p)->duration();
        case Webp:   return static_cast<WebpPlayer*>(p)->duration();
        case Cursor: return static_cast<CursorPlayer*>(p)->duration();
        case Webm:   return static_cast<WebmPlayer*>(p)->duration();
        case Fbx:    return static_cast<FbxPlayer*>(p)->duration();
        case VecFrame: return svganim::frameAnimDuration();
        default: return 0;
        }
    }
    double position() const {
        switch (kind) {
        case Fcp:    return static_cast<FcpAnimPlayer*>(p)->position();
        case Gif:    return static_cast<GifPlayer*>(p)->position();
        case Webp:   return static_cast<WebpPlayer*>(p)->position();
        case Cursor: return static_cast<CursorPlayer*>(p)->position();
        case Webm:   return static_cast<WebmPlayer*>(p)->position();
        case Fbx:    return static_cast<FbxPlayer*>(p)->position();
        case VecFrame: {                       // 一轮内位置(文档时钟 mod 时长)
            const double D = svganim::frameAnimDuration();
            const double t = svganim::docTime();
            return D > 0.0 ? std::fmod(t, D) : t;
        }
        default: return 0;
        }
    }
    void seek(double t) {
        switch (kind) {
        case Fcp:    static_cast<FcpAnimPlayer*>(p)->seek(t); break;
        case Gif:    static_cast<GifPlayer*>(p)->seek(t); break;
        case Webp:   static_cast<WebpPlayer*>(p)->seek(t); break;
        case Cursor: static_cast<CursorPlayer*>(p)->seek(t); break;
        case Webm:   static_cast<WebmPlayer*>(p)->seek(t); break;
        case Fbx:    static_cast<FbxPlayer*>(p)->seek(t); break;
        case VecFrame: svganim::setDocTime(t); break;
        default: break;
        }
    }
    void stepFrame(int dir) {
        switch (kind) {
        case Fcp:    static_cast<FcpAnimPlayer*>(p)->stepFrame(dir); break;
        case Gif:    static_cast<GifPlayer*>(p)->stepFrame(dir); break;
        case Webp:   static_cast<WebpPlayer*>(p)->stepFrame(dir); break;
        case Cursor: static_cast<CursorPlayer*>(p)->stepFrame(dir); break;
        case Webm:   static_cast<WebmPlayer*>(p)->stepFrame(dir); break;
        case Fbx:    static_cast<FbxPlayer*>(p)->stepFrame(dir); break;
        case VecFrame: {                       // 按帧边界跳(帧时刻=统一链登记)
            const std::vector<double>& tk = svganim::frameAnimTimes();
            const double D = svganim::frameAnimDuration();
            if (tk.empty() || D <= 0.0) break;
            const double cur = std::fmod(svganim::docTime(), D);
            int idx = 0;
            for (size_t i = 0; i < tk.size(); i++)
                if (cur + 1e-4 >= tk[i]) idx = (int)i;
            int nx = idx + dir;
            if (nx < 0) nx = (int)tk.size() - 1;
            if (nx >= (int)tk.size()) nx = 0;
            svganim::setDocTime(tk[nx] + 0.001);
            break;
        }
        default: break;
        }
    }
};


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

// 弹出框矩形跟踪（用于输入拦截）
static float s_popupX=0, s_popupY=0, s_popupW=0, s_popupH=0;
static bool s_popupRectValid = false;

// 面板操作后自动进入速退关闭(驻留)
static void setPanelResident(ViewerState& v){
    if(!v.residentMode){
        applyResidentMode(true);
        v.showToast(_("速退模式: 关"));
    }
}

static void fmtTime(double sec, char* buf, int sz) {
    if (sec<0) sec=0;
    snprintf(buf, sz, "%d:%02d", (int)(sec/60), (int)sec%60);
}

static ImU32 cIc(int a){return mpIcon(a);}
static ImU32 cIcHi(int a){return mpIconHi(a);}
static ImU32 cHov(int a){return mpHov(a);}
static ImU32 cAct(int a){return mpAct(a);}

enum IC{IC_Play,IC_Pause,IC_Prev,IC_Next,IC_RW,IC_FF,IC_FB,IC_FD,
        IC_LoopNone,IC_LoopFile,IC_LoopList,IC_FS,IC_Volume,IC_Mute,IC_EQ};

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
        dl->AddQuadFilled(P(5,5),P(17.15f,5),P(17.15f,7),P(5,7),col);
        // 左凸出
        dl->AddQuadFilled(P(5,7),P(7,7),P(7,11),P(5,11),col);
        // 下箭头（指向左）：左尖 + 水平条 + 右凸出
        // 左尖三角
        dl->AddTriangleFilled(P(3,18),P(7,14),P(7,22),col);
        // 下水平条
        dl->AddQuadFilled(P(6.85f,17),P(19,17),P(19,19),P(6.85f,19),col);
        // 右凸出
        dl->AddQuadFilled(P(17,13),P(19,13),P(19,17),P(17,17),col);
        // repeat_one：中心短竖线
        if(ic==IC_LoopFile){
            float tk=s*0.085f;
            dl->AddLine(P(12,9),P(12,15),col,tk);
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
        float s2=s*1.44f;
        auto P3=[&](float sx,float sy)->ImVec2{
            return {cx+(sx-15.0f)/12.0f*s2, cy+(sy-12.0f)/12.0f*s2};
        };
        // 喇叭：2竖2斜直线组成对称梯形
        float tk=s2*0.11f;
        dl->AddLine(P3(8,10),P3(8,14),col,tk);      // 左竖
        dl->AddLine(P3(15,5),P3(15,19),col,tk);      // 右竖
        dl->AddLine(P3(8,10),P3(15,5),col,tk);       // 上斜
        dl->AddLine(P3(8,14),P3(15,19),col,tk);      // 下斜
        // 声波弧线1（小）
        int segs=6;
        for(int i=0;i<segs;i++){
            float a0=-0.5f+1.0f*i/segs, a1=-0.5f+1.0f*(i+1)/segs;
            float r=s2*0.42f;
            ImVec2 c=P3(14.5,12);
            dl->AddLine({c.x+cosf(a0)*r,c.y+sinf(a0)*r},
                        {c.x+cosf(a1)*r,c.y+sinf(a1)*r},col,s2*0.085f);
        }
        // 声波弧线2（大）
        for(int i=0;i<segs;i++){
            float a0=-0.5f+1.0f*i/segs, a1=-0.5f+1.0f*(i+1)/segs;
            float r=s2*0.75f;
            ImVec2 c=P3(14.5,12);
            dl->AddLine({c.x+cosf(a0)*r,c.y+sinf(a0)*r},
                        {c.x+cosf(a1)*r,c.y+sinf(a1)*r},col,s2*0.085f);
        }
        break;
    }
    case IC_Mute:{
        float s2=s*1.44f;
        auto P3=[&](float sx,float sy)->ImVec2{
            return {cx+(sx-15.0f)/12.0f*s2, cy+(sy-12.0f)/12.0f*s2};
        };
        float tk=s2*0.11f;
        // 喇叭：2竖2斜直线组成对称梯形
        dl->AddLine(P3(8,10),P3(8,14),col,tk);      // 左竖
        dl->AddLine(P3(15,5),P3(15,19),col,tk);      // 右竖
        dl->AddLine(P3(8,10),P3(15,5),col,tk);       // 上斜
        dl->AddLine(P3(8,14),P3(15,19),col,tk);      // 下斜
        // X 叉号
        dl->AddLine(P3(17,8),P3(22,16),col,tk);
        dl->AddLine(P3(17,16),P3(22,8),col,tk);
        break;
    }
    case IC_EQ:{
        // 均衡器图标：三个垂直滑块 + 底座线
        float s2=s*1.15f;
        float tk=s2*0.10f;
        // 底座线
        dl->AddLine({cx-s2*0.55f,cy+s2*0.55f},{cx+s2*0.55f,cy+s2*0.55f},col,tk);
        // 三个滑块（x间距, 各自的把手位置）
        float sliderXs[3]={-s2*0.35f, 0.0f, s2*0.35f};
        float sliderTops[3]={-s2*0.55f, -s2*0.55f, -s2*0.55f};
        float handlePos[3]={-s2*0.1f, -s2*0.3f, s2*0.2f}; // 三个滑块把手不同高度
        for(int i=0;i<3;i++){
            float sx=cx+sliderXs[i];
            // 竖线
            dl->AddLine({sx,cy+sliderTops[i]},{sx,cy+s2*0.55f},col,tk*0.7f);
            // 把手（小水平线）
            dl->AddLine({sx-s2*0.12f,cy+handlePos[i]},{sx+s2*0.12f,cy+handlePos[i]},col,tk);
        }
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
    dl->AddRectFilled({p.x,p.y},{p.x+sz.x,p.y+sz.y},mpTrack(a),sz.y*0.5f);
    if(ratio>0) dl->AddRectFilled({p.x,p.y},{p.x+sz.x*ratio,p.y+sz.y},mpTrackFill(a),sz.y*0.5f);
    if(hov){float mx=ImGui::GetIO().MousePos.x;float hr=std::clamp((mx-p.x)/sz.x,0.0f,1.0f);
        dl->AddRectFilled({p.x+sz.x*hr-1,p.y-3},{p.x+sz.x*hr+1,p.y+sz.y+3},mpTextHi(a*60/255));}
    float kx=p.x+sz.x*ratio,kr=(hov||held)?sz.y*1.8f:sz.y*1.3f;
    dl->AddCircleFilled({kx,p.y+sz.y*0.5f},kr,mpKnob(a));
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
    dl->AddTriangleFilled({p.x+1,btm},{p.x+sz.x-1,topY},{p.x+sz.x-1,btm},mpTrack(a));
    // 填充
    float fx=p.x+1+(sz.x-2)*ratio;
    float fillTopY=btm-(btm-topY)*ratio;
    if(ratio>0.01f)
        dl->AddTriangleFilled({p.x+1,btm},{fx,fillTopY},{fx,btm},mpTrackFill(a));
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
bool isMouseOnVideoPopup(float mx,float my){
    if(!s_popupRectValid) return false;
    return mx>=s_popupX && mx<=s_popupX+s_popupW &&
           my>=s_popupY && my<=s_popupY+s_popupH;
}

// ── (#2945) 媒体控制面板与预览条的显示层级 ──
// ImGui 绘制/鼠标优先级 = g.Windows 索引(靠后=上层)。预览条是插件顶层窗口
// (explorer.lua Begin "Filmstrip##explorer"), 与面板底部区域重叠: 全屏时由
// 底部悬停唤出的面板必须压过预览条, 否则被缩略图遮挡且夺不到鼠标点击。
// panelAbove=true → 面板在上层; 否则排在预览条下层。每帧显式设定,
// 退出全屏后不留「上层」残留。
//
// 窗口名查找: cb_ui_begin 把插件标题转译为「<译文>###explorer」(###后为
// 稳定ID, 显示部分随语言变化), 因此按 ID 后缀匹配而非全名。
static ImGuiWindow* findFilmstripWindow(){
    ImGuiContext* g = ImGui::GetCurrentContext();
    if(!g) return nullptr;
    static const char kSuffix[] = "###explorer";
    const size_t kSuffixLen = sizeof(kSuffix) - 1;
    for(ImGuiWindow* w : g->Windows){
        if(!w->Name) continue;
        size_t len = strlen(w->Name);
        if(len >= kSuffixLen && strcmp(w->Name + (len - kSuffixLen), kSuffix) == 0)
            return w->RootWindow;
    }
    return nullptr;
}

void mediaPanelLayerAgainstFilmstrip(bool panelAbove){
    ImGuiContext* g = ImGui::GetCurrentContext();
    if(!g || !g->CurrentWindow) return;
    ImGuiWindow* panel = g->CurrentWindow->RootWindow;
    ImGuiWindow* strip = findFilmstripWindow();
    if(!strip) return;   // 预览条窗口尚未创建(插件未跑) → 保持默认顺序
    static int s_prevAbove = -1;   // -1=未设定, 0=预览条下, 1=预览条上
    if((int)panelAbove != s_prevAbove){
        s_prevAbove = (int)panelAbove;
        dbgPrint("[层级] 媒体面板 %s (panel=%s idx=%d strip=%s idx=%d)\n",
                 panelAbove ? "置于预览条之上" : "置于预览条之下",
                 panel->Name, ImGui::FindWindowDisplayIndex(panel),
                 strip->Name, ImGui::FindWindowDisplayIndex(strip));
    }
    if(panelAbove) ImGui::BringWindowToDisplayBehind(strip, panel);
    else           ImGui::BringWindowToDisplayBehind(panel, strip);
}

void forceHideVideoControlPanel(){
    s_alpha=0;
    s_loopApplied=false;
    s_popupRectValid=false;
    // 泵阶段(mainThreadPump, ImGui帧外)调用时CurrentWindow=null,
    // IsPopupOpen会解引用空窗口 → 仅在ImGui帧内才关popup
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (g && g->CurrentWindow && ImGui::IsPopupOpen("##veqpop"))
        ImGui::CloseCurrentPopup();
}

static void toggleFS(){
    auto& v=g_viewer;
    v.videoFullscreen=!v.videoFullscreen;
    if(v.videoFullscreen){
        v.displayMode=1;
        v.savedScale=v.scale;v.savedOffsetX=v.offsetX;v.savedOffsetY=v.offsetY;
        v.scale=1.0f;v.offsetY=0;
        float fbw,fbh;
        v.computeFullscreenSize(fbw,fbh);
        if(fbw>0){
            v.baseW=fbw;v.baseH=fbh;
            float dispW=v.isRotated90()?fbh:fbw;
            v.offsetX=(dispW>=v.screenW*0.8f)?0:v.savedOffsetX;
        }
    }else{
        v.displayMode=0;
        v.scale=v.savedScale;v.offsetX=v.savedOffsetX;v.offsetY=v.savedOffsetY;
        v.calcBaseSize(v.currentNaturalW,v.currentNaturalH);
    }
    v.targetScale=v.scale;v.needsUpdate=true;
}

bool renderVideoControlPanel() {
    auto& v=g_viewer;
    // 动画fcp内嵌音频(fcpAudioActive+fcpAudioAnimMode)→视频面板控制
    // (媒体管线播的是fcp音频临时文件, 暂停/进度/音量/倍速均有效; 视频结束跳转不适用)
    bool fcpAudioCtx = v.fcpAudioActive && v.fcpAudioAnimMode;
    // 内置动画上下文 — 看图模式所有动画格式(GIF/WebP/ANI/FCP)
    // 或编辑器预览模式(previewPlayer)播放时, 面板接管动画控制
    // (播放/seek/倍率/循环/帧步进; 各播放器切图即unload, isLoaded即有效)
    AnimCtl anim;
    if (editor::isEditorActive()) {
        if (FcpAnimPlayer* pp = editor::editorPreviewPlayer()) {
            anim.kind = AnimCtl::Fcp; anim.p = pp;
        }
    } else if (v.fcpPlayer.isLoaded() && v.fcpPlayer.isAnimated()) {
        anim.kind = AnimCtl::Fcp; anim.p = &v.fcpPlayer;
    } else if (svganim::hasFrameAnim()) {   // (#3085 F11) .fcc 矢量帧动画统一链
        // 位图播放器被旁路(image_ops), 但控件契约不变: 暂停/倍速/进度/seek/
        // 帧步进均作用于统一链文档时钟(svganim docTime)
        anim.kind = AnimCtl::VecFrame; anim.p = &s_vecFrameCtlTag;
    } else if (v.gifPlayer.isLoaded() && v.gifPlayer.isAnimated()) {
        anim.kind = AnimCtl::Gif; anim.p = &v.gifPlayer;
    } else if (v.webpPlayer.isLoaded() && v.webpPlayer.isAnimated()) {
        anim.kind = AnimCtl::Webp; anim.p = &v.webpPlayer;
    } else if (v.cursorPlayer.isLoaded() && v.cursorPlayer.isAnimated()) {
        anim.kind = AnimCtl::Cursor; anim.p = &v.cursorPlayer;
    } else if (v.webmPlayer.isLoaded() && v.webmPlayer.isAnimated()) {
        anim.kind = AnimCtl::Webm; anim.p = &v.webmPlayer;   // WebM(AV1)动画
    
    } else if (v.fbxPlayer.isLoaded() && v.fbxPlayer.isAnimated()) {
        anim.kind = AnimCtl::Fbx; anim.p = &v.fbxPlayer;      // FBX骨骼动画
    }
    bool fcpAnimCtx = anim.valid();   // 任意内置动画上下文
    bool isMedia=((v.isVideo||v.isAnimatedGif)&&!v.isMusic&&media::available())
                 ||(fcpAudioCtx&&media::available())
                 ||(fcpAnimCtx);   // 动画本身可被面板控制(音频可选)
    if(!isMedia){s_alpha=0;s_loopApplied=false;s_popupRectValid=false;return false;}
    // 注：s_anyPopupPrev 不在这里重置，因为需要保证 Begin/End 执行来关闭弹出框
    // 重置弹出框跟踪（在渲染过程中重新设置）
    s_popupRectValid = false;

    // 文件切换时重新应用循环模式
    // fcp音频保持循环(setLoop(true)已由播放处置位, 面板循环模式不覆盖)
    // 内置动画上下文不碰媒体管线(动画自带循环控制)
    static std::string s_lastAppliedSource;
    std::string curSource = v.currentSource;
    if((!s_loopApplied || s_lastAppliedSource != curSource) && !fcpAudioCtx && !fcpAnimCtx){
        media::setLoop(s_loopMode==1);
        media::setAudioBalance(g_config.audioBalance);
        media::setEqualizer(EQ_BAND_FREQS, g_config.eqGains, EQ_BAND_COUNT);
        s_loopApplied=true;
        s_lastAppliedSource = curSource;
    }

    // 列表循环模式：视频结束时自动跳到下一个视频（跳过图片）
    // stop/删文件后 currentSource 已空或未加载：勿按残留 eof 同步 showImage
    // fcp动画音频(图片语义, 音频循环)不参与视频列表跳转
    // fcp动画上下文同样不参与(动画自带循环控制)
    static double s_lastSkipTime = -10.0;
    if(s_loopMode==2 && !fcpAudioCtx && !fcpAnimCtx && !v.currentSource.empty() && media::firstFrameReady()){
        double dur=media::duration();
        double pos=media::position();
        bool eof = media::eofReached();
        // 位置检测不要求 !isPaused：keep-open 会在末尾自动暂停，
        // 此时 isPaused=true，如果加 !isPaused 条件则永远检测不到末尾
        bool atEnd = eof || (dur>0 && pos>=dur-0.1);
        if(atEnd && !v.pendingVideoInit
           && (v.currentTime - s_lastSkipTime) > 0.5){
            s_lastSkipTime = v.currentTime;
            dbgPrint("[面板] 列表循环：视频结束(eof=%d)，跳到下一个视频\n", (int)media::eofReached());
            // 列表循环：清除当前文件的位置（末尾位置会导致切回时立即EOF）
            if(!v.currentSource.empty()){
                v.videoPositions.erase(v.currentSource);
            }
            // 找下一个视频文件（跳过图片）
            int n=(int)v.images.size();
            int curIdx=v.images.currentIndex();
            int nextVideoIdx = -1;
            for(int i=1;i<=n;i++){
                int ni=((curIdx+i)%n+n)%n;
                if(ImageList::isVideoFile(v.images.entry(ni).path)){
                    nextVideoIdx = ni;
                    break;
                }
            }
            if(nextVideoIdx >= 0){
                if(nextVideoIdx == curIdx){
                    // 列表中只有当前一个视频：seek 到开头重新播放
                    media::seek(0.0);
                    media::setPaused(false);
                    dbgPrint("[面板] 列表循环：只有一个视频，seek到开头\n");
                } else {
                    // 列表循环：清除目标文件的保存位置，从头播放
                    std::string targetPath = v.images.entry(nextVideoIdx).path.string();
                    v.videoPositions.erase(targetPath);
                    media::setLoop(false); // 防止 promote 时继承错误的 loop=true
                    showImage(nextVideoIdx);
                    s_loopApplied = false; // 强制下一帧重新 apply loop
                }
            }
        }
    }
    // 不循环模式：视频结束时暂停在最后一帧(fcp音频循环播不适用)
    if(s_loopMode==0 && !fcpAudioCtx && !fcpAnimCtx && !v.currentSource.empty() && media::firstFrameReady()){
        double dur=media::duration();
        double pos=media::position();
        bool atEnd = media::eofReached() || (dur>0 && pos>=dur-0.1);
        if(atEnd){
            media::setPaused(true);
        }
    }

    // 计算面板位置（视频底部）
    // 任意角度旋转（含非90°微调、旋转动画中）下视频实际显示为旋转矩形，
    // 用其屏幕 AABB 定位：面板贴 AABB 底部、宽度=AABB 宽度（与实际显示宽度一致）
    float aabbX, aabbY, aabbW, aabbH;
    v.displayQuadAABB(aabbX, aabbY, aabbW, aabbH);
    float panelX=aabbX, panelW=aabbW;
    float panelY=aabbY+aabbH;
    float panelH=(float)dpii(g_config.videoPanelHeight);

    if(panelY+panelH>v.screenH) panelY=v.screenH-panelH;
    if(panelY<0) panelY=0;
    if(panelX<0){panelW+=panelX;panelX=0;}
    if(panelX+panelW>v.screenW) panelW=v.screenW-panelX;
    // 无最小宽度限制：面板跟随视频宽度，极端窄时只剩电源按钮

    s_pX=panelX; s_pY=panelY; s_pW=panelW; s_pH=panelH;

    float mx=(float)v.lastMouseX, my=(float)v.lastMouseY;
    float trigTop=panelY-panelH*0.8f;
    bool mouseInTrig=(mx>=panelX&&mx<=panelX+panelW&&my>=trigTop&&my<=panelY+panelH);

    if(std::abs(mx-s_lastMX)>1||std::abs(my-s_lastMY)>1) s_lastMoveT=v.currentTime;
    s_lastMX=mx; s_lastMY=my;

    // 视频面板自动隐藏（可配置）：开启时鼠标悬停才显示，关闭时始终显示
    // 全屏模式、或图片区域底部抵达屏幕底部/下方（面板钳制到屏幕底遮挡画面）时
    // 始终自动隐藏，忽略配置；鼠标移到屏幕底部触发区唤出
    bool imgBottomAtScreen = (aabbY + aabbH) >= v.screenH - 0.5f;
    bool shouldShow;
    if (v.videoFullscreen || imgBottomAtScreen || g_config.videoPanelAutoHide) {
        shouldShow = mouseInTrig;
    } else {
        shouldShow = true; // 始终显示
    }
    // #15447(风主): 淡出太慢 → 隐藏改线性500ms完全消失(原指数spd=4→0.001需~1.7s)
    // 淡入保持指数趋近(τ=125ms快速浮出)
    if(shouldShow){
        s_alpha+=(1.0f-s_alpha)*std::min(1.0f,8.0f*ImGui::GetIO().DeltaTime);
        if(s_alpha>0.999f)s_alpha=1;
    }else{
        s_alpha-=ImGui::GetIO().DeltaTime/0.5f;
        if(s_alpha<0.001f)s_alpha=0;
    }
    // 弹出框状态：跟踪上一帧所有弹出框（速度/字幕/音轨），用于Begin前决定窗口是否需要交互
    static bool s_anyPopupPrev=false;

    float alpha=s_alpha;
    int a=(int)(255*alpha);

    // alpha≈0且无弹出框时，用NoMouseInputs让鼠标穿透——窗口保持在正确位置不移动，
    // 避免位置变化导致ImGui内部hover检测滞后，z-order丢失
    bool invisible = (s_alpha < 0.01f) && !s_anyPopupPrev;

    // ════════════════════════════════════════════════════
    // 使用独立ImGui窗口绘制面板（避免与##fcc的InvisibleButton冲突）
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

    // (#2945) 全屏或图片区域贴屏幕底部时，控制面板由底部悬停唤出 →
    // 显示在预览条缩略图上层; 其余情况(非全屏/常显面板)排在预览条下层。
    mediaPanelLayerAgainstFilmstrip((v.videoFullscreen || imgBottomAtScreen) && shouldShow);

    if(invisible){
        ImGui::End();
        ImGui::PopStyleVar(4);
        return false;
    }

    // Begin之后检测所有弹出框实际状态（更新用于下一帧的判断）
    bool spdPop=ImGui::IsPopupOpen("##vspdpop");
    bool subPop=ImGui::IsPopupOpen("##vsubpop");
    bool aidPop=ImGui::IsPopupOpen("##vaidpop");
    bool eqPop=ImGui::IsPopupOpen("##veqpop");
    s_anyPopupPrev=spdPop||subPop||aidPop||eqPop;

    if(s_anyPopupPrev){
        s_alpha=1.0f;
        s_lastMoveT=v.currentTime;
        a=255; alpha=1.0f;
    }

    ImDrawList* dl=ImGui::GetWindowDrawList();

    // 背景
    dl->AddRectFilled({panelX,panelY},{panelX+panelW,panelY+panelH},mpPanelBg((int)(220*alpha)));
    dl->AddLine({panelX,panelY},{panelX+panelW,panelY},mpBorder((int)(120*alpha)),1.0f);

    // ── 进度条 ──
    // fcp动画上下文 — 进度/seek走动画时间轴(音频无独立进度可对齐,
    // 帧音频由动画帧切换驱动; 文件级循环音频与动画独立循环)
    float progY=panelY+3, progH=3, progPad=8;
    float progW=panelW-progPad*2;

    // 修复闪烁：seek后保持显示seekTarget直到position()追上
    double dur= fcpAnimCtx ? anim.duration() : media::duration();
    double realPos= fcpAnimCtx ? anim.position() : media::position();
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
        s_seeking=true; s_seekTarget=seekVal; setPanelResident(v);
    }
    if(s_seeking&&!ImGui::IsMouseDown(ImGuiMouseButton_Left)){
        if(fcpAnimCtx) anim.seek(s_seekTarget);   // 动画时间轴seek
        else media::seek(s_seekTarget);
        s_seeking=false;
        s_seekHoldFrames=10;
        v.needsUpdate=true;
        setPanelResident(v);
    }

    // ── 按钮行 ──
    float availH=panelH-(progH+5);
    float btnS=availH;
    if(btnS<8) btnS=8;

    // 字体大小跟随面板高度缩放（基准 btnS=32 → font 15/16/13）
    // bitmap字体禁止缩放，字号必须取整以匹配位图strike
    float fontBase = std::max(8.0f, std::round(btnS*18.0f/32.0f));
    float fontApp  = fontBase;
    float fontVer  = std::max(8.0f, std::round(fontBase * 0.857f));

    float gap=2;
    // fcp动画上下文 — 暂停态取动画(音频跟随动画暂停)
    bool paused= fcpAnimCtx ? anim.isPaused() : media::isPaused();

    // ── 应用名+版本号（面板左侧，式样与图片左下角徽标同源 #15559）──
    const char* appName = cornerabout::appName();
    const char* appVer = cornerabout::version();

    // 计算应用名+版本号宽度
    ImGui::PushFont(nullptr, fontApp);
    float appNameW = ImGui::CalcTextSize(appName).x;
    ImGui::PopFont();
    ImGui::PushFont(nullptr, fontVer);
    float appVerW = ImGui::CalcTextSize(appVer).x;
    ImGui::PopFont();
    float appGap = ImGui::CalcTextSize(" ").x;
    float appVerTotalW = appNameW + appGap + appVerW + 8.0f; // +8 右侧间距

    // ── 预计算各段宽度 ──
    float volW=std::min(50.0f, std::max(30.0f, panelW*0.08f));
    float pbS=btnS;
    char t1[16],t2[16],tf[48]; fmtTime(curPos,t1,sizeof(t1)); fmtTime(dur,t2,sizeof(t2));
    snprintf(tf,sizeof(tf),"%s/%s",t1,t2);
    ImGui::PushFont(nullptr, fontBase);
    ImFont* font=ImGui::GetFont();
    float fs=ImGui::GetFontSize();
    ImVec2 ts=font->CalcTextSizeA(fs,FLT_MAX,0.0f,tf);
    float timeW=ts.x+8;
    float fs2spd=fs;
    float spdBtnW=font->CalcTextSizeA(fs2spd,FLT_MAX,0.0f,"0.25x").x+16;
    float powerBtnW = pbS;
    float fs2=fs;

    // 获取轨道信息
    auto tracks = media::getTracks();
    int subCount=0, audioCount=0;
    for(auto& t: tracks){
        if(strcmp(t.type,"sub")==0) subCount++;
        else if(strcmp(t.type,"audio")==0) audioCount++;
    }
    int audioCh = media::getAudioChannels();
    bool hasMultiChannel = (audioCh > 2);
    std::string curChMode = media::getAudioChannelMode();
    int curAid = media::getAid();
    int curSid = media::getSid();

    char subLabel[80];
    if(curSid<=0) snprintf(subLabel,sizeof(subLabel),_("字幕: 关闭"));
    else {
        const char* found=_("字幕: 未知");
        for(auto& t: tracks) if(strcmp(t.type,"sub")==0 && t.id==curSid){
            if(t.title[0]) snprintf(subLabel,sizeof(subLabel),_("字幕: %s"),t.title);
            else if(t.lang[0]) snprintf(subLabel,sizeof(subLabel),_("字幕: [%s]"),t.lang);
            else snprintf(subLabel,sizeof(subLabel),_("字幕: #%d"),t.id);
            found=nullptr; break;
        }
        if(found) snprintf(subLabel,sizeof(subLabel),"%s",found);
    }
    char audLabel[80];
    {
        const char* found=nullptr;
        for(auto& t: tracks) if(strcmp(t.type,"audio")==0 && t.id==curAid){
            if(t.title[0]) snprintf(audLabel,sizeof(audLabel),_("配音: %s"),t.title);
            else if(t.lang[0]) snprintf(audLabel,sizeof(audLabel),_("配音: [%s]"),t.lang);
            else snprintf(audLabel,sizeof(audLabel),_("配音: #%d"),t.id);
            found="ok"; break;
        }
        if(!found) snprintf(audLabel,sizeof(audLabel),_("配音: 默认"));
    }
    char chLabel[32];
    if(curChMode=="5.1"||curChMode=="6") snprintf(chLabel,sizeof(chLabel),_("声道: 5.1环绕"));
    else if(curChMode=="7.1") snprintf(chLabel,sizeof(chLabel),_("声道: 7.1环绕"));
    else snprintf(chLabel,sizeof(chLabel),_("声道: 立体声"));

    float wSub=subCount>0 ? font->CalcTextSizeA(fs2,FLT_MAX,0.0f,subLabel).x+16 : 0;
    float wAud=audioCount>1 ? font->CalcTextSizeA(fs2,FLT_MAX,0.0f,audLabel).x+16 : 0;
    float wCh=hasMultiChannel ? font->CalcTextSizeA(fs2,FLT_MAX,0.0f,chLabel).x+16 : 0;

    float appX = panelX + 8.0f;
    float btnAreaW = panelX + panelW - 8.0f - appX;

    // ══ 数据驱动响应式布局 ══
    // 隐藏优先级：均衡器(0.5) > 文件名(0) > 字幕(1) > 语言(2) > 声道(3) > 倍率(4) > 时间(5) > 快进快退(6) > 上一首下一首(7) > 循环(8) > 音量(9) > 静音(10) > 全屏(11) > 应用名(12) > 所有空白(消除gap) > 播放/暂停(13) > 电源(永不隐藏)
    struct Elem { float prio; float baseW; int gapCount; bool show; };
    Elem elems[] = {
        {4, spdBtnW, 1, true},                    // Speed
        {5, timeW, 2, true},                      // Time (gap before + gap after)
        {6, btnS*4, 4, true},                     // RW+FB+FD+FF (4 buttons)
        {7, btnS*2, 2, !editor::isEditorActive()},   // Prev+Next (看图模式动画开启切换; 编辑器预览禁用)
        {8, btnS, 1, true},                       // Loop
        {10, pbS, 1, true},                       // Mute
        {9, volW, 1, true},                       // Volume
        {11, pbS, 1, true},                       // Fullscreen
        {0.5f, pbS, 1, true},                     // EQ (隐藏优先级最高=最先隐藏, 在静音左侧)
        {1, wSub+4, 0, subCount>0},               // Subtitle
        {2, wAud+4, 0, audioCount>1},             // Audio
        {3, wCh+4, 0, hasMultiChannel},           // Channel
        {12, appVerTotalW, 0, true},              // App name+version
        {13, pbS, 1, true},                       // Play/Pause (最后隐藏)
    };
    float powerW = powerBtnW;

    // 计算可见元素总宽度（给定gap值）
    auto visWidth = [&](float g) {
        float w = powerW;
        for(auto& e : elems) if(e.show) w += e.baseW + e.gapCount * g;
        return w;
    };

    // 文件名隐藏优先级最高：在贪心循环之前，用所有元素可见时的宽度判断
    bool showFname = (btnAreaW - visWidth(gap)) >= 240; // 文件名区固定200px+余量

    // 阶段0：EQ 隐藏优先级最高（最先隐藏）
    if(visWidth(gap) > btnAreaW) {
        for(auto& e : elems) if(e.prio==0.5f){ e.show=false; }
    }

    // 阶段1：贪心隐藏普通元素 (prio 1~12)
    float prios[] = {1,2,3,4,5,6,7,8,9,10,11,12};
    for(int pi=0; pi<12; pi++){
        if(visWidth(gap) <= btnAreaW) break;
        for(auto& e : elems) if(e.prio==prios[pi]){ e.show=false; break; }
    }

    // 阶段2：消除所有空白间隙（逐步减小gap到0）
    if(visWidth(gap) > btnAreaW) {
        if(visWidth(0) <= btnAreaW) {
            // 二分搜索最大可容纳的gap
            float lo=0, hi=gap;
            for(int i=0;i<12;i++){ float mid=(lo+hi)*0.5f; if(visWidth(mid)<=btnAreaW) lo=mid; else hi=mid; }
            gap=lo;
        } else { gap=0; }
    }

    // 阶段3：隐藏播放/暂停 (prio 13)
    if(visWidth(gap) > btnAreaW) {
        for(auto& e : elems) if(e.prio==13){ e.show=false; break; }
    }

    float visFixedW = visWidth(gap);
    float fnamePad = 12.0f;         // 文件名两侧各12px空白
    // (#2581) 超大字体自适应：文件名区宽度随面板字号缩放(省略号阈值联动，显示容量不缩水)
    float fnameTotalW = 200.0f * (fontBase / 18.0f);
    float fnameMaxW = fnameTotalW - fnamePad*2; // 文本最大宽度(基准176px)

    // 预计算文件名显示宽度（固定200px用于居中）
    float fnameActualW = 0;
    if(showFname) fnameActualW = fnameTotalW;

    bool showAppName = elems[12].show;
    float btnAreaStart = showAppName ? (appX + appVerTotalW) : appX;
    float effAreaW = btnAreaW - (showAppName ? appVerTotalW : 0);
    float totalW = visFixedW + fnameActualW;
    float startX = btnAreaStart + (effAreaW - (totalW - (showAppName ? appVerTotalW : 0))) * 0.5f;
    if(startX < btnAreaStart) startX = btnAreaStart;
    float curX=startX;
    float btnY=progY+progH+2;

    // 提取可见性
    bool showSpeed=elems[0].show, showTime=elems[1].show, showRwFf=elems[2].show;
    bool showPrevNext=elems[3].show, showLoop=elems[4].show, showMute=elems[5].show;
    bool showVolume=elems[6].show, showFS=elems[7].show, showEQ=elems[8].show;
    bool showSub=elems[9].show, showAud=elems[10].show, showCh=elems[11].show;
    bool showPlay=elems[13].show;

    // ── 应用名+版本号（点击→设置「关于」页，与信息栏 #10882 同源）──
    if(showAppName) {
        float appY = btnY + btnS * 0.5f;
        float appHitW = appNameW + appGap + appVerW; // 命中宽=实际文本宽(不含尾部留白)
        ImVec2 curSave = ImGui::GetCursorPos();
        ImRect abb({appX,btnY},{appX+appHitW,btnY+btnS});
        ImGui::ItemSize({appHitW,btnS},0);
        ImGuiID aboutId = ImGui::GetID("##vapp_about");
        bool appHov = false;
        if(ImGui::ItemAdd(abb,aboutId)){
            bool aheld;
            bool aclick=ImGui::ButtonBehavior(abb,aboutId,&appHov,&aheld);
            // (#15561 风主令) 悬浮不改变底色 — 反馈由彩虹/波浪特效呈现
            if(aclick){ openSettingsToAbout(); v.needsUpdate=true; setPanelResident(v); }
        }
        ImGui::SetCursorPos(curSave);
        // (#15559) 式样同图片左下角徽标(绿粗体名+蓝版本), 悬浮随机彩虹/波浪动态特效
        cornerabout::drawNameVersion(dl, ImGui::GetTime(), appX,
                                     appY - cornerabout::nameLineHeight(fontApp) * 0.5f,
                                     fontApp, fontVer, alpha, appHov, cornerabout::kSlotVideo);
    }

    #define DO_BTN(nm,icon,act) { ImGui::SetCursorScreenPos({curX,btnY}); \
        if(iconBtn(nm,icon,{btnS,btnS},a)){act;v.needsUpdate=true;setPanelResident(v);} curX+=btnS+gap; }

    if(showPrevNext) DO_BTN("##vp",IC_Prev,showImageSkipSmall(-1))
    if(showRwFf) {
        DO_BTN("##vr",IC_RW, fcpAnimCtx ? anim.stepFrame(-1) : media::seekRelative(-5.0))
        DO_BTN("##vfb",IC_FB, fcpAnimCtx ? anim.stepFrame(-1) : media::frameStep(false))
    }
    // 播放/暂停 (fcp动画上下文 — 动画+音频同步切换)
    if(showPlay) {
    ImGui::SetCursorScreenPos({curX,btnY});
     bool playPressed=false;
     if(iconBtn("##vpl",paused?IC_Play:IC_Pause,{pbS,pbS},a,paused)) playPressed=true;
         if(playPressed){
             if(fcpAnimCtx){
                 bool newPaused = !anim.isPaused();
                 anim.setPaused(newPaused);
                 // 非循环末尾自动暂停后恢复: 回到时间轴头部重播
                 if(!newPaused && !anim.isLooped() &&
                    anim.position() >= anim.duration() - 0.02)
                     anim.seek(0.0);
                 // 音频同步(fcpAudioActive时媒体管线在播fcp音频)
                 if(v.fcpAudioActive && media::available()) media::setPaused(newPaused);
                 v.fcpAudioPausedByUser = newPaused;
             } else {
                 media::togglePause();
             }
             v.needsUpdate=true;setPanelResident(v);
         }
     curX+=pbS+gap;
    }
    if(showRwFf) {
        DO_BTN("##vfd",IC_FD, fcpAnimCtx ? anim.stepFrame(1) : media::frameStep(true))
        DO_BTN("##vff",IC_FF, fcpAnimCtx ? anim.stepFrame(1) : media::seekRelative(5.0))
    }
    if(showPrevNext) DO_BTN("##vn",IC_Next,showImageSkipSmall(1))

    // ── 时间 ──
    if(showTime) {
     curX+=gap;
     dl->AddText(font,fs,{curX,btnY+btnS*0.5f-ts.y*0.5f},mpText(a),tf);
     curX+=timeW+gap;
    }

    // ── 速度 ──
    if(showSpeed)
    {static const double sp[]={0.25,0.5,0.75,1.0,1.25,1.5,2.0,3.0,4.0};
     static const char* sl[]={"0.25x","0.50x","0.75x","1.00x","1.25x","1.50x","2.00x","3.00x","4.00x"};
     double cur= fcpAnimCtx ? anim.getSpeed() : media::speed(); int si=3;
     for(int i=0;i<9;i++)if(std::abs(cur-sp[i])<0.01){si=i;break;}
     ImVec2 ssz=font->CalcTextSizeA(fs2spd,FLT_MAX,0.0f,sl[si]);
     ImGuiID sgid=ImGui::GetID("##vspd");
     ImRect sbb({curX,btnY},{curX+spdBtnW,btnY+btnS});
     ImGui::ItemSize({spdBtnW,btnS},0);
     if(ImGui::ItemAdd(sbb,sgid)){
         bool shov,sheld; bool spressed=ImGui::ButtonBehavior(sbb,sgid,&shov,&sheld);
         ImU32 sbg=spressed?cAct(a):(shov?cHov(a):0);
         if(sbg) dl->AddRectFilled(sbb.Min,sbb.Max,sbg,3.0f);
         dl->AddText(font,fs2spd,{curX+(spdBtnW-ssz.x)*0.5f,btnY+btnS*0.5f-ssz.y*0.5f},
                     mpText(a), sl[si]);
         if(spressed) ImGui::OpenPopup("##vspdpop");
     }
     {float itemH=btnS; float popH=itemH*9;
      ImGui::SetNextWindowPos({curX,btnY-popH}); ImGui::SetNextWindowSize({spdBtnW,popH});
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{0,0}); ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
      ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0); ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,0);
      ImGui::PushStyleColor(ImGuiCol_PopupBg,mpPanelBg((int)(220*alpha)));
      if(ImGui::BeginPopup("##vspdpop",ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar)){
          {ImRect pr=ImGui::GetCurrentWindow()->Rect();
           s_popupX=pr.Min.x;s_popupY=pr.Min.y;s_popupW=pr.Max.x-pr.Min.x;s_popupH=pr.Max.y-pr.Min.y;s_popupRectValid=true;}
          for(int i=8;i>=0;i--){
              ImVec2 ipos=ImGui::GetCursorScreenPos();
              ImRect ibb(ipos,{ipos.x+spdBtnW,ipos.y+itemH});
              ImGui::ItemSize({spdBtnW,itemH},0);
              if(ImGui::ItemAdd(ibb,ImGui::GetID(sl[i]))){
                  bool ihov,iheld; bool iclicked=ImGui::ButtonBehavior(ibb,ImGui::GetID(sl[i]),&ihov,&iheld);
                  ImU32 ibg=iclicked?cAct(a):(ihov?cHov(a):0);
                  ImDrawList* idl=ImGui::GetWindowDrawList();
                  if(ibg) idl->AddRectFilled(ibb.Min,ibb.Max,ibg);
                  ImVec2 itsz=font->CalcTextSizeA(fs2spd,FLT_MAX,0.0f,sl[i]);
                  ImU32 icol=(i==si)?mpTextHi(a):mpText(a);
                  idl->AddText(font,fs2spd,{ibb.Min.x+(spdBtnW-itsz.x)*0.5f,ibb.Min.y+itemH*0.5f-itsz.y*0.5f},icol,sl[i]);
                  if(iclicked){
                   // 动画上下文 — 动画+音频同步倍速
                   if(fcpAnimCtx){
                       anim.setSpeed(sp[i]);
                       if(v.fcpAudioActive && media::available()) media::setSpeed(sp[i]);
                   } else media::setSpeed(sp[i]);
                   v.needsUpdate=true;ImGui::CloseCurrentPopup();setPanelResident(v);
               }
              }
          }
          ImGui::EndPopup();
      }
      ImGui::PopStyleColor(); ImGui::PopStyleVar(4);}
     curX+=spdBtnW+gap;}

    // ── 循环按钮 ──
    // 动画上下文 — 两态(循环开/关); 关=播到时间轴末尾暂停
    if(showLoop) {
     IC loopIc;
     int loopState;
     if(fcpAnimCtx){
         bool on = anim.isLooped();
         loopState = on ? 1 : 0;
     } else loopState = s_loopMode;
     loopIc = (loopState==0)?IC_LoopNone:(loopState==1)?IC_LoopFile:IC_LoopList;
     ImGui::SetCursorScreenPos({curX,btnY});
     if(iconBtn("##vlp",loopIc,{btnS,btnS},a,(loopState>0))){
         if(fcpAnimCtx){
             bool on = !anim.isLooped();
             anim.setLoop(on);
             if(on){
                 // 恢复循环时若停在末尾(非循环播完暂停): 回到头部继续播
                 if(anim.isPaused() &&
                    anim.position() >= anim.duration() - 0.02){
                     anim.seek(0.0);
                     anim.setPaused(false);
                     if(v.fcpAudioActive && media::available()) media::setPaused(false);
                     v.fcpAudioPausedByUser = false;
                 }
             }
         } else {
             s_loopMode=(s_loopMode+1)%3;
             media::setLoop(s_loopMode==1);
         }
         v.needsUpdate=true;setPanelResident(v);
     }
     curX+=btnS+gap;
    }

    // ── 文件名 ──
    ImU32 txtCol=mpTextDim(a);
    if(showFname) {
     ImGui::PushFont(nullptr, fontBase);
     ImFont* fnFont=ImGui::GetFont();
     const char* fname=v.currentSource.c_str();
     const char* slash=strrchr(fname,'/');
     const char* bslash=strrchr(fname,'\\');
     if(bslash>slash) slash=bslash;
     if(slash) fname=slash+1;
     ImVec2 tsz=fnFont->CalcTextSizeA(fontVer,FLT_MAX,0.0f,fname);
     float maxW=fnameMaxW-4;
     char disp[192];
     if(tsz.x<=maxW){ strncpy_s(disp,sizeof(disp),fname,_TRUNCATE); }
     else {
         float ellW=fnFont->CalcTextSizeA(fontVer,FLT_MAX,0.0f,"...").x;
         float avail=maxW-ellW; int len=(int)strlen(fname); int cutBytes=0;
         for(int i=0;i<len;){
             unsigned char c=(unsigned char)fname[i]; int charLen=1;
             if(c>=0xF0)charLen=4; else if(c>=0xE0)charLen=3; else if(c>=0xC0)charLen=2;
             if(i+charLen>len) break;
             char tmp[192]; memcpy(tmp,fname,i+charLen); tmp[i+charLen]=0;
             if(fnFont->CalcTextSizeA(fontVer,FLT_MAX,0.0f,tmp).x>avail) break;
             cutBytes=i+charLen; i+=charLen;
         }
         snprintf(disp,sizeof(disp),"%.*s...",cutBytes,fname);
     }
     ImVec2 dsz=fnFont->CalcTextSizeA(fontVer,FLT_MAX,0.0f,disp);
     dl->AddText(fnFont, fontVer, {curX+fnamePad,btnY+btnS*0.5f-dsz.y*0.5f}, mpText(a), disp);
     ImGui::PopFont();
     curX+=fnameTotalW;
    }

    // ── 字幕按钮 ──
    if(showSub) {
     ImVec2 tsz=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,subLabel);
     float bw2=tsz.x+12;
     ImGuiID sgid2=ImGui::GetID("##vsub");
     ImRect sbb2({curX,btnY},{curX+bw2,btnY+btnS});
     ImGui::ItemSize({bw2,btnS},0);
     if(ImGui::ItemAdd(sbb2,sgid2)){
         bool sh2,he2; bool pr2=ImGui::ButtonBehavior(sbb2,sgid2,&sh2,&he2);
         ImU32 bg2=pr2?cAct(a):(sh2?cHov(a):0);
         if(bg2) dl->AddRectFilled(sbb2.Min,sbb2.Max,bg2,3.0f);
         dl->AddText(font,fs2,{curX+6,btnY+btnS*0.5f-tsz.y*0.5f},txtCol,subLabel);
         if(pr2) ImGui::OpenPopup("##vsubpop");
     }
      {float itemH2=btnS; float popH2=itemH2*(subCount+1);
       // (#2581) 超大字体自适应：弹窗宽度按所有项实测取max，防止长字幕名/大字号裁字
       float popW2=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,_("关闭字幕")).x+12;
       for(auto& t: tracks){ if(strcmp(t.type,"sub")!=0) continue;
           char lb[96];
           if(t.title[0]) snprintf(lb,sizeof(lb),"#%d %s",t.id,t.title);
           else if(t.lang[0]) snprintf(lb,sizeof(lb),"#%d [%s]",t.id,t.lang);
           else snprintf(lb,sizeof(lb),"#%d",t.id);
           popW2=(std::max)(popW2,font->CalcTextSizeA(fs2,FLT_MAX,0.0f,lb).x+10);
       }
       popW2=(std::max)(popW2,180.0f);
       float popX2=std::clamp(curX,4.0f,v.screenW-popW2-4.0f);
       ImGui::SetNextWindowPos({popX2,btnY-popH2}); ImGui::SetNextWindowSize({popW2,popH2});
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{0,0}); ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
      ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0); ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,0);
      ImGui::PushStyleColor(ImGuiCol_PopupBg,mpPanelBg((int)(220*alpha)));
      if(ImGui::BeginPopup("##vsubpop",ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar)){
          {ImRect pr=ImGui::GetCurrentWindow()->Rect();
           s_popupX=pr.Min.x;s_popupY=pr.Min.y;s_popupW=pr.Max.x-pr.Min.x;s_popupH=pr.Max.y-pr.Min.y;s_popupRectValid=true;}
          {ImVec2 ip2=ImGui::GetCursorScreenPos(); ImRect ib2(ip2,{ip2.x+popW2,ip2.y+itemH2});
           ImGui::ItemSize({popW2,itemH2},0);
           if(ImGui::ItemAdd(ib2,ImGui::GetID("##suboff"))){
               bool h2a,h2b; bool c2=ImGui::ButtonBehavior(ib2,ImGui::GetID("##suboff"),&h2a,&h2b);
               ImU32 b2g=c2?cAct(a):(h2a?cHov(a):0);
               auto* i2dl=ImGui::GetWindowDrawList();
               if(b2g) i2dl->AddRectFilled(ib2.Min,ib2.Max,b2g);
               const char* offTxt=_("关闭字幕");
               ImVec2 o2s=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,offTxt);
               i2dl->AddText(font,fs2,{ib2.Min.x+(popW2-o2s.x)*0.5f,ib2.Min.y+itemH2*0.5f-o2s.y*0.5f},
                   curSid<=0?mpTextHi(a):txtCol,offTxt);
               if(c2){media::setSid(0);v.needsUpdate=true;ImGui::CloseCurrentPopup();}
           }}
          for(auto& t: tracks){ if(strcmp(t.type,"sub")!=0) continue;
              ImVec2 ip2=ImGui::GetCursorScreenPos(); ImRect ib2(ip2,{ip2.x+popW2,ip2.y+itemH2});
              char idKey[16]; snprintf(idKey,sizeof(idKey),"##sub%d",t.id);
              ImGui::ItemSize({popW2,itemH2},0);
              if(ImGui::ItemAdd(ib2,ImGui::GetID(idKey))){
                  bool h2a,h2b; bool c2=ImGui::ButtonBehavior(ib2,ImGui::GetID(idKey),&h2a,&h2b);
                  ImU32 b2g=c2?cAct(a):(h2a?cHov(a):0);
                  auto* i2dl=ImGui::GetWindowDrawList();
                  if(b2g) i2dl->AddRectFilled(ib2.Min,ib2.Max,b2g);
                  char label[96];
                  if(t.title[0]) snprintf(label,sizeof(label),"#%d %s",t.id,t.title);
                  else if(t.lang[0]) snprintf(label,sizeof(label),"#%d [%s]",t.id,t.lang);
                  else snprintf(label,sizeof(label),"#%d",t.id);
                  ImVec2 l2s=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,label);
                  i2dl->AddText(font,fs2,{ib2.Min.x+5,ib2.Min.y+itemH2*0.5f-l2s.y*0.5f},
                      t.selected?mpTextHi(a):txtCol,label);
                  if(c2){media::setSid(t.id);v.needsUpdate=true;ImGui::CloseCurrentPopup();}
              }
          }
          ImGui::EndPopup();
      }
      ImGui::PopStyleColor(); ImGui::PopStyleVar(4);}
     curX+=bw2+4;
    }

    // ── 音轨按钮 ──
    if(showAud) {
     ImVec2 tsz=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,audLabel);
     float bw2=tsz.x+12;
     ImGuiID agid=ImGui::GetID("##vaid");
     ImRect abb2({curX,btnY},{curX+bw2,btnY+btnS});
     ImGui::ItemSize({bw2,btnS},0);
     if(ImGui::ItemAdd(abb2,agid)){
         bool ah2,ah3; bool ap=ImGui::ButtonBehavior(abb2,agid,&ah2,&ah3);
         ImU32 abg=ap?cAct(a):(ah2?cHov(a):0);
         if(abg) dl->AddRectFilled(abb2.Min,abb2.Max,abg,3.0f);
         dl->AddText(font,fs2,{curX+6,btnY+btnS*0.5f-tsz.y*0.5f},txtCol,audLabel);
         if(ap) ImGui::OpenPopup("##vaidpop");
     }
      {float itemH2=btnS; float popH2=itemH2*audioCount;
       // (#2581) 超大字体自适应：宽度按音轨项实测取max
       float popW2=140.0f;
       for(auto& t: tracks){ if(strcmp(t.type,"audio")!=0) continue;
           char lb[80];
           if(t.title[0]) snprintf(lb,sizeof(lb),"#%d %s",t.id,t.title);
           else if(t.lang[0]) snprintf(lb,sizeof(lb),"#%d [%s]",t.id,t.lang);
           else snprintf(lb,sizeof(lb),"#%d",t.id);
           popW2=(std::max)(popW2,font->CalcTextSizeA(fs2,FLT_MAX,0.0f,lb).x+10);
       }
       float popX2=std::clamp(curX,4.0f,v.screenW-popW2-4.0f);
       ImGui::SetNextWindowPos({popX2,btnY-popH2}); ImGui::SetNextWindowSize({popW2,popH2});
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{0,0}); ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
      ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0); ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,0);
      ImGui::PushStyleColor(ImGuiCol_PopupBg,mpPanelBg((int)(220*alpha)));
      if(ImGui::BeginPopup("##vaidpop",ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar)){
          {ImRect pr=ImGui::GetCurrentWindow()->Rect();
           s_popupX=pr.Min.x;s_popupY=pr.Min.y;s_popupW=pr.Max.x-pr.Min.x;s_popupH=pr.Max.y-pr.Min.y;s_popupRectValid=true;}
          for(auto& t: tracks){ if(strcmp(t.type,"audio")!=0) continue;
               ImVec2 ip2=ImGui::GetCursorScreenPos(); ImRect ib2(ip2,{ip2.x+popW2,ip2.y+itemH2});
               ImGui::ItemSize({popW2,itemH2},0);
              if(ImGui::ItemAdd(ib2,ImGui::GetID((std::string("aid")+std::to_string(t.id)).c_str()))){
                  bool h2a,h2b; bool c2=ImGui::ButtonBehavior(ib2,ImGui::GetID((std::string("aid")+std::to_string(t.id)).c_str()),&h2a,&h2b);
                  ImU32 b2g=c2?cAct(a):(h2a?cHov(a):0);
                  auto* i2dl=ImGui::GetWindowDrawList();
                  if(b2g) i2dl->AddRectFilled(ib2.Min,ib2.Max,b2g);
                  char label[80];
                  if(t.title[0]) snprintf(label,sizeof(label),"#%d %s",t.id,t.title);
                  else if(t.lang[0]) snprintf(label,sizeof(label),"#%d [%s]",t.id,t.lang);
                  else snprintf(label,sizeof(label),"#%d",t.id);
                  ImVec2 l2s=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,label);
                  i2dl->AddText(font,fs2,{ib2.Min.x+5,ib2.Min.y+itemH2*0.5f-l2s.y*0.5f},
                      t.selected?mpTextHi(a):txtCol,label);
                  if(c2){media::setAid(t.id);v.needsUpdate=true;ImGui::CloseCurrentPopup();}
              }
          }
          ImGui::EndPopup();
      }
      ImGui::PopStyleColor(); ImGui::PopStyleVar(4);}
     curX+=bw2+4;
    }

    // ── 声道按钮 ──
    if(showCh) {
     ImVec2 tsz=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,chLabel);
     float bw2=tsz.x+12;
     ImGuiID cgid=ImGui::GetID("##vch");
     ImRect cbb({curX,btnY},{curX+bw2,btnY+btnS});
     ImGui::ItemSize({bw2,btnS},0);
     if(ImGui::ItemAdd(cbb,cgid)){
         bool ch2,ch3; bool cp=ImGui::ButtonBehavior(cbb,cgid,&ch2,&ch3);
         ImU32 cbg=cp?cAct(a):(ch2?cHov(a):0);
         if(cbg) dl->AddRectFilled(cbb.Min,cbb.Max,cbg,3.0f);
         dl->AddText(font,fs2,{curX+6,btnY+btnS*0.5f-tsz.y*0.5f},txtCol,chLabel);
         if(cp) ImGui::OpenPopup("##vchpop");
     }
      {float itemH2=btnS; float popH2=itemH2*2;
       // (#2581) 超大字体自适应：宽度按声道项实测取max(原80px连默认字号都裁字)
       float popW2=(std::max)({80.0f,
           font->CalcTextSizeA(fs2,FLT_MAX,0.0f,_("多声道 5.1")).x+12.0f,
           font->CalcTextSizeA(fs2,FLT_MAX,0.0f,_("立体声 2.0")).x+12.0f});
       float popX2=std::clamp(curX,4.0f,v.screenW-popW2-4.0f);
       ImGui::SetNextWindowPos({popX2,btnY-popH2}); ImGui::SetNextWindowSize({popW2,popH2});
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{0,0}); ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
      ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0); ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,0);
      ImGui::PushStyleColor(ImGuiCol_PopupBg,mpPanelBg((int)(220*alpha)));
      if(ImGui::BeginPopup("##vchpop",ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar)){
          {ImRect pr=ImGui::GetCurrentWindow()->Rect();
           s_popupX=pr.Min.x;s_popupY=pr.Min.y;s_popupW=pr.Max.x-pr.Min.x;s_popupH=pr.Max.y-pr.Min.y;s_popupRectValid=true;}
          const char* chModes[]={"5.1","stereo"};
          const char* chLabels[]={_("多声道 5.1"),_("立体声 2.0")};
          for(int i=0;i<2;i++){
               ImVec2 ip2=ImGui::GetCursorScreenPos(); ImRect ib2(ip2,{ip2.x+popW2,ip2.y+itemH2});
               ImGui::ItemSize({popW2,itemH2},0);
              if(ImGui::ItemAdd(ib2,ImGui::GetID((std::string("ch")+std::to_string(i)).c_str()))){
                  bool h2a,h2b; bool c2=ImGui::ButtonBehavior(ib2,ImGui::GetID((std::string("ch")+std::to_string(i)).c_str()),&h2a,&h2b);
                  ImU32 b2g=c2?cAct(a):(h2a?cHov(a):0);
                  auto* i2dl=ImGui::GetWindowDrawList();
                  if(b2g) i2dl->AddRectFilled(ib2.Min,ib2.Max,b2g);
                  bool isCur=(curChMode==chModes[i]);
                  ImVec2 l2s=font->CalcTextSizeA(fs2,FLT_MAX,0.0f,chLabels[i]);
                   i2dl->AddText(font,fs2,{ib2.Min.x+(popW2-l2s.x)*0.5f,ib2.Min.y+itemH2*0.5f-l2s.y*0.5f},
                      isCur?mpTextHi(a):txtCol,chLabels[i]);
                  if(c2){media::setAudioChannels(chModes[i]);v.needsUpdate=true;ImGui::CloseCurrentPopup();}
              }
          }
          ImGui::EndPopup();
      }
      ImGui::PopStyleColor(); ImGui::PopStyleVar(4);}
     curX+=bw2+4;
    }

    // ── 均衡器 ──
    static float s_eqBtnX = 0, s_eqBtnW = 0;
    if(showEQ) {
        ImGui::SetCursorScreenPos({curX,btnY});
        s_eqBtnX = curX; s_eqBtnW = pbS;
        if(iconBtn("##veq",IC_EQ,{pbS,pbS},a)){ImGui::OpenPopup("##veqpop");setPanelResident(v);}
        curX+=pbS+gap;
    }

    // ── 静音 + 音量 + 全屏 ──
    if(showMute) {
     ImGui::SetCursorScreenPos({curX,btnY});
     if(iconBtn("##vmute",(v.videoVolume==0)?IC_Mute:IC_Volume,{pbS,pbS},a,(v.videoVolume==0))) {
         if(v.videoVolume>0){v.mutedVolumeBackup=v.videoVolume;v.videoVolume=0;media::setVolume(0);}
         else{v.videoVolume=v.mutedVolumeBackup>0?v.mutedVolumeBackup:50;media::setVolume(v.videoVolume);}
         v.needsUpdate=true;setPanelResident(v);
     }
     curX+=pbS+gap;
    }
    if(showVolume) {
     ImGui::SetCursorScreenPos({curX,btnY});
     {int newVol=-1;
      volTri("##vt",{volW,pbS},v.videoVolume,a,&newVol);
      if(newVol>=0){v.videoVolume=newVol;media::setVolume(newVol);v.needsUpdate=true;setPanelResident(v);}}
     curX+=volW+gap;
    }
    if(showFS) {
     ImGui::SetCursorScreenPos({curX,btnY});
     if(iconBtn("##vfs",IC_FS,{pbS,pbS},a,v.videoFullscreen)){toggleFS();setPanelResident(v);}
     curX+=pbS+gap;
    }

    // 电源按钮（红色字体，右对齐，点击退出）
    // 编辑器预览模式禁用退出; 看图模式所有动画(fcp含音频)开启
    if(!editor::isEditorActive()){
        float powerX = panelX + panelW - 8.0f - powerBtnW;
        ImGui::SetCursorScreenPos({powerX, btnY});
        ImGuiWindow* w = ImGui::GetCurrentWindow();
        ImGuiID gid = w->GetID("##vpwr");
        ImRect bb({powerX, btnY}, {powerX + powerBtnW, btnY + pbS});
        ImGui::ItemSize({powerBtnW, pbS}, 0);
        if (ImGui::ItemAdd(bb, gid)) {
            bool hov, held; bool p = ImGui::ButtonBehavior(bb, gid, &hov, &held);
            ImU32 bg = p ? cAct(a) : (hov ? cHov(a) : 0);
            ImDrawList* dl2 = w->DrawList;
            if (bg) dl2->AddRectFilled(bb.Min, bb.Max, bg, 3.0f);
            // 电源符号：圆环（顶部开口）+ 竖线（向上）
            float cx = bb.GetCenter().x, cy = bb.GetCenter().y;
            float r = pbS * 0.252f;
            ImU32 pwrCol = IM_COL32(178, 56, 56, a);
            // 圆环（315°，缺口45°在正上方）
            int segs = 24;
            for (int i = 0; i < segs; i++) {
                float a0 = (float)(-M_PI * 0.375f + M_PI * 1.75f * i / segs);
                float a1 = (float)(-M_PI * 0.375f + M_PI * 1.75f * (i + 1) / segs);
                dl2->AddLine({cx + cosf(a0) * r, cy + sinf(a0) * r},
                             {cx + cosf(a1) * r, cy + sinf(a1) * r}, pwrCol, pbS * 0.08f);
            }
            // 竖线（从圆心向上到开口处）
            dl2->AddLine({cx, cy - r * 0.35f}, {cx, cy - r * 1.2f}, pwrCol, pbS * 0.08f);
            if (p) { v.shouldExit = true; }
        }
    }
    ImGui::PopFont();

    // ── 均衡器弹出小窗 ──
    {
        // (#2581) 超大字体自适应：EQ弹窗尺寸/内边距随面板字号(fontBase)等比放大
        // (基准 fontBase=18px ↔ 360x230)，防止大面板下内容溢出/标签重叠
        float eqK = fontBase / 18.0f;
        float eqPopW = 360.0f * eqK;
        float eqPopH = 230.0f * eqK;
        float eqBtnCenterX = s_eqBtnX + s_eqBtnW * 0.5f;
        float eqPopX = std::clamp(eqBtnCenterX - eqPopW * 0.5f, panelX + 8.0f, panelX + panelW - eqPopW - 8.0f);
        float eqPopY = btnY - eqPopH - 2;
        if(eqPopY < 0) eqPopY = panelY + panelH + 2;

        ImGui::SetNextWindowPos({eqPopX, eqPopY});
        ImGui::SetNextWindowSize({eqPopW, eqPopH});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {12 * eqK, 8 * eqK});
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {4 * eqK, 6 * eqK});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8);
        ImGui::PushStyleColor(ImGuiCol_PopupBg, mpPopupBgSolid(245));
        ImGui::PushStyleColor(ImGuiCol_Border, mpPopupBorder(120));
        if(ImGui::BeginPopup("##veqpop", ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
              ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar)) {
            {ImRect pr = ImGui::GetCurrentWindow()->Rect();
             s_popupX = pr.Min.x; s_popupY = pr.Min.y; s_popupW = pr.Max.x - pr.Min.x; s_popupH = pr.Max.y - pr.Min.y; s_popupRectValid = true;}

            ImGui::PushFont(nullptr, fontBase);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            float padX = 12.0f * eqK;

            // ── 标题 ──
            ImGui::PushStyleColor(ImGuiCol_Text, mpTitle(255));
            ImGui::TextUnformatted(_("均衡器"));
            ImGui::PopStyleColor();
            ImGui::Separator();

            // ── 声道平衡 ── (滑条带左右微调按钮, 参考图片编辑器面板布局)
            {
                float balance = g_config.audioBalance * 100.0f;
                float lblW = ImGui::CalcTextSize(_("左")).x; // (#2581) 实测字宽，大字号不与滑块重叠
                float btnW = ImGui::GetFrameHeight() * 0.7f;
                float sliderW = eqPopW - 2 * padX - 2 * lblW - 8.0f - 2 * (btnW + 2.0f);
                // "左" 标签
                ImGui::SetCursorPosX(padX);
                ImGui::AlignTextToFramePadding();
                ImGui::PushStyleColor(ImGuiCol_Text, mpInfoBlue(220));
                ImGui::TextUnformatted(_("左"));
                ImGui::PopStyleColor();
                // 滑块
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_FrameBg, mpFrameBg(200));
                ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, mpFrameBgHovered(220));
                ImGui::PushStyleColor(ImGuiCol_FrameBgActive, mpFrameBgActive(240));
                ImGui::PushStyleColor(ImGuiCol_SliderGrab, mpGrab(230));
                ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, mpGrabActive(255));
                // 左右微调按钮 — 离散点击直接应用(不用长按重复, 避免高频重建滤镜链爆音);
                // 拖动中仅更新 UI 显示值（避免每次重建 af 滤镜链导致爆音），
                // 鼠标释放(IsItemDeactivatedAfterEdit)时才应用一次
                ImGui::PushStyleColor(ImGuiCol_Button, mpBtn(200));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, mpBtnHovered(230));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, mpBtnActive(255));
                uisl::Opts so;
                so.fmt = "%.0f";
                so.width = sliderW;
                so.labelRight = false;
                so.repeat = false;
                uisl::Result sr;
                uisl::sliderFloat("##veqbal", &balance, -100.0f, 100.0f, so, &sr);
                if (sr.changed) {
                    g_config.audioBalance = balance / 100.0f;
                    v.needsUpdate = true;
                    setPanelResident(v);
                }
                if (sr.stepped || sr.dragDone) {
                    media::setAudioBalance(g_config.audioBalance);
                    v.needsUpdate = true;
                    setPanelResident(v);
                }
                ImGui::PopStyleColor(8);
                // "右" 标签
                ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
                ImGui::PushStyleColor(ImGuiCol_Text, mpInfoRed(220));
                ImGui::TextUnformatted(_("右"));
                ImGui::PopStyleColor();
            }

            ImGui::Spacing();

            // ── 均衡器频段滑块（垂直） ──
            {
                float sliderH = 90.0f * eqK;   // (#2581) 随面板字号缩放
                float sliderW = (std::max)(24.0f * eqK, ImGui::CalcTextSize("16k").x); // 频率标签不重叠
                float gap = 5.0f * eqK;
                float totalSliderW = EQ_BAND_COUNT * sliderW + (EQ_BAND_COUNT - 1) * gap;
                float startX = padX + (eqPopW - 2 * padX - totalSliderW) * 0.5f;
                float innerLeft = ImGui::GetCursorScreenPos().x - ImGui::GetScrollX();
                float sliderRowY = ImGui::GetCursorPosY();
                float sliderRowScreenY = ImGui::GetCursorScreenPos().y;

                // 0dB 中线（背景刻度线）
                float midY = sliderRowScreenY + sliderH * 0.5f;
                float lineX0 = innerLeft + startX - 4.0f;
                float lineX1 = lineX0 + totalSliderW + 8.0f;
                dl->AddLine({lineX0, midY}, {lineX1, midY}, mpSeparator(60), 1.0f);
                for (float off : {0.25f, 0.75f}) {
                    dl->AddLine({lineX0, sliderRowScreenY + sliderH * off}, {lineX1, sliderRowScreenY + sliderH * off}, mpSeparator(40), 1.0f);
                }

                // 拖动中仅更新 UI 显示值（避免每次重建 af 滤镜链导致爆音），
                // 鼠标释放(IsItemDeactivatedAfterEdit)时才应用一次
                bool applyEqNow = false;
                for (int i = 0; i < EQ_BAND_COUNT; i++) {
                    int gainInt = (int)std::round(g_config.eqGains[i]);
                    gainInt = std::clamp(gainInt, -20, 20);
                    ImGui::SetCursorPos({startX + i * (sliderW + gap), sliderRowY});
                    ImGui::PushStyleColor(ImGuiCol_FrameBg, mpFrameBg(200));
                    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, mpFrameBgHovered(220));
                    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, mpFrameBgActive(240));
                    ImU32 grabCol = gainInt > 0 ? mpEqPos(230) :
                                   gainInt < 0 ? mpEqNeg(230) :
                                                 mpTextDim2(180);
                    ImU32 grabActiveCol = gainInt > 0 ? mpEqPosHi(255) :
                                         gainInt < 0 ? mpEqNegHi(255) :
                                                       mpTextDim2(200);
                    ImGui::PushStyleColor(ImGuiCol_SliderGrab, grabCol);
                    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, grabActiveCol);
                    char sliderId[8]; snprintf(sliderId, sizeof(sliderId), "##vq%d", i);
                    if (ImGui::VSliderInt(sliderId, {sliderW, sliderH}, &gainInt, -20, 20, "")) {
                        g_config.eqGains[i] = (float)gainInt;
                        v.needsUpdate = true;
                        setPanelResident(v);
                    }
                    if (ImGui::IsItemDeactivatedAfterEdit()) {
                        applyEqNow = true;
                    }
                    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0)) {
                        g_config.eqGains[i] = 0.0f;
                        applyEqNow = true;
                    }
                    ImGui::PopStyleColor(5);
                    if (i < EQ_BAND_COUNT - 1) ImGui::SameLine();
                }

                // 增益数值
                float valueY = sliderRowY + sliderH + 1.0f;
                for (int i = 0; i < EQ_BAND_COUNT; i++) {
                    int gi = (int)std::round(g_config.eqGains[i]);
                    char valStr[8]; snprintf(valStr, sizeof(valStr), "%+d", gi);
                    ImVec2 valSz = ImGui::CalcTextSize(valStr);
                    ImGui::SetCursorPos({startX + i * (sliderW + gap) + (sliderW - valSz.x) * 0.5f, valueY});
                    ImU32 valCol = gi > 0 ? mpEqPos(200) :
                                   gi < 0 ? mpEqNeg(200) :
                                            mpTextDim2(150);
                    ImGui::TextColored(ImVec4((float)((valCol>>0)&0xFF)/255.0f, (float)((valCol>>8)&0xFF)/255.0f,
                                              (float)((valCol>>16)&0xFF)/255.0f, (float)((valCol>>24)&0xFF)/255.0f), "%s", valStr);
                    if (i < EQ_BAND_COUNT - 1) ImGui::SameLine();
                }

                // 频率标签
                float labelY = valueY + ImGui::GetTextLineHeightWithSpacing() + 1.0f;
                for (int i = 0; i < EQ_BAND_COUNT; i++) {
                    ImVec2 lblSz = ImGui::CalcTextSize(EQ_BAND_LABELS[i]);
                    ImGui::SetCursorPos({startX + i * (sliderW + gap) + (sliderW - lblSz.x) * 0.5f, labelY});
                    ImGui::TextDisabled("%s", EQ_BAND_LABELS[i]);
                    if (i < EQ_BAND_COUNT - 1) ImGui::SameLine();
                }

                if (applyEqNow) {
                    media::setEqualizer(EQ_BAND_FREQS, g_config.eqGains, EQ_BAND_COUNT);
                    v.needsUpdate = true;
                    setPanelResident(v);
                }
            }

            // ── 重置按钮 ──
            {
                ImGui::Spacing();
                float btnW = (std::max)(90.0f * eqK, ImGui::CalcTextSize(_("重置")).x + 24.0f); // (#2581) 字号自适应
                ImGui::SetCursorPosX((eqPopW - btnW) * 0.5f);
                ImGui::PushStyleColor(ImGuiCol_Button, mpBtn(200));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, mpBtnHovered(230));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, mpBtnActive(255));
                ImGui::PushStyleColor(ImGuiCol_Text, mpTextBtn(220));
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4);
                if (ImGui::Button(_("重置"), {btnW, 0})) {
                    for (int i = 0; i < EQ_BAND_COUNT; i++) g_config.eqGains[i] = 0.0f;
                    g_config.audioBalance = 0.0f;
                    media::setEqualizer(EQ_BAND_FREQS, g_config.eqGains, EQ_BAND_COUNT);
                    media::setAudioBalance(g_config.audioBalance);
                    v.needsUpdate = true;
                    setPanelResident(v);
                }
                ImGui::PopStyleVar();
                ImGui::PopStyleColor(4);
            }

            ImGui::PopFont();
            ImGui::EndPopup();
        }
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(4);
    }


    ImGui::End();
    ImGui::PopStyleVar(4);

    if(mouseInTrig){v.needsUpdate=true;s_lastMoveT=v.currentTime;}

    return true;
}

// ============================================================================
// #2055: FBX/glb 3D查看模式左上角渲染调节面板
// 背景亮度(灰度清屏) / 光照强度(pbr.lightStr) / AA(SSAA 2x 开关)
// ============================================================================
static float s_fbx3dX = 0, s_fbx3dY = 0, s_fbx3dW = 0, s_fbx3dH = 0;
static bool s_fbx3dRectValid = false;
static int s_fbx3dDrawFrame = -1; // 面板最近绘制的ImGui帧号(失效检测)

bool isMouseOnFbx3DPanel(float mx, float my){
    // 本帧面板未绘制(图片隐藏/壁纸模式等) → 矩形失效, 不拦截输入
    if(ImGui::GetFrameCount()!=s_fbx3dDrawFrame) s_fbx3dRectValid=false;
    if(!s_fbx3dRectValid) return false;
    return mx>=s_fbx3dX && mx<=s_fbx3dX+s_fbx3dW &&
           my>=s_fbx3dY && my<=s_fbx3dY+s_fbx3dH;
}

void renderFbx3DPanel(){
    auto& v=g_viewer;
    FbxPlayer& fp=v.fbxPlayer;
    if(!fp.isLoaded()){s_fbx3dRectValid=false;return;}

    // (#2581) 超大字体自适应：面板宽度/边距随全局UI字号等比放大(uiPx)，
    // 高度自适应内容(SetNextWindowSize y=0)，防止大字号下固定高度裁切底部内容
    const float pad=uiPx(10.0f);
    const float panelW=uiPx(230.0f);
    const int nAnim=fp.animCount();
    const float panelEstH=uiPx(118.0f + (nAnim>0 ? 56.0f : 0.0f)); // 定位用估算高度
    // #2055修正(风主): 锚定**图片显示区域**左上角(与视频面板同源AABB),
    // 非屏幕左上角 — 图片居中/缩放后面板始终贴图随动
    float aabbX, aabbY, aabbW, aabbH;
    v.displayQuadAABB(aabbX, aabbY, aabbW, aabbH);
    float px=aabbX+pad, py=aabbY+pad;
    if(px+panelW>v.screenW) px=v.screenW-panelW;   // 屏幕右缘保护
    if(px<0) px=0;
    if(py+panelEstH>v.screenH) py=v.screenH-panelEstH;   // 屏幕下缘保护
    if(py<0) py=0;

    ImGui::SetNextWindowPos({px,py});
    ImGui::SetNextWindowSize({panelW,0});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,1);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,6);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,4);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{uiPx(10),uiPx(8)});
    ImGui::PushStyleColor(ImGuiCol_WindowBg,mpPanelBg(215));
    ImGui::PushStyleColor(ImGuiCol_Border,mpBorder(110));
    ImGui::PushStyleColor(ImGuiCol_Text,mpText(235));
    ImGui::PushStyleColor(ImGuiCol_SliderGrab,mpGrab(230));
    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive,mpGrabActive(255));
    ImGui::PushStyleColor(ImGuiCol_FrameBg,mpFrameBg(200));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered,mpFrameBgHovered(220));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive,mpFrameBgActive(240));
    ImGui::PushStyleColor(ImGuiCol_Button,mpBtn(200));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,mpBtnHovered(230));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,mpBtnActive(255));
    ImGui::PushStyleColor(ImGuiCol_Text,mpTextBtn(220));
    ImGuiWindowFlags fl=ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|
        ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar|
        ImGuiWindowFlags_NoScrollWithMouse|ImGuiWindowFlags_NoCollapse|
        ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoFocusOnAppearing;
    ImGui::Begin("##fbx3dpanel",nullptr,fl);
    {ImRect pr=ImGui::GetCurrentWindow()->Rect();
     s_fbx3dX=pr.Min.x;s_fbx3dY=pr.Min.y;
     s_fbx3dW=pr.Max.x-pr.Min.x;s_fbx3dH=pr.Max.y-pr.Min.y;
     s_fbx3dRectValid=true;
     s_fbx3dDrawFrame=ImGui::GetFrameCount();}

    float bg=fp.getBgBrightness();
    float li=fp.getLightIntensity();
    int aa=fp.getAaScale();
    bool changed=false;

    // 背景亮度
    ImGui::TextUnformatted(_("背景亮度"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    if(ImGui::SliderFloat("##fbxbg",&bg,0.0f,1.0f,_("%.2f"))){
        fp.setBgBrightness(bg);changed=true;
    }

    // 光照强度
    ImGui::TextUnformatted(_("光照强度"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    if(ImGui::SliderFloat("##fbxli",&li,0.0f,2.0f,_("%.2f"))){
        fp.setLightIntensity(li);changed=true;
    }

    // AA 选项: 关 / 2x
    ImGui::Spacing();
    ImGui::TextUnformatted(_("抗锯齿"));
    ImGui::SameLine();
    ImGui::PushID("##fbxaa");
    struct AaOpt{int ss;const char*lbl;};
    const AaOpt opts[]={{1,_("关")},{2,"2x"},{4,"4x"}};
    float aaBtnW=(std::max)(uiPx(44.0f),ImGui::CalcTextSize(_("关")).x+24.0f); // (#2581) 字号自适应
    for(const AaOpt& o:opts){
        ImGui::SameLine();
        bool on=(aa==o.ss);
        if(on){ImGui::PushStyleColor(ImGuiCol_Button,cAct(255));
               ImGui::PushStyleColor(ImGuiCol_Text,mpTextHi(255));}
        if(ImGui::Button(o.lbl,{aaBtnW,0})){fp.setAaScale(o.ss);aa=o.ss;changed=true;}
        if(on)ImGui::PopStyleColor(2);
    }
    ImGui::PopID();

    if(nAnim>0){
        ImGui::Spacing();
        ImGui::TextUnformatted(_("动画"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        int cur=fp.currentAnim();
        const char* nm=fp.animName(cur);
        char preview[128];
        if(nm&&nm[0]) snprintf(preview,sizeof preview,"%s",nm);
        else snprintf(preview,sizeof preview,"动画 %d",cur);
        if(ImGui::BeginCombo("##fbxanim",preview)){
            for(int i=0;i<nAnim;i++){
                const char* an=fp.animName(i);
                char lab[160];
                if(an&&an[0]) snprintf(lab,sizeof lab,"%s##a%d",an,i);
                else snprintf(lab,sizeof lab,"动画 %d##a%d",i,i);
                bool sel=(i==cur);
                if(ImGui::Selectable(lab,sel)){fp.selectAnim(i);changed=true;}
                if(sel) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
    }

    ImGui::End();
    ImGui::PopStyleColor(12);
    ImGui::PopStyleVar(4);

    // 面板交互期间保持渲染循环活跃(脏标志优化下避免拖动卡顿)
    // ⚠禁用setPanelResident: 它会置residentMode=true, 后台窗口时键盘输入
    // 全灭(input_handler #1813 前台守卫) → WASD失效(#2055 R4根因)
    if(changed||isMouseOnFbx3DPanel((float)v.lastMouseX,(float)v.lastMouseY)){
        v.needsUpdate=true;
    }
}
