// ============================================================================
// tag_reader.cpp — Lightweight music file tag reader for embedded lyrics
//
// Supports:
//   MP3 (ID3v2.2/2.3/2.4): USLT frame (Unsynchronized lyrics/text)
//   FLAC: Vorbis comment LYRICS / UNSYNCEDLYRICS / UNSYNCED LYRICS fields
//   M4A (MP4): 'lyr' atom under 'udta'/'ilst'
//
// This is the read counterpart to tag_writer.cpp.
// Reads directly from file — no mpv dependency, no timing issues.
// ============================================================================

#include "crt_safe.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <cstdint>
#include <algorithm>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// log 输出默认关闭 — 统一走 dbgPrint（受 --debug/--log/--test-all/--auto-test 控制）
#include "../log.h"
#include "../text_encoding.h"  // textTryACP（ID3 encoding=0 系统编码识别）
#define TAG_LOG(fmt, ...) dbgPrint("[TagReader] " fmt "\n", ##__VA_ARGS__)

// ---------------------------------------------------------------------------
// Utility: read entire file into vector (Windows UTF-8 path safe)
// ---------------------------------------------------------------------------
static bool readFileBytes(const std::string& path, std::vector<uint8_t>& out) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wpath[0], wlen);
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD sz = GetFileSize(h, nullptr);
    if (sz == INVALID_FILE_SIZE || sz == 0) { CloseHandle(h); return false; }
    // Limit to 64MB to avoid loading huge files into memory
    if (sz > 64 * 1024 * 1024) { CloseHandle(h); return false; }
    out.resize(sz);
    DWORD read_ = 0;
    BOOL ok = ReadFile(h, out.data(), sz, &read_, nullptr);
    CloseHandle(h);
    return ok && read_ == sz;
#else
    FILE* f = fcc::fileOpen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return false; }
    if (sz > 64L * 1024 * 1024) { fclose(f); return false; }
    out.resize(sz);
    size_t r = fread(out.data(), 1, sz, f);
    fclose(f);
    return r == (size_t)sz;
#endif
}

// ---------------------------------------------------------------------------
// Utility: case-insensitive string comparison
// ---------------------------------------------------------------------------
static bool icaseEqual(const std::string& a, const char* b) {
    size_t blen = strlen(b);
    if (a.size() != blen) return false;
    for (size_t i = 0; i < blen; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
            return false;
    }
    return true;
}

static bool icaseContains(const std::string& s, const char* sub) {
    size_t slen = strlen(sub);
    if (slen > s.size()) return false;
    for (size_t i = 0; i <= s.size() - slen; i++) {
        bool match = true;
        for (size_t j = 0; j < slen; j++) {
            if (tolower((unsigned char)s[i + j]) != tolower((unsigned char)sub[j])) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Utility: decode text from ID3 frame encoding
// encoding: 0=ISO-8859-1, 1=UTF-16 with BOM, 2=UTF-16BE, 3=UTF-8
// ---------------------------------------------------------------------------
static std::string decodeID3Text(const uint8_t* data, size_t len, uint8_t encoding) {
    if (len == 0) return "";

    if (encoding == 3) {
        // UTF-8 — as-is
        return std::string((const char*)data, len);
    }

    if (encoding == 0) {
        // 规范说是 ISO-8859-1，但中文工具普遍把系统编码(GBK/Big5/SJIS)字节塞进
        // encoding=0 帧。先尝试系统 ANSI 代码页（DBCS 结构校验保证只有真正的
        // 双字节序列才命中，纯 Latin-1 文本不受影响），失败再按 Latin-1。
#ifdef _WIN32
        {
            // 仅当存在 >= 0x80 的字节才有歧义，全 ASCII 直接返回
            bool hasHigh = false;
            for (size_t i = 0; i < len; i++)
                if (data[i] >= 0x80) { hasHigh = true; break; }
            if (hasHigh) {
                std::string raw((const char*)data, len);
                std::string acp = textTryACP(raw);
                if (!acp.empty()) return acp;
            }
        }
#endif
        // ISO-8859-1 → convert to UTF-8
        std::string result;
        result.reserve(len * 2);
        for (size_t i = 0; i < len; i++) {
            if (data[i] < 0x80) {
                result += (char)data[i];
            } else {
                // Latin-1 → UTF-8
                result += (char)(0xC0 | (data[i] >> 6));
                result += (char)(0x80 | (data[i] & 0x3F));
            }
        }
        return result;
    }

    // encoding 1 or 2: UTF-16
    // Check for BOM for encoding 1
    if (encoding == 1 && len >= 2) {
        if (data[0] == 0xFF && data[1] == 0xFE) {
            // UTF-16LE with BOM
            data += 2; len -= 2;
            encoding = 1; // LE
        } else if (data[0] == 0xFE && data[1] == 0xFF) {
            // UTF-16BE with BOM
            data += 2; len -= 2;
            encoding = 2; // BE
        }
    }

    // Convert UTF-16 to UTF-8
    std::string result;
    size_t i = 0;
    auto readU16 = [&](size_t pos) -> uint16_t {
        if (encoding == 2) {
            // Big-endian
            return (uint16_t)((data[pos] << 8) | data[pos + 1]);
        } else {
            // Little-endian
            return (uint16_t)(data[pos] | (data[pos + 1] << 8));
        }
    };

    while (i + 1 < len) {
        uint16_t cp = readU16(i);
        i += 2;

        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len) {
            // High surrogate
            uint16_t lo = readU16(i);
            i += 2;
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                uint32_t codepoint = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                // Encode as UTF-8 (4 bytes)
                result += (char)(0xF0 | (codepoint >> 18));
                result += (char)(0x80 | ((codepoint >> 12) & 0x3F));
                result += (char)(0x80 | ((codepoint >> 6) & 0x3F));
                result += (char)(0x80 | (codepoint & 0x3F));
            }
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            // Unexpected low surrogate — skip
        } else if (cp < 0x80) {
            result += (char)cp;
        } else if (cp < 0x800) {
            result += (char)(0xC0 | (cp >> 6));
            result += (char)(0x80 | (cp & 0x3F));
        } else {
            result += (char)(0xE0 | (cp >> 12));
            result += (char)(0x80 | ((cp >> 6) & 0x3F));
            result += (char)(0x80 | (cp & 0x3F));
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
// Read lyrics from MP3 (ID3v2 USLT frames)
// ---------------------------------------------------------------------------
static std::string readMP3Lyrics(const std::vector<uint8_t>& data) {
    // Need at least 10 bytes for ID3v2 header
    if (data.size() < 10) return "";
    if (data[0] != 'I' || data[1] != 'D' || data[2] != '3') return "";

    uint8_t verMajor = data[3];
    // uint8_t verMinor = data[4];
    uint8_t flags = data[5];
    uint32_t tagSize = ((uint32_t)data[6] << 21) |
                       ((uint32_t)data[7] << 14) |
                       ((uint32_t)data[8] << 7) |
                       ((uint32_t)data[9]);

    size_t headerSize = 10;
    size_t totalTagSize = headerSize + tagSize;
    if (verMajor >= 4 && (flags & 0x10)) {
        totalTagSize += 10; // footer
    }

    if (totalTagSize > data.size()) {
        totalTagSize = data.size(); // clamp
    }

    // Skip extended header if present (v2.3/v2.4 flag bit 6)
    size_t pos = headerSize;
    if (flags & 0x40) {
        if (verMajor >= 4) {
            // v2.4: syncsafe size
            if (pos + 4 <= totalTagSize) {
                uint32_t extSize = ((uint32_t)data[pos] << 21) |
                                   ((uint32_t)data[pos+1] << 14) |
                                   ((uint32_t)data[pos+2] << 7) |
                                   ((uint32_t)data[pos+3]);
                pos += 4 + extSize;
            }
        } else {
            // v2.3: normal 32-bit size
            if (pos + 4 <= totalTagSize) {
                uint32_t extSize = ((uint32_t)data[pos] << 24) |
                                   ((uint32_t)data[pos+1] << 16) |
                                   ((uint32_t)data[pos+2] << 8) |
                                   ((uint32_t)data[pos+3]);
                pos += 4 + extSize;
            }
        }
    }

    std::string bestLyrics; // Prefer synced over unsynced

    // Iterate frames
    while (pos + 10 <= totalTagSize) {
        char frameID[5] = {0};
        memcpy(frameID, &data[pos], 4);

        // Check for valid frame ID (uppercase letters/numbers)
        bool validID = true;
        for (int i = 0; i < 4; i++) {
            char c = frameID[i];
            if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
                validID = false;
                break;
            }
        }
        if (!validID || frameID[0] == 0) break;

        uint32_t frameSize;
        if (verMajor >= 4) {
            // v2.4: syncsafe
            frameSize = ((uint32_t)data[pos+4] << 21) |
                        ((uint32_t)data[pos+5] << 14) |
                        ((uint32_t)data[pos+6] << 7) |
                        ((uint32_t)data[pos+7]);
        } else if (verMajor >= 3) {
            // v2.3: normal 32-bit big-endian
            frameSize = ((uint32_t)data[pos+4] << 24) |
                        ((uint32_t)data[pos+5] << 16) |
                        ((uint32_t)data[pos+6] << 8) |
                        ((uint32_t)data[pos+7]);
        } else {
            // v2.2: 3-byte frame ID + 3-byte size
            // Not commonly used, skip
            break;
        }

        if (frameSize == 0) {
            pos += 10; // skip empty frame (padding may follow)
            continue;
        }

        size_t frameDataOffset = pos + 10;
        if (frameDataOffset + frameSize > totalTagSize) break;

        // Check for USLT (Unsynchronized Lyrics)
        if (strcmp(frameID, "USLT") == 0) {
            // USLT frame structure:
            // Text encoding (1 byte)
            // Language (3 bytes)
            // Content descriptor (null-terminated, encoding-dependent)
            // Lyrics text
            const uint8_t* frameData = data.data() + frameDataOffset;
            if (frameSize >= 4) {
                uint8_t encoding = frameData[0];
                // Skip language (3 bytes)
                size_t textStart = 4;
                // Skip content descriptor (find null terminator)
                if (encoding == 1 || encoding == 2) {
                    // UTF-16: double-null terminated
                    while (textStart + 1 < frameSize) {
                        if (frameData[textStart] == 0 && frameData[textStart + 1] == 0) {
                            textStart += 2;
                            break;
                        }
                        textStart += 2;
                    }
                } else {
                    // UTF-8 or ISO-8859-1: single null terminated
                    while (textStart < frameSize) {
                        if (frameData[textStart] == 0) {
                            textStart++;
                            break;
                        }
                        textStart++;
                    }
                }

                if (textStart < frameSize) {
                    size_t lyricsLen = frameSize - textStart;
                    std::string lyrics = decodeID3Text(frameData + textStart, lyricsLen, encoding);
                    // Prefer lyrics with time tags (synced)
                    if (icaseContains(lyrics, "[") || bestLyrics.empty()) {
                        bestLyrics = lyrics;
                    }
                }
            }
        }

        pos = frameDataOffset + frameSize;
    }

    return bestLyrics;
}

// ---------------------------------------------------------------------------
// Read lyrics from FLAC Vorbis comment block
// ---------------------------------------------------------------------------
static std::string readFLACLyrics(const std::vector<uint8_t>& data) {
    // FLAC structure: "fLaC" marker + metadata blocks
    if (data.size() < 4 || data[0] != 'f' || data[1] != 'L' ||
        data[2] != 'a' || data[3] != 'C') {
        return "";
    }

    size_t pos = 4;
    bool lastBlock = false;

    while (!lastBlock && pos + 4 <= data.size()) {
        uint8_t blockType = data[pos] & 0x7F;
        lastBlock = (data[pos] & 0x80) != 0;
        uint32_t blockLen = ((uint32_t)data[pos + 1] << 16) |
                            ((uint32_t)data[pos + 2] << 8) |
                            ((uint32_t)data[pos + 3]);

        if (pos + 4 + blockLen > data.size()) break;

        if (blockType == 4) {
            // VORBIS_COMMENT block
            const uint8_t* blockData = data.data() + pos + 4;
            size_t blockEnd = (size_t)blockLen;

            if (blockEnd < 4) { pos += 4 + blockLen; continue; }

            // Vendor string (length-prefixed, 4-byte LE)
            uint32_t vendorLen = *(uint32_t*)(blockData);
            size_t cpos = 4 + vendorLen;
            if (cpos + 4 > blockEnd) { pos += 4 + blockLen; continue; }

            // Comment count
            uint32_t commentCount = *(uint32_t*)(blockData + cpos);
            cpos += 4;

            std::string syncedLyrics, unsyncedLyrics;

            for (uint32_t i = 0; i < commentCount && cpos + 4 <= blockEnd; i++) {
                uint32_t cLen = *(uint32_t*)(blockData + cpos);
                cpos += 4;
                if (cpos + cLen > blockEnd) break;

                std::string comment((const char*)(blockData + cpos), cLen);
                cpos += cLen;

                // Find '=' separator
                size_t eqPos = comment.find('=');
                if (eqPos == std::string::npos) continue;

                std::string key = comment.substr(0, eqPos);
                std::string value = comment.substr(eqPos + 1);

                // Check if key contains "LYRIC" (case-insensitive)
                if (icaseContains(key, "LYRIC")) {
                    // Prefer synced lyrics (with [mm:ss.xx] timestamps)
                    if (icaseContains(value, "[") || syncedLyrics.empty()) {
                        if (syncedLyrics.empty()) syncedLyrics = value;
                    }
                    if (unsyncedLyrics.empty()) unsyncedLyrics = value;
                }

                // Also check UNSYNCEDLYRICS and UNSYNCED LYRICS
                if (icaseEqual(key, "UNSYNCEDLYRICS") ||
                    icaseEqual(key, "UNSYNCED LYRICS")) {
                    if (unsyncedLyrics.empty()) unsyncedLyrics = value;
                }
            }

            // Prefer synced lyrics, fall back to unsynced
            if (!syncedLyrics.empty()) return syncedLyrics;
            return unsyncedLyrics;
        }

        pos += 4 + blockLen;
    }

    return "";
}

// ---------------------------------------------------------------------------
// Read lyrics from M4A/MP4 ('lyr' atom)
// ---------------------------------------------------------------------------
static std::string readM4ALyrics(const std::vector<uint8_t>& data) {
    // MP4 atom structure: 4-byte size + 4-byte type
    // We need to find: moov > udta > ilst > ©lyr (0xA96C7972)
    // This is a simplified recursive atom parser

    struct AtomPos {
        size_t start;
        size_t end;
    };

    auto findAtom = [](const uint8_t* data, size_t start, size_t end,
                       const char* type) -> AtomPos {
        size_t pos = start;
        while (pos + 8 <= end) {
            uint32_t size = ((uint32_t)data[pos] << 24) |
                            ((uint32_t)data[pos + 1] << 16) |
                            ((uint32_t)data[pos + 2] << 8) |
                            ((uint32_t)data[pos + 3]);
            if (size < 8) break;
            if (pos + size > end) break;

            char atomType[5] = {0};
            memcpy(atomType, data + pos + 4, 4);

            if (memcmp(atomType, type, 4) == 0) {
                return {pos + 8, pos + size};
            }
            pos += size;
        }
        return {0, 0};
    };

    const uint8_t* d = data.data();
    size_t total = data.size();

    // Find 'moov'
    auto moov = findAtom(d, 0, total, "moov");
    if (moov.end == 0) return "";

    // Find 'udta' inside moov
    auto udta = findAtom(d, moov.start, moov.end, "udta");
    if (udta.end == 0) return "";

    // Find 'ilst' inside udta (sometimes directly under moov)
    auto ilst = findAtom(d, udta.start, udta.end, "ilst");
    if (ilst.end == 0) {
        ilst = findAtom(d, moov.start, moov.end, "ilst");
    }
    if (ilst.end == 0) return "";

    // Find '©lyr' inside ilst (atom type = 0xA9 6C 79 72)
    // The © character is 0xA9 in MacRoman/Latin-1
    char lyrType[4] = {(char)0xA9, 'l', 'y', 'r'};
    auto lyr = findAtom(d, ilst.start, ilst.end, lyrType);
    if (lyr.end == 0) return "";

    // Inside ©lyr atom, there's a 'data' sub-atom
    auto dataAtom = findAtom(d, lyr.start, lyr.end, "data");
    if (dataAtom.end == 0) return "";

    // 'data' atom: 4-byte flags + 4-byte reserved + text data
    if (dataAtom.start + 8 > dataAtom.end) return "";
    size_t textStart = dataAtom.start + 8;
    size_t textLen = dataAtom.end - textStart;
    if (textLen == 0) return "";

    // Assume UTF-8 (MP4 standard for text atoms with flags=1)
    return std::string((const char*)(d + textStart), textLen);
}

// ---------------------------------------------------------------------------
// Main entry: read embedded lyrics from a music file
// Returns empty string if no embedded lyrics found.
// formatChecked: set to true if the file format was recognized and parsed
//                (even if no lyrics found). False = format not supported.
// ---------------------------------------------------------------------------
std::string readEmbeddedLyrics(const std::string& musicPath, bool* formatChecked) {
    if (formatChecked) *formatChecked = false;

    if (musicPath.empty()) return "";

    // Get extension (lowercase)
    std::string ext;
    size_t dotPos = musicPath.rfind('.');
    if (dotPos != std::string::npos) {
        ext = musicPath.substr(dotPos);
        for (auto& c : ext) c = (char)tolower((unsigned char)c);
    }

    // Read file
    std::vector<uint8_t> fileData;
    if (!readFileBytes(musicPath, fileData)) {
        TAG_LOG("Failed to read file: %s", musicPath.c_str());
        return "";
    }

    std::string lyrics;
    bool formatSupported = true;

    if (ext == ".flac") {
        lyrics = readFLACLyrics(fileData);
    } else if (ext == ".mp3") {
        lyrics = readMP3Lyrics(fileData);
    } else if (ext == ".m4a" || ext == ".mp4") {
        lyrics = readM4ALyrics(fileData);
    } else if (ext == ".ogg" || ext == ".oga") {
        // OGG Vorbis: Vorbis comment is inside OGG pages
        // Try to find Vorbis comment data by scanning for the pattern
        // \x03vorbis followed by vendor string
        for (size_t i = 0; i + 7 < fileData.size(); i++) {
            if (fileData[i] == 0x03 &&
                fileData[i+1] == 'v' && fileData[i+2] == 'o' &&
                fileData[i+3] == 'r' && fileData[i+4] == 'b' &&
                fileData[i+5] == 'i' && fileData[i+6] == 's') {
                // Found Vorbis comment header
                // Parse it similarly to FLAC
                const uint8_t* blockData = fileData.data() + i + 7;
                size_t avail = fileData.size() - i - 7;
                if (avail < 4) break;
                uint32_t vendorLen = *(uint32_t*)(blockData);
                size_t cpos = 4 + vendorLen;
                if (cpos + 4 > avail) break;
                uint32_t commentCount = *(uint32_t*)(blockData + cpos);
                cpos += 4;

                std::string synced, unsynced;
                for (uint32_t j = 0; j < commentCount && cpos + 4 <= avail; j++) {
                    uint32_t cLen = *(uint32_t*)(blockData + cpos);
                    cpos += 4;
                    if (cpos + cLen > avail) break;
                    std::string comment((const char*)(blockData + cpos), cLen);
                    cpos += cLen;
                    size_t eqPos = comment.find('=');
                    if (eqPos == std::string::npos) continue;
                    std::string key = comment.substr(0, eqPos);
                    std::string value = comment.substr(eqPos + 1);
                    if (icaseContains(key, "LYRIC")) {
                        if (icaseContains(value, "[") || synced.empty())
                            synced = value;
                        if (unsynced.empty()) unsynced = value;
                    }
                    if (icaseEqual(key, "UNSYNCEDLYRICS") ||
                        icaseEqual(key, "UNSYNCED LYRICS")) {
                        if (unsynced.empty()) unsynced = value;
                    }
                }
                lyrics = !synced.empty() ? synced : unsynced;
                break;
            }
        }
    } else {
        formatSupported = false;
    }

    if (formatChecked) *formatChecked = formatSupported;

    if (!lyrics.empty()) {
        TAG_LOG("Found embedded lyrics (%zu bytes) in %s", lyrics.size(), ext.c_str());
    }

    return lyrics;
}
