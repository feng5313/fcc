// ============================================================================
// icc — 系统文件关联注册（Windows）
// 完全参考 7-Zip RegistryAssociations.cpp
//
// AddShellExtensionInfo: 写 HKCU + HKLM
//   .ext                    → "icc.ext" (ProgID)
//   icc.ext                 → "ext File"
//   icc.ext\DefaultIcon     → "exePath,0"
//   icc.ext\shell           → ""
//   icc.ext\shell\open      → ""
//   icc.ext\shell\open\command → "exePath \"%1\""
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
#include <string>
#include <thread>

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
    return L"icc." + ext;
}

static void regSetString(HKEY hKey, const wchar_t* name, const wchar_t* data) {
    RegSetValueExW(hKey, name, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(data),
        static_cast<DWORD>((wcslen(data) + 1) * sizeof(wchar_t)));
}

// ============================================================================
// DeleteShellExtensionInfo — 对应 7-Zip 同名函数
// 对 HKCU 和 HKLM 都执行（HKLM 无权限时静默失败）
// ============================================================================
static void deleteShellExtensionInfoHKEY(HKEY root, const std::wstring& ext) {
    std::wstring extPath = L"Software\\Classes\\." + ext;
    RegDeleteTreeW(root, extPath.c_str());
    std::wstring progIdPath = L"Software\\Classes\\" + getProgIdForExt(ext);
    RegDeleteTreeW(root, progIdPath.c_str());
}

void deleteShellExtensionInfo(const std::wstring& ext) {
    deleteShellExtensionInfoHKEY(HKEY_CURRENT_USER, ext);
    deleteShellExtensionInfoHKEY(HKEY_LOCAL_MACHINE, ext);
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
    dbgPrint("[关联] %S → %S\n", ext.c_str(), getProgIdForExt(ext).c_str());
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
bool isExtAssociatedWithIcc(const std::string& ext) {
    std::string extNoDot = (ext.size() > 0 && ext[0] == '.') ? ext.substr(1) : ext;
    std::wstring wExt = toWStr(extNoDot);
    std::wstring extPath = L"Software\\Classes\\." + wExt;

    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, extPath.c_str(), 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        wchar_t val[256] = {};
        DWORD len = sizeof(val);
        DWORD type = 0;
        bool result = false;
        if (RegQueryValueExW(hKey, nullptr, nullptr, &type,
                             reinterpret_cast<BYTE*>(val), &len) == ERROR_SUCCESS) {
            result = (_wcsnicmp(val, L"icc.", 4) == 0);
        }
        RegCloseKey(hKey);
        return result;
    }
    // 也检查 HKLM
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, extPath.c_str(), 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        wchar_t val[256] = {};
        DWORD len = sizeof(val);
        DWORD type = 0;
        bool result = false;
        if (RegQueryValueExW(hKey, nullptr, nullptr, &type,
                             reinterpret_cast<BYTE*>(val), &len) == ERROR_SUCCESS) {
            result = (_wcsnicmp(val, L"icc.", 4) == 0);
        }
        RegCloseKey(hKey);
        return result;
    }
    return false;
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
// getIccExePath
// ============================================================================
std::string getIccExePath() {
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
    return "icc." + ((ext.size() > 0 && ext[0] == '.') ? ext.substr(1) : ext);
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
        // 只注册尚未关联到 icc 的扩展名
        if (isExtAssociatedWithIcc(dotExt))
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

std::string getIccExePath() { return {}; }
const std::vector<std::string>& getImageExts() { static std::vector<std::string> e; return e; }
const std::vector<std::string>& getVideoExts() { static std::vector<std::string> e; return e; }
const std::vector<std::string>& getMusicExts() { static std::vector<std::string> e; return e; }
const std::vector<std::string>& getAllSupportedExts() { static std::vector<std::string> e; return e; }
AssocCategory getExtCategory(const std::string&) { return AssocCategory::Image; }
std::string getExtProgId(const std::string&) { return {}; }
bool isExtAssociatedWithIcc(const std::string&) { return false; }
void registerOneExtension(const std::string&, const std::string&) {}
void unregisterOneExtension(const std::string&) {}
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
