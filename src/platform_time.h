#pragma once
// ============================================================================
// fcc — 跨后端兼容层
// DX11 模式下替代 GLFW 时间和 GL 纹理函数
// ============================================================================
#include <cstdint>

#ifdef FCC_USE_DX11
// DX11 模式：不需要 imgui_impl_opengl3_loader.h
// 提供时间函数替代 glfwGetTime()
double platformGetTime();
#else
// OpenGL 模式：直接使用 glfwGetTime
#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>
inline double platformGetTime() { return glfwGetTime(); }
#endif
