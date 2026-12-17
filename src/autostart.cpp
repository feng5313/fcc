// ============================================================================
// autostart.cpp — (#16627) 登录自启动注册实现 (Windows)
//
// HKCU/HKLM ...\CurrentVersion\Run 值 "fcc" = exe路径(+参数)。HKLM 需管理员:
// 未提权时 ShellExecuteW runas 弹UAC拉起 --autostart-elevate 子进程写入。
// ============================================================================

#ifdef _WIN32

#include "autostart.h"
#include "app_names.h"   // #3494: 旧主程序名(Run 值迁移)
#include "str_convert.h"
#include "log.h"

#include <windows.h>
#include <shellapi.h>
#include <string>
#include <cwctype>   // towlower(#16629 大小写不敏感匹配)

namespace {

constexpr wchar_t kRunValueName[] = L"fcc";

std::wstring buildRunData(const char* argsUtf8) {
    wchar_t exeMaxPath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exeMaxPath, MAX_PATH);
    std::wstring data = std::wstring(L"\"") + exeMaxPath + L"\"";
    if (argsUtf8 && *argsUtf8) {
        data += L" ";
        data += fcc::utf8ToWide(argsUtf8);
    }
    return data;
}

// 当前进程是否已提升管理员(TokenElevation; 不依赖IsUserAnAdmin)
bool isAdminElevated() {
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId());
    if (!hProc) return false;
    HANDLE hToken = nullptr;
    bool elevated = false;
    if (OpenProcessToken(hProc, TOKEN_QUERY, &hToken)) {
        TOKEN_ELEVATION te = {};
        DWORD len = 0;
        if (GetTokenInformation(hToken, TokenElevation, &te, sizeof(te), &len))
            elevated = te.TokenIsElevated != 0;
        CloseHandle(hToken);
    }
    CloseHandle(hProc);
    return elevated;
}

// 写/删指定根键的 Run 值; 返回 true=成功(含注销时值本就不存在)
bool writeRunValue(HKEY root, DWORD access, bool enabled, const char* argsUtf8) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      access, KEY_SET_VALUE | KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
        LOGW("[autostart] RegOpenKeyEx 失败 root=%p err=%lu\n", (void*)root, GetLastError());
        return false;
    }
    bool ok;
    if (enabled) {
        std::wstring data = buildRunData(argsUtf8);
        ok = RegSetValueExW(hKey, kRunValueName, 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(data.c_str()),
                            (DWORD)(data.size() + 1) * sizeof(wchar_t)) == ERROR_SUCCESS;
    } else {
        ok = RegDeleteValueW(hKey, kRunValueName) == ERROR_SUCCESS ||
             GetLastError() == ERROR_FILE_NOT_FOUND;
    }
    RegCloseKey(hKey);
    return ok;
}

} // namespace

bool autostartSet(bool enabled, const char* argsUtf8, bool allUsers) {
    if (allUsers) {
        // HKLM 需管理员权限; 未提权 → 弹UAC提升权限子进程写入(#16627)
        if (!isAdminElevated()) {
            wchar_t exeMaxPath[MAX_PATH] = {};
            GetModuleFileNameW(nullptr, exeMaxPath, MAX_PATH);
            std::wstring params = std::wstring(L"--autostart-elevate=") + (enabled ? L"1" : L"0");
            if (argsUtf8 && *argsUtf8) { params += L" "; params += fcc::utf8ToWide(argsUtf8); }
            HINSTANCE h = ShellExecuteW(nullptr, L"runas", exeMaxPath, params.c_str(),
                                        nullptr, SW_SHOWNORMAL);
            bool prompted = (intptr_t)h > 32;   // >32 = 未失败(UAC提示已弹/已提权)
            if (!prompted) LOGW("[autostart] UAC提升权限启动失败 err=%lu\n", GetLastError());
            return prompted;
        }
        return writeRunValue(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, enabled, argsUtf8);
    }
    return writeRunValue(HKEY_CURRENT_USER, 0, enabled, argsUtf8);
}

bool autostartIsRegistered(bool allUsers) {
    HKEY root = allUsers ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    DWORD access = allUsers ? KEY_WOW64_64KEY | KEY_READ : KEY_READ;
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      access, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS)
        return false;
    wchar_t buf[512] = {};
    DWORD bufBytes = sizeof(buf);
    DWORD type = 0;
    bool found = RegQueryValueExW(hKey, kRunValueName, nullptr, &type,
                                  reinterpret_cast<BYTE*>(buf), &bufBytes) == ERROR_SUCCESS;
    RegCloseKey(hKey);
    return found;
}

int autostartElevateWrite(bool enabled, const char* argsUtf8) {
    // UAC提升权限子进程: 已具管理员权限, 直接写 HKLM
    return writeRunValue(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, enabled, argsUtf8) ? 0 : 1;
}

// (#16629) 读取指定根键 Run "fcc" 值数据(失败返回空)
std::wstring readRunData(HKEY root, DWORD access) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      access, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS)
        return std::wstring();
    wchar_t buf[1024] = {};
    DWORD bufBytes = sizeof(buf);
    DWORD type = 0;
    std::wstring data;
    if (RegQueryValueExW(hKey, kRunValueName, nullptr, &type,
                         reinterpret_cast<BYTE*>(buf), &bufBytes) == ERROR_SUCCESS &&
        type == REG_SZ) {
        size_t len = bufBytes / sizeof(wchar_t);
        while (len > 0 && buf[len - 1] == 0) len--;
        data.assign(buf, len);
    }
    RegCloseKey(hKey);
    return data;
}

void autostartClearAll() {
    writeRunValue(HKEY_CURRENT_USER, 0, false, nullptr);
    writeRunValue(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, false, nullptr); // 尽力(需管理员)
}

bool autostartClearIfReferences(const std::wstring& targetPathW) {
    if (targetPathW.empty()) return false;
    // 大小写不敏感子串匹配(HKCU + HKLM尽力)
    auto containsCI = [](const std::wstring& hay, const std::wstring& needle) {
        if (hay.size() < needle.size()) return false;
        for (size_t i = 0; i + needle.size() <= hay.size(); i++) {
            bool ok = true;
            for (size_t j = 0; j < needle.size(); j++) {
                if (towlower(hay[i + j]) != towlower(needle[j])) { ok = false; break; }
            }
            if (ok) return true;
        }
        return false;
    };
    bool cleared = false;
    std::wstring hcu = readRunData(HKEY_CURRENT_USER, 0);
    if (containsCI(hcu, targetPathW)) { writeRunValue(HKEY_CURRENT_USER, 0, false, nullptr); cleared = true; }
    std::wstring hklm = readRunData(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY | KEY_READ);
    if (containsCI(hklm, targetPathW)) { writeRunValue(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, false, nullptr); cleared = true; }
    return cleared;
}

// (#3494) Run 值引用旧主程序名 fcc.exe(与本进程同目录)时改写为当前主程序路径(参数保留)。
// 改名覆盖安装后旧值指向 .../fcc.exe = 现命令行代理(CONSOLE 子系统: 登录自启会常驻
// 黑窗并经代理拉起主程序), 必须迁移。HKLM 需管理员, 失败静默(下次提权写时自然修正)。
static int migrateRunValueLegacyExe(HKEY root, DWORD access, const wchar_t* valueName) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      access, KEY_QUERY_VALUE | KEY_SET_VALUE, &hKey) != ERROR_SUCCESS)
        return 0;
    int n = 0;
    wchar_t buf[1024] = {};
    DWORD bufBytes = sizeof(buf);
    DWORD type = 0;
    if (RegQueryValueExW(hKey, valueName, nullptr, &type,
                         reinterpret_cast<BYTE*>(buf), &bufBytes) == ERROR_SUCCESS &&
        type == REG_SZ) {
        size_t len = bufBytes / sizeof(wchar_t);
        while (len > 0 && buf[len - 1] == 0) len--;
        std::wstring data(buf, len);
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::wstring dir(self);
        size_t p = dir.find_last_of(L'\\');
        if (p != std::wstring::npos) dir.resize(p);
        std::wstring legacy = L"\"" + dir + L"\\" + appname::kLegacyMainExeW + L"\"";
        auto eqCI = [](const std::wstring& a, const std::wstring& b) {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); i++)
                if (towlower(a[i]) != towlower(b[i])) return false;
            return true;
        };
        if (!eqCI(self, dir + L"\\" + appname::kLegacyMainExeW) &&   // 本进程即旧名(异常布局)→不动
            data.size() >= legacy.size() && eqCI(data.substr(0, legacy.size()), legacy)) {
            std::wstring nw = L"\"" + std::wstring(self) + L"\"" + data.substr(legacy.size());
            if (RegSetValueExW(hKey, valueName, 0, REG_SZ,
                               reinterpret_cast<const BYTE*>(nw.c_str()),
                               (DWORD)(nw.size() + 1) * sizeof(wchar_t)) == ERROR_SUCCESS) {
                n++;
                LOGI("[autostart] Run 值 %ls 已迁移旧主程序名→当前主程序路径\n", valueName);
            }
        }
    }
    RegCloseKey(hKey);
    return n;
}

int autostartMigrateLegacyExePaths() {
    int n = migrateRunValueLegacyExe(HKEY_CURRENT_USER, 0, kRunValueName);
    n += migrateRunValueLegacyExe(HKEY_CURRENT_USER, 0, L"fcc_desktop_wallpaper");
    n += migrateRunValueLegacyExe(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, kRunValueName);  // 尽力
    return n;
}

#endif // _WIN32