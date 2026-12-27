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
#include "app_names.h"  // #3494: 主程序/旧名(Applications 键迁移、MuiCache 清理)
#include "file_association.h"
#include "b64_util.h"   // #3301: b64::encode 统一实现(UCL hash编码)
#include "log.h"
#include "config.h"  // g_config.autoAssociate — 「自动」总开关(#2940 插件格式门控)
#include "self_installer.h"  // isInstallerMode — 安装程序版关联放行判定

#ifdef _WIN32
#include "ucl_hash/ucl_hash_api.h"  // vendored UserChoiceLatest hash (MIT, src/ucl_hash/VENDOR.md)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>  // ShellExecuteExW (FccThumb.dll 提升 regsvr32)
#include <shlobj.h>    // SHChangeNotify
#include <aclapi.h>
#include <sddl.h>
#include <objbase.h>   // CoCreateInstance (IApplicationAssociationRegistration)
#include <string>
#include <thread>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <cstdarg>
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")

// 前向声明（COM 权威判定/设置页引导/闭环校验，定义在文件后部）
static bool queryEffectiveProgId(const std::wstring& extDotLower,
                                 std::string& outLower, bool force = false);
static void openSettingsDefaultApps(const std::wstring& extDot);
static std::vector<std::string> collectPendingExtDots(const std::vector<std::string>& exts);
static int verifyRepairAssocBatch(const std::string& exePath,
                                  const std::vector<std::string>& exts, int passes);

// ============================================================================
// 关联写入机器级串行化 — 固定名互斥对象（与 exe 目录无关，跨进程 + 同进程线程）
//
// 安装期写关联的各方：setup 后台线程(视频/音乐组默认勾选)、CLI 子进程
// (--associate_file_types / --set-auto-associate)、缩略图 UAC 提升副本
// (regsvr32 + SHChangeNotify)、首启自动补全。并发批量写 FileExts 时 Explorer
// 关联监视器会把「正在写」的项自愈回系统 AppX → 闭环读到瞬态残余 → 弹
// 「设置→默认应用」。写入方在此互斥上串行，广播撞车窗口随之消失。
// 有界等待 + 泵消息（GUI 线程不失响应）；超时降级无锁直跑（宁可短暂并发不卡死）。
// ============================================================================
static void* assocLockAcquire(DWORD timeoutMs, DWORD* waitedMs) {
    HANDLE h = CreateMutexW(nullptr, FALSE, L"Local\\FccAssocSerialize");
    if (!h) return nullptr;  // 创建失败：无锁直跑
    DWORD start = GetTickCount();
    for (;;) {
        MSG probe;
        if (!PeekMessageW(&probe, nullptr, WM_QUIT, WM_QUIT, PM_NOREMOVE)) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        DWORD waited = GetTickCount() - start;
        DWORD remain = (waited >= timeoutMs) ? 0 : (timeoutMs - waited);
        DWORD r = MsgWaitForMultipleObjects(1, &h, FALSE, remain, QS_ALLINPUT);
        if (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED) {
            if (waitedMs) *waitedMs = waited;
            return h;  // 持锁(弃锁=前持有者已退出)
        }
        if (r == WAIT_TIMEOUT) { CloseHandle(h); return nullptr; }
    }
}

static void assocLockRelease(void* p) {
    if (!p) return;
    ReleaseMutex((HANDLE)p);  // 仅持锁线程调用(成对)
    CloseHandle((HANDLE)p);
}

struct AssocBatchLock {
    void* h = nullptr;
    DWORD waitedMs = 0;   // 等锁耗时(诊断串行化是否生效)
    explicit AssocBatchLock(DWORD timeoutMs = 8000)
        : h(assocLockAcquire(timeoutMs, &waitedMs)) {}
    ~AssocBatchLock() { assocLockRelease(h); }
    AssocBatchLock(const AssocBatchLock&) = delete;
    AssocBatchLock& operator=(const AssocBatchLock&) = delete;
    bool held() const { return h != nullptr; }
};

// ============================================================================
// 非安装版禁止设置文件系统扩展名关联（风主令）— 唯一判据（UI 门控共用）
// 允许写关联的布局:
//   1) 安装程序版(fcc-setup-*.exe, isInstallerMode) — 关联由安装向导
//      "关联文件类型"选项页/静默安装承担(CLI 子进程跑在安装目录, 提取
//      阶段已先行写好 uninstall_manifest.txt, 本判据对其成立);
//   2) 已安装布局 — exe 目录含卸载器/安装清单(判据同 self_installer
//      打包收集/updater/particle_import)。
// 其余(开发树/便携裸exe)一律只读: 所有注册路径底层拦截 + UI 区块隐藏。
// ============================================================================
bool assocSetupAllowed() {
    if (selfinst::isInstallerMode())
        return true;
    wchar_t exeBuf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return false;
    std::wstring exeDir(exeBuf, n);
    size_t pos = exeDir.find_last_of(L'\\');
    if (pos == std::wstring::npos)
        return false;
    exeDir.resize(pos + 1);
    auto markerExists = [&exeDir](const wchar_t* name) {
        return GetFileAttributesW((exeDir + name).c_str()) !=
               INVALID_FILE_ATTRIBUTES;
    };
    return markerExists(L"uninstall.exe") ||
           markerExists(L"uninstall_manifest.txt");
}

// ============================================================================
// 扩展名定义（无前导点，与7-Zip一致）
// ============================================================================
static const char* kImageExts[] = {
    "jpg", "jpeg", "png", "gif", "webp", "avif", "bmp", "tga",
    "tif", "tiff", "ico", "svg", "pcx",
    "cur", "ani", "xcur", "ora", "fcc", "fbx", "glb", "gltf",
    "psd", "psb",
    // RAW 数码底片（LibRaw; 与 image_list.cpp imageExtensions / raw_codec.cpp 同步）
    "crw", "cr2", "cr3", "nef", "nrw", "arw", "srf", "sr2", "dng",
    "raf", "orf", "rw2", "raw", "pef", "ptx", "kdc", "dcr", "mrw",
    "srw", "x3f", "erf", "3fr", "fff", "iiq", "rwl", "mos"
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
    "ac3", "dts", "alac", "caf", "cue"
};
static constexpr int kNumMusicExts = sizeof(kMusicExts) / sizeof(kMusicExts[0]);

// ============================================================================
// 辅助
// ============================================================================
static std::wstring toWStr(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

// wstring → UTF-8 string (使用 WideCharToMultiByte，避免 wchar_t→char 窄化警告)
static std::string fromWStr(const std::wstring& ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(),
                                  nullptr, 0, nullptr, nullptr);
    std::string s(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(),
                        s.data(), len, nullptr, nullptr);
    return s;
}

// 系统 UI 为中文时，进程描述 / 关联程序名使用完整中文应用名「风吹吹」
static bool isZhUi() {
    return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE;
}

static std::wstring getLocalizedAppName() {
    return isZhUi() ? L"\u98ce\u5439\u5439" : L"Fan See See";
}

// Explorer「类型」列显示名：按后缀区分（不可用应用名，否则全部显示为「风吹吹」）
static std::wstring getProgIdTypeName(const std::wstring& ext) {
    std::wstring e = ext;
    for (auto& c : e) c = (wchar_t)towupper(c);
    if (isZhUi())
        return e + L" \u6587\u4ef6";  // "JPG 文件"
    return e + L" File";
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

// 仅当值不同时写入，返回是否实际修改了注册表
static bool regSetStringIfChanged(HKEY hKey, const wchar_t* name, const wchar_t* data) {
    wchar_t cur[512] = {};
    DWORD len = sizeof(cur);
    DWORD type = 0;
    LONG r = RegQueryValueExW(hKey, name, nullptr, &type,
                              reinterpret_cast<BYTE*>(cur), &len);
    if (r == ERROR_SUCCESS && type == REG_SZ && wcscmp(cur, data) == 0)
        return false;
    regSetString(hKey, name, data);
    return true;
}

// Capabilities/RegisteredApplications（对齐 GIMP/Krita 开源安装器实证：这是第三方
// 应用出现在「设置→默认应用」的正规注册链；GIMP gimp-setup.iss / Krita
// krita_shell_integration.nsh 均如此，从不伪造 hash）。幂等 IfChanged。
static bool registerFccCapabilities(const std::wstring& exePath) {
    const wchar_t* capKey = L"Software\\FanSeeSee\\Capabilities";
    HKEY hCap;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, capKey, 0, nullptr, 0,
                        KEY_READ | KEY_WRITE, nullptr, &hCap, nullptr) != ERROR_SUCCESS)
        return false;
    bool dirty = false;
    std::wstring name = getLocalizedAppName();
    dirty |= regSetStringIfChanged(hCap, L"AppName", name.c_str());
    dirty |= regSetStringIfChanged(hCap, L"ApplicationName", name.c_str());
    dirty |= regSetStringIfChanged(hCap, L"ApplicationDescription", L"FanSeeSee viewer");
    std::wstring icon = exePath + L",0";
    dirty |= regSetStringIfChanged(hCap, L"ApplicationIcon", icon.c_str());

    HKEY hFA;
    if (RegCreateKeyExW(hCap, L"FileAssociations", 0, nullptr, 0,
                        KEY_READ | KEY_WRITE, nullptr, &hFA, nullptr) == ERROR_SUCCESS) {
        for (int i = 0; i < kNumImageExts; i++)
            dirty |= regSetStringIfChanged(hFA, (L"." + toWStr(kImageExts[i])).c_str(),
                                           getProgIdForExt(toWStr(kImageExts[i])).c_str());
        for (int i = 0; i < kNumVideoExts; i++)
            dirty |= regSetStringIfChanged(hFA, (L"." + toWStr(kVideoExts[i])).c_str(),
                                           getProgIdForExt(toWStr(kVideoExts[i])).c_str());
        for (int i = 0; i < kNumMusicExts; i++)
            dirty |= regSetStringIfChanged(hFA, (L"." + toWStr(kMusicExts[i])).c_str(),
                                           getProgIdForExt(toWStr(kMusicExts[i])).c_str());
        RegCloseKey(hFA);
    }
    RegCloseKey(hCap);

    // HKCU\Software\RegisteredApplications\FanSeeSee → Software\FanSeeSee\Capabilities
    HKEY hRA;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\RegisteredApplications", 0, nullptr, 0,
                        KEY_READ | KEY_WRITE, nullptr, &hRA, nullptr) == ERROR_SUCCESS) {
        dirty |= regSetStringIfChanged(hRA, L"FanSeeSee", capKey);
        RegCloseKey(hRA);
    }
    return dirty;
}

// 写入 HKCU\Software\Classes\Applications\FanSeeSee.exe 的 FriendlyAppName（打开方式列表）
// 返回是否写入了新值
// (#3494) 主程序改名 fcc.exe→FanSeeSee.exe: Applications 键名随之迁移, 旧键
// Applications\fcc.exe(其 open\command 指向旧主程序路径=现命令行代理)整体删除,
// 覆盖安装后不留"打开方式"死条目。
static bool registerFccFriendlyAppName(const std::wstring& exePath) {
    {
        const std::wstring legacyAppKey =
            std::wstring(L"Software\\Classes\\Applications\\") + appname::kLegacyMainExeW;
        HKEY hLegacy;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, legacyAppKey.c_str(),
                          0, KEY_READ | KEY_WRITE, &hLegacy) == ERROR_SUCCESS) {
            LSTATUS rc = RegDeleteTreeW(hLegacy, nullptr);
            RegCloseKey(hLegacy);
            if (rc == ERROR_SUCCESS)
                rc = RegDeleteKeyExW(HKEY_CURRENT_USER, legacyAppKey.c_str(), 0, 0);
            if (rc == ERROR_SUCCESS) LOGI("[关联] 已删除旧版 Applications\\fcc.exe 键(改名迁移)\n");
        }
    }
    const std::wstring appKeyW = std::wstring(L"Software\\Classes\\Applications\\") + appname::kMainExeW;
    const wchar_t* appKey = appKeyW.c_str();
    HKEY hKey;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, appKey, 0, nullptr, 0,
                        KEY_READ | KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS)
        return false;
    std::wstring name = getLocalizedAppName();
    bool dirty = regSetStringIfChanged(hKey, L"FriendlyAppName", name.c_str());
    RegCloseKey(hKey);

    // 同步 open\command，避免残留指向旧路径
    if (!exePath.empty()) {
        HKEY hCmd;
        if (RegCreateKeyExW(HKEY_CURRENT_USER,
                            (appKeyW + L"\\shell\\open\\command").c_str(),
                            0, nullptr, 0, KEY_READ | KEY_WRITE, nullptr, &hCmd, nullptr) == ERROR_SUCCESS) {
            std::wstring cmd = L"\"" + exePath + L"\" \"%1\"";
            dirty |= regSetStringIfChanged(hCmd, nullptr, cmd.c_str());
            RegCloseKey(hCmd);
        }
    }

    // Capabilities+RegisteredApplications 与 FriendlyAppName 同为「应用注册链」，
    // 一起保证（GIMP/Krita 安装器实证做法）→ 设置页可见可点选。
    dirty |= registerFccCapabilities(exePath);
    return dirty;
}

// 更新已存在的 fcc.* ProgID 默认显示名（不改动 UserChoice / 命令）
static bool updateProgIdDisplayName(const std::wstring& ext, const std::wstring& title) {
    std::wstring progIdPath = L"Software\\Classes\\" + getProgIdForExt(ext);
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, progIdPath.c_str(), 0,
                      KEY_QUERY_VALUE | KEY_SET_VALUE, &hKey) != ERROR_SUCCESS)
        return false;
    bool dirty = regSetStringIfChanged(hKey, nullptr, title.c_str());
    RegCloseKey(hKey);
    return dirty;
}

// 清理 MuiCache 中旧英文应用名残留（中文系统上 Task Manager / 打开方式会缓存 FileDescription）
// 返回是否删除了任何值
static bool cleanupLegacyFriendlyAppNameMuiCache() {
    const wchar_t* muiPath =
        L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\Shell\\MuiCache";
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, muiPath, 0,
                      KEY_READ | KEY_SET_VALUE, &hKey) != ERROR_SUCCESS)
        return false;

    // 先收集再删除，避免枚举中途改键
    std::vector<std::wstring> toDelete;
    DWORD index = 0;
    wchar_t valueName[512];
    BYTE valueData[512];
    for (;;) {
        DWORD nameLen = 512;
        DWORD dataLen = sizeof(valueData);
        DWORD type = 0;
        LONG r = RegEnumValueW(hKey, index, valueName, &nameLen, nullptr,
                               &type, valueData, &dataLen);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r != ERROR_SUCCESS) { index++; continue; }
        index++;

        // 处理 FriendlyAppName 缓存项: 主程序当前名 FanSeeSee.exe 的废弃值,
        // 以及旧名 fcc.exe(#3494 改名前)的全部值(映像已不是主程序, 一律清除)
        const wchar_t* suffix = L".FriendlyAppName";
        size_t nlen = wcslen(valueName);
        size_t slen = wcslen(suffix);
        if (nlen < slen || _wcsicmp(valueName + (nlen - slen), suffix) != 0)
            continue;
        const wchar_t* mainExe = appname::kMainExeW;      // "FanSeeSee.exe"
        size_t mlen = wcslen(mainExe);
        bool legacyName = (nlen >= slen + 7 &&
                           _wcsnicmp(valueName + (nlen - slen - 7), L"fcc.exe", 7) == 0);
        bool currentName = (nlen >= slen + mlen &&
                            _wcsnicmp(valueName + (nlen - slen - mlen), mainExe, mlen) == 0);
        if (!legacyName && !currentName) continue;
        if (type != REG_SZ) continue;

        const wchar_t* val = reinterpret_cast<const wchar_t*>(valueData);
        // 旧映像名条目整体废弃; 当前名的条目仅清理已废弃的英文名
        bool obsolete = legacyName;
        if (!obsolete) obsolete = (_wcsicmp(val, L"Fan See See - Image Viewer") == 0);
        // 中文 UI 上英文 "Fan See See" 也是残余
        if (!obsolete && isZhUi() && _wcsicmp(val, L"Fan See See") == 0)
            obsolete = true;
        if (obsolete)
            toDelete.push_back(valueName);
    }

    for (const auto& name : toDelete)
        RegDeleteValueW(hKey, name.c_str());
    RegCloseKey(hKey);

    if (!toDelete.empty())
        LOGI("[关联] 清理了 %d 条 MuiCache FriendlyAppName 残留\n", (int)toDelete.size());
    return !toDelete.empty();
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
// UserChoiceLatest (Win11 24H2+ 权威默认程序来源, AppDefaultHashRotation)
//   FileExts\.{ext}\UserChoiceLatest            : Hash (系统密钥产物, 不可伪造)
//   FileExts\.{ext}\UserChoiceLatest\ProgId     : ProgId (子键)
// ACL 保护与旧 UserChoice 相同 → 复用 take-ownership + DACL 解锁流程。
// ============================================================================

// 读取 UserChoiceLatest\ProgId 子键的 ProgId（空串=无或读取失败）
static std::wstring readUserChoiceLatestProgId(const std::wstring& ext) {
    std::wstring path =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\." + ext +
        L"\\UserChoiceLatest\\ProgId";
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        wchar_t val[256] = {};
        DWORD len = sizeof(val);
        std::wstring result;
        if (RegQueryValueExW(hKey, L"ProgId", nullptr, nullptr,
                             reinterpret_cast<BYTE*>(val), &len) == ERROR_SUCCESS)
            result = val;
        RegCloseKey(hKey);
        return result;
    }
    return L"";
}

// 删除 UserChoiceLatest（含 ProgId 子键）; 复用 deleteUserChoice 的 ACL 解锁流程
static void deleteUserChoiceLatest(const std::wstring& ext) {
    std::wstring parentPath =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\." + ext;
    std::wstring uclPath = parentPath + L"\\UserChoiceLatest";

    // 当前用户 SID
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

    auto unlock = [&](const wchar_t* path, DWORD access) {
        HKEY hKey;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, access, &hKey) != ERROR_SUCCESS)
            return;
        SECURITY_DESCRIPTOR sd;
        InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
        EXPLICIT_ACCESS_W ea;
        memset(&ea, 0, sizeof(ea));
        ea.grfAccessPermissions = KEY_ALL_ACCESS;
        ea.grfAccessMode = SET_ACCESS;
        ea.grfInheritance = NO_INHERITANCE;
        ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
        ea.Trustee.ptstrName = (LPWSTR)userSid;
        PACL dacl = nullptr;
        if (SetEntriesInAclW(1, &ea, nullptr, &dacl) == ERROR_SUCCESS) {
            SetSecurityDescriptorDacl(&sd, TRUE, dacl, FALSE);
            // owner=当前用户: 本键创建者即用户, 一般直接成功; 失败不阻断(DACL已够)
            SetSecurityDescriptorOwner(&sd, userSid, FALSE);
            SetSecurityDescriptorControl(&sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED);
            RegSetKeySecurity(hKey,
                              DACL_SECURITY_INFORMATION | OWNER_SECURITY_INFORMATION, &sd);
            LocalFree(dacl);
        }
        RegCloseKey(hKey);
    };

    // 子键 ProgId + 本体都解锁（DELETE 权限最终靠 DACL；handle 需同时带
    // WRITE_DAC|WRITE_OWNER 才能 SetSecurityDescriptorDacl+Owner 一次搞定）
    unlock((uclPath + L"\\ProgId").c_str(), WRITE_DAC | WRITE_OWNER | READ_CONTROL | DELETE);
    unlock(uclPath.c_str(), WRITE_DAC | WRITE_OWNER | READ_CONTROL | DELETE);

    HKEY hParent;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, parentPath.c_str(), 0,
                      DELETE | KEY_READ, &hParent) == ERROR_SUCCESS) {
        RegDeleteKeyExW(hParent, L"UserChoiceLatest\\ProgId", KEY_WOW64_64KEY, 0);
        RegDeleteKeyExW(hParent, L"UserChoiceLatest", KEY_WOW64_64KEY, 0);
        RegCloseKey(hParent);
    }
    free(userSid);
}

// ============================================================================
// Windows UserChoice Hash 计算（逆向自 SetUserFTA.exe / windows.storage.dll）
//
// Windows 10/11 的 UserChoice 包含 Hash 字段，Hash 由 Windows 内部算法生成。
// 以下实现直接内联了该算法，无需依赖外部 SetUserFTA.exe。
//
// 算法流程：
//   1. 构建 hash input: (ext + sid + progid + timestamp + magic).lower()
//   2. 转为 UTF-16LE + null terminator
//   3. MD5 hash
//   4. 两个自定义 hash 函数 (A, B)，以 MD5 前 8 字节为种子
//   5. XOR 两个结果，Base64 编码
// ============================================================================

// --- Compact MD5 ---
struct MD5Ctx { uint32_t a,b,c,d; uint64_t len; uint8_t buf[64]; int blen; };
static const uint32_t md5K[64] = {
0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
};
static const int md5S[64] = {
7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
};
#define MD5_ROL(x,n) (((x)<<(n))|((x)>>(32-(n))))

static void md5Block(MD5Ctx*m, const uint8_t*p){
    uint32_t M[16], a=m->a,b=m->b,c=m->c,d=m->d;
    for(int i=0;i<16;i++) M[i]=(uint32_t)p[i*4]|((uint32_t)p[i*4+1]<<8)|((uint32_t)p[i*4+2]<<16)|((uint32_t)p[i*4+3]<<24);
    for(int i=0;i<64;i++){
        uint32_t f; int g;
        if(i<16){f=(b&c)|(~b&d);g=i;}
        else if(i<32){f=(d&b)|(~d&c);g=(5*i+1)%16;}
        else if(i<48){f=b^c^d;g=(3*i+5)%16;}
        else{f=c^(b|~d);g=(7*i)%16;}
        f=f+a+md5K[i]+M[g];a=d;d=c;c=b;b=b+MD5_ROL(f,md5S[i]);
    }
    m->a+=a;m->b+=b;m->c+=c;m->d+=d;
}

static void md5Hash(const uint8_t*data, int len, uint8_t out[16]){
    MD5Ctx m={0x67452301,0xefcdab89,0x98badcfe,0x10325476,0,{},0};
    m.len=len;
    while(len>=64){md5Block(&m,data);data+=64;len-=64;}
    memcpy(m.buf,data,len);
    m.blen=len;
    m.buf[m.blen++]=0x80;
    if(m.blen>56){memset(m.buf+m.blen,0,64-m.blen);md5Block(&m,m.buf);m.blen=0;}
    memset(m.buf+m.blen,0,56-m.blen);
    uint64_t bits=(uint64_t)m.len*8;
    memcpy(m.buf+56,&bits,8);
    md5Block(&m,m.buf);
    memcpy(out,&m.a,16);
}

// --- Hash function A (0x401fc0 in SetUserFTA.exe) ---
static void hashFuncA(const uint32_t* data, int count, const uint32_t* md5, uint32_t* out) {
    if (count <= 1 || (count & 1)) { out[0]=out[1]=0; return; }
    uint32_t seed1 = (md5[0] | 1) + 0x69fb0000;
    uint32_t seed2 = (md5[1] | 1) + 0x13db0000;
    int iterations = ((count - 2) >> 1) + 1;
    uint32_t esi = 0, eax = 0;
    for (int i = 0; i < iterations; i++) {
        eax += data[i * 2];
        uint32_t edx = (eax >> 16) * 0x10fa9605;
        eax = eax * seed1; eax -= edx;
        edx = eax >> 16; eax = eax * 0x79f8a395;
        edx = edx * 0x689b6b9f; edx += eax;
        eax = edx * 0xea970001; edx = (edx >> 16) * 0x3c101569; eax -= edx;
        esi += eax;
        eax += data[i * 2 + 1];
        edx = (eax >> 16) * 0x3ce8ec25; eax = eax * seed2; eax -= edx;
        edx = eax * 0x59c3af2d; eax = (eax >> 16) * 0x2232e0f1; edx -= eax;
        eax = (edx >> 16) * 0x35bd1ec9; edx = edx * 0x1ec90001; eax += edx;
        esi += eax;
    }
    out[0] = eax; out[1] = esi;
}

// --- Hash function B (0x402140 in SetUserFTA.exe) ---
static void hashFuncB(const uint32_t* data, int count, const uint32_t* md5, uint32_t* out) {
    if (count <= 1 || (count & 1)) { out[0]=out[1]=0; return; }
    uint32_t s1 = md5[0] | 1, s2 = md5[1] | 1;
    uint32_t s1p = s1 * 0xb1110000, s2p = s2 * 0x16f50000;
    int iterations = ((count - 2) >> 1) + 1;
    uint32_t regEdx = 0, regEbp = 0;
    for (int i = 0; i < iterations; i++) {
        regEdx += data[i * 2];
        uint32_t eax = s1p * regEdx;
        uint32_t t = (regEdx * s1) >> 16; t *= 0x30674eef; eax -= t;
        t = eax >> 16; uint32_t esi = t * 0x78f7a461;
        eax = eax * 0x5b9f0000; t = t * 0xe9b30000;
        eax -= esi; eax >>= 16; eax *= 0x12ceb96d; eax += t;
        regEdx = data[i * 2 + 1];
        esi = eax >> 16; eax = eax * 0x1d830000;
        esi = esi * 0x257e1d83; esi += eax;
        regEdx += esi;
        eax = s2p * regEdx; t = (regEdx * s2) >> 16; t *= 0x5d8be90b; eax -= t;
        uint32_t edi = eax >> 16; t = edi * 0x2c7c6901;
        eax = eax * 0x96ff0000; edi = edi * 0x5c890000; eax -= t;
        eax >>= 16; t = eax * 0xf2310000; eax = eax * 0x7c932b89; eax -= edi;
        regEbp += esi; eax >>= 16; eax *= 0x405b6097; t -= eax; regEbp += t;
        regEdx = t;
    }
    out[0] = regEdx; out[1] = regEbp;
}

// --- Base64 encode → src/b64_util.h 统一实现(#3301, 输出8字节UCL hash=12字符) ---

// --- 获取当前用户 SID 字符串 ---
static std::string getUserSidString() {
    std::string result;
    HANDLE hToken = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) {
        DWORD len = 0;
        GetTokenInformation(hToken, TokenUser, nullptr, 0, &len);
        if (len > 0) {
            std::vector<uint8_t> buf(len);
            if (GetTokenInformation(hToken, TokenUser, buf.data(), len, &len)) {
                TOKEN_USER* tu = (TOKEN_USER*)buf.data();
                LPWSTR sidStr = nullptr;
                if (ConvertSidToStringSidW(tu->User.Sid, &sidStr)) {
                    // Convert wide SID to narrow string
                    int narrowLen = WideCharToMultiByte(CP_UTF8, 0, sidStr, -1, nullptr, 0, nullptr, nullptr);
                    result.resize(narrowLen - 1);
                    WideCharToMultiByte(CP_UTF8, 0, sidStr, -1, result.data(), narrowLen, nullptr, nullptr);
                    LocalFree(sidStr);
                }
            }
        }
        CloseHandle(hToken);
    }
    return result;
}

// --- 获取 UserChoice 注册表键的时间戳（归一化：清零秒和毫秒） ---
static std::string getUserChoiceTimestamp(HKEY hKey) {
    FILETIME ftLastWrite;
    if (RegQueryInfoKeyW(hKey, nullptr, nullptr, nullptr, nullptr, nullptr,
                         nullptr, nullptr, nullptr, nullptr, nullptr, &ftLastWrite) != ERROR_SUCCESS)
        return "";

    SYSTEMTIME st;
    FileTimeToSystemTime(&ftLastWrite, &st);
    st.wSecond = 0;
    st.wMilliseconds = 0;
    FILETIME ftNorm;
    SystemTimeToFileTime(&st, &ftNorm);

    char ts[32];
    snprintf(ts, sizeof(ts), "%08x%08x",
             (unsigned)ftNorm.dwHighDateTime, (unsigned)ftNorm.dwLowDateTime);
    return std::string(ts);
}

// --- 计算 UserChoice Hash ---
static std::string computeUserChoiceHash(const std::string& ext,
                                          const std::string& sid,
                                          const std::string& progid,
                                          const std::string& timestamp) {
    const char* magic = "user choice set via windows user experience {d18b6dd5-6124-4341-9318-804003bafa0b}";

    // Build hash input: ext + sid + progid + timestamp + magic (lowercased)
    std::string input = ext + sid + progid + timestamp + magic;
    for (char& c : input) c = (char)tolower((unsigned char)c);

    // Convert to UTF-16LE + null terminator
    int wlen = (int)input.size();
    std::vector<uint8_t> wide((wlen + 1) * 2);
    for (int i = 0; i <= wlen; i++) {
        wide[i * 2] = (uint8_t)input[i];
        wide[i * 2 + 1] = 0;
    }
    int wideBytes = (wlen + 1) * 2;

    // MD5
    uint8_t md5Out[16];
    md5Hash(wide.data(), wideBytes, md5Out);
    uint32_t md5Dwords[4];
    memcpy(md5Dwords, md5Out, 16);

    // DWORD count (round down to even)
    int numDwords = wideBytes / 4;
    int count = numDwords;
    if (count & 1) count--;

    // Hash functions
    uint32_t outA[2], outB[2];
    hashFuncA((uint32_t*)wide.data(), count, md5Dwords, outA);
    hashFuncB((uint32_t*)wide.data(), count, md5Dwords, outB);

    // XOR
    uint32_t xorLo = outA[0] ^ outB[0];
    uint32_t xorHi = outA[1] ^ outB[1];

    // Base64: 8字节 → 12字符标准编码(#3301 → b64_util)
    uint8_t xorBytes[8];
    memcpy(xorBytes, &xorLo, 4);
    memcpy(xorBytes + 4, &xorHi, 4);
    return b64::encode(xorBytes, sizeof(xorBytes));
}

// --- 写入 UserChoiceLatest（Win11 24H2+ 权威默认程序来源）---
// 算法=vendored src/ucl_hash（种子/表=Windows全局常量，跨机实证通用）。
// 属已有直写链路(setUserChoiceWithHash)在 Win11 新权威位置的修复延伸(消息#6)。
// 顺序铁律（本机e2e实测）：先写 ProgId 子键值 → 读 ProgId 子键 LastWrite →
// SYSTEMTIME 往返 → canonical(整体lower) → hash → 最后回填父键 Hash。
// hash 绑定 ProgId 子键时间戳（写 Hash 只动父键时间戳），顺序反了 hash 即失效。
// 失败静默=维持旧行为（权威判定≠fcc → 调用方弹设置页引导兜底）。
// ACL: UCL 键若存在但无写权限, take-ownership+DACL 解锁后重试(同 deleteUserChoiceLatest)。
static void uclUnlockKey(const wchar_t* subkey) {
    PSID userSid = nullptr;
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken))
        return;
    DWORD len = 0;
    GetTokenInformation(hToken, TokenUser, nullptr, 0, &len);
    BYTE* buf = (len > 0) ? (BYTE*)malloc(len) : nullptr;
    if (buf && GetTokenInformation(hToken, TokenUser, buf, len, &len))
        userSid = ((TOKEN_USER*)buf)->User.Sid;
    HKEY hKey;
    if (userSid && RegOpenKeyExW(HKEY_CURRENT_USER, subkey, 0,
                                 WRITE_DAC | WRITE_OWNER | READ_CONTROL, &hKey) == ERROR_SUCCESS) {
        SECURITY_DESCRIPTOR sd;
        InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
        EXPLICIT_ACCESS_W ea;
        memset(&ea, 0, sizeof(ea));
        ea.grfAccessPermissions = KEY_ALL_ACCESS;
        ea.grfAccessMode = SET_ACCESS;
        ea.grfInheritance = NO_INHERITANCE;
        ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
        ea.Trustee.ptstrName = (LPWSTR)userSid;
        PACL dacl = nullptr;
        if (SetEntriesInAclW(1, &ea, nullptr, &dacl) == ERROR_SUCCESS) {
            SetSecurityDescriptorDacl(&sd, TRUE, dacl, FALSE);
            SetSecurityDescriptorOwner(&sd, userSid, FALSE);
            RegSetKeySecurity(hKey, DACL_SECURITY_INFORMATION | OWNER_SECURITY_INFORMATION, &sd);
            LocalFree(dacl);
        }
        RegCloseKey(hKey);
    }
    free(buf);
    CloseHandle(hToken);
}

static void writeUserChoiceLatest(const std::wstring& ext, const std::wstring& progId) {
    std::string mid, sid;
    if (!uclhash::GetMachineIdTrimmed(mid) || !uclhash::GetSidString(sid)) {
        LOGD("[关联] UCL 跳过(缺机器上下文): %S\n", ext.c_str());
        return;
    }
    std::wstring base = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\." + ext;
    std::wstring uclPath = base + L"\\UserChoiceLatest";
    std::wstring pidPath = uclPath + L"\\ProgId";
    HKEY hUcl, hPid;
    LONG r1 = RegCreateKeyExW(HKEY_CURRENT_USER, uclPath.c_str(), 0, nullptr, 0,
                              KEY_READ | KEY_WRITE, nullptr, &hUcl, nullptr);
    if (r1 != ERROR_SUCCESS) {  // ACL 受限 → take-ownership+DACL 解锁后重试
        uclUnlockKey(uclPath.c_str());
        r1 = RegCreateKeyExW(HKEY_CURRENT_USER, uclPath.c_str(), 0, nullptr, 0,
                             KEY_READ | KEY_WRITE, nullptr, &hUcl, nullptr);
    }
    if (r1 != ERROR_SUCCESS) {
        // (#3454) 密封键保护(同 setUserChoiceWithHash): 风主令接受现状不强行更改。
        LOGW("[关联] UCL 打开失败(疑被系统密封保护): %S\n", ext.c_str());
        return;
    }
    LONG r2 = RegCreateKeyExW(HKEY_CURRENT_USER, pidPath.c_str(), 0,
                              nullptr, 0, KEY_READ | KEY_WRITE, nullptr, &hPid, nullptr);
    if (r2 != ERROR_SUCCESS) {
        uclUnlockKey(pidPath.c_str());
        r2 = RegCreateKeyExW(HKEY_CURRENT_USER, pidPath.c_str(), 0,
                             nullptr, 0, KEY_READ | KEY_WRITE, nullptr, &hPid, nullptr);
    }
    if (r2 != ERROR_SUCCESS) {
        RegCloseKey(hUcl);
        return;
    }

    // 1) 先写 ProgId 子键的值（更新其时间戳 = hash 绑定的基线）
    RegSetValueExW(hPid, L"ProgId", 0, REG_SZ,
                   reinterpret_cast<const BYTE*>(progId.c_str()),
                   (DWORD)((progId.size() + 1) * sizeof(wchar_t)));

    // 2) 读 ProgId 子键 LastWrite → SYSTEMTIME 往返（对齐上游 FormatTimestampHexFromFileTime）
    FILETIME ft;
    if (RegQueryInfoKeyW(hPid, nullptr, nullptr, nullptr, nullptr, nullptr,
                         nullptr, nullptr, nullptr, nullptr, nullptr, &ft) != ERROR_SUCCESS) {
        RegCloseKey(hPid);
        RegCloseKey(hUcl);
        return;
    }
    SYSTEMTIME st;
    FILETIME ft2;
    FileTimeToSystemTime(&ft, &st);
    SystemTimeToFileTime(&st, &ft2);
    char ts[32];
    snprintf(ts, sizeof(ts), "%08x%08x", (unsigned)ft2.dwHighDateTime, (unsigned)ft2.dwLowDateTime);

    // 3) canonical → hash（全部 ASCII 入参，小写）
    std::string extL = "." + fromWStr(ext);
    for (auto& c : extL) c = (char)tolower((unsigned char)c);
    std::string pgL = fromWStr(progId);
    for (auto& c : pgL) c = (char)tolower((unsigned char)c);
    std::string hash = uclhash::ComputeHash(
        uclhash::BuildCanonical(mid, extL, ts, pgL, sid));
    if (hash.empty()) {
        LOGW("[关联] UCL hash 计算失败: %S\n", ext.c_str());
        RegCloseKey(hPid);
        RegCloseKey(hUcl);
        return;
    }

    // 4) 最后回填父键 Hash
    std::wstring hashW(hash.begin(), hash.end());
    RegSetValueExW(hUcl, L"Hash", 0, REG_SZ,
                   reinterpret_cast<const BYTE*>(hashW.c_str()),
                   (DWORD)((hashW.size() + 1) * sizeof(wchar_t)));

    RegCloseKey(hPid);
    RegCloseKey(hUcl);
    LOGI("[关联] UCL 已写: %S → %S hash=%s\n", ext.c_str(), progId.c_str(), hash.c_str());
}

// --- 设置 UserChoice（内联 Hash 计算，无需外部工具） ---
static void setUserChoiceWithHash(const std::wstring& ext, const std::wstring& progId) {
    std::wstring ucPath = getUserChoicePath(ext);

    // 1. 删除已存在的 UserChoice（Windows ACL 保护，需要 take ownership）
    deleteUserChoice(ext);

    // 2. 创建新的 UserChoice 键
    HKEY hKey;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, ucPath.c_str(), 0, nullptr, 0,
                        KEY_READ | KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        // (#3454) 密封键: Windows/Edge 创建的 UserChoice 带 DENY SET_VALUE ACE, 键上
        // 一切写操作(值/DACL替换/删除/覆盖重建)冻结(xin .pdf 实测)。风主令: 系统保护
        // 导致的无法更改不得用现有手段以外强行更改 → 接受保护现状, 不改名逃生。
        // 无广播后果由「仅真变化才广播」守卫兜底(闪烁根修)。
        LOGW("[关联] 无法创建 UserChoice 键(疑被系统密封保护): %S\n", ucPath.c_str());
        return;
    }

    // 3. 先写 ProgId —— 「有 Hash 无 ProgId」会被系统判为损坏并自愈回 AppX 默认，
    //    故 ProgId 必须先在位（与 UserChoiceLatest 同一顺序铁律）
    RegSetValueExW(hKey, L"ProgId", 0, REG_SZ,
                   reinterpret_cast<const BYTE*>(progId.c_str()),
                   (DWORD)((progId.size() + 1) * sizeof(wchar_t)));

    // 4. 取键时间戳（归一化：清零秒和毫秒）作为 hash 绑定基线
    std::string timestamp = getUserChoiceTimestamp(hKey);
    if (timestamp.empty()) {
        LOGW("[关联] 无法获取 UserChoice 时间戳\n");
        RegCloseKey(hKey);
        return;
    }

    // 5. 获取 SID
    std::string sid = getUserSidString();
    if (sid.empty()) {
        LOGW("[关联] 无法获取用户 SID\n");
        RegCloseKey(hKey);
        return;
    }

    // 6. 将 ext 和 progId 转为窄字符串（ASCII 安全转换）
    std::string extStr = "." + fromWStr(ext);
    std::string progIdStr = fromWStr(progId);

    // 7. 计算 Hash
    std::string hash = computeUserChoiceHash(extStr, sid, progIdStr, timestamp);

    // 8. 最后回填 Hash（本键再动一次时间戳；归一化后与基线同分钟 → hash 仍有效）
    std::wstring hashW(hash.begin(), hash.end());
    RegSetValueExW(hKey, L"Hash", 0, REG_SZ,
                   reinterpret_cast<const BYTE*>(hashW.c_str()),
                   (DWORD)((hashW.size() + 1) * sizeof(wchar_t)));

    RegCloseKey(hKey);
    LOGI("[关联] UserChoice Hash 已计算并设置: %s\n", hash.c_str());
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
    // `.ext` 只清默认值（不整树删除）：shellex 等子键必须存活（缩略图扩展 FccThumb
    // 挂在 .glb\shellex 上，整树删除会连带抹掉）
    std::wstring extPath = L"Software\\Classes\\." + ext;
    HKEY hExt;
    if (RegOpenKeyExW(root, extPath.c_str(), 0, KEY_SET_VALUE, &hExt) == ERROR_SUCCESS) {
        RegDeleteValueW(hExt, nullptr);
        RegCloseKey(hExt);
    }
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

    // Win11 24H2+ 权威来源 UserChoiceLatest: 若指向 fcc, 删除让 Windows 回退系统默认
    // (hash 不可伪造 → fcc 的 UCLatest 条目只可能是用户在设置UI亲自选的, 删除安全)
    if (_wcsicmp(readUserChoiceLatestProgId(ext).c_str(), progId.c_str()) == 0) {
        deleteUserChoiceLatest(ext);
    }

    // 从"打开方式"列表中移除
    removeFromOpenWithProgids(ext, progId);
}

// FccThumb.dll 缩略图 provider 的 COM 类与双契约键（IThumbnailProvider + IExtractImage）
static const wchar_t* kThumbExtClsid =
    L"{4E8A2C71-6B3F-4D9E-9A45-2F7C81D0E5B3}";
static const wchar_t* kThumbProviderKey =
    L"{BB2E617C-0920-11d1-9A0B-00C04FC2D6C1}";  // IExtractImage 契约键(收完整路径)
static const wchar_t* kThumbContractKeys[] = {
    L"{E357FCCD-A995-4576-B01F-234630154E96}",  // IThumbnailProvider(Vista+ 缩略图主路径)
    L"{BB2E617C-0920-11d1-9A0B-00C04FC2D6C1}",  // IExtractImage
};

// (#4024) ProgID 级缩略图 handler：Explorer 解析缩略图 provider 时 ProgID\ShellEx 优先于
// .ext\shellex。fcc 把 .jpg 默认 ProgID 改成 fcc.jpg 却不建此键 → Explorer 按 OpenWithProgids
// 回落 jpegfile 的微软 PhotoThumbnailProvider → WIC 直解原始像素，应用侧 FB 写出的带特效
// 缩略图永不生效（thumbcache 实测与原图 aHash 距离 0）。HKCU 无需 UAC，Explorer 读 HKCR
// 合并视图即命中。幂等：已存在且值正确则不重写。
static void ensureProgIdThumbShellEx(HKEY root, const std::wstring& progIdName) {
    if (progIdName.empty()) return;
    std::wstring shexPath = L"Software\\Classes\\" + progIdName + L"\\ShellEx";
    for (const wchar_t* contract : kThumbContractKeys) {
        std::wstring keyPath = shexPath + L"\\" + contract;
        HKEY hC = nullptr;
        wchar_t cur[96] = {};
        DWORD cb = sizeof(cur);
        if (RegOpenKeyExW(root, keyPath.c_str(), 0, KEY_QUERY_VALUE, &hC) == ERROR_SUCCESS) {
            LONG r = RegQueryValueExW(hC, nullptr, nullptr, nullptr, (LPBYTE)cur, &cb);
            RegCloseKey(hC);
            if (r == ERROR_SUCCESS && _wcsicmp(cur, kThumbExtClsid) == 0) continue;
        }
        if (RegCreateKeyExW(root, keyPath.c_str(), 0, nullptr, 0,
                            KEY_WRITE, nullptr, &hC, nullptr) == ERROR_SUCCESS) {
            regSetString(hC, nullptr, kThumbExtClsid);
            RegCloseKey(hC);
        }
    }
}

// ProgID 键树写入：默认值=类型显示名 + DefaultIcon + shell\open\command + ShellEx 缩略图双契约键
static LONG writeProgIdTree(HKEY root, const std::wstring& progIdName,
                            const std::wstring& programTitle,
                            const std::wstring& programOpenCommand,
                            const std::wstring& iconPath, int iconIndex) {
    std::wstring progIdPath = L"Software\\Classes\\" + progIdName;
    HKEY hProgId;
    LONG r = RegCreateKeyExW(root, progIdPath.c_str(), 0, nullptr, 0,
                             KEY_WRITE, nullptr, &hProgId, nullptr);
    if (r != ERROR_SUCCESS) return r;

    regSetString(hProgId, nullptr, programTitle.c_str());

    // DefaultIcon
    {
        HKEY hIcon;
        if (RegCreateKeyExW(hProgId, L"DefaultIcon", 0, nullptr, 0,
                            KEY_WRITE, nullptr, &hIcon, nullptr) == ERROR_SUCCESS) {
            std::wstring iconStr = iconPath + L"," + std::to_wstring(iconIndex);
            regSetString(hIcon, nullptr, iconStr.c_str());
            RegCloseKey(hIcon);
        }
    }

    // shell\open\command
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

    // (#4024) ProgID 级缩略图 handler 双契约键（幂等）
    ensureProgIdThumbShellEx(root, progIdName);

    RegCloseKey(hProgId);
    return ERROR_SUCCESS;
}

// ProgID shell\open\command 是否已指向目标 exe（升级安装/换目录后旧路径必须重写，
// 「已生效即跳过」不得因此漏掉路径修正）
static bool progIdCommandCurrent(const std::wstring& ext, const std::wstring& desiredCmd) {
    std::wstring path = L"Software\\Classes\\" + getProgIdForExt(ext) + L"\\shell\\open\\command";
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_READ, &hKey) != ERROR_SUCCESS)
        return false;
    wchar_t cur[1024] = {};
    DWORD len = sizeof(cur), type = 0;
    bool ok = false;
    if (RegQueryValueExW(hKey, nullptr, nullptr, &type,
                         reinterpret_cast<BYTE*>(cur), &len) == ERROR_SUCCESS &&
        type == REG_SZ)
        ok = (_wcsicmp(cur, desiredCmd.c_str()) == 0);
    RegCloseKey(hKey);
    return ok;
}

// ============================================================================
// AddShellExtensionInfo — 对应 7-Zip 同名函数
// HKCU 写入（HKLM 需管理员权限才能删除 → 不写，与 7-Zip/用户可控原则一致）
// ★ 写入顺序（竞态铁律）：ProgID 键树先建妥 → `.ext` 默认值指过去 →
//   UserChoice/UserChoiceLatest 各自 ProgId 先、Hash 最后。批量写入期 Explorer
//   关联监视器会并发读这些键，读到「ProgID 缺失」或「有 Hash 无 ProgId」等非法
//   中间态即把该项默认自愈回系统 AppX → 弹设置页根因(见 verifyRepairAssocBatch)。
// ============================================================================
static LONG addShellExtensionInfoHKEY(HKEY root,
                                       const std::wstring& ext,
                                       const std::wstring& programTitle,
                                       const std::wstring& programOpenCommand,
                                       const std::wstring& iconPath,
                                       int iconIndex) {
    std::wstring progIdName = getProgIdForExt(ext);

    // 旧版 icc.<ext> ProgID 残留清理（独立键，不影响新 ProgID 存活窗口）
    RegDeleteTreeW(root, (L"Software\\Classes\\icc." + ext).c_str());

    // 1. ProgID 键树（先建：此后任何时刻 `.ext` 指向它都存在）
    LONG r = writeProgIdTree(root, progIdName, programTitle,
                             programOpenCommand, iconPath, iconIndex);
    if (r != ERROR_SUCCESS) return r;

    // 2. `.ext` 默认值 = ProgID（值级覆盖，保留 shellex 等既有子键）
    {
        std::wstring extPath = L"Software\\Classes\\." + ext;
        HKEY hExt;
        r = RegCreateKeyExW(root, extPath.c_str(), 0, nullptr, 0,
                            KEY_WRITE, nullptr, &hExt, nullptr);
        if (r != ERROR_SUCCESS) return r;
        regSetString(hExt, nullptr, progIdName.c_str());
        RegCloseKey(hExt);
    }

    return ERROR_SUCCESS;
}

void addShellExtensionInfo(const std::wstring& ext,
                           const std::wstring& programTitle,
                           const std::wstring& programOpenCommand,
                           const std::wstring& iconPath,
                           int iconIndex) {
    // 只写 HKCU（不写 HKLM）：HKLM 需要管理员权限才能删除，
    // 写入后会导致普通用户无法取消关联。HKCU 是用户可控的标准做法。
    addShellExtensionInfoHKEY(HKEY_CURRENT_USER, ext, programTitle,
                              programOpenCommand, iconPath, iconIndex);

    std::wstring progId = getProgIdForExt(ext);

    // ★ 内联计算并设置 UserChoice Hash（逆向自 windows.storage.dll）
    // Windows 10/11 的 UserChoice Hash 由内部算法生成
    // 我们已从 SetUserFTA.exe 逆向出完整算法，直接内联实现
    setUserChoiceWithHash(ext, progId);

    // ★ Win11 24H2+ 权威位置 UserChoiceLatest：同一直写链路在新系统的延伸
    // （vendored MIT 算法跨机实证通用；e2e 实测 hash 被系统接受 → 勾选即全自动生效）
    writeUserChoiceLatest(ext, progId);

    // 添加到"打开方式"列表
    addToOpenWithProgids(ext, progId);

    LOGD("[关联] %S → %S (UserChoice Hash inline)\n", ext.c_str(), progId.c_str());
}

// ============================================================================
// Windows 权威有效默认程序判定 — COM IApplicationAssociationRegistration
// Win11 24H2+ 生效默认 = UserChoiceLatest(系统密钥 hash, 第三方无法伪造) 优先,
// 其后旧 UserChoice(校验) → HKCU/HKLM Classes 回退; 只有
// QueryCurrentDefault 给出 Windows 真实答案(本机 26300 实测矩阵)。
// UI 勾选状态以此为准; 结果缓存(设置面板每帧调用)。
// CLSID {591209C7-767B-42B2-9FBA-44EE4615F2C7}
// IID    {4E530B0A-E611-4C77-A3AC-9031D022281B} (ShObjIdl_core.h)
// vtable: 0 QI / 1 AddRef / 2 Release / 3 QueryCurrentDefault
// ============================================================================
static const GUID kClsidAAR =
    {0x591209c7, 0x767b, 0x42b2, {0x9f, 0xba, 0x44, 0xee, 0x46, 0x15, 0xf2, 0xc7}};
static const GUID kIidIAAR =
    {0x4e530b0a, 0xe611, 0x4c77, {0xa3, 0xac, 0x90, 0x31, 0xd0, 0x22, 0x28, 0x1b}};
typedef HRESULT (STDAPICALLTYPE *PfnQueryCurrentDefault)(
    void*, LPCWSTR, int, int, LPWSTR*);  // (obj,set,AT_FILEEXTENSION=0,AL_EFFECTIVE=1,&out)
typedef HRESULT (STDAPICALLTYPE *PfnRelease)(void*);

// COM 查询(单次, 调用方持 g_aarMtx; per-call CoInitialize 配对 Uninitialize)
// 返回 false=COM 路不可用; true=Windows 权威答案写入 outLower(可空=无有效默认)
static bool comQueryEffective(const std::wstring& extDot, std::string& outLower) {
    outLower.clear();
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool ownCo = (hrInit == S_OK);
    if (FAILED(hrInit) && hrInit != RPC_E_CHANGED_MODE) return false;
    bool ok = false;
    void* obj = nullptr;
    if (SUCCEEDED(CoCreateInstance(kClsidAAR, nullptr, CLSCTX_INPROC_SERVER,
                                   kIidIAAR, &obj)) && obj) {
        void* fn = (*(void***)obj)[3];
        LPWSTR out = nullptr;
        if (SUCCEEDED(((PfnQueryCurrentDefault)fn)(obj, extDot.c_str(), 0, 1, &out))) {
            ok = true;
            if (out) {
                for (wchar_t c : std::wstring(out)) {
                    wchar_t l = (c >= L'A' && c <= L'Z') ? (wchar_t)(c + 32) : c;
                    outLower += (char)l;  // ProgID 均 ASCII(AppX…/fcc.…/MSEdgeHTM/…)
                }
                CoTaskMemFree(out);
            }
        }
        ((PfnRelease)(*(void***)obj)[2])(obj);
    }
    if (ownCo) CoUninitialize();
    return ok;
}

static std::mutex g_aarMtx;
// extLower(".jpeg") → (有效ProgID小写, 查询时刻tick); 仅存成功查询
static std::unordered_map<std::wstring, std::pair<std::string, ULONGLONG>> g_aarCache;
static const ULONGLONG kAarTtlMs = 10000;

// 权威有效 ProgID(小写); 返回 false=COM 不可用(调用方回退旧逻辑)。force=true 跳过缓存
// extL 不带点(COM AssocQueryString/QueryCurrentDefault 均可); outLower 可空=无有效默认
static bool queryEffectiveProgId(const std::wstring& extL,
                                 std::string& outLower, bool force) {
    std::lock_guard<std::mutex> lk(g_aarMtx);
    auto it = g_aarCache.find(extL);
    if (!force && it != g_aarCache.end() &&
        GetTickCount64() - it->second.second < kAarTtlMs) {
        outLower = it->second.first;
        return true;
    }
    std::string res;
    if (!comQueryEffective(L"." + extL, res)) return false;  // COM 入参带点
    g_aarCache[extL] = {res, GetTickCount64()};
    outLower = res;
    return true;
}

// 打开「设置 → 默认应用」(官方正规路: 用户在 UI 点选后由 Windows 写有效 hash 的
// UserChoiceLatest)。ext 不带点小写; 空 = 总页。ms-settings URI 用带点扩展名。
static void openSettingsDefaultApps(const std::wstring& ext) {
    std::wstring uri = L"ms-settings:defaultapps";
    if (!ext.empty())
        uri += L"?fileExt=" + (ext[0] == L'.' ? ext : L"." + ext);
    HINSTANCE r = ShellExecuteW(nullptr, L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    LOGI("[关联] 打开系统设置默认应用页: %S (hr=%lld)\n", uri.c_str(), (long long)(intptr_t)r);
}

// 闭环沉降时长（供 verifyRepairAssocBatch 与 guideDefaultAppsForPending 共用）：
// Explorer 关联监视器的自愈写入可能晚于我们的权威读取，短窗口读到中间态会把
// 瞬态残余误判成「需用户确认」→ 安装期弹「设置→默认应用」（假阳性根因）。
static constexpr DWORD kAssocSettleBaseMs = 150;   // 第1轮沉降
static constexpr DWORD kAssocSettleStepMs = 250;   // 每轮追加
static constexpr DWORD kAssocSettleFinalMs = 700;  // 判定前的二次沉降

// 兜底引导：权威复查(强制跳过缓存)统计生效默认≠fcc.* 的项，有则打开「设置→默认应用」
// 总页一次引导用户点选(逐项弹会刷屏)。返回需确认项数。调用方应先走闭环重写重试
// (registerExtensionsForInstall/verifyRepairAssocBatch)，只剩真残余时才调本函数。
int guideDefaultAppsForPending(const std::vector<std::string>& exts) {
    std::vector<std::string> pending = collectPendingExtDots(exts);
    if (!pending.empty()) {
        // 二次沉降复查：与闭环末轮同源，稳定后仍残余才真的弹引导
        Sleep(kAssocSettleFinalMs);
        pending = collectPendingExtDots(exts);
        if (pending.empty()) {
            LOGD("[关联] %d 项瞬态残余沉降后已生效，不弹设置页\n",
                     (int)exts.size());
            return 0;
        }
    }
    if (!pending.empty()) {
        LOGW("[关联] %d/%d 项需用户在系统设置中确认(打开默认应用页)\n",
                 (int)pending.size(), (int)exts.size());
        openSettingsDefaultApps(L"");
    }
    return (int)pending.size();
}

// ============================================================================
// SHChangeNotify
// ============================================================================
static void notifyShell() {
    LOGD("[关联] 广播 SHCNE_ASSOCCHANGED(桌面图标刷新)\n");  // (#3454) 闪烁诊断锚点
    // 先作废 COM 判定缓存: UI 轮询期的陈旧缓存值(点击前=AppX)会让刚写成功的项
    // 被误判为"需确认"→多弹设置页(单次勾选 bug 根因; 批量路 force 判定无此问题)
    {
        std::lock_guard<std::mutex> lk(g_aarMtx);
        g_aarCache.clear();
    }
    typedef void (WINAPI* PFN_SHChangeNotify)(LONG, UINT, LPCVOID, LPCVOID);
    HMODULE hShell32 = LoadLibraryW(L"shell32.dll");
    if (hShell32) {
        auto pfn = reinterpret_cast<PFN_SHChangeNotify>(GetProcAddress(hShell32, "SHChangeNotify"));
        if (pfn) pfn(0x08000000, 0x0000, nullptr, nullptr);
        FreeLibrary(hShell32);
    }
}

// ============================================================================
// (#3454) 生效默认快照/diff — 「仅真变化才广播」闪烁守卫
// SHCNE_ASSOCCHANGED 广播会令 Explorer 全量刷新桌面图标(闪烁)。无变化广播=白
// 唤醒关联监视器: xin 上 .pdf UC 被 Windows 密封(DENY SET_VALUE ACE)永远无法
// 生效 → 每次运行重试重写+广播×2 → 每次运行桌面图标闪烁(根因)。写前快照 COM
// 权威生效默认, 写后复查 diff, 仅真变化才广播。COM 不可用 → 调用方回退旧 dirty 广播。
// ============================================================================
static std::string normExtKey(const std::string& e) {
    std::string el = (e.size() > 0 && e[0] == '.') ? e.substr(1) : e;
    for (char& c : el) c = (char)tolower((unsigned char)c);
    return el;
}

static bool snapshotEffectiveDefaults(const std::vector<std::string>& exts,
                                      std::unordered_map<std::string, std::string>& out) {
    out.clear();
    bool anyOk = false;
    for (const auto& e : exts) {
        std::string el = normExtKey(e);
        std::string eff;
        if (queryEffectiveProgId(toWStr(el), eff, true)) {
            out[el] = eff;
            anyOk = true;
        }
    }
    return anyOk;
}

static bool effectiveDefaultsChanged(const std::unordered_map<std::string, std::string>& before,
                                     const std::vector<std::string>& exts) {
    for (const auto& e : exts) {
        std::string el = normExtKey(e);
        std::string eff;
        if (!queryEffectiveProgId(toWStr(el), eff, true)) continue;
        auto it = before.find(el);
        if (it == before.end() || it->second != eff) return true;
    }
    return false;
}

// ============================================================================
// (#3454) 受保护关联失败计数 — 连续失败2次即略过自动重试（风主令）
// Windows 密封 UserChoice(DENY SET_VALUE ACE)等受保护关联永远无法生效, 每次运行
// 重试=无谓忙碌(写尝试+闭环沉降+COM查询)。HKCU\Software\FanSeeSee\AssocFail\<ext>
// = "<count>|<exePath>": count=连续失败次数; exePath=期望状态签名(重装/换目录→
// 签名不符→自动重置重试)。成功/显式用户操作/解除关联 → 清零。
// ============================================================================
static std::wstring assocFailKey(const std::string& ext) {
    return toWStr(normExtKey(ext));
}

static bool readAssocFail(const std::wstring& extName, int& outCount, std::wstring& outSig) {
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\FanSeeSee\\AssocFail", 0,
                      KEY_READ, &hKey) != ERROR_SUCCESS)
        return false;
    wchar_t val[1200] = {};
    DWORD len = sizeof(val), type = 0;
    LONG r = RegQueryValueExW(hKey, extName.c_str(), nullptr, &type,
                              reinterpret_cast<BYTE*>(val), &len);
    RegCloseKey(hKey);
    if (r != ERROR_SUCCESS || type != REG_SZ) return false;
    std::wstring data(val);
    size_t pos = data.find('|');
    if (pos == std::wstring::npos) return false;
    outCount = _wtoi(data.substr(0, pos).c_str());
    outSig = data.substr(pos + 1);
    return true;
}

static void writeAssocFail(const std::wstring& extName, int count, const std::wstring& sig) {
    HKEY hKey;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\FanSeeSee\\AssocFail", 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &hKey, nullptr) != ERROR_SUCCESS)
        return;
    std::wstring data = std::to_wstring(count) + L"|" + sig;
    RegSetValueExW(hKey, extName.c_str(), 0, REG_SZ,
                   reinterpret_cast<const BYTE*>(data.c_str()),
                   static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(hKey);
}

static void clearAssocFail(const std::string& ext) {
    RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\FanSeeSee\\AssocFail",
                       assocFailKey(ext).c_str());
}

// 略过判定: 连续失败>=2 且期望状态签名(exePath)一致 → 自动重试无谓(风主令)
static bool assocFailSkip(const std::string& ext, const std::wstring& exePathW) {
    int count = 0; std::wstring sig;
    if (!readAssocFail(assocFailKey(ext), count, sig)) return false;
    return count >= 2 && _wcsicmp(sig.c_str(), exePathW.c_str()) == 0;
}

static void bumpAssocFail(const std::string& ext, const std::wstring& exePathW) {
    int count = 0; std::wstring sig;
    if (readAssocFail(assocFailKey(ext), count, sig) &&
        _wcsicmp(sig.c_str(), exePathW.c_str()) == 0)
        count++;
    else
        count = 1;
    writeAssocFail(assocFailKey(ext), count, exePathW);
}

// ============================================================================
// 闭环校验 — 直写 hash 与 Windows 自愈的竞态修复
// Explorer 关联监视器会在批量写入期并发触碰 FileExts 键(hash 时间戳绑定被破坏)，
// Windows 随即把该项生效默认自愈回系统 AppX(本机实测 avi/mp3 → WMP11.AssocFile.*)。
// 写完必须用权威 COM 判定复查，被自愈的项自动重写后沉降再复查；闭环后仍残余的项
// 才需要用户去「设置→默认应用」点选。
// ============================================================================

// 权威复查：返回生效默认≠fcc.* 的项(带点小写)。COM 不可用 → 返回空(无从判定)
static std::vector<std::string> collectPendingExtDots(const std::vector<std::string>& exts) {
    std::vector<std::string> pending;
    for (const auto& e : exts) {
        std::string el = (e.size() > 0 && e[0] == '.') ? e.substr(1) : e;
        for (char& c : el) c = (char)tolower((unsigned char)c);
        std::string eff;
        if (!queryEffectiveProgId(toWStr(el), eff, true)) return {};  // COM 不可用
        if (eff.rfind("fcc.", 0) != 0) {
            pending.push_back("." + el);
            // 诊断(#13455): 真残余必须可定位 — 打印该项与 Windows 给出的生效 ProgId
            LOGD("[关联] 残余项 .%s → 生效默认=\"%s\"\n", el.c_str(), eff.c_str());
        }
    }
    return pending;
}

// 闭环复查 + 重写重试：passes=1 → 只复查；passes>=2 → 逐轮重写残余项并广播，
// 末轮二次沉降后仍残余才返回项数（0 = 全部生效）。COM 不可用同样返回 0。
static int verifyRepairAssocBatch(const std::string& exePath,
                                  const std::vector<std::string>& exts, int passes) {
    if (exePath.empty() || passes <= 0) return 0;
    std::vector<std::string> cur = exts;
    for (int p = 0; p < passes; p++) {
        std::vector<std::string> pending = collectPendingExtDots(cur);
        if (pending.empty()) return 0;
        if (p + 1 >= passes) {
            // 末轮：再沉降一次并二次权威复查，稳定后仍残余才算真残余
            Sleep(kAssocSettleFinalMs);
            std::vector<std::string> again = collectPendingExtDots(cur);
            if (again.empty()) {
                LOGD("[关联] 末轮瞬态残余 %d 项沉降后已自愈生效，无需引导\n",
                         (int)pending.size());
                return 0;
            }
            LOGW("[关联] 沉降后仍残余 %d 项(需用户点选确认)\n", (int)again.size());
            return (int)again.size();
        }
        std::wstring wExe = toWStr(exePath);
        std::wstring command = L"\"" + wExe + L"\" \"%1\"";
        for (const auto& e : pending) {
            std::wstring wExt = toWStr(e.substr(1));
            addShellExtensionInfo(wExt, getProgIdTypeName(wExt), command, wExe, 0);
        }
        LOGD("[关联] 闭环第%d轮重写 %d 项(被系统自愈回系统默认)\n",
             p + 1, (int)pending.size());
        // (#3454) 不再逐轮广播: 调用方写后 diff 生效默认, 仅真变化才 notifyShell
        // 沉降：等 Explorer 自愈写完后复查，避免读到中间态
        Sleep(kAssocSettleBaseMs + (DWORD)p * kAssocSettleStepMs);
        cur = pending;
    }
    return 0;
}

// 安装程序/CLI 用：整批一次性写入 + 整批一次壳广播 + 闭环自动修复。
// 返回闭环后仍未生效的项数（本函数不弹设置页 — 引导与否由调用方决定）。
// 跨进程串行化(AssocBatchLock)：安装期写关联的有 setup 后台线程、
// CLI 子进程(--set-auto-associate/--associate_file_types)、缩略图 UAC 提升副本，
// 并发批量写 FileExts 会让 Explorer 关联监视器把后续写入项自愈回系统默认。
// 已生效项只刷新显示名（不重写 UserChoice/UCL）→ 写入窗口最小化。
int registerExtensionsForInstall(const std::string& exePath,
                                 const std::vector<std::string>& exts) {
    // 非安装版禁止设置文件系统扩展名关联（风主令）— CLI --associate_file_types
    // 属安装流程专用(安装向导 CLI 子进程运行时安装目录已有清单, 判据放行);
    // 非安装版裸 exe 手动跑同参数命令同样被拦。
    if (!assocSetupAllowed()) {
        LOGI("[关联] 非安装版跳过安装式批量注册 %zu 项(禁止设置文件关联)\n", exts.size());
        return (int)exts.size();
    }
    if (exePath.empty() || exts.empty()) return 0;
    AssocBatchLock assocLock;
    if (!assocLock.held())
        LOGW("[关联] 批量注册未取得跨进程锁(超时/另一写入方长期占用)，无锁直跑\n");
    else if (assocLock.waitedMs > 0)
        LOGD("[关联] 等待关联锁 %u ms（与并发写入方串行）\n", assocLock.waitedMs);
    std::wstring wExe = toWStr(exePath);
    std::wstring command = L"\"" + wExe + L"\" \"%1\"";
    // (#3454) 写前快照生效默认: 仅真变化才广播(闪烁守卫)
    std::unordered_map<std::string, std::string> effBefore;
    bool comOk = snapshotEffectiveDefaults(exts, effBefore);
    registerFccFriendlyAppName(wExe);
    int written = 0;
    for (const auto& e : exts) {
        std::string el = (e.size() > 0 && e[0] == '.') ? e.substr(1) : e;
        for (char& c : el) c = (char)tolower((unsigned char)c);
        std::wstring wExt = toWStr(el);
        std::wstring title = getProgIdTypeName(wExt);
        // 已生效且命令指向当前 exe：只刷新类型显示名，避免重写 UserChoice/UCL（缩小竞态窗口）
        if (isExtAssociatedWithFcc("." + el) && progIdCommandCurrent(wExt, command)) {
            updateProgIdDisplayName(wExt, title);
            // (#4024) 快路径不重建 ProgID 树 → 补齐缩略图 ShellEx 双契约键（幂等）
            ensureProgIdThumbShellEx(HKEY_CURRENT_USER, getProgIdForExt(wExt));
            continue;
        }
        addShellExtensionInfo(wExt, title, command, wExe, 0);
        written++;
    }
    int pending = verifyRepairAssocBatch(exePath, exts, 3);
    // (#3454) 整批一次广播且仅生效默认真变化时: 逐项/无变化广播会反复唤醒 Explorer
    // 关联监视器(桌面图标闪烁), 撞上后续写入窗口还会放大竞态。COM 不可用回退旧 written 广播。
    bool changed = comOk && effectiveDefaultsChanged(effBefore, exts);
    if (changed || (!comOk && written))
        notifyShell();
    LOGI("[关联] 批量注册 %d 项完成(新写 %d)，闭环后残余未生效 %d 项\n",
          (int)exts.size(), written, pending);
    return pending;
}


// ============================================================================
// 查询/注册/取消 — UI 直接调用
// ext 参数带 . 前缀（如 ".jpg"）
// ============================================================================

// 对应 7-Zip CShellExtInfo::ReadFromRegistry + IsIt7Zip
// ★ Win11 权威判定: COM QueryCurrentDefault(Windows 真实生效默认程序, 实测矩阵
//   UserChoiceLatest>旧UserChoice>Classes 优先级); COM 不可用时回退原 Classes 检查。
// 检查 fcc 是否已为该扩展名注册 ProgID
// 注意：此函数只检查 fcc 的注册是否完成，不检查 Windows UserChoice
// （UserChoice 由 Windows 控制，即使 fcc 注册了 ProgID，UserChoice 可能仍指向其他程序）
bool isExtAssociatedWithFcc(const std::string& ext) {
    std::string extNoDot = (ext.size() > 0 && ext[0] == '.') ? ext.substr(1) : ext;
    std::string extLower = extNoDot;
    for (char& c : extLower) c = (char)tolower((unsigned char)c);

    // 权威路: Windows 有效默认 = fcc.* (含无竞品项 Classes 回退命中 fcc.*)
    std::string eff;
    if (queryEffectiveProgId(toWStr(extLower), eff))
        return eff.rfind("fcc.", 0) == 0;

    // 回退(CoCreate 失败): 原 HKCU\Classes 检查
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
    // 不检查 HKLM：注册时同时写 HKCU 和 HKLM，但取消时 HKLM 需要管理员权限才能删除，
    // 导致 isExtAssociatedWithFcc 永远返回 true。HKCU 是用户可控的，以它为准。
    return false;
}

// ============================================================================
// 清理旧版 icc.* ProgID 残留（从 icc 改名为 fcc 的一次性迁移）
// 删除所有 icc.<ext> ProgID 键，以及 .ext 默认值指向 icc.* 的关联
// 返回是否实际修改了注册表（调用方决定是否 notifyShell）
// ============================================================================
static bool cleanupLegacyIccProgIds() {
    // 合并所有扩展名列表
    const char* const allExts[] = {
        "jpg", "jpeg", "png", "gif", "webp", "avif", "bmp", "tga",
        "tif", "tiff", "ico", "svg", "pcx", "ora", "fcc",
        "mp4", "mkv", "avi", "mov", "wmv", "flv", "webm",
        "m4v", "mpg", "mpeg", "ts", "m2ts", "3gp", "vob", "ogv", "mts",
        "mp3", "flac", "wav", "ogg", "oga", "m4a", "aac", "opus",
        "wma", "ape", "mka", "aiff", "aif", "amr", "mid", "midi",
        "ac3", "dts", "alac", "caf", "cue"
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
    if (RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\Applications\\icc.exe") == ERROR_SUCCESS)
        cleaned++;

    if (cleaned > 0)
        LOGI("[关联] 清理了 %d 个旧版 icc.* 注册表残留\n", cleaned);
    return cleaned > 0;
}

// 刷新已注册关联的类型显示名 + Applications FriendlyAppName
// FriendlyAppName 用应用名；ProgID 默认值用「JPG 文件」等按后缀区分的类型名
// 返回是否实际写入了注册表
static bool refreshAssociationDisplayNames(const std::wstring& exePath) {
    bool dirty = registerFccFriendlyAppName(exePath);

    const char* const allExts[] = {
        "jpg", "jpeg", "png", "gif", "webp", "avif", "bmp", "tga",
        "tif", "tiff", "ico", "svg", "pcx", "ora", "fcc",
        "mp4", "mkv", "avi", "mov", "wmv", "flv", "webm",
        "m4v", "mpg", "mpeg", "ts", "m2ts", "3gp", "vob", "ogv", "mts",
        "mp3", "flac", "wav", "ogg", "oga", "m4a", "aac", "opus",
        "wma", "ape", "mka", "aiff", "aif", "amr", "mid", "midi",
        "ac3", "dts", "alac", "caf", "cue"
    };
    constexpr int kNumAll = sizeof(allExts) / sizeof(allExts[0]);
    for (int i = 0; i < kNumAll; i++) {
        std::wstring wExt = toWStr(allExts[i]);
        dirty |= updateProgIdDisplayName(wExt, getProgIdTypeName(wExt));
    }
    return dirty;
}

// 一次性迁移标记：安装/首次启动清理完成后，禁止每次打开再后台触碰关联注册表
// 需要重新跑迁移时递增此版本号
// v2: 将误写成应用名的 ProgID 类型显示名恢复为按后缀区分
static constexpr DWORD kLegacyAssocCleanupVer = 2;

static bool isLegacyAssocCleanupDone() {
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\FanSeeSee", 0, KEY_READ, &hKey) != ERROR_SUCCESS)
        return false;
    DWORD ver = 0, size = sizeof(ver), type = 0;
    LONG r = RegQueryValueExW(hKey, L"LegacyAssocCleanupVer", nullptr, &type,
                              reinterpret_cast<BYTE*>(&ver), &size);
    RegCloseKey(hKey);
    return r == ERROR_SUCCESS && type == REG_DWORD && ver >= kLegacyAssocCleanupVer;
}

static void markLegacyAssocCleanupDone() {
    HKEY hKey;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\FanSeeSee", 0, nullptr, 0,
                        KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS)
        return;
    DWORD ver = kLegacyAssocCleanupVer;
    RegSetValueExW(hKey, L"LegacyAssocCleanupVer", 0, REG_DWORD,
                   reinterpret_cast<const BYTE*>(&ver), sizeof(ver));
    RegCloseKey(hKey);
}

void cleanupLegacyAssociations() {
    // 非安装版(开发树/便携裸exe)不触碰文件关联注册表(风主令): 无旧残留
    // 可清, 也不写 LegacyAssocCleanupVer 标记与显示名(幂等空跑开销可忽略)
    if (!assocSetupAllowed())
        return;
    // 安装后禁止每次启动后台全自动触碰文件关联：
    // 仅做一次性旧版残留迁移；无变更不广播 SHCNE_ASSOCCHANGED（避免桌面图标闪烁）
    if (isLegacyAssocCleanupDone())
        return;

    AssocBatchLock assocLock;  // 首启迁移与安装期批量写入互斥
    bool dirty = false;
    dirty |= cleanupLegacyIccProgIds();
    dirty |= cleanupLegacyFriendlyAppNameMuiCache();

    wchar_t exeBuf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    dirty |= refreshAssociationDisplayNames(exeBuf);

    markLegacyAssocCleanupDone();
    if (dirty)
        notifyShell();
}

void registerOneExtension(const std::string& exePath, const std::string& ext, bool interactive) {
    // 非安装版禁止设置文件系统扩展名关联（风主令）— 覆盖设置页单格式勾选
    if (!assocSetupAllowed()) {
        LOGI("[关联] 非安装版跳过注册 .%s(禁止设置文件关联)\n", ext.c_str());
        return;
    }
    AssocBatchLock assocLock;  // 与批量路同源串行化
    std::string extNoDot = (ext.size() > 0 && ext[0] == '.') ? ext.substr(1) : ext;
    std::string extLower = extNoDot;
    for (char& c : extLower) c = (char)tolower((unsigned char)c);
    std::wstring wExt = toWStr(extNoDot);
    std::wstring wExe = toWStr(exePath);
    std::wstring command = L"\"" + wExe + L"\" \"%1\"";
    std::wstring title = getProgIdTypeName(wExt);

    // (#3454) 显式用户操作(设置页勾选)=全新尝试: 失败计数清零
    if (interactive) clearAssocFail(extLower);

    std::vector<std::string> one{ "." + extLower };
    // (#3454) 写前快照生效默认: 仅真变化才广播(闪烁守卫)
    std::unordered_map<std::string, std::string> effBefore;
    bool comOk = snapshotEffectiveDefaults(one, effBefore);
    registerFccFriendlyAppName(wExe);
    addShellExtensionInfo(wExt, title, command, wExe, 0);

    // 闭环：被系统自愈回系统默认的项自动重写重试；仍残余 + 用户显式操作(设置面板
    // 勾选)才打开该项「设置→默认应用」页引导点选（兜底，不再是每次必弹）
    int pending = verifyRepairAssocBatch(exePath, one, interactive ? 3 : 2);
    // (#3454) 仅生效默认真变化才广播; COM 不可用回退旧无条件广播
    if (!comOk || effectiveDefaultsChanged(effBefore, one))
        notifyShell();
    // (#3454) 失败计数: 闭环后仍未生效→+1; 生效→清零(连续2次失败后自动路略过)
    if (pending > 0) bumpAssocFail(extLower, wExe);
    else clearAssocFail(extLower);
    if (interactive && pending > 0)
        openSettingsDefaultApps(toWStr(extLower));
}

void unregisterOneExtension(const std::string& ext) {
    AssocBatchLock assocLock;  // 解除同样串行化(与注册方互斥)
    std::string extNoDot = (ext.size() > 0 && ext[0] == '.') ? ext.substr(1) : ext;
    deleteShellExtensionInfo(toWStr(extNoDot));
    clearAssocFail(extNoDot);  // (#3454) 解除=显式意图, 失败计数清零
    notifyShell();
    LOGI("[关联] 取消 %s\n", ext.c_str());
}

// ============================================================================
// (#2940) 插件格式自动系统默认关联 + 用户意愿标记
// ============================================================================
// 用户意愿标记: HKCU\Software\FanSeeSee\AssocUserDeclined\<ext>=DWORD 1
// (项目自有状态键族, 同 LegacyAssocCleanupVer 存放处)。值名=无点小写扩展名。
// 静态格式不经此路径——启动「自动」补全语义不变; 标记仅约束插件自动关联路。
static std::wstring declinedValueName(const std::string& ext) {
    std::string e = (ext.size() > 0 && ext[0] == '.') ? ext.substr(1) : ext;
    for (char& c : e) c = (char)tolower((unsigned char)c);
    return toWStr(e);
}

void markExtUserDeclined(const std::string& ext, bool declined) {
    std::wstring name = declinedValueName(ext);
    if (name.empty()) return;
    const wchar_t* subkey = L"Software\\FanSeeSee\\AssocUserDeclined";
    if (declined) {
        HKEY hKey;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, subkey, 0, nullptr, 0,
                            KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
            DWORD one = 1;
            RegSetValueExW(hKey, name.c_str(), 0, REG_DWORD,
                           reinterpret_cast<const BYTE*>(&one), sizeof(one));
            RegCloseKey(hKey);
        }
    } else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, subkey, name.c_str());
    }
}

bool isExtUserDeclined(const std::string& ext) {
    std::wstring name = declinedValueName(ext);
    if (name.empty()) return false;
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\FanSeeSee\\AssocUserDeclined",
                      0, KEY_READ, &hKey) != ERROR_SUCCESS)
        return false;
    DWORD v = 0, size = sizeof(v), type = 0;
    LONG r = RegQueryValueExW(hKey, name.c_str(), nullptr, &type,
                              reinterpret_cast<BYTE*>(&v), &size);
    RegCloseKey(hKey);
    return r == ERROR_SUCCESS && type == REG_DWORD && v != 0;
}

int registerPluginFormatSystemDefault(const std::string& ext) {
    std::string extNoDot = (ext.size() > 0 && ext[0] == '.') ? ext.substr(1) : ext;
    std::string extLower = extNoDot;
    for (char& c : extLower) c = (char)tolower((unsigned char)c);
    if (extLower.empty()) return 0;
    const std::string dotExt = "." + extLower;

    // 门0: 非安装版禁止设置文件系统扩展名关联（风主令）— 插件 host API
    // register_system_association 亦不得绕过; 返回 3=跳过(插件重载自动重试无害)
    if (!assocSetupAllowed()) {
        LOGI("[关联] 插件格式 %s 自动关联跳过: 非安装版禁止设置文件关联\n", dotExt.c_str());
        return 3;
    }
    // 门1: 「自动」总开关(association.auto_associate)。插件零配置知识——
    // 开关判断内聚在主体侧, 未勾选时插件格式保持仅登记不抢默认(原行为)。
    if (!g_config.autoAssociate) {
        LOGI("[关联] 插件格式 %s 自动关联跳过: 「自动」开关未开启\n", dotExt.c_str());
        return 3;
    }
    // 门2: 用户在设置页显式取消过该格式 — 尊重用户意愿, 不再自动重关
    // (直至手动勾回清除标记; 标记跨「自动」开关翻转保留=per格式意愿优先)。
    if (isExtUserDeclined(dotExt)) {
        LOGI("[关联] 插件格式 %s 自动关联跳过: 用户已取消过(尊重意愿)\n", dotExt.c_str());
        return 3;
    }
    // 幂等: 已生效默认(权威 COM 判定) → 不重写 UserChoice(避免无谓竞态)。
    // 设置页勾选态同源查询——自动关联成功后 UI 勾选框自动显示已勾。
    if (isExtAssociatedWithFcc(dotExt)) {
        clearAssocFail(extLower);  // (#3454) 已生效 → 失败计数清零
        LOGI("[关联] 插件格式 %s 已是 fcc 默认(幂等跳过)\n", dotExt.c_str());
        return 2;
    }
    std::string exePath = getFccExePath();
    if (exePath.empty()) return 0;
    // (#3454) 风主令: 连续失败2次即略过自动重试(受保护关联永远无法生效, 每次重试无谓忙碌)
    if (assocFailSkip(extLower, toWStr(exePath))) {
        LOGI("[关联] 插件格式 %s 连续失败≥2次, 略过自动关联(受保护关联)\n", dotExt.c_str());
        return 3;
    }
    // 设置页勾选完全同链(顺序铁律: ProgID键树→.ext默认→UC/UCL ProgId先
    // Hash后 + 闭环权威复查重写); 后台自动路 interactive=false 不弹
    // 「设置→默认应用」引导页(弹页属 GUI 显式操作语义)。
    registerOneExtension(exePath, dotExt, /*interactive=*/false);
    // registerOneExtension 内 notifyShell 已作废 COM 判定缓存 → 此查询为新值
    bool ok = isExtAssociatedWithFcc(dotExt);
    LOGI("[关联] 插件格式 %s 自动系统默认关联%s\n", dotExt.c_str(),
         ok ? "成功" : "未生效(闭环残余, 下次加载重试)");
    return ok ? 1 : 0;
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
// 批量注册：已生效项只刷新显示名（不重写 UserChoice，避免无谓竞态）；整批完成后一次
// 壳广播，再走闭环校验（被系统自愈的项自动重写重试）。interactive=true 时闭环后仍残余
// 才打开「设置→默认应用」总页一次引导用户点选（兜底）。
static void doRegisterBatch(const std::string& exePath, const char* const* exts, int count,
                            bool interactive = false) {
    // 非安装版禁止设置文件系统扩展名关联（风主令）— 覆盖「自动」启动补全
    // 与设置页分组批量注册全部调用方
    if (!assocSetupAllowed()) {
        LOGI("[关联] 非安装版跳过批量注册 %d 项(禁止设置文件关联)\n", count);
        return;
    }
    // 与其他关联写入方（安装 CLI 子进程 / 另一组的后台线程）串行化
    AssocBatchLock assocLock;
    if (!assocLock.held())
        LOGW("[关联] 批量注册未取得跨进程锁(超时)，无锁直跑\n");
    else if (assocLock.waitedMs > 0)
        LOGD("[关联] 等待关联锁 %u ms（与并发写入方串行）\n", assocLock.waitedMs);
    std::wstring wExe = toWStr(exePath);
    std::wstring command = L"\"" + wExe + L"\" \"%1\"";
    std::vector<std::string> dots;
    dots.reserve((size_t)count);
    for (int i = 0; i < count; i++)
        dots.push_back(std::string(".") + exts[i]);
    // (#3454) 写前快照生效默认: 仅真变化才广播(闪烁守卫)
    std::unordered_map<std::string, std::string> effBefore;
    bool comOk = snapshotEffectiveDefaults(dots, effBefore);
    registerFccFriendlyAppName(wExe);
    int registered = 0;
    bool dirty = false;
    int skipped = 0;
    std::vector<std::string> dotsToVerify;  // (#3454) 略过项不进闭环(已知失败, 免无谓重写+沉降)
    for (int i = 0; i < count; i++) {
        const std::string& dotExt = dots[i];
        std::wstring wExt = toWStr(exts[i]);
        std::wstring title = getProgIdTypeName(wExt);
        // 已关联且命令指向当前 exe：只刷新类型显示名，避免重写 UserChoice
        if (isExtAssociatedWithFcc(dotExt) && progIdCommandCurrent(wExt, command)) {
            dirty |= updateProgIdDisplayName(wExt, title);
            clearAssocFail(exts[i]);  // (#3454) 已生效 → 失败计数清零
            continue;
        }
        // (#3454) 风主令: 连续失败2次即略过自动重试(交互路不略过)
        if (!interactive && assocFailSkip(exts[i], wExe)) {
            skipped++;
            continue;
        }
        addShellExtensionInfo(wExt, title, command, wExe, 0);
        registered++;
        dirty = true;
        dotsToVerify.push_back(dotExt);
    }
    if (skipped)
        LOGD("[关联] 略过 %d 项连续失败≥2(受保护关联)\n", skipped);
    LOGI("[关联] 注册了 %d/%d 个新扩展名\n", registered, count);

    // 闭环：权威复查 + 自动重写被系统自愈的项（非交互也修 —— 自动关联语义 = 真生效）
    int pending = verifyRepairAssocBatch(exePath, dotsToVerify, interactive ? 3 : 2);
    // (#3454) 失败计数更新(略过项保持原计数): 闭环后仍未生效→+1; 生效→清零
    for (const auto& d : dotsToVerify) {
        if (isExtAssociatedWithFcc(d)) clearAssocFail(d);
        else bumpAssocFail(d, wExe);
    }
    // (#3454) 写后 diff 生效默认: 仅真变化才广播 SHCNE_ASSOCCHANGED。无变化广播=白
    // 唤醒 Explorer 关联监视器 → 桌面图标闪烁(如密封 UC 键永远无法生效的扩展名,
    // 每次运行重试重写却零净变化)。COM 不可用回退旧 dirty 广播。
    bool changed = comOk && effectiveDefaultsChanged(effBefore, dots);
    if (changed || (!comOk && dirty))
        notifyShell();
    if (interactive && pending > 0) {
        LOGW("[关联] %d/%d 项闭环后仍未生效，需用户在系统设置中确认(打开默认应用页)\n",
              pending, count);
        openSettingsDefaultApps(L"");
    }
}

void ensureFileAssociations(const std::string& exePath, bool includeVideoMusic) {
    if (exePath.empty())
        return;
    doRegisterBatch(exePath, kImageExts, kNumImageExts);
    if (includeVideoMusic) {
        doRegisterBatch(exePath, kVideoExts, kNumVideoExts);
        doRegisterBatch(exePath, kMusicExts, kNumMusicExts);
    }
}

static void doUnregisterBatch(const char* const* exts, int count) {
    AssocBatchLock assocLock;  // 整组解除与注册方互斥
    for (int i = 0; i < count; i++) {
        deleteShellExtensionInfo(toWStr(exts[i]));
        clearAssocFail(exts[i]);  // (#3454) 解除=显式意图, 失败计数清零
    }
    notifyShell();
}

void registerImageFileAssociationsAsync(const std::string& exePath, bool interactive) {
    std::thread([exePath, interactive]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doRegisterBatch(exePath, kImageExts, kNumImageExts, interactive);
        LOGI("[关联] 图片关联完成\n");
    }).detach();
}
void registerVideoFileAssociationsAsync(const std::string& exePath, bool interactive) {
    std::thread([exePath, interactive]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doRegisterBatch(exePath, kVideoExts, kNumVideoExts, interactive);
        LOGI("[关联] 视频关联完成\n");
    }).detach();
}
void registerMusicFileAssociationsAsync(const std::string& exePath, bool interactive) {
    std::thread([exePath, interactive]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doRegisterBatch(exePath, kMusicExts, kNumMusicExts, interactive);
        LOGI("[关联] 音乐关联完成\n");
    }).detach();
}
void unregisterImageFileAssociationsAsync() {
    std::thread([]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doUnregisterBatch(kImageExts, kNumImageExts);
        LOGI("[关联] 图片关联已取消\n");
    }).detach();
}
void unregisterVideoFileAssociationsAsync() {
    std::thread([]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doUnregisterBatch(kVideoExts, kNumVideoExts);
        LOGI("[关联] 视频关联已取消\n");
    }).detach();
}
void unregisterMusicFileAssociationsAsync() {
    std::thread([]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        doUnregisterBatch(kMusicExts, kNumMusicExts);
        LOGI("[关联] 音乐关联已取消\n");
    }).detach();
}

// 7-Zip 不在关联模块处理右键菜单
void registerContextMenu(const std::string&) {}
void unregisterContextMenu() {}
bool isContextMenuRegistered() { return false; }

// ============================================================================
// 资源管理器缩略图 Shell 扩展 (FccThumb.dll)
// 状态查询/注册/注销 — 安装向导(self_installer_gui.inc)与设置窗口共用。
// Win11 24H2 实测: HKCU per-user COM 激活无效 → 优先提升 regsvr32(HKLM,
// 已提升进程无 UAC 弹窗), 拒绝 UAC/失败回退进程内 LoadLibrary(HKCU)。
// ============================================================================
// FccThumb.dll 路径: 指定目录(安装器场景)或当前 exe 目录
static std::wstring shellThumbDllW(const std::string& dirUtf8) {
    std::wstring dir;
    if (!dirUtf8.empty()) {
        int n = MultiByteToWideChar(CP_UTF8, 0, dirUtf8.c_str(), -1, nullptr, 0);
        if (n > 0) {
            dir.resize(n - 1);
            MultiByteToWideChar(CP_UTF8, 0, dirUtf8.c_str(), -1, dir.data(), n);
        }
    } else {
        wchar_t buf[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, buf, MAX_PATH);
        std::wstring exe(buf);
        size_t p = exe.find_last_of(L'\\');
        dir = (p != std::wstring::npos) ? exe.substr(0, p) : L".";
    }
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/'))
        dir.pop_back();
    return dir + L"\\FccThumb.dll";
}

// CLSID 注册 + .glb shellex 关联同时存在才视为开启（部分残留=关）。
// (#3435风主令) dirUtf8 非空: InprocServer32 默认值须指向该目录的
// FccThumb.dll(大小写不敏感) — 同 CLSID 同路径 = 覆盖安装已注册,
// dll 覆盖更新不改变 COM 注册信息, 幂等跳过重复注册(免 UAC 弹窗);
// 指向别处(换目录重装)或未注册返回 false。
bool isShellThumbExtRegistered(const std::string& dirUtf8) {
    std::wstring wantDll;
    if (!dirUtf8.empty()) {
        wantDll = shellThumbDllW(dirUtf8);
        for (auto& c : wantDll) c = (wchar_t)towlower(c);
    }
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        std::wstring k1 = std::wstring(L"Software\\Classes\\CLSID\\") +
                          kThumbExtClsid + L"\\InprocServer32";
        wchar_t val[MAX_PATH * 2] = {};
        DWORD cb = sizeof(val);
        if (RegGetValueW(root, k1.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, val,
                         &cb) != ERROR_SUCCESS)
            continue;
        if (!wantDll.empty()) {
            std::wstring got(val);
            for (auto& c : got) c = (wchar_t)towlower(c);
            if (got != wantDll) continue;
        }
        std::wstring k2 = std::wstring(L"Software\\Classes\\.glb\\shellex\\") +
                          kThumbProviderKey;
        HKEY h2 = nullptr;
        bool hasExt =
            RegOpenKeyExW(root, k2.c_str(), 0, KEY_QUERY_VALUE, &h2) == ERROR_SUCCESS;
        if (h2) RegCloseKey(h2);
        if (hasExt) return true;
    }
    return false;
}

// 已提升进程内调 regsvr32(继承令牌, 无二次 UAC); 返回是否成功
static bool runRegsvr32Wait(const std::wstring& params) {
    std::wstring cmd = L"regsvr32.exe " + params;
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;
    WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = STILL_ACTIVE;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return code == 0;
}

static bool isProcessElevated() {
    BOOL e = FALSE;
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        TOKEN_ELEVATION te = {};
        DWORD r = 0;
        e = GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &r) &&
            te.TokenIsElevated;
        CloseHandle(tok);
    }
    return e != FALSE;
}

// UAC 以本应用名义发起(而非 regsvr32): 提升自身副本执行
// --thumb-ext-register/--thumb-ext-unregister, 副本内已提升再调 regsvr32。
// 已提升进程直接调 regsvr32。均失败才回退进程内注册(无提升 → HKCU)。
static bool shellThumbExtRegUnreg(const std::string& dirUtf8, bool register_) {
    std::wstring dll = shellThumbDllW(dirUtf8);
    DWORD attr = GetFileAttributesW(dll.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        LOGW("[thumbext] FccThumb.dll not found: %ls\n", dll.c_str());
        return false;
    }
    std::wstring regArgs = register_ ? L"/s \"" : L"/s /u \"";
    regArgs += dll;
    regArgs += L"\"";

    if (isProcessElevated()) {
        bool ok = runRegsvr32Wait(regArgs);
        LOGD("[thumbext] %s: regsvr32(elevated in-proc) %s\n",
                 register_ ? "register" : "unregister", ok ? "ok" : "failed");
        if (ok) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        return ok;
    }
    // 提升自身副本(副本内已提升, 调 regsvr32 无二次 UAC) — UAC 显示本应用
    {
        wchar_t self[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, self, MAX_PATH) > 0) {
            std::wstring myArgs =
                (register_ ? L"--thumb-ext-register \"" : L"--thumb-ext-unregister \"") +
                dll + L"\"";
            SHELLEXECUTEINFOW sei = {};
            sei.cbSize = sizeof(sei);
            sei.fMask = SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb = L"runas";
            sei.lpFile = self;
            sei.lpParameters = myArgs.c_str();
            sei.nShow = SW_HIDE;
            if (ShellExecuteExW(&sei) && sei.hProcess) {
                // #10254: 等待覆盖【用户阅读并应答 UAC 弹窗】的时间 — 旧 30s 会把
                // 稍慢的决定判为超时, 静默回退进程内 HKCU 注册(而 Win11 24H2
                // per-user COM 激活无效 = 缩略图实际不生效)。调用方均在后台线程
                // (安装线程 / 设置页分离线程), 放宽到 5 分钟。
                WaitForSingleObject(sei.hProcess, 300000);
                DWORD code = STILL_ACTIVE;
                GetExitCodeProcess(sei.hProcess, &code);
                CloseHandle(sei.hProcess);
                if (code == 0) {
                    LOGI("[thumbext] %s: self-elevated regsvr32 ok\n",
                             register_ ? "register" : "unregister");
                    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
                    return true;
                }
            }
        }
    }
    // 回退: 进程内注册（UAC 拒绝/提升失败 → DLL 内部写 HKCU, 旧 Windows 兼容）
    HMODULE h = LoadLibraryW(dll.c_str());
    if (!h) return false;
    typedef HRESULT(STDAPICALLTYPE * RegFn)();
    RegFn fn = (RegFn)GetProcAddress(
        h, register_ ? "DllRegisterServer" : "DllUnregisterServer");
    bool ok = fn && SUCCEEDED(fn());
    FreeLibrary(h);
    LOGD("[thumbext] %s: inproc(HKCU fallback) %s\n",
             register_ ? "register" : "unregister", ok ? "ok" : "failed");
    if (ok) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return ok;
}

// fcc.exe --thumb-ext-register/--thumb-ext-unregister "<dll>": 提升副本内执行
// (调 regsvr32, 继承提升令牌)。main 早期分发, 无 UI/无窗口。
bool tryThumbExtCli(int argc, char** argv, int* rc) {
    (void)argc;
    (void)argv;
    std::wstring dll;
    int mode = 0;  // 0=无 1=注册 2=注销
    {
        // LoadLibraryW: main 早期 shell32 未必已加载, GetModuleHandleW 可能
        // 返回 null → flag 解析失败 → 提升副本当正常程序跑(绝不允许)
        int nW = 0;
        LPWSTR* argvW = nullptr;
        if (HMODULE sh32 = LoadLibraryW(L"shell32.dll")) {
            auto pC2A = (LPWSTR* (WINAPI*)(LPCWSTR, int*))GetProcAddress(
                sh32, "CommandLineToArgvW");
            if (pC2A) argvW = pC2A(GetCommandLineW(), &nW);
            FreeLibrary(sh32);
        }
        for (int i = 1; argvW && i < nW; ++i) {
            if (!argvW[i]) continue;
            if (wcscmp(argvW[i], L"--thumb-ext-register") == 0 && i + 1 < nW) {
                dll = argvW[++i];
                mode = 1;
            } else if (wcscmp(argvW[i], L"--thumb-ext-unregister") == 0 &&
                       i + 1 < nW) {
                dll = argvW[++i];
                mode = 2;
            }
        }
        if (argvW) LocalFree(argvW);
    }
    if (!mode || dll.empty()) return false;
    // 参数校验: 目标必须是 FccThumb.dll（防误执行任意 DLL 注册）
    std::wstring base;
    {
        size_t p = dll.find_last_of(L"/\\");
        base = (p != std::wstring::npos) ? dll.substr(p + 1) : dll;
        for (auto& c : base)
            if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    }
    if (base != L"fccthumb.dll") return false;
    std::wstring regArgs = (mode == 2) ? L"/s /u \"" : L"/s \"";
    regArgs += dll + L"\"";
    bool ok = runRegsvr32Wait(regArgs);
    LOGD("[thumbext] cli %s: %s\n", mode == 2 ? "unregister" : "register",
             ok ? "ok" : "failed");
    if (rc) *rc = ok ? 0 : 1;
    return true;
}

bool registerShellThumbExt(const std::string& dirUtf8) {
    return shellThumbExtRegUnreg(dirUtf8, true);
}
bool unregisterShellThumbExt(const std::string& dirUtf8) {
    return shellThumbExtRegUnreg(dirUtf8, false);
}

#else // 非 Windows

std::string getFccExePath() { return {}; }
const std::vector<std::string>& getImageExts() { static std::vector<std::string> e; return e; }
const std::vector<std::string>& getVideoExts() { static std::vector<std::string> e; return e; }
const std::vector<std::string>& getMusicExts() { static std::vector<std::string> e; return e; }
const std::vector<std::string>& getAllSupportedExts() { static std::vector<std::string> e; return e; }
AssocCategory getExtCategory(const std::string&) { return AssocCategory::Image; }
std::string getExtProgId(const std::string&) { return {}; }
bool isExtAssociatedWithFcc(const std::string&) { return false; }
void registerOneExtension(const std::string&, const std::string&, bool) {}
void unregisterOneExtension(const std::string&) {}
int registerPluginFormatSystemDefault(const std::string&) { return 0; }
void markExtUserDeclined(const std::string&, bool) {}
bool isExtUserDeclined(const std::string&) { return false; }
int registerExtensionsForInstall(const std::string&, const std::vector<std::string>&) { return 0; }
int guideDefaultAppsForPending(const std::vector<std::string>&) { return 0; }
void cleanupLegacyAssociations() {}
bool assocSetupAllowed() { return false; }  // 非 Windows 无关联写入门控语义
void ensureFileAssociations(const std::string&, bool) {}
void registerContextMenu(const std::string&) {}
void unregisterContextMenu() {}
bool isContextMenuRegistered() { return false; }
void registerImageFileAssociationsAsync(const std::string&, bool) {}
void registerVideoFileAssociationsAsync(const std::string&, bool) {}
void registerMusicFileAssociationsAsync(const std::string&, bool) {}
void unregisterImageFileAssociationsAsync() {}
void unregisterVideoFileAssociationsAsync() {}
void unregisterMusicFileAssociationsAsync() {}
bool isShellThumbExtRegistered() { return false; }
bool registerShellThumbExt(const std::string&) { return false; }
bool unregisterShellThumbExt(const std::string&) { return false; }
bool tryThumbExtCli(int, char**, int*) { return false; }

#endif
