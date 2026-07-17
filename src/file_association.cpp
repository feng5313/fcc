// ============================================================================
// fcc — 系统文件关联注册（Windows）
// 完全参考 7-Zip RegistryAssociations.cpp
//
// AddShellExtensionInfo: 写 HKCU + HKLM
//   .ext                    → "fcc.ext" (ProgID)
//   fcc.ext                 → "ext File"
//   fcc.ext\DefaultIcon     → "exePath,0"
//   fcc.ext\shell           → ""
//   fcc.ext\shell\open      → ""
//   fcc.ext\shell\open\command → "exePath \"%1\""
//
// DeleteShellExtensionInfo: 递归删除 .ext 键 + ProgID键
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
// 扩展名定义（无前导点，与7-Zip一致）
// ============================================================================
static const char* kImageExts[] = {
    "jpg", "jpeg", "png", "gif", "webp", "bmp", "tga",
    "tif", "tiff", "ico", "svg", "pcx"
};
static constexpr int kNumImageExts = sizeof(kImageExts) / sizeof(kImageExts[0]);

static const char* kVideoExts[] = {
    "mp4", "mkv", "avi", "mov", "wmv", "flv", "webm",
    "m4v", "mpg", "mpeg", "ts", "m2ts", "3gp", "vob", "ogv", "mts"
};
static constexpr int kNumVideoExts = sizeof(kVideoExts) / sizeof(kVideoExts[0]);

static const char* kMusicExts[] = {
    "mp3", "flac", "wav", "ogg", "oga", "m4a", "aac", "opus",
    "wma", "ape", "mka", "aiff", "aif", "amr", "mid", "midi",
    "ac3", "dts", "alac", "caf"
};
static constexpr int kNumMusicExts = sizeof(kMusicExts) / sizeof(kMusicExts[0]);

// ============================================================================
// 辅助
// ============================================================================
static std::wstring toWStr(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

// 7-Zip: GetExtProgramKeyName(ext) = prefix + ext
static std::wstring getProgIdForExt(const std::wstring& ext) {
    return L"fcc." + ext;
}

static void regSetString(HKEY hKey, const wchar_t* name, const wchar_t* data) {
    RegSetValueExW(hKey, name, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(data),
        static_cast<DWORD>((wcslen(data) + 1) * sizeof(wchar_t)));
}

// ============================================================================
// UserChoice 处理（Windows 10/11 关键机制）
//
// Windows 10/11 的默认程序由 UserChoice 决定，位置：
//   HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\.{ext}\UserChoice
// 该键包含 ProgId + Hash，Hash 由 Windows 内部算法生成，无法伪造。
// UserChoice 优先级高于 HKCU\Software\Classes\.ext 的 ProgID 设置。
//
// 解决方案（参考 PotPlayer 等程序的做法）：
//   注册关联时删除 UserChoice → Windows 回退到 HKCU\Software\Classes\.ext 的 ProgID
// ============================================================================

// UserChoice 的注册表路径
static std::wstring getUserChoicePath(const std::wstring& ext) {
    return L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\." + ext + L"\\UserChoice";
}

// FileExts 的 OpenWithProgids 路径
static std::wstring getOpenWithProgidsPath(const std::wstring& ext) {
    return L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\." + ext + L"\\OpenWithProgids";
}

// 读取 UserChoice 的 ProgId 值（返回空串表示无 UserChoice 或读取失败）
static std::wstring readUserChoiceProgId(const std::wstring& ext) {
    std::wstring path = getUserChoicePath(ext);
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        wchar_t val[256] = {};
        DWORD len = sizeof(val);
        if (RegQueryValueExW(hKey, L"ProgId", nullptr, nullptr,
                             reinterpret_cast<BYTE*>(val), &len) == ERROR_SUCCESS) {
            RegCloseKey(hKey);
            return val;
        }
        RegCloseKey(hKey);
    }
    return L"";
}

// 删除 UserChoice 键（使 Windows 回退到 HKCU\Software\Classes\.ext 的 ProgID）
// UserChoice 被 Windows ACL 保护，需要通过 take-ownership + 修改 ACL 才能删除
// 参考 scripts/fix_assoc.c 中验证过的 unlockAndDeleteUserChoice 方法
static void deleteUserChoice(const std::wstring& ext) {
    std::wstring ucPath = getUserChoicePath(ext);
    std::wstring parentPath =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\." + ext;

    // 获取当前用户 SID
    PSID userSid = nullptr;
    {
        HANDLE hToken = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) {
            DWORD len = 0;
            GetTokenInformation(hToken, TokenUser, nullptr, 0, &len);
            if (len > 0) {
                BYTE* buf = (BYTE*)malloc(len);
                if (buf && GetTokenInformation(hToken, TokenUser, buf, len, &len)) {
                    TOKEN_USER* tu = (TOKEN_USER*)buf;
                    DWORD sidLen = GetLengthSid(tu->User.Sid);
                    userSid = (PSID)malloc(sidLen);
                    if (userSid) CopySid(sidLen, userSid, tu->User.Sid);
                }
                free(buf);
            }
            CloseHandle(hToken);
        }
    }
    if (!userSid) return;

    // 设置 FullControl DACL 的辅助 lambda
    auto setFullControlDacl = [](HKEY hKey, PSID sid) {
        SECURITY_DESCRIPTOR sd;
        InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
        EXPLICIT_ACCESS_W ea;
        memset(&ea, 0, sizeof(ea));
        ea.grfAccessPermissions = KEY_ALL_ACCESS;
        ea.grfAccessMode = SET_ACCESS;
        ea.grfInheritance = NO_INHERITANCE;
        ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
        ea.Trustee.ptstrName = (LPWSTR)sid;
        PACL dacl = nullptr;
        if (SetEntriesInAclW(1, &ea, nullptr, &dacl) == ERROR_SUCCESS) {
            SetSecurityDescriptorDacl(&sd, TRUE, dacl, FALSE);
            RegSetKeySecurity(hKey, DACL_SECURITY_INFORMATION, &sd);
            LocalFree(dacl);
        }
    };

    // Phase 0: 尝试直接 WRITE_DAC
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0,
                          WRITE_DAC | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            setFullControlDacl(hKey, userSid);
            RegCloseKey(hKey);
        }
    }

    // Phase 1: Take ownership（需要 SeTakeOwnershipPrivilege）
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0,
                          WRITE_OWNER | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            SECURITY_DESCRIPTOR sd;
            InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
            SetSecurityDescriptorOwner(&sd, userSid, FALSE);
            RegSetKeySecurity(hKey, OWNER_SECURITY_INFORMATION, &sd);
            RegCloseKey(hKey);
        }
    }

    // Phase 2: 再次 WRITE_DAC（现在已经是 owner）
    {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0,
                          WRITE_DAC | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
            setFullControlDacl(hKey, userSid);
            RegCloseKey(hKey);
        }
    }

    // Phase 3: 删除 UserChoice 键
    {
        HKEY hParent;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, parentPath.c_str(), 0,
                          DELETE | KEY_READ, &hParent) == ERROR_SUCCESS) {
            RegDeleteKeyW(hParent, L"UserChoice");
            RegCloseKey(hParent);
        }
    }

    free(userSid);
}

// ============================================================================
// 使用 SetUserFTA.exe 设置 UserChoice（含正确的 Windows Hash）
//
// Windows 10/11 的 UserChoice 包含 Hash 字段，Hash 由 Windows 内部算法生成。
// 算法在 windows.storage.dll 中，未公开，无法通过官方 API 设置。
// SetUserFTA.exe (作者 Christoph Kolbicz) 已逆向该算法。
// 参考博客: https://kolbi.cz/blog/2017/10/25/setuserfta-userchoice-hash-defeated-set-file-type-associations-per-user/
// ============================================================================
static void setUserChoiceWithTool(const std::wstring& ext, const std::wstring& progId) {
    // 获取 SetUserFTA.exe 路径（与 fcc.exe 同目录）
    wchar_t exeDir[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exeDir, MAX_PATH);
    wchar_t* lastSlash = wcsrchr(exeDir, L'\\');
    if (lastSlash) *lastSlash = 0;

    std::wstring toolPath = std::wstring(exeDir) + L"\\SetUserFTA.exe";
    std::wstring dotExt = L"." + ext;

    // 构建命令行: SetUserFTA.exe .ext fcc.ext
    std::wstring cmd = L"\"" + toolPath + L"\" " + dotExt + L" " + progId;

    // 创建进程并等待
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};

    // CreateProcess 需要可写缓冲区
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);

    if (CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW, nullptr, exeDir, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 5000); // 最多等5秒
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    } else {
        dbgPrint("[关联] SetUserFTA.exe 未找到或执行失败: %S\n", toolPath.c_str());
    }
}

// 将 ProgID 添加到 OpenWithProgids（出现在"打开方式"列表中）
static void addToOpenWithProgids(const std::wstring& ext, const std::wstring& progId) {
    std::wstring path = getOpenWithProgidsPath(ext);
    HKEY hKey;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        // REG_NONE 类型，无数据（与 PotPlayer / Windows 自身一致）
        RegSetValueExW(hKey, progId.c_str(), 0, REG_NONE, nullptr, 0);
        RegCloseKey(hKey);
    }
}

// 从 OpenWithProgids 移除 ProgID
static void removeFromOpenWithProgids(const std::wstring& ext, const std::wstring& progId) {
    std::wstring path = getOpenWithProgidsPath(ext);
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_SET_VALUE, &hKey) == ERROR_SUCCESS) {
        RegDeleteValueW(hKey, progId.c_str());
        RegCloseKey(hKey);
    }
}

// ============================================================================
// DeleteShellExtensionInfo — 对应 7-Zip 同名函数
// 对 HKCU 和 HKLM 都执行（HKLM 无权限时静默失败）
// 同时清理旧版 icc.* 残留的 ProgID（从 icc 改名为 fcc 的向后兼容）
// ============================================================================
static void deleteShellExtensionInfoHKEY(HKEY root, const std::wstring& ext) {
    std::wstring extPath = L"Software\\Classes\\." + ext;
    RegDeleteTreeW(root, extPath.c_str());
    // 删除当前 ProgID (fcc.ext)
    std::wstring progIdPath = L"Software\\Classes\\" + getProgIdForExt(ext);
    RegDeleteTreeW(root, progIdPath.c_str());
    // 清理旧版 icc.* ProgID 残留 (icc→fcc 改名兼容)
    std::wstring legacyProgIdPath = L"Software\\Classes\\icc." + ext;
    RegDeleteTreeW(root, legacyProgIdPath.c_str());
}

void deleteShellExtensionInfo(const std::wstring& ext) {
    deleteShellExtensionInfoHKEY(HKEY_CURRENT_USER, ext);
    deleteShellExtensionInfoHKEY(HKEY_LOCAL_MACHINE, ext);

    std::wstring progId = getProgIdForExt(ext);

    // 如果 UserChoice 指向 fcc，删除它让 Windows 回退到系统默认
    std::wstring ucProgId = readUserChoiceProgId(ext);
    if (_wcsicmp(ucProgId.c_str(), progId.c_str()) == 0) {
        deleteUserChoice(ext);
    }

    // 从"打开方式"列表中移除
    removeFromOpenWithProgids(ext, progId);
}

// ============================================================================
// AddShellExtensionInfo — 完全对应 7-Zip 同名函数
// 对 HKCU 和 HKLM 都执行（HKLM 无权限时静默失败，与 7-Zip 一致）
// ============================================================================
static LONG addShellExtensionInfoHKEY(HKEY root,
                                       const std::wstring& ext,
                                       const std::wstring& programTitle,
                                       const std::wstring& programOpenCommand,
                                       const std::wstring& iconPath,
                                       int iconIndex) {
    // 1. 先删除旧关联
    deleteShellExtensionInfoHKEY(root, ext);

    std::wstring progIdName = getProgIdForExt(ext);

    // 2. 创建 .ext 键，默认值 = ProgID
    {
        std::wstring extPath = L"Software\\Classes\\." + ext;
        HKEY hExt;
        LONG r = RegCreateKeyExW(root, extPath.c_str(), 0, nullptr, 0,
                                 KEY_WRITE, nullptr, &hExt, nullptr);
        if (r != ERROR_SUCCESS) return r;
        regSetString(hExt, nullptr, progIdName.c_str());
        RegCloseKey(hExt);
    }

    // 3. 创建 ProgID 键
    std::wstring progIdPath = L"Software\\Classes\\" + progIdName;
    HKEY hProgId;
    LONG r = RegCreateKeyExW(root, progIdPath.c_str(), 0, nullptr, 0,
                             KEY_WRITE, nullptr, &hProgId, nullptr);
    if (r != ERROR_SUCCESS) return r;

    regSetString(hProgId, nullptr, programTitle.c_str());

    // 4. DefaultIcon
    {
        HKEY hIcon;
        if (RegCreateKeyExW(hProgId, L"DefaultIcon", 0, nullptr, 0,
                            KEY_WRITE, nullptr, &hIcon, nullptr) == ERROR_SUCCESS) {
            std::wstring iconStr = iconPath + L"," + std::to_wstring(iconIndex);
            regSetString(hIcon, nullptr, iconStr.c_str());
            RegCloseKey(hIcon);
        }
    }

    // 5. shell\open\command
    {
        HKEY hShell;
        if (RegCreateKeyExW(hProgId, L"shell", 0, nullptr, 0,
                            KEY_WRITE, nullptr, &hShell, nullptr) == ERROR_SUCCESS) {
            regSetString(hShell, nullptr, L"");
            HKEY hOpen;
            if (RegCreateKeyExW(hShell, L"open", 0, nullptr, 0,
                                KEY_WRITE, nullptr, &hOpen, nullptr) == ERROR_SUCCESS) {
                regSetString(hOpen, nullptr, L"");
                HKEY hCmd;
                if (RegCreateKeyExW(hOpen, L"command", 0, nullptr, 0,
                                    KEY_WRITE, nullptr, &hCmd, nullptr) == ERROR_SUCCESS) {
                    regSetString(hCmd, nullptr, programOpenCommand.c_str());
                    RegCloseKey(hCmd);
                }
                RegCloseKey(hOpen);
            }
            RegCloseKey(hShell);
        }
    }

    RegCloseKey(hProgId);
    return ERROR_SUCCESS;
}

void addShellExtensionInfo(const std::wstring& ext,
                           const std::wstring& programTitle,
                           const std::wstring& programOpenCommand,
                           const std::wstring& iconPath,
                           int iconIndex) {
    // 对应 7-Zip: group==0 → HKCU, group==1 → HKLM
    addShellExtensionInfoHKEY(HKEY_CURRENT_USER, ext, programTitle,
                              programOpenCommand, iconPath, iconIndex);
    addShellExtensionInfoHKEY(HKEY_LOCAL_MACHINE, ext, programTitle,
                              programOpenCommand, iconPath, iconIndex);

    std::wstring progId = getProgIdForExt(ext);

    // ★ 使用 SetUserFTA.exe 设置 UserChoice（包含正确的 Windows Hash）
    // UserChoice 的 Hash 由 Windows 内部算法生成，无法伪造
    // SetUserFTA (作者 Kolbicz) 已逆向该算法，是目前唯一可靠的程序化设置方式
    setUserChoiceWithTool(ext, progId);

    // 添加到"打开方式"列表
    addToOpenWithProgids(ext, progId);

    dbgPrint("[关联] %S → %S (UserChoice set via SetUserFTA)\n", ext.c_str(), progId.c_str());
}

// ============================================================================
// SHChangeNotify
// ============================================================================
static void notifyShell() {
    typedef void (WINAPI* PFN_SHChangeNotify)(LONG, UINT, LPCVOID, LPCVOID);
    HMODULE hShell32 = LoadLibraryW(L"shell32.dll");
    if (hShell32) {
        auto pfn = reinterpret_cast<PFN_SHChangeNotify>(GetProcAddress(hShell32, "SHChangeNotify"));
        if (pfn) pfn(0x08000000, 0x0000, nullptr, nullptr);
        FreeLibrary(hShell32);
    }
}

// ============================================================================
// 查询/注册/取消 — UI 直接调用
// ext 参数带 . 前缀（如 ".jpg"）
// ============================================================================

// 对应 7-Zip CShellExtInfo::ReadFromRegistry + IsIt7Zip
// 检查 fcc 是否已为该扩展名注册了 ProgID
// 注意：此函数只检查 fcc 的注册是否完成，不检查 Windows UserChoice
// （UserChoice 由 Windows 控制，即使 fcc 注册了 ProgID，UserChoice 可能仍指向其他程序）
bool isExtAssociatedWithFcc(const std::string& ext) {
    std::string extNoDot = (ext.size() > 0 && ext[0] == '.') ? ext.substr(1) : ext;
    std::wstring wExt = toWStr(extNoDot);
    std::wstring extPath = L"Software\\Classes\\." + wExt;

    auto checkHkey = [](HKEY root, const std::wstring& path) -> bool {
        HKEY hKey;
        if (RegOpenKeyExW(root, path.c_str(), 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            wchar_t val[256] = {};
            DWORD len = sizeof(val);
            DWORD type = 0;
            bool result = false;
            if (RegQueryValueExW(hKey, nullptr, nullptr, &type,
                                 reinterpret_cast<BYTE*>(val), &len) == ERROR_SUCCESS) {
                result = (_wcsnicmp(val, L"fcc.", 4) == 0);
            }
            RegCloseKey(hKey);
            return result;
        }
        return false;
    };

    if (checkHkey(HKEY_CURRENT_USER, extPath)) return true;
    if (checkHkey(HKEY_LOCAL_MACHINE, extPath)) return true;
    return false;
}

// ============================================================================
// 清理旧版 icc.* ProgID 残留（从 icc 改名为 fcc 的一次性迁移）
// 删除所有 icc.<ext> ProgID 键，以及 .ext 默认值指向 icc.* 的关联
// ============================================================================
static void cleanupLegacyIccProgIds() {
    // 合并所有扩展名列表
    const char* const allExts[] = {
        "jpg", "jpeg", "png", "gif", "webp", "bmp", "tga",
        "tif", "tiff", "ico", "svg", "pcx",
        "mp4", "mkv", "avi", "mov", "wmv", "flv", "webm",
        "m4v", "mpg", "mpeg", "ts", "m2ts", "3gp", "vob", "ogv", "mts",
        "mp3", "flac", "wav", "ogg", "oga", "m4a", "aac", "opus",
        "wma", "ape", "mka", "aiff", "aif", "amr", "mid", "midi",
        "ac3", "dts", "alac", "caf"
    };
    constexpr int kNumAllExts = sizeof(allExts) / sizeof(allExts[0]);

    int cleaned = 0;
    for (int i = 0; i < kNumAllExts; i++) {
        std::wstring wExt = toWStr(allExts[i]);
        // 检查 HKCU\.ext 默认值是否指向 icc.*
        std::wstring extPath = L"Software\\Classes\\." + wExt;
        bool needClean = false;

        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, extPath.c_str(), 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            wchar_t val[256] = {};
            DWORD len = sizeof(val);
            if (RegQueryValueExW(hKey, nullptr, nullptr, nullptr,
                                 reinterpret_cast<BYTE*>(val), &len) == ERROR_SUCCESS) {
                if (_wcsnicmp(val, L"icc.", 4) == 0) needClean = true;
            }
            RegCloseKey(hKey);
        }

        // 删除旧版 icc.<ext> ProgID 键（无论 .ext 是否指向它）
        std::wstring legacyProgId = L"Software\\Classes\\icc." + wExt;
        if (RegDeleteTreeW(HKEY_CURRENT_USER, legacyProgId.c_str()) == ERROR_SUCCESS)
            cleaned++;
        RegDeleteTreeW(HKEY_LOCAL_MACHINE, legacyProgId.c_str());

        // 如果 .ext 默认值指向 icc.*，清除该关联（指向不存在的 ProgID）
        if (needClean) {
            RegDeleteTreeW(HKEY_CURRENT_USER, extPath.c_str());
            cleaned++;
        }

        // 如果 UserChoice 指向 icc.*，删除它
        std::wstring ucProgId = readUserChoiceProgId(wExt);
        if (_wcsnicmp(ucProgId.c_str(), L"icc.", 4) == 0) {
            deleteUserChoice(wExt);
            cleaned++;
        }

        // 从 OpenWithProgids 中移除 icc.* 残留
        removeFromOpenWithProgids(wExt, L"icc." + wExt);
    }

    // 清理 HKCU\Software\Classes\Applications\icc.exe
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\Applications\\icc.exe");

    if (cleaned > 0) {
        notifyShell();
        dbgPrint("[关联] 清理了 %d 个旧版 icc.* 注册表残留\n", cleaned);
    }
}

void cleanupLegacyAssociations() {
    cleanupLegacyIccProgIds();
}

void registerOneExtension(const std::string& exePath, const std::string& ext) {
    std::string extNoDot = (ext.size() > 0 && ext[0] == '.') ? ext.substr(1) : ext;
    std::wstring wExt = toWStr(extNoDot);
    std::wstring wExe = toWStr(exePath);
    std::wstring command = L"\"" + wExe + L"\" \"%1\"";

    std::wstring title = wExt + L" File";
    if (!title.empty()) title[0] = towupper(title[0]);

    addShellExtensionInfo(wExt, title, command, wExe, 0);
    notifyShell();
}

void unregisterOneExtension(const std::string& ext) {
    std::string extNoDot = (ext.size() > 0 && ext[0] == '.') ? ext.substr(1) : ext;
    deleteShellExtensionInfo(toWStr(extNoDot));
    notifyShell();
    dbgPrint("[关联] 取消 %s\n", ext.c_str());
}

// ============================================================================
// getFccExePath
// ============================================================================
std::string getFccExePath() {
    wchar_t exeBuf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    int len = WideCharToMultiByte(CP_UTF8, 0, exeBuf, -1, nullptr, 0, nullptr, nullptr);
    std::string result(len > 0 ? len - 1 : 0, '\0');
    if (len > 1) WideCharToMultiByte(CP_UTF8, 0, exeBuf, -1, result.data(), len, nullptr, nullptr);
    return result;
}

// ============================================================================
// 扩展名列表 API
// ============================================================================
const std::vector<std::string>& getImageExts() {
    static std::vector<std::string> v;
    if (v.empty())
        for (int i = 0; i < kNumImageExts; i++)
            v.push_back(std::string(".") + kImageExts[i]);
    return v;
}
const std::vector<std::string>& getVideoExts() {
    static std::vector<std::string> v;
    if (v.empty())
        for (int i = 0; i < kNumVideoExts; i++)
            v.push_back(std::string(".") + kVideoExts[i]);
    return v;
}
const std::vector<std::string>& getMusicExts() {
    static std::vector<std::string> v;
    if (v.empty())
        for (int i = 0; i < kNumMusicExts; i++)
            v.push_back(std::string(".") + kMusicExts[i]);
    return v;
}
const std::vector<std::string>& getAllSupportedExts() {
    static std::vector<std::string> v;
    if (v.empty()) {
        v.insert(v.end(), getImageExts().begin(), getImageExts().end());
        v.insert(v.end(), getVideoExts().begin(), getVideoExts().end());
        v.insert(v.end(), getMusicExts().begin(), getMusicExts().end());
    }
    return v;
}

AssocCategory getExtCategory(const std::string& ext) {
    std::string e = (ext.size() > 0 && ext[0] == '.') ? ext.substr(1) : ext;
    for (int i = 0; i < kNumImageExts; i++) if (e == kImageExts[i]) return AssocCategory::Image;
    for (int i = 0; i < kNumVideoExts; i++) if (e == kVideoExts[i]) return AssocCategory::Video;
    return AssocCategory::Music;
}

std::string getExtProgId(const std::string& ext) {
    return "fcc." + ((ext.size() > 0 && ext[0] == '.') ? ext.substr(1) : ext);
}

// ============================================================================
// 批量异步注册/取消
// ============================================================================
static void doRegisterBatch(const std::string& exePath, const char* const* exts, int count) {
    std::wstring wExe = toWStr(exePath);
    std::wstring command = L"\"" + wExe + L"\" \"%1\"";
    int registered = 0;
    for (int i = 0; i < count; i++) {
        std::string dotExt = std::string(".") + exts[i];
        // 只注册尚未关联到 fcc 的扩展名
        if (isExtAssociatedWithFcc(dotExt))
            continue;
        std::wstring wExt = toWStr(exts[i]);
        std::wstring title = wExt + L" File";
        if (!title.empty()) title[0] = towupper(title[0]);
        addShellExtensionInfo(wExt, title, command, wExe, 0);
        registered++;
    }
    if (registered > 0)
        notifyShell();
    dbgPrint("[关联] 注册了 %d/%d 个新扩展名\n", registered, count);
}

static void doUnregisterBatch(const char* const* exts, int count) {
    for (int i = 0; i < count; i++)
        deleteShellExtensionInfo(toWStr(exts[i]));
    notifyShell();
}

void registerImageFileAssociationsAsync(const std::string& exePath) {
    std::thread([exePath]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doRegisterBatch(exePath, kImageExts, kNumImageExts);
        dbgPrint("[关联] 图片关联完成\n");
    }).detach();
}
void registerVideoFileAssociationsAsync(const std::string& exePath) {
    std::thread([exePath]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doRegisterBatch(exePath, kVideoExts, kNumVideoExts);
        dbgPrint("[关联] 视频关联完成\n");
    }).detach();
}
void registerMusicFileAssociationsAsync(const std::string& exePath) {
    std::thread([exePath]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doRegisterBatch(exePath, kMusicExts, kNumMusicExts);
        dbgPrint("[关联] 音乐关联完成\n");
    }).detach();
}
void unregisterImageFileAssociationsAsync() {
    std::thread([]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doUnregisterBatch(kImageExts, kNumImageExts);
        dbgPrint("[关联] 图片关联已取消\n");
    }).detach();
}
void unregisterVideoFileAssociationsAsync() {
    std::thread([]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doUnregisterBatch(kVideoExts, kNumVideoExts);
        dbgPrint("[关联] 视频关联已取消\n");
    }).detach();
}
void unregisterMusicFileAssociationsAsync() {
    std::thread([]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doUnregisterBatch(kMusicExts, kNumMusicExts);
        dbgPrint("[关联] 音乐关联已取消\n");
    }).detach();
}

// 7-Zip 不在关联模块处理右键菜单
void registerContextMenu(const std::string&) {}
void unregisterContextMenu() {}
bool isContextMenuRegistered() { return false; }

#else // 非 Windows

std::string getFccExePath() { return {}; }
const std::vector<std::string>& getImageExts() { static std::vector<std::string> e; return e; }
const std::vector<std::string>& getVideoExts() { static std::vector<std::string> e; return e; }
const std::vector<std::string>& getMusicExts() { static std::vector<std::string> e; return e; }
const std::vector<std::string>& getAllSupportedExts() { static std::vector<std::string> e; return e; }
AssocCategory getExtCategory(const std::string&) { return AssocCategory::Image; }
std::string getExtProgId(const std::string&) { return {}; }
bool isExtAssociatedWithFcc(const std::string&) { return false; }
void registerOneExtension(const std::string&, const std::string&) {}
void unregisterOneExtension(const std::string&) {}
void cleanupLegacyAssociations() {}
void registerContextMenu(const std::string&) {}
void unregisterContextMenu() {}
bool isContextMenuRegistered() { return false; }
void registerImageFileAssociationsAsync(const std::string&) {}
void registerVideoFileAssociationsAsync(const std::string&) {}
void registerMusicFileAssociationsAsync(const std::string&) {}
void unregisterImageFileAssociationsAsync() {}
void unregisterVideoFileAssociationsAsync() {}
void unregisterMusicFileAssociationsAsync() {}

#endif
