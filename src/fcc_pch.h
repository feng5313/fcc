// ============================================================================
// #2913 序4 (docs/refine1.md §2-4): fcc 主目标预编译头
// ----------------------------------------------------------------------------
// src 内直查包含计数：windows.h 122 文件、imgui.h 42、nlohmann/json.hpp 43、
// d3d11.h 18 —— 这批头部在 fcc 的 ~150 个 C++ TU 里被反复完整解析，编译一次
// 进 cmake_pch.pch 即消除重复前端开销。收益以全量编译时长前后对比衡量（见
// commit message），不预设数字。
//
// 宏与既有源文件保持一致：WIN32_LEAN_AND_MEAN 是全部 fcc TU 的既有约定
// （不拉 winsock.h，winsock2.h 由 debug_server/net_rpc/net_http 自行包含）；
// _WIN32_WINNT=0x0A00 与 crash_report/net_http/screenshot_tool/fcc_uninstaller
// 的显式取值相同，现代 SDK 默认亦为 0x0A00 → 行为零变化。NOMINMAX 由
// CMake add_compile_definitions 全局提供。
//
// 仅收录系统/第三方重头：项目头不进 PCH（避免隐式 include 掩盖缺失依赖、
// 以及宏时序差异）。C 源(miniz)不参与 PCH —— target_precompile_headers 用
// $<$<COMPILE_LANGUAGE:CXX>:...> 限定。
// ============================================================================
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
// WIN32_LEAN_AND_MEAN 不再拉 shellapi.h；ShellExecuteW/CommandLineToArgvW 等
// 本就在多处使用(wish_ui.cpp 直接靠 windows.h 取 ShellExecuteW)，显式补回，
// 保持与升 PCH 前一致的可见符号集合。
#include <shellapi.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <memory>

// imgui 数学运算符：10 个源(main_dx11/renderer/editor/editor_ui/music/video
// 面板/softbody×2/screenshot_tool/ui_automation)本就在 include 前定义它，
// src 内无自定义 ImVec2/ImVec4 operator → PCH 统一提供是等价超集。
// imgui_internal.h 要求该宏「在 include imgui.h 之前」生效，否则 C1189。
#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif

// imgui.h 走 imgui 目标的 PUBLIC include 目录；json.hpp 走 nlohmann_json::nlohmann_json
#include "imgui.h"
#include <nlohmann/json.hpp>
