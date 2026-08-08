#pragma once
// ============================================================================
// fcc Photo Editor — Automated Test Suite
//
// 完整的照片编辑器功能自动化测试，在--auto-test模式下运行：
// 1. 加载测试图片进入编辑器
// 2. 逐项测试所有编辑功能，验证像素正确性
// 3. 输出详细log到 D:\work\fcc\temp\editor_test.log
// 4. 10秒内自动退出
// ============================================================================
#include <string>

namespace editor {

/// 运行编辑器自动化测试
/// 在主循环中每帧调用，内部状态机驱动测试流程
/// 完成后输出log并退出
void runEditorAutoTest();

/// 是否已完成编辑器测试（供主循环检查退出）
bool editorTestDone();

/// 获取测试结果（PASS/FAIL计数）
int editorTestPassCount();
int editorTestFailCount();

} // namespace editor
