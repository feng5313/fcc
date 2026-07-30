// ============================================================================
// fcc — 图片另存为（格式转换）实现
// stb_image_write: PNG, JPEG, BMP, TGA
// ffmpeg 管道: WebP, TIFF, GIF, PCX
// ============================================================================
#include "image_save.h"
#include "viewer.h"
#include "image_decoder.h"
#include "config.h"
#include "file_write_guard.h"
#include "log.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>      // GetSaveFileNameW
#endif

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <filesystem>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif

namespace fs = std::filesystem;

// ============================================================================
// CLI 输出：-mwindows 下 printf 无效，用 WriteFile 直接写控制台
// ============================================================================
#ifdef _WIN32
static HANDLE s_cliHandle = nullptr;
static int s_cliFd = -1;  // osfhandle 转换的 fd

void setCliOutput(void* fdOrHandle) {
    // 参数是 _open_osfhandle 返回的 fd（通过 intptr_t 传递）
    int fd = (int)(intptr_t)fdOrHandle;
    if (fd >= 0) s_cliFd = fd;
}

void cliPrint(const char* fmt, ...) {
    char buf[4096];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) return;
    if (s_cliFd >= 0) {
        _write(s_cliFd, buf, (unsigned)n);
    } else {
        fwrite(buf, 1, (size_t)n, stdout);
        fflush(stdout);
    }
}

// Called by plugins (via API) to write to console — bypasses ALL CRT entirely.
// Uses WriteFile with the Windows console handle directly, same as _write does
// internally. This is CRT-agnostic: works regardless of which CRT the caller uses.
int consoleWrite(const char* data, int len) {
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, data, (DWORD)len, &written, NULL);
        return (int)written;
    }
    // Fallback: try CONOUT$ directly
    HANDLE hCon = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (hCon && hCon != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hCon, data, (DWORD)len, &written, NULL);
        CloseHandle(hCon);
        return (int)written;
    }
#endif
    fwrite(data, 1, (size_t)len, stdout);
    fflush(stdout);
    return len;
}
#else
void setCliOutput(void*) {}
void cliPrint(const char* fmt, ...) {
    va_list args; va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
}
#endif

// ============================================================================
// 输出格式枚举
// ============================================================================
enum class Fmt {
    PNG, JPEG, BMP, TGA,        // stb_image_write
    WEBP, TIFF, GIF, PCX,       // ffmpeg 管道
};

// 从扩展名推断格式
static Fmt fmtFromExt(const std::string& ext) {
    std::string e = ext;
    std::transform(e.begin(), e.end(), e.begin(), ::tolower);
    if      (e == ".png")                  return Fmt::PNG;
    else if (e == ".jpg" || e == ".jpeg")  return Fmt::JPEG;
    else if (e == ".webp")                 return Fmt::WEBP;
    else if (e == ".bmp")                  return Fmt::BMP;
    else if (e == ".tif" || e == ".tiff")  return Fmt::TIFF;
    else if (e == ".gif")                  return Fmt::GIF;
    else if (e == ".tga")                  return Fmt::TGA;
    else if (e == ".pcx")                  return Fmt::PCX;
    return Fmt::PNG;  // 默认
}

// ============================================================================
// stb_image_write 回调
// ============================================================================
static void stbiWriteCallback(void* context, void* data, int size) {
    FILE* f = (FILE*)context;
    fwrite(data, 1, size, f);
}

// ============================================================================
// ffmpeg 管道编码：将 RGBA 像素通过 ffmpeg.exe 编码为目标格式
// ============================================================================
#ifdef _WIN32
static bool encodeViaFfmpeg(const std::wstring& outPath, const uint8_t* rgba,
                            int w, int h, Fmt fmt) {
    std::wstring cmd = L"ffmpeg.exe -y -f rawvideo -pix_fmt rgba -s ";
    cmd += std::to_wstring(w) + L"x" + std::to_wstring(h);
    cmd += L" -i pipe:0 ";

    const wchar_t* codec = nullptr;
    std::wstring extra;
    switch (fmt) {
        case Fmt::WEBP: codec = L"libwebp";   extra = L"-lossless 0 -q:v 90"; break;
        case Fmt::TIFF: codec = L"tiff";      extra = L""; break;
        case Fmt::GIF:  codec = L"gif";       extra = L"-loop 0"; break;
        case Fmt::PCX:  codec = L"pcx";       extra = L""; break;
        default: return false;
    }

    if (codec)
        cmd += std::wstring(L"-c:v ") + codec + L" ";
    if (!extra.empty())
        cmd += extra + L" ";
    cmd += L"\"" + outPath + L"\"";

    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hChildStdinRd, hChildStdinWr;
    CreatePipe(&hChildStdinRd, &hChildStdinWr, &sa, 0);
    SetHandleInformation(hChildStdinWr, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.hStdInput  = hChildStdinRd;
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError  = GetStdHandle(STD_ERROR_HANDLE);
    si.dwFlags    = STARTF_USESTDHANDLES;
    PROCESS_INFORMATION pi = {};

    BOOL ok = CreateProcessW(nullptr, const_cast<LPWSTR>(cmd.c_str()),
                             nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(hChildStdinRd);
    if (!ok) {
        CloseHandle(hChildStdinWr);
        dbgPrint("[另存为] ffmpeg 启动失败\n");
        return false;
    }

    // 写入 RGBA 数据
    size_t totalSize = (size_t)w * h * 4;
    const uint8_t* ptr = rgba;
    while (totalSize > 0) {
        DWORD toWrite = (totalSize > 4 * 1024 * 1024) ? 4 * 1024 * 1024 : (DWORD)totalSize;
        DWORD written = 0;
        if (!WriteFile(hChildStdinWr, ptr, toWrite, &written, nullptr) || written == 0)
            break;
        ptr += written;
        totalSize -= written;
    }
    CloseHandle(hChildStdinWr);

    WaitForSingleObject(pi.hProcess, 30000);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    if (exitCode != 0) {
        dbgPrint("[另存为] ffmpeg 退出码=%lu\n", exitCode);
        return false;
    }
    return true;
}
#endif

// ============================================================================
// 核心编码函数（共享：GUI + CLI）
// 成功返回 true，失败返回 false（errMsg 填充错误信息）
// ============================================================================
static bool doEncode(const std::wstring& outPathW, const uint8_t* rgba,
                     int w, int h, Fmt fmt, int jpegQ, std::string& errMsg) {
    FileWriteGuard writeGuard;
    bool ok = false;
    int comp = 4;

    if (fmt == Fmt::PNG || fmt == Fmt::JPEG || fmt == Fmt::BMP || fmt == Fmt::TGA) {
        FILE* f = _wfopen(outPathW.c_str(), L"wb");
        if (!f) { errMsg = "无法创建文件"; return false; }
        switch (fmt) {
            case Fmt::PNG:
                ok = stbi_write_png_to_func(stbiWriteCallback, f, w, h, comp, rgba, w * 4);
                break;
            case Fmt::JPEG:
                ok = stbi_write_jpg_to_func(stbiWriteCallback, f, w, h, comp, rgba, jpegQ);
                break;
            case Fmt::BMP:
                ok = stbi_write_bmp_to_func(stbiWriteCallback, f, w, h, comp, rgba);
                break;
            case Fmt::TGA:
                ok = stbi_write_tga_to_func(stbiWriteCallback, f, w, h, comp, rgba);
                break;
            default: break;
        }
        fclose(f);
        if (!ok) errMsg = "stb_image_write 编码失败";
    } else {
#ifdef _WIN32
        ok = encodeViaFfmpeg(outPathW, rgba, w, h, fmt);
        if (!ok) errMsg = "ffmpeg 编码失败";
#else
        errMsg = "此平台不支持该格式";
#endif
    }
    return ok;
}

// ============================================================================
// convertImage — 命令行无 UI 转换
// ============================================================================
bool convertImage(const std::string& srcPath, const std::string& dstPath, int jpegQuality) {
    fs::path srcFs(srcPath);
    fs::path dstFs(dstPath);

    if (!fs::exists(srcFs)) {
        cliPrint("错误: 源文件不存在: %s\n", srcPath.c_str());
        return false;
    }

    Fmt fmt = fmtFromExt(dstFs.extension().string());
    int q = (jpegQuality > 0) ? jpegQuality : g_config.jpegQuality;

    cliPrint("转换: %s → %s\n", srcPath.c_str(), dstPath.c_str());

    PixelData pd = decodeFile(srcPath);
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
        cliPrint("错误: 解码失败: %s (pixels=%p w=%d h=%d)\n",
                 srcPath.c_str(), pd.pixels.get(), pd.w, pd.h);
        return false;
    }

    cliPrint("  解码完成: %dx%d\n", pd.w, pd.h);

    std::wstring outPathW = dstFs.wstring();
    std::string errMsg;
    if (!doEncode(outPathW, pd.pixels->data(), pd.w, pd.h, fmt, q, errMsg)) {
        cliPrint("错误: %s: %s\n", errMsg.c_str(), dstPath.c_str());
        return false;
    }

    // 输出文件大小
    auto sz = fs::file_size(dstFs);
    cliPrint("  编码完成: %s (%lld bytes)\n", dstPath.c_str(), (long long)sz);
    cliPrint("OK\n");
    return true;
}

// ============================================================================
// showSaveAsDialog — GUI 弹出 Save As 对话框
// ============================================================================
bool showSaveAsDialog() {
#ifdef _WIN32
    auto& v = g_viewer;

    std::string srcPath = v.images.source(v.images.currentIndex());
    if (srcPath.empty()) {
        v.showToast("无图片可保存");
        return false;
    }

    fs::path srcFs(srcPath);
    std::string stem = srcFs.stem().string();

    fs::path defaultPath = srcFs.parent_path() / (stem + ".png");
    std::wstring defaultPathW = defaultPath.wstring();

    // ---- 过滤器（双 null 结尾） ----
    const wchar_t* filter =
        L"PNG \x56fe\x7247 (*.png)\0"          L"*.png\0"
        L"JPEG \x56fe\x7247 (*.jpg;*.jpeg)\0"   L"*.jpg;*.jpeg\0"
        L"WebP \x56fe\x7247 (*.webp)\0"         L"*.webp\0"
        L"BMP \x56fe\x7247 (*.bmp)\0"           L"*.bmp\0"
        L"TIFF \x56fe\x7247 (*.tif;*.tiff)\0"   L"*.tif;*.tiff\0"
        L"GIF \x56fe\x7247 (*.gif)\0"           L"*.gif\0"
        L"TGA \x56fe\x7247 (*.tga)\0"           L"*.tga\0"
        L"PCX \x56fe\x7247 (*.pcx)\0"           L"*.pcx\0"
        L"\0";

    wchar_t fileBuf[MAX_PATH];
    wcsncpy(fileBuf, defaultPathW.c_str(), MAX_PATH - 1);
    fileBuf[MAX_PATH - 1] = 0;

    OPENFILENAMEW ofn = {};
    ofn.lStructSize    = sizeof(ofn);
    ofn.hwndOwner      = GetActiveWindow();
    ofn.lpstrFilter    = filter;
    ofn.nFilterIndex   = 1;
    ofn.lpstrFile      = fileBuf;
    ofn.nMaxFile       = MAX_PATH;
    ofn.lpstrTitle     = L"\x53e6\x5b58\x4e3a";
    ofn.lpstrDefExt    = L"png";
    ofn.Flags          = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST |
                         OFN_NOREADONLYRETURN | OFN_EXPLORER;

    if (!GetSaveFileNameW(&ofn)) {
        return false;
    }

    fs::path outPath{fileBuf};
    std::wstring outPathW = outPath.wstring();

    // 确定格式：优先 nFilterIndex，回退看扩展名
    Fmt fmt = Fmt::PNG;
    switch (ofn.nFilterIndex) {
        case 1: fmt = Fmt::PNG;  break;
        case 2: fmt = Fmt::JPEG; break;
        case 3: fmt = Fmt::WEBP; break;
        case 4: fmt = Fmt::BMP;  break;
        case 5: fmt = Fmt::TIFF; break;
        case 6: fmt = Fmt::GIF;  break;
        case 7: fmt = Fmt::TGA;  break;
        case 8: fmt = Fmt::PCX;  break;
        default: fmt = fmtFromExt(outPath.extension().string()); break;
    }

    // ---- 解码原始图片 ----
    PixelData pd = decodeFile(srcPath);
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
        v.showToast("解码失败");
        return false;
    }

    // ---- 编码 ----
    std::string errMsg;
    if (!doEncode(outPathW, pd.pixels->data(), pd.w, pd.h, fmt, g_config.jpegQuality, errMsg)) {
        DeleteFileW(outPathW.c_str());
        v.showToast("保存失败: " + errMsg);
        dbgPrint("[另存为] %s: %s\n", errMsg.c_str(), srcPath.c_str());
        return false;
    }

    std::string msg = "已保存: " + outPath.filename().string();
    v.showToast(msg);
    dbgPrint("[另存为] %s → %s (%dx%d)\n", srcPath.c_str(),
             outPath.string().c_str(), pd.w, pd.h);
    return true;

#else
    return false;
#endif
}
