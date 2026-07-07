#pragma once
// ============================================================================
// icc — 后台图像预加载器
// 多线程解码管线：提前解码图像到像素缓存中
// ============================================================================

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/// 启动预加载线程池（启动时调用一次，在 GL 初始化之后）
void startPreloader();

/// 停止所有预加载线程（关闭时调用）
void stopPreloader();

/// 将路径加入后台解码队列（去重）
void enqueuePreload(const std::string& path);
