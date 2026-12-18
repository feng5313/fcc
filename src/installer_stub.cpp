// 安装包外壳: [本 exe][ZIP 条目 e=基础主程序 FanSeeSee.exe, z=内层尾部]。
// 解压到 %TEMP%\fcc_setup_run\FanSeeSee.exe 后原命令行启动。查看器逻辑在内层。
// (#3494) 主程序产物名 FanSeeSee.exe(原 fcc.exe), 命令行代理 fcc.exe(原 fcc_cli.exe)。
#include <windows.h>
#include <winreg.h>      // RegCreateKeyExW (#2624: 记录 MSIX FamilyName)
#include <winver.h>     // GetFileVersionInfoExW (#2523: 引导器版本对比)
#include <appmodel.h>   // GetCurrentPackageId (#2523: MSIX 激活环境检测)
#include "app_names.h"  // #3494: 主程序产物名(零依赖 constexpr)

#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz/miniz.h"

#include "setup_zip.h"

#ifdef FCC_SELF_SEAL
#include "self_seal.h"  // #2413(风主令): Release 运行期自校验
#endif

#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")  // #2624: RegCreateKeyExW/RegSetValueExW

static void fail(const wchar_t* msg) {
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    DWORD ft = (err && err != INVALID_HANDLE_VALUE) ? GetFileType(err) : FILE_TYPE_UNKNOWN;
    bool canWrite = (ft == FILE_TYPE_CHAR || ft == FILE_TYPE_PIPE || ft == FILE_TYPE_DISK);
    if (!canWrite && AttachConsole(ATTACH_PARENT_PROCESS)) {
        HANDLE con = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_EXISTING, 0, nullptr);
        if (con && con != INVALID_HANDLE_VALUE) {
            SetStdHandle(STD_ERROR_HANDLE, con);
            err = con;
            canWrite = true;
        }
    }
    if (canWrite && err && err != INVALID_HANDLE_VALUE) {
        int nb = WideCharToMultiByte(CP_UTF8, 0, msg, -1, nullptr, 0, nullptr, nullptr);
        if (nb > 1) {
            std::string u8((size_t)nb, '\0');
            WideCharToMultiByte(CP_UTF8, 0, msg, -1, &u8[0], nb, nullptr, nullptr);
            DWORD w = 0;
            DWORD mode = 0;
            if (GetConsoleMode(err, &mode))
                WriteConsoleW(err, msg, (DWORD)wcslen(msg), &w, nullptr);
            else
                WriteFile(err, u8.data(), (DWORD)strlen(u8.c_str()), &w, nullptr);
            const char* nl = "\n";
            if (!GetConsoleMode(err, &mode))
                WriteFile(err, nl, 1, &w, nullptr);
            else
                WriteConsoleW(err, L"\n", 1, &w, nullptr);
        }
        return;
    }
    // MB_TOPMOST: 其他fcc实例顶置时本消息框不被盖住(本进程尚无窗口)
    MessageBoxW(nullptr, msg, L"fcc", MB_ICONERROR | MB_OK | MB_TOPMOST);
}

static bool readSelf(std::vector<uint8_t>& out) {
    wchar_t path[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return false;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 512ll * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    size_t got = 0;
    while (got < out.size()) {
        DWORD chunk = (DWORD)((out.size() - got) > 0x40000000u ? 0x40000000u : (out.size() - got));
        DWORD rd = 0;
        if (!ReadFile(h, out.data() + got, chunk, &rd, nullptr) || rd == 0) {
            CloseHandle(h);
            return false;
        }
        got += rd;
    }
    CloseHandle(h);
    return true;
}

static const SetupZipEnt* findEnt(const std::vector<SetupZipEnt>& ents, const char* name) {
    for (const auto& e : ents)
        if (strcmp(e.name, name) == 0) return &e;
    return nullptr;
}

static bool fileCrc(const std::wstring& path, uint64_t expectSize, uint32_t expectCrc, bool* match) {
    *match = false;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return true;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || (uint64_t)sz.QuadPart != expectSize) {
        CloseHandle(h);
        return true;
    }
    uint32_t crc = 0;
    std::vector<uint8_t> buf(1 << 20);
    uint64_t left = expectSize;
    while (left) {
        DWORD chunk = (DWORD)(left > buf.size() ? buf.size() : left);
        DWORD rd = 0;
        if (!ReadFile(h, buf.data(), chunk, &rd, nullptr) || rd != chunk) {
            CloseHandle(h);
            return false;
        }
        crc = (uint32_t)mz_crc32(crc, buf.data(), rd);
        left -= rd;
    }
    CloseHandle(h);
    *match = crc == expectCrc;
    return true;
}

static bool writeAll(const std::wstring& path, const uint8_t* p, size_t n) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t off = 0;
    while (off < n) {
        DWORD chunk = (DWORD)((n - off) > 0x40000000u ? 0x40000000u : (n - off));
        DWORD wr = 0;
        if (!WriteFile(h, p + off, chunk, &wr, nullptr) || wr != chunk) {
            CloseHandle(h);
            return false;
        }
        off += wr;
    }
    CloseHandle(h);
    return true;
}

// #2523: 解析 PE FileVersion 资源(L"0, 34, 22, 0") → 四元组。
static bool peFileVersion(const wchar_t* path, uint32_t v[4]) {
    v[0] = v[1] = v[2] = v[3] = 0;
    DWORD h = 0;
    DWORD sz = GetFileVersionInfoSizeExW(FILE_VER_GET_NEUTRAL, path, &h);
    if (!sz || sz > (16u << 20)) return false;
    std::vector<uint8_t> buf(sz);
    if (!GetFileVersionInfoExW(FILE_VER_GET_NEUTRAL, path, 0, sz, buf.data()))
        return false;
    void* lt = nullptr;
    UINT ltn = 0;
    if (!VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", &lt, &ltn) ||
        ltn < 4 || !lt)
        return false;
    wchar_t q[64];
    _snwprintf_s(q, _TRUNCATE, L"\\StringFileInfo\\%04X%04X\\FileVersion",
                 ((const WORD*)lt)[0], ((const WORD*)lt)[1]);
    const wchar_t* fv = nullptr;
    UINT fn = 0;
    if (!VerQueryValueW(buf.data(), q, (void**)&fv, &fn) || !fv) return false;
    int idx = 0;
    unsigned long long cur = 0;
    bool has = false;
    for (const wchar_t* p = fv;; ++p) {
        if (*p >= L'0' && *p <= L'9') {
            cur = cur * 10 + (*p - L'0');
            has = true;
            if (cur > 0xFFFFFFFFull) return false;
            continue;
        }
        if (has && idx < 4) v[idx] = (uint32_t)cur;
        if (!*p || idx >= 4) break;
        if (has) {
            idx++;
            cur = 0;
            has = false;
        }
    }
    return v[0] || v[1] || v[2] || v[3];
}

static int verCmp(const uint32_t a[4], const uint32_t b[4]) {
    for (int i = 0; i < 4; i++) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

// 启动 exe(带剥离后的用户参数)并透传退出码。
static int runAndWait(const std::wstring& exe, const std::wstring& args) {
    std::wstring cmdLine = L"\"" + exe + L"\"";
    if (!args.empty()) cmdLine += L" " + args;
    std::vector<wchar_t> buf(cmdLine.begin(), cmdLine.end());
    buf.push_back(0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                        &si, &pi)) {
        fail(L"无法启动程序");
        return 1;
    }
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return (int)code;
}

// #2624: 包身份环境(MSIX AppX 激活/包目录直启)时取包装包 FamilyName
// (版本无关, 包装包升级后仍有效); 无包身份返回空。
static std::wstring currentPackageFamily() {
    UINT32 pl = 0;
    if (GetCurrentPackageId(&pl, nullptr) == APPMODEL_ERROR_NO_PACKAGE)
        return std::wstring();
    wchar_t fam[256];
    UINT32 fl = 256;
    if (GetCurrentPackageFamilyName(&fl, fam) != ERROR_SUCCESS)
        return std::wstring();
    return std::wstring(fam);
}

// #2624: 把 FamilyName 记录到 HKCU\Software\FanSeeSee\msix_family —
// 卸载器(uninstall.exe)据它联动移除 MSIX 包装包(fcc 应用/fcc 安装程序
// 系统入口)。Publisher 随签名证书动态变化, 不能硬编码, 由 stub 运行期
// 实录。写失败静默(联动卸载退化为仅经典清理)。
static void recordMsixFamily(const std::wstring& family) {
    if (family.empty()) return;
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\FanSeeSee", 0, nullptr, 0,
                        KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return;
    RegSetValueExW(k, L"msix_family", 0, REG_SZ, (const BYTE*)family.c_str(),
                   (DWORD)((family.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
}


int APIENTRY WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    std::vector<uint8_t> self;
    if (!readSelf(self)) {
        fail(L"无法读取安装程序");
        return 1;
    }
#ifdef FCC_SELF_SEAL
    // #2413(风主令): 安装/分享程序外壳自校验 — 校验 stub 自身 PE 代码段
    // MD5 封印(只哈希 stub 段, 恒定 ≤1ms); 解压出的主程序启动时再校验
    // 自身封印 + 尾部 CRC(内层链)。兼容 Authenticode 前签/后签(#2362)。
    {
        const char* why = nullptr;
        if (!selfseal::verifySelfBuf(self.data(), self.size(), &why)) {
            fail(L"安装程序校验失败: 文件已损坏或被篡改, 请重新下载\n"
                 L"Integrity check failed: installer corrupted or tampered");
            return 1;
        }
    }
#endif
    // #2523: 命令行规整 — 剥离 AppX/COM 激活注入的 "-ServerName:..."
    // 宿主参数(非用户意图, 不剥离会让内层报 "Unknown argument" 退出),
    // 并分离出 argv[0] 之外的纯用户参数串。
    std::wstring args;
    bool installReq = false;  // #2592: 显式 /S|-S = 安装意图(整词, 同 main_dx11)
    {
        std::wstring cmd = GetCommandLineW();
        size_t i = 0;
        const size_t n = cmd.size();
        int tokIdx = 0;
        while (i < n) {
            bool quoted = false;
            std::wstring tok;
            while (i < n && (quoted || (cmd[i] != L' ' && cmd[i] != L'\t'))) {
                if (cmd[i] == L'"') quoted = !quoted;
                tok += cmd[i++];
            }
            while (i < n && (cmd[i] == L' ' || cmd[i] == L'\t')) ++i;
            if (tokIdx++ == 0) continue;  // argv[0]=自身路径
            const bool inject = tok.size() >= 12 &&
                                _wcsnicmp(tok.c_str(), L"-ServerName:", 12) == 0;
            if (inject) continue;
            if (_wcsicmp(tok.c_str(), L"/S") == 0 || _wcsicmp(tok.c_str(), L"-S") == 0)
                installReq = true;
            if (!args.empty()) args += L' ';
            args += tok;
        }
    }

    // #2624: 任何包身份环境(AppX 激活/包目录直启, 含 /S 静默)先实录包装包
    // FamilyName — 卸载器据它联动移除 MSIX 包装包(双卸载入口语义对称)。
    std::wstring msixFamily = currentPackageFamily();
    recordMsixFamily(msixFamily);

    // #2523: MSIX 包入口 = 引导器 — 装完即程序入口。仅 AppX 激活环境
    // 生效(普通双击 setup 始终弹安装向导, 保留重装/修复语义): 已安装且
    // 版本 >= 本包 → 直接启动已装主程序 FanSeeSee.exe(参数与退出码透传); 未装/旧版
    // → 落入下方安装向导流程。
    // #2592: /S|-S 显式安装意图必须绕过本捷径走真实安装流程 — 只改资源
    // 时版本号不变(install.bat msix silent 正是此场景), 而已装主程序的
    // 安装尾部已剥离(isInstallerMode false), 拿 /S 启动它只会 rc=1 报错,
    // 新包内容永远装不上。Start 菜单启动不带 /S, 捷径行为不变。
    {
        if (!installReq && !msixFamily.empty()) {
            wchar_t lap[MAX_PATH];
            DWORD ln = GetEnvironmentVariableW(L"LOCALAPPDATA", lap, MAX_PATH);
            if (ln > 0 && ln < MAX_PATH) {
                std::wstring installed = std::wstring(lap, ln) + L"\\FanSeeSee\\" + appname::kMainExeW;
                uint32_t mine[4] = {0, 0, 0, 0}, cur[4] = {0, 0, 0, 0};
                wchar_t selfPath[MAX_PATH * 4];
                DWORD sn = GetModuleFileNameW(nullptr, selfPath, MAX_PATH * 4);
                if (sn > 0 && sn < MAX_PATH * 4 &&
                    peFileVersion(selfPath, mine) && peFileVersion(installed.c_str(), cur) &&
                    verCmp(cur, mine) >= 0)
                    return runAndWait(installed, args);
            }
        }
    }

    size_t zipStart = 0;
    std::vector<SetupZipEnt> ents;
    const SetupZipEnt *eExe = nullptr, *eTail = nullptr;
    if (!setupZipLocate(self.data(), self.size(), &zipStart) ||
        !setupZipList(self.data(), self.size(), zipStart, ents) ||
        !(eExe = findEnt(ents, "e")) || !(eTail = findEnt(ents, "z"))) {
        fail(L"安装包数据损坏");
        return 1;
    }
    std::vector<uint8_t> image, tail;
    if (!setupZipExtract(self.data(), self.size(), *eExe, image) ||
        !setupZipExtract(self.data(), self.size(), *eTail, tail)) {
        fail(L"安装包数据损坏");
        return 1;
    }
    image.insert(image.end(), tail.begin(), tail.end());
    tail.clear();
    tail.shrink_to_fit();
    uint32_t crc = setupCrc32(image.data(), image.size());

    wchar_t tmp[MAX_PATH];
    DWORD tn = GetTempPathW(MAX_PATH, tmp);
    if (tn == 0 || tn >= MAX_PATH) {
        fail(L"无法取得临时目录");
        return 1;
    }
    std::wstring dir = std::wstring(tmp) + L"fcc_setup_run";
    CreateDirectoryW(dir.c_str(), nullptr);
    // (#3494) 临时副本用主程序产物名(避免 fcc.exe 映像名触发 AppHelp 拖慢设备创建)
    std::wstring dst = dir + L"\\" + appname::kMainExeW;
    std::wstring part = dst + L".writing";

    bool reuse = false;
    if (!fileCrc(dst, image.size(), crc, &reuse)) {
        fail(L"无法读取临时文件");
        return 1;
    }
    if (!reuse) {
        if (!writeAll(part, image.data(), image.size()) ||
            !MoveFileExW(part.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(part.c_str());
            fail(L"无法写出临时文件, 请关闭正在运行的 fcc 后重试");
            return 1;
        }
    }
    image.clear();
    image.shrink_to_fit();

    return runAndWait(dst, args);
}
