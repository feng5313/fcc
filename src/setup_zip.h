#pragma once
// 最小 ZIP 写出/读回 (方法 0 STORED、方法 8 raw DEFLATE)。
// 供安装包外壳与内层 payload 共用。偏移均相对调用方给出的文件缓冲。
#include <cstdint>
#include <vector>

struct SetupZipItem {
    const char* name;
    const uint8_t* data;
    size_t size;
    bool store;
};

struct SetupZipEnt {
    char name[64];
    uint16_t method = 0;
    uint32_t crc = 0;
    uint32_t compSize = 0;
    uint32_t uncompSize = 0;
    size_t dataOff = 0;
};

bool setupZipWrite(const SetupZipItem* items, size_t n, std::vector<uint8_t>& out);
bool setupZipLocate(const uint8_t* file, size_t n, size_t* zipStart);
bool setupZipList(const uint8_t* file, size_t n, size_t zipStart,
                  std::vector<SetupZipEnt>& ents);
bool setupZipExtract(const uint8_t* file, size_t n, const SetupZipEnt& ent,
                     std::vector<uint8_t>& out);
uint32_t setupCrc32(const uint8_t* d, size_t n);
