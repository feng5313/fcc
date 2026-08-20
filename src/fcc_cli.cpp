// fcc_cli.cpp - 命令行代理：将参数传递给 fcc.exe，通过管道捕获其 stdout/stderr 并输出到控制台
// 编译为 CONSOLE 子系统（与 fcc.exe 的 WIN32 子系统不同），以便在终端中显示输出。
//
// ⚠️ 注意：fcc_cli 只是代理，非必要不要修改！原则上应该直接修改 fcc.exe (main_dx11.cpp)。
//    命令行参数（如 --exit-sec）应加在 fcc.exe 中，fcc_cli 会原样透传所有参数。
//
// 编码策略（#1591 统一为 UTF-8）：
//   fcc.exe（cliPrint/dbgPrint/pluginLog）在管道上写 UTF-8 字节。
//   fcc_cli 用 CP_UTF8 解码 → WriteConsoleW 输出到控制台（不依赖控制台代码页，
//   GBK/65001 下中文均正确显示）。
//   非控制台目标（重定向到文件）：直接透传 UTF-8 原始字节（行业事实标准，
//   与 CMake/MSVC 子进程注入同一管道的 UTF-8 输出天然一致，不再混流乱码）。

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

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

    while (ReadFile(args->hRead, buf, sizeof(buf), &bytesRead, NULL) && bytesRead > 0) {
        if (args->isConsole) {
            // UTF-8 → wchar_t → WriteConsoleW（不依赖控制台代码页设置，i18n 安全）
            int wlen = MultiByteToWideChar(CP_UTF8, 0, buf, (int)bytesRead, NULL, 0);
            if (wlen > 0) {
                wchar_t* wbuf = (wchar_t*)malloc(wlen * sizeof(wchar_t));
                if (wbuf) {
                    int conv = MultiByteToWideChar(CP_UTF8, 0, buf, (int)bytesRead, wbuf, wlen);
                    if (conv > 0) {
                        DWORD written = 0;
                        WriteConsoleW(args->hTarget, wbuf, conv, &written, NULL);
                    } else {
                        DWORD written = 0;
                        WriteFile(args->hTarget, buf, bytesRead, &written, NULL);
                    }
                    free(wbuf);
                } else {
                    DWORD written = 0;
                    WriteFile(args->hTarget, buf, bytesRead, &written, NULL);
                }
            } else {
                DWORD written = 0;
                WriteFile(args->hTarget, buf, bytesRead, &written, NULL);
            }
        } else {
            // 非控制台（重定向到文件等）：直接写原始 UTF-8 字节（#1591 统一管道编码）
            DWORD written = 0;
            WriteFile(args->hTarget, buf, bytesRead, &written, NULL);
        }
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

    // ---- 1. 定位 fcc.exe（与本 exe 同目录）----
    wchar_t exePath[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        fwprintf(stderr, L"%s\n", s_isZh ? L"错误: 无法确定 fcc_cli.exe 路径" : L"Error: cannot determine fcc_cli.exe path");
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

    // fcc.exe 完整路径（不带尾部反斜杠，用于 CreateProcess）
    wchar_t fccPath[MAX_PATH];
    wcscpy_s(fccPath, workDir);
    wcscat_s(fccPath, L"fcc.exe");

    DWORD attr = GetFileAttributesW(fccPath);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        fwprintf(stderr, L"%s\n", s_isZh ? L"错误: 未找到 fcc.exe（应与 fcc_cli.exe 同目录）" : L"Error: fcc.exe not found alongside fcc_cli.exe");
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
    int cmdLen = (int)(wcslen(L"\"") + wcslen(fccPath) + wcslen(L"\"") + 1 + wcslen(p) + 1);
    wchar_t* cmdLine = (wchar_t*)malloc(cmdLen * sizeof(wchar_t));
    if (!cmdLine) { fwprintf(stderr, L"%s\n", s_isZh ? L"错误: 内存不足" : L"Error: out of memory"); return 1; }

    if (*p) {
        swprintf_s(cmdLine, cmdLen, L"\"%s\" %s", fccPath, p);
    } else {
        swprintf_s(cmdLine, cmdLen, L"\"%s\"", fccPath);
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

    // ---- 4. STARTUPINFO + CreateProcess ----
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE); // pass through stdin
    si.hStdOutput = hStdoutWrite;                  // child stdout → pipe → our stdout thread → console stdout
    si.hStdError  = hStderrWrite;                  // child stderr → pipe → our stderr thread → console stderr

    PROCESS_INFORMATION pi = {};

    BOOL ok = CreateProcessW(
        fccPath,       // lpApplicationName: fcc.exe full path (unquoted)
        cmdLine,       // lpCommandLine: "fccPath" args... (quoted path + args)
        NULL, NULL,    // default security attributes (handles inherit via bInheritHandles)
        TRUE,          // bInheritHandles: required for STARTF_USESTDHANDLES pipe inheritance
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, // GUI app: no console window; unicode env block
        NULL,          // inherit parent environment
        workDir,       // working directory = fcc's directory (trailing \)
        &si, &pi);

    if (!ok) {
        fwprintf(stderr, L"%s %lu\n", s_isZh ? L"错误: 启动 fcc.exe 失败" : L"Error: CreateProcess(fcc.exe) failed", GetLastError());
        CloseHandle(hStdoutRead); CloseHandle(hStdoutWrite);
        CloseHandle(hStderrRead); CloseHandle(hStderrWrite); free(cmdLine); return 1;
    }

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
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread); return 1;
    }

    // ---- 6. 等待 fcc.exe 退出 ----
    WaitForSingleObject(pi.hProcess, INFINITE);

    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);

    // ---- 7. 等待管道读取线程完成 ----
    WaitForSingleObject(thOut, INFINITE);
    WaitForSingleObject(thErr, INFINITE);

    CloseHandle(thOut); CloseHandle(thErr); CloseHandle(pi.hProcess); CloseHandle(pi.hThread);

    return (int)exitCode;
}
