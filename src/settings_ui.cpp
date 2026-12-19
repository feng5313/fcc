// ============================================================================
// fcc Settings UI Implementation
// ============================================================================
#include "settings_ui.h"
#include "rand_util.h"
#include "env.h"       // envbridge(ConfigToJsonSnapshot/ApplyConfigJson)
#include "fpk.h"       // setExtraPackDirs/scan(本地扩展目录res.fpk挂载; #9320)
#include "hot_reload.h"  // requestForceScan/loadExtensionPackage/unloadExtensionPackage(本地扩展; #9320)
#ifdef _WIN32
#include "self_installer.h"  // extWarmSchedule(扩展添加/启停后台预生成 atlas+shader cache; #2758)
#endif
#include "color_popup.h"  // ColorPopupButton4
#include "ui_slider.h"    // 统一滑条控件(#2679): 微调步进=10幂 + 数值归整到步进倍数

static void publishLocalExtensionDirsEnv(bool rescanFpk = false);  // 本地扩展目录→Env+fpk(定义于helper区; #9320)
#include "ui_theme.h"
#include "file_association.h"
#include "file_write_guard.h"
#include "i18n.h"
#include "corner_about.h"   // #15559/#15561 「风吹吹+版本」式样与悬浮特效同源
#include "image_meta.h"
#include "fcp_format.h"   // (#3036) isFccPath — .fcc容器元数据写入放行
#include "image_bgm.h" // 图片背景音乐(图片参数面板设置类别)
#include "fcc_version.h"
#include "image_ops.h"
#include "image_save.h"
#include "input_handler.h" // saveVideoFrame
#include "input_core.h"    // (#3049) 统一事件系统: 鼠标键电平单一真值
#include "adaptive_quality.h" // aq::setMode/mode/fastRenderBypass(特效级别 #10893)
#include "dyn_mode.h"         // dynmode::setMode/mode(动态模式 #3443)
#include "capture_recorder.h"  // #2304 截屏录屏: 菜单状态/动作
#include "dx11_context.h" // g_fastRenderMode(快速渲染模式禁用物理/特效菜单)
#include "keybind_system.h"
#include "log.h"
#include "wake_registry.h"   // 序14/16: pending进入编辑器即时唤醒
#include "shader_manager.h"  // getLuaInjectsJson(#9628 扩展着色器编译状态)
#ifdef GITHUB  // 付费挂载点仅 GitHub 版（docs/pay.md §3.1；实现位于密文模块）
#include "pay/pay_stub.h"
#endif
#include "updater.h"      // 关于页更新区块挂载点（明文通用模块）
#include "wish_ui.h"      // 关于页愿望树区块（#13745，挂载于更新类别上方）
#include "crash_report.h"  // 关于页反馈与贡献/加星区块挂载点（明文通用模块）
#include "compat.h"       // config_version 迁移链（明文纯迁移框架）
#include "cuda_device.h"  // NVML 枚举 CUDA 设备（CUDA可见设备下拉框）
#include "str_convert.h"  // utf8ToWide/wideToUtf8(另存为对话框过滤器/路径)
#include "media_api.h"
#include "sfx_file.h"        // fccaudio::stopAll (退出首步静音: 音效域/MIDI)
#include "particle/particle_ui.h"
#include "particle/particle_registry.h" // 预设动态类型名持久化(getTypeMeta)
#include "platform_time.h"
#include "plugins/plugin_host.h"
#include "softbody_render.h"
#include "curve.h" // imageShadowEnabled/applyImageBgmPlayback(g_overlay)
#include "contour_fit_gpu.h" // #2272 contourGpu::resetGpu(会话fit预算)
#include "weather_system.h" // 天空/水面属性 → 天气/海洋设置分区 (#2100)
#include "watchdog.h"       // #9707 fccForceExitNow 冻结主线程卡死检测
#include "worker_pool.h"    // #3115 命名线程注册表：退出屏障统一有界回收 detached 线程
#include "viewer.h"
#include "font_registry.h"
#include "photo_editor/editor.h"
#include "photo_editor/editor_paint.h"
#include "photo_editor/editor_history.h"
#include "photo_editor/editor_ui.h"

#ifdef _WIN32
#include "screenshot_tool.h"
#include <commdlg.h>
#include <wincrypt.h>   // CryptProtectData(llm api_key DPAPI加密)
#endif

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <chrono>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <imgui.h>
#include "imgui_internal.h" // g.Windows / ImGuiWindowFlags_Popup — 用于检测调色板popup区域
#include "ui_tooltip.h"     // uiTip: 悬浮提示自动换行(#2829)
#include "tip_dismiss.h"    // tipDismissInit: toast「不再提示」屏蔽集合快照(#2836)
#include "panel_snap.h"     // psnap 统一面板吸附管理器 (#2603)
#include <nlohmann/json.hpp>
#include "fpk.h"             // 扩展页: vfsListDir枚举扩展包(磁盘+fpk内置)
#include "plugin_market.h"   // 扩展页: GitHub 搜索/下载安装/更新检测
#include "ext_pay.h"         // 扩展页: 插件/扩展付费声明与付费入口
#include "pay/pay_site.h"    // 关于页: 官网访问 URL(携带识别令牌, #12400)

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "desktop_wallpaper.h"
#include "platform_win32.h"
#include "self_installer.h"  // 安装版隐藏"Windows桌面背景"菜单(未安装运行)
#include "share_program.h"   // #2410 制作分享程序(右键菜单/进度结果tick)
// 自动匹配轮廓 — 像素缓存/解码
#include "texture_cache.h"   // g_pixelCache
#include "image_decoder.h"   // decodeFileDownsampled / PixelData
#include "tex_limits.h"      // g_maxTextureSize
#include <mutex>
#include <shellapi.h>
#include <shlobj.h>
#include <windows.h>
#endif

using json = nlohmann::json;

// (#3187 refine2 集成收敛) 全局 ViewerState 文件级单一别名 — 本文件
// ViewerState 读写统一经此引用 v; 引用同一全局对象, 与旧函数内局部别名等价。
static auto& v = g_viewer;

// Globals
bool g_contextMenuTriggered = false;
float g_contextMenuX = 0, g_contextMenuY = 0;
int g_contextMenuCtrlPtCurve = -1;
int g_contextMenuCtrlPtAnchor = -1;
bool g_contextMenuOnCtrlPt = false; // 右键在控制点上触发 → 精简菜单
// (#2785) WARP速览期延迟触发的右键菜单 — 弹在记录的点击位置
// (非当前鼠标位置: 记录到执行间隔~1s鼠标可能已移动), 消费一次即复位。
bool g_contextMenuAtFixedPos = false;

// 右键菜单触发时的上下文快照（菜单弹出后 hoverCurveIdx 会失效）
static int s_menuCurveIdx = -1;      // 触发时悬停的曲线索引
static ImVec2 s_menuMouseNorm(0, 0); // 触发时的归一化鼠标坐标
static int s_menuCtrlPtCurve = -1;   // 触发时控制点所属曲线索引(-1=不在控制点上)
static int s_menuCtrlPtAnchor = -1;  // 触发时控制点锚点索引(-1=不在控制点上)
static bool s_menuOnCtrlPt = false;  // 触发时右键是否在控制点上(精简菜单)

// ============================================================================
// 自动匹配轮廓 — 参数调节小窗口 (魔术棒参数: 容差/羽化/粒度/边界外扩·收缩)
// ============================================================================
// 打开时快照: 原始曲线 + 像素缓冲(编辑器合成/看图解码)
// 滑块变动 → 立即重拟合写回曲线(实时生效) → 停止变动时落盘(去抖)
//   - 会话首次触摸参数时pushUndo一次 → Ctrl+Z一步回到原始线框
//   - 落盘(看图save/编辑器统一历史)在滑块停止拖动的那一帧flush
// 关闭语义:
//   确认按钮/右上角X → 保留当前匹配线框(未触摸时补记undo+落盘); 失败则恢复原状
//   取消按钮 → 恢复匹配前线框(弹回本窗口undo, 覆盖中间态落盘)
//   仅打开未触摸参数且无结果 → 纯预览, 恢复原状(无undo/无落盘)
static bool s_afWinOpen = false;   // 参数调节面板绘制中
static bool s_afSilent = false;    // 无面板会话(热键直接匹配): 完成即落盘/回滚结束
static bool s_afWinValid = false;
static int s_afCurveIdx = -1;
static bool s_afIsEditorMode = false;       // 打开时的模式快照
static BezierCurve s_afOrigCurve;           // 原始曲线(快照)
static std::vector<uint8_t> s_afPixels;     // 像素快照(RGBA)
static int s_afPixW = 0, s_afPixH = 0;
static ContourFitParams s_afParams;         // 当前调节参数
static ContourFitParams s_afLastFitParams;  // 上次拟合参数(去重)
static BezierCurve s_afLastFitResult;       // 上次拟合结果(缓存)
static bool s_afLastFitOk = false;
static float s_afSnapRatio = 0;
static ImVec2 s_afWinPos(0, 0), s_afWinSize(0, 0);
static bool s_afTouched = false;    // 用户已改过参数(首次改时pushUndo)
static bool s_afDirty = false;      // 拟合结果未落盘(滑块停止时flush)
// #2272 拟合失败自动重试: GPU专用设备为后台懒初始化(#2228), 首次拟合大概率
// 落在就绪前 — 失败后定时自动补跑直至就绪成功或额度耗尽(真失败也有限次)
static int s_afRetryLeft = 0;       // 剩余自动重试次数
static double s_afRetryDue = 0;     // 下次自动重试时刻(ImGui::GetTime秒)
static bool s_afEverFitOk = false;  // #2272 进程内曾成功过一次(此后不再自动重试)
static bool s_afParamDirty = false; // #2272 参数变化待发起(防抖)
static double s_afParamDue = 0;     // 参数防抖到期时刻
static bool s_afParamChanged = false; // #2272 参数真变化信号(只在变化帧
                                      // 设置一次due, 防每帧刷新致永不触发)
static int s_afSessionFits = 0;       // #2272 会话fit计数(每8次resetGpu)
// 异步拟合状态: curveAutoFitContour 单次 250-400ms+, 同步调用
// 阻塞 UI 线程 → 拟合移到后台分离线程, UI 线程每帧只收取结果。
// gen=会话代数(open/confirm/cancel 时++) — 迟到的旧会话结果按代数作废不应用。
static std::atomic<bool> s_afBusy{false};          // 后台拟合在途
static std::atomic<bool> s_afResultReady{false};   // 结果就绪待收取
static std::atomic<uint64_t> s_afGen{0};           // 会话代数
static uint64_t s_afAsyncGen = 0;                  // 在途请求的代数(仅UI线程访问)
static bool s_afAsyncOk = false;                   // 后台结果: 成功与否
static float s_afAsyncRatio = 0;                   // 后台结果: 吸附比例
static BezierCurve s_afAsyncResult;                // 后台结果: 曲线
static ContourFitParams s_afAsyncParams;           // 发起请求时的参数快照

// 打开会话: 快照曲线+像素; withWindow=false → 静默会话(不弹面板, 拟合完成即收尾)
static int s_ac_openAutoFitWindow(int curveIdx, bool withWindow = true) {
    auto& curves = g_overlay.currentCurves();
    if (curveIdx < 0 || curveIdx >= (int)curves.size()) return 0;

    // 像素来源1: 编辑器模式
    if (editor::isEditorActive()) {
        auto& ectx = editor::editorCtx();
        if (ectx.canvasW > 8 && ectx.canvasH > 8 && !ectx.layers.empty()) {
            s_afPixels.assign((size_t)ectx.canvasW * ectx.canvasH * 4, 0);
            editor::compositeLayers(ectx.layers, ectx.canvasW, ectx.canvasH,
                                    s_afPixels.data());
            s_afPixW = ectx.canvasW;
            s_afPixH = ectx.canvasH;
            s_afIsEditorMode = true;
        } else {
            return 0;
        }
    } else {
        // 像素来源2: 看图模式
        extern std::unordered_map<std::string, PixelData> g_pixelCache;
        extern std::mutex g_pixelMutex;
        PixelData pd;
        {
            std::lock_guard<std::mutex> lk(g_pixelMutex);
            auto it = g_pixelCache.find(v.currentSource);
            if (it != g_pixelCache.end() && it->second.pixels &&
                it->second.w > 8 && it->second.h > 8)
                pd = it->second;
        }
        if (!pd.pixels || pd.w <= 8 || pd.h <= 8) {
            watchdog::selfBudget(30000);  // 同步解码不可分片, 预算窗口
            pd = decodeFileDownsampled(v.currentSource, g_maxTextureSize);
            if (pd.pixels && pd.w > 8 && pd.h > 8)
                pixelCachePut(v.currentSource, pd);   // 自带锁+字节记账(项18c)
        }
        if (!pd.pixels || pd.w <= 8 || pd.h <= 8) return 0;
        s_afPixels.assign(pd.pixels->begin(), pd.pixels->end());
        s_afPixW = pd.w;
        s_afPixH = pd.h;
        s_afIsEditorMode = false;
    }

    s_afCurveIdx = curveIdx;
    s_afOrigCurve = curves[curveIdx];
    s_afParams = ContourFitParams();          // 默认参数
    // #2272 属性线框(天空/水面/树林/草地/人脸)默认启用语义识别匹配
    s_afParams.semantic = objectKindSemanticClass(curves[curveIdx].objectKind);
    s_afLastFitParams = ContourFitParams{-1, -1, -1, -1}; // 哨兵: tolerance<0强制首次拟合
    s_afLastFitOk = false;
    s_afSnapRatio = 0;
    s_afTouched = false;
    s_afDirty = false;
    s_afParamDirty = false;
    s_afParamChanged = false;
    s_afSessionFits = 0;
    // #2272 GPU后台初始化就绪竞态的自动重试额度(0.4s间隔×20≈8s窗口)
    s_afRetryLeft = 20;
    s_afRetryDue = 0;
    // 异步状态复位: 代数++作废旧会话在途结果(在途线程自然跑完, 结果被丢弃)
    s_afGen.fetch_add(1, std::memory_order_release);
    s_afResultReady.store(false, std::memory_order_release);
    s_afWinOpen = withWindow;
    s_afSilent = !withWindow;
    return 1;
}

// 供右键菜单共用(input_handler 无法触达static): 打开参数调节面板
int openAutoFitContourWindow(int curveIdx) {
    return s_ac_openAutoFitWindow(curveIdx, true);
}

// 热键(Shift+A)直接匹配: 默认参数(含羽化默认值)一次性拟合, 成功写回+undo+落盘,
// 失败走既有自动补跑额度, 耗尽后回滚原线框 — 会话推进复用面板的每帧tick
int autoFitContourDirect(int curveIdx) {
    if (s_afWinOpen || s_afSilent)
        return 2; // 已有会话在途(面板开着/上次拟合未完) → 忽略重复触发
    if (s_ac_openAutoFitWindow(curveIdx, false) != 1)
        return 0;
    v.showToast(_("匹配中..."));
    return 1;
}

// 落盘dirty(滑块停止拖动时/窗口关闭时flush)
static void s_af_flushPersist() {
    if (!s_afDirty || !s_afLastFitOk) return;
    s_afDirty = false;
    if (s_afIsEditorMode) {
        editor::editorNotifyCurveModifiedForHistory();
    } else {
        g_overlay.save(g_overlay.currentImage);
    }
}

// 会话收尾(面板确认/取消、静默会话结束共用): 标志复位 + 在途结果作废 + 释放像素快照
static void s_ac_endSession() {
    s_afWinOpen = false;
    s_afSilent = false;
    s_afWinValid = false;
    s_afCurveIdx = -1;
    s_afRetryLeft = 0;
    s_afRetryDue = 0;
    s_afParamDirty = false;
    s_afParamChanged = false;
    // 作废在途拟合结果(迟到的后台结果不得污染下一会话)
    s_afGen.fetch_add(1, std::memory_order_release);
    s_afResultReady.store(false, std::memory_order_release);
    // 释放像素快照内存
    s_afPixels.clear();
    s_afPixels.shrink_to_fit();
}

// 确认关闭: 保留当前匹配的线框并关闭 (确认按钮/右上角X按钮/静默会话成功收尾共用)
//   - 拟合结果有效 → 保留(未触摸过时补记undo, 保证Ctrl+Z可回退) + flush落盘
//   - 无结果(失败状态) → 恢复匹配前线框(必要时弹回本窗口undo+落盘覆盖中间态)
static void s_ac_confirmAutoFitWindow() {
    if (!s_afWinOpen && !s_afSilent) return;
    auto& curves = g_overlay.currentCurves();
    bool idxValid = s_afCurveIdx >= 0 && s_afCurveIdx < (int)curves.size();
    if (s_afLastFitOk && idxValid) {
        // 保留当前匹配的线框
        if (!s_afTouched) {
            s_afTouched = true;
            g_overlay.pushUndo(); // 确认接受预览结果 → 补记undo
            s_afDirty = true;     // 首帧预览未落盘过, 强制flush
        }
        s_af_flushPersist(); // flush未落盘部分(滑块刚拖完就关的场景)
    } else {
        // 无拟合结果 → 恢复匹配前线框
        if (idxValid) {
            curves[s_afCurveIdx] = s_afOrigCurve;
            v.needsUpdate = true;
        }
        if (s_afTouched) {
            g_overlay.popUndo(); // 弹回本窗口undo条目(不残留无意义快照)
            if (s_afIsEditorMode)
                editor::editorNotifyCurveModifiedForHistory();
            else
                g_overlay.save(g_overlay.currentImage); // 覆盖可能的中间态落盘
        }
    }
    s_ac_endSession();
}

// 取消关闭: 恢复匹配前线框并关闭 (取消按钮/静默会话失败收尾共用)
static void s_ac_cancelAutoFitWindow() {
    if (!s_afWinOpen && !s_afSilent) return;
    auto& curves = g_overlay.currentCurves();
    if (s_afCurveIdx >= 0 && s_afCurveIdx < (int)curves.size()) {
        curves[s_afCurveIdx] = s_afOrigCurve;
        v.needsUpdate = true;
    }
    if (s_afTouched) {
        g_overlay.popUndo(); // 弹回本窗口undo条目
        if (s_afIsEditorMode)
            editor::editorNotifyCurveModifiedForHistory();
        else
            g_overlay.save(g_overlay.currentImage); // 覆盖可能的中间态落盘
    }
    s_ac_endSession();
}

// 带左右微调按钮的浮点滑条 (统一实现 uisl; ContentRegionAvail 宽度域):
//   < 按钮 + 滑条 + > 按钮 + 右侧标签; 步进对齐10幂, 调节值归整为步进倍数
// 返回滑条本体hover状态(供tooltip; hover由Result给出, 不受末项按钮影响)
// changed(可选)=值是否变化
static bool s_afSliderFloat(const char* label, float* v, float mn, float mx,
                            const char* fmt, bool* changed = nullptr) {
    uisl::Opts o;
    o.fmt = fmt;
    o.useItemWidth = false;
    uisl::Result r;
    uisl::sliderFloat(label, v, mn, mx, o, &r);
    if (changed) *changed = r.changed;
    return r.hovered;
}

// 带左右微调按钮的整型滑条 (同上布局/步进规则)
static bool s_afSliderInt(const char* label, int* v, int mn, int mx,
                          bool* changed = nullptr) {
    uisl::Opts o;
    o.useItemWidth = false;
    uisl::Result r;
    uisl::sliderInt(label, v, mn, mx, o, &r);
    if (changed) *changed = r.changed;
    return r.hovered;
}

// 后台重拟合: curveAutoFitContour 单次250-400ms+ → 分离线程执行, UI线程每帧收取
// (userTouch=true: 首次触摸记undo快照, 发起此刻曲线=改动前状态; 编辑器模式内部跳过)
static void s_af_requestRefit(bool userTouch) {
    if (userTouch && !s_afTouched) {
        s_afTouched = true;
        g_overlay.pushUndo();
    }
    if (s_afBusy.load(std::memory_order_acquire))
        return; // 在途: 完成后一致性检查再触发
    s_afAsyncParams = s_afParams;
    s_afAsyncGen = s_afGen.load(std::memory_order_relaxed);
    std::vector<uint8_t> pix; // 值拷贝快照(线程安全, UI侧后续修改无碍)
    pix.assign(s_afPixels.begin(), s_afPixels.end());
    int pw = s_afPixW, ph = s_afPixH;
    BezierCurve orig = s_afOrigCurve;
    ContourFitParams prm = s_afAsyncParams;
    s_afBusy.store(true, std::memory_order_release);
    std::thread([pix = std::move(pix), pw, ph, orig, prm]() {
        float ratio = 0;
        BezierCurve fitted;
        bool ok = curveAutoFitContour(orig, fitted, pix.data(), pw, ph,
                                      prm, &ratio);
        s_afAsyncOk = ok;
        s_afAsyncRatio = ratio;
        if (ok)
            s_afAsyncResult = std::move(fitted);
        s_afResultReady.store(true, std::memory_order_release);
        s_afBusy.store(false, std::memory_order_release);
    }).detach();
}

// 会话推进(每帧执行, 面板绘制与否均适用): 索引失效→收尾; 收取后台结果→写回曲线;
// 首帧哨兵拟合; 参数变化防抖重拟合; 失败自动补跑; 静默会话(热键直接匹配)
// 完成即落盘/回滚并结束
static void s_af_tickSession() {
    auto& curves = g_overlay.currentCurves();
    // 曲线索引失效(外部删除/切图) → 面板按确认语义收尾, 静默会话直接结束(不改曲线)
    if (s_afCurveIdx < 0 || s_afCurveIdx >= (int)curves.size()) {
        if (s_afWinOpen)
            s_ac_confirmAutoFitWindow();
        else
            s_ac_endSession();
        return;
    }

    // 收取后台拟合结果(每帧至多一次; 代数不符=过期会话 → 丢弃)
    if (s_afResultReady.load(std::memory_order_acquire) &&
        !s_afBusy.load(std::memory_order_acquire)) {
        s_afResultReady.store(false, std::memory_order_relaxed);
        if (s_afAsyncGen == s_afGen.load(std::memory_order_acquire)) {
            s_afLastFitOk = s_afAsyncOk;
            s_afSnapRatio = s_afAsyncRatio;
            if (s_afAsyncOk)
                s_afLastFitResult = s_afAsyncResult;
            // 实时写回(失败回退原状)
            curves[s_afCurveIdx] = s_afAsyncOk ? s_afAsyncResult : s_afOrigCurve;
            // 用发起时参数快照写回(拖动中滑块已变的场景防参数-结果错位)
            s_afLastFitParams = s_afAsyncParams;
            s_afDirty = s_afTouched; // 预览(未触摸)不落盘
            // #2272 会话期fit预算: NVIDIA驱动多次fit后VA累积→随机崩溃
            // (nvwgf2umx c0000005实测); 每8次fit重建contour专用设备
            // (下次fit自动kickBgInit后台重建, 自动重试机制接管过渡)
            if (++s_afSessionFits >= 8) {
                s_afSessionFits = 0;
                contourGpu::resetGpu();
            }
            if (s_afAsyncOk) {
                s_afRetryLeft = 0;   // #2272 成功即停止自动重试
                s_afEverFitOk = true; // 进程级首成功: 此后真失败交还用户调参
            } else {
                s_afRetryDue = ImGui::GetTime() + 0.4; // 失败: 0.4s后补跑
            }
            v.needsUpdate = true;
            if (s_afSilent) {
                // 热键直接匹配无面板: 成功=确认落盘, 失败(额度耗尽/已曾成功)=回滚原线框
                g_overlay.resetInteraction(); // 锚点数已变, 悬浮索引作废
                if (s_afAsyncOk) {
                    s_ac_confirmAutoFitWindow();
                    v.showToast(_("已匹配轮廓"));
                } else if (s_afEverFitOk || s_afRetryLeft <= 0) {
                    s_ac_cancelAutoFitWindow();
                    v.showToast(_("匹配失败 — 调整容差或切换外扩/收缩"));
                } else {
                    return; // 补跑额度未尽: 等下一帧自动重试
                }
                return;
            }
        }
    }

    // 首帧哨兵(tolerance<0)强制首次拟合 — 面板首次拟合是默认参数预览(不记undo);
    // 静默会话首次拟合直接生效, 记undo使Ctrl+Z可回退原线框
    if (s_afLastFitParams.tolerance < 0) {
        s_af_requestRefit(s_afSilent);
    } else if (!(s_afParams == s_afLastFitParams)) {
        // #2272 参数变化→防抖0.15s后发起(拖动滑动条每帧都触发参数变化,
        // 无间隔连发fit=每次fit全量GPU资源重建, 密集fit在NVIDIA驱动层
        // 累积VA致随机c0000005崩溃实测 — 拖动停顿后才真正发起)
        // ⚠修复: due只在参数真正变化的那帧设置一次 — 旧实现每帧刷新due,
        // "now >= due"永远差0.15s不成立, refit永不发起(滑条完全无效根因)
        if (s_afParamChanged) {
            s_afParamChanged = false;
            s_afParamDirty = true;
            s_afParamDue = ImGui::GetTime() + 0.15;
        }
    } else if (!s_afLastFitOk && !s_afBusy.load(std::memory_order_acquire) &&
               s_afRetryLeft > 0 && !s_afEverFitOk &&
               ImGui::GetTime() >= s_afRetryDue) {
        // #2272 自动补跑: 仅限"进程内从未成功过"的GPU后台懒初始化就绪竞态
        // (首次使用/驱动重置), 以0.4s间隔重试直至首成功。成功后的真失败
        // 不自动重试 — 防失败风暴(每轮3次窗口资源重建)在虚拟内存极限下
        // 触发NVIDIA驱动崩溃(实测crash c0000005 nvwgf2umx, VA 99.99%满)
        s_afRetryLeft--;
        s_afRetryDue = ImGui::GetTime() + 0.4;
        s_af_requestRefit(false);
    }

    // #2272 防抖到期且空闲 → 发起参数驱动的重拟合
    if (s_afParamDirty && ImGui::GetTime() >= s_afParamDue &&
        !s_afBusy.load(std::memory_order_acquire)) {
        s_afParamDirty = false;
        s_afRetryLeft = 20; // 参数驱动的新拟合: 重置自动重试额度
        s_af_requestRefit(true);
    }
}

void renderAutoFitContourWindow() {
    static psnap::Ctx s_snapCtx;   // 统一吸附管理器 (#2603)
    if (!s_afWinOpen) {
        if (s_afSilent) s_af_tickSession(); // 热键直接匹配: 无面板也要推进会话
        psnap::close(s_snapCtx);
        return;
    }

    // 参数变化→后台重拟合调度 + 后台结果收取(会话失效时内部已收尾)
    s_af_tickSession();
    if (!s_afWinOpen) {
        psnap::close(s_snapCtx);
        return;
    }

    // (#2581) 超大字体自适应：宽度/估算高度随UI字号等比放大，防止大字号文字溢出
    float initW = uiPx(420.0f);
    // #2272 窗口高度改为自适应内容(AlwaysAutoResize) — 消除固定400px的
    // 大片底部空白; 定位只需估算高度(内容≈标题+3滑块+边界行+[语义行]
    // +状态行+按钮行)
    bool isSemanticKind =
        objectKindSemanticClass(s_afOrigCurve.objectKind) != 0;
    float estH = uiPx(isSemanticKind ? 292.0f : 268.0f);
    // 窗口定位: 图片中心附近, 尽量避开原线框bbox(用户需要看着线框调滑块)
    // 策略: 中心/上/下/左/右五个候选位, 选与线框bbox重叠面积最小者
    ImVec2 winPos;
    {
        float imgCX = v.screenW * 0.5f + v.offsetX;
        float imgCY = v.screenH * 0.5f + v.offsetY;
        // 计算原线框在屏幕上的bbox
        ImVec4 curveBox(1e9f, 1e9f, -1e9f, -1e9f); // x1,y1,x2,y2
        bool boxValid = false;
        if (v.dimsLoaded && v.baseW > 0) {
            float dispW = v.baseW * v.scale;
            float dispH = v.baseH * v.scale;
            for (auto& a : s_afOrigCurve.anchors) {
                ImVec2 sp = normalizedToScreen(a, imgCX, imgCY, dispW, dispH,
                                               (float)v.rotation,
                                              v.flipHRendered() && !editor::isEditorActive());
                curveBox.x = std::min(curveBox.x, sp.x);
                curveBox.y = std::min(curveBox.y, sp.y);
                curveBox.z = std::max(curveBox.z, sp.x);
                curveBox.w = std::max(curveBox.w, sp.y);
                boxValid = true;
            }
        }
        // 五候选: 中心 + 四方向偏移(窗口贴着bbox边缘外)
        ImVec2 c0(imgCX - initW * 0.5f, imgCY - estH * 0.5f);
        float margin = 16.0f;
        ImVec2 cUp(c0.x, 0.0f);
        ImVec2 cDown(c0.x, 0.0f);
        ImVec2 cLeft(0.0f, c0.y);
        ImVec2 cRight(0.0f, c0.y);
        if (boxValid) {
            cUp.y = curveBox.y - estH - margin;     // bbox上方
            cDown.y = curveBox.w + margin;          // bbox下方
            cLeft.x = curveBox.x - initW - margin;  // bbox左侧
            cRight.x = curveBox.z + margin;         // bbox右侧
        }
        ImVec2 cands[5] = {c0, cUp, cDown, cLeft, cRight};
        // 与bbox重叠面积计算
        auto overlapArea = [&](const ImVec2& wp) -> float {
            if (!boxValid) return 0;
            float ox = std::min(wp.x + initW, curveBox.z) -
                       std::max(wp.x, curveBox.x);
            float oy = std::min(wp.y + estH, curveBox.w) -
                       std::max(wp.y, curveBox.y);
            return std::max(ox, 0.0f) * std::max(oy, 0.0f);
        };
        // 屏幕可见度评分(完全可见=0, 越出屏越多罚分越大)
        auto offscreen = [&](const ImVec2& wp) -> float {
            float off = 0;
            if (wp.x < 0) off += -wp.x;
            if (wp.y < 0) off += -wp.y;
            if (wp.x + initW > v.screenW) off += wp.x + initW - v.screenW;
            if (wp.y + estH > v.screenH) off += wp.y + estH - v.screenH;
            return off;
        };
        winPos = c0;
        float bestScore = 1e18f;
        for (auto& c : cands) {
            // clamp到屏幕内再评估
            ImVec2 cc(std::clamp(c.x, 0.0f, std::max(v.screenW - initW, 0.0f)),
                      std::clamp(c.y, 0.0f, std::max(v.screenH - estH, 0.0f)));
            // 主目标: 避开线框(重叠面积×10) + 次目标: 贴近图片中心(距离)
            float dx = (cc.x + initW * 0.5f) - imgCX;
            float dy = (cc.y + estH * 0.5f) - imgCY;
            float centerDist = std::sqrt(dx * dx + dy * dy);
            float score = overlapArea(cc) * 10.0f + centerDist + offscreen(cc);
            if (score < bestScore) {
                bestScore = score;
                winPos = cc;
            }
        }
    }
    // #2272 自适应高度: AlwaysAutoResize每帧按内容重算高度; 宽度下限initW、
    // 上限屏宽——按钮/长文字行纳入auto-fit(语言切换不截断), 不再固定420
    ImGui::SetNextWindowSizeConstraints(ImVec2(initW, 0.0f),
                                        ImVec2(FLT_MAX, FLT_MAX));
    // 统一吸附管理器 (#2603): 智能候选位定位(默认无吸附), 可拖拽吸附
    psnap::frame(s_snapCtx, {/*snapX*/ 0, /*snapY*/ 0,
                             /*freeX*/ winPos.x, /*freeY*/ winPos.y,
                             /*estW*/ initW, /*estH*/ estH,
                             /*name*/ "autofit"});

    ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize;
    char title[128];
    snprintf(title, sizeof(title), "%s #%d###AutoFitContourWin",
             _("自动匹配轮廓"), s_afCurveIdx + 1);
    bool open = s_afWinOpen;
    ImGui::Begin(title, &open, flags);
    psnap::end(s_snapCtx);
    s_afWinOpen = open;
    s_afWinPos = ImGui::GetWindowPos();
    s_afWinSize = ImGui::GetWindowSize();
    s_afWinValid = true;
    if (!s_afWinOpen) {
        ImGui::End();
        s_ac_confirmAutoFitWindow(); // X按钮 = 确认(保留当前匹配线框)
        return;
    }

    float contentW = ImGui::GetWindowContentRegionMax().x -
                     ImGui::GetWindowContentRegionMin().x;

    ImGui::TextDisabled("%s #%d  (%s)", _("线框"), s_afCurveIdx + 1,
                        s_afIsEditorMode ? _("编辑器") : _("看图"));
    ImGui::Separator();

    // 参数滑块 (参照图片编辑模式"魔术棒"参数; 粒子面板式左右微调按钮布局)
    // 滑块参数变化立刻更新匹配的线框 (下方参数一致性检查触发refit)
    bool changed = false;
    {
        int tolI = (int)std::lround(s_afParams.tolerance);
        bool ch = false;
        bool hov = s_afSliderInt(_("容差"), &tolI, 0, 255, &ch);
        if (ch) {
            s_afParams.tolerance = (float)tolI;
            s_afParamChanged = true;
        }
        if (hov)
            uiTip("%s", _("与种子点颜色的相似度阈值\n值越大匹配范围越广"));
        changed |= ch;
    }
    {
        int feaI = (int)std::lround(s_afParams.feather);
        bool ch = false;
        bool hov = s_afSliderInt(_("羽化"), &feaI, 0, 50, &ch);
        if (ch) {
            s_afParams.feather = (float)feaI;
            s_afParamChanged = true;
        }
        if (hov)
            uiTip("%s", _("匹配区域边缘柔化半径(像素)\n值越大轮廓越平滑"));
        changed |= ch;
    }
    {
        bool ch = false;
        bool hov = s_afSliderFloat(_("粒度"), &s_afParams.precision, 0.1f, 3.0f,
                                   "%.2f", &ch);
        if (ch)
            s_afParamChanged = true;
        if (hov)
            uiTip("%s", _("轮廓简化容差(像素)\n值越小控制点越多(细节丰富)\n值越大控制点越少(更平滑)"));
        changed |= ch;
    }
    // 边界模式 (替换旧"缩放"滑条): 外扩=匹配环外侧边界, 收缩=环内侧边界
    {
        bool ch = false;
        float btnH = ImGui::GetFrameHeight();
        float btnW = std::max((contentW - ImGui::CalcTextSize(_("边界")).x -
                               ImGui::GetStyle().ItemSpacing.x * 4.0f) *
                                  0.5f,
                              40.0f);
        ImGui::PushID("afmode");
        ImVec4 acc = getAccentColor();
        bool hov = false;
        for (int m = 1; m >= 0; m--) { // 左=外扩(默认) 右=收缩
            if (m != 1)
                ImGui::SameLine(0, ImGui::GetStyle().ItemSpacing.x);
            bool active = s_afParams.mode == m;
            if (active)
                ImGui::PushStyleColor(ImGuiCol_Button, acc);
            if (ImGui::Button(m == 1 ? _("外扩") : _("收缩"),
                              ImVec2(btnW, btnH))) {
                if (!active) {
                    s_afParams.mode = m;
                    s_afParamChanged = true;
                    ch = true;
                }
            }
            hov = hov || ImGui::IsItemHovered();
            if (active)
                ImGui::PopStyleColor();
        }
        ImGui::PopID();
        ImGui::SameLine();
        ImGui::TextUnformatted(_("边界"));
        if (hov)
            uiTip("%s", _("N点魔术棒匹配像素形成环绕线框的环\n外扩=吸到环外侧边界(线框画在目标内部/边框上)\n收缩=吸到环内侧边界(线框画在背景上时收紧到目标轮廓)"));
        changed |= ch;
    }
    // #2272 语义识别开关 — 仅 物体属性线框(天空/水面/树林/草地/人脸) 显示:
    // 纯GPU逐像素类别打分匹配目标连通域(参考lightcraft天空选择启发式)
    if (isSemanticKind) {
        bool ch = false;
        bool on = s_afParams.semantic != 0;
        ImGui::PushID("afsemantic");
        if (ImGui::Checkbox(_("语义识别"), &on)) {
            s_afParams.semantic =
                on ? objectKindSemanticClass(s_afOrigCurve.objectKind) : 0;
            s_afParamChanged = true;
            ch = true;
        }
        ImGui::SameLine();
        ImGui::TextColored(ImColor(objectKindColor(s_afOrigCurve.objectKind)),
                           "%s", _(objectKindKey(s_afOrigCurve.objectKind)));
        ImGui::PopID();
        if (ImGui::IsItemHovered())
            uiTip("%s", _("按线框物体属性自动识别目标区域\n(天空/水面/树林/草地/人脸)\n容差=识别严格度, 越大匹配越宽松"));
        changed |= ch;
    }
    // (HSV 三个权重参数滑块不在UI中)
    // 底层HSV多维判据(hue/sat/valWeight)保留, 默认权重0 = 纯YCbCr判据行为不变

    // 状态行: 吸附比例/结果 (重拟合调度/后台结果收取见 s_af_tickSession)
    ImGui::Separator();
    if (s_afLastFitOk) {
        ImGui::TextColored(getAccentColor(), "%s", _("已匹配轮廓"));
        ImGui::SameLine();
        ImGui::TextDisabled("(%d%% %s, %d %s)",
                            (int)(s_afSnapRatio * 100), _("吸附"),
                            (int)s_afLastFitResult.anchors.size(),
                            _("控制点"));
    } else if (s_afBusy.load(std::memory_order_acquire)) {
        ImGui::TextDisabled("%s", _("匹配中..."));
    } else {
        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.4f, 1.0f), "%s",
                           _("匹配失败 — 调整容差或切换外扩/收缩"));
    }

    // 滑块停止拖动 → 落盘(去抖: 拖动中不save, 每帧检查是否无新变动)
    {
        static bool s_afSliderActive = false;
        bool active = ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
                      ImGui::IsWindowFocused();
        if (s_afSliderActive && !active)
            s_af_flushPersist(); // 刚释放鼠标 → flush
        s_afSliderActive = active;
    }

    // 按钮: 取消(恢复匹配前线框并关闭) / 确认(保留当前匹配线框并关闭)
    // 右上角X按钮等同"确认"
    ImGui::Separator();
    // 按钮宽度按文字实测自适应(长语言不截断; 窗口宽已纳入auto-fit)
    if (ImGui::Button(_("取消"), ImVec2(0, 0))) {
        ImGui::End();
        s_ac_cancelAutoFitWindow();
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button(_("确认"), ImVec2(0, 0))) {
        ImGui::End();
        s_ac_confirmAutoFitWindow();
        return;
    }

    ImGui::End();
}

bool isAutoFitContourWindowOpen() { return s_afWinOpen; }

// ---- (#2272 RPC) 调节窗口参数读写: 与真人拖滑条同路径 -----------------
// set: 修改 s_afParams + 走参数防抖(render窗口的参数一致性检查下一帧
// 捕获差异触发refit) — 与滑块变动完全一致的生效链路, RPC自动化可信。
int setAutoFitParams(const AutoFitParamsOverride &o) {
    if (!s_afWinOpen) return 0;
    if (o.has & 0x1) s_afParams.tolerance = o.tolerance;
    if (o.has & 0x2) s_afParams.feather = o.feather;
    if (o.has & 0x4) s_afParams.precision = o.precision;
    if (o.has & 0x8) s_afParams.mode = o.mode;
    if (o.has & 0x10) {
        s_afParams.semantic =
            o.semantic == 0
                ? 0
                : objectKindSemanticClass(s_afOrigCurve.objectKind);
    }
    // 参数变化 → 防抖0.15s后refit(等价滑块拖动; 首帧哨兵已过, 一致性
    // 检查在下一帧看到参数与lastFit不一致即置dirty)
    s_afParamChanged = true;
    s_afParamDirty = true;
    s_afParamDue = ImGui::GetTime() + 0.15;
    return 1;
}

AutoFitStateSnapshot getAutoFitState() {
    AutoFitStateSnapshot s;
    s.valid = s_afWinOpen;
    if (!s_afWinOpen) return s;
    s.curveIdx = s_afCurveIdx;
    s.tolerance = s_afParams.tolerance;
    s.feather = s_afParams.feather;
    s.precision = s_afParams.precision;
    s.mode = s_afParams.mode;
    s.semantic = s_afParams.semantic;
    s.busy = s_afBusy.load(std::memory_order_acquire);
    s.lastFitOk = s_afLastFitOk;
    s.snapRatio = s_afSnapRatio;
    s.anchors = s_afLastFitOk
                    ? (int)s_afLastFitResult.anchors.size()
                    : 0;
    return s;
}

// 关联提示窗口状态（前向声明，定义在文件后面 renderAssocPrompt 区域）
static bool s_assocPromptOpen = false;


static bool s_settingsOpen = false;
static std::string s_jsonPath;     // fcc.json path
static json s_userSettings;        // user overrides from fcc.json

// Tab selection
enum class SettingsTab { General, Physics, Input, Plugins, About };
static SettingsTab s_currentTab = SettingsTab::General;
static bool s_forceTabSwitch = false; // one-shot: force switch next frame
static bool s_pluginSettingsChanged = false; // 插件设置已变更，需重启生效

// Public version: open settings to a specific tab
void openSettingsToTab(int tab) {
  s_currentTab = static_cast<SettingsTab>(tab);
  s_forceTabSwitch = true;
  s_settingsOpen = true;
}
// Note: tab index 0=General, 1=Physics, 2=Input, 3=Plugins, 4=About

// 角标/付费对话框入口 — 打开设置窗口并切到「关于」页（通用机制，无付费语义）
void openSettingsToAbout() { openSettingsToTab((int)SettingsTab::About); }

void toggleKeybindSettings() {
  if (s_settingsOpen && s_currentTab == SettingsTab::Input) {
    closeSettings();
  } else {
    openSettingsToTab(2);
  }
}

bool isKeybindSettingsOpen() {
  return s_settingsOpen && s_currentTab == SettingsTab::Input;
}

// ============================================================================
// Load / Save fcc.json
// ============================================================================

// llm api_key DPAPI加密(用户级, 无需管理密钥): "dpapi:"+base64(blob);
// 加密失败回退明文; 读取遇旧明文原样使用(下次保存自动升级加密)
#ifdef _WIN32
static std::string encryptLlmApiKey(const std::string &plain) {
  static const char *b64t =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  if (plain.empty()) return plain;
  DATA_BLOB in{(DWORD)plain.size(), (BYTE *)plain.data()};
  DATA_BLOB out{};
  if (!CryptProtectData(&in, L"fcc.llm.api_key", nullptr, nullptr, nullptr, 0,
                        &out))
    return plain;
  std::string s = "dpapi:";
  for (DWORD i = 0; i + 2 < out.cbData; i += 3) {
    DWORD v = (out.pbData[i] << 16) | (out.pbData[i + 1] << 8) | out.pbData[i + 2];
    s += b64t[(v >> 18) & 63]; s += b64t[(v >> 12) & 63];
    s += b64t[(v >> 6) & 63];  s += b64t[v & 63];
  }
  DWORD r = out.cbData % 3;
  if (r == 1) {
    DWORD v = out.pbData[out.cbData - 1] << 16;
    s += b64t[(v >> 18) & 63]; s += b64t[(v >> 12) & 63]; s += "==";
  } else if (r == 2) {
    DWORD v = (out.pbData[out.cbData - 2] << 16) | (out.pbData[out.cbData - 1] << 8);
    s += b64t[(v >> 18) & 63]; s += b64t[(v >> 12) & 63]; s += b64t[(v >> 6) & 63]; s += '=';
  }
  LocalFree(out.pbData);
  return s;
}
// 单层解密: "dpapi:"+base64(CryptProtectData) → 明文; 失败/损坏返回空串
static std::string decryptLlmApiKeyOne(const std::string &s) {
  static signed char rev[256];
  static bool revInit = [] {
    memset(rev, -1, sizeof(rev));
    int v = 0;
    const char *b64t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123"
                       "456789+/";
    for (int i = 0; b64t[i]; i++)
      rev[(unsigned char)b64t[i]] = (signed char)(v++);
    return true;
  }();
  (void)revInit;
  std::vector<BYTE> blob;
  blob.reserve(s.size());
  for (size_t i = 6; i < s.size(); i++) {
    if (s[i] == '=' || s[i] == '\n' || s[i] == '\r')
      continue;
    int v = rev[(unsigned char)s[i]];
    if (v < 0)
      return std::string(); // 损坏 → 空串(绝不能把密文原文当key用)
    blob.push_back((BYTE)v);
  }
  std::string bytes;
  bytes.reserve(blob.size() * 3 / 4 + 3);
  unsigned acc = 0;
  int bits = 0;
  for (BYTE b : blob) {
    acc = (acc << 6) | b;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      bytes += (char)((acc >> bits) & 0xFF);
    }
  }
  DATA_BLOB in{(DWORD)bytes.size(), (BYTE *)bytes.data()};
  DATA_BLOB out{};
  if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, 0, &out))
    return std::string(); // 解密失败 → 空串(跨机器/损坏密文)
  std::string plain((const char *)out.pbData, out.cbData);
  LocalFree(out.pbData);
  return plain;
}

static std::string decryptLlmApiKey(const std::string &s) {
  if (s.rfind("dpapi:", 0) != 0)
    return s; // 旧明文
  // 递归解套(≤16层): 旧版解密bug把"dpapi:..."原文当key驻留内存, 下次保存
  // 又被当作明文重新加密 → 每次重启+保存加一层。逐层剥到非dpapi前缀即真key
  // (真实API key不会以"dpapi:"开头); 中途失败=损坏返回空串
  std::string cur = s;
  for (int depth = 0; depth < 16 && cur.rfind("dpapi:", 0) == 0; depth++) {
    cur = decryptLlmApiKeyOne(cur);
    if (cur.empty())
      return cur;
  }
  if (cur.rfind("dpapi:", 0) == 0)
    return std::string(); // 超过16层仍密文: 视为损坏弃置
  return cur;
}
#else
static std::string encryptLlmApiKey(const std::string &s) { return s; }
static std::string decryptLlmApiKey(const std::string &s) { return s; }
#endif

// ============================================================================
// config 序列化字段表 (#3112 序7+8)
// 简单对称字段双侧共享: 写=j[cat][key]=g_config.field; 读=缺键回退当前值。
// 复杂语义(gp 防污染/getRanged 域校验/版本迁移/空值跳过/后钳制/加密/
// installer 门控/sway 版本门控)不入表, 留在 configToJson/jsonToConfig
// 手写区(后钳制代码须位于表展开之后)。
// 新增简单字段: 表加一行即读写双侧同步; tools/config_field_audit.py
// 审计 config.h ↔ 表+手写区覆盖(加字段忘序列化会报警 FAIL)。
// ============================================================================
#define FCC_CFG_TABLE(F) \
    /* display */ \
    F("display", "preload_count", preloadCount) \
    F("display", "fit_margin", fitMargin) \
    F("display", "info_bar_duration_ms", infoBarDurationMs) \
    F("display", "jpeg_quality", jpegQuality) \
    F("display", "video_panel_height", videoPanelHeight) \
    F("display", "video_panel_auto_hide", videoPanelAutoHide) \
    F("display", "music_panel_auto_hide", musicPanelAutoHide) \
    F("display", "music_info_bar", musicInfoBar) \
    F("display", "music_cover_width", musicCoverWidth) \
    F("display", "music_cover_force_none", musicCoverForceNone) \
    F("display", "embedded_width", embeddedDisplayWidth) \
    F("display", "media_volume", mediaVolume) \
    F("display", "audio_session_heal", audioSessionHeal) \
    F("display", "lyrics_font_size", lyricsFontSize) \
    F("display", "lyrics_font_family", lyricsFontName) \
    F("display", "ui_font_family", uiFontName) \
    F("display", "ui_font_size", uiFontSize) \
    F("display", "lyrics_color_r", lyricsColorR) \
    F("display", "lyrics_color_g", lyricsColorG) \
    F("display", "lyrics_color_b", lyricsColorB) \
    F("display", "lyrics_shadow_r", lyricsShadowR) \
    F("display", "lyrics_shadow_g", lyricsShadowG) \
    F("display", "lyrics_shadow_b", lyricsShadowB) \
    /* toast/信息栏 */ \
    F("display", "toast_duration", toastDuration) \
    F("display", "toast_width", toastWidth) \
    F("display", "toast_disabled", toastDisabled) \
    F("display", "toast_anchor", toastAnchorValid) \
    F("display", "toast_anchor_x", toastAnchorX) \
    F("display", "toast_anchor_y", toastAnchorY) \
    F("display", "slideshow_interval", slideshowInterval) \
    F("display", "busy_indicator_extras", busyIndicatorExtras) \
    /* shadow */ \
    F("shadow", "enabled", shadowEnabled) \
    F("shadow", "blur", shadowBlur) \
    F("shadow", "opacity", shadowOpacity) \
    F("shadow", "spread", shadowSpread) \
    /* VR */ \
    F("video", "vr_fov_deg", vrFovDeg) \
    F("video", "vr_out_proj", vrOutProj) \
    /* zoom */ \
    F("zoom", "min_scale", minScale) \
    F("zoom", "speed_factor", zoomSpeedFactor) \
    F("zoom", "wheel_factor", wheelZoomFactor) \
    F("zoom", "keyboard_factor", keyboardZoomFactor) \
    F("zoom", "ctrl_speed", ctrlZoomSpeed) \
    F("zoom", "anim_duration", zoomAnimDuration) \
    /* eq */ \
    F("eq", "balance", audioBalance) \
    /* interaction */ \
    F("interaction", "click_threshold_ms", clickThresholdMs) \
    F("interaction", "drag_threshold", dragThreshold) \
    F("interaction", "long_press_hold_sec", longPressHoldSec) \
    F("interaction", "key_repeat_rate", keyRepeatRate) \
    F("interaction", "small_image_skip_ratio", smallImageSkipRatio) \
    F("interaction", "mouse_update_fps", mouseFps) \
    F("interaction", "long_press_max_duration", longPressMaxDuration) \
    F("interaction", "default_resident_mode", defaultResidentMode) \
    F("interaction", "allow_multi_instance", allowMultiInstance) \
    F("interaction", "default_wheel_mode", defaultWheelMode) \
    F("security", "allow_any_file_io", allowAnyFileIO) \
    /* wind 开关(其余 wind 字段写侧 gp, 手写区) */ \
    F("wind", "enabled", windEnabled) \
    /* 挂饰摆动 */ \
    F("ornament", "sway_amp", ornSwayAmp) \
    F("ornament", "sway_flex", ornSwayFlex) \
    F("ornament", "sway_damp", ornSwayDamp) \
    /* airwave 混合源字段(其余写侧 gp + 版本迁移, 手写区) */ \
    F("airwave", "base_force", airwaveBaseForce) \
    F("airwave", "sound_field", airwaveSoundField) \
    F("airwave", "cloth_boost", airwaveClothBoost) \
    /* cloth 右键交互(其余 cloth 字段 gp/getRanged 手写区) */ \
    F("cloth", "rmb_drag_break", sbClothRmbDragBreak) \
    F("cloth", "rmb_drag_radius", sbClothRmbDragRadius) \
    F("cloth", "rmb_drag_strength", sbClothRmbDragStrength) \
    F("cloth", "rmb_impulse", sbClothRmbImpulse) \
    F("cloth", "rmb_impulse_radius", sbClothRmbImpulseRadius) \
    /* particle */ \
    F("particle", "breeze_scale", particleBreezeScale) \
    F("particle", "airwave_scale", particleAirwaveScale) \
    F("particle", "custom_presets", particleCustomPresets) \
    F("particle", "imports", particleImports) \
    /* weather(参数 per-image; 此处全局 UI 状态) */ \
    F("weather", "panel_open", weatherPanelOpen) \
    F("weather", "custom_presets", weatherCustomPresets) \
    F("weather", "live_enabled", weatherLiveEnabled) \
    F("weather", "live_location", weatherLiveLocation) \
    F("weather", "live_period_min", weatherLivePeriodMin) \
    /* plugins 开关(循环/数组手写区) */ \
    F("plugins", "opencv_enabled", opencvPluginEnabled) \
    F("plugins", "mpv_enabled", mpvPluginEnabled) \
    F("plugins", "lua_embedded_script", luaEmbeddedScript) \
    /* capture */ \
    F("capture", "save_dir", captureSaveDir) \
    F("capture", "fullscreen", captureFullscreen) \
    F("capture", "res_preset", videoRecResPreset) \
    F("capture", "video_fps", videoRecFps) \
    F("capture", "video_quality", videoRecQuality) \
    F("capture", "video_codec", videoRecCodec) \
    F("capture", "include_ui", captureIncludeUI) \
    F("capture", "include_desktop", captureIncludeDesktop) \
    F("capture", "max_duration", videoRecMaxDuration) \
    F("capture", "audio", videoRecAudio) \
    F("capture", "audio_bitrate", videoRecAudioBitrate) \
    /* sr */ \
    F("sr", "enabled", srEnabled) \
    F("sr", "gpu_device", srGpuDevice) \
    F("sr", "trigger_zoom_fullscreen", srTriggerZoomFullscreen) \
    F("sr", "trigger_zoom_small", srTriggerZoomSmall) \
    F("sr", "idle_ms", srIdleMs) \
    F("sr", "model_path", srModelPath) \
    F("sr", "tile_size", srTileSize) \
    F("sr", "tile_overlap", srTileOverlap) \
    F("sr", "memory_pct", srMemoryPct) \
    F("sr", "scale_factor", srScaleFactor) \
    /* window(fps_mode 兼容块/installer 门控/钳制块手写区) */ \
    F("window", "always_on_top", alwaysOnTop) \
    F("window", "cursor_hide_delay", cursorHideDelay) \
    F("window", "settings_width", settingsWindowWidth) \
    F("window", "settings_height", settingsWindowHeight) \
    /* bezier */ \
    F("bezier", "control_points", bezierControlPoints) \
    F("bezier", "handle_radius", bezierHandleRadius) \
    /* rmb_draw */ \
    F("rmb_draw", "min_diameter", sbRmbDrawMinDiameter) \
    F("rmb_draw", "arc_time_max", sbRmbDrawArcTimeMax) \
    F("rmb_draw", "arc_turnback_deg", sbRmbDrawArcTurnbackDeg) \
    F("rmb_draw", "arc_sagitta_ratio", sbRmbDrawArcSagittaRatio) \
    /* association */ \
    F("association", "associate_images", associateImages) \
    F("association", "associate_videos", associateVideos) \
    F("association", "associate_music", associateMusic) \
    F("association", "auto_associate", autoAssociate) \
    F("association", "prompt_dismissed", assocPromptDismissed) \
    F("av1", "ext_prompt_dismissed", av1ExtPromptDismissed) \
    /* desktop_wallpaper */ \
    F("desktop_wallpaper", "enabled", desktopWallpaperEnabled) \
    F("desktop_wallpaper", "path", desktopWallpaperPath) \
    F("desktop_wallpaper", "mode", desktopWallpaperMode) \
    F("desktop_wallpaper", "live", desktopWallpaperLive) \
    F("desktop_wallpaper", "scale", desktopWallpaperScale) \
    F("desktop_wallpaper", "offset_x", desktopWallpaperOffsetX) \
    F("desktop_wallpaper", "offset_y", desktopWallpaperOffsetY) \
    F("desktop_wallpaper", "volume", desktopWallpaperVolume) \
    F("desktop_wallpaper", "prev_path", desktopWallpaperPrevPath) \
    F("desktop_wallpaper", "prev_style", desktopWallpaperPrevStyle) \
    F("desktop_wallpaper", "prev_tile", desktopWallpaperPrevTile) \
    F("desktop_wallpaper", "prev_backup", desktopWallpaperPrevBackup) \
    F("desktop_wallpaper", "prev_bg", desktopWallpaperPrevBg) \
    /* screenshot(读后旧值修正手写区) */ \
    F("screenshot", "enabled", screenshotEnabled) \
    F("screenshot", "hotkey_vk", screenshotHotkeyVk) \
    F("screenshot", "hotkey_mods", screenshotHotkeyMods) \
    F("screenshot", "register_global", screenshotRegisterGlobal) \
    /* theme */ \
    F("theme", "bg_r", themeBgR) \
    F("theme", "bg_g", themeBgG) \
    F("theme", "bg_b", themeBgB) \
    F("theme", "bg_a", themeBgA) \
    F("theme", "text_r", themeTextR) \
    F("theme", "text_g", themeTextG) \
    F("theme", "text_b", themeTextB) \
    F("theme", "text_a", themeTextA) \
    F("theme", "accent_r", themeAccentR) \
    F("theme", "accent_g", themeAccentG) \
    F("theme", "accent_b", themeAccentB) \
    F("theme", "accent_a", themeAccentA) \
    /* update(读后负值钳制手写区) */ \
    F("update", "remind_enabled", updateRemindEnabled) \
    F("update", "auto_enabled", updateAutoEnabled) \
    F("update", "last_check", updateLastCheckFt) \
    F("crash", "silent", crashSilent) \
    F("debug", "log_always", debugLogAlways) \
    /* llm(api_key 加密/prompt_history cap/读后迁移手写区) */ \
    F("llm", "api_url", llmApiUrl) \
    F("llm", "model", llmModel) \
    F("llm", "vision", llmVision) \
    F("llm", "reasoning", llmReasoning) \
    F("llm", "temperature", llmTemperature) \
    F("llm", "max_steps", llmMaxSteps) \
    F("llm", "max_tokens", llmMaxTokens) \
    F("llm", "work_dir", llmWorkDir) \
    F("llm", "tool_file", llmToolFile) \
    F("llm", "tool_web", llmToolWeb) \
    F("llm", "tool_cmd", llmToolCmd)

// Serialize g_config into JSON
static json configToJson() {
  // Sync runtime volume into config before serializing
  g_config.mediaVolume = v.videoVolume;

  // 持久化fcc.json时，物理参数必须使用全局默认值(s_physicsDefaults)，
  // 而非g_config的当前值(可能被per-image物理参数通过applyToConfig污染)。
  // 否则切换图片后触发settingsSave()会把per-image的值写为全局默认。
  const PhysicsParams &gp = getGlobalPhysicsDefaults();

  json j;
  // 顶层 config_version 恒写当前版本（兼容框架单一定义点；写回路径
  // settingsSaveNow 经合并循环将此键落入 s_userSettings → fcc.json）
  j["config_version"] = compat::kConfigVersion;
  // 简单字段批量写(#3112 表驱动 FCC_CFG_TABLE; 复杂语义字段见下方手写区)
#define FCC_CFG_W(cat, key, field) j[cat][key] = g_config.field;
  FCC_CFG_TABLE(FCC_CFG_W)
#undef FCC_CFG_W
  // Display 特例: 空值跳过(保持JSON干净) + mesh_divisions(读侧域校验)
  if (!g_config.cpuAffinity.empty() && g_config.cpuAffinity != "all")
    j["display"]["cpu_affinity"] = g_config.cpuAffinity;
  if (!g_config.cudaVisibleDevices.empty())
    j["display"]["cuda_visible_devices"] = g_config.cudaVisibleDevices;
  j["display"]["mesh_divisions"] = g_config.meshDivisions;
  // Equalizer gains 数组
  {
    json gainsArr = json::array();
    for (int i = 0; i < EQ_BAND_COUNT; i++) gainsArr.push_back(g_config.eqGains[i]);
    j["eq"]["gains"] = gainsArr;
  }
  // Physics - softbody
  // 注意: PhysicsParams管理的字段使用gp(全局默认值), 非PhysicsParams字段使用g_config
  // 效果开关(sbEnabled/clothEnabled/airwaveEnabled)也是PhysicsParams管理字段
  // (#10838: 本图swActive覆盖会写入g_config运行时值, 持久化必须用gp防污染)
  j["softbody"]["enabled"] = gp.swSb;
  j["softbody"]["gravity"] = gp.sbGravity;
  j["softbody"]["physics_fps"] = g_config.physicsFps;
  j["softbody"]["scale"] = gp.sbScale;
  j["softbody"]["mass"] = gp.sbMass;
  j["softbody"]["min_mass"] = g_config.sbMinMass;
  j["softbody"]["mesh_divisions"] = gp.sbMeshDivisions;
  j["softbody"]["iterations"] = gp.sbIterations;
  j["softbody"]["damping"] = gp.sbDamping;
  j["softbody"]["stiffness"] = gp.sbStiffness;
  j["softbody"]["spring_k"] = gp.sbSpringK;
  j["softbody"]["dome_height"] = gp.sbDomeHeight;
  j["softbody"]["collision_iterations"] = gp.sbCollisionIterations;
  j["softbody"]["initial_impulse"] = gp.sbInitialImpulse;
  j["softbody"]["poke_strength"] = gp.sbPokeStrength;
  j["softbody"]["drag_influence"] = gp.sbDragInfluence;
  j["softbody"]["nesting_mass_mult"] = gp.sbNestingMassMult;
  j["softbody"]["max_stretch"] = gp.sbMaxStretch;
  j["softbody"]["rmb_impulse"] = g_config.sbRmbImpulse;
  j["softbody"]["rmb_impulse_radius"] = g_config.sbRmbImpulseRadius;
  j["softbody"]["rmb_drag_break"] = g_config.sbRmbDragBreak;
  j["softbody"]["rmb_drag_radius"] = g_config.sbRmbDragRadius;
  j["softbody"]["rmb_drag_strength"] = g_config.sbRmbDragStrength;
  // (#16994) rmb_hold_duration 已并入 interaction.long_press_hold_sec 统一长按判定阈值
  // Physics - cloth
  j["cloth"]["enabled"] = gp.swCloth;
  j["cloth"]["mesh_divisions"] = gp.sbClothMeshDivisions;
  j["cloth"]["mass"] = gp.sbClothMass;
  j["cloth"]["damping"] = gp.sbClothDamping;
  j["cloth"]["stiffness"] = gp.sbClothStiffness;
  j["cloth"]["spring_k"] = gp.sbClothSpringK;
  j["cloth"]["drag_influence"] = gp.sbClothDragInfluence;
  j["cloth"]["initial_impulse"] = gp.sbClothInitialImpulse;
  j["cloth"]["max_stretch"] = gp.sbClothMaxStretch;
  // cloth 右键交互 5 键在表区
  // Wind (开关在表区; 参数 PhysicsParams 管理字段用gp)
  //   v1: 出厂预设变更 (恒定风0.6→1.5 / 间歇风0.2→0.5, #3027) — v0 json 中恰为
  //   旧默认(用户未调优)的值在加载时升级到新默认, 真实调优值保留
  j["wind"]["version"] = 1;
  j["wind"]["interval_min"] = gp.windIntervalMin;
  j["wind"]["interval_max"] = gp.windIntervalMax;
  j["wind"]["force_min"] = gp.windForceMin;
  j["wind"]["force_max"] = gp.windForceMax;
  j["wind"]["duration"] = gp.windDuration;
  j["wind"]["direction"] = gp.windDirection;
  j["wind"]["wavelength"] = gp.windWavelength;
  j["wind"]["frequency"] = gp.windFrequency;
  j["wind"]["constant"] = gp.windConstant;
  j["wind"]["strength"] = gp.windStrength;
  j["wind"]["turbulence"] = gp.windTurbulence;
  // 树林/草地随风摆动 (识别形态学参数+摆动物理参数, 无UI; 读侧版本门控)
  //   v3: 最大摆幅x2 预设 (cap_tree 0.008/tree_bend_amp 1.10/
  //   grass_bend_amp 12.0); v2及更旧json值作废, config.h 新默认生效
  j["sway"]["version"] = 3;
  j["sway"]["cap_tree"] = g_config.swayCapTree;
  j["sway"]["grass_amp_mult"] = g_config.swayGrassAmpMult;
  j["sway"]["grass_freq_min"] = g_config.swayGrassFreqMin;
  j["sway"]["grass_freq_max"] = g_config.swayGrassFreqMax;
  j["sway"]["grass_freq_wind_lo"] = g_config.swayGrassFreqWindLo;
  j["sway"]["grass_freq_wind_hi"] = g_config.swayGrassFreqWindHi;
  j["sway"]["tree_freq_short"] = g_config.swayTreeFreqShort;
  j["sway"]["tree_freq_tall"] = g_config.swayTreeFreqTall;
  j["sway"]["tree_freq_height_ref"] = g_config.swayTreeFreqHeightRef;
  j["sway"]["grass_bend_v_len"] = g_config.swayGrassBendVLen;
  j["sway"]["grass_bend_v_amp"] = g_config.swayGrassBendVAmp;
  j["sway"]["grass_wave_h_len"] = g_config.swayGrassWaveHLen;
  j["sway"]["grass_stretch_amp"] = g_config.swayGrassStretchAmp;
  j["sway"]["grass_wave_wind_gain"] = g_config.swayGrassWaveWindGain;
  j["sway"]["grass_wave_h_time_mul"] = g_config.swayGrassWaveHTimeMul;
  j["sway"]["grass_bend_v_time_mul"] = g_config.swayGrassBendVTimeMul;
  j["sway"]["grass_drive_gain"] = g_config.swayGrassDriveGain;
  j["sway"]["tree_bend_amp"] = g_config.swayTreeBendAmp;
  j["sway"]["grass_bend_amp"] = g_config.swayGrassBendAmp;
  j["sway"]["recog_min_depth"] = g_config.recogMinDepth;
  j["sway"]["recog_blade_max_w"] = g_config.recogBladeMaxW;
  j["sway"]["recog_blade_min_depth"] = g_config.recogBladeMinDepth;
  j["sway"]["recog_ell_crown_v"] = g_config.recogEllCrownV;
  j["sway"]["recog_root_skew_max"] = g_config.recogRootSkewMax;
  j["sway"]["recog_trunk_top_ratio"] = g_config.recogTrunkTopRatio;
  // AirWave (开关/混合源字段在表区; 其余 PhysicsParams 管理字段用gp)
  j["airwave"]["version"] = 3;  // v3: 删除climax_mult, 新增base_force
  j["airwave"]["enabled"] = gp.swAirwave;
  j["airwave"]["volume"] = gp.airwaveVolume;
  j["airwave"]["duration"] = gp.airwaveDuration;
  j["airwave"]["wavelength"] = gp.airwaveWavelength;
  j["airwave"]["frequency"] = gp.airwaveFrequency;
  j["airwave"]["beat_mult"] = gp.airwaveBeatMult;
  j["airwave"]["bass_mult"] = gp.airwaveBassMult;
  j["airwave"]["idle_mult"] = gp.airwaveIdleMult;
  j["airwave"]["direction"] = gp.airwaveDirection;
  j["airwave"]["aero_direction"] = gp.airwaveAeroDirection;
  // Generic plugin switches (key=DLL filename, value=enabled)
  for (auto& [k, v] : g_config.pluginSwitches)
      j["plugins"]["switches"][k] = v;
  // 用户添加的本地插件目录(#9320)
  j["plugins"]["localDirs"] = g_config.localPluginDirs;
  // Extension package switches (key=package dir name, value=enabled)
  for (auto& [k, v] : g_config.extensionSwitches)
      j["extensions"]["switches"][k] = v;
  // 用户添加的本地扩展目录(#9320)
  j["extensions"]["localDirs"] = g_config.localExtensionDirs;
  // video_scale(读侧 getRanged 域校验, 不入表)
  j["capture"]["video_scale"] = g_config.videoRecScale;
  // (#2665) 硬件直通开关(右键菜单·视频控制最后一项)
  j["media"]["hw_direct"] = g_config.hwDirect;
  j["window"]["fps_mode"] = g_config.fpsMode;
  j["window"]["custom_fps_cap"] = g_config.customFpsCap;
  if (!selfinst::g_installerMode) {
    // (#2354) 安装器会话(exeDir=%TEMP%\fcc_setup_run)不持久化运行期特效
    // 档与弱机锁 — aq安装期收敛值会把%TEMP%遗留fcc.json冻成任意档(实测
    // xin遗留fx=1), 下次安装继承→iGPU门控不命中→DComp全特效慢启动。
    // 档位持久化唯一权威=安装收尾writeDefaultFxQuality(目标目录)。
    j["window"]["fx_quality"] = g_config.fxQuality; // 特效级别(#3443 固定高, 保留兼容)
    j["window"]["fx_hw_insufficient"] = g_config.fxHwInsufficient; // 硬件性能不足锁(#2344)
    j["window"]["dynamic_mode"] = g_config.dynamicMode; // 动态模式(#3443 0静态/1节能/2动态)
  }
  j["window"]["anti_alias_level"] = g_config.antiAliasLevel; // 抗锯齿级别(FXAA)
  // #9656: 巨key防御(实测329MB曾致每次保存序列化21s冻结) — 加密后>64KB
  // 视为异常, 落盘空值(key本就是垃圾, 弃置防膨胀)
  {
    std::string keyEnc = encryptLlmApiKey(g_config.llmApiKey);
    if (keyEnc.size() > 64 * 1024) {
      dbgPrint("[设置] llm api_key异常(%zu字节)不落盘(防fcc.json膨胀)\n",
               keyEnc.size());
      keyEnc.clear();
    }
    j["llm"]["api_key"] = keyEnc;
  }
  // 提示词历史(最新在前; cap64/单条4KB防膨胀)
  {
    json arr = json::array();
    for (size_t i = 0; i < g_config.llmPromptHistory.size() && i < 64; i++)
      arr.push_back(g_config.llmPromptHistory[i].substr(0, 4096));
    j["llm"]["prompt_history"] = std::move(arr);
  }
  return j;
}

// Deserialize g_config from JSON (safe, with defaults)
static void jsonToConfig(const json &j) {
  if (!j.is_object())
    return;
  auto get = [&](const char *cat, const char *key, auto def) {
    try {
      if (j.contains(cat) && j[cat].contains(key))
        return j[cat][key].get<std::decay_t<decltype(def)>>();
    } catch (...) { LOGW("[设置] %s.%s类型不符→回退默认\n", cat, key);
    }
    return def;
  };
  // #2190 防呆读: 值域外(NaN/denormal 垃圾/越界)回退默认 — 免疫 fcc.json
  // 位模式污染(int↔float 错位写坏内存后忠实序列化出 1.26e-43 类垃圾,
  // 曾致 sbScale≈0→布料约束=0→active=false→图片完全不显示)。
  bool saneFallback = false;
  auto getRanged = [&](const char *cat, const char *key, auto def,
                       double lo, double hi) {
    auto v = get(cat, key, def);
    if ((double)v >= lo && (double)v <= hi) return v; // NaN 不满足比较
    saneFallback = true;
    dbgPrint("[设置] 配置域校验: %s.%s=%g 越界[%g,%g], 回退 %g\n",
             cat, key, (double)v, lo, hi, (double)def);
    return def;
  };
  // 简单字段批量读(#3112 表驱动 FCC_CFG_TABLE; 缺键回退当前值;
  // 域校验/版本迁移/后钳制/循环容器见下方手写区)
#define FCC_CFG_R(cat, key, field) \
  g_config.field = get(cat, key, g_config.field);
  FCC_CFG_TABLE(FCC_CFG_R)
#undef FCC_CFG_R
  // Display 特例(写侧空值跳过键)
  g_config.cpuAffinity = get("display", "cpu_affinity", g_config.cpuAffinity);
  g_config.cudaVisibleDevices = get("display", "cuda_visible_devices", g_config.cudaVisibleDevices);
  g_config.meshDivisions = getRanged(
      "display", "mesh_divisions", g_config.meshDivisions, 16, 2048);
  // Equalizer gains 数组
  if (j.contains("eq") && j["eq"].contains("gains") && j["eq"]["gains"].is_array()) {
    auto& ga = j["eq"]["gains"];
    for (int i = 0; i < EQ_BAND_COUNT && i < (int)ga.size(); i++)
      g_config.eqGains[i] = ga[i].get<float>();
  }
  // VR 重投影输出FOV (合理区间钳制防脏数据)
  g_config.vrFovDeg = std::min(150.0f, std::max(60.0f, g_config.vrFovDeg));
  if (g_config.vrOutProj < 0 || g_config.vrOutProj > 1) g_config.vrOutProj = 1;
  // (#2868) toast 锚点越界值丢弃防窗口缩小后锚点永久跑出屏外(渲染侧
  // 仍按屏幕钳制, 此处仅剔除明显坏值)
  if (g_config.toastAnchorX < -8192 || g_config.toastAnchorX > 8192 ||
      g_config.toastAnchorY < -8192 || g_config.toastAnchorY > 8192)
    g_config.toastAnchorValid = false;
  // toast 宽度防呆钳制80~800 #2829
  if (g_config.toastWidth < 80) g_config.toastWidth = 80;
  if (g_config.toastWidth > 800) g_config.toastWidth = 800;
  // 幻灯片切图间隔防呆钳制1~60(秒)
  if (g_config.slideshowInterval < 1.0f) g_config.slideshowInterval = 1.0f;
  if (g_config.slideshowInterval > 60.0f) g_config.slideshowInterval = 60.0f;
  // 鼠标更新频率(与物理帧率无关)钳制[30,240]防异常值
  if (g_config.mouseFps < 30) g_config.mouseFps = 30;
  if (g_config.mouseFps > 240) g_config.mouseFps = 240;
  // Physics (#2190 域校验: 垃圾值回退默认, 保物理链/图片显示可用)
  g_config.sbEnabled = get("softbody", "enabled", g_config.sbEnabled);
  g_config.sbGravity =
      getRanged("softbody", "gravity", g_config.sbGravity, 0.1, 100.0);
  g_config.physicsFps =
      getRanged("softbody", "physics_fps", g_config.physicsFps, 30, 240);
  g_config.sbScale =
      getRanged("softbody", "scale", g_config.sbScale, 0.01, 10.0);
  g_config.sbMass =
      getRanged("softbody", "mass", g_config.sbMass, 0.01, 1e6);
  g_config.sbMinMass =
      getRanged("softbody", "min_mass", g_config.sbMinMass, 1e-5, 100.0);
  g_config.sbMeshDivisions =
      getRanged("softbody", "mesh_divisions", g_config.sbMeshDivisions, 16, 1024);
  g_config.sbIterations =
      getRanged("softbody", "iterations", g_config.sbIterations, 1, 4096);
  g_config.sbDamping =
      getRanged("softbody", "damping", g_config.sbDamping, 0.0, 2000.0);
  g_config.sbStiffness =
      getRanged("softbody", "stiffness", g_config.sbStiffness, 0.0, 1.0);
  g_config.sbSpringK =
      getRanged("softbody", "spring_k", g_config.sbSpringK, 0.0, 10000.0);
  g_config.sbDomeHeight =
      getRanged("softbody", "dome_height", g_config.sbDomeHeight, 0.0, 100.0);
  g_config.sbCollisionIterations =
      getRanged("softbody", "collision_iterations",
                g_config.sbCollisionIterations, 0, 64);
  g_config.sbInitialImpulse =
      getRanged("softbody", "initial_impulse", g_config.sbInitialImpulse, 0.0, 1000.0);
  g_config.sbPokeStrength =
      getRanged("softbody", "poke_strength", g_config.sbPokeStrength, 0.0, 1e5);
  g_config.sbDragInfluence =
      getRanged("softbody", "drag_influence", g_config.sbDragInfluence, 0.0, 100.0);
  g_config.sbNestingMassMult =
      getRanged("softbody", "nesting_mass_mult", g_config.sbNestingMassMult, 0.0, 100.0);
  g_config.sbMaxStretch =
      getRanged("softbody", "max_stretch", g_config.sbMaxStretch, 0.001, 4.0);
  g_config.sbRmbImpulse =
      getRanged("softbody", "rmb_impulse", g_config.sbRmbImpulse, 0.0, 1e4);
  g_config.sbRmbImpulseRadius =
      getRanged("softbody", "rmb_impulse_radius", g_config.sbRmbImpulseRadius, 1e-4, 10.0);
  g_config.sbRmbDragBreak =
      getRanged("softbody", "rmb_drag_break", g_config.sbRmbDragBreak, 1e-4, 1.0);
  g_config.sbRmbDragRadius =
      getRanged("softbody", "rmb_drag_radius", g_config.sbRmbDragRadius, 1e-4, 10.0);
  g_config.sbRmbDragStrength =
      getRanged("softbody", "rmb_drag_strength", g_config.sbRmbDragStrength, 0.0, 100.0);
  // (#16994) 长按判定阈值迁移: softbody.rmb_hold_duration(右键长按时长)与
  // interaction.key_hold_delay(键盘长按延迟)统一为 interaction.long_press_hold_sec;
  // 新键缺省时优先旧右键长按时长, 其次旧键盘延迟(均钳域)
  if (!(j.contains("interaction") &&
        j["interaction"].contains("long_press_hold_sec"))) {
    if (j.contains("softbody") && j["softbody"].contains("rmb_hold_duration"))
      g_config.longPressHoldSec =
          getRanged("softbody", "rmb_hold_duration",
                    g_config.longPressHoldSec, 0.05, 10.0);
    else if (j.contains("interaction") &&
             j["interaction"].contains("key_hold_delay"))
      g_config.longPressHoldSec =
          getRanged("interaction", "key_hold_delay",
                    g_config.longPressHoldSec, 0.05, 10.0);
  }
  // Cloth (#2190: mesh_divisions 下限16 — <4 时 rebuildFullMesh 静默早退
  // active=false, 主图布料死亡且无日志, 是"图片完全不显示"直接根因之一)
  g_config.clothEnabled = get("cloth", "enabled", g_config.clothEnabled);
  g_config.sbClothMeshDivisions =
      getRanged("cloth", "mesh_divisions", g_config.sbClothMeshDivisions, 16, 512);
  g_config.sbClothMass =
      getRanged("cloth", "mass", g_config.sbClothMass, 0.01, 1e6);
  g_config.sbClothDamping =
      getRanged("cloth", "damping", g_config.sbClothDamping, 0.0, 1000.0);
  g_config.sbClothStiffness =
      getRanged("cloth", "stiffness", g_config.sbClothStiffness, 0.0, 100.0);
  g_config.sbClothSpringK =
      getRanged("cloth", "spring_k", g_config.sbClothSpringK, 0.0, 1e5);
  g_config.sbClothDragInfluence =
      getRanged("cloth", "drag_influence", g_config.sbClothDragInfluence, 0.0, 100.0);
  g_config.sbClothInitialImpulse =
      getRanged("cloth", "initial_impulse", g_config.sbClothInitialImpulse, 0.0, 1000.0);
  g_config.sbClothMaxStretch =
      getRanged("cloth", "max_stretch", g_config.sbClothMaxStretch, 0.001, 4.0);
  // Wind (开关在表区; 参数字段写侧 gp)
  g_config.windIntervalMin =
      get("wind", "interval_min", g_config.windIntervalMin);
  g_config.windIntervalMax =
      get("wind", "interval_max", g_config.windIntervalMax);
  g_config.windForceMin = get("wind", "force_min", g_config.windForceMin);
  g_config.windForceMax = get("wind", "force_max", g_config.windForceMax);
  g_config.windDuration = get("wind", "duration", g_config.windDuration);
  // 直接读角度0~360°(0=上,顺时针), -1=随机
  g_config.windDirection = get("wind", "direction", g_config.windDirection);
  g_config.windWavelength = get("wind", "wavelength", g_config.windWavelength);
  g_config.windFrequency = get("wind", "frequency", g_config.windFrequency);
  g_config.windConstant = get("wind", "constant", g_config.windConstant);
  g_config.windStrength = get("wind", "strength", g_config.windStrength);
  g_config.windTurbulence =
      get("wind", "turbulence", g_config.windTurbulence);
  // wind v0→v1 预设升级 (#3027): 旧档 json 写死的出厂值(恒定风0.6/间歇风0.2)
  // 会遮蔽 config.h 新默认(1.5/0.5) — 恰好等于旧默认(用户未调优)时升级到新默认，
  // 真实调优值保留；升级后保存即带 version=1，不再重复升级。
  if (get("wind", "version", 0) < 1) {
    if (g_config.windConstant == FccConfig::kWindConstantLegacyDefault)
      g_config.windConstant = FccConfig::kWindConstantDefault;
    if (g_config.windStrength == FccConfig::kWindStrengthLegacyDefault)
      g_config.windStrength = FccConfig::kWindStrengthDefault;
  }
  // 树林/草地随风摆动 — sway 版本迁移:
  //   v0/v1 = recog* 旧格语义 (mask 格, minDepth=4 等) — 与 v13 的 UV 语义
  //   完全不同, 旧值必须全部忽略 (否则 minDepth=4.0 UV 毒杀全部凸起)
  //   v2 = UV 语义
  //   v3 = 摆幅/频率预设重置 + 键分组门控:
  //     a) v3门控 = 幅度/频率物理键 (cap/bendAmp/freq) — config.h 为唯一
  //        预设源(v2 json 旧幅度值会遮蔽 config.h 新默认) → v2 值作废
  //     b) v2门控 = 识别/fbtest 键 — UV 语义 (v2 起) 未再变, 用户调优
  //        值跨版本保留; v1 时代的 recog_min_depth=4.0 等(mask格语义)
  //        绝不允许因版本晋级被加载 (否则 4.0UV 毒杀全部凸起 → 实体=0)
  //        → 识别键永远只在 >=2 加载
  if (get("sway", "version", 0) >= 3) {
    g_config.swayCapTree = get("sway", "cap_tree", g_config.swayCapTree);
    g_config.swayGrassAmpMult = get("sway", "grass_amp_mult", g_config.swayGrassAmpMult);
    g_config.swayGrassFreqMin = get("sway", "grass_freq_min", g_config.swayGrassFreqMin);
    g_config.swayGrassFreqMax = get("sway", "grass_freq_max", g_config.swayGrassFreqMax);
    g_config.swayGrassFreqWindLo = get("sway", "grass_freq_wind_lo", g_config.swayGrassFreqWindLo);
    g_config.swayGrassFreqWindHi = get("sway", "grass_freq_wind_hi", g_config.swayGrassFreqWindHi);
    g_config.swayTreeFreqShort = get("sway", "tree_freq_short", g_config.swayTreeFreqShort);
    g_config.swayTreeFreqTall = get("sway", "tree_freq_tall", g_config.swayTreeFreqTall);
    g_config.swayTreeFreqHeightRef = get("sway", "tree_freq_height_ref", g_config.swayTreeFreqHeightRef);
    g_config.swayGrassBendVLen = get("sway", "grass_bend_v_len", g_config.swayGrassBendVLen);
    g_config.swayGrassBendVAmp = get("sway", "grass_bend_v_amp", g_config.swayGrassBendVAmp);
    g_config.swayGrassWaveHLen = get("sway", "grass_wave_h_len", g_config.swayGrassWaveHLen);
    g_config.swayGrassStretchAmp = get("sway", "grass_stretch_amp", g_config.swayGrassStretchAmp);
    g_config.swayGrassWaveWindGain = get("sway", "grass_wave_wind_gain", g_config.swayGrassWaveWindGain);
    g_config.swayGrassWaveHTimeMul = get("sway", "grass_wave_h_time_mul", g_config.swayGrassWaveHTimeMul);
    g_config.swayGrassBendVTimeMul = get("sway", "grass_bend_v_time_mul", g_config.swayGrassBendVTimeMul);
    g_config.swayGrassDriveGain = get("sway", "grass_drive_gain", g_config.swayGrassDriveGain);
    g_config.swayTreeBendAmp = get("sway", "tree_bend_amp", g_config.swayTreeBendAmp);
    g_config.swayGrassBendAmp = get("sway", "grass_bend_amp", g_config.swayGrassBendAmp);
  }
  if (get("sway", "version", 0) >= 2) {
    g_config.recogMinDepth = get("sway", "recog_min_depth", g_config.recogMinDepth);
    g_config.recogBladeMaxW = get("sway", "recog_blade_max_w", g_config.recogBladeMaxW);
    g_config.recogBladeMinDepth = get("sway", "recog_blade_min_depth", g_config.recogBladeMinDepth);
    g_config.recogEllCrownV = get("sway", "recog_ell_crown_v", g_config.recogEllCrownV);
    g_config.recogRootSkewMax = get("sway", "recog_root_skew_max", g_config.recogRootSkewMax);
    g_config.recogTrunkTopRatio = get("sway", "recog_trunk_top_ratio", g_config.recogTrunkTopRatio);
  }
  // AirWave — 版本迁移: v1(旧默认值)→v2(新默认值)→v3
  {
      int awVer = get("airwave", "version", 0);
      // 先从JSON加载所有值（用户自定义值保留）
      g_config.airwaveVolume = get("airwave", "volume", g_config.airwaveVolume);
      g_config.airwaveBeatMult = get("airwave", "beat_mult", g_config.airwaveBeatMult);
      g_config.airwaveBassMult = get("airwave", "bass_mult", g_config.airwaveBassMult);
      // v1→v2: 恰好等于旧默认值的, 替换为新默认值
      if (awVer < 2) {
          if (g_config.airwaveVolume == 0.2f)   g_config.airwaveVolume = 1.0f;
          if (g_config.airwaveBeatMult == 10.0f) g_config.airwaveBeatMult = 20.0f;
          if (g_config.airwaveIdleMult == 2.0f)   g_config.airwaveIdleMult = 1.0f;
      }
      // v3: bass_mult旧默认500→新默认100, duration旧默认0.5→新默认0.16
      if (awVer < 3) {
          if (g_config.airwaveBassMult == 500.0f) g_config.airwaveBassMult = 100.0f;
          if (g_config.airwaveDuration == 0.5f)   g_config.airwaveDuration = 0.16f;
      }
  }
  g_config.airwaveEnabled = get("airwave", "enabled", g_config.airwaveEnabled);
  g_config.airwaveDuration = get("airwave", "duration", g_config.airwaveDuration);
  g_config.airwaveWavelength = get("airwave", "wavelength", g_config.airwaveWavelength);
  g_config.airwaveFrequency = get("airwave", "frequency", g_config.airwaveFrequency);
  g_config.airwaveIdleMult = get("airwave", "idle_mult", g_config.airwaveIdleMult);
  // 直接读角度0~360°(0=上,顺时针), -1=随机
  g_config.airwaveDirection = get("airwave", "direction", g_config.airwaveDirection);
  g_config.airwaveAeroDirection = get("airwave", "aero_direction", g_config.airwaveAeroDirection);
  // weather 面板: #9661 启动默认隐藏 (持久化保存的是会话内状态, 重启不再自动弹出)
  g_config.weatherPanelOpen = false;
  // 实时天气 (#2133): 周期钳制 1~720 分钟
  if (g_config.weatherLivePeriodMin < 1.0f) g_config.weatherLivePeriodMin = 1.0f;
  if (g_config.weatherLivePeriodMin > 720.0f) g_config.weatherLivePeriodMin = 720.0f;

  // Generic plugin switches
  if (j.contains("plugins") && j["plugins"].contains("switches")) {
      for (auto& [k, v] : j["plugins"]["switches"].items())
          if (v.is_boolean())  // 键=dll名(可含'.'); 损坏/错拆形态静默跳过
              g_config.pluginSwitches[k] = v.get<bool>();
  }
   // 本地目录路径规范化(#9355追记): 连续分隔符折叠为单个'\', 去尾分隔符 —
   // 修复历史/外部写入的字面 "D:\\x" 双反斜杠(显示成\\, 且与装卸比较键不一致);
   // UNC 前缀(\\\\server\\share)保留; 尾分隔符会使 filename() 取空包名
   auto normLocalDir = [](const std::string& s) {
     std::string r;
     size_t i = 0;
     if (s.size() >= 2 && (s[0] == '\\' || s[0] == '/') &&
         (s[1] == '\\' || s[1] == '/')) {
       r = "\\\\";  // UNC 前缀
       i = 2;
     }
     for (; i < s.size(); i++) {
       char c = s[i];
       if (c == '\\' || c == '/') {
         if (r.empty() || r.back() != '\\') r += '\\';
       } else {
         r += c;
       }
     }
     while (r.size() > 3 && r.back() == '\\') r.pop_back();  // 保 "D:\"
     return r;
   };
   if (j.contains("plugins") && j["plugins"].contains("localDirs") &&
       j["plugins"]["localDirs"].is_array()) {
       g_config.localPluginDirs.clear();
       for (auto& v : j["plugins"]["localDirs"])
           if (v.is_string() && !v.get<std::string>().empty())
               g_config.localPluginDirs.push_back(
                   normLocalDir(v.get<std::string>()));
   }
  // Extension package switches
  if (j.contains("extensions") && j["extensions"].contains("switches")) {
      for (auto& [k, v] : j["extensions"]["switches"].items())
          if (v.is_boolean())  // 键=包名/lua脚本名(可含'.'); 损坏形态静默跳过
              g_config.extensionSwitches[k] = v.get<bool>();
  }
   if (j.contains("extensions") && j["extensions"].contains("localDirs") &&
       j["extensions"]["localDirs"].is_array()) {
       g_config.localExtensionDirs.clear();
       for (auto& v : j["extensions"]["localDirs"])
           if (v.is_string() && !v.get<std::string>().empty())
               g_config.localExtensionDirs.push_back(
                   normLocalDir(v.get<std::string>()));
    }
    // 截屏录屏(#2304/#10879: 仅PNG, image_format废弃不读; 简单键在表区)
    g_config.videoRecScale =
        getRanged("capture", "video_scale", g_config.videoRecScale, 0.1, 2.0);
   // (#2665风主令) 硬件直通: json无此键时按硬件判据定默认(低性能硬件=集显级/无卡
   // 默认直通), 有键则尊重用户选择; 判定结果下发插件(video_player initBegin决策源)
   {
     if (j.contains("media") && j["media"].contains("hw_direct"))
       g_config.hwDirect = j["media"]["hw_direct"].get<bool>();
     else
       g_config.hwDirect = dx11LowEndGpu();
     media::setDirectDefault(g_config.hwDirect);
   }
    // fps_mode 统一管理 vsync/maxFps，向后兼容旧 vsync/show_fps/max_fps 字段
    {
        // 优先读取新字段 fps_mode — 从参数 j 读(env_set 传入的是单键 patch,
        // 旧代码读 s_userSettings = 加载时快照 → 热改 config.window.fps_mode
        // 被静默忽略, applyFpsMode(0) 反把 vsync 打开 = fps 恒锁 60)
        bool hasFpsMode = false;
        if (j.contains("window") && j["window"].contains("fps_mode")) {
            g_config.fpsMode = j["window"]["fps_mode"].get<int>();
            hasFpsMode = true;
        }
        if (!hasFpsMode && s_userSettings.contains("window") &&
            s_userSettings["window"].contains("fps_mode")) {
            // 启动全量加载路径: j 未含 fps_mode 时回落已加载快照
            g_config.fpsMode = s_userSettings["window"]["fps_mode"].get<int>();
            hasFpsMode = true;
        }
        // 向后兼容：旧版没有 fps_mode 但有 vsync/max_fps
        if (!hasFpsMode) {
            bool oldVsync = get("window", "vsync", g_config.vsync);
            int oldMaxFps = get("window", "max_fps", g_config.maxFps);
            // 旧版 show_fps=false → fpsMode=默认（不改，保留默认值）
            // 推断 fpsMode
            if (oldVsync) {
                g_config.fpsMode = 0; // vsync
            } else if (oldMaxFps >= 200) {
                g_config.fpsMode = 2; // unlimited (旧哨兵200)
            } else {
                g_config.fpsMode = 1; // limit (旧 maxFps 迁移为自定义上限)
                g_config.customFpsCap = std::clamp(oldMaxFps, 10, 300);
            }
        }
        // custom_fps_cap: j 优先(env_set 单键 patch), 回落已加载快照, 再默认120
        {
            bool hasCap = false;
            if (j.contains("window") && j["window"].contains("custom_fps_cap")) {
                int c = j["window"]["custom_fps_cap"].get<int>();
                g_config.customFpsCap = std::clamp(c, 10, 300);
                hasCap = true;
            }
            if (!hasCap && s_userSettings.contains("window") &&
                s_userSettings["window"].contains("custom_fps_cap")) {
                int c = s_userSettings["window"]["custom_fps_cap"].get<int>();
                g_config.customFpsCap = std::clamp(c, 10, 300);
            }
        }
        // 根据 fpsMode 派生 vsync 和 maxFps
        applyFpsMode(g_config.fpsMode);
   }
    // 特效级别 (0=无 1=低 2=中 3=高 4=自动, 默认自动; installer门控条件键留手写区,
    // 越界回退4) — #3442: 此前漏读取行(fx_quality不在FCC_CFG_TABLE, 手写区只越界检查),
    // 启动恒默认4/Auto致持久化失效(切档重启丢档/强开特效仍无特效)
    {
        g_config.fxQuality = get("window", "fx_quality", g_config.fxQuality);
        if (g_config.fxQuality < 0 || g_config.fxQuality > 4) g_config.fxQuality = 4;
    }
    // 动态模式 (#3443: 0=静态 1=节能 2=动态, 默认动态; 越界回退动态) —
    // 特效级别固定高后接管原设置位; 安装收尾按实测帧率写默认档(目标目录)。
    {
        g_config.dynamicMode = get("window", "dynamic_mode", g_config.dynamicMode);
        if (g_config.dynamicMode < 0 || g_config.dynamicMode > 2) g_config.dynamicMode = 2;
    }
    // 抗锯齿级别 (0=关 1=标准 2=高 3=超高, 默认0=关; 越界回退0) — #3442: 同漏读取行
    {
        g_config.antiAliasLevel =
            get("window", "anti_alias_level", g_config.antiAliasLevel);
        if (g_config.antiAliasLevel < 0 || g_config.antiAliasLevel > 3)
            g_config.antiAliasLevel = 0;
    }
    // 硬件性能不足锁(#2344): 安装程序写入, 运行期只读
    g_config.fxHwInsufficient =
        get("window", "fx_hw_insufficient", g_config.fxHwInsufficient);
     // (#2425) 旧版"非NVIDIA一刀切"误锁自愈 — 锁=true 只由旧安装器默认
     // 路径产生(用户运行期主动切"特效:无"不写锁, 见 settingsSave/信息栏
     // 切换路径), 新版已移除该一刀切; 存量锁全部为旧误锁: 解锁+无档恢复
     // 低档(2D水波/天空轻特效可跑; FL<11 老卡运行期快速渲染模式仍旁路,
     // 无实质伤害)。不落盘 — 用户下次保存设置时自然持久化, 每次启动幂等。
     // (#2678/#2706风主令) 特效默认关闭门槛内(不超过 Intel HD Graphics 520/无卡)
     // 不自愈 — 该类机器落盘 fx=0+锁是真实硬件判定(非误锁), 自愈会把它拉回
     // "低"跑特效卡死。门槛外(UHD620级及更强)存量锁全部为旧误锁 → 解锁。
     if (!selfinst::g_installerMode && g_config.fxHwInsufficient
         && !dx11FxLowEndGpu()
     ) {
         g_config.fxHwInsufficient = false;
         if (g_config.fxQuality == 0) g_config.fxQuality = 1;
     }
     if (selfinst::g_installerMode) {
         // (#2354) 安装器会话无视%TEMP%\fcc_setup_run遗留fx键(每次按机器
         // 实况全新起步+向导确认+安装收尾写目标目录)。
         // (#2425) 起步档统一 Auto: 旧版"非NVIDIA→fx=无起步"一刀切误锁
         // Intel/AMD/VM 全部机器("水面线框 2D水波 无显示"根因) — 安装器
         // aq 本就从低档试探向上收敛(installerMode 起步Low), 收敛值由
         // 安装收尾 writeDefaultFxQuality 落盘: 真卡=实测档, VM=低档
         // (2D水波/天空轻特效可跑, 重特效快速渲染模式旁路), NVIDIA 行为
         // 零变化。真性能不足(tick 实测降档到无)仍走向导确认框。
         // 见settingsSave侧注释
         g_config.fxQuality = 4;
         g_config.fxHwInsufficient = false;
     }
   // 兼容修正: 旧配置可能存有错误MOD值0x06(=Ctrl+Shift, 默认应为Ctrl+Alt),
   // 检测到旧错误值自动修正。(表已读 hotkey_vk/hotkey_mods)
   if (g_config.screenshotHotkeyMods == 0x06 && g_config.screenshotHotkeyVk == 0x58) {
     g_config.screenshotHotkeyMods = 0x03; // MOD_ALT(0x01) | MOD_CONTROL(0x02) = Ctrl+Alt
     dbgPrint("[设置] 截屏热键修正: 旧值0x06(Ctrl+Shift) → 新值0x03(Ctrl+Alt)\n");
   }
   // update.last_check 负值钳制(表已读)
   if (g_config.updateLastCheckFt < 0) g_config.updateLastCheckFt = 0;
   // #9656: 读侧防御 — 巨key密文(实测329MB)不解密直接弃置(解析/解密/驻留三重浪费)
   {
     std::string keyEnc = get("llm", "api_key", std::string());
     if (keyEnc.size() > 64 * 1024) {
       dbgPrint("[设置] llm api_key密文异常(%zu字节)已弃置\n", keyEnc.size());
       g_config.llmApiKey.clear();
     } else if (!keyEnc.empty()) {
       g_config.llmApiKey = decryptLlmApiKey(keyEnc);
     }
   }
   // llm.max_steps 迁移旧默认/旧clamp存量值(16/64)→不设限(表已读)
   if (g_config.llmMaxSteps < 1000)
     g_config.llmMaxSteps = 99999999;
   // 缺key保留现值(部分应用语义, 同get默认值); 存在则整体替换
   if (j.contains("llm") && j["llm"].contains("prompt_history") &&
       j["llm"]["prompt_history"].is_array()) {
     g_config.llmPromptHistory.clear();
     for (const auto &e : j["llm"]["prompt_history"]) {
       if (!e.is_string()) continue;
       std::string s = e.get<std::string>();
       if (s.empty() || s.size() > 4096) continue;
       g_config.llmPromptHistory.push_back(std::move(s));
       if (g_config.llmPromptHistory.size() >= 64) break;
     }
   }
   // Sync persisted volume to runtime
    v.videoVolume = g_config.mediaVolume;
}

// ============================================================================
// Env 单例桥 — config 全量 JSON 快照 / 部分应用
// (包装本文件静态 configToJson/jsonToConfig; Env 的 config.* 字段经此读写,
//  与设置面板/fcc.json 持久化路径完全同源)
// ============================================================================
namespace envbridge {

json ConfigToJsonSnapshot() { return configToJson(); }
void ApplyConfigJson(const json &j) { jsonToConfig(j); }

// ---- 单键 typed 直读(#3190 env 读放大修复) ----
// 读路径 env config.* get 曾每次全量序列化(255键 json树构建)只为取一个
// 字段(实测~55µs/键, dumpJson(config.*)=255次序列化≈15ms)。本表提供
// 键 → 映射成员的 O(1) 直读闭包:
//   表区字段(#3112 FCC_CFG_TABLE)经宏双展开与写侧 j[cat][key]=g_config.field
//   同源零漂移; 手写区字段(gp 物理参数/版本常量键/条件键/动态映射表)用
//   operator[] 赋值覆盖(与 configToJson 表区展开后手写区覆盖的顺序同构)。
// 未覆盖键(llm.api_key 加密/llm.prompt_history cap截断/display.media_volume
// 运行时音量联动)由调用方退 ConfigToJsonSnapshot 全量快照下钻 — 低频键,
// 快照路径保精确等价。
using CfgFieldGetter = std::function<bool(json &)>;

static const std::unordered_map<std::string, CfgFieldGetter> &
configFieldGetters() {
    static const std::unordered_map<std::string, CfgFieldGetter> kMap = [] {
        std::unordered_map<std::string, CfgFieldGetter> m;
        m.reserve(256);
// 表区简单字段: 读侧与写侧同宏展开
#define FCC_CFG_G(cat, key, field)                                            \
        m.emplace(cat "." key,                                                \
                  [](json &out) { out = g_config.field; return true; });
        FCC_CFG_TABLE(FCC_CFG_G)
#undef FCC_CFG_G
        // media_volume 特例: configToJson 头部先把 v.videoVolume 同步进
        // g_config.mediaVolume 再序列化 — 滑条运行期只改 v.videoVolume,
        // 直读成员与快照值不等价 → 移除走快照路径(内含同步)。
        m.erase("display.media_volume");
        // 手写区(对照 configToJson :1155-1309, 同键后写覆盖)
        m["config_version"] = [](json &out) {
            out = compat::kConfigVersion;
            return true;
        };
        m["display.cpu_affinity"] = [](json &out) {
            // 写侧空值/"all"跳过键 → get 语义=键不存在
            if (g_config.cpuAffinity.empty() || g_config.cpuAffinity == "all")
                return false;
            out = g_config.cpuAffinity;
            return true;
        };
        m["display.cuda_visible_devices"] = [](json &out) {
            if (g_config.cudaVisibleDevices.empty()) return false;
            out = g_config.cudaVisibleDevices;
            return true;
        };
        m["display.mesh_divisions"] = [](json &out) {
            out = g_config.meshDivisions;
            return true;
        };
        m["eq.gains"] = [](json &out) {
            json arr = json::array();
            for (int i = 0; i < EQ_BAND_COUNT; i++)
                arr.push_back(g_config.eqGains[i]);
            out = std::move(arr);
            return true;
        };
// PhysicsParams 管理字段读 gp 全局默认(#10838 防污染语义, 与写侧一致);
// 每次调用取引用 — 静态表存闭包, 禁捕获局部引用(悬空)。
#define FCC_GP_G(path, member)                                                \
        m[path] = [](json &out) {                                             \
            out = getGlobalPhysicsDefaults().member;                          \
            return true;                                                      \
        };
        FCC_GP_G("softbody.enabled", swSb)
        FCC_GP_G("softbody.gravity", sbGravity)
        FCC_GP_G("softbody.scale", sbScale)
        FCC_GP_G("softbody.mass", sbMass)
        FCC_GP_G("softbody.mesh_divisions", sbMeshDivisions)
        FCC_GP_G("softbody.iterations", sbIterations)
        FCC_GP_G("softbody.damping", sbDamping)
        FCC_GP_G("softbody.stiffness", sbStiffness)
        FCC_GP_G("softbody.spring_k", sbSpringK)
        FCC_GP_G("softbody.dome_height", sbDomeHeight)
        FCC_GP_G("softbody.collision_iterations", sbCollisionIterations)
        FCC_GP_G("softbody.initial_impulse", sbInitialImpulse)
        FCC_GP_G("softbody.poke_strength", sbPokeStrength)
        FCC_GP_G("softbody.drag_influence", sbDragInfluence)
        FCC_GP_G("softbody.nesting_mass_mult", sbNestingMassMult)
        FCC_GP_G("softbody.max_stretch", sbMaxStretch)
        FCC_GP_G("cloth.enabled", swCloth)
        FCC_GP_G("cloth.mesh_divisions", sbClothMeshDivisions)
        FCC_GP_G("cloth.mass", sbClothMass)
        FCC_GP_G("cloth.damping", sbClothDamping)
        FCC_GP_G("cloth.stiffness", sbClothStiffness)
        FCC_GP_G("cloth.spring_k", sbClothSpringK)
        FCC_GP_G("cloth.drag_influence", sbClothDragInfluence)
        FCC_GP_G("cloth.initial_impulse", sbClothInitialImpulse)
        FCC_GP_G("cloth.max_stretch", sbClothMaxStretch)
        m["wind.version"] = [](json &out) { out = 1; return true; };
        FCC_GP_G("wind.interval_min", windIntervalMin)
        FCC_GP_G("wind.interval_max", windIntervalMax)
        FCC_GP_G("wind.force_min", windForceMin)
        FCC_GP_G("wind.force_max", windForceMax)
        FCC_GP_G("wind.duration", windDuration)
        FCC_GP_G("wind.direction", windDirection)
        FCC_GP_G("wind.wavelength", windWavelength)
        FCC_GP_G("wind.frequency", windFrequency)
        FCC_GP_G("wind.constant", windConstant)
        FCC_GP_G("wind.strength", windStrength)
        FCC_GP_G("wind.turbulence", windTurbulence)
        m["sway.version"] = [](json &out) { out = 3; return true; };
#undef FCC_GP_G
// 手写区 g_config 直映射(与写侧逐键一致)
#define FCC_CFG_G2(path, field)                                               \
        m[path] = [](json &out) { out = g_config.field; return true; };
        FCC_CFG_G2("softbody.physics_fps", physicsFps)
        FCC_CFG_G2("softbody.min_mass", sbMinMass)
        FCC_CFG_G2("softbody.rmb_impulse", sbRmbImpulse)
        FCC_CFG_G2("softbody.rmb_impulse_radius", sbRmbImpulseRadius)
        FCC_CFG_G2("softbody.rmb_drag_break", sbRmbDragBreak)
        FCC_CFG_G2("softbody.rmb_drag_radius", sbRmbDragRadius)
        FCC_CFG_G2("softbody.rmb_drag_strength", sbRmbDragStrength)
        FCC_CFG_G2("interaction.long_press_hold_sec", longPressHoldSec)
        FCC_CFG_G2("sway.cap_tree", swayCapTree)
        FCC_CFG_G2("sway.grass_amp_mult", swayGrassAmpMult)
        FCC_CFG_G2("sway.grass_freq_min", swayGrassFreqMin)
        FCC_CFG_G2("sway.grass_freq_max", swayGrassFreqMax)
        FCC_CFG_G2("sway.grass_freq_wind_lo", swayGrassFreqWindLo)
        FCC_CFG_G2("sway.grass_freq_wind_hi", swayGrassFreqWindHi)
        FCC_CFG_G2("sway.tree_freq_short", swayTreeFreqShort)
        FCC_CFG_G2("sway.tree_freq_tall", swayTreeFreqTall)
        FCC_CFG_G2("sway.tree_freq_height_ref", swayTreeFreqHeightRef)
        FCC_CFG_G2("sway.grass_bend_v_len", swayGrassBendVLen)
        FCC_CFG_G2("sway.grass_bend_v_amp", swayGrassBendVAmp)
        FCC_CFG_G2("sway.grass_wave_h_len", swayGrassWaveHLen)
        FCC_CFG_G2("sway.grass_stretch_amp", swayGrassStretchAmp)
        FCC_CFG_G2("sway.grass_wave_wind_gain", swayGrassWaveWindGain)
        FCC_CFG_G2("sway.grass_wave_h_time_mul", swayGrassWaveHTimeMul)
        FCC_CFG_G2("sway.grass_bend_v_time_mul", swayGrassBendVTimeMul)
        FCC_CFG_G2("sway.grass_drive_gain", swayGrassDriveGain)
        FCC_CFG_G2("sway.tree_bend_amp", swayTreeBendAmp)
        FCC_CFG_G2("sway.grass_bend_amp", swayGrassBendAmp)
        FCC_CFG_G2("sway.recog_min_depth", recogMinDepth)
        FCC_CFG_G2("sway.recog_blade_max_w", recogBladeMaxW)
        FCC_CFG_G2("sway.recog_blade_min_depth", recogBladeMinDepth)
        FCC_CFG_G2("sway.recog_ell_crown_v", recogEllCrownV)
        FCC_CFG_G2("sway.recog_root_skew_max", recogRootSkewMax)
        FCC_CFG_G2("sway.recog_trunk_top_ratio", recogTrunkTopRatio)
        // airwave: version 常量 + PhysicsParams 管理字段(混合源在表区)
        m["airwave.version"] = [](json &out) { out = 3; return true; };
#define FCC_GP_G(path, member)                                                \
        m[path] = [](json &out) {                                             \
            out = getGlobalPhysicsDefaults().member;                          \
            return true;                                                      \
        };
        FCC_GP_G("airwave.enabled", swAirwave)
        FCC_GP_G("airwave.volume", airwaveVolume)
        FCC_GP_G("airwave.duration", airwaveDuration)
        FCC_GP_G("airwave.wavelength", airwaveWavelength)
        FCC_GP_G("airwave.frequency", airwaveFrequency)
        FCC_GP_G("airwave.beat_mult", airwaveBeatMult)
        FCC_GP_G("airwave.bass_mult", airwaveBassMult)
        FCC_GP_G("airwave.idle_mult", airwaveIdleMult)
        FCC_GP_G("airwave.direction", airwaveDirection)
        FCC_GP_G("airwave.aero_direction", airwaveAeroDirection)
#undef FCC_GP_G
        // 动态键映射表(键=用户数据 dll/lua 名可含'.', 整表 object)
        m["plugins.switches"] = [](json &out) {
            json o = json::object();
            for (auto &kv : g_config.pluginSwitches) o[kv.first] = kv.second;
            out = std::move(o);
            return true;
        };
        m["plugins.localDirs"] = [](json &out) {
            out = g_config.localPluginDirs;
            return true;
        };
        m["extensions.switches"] = [](json &out) {
            json o = json::object();
            for (auto &kv : g_config.extensionSwitches) o[kv.first] = kv.second;
            out = std::move(o);
            return true;
        };
        m["extensions.localDirs"] = [](json &out) {
            out = g_config.localExtensionDirs;
            return true;
        };
        FCC_CFG_G2("capture.video_scale", videoRecScale)
        FCC_CFG_G2("media.hw_direct", hwDirect)
        FCC_CFG_G2("window.fps_mode", fpsMode)
        FCC_CFG_G2("window.custom_fps_cap", customFpsCap)
        FCC_CFG_G2("window.anti_alias_level", antiAliasLevel)
        m["window.fx_quality"] = [](json &out) {
            // 安装器会话不持久化运行期特效档(#2354) → get 语义=键不存在
            if (selfinst::g_installerMode) return false;
            out = g_config.fxQuality;
            return true;
        };
        m["window.fx_hw_insufficient"] = [](json &out) {
            if (selfinst::g_installerMode) return false;
            out = g_config.fxHwInsufficient;
            return true;
        };
        FCC_CFG_G2("window.dynamic_mode", dynamicMode)
#undef FCC_CFG_G2
        return m;
    }();
    return kMap;
}

bool ConfigFieldToJson(const std::string &path, json &out) {
    const auto &m = configFieldGetters();
    auto it = m.find(path);
    if (it == m.end()) return false;
    return it->second(out);
}

} // namespace envbridge

void settingsInit(const std::string &exeDir) {
  s_jsonPath = exeDir + "\\fcc.json";

  // (#11317风主令) 安装/分享程序版非安装阶段禁止在临时目录外写文件:
  // 配置持久化目录重定向 %TEMP%\fcc_installer\(安装版 exe 多在下载/
  // 桌面目录, 原地写 fcc.json 会污染); 读取回退见下方"已安装配置继承"。
  if (selfinst::g_installerMode) {
    std::string troot = selfinst::installerTempRoot();
    if (!troot.empty()) {
      s_jsonPath = troot + "\\fcc.json";
    }
  }

  // 向后兼容：fcc.json 不存在时，尝试从旧版 icc.json 迁移
  if (!std::filesystem::exists(s_jsonPath)) {
    std::string legacyPath = exeDir + "\\icc.json";
    if (std::filesystem::exists(legacyPath)) {
      try {
        std::filesystem::copy_file(legacyPath, s_jsonPath);
        dbgPrint("[设置] 已从旧版 icc.json 迁移到 fcc.json\n");
      } catch (...) { LOGW("[设置] icc.json→fcc.json迁移失败(用默认配置)\n"); }
    }
  }

  // Load fcc.json (user config overrides)
  if (std::filesystem::exists(s_jsonPath)) {
    try {
      std::ifstream ifs(s_jsonPath);
      ifs >> s_userSettings;
    } catch (...) { LOGW("[设置] 读fcc.json失败(用默认配置)\n");
    }
  } else if (selfinst::g_installerMode) {
    // 已安装配置继承(仅内存, 不复制文件): 接收方装过 fcc 时分享/安装
    // 程序继承其语言等配置; 写盘仍只落 %TEMP% 副本。
    wchar_t la[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH) > 0) {
      std::error_code ec;
      std::filesystem::path inst =
          std::filesystem::path(la) / L"FanSeeSee" / L"fcc.json";
      if (std::filesystem::exists(inst, ec)) {
        try {
          std::ifstream ifs(inst);
          ifs >> s_userSettings;
        } catch (...) { LOGW("[设置] 读已安装LOCALAPPDATA fcc.json失败(不继承)\n");
        }
      }
    }
  }

  // (#2836) toast「不再提示」屏蔽集合快照：主线程一次性载入，
  // 供任意线程（lua worker 的 show_toast 等）经 tipDismissed() 查询。
  tipDismissInit();

  // P7 版本兼容：启动加载路径迁移（jsonToConfig 之前）。
  // config_version 缺失=0（历史文件）→ 沿 compat::kSteps 链升至当前版本；
  // 未知键永不丢失（s_userSettings 保留全部字段，saveNow 合并写回时带全量）。
  // 版本有推进 → 置脏，由 settingsTick(500ms)/退出 flush 把迁移结果+
  // config_version 落回 fcc.json（自动补 config_version=1）。迁移失败(<0)
  // → 原样保留交给 jsonToConfig 既有容错，不写回损坏数据。
  {
    int before = 0;
    try {
      if (s_userSettings.is_object() && s_userSettings.contains("config_version") &&
          s_userSettings["config_version"].is_number_integer())
        before = s_userSettings["config_version"].get<int>();
    } catch (...) { LOGW("[设置] 读config_version失败(视为0, 交给迁移链)\n");
    }
    int after = compat::migrateConfigJson(s_userSettings);
    if (after >= 0 && after != before)
      settingsSave(); // 置脏（非立即写盘），让版本落章经正常持久化路径
  }

  // Apply config overrides from fcc.json to g_config
  jsonToConfig(s_userSettings);

  // 本地扩展目录 → Env(lua插件启动扫描源; #9320)。须在 lua 插件加载前发布。
  publishLocalExtensionDirsEnv();

  // Load particle custom presets from config (will be consumed by particle demo on init)
  // Stored as a global for particle_demo to pick up later

  // fcc.json有language字段→使用该语言, 否则保持系统检测语言
  if (s_userSettings.contains("language")) {
    I18n::instance().setLanguage(s_userSettings["language"].get<std::string>());
  }

  // Initialize key binding system and load from fcc.json
  keybinds().init();
  keybinds().loadFromJson(s_jsonPath);
}

std::string settingsJsonPath() { return s_jsonPath; }

// 附加键写入 fcc.json (内存合并 + 置脏, 单一写者 settingsTick): 非 config 字段
// 的全局持久化入口(编辑器工具参数 #14297/#14298)。未知键在 s_userSettings 中
// 随全量写回保留, 自行读写整份文件会与 settingsSaveNow 互相覆盖。
void settingsSetExtraJson(const char* key, const std::string& jsonText) {
  if (!key || !*key) return;
  try {
    s_userSettings[key] = json::parse(jsonText);
  } catch (...) {
    return;
  }
  settingsSave();
}

// (#2400) 语言切换+持久化单一权威入口 — 设置面板radio与插件/lua/RPC同源:
// 应用(setLanguage) + fcc.json"language"(节流保存)。自定义语言/译文仅
// 运行期注册(#2624: language.json 已废除)。
bool settingsSetLanguage(const std::string &code) {
  I18n::instance().setLanguage(code); // 未注册code静默忽略
  if (I18n::instance().currentLanguageCode() != code)
    return false;
  s_userSettings["language"] = code;
  settingsSave();
  return true;
}

// 根据 fpsMode 派生 vsync 和 maxFps（maxFps>=1000 = 不限哨兵）
void applyFpsMode(int mode) {
    g_config.fpsMode = mode;
    switch (mode) {
        case 0:  // 垂直同步
            g_config.vsync = true;
            g_config.maxFps = 1000;  // vsync 主导，maxFps 不额外限制
            break;
        case 1:  // 自定义FPS上限
            g_config.vsync = false;
            g_config.maxFps = g_config.customFpsCap;
            break;
        case 2:  // 无限制
        default:
            g_config.vsync = false;
            g_config.maxFps = 1000;  // 1000 = 不限哨兵
            break;
    }
}

// ============================================================================
// 设置持久化（置脏 + 500ms 节流合并写）
// ============================================================================
// Config dirty flag — set by settingsSave()/context menu/settings UI
static bool s_configDirty = false;
// 上次落盘时间（settingsTick 500ms 节流用）
static double s_lastSettingsFlush = -1e9;

// (#2220) 配置只读模式 — gen 进程(--gen-shader-cache 安装期预热)在内存中
// 临时禁用插件开关(mpvPluginEnabled=false 等, 免重 DLL 开销), 退出时
// fccGracefulExitNow → settingsFlushPending 全量落盘会把 gen 的内存态
// 毒化进用户 fcc.json (实测全新安装 mpv_enabled:false 被持久化 → 装机后
// 视频/音乐全部不可用)。gen 启动时置 true, 一切写盘直接跳过。
static bool s_settingsReadOnly = false;

void settingsSetReadOnly(bool readOnly) {
    s_settingsReadOnly = readOnly;
}

// 粒子自定义 preset + 键位绑定 → s_userSettings（完整/快写两路径共用，
// 保证退出快写也不丢这两类数据）
static void settingsCollectPresetsAndKeybinds() {
  try {
    if (particles::g_particleUI) {
      json cpJson = json::array();
      for (auto& cp : particles::g_particleUI->getCustomPresets()) {
        json p;
        p["name"] = cp.name;
        const auto& s = cp.settings;
        p["preset"] = s.preset; p["count"] = s.particleCount;
        // (粒子面板风已废除, windStrength等字段不再持久化)
        p["scope"] = s.scope;
        p["selectedType"] = s.selectedType;
        // 动态类型名字持久化(同curve.cpp particlesListToJson)
        if (s.selectedType >= (int)particles::ParticleType::Count) {
          auto tm = particles::ParticleRegistry::instance().getTypeMeta(   // 快照
              s.selectedType);
          if (tm)
            p["selectedTypeName"] = tm->name;
          else if (!s.selectedTypeName.empty())
            p["selectedTypeName"] = s.selectedTypeName;
        }
        p["paramTexIdx"] = s.paramTexIdx; p["paramMeshIdx"] = s.paramMeshIdx;
        p["paramGravity"] = 9.8f; // 固定常量
        p["paramWindFactor"] = s.paramWindFactor; p["paramSize"] = s.paramSize;
        p["paramLife"] = s.paramLife; p["paramEmitRate"] = s.paramEmitRate;
        p["paramSpeed"] = s.paramSpeed; p["paramHue"] = s.paramHue;
        p["paramLightness"] = s.paramLightness; p["paramSaturation"] = s.paramSaturation;
        p["paramAlpha"] = s.paramAlpha; p["paramBounce"] = s.paramBounce; p["paramMass"] = s.paramMass; p["pixelCollision"] = s.pixelCollision;
        p["vfxA"] = s.vfxA; p["vfxB"] = s.vfxB; p["vfxC"] = s.vfxC; p["vfxF"] = s.vfxF;
        p["fwSfxVolume"] = s.fwSfxVolume;
        p["fwMaxRandomKinds"] = s.fwMaxRandomKinds;
        p["viewAngle"] = s.viewAngle;
        cpJson.push_back(p);
      }
      g_config.particleCustomPresets = cpJson.dump();
    }
    json kbArr = json::array();
    for (auto &b : keybinds().bindings()) {
      if (keybinds().isFixedBinding(b.action))
        continue;
      json el;
      el["type"] = (int)b.inputType;
      el["key"] = b.key;
      el["mods"] = b.modifiers;
      el["action"] = b.action;
      el["description"] = b.description;
      kbArr.push_back(el);
    }
    s_userSettings["keybindings"] = kbArr;
  } catch (...) { LOGW("[设置] preset/keybind收集异常(preset或键位未持久化)\n");
  }
}

void settingsSave() {
  // 轻量标记 + 时间节流。全量 JSON dump（500+ key）+ 同步写盘在拖动
  // 滑块场景每帧触发，代价高；改为置脏，由每帧的 settingsTick() 合并写出。
  // 需要立即落盘的调用方改用 settingsSaveNow()；退出路径走 settingsFlushPending()。
  s_configDirty = true;
}

// §5-1 diff化快照：上次成功写出的设置对象（主线程路径：settingsTick /
// desktop_wallpaper persistConfig）。初始 null 永不等于对象 → 首次必写；
// settingsFlushPending（退出快写 dump(-1)）置回 null 使快照失效。
static json s_lastSavedSettings;

// 真正的全量写盘（原 settingsSave 逻辑；preset/keybind 收集见共享函数）。
// §5-1: merge 结果与上次快照深比较，无变化则跳过 dump(2)+写盘（滑块每帧置脏
// 但值不变时不再反复序列化 500+ key）。返回 true = 本次确实落盘。
bool settingsSaveNow() {
  if (s_settingsReadOnly)   // (#2220) gen 只读: 不落盘
    return false;
  if (s_jsonPath.empty())
    return false;
  // 持久化前先更新全局物理默认值快照(仅当前图片无专有参数时)，
  // 确保configToJson()中使用gp读取的物理值是最新的全局默认值
  updateGlobalPhysicsDefaults();
  try {
    // 粒子自定义 preset → g_config + 键位绑定 → s_userSettings（抽取共享）
    settingsCollectPresetsAndKeybinds();
    // Merge g_config into s_userSettings
    json cfg = configToJson();
    for (auto &[key, val] : cfg.items()) {
      s_userSettings[key] = val;
    }
    if (s_userSettings == s_lastSavedSettings)   // 逐键等值 → 免 dump 免写盘
      return false;
    std::string dumped = s_userSettings.dump(2);
    FileWriteGuard writeGuard;                   // 只有真正写盘才计入退出守卫
    std::ofstream ofs(s_jsonPath);
    if (!ofs) {
      LOGW("[设置] settingsSaveNow 打开 %s 失败\n", s_jsonPath.c_str());
      return false;
    }
    ofs << dumped;
    ofs.close();
    if (!ofs) {
      LOGW("[设置] settingsSaveNow 写出 %s 失败\n", s_jsonPath.c_str());
      return false;
    }
    s_lastSavedSettings = s_userSettings;   // 拷贝快照(s_userSettings是活动配置, 不可move)
    return true;
  } catch (const json::exception &e) {   // nlohmann: dump/类型/序列化错误
    LOGW("[设置] settingsSaveNow JSON异常: %s\n", e.what());
  } catch (const std::exception &e) {    // filesystem/bad_alloc 等标准异常
    LOGW("[设置] settingsSaveNow 异常: %s\n", e.what());
  } catch (...) {                        // 非标准异常
    LOGW("[设置] settingsSaveNow 未知异常(配置未落盘)\n");
  }
  return false;
}

// ============================================================================
// 关于页"安装目录"操作 — 重新打包安装程序
// 工作线程: 另存为对话框(选目标exe路径) → selfinst::makeInstaller(全量
// 收集已安装目录, 缓存除外; 进度回调) → 结果写入 g_repack。
// 主线程: settingsTick 每帧 drain(新结果 toast 一次, 设置窗口已关也不丢);
//         关于页渲染进度条/结果状态行。
// ============================================================================
namespace {

struct RepackState {
    std::mutex mtx;
    int phase = 0;          // 0=空闲 1=另存为对话框中 2=打包中 3=成功 4=失败
    float progress = 0.0f;  // 0..1 (phase==2 有效)
    std::string target;     // 目标路径(UTF-8)
    std::string error;      // phase==4 错误消息(makeInstaller 返回值)
    bool fresh = false;     // 主线程尚未 toast 的新结果
};
RepackState g_repack;

// 每帧消费(主线程): 结果新鲜时 toast 一次并清除标记
static void repackDrainToast() {
    int phase = 0;
    std::string target, error;
    {
        std::lock_guard<std::mutex> lk(g_repack.mtx);
        if (!g_repack.fresh) return;
        g_repack.fresh = false;
        phase = g_repack.phase;
        target = g_repack.target;
        error = g_repack.error;
    }
    if (phase == 3)
        // (#2893) target动态 → 稳定身份键
        v.showToast(std::string(_("打包完成")) + ": " + target,
                           3.0, kToastColDefault, "打包完成");
    else if (phase == 4)
        v.showToast(std::string(_("打包失败")) + ": " + error,
                           3.0, kToastColDefault, "打包失败");
}

// 点击"重新打包安装程序": 忙时忽略; 否则起工作线程执行 对话框+打包
static void startRepackFlow() {
    {
        std::lock_guard<std::mutex> lk(g_repack.mtx);
        if (g_repack.phase == 1 || g_repack.phase == 2) return;  // 进行中
        g_repack.phase = 1;
        g_repack.progress = 0.0f;
        g_repack.target.clear();
        g_repack.error.clear();
        g_repack.fresh = false;
    }
    std::thread([]() {
        // ---- 另存为对话框(系统窗口指定安装程序输出路径) ----
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        wchar_t szFile[MAX_PATH * 4] = L"";
        // 默认文件名与发行产物命名规则一致: fcc-setup-<版本>-x64.exe
        std::wstring defName = L"fcc-setup-" + fcc::utf8ToWide(FCC_VERSION_STR) + L"-x64.exe";
        wcscpy_s(szFile, defName.c_str());
        wchar_t deskW[MAX_PATH];
        std::wstring initDir;
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY,
                                       nullptr, 0, deskW)))
            initDir = deskW;  // 默认桌面(可写、用户易找)
        // 过滤器本地化(嵌入NUL需逐段拼接, utf8ToWide 按 -1 长度截断)
        std::wstring filt;
        filt += fcc::utf8ToWide(_("安装程序"));
        filt.push_back(L'\0');
        filt += L"*.exe";
        filt.push_back(L'\0');
        filt += fcc::utf8ToWide(_("所有文件"));
        filt.push_back(L'\0');
        filt += L"*.*";
        filt.push_back(L'\0');
        OPENFILENAMEW ofn = {};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = g_hwnd;
        ofn.lpstrFile = szFile;
        ofn.nMaxFile = MAX_PATH * 4;
        ofn.lpstrFilter = filt.c_str();
        ofn.nFilterIndex = 1;
        ofn.lpstrInitialDir = initDir.empty() ? nullptr : initDir.c_str();
        ofn.lpstrDefExt = L"exe";
        // NOCHANGEDIR: 防对话框改动进程 CWD(相对路径/缓存目录解析依赖)
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY |
                    OFN_NOCHANGEDIR;
        bool picked = GetSaveFileNameW(&ofn) != 0;
        std::string targetUtf8;
        if (picked) targetUtf8 = fcc::wideToUtf8(szFile);
        CoUninitialize();
        if (!picked) {
            std::lock_guard<std::mutex> lk(g_repack.mtx);
            g_repack.phase = 0;  // 用户取消 → 回到空闲
            return;
        }
        {
            std::lock_guard<std::mutex> lk(g_repack.mtx);
            g_repack.phase = 2;
            g_repack.target = targetUtf8;
        }
        // ---- 打包(同线程; 读自身+源文件, 写新目标文件, 与渲染无冲突) ----
        std::string err = selfinst::makeInstaller(
            targetUtf8, [](float p) {
                std::lock_guard<std::mutex> lk(g_repack.mtx);
                g_repack.progress = p;
            });
        std::lock_guard<std::mutex> lk(g_repack.mtx);
        if (err.empty()) {
            g_repack.phase = 3;
            g_repack.progress = 1.0f;
        } else {
            g_repack.phase = 4;
            g_repack.error = err;
        }
        g_repack.fresh = true;
    }).detach();
}

}  // namespace

// 每帧 tick — 脏且距上次落盘 ≥500ms 才真正写出（合并滑块拖动风暴）。
// 返回 true 表示本帧执行了写盘（供性能观测）。
bool settingsTick() {
  repackDrainToast();  // 重新打包结果 toast(每帧消费, 无节流)
  shareprog::tick();   // #2410 分享程序制作进度/结果 + libmpv 下载/重启
  tipKnownFlush();     // (#2860) 「提示引导」已知 toast 清单 → knownTips 置脏
  if (!s_configDirty)
    return false;
  double now = platformGetTime();
  if (now - s_lastSettingsFlush < 0.5)
    return false;
  s_configDirty = false;
  s_lastSettingsFlush = now;
  // §5-1 diff化: 返回值=本帧是否真正落盘（内容无变化则未写，写盘计数由此统计）
  return settingsSaveNow();
}

// Helper: get/set config value in fcc.json
template <typename T> static T getUserValue(const char *key, T defaultVal) {
  if (s_userSettings.contains(key))
    return s_userSettings[key].get<T>();
  return defaultVal;
}

template <typename T> static void setUserValue(const char *key, T val) {
  s_userSettings[key] = val;
}

// ============================================================================
// Window state
// ============================================================================
// Settings window rect — recorded each frame by renderSettingsWindow
static ImVec2 s_settingsWinPos(0, 0);
static ImVec2 s_settingsWinSize(0, 0);
static bool s_settingsWinValid = false;

bool isSettingsOpen() { return s_settingsOpen; }
void openSettings() {
  s_currentTab = SettingsTab::General;
  s_forceTabSwitch = true;
  s_settingsOpen = true;
}
void closeSettings() {
  s_settingsOpen = false;
  s_settingsWinValid = false;
}
void toggleSettings() { s_settingsOpen = !s_settingsOpen; }

bool isPointInSettingsWindow(float x, float y) {
  if (!s_settingsWinValid)
    return false;
  return (x >= s_settingsWinPos.x &&
          x <= s_settingsWinPos.x + s_settingsWinSize.x &&
          y >= s_settingsWinPos.y &&
          y <= s_settingsWinPos.y + s_settingsWinSize.y);
}

bool isSettingsWinValid() { return s_settingsWinValid; }

bool getSettingsWindowRect(float &left, float &top, float &right,
                           float &bottom) {
  if (!s_settingsWinValid)
    return false;
  left = s_settingsWinPos.x;
  top = s_settingsWinPos.y;
  right = s_settingsWinPos.x + s_settingsWinSize.x;
  bottom = s_settingsWinPos.y + s_settingsWinSize.y;
  return true;
}

// ============================================================================
// 物理参数窗口 (per-image) — 仿照设置窗口流程
// ============================================================================

static bool s_physicsParamsOpen = false;
static ImVec2 s_physicsParamsWinPos(0, 0);
static ImVec2 s_physicsParamsWinSize(0, 0);
static bool s_physicsParamsWinValid = false;

// 线框独立物理参数窗口状态 (前向声明, 定义在文件末尾)
static bool s_curvePhysicsOpen = false;
static int s_curvePhysicsCurveIdx = -1;
static ImVec2 s_curvePhysicsWinPos(0, 0);
static ImVec2 s_curvePhysicsWinSize(0, 0);
static bool s_curvePhysicsWinValid = false;

void openPhysicsParams() { s_physicsParamsOpen = true; }

// ── 图片参数面板: 滤镜实时调节+持久化 ──
// 打开期间从.fcc.json加载整份adjust(保留调光调色/美颜字段, 仅修改滤镜字段);
// 拖动滑条时写editor实时槽(renderer直接取用, 60fps实时反馈),
// 落盘防抖0.4s; 面板关闭/切图/进编辑器时立即flush保证不丢数据。
static editor::EditorAdjustData s_ppAdjust;   // 面板当前adjust数据
static std::string s_ppAdjustPath;            // 所属图片路径
static bool s_ppAdjustDirty = false;          // 待落盘
static double s_ppAdjustLastEdit = -1e9;      // 最后编辑时刻(防抖基准)

// 防抖落盘: dirty且距最后编辑≥0.4s时写.fcc.json (拖动中最多2.5次/秒)
static void ppAdjustTrySave(double now) {
  if (s_ppAdjustDirty && now - s_ppAdjustLastEdit >= 0.4 &&
      !s_ppAdjustPath.empty()) {
    s_ppAdjustDirty = false;
    editor::saveAdjustDataForPath(s_ppAdjustPath, s_ppAdjust);
  }
}
// 立即落盘+清实时槽 (面板任何关闭路径兜底, 幂等)
static void ppAdjustFlush() {
  if (s_ppAdjustDirty && !s_ppAdjustPath.empty()) {
    s_ppAdjustDirty = false;
    editor::saveAdjustDataForPath(s_ppAdjustPath, s_ppAdjust);
  }
  editor::clearLiveAdjust();
}

void closePhysicsParams() {
  s_physicsParamsOpen = false;
  s_physicsParamsWinValid = false;
  ppAdjustFlush();
}
void togglePhysicsParams() {
  if (s_physicsParamsOpen)
    closePhysicsParams();
  else
    openPhysicsParams();
}
bool isPhysicsParamsOpen() { return s_physicsParamsOpen; }

bool isPointInPhysicsParamsWindow(float x, float y) {
  if (!s_physicsParamsWinValid)
    return false;
  return (x >= s_physicsParamsWinPos.x &&
          x <= s_physicsParamsWinPos.x + s_physicsParamsWinSize.x &&
          y >= s_physicsParamsWinPos.y &&
          y <= s_physicsParamsWinPos.y + s_physicsParamsWinSize.y);
}

bool isPhysicsParamsWinValid() { return s_physicsParamsWinValid; }

bool getPhysicsParamsWindowRect(float &left, float &top, float &right,
                                float &bottom) {
  if (!s_physicsParamsWinValid)
    return false;
  left = s_physicsParamsWinPos.x;
  top = s_physicsParamsWinPos.y;
  right = s_physicsParamsWinPos.x + s_physicsParamsWinSize.x;
  bottom = s_physicsParamsWinPos.y + s_physicsParamsWinSize.y;
  return true;
}


void settingsFlushPending() {
  if (s_settingsReadOnly)   // (#2220) gen 只读: 不落盘(防毒化用户配置)
    return;
  if (!s_configDirty)
    return;
  s_configDirty = false;
  if (s_jsonPath.empty())
    return;
  // 退出专用快写：不 pretty-print（dump(2) 大文件很慢）
  // 同样需要先更新全局物理默认值(确保configToJson读取正确)
  updateGlobalPhysicsDefaults();
  FileWriteGuard writeGuard;
  try {
    settingsCollectPresetsAndKeybinds();  // 补齐粒子preset+键位
    json cfg = configToJson();
    for (auto &[key, val] : cfg.items())
      s_userSettings[key] = val;
    std::ofstream ofs(s_jsonPath, std::ios::binary | std::ios::trunc);
    ofs << s_userSettings.dump(-1);
    // 退出快写用 dump(-1)且无条件写 → 快照失效（json null 永不等于对象），
    // 下次 settingsSaveNow 必写。本函数语义不变：脏即写，不做 diff 跳过。
    s_lastSavedSettings = json();
  } catch (const json::exception &e) {   // nlohmann: dump/类型/序列化
    LOGW("[设置] settingsFlushPending JSON异常: %s\n", e.what());
  } catch (const std::exception &e) {    // filesystem/bad_alloc 等标准异常
    LOGW("[设置] settingsFlushPending 异常: %s\n", e.what());
  } catch (...) {                        // 非标准异常
    LOGW("[设置] settingsFlushPending 未知异常(退出配置可能未落盘)\n");
  }
}

// ---- 渐进式提示 (toast hint) ----
// 受频率限制的toast提示：每 cooldownSec 秒最多1次，总共最多 maxCount 次。
// 提示次数持久化到 fcc.json 的 "hintCounts" 对象中（仅存次数）。
// 冷却时间用内存跟踪（platformGetTime 每次重启归零，不适合跨会话持久化）。
static bool s_hintCountsLoaded = false;
static std::map<std::string, int> s_hintCountCache;          // key → count (持久化)
static std::map<std::string, double> s_hintLastShown;        // key → 上次显示时间(内存)

static void loadHintCounts() {
  s_hintCountCache.clear();
  if (s_userSettings.contains("hintCounts") &&
      s_userSettings["hintCounts"].is_object()) {
    for (auto &[k, v] : s_userSettings["hintCounts"].items()) {
      int cnt = 0;
      if (v.is_object()) {
        if (v.contains("count") && v["count"].is_number())
          cnt = v["count"].get<int>();
      } else if (v.is_number()) {
        cnt = v.get<int>();
      }
      s_hintCountCache[k] = cnt;
    }
  }
  s_hintCountsLoaded = true;
}

static void saveHintCounts() {
  json hj = json::object();
  for (auto &[k, v] : s_hintCountCache)
    hj[k] = {{"count", v}};
  s_userSettings["hintCounts"] = hj;
  s_configDirty = true;
}

// ============================================================================
// toast「不再提示」屏蔽集合 (#2836) — s_userSettings["dismissedTips"]
// 16 进制字符串数组（uint64 哈希；字符串形式规避 JS 系生态 2^53 精度丢失）。
// ============================================================================
bool tipsDismissedLoad(std::unordered_set<uint64_t> &out) {
  try {
    auto it = s_userSettings.find("dismissedTips");
    if (it != s_userSettings.end() && it->is_array()) {
      for (const auto &v : *it) {
        if (!v.is_string()) continue;
        try {
          out.insert((uint64_t)std::stoull(v.get<std::string>(), nullptr, 16));
        } catch (...) { LOGW("[设置] dismissedTips哈希解析失败(跳过该条)\n"); }
      }
    }
  } catch (...) { LOGW("[设置] tipsDismissedLoad异常(屏蔽集合可能为空)\n");
  }
  return true;
}

void tipsDismissedStore(const std::unordered_set<uint64_t> &in) {
  try {
    json arr = json::array();
    for (uint64_t h : in) {
      char buf[24];
      snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
      arr.push_back(buf);
    }
    s_userSettings["dismissedTips"] = arr;
    settingsSave();
  } catch (...) { LOGW("[设置] tipsDismissedStore异常(屏蔽集合未持久化)\n");
  }
}

// (#2860) 设置面板「提示引导」已知 toast 清单 — s_userSettings["knownTips"]
// [{h:16进制哈希, t:文本, i:i18n源串key标志(#2893,缺省false兼容旧数据)}]
// （首次出现顺序；哈希同 dismissedTips 的字符串形式）。登记/溢出丢最老在
// tip_dismiss.cpp，此处仅 IO。
bool tipsKnownLoad(std::vector<TipKnownEntry> &out) {
  try {
    auto it = s_userSettings.find("knownTips");
    if (it != s_userSettings.end() && it->is_array()) {
      for (const auto &v : *it) {
        if (!v.is_object() || !v.contains("h") || !v.contains("t")) continue;
        try {
          TipKnownEntry e;
          e.hash = (uint64_t)std::stoull(v["h"].get<std::string>(), nullptr, 16);
          e.text = v["t"].get<std::string>();
          e.i18nKey = v.value("i", false);
          if (e.text.empty()) continue;   // 空文本无展示意义
          out.push_back(std::move(e));
        } catch (...) { LOGW("[设置] knownTips条目解析失败(跳过该条)\n");
        }
      }
    }
  } catch (...) { LOGW("[设置] tipsKnownLoad异常(已知清单可能为空)\n");
  }
  return true;
}

void tipsKnownStore(const std::vector<TipKnownEntry> &in) {
  try {
    json arr = json::array();
    for (const auto &e : in) {
      char buf[24];
      snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)e.hash);
      json o = {{"h", buf}, {"t", e.text}};
      if (e.i18nKey) o["i"] = true;   // 缺省false省体积, 兼容旧数据
      arr.push_back(std::move(o));
    }
    s_userSettings["knownTips"] = arr;
    settingsSave();
  } catch (...) { LOGW("[设置] tipsKnownStore异常(已知清单未持久化)\n");
  }
}

bool tryShowHintToast(const std::string &hintKey, const std::string &text,
                      int maxCount, double cooldownSec, double durationSec) {
  if (!s_hintCountsLoaded)
    loadHintCounts();

  auto now = platformGetTime();

  // 次数检查
  int &count = s_hintCountCache[hintKey]; // 不存在则默认构造为0
  if (count >= maxCount)
    return false;

  // 冷却检查（内存）
  auto it = s_hintLastShown.find(hintKey);
  if (it != s_hintLastShown.end() && (now - it->second) < cooldownSec)
    return false;

  count += 1;
  s_hintLastShown[hintKey] = now;
  saveHintCounts();

  if (durationSec > 0.0)
    // (#2893) text为静态源串(hintKey语义) → 身份键=源串(跨语言稳定)
    v.showToast(_(text.c_str()), durationSec, kToastColDefault,
                       text.c_str());
  else
    v.showToast(_(text.c_str()), g_config.toastDuration,
                       kToastColDefault, text.c_str());
  return true;
}

// ============================================================================
// (#3022 风主令#15341) 「按鼠标右键查看功能菜单。」引导 toast
// 安装/分享程序: 每次运行弹一次(顶部居中 — 向导窗口占屏幕中心, 提示盒内
// 按下会吞掉按钮点击 #2868), 不占已安装配额; 已安装 fcc: 每次启动弹一次,
// 无次数上限(#3368 风主令), 仅「不再提示」可永久关闭。
// 身份键=中文源串(#2893 跨语言稳定)，「不再提示」(#2836)/「禁用」(#14327)
// 由 showToast 统一过滤。
// ============================================================================
static const char* const kMenuHintText = "按鼠标右键查看功能菜单。";

void onboardMenuHintTick() {
  static bool s_fired = false;   // 每进程至多一次(本函数每帧调用)
  if (s_fired) return;
  // gen 预热进程(--gen-shader-cache 安装期跑)不占配额、不落盘，直接跳过。
  if (s_settingsReadOnly) return;
  // 启动风暴期不弹: 0.8s 前首图/UI字体尚未就绪(豆腐字), WARP 先行图期
  // DX 帧不在前台(renderer 已按 interactionActive 门卫)。
  if (v.currentTime < 0.8 || !ImGui::GetFont()) return;
  s_fired = true;
  const double dur = std::max(3.0, (double)g_config.toastDuration);
#ifdef _WIN32
  if (selfinst::g_installerMode || selfinst::g_shareMode) {
    const bool shown = tryShowHintToast("menu_hint_installer", kMenuHintText,
                                        1 << 30, 0.0, dur);
    if (shown) {
      v.toastX = v.screenW * 0.5f;   // 覆盖默认弹出位(鼠标旁)
      v.toastY = (std::max)(60.0f, v.screenH * 0.16f);
    }
    dbgPrint("[onboard] 右键菜单引导 mode=installer shown=%d pos=(%.0f,%.0f)\n",
             (int)shown, v.toastX, v.toastY);
    return;
  }
#endif
  // (#3368 风主令) 去除3次计数上限: 每次启动弹一次, 仅「不再提示」可永久关闭
  const bool shown = tryShowHintToast("menu_hint_launch", kMenuHintText, 1 << 30, 0.0, dur);
  auto it = s_hintCountCache.find("menu_hint_launch");
  dbgPrint("[onboard] 右键菜单引导 mode=app shown=%d shownCount=%d dur=%.1fs\n",
           (int)shown, it != s_hintCountCache.end() ? it->second : 0, dur);
}

// 退出前置钩子(main_dx11 注册 --lua 结果排水; 见 settings_ui.h)
FccPreExitFn g_fccPreExitHook = nullptr;

// #3532 风主令#17134: 退出首步 — 立即停止全部音频输出。旧版退出链直到
// TerminateProcess 才断声, 中间落盘/线程回收(texUploadShutdown 1.5s +
// joinAll 2s 等)可达数秒, 用户听感=窗口已消失音乐还在放。
// 顺序: 媒体播放器(最常见的"音乐": mpv WASAPI + 播放器MIDI, 走切图同款
// VideoPlayer::stop: 停渲染线程→pause+volume=0→mpv stop 拆ao) →
// 图片BGM(置停止标志, 工作线程≤25ms轮询后 voice->Stop(0), join) →
// 音效域(全部 XAudio2 voice 销毁 + MIDI 静音关设备)。各自独立 try/catch:
// 任一源异常不得阻断其余源静音(进程终止兜底)。
void fccExitSilenceAudio() {
  static std::atomic<bool> s_done{false};
  if (s_done.exchange(true, std::memory_order_acq_rel)) return;   // 多路径汇聚只跑一次
  const double t0 = platformGetTime();
  if (media::available()) {
    try { media::stop(); }
    catch (...) { LOGW("[退出] media::stop异常(媒体音频可能未停, 进程终止兜底)\n"); }
  }
  try { bgm::stop(); }
  catch (...) { LOGW("[退出] bgm::stop异常(BGM可能未停, 进程终止兜底)\n"); }
  try { fccaudio::stopAll(); }
  catch (...) { LOGW("[退出] fccaudio::stopAll异常(音效可能未停, 进程终止兜底)\n"); }
  LOGI("[退出] 音频已全部停止(媒体/BGM/音效) %.0fms\n", (platformGetTime() - t0) * 1000.0);
}

[[noreturn]] void fccForceExitNow(int exitCode, int waitMs) {
  dbgPrint("[退出] fccForceExitNow exitCode=%d waitMs=%d\n", exitCode, waitMs);
  // (#3335) 退出守卫: 退出必须兑现 — 任一清理步骤挂死(写盘/驱动/锁)超
  // 预算时由看门狗硬终止; 各步骤前 extend 按合法耗时续期。
  watchdog::armExitGuard(exitCode, 12000);
  // (#3335风主令#16519) 退出第一步: 立即隐藏窗口(图片/面板/全部显示内容
  // 随之消失, 用户即刻看到"已退出"), 释放输入焦点与键鼠绑定, 后续清理
  // 在后台进行不再造成视觉卡死。
  if (g_hwnd) ShowWindow(g_hwnd, SW_HIDE);
  platformFsOverlayHide();   // FS全屏粒子overlay(独立topmost窗)同步隐藏, 防冻结帧滞留屏幕
  ReleaseCapture();   // 释放鼠标捕获(拖拽中退出时必达)
  // (#3532 风主令#17134) 同步静音: 窗口消失与声音停止同步兑现"已退出",
  // 后台清理链(可达数秒)期间不得再有音乐/音效外放。
  fccExitSilenceAudio();
  { extern void unregisterScreenshotHotkey(int hotkeyId);
    unregisterScreenshotHotkey(0xFCC1); }   // 解除截屏全局热键绑定
  // 退出时取消更新检查/下载（worker 在步骤间隙响应；进程终止兜底）
  upd::onAppExit();     // (#3550) 就绪更新 → 分离拉起安装 stage（本进程退出后静默安装）
  upd::requestCancel();
  // #9707: 冻结看门狗主线程卡死检测 — 排空钩子(--lua结果)/配置落盘可慢,
  // 不应误报"主线程卡死"弹窗(退出守卫独立于该静默, 恒生效)
  watchdog::suspendMainThreadCheck();
  // 任何退出路径(WM_CLOSE/WM_QUIT/shouldExit检查/错误退出)统一先
  // 走钩子 — 排干待打印的 --lua 结果, 保证 fcc_cli 单命令输出不丢。
  if (g_fccPreExitHook) {
    watchdog::extendExitGuard(5000);   // --lua 结果排水预算
    try { g_fccPreExitHook(); } catch (...) { LOGW("[退出] preExitHook异常(强制退出路径, --lua结果可能未排干)\n"); }
    g_fccPreExitHook = nullptr;  // 只跑一次(防重入/递归退出)
  }
  // 脏配置尽量落盘；有进行中的写则最多等 waitMs，然后强杀进程。
  // 必须用 TerminateProcess：ExitProcess 会跑 DLL_PROCESS_DETACH（mpv 等常卡数秒）。
  watchdog::extendExitGuard(90000);   // 录制收尾预算(排空+封装MP4可长)
  capture::shutdownIfRecording();  // #2304: 录制中退出=同步收尾(排空+封装MP4), TerminateProcess前最后机会
  watchdog::extendExitGuard(3000);
  try { settingsFlushPending(); } catch (...) { LOGW("[退出] settingsFlushPending异常(配置可能未落盘, 强制退出路径)\n"); }
  // (#3058) .fcc容器元数据内存overlay兜底: 终止进程前同步落盘(防丢旋转/调色等)
  watchdog::extendExitGuard(6000);   // fcc元数据落盘预算(5s参数+0.5余量)
  try { fcp::flushFcpMetaWrites(5000); } catch (...) { LOGW("[退出] flushFcpMetaWrites异常(fcc元数据可能未落盘)\n"); }
  if (fileWriteInFlight().load(std::memory_order_acquire) > 0) {
    watchdog::extendExitGuard(1000);   // 在途文件写等待预算
    waitFileWritesIdle(waitMs > 0 ? waitMs : 0);
  }
  // (#3115) 线程生命周期屏障：命名注册表内的 detached 线程统一 wake + 有界 join，
  // 退出期不再让无主线程访问已析构对象（插件 DLL / 缓存静态 / backend）。
  // 超时=线程卡在驱动/IO 无应答 → detach，交由下面的 TerminateProcess 硬杀。
  watchdog::extendExitGuard(2000);   // 纹理上传worker回收预算
  texUploadShutdown(1500);
  watchdog::extendExitGuard(2500);   // 命名线程join预算
  int thLeft = fcc::threads::joinAll(2000);
  if (thLeft > 0)
    LOGW("[退出] %d 个命名线程未在预算内退出(驱动/IO挂死)，已detach进程终止兜底\n", thLeft);
  dbgPrint("[退出] TerminateProcess\n");
#ifdef _WIN32
  TerminateProcess(GetCurrentProcess(), (UINT)exitCode);
#endif
  for (;;) { /* noreturn */ }
}

[[noreturn]] void fccGracefulExitNow(int exitCode) {
  // 与 fccForceExitNow 相同的前置清理(钩子/配置落盘)，
  // 但以 ExitProcess 结束 — DLL_PROCESS_DETACH 完整执行:
  // NV 驱动(nvoglv64)在 detach 时把本进程编译的 GL 程序 SASS
  // 写入 GLCache 磁盘桶; TerminateProcess 全部丢弃(实测 gen 会话
  // 0 字节落盘, 正常退出会话 79.5MB)。
  watchdog::armExitGuard(exitCode, 15000);   // (#3335) 退出守卫(ExitProcess路径)
  // (#3335风主令#16519) 退出第一步: 立即隐藏窗口+释放输入焦点与键鼠绑定
  if (g_hwnd) ShowWindow(g_hwnd, SW_HIDE);
  platformFsOverlayHide();   // FS全屏粒子overlay(独立topmost窗)同步隐藏, 防冻结帧滞留屏幕
  ReleaseCapture();
  fccExitSilenceAudio();   // (#3532) 同 force 路径: 先静音再后台清理
  { extern void unregisterScreenshotHotkey(int hotkeyId);
    unregisterScreenshotHotkey(0xFCC1); }
  upd::onAppExit();     // (#3550) 就绪更新 → 分离拉起安装 stage（本进程退出后静默安装）
  upd::requestCancel();
  watchdog::suspendMainThreadCheck();
  if (g_fccPreExitHook) {
    watchdog::extendExitGuard(5000);
    try { g_fccPreExitHook(); } catch (...) { LOGW("[退出] preExitHook异常(优雅退出路径, --lua结果可能未排干)\n"); }
    g_fccPreExitHook = nullptr;
  }
  watchdog::extendExitGuard(90000);   // 录制收尾预算
  capture::shutdownIfRecording();  // #2304: 录制中退出同步收尾(同force路径)
  watchdog::extendExitGuard(3000);
  try { settingsFlushPending(); } catch (...) { LOGW("[退出] settingsFlushPending异常(配置可能未落盘, 优雅退出路径)\n"); }
  // (#3058) .fcc容器元数据内存overlay兜底: ExitProcess前同步落盘(防丢旋转/调色等)
  watchdog::extendExitGuard(6000);
  try { fcp::flushFcpMetaWrites(5000); } catch (...) { LOGW("[退出] flushFcpMetaWrites异常(fcc元数据可能未落盘)\n"); }
  // (#3115) 优雅退出同样先回收命名 detached 线程 — ExitProcess 会跑 DLL_PROCESS_DETACH
  // 与静态析构，未 join 的线程此时访问已析构对象 = use-after-free。
  watchdog::extendExitGuard(2000);
  texUploadShutdown(1500);
  watchdog::extendExitGuard(2500);
  int thLeft = fcc::threads::joinAll(2000);
  if (thLeft > 0)
    LOGW("[退出] %d 个命名线程未在预算内退出，ExitProcess 前已detach(静态析构期风险)\n", thLeft);
  fflush(stdout);
  fflush(stderr);
#ifdef _WIN32
  ExitProcess((UINT)exitCode);
#endif
  for (;;) { /* noreturn */ }
}

// ---- #10645 用户退出前置确认: 市场下载任务进行中 → 弹窗确认 ----
// 交互路径(WM_CLOSE/键鼠exit/菜单退出)统一先过 requestAppExitConfirm():
// 无下载任务返回 true(照常退出); 有则置弹窗标记返回 false(本次不退出),
// drawExitConfirmPopup() 每帧渲染(renderer 全局弹层, 无条件调用):
//   [继续下载]=撤窗不退出; [仍然退出]=取消下载(Installing 阶段等半装
//   清理≤1.5s)→shouldExit 走正常退出链。RPC/--exit-sec/壁纸变更等程序化
//   退出不经过此门卫(自动化不被模态框挂死)。
static bool s_exitConfirmShown = false;

bool requestAppExitConfirm() {
  if (s_exitConfirmShown) return false;   // 已在询问(重复关窗/按键忽略)
  market::DlSnap ds = market::dlSnap();
  if (ds.st != market::DlSt::Working) return true;
  s_exitConfirmShown = true;
  v.needsUpdate = true;   // 唤醒空闲帧泵绘制弹窗
  return false;
}

void drawExitConfirmPopup() {
  if (!s_exitConfirmShown) return;
  market::DlSnap ds = market::dlSnap();
  // 任务已结束(完成/取消/失败) → 前提消失, 撤窗不退出(用户如需可再退出)
  if (ds.st != market::DlSt::Working) {
    s_exitConfirmShown = false;
    v.needsUpdate = true;
    return;
  }
  // 居中小窗(仅两按钮可收场; 无标题栏关闭钮=无第三条路)
  ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(),
                          ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(dpi(18), dpi(14)));
  if (ImGui::Begin(_("退出确认"), nullptr,
                   ImGuiWindowFlags_AlwaysAutoResize |
                       ImGuiWindowFlags_NoCollapse |
                       ImGuiWindowFlags_NoSavedSettings)) {
    ImGui::TextUnformatted(_("有正在下载的扩展，退出将取消下载"));
    if (!ds.repo.empty()) ImGui::TextDisabled("%s", ds.repo.c_str());
    ImGui::Dummy(ImVec2(0, dpi(4)));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, dpi(6)));
    // 等宽按钮取两文字实测最大值(长语言不截断; 窗口已AlwaysAutoResize纳入宽)
    float fpad = ImGui::GetStyle().FramePadding.x * 2.0f;
    float bw = std::max(ImGui::CalcTextSize(_("继续下载")).x,
                        ImGui::CalcTextSize(_("仍然退出")).x) + fpad;
    if (ImGui::Button(_("继续下载"), ImVec2(bw, 0))) {
      s_exitConfirmShown = false;   // 不退出, 继续下载
    }
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.4f, 0.4f, 1));
    bool exitNow = ImGui::Button(_("仍然退出"), ImVec2(bw, 0));
    ImGui::PopStyleColor();
    if (exitNow) {
      s_exitConfirmShown = false;
      // 取消+Installing 阶段半装产物清理(逐文件检查, 毫秒级; Downloading
      // 无落盘即时返回; 停滞连接最迟接收超时窗口, 超时放弃等待)
      market::cancelDownloadAndWait(1500);
      v.shouldExit = true;   // 正常退出链(主循环→配置落盘→退出)
    }
  }
  ImGui::End();
  ImGui::PopStyleVar();
}

// ============================================================================
// Right-click context menu
// ============================================================================
// External flag: set by input handler when right-click is detected
// Called from inside the main ##fcc ImGui window to open the popup properly
void settingsTryOpenContextMenu() {
  if (g_contextMenuTriggered) {
    // 快照右键菜单触发时的上下文（弹出后 hoverCurveIdx 会失效）
    s_menuCurveIdx = g_overlay.hoverCurveIdx;
    s_menuCtrlPtCurve = g_contextMenuCtrlPtCurve;
    s_menuCtrlPtAnchor = g_contextMenuCtrlPtAnchor;
    s_menuOnCtrlPt = g_contextMenuOnCtrlPt;
    // 用触发时的屏幕坐标计算归一化坐标（粘贴位置基准）
    {
      float dispW = v.baseW * v.scale;
      float dispH = v.baseH * v.scale;
      float cx = v.screenW * 0.5f + v.offsetX;
      float cy = v.screenH * 0.5f + v.offsetY;
      s_menuMouseNorm =
          screenToNormalized(ImVec2(g_contextMenuX, g_contextMenuY), cx, cy,
                             dispW, dispH, (float)v.rotation,
                             v.flipHRendered() && !editor::isEditorActive());
    }
    ImGui::OpenPopup("##ContextMenu");
    // (#2785) WARP期延迟菜单 — 固定弹在右键点击位置(ImGui popup默认
    // 弹在OpenPopup时刻鼠标处, 延迟场景鼠标可能已离开点击点)。
    // Appearing条件: 仅popup首次出现帧生效, 不干扰正常路径。
    if (g_contextMenuAtFixedPos) {
        ImGui::SetNextWindowPos(ImVec2(g_contextMenuX, g_contextMenuY),
                                ImGuiCond_Appearing);
        g_contextMenuAtFixedPos = false;
    }
    g_contextMenuTriggered = false;
  }
}

// Check if any settings UI wants to capture mouse input
bool settingsConsumesInput() {
  return s_settingsOpen || s_physicsParamsOpen || s_assocPromptOpen ||
         crashrep::isCrashReportWindowOpen();
}

// Returns true if context menu popup is currently open
static bool s_contextMenuOpen = false;

bool isContextMenuOpen() { return s_contextMenuOpen; }

bool saveCurrentToFileMetadata() {
  std::string imgPath = g_overlay.currentImage.empty()
                            ? v.images.source(v.images.currentIndex())
                            : g_overlay.currentImage;
  if (imgPath.empty())
    return false;
  bool isEmbedded = imgPath.find('#') != std::string::npos ||
                    imgPath.find("embedded://") == 0;
  if (!isEmbedded && !image_meta::supportsMetadata(imgPath) &&
      !fcp::isFccPath(imgPath))   // (#3036) .fcc工程元数据可写容器条目
    return false;
  if (isEmbedded) {
    g_overlay.saveToJson(imgPath);
    return true;
  }
  return g_overlay.saveToMetadata(imgPath);
}

// ---- "打开..."媒体文件选择对话框: 右键菜单"打开..."(默认O)与快捷键
// open_file 共用入口; 新实例打开(脱离Job避免代理连坐) ----
void openFileDialogPicker() {
#ifdef _WIN32
  std::string initDir = fileDialogInitialDir(); // 当前图片目录(主线程快照)
  std::thread([initDir]() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    wchar_t szFile[MAX_PATH] = L"";
    std::wstring initDirW;
    if (!initDir.empty()) {
        int wl = MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, nullptr, 0);
        if (wl > 1) { initDirW.resize(wl - 1);
            MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, initDirW.data(), wl); }
    }
    OwnedDialogTopmostGuard topmostGuard;  // 对话框后主窗 band 被迁移则恢复
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;  // owner=主窗: 顶置模式下对话框共享topmost band不被主窗盖住
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrInitialDir = initDirW.empty() ? nullptr : initDirW.c_str();
    ofn.lpstrFilter = L"媒体文件\0*.jpg;*.jpeg;*.png;*.gif;*.webp;*.bmp;*.tga;*.tif;*.tiff;*.ico;*.svg;*.pcx;*.cur;*.ani;*.xcur;*.ora;*.fcc;*.fbx;*.glb;*.gltf;*.crw;*.cr2;*.cr3;*.nef;*.nrw;*.arw;*.srf;*.sr2;*.dng;*.raf;*.orf;*.rw2;*.raw;*.pef;*.ptx;*.kdc;*.dcr;*.mrw;*.srw;*.x3f;*.erf;*.3fr;*.fff;*.iiq;*.rwl;*.mos;*.mp4;*.mkv;*.avi;*.mov;*.wmv;*.flv;*.webm;*.m4v;*.mpg;*.mpeg;*.ts;*.m2ts;*.3gp;*.vob;*.ogv;*.mts;*.mp3;*.flac;*.wav;*.ogg;*.oga;*.m4a;*.aac;*.opus;*.wma;*.ape;*.mka;*.aiff;*.aif;*.amr;*.mid;*.midi;*.ac3;*.dts;*.alac;*.caf;*.cue\0所有文件\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
      wchar_t absPath[MAX_PATH] = {};
      GetFullPathNameW(szFile, MAX_PATH, absPath, nullptr);
      wchar_t exePath[MAX_PATH] = {};
      GetModuleFileNameW(nullptr, exePath, MAX_PATH);
      STARTUPINFOW si = {};
      si.cb = sizeof(si);
      PROCESS_INFORMATION pi = {};
      std::wstring cmdLine = std::wstring(exePath) + L" \"" + absPath + L"\"";
      // CREATE_BREAKAWAY_FROM_JOB — 从命令行代理 fcc.exe(原 fcc_cli.exe)启动的本实例
      // 位于 KILL_ON_JOB_CLOSE 的 Job 内; 旧实例即将退出(v.shouldExit),
      // 新实例必须脱离 Job 才不会被代理的 Job 连坐杀死。本实例不经 fcc_cli
      // 启动(如双击)时不在任何 Job 中, 此标志无效果(MSDN: no effect)。
      if (CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, FALSE,
                         CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        v.shouldExit = true;
      }
    }
    CoUninitialize();
  }).detach();
#endif
}

// ---- "新建..."空白图片: 系统保存对话框(编辑器可保存格式集, 默认.fcc)
// 指定路径→创建0字节图片文件→本实例进编辑模式(0字节→1920x1080白画布) ----
// 主线程模态调用(与编辑器"另存为"同款: ModalDialogGuard代打心跳)
static void newBlankImagePicker() {
#ifdef _WIN32
  std::string outPath;
  int filterIndex = 0;
  // preferredExt=".fcc" → 默认类型FCC多层; 类型表=编辑器可保存格式集
  auto r = editor::editorSaveDialog("image", fileDialogInitialDir(), outPath,
                                    filterIndex, ".fcc");
  if (r == editor::SaveDialogResult::UnsupportedExt) {
    v.showToast(std::string(_("不支持的扩展名: ")) + outPath);
    return;
  }
  if (r != editor::SaveDialogResult::Ok) return;
  // 创建0字节文件(对话框OVERWRITEPROMPT已确认覆盖; CREATE_ALWAYS截断为0)
  HANDLE h = CreateFileW(fcc::utf8ToWide(outPath).c_str(), GENERIC_WRITE, 0,
                         nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    v.showToast(std::string(_("保存失败")) + ": " + outPath);
    return;
  }
  CloseHandle(h);
  // 打开之: 排队进编辑模式(与"编辑图片"菜单同机制, 渲染帧捡起)
  extern bool g_pendingEnterEditor;
  extern std::string g_pendingEditorPath;
  g_pendingEnterEditor = true;
  g_pendingEditorPath = outPath;
  wake::notify();   // 序14/16: pending须醒着消费(#2678)
#endif
}

// ---- "打开为图层..."图片选择对话框: 编辑器右键菜单项与快捷键
// open_as_layer(默认Shift+O)共用入口; 工作线程只入队, 主线程drain导入 ----
void openAsLayerPickerDialog() {
#ifdef _WIN32
  std::string initDir = fileDialogInitialDir(); // 当前图片目录(主线程快照)
  std::thread([initDir]() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    wchar_t szFile[MAX_PATH] = L"";
    std::wstring initDirW;
    if (!initDir.empty()) {
        int wl = MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, nullptr, 0);
        if (wl > 1) { initDirW.resize(wl - 1);
            MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, initDirW.data(), wl); }
    }
    OwnedDialogTopmostGuard topmostGuard;  // 对话框后主窗 band 被迁移则恢复
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;  // owner=主窗: 顶置模式下对话框共享topmost band不被主窗盖住
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrInitialDir = initDirW.empty() ? nullptr : initDirW.c_str();
    ofn.lpstrFilter = L"图片文件\0*.jpg;*.jpeg;*.png;*.gif;*.webp;*.bmp;*.tga;*.tif;*.tiff;*.ico;*.svg;*.pcx;*.cur;*.ani;*.xcur;*.ora;*.fcc;*.fbx;*.glb;*.gltf;*.crw;*.cr2;*.cr3;*.nef;*.nrw;*.arw;*.srf;*.sr2;*.dng;*.raf;*.orf;*.rw2;*.raw;*.pef;*.ptx;*.kdc;*.dcr;*.mrw;*.srw;*.x3f;*.erf;*.3fr;*.fff;*.iiq;*.rwl;*.mos\0所有文件\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
      int len = WideCharToMultiByte(CP_UTF8, 0, szFile, -1, nullptr, 0, nullptr, nullptr);
      std::string utf8Path(len > 0 ? len - 1 : 0, '\0');
      if (len > 1) WideCharToMultiByte(CP_UTF8, 0, szFile, -1, utf8Path.data(), len, nullptr, nullptr);
      // 工作线程只入队, 主线程drain导入(并发导入=AV卡死)
      editor::editorQueueImportPath(utf8Path);
    }
    CoUninitialize();
  }).detach();
#endif
}

// ---- 文件重命名对话框 (右键菜单"文件操作→文件改名"/快捷键 rename_file F2) ----
static bool s_renameOpen = false;
static char s_renameBuf[512] = "";
static std::string s_renameExt;     // 扩展名(含点; 展示提示用)
static std::string s_renameOldName; // 原完整文件名(展示用)
static std::string s_renameOldPath; // 原路径(排队给 processPendingRename)

void requestRenameCurrentFile() {
  if (editor::isEditorActive()) return;  // 编辑器内改名源文件易与保存冲突
  if (v.images.empty()) return;
  std::string path = v.images.source(v.images.currentIndex());
  if (path.empty() || path.rfind("embedded://", 0) == 0) return;  // 内置图不可改名
  std::filesystem::path p = utf8ToPath(path);
  std::string stem = fcc::pathToUtf8(p.stem());
  snprintf(s_renameBuf, sizeof(s_renameBuf), "%s", stem.c_str());
  s_renameExt = p.extension().string();
  s_renameOldName = fcc::pathToUtf8(p.filename());
  s_renameOldPath = path;
  s_renameOpen = true;   // 弹窗由 renderRenameDialog 在 ImGui 帧内打开
}

// 重命名对话框是否打开 — 供输入层拦截全局快捷键透传
// (Esc/Enter归对话框; 防打字时误触Del删除/exit退出等)
bool isRenameDialogOpen() { return s_renameOpen; }

// 与 renderContextMenu 同层调用(ImGui 帧内)
void renderRenameDialog() {  if (!s_renameOpen) return;
  // popup ID=窗口名hash: OpenPopup/IsPopupOpen/BeginPopupModal 必须同名
  const char *title = _("重命名文件");
  if (!ImGui::IsPopupOpen(title))
    ImGui::OpenPopup(title);
  ImGui::SetNextWindowSize(ImVec2(400, 0));
  if (ImGui::BeginPopupModal(title)) {
    // Esc取消 / Enter确定(输入框聚焦时Enter含于confirmed, 未聚焦时此处兜底)
    bool escPressed = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    bool enterPressed = ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                        ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
    ImGui::TextDisabled("%s", s_renameOldName.c_str());
    ImGui::Spacing();
    bool confirmed = false;
    ImGui::SetNextItemWidth(-1);
    confirmed = ImGui::InputText("##rename_input", s_renameBuf,
                                 sizeof(s_renameBuf),
                                 ImGuiInputTextFlags_EnterReturnsTrue) &&
                s_renameBuf[0] != '\0';
    bool illegal = s_renameBuf[0] != '\0' &&
                   (std::string(s_renameBuf).find_first_of("\\/:*?\"<>|") !=
                        std::string::npos ||
                    std::string(s_renameBuf) == "." ||
                    std::string(s_renameBuf) == "..");
    if (!s_renameExt.empty())
      ImGui::TextDisabled(_("扩展名: %s"), s_renameExt.c_str());
    if (s_renameBuf[0] == '\0') {
      ImGui::TextColored(ImVec4(1, 0.6f, 0.4f, 1), "%s", _("文件名不能为空"));
    } else if (illegal) {
      ImGui::TextColored(ImVec4(1, 0.6f, 0.4f, 1), "%s",
                         _("文件名不能包含: \\ / : * ? \" < > |"));
    }
    ImGui::Spacing();
    ImGui::Separator();
    bool okEnabled = s_renameBuf[0] != '\0' && !illegal;
    // Enter确认同受校验门禁(禁用态不拦截bool旁路)
    confirmed = confirmed && okEnabled;
    // 等宽按钮取两文字实测值(长语言不截断)
    float fpad = ImGui::GetStyle().FramePadding.x * 2.0f;
    float bw = std::max(ImGui::CalcTextSize(_("取消")).x,
                        ImGui::CalcTextSize(_("确定")).x) + fpad;
    float avail = ImGui::GetContentRegionAvail().x;
    // 按钮组居中显示(风主令): 总宽=两按钮+间距
    float total = bw * 2 + 8.0f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                         std::max(0.0f, (avail - total) * 0.5f));
    if (ImGui::Button(_("取消"), ImVec2(bw, 0)) || escPressed) {
      s_renameOpen = false;
      ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine(0, 8);
    ImGui::BeginDisabled(!okEnabled);
    if (ImGui::Button(_("确定"), ImVec2(bw, 0)) || confirmed ||
        (enterPressed && okEnabled)) {
      // 排队给主循环帧头 processPendingRename(避开渲染回调里撞 mpv)
      v.pendingRenamePath = s_renameOldPath;
      v.pendingRenameStem = s_renameBuf;
      s_renameOpen = false;
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::EndPopup();
  }
}

// (#3168 refine2 §3项11) renderContextMenu 区块函数化(#3180 commit3): 前置声明。
// openFileMenuItem lambda→ctxOpenFileMenuItem 文件级函数(menuLocked捕获→
// selfinst::g_installerMode 机械替换, 同帧值不变)。
static void ctxOpenFileMenuItem() {
  std::string sc = keybinds().shortcutForAction("open_file");
  if (sc.empty())
    sc = "O";
  if (ImGui::MenuItem(_("打开..."), sc.c_str(), false, !selfinst::g_installerMode)) {
    openFileDialogPicker();
    ImGui::CloseCurrentPopup();
  }
}

// (#3168 refine2 §3项11) 菜单项表化(#3180 commit4, 行为等价改写): label/action/
// 回退快捷键/勾选/可用态+点击动作收敛为数据行, renderCtxMenuItems 通用循环渲染
// (替代逐项手写"快捷键查询+回退+MenuItem+CloseCurrentPopup"样板)。主流程各区块
// 菜单项命中后均 CloseCurrentPopup(现状语义), 故循环统一关闭等价; ON文本模式项
// (局部物理/全图动感/微风)与排序方式子菜单结构特殊, 保留原样不表化。
struct CtxMenuItem {
    std::string label;             // 显示文本(已_()或动态拼接)
    const char* action = nullptr;  // keybind action(null=无快捷键查询)
    const char* fallbackSc = nullptr;  // 无绑定回退快捷键(null=无)
    bool selected = false;         // 勾选态
    bool enabled = true;           // 可用态
    std::function<void()> onPick;  // 点击动作(null=仅关闭)
};

static void renderCtxMenuItems(std::initializer_list<CtxMenuItem> items) {
    for (const auto& it : items) {
        std::string sc = it.action ? keybinds().shortcutForAction(it.action)
                                   : std::string();
        if (sc.empty() && it.fallbackSc) sc = it.fallbackSc;
        if (ImGui::MenuItem(it.label.c_str(), sc.empty() ? nullptr : sc.c_str(),
                            it.selected, it.enabled)) {
            if (it.onPick) it.onPick();
            ImGui::CloseCurrentPopup();
        }
    }
}

static void renderCtxEditorMenu();
static void renderCtxCtrlPtMenu();
static void renderCtxOpenNavMenu();
static void renderCtxImageDisplayMenu();
static void renderCtxVideoControlMenu();
static void renderCtxVrMenu();
static void renderCtxPhysicsMenu();
static void renderCtxUndoSaveMetaMenu();
static void renderCtxCaptureShareMenu();
static void renderCtxDesktopWallpaperMenu();
static void renderCtxFileOpsMenu();
static void renderCtxPluginMenu();
static void renderCtxSettingsExitMenu();

void renderContextMenu() {
  bool isVid = v.isVideo || v.isAnimatedGif;
  // 3D模型查看模式(fbx_player)不支持特效 — 特效菜单项与视频模式同款隐藏
  bool isFbx = v.fbxPlayer.isLoaded() || v.pendingFbxLoad;
  // (#11330风主令) 安装/分享程序版: 只读展示分享内容 — 打开/导航/编辑/
  // 截屏录屏/文件操作/设置等菜单项禁用变灰(分享体验与安装向导不受扰)。
  const bool menuLocked = selfinst::g_installerMode;

  // 右键菜单样式：更大内边距+紧凑间距，参考专业看图软件
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 8.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12.0f, 5.0f));
  if (ImGui::BeginPopup("##ContextMenu")) {
    s_contextMenuOpen = true;


    if (editor::isEditorActive()) {
      renderCtxEditorMenu();
      ImGui::EndPopup();
      ImGui::PopStyleVar(2);
      return;
    }

    // ========================================================================
    // 精简右键菜单: 线框编辑模式下右键点击控制点时显示
    // ========================================================================
    if (s_menuOnCtrlPt && g_overlay.visible) {
      renderCtxCtrlPtMenu();
      ImGui::EndPopup();
      ImGui::PopStyleVar(2);
      return;
    }

    renderCtxOpenNavMenu();
    renderCtxImageDisplayMenu();
    renderCtxVideoControlMenu();
    renderCtxVrMenu();
    renderCtxPhysicsMenu();
    renderCtxUndoSaveMetaMenu();
    renderCtxCaptureShareMenu();
    renderCtxDesktopWallpaperMenu();
    renderCtxFileOpsMenu();
    renderCtxPluginMenu();
    renderCtxSettingsExitMenu();

    ImGui::EndPopup();
  } else {
    s_contextMenuOpen = false;
  }
  ImGui::PopStyleVar(2);

  // Auto-save config if toggled from context menu persists via the per-frame
  // settingsTick() in renderer.cpp (500ms throttle).
}

// (#3168 refine2 §3项11) renderContextMenu 区块函数化(#3180 commit3):
// 编辑器/精简菜单分支与主流程各区块拆独立小函数(定义于下方); 分支尾
// EndPopup/PopStyleVar/return 搬入外壳壳内(执行顺序不变); 收尾段自原函数尾
// 前移至此。区块内 v/isVid/isFbx/menuLocked 局部变量→子函数内重算。
static void renderCtxEditorMenu() {
    // ========================================================================
    // 编辑器模式: 显示编辑器专属右键菜单
    // ========================================================================
      auto& ectx = editor::editorCtx();
      // 控制点右键菜单(与下方线框操作分支同条件): 隐藏文件级菜单项
      const bool onCtrlPtMenu = s_menuOnCtrlPt && g_overlay.visible;
      if (!onCtrlPtMenu) {
        // 编辑器模式右键菜单顶部也显示"打开..."
        ctxOpenFileMenuItem();
        // "打开作为图层..."：选择图片文件插入为图层（支持动画多帧）;
        // 快捷键 open_as_layer(默认Shift+O, 可改绑)
        {
          std::string scLayer = keybinds().shortcutForAction("open_as_layer");
          if (scLayer.empty())
            scLayer = "Shift+O";
          if (ImGui::MenuItem(_("打开为图层..."), scLayer.c_str())) {
            openAsLayerPickerDialog();
            ImGui::CloseCurrentPopup();
          }
        }
        // (#2957) 画布旋转/翻转(文档级标记, 全页统一; 渲染GPU侧变换, 数据不动):
        // R=顺时针90°(默认), Shift+H/V=水平/垂直翻转, Shift+R=复位 — 均可改绑
        {
          std::string scRot = keybinds().shortcutForAction("editor_canvas_rotate");
          if (ImGui::MenuItem(_("旋转画布90°"), scRot.empty() ? nullptr : scRot.c_str())) {
            editor::editorCanvasRotateCW();
            v.needsUpdate = true;
          }
          std::string scFH = keybinds().shortcutForAction("editor_canvas_flip_h");
          if (ImGui::MenuItem(_("水平翻转画布"), scFH.empty() ? nullptr : scFH.c_str())) {
            editor::editorCanvasFlipH();
            v.needsUpdate = true;
          }
          std::string scFV = keybinds().shortcutForAction("editor_canvas_flip_v");
          if (ImGui::MenuItem(_("垂直翻转画布"), scFV.empty() ? nullptr : scFV.c_str())) {
            editor::editorCanvasFlipV();
            v.needsUpdate = true;
          }
          std::string scRst = keybinds().shortcutForAction("editor_canvas_orient_reset");
          if (ImGui::MenuItem(_("画布旋转/翻转复位"),
                              scRst.empty() ? nullptr : scRst.c_str(), false,
                              !ectx.canvasOrientIsDefault())) {
            editor::editorCanvasResetOrient();
            v.needsUpdate = true;
          }
        }
        ImGui::Separator();
      }

      // 编辑器模式下右键点击贝塞尔控制点: 显示曲线操作菜单
      if (s_menuOnCtrlPt && g_overlay.visible) {
        bool onCurve = (s_menuCurveIdx >= 0 &&
                        s_menuCurveIdx < (int)g_overlay.currentCurves().size());
        // 反相/反选: 放在菜单顶部
        std::string scInvertCurve = keybinds().shortcutForAction("editor_invert_curve");
        if (ImGui::MenuItem(_("反相"), scInvertCurve.c_str(), false, onCurve)) {
          g_overlay.currentCurves()[s_menuCurveIdx].inverted =
              !g_overlay.currentCurves()[s_menuCurveIdx].inverted;
          editor::editorNotifyCurveModifiedForHistory();
          v.needsUpdate = true; ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("反选"), nullptr, false, onCurve)) {
          bool curInverted = g_overlay.currentCurves()[s_menuCurveIdx].inverted;
          BezierCurve fullRect = makeRectCurve({{0,0},{1,0},{1,1},{0,1}});
          fullRect.inverted = curInverted;
          g_overlay.currentCurves().push_back(std::move(fullRect));
          g_overlay.currentCurves()[s_menuCurveIdx].inverted = !curInverted;
          g_overlay.save(g_overlay.currentImage);
          g_overlay.resetInteraction();
          editor::editorNotifyCurveModifiedForHistory();
          v.needsUpdate = true; ImGui::CloseCurrentPopup();
        }
        ImGui::Separator();
        // 内部剪贴板 或 系统剪贴板线框格式(跨fcc进程复制)
        bool hasClipboard = !g_overlay.clipboard.empty() || curvesInSystemClipboard();
        std::string scCopy = keybinds().shortcutForAction("copy_curve");
        std::string scCut = keybinds().shortcutForAction("cut_curve");
        std::string scPaste = keybinds().shortcutForAction("paste_curve");
        std::string scDelCurve = keybinds().shortcutForAction("delete_curve");
        // 自动匹配轮廓 — 打开参数调节窗口(动态精细调节, 复制曲线上方;
        // 热键Shift+A为直接匹配不弹面板)
        std::string afLabel = std::string(_("自动匹配轮廓")) + "...";
        std::string afSc = keybinds().shortcutForAction("auto_fit_contour");
        if (ImGui::MenuItem(afLabel.c_str(), afSc.empty() ? nullptr : afSc.c_str(), false, onCurve)) {
          int fr = s_ac_openAutoFitWindow(s_menuCurveIdx);
          if (fr != 1)
            v.showToast(_("图像像素不可用"));
          g_overlay.resetInteraction();
          ImGui::CloseCurrentPopup();
        }
        // (#2789/#13671) 分离线框: 当前线框拆为独立线框图层并单独选中
        // (已独占图层则仅单独选中该图层) — 复制曲线上方; 热键Shift+S(可自定义)
        std::string scSep = keybinds().shortcutForAction("separate_curve");
        if (ImGui::MenuItem(_("分离线框"), scSep.empty() ? nullptr : scSep.c_str(), false, onCurve)) {
          int sep = editor::editorSeparateCurve(s_menuCurveIdx);
          if (sep == 2) {
            v.showToast(_("线框已分离为独立图层"));
            editor::editorNotifyCurveModifiedForHistory();
          } else if (sep == 1) {
            v.showToast(_("已单独选中该线框图层"));
          } else if (sep == 0) {
            v.showToast(_("该线框图层不支持分离"));
          } else {
            v.showToast(_("线框未关联线框图层"));
          }
          v.needsUpdate = true;
          ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("复制曲线"), scCopy.c_str(), false, onCurve)) {
          g_overlay.copyCurves(); v.showToast(_("已复制曲线")); ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("剪切曲线"), scCut.c_str(), false, onCurve)) {
          g_overlay.cutCurves(); v.showToast(_("已剪切曲线")); v.needsUpdate = true;
          editor::editorNotifyCurveModifiedForHistory();
          ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("粘贴曲线"), scPaste.c_str(), false, hasClipboard)) {
          if (g_overlay.pasteCurves(s_menuMouseNorm)) {
            v.showToast(_("已粘贴曲线")); v.needsUpdate = true;
            editor::editorNotifyCurveModifiedForHistory();
          }
          ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("删除曲线"), scDelCurve.c_str(), false, onCurve)) {
          g_overlay.deleteCurve(s_menuCurveIdx); v.showToast(_("曲线已删除")); v.needsUpdate = true;
          editor::editorNotifyCurveModifiedForHistory();
          ImGui::CloseCurrentPopup();
        }
        // 控制点操作 (需要锚点索引)
        {
          bool onCtrlPt = onCurve && s_menuCtrlPtAnchor >= 0 &&
                          s_menuCtrlPtAnchor < (int)g_overlay.currentCurves()[s_menuCurveIdx].anchors.size();
          // (#2853) 截断线框: 控制点处复制一份该点为首尾端点(互不连接) —
          // 闭合线框→非闭合曲线; 非闭合曲线→两段。默认J键(可自定义)
          {
            std::string scSever = keybinds().shortcutForAction("sever_curve");
            if (ImGui::MenuItem(_("截断线框"), scSever.empty() ? nullptr : scSever.c_str(), false, onCtrlPt)) {
              int r = editor::editorSeverCurveAtAnchor(s_menuCtrlPtCurve, s_menuCtrlPtAnchor);
              if (r == 2) v.showToast(_("曲线已拆为两段"));
              else if (r == 1) v.showToast(_("线框已截断"));
              else if (r == -2) v.showToast(_("该图层已锁定，无法截断"));
              else if (r == 0) v.showToast(_("端点无法截断"));
              v.needsUpdate = true;
              ImGui::CloseCurrentPopup();
            }
          }
          std::string scDelPt = keybinds().shortcutForAction("delete_ctrl_point");
          std::string scDupPt = keybinds().shortcutForAction("duplicate_ctrl_point");
          if (ImGui::MenuItem(_("删除控制点"), scDelPt.c_str(), false, onCtrlPt)) {
            if (deleteCtrlPointWarpCursor(s_menuCtrlPtCurve, s_menuCtrlPtAnchor)) {
              v.needsUpdate = true;
              // 编辑器模式: pending由per-frame curve-layer sync消费(统一历史)
              editor::editorNotifyCurveModifiedForHistory();
            }
            ImGui::CloseCurrentPopup();
          }
          if (ImGui::MenuItem(_("添加控制点"), scDupPt.c_str(), false, onCtrlPt)) {
            if (g_overlay.duplicateControlPoint(s_menuCtrlPtCurve, s_menuCtrlPtAnchor)) {
              v.needsUpdate = true;
              editor::editorNotifyCurveModifiedForHistory();
            }
            ImGui::CloseCurrentPopup();
          }
          // 线框合并 — 同类型(objectKind+inverted)重叠线框并集为单条
          // (自动删除被吸收线框/重建控制点; 属性继承被点线框)
          // (#2778) 编辑器模式: 仅已选中且未锁定的线框图层内的线框参与
          {
            std::string scM = keybinds().shortcutForAction("merge_overlapping_curves");
            // (#14734) H/X仅支持闭合线框(开放曲线置灰)
            bool mergeOk = onCtrlPt && !g_overlay.currentCurves()[s_menuCtrlPtCurve].open;
            if (ImGui::MenuItem(_("线框合并"), scM.empty() ? nullptr : scM.c_str(), false, mergeOk)) {
              std::vector<uint8_t> scopeMask;
              const std::vector<uint8_t>* allowed = nullptr;
              int hostLayerIdx = -1;
              bool inScope = true;
              if (editor::isEditorActive()) {
                inScope = editor::editorCurveScopeMask(s_menuCtrlPtCurve, scopeMask, &hostLayerIdx);
                if (inScope) allowed = &scopeMask;
                else v.showToast(_("仅对已选中且未锁定的线框图层生效"));
              }
              if (inScope) {
                std::vector<BezierCurve> beforeCurves = g_overlay.currentCurves();
                int merged = curveMergeOverlapping(g_overlay.currentCurves(), s_menuCtrlPtCurve, allowed);
                if (merged > 0) {
                  // (#2778) 合并结果直接落地(宿主层并集+被吸收删除+关联继承)
                  if (editor::isEditorActive() && hostLayerIdx >= 0)
                    editor::editorApplyCurveMergeResult(beforeCurves, g_overlay.currentCurves(),
                                                        s_menuCtrlPtCurve, hostLayerIdx);
                  g_overlay.save(g_overlay.currentImage);
                  g_overlay.resetInteraction();
                  editor::editorNotifyCurveModifiedForHistory();
                  v.showToast(_("线框已合并")); v.needsUpdate = true;
                } else if (merged == 0) {
                  v.showToast(_("无重叠线框"));
                }
              }
              ImGui::CloseCurrentPopup();
            }
          }
          // 线框去重 — 其余线框裁掉与本线框的重叠部分(自身不变,
          // 精确匹配范围; 完全覆盖→删除, 分裂→多条, 必要时自动添加控制点)
          {
            std::string scD = keybinds().shortcutForAction("dedup_overlapping_curves");
            // (#14734) H/X仅支持闭合线框(开放曲线置灰)
            bool dedupOk = onCtrlPt && !g_overlay.currentCurves()[s_menuCtrlPtCurve].open;
            if (ImGui::MenuItem(_("线框去重"), scD.empty() ? nullptr : scD.c_str(), false, dedupOk)) {
              std::vector<uint8_t> scopeMask;
              const std::vector<uint8_t>* allowed = nullptr;
              bool inScope = true;
              if (editor::isEditorActive()) {
                inScope = editor::editorCurveScopeMask(s_menuCtrlPtCurve, scopeMask);
                if (inScope) allowed = &scopeMask;
                else v.showToast(_("仅对已选中且未锁定的线框图层生效"));
              }
              if (inScope) {
                int deduped = curveDedupOverlapping(g_overlay.currentCurves(), s_menuCtrlPtCurve, allowed);
                if (deduped > 0) {
                  g_overlay.save(g_overlay.currentImage);
                  g_overlay.resetInteraction();
                  editor::editorNotifyCurveModifiedForHistory();
                  v.showToast(_("线框已去重")); v.needsUpdate = true;
                } else if (deduped == 0) {
                  v.showToast(_("无重叠线框"));
                }
              }
              ImGui::CloseCurrentPopup();
            }
          }
        }
        ImGui::Separator();
      }

      // 存在可见线框, 且鼠标不在控制点上: 显示选区像素操作
      if (!s_menuOnCtrlPt && g_overlay.visible) {
        bool hasSel = ectx.selection.hasSelection();
        if (ImGui::MenuItem(_("复制"), keybinds().shortcutForAction("copy_curve").c_str(), false, hasSel)) {
          if (editor::editorCopySelection()) { v.showToast(_("已复制选区")); }
          ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("剪切"), keybinds().shortcutForAction("cut_curve").c_str(), false, hasSel)) {
          if (editor::editorCutSelection()) { v.showToast(_("已剪切选区")); v.needsUpdate = true; }
          ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("粘贴"), keybinds().shortcutForAction("paste_curve").c_str(), false, editor::editorHasClipboardData())) {
          if (editor::editorPasteSelection()) { v.showToast(_("已粘贴")); v.needsUpdate = true; }
          ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("删除"), keybinds().shortcutForAction("editor_delete_sel").c_str(), false, hasSel)) {
          editor::editorDeleteSelection();
          v.needsUpdate = true;
          ImGui::CloseCurrentPopup();
        }
        ImGui::Separator();
      }

      // 统一保存: 保存=源路径填入工具面板输入框+异步保存; 另存为=走工具面板保存按钮
      if (!onCtrlPtMenu) {
        if (ImGui::MenuItem(_("保存"), keybinds().shortcutForAction("save_to_metadata").c_str()))
          editor::editorUnifiedSave(ectx.sourceImagePath);
        if (ImGui::MenuItem(_("另存为..."), keybinds().shortcutForAction("save_image").c_str()))
          editor::editorUnifiedSave(std::string());
        ImGui::Separator();
      }
      if (ImGui::MenuItem(_("撤销"), keybinds().shortcutForAction("undo").c_str(), nullptr, editor::canUndo())) editor::undoHistory();
      if (ImGui::MenuItem(_("重做"), keybinds().shortcutForAction("redo").c_str(), nullptr, editor::canRedo())) editor::redoHistory();
      // "删除全部线框"仅在控制点右键菜单中显示
      if (s_menuOnCtrlPt && g_overlay.visible) {
        if (ImGui::MenuItem(_("删除全部线框"), nullptr, false, !g_overlay.currentCurves().empty())) {
          g_overlay.deleteCurrentCurves(); v.showToast(_("所有曲线已删除")); v.needsUpdate = true;
          editor::editorNotifyCurveModifiedForHistory();
          ImGui::CloseCurrentPopup();
        }
      }
      ImGui::Separator();
      if (ImGui::BeginMenu(_("工具"))) {
        const char* toolNames[] = {_("画笔"),_("橡皮擦"),_("填充"),_("渐变"),_("文字"),_("取色器"),
                                   _("魔术棒"),_("图层编辑"),_("平移")};
        editor::Tool tools[] = {editor::Tool::Brush,editor::Tool::Eraser,editor::Tool::Fill,editor::Tool::Gradient,
                                editor::Tool::Text,editor::Tool::Eyedropper,
                                editor::Tool::SelectMagic,editor::Tool::Move,editor::Tool::Hand};
        // 右侧快捷键: 键鼠设置中注册的工具动作 (文字无默认绑定)
        const char* toolActions[] = {"editor_tool_brush","editor_tool_eraser","editor_tool_fill",
                                     "editor_tool_gradient",nullptr,"editor_tool_eyedropper",
                                     "editor_tool_magic","editor_tool_move","editor_tool_hand"};
        for (int i = 0; i < 9; i++) {
          std::string toolSc = toolActions[i] ? keybinds().shortcutForAction(toolActions[i]) : std::string();
          if (ImGui::MenuItem(toolNames[i], toolSc.empty() ? nullptr : toolSc.c_str(), ectx.currentTool == tools[i]))
            ectx.currentTool = tools[i];
        }
        ImGui::EndMenu();
      }
      ImGui::Separator();
      if (ImGui::MenuItem(_("全选"), keybinds().shortcutForAction("editor_select_all").c_str())) {
        // 全选 = 生成全图矩形线框 (覆盖整个图像的4角矩形curve)
        g_overlay.currentCurves().push_back(makeRectCurve({{0,0},{1,0},{1,1},{0,1}}));
        g_overlay.save(g_overlay.currentImage);
        g_overlay.resetInteraction();
        ectx.selection.selectAll(ectx.canvasW, ectx.canvasH);
        v.needsUpdate = true;
      }
      ImGui::Separator();
      if (ImGui::MenuItem(_("退出编辑器"), keybinds().shortcutForAction("edit_image").c_str())) { editor::requestExitEditor(); }
  }

static void renderCtxCtrlPtMenu() {
      bool onCurve = (s_menuCurveIdx >= 0 &&
                      s_menuCurveIdx < (int)g_overlay.currentCurves().size());
      // 内部剪贴板 或 系统剪贴板线框格式(跨fcc进程复制)
      bool hasClipboard = !g_overlay.clipboard.empty() || curvesInSystemClipboard();

      // 线框设置
      {
        std::string cpSc = keybinds().shortcutForAction("edit_curve_physics");
        bool localSelected =
            isCurvePhysicsOpen() && curvePhysicsCurveIdx() == s_menuCtrlPtCurve;
        if (ImGui::MenuItem(_("线框设置"), cpSc.empty() ? nullptr : cpSc.c_str(),
                            localSelected, s_menuCtrlPtCurve >= 0)) {
          toggleCurvePhysicsParams(s_menuCtrlPtCurve);
          ImGui::CloseCurrentPopup();
        }
      }
      ImGui::Separator();
      // 自动匹配轮廓 — 打开参数调节窗口(动态精细调节, 复制曲线上方;
      // 热键Shift+A为直接匹配不弹面板)
      std::string afLabel2 = std::string(_("自动匹配轮廓")) + "...";
      {
        std::string scAf = keybinds().shortcutForAction("auto_fit_contour");
        if (ImGui::MenuItem(afLabel2.c_str(), scAf.empty() ? nullptr : scAf.c_str(), false, onCurve)) {
          int fr = s_ac_openAutoFitWindow(s_menuCurveIdx);
          if (fr != 1)
            v.showToast(_("图像像素不可用"));
          g_overlay.resetInteraction();
          ImGui::CloseCurrentPopup();
        }
      }
      {
        std::string sc = keybinds().shortcutForAction("copy_curve");
        if (sc.empty())
          sc = "Ctrl+C";
        if (ImGui::MenuItem(_("复制曲线"), sc.c_str(), false, onCurve)) {
          g_overlay.copyCurves();
          v.showToast(_("已复制曲线"));
          ImGui::CloseCurrentPopup();
        }
      }
      {
        std::string sc = keybinds().shortcutForAction("cut_curve");
        if (sc.empty())
          sc = "Ctrl+X";
        if (ImGui::MenuItem(_("剪切曲线"), sc.c_str(), false, onCurve)) {
          g_overlay.cutCurves();
          v.showToast(_("已剪切曲线"));
          v.needsUpdate = true;
          ImGui::CloseCurrentPopup();
        }
      }
      {
        std::string sc = keybinds().shortcutForAction("paste_curve");
        if (sc.empty())
          sc = "Ctrl+V";
        if (ImGui::MenuItem(_("粘贴曲线"), sc.c_str(), false, hasClipboard)) {
          if (g_overlay.pasteCurves(s_menuMouseNorm)) {
            v.showToast(_("已粘贴曲线"));
            v.needsUpdate = true;
          }
          ImGui::CloseCurrentPopup();
        }
      }
      {
        std::string sc = keybinds().shortcutForAction("delete_curve");
        if (sc.empty())
          sc = "Shift+D";
        if (ImGui::MenuItem(_("删除曲线"), sc.c_str(), false, onCurve)) {
          g_overlay.deleteCurve(s_menuCurveIdx);
          v.showToast(_("曲线已删除"));
          v.needsUpdate = true;
          ImGui::CloseCurrentPopup();
        }
      }
      // 控制点操作
      {
        bool onCtrlPt = onCurve && s_menuCtrlPtAnchor >= 0 &&
                        s_menuCtrlPtAnchor < (int)g_overlay.currentCurves()[s_menuCurveIdx].anchors.size();
        // (#2853) 截断线框: 控制点处复制一份该点为首尾端点(互不连接) —
        // 闭合线框→非闭合曲线; 非闭合曲线→两段。默认J键(可自定义)
        {
          std::string scSever = keybinds().shortcutForAction("sever_curve");
          if (scSever.empty())
            scSever = "J";
          if (ImGui::MenuItem(_("截断线框"), scSever.c_str(), false, onCtrlPt)) {
            int r = g_overlay.severCurveAtAnchor(s_menuCtrlPtCurve, s_menuCtrlPtAnchor);
            if (r == 1) v.showToast(_("线框已截断"));
            else if (r == 2) v.showToast(_("曲线已拆为两段"));
            else v.showToast(_("端点无法截断"));
            v.needsUpdate = true;
            ImGui::CloseCurrentPopup();
          }
        }
        {
          std::string scDelPt = keybinds().shortcutForAction("delete_ctrl_point");
          if (scDelPt.empty())
            scDelPt = "D";
          if (ImGui::MenuItem(_("删除控制点"), scDelPt.c_str(), false, onCtrlPt)) {
            if (deleteCtrlPointWarpCursor(s_menuCtrlPtCurve, s_menuCtrlPtAnchor)) {
              v.needsUpdate = true;
            }
            ImGui::CloseCurrentPopup();
          }
        }
        {
          std::string scDupPt = keybinds().shortcutForAction("duplicate_ctrl_point");
          if (scDupPt.empty())
            scDupPt = "A";
          if (ImGui::MenuItem(_("添加控制点"), scDupPt.c_str(), false, onCtrlPt)) {
            if (g_overlay.duplicateControlPoint(s_menuCtrlPtCurve, s_menuCtrlPtAnchor)) {
              v.needsUpdate = true;
            }
            ImGui::CloseCurrentPopup();
          }
          // 线框合并 — 同类型(objectKind+inverted)重叠线框并集为单条
          // (自动删除被吸收线框/重建控制点; 属性继承被点线框; 有变化才快照)
          // (#2778) 编辑器模式: 仅已选中且未锁定的线框图层内的线框参与
          {
            std::string scM = keybinds().shortcutForAction("merge_overlapping_curves");
            if (scM.empty())
              scM = "H";
            // (#14734) H/X仅支持闭合线框(开放曲线置灰)
            bool mergeOk = onCtrlPt && !g_overlay.currentCurves()[s_menuCtrlPtCurve].open;
            if (ImGui::MenuItem(_("线框合并"), scM.c_str(), false, mergeOk)) {
              std::vector<uint8_t> scopeMask;
              const std::vector<uint8_t>* allowed = nullptr;
              int hostLayerIdx = -1;
              bool inScope = true;
              if (editor::isEditorActive()) {
                inScope = editor::editorCurveScopeMask(s_menuCtrlPtCurve, scopeMask, &hostLayerIdx);
                if (inScope) allowed = &scopeMask;
                else v.showToast(_("仅对已选中且未锁定的线框图层生效"));
              }
              if (inScope) {
                std::vector<BezierCurve> beforeCurves = g_overlay.currentCurves();
                int merged = curveMergeOverlapping(g_overlay.currentCurves(), s_menuCtrlPtCurve, allowed);
                if (merged > 0) {
                  // (#2778) 合并结果直接落地(宿主层并集+被吸收删除+关联继承)
                  if (editor::isEditorActive() && hostLayerIdx >= 0)
                    editor::editorApplyCurveMergeResult(beforeCurves, g_overlay.currentCurves(),
                                                        s_menuCtrlPtCurve, hostLayerIdx);
                  g_overlay.save(g_overlay.currentImage);
                  g_overlay.resetInteraction();
                  v.showToast(_("线框已合并"));
                  v.needsUpdate = true;
                } else if (merged == 0) {
                  v.showToast(_("无重叠线框"));
                }
              }
              ImGui::CloseCurrentPopup();
            }
          }
          // 线框去重 — 其余线框裁掉与本线框的重叠部分(自身不变,
          // 精确匹配范围; 完全覆盖→删除, 分裂→多条, 必要时自动添加控制点)
          {
            std::string scD = keybinds().shortcutForAction("dedup_overlapping_curves");
            if (scD.empty())
              scD = "X";
            // (#14734) H/X仅支持闭合线框(开放曲线置灰)
            bool dedupOk = onCtrlPt && !g_overlay.currentCurves()[s_menuCtrlPtCurve].open;
            if (ImGui::MenuItem(_("线框去重"), scD.c_str(), false, dedupOk)) {
              std::vector<uint8_t> scopeMask;
              const std::vector<uint8_t>* allowed = nullptr;
              bool inScope = true;
              if (editor::isEditorActive()) {
                inScope = editor::editorCurveScopeMask(s_menuCtrlPtCurve, scopeMask);
                if (inScope) allowed = &scopeMask;
                else v.showToast(_("仅对已选中且未锁定的线框图层生效"));
              }
              if (inScope) {
                int deduped = curveDedupOverlapping(g_overlay.currentCurves(), s_menuCtrlPtCurve, allowed);
                if (deduped > 0) {
                  g_overlay.save(g_overlay.currentImage);
                  g_overlay.resetInteraction();
                  v.showToast(_("线框已去重"));
                  v.needsUpdate = true;
                } else if (deduped == 0) {
                  v.showToast(_("无重叠线框"));
                }
              }
              ImGui::CloseCurrentPopup();
            }
          }
        }
      }
      ImGui::Separator();
      {
        std::string sc = keybinds().shortcutForAction("undo");
        if (sc.empty())
          sc = "Ctrl+Z";
        if (ImGui::MenuItem(_("撤销"), sc.c_str())) {
          if (g_overlay.undo()) {
            v.showToast(_("撤销"));
            v.needsUpdate = true;
          }
          ImGui::CloseCurrentPopup();
        }
      }
      {
        std::string sc = keybinds().shortcutForAction("redo");
        if (sc.empty())
          sc = "Ctrl+Y";
        if (ImGui::MenuItem(_("重做"), sc.c_str())) {
          if (g_overlay.redo()) {
            v.showToast(_("重做"));
            v.needsUpdate = true;
          }
          ImGui::CloseCurrentPopup();
        }
      }
      ImGui::Separator();
      if (ImGui::MenuItem(_("删除全部线框"), nullptr, false, !g_overlay.currentCurves().empty())) {
        g_overlay.deleteCurrentCurves(); v.showToast(_("所有曲线已删除")); v.needsUpdate = true; ImGui::CloseCurrentPopup();
      }
      ImGui::Separator();
      // 保存到文件元数据
      {
        std::string imgPath = g_overlay.currentImage.empty()
                                  ? v.images.source(v.images.currentIndex())
                                  : g_overlay.currentImage;
        bool isEmbedded = imgPath.find('#') != std::string::npos ||
                          imgPath.find("embedded://") == 0;
        bool canSaveMeta = !imgPath.empty();
        if (!isEmbedded)
          canSaveMeta = canSaveMeta && (image_meta::supportsMetadata(imgPath) ||
                                        fcp::isFccPath(imgPath));   // (#3036) .fcc可写容器元数据
        std::string metaSc = keybinds().shortcutForAction("save_to_metadata");
        if (metaSc.empty())
          metaSc = "Ctrl+Shift+S";
        if (ImGui::MenuItem(_("保存到文件元数据"), metaSc.c_str(), false,
                            canSaveMeta)) {
          if (saveCurrentToFileMetadata()) {
            v.showToast(_("已保存到文件元数据"));
          } else {
            v.showToast(_("保存失败"));
          }
          ImGui::CloseCurrentPopup();
        }
      }
      ImGui::Separator();
      {
        std::string sc = keybinds().shortcutForAction("toggle_overlay");
        if (sc.empty())
          sc = "B";
        if (ImGui::MenuItem(_("退出区域编辑"), sc.c_str())) {
          toggleOverlayWithResident();
          ImGui::CloseCurrentPopup();
        }
      }
  }

static void renderCtxOpenNavMenu() {
  const bool menuLocked = selfinst::g_installerMode;
  const bool isVid = v.isVideo || v.isAnimatedGif;
  const bool isFbx = v.fbxPlayer.isLoaded() || v.pendingFbxLoad;
    // ---- 打开文件 + 编辑图片（菜单顶部，所有模式） ----
    // "打开..."始终显示
    ctxOpenFileMenuItem();
    // (#3044) "新建..."仅无参数启动(内嵌出厂图)时显示, 位于"打开..."下方:
    // 系统保存对话框指定路径→创建0字节图片文件(默认.fcc)→进编辑模式白画布
    if (v.embeddedDisplay) {
      if (ImGui::MenuItem(_("新建..."), nullptr, false, !menuLocked)) {
        newBlankImagePicker();
        ImGui::CloseCurrentPopup();
      }
    }
    // "编辑图片"仅在静态图片模式（非embedded/非视频/非音乐/非3D模型）显示
    // (#2636) 3D模型查看模式隐藏 — 照片编辑器不支持3D模型文件
    // (#2974需求变更) webm=动画视频同gif可进编辑(帧图层组); 其余视频仍隐藏
    bool menuWebmEditable = false;
    if (isVid) {
      std::string msrc = v.images.source(v.images.currentIndex());
      if (!msrc.empty()) {
        auto mdot = msrc.find_last_of('.');
        if (mdot != std::string::npos) {
          std::string mlext = msrc.substr(mdot);
          for (auto& c : mlext) c = (char)tolower(c);
          menuWebmEditable = (mlext == ".webm");
        }
      }
    }
    if ((!isVid || menuWebmEditable) && !isFbx && !v.isMusic && v.dimsLoaded &&
        !v.embeddedDisplay) {
      if (ImGui::MenuItem(_("编辑图片"), keybinds().shortcutForAction("edit_image").c_str())) {
        extern bool g_pendingEnterEditor;
        extern std::string g_pendingEditorPath;
        g_pendingEnterEditor = true;
        g_pendingEditorPath = v.images.source(v.images.currentIndex());
        wake::notify();   // 序14/16: pending须醒着消费(#2678)
        ImGui::CloseCurrentPopup();
      }
    }
    ImGui::Separator();

    // ---- 导航 ----
    {
      // 音乐模式下显示封面切换快捷键，普通模式显示图片切换快捷键
      if (v.isMusic) {
        std::string sc = keybinds().shortcutForAction("music_next_cover");
        if (sc.empty()) sc = "Ctrl+Shift+→";
        if (ImGui::MenuItem(_("下一张"), sc.c_str(), false, !menuLocked)) {
          navigateMusicCover(1);
          ImGui::CloseCurrentPopup();
        }
      } else {
        std::string sc = keybinds().shortcutForAction("next_image");
        if (sc.empty())
          sc = "→";
        if (ImGui::MenuItem(_("下一张"), sc.c_str(), false, !menuLocked)) {
          showImageSkipSmall(1);
          ImGui::CloseCurrentPopup();
        }
      }
    }
    {
      if (v.isMusic) {
        std::string sc = keybinds().shortcutForAction("music_prev_cover");
        if (sc.empty()) sc = "Ctrl+Shift+←";
        if (ImGui::MenuItem(_("上一张"), sc.c_str(), false, !menuLocked)) {
          navigateMusicCover(-1);
          ImGui::CloseCurrentPopup();
        }
      } else {
        std::string sc = keybinds().shortcutForAction("prev_image");
        if (sc.empty())
          sc = "←";
        if (ImGui::MenuItem(_("上一张"), sc.c_str(), false, !menuLocked)) {
          showImageSkipSmall(-1);
          ImGui::CloseCurrentPopup();
        }
      }
    }
  }

static void renderCtxImageDisplayMenu() {
    ImGui::Separator();
    // ---- 图片显示（子菜单; 含旋转缩放与显示开关） ----
    if (ImGui::BeginMenu(_("图片显示"))) {
      {
        std::string sc = keybinds().shortcutForAction("rotate_right");
        if (sc.empty())
          sc = "R";
        if (ImGui::MenuItem(_("顺时针旋转90°"), sc.c_str())) {
          rotateBy90(90.0f);
          ImGui::CloseCurrentPopup();
        }
      }
      {
        std::string sc = keybinds().shortcutForAction("rotate_cw_1");
        if (sc.empty())
          sc = "Shift+R";
        // (#2665风主令定案) 直通期本libmpv硬解nv12不支持任意角旋转(autorotate
        // "not supported"铁证) → 任意角菜单项置灰禁用; 热键经smoothRotateTo
        // wid分支no-op拦截; 开直通沿任意角自动吸附标准角度(见toggle内核)
        if (ImGui::MenuItem(_("顺时针旋转1°"), sc.c_str(),
                            false, !(v.isVideo && media::widEmbed()))) {
          rotateBy(1.0f);
          int rotVal = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
          std::string rotKey = v.isMusic
                                   ? g_overlay.currentImage
                                   : v.images.source(v.images.currentIndex());
          v.imageRotations[rotKey] = rotVal;
          std::string normSrc = rotKey;
          for (auto &c : normSrc)
            if (c == '\\')
              c = '/';
          v.imageRotations[normSrc] = rotVal;
          g_overlay.save(g_overlay.currentImage);
          ImGui::CloseCurrentPopup();
        }
      }
      // 左右翻转开关 — 图片/动画/视频水平镜像显示, 持久化到图片.fcc.json
      // (#2665风主令) wid直通期翻转无效(mpv fliph不生效) → 置灰禁用
      if (ImGui::MenuItem(_("左右翻转"), nullptr, v.flipH,
                          !(v.isVideo && media::widEmbed()))) {
        toggleFlipH();
        ImGui::CloseCurrentPopup();
      }
      ImGui::Separator();
      {
        std::string sc = keybinds().shortcutForAction("zoom_in");
        if (sc.empty())
          sc = "+";
        if (ImGui::MenuItem(_("放大"), sc.c_str())) {
          applyZoomFactor(g_config.keyboardZoomFactor);
          ImGui::CloseCurrentPopup();
        }
      }
      {
        std::string sc = keybinds().shortcutForAction("zoom_out");
        if (sc.empty())
          sc = "-";
        if (ImGui::MenuItem(_("缩小"), sc.c_str())) {
          applyZoomFactor(1.0f / g_config.keyboardZoomFactor);
          ImGui::CloseCurrentPopup();
        }
      }
      if (ImGui::MenuItem(_("切换全屏"), keybinds().shortcutForAction("toggle_fullscreen").c_str())) {
        // (#2690) 三态循环：当前尺寸→全屏→原始尺寸→当前尺寸（与F键共用
        // cycleDisplayMode；音乐模式按封面自愈目标宽度落位，面板随全屏自动隐藏）
        cycleDisplayMode();
        ImGui::CloseCurrentPopup();
      }
      {
        // 原始尺寸(100%缩放) — 默认Y键(键鼠设置可自定义), 与快捷键共用入口
        std::string sc = keybinds().shortcutForAction("original_size");
        if (sc.empty())
          sc = "Y";
        if (ImGui::MenuItem(_("原始尺寸"), sc.c_str())) {
          showOriginalSize();
          ImGui::CloseCurrentPopup();
        }
      }
      ImGui::Separator();
      // 隐藏开关 — 仅看图/音乐模式显示(#12484): 隐藏图片与阴影(同图片右上角
      // 最小化按钮), 信息栏保持可见作恢复入口(点击任务栏图标/信息栏恢复);
      // 快捷键 toggle_image_hidden(默认H, 键鼠设置可改绑)与本项共用入口。
      // 隐藏期间窗口命中区域仅剩信息栏(右键菜单不可达), 勾选态仅示意当前状态
      if (imageDisplayModeActive()) {
        std::string scHide = keybinds().shortcutForAction("toggle_image_hidden");
        if (scHide.empty())
          scHide = "H";
        if (ImGui::MenuItem(_("隐藏"), scHide.c_str(), v.imageHidden)) {
          toggleImageHidden();
          ImGui::CloseCurrentPopup();
        }
      }
      // 顶置开关 — 切换并立即应用到窗口 + 持久化 (同信息栏顶置开关)
      if (ImGui::MenuItem(_("顶置"), nullptr, g_config.alwaysOnTop)) {
        g_config.alwaysOnTop = !g_config.alwaysOnTop;
        applyAlwaysOnTop();
        settingsSave();
        v.showToast(g_config.alwaysOnTop ? _("顶置: 开") : _("顶置: 关"));
        ImGui::CloseCurrentPopup();
      }
      ImGui::EndMenu();
    }
  }

static void renderCtxVideoControlMenu() {
  const bool isVid = v.isVideo || v.isAnimatedGif;
    // ---- 视频控制（仅视频时显示） ----
    if (isVid && media::available()) {
      ImGui::Separator();
      if (ImGui::BeginMenu(_("视频控制"))) {
        renderCtxMenuItems({
            {media::isPaused() ? _("播放") : _("暂停"), "toggle_pause", "Space", false, true,
             [] { media::togglePause(); }},
        });
        ImGui::Separator();
        renderCtxMenuItems({
            {_("后退 5秒"), "video_seek_back", "Shift+←", false, true,
             [] { media::seekRelative(-5.0); }},
            {_("前进 5秒"), "video_seek_fwd", "Shift+→", false, true,
             [] { media::seekRelative(5.0); }},
        });
        ImGui::Separator();
        renderCtxMenuItems({
            {_("加速"), "video_speed_up", "Shift+↑", false, true,
             [] { double sp = media::speed() + 0.1; media::setSpeed(sp);
                  char m[32]; snprintf(m, sizeof(m), "%.0f%%", sp * 100);
                  v.showToast(m); }},
            {_("减速"), "video_speed_dn", "Shift+↓", false, true,
             [] { double sp = media::speed() - 0.1; media::setSpeed(sp);
                  char m[32]; snprintf(m, sizeof(m), "%.0f%%", sp * 100);
                  v.showToast(m); }},
        });
        ImGui::Separator();
        // (#2665风主令) 硬件直通 — 开=mpv在插件vid窗内GPU直呈(硬解d3d11va零拷贝,
        // 宿主只在视频矩形挖洞, UI由DWM合成其上); 关=宿主纹理上传路径。
        // 低性能硬件(集显级/无卡)默认开(见settings加载判据)。本libmpv硬解nv12
        // 不支持任意角旋转(autorotate报错铁证) — 任意角沿自动退出直通走宿主GL
        // GPU MVP旋转; 菜单勾选=实际wid激活状态(media::widEmbed, 运行时真相源),
        // 旧显示config意图=与渲染路径不符(风主实测怒斥)。切换=重建走首航路径。
        renderCtxMenuItems({
            {_("硬件直通"), nullptr, nullptr, media::widEmbed(), true,
             [] { toggleHardwareDirect(); }},   // 内核见image_ops: config下发+保位置重载
        });
        ImGui::EndMenu();
      }
    }
  }

static void renderCtxVrMenu() {
  const bool isVid = v.isVideo || v.isAnimatedGif;
    // ---- VR（仅视频且识别为VR分屏时显示） ----
    // VR分屏视频 → 单眼正常2D画面（正规VR播放方式: mpv vf 立体分离 + 渲染端
    // GPU shader 贴球重投影）。
    // 持久化: 每视频独立, 存 .fcc_cache/<视频名>.fcc.json
    if (isVid && media::available()) {
      std::string vidPathVr = v.images.source(v.images.currentIndex());
      int curVrMode = g_overlay.vrStereoModeFor(vidPathVr);
      // 自动识别: 仅VR视频显示菜单(非VR视频不显示);
      // 判据: 源分辨率AR启发式 + 文件名含VR/3D;
      // 已手动启用模式的视频保持显示(可随时关闭)
      if (media::isVrVideo(curVrMode, vidPathVr.c_str()) || curVrMode > 0) {
      ImGui::Separator();
      if (ImGui::BeginMenu(_("VR"))) {
        // 模式: 0=关 1=SBS平面 2=TB平面 3=SBS VR180 4=TB VR180 5=SBS全景360 6=TB全景360
        // (3/4 投影=equirect180: VR180分发标准, 每眼1:1等距柱状, 非圆形鱼眼)
        // vidPath 必须用 g_overlay.currentImage(规范化正斜杠, 与 imageVrModes
        // key/saveToJson 内部查询一致; v.images.source() 是原始反斜杠格式,
        // 会导致 saveToJson 查不到 vr 条目 → 持久化丢失)
        std::string vidPath = g_overlay.currentImage.empty()
                                  ? v.images.source(v.images.currentIndex())
                                  : g_overlay.currentImage;
        auto setVrMode = [&](int mode, const char* toast) {
          g_overlay.setVrStereoModeFor(vidPath, mode);
          g_overlay.saveToJson(vidPath);   // 立即落盘到 .fcc_cache/<名>.fcc.json
          media::setStereoMode(mode);
          v.showToast(toast);
          ImGui::CloseCurrentPopup();
        };
        int cur = g_overlay.vrStereoModeFor(vidPath);
        if (ImGui::MenuItem(_("关闭"), nullptr, cur == 0))
          setVrMode(0, _("VR: 关"));
        ImGui::Separator();
        if (ImGui::MenuItem(_("左右分屏·平面 (SBS 3D)"), nullptr, cur == 1))
          setVrMode(1, _("VR: 左右分屏"));
        if (ImGui::MenuItem(_("上下分屏·平面 (TB 3D)"), nullptr, cur == 2))
          setVrMode(2, _("VR: 上下分屏"));
        ImGui::Separator();
        if (ImGui::MenuItem(_("左右分屏 (VR180)"), nullptr, cur == 3))
          setVrMode(3, _("VR: 左右分屏 VR180"));
        if (ImGui::MenuItem(_("上下分屏 (VR180)"), nullptr, cur == 4))
          setVrMode(4, _("VR: 上下分屏 VR180"));
        if (ImGui::MenuItem(_("左右分屏 (360°全景)"), nullptr, cur == 5))
          setVrMode(5, _("VR: 左右分屏 360°"));
        if (ImGui::MenuItem(_("上下分屏 (360°全景)"), nullptr, cur == 6))
          setVrMode(6, _("VR: 上下分屏 360°"));
        // ---- 视野(FOV)调节: 观看偏好, 小FOV=畸变小视野窄, 大FOV反之 ----
        {
          char fovLbl[64];
          snprintf(fovLbl, sizeof(fovLbl), "%s (%d°)", _("视野 FOV"),
                   (int)(g_config.vrFovDeg + 0.5f));
          if (ImGui::BeginMenu(fovLbl)) {
          auto setFov = [&](float fov, const char* toast) {
            g_config.vrFovDeg = std::min(150.0f, std::max(60.0f, fov));
            s_configDirty = true;   // 持久化到 fcc.json
            v.showToast(toast);
            ImGui::CloseCurrentPopup();
          };
          if (ImGui::MenuItem(_("缩小 5°"), nullptr, false,
                              g_config.vrFovDeg > 60.5f))
            setFov(g_config.vrFovDeg - 5.0f, _("VR 视野: 缩小"));
          for (int fov : {80, 90, 100, 110, 120, 130, 140}) {
            char lbl[32];
            snprintf(lbl, sizeof(lbl), "%d°", fov);
            if (ImGui::MenuItem(_(lbl), nullptr,
                                (int)(g_config.vrFovDeg + 0.5f) == fov))
              setFov((float)fov, _("VR 视野: 已调"));
          }
          if (ImGui::MenuItem(_("放大 5°"), nullptr, false,
                              g_config.vrFovDeg < 149.5f))
            setFov(g_config.vrFovDeg + 5.0f, _("VR 视野: 放大"));
          ImGui::EndMenu();
          }   // end BeginMenu(fovLbl)
        }     // end FOV label block
        // 输出投影: 圆柱=转动视角时主体畸变恒定(治转动变形); 透视=直线平直
        if (ImGui::BeginMenu(_("画面模式"))) {
          if (ImGui::MenuItem(_("全景视角 (转动不变形)"), nullptr,
                              g_config.vrOutProj == 1)) {
            g_config.vrOutProj = 1;
            s_configDirty = true;
            v.showToast(_("画面模式: 全景视角"));
            ImGui::CloseCurrentPopup();
          }
          if (ImGui::MenuItem(_("平面视角 (直线平直)"), nullptr,
                              g_config.vrOutProj == 0)) {
            g_config.vrOutProj = 0;
            s_configDirty = true;
            v.showToast(_("画面模式: 平面视角"));
            ImGui::CloseCurrentPopup();
          }
          ImGui::EndMenu();
        }
        // 重置视角(拖拽旋转后一键回正; 换视频时也会自动归零)
        if (cur >= 3 && (std::abs(v.vrYaw) > 0.01f || std::abs(v.vrPitch) > 0.01f)) {
          if (ImGui::MenuItem(_("重置视角"))) {
            v.vrYaw = 0;
            v.vrPitch = 0;
            v.needsUpdate = true;
            ImGui::CloseCurrentPopup();
          }
        }
        ImGui::EndMenu();
      }
      }
    }
  }

static void renderCtxPhysicsMenu() {
  const bool menuLocked = selfinst::g_installerMode;
  const bool isVid = v.isVideo || v.isAnimatedGif;
  const bool isFbx = v.fbxPlayer.isLoaded() || v.pendingFbxLoad;
    // ---- 物理模拟 (视频模式/3D模型查看模式下隐藏) ----
    // 快速渲染模式(无GPU/VM)旁路态下物理模拟(布料/柔体/粒子)与特效编辑
    // 均不初始化, 相关菜单与按键一并禁用
    // (#2361) fastRenderBypass=仅旁路档; 用户授权档菜单解锁(功能真跑)
    // 3D模型查看模式(fbx)不需要特效支持 — 与视频模式同款隐藏(#2636)
    if (!isVid && !isFbx && !aq::fastRenderBypass()) {
    ImGui::Separator();
    if (ImGui::BeginMenu(_("物理模拟"))) {
      // 局部物理
      // (#3444风主令#16823) 静态档: 局部物理不更新 → 显示为未启用且禁用
      // (不实际改变持久化的设置)
      if (dynmode::sbGated()) ImGui::BeginDisabled();
      if (ImGui::MenuItem(_("局部物理"),
                          (g_config.sbEnabled && !dynmode::sbGated())
                              ? _("ON")
                              : nullptr)) {
        setRuntimeSbEnabled(!g_config.sbEnabled); // 含本图覆盖路由(#10838)
        v.showToast(g_config.sbEnabled ? _("局部物理: 开") : _("局部物理: 关"));
        v.needsUpdate = true;
        s_configDirty = true;
        ImGui::CloseCurrentPopup();
      }
      if (dynmode::sbGated()) ImGui::EndDisabled();
      // 全图动感
      // (#3444) 静态/节能档: 动态模式门控禁用全图动感 → 显示为未启用
      // 且禁用(点击无效, 不实际改变持久化的设置)
      if (dynmode::clothGated()) ImGui::BeginDisabled();
      if (ImGui::MenuItem(_("全图动感"),
                          (g_config.clothEnabled && !dynmode::clothGated())
                              ? _("ON")
                              : nullptr)) {
        setRuntimeClothEnabled(!g_config.clothEnabled); // 含本图覆盖路由(#10838)
        v.showToast(g_config.clothEnabled ? _("全图动感: 开")
                                          : _("全图动感: 关"));
        v.needsUpdate = true;
        s_configDirty = true;
        ImGui::CloseCurrentPopup();
      }
      if (dynmode::clothGated()) ImGui::EndDisabled();
      // 微风
      if (ImGui::MenuItem(_("微风"), isWindEnabled() ? _("ON") : nullptr)) {
        bool enabled = toggleWind();
        g_config.windEnabled = enabled; // 同步到config以持久化
        v.showToast(enabled ? _("微风开") : _("微风关"));
        v.needsUpdate = true;
        s_configDirty = true;
        ImGui::CloseCurrentPopup();
      }
      // 声浪 (显示快捷键映射, 默认J键) / 天气/天空/海洋 (显示快捷键映射, 默认K键)
      renderCtxMenuItems({
          {_("声浪/声场设置"), "toggle_airwave_panel", nullptr, false, true,
           [] { // 触发与J键相同的行为: 切换声浪面板
                g_config.airwavePanelOpen = !g_config.airwavePanelOpen;
                s_configDirty = true; }},
          {_("天气/天空/海洋设置"), "toggle_weather_panel", nullptr, false, true,
           [] { extern void weatherTogglePanel(); weatherTogglePanel();
                s_configDirty = true; }},
      });
      ImGui::EndMenu();
    }
    // 图片参数 (本图专用, 位于特效编辑上方)
    renderCtxMenuItems({
        {_("图片参数"), "open_image_physics", nullptr, isPhysicsParamsOpen(), true,
         [] { togglePhysicsParams(); }},
    });
    // 区域编辑(切换线框编辑模式) / 特效编辑（原粒子系统编辑）
    renderCtxMenuItems({
        {g_overlay.visible ? _("退出区域编辑") : _("区域编辑"), "toggle_overlay", "B", false, !menuLocked,
         [] { toggleOverlayWithResident(); }},
        {particles::g_particleUI && particles::g_particleUI->isPanelOpen() ? _("退出特效编辑") : _("特效编辑"),
         "toggle_particle_panel", "P", false, !menuLocked,
         [] { if (particles::g_particleUI) {
                particles::g_particleUI->toggleUI();
              } else {
                v.requestParticleInit = true;
                v.requestParticlePanel = true;
              } }},
    });
    } // end if (!isVid && !isFbx)
  }

static void renderCtxUndoSaveMetaMenu() {
    // ---- 编辑模式：撤销/重做 (线框编辑 或 粒子面板开启; 混合历史) ----
    // 曲线/控制点6个操作(复制/剪切/粘贴/删除曲线、删除/添加控制点)
    // 仅在右键控制点时的精简菜单中提供; 非控制点右键此处不显示
    // 粒子面板开启时同样显示 — 撤销/重做为线框+粒子编辑统一时间线,
    // 位置保持"保存到文件元数据"上方
    bool undoRedoVisible =
        g_overlay.visible ||
        (particles::g_particleUI && particles::g_particleUI->isPanelOpen());
    if (undoRedoVisible) {
      ImGui::Separator();
      renderCtxMenuItems({
          {_("撤销"), "undo", "Ctrl+Z", false, true,
           [] { if (g_overlay.undo()) {
                  v.showToast(_("撤销"));
                  v.needsUpdate = true; } }},
          {_("重做"), "redo", "Ctrl+Y", false, true,
           [] { if (g_overlay.redo()) {
                  v.showToast(_("重做"));
                  v.needsUpdate = true; } }},
      });
    }

    // ---- 保存到文件元数据 (布料编辑 / 粒子面板 / 声浪面板开启时显示) ----
    bool showSaveMeta =
        g_overlay.visible ||
        (particles::g_particleUI && particles::g_particleUI->isPanelOpen()) ||
        g_config.airwavePanelOpen;
    if (showSaveMeta) {
      ImGui::Separator();
      std::string imgPath = g_overlay.currentImage.empty()
                                ? v.images.source(v.images.currentIndex())
                                : g_overlay.currentImage;
      bool isEmbedded = imgPath.find('#') != std::string::npos ||
                        imgPath.find("embedded://") == 0;
      bool canSaveMeta = !imgPath.empty();
      if (!isEmbedded)
        canSaveMeta = canSaveMeta && image_meta::supportsMetadata(imgPath);
      renderCtxMenuItems({
          {_("保存到文件元数据"), "save_to_metadata", "Ctrl+Shift+S", false, canSaveMeta,
           [] { if (saveCurrentToFileMetadata()) {
                  v.showToast(_("已保存到文件元数据"));
                } else {
                  v.showToast(_("保存失败"));
                } }},
      });
    }
  }

static void renderCtxCaptureShareMenu() {
  const bool menuLocked = selfinst::g_installerMode;
    // ---- 截屏录屏 一级菜单项 (#2304 → #10879: 二级菜单改一级, 弹设置面板) ----
    // 「截屏录屏」label 为插件菜单锚点(afterLabel=="截屏录屏";
    // 兼容旧锚点"视频截帧"存量插件), 不可改名
    {
      std::string sc = keybinds().shortcutForAction("toggle_capture_panel");
      if (ImGui::MenuItem(_("截屏录屏"), sc.empty() ? nullptr : sc.c_str(),
                           false, !menuLocked)) {
        queueUIAction("toggle_capture_panel");
        ImGui::CloseCurrentPopup();
      }
    }
    // Plugin menu items placed after "截屏录屏" (e.g. "设为封面")
    // (锚点=上方「截屏录屏」项; 插件项渲染于主菜单层; 兼容旧锚点"视频截帧")
    {
      auto& items = plugins().menuItems();
      for (auto &mi : items) {
        bool anchored = mi.afterLabel == "截屏录屏" || mi.afterLabel == "视频截帧";
        if (anchored && (!mi.visible || mi.visible())) {
          // label 与键鼠 action description 一致时显示快捷键
          // (设为封面 → set_video_cover → Shift+F11, 可在键鼠设置改绑)
          std::string miSc = keybinds().shortcutForLabel(mi.label);
          // (#11330) 安装/分享程序版: 插件项(切换预览条/设为封面等)同禁用
          if (ImGui::MenuItem(_(mi.label.c_str()),
                              miSc.empty() ? nullptr : miSc.c_str(), false,
                              !menuLocked)) {
            mi.callback();
            ImGui::CloseCurrentPopup();
          }
        }
      }
    }
    // ---- 制作分享程序 (#2410): 当前图片/音乐+特效数据挂载到安装程序尾部
    // 「截屏录屏」项目下方; 视频/3D模型查看模式与出厂演示图不可分享
    // (menuAvailable 判定 → 菜单隐藏, 快捷键 Alt+S 同判定不响应)
    if (shareprog::menuAvailable()) {
      std::string sc = keybinds().shortcutForAction("make_share_program");
      if (sc.empty()) sc = "Alt+S";
      if (ImGui::MenuItem(_("制作分享程序"), sc.c_str())) {
        shareprog::makeAsync();
        ImGui::CloseCurrentPopup();
      }
    }
  }

static void renderCtxDesktopWallpaperMenu() {
#ifdef _WIN32
    // ---- Windows 桌面背景（二级菜单） ----
    // 安装程序版禁用(置灰不可点, 不隐藏; 桌面背景是驻留模式,
    // 安装版应引导先安装; 已安装版/开发版正常可用)
    {
      ImGui::Separator();
      bool installerNoDesk = selfinst::g_installerMode;  // 安装版禁用
      if (ImGui::BeginMenu(_("Windows桌面背景"), !installerNoDesk)) {
        std::string mediaPath = v.images.source(v.images.currentIndex());
        if (mediaPath.empty()) mediaPath = v.currentSource;
        bool canSet = !mediaPath.empty();
        // 二级：克隆 / 适应 / 拉伸 / 取消
        if (ImGui::MenuItem(_("克隆"), nullptr, false, canSet)) {
          desktopWallpaperEnable(DesktopWallpaperFitMode::Clone);
          ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("适应"), nullptr, false, canSet)) {
          desktopWallpaperEnable(DesktopWallpaperFitMode::Fit);
          ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("拉伸"), nullptr, false, canSet)) {
          desktopWallpaperEnable(DesktopWallpaperFitMode::Stretch);
          ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem(_("取消"), nullptr, false,
                            desktopWallpaperCanCancel())) {
          desktopWallpaperDisable();
          ImGui::CloseCurrentPopup();
        }
        ImGui::EndMenu();
      }
    }
#endif
  }

static void renderCtxFileOpsMenu() {
  const bool menuLocked = selfinst::g_installerMode;
    // ---- 文件操作（二级菜单） ----
    // 无参数启动显示内置 fcc.jpg(embedded://虚拟路径, 非磁盘文件):
    // 文件操作对虚拟路径无意义 — 整组隐藏(同"编辑图片"惯例)
    if (!v.embeddedDisplay) {
      ImGui::Separator();
      // (#11330)安装/分享程序版禁用(只读展示: 子菜单置灰不可进入)
      if (ImGui::BeginMenu(_("文件操作"), !menuLocked)) {
        // ---- 排序方式(复制上方; 与预览条右键菜单同源 #12470) ----
        // ImageList::setSortMode 物理重排列表, 当前项按路径锚定 —
        // 胶片条/图片预读/视频预读/导航的"邻近文件"判断全部跟随新序。
        // checked=当前模式/逆序态(ImGui 矢量对勾)。
        if (ImGui::BeginMenu(_("排序方式"), !menuLocked)) {
          int mode = v.images.sortMode();
          if (mode < 0 || mode > 3)
            mode = 0;
          const bool asc = v.images.sortAscending();
          const char *modeKeys[] = {"名称", "时间", "类型", "大小"};
          for (int i = 0; i < 4; ++i) {
            if (ImGui::MenuItem(_(modeKeys[i]), nullptr, mode == i)) {
              v.images.setSortMode(i, asc);
              char buf[128];
              snprintf(buf, sizeof(buf), _("已按 %s 排序 · %s"),
                       _(modeKeys[i]), asc ? _("顺序") : _("逆序"));
              v.showToast(buf);
              ImGui::CloseCurrentPopup();
            }
          }
          ImGui::Separator();
          if (ImGui::MenuItem(_("逆序"), nullptr, !asc)) {
            v.images.setSortMode(mode, !asc);
            char buf[128];
            snprintf(buf, sizeof(buf), _("已按 %s 排序 · %s"), _(modeKeys[mode]),
                       asc ? _("逆序") : _("顺序"));
            v.showToast(buf);
            ImGui::CloseCurrentPopup();
          }
          ImGui::EndMenu();
        }
        renderCtxMenuItems({
            {_("复制"), "copy_file", "Ctrl+C", false, !menuLocked,
             [] { copyCurrentFileToClipboard(); }},
            {_("剪切"), "cut_file", "Ctrl+X", false, !menuLocked,
             [] { cutCurrentFileToClipboard(); }},
            // 编辑模式下暂停移入回收站功能; (#11330)安装/分享程序版禁用
            // (接收方不可删除分享媒体源)
            {_("移入回收站"), "delete_file", "Del", false,
             !editor::isEditorActive() && !menuLocked,
             [] { requestDeleteCurrentFile(); }},
            {_("文件改名"), "rename_file", "F2", false, !menuLocked,
             [] { requestRenameCurrentFile(); }},
        });
        ImGui::Separator();
        renderCtxMenuItems({
            {_("复制文件路径"), "copy_file_path", "Shift+C", false, !menuLocked,
             [] { copyCurrentFilePathToClipboard(); }},
            {_("打开文件位置"), "open_file_location", "Ctrl+F", false, !menuLocked,
             [] { openCurrentFileLocation(/*force=*/true); }},   // 菜单点击=明确意图, 不受文本面板持焦抑制(#15445)
        });
        ImGui::EndMenu();
      }
    }
  }

static void renderCtxPluginMenu() {
  const bool menuLocked = selfinst::g_installerMode;
    // ---- 插件菜单项（通用，不含已按位置放置的） ----
    // label含'/'的项归组为子菜单（"扩展/子项" → BeginMenu("扩展")
    // → MenuItem("子项")），支持lua脚本包挂接子菜单而不改插件API签名。
    if (!plugins().menuItems().empty()) {
      bool hasGeneric = false;
      for (auto &mi : plugins().menuItems()) {
        if (mi.afterLabel.empty() && (!mi.visible || mi.visible())) {
          hasGeneric = true;
          break;
        }
      }
      if (hasGeneric) {
        ImGui::Separator();
        // 先渲染无'/'的顶层项, 再按子菜单前缀归组渲染含'/'的项
        for (auto &mi : plugins().menuItems()) {
          if (!mi.afterLabel.empty()) continue;
          if (mi.label.find('/') != std::string::npos) continue;
          if (mi.visible && !mi.visible()) continue;
          std::string sc = keybinds().shortcutForLabel(mi.label);
          if (ImGui::MenuItem(_(mi.label.c_str()), sc.empty() ? nullptr : sc.c_str(),
                              false, !menuLocked)) {   // (#11330) 安装/分享版禁用
            mi.callback();
            ImGui::CloseCurrentPopup();
          }
        }
        // 子菜单归组（保持注册顺序, 同前缀聚合为一个BeginMenu）
        {
          std::vector<std::string> subOrder;
          std::map<std::string, std::vector<const PluginHost::MenuItem *>> subs;
          for (auto &mi : plugins().menuItems()) {
            if (!mi.afterLabel.empty()) continue;
            auto slash = mi.label.find('/');
            if (slash == std::string::npos) continue;
            if (mi.visible && !mi.visible()) continue;
            std::string head = mi.label.substr(0, slash);
            std::string tail = mi.label.substr(slash + 1);
            if (!subs.count(head)) subOrder.push_back(head);
            subs[head].push_back(&mi);
            // tail存入映射键避免重复: 用静态map (label→tail)
            (void)tail;
          }
          for (auto &head : subOrder) {
            if (!ImGui::BeginMenu(_(head.c_str()))) continue;
            for (auto *mi : subs[head]) {
              std::string tail = mi->label.substr(mi->label.find('/') + 1);
              std::string sc = keybinds().shortcutForLabel(mi->label);
              if (ImGui::MenuItem(_(tail.c_str()), sc.empty() ? nullptr : sc.c_str(),
                                  false, !menuLocked)) {   // (#11330) 安装/分享版禁用
                mi->callback();
                ImGui::CloseCurrentPopup();
              }
            }
            ImGui::EndMenu();
          }
        }
      }
    }
  }

static void renderCtxSettingsExitMenu() {
    // ---- 设置 ----
    ImGui::Separator();
    renderCtxMenuItems({
        // (#风主令) 安装/分享程序版"设置"保持可用(接收方可调语言/显示等)
        {_("设置"), "toggle_settings", "F9", false, true,
         [] { openSettings(); }},
    });
    // #10882: "关于 风吹吹"菜单项移除 — 入口改为点击信息栏"风吹吹 x.xx.xx"
    // (input_handler.cpp g_infoBarAboutBtn → openSettingsToTab(4))

    ImGui::Separator();
    renderCtxMenuItems({
        {_("退出程序"), "exit", "Esc", false, true,
         [] { v.shouldExit = true; }},
    });
  }

// ============================================================================
// Helper: slider with config binding — auto-save on change
// (s_configDirty defined above, before renderContextMenu)
// ============================================================================

// 长按重复按钮: 首次点击立即触发, 之后长按按io.KeyRepeatRate重复
// (同图片编辑器 editor_ui.cpp repeatButton / 粒子面板 pRepeatButton)
static bool s_uiRepeatButton(const char *label, const ImVec2 &size) {
  ImGui::PushButtonRepeat(true);
  bool clicked = ImGui::Button(label, size);
  ImGui::PopButtonRepeat();
  return clicked;
}

// 带左右微调按钮的浮点滑条 (统一实现 uisl; CalcItemWidth()宽度域, 尊重所在窗口PushItemWidth)
//   < 按钮 + 滑条 + > 按钮 + 右侧标签; 步进对齐10幂, 调节值归整为步进倍数, 长按重复
static bool uiSliderFloat(const char *label, float *v, float mn, float mx,
                          const char *fmt = "%.3f") {
  uisl::Opts o;
  o.fmt = fmt;
  return uisl::sliderFloat(label, v, mn, mx, o);
}

// 带左右微调按钮的整型滑条 (同上布局/步进规则)
static bool uiSliderInt(const char *label, int *v, int mn, int mx,
                        const char *fmt = "%d") {
  uisl::Opts o;
  o.fmt = fmt;
  return uisl::sliderInt(label, v, mn, mx, o);
}

static void configSliderFloat(const char *label, float *v, float min, float max,
                              const char *fmt = "%.3f") {
  if (uiSliderFloat(label, v, min, max, fmt))
    s_configDirty = true;
}

// 带左右微调按钮的下拉框（统一实现 uisl::comboInt，#14295）：
// <按钮> <下拉框> <按钮> + 右侧标签；长按重复。items[i]=第i项显示名指针，
// v=选中下标。预览文本仅当帧渲染（BeginCombo 内 RenderTextClipped），临时指针可用。
static bool uiComboVec(const char *label, int *v,
                       std::vector<const char *> &items) {
  return uisl::comboInt(label, v, items.data(), (int)items.size());
}

static void configSliderInt(const char *label, int *v, int min, int max) {
  if (uiSliderInt(label, v, min, max))
    s_configDirty = true;
}

// ---- 系统物理参数专用滑块 ----
// 绑定 systemPhysics() (系统参数本体, 持久化到 fcc.json)，与全图物理参数
// (per-image, 持久化到 .fcc_cache/*.fcc.json) 完全独立。
// 修改后: 持久化标记 + 将系统参数投影到 g_config 运行时值
// (当前图有 per-image 物理覆盖时不覆盖, 全图参数优先)。
static void sysSliderFloat(const char *label, float *v, float min, float max,
                           const char *fmt = "%.3f") {
  if (uiSliderFloat(label, v, min, max, fmt)) {
    s_configDirty = true;
    applySystemPhysicsToRuntime();
  }
}

static void sysSliderInt(const char *label, int *v, int min, int max) {
  if (uiSliderInt(label, v, min, max)) {
    s_configDirty = true;
    applySystemPhysicsToRuntime();
  }
}

// 音乐模式下即时应用「风吹吹默认显示宽度」(embeddedDisplayWidth)。
// 仅当当前封面为内嵌fcc.jpg/fcc.png时生效（其余封面用musicCoverWidth，不受影响）。
// 与renderer.cpp applyMusicCoverSize同语义：宽度=新配置值(受屏幕上限约束)，
// 高度按封面宽高比自适应，并补偿offsetY保持图片底部位置不变（面板/歌词不跳动）。
static void applyEmbeddedWidthToMusic() {
  if (!v.isMusic || !v.dimsLoaded) return;
  // (#2690) 全屏/原始尺寸模式下宽度由 displayMode 决定(musicCoverTargetWidth)，
  // 滑条仅影响"当前尺寸"模式的起始显示宽度，退出该模式后生效
  if (v.displayMode != 0) return;
  std::string label = media::musicCoverLabel();
  if (label != "fcc.jpg" && label != "fcc.png") return;
  float maxW = v.musicFullscreen ? (float)v.screenW
                                 : (float)v.screenW * 0.95f;
  float newW = std::min((float)g_config.embeddedDisplayWidth, maxW);
  if (newW < 1.0f || v.currentNaturalW <= 0) return;
  float newH = newW * (float)v.currentNaturalH /
               (float)v.currentNaturalW;
  if (v.baseH > 0 && std::abs(newH - v.baseH) > 0.01f) {
    float dY = -(newH - v.baseH) * v.scale * 0.5f;
    v.offsetY += dY;
    v.targetOffsetY = v.offsetY;
  }
  v.baseW = newW;
  v.baseH = newH;
  v.needsUpdate = true;
}

static void configCheckbox(const char *label, bool *v) {
  if (ImGui::Checkbox(label, v))
    s_configDirty = true;
}


// ============================================================================
// 本地扩展/插件目录(#9320) — 不复制不链接: 绝对路径注册进 config
// (extensions.localDirs / plugins.localDirs), 各扫描器原生支持:
//   * lua插件启动扫描 Env "extensions.localDirs" + hotreload 运行期装载/卸载
//   * plugin_host 扫描 localPluginDirs 根级 fcc_*.dll
// 取消 = 从 config 移除 + hotreload::unloadExtensionPackage 清场。
// ============================================================================
// 自动识别目录: 递归含 *.lua → 扩展; 根级含 fcc_*.dll → 插件; 其余失败
// 返回: 0=扩展 1=插件 -1=无法识别
static int detectLocalPkgKind(const std::filesystem::path &dir) {
  std::error_code ec;
  for (auto &e : std::filesystem::recursive_directory_iterator(
           dir, std::filesystem::directory_options::none, ec)) {
    if (ec) break;
    if (!e.is_regular_file(ec)) continue;
    if (e.path().extension() == ".lua") return 0;
  }
  if (ec) return -1;
  for (auto &e : std::filesystem::directory_iterator(dir, ec)) {
    if (ec) break;
    if (!e.is_regular_file(ec)) continue;
    std::string fn = e.path().filename().string();
    if (fn.size() > 4 && _strnicmp(fn.c_str(), "fcc_", 4) == 0 &&
        _stricmp(fn.c_str() + fn.size() - 4, ".dll") == 0)
      return 1;
  }
  return -1;
}

// 找到包含指定插件 dll 的本地插件目录(config; 无 → 空串)
static std::string findLocalPluginDirForDll(const std::string &dllName) {
  for (auto &dir : g_config.localPluginDirs) {
    if (dir.empty()) continue;
    std::error_code ec;
    if (std::filesystem::exists(
            fcc::utf8ToPath(dir) / fcc::utf8ToPath(dllName), ec))
      return dir;
  }
  return {};
}

// g_config.localExtensionDirs → Env "extensions.localDirs"(lua插件扫描源)
// + fpk 附加包扫描根(目录顶层 res.fpk 等 → 绝对路径域挂载, 扩展脚本按
// 绝对路径 vfs 读包内资源 — 与磁盘扩展同链路)。rescanFpk=true 时同步
// 重扫(设置页增删目录即时挂载/卸载); 启动期尽力即扫(不阻塞主线程,
// 初始扫描在途时由 hotreload watcher 周期扫描兜底)。
static void publishLocalExtensionDirsEnv(bool rescanFpk) {
  nlohmann::json arr = nlohmann::json::array();
  for (auto &d : g_config.localExtensionDirs) arr.push_back(d);
  Env::instance().setJson("extensions.localDirs", arr);
  fpk::setExtraPackDirs(g_config.localExtensionDirs);
  // watcher热重载监视目录同步(#2077修复①: localDirs热重载盲区 —
  // 本地扩展lua编辑无需重启即生效); 单一漏斗=启动/增删全经此
  hotreload::setLocalExtensionDirs(g_config.localExtensionDirs);
  if (rescanFpk) fpk::scan(false);
  else fpk::scanIdle(false);
}

// ---- 本地扩展/插件目录管理公共实现(#9320) ----
// UI「添加本地扩展」按钮与 market.add_local/remove_local/list_local RPC
// 同一实现(所有UI功能可经API调用)。UI 在主线程点击, RPC 在 HTTP/lua
// worker 线程调用 — 全链路无 ImGui 依赖, settingsSave=置脏由帧循环落盘,
// load/unloadExtensionPackage 内部经 plugins().luaExec 加锁(先例:
// plugin_market removeWorker detached 线程直调)。
static std::string localExeDir() {
  wchar_t w[MAX_PATH * 4] = {};
  DWORD n = GetModuleFileNameW(nullptr, w, MAX_PATH * 4);
  return n ? fcc::pathToUtf8(std::filesystem::path(w).parent_path())
           : std::string(".");
}

bool openInstallDir() {
  wchar_t exePath[MAX_PATH * 4];
  UINT pn = GetModuleFileNameW(nullptr, exePath, MAX_PATH * 4);
  if (pn > 0 && pn < MAX_PATH * 4) {
    std::wstring dir(exePath);
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) {
      dir.resize(pos);
      HINSTANCE h = ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr,
                                  nullptr, SW_SHOWNORMAL);
      if (reinterpret_cast<INT_PTR>(h) > 32)
        return true;
    }
  }
  v.showToast(_("打开安装目录失败"));
  return false;
}

LocalPkgResult addLocalPkgDir(const std::string& dirU8) {
  LocalPkgResult r;
  // 路径规范化: 组件重组折叠重复分隔符(lexically_normal不折叠) + 消点;
  // 存储统一canonical形 → 各消费端(watcher/lua装载/fpk)键与前缀一致
  std::filesystem::path src;
  for (auto& c : fcc::utf8ToPath(dirU8)) src /= c;
  src = src.lexically_normal();
  r.dir = fcc::pathToUtf8(src);
  std::string base = fcc::pathToUtf8(src.filename());
  if (base.empty()) {
    r.error = "无法识别目录名（请选择子目录）";
    return r;
  }
  r.pkg = base;
  std::error_code ec;
  if (!std::filesystem::is_directory(src, ec)) {
    r.error = "目录不存在: " + dirU8;
    return r;
  }
  int kind = detectLocalPkgKind(src);
  if (kind != 0 && kind != 1) {
    r.error = "未识别为插件或扩展（目录需含 *.lua 或根级 fcc_*.dll）";
    return r;
  }
  r.kind = (kind == 0) ? "extension" : "plugin";
  auto& dirs = (kind == 0) ? g_config.localExtensionDirs
                           : g_config.localPluginDirs;
  auto canonOf = [](const std::string& s) {
    std::filesystem::path p;
    for (auto& c : fcc::utf8ToPath(s)) p /= c;
    return fcc::pathToUtf8(p.lexically_normal());
  };
  for (auto& d : dirs) {
    if (canonOf(d) == r.dir) {
      r.ok = true;   // 幂等: 已注册(规范化比对, 混写分隔符也算同目录)
      return r;
    }
  }
  if (kind == 0) {
    // 同名磁盘包优先(localDirs 装载去重规则) — 存在则拒绝
    bool diskDup = std::filesystem::exists(
        fcc::utf8ToPath(localExeDir()) / "extensions" /
            fcc::utf8ToPath(base), ec);
    if (diskDup) {
      r.error = "同名扩展已存在（" + base + "）";
      return r;
    }
    g_config.localExtensionDirs.push_back(r.dir);   // canonical形存储
    settingsSave();
    // fpk先挂载res.fpk再装载包(脚本load期资源链即就绪)
    publishLocalExtensionDirsEnv(true);
    hotreload::loadExtensionPackage(base, r.dir);
  } else {
    g_config.localPluginDirs.push_back(r.dir);
    settingsSave();
  }
#ifdef _WIN32
  // (#2758) 本地扩展添加 → 后台 gen 子进程预生成 atlas cache+预编译 shader
  // (扩展贴图/注入从此零逐跑解码编译); 插件同样触发(内容寻址增量近零成本)
  selfinst::extWarmSchedule("local-add");
#endif
  r.ok = true;
  return r;
}

LocalPkgResult removeLocalPkgDir(const std::string& dirU8) {
  LocalPkgResult r;
  // 与addLocalPkgDir对称的规范化: 任意分隔符形态输入都匹配canonical存储
  std::filesystem::path canon;
  for (auto& c : fcc::utf8ToPath(dirU8)) canon /= c;
  canon = canon.lexically_normal();
  r.dir = fcc::pathToUtf8(canon);
  std::filesystem::path src = canon;
  r.pkg = fcc::pathToUtf8(src.filename());
  // 存储项逐条规范化比对(遗留混写分隔符条目也能匹配); 命中时以存储
  // 原串作为清场前缀来源(与注册时loadfile来源一致)
  auto canonOf = [](const std::string& s) {
    std::filesystem::path p;
    for (auto& c : fcc::utf8ToPath(s)) p /= c;
    p = p.lexically_normal();
    return fcc::pathToUtf8(p);
  };
  // 扩展目录: 移除注册 + 运行期清场(回调卸载)
  for (size_t i = 0; i < g_config.localExtensionDirs.size(); i++) {
    // 按值拷贝(erase后引用悬空=use-after-erase, 清场前缀会读成空)
    std::string stored = g_config.localExtensionDirs[i];
    if (canonOf(stored) == r.dir) {
      g_config.localExtensionDirs.erase(
          g_config.localExtensionDirs.begin() + i);
      if (!r.pkg.empty()) g_config.extensionSwitches.erase(r.pkg);
      settingsSave();
      publishLocalExtensionDirsEnv(true);   // fpk即时卸载本地包
      // 双前缀清场: 存储原串形(启动装载loadfile来源) + canonical形
      // (watcher重跑装载来源) — 混写分隔符的遗留配置两种来源都摘干净
      std::string prefix = fcc::utf8ToPath(stored).u8string() + "\\";
      hotreload::unloadExtensionPackage(r.pkg, prefix);
      std::string prefix2 = canon.u8string() + "\\";
      if (prefix2 != prefix)
        hotreload::unloadExtensionPackage(r.pkg, prefix2);
      r.ok = true;
      r.kind = "extension";
      return r;
    }
  }
  // 插件目录: 仅移除注册
  for (size_t i = 0; i < g_config.localPluginDirs.size(); i++) {
    if (canonOf(g_config.localPluginDirs[i]) == r.dir) {
      g_config.localPluginDirs.erase(
          g_config.localPluginDirs.begin() + i);
      settingsSave();
      r.ok = true;
      r.kind = "plugin";
      return r;
    }
  }
  r.error = "目录未注册: " + dirU8;
  return r;
}

std::vector<std::string> localPkgDirs(const std::string& kind) {
  if (kind == "plugin") return g_config.localPluginDirs;
  return g_config.localExtensionDirs;
}

// 关于页超链接(#15574 风主令): 常驻下划线 + hover 手型, **无 hover 提示**(旧 uiTip 去除)。
// 下划线口径同信息栏链接(renderer.cpp「链接下划线」): 文本盒底 + fs*0.10, 粗细 fs*0.07
// (字号本身已随 DPI 缩放, 故不再套 dpi())。返回本帧是否被点击。
static bool aboutLink(const char *label, const ImVec4 &col) {
  ImGui::TextColored(col, "%s", label);
  const float fs = ImGui::GetFontSize();
  const ImVec2 mn = ImGui::GetItemRectMin();
  const ImVec2 mx = ImGui::GetItemRectMax();
  const float y = mx.y + std::max(1.0f, fs * 0.10f);
  ImGui::GetWindowDrawList()->AddLine(ImVec2(mn.x, y), ImVec2(mx.x, y),
                                      ImGui::ColorConvertFloat4ToU32(col),
                                      std::max(1.0f, fs * 0.07f));
  if (ImGui::IsItemHovered())
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  return ImGui::IsItemClicked(ImGuiMouseButton_Left);
}

// ============================================================================
// Settings window
// ============================================================================
// (#3168 refine2 §3项11) 前置声明: renderSettingsWindow 拆分出的tab/分区函数(定义于下方)
static void renderGeneralHeaderSection();      // 语言+文件关联+缩略图
static void renderGeneralDisplaySection();     // 显示/特效/FPS/字体字号
static void renderGeneralThemeSection();       // 主题颜色(预设+调色板)
static void renderGeneralTipsSection();        // 提示引导(toast清单)
static void renderGeneralShadowSection();      // 阴影
static void renderGeneralBezierSection();      // 贝塞尔曲线
static void renderGeneralMediaSection();       // 音乐视频(MPV)
static void renderGeneralInteractionSection(); // 交互与缩放
static void renderGeneralSecuritySection();    // 安全(插件/RPC/Lua文件IO白名单)
static void renderGeneralTab();
static void renderPhysicsTab();
static void renderInputTab();
static void renderPluginsTab();
static void renderAboutTab();

void renderSettingsWindow() {
  static psnap::Ctx s_snapCtx = [] {
    psnap::Ctx c;
    c.keepPosAcrossReopen = true;  // 同原FirstUseEver语义: 会话内记忆用户位置
    return c;
  }();
  if (!s_settingsOpen) {
    psnap::close(s_snapCtx);
    return;
  }

  // 检测点击设置窗口外部 → 关闭设置窗口
  // 用统一输入模块光标真值(屏幕坐标)与记录的设置窗口rect比较
  // 这种方式不依赖 ImGui 的 WantCaptureMouse (因为 ##fcc 全屏窗口总是捕获)
  {
    POINT cp;
    inputcore::cursor(&cp);
    if (inputcore::cursorValid()) {
      bool lmbDown = inputcore::mouseDown(VK_LBUTTON);
      static bool s_lmbWasDown = false;
      if (lmbDown && !s_lmbWasDown && s_settingsWinValid) {
        float mx = (float)cp.x, my = (float)cp.y;
        bool inWindow = (mx >= s_settingsWinPos.x &&
                         mx <= s_settingsWinPos.x + s_settingsWinSize.x &&
                         my >= s_settingsWinPos.y &&
                         my <= s_settingsWinPos.y + s_settingsWinSize.y);
        // 点击在ImGui弹窗（调色板/下拉菜单等）上时，不关闭设置窗口
        // 注意：NewFrame() 将所有窗口 Active=false，只有 Begin() 后才 Active=true
        // popup 窗口在 renderSettingsWindow 开头还没被 BeginPopup() 调用，
        // 因此必须用 WasActive（上一帧状态）而非 Active 判断
        bool inAnyPopup = false;
        {
          ImGuiContext& g = *GImGui;
          for (int pi = 0; pi < g.OpenPopupStack.Size; pi++) {
            ImGuiWindow* pw = g.OpenPopupStack[pi].Window;
            if (!pw || !pw->WasActive || pw->Hidden) continue;
            if (mx >= pw->Pos.x && mx <= pw->Pos.x + pw->Size.x &&
                my >= pw->Pos.y && my <= pw->Pos.y + pw->Size.y) {
              inAnyPopup = true;
              break;
            }
          }
        }
        if (!inWindow && !inAnyPopup && v.isPointOnImage(mx, my)) {
          closeSettings();
          s_lmbWasDown = lmbDown;
          return;
        }
      }
      s_lmbWasDown = lmbDown;
    }
  }

  s_settingsWinValid = false;


  // 设置窗口宽高：从 fcc.json 读取，默认 800x800
  // (#2581) 超大字体自适应：初始尺寸/最小约束随UI字号等比放大(仅放大)，
  // 确保大字号下标签/按钮/滑条布局完整可见(窗口可resize, 用户尺寸仍回写配置)
  float initW = uiPx(dpi((float)g_config.settingsWindowWidth));
  float initH = uiPx(dpi((float)g_config.settingsWindowHeight));
  float imgCX = v.screenW * 0.5f + v.offsetX;
  float imgCY = v.screenH * 0.5f + v.offsetY;
  ImGui::SetNextWindowSize(ImVec2(initW, initH), ImGuiCond_Appearing);
  ImGui::SetNextWindowSizeConstraints(ImVec2(uiPx(dpi(400)), uiPx(dpi(300))),
                                      ImVec2(v.screenW, v.screenH));
  // 统一吸附管理器 (#2603): 默认位置不变(图片中心偏上), 可拖拽至图片边缘吸附跟随
  psnap::frame(s_snapCtx, {/*snapX*/ 0, /*snapY*/ 0,
                           /*freeX*/ imgCX - initW * 0.5f,
                           /*freeY*/ imgCY * 0.5f,
                           /*estW*/ initW, /*estH*/ initH,
                           /*name*/ "settings"});

  ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar;
  // 标题栏包含应用名和版本号
  {
    std::string langCode = I18n::instance().currentLanguageCode();
    const char *appName;
    if (langCode == "zh_CN")
      appName = "风吹吹";
    else
      appName = "FCC";
    std::string title = std::string(_("设置")) + " — " + appName + " " +
                        FCC_VERSION_STR + "###SettingsWin";
    ImGui::Begin(title.c_str(), &s_settingsOpen, flags);
  }

  // Record settings window rect for click-outside detection
  s_settingsWinPos = ImGui::GetWindowPos();
  s_settingsWinSize = ImGui::GetWindowSize();
  s_settingsWinValid = true;

  // 主体区(TabBar+各页内容)占窗口减底部固定栏的高度; 各页内容在各自内层滚动child
  // 中滚动(常规/物理/键鼠/关于)，TabBar与底部关闭按钮区在外层不随内容滚动。
  // NoScrollbar: 外层不再出现滚动条（滚动全部由内层child承接）。
  float footerH = ImGui::GetFrameHeightWithSpacing() +
                  ImGui::GetStyle().WindowPadding.y;
  ImGui::BeginChild("##settings_body", ImVec2(0, -footerH),
                    ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
  if (ImGui::BeginTabBar("##SettingsTabs")) {
    renderGeneralTab();
    renderPhysicsTab();
    renderInputTab();
    renderPluginsTab();
    renderAboutTab();
    s_forceTabSwitch = false; // one-shot consumed
    ImGui::EndTabBar();
  }
  ImGui::EndChild();

  // ---- 底部非滚动区: 关闭按钮(i18n, 居中, 不随各页内容滚动) ----
  ImGui::Separator();
  {
    const char *closeLabel = _("关闭");
    float btnW = ImGui::CalcTextSize(closeLabel).x +
                 ImGui::GetStyle().FramePadding.x * 2.0f;
    float avail = ImGui::GetContentRegionAvail().x;
    if (avail > btnW)
      ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - btnW) * 0.5f);
    if (ImGui::Button(closeLabel))
      closeSettings();
  }

  psnap::end(s_snapCtx);
  ImGui::End();

  // Auto-save: any slider/checkbox change persists to fcc.json via the
  // per-frame settingsTick() in renderer.cpp (500ms throttle).
}

// (#3168 refine2 §3项11) renderSettingsWindow 巨型函数拆分: 各tab独立小函数。
// 纯搬运——tab壳(BeginTabItem头/EndTabItem)+分区顺序调用, 内容行逐字保留原缩进;
// 壳内调用顺序=原tab顺序, s_forceTabSwitch 复位/EndTabBar/EndChild/关闭按钮/
// psnap::end 时机不变(外壳尾段自原函数尾整体前移至此)。
static void renderGeneralTab() {
    // ---- 常规 (显示+缩放+阴影+交互+关联+语言) ----
    if (ImGui::BeginTabItem(
            _("常规"), nullptr,
            (s_forceTabSwitch && s_currentTab == SettingsTab::General)
                ? ImGuiTabItemFlags_SetSelected
                : 0)) {
      if (!s_forceTabSwitch)
        s_currentTab = SettingsTab::General;
      // 内层滚动区域（内容超出时自动显示滚动条）
      ImGui::BeginChild("##general_scroll", ImVec2(0, 0), false);

      // 滑动条宽度=内容区50%
      float contentW = ImGui::GetWindowContentRegionMax().x -
                       ImGui::GetWindowContentRegionMin().x;
      ImGui::PushItemWidth(contentW * 0.5f);

      renderGeneralHeaderSection();
      renderGeneralSecuritySection(); // (#3368 风主令) 安全类别移至主题颜色上方
      renderGeneralThemeSection();
      renderGeneralDisplaySection();
      renderGeneralTipsSection();
      renderGeneralShadowSection();
      renderGeneralBezierSection();
      renderGeneralMediaSection();
      renderGeneralInteractionSection();

      ImGui::PopItemWidth();
      ImGui::EndChild();
      ImGui::EndTabItem();
    }
}

static void renderGeneralHeaderSection() {
      // ---- 语言 ----
      ImGui::TextColored(getAccentColor(), _("语言"));
      auto langs = I18n::instance().availableLanguages(); // 加锁副本(运行期注册并发)
      for (auto &[code, name] : langs) {
        bool selected = (I18n::instance().currentLanguageCode() == code);
        // 运行期注册(插件/lua)语种可无显示名 → 回退显示code
        if (ImGui::RadioButton((name.empty() ? code : name).c_str(), selected)) {
          settingsSetLanguage(code);
        }
        ImGui::SameLine();
      }
      ImGui::NewLine();

      // ---- 文件关联（完全参考 7-Zip SystemPage; 公共函数见下方）----
      // 非安装版(开发树/便携裸exe)禁止设置文件关联（风主令）— 整区块隐藏
      // (底层注册路径已门控; 安装向导复用点 self_installer_gui.inc 不受影响)
      if (assocSetupAllowed()) {
        ImGui::Separator();
        ImGui::TextColored(getAccentColor(), _("文件关联"));
        renderFileAssociationSection(&s_configDirty);
      }

      // ---- 资源管理器缩略图总开关（单开关, 不做按格式选择）----
      // 状态=注册表现势(CLSID+.glb shellex); 开关走共享注册(提升 regsvr32,
      // 拒绝 UAC 回退 HKCU), 后台执行避免 UAC 等待冻结 UI, 完成后按注册表
      // 实际状态回弹显示。
      {
        static std::atomic<bool> s_thumbExtBusy{false};
        bool on = isShellThumbExtRegistered();
        if (s_thumbExtBusy) ImGui::BeginDisabled();
        if (ImGui::Checkbox(_("资源管理器缩略图"), &on)) {
          s_thumbExtBusy = true;
          bool want = on;
          std::thread([want]() {
            if (want) registerShellThumbExt();
            else unregisterShellThumbExt();
            s_thumbExtBusy = false;
          }).detach();
        }
        if (s_thumbExtBusy) ImGui::EndDisabled();
        if (ImGui::IsItemHovered())
          uiTip(
              "%s",
              _("在 Windows 文件资源管理器中显示 fcc 支持格式（图像/视频/音乐/3D 模型）的缩略图"));
      }
}

static void renderGeneralDisplaySection() {
      // ---- 显示 ----
      ImGui::Separator();
      ImGui::TextColored(getAccentColor(), _("显示"));
      {
        ImGui::SameLine(0, 20);
        if (ImGui::SmallButton(_("恢复默认##display"))) {
          FccConfig d{};
          g_config.preloadCount = d.preloadCount;
          g_config.infoBarDurationMs = d.infoBarDurationMs;
          g_config.toastDuration = d.toastDuration;
          g_config.toastWidth = d.toastWidth;   // 弹出提示宽度 #2829
          g_config.toastAnchorValid = d.toastAnchorValid;  // (#2868) 恢复跟随鼠标弹出
          g_config.toastAnchorX = d.toastAnchorX;
          g_config.toastAnchorY = d.toastAnchorY;
          g_config.slideshowInterval = d.slideshowInterval; // 幻灯片间隔
          g_config.busyIndicatorExtras = d.busyIndicatorExtras; // 后台加载提示(第2类)
          g_config.alwaysOnTop = d.alwaysOnTop;
          applyAlwaysOnTop(); // 恢复默认后立即同步窗口 z-order
          g_config.defaultResidentMode = d.defaultResidentMode;
          g_config.allowMultiInstance = d.allowMultiInstance; // 允许多开
          g_config.crashSilent = d.crashSilent; // 禁用崩溃报告
          // 内嵌图片起始宽度：embeddedDisplay模式下即时应用重置值
          if (v.embeddedDisplay && v.currentNaturalW > 0 &&
              g_config.embeddedDisplayWidth != d.embeddedDisplayWidth) {
            float newW = (float)d.embeddedDisplayWidth;
            v.baseW = newW;
            v.baseH =
                newW * (float)v.currentNaturalH /
                (float)v.currentNaturalW;
            v.needsUpdate = true;
          }
          g_config.embeddedDisplayWidth = d.embeddedDisplayWidth;
          // 音乐模式（封面=内嵌fcc.jpg）同样即时应用重置值
          applyEmbeddedWidthToMusic();
          applyFpsMode(d.fpsMode);
          // 物理帧率/鼠标更新频率随FPS模式组显示于常规标签页, 默认重置一并纳入此处
          g_config.physicsFps = d.physicsFps;
          g_config.mouseFps = d.mouseFps;
          g_config.cursorHideDelay = d.cursorHideDelay;
          g_config.uiFontName = d.uiFontName;
          g_config.uiFontSize = d.uiFontSize;
          // 阴影（合并到显示）
          g_config.shadowEnabled = d.shadowEnabled;
          g_config.shadowBlur = d.shadowBlur;
          g_config.shadowOpacity = d.shadowOpacity;
          g_config.shadowSpread = d.shadowSpread;
          // 主题颜色
          g_config.themeBgR = d.themeBgR;
          g_config.themeBgG = d.themeBgG;
          g_config.themeBgB = d.themeBgB;
          g_config.themeBgA = d.themeBgA;
          g_config.themeTextR = d.themeTextR;
          g_config.themeTextG = d.themeTextG;
          g_config.themeTextB = d.themeTextB;
          g_config.themeTextA = d.themeTextA;
          g_config.themeAccentR = d.themeAccentR;
          g_config.themeAccentG = d.themeAccentG;
          g_config.themeAccentB = d.themeAccentB;
          g_config.themeAccentA = d.themeAccentA;
          // 动态模式(#3443): 恢复默认(动态)并立即生效; setMode内部静态/节能
          // 运行时强制vsync(不持久化), 切动态按用户fpsMode恢复(上方applyFpsMode已重置)
          dynmode::setMode(d.dynamicMode);
          g_config.dynamicMode = d.dynamicMode;
          s_configDirty = true; v.needsUpdate = true;
        }
      }
      // ---- UI字体选择 ---- (显示类别第一项)
      if (!g_fontFamilies.empty()) {
        ImGui::Dummy(ImVec2(0, 2));
        std::vector<const char*> fontItems;
        fontItems.push_back("Default");
        for (auto& ff : g_fontFamilies)
          fontItems.push_back(ff.name.c_str());
         int uiFontIdx = 0;
         if (!g_config.uiFontName.empty()) {
           int fi = findFontFamilyIndex(g_config.uiFontName); // 名称/别名匹配(配置中的英文名也能选中对应条目)
           uiFontIdx = (fi < 0) ? 0 : fi + 1;
         }
         if (uiComboVec(_("界面字体"), &uiFontIdx, fontItems)) {
           g_config.uiFontName = (uiFontIdx == 0) ? "" : g_fontFamilies[uiFontIdx - 1].name;
           s_configDirty = true;
         }
         if (uiFontIdx == 0 && !g_config.uiFontName.empty() && fontScanComplete())
           ImGui::TextDisabled(_("界面字体 %s 在本机不可用，已回退默认字体"), g_config.uiFontName.c_str());
       }

      // ---- UI字号 ---- (显示类别第二项)
      {
        int sz = g_config.uiFontSize;
        if (uiSliderInt(_("界面字号"), &sz, 10, 32)) {
          g_config.uiFontSize = sz;
          s_configDirty = true;
        }
      }
      // ---- 动态模式 (#3443): 接管原特效级别设置位(特效级别已固定为高) ----
      // 静态/节能/动态, 拖动立即生效(直调dynmode::setMode, 同FPS模式下拉框);
      // (#16890) 静态/节能运行时强制vsync+隐藏FPS组(不持久化, 切动态恢复);
      // dynLabels不static缓存 — 语言切换后按新语言显示(与信息栏同规则);
      // fmt为纯档名(无%字符), SliderInt直接原样显示。
      {
        const char* dynLabels[3] = {_("静态"), _("节能"), _("动态")};
        int dm = g_config.dynamicMode;
        if (uiSliderInt(_("动态模式"), &dm, 0, 2,
                        dynLabels[(dm >= 0 && dm <= 2) ? dm : 2])) {
          dynmode::setMode(dm);
          v.needsUpdate = true;
        }
      }
      configSliderInt(_("预加载数量"), &g_config.preloadCount, 0, 40);
      // CUDA 设备选择 (#2081 worktree)：启动时导出为 CUDA_VISIBLE_DEVICES，
      // 把 mpv 硬解/DLSS 等 CUDA 上下文固定到指定卡；仅启动时读取，改动重启生效。
      // uiComboVec 统一布局（<下拉> <按钮> + 右侧标签，与上下行宽度对齐）；
      // 数据源 NVML 异步枚举，idx 0=不限制，1..=设备序号串；
      // 值不在枚举内(无NVML/手写多卡)时附加一项直显配置串。
      {
        const auto &devs = cudadev::list();  // 异步，首帧可能为空，就绪后自愈
        std::vector<const char *> items;
        items.push_back(_("不限制"));
        for (const auto &d : devs)
          items.push_back(d.name.c_str());
        int extra = -1;  // 配置串不在枚举内的附加项下标
        if (!g_config.cudaVisibleDevices.empty()) {
          bool found = false;
          for (const auto &d : devs) {
            if (g_config.cudaVisibleDevices == std::to_string(d.index)) {
              found = true;
              break;
            }
          }
          if (!found) {
            extra = (int)items.size();
            items.push_back(g_config.cudaVisibleDevices.c_str());
          }
        }
        int idx = 0;
        if (!g_config.cudaVisibleDevices.empty()) {
          for (size_t i = 0; i < devs.size(); i++) {
            if (g_config.cudaVisibleDevices == std::to_string(devs[i].index)) {
              idx = (int)i + 1;
              break;
            }
          }
          if (idx == 0 && extra >= 0)
            idx = extra;
        }
        if (uiComboVec(_("CUDA设备选择"), &idx, items)) {
          if (idx == 0)
            g_config.cudaVisibleDevices.clear();
          else if (idx <= (int)devs.size())
            g_config.cudaVisibleDevices = std::to_string(devs[idx - 1].index);
          // 附加项(=原值): 值不变
          settingsSave();
        }
      }
      configSliderInt(_("信息栏时长(ms)"), &g_config.infoBarDurationMs, 0,
                      2000);
      // 幻灯片模式切图间隔（信息栏播放/暂停按钮开启）
      configSliderFloat(_("幻灯片间隔(秒)"), &g_config.slideshowInterval, 1.0f, 60.0f, "%.1f");
      configSliderFloat(_("弹出提示时长(秒)"), &g_config.toastDuration, 0.5f, 10.0f, "%.1f");
      // #2829: 弹出提示(toast/悬浮)文本超宽自动换行的最大宽度
      configSliderInt(_("弹出提示宽度"), &g_config.toastWidth, 80, 800);
      // (#2868) toast 位置: 拖动 toast 后所有提示固定在该处弹出; 此处恢复
      // 默认跟随鼠标(与双击 toast 同效)。当前 toast 立即回到鼠标旁。
      if (g_config.toastAnchorValid) {
        ImGui::SameLine(0, 12);
        if (ImGui::SmallButton(_("重置提示位置"))) {
          g_config.toastAnchorValid = false;
          settingsSave();
          if (!v.toastText.empty()) {
            v.toastX = (float)v.lastMouseX;
            v.toastY = (float)v.lastMouseY;
            v.needsUpdate = true;
          }
        }
      }
      // 后台加载提示第2类(#2103): 图片左下角黑边黄字。热重载/编译Shader类
      // 恒显示不受此开关影响；本开关只控制插件/扩展/预加载图片/视频/缩略图类。
      configCheckbox(_("后台加载提示"),
                     &g_config.busyIndicatorExtras);
      {
        bool onTop = g_config.alwaysOnTop; // 勾选立即应用到窗口 z-order
        if (ImGui::Checkbox(_("始终置顶"), &onTop)) {
          g_config.alwaysOnTop = onTop;
          applyAlwaysOnTop();
          s_configDirty = true;
        }
      }
      // (#17069) 音乐模式永不速退(启动强制驻留), 速退开关无意义 → 隐藏,
      // defaultResidentMode 不被UI修改 → 不持久化
      if (!v.isMusic) {
        configCheckbox(_("默认速退模式"), &g_config.defaultResidentMode);
      }
      // 允许多开 — 开启时新实例以驻留(速退关)模式启动不终止已有
      // 实例；速退模式只允许单实例(速退启动照常替换旧速退实例)。
      // 勾选立即生效(与信息栏"多实例"开关同路径): 开→本实例转驻留;
      // 关→严格单实例即刻清除其他实例(壁纸/截屏/插件忙碌受保护)
      // (#3509) 音乐模式不共享单实例判定(音乐实例仅互杀), 开关无意义 →
      // 隐藏复选框, 多实例设置保持加载值不被修改/持久化
      if (!v.isMusic) {
        bool multi = g_config.allowMultiInstance;
        if (ImGui::Checkbox(_("允许多开"), &multi)) {
          g_config.allowMultiInstance = multi;
          applyMultiInstanceMode(multi);
          s_configDirty = true;
        }
      }
      // 禁用崩溃报告 — 勾选=启动时不自动弹出崩溃报告窗口（下次启动生效）；
      // 报告仍在本地记录/符号化，看门狗卡死报告按点击打开。与崩溃窗「不再提示」同状态。
      configCheckbox(_("禁用崩溃报告"), &g_config.crashSilent);
      if (ImGui::IsItemHovered())
        uiTip("%s", _("勾选后崩溃不再自动弹出报告窗口（下次启动生效）"));
      // (#3368 风主令) 隐藏"风吹吹默认显示宽度"滑动条
      // {
      //   // 无参数启动内嵌fcc.jpg的起始显示宽度（高度按图片宽高比自适应）
      //   // 仅 embeddedDisplay 模式下拖动即时应用：等比调整 baseW/baseH，
      //   // 保持图片中心与当前缩放不变（缩放不触发物理rebuild，可安全热应用）
      //   int embW = g_config.embeddedDisplayWidth;
      //   configSliderInt(_("风吹吹默认显示宽度"), &embW, 64, 3840);
      //   if (embW != g_config.embeddedDisplayWidth) {
      //     g_config.embeddedDisplayWidth = embW;
      //     if (v.embeddedDisplay && v.currentNaturalW > 0) {
      //       float newW = (float)g_config.embeddedDisplayWidth;
      //       float newH = newW * (float)v.currentNaturalH /
      //                    (float)v.currentNaturalW;
      //       v.baseW = newW;
      //       v.baseH = newH;
      //       v.needsUpdate = true;
      //     }
      //     // 音乐模式（封面=内嵌fcc.jpg）同样即时应用
      //     applyEmbeddedWidthToMusic();
      //   }
      // }
      {
        std::vector<const char*> wheelModeNames = {_("滚轮缩放"), _("滚轮切换")};
        int wheelModeVal = g_config.defaultWheelMode;
        if (uiComboVec(_("默认滚轮模式"), &wheelModeVal, wheelModeNames)) {
          g_config.defaultWheelMode = wheelModeVal;
          s_configDirty = true;
        }
      }
      // FPS模式组 (#3443): 静态/节能档隐藏(运行时强制垂直同步, 无需调节);
      // 仅动态档显示。
      if (dynmode::isDynamic()) {
        {
          std::vector<const char*> fpsModeNames = {_("垂直同步"), _("自定义FPS上限"), _("无限制")};
          int fpsModeVal = g_config.fpsMode;
          if (uiComboVec(_("FPS模式"), &fpsModeVal, fpsModeNames)) {
            applyFpsMode(fpsModeVal);
            s_configDirty = true;
          }
        }
        // 自定义FPS上限滑条（仅自定义FPS上限档显示；带左右微调按钮，即时生效）
        if (g_config.fpsMode == 1) {
          int cap = g_config.customFpsCap;
          if (uiSliderInt(_("自定义FPS上限"), &cap, 10, 300)) {
            g_config.customFpsCap = cap;
            g_config.maxFps = cap;   // fpsMode=1: maxFps=customFpsCap
            s_configDirty = true;
          }
        }
      }
      // 抗锯齿级别 (风主令#2804恢复) — 粒子RT FXAA开关: 0=关(默认) 1-3=开
      // (粒子FXAA单级实现, >0 即开; 实时生效)
      {
        const char* aaNames[] = {_("关闭"), _("标准"), _("高"), _("超高")};
        int aaVal = g_config.antiAliasLevel;
        if (uiSliderInt(_("抗锯齿级别"), &aaVal, 0, 3)) {
          g_config.antiAliasLevel = aaVal;
          s_configDirty = true;
          if (particles::g_particleSystem)
            particles::g_particleSystem->setFxaaEnabled(aaVal > 0);
          if (particles::g_particleSystemFS)
            particles::g_particleSystemFS->setFxaaEnabled(aaVal > 0);
        }
        ImGui::SameLine();
        ImGui::TextUnformatted(aaNames[g_config.antiAliasLevel]);
      }
      // 物理帧率与鼠标更新频率(帧率无关)显示于FPS模式下方
      configSliderInt(_("物理帧率"), &g_config.physicsFps, 30, 150);
      configSliderInt(_("鼠标更新频率"), &g_config.mouseFps, 30, 240);
      configSliderFloat(_("鼠标隐藏延迟(秒,最大=不隐藏)"), &g_config.cursorHideDelay, 0.0f,
                        10.0f, "%.1f");
}

static void renderGeneralThemeSection() {
      // ---- 主题颜色 ----
      ImGui::Separator();
      ImGui::TextColored(getAccentColor(), _("主题颜色"));
      {
        // 预设主题: 黑色(H0S0V0)/白色(H0S0V255), 文字反色, A255。
        // (#2881) 按钮即主题预览: 灰色边框, 底色=主题底色, 文字=主题文字色
        // (黑主题钮=黑底白字, 白主题钮=白底黑字); 悬停/按下按底色明暗微调。
        ImGui::SameLine(0, 20);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.25f, 0.25f, 0.25f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.38f, 0.38f, 0.38f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
        if (ImGui::Button(_("黑色主题"))) {
          g_config.themeBgR = g_config.themeBgG = g_config.themeBgB = 0;
          g_config.themeBgA = 255;
          g_config.themeTextR = g_config.themeTextG = g_config.themeTextB = 255;
          g_config.themeTextA = 255;
          // (#3007 msg#15289) 强调色一并归位默认亮蓝：特色主题按钮会改强调色,
          // 切回黑/白主题时必须一并复原, 否则残留特色强调色。
          FccConfig d{};
          g_config.themeAccentR = d.themeAccentR;
          g_config.themeAccentG = d.themeAccentG;
          g_config.themeAccentB = d.themeAccentB;
          g_config.themeAccentA = d.themeAccentA;
          s_configDirty = true;
        }
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(5);
        ImGui::SameLine(0, 20);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.86f, 0.86f, 0.86f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.72f, 0.72f, 0.72f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
        if (ImGui::Button(_("白色主题"))) {
          g_config.themeBgR = g_config.themeBgG = g_config.themeBgB = 255;
          g_config.themeBgA = 255;
          g_config.themeTextR = g_config.themeTextG = g_config.themeTextB = 0;
          g_config.themeTextA = 255;
          // (#3007 msg#15289) 强调色一并归位默认亮蓝（同上黑色主题按钮）
          FccConfig d{};
          g_config.themeAccentR = d.themeAccentR;
          g_config.themeAccentG = d.themeAccentG;
          g_config.themeAccentB = d.themeAccentB;
          g_config.themeAccentA = d.themeAccentA;
          s_configDirty = true;
        }
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(5);

        // (#3007) 特色主题预设（白色主题右侧）：底色/文字/强调三色一并写入。
        // 按钮同样是主题预览(底色=主题底色, 文字=主题文字色)，悬停/按下按底色
        // 明暗微调(浅底压暗、深底提亮，与上方黑/白钮同公式)。ImGui 不自动换行，
        // 故按剩余宽度流式排布：放不下则换行，避免窄面板下按钮被裁掉。
        // 底色取极端明暗档(msg#15286 两轮「浅色不够浅/深色不够深」)，秘境底色按
        // 风主指定 #3A0D3F(msg#15290: 须深紫而非深蓝)；浅绿/浅黄亮度≈0.97。
        struct FeatureTheme {
          const char* name;          // i18n key
          int bgR, bgG, bgB;         // 背景色
          int txR, txG, txB;         // 文字色
          int acR, acG, acB;         // 强调色
        };
        const FeatureTheme kFeatures[] = {
            {_("秘境主题"), 0x3A, 0x0D, 0x3F, 0xD3, 0xF6, 0xB6, 0x4A, 0x9D, 0xF5},
            {_("清新主题"), 0xF4, 0xFB, 0xE8, 0x00, 0x00, 0x00, 0x33, 0x92, 0x41},
            {_("暮色主题"), 0xFF, 0xFB, 0xEC, 0x00, 0x00, 0x00, 0xE8, 0x7D, 0x28},
        };
        auto mixC = [](const ImVec4& a, const ImVec4& b, float t) {
          return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, 1.0f);
        };
        for (const FeatureTheme& t : kFeatures) {
          const char* label = _(t.name);
          const ImVec4 bg(t.bgR / 255.0f, t.bgG / 255.0f, t.bgB / 255.0f, 1.0f);
          const float lum = 0.299f * bg.x + 0.587f * bg.y + 0.114f * bg.z;
          const ImVec4 tint = (lum > 0.5f) ? ImVec4(0, 0, 0, 1) : ImVec4(1, 1, 1, 1);
          const float kHov = (lum > 0.5f) ? 0.14f : 0.25f;
          const float kAct = (lum > 0.5f) ? 0.28f : 0.38f;
          float btnW = ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.0f + 2.0f;
          if (ImGui::GetContentRegionAvail().x < btnW + 20.0f)
            ImGui::NewLine();
          else
            ImGui::SameLine(0, 20.0f);
          ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(t.txR / 255.0f, t.txG / 255.0f, t.txB / 255.0f, 1.0f));
          ImGui::PushStyleColor(ImGuiCol_Button, bg);
          ImGui::PushStyleColor(ImGuiCol_ButtonHovered, mixC(bg, tint, kHov));
          ImGui::PushStyleColor(ImGuiCol_ButtonActive, mixC(bg, tint, kAct));
          ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
          ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
          if (ImGui::Button(label)) {
            g_config.themeBgR = t.bgR; g_config.themeBgG = t.bgG; g_config.themeBgB = t.bgB;
            g_config.themeBgA = 255;
            g_config.themeTextR = t.txR; g_config.themeTextG = t.txG; g_config.themeTextB = t.txB;
            g_config.themeTextA = 255;
            g_config.themeAccentR = t.acR; g_config.themeAccentG = t.acG; g_config.themeAccentB = t.acB;
            g_config.themeAccentA = 255;
            s_configDirty = true;
          }
          ImGui::PopStyleVar();
          ImGui::PopStyleColor(5);
        }
      }
      {
        // 统一使用 ColorPopupButton4 (与粒子面板完全一致的 HSV色轮+AlphaBar)
        ImGui::Dummy(ImVec2(0, 2));
        float bgCol[4] = {g_config.themeBgR/255.0f, g_config.themeBgG/255.0f, g_config.themeBgB/255.0f, g_config.themeBgA/255.0f};
        float txtCol[4] = {g_config.themeTextR/255.0f, g_config.themeTextG/255.0f, g_config.themeTextB/255.0f, g_config.themeTextA/255.0f};
        float accCol[4] = {g_config.themeAccentR/255.0f, g_config.themeAccentG/255.0f, g_config.themeAccentB/255.0f, g_config.themeAccentA/255.0f};
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(_("背景色"));
        ImGui::SameLine();
        if (ColorPopupButton4("##themeBg", bgCol)) {
          g_config.themeBgR = (int)(bgCol[0] * 255.0f + 0.5f);
          g_config.themeBgG = (int)(bgCol[1] * 255.0f + 0.5f);
          g_config.themeBgB = (int)(bgCol[2] * 255.0f + 0.5f);
          g_config.themeBgA = (int)(bgCol[3] * 255.0f + 0.5f);
          s_configDirty = true;
        }
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(_("文字色"));
        ImGui::SameLine();
        if (ColorPopupButton4("##themeText", txtCol)) {
          g_config.themeTextR = (int)(txtCol[0] * 255.0f + 0.5f);
          g_config.themeTextG = (int)(txtCol[1] * 255.0f + 0.5f);
          g_config.themeTextB = (int)(txtCol[2] * 255.0f + 0.5f);
          g_config.themeTextA = (int)(txtCol[3] * 255.0f + 0.5f);
          s_configDirty = true;
        }
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(_("强调色"));
        ImGui::SameLine();
        if (ColorPopupButton4("##themeAccent", accCol)) {
          g_config.themeAccentR = (int)(accCol[0] * 255.0f + 0.5f);
          g_config.themeAccentG = (int)(accCol[1] * 255.0f + 0.5f);
          g_config.themeAccentB = (int)(accCol[2] * 255.0f + 0.5f);
          g_config.themeAccentA = (int)(accCol[3] * 255.0f + 0.5f);
          s_configDirty = true;
        }
      }
}

static void renderGeneralTipsSection() {
      // ---- 提示引导 (#2860)：toast 提示管理清单（默认折叠）----
      // 勾选=该提示正常弹出；取消勾选=不再弹出（同 toast 尾部「不再提示」链接）。
      ImGui::Separator();
      if (ImGui::CollapsingHeader(_("提示引导"))) {
        // 首行全局控制：全选=全部恢复弹出；反选=反转屏蔽；清除=清空列表（全部恢复显示）
        if (ImGui::Button(_("全选"))) tipUndismissAll();
        ImGui::SameLine();
        if (ImGui::Button(_("反选"))) tipToggleAll();
        ImGui::SameLine();
        if (ImGui::Button(_("清除"))) tipKnownClear();
        ImGui::SameLine();
        // (#14327) 首行尾部「禁用」：全局关闭所有 toast 显示（资深用户向）
        bool toastDisabled = g_config.toastDisabled;
        if (ImGui::Checkbox(_("禁用"), &toastDisabled)) {
          g_config.toastDisabled = toastDisabled;
          s_configDirty = true;
        }
        if (ImGui::IsItemHovered())
          uiTip("%s", _("勾选后不再显示任何提示引导，仅推荐资深用户勾选。"));
        ImGui::TextWrapped("%s", _("勾选的提示正常弹出；取消勾选后不再弹出（同提示上的「不再提示」）"));
        const std::vector<TipKnownEntry> tips = tipKnownList();
        if (tips.empty()) {
          ImGui::TextDisabled("%s", _("暂无已登记提示"));
        } else {
          for (const auto& t : tips) {
            char hashBuf[24];
            snprintf(hashBuf, sizeof(hashBuf), "%016llx",
                     (unsigned long long)t.hash);
            ImGui::PushID(hashBuf);   // 哈希字符串作稳定 ID（文本含 ## 等不碰撞）
            // 遗留屏蔽哈希无文本 → 占位行；动态长文本截断防面板溢出
            // (#2893) i18nKey=true(动态类toast稳定身份键): text为i18n源串,
            // 经 _() 翻译显示 — 语言切换实时生效
            std::string label = t.text.empty()
                ? std::string(_("未知提示")) + " 0x" + hashBuf
                : (t.i18nKey ? _(t.text.c_str()) : t.text);
            if (label.size() > 90) label = label.substr(0, 87) + "...";
            bool on = !tipDismissed(t.hash);   // 默认勾选=未屏蔽
            if (ImGui::Checkbox(label.c_str(), &on)) {
              if (on) tipUndismiss(t.hash);    // 重新勾选：恢复弹出
              else    tipDismiss(t.hash);      // 取消勾选：屏蔽（同「不再提示」）
            }
            if (t.text.size() > 90 && ImGui::IsItemHovered())
              uiTip("%s", t.i18nKey ? _(t.text.c_str()) : t.text.c_str());
            ImGui::PopID();
          }
        }
      }
}

static void renderGeneralShadowSection() {
      // ---- 阴影（合并到显示） ----
      ImGui::Separator();
      configCheckbox(_("阴影开关"), &g_config.shadowEnabled);
      configSliderFloat(_("模糊半径"), &g_config.shadowBlur, 0.0f, 56.0f,
                        "%.0f");
      configSliderFloat(_("不透明度"), &g_config.shadowOpacity, 0.0f, 0.72f,
                        "%.2f");
      configSliderFloat(_("扩散范围"), &g_config.shadowSpread, 0.0f, 48.0f,
                        "%.0f");
}

static void renderGeneralBezierSection() {
      // ---- 贝塞尔曲线 ----
      ImGui::Separator();
      ImGui::TextColored(getAccentColor(), _("贝塞尔曲线"));
      {
        ImGui::SameLine(0, 20);
        if (ImGui::SmallButton(_("恢复默认##bezier"))) {
          FccConfig d{};
          g_config.bezierControlPoints = d.bezierControlPoints;
          g_config.bezierHandleRadius = d.bezierHandleRadius;
          s_configDirty = true;
        }
      }
      // (#3368 风主令) 隐藏"贝塞尔控制点数"滑动条
      // configSliderInt(_("贝塞尔控制点数"), &g_config.bezierControlPoints, 3,
      //                 64);
      configSliderFloat(_("控制点半径"), &g_config.bezierHandleRadius, 4.0f,
                        30.0f, "%.0f");
}

static void renderGeneralMediaSection() {
      // ---- 音乐视频（仅MPV插件加载成功时显示） ----
      if (media::available()) {
        ImGui::Separator();
        ImGui::TextColored(getAccentColor(), _("音乐视频"));
        {
          ImGui::SameLine(0, 20);
          if (ImGui::SmallButton(_("恢复默认##media"))) {
            FccConfig d{};
            g_config.videoPanelAutoHide = d.videoPanelAutoHide;
            g_config.musicPanelAutoHide = d.musicPanelAutoHide;
            g_config.audioSessionHeal = d.audioSessionHeal;
            g_config.videoPanelHeight = d.videoPanelHeight;
            g_config.lyricsFontSize = d.lyricsFontSize;
            g_config.lyricsFontName = d.lyricsFontName;
            g_config.lyricsColorR = d.lyricsColorR;
            g_config.lyricsColorG = d.lyricsColorG;
            g_config.lyricsColorB = d.lyricsColorB;
            g_config.lyricsShadowR = d.lyricsShadowR;
            g_config.lyricsShadowG = d.lyricsShadowG;
            g_config.lyricsShadowB = d.lyricsShadowB;
            // 声浪开关经全局本体恢复(#10838): 本图swActive覆盖优先, 无覆盖
            // 时同步运行时g_config(其余float参数保持现状直写g_config)
            systemPhysics().swAirwave = d.airwaveEnabled;
            {
              auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
              if (!(pit != g_overlay.imagePhysics.end() && pit->second.swActive))
                g_config.airwaveEnabled = d.airwaveEnabled;
            }
            g_config.airwaveBaseForce = d.airwaveBaseForce;
            g_config.airwaveVolume = d.airwaveVolume;
            g_config.airwaveDuration = d.airwaveDuration;
            g_config.airwaveWavelength = d.airwaveWavelength;
            g_config.airwaveFrequency = d.airwaveFrequency;
            g_config.airwaveBeatMult = d.airwaveBeatMult;
            g_config.airwaveBassMult = d.airwaveBassMult;
            g_config.airwaveIdleMult = d.airwaveIdleMult;
            g_config.airwaveDirection = d.airwaveDirection;
            g_config.airwaveAeroDirection = d.airwaveAeroDirection;
            g_config.airwaveClothBoost = d.airwaveClothBoost;
            s_configDirty = true; v.needsUpdate = true;
          }
        }

        // ---- 视频面板自动隐藏 ----
        configCheckbox(_("视频面板自动隐藏"), &g_config.videoPanelAutoHide);

        // ---- 歌词显示 ----
        ImGui::Dummy(ImVec2(0, 2));
        configCheckbox(_("音乐面板自动隐藏"), &g_config.musicPanelAutoHide);

        configSliderInt(_("面板高度"), &g_config.videoPanelHeight, 16, 48);
        configSliderInt(_("歌词字号"), &g_config.lyricsFontSize, 10, 48);

        // 字体Family下拉选择
        if (!g_fontFamilies.empty()) {
          std::vector<const char*> fontItems;
          fontItems.push_back("Default");
          for (auto& ff : g_fontFamilies)
            fontItems.push_back(ff.name.c_str());
           int lyrFontIdx = 0;
           if (!g_config.lyricsFontName.empty()) {
             int fi = findFontFamilyIndex(g_config.lyricsFontName); // 名称/别名匹配(配置中的英文名也能选中对应条目)
             lyrFontIdx = (fi < 0) ? 0 : fi + 1;
           }
           if (uiComboVec(_("歌词字体"), &lyrFontIdx, fontItems)) {
             g_config.lyricsFontName = (lyrFontIdx == 0) ? "" : g_fontFamilies[lyrFontIdx - 1].name;
             s_configDirty = true;
           }
         }

        // 歌词颜色 + 阴影颜色（同一行）
        {
          // 统一弹出调色板 (与粒子面板完全一致)
          float lyrCol[4] = {
              g_config.lyricsColorR / 255.0f,
              g_config.lyricsColorG / 255.0f,
              g_config.lyricsColorB / 255.0f, 1.0f};
          float shCol[4] = {
              g_config.lyricsShadowR / 255.0f,
              g_config.lyricsShadowG / 255.0f,
              g_config.lyricsShadowB / 255.0f, 1.0f};
          ImGui::AlignTextToFramePadding();
          ImGui::TextUnformatted(_("歌词颜色"));
          ImGui::SameLine();
          if (ColorPopupButton4("##lyrColor", lyrCol)) {
            g_config.lyricsColorR = (int)(lyrCol[0] * 255);
            g_config.lyricsColorG = (int)(lyrCol[1] * 255);
            g_config.lyricsColorB = (int)(lyrCol[2] * 255);
            s_configDirty = true;
          }
          ImGui::SameLine();
          if (ColorPopupButton4("##lyrShadow", shCol)) {
            g_config.lyricsShadowR = (int)(shCol[0] * 255);
            g_config.lyricsShadowG = (int)(shCol[1] * 255);
            g_config.lyricsShadowB = (int)(shCol[2] * 255);
            s_configDirty = true;
          }
        }

      }
}

static void renderGeneralInteractionSection() {
      // ---- 交互与缩放 ----
      ImGui::Separator();
      ImGui::TextColored(getAccentColor(), _("交互与缩放"));
      {
        ImGui::SameLine(0, 20);
        if (ImGui::SmallButton(_("恢复默认##interaction"))) {
          FccConfig d{};
          g_config.clickThresholdMs = d.clickThresholdMs;
          g_config.dragThreshold = d.dragThreshold;
          g_config.longPressHoldSec = d.longPressHoldSec;
          g_config.keyRepeatRate = d.keyRepeatRate;
          g_config.smallImageSkipRatio = d.smallImageSkipRatio;
          g_config.longPressMaxDuration = d.longPressMaxDuration;
          // 缩放（合并到交互）
          g_config.minScale = d.minScale;
          g_config.zoomSpeedFactor = d.zoomSpeedFactor;
          g_config.keyboardZoomFactor = d.keyboardZoomFactor;
          g_config.wheelZoomFactor = d.wheelZoomFactor;
          g_config.ctrlZoomSpeed = d.ctrlZoomSpeed;
          g_config.zoomAnimDuration = d.zoomAnimDuration;
          s_configDirty = true; v.needsUpdate = true;
        }
      }
      // (#3368 风主令) 隐藏"点击阈值"/"拖拽阈值"滑动条
      // configSliderInt(_("点击阈值(ms)"), &g_config.clickThresholdMs, 100, 900);
      // configSliderFloat(_("拖拽阈值"), &g_config.dragThreshold, 1.0f, 5.0f,
      //                   "%.0f");
      // (#3368 风主令) 隐藏"连续切图速率"滑动条
      // configSliderFloat(_("连续切图速率"), &g_config.keyRepeatRate, 0.0f, 40.0f,
      //                   "%.0f");
      configSliderFloat(_("小图跳过阈值"), &g_config.smallImageSkipRatio, 0.0f,
                        1.0f, "%.2f");
      // (#16994/#16995/#16996) 两个长按判定滑条相邻放置:
      // 阈值=按住超过即判定长按(右键长按/锚点长按线框整体拖动/键盘长按切图
      // 启动延迟/通用长按共用); 上限=按住超过不再判定为长按
      configSliderFloat(_("长按判定阈值（秒）"), &g_config.longPressHoldSec,
                        0.1f, 2.0f, "%.1f");
      configSliderFloat(_("长按判定上限（秒）"), &g_config.longPressMaxDuration,
                        0.5f, 5.0f, "%.1f");

      // ---- 缩放（合并到交互） ----
      configSliderFloat(_("最小缩放"), &g_config.minScale, 0.0f, 0.2f, "%.2f");
      configSliderFloat(_("缩放速度"), &g_config.zoomSpeedFactor, 1.0f, 1.06f,
                        "%.3f");
      configSliderFloat(_("键盘步进"), &g_config.keyboardZoomFactor, 1.0f, 1.4f,
                        "%.2f");
      configSliderFloat(_("滚轮步进"), &g_config.wheelZoomFactor, 1.0f, 1.4f,
                        "%.2f");
      configSliderFloat(_("Ctrl缩放速度"), &g_config.ctrlZoomSpeed, 0.0f, 0.4f,
                        "%.2f");
      configSliderFloat(_("动画时长"), &g_config.zoomAnimDuration, 0.0f, 0.3f,
                        "%.2f");

}

// ---- 安全 (#3367: 插件/RPC/Lua 真实文件IO白名单) ----
static void renderGeneralSecuritySection() {
    ImGui::Separator();
    ImGui::TextColored(getAccentColor(), _("安全"));
    configCheckbox(_("允许插件/RPC/Lua 读写任意文件"), &g_config.allowAnyFileIO);
}

static void renderPhysicsTab() {
    // ---- 物理相关 (局部物理+全图动感+微风) ----
    if (ImGui::BeginTabItem(
            _("物理"), nullptr,
            (s_forceTabSwitch && s_currentTab == SettingsTab::Physics)
                ? ImGuiTabItemFlags_SetSelected
                : 0)) {
      if (!s_forceTabSwitch)
        s_currentTab = SettingsTab::Physics;
      // 内层滚动区域（内容超出时自动显示滚动条）
      ImGui::BeginChild("##physics_scroll", ImVec2(0, 0), false);
      // 滑动条宽度=内容区50%
      float contentW2 = ImGui::GetWindowContentRegionMax().x -
                        ImGui::GetWindowContentRegionMin().x;
      ImGui::PushItemWidth(contentW2 * 0.5f);
      ImGui::TextColored(getAccentColor(), _("局部物理"));
      // (#3444风主令#16823) 静态档: 局部物理不更新 → 本区(开关/滑条/恢复
      // 默认)显示为未启用且禁用, 不实际改变持久化的设置
      if (dynmode::sbGated()) ImGui::BeginDisabled();
      {
        ImGui::SameLine(0, 20);
        if (ImGui::SmallButton(_("恢复默认##cloth"))) {
          FccConfig d{};
          // physicsFps由常规-FPS模式组的恢复默认##display重置, 局部物理重置不含
          // PhysicsParams管理的字段恢复到系统参数本体(systemPhysics), 非覆盖字段恢复g_config
          PhysicsParams &gp = systemPhysics();
          // sbEnabled不直接写g_config(#10838): 由下方applySystemPhysicsToRuntime
          // 统一应用(本图swActive覆盖优先, 无覆盖时恢复默认到运行时)
          gp.sbGravity = d.sbGravity; gp.sbMeshDivisions = d.sbMeshDivisions;
          systemPhysics().swSb = d.sbEnabled; // 开关全局本体
          g_config.sbMinMass = d.sbMinMass;
          gp.sbScale = d.sbScale; gp.sbDomeHeight = d.sbDomeHeight;
          gp.sbMass = d.sbMass; gp.sbIterations = d.sbIterations;
          gp.sbDamping = d.sbDamping; gp.sbStiffness = d.sbStiffness;
          gp.sbSpringK = d.sbSpringK;
          gp.sbCollisionIterations = d.sbCollisionIterations;
          gp.sbInitialImpulse = d.sbInitialImpulse;
          gp.sbDragInfluence = d.sbDragInfluence; gp.sbNestingMassMult = d.sbNestingMassMult;
          gp.sbMaxStretch = d.sbMaxStretch;
          applySystemPhysicsToRuntime();
          s_configDirty = true; v.needsUpdate = true;
        }
      }
      {
        // 设置窗口绑运行时有效值(g_config), 修改经路由写入正确数据源(#10838)
        // (#3444) 静态档: 显示为未启用(false); 禁用域内不可交互
        bool sbOn = dynmode::sbGated() ? false : g_config.sbEnabled;
        if (ImGui::Checkbox(_("局部物理"), &sbOn)) {
          setRuntimeSbEnabled(sbOn);
          s_configDirty = true;
        }
      }
      sysSliderFloat(_("重力加速度"), &systemPhysics().sbGravity, 0.0f, 19.6f,
                     "%.1f");
      sysSliderFloat(_("布料质量"), &systemPhysics().sbMass, -120.0f, 120.0f, "%.0f");
      sysSliderInt(_("布料网格"), &systemPhysics().sbMeshDivisions, 0, 512);
      sysSliderFloat(_("物理缩放"), &systemPhysics().sbScale, 0.01f, 0.53f, "%.3f");
      sysSliderFloat(_("穹顶高度"), &systemPhysics().sbDomeHeight, 0.0f, 0.086f,
                     "%.3f");
      sysSliderInt(_("约束迭代"), &systemPhysics().sbIterations, 1, 7);
      sysSliderFloat(_("阻尼比"), &systemPhysics().sbDamping, 0.0f, 2000.0f, "%.0f");
      sysSliderFloat(_("距离刚度"), &systemPhysics().sbStiffness, 0.2f, 1.0f, "%.2f");
      sysSliderFloat(_("弹簧刚度"), &systemPhysics().sbSpringK, 0.0f, 36.0f,
                     "%.3f");
      sysSliderInt(_("碰撞迭代"), &systemPhysics().sbCollisionIterations, 0, 6);
      sysSliderFloat(_("初始冲量"), &systemPhysics().sbInitialImpulse, 0.0f, 0.02f,
                     "%.4f");
      sysSliderFloat(_("嵌套质量倍率"), &systemPhysics().sbNestingMassMult, 1.0f,
                      10.0f, "%.1f");
      sysSliderFloat(_("最大拉伸"), &systemPhysics().sbMaxStretch, 1.0f, 2.0f,
                     "%.2f");
      if (dynmode::sbGated()) ImGui::EndDisabled(); // (#3444) 局部物理禁用域收口

      ImGui::Separator();
      ImGui::TextColored(getAccentColor(), _("全图动感"));
      // (#3444) 静/节能档: 动态模式门控禁用全图动感 → 本区(开关/滑条/
      // 恢复默认)显示为未启用且禁用, 不实际改变持久化的设置
      if (dynmode::clothGated()) ImGui::BeginDisabled();
      {
        ImGui::SameLine(0, 20);
        if (ImGui::SmallButton(_("恢复默认##fullcloth"))) {
          FccConfig d{};
          PhysicsParams &gp = systemPhysics();
          // clothEnabled不直接写g_config(#10838): 由下方applySystemPhysicsToRuntime
          // 统一应用(本图swActive覆盖优先, 无覆盖时恢复默认到运行时)
          gp.swCloth = d.clothEnabled;
          gp.sbClothMeshDivisions = d.sbClothMeshDivisions;
          gp.sbClothMass = d.sbClothMass; gp.sbClothDamping = d.sbClothDamping;
          gp.sbClothStiffness = d.sbClothStiffness; gp.sbClothSpringK = d.sbClothSpringK;
          gp.sbClothDragInfluence = d.sbClothDragInfluence;
          gp.sbClothInitialImpulse = d.sbClothInitialImpulse;
          gp.sbClothMaxStretch = d.sbClothMaxStretch;
          applySystemPhysicsToRuntime();
          s_configDirty = true; v.needsUpdate = true;
        }
      }
      {
        // 设置窗口绑运行时有效值(g_config), 修改经路由写入正确数据源(#10838)
        // (#3444) 静/节能档: 显示为未启用(false); 禁用域内不可交互
        bool clothOn = dynmode::clothGated() ? false : g_config.clothEnabled;
        if (ImGui::Checkbox(_("全图动感"), &clothOn)) {
          setRuntimeClothEnabled(clothOn);
          s_configDirty = true;
        }
      }
      sysSliderInt(_("全图布料网格"), &systemPhysics().sbClothMeshDivisions, 8,
                   120);
      sysSliderFloat(_("全图布料质量"), &systemPhysics().sbClothMass, 0.01f, 30.0f,
                     "%.2f");
      sysSliderFloat(_("全图布料阻尼"), &systemPhysics().sbClothDamping, 0.0f,
                     2000.0f, "%.0f");
      sysSliderFloat(_("全图布料刚度"), &systemPhysics().sbClothStiffness, 0.6f,
                     1.0f, "%.2f");
      sysSliderFloat(_("全图布料弹簧"), &systemPhysics().sbClothSpringK, 0.0f,
                     36.0f, "%.3f");
      sysSliderFloat(_("全图布料初始冲量"), &systemPhysics().sbClothInitialImpulse,
                     0.0f, 5.0f, "%.2f");
      sysSliderFloat(_("全图布料最大拉伸"), &systemPhysics().sbClothMaxStretch,
                     1.0f, 2.0f, "%.2f");
      if (dynmode::clothGated()) ImGui::EndDisabled(); // (#3444) 全图动感禁用域收口

      ImGui::Separator();
      ImGui::TextColored(getAccentColor(), _("微风"));
      {
        ImGui::SameLine(0, 20);
        if (ImGui::SmallButton(_("恢复默认##wind"))) {
          FccConfig d{};
          PhysicsParams &gp = systemPhysics();
          gp.windIntervalMin = d.windIntervalMin; gp.windIntervalMax = d.windIntervalMax;
          gp.windForceMin = d.windForceMin; gp.windForceMax = d.windForceMax;
          gp.windDuration = d.windDuration; gp.windDirection = d.windDirection;
          gp.windConstant = d.windConstant;
          gp.windStrength = d.windStrength;
          gp.windTurbulence = d.windTurbulence;
          gp.windWavelength = d.windWavelength; gp.windFrequency = d.windFrequency;
          applySystemPhysicsToRuntime();
          s_configDirty = true; v.needsUpdate = true;
        }
      }
      {
        bool windOn = isWindEnabled();
        if (ImGui::Checkbox(_("微风开关"), &windOn)) {
          toggleWind();                           // 同步运行时状态
          g_config.windEnabled = isWindEnabled(); // 回写config持久化
          s_configDirty = true;
        }
      }
      sysSliderFloat(_("恒定风(米/秒)"), &systemPhysics().windConstant, 0.0f,
                     36.0f, "%.1f");
      sysSliderFloat(_("间歇风(米/秒)"), &systemPhysics().windStrength, 0.0f,
                     36.0f, "%.1f");
      sysSliderFloat(_("风向"), &systemPhysics().windDirection, 0.0f,
                     360.0f, "%.1f°");
      sysSliderFloat(_("湍流"), &systemPhysics().windTurbulence, 0.0f, 2.0f,
                     "%.2f");
      sysSliderFloat(_("间隔最小(秒)"), &systemPhysics().windIntervalMin, 0.0f,
                     60.0f, "%.1f");
      sysSliderFloat(_("间隔最大(秒)"), &systemPhysics().windIntervalMax, 0.0f,
                     60.0f, "%.1f");
      sysSliderFloat(_("力度最小"), &systemPhysics().windForceMin, 0.0f, 1.0f,
                     "%.3f");
      sysSliderFloat(_("力度最大"), &systemPhysics().windForceMax, 0.0f, 1.0f,
                     "%.3f");
      sysSliderFloat(_("持续时间(秒)"), &systemPhysics().windDuration, 0.1f, 3.0f,
                     "%.1f");
      sysSliderFloat(_("波纹波长"), &systemPhysics().windWavelength, 0.0f, 10.0f,
                     "%.3f");
      sysSliderFloat(_("波纹频率"), &systemPhysics().windFrequency, 0.0f, 3.0f,
                     "%.2f");

      ImGui::PopItemWidth();
      ImGui::EndChild();
      ImGui::EndTabItem();
    }
}

static void renderInputTab() {
    // ---- 键鼠设置 ----
    {
      ImGuiTabItemFlags inputFlags =
          (s_forceTabSwitch && s_currentTab == SettingsTab::Input)
              ? ImGuiTabItemFlags_SetSelected
              : 0;
      if (ImGui::BeginTabItem(_("键鼠设置"), nullptr, inputFlags)) {
        if (!s_forceTabSwitch)
          s_currentTab = SettingsTab::Input;
        keybinds().renderTab();

        // ---- 截屏全局热键设置 ----
        ImGui::Separator();
        ImGui::TextColored(getAccentColor(), _("屏幕截屏全局热键"));
        ImGui::Spacing();

        bool screenshotEnabled = g_config.screenshotEnabled;
        if (ImGui::Checkbox(_("启用屏幕截屏全局热键"), &screenshotEnabled)) {
          g_config.screenshotEnabled = screenshotEnabled;
          s_configDirty = true;
#ifdef _WIN32
          // 重新注册/注销热键
          extern bool registerScreenshotHotkeyFromConfig();
          if (screenshotEnabled) {
            registerScreenshotHotkeyFromConfig();
          } else {
            extern void unregisterScreenshotHotkey(int hotkeyId);
            unregisterScreenshotHotkey(0xFCC1);
          }
#endif
        }

        if (g_config.screenshotEnabled) {
          ImGui::TextWrapped("%s", _("按下热键启动屏幕截屏工具。可自由组合修饰键和按键。"));

          // ---- 修饰键复选框 (使用 Win32 标准 MOD_ 值) ----
          // Win32: MOD_ALT=0x0001, MOD_CONTROL=0x0002, MOD_SHIFT=0x0004, MOD_WIN=0x0008
          {
            bool hasCtrl = (g_config.screenshotHotkeyMods & 0x0002) != 0; // MOD_CONTROL
            bool hasAlt  = (g_config.screenshotHotkeyMods & 0x0001) != 0; // MOD_ALT
            bool hasShift= (g_config.screenshotHotkeyMods & 0x0004) != 0; // MOD_SHIFT
            bool hasWin  = (g_config.screenshotHotkeyMods & 0x0008) != 0; // MOD_WIN

            bool changed = false;
            if (ImGui::Checkbox(_("Ctrl"), &hasCtrl)) changed = true;
            ImGui::SameLine();
            if (ImGui::Checkbox(_("Alt"), &hasAlt)) changed = true;
            ImGui::SameLine();
            if (ImGui::Checkbox(_("Shift"), &hasShift)) changed = true;
            ImGui::SameLine();
            if (ImGui::Checkbox(_("Win"), &hasWin)) changed = true;

            if (changed) {
              int newMods = 0;
              if (hasCtrl)  newMods |= 0x0002; // MOD_CONTROL
              if (hasAlt)   newMods |= 0x0001; // MOD_ALT
              if (hasShift) newMods |= 0x0004; // MOD_SHIFT
              if (hasWin)   newMods |= 0x0008; // MOD_WIN
              // 至少需要一个修饰键
              if (newMods == 0) newMods = 0x0003; // 默认 Ctrl+Alt
              g_config.screenshotHotkeyMods = newMods;
              s_configDirty = true;
#ifdef _WIN32
              registerScreenshotHotkeyFromConfig();
#endif
            }
          }

          // ---- 当前热键显示 ----
#ifdef _WIN32
          std::string curHotkey = getCurrentScreenshotHotkeyStr();
#else
          std::string curHotkey = "Ctrl+Alt+X";
#endif
          ImGui::Text("%s: %s", _("当前截屏热键"), curHotkey.c_str());

          // ---- VK 按键选择 ----
          static const struct { int vk; const char* name; } vkOptions[] = {
            {0x58, "X"}, {0x53, "S"}, {0x41, "A"}, {0x50, "P"},
            {0x51, "Q"}, {0x5A, "Z"}, {0x43, "C"}, {0x56, "V"},
            {0x42, "B"}, {0x4E, "N"}, {0x4D, "M"}, {0x44, "D"},
            {0x46, "F"}, {0x47, "G"}, {0x52, "R"}, {0x54, "T"},
            {0x45, "E"}, {0x57, "W"}, {0x31, "1"}, {0x32, "2"},
            {0x33, "3"}, {0x34, "4"}, {0x35, "5"},
            {0x70, "F1"},  {0x71, "F2"},  {0x72, "F3"},  {0x73, "F4"},
            {0x74, "F5"},  {0x75, "F6"},  {0x76, "F7"},  {0x77, "F8"},
            {0x78, "F9"},  {0x79, "F10"}, {0x7A, "F11"}, {0x7B, "F12"},
            {0x2D, "Insert"}, {0x2E, "Delete"}, {0x2C, "PrintScreen"},
            {0x24, "Home"}, {0x23, "End"}, {0x21, "PageUp"}, {0x22, "PageDown"},
            {0x20, "Space"},
          };
          const char* curVkName = "?";
          for (auto& opt : vkOptions) {
            if (opt.vk == g_config.screenshotHotkeyVk) { curVkName = opt.name; break; }
          }

          if (ImGui::Button(_("更改截屏热键键位"))) {
            ImGui::OpenPopup("ScreenshotKeyPopup");
          }
          if (ImGui::BeginPopup("ScreenshotKeyPopup")) {
            ImGui::Text("%s", _("选择按键:"));
            ImGui::Separator();
            for (auto& opt : vkOptions) {
              bool selected = (opt.vk == g_config.screenshotHotkeyVk);
#ifdef _WIN32
              std::string fullLabel = formatScreenshotHotkeyStr(opt.vk, g_config.screenshotHotkeyMods);
#else
              std::string fullLabel = opt.name;
#endif
              if (ImGui::Selectable(fullLabel.c_str(), selected)) {
                g_config.screenshotHotkeyVk = opt.vk;
                s_configDirty = true;
#ifdef _WIN32
                registerScreenshotHotkeyFromConfig();
#endif
              }
            }
            ImGui::EndPopup();
          }
        }
        ImGui::EndTabItem();
      }
    }
}

// (#3168 refine2 §3项11) Plugins tab 拆分(#3180 commit2, 行为等价改写):
// 静态缓存/下载状态族自 renderPluginsTab 函数体提升为文件级(值初始化语义不变;
// s_exeDir 惰性构造→启动期构造, GetModuleFileNameW 值恒定无副作用),
// lambda→文件级 static 函数(捕获变量→文件级读取), 列表/安装/API区拆独立小函数。
namespace {

struct ExtPipelineState {
  bool pending = false;   // 有非hidden类型变体域=0(出生门未开)
  int types = 0;          // 本包注册的动态类型数
  int variants = 0;       // 变体已登记总数
  int slotsUploaded = 0;  // 槽域已上传GPU数
  int slotsCap = 0;       // 槽域容量
};

struct BuiltinDef {
  const char* dll;
  const char* label;
};
static const BuiltinDef kBuiltinPlugins[] = {
    {"fcc_mpv_plugin.dll", "MPV 媒体插件"},
    {"fcc_webm_plugin.dll", "WebM/AV1 视频插件"},
    {"fcc_lua_plugin.dll", "Lua 脚本引擎"},
    {"fcc_js_plugin.dll", "JS 脚本引擎"},
    {"fcc_videoenc_plugin.dll", "视频编码/录屏插件"},
};
constexpr int kBuiltinPluginN =
    (int)(sizeof(kBuiltinPlugins) / sizeof(kBuiltinPlugins[0]));

// exe 目录(进程内缓存)
static std::string s_exeDir = [] {
  wchar_t w[MAX_PATH * 4] = {};
  DWORD n = GetModuleFileNameW(nullptr, w, MAX_PATH * 4);
  return n ? fcc::pathToUtf8(std::filesystem::path(w).parent_path())
           : std::string(".");
}();

// 已加载Lua扩展包清单(Env "lua.extensions", lua插件启动/热重载发布;
// 1s 轮询 — 下载新扩展后自动变"已启用")
static std::set<std::string> s_loadedExts;
// 内置lua脚本路径映射(Env "lua.scriptPaths" 装载时发布; 勾选热装卸用)
static std::map<std::string, std::string> s_luaScriptPaths;
// #9628: 待编译注入的 owner→提交脚本路径(shader_manager状态快照;
// 注入版重编译成功后清空 → 扩展行"正在编译着色器..."→"已启用")
static std::vector<std::pair<std::string, std::string>> s_injPending;
static double s_loadedExtsAt = -10.0;

// ---- 市场下载任务上下文(每帧; 安装区状态行与下方列表伪行/行状态共用) ----
struct PluginsDlCtx {
  market::DlSnap ds;
  bool dlActive = false;
  std::string dlRepoName;  // 任务仓库名("owner/repo" 去属主段)
  int dlKind = 0;          // 0未知(URL无前缀,装时嗅探) 1插件 2扩展
};
static PluginsDlCtx s_dlCtx;

static uint64_t s_dlCancelAsked = 0;  // 已请求取消的任务代次
static uint64_t s_dlHandledTask = 0;
static std::string s_extInstalling;  // 装完待装载的扩展包名
static double s_extInstallingAt = -1e9;

// #9628: 扩展行是否有着色器在编译 — pkg与任一待编译注入的提交脚本
// 路径匹配(包目录段"/pkg/"或脚本文件名==pkg[内置lua行])。
// caller先做'\\'→'/'归一化: Windows路径(lua传入setLuaInject的_caller)
// 常为反斜杠, 不归一化则真实扩展注入编译中匹配不到(实测fish真实caller
// ="D:\work\fcc-extension-fish-pack1\fish.lua")。
static bool extShaderCompiling(const std::string& pkg) {
      for (auto& [owner, caller] : s_injPending) {
        std::string norm;
        norm.reserve(caller.size());
        for (char c : caller)
          norm.push_back(c == '\\' ? '/' : c);
        std::string seg = "/" + pkg + "/";
        if (norm.find(seg) != std::string::npos ||
            norm == pkg ||
            (norm.size() > pkg.size() + 1 &&
              norm.compare(norm.size() - pkg.size() - 1,
                           pkg.size() + 1, "/" + pkg) == 0))
          return true;
      }
      return false;
}

// #3068: 扩展资源管线就绪态(注册表+atlas真值) — 与特效面板动态类型
// 按钮同判据: 非hidden类型变体域=0 ⇒ 管线未收敛(面板按钮禁用hover
// "安装中..."), 扩展列表必须显示"安装中"+真实进度而非"已启用"
// (安装版鱼扩展实测状态分裂)。进度=atlas槽已上传x/容量y+变体已登记。
static ExtPipelineState extPipelineState(const std::string& pkg) {
      ExtPipelineState r;
      auto& reg = particles::ParticleRegistry::instance();
      std::string seg = "/" + pkg + "/";
      for (int t : reg.dynamicTypes()) {
        auto tm = reg.getTypeMeta(t);   // 快照(锁外使用零悬垂)
        if (!tm) continue;
        // 包归属: 注册者脚本路径(_caller)归一化后含 "/pkg/" 段或以
        // "/pkg" 结尾 — 与extShaderCompiling同匹配法
        std::string norm;
        norm.reserve(tm->src.size());
        for (char c : tm->src) norm.push_back(c == '\\' ? '/' : c);
        bool mine = norm.find(seg) != std::string::npos ||
                    norm == pkg ||
                    (norm.size() > pkg.size() + 1 &&
                     norm.compare(norm.size() - pkg.size() - 1,
                                  pkg.size() + 1, "/" + pkg) == 0);
        if (!mine) continue;
        r.types++;
        int dom = reg.variantDomainCount(t);
        if (!tm->hidden && dom == 0) r.pending = true;
        r.variants += dom;
        if (tm->texBase >= 0) {
          for (int sl = tm->texBase;
               sl < tm->texBase + tm->varCapacity &&
                   sl < particles::TEX_SLOT_CAPACITY;
               sl++) {
            r.slotsCap++;
            if (particles::g_particleTextures &&
                particles::g_particleTextures->slotUploaded(sl))
              r.slotsUploaded++;
          }
        }
      }
      return r;
}

static int builtinOrder(const std::string& dll) {
      for (int i = 0; i < kBuiltinPluginN; i++)
        if (_stricmp(dll.c_str(), kBuiltinPlugins[i].dll) == 0) return i;
      return -1;
}

// 取消按钮(三处复用: 未知任务状态行/插件伪行/扩展任务行; id 后缀防撞)
static void dlCancelButton(const char* idSuffix) {
      if (s_dlCancelAsked == s_dlCtx.ds.task) {
        ImGui::TextDisabled("%s", _("取消中..."));
        return;
      }
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.4f, 0.4f, 1));
      if (ImGui::SmallButton((std::string(_("取消")) + idSuffix).c_str())) {
        s_dlCancelAsked = s_dlCtx.ds.task;
        market::cancelDownload();
      }
      ImGui::PopStyleColor();
}

// 任务阶段文案(FetchingMeta=元信息查询, 慢网络下此阶段可达分钟级 —
// 显式文案防"卡死"误判)
static const char* dlPhaseText() {
      if (s_dlCtx.ds.phase == market::DlPhase::Installing) return _("安装中");
      if (s_dlCtx.ds.phase == market::DlPhase::FetchingMeta)
        return _("获取仓库信息中...");
      return _("下载中");
}

// 下载进度后缀(风主令): "3.2/11.5MB 43% 98KB/s"; total未知→"3.2MB 98KB/s"
// 速率EWMA平滑(0.25s采样), 任务代次切换自动复位
static std::string dlProgressSuffix() {
      if (s_dlCtx.ds.phase != market::DlPhase::Downloading || s_dlCtx.ds.got == 0)
        return std::string();
      static uint64_t s_spdTask = 0, s_spdPrevGot = 0;
      static double s_spdPrevT = -1e9, s_spdEwma = 0;
      double now = ImGui::GetTime();
      if (s_spdTask != s_dlCtx.ds.task) {
        s_spdTask = s_dlCtx.ds.task;
        s_spdPrevGot = s_dlCtx.ds.got;
        s_spdPrevT = now;
        s_spdEwma = 0;
      } else if (now - s_spdPrevT > 0.25) {
        if (now > s_spdPrevT && s_dlCtx.ds.got >= s_spdPrevGot)
          s_spdEwma = s_spdEwma * 0.6 +
                      ((double)(s_dlCtx.ds.got - s_spdPrevGot) / (now - s_spdPrevT)) *
                          0.4;
        s_spdPrevGot = s_dlCtx.ds.got;
        s_spdPrevT = now;
      }
      auto fmtSz = [](uint64_t b) {
        char buf[32];
        if (b >= 10ull * 1024 * 1024)
          snprintf(buf, sizeof buf, "%.0fMB", b / 1048576.0);
        else if (b >= 1024)
          snprintf(buf, sizeof buf, "%.1fKB", b / 1024.0);
        else
          snprintf(buf, sizeof buf, "%lluB", (unsigned long long)b);
        return std::string(buf);
      };
      std::string s = " " + fmtSz(s_dlCtx.ds.got);
      if (s_dlCtx.ds.total > 0) {
        s += "/" + fmtSz(s_dlCtx.ds.total);
        int pct = (int)(s_dlCtx.ds.got * 100 / s_dlCtx.ds.total);
        if (pct > 100) pct = 100;
        char pb[16];
        snprintf(pb, sizeof pb, " %d%%", pct);
        s += pb;
      }
      if (s_spdEwma > 0) {
        char sb[32];
        if (s_spdEwma >= 1048576.0)
          snprintf(sb, sizeof sb, " %.1fMB/s", s_spdEwma / 1048576.0);
        else
          snprintf(sb, sizeof sb, " %.0fKB/s", s_spdEwma / 1024.0);
        s += sb;
      }
      return s;
}

// 已加载扩展/脚本路径/待编译注入 1s轮询(原renderPluginsTab体内段搬运)
static void pluginsRefreshLoadedExts() {
      if (ImGui::GetTime() - s_loadedExtsAt > 1.0) {
        s_loadedExtsAt = ImGui::GetTime();
        s_loadedExts.clear();
        nlohmann::json jv;
        if (Env::instance().getJson("lua.extensions", jv) && jv.is_array())
          for (auto& v : jv)
            if (v.is_string()) s_loadedExts.insert(v.get<std::string>());
        s_luaScriptPaths.clear();
        if (Env::instance().getJson("lua.scriptPaths", jv) && jv.is_object())
          for (auto it = jv.begin(); it != jv.end(); ++it)
            if (it.value().is_string())
              s_luaScriptPaths[it.key()] = it.value().get<std::string>();
        s_injPending.clear();
        {
          // pending={owner:gen} + callers={owner:脚本路径}(getLuaInjectsJson
          // 每次重建, 线程安全; 仅数条目, 1s轮询成本可忽略)
          nlohmann::json inj = nlohmann::json::parse(
              shaderMgr::getLuaInjectsJson(), nullptr, false);
          if (!inj.is_discarded() && inj.contains("pending") &&
              inj["pending"].is_object() && !inj["pending"].empty()) {
            const auto& callers = inj.contains("callers") &&
                                          inj["callers"].is_object()
                                      ? inj["callers"]
                                      : nlohmann::json::object();
            for (auto it = inj["pending"].begin();
                 it != inj["pending"].end(); ++it) {
              std::string caller =
                  callers.contains(it.key()) && callers[it.key()].is_string()
                      ? callers[it.key()].get<std::string>()
                      : it.key();  // 无caller回退owner名匹配
              s_injPending.push_back({it.key(), caller});
            }
          }
        }
      }
}

// Done 一次性处理(task 代次去重): 插件→发现清单刷新(新dll即时入列);
// 扩展→记"安装中"起点(watcher 装载完成前行状态)。启动扫描未完不置
// 去重标记, 下帧重试。
static void pluginsDoneTaskHandler() {
      if (s_dlCtx.ds.st == market::DlSt::Done && s_dlHandledTask != s_dlCtx.ds.task) {
        if (s_dlCtx.dlKind == 1 && !plugins().pluginsScanned()) {
          // 插件发现刷新依赖启动扫描结束(m_discoveredDLLs 并发保护)
        } else {
          s_dlHandledTask = s_dlCtx.ds.task;
          if (s_dlCtx.dlKind == 1)
            plugins().refreshDiscoveredDLLs();
          else if (s_dlCtx.dlKind == 2) {
            s_extInstalling = s_dlCtx.dlRepoName;
            s_extInstallingAt = ImGui::GetTime();
          }
        }
      }
}

}  // namespace

// (#3168) 子函数定义于 renderPluginsTab 之后(切分自原tab体), 声明须在全局域
static void renderPluginsListSection(const std::vector<market::UpdateInfo>& updPkgs);
static void renderExtensionsListSection(const std::vector<market::UpdateInfo>& updPkgs);
static void renderPluginsInstallSection();
static void renderPluginsApiSection();

static void renderPluginsTab() {
    // ---- 扩展（安装区: 添加本地/URL下载/搜索 + 插件/扩展管理 + 插件API） ----
    if (ImGui::BeginTabItem(
            _("扩展"), nullptr,
            (s_forceTabSwitch && s_currentTab == SettingsTab::Plugins)
                ? ImGuiTabItemFlags_SetSelected
                : 0)) {
      if (!s_forceTabSwitch)
        s_currentTab = SettingsTab::Plugins;

      pluginsRefreshLoadedExts();

      // ---- 市场下载任务上下文(每帧; 安装区状态行与下方列表伪行/行状态共用) ----
      s_dlCtx.ds = market::dlSnap();
      s_dlCtx.dlActive = s_dlCtx.ds.st == market::DlSt::Working;
      s_dlCtx.dlRepoName.clear();
      s_dlCtx.dlKind = 0;
      if (!s_dlCtx.ds.repo.empty()) {
        size_t sl = s_dlCtx.ds.repo.find('/');
        s_dlCtx.dlRepoName = sl == std::string::npos ? s_dlCtx.ds.repo : s_dlCtx.ds.repo.substr(sl + 1);
        auto prefixIs = [](const std::string& s, const char* p) {
          for (size_t i = 0; p[i]; i++)
            if (s.size() <= i ||
                tolower((unsigned char)s[i]) != tolower((unsigned char)p[i]))
              return false;
          return true;
        };
        if (prefixIs(s_dlCtx.dlRepoName, "fcc-plugin-")) s_dlCtx.dlKind = 1;
        else if (prefixIs(s_dlCtx.dlRepoName, "fcc-extension-")) s_dlCtx.dlKind = 2;
      }
      pluginsDoneTaskHandler();

      // ================= 插件列表 =================
      // 更新检测(#9321轮): 扩展页可见时异步触发(内部10分钟限频+静默失败);
      // 命中的扩展包/插件 dll 行尾亮[更新](插件标记 plugins/.fcc_market.json)
      market::checkUpdatesAsync();
      auto updPkgs = market::updatesSnap();
      renderPluginsListSection(updPkgs);
      renderExtensionsListSection(updPkgs);

      if (s_pluginSettingsChanged) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.8f, 0.3f, 1));
        ImGui::TextWrapped("%s", _("设置已更改，重启程序后生效"));
        ImGui::PopStyleColor();
      }

      renderPluginsInstallSection();
      renderPluginsApiSection();

      ImGui::EndTabItem();
    }
}

static void renderPluginsListSection(const std::vector<market::UpdateInfo>& updPkgs) {
      ImGui::TextColored(getAccentColor(), _("插件"));
      {
        auto& dlls = plugins().discoveredPluginDLLs();
        std::vector<std::string> sorted(dlls.begin(), dlls.end());
        std::sort(sorted.begin(), sorted.end(),
                  [&](const std::string& a, const std::string& b) {
                    int oa = builtinOrder(a), ob = builtinOrder(b);
                    if (oa != ob) {
                      if (oa < 0) return false;  // 内置顶置
                      if (ob < 0) return true;
                      return oa < ob;
                    }
                    return _stricmp(a.c_str(), b.c_str()) < 0;
                  });

        // 待删除插件(确认弹窗在列表后统一绘制; ""=无)
        static std::string s_delPlugin;
        // (refine3#5) 已加载插件快照一次取(容器锁内拷贝, 原 plugins() 直引用
        // 访问器已删 — 扫描线程并发 push 期间锁外读=重分配竞争)
        const std::vector<LoadedPlugin> loaded = plugins().pluginsSnapshot();
        for (auto& dllName : sorted) {
          // 配置开关(默认启用; 兼容旧 mpv_enabled)
          bool enabled = true;
          auto it = g_config.pluginSwitches.find(dllName);
          if (it != g_config.pluginSwitches.end()) enabled = it->second;
          const bool isMpv = dllName.find("mpv") != std::string::npos;
          if (isMpv) enabled = enabled && g_config.mpvPluginEnabled;

          // 显示名: 内置友好名 / 已加载插件的 name+desc / DLL文件名
          std::string label = dllName;
          bool isLoaded = false;
          for (auto& p : loaded) {
            if (p.dllPath.find(dllName) != std::string::npos) {
              if (p.name[0])
                label = std::string(p.name) +
                        (p.description[0]
                             ? " — " + std::string(p.description)
                             : "");
              isLoaded = p.initialized;
              break;
            }
          }
          const int bOrder = builtinOrder(dllName);
          if (bOrder >= 0) label = _(kBuiltinPlugins[bOrder].label);
          std::string cbLabel = label + "###plug_" + dllName;

          bool newEnabled = enabled;
          // #10885: 内置插件永远启用 — 勾选框恒勾选且置灰不可去勾
          const bool builtinLocked = bOrder >= 0;
          if (builtinLocked) {
            newEnabled = true;
            ImGui::BeginDisabled();
          }
          if (ImGui::Checkbox(cbLabel.c_str(), &newEnabled)) {
            g_config.pluginSwitches[dllName] = newEnabled;
            if (isMpv) g_config.mpvPluginEnabled = newEnabled;  // 兼容旧字段
            settingsSave();
            s_pluginSettingsChanged = true;
          }
          if (builtinLocked) ImGui::EndDisabled();
          // 状态徽章(插件启停; #2583 libmpv-2.dll 已随安装包分发, 无需下载)
          ImGui::SameLine();
          if (isLoaded) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 1.0f, 0.3f, 1));
            ImGui::TextUnformatted(_("已启用"));
            ImGui::PopStyleColor();
          } else if (enabled) {
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImVec4(1.0f, 0.8f, 0.3f, 1));
            ImGui::TextUnformatted(_("重启后生效"));
            ImGui::PopStyleColor();
          } else {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.5f, 0.5f, 1));
            ImGui::TextUnformatted(_("已禁用"));
            ImGui::PopStyleColor();
          }
          // 文件名次要信息 + 内置徽章
          ImGui::SameLine();
          ImGui::TextDisabled("%s%s", bOrder >= 0 ? _("[内置] ") : "",
                              dllName.c_str());
          // 付费入口(插件单独收费): plugins/<dll主名>.market.json 声明 →
          // 状态徽章 + [付费]按钮(同扩展; 内置插件不参与)
          if (bOrder < 0) {
            static std::map<std::string, std::pair<double, bool>> s_plgPayCache;
            static std::map<std::string, extpay::Decl> s_plgPayData;
            std::string stem = dllName;
            if (stem.size() > 4 &&
                _stricmp(stem.c_str() + stem.size() - 4, ".dll") == 0)
              stem.resize(stem.size() - 4);
            bool paidFlag = false;
            extpay::Decl d;
            auto cit = s_plgPayCache.find(dllName);
            if (cit != s_plgPayCache.end() &&
                ImGui::GetTime() - cit->second.first < 5.0) {
              paidFlag = cit->second.second;
              if (paidFlag) d = s_plgPayData[dllName];
            } else {
              bool has = extpay::getDecl(stem, d);
              if (!has &&
                  extpay::loadDeclFile("plugins/" + stem + ".market.json"))
                has = extpay::getDecl(stem, d);
              paidFlag = has && d.paid;
              s_plgPayData[dllName] = d;
              s_plgPayCache[dllName] = {ImGui::GetTime(), paidFlag};
            }
            if (paidFlag) {
              std::string payId = d.id.empty() ? stem : d.id;
              extpay::Info pi = extpay::query(payId);
              if (!pi.has)
                extpay::beginTrial(payId, std::max(30, d.trialDays));
              else
                pi = extpay::query(payId);
              ImGui::SameLine();
              if (pi.paid) {
                ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.3f, 1), "%s",
                                   _("已付费"));
              } else if (extpay::trialExpired(pi)) {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1), "%s",
                                   _("试用已过期"));
                ImGui::SameLine();
                if (ImGui::SmallButton(
                        (std::string(_("付费")) + "##payplug_" + dllName)
                            .c_str()))
                  extpay::requestDialog(payId);
              } else {
                ImGui::Text(_("试用剩余%d天"), extpay::trialLeftDays(pi));
                ImGui::SameLine();
                if (ImGui::SmallButton(
                        (std::string(_("付费")) + "##payplug_" + dllName)
                            .c_str()))
                  extpay::requestDialog(payId);
              }
            }
          }
          // 有新版本: 行尾亮[更新](点击=重新下载安装, 运行中被占用 dll 走
          // *.dll.new 占位重启生效; g_updPkgs 只有市场安装的插件 — 手放/
          // 本地目录无标记不会命中)
          for (auto& u : updPkgs) {
            if (u.pkg != dllName) continue;
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImVec4(0.45f, 0.75f, 1.0f, 1));
            if (ImGui::SmallButton(
                    (std::string(_("更新")) + "##updplug_" + dllName)
                        .c_str())) {
              // 安装标记记录的分支随任务传入(旧标记无分支=空→worker查询)
              market::downloadAsync(u.repo, u.branch);
              market::clearUpdateFlag(dllName);
            }
            ImGui::PopStyleColor();
            break;
          }
          // 非内置: 本地目录→[取消](移除注册, 本地文件不动); 普通安装→[删除]
          if (bOrder < 0) {
            ImGui::SameLine();
            std::string localDir = findLocalPluginDirForDll(dllName);
            bool local = !localDir.empty();
            ImGui::PushStyleColor(
                ImGuiCol_Text, local ? ImVec4(1.0f, 0.8f, 0.3f, 1)
                                     : ImVec4(1.0f, 0.4f, 0.4f, 1));
            if (ImGui::SmallButton((std::string(local ? _("取消") : _("删除")) +
                                    "##delplug_" + dllName)
                                       .c_str())) {
              if (local) {
                // 取消: 从 config 移除该本地插件目录, 本地文件不动
                for (size_t i = 0; i < g_config.localPluginDirs.size(); i++) {
                  if (g_config.localPluginDirs[i] == localDir) {
                    g_config.localPluginDirs.erase(
                        g_config.localPluginDirs.begin() + i);
                    break;
                  }
                }
                settingsSave();
              } else {
                s_delPlugin = dllName;
                ImGui::OpenPopup(_("确认删除插件"));
              }
            }
            ImGui::PopStyleColor();
          }

        }
        if (sorted.empty())
          ImGui::TextDisabled("%s", _("未发现插件"));
        // 市场下载伪行(#9355): 插件任务进行中(dll 未落盘无实体行)列表尾部占位
        if (s_dlCtx.dlActive && s_dlCtx.dlKind == 1) {
          ImGui::TextColored(getAccentColor(), "%s", s_dlCtx.dlRepoName.c_str());
          ImGui::SameLine();
          ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.8f, 0.3f, 1));
          ImGui::Text("%s%s", dlPhaseText(),
                      dlProgressSuffix().c_str());
          ImGui::PopStyleColor();
          if (s_dlCtx.ds.phase != market::DlPhase::Installing) {
            ImGui::SameLine();
            dlCancelButton("##dlcancel_plug");
          }
        }

        // 删除状态(仅显示插件类删除任务)
        {
          market::RmSnap rs = market::removeSnap();
          if (rs.kind == market::RmKind::Plugin) {
            if (rs.st == market::RmSt::Working) {
              ImGui::TextDisabled("%s: %s", _("删除中..."), rs.name.c_str());
            } else if (rs.st == market::RmSt::Failed) {
              ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.3f, 0.3f, 1));
              ImGui::TextWrapped("%s", _(rs.message.c_str()));
              ImGui::PopStyleColor();
            }
          }
        }
        // 删除插件确认弹窗
        if (!s_delPlugin.empty() &&
            ImGui::BeginPopupModal(_("确认删除插件"), nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
          ImGui::Text(_("确认删除插件 %s ？"), s_delPlugin.c_str());
          ImGui::TextUnformatted(_("文件将改名，重启程序后完全移除。"));
          ImGui::Separator();
          if (ImGui::Button(_("删除"))) {
            g_config.pluginSwitches.erase(s_delPlugin);
            settingsSave();
            market::removeAsync(market::RmKind::Plugin, s_delPlugin);
            s_delPlugin.clear();
            ImGui::CloseCurrentPopup();
          }
          ImGui::SameLine();
          if (ImGui::Button(_("取消"))) {
            s_delPlugin.clear();
            ImGui::CloseCurrentPopup();
          }
          ImGui::EndPopup();
        }

        // (#15387) 内嵌启动脚本全局安全开关: .fcc 打开(进编辑器)时自动执行
        // 文件级元数据条目 startup.lua(lua 插件 worker)。关闭=不再执行。
        configCheckbox(_("内嵌启动脚本（打开.fcc时执行startup.lua）"),
                       &g_config.luaEmbeddedScript);
        if (ImGui::IsItemHovered())
          uiTip("%s", _("打开.fcc文档时自动执行其元数据条目 startup.lua，权限与lua插件脚本同级（文件IO/网络可达）。关闭后不再自动执行，条目仍可编辑。"));
      }
}

static void renderExtensionsListSection(const std::vector<market::UpdateInfo>& updPkgs) {
      ImGui::Dummy(ImVec2(0, 4));
      ImGui::Separator();
      ImGui::Dummy(ImVec2(0, 4));
      ImGui::TextColored(getAccentColor(), _("扩展"));
      {
        // 枚举: fpk vfs(磁盘<exe>/extensions + 包内内置合并)取目录项;
        // 磁盘不存在该包目录 → 内置(fpk), 顶置显示; 本地目录(#9320)同列表。
        // fromLocal=行来源: 磁盘/内置市场包与同名本地目录注册并存时, 磁盘行
        // 优先显示且按钮按行来源判定([删除]/[取消]), 不被同名注册劫持。
        struct ExtRow {
          std::string name;
          bool builtin;      // fpk 内置(磁盘无目录)
          bool fromLocal;    // 本地目录注册行
          std::string dir;   // fromLocal 时的本地绝对路径
          bool isBuiltinLua = false;  // lua/ 内置脚本行(勾选热装卸, #9336)
        };
        std::vector<fpk::DirEnt> ents;
        fpk::vfsListDir("extensions", ents);
        std::vector<ExtRow> pkgs;
        {
          std::error_code ec;
          std::filesystem::path extRoot =
              fcc::utf8ToPath(s_exeDir) / "extensions";
          for (auto& e : ents) {
            if (!e.isDir || e.name.empty()) continue;
            // 跳过延迟删除占位目录(*.deleted / 含删除标记)
            if (e.name.size() > 8 &&
                _stricmp(e.name.c_str() + e.name.size() - 8, ".deleted") == 0)
              continue;
            std::error_code ec2;
            if (std::filesystem::exists(extRoot / fcc::utf8ToPath(e.name) /
                                        ".__fcc_deleted__", ec2))
              continue;
            bool onDisk = std::filesystem::exists(
                extRoot / fcc::utf8ToPath(e.name), ec);
            pkgs.push_back({e.name, !onDisk, false, ""});
          }
          // 内置 lua/ 脚本(fpk vfs 磁盘+包内合并) — 算内置扩展顶置显示
          // (#2059: lua目录文件列入扩展列表); 勾选热装卸+状态与扩展包同源
          {
            std::vector<fpk::DirEnt> luaEnts;
            fpk::vfsListDir("lua", luaEnts);
            for (auto& e : luaEnts) {
              if (e.isDir || e.name.size() < 5 ||
                  _stricmp(e.name.c_str() + e.name.size() - 4, ".lua") != 0)
                continue;
              pkgs.push_back({e.name, true, false, "", true});  // builtin=顶置
            }
          }
          // 本地扩展目录(#9320): 包名=目录 basename。与磁盘/内置同名时
          // **不合并**(#9355追记: 远程安装包与本地添加目录是两个独立来源,
          // 必须分行呈现, 互不混染; 加载端 lua 扫描仍磁盘优先, 同名时本地
          // 目录被遮蔽 — 本地行仅体现注册事实)。目录间 basename 去重保留。
          std::set<std::string> localHave;
          for (auto& dir : g_config.localExtensionDirs) {
            if (dir.empty()) continue;
            std::string base =
                fcc::pathToUtf8(fcc::utf8ToPath(dir).filename());
            if (base.empty() || localHave.count(base)) continue;
            localHave.insert(base);
            pkgs.push_back({base, false, true, dir});
          }
        }
        std::sort(pkgs.begin(), pkgs.end(),
                  [](const ExtRow& a, const ExtRow& b) {
                    if (a.builtin != b.builtin) return a.builtin;  // 内置顶置
                    int c = _stricmp(a.name.c_str(), b.name.c_str());
                    if (c != 0) return c < 0;
                    // 同名双行: 磁盘/内置行在前, 本地注册行在后
                    return a.fromLocal < b.fromLocal;
                  });
        // 付费声明缓存(pkg → [时刻, 是否收费] + 声明数据): 5s 刷新,
        // 免去每帧读磁盘清单; 数据源=内存声明表(搜索/安装登记) → 磁盘清单
        static std::map<std::string, std::pair<double, bool>> s_extPayCache;
        static std::map<std::string, extpay::Decl> s_extPayData;
        for (auto& row : pkgs) {
          const std::string& pkg = row.name;
          bool builtin = row.builtin;
          bool enabled = true;
          auto it = g_config.extensionSwitches.find(pkg);
          if (it != g_config.extensionSwitches.end()) enabled = it->second;
          // 行ID: 磁盘/内置行与同名本地注册行并存(#9355追记), 后缀区分防撞
          std::string cbLabel =
              pkg + (row.fromLocal ? "###extloc_" : "###ext_") + pkg;
          bool newEnabled = enabled;
          if (ImGui::Checkbox(cbLabel.c_str(), &newEnabled)) {
            g_config.extensionSwitches[pkg] = newEnabled;
            settingsSave();
#ifdef _WIN32
            // (#2758) 扩展开关切换 → 后台 gen 子进程按新装载集重生成 atlas
            // cache+预编译 shader(开启此前未 bake 的扩展后, 其贴图/注入从下
            // 一跑起零解码零现场编译; 关闭触发的重跑内容寻址近零成本)
            selfinst::extWarmSchedule("ext-switch");
#endif
            if (row.isBuiltinLua) {
              // 立即生效(#9336): off=回调+粒子类型+lua.extensions清场,
              // on=装载; 路径取装载时发布的映射(dev树/安装版真实路径)
              std::string path;
              auto pit = s_luaScriptPaths.find(pkg);
              if (pit != s_luaScriptPaths.end()) path = pit->second;
              else path = s_exeDir + "\\lua\\" + pkg;
              if (newEnabled)
                hotreload::loadLuaScript(pkg, path);
              else
                hotreload::unloadExtensionPackage(pkg, path);
            } else {
              s_pluginSettingsChanged = true;
            }
          }
          ImGui::SameLine();
          if (s_dlCtx.dlActive && s_dlCtx.dlKind == 2 && s_dlCtx.dlRepoName == pkg && !row.fromLocal &&
              !row.isBuiltinLua && !row.builtin) {
            // 市场任务行(#9355): 仅涂在市场磁盘行 — 本地目录/内置行同名时
            // 不混染(无磁盘行时下载状态在列表尾部独立伪行); 下载中可取消,
            // zip落盘=安装中
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.8f, 0.3f, 1));
            ImGui::Text("%s%s", dlPhaseText(),
                        dlProgressSuffix().c_str());
            ImGui::PopStyleColor();
            if (s_dlCtx.ds.phase != market::DlPhase::Installing) {
              ImGui::SameLine();
              dlCancelButton("##dlcancel_extrow");
            }
          } else if (!enabled) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.5f, 0.5f, 1));
            ImGui::TextUnformatted(_("已禁用"));
            ImGui::PopStyleColor();
          } else if (s_loadedExts.count(pkg) && extShaderCompiling(pkg)) {
            // #9628: 扩展已装载但其注入着色器尚未编译完成(GL后台重编中/
            // 失败重试中) — 不显示"已启用"; 编译完成自动翻绿。
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.8f, 0.3f, 1));
            ImGui::TextUnformatted(_("正在编译着色器..."));
            ImGui::PopStyleColor();
          } else if (s_loadedExts.count(pkg)) {
            // #3068: 脚本已装载但资源管线未收敛(非hidden类型变体域=0,
            // 与面板按钮"安装中"同判据) → 真实状态"安装中"+进度(贴图槽
            // 上传/变体登记); 收敛完成自动翻绿"已启用"。#2654按需门下
            // 法线等惰性槽永不上传, 分母=槽域容量(到绿即完成, 非满额)。
            ExtPipelineState eps = extPipelineState(pkg);
            if (eps.pending) {
              ImGui::PushStyleColor(ImGuiCol_Text,
                                    ImVec4(1.0f, 0.8f, 0.3f, 1));
              if (eps.slotsCap > 0)
                ImGui::Text(_("安装中(贴图 %d/%d)"), eps.slotsUploaded,
                            eps.slotsCap);
              else
                ImGui::TextUnformatted(_("安装中"));
              ImGui::PopStyleColor();
              if (ImGui::IsItemHovered()) {
                char tip[192];
                snprintf(tip, sizeof tip,
                         _("资源管线推进中: 类型 %d · 变体已登记 %d · 贴图槽 "
                           "%d/%d 已上传"),
                         eps.types, eps.variants, eps.slotsUploaded,
                         eps.slotsCap);
                ImGui::SetTooltip("%s", tip);
              }
            } else {
              ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 1.0f, 0.3f, 1));
              ImGui::TextUnformatted(_("已启用"));
              ImGui::PopStyleColor();
            }
          } else if (pkg == s_extInstalling && !row.fromLocal &&
                     !row.isBuiltinLua &&
                     ImGui::GetTime() - s_extInstallingAt < 20.0) {
            // 市场装完待 watcher 装载/编译(#9355 "安装中"; 20s 兜底转常态)
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.8f, 0.3f, 1));
            ImGui::TextUnformatted(_("安装中"));
            ImGui::PopStyleColor();
          } else {
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImVec4(1.0f, 0.8f, 0.3f, 1));
            ImGui::TextUnformatted(_("重启后生效"));
            ImGui::PopStyleColor();
          }
          // 装完的扩展装载完成 → 清"安装中"追踪
          if (pkg == s_extInstalling && s_loadedExts.count(pkg))
            s_extInstalling.clear();
          // 来源次要信息+内置/本地徽章(与插件区同风格: 灰字徽章+相对路径)
          {
            std::string rel = row.isBuiltinLua ? ("lua/" + pkg)
                             : row.fromLocal ? row.dir
                                             : ("extensions/" + pkg);
            ImGui::SameLine();
            ImGui::TextDisabled(
                "%s%s",
                builtin ? _("[内置] ") : (row.fromLocal ? _("[本地] ") : ""),
                rel.c_str());
          }
          // 付费入口(插件/扩展单独收费): 包内 fcc_market.json 声明 →
          // 状态徽章(试用剩余N天/试用已过期/已付费) + [付费]按钮(弹出
          // 付费对话框)。无记录收费项惰性开始试用(保底30天 — 手动安装
          // 的收费扩展也必须可试用1个月)。内置(fpk)包不参与。
          if (!builtin && !row.isBuiltinLua) {
            std::string declRel = row.fromLocal
                ? (row.dir + "\\fcc_market.json")
                : ("extensions/" + pkg + "/fcc_market.json");
            bool paidFlag = false;
            extpay::Decl d;
            auto cit = s_extPayCache.find(pkg);
            if (cit != s_extPayCache.end() &&
                ImGui::GetTime() - cit->second.first < 5.0) {
              paidFlag = cit->second.second;
              if (paidFlag) d = s_extPayData[pkg];
            } else {
              bool has = extpay::getDecl(pkg, d);
              if (!has && extpay::loadDeclFile(declRel)) has = extpay::getDecl(pkg, d);
              paidFlag = has && d.paid;
              s_extPayData[pkg] = d;
              s_extPayCache[pkg] = {ImGui::GetTime(), paidFlag};
            }
            if (paidFlag) {
              std::string payId = d.id.empty() ? pkg : d.id;
              extpay::Info pi = extpay::query(payId);
              if (!pi.has)
                extpay::beginTrial(payId, std::max(30, d.trialDays));
              else
                pi = extpay::query(payId);
              ImGui::SameLine();
              if (pi.paid) {
                ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.3f, 1), "%s",
                                   _("已付费"));
              } else if (extpay::trialExpired(pi)) {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1), "%s",
                                   _("试用已过期"));
                ImGui::SameLine();
                if (ImGui::SmallButton(
                        (std::string(_("付费")) + "##pay_" + pkg).c_str()))
                  extpay::requestDialog(payId);
              } else {
                ImGui::Text(_("试用剩余%d天"), extpay::trialLeftDays(pi));
                ImGui::SameLine();
                if (ImGui::SmallButton(
                        (std::string(_("付费")) + "##pay_" + pkg).c_str()))
                  extpay::requestDialog(payId);
              }
            }
          }
          // 有新版本: 行尾亮[更新](点击=重新下载安装, g_updPkgs 只有
          // 市场安装的包 — 本地目录/内置无标记不会命中)
          for (auto& u : updPkgs) {
            if (u.pkg != pkg) continue;
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImVec4(0.45f, 0.75f, 1.0f, 1));
            if (ImGui::SmallButton(
                    (std::string(_("更新")) + "##upd_" + pkg).c_str())) {
              // 安装标记记录的分支随任务传入(旧标记无分支=空→worker查询)
              market::downloadAsync(u.repo, u.branch);
              market::clearUpdateFlag(pkg);
            }
            ImGui::PopStyleColor();
            break;
          }
          // 非内置: 按行来源 — 本地目录行→[取消](移除注册,本地文件不动);
          // 市场安装行→[删除](直接删, #9326 不弹确认); 内置无按钮
          if (!builtin) {
            const std::string& localDir = row.dir;  // 仅 fromLocal 行非空
            if (!row.fromLocal) {
              std::error_code ec;
              bool onDisk = std::filesystem::exists(
                  fcc::utf8ToPath(s_exeDir) / "extensions" /
                      fcc::utf8ToPath(pkg),
                  ec);
              if (!onDisk) {
                // fpk 内置包(无本地目录无磁盘) — 无删除按钮
                continue;
              }
            }
            ImGui::SameLine();
            ImGui::PushStyleColor(
                ImGuiCol_Text, row.fromLocal
                                   ? ImVec4(1.0f, 0.8f, 0.3f, 1)
                                   : ImVec4(1.0f, 0.4f, 0.4f, 1));
            if (ImGui::SmallButton((std::string(row.fromLocal ? _("取消")
                                                              : _("删除")) +
                                    "##delext_" + pkg)
                                       .c_str())) {
              if (row.fromLocal) {
                // 取消: config 移除 + Env 同步 + 运行期清场(回调卸载)
                // (removeLocalPkgDir 公共实现; market.remove_local RPC同源)
                removeLocalPkgDir(localDir);
              } else {
                // 直接删除(#9326): 不弹确认 — removeAsync 后台执行,
                // 行随目录消失, 失败仅红字提示
                g_config.extensionSwitches.erase(pkg);
                settingsSave();
                market::removeAsync(market::RmKind::Extension, pkg);
              }
            }
            ImGui::PopStyleColor();
          }
        }
        // 市场下载伪行(#9355): 扩展任务进行中且磁盘尚无该包行(文件未落盘)
        // → 列表尾部独立占位行; 与同名本地注册目录行是两回事, 互不混染
        {
          bool dlDiskRow = std::any_of(
              pkgs.begin(), pkgs.end(), [&](const ExtRow& r) {
                return !r.fromLocal && !r.builtin && !r.isBuiltinLua &&
                       r.name == s_dlCtx.dlRepoName;  // 市场磁盘行(下载目标)
              });
          if (s_dlCtx.dlActive && s_dlCtx.dlKind == 2 && !dlDiskRow) {
            ImGui::TextColored(getAccentColor(), "%s", s_dlCtx.dlRepoName.c_str());
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.8f, 0.3f, 1));
            ImGui::Text("%s%s", dlPhaseText(),
                        dlProgressSuffix().c_str());
            ImGui::PopStyleColor();
            if (s_dlCtx.ds.phase != market::DlPhase::Installing) {
              ImGui::SameLine();
              dlCancelButton("##dlcancel_ext");
            }
          }
        }
        // 删除状态(仅扩展类任务; 成功无提示, 行已消失)
        {
          market::RmSnap rs = market::removeSnap();
          if (rs.kind == market::RmKind::Extension) {
            if (rs.st == market::RmSt::Working) {
              ImGui::TextDisabled("%s: %s", _("删除中..."), rs.name.c_str());
            } else if (rs.st == market::RmSt::Failed) {
              ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.3f, 0.3f, 1));
              ImGui::TextWrapped("%s", _(rs.message.c_str()));
              ImGui::PopStyleColor();
            }
          }
        }
        if (pkgs.empty())
          ImGui::TextDisabled("%s",
                              _("未发现扩展（可在下方搜索或输入地址安装）"));
      }
}

static void renderPluginsInstallSection() {
      // ================= 安装区（添加本地 / URL下载 / 搜索） =================
      ImGui::Dummy(ImVec2(0, 4));
      ImGui::Separator();
      ImGui::Dummy(ImVec2(0, 4));
      {
        static char s_repoUrl[512] = "";
        market::SearchSnap ss = market::searchSnap();

        // 第一行: [添加本地扩展] — 打开目录浏览, 不复制, junction 挂载原目录
        // 注册/装载逻辑走 addLocalPkgDir 公共实现(market.add_local RPC同源)
        {
          static std::string s_localAddMsg;  // 挂载结果提示(空=无)
          if (ImGui::SmallButton(_("添加本地扩展"))) {
            s_localAddMsg.clear();
#ifdef _WIN32
            std::wstring titleW =
                fcc::utf8ToWide(_("选择要添加的本地插件/扩展目录"));
            OwnedDialogTopmostGuard topmostGuard;  // 对话框后主窗 band 被迁移则恢复
            BROWSEINFOW bi = {};
            bi.hwndOwner = g_hwnd;  // owner=主窗: 顶置模式下对话框共享topmost band不被主窗盖住
            bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
            bi.lpszTitle = titleW.c_str();
            // 模态期间帧循环暂停: 守卫代打主线程心跳(防误报"卡死")
            watchdog::ModalDialogGuard modalGuard;
            LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
            std::wstring pick;
            wchar_t pathW[MAX_PATH] = {};
            if (pidl) {
              if (SHGetPathFromIDListW(pidl, pathW) && pathW[0])
                pick = pathW;
              CoTaskMemFree(pidl);
            }
            if (!pick.empty()) {
              LocalPkgResult r = addLocalPkgDir(fcc::wideToUtf8(pick));
              if (!r.ok) s_localAddMsg = r.error;
            }
#endif
          }
          // 仅错误提示(成功无提示: 列表行即时出现)
          if (!s_localAddMsg.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.4f, 0.4f, 1));
            ImGui::TextWrapped("%s", _(s_localAddMsg.c_str()));
            ImGui::PopStyleColor();
          }
        }

        // 第二行: URL: [____________] [下载] (下载任务进行中禁用)
        {
          const char* dlBtn = _("下载");
          float dbW = ImGui::CalcTextSize(dlBtn).x +
                      ImGui::GetStyle().FramePadding.x * 2.0f;
          ImGui::AlignTextToFramePadding();
          ImGui::TextUnformatted(_("下载指定URL:"));
          ImGui::SameLine();
          ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - dbW -
                                  ImGui::GetStyle().ItemSpacing.x);
          ImGui::InputTextWithHint("##repoUrl", "https://github.com/...",
                                   s_repoUrl, sizeof(s_repoUrl));
          ImGui::SameLine();
          ImGui::BeginDisabled(s_dlCtx.dlActive);
          if (ImGui::Button(dlBtn)) {
            if (s_repoUrl[0]) market::downloadAsync(s_repoUrl);
          }
          ImGui::EndDisabled();
        }

        // 第三行: [搜索github]
        if (ImGui::Button(_("搜索github"))) market::searchAsync();

        // 搜索结果
        if (ss.st == market::SearchSt::Searching) {
          ImGui::TextDisabled("%s", _("搜索中..."));
        } else if (ss.st == market::SearchSt::Failed) {
          ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.3f, 0.3f, 1));
          ImGui::TextWrapped("%s", _(ss.error.c_str()));
          ImGui::PopStyleColor();
        } else if (ss.st == market::SearchSt::Done) {
          // 过滤已安装项(#9355追记): 仅按磁盘目录判定(远程安装事实);
          // 同名本地注册目录不算 — 本地行与远程安装是独立条目, 仍可下载。
          // 下载任务进行中的项也隐藏(#10644: 点击下载即从结果列表移除,
          // 任务状态由扩展/插件列表行或伪行体现; 取消/失败后自动回来)
          std::vector<const market::Repo*> visible;
          {
            std::error_code ec;
            std::filesystem::path extRoot =
                fcc::utf8ToPath(s_exeDir) / "extensions";
            for (auto& r : ss.repos) {
              if (s_dlCtx.dlActive && r.fullName == s_dlCtx.ds.repo) continue;  // 下载中
              if (r.name.rfind("fcc-extension-", 0) == 0) {
                auto dir = extRoot / fcc::utf8ToPath(r.name);
                if (std::filesystem::exists(dir, ec) &&
                    !std::filesystem::exists(dir / ".__fcc_deleted__", ec))
                  continue;  // 已安装到磁盘
              }
              visible.push_back(&r);
            }
          }
          if (visible.empty()) {
            ImGui::TextDisabled("%s",
                                _("未找到 fcc-plugin- / fcc-extension- 项目"));
          } else {
            float listH =
                std::min(dpi(170.0f), dpi(28.0f) * (float)visible.size());
            if (ImGui::BeginChild("##mktList", ImVec2(-1, listH), true)) {
              for (auto* pr : visible) {
                const market::Repo& r = *pr;
                // 付费声明(搜索时拉取; 记账id=清单id或仓库名): 未付费收费项
                // → [试用]按钮+价格标签; 已付费/免费 → [下载](风主令)
                const std::string payId =
                    r.payId.empty() ? r.name : r.payId;
                extpay::Info payInfo;
                if (r.paid) payInfo = extpay::query(payId);
                const bool trialBtn = r.paid && !payInfo.paid;
                const char* dlLabel = trialBtn ? _("试用") : _("下载");
                ImGui::TextColored(ImVec4(0.95f, 0.8f, 0.3f, 1), "\u2605%d",
                                   r.stars);
                ImGui::SameLine();
                // 名称+描述(右侧预留 价格标签/详情/下载 按钮宽度, 描述自动换行)
                float priceW = 0.0f;
                std::string priceTag;
                if (r.paid && !r.price.empty()) {
                  priceTag = std::string(_("付费")) + " " + r.price;
                  priceW = ImGui::CalcTextSize(priceTag.c_str()).x +
                           ImGui::GetStyle().ItemSpacing.x;
                }
                float btnsW =
                    ImGui::CalcTextSize(_("详情")).x +
                    ImGui::CalcTextSize(dlLabel).x +
                    ImGui::GetStyle().FramePadding.x * 4.0f +
                    ImGui::GetStyle().ItemSpacing.x * 3.0f + priceW;
                std::string line = r.fullName;
                if (!r.description.empty()) line += " — " + r.description;
                // fcc-extension-* 染蓝区分插件(黄白)
                ImVec4 nameCol =
                    (r.name.rfind("fcc-extension-", 0) == 0)
                        ? ImVec4(0.45f, 0.75f, 1.0f, 1)
                        : ImGui::GetStyleColorVec4(ImGuiCol_Text);
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() +
                                       ImGui::GetContentRegionAvail().x -
                                       btnsW);
                ImGui::TextColored(nameCol, "%s", line.c_str());
                ImGui::PopTextWrapPos();
                // 右对齐 [价格][详情][下载/试用]: 锚点须预留全宽, 否则被裁剪
                {
                  float detBtnW = ImGui::CalcTextSize(_("详情")).x +
                                  ImGui::GetStyle().FramePadding.x * 2.0f;
                  float dlBtnW = ImGui::CalcTextSize(dlLabel).x +
                                 ImGui::GetStyle().FramePadding.x * 2.0f;
                  ImGui::SameLine();
                  ImGui::SetCursorPosX(
                      ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x -
                      detBtnW - dlBtnW -
                      ImGui::GetStyle().ItemSpacing.x * 2.0f - priceW);
                }
                // 价格标签(收费项): 橙色"付费 ¥xx"
                if (!priceTag.empty()) {
                  ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1), "%s",
                                     priceTag.c_str());
                  ImGui::SameLine();
                }
                // 详情 = 浏览器打开项目主页(GitHub API 限流无关, 稳定)
                if (ImGui::SmallButton(
                        (std::string(_("详情")) + "##det_" + r.fullName)
                            .c_str())) {
                  std::string url = r.htmlUrl.empty()
                                        ? "https://github.com/" + r.fullName
                                        : r.htmlUrl;
                  ShellExecuteW(nullptr, L"open",
                                fcc::utf8ToWide(url).c_str(), nullptr,
                                nullptr, SW_SHOWNORMAL);
                }
                // 下载/试用(#9355): 点击即入列表(伪行/任务行); 单任务串行,
                // 进行中禁用防无效点击。收费未付费 → [试用](记录试用期起点,
                // 保底30天)后下载; 已付费/免费 → [下载]
                ImGui::SameLine();
                ImGui::BeginDisabled(s_dlCtx.dlActive);
                if (ImGui::SmallButton(
                        (std::string(dlLabel) + "##dl_" + r.fullName)
                            .c_str())) {
                  // 搜索结果自带默认分支 → 跳过元信息API查询(慢网络省数分钟)
                  if (trialBtn)
                    extpay::beginTrial(payId, std::max(30, r.trialDays));
                  market::downloadAsync(r.fullName, r.branch);
                }
                ImGui::EndDisabled();
              }
            }
            ImGui::EndChild();
            // 风险提示(风主令): 搜索结果列表下方(仅有结果时显示)
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.6f, 0.6f, 1));
            ImGui::TextWrapped(
                "%s",
                _("第三方 插件/扩展 的行为不受本软件完全控制，下载前需充分"
                  "了解风险并承担下载使用的一切后果。"));
            ImGui::PopStyleColor();
          }
        }

        // 下载任务状态: 失败红字必显; 取消确认灰字; 未知类型(URL无前缀,
        // 归属列表装时才知)的进行中状态与[取消]在此 — 已知类型经列表行显示
        if (s_dlCtx.ds.st == market::DlSt::Failed) {
          ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.3f, 0.3f, 1));
          ImGui::TextWrapped("%s", _(s_dlCtx.ds.message.c_str()));
          ImGui::PopStyleColor();
        } else if (s_dlCtx.ds.st == market::DlSt::Cancelled) {
          ImGui::TextDisabled("%s: %s", _("已取消"), s_dlCtx.ds.repo.c_str());
        } else if (s_dlCtx.dlActive && s_dlCtx.dlKind == 0) {
          ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.8f, 0.3f, 1));
          ImGui::Text("%s%s", dlPhaseText(),
                      dlProgressSuffix().c_str());
          ImGui::PopStyleColor();
          if (s_dlCtx.ds.phase != market::DlPhase::Installing) {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", s_dlCtx.ds.repo.c_str());
            ImGui::SameLine();
            dlCancelButton("##dlcancel_url");
          } else {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", s_dlCtx.ds.repo.c_str());
          }
        }
      }
}

static void renderPluginsApiSection() {
      // ================= 插件API（折叠, 默认隐藏） =================
      ImGui::Dummy(ImVec2(0, 4));
      ImGui::Separator();
      ImGui::Dummy(ImVec2(0, 4));
      {
        static bool s_apiShown = false;
        if (ImGui::Button(s_apiShown ? _("隐藏插件API") : _("插件API")))
          s_apiShown = !s_apiShown;
        if (s_apiShown) {
          // 头文件内容: 运行期读取(安装版 <exe>/include/ → 开发树
          // src/plugins/ → fpk vfs), 不再编译进 exe(防文档漂移)
          static std::string s_apiText;
          static bool s_apiLoaded = false;
          if (!s_apiLoaded) {
            s_apiLoaded = true;
            bool got = false;
            auto tryRead = [&](const std::filesystem::path& p) {
              std::error_code ec;
              if (got || !std::filesystem::exists(p, ec) ||
                  !std::filesystem::is_regular_file(p, ec))
                return;
              std::ifstream f(p, std::ios::binary);
              if (!f) return;
              std::ostringstream ss;
              ss << f.rdbuf();
              s_apiText = ss.str();
              got = !s_apiText.empty();
            };
            tryRead(fcc::utf8ToPath(s_exeDir) / "include" /
                    "fcc_plugin_api.h");
            if (!got) {  // 开发树: exe 在 build/*, 源码在 <root>/src/plugins
              std::filesystem::path q = fcc::utf8ToPath(s_exeDir);
              for (int up = 0; up < 6 && !got; up++) {
                tryRead(q / "src" / "plugins" / "fcc_plugin_api.h");
                std::filesystem::path parent = q.parent_path();
                if (parent == q) break;
                q = parent;
              }
            }
            if (!got) {  // fpk 包内副本
              std::vector<uint8_t> buf;
              if (fpk::vfsRead("include/fcc_plugin_api.h", buf) &&
                  !buf.empty()) {
                s_apiText.assign(buf.begin(), buf.end());
                got = true;
              }
            }
            if (!got)
              s_apiText = _("插件API文件缺失，重新安装程序可恢复");
          }
          float apiTextH =
              std::max(dpi(150.0f), ImGui::GetContentRegionAvail().y);
          static std::string s_apiBuf;  // 只读展示缓冲(NUL安全)
          s_apiBuf = s_apiText;
          ImGui::InputTextMultiline("##apiHeader", s_apiBuf.data(),
                                    s_apiBuf.size() + 1, ImVec2(-1, apiTextH),
                                    ImGuiInputTextFlags_ReadOnly);
        }
      }
}

static void renderAboutTab() {
    // ---- 关于 ----
    if (ImGui::BeginTabItem(
            _("关于"), nullptr,
            (s_forceTabSwitch && s_currentTab == SettingsTab::About)
                ? ImGuiTabItemFlags_SetSelected
                : 0)) {
      if (!s_forceTabSwitch)
        s_currentTab = SettingsTab::About;
      // 内层滚动区域（#13855 风主令：与其他标签页一致，TabBar/关闭按钮不随内容滚动）
      ImGui::BeginChild("##about_scroll", ImVec2(0, 0), false);

      // 应用名+版本号(#15561 风主令: 字体/大小/颜色式样与信息栏一致 + 悬浮随机特效)
      //   信息栏口径: 应用名 baseSize 绿(80,220,80)粗体, 版本号 baseSize*0.8 蓝(80,160,255)
      //   → 与图片左下角徽标/音乐视频面板完全同源(cornerabout::drawNameVersion)
      {
        ImGui::Dummy(ImVec2(0, 10));   // 与标签页头部的间距(原布局保持)
        const char *appName = cornerabout::appName();
        const char *appVer = cornerabout::version();
        const float base = ImGui::GetStyle().FontSizeBase;
        const float namePx = base, verPx = base * 0.8f;
        ImFont *fnt = ImGui::GetFont();
        const float nameW = fnt->CalcTextSizeA(namePx, FLT_MAX, 0.0f, appName).x;
        const float nameH = fnt->CalcTextSizeA(namePx, FLT_MAX, 0.0f, appName).y;
        const float verW = fnt->CalcTextSizeA(verPx, FLT_MAX, 0.0f, appVer).x;
        const float gap = fnt->CalcTextSizeA(namePx, FLT_MAX, 0.0f, " ").x;

        // 占位条目(悬浮命中): ItemSize 仅推进布局光标, 必须 ItemAdd 登记矩形才有 hover(#15568)
        ImVec2 pos = ImGui::GetCursorScreenPos();
        ImGui::ItemSize(ImVec2(nameW + gap + verW, nameH));
        bool hov = false;
        if (ImGui::ItemAdd(ImRect(pos, ImVec2(pos.x + nameW + gap + verW, pos.y + nameH)),
                           ImGui::GetID("##about_namever")))
          hov = ImGui::IsItemHovered();
        if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        cornerabout::drawNameVersion(ImGui::GetWindowDrawList(), ImGui::GetTime(), pos.x, pos.y,
                                     namePx, verPx, 1.0f, hov, cornerabout::kSlotSettings);
      }

      ImGui::Dummy(ImVec2(0, 8));
      ImGui::Separator();
      ImGui::Dummy(ImVec2(0, 6));

      // exe 目录(进程内缓存; 关于页各文档按钮共用; 扩展页同名变量
      // 作用域仅限该 tab)
      static std::string s_aboutExeDir = [] {
        wchar_t w[MAX_PATH * 4] = {};
        DWORD n = GetModuleFileNameW(nullptr, w, MAX_PATH * 4);
        return n ? fcc::pathToUtf8(std::filesystem::path(w).parent_path())
                 : std::string(".");
      }();

      // 软件简介（#2977: 每10秒从池中随机换句。池存中文键, 渲染时经 _()
      // 查表, 语言切换即时生效; tab 不可见期间本段不执行=计时自然暂停,
      // 切回时帧间隔>0.5s 重置计时窗, 避免一露面就立即跳句）
      static const char *kIntroPool[] = {
          "在你珍藏的风景照片中加一些风，让鲜活的记忆重新呈现。",
          "清风徐来，把你的图库变成真正的宝藏。",
          "疾风知劲草！",
          "年华易老，岁月无痕，光影流年，来去如风。",
          "大鹏一日同风起，扶摇直上九万里。",
          "长风破浪会有时，直挂云帆济沧海。",
          "忽如一夜春风来，千树万树梨花开。",
          "清风晚照，皆是归途风景。",
          "风起于青萍之末，浪成于微澜之间。",
          "愿千里同风，四海升平。",
      };
      static int s_introIdx = -1;           // 当前句下标(-1=未选)
      static double s_introDeadline = -1;   // 下次换句时刻(ImGui时钟)
      static double s_introLastFrame = -1;  // 上帧时刻(tab 中断检测)
      const double now = ImGui::GetTime();
      const int n = (int)IM_ARRAYSIZE(kIntroPool);
      if (s_introLastFrame < 0 || now - s_introLastFrame > 0.5)
        s_introDeadline = now + 10.0;  // 首帧/tab 切回: 重新起算 10s
      s_introLastFrame = now;
      if (s_introIdx < 0) {
        s_introIdx = (int)(frand::u32() % n);  // 首次显示: 全池均匀随机
      } else if (now >= s_introDeadline) {
        // 均匀避开当前句: 偏移+1 取模
        s_introIdx = (s_introIdx + 1 + (int)(frand::u32() % (n - 1))) % n;
        s_introDeadline = now + 10.0;
      }
      ImGui::TextColored(getAccentColor(), _("软件简介"));
      ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
      {
        // (#15594 风主令) 预留当前语言全部随机句的最大显示高度: 各句经换行后行数
        // 不等, 若按当前句实测高度布局则每10s换句时下方内容/窗口高度跳动。
        // 语言或换行宽变化才重测池内全句, 恒定占位 maxH, 短句用 Dummy 补足差额
        const float wrapW =
            ImGui::GetWindowContentRegionMax().x - ImGui::GetCursorPosX();
        static std::string s_introMeasLang;
        static float s_introWrapW = -1.0f, s_introMaxH = 0.0f;
        const std::string lang = I18n::instance().currentLanguageCode();
        if (lang != s_introMeasLang || wrapW != s_introWrapW) {
          s_introMeasLang = lang;
          s_introWrapW = wrapW;
          s_introMaxH = 0.0f;
          for (const char *k : kIntroPool)
            s_introMaxH = std::max(
                s_introMaxH, ImGui::CalcTextSize(_(k), nullptr, false, wrapW).y);
        }
        const char *txt = _(kIntroPool[s_introIdx]);
        const float txtH = ImGui::CalcTextSize(txt, nullptr, false, wrapW).y;
        ImGui::TextUnformatted(txt);
        if (s_introMaxH > txtH)
          ImGui::Dummy(ImVec2(0, s_introMaxH - txtH));
      }
      ImGui::PopTextWrapPos();

      // 使用说明(#15562/#15574 风主令): 中文指向 docs/user-instruction.md, 其他语言指向
      // 英文版 user-instruction-en.md(GitHub blob 直链, 浏览器打开); 链接名带下划线、无提示
      {
        ImGui::Dummy(ImVec2(0, 4));
        if (aboutLink(_("查看使用说明"), getAccentColor())) {
          const char *url = I18n::instance().currentLanguageCode() == "zh_CN"
                                ? "https://github.com/feng5313/fcc/blob/main/docs/user-instruction.md"
                                : "https://github.com/feng5313/fcc/blob/main/docs/user-instruction-en.md";
          ShellExecuteW(nullptr, L"open", fcc::utf8ToWide(url).c_str(), nullptr, nullptr,
                        SW_SHOWNORMAL);
        }
      }

      // 官方网站: 点击访问(URL 附带单向散列设备标识令牌——仅为SHA256散列,
      // 不含硬件/账户原文、无隐私; 站点识别访问来源; 风主令 #12400)
      // (#15574) 链接名改「访问网站：<url>」带下划线、无 hover 提示
      {
        ImGui::Dummy(ImVec2(0, 4));
        const std::string siteText =
            std::string(_("访问网站")) +
            (I18n::instance().currentLanguageCode() == "zh_CN" ? "：" : ": ") +
            "https://fcc.zyfun.com";
        if (aboutLink(siteText.c_str(), getAccentColor())) {
          // 每日至多2次（与服务器日配额一致, #12412）; 超限 visitUrl() 返回空——不跳转
          // URL 附带语言标记（风主指示）: 服务器按 lang 提供站点语言, 无标记默认英语
          std::string u = pay::site::visitUrl();
          if (!u.empty()) {
            const std::string code = I18n::instance().currentLanguageCode();
            std::string sub;
            if (code == "zh_CN") sub = "zh";
            else if (code == "en_US") sub = "en";
            else if (code == "de_DE") sub = "de";
            else if (code == "es_ES") sub = "es";
            else if (code == "fr_FR") sub = "fr";
            else if (code == "ja_JP") sub = "ja";
            if (!sub.empty())
              u += (u.find('?') != std::string::npos ? "&lang=" : "?lang=") + sub;
            std::wstring url = fcc::utf8ToWide(u);
            ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
          }
        }
      }

      ImGui::Dummy(ImVec2(0, 6));
      ImGui::Separator();
      ImGui::Dummy(ImVec2(0, 6));

      // 用户协议: 展开/收起按钮 + i18n 版全文（#13868：完全展开无内滚动条，
      // 外部 about_scroll 滚动；点击文本框外部收起）
      {
        static bool s_uaShown = false;
        static int s_uaOpenFrame = -1;
        if (ImGui::Button(s_uaShown ? _("隐藏用户协议") : _("用户协议"))) {
          s_uaShown = !s_uaShown;
          if (s_uaShown) s_uaOpenFrame = ImGui::GetFrameCount();
        }
        if (s_uaShown) {
          // (#16316 风主令) 与安装/分享向导协议页统一: i18n 版用户协议
          // (selfinst::userAgreementText 组装, zh=LICENSE 中文全文,
          // 非中文=本地化概要+以中文版为准+中文全文; 语言切换后重新
          // 展开即生效)。
          const std::string& ua = selfinst::userAgreementText();
          if (ImGui::BeginChild(
                  "##uaFull", ImVec2(-1, 0),
                  ImGuiChildFlags_FrameStyle | ImGuiChildFlags_AutoResizeY)) {
            ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
            ImGui::TextUnformatted(ua.c_str(), ua.c_str() + ua.size());
            ImGui::PopTextWrapPos();
          }
          ImGui::EndChild();
          // 点击文本框外部 → 收起（#13868；展开当帧豁免防点开即被自身点击收起）
          if (ImGui::GetFrameCount() != s_uaOpenFrame &&
              ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
              !ImGui::IsItemHovered())
            s_uaShown = false;
        }
      }

      ImGui::Dummy(ImVec2(0, 6));

      // 第三方开源许可: 展开/收起按钮 + 全文（#13868：完全展开无内滚动条，
      // 外部 about_scroll 滚动；点击文本框外部收起）
      {
        static bool s_licShown = false;
        static int s_licOpenFrame = -1;
        if (ImGui::Button(s_licShown ? _("隐藏第三方开源许可")
                                     : _("第三方开源许可"))) {
          s_licShown = !s_licShown;
          if (s_licShown) s_licOpenFrame = ImGui::GetFrameCount();
        }
        if (s_licShown) {
          // 许可清单: 运行期读取(安装版 <exe>/ → 开发树 <root>/3rd/),
          // 不编译进 exe(防文档漂移)
          static std::string s_licText;
          static bool s_licLoaded = false;
          if (!s_licLoaded) {
            s_licLoaded = true;
            bool got = false;
            auto tryRead = [&](const std::filesystem::path& p) {
              std::error_code ec;
              if (got || !std::filesystem::exists(p, ec) ||
                  !std::filesystem::is_regular_file(p, ec))
                return;
              std::ifstream f(p, std::ios::binary);
              if (!f) return;
              std::ostringstream ss;
              ss << f.rdbuf();
              s_licText = ss.str();
              got = !s_licText.empty();
            };
            tryRead(fcc::utf8ToPath(s_aboutExeDir) /
                    "THIRD_PARTY_LICENSES.md");
            if (!got) {  // 开发树: exe 在 build/*, 文档在 <root>/3rd/
              std::filesystem::path q = fcc::utf8ToPath(s_aboutExeDir);
              for (int up = 0; up < 6 && !got; up++) {
                tryRead(q / "3rd" / "THIRD_PARTY_LICENSES.md");
                std::filesystem::path parent = q.parent_path();
                if (parent == q) break;
                q = parent;
              }
            }
            if (!got)
              s_licText = _("第三方开源许可文件缺失，重新安装程序可恢复");
          }
          if (ImGui::BeginChild(
                  "##licFull", ImVec2(-1, 0),
                  ImGuiChildFlags_FrameStyle | ImGuiChildFlags_AutoResizeY)) {
            ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
            ImGui::TextUnformatted(s_licText.c_str(),
                                   s_licText.c_str() + s_licText.size());
            ImGui::PopTextWrapPos();
          }
          ImGui::EndChild();
          // 点击文本框外部 → 收起（#13868；展开当帧豁免防点开即被自身点击收起）
          if (ImGui::GetFrameCount() != s_licOpenFrame &&
              ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
              !ImGui::IsItemHovered())
            s_licShown = false;
        }
      }

      ImGui::Dummy(ImVec2(0, 6));
      ImGui::Separator();
      ImGui::Dummy(ImVec2(0, 4));

      // 构建信息
      ImGui::TextDisabled(_("版本: %s  编译时间: %s %s"), FCC_VERSION_STR,
                          FCC_BUILD_DATE, FCC_BUILD_TIME);

      // GitHub 版专属区块（FCC_GITHUB）: 「付费或捐赠」(docs/pay.md §4.2.1, 渲染
      // 语义全在密文模块)。「反馈与贡献」区块（token 管理 + 加星支持）已按
      // 作者要求移除（2026-10-20）；token 配置入口在崩溃报告窗口内嵌区。
      // 崩溃报告 UI 在独立窗口。非 GitHub 版不编译 → 关于页无此区块。
      // 安装程序版不显示（风主令: 安装向导场景无付费语义）。
#ifdef GITHUB
      if (!selfinst::g_installerMode)
        pay::renderAboutPaySection();
#endif

      // 关于页「愿望树」类别（#13745 风主令：用户改进意见系统，挂载于「更新」上方；
      // 类别文字右侧显示当前未消耗愿望星数（矢量五角星+N），默认折叠）
      wish::renderAboutWishSection();

      // 关于页「更新」区块（docs/pay.md §4.5；明文通用语义，
      // 挂载于「付费或捐赠」与「安装目录」之间）
      upd::renderAboutUpdateSection();

      // ---- 安装目录操作 ----
      ImGui::Dummy(ImVec2(0, 6));
      ImGui::Separator();
      ImGui::Dummy(ImVec2(0, 4));
      ImGui::TextColored(getAccentColor(), _("安装目录"));
      {
        // 实际安装路径(#3209 风主令): 进程 exe 所在目录, 自动换行防长路径溢出
        ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
        ImGui::TextDisabled("%s", s_aboutExeDir.c_str());
        ImGui::PopTextWrapPos();

        // 状态快照(工作线程 → 主线程)
        int phase;
        float prog;
        std::string target, error;
        {
          std::lock_guard<std::mutex> lk(g_repack.mtx);
          phase = g_repack.phase;
          prog = g_repack.progress;
          target = g_repack.target;
          error = g_repack.error;
        }
        bool busy = (phase == 1 || phase == 2);
        ImGui::BeginDisabled(busy);
        // 打开安装目录: 系统文件浏览器(资源管理器)打开 exe 所在目录
        // (快捷键 open_install_dir / Ctrl+Shift+O 共用入口)
        if (ImGui::Button(_("打开安装目录")))
          openInstallDir();
        if (ImGui::IsItemHovered())
          uiTip("%s", _("在系统文件管理器中打开程序所在目录"));
        ImGui::SameLine();
        // 重新打包安装程序: 系统另存为窗口指定路径 → makeInstaller 打包
        // 安装目录全部程序与数据(缓存/运行期配置除外), 保留用户新增的
        // 额外脚本/Shader/数据
        if (ImGui::Button(_("重新打包安装程序")))
          startRepackFlow();  // 忙时内部直接忽略
        if (ImGui::IsItemHovered())
          uiTip(
              "%s",
              _("把安装目录的程序和所有数据（缓存除外）重新打包为安装程序"));
        ImGui::SameLine();
        // 卸载(#3209 风主令): 仅已安装布局显示(exe 旁有卸载器 uninstall.exe;
        // 绿色版/开发树无卸载语义 → 不显示, 判据先例 #3206 assocSetupAllowed
        // 的已安装布局臂)。点击启动卸载器, 确认与执行由其自带对话框承担
        // (其内部先终止本进程, 仅删除安装文件, 用户数据/配置/订单保留)。
        static const bool s_hasUninstaller = [] {
          std::error_code ec;
          return std::filesystem::exists(
              fcc::utf8ToPath(s_aboutExeDir) / "uninstall.exe", ec);
        }();
        if (s_hasUninstaller) {
          if (ImGui::Button(_("卸载"))) {
            std::filesystem::path un =
                fcc::utf8ToPath(s_aboutExeDir) / "uninstall.exe";
            HINSTANCE h = ShellExecuteW(nullptr, L"open", un.c_str(), nullptr,
                                        nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(h) <= 32)
              v.showToast(_("运行卸载程序失败"));
          }
          if (ImGui::IsItemHovered())
            uiTip("%s", _("运行卸载程序移除本软件（用户数据与配置保留）"));
        }
        ImGui::EndDisabled();

        // 打包状态行(进度 / 结果; 结果常驻显示至下次打包)
        if (phase == 1) {
          ImGui::TextDisabled("%s", _("正在选择保存位置..."));
        } else if (phase == 2) {
          ImGui::ProgressBar(prog, ImVec2(-1, 0));
          ImGui::TextDisabled("%s", _("正在打包安装程序..."));
        } else if (phase == 3 && !target.empty()) {
          ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
          ImGui::TextColored(ImVec4(0.31f, 0.86f, 0.31f, 1.0f), "%s: %s",
                             _("打包完成"), target.c_str());
          ImGui::PopTextWrapPos();
        } else if (phase == 4 && !error.empty()) {
          ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
          ImGui::TextColored(ImVec4(0.90f, 0.30f, 0.30f, 1.0f), "%s",
                             error.c_str());
          ImGui::PopTextWrapPos();
        }
      }

      ImGui::EndChild();
      ImGui::EndTabItem();
    }
}

// ============================================================================
// 图片参数窗口渲染 (per-image) — 仿照设置窗口
// ============================================================================

void renderPhysicsParamsWindow() {
  static psnap::Ctx s_snapCtx;   // 统一吸附管理器 (#2603)
  // 开合沿检测: (重)打开时强制从.fcc.json重载滤镜数据(期间可能经编辑器改过)
  static bool s_ppOpenPrev = false;
  bool ppJustOpened = (s_physicsParamsOpen && !s_ppOpenPrev);
  s_ppOpenPrev = s_physicsParamsOpen;

  if (!s_physicsParamsOpen) {
    psnap::close(s_snapCtx);
    return;
  }


  s_physicsParamsWinValid = false;


  // 获取/创建当前图片的物理参数
  const std::string &imgPath = g_overlay.currentImage;
  if (imgPath.empty()) {
    closePhysicsParams();
    return;
  }

  // 确保有PhysicsParams entry
  auto &params = g_overlay.imagePhysics[imgPath];
  if (!params.active) {
    // 首次打开: 以系统物理参数(全局默认值)为编辑基线。
    // 不用当前g_config — g_config是运行时有效值, 可能承载其它来源的写入;
    // 系统参数与全图参数是两份独立数据。已有声浪覆盖保持不变(独立数据)。
    float autoIdleMult = params.airwaveActive ? params.airwaveIdleMult
                                              : g_config.airwaveIdleMult;
    params.adoptPhysicsFrom(systemPhysics());
    params.active = true;
    params.airwaveIdleMult = autoIdleMult; // 保持当前自动逻辑值
  }
  // 无设置覆盖时阴影开关基线=当前有效值(本图覆盖或全局)
  // 隐藏/顶置同基线原则 — 首次使用“设置”以当前有效/运行态为初值
  // (物理覆盖已激活但从未用过“设置”的图也取基线;
  //  adoptPhysicsFrom 保留设置字段不重置, 已有覆盖不进此分支)
  if (!params.settingsActive) {
    params.shadow = imageShadowEnabled();
    params.hidden = v.imageHidden;
    params.topmost = imageAlwaysOnTop();
  }
  // 效果开关同基线原则 (#10838): 无swActive覆盖时以当前运行时有效值为初值
  // (g_config承载有效值 — 本图airwaveActive声浪覆盖时airwaveSoundField已含)
  if (!params.swActive) {
    params.swCloth = g_config.clothEnabled;
    params.swSb = g_config.sbEnabled;
    params.swAirwave = g_config.airwaveEnabled;
    params.swSoundField = g_config.airwaveSoundField;
  }

  // (#2581) 超大字体自适应：初始尺寸/最小约束随UI字号等比放大
  // (#2603) 初始尺寸与天气面板一致(360x660, 上限不出屏)
  const float initW = (std::min)(uiPx(360.0f), v.screenW - 16.0f);
  const float initH = (std::min)(uiPx(660.0f), v.screenH - 16.0f);
  float imgCX = v.screenW * 0.5f + v.offsetX;
  float imgCY = v.screenH * 0.5f + v.offsetY;
  ImGui::SetNextWindowSize(ImVec2(initW, initH), ImGuiCond_Appearing);
  // 宽度纳入内容自动计算(语言切换长文字/按钮不截断): AlwaysAutoResize使
  // 所有行含按钮宽度参与auto-fit; 高度锁定视口(initH) min=max, 超出出滚动条
  ImGui::SetNextWindowSizeConstraints(ImVec2(uiPx(360), initH),
                                      ImVec2(v.screenW, initH));
  // 统一吸附管理器 (#2603): 默认吸附图片左缘(面板右缘贴图片左缘, 顶对齐),
  // 拖拽可换边/解除; freeX/freeY 仅在无持久化记录且无吸附时兜底
  psnap::frame(s_snapCtx, {/*snapX*/ 2, /*snapY*/ 3,
                           /*freeX*/ imgCX - initW * 0.5f,
                           /*freeY*/ imgCY - initH * 0.5f,
                           /*estW*/ initW, /*estH*/ initH,
                            /*name*/ "image_params"});

  // AlwaysAutoResize: 按钮/长文字行宽度纳入面板宽度计算 (语言切换不截断)
  ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse |
                           ImGuiWindowFlags_AlwaysAutoResize; // 滚动条自动显示/隐藏
  std::string title = std::string(_("图片参数")) + "###PhysicsParamsWin";
  bool open = s_physicsParamsOpen;
  ImGui::Begin(title.c_str(), &open, flags);
  psnap::end(s_snapCtx);
  s_physicsParamsOpen = open;
  if (!s_physicsParamsOpen) {
    ImGui::End();
    s_physicsParamsWinValid = false;
    ppAdjustFlush(); // X按钮关闭: 立即落盘+清实时槽
    return;
  }

  // 记录窗口位置/大小
  s_physicsParamsWinPos = ImGui::GetWindowPos();
  s_physicsParamsWinSize = ImGui::GetWindowSize();
  s_physicsParamsWinValid = true;

  // 编辑后的 dirty flag — 保存到overlay + 应用到config
  static bool s_ppDirty = false;

  float contentW = ImGui::GetWindowContentRegionMax().x -
                   ImGui::GetWindowContentRegionMin().x;
  ImGui::PushItemWidth(contentW * 0.5f);

  // 标题提示
  ImGui::TextDisabled("%s: %s", _("当前图片"),
                      imgPath.substr(imgPath.find_last_of("\\/") + 1).c_str());

  // ---- 设置 (阴影/背景音乐/音量) ----
  if (ImGui::CollapsingHeader(_("设置"), ImGuiTreeNodeFlags_DefaultOpen)) {
    // 背景音乐路径输入框缓冲 (切图/浏览选曲后重载)
    static char s_bgmBuf[1024] = "";
    static std::string s_bgmBufImg; // 输入框缓冲所属图片
    if (s_bgmBufImg != imgPath) {
      snprintf(s_bgmBuf, sizeof(s_bgmBuf), "%s", params.bgmPath.c_str());
      s_bgmBufImg = imgPath;
    }

    // 浏览按钮工作线程 → 主线程邮箱 (路径选择结果)
    static std::mutex s_bgmPickMu;
    static std::string s_bgmPickPath;
    static bool s_bgmPickReady = false;
    {
      std::string picked;
      {
        std::lock_guard<std::mutex> lk(s_bgmPickMu);
        if (s_bgmPickReady) {
          picked = s_bgmPickPath;
          s_bgmPickReady = false;
        }
      }
      if (!picked.empty()) {
        params.bgmPath = picked;
        params.settingsActive = true;
        g_overlay.save(imgPath);
        snprintf(s_bgmBuf, sizeof(s_bgmBuf), "%s", params.bgmPath.c_str());
        applyImageBgmPlayback(imgPath); // 立即以新路径播放
      }
    }

    // 阴影开关 (per-image覆盖全局, 渲染/命中区域实时生效)
    if (ImGui::Checkbox(_("阴影"), &params.shadow)) {
      params.settingsActive = true;
      g_overlay.save(imgPath);
      v.needsUpdate = true; // 阴影边距变化 → 重建渲染
    }

    // 隐藏/顶置开关 (阴影右侧, per-image持久化 — 本图“设置”覆盖)
    ImGui::SameLine();
    if (ImGui::Checkbox(_("隐藏"), &params.hidden)) {
      params.settingsActive = true;
      g_overlay.save(imgPath);
      v.imageHidden = params.hidden; // 立即生效
      v.needsUpdate = true;
      if (params.hidden) {
        v.showInfoBar(); // 信息栏保持可见，提供恢复入口
        v.showToast(_("已隐藏图片，点击任务栏图标或信息栏恢复"));
        // 隐藏期间设置类窗口不渲染, 且 updateViewerFrameLogic 会对
        // isPhysicsParamsOpen 自动恢复图片 → 随隐藏关闭本窗口(勾选已持久化,
        // 恢复显示后可再打开取消勾选)
        closeSettingsClassWindowsOnHide();
      }
    }
    ImGui::SameLine();
    if (ImGui::Checkbox(_("顶置"), &params.topmost)) {
      params.settingsActive = true;
      g_overlay.save(imgPath);
      applyAlwaysOnTop(); // 立即生效(经 imageAlwaysOnTop 读本图覆盖)
    }

    // 效果开关 (阴影/隐藏/顶置下方一行, per-image覆盖全局 #10838):
    // 声浪/声场 — 勾选即激活swActive覆盖并立即生效
    // (写g_config运行时值, 各系统每帧直读), 切图保持本图值;
    // 全图动感/局部物理开关已移入各自物理类别首行(#13156)
    if (ImGui::Checkbox(_("声浪"), &params.swAirwave)) {
      params.swActive = true;
      g_config.airwaveEnabled = params.swAirwave;
      g_overlay.save(imgPath); // frameUpdateAirwave 每帧同步生效
    }
    ImGui::SameLine();
    if (ImGui::Checkbox(_("声场"), &params.swSoundField)) {
      params.swActive = true;
      g_config.airwaveSoundField = params.swSoundField;
      g_overlay.save(imgPath); // frameUpdateAirwave 每帧同步生效
    }

    // 背景音乐: 路径输入框 + 浏览按钮
    bool bgmApply = false;
    if (ImGui::InputText(_("背景音乐"), s_bgmBuf, sizeof(s_bgmBuf),
                         ImGuiInputTextFlags_EnterReturnsTrue))
      bgmApply = true;
    if (ImGui::IsItemDeactivatedAfterEdit())
      bgmApply = true;
    ImGui::SameLine();
    if (ImGui::Button(_("浏览"))) {
      // 异步文件对话框(音频文件), 结果经邮箱回主线程 (同"打开..."模式)
      std::string initDir = fileDialogInitialDir();
      std::thread([initDir]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        wchar_t szFile[MAX_PATH] = L"";
        std::wstring initDirW;
        if (!initDir.empty()) {
          int wl = MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, nullptr, 0);
          if (wl > 1) {
            initDirW.resize(wl - 1);
            MultiByteToWideChar(CP_UTF8, 0, initDir.c_str(), -1, initDirW.data(), wl);
          }
        }
        OwnedDialogTopmostGuard topmostGuard;  // 对话框后主窗 band 被迁移则恢复
        OPENFILENAMEW ofn = {};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = g_hwnd;  // owner=主窗: 顶置模式下对话框共享topmost band不被主窗盖住
        ofn.lpstrFile = szFile;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrFilter =
            L"音频文件\0*.mp3;*.flac;*.wav;*.ogg;*.oga;*.m4a;*.aac;*.opus;"
            L"*.wma;*.ape;*.mka;*.aiff;*.aif;*.amr;*.mid;*.midi;*.ac3;*.dts\0"
            L"所有文件\0*.*\0";
        ofn.nFilterIndex = 1;
        ofn.lpstrInitialDir = initDirW.empty() ? nullptr : initDirW.c_str();
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        if (GetOpenFileNameW(&ofn)) {
          int len = WideCharToMultiByte(CP_UTF8, 0, szFile, -1, nullptr, 0,
                                        nullptr, nullptr);
          std::string utf8Path(len > 0 ? len - 1 : 0, '\0');
          if (len > 1)
            WideCharToMultiByte(CP_UTF8, 0, szFile, -1, utf8Path.data(), len,
                                nullptr, nullptr);
          std::lock_guard<std::mutex> lk(s_bgmPickMu);
          s_bgmPickPath = utf8Path;
          s_bgmPickReady = true;
        }
        CoUninitialize();
      }).detach();
    }
    // 清除按钮 — 清空背景音乐输入框并停止播放
    ImGui::SameLine();
    if (ImGui::Button(_("清除"))) {
      params.bgmPath.clear();
      params.settingsActive = true; // 设置仍存在(阴影独立保留)
      g_overlay.save(imgPath);
      s_bgmBuf[0] = '\0';
      bgm::stop();
    }
    if (bgmApply) {
      params.bgmPath = s_bgmBuf;
      params.settingsActive = true;
      g_overlay.save(imgPath);
      applyImageBgmPlayback(imgPath); // 路径生效: 存在则播放, 清空则停止
    }

    // 音量 (0~100, 播放中实时生效) — 带左右微调按钮
    if (uiSliderInt(_("音量"), &params.bgmVolume, 0, 100, "%d%%")) {
      params.settingsActive = true;
      bgm::setVolume(params.bgmVolume / 100.0f);
      g_overlay.save(imgPath);
    }
  }

  // ---- 微风 (局部物理上方/设置下方; 默认折叠) ----
  // 恒定风+间歇风叠加为微风; 除恒定风/风向/湍流外其余参数均只关联间歇风(#2486)
  if (ImGui::CollapsingHeader(_("微风"))) {
  const PhysicsParams dft; // 出厂默认值 (curve.h PhysicsParams字段初始化)
  const char* windResetTxt = _("恢复默认");
  float windResetBtnW = ImGui::CalcTextSize(windResetTxt).x + ImGui::GetStyle().FramePadding.x * 2.0f;
  // 子类文字标签行 + "恢复默认"按钮贴右缘(同调光调色adjResetBtn样式;
  // 放header标题行会被折叠条命中区吞掉点击, 故用标签行承载)
  auto windGroup = [&](const char* name, const auto& reset) {
    ImGui::Separator();
    ImGui::Text("%s", name);
    ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - windResetBtnW);
    ImGui::PushID(name);
    if (ImGui::SmallButton(windResetTxt)) { reset(); s_ppDirty = true; }
    ImGui::PopID();
  };
  windGroup(_("风力风向"), [&]() {
    params.windConstant = dft.windConstant;
    params.windStrength = dft.windStrength;
    params.windDirection = dft.windDirection;
    params.windTurbulence = dft.windTurbulence;
  });
  if (uiSliderFloat(_("恒定风(米/秒)"), &params.windConstant, 0.0f, 36.0f,
                    "%.1f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("间歇风(米/秒)"), &params.windStrength, 0.0f, 36.0f,
                    "%.1f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("风向"), &params.windDirection, 0.0f, 360.0f,
                   "%.1f°"))
    s_ppDirty = true;
  if (uiSliderFloat(_("湍流"), &params.windTurbulence, 0.0f, 2.0f, "%.2f"))
    s_ppDirty = true;
  windGroup(_("间歇风参数"), [&]() {
    params.windIntervalMin = dft.windIntervalMin;
    params.windIntervalMax = dft.windIntervalMax;
    params.windForceMin = dft.windForceMin;
    params.windForceMax = dft.windForceMax;
    params.windDuration = dft.windDuration;
    params.windWavelength = dft.windWavelength;
    params.windFrequency = dft.windFrequency;
  });
  if (uiSliderFloat(_("间隔最小(秒)"), &params.windIntervalMin, 0.0f,
                   60.0f, "%.1f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("间隔最大(秒)"), &params.windIntervalMax, 0.0f,
                   60.0f, "%.1f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("力度最小"), &params.windForceMin, 0.0f, 1.0f,
                   "%.3f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("力度最大"), &params.windForceMax, 0.0f, 1.0f,
                   "%.3f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("持续时间(秒)"), &params.windDuration, 0.1f, 3.0f,
                   "%.1f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("波纹波长"), &params.windWavelength, 0.0f, 10.0f,
                   "%.3f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("波纹频率"), &params.windFrequency, 0.0f, 3.0f,
                    "%.2f"))
    s_ppDirty = true;
  } // 微风

  // ---- 调光调色/滤镜/美颜 (复用编辑器工具面板共享渲染; 调节经实时槽实时生效,
  //      防抖持久化到.fcc.json adjust字段; 数据为整份adjust含全部三类参数) ----
  {
    // 数据重键: 面板(重)打开/切图 → 从.fcc.json加载整份adjust
    // (保证重开面板时滑条/选项数值同步为持久化数据)
    if (ppJustOpened || s_ppAdjustPath != imgPath) {
      if (s_ppAdjustDirty && !s_ppAdjustPath.empty())
        editor::saveAdjustDataForPath(s_ppAdjustPath, s_ppAdjust); // 旧图落盘
      s_ppAdjustPath = imgPath;
      editor::editorLoadAdjustDataForPath(imgPath, s_ppAdjust);
      s_ppAdjustDirty = false;
      // 老数据有复古效果但无划痕种子 → 生成并立即落盘
      // (写盘递增磁盘代数 → renderer重载, scratch_seed比对触发重渲染出划痕)
      if (s_ppAdjust.vintage_amount > 0.001f &&
          s_ppAdjust.scratch_seed <= 0.0f) {
        editor::ensureVintageScratchSeed(s_ppAdjust);
        editor::saveAdjustDataForPath(imgPath, s_ppAdjust);
        editor::setLiveAdjust(imgPath, s_ppAdjust);
      }
    }
    // 任意参数修改: 写实时槽(renderer下帧生效) + 防抖落盘
    // (默认折叠, 仅"设置"默认展开)
    auto ppAdjustChanged = [&]() {
      editor::ensureVintageScratchSeed(s_ppAdjust); // 复古首次应用→生成划痕种子
      s_ppAdjustDirty = true;
      s_ppAdjustLastEdit = ImGui::GetTime();
      editor::setLiveAdjust(imgPath, s_ppAdjust);
    };
    editor::renderToneSection(s_ppAdjust, ppAdjustChanged,
                              /*showApply=*/false);
    editor::renderFilterSection(s_ppAdjust, ppAdjustChanged,
                                /*showApply=*/false);
    editor::renderBeautySection(s_ppAdjust, ppAdjustChanged,
                                /*showApply=*/false);
  } // 调光调色/滤镜/美颜

  // 物理类别首行: 开关勾选框 + 贴右缘「恢复默认」按钮(同微风 windGroup 样式;
  // 按钮放header标题行会被折叠条命中区吞掉点击) — #13156
  const PhysicsParams dft; // 出厂默认值 (curve.h PhysicsParams字段初始化)
  const char *ppResetTxt = _("恢复默认");
  float ppResetBtnW =
      ImGui::CalcTextSize(ppResetTxt).x + ImGui::GetStyle().FramePadding.x * 2.0f;
  auto ppSwitchRow = [&](const char *name, bool *on, const char *resetId,
                         auto onTick, auto reset) {
    // 勾选框与类别header标签同名(局部物理/全图动感) → 各自独立ID作用域,
    // 避免同窗口内 ImGui ID 冲突
    ImGui::PushID(resetId);
    if (ImGui::Checkbox(name, on))
      onTick();
    ImGui::PopID();
    ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() -
                    ppResetBtnW);
    std::string rstId = std::string(resetId) + "_rst";
    ImGui::PushID(rstId.c_str());
    if (ImGui::SmallButton(ppResetTxt)) {
      reset();
      s_ppDirty = true;
    }
    ImGui::PopID();
  };

  if (ImGui::CollapsingHeader(_("局部物理"))) {
  // (#3444风主令#16823) 静态档: 局部物理不更新 → 本区(开关/滑条/恢复
  // 默认)显示为未启用且禁用; 开关绑临时显示值, 不改 params.swSb 等
  // 持久化设置(切回节能/动态档即恢复)
  bool sbSwView = dynmode::sbGated() ? false : params.swSb;
  if (dynmode::sbGated()) ImGui::BeginDisabled();
  ppSwitchRow(_("局部物理"), &sbSwView, "pp_sb", [&]() {
    params.swActive = true;
    g_config.sbEnabled = params.swSb;
    g_overlay.save(imgPath);
    v.needsUpdate = true; // 局部物理启停 → 重建渲染
  }, [&]() {
    params.swSb = dft.swSb;
    params.sbGravity = dft.sbGravity;
    params.sbMeshDivisions = dft.sbMeshDivisions;
    params.sbScale = dft.sbScale;
    params.sbDomeHeight = dft.sbDomeHeight;
    params.sbMass = dft.sbMass;
    params.sbIterations = dft.sbIterations;
    params.sbDamping = dft.sbDamping;
    params.sbStiffness = dft.sbStiffness;
    params.sbSpringK = dft.sbSpringK;
    params.sbCollisionIterations = dft.sbCollisionIterations;
    params.sbInitialImpulse = dft.sbInitialImpulse;
    params.sbNestingMassMult = dft.sbNestingMassMult;
    params.sbMaxStretch = dft.sbMaxStretch;
    if (params.swActive) { // 覆盖已激活 → 开关默认值立即投影运行时
      g_config.sbEnabled = params.swSb;
      g_overlay.save(imgPath);
      v.needsUpdate = true;
    }
  });
  if (uiSliderFloat(_("重力加速度"), &params.sbGravity, 0.0f, 19.6f, "%.1f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("布料质量"), &params.sbMass, -120.0f, 120.0f, "%.0f"))
    s_ppDirty = true;
  if (uiSliderInt(_("布料网格"), &params.sbMeshDivisions, 0, 512))
    s_ppDirty = true;
  if (uiSliderFloat(_("物理缩放"), &params.sbScale, 0.01f, 0.53f, "%.3f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("穹顶高度"), &params.sbDomeHeight, 0.0f, 0.086f,
                    "%.3f"))
    s_ppDirty = true;
  if (uiSliderInt(_("约束迭代"), &params.sbIterations, 1, 7))
    s_ppDirty = true;
  if (uiSliderFloat(_("阻尼比"), &params.sbDamping, 0.0f, 2000.0f, "%.0f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("距离刚度"), &params.sbStiffness, 0.2f, 1.0f, "%.2f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("弹簧刚度"), &params.sbSpringK, 0.0f, 36.0f, "%.3f"))
    s_ppDirty = true;
  if (uiSliderInt(_("碰撞迭代"), &params.sbCollisionIterations, 0, 6))
    s_ppDirty = true;
  if (uiSliderFloat(_("初始冲量"), &params.sbInitialImpulse, 0.0f, 0.02f,
                    "%.4f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("嵌套质量倍率"), &params.sbNestingMassMult, 1.0f,
                    10.0f, "%.1f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("最大拉伸"), &params.sbMaxStretch, 1.0f, 2.0f, "%.2f"))
    s_ppDirty = true;
  if (dynmode::sbGated()) ImGui::EndDisabled(); // (#3444) 局部物理禁用域收口
  } // 局部物理

  if (ImGui::CollapsingHeader(_("全图动感"))) {
  // (#3444) 静/节能档: 动态模式门控禁用全图动感 → 本区(开关/滑条/恢复
  // 默认)显示为未启用且禁用; 开关绑临时显示值, 不改 params.swCloth 等
  // 持久化设置(切回动态档即恢复)
  bool clothSwView = dynmode::clothGated() ? false : params.swCloth;
  if (dynmode::clothGated()) ImGui::BeginDisabled();
  ppSwitchRow(_("全图动感"), &clothSwView, "pp_cloth", [&]() {
    params.swActive = true;
    g_config.clothEnabled = params.swCloth;
    g_overlay.save(imgPath);
    v.needsUpdate = true; // 全图动感启停 → 重建渲染
  }, [&]() {
    params.swCloth = dft.swCloth;
    params.sbClothMeshDivisions = dft.sbClothMeshDivisions;
    params.sbClothMass = dft.sbClothMass;
    params.sbClothDamping = dft.sbClothDamping;
    params.sbClothStiffness = dft.sbClothStiffness;
    params.sbClothSpringK = dft.sbClothSpringK;
    params.sbClothInitialImpulse = dft.sbClothInitialImpulse;
    params.sbClothMaxStretch = dft.sbClothMaxStretch;
    if (params.swActive) {
      g_config.clothEnabled = params.swCloth;
      g_overlay.save(imgPath);
      v.needsUpdate = true;
    }
  });
  if (uiSliderInt(_("全图布料网格"), &params.sbClothMeshDivisions, 8, 120))
    s_ppDirty = true;
  if (uiSliderFloat(_("全图布料质量"), &params.sbClothMass, 0.01f, 30.0f,
                    "%.2f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("全图布料阻尼"), &params.sbClothDamping, 0.0f, 2000.0f,
                    "%.0f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("全图布料刚度"), &params.sbClothStiffness, 0.6f,
                    1.0f, "%.2f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("全图布料弹簧"), &params.sbClothSpringK, 0.0f, 36.0f,
                    "%.3f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("全图布料初始冲量"), &params.sbClothInitialImpulse,
                    0.0f, 5.0f, "%.2f"))
    s_ppDirty = true;
  if (uiSliderFloat(_("全图布料最大拉伸"), &params.sbClothMaxStretch, 1.0f, 2.0f,
                    "%.2f"))
    s_ppDirty = true;
  if (dynmode::clothGated()) ImGui::EndDisabled(); // (#3444) 全图动感禁用域收口
  } // 全图动感

  ImGui::PopItemWidth();

  // 按钮: 清除本图参数 + 关闭
  ImGui::Separator();
  if (ImGui::Button(_("清除本图参数"), ImVec2(contentW * 0.5f, 0))) {
    params.active = false;
    g_overlay.imagePhysics.erase(imgPath);
    // 恢复全局默认值 (不能用当前g_config，因为可能已被本图参数覆盖)
    getGlobalPhysicsDefaults().applyToConfig(g_config);
    getGlobalPhysicsDefaults().applySwitchesToConfig(g_config); // 效果开关(#10838)
    g_overlay.save(imgPath);
    bgm::stop();    // 设置(含背景音乐)一并清除
    // 调光调色/滤镜/美颜一并清除: 丢弃未落盘编辑→重置默认→删除adjust字段
    // →清实时槽(renderer回退磁盘=原图)
    s_ppAdjustDirty = false;
    s_ppAdjust = editor::EditorAdjustData{};
    editor::saveAdjustDataForPath(imgPath, s_ppAdjust); // isDefault→删adjust
    editor::clearLiveAdjust();
    v.needsUpdate = true; // 阴影恢复全局默认
    closePhysicsParams();
    ImGui::End();
    return;
  }
  ImGui::SameLine();
  if (ImGui::Button(_("关闭"), ImVec2(contentW * 0.45f, 0))) {
    closePhysicsParams(); // 含滤镜等adjust立即落盘+清实时槽
    ImGui::End();
    return;
  }

  ImGui::End();

  // 实时应用变更
  if (s_ppDirty) {
    s_ppDirty = false;
    params.applyToConfig(g_config);
    g_overlay.save(imgPath);
    v.needsUpdate = true;
  }

  // 滤镜防抖落盘 (拖动停止0.4s后写.fcc.json; 关闭面板时ppAdjustFlush兜底)
  ppAdjustTrySave(ImGui::GetTime());
}

// ============================================================================
// 线框独立物理参数窗口 (per-curve) — 仿照物理参数窗口
// ============================================================================

// ── 各属性专属设置 (#9693): 树林/草地摆动 + 挂饰摆动 (全局参数, fcc.json) ──
// 滑条同窗口统一用 uiSliderFloat(带左右微调按钮); 修改即时生效并标脏持久化。

// 树林专属: 树摆动物理 (dx11_sway 弹簧; 参数全局)
static void forestSwaySection() {
  ImGui::TextColored(getAccentColor(), _("树林摆动"));
  if (uiSliderFloat(_("树摆动幅度"), &g_config.swayCapTree, 0.001f, 0.02f,
                    "%.4f"))
    s_configDirty = true;
  if (uiSliderFloat(_("树摆动位移系数"), &g_config.swayTreeBendAmp, 0.1f,
                    3.0f, "%.2f"))
    s_configDirty = true;
  if (uiSliderFloat(_("矮树频率 (Hz)"), &g_config.swayTreeFreqShort, 0.1f,
                    4.0f, "%.2f"))
    s_configDirty = true;
  if (uiSliderFloat(_("高树频率 (Hz)"), &g_config.swayTreeFreqTall, 0.1f,
                    4.0f, "%.2f"))
    s_configDirty = true;
}

// 草地专属: 草摆动物理 (dx11_sway 弹簧; 参数全局)
static void grassSwaySection() {
  ImGui::TextColored(getAccentColor(), _("草地摆动"));
  if (uiSliderFloat(_("草幅度倍数"), &g_config.swayGrassAmpMult, 0.0f, 6.0f,
                    "%.2f"))
    s_configDirty = true;
  if (uiSliderFloat(_("草摆动位移系数"), &g_config.swayGrassBendAmp, 0.0f,
                    30.0f, "%.1f"))
    s_configDirty = true;
  if (uiSliderFloat(_("草频率下限 (Hz)"), &g_config.swayGrassFreqMin, 0.1f,
                    4.0f, "%.2f"))
    s_configDirty = true;
  if (uiSliderFloat(_("草频率上限 (Hz)"), &g_config.swayGrassFreqMax, 0.1f,
                    4.0f, "%.2f"))
    s_configDirty = true;
  if (uiSliderFloat(_("草驱动增益"), &g_config.swayGrassDriveGain, 0.0f, 6.0f,
                    "%.2f"))
    s_configDirty = true;
}

// 挂饰专属: 摆动物理倍率 (dx11_ornament 多段链; 参数全局)
static void ornamentSwaySection() {
  ImGui::TextColored(getAccentColor(), _("挂饰摆动"));
  if (uiSliderFloat(_("摆动幅度倍率"), &g_config.ornSwayAmp, 0.0f, 3.0f,
                    "%.2f"))
    s_configDirty = true;
  if (uiSliderFloat(_("柔性倍率"), &g_config.ornSwayFlex, 0.1f, 3.0f, "%.2f"))
    s_configDirty = true;
  if (uiSliderFloat(_("阻尼倍率"), &g_config.ornSwayDamp, 0.1f, 3.0f, "%.2f"))
    s_configDirty = true;
  ImGui::TextDisabled("%s", _("摆动参数全局生效 (所有图片的挂饰)"));
}

// 地面/静物/人脸: 纯 mask 语义无独立物理参数 — 显示作用说明
static void kindNoteSection(const char *note) { ImGui::TextDisabled("%s", note); }

void openCurvePhysicsParams(int curveIdx) {
  s_curvePhysicsOpen = true;
  s_curvePhysicsCurveIdx = curveIdx;
}
void closeCurvePhysicsParams() {
  s_curvePhysicsOpen = false;
  s_curvePhysicsWinValid = false;
  s_curvePhysicsCurveIdx = -1;
}
void toggleCurvePhysicsParams(int curveIdx) {
  if (s_curvePhysicsOpen && s_curvePhysicsCurveIdx == curveIdx)
    closeCurvePhysicsParams();
  else
    openCurvePhysicsParams(curveIdx);
}
bool isCurvePhysicsOpen() { return s_curvePhysicsOpen; }
int curvePhysicsCurveIdx() { return s_curvePhysicsCurveIdx; }

bool getCurvePhysicsWindowRect(float &left, float &top, float &right,
                               float &bottom) {
  if (!s_curvePhysicsWinValid)
    return false;
  left = s_curvePhysicsWinPos.x;
  top = s_curvePhysicsWinPos.y;
  right = s_curvePhysicsWinPos.x + s_curvePhysicsWinSize.x;
  bottom = s_curvePhysicsWinPos.y + s_curvePhysicsWinSize.y;
  return true;
}

bool isPointInCurvePhysicsWindow(float x, float y) {
  if (!s_curvePhysicsWinValid)
    return false;
  return (x >= s_curvePhysicsWinPos.x &&
          x <= s_curvePhysicsWinPos.x + s_curvePhysicsWinSize.x &&
          y >= s_curvePhysicsWinPos.y &&
          y <= s_curvePhysicsWinPos.y + s_curvePhysicsWinSize.y);
}

void renderCurvePhysicsWindow() {
  static psnap::Ctx s_snapCtx;   // 统一吸附管理器 (#2603)
  if (!s_curvePhysicsOpen) {
    psnap::close(s_snapCtx);
    return;
  }


  // 点击窗口外部：点到其他线框控制点 → 切换编辑目标；点图片空白 → 关闭
  {
    POINT cp;
    inputcore::cursor(&cp);
    if (inputcore::cursorValid()) {
      bool lmbDown = inputcore::mouseDown(VK_LBUTTON);
      static bool s_cpLmbWasDown = false;
      if (lmbDown && !s_cpLmbWasDown && s_curvePhysicsWinValid) {
        float mx = (float)cp.x, my = (float)cp.y;
        bool inWindow =
            (mx >= s_curvePhysicsWinPos.x &&
             mx <= s_curvePhysicsWinPos.x + s_curvePhysicsWinSize.x &&
             my >= s_curvePhysicsWinPos.y &&
             my <= s_curvePhysicsWinPos.y + s_curvePhysicsWinSize.y);
        bool inSettings = isPointInSettingsWindow(mx, my);
        bool inPhysics = isPointInPhysicsParamsWindow(mx, my);
        // 点击在ImGui弹窗上时不关闭（WasActive: NewFrame后Active=false）
        bool inAnyPopup = false;
        {
          ImGuiContext& g = *GImGui;
          for (int pi = 0; pi < g.OpenPopupStack.Size; pi++) {
            ImGuiWindow* pw = g.OpenPopupStack[pi].Window;
            if (!pw || !pw->WasActive || pw->Hidden) continue;
            if (mx >= pw->Pos.x && mx <= pw->Pos.x + pw->Size.x &&
                my >= pw->Pos.y && my <= pw->Pos.y + pw->Size.y) {
              inAnyPopup = true;
              break;
            }
          }
        }
        if (!inWindow && !inSettings && !inPhysics && !inAnyPopup &&
            v.isPointOnImage(mx, my)) {
          int ci = -1, ai = -1;
          bool onAnchor = false;
          if (g_overlay.visible && v.dimsLoaded && v.baseW > 0) {
            float dispW = v.baseW * v.scale;
            float dispH = v.baseH * v.scale;
            float cx = v.screenW * 0.5f + v.offsetX;
            float cy = v.screenH * 0.5f + v.offsetY;
            onAnchor = findNearestAnchor(mx, my, cx, cy, dispW, dispH,
                                         (float)v.rotation,
                                         g_config.bezierHandleRadius, ci, ai,
                                         v.flipHRendered() && !editor::isEditorActive());
          }
          if (onAnchor) {
            // 切到该控制点所属线框（同线框则保持当前编辑）
            if (ci != s_curvePhysicsCurveIdx)
              openCurvePhysicsParams(ci);
          } else {
            closeCurvePhysicsParams();
            s_cpLmbWasDown = lmbDown;
            return;
          }
        }
      }
      s_cpLmbWasDown = lmbDown;
    }
  }

  s_curvePhysicsWinValid = false;

  // 验证曲线索引有效
  auto &curves = g_overlay.currentCurves();
  if (s_curvePhysicsCurveIdx < 0 ||
      s_curvePhysicsCurveIdx >= (int)curves.size()) {
    closeCurvePhysicsParams();
    return;
  }

  auto &curvePhys = curves[s_curvePhysicsCurveIdx].physics;

  // (#2581) 超大字体自适应：初始尺寸/最小约束随UI字号等比放大
  float initW = uiPx(400.0f);
  float initH = uiPx(360.0f);
  // 天空/水面 → 天气/海洋分区内容多; 树林/草地/挂饰 → 摆动参数分区中等
  {
    auto& curve = curves[s_curvePhysicsCurveIdx];
    if (curve.objectKind == ObjectKind::Sky ||
        curve.objectKind == ObjectKind::Water)
      initH = uiPx(660.0f);
    else if (curve.objectKind == ObjectKind::Forest ||
             curve.objectKind == ObjectKind::Grass ||
             curve.objectKind == ObjectKind::Ornament)
      initH = uiPx(460.0f);
  }
  float imgCX = v.screenW * 0.5f + v.offsetX;
  float imgCY = v.screenH * 0.5f + v.offsetY;
  ImGui::SetNextWindowSize(ImVec2(initW, initH), ImGuiCond_Appearing);
  // 宽度纳入内容自动计算(语言切换长文字不截断), 高度锁定视口min=max
  ImGui::SetNextWindowSizeConstraints(ImVec2(uiPx(320), initH),
                                      ImVec2(v.screenW, initH));
  // 统一吸附管理器 (#2603): 每次打开以图片中心定位(默认无吸附), 可拖拽吸附
  psnap::frame(s_snapCtx, {/*snapX*/ 0, /*snapY*/ 0,
                           /*freeX*/ imgCX - initW * 0.5f,
                           /*freeY*/ imgCY - initH * 0.5f,
                           /*estW*/ initW, /*estH*/ initH,
                           /*name*/ "curve"});

  ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse |
                           ImGuiWindowFlags_AlwaysAutoResize; // 宽度自适应(语言切换不截断)
  char title[128];
  snprintf(title, sizeof(title), "%s #%d###CurvePhysicsWin",
           _("线框设置"), s_curvePhysicsCurveIdx + 1);
  bool open = s_curvePhysicsOpen;
  ImGui::Begin(title, &open, flags);
  psnap::end(s_snapCtx);
  s_curvePhysicsOpen = open;
  if (!s_curvePhysicsOpen) {
    ImGui::End();
    s_curvePhysicsWinValid = false;
    return;
  }

  s_curvePhysicsWinPos = ImGui::GetWindowPos();
  s_curvePhysicsWinSize = ImGui::GetWindowSize();
  s_curvePhysicsWinValid = true;

  static bool s_cpDirty = false;

  float contentW = ImGui::GetWindowContentRegionMax().x -
                   ImGui::GetWindowContentRegionMin().x;
  ImGui::PushItemWidth(contentW * 0.5f);

  // 标题提示
  ImGui::TextDisabled("%s #%d", _("线框"),
                      s_curvePhysicsCurveIdx + 1);

  ImGui::Separator();

  // 线框属性（全局 ObjectKind；下拉以静物为首项；存储枚举值不变）
  {
    auto& curve = curves[s_curvePhysicsCurveIdx];
    static const ObjectKind kKindOrder[] = {
        ObjectKind::Prop,
        ObjectKind::Sky,
        ObjectKind::Water,
        ObjectKind::Grass,
        ObjectKind::Forest,
        ObjectKind::Ground,
        ObjectKind::Cloth,
        ObjectKind::Ornament,
        ObjectKind::Face,
    };
    static_assert((int)(sizeof(kKindOrder) / sizeof(kKindOrder[0])) ==
                      (int)ObjectKind::Count,
                  "kind order must cover all kinds");
    const char* kindNames[] = {
        _(objectKindKey(kKindOrder[0])),
        _(objectKindKey(kKindOrder[1])),
        _(objectKindKey(kKindOrder[2])),
        _(objectKindKey(kKindOrder[3])),
        _(objectKindKey(kKindOrder[4])),
        _(objectKindKey(kKindOrder[5])),
        _(objectKindKey(kKindOrder[6])),
        _(objectKindKey(kKindOrder[7])),
        _(objectKindKey(kKindOrder[8])),
    };
    int sel = 0;
    for (int i = 0; i < (int)ObjectKind::Count; i++) {
      if (kKindOrder[i] == curve.objectKind) { sel = i; break; }
    }
    {
      ImVec4 swatch = ImGui::ColorConvertU32ToFloat4(
          objectKindColor(curve.objectKind));
      ImGui::ColorButton("##objectKindSwatch", swatch,
                         ImGuiColorEditFlags_NoTooltip |
                             ImGuiColorEditFlags_NoDragDrop,
                         ImVec2(ImGui::GetFrameHeight(),
                                ImGui::GetFrameHeight()));
      ImGui::SameLine();
    }
    // 下拉框自适应高度、去除滚动条(popupMaxItems=全部项数，弹出列表恰好容纳所有
    // 物体属性项)；左右微调按钮统一实现 uisl::comboInt (#14295)，与上下行同布局。
    {
      uisl::Opts ko;
      ko.popupMaxItems = (int)ObjectKind::Count;
      if (uisl::comboInt(_("线框属性"), &sel, kindNames,
                         (int)ObjectKind::Count, ko)) {
        sel = std::clamp(sel, 0, (int)ObjectKind::Count - 1);  // 0=静物
        curve.objectKind = kKindOrder[sel];
        s_cpDirty = true;
      }
    }
  }

  ImGui::Separator();

  // ── 各属性专属设置 (#2100/#9693): 按物体属性显示对应分区 ──
  // 天空→天气/大气; 水面→海洋/水波; 树林/草地/挂饰→摆动物理(全局);
  // 布料→下方独立物理参数; 地面/静物/人脸→纯mask语义说明
  {
    auto& curve = curves[s_curvePhysicsCurveIdx];
    switch (curve.objectKind) {
    case ObjectKind::Sky:
      weather::ui::skySection();
      ImGui::Separator();
      break;
    case ObjectKind::Water:
      weather::ui::waterSection();
      ImGui::Separator();
      break;
    case ObjectKind::Forest:
      forestSwaySection();
      ImGui::Separator();
      break;
    case ObjectKind::Grass:
      grassSwaySection();
      ImGui::Separator();
      break;
    case ObjectKind::Ornament:
      ornamentSwaySection();
      ImGui::Separator();
      break;
    case ObjectKind::Ground:
      kindNoteSection(_("地面属性: 雨滴落地水花与水波落点仅在此区域生效\n"
                        "(无水面线框时水波覆盖全图)"));
      break;
    case ObjectKind::Prop:
      kindNoteSection(_("静物属性: 区域刚性跟随全图动感(整体位移, 内部不变形)\n"
                        "天气效果(雨/雪/云雾)避开此区域"));
      break;
    case ObjectKind::Face:
      kindNoteSection(_("人脸属性: 区域刚性跟随全图动感(整体位移, 内部不变形)\n"
                        "天气效果(雨/雪/云雾)避开此区域"));
      break;
    default:  // Cloth — 下方独立物理参数即布料专属设置
      break;
    }
  }

  // ── 布料专属: 独立物理参数 (仅布料属性线框参与柔体物理) ──
  const bool isClothCurve =
      curves[s_curvePhysicsCurveIdx].objectKind == ObjectKind::Cloth;
  if (isClothCurve) {
    // 启用开关
    bool wasActive = curvePhys.active;
    if (ImGui::Checkbox(_("启用独立物理参数"), &curvePhys.active)) {
      if (curvePhys.active && !wasActive) {
        // 首次启用: 从当前全局参数初始化
        curvePhys.massMult = 1.0f;
        curvePhys.damping = g_config.sbDamping;
        curvePhys.stiffness = g_config.sbStiffness;
        curvePhys.springK = g_config.sbSpringK;
      }
      s_cpDirty = true;
    }

    if (curvePhys.active) {
      ImGui::Separator();
      ImGui::TextColored(getAccentColor(), _("物理参数"));
      if (uiSliderFloat(_("质量系数"), &curvePhys.massMult, -2.0f, 2.0f,
                        "%.1f")) {
        curvePhys.massMult = roundf(curvePhys.massMult * 10.0f) / 10.0f;
        s_cpDirty = true;
      }
      if (uiSliderFloat(_("阻尼"), &curvePhys.damping, 0.0f, 2000.0f, "%.0f"))
        s_cpDirty = true;
      if (uiSliderFloat(_("距离刚度"), &curvePhys.stiffness, 0.0f, 1.0f,
                        "%.2f"))
        s_cpDirty = true;
      if (uiSliderFloat(_("弹簧刚度"), &curvePhys.springK, 0.0f, 36.0f,
                        "%.3f"))
        s_cpDirty = true;
    } else {
      ImGui::Separator();
      ImGui::TextDisabled("%s", _("未启用独立参数，使用全局/本图设置"));
    }
  }

  ImGui::PopItemWidth();

  // 按钮 (清除=移除独立物理参数, 仅布料属性有意义) — 按钮行整体居中
  ImGui::Separator();
  {
    const float btnW = contentW * 0.45f;
    const float rowW =
        btnW * (isClothCurve ? 2 : 1) +
        ImGui::GetStyle().ItemSpacing.x * (isClothCurve ? 1 : 0);
    const float off = (contentW - rowW) * 0.5f;
    if (off > 0.0f)
      ImGui::SetCursorPosX(ImGui::GetCursorPosX() + off);
    if (isClothCurve) {
      if (ImGui::Button(_("清除"), ImVec2(btnW, 0))) {
        curvePhys.active = false;
        s_cpDirty = true;
      }
      ImGui::SameLine();
    }
    if (ImGui::Button(_("关闭"), ImVec2(btnW, 0))) {
      // 先保存再关闭
      if (s_cpDirty) {
        s_cpDirty = false;
        g_overlay.save(g_overlay.currentImage);
        v.needsUpdate = true;
      }
      closeCurvePhysicsParams();
      ImGui::End();
      return;
    }
  }

  ImGui::End();

  // 实时应用变更
  if (s_cpDirty) {
    s_cpDirty = false;
    g_overlay.save(g_overlay.currentImage);
    v.needsUpdate = true;
  }
}

// ============================================================================
// 首次启动文件关联提示窗口
// 条件：无参数启动(embeddedDisplay) + 未设置任何关联 + 未被用户关闭
// 参照 renderSettingsWindow 的独立窗口机制（非 modal popup）
// ============================================================================

// ---- 文件关联状态 TTL 快照（refine3 项18g）----
// 设置页可见期/首启提示窗每帧逐扩展名 isExtAssociatedWithFcc = 每帧
// COM QueryCurrentDefault+注册表 IO ×扩展数（设置页+shouldShowAssocPrompt
// 双路每帧调用）→ 1s TTL 缓存。本进程写操作即时写穿/失效; 外部变化
// 最长 1s 延迟可见（设置页场景可容忍）。
namespace assocsnap {
struct Snap {
    std::unordered_map<std::string, bool> map;
    double at = -1e18;
};
static Snap s_snap;
static constexpr double kTtlSec = 1.0;
static double nowSteadySec() {
    return std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace assocsnap

// 查询（TTL 内复用快照; 过期整体重建, 单条惰性填充）
static bool assocStateCached(const std::string& ext) {
    using namespace assocsnap;
    const double now = nowSteadySec();
    if (now - s_snap.at >= kTtlSec) {
        s_snap.map.clear();
        s_snap.at = now;
    }
    auto it = s_snap.map.find(ext);
    if (it != s_snap.map.end()) return it->second;
    const bool on = isExtAssociatedWithFcc(ext);
    s_snap.map.emplace(ext, on);
    return on;
}
// 本进程单扩展写操作后写穿（立即反映）
static void assocStateWrite(const std::string& ext, bool on) {
    assocsnap::s_snap.map[ext] = on;
}
// 批量注册/取消后整体失效（下帧重建; 异步批量完成由 TTL 兜底）
static void assocStateInvalidateAll() {
    assocsnap::s_snap.map.clear();
    assocsnap::s_snap.at = -1e18;
}

// 检查是否完全没有文件关联（所有扩展名都未关联到 fcc）
static bool hasNoAssociations() {
  for (auto& ext : getAllSupportedExts())
    if (assocStateCached(ext))
      return false;
  return true;
}

// 关联提示窗口位置/尺寸（s_assocPromptOpen 已在文件前面定义）
static ImVec2 s_assocPromptPos(0, 0);
static ImVec2 s_assocPromptSize(0, 0);
static bool s_assocPromptValid = false;

bool isAssocPromptOpen() { return s_assocPromptOpen; }
void closeAssocPrompt() { s_assocPromptOpen = false; s_assocPromptValid = false; }

// 图片进入隐藏态前统一关闭设置类窗口（声明见 settings_ui.h）
// — 隐藏期间此类窗口不渲染, 且 updateViewerFrameLogic 会对仍打开的
// 设置窗口自动恢复图片 → 主动关闭避免"隐藏被自动恢复抵消"。
void closeSettingsClassWindowsOnHide() {
  closeSettings();
  closePhysicsParams();
  closeCurvePhysicsParams();
  closeAssocPrompt();
  crashrep::closeCrashReportWindow();
}

bool isPointInAssocPrompt(float x, float y) {
  if (!s_assocPromptValid)
    return false;
  return (x >= s_assocPromptPos.x &&
          x <= s_assocPromptPos.x + s_assocPromptSize.x &&
          y >= s_assocPromptPos.y &&
          y <= s_assocPromptPos.y + s_assocPromptSize.y);
}

bool getAssocPromptRect(float& left, float& top, float& right, float& bottom) {
  if (!s_assocPromptValid)
    return false;
  left = s_assocPromptPos.x;
  top = s_assocPromptPos.y;
  right = s_assocPromptPos.x + s_assocPromptSize.x;
  bottom = s_assocPromptPos.y + s_assocPromptSize.y;
  return true;
}

// 判断是否需要显示关联提示（在主循环中每帧调用）
// 仅当：无参数启动 + 无任何关联 + 未被永久关闭 时返回 true
static bool shouldShowAssocPrompt() {
  // 安装程序版(fcc-setup-xxx.exe)运行时不检测文件关联、
  // 不弹建议关联窗口 — 关联操作由安装向导的关联选项页承担
  // (g_installerMode 仅在 _WIN32 存在, 定义于 self_installer.cpp)
#ifdef _WIN32
  if (selfinst::g_installerMode)
    return false;
#endif
  // 非安装版(开发树/便携裸exe)禁止设置文件关联（风主令）— 不弹首启关联提示
  if (!assocSetupAllowed())
    return false;
  if (!v.embeddedDisplay)
    return false;
  if (g_config.assocPromptDismissed)
    return false;
  // 「自动」开启时由启动路径补全关联，不再弹提示
  if (g_config.autoAssociate)
    return false;
  // 等待插件扫描完成（确保知道 MPV 是否可用）
  if (!plugins().pluginsScanned())
    return false;
  return hasNoAssociations();
}

// 由 main_dx11.cpp 在启动后调用，决定是否打开关联提示
// ============================================================================
// 文件关联设置区块（公共复用：设置窗口「常规」页 + 安装向导共用）
// 从注册表读取真实状态，直接操作注册表，无中间 config 覆盖。
// 扩展名列表与 ImageList / 解码器 / mpv 支持集一致。
// 注意: 安装向导场景 exe 尚未安装到目标目录时, s_exePath 是 setup 临时
// 路径 — 安装线程(installThread)按需以 --associate_file_types 重注册,
// 此处 UI 仅负责选择状态展示与即时注册操作。
// ============================================================================
// 纯插件格式: 登记数据源快照(插件加载时push登记, 见PluginHost::registerExtension)
// 排除内置静态并集 → 仅插件支持的格式; 格式知识完全来自插件注册, 主工程零
// 格式字样。渲染与高度模拟共用此单一数据源; registeredExtensions 已去重且
// 规范为 ".ext" 小写, 与静态表格式一致。
// push登记消费: 每帧仅O(1)比对登记版本号(失效标记), 版本未变直接复用快照;
// 插件注册完成/卸载时版本递增 → 本帧重建快照 → 已打开的设置窗口下一帧
// 即见新组(延迟出现)。快照主线程私有, 与扫描线程登记写入无数据竞争。
static const std::vector<std::string>& getPluginOnlyExts() {
  static std::vector<std::string> v;
  static uint64_t vVer = 0;
  static bool vInit = false;
  const uint64_t ver = plugins().registeredExtensionsVersion();
  if (!vInit || ver != vVer) {
    vInit = true;
    vVer = ver;
    v.clear();
    const auto& builtin = getAllSupportedExts();
    for (auto& e : plugins().registeredExtensions())
      if (std::find(builtin.begin(), builtin.end(), e) == builtin.end())
        v.push_back(e);
    // 登记变化证据日志: 时机=push登记到达(插件加载/重扫/卸载), 非渲染查询
    dbgPrint("[关联] 插件格式登记快照: v=%llu, %zu 项\n",
             (unsigned long long)ver, v.size());
  }
  return v;
}

// 逐扩展名复选框流式布局(组内容区): 状态从注册表读取, 勾选/取消走通用单
// 扩展链路(零格式知识); 先判换行再 SameLine, 避免末尾 SameLine 把后续
// 区块拽到同一行重叠。静态组与动态插件组共用(高度模拟与此逐行同源)。
// pluginGroup(#2940): 仅插件组经此标记用户意愿——取消=此后自动关联让路,
// 勾回=清除(手动勾选走 registerOneExtension 同链天然覆盖); 静态组不传
// (行为不变)。
static void renderExtCheckboxFlow(const std::vector<std::string>& exts,
                                  const std::string& exePath, bool* configDirty,
                                  bool pluginGroup = false) {
  ImGui::Indent(16);
  float availW = ImGui::GetContentRegionAvail().x * 0.9f;
  float lineW = 0;
  bool sameLinePending = false;
  const float boxPad = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x
                       + ImGui::GetStyle().ItemSpacing.x;
  for (auto& ext : exts) {
    float itemW = ImGui::CalcTextSize(ext.c_str()).x + boxPad;
    if (lineW > 0.0f && lineW + itemW > availW) {
      lineW = 0;
      sameLinePending = false;
    }
    if (sameLinePending)
      ImGui::SameLine();

    bool on = assocStateCached(ext);
    ImGui::PushID(ext.c_str());
    if (ImGui::Checkbox(ext.c_str(), &on)) {
      if (on) {
        registerOneExtension(exePath, ext, true);
        if (pluginGroup) markExtUserDeclined(ext, false);  // 手动勾回=清除意愿标记
      } else {
        unregisterOneExtension(ext);
        if (pluginGroup) markExtUserDeclined(ext, true);   // 显式取消=记录意愿
      }
      assocStateWrite(ext, on);   // 写穿快照(项18g)
      if (configDirty) *configDirty = true;
    }
    ImGui::PopID();
    lineW += ImGui::GetItemRectSize().x + ImGui::GetStyle().ItemSpacing.x;
    sameLinePending = true;
  }
  ImGui::Unindent(16);
}

void renderFileAssociationSection(bool* configDirty,
                                  const bool* videoMusicAvail) {
  static std::string s_exePath;
  static bool s_exeInit = false;
  if (!s_exeInit) { s_exePath = getFccExePath(); s_exeInit = true; }

  // (#10358) 视频/音乐组展示判定: 调用方覆盖, 缺省沿用 mpv 可用性
  const bool vmAvail =
      videoMusicAvail ? *videoMusicAvail : plugins().mpvAvailable();

  ImGui::SameLine(0, 20);
  if (ImGui::Checkbox(_("自动"), &g_config.autoAssociate)) {
    if (configDirty) *configDirty = true;
    if (g_config.autoAssociate) {
      // 打开全自动：立即补全全部支持类型关联（GUI显式操作, interactive=引导系统设置页）
      if (!s_exePath.empty()) {
        registerImageFileAssociationsAsync(s_exePath, true);
        if (plugins().mpvAvailable()) {
          registerVideoFileAssociationsAsync(s_exePath, true);
          registerMusicFileAssociationsAsync(s_exePath, true);
        }
      }
      // 插件组格式同步立即补全(#2940): 主线程取快照拷贝后后台补全——内部
      // 自带门控(用户已取消过的格式尊重意愿跳过); 非交互, GUI 引导语义由
      // 下方逐项勾选路(interactive)承担。
      {
        std::vector<std::string> pluginExts = getPluginOnlyExts();
        if (!pluginExts.empty()) {
          std::thread([pluginExts]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
            for (auto& e : pluginExts)
              registerPluginFormatSystemDefault(e);
          }).detach();
        }
      }
      g_config.associateImages = true;
      if (plugins().mpvAvailable()) {
        g_config.associateVideos = true;
        g_config.associateMusic = true;
      }
      assocStateInvalidateAll();   // 批量注册生效后下帧重建(项18g)
    }
  }
  if (ImGui::IsItemHovered())
    uiTip("%s", _("启动时自动注册"));

  const ImVec4 catColor[3] = {
    ImVec4(0.5f, 0.8f, 0.5f, 1),
    ImVec4(0.8f, 0.6f, 0.3f, 1),
    ImVec4(0.6f, 0.7f, 1.0f, 1),
  };

  struct Group { const char* name; const std::vector<std::string>& exts; AssocCategory cat; };
  Group groups[] = {
    {_("图片"), getImageExts(), AssocCategory::Image},
    {_("视频"), getVideoExts(), AssocCategory::Video},
    {_("音乐"), getMusicExts(), AssocCategory::Music},
  };

  for (auto& g : groups) {
    if (g.cat != AssocCategory::Image && !vmAvail)
      continue;

    ImGui::Dummy(ImVec2(0, 2));
    ImGui::PushStyleColor(ImGuiCol_Text, catColor[(int)g.cat]);
    ImGui::TextUnformatted(g.name);
    ImGui::PopStyleColor();

    // 分类"全部"勾选：注册/取消整组（7-Zip IDB_SYSTEM_CURRENT 按钮）
    ImGui::SameLine();
    ImGui::PushID((std::string("all_") + g.name).c_str());
    bool allOn = true;
    for (auto& e : g.exts) if (!assocStateCached(e)) { allOn = false; break; }
    if (ImGui::Checkbox(_("全部"), &allOn)) {
      if (allOn) {
        if (g.cat == AssocCategory::Image) registerImageFileAssociationsAsync(s_exePath, true);
        else if (g.cat == AssocCategory::Video) registerVideoFileAssociationsAsync(s_exePath, true);
        else registerMusicFileAssociationsAsync(s_exePath, true);
      } else {
        if (g.cat == AssocCategory::Image) unregisterImageFileAssociationsAsync();
        else if (g.cat == AssocCategory::Video) unregisterVideoFileAssociationsAsync();
        else unregisterMusicFileAssociationsAsync();
      }
      assocStateInvalidateAll();   // 批量操作后下帧重建(项18g)
      if (configDirty) *configDirty = true;
    }
    ImGui::PopID();

    // 每个扩展名：从注册表读取状态（7-Zip ReadFromRegistry）
    renderExtCheckboxFlow(g.exts, s_exePath, configDirty);
  }

  // 动态"插件"组: 纯插件格式(getPluginOnlyExts 单一数据源), 空组不渲染。
  // 不受 vmAvail 门控 — 插件格式来自已加载插件, 存在性天然正确。
  {
    const std::vector<std::string>& pluginExts = getPluginOnlyExts();  // 快照引用(零拷贝)
    static bool s_pluginGroupLogged = false;
    if (!pluginExts.empty()) {
      if (!s_pluginGroupLogged) {  // 首次渲染打印数据源(诊断/机制证据)
        s_pluginGroupLogged = true;
        std::string extList;
        for (auto& e : pluginExts) {
          if (!extList.empty()) extList += ' ';
          extList += e;
        }
        dbgPrint("[关联] 插件格式组: %s\n", extList.c_str());
      }

      ImGui::Dummy(ImVec2(0, 2));
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.75f, 0.6f, 0.9f, 1));
      ImGui::TextUnformatted(_("插件"));
      ImGui::PopStyleColor();

      // 组级"全部"勾选: 循环单扩展链路(插件格式无批量异步函数)
      ImGui::SameLine();
      ImGui::PushID("all_plugin_exts");
      bool allOn = true;
      for (auto& e : pluginExts)
        if (!assocStateCached(e)) { allOn = false; break; }
      if (ImGui::Checkbox(_("全部"), &allOn)) {
        for (auto& e : pluginExts) {
          if (allOn) {
            registerOneExtension(s_exePath, e, true);
            markExtUserDeclined(e, false);  // 手动勾回=清除意愿标记
          } else {
            unregisterOneExtension(e);
            markExtUserDeclined(e, true);   // 显式取消=记录意愿
          }
        }
        assocStateInvalidateAll();   // 批量操作后下帧重建(项18g)
        if (configDirty) *configDirty = true;
      }
      ImGui::PopID();

      renderExtCheckboxFlow(pluginExts, s_exePath, configDirty, /*pluginGroup=*/true);
    }
  }
}

// 与 renderFileAssociationSection 布局逐行同源的高度模拟(不绘制)。
// 改布局必须同步改这里! 返回区块总高度(像素, 含首行 SameLine 的行高)。
// videoMusicAvail: 与 renderFileAssociationSection 同值。
float calcFileAssociationSectionHeight(float contentWidth,
                                       const bool* videoMusicAvail) {
  const ImGuiStyle& st = ImGui::GetStyle();
  const float fontH = ImGui::GetTextLineHeight();
  const float cbH = ImGui::GetFrameHeight();  // checkbox/按钮行高
  float H = cbH;  // 首行"自动"checkbox(与标题 SameLine, 不额外占行)
  const bool mpv =
      videoMusicAvail ? *videoMusicAvail : plugins().mpvAvailable();

  struct GroupH { int n; };  // 仅需各组扩展名数量
  const std::vector<std::string>* extLists[3] = {
      &getImageExts(), &getVideoExts(), &getMusicExts()};
  for (int gi = 0; gi < 3; ++gi) {
    if (gi != 0 && !mpv) continue;
    H += st.ItemSpacing.y;  // Dummy(0,2)+行距(与渲染的 Dummy+Text 行近似)
    H += fontH + st.ItemSpacing.y;  // 组标题行(全部checkbox与标题同行)
    const auto& exts = *extLists[gi];
    // 逐扩展名流式换行: availW=0.9*contentWidth, itemW=文本+框宽间距
    const float availW = contentWidth * 0.9f;
    const float boxPad = cbH + st.ItemInnerSpacing.x + st.ItemSpacing.x;
    float lineW = 0;
    int rows = 1;
    for (auto& ext : exts) {
      float itemW = ImGui::CalcTextSize(ext.c_str()).x + boxPad;
      if (lineW > 0.0f && lineW + itemW > availW) {
        rows++;
        lineW = 0;
      }
      lineW += itemW + st.ItemSpacing.x;
    }
    H += rows * cbH + (rows - 1) * st.ItemSpacing.y;
    H += st.ItemSpacing.y;  // Unindent 后行距
  }

  // 动态"插件"组: 与渲染同源(getPluginOnlyExts 同数据源/不受 mpv 门控/
  // 同布局公式), 空组零高度
  {
    const std::vector<std::string>& pluginExts = getPluginOnlyExts();  // 同源快照引用
    if (!pluginExts.empty()) {
      H += st.ItemSpacing.y;
      H += fontH + st.ItemSpacing.y;  // 组标题行("全部"checkbox 同行)
      // 逐扩展名流式换行: 与 renderExtCheckboxFlow 同公式
      const float availW = contentWidth * 0.9f;
      const float boxPad = cbH + st.ItemInnerSpacing.x + st.ItemSpacing.x;
      float lineW = 0;
      int rows = 1;
      for (auto& ext : pluginExts) {
        float itemW = ImGui::CalcTextSize(ext.c_str()).x + boxPad;
        if (lineW > 0.0f && lineW + itemW > availW) {
          rows++;
          lineW = 0;
        }
        lineW += itemW + st.ItemSpacing.x;
      }
      H += rows * cbH + (rows - 1) * st.ItemSpacing.y;
      H += st.ItemSpacing.y;  // Unindent 后行距
    }
  }
  return H;
}

void checkAssocPromptOnStartup() {
  if (shouldShowAssocPrompt())
    s_assocPromptOpen = true;
}

void renderAssocPrompt() {
  if (!s_assocPromptOpen)
    return;

  s_assocPromptValid = false;

  // ---- 窗口尺寸按内容自适应 + 中心对齐图片中心 ----
  // 高DPI: 像素尺寸经 dpi() 缩放; 高度按实际内容逐行同源模拟(文本按
  // 内容宽换行 CalcTextSize), 窗口完整显示所有内容(不固定460x220
  // 物理像素导致高DPI内容溢出截断); 位置中心对齐图片中心(displayQuadAABB,
  // 无图片回退屏幕中心), 窗口完整保持在屏幕内。
  const ImGuiStyle& st = ImGui::GetStyle();
  float titleH = ImGui::GetTextLineHeight() + st.FramePadding.y * 2.0f; // 标题栏
  float wrapW = dpi(420.0f);                       // 内容宽(文本换行宽)
  float btnH = dpi(34.0f);                         // 按钮高

  // 提示文案（渲染与高度计算共用; 非中文用"Fan See See"代替"风吹吹"）
  std::string langCode = I18n::instance().currentLanguageCode();
  const char* appName = (langCode == "zh_CN") ? "风吹吹" : "Fan See See";
  std::string msg = std::string(appName) +
      _("(FCC)是灵动浏览图片、视频，聆听音乐的快捷软件。\n"
        "本软件需关联相关文件格式才能发挥最大作用，"
        "关联后你可以直接在文件管理器中快速用本软件打开图片、音乐、视频文件。");
  bool mpvOk = plugins().mpvAvailable();

  // 内容高度逐行模拟（与下方渲染逐行同源, 末尾加安全余量防滚动条）
  float contentH = 0;
  contentH += dpi(4.0f) + st.ItemSpacing.y; // Dummy(0,4)
  contentH += ImGui::CalcTextSize(msg.c_str(), nullptr, false, wrapW).y +
              st.ItemSpacing.y;
  if (!mpvOk)
    contentH += ImGui::CalcTextSize(_("当前未加载媒体插件，仅可关联图片文件"),
                                    nullptr, false, wrapW)
                    .y +
                st.ItemSpacing.y;
  contentH += dpi(6.0f) + st.ItemSpacing.y;                       // Dummy(0,6)
  contentH += dpi(8.0f) + st.ItemSpacing.y;                       // Dummy(0,8)
  contentH += st.FramePadding.y * 2.0f + st.ItemSpacing.y;        // Separator
  contentH += dpi(8.0f) + st.ItemSpacing.y;                       // Dummy(0,8)
  contentH += btnH;                                               // 按钮行
  contentH += dpi(12.0f);                                         // 安全余量
  // 按钮行实测宽度纳入窗口宽(语言切换长文字不截断)
  const char* assocBtns[3] = {_("一键关联"), _("打开设置"), _("下次再说")};
  float btnRowW = st.ItemSpacing.x * 2.0f;
  for (const char* bt : assocBtns)
    btnRowW += ImGui::CalcTextSize(bt).x + st.FramePadding.x * 2.0f;
  float winW = std::max(wrapW, btnRowW) + st.WindowPadding.x * 2.0f;
  float winH = titleH + st.WindowPadding.y * 2.0f + contentH;
  // 上限夹取屏幕（极端小屏/超大字体）
  if (winW > v.screenW) winW = v.screenW;
  if (winH > v.screenH) winH = v.screenH;

  // 中心对齐图片中心（displayQuadAABB; 图片无效回退屏幕中心）+ 屏幕夹取
  float imgX, imgY, imgW, imgH;
  v.displayQuadAABB(imgX, imgY, imgW, imgH);
  float cx = (imgW > 0 && imgH > 0) ? imgX + imgW * 0.5f : v.screenW * 0.5f;
  float cy = (imgW > 0 && imgH > 0) ? imgY + imgH * 0.5f : v.screenH * 0.5f;
  float px = cx - winW * 0.5f, py = cy - winH * 0.5f;
  if (px < dpi(8.0f)) px = dpi(8.0f);
  if (py < dpi(8.0f)) py = dpi(8.0f);
  if (px + winW > v.screenW - dpi(8.0f)) px = v.screenW - winW - dpi(8.0f);
  if (py + winH > v.screenH - dpi(8.0f)) py = v.screenH - winH - dpi(8.0f);
  ImGui::SetNextWindowPos(ImVec2(px, py), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(winW, winH), ImGuiCond_Always);

  ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
      ImGuiWindowFlags_NoMove; // 不再 NoScrollbar: 极端场景内容超出时
                              // 自动出滚动条兜底显示全部内容

  std::string title = _("设置文件关联") + std::string("###AssocPrompt");
  ImGui::Begin(title.c_str(), &s_assocPromptOpen, flags);

  // 记录窗口矩形（供 isPointInAssocPrompt 使用）
  s_assocPromptPos = ImGui::GetWindowPos();
  s_assocPromptSize = ImGui::GetWindowSize();
  s_assocPromptValid = true;

  // 提示文字（msg/appName 已在尺寸计算块构造）
  ImGui::Dummy(ImVec2(0, dpi(4.0f)));
  ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x);
  ImGui::TextUnformatted(msg.c_str());
  ImGui::PopTextWrapPos();

  ImGui::Dummy(ImVec2(0, dpi(6.0f)));

  // MPV 插件状态提示（mpvOk 已在尺寸计算块取）
  if (!mpvOk) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.85f, 0.7f, 0.3f, 1.0f));
    ImGui::TextWrapped("%s", _("当前未加载媒体插件，仅可关联图片文件"));
    ImGui::PopStyleColor();
  }

  ImGui::Dummy(ImVec2(0, dpi(8.0f)));
  ImGui::Separator();
  ImGui::Dummy(ImVec2(0, dpi(8.0f)));

  // 按钮宽度按各自文字实测自适应(size.x=0=ImGui自动宽; 行总宽已纳入winW计算)
  if (ImGui::Button(_("一键关联"), ImVec2(0, btnH))) {
    std::string exePath = getFccExePath();
    if (!exePath.empty()) {
      registerImageFileAssociationsAsync(exePath, true);
      g_config.associateImages = true;
      if (mpvOk) {
        registerVideoFileAssociationsAsync(exePath, true);
        g_config.associateVideos = true;
        registerMusicFileAssociationsAsync(exePath, true);
        g_config.associateMusic = true;
      }
      settingsSave();
    }
    g_config.assocPromptDismissed = true;
    s_assocPromptOpen = false;
  }

  ImGui::SameLine();

  // 打开设置
  if (ImGui::Button(_("打开设置"), ImVec2(0, btnH))) {
    s_assocPromptOpen = false;
    openSettings();
  }

  ImGui::SameLine();

  // 下次再说
  if (ImGui::Button(_("下次再说"), ImVec2(0, btnH))) {
    // 不设置 assocPromptDismissed，下次启动再提示
    s_assocPromptOpen = false;
  }

  ImGui::End();

  // 诊断探针(--debug 日志驱动验证, 向导探针同模式): 每秒输出
  // 窗口矩形/内容高度/滚动溢出量/图片中心vs窗口中心 → 自适应正确 =
  // scrollMax<=0 且窗口中心≈图片中心(图片被拖离时窗口被屏幕夹取属预期)。
  {
    static double s_lastLog = -1.0;
    double now = ImGui::GetTime();
    if (now - s_lastLog >= 1.0) {
      s_lastLog = now;
      ImGuiWindow* w = nullptr;
      ImGuiContext& gctx = *GImGui;
      for (ImGuiWindow* win : gctx.Windows)
        if (strstr(win->Name, "###AssocPrompt")) { w = win; break; }
      if (w) {
        float scrollMax = w->ScrollMax.y;  // >0 = 内容溢出(出滚动条)!
        dbgPrint("[AssocPrompt] rect=(%.0f,%.0f %.0fx%.0f) contentH=%.0f "
                 "scrollMax=%.0f winCTR=(%.0f,%.0f) imgCTR=(%.0f,%.0f)%s\n",
                 w->Pos.x, w->Pos.y, w->Size.x, w->Size.y,
                 w->ContentSize.y + w->WindowPadding.y * 2.0f, scrollMax,
                 w->Pos.x + w->Size.x * 0.5f, w->Pos.y + w->Size.y * 0.5f,
                 cx, cy,
                 scrollMax > 0.5f ? " <-- OVERFLOW(滚动条!)" : " OK");
      }
    }
  }
}

// ============================================================================
// debug-server 关联列表查询 (rpcDebug op=assoc_list 消费)
// 与 renderFileAssociationSection 完全同源的数据快照: 运行期真实状态
// ============================================================================
std::vector<SettingsAssocListDebug> settingsAssocListForDebug() {
    std::vector<SettingsAssocListDebug> r;
    // 三静态组 — 与渲染同源(图片/视频/音乐)
    r.push_back({"图片", getImageExts(), false});
    r.push_back({"视频", getVideoExts(), false});
    r.push_back({"音乐", getMusicExts(), false});
    // 动态"插件"组 — getPluginOnlyExts 同源(纯插件格式, 排除静态并集)
    r.push_back({"插件", getPluginOnlyExts(), true});
    return r;
}