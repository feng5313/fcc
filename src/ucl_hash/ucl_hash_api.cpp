// ============================================================================
// fcc-side wrapper for vendored UserChoiceLatest hash implementation
// (upstream: https://github.com/cssxn/UserChoiceLatestHash, MIT, (c) 2026 cssxn)
// vendor: HashCommon.h / HashCodec.cpp / HashTables.cpp / UserChoiceLatestHashTables.inc
// 种子+查表=Windows全局常量（跨机通用，上游README样例跨机复算验证通过）
// ============================================================================
#include "ucl_hash_api.h"
#include "HashCommon.h"  // vendor

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstring>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "crypt32.lib")

namespace uclhash {

bool GetMachineIdTrimmed(std::string& out) {
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\SQMClient", 0,
                      KEY_QUERY_VALUE | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS)
        return false;
    wchar_t buf[128] = {};
    DWORD cb = sizeof(buf), type = 0;
    LONG r = RegQueryValueExW(hKey, L"MachineID", nullptr, &type,
                              reinterpret_cast<BYTE*>(buf), &cb);
    RegCloseKey(hKey);
    if (r != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ))
        return false;
    std::wstring v(buf);
    if (v.size() >= 2 && v.front() == L'{' && v.back() == L'}')
        v = v.substr(1, v.size() - 2);
    out.reserve(v.size());  // GUID ASCII 显式窄化(wstring→string逐字符cast, 避免assign迭代器C4244)
    for (wchar_t wc : v) out.push_back((char)wc);
    return !out.empty();
}

bool GetSidString(std::string& out) {
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken))
        return false;
    DWORD len = 0;
    GetTokenInformation(hToken, TokenUser, nullptr, 0, &len);
    bool ok = false;
    if (len > 0) {
        BYTE* buf = (BYTE*)malloc(len);
        if (buf && GetTokenInformation(hToken, TokenUser, buf, len, &len)) {
            TOKEN_USER* tu = (TOKEN_USER*)buf;
            LPWSTR sidStr = nullptr;
            if (ConvertSidToStringSidW(tu->User.Sid, &sidStr)) {
                for (const wchar_t* p = sidStr; *p; ++p) out += (char)*p;  // ASCII digits/dash
                LocalFree(sidStr);
                ok = true;
            }
        }
        free(buf);
    }
    CloseHandle(hToken);
    return ok;
}

// canonical 拼接（上游 RegistryContext.cpp BuildCanonicalInput，mod_class=MachineID末字符%3）
std::string BuildCanonical(const std::string& machineIdTrimmed,
                           const std::string& extWithDot,
                           const std::string& tsHex,
                           const std::string& progid,
                           const std::string& sid) {
    if (machineIdTrimmed.empty())
        return {};
    const int mod = (unsigned char)machineIdTrimmed.back() % 3;
    static const char* kSalt[3] = {
        "Copyright (C) Microsoft. All rights reserved {3822B7CA-C2F4-4889-B8CC-4CE39A8FB81C}",
        "Copyright (C) Microsoft. All rights reserved {D185E0A1-E265-4724-AA21-3A17B038D72E}",
        "Copyright (C) Microsoft. All rights reserved {97B6BCF4-C367-4577-95BE-73BD3053A5E0}",
    };
    std::string c;
    if (mod == 0)
        c = std::string(kSalt[0]) + extWithDot + tsHex + machineIdTrimmed + progid + sid;
    else if (mod == 1)
        c = std::string(kSalt[1]) + tsHex + extWithDot + sid + machineIdTrimmed + progid;
    else
        c = sid + tsHex + std::string(kSalt[2]) + extWithDot + machineIdTrimmed + progid;
    for (auto& ch : c)
        ch = (char)tolower((unsigned char)ch);
    return c;
}

// vendor ComputeHash（输入 canonical 小写 ASCII；输出 base64）
std::string ComputeHash(const std::string& canonicalLower) {
    if (canonicalLower.empty())
        return {};
    std::wstring wc(canonicalLower.begin(), canonicalLower.end());
    UserChoiceLatestHash::WorkingSeeds seeds;
    UserChoiceLatestHash::LoadProvidedSeeds(&seeds);
    std::wstring hash;
    if (!UserChoiceLatestHash::ComputeHash(wc, seeds, false, &hash, nullptr))
        return {};
    std::string out;
    for (wchar_t c : hash) out += (char)c;  // base64 ASCII
    return out;
}

}  // namespace uclhash
