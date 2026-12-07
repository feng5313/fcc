// ============================================================================
// fcc MPV Plugin — 音乐封面图片提取与浏览 实现
// ============================================================================
#include "music_cover.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <mutex>
#include <thread>

#include "../worker_pool.h"   // #3115 命名线程生命周期（DLL 内注册表；shutdown 前回收）

// 图片解码完全由主体(host) API 提供:
//   - 内嵌图片字节 → s_hostDecoders.decodeMem (host decode_image_memory)
//   - 目录图片文件 → s_hostDecoders.decodeFile (host decode_image_file)
// 插件不再包含 stb_image / libwebp / WIC 私有解码实现。
static MusicCoverHostDecoders s_hostDecoders;
static std::mutex s_decMtx;   // #3115: 注入/清空与后台预取线程互斥（旧版无锁=撕裂读）

void setMusicCoverHostDecoders(const MusicCoverHostDecoders& decoders) {
    std::lock_guard<std::mutex> lk(s_decMtx);
    s_hostDecoders = decoders;
}

namespace fs = std::filesystem;

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// fs::path → UTF-8 string：由 str_convert.h 提供
#include "str_convert.h"
using namespace fcc;

// ============================================================================
// 辅助：文件读取
// ============================================================================
static std::vector<uint8_t> readFileAll(const std::string& path) {
#ifdef _WIN32
    std::wstring wpath;
    {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        wpath.resize(wlen - 1);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    }
    std::ifstream f(wpath, std::ios::binary);
#else
    std::ifstream f(path, std::ios::binary);
#endif
    if (!f) return {};
    f.seekg(0, std::ios::end);
    size_t sz = (size_t)f.tellg();
    if (sz == 0 || sz > 100*1024*1024) return {};
    f.seekg(0);
    std::vector<uint8_t> data(sz);
    f.read((char*)data.data(), sz);
    return data;
}

// ============================================================================
// 统一图像解码器 — 完全由主体 API 实现
// data/size: 原始图像字节 (JPEG, PNG, WebP, TIFF, BMP, GIF, FCP 等)
// maxDim: 最大尺寸限制（0 = 不限制；>0 时主体做 box-filter 降采样）
// 注意: host decode_image_memory 返回的缓冲为 thread_local 单缓冲，
//       调用方必须立即拷贝（本函数内已通过 outRGBA 接管拷贝）。
// outOrigW/outOrigH (可空): 降采样前的真实原始尺寸
// ============================================================================
static bool decodeImageData(const uint8_t* data, size_t size,
                            int maxDim,
                            std::vector<uint8_t>& outRGBA, int& outW, int& outH,
                            int* outOrigW = nullptr, int* outOrigH = nullptr) {
    MusicCoverHostDecoders d;   // #3115: 锁内快照，防 shutdown 清空与后台预取撕裂
    { std::lock_guard<std::mutex> lk(s_decMtx); d = s_hostDecoders; }
    if (!d.decodeMem) {
        pluginLog("[MusicCover] host decode_image_memory 未注入，无法解码\n");
        return false;
    }
    uint8_t* px = nullptr;
    int w = 0, h = 0, origW = 0, origH = 0;
    if (!d.decodeMem(data, (int)size, maxDim, &px, &w, &h, &origW, &origH) ||
        !px || w <= 0 || h <= 0) {
        return false;
    }
    size_t n = (size_t)w * h * 4;
    outRGBA.assign(px, px + n);
    outW = w;
    outH = h;
    if (outOrigW) *outOrigW = origW > 0 ? origW : w;
    if (outOrigH) *outOrigH = origH > 0 ? origH : h;
    return true;
}

// 目录图片文件解码 — host decode_image_file（同样为单缓冲，立即拷贝）
static bool decodeImageFileViaHost(const std::string& path,
                                   int maxDim,
                                   std::vector<uint8_t>& outRGBA, int& outW, int& outH) {
    MusicCoverHostDecoders d;   // #3115: 锁内快照（同 decodeImageData）
    { std::lock_guard<std::mutex> lk(s_decMtx); d = s_hostDecoders; }
    if (!d.decodeFile) {
        pluginLog("[MusicCover] host decode_image_file 未注入，无法解码\n");
        return false;
    }
    uint8_t* px = nullptr;
    int w = 0, h = 0;
    if (!d.decodeFile(path.c_str(), maxDim, &px, &w, &h) ||
        !px || w <= 0 || h <= 0) {
        return false;
    }
    size_t n = (size_t)w * h * 4;
    outRGBA.assign(px, px + n);
    outW = w;
    outH = h;
    return true;
}

// ============================================================================
// 字节序辅助
// ============================================================================
static uint32_t readSyncsafe(const uint8_t* p) {
    return ((uint32_t)(p[0] & 0x7F) << 21) |
           ((uint32_t)(p[1] & 0x7F) << 14) |
           ((uint32_t)(p[2] & 0x7F) << 7) |
           ((uint32_t)(p[3] & 0x7F));
}
static uint32_t readBE32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint32_t readLE32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ============================================================================
// ID3v2 APIC 提取
// ============================================================================
static std::vector<std::vector<uint8_t>> extractID3v2APIC(const std::vector<uint8_t>& data) {
    std::vector<std::vector<uint8_t>> results;
    if (data.size() < 10) return results;
    if (data[0] != 'I' || data[1] != 'D' || data[2] != '3') return results;

    uint8_t majorVer = data[3];
    uint32_t tagSize = readSyncsafe(&data[6]);
    if (tagSize == 0 || tagSize > data.size() - 10) return results;

    size_t pos = 10;
    size_t end = 10 + tagSize;

    // 扩展头跳过
    if (data[5] & 0x40) {
        if (majorVer == 3) { if (pos + 4 > end) return results; pos += readBE32(&data[pos]); }
        else if (majorVer == 4) { if (pos + 4 > end) return results; pos += readSyncsafe(&data[pos]); }
    }

    while (pos + 10 <= end) {
        char frameId[5] = {};
        uint32_t frameSize = 0;

        if (majorVer == 2) {
            memcpy(frameId, &data[pos], 3);
            frameSize = ((uint32_t)data[pos+3]<<16) | ((uint32_t)data[pos+4]<<8) | data[pos+5];
            pos += 6;
            if (memcmp(frameId, "PIC", 3) != 0) { pos += frameSize; continue; }
            // PIC: encoding(1) + format(3) + pictype(1) + desc(nul) + data
            if (pos + 5 > end) break;
            pos += 5;
            while (pos < end && data[pos] != 0) pos++;
            if (pos < end) pos++;
            if (pos + frameSize > end) break;
            results.emplace_back(data.begin() + pos, data.begin() + pos + frameSize);
            pos += frameSize;
        } else {
            memcpy(frameId, &data[pos], 4);
            if (frameId[0] == 0) break;
            frameSize = (majorVer == 4) ? readSyncsafe(&data[pos+4]) : readBE32(&data[pos+4]);
            pos += 10;
            if (frameSize == 0 || pos + frameSize > end) break;
            if (memcmp(frameId, "APIC", 4) == 0) {
                size_t fp = pos;
                if (fp >= end) break;
                fp++; // encoding
                while (fp < end && data[fp] != 0) fp++; // MIME
                if (fp < end) fp++;
                if (fp >= end) break;
                fp++; // picture type
                uint8_t enc = data[pos];
                if (enc == 1 || enc == 2) {
                    while (fp+1 < end && !(data[fp]==0 && data[fp+1]==0)) fp += 2;
                    if (fp+1 < end) fp += 2;
                } else {
                    while (fp < end && data[fp] != 0) fp++;
                    if (fp < end) fp++;
                }
                if (fp < pos + frameSize)
                    results.emplace_back(data.begin()+fp, data.begin()+pos+frameSize);
            }
            pos += frameSize;
        }
    }
    return results;
}

// ============================================================================
// FLAC PICTURE 块提取
// ============================================================================
static std::vector<std::vector<uint8_t>> extractFLACPictures(const std::vector<uint8_t>& data) {
    std::vector<std::vector<uint8_t>> results;
    if (data.size() < 4) return results;
    if (data[0]!='f'||data[1]!='L'||data[2]!='a'||data[3]!='C') return results;

    size_t pos = 4;
    bool lastBlock = false;
    while (!lastBlock && pos + 4 <= data.size()) {
        uint8_t blockType = data[pos] & 0x7F;
        lastBlock = (data[pos] & 0x80) != 0;
        uint32_t blockLen = ((uint32_t)data[pos+1]<<16)|((uint32_t)data[pos+2]<<8)|data[pos+3];
        pos += 4;
        if (pos + blockLen > data.size()) break;

        if (blockType == 6) { // PICTURE
            if (blockLen < 32) { pos += blockLen; continue; }
            size_t fp = pos + 4; // skip picture type
            uint32_t mimeLen = readBE32(&data[fp]); fp += 4;
            if (fp + mimeLen > pos + blockLen) { pos += blockLen; continue; }
            fp += mimeLen;
            if (fp + 4 > pos + blockLen) { pos += blockLen; continue; }
            uint32_t descLen = readBE32(&data[fp]); fp += 4;
            if (fp + descLen > pos + blockLen) { pos += blockLen; continue; }
            fp += descLen + 16; // skip desc,w,h,depth,colors
            if (fp + 4 > pos + blockLen) { pos += blockLen; continue; }
            uint32_t picLen = readBE32(&data[fp]); fp += 4;
            if (fp + picLen > pos + blockLen) { pos += blockLen; continue; }
            results.emplace_back(data.begin()+fp, data.begin()+fp+picLen);
        }
        pos += blockLen;
    }
    return results;
}

// ============================================================================
// Vorbis COMMENT METADATA_BLOCK_PICTURE 提取
// ============================================================================
static const int8_t b64tab[256] = {
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63, 52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
    -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14, 15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
    -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40, 41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
};

static std::vector<uint8_t> b64decode(const std::string& s) {
    std::vector<uint8_t> out;
    out.reserve(s.size() * 3 / 4);
    int val = 0, bits = 0;
    for (char c : s) {
        int8_t d = b64tab[(uint8_t)c];
        if (d < 0) continue;
        val = (val << 6) | d;
        bits += 6;
        if (bits >= 8) { bits -= 8; out.push_back((uint8_t)((val >> bits) & 0xFF)); }
    }
    return out;
}

static std::vector<std::vector<uint8_t>> extractVorbisPictures(const std::vector<uint8_t>& data) {
    std::vector<std::vector<uint8_t>> results;
    if (data.size() < 7) return results;

    size_t pos = 0;
    // Detect format
    if (data.size() >= 7 && data[0]==1 && data[1]=='v'&&data[2]=='o') pos = 7;       // OGG Vorbis
    else if (data.size() >= 8 && memcmp(data.data(),"OpusTags",8)==0) pos = 8;         // Opus
    // else: assume raw Vorbis comment block

    if (pos + 4 > data.size()) return results;
    uint32_t vendorLen = readLE32(&data[pos]); pos += 4;
    if (pos + vendorLen > data.size()) return results;
    pos += vendorLen;
    if (pos + 4 > data.size()) return results;
    uint32_t commentCount = readLE32(&data[pos]); pos += 4;

    for (uint32_t i = 0; i < commentCount && pos < data.size(); i++) {
        if (pos + 4 > data.size()) break;
        uint32_t cLen = readLE32(&data[pos]); pos += 4;
        if (pos + cLen > data.size()) break;
        std::string comment((const char*)&data[pos], cLen);
        pos += cLen;

        const char* prefix = "METADATA_BLOCK_PICTURE=";
        size_t plen = strlen(prefix);
        if (comment.size() > plen && comment.compare(0, plen, prefix) == 0) {
            auto decoded = b64decode(comment.substr(plen));
            // decoded is a FLAC PICTURE block (without block header)
            if (decoded.size() >= 32) {
                size_t fp = 4; // skip type
                uint32_t mimeLen = readBE32(&decoded[fp]); fp += 4;
                if (fp + mimeLen > decoded.size()) continue;
                fp += mimeLen;
                if (fp + 4 > decoded.size()) continue;
                uint32_t descLen = readBE32(&decoded[fp]); fp += 4;
                if (fp + descLen > decoded.size()) continue;
                fp += descLen + 16;
                if (fp + 4 > decoded.size()) continue;
                uint32_t picLen = readBE32(&decoded[fp]); fp += 4;
                if (fp + picLen > decoded.size()) continue;
                results.emplace_back(decoded.begin()+fp, decoded.begin()+fp+picLen);
            }
        }
    }
    return results;
}

// ============================================================================
// MP4/M4A covr atom 提取
// ============================================================================
static std::vector<std::vector<uint8_t>> extractMP4Pictures(const std::vector<uint8_t>& data) {
    std::vector<std::vector<uint8_t>> results;
    if (data.size() < 8) return results;

    // Recursive atom traversal
    struct Range { size_t s, e; };
    std::vector<Range> stack;
    stack.push_back({0, data.size()});

    while (!stack.empty()) {
        auto [s, e] = stack.back();
        stack.pop_back();
        size_t pos = s;
        while (pos + 8 <= e) {
            uint32_t atomSize = readBE32(&data[pos]);
            char type[5] = {};
            memcpy(type, &data[pos+4], 4);
            size_t atomEnd;
            size_t hdr = 8;
            if (atomSize == 1) {
                if (pos + 16 > e) break;
                uint64_t ext = 0;
                for (int i = 0; i < 8; i++) ext = (ext<<8) | data[pos+8+i];
                atomEnd = pos + ext;
                hdr = 16;
            } else if (atomSize == 0) {
                atomEnd = e;
            } else {
                atomEnd = pos + atomSize;
            }
            if (atomEnd > e) atomEnd = e;

            if (memcmp(type, "covr", 4) == 0) {
                size_t dp = pos + hdr;
                while (dp + 8 <= atomEnd) {
                    uint32_t dSize = readBE32(&data[dp]);
                    if (memcmp(&data[dp+4], "data", 4) == 0 && dSize >= 16) {
                        uint32_t payLen = dSize - 16;
                        if (dp + 16 + payLen <= atomEnd)
                            results.emplace_back(data.begin()+dp+16, data.begin()+dp+16+payLen);
                    }
                    if (dSize < 8) break;
                    dp += dSize;
                }
            } else if (memcmp(type,"moov",4)==0||memcmp(type,"udta",4)==0||
                       memcmp(type,"meta",4)==0||memcmp(type,"ilst",4)==0||
                       memcmp(type,"mdia",4)==0||memcmp(type,"trak",4)==0||
                       memcmp(type,"minf",4)==0||memcmp(type,"stbl",4)==0) {
                size_t cs = pos + hdr;
                if (memcmp(type,"meta",4)==0) cs += 4;
                if (cs < atomEnd) stack.push_back({cs, atomEnd});
            }
            pos = atomEnd;
            if (pos <= s) break;
        }
    }
    return results;
}

// ============================================================================
// APE tag 封面提取
// ============================================================================
static std::vector<std::vector<uint8_t>> extractAPEPictures(const std::vector<uint8_t>& data) {
    std::vector<std::vector<uint8_t>> results;
    if (data.size() < 32) return results;

    size_t apePos = std::string::npos;
    for (size_t i = data.size() - 32; i > 0; i--) {
        if (data.size()-i >= 8 && memcmp(&data[i], "APETAGEX", 8) == 0) {
            apePos = i; break;
        }
    }
    if (apePos == std::string::npos || apePos + 32 > data.size()) return results;

    uint32_t tagSize = readBE32(&data[apePos+12]);
    uint32_t itemCount = readBE32(&data[apePos+16]);
    if (tagSize < 32 || apePos + tagSize > data.size()) return results;

    size_t pos = apePos + 32;
    size_t end = apePos + tagSize;

    for (uint32_t i = 0; i < itemCount && pos + 8 < end; i++) {
        uint32_t itemSize = readBE32(&data[pos]); pos += 4;
        pos += 4; // flags
        size_t keyStart = pos;
        while (pos < end && data[pos] != 0) pos++;
        if (pos >= end) break;
        std::string key((const char*)&data[keyStart], pos - keyStart);
        pos++;
        if (pos + itemSize > end) break;
        if (key.find("Cover Art") != std::string::npos && itemSize > 0) {
            size_t ds = pos;
            while (ds < pos + itemSize && data[ds] != 0) ds++;
            if (ds < pos + itemSize) ds++;
            if (ds < pos + itemSize)
                results.emplace_back(data.begin()+ds, data.begin()+pos+itemSize);
        }
        pos += itemSize;
    }
    return results;
}

// ============================================================================
// MusicCover 实现
// ============================================================================

void MusicCover::updateFingerprint() {
    if (m_idx < 0 || m_idx >= (int)m_items.size()) {
        m_fingerprint.clear();
        return;
    }
    const auto& item = m_items[m_idx];
    if (item.source == Source::DIRECTORY_FILE) {
        // 外部图片：同路径=同图片
        m_fingerprint = "F:" + item.filePath;
    } else if (item.source == Source::EMBEDDED && item.itemLabel == "fcc.jpg") {
        // 程序内嵌 fcc.jpg：固定标识
        m_fingerprint = "fcc.jpg";
    } else if (item.source == Source::EMBEDDED) {
        // 音乐内嵌封面：尺寸+采样校验和，切歌同图可跳过重传 / 避免假 version++
        uint32_t sum = (uint32_t)item.rawData.size();
        const size_t n = item.rawData.size();
        const size_t step = std::max<size_t>(1, n / 64);
        for (size_t i = 0; i < n; i += step)
            sum = sum * 16777619u ^ item.rawData[i];
        char buf[64];
        if (item.decW > 0 && item.decH > 0)
            snprintf(buf, sizeof(buf), "E:%ux%u:%08x", (unsigned)item.decW,
                     (unsigned)item.decH, sum);
        else
            snprintf(buf, sizeof(buf), "E:%zu:%08x", n, sum);
        m_fingerprint = buf;
    } else {
        m_fingerprint.clear();
    }
}

const std::string& MusicCover::fingerprint() const {
    return m_fingerprint;
}

// 轻量图片魔数校验（不解码，仅识别已知格式头）
// JPEG/PNG/GIF/BMP/WebP/TIFF/ICO — 与主体解码管线支持集对齐
static bool hasImageMagic(const uint8_t* d, size_t n) {
    if (n < 12) return false;
    if (d[0]==0xFF && d[1]==0xD8 && d[2]==0xFF) return true;              // JPEG
    if (d[0]==0x89 && d[1]=='P' && d[2]=='N' && d[3]=='G') return true;   // PNG
    if (d[0]=='G' && d[1]=='I' && d[2]=='F') return true;                 // GIF
    if (d[0]=='B' && d[1]=='M') return true;                              // BMP
    if (memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0) return true; // WebP
    if ((d[0]=='I' && d[1]=='I' && d[2]==0x2A) ||                         // TIFF
        (d[0]=='M' && d[1]=='M' && d[2]==0x00)) return true;
    if (d[0]==0x00 && d[1]==0x00 && d[2]==0x01 && d[3]==0x00) return true; // ICO
    if (d[0]=='R' && d[1]=='I' && d[2]=='F' && d[3]=='F') return true;    // RIFF(ani)
    return false;
}

void MusicCover::buildEmbedded(const std::string& musicPath) {
    auto data = readFileAll(musicPath);
    if (data.empty()) return;

    // Extract extension safely (avoid fs::path locale issues with UTF-8 Chinese paths)
    size_t dotPos = musicPath.rfind('.');
    std::string ext;
    if (dotPos != std::string::npos) {
        ext = musicPath.substr(dotPos);
        for (auto& c : ext) c = (char)tolower(c);
    }

    std::vector<std::vector<uint8_t>> pics;

    if (ext == ".mp3" || ext == ".aac" || ext == ".aiff" || ext == ".aif") {
        pics = extractID3v2APIC(data);
    } else if (ext == ".flac") {
        pics = extractFLACPictures(data);
        // Some FLAC files have ID3v2 tags prepended (no fLaC signature at start)
        if (pics.empty()) pics = extractID3v2APIC(data);
    } else if (ext == ".ogg" || ext == ".oga" || ext == ".opus") {
        pics = extractVorbisPictures(data);
    } else if (ext == ".m4a" || ext == ".mp4" || ext == ".alac") {
        pics = extractMP4Pictures(data);
        if (pics.empty()) pics = extractID3v2APIC(data);
    } else if (ext == ".wma") {
        // WMA/ASF — try ID3v2 as fallback
        pics = extractID3v2APIC(data);
    } else if (ext == ".ape") {
        pics = extractAPEPictures(data);
    } else {
        pics = extractID3v2APIC(data);
        if (pics.empty()) pics = extractAPEPictures(data);
    }

    int validCount = 0;
    for (size_t i = 0; i < pics.size(); i++) {
        // 仅魔数校验（零解码成本）：解码延迟到实际选中该项时（主体管线）
        if (!hasImageMagic(pics[i].data(), pics[i].size())) {
            pluginLog("[音乐封面] 跳过魔数无效的内嵌图片 (%zu bytes, %s)\n",
                      pics[i].size(), ext.c_str());
            continue;
        }
        Item item;
        item.source = Source::EMBEDDED;
        item.rawData = std::move(pics[i]);
        item.itemLabel = "Cover " + std::to_string(validCount + 1);
        m_items.push_back(std::move(item));
        validCount++;
    }
    pluginLog("[音乐封面] 提取到 %zu 张内嵌图片 (%s)，有效 %d 张\n",
              pics.size(), ext.c_str(), validCount);
}

void MusicCover::buildDirectory(const std::string& musicPath) {
    // On Windows, construct fs::path from wide string to handle UTF-8 paths correctly
#ifdef _WIN32
    std::wstring wpath;
    {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, musicPath.c_str(), -1, nullptr, 0);
        if (wlen > 0) {
            wpath.resize(wlen - 1);
            MultiByteToWideChar(CP_UTF8, 0, musicPath.c_str(), -1, wpath.data(), wlen);
        }
    }
    fs::path musicFile = fs::path(wpath);
#else
    fs::path musicFile = fs::path(musicPath);
#endif
    fs::path dir = musicFile.parent_path();
    if (!fs::is_directory(dir)) return;

    // 与主体 image_list.cpp imageExtensions 完全一致的格式清单:
    // 目录封面支持主体支持的所有图片格式（解码由主体 decode_image_file 完成）
    static const char* imgExts[] = {
        ".jpg", ".jpeg", ".png", ".gif", ".webp", ".bmp", ".tga", ".tif", ".tiff",
        ".ico", ".svg", ".pcx",
        ".cur", ".ani", ".xcur",
        ".ora", ".fcc", ".psd", ".psb"
    };

    std::vector<fs::path> dirImages;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        std::string ext = entry.path().extension().string();
        for (auto& c : ext) c = (char)tolower(c);
        for (auto ie : imgExts) {
            if (ext == ie) { dirImages.push_back(entry.path()); break; }
        }
    }
    std::sort(dirImages.begin(), dirImages.end());

    int validCount = 0;
    for (const auto& imgPath : dirImages) {
        // 零解码构建：仅登记路径，解码延迟到该项被选中显示时（host 管线）。
        // 切歌绝不能预解码 40 张目录图（那是 5 秒卡顿的根源）。
        Item item;
        item.source = Source::DIRECTORY_FILE;
        item.filePath = pathToUtf8(imgPath);
        item.itemLabel = pathToUtf8(imgPath.filename());
        m_items.push_back(std::move(item));
        validCount++;
    }
    pluginLog("[音乐封面] 目录图片: %zu 张（零解码登记）\n", validCount);
}

int MusicCover::build(const std::string& musicPath) {
    pluginLog("[封面] build 调用: musicPath='%s' lastPath='%s' items=%zu\n",
              musicPath.c_str(), m_lastPath.c_str(), m_items.size());
    if (musicPath == m_lastPath && !m_items.empty()) return (int)m_items.size();

    std::lock_guard<std::mutex> lk(m_itemMtx);
    resetLocked();
    m_lastPath = musicPath;
    m_buildGen++;

    // 1. Music's embedded images (仅提取字节+魔数校验，零解码)
    buildEmbedded(musicPath);

    // 2. Program's embedded fcc.jpg (零解码: 字节直接登记，选中时再解码)
    {
        const uint8_t* jpgData = nullptr;
        int jpgSize = 0;
        if (getEmbeddedFccPng(&jpgData, &jpgSize) && jpgData && jpgSize > 0) {
            Item item;
            item.source = Source::EMBEDDED;
            item.rawData.assign(jpgData, jpgData + jpgSize);
            item.itemLabel = "fcc.jpg";
            m_items.push_back(std::move(item));
        }
    }

    // 3. Directory images (零解码登记)
    buildDirectory(musicPath);

    // 无任何封面时添加fcc.jpg作为兜底
    if (m_items.empty()) {
        const uint8_t* jpgData = nullptr;
        int jpgSize = 0;
        if (getEmbeddedFccPng(&jpgData, &jpgSize) && jpgData && jpgSize > 0) {
            Item item;
            item.source = Source::EMBEDDED;
            item.rawData.assign(jpgData, jpgData + jpgSize);
            item.itemLabel = "fcc.jpg";
            m_items.push_back(std::move(item));  // 零解码登记，选中时再解码
        }
    }

    pluginLog("[音乐封面] 封面列表构建完成: %zu 项\n", m_items.size());

    // 默认选中 fcc.jpg (程序内嵌封面), 而非第一张音乐内嵌封面
    m_idx = 0;
    for (int i = 0; i < (int)m_items.size(); i++) {
        if (m_items[i].itemLabel == "fcc.jpg") {
            m_idx = i;
            break;
        }
    }

    // 默认选中项若是内嵌字节（fcc.jpg 走进程级缓存）则立即解码：插件首帧即可
    // 推送正确封面，不再有"等后台预热"的空窗（空窗里主体会显示别的画面）
    if (m_idx >= 0 && m_idx < (int)m_items.size() &&
        m_items[m_idx].source == Source::EMBEDDED)
        ensureDecoded(m_items[m_idx]);

    updateFingerprint();
    return (int)m_items.size();
}

int MusicCover::navigate(int direction) {
    std::lock_guard<std::mutex> lk(m_itemMtx);
    if (m_items.size() <= 1) return m_idx;
    int n = (int)m_items.size();
    m_idx = ((m_idx + direction) % n + n) % n;
    updateFingerprint();
    return m_idx;
}

bool MusicCover::navigateToLabel(const std::string& label) {
    if (label.empty()) return false;
    std::lock_guard<std::mutex> lk(m_itemMtx);
    for (int i = 0; i < (int)m_items.size(); i++) {
        if (m_items[i].itemLabel == label) {
            m_idx = i;
            updateFingerprint();
            return true;
        }
    }
    // Backward compat: fcc.png → fcc.jpg rename
    if (label == "fcc.png") {
        for (int i = 0; i < (int)m_items.size(); i++) {
            if (m_items[i].itemLabel == "fcc.jpg") {
                m_idx = i;
                updateFingerprint();
                pluginLog("[封面] 兼容恢复: fcc.png → fcc.jpg\n");
                return true;
            }
        }
    }
    pluginLog("[封面] navigateToLabel('%s') 未找到匹配 (count=%zu idx0='%s')\n",
              label.c_str(), m_items.size(),
              m_items.empty() ? "" : m_items[0].itemLabel.c_str());
    return false;
}

bool MusicCover::navigateToFirstMusicEmbedded() {
    std::lock_guard<std::mutex> lk(m_itemMtx);
    for (int i = 0; i < (int)m_items.size(); i++) {
        // 跳过程序内嵌 fcc.jpg，只找音乐文件自身的内嵌封面
        if (m_items[i].source == Source::EMBEDDED && m_items[i].itemLabel != "fcc.jpg") {
            m_idx = i;
            updateFingerprint();
            pluginLog("[封面] 选中第一张音乐内嵌封面: idx=%d label='%s'\n", i, m_items[i].itemLabel.c_str());
            return true;
        }
    }
    return false;
}

bool MusicCover::select(int idx) {
    std::lock_guard<std::mutex> lk(m_itemMtx);
    if (idx < 0 || idx >= (int)m_items.size()) return false;
    m_idx = idx;
    updateFingerprint();
    return true;
}

int MusicCover::itemSourceAt(int idx) const {
    if (idx < 0 || idx >= (int)m_items.size()) return 0;
    return (int)m_items[idx].source;
}

const std::string& MusicCover::itemLabelAt(int idx) const {
    if (idx < 0 || idx >= (int)m_items.size()) return m_emptyLabel;
    return m_items[idx].itemLabel;
}

bool MusicCover::loadExternalFile(const std::string& path) {
    if (path.empty()) return false;
    std::lock_guard<std::mutex> lk(m_itemMtx);
    Item item;
    item.source = Source::DIRECTORY_FILE;
    item.filePath = path;
    size_t lastSlash = path.find_last_of("/\\");
    item.itemLabel = (lastSlash != std::string::npos) ? path.substr(lastSlash + 1) : path;
    // 零解码登记：选中即推送显示时才走 host 解码，失败则该项不显示
    m_items.push_back(std::move(item));
    m_idx = (int)m_items.size() - 1;
    updateFingerprint();
    pluginLog("[音乐封面] 加载外部文件: %s (idx=%d)\n", path.c_str(), m_idx);
    return true;
}

void MusicCover::reset() {
    std::lock_guard<std::mutex> lk(m_itemMtx);
    resetLocked();
}

void MusicCover::resetLocked() {
    m_items.clear();
    m_idx = 0;
    m_lastPath.clear();
    m_fingerprint.clear();
}

const std::string& MusicCover::label() const {
    if (m_idx < 0 || m_idx >= (int)m_items.size()) return m_emptyLabel;
    return m_items[m_idx].itemLabel;
}

bool MusicCover::isDirectoryFile() const {
    if (m_idx < 0 || m_idx >= (int)m_items.size()) return false;
    return m_items[m_idx].source == Source::DIRECTORY_FILE;
}

const std::string& MusicCover::sourcePath() const {
    static const std::string empty;
    if (m_idx < 0 || m_idx >= (int)m_items.size()) return empty;
    if (m_items[m_idx].source != Source::DIRECTORY_FILE) return empty;
    return m_items[m_idx].filePath;
}

const void* MusicCover::itemRawAt(int idx, int* outSize) const {
    if (outSize) *outSize = 0;
    if (idx < 0 || idx >= (int)m_items.size()) return nullptr;
    const auto& item = m_items[idx];
    if (item.source != Source::EMBEDDED || item.rawData.empty()) return nullptr;
    if (outSize) *outSize = (int)item.rawData.size();
    return item.rawData.data();
}

const char* MusicCover::itemFilePathAt(int idx) const {
    if (idx < 0 || idx >= (int)m_items.size()) return nullptr;
    const auto& item = m_items[idx];
    if (item.source != Source::DIRECTORY_FILE) return nullptr;
    return item.filePath.c_str();
}

bool MusicCover::ensureDecoded(Item& item) {
    if (item.decoded) return item.decW > 0;

    // 限制封面解码最大尺寸，避免大图(如8K webp)全分辨率解码
    // 导致主线程长时间阻塞(UI卡死)及GPU纹理创建失败(封面不显示)。
    // 4096px 覆盖所有屏幕显示需求(4K屏=3840px)，同时限制内存峰值(≤64MB RGBA)。
    static const int kCoverMaxDim = 4096;

    if (item.source == Source::DIRECTORY_FILE) {
        if (!decodeImageFileViaHost(item.filePath, kCoverMaxDim,
                                    item.decodedRGBA, item.decW, item.decH)) {
            pluginLog("[MusicCover] 解码失败(host): %s\n", item.filePath.c_str());
            return false;
        }
        item.decoded = true;
    } else if (item.source == Source::EMBEDDED) {
        // 程序内嵌 fcc.jpg 字节恒定 → 解码结果全进程共用一份，避免每次切歌重解
        static std::vector<uint8_t> s_fccRGBA;
        static int s_fccW = 0, s_fccH = 0;
        if (item.itemLabel == "fcc.jpg" && s_fccW > 0) {
            item.decodedRGBA = s_fccRGBA;
            item.decW = s_fccW;
            item.decH = s_fccH;
            item.decoded = true;
            return true;
        }
        if (!decodeImageData(item.rawData.data(), item.rawData.size(), kCoverMaxDim,
                             item.decodedRGBA, item.decW, item.decH)) {
            pluginLog("[MusicCover] decode FAILED(host): %s (%zu bytes)\n",
                      item.itemLabel.c_str(), item.rawData.size());
            return false;
        }
        if (item.itemLabel == "fcc.jpg") {
            s_fccRGBA = item.decodedRGBA;
            s_fccW = item.decW;
            s_fccH = item.decH;
        }
        item.decoded = true;
    }
    return item.decW > 0;
}

bool MusicCover::getPixels(const uint8_t** outPx, int* outW, int* outH) {
    std::lock_guard<std::mutex> lk(m_itemMtx);
    if (m_idx < 0 || m_idx >= (int)m_items.size()) return false;
    if (m_items[m_idx].source == Source::DEFAULT) return false;

    auto& item = m_items[m_idx];
    if (!ensureDecoded(item)) return false;

    // 返回原始解码像素，letterbox通过3D shader UV映射处理
    *outPx = item.decodedRGBA.data();
    *outW = item.decW;
    *outH = item.decH;
    return true;
}

bool MusicCover::currentNeedsDecode() const {
    if (m_idx < 0 || m_idx >= (int)m_items.size()) return false;
    const auto& it = m_items[m_idx];
    return it.source != Source::DEFAULT && !it.decoded;
}

void MusicCover::prefetchCurrentAsync() {
    // #2269 后台预热: host解码器为thread_local单缓冲, 跨线程安全;
    // 持m_itemMtx与build/navigate/getPixels互斥, 保证m_items结构稳定
    // #3115: 命名注册（DLL 内）— 插件 shutdown/FreeLibrary 前必须回收，
    // 否则 s_coverBrowser 静态析构后线程仍持已析构 m_itemMtx = use-after-free。
    fcc::threads::spawn("cover/prefetch", [this]() {
        std::lock_guard<std::mutex> lk(m_itemMtx);
        if (m_idx < 0 || m_idx >= (int)m_items.size()) return;
        if (m_items[m_idx].source == Source::DEFAULT) return;
        ensureDecoded(m_items[m_idx]);
    });
}

// #3115: 插件退出/卸载前回收封面后台线程（由 std_plugin_shutdown 调用）
void musicCoverJoinBackground(int budgetMs) {
    int left = fcc::threads::joinPrefix("cover/", budgetMs);
    if (left > 0)
        pluginLog("[MusicCover] %d 个预取线程未在%dms内退出，已detach\n", left, budgetMs);
}

bool MusicCover::getRawData(const uint8_t** outData, int* outSize) const {
    if (!outData || !outSize) return false;
    if (m_idx < 0 || m_idx >= (int)m_items.size()) return false;
    const auto& item = m_items[m_idx];
    if (item.source != Source::EMBEDDED) return false;
    if (item.rawData.empty()) return false;
    *outData = item.rawData.data();
    *outSize = (int)item.rawData.size();
    return true;
}

MusicCover::ThumbResult MusicCover::resolveThumbnail(const std::string& musicPath,
                                                     const std::string& savedLabel,
                                                     int maxDim) {
    ThumbResult out;
    if (musicPath.empty()) return out;
    if (maxDim <= 0) maxDim = 128;

    MusicCover local;
    if (local.build(musicPath) <= 0) return out;

    int firstEmbedded = -1; // 音乐文件内嵌（排除 fcc.jpg）
    int fccIdx = -1;
    int savedIdx = -1;

    for (int i = 0; i < local.count(); i++) {
        const std::string& lab = local.itemLabelAt(i);
        int src = local.itemSourceAt(i);
        bool isFcc = (lab == "fcc.jpg" || lab == "fcc.png");
        if (isFcc) {
            if (fccIdx < 0) fccIdx = i;
            continue;
        }
        // Source::EMBEDDED == 1
        if (src == (int)Source::EMBEDDED && firstEmbedded < 0)
            firstEmbedded = i;
        if (!savedLabel.empty() && lab == savedLabel)
            savedIdx = i;
    }

    // 优先级: 内嵌 cover → .fcc.json 标签 → fcc.jpg
    int pick = -1;
    if (firstEmbedded >= 0) {
        // 内嵌存在时，若 .fcc.json 指定了某一张内嵌封面则用它，否则用第一张内嵌
        if (savedIdx >= 0 && local.itemSourceAt(savedIdx) == (int)Source::EMBEDDED)
            pick = savedIdx;
        else
            pick = firstEmbedded;
    } else if (savedIdx >= 0) {
        pick = savedIdx; // 目录图片等
    } else if (fccIdx >= 0) {
        pick = fccIdx;
    } else if (local.count() > 0) {
        pick = 0;
    }
    int rawSize = 0;

    // ── 解码：完全由主体 API 完成，maxDim 直接交给主体降采样 ──
    // EMBEDDED → host decode_image_memory(maxDim)
    // DIRECTORY_FILE → host decode_image_file(maxDim)
    // (列表项零解码登记; 选中项按需解码。host 单缓冲返回降采样像素,
    //  故本函数只解一次 — out.w/h 即缩略尺寸; origW/H 由 host 的
    //  decode_image_memory outOrigW/H 或二次全尺寸探测提供)
    auto decodeIdx = [&](int idx) -> bool {
        const void* raw = local.itemRawAt(idx, &rawSize);
        if (raw && rawSize > 0) {
            if (decodeImageData((const uint8_t*)raw, (size_t)rawSize, maxDim,
                                out.rgba, out.w, out.h, &out.origW, &out.origH)) {
                return true;
            }
            return false;
        }
        const char* fpath = local.itemFilePathAt(idx);
        if (fpath && fpath[0]) {
            if (decodeImageFileViaHost(fpath, maxDim, out.rgba, out.w, out.h)) {
                out.origW = out.w;  // decode_image_file 不返回 orig; 缩略场景足够
                out.origH = out.h;
                return true;
            }
        }
        return false;
    };

    if (pick < 0) return out;

    if (!decodeIdx(pick)) {
        // 主路径失败兜底：候选顺序 内嵌 → fcc.jpg
        const int fallbacks[] = { firstEmbedded, fccIdx };
        for (int fi : fallbacks) {
            if (fi < 0 || fi == pick) continue;
            if (decodeIdx(fi)) break;
        }
    }

    out.ok = !out.rgba.empty();
    return out;
}
