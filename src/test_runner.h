#pragma once
// ============================================================================
// icc — 自动化测试框架：TestAll, DragTest, OpenCV 截图测试
// ============================================================================

#include <string>

/// OpenCV FBO 截图自测试（F11）
void cvScreenshotTest();

/// 运行 TestAll 状态机（使用 --test-all 时每帧调用）
/// 测试完成时返回 true。
bool runTestAll(double curTime);

/// 运行 DragTest 状态机（使用 --test-drag 时每帧调用）
/// 测试完成时返回 true。
bool runDragTest(double curTime);

/// 运行 --shot 模式：保存 FBO 到文件后退出
/// 截图保存完毕且程序应退出时返回 true。
bool runShotMode(const std::string& shotOut);

/// 运行自动测试模式：每 500ms 切换图像
void runAutoTest(double curTime);

/// 初始化测试运行器状态
void initTestRunner(bool testAll, bool autoTest, bool shotMode);

/// 检查调试模式下的自动 CV 测试
void maybeDebugCvTest(double curTime, bool debugMode);
