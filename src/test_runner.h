#pragma once
// ============================================================================
// icc — 自动化测试框架：TestAll, DragTest, 截图测试, AutoTest
// ============================================================================

#include <string>

/// FBO 截图自测试（F11）— 保存 PNG
void cvScreenshotTest();

/// 运行 TestAll 状态机（使用 --test-all 时每帧调用）
bool runTestAll(double curTime);

/// 运行 DragTest 状态机（使用 --test-drag 时每帧调用）
bool runDragTest(double curTime);

/// 运行 --shot 模式：保存 FBO 到文件后退出
bool runShotMode(const std::string& shotOut);

/// 运行自动测试模式：打开图片→晃动→分析→退出
void runAutoTest(double curTime);

/// 检查auto-test是否需要回读FBO（用于控制readback频率）
bool autoTestNeedsReadback();

/// 初始化测试运行器状态
void initTestRunner(bool testAll, bool autoTest, bool shotMode);

/// 设置视频测试模式
void setTestVideoMode(bool enabled);

/// 设置PNG图片测试模式
void setTestPngMode(bool enabled);

/// 设置全局启动时间戳（从main入口开始的毫秒数）
void setStartupTimestamp(double ms);

/// 运行视频测试（每帧调用，返回true表示测试完成）
bool runTestVideo(double curTime);

/// 运行PNG图片测试（每帧调用）
void runTestPng(double curTime);

/// 检查调试模式下的自动 CV 测试
void maybeDebugCvTest(double curTime, bool debugMode);
