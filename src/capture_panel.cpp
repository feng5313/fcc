// ============================================================================
// capture_panel.cpp — 截屏录屏设置面板 (#2304/#10879, 实现在 capture::renderPanel)
//
// 面板吸附/跟随机制与图片编辑模式工具面板同款(editor_ui.cpp):
//   打开时默认吸附: 面板左缘紧贴图片右缘, 面板顶与图片顶对齐;
//   屏幕空间不足时钳制在屏幕内(即落入图片内);
//   拖拽面板按最近边缘对(SNAP_THRESHOLD)重新吸附(X/Y 各 4 向);
//   吸附后跟随图片移动/缩放; 面板永不露出屏幕外。
// 布局(#10879): 保存目录(空=灰显默认路径/路径不存在=淡红) → 包含UI|全屏 →
//   视频参数(缩放/帧率/质量/编码/最大时长/音频) →
//   全屏选区截屏|截取图片|录制视频(带快捷键; 录制中状态黄字黑影在按钮下方) →
//   底部居中关闭。Esc关闭由 escCloseImGuiUI() 统一关闭链处理(#2220)。
// 控件行=特效编辑面板同款: <微调按钮 控件 微调按钮> + 右侧标签(长按重复);
// 每项修改经 settingsSave() 置脏持久化(capture 段)。
// 录制中指示器独立于面板可见性绘制(#10865: 红色 1Hz 闪烁圆点 + MM:SS)。
// ============================================================================
#include "capture_recorder.h"

#include "config.h"
#include "i18n.h"
#include "input_handler.h"  // executeUIActionNow(按钮=dispatch单入口)
#include "keybind_system.h"
#include "settings_ui.h"  // settingsSave() 置脏持久化
#include "str_convert.h"
#include "ui_theme.h"  // uiPx 面板缩放
#include "viewer.h"    // g_viewer(图片屏幕矩形)

#include <imgui.h>
#include <imgui_internal.h>  // GImGui->MovingWindow 面板拖拽检测

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>  // IFileOpenDialog(FOS_PICKFOLDERS, 现代选目录方式)

namespace capture {
namespace {

// ── 面板吸附状态机(参考 editor_ui.cpp; snap编码: 0=自由,1~4=边缘对) ──
// snapX: 1=panelL→imgR, 2=panelR→imgL, 3=panelL→imgL, 4=panelR→imgR
// snapY: 1=panelT→imgB, 2=panelB→imgT, 3=panelT→imgT, 4=panelB→imgB
constexpr float SNAP_THRESHOLD = 20.0f;  // 与编辑器工具面板一致
int s_snapX = 0, s_snapY = 0;
int s_repositionFrames = 0;  // 打开后前N帧用实际尺寸精修对齐
bool s_wasOpen = false;      // 打开上升沿(默认吸附初始化)

// 选项值(非下标)→ 下拉框下标; 非法值回退 d(默认项)
int idxOf(int value, const int* vals, int n, int d) {
    for (int i = 0; i < n; i++)
        if (vals[i] == value) return i;
    return d;
}

void checkRow(const char* label, bool* v, bool enabled) {
    ImGui::BeginDisabled(!enabled);
    if (ImGui::Checkbox(label, v)) settingsSave();
    ImGui::EndDisabled();
}

// 目录浏览(IFileDialog FOS_PICKFOLDERS; 面板在主线程=已初始化 STA COM)
bool browseFolder(std::string& outUtf8) {
    IFileOpenDialog* fd = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&fd))))
        return false;
    DWORD opts = 0;
    fd->GetOptions(&opts);
    fd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    bool ok = false;
    if (SUCCEEDED(fd->Show(nullptr))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(fd->GetResult(&item))) {
            PWSTR pathW = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pathW))) {
                outUtf8 = fcc::wideToUtf8(pathW);
                ok = true;
                CoTaskMemFree(pathW);
            }
            item->Release();
        }
    }
    fd->Release();
    return ok;
}

// ── 特效编辑面板同款行控件(长按重复微调 + 右侧标签) ──

bool repeatBtn(const char* label, const ImVec2& size) {
    ImGui::PushButtonRepeat(true);  // 长按连续步进
    bool clicked = ImGui::Button(label, size);
    ImGui::PopButtonRepeat();
    return clicked;
}

// 滑条右侧的可见标签(截断"##"后缀; 与控件行垂直居中对齐)
void labelRight(const char* label) {
    const char* hash = strstr(label, "##");
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    if (hash)
        ImGui::TextUnformatted(label, hash);
    else
        ImGui::TextUnformatted(label);
}

// <按钮 下拉框 >按钮 + 右侧标签(同粒子面板"分类"pComboInt 布局)
// items 各项为 i18n 键(_() 返回字典内稳定指针); 变化时置脏持久化
void comboRow(const char* label, int* v, const char* const* items, int n,
              bool enabled) {
    if (*v < 0 || *v >= n) *v = 0;
    float btnW = ImGui::GetFrameHeight() * 0.7f;
    float comboW = (std::max)(ImGui::CalcItemWidth() - 2.0f * btnW - 4.0f, 40.0f);
    bool changed = false;
    ImGui::BeginDisabled(!enabled);
    ImGui::PushID(label);
    if (repeatBtn("<", {btnW, 0}) && *v > 0) {
        *v -= 1;
        changed = true;
    }
    ImGui::SameLine(0, 2);
    ImGui::SetNextItemWidth(comboW);
    if (ImGui::BeginCombo("##c", _(items[*v]))) {
        for (int i = 0; i < n; i++) {
            bool sel = (*v == i);
            if (ImGui::Selectable(_(items[i]), sel)) {
                *v = i;
                changed = true;
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine(0, 2);
    if (repeatBtn(">", {btnW, 0}) && *v + 1 < n) {
        *v += 1;
        changed = true;
    }
    ImGui::PopID();
    ImGui::EndDisabled();
    labelRight(label);
    if (changed) settingsSave();
}

// <按钮 滑条 >按钮 + 右侧标签(step=微调步进)
void sliderRowI(const char* label, int* v, int mn, int mx, int step,
                bool enabled) {
    float btnW = ImGui::GetFrameHeight() * 0.7f;
    float sliderW = (std::max)(ImGui::CalcItemWidth() - 2.0f * btnW - 4.0f, 40.0f);
    bool changed = false;
    ImGui::BeginDisabled(!enabled);
    ImGui::PushID(label);
    if (repeatBtn("<", {btnW, 0})) {
        *v = std::clamp(*v - step, mn, mx);
        changed = true;
    }
    ImGui::SameLine(0, 2);
    ImGui::SetNextItemWidth(sliderW);
    if (ImGui::SliderInt("##c", v, mn, mx, "%d")) changed = true;
    ImGui::SameLine(0, 2);
    if (repeatBtn(">", {btnW, 0})) {
        *v = std::clamp(*v + step, mn, mx);
        changed = true;
    }
    ImGui::PopID();
    ImGui::EndDisabled();
    labelRight(label);
    if (changed) settingsSave();
}

void sliderRowD(const char* label, double* v, double mn, double mx, double step,
                const char* fmt, bool enabled) {
    float btnW = ImGui::GetFrameHeight() * 0.7f;
    float sliderW = (std::max)(ImGui::CalcItemWidth() - 2.0f * btnW - 4.0f, 40.0f);
    bool changed = false;
    float f = (float)*v;  // 本 ImGui 版无 SliderDouble → float 中转
    ImGui::BeginDisabled(!enabled);
    ImGui::PushID(label);
    if (repeatBtn("<", {btnW, 0})) {
        f = std::clamp(f - (float)step, (float)mn, (float)mx);
        changed = true;
    }
    ImGui::SameLine(0, 2);
    ImGui::SetNextItemWidth(sliderW);
    if (ImGui::SliderFloat("##c", &f, (float)mn, (float)mx, fmt)) changed = true;
    ImGui::SameLine(0, 2);
    if (repeatBtn(">", {btnW, 0})) {
        f = std::clamp(f + (float)step, (float)mn, (float)mx);
        changed = true;
    }
    ImGui::PopID();
    ImGui::EndDisabled();
    labelRight(label);
    if (changed) {
        *v = (double)f;
        settingsSave();
    }
}

// 黄色字体带黑色阴影的文字(#10881; 阴影=右下偏移1px黑字打底)
void textYellowShadow(const char* s) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    dl->AddText(ImVec2(p.x + 1.0f, p.y + 1.0f), IM_COL32(0, 0, 0, 220), s);
    dl->AddText(p, IM_COL32(255, 210, 0, 255), s);
    ImVec2 ts = ImGui::CalcTextSize(s);
    ImGui::Dummy(ts);  // 占位(保持布局参与)
}

// 录制中指示器(需求#10865/#10882): 红色 1Hz 闪烁圆点 + MM:SS, 面板关闭也绘制。
// 显示在图片右上角内侧(无图回退屏幕右上角); 属 ImGui UI 层 — 勾"包含UI"时
// 随截图/录屏入镜(#10881)。
void renderIndicator() {
    const double e = recordingElapsedSec();
    bool lit = std::fmod(e, 1.0) < 0.5;  // 1Hz 亮/暗交替
    ImColor dot(220, 40, 40, lit ? 255 : 70);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    auto& v = g_viewer;
    float cx, cy;
    if (v.dimsLoaded && v.baseW > 0 && v.baseH > 0) {
        // 图片旋转包围盒右上角内侧(与 imageArea 同源公式)
        float icx = v.screenW * 0.5f + v.offsetX;
        float icy = v.screenH * 0.5f + v.offsetY;
        float hw = v.baseW * v.scale * 0.5f;
        float hh = v.baseH * v.scale * 0.5f;
        if (v.isRotated90()) std::swap(hw, hh);
        float rad = v.rotation * 3.14159265f / 180.0f;
        float c = fabsf(cosf(rad)), s = fabsf(sinf(rad));
        float bw = hw * c + hh * s, bh = hw * s + hh * c;
        cx = icx + bw - 144.0f;  // 距图片右缘内缩(#2311风主指示: 左移80px)
        cy = icy - bh + 18.0f;  // 距图片顶缘内缩
    } else {
        const ImVec2 io = ImGui::GetIO().DisplaySize;
        cx = io.x - 140.0f;
        cy = 36.0f;
    }
    dl->AddCircleFilled(ImVec2(cx, cy), 7.0f, dot);
    char mmss[16];
    snprintf(mmss, sizeof(mmss), "%02d:%02d", (int)(e / 60.0), (int)e % 60);
    // #10883: 时间文字黑色阴影打底 + 恒亮不闪烁(仅红点保持 1Hz 闪烁)
    ImVec2 tp(cx + 12.0f, cy - ImGui::GetTextLineHeight() * 0.5f);
    dl->AddText(ImVec2(tp.x + 1.0f, tp.y + 1.0f), IM_COL32(0, 0, 0, 220), mmss);
    dl->AddText(tp, IM_COL32(220, 40, 40, 255), mmss);
}

}  // namespace

// 每帧调用(渲染循环内, 面板关了指示器照画)
void renderPanel() {
    if (isRecording()) renderIndicator();
    if (!isPanelOpen()) {
        s_wasOpen = false;
        return;
    }

    // ── 吸附定位(参考图片编辑模式工具面板) ──
    const float realSW = g_viewer.screenW > 0 ? g_viewer.screenW : 1920.0f;
    const float realSH = g_viewer.screenH > 0 ? g_viewer.screenH : 1080.0f;
    auto clampPanelToScreen = [&](float& x, float& y, float w, float h) {
        const float m = 8.0f;
        float maxX = (std::max)(m, realSW - w - m);
        float maxY = (std::max)(m, realSH - h - m);
        if (x < m) x = m;
        if (y < m) y = m;
        if (x > maxX) x = maxX;
        if (y > maxY) y = maxY;
    };
    // 当前图片屏幕矩形 (旋转90/270时宽高互换)
    auto imageRect = [&](float& l, float& t, float& r, float& b) {
        float cx = realSW * 0.5f + g_viewer.offsetX;
        float cy = realSH * 0.5f + g_viewer.offsetY;
        float halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
        float halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
        if (g_viewer.isRotated90()) std::swap(halfW, halfH);
        l = cx - halfW;
        t = cy - halfH;
        r = cx + halfW;
        b = cy + halfH;
    };

    const bool justOpened = !s_wasOpen;
    s_wasOpen = true;
    if (justOpened) {
        // 默认吸附位置: 面板左缘紧贴图片右缘, 顶部与图片顶对齐
        float px = realSW * 0.5f + 50.0f, py = 8.0f;
        if (g_viewer.dimsLoaded) {
            float imgL, imgT, imgR, imgB;
            imageRect(imgL, imgT, imgR, imgB);
            px = imgR;
            py = imgT;
        }
        clampPanelToScreen(px, py, uiPx(360.0f), uiPx(200.0f));
        ImGui::SetNextWindowPos(ImVec2(px, py), ImGuiCond_Always);
        s_repositionFrames = 3;
        s_snapX = 1;  // panelL→imgR
        s_snapY = 3;  // panelT→imgT
    }
    ImGui::SetNextWindowSize(ImVec2(uiPx(360.0f), 0), ImGuiCond_FirstUseEver);

    bool open = true;
    if (!ImGui::Begin(_(u8"截屏录屏设置"), &open,
                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize)) {
        if (!open) togglePanel();
        ImGui::End();
        return;
    }
    if (!open) {
        togglePanel();
        ImGui::End();
        return;
    }

    // 打开后前N帧: 用实际窗口尺寸精修对齐(AlwaysAutoResize 需数帧收敛)
    if (s_repositionFrames > 0 && g_viewer.dimsLoaded) {
        ImVec2 winSize = ImGui::GetWindowSize();
        float imgL, imgT, imgR, imgB;
        imageRect(imgL, imgT, imgR, imgB);
        float px = imgR, py = imgT;
        clampPanelToScreen(px, py, winSize.x, winSize.y);
        ImGui::SetWindowPos(ImVec2(px, py));
        s_repositionFrames--;
    } else if (g_viewer.dimsLoaded) {
        // ── 面板边缘吸附图片边缘 + 吸附后跟随图片移动/缩放 ──
        ImVec2 curPos = ImGui::GetWindowPos();
        ImVec2 curSize = ImGui::GetWindowSize();
        float imgL, imgT, imgR, imgB;
        imageRect(imgL, imgT, imgR, imgB);
        float pL = curPos.x, pT = curPos.y;
        float pR = curPos.x + curSize.x, pB = curPos.y + curSize.y;

        bool isMovingThis = false;  // 用户正在拖拽本面板
        {
            ImGuiWindow* win = ImGui::GetCurrentWindowRead();
            if (win && GImGui->MovingWindow == win) isMovingThis = true;
        }

        auto targetXForSnap = [&](int snap) -> float {
            switch (snap) {
            case 1: return imgR;               // panelL→imgR
            case 2: return imgL - curSize.x;   // panelR→imgL
            case 3: return imgL;               // panelL→imgL
            case 4: return imgR - curSize.x;   // panelR→imgR
            default: return curPos.x;
            }
        };
        auto targetYForSnap = [&](int snap) -> float {
            switch (snap) {
            case 1: return imgB;               // panelT→imgB
            case 2: return imgT - curSize.y;   // panelB→imgT
            case 3: return imgT;               // panelT→imgT
            case 4: return imgB - curSize.y;   // panelB→imgB
            default: return curPos.y;
            }
        };

        if (isMovingThis) {
            // 拖拽面板: 按最近边缘对重新吸附(X/Y 各 4 向)
            float newX = curPos.x, newY = curPos.y;
            int newSnapX = 0, newSnapY = 0;
            float bestDX = SNAP_THRESHOLD + 1;
            if (std::abs(pL - imgR) < bestDX) { bestDX = std::abs(pL - imgR); newX = imgR; newSnapX = 1; }
            if (std::abs(pR - imgL) < bestDX) { bestDX = std::abs(pR - imgL); newX = imgL - curSize.x; newSnapX = 2; }
            if (std::abs(pL - imgL) < bestDX) { bestDX = std::abs(pL - imgL); newX = imgL; newSnapX = 3; }
            if (std::abs(pR - imgR) < bestDX) { bestDX = std::abs(pR - imgR); newX = imgR - curSize.x; newSnapX = 4; }
            float bestDY = SNAP_THRESHOLD + 1;
            if (std::abs(pT - imgB) < bestDY) { bestDY = std::abs(pT - imgB); newY = imgB; newSnapY = 1; }
            if (std::abs(pB - imgT) < bestDY) { bestDY = std::abs(pB - imgT); newY = imgT - curSize.y; newSnapY = 2; }
            if (std::abs(pT - imgT) < bestDY) { bestDY = std::abs(pT - imgT); newY = imgT; newSnapY = 3; }
            if (std::abs(pB - imgB) < bestDY) { bestDY = std::abs(pB - imgB); newY = imgB - curSize.y; newSnapY = 4; }
            s_snapX = newSnapX;
            s_snapY = newSnapY;
            if (newSnapX || newSnapY) {
                clampPanelToScreen(newX, newY, curSize.x, curSize.y);
                ImGui::SetWindowPos(ImVec2(newX, newY));
            }
        } else if (s_snapX || s_snapY) {
            // 已吸附未被拖拽: 每帧跟随图片移动/缩放
            float targetX = targetXForSnap(s_snapX);
            float targetY = targetYForSnap(s_snapY);
            clampPanelToScreen(targetX, targetY, curSize.x, curSize.y);
            if (std::abs(curPos.x - targetX) > 0.5f ||
                std::abs(curPos.y - targetY) > 0.5f)
                ImGui::SetWindowPos(ImVec2(targetX, targetY));
        }
    }
    // 最终钳制: 任何路径后面板都不得露出屏幕外
    {
        ImVec2 p = ImGui::GetWindowPos();
        ImVec2 sz = ImGui::GetWindowSize();
        float x = p.x, y = p.y;
        clampPanelToScreen(x, y, sz.x, sz.y);
        if (std::abs(x - p.x) > 0.5f || std::abs(y - p.y) > 0.5f)
            ImGui::SetWindowPos(ImVec2(x, y));
    }

    const bool rec = isRecording();
    const bool plug = pluginAvailable();
    const bool lockCfg = rec || isStopping();  // 会话参数录制中锁定(开始时读取)
    const bool editable = !lockCfg;

    // 行控件宽度域(<钮 控件 >钮 组占内容区 62%)
    float contentW = ImGui::GetWindowContentRegionMax().x -
                     ImGui::GetWindowContentRegionMin().x;
    ImGui::PushItemWidth(contentW * 0.62f);

    // ── 保存目录(空=用户图片目录) ──
    static char s_dirBuf[1536] = {};
    static std::string s_lastDir;
    if (s_lastDir != g_config.captureSaveDir) {
        strncpy(s_dirBuf, g_config.captureSaveDir.c_str(), sizeof(s_dirBuf) - 1);
        s_dirBuf[sizeof(s_dirBuf) - 1] = 0;
        s_lastDir = g_config.captureSaveDir;
    }
    // 空=灰色hint显示默认路径; 非空且目录不存在=淡红文字
    {
        bool bad = !g_config.captureSaveDir.empty() &&
                   !std::filesystem::exists(fcc::utf8ToWide(g_config.captureSaveDir));
        if (bad)
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.45f, 0.45f, 1.0f));
        if (ImGui::InputTextWithHint("##dir", defaultSaveDir().c_str(), s_dirBuf,
                                     sizeof(s_dirBuf))) {
            g_config.captureSaveDir = s_dirBuf;
            s_lastDir = s_dirBuf;
            settingsSave();
        }
        if (bad) ImGui::PopStyleColor();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(_("浏览..."))) {
        std::string picked;
        if (browseFolder(picked)) {
            g_config.captureSaveDir = picked;
            settingsSave();
        }
    }

    // ── 包含UI | 全屏(会话参数, 录制中锁定) ──
    ImGui::BeginDisabled(lockCfg);
    if (ImGui::Checkbox(_("包含UI"), &g_config.captureIncludeUI)) settingsSave();
    ImGui::SameLine();
    if (ImGui::Checkbox(_("全屏"), &g_config.captureFullscreen)) settingsSave();
    ImGui::EndDisabled();

    // ── 视频(未录制可编辑; 录制中会话参数锁定) ──
    ImGui::Spacing();
    // #10884: 分辨率预设 — 非"按比例"时锁定编码高度(宽按比例), 禁用缩放条
    {
        static const int kResVals[] = {0, 2160, 1440, 1080, 720, 480};
        static const char* const kResKeys[] = {u8"按比例", u8"4K (2160p)",
                                               u8"1440p", u8"1080p", u8"720p",
                                               u8"480p"};
        int idx = idxOf(g_config.videoRecResPreset, kResVals, 6, 0);
        comboRow(_("视频分辨率"), &idx, kResKeys, 6, editable);
        g_config.videoRecResPreset = kResVals[idx];  // 非法值回退规范化
    }
    // 视频缩放比例: 开始时图片区域分辨率×此值=最终编码分辨率(0.1~2);
    // 分辨率预设生效时禁用
    sliderRowD(_("视频缩放比例"), &g_config.videoRecScale, 0.1, 2.0, 0.01,
               "%.2f", editable && g_config.videoRecResPreset == 0);
    sliderRowI(_("帧率"), &g_config.videoRecFps, 1, 60, 1, editable);
    sliderRowI(_("视频质量"), &g_config.videoRecQuality, 1, 100, 1, editable);
    static const char* const kCodecKeys[] = {u8"H.264", u8"HEVC"};
    comboRow(_("视频编码"), &g_config.videoRecCodec, kCodecKeys, 2, editable);
    {
        std::string hw = hwEncoderName(g_config.videoRecCodec);
        if (!hw.empty()) {
            ImGui::TextDisabled("%s %s", _("编码器:"), hw.c_str());
        } else if (!plug) {
            ImGui::TextColored(ImVec4(0.9f, 0.3f, 0.3f, 1.0f), "%s",
                               _("视频编码插件不可用"));
        } else {
            ImGui::TextColored(ImVec4(0.9f, 0.3f, 0.3f, 1.0f), "%s",
                               _("未检测到硬件编码器"));
        }
    }
    sliderRowI(_("视频最大时长"), &g_config.videoRecMaxDuration, 5, 600, 5, true);
    checkRow(_("录制音频"), &g_config.videoRecAudio, editable);
    {
        static const int kBrVals[] = {128, 192, 256, 320};
        static const char* const kBrLabel[] = {u8"128", u8"192", u8"256", u8"320"};
        int idx = idxOf(g_config.videoRecAudioBitrate, kBrVals, 4, 1);
        comboRow(_("音频码率"), &idx, kBrLabel, 4,
                 editable && g_config.videoRecAudio);
        g_config.videoRecAudioBitrate = kBrVals[idx];
    }

    // ── 操作按钮(统一走 dispatch 单入口; 各占一行, 右侧显示相应快捷键) ──
    ImGui::Spacing();
    {
        auto actionBtn = [](const char* label, const char* action, bool enabled) {
            ImGui::BeginDisabled(!enabled);
            if (ImGui::Button(label)) executeUIActionNow(action);
            ImGui::EndDisabled();
            std::string sc = keybinds().shortcutForAction(action);
            if (!sc.empty()) {
                ImGui::SameLine(0, 8);
                ImGui::TextDisabled("%s", sc.c_str());
            }
        };
#ifdef _WIN32
        actionBtn(_("全屏选区截屏"), "screenshot_fullscreen", true);
#endif
        actionBtn(_("截取图片"), "screenshot", true);
        actionBtn(rec ? _("停止录屏") : _("录制视频"), "toggle_recording",
                  rec || plug);
    }
    // 录制中状态: 黄色字体带黑色阴影, 显示在"录制视频"按钮下方(#10881)
    if (rec) {
        double e = recordingElapsedSec();
        char status[64];
        snprintf(status, sizeof(status), "%s %02d:%02d  %s %lld", _("录屏中"),
                 (int)(e / 60.0), (int)e % 60, _("已录帧"), recordingFrames());
        textYellowShadow(status);
    }

    // ── 底部居中关闭 ──
    ImGui::Spacing();
    ImGui::Separator();
    {
        const char* label = _("关闭");
        float bw = ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.0f;
        float avail = ImGui::GetContentRegionAvail().x;
        if (avail > bw)
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - bw) * 0.5f);
        if (ImGui::Button(label)) togglePanel();
    }

    ImGui::PopItemWidth();
    ImGui::End();
}

}  // namespace capture
