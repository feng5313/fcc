#pragma once
// ============================================================================
// vendored_stb_write.h — vendored 3rd 头噪音隔离（#3086 / docs/refine1.md G-5）
//
// stb_image_write.h(776) 内部 sprintf 触发 MSVC C4996（CRT 弃用策略）。
// 3rd 为 submodule 不可修改；所有 TU 统一经本包装头包含，pragma 单点降噪。
// ============================================================================
#pragma warning(push)
#pragma warning(disable : 4996)  // stb 内部 sprintf(CRT 弃用)
#include "stb_image_write.h"
#pragma warning(pop)
