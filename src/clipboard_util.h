#pragma once
// ============================================================================
// clipboard_util — 系统剪贴板统一工具 (跨fcc进程复制/粘贴)
//
// - 自定义格式: FCC Wireframes(线框JSON含属性参数) / FCC Image Meta(图像画布偏移)
// - 图像: PNG+CF_DIBV5+CF_DIB 三格式写入, PNG→DIBV5→DIB 读取(透明通道无损)
// - 序列号跟踪: GetClipboardSequenceNumber 判定本进程上次写入后是否被外部
//   (其他fcc进程/其他应用)更新 → 粘贴时"最新复制优先"从系统剪贴板导入
// - OpenClipboard 失败重试(剪贴板被其他进程占用)
// 非Windows平台为空桩(返回false), 调用方无需条件编译
// ============================================================================
#include <cstddef>
#include <cstdint>
#include <vector>

namespace cliputil {

// 自定义剪贴板格式名(RegisterClipboardFormat)
inline constexpr const char *kFmtWireframes = "FCC Wireframes"; // 线框曲线JSON
inline constexpr const char *kFmtImageMeta = "FCC Image Meta";  // 图像画布偏移JSON

// ---- 自定义格式 ----
// 独占写: EmptyClipboard + 写入单一格式; 成功后记录剪贴板序列号
bool writeCustomFormat(const char *name, const void *data, size_t size);
bool readCustomFormat(const char *name, std::vector<uint8_t> &out);
bool hasCustomFormat(const char *name);

// ---- 图像 ----
// RGBA写入系统剪贴板: PNG(透明无损)+CF_DIBV5+CF_DIB(应用兼容)
// +FCC Image Meta(画布偏移, 跨fcc进程粘贴保留原位置)
bool writeImage(const uint8_t *rgba, int w, int h, int offX = 0, int offY = 0);
// 读取图像: PNG → CF_DIBV5 → CF_DIB; offX/offY取自FCC Image Meta(无=0)
bool readImage(std::vector<uint8_t> &rgba, int &w, int &h,
               int *offX = nullptr, int *offY = nullptr);
// 三种图像格式任一可用
bool hasImage();

// ---- 新鲜度 ----
// 系统剪贴板序列号 ≠ 本进程上次成功写入(或本进程从未写入) → true:
// 外部复制了新内容, 粘贴前应从系统剪贴板导入
bool changedSinceOurWrite();

} // namespace cliputil
