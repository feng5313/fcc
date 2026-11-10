// ============================================================================
// selfseal.cpp — #2413(风主令) Release exe MD5 封印工具（构建期 host 工具）
// ----------------------------------------------------------------------------
// 用法:
//   selfseal seal <exe> [config]   追加 24B 封印块(magic+MD5) 到 PE 图像段末尾;
//                                  config 给定且非 Release 时跳过(POST_BUILD 全
//                                  配置触发, 由本参数门控); 已封印→校验通过即
//                                  幂等退出, 校验失败经 #2664 瞬态重试后仍败
//                                  =exit 1(暴露异常状态)。
//   selfseal check <exe>           校验封印并打印耗时与原因, exit 0/1(构建验证用)。
// #2664(风主令): install.bat 随机报 "already sealed, verify FAILED (0.0ms)" —
//   单次校验在共享构建树上会随机瞬态失败: (a)系统高负载(多 MSBuild 并行链接)
//   下 CNG 哈希对象分配失败 → sealDigest 内容无关地 return false; (b)并发构建
//   重链/封印同一 exe 期间读到撕裂内容 → md5 mismatch; (c)封印写与其他进程的
//   共享冲突。全部失败路径按 200/500/1000/2000ms 退避、重读重试共 5 次; 真实
//   篡改/损坏每次必败不会被重试掩盖, 仍 exit 1 中止构建。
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

// #2664: 瞬态失败重试参数(见文件头注释)。Sleep 期间不持有任何文件句柄。
static const int kSealAttempts = 5;
static const DWORD kSealBackoffMs[kSealAttempts] = {0, 200, 500, 1000, 2000};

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
    // #2664: 每轮重读文件(撕裂读自愈) — 失败仅在最后一轮报 ERROR 退出 1。
    for (int attempt = 1;; attempt++) {
        const bool last = attempt >= kSealAttempts;
        if (attempt > 1) Sleep(kSealBackoffMs[attempt - 1]);
        std::vector<uint8_t> buf;
        if (!readFileAll(path, buf)) {
            if (last) {
                printf("[selfseal] ERROR: cannot read file\n");
                return 1;
            }
            printf("[selfseal] NOTE: cannot read file - transient? retry %d/%d\n",
                   attempt, kSealAttempts);
            continue;
        }
        size_t peEnd = 0, secDir = 0;
        size_t pos = sealPosOf(buf, &peEnd, &secDir);
        if (pos == (size_t)-1) {
            if (last) {
                printf("[selfseal] ERROR: not a valid PE\n");
                return 1;
            }
            printf("[selfseal] NOTE: not a valid PE yet - transient? retry %d/%d\n",
                   attempt, kSealAttempts);
            continue;
        }
        // 已封印: 校验后幂等退出(重复 POST_BUILD / 增量空跑)
        const uint8_t* old = nullptr;
        if (selfseal::blockAt(buf.data(), buf.size(), pos, &old)) {
            const char* why = nullptr;
            double ms = 0;
            bool ok = selfseal::verifySelfBuf(buf.data(), buf.size(), &why, &ms);
            if (ok) {
                printf("[selfseal] already sealed, verify OK (%.1fms)\n", ms);
                return 0;
            }
            if (last) {
                printf("[selfseal] already sealed, verify FAILED (%.1fms, %s) "
                       "after %d attempts\n",
                       ms, why ? why : "?", kSealAttempts);
                return 1;
            }
            printf("[selfseal] NOTE: verify failed (%.1fms, %s) - transient? "
                   "retry %d/%d\n",
                   ms, why ? why : "?", attempt, kSealAttempts);
            continue;
        }
        // 新封印仅接受"无尾部数据"的新鲜链接产物(peEnd==文件末尾, 允许
        // Authenticode blob 等前缀偏移) — 带安装尾部的文件不属于 POST_BUILD 场景
        if (pos != buf.size()) {
            if (last) {
                printf("[selfseal] ERROR: unexpected trailing data (%zu bytes, "
                       "seal pos %zu)\n",
                       buf.size() - pos, pos);
                return 1;
            }
            printf("[selfseal] NOTE: trailing data in flux (%zu bytes) - "
                   "transient? retry %d/%d\n",
                   buf.size() - pos, attempt, kSealAttempts);
            continue;
        }
        std::vector<std::pair<size_t, size_t>> ranges;
        selfseal::sealHashRanges(buf.data(), peEnd, secDir, ranges);
        uint8_t md5[16];
        if (!selfseal::sealDigest(buf.data(), ranges, md5)) {
            if (last) {
                printf("[selfseal] ERROR: md5 failed\n");
                return 1;
            }
            printf("[selfseal] NOTE: md5 failed - transient? retry %d/%d\n",
                   attempt, kSealAttempts);
            continue;
        }
        uint8_t block[selfseal::kBlock];
        memcpy(block, selfseal::kMagic, 8);
        memcpy(block + 8, md5, 16);
        HANDLE h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (last) {
                printf("[selfseal] ERROR: cannot open for write (%lu)\n",
                       (unsigned long)GetLastError());
                return 1;
            }
            printf("[selfseal] NOTE: cannot open for write yet (%lu) - "
                   "transient? retry %d/%d\n",
                   (unsigned long)GetLastError(), attempt, kSealAttempts);
            continue;
        }
        LARGE_INTEGER off;
        off.QuadPart = (LONGLONG)pos;
        DWORD wr = 0;
        BOOL ok = SetFilePointerEx(h, off, nullptr, FILE_BEGIN) &&
                  WriteFile(h, block, sizeof(block), &wr, nullptr) &&
                  wr == sizeof(block);
        DWORD werr = GetLastError();  // CloseHandle 前快照, 防 last-error 被覆盖
        CloseHandle(h);
        if (!ok) {
            if (last) {
                printf("[selfseal] ERROR: write failed (%lu)\n",
                       (unsigned long)werr);
                return 1;
            }
            printf("[selfseal] NOTE: write failed (%lu) - transient? retry %d/%d\n",
                   (unsigned long)werr, attempt, kSealAttempts);
            continue;
        }
        printf("[selfseal] sealed %zu bytes (md5=%02x%02x%02x%02x...)\n",
               buf.size(), md5[0], md5[1], md5[2], md5[3]);
        return 0;
    }
}

static int doCheck(const wchar_t* path) {
    // #2664: 与 seal 同款瞬态重试(verifySelfPath 每轮重新打开/映射文件)。
    for (int attempt = 1;; attempt++) {
        const bool last = attempt >= kSealAttempts;
        if (attempt > 1) Sleep(kSealBackoffMs[attempt - 1]);
        const char* why = nullptr;
        double ms = 0;
        bool ok = selfseal::verifySelfPath(path, &why, &ms);
        if (ok) {
            printf("[selfseal] check OK (%.1fms, -)\n", ms);
            return 0;
        }
        if (last) {
            printf("[selfseal] check FAILED (%.1fms, %s)\n", ms,
                   why ? why : "?");
            return 1;
        }
        printf("[selfseal] NOTE: check failed (%s) - transient? retry %d/%d\n",
               why ? why : "?", attempt, kSealAttempts);
    }
}

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && wcscmp(argv[1], L"seal") == 0)
        return doSeal(argv[2], argc >= 4 ? argv[3] : nullptr);
    if (argc >= 3 && wcscmp(argv[1], L"check") == 0) return doCheck(argv[2]);
    printf("usage: selfseal seal <exe> [config] | check <exe>\n");
    return 2;
}
