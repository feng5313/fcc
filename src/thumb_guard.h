#pragma once
// ============================================================================
// thumb_guard.h — (#15378) 加密 .fcc 缩略图保护
//
// 风主令(#15438): 预览图/系统缩略图不得泄露加密内容:
//  1) 整档加密 fcc(fullEnc/主密码): 缩略图恒为「fcc应用图标+左下角黄色小锁」
//     占位图 — 未解锁、解锁后均如此(GPU采集与CPU解码统一旁路)。
//  2) 图层加密 fcc: 缩略图合成排除加密图层(槽解锁与否均排除)。
//  3) (#15441) 加密设定落盘后立刻重建缩略图(占位毫秒级+touch失效重取)。
//
// 使用方: image_decoder(decodeFileDownsampled 缩略图口径)、thumb_gen_cli
// (--gen-thumb/regenThumbFile)、plugin_host(thumbWorker 预览条落盘)、
// capture_recorder(GPU采集拦截)、photo_editor(保存钩子)。
// ============================================================================
#include <cstdint>
#include <string>
#include <vector>

namespace thumbguard {

// 路径加密类别探测(读磁盘 security.bin, 会话mtime缓存, 线程安全):
//   0 = 非fcc / 未加密
//   1 = 整档加密(fullEnc 或已设主密码) → 占位图
//   2 = 含图层加密槽 → 合成排除加密图层
// path 允许携带 "#pN" 页键(内部剥离)。
int fccEncKind(const std::string& pathUtf8);

// 整档加密占位图: fcc应用图标 + 左下角黄色小锁, 尺寸钳制到 maxDim。
// 失败(图标缺失等)返回 false(调用方回退常规解码)。
bool makeLockedPlaceholder(int maxDim, std::vector<uint8_t>& outRGBA,
                           int& outW, int& outH);

}  // namespace thumbguard
