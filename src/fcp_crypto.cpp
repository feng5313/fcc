// ============================================================================
// fcp_crypto.cpp — (#3038) FCP 加密体系实现 (AES-256-GCM[CNG] + Argon2id)
// 格式与流程说明见 fcp_crypto.h 文件头。
// ============================================================================
#include "fcp_crypto.h"
#include "zip_reader.h"   // zipReadEntries/zipFindFile/zipExtractFile (security.bin探测)
#include "mmap_file.h"    // MappedFile 零拷贝探测
#include "log.h"

#include "argon2.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>

namespace fcp {
namespace crypto {

const uint8_t kEntryMagic[4] = {'F', 'C', 'E', 0x01};
const uint8_t kSecMagic[4] = {'F', 'C', 'S', 0x01};

// verifier: GCM(key, vNonce, AAD="FCC-VERIFY", 明文=空) 的16字节标签 —
// 密码对错=能否用派生密钥通过该标签认证(域分隔靠AAD, 与条目负载标签互不误用)
static const uint8_t kVerifierAad[10] = {'F','C','C','-','V','E','R','I','F','Y'};

// 密钥安全清零(防优化消除)
static void zeroKey(void* p, size_t n) {
#ifdef _WIN32
    SecureZeroMemory(p, n);
#else
    volatile uint8_t* q = (volatile uint8_t*)p;
    for (size_t i = 0; i < n; i++) q[i] = 0;
#endif
}

// ============================================================================
// CNG AES-256-GCM
// ============================================================================
#ifdef _WIN32
namespace {
BCRYPT_ALG_HANDLE gcmAlg() {
    static BCRYPT_ALG_HANDLE h = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&h, BCRYPT_AES_ALGORITHM,
                                                        nullptr, 0))) {
            h = nullptr;
            return;
        }
        if (!BCRYPT_SUCCESS(BCryptSetProperty(h, BCRYPT_CHAINING_MODE,
                                              (PUCHAR)BCRYPT_CHAIN_MODE_GCM,
                                              sizeof(BCRYPT_CHAIN_MODE_GCM), 0))) {
            BCryptCloseAlgorithmProvider(h, 0);
            h = nullptr;
        }
    });
    return h;
}

struct GcmKey {  // RAII 每调用密钥句柄(开销微秒级, 天然线程安全)
    BCRYPT_KEY_HANDLE h = nullptr;
    explicit GcmKey(const uint8_t* key, size_t len) {
        if (gcmAlg()) BCryptGenerateSymmetricKey(gcmAlg(), &h, nullptr, 0,
                                                 (PUCHAR)key, (ULONG)len, 0);
    }
    ~GcmKey() { if (h) BCryptDestroyKey(h); }
    explicit operator bool() const { return h != nullptr; }
};
}  // namespace

bool randBytes(uint8_t* out, size_t n) {
    return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, out, (ULONG)n,
                                          BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

bool aesGcmEncrypt(const uint8_t key[kKeyLen], const uint8_t nonce[kNonceLen],
                   const uint8_t* aad, size_t aadLen,
                   const uint8_t* in, size_t inLen,
                   std::vector<uint8_t>& out, uint8_t tag[kTagLen]) {
    GcmKey k(key, kKeyLen);
    if (!k) return false;
    out.assign(inLen, 0);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = (PUCHAR)nonce;
    info.cbNonce = (ULONG)kNonceLen;
    info.pbAuthData = (PUCHAR)aad;
    info.cbAuthData = (ULONG)aadLen;
    info.pbTag = tag;
    info.cbTag = (ULONG)kTagLen;
    ULONG cb = 0;
    // 空明文: CNG需非NULL输入/输出缓冲占位(产出长度0, 仅取tag)
    uint8_t dummy = 0;
    PUCHAR pb = inLen ? out.data() : &dummy;
    PUCHAR pbin = inLen ? (PUCHAR)in : &dummy;
    ULONG cbOut = (ULONG)(inLen ? inLen : 1);
    NTSTATUS st = BCryptEncrypt(k.h, pbin, (ULONG)inLen, &info,
                                nullptr, 0, pb, cbOut, &cb, 0);
    if (!BCRYPT_SUCCESS(st)) { out.clear(); return false; }
    out.resize(cb);
    return true;
}

bool aesGcmDecrypt(const uint8_t key[kKeyLen], const uint8_t nonce[kNonceLen],
                   const uint8_t* aad, size_t aadLen,
                   const uint8_t* in, size_t inLen, const uint8_t tag[kTagLen],
                   std::vector<uint8_t>& out) {
    GcmKey k(key, kKeyLen);
    if (!k) return false;
    out.assign(inLen, 0);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = (PUCHAR)nonce;
    info.cbNonce = (ULONG)kNonceLen;
    info.pbAuthData = (PUCHAR)aad;
    info.cbAuthData = (ULONG)aadLen;
    info.pbTag = (PUCHAR)tag;
    info.cbTag = (ULONG)kTagLen;
    ULONG cb = 0;
    uint8_t dummy = 0;
    PUCHAR pb = inLen ? out.data() : &dummy;
    ULONG cbOut = (ULONG)(inLen ? inLen : 1);
    NTSTATUS st = BCryptDecrypt(k.h, (PUCHAR)in, (ULONG)inLen, &info,
                                nullptr, 0, pb, cbOut, &cb, 0);
    if (!BCRYPT_SUCCESS(st)) { out.clear(); return false; }  // tag不符=密码错/篡改
    out.resize(cb);
    return true;
}

bool deriveKey(const std::string& password, const uint8_t salt[kSaltLen],
               uint32_t tCost, uint32_t mCostKiB, uint32_t pCost,
               uint8_t out[kKeyLen]) {
    if (password.empty()) return false;   // 空密码不得成为密钥(防"无密码加密"错觉)
    int rc = argon2id_hash_raw(tCost, mCostKiB, pCost,
                               password.data(), password.size(),
                               salt, kSaltLen, out, kKeyLen);
    return rc == ARGON2_OK;
}

#else  // 非Windows(本工程MSVC专用, 此分支仅保证编译): 全部返回失败
bool randBytes(uint8_t*, size_t) { return false; }
bool aesGcmEncrypt(const uint8_t*, const uint8_t*, const uint8_t*, size_t,
                   const uint8_t*, size_t, std::vector<uint8_t>&, uint8_t*) { return false; }
bool aesGcmDecrypt(const uint8_t*, const uint8_t*, const uint8_t*, size_t,
                   const uint8_t*, size_t, const uint8_t*, std::vector<uint8_t>&) { return false; }
bool deriveKey(const std::string&, const uint8_t*, uint32_t, uint32_t, uint32_t,
               uint8_t*) { return false; }
#endif

// ============================================================================
// DocSecurity 编解码 (security.bin 条目, 明文)
// ============================================================================
bool DocSecurity::hasMaster() const {
    for (size_t i = 0; i < kSaltLen; i++) if (master.salt[i]) return true;
    return false;
}
int DocSecurity::allocSlot() {
    int id = 1;
    for (auto& s : slots) id = std::max(id, s.id + 1);
    KeySlot ns;
    ns.id = id;
    slots.push_back(ns);
    return id;
}
const KeySlot* DocSecurity::findSlot(int id) const {
    if (id == 0) return hasMaster() ? &master : nullptr;
    for (auto& s : slots) if (s.id == id) return &s;
    return nullptr;
}

namespace {
void putU8(std::vector<uint8_t>& v, uint8_t x) { v.push_back(x); }
void putU32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; i++) v.push_back((uint8_t)(x >> (i * 8)));
}
uint32_t getU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}
void putBytes(std::vector<uint8_t>& v, const uint8_t* p, size_t n) {
    v.insert(v.end(), p, p + n);
}
}  // namespace

void buildSecurity(const DocSecurity& sec, std::vector<uint8_t>& out) {
    out.clear();
    putBytes(out, kSecMagic, 4);
    putU8(out, kCryptoFormatVer);
    putU8(out, (uint8_t)((sec.readOnly ? 1 : 0) | (sec.fullEnc ? 2 : 0)));
    putU32(out, sec.tCost);
    putU32(out, sec.mCostKiB);
    putU32(out, sec.pCost);
    putBytes(out, sec.master.salt, kSaltLen);
    putBytes(out, sec.master.vNonce, kNonceLen);
    putBytes(out, sec.master.vTag, kTagLen);
    putU8(out, (uint8_t)std::min<size_t>(sec.slots.size(), 255));
    for (auto& s : sec.slots) {
        putU8(out, (uint8_t)s.id);
        putBytes(out, s.salt, kSaltLen);
        putBytes(out, s.vNonce, kNonceLen);
        putBytes(out, s.vTag, kTagLen);
    }
}

bool parseSecurity(const uint8_t* data, size_t len, DocSecurity& out) {
    if (len < 4 + 1 + 1 + 12 + kSaltLen + kNonceLen + kTagLen + 1) return false;
    if (std::memcmp(data, kSecMagic, 4) != 0) return false;
    if (data[4] != kCryptoFormatVer) return false;
    size_t p = 5;
    uint8_t flags = data[p++];
    out.readOnly = (flags & 1) != 0;
    out.fullEnc = (flags & 2) != 0;
    out.tCost = getU32(data + p);
    p += 4;
    out.mCostKiB = getU32(data + p);
    p += 4;
    out.pCost = getU32(data + p);
    p += 4;
    // KDF参数合法性兜底(防恶意头耗尽内存/时间)
    if (out.tCost == 0 || out.tCost > 64) out.tCost = kArgon2T;
    if (out.mCostKiB < 8 * kArgon2P || out.mCostKiB > 4u * 1024 * 1024) out.mCostKiB = kArgon2M;
    if (out.pCost == 0 || out.pCost > 8) out.pCost = kArgon2P;
    memcpy(out.master.salt, data + p, kSaltLen);
    p += kSaltLen;
    memcpy(out.master.vNonce, data + p, kNonceLen);
    p += kNonceLen;
    memcpy(out.master.vTag, data + p, kTagLen);
    p += kTagLen;
    uint8_t n = data[p++];
    out.slots.clear();
    for (uint8_t i = 0; i < n; i++) {
        if (len - p < 1 + kSaltLen + kNonceLen + kTagLen) return false;
        KeySlot s;
        s.id = data[p++];
        memcpy(s.salt, data + p, kSaltLen);
        p += kSaltLen;
        memcpy(s.vNonce, data + p, kNonceLen);
        p += kNonceLen;
        memcpy(s.vTag, data + p, kTagLen);
        p += kTagLen;
        out.slots.push_back(s);
    }
    return true;
}

// ============================================================================
// 条目负载 FCE1 编解码
// ============================================================================
bool isEncryptedPayload(const uint8_t* data, size_t len) {
    return len >= 18 + kTagLen && std::memcmp(data, kEntryMagic, 4) == 0 &&
           data[4] == kCryptoFormatVer;
}
int payloadSlot(const uint8_t* data, size_t len) {
    return isEncryptedPayload(data, len) ? (int)data[5] : -1;
}

std::vector<uint8_t> encryptEntryPayload(const uint8_t key[kKeyLen], int slotId,
                                         const uint8_t* plain, size_t len) {
    uint8_t nonce[kNonceLen];
    if (!randBytes(nonce, kNonceLen)) return {};
    std::vector<uint8_t> ct;
    uint8_t tag[kTagLen];
    if (!aesGcmEncrypt(key, nonce, nullptr, 0, plain, len, ct, tag)) return {};
    std::vector<uint8_t> out;
    out.reserve(18 + ct.size() + kTagLen);
    putBytes(out, kEntryMagic, 4);
    putU8(out, kCryptoFormatVer);
    putU8(out, (uint8_t)std::max(0, std::min(255, slotId)));
    putBytes(out, nonce, kNonceLen);
    putBytes(out, ct.data(), ct.size());
    putBytes(out, tag, kTagLen);
    return out;
}

bool decryptEntryPayload(const uint8_t* data, size_t len,
                         const std::map<int, std::array<uint8_t, kKeyLen>>& keys,
                         std::vector<uint8_t>& outPlain, bool* outMissingKey) {
    if (outMissingKey) *outMissingKey = false;
    int slot = payloadSlot(data, len);
    if (slot < 0) return false;
    auto it = keys.find(slot);
    if (it == keys.end()) {
        if (outMissingKey) *outMissingKey = true;
        return false;
    }
    const uint8_t* nonce = data + 6;
    size_t ctLen = len - 18 - kTagLen;
    return aesGcmDecrypt(it->second.data(), nonce, nullptr, 0, data + 18, ctLen,
                         data + 18 + ctLen, outPlain);
}

// ============================================================================
// 会话管理
// ============================================================================
namespace {
struct Session {
    uint64_t probeStamp = 0;         // 探测缓存令牌: 文件size^mtime(变→重读头)
    bool probed = false;             // 已探测(明文.fcc也缓存probed=true, sec无效)
    bool pending = false;            // 内存安全头有未保存变更(探测不重载磁盘)
    DocSecurity sec;
    bool secValid = false;           // security.bin存在且解析成功
    std::map<int, std::array<uint8_t, kKeyLen>> keys;  // 槽id→派生密钥
};
std::mutex g_mtx;
std::map<std::string, Session> g_sessions;

// salt未变的槽保留已派生密钥(重写文件不改密码→免重复输入)
std::map<int, std::array<uint8_t, kKeyLen>> keepKeysBySalt(
    const DocSecurity& oldSec, const DocSecurity& fresh,
    const std::map<int, std::array<uint8_t, kKeyLen>>& keys) {
    std::map<int, std::array<uint8_t, kKeyLen>> keep;
    for (auto& kv : keys) {
        const KeySlot* os = oldSec.findSlot(kv.first);
        const KeySlot* ns = fresh.findSlot(kv.first);
        if (os && ns && std::memcmp(os->salt, ns->salt, kSaltLen) == 0)
            keep[kv.first] = kv.second;
    }
    return keep;
}

uint64_t fileStamp(const std::string& path, bool& ok) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 1) { ok = false; return 0; }
    std::wstring w(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), wlen);
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    ok = GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fa) != 0;
    if (!ok) return 0;
    uint64_t size = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    uint64_t mtime = ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) |
                     fa.ftLastWriteTime.dwLowDateTime;
    return size ^ mtime;
#else
    ok = false;
    return 0;
#endif
}

// 读磁盘security.bin条目(经mmap零拷贝); 无条目返回false
bool readSecurityFromDisk(const std::string& path, DocSecurity& sec) {
    MappedFile mf;
    if (!mf.open(path)) return false;
    auto entries = zipReadEntries(mf.data(), mf.size());
    int idx = zipFindFile(entries, kSecurityEntry);
    if (idx < 0) return false;
    auto bytes = zipExtractFile(mf.data(), mf.size(), entries[idx]);
    if (bytes.empty()) return false;
    return parseSecurity(bytes.data(), bytes.size(), sec);
}

// 会话探测(带文件戳缓存): 返回true=有有效加密体系头
bool probeSession(const std::string& path, Session** outSession) {
    auto it = g_sessions.find(path);
    if (it == g_sessions.end())
        it = g_sessions.emplace(path, Session{}).first;
    Session& s = it->second;
    if (outSession) *outSession = &s;
    if (s.pending) return s.secValid;  // 未保存的内存态优先(磁盘还是旧头)
    bool fok = false;
    uint64_t stamp = fileStamp(path, fok);
    if (s.probed && s.probeStamp == stamp) return s.secValid;
    DocSecurity fresh;
    bool valid = fok && readSecurityFromDisk(path, fresh);
    s.probed = true;
    s.probeStamp = stamp;
    if (!valid) {
        s.secValid = false;
        s.sec = DocSecurity{};
        s.keys.clear();  // 无头文件: 陈旧密钥不可用
        return false;
    }
    s.keys = keepKeysBySalt(s.sec, fresh, s.keys);
    s.secValid = true;
    s.sec = fresh;
    return true;
}
}  // namespace

bool loadDocSecurity(const std::string& path, DocSecurity* outSec) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Session* s = nullptr;
    bool v = probeSession(path, &s);
    if (outSec && v) *outSec = s->sec;
    return v;
}

bool getDocSecurity(const std::string& path, DocSecurity& outSec) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_sessions.find(path);
    if (it == g_sessions.end() || !it->second.secValid) return false;
    outSec = it->second.sec;
    return true;
}

void setDocSecurity(const std::string& path, const DocSecurity& sec) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_sessions.find(path);
    if (it == g_sessions.end()) it = g_sessions.emplace(path, Session{}).first;
    Session& s = it->second;
    s.keys = keepKeysBySalt(s.sec, sec, s.keys);
    s.sec = sec;
    s.secValid = true;
    s.pending = true;  // 内存态优先, 直到保存完成 markSaved() 落盘对齐
}

void markSaved(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_sessions.find(path);
    if (it == g_sessions.end()) return;
    it->second.pending = false;
    it->second.probed = false;  // 下次探测按新文件戳重读(密钥按salt保留)
}

bool isSlotUnlocked(const std::string& path, int slotId) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_sessions.find(path);
    return it != g_sessions.end() && it->second.keys.count(slotId) > 0;
}

bool sessionKeyFor(const std::string& path, int slotId, uint8_t out[kKeyLen]) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_sessions.find(path);
    if (it == g_sessions.end()) return false;
    auto k = it->second.keys.find(slotId);
    if (k == it->second.keys.end()) return false;
    memcpy(out, k->second.data(), kKeyLen);
    return true;
}

bool unlockPassword(const std::string& path, const std::string& password,
                    int slotId, std::string& err) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Session* s = nullptr;
    if (!probeSession(path, &s) || !s->secValid) {
        err = "此文件没有加密信息";
        return false;
    }
    const KeySlot* slot = s->sec.findSlot(slotId);
    if (!slot) { err = "密钥槽不存在"; return false; }
    uint8_t key[kKeyLen];
    if (!deriveKey(password, slot->salt, s->sec.tCost, s->sec.mCostKiB,
                   s->sec.pCost, key)) {
        err = "密钥派生失败";
        return false;
    }
    std::vector<uint8_t> plain;
    if (!aesGcmDecrypt(key, slot->vNonce, kVerifierAad, sizeof(kVerifierAad),
                       nullptr, 0, slot->vTag, plain)) {
        zeroKey(key, kKeyLen);
        err = "密码错误";
        return false;
    }
    std::array<uint8_t, kKeyLen> arr;
    memcpy(arr.data(), key, kKeyLen);
    zeroKey(key, kKeyLen);
    s->keys[slotId] = arr;
    return true;
}

bool setSlotPassword(const std::string& path, int slotId,
                     const std::string& password, std::string& err,
                     int* outSlotId) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Session* s = nullptr;
    probeSession(path, &s);  // 明文文件也建会话(sec无效→下面初始化新头)
    if (!s->secValid) { s->sec = DocSecurity{}; s->secValid = true; }
    DocSecurity& sec = s->sec;
    int id = slotId;
    KeySlot* target = nullptr;
    if (id == 0) {
        sec.master = KeySlot{};  // 换密码=新salt/verifier(旧密钥作废)
        target = &sec.master;
    } else {
        if (id < 0) id = sec.allocSlot();
        else {
            for (auto& sl : sec.slots)
                if (sl.id == id) { sl = KeySlot{}; sl.id = id; }
        }
        for (auto& sl : sec.slots) if (sl.id == id) target = &sl;
        if (!target) { KeySlot ns; ns.id = id; sec.slots.push_back(ns); target = &sec.slots.back(); }
    }
    if (!randBytes(target->salt, kSaltLen)) { err = "随机数生成失败"; return false; }
    uint8_t key[kKeyLen];
    if (!deriveKey(password, target->salt, sec.tCost, sec.mCostKiB, sec.pCost, key)) {
        err = "密钥派生失败";
        return false;
    }
    uint8_t vNonce[kNonceLen];
    if (!randBytes(vNonce, kNonceLen)) { err = "随机数生成失败"; return false; }
    std::vector<uint8_t> dummy;
    if (!aesGcmEncrypt(key, vNonce, kVerifierAad, sizeof(kVerifierAad),
                       nullptr, 0, dummy, target->vTag)) {
        err = "校验头生成失败";
        return false;
    }
    memcpy(target->vNonce, vNonce, kNonceLen);
    std::array<uint8_t, kKeyLen> arr;
    memcpy(arr.data(), key, kKeyLen);
    zeroKey(key, kKeyLen);
    s->keys[id] = arr;
    s->pending = true;
    if (outSlotId) *outSlotId = id;
    return true;
}

void removeSlotPassword(const std::string& path, int slotId) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_sessions.find(path);
    if (it == g_sessions.end()) return;
    Session& s = it->second;
    s.keys.erase(slotId);
    if (slotId == 0) {
        s.sec.master = KeySlot{};
        s.sec.fullEnc = false;
    } else {
        s.sec.slots.erase(std::remove_if(s.sec.slots.begin(), s.sec.slots.end(),
                                         [slotId](const KeySlot& k) { return k.id == slotId; }),
                          s.sec.slots.end());
    }
    s.pending = true;
}

bool needsPassword(const std::string& path) {
    // 仅 .fcc 参与探测(其余扩展名零开销)
    auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = path.substr(dot + 1);
    for (auto& c : ext) c = (char)tolower(c);
    if (ext != "fcc") return false;
    std::lock_guard<std::mutex> lk(g_mtx);
    Session* s = nullptr;
    if (!probeSession(path, &s)) return false;
    // 查看需要密钥的情形: 全加密且主槽未解锁(图层槽缺失只锁该层, 不拦整图)
    return s->sec.fullEnc && !s->keys.count(0);
}

bool hasSession(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_mtx);
    return g_sessions.count(path) > 0;
}

void clearSession(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_sessions.erase(path);
}

void transferSession(const std::string& from, const std::string& to) {
    if (from.empty() || to.empty() || from == to) return;
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_sessions.find(from);
    if (it == g_sessions.end()) return;
    Session sNew = it->second;
    sNew.probed = false;   // 新文件按同一安全头写出: 下次探测以磁盘为准(salt同则保留密钥)
    sNew.probeStamp = 0;
    g_sessions[to] = std::move(sNew);
}

bool plainEntryBytes(const std::string& path, const uint8_t* data, size_t len,
                     std::vector<uint8_t>& outPlain) {
    if (!isEncryptedPayload(data, len)) {
        outPlain.assign(data, data + len);
        return true;
    }
    std::lock_guard<std::mutex> lk(g_mtx);
    Session* s = nullptr;
    probeSession(path, &s);
    if (!s) { outPlain.clear(); return false; }
    bool missing = false;
    if (!decryptEntryPayload(data, len, s->keys, outPlain, &missing)) {
        outPlain.clear();   // 失败: 不留陈旧内容(调用方可能复用同一缓冲)
        return false;  // missing=需密码(调用方按锁定层跳过); !missing=认证失败(篡改)
    }
    return true;
}

}  // namespace crypto
}  // namespace fcp
