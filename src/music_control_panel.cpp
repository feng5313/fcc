// ============================================================================
// fcc — 音乐播放控制面板 (ImGui)
// 参照视频控制面板，适配音乐播放场景
// 包含音乐列表按钮和弹出选歌小窗，列表循环
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS
#include "music_control_panel.h"
#include "input_core.h"  // (#3049) 统一事件系统: 鼠标键电平单一真值
#include "video_control_panel.h"   // (#2945) mediaPanelLayerAgainstFilmstrip
#include "viewer.h"
#include "config.h"
#include "file_write_guard.h"
#include "media_api.h"
#include "image_ops.h"
#include "image_list.h"
#include "platform_win32.h"
#include "input_handler.h" // applyResidentMode
#include "log.h"
#include "i18n.h"
#include "keybind_system.h"
#include "fcc_version.h"
#include "settings_ui.h"    // openSettingsToAbout: 面板应用名+版本点击入口
#include "font_registry.h"
#include "text_encoding.h"   // CUE/LRC 编码自动检测（系统ANSI+UTF-8）
#include "plugins/plugin_host.h"
#include "watchdog.h"  // ModalDialogGuard: 模态对话框期间代打主线程心跳(防误报"卡死")
#include "ui_theme.h"   // 媒体面板主题色
#include "ui_slider.h"  // 统一滑条控件(#2679): 微调步进=10幂 + 数值归整到步进倍数

#ifdef _WIN32
#include <commdlg.h>
#endif

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <cstring>
#include <vector>
#include <fstream>
#include <mutex>
#include <atomic>
#include <thread>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// ── 状态 ──
static float s_alpha = 0.0f;
static float s_lastMX = 0, s_lastMY = 0;
static double s_lastMoveT = 0;
static float s_pX=0, s_pY=0, s_pW=0, s_pH=0;
// 音乐默认列表循环
static int s_loopMode = 2;       // 0=不循环, 1=文件循环, 2=列表循环
static bool s_loopApplied = false;
static bool s_seeking = false;
static double s_seekTarget = 0;
static int s_seekHoldFrames = 0;
static bool s_listPopupOpen = false;

// 歌词显示开关（默认开启）
static bool s_lyricsVisible = true;

// 弹出框矩形跟踪（用于输入拦截）
static float s_popupX=0, s_popupY=0, s_popupW=0, s_popupH=0;
static bool s_popupRectValid = false;

// 延迟打开封面文件选择对话框
static bool s_pendingCoverFileDlg = false;

// 延迟保存内嵌封面（后台线程）
static bool s_pendingSaveEmbeddedCover = false;
static std::atomic<int> s_coverSaveResult{0}; // 0=未完成, 1=成功, -1=失败
static std::mutex s_coverSaveMsgMutex;
static std::string s_coverSaveMsg;

// 歌词下载实现在 lua/lrc_download.lua。
// 下载完成后的歌词重建经 plugins().consumeRebuildLyrics()（见 renderMusicControlPanel 开头）。

// 延迟保存内嵌歌词
static bool s_pendingSaveEmbeddedLyrics = false;
// 后台保存结果反馈（线程安全：后台线程写原子flag+string，主线程读取并清零）
static std::atomic<int> s_saveEmbeddedResult{0}; // 0=未完成, 1=成功, -1=失败
static std::mutex s_saveEmbeddedMsgMutex;
static std::string s_saveEmbeddedMsg;

// 封面按钮屏幕位置（用于弹出框居中基准）
static float s_coverBtnX = 0, s_coverBtnW = 0;

// 面板操作后自动进入速退关闭(驻留)
static void setPanelResident(ViewerState& v){
    if(!v.residentMode){
        applyResidentMode(true);
        v.showToast(_("速退模式: 关"));
    }
}

static void fmtTime(double sec, char* buf, int sz) {
    if (sec<0) sec=0;
    int m=(int)(sec/60), s=(int)sec%60;
    if (m >= 60) {
        int h=m/60; m%=60;
        snprintf(buf, sz, "%d:%02d:%02d", h, m, s);
    } else {
        snprintf(buf, sz, "%d:%02d", m, s);
    }
}

static ImU32 cIc(int a){return mpIcon(a);}
static ImU32 cIcHi(int a){return mpIconHi(a);}
static ImU32 cHov(int a){return mpHov(a);}
static ImU32 cAct(int a){return mpAct(a);}

enum IC{IC_Play,IC_Pause,IC_Prev,IC_Next,IC_RW,IC_FF,
        IC_LoopNone,IC_LoopFile,IC_LoopList,IC_Volume,IC_Mute,IC_List,
        IC_Lyrics,IC_Cover,IC_AirWave,IC_EQ};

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

    auto P=[&](float sx,float sy)->ImVec2{
        return {cx+(sx-12.0f)/12.0f*s, cy+(sy-12.0f)/12.0f*s};
    };
    auto tri=[&](float ox,float oy,bool r){
        float h=s*0.75f;
        if(r) dl->AddTriangleFilled({ox-s*0.5f,oy-h},{ox-s*0.5f,oy+h},{ox+s*0.6f,oy},col);
        else  dl->AddTriangleFilled({ox+s*0.5f,oy-h},{ox+s*0.5f,oy+h},{ox-s*0.6f,oy},col);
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
    case IC_LoopNone:
    case IC_LoopFile:
    case IC_LoopList:{
        dl->AddTriangleFilled(P(21,6),P(17,2),P(17,10),col);
        dl->AddQuadFilled(P(5,5),P(17.15,5),P(17.15,7),P(5,7),col);
        dl->AddQuadFilled(P(5,7),P(7,7),P(7,11),P(5,11),col);
        dl->AddTriangleFilled(P(3,18),P(7,14),P(7,22),col);
        dl->AddQuadFilled(P(6.85,17),P(19,17),P(19,19),P(6.85,19),col);
        dl->AddQuadFilled(P(17,13),P(19,13),P(19,17),P(17,17),col);
        if(ic==IC_LoopFile){
            float tk=s*0.085f;
            dl->AddLine(P(12,9),P(12,15),col,tk);
        }
        if(ic==IC_LoopNone){
            ImU32 red=IM_COL32(255,90,90,a);
            dl->AddLine(P(5,19),P(19,5),red,s*0.13f);
        }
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
    case IC_List:{
        // Material Design "queue_music"：三横线 + 音符
        float s2=s*1.2f;
        auto PL=[&](float sx,float sy)->ImVec2{
            return {cx+(sx-12.0f)/12.0f*s2, cy+(sy-12.0f)/12.0f*s2};
        };
        float tk=s2*0.10f;
        // 三条横线（左侧）
        dl->AddLine(PL(4,7),PL(12,7),col,tk);
        dl->AddLine(PL(4,12),PL(12,12),col,tk);
        dl->AddLine(PL(4,17),PL(12,17),col,tk);
        // 音符竖线（右侧）
        dl->AddLine(PL(17,6),PL(17,18),col,tk);
        // 音符顶部横线（旗）
        dl->AddLine(PL(17,6),PL(20,6),col,tk);
        // 音符头部（椭圆）
        dl->AddEllipseFilled(PL(15,18),{s2*0.18f,s2*0.14f},col,6);
        break;
    }
    case IC_Lyrics:{
        // 歌词图标：中间三个大点（横向撑满），下方三个小点
        float s2=s*1.35f;                  // 缩小10%（原1.5f→1.35f）
        float bigR = s2 * 0.16f;           // 大点半径
        float smallR = s2 * 0.09f;         // 小点半径
        float spreadBig = s2 * 0.55f;      // 大点横向间距（撑满按钮）
        float spreadSmall = s2 * 0.55f * 0.67f; // 小点间距缩小33%
        float yTop = cy - s2 * 0.10f + 1.0f;
        float yBot = cy + s2 * 0.30f + 1.0f;
        // 三个大点
        for(int i=0;i<3;i++){
            float dx = (i-1)*spreadBig;
            dl->AddCircleFilled({cx+dx, yTop}, bigR, col, 8);
        }
        // 三个小点
        for(int i=0;i<3;i++){
            float dx = (i-1)*spreadSmall;
            dl->AddCircleFilled({cx+dx, yBot}, smallR, col, 6);
        }
        break;
    }
    case IC_Cover:{
        // 封面图标：图片框 + 山 + 太阳
        float s2=s*1.25f;
        auto PC=[&](float sx,float sy)->ImVec2{
            return {cx+(sx-12.0f)/12.0f*s2, cy+(sy-12.0f)/12.0f*s2};
        };
        float tk=s2*0.09f;
        // 外框
        dl->AddRect(PC(5,4),PC(19,20),col,0.0f,tk,0);
        // 太阳（右上小圆）
        dl->AddCircleFilled(PC(15,8),s2*0.10f,col,6);
        // 山峰（两个三角形）
        dl->AddTriangleFilled(PC(6,19),PC(10,13),PC(13,19),col);
        dl->AddTriangleFilled(PC(10,19),PC(14,11),PC(18,19),col);
        break;
    }
    case IC_AirWave:{
        // 声浪图标：三条波浪线(从左到右, 由小到大)
        float s2=s*1.3f;
        float tk=s2*0.09f;
        for(int row=0;row<3;row++){
            float yOff=(row-1)*s2*0.28f;
            float amp=s2*(0.06f+row*0.04f);
            int segs=12;
            ImVec2 prev={cx-s2*0.6f, cy+yOff};
            for(int i=1;i<=segs;i++){
                float t=(float)i/segs;
                float x=cx-s2*0.6f+t*s2*1.2f;
                float y=cy+yOff+sinf(t*3.14159f*3.0f)*amp;
                dl->AddLine(prev,{x,y},col,tk);
                prev={x,y};
            }
        }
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

// 进度条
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
    float topY=p.y+5, btm=p.y+sz.y-4;
    dl->AddTriangleFilled({p.x+1,btm},{p.x+sz.x-1,topY},{p.x+sz.x-1,btm},mpTrack(a));
    float fx=p.x+1+(sz.x-2)*ratio;
    float fillTopY=btm-(btm-topY)*ratio;
    if(ratio>0.01f)
        dl->AddTriangleFilled({p.x+1,btm},{fx,fillTopY},{fx,btm},mpTrackFill(a));
    if(held){
        float mx=ImGui::GetIO().MousePos.x;
        float nr=std::clamp((mx-p.x-1)/(sz.x-2),0.0f,1.0f);
        int nv=(int)(nr*100);
        if(nv!=vol&&outVol){*outVol=nv;return true;}
    }
    return false;
}

void musicControlPanelRect(float&ox,float&oy,float&ow,float&oh){ox=s_pX;oy=s_pY;ow=s_pW;oh=s_pH;}
bool musicControlPanelVisible(){return s_alpha>0.01f;}
bool isMouseOnMusicPopup(float mx,float my){
    if(!s_popupRectValid) return false;
    return mx>=s_popupX && mx<=s_popupX+s_popupW &&
           my>=s_popupY && my<=s_popupY+s_popupH;
}

void forceHideMusicControlPanel(){
    s_alpha=0;
    s_loopApplied=false;
    s_listPopupOpen=false;
    s_popupRectValid=false;
    // 关闭所有可能的弹出框 — 泵阶段(ImGui帧外)CurrentWindow=null,
    // IsPopupOpen会解引用空窗口 → 仅在ImGui帧内才关popup
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (g && g->CurrentWindow && ImGui::IsPopupOpen("##meqpop"))
        ImGui::CloseCurrentPopup();
}

// 收集所有音乐文件索引（带缓存，避免每帧遍历）
static std::vector<int> s_cachedMusicIndices;
static size_t s_cachedImageListSize = 0;

static const std::vector<int>& getMusicIndices() {
    auto& v = g_viewer;
    size_t curSize = v.images.size();
    if (s_cachedImageListSize != curSize) {
        // 列表变化时重新扫描
        s_cachedImageListSize = curSize;
        s_cachedMusicIndices.clear();
        int n = (int)curSize;
        for (int i = 0; i < n; i++) {
            if (ImageList::isMusicFile(v.images.entry(i).path))
                s_cachedMusicIndices.push_back(i);
        }
    }
    return s_cachedMusicIndices;
}

// ── CUE 曲目数据 ──
struct CueTrack { std::string title; double startTime; };
static std::vector<CueTrack> s_cueTracks;
static std::string s_cueParsedPath;

// 检测路径是否为 CUE 文件
static bool isCueFile(const char* path) {
    size_t sl = strlen(path);
    return sl >= 4 && (path[sl-4]=='.' && (path[sl-3]=='c'||path[sl-3]=='C') &&
           (path[sl-2]=='u'||path[sl-2]=='U') && (path[sl-1]=='e'||path[sl-1]=='E'));
}

// 解析 CUE 文本文件（纯文本，不依赖 mpv/libmpv）
// 编码自动检测 — BOM(UTF-8/UTF-16) / 严格UTF-8验证 / 系统ANSI代码页(GetACP)
static void parseCueFile(const std::string& cuePath) {
    s_cueParsedPath = cuePath;
    s_cueTracks.clear();
    std::string content;
    if (!textReadFileAuto(cuePath, content)) return;
    const char* p = content.c_str();  // textReadFileAuto 已去 BOM 并转 UTF-8
    CueTrack cur;
    bool inTrack = false;
    const char* line = p;
    while (*line) {
        const char* eol = line;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        const char* s = line;
        while (s < eol && (*s==' '||*s=='\t')) s++;
        const char* e = eol;
        while (e > s && (e[-1]==' '||e[-1]=='\t'||e[-1]=='\r')) e--;
        if ((int)(e - s) >= 5 && (_strnicmp(s, "TRACK", 5) == 0)) {
            if (inTrack) s_cueTracks.push_back(cur);
            cur = CueTrack{};
            inTrack = true;
        } else if ((int)(e - s) >= 5 && (_strnicmp(s, "TITLE", 5) == 0) && inTrack) {
            const char* q1 = (const char*)memchr(s + 5, '"', e - s - 5);
            if (q1 && q1 < e) {
                const char* q2 = (const char*)memchr(q1 + 1, '"', e - q1 - 1);
                if (q2) cur.title.assign(q1 + 1, q2);
            }
        } else if ((int)(e - s) >= 5 && (_strnicmp(s, "INDEX", 5) == 0) && inTrack) {
            // 解析 INDEX NN MM:SS:FF
            const char* sp = s + 5;
            while (sp < e && (*sp==' '||*sp=='\t')) sp++;
            while (sp < e && *sp >= '0' && *sp <= '9') sp++; // 跳过 index 编号
            while (sp < e && (*sp==' '||*sp=='\t')) sp++;
            int mm = 0, ss = 0, ff = 0;
            if (sp < e) {
                const char* c = sp;
                while (c < e && *c >= '0' && *c <= '9') { mm = mm * 10 + (*c - '0'); c++; }
                if (c < e && *c == ':') { c++; while (c < e && *c >= '0' && *c <= '9') { ss = ss * 10 + (*c - '0'); c++; } }
                if (c < e && *c == ':') { c++; while (c < e && *c >= '0' && *c <= '9') { ff = ff * 10 + (*c - '0'); c++; } }
                cur.startTime = mm * 60.0 + ss + ff / 75.0;
            }
        }
        line = eol;
        while (*line == '\n' || *line == '\r') line++;
    }
    if (inTrack) s_cueTracks.push_back(cur);
}

// 获取当前播放位置对应的 CUE 曲目索引（-1=未匹配）
static int cueCurrentTrack() {
    if (s_cueTracks.empty()) return -1;
    double pos = media::position();
    for (int i = (int)s_cueTracks.size() - 1; i >= 0; i--) {
        if (pos >= s_cueTracks[i].startTime - 0.1) return i;
    }
    return 0; // 在第一首之前也算第一首
}

// 获取曲目结束时间（下一曲的起始时间，或 CD 总时长）
static double cueTrackEnd(int idx) {
    if (idx + 1 < (int)s_cueTracks.size()) return s_cueTracks[idx + 1].startTime;
    return media::duration(); // 最后一首，结束时间为总时长
}

// 确保 CUE 已解析（如路径变化则重新解析）
static void ensureCueParsed(const std::string& source) {
    if (isCueFile(source.c_str()) && s_cueParsedPath != source) {
        parseCueFile(source);
    }
}

// 跳转到指定方向的音乐文件（CUE 模式下在曲目间导航）
static void skipMusic(int direction) {
    auto& v = g_viewer;
    const auto& musicIdx = getMusicIndices();
    if (musicIdx.empty()) { showImageSkipSmall(direction); return; }
    int curIdx = v.images.currentIndex();
    // 找到当前在音乐列表中的位置
    int pos = -1;
    for (int i = 0; i < (int)musicIdx.size(); i++) {
        if (musicIdx[i] == curIdx) { pos = i; break; }
    }
    dbgPrint("[音乐面板] skipMusic(%d): curIdx=%d musicListPos=%d listSize=%d currentSource=%s\n",
             direction, curIdx, pos, (int)musicIdx.size(), v.currentSource.c_str());
    if (pos < 0) { // 当前不是音乐文件，直接播放第一个
        dbgPrint("[音乐面板] skipMusic: 当前文件不在音乐列表中，播放第一个\n");
        showImage(musicIdx[0]);
        return;
    }
    int n = (int)musicIdx.size();
    int nextPos = ((pos + direction) % n + n) % n;
    // (#2410) 单首列表跳曲: showImage 同图幂等跳过(不重载媒体, 无音乐
    // 重播分支) → 直接 seek(0)+续播当前曲。覆盖列表循环 eof 自动跳与
    // 用户点"下一首"(下一首=自己=从头播)。
    if (nextPos == pos && media::available()) {
        dbgPrint("[音乐面板] skipMusic: 单首列表, 重播当前曲\n");
        media::seek(0);
        media::setPaused(false);
        v.needsUpdate = true;
        return;
    }
    dbgPrint("[音乐面板] skipMusic: 从 pos=%d 跳到 pos=%d (idx=%d) path=%s\n",
             pos, nextPos, musicIdx[nextPos], v.images.source(musicIdx[nextPos]).c_str());
    showImage(musicIdx[nextPos]);
}

// CUE 曲目导航：在当前 CUE 文件内跳转曲目
static void cueSkipTrack(int direction) {
    if (s_cueTracks.empty()) return;
    int curT = cueCurrentTrack();
    if (curT < 0) curT = 0;
    int nextT = curT + direction;
    if (nextT < 0) {
        // 已是第一首，向前跳到上一个音乐文件
        skipMusic(-1);
        return;
    }
    if (nextT >= (int)s_cueTracks.size()) {
        // 已是最后一首，向后跳到下一个音乐文件
        skipMusic(1);
        return;
    }
    media::seek(s_cueTracks[nextT].startTime);
    auto& v = g_viewer;
    v.needsUpdate = true;
    setPanelResident(v);
}

bool renderMusicControlPanel() {
    auto& v=g_viewer;
    // 非动画fcp内嵌音频(fcpAudioActive+!fcpAudioAnimMode)→音乐面板控制
    bool fcpAudioCtx = v.fcpAudioActive && !v.fcpAudioAnimMode;
    // #2269 面板不等mpv: isMusic即显示(文件名/按钮/歌词不依赖播放器;
    // 进度/时长等 media:: 调用内部判handle空安全返回0). fcp音频场景
    // 保持原 available 条件(其语义依赖媒体会话存在)
    bool isMedia = v.isMusic || (fcpAudioCtx && media::available());
    if(!isMedia){s_alpha=0;s_loopApplied=false;s_listPopupOpen=false;s_popupRectValid=false;return false;}

    // 重置弹出框跟踪（在渲染过程中重新设置）
    s_popupRectValid = false;

    // ── 消费插件发起的歌词重建请求（如 lrc_download.lua 下载完成）──
    // rebuild_lyrics(host API) 只入队；此处主线程消费，保证 MusicLyrics 线程安全。
    {
        auto requests = plugins().consumeRebuildLyrics();
        for (const auto& path : requests) {
            if (path.empty()) continue;
            if (path == v.currentSource) {
                media::musicLyricsBuildForce(path);  // #2269 下载完成强制重建(绕过幂等)
                s_lyricsVisible = true;  // 确保歌词显示（与原下载轮询块行为一致）
                v.needsUpdate = true;
            }
            // 非当前文件的请求（切歌后遗留）直接丢弃：切歌时 showImage 会自然重建
        }
    }

    // ── CUE 曲目支持：解析 CUE 文件，计算当前曲目信息 ──
    std::string curSource = v.currentSource;
    ensureCueParsed(curSource);
    bool cueActive = isCueFile(curSource.c_str()) && !s_cueTracks.empty();
    int cueCurT = cueActive ? cueCurrentTrack() : -1;
    double cueTrackStart = (cueActive && cueCurT >= 0) ? s_cueTracks[cueCurT].startTime : 0;
    double cueTrackDur = (cueActive && cueCurT >= 0) ? (cueTrackEnd(cueCurT) - cueTrackStart) : 0;

    // 文件切换时重新应用循环模式（showImage 中 setLoop(false) 重置了 m_loop）
    // fcp音频保持循环(setLoop(true)已由播放处置位, 面板循环模式不覆盖)
    static std::string s_lastAppliedSource;
    if((!s_loopApplied || s_lastAppliedSource != curSource) && !fcpAudioCtx
       && media::available()){  // #2269 面板先行: mpv未就绪不apply(防no-op吞设置)
        media::setLoop(s_loopMode==1);
        media::setAudioBalance(g_config.audioBalance);
        media::setEqualizer(EQ_BAND_FREQS, g_config.eqGains, EQ_BAND_COUNT);
        s_loopApplied=true;
        s_lastAppliedSource = curSource;
    }

    // 列表循环模式：音乐结束时自动跳到下一首
    // 使用 eof-reached 属性（可靠检测 keep-open 暂停的 EOF），辅以位置检测
    // fcp非动画音频(图片语义)不参与列表循环跳转 — 图片常驻, 音频循环播
    static double s_lastSkipTime = -10.0;
    static double s_lastStatusLog = -10.0;
    static double s_lastCueTrackJump = -10.0;
    if(s_loopMode==2 && !fcpAudioCtx){
        double dur=media::duration();
        double pos=media::position();
        bool eof = media::eofReached();
        bool atEnd = eof || (dur>0 && pos>=dur-0.1 && !media::isPaused());
        // 每秒输出一次状态用于调试
        if(dur > 0 && pos > dur - 3.0 && (v.currentTime - s_lastStatusLog) > 1.0) {
            s_lastStatusLog = v.currentTime;
            dbgPrint("[音乐面板] 状态: eof=%d pos=%.2f dur=%.2f paused=%d atEnd=%d\n",
                     (int)eof, pos, dur, (int)media::isPaused(), (int)atEnd);
        }
        if(cueActive && cueCurT >= 0){
            // ── CUE 模式：曲目结束时自动跳入下一首 ──
            double trackEnd = cueTrackEnd(cueCurT);
            bool trackFinished = (cueCurT < (int)s_cueTracks.size()-1)
                ? (pos >= trackEnd - 0.05 && !media::isPaused())
                : atEnd; // 最后一首用 atEnd
            if(trackFinished && !v.pendingVideoInit && (v.currentTime - s_lastCueTrackJump) > 0.3){
                s_lastCueTrackJump = v.currentTime;
                if(cueCurT < (int)s_cueTracks.size()-1){
                    int nextT = cueCurT + 1;
                    media::seek(s_cueTracks[nextT].startTime);
                    dbgPrint("[CUE] 曲目 %d 结束，自动跳入曲目 %d @ %.2f\n", cueCurT+1, nextT+1, s_cueTracks[nextT].startTime);
                } else {
                    // CUE 最后一首结束，跳到下一个音乐文件
                    dbgPrint("[CUE] 最后曲目结束，跳到下一首音乐文件\n");
                    media::setLoop(false);
                    skipMusic(1);
                    s_loopApplied = false;
                }
            }
        } else if(atEnd
           && !v.pendingVideoInit  // 有异步加载在等待时不重复跳，防止绕回同一首
           && (v.currentTime - s_lastSkipTime) > 0.5){
            s_lastSkipTime = v.currentTime;
            // skipMusic 前强制设 loop=false：防止 promote 时从旧槽继承错误的 loop=true
            media::setLoop(false);
            dbgPrint("[音乐面板] 列表循环：当前歌曲结束(eof=%d,pos=%.2f,dur=%.2f)，跳到下一首\n",
                     (int)eof, pos, dur);
            skipMusic(1);
            s_loopApplied = false; // 强制下一帧重新 apply loop（确保新文件 loop-file=no）
        }
    }
    // 不循环模式：结束时暂停(fcp音频循环播不适用—图片语义)
    if(s_loopMode==0 && !fcpAudioCtx){
        double dur=media::duration();
        double pos=media::position();
        bool atEnd = media::eofReached() || (dur>0 && pos>=dur-0.1 && !media::isPaused());
        // CUE 模式下，非最后一首仍自动跳曲目
        if(cueActive && cueCurT >= 0 && cueCurT < (int)s_cueTracks.size()-1){
            double trackEnd = cueTrackEnd(cueCurT);
            if(pos >= trackEnd - 0.05 && !media::isPaused()
               && (v.currentTime - s_lastCueTrackJump) > 0.3){
                s_lastCueTrackJump = v.currentTime;
                media::seek(s_cueTracks[cueCurT+1].startTime);
                dbgPrint("[CUE] 不循环模式: 曲目 %d 结束，自动跳入曲目 %d\n", cueCurT+1, cueCurT+2);
            }
        } else if(atEnd
           && (v.currentTime - s_lastSkipTime) > 0.5){
            s_lastSkipTime = v.currentTime;
            media::setPaused(true);
        }
    }

    // 计算面板位置（紧贴3D渲染的图片底部）
    // 3D渲染中心 = (screenW/2 + offsetX, screenH/2 + offsetY)
    // 任意角度旋转（含非90°微调、旋转动画中）下封面实际显示为旋转矩形，
    // 用其屏幕 AABB 定位：面板贴 AABB 底部、宽度=min(AABB宽, 屏幕宽)
    float aabbX, aabbY, aabbW, aabbH;
    v.displayQuadAABB(aabbX, aabbY, aabbW, aabbH);
    float panelX=aabbX, panelW=std::min(aabbW,(float)v.screenW);
    float panelY=aabbY+aabbH;
    float panelH=(float)dpii(g_config.videoPanelHeight);

    if(panelY+panelH>v.screenH) panelY=v.screenH-panelH;
    if(panelY<0) panelY=0;
    if(panelX<0){panelW+=panelX;panelX=0;}
    if(panelX+panelW>v.screenW) panelW=v.screenW-panelX;
    // 无任何面板最小宽度限制：跟随图片宽度自然缩小

    s_pX=panelX; s_pY=panelY; s_pW=panelW; s_pH=panelH;

    float mx=(float)v.lastMouseX, my=(float)v.lastMouseY;
    float trigTop=panelY-panelH*0.8f;
    bool mouseInTrig=(mx>=panelX&&mx<=panelX+panelW&&my>=trigTop&&my<=panelY+panelH);

    if(std::abs(mx-s_lastMX)>1||std::abs(my-s_lastMY)>1) s_lastMoveT=v.currentTime;
    s_lastMX=mx; s_lastMY=my;

    // 音乐面板默认不自动隐藏（可配置），拖动图片时也不隐藏
    // 全屏模式、或图片区域底部抵达屏幕底部/下方（面板钳制到屏幕底遮挡画面）时
    // 始终自动隐藏，忽略配置；鼠标移到屏幕底部触发区唤出
    bool imgBottomAtScreen = (aabbY + aabbH) >= v.screenH - 0.5f;
    bool shouldShow;
    if (v.musicFullscreen || imgBottomAtScreen || g_config.musicPanelAutoHide) {
        bool lmbDown = inputcore::mouseDown(VK_LBUTTON);  // (#3049) 统一核心电平
        shouldShow = mouseInTrig && !lmbDown;
    } else {
        shouldShow = true; // 默认始终显示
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

    static bool s_listPopupPrev=false;

    float alpha=s_alpha;
    int a=(int)(255*alpha);

    bool invisible = (s_alpha < 0.01f) && !s_listPopupPrev;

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

    ImGui::Begin("##mpanel", nullptr, panelFlags);

    // (#2945) 全屏或图片区域贴屏幕底部时，控制面板由底部悬停唤出 →
    // 显示在预览条缩略图上层; 其余情况(常显面板)排在预览条下层。
    mediaPanelLayerAgainstFilmstrip((v.musicFullscreen || imgBottomAtScreen) && shouldShow);

    if(invisible){
        ImGui::End();
        ImGui::PopStyleVar(4);
        return false;
    }

    s_listPopupPrev = ImGui::IsPopupOpen("##mlistpop") || ImGui::IsPopupOpen("##mcoverpop") || ImGui::IsPopupOpen("##meqpop");

    if(s_listPopupPrev){
        s_alpha=1.0f;
        s_lastMoveT=v.currentTime;
        a=255; alpha=1.0f;
    }

    ImDrawList* dl=ImGui::GetWindowDrawList();

    // 背景
    dl->AddRectFilled({panelX,panelY},{panelX+panelW,panelY+panelH},mpPanelBg((int)(220*alpha)));
    dl->AddLine({panelX,panelY},{panelX+panelW,panelY},mpBorder((int)(120*alpha)),1.0f);

    // ── 进度条 ──
    float progY=panelY+3, progH=3, progPad=8;
    float progW=panelW-progPad*2;

    double dur=media::duration();
    double realPos=media::position();

    // CUE 模式：进度条/时间显示基于当前曲目
    double displayDur, displayPosBase;
    if(cueActive && cueCurT >= 0){
        displayDur = cueTrackDur;
        displayPosBase = cueTrackStart; // 减去曲目起始偏移得到曲内位置
    } else {
        displayDur = dur;
        displayPosBase = 0;
    }

    double curPos; // 曲内相对位置
    if(s_seeking){
        curPos=s_seekTarget;
    } else if(s_seekHoldFrames>0){
        curPos=s_seekTarget;
        s_seekHoldFrames--;
        double realRel = realPos - displayPosBase;
        if(std::abs(realRel-s_seekTarget)<0.5) s_seekHoldFrames=0;
    } else {
        curPos=realPos - displayPosBase;
        if(curPos < 0) curPos = 0;
    }

    ImGui::SetCursorScreenPos({panelX+progPad,progY});
    double seekVal=-1;
    if(seekBar("##msk",{progW,progH},curPos,displayDur,a,&seekVal)){
        s_seeking=true; s_seekTarget=seekVal; setPanelResident(v);
    }
    if(s_seeking&&!ImGui::IsMouseDown(ImGuiMouseButton_Left)){
        // CUE 模式：实际 seek 目标 = 曲目起始 + 曲内偏移
        double actualSeek = cueActive ? (displayPosBase + s_seekTarget) : s_seekTarget;
        media::seek(actualSeek);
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
    bool paused=media::isPaused();

    // ── 应用名+版本号 ──
    std::string langCode = I18n::instance().currentLanguageCode();
    const char* appName;
    if (langCode == "zh_CN") appName = "风吹吹";
    else appName = "FCC";
    const char* appVer = FCC_VERSION_STR;

    ImGui::PushFont(nullptr, fontApp);
    float appNameW = ImGui::CalcTextSize(appName).x;
    ImGui::PopFont();
    ImGui::PushFont(nullptr, fontVer);
    float appVerW = ImGui::CalcTextSize(appVer).x;
    ImGui::PopFont();
    float appGap = ImGui::CalcTextSize(" ").x;
    float appVerTotalW = appNameW + appGap + appVerW + 8.0f;

    // ── 预计算各段宽度 ──
    float volW=std::min(50.0f, std::max(30.0f, panelW*0.08f));
    float pbS=btnS;
    char t1[16],t2[16],tf[48]; fmtTime(curPos,t1,sizeof(t1)); fmtTime(displayDur,t2,sizeof(t2));
    snprintf(tf,sizeof(tf),"%s/%s",t1,t2);
    ImGui::PushFont(nullptr, fontBase);
    ImFont* font=ImGui::GetFont();
    float fs=ImGui::GetFontSize();
    ImVec2 ts=font->CalcTextSizeA(fs,FLT_MAX,0.0f,tf);
    float timeW=ts.x+8;
    float fs2spd=fs;
    ImVec2 maxSz=font->CalcTextSizeA(fs2spd,FLT_MAX,0.0f,"0.25x");
    float spdBtnW=maxSz.x+16;
    float powerBtnW = pbS;
    float fs2=fs;
    float appX = panelX + 8.0f;
    float btnAreaW = panelX + panelW - 8.0f - appX;

    // ══ 数据驱动响应式布局 ══
    // 隐藏优先级：均衡器(0.5) > 文件名(0) > 倍率(1) > 时间(2) > 快进快退(3) > 上一首下一首(4) > 循环(5) > 封面(6) > 歌词(6.5) > 声浪(7) > 音量(8) > 静音(9) > 列表(10) > 应用名(11) > 所有空白(消除gap) > 播放/暂停(12) > 电源(永不隐藏)
    struct Elem { float prio; float baseW; int gapCount; bool show; };
    Elem elems[] = {
        {3, btnS*2, 2, true},          // RW+FF
        {4, btnS*2, 2, true},          // Prev+Next (看图模式启用切换图片)
        {1, spdBtnW, 1, true},         // Speed
        {2, timeW, 2, true},           // Time
        {5, btnS, 1, true},            // Loop
        {6, pbS, 1, !fcpAudioCtx},     // Cover (非动画fcp音频上下文禁用封面)
        {6.5f, pbS, 1, !fcpAudioCtx}, // Lyrics (非动画fcp音频上下文禁用歌词)
        {7, pbS, 1, true},             // AirWave (在歌词右侧)
        {8, volW, 1, true},            // Volume
        {0.5f, pbS, 1, true},          // EQ (隐藏优先级最高=最先隐藏, 在静音左侧)
        {9, pbS, 1, true},             // Mute
        {10, pbS+8.0f, 1, !fcpAudioCtx},// List (fcp音频上下文禁用音乐列表切换)
        {11, appVerTotalW, 0, true},   // App name+version
        {12, pbS, 1, true},            // Play/Pause (最后隐藏)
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

    // 阶段1：贪心隐藏普通元素 (prio 1~11, 含0.5步进)
    float prios[] = {1,2,3,4,5,6,6.5f,7,8,9,10,11};
    for(int pi=0; pi<12; pi++){
        if(visWidth(gap) <= btnAreaW) break;
        for(auto& e : elems) if(e.prio==prios[pi]){ e.show=false; break; }
    }

    // 阶段2：消除所有空白间隙（逐步减小gap到0）
    if(visWidth(gap) > btnAreaW) {
        if(visWidth(0) <= btnAreaW) {
            float lo=0, hi=gap;
            for(int i=0;i<12;i++){ float mid=(lo+hi)*0.5f; if(visWidth(mid)<=btnAreaW) lo=mid; else hi=mid; }
            gap=lo;
        } else { gap=0; }
    }

    // 阶段3：隐藏播放/暂停 (prio 12)
    if(visWidth(gap) > btnAreaW) {
        for(auto& e : elems) if(e.prio==12){ e.show=false; break; }
    }

    // 文件名可见宽度（showFname 已决定，不再重新评估）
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

    // 提取可见性到命名变量（清晰可读）
    bool showRwFf    = elems[0].show;
    bool showPrevNext= elems[1].show;
    bool showSpeed   = elems[2].show;
    bool showTime    = elems[3].show;
    bool showLoop    = elems[4].show;
    bool showCover   = elems[5].show;
    bool showLyrics  = elems[6].show;
    bool showAirWave = elems[7].show;
    bool showVolume  = elems[8].show;
    bool showEQ      = elems[9].show;
    bool showMute    = elems[10].show;
    bool showList    = elems[11].show;
    bool showPlay    = elems[13].show;

    // ── 应用名+版本号（点击→设置「关于」页，与信息栏 #10882 同源）──
    if(showAppName) {
        float appY = btnY + btnS * 0.5f;
        float appHitW = appNameW + appGap + appVerW; // 命中宽=实际文本宽(不含尾部留白)
        ImVec2 curSave = ImGui::GetCursorPos();
        ImRect abb({appX,btnY},{appX+appHitW,btnY+btnS});
        ImGui::ItemSize({appHitW,btnS},0);
        ImGuiID aboutId = ImGui::GetID("##mapp_about");
        if(ImGui::ItemAdd(abb,aboutId)){
            bool ahov,aheld;
            bool aclick=ImGui::ButtonBehavior(abb,aboutId,&ahov,&aheld);
            if(ahov) dl->AddRectFilled(abb.Min,abb.Max,IM_COL32(255,255,255,(int)(40*alpha)),3.0f);
            if(aclick){ openSettingsToAbout(); v.needsUpdate=true; setPanelResident(v); }
        }
        ImGui::SetCursorPos(curSave);
        ImGui::PushFont(nullptr, fontApp);
        float appNameH = ImGui::CalcTextSize(appName).y;
        dl->AddText(ImGui::GetFont(), fontApp, {appX, appY - appNameH * 0.5f}, IM_COL32(60, 165, 60, a), appName);
        ImGui::PopFont();
        ImGui::PushFont(nullptr, fontVer);
        float appVerH = ImGui::CalcTextSize(appVer).y;
        dl->AddText(ImGui::GetFont(), fontVer, {appX + appNameW + appGap, appY - appVerH * 0.5f}, mpTextDim2(a), appVer);
        ImGui::PopFont();
    }

    #define DO_BTN(nm,icon,act) { ImGui::SetCursorScreenPos({curX,btnY}); \
        if(iconBtn(nm,icon,{btnS,btnS},a)){act;v.needsUpdate=true;setPanelResident(v);} curX+=btnS+gap; }

    if(showPrevNext) DO_BTN("##mp",IC_Prev,{
        if(fcpAudioCtx) showImageSkipSmall(-1);
        else if(cueActive){
            double trackRel = media::position() - cueTrackStart;
            if(trackRel < 3.0 && cueCurT > 0)
                cueSkipTrack(-1);     // 前3秒 → 跳前一首曲目
            else
                media::seek(cueTrackStart); // 重启当前曲目
        } else skipMusic(-1);
    })
    if(showRwFf) DO_BTN("##mr",IC_RW,media::seekRelative(-5.0))
    // 播放/暂停
    if(showPlay) {
    ImGui::SetCursorScreenPos({curX,btnY});
     if(iconBtn("##mpl",paused?IC_Play:IC_Pause,{pbS,pbS},a,paused)){media::togglePause();v.needsUpdate=true;setPanelResident(v);}
     curX+=pbS+gap;
    }
    if(showRwFf) DO_BTN("##mf",IC_FF,media::seekRelative(5.0))
    if(showPrevNext) DO_BTN("##mn",IC_Next,{
        if(fcpAudioCtx) showImageSkipSmall(1);
        else if(cueActive) cueSkipTrack(1);
        else skipMusic(1);
    })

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
     double cur=media::speed(); int si=3;
     for(int i=0;i<9;i++)if(std::abs(cur-sp[i])<0.01){si=i;break;}
     ImVec2 ssz=font->CalcTextSizeA(fs2spd,FLT_MAX,0.0f,sl[si]);
     ImGuiID sgid=ImGui::GetID("##mspd");
     ImRect sbb({curX,btnY},{curX+spdBtnW,btnY+btnS});
     ImGui::ItemSize({spdBtnW,btnS},0);
     if(ImGui::ItemAdd(sbb,sgid)){
         bool shov,sheld; bool spressed=ImGui::ButtonBehavior(sbb,sgid,&shov,&sheld);
         ImU32 sbg=spressed?cAct(a):(shov?cHov(a):0);
         if(sbg) dl->AddRectFilled(sbb.Min,sbb.Max,sbg,3.0f);
         dl->AddText(font,fs2spd,{curX+(spdBtnW-ssz.x)*0.5f,btnY+btnS*0.5f-ssz.y*0.5f},
                     mpText(a), sl[si]);
         if(spressed) ImGui::OpenPopup("##mspdpop");
     }
     {float itemH=btnS; float popH=itemH*9;
      ImGui::SetNextWindowPos({curX, btnY-popH}); ImGui::SetNextWindowSize({spdBtnW, popH});
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{0,0}); ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
      ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0); ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,0);
      ImGui::PushStyleColor(ImGuiCol_PopupBg,mpPanelBg((int)(220*alpha)));
      if(ImGui::BeginPopup("##mspdpop",ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoScrollbar)){
          {ImRect pr=ImGui::GetCurrentWindow()->Rect();
           s_popupX=pr.Min.x;s_popupY=pr.Min.y;s_popupW=pr.Max.x-pr.Min.x;s_popupH=pr.Max.y-pr.Min.y;s_popupRectValid=true;}
          for(int i=8;i>=0;i--){
              bool isCur=(i==si);
              ImVec2 ipos=ImGui::GetCursorScreenPos();
              ImRect ibb(ipos,{ipos.x+spdBtnW,ipos.y+itemH});
              ImGui::ItemSize({spdBtnW,itemH},0);
              if(ImGui::ItemAdd(ibb,ImGui::GetID(sl[i]))){
                  bool ihov,iheld; bool iclicked=ImGui::ButtonBehavior(ibb,ImGui::GetID(sl[i]),&ihov,&iheld);
                  ImU32 ibg=iclicked?cAct(a):(ihov?cHov(a):0);
                  ImDrawList* idl=ImGui::GetWindowDrawList();
                  if(ibg) idl->AddRectFilled(ibb.Min,ibb.Max,ibg);
                  ImVec2 itsz=font->CalcTextSizeA(fs2spd,FLT_MAX,0.0f,sl[i]);
                  ImU32 icol=isCur?mpTextHi(a):mpText(a);
                  idl->AddText(font,fs2spd,{ibb.Min.x+(spdBtnW-itsz.x)*0.5f,ibb.Min.y+itemH*0.5f-itsz.y*0.5f},icol,sl[i]);
                  if(iclicked){media::setSpeed(sp[i]);v.needsUpdate=true;ImGui::CloseCurrentPopup();setPanelResident(v);}
              }
          }
          ImGui::EndPopup();
      }
      ImGui::PopStyleColor(); ImGui::PopStyleVar(4);}
     curX+=spdBtnW+gap;}

    // ── 循环按钮 ──
    if(showLoop) {
     IC loopIc = (s_loopMode==0)?IC_LoopNone:(s_loopMode==1)?IC_LoopFile:IC_LoopList;
     ImGui::SetCursorScreenPos({curX,btnY});
     if(iconBtn("##mlp",loopIc,{btnS,btnS},a,(s_loopMode>0))){
         s_loopMode=(s_loopMode+1)%3;
         media::setLoop(s_loopMode==1);
         v.needsUpdate=true;setPanelResident(v);
     }
     curX+=btnS+gap;
    }

    // ── 文件名（CUE 模式下显示曲目标题）──
    if(showFname) {
     ImGui::PushFont(nullptr, fontBase);
     ImFont* fnFont=ImGui::GetFont();
     char fname[256];
     if(cueActive && cueCurT >= 0){
         // CUE 模式：显示 "N. 曲目标题"
         const char* tval = s_cueTracks[cueCurT].title.empty() ? _("未知曲目") : s_cueTracks[cueCurT].title.c_str();
         snprintf(fname, sizeof(fname), "%d. %s", cueCurT+1, tval);
     } else {
         const char* src=v.currentSource.c_str();
         const char* slash=strrchr(src,'/');
         const char* bslash=strrchr(src,'\\');
         if(bslash>slash) slash=bslash;
         if(slash) src=slash+1;
         snprintf(fname, sizeof(fname), "%s", src);
     }
     ImVec2 tsz=fnFont->CalcTextSizeA(fontVer,FLT_MAX,0.0f,fname);
     float maxW=fnameMaxW-4;
     char disp[256];
     if(tsz.x<=maxW){ strncpy(disp,fname,sizeof(disp)-1); disp[sizeof(disp)-1]=0; }
     else {
         float ellW=fnFont->CalcTextSizeA(fontVer,FLT_MAX,0.0f,"...").x;
         float avail=maxW-ellW; int len=(int)strlen(fname); int cutBytes=0;
         for(int i=0;i<len;){
             unsigned char c=(unsigned char)fname[i]; int charLen=1;
             if(c>=0xF0)charLen=4; else if(c>=0xE0)charLen=3; else if(c>=0xC0)charLen=2;
             if(i+charLen>len) break;
             char tmp[256]; memcpy(tmp,fname,i+charLen); tmp[i+charLen]=0;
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

     // ── 封面选择 ──
     if(showCover) {
      s_coverBtnX = curX;
      s_coverBtnW = pbS;
      ImGui::SetCursorScreenPos({curX,btnY});
      if(iconBtn("##mcov",IC_Cover,{pbS,pbS},a)){
          ImGui::OpenPopup("##mcoverpop");
          setPanelResident(v);
      }
      curX+=pbS+gap;
     }

    // ── 歌词按钮：始终弹出菜单（歌词开关 + 下载歌词 + 歌词源） ──
    if(showLyrics) {
     ImGui::SetCursorScreenPos({curX,btnY});
     if(iconBtn("##mlyr",IC_Lyrics,{pbS,pbS},s_lyricsVisible?a:(a/2),s_lyricsVisible)){
         ImGui::OpenPopup("##mlyrpop");
         v.needsUpdate=true;setPanelResident(v);
     }
     curX+=pbS+gap;
    }

    // ── 声浪按钮: 点击弹出/关闭声浪面板, 图标状态由声浪开关决定 ──
    if(showAirWave) {
        ImGui::SetCursorScreenPos({curX,btnY});
        bool awOn = g_config.airwaveEnabled;  // 图标亮/暗由声浪开关决定
        if(iconBtn("##maw",IC_AirWave,{pbS,pbS},awOn?a:(a/2),awOn)){
            // 与J键行为一致: 通过config API切换面板
            const auto* api = plugins().hostApi();
            if (api && api->config_get_bool && api->config_set_bool) {
                bool panelOpen = api->config_get_bool("airwavePanelOpen");
                api->config_set_bool("airwavePanelOpen", !panelOpen);
            }
            v.needsUpdate=true;setPanelResident(v);
        }
        curX+=pbS+gap;
    }

    // ── 均衡器 ──
    static float s_eqBtnX = 0, s_eqBtnW = 0; // EQ按钮屏幕位置（用于弹出窗口定位）
    if(showEQ) {
        ImGui::SetCursorScreenPos({curX,btnY});
        s_eqBtnX = curX; s_eqBtnW = pbS;
        if(iconBtn("##meq",IC_EQ,{pbS,pbS},a)){ImGui::OpenPopup("##meqpop");setPanelResident(v);}
        curX+=pbS+gap;
    }

    // ── 静音 ──
    if(showMute) {
     ImGui::SetCursorScreenPos({curX,btnY});
     if(iconBtn("##mmute",(v.videoVolume==0)?IC_Mute:IC_Volume,{pbS,pbS},a,(v.videoVolume==0))) {
         if(v.videoVolume>0){v.mutedVolumeBackup=v.videoVolume;v.videoVolume=0;media::setVolume(0);}
         else{v.videoVolume=v.mutedVolumeBackup>0?v.mutedVolumeBackup:50;media::setVolume(v.videoVolume);}
         v.needsUpdate=true;setPanelResident(v);
     }
     curX+=pbS+gap;
    }
    // ── 音量 ──
    if(showVolume) {
     ImGui::SetCursorScreenPos({curX,btnY});
     {int newVol=-1;
      volTri("##mvt",{volW,pbS},v.videoVolume,a,&newVol);
      if(newVol>=0){v.videoVolume=newVol;media::setVolume(newVol);v.needsUpdate=true;setPanelResident(v);}}
     curX+=volW+gap;
    }
    // ── 列表 ──
    if(showList) {
     curX+=8.0f;
     ImGui::SetCursorScreenPos({curX,btnY});
     if(iconBtn("##ml",IC_List,{pbS,pbS},a)){ImGui::OpenPopup("##mlistpop");setPanelResident(v);}
     curX+=pbS+gap;
    }

    // 电源按钮（红色字体，右对齐，点击退出）看图模式启用退出
    {
        float powerX = panelX + panelW - 8.0f - powerBtnW;
        ImGui::SetCursorScreenPos({powerX, btnY});
        ImGuiWindow* w = ImGui::GetCurrentWindow();
        ImGuiID gid = w->GetID("##mpwr");
        ImRect bb({powerX, btnY}, {powerX + powerBtnW, btnY + pbS});
        ImGui::ItemSize({powerBtnW, pbS}, 0);
        if (ImGui::ItemAdd(bb, gid)) {
            bool hov, held; bool p = ImGui::ButtonBehavior(bb, gid, &hov, &held);
            ImU32 bg = p ? cAct(a) : (hov ? cHov(a) : 0);
            ImDrawList* dl2 = w->DrawList;
            if (bg) dl2->AddRectFilled(bb.Min, bb.Max, bg, 3.0f);
            float cx = bb.GetCenter().x, cy = bb.GetCenter().y;
            float r = pbS * 0.252f;
            ImU32 pwrCol = IM_COL32(178, 56, 56, a);
            int segs = 24;
            for (int i = 0; i < segs; i++) {
                float a0 = -M_PI * 0.375f + M_PI * 1.75f * i / segs;
                float a1 = -M_PI * 0.375f + M_PI * 1.75f * (i + 1) / segs;
                dl2->AddLine({cx + cosf(a0) * r, cy + sinf(a0) * r},
                             {cx + cosf(a1) * r, cy + sinf(a1) * r}, pwrCol, pbS * 0.08f);
            }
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
        if(ImGui::BeginPopup("##meqpop", ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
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
                float balY = ImGui::GetCursorPosY();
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
                // 滑块 (统一实现 uisl): <按钮+滑条+>按钮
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
                uisl::sliderFloat("##meqbal", &balance, -100.0f, 100.0f, so, &sr);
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
                // ±10dB 辅助线
                for (float off : {0.25f, 0.75f}) {
                    dl->AddLine({lineX0, sliderRowScreenY + sliderH * off}, {lineX1, sliderRowScreenY + sliderH * off}, mpSeparator(40), 1.0f);
                }

                // 第一行：10个垂直滑块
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
                    // 正值=绿色, 负值=橙色, 零=灰色
                    ImU32 grabCol = gainInt > 0 ? mpEqPos(230) :
                                   gainInt < 0 ? mpEqNeg(230) :
                                                 mpTextDim2(180);
                    ImU32 grabActiveCol = gainInt > 0 ? mpEqPosHi(255) :
                                         gainInt < 0 ? mpEqNegHi(255) :
                                                       mpTextDim2(200);
                    ImGui::PushStyleColor(ImGuiCol_SliderGrab, grabCol);
                    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, grabActiveCol);
                    char sliderId[8]; snprintf(sliderId, sizeof(sliderId), "##eq%d", i);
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

                // 第二行：增益数值（小号，居中在每个滑块下方）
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

                // 第三行：频率标签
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

    // ── 音乐列表面出小窗 ──
    // CUE 文件：显示曲目列表（TITLE + 起始时间）
    // 其他文件：显示同目录音乐列表
    {
         const auto& musicIdx = getMusicIndices();
         bool useCueTracks = cueActive;
         int numItems = useCueTracks ? (int)s_cueTracks.size() : (int)musicIdx.size();
         if(numItems > 0){
            float popW = (useCueTracks ? 340.0f : 280.0f) * (fontBase / 18.0f); // (#2581) 随面板字号缩放，省略号阈值联动
           float itemH = std::max(24.0f, btnS);
           float popH = std::min(itemH * numItems, itemH * 12.0f);
           float popX = std::clamp(curX + pbS*0.5f - popW*0.5f, panelX + 8.0f, panelX + panelW - popW - 8.0f);
           float popY = btnY - popH - 2;
           if(popY < 0) popY = panelY + panelH + 2;

          ImGui::SetNextWindowPos({popX, popY});
          ImGui::SetNextWindowSize({popW, popH});
          ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{4,2});
          ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
          ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0);
          ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,4);
          ImGui::PushStyleColor(ImGuiCol_PopupBg,mpPopupBg(235));
          if(ImGui::BeginPopup("##mlistpop",ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|
                ImGuiWindowFlags_NoMove)){
              {ImRect pr=ImGui::GetCurrentWindow()->Rect();
               s_popupX=pr.Min.x;s_popupY=pr.Min.y;s_popupW=pr.Max.x-pr.Min.x;s_popupH=pr.Max.y-pr.Min.y;s_popupRectValid=true;}
              ImFont* pfont=ImGui::GetFont();
              float pfs=ImGui::GetFontSize();
              int curIdx = v.images.currentIndex();
              if (useCueTracks) {
                  // ── CUE 曲目列表（直接解析自 CUE 文件）──
                  for (int ti = 0; ti < (int)s_cueTracks.size(); ti++) {
                      auto& track = s_cueTracks[ti];
                      bool isCur = (ti == cueCurT);
                      bool isPlaying = isCur && !paused;
                       char timeStr[16];
                       double trackDur = (ti + 1 < (int)s_cueTracks.size())
                           ? (s_cueTracks[ti+1].startTime - track.startTime)
                           : (media::duration() - track.startTime);
                       if (trackDur < 0) trackDur = 0;
                       int mm = (int)(trackDur / 60);
                       double ss = trackDur - mm * 60;
                       snprintf(timeStr, sizeof(timeStr), "%d:%02d", mm, (int)ss);
                      char label[320];
                      const char* tval = track.title.empty() ? _("未知曲目") : track.title.c_str();
                      snprintf(label, sizeof(label), "%d. %s  (%s)", ti + 1, tval, timeStr);
                      ImVec2 ipos=ImGui::GetCursorScreenPos();
                      ImRect ibb(ipos,{ipos.x+popW-8,ipos.y+itemH});
                      ImGuiID iid=ImGui::GetID((std::string("mcue")+std::to_string(ti)).c_str());
                      ImGui::ItemSize({popW-8,itemH},0);
                      if(ImGui::ItemAdd(ibb,iid)){
                          bool ihov,iheld; bool iclicked=ImGui::ButtonBehavior(ibb,iid,&ihov,&iheld);
                          ImDrawList* idl=ImGui::GetWindowDrawList();
                          ImU32 ibg;
                          if(isCur) ibg=mpSelBg(200);
                          else if(iclicked) ibg=cAct(255);
                          else if(ihov) ibg=cHov(255);
                          else ibg=0;
                          if(ibg) idl->AddRectFilled(ibb.Min,ibb.Max,ibg,2.0f);
                          float iconX = ibb.Min.x + 6;
                          float iconCY = ibb.Min.y + itemH * 0.5f;
                          ImU32 iconCol = isCur ? mpSelFg(255) : mpTextDim(255);
                          if(isPlaying){
                              idl->AddRectFilled({iconX,iconCY-5},{iconX+3,iconCY+5},iconCol);
                              idl->AddRectFilled({iconX+5,iconCY-5},{iconX+8,iconCY+5},iconCol);
                          } else if(isCur){
                              idl->AddTriangleFilled({iconX,iconCY-5},{iconX,iconCY+5},{iconX+7,iconCY},iconCol);
                          } else {
                              idl->AddCircleFilled({iconX+3,iconCY},2,mpTextDim2(200));
                          }
                          ImVec2 tsz=pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,label);
                          float maxTxtW = popW - 30;
                          char dispLabel[320];
                          if(tsz.x <= maxTxtW){
                              strncpy(dispLabel,label,sizeof(dispLabel)-1);
                              dispLabel[sizeof(dispLabel)-1]=0;
                          } else {
                              float ellW=pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,"...").x;
                              float avail=maxTxtW-ellW;
                              int len=(int)strlen(label);
                              int cutBytes=0;
                              for(int i=0;i<len;){
                                  unsigned char c=(unsigned char)label[i];
                                  int charLen=1;
                                  if(c>=0xF0) charLen=4;
                                  else if(c>=0xE0) charLen=3;
                                  else if(c>=0xC0) charLen=2;
                                  if(i+charLen>len) break;
                                  char tmp[320]; memcpy(tmp,label,i+charLen); tmp[i+charLen]=0;
                                  if(pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,tmp).x>avail) break;
                                  cutBytes=i+charLen;
                                  i+=charLen;
                              }
                              snprintf(dispLabel,sizeof(dispLabel),"%.*s...",cutBytes,label);
                          }
                          ImU32 txtCol = isCur ? mpSelFg(255) : mpText(255);
                          idl->AddText(pfont,pfs,{iconX+16,iconCY-tsz.y*0.5f},txtCol,dispLabel);
                          if(iclicked){
                              media::seek(track.startTime);
                              v.needsUpdate=true;
                              ImGui::CloseCurrentPopup();
                              setPanelResident(v);
                          }
                      }
                  }
              } else {
                  // ── 普通音乐列表（同目录） ──
                  for(int mi : musicIdx){
                      const char* fpath = v.images.source(mi).c_str();
                      const char* slash=strrchr(fpath,'/');
                      const char* bslash=strrchr(fpath,'\\');
                      if(bslash>slash) slash=bslash;
                      if(slash) fpath=slash+1;
                      char label[256];
                      snprintf(label,sizeof(label),"%s",fpath);
                      bool isCur = (mi == curIdx);
                      bool isPlaying = isCur && !paused;
                      ImVec2 ipos=ImGui::GetCursorScreenPos();
                      ImRect ibb(ipos,{ipos.x+popW-8,ipos.y+itemH});
                      ImGuiID iid=ImGui::GetID((std::string("ml")+std::to_string(mi)).c_str());
                      ImGui::ItemSize({popW-8,itemH},0);
                      if(ImGui::ItemAdd(ibb,iid)){
                          bool ihov,iheld; bool iclicked=ImGui::ButtonBehavior(ibb,iid,&ihov,&iheld);
                          ImDrawList* idl=ImGui::GetWindowDrawList();
                          ImU32 ibg;
                          if(isCur) ibg=mpSelBg(200);
                          else if(iclicked) ibg=cAct(255);
                          else if(ihov) ibg=cHov(255);
                          else ibg=0;
                          if(ibg) idl->AddRectFilled(ibb.Min,ibb.Max,ibg,2.0f);
                          float iconX = ibb.Min.x + 6;
                          float iconCY = ibb.Min.y + itemH * 0.5f;
                          ImU32 iconCol = isCur ? mpSelFg(255) : mpTextDim(255);
                          if(isPlaying){
                              idl->AddRectFilled({iconX,iconCY-5},{iconX+3,iconCY+5},iconCol);
                              idl->AddRectFilled({iconX+5,iconCY-5},{iconX+8,iconCY+5},iconCol);
                          } else if(isCur){
                              idl->AddTriangleFilled({iconX,iconCY-5},{iconX,iconCY+5},{iconX+7,iconCY},iconCol);
                          } else {
                              idl->AddCircleFilled({iconX+3,iconCY},2,mpTextDim2(200));
                          }
                          ImVec2 tsz=pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,label);
                          float maxTxtW = popW - 30;
                          char dispLabel[256];
                          if(tsz.x <= maxTxtW){
                              strncpy(dispLabel,label,sizeof(dispLabel)-1);
                              dispLabel[sizeof(dispLabel)-1]=0;
                          } else {
                              float ellW=pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,"...").x;
                              float avail=maxTxtW-ellW;
                              int len=(int)strlen(label);
                              int cutBytes=0;
                              for(int i=0;i<len;){
                                  unsigned char c=(unsigned char)label[i];
                                  int charLen=1;
                                  if(c>=0xF0) charLen=4;
                                  else if(c>=0xE0) charLen=3;
                                  else if(c>=0xC0) charLen=2;
                                  if(i+charLen>len) break;
                                  char tmp[256]; memcpy(tmp,label,i+charLen); tmp[i+charLen]=0;
                                  if(pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,tmp).x>avail) break;
                                  cutBytes=i+charLen;
                                  i+=charLen;
                              }
                              snprintf(dispLabel,sizeof(dispLabel),"%.*s...",cutBytes,label);
                          }
                          ImU32 txtCol = isCur ? mpSelFg(255) : mpText(255);
                          idl->AddText(pfont,pfs,{iconX+16,iconCY-tsz.y*0.5f},txtCol,dispLabel);
                          if(iclicked){
                              showImage(mi);
                              ImGui::CloseCurrentPopup();
                              setPanelResident(v);
                          }
                      }
                  }
              }
              ImGui::EndPopup();
          }
          ImGui::PopStyleColor();
          ImGui::PopStyleVar(4);
      }
    }

    // ── 歌词菜单弹出小窗（下载 + 保存 + 源选择，"无歌词"源即关闭显示） ──
    // "下载歌词"实现在 lua/lrc_download.lua，经 register_menu_item
    // 的 afterLabel="##mlyrpop" 声明归属本弹窗（同"设为封面"→"视频截帧"机制）。
    {
        int srcCount = media::musicLyricsSourceCount();
        int curSrc = media::musicLyricsSelectedSource();
        float popW = 200.0f;
        float itemH = std::max(24.0f, btnS);
        // 统计归属本弹窗的 Lua 菜单项（如"下载歌词"）
        int luaItems = 0;
        for (auto& mi : plugins().menuItems())
            if (mi.afterLabel == "##mlyrpop" && (!mi.visible || mi.visible())) luaItems++;
        // (#2581) 超大字体自适应：宽度按所有项文字实测取max(左偏移10+余量)，防止溢出弹窗
        {
            ImFont* mfont = ImGui::GetFont();
            float mfs = ImGui::GetFontSize();
            float maxW = mfont->CalcTextSizeA(mfs, FLT_MAX, 0.0f, _("保存为内嵌歌词")).x;
            for (auto& mi : plugins().menuItems()) {
                if (mi.afterLabel != "##mlyrpop") continue;
                if (mi.visible && !mi.visible()) continue;
                maxW = (std::max)(maxW, mfont->CalcTextSizeA(mfs, FLT_MAX, 0.0f, _(mi.label.c_str())).x);
            }
            for (int si = 0; si < srcCount; si++) {
                std::string lbl = media::musicLyricsSourceLabel(si);
                if (si == 0) lbl = _("无歌词");
                maxW = (std::max)(maxW, mfont->CalcTextSizeA(mfs, FLT_MAX, 0.0f, lbl.c_str()).x);
            }
            popW = (std::max)(popW, maxW + 20.0f);
        }
        // 布局: 下载(luaItems) + 保存(1) + 分隔线(1) + 歌词源(srcCount)
        float popH = itemH * (srcCount + 2 + luaItems);
        float popX = std::clamp(s_pX + panelW * 0.5f - popW * 0.5f, s_pX + 8.0f, s_pX + s_pW - popW - 8.0f);
        float popY = btnY - popH - 2;
        if(popY < 0) popY = s_pY + s_pH + 2;

        ImGui::SetNextWindowPos({popX, popY});
        ImGui::SetNextWindowSize({popW, popH});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{4,2});
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,4);
        ImGui::PushStyleColor(ImGuiCol_PopupBg,mpPopupBg(235));
        if(ImGui::BeginPopup("##mlyrpop",ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|
              ImGuiWindowFlags_NoMove)){
            {ImRect pr=ImGui::GetCurrentWindow()->Rect();
             s_popupX=pr.Min.x;s_popupY=pr.Min.y;s_popupW=pr.Max.x-pr.Min.x;s_popupH=pr.Max.y-pr.Min.y;s_popupRectValid=true;}
            ImFont* pfont=ImGui::GetFont();
            float pfs=ImGui::GetFontSize();

            // Lua 注册的菜单项（如"下载歌词"，蓝色，弹窗顶部）
            // mi.callback → menuCallbackBridge 仅入队事件，主线程调用安全；
            // 实际下载在 Lua worker 线程执行，不阻塞 UI。
            for (auto& mi : plugins().menuItems()) {
                if (mi.afterLabel != "##mlyrpop") continue;
                if (mi.visible && !mi.visible()) continue;
                const char* dlLabel = _(mi.label.c_str());
                ImVec2 ipos=ImGui::GetCursorScreenPos();
                ImRect ibb(ipos,{ipos.x+popW-8,ipos.y+itemH});
                ImGuiID iid=ImGui::GetID((std::string("##mlyrlua_")+mi.label).c_str());
                ImGui::ItemSize({popW-8,itemH},0);
                if(ImGui::ItemAdd(ibb,iid)){
                    bool ihov,iheld; bool iclicked=ImGui::ButtonBehavior(ibb,iid,&ihov,&iheld);
                    ImDrawList* idl=ImGui::GetWindowDrawList();
                    ImU32 ibg=iclicked?cAct(255):(ihov?cHov(255):0);
                    if(ibg) idl->AddRectFilled(ibb.Min,ibb.Max,ibg,2.0f);
                    ImVec2 tsz=pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,dlLabel);
                    ImU32 icol = mpInfoBlue(255);
                    idl->AddText(pfont,pfs,{ibb.Min.x+10,ibb.Min.y+itemH*0.5f-tsz.y*0.5f},icol,dlLabel);
                    if(iclicked){
                        ImGui::CloseCurrentPopup();
                        setPanelResident(v);
                        if (mi.callback) mi.callback();
                    }
                }
            }

            // 保存为内嵌歌词
            {
                const char* svLabel = _("保存为内嵌歌词");
                ImVec2 spos=ImGui::GetCursorScreenPos();
                ImRect sbb(spos,{spos.x+popW-8,spos.y+itemH});
                ImGuiID sid=ImGui::GetID("##mlyrsaveembedded");
                ImGui::ItemSize({popW-8,itemH},0);
                if(ImGui::ItemAdd(sbb,sid)){
                    bool shov,sheld; bool sclicked=ImGui::ButtonBehavior(sbb,sid,&shov,&sheld);
                    ImDrawList* sdl=ImGui::GetWindowDrawList();
                    ImU32 sbg=sclicked?cAct(255):(shov?cHov(255):0);
                    if(sbg) sdl->AddRectFilled(sbb.Min,sbb.Max,sbg,2.0f);
                    ImVec2 stsz=pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,svLabel);
                    ImU32 scol=mpInfoGreen(255);
                    sdl->AddText(pfont,pfs,{sbb.Min.x+10,sbb.Min.y+itemH*0.5f-stsz.y*0.5f},scol,svLabel);
                    if(sclicked){
                        ImGui::CloseCurrentPopup();
                        setPanelResident(v);
                        s_pendingSaveEmbeddedLyrics = true;
                    }
                }
            }

            // 分隔线
            {
                ImVec2 sp=ImGui::GetCursorScreenPos();
                ImDrawList* idl=ImGui::GetWindowDrawList();
                idl->AddLine({sp.x,sp.y},{sp.x+popW-8,sp.y},mpSeparator(200),1.0f);
                ImGui::ItemSize({popW-8,2},0);
            }

            // 歌词源列表
                for(int si=0; si<srcCount; si++){
                    std::string lbl = media::musicLyricsSourceLabel(si);
                    if(si==0) lbl = _("无歌词");  // i18n
                    bool isCur = (si == curSrc);
                    ImVec2 ipos=ImGui::GetCursorScreenPos();
                    ImRect ibb(ipos,{ipos.x+popW-8,ipos.y+itemH});
                    ImGuiID iid=ImGui::GetID((std::string("mlyrs")+std::to_string(si)).c_str());
                    ImGui::ItemSize({popW-8,itemH},0);
                    if(ImGui::ItemAdd(ibb,iid)){
                        bool ihov,iheld; bool iclicked=ImGui::ButtonBehavior(ibb,iid,&ihov,&iheld);
                        ImDrawList* idl=ImGui::GetWindowDrawList();
                        ImU32 ibg;
                        if(isCur) ibg=mpSelBg(200);
                        else if(iclicked) ibg=cAct(255);
                        else if(ihov) ibg=cHov(255);
                        else ibg=0;
                        if(ibg) idl->AddRectFilled(ibb.Min,ibb.Max,ibg,2.0f);
                        // 选中标记
                        if(isCur){
                            float dotX=ibb.Min.x+6, dotY=ibb.Min.y+itemH*0.5f;
                            idl->AddCircleFilled({dotX,dotY},3,mpSelFg(255),6);
                        }
                        ImVec2 tsz=pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,lbl.c_str());
                        ImU32 icol=isCur?mpSelFg(255):mpText(255);
                        idl->AddText(pfont,pfs,{ibb.Min.x+16,ibb.Min.y+itemH*0.5f-tsz.y*0.5f},icol,lbl.c_str());
                        if(iclicked){
                            media::musicLyricsSelectSource(si);
                            s_lyricsVisible = (si != 0); // 选"无歌词"时关闭显示
                            ImGui::CloseCurrentPopup();
                            setPanelResident(v);
                        }
                    }
                }
            ImGui::EndPopup();
        }
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(4);
    }

    // ── 封面选择弹出小窗 ──
    {
        // 确保封面列表已构建
        int coverCount = media::musicCoverCount();
        int curCoverIdx = media::musicCoverIndex();

        // 收集分类信息
        struct CoverItem { int idx; std::string label; int source; };
        std::vector<CoverItem> noneItems;    // fcc.jpg (source=EMBEDDED, label=fcc.jpg)
        std::vector<CoverItem> embeddedItems; // 其他内嵌
        std::vector<CoverItem> externalItems; // 目录文件

        bool hasCover = media::musicCoverAvailable() && coverCount > 0;
        if(hasCover) {
            for(int i=0; i<coverCount; i++) {
                CoverItem ci;
                ci.idx = i;
                ci.label = media::musicCoverItemLabel(i);
                ci.source = media::musicCoverItemSource(i);
                if(ci.source == 1) { // EMBEDDED
                    if(ci.label == "fcc.jpg" || ci.label == "fcc.png")
                        noneItems.push_back(ci);
                    else
                        embeddedItems.push_back(ci);
                } else if(ci.source == 2) { // DIRECTORY_FILE
                    externalItems.push_back(ci);
                }
            }
        }

        // cover优先排序辅助
        auto coverSort = [](std::vector<CoverItem>& items) {
            std::stable_sort(items.begin(), items.end(), [](const CoverItem& a, const CoverItem& b) {
                auto hasCover = [](const std::string& s) -> bool {
                    std::string lower = s;
                    for(auto& c : lower) c = (char)tolower(c);
                    return lower.find("cover") != std::string::npos;
                };
                return hasCover(a.label) && !hasCover(b.label);
            });
        };
        coverSort(embeddedItems);
        coverSort(externalItems);

        // 计算弹出框大小
        // (#2581) 超大字体自适应：宽度按所有项实测取max(居中直绘项无省略号必须完整容纳；
        // 文件名项省略号阈值随popW联动扩大，显示更完整)
        float popW = 240.0f;
        {
            ImFont* mfont = ImGui::GetFont();
            float mfs = ImGui::GetFontSize();
            float maxW = mfont->CalcTextSizeA(mfs, FLT_MAX, 0.0f, _("保存为内嵌封面")).x;
            maxW = (std::max)(maxW, mfont->CalcTextSizeA(mfs, FLT_MAX, 0.0f, _("加载...")).x);
            maxW = (std::max)(maxW, mfont->CalcTextSizeA(mfs, FLT_MAX, 0.0f, _("风吹吹")).x);
            auto meas = [&](const std::vector<CoverItem>& items) {
                for (auto& ci : items)
                    maxW = (std::max)(maxW, mfont->CalcTextSizeA(mfs, FLT_MAX, 0.0f, ci.label.c_str()).x);
            };
            meas(noneItems); meas(embeddedItems); meas(externalItems);
            popW = (std::max)(popW, maxW + 20.0f);
        }
        float itemH = std::max(24.0f, btnS);
        // 弹出框高度估算：各 items + "风吹吹"选项 + "加载..."选项 + "保存为内嵌封面"选项
        float popH = itemH; // "风吹吹" (单行选项)
        popH += embeddedItems.size() * itemH;
        popH += externalItems.size() * itemH;
        popH += itemH; // 加载...
        popH += itemH; // 保存为内嵌封面
        popH = std::min(popH, itemH * 14.0f);

        float popX = std::clamp(s_coverBtnX + s_coverBtnW*0.5f - popW*0.5f, s_pX + 8.0f, s_pX + s_pW - popW - 8.0f);
        float popY = btnY - popH - 2;
        if(popY < 0) popY = s_pY + s_pH + 2;

        ImGui::SetNextWindowPos({popX, popY});
        ImGui::SetNextWindowSize({popW, popH});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{4,2});
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,4);
        ImGui::PushStyleColor(ImGuiCol_PopupBg,mpPopupBg(235));
        if(ImGui::BeginPopup("##mcoverpop",ImGuiWindowFlags_NoTitleBar|ImGuiWindowFlags_NoResize|
              ImGuiWindowFlags_NoMove)){
            {ImRect pr=ImGui::GetCurrentWindow()->Rect();
             s_popupX=pr.Min.x;s_popupY=pr.Min.y;s_popupW=pr.Max.x-pr.Min.x;s_popupH=pr.Max.y-pr.Min.y;s_popupRectValid=true;}
            ImFont* pfont=ImGui::GetFont();
            float pfs=ImGui::GetFontSize();


            auto drawItem=[&](const CoverItem& ci)->bool{
                bool isCur = (ci.idx == curCoverIdx);
                ImVec2 ipos=ImGui::GetCursorScreenPos();
                ImRect ibb(ipos,{ipos.x+popW-8,ipos.y+itemH});
                ImGuiID iid=ImGui::GetID((std::string("mcov")+std::to_string(ci.idx)).c_str());
                ImGui::ItemSize({popW-8,itemH},0);
                bool clicked=false;
                if(ImGui::ItemAdd(ibb,iid)){
                    bool ihov,iheld; bool iclicked=ImGui::ButtonBehavior(ibb,iid,&ihov,&iheld);
                    ImDrawList* idl=ImGui::GetWindowDrawList();
                    ImU32 ibg;
                    if(isCur) ibg=mpSelBg(200);
                    else if(iclicked) ibg=cAct(255);
                    else if(ihov) ibg=cHov(255);
                    else ibg=0;
                    if(ibg) idl->AddRectFilled(ibb.Min,ibb.Max,ibg,2.0f);
                    if(isCur){
                        float dotX=ibb.Min.x+6, dotY=ibb.Min.y+itemH*0.5f;
                        idl->AddCircleFilled({dotX,dotY},3,mpSelFg(255),6);
                    }
                    // 文件名截断
                    const char* lbl=ci.label.c_str();
                    ImVec2 tsz=pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,lbl);
                    float maxTxtW=popW-30;
                    char dispLabel[256];
                    if(tsz.x<=maxTxtW){ strncpy(dispLabel,lbl,sizeof(dispLabel)-1); dispLabel[sizeof(dispLabel)-1]=0; }
                    else {
                        float ellW=pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,"...").x;
                        float avail=maxTxtW-ellW; int len=(int)strlen(lbl); int cutBytes=0;
                        for(int i=0;i<len;){
                            unsigned char c=(unsigned char)lbl[i]; int charLen=1;
                            if(c>=0xF0) charLen=4; else if(c>=0xE0) charLen=3; else if(c>=0xC0) charLen=2;
                            if(i+charLen>len) break;
                            char tmp[256]; memcpy(tmp,lbl,i+charLen); tmp[i+charLen]=0;
                            if(pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,tmp).x>avail) break;
                            cutBytes=i+charLen; i+=charLen;
                        }
                        snprintf(dispLabel,sizeof(dispLabel),"%.*s...",cutBytes,lbl);
                    }
                    ImU32 txtCol=isCur?mpSelFg(255):mpText(255);
                    idl->AddText(pfont,pfs,{ibb.Min.x+16,ibb.Min.y+itemH*0.5f-tsz.y*0.5f},txtCol,dispLabel);
                    if(iclicked) clicked=true;
                }
                return clicked;
            };

            // ── 加载... ──
            {
                const char* loadLabel = _("加载...");
                ImVec2 ipos=ImGui::GetCursorScreenPos();
                ImRect ibb(ipos,{ipos.x+popW-8,ipos.y+itemH});
                ImGuiID iid=ImGui::GetID("##mcovload");
                ImGui::ItemSize({popW-8,itemH},0);
                if(ImGui::ItemAdd(ibb,iid)){
                    bool ihov,iheld; bool iclicked=ImGui::ButtonBehavior(ibb,iid,&ihov,&iheld);
                    ImDrawList* idl=ImGui::GetWindowDrawList();
                    ImU32 ibg=iclicked?cAct(255):(ihov?cHov(255):0);
                    if(ibg) idl->AddRectFilled(ibb.Min,ibb.Max,ibg,2.0f);
                    ImVec2 tsz=pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,loadLabel);
                    idl->AddText(pfont,pfs,{ibb.Min.x+(popW-8-tsz.x)*0.5f,ibb.Min.y+itemH*0.5f-tsz.y*0.5f},
                                 mpInfoBlue(255),loadLabel);
                    if(iclicked){
                        media::musicCoverSetNoneMode(false);
                        ImGui::CloseCurrentPopup();
                        setPanelResident(v);
                        // 延迟到下一帧打开文件对话框（在popup外调用）
                        s_pendingCoverFileDlg = true;
                    }
                }
            }

            // ── 保存为内嵌封面 ──
            {
                const char* saveLabel = _("保存为内嵌封面");
                ImVec2 ipos=ImGui::GetCursorScreenPos();
                ImRect ibb(ipos,{ipos.x+popW-8,ipos.y+itemH});
                ImGuiID iid=ImGui::GetID("##mcovsaveembedded");
                ImGui::ItemSize({popW-8,itemH},0);
                if(ImGui::ItemAdd(ibb,iid)){
                    bool ihov,iheld; bool iclicked=ImGui::ButtonBehavior(ibb,iid,&ihov,&iheld);
                    ImDrawList* idl=ImGui::GetWindowDrawList();
                    ImU32 ibg=iclicked?cAct(255):(ihov?cHov(255):0);
                    if(ibg) idl->AddRectFilled(ibb.Min,ibb.Max,ibg,2.0f);
                    ImVec2 tsz=pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,saveLabel);
                    idl->AddText(pfont,pfs,{ibb.Min.x+(popW-8-tsz.x)*0.5f,ibb.Min.y+itemH*0.5f-tsz.y*0.5f},
                                 mpInfoGreen(255),saveLabel);
                    if(iclicked){
                        ImGui::CloseCurrentPopup();
                        setPanelResident(v);
                        s_pendingSaveEmbeddedCover = true;
                    }
                }
            }

            // ── 分隔线 ──
            {
                ImVec2 sp=ImGui::GetCursorScreenPos();
                ImDrawList* idl=ImGui::GetWindowDrawList();
                idl->AddLine({sp.x,sp.y},{sp.x+popW-8,sp.y},mpSeparator(200),1.0f);
                ImGui::ItemSize({popW-8,2},0);
            }

            // ── 无 (使用内嵌fcc.jpg，切歌不切图) ──
            {
                bool noneMode = media::musicCoverGetNoneMode();
                // 找到 fcc.jpg 的索引
                int fccIdx = -1;
                for(auto& ci : noneItems) { fccIdx = ci.idx; break; }
                bool isCur = noneMode || (hasCover && fccIdx >= 0 && fccIdx == curCoverIdx);
                const char* noneLabel = _("风吹吹");  // app name as cover source
                ImVec2 ipos=ImGui::GetCursorScreenPos();
                ImRect ibb(ipos,{ipos.x+popW-8,ipos.y+itemH});
                ImGuiID iid=ImGui::GetID("##mcovnone");
                ImGui::ItemSize({popW-8,itemH},0);
                if(ImGui::ItemAdd(ibb,iid)){
                    bool ihov,iheld; bool iclicked=ImGui::ButtonBehavior(ibb,iid,&ihov,&iheld);
                    ImDrawList* idl=ImGui::GetWindowDrawList();
                    ImU32 ibg;
                    if(isCur) ibg=mpSelBg(200);
                    else if(iclicked) ibg=cAct(255);
                    else if(ihov) ibg=cHov(255);
                    else ibg=0;
                    if(ibg) idl->AddRectFilled(ibb.Min,ibb.Max,ibg,2.0f);
                    if(isCur){
                        float dotX=ibb.Min.x+6, dotY=ibb.Min.y+itemH*0.5f;
                        idl->AddCircleFilled({dotX,dotY},3,mpSelFg(255),6);
                    }
                    ImVec2 tsz=pfont->CalcTextSizeA(pfs,FLT_MAX,0.0f,noneLabel);
                    ImU32 txtCol=isCur?mpSelFg(255):mpText(255);
                    idl->AddText(pfont,pfs,{ibb.Min.x+16,ibb.Min.y+itemH*0.5f-tsz.y*0.5f},txtCol,noneLabel);
                    if(iclicked){
                        // 启用 none 模式：切歌时始终保持 fcc.jpg
                        media::musicCoverSetNoneMode(true);
                        if(fccIdx >= 0) media::musicCoverSelect(fccIdx);
                        ImGui::CloseCurrentPopup();
                        setPanelResident(v);
                    }
                }
            }

            // ── 内嵌封面（无header） ──
            if(!embeddedItems.empty()) {
                for(auto& ci : embeddedItems) {
                    if(drawItem(ci)) {
                        media::musicCoverSetNoneMode(false);
                        media::musicCoverSelect(ci.idx);
                        ImGui::CloseCurrentPopup();
                        setPanelResident(v);
                    }
                }
            }

            // ── 外部图片（无header） ──
            if(!externalItems.empty()) {
                for(auto& ci : externalItems) {
                    if(drawItem(ci)) {
                        media::musicCoverSetNoneMode(false);
                        media::musicCoverSelect(ci.idx);
                        ImGui::CloseCurrentPopup();
                        setPanelResident(v);
                    }
                }
            }

            ImGui::EndPopup();
        }
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(4);
    }


    ImGui::End();
    ImGui::PopStyleVar(4);

    // 延迟处理封面文件选择对话框（必须在ImGui frame外调用，避免阻塞渲染）
    if(s_pendingCoverFileDlg){
        s_pendingCoverFileDlg = false;
#ifdef _WIN32
        // Use Wide (Unicode) API to correctly handle non-ASCII file names
        const wchar_t* filterW =
            L"Images\0*.jpg;*.jpeg;*.png;*.gif;*.bmp;*.webp;*.tif;*.tiff\0"
            L"All Files\0*.*\0";
        wchar_t szFile[MAX_PATH] = L"";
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
        ofn.hwndOwner = g_hwnd;
        ofn.lpstrFile = szFile;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrFilter = filterW;
        ofn.lpstrInitialDir = initDirW.empty() ? nullptr : initDirW.c_str();
        ofn.nFilterIndex = 1;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        // 模态期间帧循环暂停: 守卫代打主线程心跳(防误报"卡死")
        watchdog::ModalDialogGuard modalGuard;
        if(GetOpenFileNameW(&ofn)){
            // Convert wide result to UTF-8 for the plugin API
            std::wstring ws(szFile);
            std::string utf8Path;
            int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (len > 0) {
                utf8Path.resize(len - 1);
                WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, utf8Path.data(), len, nullptr, nullptr);
            }
            media::musicCoverLoadFile(utf8Path);
            v.needsUpdate = true;
            setPanelResident(v);
        }
#endif
    }


    // 后台保存内嵌歌词结果反馈（主线程检查）
    if(s_saveEmbeddedResult.load() != 0){
        int result = s_saveEmbeddedResult.exchange(0);
        std::string msg;
        {std::lock_guard<std::mutex> lk(s_saveEmbeddedMsgMutex); msg = s_saveEmbeddedMsg;}
        if(result > 0){
            v.showToast(msg.empty() ? _("歌词已保存到文件") : msg);
            // 保存成功后重建歌词以刷新
            if(!v.currentSource.empty()){
                media::musicLyricsBuild(v.currentSource);
            }
        } else {
            v.showToast(msg.empty() ? _("保存失败") : msg);
        }
        v.needsUpdate = true;
    }

    // 延迟处理保存内嵌歌词（读取同名 .lrc 文件，写入音乐文件标签）
    if(s_pendingSaveEmbeddedLyrics){
        s_pendingSaveEmbeddedLyrics = false;
        std::string curPath = v.currentSource;
        if(!curPath.empty()){
            // 构造 .lrc 文件路径
            size_t dotPos = curPath.rfind('.');
            std::string lrcPath;
            if(dotPos != std::string::npos){
                lrcPath = curPath.substr(0, dotPos) + ".lrc";
            } else {
                lrcPath = curPath + ".lrc";
            }
            // 读取 .lrc 文件（宽字符路径 + 编码自动检测）
            std::string lrcContent;
            bool lrcLoaded = textReadFileAuto(lrcPath, lrcContent);
            if(lrcLoaded && !lrcContent.empty()){
                v.showToast(_("正在保存歌词..."));
                // 在后台线程保存（文件IO可能较慢）
                s_saveEmbeddedResult.store(0);
                std::thread([curPath, lrcContent](){
                    FileWriteGuard writeGuard;
                    bool ok = media::musicLyricsSaveEmbedded(curPath, lrcContent);
                    s_saveEmbeddedResult.store(ok ? 1 : -1);
                    {std::lock_guard<std::mutex> lk(s_saveEmbeddedMsgMutex);
                     s_saveEmbeddedMsg = ok ? _("歌词已保存到文件") : _("保存失败（文件可能被占用）");}
                }).detach();
            } else {
                v.showToast(_("无 .lrc 歌词文件，请先下载歌词"));
            }
            v.needsUpdate = true;
            setPanelResident(v);
        }
    }

    // 延迟处理保存内嵌封面（将当前封面+其.fcc.json数据写入音乐文件tag）
    if(s_pendingSaveEmbeddedCover){
        s_pendingSaveEmbeddedCover = false;
        std::string curPath = v.currentSource;
        if(!curPath.empty()){
            v.showToast(_("正在保存内嵌封面..."));
            // 在后台线程保存（文件IO可能较慢，且需要停止播放释放文件句柄）
            s_coverSaveResult.store(0);
            std::thread([curPath](){
                FileWriteGuard writeGuard;
                bool ok = media::musicCoverSaveEmbedded(curPath);
                s_coverSaveResult.store(ok ? 1 : -1);
                {std::lock_guard<std::mutex> lk(s_coverSaveMsgMutex);
                 s_coverSaveMsg = ok ? _("封面已保存到文件") : _("保存失败（文件可能被占用）");}
            }).detach();
        }
        v.needsUpdate = true;
        setPanelResident(v);
    }

    // 后台保存内嵌封面结果反馈（主线程检查）
    if(s_coverSaveResult.load() != 0){
        int result = s_coverSaveResult.exchange(0);
        std::string msg;
        {std::lock_guard<std::mutex> lk(s_coverSaveMsgMutex); msg = s_coverSaveMsg;}
        if(result > 0){
            v.showToast(msg.empty() ? _("封面已保存到文件") : msg);
            // 保存成功后重建封面列表以刷新（内嵌封面已更新）
            if(!v.currentSource.empty()){
                media::musicCoverBuild(v.currentSource);
            }
        } else {
            v.showToast(msg.empty() ? _("保存失败") : msg);
        }
        v.needsUpdate = true;
    }

    if(mouseInTrig){v.needsUpdate=true;s_lastMoveT=v.currentTime;}

    return true;
}

// ============================================================================
// 歌词叠加层渲染 — 画面底部，字号18，黄色字体黑色阴影
// 横向跟随图片中心，底部对齐图片底部（=面板顶部）
// ============================================================================
void renderMusicLyrics() {
    auto& v = g_viewer;

    // 仅在音乐模式且歌词开关开启时渲染
    // #2269 不等mpv: position()未就绪安全返回0(显示首行,与播放开始一致)
    if (!v.isMusic) { g_lyricsDisplayHeight = 0; g_lyricsDisplayX1 = g_lyricsDisplayX2 = 0; return; }
    if (!s_lyricsVisible) { g_lyricsDisplayHeight = 0; g_lyricsDisplayX1 = g_lyricsDisplayX2 = 0; return; }
    if (!media::musicLyricsHas()) { g_lyricsDisplayHeight = 0; g_lyricsDisplayX1 = g_lyricsDisplayX2 = 0; return; }

    // 获取当前播放位置
    double pos = media::position();
    if (pos < 0) pos = 0;

    // 获取当前歌词行和下一行
    std::string curLine = media::musicLyricsCurrentLine(pos);
    std::string nextLine = media::musicLyricsLineAtOffset(pos, 1);

    // trim
    auto trimStr = [](const std::string& s) -> std::string {
        size_t st = 0, en = s.size();
        while (st < en && (s[st] == ' ' || s[st] == '\t')) st++;
        while (en > st && (s[en-1] == ' ' || s[en-1] == '\t')) en--;
        return s.substr(st, en - st);
    };
    curLine = trimStr(curLine);
    nextLine = trimStr(nextLine);

    if (curLine.empty() && nextLine.empty()) { g_lyricsDisplayHeight = 0; g_lyricsDisplayX1 = g_lyricsDisplayX2 = 0; return; }

    // ── 位置计算（与 renderMusicControlPanel 完全一致）──
    // 图片底部 = 面板顶部。封面尺寸未就绪时贴屏幕底，避免出现在正中。
    // 任意角度旋转下用旋转矩形的屏幕 AABB 底部（与控制面板一致）
    float imgBottomY;
    if (v.baseH > 0.0f) {
        float aabbX2, aabbY2, aabbW2, aabbH2;
        v.displayQuadAABB(aabbX2, aabbY2, aabbW2, aabbH2);
        imgBottomY = aabbY2 + aabbH2;
    } else {
        imgBottomY = v.screenH;
    }
    float imgCX = v.screenW * 0.5f + v.offsetX;  // 图片中心X，跟随拖动

    float panelH = (float)dpii(g_config.videoPanelHeight);
    float panelY = imgBottomY;
    if (panelY + panelH > v.screenH) panelY = v.screenH - panelH;
    if (panelY < 0) panelY = 0;

    // 歌词区域底部 = 面板顶部再上移10px，避免与进度条/面板重叠
    float lyricsBottomY = panelY - dpi(10.0f);

    // 字体/颜色来自配置
    const float fontSize = dpi((float)g_config.lyricsFontSize);
    const float nextFontSize = fontSize * 0.83f;
    ImU32 mainCol = IM_COL32(g_config.lyricsColorR, g_config.lyricsColorG, g_config.lyricsColorB, 255);
    ImU32 nextCol = IM_COL32(
        (int)(g_config.lyricsColorR * 0.78f),
        (int)(g_config.lyricsColorG * 0.78f),
        (int)(g_config.lyricsColorB * 0.78f), 150);  // 下一行较暗半透明
    ImU32 shadowCol = IM_COL32(g_config.lyricsShadowR, g_config.lyricsShadowG, g_config.lyricsShadowB, 220);

    ImDrawList* dl = ImGui::GetBackgroundDrawList();

    // 选择歌词字体（使用配置的FontFamily，nullptr=默认字体）
    ImFont* lyricsFont = getLyricsFont();
    ImGui::PushFont(lyricsFont, fontSize);
    ImFont* font = ImGui::GetFont();

    // 从底部向上排列：
    //   panel top (=imgBottom)
    //   ↑ 4px gap
    //   nextLine (dim, smaller) — 底部对齐
    //   ↑ 2px gap
    //   curLine (bright) — 底部对齐
    float gap = 4.0f;

    if (!nextLine.empty() && curLine.empty()) {
        // 只有下一行 → 作为当前行显示
        curLine = nextLine;
        nextLine.clear();
    }

    // 计算各行 Y 坐标（AddText 的 y 是文字顶部位置）
    float curTextH = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, "Ay").y;
    float nextTextH = font->CalcTextSizeA(nextFontSize, FLT_MAX, 0.0f, "Ay").y;

    float nextY = lyricsBottomY - gap - nextTextH;        // nextLine 顶部
    float curY  = nextY - 2.0f - curTextH;                 // curLine 顶部（在nextLine上方2px）
    if (nextLine.empty()) {
        // 只有一行：底部紧贴 lyricsBottomY
        curY = lyricsBottomY - gap - curTextH;
    }

    // 绘制当前行（跟随图片中心居中）
    if (!curLine.empty()) {
        ImVec2 ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, curLine.c_str());
        float x = imgCX - ts.x * 0.5f;
        float y = curY;
        // 黑色阴影（5x5 偏移圆环）
        for (int dx = -2; dx <= 2; dx++) {
            for (int dy = -2; dy <= 2; dy++) {
                if (dx == 0 && dy == 0) continue;
                dl->AddText(font, fontSize, {x + (float)dx, y + (float)dy}, shadowCol, curLine.c_str());
            }
        }
        // 黄色主体
        dl->AddText(font, fontSize, {x, y}, mainCol, curLine.c_str());
    }

    // 绘制下一行（较暗）
    if (!nextLine.empty()) {
        ImVec2 ts = font->CalcTextSizeA(nextFontSize, FLT_MAX, 0.0f, nextLine.c_str());
        float x = imgCX - ts.x * 0.5f;
        float y = nextY;
        // 阴影
        for (int dx = -1; dx <= 1; dx++) {
            for (int dy = -1; dy <= 1; dy++) {
                if (dx == 0 && dy == 0) continue;
                dl->AddText(font, nextFontSize, {x + (float)dx, y + (float)dy}, IM_COL32(0, 0, 0, 150), nextLine.c_str());
            }
        }
        dl->AddText(font, nextFontSize, {x, y}, nextCol, nextLine.c_str());
    }

    ImGui::PopFont();

    // 计算歌词区域实际高度+水平范围（供窗口命中区域精确匹配）
    float topY = curY;
    if (!nextLine.empty()) topY = std::min(topY, nextY);
    float actualH = (lyricsBottomY - topY) + 10.0f;  // 含gap+阴影余量
    g_lyricsDisplayHeight = std::max(actualH, 30.0f);

    // 精确水平范围：取当前行和下一行的文字实际渲染边界（含阴影偏移余量）
    {
        float minX = 1e30f, maxX = -1e30f;
        if (!curLine.empty()) {
            ImVec2 ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, curLine.c_str());
            float x = imgCX - ts.x * 0.5f;
            minX = std::min(minX, x - 3.0f);
            maxX = std::max(maxX, x + ts.x + 3.0f);
        }
        // 重新获取下一行的字体大小（在PushFont/PopFont之后需用fontSize而非nextFontSize计算）
        if (!nextLine.empty()) {
            ImVec2 ts = font->CalcTextSizeA(nextFontSize, FLT_MAX, 0.0f, nextLine.c_str());
            float x = imgCX - ts.x * 0.5f;
            minX = std::min(minX, x - 3.0f);
            maxX = std::max(maxX, x + ts.x + 3.0f);
        }
        if (minX < 1e29f && maxX > -1e29f) {
            g_lyricsDisplayX1 = minX;
            g_lyricsDisplayX2 = maxX;
        } else {
            g_lyricsDisplayHeight = 0; // 无实际歌词内容
        }
    }

    // 歌词变化时触发重绘
    v.needsUpdate = true;
}


// ============================================================================
// fcp动画帧歌词渲染 — 帧text元数据显示为歌词(直到下一帧文本代替)
// 看图模式(fcpPlayer)与编辑器预览模式(s_previewPlayer经editor查询)共用
// 样式复用音乐歌词配置(字体/颜色/阴影), 位置=图片底部内部居中
// ============================================================================
static std::string s_fcpLyricsCache;   // 上帧歌词(变化时触发重绘)

void renderFcpFrameLyrics(const std::string& lyrics) {
    auto& v = g_viewer;
    if (lyrics.empty()) {
        if (!s_fcpLyricsCache.empty()) { s_fcpLyricsCache.clear(); v.needsUpdate = true; }
        return;
    }
    if (lyrics != s_fcpLyricsCache) {
        s_fcpLyricsCache = lyrics;
        v.needsUpdate = true;   // 歌词变化触发重绘
    }

    // 位置: 图片底部内部(底边留8px内边距), 水平跟随图片中心
    float imgBottomY, imgTopY;
    if (v.baseH > 0.0f) {
        float aabbX, aabbY, aabbW, aabbH;
        v.displayQuadAABB(aabbX, aabbY, aabbW, aabbH);
        imgBottomY = aabbY + aabbH;
        imgTopY = aabbY;
    } else {
        imgBottomY = v.screenH;
        imgTopY = 0;
    }
    float imgCX = v.screenW * 0.5f + v.offsetX;

    const float fontSize = dpi((float)g_config.lyricsFontSize);
    ImU32 mainCol = IM_COL32(g_config.lyricsColorR, g_config.lyricsColorG, g_config.lyricsColorB, 255);
    ImU32 shadowCol = IM_COL32(g_config.lyricsShadowR, g_config.lyricsShadowG, g_config.lyricsShadowB, 220);

    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    ImFont* lyricsFont = getLyricsFont();
    ImGui::PushFont(lyricsFont, fontSize);
    ImFont* font = ImGui::GetFont();

    // 多行支持: 帧文本按\n分行, 最后一行底边贴图片底部内边距, 整体向上排(最多8行防溢出)
    std::vector<std::string> lines;
    {
        size_t start = 0;
        while (true) {
            auto nl = lyrics.find('\n', start);
            if (nl == std::string::npos) { lines.push_back(lyrics.substr(start)); break; }
            lines.push_back(lyrics.substr(start, nl - start));
            start = nl + 1;
        }
        if (lines.size() > 8) lines.resize(8);
        while (!lines.empty() && lines.back().empty()) lines.pop_back(); // 去尾部空行
    }
    float lineH = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, "Ay").y;
    // 底边=图片底部内缩8px; 行数多超出图片顶部时整体下移到图片顶部(保内容完整)
    float textBottomY = imgBottomY - dpi(8.0f);
    float textTopY = textBottomY - (float)lines.size() * lineH;
    if (textTopY < imgTopY + dpi(4.0f)) textTopY = imgTopY + dpi(4.0f);
    textBottomY = textTopY + (float)lines.size() * lineH;
    if (textBottomY > v.screenH - 4) textBottomY = v.screenH - 4;   // 屏幕下边clamp

    for (int li = (int)lines.size() - 1; li >= 0; li--) {
        const std::string& line = lines[li];
        if (line.empty()) continue;
        float y = textBottomY - (float)(lines.size() - li) * lineH;
        ImVec2 ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, line.c_str());
        float x = imgCX - ts.x * 0.5f;
        // 阴影(5x5圆环)
        for (int dx = -2; dx <= 2; dx++)
            for (int dy = -2; dy <= 2; dy++) {
                if (dx == 0 && dy == 0) continue;
                dl->AddText(font, fontSize, {x + (float)dx, y + (float)dy}, shadowCol, line.c_str());
            }
        dl->AddText(font, fontSize, {x, y}, mainCol, line.c_str());
    }
    ImGui::PopFont();
}

