// ============================================================================
// icc — 系统文件关联注册（Windows）
// 在后台线程中异步注册，不阻塞首图显示
// ============================================================================
#pragma once
#include <string>

// 获取 icc.exe 的完整路径（模块加载时缓存一次）
std::string getIccExePath();

// 在后台线程中注册图片文件关联
void registerImageFileAssociationsAsync(const std::string& exePath);

// 在后台线程中注册视频文件关联
void registerVideoFileAssociationsAsync(const std::string& exePath);

// 在后台线程中注册音乐文件关联
void registerMusicFileAssociationsAsync(const std::string& exePath);

// 在后台线程中取消图片文件关联（清除UserChoice，恢复系统默认）
void unregisterImageFileAssociationsAsync();

// 在后台线程中取消视频文件关联
void unregisterVideoFileAssociationsAsync();

// 在后台线程中取消音乐文件关联
void unregisterMusicFileAssociationsAsync();
