// ============================================================================
// capture_panel.cpp — 截屏录屏设置面板 (#2304, 实现在 capture::renderPanel)
//
// 控件行=特效编辑面板同款: <微调按钮 控件 微调按钮> + 右侧标签(长按重复);
// 每项修改经 settingsSave() 置脏持久化(capture 段)。
// 录制中指示器独立于面板可见性绘制(#10865: 红色 1Hz 闪烁圆点 + MM:SS)。
// ============================================================================
#include "capture_recorder.h"

#include "config.h"
#include "i18n.h"
#include "keybind_system.h"
#include "settings_ui.h"  // settingsSave() 置脏持久化
#include "str_convert.h"
#include "ui_theme.h"  // uiPx 面板缩放

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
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

bool s_firstShow = true;  // 面板再次打开时重新居中一次

// 选项值(非下标)→ 下拉框下标; 非法值回退 d(默认项)
int idxOf(int value, const int* vals, int n, int d) {
    for (int i = 0; i < n; i++)
        if (vals[i] == value) return i;
    return d;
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

void checkRow(const char* label, bool* v, bool enabled) {
    ImGui::BeginDisabled(!enabled);
    if (ImGui::Checkbox(label, v)) settingsSave();
    ImGui::EndDisabled();
}

// 快捷键显示行: 左标签 + 右对齐按键串(实际键位到键鼠设置 UI 修改)
void shortcutRow(const char* label, const std::string& sc) {
    ImGui::TextUnformatted(label);
    const char* show = sc.empty() ? "-" : sc.c_str();
    float w = ImGui::CalcTextSize(show).x;
    float avail = ImGui::GetContentRegionAvail().x;  // 光标已在label行右侧
    if (avail > w + 4.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - w);
    ImGui::TextDisabled("%s", show);
}

// 录制中指示器(需求#10865): 红色 1Hz 闪烁圆点 + MM:SS, 面板关闭也绘制
void renderIndicator() {
    const double e = recordingElapsedSec();
    bool lit = std::fmod(e, 1.0) < 0.5;  // 1Hz 亮/暗交替
    ImColor dot(220, 40, 40, lit ? 255 : 70);
    const ImVec2 io = ImGui::GetIO().DisplaySize;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float cx = io.x - 140.0f, cy = 36.0f;
    dl->AddCircleFilled(ImVec2(cx, cy), 7.0f, dot);
    char mmss[16];
    snprintf(mmss, sizeof(mmss), "%02d:%02d", (int)(e / 60.0), (int)e % 60);
    dl->AddText(ImVec2(cx + 12.0f, cy - ImGui::GetTextLineHeight() * 0.5f),
                ImColor(220, 40, 40, lit ? 255 : 140), mmss);
}

}  // namespace

// 每帧调用(渲染循环内, 面板关了指示器照画)
void renderPanel() {
    if (isRecording()) renderIndicator();
    if (!isPanelOpen()) return;

    if (s_firstShow) {
        ImGui::SetNextWindowPos(
            ImVec2(ImGui::GetIO().DisplaySize.x * 0.5f - uiPx(170.0f),
                   ImGui::GetIO().DisplaySize.y * 0.5f - uiPx(200.0f)),
            ImGuiCond_Always);
        s_firstShow = false;
    }
    ImGui::SetNextWindowSize(ImVec2(uiPx(360.0f), 0), ImGuiCond_FirstUseEver);

    bool open = true;
    if (!ImGui::Begin(_(u8"截屏录屏设置"), &open,
                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize)) {
        if (!open) {
            s_firstShow = true;
            togglePanel();
        }
        ImGui::End();
        return;
    }
    if (!open) {
        s_firstShow = true;
        togglePanel();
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
    if (ImGui::InputTextWithHint("##dir", _("保存目录"), s_dirBuf, sizeof(s_dirBuf))) {
        g_config.captureSaveDir = s_dirBuf;
        s_lastDir = s_dirBuf;
        settingsSave();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(_("浏览..."))) {
        std::string picked;
        if (browseFolder(picked)) {
            g_config.captureSaveDir = picked;
            settingsSave();
        }
    }

    // ── 图片 ──
    ImGui::Spacing();
    if (ImGui::RadioButton(_("PNG(无损)"), g_config.captureImageFormat == 0)) {
        g_config.captureImageFormat = 0;
        settingsSave();
    }
    ImGui::SameLine();
    if (ImGui::RadioButton(_("JPEG"), g_config.captureImageFormat == 1)) {
        g_config.captureImageFormat = 1;
        settingsSave();
    }
    sliderRowI(_("图片质量"), &g_config.jpegQuality, 1, 100, 1, true);

    // ── 视频(未录制可编辑; 录制中会话参数锁定) ──
    ImGui::Spacing();
    // 视频缩放比例: 开始时图片区域分辨率×此值=最终编码分辨率(0.1~2)
    sliderRowD(_("视频缩放比例"), &g_config.videoRecScale, 0.1, 2.0, 0.05, "%.2f",
               editable);
    static const int kFpsVals[] = {24, 30, 60};
    static const char* const kFpsKeys[] = {u8"24", u8"30", u8"60"};
    {
        int idx = idxOf(g_config.videoRecFps, kFpsVals, 3, 1);
        comboRow(_("帧率"), &idx, kFpsKeys, 3, editable);
        g_config.videoRecFps = kFpsVals[idx];  // 非法值被下拉框回写规范化
    }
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
    checkRow(_("录制UI"), &g_config.videoRecIncludeUI, true);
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

    // ── 快捷键(只读显示, 键鼠 UI 可修改) ──
    ImGui::Spacing();
    ImGui::TextUnformatted(_("快捷键"));
    shortcutRow(_("截屏"), keybinds().shortcutForAction("screenshot"));
    shortcutRow(_("录屏"), keybinds().shortcutForAction("toggle_recording"));
    shortcutRow(_("全屏截屏"), keybinds().shortcutForAction("screenshot_fullscreen"));

    // ── 录制操作(录制中: 状态显示在停止按钮右侧) ──
    ImGui::Spacing();
    if (rec) {
        ImGui::BeginDisabled(isStopping());
        if (ImGui::Button(_("停止录屏"))) toggleRecording();
        ImGui::EndDisabled();
        double e = recordingElapsedSec();
        char status[64];
        snprintf(status, sizeof(status), "%s %02d:%02d  %s %lld", _("录屏中"),
                 (int)(e / 60.0), (int)e % 60, _("已录帧"), recordingFrames());
        ImGui::SameLine();
        ImGui::TextUnformatted(status);
    } else {
        ImGui::BeginDisabled(!plug);
        if (ImGui::Button(_("开始录屏"))) toggleRecording();
        ImGui::EndDisabled();
    }

    ImGui::PopItemWidth();
    ImGui::End();
}

}  // namespace capture
