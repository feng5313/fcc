#pragma once
// ============================================================================
// fcc — 版本号与构建信息
// 版本号由 fcc_version_gen.cpp (CMake 自动生成) 提供，
// 仅该文件受版本变化影响，避免全量重编译。
// 所有代码通过 FCC_VERSION_STR 宏获取版本号字符串。
// ============================================================================

extern const char g_fcc_version[];      // "1.2.13"
extern const char g_fcc_build_type[];   // "Release" / "RelWithDebInfo" / ...
extern const char g_fcc_build_id[];     // "<git-hash> <build-stamp>" — 唯一构建标识

// 兼容宏接口：调用方代码无需修改
#define FCC_VERSION_STR   g_fcc_version
#define FCC_BUILD_TYPE    g_fcc_build_type
#define FCC_BUILD_DATE    __DATE__
#define FCC_BUILD_TIME    __TIME__
#define FCC_BUILD_ID      g_fcc_build_id
