// ============================================================================
// capture_panel.cpp — 截屏录屏设置面板 (#2304, 实现在 capture::renderPanel)
//
// 风格参照特效编辑面板(particle_ui: NoCollapse+AlwaysAutoResize, 首开居中)。
// 每项修改经 settingsSave() 置脏持久化(capture 段, settings_ui 保存/加载对称)。
// 录制中指示器独立于面板可见性绘制(需求#10865: 红色 1Hz 闪烁圆点 + MM:SS)。
// ============================================================================
#include "capture_recorder.h"

#include "config.h"
#include "i18n.h"
#include "input_handler.h"  // queueUIAction(打开键鼠设置)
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

// 组合框行(label 左 + 右侧下拉; items 各项为 i18n 键, _() 返回字典内稳定指针)
void comboRow(const char* label, int* v, const char* const* items, int n,
              bool enabled) {
    if (*v < 0 || *v >= n) *v = 0;
    ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.52f);
    ImGui::TextUnformatted(label);
    ImGui::SameLine();
    ImGui::BeginDisabled(!enabled);
    ImGui::PushID(label);
    if (ImGui::BeginCombo("##c", _(items[*v]))) {
        for (int i = 0; i < n; i++) {
            bool sel = (*v == i);
            if (ImGui::Selectable(_(items[i]), sel)) {
                *v = i;
                settingsSave();
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::PopID();
    ImGui::EndDisabled();
    ImGui::PopItemWidth();
}

void sliderRow(const char* label, int* v, int mn, int mx, const char* fmt,
               bool enabled) {
    ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.52f);
    ImGui::TextUnformatted(label);
    ImGui::SameLine();
    ImGui::BeginDisabled(!enabled);
    ImGui::PushID(label);  // 多次调用共用"##c"控件ID → 按label区分(同comboRow)
    if (ImGui::SliderInt("##c", v, mn, mx, fmt)) settingsSave();
    ImGui::PopID();
    ImGui::EndDisabled();
    ImGui::PopItemWidth();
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
    const bool lockCfg = rec || isStopping();  // 会话参数录制中锁定(开始录制时读取)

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
    {
        int q = g_config.jpegQuality;
        // label 作显示文本(本面板仅此一个直接label滑条), ID独立避免与##c族冲突
        if (ImGui::SliderInt(_("图片质量"), &q, 1, 100)) {
            g_config.jpegQuality = q;
            settingsSave();
        }
    }

    // ── 视频 ──
    ImGui::Spacing();
    static const int kResVals[] = {0, 2160, 1440, 1080, 720, 480};
    static const char* const kResKeys[] = {u8"原始分辨率", u8"2160p", u8"1440p",
                                           u8"1080p", u8"720p", u8"480p"};
    {
        int idx = idxOf(g_config.videoRecResolution, kResVals, 6, 3);
        comboRow(_("视频分辨率"), &idx, kResKeys, 6, lockCfg);
        g_config.videoRecResolution = kResVals[idx];
    }
    static const int kFpsVals[] = {24, 30, 60};
    static const char* const kFpsKeys[] = {u8"24", u8"30", u8"60"};
    {
        int idx = idxOf(g_config.videoRecFps, kFpsVals, 3, 1);
        comboRow(_("帧率"), &idx, kFpsKeys, 3, lockCfg);
        g_config.videoRecFps = kFpsVals[idx];  // 非法值被下拉框回写规范化
    }
    sliderRow(_("视频质量"), &g_config.videoRecQuality, 1, 100, "%d", lockCfg);
    static const char* const kCodecKeys[] = {u8"H.264", u8"HEVC"};
    comboRow(_("视频编码"), &g_config.videoRecCodec, kCodecKeys, 2, lockCfg);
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
    sliderRow(_("视频最大时长"), &g_config.videoRecMaxDuration, 5, 600, "%d", true);
    checkRow(_("录制音频"), &g_config.videoRecAudio, lockCfg);
    {
        static const int kBrVals[] = {128, 192, 256, 320};
        static const char* const kBrLabel[] = {u8"128", u8"192", u8"256", u8"320"};
        int idx = idxOf(g_config.videoRecAudioBitrate, kBrVals, 4, 1);
        comboRow(_("音频码率"), &idx, kBrLabel, 4, lockCfg && g_config.videoRecAudio);
        g_config.videoRecAudioBitrate = kBrVals[idx];
    }

    // ── 快捷键(只读显示, 键鼠 UI 可修改) ──
    ImGui::Spacing();
    shortcutRow(_("截屏"), keybinds().shortcutForAction("screenshot"));
    shortcutRow(_("录屏"), keybinds().shortcutForAction("toggle_recording"));
    shortcutRow(_("全屏截屏"), keybinds().shortcutForAction("screenshot_fullscreen"));
    if (ImGui::Button(_("在键鼠设置中修改")))
        queueUIAction("toggle_keybind_settings");

    // ── 录制状态/操作 ──
    ImGui::Spacing();
    if (rec) {
        double e = recordingElapsedSec();
        char status[64];
        snprintf(status, sizeof(status), "%s %02d:%02d  %s %lld", _("录屏中"),
                 (int)(e / 60.0), (int)e % 60, _("已录帧"), recordingFrames());
        ImGui::TextUnformatted(status);
    } else {
        ImGui::TextDisabled("%s", _("录屏中"));  // 状态标签(空闲时显示区)
        ImGui::SameLine();
        ImGui::TextDisabled("-");
    }
    ImGui::BeginDisabled(!plug || isStopping());
    if (ImGui::Button(rec ? _("停止录屏") : _("开始录屏"))) toggleRecording();
    ImGui::EndDisabled();

    ImGui::End();
}

}  // namespace capture
