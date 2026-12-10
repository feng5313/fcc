#pragma once
// 整文件读取统一 util (#3307 refine3 项12)
// 统一默认上限 100MB（原各处 64MB/100MB/2GB 不一致）；特殊调用方显式传 cap。
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fileio {

inline bool readWholeFile(const std::string& utf8Path, std::vector<uint8_t>& out,
                          size_t capBytes = 100 * 1024 * 1024) {
    std::ifstream f(std::filesystem::u8path(utf8Path), std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    size_t sz = (size_t)f.tellg();
    if (sz == 0 || sz > capBytes) return false;
    f.seekg(0);
    out.resize(sz);
    f.read((char*)out.data(), (std::streamsize)sz);
    return f.good() || f.eof();
}

} // namespace fileio