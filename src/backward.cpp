// 选择你的依赖库。
//
// 在 GNU/Linux 上，你有几种选择来最大化栈回溯效果。
//
// 默认情况下你获得：
//	- 对象文件名
//	- 函数名
//
// 为了额外增加：
//	- 源文件名
//	- 行号和列号
//	- 源代码片段（假设文件可访问）

// 安装以下某个库后取消注释相应的宏（或者更好的是，在构建系统中
// 添加库检测和宏定义）

// - apt-get install libdw-dev ...
// - g++/clang++ -ldw ...
// #define BACKWARD_HAS_DW 1  // 需要安装 libdw-dev

// - apt-get install binutils-dev ...
// - g++/clang++ -lbfd ...
#ifdef _WIN32
#define BACKWARD_HAS_DBGHELP 1
#else
#define BACKWARD_HAS_BFD 1
#endif

// - apt-get install libdwarf-dev ...
// - g++/clang++ -ldwarf ...
// #define BACKWARD_HAS_DWARF 1

// 无论你选择哪个库来读取调试信息，
// 为了获得更详细的栈回溯，可以使用 libunwind
// - apt-get install libunwind-dev
// - g++/clang++ -lunwind
// #define BACKWARD_HAS_LIBUNWIND 1

// vendored 3rd 头噪音隔离(#3086/G-5): backward.hpp 的 getenv/fopen 触发 C4996
#pragma warning(push)
#pragma warning(disable : 4996)
#include "backward.hpp"
#pragma warning(pop)

// SignalHandling 在 main.cpp 中局部实例化以确保单一生命周期。
// 同时存在全局和局部实例会导致 CRT 清理崩溃，
// 因为它们共享函数局部静态变量（crashed, mtx, cv）。
