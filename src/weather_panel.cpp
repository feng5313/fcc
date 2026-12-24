// ============================================================================
// weather_panel.cpp — 天气/天空/海洋 配置 UI (ImGui 分区, 双入口复用)
//
// 入口1: 线框设置面板 (settings_ui.cpp curve physics 窗口) — 选择
//        「天空」属性 → skySection(); 「水面」属性 → waterSection()
//        (水面可选 海洋/水波 两种模式)。
// 入口2: K键 / 右键菜单独立窗口 drawWeatherPanel() (分区组合)。
// 编辑直接写 weather::params() (主循环 autoSaveIfChanged 自动持久化到
// 本图 .fcc.json "weather" 节)。
// 特效质量跟随全局特效级别 (aq), 面板不再单独设置 (#2100 反馈#3)。
// ============================================================================
#include "weather_system.h"
#include "config.h"
#include "curve.h"            // hasSkySurfaceCurves/hasWaterSurfaceCurves
#include "particle/particle_ui.h"  // 水波slot参数读写 (#10231 水面分区)
#include "viewer.h"
#include "i18n.h"             // _() 状态词条翻译
#include "keybind_system.h"
#include "log.h"
#include "imgui.h"
#include "panel_snap.h"      // psnap 统一面板吸附管理器 (#2603)
#include "dx11_context.h"     // g_fastRenderMode
#include "ui_theme.h"         // uiPx (#2581 超大字体面板自适应)
#include "ui_slider.h"        // 统一滑条控件(#2679): 微调步进=10幂 + 数值归整到步进倍数
#include "adaptive_quality.h"  // (#2361) fastRenderBypass: 用户授权档天气面板解锁

#include <algorithm>   // std::clamp/std::max
#include <cfloat>      // FLT_MAX (#3473 面板宽约束上限)
#include <cmath>
#include <cstdio>
#include <cstring>    // strstr/strchr
#include <string>
#include <tuple>

extern ViewerState g_viewer;
extern void settingsSave();   // settings_ui.cpp: 全局 config 置脏落盘

void weatherTogglePanel() {
    // 风主令: 视频/GIF模式禁止打开面板 (音乐模式允许); 已开时toggled=关闭, 不受限
    // 3D模型查看模式(fbx)不需要特效支持(天空/海洋为图片特效) — 同款禁止(#2636)
    if (((g_viewer.isVideo || g_viewer.isAnimatedGif) ||
         (g_viewer.fbxPlayer.isLoaded() || g_viewer.pendingFbxLoad)) &&
        !g_config.weatherPanelOpen)
        return;
    g_config.weatherPanelOpen = !g_config.weatherPanelOpen;
}

namespace weather {
namespace ui {

// ── 统一标签列宽 (#15193 风主令) ──────────────────────────────────────────
// 右侧标签按各自文本实测宽预留 → 长标签行(「水流速度 (米/秒)」「更新周期
// (分钟)」等)滑条被挤窄, 同面板滑条不等长。改按面板全部滑条 label 的最大
// 文本宽统一预留 (同 photo_editor/editor_ui.cpp s_sliderLabelW 惯例):
// 所有滑条等长对齐, 最长译文仍完整显示不裁切。
static float s_labelColW = 0.0f;

void syncLabelColW() {
    const char* labels[] = {
        _("时刻 (0-24时)"), _("循环速度 (分/秒)"), _("太阳方位 (度)"),
        _("太阳高度 (度)"), _("月相"), _("大气浑浊度"), _("地平线雾"),
        _("星空强度"), _("星空方位"), _("星空俯仰"), _("曝光"),
        _("云覆盖率"), _("云密度"), _("云底高度 (米)"), _("云层厚度 (米)"),
        _("云细节侵蚀"), _("云演化"), _("云风速 (米/秒)"), _("云风向 (度)"),
        _("云交互"), _("降水强度"), _("闪电强度"), _("更新周期 (分钟)"),
        _("天际线"), _("边缘融合"), _("场景光照影响"),
        _("水面远近"), _("折射幅度"), _("涟漪强度"), _("衰减速度"),
        _("透视效果"), _("波纹速度"), _("光照水平角度"), _("光照俯仰角度"),
        _("光照强度"), _("环境光系数"), _("微风系数"), _("声浪系数"),
        _("波高 (米)"), _("波长 (米)"), _("波峰陡度"), _("细节波"), _("波速"),
        _("水流速度 (米/秒)"), _("水流方向 (度)"), _("相机视高 (米)"),
        _("相机视角 (度)"), _("水色色相"), _("清澈度"), _("反射强度"),
        _("折射强度"), _("泡沫量"), _("太阳耀斑"), _("云影强度"),
        _("交互波强度"), _("岸边坡度")
    };
    float maxW = 0.0f;
    for (const char* l : labels) {
        float w = ImGui::CalcTextSize(uisl::stripParens(l).c_str()).x;  // (#3473) 剥离括号后算列宽
        if (w > maxW) maxW = w;
    }
    s_labelColW = maxW;
}

// ── 带左右微调按钮的滑条 (控件本体在 ui_slider.cpp 统一实现, #2679) ──
// [<按钮][滑条][>按钮][右侧标签]; 长按按 io.KeyRepeatRate 重复
// 本面板差异: 滑条+按钮占可用宽度62%上限, 尾部标签按统一列宽预留
// (s_labelColW — #15193 等长对齐; 未同步时回退实测宽, #2581超大字体不裁切);
// 步进下限由显示精度决定(整数显示→步进≥1), 保证每次微调可见变化;
// step>0 = 显式期望步进(仍对齐10幂, 覆盖默认的 (hi-lo)/1000 推档)
static bool sliderF(const char* label, float* v, float lo, float hi,
                    const char* fmt = "%.2f", float step = 0.0f) {
    uisl::Opts o;
    o.fmt = fmt;
    o.step = step;
    o.useItemWidth = false;
    o.widthRatioCap = 0.62f;
    o.labelW = s_labelColW > 0.0f ? s_labelColW : -1.0f;
    return uisl::sliderFloat(label, v, lo, hi, o);
}

static void sectionTitle(const char* title) {
    ImGui::TextColored(ImVec4(0.55f, 0.75f, 1.0f, 1.0f), "%s", title);
}

// ============================================================================
// 自定义预设区 (天空/海洋共用; 布局参考特效编辑面板 particle_ui)
//   内置预设行: 一行2个名称按钮=应用, 无改名/删除 (#3424)
//   自定义预设行: [名称按钮=应用][改名][删除]
//   编辑行: 名称按钮位置直接变输入框 (#2792/#13686 同图层改名 c64fd006):
//           Enter/失焦=确定, Esc=取消
//   尾行:   [保存为预设][恢复默认]
// ============================================================================
static void customPresetUI(bool sky) {
    auto& presets = sky ? skyPresets() : oceanPresets();
    static int  s_editIdx[2]   = {-1, -1};      // 正在改名的预设索引
    static bool s_editFocus[2] = {false, false};// 会话首帧(自动聚焦+全选)
    static char s_editBuf[2][128];
    const int dom = sky ? 0 : 1;
    const float contentW = ImGui::GetContentRegionAvail().x;
    // 域级ID隔离: 天空/海洋区同画一个窗口, 控件label相同需ID栈分流
    ImGui::PushID(sky ? "wsky" : "wocean");

    // 预设列表已变(越界)防御复位, 防改名会话悬挂
    if (s_editIdx[dom] >= (int)presets.size()) s_editIdx[dom] = -1;

    for (int i = 0; i < (int)presets.size(); i++) {
        ImGui::PushID(i);
        if (s_editIdx[dom] == i) {
            if (s_editFocus[dom]) {
                ImGui::SetKeyboardFocusHere(0);
                s_editFocus[dom] = false;
            }
            ImGui::PushItemWidth(contentW * 0.5f);
            bool entered = ImGui::InputText(
                "##wrename", s_editBuf[dom], sizeof(s_editBuf[dom]),
                ImGuiInputTextFlags_EnterReturnsTrue |
                ImGuiInputTextFlags_AutoSelectAll);
            ImGui::PopItemWidth();
            bool esc = ImGui::IsItemFocused() &&
                       ImGui::IsKeyPressed(ImGuiKey_Escape, false);
            if (entered || esc || ImGui::IsItemDeactivated()) {
                // Enter/失焦=确定; Esc=取消
                if (!esc) {
                    std::string newName = s_editBuf[dom];
                    // trim首尾空白; 空名=放弃修改
                    size_t b = 0, e = newName.size();
                    while (b < e && isspace((unsigned char)newName[b])) b++;
                    while (e > b && isspace((unsigned char)newName[e - 1])) e--;
                    newName = newName.substr(b, e - b);
                    if (!newName.empty()) {
                        // 重名消重: 追加序号直到唯一 (同图层/特效预设改名)
                        const std::string base = newName;
                        for (int n = 2;; n++) {
                            bool dup = false;
                            for (size_t j = 0; j < presets.size(); j++)
                                if (j != (size_t)i &&
                                    presets[j].name == newName) {
                                    dup = true;
                                    break;
                                }
                            if (!dup) break;
                            char uniq[160]; // s_editBuf(128)上限+序号+余量
                            snprintf(uniq, sizeof(uniq), "%s%02d",
                                     base.c_str(), n);
                            newName = uniq;
                        }
                        presets[i].name = newName;
                        persistCustomPresets();
                    }
                }
                s_editIdx[dom] = -1;
            }
        } else if (presets[i].builtin) {
            // #3424 内置预设: 一行2个名称按钮, 无改名/删除 (内置固定于列表前部)
            float bw = (contentW - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            if (i % 2 != 0) ImGui::SameLine();
            if (ImGui::Button(_(presets[i].name.c_str()), ImVec2(bw, 0))) {
                if (sky) applySkyPreset(i);
                else     applyOceanPreset(i);
            }
        } else {
            // 自定义预设行: [名称按钮=应用][改名][删除]
            if (ImGui::Button(_(presets[i].name.c_str()),
                              ImVec2(contentW * 0.5f, 0))) {
                if (sky) applySkyPreset(i);
                else     applyOceanPreset(i);
            }
            ImGui::SameLine();
            if (ImGui::Button(_("改名"), ImVec2(0, 0))) {
                s_editIdx[dom] = i;
                s_editFocus[dom] = true;
                snprintf(s_editBuf[dom], sizeof(s_editBuf[dom]), "%s",
                         presets[i].name.c_str());
            }
            ImGui::SameLine();
            if (ImGui::Button(_("删除"), ImVec2(0, 0))) {
                if (sky) deleteSkyPreset(i);
                else     deleteOceanPreset(i);
                ImGui::PopID();
                break;   // 列表已变, 后续索引失效
            }
        }
        ImGui::PopID();
    }

    ImGui::Spacing();
    if (ImGui::Button(_("保存为预设"))) {
        if (sky) saveSkyPreset(nullptr);
        else     saveOceanPreset(nullptr);
    }
    ImGui::SameLine();
    if (ImGui::Button(_("恢复默认"))) {
        if (sky) restoreSkyDefaults();
        else if (!params().oceanEnabled) {
            // 水波(涟漪特效)模式: 恢复水波特效/环境参数默认值 (#10236);
            // 海洋模式走海洋默认 — 按当前模式恢复对应默认值
            if (particles::g_particleUI)
                particles::g_particleUI->restoreRippleSlotDefaults();
        }
        else restoreOceanDefaults();
    }
    ImGui::PopID();
}

// ============================================================================
// 天空分区: 总开关 + 预设 + 时间昼夜 + 大气 + 体积云
// (线框属性=天空 / 独立面板共用)
// ============================================================================
// (#3296) 拷贝-提交尾: 帧内 gen 未变(无外部权威发布)且本地有编辑 → 整体
// 原子发布(波陡约束随提交生效); 外部已发布(预设/时刻滑条/降水按钮等) →
// 放弃本帧本地编辑防覆盖(下帧重拷贝对齐)
static void commitPanelParams(uint64_t gen0, const Params& p) {
    if (paramsPublishGen() != gen0) return;
    if (p == params()) return;
    mutateParams([&](Params& dst) {
        dst = p;
        clampWaveOn(dst);
    });
}

void skySection() {
    // (#3296) 拷贝-提交模式: sliderF 指针写本地副本, 尾部整体原子发布;
    // 帧内函数型写者(预设/时刻/降水)已权威发布时 gen 变化 → 放弃本地防覆盖
    const uint64_t gen0 = paramsPublishGen();
    Params p = params();
    const State& st = state();

    // #9750: "动态天空"勾选框移除 (风主指示, 天气面板+局部物理属性面板同源) —
    // 天空特效由「天空」线框存在与否决定 (线框即开关, 与布料/水面特效一致),
    // 派生在 weather::frameUpdate 完成
    // ── 天空预设 (用户自定义; 保存/恢复默认/应用/改名/删除) ──
    sectionTitle(_("天空预设"));
    customPresetUI(true);
    ImGui::Separator();

    // ── 时间 / 昼夜 ──
    sectionTitle(_("时间与昼夜"));
    // 时刻滑条绑"生效时刻": autoCycle=运行钟(滑条随循环移动), 否则=手设基线;
    // 拨动走 setTimeOfDay — 同步手设基线(持久化)+运行钟(立即从新时刻继续);
    // 循环自身只推进运行钟, 不改手设 → 重开图片恒从手设时刻起播 (#2367)
    {
        float t = p.autoCycle ? st.timeOfDay : p.timeOfDay;
        if (sliderF(_("时刻 (0-24时)"), &t, 0.0f, 24.0f, "%.2f", 0.01f))
            setTimeOfDay(t);
    }
    bool ac = p.autoCycle;
    if (ImGui::Checkbox(_("自动昼夜循环"), &ac)) p.autoCycle = ac;
    if (p.autoCycle)
        // #9736: 值越大循环越快; 每现实秒=特效分钟数(分/秒);
        // 0~120 (最大现实1秒=特效2小时); 0=对应现实时间(1:1实时)
        sliderF(_("循环速度 (分/秒)"), &p.cycleSpeed, 0.0f, 120.0f, "%.1f");
    sliderF(_("太阳方位 (度)"), &p.sunAzimuth, 0.0f, 360.0f, "%.2f", 0.01f);
    sliderF(_("太阳高度 (度)"), &p.sunMaxElev, 0.0f, 88.0f, "%.2f", 0.01f);
    sliderF(_("月相"), &p.moonPhase, 0.0f, 1.0f);
    {
        const char* dayLabel = st.dayF > 0.75f ? _("白天")
                              : (st.dayF > 0.15f ? _("晨昏") : _("夜晚"));
        float elevDeg = asinf(st.sunDir[1]) * 57.2957795f;
        ImGui::TextColored(ImVec4(0.65f, 0.85f, 1.0f, 1.0f), "%s", dayLabel);
        ImGui::SameLine();
        ImGui::TextDisabled("  %.0f deg", elevDeg);
    }
    ImGui::Separator();

    // ── 天空 / 大气 ──
    sectionTitle(_("天空与大气"));
    sliderF(_("大气浑浊度"), &p.turbidity, 0.0f, 10.0f);
    sliderF(_("地平线雾"), &p.fogDensity, 0.0f, 1.0f);
    sliderF(_("星空强度"), &p.starIntensity, 0.0f, 2.0f);
    // #2762 星空整体转动 (夜晚右键拖动写入; 滑条便于精确调/复位)
    sliderF(_("星空方位"), &p.starYaw, -180.0f, 180.0f, "%.0f");
    sliderF(_("星空俯仰"), &p.starPitch, -85.0f, 85.0f, "%.0f");
    sliderF(_("曝光"), &p.exposure, 0.3f, 2.0f);
    ImGui::Separator();

    // ── 云层 (质量跟随全局特效级别 — aq, 无独立档位) ──
    sectionTitle(_("云层"));
    // (#15896) 云覆盖率滑条 = 真实云层/天空面积比 0~1 (默认 0.36=36%面积) —
    // 实测标定映射写入 cloudCoverage, shader 消费语义/云层特征零改动
    if (sliderF(_("云覆盖率"), &p.cloudCoverageRatio, 0.0f, 1.0f, "%.3f", 0.001f))
        setCloudCoverageRatio(p.cloudCoverageRatio);
    sliderF(_("云密度"), &p.cloudDensity, 0.0f, 1.0f, "%.3f");
    sliderF(_("云底高度 (米)"), &p.cloudAltitude, 0.0f, 4000.0f, "%.0f", 1.0f);
    // #2845: 厚度范围放宽 (旧上限 2500m 拉满仍显窄) — march 步数恒定,
    // 增厚只放大步距并由 mip 预滤波自适应 → 性能不变
    sliderF(_("云层厚度 (米)"), &p.cloudThickness, 100.0f, 8000.0f, "%.0f", 1.0f);
    sliderF(_("云细节侵蚀"), &p.cloudDetail, 0.0f, 2.0f);
    sliderF(_("云演化"), &p.cloudEvolve, 0.0f, 1.0f, "%.3f", 0.001f);
    sliderF(_("云风速 (米/秒)"), &p.cloudWind, 0.0f, 1000.0f, "%.0f");
    sliderF(_("云风向 (度)"), &p.cloudWindDir, 0.0f, 360.0f, "%.0f");
    // #2663 云层轨迹交互: <0 驱散 / >0 生成, |v|=带半径比例(1.0=图宽一半)
    sliderF(_("云交互"), &p.cloudMouseBrush, -1.0f, 1.0f, "%.3f", 0.001f);
    ImGui::Separator();

    // ── 天气粒子联动 (#9632/#9656): 雨/雪/冰雹 + 强度滑条 + 闪电 ──
    sectionTitle(_("天气粒子 (雨/雪/冰雹/闪电)"));
    {
        static const char* pkNames[4] = {"关", "雨", "雪", "冰雹"};
        static const int pkKinds[4] = {0, 1, 3, 4};   // 2暴雨已删 (#9656)
        float btnW = (ImGui::GetContentRegionAvail().x -
                      ImGui::GetStyle().ItemSpacing.x * 3.0f) / 4.0f;
        for (int i = 0; i < 4; i++) {
            if (i > 0) ImGui::SameLine();
            bool sel = (p.precipKind == pkKinds[i]);
            if (sel) ImGui::PushStyleColor(ImGuiCol_Button,
                                           ImVec4(0.35f, 0.55f, 0.85f, 1.0f));
            if (ImGui::Button(_(pkNames[i]), ImVec2(btnW, 0)))
                // #2525: 唯一写入口 — 开启雨/雪/冰雹自动抬云层覆盖率/密度;
                // #2528: 点"关"=停止降水时云量覆盖率/密度复位默认(0.2/0.55)
                // (复位逻辑在 setPrecipKind 内部, 面板/env 两条路径行为一致)
                setPrecipKind(pkKinds[i]);
            if (sel) ImGui::PopStyleColor();
        }
        if (p.precipKind == 1 || p.precipKind == 3 || p.precipKind == 4)
            sliderF(_("降水强度"), &p.precipIntensity, 0.05f, 1.0f);
    }
    sliderF(_("闪电强度"), &p.lightning, 0.0f, 1.0f);
    // (#10150 风主令: 旧"⚡闪"闪动指示器删除 — emoji 字形缺失显示"?闪")
    ImGui::Separator();

    // ── 实时天气 (#2133): 真实天气预报驱动天气模拟 (lua/weather.lua) ──
    // 开关/地址/周期经 Env weather.live.* 与 weather.lua 双向互通;
    // 状态行由 weather.lua 发布 (定位/天气/更新时刻/错误)。
    {
        bool live = g_config.weatherLiveEnabled;
        if (ImGui::Checkbox(_("实时天气"), &live)) {
            g_config.weatherLiveEnabled = live;
            settingsSave();
        }
        if (g_config.weatherLiveEnabled) {
            // 地址/城市: 空时 weather.lua 自动IP检测填入(写回config,
            // 此处非编辑态同步显示); 每次编辑即提交(#2133风主反馈:
            // 变更后立刻更新 — Lua端稳定性去抖后立即刷新)
            static char s_locBuf[160];
            static std::string s_locShown;    // 上次同步进缓冲的配置串
            static bool s_locEditing = false;
            std::string cfgLoc = liveLocation();
            if (!s_locEditing && s_locShown != cfgLoc) {
                snprintf(s_locBuf, sizeof(s_locBuf), "%s", cfgLoc.c_str());
                s_locShown = cfgLoc;
            }
            ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.62f);
            bool edited = ImGui::InputTextWithHint(
                "##wliveloc", _("地址/城市"), s_locBuf, sizeof(s_locBuf));
            s_locEditing = ImGui::IsItemActive();
            if (edited || ImGui::IsItemDeactivatedAfterEdit()) {
                std::string v(s_locBuf);
                size_t b = v.find_first_not_of(" \t");
                size_t e = v.find_last_not_of(" \t");
                v = (b == std::string::npos) ? std::string() : v.substr(b, e - b + 1);
                if (v != cfgLoc) {   // 内容实际变更 → 即刻反馈+触发刷新
                    setLiveLocation(v);
                    setLiveStatus(_("获取天气中…"));   // Lua刷新完成后覆写
                }
                s_locShown = v;
                snprintf(s_locBuf, sizeof(s_locBuf), "%s", v.c_str());
            }
            ImGui::PopItemWidth();
            ImGui::SameLine();
            ImGui::TextDisabled("%s", _("空=自动定位"));
            // 更新周期 (分钟, 默认30; 左右微调按钮随 sliderF)
            float per = g_config.weatherLivePeriodMin;
            if (sliderF(_("更新周期 (分钟)"), &per, 5.0f, 120.0f, "%.0f")) {
                g_config.weatherLivePeriodMin = per;
                settingsSave();
            }
            // 状态行 (weather.lua 发布: 定位/天气概况/更新时刻/错误)
            std::string stt = liveStatus();
            if (!stt.empty())
                ImGui::TextDisabled("%s", stt.c_str());
            else
                ImGui::TextDisabled("%s", _("等待扩展 weather.lua…"));
        }
    }
    ImGui::Separator();

    // ── 高级 ──
    sectionTitle(_("高级"));
    // 天际线: 0=图片底部(全图天空) 1=图片顶部(全图地面/海面), 默认0.5;
    // 参数存储=图片v(1-天际线)。旧档负值=自动跟随天空/水面线框 —
    // 滑条显示当前实际生效位置, 用户拖动后转手动
    {
        float sl = (p.horizonV >= 0.0f)
                       ? 1.0f - p.horizonV
                       : 1.0f - std::clamp(st.horizonV, 0.0f, 1.0f);
        if (sliderF(_("天际线"), &sl, 0.0f, 1.0f))
            p.horizonV = 1.0f - std::clamp(sl, 0.0f, 1.0f);
    }
    // #10112风主令: 每种线框mask独立边缘融合 — 此滑条只管天空线框
    // (#10150 风主令: 标签简化为"边缘融合"; 水面侧滑条已删, 水面融合
    // 走参数默认值)
    sliderF(_("边缘融合"), &p.edgeFadeSky, 0.0f, 1.0f);
    sliderF(_("场景光照影响"), &p.lightInfluence, 0.0f, 2.0f);
    commitPanelParams(gen0, p);
}

// ============================================================================
// 水波(涟漪特效)参数区 (#10231): 数据源=当前图水波粒子slot
// (水面线框存在时主循环自动补槽; 特效编辑面板"水波"按钮已删, 此处为
// 唯一调节入口)。特效参数(vfx)实时同步水波emitter; 环境参数(光照/
// 微风声浪)渲染层每帧从slot读取(getRippleSlotLight)。
// (水波风力/风向/湍流已废除 — 风生微波统一=全局微风/声浪+全局湍流)
// ============================================================================
static void rippleFxSection() {
    if (!particles::g_particleUI)
        return; // 粒子系统未就绪(异步初始化/快速渲染): 就绪后自动出现
    particles::ParticleSettings rs;
    if (!particles::g_particleUI->getRippleSlotSettings(rs)) {
        // 无水波slot — 现场自动补槽(幂等; 含孤儿emitter半态修复),
        // 保证选中水波(涟漪特效)即见参数, 不依赖水面线框/主循环时序
        particles::g_particleUI->ensureWaterRippleParticle();
        if (!particles::g_particleUI->getRippleSlotSettings(rs))
            return; // 粒子异步初始化窗口期: 下一帧自动出现
    }
    bool ch = false;
    sectionTitle(_("特效参数"));
    // vfxA=水面远近(落点半径/视觉大小), vfxB=折射, vfxC=涟漪强度
    ch |= sliderF(_("水面远近"), &rs.vfxA, 0.0f, 1.0f);
    ch |= sliderF(_("折射幅度"), &rs.vfxB, 0.0f, 1.5f);
    ch |= sliderF(_("涟漪强度"), &rs.vfxC, 0.0f, 1.0f);
    ch |= sliderF(_("衰减速度"), &rs.vfxD, 0.0f, 1.5f);
    ch |= sliderF(_("透视效果"), &rs.vfxE, 0.0f, 1.0f);
    ch |= sliderF(_("波纹速度"), &rs.vfxF, 0.0f, 2.0f);
    ImGui::Separator();
    sectionTitle(_("环境参数"));
    // 方向光照 (getRippleSlotLight → 水波高光)
    ch |= sliderF(_("光照水平角度"), &rs.lightDirRoll, 0.0f, 360.0f, "%.0f°");
    ch |= sliderF(_("光照俯仰角度"), &rs.lightDirPitch, 0.0f, 360.0f, "%.0f°");
    ch |= sliderF(_("光照强度"), &rs.lightDirStr, 0.0f, 2.0f);
    ch |= sliderF(_("环境光系数"), &rs.envAmbientCoef, 0.0f, 2.0f);
    // 微风/声浪触发水波的概率系数 (rippleWindScale)
    // #2725: 滑条改0~1.0档位域(显示值=内部值/满档, 与特效编辑面板同款换算) —
    // 内部存储/默认值/实际效果不变; 范围0~1自动推导微调步进=0.001
    {
        float b = rs.breezeScale / particles::kBreezeScaleMax;
        if (sliderF(_("微风系数"), &b, 0.0f, 1.0f, "%.3f")) {
            rs.breezeScale = b * particles::kBreezeScaleMax;
            ch = true;
        }
    }
    {
        float a = rs.airwaveScale / particles::kAirwaveScaleMax;
        if (sliderF(_("声浪系数"), &a, 0.0f, 1.0f, "%.3f")) {
            rs.airwaveScale = a * particles::kAirwaveScaleMax;
            ch = true;
        }
    }
    if (ch)
        particles::g_particleUI->applyRippleSlotSettings(rs);
}

// ============================================================================
// 水面分区: 海洋/水波 模式选择 + 海洋参数 (线框属性=水面)
// ============================================================================
void waterSection() {
    // (#3296) 拷贝-提交模式(同 skySection)
    const uint64_t gen0 = paramsPublishGen();
    Params p = params();

    // ── 海洋预设 (风主钦定: 置于水面模式上方; 保存/恢复默认/应用/改名/删除) ──
    sectionTitle(_("海洋预设"));
    customPresetUI(false);
    ImGui::Separator();

    // 模式: 海洋(3D水体) / 水波(经典涟漪特效) — RadioButton 需 int* 目标
    sectionTitle(_("水面模式"));
    int oceanSel = p.oceanEnabled ? 1 : 0;
    ImGui::PushStyleColor(ImGuiCol_Text,
        oceanSel ? ImVec4(0.6f, 0.9f, 1.0f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_Text));
    ImGui::RadioButton(_("海洋 (3D水体)"), &oceanSel, 1);
    ImGui::SameLine();
    ImGui::RadioButton(_("水波 (涟漪特效)"), &oceanSel, 0);
    ImGui::PopStyleColor();
    p.oceanEnabled = (oceanSel == 1);
    // #10112风主令: 每种线框mask独立边缘融合 — 此滑条只管水面线框
    // (水波/海洋两模式共用的几何融合参数, 放在模式切换后不受早退影响)
    // (#10150 风主令: UI滑条已删, 参数走默认值1.0/预设/env)
    if (oceanSel == 0) {
        // 水波(涟漪特效)参数区 (#10231): "水波"按钮已从特效编辑面板删除,
        // 特效/环境参数改在此处调节 (无水波slot时现场自动补槽)
        rippleFxSection();
        commitPanelParams(gen0, p);   // 早退路径同样提交(oceanEnabled 模式写)
        return;
    }

    ImGui::Separator();
    sectionTitle(_("海洋/湖泊水体"));
    // #2180 风主令: mesh线框叠加 (青色网格线直观验证顶点位移几何);
    // 持久化走 autoSaveIfChanged 轮询 (同 oceanEnabled 单选)
    // (#10150 风主令: "显示线框"勾选框已删, oceanWireframe 走默认关/预设/env)
    sliderF(_("波高 (米)"), &p.waveHeight, 0.0f, 10.0f, "%.2f");
    sliderF(_("波长 (米)"), &p.waveLength, 0.0f, 60.0f, "%.0f");
    // #10189 风主令: 波陡物理约束 — 波长下限=波高×2 (超 Stokes 极限
    // 陡度 FFT 位移场自交叠撕裂); 拖波高自动推高波长, 压波长受波高钳制
    // (#3296) 本地副本上约束(提交时随 dst=p 一并生效)
    clampWaveOn(p);
    sliderF(_("波峰陡度"), &p.waveChoppy, 0.0f, 2.0f);
    sliderF(_("细节波"), &p.waveDetail, 0.0f, 2.0f);
    sliderF(_("波速"), &p.waveSpeed, 0.0f, 3.0f);   // 0=最缓(地板0.05, 仍缓慢动态 #3028)
    // #2209 风主令: 水流平流叠加 — 波场/泡沫/细节波整体沿流向输运
    // (0=无流, 观感与既有海洋完全一致)
    // #2293 风主令: 主波涌向同水流方向 (FFT谱主向/Gerstner回退/浮叶漂移)
    sliderF(_("水流速度 (米/秒)"), &p.flowSpeed, 0.0f, 10.0f, "%.1f");
    sliderF(_("水流方向 (度)"), &p.flowDir, 0.0f, 360.0f, "%.0f");
    // 视高域 2~60m (默认10)
    sliderF(_("相机视高 (米)"), &p.camHeight, weather::Params::kCamHeightMin,
            60.0f, "%.1f");
    // #2412 风主令: 相机垂直视角(FOV) — 海洋/天空/水波/粒子对齐全链同源
    // (窄角=长焦远处海面压缩, 宽角=广角近场开阔; 默认62=历史标定零回归)
    sliderF(_("相机视角 (度)"), &p.camFov, 30.0f, 100.0f, "%.0f");
    // 水色: 色相单旋钮驱动 浅/深水色 (湖绿→深海蓝全谱可达)
    {
        auto rgb2hue = [](float r, float g, float b) {
            float mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
            float mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
            float d = mx - mn;
            if (d < 1e-5f) return 0.5f;
            float h;
            if (mx == r) h = fmodf((g - b) / d, 6.0f);
            else if (mx == g) h = (b - r) / d + 2.0f;
            else h = (r - g) / d + 4.0f;
            h /= 6.0f;
            if (h < 0) h += 1.0f;
            return h;
        };
        auto hue2rgb = [](float h, float s, float l) {
            float c = (1.0f - fabsf(2.0f * l - 1.0f)) * s;
            float hp = fmodf(h * 6.0f + 6.0f, 6.0f);
            float x = c * (1.0f - fabsf(fmodf(hp, 2.0f) - 1.0f));
            float r, g, b;
            if (hp < 1)      { r = c; g = x; b = 0; }
            else if (hp < 2) { r = x; g = c; b = 0; }
            else if (hp < 3) { r = 0; g = c; b = x; }
            else if (hp < 4) { r = 0; g = x; b = c; }
            else if (hp < 5) { r = x; g = 0; b = c; }
            else             { r = c; g = 0; b = x; }
            float m = l - c * 0.5f;
            return std::make_tuple(r + m, g + m, b + m);
        };
        static float s_waterHue = -1.0f;
        static float s_knownShallow[3] = {-1, -1, -1};
        // 外部改色 (Env/预设/载图) → 重取色相基准
        if (s_knownShallow[0] != p.waterShallowR ||
            s_knownShallow[1] != p.waterShallowG ||
            s_knownShallow[2] != p.waterShallowB) {
            s_waterHue = rgb2hue(p.waterShallowR, p.waterShallowG, p.waterShallowB);
            s_knownShallow[0] = p.waterShallowR;
            s_knownShallow[1] = p.waterShallowG;
            s_knownShallow[2] = p.waterShallowB;
        }
        if (sliderF(_("水色色相"), &s_waterHue, 0.0f, 1.0f)) {
            float sr, sg, sb;
            std::tie(sr, sg, sb) = hue2rgb(s_waterHue, 0.55f, 0.34f);
            p.waterShallowR = sr; p.waterShallowG = sg; p.waterShallowB = sb;
            float dr, dg, db;
            std::tie(dr, dg, db) = hue2rgb(s_waterHue + 0.04f, 0.90f, 0.10f);
            p.waterDeepR = dr; p.waterDeepG = dg; p.waterDeepB = db;
            s_knownShallow[0] = p.waterShallowR;
            s_knownShallow[1] = p.waterShallowG;
            s_knownShallow[2] = p.waterShallowB;
        }
    }
    sliderF(_("清澈度"), &p.clarity, 0.0f, 1.0f);
    sliderF(_("反射强度"), &p.reflectionStr, 0.0f, 2.0f);
    sliderF(_("折射强度"), &p.refractionStr, 0.0f, 2.0f);
    sliderF(_("泡沫量"), &p.foamAmount, 0.0f, 2.0f);
    sliderF(_("太阳耀斑"), &p.sunGlitter, 0.0f, 0.5f);
    sliderF(_("云影强度"), &p.cloudShadow, 0.0f, 1.0f);
    sliderF(_("交互波强度"), &p.rippleStr, 0.0f, 20.0f);
    sliderF(_("岸边坡度"), &p.shoreSlope, 0.02f, 1.0f, "%.2f");
    commitPanelParams(gen0, p);
}

} // namespace ui

// ============================================================================
// K键绑定: 切换天气面板 (默认K, 风主#10674)
// ============================================================================
void registerWeatherKeybinds() {
    auto cb = [](const char* /*actionId*/, void* /*userdata*/) {
        // 快速渲染模式(无GPU/VM)下天空/海洋不可用
        // (#2361) fastRenderBypass=仅旁路档; 用户授权档解锁(粒子init门控同步豁免)
        if (aq::fastRenderBypass()) {
            dbgPrint("[天气] 快速渲染模式: K键已禁用\n");
            return;
        }
        // 视频模式禁用 (天空/海洋为图片特效)
        // 3D模型查看模式(fbx)不需要特效支持 — 同款禁用(#2636)
        if (g_viewer.isVideo || g_viewer.isAnimatedGif) {
            dbgPrint("[天气] 视频模式: K键已禁用\n");
            return;
        }
        if (g_viewer.fbxPlayer.isLoaded() || g_viewer.pendingFbxLoad) {
            dbgPrint("[天气] 3D模型模式: K键已禁用\n");
            return;
        }
        weatherTogglePanel();
    };
    keybinds().registerPluginAction(
        "toggle_weather_panel", "天气/天空/海洋面板", "物理模拟",
        cb, nullptr);
    // fcc.json存有旧绑定(Ctrl+W)时hasExisting会跳过新默认注册;
    // 识别精确项改写回K(仅改无修饰), 用户自定义其他键不动
    {
        auto& bs = keybinds().bindings();
        for (int i = (int)bs.size() - 1; i >= 0; i--) {
            if (bs[i].action == "toggle_weather_panel" &&
                bs[i].key == 87 /*GLFW_KEY_W*/ &&
                bs[i].modifiers == 1 /*BIND_MOD_CTRL*/) {
                keybinds().removeBinding(i);
                KeyBinding nb{BindInputType::Keyboard, 75 /*GLFW_KEY_K*/, 0,
                              "toggle_weather_panel", "K"};
                keybinds().addBinding(nb);
                dbgPrint("[天气] Ctrl+W绑定已改回K键 (风主#10674)\n");
            }
        }
    }
    keybinds().registerPluginBinding(
        "toggle_weather_panel", BindInputType::Keyboard,
        75 /*K*/, 0 /*无修饰*/, "K");   // 风主#10674: 默认K键
}

// ============================================================================
// 独立面板 (K键 / 右键菜单) — 分区组合 (与线框设置面板同源)
// ============================================================================
// 独立面板当前是否实际显示 — 与 drawWeatherPanel 早退条件同源:
// 视频/GIF/快速渲染模式下面板不绘制, 开关开着也不算可见; 音乐模式允许
// (输入层速退豁免用, 见 input_handler.cpp settingsActive);
// 3D模型查看模式(fbx)特效不支持, 面板同样不绘制(#2636)
bool isPanelVisible() {
    if (!g_config.weatherPanelOpen) return false;
    if (aq::fastRenderBypass()) return false;   // (#2361) 授权档解锁
    if (g_viewer.isVideo || g_viewer.isAnimatedGif) return false;
    if (g_viewer.fbxPlayer.isLoaded() || g_viewer.pendingFbxLoad)
        return false;
    return true;
}

// 面板吸附/跟随: 统一吸附管理器 psnap (panel_snap.h, #2603)
//   打开默认吸附: 面板左缘贴图片右缘, 顶部与图片顶对齐;
//   拖动只动面板不动图片, 近边缘磁吸/拖离解除; 拖图/缩放实时贴边跟随不溢屏。
static psnap::Ctx s_snapCtx;

void drawWeatherPanel() {
    if (!isPanelVisible()) {   // 与开关键控/视频/快速渲染早退条件同源
        psnap::close(s_snapCtx);
        return;
    }

    float realSW0 = g_viewer.screenW > 0 ? g_viewer.screenW : 1920.0f;
    float realSH0 = g_viewer.screenH > 0 ? g_viewer.screenH : 1080.0f;
    // (#2581) 超大字体自适应：面板尺寸随UI字号等比放大，上限不出屏幕(内容可滚动)
    const float PANEL_W = (std::min)(uiPx(360.0f), realSW0 - 16.0f);
    const float PANEL_H = (std::min)(uiPx(660.0f), realSH0 - 16.0f);
    // (#3473) 非中文长译文撑宽标签列 → uisl滑条行登记内在需求(D+minSliderW紧凑
    // 撑宽) → 面板相应加宽, 右标签不截断; demandPrev滞后一帧, 首帧由sliderWidth
    // 最小宽下限兜底防截断
    const char* wTitle = _("天气/天空/海洋设置##weather");
    const float PANEL_W_eff = (std::min)(std::max(PANEL_W, psnap::demandPrev(wTitle)),
                                         realSW0 - 16.0f);

    psnap::frame(s_snapCtx, {/*snapX*/ 1, /*snapY*/ 3,
                             /*freeX*/ -1e9f, /*freeY*/ -1e9f,
                             /*estW*/ PANEL_W_eff, /*estH*/ PANEL_H,
                             /*name*/ "weather"});
    ImGui::SetNextWindowSize(ImVec2(PANEL_W_eff, PANEL_H), ImGuiCond_Appearing);
    // 宽度下限约束: 语言切长译文时约束即时撑宽(Appearing仅首开生效)
    ImGui::SetNextWindowSizeConstraints(ImVec2(PANEL_W_eff, 0.0f),
                                        ImVec2(realSW0 - 16.0f, FLT_MAX));

    if (!ImGui::Begin(wTitle, &g_config.weatherPanelOpen,
                      ImGuiWindowFlags_NoCollapse)) {
        psnap::end(s_snapCtx);
        ImGui::End();
        return;
    }

    // 滑条等长对齐基准 (#15193): 每帧按当前译文/字体同步统一标签列宽
    ui::syncLabelColW();

    // 线框状态提示
    const bool hasSky = hasSkySurfaceCurves();
    const bool hasWater = hasWaterSurfaceCurves();
    if (!hasSky || !hasWater) {
        ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "%s",
            !hasSky && !hasWater ? _("提示: 绘制「天空」「水面」线框后生效")
            : !hasSky ? _("提示: 绘制「天空」线框后天空生效")
                      : _("提示: 绘制「水面」线框后海洋生效"));
        ImGui::Separator();
    }

    ui::skySection();
    ImGui::Separator();
    ui::waterSection();

    psnap::end(s_snapCtx);
    ImGui::End();
}

} // namespace weather
