#pragma once
// ============================================================================
// fcc — 版本号与构建信息
// 版本号由 fcc_version_gen.cpp (CMake 自动生成) 提供，
// 仅该文件受版本变化影响，避免全量重编译。
// 所有代码通过 FCC_VERSION_STR 宏获取版本号字符串。
// ============================================================================

extern const char g_fcc_version[];      // "1.2.013"（build 段固定 3 位零填充）
extern const char g_fcc_build_type[];   // "Release" / "RelWithDebInfo" / ...
extern const char g_fcc_build_date[];   // SOURCE_DATE_EPOCH 派生(空=用 __DATE__)
extern const char g_fcc_build_time[];   // SOURCE_DATE_EPOCH 派生(空=用 __TIME__)

// 兼容宏接口：调用方代码无需修改
#define FCC_VERSION_STR   g_fcc_version
#define FCC_BUILD_TYPE    g_fcc_build_type
#define FCC_BUILD_DATE    (g_fcc_build_date[0] ? g_fcc_build_date : __DATE__)
#define FCC_BUILD_TIME    (g_fcc_build_time[0] ? g_fcc_build_time : __TIME__)
