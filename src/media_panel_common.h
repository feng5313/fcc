#pragma once
// ============================================================================
// media_panel_common.h — 音乐/视频控制面板公共控件 helper (#3112 抽取)
//
// 原 music_control_panel.cpp / video_control_panel.cpp 对称重复的 9 个
// helper 收敛到此 (header-only): setPanelResident / fmtTime / cIc / cIcHi /
// cHov / cAct / iconBtn / seekBar / volTri, IC 图标枚举合并为一份
// (music 独有: List/Lyrics/Cover/AirWave; video 独有: FB/FD/FS)。
// 面板自身状态(s_pX/s_alpha 等)与业务逻辑仍留各 .cpp。
// ============================================================================
#include <cstdio>

#include "i18n.h"            // _()
#include "imgui.h"
#include "imgui_internal.h"  // ImGuiWindow/ImRect/ItemSize/ItemAdd/ButtonBehavior
#include "input_handler.h"   // applyResidentMode
#include "ui_theme.h"        // mpIcon/mpTrack 等媒体面板主题色
#include "viewer.h"          // ViewerState
#include "config.h"          // g_config / EQ_BAND_*
#include "media_api.h"       // media::setEqualizer/setAudioBalance
#include "ui_slider.h"       // uisl::sliderFloat

namespace mediapanel {

// 面板操作后自动进入速退关闭(驻留)
inline void setPanelResident(ViewerState& v) {
    if (!v.residentMode) {
        applyResidentMode(true);
        v.showToast(_("速退模式: 关"));
    }
}

// 秒 → "m:ss" / "h:mm:ss"(≥1h)
inline void fmtTime(double sec, char* buf, int sz) {
    if (sec < 0) sec = 0;
    int m = (int)(sec / 60), s = (int)sec % 60;
    if (m >= 60) {
        int h = m / 60; m %= 60;
        snprintf(buf, sz, "%d:%02d:%02d", h, m, s);
    } else {
        snprintf(buf, sz, "%d:%02d", m, s);
    }
}

// 图标颜色 helper
inline ImU32 cIc(int a) { return mpIcon(a); }
inline ImU32 cIcHi(int a) { return mpIconHi(a); }
inline ImU32 cHov(int a) { return mpHov(a); }
inline ImU32 cAct(int a) { return mpAct(a); }

// 图标种类(音乐/视频面板合集; 枚举值仅作 switch 绘制分发, 无跨模块依赖)
enum IC {
    IC_Play, IC_Pause, IC_Prev, IC_Next, IC_RW, IC_FF, IC_FB, IC_FD,
    IC_LoopNone, IC_LoopFile, IC_LoopList, IC_FS, IC_Volume, IC_Mute,
    IC_List, IC_Lyrics, IC_Cover, IC_AirWave, IC_EQ,
};

// 矢量图标按钮(零贴图, DrawList 直接绘制)
inline bool iconBtn(const char* id, IC ic, ImVec2 sz, int a, bool hl = false) {
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    if (w->SkipItems) return false;
    ImGuiID gid = w->GetID(id);
    ImRect bb(w->DC.CursorPos,
              {w->DC.CursorPos.x + sz.x, w->DC.CursorPos.y + sz.y});
    ImGui::ItemSize(sz, 0);
    if (!ImGui::ItemAdd(bb, gid)) return false;
    bool hov, held; bool p = ImGui::ButtonBehavior(bb, gid, &hov, &held);
    ImU32 bg = p ? cAct(a) : (hov ? cHov(a) : 0);
    ImDrawList* dl = w->DrawList;
    if (bg) dl->AddRectFilled(bb.Min, bb.Max, bg, 3.0f);
    ImU32 col = hl ? cIcHi(a) : cIc(a);
    float cx = bb.GetCenter().x, cy = bb.GetCenter().y;
    float s = std::min(sz.x, sz.y) * 0.35f;

    // SVG 24x24 坐标 → 屏幕坐标转换器
    auto P = [&](float sx, float sy) -> ImVec2 {
        return {cx + (sx - 12.0f) / 12.0f * s, cy + (sy - 12.0f) / 12.0f * s};
    };
    auto tri = [&](float ox, float oy, bool r) {
        float h = s * 0.75f;
        if (r) dl->AddTriangleFilled({ox - s * 0.5f, oy - h}, {ox - s * 0.5f, oy + h}, {ox + s * 0.6f, oy}, col);
        else  dl->AddTriangleFilled({ox + s * 0.5f, oy - h}, {ox + s * 0.5f, oy + h}, {ox - s * 0.6f, oy}, col);
    };
    // 单帧步进专用窄三角形（宽度×0.67）
    auto triN = [&](float ox, float oy, bool r) {
        float h = s * 0.75f, hw = s * 0.335f, tip = s * 0.402f;
        if (r) dl->AddTriangleFilled({ox - hw, oy - h}, {ox - hw, oy + h}, {ox + tip, oy}, col);
        else  dl->AddTriangleFilled({ox + hw, oy - h}, {ox + hw, oy + h}, {ox - tip, oy}, col);
    };
    auto vb = [&](float x, float y, float h, float w) {
        dl->AddRectFilled({x - w * 0.5f, y - h}, {x + w * 0.5f, y + h}, col);
    };
    switch (ic) {
    case IC_Play: tri(cx, cy, true); break;
    case IC_Pause: vb(cx - s * 0.3f, cy, s * 0.6f, s * 0.2f); vb(cx + s * 0.3f, cy, s * 0.6f, s * 0.2f); break;
    case IC_Prev: vb(cx - s * 0.6f, cy, s * 0.6f, s * 0.15f); tri(cx + s * 0.2f, cy, false); break;
    case IC_Next: vb(cx + s * 0.6f, cy, s * 0.6f, s * 0.15f); tri(cx - s * 0.2f, cy, true); break;
    case IC_RW: tri(cx - s * 0.25f, cy, false); tri(cx + s * 0.25f, cy, false); break;
    case IC_FF: tri(cx - s * 0.25f, cy, true); tri(cx + s * 0.25f, cy, true); break;
    case IC_FB: triN(cx, cy, false); break;
    case IC_FD: triN(cx, cy, true); break;
    case IC_LoopNone:
    case IC_LoopFile:
    case IC_LoopList: {
        // Material Design "repeat" — 两个箭头组成环形
        dl->AddTriangleFilled(P(21, 6), P(17, 2), P(17, 10), col);
        dl->AddQuadFilled(P(5, 5), P(17.15f, 5), P(17.15f, 7), P(5, 7), col);
        dl->AddQuadFilled(P(5, 7), P(7, 7), P(7, 11), P(5, 11), col);
        dl->AddTriangleFilled(P(3, 18), P(7, 14), P(7, 22), col);
        dl->AddQuadFilled(P(6.85f, 17), P(19, 17), P(19, 19), P(6.85f, 19), col);
        dl->AddQuadFilled(P(17, 13), P(19, 13), P(19, 17), P(17, 17), col);
        if (ic == IC_LoopFile) {   // repeat_one：中心短竖线
            float tk = s * 0.085f;
            dl->AddLine(P(12, 9), P(12, 15), col, tk);
        }
        if (ic == IC_LoopNone) {   // 不循环：红色斜线
            ImU32 red = IM_COL32(255, 90, 90, a);
            dl->AddLine(P(5, 19), P(19, 5), red, s * 0.13f);
        }
        break;
    }
    case IC_FS: {
        float o = s * 0.75f, l = s * 0.4f, tk = s * 0.12f;
        dl->AddLine({cx - o, cy - o + l}, {cx - o, cy - o}, col, tk); dl->AddLine({cx - o, cy - o}, {cx - o + l, cy - o}, col, tk);
        dl->AddLine({cx + o - l, cy - o}, {cx + o, cy - o}, col, tk); dl->AddLine({cx + o, cy - o}, {cx + o, cy - o + l}, col, tk);
        dl->AddLine({cx - o, cy + o - l}, {cx - o, cy + o}, col, tk); dl->AddLine({cx - o, cy + o}, {cx - o + l, cy + o}, col, tk);
        dl->AddLine({cx + o - l, cy + o}, {cx + o, cy + o}, col, tk); dl->AddLine({cx + o, cy + o - l}, {cx + o, cy + o}, col, tk);
        break;
    }
    case IC_Volume: {
        float s2 = s * 1.44f;
        auto P3 = [&](float sx, float sy) -> ImVec2 {
            return {cx + (sx - 15.0f) / 12.0f * s2, cy + (sy - 12.0f) / 12.0f * s2};
        };
        // 喇叭：2竖2斜直线组成对称梯形
        float tk = s2 * 0.11f;
        dl->AddLine(P3(8, 10), P3(8, 14), col, tk);      // 左竖
        dl->AddLine(P3(15, 5), P3(15, 19), col, tk);     // 右竖
        dl->AddLine(P3(8, 10), P3(15, 5), col, tk);      // 上斜
        dl->AddLine(P3(8, 14), P3(15, 19), col, tk);     // 下斜
        // 声波弧线（小+大）
        int segs = 6;
        for (int i = 0; i < segs; i++) {
            float a0 = -0.5f + 1.0f * i / segs, a1 = -0.5f + 1.0f * (i + 1) / segs;
            float r = s2 * 0.42f;
            ImVec2 c = P3(14.5, 12);
            dl->AddLine({c.x + cosf(a0) * r, c.y + sinf(a0) * r},
                        {c.x + cosf(a1) * r, c.y + sinf(a1) * r}, col, s2 * 0.085f);
        }
        for (int i = 0; i < segs; i++) {
            float a0 = -0.5f + 1.0f * i / segs, a1 = -0.5f + 1.0f * (i + 1) / segs;
            float r = s2 * 0.75f;
            ImVec2 c = P3(14.5, 12);
            dl->AddLine({c.x + cosf(a0) * r, c.y + sinf(a0) * r},
                        {c.x + cosf(a1) * r, c.y + sinf(a1) * r}, col, s2 * 0.085f);
        }
        break;
    }
    case IC_Mute: {
        float s2 = s * 1.44f;
        auto P3 = [&](float sx, float sy) -> ImVec2 {
            return {cx + (sx - 15.0f) / 12.0f * s2, cy + (sy - 12.0f) / 12.0f * s2};
        };
        float tk = s2 * 0.11f;
        // 喇叭：2竖2斜直线组成对称梯形
        dl->AddLine(P3(8, 10), P3(8, 14), col, tk);      // 左竖
        dl->AddLine(P3(15, 5), P3(15, 19), col, tk);     // 右竖
        dl->AddLine(P3(8, 10), P3(15, 5), col, tk);      // 上斜
        dl->AddLine(P3(8, 14), P3(15, 19), col, tk);     // 下斜
        // X 叉号
        dl->AddLine(P3(17, 8), P3(22, 16), col, tk);
        dl->AddLine(P3(17, 16), P3(22, 8), col, tk);
        break;
    }
    case IC_List: {
        // Material Design "queue_music"：三横线 + 音符
        float s2 = s * 1.2f;
        auto PL = [&](float sx, float sy) -> ImVec2 {
            return {cx + (sx - 12.0f) / 12.0f * s2, cy + (sy - 12.0f) / 12.0f * s2};
        };
        float tk = s2 * 0.10f;
        // 三条横线（左侧）
        dl->AddLine(PL(4, 7), PL(12, 7), col, tk);
        dl->AddLine(PL(4, 12), PL(12, 12), col, tk);
        dl->AddLine(PL(4, 17), PL(12, 17), col, tk);
        // 音符竖线（右侧）
        dl->AddLine(PL(17, 6), PL(17, 18), col, tk);
        // 音符顶部横线（旗）
        dl->AddLine(PL(17, 6), PL(20, 6), col, tk);
        // 音符头部（椭圆）
        dl->AddEllipseFilled(PL(15, 18), {s2 * 0.18f, s2 * 0.14f}, col, 6);
        break;
    }
    case IC_Lyrics: {
        // 歌词图标：中间三个大点（横向撑满），下方三个小点
        float s2 = s * 1.35f;
        float bigR = s2 * 0.16f;           // 大点半径
        float smallR = s2 * 0.09f;         // 小点半径
        float spreadBig = s2 * 0.55f;      // 大点横向间距（撑满按钮）
        float spreadSmall = s2 * 0.55f * 0.67f; // 小点间距缩小33%
        float yTop = cy - s2 * 0.10f + 1.0f;
        float yBot = cy + s2 * 0.30f + 1.0f;
        for (int i = 0; i < 3; i++) {
            float dx = (i - 1) * spreadBig;
            dl->AddCircleFilled({cx + dx, yTop}, bigR, col, 8);
        }
        for (int i = 0; i < 3; i++) {
            float dx = (i - 1) * spreadSmall;
            dl->AddCircleFilled({cx + dx, yBot}, smallR, col, 6);
        }
        break;
    }
    case IC_Cover: {
        // 封面图标：图片框 + 山 + 太阳
        float s2 = s * 1.25f;
        auto PC = [&](float sx, float sy) -> ImVec2 {
            return {cx + (sx - 12.0f) / 12.0f * s2, cy + (sy - 12.0f) / 12.0f * s2};
        };
        float tk = s2 * 0.09f;
        // 外框
        dl->AddRect(PC(5, 4), PC(19, 20), col, 0.0f, tk, 0);
        // 太阳（右上小圆）
        dl->AddCircleFilled(PC(15, 8), s2 * 0.10f, col, 6);
        // 山峰（两个三角形）
        dl->AddTriangleFilled(PC(6, 19), PC(10, 13), PC(13, 19), col);
        dl->AddTriangleFilled(PC(10, 19), PC(14, 11), PC(18, 19), col);
        break;
    }
    case IC_AirWave: {
        // 声浪图标：三条波浪线(从左到右, 由小到大)
        float s2 = s * 1.3f;
        float tk = s2 * 0.09f;
        for (int row = 0; row < 3; row++) {
            float yOff = (row - 1) * s2 * 0.28f;
            float amp = s2 * (0.06f + row * 0.04f);
            int segs = 12;
            ImVec2 prev = {cx - s2 * 0.6f, cy + yOff};
            for (int i = 1; i <= segs; i++) {
                float t = (float)i / segs;
                float x = cx - s2 * 0.6f + t * s2 * 1.2f;
                float y = cy + yOff + sinf(t * 3.14159f * 3.0f) * amp;
                dl->AddLine(prev, {x, y}, col, tk);
                prev = {x, y};
            }
        }
        break;
    }
    case IC_EQ: {
        // 均衡器图标：三个垂直滑块 + 底座线
        float s2 = s * 1.15f;
        float tk = s2 * 0.10f;
        // 底座线
        dl->AddLine({cx - s2 * 0.55f, cy + s2 * 0.55f}, {cx + s2 * 0.55f, cy + s2 * 0.55f}, col, tk);
        // 三个滑块（x间距, 各自的把手位置）
        float sliderXs[3] = {-s2 * 0.35f, 0.0f, s2 * 0.35f};
        float sliderTops[3] = {-s2 * 0.55f, -s2 * 0.55f, -s2 * 0.55f};
        float handlePos[3] = {-s2 * 0.1f, -s2 * 0.3f, s2 * 0.2f}; // 三个滑块把手不同高度
        for (int i = 0; i < 3; i++) {
            float sx = cx + sliderXs[i];
            // 竖线
            dl->AddLine({sx, cy + sliderTops[i]}, {sx, cy + s2 * 0.55f}, col, tk * 0.7f);
            // 把手（小水平线）
            dl->AddLine({sx - s2 * 0.12f, cy + handlePos[i]}, {sx + s2 * 0.12f, cy + handlePos[i]}, col, tk);
        }
        break;
    }
    }
    return p;
}

// 进度条
inline bool seekBar(const char* id, ImVec2 sz, double pos, double dur, int a,
                    double* outSeek) {
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    if (w->SkipItems) return false;
    ImGuiID gid = w->GetID(id);
    ImVec2 p = w->DC.CursorPos;
    ImRect bb({p.x, p.y - 6}, {p.x + sz.x, p.y + sz.y + 6});
    ImGui::ItemSize(sz, 0);
    if (!ImGui::ItemAdd(bb, gid)) return false;
    bool hov, held;
    ImGui::ButtonBehavior(bb, gid, &hov, &held);
    ImDrawList* dl = w->DrawList;
    float ratio = (dur > 0) ? (float)(pos / dur) : 0; ratio = std::clamp(ratio, 0.0f, 1.0f);
    dl->AddRectFilled({p.x, p.y}, {p.x + sz.x, p.y + sz.y}, mpTrack(a), sz.y * 0.5f);
    if (ratio > 0) dl->AddRectFilled({p.x, p.y}, {p.x + sz.x * ratio, p.y + sz.y}, mpTrackFill(a), sz.y * 0.5f);
    if (hov) {float mx = ImGui::GetIO().MousePos.x; float hr = std::clamp((mx - p.x) / sz.x, 0.0f, 1.0f);
        dl->AddRectFilled({p.x + sz.x * hr - 1, p.y - 3}, {p.x + sz.x * hr + 1, p.y + sz.y + 3}, mpTextHi(a * 60 / 255));}
    float kx = p.x + sz.x * ratio, kr = (hov || held) ? sz.y * 1.8f : sz.y * 1.3f;
    dl->AddCircleFilled({kx, p.y + sz.y * 0.5f}, kr, mpKnob(a));
    if (hov && held && dur > 0 && outSeek) {
        float mx = ImGui::GetIO().MousePos.x;
        *outSeek = std::clamp((mx - p.x) / sz.x, 0.0f, 1.0f) * dur;
        return true;
    }
    return false;
}

// 三角形音量条
inline bool volTri(const char* id, ImVec2 sz, int vol, int a, int* outVol) {
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    if (w->SkipItems) return false;
    ImGuiID gid = w->GetID(id);
    ImVec2 p = w->DC.CursorPos;
    ImRect bb(p, {p.x + sz.x, p.y + sz.y});
    ImGui::ItemSize(sz, 0);
    if (!ImGui::ItemAdd(bb, gid)) return false;
    bool hov, held;
    ImGui::ButtonBehavior(bb, gid, &hov, &held);
    ImDrawList* dl = w->DrawList;
    float ratio = vol / 100.0f;
    float topY = p.y + 5, btm = p.y + sz.y - 4;
    dl->AddTriangleFilled({p.x + 1, btm}, {p.x + sz.x - 1, topY}, {p.x + sz.x - 1, btm}, mpTrack(a));
    float fx = p.x + 1 + (sz.x - 2) * ratio;
    float fillTopY = btm - (btm - topY) * ratio;
    if (ratio > 0.01f)
        dl->AddTriangleFilled({p.x + 1, btm}, {fx, fillTopY}, {fx, btm}, mpTrackFill(a));
    // 只在鼠标按住(held)时才调节
    if (held) {
        float mx = ImGui::GetIO().MousePos.x;
        float nr = std::clamp((mx - p.x - 1) / (sz.x - 2), 0.0f, 1.0f);
        int nv = (int)(nr * 100);
        if (nv != vol && outVol) {*outVol = nv; return true;}
    }
    return false;
}

// EQ弹窗矩形输出(供面板 hover 判定)
struct EqPopupRect { float x=0, y=0, w=0, h=0; bool valid=false; };

// ── 均衡器弹出小窗(音乐/视频面板公共实现, #3321 抽取) ──
// popupId/balId/sliderIdPrefix: ImGui id(两面板各自命名空间)
inline void renderEqPopup(const char* popupId, const char* balId, const char* sliderIdPrefix,
                          float fontBase, float btnCenterX, float btnY,
                          float panelX, float panelY, float panelW, float panelH,
                          ViewerState& v, EqPopupRect* out) {
    // (#2581) 超大字体自适应：EQ弹窗尺寸/内边距随面板字号(fontBase)等比放大
    // (基准 fontBase=18px ↔ 360x230)，防止大面板下内容溢出/标签重叠
    float eqK = fontBase / 18.0f;
    float eqPopW = 360.0f * eqK;
    float eqPopH = 230.0f * eqK;
    float eqPopX = std::clamp(btnCenterX - eqPopW * 0.5f, panelX + 8.0f, panelX + panelW - eqPopW - 8.0f);
    float eqPopY = btnY - eqPopH - 2;
    if (eqPopY < 0) eqPopY = panelY + panelH + 2;

    ImGui::SetNextWindowPos({eqPopX, eqPopY});
    ImGui::SetNextWindowSize({eqPopW, eqPopH});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {12 * eqK, 8 * eqK});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {4 * eqK, 6 * eqK});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, mpPopupBgSolid(245));
    ImGui::PushStyleColor(ImGuiCol_Border, mpPopupBorder(120));
    if (ImGui::BeginPopup(popupId, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
          ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar)) {
        if (out) {
            ImRect pr = ImGui::GetCurrentWindow()->Rect();
            out->x = pr.Min.x; out->y = pr.Min.y;
            out->w = pr.Max.x - pr.Min.x; out->h = pr.Max.y - pr.Min.y;
            out->valid = true;
        }

        ImGui::PushFont(nullptr, fontBase);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        float padX = 12.0f * eqK;

        // ── 标题 ──
        ImGui::PushStyleColor(ImGuiCol_Text, mpTitle(255));
        ImGui::TextUnformatted(_("均衡器"));
        ImGui::PopStyleColor();
        ImGui::Separator();

        // ── 声道平衡 ── (滑条带左右微调按钮)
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
            uisl::sliderFloat(balId, &balance, -100.0f, 100.0f, so, &sr);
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

            // 第一行：垂直滑块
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
                char sliderId[8]; snprintf(sliderId, sizeof(sliderId), "%s%d", sliderIdPrefix, i);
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

} // namespace mediapanel
