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
#include "pay_state_fmt.h"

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
constexpr uint64_t kOweCap = 7200;
constexpr uint64_t kYearPriceCents = 3600;
constexpr uint64_t kBillDaysCap = 730;
constexpr uint64_t kGiftCooldown = 30 * kSec;
constexpr uint64_t kChFailDelay = 30 * kDay;
constexpr uint64_t kBadgeMinDays = 395;
constexpr uint64_t kRewardDays = 365 * kDay;
constexpr uint64_t kStarWindow = 48ULL * 3600 * kSec;

static_assert(payfmt::kPlainSize == 160, "payfmt plain size mismatch");
static_assert(payfmt::kBlobSize == 228, "payfmt blob size mismatch");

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
    uint64_t exemptLastTry = 0;
    uint64_t chFail = 0;
    uint64_t rewardIssueUntil = 0;
    uint64_t rewardStarUntil = 0;
    uint64_t updLastCheck = 0;
    uint64_t lastRun = 0;
    uint64_t frzFrom = 0;
    uint32_t exemptGrants = 0;
    uint8_t  issueFp[16] = {};

    bool operator==(const PayState& o) const {
        return ver == o.ver && !memcmp(hw, o.hw, sizeof(hw)) &&
               inst == o.inst && anchor == o.anchor && unl == o.unl &&
               delSec == o.delSec && paidCents == o.paidCents && oweCents == o.oweCents &&
               counter == o.counter && exemptLastTry == o.exemptLastTry &&
               chFail == o.chFail && rewardIssueUntil == o.rewardIssueUntil &&
               rewardStarUntil == o.rewardStarUntil && updLastCheck == o.updLastCheck &&
               lastRun == o.lastRun && frzFrom == o.frzFrom &&
               exemptGrants == o.exemptGrants && !memcmp(issueFp, o.issueFp, sizeof(issueFp));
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
bool g_keyReady = false;
uint8_t g_hw[payfmt::kHwidLen] = {};
bool g_hwReady = false;

std::wstring g_regKey, g_regVal, g_r2, g_r3;
bool g_pathsAreTest = false;

bool g_clockSet = false;
uint64_t g_clockNow = 0;
int g_giftRand = -1;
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
    g_keyReady = true;
}

const uint8_t* ensureHw() {
    if (!g_hwReady) { paycrypto::hwidFingerprint(g_hw); g_hwReady = true; }
    return g_hw;
}

void ensurePaths() {
    if (!g_r2.empty() && !g_r3.empty()) return;
    if (g_regKey.empty()) { g_regKey = L"Software\\fcc"; g_regVal = L"pay"; }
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
    wr(p + o::exemptLastTry, st.exemptLastTry);
    wr(p + o::chFail, st.chFail);
    wr(p + o::rewardIssueUntil, st.rewardIssueUntil);
    wr(p + o::rewardStarUntil, st.rewardStarUntil);
    wr(p + o::updLastCheck, st.updLastCheck);
    wr(p + o::lastRun, st.lastRun);
    wr(p + o::frzFrom, st.frzFrom);
    wr32(p + o::exemptGrants, st.exemptGrants);
    memcpy(p + o::issueFp, st.issueFp, 16);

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
    rd(p + o::exemptLastTry, out.exemptLastTry);
    rd(p + o::chFail, out.chFail);
    rd(p + o::rewardIssueUntil, out.rewardIssueUntil);
    rd(p + o::rewardStarUntil, out.rewardStarUntil);
    rd(p + o::updLastCheck, out.updLastCheck);
    rd(p + o::lastRun, out.lastRun);
    rd(p + o::frzFrom, out.frzFrom);
    rd32(p + o::exemptGrants, out.exemptGrants);
    memcpy(out.issueFp, p + o::issueFp, 16);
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
        if (g_st.frzFrom > g_st.unl) g_st.frzFrom += span;
        if (g_st.rewardIssueUntil > g_st.unl) g_st.rewardIssueUntil += span;
        if (g_st.rewardStarUntil > g_st.unl) g_st.rewardStarUntil += span;
        if (g_st.chFail > g_st.unl) g_st.chFail += span;
        g_st.delSec += span / kSec;
        g_st.unl = 0;
        ch = true;
    }
    uint64_t until = std::max(g_st.rewardIssueUntil, g_st.rewardStarUntil);
    if (g_st.frzFrom != 0) {
        if (now >= until && until > g_st.frzFrom) {
            g_st.anchor += until - g_st.frzFrom;
            g_st.frzFrom = 0;
            ch = true;
        }
    } else if (until != 0 && now < until) {
        g_st.frzFrom = now;
        ch = true;
    }
    return ch;
}

uint64_t billDaysLocked(uint64_t now) {
    uint64_t t = g_st.frzFrom != 0 ? g_st.frzFrom : std::max(now, g_st.lastRun);
    return elapsedDays(g_st.anchor, t);
}

uint64_t oweLocked(uint64_t now) {
    uint64_t d = billDaysLocked(now);
    return oweForBillDays(d, d);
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

int drawGiftRand() {
    if (g_giftRand >= 0) return g_giftRand;
    for (int i = 0; i < 8; i++) {
        uint8_t b = 0;
        if (!paycrypto::randBytes(&b, 1)) break;
        if (b < 248) return (int)(b % 31);
    }
    return 0;
}

int drawBonusMult() {
    if (g_bonusRand >= 0) return g_bonusRand;
    for (int i = 0; i < 8; i++) {
        uint8_t b = 0;
        if (!paycrypto::randBytes(&b, 1)) break;
        if (b < 252) return 2 + (int)(b % 9);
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

uint64_t priceCentsAt(uint64_t u) {
    uint64_t m = u < 365 ? u : 365;
    return (200ULL * 365 + 100 * m + 182) / 365;
}

uint64_t oweForBillDays(uint64_t billDays, uint64_t daysSinceAnchor) {
    if (billDays == 0) return 0;
    if (billDays > kBillDaysCap) billDays = kBillDaysCap;
    uint64_t months = (billDays + 29) / 30;
    uint64_t mCap = billDays <= 365 ? 12 : 24;
    if (months > mCap) months = mCap;
    uint64_t owe = months * priceCentsAt(daysSinceAnchor);
    return owe < kOweCap ? owe : kOweCap;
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

int64_t rewardRemainDays() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 0;
    uint64_t now = nowFt();
    foldLocked(now);
    uint64_t until = std::max(g_st.rewardIssueUntil, g_st.rewardStarUntil);
    if (until <= now) return 0;
    return (int64_t)((until - now + kDay - 1) / kDay);
}

bool starActive() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    uint64_t now = nowFt();
    foldLocked(now);
    return g_st.rewardStarUntil > now;
}

bool badgeVisible() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    uint64_t now = nowFt();
    foldLocked(now);
    return daysUsedLocked(now) >= kBadgeMinDays && oweLocked(now) > 0 &&
           now >= g_st.chFail + kChFailDelay && g_st.frzFrom == 0;
}

bool channelOk() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return true;
    uint64_t now = nowFt();
    foldLocked(now);
    return now >= g_st.chFail + kChFailDelay;
}

bool onIssueSubmitted(const char* issueUrl, const uint8_t stackFp[16]) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    uint64_t now = nowFt();
    foldLocked(now);
    if (stackFp) {
        uint8_t z[16] = {};
        if (memcmp(g_st.issueFp, z, 16) != 0 &&
            memcmp(g_st.issueFp, stackFp, 16) == 0)
            return false;
        memcpy(g_st.issueFp, stackFp, 16);
    } else if (issueUrl && *issueUrl) {
        uint8_t h[32];
        paycrypto::sha256((const uint8_t*)issueUrl, strlen(issueUrl), h);
        if (memcmp(g_st.issueFp, h, 16) == 0) return false;
        memcpy(g_st.issueFp, h, 16);
    }
    g_st.rewardIssueUntil = now + kRewardDays;
    persistLocked();
    return true;
}

void reportStarCheck(bool starred) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return;
    if (!starred) return;
    uint64_t now = nowFt();
    foldLocked(now);
    g_st.rewardStarUntil = now + kStarWindow;
    persistLocked();
}

GiftResult tryFirstMonthGift() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return GiftResult::NotEligible;
    uint64_t now = nowFt();
    foldLocked(now);
    if (g_st.exemptLastTry != 0 && now < g_st.exemptLastTry + kGiftCooldown)
        return GiftResult::TooSoon;
    g_st.exemptLastTry = now;
    uint64_t n = elapsedDays(g_st.inst, std::max(now, g_st.lastRun));
    if (n >= 31) { persistLocked(); return GiftResult::NotEligible; }
    int r = drawGiftRand();
    if (r < (int)(31 - n)) {
        g_st.inst = g_st.anchor = now;
        g_st.frzFrom = 0;
        g_st.exemptGrants++;
        persistLocked();
        return GiftResult::Ok;
    }
    persistLocked();
    return GiftResult::Miss;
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

bool applyMonthlyPayment() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    uint64_t now = nowFt();
    foldLocked(now);
    uint64_t price = priceCentsAt(billDaysLocked(now));
    g_st.paidCents += price;
    g_st.anchor += 30 * kDay;
    persistLocked();
    return true;
}

bool applyYearlyPayment() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    uint64_t now = nowFt();
    foldLocked(now);
    uint64_t billDays = billDaysLocked(now);
    g_st.paidCents += kYearPriceCents;
    if (billDays < 365) {
        int r = drawBonusMult();
        uint64_t freeDays = (365 - billDays) * (uint64_t)r;
        g_st.anchor += (billDays + freeDays) * kDay;
        g_lastBonusDays = freeDays;
        g_lastBonusMult = r;
    } else {
        g_st.anchor += 365 * kDay;
        g_lastBonusDays = 0;
        g_lastBonusMult = 0;
    }
    persistLocked();
    return true;
}

bool applySettlePayment() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    uint64_t now = nowFt();
    foldLocked(now);
    uint64_t owe = oweLocked(now);
    if (owe == 0) return false;
    g_st.paidCents += owe;
    g_st.anchor = now;
    g_st.frzFrom = 0;
    persistLocked();
    return true;
}

bool applyTopUpPayment() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return false;
    uint64_t now = nowFt();
    foldLocked(now);
    if (oweLocked(now) != kOweCap) return false;
    g_st.paidCents += kOweCap;
    g_st.inst = g_st.anchor = now;
    g_st.frzFrom = 0;
    persistLocked();
    return true;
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

uint64_t deletedDays() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 0;
    uint64_t now = nowFt();
    foldLocked(now);
    return g_st.delSec / 86400;
}

uint64_t priceCentsNow() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 200;
    uint64_t now = nowFt();
    foldLocked(now);
    return priceCentsAt(billDaysLocked(now));
}

uint64_t rewardIssueUntilFt() {
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_init) return 0;
    uint64_t now = nowFt();
    foldLocked(now);
    return g_st.rewardIssueUntil > now ? g_st.rewardIssueUntil : 0;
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
    g_keyReady = true;
}

void setGiftRandomForTest(int r) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_giftRand = r;
}

void setBonusRandomForTest(int r) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_bonusRand = r;
}

void resetForTest() {
    std::lock_guard<std::mutex> lk(g_mx);
    g_init = false;
    g_st = PayState();
    g_lastWriteOk = false;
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
