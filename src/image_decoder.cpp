// ============================================================================
// fcc — 图像解码管线实现
// ============================================================================
#include "image_decoder.h"
#include "image_list.h"  // utf8ToPath
#include "log.h"
#include "plugins/fcc_plugin_api.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <cstdlib>

namespace fs = std::filesystem;

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

// stb_image（单头文件，此处实现）
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

// SVG 支持 via nanosvg（头文件库）
#define NANOSVG_IMPLEMENTATION
#include "nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvgrast.h"

// ============================================================================
// 辅助：读取文件字节（Windows 下 Unicode 安全）
// ============================================================================
static std::vector<unsigned char> readFileBytes(const std::string& path) {
    FILE* f = nullptr;
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen > 0) {
        std::wstring wpath(wlen, 0);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
        f = _wfopen(wpath.c_str(), L"rb");
    }
#else
    f = fopen(path.c_str(), "rb");
#endif
    if (!f) return {};
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsize <= 0) { fclose(f); return {}; }
    std::vector<unsigned char> data(fsize);
    size_t rd = fread(data.data(), 1, fsize, f);
    fclose(f);
    if (rd != (size_t)fsize) return {};
    return data;
}

// ============================================================================
// 动画 GIF 检查
// ============================================================================
bool isAnimatedGif(const std::string& path) {
    fs::path fp = utf8ToPath(path);
    std::string ext = fp.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    if (ext != ".gif") return false;
    // 将所有 GIF 视为潜在动画；视频播放器处理单帧情况
    return true;
}

// ============================================================================
// SVG 解码（nanosvg）
// ============================================================================
PixelData decodeSVG(const std::string& path) {
    PixelData result;
    NSVGimage* image = nsvgParseFromFile(path.c_str(), "px", 96.0f);
    if (!image) {
        dbgPrint("[解码] SVG 解析失败: %s\n", path.c_str());
        return result;
    }

    int w = (int)image->width;
    int h = (int)image->height;
    if (w <= 0 || h <= 0) { w = 1024; h = 1024; }
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;

    NSVGrasterizer* rast = nsvgCreateRasterizer();
    if (!rast) { nsvgDelete(image); return result; }

    auto pixels = std::make_shared<std::vector<uint8_t>>((size_t)w * h * 4, 0);
    nsvgRasterize(rast, image, 0, 0, 1.0f, pixels->data(), w, h, w * 4);

    nsvgDeleteRasterizer(rast);
    nsvgDelete(image);

    result.pixels = pixels;
    result.w = w;
    result.h = h;
    dbgPrint("[解码] SVG: %dx%d\n", w, h);
    return result;
}

// ============================================================================
// ICO 解码（Win32）
// ============================================================================
#ifdef _WIN32
PixelData decodeICO(const std::string& path) {
    PixelData result;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return result;
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);

    HICON hIcon = (HICON)LoadImageW(nullptr, wpath.c_str(), IMAGE_ICON, 0, 0,
                                     LR_LOADFROMFILE | LR_DEFAULTSIZE);
    if (!hIcon) {
        dbgPrint("[解码] ICO 加载失败: %s 错误=%lu\n", path.c_str(), GetLastError());
        return result;
    }

    ICONINFO ii = {};
    if (!GetIconInfo(hIcon, &ii)) {
        DestroyIcon(hIcon);
        return result;
    }

    BITMAP bm = {};
    GetObjectW(ii.hbmColor, sizeof(bm), &bm);
    int w = bm.bmWidth;
    int h = bm.bmHeight;

    if (w > 0 && h > 0 && ii.hbmColor) {
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h; // 自顶向下
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;

        auto pixels = std::make_shared<std::vector<uint8_t>>((size_t)w * h * 4, 0);
        HDC hdc = GetDC(nullptr);
        int rows = GetDIBits(hdc, ii.hbmColor, 0, h, pixels->data(), &bi, DIB_RGB_COLORS);
        ReleaseDC(nullptr, hdc);

        if (rows > 0) {
            // GetDIBits 返回 BGRA，转换为 RGBA
            for (size_t i = 0; i + 3 < pixels->size(); i += 4) {
                std::swap((*pixels)[i], (*pixels)[i + 2]); // B <-> R
            }
            result.pixels = pixels;
            result.w = w;
            result.h = h;
            dbgPrint("[解码] ICO: %dx%d\n", w, h);
        }
    }

    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    DestroyIcon(hIcon);
    return result;
}
#endif // _WIN32

// ============================================================================
// ffmpeg 管道解码（罕见格式：PCX, WebP, TIFF）
// ============================================================================
#ifdef _WIN32
PixelData decodeViaFfmpeg(const std::string& path) {
    PixelData result;

    std::wstring wpath(path.size(), 0);
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    wpath.resize(wlen - 1);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);

    // 探测尺寸
    std::wstring wprobe = L"ffprobe.exe -v error -select_streams v:0 -show_entries stream=width,height -of csv=p=0 \"" + wpath + L"\"";
    SECURITY_ATTRIBUTES sa = {}; sa.nLength = sizeof(sa); sa.bInheritHandle = TRUE;
    HANDLE hRd, hWr;
    CreatePipe(&hRd, &hWr, &sa, 0);
    SetHandleInformation(hRd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = {}; si.cb = sizeof(si); si.hStdOutput = hWr; si.dwFlags = STARTF_USESTDHANDLES;
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(nullptr, wprobe.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(hWr);
    if (!ok) { CloseHandle(hRd); return result; }

    char probeOut[4096] = {};
    DWORD rd;
    ReadFile(hRd, probeOut, sizeof(probeOut)-1, &rd, nullptr);
    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread); CloseHandle(hRd);

    int w = 0, h = 0;
    if (sscanf(probeOut, "%d,%d", &w, &h) < 2 || w <= 0 || h <= 0) return result;

    // 解码一帧
    std::wstring wffmpeg = L"ffmpeg.exe -i \"" + wpath + L"\" -vframes 1 -f rawvideo -pix_fmt rgba -loglevel error -";
    CreatePipe(&hRd, &hWr, &sa, 0);
    SetHandleInformation(hRd, HANDLE_FLAG_INHERIT, 0);
    si = {}; si.cb = sizeof(si); si.hStdOutput = hWr; si.dwFlags = STARTF_USESTDHANDLES;
    pi = {};
    ok = CreateProcessW(nullptr, wffmpeg.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(hWr);
    if (!ok) { CloseHandle(hRd); return result; }

    auto pixels = std::make_shared<std::vector<uint8_t>>((size_t)w * h * 4, 0);
    size_t need = (size_t)w * h * 4;
    size_t got = 0;
    while (got < need) {
        DWORD chunkRd;
        if (!ReadFile(hRd, pixels->data() + got, (DWORD)(need - got), &chunkRd, nullptr) || chunkRd == 0) break;
        got += chunkRd;
    }
    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread); CloseHandle(hRd);

    if (got == need) {
        result.pixels = pixels;
        result.w = w;
        result.h = h;
        dbgPrint("[解码] ffmpeg: %dx%d (%s)\n", w, h, path.c_str());
    }
    return result;
}
#endif // _WIN32

// ============================================================================
// Helper: try decoding via plugin
// ============================================================================
PixelData decodeViaPlugin(const std::string& path, const std::string& ext) {
    PixelData result;
    // Check if a file format plugin supports this extension
    extern const void* findPluginDecoder(const std::string& ext);
    auto* funcs = findPluginDecoder(ext);
    if (!funcs) return result;

    auto* ff = (const FccFileFormatPluginFuncs*)funcs;
    if (!ff->decode_image || !ff->free_pixels) return result;

    uint8_t* pixels = nullptr;
    int w = 0, h = 0, origW = 0, origH = 0;
    if (!ff->decode_image(path.c_str(), &pixels, &w, &h, &origW, &origH) || !pixels) {
        return result;
    }
    result.pixels = std::make_shared<std::vector<uint8_t>>(pixels, pixels + (size_t)w * h * 4);
    result.w = w;
    result.h = h;
    result.origW = origW > 0 ? origW : w;
    result.origH = origH > 0 ? origH : h;
    ff->free_pixels(pixels);
    dbgPrint("[解码] Plugin: %dx%d (%s)\n", w, h, path.c_str());
    return result;
}

// ============================================================================
// decodeFileDownsampled — 带尺寸上限的解码
// ============================================================================
PixelData decodeFileDownsampled(const std::string& path, int maxDim) {
    PixelData result;

    // 内嵌图片由 loadTextureSync 直接从内存处理，不走文件解码
    if (path.substr(0, 10) == "embedded:/")
        return result;

    fs::path fp = utf8ToPath(path);
    // 音视频不是可解码图: 禁止整文件读入 (粒子场景曾对 music currentSource 每帧重试)。
    // 视频缩略图由 thumbWorker 走 decodeViaFfmpeg，不经过此函数。
    if (ImageList::isMusicFile(fp) || ImageList::isVideoFile(fp))
        return result;

    std::string ext = fp.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

    // SVG/ICO/ffmpeg 格式：使用原始解码，origW/origH = w/h
    if (ext == ".svg") {
        result = decodeSVG(path);
        result.origW = result.w;
        result.origH = result.h;
        return result;
    }
#ifdef _WIN32
    if (ext == ".ico") {
        result = decodeICO(path);
        result.origW = result.w;
        result.origH = result.h;
        return result;
    }
    if (ext == ".pcx" || ext == ".webp" || ext == ".tiff" || ext == ".tif") {
        PixelData r = decodeViaFfmpeg(path);
        if (r.pixels) {
            r.origW = r.w;
            r.origH = r.h;
            return r;
        }
    }
    // Video files: extract first frame via ffmpeg
    if (ext == ".mp4" || ext == ".mkv" || ext == ".avi" || ext == ".mov" ||
        ext == ".wmv" || ext == ".flv" || ext == ".webm" || ext == ".m4v" ||
        ext == ".mpg" || ext == ".mpeg" || ext == ".ts" || ext == ".m2ts" ||
        ext == ".3gp" || ext == ".vob" || ext == ".ogv" || ext == ".mts")
    {
        PixelData r = decodeViaFfmpeg(path);
        if (r.pixels) {
            r.origW = r.w;
            r.origH = r.h;
            return r;
        }
    }
#endif

    // Try plugin-based decoder first (v4)
    result = decodeViaPlugin(path, ext);
    if (result.pixels) {
        // Apply downsampling if needed
        if (result.w > maxDim || result.h > maxDim) {
            // Plugin already decoded — we'd need to downsample here
            // For now, return as-is (plugin can handle maxDim in create_thumbnail)
        }
        return result;
    }

    auto fdata = readFileBytes(path);
    if (fdata.empty()) return result;

    // 先探测原始尺寸（用于追踪 origW/origH）
    int probedW = 0, probedH = 0, probedCh = 0;
    stbi_info_from_memory(fdata.data(), (int)fdata.size(), &probedW, &probedH, &probedCh);

    int w = 0, h = 0;
    unsigned char* rgbaData = nullptr;
    bool mustFreeStbi = false;
    bool didDownsample = false;

    // stb_image 解码（始终请求 RGBA）
    {
        int ch;
        rgbaData = stbi_load_from_memory(fdata.data(), (int)fdata.size(), &w, &h, &ch, 4);
        mustFreeStbi = rgbaData != nullptr;
    }

    // 降采样：如果图像尺寸超过 maxDim，用 box-filter 缩小
    if (rgbaData && (w > maxDim || h > maxDim)) {
        double scale = std::min((double)maxDim / w, (double)maxDim / h);
        int targetW = (int)(w * scale);
        int targetH = (int)(h * scale);
        if (targetW < 1) targetW = 1;
        if (targetH < 1) targetH = 1;

        unsigned char* downscaled = (unsigned char*)malloc((size_t)targetW * targetH * 4);
        if (downscaled) {
            // Box-filter（区域平均），适合缩小降采样
            for (int dy = 0; dy < targetH; dy++) {
                int srcY0 = (int)((double)dy / scale);
                int srcY1 = (int)((double)(dy + 1) / scale);
                if (srcY1 > h) srcY1 = h;
                if (srcY0 >= h) srcY0 = h - 1;
                for (int dx = 0; dx < targetW; dx++) {
                    int srcX0 = (int)((double)dx / scale);
                    int srcX1 = (int)((double)(dx + 1) / scale);
                    if (srcX1 > w) srcX1 = w;
                    if (srcX0 >= w) srcX0 = w - 1;
                    // 平均 srcX0..srcX1-1 × srcY0..srcY1-1
                    long long r = 0, g = 0, b = 0, a = 0;
                    int cnt = 0;
                    for (int sy = srcY0; sy < srcY1; sy++) {
                        for (int sx = srcX0; sx < srcX1; sx++) {
                            const unsigned char* p = rgbaData + (sy * w + sx) * 4;
                            r += p[0]; g += p[1]; b += p[2]; a += p[3];
                            cnt++;
                        }
                    }
                    if (cnt == 0) cnt = 1;
                    unsigned char* q = downscaled + (dy * targetW + dx) * 4;
                    q[0] = (unsigned char)(r / cnt);
                    q[1] = (unsigned char)(g / cnt);
                    q[2] = (unsigned char)(b / cnt);
                    q[3] = (unsigned char)(a / cnt);
                }
            }
            // 释放原始数据，用降采样后的替换
            if (mustFreeStbi) stbi_image_free(rgbaData);
            else free(rgbaData);
            rgbaData = downscaled;
            mustFreeStbi = false;
            w = targetW;
            h = targetH;
            didDownsample = true;
            dbgPrint("[解码] 降采样 -> %dx%d (%s)\n", w, h, path.c_str());
        }
    }
    if (!rgbaData) return result;

    result.pixels = std::make_shared<std::vector<uint8_t>>(rgbaData, rgbaData + (size_t)w * h * 4);
    result.w = w;
    result.h = h;
    // 原始尺寸：优先使用 stbi_info 探测值，否则使用解码尺寸
    result.origW = (probedW > 0) ? probedW : w;
    result.origH = (probedH > 0) ? probedH : h;
    result.downsampled = didDownsample;
    if (mustFreeStbi) stbi_image_free(rgbaData);
    else free(rgbaData);
    return result;
}

// ============================================================================
// decodeFile — 完整解码（无降采样）
// ============================================================================
PixelData decodeFile(const std::string& path) {
    PixelData result;
    fs::path fp = utf8ToPath(path);
    std::string ext = fp.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

    if (ext == ".svg") {
        result = decodeSVG(path);
        result.origW = result.w;
        result.origH = result.h;
        return result;
    }
#ifdef _WIN32
    if (ext == ".ico") {
        result = decodeICO(path);
        result.origW = result.w;
        result.origH = result.h;
        return result;
    }
    if (ext == ".pcx" || ext == ".webp" || ext == ".tiff" || ext == ".tif") {
        PixelData r = decodeViaFfmpeg(path);
        if (r.pixels) {
            r.origW = r.w;
            r.origH = r.h;
            return r;
        }
    }
#endif

    // Try plugin-based decoder first (v4)
    result = decodeViaPlugin(path, ext);
    if (result.pixels) return result;

    auto fdata = readFileBytes(path);
    if (fdata.empty()) return result;

    int w = 0, h = 0;
    unsigned char* rgbaData = nullptr;
    bool mustFreeStbi = false;

    {
        int ch;
        rgbaData = stbi_load_from_memory(fdata.data(), (int)fdata.size(), &w, &h, &ch, 4);
        mustFreeStbi = rgbaData != nullptr;
        if (rgbaData) dbgPrint("[解码] stb: %dx%d (%s)\n", w, h, path.c_str());
    }
    if (!rgbaData) return result;

    result.pixels = std::make_shared<std::vector<uint8_t>>(rgbaData, rgbaData + (size_t)w * h * 4);
    result.w = w;
    result.h = h;
    result.origW = w;
    result.origH = h;

    if (mustFreeStbi) stbi_image_free(rgbaData);
    else free(rgbaData);
    return result;
}
