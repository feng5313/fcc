#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>

#include <vector>
#include <cstring>

#include "pay_crypto.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")

namespace paycrypto {

static BCRYPT_ALG_HANDLE openSha256(bool hmac) {
    BCRYPT_ALG_HANDLE h = nullptr;
    ULONG flags = hmac ? BCRYPT_ALG_HANDLE_HMAC_FLAG : 0;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, flags)))
        return nullptr;
    return h;
}

void sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
    BCRYPT_ALG_HANDLE h = openSha256(false);
    if (!h) { memset(out, 0, 32); return; }
    NTSTATUS st = BCryptHash(h, nullptr, 0,
                             (PUCHAR)data, (ULONG)len, out, 32);
    if (!BCRYPT_SUCCESS(st)) memset(out, 0, 32);
    BCryptCloseAlgorithmProvider(h, 0);
}

void hmacSha256(const uint8_t* key, size_t keyLen,
                const uint8_t* data, size_t dataLen, uint8_t out[32]) {
    BCRYPT_ALG_HANDLE hAlg = openSha256(true);
    if (!hAlg) { memset(out, 0, 32); return; }

    ULONG cbObj = 0, cbData = 0;
    BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&cbObj, sizeof(cbObj), &cbData, 0);
    std::vector<uint8_t> obj(cbObj ? cbObj : 1);

    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (!BCRYPT_SUCCESS(BCryptCreateHash(hAlg, &hHash, obj.data(), cbObj,
                                         (PUCHAR)key, (ULONG)keyLen, 0))) {
        memset(out, 0, 32);
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return;
    }
    NTSTATUS st = BCryptHashData(hHash, (PUCHAR)data, (ULONG)dataLen, 0);
    if (BCRYPT_SUCCESS(st))
        st = BCryptFinishHash(hHash, out, 32, 0);
    if (!BCRYPT_SUCCESS(st)) memset(out, 0, 32);
    BCryptDestroyHash(hHash);
    BCryptCloseAlgorithmProvider(hAlg, 0);
}

void hkdfSha256(const uint8_t* ikm, size_t ikmLen,
                const uint8_t* salt, size_t saltLen,
                const uint8_t* info, size_t infoLen,
                uint8_t* out, size_t outLen) {
    if (!out || outLen == 0 || outLen > 255u * 32) { if (out) memset(out, 0, outLen); return; }

    uint8_t zeroSalt[32] = { 0 };
    if (!salt || saltLen == 0) { salt = zeroSalt; saltLen = 32; }

    uint8_t prk[32];
    hmacSha256(salt, saltLen, ikm, ikmLen, prk);

    uint8_t t[32] = { 0 };
    size_t tLen = 0, done = 0;
    for (uint8_t i = 1; done < outLen; i++) {
        uint8_t buf[32 + 256 + 1];
        size_t n = 0;
        memcpy(buf, t, tLen); n += tLen;
        if (info && infoLen) { memcpy(buf + n, info, infoLen); n += infoLen; }
        buf[n++] = i;
        hmacSha256(prk, 32, buf, n, t);
        size_t take = (outLen - done < 32) ? (outLen - done) : 32;
        memcpy(out + done, t, take);
        done += take;
        tLen = 32;
    }
}

bool aesGcm(const uint8_t key[32], const uint8_t iv[12],
            const uint8_t* aad, size_t aadLen,
            const uint8_t* in, size_t inLen,
            uint8_t* out, uint8_t tag[16], bool enc) {
    if (!key || !iv || !tag) return false;

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0)))
        return false;

    if (!BCRYPT_SUCCESS(BCryptSetProperty(
            hAlg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM,
            sizeof(BCRYPT_CHAIN_MODE_GCM), 0))) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return false;
    }

    struct {
        BCRYPT_KEY_DATA_BLOB_HEADER hdr;
        uint8_t key[32];
    } kb;
    kb.hdr.dwMagic = BCRYPT_KEY_DATA_BLOB_MAGIC;
    kb.hdr.dwVersion = BCRYPT_KEY_DATA_BLOB_VERSION1;
    kb.hdr.cbKeyData = 32;
    memcpy(kb.key, key, 32);

    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (!BCRYPT_SUCCESS(BCryptImportKey(hAlg, nullptr, BCRYPT_KEY_DATA_BLOB,
                                        &hKey, nullptr, 0,
                                        (PUCHAR)&kb, sizeof(kb), 0))) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return false;
    }

    uint8_t nonce[12];
    memcpy(nonce, iv, 12);
    uint8_t tagBuf[16];
    memcpy(tagBuf, tag, 16);

    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
    BCRYPT_INIT_AUTH_MODE_INFO(ai);
    ai.pbNonce = nonce;         ai.cbNonce = 12;
    ai.pbAuthData = (PUCHAR)aad; ai.cbAuthData = (ULONG)aadLen;
    ai.pbTag = tagBuf;          ai.cbTag = 16;

    ULONG cbResult = 0;
    NTSTATUS st;
    if (enc)
        st = BCryptEncrypt(hKey, (PUCHAR)in, (ULONG)inLen, &ai,
                           nullptr, 0, out, (ULONG)inLen, &cbResult, 0);
    else
        st = BCryptDecrypt(hKey, (PUCHAR)in, (ULONG)inLen, &ai,
                           nullptr, 0, out, (ULONG)inLen, &cbResult, 0);

    bool ok = BCRYPT_SUCCESS(st) && cbResult == inLen;
    if (ok && enc) memcpy(tag, tagBuf, 16);
    if (!ok && inLen) {
        memset(out, 0, inLen);
        memset(tagBuf, 0, sizeof(tagBuf));
    }
    BCryptDestroyKey(hKey);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

bool randBytes(uint8_t* buf, size_t len) {
    return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, buf, (ULONG)len,
                                          BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

static std::string wideToUtf8(const wchar_t* w) {
    if (!w) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string s(len - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], len, nullptr, nullptr);
    return s;
}

static std::string readMachineGuid() {
    HKEY key = nullptr;
    LONG rc = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                            L"SOFTWARE\\Microsoft\\Cryptography",
                            0, KEY_READ | KEY_WOW64_64KEY, &key);
    if (rc != ERROR_SUCCESS) return {};
    wchar_t buf[128] = {};
    DWORD type = 0, cb = sizeof(buf) - sizeof(wchar_t);
    rc = RegQueryValueExW(key, L"MachineGuid", nullptr, &type, (LPBYTE)buf, &cb);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_SZ) return {};
    return wideToUtf8(buf);
}

static uint32_t readVolumeSerial() {
    DWORD serial = 0;
    if (!GetVolumeInformationW(L"C:\\", nullptr, 0, &serial, nullptr, nullptr, nullptr, 0))
        return 0;
    return serial;
}

static std::string readUserSid() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD need = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &need);
    if (need == 0) { CloseHandle(token); return {}; }
    std::vector<uint8_t> tu(need);
    std::string out;
    if (GetTokenInformation(token, TokenUser, tu.data(), need, &need)) {
        wchar_t* sidStr = nullptr;
        if (ConvertSidToStringSidW(((TOKEN_USER*)tu.data())->User.Sid, &sidStr)) {
            out = wideToUtf8(sidStr);
            LocalFree(sidStr);
        }
    }
    CloseHandle(token);
    return out;
}

std::string hwidMaterial() {
    char vs[32];
    snprintf(vs, sizeof(vs), "%08x", readVolumeSerial());
    std::string m = "mg|" + readMachineGuid() +
                    "|vs|" + std::string(vs) +
                    "|sid|" + readUserSid();
    return m;
}

void hwidFingerprint(uint8_t out[16]) {
    uint8_t h[32];
    std::string m = hwidMaterial();
    sha256((const uint8_t*)m.data(), m.size(), h);
    memcpy(out, h, 16);
}

std::string toHex(const uint8_t* data, size_t len) {
    static const char* kHex = "0123456789abcdef";
    std::string s;
    s.reserve(len * 2);
    for (size_t i = 0; i < len; i++) {
        s += kHex[data[i] >> 4];
        s += kHex[data[i] & 0xF];
    }
    return s;
}

}
