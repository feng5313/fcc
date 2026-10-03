#pragma once
// ============================================================================
// sfx_file.h — 通用文件音频播放 (audio域: WAV/OGG/MID → XAudio2/midiOut)
//
// 用途: Lua扩展与debug-server共用的音频播放API。
//   - WAV: RIFF PCM16 直接内存解析(快, play内联完成)
//   - OGG: stb_vorbis worker线程异步解码(慢, 完成后自动开播; 同path缓存)
//   - MID: SMF→midiOut(GS Wavetable)异步播放(#9602; 进程单MIDI通道,
//     与媒体播放器经命名互斥量Local\fcc_midi_out仲裁, 被占=优雅放弃)
//   - 通道模型: 每次play=一个通道(id>0), stop/音量按id; 循环通道不自动回收
// 线程安全: 全部接口任意线程调用(内部互斥)。
// 路径解析: 相对路径基于exe目录(扩展资产与exe同布局, 不受cwd影响)。
// ============================================================================
#include <string>
#include <vector>

namespace fccaudio {

struct ChannelInfo {
    int id = 0;
    std::string path;
    float volume = 1.0f;
    bool loop = false;
    bool playing = false;   // false=解码中或已被stop
    bool midi = false;      // MIDI通道(midiOut; 与XAudio通道并存)
    double pos = -1.0;      // MIDI: 当前播放位置(秒); XAudio通道恒-1
    double duration = 0.0;  // MIDI: 曲长(秒)
};

// XAudio2懒初始化(首次play自动调; 显式调可预热)
bool ensure();

// 播放: 返回通道id>0; OGG未解码时占位返回, 解码完成自动开播; 0=失败
// .mid/.midi/.rmi/.kar按扩展名自动走MIDI通道(play透明分发)
int play(const char* path, float volume = 1.0f, bool loop = false);

// MIDI显式入口(同play语义; 单通道: 新播放作废旧播放)
int playMidi(const char* path, float volume = 1.0f, bool loop = false);

void stop(int id);          // id<=0 = 全部
void stopAll();
bool setVolume(int id, float volume);   // id<=0 = 所有通道
void setMasterVolume(float v);          // 总音量 0~1
float masterVolume();

std::vector<ChannelInfo> channels();    // 含自动回收已结束的非循环通道
bool ready();

// ---- 3D空间化(2D声像pan+距离衰减; 坐标=调用方自定义世界系, 如画布像素) ----
// 模型: att = refDist / (refDist + rolloff*max(0, dist-refDist)) (OpenAL式);
//       pan = clamp((x-lx)/panRange, -1, 1) → 等功率声像近似(侧向整体
//       弱化, 实测本机 XAudio2 2.9 播放中 per-channel API 会崩, 仅用
//       SetVolume); 距离衰减(3D音效主要感知)完整保留。非空间化通道不受影响。
struct SpatialListener {
    float x = 0, y = 0;         // 听者位置
    float refDist = 100.0f;     // 参考距离(内不衰减)
    float rolloff = 1.0f;       // 衰减率(0=不衰减)
    float panRange = 400.0f;    // 全右声像距离(|dx|>=panRange → pan=±1)
};
// 定位播放: 声源位于(x,y), 衰减/声像随听者实时(后续可updatePos移动)
int playAt(const char* path, float volume, bool loop, float x, float y);
// 内存PCM定位播放(#2077烟花3D): 不走文件/缓存; pcm须在播放期间保持有效
// (调用方常驻缓冲; 非循环通道播完自动回收). channels=1|2, rate=采样率.
int playPcm(const int16_t* pcm, size_t nSamples, int channels, int sampleRate,
            float volume, bool loop, float x, float y);
// 移动已有声源(重算衰减/声像; 解码中的通道生效于开播时)
bool updatePos(int id, float x, float y);
// 换听者/衰减参数(自动刷新全部已定位声源)
void setListener(const SpatialListener& sl);
SpatialListener listener();

void shutdown();

} // namespace fccaudio
