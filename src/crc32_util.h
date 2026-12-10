#pragma once
// CRC-32 (IEEE 802.3, 多项式 0xEDB88320) 统一实现 (#3307 refine3 项12)
// 表生成用函数级 static (C++11 magic statics 线程安全)，修复旧 static bool init
// 无锁双查模式双线程首帧并发读半初始化表的竞态。
#include <cstddef>
#include <cstdint>

namespace crc32u {

inline const uint32_t* table() {
    static uint32_t t[256];
    static const bool init = [] {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return true;
    }();
    (void)init;
    return t;
}

// initVal=0 为标准 CRC-32 ("123456789" → 0xCBF43926)
inline uint32_t calc(const uint8_t* d, size_t n, uint32_t initVal = 0) {
    const uint32_t* t = table();
    uint32_t c = initVal ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++)
        c = t[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

} // namespace crc32u