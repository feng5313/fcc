// fcc_cli.cpp - 命令行代理：将参数传递给 FanSeeSee.exe，通过管道捕获其 stdout/stderr 并输出到控制台
// (#2362) AV-bait rebuild trigger line - comment only; changes PE hash.
// (#3494) 产物名 fcc.exe(原 fcc_cli.exe); 主程序 FanSeeSee.exe(原 fcc.exe)。
// 编译为 CONSOLE 子系统（与 FanSeeSee.exe 的 WIN32 子系统不同），以便在终端中显示输出。
//
// ⚠️ 注意：fcc_cli 只是代理，非必要不要修改！原则上应该直接修改 FanSeeSee.exe (main_dx11.cpp)。
//    命令行参数（如 --exit-sec）应加在主程序中，代理会原样透传所有参数。
//
// 编码策略（统一为 UTF-8）：
//   主程序（cliPrint/dbgPrint/pluginLog）在管道上写 UTF-8 字节。
//   代理用 CP_UTF8 解码 → WriteConsoleW 输出到控制台（不依赖控制台代码页，
//   GBK/65001 下中文均正确显示）。
//   非控制台目标（重定向到文件）：直接透传 UTF-8 原始字节（行业事实标准，
//   与 CMake/MSVC 子进程注入同一管道的 UTF-8 输出天然一致，不再混流乱码）。

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>

#include "app_names.h"  // #3494: 主程序/代理产物名单一事实源

#ifdef FCC_SELF_SEAL
#include "self_seal.h"  // #2413(风主令): Release 运行期自校验
#endif

// ============================================================================
// i18n: 基于系统 UI 语言选择 fcc_cli 自身消息的语言
// ============================================================================
static bool s_isZh = false;
static void InitLocale() {
    s_isZh = (PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE);
}

// ============================================================================
// 管道读取线程：UTF-8 → Unicode → WriteConsoleW（控制台）/ WriteFile（重定向）
// ============================================================================
struct PipeReaderArgs {
    HANDLE hRead;     // 管道的读端（从子进程接收数据）
    HANDLE hTarget;   // 目标句柄（控制台 stdout/stderr 或重定向）
    BOOL   isConsole; // 目标是否为真实控制台
};

static DWORD WINAPI PipeReaderThread(LPVOID param) {
    PipeReaderArgs* args = (PipeReaderArgs*)param;
    char buf[8192];
    DWORD bytesRead;
    // 跨块 UTF-8 尾序列残留 — 管道按 8KB 分块, 中文 UTF-8 三字节
    // 序列可能被块边界切断, 必须把不完整尾序列留待下一块拼接, 否则严格
    // 校验(MB_ERR_INVALID_CHARS)会把切断序列误判非法 → 误走 ACP 回退 →
    // UTF-8 正常输出反而乱码。
    std::string pending;

    while (ReadFile(args->hRead, buf, sizeof(buf), &bytesRead, NULL) && bytesRead > 0) {
        std::string chunk(buf, buf + bytesRead);
        if (!pending.empty()) { chunk = pending + chunk; pending.clear(); }
        if (args->isConsole) {
            // 剥离尾部可能不完整的 UTF-8 序列(≤4 字节)留待下块
            if (!chunk.empty()) {
                size_t keep = chunk.size(), trail = 0;
                while (trail < 4 && trail < keep) {
                    unsigned char c = (unsigned char)chunk[keep - 1 - trail];
                    if ((c & 0xC0) == 0x80) { trail++; continue; }  // 续字节
                    if (trail > 0) trail++;                          // 起始字节
                    break;
                }
                if (trail > 0 && trail < keep) {
                    unsigned char c0 = (unsigned char)chunk[keep - trail];
                    size_t seqLen = 0;
                    if      ((c0 & 0xE0) == 0xC0) seqLen = 2;
                    else if ((c0 & 0xF0) == 0xE0) seqLen = 3;
                    else if ((c0 & 0xF8) == 0xF0) seqLen = 4;
                    if (seqLen > trail) {  // 序列未完: 残留待拼接
                        pending = chunk.substr(keep - trail);
                        chunk.resize(keep - trail);
                    }
                }
            }
            if (chunk.empty()) continue;
            // 严格 UTF-8 校验 — FanSeeSee.exe 崩溃时系统 WER/CRT 异常消息以
            // ACP(GBK) 写入管道(如"试图访问无效的地址")。严格校验失败 →
            // 回退 CP_ACP 解码(GBK 正确显示), 再失败透传原始字节。
            int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                           chunk.data(), (int)chunk.size(), NULL, 0);
            UINT cp = CP_UTF8;
            if (wlen <= 0) {
                wlen = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS,
                                           chunk.data(), (int)chunk.size(), NULL, 0);
                cp = CP_ACP;
            }
            if (wlen > 0) {
                wchar_t* wbuf = (wchar_t*)malloc(wlen * sizeof(wchar_t));
                if (wbuf) {
                    int conv = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS,
                                                   chunk.data(), (int)chunk.size(),
                                                   wbuf, wlen);
                    if (conv > 0) {
                        DWORD written = 0;
                        WriteConsoleW(args->hTarget, wbuf, conv, &written, NULL);
                    } else {
                        DWORD written = 0;
                        WriteFile(args->hTarget, chunk.data(), (DWORD)chunk.size(), &written, NULL);
                    }
                    free(wbuf);
                } else {
                    DWORD written = 0;
                    WriteFile(args->hTarget, chunk.data(), (DWORD)chunk.size(), &written, NULL);
                }
            } else {
                DWORD written = 0;
                WriteFile(args->hTarget, chunk.data(), (DWORD)chunk.size(), &written, NULL);
            }
        } else {
            // 非控制台（重定向到文件等）：直接写原始 UTF-8 字节（统一管道编码）
            DWORD written = 0;
            WriteFile(args->hTarget, chunk.data(), (DWORD)chunk.size(), &written, NULL);
        }
    }
    // 管道 EOF: 残留尾序列(孤立不完整 UTF-8)直接透传
    if (!pending.empty() && args->isConsole) {
        DWORD written = 0;
        WriteFile(args->hTarget, pending.data(), (DWORD)pending.size(), &written, NULL);
    }

    CloseHandle(args->hRead);
    return 0;
}

// ============================================================================
// main: CONSOLE 子系统入口
// ============================================================================
int main(int argc, char* argv[]) {
    (void)argc; (void)argv; // 使用 GetCommandLineW() 获取完整命令行

    InitLocale();

#ifdef FCC_SELF_SEAL
    // #2413(风主令): Release 运行期自校验 — 自身 PE 代码段 MD5 封印比对
    {
        const char* why = nullptr;
        if (!selfseal::verifySelfPath(nullptr, &why)) {
            fwprintf(stderr, L"%s (%hs)\n",
                     s_isZh ? L"错误: 代理程序校验失败, 文件已损坏或被篡改, 请重新下载"
                            : L"Error: integrity check failed, proxy corrupted or tampered",
                     why ? why : "?");
            return 1;
        }
    }
#endif

    // ---- 1. 定位主程序 FanSeeSee.exe（与本代理同目录）----
    wchar_t exePath[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        fwprintf(stderr, L"%s\n", s_isZh ? L"错误: 无法确定代理程序 fcc.exe 路径" : L"Error: cannot determine fcc.exe (cli proxy) path");
        return 1;
    }

    // 获取目录部分（保留末尾反斜杠作为工作目录）
    wchar_t workDir[MAX_PATH];
    wcscpy_s(workDir, exePath);
    wchar_t* lastSlash = wcsrchr(workDir, L'\\');
    if (!lastSlash) {
        fwprintf(stderr, L"%s\n", s_isZh ? L"错误: 路径无效" : L"Error: invalid path");
        return 1;
    }
    *(lastSlash + 1) = L'\0'; // workDir now ends with \

    // 主程序完整路径（不带尾部反斜杠，用于 CreateProcess）
    wchar_t fccPath[MAX_PATH];
    wcscpy_s(fccPath, workDir);
    wcscat_s(fccPath, appname::kMainExeW);

    DWORD attr = GetFileAttributesW(fccPath);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        fwprintf(stderr, L"%s\n", s_isZh ? L"错误: 未找到 FanSeeSee.exe（应与代理 fcc.exe 同目录）" : L"Error: FanSeeSee.exe not found alongside fcc.exe (cli proxy)");
        return 1;
    }

    // ---- 2. 构建命令行参数（保留原始引号）----
    const wchar_t* fullCmd = GetCommandLineW();

    // 跳过第一个 token（本程序路径）：处理带引号和不带引号两种情况
    const wchar_t* p = fullCmd;
    if (*p == L'"') {
        p++; // skip opening quote of exe path
        while (*p && *p != L'"') { p++; }
        if (*p == L'"') p++; // skip closing quote of exe path
    } else {
        while (*p && *p != L' ') p++; // skip unquoted exe path until space or end
    }
    while (*p == L' ') p++; // skip whitespace between exe and args

    // lpCommandLine: "fccPath" [args...]（引号后必须有空格分隔）
    // 代理调用强制允许多开 — 无条件附加 --allow-multi,
    //   FanSeeSee.exe 跳过单实例检查(killExistingInstance)不杀已有实例。调试/多
    //   实例场景经 fcc_cli 启动的查看器并存; 端口须显式区分(--debug-server
    //   默认8620撞端口会启动失败, 不影响多开语义)。--host远程客户端模式
    //   本就不做单实例检查, 附加参数零副作用。
    int cmdLen = (int)(wcslen(L"\"") + wcslen(fccPath) + wcslen(L"\"") + 1
                       + wcslen(L"--allow-multi") + 1 + wcslen(p) + 1);
    wchar_t* cmdLine = (wchar_t*)malloc(cmdLen * sizeof(wchar_t));
    if (!cmdLine) { fwprintf(stderr, L"%s\n", s_isZh ? L"错误: 内存不足" : L"Error: out of memory"); return 1; }

    if (*p) {
        swprintf_s(cmdLine, cmdLen, L"\"%s\" --allow-multi %s", fccPath, p);
    } else {
        swprintf_s(cmdLine, cmdLen, L"\"%s\" --allow-multi", fccPath);
    }

    // ---- 3. 创建管道 ----
    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hStdoutRead = INVALID_HANDLE_VALUE, hStdoutWrite = INVALID_HANDLE_VALUE;
    HANDLE hStderrRead = INVALID_HANDLE_VALUE, hStderrWrite = INVALID_HANDLE_VALUE;

    if (!CreatePipe(&hStdoutRead, &hStdoutWrite, &sa, 0)) {
        fwprintf(stderr, L"%s %lu\n", s_isZh ? L"错误: 创建stdout管道失败" : L"Error: CreatePipe(stdout) failed", GetLastError());
        free(cmdLine); return 1;
    }
    if (!CreatePipe(&hStderrRead, &hStderrWrite, &sa, 0)) {
        fwprintf(stderr, L"%s %lu\n", s_isZh ? L"错误: 创建stderr管道失败" : L"Error: CreatePipe(stderr) failed", GetLastError());
        CloseHandle(hStdoutRead); CloseHandle(hStdoutWrite); free(cmdLine); return 1;
    }

    // ---- 3.5 把调用者 cwd 传给 FanSeeSee.exe ----
    // 本代理把子进程工作目录固定为 FanSeeSee.exe 所在目录, 用户 shell 的相对路径
    // (--lua 脚本文件等)会解析失败; 通过环境变量透传调用者 cwd, FanSeeSee.exe 侧
    // --lua 文件探测未命中时回退按此目录解析。CreateProcessW 的
    // lpEnvironment=NULL → 子进程继承本进程环境块, 无需自建 env block。
    {
        wchar_t callerCwd[MAX_PATH];
        DWORD cwdLen = GetCurrentDirectoryW(MAX_PATH, callerCwd);
        if (cwdLen > 0 && cwdLen < MAX_PATH)
            SetEnvironmentVariableW(L"FCC_CLI_CWD", callerCwd);
    }

    // ---- 3.6 Job Object — 杀代理 fcc.exe 时连带终止 FanSeeSee.exe 进程树 ----
    // taskkill /F 即 TerminateProcess, 用户态无清理机会, FanSeeSee.exe 会成孤儿。
    // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE 是内核机制: 本进程(唯一 Job 句柄
    // 持有者)死亡(含强杀)时内核关闭句柄 → 自动终止 Job 内全部进程(FanSeeSee.exe
    // 及其子进程树)。JOB_OBJECT_LIMIT_BREAKAWAY_OK 允许 FanSeeSee.exe 内部用
    // CREATE_BREAKAWAY_FROM_JOB 启动需独立存活的新实例(如设置"打开..."换文件)。
    // 任一步失败均容错降级: 退化为现状(不连带), 不阻塞代理功能。
    HANDLE hJob = CreateJobObjectW(NULL, NULL);
    if (hJob) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = {};
        jeli.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
        if (!SetInformationJobObject(hJob, JobObjectExtendedLimitInformation,
                                     &jeli, sizeof(jeli))) {
            CloseHandle(hJob);
            hJob = NULL;
        }
    }
    // 代理进程自身先入 Job — Win8+ 内核保证 CreateProcess 的子进程
    // 原子地嵌套继承父的全部 Job, FanSeeSee.exe 出生第一条指令即在 Job 内。相比
    // "挂起创建→事后 Assign→恢复"模式, 消除并发启动场景下事后 Assign 的
    // 竞态失败窗口(Assign 失败 → FanSeeSee.exe 逃逸成孤儿)。
    if (hJob) {
        if (!AssignProcessToJobObject(hJob, GetCurrentProcess())) {
            fwprintf(stderr, L"%s %lu\n",
                     s_isZh ? L"警告: 代理进程加入Job失败, 强杀代理将不连带结束 FanSeeSee.exe"
                            : L"Warning: AssignProcessToJobObject(self) failed, killing proxy won't kill FanSeeSee.exe",
                     GetLastError());
        }
    }

    // ---- 4. STARTUPINFO + CreateProcess ----
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE); // pass through stdin
    si.hStdOutput = hStdoutWrite;                  // child stdout → pipe → our stdout thread → console stdout
    si.hStdError  = hStderrWrite;                  // child stderr → pipe → our stderr thread → console stderr

    PROCESS_INFORMATION pi = {};

    BOOL ok = CreateProcessW(
        fccPath,       // lpApplicationName: FanSeeSee.exe full path (unquoted)
        cmdLine,       // lpCommandLine: "fccPath" args... (quoted path + args)
        NULL, NULL,    // default security attributes (handles inherit via bInheritHandles)
        TRUE,          // bInheritHandles: required for STARTF_USESTDHANDLES pipe inheritance
        // 不需 CREATE_SUSPENDED — 上方父进程已自入 Job,
        // FanSeeSee.exe 由内核 CreateProcess 原子路径自动嵌套继承, 出生即在 Job 内。
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
        NULL,          // inherit parent environment
        workDir,       // working directory = fcc's directory (trailing \)
        &si, &pi);

    if (!ok) {
        fwprintf(stderr, L"%s %lu\n", s_isZh ? L"错误: 启动 FanSeeSee.exe 失败" : L"Error: CreateProcess(FanSeeSee.exe) failed", GetLastError());
        CloseHandle(hStdoutRead); CloseHandle(hStdoutWrite);
        CloseHandle(hStderrRead); CloseHandle(hStderrWrite); free(cmdLine);
        // hJob 不显式关闭: 本进程已在 Job 内, CloseHandle 会立即触发内核
        // kill-on-close 杀掉自身并覆盖退出码; 由进程退出时内核回收句柄,
        // 届时 Job 内已无存活进程, 无副作用。
        return 1;
    }

    // FanSeeSee.exe 已由上方"父自入 Job"+内核自动嵌套继承纳入 Job
    // (Win8+ 项目最低支持 Win10)。此处不再事后 Assign: 重复 Assign 已关联
    // 进程语义有歧义, 且并发场景存在瞬时失败窗口(见 3.6 注释)。

    free(cmdLine);

    // Parent closes write ends so child gets EOF when all writers close.
    CloseHandle(hStdoutWrite);
    CloseHandle(hStderrWrite);

    // ---- 5. 检测目标句柄是否为真实控制台 ----
    DWORD mode = 0;
    BOOL outIsConsole = GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode) != FALSE;
    BOOL errIsConsole = GetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), &mode) != FALSE;

    PipeReaderArgs stdoutArgs{ hStdoutRead, GetStdHandle(STD_OUTPUT_HANDLE), outIsConsole };
    PipeReaderArgs stderrArgs{ hStderrRead, GetStdHandle(STD_ERROR_HANDLE), errIsConsole };

    HANDLE thOut = CreateThread(NULL, 0, PipeReaderThread, &stdoutArgs, 0, NULL);
    HANDLE thErr = CreateThread(NULL, 0, PipeReaderThread, &stderrArgs, 0, NULL);

    if (!thOut || !thErr) {
        fwprintf(stderr, L"%s\n", s_isZh ? L"错误: 创建读取线程失败" : L"Error: CreateThread failed");
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        // hJob 同上: 不显式关闭, 由进程退出时内核回收(见 CreateProcess 失败分支注释)
        return 1;
    }

    // ---- 6. 等待 FanSeeSee.exe 退出 ----
    WaitForSingleObject(pi.hProcess, INFINITE);

    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);

    // ---- 7. 等待管道读取线程完成 ----
    WaitForSingleObject(thOut, INFINITE);
    WaitForSingleObject(thErr, INFINITE);

    CloseHandle(thOut); CloseHandle(thErr); CloseHandle(pi.hProcess); CloseHandle(pi.hThread);

    // hJob 不显式关闭 — FanSeeSee.exe 已退出(上方等待完毕), Job 内仅剩
    // 本进程自身; 显式 CloseHandle 会立即触发内核 kill-on-close 杀掉自身并
    // 覆盖透传的退出码。由进程退出时内核回收句柄, 届时 Job 内无存活进程。

    return (int)exitCode;
}
