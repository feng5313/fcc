// ============================================================================
// fcc — 图片另存为（格式转换）实现
// stb_image_write: PNG, JPEG, BMP, TGA（不依赖 ffmpeg）
// ============================================================================
#include "crt_safe.h"
#include "image_save.h"
#include "viewer.h"
#include "image_decoder.h"
#include "image_transform.h"
#include "config.h"
#include "file_write_guard.h"
#include "i18n.h"
#include "cursor_format.h"
#include "gif_player.h"
#include "log.h"
#include "main_dispatch.h"  // fcc::mainThreadPost(保存异步化完成回主线程)
#include "watchdog.h"       // selfBudget(同步转码预算窗口)

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>      // GetSaveFileNameW
#include "platform_win32.h"  // g_hwnd: 对话框owner(顶置模式不被主窗盖住)
#endif

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "vendored_stb_write.h"

// libwebp 编码
#include "webp/encode.h"
#include "webp/demux.h"
#include "webp/mux.h"
#include "fcp_format.h"
#include "compat.h"     // kFcpFormatVersion(FCP转码降级日志)
#include "avif_codec.h"
#include "psd_codec.h"    // PSD→FCP 图层保留转码(psd_sdk)
#include "webm_facade.h"
// audioc::AudioTrig / mixAudioToOpusTrack 由 webm_facade.h 提供(插件门面)
#include "plugins/plugin_host.h"  // plugins().findFileFormatPlugin(插件输出格式编码)

#include <filesystem>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <string>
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

// 将 UTF-8 字符串转为系统 ANSI(ACP/GBK) 编码
static std::string utf8ToAcp(const char* utf8, int len) {
    if (len <= 0) return {};
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, len, nullptr, 0);
    if (wlen <= 0) return std::string(utf8, len);
    std::wstring w(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8, len, w.data(), wlen);
    int alen = WideCharToMultiByte(CP_ACP, 0, w.c_str(), wlen, nullptr, 0, nullptr, nullptr);
    if (alen <= 0) return std::string(utf8, len);
    std::string a(alen, 0);
    WideCharToMultiByte(CP_ACP, 0, w.c_str(), wlen, a.data(), alen, nullptr, nullptr);
    return a;
}

// 主程序与命令行代理 fcc.exe(原 fcc_cli.exe)之间的管道协议统一为 UTF-8（ACP/UTF-8 混流无法
// 同时正确解码 → 乱码）。fcc_cli 端用 CP_UTF8 解码 + WriteConsoleW 显示,
// 任何控制台代码页下中文均正确；管道/文件重定向保持 UTF-8 字节。
// utf8ToAcp 供 dbgPrint（Visual Studio 输出窗等 ACP 消费者）使用。
// 真实控制台（含 AttachConsole 路径与 cmd 直接启动 GUI 的情形）用
// WriteConsoleW 直写 Unicode——不依赖控制台代码页（chcp 936/65001 均正确）；
// 管道/重定向路径不变（UTF-8 原始字节，fcc_cli 用 CP_UTF8 解码）。
static bool cliWriteConsoleW(HANDLE h, const char* buf, int n) {
    DWORD mode = 0;
    if (!h || h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode))
        return false; // not a real console
    int wlen = MultiByteToWideChar(CP_UTF8, 0, buf, n, nullptr, 0);
    if (wlen <= 0)
        return false;
    std::wstring w(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, buf, n, w.data(), wlen);
    DWORD written = 0;
    WriteConsoleW(h, w.data(), wlen, &written, nullptr);
    return true;
}

static void cliWriteUtf8(const char* buf, int n) {
    if (s_cliFd >= 0) {
        // AttachConsole 路径: fd 绑定的是 CONOUT$ 控制台句柄。
        // _write 走 CRT 的控制台翻译，其编码取决于当前控制台代码页
        // （GBK 下 UTF-8 中文必乱码）→ WriteConsoleW 直写 Unicode。
        HANDLE h = (HANDLE)_get_osfhandle(s_cliFd);
        if (cliWriteConsoleW(h, buf, n))
            return;
        // 非 CONOUT$（意外重定向）：直接写 UTF-8 字节
        _write(s_cliFd, buf, (unsigned)n);
        return;
    }
    // GUI 程序从 cmd 直接启动：stdout 即控制台句柄 → WriteConsoleW
    if (cliWriteConsoleW(GetStdHandle(STD_OUTPUT_HANDLE), buf, n))
        return;
    // 管道/磁盘：统一写 UTF-8 字节（管道协议）
    fwrite(buf, 1, (size_t)n, stdout);
    fflush(stdout);
}

// stdout 是否真实控制台 — 管道消费者(MSBuild 捕获自定义命令输出,
// 按 ACP/GBK 打回控制台)收到 UTF-8 中文必乱码; 调用方据此切换英文文案。
bool cliIsRealConsole() {
    DWORD mode = 0;
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    return h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode) != FALSE;
}

void cliPrint(const char* fmt, ...) {
    char buf[4096];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) return;
    cliWriteUtf8(buf, n);
}

// Called by plugins (via API) to write to console — bypasses ALL CRT entirely.
// on a real console handle use WriteConsoleW (Unicode direct write,
// renders correctly under ANY console code page); pipes/redirects keep
// receiving UTF-8 bytes (fcc_cli decodes them as UTF-8).
int consoleWrite(const char* data, int len) {
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) {
        if (cliWriteConsoleW(h, data, len))
            return len;
        DWORD written = 0;
        WriteFile(h, data, (DWORD)len, &written, NULL);
        return (int)written;
    }
    HANDLE hCon = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (hCon && hCon != INVALID_HANDLE_VALUE) {
        bool ok = cliWriteConsoleW(hCon, data, len);
        CloseHandle(hCon);
        if (ok)
            return len;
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
// 输出格式枚举（仅 stb_image_write 支持的编码格式）
// ============================================================================
enum class Fmt {
    PNG, JPEG, BMP, TGA, WebP, FCP, AVIF, WebM,
    CUR, ANI, XCUR, GIF, ICO,
    UNSUPPORTED,
};

// 从扩展名推断格式
static Fmt fmtFromExt(const std::string& ext) {
    std::string e = ext;
    std::transform(e.begin(), e.end(), e.begin(), ::tolower);
    if      (e == ".png")                  return Fmt::PNG;
    else if (e == ".jpg" || e == ".jpeg")  return Fmt::JPEG;
    else if (e == ".bmp")                  return Fmt::BMP;
    else if (e == ".tga")                  return Fmt::TGA;
    else if (e == ".webp")                 return Fmt::WebP;
    else if (e == ".avif")                 return Fmt::AVIF;
    else if (e == ".webm")                 return Fmt::WebM;
    else if (e == ".fcc")                  return Fmt::FCP;
    else if (e == ".cur")                  return Fmt::CUR;
    else if (e == ".ani")                  return Fmt::ANI;
    else if (e == ".xcur")                 return Fmt::XCUR;
    else if (e == ".gif")                  return Fmt::GIF;
    else if (e == ".ico")                  return Fmt::ICO;
    return Fmt::UNSUPPORTED;
}

// 可编码格式清单（错误提示/帮助用）
static const char* kEncodableFormats = "PNG/JPEG/BMP/TGA/WebP/AVIF/WebM/FCC/CUR/ANI/XCUR/GIF/ICO";

// ============================================================================
// fs::path → UTF-8 string：由 str_convert.h 提供
// (Windows: .string() returns ACP, not UTF-8)
// ============================================================================
#include "str_convert.h"
using namespace fcc;

// ============================================================================
// stb_image_write 回调
// ============================================================================
static void stbiWriteCallback(void* context, void* data, int size) {
    FILE* f = (FILE*)context;
    fwrite(data, 1, size, f);
}

// ============================================================================
// 核心编码函数（共享：GUI + CLI）
// 成功返回 true，失败返回 false（errMsg 填充错误信息）
// srcPathUtf8: 源图路径（FCP 嵌入 sidecar 元数据用，可空）
// ============================================================================

// gifenc 命名空间(定义在下方)前向声明 — doEncode 需调用 encodeGIF
namespace gifenc {
std::vector<uint8_t> encodeGIF(const std::vector<std::vector<uint8_t>>& frames,
                               const std::vector<int>& delaysMs, int w, int h);
}

static bool doEncode(const std::wstring& outPathW, const uint8_t* rgba,
                     int w, int h, Fmt fmt, int jpegQ, std::string& errMsg,
                     const std::string& srcPathUtf8 = "",
                     bool allowLayerTranscode = true) {
    if (fmt == Fmt::UNSUPPORTED) {
        errMsg = "不支持编码此格式（仅 PNG/JPEG/BMP/TGA/WebP/AVIF/WebM/FCC/CUR/ANI/XCUR/GIF/ICO）";
        return false;
    }

    // ICO 输出 (cursor::encodeICO, 单帧)
    // encodeICO 仅接受合规正方尺寸(16/24/32/48/64/128/256):
    // 非合规输入 → 等比缩放到最接近的合规尺寸再居中放到正方形画布(透明填充)
    if (fmt == Fmt::ICO) {
        static const int kIcoSizes[] = {16, 24, 32, 48, 64, 128, 256};
        int inW = w, inH = h;
        const uint8_t* srcPx = rgba;
        std::vector<uint8_t> scaled;
        bool squareValid = false;
        if (inW == inH) {
            for (int s : kIcoSizes)
                if (inW == s) { squareValid = true; break; }
        }
        if (!squareValid) {
            // 目标尺寸: 包含整个图的最小合规正方形(等比缩放, 长边=合规尺寸)
            int longSide = std::max(inW, inH);
            int target = 256;
            for (int s : kIcoSizes) {
                if (s >= longSide) { target = s; break; }
            }
            // 等比缩放 → 长边=target, 短边按比例(ico条目需正方形, 居中+透明填充)
            double scale = (double)target / longSide;
            int sw = std::max(1, (int)(inW * scale + 0.5));
            int sh = std::max(1, (int)(inH * scale + 0.5));
            auto scaledBuf = resizeRGBA(rgba, inW, inH, sw, sh);
            if (scaledBuf.empty()) { errMsg = "ICO 编码失败"; return false; }
            scaled.assign((size_t)target * target * 4, 0);
            int offX = (target - sw) / 2, offY = (target - sh) / 2;
            for (int y = 0; y < sh; y++)
                memcpy(scaled.data() + ((size_t)(offY + y) * target + offX) * 4,
                       scaledBuf.data() + (size_t)y * sw * 4, (size_t)sw * 4);
            srcPx = scaled.data();
            inW = inH = target;
        }
        cursor::CursorFrame frame;
        cursor::CursorImage img;
        img.rgba.assign(srcPx, srcPx + (size_t)inW * inH * 4);
        img.width = inW;
        img.height = inH;
        img.hotX = 0;
        img.hotY = 0;
        img.nominal = inW;
        frame.images.push_back(std::move(img));
        auto out = cursor::encodeICO(frame);
        if (out.empty()) { errMsg = "ICO 编码失败"; return false; }
        FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
        if (!f) { errMsg = "无法创建文件"; return false; }
        fwrite(out.data(), 1, out.size(), f);
        fclose(f);
        return true;
    }

    // GIF 输出 (gifenc 自研编码器, 单帧)
    if (fmt == Fmt::GIF) {
        std::vector<std::vector<uint8_t>> frames;
        frames.emplace_back(rgba, rgba + (size_t)w * h * 4);
        std::vector<int> delays;
        auto out = gifenc::encodeGIF(frames, delays, w, h);
        if (out.empty()) { errMsg = "GIF 编码失败"; return false; }
        FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
        if (!f) { errMsg = "无法创建文件"; return false; }
        fwrite(out.data(), 1, out.size(), f);
        fclose(f);
        return true;
    }

    // Cursor 格式编码 (CUR/ANI/XCUR)
    if (fmt == Fmt::CUR) {
        cursor::CursorFrame frame;
        cursor::CursorImage img;
        img.rgba.assign(rgba, rgba + (size_t)w * h * 4);
        img.width = w;
        img.height = h;
        img.hotX = w / 2;
        img.hotY = h / 2;
        img.nominal = w;
        frame.images.push_back(std::move(img));
        auto out = cursor::encodeCUR(frame);
        if (out.empty()) { errMsg = "CUR 编码失败"; return false; }
        FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
        if (!f) { errMsg = "无法创建文件"; return false; }
        fwrite(out.data(), 1, out.size(), f);
        fclose(f);
        return true;
    }
    if (fmt == Fmt::XCUR) {
        cursor::CursorFrame frame;
        cursor::CursorImage img;
        img.rgba.assign(rgba, rgba + (size_t)w * h * 4);
        img.width = w;
        img.height = h;
        img.hotX = w / 2;
        img.hotY = h / 2;
        img.nominal = w;
        frame.images.push_back(std::move(img));
        std::vector<cursor::CursorFrame> frames;
        frames.push_back(std::move(frame));
        auto out = cursor::encodeXCursor(frames);
        if (out.empty()) { errMsg = "XCursor 编码失败"; return false; }
        FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
        if (!f) { errMsg = "无法创建文件"; return false; }
        fwrite(out.data(), 1, out.size(), f);
        fclose(f);
        return true;
    }

    // WebP 使用 libwebp 编码，不走 stb_image_write
    if (fmt == Fmt::WebP) {
        float quality = (jpegQ > 0) ? (float)jpegQ : 90.0f;
        uint8_t* webpOutput = nullptr;
        size_t webpSize = WebPEncodeRGBA(rgba, w, h, w * 4, quality, &webpOutput);
        if (webpSize == 0 || !webpOutput) {
            errMsg = "libwebp 编码失败";
            return false;
        }
        FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
        if (!f) {
            WebPFree(webpOutput);
            errMsg = "无法创建文件";
            return false;
        }
        fwrite(webpOutput, 1, webpSize, f);
        fclose(f);
        WebPFree(webpOutput);
        return true;
    }

    // AVIF 使用 libavif+libaom 编码 (quality 由 jpegQ 映射)
    if (fmt == Fmt::AVIF) {
        int quality = (jpegQ > 0) ? jpegQ : 90;
        auto avifBytes = avifc::encodeRGBA(rgba, w, h, quality, false, 6);
        if (avifBytes.empty()) {
            errMsg = "libavif 编码失败";
            return false;
        }
        FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
        if (!f) {
            errMsg = "无法创建文件";
            return false;
        }
        fwrite(avifBytes.data(), 1, avifBytes.size(), f);
        fclose(f);
        return true;
    }

    // FCP: fcc多层容器格式
    if (fmt == Fmt::FCP) {
        // 源为 ORA/FCP 多层文件 → 图层保留转码（不压扁多层结构:
        // mask/curve/curve-text/offset/opacity/visibility/locked/curves全保留）
        std::string srcExt = srcPathUtf8;
        auto sdot = srcExt.find_last_of('.');
        if (sdot != std::string::npos) {
            srcExt = srcExt.substr(sdot);
            std::transform(srcExt.begin(), srcExt.end(), srcExt.begin(), ::tolower);
        }
        const bool srcIsPsd = (srcExt == ".psd" || srcExt == ".psb");
        if ((srcExt == ".ora" || srcExt == ".fcc" || srcIsPsd) && allowLayerTranscode) {
            fcp::FcpDocument doc;
            bool layeredOk = false;
            if (srcIsPsd) {
                // PSD → FCP 图层保留转码(psd_sdk: 图层/透明度/可见性/像素蒙版)
                std::vector<uint8_t> fdata = readFileBytes(srcPathUtf8);
                psdc::PsdLayerDocument pdoc;
                if (psdc::loadPsdLayers(fdata.data(), fdata.size(), pdoc, nullptr))
                    layeredOk = psdc::psdToFcpDocument(pdoc, doc);
            } else {
                layeredOk = fcp::loadOraOrFcp(srcPathUtf8, doc) && doc.loaded &&
                            !doc.layers.empty();
            }
            if (layeredOk) {
                // 源为更高格式版本的 fcc → 转码为当前版本写出（新建文件,
                // 原文件不动）；日志声明降级事实（未来版本特性可能无法保留）
                if (doc.formatVersion > compat::kFcpFormatVersion)
                    dbgPrint("[FCP转码] 注意: 源 fcc_version=%d 高于本版 %d, "
                             "转码为当前版本(未来版本数据可能丢失): %s\n",
                             doc.formatVersion, compat::kFcpFormatVersion,
                             srcPathUtf8.c_str());
                std::string outUtf8 = pathToUtf8(fs::path(outPathW));
                // 元数据条目(文本/二进制/音频)随图层一并保留转码;
                // (#3036) 撤销/重做历史条目随转码保留(容器内.fcc.history.json)
                if (fcp::saveFcpFile(outUtf8, doc.canvasW, doc.canvasH, doc.layers,
                                     doc.metadataJson, 95.f, nullptr, doc.metadataItems,
                                     -1.f, nullptr, doc.historyJson)) {
                    dbgPrint("[FCP转码] 图层保留转码成功: %zu层\n", doc.layers.size());
                    return true;
                }
                dbgPrint("[FCP转码] 警告: 图层保留转码失败, 回退合并单层\n");
            } else {
                dbgPrint("[FCP转码] 警告: 多层源解析失败, 回退合并单层\n");
            }
        }
        // 非多层源(或转码失败): 单帧=单层
        std::vector<fcp::FcpLayerInfo> layers(1);
        layers[0].name = "layer0";
        layers[0].fccType = "normal";
        layers[0].w = w;
        layers[0].h = h;
        layers[0].rgba.assign(rgba, rgba + (size_t)w * h * 4);
        // 嵌入源图sidecar元数据(若存在); (#3036) .fcc源→容器内部元数据
        std::string meta = fcp::readEffectiveFccJson(srcPathUtf8);
        if (!fcp::saveFcpFile(pathToUtf8(fs::path(outPathW)), w, h, layers, meta)) {
            errMsg = "FCP 编码失败";
            return false;
        }
        return true;
    }

    FileWriteGuard writeGuard;
    bool ok = false;
    int comp = 4;

    FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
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
        default:
            break;
    }
    fclose(f);
    if (!ok) errMsg = "stb_image_write 编码失败";
    return ok;
}

// ============================================================================
// GIF89a 编码器（自研，无外部依赖）
// - 中值切割量化 → 最长256色调色板（局部调色板逐帧）
// - Bayer 4x4 抖动扩散量化误差（视觉质量接近 libwebp 无损转GIF）
// - 多帧: Graphic Control Extension(透明+延迟) + NETSCAPE2.0 无限循环
// - LZW 变长码压缩（GIF标准 12bit max code）
// ============================================================================
#include <map>

namespace gifenc {

struct ByteWriter {
    std::vector<uint8_t> buf;
    void u8(uint8_t v) { buf.push_back(v); }
    void u16le(uint16_t v) { buf.push_back((uint8_t)(v & 0xFF)); buf.push_back((uint8_t)(v >> 8)); }
    void bytes(const void* p, size_t n) {
        const uint8_t* b = (const uint8_t*)p;
        buf.insert(buf.end(), b, b + n);
    }
};

// ---- 中值切割量化: 像素(RGB) → ≤256色调色板 ----
static void medianCutPalette(const std::vector<uint8_t>& rgb /*w*h*3*/,
                             std::vector<uint8_t>& palette /*≤256*3*/) {
    struct Box {
        int begin = 0, end = 0;          // [begin,end) 索引范围
        int channel = 0;                 // 分割通道
    };
    // 索引数组: rgb中像素序号
    size_t pxCount = rgb.size() / 3;
    std::vector<int> indices(pxCount);
    for (size_t i = 0; i < pxCount; i++) indices[i] = (int)i;

    auto channelRange = [&](int begin, int end, int c, int& lo, int& hi) {
        lo = 255; hi = 0;
        for (int i = begin; i < end; i++) {
            int v = rgb[(size_t)indices[i] * 3 + c];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
    };

    std::vector<Box> boxes;
    Box b0; b0.begin = 0; b0.end = (int)pxCount;
    // 初始通道=最大范围
    {
        int bestC = 0; long bestSpan = -1;
        for (int c = 0; c < 3; c++) {
            int lo, hi; channelRange(b0.begin, b0.end, c, lo, hi);
            if ((long)hi - lo > bestSpan) { bestSpan = hi - lo; bestC = c; }
        }
        b0.channel = bestC;
    }
    boxes.push_back(b0);

    // 持续分割直到256盒或无法再分
    while (boxes.size() < 256) {
        // 找可分(含≥2像素)且范围最大的盒
        int bestBox = -1; long bestSpan = 0; int bestC = 0;
        for (size_t bi = 0; bi < boxes.size(); bi++) {
            Box& bx = boxes[bi];
            if (bx.end - bx.begin < 2) continue;
            int lo, hi; channelRange(bx.begin, bx.end, bx.channel, lo, hi);
            long span = (long)hi - lo;
            if (span > bestSpan) { bestSpan = span; bestBox = (int)bi; bestC = bx.channel; }
        }
        if (bestBox < 0 || bestSpan == 0) break;
        Box& bx = boxes[bestBox];
        // 按bestC通道值排序盒内索引（稳定排序足够）
        int begin = bx.begin, end = bx.end, c = bestC;
        std::sort(indices.begin() + begin, indices.begin() + end,
                  [&](int a, int b2) {
                      return rgb[(size_t)a * 3 + c] < rgb[(size_t)b2 * 3 + c];
                  });
        // 中位数分割
        int mid = begin + (end - begin) / 2;
        Box left, right;
        left.begin = begin; left.end = mid;
        right.begin = mid; right.end = end;
        for (Box* nb : { &left, &right }) {
            int bc = 0; long bs = -1;
            for (int cc = 0; cc < 3; cc++) {
                int lo, hi; channelRange(nb->begin, nb->end, cc, lo, hi);
                if ((long)hi - lo > bs) { bs = hi - lo; bc = cc; }
            }
            nb->channel = bc;
        }
        boxes[bestBox] = left;
        boxes.push_back(right);
    }

    // 每盒取均值 → 调色板
    palette.clear();
    palette.reserve(boxes.size() * 3);
    for (auto& bx : boxes) {
        long r = 0, g = 0, bl = 0;
        int n = bx.end - bx.begin;
        if (n <= 0) n = 1;
        for (int i = bx.begin; i < bx.end; i++) {
            r += rgb[(size_t)indices[i] * 3 + 0];
            g += rgb[(size_t)indices[i] * 3 + 1];
            bl += rgb[(size_t)indices[i] * 3 + 2];
        }
        palette.push_back((uint8_t)(r / n));
        palette.push_back((uint8_t)(g / n));
        palette.push_back((uint8_t)(bl / n));
    }
}

// ---- 调色板查找（带Bayer 4x4抖动偏移） ----
static int nearestColor(const std::vector<uint8_t>& pal,
                        int r, int g, int b) {
    int best = 0;
    long bestD = 0x7FFFFFFF;
    size_t n = pal.size() / 3;
    for (size_t i = 0; i < n; i++) {
        long dr = (long)r - pal[i * 3 + 0];
        long dg = (long)g - pal[i * 3 + 1];
        long db = (long)b - pal[i * 3 + 2];
        long d = dr * dr + dg * dg + db * db;
        if (d < bestD) { bestD = d; best = (int)i; }
    }
    return best;
}

static const int kBayer4[4][4] = {
    { 0,  8,  2, 10 },
    { 12, 4, 14,  6 },
    { 3, 11,  1,  9 },
    { 15, 7, 13,  5 },
};

// ---- GIF LZW 编码（max_code=12bit, 变长码, clear/end码） ----
// 字典: key=(prefix_code<<8)|next_pixel → code; prefix<4096, 像素<256,
// 用 4096×256 直接寻址数组 O(1) 查表(旧 std::map 平衡树每像素 O(log n))。
// gen 代数戳: clear 码重置 O(1) 失效全表(免 4MB fill)。
namespace {
struct LzwDict {
    std::vector<int32_t> code;       // 表项: -1=无效
    std::vector<uint32_t> gen;       // 代数戳
    uint32_t curGen = 0;
    void ensure() {
        if (code.empty()) {
            code.assign((size_t)4096 << 8, -1);
            gen.assign((size_t)4096 << 8, 0);
        }
    }
    void reset() { ++curGen; }       // O(1) clear 重置
    int find(int prefix, int px) const {
        size_t i = ((size_t)prefix << 8) | (uint8_t)px;
        return gen[i] == curGen ? code[i] : -1;
    }
    void insert(int prefix, int px, int c) {
        size_t i = ((size_t)prefix << 8) | (uint8_t)px;
        code[i] = (int32_t)c;
        gen[i] = curGen;
    }
};
}  // namespace

static void lzwEncode(const std::vector<uint8_t>& indices, int paletteBits,
                      std::vector<uint8_t>& out) {
    int clearCode = 1 << paletteBits;
    int endCode = clearCode + 1;
    LzwDict dict;
    dict.ensure();
    // 注: 旧实现的 {-1,i}→i 单像素串条目从未被查询(cur 恒为有效码≥0), 不再建立
    auto resetDict = [&](int& codeSize, int& nextCode) {
        dict.reset();
        codeSize = paletteBits + 1;
        nextCode = endCode + 1;
    };

    struct BitWriter {
        std::vector<uint8_t>& out;
        uint32_t acc = 0;
        int nBits = 0;
        BitWriter(std::vector<uint8_t>& o) : out(o) {}
        void put(int code, int size) {
            acc |= (uint32_t)code << nBits;
            nBits += size;
            while (nBits >= 8) {
                out.push_back((uint8_t)(acc & 0xFF));
                acc >>= 8;
                nBits -= 8;
            }
        }
        void flush() {
            if (nBits > 0) {
                out.push_back((uint8_t)(acc & 0xFF));
                acc = 0; nBits = 0;
            }
        }
    } bw(out);

    if (indices.empty()) { bw.put(endCode, paletteBits + 1); bw.flush(); return; }

    int codeSize = 0, nextCode = 0;
    resetDict(codeSize, nextCode);
    bw.put(clearCode, codeSize);

    int cur = indices[0];
    for (size_t i = 1; i < indices.size(); i++) {
        int k = indices[i];
        int found = dict.find(cur, k);
        if (found >= 0) {
            cur = found;
        } else {
            bw.put(cur, codeSize);
            // 扩码
            if (nextCode == (1 << codeSize)) {
                if (codeSize < 12) codeSize++;
            }
            if (nextCode >= 4096) {
                bw.put(clearCode, codeSize);
                resetDict(codeSize, nextCode);
            } else {
                dict.insert(cur, k, nextCode++);
            }
            cur = k;
        }
        // 扩码时机: nextCode超过当前码长可表示范围时（输出下一码前）
        if (nextCode == (1 << codeSize) + 1) {
            // 已越过: 下一码需 codeSize+1 位
        }
    }
    bw.put(cur, codeSize);
    bw.put(endCode, codeSize);
    bw.flush();
}

// 帧像素量化（Bayer抖动）→ 索引
// palCache: 调色板专属最近色缓存(32768项, -1未填), 由调用方按调色板生命周期持有
static void quantizeFrame(const uint8_t* rgba, int w, int h,
                          const std::vector<uint8_t>& pal,
                          uint8_t transparentIdx, bool hasTransparent,
                          std::vector<uint8_t>& indices,
                          std::vector<int16_t>& palCache) {
    indices.resize((size_t)w * h);
    palCache.assign(32 * 32 * 32, -1);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            size_t off = (size_t)y * w + x;
            const uint8_t* p = rgba + off * 4;
            if (hasTransparent && p[3] < 128) {
                indices[off] = transparentIdx;
                continue;
            }
            int d = kBayer4[y & 3][x & 3] - 8; // -8..7
            int r = std::clamp(p[0] + d, 0, 255) >> 3;
            int g = std::clamp(p[1] + d, 0, 255) >> 3;
            int b = std::clamp(p[2] + d, 0, 255) >> 3;
            int16_t& slot = palCache[(size_t)(r << 10) | (g << 5) | b];
            if (slot < 0) {
                int rr = std::clamp(p[0] + d, 0, 255);
                int gg = std::clamp(p[1] + d, 0, 255);
                int bb = std::clamp(p[2] + d, 0, 255);
                slot = (int16_t)nearestColor(pal, rr, gg, bb);
            }
            indices[off] = (uint8_t)slot;
        }
    }
}

// ---- GIF 帧 → GIF89a 字节 ----
/// 单帧/多帧 RGBA → GIF89a 字节
/// frames: 每帧 w*h*4；delaysMs: 帧延迟(仅多帧有意义)
static std::vector<uint8_t> encodeGIF(
        const std::vector<std::vector<uint8_t>>& frames,
        const std::vector<int>& delaysMs, int w, int h) {
    if (frames.empty() || w <= 0 || h <= 0) return {};

    // ---- 全动画统一量化: 收集全部帧像素 → 单一全局调色板 ----
    // (避免逐帧局部调色板带来的色彩跳变; ≤256色)
    std::vector<uint8_t> rgbAll;
    bool anyTransparent = false;
    size_t totalPx = (size_t)w * h * frames.size();
    if (totalPx > 4'000'000) {
        // 巨量像素: 均匀抽样 ≤1.3M 像素量化（质量几乎无损，内存可控）
        size_t step = totalPx / 1'300'000 + 1;
        size_t cnt = 0;
        rgbAll.reserve((totalPx / step + 1) * 3);
        for (auto& fr : frames) {
            for (size_t i = 0; i < (size_t)w * h; i += step) {
                const uint8_t* p = fr.data() + i * 4;
                if (p[3] < 128) { anyTransparent = true; continue; }
                rgbAll.push_back(p[0]); rgbAll.push_back(p[1]); rgbAll.push_back(p[2]);
                if (++cnt >= 1'300'000) break;
            }
        }
    } else {
        rgbAll.reserve(totalPx * 3);
        for (auto& fr : frames) {
            for (size_t i = 0; i < (size_t)w * h; i++) {
                const uint8_t* p = fr.data() + i * 4;
                if (p[3] < 128) { anyTransparent = true; continue; }
                rgbAll.push_back(p[0]); rgbAll.push_back(p[1]); rgbAll.push_back(p[2]);
            }
        }
    }
    std::vector<uint8_t> pal;
    if (!rgbAll.empty())
        medianCutPalette(rgbAll, pal);
    if (pal.size() < 3) {
        pal = { 0, 0, 0, 255, 255, 255 };
    }

    // 透明槽: 保留调色板末位(或追加)为透明索引
    uint8_t transparentIdx = 0;
    bool hasTransparent = anyTransparent;
    if (hasTransparent) {
        size_t n = pal.size() / 3;
        if (n < 256) {
            pal.push_back(0); pal.push_back(0); pal.push_back(0);
            transparentIdx = (uint8_t)(pal.size() / 3 - 1);
        } else {
            transparentIdx = (uint8_t)(n - 1); // 复用末位
        }
    }

    // 调色板尺寸 → 2^n
    size_t nColors = pal.size() / 3;
    int paletteBits = 1;
    while ((1 << paletteBits) < (int)nColors) paletteBits++;
    if (paletteBits < 1) paletteBits = 1;
    if (paletteBits > 8) paletteBits = 8;

    ByteWriter wOut;
    // Header
    wOut.bytes("GIF89a", 6);
    // Logical Screen Descriptor (全局调色板标志=1, 尺寸=paletteBits)
    wOut.u16le((uint16_t)w);
    wOut.u16le((uint16_t)h);
    wOut.u8((uint8_t)(0x80 | ((paletteBits - 1) << 4) | (paletteBits - 1)));
    wOut.u8(0);  // 背景色索引(0)
    wOut.u8(0);  // 像素纵横比
    // Global Color Table
    int gctSize = 1 << paletteBits;
    for (int i = 0; i < gctSize; i++) {
        if ((size_t)i < nColors) {
            wOut.u8(pal[i * 3 + 0]); wOut.u8(pal[i * 3 + 1]); wOut.u8(pal[i * 3 + 2]);
        } else {
            wOut.u8(0); wOut.u8(0); wOut.u8(0);
        }
    }

    bool multi = frames.size() > 1;
    // NETSCAPE 循环扩展(仅多帧)
    if (multi) {
        wOut.u8(0x21); wOut.u8(0xFF);
        wOut.u8(11); wOut.bytes("NETSCAPE2.0", 11);
        wOut.u8(3); wOut.u8(1);
        wOut.u16le(0); // 0 = 无限循环
        wOut.u8(0);
    }

    std::vector<int16_t> palCache; // 单一全局调色板 → 帧间复用最近色缓存
    for (size_t fi = 0; fi < frames.size(); fi++) {
        // Graphic Control Extension
        wOut.u8(0x21); wOut.u8(0xF9);
        wOut.u8(4);
        // flags: disposal=1(不处置), 透明标志, 延迟
        uint8_t gceFlags = 0x04; // disposal=1
        if (hasTransparent) gceFlags |= 0x01;
        wOut.u8(gceFlags);
        int delay = (multi && delaysMs.size() > fi && delaysMs[fi] > 0) ? delaysMs[fi] : 100;
        wOut.u16le((uint16_t)(delay / 10)); // 1/100秒
        wOut.u8(transparentIdx);
        wOut.u8(0);

        // Image Descriptor
        wOut.u8(0x2C);
        wOut.u16le(0); wOut.u16le(0);
        wOut.u16le((uint16_t)w); wOut.u16le((uint16_t)h);
        wOut.u8(0); // 无局部调色板/无交错

        // 像素数据: LZW min code size 字节 + 压缩子块链
        std::vector<uint8_t> indices;
        quantizeFrame(frames[fi].data(), w, h, pal, transparentIdx,
                      hasTransparent, indices, palCache);
        std::vector<uint8_t> lzw;
        lzwEncode(indices, paletteBits, lzw);
        wOut.u8((uint8_t)paletteBits); // LZW minimum code size
        size_t pos = 0;
        while (pos < lzw.size()) {
            size_t n2 = std::min<size_t>(255, lzw.size() - pos);
            wOut.u8((uint8_t)n2);
            wOut.bytes(lzw.data() + pos, n2);
            pos += n2;
        }
        wOut.u8(0);
    }

    wOut.u8(0x3B); // Trailer
    return std::move(wOut.buf);
}

} // namespace gifenc

// ============================================================================
// encodeGifBytes — GIF89a 编码出口(编辑模式另存为 GIF 用, 帧序列或单帧)
// ============================================================================
std::vector<uint8_t> encodeGifBytes(const std::vector<std::vector<uint8_t>>& frames,
                                    const std::vector<int>& delaysMs, int w, int h) {
    if (frames.empty() || w <= 0 || h <= 0) return {};
    return gifenc::encodeGIF(frames, delaysMs, w, h);
}

// ============================================================================
// 动画帧收集器：从动画源（GIF/ANI）读取所有 RGBA 帧 + 延迟
// ============================================================================
struct AnimFrameSet {
    std::vector<std::vector<uint8_t>> frames;
    std::vector<int> delaysMs;
    int w = 0, h = 0;
};

static bool extractAnimFrames(const std::string& srcPath, AnimFrameSet& out) {
    fs::path srcFs = utf8ToPath(srcPath);
    std::string ext = srcFs.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

    if (ext == ".gif") {
        GifPlayer gp;
        if (!gp.load(srcPath)) return false;
        if (!gp.isLoaded() || !gp.isAnimated()) return false;
        out.w = gp.getWidth();
        out.h = gp.getHeight();
        std::vector<const uint8_t*> framePtrs;
        std::vector<int> delays;
        int n = gp.getAllFrames(framePtrs, delays);
        if (n == 0) return false;
        for (int i = 0; i < n; i++) {
            out.frames.push_back(std::vector<uint8_t>(
                framePtrs[i], framePtrs[i] + (size_t)out.w * out.h * 4));
            out.delaysMs.push_back(delays[i] > 0 ? delays[i] : 100);
        }
        return !out.frames.empty();
    } else if (ext == ".ani") {
        auto bytes = readFileBytes(srcPath);
        if (bytes.empty()) return false;
        std::vector<cursor::CursorFrame> cframes;
        if (!cursor::decodeANI(bytes.data(), bytes.size(), cframes)) return false;
        for (auto& cf : cframes) {
            if (cf.images.empty()) continue;
            const auto& img = cf.images[0];
            if (out.w == 0) { out.w = img.width; out.h = img.height; }
            out.frames.push_back(img.rgba);
            out.delaysMs.push_back((int)(cf.delay * 1000 + 0.5));
        }
        return !out.frames.empty();
    }
    return false;
}

// ============================================================================
// Animated WebP 编码（多帧 RGBA → Animated WebP 文件）
// ============================================================================
static bool encodeAnimatedWebP(const std::wstring& outPathW,
                               const AnimFrameSet& anim, int quality,
                               std::string& errMsg) {
    if (anim.frames.empty() || anim.w <= 0 || anim.h <= 0) {
        errMsg = "空动画帧集";
        return false;
    }
    WebPAnimEncoderOptions encOptions;
    WebPAnimEncoderOptionsInit(&encOptions);
    encOptions.minimize_size = 1;
    WebPAnimEncoder* enc = WebPAnimEncoderNew(anim.w, anim.h, &encOptions);
    if (!enc) { errMsg = "WebPAnimEncoderNew 失败"; return false; }

    int timestampMs = 0;
    for (size_t i = 0; i < anim.frames.size(); i++) {
        WebPConfig config;
        WebPConfigInit(&config);
        config.lossless = 0;
        config.quality = (float)quality;

        WebPPicture pic;
        WebPPictureInit(&pic);
        pic.use_argb = 1;
        pic.width = anim.w;
        pic.height = anim.h;
        if (!WebPPictureImportRGBA(&pic, anim.frames[i].data(), anim.w * 4)) {
            errMsg = "WebPPictureImportRGBA 失败";
            WebPAnimEncoderDelete(enc);
            return false;
        }
        if (!WebPAnimEncoderAdd(enc, &pic, timestampMs, &config)) {
            errMsg = std::string("WebPAnimEncoderAdd 失败: ") + WebPAnimEncoderGetError(enc);
            WebPPictureFree(&pic);
            WebPAnimEncoderDelete(enc);
            return false;
        }
        WebPPictureFree(&pic);
        timestampMs += (anim.delaysMs.size() > i) ? anim.delaysMs[i] : 100;
    }
    if (!WebPAnimEncoderAdd(enc, nullptr, timestampMs, nullptr)) {
        errMsg = "WebPAnimEncoderAdd(null) 失败";
        WebPAnimEncoderDelete(enc);
        return false;
    }
    WebPData webpData;
    WebPDataInit(&webpData);
    if (!WebPAnimEncoderAssemble(enc, &webpData)) {
        errMsg = "WebPAnimEncoderAssemble 失败";
        WebPAnimEncoderDelete(enc);
        return false;
    }
    FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
    if (!f) {
        errMsg = "无法创建文件";
        WebPAnimEncoderDelete(enc);
        WebPDataClear(&webpData);
        return false;
    }
    fwrite(webpData.bytes, 1, webpData.size, f);
    fclose(f);
    WebPAnimEncoderDelete(enc);
    WebPDataClear(&webpData);
    return true;
}


// ============================================================================
// convertImageEx — 命令行无 UI 转换（可带逐帧像素变换）
// frameTransform: 可选帧变换（resize/rotate）；输入帧 RGBA+w/h，输出变换后
// 像素与新尺寸。静态源与动画源每帧都会经过该变换。
// 帧尺寸不一致时由变换保证一致（同一源尺寸→同一目标尺寸）。
// ============================================================================
bool convertImageEx(const std::string& srcPath, const std::string& dstPath,
                    int jpegQuality, const FrameTransformFn& frameTransform) {
    fs::path srcFs = utf8ToPath(srcPath);
    fs::path dstFs = utf8ToPath(dstPath);

    if (!fs::exists(srcFs)) {
        cliPrint(_("错误: 源文件不存在: %s\n"), srcPath.c_str());
        return false;
    }

    Fmt fmt = fmtFromExt(dstFs.extension().string());
    // 插件输出格式自动识别: 内置不识别的扩展名查文件登记插件(encode_image)
    const FccFileFormatPluginFuncs* pluginEnc = nullptr;
    if (fmt == Fmt::UNSUPPORTED) {
        pluginEnc = plugins().findFileFormatPlugin(dstFs.extension().string().c_str());
        if (!pluginEnc || !pluginEnc->encode_image) {
            cliPrint(_("错误: 不支持编码此格式（仅 %s）: %s\n"), kEncodableFormats, dstPath.c_str());
            return false;
        }
    }
    int q = (jpegQuality > 0) ? jpegQuality : g_config.jpegQuality;

    cliPrint(_("转换: %s → %s\n"), srcPath.c_str(), dstPath.c_str());

    // 逐帧变换便捷包装: 成功时写入 out 像素+尺寸；失败打印错误并返回 false
    auto applyTransform = [&](const uint8_t* rgba, int w, int h,
                              std::vector<uint8_t>& out, int& outW, int& outH) -> bool {
        if (!frameTransform) {
            // 恒等（直接引用输入，不拷贝）
            outW = w; outH = h;
            return true; // out 由调用方处理（保持空=未变换）
        }
        if (!frameTransform(rgba, w, h, out, outW, outH)) {
            cliPrint(_("错误: 帧变换失败\n"));
            return false;
        }
        return true;
    };


    // 插件输出格式(单帧): 动画源取首帧(decodeFile静态解码), 与内置静态输出语义一致
    if (fmt == Fmt::UNSUPPORTED) {
        PixelData pd = decodeFile(srcPath);
        if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
            cliPrint(_("错误: 解码失败: %s\n"), srcPath.c_str());
            return false;
        }
        std::vector<uint8_t> tf;
        int ow = 0, oh = 0;
        if (!applyTransform(pd.pixels->data(), pd.w, pd.h, tf, ow, oh)) return false;
        const uint8_t* px = tf.empty() ? pd.pixels->data() : tf.data();
        int W = ow > 0 ? ow : pd.w, H = oh > 0 ? oh : pd.h;
        if (!tf.empty())
            cliPrint(_("  解码完成: %dx%d → %dx%d\n"), pd.w, pd.h, ow, oh);
        else
            cliPrint(_("  解码完成: %dx%d\n"), pd.w, pd.h);
        if (!pluginEnc->encode_image(dstPath.c_str(), px, W, H, q)) {
            cliPrint(_("错误: 插件编码失败: %s\n"), dstPath.c_str());
            return false;
        }
        auto sz = fs::file_size(dstFs);
        cliPrint(_("  编码完成: %s (%lld bytes, 插件格式)\n"), dstPath.c_str(), (long long)sz);
        cliPrint("OK\n");
        return true;
    }

    // ANI 输出：从任意源读取帧（动画源全帧/静态源单帧）
    if (fmt == Fmt::ANI) {
        std::vector<cursor::CursorFrame> frames;
        std::vector<AnimFrameData> srcFrames;
        bool haveAnim = decodeAnimatedFrames(srcPath, srcFrames) && !srcFrames.empty() &&
                        srcFrames[0].w > 0 && srcFrames[0].h > 0;
        if (!haveAnim) {
            // 静态源: 单帧
            PixelData pd = decodeFile(srcPath);
            if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
                cliPrint(_("错误: 解码失败: %s\n"), srcPath.c_str());
                return false;
            }
            AnimFrameData fd;
            fd.w = pd.w;
            fd.h = pd.h;
            fd.delay = 0.1;
            fd.rgba.assign(pd.pixels->begin(), pd.pixels->end());
            srcFrames.push_back(std::move(fd));
        }
        for (auto& sf : srcFrames) {
            std::vector<uint8_t> tf;
            int ow = 0, oh = 0;
            if (!applyTransform(sf.rgba.data(), sf.w, sf.h, tf, ow, oh)) return false;
            const uint8_t* px = tf.empty() ? sf.rgba.data() : tf.data();
            cursor::CursorFrame cf;
            cursor::CursorImage ci;
            ci.rgba.assign(px, px + (size_t)ow * oh * 4);
            ci.width = ow;
            ci.height = oh;
            ci.hotX = ow / 2;
            ci.hotY = oh / 2;
            ci.nominal = ow;
            cf.images.push_back(std::move(ci));
            cf.delay = sf.delay > 0 ? sf.delay : 0.1;
            frames.push_back(std::move(cf));
        }

        cliPrint(_("  解码完成: %d帧 %dx%d\n"), (int)frames.size(),
                 frames[0].images[0].width, frames[0].images[0].height);

        auto out = cursor::encodeANI(frames);
        if (out.empty()) {
            cliPrint(_("错误: ANI 编码失败\n"));
            return false;
        }
        std::wstring outPathW = dstFs.wstring();
        FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
        if (!f) { cliPrint(_("错误: 无法创建文件\n")); return false; }
        fwrite(out.data(), 1, out.size(), f);
        fclose(f);
        auto sz = fs::file_size(dstFs);
        cliPrint(_("  编码完成: %s (%lld bytes, %d帧)\n"), dstPath.c_str(), (long long)sz, (int)frames.size());
        cliPrint("OK\n");
        return true;
    }

    // WebP 输出：动画源 → Animated WebP（decodeAnimatedFrames 统一入口）
    if (fmt == Fmt::WebP) {
        std::vector<AnimFrameData> frames;
        if (decodeAnimatedFrames(srcPath, frames) && frames.size() > 1 &&
            frames[0].w > 0 && frames[0].h > 0) {
            AnimFrameSet anim;
            anim.w = frames[0].w;
            anim.h = frames[0].h;
            for (auto& f : frames) {
                std::vector<uint8_t> tf;
                int ow = 0, oh = 0;
                if (!applyTransform(f.rgba.data(), f.w, f.h, tf, ow, oh)) return false;
                if (!tf.empty()) {
                    anim.w = ow; anim.h = oh;
                    anim.frames.push_back(std::move(tf));
                } else {
                    anim.frames.push_back(std::move(f.rgba));
                }
                anim.delaysMs.push_back((int)((f.delay > 0 ? f.delay : 0.1) * 1000 + 0.5));
            }
            cliPrint(_("  解码完成: %d帧 %dx%d\n"), (int)anim.frames.size(), anim.w, anim.h);
            std::wstring outPathW = dstFs.wstring();
            std::string errMsg;
            if (!encodeAnimatedWebP(outPathW, anim, q, errMsg)) {
                cliPrint(_("错误: Animated WebP 编码失败: %s\n"), errMsg.c_str());
                return false;
            }
            auto sz = fs::file_size(dstFs);
            cliPrint(_("  编码完成: %s (%lld bytes, %d帧动画)\n"), dstPath.c_str(), (long long)sz, (int)anim.frames.size());
            cliPrint("OK\n");
            return true;
        }
        // 非动画源 → 走下方静态单帧路径
    }

    // AVIF 输出：动画源（任意动画格式）→ AVIF 序列(跨帧压缩)
    if (fmt == Fmt::AVIF) {
        std::vector<AnimFrameData> frames;
        if (decodeAnimatedFrames(srcPath, frames) && frames.size() > 1 &&
            frames[0].w > 0 && frames[0].h > 0) {
            std::vector<const uint8_t*> fptrs;
            std::vector<double> durs;
            std::vector<std::vector<uint8_t>> staging; // 变换帧持有内存
            int outW = frames[0].w, outH = frames[0].h;
            fptrs.reserve(frames.size());
            durs.reserve(frames.size());
            for (auto& f : frames) {
                std::vector<uint8_t> tf;
                int ow = 0, oh = 0;
                if (!applyTransform(f.rgba.data(), f.w, f.h, tf, ow, oh)) return false;
                if (!tf.empty()) {
                    outW = ow; outH = oh;
                    staging.push_back(std::move(tf));
                    fptrs.push_back(staging.back().data());
                } else {
                    fptrs.push_back(f.rgba.data());
                }
                durs.push_back(f.delay > 0 ? f.delay : 0.1);
            }
            cliPrint(_("  解码完成: %d帧 %dx%d\n"), (int)frames.size(), outW, outH);
            auto avifBytes = avifc::encodeAnimFrames(fptrs, durs, outW, outH,
                                                     q, false, 6, 1);
            if (avifBytes.empty()) {
                cliPrint(_("错误: AVIF 序列编码失败\n"));
                return false;
            }
            std::wstring outPathW = dstFs.wstring();
            FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
            if (!f) { cliPrint(_("错误: 无法创建文件\n")); return false; }
            fwrite(avifBytes.data(), 1, avifBytes.size(), f);
            fclose(f);
            auto sz = fs::file_size(dstFs);
            cliPrint(_("  编码完成: %s (%lld bytes, %d帧AVIF序列)\n"), dstPath.c_str(), (long long)sz, (int)frames.size());
            cliPrint("OK\n");
            return true;
        }
        // 非动画源 → 走下方静态单帧路径
    }

    // GIF 输出：动画源 → 多帧 GIF89a（统一调色板+Bayer抖动+循环）
    if (fmt == Fmt::GIF) {
        std::vector<AnimFrameData> frames;
        if (decodeAnimatedFrames(srcPath, frames) && frames.size() > 1 &&
            frames[0].w > 0 && frames[0].h > 0) {
            std::vector<std::vector<uint8_t>> px;
            std::vector<int> delaysMs;
            px.reserve(frames.size());
            delaysMs.reserve(frames.size());
            int outW = frames[0].w, outH = frames[0].h;
            for (auto& f : frames) {
                std::vector<uint8_t> tf;
                int ow = 0, oh = 0;
                if (!applyTransform(f.rgba.data(), f.w, f.h, tf, ow, oh)) return false;
                if (!tf.empty()) {
                    outW = ow; outH = oh;
                    px.push_back(std::move(tf));
                } else {
                    px.push_back(std::move(f.rgba));
                }
                delaysMs.push_back((int)((f.delay > 0 ? f.delay : 0.1) * 1000 + 0.5));
            }
            cliPrint(_("  解码完成: %d帧 %dx%d\n"), (int)frames.size(), outW, outH);
            auto gifBytes = gifenc::encodeGIF(px, delaysMs, outW, outH);
            if (gifBytes.empty()) {
                cliPrint(_("错误: GIF 编码失败\n"));
                return false;
            }
            std::wstring outPathW = dstFs.wstring();
            FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
            if (!f) { cliPrint(_("错误: 无法创建文件\n")); return false; }
            fwrite(gifBytes.data(), 1, gifBytes.size(), f);
            fclose(f);
            auto sz = fs::file_size(dstFs);
            cliPrint(_("  编码完成: %s (%lld bytes, %d帧GIF动画)\n"), dstPath.c_str(), (long long)sz, (int)frames.size());
            cliPrint("OK\n");
            return true;
        }
        // 非动画源 → 走下方静态单帧路径（doEncode 单帧 GIF）
    }

    // WebM 输出: 动画源(GIF/ANI/动画WebP/动画AVIF/FCP动画) → WebM(AV1);
    // 静态源 → 单帧 WebM
    if (fmt == Fmt::WebM) {
        // ---- FCP动画源 → 全保真转换(loadFcp: 真实帧时长+帧级音频音轨) ----
        {
            std::string se = srcFs.extension().string();
            std::transform(se.begin(), se.end(), se.begin(), ::tolower);
            if (se == ".fcc") {
                fcp::FcpDocument doc;
                if (fcp::loadFcp(srcPath, doc) && doc.anim.enabled && !doc.layers.empty()) {
                    // (#2974) 按帧图层组转换: 帧画面=组内层(fcc_anim_idx相同)栈序
                    // alpha over合成(层offX/offY摆放+opacity), 帧时长=组首层;
                    // 旧格式组恰1层=原行为。帧号升序=播放顺序
                    std::map<int, std::vector<const fcp::FcpLayerInfo*>> frameGroups;
                    for (auto& l : doc.layers)
                        if (l.isAnimationFrame && l.w > 0 && l.h > 0)
                            frameGroups[l.animFrameIdx].push_back(&l);
                    if (frameGroups.empty()) {
                        cliPrint(_("错误: FCP动画无有效帧层: %s\n"), srcPath.c_str());
                        return false;
                    }
                    int cw = doc.canvasW, ch = doc.canvasH;
                    std::vector<std::vector<uint8_t>> staging; // 画布化staging帧
                    std::vector<const uint8_t*> fptrs;
                    std::vector<double> durs;
                    fptrs.reserve(frameGroups.size());
                    durs.reserve(frameGroups.size());
                    // 组内层贴入交区(offX/offY, alpha over带opacity)
                    auto overLayerInto = [&](std::vector<uint8_t>& acc, const fcp::FcpLayerInfo* l) {
                        const float opacity = l->opacity;
                        if (opacity <= 0.f) return;
                        const int sx0 = std::max(0, (int)l->offX), sy0 = std::max(0, (int)l->offY);
                        const int sx1 = std::min(cw, l->offX + l->w), sy1 = std::min(ch, l->offY + l->h);
                        for (int y = sy0; y < sy1; y++) {
                            const uint8_t* srow = l->rgba.data() + (size_t)(y - l->offY) * l->w * 4 + (size_t)sx0 * 4;
                            uint8_t* drow = acc.data() + (size_t)y * cw * 4 + (size_t)sx0 * 4;
                            for (int x = 0; x < sx1 - sx0; x++) {
                                const uint8_t* s = srow + x * 4;
                                uint8_t* d = drow + x * 4;
                                float sa = (s[3] / 255.f) * opacity;
                                if (sa <= 0.f) continue;
                                float da = d[3] / 255.f;
                                float outA = sa + da * (1.f - sa);
                                if (outA < 1e-6f) continue;
                                float inv = 1.f / outA;
                                for (int c = 0; c < 3; c++)
                                    d[c] = (uint8_t)std::clamp((s[c] / 255.f * sa +
                                         d[c] / 255.f * da * (1.f - sa)) * inv * 255.f, 0.f, 255.f);
                                d[3] = (uint8_t)std::clamp(outA * 255.f, 0.f, 255.f);
                            }
                        }
                    };
                    for (const auto& kv : frameGroups) {   // 帧号升序=时间轴序
                        // 组合成: 透明画布 + 组内层级联over
                        std::vector<uint8_t> frameCanvas((size_t)cw * ch * 4, 0);
                        const fcp::FcpLayerInfo* firstLayer = nullptr;
                        for (auto* l : kv.second) {
                            if (!firstLayer) firstLayer = l;
                            overLayerInto(frameCanvas, l);
                        }
                        // 整帧变换(统一画布尺寸口径)
                        std::vector<uint8_t> tf;
                        int ow = 0, oh = 0;
                        if (!applyTransform(frameCanvas.data(), cw, ch, tf, ow, oh)) return false;
                        if (!tf.empty()) {
                            cw = ow; ch = oh;
                            staging.push_back(std::move(tf));
                            fptrs.push_back(staging.back().data());
                        } else {
                            staging.push_back(std::move(frameCanvas));
                            fptrs.push_back(staging.back().data());
                        }
                        durs.push_back(firstLayer && firstLayer->frameDurationSec > 0 ? firstLayer->frameDurationSec : 0.1);
                    }
                    cliPrint(_("  FCP解码完成: %d帧 %dx%d (fps=%.2f)\n"),
                             (int)frameGroups.size(), cw, ch, doc.anim.fps);

                    // 音频元数据 → Opus音轨
                    // 时长规则: 文件级条目名以'*'开头→以音轨时长为准循环动画;
                    //           否则以动画时长为准截断音轨
                    // 帧级条目=帧起始触发(循环时每周期重触发); 文件级=时间轴0起播
                    webmc::WebMAudioPackets audioTrack;
                    double audioTotalSec = 0.0;
                    double animEndSec = 0.0;
                    {
                        std::vector<audioc::AudioTrig> trigs;
                        double acc = 0.0;
                        // (#2974) 帧级音频=帧组(组首层元数据, 组内同值去重)+组时长累加
                        for (const auto& kv : frameGroups) {
                            const fcp::FcpLayerInfo* fl = kv.second.front();
                            if (fl) {
                                for (auto& fm : fl->frameMetadata) {
                                    if (!fm.isAudio() || fm.data.empty()) continue;
                                    audioc::AudioTrig t;
                                    t.startSec = acc;
                                    t.data = fm.data;
                                    t.name = fm.name;
                                    t.frameLevel = true;
                                    trigs.push_back(std::move(t));
                                }
                                acc += fl->frameDurationSec > 0 ? fl->frameDurationSec : 0.1;
                            } else {
                                acc += 0.1;
                            }
                        }
                        animEndSec = acc;
                        for (auto& mi : doc.metadataItems) {
                            if (!mi.isAudio() || mi.data.empty() || mi.frame >= 0)
                                continue;
                            audioc::AudioTrig t;
                            t.startSec = 0.0;
                            t.data = mi.data;
                            t.name = mi.name;
                            t.frameLevel = false;
                            t.loopDefining = !mi.name.empty() && mi.name[0] == '*';
                            trigs.push_back(std::move(t));
                        }
                        if (!trigs.empty()) {
                            std::string merr;
                            if (!audioc::mixAudioToOpusTrack(trigs, animEndSec,
                                                             audioTrack.packets,
                                                             audioTrack.opusHead,
                                                             audioTotalSec, &merr)) {
                                cliPrint(_("错误: %s\n"), merr.c_str());
                                return false;
                            }
                            if (!audioTrack.packets.empty())
                                cliPrint(_("  音轨: %zu条音频 → %zu Opus包 (%.2fs, %s)\n"),
                                         trigs.size(), audioTrack.packets.size(),
                                         audioTotalSec,
                                         audioTotalSec > animEndSec + 1e-9
                                             ? _("动画循环") : _("音轨截断"));
                        }
                    }

                    // 循环模式: muxer周期复用展开(只编码基础帧序列)
                    webmc::WebMEncodeLoop loopParam;
                    const webmc::WebMEncodeLoop* loop = nullptr;
                    if (!audioTrack.packets.empty() &&
                        audioTotalSec > animEndSec + 1e-9) {
                        loopParam.totalDurationSec = audioTotalSec;
                        loop = &loopParam;
                        cliPrint(_("  循环: 动画%.2fs 周期复用展开 → %.2fs (对齐音轨)\n"),
                                 animEndSec, audioTotalSec);
                    }
                    std::vector<uint8_t> webmBytes;
                    std::string werr;
                    if (!webmc::encodeAnimFramesToWebM(fptrs, durs, cw, ch, q,
                                                        webmBytes, &werr,
                                                        audioTrack.packets.empty()
                                                            ? nullptr : &audioTrack,
                                                        loop)) {
                        cliPrint(_("错误: WebM 编码失败: %s\n"), werr.c_str());
                        return false;
                    }
                    std::wstring outPathW = dstFs.wstring();
                    FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
                    if (!f) { cliPrint(_("错误: 无法创建文件\n")); return false; }
                    fwrite(webmBytes.data(), 1, webmBytes.size(), f);
                    fclose(f);
                    auto sz = fs::file_size(dstFs);
                    cliPrint(_("  编码完成: %s (%lld bytes, %d帧%s, %s)\n"), dstPath.c_str(),
                             (long long)sz, (int)frameGroups.size(),
                             audioTrack.packets.empty() ? "" : _("+Opus音轨"),
                             webmc::lastEncoderName());
                    cliPrint("OK\n");
                    return true;
                }
                cliPrint(_("警告: FCP解析失败或非动画, 回退通用路径\n"));
            }
        }

        std::vector<AnimFrameData> frames;
        bool haveAnim = decodeAnimatedFrames(srcPath, frames) && frames.size() >= 1 &&
                        frames[0].w > 0 && frames[0].h > 0;
        if (!haveAnim) {
            // 静态源: 单帧
            PixelData pd = decodeFile(srcPath);
            if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
                cliPrint(_("错误: 解码失败: %s\n"), srcPath.c_str());
                return false;
            }
            AnimFrameData fd;
            fd.w = pd.w;
            fd.h = pd.h;
            fd.delay = 0.04;
            fd.rgba.assign(pd.pixels->begin(), pd.pixels->end());
            frames.push_back(std::move(fd));
        }
        std::vector<const uint8_t*> fptrs;
        std::vector<double> durs;
        std::vector<std::vector<uint8_t>> staging; // 变换帧持有内存
        int outW = frames[0].w, outH = frames[0].h;
        fptrs.reserve(frames.size());
        durs.reserve(frames.size());
        for (auto& f : frames) {
            std::vector<uint8_t> tf;
            int ow = 0, oh = 0;
            if (!applyTransform(f.rgba.data(), f.w, f.h, tf, ow, oh)) return false;
            if (!tf.empty()) {
                outW = ow; outH = oh;
                staging.push_back(std::move(tf));
                fptrs.push_back(staging.back().data());
            } else {
                fptrs.push_back(f.rgba.data());
            }
            durs.push_back(f.delay > 0 ? f.delay : 0.1);
        }
        cliPrint(_("  解码完成: %d帧 %dx%d\n"), (int)frames.size(), outW, outH);
        std::vector<uint8_t> webmBytes;
        std::string werr;
        if (!webmc::encodeAnimFramesToWebM(fptrs, durs, outW, outH,
                                           q, webmBytes, &werr)) {
            cliPrint(_("错误: WebM 编码失败: %s\n"), werr.c_str());
            return false;
        }
        std::wstring outPathW = dstFs.wstring();
        FILE* f = fcc::wfopen(outPathW.c_str(), L"wb");
        if (!f) { cliPrint(_("错误: 无法创建文件\n")); return false; }
        fwrite(webmBytes.data(), 1, webmBytes.size(), f);
        fclose(f);
        auto sz = fs::file_size(dstFs);
        cliPrint(_("  编码完成: %s (%lld bytes, %d帧, %s)\n"), dstPath.c_str(),
                 (long long)sz, (int)frames.size(), webmc::lastEncoderName());
        cliPrint("OK\n");
        return true;
    }

    // FCP 输出: 动画源(GIF/ANI/动画WebP/动画AVIF/WebM/FCP动画) → FCP动画帧层
    // (不处理多帧会丢失透明通道+动画)
    if (fmt == Fmt::FCP) {
        std::vector<AnimFrameData> frames;
        if (decodeAnimatedFrames(srcPath, frames) && frames.size() > 1 &&
            frames[0].w > 0 && frames[0].h > 0) {
            std::vector<fcp::FcpLayerInfo> layers;
            std::vector<std::vector<uint8_t>> staging; // 变换帧持有内存
            int outW = frames[0].w, outH = frames[0].h;
            double totalDur = 0;
            for (size_t fi = 0; fi < frames.size(); fi++) {
                std::vector<uint8_t> tf;
                int ow = 0, oh = 0;
                if (!applyTransform(frames[fi].rgba.data(), frames[fi].w, frames[fi].h, tf, ow, oh)) return false;
                fcp::FcpLayerInfo layer;
                // (#2924风主令) 帧层名两位补零: frame00式(多帧时列表排序友好)
                char frameName[32];
                snprintf(frameName, sizeof(frameName), "frame%02d", (int)fi);
                layer.name = frameName;
                layer.fccType = "normal";
                if (!tf.empty()) {
                    outW = ow; outH = oh;
                    staging.push_back(std::move(tf));
                    layer.w = ow; layer.h = oh;
                    layer.rgba = staging.back(); // copy into layer (staging keeps alive until saveFcpFile)
                } else {
                    layer.w = frames[fi].w; layer.h = frames[fi].h;
                    layer.rgba = std::move(frames[fi].rgba); // move original frame data into layer
                }
                layer.isAnimationFrame = true;
                layer.animFrameIdx = (int)fi;
                layer.frameDurationSec = frames[fi].delay > 0 ? frames[fi].delay : 0.1;
                totalDur += layer.frameDurationSec;
                layers.push_back(std::move(layer));
            }

            fcp::FcpAnimSettings anim;
            anim.enabled = true;
            anim.fps = totalDur > 0 ? (double)layers.size() / totalDur : 12.0;

            cliPrint(_("  解码完成: %d帧 %dx%d\n"), (int)layers.size(), outW, outH);

            std::string meta = fcp::readEffectiveFccJson(srcPath);   // (#3036) .fcc源→容器内部元数据
            std::string dstUtf8 = pathToUtf8(dstFs);
            if (!fcp::saveFcpFile(dstUtf8, outW, outH, layers, meta, 95.f, &anim)) {
                cliPrint(_("错误: FCP动画编码失败\n"));
                return false;
            }
            auto sz = fs::file_size(dstFs);
            cliPrint(_("  编码完成: %s (%lld bytes, %d帧FCP动画)\n"), dstPath.c_str(), (long long)sz, (int)layers.size());
            cliPrint("OK\n");
            return true;
        }
        // 非动画源 → 走下方静态单帧路径(doEncode内FCP分支处理多层转码/单层)
    }

    // 静态单帧路径：解码 → 变换 → doEncode
    PixelData pd = decodeFile(srcPath);
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
        cliPrint(_("错误: 解码失败: %s (pixels=%p w=%d h=%d)\n"),
                 srcPath.c_str(), pd.pixels.get(), pd.w, pd.h);
        return false;
    }

    // FCP 静态源(非动画): 保持多层结构转码需在变换前的原始尺寸下进行，
    // 带帧变换时多层转码无意义(尺寸变化) → 静态FCP输出+变换 = 合成单层
    std::vector<uint8_t> tf;
    int ow = 0, oh = 0;
    if (!applyTransform(pd.pixels->data(), pd.w, pd.h, tf, ow, oh)) return false;
    const uint8_t* px = tf.empty() ? pd.pixels->data() : tf.data();

    if (!tf.empty())
        cliPrint(_("  解码完成: %dx%d → %dx%d\n"), pd.w, pd.h, ow, oh);
    else
        cliPrint(_("  解码完成: %dx%d\n"), pd.w, pd.h);

    std::wstring outPathW = dstFs.wstring();
    std::string errMsg;
    if (!doEncode(outPathW, px, ow > 0 ? ow : pd.w, oh > 0 ? oh : pd.h, fmt, q,
                  errMsg, srcPath, !frameTransform)) {
        cliPrint(_("错误: %s: %s\n"), errMsg.c_str(), dstPath.c_str());
        return false;
    }

    // 输出文件大小
    auto sz = fs::file_size(dstFs);
    cliPrint(_("  编码完成: %s (%lld bytes)\n"), dstPath.c_str(), (long long)sz);
    cliPrint("OK\n");
    return true;
}

// convertImage — 兼容包装（无帧变换，GUI/旧调用路径）
bool convertImage(const std::string& srcPath, const std::string& dstPath, int jpegQuality) {
    return convertImageEx(srcPath, dstPath, jpegQuality, nullptr);
}

// ============================================================================
// showSaveAsDialog — GUI 弹出 Save As 对话框
// ============================================================================
// 后台保存执行器: 转码(解码+编码)为不可分片长操作(动画多帧分钟级),
// 主线程同步执行会触发看门狗误报且冻结 UI — 挪后台线程, 完成回主线程
// toast。进行中标志防并发写同文件。selfBudget 双保险(后台线程未注册
// 心跳时 no-op)。
static std::atomic<bool> s_saveInFlight{false};
static void saveAsync(const std::string& srcUtf8, const std::string& dstUtf8,
                      const std::wstring& dstW, const std::string& nameUtf8) {
    if (s_saveInFlight.exchange(true)) {
        g_viewer.showToast(_("保存进行中, 请稍候"));
        return;
    }
    g_viewer.showToast(_("保存中…"));
    std::thread([srcUtf8, dstUtf8, dstW, nameUtf8]() {
        watchdog::selfBudget(600000);
        // 单一实现: convertImage 按目标扩展名定格式, 动画源出多帧/静态源出单帧
        bool ok = convertImage(srcUtf8, dstUtf8, g_config.jpegQuality);
        std::string errMsg = ok ? "" : "convert";
        dbgPrint("[另存为] %s → %s (%s)\n", srcUtf8.c_str(), dstUtf8.c_str(),
                 ok ? "ok" : errMsg.c_str());
        fcc::mainThreadPost([ok, dstW, nameUtf8, errMsg]() {
            s_saveInFlight.store(false);
            if (ok) {
                // (#2893) nameUtf8动态 → 稳定身份键; 时长沿用默认(原单参语义)
                g_viewer.showToast("已保存: " + nameUtf8, g_config.toastDuration,
                                   kToastColDefault, "已保存");
            } else {
                DeleteFileW(dstW.c_str());
                g_viewer.showToast(std::string(_("保存失败")));
            }
        });
    }).detach();
}

bool showSaveAsDialog() {
#ifdef _WIN32
    auto& v = g_viewer;

    std::string srcPath = v.images.source(v.images.currentIndex());
    if (srcPath.empty()) {
        v.showToast(_("无图片可保存"));
        return false;
    }

    fs::path srcFs = utf8ToPath(srcPath);

    // Build default path using wstring to avoid ACP corruption of non-ASCII stems
    std::wstring stemW = srcFs.stem().wstring();
    fs::path defaultPath = srcFs.parent_path() / (stemW + L".png");
    std::wstring defaultPathW = defaultPath.wstring();

    // ---- 过滤器（双 null 结尾）——仅可编码格式 ----
    const wchar_t* filter =
        L"PNG \x56fe\x7247 (*.png)\0"          L"*.png\0"
        L"JPEG \x56fe\x7247 (*.jpg;*.jpeg)\0"   L"*.jpg;*.jpeg\0"
        L"WebP \x56fe\x7247 (*.webp)\0"         L"*.webp\0"
        L"AVIF \x56fe\x7247 (*.avif)\0"         L"*.avif\0"
        L"WebM \x89c6\x9891 (*.webm)\0"         L"*.webm\0"
        L"FCC \x591a\x5c42 (*.fcc)\0"           L"*.fcc\0"
        L"BMP \x56fe\x7247 (*.bmp)\0"           L"*.bmp\0"
        L"TGA \x56fe\x7247 (*.tga)\0"           L"*.tga\0"
        L"CUR \x5149\x6807 (*.cur)\0"           L"*.cur\0"
        L"XCursor (*.xcur)\0"                    L"*.xcur\0"
        L"ANI \x52a8\x753b\x5149\x6807 (*.ani)\0" L"*.ani\0"
        L"GIF \x52a8\x753b (*.gif)\0"           L"*.gif\0"
        L"\0";

    wchar_t fileBuf[MAX_PATH];
    wcsncpy_s(fileBuf, MAX_PATH, defaultPathW.c_str(), _TRUNCATE);

    OwnedDialogTopmostGuard topmostGuard;  // 对话框后主窗 band 被迁移则恢复
    OPENFILENAMEW ofn = {};
    ofn.lStructSize    = sizeof(ofn);
    ofn.hwndOwner      = g_hwnd;  // owner=主窗: 顶置模式下对话框共享topmost band不被主窗盖住(GetActiveWindow可能为NULL)
    ofn.lpstrFilter    = filter;
    ofn.nFilterIndex   = 1;
    ofn.lpstrFile      = fileBuf;
    ofn.nMaxFile       = MAX_PATH;
    ofn.lpstrTitle     = L"\x53e6\x5b58\x4e3a";
    ofn.lpstrDefExt    = L"png";
    ofn.Flags          = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST |
                         OFN_NOREADONLYRETURN | OFN_EXPLORER;

    // 模态期间帧循环暂停: 守卫代打主线程心跳(防误报"卡死")
    watchdog::ModalDialogGuard modalGuard;
    if (!GetSaveFileNameW(&ofn)) {
        return false;
    }

    fs::path outPath{fileBuf};
    std::wstring outPathW = outPath.wstring();

    // 确定格式：优先 nFilterIndex，回退看扩展名
    // 索引: 1=PNG 2=JPEG 3=WebP 4=AVIF 5=WebM 6=FCP 7=BMP 8=TGA 9=CUR 10=XCUR
    //       11=ANI 12=GIF
    Fmt fmt = Fmt::PNG;
    switch (ofn.nFilterIndex) {
        case 1: fmt = Fmt::PNG;  break;
        case 2: fmt = Fmt::JPEG; break;
        case 3: fmt = Fmt::WebP; break;
        case 4: fmt = Fmt::AVIF; break;
        case 5: fmt = Fmt::WebM; break;
        case 6: fmt = Fmt::FCP;  break;
        case 7: fmt = Fmt::BMP;  break;
        case 8: fmt = Fmt::TGA;  break;
        case 9: fmt = Fmt::CUR;  break;
        case 10: fmt = Fmt::XCUR; break;
        case 11: fmt = Fmt::ANI; break;
        case 12: fmt = Fmt::GIF; break;
        default: fmt = fmtFromExt(outPath.extension().string()); break;
    }

    if (fmt == Fmt::UNSUPPORTED) {
        v.showToast(_("不支持的目标格式"));
        return false;
    }
    dbgPrint("[另存为] fmt=%d 目标=%s\n", (int)fmt, pathToUtf8(outPath).c_str());

    // 统一走 convertImage: 动画源(GIF/ANI/WebP/AVIF/WebM/FCP多帧)→动画目标,
    // 静态源→单帧 doEncode。原先按"源扩展名∈{gif,ani}"白名单决定是否走多帧
    // 路径, 动画 webp/avif/webm/fcc 源被压扁成静帧(#3080)。
    saveAsync(pathToUtf8(srcFs), pathToUtf8(outPath), outPathW,
              pathToUtf8(outPath.filename()));
    return true;

#else
    return false;
#endif
}
