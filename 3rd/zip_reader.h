// zip_reader.h — 最小ZIP读取器 (STORED + DEFLATE)
// 用于OpenRaster(.ora)格式读取
// fcc自身保存ora时使用STORED模式, Krita等第三方工具使用DEFLATE压缩
// DEFLATE解压使用stb_image内置的zlib解码器 (stbi_zlib_decode_noheader_malloc)
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
#include <string>

// 声明stb_image的zlib解码函数 (raw DEFLATE, 无zlib头)
// 该函数在包含STB_IMAGE_IMPLEMENTATION的编译单元中定义
#ifdef __cplusplus
extern "C" {
#endif
char *stbi_zlib_decode_noheader_malloc(const char *buffer, int len, int *outlen);
void  stbi_image_free(void *retval_from_stbi_load);
#ifdef __cplusplus
}
#endif

struct ZipFileEntry {
    std::string name;
    uint32_t crc32_val = 0;
    uint32_t compressedSize = 0;
    uint32_t uncompressedSize = 0;
    uint32_t localHeaderOffset = 0;
    uint16_t compressionMethod = 0; // 0=STORED, 8=DEFLATE
};

// 从内存解析ZIP, 返回所有文件条目
inline std::vector<ZipFileEntry> zipReadEntries(const uint8_t* data, size_t size) {
    std::vector<ZipFileEntry> entries;
    if (size < 22) return entries;

    auto readU16 = [](const uint8_t* p) -> uint16_t { return (uint16_t)(p[0] | (p[1] << 8)); };
    auto readU32 = [](const uint8_t* p) -> uint32_t { return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); };

    // 从末尾查找 EOCD (End of Central Directory Record): 签名 0x06054b50
    size_t eocdOffset = (size_t)-1;
    size_t scanStart = (size >= 65558) ? size - 65558 : 0;
    for (size_t i = size - 22 + 1; i-- > scanStart; ) {
        if (data[i]==0x50 && data[i+1]==0x4b && data[i+2]==0x05 && data[i+3]==0x06) {
            eocdOffset = i; break;
        }
    }
    if (eocdOffset == (size_t)-1) return entries;

    uint16_t numEntries = readU16(data + eocdOffset + 10);
    uint32_t cdOffset = readU32(data + eocdOffset + 16);
    if (cdOffset >= size) return entries;

    size_t pos = cdOffset;
    for (uint16_t i = 0; i < numEntries && pos + 46 <= size; i++) {
        if (data[pos]!=0x50 || data[pos+1]!=0x4b || data[pos+2]!=0x01 || data[pos+3]!=0x02) break;
        ZipFileEntry e;
        e.compressionMethod = readU16(data + pos + 10);
        e.crc32_val = readU32(data + pos + 16);
        e.compressedSize = readU32(data + pos + 20);
        e.uncompressedSize = readU32(data + pos + 24);
        uint16_t nameLen = readU16(data + pos + 28);
        uint16_t extraLen = readU16(data + pos + 30);
        uint16_t commentLen = readU16(data + pos + 32);
        e.localHeaderOffset = readU32(data + pos + 42);
        if (pos + 46 + nameLen <= size)
            e.name.assign((const char*)(data + pos + 46), nameLen);
        entries.push_back(e);
        pos += 46 + nameLen + extraLen + commentLen;
    }
    return entries;
}

// 提取ZIP条目到内存 (仅STORED模式)
inline std::vector<uint8_t> zipExtractFile(const uint8_t* data, size_t size, const ZipFileEntry& entry) {
    auto readU16 = [](const uint8_t* p) -> uint16_t { return (uint16_t)(p[0] | (p[1] << 8)); };

    size_t lho = entry.localHeaderOffset;
    if (lho + 30 > size) return {};
    if (data[lho]!=0x50 || data[lho+1]!=0x4b || data[lho+2]!=0x03 || data[lho+3]!=0x04) return {};

    uint16_t nameLen = readU16(data + lho + 26);
    uint16_t extraLen = readU16(data + lho + 28);
    size_t dataOffset = lho + 30 + nameLen + extraLen;
    size_t compSize = entry.compressedSize;
    if (dataOffset + compSize > size) return {};

    if (entry.compressionMethod == 0) {
        return std::vector<uint8_t>(data + dataOffset, data + dataOffset + compSize);
    }
    // DEFLATE: 使用stb_image内置的zlib解码器解压raw deflate数据
    if (entry.compressionMethod == 8) {
        int outLen = 0;
        char* decompressed = stbi_zlib_decode_noheader_malloc(
            (const char*)(data + dataOffset), (int)compSize, &outLen);
        if (!decompressed || outLen <= 0) {
            if (decompressed) stbi_image_free(decompressed);
            return {};
        }
        std::vector<uint8_t> result(decompressed, decompressed + outLen);
        stbi_image_free(decompressed);
        return result;
    }
    return {};
}

inline int zipFindFile(const std::vector<ZipFileEntry>& entries, const std::string& name) {
    for (size_t i = 0; i < entries.size(); i++) {
        if (entries[i].name == name) return (int)i;
    }
    return -1;
}
