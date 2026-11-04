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
#include "imgui_internal.h"   // GImGui/GetCurrentWindowRead (面板拖拽检测)
#ifdef FCC_USE_DX11
#include "dx11_context.h"     // g_fastRenderMode
#include "ui_theme.h"         // uiPx (#2581 超大字体面板自适应)
#include "adaptive_quality.h"  // (#2361) fastRenderBypass: 用户授权档天气面板解锁
#endif

#include <algorithm>   // std::clamp/std::max
#include <cmath>
#include <cstdio>
#include <cstring>    // strstr/strchr
#include <string>
#include <tuple>

extern ViewerState g_viewer;
extern void settingsSave();   // settings_ui.cpp: 全局 config 置脏落盘

namespace weather {
bool g_weatherPanelJustOpened = false;
} // namespace weather

void weatherTogglePanel() {
    // 风主令: 视频/GIF模式禁止打开面板 (音乐模式允许); 已开时toggled=关闭, 不受限
    if ((g_viewer.isVideo || g_viewer.isAnimatedGif) &&
        !g_config.weatherPanelOpen)
        return;
    g_config.weatherPanelOpen = !g_config.weatherPanelOpen;
    if (g_config.weatherPanelOpen)
        weather::g_weatherPanelJustOpened = true;
}

namespace weather {
namespace ui {

// ── 带左右微调按钮的滑条 (布局同特效/编辑器面板 pSliderFloat/sliderRow) ──
// [<按钮][滑条][>按钮][右侧标签]; 长按按 io.KeyRepeatRate 重复
static bool wRepeatButton(const char* label, const ImVec2& size) {
    ImGui::PushButtonRepeat(true);
    bool clicked = ImGui::Button(label, size);
    ImGui::PopButtonRepeat();
    return clicked;
}

// 滑条右侧的可见标签: label中"##"之前的部分
static void wLabelRight(const char* label) {
    const char* hash = strstr(label, "##");
    ImGui::SameLine();
    if (hash)
        ImGui::TextUnformatted(label, hash);
    else
        ImGui::TextUnformatted(label);
}

// fmt 小数位数 ("%d"→0, "%.0f"→0, "%.2f"→2): 取'.'后精度数值而非字符数
static int fmtDecimals(const char* fmt) {
    const char* dot = strchr(fmt, '.');
    if (!dot) return 0;
    int val = 0;
    for (int i = 1; dot[i] >= '0' && dot[i] <= '9'; i++)
        val = val * 10 + (dot[i] - '0');
    return val;
}

// 带左右微调按钮的浮点滑条 (滑条+按钮占可用宽度62%, 标签随其后)
// 步进=max(域宽/1000, fmt末位精度): 本面板域宽与显示精度不配套
// (如方位0-360显示%.0f, 域宽/1000=0.36点击后显示不变), 对齐末位保证每次点击可见变化
static bool sliderF(const char* label, float* v, float lo, float hi,
                    const char* fmt = "%.2f") {
    bool changed = false;
    float range = hi - lo;
    int dec = fmtDecimals(fmt);
    float step = dec > 0
        ? (std::max)(range * 0.001f, powf(10.0f, -(float)dec))
        : (float)(std::max)(1, (int)(range * 0.001f + 0.5f));
    float btnW = ImGui::GetFrameHeight() * 0.7f;
    // (#2581) 超大字体自适应：尾部标签按实测宽度预留(不再被窗口右缘裁切)，
    // 滑条占剩余空间并保持62%视觉比例上限。间距 = 两个2px + 右标签SameLine默认8px。
    float lblW = ImGui::CalcTextSize(label, strstr(label, "##")).x;
    float avail = ImGui::GetContentRegionAvail().x;
    float gaps = 2.0f * 2.0f + ImGui::GetStyle().ItemSpacing.x;
    float sliderW = (std::min)(avail - lblW - gaps - 2.0f * btnW,
                               avail * 0.62f - 2.0f * btnW - 4.0f);
    sliderW = (std::max)(sliderW, 40.0f);
    ImGui::PushID(label);
    if (wRepeatButton("<", {btnW, 0})) {
        *v = std::clamp(*v - step, lo, hi);
        changed = true;
    }
    ImGui::SameLine(0, 2);
    ImGui::SetNextItemWidth(sliderW);
    changed = ImGui::SliderFloat("##s", v, lo, hi, fmt) || changed;
    ImGui::SameLine(0, 2);
    if (wRepeatButton(">", {btnW, 0})) {
        *v = std::clamp(*v + step, lo, hi);
        changed = true;
    }
    ImGui::PopID();
    wLabelRight(label);
    return changed;
}

static void sectionTitle(const char* title) {
    ImGui::TextColored(ImVec4(0.55f, 0.75f, 1.0f, 1.0f), "%s", title);
}

// ============================================================================
// 自定义预设区 (天空/海洋共用; 布局参考特效编辑面板 particle_ui)
//   预设行: [名称按钮=应用][改名][删除]   编辑行: [输入框][确定][取消]
//   尾行:   [保存为预设][恢复默认]
// ============================================================================
static void customPresetUI(bool sky) {
    auto& presets = sky ? skyPresets() : oceanPresets();
    static int  s_editIdx[2]   = {-1, -1};      // 正在改名的预设索引
    static bool s_editFocus[2] = {false, false};
    static char s_editBuf[2][128];
    const int dom = sky ? 0 : 1;
    const float contentW = ImGui::GetContentRegionAvail().x;
    // 域级ID隔离: 天空/海洋区同画一个窗口, 控件label相同需ID栈分流
    ImGui::PushID(sky ? "wsky" : "wocean");

    for (int i = 0; i < (int)presets.size(); i++) {
        ImGui::PushID(i);
        if (s_editIdx[dom] == i) {
            if (s_editFocus[dom]) {
                ImGui::SetKeyboardFocusHere();
                s_editFocus[dom] = false;
            }
            ImGui::PushItemWidth(contentW * 0.5f);
            bool entered = ImGui::InputText(
                "##wrename", s_editBuf[dom], sizeof(s_editBuf[dom]),
                ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::PopItemWidth();
            ImGui::SameLine();
            if (ImGui::Button(_("确定"), ImVec2(44, 0)) || entered) {
                s_editIdx[dom] = -1;
                if (s_editBuf[dom][0]) {   // 空名=放弃修改
                    presets[i].name = s_editBuf[dom];
                    persistCustomPresets();
                }
            }
            ImGui::SameLine();
            if (ImGui::Button(_("取消"), ImVec2(44, 0))) s_editIdx[dom] = -1;
        } else {
            if (ImGui::Button(presets[i].name.c_str(),
                              ImVec2(contentW * 0.5f, 0))) {
                if (sky) applySkyPreset(i);
                else     applyOceanPreset(i);
            }
            ImGui::SameLine();
            if (ImGui::Button(_("改名"), ImVec2(44, 0))) {
                s_editIdx[dom] = i;
                s_editFocus[dom] = true;
                snprintf(s_editBuf[dom], sizeof(s_editBuf[dom]), "%s",
                         presets[i].name.c_str());
            }
            ImGui::SameLine();
            if (ImGui::Button(_("删除"), ImVec2(44, 0))) {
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
void skySection() {
    Params& p = params();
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
        if (sliderF(_("时刻 (0-24时)"), &t, 0.0f, 24.0f, "%.1f"))
            setTimeOfDay(t);
    }
    bool ac = p.autoCycle;
    if (ImGui::Checkbox(_("自动昼夜循环"), &ac)) p.autoCycle = ac;
    if (p.autoCycle)
        // #9736: 值越大循环越快; 每现实秒=特效分钟数(分/秒);
        // 0~120 (最大现实1秒=特效2小时); 0=对应现实时间(1:1实时)
        sliderF(_("循环速度 (分/秒)"), &p.cycleSpeed, 0.0f, 120.0f, "%.1f");
    sliderF(_("太阳方位 (度)"), &p.sunAzimuth, 0.0f, 360.0f, "%.0f");
    sliderF(_("正午太阳高度 (度)"), &p.sunMaxElev, 0.0f, 88.0f, "%.0f");
    sliderF(_("月相 (0新月-1满月)"), &p.moonPhase, 0.0f, 1.0f);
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
    sliderF(_("曝光"), &p.exposure, 0.3f, 2.0f);
    ImGui::Separator();

    // ── 体积云 (质量跟随全局特效级别 — aq, 无独立档位) ──
    sectionTitle(_("体积云"));
    sliderF(_("云量覆盖率"), &p.cloudCoverage, 0.0f, 1.0f);
    sliderF(_("云密度"), &p.cloudDensity, 0.05f, 1.0f);
    sliderF(_("云底高度 (米)"), &p.cloudAltitude, 300.0f, 4000.0f, "%.0f");
    sliderF(_("云层厚度 (米)"), &p.cloudThickness, 100.0f, 2500.0f, "%.0f");
    sliderF(_("云细节侵蚀"), &p.cloudDetail, 0.0f, 2.0f);
    sliderF(_("云演化"), &p.cloudEvolve, 0.0f, 3.0f, "%.2f");
    sliderF(_("云风速 (米/秒)"), &p.cloudWind, 0.0f, 1000.0f, "%.0f");
    sliderF(_("云风向 (度)"), &p.cloudWindDir, 0.0f, 360.0f, "%.0f");
    ImGui::Separator();

    // ── 天气粒子联动 (#9632/#9656): 雨/雪/冰雹 + 强度滑条 + 闪电 ──
    sectionTitle(_("天气粒子 (雨/雪/冰雹/闪电)"));
    {
        static const char* pkNames[4] = {"关", "雨", "雪", "冰雹"};
        static const int pkKinds[4] = {0, 1, 3, 4};   // 2暴雨已删 (#9656)
        float btnW = (ImGui::GetContentRegionAvail().x - 8.0f * 3) / 4.0f;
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
        if (sliderF(_("天际线 (0=底部天空,1=顶部地面)"), &sl, 0.0f, 1.0f))
            p.horizonV = 1.0f - std::clamp(sl, 0.0f, 1.0f);
    }
    // #10112风主令: 每种线框mask独立边缘融合 — 此滑条只管天空线框
    // (#10150 风主令: 标签简化为"边缘融合"; 水面侧滑条已删, 水面融合
    // 走参数默认值)
    sliderF(_("边缘融合"), &p.edgeFadeSky, 0.0f, 1.0f);
    sliderF(_("场景光照影响"), &p.lightInfluence, 0.0f, 2.0f);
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
    ch |= sliderF(_("微风系数"), &rs.breezeScale, 0.0f, 80000.0f, "%.3f");
    ch |= sliderF(_("声浪系数"), &rs.airwaveScale, 0.0f, 30000.0f, "%.3f");
    if (ch)
        particles::g_particleUI->applyRippleSlotSettings(rs);
}

// ============================================================================
// 水面分区: 海洋/水波 模式选择 + 海洋参数 (线框属性=水面)
// ============================================================================
void waterSection() {
    Params& p = params();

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
    // 陡度 FFT 位移自交叠撕裂); 拖波高自动推高波长, 压波长受波高钳制
    clampWaveCoupling();
    sliderF(_("波峰陡度"), &p.waveChoppy, 0.0f, 2.0f);
    sliderF(_("细节波"), &p.waveDetail, 0.0f, 2.0f);
    sliderF(_("波速"), &p.waveSpeed, 0.0f, 3.0f);   // 0=波形冻结(输运保留)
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
        if (sliderF(_("水色色相 (湖绿→海蓝)"), &s_waterHue, 0.0f, 1.0f)) {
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
    sliderF(_("交互波强度"), &p.rippleStr, 0.0f, 2.0f);
    sliderF(_("岸边坡度"), &p.shoreSlope, 0.02f, 1.0f, "%.2f");
}

} // namespace ui

// ============================================================================
// K键绑定: 切换天气面板 (默认K, 风主#10674)
// ============================================================================
void registerWeatherKeybinds() {
    auto cb = [](const char* /*actionId*/, void* /*userdata*/) {
#ifdef FCC_USE_DX11
        // 快速渲染模式(无GPU/VM)下天空/海洋不可用
        // (#2361) fastRenderBypass=仅旁路档; 用户授权档解锁(粒子init门控同步豁免)
        if (aq::fastRenderBypass()) {
            dbgPrint("[天气] 快速渲染模式: K键已禁用\n");
            return;
        }
#endif
        // 视频模式禁用 (天空/海洋为图片特效)
        if (g_viewer.isVideo || g_viewer.isAnimatedGif) {
            dbgPrint("[天气] 视频模式: K键已禁用\n");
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
// (输入层速退豁免用, 见 input_handler.cpp settingsActive)
bool isPanelVisible() {
    if (!g_config.weatherPanelOpen) return false;
#ifdef FCC_USE_DX11
    if (aq::fastRenderBypass()) return false;   // (#2361) 授权档解锁
#endif
    if (g_viewer.isVideo || g_viewer.isAnimatedGif) return false;
    return true;
}

// 面板吸附/跟随机制与特效编辑面板同款 (particle_ui.cpp):
//   打开时默认吸附: 面板左缘紧贴图片右缘, 面板顶与图片顶对齐;
//   拖拽面板 = 图片跟随一起移动 (面板是图片附属编辑工具, 不脱钩),
//   按最近边缘对 (15px阈值) 重新吸附 (X/Y 各 4 向);
//   拖动/缩放图片时面板贴边跟随; 面板永不露出屏幕外。
void drawWeatherPanel() {
    if (!g_config.weatherPanelOpen) return;

#ifdef FCC_USE_DX11
    if (aq::fastRenderBypass()) return;   // (#2361) 授权档面板解锁
#endif
    if (g_viewer.isVideo || g_viewer.isAnimatedGif) return;

    static int s_snapX = 0, s_snapY = 0;  // 吸附状态: 0=自由, 1~4=边缘对模式
    static int s_repositionFrames = 0;    // 打开后前N帧用实际尺寸精修对齐
    constexpr float SNAP_THRESHOLD = 15.0f;
    float realSW0 = g_viewer.screenW > 0 ? g_viewer.screenW : 1920.0f;
    float realSH0 = g_viewer.screenH > 0 ? g_viewer.screenH : 1080.0f;
    // (#2581) 超大字体自适应：面板尺寸随UI字号等比放大，上限不出屏幕(内容可滚动)
    const float PANEL_W = (std::min)(uiPx(360.0f), realSW0 - 16.0f);
    const float PANEL_H = (std::min)(uiPx(660.0f), realSH0 - 16.0f);
    const bool justOpened = g_weatherPanelJustOpened;

    float realSW = g_viewer.screenW > 0 ? g_viewer.screenW : 1920.0f;
    float realSH = g_viewer.screenH > 0 ? g_viewer.screenH : 1080.0f;
    // 面板必须完整落在屏幕内 (吸附/跟随都不得把面板顶出屏幕)
    auto clampPanelToScreen = [&](float &x, float &y, float w, float h) {
        const float m = 8.0f;
        float maxX = (std::max)(m, realSW - w - m);
        float maxY = (std::max)(m, realSH - h - m);
        if (x < m) x = m;
        if (y < m) y = m;
        if (x > maxX) x = maxX;
        if (y > maxY) y = maxY;
    };
    // 当前图片屏幕矩形 (旋转90/270时宽高互换)
    auto imageRect = [&](float &l, float &t, float &r, float &b) {
        float cx = realSW * 0.5f + g_viewer.offsetX;
        float cy = realSH * 0.5f + g_viewer.offsetY;
        float halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
        float halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
        if (g_viewer.isRotated90()) std::swap(halfW, halfH);
        l = cx - halfW; t = cy - halfH;
        r = cx + halfW; b = cy + halfH;
    };

    if (justOpened) {
        g_weatherPanelJustOpened = false;
        // 默认吸附位置: 面板左缘紧贴图片右缘, 顶部与图片顶对齐
        float px = realSW * 0.5f + 50.0f, py = 8.0f;
        if (g_viewer.dimsLoaded) {
            float imgL, imgT, imgR, imgB;
            imageRect(imgL, imgT, imgR, imgB);
            px = imgR;
            py = imgT;
        }
        clampPanelToScreen(px, py, PANEL_W, PANEL_H);
        ImGui::SetNextWindowPos(ImVec2(px, py), ImGuiCond_Always);
        s_repositionFrames = 3;
        s_snapX = 1;  // panelL→imgR
        s_snapY = 3;  // panelT→imgT
    }
    ImGui::SetNextWindowSize(ImVec2(PANEL_W, PANEL_H), ImGuiCond_Appearing);

    if (!ImGui::Begin(_("天气/天空/海洋设置##weather"), &g_config.weatherPanelOpen,
                      ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }

    // 打开后前N帧: 用实际窗口尺寸精修对齐 (尺寸收敛后精确贴边)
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
        float pL = curPos.x, pT = curPos.y;
        float pR = curPos.x + curSize.x, pB = curPos.y + curSize.y;
        float imgL, imgT, imgR, imgB;
        imageRect(imgL, imgT, imgR, imgB);

        // 检测用户是否正在拖拽本面板
        bool isMovingThis = false;
        {
            ImGuiWindow *win = ImGui::GetCurrentWindowRead();
            if (win && GImGui->MovingWindow == win) isMovingThis = true;
        }

        auto targetXForSnap = [&](int snap) -> float {
            switch (snap) {
            case 1: return imgR;              // panelL→imgR
            case 2: return imgL - curSize.x;  // panelR→imgL
            case 3: return imgL;              // panelL→imgL
            case 4: return imgR - curSize.x;  // panelR→imgR
            default: return curPos.x;
            }
        };
        auto targetYForSnap = [&](int snap) -> float {
            switch (snap) {
            case 1: return imgB;              // panelT→imgB
            case 2: return imgT - curSize.y;  // panelB→imgT
            case 3: return imgT;              // panelT→imgT
            case 4: return imgB - curSize.y;  // panelB→imgB
            default: return curPos.y;
            }
        };

        if (isMovingThis) {
            // 拖拽面板: 图片跟随移动 (维持面板与图片的相对位置关系)
            float dx = ImGui::GetIO().MouseDelta.x;
            float dy = ImGui::GetIO().MouseDelta.y;
            if (dx != 0.0f || dy != 0.0f) {
                g_viewer.offsetX += dx;
                g_viewer.offsetY += dy;
                g_viewer.needsUpdate = true;
            }
            // 拖拽后重读图片矩形与面板位置 (两者均已变化)
            imageRect(imgL, imgT, imgR, imgB);
            curPos = ImGui::GetWindowPos();
            pL = curPos.x; pT = curPos.y;
            pR = curPos.x + curSize.x; pB = curPos.y + curSize.y;

            // 检测吸附: X/Y 各取距离最近的一对边缘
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
                std::abs(curPos.y - targetY) > 0.5f) {
                ImGui::SetWindowPos(ImVec2(targetX, targetY));
            }
        }
    }

    // 最终钳制: 任何路径后面板都不得露出屏幕外
    {
        ImVec2 p = ImGui::GetWindowPos();
        ImVec2 s = ImGui::GetWindowSize();
        float x = p.x, y = p.y;
        clampPanelToScreen(x, y, s.x, s.y);
        if (std::abs(x - p.x) > 0.5f || std::abs(y - p.y) > 0.5f)
            ImGui::SetWindowPos(ImVec2(x, y));
    }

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

    ImGui::End();
}

} // namespace weather
