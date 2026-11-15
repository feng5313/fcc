#pragma once
// ============================================================================
// engine/engine_rpc.h — Node/Entity 引擎通用 JSON RPC 通道
//
// 宿主接线(三方共用同一入口):
//   - host ABI v46: FccHostApi::engine_rpc(op, jsonArgs) → 静态缓冲 JSON
//   - Lua: fcc.node.*(lua_plugin.cpp 经 g_host->engine_rpc)
//   - debug-server: GET/POST /node?(同 op 协议)
//
// 线程: 任意线程可调; 内部经 fcc::mainThreadSync 路由主线程执行
// (§3.5 红线: Node 树仅主线程访问)。
//
// op 协议(参数/返回均为 JSON; 失败统一 {"error": "..."}):
//   classes      {}                          → ["Node", ...]
//   create       {class, name?, parent?, props?} → {id, path}
//   find         {path}                      → {id, className, name, path} | null
//   info         {id|path}                   → 节点详情(含子节点名列表)
//   get          {id|path, key}              → {value}
//   set          {id|path, key, value}       → {ok:true}
//   list_props   {id|path}                   → [{key,label,hint,minV,maxV,...}]
//   list_signals {id|path}                   → ["changed", ...]
//   emit         {id|path, sig, args?}       → {ok:true}
//   on           {id|path, sig}              → {subId}        订阅(事件经 poll_events)
//   off          {subId}                     → {ok:true}
//   poll_events  {}                          → {events:[{subId,id,sig,args}],dropped}
//   destroy      {id|path}                   → {ok:true}
//   rename       {id|path, name}             → {ok:true, path}
//   tree         {path?, depth?}             → 子树 JSON(WorldTree::dumpJson)
// ============================================================================
#include <cstdint>
#include <string>

#include "ui_context.h"   // UiContext(uiDrawAll 参数; ImGuiIO 前置声明, 轻量)

namespace engine {
class Node;               // 前向声明(返回值/参数用)

// 返回静态 thread_local 缓冲(立即拷贝); 任意线程可调。
const char* engineRpcDispatch(const char* op, const char* jsonArgs);

// 引擎自举(主程序 main 早期调用一次): ClassDB 内建注册 + Env 桥观察者安装
// + UI 内建控件注册 + "/world/ui" 宿主创建。
void engineBootstrap();

// UI 域渲染入口(P1): 主循环 ImGui 帧内调用, 深度优先绘制 "/world/ui" 子树
// 的顶层 UiNode。仅主线程(ImGui 帧内)。
void uiDrawAll(UiContext& ctx);

} // namespace engine
