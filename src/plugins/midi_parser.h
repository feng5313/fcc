#pragma once
// ============================================================================
// midi_parser.h — Standard MIDI File (SMF) 解析器
//
// 解析 MIDI 文件为音符事件列表，供声浪(AirWave)系统直接分析。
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

// 解析结果
struct MidiFile {
    bool valid = false;
    int format = 0;              // SMF格式: 0=单轨, 1=多轨同步, 2=多轨异步
    int division = 480;          // 每四分音符的tick数
    double duration = 0;         // 总时长（秒）
    std::vector<MidiNote> notes; // 所有音符（按开始时间排序）
};

// 解析 MIDI 文件
// path: UTF-8 编码的文件路径
// 返回解析结果（valid=false 表示解析失败）
MidiFile parseMidiFile(const std::string& path);

// 判断文件是否为 MIDI 文件（按扩展名）
bool isMidiFile(const std::string& path);

} // namespace midi
