#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define _WIN32_WINNT 0x0A00
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "pay_core.h"
#include "pay_crypto.h"
#include "pay_site.h"
#include "pay_state_fmt.h"
#include "fcc_version.h"   // FCC_VERSION_STR: 首数字=0 (0.x.x) → 限时免费态（风主钦定）

extern "C" {
extern const void* const g_rc_fps[];
extern const unsigned g_rc_fps_n;
extern const unsigned char g_rc_tbl[];
extern const unsigned g_rc_tbl_n;
}

namespace pay {

namespace {

constexpr uint64_t kSec = 10000000ULL;
constexpr uint64_t kDay = kSec * 86400;
constexpr uint64_t kYearPriceCents = 3600;
constexpr uint64_t kBadgeMinDays = 395;  // 计费未满 13 个月绝不提示付费（风主钦定）
constexpr uint64_t kChFailDelay = 30 * kDay;

static_assert(payfmt::kPlainSize == 144, "payfmt plain size mismatch");
static_assert(payfmt::kBlobSize == 212, "payfmt blob size mismatch");

// 限时免费态（内置规则，不提示用户）：版本号首数字为 0（0.x.x）→ 不计费；
// 期间成功支付（视为捐赠）→ 本机本账户永久停止计费（permFree）。
bool versionZeroStr(const char* s) { return s && s[0] == '0' && s[1] == '.'; }
#ifdef PAY_TESTS
int g_ver0Override = -1;   // 测试注入：-1=按构建版本，0/1=强制
#endif
bool version0FreeLocked() {
#ifdef PAY_TESTS
    if (g_ver0Override >= 0) return g_ver0Override == 1;
#endif
    return versionZeroStr(FCC_VERSION_STR);
}

struct PayState {
    uint32_t ver = payfmt::kStateVersion;
    uint8_t  hw[payfmt::kHwidLen] = {};
    uint64_t inst = 0;
    uint64_t anchor = 0;
    uint64_t unl = 0;
    uint64_t delSec = 0;
    uint64_t paidCents = 0;
    uint64_t oweCents = 0;
    uint64_t counter = 0;
    uint64_t spareLastTry = 0;    // 遗留占位槽（原礼遇计时），保持原偏移不动布局
    uint64_t chFail = 0;
    uint64_t permFree = 0;      // 捐赠>2年：本机本账户永久停止计费
    uint64_t pauseFrom = 0;     // 暂停计费起点（计费冻结基准）
    uint64_t pauseUntil = 0;    // 暂停结束时刻（permFree=0 时使用）
    uint64_t updLastCheck = 0;
    uint64_t lastRun = 0;
    uint32_t spareGrants = 0;     // 遗留占位槽（原奖励计数）

    bool operator==(const PayState& o) const {
        return ver == o.ver && !memcmp(hw, o.hw, sizeof(hw)) &&
               inst == o.inst && anchor == o.anchor && unl == o.unl &&
               delSec == o.delSec && paidCents == o.paidCents && oweCents == o.oweCents &&
               counter == o.counter && spareLastTry == o.spareLastTry &&
               chFail == o.chFail && permFree == o.permFree &&
               pauseFrom == o.pauseFrom && pauseUntil == o.pauseUntil &&
               updLastCheck == o.updLastCheck && lastRun == o.lastRun &&
               spareGrants == o.spareGrants;
    }
};

std::mutex g_mx;
bool g_init = false;
PayState g_st;
bool g_lastWriteOk = false;

static const uint8_t rcs_k0[16] = {
    0x31,0xd5,0x18,0x59,0x2e,0xbe,0xd6,0xd7,0x51,0xf9,0xcd,0xe3,0x3a,0xed,0x35,0x49
};
static const uint8_t rcs_k1[16] = {
    0x2a,0x11,0xc4,0x86,0x77,0x11,0x47,0x5d,0x3d,0x14,0x63,0x56,0xce,0xb2,0x53,0xea
};
uint8_t g_masterKey[payfmt::kMasterKeyLen] = {};
uint8_t g_stateKey[32] = {};
uint8_t g_resKey[32] = {};
uint8_t g_acctKey[32] = {};   // #11350 账户名绑定摘要密钥
bool g_keyReady = false;
uint8_t g_hw[payfmt::kHwidLen] = {};
bool g_hwReady = false;

std::wstring g_regKey, g_regVal, g_r2, g_r3;
bool g_pathsAreTest = false;

bool g_clockSet = false;
uint64_t g_clockNow = 0;
int g_bonusRand = -1;
uint64_t g_lastBonusDays = 0;
int g_lastBonusMult = 0;

uint64_t nowFt() {
    if (g_clockSet) return g_clockNow;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return u.QuadPart;
}

uint64_t elapsedDays(uint64_t from, uint64_t to) {
    return to > from ? (to - from) / kDay : 0;
}

void rd(const uint8_t* p, uint64_t& v) {
    v = (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
        ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
        ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}
void wr(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}
void rd32(const uint8_t* p, uint32_t& v) {
    v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
void wr32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

void ensureKeyDerived() {
    if (g_keyReady) return;
    memcpy(g_masterKey, rcs_k0, 16);
    memcpy(g_masterKey + 16, rcs_k1, 16);
    paycrypto::hkdfSha256(g_masterKey, sizeof(g_masterKey),
                          (const uint8_t*)payfmt::kHkdfSalt, sizeof(payfmt::kHkdfSalt) - 1,
                          (const uint8_t*)payfmt::kHkdfInfo, sizeof(payfmt::kHkdfInfo) - 1,
                          g_stateKey, sizeof(g_stateKey));
    paycrypto::hkdfSha256(g_masterKey, sizeof(g_masterKey),
                          (const uint8_t*)payfmt::kHkdfSalt, sizeof(payfmt::kHkdfSalt) - 1,
                          (const uint8_t*)"res", 3, g_resKey, sizeof(g_resKey));
    paycrypto::hkdfSha256(g_masterKey, sizeof(g_masterKey),
                          (const uint8_t*)payfmt::kHkdfSalt, sizeof(payfmt::kHkdfSalt) - 1,
                          (const uint8_t*)"acct", 4, g_acctKey, sizeof(g_acctKey));
    g_keyReady = true;
}

const uint8_t* ensureHw() {
    if (!g_hwReady) { paycrypto::hwidFingerprint(g_hw); g_hwReady = true; }
    return g_hw;
}

void ensurePaths() {
    if (!g_r2.empty() && !g_r3.empty()) return;
    if (g_regKey.empty()) { g_regKey = L"Software\\FlowSeeSee"; g_regVal = L"pay"; }
    if (g_r2.empty()) {
        wchar_t la[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH))
            g_r2 = std::wstring(la) + L"\\fcc\\pay.dat";
    }
    if (g_r3.empty()) {
        wchar_t exe[MAX_PATH] = {};
        DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            std::wstring e(exe);
            size_t p = e.find_last_of(L'\\');
            if (p != std::wstring::npos) g_r3 = e.substr(0, p) + L"\\fcc_pay.dat";
        }
    }
}

std::vector<uint8_t> encodeBlob(const PayState& st) {
    namespace o = payfmt::off;
    uint8_t p[payfmt::kPlainSize] = {};
    wr32(p + o::ver, st.ver);
    memcpy(p + o::hw, st.hw, 16);
    wr(p + o::inst, st.inst);
    wr(p + o::anchor, st.anchor);
    wr(p + o::unl, st.unl);
    wr(p + o::delSec, st.delSec);
    wr(p + o::paidCents, st.paidCents);
    wr(p + o::oweCents, st.oweCents);
    wr(p + o::counter, st.counter);
    wr(p + o::spareLastTry, st.spareLastTry);
    wr(p + o::chFail, st.chFail);
    wr(p + o::permFree, st.permFree);
    wr(p + o::pauseFrom, st.pauseFrom);
    wr(p + o::pauseUntil, st.pauseUntil);
    wr(p + o::updLastCheck, st.updLastCheck);
    wr(p + o::lastRun, st.lastRun);
    wr32(p + o::spareGrants, st.spareGrants);

    uint8_t iv[payfmt::kIvLen] = {};
    if (!paycrypto::randBytes(iv, sizeof(iv))) return {};

    std::vector<uint8_t> blob(payfmt::kBlobSize);
    uint8_t* aad = blob.data() + payfmt::kMacLen;
    memcpy(aad, payfmt::kMagic, 4);
    wr32(aad + 4, payfmt::kStateVersion);
    memcpy(aad + 8, iv, payfmt::kIvLen);

    uint8_t* ct = blob.data() + payfmt::kHdrLen;
    uint8_t* tag = ct + payfmt::kPlainSize;
    if (!paycrypto::aesGcm(g_stateKey, iv, aad, 20, p, sizeof(p), ct, tag, true))
        return {};

    paycrypto::hmacSha256(g_stateKey, sizeof(g_stateKey),
                         blob.data() + payfmt::kMacLen,
                         payfmt::kBlobSize - payfmt::kMacLen,
                         blob.data());
    return blob;
}

bool decodeBlob(const uint8_t* buf, size_t len, PayState& out) {
    if (len != payfmt::kBlobSize) return false;
    uint8_t mac[32];
    paycrypto::hmacSha256(g_stateKey, sizeof(g_stateKey),
                          buf + payfmt::kMacLen, payfmt::kBlobSize - payfmt::kMacLen, mac);
    if (memcmp(buf, mac, 32) != 0) return false;
    const uint8_t* aad = buf + payfmt::kMacLen;
    if (memcmp(aad, payfmt::kMagic, 4) != 0) return false;
    uint32_t ver = 0;
    rd32(aad + 4, ver);
    if (ver != payfmt::kStateVersion) return false;
    const uint8_t* iv = aad + 8;
    const uint8_t* ct = buf + payfmt::kHdrLen;
    const uint8_t* tag = ct + payfmt::kPlainSize;
    uint8_t p[payfmt::kPlainSize];
    uint8_t tagCopy[16];
    memcpy(tagCopy, tag, 16);
    if (!paycrypto::aesGcm(g_stateKey, iv, aad, 20, ct, payfmt::kPlainSize, p, tagCopy, false))
        return false;
    namespace o = payfmt::off;
    rd32(p + o::ver, out.ver);
    if (out.ver != payfmt::kStateVersion) return false;
    memcpy(out.hw, p + o::hw, 16);
    rd(p + o::inst, out.inst);       rd(p + o::anchor, out.anchor);
    rd(p + o::unl, out.unl);         rd(p + o::delSec, out.delSec);
    rd(p + o::paidCents, out.paidCents);
    rd(p + o::oweCents, out.oweCents);
    rd(p + o::counter, out.counter);
    rd(p + o::spareLastTry, out.spareLastTry);
    rd(p + o::chFail, out.chFail);
    rd(p + o::permFree, out.permFree);
    rd(p + o::pauseFrom, out.pauseFrom);
    rd(p + o::pauseUntil, out.pauseUntil);
    rd(p + o::updLastCheck, out.updLastCheck);
    rd(p + o::lastRun, out.lastRun);
    rd32(p + o::spareGrants, out.spareGrants);
    return memcmp(out.hw, ensureHw(), payfmt::kHwidLen) == 0;
}

bool readRegRaw(std::vector<uint8_t>& out) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, g_regKey.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS)
        return false;
    DWORD type = 0, cb = 0;
    LONG rc = RegQueryValueExW(k, g_regVal.c_str(), nullptr, &type, nullptr, &cb);
    if (rc != ERROR_SUCCESS || type != REG_BINARY) { RegCloseKey(k); return false; }
    out.resize(cb);
    rc = RegQueryValueExW(k, g_regVal.c_str(), nullptr, nullptr, out.data(), &cb);
    RegCloseKey(k);
    return rc == ERROR_SUCCESS;
}

bool writeRegRaw(const uint8_t* data, size_t len) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, g_regKey.c_str(), 0, nullptr, 0, KEY_WRITE,
                        nullptr, &k, nullptr) != ERROR_SUCCESS)
        return false;
    LONG rc = RegSetValueExW(k, g_regVal.c_str(), 0, REG_BINARY, data, (DWORD)len);
    RegCloseKey(k);
    return rc == ERROR_SUCCESS;
}

void makeDirs(const std::wstring& dir) {
    if (dir.empty() || GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    size_t p = dir.find_last_of(L'\\');
    if (p != std::wstring::npos) makeDirs(dir.substr(0, p));
    CreateDirectoryW(dir.c_str(), nullptr);
}

bool readFileRaw(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    out.clear();
    uint8_t buf[8192];
    DWORD got = 0;
    for (;;) {
        if (!ReadFile(f, buf, sizeof(buf), &got, nullptr)) { CloseHandle(f); return false; }
        if (got == 0) break;
        out.insert(out.end(), buf, buf + got);
        if (out.size() > payfmt::kBlobSize) { CloseHandle(f); return false; }
    }
    CloseHandle(f);
    return out.size() == payfmt::kBlobSize;
}

bool writeFileRaw(const std::wstring& path, const uint8_t* data, size_t len) {
    size_t p = path.find_last_of(L'\\');
    if (p != std::wstring::npos) makeDirs(path.substr(0, p));
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = WriteFile(f, data, (DWORD)len, &wr, nullptr) && wr == len;
    CloseHandle(f);
    return ok == TRUE;
}

bool writeRawAllLocked(const std::vector<uint8_t>& blob) {
    bool any = false;
    if (!blob.empty() && blob.size() == payfmt::kBlobSize) {
        if (writeRegRaw(blob.data(), blob.size())) any = true;
        if (!g_r2.empty() && writeFileRaw(g_r2, blob.data(), blob.size())) any = true;
        if (!g_r3.empty() && writeFileRaw(g_r3, blob.data(), blob.size())) any = true;
    }
    g_lastWriteOk = any;
    return any;
}

bool readArbitrateLocked(uint64_t now, bool createIfNone) {
    ensurePaths();
    ensureKeyDerived();
    std::vector<uint8_t> raw[3];
    readRegRaw(raw[0]);
    if (!g_r2.empty()) readFileRaw(g_r2, raw[1]);
    if (!g_r3.empty()) readFileRaw(g_r3, raw[2]);

    PayState dec[3];
    bool ok[3] = { false, false, false };
    for (int i = 0; i < 3; i++)
        if (raw[i].size() == payfmt::kBlobSize) ok[i] = decodeBlob(raw[i].data(), raw[i].size(), dec[i]);

    int best = -1;
    for (int i = 0; i < 3; i++)
        if (ok[i] && (best < 0 || dec[i].counter > dec[best].counter)) best = i;

    if (best < 0) {
        if (!createIfNone) return false;
        g_st = PayState();
        memcpy(g_st.hw, ensureHw(), payfmt::kHwidLen);
        g_st.inst = g_st.anchor = now;
        g_st.lastRun = now;
        g_st.counter = 1;
        writeRawAllLocked(encodeBlob(g_st));
        return true;
    }
    g_st = dec[best];
    writeRawAllLocked(raw[best]);
    return true;
}

bool foldLocked(uint64_t now) {
    bool ch = false;
    if (g_st.unl != 0 && now > g_st.unl) {
        uint64_t span = now - g_st.unl;
        g_st.inst += span;
        g_st.anchor += span;
        if (g_st.chFail > g_st.unl) g_st.chFail += span;
        if (g_st.permFree == 0) {
            if (g_st.pauseFrom > g_st.unl) g_st.pauseFrom += span;
            if (g_st.pauseUntil > g_st.unl) g_st.pauseUntil += span;
        }
        g_st.delSec += span / kSec;
        g_st.unl = 0;
        ch = true;
    }
    // 捐赠暂停计费窗口到期：豁免暂停跨度（anchor 前移）后恢复计费；
    // permFree 永久停止计费不恢复
    if (g_st.permFree == 0 && g_st.pauseUntil != 0 && now >= g_st.pauseUntil) {
        g_st.anchor += g_st.pauseUntil - g_st.pauseFrom;
        g_st.pauseFrom = 0;
        g_st.pauseUntil = 0;
        ch = true;
    }
    return ch;
}

// 计费冻结判定：永久停止计费或暂停窗口内 → 账期冻结在 pauseFrom
bool billingFrozenLocked(uint64_t now) {
    if (g_st.permFree != 0) return true;
    return g_st.pauseUntil != 0 && now < g_st.pauseUntil;
}

uint64_t billDaysLocked(uint64_t now) {
    uint64_t t = billingFrozenLocked(now)
                     ? g_st.pauseFrom
                     : std::max(now, g_st.lastRun);
    return elapsedDays(g_st.anchor, t);
}

uint64_t oweLocked(uint64_t now) {
    if (version0FreeLocked()) return 0;   // 限时免费：应付恒 0（不提示）
    uint64_t d = billDaysLocked(now);
    return oweForBillDays(d);
}

uint64_t daysUsedLocked(uint64_t now) {
    uint64_t t = std::max(now, g_st.lastRun);
    return elapsedDays(g_st.inst, t);
}

bool persistLocked() {
    uint64_t now = nowFt();
    foldLocked(now);
    g_st.counter++;
    if (g_st.lastRun < now) g_st.lastRun = now;
    g_st.oweCents = oweLocked(now);
    return writeRawAllLocked(encodeBlob(g_st));
}

int drawBonusMult() {
    if (g_bonusRand >= 0) return g_bonusRand;
    for (int i = 0; i < 8; i++) {
        uint8_t b = 0;
        if (!paycrypto::randBytes(&b, 1)) break;
        if (b < 252) return 2 + (int)(b % 4);   // 内部倍率 2~5（UI 不提及）
    }
    return 2;
}

#ifndef PAY_TESTS

std::atomic<uint32_t> g_rcQ{ 0 };
HANDLE g_rcMain = nullptr;
bool g_rcFast = false;
bool g_rcLearned = false;
uint64_t g_rcLearns[8] = {};
uint64_t g_rcMask = 0;
uint64_t rcLcg = 0;

uint64_t fnv1a(const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void rcSeed() {
    uint8_t b[8];
    if (!paycrypto::randBytes(b, sizeof(b))) {
        uint64_t t = (uint64_t)GetTickCount64();
        memcpy(b, &t, sizeof(b));
    }
    memcpy(&rcLcg, b, sizeof(rcLcg));
    rcLcg |= 1ULL;
}

uint32_t rcNext(uint32_t m) {
    rcLcg = rcLcg * 6364136223846793005ULL + 1442695040888963407ULL;
    return m ? (uint32_t)((rcLcg >> 33) % m) : 0u;
}

void rcQuietLoop() {
    unsigned char b[4096];
    for (unsigned i = 0; i < 4096; i++) b[i] = (unsigned char)(i * 37);
    for (;;) {
        uint64_t s = 88172645463325252ULL ^ (uint64_t)GetTickCount64();
        s |= 1ULL;
        for (unsigned i = 0; i < 4096; i++) {
            s = s * 6364136223846793005ULL + 1442695040888963407ULL;
            b[(unsigned)((s >> 33) & 4095)] ^= (unsigned char)(s >> 24);
        }
        Sleep(50 + rcNext(351));
    }
}

BOOL CALLBACK rcEnumCb(HWND w, LPARAM) {
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId()) {
        PostMessageW(w, WM_CLOSE, 0, 0);
        DestroyWindow(w);
    }
    return TRUE;
}

void rcMainQuiet() {
    EnumWindows(rcEnumCb, 0);
    FreeConsole();
    rcQuietLoop();
}

LONG WINAPI rcCrashQuiet(EXCEPTION_POINTERS*) {
    for (;;) Sleep(60000);
}

bool rcCheckTbl() {
    if (!g_keyReady) return true;
    if (g_rc_tbl_n < 96) return false;
    uint8_t mac[32];
    paycrypto::hmacSha256(g_resKey, sizeof(g_resKey),
                          g_rc_tbl, (size_t)g_rc_tbl_n - 32, mac);
    return memcmp(mac, g_rc_tbl + g_rc_tbl_n - 32, 32) == 0;
}

bool rcCheckFps() {
    if (!g_rcLearned) return true;
    unsigned n = g_rc_fps_n;
    if (n > 8) n = 8;
    for (unsigned i = 0; i < n; i++) {
        uint64_t v = fnv1a(g_rc_fps[i], 24) ^ g_rcMask;
        if (v != g_rcLearns[i]) return false;
    }
    return true;
}

bool rcCheckState() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return true;
    std::vector<uint8_t> blob = encodeBlob(g_st);
    PayState tmp;
    if (blob.empty() || blob.size() != payfmt::kBlobSize) return false;
    if (!decodeBlob(blob.data(), blob.size(), tmp)) return false;
    if (!(tmp == g_st)) return false;
    std::vector<uint8_t> raw[3];
    readRegRaw(raw[0]);
    if (!g_r2.empty()) readFileRaw(g_r2, raw[1]);
    if (!g_r3.empty()) readFileRaw(g_r3, raw[2]);
    int valid = 0;
    PayState t2;
    for (int i = 0; i < 3; i++)
        if (raw[i].size() == payfmt::kBlobSize && decodeBlob(raw[i].data(), raw[i].size(), t2))
            valid++;
    if (valid == 0 && g_lastWriteOk && g_st.counter > 1) return false;
    return true;
}

void rcEngage() {
    uint8_t* base = (uint8_t*)GetModuleHandleW(nullptr);
    size_t img = 0;
    if (base) {
        uint32_t peOff = 0;
        memcpy(&peOff, base + 0x3c, 4);
        if (peOff > 0 && peOff < 0x1000) {
            uint32_t sig = 0;
            memcpy(&sig, base + peOff, 4);
            if (sig == 0x00004550u) {
                uint32_t szImg = 0;
                memcpy(&szImg, base + peOff + 80, 4);
                if (szImg > 0x1000 && szImg < 0x40000000u) img = szImg;
            }
        }
    }
    for (int t = 0; t < 600 && g_rcMain; t++) {
        if (SuspendThread(g_rcMain) == (DWORD)-1) break;
        alignas(16) CONTEXT ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.ContextFlags = CONTEXT_CONTROL;
        BOOL okc = GetThreadContext(g_rcMain, &ctx);
        uint64_t rip = ctx.Rip;
        if (okc && img && rip >= (uint64_t)(uintptr_t)base &&
            rip < (uint64_t)(uintptr_t)base + img) {
            uint64_t rsp = (ctx.Rsp - 512) & ~15ULL;
            rsp -= 8;
            ctx.Rip = (uint64_t)(uintptr_t)rcMainQuiet;
            ctx.Rsp = rsp;
            if (SetThreadContext(g_rcMain, &ctx)) {
                ResumeThread(g_rcMain);
                break;
            }
        }
        ResumeThread(g_rcMain);
        Sleep(20 + rcNext(80));
    }
    rcQuietLoop();
}

void rcThread() {
    rcSeed();
    if (g_rcFast) {
        Sleep(1200 + rcNext(800));
        g_rcQ.store(1, std::memory_order_release);
    } else {
        Sleep(30000 + rcNext(570001));
        for (int pass = 0; pass < 64; pass++) {
            bool ok = true;
            unsigned ord = rcNext(6);
            for (unsigned s = 0; s < 3 && ok; s++) {
                switch ((ord + s) % 3) {
                case 0: ok = rcCheckTbl(); break;
                case 1: ok = rcCheckFps(); break;
                default: ok = rcCheckState(); break;
                }
            }
            if (!ok) {
                g_rcQ.store(1, std::memory_order_release);
                break;
            }
            Sleep(120000 + rcNext(780001));
        }
    }
    if (g_rcQ.load(std::memory_order_acquire)) {
        SetUnhandledExceptionFilter(rcCrashQuiet);
        Sleep(g_rcFast ? 1500 : 5000 + rcNext(55001));
        rcEngage();
    }
}

void rcStartup() {
    if (g_rcMain) return;
    HANDLE h = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                         GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS))
        h = nullptr;
    g_rcMain = h;
    uint8_t mk[8];
    paycrypto::hkdfSha256(g_masterKey, sizeof(g_masterKey),
                          (const uint8_t*)payfmt::kHkdfSalt, sizeof(payfmt::kHkdfSalt) - 1,
                          (const uint8_t*)"rcm", 3, mk, sizeof(mk));
    memcpy(&g_rcMask, mk, sizeof(g_rcMask));
    unsigned n = g_rc_fps_n;
    if (n > 8) n = 8;
    for (unsigned i = 0; i < n; i++)
        g_rcLearns[i] = fnv1a(g_rc_fps[i], 24) ^ g_rcMask;
    g_rcLearned = n > 0;
    const wchar_t* cl = GetCommandLineW();
    if (cl && wcsstr(cl, L"--res-check-now")) g_rcFast = true;
    std::thread(rcThread).detach();
}

#endif

}


// 单一计费模式：应付 = 满整年数 × 固定年费（无上限；账期轴月粒度仅供倍率/冻结机制）
uint64_t oweForBillDays(uint64_t billDays) {
    return (billDays / 365) * kYearPriceCents;
}

void init() {
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (g_init) return;
        ensureKeyDerived();
        ensurePaths();
        uint64_t now = nowFt();
        readArbitrateLocked(now, true);
        PayState before = g_st;
        bool ch = foldLocked(now);
        if (g_st.lastRun < now) { g_st.lastRun = now; ch = true; }
        g_st.oweCents = oweLocked(now);
        if (ch || !(g_st == before)) persistLocked();
        g_init = true;
    }
#ifndef PAY_TESTS
    rcStartup();
#endif
}

uint64_t daysUsed() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 0;
    uint64_t now = nowFt();
    foldLocked(now);
    return daysUsedLocked(now);
}

uint64_t oweCents() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 0;
    uint64_t now = nowFt();
    foldLocked(now);
    return oweLocked(now);
}

uint64_t paidCents() {
    std::lock_guard<std::mutex> lk(g_mx);
    return g_init ? g_st.paidCents : 0;
}

bool badgeVisible() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    if (version0FreeLocked()) return false;   // 限时免费：不提示付费（内置规则）
    uint64_t now = nowFt();
    foldLocked(now);
    // 计费未满 13 个月（395 天）绝不提示；满 13 个月且有应付年度才提醒
    return daysUsedLocked(now) >= kBadgeMinDays && oweLocked(now) > 0 &&
           now >= g_st.chFail + kChFailDelay;
}

bool channelOk() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return true;
    uint64_t now = nowFt();
    foldLocked(now);
    return now >= g_st.chFail + kChFailDelay;
}

void notifyUninstallEvent() {
    std::lock_guard<std::mutex> lk(g_mx);
    ensureKeyDerived();
    ensurePaths();
    uint64_t now = nowFt();
    readArbitrateLocked(now, true);
    foldLocked(now);
    g_st.unl = now;
    if (g_st.lastRun < now) g_st.lastRun = now;
    persistLocked();
}

bool applyYearlyPayment() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    uint64_t now = nowFt();
    foldLocked(now);
    uint64_t billDays = billDaysLocked(now);
    g_st.paidCents += kYearPriceCents;
    if (version0FreeLocked()) {
        // 限时免费期：主动支付视为捐赠，成功落账 → 本机本账户永久停止计费
        //（内置规则，不提示用户；实付照常累计）
        g_st.permFree = 1;
        g_st.pauseFrom = now;
        g_st.pauseUntil = 0;
        g_st.anchor = now;   // 免费期账期豁免：基准前移至冻结点 → 应付永久为 0
        g_lastBonusDays = 0;
        g_lastBonusMult = 0;
        persistLocked();
        return true;
    }
    if (billDays < 365) {
        // 未满整年提前支付 = 捐赠：有机会获取不计费使用时长（内部随机倍率）；
        // 捐赠跨度 >2 年 → 本机本账户永久停止计费，否则暂停计费该天数
        int r = drawBonusMult();
        uint64_t freeDays = (365 - billDays) * (uint64_t)r;
        g_lastBonusDays = freeDays;
        g_lastBonusMult = r;
        g_st.pauseFrom = now;
        if (freeDays > 730) {
            g_st.permFree = 1;
            g_st.pauseUntil = 0;
        } else {
            g_st.permFree = 0;
            g_st.pauseUntil = now + freeDays * kDay;
        }
    } else {
        // 满整年正常年付：计费基准前移一年（无捐赠奖励）
        g_st.anchor += 365 * kDay;
        g_lastBonusDays = 0;
        g_lastBonusMult = 0;
    }
    persistLocked();
    return true;
}

bool permFreeActive() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    foldLocked(nowFt());
    return g_st.permFree != 0;
}

uint64_t pauseDaysRemaining() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 0;
    foldLocked(nowFt());
    if (g_st.permFree != 0) return 0;
    uint64_t now = nowFt();
    return (g_st.pauseUntil != 0 && now < g_st.pauseUntil) ? (g_st.pauseUntil - now) / kDay : 0;
}

// 计费状态显示优先级（关于页状态行单一真源，T25 单测守卫）
int billingStatusRank() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 3;
    uint64_t now = nowFt();
    foldLocked(now);
    if (g_st.permFree != 0) return 0;                            // 永久停止计费
    if (g_st.pauseUntil != 0 && now < g_st.pauseUntil) return 1; // 暂停计费（剩余天数）
    if (version0FreeLocked()) return 2;                          // 限时免费：不计费
    return 3;                                                    // 正常计费
}

// 限时免费态（构建版本首数字=0）：UI 文案分支查询（不计费；主动付费视为捐赠）
bool version0FreeActive() {
    std::lock_guard<std::mutex> lk(g_mx);
    return version0FreeLocked();
}

uint64_t lastPayBonusDays() {
    std::lock_guard<std::mutex> lk(g_mx);
    return g_lastBonusDays;
}

int lastPayBonusMult() {
    std::lock_guard<std::mutex> lk(g_mx);
    return g_lastBonusMult;
}

bool recordChannelFailure() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    uint64_t now = nowFt();
    foldLocked(now);
    if (g_st.chFail != 0 && now < g_st.chFail + kChFailDelay) return false;
    g_st.chFail = now;
    persistLocked();
    return true;
}

// ==== 订单账本（#11336：意外关闭后已完成支付的重启补检测）====
// 每订单一子键 g_regKey\po_<orderNo>，默认值 REG_BINARY=固定 154B POR2 记录
// （AES-GCM+自HMAC，独立派生密钥）；明文头部绑定本机硬件ID+账户名（#11350 风主令，
// 防注册表信息转移到别的电脑/账户利用，旧 POR1 不兼容）。pending 订单启动后回查一次
// （支付宝单查 / PayPal Transaction Search 检索）：确认到账→落账置 settled；
// 查无/关闭/终态未付→detached；故障或索引延迟→保持 pending 下次再查。

namespace orderfmt {
// #11350 风主令：记录绑定本机硬件ID+账户名（防注册表信息转移到别的电脑/账户利用）；
// 布局不向后兼容（开发期，旧 POR1/POR2 记录一律不认）
// #2332 风主令：明文尾部增 txn[32]，回跳 tx 获取即刻落盘（跨重启 PDT 验真不再依赖凭据）
constexpr char     kRecMagic[4] = { 'P', 'O', 'R', '3' };
constexpr size_t   kBindHwidLen = 16;
constexpr size_t   kBindAcctLen = 8;
constexpr size_t   kTxnLen = 32;
constexpr size_t   kRecPlain =
    4 + kBindHwidLen + kBindAcctLen + 1 + 1 + 8 + 8 + 40 + kTxnLen;
constexpr size_t   kRecBlob = payfmt::kHdrLen + kRecPlain + payfmt::kTagLen;
constexpr uint32_t kRecVer = 3;
inline constexpr wchar_t kPrefix[4] = { L'p', L'o', L'_', 0 };

// 明文内字段偏移（#11350 绑定区在前，参与密文与 HMAC）
inline constexpr size_t bHwid  = 4;
inline constexpr size_t bAcct  = bHwid + kBindHwidLen;
inline constexpr size_t bChan  = bAcct + kBindAcctLen;
inline constexpr size_t bStat  = bChan + 1;
inline constexpr size_t bAmt   = bStat + 1;
inline constexpr size_t bFt    = bAmt + 8;
inline constexpr size_t bNo    = bFt + 8;
inline constexpr size_t bTxn   = bNo + 40;
}

// 注册表键名为 UTF-16；订单号 ASCII/UTF-8 需显式转宽字符
std::wstring orderA2W(const char* s) {
    if (!s || !*s) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

uint8_t g_orderKey[32] = {};
bool g_orderKeyReady = false;

// #11343 风主令：账本内容常驻内存，注册表 I/O 只在后台/工作线程发生，
// 渲染线程只读快照（g_mx 保护）；写账本成功后就地增量更新缓存
std::vector<OrderRec> g_ledgerCache;
bool g_ledgerCacheValid = false;

void cacheUpsertLocked(const OrderRec& rec) {
    if (!g_ledgerCacheValid) return;  // 未刷新过：不猜全量，等后台刷新
    for (auto& c : g_ledgerCache)
        if (strcmp(c.orderNo, rec.orderNo) == 0) { c = rec; return; }
    g_ledgerCache.push_back(rec);
}

void ensureOrderKeyLocked() {
    if (g_orderKeyReady) return;
    ensureKeyDerived();
    paycrypto::hkdfSha256(g_masterKey, sizeof(g_masterKey),
                          (const uint8_t*)payfmt::kHkdfSalt, sizeof(payfmt::kHkdfSalt) - 1,
                          (const uint8_t*)"ord", 3, g_orderKey, sizeof(g_orderKey));
    g_orderKeyReady = true;
}

// ---- #11350 风主令：订单记录绑定本机硬件ID+账户名，防止注册表信息转移到别的电脑利用 ----
#ifdef PAY_TESTS
uint8_t g_hwOvr[16] = {};
bool g_hwOvrOn = false;
std::string g_acctOvr;   // 测试注入账户名（UTF-8，与真机同样先小写归一）
#endif

// 调用方持锁。账户名小写归一（大小写改名不算换账户）后做密钥化摘要，不可逆
std::string accountNameUtf8Locked() {
#ifdef PAY_TESTS
    if (!g_acctOvr.empty()) return g_acctOvr;
#endif
    wchar_t buf[256] = {};
    DWORD cch = (DWORD)(sizeof(buf) / sizeof(buf[0]));
    if (!GetUserNameW(buf, &cch) || !cch) return std::string();
    std::wstring w(buf, cch);
    for (auto& c : w) c = (wchar_t)towlower(c);
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0,
                                nullptr, nullptr);
    if (n <= 0) return std::string();
    std::vector<char> out((size_t)n);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), out.data(), n,
                        nullptr, nullptr);
    return std::string(out.data(), (size_t)n);
}

// 调用方持锁：绑定区 = 本机硬件指纹(16) + 账户名摘要前 8
void orderBindingLocked(uint8_t hw[16], uint8_t acct[8]) {
    ensureKeyDerived();
    memcpy(hw, ensureHw(), 16);
#ifdef PAY_TESTS
    if (g_hwOvrOn) memcpy(hw, g_hwOvr, 16);
#endif
    std::string name = accountNameUtf8Locked();
    uint8_t mac[32];
    paycrypto::hmacSha256(g_acctKey, sizeof(g_acctKey),
                          (const uint8_t*)name.data(), name.size(), mac);
    memcpy(acct, mac, 8);
}

bool bindingOkLocked(const uint8_t* p) {
    uint8_t hw[16], acct[8];
    orderBindingLocked(hw, acct);
    return memcmp(p + orderfmt::bHwid, hw, orderfmt::kBindHwidLen) == 0 &&
           memcmp(p + orderfmt::bAcct, acct, orderfmt::kBindAcctLen) == 0;
}

// 站点 API（pay_site）设备标识用：小写归一账户名 utf8（同 accountNameUtf8Locked）
std::string accountNameUtf8() {
    return accountNameUtf8Locked();
}

bool encodeOrderLocked(const OrderRec& rec, std::vector<uint8_t>& blob) {
    ensureOrderKeyLocked();
    uint8_t p[orderfmt::kRecPlain] = {};
    memcpy(p, orderfmt::kRecMagic, 4);
    orderBindingLocked(p + orderfmt::bHwid, p + orderfmt::bAcct);
    p[orderfmt::bChan] = (uint8_t)rec.channel;
    p[orderfmt::bStat] = (uint8_t)rec.status;
    wr(p + orderfmt::bAmt, rec.amountCents);
    wr(p + orderfmt::bFt, rec.createdFt);
    memcpy(p + orderfmt::bNo, rec.orderNo, 40);
    memcpy(p + orderfmt::bTxn, rec.txn, orderfmt::kTxnLen);   // #2332 txn 区（含在密文/HMAC 内）
    uint8_t iv[payfmt::kIvLen] = {};
    if (!paycrypto::randBytes(iv, sizeof(iv))) return false;
    blob.assign(orderfmt::kRecBlob, 0);
    uint8_t* aad = blob.data() + payfmt::kMacLen;
    memcpy(aad, payfmt::kMagic, 4);
    wr32(aad + 4, orderfmt::kRecVer);
    memcpy(aad + 8, iv, payfmt::kIvLen);
    uint8_t* ct = blob.data() + payfmt::kHdrLen;
    uint8_t* tag = ct + orderfmt::kRecPlain;
    if (!paycrypto::aesGcm(g_orderKey, iv, aad, 20, p, orderfmt::kRecPlain, ct, tag, true))
        return false;
    paycrypto::hmacSha256(g_orderKey, sizeof(g_orderKey),
                          blob.data() + payfmt::kMacLen, orderfmt::kRecBlob - payfmt::kMacLen,
                          blob.data());
    return true;
}

bool decodeOrderLocked(const uint8_t* buf, size_t len, OrderRec& out) {
    if (len != orderfmt::kRecBlob) return false;
    ensureOrderKeyLocked();
    uint8_t mac[32];
    paycrypto::hmacSha256(g_orderKey, sizeof(g_orderKey),
                          buf + payfmt::kMacLen, orderfmt::kRecBlob - payfmt::kMacLen, mac);
    if (memcmp(buf, mac, 32) != 0) return false;
    const uint8_t* aad = buf + payfmt::kMacLen;
    if (memcmp(aad, payfmt::kMagic, 4) != 0) return false;
    uint32_t ver = 0;
    rd32(aad + 4, ver);
    if (ver != orderfmt::kRecVer) return false;
    const uint8_t* iv = aad + 8;
    const uint8_t* ct = buf + payfmt::kHdrLen;
    const uint8_t* tag = ct + orderfmt::kRecPlain;
    uint8_t p[orderfmt::kRecPlain];
    uint8_t tagCopy[16];
    memcpy(tagCopy, tag, 16);
    if (!paycrypto::aesGcm(g_orderKey, iv, aad, 20, ct, orderfmt::kRecPlain, p, tagCopy, false))
        return false;
    if (memcmp(p, orderfmt::kRecMagic, 4) != 0) return false;   // 旧版记录（无绑定）不认
    if (!bindingOkLocked(p)) return false;                      // #11350 他机/他账户记录不作数
    out.channel = p[orderfmt::bChan];
    out.status = p[orderfmt::bStat];
    rd(p + orderfmt::bAmt, out.amountCents);
    rd(p + orderfmt::bFt, out.createdFt);
    memcpy(out.orderNo, p + orderfmt::bNo, 40);
    out.orderNo[39] = '\0';
    memcpy(out.txn, p + orderfmt::bTxn, orderfmt::kTxnLen);   // #2332 txn 区
    out.txn[orderfmt::kTxnLen - 1] = '\0';
    return true;
}

std::wstring orderKeyPathLocked(const char* orderNo) {
    return g_regKey + L"\\" + std::wstring(orderfmt::kPrefix) + orderA2W(orderNo);
}

bool saveOrderLocked(const OrderRec& rec) {
    ensurePaths();
    std::vector<uint8_t> blob;
    if (!encodeOrderLocked(rec, blob)) return false;
    std::wstring kp = orderKeyPathLocked(rec.orderNo);
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kp.c_str(), 0, nullptr, 0, KEY_WRITE,
                        nullptr, &k, nullptr) != ERROR_SUCCESS)
        return false;
    LONG rc = RegSetValueExW(k, L"", 0, REG_BINARY, blob.data(), (DWORD)blob.size());
    RegCloseKey(k);
    return rc == ERROR_SUCCESS;
}

bool loadOrderLocked(const char* orderNo, OrderRec& out) {
    ensurePaths();
    std::wstring kp = orderKeyPathLocked(orderNo);
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kp.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS)
        return false;
    DWORD type = 0, cb = 0;
    out.uploaded = 0;   // 先复位（up 命名值存在且=1 时再置位）
    LONG rc = RegQueryValueExW(k, L"", nullptr, &type, nullptr, &cb);
    std::vector<uint8_t> raw;
    if (rc == ERROR_SUCCESS && type == REG_BINARY && cb == orderfmt::kRecBlob) {
        raw.resize(cb);
        rc = RegQueryValueExW(k, L"", nullptr, nullptr, raw.data(), &cb);
    }
    // 官网上报标记（命名值 up; 与 POR2 默认值共存, #12411 防重复上传）
    DWORD up = 0, cbUp = sizeof(DWORD);
    if (RegQueryValueExW(k, L"up", nullptr, nullptr, (LPBYTE)&up, &cbUp) == ERROR_SUCCESS && up == 1)
        out.uploaded = 1;
    RegCloseKey(k);
    if (rc != ERROR_SUCCESS || raw.size() != orderfmt::kRecBlob) return false;
    return decodeOrderLocked(raw.data(), raw.size(), out) &&
           strcmp(out.orderNo, orderNo) == 0;
}

bool orderRegister(const char* orderNo, int channel, uint64_t cents) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init || !orderNo || !orderNo[0] || strlen(orderNo) >= 40) return false;
    OrderRec rec;
    memcpy(rec.orderNo, orderNo, strlen(orderNo));
    rec.channel = channel;
    rec.status = 0;
    rec.amountCents = cents;
    rec.createdFt = nowFt();
    if (!saveOrderLocked(rec)) return false;
    cacheUpsertLocked(rec);
    return true;
}

// #2332 风主令：tx 获取即刻落盘（先落盘再验真；仅 pending 单可写，工作线程调用）
bool orderSetTxn(const char* orderNo, const char* txn) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init || !orderNo || !orderNo[0] || !txn) return false;
    size_t tl = strlen(txn);
    if (!tl || tl >= orderfmt::kTxnLen) return false;
    OrderRec rec;
    if (!loadOrderLocked(orderNo, rec) || rec.status != 0) return false;
    memset(rec.txn, 0, orderfmt::kTxnLen);
    memcpy(rec.txn, txn, tl);
    if (!saveOrderLocked(rec)) return false;
    cacheUpsertLocked(rec);
    return true;
}

bool orderMarkSettled(const char* orderNo) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    OrderRec rec;
    if (!loadOrderLocked(orderNo, rec) || rec.status != 0) return false;
    rec.status = 1;
    if (!saveOrderLocked(rec)) return false;
    cacheUpsertLocked(rec);
    // #2625: 落账成功 → 站点尽力上传（异步后台，每日限额内，失败静默）
    site::notifySettledAsync();
    return true;
}

bool orderMarkDetached(const char* orderNo) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    OrderRec rec;
    if (!loadOrderLocked(orderNo, rec) || rec.status != 0) return false;
    rec.status = 2;
    if (!saveOrderLocked(rec)) return false;
    cacheUpsertLocked(rec);
    return true;
}

// 官网上报成功标记（#12411 风主令：严格避免重复上传）。仅已结算单可标记；
// 命名值 up 与 POR2 默认值同键共存，save 重写 POR2 不影响标记。
bool orderMarkUploaded(const char* orderNo) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init || !orderNo || !orderNo[0]) return false;
    OrderRec rec;
    if (!loadOrderLocked(orderNo, rec) || rec.status != 1) return false;
    std::wstring kp = orderKeyPathLocked(orderNo);
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kp.c_str(), 0, nullptr, 0, KEY_WRITE,
                        nullptr, &k, nullptr) != ERROR_SUCCESS)
        return false;
    DWORD one = 1;
    LONG rc = RegSetValueExW(k, L"up", 0, REG_DWORD, (const BYTE*)&one, sizeof(one));
    RegCloseKey(k);
    if (rc != ERROR_SUCCESS) return false;
    rec.uploaded = 1;
    cacheUpsertLocked(rec);
    return true;
}

bool listOrdersLocked(std::vector<OrderRec>& out) {
    out.clear();
    ensurePaths();
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, g_regKey.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS)
        return false;
    wchar_t name[128];
    for (DWORD idx = 0;; idx++) {
        DWORD cch = 128;
        if (RegEnumKeyExW(k, idx, name, &cch, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
            break;
        std::wstring wname(name, cch);
        if (wname.size() > 3 && wname.compare(0, 3, std::wstring(orderfmt::kPrefix)) == 0) {
            OrderRec rec;
            std::string no;
            no.reserve(wname.size() - 3);
            for (size_t i = 3; i < wname.size(); i++)
                no.push_back((char)wname[i]);   // 单号 ASCII; 显式收窄消除 C4244
            if (loadOrderLocked(no.c_str(), rec))
                out.push_back(rec);
        }
    }
    RegCloseKey(k);
    return true;
}

// 注册表 I/O（枚举+逐条解密）：只可在后台/工作线程调用，渲染线程用 ledgerSnapshot
size_t orderListPending(std::vector<OrderRec>& out) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 0;
    std::vector<OrderRec> all;
    listOrdersLocked(all);
    out.clear();
    for (const auto& r : all)
        if (r.status == 0) out.push_back(r);
    return out.size();
}

size_t orderListAll(std::vector<OrderRec>& out) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 0;
    listOrdersLocked(out);
    return out.size();
}

// #11343 风主令：账本刷新（唯一允许扫注册表的入口）——后台线程调用
void ledgerRefresh() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return;
    listOrdersLocked(g_ledgerCache);
    g_ledgerCacheValid = true;
}

// #11343 风主令：渲染线程只读内存快照（零注册表 I/O，每帧调用安全）
size_t ledgerSnapshot(std::vector<OrderRec>& out) {
    std::lock_guard<std::mutex> lk(g_mx);
    out = g_ledgerCache;
    return out.size();
}

// #2332 风主令：当日支付订单生成数限 5——按本机本地日期对内存快照计数（任何状态
// 均计入；启动 0~5s 快照未刷新时最坏少计，不产生超发）
int ordersTodayCount() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 0;
    SYSTEMTIME today;
    GetLocalTime(&today);
    int n = 0;
    for (const auto& r : g_ledgerCache) {
        if (!r.createdFt) continue;
        FILETIME ft;
        ft.dwLowDateTime = (DWORD)(r.createdFt & 0xFFFFFFFFull);
        ft.dwHighDateTime = (DWORD)(r.createdFt >> 32);
        SYSTEMTIME utc, loc;
        if (!FileTimeToSystemTime(&ft, &utc)) continue;
        if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &loc)) continue;
        if (loc.wYear == today.wYear && loc.wMonth == today.wMonth &&
            loc.wDay == today.wDay)
            n++;
    }
    return n;
}

bool orderSettleFromRestart(const char* orderNo) {
    if (!orderNo || !orderNo[0]) return false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        OrderRec rec;
        if (!g_init || !loadOrderLocked(orderNo, rec) || rec.status != 0) return false;
    }
    if (!applyYearlyPayment()) return false;
    std::lock_guard<std::mutex> lk(g_mx);
    OrderRec rec;
    if (!loadOrderLocked(orderNo, rec) || rec.status != 0) return false;
    rec.status = 1;
    if (!saveOrderLocked(rec)) return false;
    cacheUpsertLocked(rec);
    // #2625: 重启补账落账 → 站点尽力上传（同 orderMarkSettled）
    site::notifySettledAsync();
    return true;
}

uint64_t deletedDays() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 0;
    uint64_t now = nowFt();
    foldLocked(now);
    return g_st.delSec / 86400;
}

uint64_t chFailExemptUntilFt() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 0;
    uint64_t now = nowFt();
    foldLocked(now);
    return g_st.chFail != 0 && now < g_st.chFail + kChFailDelay
               ? g_st.chFail + kChFailDelay : 0;
}

#ifdef PAY_TESTS
void setClockForTest(uint64_t fileTime) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_clockSet = fileTime != 0;
    g_clockNow = fileTime;
}

void setPathsForTest(const wchar_t* regKeyPath, const wchar_t* regValueName,
                     const wchar_t* r2Path, const wchar_t* r3Path) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_regKey = regKeyPath ? regKeyPath : L"";
    g_regVal = regValueName ? regValueName : L"pay";
    g_r2 = r2Path ? r2Path : L"";
    g_r3 = r3Path ? r3Path : L"";
    g_pathsAreTest = true;
}

void setMasterKeyForTest(const uint8_t key[32]) {
    std::lock_guard<std::mutex> lk(g_mx);
    memcpy(g_masterKey, key, 32);
    paycrypto::hkdfSha256(g_masterKey, sizeof(g_masterKey),
                          (const uint8_t*)payfmt::kHkdfSalt, sizeof(payfmt::kHkdfSalt) - 1,
                          (const uint8_t*)payfmt::kHkdfInfo, sizeof(payfmt::kHkdfInfo) - 1,
                          g_stateKey, sizeof(g_stateKey));
    paycrypto::hkdfSha256(g_masterKey, sizeof(g_masterKey),
                          (const uint8_t*)payfmt::kHkdfSalt, sizeof(payfmt::kHkdfSalt) - 1,
                          (const uint8_t*)"res", 3, g_resKey, sizeof(g_resKey));
    paycrypto::hkdfSha256(g_masterKey, sizeof(g_masterKey),
                          (const uint8_t*)payfmt::kHkdfSalt, sizeof(payfmt::kHkdfSalt) - 1,
                          (const uint8_t*)"acct", 4, g_acctKey, sizeof(g_acctKey));
    g_keyReady = true;
}

void setBonusRandomForTest(int r) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_bonusRand = r;
}

// #2332 限时免费策略测试钩子（见匿名 namespace g_ver0Override）
void setVersion0ForTest(int mode) { g_ver0Override = mode; }
bool versionZeroStrTest(const char* s) { return versionZeroStr(s); }

// #11350 绑定测试钩子：注入"他机"硬件ID / "他账户"名（nullptr/空=恢复本机本账户）
void setHwidForTest(const uint8_t hw[16]) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_hwOvrOn = hw != nullptr;
    if (hw) memcpy(g_hwOvr, hw, orderfmt::kBindHwidLen);
}

void setAccountNameForTest(const char* utf8Lower) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_acctOvr = utf8Lower ? utf8Lower : "";
}

void resetForTest() {
    std::lock_guard<std::mutex> lk(g_mx);
    g_init = false;
    g_st = PayState();
    g_lastWriteOk = false;
    g_hwOvrOn = false;
    g_acctOvr.clear();
    g_ledgerCache.clear();      // 缓存随测试路径一起重置
    g_ledgerCacheValid = false;
    if (g_pathsAreTest) {
        if (!g_regKey.empty()) RegDeleteTreeW(HKEY_CURRENT_USER, g_regKey.c_str());
        if (!g_r2.empty()) DeleteFileW(g_r2.c_str());
        if (!g_r3.empty()) DeleteFileW(g_r3.c_str());
    }
}

void reinitForTest() {
    std::lock_guard<std::mutex> lk(g_mx);
    g_init = false;
    g_st = PayState();
    g_lastWriteOk = false;
}

uint64_t rawCounterForTest() {
    std::lock_guard<std::mutex> lk(g_mx);
    return g_st.counter;
}

bool lastWriteAllOkForTest() {
    std::lock_guard<std::mutex> lk(g_mx);
    return g_lastWriteOk;
}
#endif

}
