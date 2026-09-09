#pragma once
// ============================================================================
// image_bgm.h — 图片背景音乐播放器 (#8523)
//
// 图片参数面板“设置”类别可为每张图片指定背景音乐；打开图片时若路径
// 存在则以设定音量循环播放，切到无背景音乐的媒体时停止。
//
// 实现: Media Foundation SourceReader 流式解码 → XAudio2 SourceVoice 播放。
//  - 工作线程内完成 COM/MF/XAudio2 初始化与流式读取，主线程零阻塞；
//  - 循环播放: reader 读到 EOF 时重建 SourceReader 回到文件头(队列内保持
//    >1s 已解码音频跑道, 重建耗时长于跑道才会出现接缝)；
//  - 音量: IXAudio2SourceVoice::SetVolume(0~1, 线程安全), 面板滑条实时生效；
//  - 缓冲生命周期: 解码块存于 deque(上限12块≈2.4s), 播放中数据不会被释放。
// 与 firework_sfx 独立(各自持有 XAudio2 实例, 同进程多实例合法)。
// ============================================================================
#include <string>

namespace bgm {

/// 播放 utf8 路径音乐(循环, 音量0~1)。已在播同一路径时仅更新音量。
void play(const std::string &utf8Path, float volume01);

/// 停止播放并释放资源(阻塞至工作线程退出, 一般<50ms)。
void stop();

/// 实时设置音量(0~1); 未播放时记录, 下次play生效。
void setVolume(float volume01);

/// 当前正在播放(或正在启动)的路径; 未播放返回空串。
std::string currentPath();

} // namespace bgm
