#pragma once
#include <string>
#include <cstdint>

struct GLFWwindow;

// ============================================================================
// --auto-test: 图片浏览器自动验收
//
// 测试目标:
//   1. list_files: 目录扫描正确性（图片文件 + 子目录识别）
//   2. request_thumbnail + poll_thumbnail: 异步缩略图解码管线
//   3. 缩略图纹理有效性 (texId>0, w>0, h>0)
//   4. free_thumbnail: 释放无崩溃
//   5. Lua插件加载验证
//   6. 性能: 全流程时间
//
// 用法: fcc.exe --auto-test
// ============================================================================

void initTestRunner(bool autoTest);
void runAutoTest(double curTime);
void runAutoTestPostRender(double curTime);

// Screenshot mode: save FBO to BMP file
bool runShotMode(const std::string& shotOut);
