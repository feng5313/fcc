// ============================================================================
// ui_automation.h — 通用 ImGui UI 自动化 (debug-server ui域扩展)
//
// 零硬编码: 不感知任何面板/控件类型。
//   查询 = 每帧窗口树快照(名称/rect/flags/hover/focus — imgui_internal 只读);
//   操作 = ImGui 官方 io 事件队列注入(AddMousePosEvent/AddMouseButtonEvent/
//          AddKeyEvent/AddInputCharactersUTF8/AddMouseWheelEvent) — 纯程序内
//          事件, 不碰 OS 键鼠(物理输入零干扰), 任何窗口任何控件通吃。
//
// 接线(主线程渲染循环, renderer.cpp):
//   pumpEvents()      — ImGui::NewFrame 前每帧: 事件脚本按时序发射进 io
//   snapshotWindows() — ImGui::Render 前每帧: g.Windows 快照
//   injectingMouse()  — 有未完成的注入按键脚本时为 true (renderer 物理键
//                       态校正块跳过, 防补发 release 打断注入的按住/拖动)
//
// RPC (fcc_rpc.cpp rpcUi 分派, 任意线程):
//   op "query"  → {windows:[{name,id,x,y,w,h,collapsed,popup,child,tooltip,
//                            hovered,focused}], io:{mouse,want_text,
//                            hovered_window,focused_window,display}}
//   op "input"  → 动作对象或数组(顺序脚本):
//     {click:{x,y}}        单击(注入帧序列: move+down → up)
//     {dblclick:{x,y}}     双击
//     {move:{x,y}}         移动(hover探针: 配合query读hovered_window)
//     {drag:{from:[x,y],to:[x,y],frames:N}}  按住拖动(默认15帧插值)
//     {wheel:{x,y,dy,dx}}  滚轮
//     {key:"ctrl+a"}       按键/组合(enter/esc/tab/字母/数字/f1..f12/方向...)
//     {text:"字符串"}       UTF-8文本输入(先click聚焦文本框)
//   返回 {ok, frames=脚本总帧数}; 坐标域=ImGui io(=渲染像素,同/screenshot)
// ============================================================================
#pragma once

#include <nlohmann/json.hpp>

namespace uia {

// 主线程每帧 ImGui::NewFrame 前调用 — 发射到期注入事件
void pumpEvents();

// 主线程每帧 ImGui::Render 前调用 — 窗口树/io 快照
void snapshotWindows();

// 注入按键脚本执行中(物理键态校正块应跳过)
bool injectingMouse();

// debug-server ui 域分派: op = "query" | "input"; 任意线程安全
bool rpc(const char *op, const nlohmann::json &args, nlohmann::json &out);

}  // namespace uia
