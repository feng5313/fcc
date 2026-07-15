// ============================================================================
// icc — 系统文件关联注册（Windows）
// 后台线程异步注册，使用 HKEY_CURRENT_USER 避免需要管理员权限
//
// 核心机制（经验证可行）:
// 1. 注册 ProgID: HKCU\Software\Classes\icc.image / icc.video
// 2. 关联扩展名: HKCU\Software\Classes\.ext → ProgID
// 3. 设置 UserChoice: HKCU\...\FileExts\.ext\UserChoice\Progid
//    - 通过 Phase 0-4 四步操作绕过 Windows 保护
//    - Phase 0: WRITE_DAC 清除 Deny 规则
//    - Phase 1: WRITE_OWNER 取得所有权
//    - Phase 2: SET_ACCESS 完全控制
//    - Phase 3: 删除旧值 → 写入新 Progid（不写 Hash）
//    - Phase 4: DENY write + GRANT read 锁定键
// ============================================================================
#include "file_association.h"
#include "log.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "advapi32.lib")

// ============================================================================
// 辅助函数
// ============================================================================
static PSID getCurrentUserSid() {
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) return nullptr;
    DWORD len = 0;
    GetTokenInformation(hToken, TokenUser, nullptr, 0, &len);
    if (len == 0) { CloseHandle(hToken); return nullptr; }
    auto* buf = new BYTE[len];
    if (!GetTokenInformation(hToken, TokenUser, buf, len, &len)) {
        delete[] buf; CloseHandle(hToken); return nullptr;
    }
    CloseHandle(hToken);
    auto* tu = reinterpret_cast<TOKEN_USER*>(buf);
    DWORD sidLen = GetLengthSid(tu->User.Sid);
    PSID result = static_cast<PSID>(new BYTE[sidLen]);
    CopySid(sidLen, result, tu->User.Sid);
    delete[] buf;
    return result;
}

static void freeLocalSid(PSID sid) { delete[] reinterpret_cast<BYTE*>(sid); }

// 设置注册表键的 DACL（完全控制当前用户）
static void setFullControlDacl(HKEY hKey, PSID userSid) {
    SECURITY_DESCRIPTOR sd;
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    EXPLICIT_ACCESS_W ea;
    memset(&ea, 0, sizeof(ea));
    ea.grfAccessPermissions = KEY_ALL_ACCESS;
    ea.grfAccessMode = SET_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(userSid);
    PACL dacl = nullptr;
    SetEntriesInAclW(1, &ea, nullptr, &dacl);
    SetSecurityDescriptorDacl(&sd, TRUE, dacl, FALSE);
    RegSetKeySecurity(hKey, DACL_SECURITY_INFORMATION, &sd);
    LocalFree(dacl);
}

// 锁定注册表键：Deny write for 当前用户+SYSTEM，Allow read for Everyone
static void lockKeyDacl(HKEY hKey, PSID userSid) {
    PSID systemSid = static_cast<PSID>(new BYTE[SECURITY_MAX_SID_SIZE]);
    DWORD sidSize = SECURITY_MAX_SID_SIZE;
    CreateWellKnownSid(WinLocalSystemSid, nullptr, systemSid, &sidSize);

    EXPLICIT_ACCESS_W ea[3];
    memset(ea, 0, sizeof(ea));
    // Deny: 当前用户写入/删除/改DACL
    ea[0].grfAccessPermissions = KEY_SET_VALUE | KEY_CREATE_SUB_KEY | DELETE | WRITE_DAC;
    ea[0].grfAccessMode = DENY_ACCESS;
    ea[0].grfInheritance = NO_INHERITANCE;
    ea[0].Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea[0].Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea[0].Trustee.ptstrName = reinterpret_cast<LPWSTR>(userSid);
    // Deny: SYSTEM 写入
    ea[1].grfAccessPermissions = KEY_SET_VALUE | KEY_CREATE_SUB_KEY | DELETE | WRITE_DAC;
    ea[1].grfAccessMode = DENY_ACCESS;
    ea[1].grfInheritance = NO_INHERITANCE;
    ea[1].Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea[1].Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea[1].Trustee.ptstrName = reinterpret_cast<LPWSTR>(systemSid);
    // Allow: Everyone 只读
    ea[2].grfAccessPermissions = KEY_READ;
    ea[2].grfAccessMode = GRANT_ACCESS;
    ea[2].grfInheritance = NO_INHERITANCE;
    ea[2].Trustee.TrusteeForm = TRUSTEE_IS_NAME;
    ea[2].Trustee.TrusteeType = TRUSTEE_IS_GROUP;
    ea[2].Trustee.ptstrName = reinterpret_cast<LPWSTR>(L"Everyone");

    PACL dacl = nullptr;
    SetEntriesInAclW(3, ea, nullptr, &dacl);
    SECURITY_DESCRIPTOR sd;
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(&sd, TRUE, dacl, FALSE);
    RegSetKeySecurity(hKey, DACL_SECURITY_INFORMATION, &sd);
    LocalFree(dacl);
    delete[] reinterpret_cast<BYTE*>(systemSid);
}

// ============================================================================
// 核心：设置 UserChoice（五阶段操作）
// ============================================================================
static bool setUserChoice(const std::wstring& ext, const std::wstring& progId, PSID userSid) {
    std::wstring ucPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\"
                         + ext + L"\\UserChoice";

    // Phase 0: 用 WRITE_DAC 打开，清除可能存在的 Deny 规则
    // （Deny KEY_WRITE 不阻止 WRITE_DAC，因为 WRITE_DAC = 0x40000 不在 KEY_WRITE 范围内）
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0, WRITE_DAC | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            setFullControlDacl(hKey, userSid);
            RegCloseKey(hKey);
        }
    }

    // Phase 1: 取得所有权
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0, WRITE_OWNER | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            SECURITY_DESCRIPTOR sd;
            InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
            SetSecurityDescriptorOwner(&sd, userSid, FALSE);
            RegSetKeySecurity(hKey, OWNER_SECURITY_INFORMATION, &sd);
            RegCloseKey(hKey);
        }
    }

    // Phase 2: SET_ACCESS 完全控制（清除所有 Deny）
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0, WRITE_DAC | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            setFullControlDacl(hKey, userSid);
            RegCloseKey(hKey);
        }
    }

    // Phase 3: 删除旧值 → 写入新 Progid
    bool written = false;
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0, KEY_WRITE | KEY_READ, &hKey) == ERROR_SUCCESS) {
            RegDeleteValueW(hKey, L"Progid");
            RegDeleteValueW(hKey, L"Hash");
            LONG r = RegSetValueExW(hKey, L"Progid", 0, REG_SZ,
                reinterpret_cast<const BYTE*>(progId.c_str()),
                static_cast<DWORD>((progId.size() + 1) * sizeof(wchar_t)));
            written = (r == ERROR_SUCCESS);
            RegCloseKey(hKey);
        }
    }

    // 如果 UserChoice 键不存在（某些扩展名可能从未被关联过），创建它
    if (!written) {
        HKEY hKey;
        DWORD disp = 0;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0, nullptr, 0,
                             KEY_WRITE, nullptr, &hKey, &disp) == ERROR_SUCCESS) {
            LONG r = RegSetValueExW(hKey, L"Progid", 0, REG_SZ,
                reinterpret_cast<const BYTE*>(progId.c_str()),
                static_cast<DWORD>((progId.size() + 1) * sizeof(wchar_t)));
            written = (r == ERROR_SUCCESS);
            RegCloseKey(hKey);
        }
    }

    if (!written) {
        dbgPrint("[关联] %S: 无法写入 UserChoice\n", ext.c_str());
        return false;
    }

    // Phase 4: 锁定键（Deny write + Allow read）
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0, WRITE_DAC | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            lockKeyDacl(hKey, userSid);
            RegCloseKey(hKey);
        }
    }

    return true;
}

// ============================================================================
// 注册 ProgID 并关联所有扩展名
// ============================================================================
static bool registerProgIDAndExtensions(const std::string& exePath,
                                          const wchar_t* progId,
                                          const wchar_t* friendlyName,
                                          const char* const* extensions,
                                          int numExtensions) {
    std::wstring wExePath(exePath.begin(), exePath.end());
    std::wstring command = L"\"" + wExePath + L"\" \"%1\"";
    std::wstring icon = L"\"" + wExePath + L"\",0";

    // ---- 1. 注册 ProgID: HKCU\Software\Classes\<progId> ----
    std::wstring progIdPath = L"Software\\Classes\\" + std::wstring(progId);

    HKEY hProgId = nullptr;
    RegCreateKeyExW(HKEY_CURRENT_USER, progIdPath.c_str(), 0, nullptr, 0,
                     KEY_WRITE, nullptr, &hProgId, nullptr);
    if (hProgId) {
        RegSetValueExW(hProgId, nullptr, 0, REG_SZ,
            reinterpret_cast<const BYTE*>(friendlyName),
            static_cast<DWORD>((wcslen(friendlyName) + 1) * sizeof(wchar_t)));

        // DefaultIcon
        HKEY hIcon = nullptr;
        RegCreateKeyExW(hProgId, L"DefaultIcon", 0, nullptr, 0, KEY_WRITE, nullptr, &hIcon, nullptr);
        if (hIcon) {
            RegSetValueExW(hIcon, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(icon.c_str()),
                static_cast<DWORD>((icon.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(hIcon);
        }

        // shell\open\command
        HKEY hShell = nullptr;
        RegCreateKeyExW(hProgId, L"shell", 0, nullptr, 0, KEY_WRITE, nullptr, &hShell, nullptr);
        if (hShell) {
            HKEY hOpen = nullptr;
            RegCreateKeyExW(hShell, L"open", 0, nullptr, 0, KEY_WRITE, nullptr, &hOpen, nullptr);
            if (hOpen) {
                HKEY hCmd = nullptr;
                RegCreateKeyExW(hOpen, L"command", 0, nullptr, 0, KEY_WRITE, nullptr, &hCmd, nullptr);
                if (hCmd) {
                    RegSetValueExW(hCmd, nullptr, 0, REG_SZ,
                        reinterpret_cast<const BYTE*>(command.c_str()),
                        static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
                    RegCloseKey(hCmd);
                }
                RegCloseKey(hOpen);
            }
            RegCloseKey(hShell);
        }
        RegCloseKey(hProgId);
    }

    // ---- 2. 关联扩展名 + 设置 UserChoice ----
    PSID userSid = getCurrentUserSid();
    if (!userSid) return false;

    int associated = 0;
    for (int i = 0; i < numExtensions; i++) {
        std::string ext(extensions[i]);
        std::wstring wExt(ext.begin(), ext.end());

        // 2a. HKCU\Software\Classes\.ext → ProgID
        std::wstring extClassPath = L"Software\\Classes\\" + wExt;
        HKEY hExt = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, extClassPath.c_str(), 0, nullptr, 0,
                             KEY_WRITE, nullptr, &hExt, nullptr) == ERROR_SUCCESS) {
            RegSetValueExW(hExt, nullptr, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(progId),
                static_cast<DWORD>((wcslen(progId) + 1) * sizeof(wchar_t)));
            RegCloseKey(hExt);
        }

        // 2b. OpenWithProgIDs
        std::wstring owpPath = extClassPath + L"\\OpenWithProgIDs";
        HKEY hOWP = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, owpPath.c_str(), 0, nullptr, 0,
                             KEY_WRITE, nullptr, &hOWP, nullptr) == ERROR_SUCCESS) {
            RegSetValueExW(hOWP, progId, 0, REG_NONE, nullptr, 0);
            RegCloseKey(hOWP);
        }

        // 2c. UserChoice (Phase 0-4)
        if (setUserChoice(wExt, progId, userSid)) {
            associated++;
        }
    }

    freeLocalSid(userSid);
    dbgPrint("[关联] %S: 关联了 %d/%d 个扩展名\n", progId, associated, numExtensions);
    return associated > 0;
}

// ============================================================================
// 通知 Shell 刷新
// ============================================================================
static void notifyShellAssociationChanged() {
    typedef void (WINAPI* PFN_SHChangeNotify)(LONG, UINT, LPCVOID, LPCVOID);
    HMODULE hShell32 = LoadLibraryW(L"shell32.dll");
    if (hShell32) {
        auto pfn = reinterpret_cast<PFN_SHChangeNotify>(GetProcAddress(hShell32, "SHChangeNotify"));
        if (pfn) {
            // SHCNE_ASSOCCHANGED = 0x08000000
            pfn(0x08000000, 0x0000, nullptr, nullptr);
        }
        FreeLibrary(hShell32);
    }
}

// ---- 支持的扩展名列表 ----
static const char* imageExts[] = {
    ".jpg", ".jpeg", ".png", ".gif", ".webp", ".bmp", ".tga",
    ".tif", ".tiff", ".ico", ".svg", ".pcx"
};
static constexpr int numImageExts = sizeof(imageExts) / sizeof(imageExts[0]);

static const char* videoExts[] = {
    ".mp4", ".mkv", ".avi", ".mov", ".wmv", ".flv", ".webm",
    ".m4v", ".mpg", ".mpeg", ".ts", ".m2ts", ".3gp", ".vob", ".ogv", ".mts"
};
static constexpr int numVideoExts = sizeof(videoExts) / sizeof(videoExts[0]);

static const char* musicExts[] = {
    ".mp3", ".flac", ".wav", ".ogg", ".oga", ".m4a", ".aac", ".opus",
    ".wma", ".ape", ".mka", ".aiff", ".aif", ".amr", ".mid", ".midi",
    ".ac3", ".dts", ".alac", ".caf"
};
static constexpr int numMusicExts = sizeof(musicExts) / sizeof(musicExts[0]);

// ============================================================================
// 取消关联：解锁 UserChoice → 删除值 → 删除键
// ============================================================================
static bool unsetUserChoice(const std::wstring& ext, PSID userSid) {
    std::wstring ucPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\"
                         + ext + L"\\UserChoice";

    // Phase 0-2: 解锁（同 setUserChoice 的前半部分）
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0, WRITE_DAC | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            setFullControlDacl(hKey, userSid);
            RegCloseKey(hKey);
        }
    }
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0, WRITE_OWNER | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            SECURITY_DESCRIPTOR sd;
            InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
            SetSecurityDescriptorOwner(&sd, userSid, FALSE);
            RegSetKeySecurity(hKey, OWNER_SECURITY_INFORMATION, &sd);
            RegCloseKey(hKey);
        }
    }
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0, WRITE_DAC | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            setFullControlDacl(hKey, userSid);
            RegCloseKey(hKey);
        }
    }

    // Phase 3: 删除 UserChoice 键
    std::wstring parentPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" + ext;
    HKEY hParent;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, parentPath.c_str(), 0, DELETE, &hParent) == ERROR_SUCCESS) {
        RegDeleteKeyW(hParent, L"UserChoice");
        RegCloseKey(hParent);
    }

    return true;
}

static bool unregisterProgIDAndExtensions(const wchar_t* progId,
                                            const char* const* extensions,
                                            int numExtensions) {
    PSID userSid = getCurrentUserSid();
    if (!userSid) return false;

    int removed = 0;
    for (int i = 0; i < numExtensions; i++) {
        std::string ext(extensions[i]);
        std::wstring wExt(ext.begin(), ext.end());

        // 删除 UserChoice
        unsetUserChoice(wExt, userSid);

        // 删除 HKCU\Software\Classes\.ext 默认值
        std::wstring extClassPath = L"Software\\Classes\\" + wExt;
        HKEY hExt;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, extClassPath.c_str(), 0, KEY_WRITE | KEY_READ, &hExt) == ERROR_SUCCESS) {
            // 只清除默认值（如果是我们设的）
            wchar_t curVal[256] = {};
            DWORD valLen = sizeof(curVal);
            DWORD type = 0;
            if (RegQueryValueExW(hExt, nullptr, nullptr, &type, reinterpret_cast<BYTE*>(curVal), &valLen) == ERROR_SUCCESS) {
                if (wcscmp(curVal, progId) == 0) {
                    RegDeleteValueW(hExt, nullptr);
                }
            }
            RegCloseKey(hExt);
        }

        // 删除 OpenWithProgIDs 中的 ProgID 条目
        std::wstring owpPath = extClassPath + L"\\OpenWithProgIDs";
        HKEY hOWP;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, owpPath.c_str(), 0, KEY_WRITE | KEY_READ, &hOWP) == ERROR_SUCCESS) {
            RegDeleteValueW(hOWP, progId);
            RegCloseKey(hOWP);
        }
        removed++;
    }

    // 删除 ProgID 本身
    std::wstring progIdPath = L"Software\\Classes\\" + std::wstring(progId);
    // 递归删除 ProgID 键（包含 DefaultIcon, shell 等子键）
    typedef LONG (WINAPI* PFN_RegDeleteTreeW)(HKEY, const wchar_t*);
    HMODULE hAdvapi32 = GetModuleHandleW(L"advapi32.dll");
    if (hAdvapi32) {
        auto pfn = reinterpret_cast<PFN_RegDeleteTreeW>(GetProcAddress(hAdvapi32, "RegDeleteTreeW"));
        if (pfn) {
            pfn(HKEY_CURRENT_USER, progIdPath.c_str());
        }
    }

    freeLocalSid(userSid);
    dbgPrint("[关联] %S: 取消了 %d/%d 个扩展名\n", progId, removed, numExtensions);
    return removed > 0;
}

// ---- 后台线程实现 ----
static void doRegisterImages(const std::string& exePath) {
    registerProgIDAndExtensions(exePath, L"icc.image", L"icc Image File",
                                 imageExts, numImageExts);
    notifyShellAssociationChanged();
    dbgPrint("[关联] 图片文件关联注册完成\n");
}

static void doRegisterVideos(const std::string& exePath) {
    registerProgIDAndExtensions(exePath, L"icc.video", L"icc Video File",
                                 videoExts, numVideoExts);
    notifyShellAssociationChanged();
    dbgPrint("[关联] 视频文件关联注册完成\n");
}

static void doRegisterMusic(const std::string& exePath) {
    registerProgIDAndExtensions(exePath, L"icc.music", L"icc Music File",
                                 musicExts, numMusicExts);
    notifyShellAssociationChanged();
    dbgPrint("[关联] 音乐文件关联注册完成\n");
}

static void doUnregisterImages() {
    unregisterProgIDAndExtensions(L"icc.image", imageExts, numImageExts);
    notifyShellAssociationChanged();
    dbgPrint("[关联] 图片文件关联已取消\n");
}

static void doUnregisterVideos() {
    unregisterProgIDAndExtensions(L"icc.video", videoExts, numVideoExts);
    notifyShellAssociationChanged();
    dbgPrint("[关联] 视频文件关联已取消\n");
}

static void doUnregisterMusic() {
    unregisterProgIDAndExtensions(L"icc.music", musicExts, numMusicExts);
    notifyShellAssociationChanged();
    dbgPrint("[关联] 音乐文件关联已取消\n");
}

// ---- 公开 API ----
std::string getIccExePath() {
    wchar_t exeBuf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    int len = WideCharToMultiByte(CP_UTF8, 0, exeBuf, -1, nullptr, 0, nullptr, nullptr);
    std::string result(len > 0 ? len - 1 : 0, '\0');
    if (len > 1) WideCharToMultiByte(CP_UTF8, 0, exeBuf, -1, result.data(), len, nullptr, nullptr);
    return result;
}

void registerImageFileAssociationsAsync(const std::string& exePath) {
    std::thread([exePath]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doRegisterImages(exePath);
    }).detach();
}

void registerVideoFileAssociationsAsync(const std::string& exePath) {
    std::thread([exePath]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doRegisterVideos(exePath);
    }).detach();
}

void unregisterImageFileAssociationsAsync() {
    std::thread([]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doUnregisterImages();
    }).detach();
}

void unregisterVideoFileAssociationsAsync() {
    std::thread([]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doUnregisterVideos();
    }).detach();
}

void registerMusicFileAssociationsAsync(const std::string& exePath) {
    std::thread([exePath]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doRegisterMusic(exePath);
    }).detach();
}

void unregisterMusicFileAssociationsAsync() {
    std::thread([]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doUnregisterMusic();
    }).detach();
}

#else // 非 Windows 平台 — 空操作

std::string getIccExePath() { return {}; }
void registerImageFileAssociationsAsync(const std::string&) {}
void registerVideoFileAssociationsAsync(const std::string&) {}
void registerMusicFileAssociationsAsync(const std::string&) {}
void unregisterImageFileAssociationsAsync() {}
void unregisterVideoFileAssociationsAsync() {}
void unregisterMusicFileAssociationsAsync() {}

#endif
