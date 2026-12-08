#pragma once
// ============================================================================
// cursor_cross.h — 十字定位光标(#2299)
//
// 作用: 给大模型一个可视的精准定位标记 — RPC移动/读取坐标, 用于线框、
// 粒子发射位置、图片编辑等场景的目标点指定与核对。
// 坐标系 = 图片像素坐标(左上原点), 与 overlay/editor.draw 一致;
// 渲染时经 缩放+旋转+平移 变换到屏幕(任意旋转角度精确)。
//
// RPC域 "cursor":
//   show  {color?:[r,g,b,a], invert?:bool, line_w?:px, half_len?:px}
//         显示(可选更新样式); invert=黑边白线(任意背景可见)
//   hide  {}
//   set   {x, y}          移动到图片像素坐标
//   move  {dx, dy}        相对移动
//   get   {} → {visible,x,y,...,img_w,img_h,scale}
//
// 线程: rpc任意线程(状态互斥); render仅渲染线程。
// ============================================================================
#include <nlohmann/json.hpp>

namespace engine { class Node; }

namespace cursor_cross {

void render();   // 每帧渲染(渲染线程; ImGui foreground层, 盖在图片与面板上)
bool rpcImpl(const char* op, const nlohmann::json& args, nlohmann::json& out);

// 主线程每帧惰性挂入 "/world/ui/cross"(属性反射 visible/x/y/color/invert/line_w/half_len)
engine::Node* ensureWorldNode();

} // namespace cursor_cross

namespace fccrpc {

// RPC域 "cursor" 分发(show/hide/set/move/get; fccRpcDispatch接入)
bool rpcCursor(const char* op, const nlohmann::json& args, nlohmann::json& out);

} // namespace fccrpc
