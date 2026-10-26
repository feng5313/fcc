// ============================================================================
// selfseal.cpp — #2413(风主令) Release exe MD5 封印工具（构建期 host 工具）
// ----------------------------------------------------------------------------
// 用法:
//   selfseal seal <exe> [config]   追加 24B 封印块(magic+MD5) 到 PE 图像段末尾;
//                                  config 给定且非 Release 时跳过(POST_BUILD 全
//                                  配置触发, 由本参数门控); 已封印→校验通过即
//                                  幂等退出, 校验失败=exit 1(暴露异常状态)。
//   selfseal check <exe>           校验封印并打印耗时, exit 0/1(构建验证用)。
// 机制与运行期共用 src/self_seal.h: MD5 范围=[0,peEnd) 排除 Authenticode 证书
// 目录项 8B; 封印块定位跳过证书 blob — 兼容 signtool 前签/后签(#2362)。
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "self_seal.h"

static bool readFileAll(const wchar_t* path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 0x80000000ll) {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    size_t got = 0;
    while (got < out.size()) {
        DWORD rd = 0;
        DWORD chunk = (DWORD)((out.size() - got) > 0x40000000u
                                  ? 0x40000000u
                                  : (out.size() - got));
        if (!ReadFile(h, out.data() + got, chunk, &rd, nullptr) || rd == 0) {
            CloseHandle(h);
            return false;
        }
        got += rd;
    }
    CloseHandle(h);
    return true;
}

// 封印块应落的位置: peEnd(跳过 Authenticode 证书 blob — blob 先于封印块时)
static size_t sealPosOf(const std::vector<uint8_t>& buf, size_t* peEndOut,
                        size_t* secDirOut) {
    size_t peEnd = 0, secDir = 0;
    const char* why = nullptr;
    if (!selfseal::peLayout(buf.data(), buf.size(), &peEnd, &secDir, &why))
        return (size_t)-1;
    if (peEndOut) *peEndOut = peEnd;
    if (secDirOut) *secDirOut = secDir;
    size_t pos = peEnd;
    if (secDir) {
        uint32_t va = selfseal::rd32(buf.data() + secDir);
        uint32_t sz = selfseal::rd32(buf.data() + secDir + 4);
        if (sz && (uint64_t)va + sz <= buf.size() && va == pos) pos += sz;
    }
    return pos;
}

static int doSeal(const wchar_t* path, const wchar_t* config) {
    if (config && wcscmp(config, L"Release") != 0) {
        printf("[selfseal] skip (config=%ls, Release only)\n", config);
        return 0;
    }
    std::vector<uint8_t> buf;
    if (!readFileAll(path, buf)) {
        printf("[selfseal] ERROR: cannot read file\n");
        return 1;
    }
    size_t peEnd = 0, secDir = 0;
    size_t pos = sealPosOf(buf, &peEnd, &secDir);
    if (pos == (size_t)-1) {
        printf("[selfseal] ERROR: not a valid PE\n");
        return 1;
    }
    // 已封印: 校验后幂等退出(重复 POST_BUILD / 增量空跑)
    const uint8_t* old = nullptr;
    if (selfseal::blockAt(buf.data(), buf.size(), pos, &old)) {
        const char* why = nullptr;
        double ms = 0;
        bool ok = selfseal::verifySelfBuf(buf.data(), buf.size(), &why, &ms);
        printf("[selfseal] already sealed, verify %s (%.1fms)\n",
               ok ? "OK" : "FAILED", ms);
        return ok ? 0 : 1;
    }
    // 新封印仅接受"无尾部数据"的新鲜链接产物(peEnd==文件末尾, 允许 Authenticode
    // blob 等前缀偏移) — 带安装尾部的文件不属于 POST_BUILD 场景
    if (pos != buf.size()) {
        printf("[selfseal] ERROR: unexpected trailing data (%zu bytes, seal pos %zu)\n",
               buf.size() - pos, pos);
        return 1;
    }
    std::vector<std::pair<size_t, size_t>> ranges;
    if (!secDir || secDir + 8 > peEnd) {
        ranges.push_back({0, peEnd});
    } else {
        ranges.push_back({0, secDir});
        ranges.push_back({secDir + 8, peEnd});
    }
    uint8_t md5[16];
    if (!selfseal::sealDigest(buf.data(), ranges, md5)) {
        printf("[selfseal] ERROR: md5 failed\n");
        return 1;
    }
    uint8_t block[selfseal::kBlock];
    memcpy(block, selfseal::kMagic, 8);
    memcpy(block + 8, md5, 16);
    HANDLE h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        printf("[selfseal] ERROR: cannot open for write (%lu)\n",
               (unsigned long)GetLastError());
        return 1;
    }
    LARGE_INTEGER off;
    off.QuadPart = (LONGLONG)pos;
    DWORD wr = 0;
    BOOL ok = SetFilePointerEx(h, off, nullptr, FILE_BEGIN) &&
              WriteFile(h, block, sizeof(block), &wr, nullptr) &&
              wr == sizeof(block);
    CloseHandle(h);
    if (!ok) {
        printf("[selfseal] ERROR: write failed (%lu)\n",
               (unsigned long)GetLastError());
        return 1;
    }
    printf("[selfseal] sealed %zu bytes (md5=%02x%02x%02x%02x...)\n", buf.size(),
           md5[0], md5[1], md5[2], md5[3]);
    return 0;
}

static int doCheck(const wchar_t* path) {
    const char* why = nullptr;
    double ms = 0;
    bool ok = selfseal::verifySelfPath(path, &why, &ms);
    printf("[selfseal] check %s (%.1fms, %s)\n", ok ? "OK" : "FAILED", ms,
           ok ? "-" : (why ? why : "?"));
    return ok ? 0 : 1;
}

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && wcscmp(argv[1], L"seal") == 0)
        return doSeal(argv[2], argc >= 4 ? argv[3] : nullptr);
    if (argc >= 3 && wcscmp(argv[1], L"check") == 0) return doCheck(argv[2]);
    printf("usage: selfseal seal <exe> [config] | check <exe>\n");
    return 2;
}
