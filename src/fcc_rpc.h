#pragma once
// ============================================================================
// fcc_rpc.h — #1815 通用 RPC 分发器
//
// 单一入口: fccRpcDispatch(domain, op, jsonArgs) → JSON 结果字符串
//   domain: "app" / "env" / "particle" / "fbx" / "shader"
//   op:     域内操作名
//   jsonArgs: 参数 JSON 对象字符串(可为 nullptr/"")
//
// 调用方: FccHostApi v30 fcc_rpc(Lua插件) + debug-server POST /rpc/<domain>/<op>
//
// 线程: 任意线程; 返回值指向线程局部静态缓冲(同线程下次调用失效), 调用方
// 必须立即拷贝。错误统一 {"error":"..."}。
// ============================================================================
#include <string>

const char* fccRpcDispatch(const char* domain, const char* op,
                           const char* jsonArgs);

// #1815: app.screenshot 后端(main_dx11.cpp定义) — 请求主线程下一帧Present前
// 回读backbuffer(含ImGui面板)写PNG(路径须ASCII); 任意线程可调
bool fccRequestScreenshot(const std::string& pathUtf8);
