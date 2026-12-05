// ============================================================================
// panel_snap.h — 统一浮动面板吸附管理器 (#2603)
//
// 所有 ImGui 弹出窗口/面板的 显示/移动/吸附/跟随 逻辑统一在此处理,
// 禁止再在各面板内散布零碎的定位代码 (历史重复实现已删除)。
//
// 行为规范 (风主#12278):
//   1. 默认弹出位置(相对图片边缘)由 OpenCfg 指定, 打开即按吸附对定位;
//   2. 拖动面板只动面板不动图片; 拖离吸附区(>阈值)解除吸附;
//   3. 拖到图片边缘附近(≤阈值)自动磁吸, 精确对齐图片边缘;
//   4. 拖动/缩放图片时, 已吸附面板同帧实时跟随 (Begin 前生效, 零延迟);
//   5. 跟随目标始终钳制在屏幕内, 不被图片带出屏幕, 保持吸附关系。
//
// 接入方式 (三行模式):
//   static psnap::Ctx s_snap;                       // 面板私有状态
//   psnap::frame(s_snap, cfg);                      // ImGui::Begin 之前
//   ImGui::Begin(...); ...内容...; psnap::end(s_snap); ImGui::End();
//   // 面板关闭路径: psnap::close(s_snap);
// ============================================================================
#pragma once

#include "imgui.h"
#include <string>
#include <vector>

struct ImGuiWindow; // imgui_internal.h

namespace psnap {

// 吸附编码 (每轴独立):
//   snapX: 0=未吸附 1=面板左缘→图片右缘 2=面板右缘→图片左缘
//               3=面板左缘→图片左缘 4=面板右缘→图片右缘
//   snapY: 0=未吸附 1=面板顶缘→图片底缘 2=面板底缘→图片顶缘
//               3=面板顶缘→图片顶缘 4=面板底缘→图片底缘

struct Ctx {
    bool wasOpen = false;   // 上一帧面板处于打开状态
    int snapX = 0, snapY = 0;
    int settle = 0;         // 打开后前N帧按实际尺寸精修对齐(自适应高度收敛)
    bool movingLast = false;// 上一帧用户正在拖动本面板(标题栏或空白背景/子区域)
    bool resizingLast = false; // 上一帧用户正在拖拽 resize 本面板 (grip/边缘)
    // 拖动期间的未吸附基准位置: 逐帧累积鼠标位移, 吸附只作视觉磁吸。
    // 若每帧从"已吸附位置+delta"重算, 起始即处于吸附阈值的面板会被钉住无法拖离。
    bool dragActive = false;
    float dragBaseX = 0, dragBaseY = 0;
    // 图片左/上缘上一帧参照: 吸附面板自由轴按图片位移跟随(绑定相对位置 #2803)
    bool imgRefValid = false;
    float prevImgL = 0, prevImgT = 0;
    ImVec2 pos{}, size{};   // 上一帧面板最终位置/尺寸
    bool geomValid = false;
    float gapX = 0, gapY = 0;      // 吸附间隙(0=精确贴合; 仅用于"相邻"边缘对1/2)
    bool anchorBottom = true;      // 未吸附时内容高度变化保持底缘不动
    float lastH = 0, lastBottom = 0;
    // 关闭再打开时保留用户位置(不回到默认); false=每次打开回到默认吸附位置
    bool keepPosAcrossReopen = false;
    // 吸附边持久化: persistKey=面板名(每帧由 OpenCfg.name 绑定),
    // persistedSX/SY=已落盘值(与 snapX/snapY 不一致时在 end() 落盘, 极低频)
    const char* persistKey = nullptr;
    int persistedSX = -1, persistedSY = -1;
};

struct OpenCfg {
    int snapX = 0, snapY = 0;          // 打开时默认吸附对(0=该轴自由定位)
    float freeX = -1e9f, freeY = -1e9f; // snap=0 的轴使用的屏幕坐标(默认图片左上)
    float estW = 320, estH = 400;      // 打开首帧预估尺寸(定位/夹屏)
    const char* name = nullptr;        // 持久化键(面板唯一名): 记住最后吸附边,
                                       // 重开/重启后在持久化吸附边显示; null=不持久化
};

// 图片屏幕矩形 (旋转90/270宽高互换; 未加载回退全屏)
void imageRect(float& l, float& t, float& r, float& b);
// 面板完整保留在屏幕内 (8px 边距; 面板大于屏幕时贴边)
void clampToScreen(float& x, float& y, float w, float h);
// 用户是否正在拖拽 resize 指定窗口 (grip/边缘; 须在 Begin 后调用)。
// 拖拽 resize 期间不得 SetWindowPos/SetWindowSize 覆盖 — ImGui 原生 resize
// = 鼠标绝对定位+对侧固定, 外部覆盖会与其打架 (对侧漂移/鼠标不跟手 #2651)。
bool userResizingWindow(ImGuiWindow* win);
// 用户是否正在拖动(移动)指定窗口 (标题栏或空白背景/子区域按下, 须在 Begin 后调用)。
// 空白背景按下时 MovingWindow 是被点中的子窗口、由其 RootWindow 承担移动,
// 须归一比较 RootWindow, 否则吸附跟随会把窗口钉住无法从背景拖动 (#2803)。
bool userMovingWindow(ImGuiWindow* win);

// 每帧 Begin() 之前调用: 默认弹出/精修对齐/吸附跟随/拖拽磁吸/解除吸附。
// 全部通过 SetNextWindowPos(Always) 在 Begin 内生效 — 背景/内容同帧无撕裂。
void frame(Ctx& s, const OpenCfg& cfg);

// 每帧 End() 之前调用: 记录位置/尺寸/拖动态 + 未吸附底缘锚定 + 兜底夹屏。
void end(Ctx& s);

// 面板关闭时调用 (keepPosAcrossReopen=true 时保留几何记忆供下次打开)
void close(Ctx& s);

// ── (#3070 F7) 面板宽度「单向模式」——根治"面板不断自动变大"自引用反馈环 ──────────
// 根因: ImGuiWindowFlags_AlwaysAutoResize 下面板宽=内容理想宽, 而行惯用
//   GetContentRegionAvail().x 反推控件宽填满 → 宽度依赖内容、内容依赖上帧 avail 的
//   闭环; 行实占只要比 avail 宽一个 ε(最后一次 SameLine/边框/内边距误差)就每帧
//   膨胀直到屏幕极限(#13502/#2755/#2947/#15200 五次同类事故同一根因)。
// 规则(F8 全项目排查照抄, AlwaysAutoResize 共16处):
//   1. 弃 AlwaysAutoResize(它还使 UpdateWindowManualResize 直接 return → 不可拖拽),
//      面板宽显式给定: pw = max(基准, uisl 行需求, psnap::demandPrev(title), …);
//      SetNextWindowSize(ImVec2(pw, 高), Always) + SetNextWindowSizeConstraints
//      (X 放开到 [pw..屏宽] 供拖拽, Y 钉死=内容高 —— #15094-2 图层面板反向同构)。
//   2. 行内控件只允许按 avail 填充/裁剪, 一律不得反向撑宽面板。
//   3. "内在需求宽"只由文字/图标实测+固定尺寸得出(与面板宽无关) → 行渲染处
//      noteDemand(w) 登记(buttonRow 已内置), Begin 前 demandPrev(title) 取用 → 无自引用,
//      且需求变化单帧收敛(不是每帧累加 ε)。
//   4. 用户拖宽记忆按 #15094-2 惯例: resizingPrev 让位原生 resize, 拖完记 width(会话期)。
// 行渲染处登记"当前窗口"本帧的内在需求宽(buttonRow/自定义行都可调)
void noteDemand(float w);
// Begin 之前取该窗口上一帧登记的内在需求宽(0=从未登记)
float demandPrev(const char* winName);
// 每帧 UI 末尾调用(renderer.cpp, ImGui::Render 前): 需求桶换帧(prev=cur, cur=0)
void advanceDemand();
// 检测层复用通用 UI 自动化: RPC ui.query 每帧窗口快照(uia::snapshotWindows)暴露所有
// 窗口 name/w/h/flags(+auto_resize), 自动化脚本据此断言"连续 N 次采样宽度不单调增长"
// —— F8 全项目排查(AlwaysAutoResize 共16处)无需新增基础设施。

} // namespace psnap
