// ============================================================================
// editor_rpc.cpp — 照片编辑器 RPC 域 (fccRpcDispatch)
//
// 需求: 线框编辑/图片编辑/面板参数 全API化; debug-server操作返回变化+坐标。
//
// 坐标语义: 默认画布像素坐标(左上原点); args.norm=true → 归一化[0,1]自动换算。
//           响应统一附带: change_rect(画布像素bbox) + bbox_norm(归一化) +
//           screen_rect(屏幕像素矩形, canvasToScreen实时映射)。
// 颜色: "#RGB"/"#RRGGBB"/"#RRGGBBAA" | [r,g,b,a] | 常用色名。
//
// op 一览:
//   info       — 编辑器状态(画布/图层/工具/选区/保存进度)
//   new_canvas — {w,h,color?} 创建空白画布直接进入编辑器(异步加载)
//   enter      — {path?} 进入编辑器(缺省=当前图片)
//   exit       — {force?} 退出(force=true丢弃未保存变更)
//   tool       — {tool} 切换工具(brush/eraser/fill/gradient/eyedropper/...)
//   brush      — {size?,hardness?,opacity?,color?,shape?,eraser?{...}} 笔刷参数
//   stroke     — {points,layer?} GPU画笔笔画(与鼠标绘画同路径)
//   draw       — {shape:line|rect|ellipse|circle|polygon|polyline, filled?,...}
//   fill       — {x,y,color?,tolerance?,contiguous?,layer?} 油漆桶
//   gradient   — {x0,y0,x1,y1,c1?,c2?,type?,layer?} 渐变
//   text       — {x,y,text,size?,font?,color?,layer?} 文字
//   select     — {mode:rect|ellipse|lasso|magic|all|none|invert,...} 选区
//   copy/cut   — 选区像素→剪贴板(内部+系统, PNG透明无损+画布偏移, 跨fcc进程)
//   paste      — 剪贴板→粘贴(选区位置/新图层; 系统剪贴板更新则先导入)
//   layer.list/add/remove/set/activate/duplicate/merge_down/merge_visible/move
//   layer.select/hide_others/show_all — 多选集设定; 隐藏未选中(#2757)/全部可见(#13505)
//   adjust     — {字段:值} 调光调色(GPU实时+持久化.fcc.json)
//   filter     — {name,layer?...,参数} CPU滤镜(尊重选区)
//   get_pixels — {x,y,w,h,layer?=-1} 像素直读→b64 RGBA8(合成或指定图层)
//   set_pixels — {x,y,w,h,b64,layer?=active} 像素直写(自动脏区+合成失效)
//   undo/redo  — 统一历史(图层+曲线)
//   transform  — {mode:rotate90|flip_h} 全图旋转/翻转(画布设置面板同款)
//   curve_add  — {rect:[x,y,w,h]|anchors:[...], inverted?} 新建线框
//   curve_anchors — {curve, anchors:[x0,y0,...]} 设置曲线锚点(画布拖拽同链路)
//   curve_transform — {flip:h|v, rotate:deg} 线框图层变换(面板按钮同链路)
//   curve_separate  — {curve} 分离线框为独立线框图层并单独选中(#2789菜单同链路)
//   canvas_resize — {w,h,scale_original?,anchor_col?,anchor_row?} 画布应用
//                   (GPU Lanczos3高质量缩放, pending=shader编译中需重试)
//   input      — (#2951) WndProc 键鼠注入: events=[move/down/up/key/char/wheel..]
//                或单 action; PostMessageW(主窗口) 与真实键鼠同链路(验收基础设施)
//   save       — {path?} 异步保存(进度查info.saving)
//
// 线程: 任意线程入口 → fcc::mainThreadSync 主线程执行(编辑器上下文
// 仅主线程安全; 与 overlay_rpc.cpp 同款模式)。所有 EditorContext 读取
// 都在主线程 lambda 内完成, RPC线程只搬运参数/结果。
// ============================================================================
#include "fcc_rpc.h"
#include "b64_util.h"   // #3301: b64::encode/decode 统一实现(像素流RPC)
#include "photo_editor/editor.h"
#include "photo_editor/editor_paint.h"
#include "photo_editor/editor_history.h"
#include "photo_editor/editor_ui.h"
#include "photo_editor/code_editor.h"   // (#15445) codeedit::selfTest — rpc meta.selftest
#include "fcp_format.h"                 // (#15457) meta.intread — .fcc内部条目全文读取
#include "curve.h"       // g_overlay (curve_anchors直接驱动线框编辑链路)
#include "input_handler.h"   // (#2920) inputSimRmbDraw (sim_rmb_draw真实链模拟)
#include "plugins/plugin_host.h"  // v47(#2938) enter 插件编辑工程桥
#include "i18n.h"
#include "viewer.h"
#include "font_registry.h"   // (#2947) text_edit 字体名→文件路径查询
#include "photo_editor/editor_text.h"   // (#15007) get_pixels 文本层惰性bake
#include "photo_editor/editor_ui.h"     // (#15094) getRightPanelState/getLayerPanelDbg
#include "panel_snap.h"                 // (#15094) imageRect(面板高度对齐验收)
#include "main_dispatch.h"
#include "log.h"
#include "wake_registry.h"   // 序14/16: pending进入编辑器即时唤醒
#ifdef _WIN32
#include "platform_win32.h"   // (#2952 R5) fccImeContextActive(IME关联证据)
#endif
#include <cmath>        // cosf/sinf/std::fabs (curve_transform)
#include "vendored_stb_write.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <unordered_map>
#include <atomic>   // (#2951) RPC注入会话截止时刻(跨线程: RPC线程置, 渲染/WndProc读)

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "math_const.h"   // refine4 P1-4: PI 常量单源
#endif

using nlohmann::json;
using fcc::mainThreadSync;

#ifdef _WIN32
extern HWND g_hwnd;   // platform_win32.cpp 全局主窗口(#2951 input op PostMessage 目标)
#endif

// (#2951) RPC 键鼠注入会话(抗物理鼠标覆盖) — 声明见 photo_editor/editor.h。
// 监督终验实锤: 注入 move/down/up 与机主物理鼠标消息同队列混排, imgui事件队列
// "后入者胜"且后端 focused+MouseTrackedArea==0 时逐帧 GetCursorPos 兜底写
// MousePos → 注入点击命中判定失效(tool不切text/focus不建立/字符被丢)。
// 会话期内 WndProc 丢弃未打标记的物理鼠标消息; 注入消息 lParam bit32 打标记
// (GET_X_LPARAM/GET_Y_LPARAM 只用低32位 → 语义零影响)。
namespace editor {
static std::atomic<unsigned long long> g_rpcInjectUntilMs{0};

void rpcInputSessionBegin(long long holdMs) {
#ifdef _WIN32
    if (holdMs < 1) holdMs = 1;
    unsigned long long deadline = GetTickCount64() + (unsigned long long)holdMs;
    unsigned long long cur = g_rpcInjectUntilMs.load();
    while (deadline > cur &&
           !g_rpcInjectUntilMs.compare_exchange_weak(cur, deadline)) {
    }
#else
    (void)holdMs;
#endif
}
bool rpcInputSessionActive() {
#ifdef _WIN32
    return g_rpcInjectUntilMs.load() > GetTickCount64();
#else
    return false;
#endif
}
bool rpcInputMsgTagged(long long lParam) {
    return (lParam & (1ll << 32)) != 0;
}
}  // namespace editor

namespace fccrpc {
namespace {

// ---- 颜色解析: "#RGB"/"#RRGGBB"/"#RRGGBBAA" | [r,g,b(,a)] | 常用色名 ----
bool parseColor(const json& v, uint8_t out[4]) {
    out[0] = out[1] = out[2] = 0; out[3] = 255;
    if (v.is_string()) {
        std::string s = v.get<std::string>();
        for (auto& c : s) c = (char)tolower((unsigned char)c);
        static const std::unordered_map<std::string, std::array<uint8_t, 3>> kNames = {
            {"black", {0, 0, 0}}, {"white", {255, 255, 255}}, {"red", {255, 0, 0}},
            {"green", {0, 128, 0}}, {"blue", {0, 0, 255}}, {"yellow", {255, 255, 0}},
            {"orange", {255, 165, 0}}, {"brown", {139, 69, 19}},
            {"saddlebrown", {139, 69, 19}}, {"sienna", {160, 82, 45}},
            {"chocolate", {210, 105, 30}}, {"tan", {210, 180, 140}},
            {"gray", {128, 128, 128}}, {"grey", {128, 128, 128}},
            {"lightgray", {211, 211, 211}}, {"darkgray", {64, 64, 64}},
            {"pink", {255, 192, 203}}, {"purple", {128, 0, 128}},
            {"cyan", {0, 255, 255}}, {"magenta", {255, 0, 255}},
            {"skyblue", {135, 206, 235}}, {"navy", {0, 0, 128}},
            {"olive", {128, 128, 0}}, {"beige", {245, 245, 220}},
            {"ivory", {255, 255, 240}}, {"gold", {255, 215, 0}},
            {"silver", {192, 192, 192}},
        };
        auto it = kNames.find(s);
        if (it != kNames.end()) {
            out[0] = it->second[0]; out[1] = it->second[1]; out[2] = it->second[2];
            return true;
        }
        if (!s.empty() && s[0] == '#') {
            std::string hex = s.substr(1);
            auto hexv = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                return -1;
            };
            if (hex.size() == 3) {
                int r = hexv(hex[0]), g = hexv(hex[1]), b = hexv(hex[2]);
                if (r < 0 || g < 0 || b < 0) return false;
                out[0] = (uint8_t)(r * 17); out[1] = (uint8_t)(g * 17);
                out[2] = (uint8_t)(b * 17);
                return true;
            }
            if (hex.size() == 6 || hex.size() == 8) {
                int comp[8];
                for (size_t i = 0; i < hex.size(); i++) {
                    comp[i] = hexv(hex[i]);
                    if (comp[i] < 0) return false;
                }
                out[0] = (uint8_t)(comp[0] * 16 + comp[1]);
                out[1] = (uint8_t)(comp[2] * 16 + comp[3]);
                out[2] = (uint8_t)(comp[4] * 16 + comp[5]);
                if (hex.size() == 8) out[3] = (uint8_t)(comp[6] * 16 + comp[7]);
                return true;
            }
        }
        return false;
    }
    if (v.is_array() && v.size() >= 3 && v[0].is_number()) {
        auto clamp8 = [](double d) { return (uint8_t)std::clamp(d, 0.0, 255.0); };
        out[0] = clamp8(v[0].get<double>());
        out[1] = clamp8(v[1].get<double>());
        out[2] = clamp8(v[2].get<double>());
        if (v.size() >= 4 && v[3].is_number()) out[3] = clamp8(v[3].get<double>());
        return true;
    }
    return false;
}

// ---- 工具名解析 ----
bool parseTool(const std::string& s, editor::Tool& out) {
    static const std::unordered_map<std::string, editor::Tool> kTools = {
        {"none", editor::Tool::None}, {"brush", editor::Tool::Brush},
        {"eraser", editor::Tool::Eraser}, {"fill", editor::Tool::Fill},
        {"gradient", editor::Tool::Gradient}, {"text", editor::Tool::Text},
        {"eyedropper", editor::Tool::Eyedropper},
        {"select_rect", editor::Tool::SelectRect},
        {"select_lasso", editor::Tool::SelectLasso},
        {"select_magic", editor::Tool::SelectMagic},
        {"select_ellipse", editor::Tool::SelectEllipse},
        {"move", editor::Tool::Move}, {"hand", editor::Tool::Hand},
        {"zoom", editor::Tool::Zoom}, {"curve", editor::Tool::Curve},
    };
    std::string low;
    for (char c : s) low += (char)tolower((unsigned char)c);
    auto it = kTools.find(low);
    if (it == kTools.end()) return false;
    out = it->second;
    return true;
}

// ---- 图层JSON(主线程内调用) ----
json layerToJson(int idx, const editor::Layer& l) {
    json j;
    j["idx"] = idx;
    j["name"] = l.name;
    j["w"] = l.w;
    j["h"] = l.h;
    j["visible"] = l.visible;
    j["opacity"] = l.opacity;
    j["blendMode"] = l.blendMode;
    j["offsetX"] = l.offsetX;
    j["offsetY"] = l.offsetY;
    j["fccOffX"] = l.fccOffX;   // (#3046) offset偏移(合成空间附加平移, fcc_offX/Y)
    j["fccOffY"] = l.fccOffY;
    j["rotation"] = l.rotation;
    j["scaleX"] = l.scaleX;
    j["scaleY"] = l.scaleY;
    j["isMask"] = l.isMaskLayer;
    j["isCurve"] = l.isCurveLayer;
    j["isVector"] = l.isVectorLayer;   // (#2830) 矢量图线框标志(自动化/AI判读)
    j["isTextMask"] = l.isTextMask;
    j["inverted"] = l.inverted;
    j["locked"] = l.locked;
    j["curveCount"] = (int)l.curveAnchors.size();   // (#3063 F2) 曲线数(往返结构比对)
    j["histId"] = l.histId;   // (#2749) 图层身份(范围链接锚点)
    j["inheritId"] = l.inheritId;   // (#3052) 继承目标histId(0=不继承)
    j["page"] = l.page;       // (#2944/#14960) 页面归宿(-1=无归属, >=源页数=插入的新页)
    j["isAnimationFrame"] = l.isAnimationFrame;   // (#2974) 动画帧图层标记
    j["frame"] = l.frame;     // (#2974) 帧归宿(帧图层组号, -1=公共背景层)
    if (l.frameDelay > 0) j["frameDelay"] = l.frameDelay;   // 帧时长(秒)
    if (l.frameInterp != 0) j["frameInterp"] = l.frameInterp;   // (#3063 F2) 帧级插值(0=离散 1=linear 2=fade 3=spline 4=paced)
    // (#3067 F5) SMIL参数集(仅非默认输出, 便于RPC核对持久化/应用结果)
    if (l.frameInterp == 3 || l.frameSpline[0] != 0.f || l.frameSpline[1] != 0.f ||
        l.frameSpline[2] != 1.f || l.frameSpline[3] != 1.f)
        j["frameSpline"] = json::array({l.frameSpline[0], l.frameSpline[1],
                                        l.frameSpline[2], l.frameSpline[3]});
    if (l.frameRepeat != -1) j["frameRepeat"] = l.frameRepeat;
    if (l.frameAdditive != 0) j["frameAdditive"] = l.frameAdditive;
    j["onDisplayPage"] = editor::layerOnDisplayPage(editor::editorCtx(), &l);   // (#14960 规则5)
    j["lazy"] = !l.lazySrc.empty() && l.pixels.empty();   // (#2955) 惰性态: 数据未解压(多页工程非显示页)
    if (!l.adjust.maskLinks.empty()) j["adjustMaskLinks"] = l.adjust.maskLinks;  // (#2749) 范围链接
    // 调色参数=图层数据(需求#2746): 仅非默认时输出, 便于RPC核对持久化/应用结果
    if (!l.adjust.isDefault()) {
        const auto& a = l.adjust;
        j["adjust"] = json{{"exposure", a.hdr_exposure}, {"highlight", a.hdr_highlight},
                           {"shadow", a.hdr_shadow}, {"brightness", a.bc_brightness},
                           {"contrast", a.bc_contrast}, {"hue", a.hsl_hue},
                           {"saturation", a.hsl_saturation}, {"lightness", a.hsl_lightness},
                           {"levels_black", a.levels_black}, {"levels_white", a.levels_white},
                           {"levels_gamma", a.levels_gamma}, {"temperature", a.cb_temp},
                           {"tint", a.cb_tint}, {"blur", a.blur_radius},
                           {"sharpen", a.sharpen_amount}, {"noise", a.noise_amount},
                           {"vignette", a.vignette_amount}, {"vignette_size", a.vignette_size},
                           {"film", a.film_amount}, {"vintage", a.vintage_amount},
                           {"scratch_seed", a.scratch_seed}, {"beauty_smooth", a.beauty_smooth},
                           {"beauty_whiten", a.beauty_whiten}, {"beauty_redden", a.beauty_redden},
                           {"beauty_sharpen", a.beauty_sharpen},
                           {"beauty_eye_brighten", a.beauty_eye_brighten}};
    }
    return j;
}

// ---- 变化区域响应(主线程内调用): bbox(画布像素)→change_rect/bbox_norm/screen ----
void bboxResponseMT(json& out, const float bbox[4], int layerIdx,
                    const editor::EditorContext& ctx) {
    float x0 = bbox[0], y0 = bbox[1], x1 = bbox[2], y1 = bbox[3];
    out["layer"] = layerIdx;
    out["change_rect"] = {x0, y0, x1, y1};
    if (ctx.canvasW > 0 && ctx.canvasH > 0) {
        out["bbox_norm"] = {x0 / ctx.canvasW, y0 / ctx.canvasH,
                            x1 / ctx.canvasW, y1 / ctx.canvasH};
    }
    float sx0, sy0, sx1, sy1;
    ctx.canvasToScreen(x0, y0, sx0, sy0);
    ctx.canvasToScreen(x1, y1, sx1, sy1);
    out["screen_rect"] = {std::min(sx0, sx1), std::min(sy0, sy1),
                          std::abs(sx1 - sx0), std::abs(sy1 - sy0)};
    out["canvas"] = {ctx.canvasW, ctx.canvasH};
}

// ---- 空白PNG生成(写%TEMP%) — new_canvas 共用 ----
bool writeBlankPng(int w, int h, const uint8_t color[4], std::string& outPath) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
    std::vector<uint8_t> px((size_t)w * h * 4);
    for (size_t i = 0; i < (size_t)w * h; i++) {
        px[i*4+0] = color[0]; px[i*4+1] = color[1];
        px[i*4+2] = color[2]; px[i*4+3] = color[3];
    }
    char tmp[MAX_PATH];
    DWORD len = GetTempPathA(sizeof(tmp), tmp);
    if (len == 0) return false;
    outPath = std::string(tmp) + "fcc_blank_" + std::to_string(w) + "x" +
              std::to_string(h) + "_" +
              std::to_string(GetCurrentProcessId()) + ".png";
    return stbi_write_png(outPath.c_str(), w, h, 4, px.data(), w * 4) != 0;
}

// 目标图层索引解析(主线程内): layer参数有效性
// 返回nullptr并填err
editor::Layer* resolveLayerMT(const editor::EditorContext& ctx, int layerIdx,
                              const char* opName, bool allowBase,
                              std::string& err) {
    if (layerIdx >= (int)ctx.layers.size()) {
        err = std::string(opName) + ": bad layer idx";
        return nullptr;
    }
    editor::Layer* el = ctx.layers[layerIdx].get();
    if (!el) { err = std::string(opName) + ": bad layer"; return nullptr; }
    if (el->isCurveLayer) {
        err = std::string(opName) + ": curve layer not paintable";
        return nullptr;
    }
    if (el->isMaskLayer && !allowBase) {
        err = std::string(opName) + ": mask layer not paintable here";
        return nullptr;
    }
    return el;
}

int layerIndexOfMT(const editor::EditorContext& ctx, editor::Layer* el) {
    for (size_t i = 0; i < ctx.layers.size(); i++)
        if (ctx.layers[i].get() == el) return (int)i;
    return -1;
}

// ---- b64 编解码(get_pixels/set_pixels 像素流) → src/b64_util.h 统一实现(#3301)
// 原语义=util默认opts: 跳过 =\n\r空格, 非法字符返回false

// 全画布bbox(fill/gradient/text/filter等全量变化的保守包围盒)
const float* bboxFullMT(const editor::EditorContext& ctx) {
    static thread_local float b[4];
    b[0] = 0;
    b[1] = 0;
    b[2] = ctx.canvasW > 0 ? (float)ctx.canvasW - 1 : 0;
    b[3] = ctx.canvasH > 0 ? (float)ctx.canvasH - 1 : 0;
    return b;
}

} // namespace

    // ---- info: 状态快照 ----
static bool rpcEditor_info(const char* op, const json& args, json& out) {
        json j = mainThreadSync<json>(
            [] {
                json j;
                j["active"] = editor::isEditorActive();
                if (!editor::isEditorActive()) return j;
                auto& ctx = editor::editorCtx();
                j["canvas"] = {ctx.canvasW, ctx.canvasH};
                j["source"] = ctx.sourceImagePath;
                j["activeLayer"] = ctx.activeLayerIdx;
                const char* toolName = "none";
                switch (ctx.currentTool) {
                case editor::Tool::Brush: toolName = "brush"; break;
                case editor::Tool::Eraser: toolName = "eraser"; break;
                case editor::Tool::Fill: toolName = "fill"; break;
                case editor::Tool::Gradient: toolName = "gradient"; break;
                case editor::Tool::Text: toolName = "text"; break;
                case editor::Tool::Eyedropper: toolName = "eyedropper"; break;
                case editor::Tool::SelectRect: toolName = "select_rect"; break;
                case editor::Tool::SelectLasso: toolName = "select_lasso"; break;
                case editor::Tool::SelectMagic: toolName = "select_magic"; break;
                case editor::Tool::SelectEllipse: toolName = "select_ellipse"; break;
                case editor::Tool::Move: toolName = "move"; break;
                case editor::Tool::Hand: toolName = "hand"; break;
                case editor::Tool::Zoom: toolName = "zoom"; break;
                case editor::Tool::Curve: toolName = "curve"; break;
                default: break;
                }
                j["tool"] = toolName;
                json layers = json::array();
                for (size_t i = 0; i < ctx.layers.size(); i++)
                    layers.push_back(layerToJson((int)i, *ctx.layers[i]));
                j["layers"] = std::move(layers);
                j["layerCount"] = (int)ctx.layers.size();
                // (#3021) 画布主色(面积占比最大颜色, 每次编辑操作后异步更新):
                // 画笔预览类底色用; 缺字段=尚在提取中。自动化验收/调试观测通道。
                {
                    uint8_t dc[4];
                    if (editor::editorDominantColor(dc))
                        j["dominantColor"] = {dc[0], dc[1], dc[2], dc[3]};
                }
                // (#2952 T2 验收) 选中集快照(点击文本断言"图层选中不变")
                j["selected"] = ctx.getSelectedIndices();
                // (#3042 S3) SVG 动画轨道状态(自动化验收/调试观测通道):
                // 轨道全字段摘要 + 播放时钟 + 编辑态(导出重生成判定) + 面板
                // 控件坐标快照(ui_click 注入用)。
                {
                    json anims = json::array();
                    for (size_t t = 0; t < ctx.svgAnims.size(); t++) {
                        const auto& tr = ctx.svgAnims[t];
                        json targets = json::array();
                        for (int ci : tr.targetCurves) targets.push_back(ci);
                        anims.push_back({
                            {"i", (int)t}, {"attr", tr.attribute},
                            {"targetId", tr.targetId}, {"isCss", tr.isCss},
                            {"edited", tr.edited}, {"dur", tr.dur},
                            {"begin", tr.begin}, {"repeat", tr.repeatCount},
                            {"additive", tr.additive}, {"freeze", tr.freeze},
                            {"accumulate", tr.accumulate},
                            {"keys", (int)tr.keys.size()},
                            {"targets", std::move(targets)},
                        });
                    }
                    j["svgAnims"] = std::move(anims);
                    j["svgAnimCount"] = (int)ctx.svgAnims.size();
                    j["svgAnimPlaying"] = ctx.svgAnimPlaying;
                    j["svgAnimTime"] = ctx.svgAnimTime;
                    j["svgAnimSel"] = ctx.svgAnimSel;
                    // (#3063 F2) 播放装载态观测: 宿主层数/每宿主轨道数(非空=
                    // 帧差异轨道连续插值装载中)
                    {
                        json ph = json::array();
                        int hosts = 0;
                        for (const auto& kv : ctx.svgAnimPlayTracks) {
                            hosts++;
                            json tk = json::array();
                            // (#3067 F5) 明细含repeat/additive/keys: 帧级SMIL参数装载生效观测
                            for (const auto& tr : kv.second) tk.push_back({
                                {"attr", tr.attribute}, {"repeat", tr.repeatCount},
                                {"additive", tr.additive}, {"keys", (int)tr.keys.size()}});
                            ph.push_back({{"hostTracks", std::move(tk)}});
                        }
                        j["svgAnimPlayHosts"] = hosts;
                        j["svgAnimPlayAttrs"] = std::move(ph);
                    }
                    j["previewMode"] = ctx.previewMode;   // (#3062 F1问题4) 预览兜底路径断言
                    // (#3053 S2) 帧动画状态(自动化验收/调试观测): animMode/当前
                    // 帧/帧数/各帧时长 + 动画设置面板播放控件坐标(ui_click注入用);
                    // (#3062 F1) 播放按钮(合并预览)/时间slider + selFrames(问题1断言)
                    j["animMode"] = ctx.animMode;
                    j["animFrameCur"] = ctx.animFrameCur;
                    j["animFrameCount"] = ctx.animFrameCount();
                    {
                        json fd = json::array();
                        for (float v : ctx.animFrameDurations()) fd.push_back(v);
                        j["animFrameDurations"] = std::move(fd);
                        auto ap = editor::getAnimSetPanelDbg();
                        j["animSetPanel"] = {
                            {"valid", ap.valid},
                            {"play", {ap.playX, ap.playY}},
                            {"clock", {ap.clockX, ap.clockY, ap.clockW}},
                            {"selFrames", ap.selFrames},
                            // (#3070 F7) 缓动预设行(uisl::buttonRow)最末按钮中心/宽 + 本帧是否渲染
                            {"presetRow", ap.presetRow},
                            {"preset", {ap.presetX, ap.presetY, ap.presetW}},
                        };
                    }
                    j["svgAnimEdited"] =
                        !ctx.svgAnims.empty() &&
                        svganim::tracksSignature(ctx.svgAnims) != ctx.svgAnimsSig;
                }
                // (#15094) 图层面板验收快照: 面板矩形/高度与图片显示高度对照、
                // 列表滚动位置、长按拖动模式与目标槽位(自动化断言用)
                {
                    auto ps = editor::getRightPanelState();
                    auto lp = editor::getLayerPanelDbg();
                    float il, it, ir, ib; psnap::imageRect(il, it, ir, ib);
                    j["layerPanel"] = {
                        {"x", ps.pos_x}, {"y", ps.pos_y}, {"w", ps.w}, {"h", ps.h},
                        {"imgH", ib - it},
                        {"scrollY", lp.scrollY}, {"scrollMax", lp.scrollMax},
                        {"listTop", lp.listTop}, {"listH", lp.listH},
                        {"outerScrollMax", lp.outerScrollMax},
                        {"outerScrollBarY", lp.outerScrollBarY},
                        {"gripTop", lp.gripTop}, {"gripHitH", lp.gripHitH},
                        {"rowTop0", lp.rowTop0}, {"rowH", lp.rowH}, {"rowStep", lp.rowStep},
                        {"disp", lp.disp},
                        {"dragMode", lp.dragMode}, {"armed", lp.armed},
                        {"pgDrag", lp.pgDrag}, {"dragPg", lp.dragPg},
                        {"page", lp.page}, {"pgB", lp.pgB},
                        {"grpFrame", lp.grpFrame},
                        {"rowKind", lp.rowKind}, {"rowRef", lp.rowRef},
                        {"rowTop", lp.rowTop}, {"rowBot", lp.rowBot},
                        {"rowLeft", lp.rowLeft}, {"rowBtn", lp.rowBtn},
                        {"rowRight", lp.rowRight},
                        {"topOpsX", lp.topOpsX}, {"topOpsY", lp.topOpsY},
                        {"topOpsBW", lp.topOpsBW},
                        {"pressed", lp.pressed}, {"scrollActive", lp.scrollActive},
                        {"dragFrom", lp.dragFrom},
                        {"followCnt", lp.followCnt}, {"lastTarget", lp.lastTarget},
                        {"slot", lp.slot}, {"to", lp.to}, {"userSized", lp.userSized}};
                }
                // (#3070 F7) 工具面板宽度快照: 面板宽 w / 本帧显式宽度下限 pw /
                // 内容理想宽(仅对照, 不参与决定面板宽) / 用户拖宽记忆 / 竖向滚动条。
                // 自动化断言连续 N 帧 w 不单调增长(自引用反馈环违例 FAIL)。
                {
                    auto ts = editor::getLeftPanelState();
                    auto td = editor::getToolPanelDbg();
                    j["toolPanel"] = {
                        {"x", ts.pos_x}, {"y", ts.pos_y}, {"w", td.w}, {"h", ts.h},
                        {"pw", td.pw},
                        {"contentIdealW", td.contentIdealW},
                        {"contentIdealH", td.contentIdealH},
                        {"userSized", td.userSized}, {"scrollY", td.scrollY}};
                }
                // (#2944/#14960) 页归属状态: 工程入口页/源页数/当前显示页(RPC核对用)
                j["pdfEditPage"] = ctx.pdfEditPage;
                j["pdfSourcePages"] = ctx.pdfSourcePages;
                j["displayPage"] = ctx.pageMode() ? ctx.currentEditPage() : -1;
                // (#14960) 「插入的新页」锚点链: [{"id":N,"anchor":M}] (anchor=-1=末尾)
                if (!ctx.insertedAnchors.empty()) {
                    json ins = json::array();
                    for (auto& kv : ctx.insertedAnchors)
                        ins.push_back({{"id", kv.first}, {"anchor", kv.second}});
                    j["insertedPages"] = std::move(ins);
                }
                if (ctx.selection.hasSelection()) {
                    int minX = 1 << 30, minY = 1 << 30, maxX = -1, maxY = -1;
                    for (int y = 0; y < ctx.selection.h; y++)
                        for (int x = 0; x < ctx.selection.w; x++)
                            if (ctx.selection
                                    .mask[(size_t)y * ctx.selection.w + x] > 0) {
                                minX = std::min(minX, x);
                                minY = std::min(minY, y);
                                maxX = std::max(maxX, x);
                                maxY = std::max(maxY, y);
                            }
                    if (maxX >= minX)
                        j["selection"] = {{"has", true},
                                          {"rect", {minX, minY, maxX, maxY}}};
                } else {
                    j["selection"] = {{"has", false}};
                }
                j["view"] = {{"scale", ctx.viewScale},
                             {"offsetX", ctx.viewOffsetX},
                             {"offsetY", ctx.viewOffsetY},
                             {"rotation", ctx.viewRotation}};
                // (#2957) 画布旋转/翻转标记(文档级): 自动测试/远程监督观测
                // (数据不旋转, 仅标记; 渲染GPU侧变换)
                j["canvasOrient"] = {{"rot", ctx.canvasRot},
                                     {"flipH", ctx.canvasFlipH},
                                     {"flipV", ctx.canvasFlipV}};
                // (#2951) 文本编辑焦点可观测(监督终验断言 focus 建立与否):
                // textParams 焦点层/项; -1=无焦点。与编辑器画布点击聚焦同源。
                j["textParams"] = {{"focusLayer", ctx.textParams.focusLayer},
                                   {"focusItem", ctx.textParams.focusItem}};
                // (#2952 验收观测) 光标字节偏移/屏幕位/IME 态(R2/R5 断言面)
                int cbp = -1; float csx = 0.f, csy = 0.f; bool imeOn = false;
                editor::editorTextDebugState(cbp, csx, csy, imeOn);
                j["textCaret"] = {{"bytePos", cbp}, {"sx", csx}, {"sy", csy}, {"ime", imeOn}};
#ifdef _WIN32
                j["textCaret"]["imeContext"] = fccImeContextActive();   // (#2952 R5) IME 上下文关联证据
#endif
                // (#2952 R8 验收) 历史构成: 像素快照数 vs 文本增量步数
                // (#3322) 历史字节(预算物化观测)
                j["hist"] = {{"snapshots", (int)editor::historySnapshotCount()},
                             {"textOps", (int)editor::textHistoryCount()},
                             {"textApplied", editor::textHistoryAppliedIdx()},
                             {"bytes", (long long)editor::historyMemoryBytes()}};
                // (#2952 R4 验收) 各页背景已生效删除集(画面 = 背景 ∪ 烘焙项)
                json rm = json::array();
                for (auto& kv : ctx.pageBgRmApplied)
                    rm.push_back({{"page", kv.first}, {"rm", kv.second}});
                j["pageBgRmApplied"] = std::move(rm);
                float sx, sy, ex, ey;
                ctx.canvasToScreen(0, 0, sx, sy);
                ctx.canvasToScreen((float)ctx.canvasW, (float)ctx.canvasH, ex, ey);
                j["canvas_screen_rect"] = {std::min(sx, ex), std::min(sy, ey),
                                           std::abs(ex - sx), std::abs(ey - sy)};
                const auto& br = ctx.brush;
                char hex[16];
                snprintf(hex, sizeof(hex), "#%02X%02X%02X%02X", br.color[0],
                         br.color[1], br.color[2], br.color[3]);
                j["brush"] = {{"size", br.size},
                              {"hardness", br.hardness},
                              {"opacity", br.opacity},
                              {"shape", (int)br.shape},
                              {"color", hex}};
                j["saving"] = editor::editorIsSaving();
                j["saveProgress"] = editor::editorGetSaveProgress();
                j["dirty"] = editor::editorHasUnsavedChanges();
                j["canUndo"] = editor::canUndo();
                j["canRedo"] = editor::canRedo();
                j["readOnly"] = ctx.fcpReadOnly;
                return j;
            },
            json(),
            60000);   // (#2944) 全页工程切页/保存占用主线程时info仍可等到结果(默认5s在忙帧误报busy)
        if (j.is_null()) { out["error"] = "info: main thread busy (timeout)"; return true; }
        out = std::move(j);
        return true;
}


    // ---- new_canvas: 空白画布直接进入编辑器(异步加载, poll info) ----
static bool rpcEditor_new_canvas(const char* op, const json& args, json& out) {
        int w = args.value("w", 1024);
        int h = args.value("h", 768);
        if (w < 8 || h < 8 || w > 16384 || h > 16384) {
            out["error"] = "new_canvas: w/h must be in [8,16384]";
            return true;
        }
        uint8_t color[4] = {255, 255, 255, 255};
        if (args.contains("color") && !parseColor(args["color"], color)) {
            out["error"] = "new_canvas: invalid color";
            return true;
        }
        std::string path;
        if (!writeBlankPng(w, h, color, path)) {
            out["error"] = "new_canvas: cannot write blank png";
            return true;
        }
        bool ok = mainThreadSync<bool>(
            [&path] {
                if (editor::isEditorActive()) return false;
                return editor::enterEditor(path);
            },
            false);
        if (!ok) {
            out["error"] = "new_canvas: editor busy (exit first) or enter failed";
            return true;
        }
        out["ok"] = true;
        out["path"] = path;
        out["w"] = w;
        out["h"] = h;
        out["note"] = "loading async; poll editor.info until active && canvas";
        return true;
}


    // ---- enter / exit ----
static bool rpcEditor_enter(const char* op, const json& args, json& out) {
        std::string path = args.value("path", "");
        bool ok = mainThreadSync<bool>(
            [&path] {
                std::string p = path;
                if (p.empty()) p = g_viewer.currentSource;
                if (p.empty()) return false;
                // (#2830) 幂等: 已激活且同源时不再重进 — enterEditor会清层重建
                // +异步解码, 立即后续stroke会与本轮加载竞态(编辑被加载结果覆盖)
                if (editor::isEditorActive() &&
                    editor::editorCtx().sourceImagePath == p)
                    return true;
                // v47(#2938) 通用编辑提供者: 插件格式(PDF 等)由插件转换产出
                // .fcc 工程; 原生格式/插件未就绪=null 走原路径(与 E 键入口一致)
                // (#15117) 插件提取改经渲染帧统一异步入口(worker 线程, 主线程
                // 不再同步等待大文档转换): 本处仅登记 pending — 载入进度由
                // info(active/canvas/layerCount)轮询观察(脚本既定语义不变)。
                extern bool g_pendingEnterEditor;
                extern std::string g_pendingEditorPath;
                g_pendingEnterEditor = true;
                g_pendingEditorPath = p;
                wake::notify();   // 序14/16: pending须醒着消费(#2678)
                return true;
            },
            false);
        if (!ok) { out["error"] = "enter: no image or editor busy"; return true; }
        out["ok"] = true;
        out["note"] = "loading async; poll editor/info until active && canvas";
        return true;
}

static bool rpcEditor_exit(const char* op, const json& args, json& out) {
        bool force = args.value("force", false);
        bool ok = mainThreadSync<bool>(
            [force] {
                if (!editor::isEditorActive()) return true;
                if (force) { editor::forceExitEditor(); return true; }
                return editor::requestExitEditor();
            },
            false);
        out["ok"] = ok;
        if (!ok)
            out["error"] = "exit: unsaved changes (use force=true to discard, "
                           "or save first)";
        return true;
}


    // ---- tool ----
static bool rpcEditor_tool(const char* op, const json& args, json& out) {
        std::string tool = args.value("tool", "");
        editor::Tool t;
        if (!parseTool(tool, t)) {
            out["error"] = "tool: unknown tool '" + tool + "'";
            return true;
        }
        json r = mainThreadSync<json>(
            [t] {
                if (!editor::isEditorActive())
                    return json{{"error", "tool: editor not active"}};
                editor::editorCtx().currentTool = t;
                return json{{"ok", true}};
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- curve_add: 新建线框(与画布绘制同链路: overlay追加曲线→下帧sync
    // 自动创建线框图层并增选)。rect=[x,y,w,h]归一化 或 anchors=[x0,y0,...];
    // inverted=true反相线框。自动化测试/远程编辑 ----
static bool rpcEditor_curve_add(const char* op, const json& args, json& out) {
        std::vector<ImVec2> pts;
        bool isRect = false;
        if (args.contains("rect") && args["rect"].is_array() &&
            args["rect"].size() >= 4) {
            float x = args["rect"][0].get<float>();
            float y = args["rect"][1].get<float>();
            float w = args["rect"][2].get<float>();
            float h = args["rect"][3].get<float>();
            pts = {{x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}};
            isRect = true;
        } else if (args.contains("anchors") && args["anchors"].is_array() &&
                   args["anchors"].size() >= 6 &&
                   args["anchors"].size() % 2 == 0) {
            for (size_t i = 0; i + 1 < args["anchors"].size(); i += 2)
                pts.push_back({args["anchors"][i].get<float>(),
                               args["anchors"][i + 1].get<float>()});
        } else {
            out["error"] = "curve_add: expected rect [x,y,w,h] or anchors "
                           "[x0,y0,...] (normalized)";
            return true;
        }
        bool inverted = args.value("inverted", false);
        json r = mainThreadSync<json>(
            [pts, isRect, inverted] {
                if (!editor::isEditorActive())
                    return json{{"error", "curve_add: editor not active"}};
                BezierCurve c =
                    isRect ? makeRectCurve(pts) : makeBezierCurve(pts);
                c.inverted = inverted;
                auto& curves = g_overlay.currentCurves();
                curves.push_back(std::move(c));   // 下帧sync自动建线框图层
                g_viewer.needsUpdate = true;
                return json{{"ok", true}, {"index", (int)curves.size() - 1}};
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- sim_rmb_draw: 模拟右键画线框完整真实链(#2920) — points=[[x,y],...]
    // 屏幕坐标序列, 走input_handler真实函数序列(startDrawing→sampleDrawPoint
    // →finalizeOverlayDrawing, 含拟合/最小直径过滤/pushUndo/save全部副作用);
    // 与curve_add(直接push)对照可定位两链差异。主线程同步执行。
static bool rpcEditor_sim_rmb_draw(const char* op, const json& args, json& out) {
        if (!args.contains("points") || !args["points"].is_array() ||
            args["points"].size() < 2) {
            out["error"] = "sim_rmb_draw: expected points [[x,y],...] (screen coords, >=2)";
            return true;
        }
        std::vector<std::pair<float, float>> pts;
        bool bad = false;
        for (auto& p : args["points"]) {
            if (!p.is_array() || p.size() < 2 || !p[0].is_number() ||
                !p[1].is_number()) { bad = true; break; }
            pts.push_back({p[0].get<float>(), p[1].get<float>()});
        }
        if (bad) { out["error"] = "sim_rmb_draw: bad point entry"; return true; }
        json r = mainThreadSync<json>(
            [pts] {
                if (!editor::isEditorActive())
                    return json{{"error", "sim_rmb_draw: editor not active"}};
                inputSimRmbDraw(pts);
                return json{{"ok", true}, {"note", "next frames reconcile layers"}};
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- curve_merge/curve_dedup: 线框合并/去重(H键/X键同语义, 显式曲线索引;
    // 作用域=已选中且未锁定的线框图层, 落地/关联继承同UI路径) — 自动化测试/远程编辑 ----
static bool rpcEditor_curve_merge_curve_dedup(const char* op, const json& args, json& out) {
        bool isMerge = (op[6] == 'm');
        int curveIdx = args.value("curve", -1);
        std::string opName = op;
        json r = mainThreadSync<json>(
            [isMerge, curveIdx, opName] {
                if (!editor::isEditorActive())
                    return json{{"error", opName + ": editor not active"}};
                auto& curves = g_overlay.currentCurves();
                if (curveIdx < 0 || curveIdx >= (int)curves.size())
                    return json{{"error", opName + ": bad curve idx"}};
                // (#14734风主令) H/X仅支持闭合线框
                if (curves[curveIdx].open)
                    return json{{"error", opName + ": only closed curves supported"}};
                std::vector<uint8_t> scopeMask;
                int hostLayerIdx = -1;
                if (!editor::editorCurveScopeMask(curveIdx, scopeMask, &hostLayerIdx))
                    return json{{"error", opName +
                        ": curve not in selected & unlocked wireframe layer"}};
                std::vector<BezierCurve> before = curves;
                int n = isMerge
                    ? curveMergeOverlapping(curves, curveIdx, &scopeMask)
                    : curveDedupOverlapping(curves, curveIdx, &scopeMask);
                if (n < 0) return json{{"error", opName + ": bad state"},
                                       {"code", n}};
                if (n == 0) return json{{"ok", true}, {"affected", 0}};
                if (isMerge) {
                    bool landed = editor::editorApplyCurveMergeResult(
                        before, curves, curveIdx, hostLayerIdx);
                    g_viewer.showToast(_("线框已合并"));
                    return json{{"ok", true}, {"affected", n},
                                 {"landed", landed}, {"hostLayer", hostLayerIdx}};
                }
                editor::editorNotifyCurveModifiedForHistory();
                g_viewer.showToast(_("线框已去重"));
                return json{{"ok", true}, {"affected", n}};
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; if (r.contains("code")) out["code"]=r["code"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- (#2947) text_list / text_edit / text_create: 文本图层可编辑项驱动 ----
    // text_list: 列出文本层(page 页归属)+各文本框内容/字体/字号/特效/未编辑判定
    // text_edit: layer+item, 可选 text/fontSize/fontFamily/italic/bold/weight/color[4]/
    //            shadowAngleDeg/shadowDistPx/outlineWidthPx → 写回项+重烘焙+历史
    // text_create: cx/cy(画布像素) → 新建文本框(无选中文本层时新建文本层并选中)
static bool rpcEditor_text_list(const char* op, const json& args, json& out) {
        json r = mainThreadSync<json>([] {
            if (!editor::isEditorActive()) return json{{"error", "text_list: editor not active"}};
            auto& ctx = editor::editorCtx();
            json arr = json::array();
            for (int i = 0; i < (int)ctx.layers.size(); i++) {
                editor::Layer* l = ctx.layers[i].get();
                if (!l || !l->isTextLayer) continue;
                json items = json::array();
                for (int k = 0; k < (int)l->textItems.size(); k++) {
                    const fccedit::TextItem& it = l->textItems[k];
                    items.push_back(json{
                        {"i", k}, {"text", it.text},
                        {"x", it.x}, {"y", it.y}, {"w", it.w}, {"h", it.h},
                        {"fontSizePx", it.fontSizePx},
                        {"fontFamily", it.fontFamily}, {"fontPath", it.fontPath},
                        {"italic", it.italic}, {"bold", it.bold}, {"weight", it.weight},
                        {"color", json::array({(int)it.color[0], (int)it.color[1],
                                               (int)it.color[2], (int)it.color[3]})},
                        {"shadowAngleDeg", it.shadowAngleDeg},
                        {"shadowDistPx", it.shadowDistPx},
                        {"outlineWidthPx", it.outlineWidthPx},
                        {"lines", (int)it.lines.size()},
                        {"srcRuns", (int)it.srcRuns.size()},
                        {"originHash", (unsigned long long)it.originHash},
                        {"unedited", fccedit::textItemUnedited(it)}
                    });
                }
                arr.push_back(json{{"layer", i}, {"name", l->name}, {"page", l->page},
                                   {"visible", l->visible}, {"items", items}});
            }
            return json{{"ok", true}, {"textLayers", arr},
                        {"focusLayer", ctx.textParams.focusLayer},
                        {"focusItem", ctx.textParams.focusItem}};
        }, json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r); return true;
}

static bool rpcEditor_text_edit(const char* op, const json& args, json& out) {
        int layer = args.value("layer", -1), item = args.value("item", -1);
        bool hasText = args.contains("text");
        std::string text = hasText ? args["text"].get<std::string>() : std::string();
        float fontSize = args.value("fontSize", -1.f);
        bool hasFamily = args.contains("fontFamily");
        std::string family = hasFamily ? args["fontFamily"].get<std::string>() : std::string();
        std::vector<int> col = args.contains("color") ? args["color"].get<std::vector<int>>()
                                                      : std::vector<int>();
        int italic = args.value("italic", -1), bold = args.value("bold", -1);
        int weight = args.value("weight", -1);
        float shAng = args.value("shadowAngleDeg", -1.f);
        float shDist = args.value("shadowDistPx", -1.f);
        float olW = args.value("outlineWidthPx", -1.f);
        // (#2983-R5) 排版参数(可选, 缺省不改): 字距px/行距倍数/换行0自动1不换/对齐0左1中2右
        bool hasLs = args.contains("letterSpacingPx");
        float lsV = hasLs ? args["letterSpacingPx"].get<float>() : 0.f;
        bool hasLh = args.contains("lineHeightMul");
        float lhV = hasLh ? args["lineHeightMul"].get<float>() : 0.f;
        int wrapV = args.value("wrapMode", -1);
        int alignV = args.value("textAlign", -1);
        // (#2983-R13) 几何参数(可选, 缺省不改): 框位置/尺寸(归一化) — 拖动文本框的
        // RPC 验证路径(与 UI s_txd 拖动同改 TextItem.x/y, 触发墨迹口径的 keep 剔除)
        bool hasX = args.contains("x"), hasY = args.contains("y");
        bool hasW = args.contains("w"), hasH = args.contains("h");
        float gx = hasX ? args["x"].get<float>() : 0.f;
        float gy = hasY ? args["y"].get<float>() : 0.f;
        float gw = hasW ? args["w"].get<float>() : 0.f;
        float gh = hasH ? args["h"].get<float>() : 0.f;
        json r = mainThreadSync<json>(
            [layer, item, hasText, text, fontSize, hasFamily, family, col,
             italic, bold, weight, shAng, shDist, olW, hasLs, lsV, hasLh, lhV,
             wrapV, alignV, hasX, hasY, hasW, hasH, gx, gy, gw, gh] {
                if (!editor::isEditorActive()) return json{{"error", "text_edit: editor not active"}};
                auto& ctx = editor::editorCtx();
                if (!editor::editorTextFocusItem(layer, item))
                    return json{{"error", "text_edit: bad layer/item or not text layer"}};
                editor::Layer* l = ctx.layers[layer].get();
                fccedit::TextItem& it = l->textItems[item];
                const fccedit::TextItem before = it;   // (#2952 R8) 增量步基准
                if (hasText) it.text = text;
                if (fontSize > 0.f) it.fontSizePx = fontSize;
                if (hasFamily) {
                    it.fontFamily = family;
                    it.fontPath.clear(); it.fontFace = 0;
                    // (#2983) FT 权威解析(注册表+face 校验), 不直取 g_fontFamilies
                    const fccedit::FontFaceRef r =
                        fccedit::ftResolveFontFace(family, it.bold ? 700 : it.weight,
                                                   it.italic != 0);
                    if (!r.path.empty()) { it.fontPath = r.path; it.fontFace = r.index; }
                }
                if (italic >= 0) it.italic = italic ? 1 : 0;
                if (bold >= 0) it.bold = bold ? 1 : 0;
                if (weight >= 100) it.weight = weight;
                if (col.size() == 4) for (int i = 0; i < 4; i++) it.color[i] = (uint8_t)(col[i] & 0xFF);
                if (shAng >= 0.f) it.shadowAngleDeg = shAng;
                if (shDist >= 0.f) it.shadowDistPx = shDist;
                if (olW >= 0.f) it.outlineWidthPx = olW;
                if (hasLs) it.letterSpacingPx = lsV;              // (#2983-R5) 可负
                if (hasLh && lhV > 0.f) it.lineHeightMul = lhV;
                if (wrapV >= 0) it.wrapMode = wrapV ? 1 : 0;
                if (alignV >= 0) it.textAlign = std::max(0, std::min(2, alignV));
                if (hasX) it.x = gx;                               // (#2983-R13) 几何
                if (hasY) it.y = gy;
                if (hasW && gw > 0.f) it.w = gw;
                if (hasH && gh > 0.f) it.h = gh;
                editor::editorTextRebakeLayer(l);
                ctx.markDirty(); g_viewer.needsUpdate = true;
                // (#2952 R8) 文字/参数改动 = 增量历史步(禁止全层像素快照)
                if (l->histId) {
                    editor::TextOpRec op;
                    op.layerHistId = l->histId; op.item = item;
                    op.oldState = before; op.newState = it;
                    editor::pushTextHistory(op);
                } else {
                    editor::pushHistorySnapshot();   // 无 histId(异常态): 兜底快照
                }
                return json{{"ok", true}, {"layer", layer}, {"item", item},
                            {"text", it.text}, {"fontSizePx", it.fontSizePx},
                            {"unedited", fccedit::textItemUnedited(it)}};
            }, json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r); return true;
}

static bool rpcEditor_text_create(const char* op, const json& args, json& out) {
        float cx = args.value("cx", 0.f), cy = args.value("cy", 0.f);
        json r = mainThreadSync<json>([cx, cy] {
            int ol = -1, oi = -1;
            if (!editor::editorTextCreateItem(cx, cy, ol, oi)) return json{{"error", "text_create: failed"}};
            return json{{"ok", true}, {"layer", ol}, {"item", oi}};
        }, json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r); return true;
}


    // ---- curve_separate: 分离线框为独立线框图层并单独选中(右键菜单同链路) ----
    // mode: 2=已分离(新图层=宿主层上方) 1=已独占图层仅单独选中
static bool rpcEditor_curve_separate(const char* op, const json& args, json& out) {
        int curveIdx = args.value("curve", -1);
        json r = mainThreadSync<json>([curveIdx] {
            if (!editor::isEditorActive())
                return json{{"error", "curve_separate: editor not active"}};
            int res = editor::editorSeparateCurve(curveIdx);
            if (res < 0)
                return json{{"error", "curve_separate: curve not in visible wireframe layer"}};
            if (res == 0)
                return json{{"error", "curve_separate: layer locked or text-mask"}};
            if (res == 2) editor::editorNotifyCurveModifiedForHistory();
            auto& ectx = editor::editorCtx();
            g_viewer.needsUpdate = true;
            return json{{"ok", true}, {"mode", res},
                        {"activeLayer", ectx.activeLayerIdx},
                        {"selected", ectx.getSelectedIndices()},
                        {"layers", (int)ectx.layers.size()}};
        }, json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- curve_anchors: 直接设置overlay曲线锚点(与画布拖拽完全同链路:
    // per-frame sync检测changed→Ctrl按住时GPU像素变形; 自动化测试/远程编辑) ----
    // anchors=[x0,y0,...]归一化[0,1], 数量须与现有曲线一致(数量变化走画布交互)
static bool rpcEditor_curve_anchors(const char* op, const json& args, json& out) {
        int curveIdx = args.value("curve", 0);
        if (!args.contains("anchors") || !args["anchors"].is_array() ||
            args["anchors"].size() < 6 || args["anchors"].size() % 2 != 0) {
            out["error"] = "curve_anchors: expected anchors array [x0,y0,...] "
                           "(normalized, >=3 pairs, count must match)";
            return true;
        }
        std::vector<float> pts;
        pts.reserve(args["anchors"].size());
        for (auto& v : args["anchors"]) pts.push_back(v.get<float>());
        json r = mainThreadSync<json>(
            [curveIdx, pts] {
                if (!editor::isEditorActive())
                    return json{{"error", "curve_anchors: editor not active"}};
                auto& curves = g_overlay.currentCurves();
                if (curveIdx < 0 || curveIdx >= (int)curves.size())
                    return json{{"error", "curve_anchors: bad curve idx"}};
                auto& c = curves[curveIdx];
                if (c.anchors.size() != pts.size() / 2)
                    return json{{"error", "curve_anchors: anchor count mismatch (" +
                                   std::to_string(c.anchors.size()) + " expected)"}};
                for (size_t i = 0; i < pts.size() / 2; i++) {
                    c.anchors[i].x = pts[i * 2];
                    c.anchors[i].y = pts[i * 2 + 1];
                }
                g_viewer.needsUpdate = true;
                return json{{"ok", true}, {"count", (int)(pts.size() / 2)}};
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- curve_transform: 线框图层几何变换(与面板图层编辑tab完全同链路:
    // 直接改curveAnchors + notifyLayersChanged即时重建eraseMask/调色范围;
    // 自动化测试/远程编辑) ----
    // flip="h"|"v" 水平/垂直翻转; rotate=度(绕画布中心, 宽高比补偿)
static bool rpcEditor_curve_transform(const char* op, const json& args, json& out) {
        bool flipH = false, flipV = false;
        float rotate = 0.f;
        if (args.contains("flip")) {
            if (!args["flip"].is_string()) {
                out["error"] = "curve_transform: flip must be \"h\"|\"v\"";
                return true;
            }
            std::string f = args["flip"].get<std::string>();
            if (f == "h") flipH = true;
            else if (f == "v") flipV = true;
            else { out["error"] = "curve_transform: flip must be h|v"; return true; }
        }
        if (args.contains("rotate")) rotate = args["rotate"].get<float>();
        if (!flipH && !flipV && std::fabs(rotate) < 1e-4f) {
            out["error"] = "curve_transform: expected flip=h|v or rotate=deg";
            return true;
        }
        json r = mainThreadSync<json>(
            [flipH, flipV, rotate] {
                if (!editor::isEditorActive())
                    return json{{"error", "curve_transform: editor not active"}};
                auto& ctx = editor::editorCtx();
                float aspect = (float)ctx.canvasW / (float)ctx.canvasH;
                float rad = rotate * kPi / 180.f;
                float ca = cosf(rad), sa = sinf(rad);
                int n = 0;
                for (int idx : ctx.getSelectedIndices()) {
                    if (idx < 0 || idx >= (int)ctx.layers.size()) continue;
                    editor::Layer* l = ctx.layers[idx].get();
                    if (!l->isCurveLayer) continue;
                    for (size_t ci = 0; ci < l->curveAnchors.size(); ci++) {
                        for (auto& pt : l->curveAnchors[ci]) {
                            if (flipH) pt.x = 1.f - pt.x;
                            if (flipV) pt.y = 1.f - pt.y;
                            if (std::fabs(rotate) >= 1e-4f) {
                                float dx = (pt.x - 0.5f) * aspect;
                                float dy = pt.y - 0.5f;
                                pt.x = 0.5f + (dx * ca - dy * sa) / aspect;
                                pt.y = 0.5f + dx * sa + dy * ca;
                            }
                        }
                        l->svgBypassDirty((int)ci);   // (#3039) 锚点变换=编辑 → 旁路置_dirty
                    }
                    // (#2820/#14018) 矢量线框渐变控制点随flip/rotate同步(与锚点同公式同顺序)
                    if (flipH) editor::editorGradPointsFlip(*l, true);
                    if (flipV) editor::editorGradPointsFlip(*l, false);
                    if (std::fabs(rotate) >= 1e-4f)
                        editor::editorGradPointsRotateCenter(*l, rad, aspect);
                    ++n;
                }
                if (!n)
                    return json{{"error", "curve_transform: no curve layer selected"}};
                editor::notifyLayersChanged();  // =面板按钮: 同帧重建eraseMask+范围
                ctx.markDirty();
                return json{{"ok", true}, {"layers", n}};
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- brush: 笔刷参数 ----
static bool rpcEditor_brush(const char* op, const json& args, json& out) {
        json r = mainThreadSync<json>(
            [&args] {
                if (!editor::isEditorActive())
                    return json{{"error", "brush: editor not active"}};
                auto& ctx = editor::editorCtx();
                auto apply = [&args](auto& b, bool isBrush) {
                    if (args.contains("size"))
                        // (#2830) 下限0: 画笔大小0~100(UI); RPC放宽上限测试粗笔
                        b.size = std::clamp(args["size"].get<float>(), 0.f, 2000.f);
                    if (args.contains("hardness"))
                        b.hardness =
                            std::clamp(args["hardness"].get<float>(), 0.f, 1.f);
                    if (args.contains("opacity"))
                        b.opacity =
                            std::clamp(args["opacity"].get<float>(), 0.f, 1.f);
                    if (isBrush) {
                        if (args.contains("color"))
                            parseColor(args["color"], b.color);
                        if (args.contains("shape"))
                            b.shape = (editor::BrushShape)std::clamp(
                                args["shape"].get<int>(), 0, 3);
                        if (args.contains("smooth"))
                            b.smooth = args["smooth"].get<bool>();
                        // (#2830) 矢量图/绑定线框模式
                        if (args.contains("vectorMode"))
                            b.vectorMode = args["vectorMode"].get<bool>();
                        if (args.contains("bindFrame"))
                            b.bindFrame = args["bindFrame"].get<bool>();
                    }
                };
                apply(ctx.brush, true);
                // (#2963) 十字光标勾选(全局光标选项ctx.cursor, 非brush参数
                // 故在apply lambda外直接读写)
                if (args.contains("crossCursor"))
                    ctx.cursor.crossCursor = args["crossCursor"].get<bool>();
                // (#14072-8) RPC一致性: 仅传color时其alpha同步到画笔透明度
                // (双传color+opacity=显式opacity优先)
                if (args.contains("color") && !args.contains("opacity"))
                    ctx.brush.opacity = ctx.brush.color[3] / 255.f;
                if (args.contains("eraser") && args["eraser"].is_object()) {
                    const json& e = args["eraser"];
                    if (e.contains("size"))
                        ctx.eraser.size =
                            std::clamp(e["size"].get<float>(), 1.f, 2000.f);
                    if (e.contains("hardness"))
                        ctx.eraser.hardness =
                            std::clamp(e["hardness"].get<float>(), 0.f, 1.f);
                    if (e.contains("opacity"))
                        ctx.eraser.opacity =
                            std::clamp(e["opacity"].get<float>(), 0.f, 1.f);
                }
                char hex[16];
                snprintf(hex, sizeof(hex), "#%02X%02X%02X%02X", ctx.brush.color[0],
                         ctx.brush.color[1], ctx.brush.color[2],
                         ctx.brush.color[3]);
                return json{{"ok", true},
                            {"brush",
                             {{"size", ctx.brush.size},
                              {"hardness", ctx.brush.hardness},
                              {"opacity", ctx.brush.opacity},
                              {"color", hex},
                              {"shape", (int)ctx.brush.shape},
                               {"vectorMode", ctx.brush.vectorMode},
                               {"bindFrame", ctx.brush.bindFrame},
                               {"crossCursor", ctx.cursor.crossCursor}}},
                            {"eraser",
                             {{"size", ctx.eraser.size},
                              {"hardness", ctx.eraser.hardness},
                              {"opacity", ctx.eraser.opacity}}}};
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- stroke: GPU画笔笔画 ----
static bool rpcEditor_stroke(const char* op, const json& args, json& out) {
        bool norm = args.value("norm", false);
        std::vector<std::pair<float, float>> rawPts;
        if (!args.contains("points") || !args["points"].is_array() ||
            args["points"].empty()) {
            out["error"] = "stroke: points must be [[x,y],...]";
            return true;
        }
        for (const auto& p : args["points"]) {
            if (!p.is_array() || p.size() < 2 || !p[0].is_number() ||
                !p[1].is_number()) {
                out["error"] = "stroke: bad point entry";
                return true;
            }
            rawPts.push_back({p[0].get<float>(), p[1].get<float>()});
        }
        if (rawPts.size() > 4096) rawPts.resize(4096);
        // 参数(RPC线程解析, 主线程消费)
        float pSize = args.value("size", -1.f);      // -1=用当前笔刷
        float pHardness = args.value("hardness", -1.f);
        float pOpacity = args.value("opacity", -1.f);
        int pShape = args.value("shape", -1);
        bool pEraser = args.value("eraser", false);
        uint8_t pColor[4] = {255, 255, 255, 255};
        bool hasColor = false;
        if (args.contains("color")) {
            if (!parseColor(args["color"], pColor)) {
                out["error"] = "stroke: invalid color";
                return true;
            }
            hasColor = true;
        }
        int layerIdx = args.value("layer", -1);
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "stroke: editor not active"}};
                auto& ctx = editor::editorCtx();
                if (ctx.canvasW <= 0)
                    return json{{"error", "stroke: canvas not ready"}};
                std::vector<std::pair<float, float>> pts = rawPts;
                if (norm)
                    for (auto& p : pts) {
                        p.first *= (float)ctx.canvasW;
                        p.second *= (float)ctx.canvasH;
                    }
                // (#2830→#14072-2) 绑定线框模式不再阻断RPC绘制(新语义: 仅左键
                // 点击锚点=绑定切换, 锚点外=画笔流程; RPC无锚点概念恒可画)
                // (#2830) 矢量图模式: 画笔笔画生成矢量非闭合曲线(并入矢量线框层)
                if (ctx.brush.vectorMode && !pEraser) {
                    float vb[4] = {1e30f, 1e30f, -1e30f, -1e30f};
                    for (const auto& q : pts) {
                        vb[0] = std::min(vb[0], q.first);
                        vb[1] = std::min(vb[1], q.second);
                        vb[2] = std::max(vb[2], q.first);
                        vb[3] = std::max(vb[3], q.second);
                    }
                    if (vb[2] < vb[0]) { vb[0]=vb[1]=vb[2]=vb[3]=0.f; }
                    // (#14078) 与鼠标路径同流程: 笔迹承载层→转矢量曲线→向下合并
                    // (#14072-2) bind=true=右键语义: 新曲线自动绑定当前画笔
                    // (#2878) pressures空=控制点全满压(RPC无压力语义)
                    // (#16090风主令) 矢量笔迹不夺选中: addLayerAt副作用(强制active=
                    // 新层+清多选)前保存原态, 收尾后恢复 — 合并=选中不变;
                    // 自立=原选中+新笔迹层(editorFinishVectorStroke自立分支已加,
                    // 此处恢复覆盖后按存活判定补加)
                    const int preActive = ctx.activeLayerIdx;
                    const std::set<int> preSel = ctx.multiSelectIndices;
                    editor::Layer* sl = ctx.addLayerAt(
                        std::clamp(ctx.activeLayerIdx + 1, 0,
                                   (int)ctx.layers.size()),
                        "vectorStrokeRpc");
                    editor::editorFinishVectorStroke(sl, pts, {},
                                                     args.value("bind", false));
                    bool survived = false;   // 自立=承载层仍在栈中(合并=已删除)
                    for (auto& l : ctx.layers) if (l.get() == sl) { survived = true; break; }
                    if (preActive >= 0 && preActive < (int)ctx.layers.size()) {
                        ctx.activeLayerIdx = preActive;
                        ctx.multiSelectIndices = preSel;
                        if (!ctx.multiSelectIndices.count(ctx.activeLayerIdx))
                            ctx.multiSelectIndices.insert(ctx.activeLayerIdx);
                        if (survived && sl) {
                            int si = -1;
                            for (int i = 0; i < (int)ctx.layers.size(); i++)
                                if (ctx.layers[i].get() == sl) { si = i; break; }
                            if (si >= 0) ctx.multiSelectIndices.insert(si);
                        }
                        ctx.sanitizeSelection();
                    }
                    json res;
                    res["ok"] = true;
                    res["vector"] = true;
                    res["points"] = pts.size();
                    bboxResponseMT(res, vb, -1, ctx);
                    return res;
                }
                editor::ProgStrokeParams p;
                p.size = pSize > 0 ? pSize : ctx.brush.size;
                p.hardness = pHardness >= 0 ? pHardness : ctx.brush.hardness;
                p.opacity = pOpacity >= 0 ? pOpacity : ctx.brush.opacity;
                p.shape = pShape >= 0 ? std::clamp(pShape, 0, 3)
                                      : (int)ctx.brush.shape;
                p.eraser = pEraser;
                if (hasColor)
                    memcpy(p.color, pColor, 4);
                else
                    memcpy(p.color, ctx.brush.color, 4);
                // (#14072-1) 只传color未传opacity: 按颜色alpha派生笔迹透明度
                // (与#14072-8同步语义一致: fg alpha≡笔刷透明度; 有效透明度
                // 在editorPaintStrokeProg单次施加, 不再乘color[3])
                if (hasColor && pOpacity < 0)
                    p.opacity = p.color[3] / 255.f;
                float bbox[4] = {0, 0, 0, 0};
                int target = editor::editorPaintStrokeProg(pts, p, layerIdx, bbox);
                if (target < 0)
                    return json{{"error", "stroke: failed (bad layer / empty)"}};
                json res;
                res["ok"] = true;
                res["points"] = pts.size();
                bboxResponseMT(res, bbox, target, ctx);
                return res;
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- draw: 图元绘制 ----
static bool rpcEditor_draw(const char* op, const json& args, json& out) {
        std::string shape = args.value("shape", "");
        bool filled = args.value("filled", false);
        float width = std::clamp(args.value("width", 8.0f), 1.f, 500.f);
        float opacity = std::clamp(args.value("opacity", 1.0f), 0.f, 1.f);
        float hardness = std::clamp(args.value("hardness", 0.9f), 0.f, 1.f);
        uint8_t color[4] = {0, 0, 0, 255};
        {
            uint8_t def[4] = {255, 255, 255, 255};
            memcpy(color, def, 4);
        }
        if (args.contains("color")) {
            if (!parseColor(args["color"], color)) {
                out["error"] = "draw: invalid color";
                return true;
            }
        }
        // 原始参数透传给主线程(norm换算需画布尺寸)
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "draw: editor not active"}};
                auto& ctx = editor::editorCtx();
                if (ctx.canvasW <= 0)
                    return json{{"error", "draw: canvas not ready"}};
                bool norm = args.value("norm", false);
                float cw = (float)ctx.canvasW, ch = (float)ctx.canvasH;
                auto px = [&](float v, bool isX) {
                    return norm ? (isX ? v * cw : v * ch) : v;
                };
                std::vector<std::pair<float, float>> pts;
                bool closed = false;
                if (shape == "line") {
                    if (!args.contains("points") || !args["points"].is_array() ||
                        args["points"].size() < 2)
                        return json{{"error", "draw line: need points >= 2"}};
                    for (const auto& p : args["points"]) {
                        if (!p.is_array() || p.size() < 2)
                            return json{{"error", "draw: bad point"}};
                        pts.push_back({px(p[0].get<float>(), true),
                                       px(p[1].get<float>(), false)});
                    }
                } else if (shape == "rect") {
                    if (!args.contains("rect") || !args["rect"].is_array() ||
                        args["rect"].size() < 4)
                        return json{{"error", "draw rect: need rect [x,y,w,h]"}};
                    float x = px(args["rect"][0].get<float>(), true);
                    float y = px(args["rect"][1].get<float>(), false);
                    float w = px(args["rect"][2].get<float>(), true);
                    float h = px(args["rect"][3].get<float>(), false);
                    pts = {{x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}};
                    closed = true;
                } else if (shape == "ellipse" || shape == "circle") {
                    // 别名: x/y→cx/cy, radius→r (AI/脚本常用直觉参数名)
                    float cx = px(args.value("cx", args.value("x", 0.f)), true);
                    float cy = px(args.value("cy", args.value("y", 0.f)), false);
                    float rx, ry;
                    if (shape == "circle") {
                        rx = ry = px(args.value("r", args.value("radius", 0.f)),
                                     true);
                    } else {
                        rx = px(args.value("rx", 0.f), true);
                        ry = px(args.value("ry", 0.f), false);
                    }
                    if (rx <= 0 || ry <= 0)
                        return json{{"error",
                                     "draw " + shape + ": need cx,cy,r/rx,ry>0"}};
                    int segs = std::clamp((int)std::max(rx, ry), 16, 256);
                    for (int i = 0; i < segs; i++) {
                        float a = (float)i / segs * 6.28318530718f;
                        pts.push_back({cx + rx * std::cos(a),
                                       cy + ry * std::sin(a)});
                    }
                    closed = true;
                } else if (shape == "polygon" || shape == "polyline") {
                    if (!args.contains("points") || !args["points"].is_array() ||
                        args["points"].size() < 2)
                        return json{{"error",
                                     "draw " + shape + ": need points >= 2"}};
                    for (const auto& p : args["points"]) {
                        if (!p.is_array() || p.size() < 2)
                            return json{{"error", "draw: bad point"}};
                        pts.push_back({px(p[0].get<float>(), true),
                                       px(p[1].get<float>(), false)});
                    }
                    closed = (shape == "polygon");
                } else {
                    return json{
                        {"error",
                         "draw: shape must be line|rect|ellipse|circle|polygon|"
                         "polyline"}};
                }
                int layerIdx = args.value("layer", -1);
                float bbox[4] = {0, 0, 0, 0};
                int target = -1;
                if (filled && pts.size() >= 3) {
                    // 填充: CPU光栅化; 缺省目标=底图(画布填充语义)
                    editor::Layer* el = nullptr;
                    if (layerIdx >= 0) {
                        std::string err;
                        el = resolveLayerMT(ctx, layerIdx, "draw", false, err);
                        if (!el) return json{{"error", err}};
                    } else {
                        el = ctx.layers[0].get();
                    }
                    if (!el || el->w <= 0)
                        return json{{"error", "draw: bad layer"}};
                    size_t n = editor::fillPolygonProg(
                        el, pts, color, opacity,
                        ctx.selection.hasSelection() ? &ctx.selection : nullptr,
                        ctx.channelMask(), bbox);
                    if (n == 0) return json{{"error", "draw: empty shape"}};
                    el->texDirty = true;
                    el->markChangeRect((int)bbox[0], (int)bbox[1], (int)bbox[2],
                                       (int)bbox[3]);
                    ctx.markDirty();
                    editor::pushHistorySnapshot();
                    target = layerIndexOfMT(ctx, el);
                } else {
                    // 描边: GPU画笔沿轮廓
                    if (closed && pts.size() >= 3) pts.push_back(pts.front());
                    editor::ProgStrokeParams p;
                    p.size = width;
                    p.hardness = hardness;
                    p.opacity = opacity;
                    p.shape = 0;
                    memcpy(p.color, color, 4);
                    target = editor::editorPaintStrokeProg(pts, p, layerIdx, bbox);
                }
                if (target < 0)
                    return json{{"error", "draw: failed (bad layer / empty)"}};
                json res;
                res["ok"] = true;
                res["shape"] = shape;
                res["filled"] = filled;
                bboxResponseMT(res, bbox, target, ctx);
                return res;
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- fill ----
static bool rpcEditor_fill(const char* op, const json& args, json& out) {
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "fill: editor not active"}};
                auto& ctx = editor::editorCtx();
                if (ctx.canvasW <= 0)
                    return json{{"error", "fill: canvas not ready"}};
                float fx = args.value("x", -1.f), fy = args.value("y", -1.f);
                if (args.value("norm", false)) {
                    fx *= (float)ctx.canvasW;
                    fy *= (float)ctx.canvasH;
                }
                int ix = (int)fx, iy = (int)fy;
                if (ix < 0 || iy < 0 || ix >= ctx.canvasW || iy >= ctx.canvasH)
                    return json{{"error", "fill: x/y out of canvas"}};
                uint8_t color[4];
                memcpy(color, ctx.brush.color, 4);
                if (args.contains("color") &&
                    !parseColor(args["color"], color))
                    return json{{"error", "fill: invalid color"}};
                float tol = args.value("tolerance", ctx.fillParams.tolerance);
                bool contig = args.value("contiguous", ctx.fillParams.contiguous);
                editor::Layer* el = nullptr;
                int layerIdx = args.value("layer", -1);
                if (layerIdx >= 0) {
                    std::string err;
                    el = resolveLayerMT(ctx, layerIdx, "fill", false, err);
                    if (!el) return json{{"error", err}};
                } else {
                    el = ctx.layers[0].get();   // 油漆桶默认底图语义
                }
                if (!el || el->w <= 0)
                    return json{{"error", "fill: bad layer"}};
                editor::floodFill(el, ix, iy, color, tol, contig,
                                  ctx.selection.hasSelection() ? &ctx.selection
                                                               : nullptr,
                                  ctx.channelMask());
                el->texDirty = true;
                el->markFullChange();
                ctx.markDirty();
                editor::pushHistorySnapshot();
                json res;
                res["ok"] = true;
                bboxResponseMT(res, bboxFullMT(ctx), layerIndexOfMT(ctx, el), ctx);
                return res;
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- gradient ----
static bool rpcEditor_gradient(const char* op, const json& args, json& out) {
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "gradient: editor not active"}};
                auto& ctx = editor::editorCtx();
                if (ctx.canvasW <= 0)
                    return json{{"error", "gradient: canvas not ready"}};
                float cw = (float)ctx.canvasW, ch = (float)ctx.canvasH;
                bool norm = args.value("norm", false);
                float x0 = args.value("x0", 0.f), y0 = args.value("y0", 0.f);
                float x1 = args.value("x1", norm ? 1.f : cw);
                float y1 = args.value("y1", 0.f);
                if (norm) { x0 *= cw; y0 *= ch; x1 *= cw; y1 *= ch; }
                uint8_t c1[4], c2[4];
                memcpy(c1, ctx.gradient.c1, 4);
                memcpy(c2, ctx.gradient.c2, 4);
                if (args.contains("c1") && !parseColor(args["c1"], c1))
                    return json{{"error", "gradient: invalid c1"}};
                if (args.contains("c2") && !parseColor(args["c2"], c2))
                    return json{{"error", "gradient: invalid c2"}};
                int type = args.value("type", ctx.gradient.type);
                editor::Layer* el = nullptr;
                int layerIdx = args.value("layer", -1);
                if (layerIdx >= 0) {
                    std::string err;
                    el = resolveLayerMT(ctx, layerIdx, "gradient", false, err);
                    if (!el) return json{{"error", err}};
                } else {
                    el = ctx.layers[0].get();
                }
                if (!el || el->w <= 0)
                    return json{{"error", "gradient: bad layer"}};
                editor::drawGradient(el, x0, y0, x1, y1, c1, c2, type,
                                     ctx.selection.hasSelection() ? &ctx.selection
                                                                  : nullptr,
                                     ctx.channelMask());
                el->texDirty = true;
                el->markFullChange();
                ctx.markDirty();
                editor::pushHistorySnapshot();
                json res;
                res["ok"] = true;
                bboxResponseMT(res, bboxFullMT(ctx), layerIndexOfMT(ctx, el), ctx);
                return res;
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- text ----
static bool rpcEditor_text(const char* op, const json& args, json& out) {
        std::string text = args.value("text", "");
        if (text.empty()) { out["error"] = "text: missing 'text'"; return true; }
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "text: editor not active"}};
                auto& ctx = editor::editorCtx();
                if (ctx.canvasW <= 0)
                    return json{{"error", "text: canvas not ready"}};
                float x = args.value("x", 20.f), y = args.value("y", 20.f);
                if (args.value("norm", false)) {
                    x *= (float)ctx.canvasW;
                    y *= (float)ctx.canvasH;
                }
                float size = args.value("size", ctx.textParams.fontSize);
                std::string font = args.value("font", ctx.textParams.fontFamily);
                uint8_t color[4];
                memcpy(color, ctx.brush.color, 4);
                if (args.contains("color") && !parseColor(args["color"], color))
                    return json{{"error", "text: invalid color"}};
                editor::Layer* el = nullptr;
                int layerIdx = args.value("layer", -1);
                if (layerIdx >= 0) {
                    std::string err;
                    el = resolveLayerMT(ctx, layerIdx, "text", false, err);
                    if (!el) return json{{"error", err}};
                } else {
                    el = ctx.addLayer(_("文字"));
                }
                if (!el || el->w <= 0)
                    return json{{"error", "text: bad layer"}};
                if (el->isTextLayer) {
                    // (#15007) 文本层走 textItems 路径(数据源+烘焙), 与 UI 文本
                    // 工具 newTextItem 同构 — GPU 直写会随后被 texDirty 的空 CPU
                    // 像素(未编辑项不烘焙)覆盖; 新建项 originHash=0=视为已编辑
                    fccedit::TextItem it;
                    it.fontSizePx = std::clamp(size, 1.f, 2000.f);
                    it.fontFamily = font;
                    for (const auto& f : g_fontFamilies)
                        if (f.name == font) { it.fontPath = f.filePath; break; }
                    memcpy(it.color, color, 4);
                    it.text = text;
                    float wpx = std::max(it.fontSizePx * 3.f,
                                         (float)text.size() * it.fontSizePx * 0.7f);
                    it.x = x / (float)ctx.canvasW;
                    it.y = y / (float)ctx.canvasH;
                    it.w = wpx / (float)ctx.canvasW;
                    it.h = (it.fontSizePx * 1.25f) / (float)ctx.canvasH;
                    el->textItems.push_back(std::move(it));
                    editor::editorTextRebakeLayer(el);
                } else {
                    editor::renderTextToLayer(
                        el, x, y, text, size, font, color,
                        ctx.selection.hasSelection() ? &ctx.selection : nullptr,
                        ctx.channelMask());
                }
                el->texDirty = true;
                el->markFullChange();
                ctx.markDirty();
                // (#15007) 主动失效合成场景+唤醒帧泵: 静止帧(#2678)在
                // sceneDirtyValid=false时直接return零重画, 不补则新像素/
                // 烘焙已入GPU纹理但compositeTex保持旧内容→屏上不更新
                ctx.markSceneDirtyFull();
                g_viewer.needsUpdate = true;
                editor::pushHistorySnapshot();
                json res;
                res["ok"] = true;
                bboxResponseMT(res, bboxFullMT(ctx), layerIndexOfMT(ctx, el), ctx);
                return res;
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- select ----
static bool rpcEditor_select(const char* op, const json& args, json& out) {
        std::string mode = args.value("mode", "");
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "select: editor not active"}};
                auto& ctx = editor::editorCtx();
                if (ctx.canvasW <= 0)
                    return json{{"error", "select: canvas not ready"}};
                float cw = (float)ctx.canvasW, ch = (float)ctx.canvasH;
                bool norm = args.value("norm", false);
                if (mode == "all") {
                    ctx.selection.selectAll(ctx.canvasW, ctx.canvasH);
                } else if (mode == "none") {
                    ctx.selection.clear();
                } else if (mode == "invert") {
                    if (ctx.selection.isEmpty)
                        ctx.selection.selectAll(ctx.canvasW, ctx.canvasH);
                    else
                        editor::invertSelection(ctx.selection);
                } else if (mode == "rect") {
                    if (!args.contains("rect") || !args["rect"].is_array() ||
                        args["rect"].size() < 4)
                        return json{{"error", "select rect: need [x,y,w,h]"}};
                    float x = args["rect"][0].get<float>();
                    float y = args["rect"][1].get<float>();
                    float w = args["rect"][2].get<float>();
                    float h = args["rect"][3].get<float>();
                    if (norm) { x *= cw; y *= ch; w *= cw; h *= ch; }
                    editor::selectRect(ctx.selection, ctx.canvasW, ctx.canvasH,
                                       x, y, x + w, y + h, ctx.selectionFeather);
                } else if (mode == "ellipse") {
                    float cx = args.value("cx", 0.f), cy = args.value("cy", 0.f);
                    float rx = args.value("rx", 0.f), ry = args.value("ry", 0.f);
                    if (norm) { cx *= cw; cy *= ch; rx *= cw; ry *= ch; }
                    if (rx <= 0 || ry <= 0)
                        return json{{"error", "select ellipse: rx/ry>0"}};
                    editor::selectEllipse(ctx.selection, ctx.canvasW, ctx.canvasH,
                                          cx, cy, rx, ry, ctx.selectionFeather);
                } else if (mode == "lasso") {
                    if (!args.contains("points") || !args["points"].is_array() ||
                        args["points"].size() < 3)
                        return json{{"error", "select lasso: need points>=3"}};
                    std::vector<float> flat;
                    for (const auto& p : args["points"]) {
                        if (!p.is_array() || p.size() < 2)
                            return json{{"error", "select lasso: bad point"}};
                        float x = p[0].get<float>(), y = p[1].get<float>();
                        if (norm) { x *= cw; y *= ch; }
                        flat.push_back(x);
                        flat.push_back(y);
                    }
                    editor::selectLasso(ctx.selection, ctx.canvasW, ctx.canvasH,
                                        flat, ctx.selectionFeather);
                } else if (mode == "magic") {
                    float fx = args.value("x", -1.f), fy = args.value("y", -1.f);
                    if (norm) { fx *= cw; fy *= ch; }
                    int ix = (int)fx, iy = (int)fy;
                    if (ix < 0 || iy < 0 || ix >= ctx.canvasW ||
                        iy >= ctx.canvasH)
                        return json{{"error", "select magic: x/y in canvas"}};
                    editor::selectMagicWandComposite(
                        ctx.selection, ctx.layers, ctx.canvasW, ctx.canvasH, ix,
                        iy, args.value("tolerance", ctx.magicWand.tolerance),
                        args.value("contiguous", ctx.magicWand.contiguous),
                        args.value("feather", ctx.selectionFeather));
                } else {
                    return json{{"error",
                                 "select: mode must be "
                                 "rect|ellipse|lasso|magic|all|none|invert"}};
                }
                json res;
                res["ok"] = true;
                res["has"] = ctx.selection.hasSelection();
                if (ctx.selection.hasSelection()) {
                    int minX = 1 << 30, minY = 1 << 30, maxX = -1, maxY = -1;
                    for (int y = 0; y < ctx.selection.h; y++)
                        for (int x = 0; x < ctx.selection.w; x++)
                            if (ctx.selection
                                    .mask[(size_t)y * ctx.selection.w + x] > 0) {
                                minX = std::min(minX, x);
                                minY = std::min(minY, y);
                                maxX = std::max(maxX, x);
                                maxY = std::max(maxY, y);
                            }
                    if (maxX >= minX) {
                        res["rect"] = {minX, minY, maxX, maxY};
                        float sx0, sy0, sx1, sy1;
                        ctx.canvasToScreen((float)minX, (float)minY, sx0, sy0);
                        ctx.canvasToScreen((float)maxX, (float)maxY, sx1, sy1);
                        res["screen_rect"] = {std::min(sx0, sx1),
                                              std::min(sy0, sy1),
                                              std::abs(sx1 - sx0),
                                              std::abs(sy1 - sy0)};
                    }
                }
                editor::pushHistorySnapshot();
                return res;
            },
            json());
        if (r.is_null()) { out["error"] = "select: main thread busy"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- copy/cut/paste: 选区像素剪贴板(内部+系统, 跨fcc进程) ----
static bool rpcEditor_copy_cut(const char* op, const json& args, json& out) {
        bool isCut = (op[0] == 'c' && op[1] == 'u' && op[2] == 't');
        json r = mainThreadSync<json>(
            [isCut] {
                if (!editor::isEditorActive())
                    return json{{"error", std::string(isCut ? "cut" : "copy") +
                                             ": editor not active"}};
                // 多图层语义(需求#2734-9/10): 作用于选中的所有像素图层, 无需选区
                bool ok = isCut ? editor::editorCutSelection()
                                : editor::editorCopySelection();
                if (!ok)
                    return json{{"error", std::string(isCut ? "cut" : "copy") +
                                             ": no selected pixel layers or copy failed"}};
                return json{{"ok", true}, {"has_clip", true}};
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        out["ok"] = true;
        return true;
}

static bool rpcEditor_paste(const char* op, const json& args, json& out) {
        // 直接合成到选中的未锁定像素图层(需求#2734-10), 无需选区
        json r = mainThreadSync<json>(
            [] {
                if (!editor::isEditorActive())
                    return json{{"error", "paste: editor not active"}};
                auto& ctx = editor::editorCtx();
                // editorPasteSelection: 系统剪贴板较新则先导入(跨进程)
                if (!editor::editorPasteSelection())
                    return json{{"error", "paste: clipboard empty or no unlocked pixel layer"}};
                // 粘贴作用于选中的未锁定像素图层(可能多层), 报告活动层
                const auto* l = ctx.activeLayer();
                if (!l)
                    return json{{"ok", true}};
                return json{{"ok", true},
                            {"layer", l->name},
                            {"w", l->w},
                            {"h", l->h},
                            {"offsetX", (int)l->offsetX},
                            {"offsetY", (int)l->offsetY}};
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- layer.* ----
static bool rpcEditor_prefix_layer(const char* op, const json& args, json& out) {
        std::string lop = op + 6;
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", std::string(op) + ": editor not active"}};
                auto& ctx = editor::editorCtx();
                if (lop == "list") {
                    json arr = json::array();
                    for (size_t i = 0; i < ctx.layers.size(); i++)
                        arr.push_back(layerToJson((int)i, *ctx.layers[i]));
                    return json{{"ok", true},
                                {"layers", std::move(arr)},
                                {"active", ctx.activeLayerIdx},
                                {"count", (int)ctx.layers.size()}};
                }
                // (#2920) layer.dump: 线框/矢量图层数据取证 — 每条曲线锚点(归一化
                // 平铺[x0,y0,...])+附属标志+矢量样式摘要(AI判读/对账调试; 只读)
                if (lop == "dump") {
                    int want = -1;
                    if (args.contains("idx") && args["idx"].is_number())
                        want = args["idx"].get<int>();
                    json arr = json::array();
                    for (size_t i = 0; i < ctx.layers.size(); i++) {
                        if (want >= 0 && (int)i != want) continue;
                        const editor::Layer* l = ctx.layers[i].get();
                        if (!l) continue;
                        json lj{{"idx", (int)i},
                                {"name", l->name},
                                {"isCurve", l->isCurveLayer},
                                {"isVector", l->isVectorLayer}};
                        if (l->isCurveLayer) {
                            json cvs = json::array();
                            for (size_t ci = 0; ci < l->curveAnchors.size(); ci++) {
                                json anch = json::array();
                                for (const auto& a : l->curveAnchors[ci])
                                    anch.push_back(a.x), anch.push_back(a.y);
                                json cj{{"n", (int)l->curveAnchors[ci].size()},
                                        {"anchors", std::move(anch)}};
                                if (ci < l->curveOpen.size())
                                    cj["open"] = (l->curveOpen[ci] != 0);
                                if (ci < l->curveIsRect.size())
                                    cj["isRect"] = l->curveIsRect[ci];
                                if (ci < l->curveInverted.size())
                                    cj["inverted"] = l->curveInverted[ci];
                                if (ci < l->curveStyles.size()) {
                                    const auto& st = l->curveStyles[ci];
                                    char hex[16];
                                    snprintf(hex, sizeof hex, "%02X%02X%02X%02X",
                                             st.color[0], st.color[1],
                                             st.color[2], st.color[3]);
                                    cj["style"] = json{{"size", st.size},
                                                       {"opacity", st.opacity},
                                                       {"hardness", st.hardness},
                                                       {"shape", st.shape},
                                                       {"color", std::string(hex)},
                                                       {"brushBound", st.brushBound},
                                                       {"gradFill", st.gradFill}};
                                }
                                cvs.push_back(std::move(cj));
                            }
                            lj["curves"] = std::move(cvs);
                        }
                        arr.push_back(std::move(lj));
                    }
                    // (#2920) overlay曲线侧数据(对账调试: 尾部追加序+锚点数,
                    // 与层侧展开序对比可定位错位/双建层)
                    json ov = json::array();
                    for (const auto& c : g_overlay.currentCurves()) {
                        json oj{{"n", (int)c.anchors.size()},
                                {"open", c.open},
                                {"isRect", c.isRect},
                                {"inverted", c.inverted}};
                        json anch = json::array();
                        for (const auto& a : c.anchors)
                            anch.push_back(a.x), anch.push_back(a.y);
                        oj["anchors"] = std::move(anch);
                        ov.push_back(std::move(oj));
                    }
                    return json{{"ok", true},
                                {"layers", std::move(arr)},
                                {"overlayCurves", std::move(ov)}};
                }
                if (lop == "add") {
                    std::string name = args.value("name", _("图层"));
                    bool mask = args.value("mask", false);
                    // (#14960) new_page=true ≡ UI 按住 Ctrl 新建: 在选中首页上方插入
                    // 一个新页面, 新层归宿该新页(页归属文档才生效)
                    // (#2974) new_frame=true ≡ UI 动画模式 Ctrl 新建: 新建帧图层组
                    // (新层归宿新帧, addLayerOnNewFrame)
                    bool newFrame = args.value("new_frame", false);
                    bool newPage = args.value("new_page", false);
                    editor::Layer* el = nullptr;
                    if (newFrame && ctx.animMode) el = ctx.addLayerOnNewFrame(name);
                    else if (newPage) el = ctx.addLayerOnNewPage(name);
                    else el = ctx.addLayer(name);
                    if (!el) return json{{"error", "layer.add failed"}};
                    if (mask) {
                        el->isMaskLayer = true;
                        el->initEraseMask();
                    }
                    ctx.markDirty();
                    editor::pushHistorySnapshot();
                    return json{{"ok", true},
                                {"layer", layerIndexOfMT(ctx, el)}};
                }
                // (#2749) 多选图层: indices=[] 设定多选集(含线框/蒙版层即可限定调色范围)
                if (lop == "select") {
                    ctx.multiSelectIndices.clear();
                    if (args.contains("indices") && args["indices"].is_array()) {
                        for (auto& v : args["indices"]) {
                            int i = v.get<int>();
                            if (i >= 0 && i < (int)ctx.layers.size()) ctx.multiSelectIndices.insert(i);
                        }
                    }
                    ctx.sanitizeSelection();
                    g_viewer.needsUpdate = true;
                    return json{{"ok", true}, {"selected", (int)ctx.multiSelectIndices.size()},
                                {"active", ctx.activeLayerIdx}};
                }
                // (#2757/#13502,#13505) 批量可见性(与图层面板右键菜单同一入口):
                // hide_others=隐藏未选中图层(已选中层可见性不动), show_all=全部设为可见
                if (lop == "hide_others" || lop == "show_all") {
                    bool changed = (lop == "hide_others")
                        ? editor::editorHideOtherLayers() : editor::editorShowAllLayers();
                    json vis = json::array();
                    for (auto& l : ctx.layers) vis.push_back(l && l->visible);
                    g_viewer.needsUpdate = true;
                    return json{{"ok", true}, {"changed", changed},
                                {"visible", std::move(vis)},
                                {"selected", (int)ctx.getSelectedIndices().size()},
                                {"count", (int)ctx.layers.size()}};
                }
                if (lop == "remove" || lop == "duplicate" || lop == "activate" ||
                    lop == "merge_down" || lop == "move" || lop == "merge_selected" ||
                    lop == "inherit") {
                    int idx = args.value("idx", -1);
                    int from = args.value("from", -1), to = args.value("to", -1);
                    if (lop == "duplicate" || lop == "activate" || lop == "merge_down" ||
                        lop == "inherit" ||
                        (lop == "remove" && args.contains("idx"))) {
                        // (#14072-3) remove不传idx=删除所有选中图层(与UI删除按钮同语义)
                        if (idx < 0 || idx >= (int)ctx.layers.size())
                            return json{{"error", "bad idx"}};
                    } else if (lop == "move") {
                        if (from < 0 || from >= (int)ctx.layers.size() || to < 0 ||
                            to >= (int)ctx.layers.size())
                            return json{{"error", "bad from/to"}};
                    }
                    if (lop == "remove") {
                        // (#2749) 锁定/被调色范围链接的图层拒绝删除: toast + RPC错误
                        std::vector<std::string> refLock, refLink;
                        int del = (idx >= 0) ? (ctx.deleteLayer(idx) ? 1 : 0)
                                             : ctx.deleteSelectedLayers(&refLock, &refLink);
                         if (del == 0) {
                             bool linked = (idx >= 0) ? ctx.layerLinkedByAdjust(idx)
                                                      : !refLink.empty();
                             char tmsg[256];
                             snprintf(tmsg, sizeof tmsg,
                                 linked ? _("已关联图层%s，无法删除") : _("该图层已锁定，无法删除"),
                                 linked ? (!refLink.empty() ? refLink[0].c_str()
                                     : (idx >= 0 && idx < (int)ctx.layers.size() && ctx.layers[idx]
                                        ? ctx.layers[idx]->name.c_str() : "")) : "");
                             // (#2893) 图层名动态 → 稳定身份键按类屏蔽
                             g_viewer.showToast(tmsg, g_config.toastDuration,
                                 kToastColDefault, linked ? "已关联图层，无法删除"
                                                          : "该图层已锁定，无法删除");
                             return json{{"error", linked ? "linked_by_adjust" : "cannot_delete"}};
                         }
                         // (#14072-3) 部分被拒(锁定/调色范围链接): 已删的照常删,
                         // 被拒的按原因toast(#2745原则: 不静默无反应)
                         if (!refLock.empty()) {
                             g_viewer.showToast(_("该图层已锁定，无法删除"));
                         } else if (!refLink.empty()) {
                             char tmsg[256];
                             snprintf(tmsg, sizeof tmsg, _("已关联图层%s，无法删除"),
                                      refLink[0].c_str());
                             // (#2893) 图层名动态 → 稳定身份键
                             g_viewer.showToast(tmsg, g_config.toastDuration,
                                                kToastColDefault, "已关联图层，无法删除");
                         }
                        // (#14072-4风主令) 删除当帧清除线框渲染残留: overlay重建 +
                        // 场景全量重画 + 强制刷新(否则矢量图残留要等鼠标移动才消失)
                        editor::notifyLayersChanged();
                        ctx.markSceneDirtyFull();
                        g_viewer.needsUpdate = true;
                    } else if (lop == "duplicate") {
                        if (!ctx.duplicateLayer(idx))
                            return json{{"error", "duplicate failed"}};
                    } else if (lop == "activate") {
                        ctx.activeLayerIdx = idx;
                        ctx.multiSelectIndices.clear();
                        return json{{"ok", true}, {"layer", idx}};
                    } else if (lop == "inherit") {
                        // (#3052) 设置/清除图层继承(与UI继承下拉框同一语义):
                        // {idx, target_histId=上游层histId} — 0=清除(数据保留=塌实化);
                        // 设置=物化拷贝上游内容(保留自身归宿字段)+快照对初始化
                        uint32_t target = (uint32_t)args.value("target_histId", 0u);
                        if (target == 0) {
                            editor::Layer* cl = ctx.layers[idx].get();
                            if (cl && cl->inheritId) {
                                cl->inheritId = 0;
                                cl->inheritSrcSig = cl->inheritOwnSig = 0;
                                cl->inheritSrcLook = cl->inheritOwnLook = 0;
                                memset(cl->inheritSrcXf, 0, sizeof(cl->inheritSrcXf));
                                memset(cl->inheritOwnXf, 0, sizeof(cl->inheritOwnXf));
                                ctx.markDirty();
                                editor::pushHistorySnapshot();
                            }
                            return json{{"ok", true}, {"inheritId", 0u}};
                        }
                        if (!editor::editorLayerSetInherit(ctx, idx, target))
                            return json{{"error", "inherit: target not found"}};
                        ctx.markDirty();
                        editor::pushHistorySnapshot();
                        // (#3318) 物化拷贝改层锚点: 层=权威重建overlay(防每帧回写覆盖)
                        editor::editorSyncOverlayPublic();
                        return json{{"ok", true}, {"inheritId", target}};
                    } else if (lop == "merge_down") {
                        if (idx <= 0)
                            return json{{"error", "merge_down: idx>0"}};
                        ctx.mergeDown(idx);
                    } else if (lop == "merge_selected") {
                        // (#2755/#13496) 「合并图层」: 同类合并选中的图层(UI与RPC同一语义)
                        // (#2944 规则5) 跨页选中集拒绝(区分错误码供自动化断言)
                        if (ctx.pageMode()) {
                            int p0 = -1;
                            bool cross = false;
                            for (int i : ctx.getSelectedIndices()) {
                                editor::Layer* ml =
                                    (i >= 0 && i < (int)ctx.layers.size())
                                        ? ctx.layers[i].get() : nullptr;
                                if (!ml) continue;
                                int p = ml->page >= 0 ? ml->page : ctx.pdfEditPage;
                                if (p0 < 0) p0 = p;
                                else if (p != p0) { cross = true; break; }
                            }
                            if (cross)
                                return json{{"error", "cross_page_merge"}};
                        }
                        if (!ctx.mergeSelectedLayers())
                            return json{{"error", "nothing to merge"}};
                    } else {
                        // (#2944 规则2) cross_page=true ≡ UI按住Ctrl拖拽: 真跨页
                        // 重组(归宿=目标图层页, 不产生新页)
                        ctx.moveLayer(from, to, args.value("cross_page", false));
                    }
                    ctx.markDirty();
                    editor::pushHistorySnapshot();
                    return json{{"ok", true},
                                {"count", (int)ctx.layers.size()},
                                {"active", ctx.activeLayerIdx}};
                }
                if (lop == "set") {
                    int idx = args.value("idx", -1);
                    if (idx < 0 || idx >= (int)ctx.layers.size())
                        return json{{"error", "bad idx"}};
                    editor::Layer* l = ctx.layers[idx].get();
                    if (!l) return json{{"error", "bad idx"}};
                    // (#2759/#13506) 可见性变化须重建overlay(隐藏线框的曲线立即消失),
                    // 与面板眼睛点击同语义(见editor_ui.cpp syncOverlayFromCurveLayers)
                    bool visToggled = false;
                    if (args.contains("visible")) {
                        bool nv = args["visible"].get<bool>();
                        visToggled = (nv != l->visible);
                        l->visible = nv;
                    }
                    if (args.contains("opacity"))
                        l->opacity =
                            std::clamp(args["opacity"].get<float>(), 0.f, 1.f);
                    if (args.contains("blendMode"))
                        l->blendMode = std::clamp(args["blendMode"].get<int>(), 0,
                                                  (int)editor::BlendCount - 1);
                    if (args.contains("name"))
                        // (#2755/#13499) 改名去重: 文档内禁止同名图层
                        l->name = ctx.ensureUniqueName(args["name"].get<std::string>(), idx);
                    if (args.contains("offsetX"))
                        l->offsetX = args["offsetX"].get<float>();
                    if (args.contains("offsetY"))
                        l->offsetY = args["offsetY"].get<float>();
                    // (#3046) offset偏移(fcc_offX/Y持久化): 支持单值/delta模式 —
                    // {"fccOffX":N}绝对设定; {"fccOffDX":D}相对平移(组=逐层累积)
                    if (args.contains("fccOffX"))
                        l->fccOffX = args["fccOffX"].get<float>();
                    if (args.contains("fccOffY"))
                        l->fccOffY = args["fccOffY"].get<float>();
                    if (args.contains("fccOffDX"))
                        l->fccOffX += args["fccOffDX"].get<float>();
                    if (args.contains("fccOffDY"))
                        l->fccOffY += args["fccOffDY"].get<float>();
                    if (args.contains("rotation"))
                        l->rotation = args["rotation"].get<float>();
                    if (args.contains("scaleX"))
                        l->scaleX = args["scaleX"].get<float>();
                    if (args.contains("scaleY"))
                        l->scaleY = args["scaleY"].get<float>();
                    if (args.contains("locked"))
                        l->locked = args["locked"].get<bool>();
                    if (args.contains("inverted"))
                        l->inverted = args["inverted"].get<bool>();
                    // (#3067 F5) SMIL参数集(帧级): 插值0-4/样条控制值/循环/叠加
                    // (帧组同值冗余口径=调用方按组逐层设置; 读写与layerToJson对齐)
                    if (args.contains("frameInterp"))
                        l->frameInterp =
                            std::clamp(args["frameInterp"].get<int>(), 0, 4);
                    if (args.contains("frameSpline") && args["frameSpline"].is_array() &&
                        args["frameSpline"].size() == 4)
                        for (int i = 0; i < 4; ++i)
                            l->frameSpline[i] =
                                std::clamp(args["frameSpline"][i].get<float>(), 0.f, 1.f);
                    if (args.contains("frameRepeat"))
                        l->frameRepeat = std::max(-1, args["frameRepeat"].get<int>());
                    if (args.contains("frameAdditive"))
                        l->frameAdditive = args["frameAdditive"].get<int>() ? 1 : 0;
                    // (#3318) 动画帧归宿(E2E/自动化): isAnimationFrame=渲染参与开关,
                    // frame=帧组号(-1=公共背景) — 与UI右键"标记动画帧"同语义
                    if (args.contains("isAnimationFrame")) {
                        l->isAnimationFrame = args["isAnimationFrame"].get<bool>() ? 1 : 0;
                        if (l->isAnimationFrame && l->frame < 0)
                            l->frame = (ctx.animFrameCur >= 0 ? ctx.animFrameCur : 0);
                        ctx.renumberFrames();   // 幂等自愈
                    }
                    if (args.contains("frame")) {
                        l->frame = args["frame"].get<int>();
                        if (l->frame >= 0 && !l->isAnimationFrame)
                            l->isAnimationFrame = 1;
                        ctx.renumberFrames();
                    }
                    l->texDirty = true;
                    ctx.markDirty();
                    if (visToggled && l->isCurveLayer)
                        editor::notifyLayersChanged(); // (#2759) 线框层visible变化→overlay/蒙版/选区重建
                    // (#2952 D3) 页归属层可见性 → 背景删除集重同步(真图层语义)
                    if (visToggled && l->page >= 0)
                        editor::editorPageBgResync(l->page);
                    return json{{"ok", true},
                                {"layer", layerToJson(idx, *l)}};
                }
                if (lop == "merge_visible") {
                    ctx.mergeVisible();
                    ctx.markDirty();
                    editor::pushHistorySnapshot();
                    return json{{"ok", true}, {"count", (int)ctx.layers.size()}};
                }
                return json{{"error", std::string("editor: unknown op '") + op +
                                          "'"}};
            },
            json());
        if (r.is_null()) { out["error"] = std::string(op) + ": main busy"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- adjust: 调光调色参数(GPU实时生效 + 持久化) ----
static bool rpcEditor_adjust(const char* op, const json& args, json& out) {
        json r = mainThreadSync<json>(
            [&args] {
                if (!editor::isEditorActive())
                    return json{{"error", "adjust: editor not active"}};
                auto& ctx = editor::editorCtx();
                // 参数真源=图层数据(需求#2746): 以首个选中未锁定像素层的adjust为基准
                auto targets = ctx.collectPaintTargets();
                editor::EditorAdjustData a = (!targets.empty()) ? targets[0]->adjust : ctx.adjustData;
                int set = 0;
                auto f = [&](const char* key, float& dst) {
                    if (args.contains(key) && args[key].is_number()) {
                        dst = args[key].get<float>();
                        set++;
                    }
                };
                f("exposure", a.hdr_exposure);
                f("highlight", a.hdr_highlight);
                f("shadow", a.hdr_shadow);
                f("brightness", a.bc_brightness);
                f("contrast", a.bc_contrast);
                f("hue", a.hsl_hue);
                f("saturation", a.hsl_saturation);
                f("lightness", a.hsl_lightness);
                f("levels_black", a.levels_black);
                f("levels_white", a.levels_white);
                f("levels_gamma", a.levels_gamma);
                f("temperature", a.cb_temp);
                f("tint", a.cb_tint);
                f("blur", a.blur_radius);
                f("sharpen", a.sharpen_amount);
                f("noise", a.noise_amount);
                f("vignette", a.vignette_amount);
                f("vignette_size", a.vignette_size);
                f("film", a.film_amount);
                f("vintage", a.vintage_amount);
                f("scratch_seed", a.scratch_seed);
                f("beauty_smooth", a.beauty_smooth);
                f("beauty_whiten", a.beauty_whiten);
                f("beauty_redden", a.beauty_redden);
                f("beauty_sharpen", a.beauty_sharpen);
                f("beauty_eye_brighten", a.beauty_eye_brighten);
                if (args.value("reset", false)) {
                    a.reset();
                    set = -1;
                }
                a.hasData = !a.isDefault();
                // 需求#2734-6/#2746: 参数写入选中的所有未锁定像素图层(图层数据=真源)
                for (auto* tl : targets) {
                    tl->adjust = a;
                    tl->adjust.hasData = !a.isDefault();
                }
                ctx.syncAdjustMaskLinks(targets);   // (#2749) 选中线框/蒙版=限定修改范围(与面板同语义)
                ctx.adjustData = a;   // UI镜像同步(避免bake后陈旧)
                if (set != 0) {
                    ctx.compositeDirty = true;
                    ctx.markDirty();   // 参数变更(未烘焙)=未保存修改(需求#2746)
                    g_viewer.needsUpdate = true;
                    if (!targets.empty()) editor::pushHistorySnapshot();
                }
                return json{{"ok", true}, {"set", set}, {"hasData", a.hasData}};
            },
            json());
        if (r.is_null()) { out["error"] = "adjust: main thread busy"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- filter ----
static bool rpcEditor_filter(const char* op, const json& args, json& out) {
        std::string name = args.value("name", "");
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "filter: editor not active"}};
                auto& ctx = editor::editorCtx();
                if (ctx.canvasW <= 0)
                    return json{{"error", "filter: canvas not ready"}};
                int layerIdx = args.value("layer", -2);   // -2=激活层
                int idx = (layerIdx == -2) ? ctx.activeLayerIdx : layerIdx;
                if (idx < 0 || idx >= (int)ctx.layers.size())
                    return json{{"error", "filter: bad layer"}};
                editor::Layer* l = ctx.layers[idx].get();
                if (!l) return json{{"error", "filter: bad layer"}};
                const editor::Selection* sel =
                    ctx.selection.hasSelection() ? &ctx.selection : nullptr;
                if (name == "blur") {
                    if (l->isMaskLayer)
                        return json{{"error", "filter: mask layer unsupported"}};
                    editor::gaussianBlur(l, args.value("radius", 3.f), sel);
                } else if (name == "motion_blur") {
                    editor::motionBlur(l, args.value("radius", 8.f),
                                       args.value("angle", 0.f), sel);
                } else if (name == "sharpen") {
                    editor::sharpen(l, args.value("amount", 0.5f), sel);
                } else if (name == "emboss") {
                    editor::emboss(l, sel);
                } else if (name == "edge_detect") {
                    editor::edgeDetect(l, sel);
                } else if (name == "invert") {
                    editor::invertColors(l, sel);
                } else if (name == "grayscale") {
                    editor::toGrayscale(l, sel);
                } else if (name == "sepia") {
                    editor::sepia(l, sel);
                } else if (name == "noise") {
                    editor::addNoise(l, args.value("amount", 20.f), sel);
                } else if (name == "vignette") {
                    editor::vignette(l, args.value("amount", 0.5f),
                                     args.value("size", 1.f), sel);
                } else {
                    return json{{"error",
                                 "filter: name must be blur|motion_blur|sharpen|"
                                 "emboss|edge_detect|invert|grayscale|sepia|"
                                 "noise|vignette"}};
                }
                l->texDirty = true;
                l->markFullChange();
                ctx.markDirty();
                editor::pushHistorySnapshot();
                json res;
                res["ok"] = true;
                bboxResponseMT(res, bboxFullMT(ctx), idx, ctx);
                return res;
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- vector_set: 矢量图线框调试op(#2820测试定位) ----
    // 模式1 {curves:[{points:[[nx,ny]..](0-1归一化), rect?:bool, open?:bool},..]}
    //        直接构造线框图层(新建isCurveLayer层+锚点+样式)。
    // 模式2 {layer?:int=首个线框层, vector?:bool=true, width?:float,
    //        line?:[r,g,b,a], gradFill?, gc1?, gc2?, gx1/gy1/gx2/gy2?,
    //        gradMode?:int(0线性/1径向/2角度, #2858)} 批量改矢量标记与样式。
    // 用于debug-server自动化验证矢量渲染(线宽0无描边等)。
static bool rpcEditor_vector_set(const char* op, const json& args, json& out) {
        json r = mainThreadSync<json>(
            [&] {
                auto& ctx = editor::editorCtx();
                if (!editor::isEditorActive())
                    return json{{"error", "vector_set: editor not active"}};
                editor::Layer* l = nullptr;
                int li = -1;
                if (args.contains("curves")) {
                    auto cl = ctx.addLayer("vector_probe");
                    if (!cl) return json{{"error", "addLayer failed"}};
                    cl->isCurveLayer = true;
                    cl->isVectorLayer = args.value("vector", true);   // (#2830) 缺省=矢量(vector_set语义)
                    cl->visible = true;
                    for (auto& c : args["curves"]) {
                        std::vector<editor::Layer::CurvePt> pts;
                        for (auto& p : c["points"])
                            pts.push_back({p[0].get<float>(),
                                           p[1].get<float>()});
                        cl->curveAnchors.push_back(std::move(pts));
                        cl->curveIsRect.push_back(c.value("rect", false));
                        cl->curveOpen.push_back(c.value("open", false) ? 1 : 0);
                        cl->curveStyles.push_back(editor::Layer::VectorStyle{});
                    }
                    l = cl;
                    for (size_t i = 0; i < ctx.layers.size(); i++)
                        if (ctx.layers[i].get() == l) { li = (int)i; break; }
                } else {
                    li = args.value("layer", -1);
                    if (li < 0) {
                        for (size_t i = 0; i < ctx.layers.size(); i++)
                            if (ctx.layers[i] && ctx.layers[i]->isCurveLayer) {
                                li = (int)i;
                                break;
                            }
                    }
                    if (li < 0 || li >= (int)ctx.layers.size() ||
                        !ctx.layers[li] || !ctx.layers[li]->isCurveLayer)
                        return json{{"error", "vector_set: no curve layer"}};
                    l = ctx.layers[li].get();
                    // (#2830) 双向自动改名(与UI切换按钮同语义, 仅标准名, #14083 i18n);
                    // vector参数缺省=保持现状(纯样式调用不得翻转矢量状态)
                    bool wasVec = l->isVectorLayer;
                    auto vecIt = args.find("vector");
                    bool toVec = vecIt != args.end()
                                     ? vecIt->get<bool>()
                                     : wasVec;
                    if (toVec != wasVec) {
                        if (toVec) {
                            if (editor::isStdLayerName(_("线框"), l->name))
                                l->name = ctx.ensureUniqueName(
                                    editor::layerPagePrefix(l->page) +
                                    editor::nextVectorLayerName(ctx, true), li);   // (#2944 保留页前缀)
                        } else if (editor::isStdLayerName(_("矢量图"), l->name)) {
                            l->name = ctx.ensureUniqueName(
                                editor::layerPagePrefix(l->page) +
                                editor::nextVectorLayerName(ctx, false), li);   // (#2944 保留页前缀)
                        }
                    }
                    l->isVectorLayer = toVec;
                }
                // 样式数组与curveAnchors一一对应(对齐)
                l->curveStyles.resize(std::max<size_t>(l->curveStyles.size(),
                                                       l->curveAnchors.size()));
                // (#2830) 边线=画笔参数(size/hardness/opacity/color/shape)
                if (args.contains("size")) {
                    float wv = args["size"].get<float>();
                    for (auto& s : l->curveStyles) s.size = wv;
                }
                if (args.contains("hardness")) {
                    float wv = args["hardness"].get<float>();
                    for (auto& s : l->curveStyles) s.hardness = wv;
                }
                if (args.contains("opacity")) {
                    float wv = args["opacity"].get<float>();
                    for (auto& s : l->curveStyles) s.opacity = wv;
                }
                if (args.contains("shape")) {
                    int sh = args["shape"].get<int>();
                    for (auto& s : l->curveStyles) s.shape = sh;
                }
                if (args.contains("color")) {
                    auto& c = args["color"];
                    for (auto& s : l->curveStyles)
                        for (int k = 0; k < 4; k++)
                            s.color[k] = (uint8_t)c[(size_t)k].get<float>();
                }
                // (#2830) 渐变填充参数(非闭合曲线=双色渐变边线, 闭合=渐变填充;
                // 轴(gx1,gy1)→(gx2,gy2)画布归一化, 缺省全0=全宽X轴fallback)
                if (args.contains("gradFill")) {
                    bool gf = args["gradFill"].get<bool>();
                    for (auto& s : l->curveStyles) s.gradFill = gf;
                }
                if (args.contains("gc1")) {
                    auto& c = args["gc1"];
                    for (auto& s : l->curveStyles)
                        for (int k = 0; k < 4; k++)
                            s.gc1[k] = (uint8_t)c[(size_t)k].get<float>();
                }
                if (args.contains("gc2")) {
                    auto& c = args["gc2"];
                    for (auto& s : l->curveStyles)
                        for (int k = 0; k < 4; k++)
                            s.gc2[k] = (uint8_t)c[(size_t)k].get<float>();
                }
                if (args.contains("gx1")) {
                    float v = args["gx1"].get<float>();
                    for (auto& s : l->curveStyles) s.gx1 = v;
                }
                if (args.contains("gy1")) {
                    float v = args["gy1"].get<float>();
                    for (auto& s : l->curveStyles) s.gy1 = v;
                }
                if (args.contains("gx2")) {
                    float v = args["gx2"].get<float>();
                    for (auto& s : l->curveStyles) s.gx2 = v;
                }
                if (args.contains("gy2")) {
                    float v = args["gy2"].get<float>();
                    for (auto& s : l->curveStyles) s.gy2 = v;
                }
                if (args.contains("gradMode")) {
                    int gm = args["gradMode"].get<int>();
                    gm = gm < 0 ? 0 : (gm > 2 ? 2 : gm);   // (#2858) 0=线性 1=径向 2=角度
                    for (auto& s : l->curveStyles) s.gradMode = gm;
                }
                ctx.markDirty();
                ctx.markSceneDirtyFull();
                editor::pushHistorySnapshot();   // (#14072-6) 矢量参数/切换纳入undo
                json res;
                res["ok"] = true;
                res["layer"] = li;
                res["curves"] = (int)l->curveAnchors.size();
                res["styles"] = (int)l->curveStyles.size();
                return res;
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- vector_bake: (#3318) 矢量图层摆放烘焙为自身变换(E2E验证面板释放烘焙) ----
    // {layer} =烘焙该层+继承链下游摆放(超界层保留)。返回烘焙前后摆放+是否烘焙。
static bool rpcEditor_vector_bake(const char* op, const json& args, json& out) {
        int li = args.value("layer", -1);
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "vector_bake: editor not active"}};
                auto& ctx = editor::editorCtx();
                if (li < 0 || li >= (int)ctx.layers.size())
                    return json{{"error", "vector_bake: bad layer"}};
                editor::Layer* l = ctx.layers[li].get();
                if (!l || !l->isVectorLayer)
                    return json{{"error", "vector_bake: not vector layer"}};
                json before{{"offsetX", l->offsetX}, {"offsetY", l->offsetY},
                            {"fccOffX", l->fccOffX}, {"fccOffY", l->fccOffY},
                            {"rotation", l->rotation},
                            {"scaleX", l->scaleX}, {"scaleY", l->scaleY}};
                editor::editorVectorBakePlacementChainSync(li);   // (#3318) 烘焙+层=权威重建overlay(防回写覆盖烘焙锚点)
                json anchPre = json::array();
                if (!l->curveAnchors.empty())
                    for (const auto& pt : l->curveAnchors[0]) {
                        anchPre.push_back(pt.x);
                        anchPre.push_back(pt.y);
                    }
                editor::pushHistorySnapshot();
                json anchNow = json::array();
                if (!l->curveAnchors.empty())
                    for (const auto& pt : l->curveAnchors[0]) {
                        anchNow.push_back(pt.x);
                        anchNow.push_back(pt.y);
                    }
                json after{{"offsetX", l->offsetX}, {"offsetY", l->offsetY},
                           {"fccOffX", l->fccOffX}, {"fccOffY", l->fccOffY},
                           {"rotation", l->rotation},
                           {"scaleX", l->scaleX}, {"scaleY", l->scaleY}};
                return json{{"ok", true}, {"layer", li},
                            {"before", before}, {"after", after},
                            {"anchorsPrePush", std::move(anchPre)},
                            {"anchorsNow", std::move(anchNow)}};
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- anim_mode: (#3318) 切换fcc动画模式(与UI图层面板动画模式按钮同核心语义:
    // 帧⇔页归属镜像/无组工程自动建帧组; E2E自动化入口) ----
    // {on?:bool} 缺省=翻转。返回切换后animMode/帧数。
    static bool rpcEditor_anim_mode(const char* op, const json& args, json& out) {
        bool want = args.contains("on") ? args["on"].get<bool>() : false;
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "anim_mode: editor not active"}};
                auto& ctx = editor::editorCtx();
                const bool on = args.contains("on") ? want : !ctx.animMode;
                if (on == ctx.animMode) {
                    return json{{"ok", true}, {"animMode", ctx.animMode},
                                {"frames", ctx.animFrameCount()},
                                {"note", "no change"}};
                }
                ctx.animMode = on;
                if (on) {
                    if (!ctx.hasPageStructure()) {
                        // 无组工程开启动画: 普通图像层为分隔自动建帧组(#3178)
                        ctx.buildFramesFromPixelLayers();
                    } else {
                        // 页→帧改名: 组归属镜像(page=权威)
                        for (auto& l : ctx.layers)
                            if (l) l->frame = (l->page >= 0 ? l->page : -1);
                        ctx.renumberFrames();
                    }
                    if (ctx.animFrameCur < 0 && ctx.animFrameCount() > 0)
                        ctx.animFrameCur = 0;
                } else {
                    // 帧→页改名: 组归属镜像(frame=权威)
                    for (auto& l : ctx.layers)
                        if (l) l->page = (l->frame >= 0 ? l->frame : -1);
                }
                ctx.markDirty();
                return json{{"ok", true}, {"animMode", ctx.animMode},
                            {"frames", ctx.animFrameCount()}};
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- vector_bind: (#2830) 绑定/解绑矢量线框边线到当前画笔 ----
    // {layer, curve, on?} on缺省=切换; on=true=绑定(画笔参数覆盖边线参数,
    // 非闭合曲线去除渐变填充) false=解绑(保留参数)。数据层直捣(自动化测试用,
    // 鼠标路径=绑定模式下点击锚点, 见input_handler)
static bool rpcEditor_vector_bind(const char* op, const json& args, json& out) {
        int li = args.value("layer", -1);
        int ci = args.value("curve", -1);
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "vector_bind: editor not active"}};
                auto& ctx = editor::editorCtx();
                if (li < 0 || li >= (int)ctx.layers.size())
                    return json{{"error", "vector_bind: bad layer"}};
                editor::Layer* l = ctx.layers[li].get();
                if (!l || !l->isCurveLayer || ci < 0 ||
                    ci >= (int)l->curveStyles.size())
                    return json{{"error", "vector_bind: bad curve"}};
                auto& st = l->curveStyles[ci];
                st.brushBound = args.contains("on")
                                    ? args["on"].get<bool>()
                                    : !st.brushBound;
                if (st.brushBound) {
                    // (#14078-4) 绑定非矢量图线框: 线框和所在图层转为矢量图线框图层
                    if (!l->isVectorLayer) {
                        l->isVectorLayer = true;
                        // (#14078-5/#14083) 标准形式名改"矢量图<id>"(i18n;
                        // 手动改过名的非标准名不自动改; #2830共用UI导出函数)
                        if (editor::isStdLayerName(_("矢量图"), l->name))
                            l->name = ctx.ensureUniqueName(
                                editor::layerPagePrefix(l->page) +
                                editor::nextVectorLayerName(ctx, true), li);   // (#2944 保留页前缀
                    }
                    st.size = ctx.brush.size;
                    st.hardness = ctx.brush.hardness;
                    st.opacity = ctx.brush.opacity;
                    memcpy(st.color, ctx.brush.color, 4);
                    st.shape = (int)ctx.brush.shape;
                    if (ci < (int)l->curveOpen.size() && l->curveOpen[ci] != 0)
                        st.gradFill = false;   // 非闭合曲线去除渐变填充
                }
                ctx.markDirty();
                ctx.markSceneDirtyFull();
                editor::pushHistorySnapshot();   // (#14080-6) 绑定纳入undo
                json res;
                res["ok"] = true;
                res["layer"] = li;
                res["curve"] = ci;
                res["brushBound"] = st.brushBound;
                return res;
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- get_pixels: 画布/图层像素直读(b64 RGBA8; AI修图反馈闭环) ----
    // {x,y,w,h, layer?} layer=-1(缺省)=全图层合成结果(画布坐标);
    // layer>=0=指定图层像素(图层本地坐标, 含不可见/锁定层)。越界裁剪。
static bool rpcEditor_get_pixels(const char* op, const json& args, json& out) {
        int x = args.value("x", 0), y = args.value("y", 0);
        int w = args.value("w", 0), h = args.value("h", 0);
        int layerIdx = args.value("layer", -1);
        if (w <= 0 || h <= 0) {
            out["error"] = "get_pixels: w/h required (>0)";
            return true;
        }
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "get_pixels: editor not active"}};
                auto& ctx = editor::editorCtx();
                // 裁剪到源范围(合成=画布; 图层=图层本地)
                int maxW = ctx.canvasW, maxH = ctx.canvasH;
                editor::Layer* ly = nullptr;
                if (layerIdx >= 0) {
                    if (layerIdx >= (int)ctx.layers.size() ||
                        !ctx.layers[layerIdx])
                        return json{{"error",
                                     "get_pixels: bad layer idx"}};
                    ly = ctx.layers[layerIdx].get();
                    maxW = ly->w; maxH = ly->h;
                }
                if (maxW <= 0 || maxH <= 0)
                    return json{{"error", "get_pixels: empty source"}};
                if (ly) {
                    // (#15007) 文本层切页释放后 pixels 空: 先惰性 bake 重建
                    // (textItems 为数据源, 与渲染循环同源逻辑), 否则 rowPtr
                    // 读空 vector(data()=null) → memcpy 崩溃
                    if (ly->isTextLayer && ly->pixels.empty() &&
                        !ly->textItems.empty()) {
                        ly->pixels.assign((size_t)ly->w * ly->h * 4, 0);
                        fccedit::bakeTextItems(ly->textItems, ly->pixels.data(),
                                               ly->w, ly->h,
                                               editor::editorTextBgApplied(
                                                   ly->page >= 0 ? ly->page : editor::editorCtx().pdfEditPage));
                    }
                    if (ly->pixels.empty())
                        return json{{"error", "get_pixels: layer pixels empty"}};
                }
                int cx0 = std::max(0, x), cy0 = std::max(0, y);
                int cx1 = std::min(maxW, x + w), cy1 = std::min(maxH, y + h);
                if (cx1 <= cx0 || cy1 <= cy0)
                    return json{{"error", "get_pixels: rect out of range"}};
                int rw = cx1 - cx0, rh = cy1 - cy0;
                std::vector<uint8_t> px;
                if (ly) {
                    px.resize((size_t)rw * rh * 4);
                    for (int yy = 0; yy < rh; yy++)
                        memcpy(px.data() + (size_t)yy * rw * 4,
                               ly->rowPtr(cy0 + yy) + (size_t)cx0 * 4,
                               (size_t)rw * 4);
                } else {
                    // 合成(与导出同源语义)。⚠不调 editorSyncGpuPixels:
                    // 它从GPU纹理回读会覆盖 set_pixels 刚写的CPU像素
                    // (脏区上传在渲染循环, 未上传前回读=旧纹理抹掉新写入
                    // =get_pixels读黑根因)。CPU侧pixels=编辑数据真值;
                    // GPU调色等实时效果不在像素里(参数经 editor.info/
                    // adjust 可查, 导出用 save 含全部)。
                    std::vector<uint8_t> full((size_t)ctx.canvasW *
                                              ctx.canvasH * 4);
                    editor::compositeLayers(ctx.layers, ctx.canvasW,
                                            ctx.canvasH, full.data());
                    px.resize((size_t)rw * rh * 4);
                    for (int yy = 0; yy < rh; yy++)
                        memcpy(px.data() + (size_t)yy * rw * 4,
                               full.data() +
                                   ((size_t)(cy0 + yy) * ctx.canvasW + cx0) * 4,
                               (size_t)rw * 4);
                }
                json j;
                j["ok"] = true;
                j["x"] = cx0; j["y"] = cy0;
                j["w"] = rw; j["h"] = rh;
                j["stride"] = 4;
                j["b64"] = b64::encode(px.data(), px.size());
                j["bytes"] = (int)px.size();
                return j;
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- set_pixels: 图层像素直写(b64 RGBA8; AI生成图直接铺画布) ----
    // {x,y,w,h,b64, layer?=active} 目标层须可绘制(非曲线/纯蒙版);
    // 写入自动标记脏区(纹理增量上传+合成失效), 越界裁剪。
static bool rpcEditor_set_pixels(const char* op, const json& args, json& out) {
        int x = args.value("x", 0), y = args.value("y", 0);
        int w = args.value("w", 0), h = args.value("h", 0);
        if (w <= 0 || h <= 0 || !args.contains("b64")) {
            out["error"] = "set_pixels: x/y/w/h/b64 required";
            return true;
        }
        std::string b64 = args["b64"].get<std::string>();
        int layerIdx = args.value("layer", -2);   // -2=活动层
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "set_pixels: editor not active"}};
                auto& ctx = editor::editorCtx();
                int li = (layerIdx == -2) ? ctx.activeLayerIdx : layerIdx;
                std::string lerr;
                editor::Layer* ly = resolveLayerMT(ctx, li,
                                                   "set_pixels", false, lerr);
                if (!ly) return json{{"error", lerr}};
                std::vector<uint8_t> px;
                if (!b64::decode(b64, px) ||
                    px.size() < (size_t)w * h * 4)
                    return json{{"error",
                                 "set_pixels: b64 decode failed or too small "
                                 "(expect w*h*4 bytes)"}};
                int cx0 = std::max(0, x), cy0 = std::max(0, y);
                int cx1 = std::min(ly->w, x + w), cy1 = std::min(ly->h, y + h);
                if (cx1 <= cx0 || cy1 <= cy0)
                    return json{{"error", "set_pixels: rect out of range"}};
                for (int yy = 0; yy < cy1 - cy0; yy++) {
                    int sy = cy0 + yy - y;   // 源行(输入区域内)
                    memcpy(ly->rowPtr(cy0 + yy) + (size_t)cx0 * 4,
                           px.data() + ((size_t)sy * w + (cx0 - x)) * 4,
                           (size_t)(cx1 - cx0) * 4);
                }
                ly->markDirtyRect(cx0, cy0, cx1 - 1, cy1 - 1);
                ly->markChangeRect(cx0, cy0, cx1 - 1, cy1 - 1);
                ctx.compositeDirty = true;
                ctx.markDirty();
                // 立即上传GPU纹理: compositeLayers内部会editorSyncGpuPixels
                // 回读同步(GPU→CPU), 不上传则旧纹理覆盖刚写入的像素
                // (=get_pixels读黑根因)。主线程内调用安全。
                ly->uploadTexture();
                // (#15007) uploadTexture已消费texDirty→渲染循环6181的
                // markSceneDirtyFull不再触发; 静止帧(#2678)直接return不重画
                // compositeTex → 必须在此主动失效场景+唤醒帧泵, 否则新像素
                // 已入GPU纹理但合成缓存保持旧内容(=屏上不更新的根因)
                ctx.markSceneDirtyFull();
                g_viewer.needsUpdate = true;
                json j;
                j["ok"] = true;
                j["layer"] = li;
                float bb[4] = {(float)cx0, (float)cy0,
                               (float)(cx1 - 1), (float)(cy1 - 1)};
                bboxResponseMT(j, bb, li, ctx);
                return j;
            },
            json());
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- bake_filters: 滤镜效果烘焙到选中未锁定像素图层各自像素+滤镜恢复默认 (滤镜面板"应用"按钮同款) ----
static bool rpcEditor_bake_filters(const char* op, const json& args, json& out) {
        json r = mainThreadSync<json>(
            [] {
                if (!editor::isEditorActive())
                    return json{{"error", "bake_filters: editor not active"}};
                auto& a = editor::editorCtx().adjustData;
                json before = {{"blur", a.blur_radius}, {"sharpen", a.sharpen_amount},
                               {"noise", a.noise_amount}, {"vignette", a.vignette_amount},
                               {"film", a.film_amount}, {"vintage", a.vintage_amount}};
                editor::editorBakeFilters();
                return json{{"ok", true},
                            {"before", before},
                            {"after", {{"blur", a.blur_radius}, {"sharpen", a.sharpen_amount},
                                       {"noise", a.noise_amount}, {"vignette", a.vignette_amount},
                                       {"film", a.film_amount}, {"vintage", a.vintage_amount}}},
                            {"hasData", a.hasData}};
            },
            json());
        out = std::move(r);
        return true;
}


    // ---- bake_tone: 调光调色效果烘焙到选中未锁定像素图层各自像素+调光调色恢复默认
    //      (调光调色面板"应用"按钮同款, 滤镜/美颜参数不动) ----
static bool rpcEditor_bake_tone(const char* op, const json& args, json& out) {
        json r = mainThreadSync<json>(
            [] {
                if (!editor::isEditorActive())
                    return json{{"error", "bake_tone: editor not active"}};
                auto& a = editor::editorCtx().adjustData;
                auto dump = [&]() {
                    return json{{"exposure", a.hdr_exposure}, {"highlight", a.hdr_highlight},
                                {"shadow", a.hdr_shadow}, {"brightness", a.bc_brightness},
                                {"contrast", a.bc_contrast}, {"hue", a.hsl_hue},
                                {"saturation", a.hsl_saturation}, {"lightness", a.hsl_lightness},
                                {"levels_black", a.levels_black}, {"levels_white", a.levels_white},
                                {"levels_gamma", a.levels_gamma},
                                {"temperature", a.cb_temp}, {"tint", a.cb_tint}};
                };
                json before = dump();
                editor::editorBakeTone();
                return json{{"ok", true}, {"before", before}, {"after", dump()},
                            {"hasData", a.hasData}};
            },
            json());
        out = std::move(r);
        return true;
}


    // ---- bake_beauty: 美颜效果烘焙到选中未锁定像素图层各自像素+美颜恢复默认
    //      (美颜面板"应用"按钮同款, 调光调色/滤镜参数不动) ----
static bool rpcEditor_bake_beauty(const char* op, const json& args, json& out) {
        json r = mainThreadSync<json>(
            [] {
                if (!editor::isEditorActive())
                    return json{{"error", "bake_beauty: editor not active"}};
                auto& a = editor::editorCtx().adjustData;
                auto dump = [&]() {
                    return json{{"smooth", a.beauty_smooth}, {"whiten", a.beauty_whiten},
                                {"redden", a.beauty_redden}, {"sharpen", a.beauty_sharpen},
                                {"eye_brighten", a.beauty_eye_brighten}};
                };
                json before = dump();
                editor::editorBakeBeauty();
                return json{{"ok", true}, {"before", before}, {"after", dump()},
                            {"hasData", a.hasData}};
            },
            json());
        out = std::move(r);
        return true;
}


    // ---- transform: 画布旋转/翻转标记 (#2957 #15067/#15125; 与画布面板按钮/快捷键
    // 同款入口) mode: rotate90 | flip_h | flip_v | reset。数据像素不变换,
    // 翻转按当前显示画面折算(90°/270°下 flip_h 仍是左右镜像) ----
static bool rpcEditor_transform(const char* op, const json& args, json& out) {
        std::string mode = args.value("mode", "");
        if (mode != "rotate90" && mode != "flip_h" && mode != "flip_v" && mode != "reset") {
            out["error"] = "transform: mode must be 'rotate90'/'flip_h'/'flip_v'/'reset'";
            return true;
        }
        bool rot = mode == "rotate90", fh = mode == "flip_h", fv = mode == "flip_v";
        json r = mainThreadSync<json>(
            [rot, fh, fv] {
                if (!editor::isEditorActive())
                    return json{{"error", "transform: editor not active"}};
                auto& ctx = editor::editorCtx();
                if (rot) editor::editorCanvasRotateCW();
                else if (fh) editor::editorCanvasFlipH();
                else if (fv) editor::editorCanvasFlipV();
                else editor::editorCanvasResetOrient();
                g_viewer.needsUpdate = true;
                return json{{"ok", true},
                            {"canvas", {ctx.canvasW, ctx.canvasH}},
                            {"canvasOrient", {{"rot", ctx.canvasRot},
                                              {"flipH", ctx.canvasFlipH},
                                              {"flipV", ctx.canvasFlipV}}}};
            },
            json());
        out = std::move(r);
        return true;
}


    // ---- canvas_resize: 画布设置"应用"(同UI按钮; GPU Lanczos3高质量缩放) ----
    // {w,h, scale_original?=true, anchor_col?=1, anchor_row?=1}
    // 返回 ok / pending(shader后台编译中, 稍后重试同参数) / error
static bool rpcEditor_canvas_resize(const char* op, const json& args, json& out) {
        int w = args.value("w", 0), h = args.value("h", 0);
        bool scaleOrig = args.value("scale_original", true);
        int ac = std::clamp(args.value("anchor_col", 1), 0, 2);
        int ar = std::clamp(args.value("anchor_row", 1), 0, 2);
        if (w < 1 || h < 1 || w > 65535 || h > 65535) {
            out["error"] = "canvas_resize: w/h must be [1,65535]";
            return true;
        }
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "canvas_resize: editor not active"}};
                int rc = editor::editorApplyCanvasResize(w, h, scaleOrig, ac, ar);
                auto& ctx = editor::editorCtx();
                if (rc == 1)
                    return json{{"ok", true},
                                {"canvas", {ctx.canvasW, ctx.canvasH}},
                                {"layerCount", (int)ctx.layers.size()}};
                if (rc == 0)
                    return json{{"pending", true},
                                {"note", "GPU resize shader warming; retry same args"}};
                return json{{"error", "canvas_resize: GPU resources/texture size limit"}};
            },
            json());
        if (r.is_null()) { out["error"] = "canvas_resize: main thread busy"; return true; }
        out = std::move(r);
        return true;
}


    // (#2955/#2960 测试驱动) 页行点击等价: 未提取页 → 惰性背景 + 增量图层提取请求,
    // 并登记待切显示页与待补选(收割后递归全选该页全部图层, #15078语义)。
    // exclusive=false → 与现有选中集并集(Ctrl多页等价)。
static bool rpcEditor_page(const char* op, const json& args, json& out) {
        int page = args.value("page", -1);
        bool exclusive = args.value("exclusive", true);
        json r = mainThreadSync<json>(
            [&] {
                auto& ctx = editor::editorCtx();
                if (!editor::isEditorActive())
                    return json{{"error", "page: editor not active"}};
                if (!ctx.pageMode() || page < 0 || page >= ctx.pdfSourcePages)
                    return json{{"error", "page: out of range"}};
                ctx.pendingDisplayPage = page;
                ctx.pendingSelectPages[page] = false;   // 全选该页(RPC exclusive语义)
                if (exclusive) ctx.pendingSelectExclusive = true;
                editor::editorRequestPageBackground(ctx, page);
                editor::editorRequestPageLayers(ctx, page);
                return json{{"ok", true}, {"page", page},
                            {"layers", (int)ctx.layers.size()},
                            {"displayPage", ctx.currentEditPage()}};
            },
            json());
        if (r.is_null()) { out["error"] = "page: main thread busy"; return true; }
        out = std::move(r);
        return true;
}


    // ---- undo / redo ----
static bool rpcEditor_undo_redo(const char* op, const json& args, json& out) {
        bool isUndo = (op[0] == 'u');
        bool ok = mainThreadSync<bool>(
            [isUndo] {
                return isUndo ? editor::undoHistory() : editor::redoHistory();
            },
            false);
        out["ok"] = ok;
        if (!ok) out["error"] = std::string(op) + ": nothing to do";
        return true;
}


    // ---- (#2951) input: WndProc 键鼠注入(验收基础设施, 风主强制令) ----
    // PostMessageW(g_hwnd, WM_*) — 消息进窗口队列走完整 WndProc 链(焦点逻辑/
    // Toast 命中吞除/imgui 后端翻译→InputQueueCharacters/MousePos), 与真实键鼠
    // 一字不差; 严禁直调 imgui io API。坐标=客户区像素(imgui 后端口径一致)。
    // events=[{...},...] 单批连续投递(同批 move→down→up 先全入队, 下一帧前消费,
    // 不被物理鼠标插队); 单 action 形态等价:
    //   move { x, y }            — WM_MOUSEMOVE(wParam=按住按钮+修饰)
    //   down|up { button }       — WM_(L|R|M)BUTTONDOWN/UP(button=left|right|middle)
    //   key { key }              — WM_KEYDOWN+WM_KEYUP 成对(vk 名: backspace/delete/
    //                              enter/esc/tab/left/right/up/down/home/end/space/
    //                              f1-f12/a-z/0-9)
    //   key { ctrl/shift/alt }   — (#3286) 修饰键注入: 编码进 lParam 保留位,
    //                              WndProc 同步 io.KeyCtrl/Shift/Alt(组合键可测)
    //   char { text }            — 逐 UTF-16 单元 WM_CHAR(IME 同链落 InputQueue)
    //   char { cps }             — UTF-32 码点数组(≥0x10000 自动拆代理对)
    //   wheel { delta }          — WM_MOUSEWHEEL(×WHEEL_DELTA, 光标位置可选 x/y)
    //   modifiers: ctrl/shift/alt 布尔(down/up/move/wheel 的 wParam 状态位)
static bool rpcEditor_input(const char* op, const json& args, json& out) {
#ifdef _WIN32
        // g_hwnd: 文件顶部已 extern(platform_win32.cpp 全局主窗口)
        if (!g_hwnd) { out["error"] = "input: no main window"; return true; }
        // (#2951) 注入会话: 本次投递起 hold_ms(默认1200ms)内 WndProc 丢弃物理
        // 鼠标消息 → 注入序列独占 io 状态; 每次 input 调用续期。
        const long long kInjectTag = 1ll << 32;   // lParam bit32=注入标记
        editor::rpcInputSessionBegin(args.value("hold_ms", 1200));
        static const std::unordered_map<std::string, int> kVk = {
            {"backspace", VK_BACK}, {"delete", VK_DELETE}, {"enter", VK_RETURN},
            {"esc", VK_ESCAPE}, {"tab", VK_TAB}, {"left", VK_LEFT},
            {"right", VK_RIGHT}, {"up", VK_UP}, {"down", VK_DOWN},
            {"home", VK_HOME}, {"end", VK_END}, {"space", VK_SPACE},
            {"shift", VK_SHIFT}, {"ctrl", VK_CONTROL}, {"alt", VK_MENU},
        };
        auto vkOf = [&](const std::string& k, int& vk) {
            std::string s;
            for (char c : k) s += (char)tolower((unsigned char)c);
            auto it = kVk.find(s);
            if (it != kVk.end()) { vk = it->second; return true; }
            if (s.size() == 1) {
                char c = s[0];
                if (c >= 'a' && c <= 'z') { vk = 'A' + (c - 'a'); return true; }
                if (c >= '0' && c <= '9') { vk = '0' + (c - '0'); return true; }
            }
            if (s.size() > 1 && s[0] == 'f') {
                int n = atoi(s.c_str() + 1);
                if (n >= 1 && n <= 12) { vk = VK_F1 + (n - 1); return true; }
            }
            return false;
        };
        // wParam: 按钮态(MK_*)+修饰键(MK_CONTROL/MK_SHIFT/MK_ALT=0x08 扩展位)
        auto modW = [&](const json& e) -> WPARAM {
            WPARAM w = 0;
            if (e.value("ctrl", false)) w |= MK_CONTROL;
            if (e.value("shift", false)) w |= MK_SHIFT;
            if (e.value("alt", false)) w |= 0x08;   // VK_MENU 状态(文档口径)
            return w;
        };
        std::vector<json> evs;
        if (args.contains("events") && args["events"].is_array())
            for (auto& e : args["events"]) evs.push_back(e);
        else evs.push_back(args);
        // (#2951) 批内强制前置move: 按下/抬起缺定位消息时 imgui 用上一次
        // MousePos(可能是物理光标)判定命中 → 注入点击落空, 自动补同坐标move。
        if (!evs.empty()) {
            std::string first = evs[0].value("action", evs[0].value("type", ""));
            if (first != "move") {
                for (auto& e : evs) {
                    std::string a = e.value("action", e.value("type", ""));
                    if (a == "down" || a == "up" || a == "wheel") {
                        json mv = {{"action", "move"},
                                   {"x", e.value("x", 0)},
                                   {"y", e.value("y", 0)}};
                        for (const char* k : {"ctrl", "shift", "alt"})
                            if (e.contains(k)) mv[k] = e[k];
                        evs.insert(evs.begin(), mv);
                        break;
                    }
                }
            }
        }
        int posted = 0;
        std::string err;
        for (auto& e : evs) {
            std::string t = e.value("action", e.value("type", ""));
            if (t == "move") {
                int x = e.value("x", 0), y = e.value("y", 0);
                PostMessageW(g_hwnd, WM_MOUSEMOVE, modW(e), MAKELPARAM(x, y) | kInjectTag);
            } else if (t == "down" || t == "up") {
                std::string b = e.value("button", "left");
                UINT m; WPARAM w = modW(e);
                if (b == "left") { m = (t == "down") ? WM_LBUTTONDOWN : WM_LBUTTONUP; w |= MK_LBUTTON; }
                else if (b == "right") { m = (t == "down") ? WM_RBUTTONDOWN : WM_RBUTTONUP; w |= MK_RBUTTON; }
                else if (b == "middle") { m = (t == "down") ? WM_MBUTTONDOWN : WM_MBUTTONUP; w |= MK_MBUTTON; }
                else { err = "bad button"; break; }
                int x = e.value("x", 0), y = e.value("y", 0);
                PostMessageW(g_hwnd, m, w, MAKELPARAM(x, y) | kInjectTag);
            } else if (t == "key") {
                int vk = 0;
                if (!vkOf(e.value("key", ""), vk)) { err = "unknown key"; break; }
                LPARAM lDown = 1 | (e.value("repeat", false) ? (1 << 30) : 0) |
                               ((UINT)MapVirtualKeyA((UINT)vk, MAPVK_VK_TO_VSC) << 16);
                // (#3286) ctrl/shift/alt 编码进 lParam 保留位25-27 + 注入标记
                // bit32 → WndProc 在 imgui 后端处理后同步 io.KeyCtrl/Shift/Alt
                // (PostMessage 不更新 GetKeyState, 组合键注入的必由之路)
                if (e.value("ctrl", false)) lDown |= (LPARAM)(1 << 25);
                if (e.value("shift", false)) lDown |= (LPARAM)(1 << 26);
                if (e.value("alt", false)) lDown |= (LPARAM)(1 << 27);
                lDown |= (LPARAM)kInjectTag;
                PostMessageW(g_hwnd, WM_KEYDOWN, (WPARAM)vk, lDown);
                if (e.value("release", true))
                    PostMessageW(g_hwnd, WM_KEYUP, (WPARAM)vk, lDown | (1 << 31));
            } else if (t == "char") {
                // (#2952 验收) cps=[UTF-32码点数组] 可绕过 body 文本编码链路直投
                // (debug-server body 经 ACP 解码时非 ASCII 会失真, 码点数组无损)
                std::vector<uint32_t> cps;
                if (e.contains("cps") && e["cps"].is_array())
                    for (auto& c : e["cps"]) cps.push_back(c.get<uint32_t>());
                std::string s = e.value("text", "");
                for (size_t i = 0; i < s.size();) {
                    unsigned c = (unsigned char)s[i];
                    uint32_t cp = c; size_t adv = 1;
                    if (c >= 0xF0 && i + 3 < s.size()) { cp = ((c & 7) << 18) | ((s[i+1] & 63) << 12) | ((s[i+2] & 63) << 6) | (s[i+3] & 63); adv = 4; }
                    else if (c >= 0xE0 && i + 2 < s.size()) { cp = ((c & 15) << 12) | ((s[i+1] & 63) << 6) | (s[i+2] & 63); adv = 3; }
                    else if (c >= 0xC0 && i + 1 < s.size()) { cp = ((c & 31) << 6) | (s[i+1] & 63); adv = 2; }
                    i += adv;
                    cps.push_back(cp);
                }
                for (uint32_t cp : cps) {
                    if (cp >= 0x10000) {   // UTF-16 代理对(真实 IME 同口径逐单元)
                        uint32_t v = cp - 0x10000;
                        PostMessageW(g_hwnd, WM_CHAR, (WPARAM)(0xD800 + (v >> 10)), 0);
                        PostMessageW(g_hwnd, WM_CHAR, (WPARAM)(0xDC00 + (v & 0x3FF)), 0);
                    } else {
                        PostMessageW(g_hwnd, WM_CHAR, (WPARAM)cp, 0);
                    }
                }
            } else if (t == "wheel") {
                int delta = e.value("delta", 0);   // 格数(×WHEEL_DELTA)
                int x = e.value("x", 0), y = e.value("y", 0);
                PostMessageW(g_hwnd, WM_MOUSEWHEEL,
                             MAKEWPARAM(modW(e), (SHORT)(delta * WHEEL_DELTA)),
                             MAKELPARAM(x, y) | kInjectTag);
            } else { err = "action must be move|down|up|key|char|wheel"; break; }
            posted++;
        }
        if (!err.empty()) { out["error"] = "input: " + err; return true; }
        out["ok"] = true;
        out["posted"] = posted;
        return true;
#else
        out["error"] = "input: windows only"; return true;
#endif
}


    // ---- meta.*: (#15387) 文件级用户元数据条目读写(内嵌脚本 API 最小集) ----
    // op=meta.list|get|set|add|remove(点号子op, 同 layer.* 惯例);
    // get/set/add/remove 带 name(+data/type)。操作 ctx.metadataItems(与保存
    // 链路同源, 改动置 metadataDirty — 编辑器退出检测/保存均生效)。
static bool rpcEditor_prefix_meta(const char* op, const json& args, json& out) {
        std::string lop = op + 5;
        std::string name = args.value("name", "");
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "meta: editor not active"}};
                auto& ctx = editor::editorCtx();
                auto& items = ctx.metadataItems;
                if (lop == "list") {
                    json arr = json::array();
                    for (const auto& it : items)
                        arr.push_back({ {"name", it.name}, {"type", it.type},
                                        {"size", it.data.size()}, {"frame", it.frame},
                                        {"startup", it.isStartupScript()} });
                    return json{{"ok", true}, {"items", std::move(arr)}};
                }
                if (lop == "cats") {
                    // (#15524/#15525风主令) 分类归属快照: 「文本」/「文本文件」/「文件」
                    // (文本文件=名称带 json/lua/txt 等文本扩展名, .fcc 内部条目亦属该类)
                    json t = json::array(), tf = json::array(), f = json::array();
                    for (const auto& it : items) {
                        const int cat = editor::editorMetaCategoryOf(it.name, it.type);
                        (cat == 0 ? t : cat == 1 ? tf : f).push_back(it.name);
                    }
                    const bool internal = fcp::isFccPath(ctx.sourceImagePath);
                    if (internal) {   // 内部条目行在 UI 的「文本文件」类别内
                        tf.push_back(fcp::kFcpMetaEntry);
                        tf.push_back(fcp::kFcpHistoryEntry);
                    }
                    return json{{"ok", true}, {"text", std::move(t)},
                                {"textFile", std::move(tf)}, {"file", std::move(f)},
                                {"internal", internal}};
                }
                if (lop == "get") {
                    for (const auto& it : items)
                        if (it.name == name &&
                            editor::editorMetaCategoryOf(it.name, it.type) != 2)
                            return json{{"ok", true}, {"name", name}, {"data", it.text()}};
                    return json{{"error", "meta get: no text/text-file entry '" + name + "'"}};
                }
                if (lop == "set") {
                    std::string data = args.value("data", "");
                    for (auto& it : items)
                        if (it.name == name &&
                            editor::editorMetaCategoryOf(it.name, it.type) != 2) {
                            it.data.assign(data.begin(), data.end());
                            ctx.metadataDirty = true;
                            return json{{"ok", true}, {"name", name}};
                        }
                    fcp::FcpMetadataItem nit;
                    nit.name = name; nit.type = "text";
                    nit.data.assign(data.begin(), data.end());
                    items.push_back(std::move(nit));
                    ctx.metadataDirty = true;
                    return json{{"ok", true}, {"name", name}, {"added", true}};
                }
                if (lop == "add") {
                    std::string type = args.value("type", "text");
                    std::string data = args.value("data", "");
                    for (const auto& it : items)
                        if (it.name == name)
                            return json{{"error", "meta add: name exists '" + name + "'"}};
                    fcp::FcpMetadataItem nit;
                    nit.name = name; nit.type = type;
                    nit.data.assign(data.begin(), data.end());
                    items.push_back(std::move(nit));
                    ctx.metadataDirty = true;
                    return json{{"ok", true}, {"name", name}};
                }
                if (lop == "remove") {
                    for (size_t i = 0; i < items.size(); i++)
                        if (items[i].name == name) {
                            items.erase(items.begin() + i);
                            ctx.metadataDirty = true;
                            return json{{"ok", true}, {"name", name}};
                        }
                    return json{{"error", "meta remove: no entry '" + name + "'"}};
                }
                if (lop == "edit") {
                    // (#15387/#15445/#15524) 打开文本编辑面板(高亮+行号+查找替换),
                    // 「文本」与「文本文件」(json/lua等)条目均可打开。
                    // 用途: UI按钮坐标难命中, rpc 提供确定性开窗+自动化验证。
                    if (name.empty())
                        return json{{"error", "meta edit: need 'name'"}};
                    if (!editor::editorOpenMetaTextEditor(name))
                        return json{{"error", "meta edit: no text/text-file entry '" + name + "'"}};
                    return json{{"ok", true}, {"name", name}};
                }
                if (lop == "panel") {
                    // (#15445/#15457/#15458) 弹出编辑面板状态快照; 带 findOpen/replaceOpen/
                    // find/lang/textOpen 时先写入(无键鼠也能展开查找/替换区与「文本」类别
                    // 验证布局), openInternal=条目名时直接打开该内部条目的编辑面板。
                    if (args.contains("findOpen") || args.contains("replaceOpen") ||
                        args.contains("find") || args.contains("lang") ||
                        args.contains("textOpen") || args.contains("metaHeader") ||
                        args.contains("textFileOpen")) {
                        editor::editorMetaPanelSet(args.value("findOpen", true),
                                                   args.value("replaceOpen", false),
                                                   args.value("find", std::string()),
                                                   args.value("lang", -1),
                                                   args.value("textOpen", -1),
                                                   args.value("metaHeader", -1),
                                                   args.value("textFileOpen", -1));
                    }
                    bool intOpened = false;
                    std::string openInt = args.value("openInternal", std::string());
                    if (!openInt.empty()) intOpened = editor::editorMetaInternalOpen(openInt);
                    // (#15458) deleteInternal=条目名: 清空该内部条目(与行内「删除」按钮同路径)
                    bool intDeleted = false;
                    std::string delInt = args.value("deleteInternal", std::string());
                    if (!delInt.empty()) intDeleted = editor::editorMetaInternalDelete(delInt);
                    // (#15478) save=1: 触发底部「保存」按钮语义(写回宿主并关闭面板)
                    bool saved = false;
                    if (args.value("save", false)) saved = editor::editorMetaSavePanel();
                    // (#15478风主令) action=findNext/findPrev/replaceOne/replaceAll/format:
                    // 触发查找/替换(与按钮同路径 → 编辑器渲染后执行, 结果下一帧可见)
                    bool actOk = false;
                    std::string act = args.value("action", std::string());
                    if (!act.empty()) actOk = editor::editorMetaRunAction(act);
                    // (#15478风主令) repl=…: 写入替换串(查找框同语义, 无需键鼠即可验收替换)
                    if (args.contains("repl")) editor::editorMetaSetRepl(args.value("repl", std::string()));
                    // simIntEdit: 无键鼠模拟编辑内部条目(与真实编辑同写回路径), 写回结果
                    // 用 meta.intread 复核
                    bool simOk = false;
                    if (args.contains("simIntEdit"))
                        simOk = editor::editorMetaSimulateIntEdit(args.value("simIntEdit", std::string()));
                    bool open = false, focused = false, findOpen = false, tfOpen = false;
                    int matches = -1, langSel = 0, editIdx = -1;
                    editor::editorMetaPanelState(open, focused, findOpen, matches, langSel,
                                                 editIdx, tfOpen);
                    bool intHeader = false, intPanel = false, intDirty = false;
                    std::string intEntry; int intSize = 0;
                    editor::editorMetaInternalState(intHeader, intPanel, intEntry, intSize, intDirty);
                    // (#15478风主令) 查找/替换快照: 当前命中序号/选区字节/光标行列 —
                    // 自动化断言「查找定位到匹配并把它滚进可视区」「替换确实改写缓冲」。
                    int curMatch = 0, selStart = -1, selEnd = -1, caretLine = 0, caretCol = 0;
                    editor::editorMetaFindState(matches, curMatch, selStart, selEnd, caretLine, caretCol);
                    return json{{"ok", true}, {"open", open}, {"focused", focused},
                                {"findOpen", findOpen}, {"matches", matches},
                                {"curMatch", curMatch}, {"selStart", selStart}, {"selEnd", selEnd},
                                {"caretLine", caretLine}, {"caretCol", caretCol},
                                {"lang", langSel}, {"editIdx", editIdx},
                                {"textFileOpen", tfOpen},   // 「文本文件」类别展开态(#15524)
                                {"textHeader", intHeader},  // 内部条目所在「文本文件」类别(#15457)
                                {"intPanelOpen", intPanel},
                                {"intEntry", intEntry}, {"intSize", intSize},
                                {"intDirty", intDirty},
                                {"openInternalResult", intOpened}, {"simIntEditResult", simOk},
                                {"deleteInternalResult", intDeleted}, {"saveResult", saved},
                                {"actionResult", actOk}};
                }
                if (lop == "flush") {
                    // (#15457) 同步 flush 内存 overlay(内部条目编辑写回落盘兜底/显式烘焙)
                    auto& ctx = editor::editorCtx();
                    const bool okf = fcp::flushFcpMetaWrites(5000, ctx.sourceImagePath);
                    return json{{"ok", okf}, {"path", ctx.sourceImagePath}};
                }
                if (lop == "intread") {
                    // (#15457) 读 .fcc 容器内部条目全文(内存overlay优先) — 验收编辑写回结果
                    auto& ctx = editor::editorCtx();
                    if (!fcp::isFccPath(ctx.sourceImagePath))
                        return json{{"error", "meta intread: not a .fcc file"}};
                    if (name != fcp::kFcpMetaEntry && name != fcp::kFcpHistoryEntry)
                        return json{{"error", "meta intread: name must be .fcc.json/.fcc.history.json"}};
                    std::string data = (name == fcp::kFcpMetaEntry)
                        ? fcp::loadFcpMetadata(ctx.sourceImagePath)
                        : fcp::loadFcpHistory(ctx.sourceImagePath);
                    return json{{"ok", true}, {"name", name}, {"data", data}};
                }
                if (lop == "selftest") {
                    // (#15445) 查找/替换/语言判定/语法校验纯逻辑自测(不依赖 UI)
                    std::string rep;
                    const bool pass = codeedit::selfTest(rep);
                    return json{{"ok", true}, {"pass", pass}, {"report", rep}};
                }
                return json{{"error", "meta: unknown sub-op '" + lop + "'"}};
            },
            json(), 60000);
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        out = std::move(r);
        return true;
}


    // ---- save: 异步保存 ----
static bool rpcEditor_save(const char* op, const json& args, json& out) {
        std::string path = args.value("path", "");
        json r = mainThreadSync<json>(
            [&] {
                if (!editor::isEditorActive())
                    return json{{"error", "save: editor not active"}};
                std::string p =
                    path.empty() ? editor::editorCtx().sourceImagePath : path;
                if (p.empty()) return json{{"error", "save: no path"}};
                editor::editorSaveToPathAsync(p);
                return json{{"ok", true}, {"path", p}};
            },
            json(),
            60000);   // (#2944) 忙帧(切页/大工程)时仍可等到投递(默认5s误报busy)
        if (r.is_null()) { out["error"] = "main thread busy (timeout)"; return true; }
        if (r.contains("error")) { out["error"] = r["error"]; return true; }
        r["note"] = "async; poll editor.info {saving, saveProgress}";
        out = std::move(r);
        return true;
}

bool rpcEditor(const char* op, const json& args, json& out) {
// #3114 数据驱动分发表(替代 strcmp 链; 分支体纯搬运为上方 handler)
    struct RpcOpHandler { const char* name; bool (*fn)(const char*, const json&, json&); };
    static const RpcOpHandler kOps[] = {
        {"info", rpcEditor_info},
        {"new_canvas", rpcEditor_new_canvas},
        {"enter", rpcEditor_enter},
        {"exit", rpcEditor_exit},
        {"tool", rpcEditor_tool},
        {"curve_add", rpcEditor_curve_add},
        {"sim_rmb_draw", rpcEditor_sim_rmb_draw},
        {"curve_merge", rpcEditor_curve_merge_curve_dedup},
        {"curve_dedup", rpcEditor_curve_merge_curve_dedup},
        {"text_list", rpcEditor_text_list},
        {"text_edit", rpcEditor_text_edit},
        {"text_create", rpcEditor_text_create},
        {"curve_separate", rpcEditor_curve_separate},
        {"curve_anchors", rpcEditor_curve_anchors},
        {"curve_transform", rpcEditor_curve_transform},
        {"brush", rpcEditor_brush},
        {"stroke", rpcEditor_stroke},
        {"draw", rpcEditor_draw},
        {"fill", rpcEditor_fill},
        {"gradient", rpcEditor_gradient},
        {"text", rpcEditor_text},
        {"select", rpcEditor_select},
        {"copy", rpcEditor_copy_cut},
        {"cut", rpcEditor_copy_cut},
        {"paste", rpcEditor_paste},
        {"adjust", rpcEditor_adjust},
        {"filter", rpcEditor_filter},
        {"vector_set", rpcEditor_vector_set},
        {"vector_bake", rpcEditor_vector_bake},
        {"anim_mode", rpcEditor_anim_mode},
        {"vector_bind", rpcEditor_vector_bind},
        {"get_pixels", rpcEditor_get_pixels},
        {"set_pixels", rpcEditor_set_pixels},
        {"bake_filters", rpcEditor_bake_filters},
        {"bake_tone", rpcEditor_bake_tone},
        {"bake_beauty", rpcEditor_bake_beauty},
        {"transform", rpcEditor_transform},
        {"canvas_resize", rpcEditor_canvas_resize},
        {"page", rpcEditor_page},
        {"undo", rpcEditor_undo_redo},
        {"redo", rpcEditor_undo_redo},
        {"input", rpcEditor_input},
        {"save", rpcEditor_save},
    };
    static const RpcOpHandler kPrefixOps[] = {
        {"layer.", rpcEditor_prefix_layer},
        {"meta.", rpcEditor_prefix_meta},
    };
    for (const auto& h : kOps)
        if (!strcmp(op, h.name)) return h.fn(op, args, out);
    for (const auto& h : kPrefixOps)
        if (!strncmp(op, h.name, strlen(h.name))) return h.fn(op, args, out);

    out["error"] = std::string("editor: unknown op '") + op + "'";
    return true;
}

} // namespace fccrpc
