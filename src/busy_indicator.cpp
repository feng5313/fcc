// ============================================================================
// busy_indicator.cpp — 后台忙碌状态提示实现
// ============================================================================
#include "busy_indicator.h"

#include "config.h"        // g_config.busyIndicatorExtras
#include "viewer.h"        // g_viewer 加载/pending 状态
#include "i18n.h"          // _()
#include "imgui.h"         // 前景绘制 / CalcTextSize
#include "texture_cache.h" // g_decoding（解码在飞集合）

#ifdef _WIN32
#include "plugins/plugin_host.h"  // plugins(): 插件扫描/mpv/lua/缩略图状态
#include "share_program.h"        // shareprog::fxGenerating (#11319 分享特效生成)
#include "self_installer.h"       // g_installerMode/g_shareMusic (#11324)
#endif
#ifdef FCC_USE_DX11
#include "hot_reload.h"           // hotreload::status().inFlight（编译着色器）
#endif

#include <chrono>
#include <cstdio>   // snprintf（编译着色器提示 %s 拼接）
#include <mutex>    // g_decodingMutex
#include <string>

namespace busy {

namespace {

std::string s_text;         // 当前应显示文案(已翻译)；空=无提示

// 采样节流：重数据源加锁 O(n)，150ms 采样一次（7Hz 更新状态条，无感）。
double nowSec() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 解析插件 lua worker 忙碌（扩展加载）— 任意构建安全（GL 构建无插件也返回0）
int sampleLuaBusy() {
#ifdef _WIN32
    return plugins().luaBusy();
#else
    return 0;
#endif
}

// 编译着色器在飞（第1类，不可关闭）。仅 DX11 有热重载中心。
// 返回 true 时 outLabel = 在飞周期标签(文件相对路径/扩展包文件, 空=纯注入)。
bool shaderBusy(std::string& outLabel) {
#ifdef FCC_USE_DX11
    hotreload::Status st = hotreload::status();
    if (st.inFlight <= 0)
        return false;
    outLabel = st.inFlightLabel;
    return true;
#else
    return false;
#endif
}

// 第2类：聚合返回当前在跑的第2类文案 key（中文原文）；无则空串。
// 优先级：插件 → 扩展 → 视频/媒体 → 缩略图 → 图片解码/预加载。
std::string sampleExtras() {
    const auto& v = g_viewer;

#ifdef _WIN32
    // B. 插件加载（启动扫描未结束 / mpv 异步加载中）
    // (#11319/#11324) 安装/分享程序版图片模式有意跳过插件加载(非加载中)
    // — 恒不就绪不等于在加载, 不得永久显示"正在加载插件"
    if ((!plugins().pluginsScanned() || plugins().mpvLoading()) &&
        !(selfinst::g_installerMode && !selfinst::g_shareMusic))
        return "正在加载插件...";

    // C. 扩展加载（lua worker 在飞任务）
    if (sampleLuaBusy() > 0)
        return "正在加载扩展...";
#endif

    // D. 视频/动画媒体加载中（延迟初始化 + 各内置播放器异步加载）
    if (v.pendingVideoInit || v.pendingGifLoad || v.pendingWebpLoad ||
        v.pendingCursorLoad || v.pendingFcpLoad || v.pendingWebmLoad ||
        v.pendingFbxLoad)
        return (v.isVideo || v.isMusic) ? "正在加载视频..." : "正在加载...";

#ifdef _WIN32
    // E. 生成缩略图（worker 在飞处理 + 队列待处理）
    {
        auto st = plugins().getThumbCacheStats();
        if (st.processing > 0 || st.queueSize > 0)
            return "正在生成缩略图...";
    }
#endif

    // F. 图片解码 / 预加载在飞（g_decoding 集合 + 当前图异步解码路径）
    {
        std::lock_guard<std::mutex> lk(g_decodingMutex);
        if (!g_decoding.empty())
            return "正在预加载图片...";
    }
    if (!v.pendingImagePath.empty())
        return "正在加载...";

    return "";
}

}  // namespace

// 聚合当前"应显示"的原始文案(已翻译); 无忙碌返回空串。
// 优先级: 编译着色器(不可关) → 插件 → 扩展 → 视频/媒体 → 缩略图 → 图片解码。
static std::string computeText() {
    // 第1类：编译着色器（恒显示，不受开关影响）。含文件相对路径标签(#2103)。
    std::string label;
    if (shaderBusy(label)) {
        if (label.empty())
            return _("正在编译着色器...");
        char buf[512];
        snprintf(buf, sizeof(buf), _("正在编译着色器... %s"), label.c_str());
        return buf;
    }

#ifdef _WIN32
    // (#11319) 分享程序特效生成在飞(冷缓存粒子init/布料warmup 编译) —
    // 第1类(不可关): 让接收方明确"正在生成特效"而非卡死。
    if (shareprog::fxGenerating())
        return _("正在生成特效...");
    // (#11330风主令) 分享制作/音乐组件下载状态行(进度/结果) — 替代toast,
    // 与busy同位左下角持续显示(结果类限时自动消失)。
    if (std::string ss = shareprog::statusText(); !ss.empty())
        return ss;
#endif

    // 第2类：受设置开关控制（默认关闭 → 不采样、不显示）
    if (!g_config.busyIndicatorExtras)
        return std::string();

    std::string key = sampleExtras();
    return key.empty() ? std::string() : _(key.c_str());
}

void tick() {
    static double s_last = -1e9;
    static std::string s_desired;   // 上次采样的期望文案(连续忙碌判定基准)
    static double s_desiredSince = 0.0;   // 该期望文案起算时刻
    static double s_emptySince = 0.0;     // 期望转空的起算时刻(清除迟滞)
    double t = nowSec();
    if (t - s_last < 0.10)
        return;   // 100ms 采样(节流重数据源加锁, 状态条无感更新)
    s_last = t;

    std::string desired = computeText();
    const std::string prevShown = s_text;

    if (!desired.empty()) {
        s_emptySince = 0.0;
        if (desired == s_desired) {
            // 同一忙碌持续 ≥500ms 才显示(风主: <500ms 瞬态任务无需提示)
            if (t - s_desiredSince >= 0.5)
                s_text = desired;
        } else {
            // 期望文案变化 → 重新起算稳定窗
            s_desired = desired;
            s_desiredSince = t;
        }
    } else {
        if (s_emptySince <= 0.0) s_emptySince = t;
        // 期望转空持续 ≥300ms 才清除(采样间隙/短完成不闪断)
        if (t - s_emptySince >= 0.3) {
            s_text.clear();
            s_desired.clear();
            s_desiredSince = 0.0;
        }
    }

    // 仅当显示文案变化时请求一次重绘(静态提示由已呈现帧持久保持, 主循环可休眠,
    // 不连续唤醒 → 不与解码/插件线程抢 CPU, 修复出图变慢)。
    if (s_text != prevShown)
        g_viewer.needsUpdate = true;
}

void draw() {
    if (s_text.empty())
        return;

    const auto& v = g_viewer;
    // (#风主令) BackgroundDrawList: 低于所有 ImGui 窗口/弹出面板(不遮挡),
    // 与"安装/X"入口同层(图片为 D3D 底层渲染, 仍在图片之上)。
    ImDrawList* dl = ImGui::GetBackgroundDrawList();

    // 字号(参照付费角标样式 pay_ui.cpp renderBadgeOverlay)
    const float fontPx = 16.0f;
    ImGui::PushFont(nullptr, fontPx);
    ImVec2 ts = ImGui::CalcTextSize(s_text.c_str());
    float boxW = ts.x;
    float boxH = ts.y;

    // 锚点：图片内容矩形左下角；无图片内容时贴屏幕左下角
    float ax, ay;   // 图片左下角坐标（badge 底边对齐、左边对齐）
    if (v.dimsLoaded && v.baseW > 0 && v.baseH > 0) {
        float cx = v.screenW * 0.5f + v.offsetX;
        float cy = v.screenH * 0.5f + v.offsetY;
        float hw = v.baseW * v.scale * 0.5f;
        float hh = v.baseH * v.scale * 0.5f;
        if (v.isRotated90()) {
            float tmp = hw;
            hw = hh;
            hh = tmp;
        }
        ax = cx - hw;
        ay = cy + hh;
    } else {
        ax = 0.0f;
        ay = v.screenH;
    }

    // badge 贴图片左下角内侧（左/下各留 8px 内缩）
    float x = ax + 8.0f;
    float y = ay - boxH - 8.0f;
    // 钳制到屏幕可见区域
    if (x < 4.0f) x = 4.0f;
    if (y < 4.0f) y = 4.0f;
    if (x + boxW > v.screenW - 4.0f) x = v.screenW - 4.0f - boxW;
    if (y + boxH > v.screenH - 4.0f) y = v.screenH - 4.0f - boxH;

    // (#风主令) 去黑色背景矩形 — 改"安装"文字同款黑边描边(8向阴影,
    // 任何背景可见且无色块), 黄字保持状态提示辨识度。
    ImVec2 tp(x, y);
    ImU32 shadowCol = IM_COL32(0, 0, 0, 220);
    for (int dx = -1; dx <= 1; dx++) {
        for (int dy = -1; dy <= 1; dy++) {
            if (dx == 0 && dy == 0) continue;
            dl->AddText(ImVec2(tp.x + (float)dx, tp.y + (float)dy),
                        shadowCol, s_text.c_str());
        }
    }
    dl->AddText(tp, IM_COL32(255, 215, 0, 255), s_text.c_str());
    ImGui::PopFont();
}

bool active() { return !s_text.empty(); }

}  // namespace busy
