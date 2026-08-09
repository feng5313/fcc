// ============================================================================
// image_meta.cpp — 图片元数据读写实现
//
// JPEG: 在SOI后插入自定义APP2段 [FF E2] [len] "FCCmeta\0" [JSON data]
// PNG:  在IEND前插入 tEXt chunk [len] "tEXt" "fcc-meta\0" [JSON data] [CRC]
// ============================================================================
#include "image_meta.h"
#include "file_write_guard.h"
#include "log.h"
#include <fstream>
#include <vector>
#include <cstring>
#include <cstdint>
#include <filesystem>

namespace fs = std::filesystem;
namespace image_meta {

// JPEG magic: "FCCmeta\0" (8 bytes)
static const uint8_t JPEG_MAGIC[8] = {'I', 'C', 'C', 'm', 'e', 't', 'a', 0};

// PNG text keyword
static const char* PNG_KEYWORD = "fcc-meta";

// PNG signature
static const uint8_t PNG_SIG[8] = {137, 80, 78, 71, 13, 10, 26, 10};

// ============================================================================
// 工具函数
// ============================================================================

static std::string getExt(const std::string& path) {
    size_t pos = path.find_last_of('.');
    if (pos == std::string::npos) return "";
    std::string ext = path.substr(pos + 1);
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    return ext;
}

static bool readFileAll(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream f(fs::u8path(path), std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    size_t sz = (size_t)f.tellg();
    if (sz == 0 || sz > 100 * 1024 * 1024) return false;
    f.seekg(0);
    out.resize(sz);
    f.read((char*)out.data(), sz);
    return f.good() || f.eof();
}

static bool writeFileAll(const std::string& path, const std::vector<uint8_t>& data) {
    std::ofstream f(fs::u8path(path), std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write((const char*)data.data(), data.size());
    return f.good();
}

// ============================================================================
// 检测格式
// ============================================================================

bool supportsMetadata(const std::string& imagePath) {
    // 通过文件头判断而非扩展名，更可靠
    std::vector<uint8_t> header(16);
    std::ifstream f(fs::u8path(imagePath), std::ios::binary);
    if (!f.read((char*)header.data(), 16)) {
        // 文件太小或无法读取，用扩展名判断
        std::string ext = getExt(imagePath);
        return ext == "jpg" || ext == "jpeg" || ext == "png";
    }
    size_t readN = (size_t)f.gcount();

    // JPEG: FF D8
    if (readN >= 2 && header[0] == 0xFF && header[1] == 0xD8) return true;
    // PNG: signature
    if (readN >= 8 && memcmp(header.data(), PNG_SIG, 8) == 0) return true;

    return false;
}

// ============================================================================
// JPEG 元数据读写
// ============================================================================

static std::string jpegReadMeta(const std::vector<uint8_t>& data) {
    if (data.size() < 4 || data[0] != 0xFF || data[1] != 0xD8) return "";

    // 收集所有 FCCmeta APP2 段的 payload（支持多段拆分写入）
    std::string result;
    size_t pos = 2; // skip SOI
    while (pos + 3 < data.size()) {
        if (data[pos] != 0xFF) { pos++; continue; }
        // skip padding 0xFF bytes
        while (pos < data.size() && data[pos] == 0xFF) pos++;
        if (pos >= data.size()) break;

        uint8_t marker = data[pos++];

        // Standalone markers (no length field)
        if (marker == 0xD9 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7))
            continue;

        // SOS — stop scanning
        if (marker == 0xDA) break;

        // Read segment length (big-endian, includes length field)
        if (pos + 1 >= data.size()) break;
        uint16_t segLen = ((uint16_t)data[pos] << 8) | data[pos + 1];
        if (segLen < 2 || pos + segLen > data.size()) break;

        // Check for our APP2 segment
        if (marker == 0xE2 && segLen >= 2 + 8) {
            if (memcmp(&data[pos + 2], JPEG_MAGIC, 8) == 0) {
                size_t dataStart = pos + 2 + 8;
                size_t dataLen = segLen - 2 - 8;
                result.append((const char*)&data[dataStart], dataLen);
            }
        }

        pos += segLen;
    }
    return result;
}

static std::vector<uint8_t> jpegWriteMeta(const std::vector<uint8_t>& src, const std::string& meta) {
    if (src.size() < 4 || src[0] != 0xFF || src[1] != 0xD8) return src;  // 非JPEG，原样返回

    // JPEG APP2 segment: segLen = 2 (length field) + 8 (magic) + payload
    // 单段最大payload = 65533 - 8 = 65525 字节
    // 支持多段拆分: 大于单段限制时自动拆分为多个APP2段，读取时按顺序合并
    const size_t MAX_PAYLOAD_PER_SEG = 65533 - 8;
    size_t metaLen = meta.size();

    // 生成所有 FCCmeta APP2 段数据（可能多段）
    std::vector<std::vector<uint8_t>> segments;
    size_t offset = 0;
    while (offset < metaLen) {
        size_t chunkLen = std::min(metaLen - offset, MAX_PAYLOAD_PER_SEG);
        uint16_t segLen = (uint16_t)(2 + 8 + chunkLen);

        std::vector<uint8_t> segData;
        segData.push_back(0xFF);
        segData.push_back(0xE2); // APP2
        segData.push_back((segLen >> 8) & 0xFF);
        segData.push_back(segLen & 0xFF);
        segData.insert(segData.end(), JPEG_MAGIC, JPEG_MAGIC + 8);
        segData.insert(segData.end(), meta.begin() + offset, meta.begin() + offset + chunkLen);
        segments.push_back(std::move(segData));

        offset += chunkLen;
    }

    if (segments.empty()) {
        // meta为空，仍写入一个空段以覆盖旧数据
        std::vector<uint8_t> segData;
        segData.push_back(0xFF);
        segData.push_back(0xE2);
        uint16_t segLen = 2 + 8; // length + magic, no payload
        segData.push_back((segLen >> 8) & 0xFF);
        segData.push_back(segLen & 0xFF);
        segData.insert(segData.end(), JPEG_MAGIC, JPEG_MAGIC + 8);
        segments.push_back(std::move(segData));
    }

    // Build output: SOI + all our segments + rest (minus old magic segments)
    std::vector<uint8_t> out;
    out.reserve(src.size() + segments.size() * (65533 + 12));
    out.push_back(0xFF);
    out.push_back(0xD8); // SOI

    // Insert all our segments right after SOI
    for (const auto &seg : segments)
        out.insert(out.end(), seg.begin(), seg.end());

    // Copy remaining segments, skipping old magic segments
    size_t pos = 2; // after SOI
    bool firstNonAPP = false;
    while (pos + 1 < src.size()) {
        if (src[pos] != 0xFF) { out.push_back(src[pos++]); continue; }
        while (pos < src.size() && src[pos] == 0xFF) pos++;
        if (pos >= src.size()) break;

        uint8_t marker = src[pos];

        // Standalone marker
        if (marker == 0xD9 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            out.push_back(0xFF);
            out.push_back(marker);
            pos++;
            continue;
        }

        // Read segment length
        if (pos + 2 >= src.size()) break;
        pos++; // skip marker byte
        uint16_t slen = ((uint16_t)src[pos] << 8) | src[pos + 1];
        if (slen < 2 || pos + slen > src.size()) break;

        // Skip old APP2 with our magic
        if (marker == 0xE2 && slen >= 10 &&
            memcmp(&src[pos + 2], JPEG_MAGIC, 8) == 0) {
            pos += slen;
            continue;
        }

        // Copy this segment
        out.push_back(0xFF);
        out.push_back(marker);
        out.insert(out.end(), src.begin() + pos, src.begin() + pos + slen);
        pos += slen;

        // SOS: copy rest of file as-is
        if (marker == 0xDA) {
            out.insert(out.end(), src.begin() + pos, src.end());
            break;
        }
    }

    return out;
}

// ============================================================================
// PNG CRC32 (per PNG spec)
// ============================================================================
static uint32_t pngCRC(const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++)
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

static std::string pngReadMeta(const std::vector<uint8_t>& data) {
    if (data.size() < 8 || memcmp(data.data(), PNG_SIG, 8) != 0) return "";

    size_t pos = 8;
    while (pos + 8 <= data.size()) {
        uint32_t chunkLen = ((uint32_t)data[pos] << 24) | ((uint32_t)data[pos+1] << 16) |
                            ((uint32_t)data[pos+2] << 8) | data[pos+3];
        char type[5] = {0};
        memcpy(type, &data[pos + 4], 4);

        if (chunkLen > data.size() - pos - 12) break; // overflow protection

        if (strcmp(type, "tEXt") == 0) {
            const uint8_t* chunkData = &data[pos + 8];
            // Find NUL separator
            size_t kwLen = 0;
            while (kwLen < chunkLen && chunkData[kwLen] != 0) kwLen++;
            if (kwLen < chunkLen) {
                std::string keyword((const char*)chunkData, kwLen);
                if (keyword == PNG_KEYWORD) {
                    size_t textStart = kwLen + 1;
                    size_t textLen = chunkLen - textStart;
                    return std::string((const char*)(chunkData + textStart), textLen);
                }
            }
        }

        pos += 12 + chunkLen; // length(4) + type(4) + data + CRC(4)
        if (strcmp(type, "IEND") == 0) break;
    }
    return "";
}

static std::vector<uint8_t> pngWriteMeta(const std::vector<uint8_t>& src, const std::string& meta) {
    if (src.size() < 8 || memcmp(src.data(), PNG_SIG, 8) != 0) return src;

    // Build new tEXt chunk
    std::string kw = PNG_KEYWORD;
    size_t textChunkLen = kw.size() + 1 + meta.size(); // keyword + NUL + text
    std::vector<uint8_t> newChunk;

    // Chunk length (big-endian)
    newChunk.push_back((textChunkLen >> 24) & 0xFF);
    newChunk.push_back((textChunkLen >> 16) & 0xFF);
    newChunk.push_back((textChunkLen >> 8) & 0xFF);
    newChunk.push_back(textChunkLen & 0xFF);
    // Type
    newChunk.insert(newChunk.end(), {'t', 'E', 'X', 't'});
    // Data: keyword + NUL + text
    newChunk.insert(newChunk.end(), kw.begin(), kw.end());
    newChunk.push_back(0);
    newChunk.insert(newChunk.end(), meta.begin(), meta.end());
    // CRC
    uint32_t crc = pngCRC(&newChunk[4], 4 + textChunkLen); // CRC covers type+data
    newChunk.push_back((crc >> 24) & 0xFF);
    newChunk.push_back((crc >> 16) & 0xFF);
    newChunk.push_back((crc >> 8) & 0xFF);
    newChunk.push_back(crc & 0xFF);

    // Rebuild PNG: copy all chunks except old "fcc-meta" tEXt, insert new before IEND
    std::vector<uint8_t> out;
    out.reserve(src.size() + newChunk.size());
    out.insert(out.end(), PNG_SIG, PNG_SIG + 8); // signature

    size_t pos = 8;
    while (pos + 8 <= src.size()) {
        uint32_t chunkLen = ((uint32_t)src[pos] << 24) | ((uint32_t)src[pos+1] << 16) |
                            ((uint32_t)src[pos+2] << 8) | src[pos+3];
        char type[5] = {0};
        memcpy(type, &src[pos + 4], 4);

        if (chunkLen > src.size() - pos - 12) {
            // Overflow — copy rest and stop
            out.insert(out.end(), src.begin() + pos, src.end());
            break;
        }

        if (strcmp(type, "IEND") == 0) {
            // Insert our chunk before IEND
            out.insert(out.end(), newChunk.begin(), newChunk.end());
        }

        // Skip old "fcc-meta" tEXt chunks
        if (strcmp(type, "tEXt") == 0 && chunkLen >= kw.size() + 1) {
            const uint8_t* cd = &src[pos + 8];
            if (memcmp(cd, kw.data(), kw.size()) == 0 && cd[kw.size()] == 0) {
                pos += 12 + chunkLen;
                continue; // skip old meta
            }
        }

        // Copy this chunk
        out.insert(out.end(), src.begin() + pos, src.begin() + pos + 12 + chunkLen);
        pos += 12 + chunkLen;

        if (strcmp(type, "IEND") == 0) break;
    }

    return out;
}

// ============================================================================
// 公共 API
// ============================================================================

std::string readMeta(const std::string& imagePath) {
    std::vector<uint8_t> data;
    if (!readFileAll(imagePath, data)) return "";
    return readMetaFromMemory(data.data(), data.size());
}

std::string readMetaFromMemory(const uint8_t* data, size_t size) {
    if (!data || size < 2) return "";

    // JPEG
    if (data[0] == 0xFF && data[1] == 0xD8) {
        std::vector<uint8_t> vec(data, data + size);
        return jpegReadMeta(vec);
    }

    // PNG
    if (size >= 8 && memcmp(data, PNG_SIG, 8) == 0) {
        std::vector<uint8_t> vec(data, data + size);
        return pngReadMeta(vec);
    }

    return "";
}

bool writeMeta(const std::string& imagePath, const std::string& data) {
    FileWriteGuard writeGuard;
    std::vector<uint8_t> src;
    if (!readFileAll(imagePath, src)) return false;

    std::vector<uint8_t> out;

    // JPEG
    if (src.size() >= 2 && src[0] == 0xFF && src[1] == 0xD8) {
        out = jpegWriteMeta(src, data);
    }
    // PNG
    else if (src.size() >= 8 && memcmp(src.data(), PNG_SIG, 8) == 0) {
        out = pngWriteMeta(src, data);
    }
    else {
        return false; // unsupported format
    }

    if (out.empty()) return false;
    return writeFileAll(imagePath, out);
}

std::vector<uint8_t> writeMetaToMemory(const uint8_t* srcData, size_t srcSize,
                                        const std::string& meta) {
    if (!srcData || srcSize < 2) return {};

    // JPEG
    if (srcData[0] == 0xFF && srcData[1] == 0xD8) {
        std::vector<uint8_t> src(srcData, srcData + srcSize);
        return jpegWriteMeta(src, meta);
    }

    // PNG
    if (srcSize >= 8 && memcmp(srcData, PNG_SIG, 8) == 0) {
        std::vector<uint8_t> src(srcData, srcData + srcSize);
        return pngWriteMeta(src, meta);
    }

    return {};
}

} // namespace image_meta
