#pragma once
// ============================================================================
// self_seal.h — #2413(风主令) Release exe/安装程序/分享程序 运行期自校验
// ----------------------------------------------------------------------------
// 机制(MD5 封印, 构建期追加, 运行期比对):
//   封印块 24B = magic "FCCSEAL\x01"(8) + MD5(16), 追加在 PE 图像段末尾(peEnd,
//   由节表计算), 之后可随接安装/分享尾部(payload+table+trailer), 互不干扰。
//   MD5 范围 = 基础 exe 代码段 [0,peEnd), 排除 Authenticode 证书目录项 8B
//   (signtool 后签只改此项+在 peEnd 插证书 blob — 证书 blob 位于 peEnd 之后
//   天然不在哈希范围; 定位封印块时跳过 blob, 兼容 #2362 前后顺序)。
//   尾部(纯数据)由 self_installer trailer CRC32 校验 + 严格化(tailInvalid)。
//   只哈希基础 exe → 分享程序带大尾部仍恒定 ~10ms(12.6MB, CNG MD5)。
// 链路: POST_BUILD 封印 fcc/fcc_cli/installer_stub/卸载器(仅 Release);
//   stub 封印字节经 gen_stub_bytes 嵌入 fcc.exe; makeInstaller/安装写盘按
//   baseExeSize 原样透传 → 安装程序/分享程序的基础 exe 恒带有效封印。
// 门控: FCC_SELF_SEAL 仅 Release 配置定义; Debug/RelWithDebInfo 不封不校。
// ============================================================================
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#endif

namespace selfseal {

static const size_t kBlock = 24;
static const char kMagic[8] = {'F', 'C', 'C', 'S', 'E', 'A', 'L', '\x01'};

inline uint16_t rd16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}
inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

// PE 布局: peEnd=图像段文件末尾(节表最大 raw 区间), secDir=证书目录项
// (DataDirectory[SECURITY])文件偏移, 无则 0。失败置 *why。
inline bool peLayout(const uint8_t* buf, size_t n, size_t* peEnd,
                     size_t* secDir, const char** why) {
    *peEnd = 0;
    *secDir = 0;
    if (n < 0x400) { *why = "file too small"; return false; }
    uint32_t lfa = rd32(buf + 0x3c);
    if (lfa < 0x40 || (uint64_t)lfa + 24 + 20 + 4 > n) {
        *why = "bad PE offset";
        return false;
    }
    if (memcmp(buf + lfa, "PE\0\0", 4) != 0) { *why = "bad PE sig"; return false; }
    uint16_t nsec = rd16(buf + lfa + 6);
    uint16_t optSz = rd16(buf + lfa + 20);
    uint64_t secTab = (uint64_t)lfa + 24 + optSz;
    if (nsec == 0 || nsec > 96 || secTab + 40ull * nsec > n) {
        *why = "bad section table";
        return false;
    }
    uint64_t end = 0;
    for (uint16_t i = 0; i < nsec; i++) {
        const uint8_t* s = buf + secTab + 40ull * i;
        uint32_t rawSz = rd32(s + 16), rawOff = rd32(s + 20);
        if (!rawSz) continue;  // BSS 等无盘上数据的节
        uint64_t e = (uint64_t)rawOff + rawSz;
        if (e > end) end = e;
    }
    if (!end || end > n) { *why = "bad PE image end"; return false; }
    uint16_t magic = rd16(buf + lfa + 24);
    uint64_t dirs = 0;
    bool hasDir = false;
    if (magic == 0x20b) {  // PE32+
        if ((uint64_t)lfa + 24 + 112 + 8 <= n &&
            rd32(buf + lfa + 24 + 108) >= 5) {
            dirs = (uint64_t)lfa + 24 + 112;
            hasDir = true;
        }
    } else if (magic == 0x10b) {  // PE32
        if ((uint64_t)lfa + 24 + 96 + 8 <= n &&
            rd32(buf + lfa + 24 + 92) >= 5) {
            dirs = (uint64_t)lfa + 24 + 96;
            hasDir = true;
        }
    } else {
        *why = "bad optional header";
        return false;
    }
    if (hasDir && dirs + 4 * 8 + 8 <= n) *secDir = (size_t)(dirs + 4 * 8);  // SECURITY=第4项
    *peEnd = (size_t)end;
    return true;
}

// 哈希区间构造: [0,peEnd) 排除 Authenticode 证书目录项 8B(signtool 后签
// 改写) 与 PE checksum 8B(#2523: signtool 签名会更新 checksum — 旧算法
// 未排除导致"签名后的 setup exe/内层映像"运行期校验必败)。seal 与
// verify 共用 → 前签/后签/不签 三态摘要一致。
// checksum 字段: OptionalHeader+64(PE32 与 PE32+ 同偏移), 即 lfa+24+64。
inline void sealHashRanges(const uint8_t* buf, size_t peEnd, size_t secDir,
                           std::vector<std::pair<size_t, size_t>>& out) {
    out.clear();
    uint32_t lfa = rd32(buf + 0x3c);
    const size_t ck = (size_t)lfa + 24 + 64;  // checksum 8B
    const bool hasSec = secDir != 0 && secDir + 8 <= peEnd;
    // 依次从区间 [a,b) 挖掉命中的 8B 排除点(secDir / checksum)
    auto addRange = [&](size_t a, size_t b) {
        const size_t holes[2] = {hasSec ? secDir : (size_t)-1, ck};
        // 单次线性挖洞(两个洞不重叠且都 < 区间长)
        for (int h = 0; h < 2; h++) {
            size_t p = holes[h];
            if (p == (size_t)-1) continue;
            if (p >= a && p + 8 <= b) {
                if (p > a) out.push_back({a, p});
                a = p + 8;
            }
        }
        if (b > a) out.push_back({a, b});
    };
    if (!hasSec) {
        addRange(0, peEnd);
    } else {
        addRange(0, secDir);
        addRange(secDir + 8, peEnd);
    }
}

// pos 处是否为有效封印块; 是则 *md5 指向 16B 摘要
inline bool blockAt(const uint8_t* buf, size_t n, size_t pos, const uint8_t** md5) {
    if (pos + kBlock > n) return false;
    if (memcmp(buf + pos, kMagic, 8) != 0) return false;
    if (md5) *md5 = buf + pos + 8;
    return true;
}

// 封印摘要(分块并行, CNG MD5 单流 ~420MB/s → 12.6MB 串行 30ms 超预算):
//   逻辑流 = 区间按序拼接, 总长 L; nC = L≤2MiB?1:min(8,ceil(L/2MiB));
//   块 i 长 len_i = L/nC + (i<L%nC), 起点 start_i = i*(L/nC) + min(i,L%nC);
//   d_i = MD5( u32le(i) ‖ u64le(len_i) ‖ 第 i 块字节 );
//   摘要 = MD5( u64le(L) ‖ u32le(nC) ‖ d_0‖…‖d_{nC-1} )。
// seal/verify 共用本函数 → 摘要确定性一致; 实测 12.6MB ≈ 5ms。
inline bool sealDigest(const uint8_t* buf,
                       const std::vector<std::pair<size_t, size_t>>& ranges,
                       uint8_t out[16]) {
    uint64_t L = 0;
    for (const auto& r : ranges)
        if (r.second > r.first) L += (uint64_t)(r.second - r.first);
    const uint64_t kChunk = 2ull << 20;
    uint64_t wantChunks = (L + kChunk - 1) / kChunk;
    uint32_t nC = L <= kChunk ? 1u
        : (uint32_t)(wantChunks < 8 ? wantChunks : 8);
    uint64_t base = L / nC, rem = L % nC;
    std::vector<std::array<uint8_t, 16>> dig(nC);
    std::vector<bool> okv(nC, false);
    // 块 i 的字节 = 逻辑流 [start, start+len) 按 ranges 切片喂入
    auto runChunk = [&](uint32_t i) {
        uint64_t len = base + (i < rem ? 1 : 0);
        uint64_t start = (uint64_t)i * base + (uint64_t)(i < rem ? i : rem);
        BCRYPT_ALG_HANDLE alg = nullptr;
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM,
                                                        nullptr, 0)))
            return;
        BCRYPT_HASH_HANDLE h = nullptr;
        bool ok = BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0));
        if (ok) {
            uint8_t p4[4] = {(uint8_t)i, (uint8_t)(i >> 8), (uint8_t)(i >> 16),
                             (uint8_t)(i >> 24)};
            uint8_t p8[8];
            for (int k = 0; k < 8; k++) p8[k] = (uint8_t)(len >> (8 * k));
            ok = BCRYPT_SUCCESS(BCryptHashData(h, p4, 4, 0)) &&
                 BCRYPT_SUCCESS(BCryptHashData(h, p8, 8, 0));
        }
        if (ok) {
            uint64_t cursor = 0, need = start, left = len;
            for (const auto& r : ranges) {
                if (!left) break;
                uint64_t rLen = (uint64_t)(r.second - r.first);
                if (!rLen) continue;
                if (cursor + rLen <= need) {
                    cursor += rLen;
                    continue;
                }
                uint64_t from = need > cursor ? need - cursor : 0;
                uint64_t avail = rLen - from;
                uint64_t take = avail < left ? avail : left;
                if (!BCRYPT_SUCCESS(BCryptHashData(
                        h, (PUCHAR)(buf + r.first + from), (ULONG)take, 0))) {
                    ok = false;
                    break;
                }
                left -= take;
                need += take;
                cursor += rLen;
            }
            if (left) ok = false;  // 区间总长异常(不应发生)
        }
        if (ok) ok = BCRYPT_SUCCESS(BCryptFinishHash(h, dig[i].data(), 16, 0));
        if (h) BCryptDestroyHash(h);
        BCryptCloseAlgorithmProvider(alg, 0);
        okv[i] = ok;
    };
    if (nC > 1) {
        std::vector<std::thread> th;
        th.reserve(nC - 1);
        for (uint32_t i = 1; i < nC; i++) {
            try {
                th.emplace_back([&runChunk, i] { runChunk(i); });
            } catch (...) {
                // 线程创建失败(资源受限): 该块由主线程下方补跑, 结果不变
                // (installer_stub/fcc_cli 零依赖链接, 不经 log.h — 仅诊断通道)
                OutputDebugStringA("[selfseal] chunk thread create failed"
                                   " (main-thread fallback)\n");
            }
        }
        runChunk(0);
        for (auto& t : th)
            if (t.joinable()) t.join();
    } else {
        runChunk(0);
    }
    // #2664: 任何失败块(含主线程的块0、nC==1 单块路径)都由主线程补跑一次:
    // 旧版只补跑 1..nC-1, 主线程块单次 CNG 瞬态失败(高负载下哈希对象分配
    // 失败)即整体 false, 是构建期假失败根因之一。重跑确定性一致, 真实基础
    // 设施故障仍返回 false, 篡改检测(mismatch)不受影响。
    for (uint32_t i = 0; i < nC; i++)
        if (!okv[i]) runChunk(i);
    for (uint32_t i = 0; i < nC; i++)
        if (!okv[i]) return false;
    // 汇总: MD5( u64le(L) ‖ u32le(nC) ‖ d_0… )
    std::vector<uint8_t> epilog(8 + 4 + (size_t)nC * 16);
    for (int k = 0; k < 8; k++) epilog[k] = (uint8_t)(L >> (8 * k));
    epilog[8] = (uint8_t)nC;
    epilog[9] = (uint8_t)(nC >> 8);
    epilog[10] = (uint8_t)(nC >> 16);
    epilog[11] = (uint8_t)(nC >> 24);
    for (uint32_t i = 0; i < nC; i++)
        memcpy(epilog.data() + 12 + (size_t)i * 16, dig[i].data(), 16);
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM,
                                                    nullptr, 0)))
        return false;
    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok = BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0)) &&
              BCRYPT_SUCCESS(BCryptHashData(h, epilog.data(),
                                            (ULONG)epilog.size(), 0)) &&
              BCRYPT_SUCCESS(BCryptFinishHash(h, out, 16, 0));
    if (h) BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

// 缓冲区自校验: peEnd 定位封印块(先跳 Authenticode 证书 blob), 重算 MD5 比对。
// 兼容安装/分享程序布局([PE][封印块][尾部...])。失败置 *why, *ms=耗时(可选)。
// #2664: *ms 在所有退出路径(含 peLayout/blockAt/sealDigest 早退)都记录 —
// 旧版仅在末尾设置, 失败时恒打印 0.0ms, 掩盖了 "md5 failed"(CNG 瞬态) 与
// "md5 mismatch"(内容不符) 的区分, 误导构建期随机故障定位。
inline bool verifySelfBuf(const uint8_t* buf, size_t n, const char** why,
                          double* ms = nullptr) {
    const char* dummy = "";
    if (!why) why = &dummy;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    auto stampMs = [&]() {
        if (!ms) return;
        QueryPerformanceCounter(&t1);
        *ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
    };
    size_t peEnd = 0, secDir = 0;
    if (!peLayout(buf, n, &peEnd, &secDir, why)) {
        stampMs();
        return false;
    }
    // 跳过 Authenticode 证书 blob(VA=文件偏移, signtool 置于 peEnd 处)
    size_t pos = peEnd;
    if (secDir) {
        uint32_t va = rd32(buf + secDir), sz = rd32(buf + secDir + 4);
        if (sz && (uint64_t)va + sz <= n && va == pos) pos += sz;
    }
    const uint8_t* want = nullptr;
    if (!blockAt(buf, n, pos, &want)) {
        *why = "seal block missing";
        stampMs();
        return false;
    }
    // 哈希区间: 排除证书目录项 8B 与 checksum 8B(见 sealHashRanges)
    std::vector<std::pair<size_t, size_t>> ranges;
    sealHashRanges(buf, peEnd, secDir, ranges);
    uint8_t got[16];
    if (!sealDigest(buf, ranges, got)) {
        *why = "md5 failed";
        stampMs();
        return false;
    }
    bool ok = memcmp(got, want, 16) == 0;
    if (!ok) *why = "md5 mismatch";
    stampMs();
    return ok;
}

struct MappedFile {
    void* base = nullptr;
    size_t size = 0;
    HANDLE hf = INVALID_HANDLE_VALUE, hm = nullptr;
    ~MappedFile() {
        if (base) UnmapViewOfFile(base);
        if (hm) CloseHandle(hm);
        if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
    }
};

// 路径自校验(path==nullptr → 自身 exe), 只读映射零拷贝
inline bool verifySelfPath(const wchar_t* path, const char** why,
                           double* ms = nullptr) {
    wchar_t self[MAX_PATH * 4];
    if (!path) {
        DWORD nq = GetModuleFileNameW(nullptr, self, MAX_PATH * 4);
        if (nq == 0 || nq >= MAX_PATH * 4) {
            static const char* r = "module path failed";
            if (why) *why = r;
            return false;
        }
        path = self;
    }
    MappedFile m;
    m.hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m.hf == INVALID_HANDLE_VALUE) {
        static const char* r = "open self failed";
        if (why) *why = r;
        return false;
    }
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(m.hf, &sz) || sz.QuadPart <= 0 ||
        sz.QuadPart > 0x80000000ll) {
        static const char* r = "bad self size";
        if (why) *why = r;
        return false;
    }
    m.hm = CreateFileMappingW(m.hf, nullptr, PAGE_READONLY, 0, 0, nullptr);
    m.base = m.hm ? MapViewOfFile(m.hm, FILE_MAP_READ, 0, 0, 0) : nullptr;
    if (!m.base) {
        static const char* r = "map self failed";
        if (why) *why = r;
        return false;
    }
    m.size = (size_t)sz.QuadPart;
    return verifySelfBuf((const uint8_t*)m.base, m.size, why, ms);
}

}  // namespace selfseal

#endif  // _WIN32
