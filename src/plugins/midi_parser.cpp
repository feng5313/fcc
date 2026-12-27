// ============================================================================
// midi_parser.cpp — Standard MIDI File (SMF) 解析器
//
// 支持 SMF 格式 0/1/2：
//   - 解析 MThd 头部（format / ntrks / division）
//   - 解析 MTrk 轨道的 delta-time + 事件
//   - 提取 Note On/Off 事件（含 velocity=0 的 Note On 视为 Note Off）
//   - 处理 Tempo 变化（Meta 0x51），将 tick 精确换算为秒
//   - 按通道 10 识别打击乐（不影响能量计算，仅标记）
// ============================================================================
#include "crt_safe.h"
#include "midi_parser.h"

#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cmath>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace midi {

// ---- UTF-8 路径转 Windows 宽字符 ----
static bool readFileBytes(const std::string& path, std::vector<uint8_t>& out) {
#ifdef _WIN32
    // UTF-8 → UTF-16 → CreateFileW（支持中文/Unicode路径）
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring ws(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, ws.data(), wlen);

    HANDLE hFile = CreateFileW(ws.c_str(), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        // 兜底: 尝试以UTF-8字节直接打开 (某些系统代码页为UTF-8)
        hFile = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) return false;
    }

    LARGE_INTEGER fileSize;
    GetFileSizeEx(hFile, &fileSize);
    if (fileSize.QuadPart <= 0 || fileSize.QuadPart > (1 << 30)) {
        CloseHandle(hFile);
        return false; // 空文件或超过1GB
    }

    out.resize((size_t)fileSize.QuadPart);
    DWORD bytesRead = 0;
    bool ok = ReadFile(hFile, out.data(), (DWORD)out.size(), &bytesRead, nullptr) &&
              bytesRead == out.size();
    CloseHandle(hFile);
    return ok;
#else
    FILE* f = fcc::fileOpen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return false; }
    out.resize((size_t)sz);
    size_t rd = fread(out.data(), 1, out.size(), f);
    fclose(f);
    return rd == out.size();
#endif
}

// ---- 大端读取 ----
static uint16_t readBE16(const uint8_t* p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}
static uint32_t readBE32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

// ---- 变长 delta-time 读取 ----
// 返回读取的字节数，-1 表示错误
static int readVLQ(const uint8_t* data, size_t size, size_t& pos, uint32_t& out) {
    uint32_t value = 0;
    int nbytes = 0;
    while (pos < size && nbytes < 4) {
        uint8_t b = data[pos++];
        value = (value << 7) | (b & 0x7F);
        nbytes++;
        if (!(b & 0x80)) {
            out = value;
            return nbytes;
        }
    }
    return -1; // 错误：VLQ超过4字节或越界
}

// ---- MIDI 文件解析 ----
MidiFile parseMidiFile(const std::string& path) {
    MidiFile result;

    std::vector<uint8_t> data;
    if (!readFileBytes(path, data) || data.size() < 14)
        return result;

    // ---- MThd 头部 ----
    if (memcmp(data.data(), "MThd", 4) != 0)
        return result;
    uint32_t headerLen = readBE32(data.data() + 4);
    if (headerLen < 6 || data.size() < 14)
        return result;
    result.format = (int)readBE16(data.data() + 8);
    int ntrks = (int)readBE16(data.data() + 10);
    result.division = (int)readBE16(data.data() + 12);
    if (ntrks <= 0 || ntrks > 256)
        return result;

    // division: bit15=0 → 每四分音符tick数; bit15=1 → SMPTE
    int ticksPerQuarter = result.division;
    bool isSmpte = (result.division & 0x8000) != 0;
    if (isSmpte) {
        // SMPTE: 帧率（负数表示丢帧）+ 每帧tick
        int fps = 256 - (result.division >> 8);
        int ticksPerFrame = result.division & 0xFF;
        if (fps <= 0 || ticksPerFrame <= 0)
            return result;
        // 近似转换为每四分音符tick（24 fps 基准，仅用于时长估算）
        ticksPerQuarter = fps * ticksPerFrame;
    }
    if (ticksPerQuarter <= 0)
        return result;

    // ---- 事件收集（每轨独立临时列表，之后合并排序） ----
    struct RawEvent {
        double timeSec;   // 绝对时间（秒）
        int type;         // 0=NoteOn, 1=NoteOff
        int channel;
        int note;
        int velocity;
    };
    std::vector<RawEvent> rawEvents;
    // 同时收集所有通道事件（用于 midiOut 播放）
    std::vector<RawMidiEvent> playEvents;

    // 解析各轨道
    size_t pos = 8 + headerLen; // 第一个 MTrk 位置
    // tempo 为全曲共享（SMF format 1 的 tempo 事件集中在首轨，音符轨不含 tempo；
    // 若每轨重置为默认 120BPM，音符轨时序会按错误速度计算 —— 风主实测 #17605）
    double tempo = 500000.0;    // 当前tempo（微秒/四分音符），默认120BPM
    for (int trk = 0; trk < ntrks && pos + 8 <= data.size(); trk++) {
        // MTrk 块
        if (memcmp(data.data() + pos, "MTrk", 4) != 0)
            break;
        uint32_t trkLen = readBE32(data.data() + pos + 4);
        size_t trkEnd = pos + 8 + trkLen;
        if (trkEnd > data.size())
            trkEnd = data.size();

        size_t p = pos + 8;
        uint32_t tick = 0;           // 当前绝对tick
        double timeSec = 0;          // 当前绝对秒数
        uint8_t runningStatus = 0;   // running status

        while (p < trkEnd) {
            // delta-time
            uint32_t delta;
            int vlqLen = readVLQ(data.data(), trkEnd, p, delta);
            if (vlqLen < 0) break;
            tick += delta;
            // tick → 秒（考虑当前tempo）
            timeSec += (double)delta * tempo / (double)ticksPerQuarter / 1000000.0;

            if (p >= trkEnd) break;
            uint8_t eventByte = data[p++];

            if (eventByte == 0xFF) {
                // ---- Meta 事件 ----
                if (p >= trkEnd) break;
                uint8_t metaType = data[p++];
                uint32_t metaLen = 0;
                int mLen = readVLQ(data.data(), trkEnd, p, metaLen);
                if (mLen < 0 || p + metaLen > trkEnd) break;
                if (metaType == 0x51 && metaLen >= 3) {
                    // Tempo: 3字节微秒/四分音符
                    tempo = (double)((data[p] << 16) | (data[p + 1] << 8) | data[p + 2]);
                    if (tempo < 1.0) tempo = 500000.0;
                }
                p += metaLen;
                runningStatus = 0; // meta事件后running status可能重置（规范不保证）
            } else if (eventByte == 0xF0 || eventByte == 0xF7) {
                // ---- SysEx 事件 ----
                uint32_t sysexLen = 0;
                int sLen = readVLQ(data.data(), trkEnd, p, sysexLen);
                if (sLen < 0 || p + sysexLen > trkEnd) break;
                p += sysexLen;
                runningStatus = 0;
            } else {
                // ---- MIDI 通道事件 ----
                uint8_t status = eventByte;
                if (status & 0x80) {
                    // 有状态字节
                    runningStatus = status;
                } else {
                    // running status：当前字节是第一个数据字节
                    status = runningStatus;
                    if (status == 0) break; // 无running status
                    p--; // 回退，让下面的代码重新读取数据字节
                }

                uint8_t type = status & 0xF0;
                uint8_t channel = status & 0x0F;

                if (type == 0x80 || type == 0x90) {
                    // Note Off / Note On
                    if (p + 1 >= trkEnd) break;
                    uint8_t note = data[p];
                    uint8_t vel = data[p + 1];
                    p += 2;
                    // 收集播放事件
                    playEvents.push_back({timeSec, (DWORD)(status | (note << 8) | (vel << 16)), {}, true});
                    if (type == 0x80 || vel == 0) {
                        // Note Off（或velocity=0的NoteOn）
                        rawEvents.push_back({timeSec, 1, (int)channel, (int)note, 0});
                    } else {
                        rawEvents.push_back({timeSec, 0, (int)channel, (int)note, (int)vel});
                    }
                } else if (type == 0xA0 || type == 0xB0 || type == 0xE0) {
                    // Poly Pressure / Control Change / Pitch Bend: 2数据字节
                    if (p + 1 >= trkEnd) break;
                    uint8_t d1 = data[p], d2 = data[p+1];
                    p += 2;
                    playEvents.push_back({timeSec, (DWORD)(status | (d1 << 8) | (d2 << 16)), {}, true});
                } else if (type == 0xC0 || type == 0xD0) {
                    // Program Change / Channel Pressure: 1数据字节
                    if (p >= trkEnd) break;
                    uint8_t d1 = data[p];
                    p += 1;
                    playEvents.push_back({timeSec, (DWORD)(status | (d1 << 8)), {}, true});
                } else {
                    break; // 未知事件
                }
            }
        }
        pos = trkEnd;
    }

    if (rawEvents.empty())
        return result;

    // ---- 构建音符时间线 ----
    // 将 NoteOn/NoteOff 配对为音符
    // 简单策略：按通道+音高配对最近的 NoteOff
    struct NoteState {
        double start;
        int velocity;
        bool active;
    };
    // 用哈希表跟踪活跃音符：key = channel*128 + note
    static constexpr int MAX_KEY = 16 * 128;
    // 使用vector模拟（MIDI通道数少，直接线性搜索更简单可靠）
    std::vector<RawEvent> activeNoteOns;

    // 先排序（保证时间顺序）
    std::sort(rawEvents.begin(), rawEvents.end(),
              [](const RawEvent& a, const RawEvent& b) {
                  if (a.timeSec != b.timeSec) return a.timeSec < b.timeSec;
                  // NoteOff先于NoteOn（同一时间戳）
                  return a.type > b.type;
              });

    for (const auto& ev : rawEvents) {
        if (ev.type == 0) {
            // Note On
            activeNoteOns.push_back(ev);
        } else {
            // Note Off: 找最近的匹配NoteOn
            int bestIdx = -1;
            double bestTime = -1;
            for (size_t i = 0; i < activeNoteOns.size(); i++) {
                if (activeNoteOns[i].channel == ev.channel &&
                    activeNoteOns[i].note == ev.note &&
                    activeNoteOns[i].timeSec <= ev.timeSec) {
                    if (activeNoteOns[i].timeSec > bestTime) {
                        bestTime = activeNoteOns[i].timeSec;
                        bestIdx = (int)i;
                    }
                }
            }
            if (bestIdx >= 0) {
                const auto& onEv = activeNoteOns[bestIdx];
                MidiNote n;
                n.startTime = onEv.timeSec;
                n.endTime = ev.timeSec;
                n.note = onEv.note;
                n.velocity = onEv.velocity;
                n.channel = onEv.channel;
                // 过滤过短音符（<1ms，可能是噪音）
                if (n.endTime - n.startTime >= 0.001)
                    result.notes.push_back(n);
                activeNoteOns.erase(activeNoteOns.begin() + bestIdx);
            }
        }
    }

    // 未匹配NoteOff的音符：用最长音长兜底（或1秒）
    for (const auto& ev : activeNoteOns) {
        MidiNote n;
        n.startTime = ev.timeSec;
        n.endTime = ev.timeSec + 0.5; // 未关闭音符默认0.5秒
        n.note = ev.note;
        n.velocity = ev.velocity;
        n.channel = ev.channel;
        result.notes.push_back(n);
    }

    // 按开始时间排序
    std::sort(result.notes.begin(), result.notes.end(),
              [](const MidiNote& a, const MidiNote& b) {
                  return a.startTime < b.startTime;
              });

    // 计算总时长
    double maxEnd = 0;
    for (const auto& n : result.notes)
        maxEnd = std::max(maxEnd, n.endTime);
    result.duration = maxEnd;

    // 排序播放事件
    std::sort(playEvents.begin(), playEvents.end(),
              [](const RawMidiEvent& a, const RawMidiEvent& b) {
                  return a.timeSec < b.timeSec;
              });
    result.events = std::move(playEvents);

    result.valid = true;
    return result;
}

// ---- 扩展名判断 ----
bool isMidiFile(const std::string& path) {
    std::string lower;
    lower.reserve(path.size());
    for (char c : path)
        lower.push_back((char)tolower((unsigned char)c));

    // 支持 .mid .midi .rmi .kar（kar是带歌词的MIDI）
    auto endsWith = [](const std::string& s, const char* suffix) {
        size_t sl = strlen(suffix);
        return s.size() >= sl && s.compare(s.size() - sl, sl, suffix) == 0;
    };
    return (endsWith(lower, ".mid") ||
            endsWith(lower, ".midi") ||
            endsWith(lower, ".rmi") ||
            endsWith(lower, ".kar"));
}

} // namespace midi
