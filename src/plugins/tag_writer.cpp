// ============================================================================
// tag_writer.cpp — Lightweight music file tag writer for embedded lyrics
//
// Supports:
//   MP3 (ID3v2.3/2.4): USLT frame (Unsynchronized lyrics/text)
//   FLAC: Vorbis comment LYRICS field
//   OGG (Vorbis): Vorbis comment LYRICS field
//   M4A (MP4): inline atom 'lyr' (limited support via ffmpeg fallback)
//
// Design: in-place file modification where possible, temp-file + rename for safety
// ============================================================================

#include "crt_safe.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <cstdint>
#include <algorithm>
#include <fstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// Log via printf (this is compiled into the plugin DLL)
// log 输出默认关闭 — 统一走 dbgPrint（受 --debug/--log/--test-all/--auto-test 控制）
#include "../log.h"
#define TAG_LOG(fmt, ...) dbgPrint("[TagWriter] " fmt "\n", ##__VA_ARGS__)

// ---------------------------------------------------------------------------
// Utility: read entire file into vector
// ---------------------------------------------------------------------------
static bool readFile(const std::string& path, std::vector<uint8_t>& out) {
#ifdef _WIN32
    // UTF-8 → UTF-16 for path
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wpath[0], wlen);
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD sz = GetFileSize(h, nullptr);
    if (sz == INVALID_FILE_SIZE || sz == 0) { CloseHandle(h); return false; }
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
    out.resize(sz);
    size_t r = fread(out.data(), 1, sz, f);
    fclose(f);
    return r == (size_t)sz;
#endif
}

// ---------------------------------------------------------------------------
// Utility: write vector to file (atomic via temp + rename on Windows)
// ---------------------------------------------------------------------------
static bool writeFile(const std::string& path, const std::vector<uint8_t>& data) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wpath[0], wlen);

    // Strategy 1: Write to temp file then rename (atomic, preferred)
    std::wstring wtemp = wpath + L".tmp_write";
    HANDLE h = CreateFileW(wtemp.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        BOOL ok = WriteFile(h, data.data(), (DWORD)data.size(), &written, nullptr);
        CloseHandle(h);
        if (ok && written == (DWORD)data.size()) {
            if (MoveFileExW(wtemp.c_str(), wpath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                return true;
            }
            // MoveFileEx failed (file locked by mpv during playback)
            TAG_LOG("MoveFileEx failed (err=%lu), trying direct write", GetLastError());
        }
        DeleteFileW(wtemp.c_str());
    }

    // Strategy 2: Direct overwrite (works if mpv opened with FILE_SHARE_WRITE)
    // Open with FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE to coexist with mpv
    h = CreateFileW(wpath.c_str(), GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        TAG_LOG("Direct write also failed (err=%lu)", GetLastError());
        return false;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(h, data.data(), (DWORD)data.size(), &written, nullptr);
    CloseHandle(h);
    if (!ok || written != (DWORD)data.size()) {
        TAG_LOG("WriteFile failed (err=%lu)", GetLastError());
        return false;
    }
    TAG_LOG("Direct write succeeded (%zu bytes)", data.size());
    return true;
#else
    FILE* f = fcc::fileOpen(path.c_str(), "wb");
    if (!f) return false;
    size_t w = fwrite(data.data(), 1, data.size(), f);
    fclose(f);
    return w == data.size();
#endif
}

// ---------------------------------------------------------------------------
// ID3v2: Create USLT frame bytes
// Frame ID: "USLT"
// The frame uses syncsafe integer encoding for size (4 bytes, each byte 7 bits)
// ---------------------------------------------------------------------------
static std::vector<uint8_t> makeUSLTFrame(const std::string& lyrics) {
    // USLT frame structure:
    // Text encoding (1 byte): 0=ISO-8859-1, 1=UTF-16, 2=UTF-16BE, 3=UTF-8
    // Language (3 bytes): "eng" or "chi"
    // Content descriptor (0x00 for empty, or encoding-dependent)
    // Lyrics text
    std::vector<uint8_t> frameData;
    // Use UTF-8 encoding (3)
    frameData.push_back(0x03);
    // Language: "eng"
    frameData.push_back('e'); frameData.push_back('n'); frameData.push_back('g');
    // Empty content descriptor (just null terminator for UTF-8)
    frameData.push_back(0x00);
    // Lyrics text (UTF-8)
    frameData.insert(frameData.end(), lyrics.begin(), lyrics.end());

    // Build complete frame: "USLT" + syncsafe size + flags(2) + data
    std::vector<uint8_t> frame;
    // Frame ID
    frame.push_back('U'); frame.push_back('S'); frame.push_back('L'); frame.push_back('T');
    // Syncsafe size (4 bytes, 7 bits each)
    uint32_t sz = (uint32_t)frameData.size();
    frame.push_back((sz >> 21) & 0x7F);
    frame.push_back((sz >> 14) & 0x7F);
    frame.push_back((sz >> 7) & 0x7F);
    frame.push_back(sz & 0x7F);
    // Flags
    frame.push_back(0x00); frame.push_back(0x00);
    // Data
    frame.insert(frame.end(), frameData.begin(), frameData.end());
    return frame;
}

// Convert normal integer to syncsafe (4 bytes)
static std::vector<uint8_t> toSyncsafe(uint32_t val) {
    return {
        (uint8_t)((val >> 21) & 0x7F),
        (uint8_t)((val >> 14) & 0x7F),
        (uint8_t)((val >> 7) & 0x7F),
        (uint8_t)(val & 0x7F)
    };
}

// ---------------------------------------------------------------------------
// Write embedded lyrics into MP3 file (ID3v2 USLT frame)
// ---------------------------------------------------------------------------
static bool writeMP3Lyrics(const std::string& path, const std::string& lyrics) {
    std::vector<uint8_t> fileData;
    if (!readFile(path, fileData)) {
        TAG_LOG("Failed to read MP3 file: %s", path.c_str());
        return false;
    }

    // Build USLT frame
    auto usltFrame = makeUSLTFrame(lyrics);

    // Check for existing ID3v2 tag
    bool hasID3v2 = (fileData.size() >= 10 &&
                     fileData[0] == 'I' && fileData[1] == 'D' && fileData[2] == '3');

    if (hasID3v2) {
        // Parse existing ID3v2 header
        // Bytes 0-2: "ID3"
        // Byte 3-4: version major.minor (e.g., 03 00 = v2.3)
        // Byte 5: flags
        // Bytes 6-9: syncsafe size of tag (excluding header)
        uint8_t verMajor = fileData[3];
        // uint8_t verMinor = fileData[4];
        uint8_t flags = fileData[5];
        uint32_t tagSize = ((uint32_t)fileData[6] << 21) |
                           ((uint32_t)fileData[7] << 14) |
                           ((uint32_t)fileData[8] << 7) |
                           ((uint32_t)fileData[9]);

        size_t headerSize = 10;
        // v2.3 uses header(10) + potentially footer
        // Total tag = header(10) + tagSize + (v2.4 footer if flag bit 4 set)
        size_t totalTagSize = headerSize + tagSize;
        if (verMajor >= 4 && (flags & 0x10)) {
            totalTagSize += 10; // footer
        }

        // Find and remove existing USLT frames
        // We upgrade v2.3 → v2.4 so syncsafe frame size encoding is consistent
        std::vector<uint8_t> newTag;
        newTag.insert(newTag.end(), fileData.begin(), fileData.begin() + headerSize);
        // Upgrade to v2.4.0 if currently v2.3
        if (verMajor < 4) {
            newTag[3] = 0x04; // major version
            newTag[4] = 0x00; // minor version
            // Clear unsynchronisation flag (bit 7) — v2.4 uses per-frame flags
            newTag[5] &= 0x7F;
        }

        size_t pos = headerSize;
        while (pos + 10 <= totalTagSize) {
            // Read frame header
            char frameID[5] = {0};
            memcpy(frameID, &fileData[pos], 4);
            if (frameID[0] == 0) break; // padding or end

            uint32_t frameSize;
            if (verMajor >= 4) {
                // Syncsafe
                frameSize = ((uint32_t)fileData[pos+4] << 21) |
                            ((uint32_t)fileData[pos+5] << 14) |
                            ((uint32_t)fileData[pos+6] << 7) |
                            ((uint32_t)fileData[pos+7]);
            } else {
                // v2.3: normal 4-byte big-endian
                frameSize = ((uint32_t)fileData[pos+4] << 24) |
                            ((uint32_t)fileData[pos+5] << 16) |
                            ((uint32_t)fileData[pos+6] << 8) |
                            ((uint32_t)fileData[pos+7]);
            }

            if (frameSize == 0) break; // padding

            size_t frameTotalSize = 10 + frameSize;

            // Skip existing USLT frames (we're replacing them)
            if (strcmp(frameID, "USLT") != 0) {
                // Keep this frame — re-encode size as syncsafe for v2.4 compatibility
                std::vector<uint8_t> frameCopy(fileData.begin() + pos,
                                               fileData.begin() + pos + frameTotalSize);
                if (verMajor < 4) {
                    // Convert frame size from 32-bit to syncsafe
                    uint32_t fsz = frameSize;
                    frameCopy[4] = (uint8_t)((fsz >> 21) & 0x7F);
                    frameCopy[5] = (uint8_t)((fsz >> 14) & 0x7F);
                    frameCopy[6] = (uint8_t)((fsz >> 7) & 0x7F);
                    frameCopy[7] = (uint8_t)(fsz & 0x7F);
                }
                newTag.insert(newTag.end(), frameCopy.begin(), frameCopy.end());
            }

            pos += frameTotalSize;
        }

        // Add new USLT frame
        newTag.insert(newTag.end(), usltFrame.begin(), usltFrame.end());

        // Update tag size in header (syncsafe)
        uint32_t newTagDataSize = (uint32_t)(newTag.size() - headerSize);
        newTag[6] = (newTagDataSize >> 21) & 0x7F;
        newTag[7] = (newTagDataSize >> 14) & 0x7F;
        newTag[8] = (newTagDataSize >> 7) & 0x7F;
        newTag[9] = newTagDataSize & 0x7F;

        // Rebuild file: new tag + rest of file (audio data)
        std::vector<uint8_t> outFile;
        outFile.insert(outFile.end(), newTag.begin(), newTag.end());
        outFile.insert(outFile.end(), fileData.begin() + totalTagSize, fileData.end());

        return writeFile(path, outFile);
    } else {
        // No existing ID3v2 tag — create one
        std::vector<uint8_t> newTag;
        // Header: "ID3" + version 2.4.0 + flags=0 + size
        newTag.push_back('I'); newTag.push_back('D'); newTag.push_back('3');
        newTag.push_back(0x04); newTag.push_back(0x00); // v2.4.0
        newTag.push_back(0x00); // flags
        // Size placeholder (will update)
        newTag.push_back(0); newTag.push_back(0); newTag.push_back(0); newTag.push_back(0);
        // USLT frame
        newTag.insert(newTag.end(), usltFrame.begin(), usltFrame.end());
        // Update size
        uint32_t tagDataSize = (uint32_t)(newTag.size() - 10);
        newTag[6] = (tagDataSize >> 21) & 0x7F;
        newTag[7] = (tagDataSize >> 14) & 0x7F;
        newTag[8] = (tagDataSize >> 7) & 0x7F;
        newTag[9] = tagDataSize & 0x7F;

        // Prepend to file
        std::vector<uint8_t> outFile;
        outFile.insert(outFile.end(), newTag.begin(), newTag.end());
        outFile.insert(outFile.end(), fileData.begin(), fileData.end());

        return writeFile(path, outFile);
    }
}

// ---------------------------------------------------------------------------
// Vorbis comment block (for FLAC/OGG)
// Build a complete Vorbis comment block for FLAC
// ---------------------------------------------------------------------------
static std::vector<uint8_t> buildFlacVorbisComment(
    const std::vector<uint8_t>& originalBlock,
    const std::string& lyrics) {

    // Parse original Vorbis comment to preserve existing fields (except LYRICS)
    std::vector<std::pair<std::string, std::string>> fields;

    if (originalBlock.size() >= 8) {
        size_t pos = 0;
        // Vendor string
        uint32_t vendorLen = *(uint32_t*)(originalBlock.data() + pos);
        pos += 4 + vendorLen;
        // Comment count
        if (pos + 4 <= originalBlock.size()) {
            uint32_t commentCount = *(uint32_t*)(originalBlock.data() + pos);
            pos += 4;
            for (uint32_t i = 0; i < commentCount && pos + 4 <= originalBlock.size(); i++) {
                uint32_t cLen = *(uint32_t*)(originalBlock.data() + pos);
                pos += 4;
                if (pos + cLen > originalBlock.size()) break;
                std::string comment((const char*)(originalBlock.data() + pos), cLen);
                pos += cLen;

                // Check if this field is lyrics-related (case-insensitive)
                // Remove ALL lyrics fields: LYRICS, UNSYNCED LYRICS, UNSYNCEDLYRICS, SYNCEDLYRICS, etc.
                std::string upper = comment;
                for (auto& c : upper) c = (char)toupper((unsigned char)c);
                bool isLyricsField = false;
                // Check if the key part (before '=') contains "LYRIC"
                auto eqPos2 = upper.find('=');
                if (eqPos2 != std::string::npos) {
                    std::string upperKey = upper.substr(0, eqPos2);
                    isLyricsField = (upperKey.find("LYRIC") != std::string::npos);
                }
                if (!isLyricsField) {
                    // Keep this field
                    auto eqPos = comment.find('=');
                    if (eqPos != std::string::npos) {
                        fields.push_back({comment.substr(0, eqPos), comment.substr(eqPos + 1)});
                    }
                }
            }
        }
    }

    // Add new LYRICS field
    fields.push_back({"LYRICS", lyrics});

    // Build new Vorbis comment block
    std::vector<uint8_t> block;
    // Vendor string
    std::string vendor = "fcc";
    uint32_t vlen = (uint32_t)vendor.size();
    block.insert(block.end(), (uint8_t*)&vlen, (uint8_t*)&vlen + 4);
    block.insert(block.end(), vendor.begin(), vendor.end());
    // Comment count
    uint32_t ccount = (uint32_t)fields.size();
    block.insert(block.end(), (uint8_t*)&ccount, (uint8_t*)&ccount + 4);
    // Each comment
    for (auto& [key, val] : fields) {
        std::string comment = key + "=" + val;
        uint32_t clen = (uint32_t)comment.size();
        block.insert(block.end(), (uint8_t*)&clen, (uint8_t*)&clen + 4);
        block.insert(block.end(), comment.begin(), comment.end());
    }
    // Framing bit (must be 1 for FLAC)
    block.push_back(0x01);

    return block;
}

// ---------------------------------------------------------------------------
// Write embedded lyrics into FLAC file (Vorbis comment LYRICS field)
// ---------------------------------------------------------------------------
static bool writeFLACLyrics(const std::string& path, const std::string& lyrics) {
    std::vector<uint8_t> fileData;
    if (!readFile(path, fileData)) {
        TAG_LOG("Failed to read FLAC file: %s", path.c_str());
        return false;
    }

    // FLAC structure: "fLaC" marker + metadata blocks
    if (fileData.size() < 4 || fileData[0] != 'f' || fileData[1] != 'L' ||
        fileData[2] != 'a' || fileData[3] != 'C') {
        TAG_LOG("Not a valid FLAC file");
        return false;
    }

    size_t pos = 4;
    bool lastBlock = false;
    std::vector<uint8_t> outFile;
    outFile.insert(outFile.end(), fileData.begin(), fileData.begin() + pos);

    bool vorbisFound = false;
    bool firstBlock = true;

    while (!lastBlock && pos + 4 <= fileData.size()) {
        uint8_t blockType = fileData[pos] & 0x7F;
        lastBlock = (fileData[pos] & 0x80) != 0;
        uint32_t blockLen = ((uint32_t)fileData[pos+1] << 16) |
                            ((uint32_t)fileData[pos+2] << 8) |
                            ((uint32_t)fileData[pos+3]);

        if (pos + 4 + blockLen > fileData.size()) break;

        if (blockType == 4) {
            // VORBIS_COMMENT block — replace
            std::vector<uint8_t> origBlock(fileData.begin() + pos + 4,
                                           fileData.begin() + pos + 4 + blockLen);
            auto newBlock = buildFlacVorbisComment(origBlock, lyrics);

            // Write with new length
            uint8_t header[4];
            header[0] = 0x04; // VORBIS_COMMENT, not last (will set later)
            header[1] = (newBlock.size() >> 16) & 0xFF;
            header[2] = (newBlock.size() >> 8) & 0xFF;
            header[3] = newBlock.size() & 0xFF;
            outFile.insert(outFile.end(), header, header + 4);
            outFile.insert(outFile.end(), newBlock.begin(), newBlock.end());
            vorbisFound = true;
        } else {
            // Copy block as-is
            outFile.insert(outFile.end(), fileData.begin() + pos,
                          fileData.begin() + pos + 4 + blockLen);
        }

        pos += 4 + blockLen;
    }

    if (!vorbisFound) {
        // No existing Vorbis comment — create one
        std::vector<uint8_t> emptyBlock;
        auto newBlock = buildFlacVorbisComment(emptyBlock, lyrics);
        uint8_t header[4];
        header[0] = 0x04; // VORBIS_COMMENT
        header[1] = (newBlock.size() >> 16) & 0xFF;
        header[2] = (newBlock.size() >> 8) & 0xFF;
        header[3] = newBlock.size() & 0xFF;
        outFile.insert(outFile.end(), header, header + 4);
        outFile.insert(outFile.end(), newBlock.begin(), newBlock.end());
    }

    // Fix "last block" flag: the last metadata block before audio data should have bit 7 set
    // Find the last metadata block in outFile and set its last-block flag
    {
        size_t p = 4;
        bool last = false;
        size_t lastHeaderPos = 0;
        while (!last && p + 4 <= outFile.size()) {
            uint8_t bt = outFile[p] & 0x7F;
            last = (outFile[p] & 0x80) != 0;
            lastHeaderPos = p;
            uint32_t bl = ((uint32_t)outFile[p+1] << 16) | ((uint32_t)outFile[p+2] << 8) | outFile[p+3];
            // Clear last flag on all blocks
            outFile[p] &= 0x7F;
            p += 4 + bl;
            // Stop if we reach audio data (non-metadata)
            if (p >= outFile.size() || bt == 0 && bl == 0) break;
        }
        // Set last flag on the actual last block
        if (lastHeaderPos + 4 <= outFile.size()) {
            // Find the last metadata block position
            size_t pp = 4;
            size_t lastPos = 4;
            while (pp + 4 <= outFile.size()) {
                uint32_t bl = ((uint32_t)outFile[pp+1] << 16) | ((uint32_t)outFile[pp+2] << 8) | outFile[pp+3];
                lastPos = pp;
                if (pp + 4 + bl > outFile.size()) break;
                pp += 4 + bl;
                // Check if next is audio data (STREAMINFO is block 0, padding is 1)
                if (pp >= outFile.size()) break;
            }
            outFile[lastPos] |= 0x80; // Set last-block flag
        }
    }

    // Append audio frames
    outFile.insert(outFile.end(), fileData.begin() + pos, fileData.end());

    return writeFile(path, outFile);
}

// ---------------------------------------------------------------------------
// Main entry: save embedded lyrics based on file extension
// ---------------------------------------------------------------------------
bool saveLyricsEmbedded(const std::string& musicPath, const std::string& lrcText) {
    if (musicPath.empty() || lrcText.empty()) return false;

    // Get extension (lowercase)
    std::string ext;
    size_t dotPos = musicPath.rfind('.');
    if (dotPos != std::string::npos) {
        ext = musicPath.substr(dotPos);
        for (auto& c : ext) c = (char)tolower((unsigned char)c);
    }

    if (ext == ".mp3") {
        TAG_LOG("Writing USLT frame to MP3: %s (%zu bytes lyrics)", musicPath.c_str(), lrcText.size());
        return writeMP3Lyrics(musicPath, lrcText);
    } else if (ext == ".flac") {
        TAG_LOG("Writing LYRICS to FLAC: %s (%zu bytes lyrics)", musicPath.c_str(), lrcText.size());
        return writeFLACLyrics(musicPath, lrcText);
    } else if (ext == ".ogg" || ext == ".oga") {
        // OGG Vorbis: more complex container, need OGG framing
        // For now, log and return false (can be implemented later)
        TAG_LOG("OGG not yet supported for lyrics embedding");
        return false;
    } else if (ext == ".m4a" || ext == ".mp4") {
        // MP4: needs atom 'lyr' under 'udta'/'ilst'
        // Complex to implement correctly — log for now
        TAG_LOG("M4A/MP4 not yet supported for lyrics embedding");
        return false;
    }

    TAG_LOG("Unsupported format for lyrics embedding: %s", ext.c_str());
    return false;
}

// ============================================================================
// Embedded Cover Art Writing
// ============================================================================

// ---------------------------------------------------------------------------
// Detect MIME type from image bytes
// ---------------------------------------------------------------------------
static std::string detectMIME(const uint8_t* data, size_t size) {
    if (size >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF)
        return "image/jpeg";
    if (size >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G')
        return "image/png";
    return "application/octet-stream";
}

// ---------------------------------------------------------------------------
// ID3v2: Create APIC frame bytes
// APIC frame structure:
//   Text encoding (1 byte): 0=ISO-8859-1, 3=UTF-8
//   MIME type (null-terminated ASCII string)
//   Picture type (1 byte): 0x03 = Front Cover
//   Description (null-terminated, encoding-dependent)
//   Picture data
// ---------------------------------------------------------------------------
static std::vector<uint8_t> makeAPICFrame(const std::string& mime,
                                           const std::vector<uint8_t>& imgData) {
    std::vector<uint8_t> frameData;
    // Text encoding: 0 = ISO-8859-1 (for MIME/description)
    frameData.push_back(0x00);
    // MIME type (null-terminated)
    frameData.insert(frameData.end(), mime.begin(), mime.end());
    frameData.push_back(0x00);
    // Picture type: 0x03 = Front Cover
    frameData.push_back(0x03);
    // Description (empty, just null terminator)
    frameData.push_back(0x00);
    // Picture data
    frameData.insert(frameData.end(), imgData.begin(), imgData.end());

    // Build complete frame: "APIC" + syncsafe size + flags(2) + data
    std::vector<uint8_t> frame;
    frame.push_back('A'); frame.push_back('P'); frame.push_back('I'); frame.push_back('C');
    uint32_t sz = (uint32_t)frameData.size();
    // Syncsafe encoding (v2.4)
    frame.push_back((sz >> 21) & 0x7F);
    frame.push_back((sz >> 14) & 0x7F);
    frame.push_back((sz >> 7) & 0x7F);
    frame.push_back(sz & 0x7F);
    frame.push_back(0x00); frame.push_back(0x00); // flags
    frame.insert(frame.end(), frameData.begin(), frameData.end());
    return frame;
}

// ---------------------------------------------------------------------------
// Write embedded cover into MP3 file (ID3v2 APIC frame, replaces existing)
// ---------------------------------------------------------------------------
static bool writeMP3Cover(const std::string& path, const std::vector<uint8_t>& imgData) {
    std::vector<uint8_t> fileData;
    if (!readFile(path, fileData)) {
        TAG_LOG("Failed to read MP3 file: %s", path.c_str());
        return false;
    }

    std::string mime = detectMIME(imgData.data(), imgData.size());
    auto apicFrame = makeAPICFrame(mime, imgData);

    bool hasID3v2 = (fileData.size() >= 10 &&
                     fileData[0] == 'I' && fileData[1] == 'D' && fileData[2] == '3');

    if (hasID3v2) {
        uint8_t verMajor = fileData[3];
        uint8_t flags = fileData[5];
        uint32_t tagSize = ((uint32_t)fileData[6] << 21) |
                           ((uint32_t)fileData[7] << 14) |
                           ((uint32_t)fileData[8] << 7) |
                           ((uint32_t)fileData[9]);

        size_t headerSize = 10;
        size_t totalTagSize = headerSize + tagSize;
        if (verMajor >= 4 && (flags & 0x10)) {
            totalTagSize += 10; // footer
        }

        // Rebuild tag: keep non-APIC frames, upgrade to v2.4
        std::vector<uint8_t> newTag;
        newTag.insert(newTag.end(), fileData.begin(), fileData.begin() + headerSize);
        if (verMajor < 4) {
            newTag[3] = 0x04; // major version
            newTag[4] = 0x00; // minor version
            newTag[5] &= 0x7F; // clear unsynchronisation
        }

        size_t pos = headerSize;
        bool foundAPIC = false;
        while (pos + 10 <= totalTagSize) {
            char frameID[5] = {0};
            memcpy(frameID, &fileData[pos], 4);
            if (frameID[0] == 0) break;

            uint32_t frameSize;
            if (verMajor >= 4) {
                frameSize = ((uint32_t)fileData[pos+4] << 21) |
                            ((uint32_t)fileData[pos+5] << 14) |
                            ((uint32_t)fileData[pos+6] << 7) |
                            ((uint32_t)fileData[pos+7]);
            } else {
                frameSize = ((uint32_t)fileData[pos+4] << 24) |
                            ((uint32_t)fileData[pos+5] << 16) |
                            ((uint32_t)fileData[pos+6] << 8) |
                            ((uint32_t)fileData[pos+7]);
            }

            if (frameSize == 0) break;
            size_t frameTotalSize = 10 + frameSize;

            if (strcmp(frameID, "APIC") != 0) {
                // Keep this frame — re-encode size as syncsafe for v2.4
                std::vector<uint8_t> frameCopy(fileData.begin() + pos,
                                               fileData.begin() + pos + frameTotalSize);
                if (verMajor < 4) {
                    uint32_t fsz = frameSize;
                    frameCopy[4] = (uint8_t)((fsz >> 21) & 0x7F);
                    frameCopy[5] = (uint8_t)((fsz >> 14) & 0x7F);
                    frameCopy[6] = (uint8_t)((fsz >> 7) & 0x7F);
                    frameCopy[7] = (uint8_t)(fsz & 0x7F);
                }
                newTag.insert(newTag.end(), frameCopy.begin(), frameCopy.end());
            } else {
                foundAPIC = true;
            }

            pos += frameTotalSize;
        }

        // Add new APIC frame
        newTag.insert(newTag.end(), apicFrame.begin(), apicFrame.end());

        // Update tag size in header (syncsafe)
        uint32_t newTagDataSize = (uint32_t)(newTag.size() - headerSize);
        newTag[6] = (newTagDataSize >> 21) & 0x7F;
        newTag[7] = (newTagDataSize >> 14) & 0x7F;
        newTag[8] = (newTagDataSize >> 7) & 0x7F;
        newTag[9] = newTagDataSize & 0x7F;

        std::vector<uint8_t> outFile;
        outFile.insert(outFile.end(), newTag.begin(), newTag.end());
        outFile.insert(outFile.end(), fileData.begin() + totalTagSize, fileData.end());

        TAG_LOG("writeMP3Cover: foundAPIC=%d, newTag=%zu, total=%zu",
                (int)foundAPIC, newTag.size(), outFile.size());
        return writeFile(path, outFile);
    } else {
        // No existing ID3v2 tag — create one with APIC
        std::vector<uint8_t> newTag;
        newTag.push_back('I'); newTag.push_back('D'); newTag.push_back('3');
        newTag.push_back(0x04); newTag.push_back(0x00); // v2.4.0
        newTag.push_back(0x00); // flags
        newTag.push_back(0); newTag.push_back(0); newTag.push_back(0); newTag.push_back(0); // size
        newTag.insert(newTag.end(), apicFrame.begin(), apicFrame.end());
        uint32_t tagDataSize = (uint32_t)(newTag.size() - 10);
        newTag[6] = (tagDataSize >> 21) & 0x7F;
        newTag[7] = (tagDataSize >> 14) & 0x7F;
        newTag[8] = (tagDataSize >> 7) & 0x7F;
        newTag[9] = tagDataSize & 0x7F;

        std::vector<uint8_t> outFile;
        outFile.insert(outFile.end(), newTag.begin(), newTag.end());
        outFile.insert(outFile.end(), fileData.begin(), fileData.end());
        return writeFile(path, outFile);
    }
}

// ---------------------------------------------------------------------------
// Write embedded cover into FLAC file (PICTURE block, replaces existing)
// ---------------------------------------------------------------------------
static bool writeFLACCover(const std::string& path, const std::vector<uint8_t>& imgData) {
    std::vector<uint8_t> fileData;
    if (!readFile(path, fileData)) {
        TAG_LOG("Failed to read FLAC file: %s", path.c_str());
        return false;
    }

    if (fileData.size() < 4 || fileData[0]!='f'||fileData[1]!='L'||fileData[2]!='a'||fileData[3]!='C') {
        TAG_LOG("Not a valid FLAC file");
        return false;
    }

    std::string mime = detectMIME(imgData.data(), imgData.size());

    // Build FLAC PICTURE block data (without block header)
    std::vector<uint8_t> picBlock;
    // Picture type: 0x03 = Front Cover (4 bytes BE)
    uint32_t picType = 3;
    picBlock.push_back((picType >> 24) & 0xFF);
    picBlock.push_back((picType >> 16) & 0xFF);
    picBlock.push_back((picType >> 8) & 0xFF);
    picBlock.push_back(picType & 0xFF);
    // MIME type length (4 bytes BE) + data
    uint32_t mimeLen = (uint32_t)mime.size();
    picBlock.push_back((mimeLen >> 24) & 0xFF);
    picBlock.push_back((mimeLen >> 16) & 0xFF);
    picBlock.push_back((mimeLen >> 8) & 0xFF);
    picBlock.push_back(mimeLen & 0xFF);
    picBlock.insert(picBlock.end(), mime.begin(), mime.end());
    // Description length (4 bytes BE) + empty description
    uint32_t descLen = 0;
    picBlock.push_back((descLen >> 24) & 0xFF);
    picBlock.push_back((descLen >> 16) & 0xFF);
    picBlock.push_back((descLen >> 8) & 0xFF);
    picBlock.push_back(descLen & 0xFF);
    // Width, Height, Color depth, Color count (16 bytes, all 0)
    picBlock.insert(picBlock.end(), 16, 0);
    // Picture data length (4 bytes BE) + data
    uint32_t dataLen = (uint32_t)imgData.size();
    picBlock.push_back((dataLen >> 24) & 0xFF);
    picBlock.push_back((dataLen >> 16) & 0xFF);
    picBlock.push_back((dataLen >> 8) & 0xFF);
    picBlock.push_back(dataLen & 0xFF);
    picBlock.insert(picBlock.end(), imgData.begin(), imgData.end());

    // Iterate through FLAC blocks, replace existing PICTURE (type 6) blocks
    size_t pos = 4;
    bool lastBlock = false;
    std::vector<uint8_t> outFile;
    outFile.insert(outFile.end(), fileData.begin(), fileData.begin() + pos); // "fLaC"

    bool pictureWritten = false;

    while (!lastBlock && pos + 4 <= fileData.size()) {
        uint8_t blockType = fileData[pos] & 0x7F;
        lastBlock = (fileData[pos] & 0x80) != 0;
        uint32_t blockLen = ((uint32_t)fileData[pos+1] << 16) |
                            ((uint32_t)fileData[pos+2] << 8) |
                            ((uint32_t)fileData[pos+3]);

        if (pos + 4 + blockLen > fileData.size()) break;

        if (blockType == 6) {
            // PICTURE block — skip (replace with our new one on first encounter)
            if (!pictureWritten) {
                // Write our PICTURE block with same last-block flag
                uint8_t header[4];
                header[0] = 0x06 | (lastBlock ? 0x80 : 0);
                header[1] = (picBlock.size() >> 16) & 0xFF;
                header[2] = (picBlock.size() >> 8) & 0xFF;
                header[3] = picBlock.size() & 0xFF;
                outFile.insert(outFile.end(), header, header + 4);
                outFile.insert(outFile.end(), picBlock.begin(), picBlock.end());
                pictureWritten = true;
            }
            // Skip old PICTURE block
        } else {
            // Copy block as-is
            outFile.insert(outFile.end(), fileData.begin() + pos,
                           fileData.begin() + pos + 4 + blockLen);
        }

        pos += 4 + blockLen;
    }

    // If no existing PICTURE block found, insert before audio data
    if (!pictureWritten) {
        // We need to insert a PICTURE block. The last metadata block before
        // audio should have bit 7 set. We need to handle this carefully.
        // Find the last metadata block in outFile and fix its last-block flag.
        uint8_t header[4];
        header[0] = 0x06; // PICTURE, not last (we'll fix flags below)
        header[1] = (picBlock.size() >> 16) & 0xFF;
        header[2] = (picBlock.size() >> 8) & 0xFF;
        header[3] = picBlock.size() & 0xFF;
        outFile.insert(outFile.end(), header, header + 4);
        outFile.insert(outFile.end(), picBlock.begin(), picBlock.end());
    }

    // Fix last-block flag: the last metadata block before audio should have bit 7 set
    {
        size_t p = 4;
        size_t lastMetaPos = 0;
        while (p + 4 <= outFile.size()) {
            uint8_t bt = outFile[p] & 0x7F;
            uint32_t bl = ((uint32_t)outFile[p+1] << 16) | ((uint32_t)outFile[p+2] << 8) | outFile[p+3];
            lastMetaPos = p;
            outFile[p] &= 0x7F; // clear last flag
            if (p + 4 + bl > outFile.size()) break;
            p += 4 + bl;
            // STREAMINFO (type 0) with len 0 means we've hit audio
            if (p >= outFile.size() || (bt == 0 && bl == 0)) break;
        }
        if (lastMetaPos + 4 <= outFile.size()) {
            outFile[lastMetaPos] |= 0x80;
        }
    }

    // Append audio data (from pos onwards)
    outFile.insert(outFile.end(), fileData.begin() + pos, fileData.end());

    TAG_LOG("writeFLACCover: pictureWritten=%d, picBlock=%zu, total=%zu",
            (int)pictureWritten, picBlock.size(), outFile.size());
    return writeFile(path, outFile);
}

// ---------------------------------------------------------------------------
// Main entry: save embedded cover art based on file extension
// ---------------------------------------------------------------------------
bool saveCoverEmbedded(const std::string& musicPath,
                       const uint8_t* coverData, size_t coverSize) {
    if (musicPath.empty() || !coverData || coverSize == 0) return false;

    std::string ext;
    size_t dotPos = musicPath.rfind('.');
    if (dotPos != std::string::npos) {
        ext = musicPath.substr(dotPos);
        for (auto& c : ext) c = (char)tolower((unsigned char)c);
    }

    std::vector<uint8_t> imgData(coverData, coverData + coverSize);

    if (ext == ".mp3") {
        TAG_LOG("Writing APIC frame to MP3: %s (%zu bytes cover)", musicPath.c_str(), coverSize);
        return writeMP3Cover(musicPath, imgData);
    } else if (ext == ".flac") {
        TAG_LOG("Writing PICTURE to FLAC: %s (%zu bytes cover)", musicPath.c_str(), coverSize);
        return writeFLACCover(musicPath, imgData);
    } else if (ext == ".ogg" || ext == ".oga") {
        TAG_LOG("OGG not yet supported for cover embedding");
        return false;
    } else if (ext == ".m4a" || ext == ".mp4") {
        TAG_LOG("M4A/MP4 not yet supported for cover embedding");
        return false;
    }

    TAG_LOG("Unsupported format for cover embedding: %s", ext.c_str());
    return false;
}
