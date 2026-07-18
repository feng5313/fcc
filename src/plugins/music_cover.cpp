// ============================================================================
// fcc MPV Plugin — 音乐封面图片提取与浏览 实现
// ============================================================================
#include "music_cover.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <filesystem>

// stb_image for decoding embedded picture data — plugin-local implementation
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_ONLY_GIF
#define STBI_ONLY_PSD
#define STBI_NO_STDIO
#include "stb_image.h"

namespace fs = std::filesystem;

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

static std::string pathToUtf8(const fs::path& p) {
    std::wstring ws = p.wstring();
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return p.string();
    std::string s(len - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, s.data(), len, nullptr, nullptr);
    return s;
}
#else
static std::string pathToUtf8(const fs::path& p) { return p.string(); }
#endif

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
    } else {
        // 音乐内嵌封面：不比较，每次都视为不同
        m_fingerprint.clear();
    }
}

const std::string& MusicCover::fingerprint() const {
    return m_fingerprint;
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
        size_t rawSize = pics[i].size();
        Item item;
        item.source = Source::EMBEDDED;
        item.rawData = std::move(pics[i]);
        item.itemLabel = "Cover " + std::to_string(validCount + 1);
        // 立即验证可解码性：跳过损坏/不支持格式的内嵌图片
        // 避免后续 getPixels 失败导致 display override 永远不更新
        if (ensureDecoded(item)) {
            m_items.push_back(std::move(item));
            validCount++;
        } else {
            pluginLog("[音乐封面] 跳过无法解码的内嵌图片 (%zu bytes, %s)\n",
                      rawSize, ext.c_str());
        }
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

    static const char* imgExts[] = {
        ".jpg", ".jpeg", ".png", ".gif", ".webp", ".bmp", ".tif", ".tiff"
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

    for (const auto& imgPath : dirImages) {
        Item item;
        item.source = Source::DIRECTORY_FILE;
        item.filePath = pathToUtf8(imgPath);
        item.itemLabel = imgPath.filename().string();
        m_items.push_back(std::move(item));
    }
    pluginLog("[音乐封面] 目录图片: %zu 张\n", dirImages.size());
}

int MusicCover::build(const std::string& musicPath) {
    pluginLog("[封面] build 调用: musicPath='%s' lastPath='%s' items=%zu\n",
              musicPath.c_str(), m_lastPath.c_str(), m_items.size());
    if (musicPath == m_lastPath && !m_items.empty()) return (int)m_items.size();

    reset();
    m_lastPath = musicPath;
    m_buildGen++;

    // 1. Music's embedded images (提取后直接作为可显示封面，不依赖mpv渲染)
    buildEmbedded(musicPath);

    // 2. Program's embedded fcc.jpg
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

    // 3. Directory images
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
            m_items.push_back(std::move(item));
        }
    }

    pluginLog("[音乐封面] 封面列表构建完成: %zu 项\n", m_items.size());
    updateFingerprint();
    return (int)m_items.size();
}

int MusicCover::navigate(int direction) {
    if (m_items.size() <= 1) return m_idx;
    int n = (int)m_items.size();
    m_idx = ((m_idx + direction) % n + n) % n;
    updateFingerprint();
    return m_idx;
}

bool MusicCover::navigateToLabel(const std::string& label) {
    if (label.empty()) return false;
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

bool MusicCover::select(int idx) {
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
    Item item;
    item.source = Source::DIRECTORY_FILE;
    item.filePath = path;
    size_t lastSlash = path.find_last_of("/\\");
    item.itemLabel = (lastSlash != std::string::npos) ? path.substr(lastSlash + 1) : path;
    if (!ensureDecoded(item)) {
        pluginLog("[音乐封面] 加载外部文件解码失败: %s\n", path.c_str());
        return false;
    }
    m_items.push_back(std::move(item));
    m_idx = (int)m_items.size() - 1;
    updateFingerprint();
    pluginLog("[音乐封面] 加载外部文件: %s (idx=%d)\n", path.c_str(), m_idx);
    return true;
}

void MusicCover::reset() {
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

bool MusicCover::ensureDecoded(Item& item) {
    if (item.decoded) return item.decW > 0;

    if (item.source == Source::DIRECTORY_FILE) {
        auto fileData = readFileAll(item.filePath);
        if (fileData.empty()) return false;
        int w, h, ch;
        unsigned char* px = stbi_load_from_memory(fileData.data(), (int)fileData.size(), &w, &h, &ch, 4);
        if (!px) return false;
        item.decodedRGBA.assign(px, px + (size_t)w*h*4);
        item.decW = w; item.decH = h;
        stbi_image_free(px);
        item.decoded = true;
    } else if (item.source == Source::EMBEDDED) {
        int w, h, ch;
        unsigned char* px = stbi_load_from_memory(item.rawData.data(), (int)item.rawData.size(), &w, &h, &ch, 4);
        if (!px) {
            pluginLog("[MusicCover] decode FAILED: %s (%zu bytes)\n", item.itemLabel.c_str(), item.rawData.size());
            return false;
        }
        item.decodedRGBA.assign(px, px + (size_t)w*h*4);
        item.decW = w; item.decH = h;
        stbi_image_free(px);
        item.decoded = true;
    }
    return item.decW > 0;
}

bool MusicCover::getPixels(const uint8_t** outPx, int* outW, int* outH) {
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
