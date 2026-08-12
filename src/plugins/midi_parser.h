#pragma once
// ============================================================================
// midi_parser.h — Standard MIDI File (SMF) 解析器
//
// 解析 MIDI 文件为音符事件列表，供声浪(AirWave)系统直接分析。
// 同时提供完整的原始MIDI事件流，供 midiOut 播放器使用。
// 不依赖任何外部库，纯 C++ 实现。
// ============================================================================
#include <string>
#include <vector>
#include <cstdint>

namespace midi {

// 音符事件
struct MidiNote {
    double startTime = 0;   // 开始时间（秒）
    double endTime = 0;     // 结束时间（秒）
    int note = 0;           // 音高 0-127（60=中央C）
    int velocity = 0;       // 力度 1-127
    int channel = 0;        // MIDI通道 0-15
};

// 原始MIDI事件（用于 midiOut 播放）
struct RawMidiEvent {
    double timeSec = 0;       // 绝对时间（秒）
    uint32_t msg = 0;         // MIDI消息（DWORD，可直接用于 midiOutShortMsg）
    // 对于Meta/SysEx事件，msg=0，使用data字段
    std::vector<uint8_t> data; // Meta/SysEx数据（仅用于非通道事件）
    bool isChannel = false;   // 是否为通道消息（可用midiOutShortMsg发送）
};

// 解析结果
struct MidiFile {
    bool valid = false;
    int format = 0;              // SMF格式: 0=单轨, 1=多轨同步, 2=多轨异步
    int division = 480;          // 每四分音符的tick数
    double duration = 0;         // 总时长（秒）
    std::vector<MidiNote> notes; // 所有音符（按开始时间排序，用于声浪分析）
    std::vector<RawMidiEvent> events; // 所有MIDI事件（按时间排序，用于播放）
};

// 解析 MIDI 文件
// path: UTF-8 编码的文件路径
// 返回解析结果（valid=false 表示解析失败）
MidiFile parseMidiFile(const std::string& path);

// 判断文件是否为 MIDI 文件（按扩展名）
bool isMidiFile(const std::string& path);

} // namespace midi
