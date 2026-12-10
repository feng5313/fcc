// b64_util.h — base64 统一编解码 (#3301, refine3 项10 纯搬运去重)
// 收敛 15 处重复实现: particle_registry / model_rpc / editor_text / llm_ui /
// llm_agent / file_meta / file_association / editor_rpc / debug_server /
// lua_plugin / music_cover。字符表全部为标准表(RFC 4648 '+/', '='填充),
// 项目内 URL-safe 变体(svgB64Decode)不属本 util 职责(image_decoder 豁免)。
// DecodeOpts 参数化保留各历史实现的边界语义(非法字符/空白/填充处理),
// 各调用方按原语义选择选项, 禁止借机抹平差异。
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace b64 {

// ---- 编码(标准表, '='填充) — 各历史实现逐字节等价 ----
inline std::string encode(const uint8_t* data, size_t len) {
    static const char* T =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((len + 2) / 3 * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < len) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < len) v |= (uint32_t)data[i + 2];
        out += T[(v >> 18) & 63];
        out += T[(v >> 12) & 63];
        out += (i + 1 < len) ? T[(v >> 6) & 63] : '=';
        out += (i + 2 < len) ? T[v & 63] : '=';
    }
    return out;
}
inline std::string encode(const std::vector<uint8_t>& d) {
    return encode(d.data(), d.size());
}

// ---- 解码选项(纯搬运语义参数) ----
// 成员序: skipSpace, skipIllegal, stopAtPad, strict, requireNonEmpty
struct DecodeOpts {
    bool skipSpace = true;      // 跳过 ' '(多数RPC路径); false=仅跳 \n\r(editor_text原语义)
    bool skipIllegal = false;   // true=非法字符静默continue(llm_agent/debug_server/music_cover/lua原语义);
                                // false=非法即返回false(particle_registry/editor_text/llm_ui/editor_rpc原语义)
    bool stopAtPad = false;     // true=遇'='停止(lua_plugin原语义); false='='按填充符跳过
    bool strict = false;        // true=file_meta严格语义: 长度须4倍数、'='仅允许组内第3/4位、不跳任何空白
    bool requireNonEmpty = false; // true=空输入/零字节输出视为失败(llm_ui b64DecodeTo原return !out.empty())
};

// 统一解码 → vector<uint8_t>
inline bool decode(const std::string& in, std::vector<uint8_t>& out,
                   const DecodeOpts& opts = DecodeOpts()) {
    // 标准表值映射: base64字符→0-63, 其余-1
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    out.clear();
    if (opts.strict) {
        // file_meta 原语义: 4字符组逐位校验, '='仅组内第3/4位合法
        if (in.size() % 4) return false;
        out.reserve(in.size() / 4 * 3);
        for (size_t i = 0; i < in.size(); i += 4) {
            int v0 = val(in[i]), v1 = val(in[i + 1]),
                v2 = val(in[i + 2]), v3 = val(in[i + 3]);
            if (v0 < 0 || v1 < 0) return false;
            uint32_t v = (uint32_t)v0 << 18 | (uint32_t)v1 << 12;
            out.push_back(uint8_t(v >> 16));
            if (in[i + 2] != '=') {
                if (v2 < 0) return false;
                v |= (uint32_t)v2 << 6;
                out.push_back(uint8_t(v >> 8));
            }
            if (in[i + 3] != '=') {
                if (v3 < 0) return false;
                v |= (uint32_t)v3;
                out.push_back(uint8_t(v));
            }
        }
        return true;
    }
    out.reserve(in.size() / 4 * 3 + 3);
    uint32_t acc = 0;
    int bits = 0;
    for (char c : in) {
        if (opts.stopAtPad && c == '=') break;
        if (c == '=' || c == '\n' || c == '\r' ||
            (opts.skipSpace && c == ' '))
            continue;
        int v = val(c);
        if (v < 0) {
            if (!opts.skipIllegal) return false;
            continue;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((uint8_t)((acc >> bits) & 0xFF));
        }
    }
    if (opts.requireNonEmpty && out.empty()) return false;
    return true;
}

// 解码 → string (editor_text 文本载荷原语义)
inline bool decode(const std::string& in, std::string& out,
                   const DecodeOpts& opts = DecodeOpts()) {
    std::vector<uint8_t> tmp;
    if (!decode(in, tmp, opts)) return false;
    out.assign(tmp.begin(), tmp.end());
    return true;
}

// 解码 → vector 返回值形式 (llm_agent/debug_server/music_cover 原语义: skipIllegal)
inline std::vector<uint8_t> decodeVec(const std::string& in,
                                      const DecodeOpts& opts = DecodeOpts()) {
    std::vector<uint8_t> out;
    DecodeOpts o = opts;
    o.skipIllegal = true;
    decode(in, out, o);
    return out;
}

} // namespace b64
