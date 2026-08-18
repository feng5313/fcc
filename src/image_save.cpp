// ============================================================================
// fcc — 图片另存为（格式转换）实现
// stb_image_write: PNG, JPEG, BMP, TGA（不依赖 ffmpeg）
// ============================================================================
#include "image_save.h"
#include "viewer.h"
#include "image_decoder.h"
#include "config.h"
#include "file_write_guard.h"
#include "i18n.h"
#include "cursor_format.h"
#include "gif_player.h"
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

// libwebp 编码
#include "webp/encode.h"
#include "webp/demux.h"
#include "webp/mux.h"
#include "fcp_format.h"
#include "avif_codec.h"
#include "webm_codec.h"
#include "audio_codec.h"  // #1567: FCP音频元数据→Opus音轨

#include <filesystem>
#include <algorithm>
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

// stdout 是管道/磁盘（如 MSBuild POST_BUILD）时需转 GBK；是控制台时直接 UTF-8
static bool shouldUseAcp() {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return false;
    return GetFileType(h) != FILE_TYPE_CHAR;
}

void cliPrint(const char* fmt, ...) {
    char buf[4096];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) return;
    if (s_cliFd >= 0) {
        // AttachConsole 路径：直接写 UTF-8（控制台已 chcp 65001）
        _write(s_cliFd, buf, (unsigned)n);
    } else if (shouldUseAcp()) {
        // 管道/磁盘（MSBuild POST_BUILD）：转 GBK
        std::string acp = utf8ToAcp(buf, n);
        fwrite(acp.data(), 1, acp.size(), stdout);
        fflush(stdout);
    } else {
        // 真实控制台（chcp 65001）：直接 UTF-8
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
// 输出格式枚举（仅 stb_image_write 支持的编码格式）
// ============================================================================
enum class Fmt {
    PNG, JPEG, BMP, TGA, WebP, FCP, AVIF, WebM,
    CUR, ANI, XCUR,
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
    else if (e == ".fcp")                  return Fmt::FCP;
    else if (e == ".cur")                  return Fmt::CUR;
    else if (e == ".ani")                  return Fmt::ANI;
    else if (e == ".xcur")                 return Fmt::XCUR;
    return Fmt::UNSUPPORTED;
}

// ============================================================================
// fs::path → UTF-8 string (Windows: .string() returns ACP, not UTF-8)
// ============================================================================
static std::string pathToUtf8(const fs::path& p) {
#ifdef _WIN32
    std::wstring ws = p.wstring();
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return p.string();
    std::string s(len - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, s.data(), len, nullptr, nullptr);
    return s;
#else
    return p.string();
#endif
}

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
static bool doEncode(const std::wstring& outPathW, const uint8_t* rgba,
                     int w, int h, Fmt fmt, int jpegQ, std::string& errMsg,
                     const std::string& srcPathUtf8 = "") {
    if (fmt == Fmt::UNSUPPORTED) {
        errMsg = "不支持编码此格式（仅 PNG/JPEG/BMP/TGA/WebP/AVIF/WebM/FCP/CUR/ANI/XCUR）";
        return false;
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
        FILE* f = _wfopen(outPathW.c_str(), L"wb");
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
        FILE* f = _wfopen(outPathW.c_str(), L"wb");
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
        FILE* f = _wfopen(outPathW.c_str(), L"wb");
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
        FILE* f = _wfopen(outPathW.c_str(), L"wb");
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
        if (srcExt == ".ora" || srcExt == ".fcp") {
            fcp::FcpDocument doc;
            if (fcp::loadOraOrFcp(srcPathUtf8, doc) && doc.loaded && !doc.layers.empty()) {
                std::string outUtf8 = pathToUtf8(fs::path(outPathW));
                // #7407: 元数据条目(文本/二进制/音频)随图层一并保留转码
                if (fcp::saveFcpFile(outUtf8, doc.canvasW, doc.canvasH, doc.layers,
                                     doc.metadataJson, 95.f, nullptr, doc.metadataItems)) {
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
        // 嵌入源图sidecar元数据(若存在)
        std::string meta = fcp::readSidecarFccJson(srcPathUtf8);
        if (!fcp::saveFcpFile(pathToUtf8(fs::path(outPathW)), w, h, layers, meta)) {
            errMsg = "FCP 编码失败";
            return false;
        }
        return true;
    }

    FileWriteGuard writeGuard;
    bool ok = false;
    int comp = 4;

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
        default:
            break;
    }
    fclose(f);
    if (!ok) errMsg = "stb_image_write 编码失败";
    return ok;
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
    FILE* f = _wfopen(outPathW.c_str(), L"wb");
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
// convertImage — 命令行无 UI 转换
// ============================================================================
bool convertImage(const std::string& srcPath, const std::string& dstPath, int jpegQuality) {
    fs::path srcFs = utf8ToPath(srcPath);
    fs::path dstFs = utf8ToPath(dstPath);

    if (!fs::exists(srcFs)) {
        cliPrint("错误: 源文件不存在: %s\n", srcPath.c_str());
        return false;
    }

    Fmt fmt = fmtFromExt(dstFs.extension().string());
    if (fmt == Fmt::UNSUPPORTED) {
        cliPrint("错误: 不支持编码此格式（仅 PNG/JPEG/BMP/TGA/WebP/AVIF/FCP/CUR/ANI/XCUR）: %s\n", dstPath.c_str());
        return false;
    }
    int q = (jpegQuality > 0) ? jpegQuality : g_config.jpegQuality;

    cliPrint("转换: %s → %s\n", srcPath.c_str(), dstPath.c_str());

    // ANI 输出：需要从动画源（ANI/WebP）读取所有帧
    if (fmt == Fmt::ANI) {
        std::vector<cursor::CursorFrame> frames;

        // 源是 ANI 文件
        auto srcBytes = readFileBytes(srcPath);
        if (!srcBytes.empty() && cursor::isANI(srcBytes.data(), srcBytes.size())) {
            cursor::decodeANI(srcBytes.data(), srcBytes.size(), frames);
        }
        // 源是 Animated WebP — 用 WebPDemux 逐帧解码
        else if (!srcBytes.empty()) {
            // 尝试作为 WebP 动画
            WebPData wd;
            wd.bytes = srcBytes.data();
            wd.size = srcBytes.size();
            WebPDemuxer* demux = WebPDemux(&wd);
            if (demux) {
                int canvasW = (int)WebPDemuxGetI(demux, WEBP_FF_CANVAS_WIDTH);
                int canvasH = (int)WebPDemuxGetI(demux, WEBP_FF_CANVAS_HEIGHT);
                int frameCount = (int)WebPDemuxGetI(demux, WEBP_FF_FRAME_COUNT);
                if (frameCount > 0 && canvasW > 0 && canvasH > 0) {
                    std::vector<uint8_t> canvas((size_t)canvasW * canvasH * 4, 0);
                    WebPIterator iter;
                    if (WebPDemuxGetFrame(demux, 1, &iter)) {
                        do {
                            int fw = iter.width, fh = iter.height;
                            std::vector<uint8_t> frameRgba((size_t)fw * fh * 4);
                            uint8_t* decoded = WebPDecodeRGBAInto(
                                iter.fragment.bytes, iter.fragment.size,
                                frameRgba.data(), (int)frameRgba.size(), fw * 4);
                            if (decoded) {
                                // Composite onto canvas (simple replace blend)
                                int xOff = iter.x_offset, yOff = iter.y_offset;
                                for (int y = 0; y < fh && yOff + y < canvasH; y++) {
                                    for (int x = 0; x < fw && xOff + x < canvasW; x++) {
                                        size_t srcOff = ((size_t)y * fw + x) * 4;
                                        size_t dstOff = ((size_t)(yOff + y) * canvasW + (xOff + x)) * 4;
                                        memcpy(&canvas[dstOff], &frameRgba[srcOff], 4);
                                    }
                                }
                                cursor::CursorFrame cf;
                                cursor::CursorImage ci;
                                ci.rgba = canvas;
                                ci.width = canvasW;
                                ci.height = canvasH;
                                ci.hotX = canvasW / 2;
                                ci.hotY = canvasH / 2;
                                ci.nominal = canvasW;
                                cf.images.push_back(ci);
                                cf.delay = (iter.duration > 0) ? iter.duration / 1000.0 : 0.1;
                                frames.push_back(cf);
                            }
                        } while (WebPDemuxNextFrame(&iter));
                        WebPDemuxReleaseIterator(&iter);
                    }
                }
                WebPDemuxDelete(demux);
            }
        }

        // 源是 GIF 动画 — 用 GifPlayer 逐帧解码
        if (frames.empty()) {
            AnimFrameSet anim;
            if (extractAnimFrames(srcPath, anim) && !anim.frames.empty()) {
                for (size_t i = 0; i < anim.frames.size(); i++) {
                    cursor::CursorFrame cf;
                    cursor::CursorImage ci;
                    ci.rgba = anim.frames[i];
                    ci.width = anim.w;
                    ci.height = anim.h;
                    ci.hotX = anim.w / 2;
                    ci.hotY = anim.h / 2;
                    ci.nominal = anim.w;
                    cf.images.push_back(ci);
                    cf.delay = (anim.delaysMs.size() > i ? anim.delaysMs[i] : 100) / 1000.0;
                    frames.push_back(cf);
                }
            }
        }

        if (frames.empty()) {
            // 单帧源 → 单帧 ANI
            PixelData pd = decodeFile(srcPath);
            if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
                cliPrint("错误: 解码失败: %s\n", srcPath.c_str());
                return false;
            }
            cursor::CursorFrame cf;
            cursor::CursorImage ci;
            ci.rgba.assign(pd.pixels->begin(), pd.pixels->end());
            ci.width = pd.w;
            ci.height = pd.h;
            ci.hotX = pd.w / 2;
            ci.hotY = pd.h / 2;
            ci.nominal = pd.w;
            cf.images.push_back(std::move(ci));
            cf.delay = 0.1;
            frames.push_back(std::move(cf));
        }

        cliPrint("  解码完成: %d帧 %dx%d\n", (int)frames.size(),
                 frames[0].images[0].width, frames[0].images[0].height);

        auto out = cursor::encodeANI(frames);
        if (out.empty()) {
            cliPrint("错误: ANI 编码失败\n");
            return false;
        }
        std::wstring outPathW = dstFs.wstring();
        FILE* f = _wfopen(outPathW.c_str(), L"wb");
        if (!f) { cliPrint("错误: 无法创建文件\n"); return false; }
        fwrite(out.data(), 1, out.size(), f);
        fclose(f);
        auto sz = fs::file_size(dstFs);
        cliPrint("  编码完成: %s (%lld bytes, %d帧)\n", dstPath.c_str(), (long long)sz, (int)frames.size());
        cliPrint("OK\n");
        return true;
    }

    // WebP 输出：检查源是否为动画（GIF/ANI），如果是则编码为 Animated WebP
    if (fmt == Fmt::WebP) {
        std::string srcExt = srcFs.extension().string();
        std::transform(srcExt.begin(), srcExt.end(), srcExt.begin(), ::tolower);

        bool isAnimSource = (srcExt == ".gif" || srcExt == ".ani");
        // 也检查 Animated WebP 源
        if (!isAnimSource && srcExt == ".webp") {
            auto srcBytes = readFileBytes(srcPath);
            if (!srcBytes.empty()) {
                WebPData wd; wd.bytes = srcBytes.data(); wd.size = srcBytes.size();
                WebPDemuxer* demux = WebPDemux(&wd);
                if (demux) {
                    int fc = (int)WebPDemuxGetI(demux, WEBP_FF_FRAME_COUNT);
                    if (fc > 1) isAnimSource = true;
                    WebPDemuxDelete(demux);
                }
            }
        }

        if (isAnimSource) {
            AnimFrameSet anim;
            if (!extractAnimFrames(srcPath, anim)) {
                cliPrint("警告: 动画帧提取失败，回退到单帧\n");
            } else {
                cliPrint("  解码完成: %d帧 %dx%d\n", (int)anim.frames.size(), anim.w, anim.h);
                std::wstring outPathW = dstFs.wstring();
                std::string errMsg;
                if (!encodeAnimatedWebP(outPathW, anim, q, errMsg)) {
                    cliPrint("错误: Animated WebP 编码失败: %s\n", errMsg.c_str());
                    return false;
                }
                auto sz = fs::file_size(dstFs);
                cliPrint("  编码完成: %s (%lld bytes, %d帧动画)\n", dstPath.c_str(), (long long)sz, (int)anim.frames.size());
                cliPrint("OK\n");
                return true;
            }
        }
        // 非动画源 → 走下方静态单帧路径
    }

    // AVIF 输出：动画源（GIF/ANI/动画WebP/动画AVIF）→ AVIF 序列(跨帧压缩)
    if (fmt == Fmt::AVIF) {
        std::string srcExt = srcFs.extension().string();
        std::transform(srcExt.begin(), srcExt.end(), srcExt.begin(), ::tolower);

        bool isAnimSource = (srcExt == ".gif" || srcExt == ".ani");
        if (!isAnimSource && (srcExt == ".webp" || srcExt == ".avif")) {
            auto srcBytes = readFileBytes(srcPath);
            if (!srcBytes.empty()) {
                if (srcExt == ".webp") {
                    WebPData wd; wd.bytes = srcBytes.data(); wd.size = srcBytes.size();
                    WebPDemuxer* demux = WebPDemux(&wd);
                    if (demux) {
                        int fc = (int)WebPDemuxGetI(demux, WEBP_FF_FRAME_COUNT);
                        if (fc > 1) isAnimSource = true;
                        WebPDemuxDelete(demux);
                    }
                } else {
                    uint32_t fc = 0;
                    int pw = 0, ph = 0;
                    if (avifc::probeSize(srcBytes.data(), srcBytes.size(), pw, ph, &fc) && fc > 1)
                        isAnimSource = true;
                }
            }
        }

        if (isAnimSource) {
            std::vector<AnimFrameData> frames;
            if (decodeAnimatedFrames(srcPath, frames) && frames.size() > 1 &&
                frames[0].w > 0 && frames[0].h > 0) {
                cliPrint("  解码完成: %d帧 %dx%d\n", (int)frames.size(), frames[0].w, frames[0].h);
                std::vector<const uint8_t*> fptrs;
                std::vector<double> durs;
                fptrs.reserve(frames.size());
                durs.reserve(frames.size());
                for (auto& f : frames) {
                    fptrs.push_back(f.rgba.data());
                    durs.push_back(f.delay > 0 ? f.delay : 0.1);
                }
                auto avifBytes = avifc::encodeAnimFrames(fptrs, durs, frames[0].w, frames[0].h,
                                                         q, false, 6, 1);
                if (avifBytes.empty()) {
                    cliPrint("错误: AVIF 序列编码失败\n");
                    return false;
                }
                std::wstring outPathW = dstFs.wstring();
                FILE* f = _wfopen(outPathW.c_str(), L"wb");
                if (!f) { cliPrint("错误: 无法创建文件\n"); return false; }
                fwrite(avifBytes.data(), 1, avifBytes.size(), f);
                fclose(f);
                auto sz = fs::file_size(dstFs);
                cliPrint("  编码完成: %s (%lld bytes, %d帧AVIF序列)\n", dstPath.c_str(), (long long)sz, (int)frames.size());
                cliPrint("OK\n");
                return true;
            }
            cliPrint("警告: 动画帧提取失败，回退到单帧\n");
        }
        // 非动画源 → 走下方静态单帧路径
    }

    // WebM 输出: 动画源(GIF/ANI/动画WebP/动画AVIF/FCP动画) → WebM(AV1);
    // 静态源 → 单帧 WebM
    if (fmt == Fmt::WebM) {
        // ---- #1567: FCP动画源 → 全保真转换(loadFcp: 真实帧时长+帧级音频音轨) ----
        {
            std::string se = srcFs.extension().string();
            std::transform(se.begin(), se.end(), se.begin(), ::tolower);
            if (se == ".fcp") {
                fcp::FcpDocument doc;
                if (fcp::loadFcp(srcPath, doc) && doc.anim.enabled && !doc.layers.empty()) {
                    // 动画帧层(按stack.xml顺序=播放顺序); 帧像素铺画布(左上对齐)
                    std::vector<const fcp::FcpLayerInfo*> frames;
                    for (auto& l : doc.layers)
                        if (l.isAnimationFrame && l.w > 0 && l.h > 0)
                            frames.push_back(&l);
                    if (frames.empty()) {
                        cliPrint("错误: FCP动画无有效帧层: %s\n", srcPath.c_str());
                        return false;
                    }
                    const int cw = doc.canvasW, ch = doc.canvasH;
                    std::vector<std::vector<uint8_t>> staging; // 画布化staging帧
                    std::vector<const uint8_t*> fptrs;
                    std::vector<double> durs;
                    fptrs.reserve(frames.size());
                    durs.reserve(frames.size());
                    for (auto* l : frames) {
                        if (l->w == cw && l->h == ch) {
                            fptrs.push_back(l->rgba.data());
                        } else {
                            std::vector<uint8_t> snap((size_t)cw * ch * 4, 0);
                            int copyW = std::min(l->w, cw), copyH = std::min(l->h, ch);
                            for (int y = 0; y < copyH; y++)
                                memcpy(snap.data() + (size_t)y * cw * 4,
                                       l->rgba.data() + (size_t)y * l->w * 4,
                                       (size_t)copyW * 4);
                            fptrs.push_back(snap.data());
                            staging.push_back(std::move(snap));
                        }
                        durs.push_back(l->frameDurationSec > 0 ? l->frameDurationSec : 0.1);
                    }
                    cliPrint("  FCP解码完成: %d帧 %dx%d (fps=%.2f)\n",
                             (int)frames.size(), cw, ch, doc.anim.fps);

                    // 音频元数据 → Opus音轨 (#1567)
                    // - 帧级条目: 帧起始触发(#7418语义, 与编辑器保存一致)
                    // - 文件级条目: 转换场景=文件主音轨 → 时间轴0起播
                    //   (编辑器动画播放不播文件级音频, 但转换到通用视频格式时
                    //    用户意图明确: 音乐必须进入webm, 不静默丢弃)
                    webmc::WebMAudioPackets audioTrack;
                    {
                        struct Trig { double startSec; const fcp::FcpMetadataItem* item; };
                        std::vector<Trig> trigs;
                        double acc = 0.0;
                        for (auto* l : frames) {
                            for (auto& fm : l->frameMetadata)
                                if (fm.isAudio() && !fm.data.empty())
                                    trigs.push_back({acc, &fm});
                            acc += l->frameDurationSec > 0 ? l->frameDurationSec : 0.1;
                        }
                        for (auto& mi : doc.metadataItems)
                            if (mi.isAudio() && !mi.data.empty() && mi.frame < 0)
                                trigs.push_back({0.0, &mi});
                        if (!trigs.empty()) {
                            constexpr int kSR = 48000, kCh = 2;
                            struct Dec { std::vector<int16_t> pcm; double startSec; };
                            std::vector<Dec> decs;
                            decs.reserve(trigs.size());
                            for (auto& t : trigs) {
                                Dec d;
                                std::string derr;
                                if (!audioc::decodeAudioToStereo48k(t.item->data.data(),
                                                                     t.item->data.size(),
                                                                     d.pcm, &derr,
                                                                     t.item->name.c_str())) {
                                    cliPrint("错误: 音频元数据解码失败[%s]: %s\n",
                                             t.item->name.c_str(), derr.c_str());
                                    return false;
                                }
                                d.startSec = t.startSec;
                                decs.push_back(std::move(d));
                            }
                            double mixEnd = acc;
                            for (auto& d : decs) {
                                double e = d.startSec + (double)(d.pcm.size() / kCh) / kSR;
                                if (e > mixEnd) mixEnd = e;
                            }
                            size_t totalFrames = (size_t)(mixEnd * kSR + 0.5);
                            if (totalFrames > 0) {
                                std::vector<int32_t> mix(totalFrames * kCh, 0);
                                for (auto& d : decs) {
                                    size_t sf = (size_t)(d.startSec * kSR + 0.5);
                                    if (sf >= totalFrames) continue;
                                    size_t n = std::min(d.pcm.size() / kCh, totalFrames - sf);
                                    for (size_t i = 0; i < n * kCh; i++)
                                        mix[sf * kCh + i] += d.pcm[i];
                                }
                                std::vector<int16_t> pcm16(totalFrames * kCh);
                                for (size_t i = 0; i < pcm16.size(); i++)
                                    pcm16[i] = (int16_t)std::clamp(mix[i], -32768, 32767);
                                uint16_t preSkip = 0;
                                std::string eerr;
                                if (!audioc::encodePcmToOpus(pcm16.data(), totalFrames, 96000,
                                                              audioTrack.packets, &preSkip,
                                                              &eerr)) {
                                    cliPrint("错误: Opus编码失败: %s\n", eerr.c_str());
                                    return false;
                                }
                                audioTrack.opusHead = audioc::buildOpusHead(preSkip);
                                cliPrint("  音轨: %zu条音频 → %zu Opus包 (%.2fs)\n",
                                         trigs.size(), audioTrack.packets.size(), mixEnd);
                            }
                        }
                    }
                    webmc::WebMAudioPackets* audio =
                        audioTrack.packets.empty() ? nullptr : &audioTrack;
                    std::vector<uint8_t> webmBytes;
                    std::string werr;
                    if (!webmc::encodeAnimFramesToWebM(fptrs, durs, cw, ch, q, webmBytes,
                                                        &werr, audio)) {
                        cliPrint("错误: WebM 编码失败: %s\n", werr.c_str());
                        return false;
                    }
                    std::wstring outPathW = dstFs.wstring();
                    FILE* f = _wfopen(outPathW.c_str(), L"wb");
                    if (!f) { cliPrint("错误: 无法创建文件\n"); return false; }
                    fwrite(webmBytes.data(), 1, webmBytes.size(), f);
                    fclose(f);
                    auto sz = fs::file_size(dstFs);
                    cliPrint("  编码完成: %s (%lld bytes, %d帧%s, %s)\n", dstPath.c_str(),
                             (long long)sz, (int)frames.size(),
                             audio ? "+Opus音轨" : "", webmc::lastEncoderName());
                    cliPrint("OK\n");
                    return true;
                }
                cliPrint("警告: FCP解析失败或非动画, 回退通用路径\n");
            }
        }

        std::vector<AnimFrameData> frames;
        bool haveAnim = decodeAnimatedFrames(srcPath, frames) && frames.size() >= 1 &&
                        frames[0].w > 0 && frames[0].h > 0;
        if (!haveAnim) {
            // 静态源: 单帧
            PixelData pd = decodeFile(srcPath);
            if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
                cliPrint("错误: 解码失败: %s\n", srcPath.c_str());
                return false;
            }
            AnimFrameData fd;
            fd.w = pd.w;
            fd.h = pd.h;
            fd.delay = 0.04;
            fd.rgba.assign(pd.pixels->begin(), pd.pixels->end());
            frames.push_back(std::move(fd));
        }
        cliPrint("  解码完成: %d帧 %dx%d\n", (int)frames.size(), frames[0].w, frames[0].h);
        std::vector<const uint8_t*> fptrs;
        std::vector<double> durs;
        fptrs.reserve(frames.size());
        durs.reserve(frames.size());
        for (auto& f : frames) {
            fptrs.push_back(f.rgba.data());
            durs.push_back(f.delay > 0 ? f.delay : 0.1);
        }
        std::vector<uint8_t> webmBytes;
        std::string werr;
        if (!webmc::encodeAnimFramesToWebM(fptrs, durs, frames[0].w, frames[0].h,
                                           q, webmBytes, &werr)) {
            cliPrint("错误: WebM 编码失败: %s\n", werr.c_str());
            return false;
        }
        std::wstring outPathW = dstFs.wstring();
        FILE* f = _wfopen(outPathW.c_str(), L"wb");
        if (!f) { cliPrint("错误: 无法创建文件\n"); return false; }
        fwrite(webmBytes.data(), 1, webmBytes.size(), f);
        fclose(f);
        auto sz = fs::file_size(dstFs);
        cliPrint("  编码完成: %s (%lld bytes, %d帧, %s)\n", dstPath.c_str(),
                 (long long)sz, (int)frames.size(), webmc::lastEncoderName());
        cliPrint("OK\n");
        return true;
    }

    PixelData pd = decodeFile(srcPath);
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
        cliPrint("错误: 解码失败: %s (pixels=%p w=%d h=%d)\n",
                 srcPath.c_str(), pd.pixels.get(), pd.w, pd.h);
        return false;
    }

    cliPrint("  解码完成: %dx%d\n", pd.w, pd.h);

    std::wstring outPathW = dstFs.wstring();
    std::string errMsg;
    if (!doEncode(outPathW, pd.pixels->data(), pd.w, pd.h, fmt, q, errMsg, srcPath)) {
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
        L"FCP \x591a\x5c42 (*.fcp)\0"           L"*.fcp\0"
        L"BMP \x56fe\x7247 (*.bmp)\0"           L"*.bmp\0"
        L"TGA \x56fe\x7247 (*.tga)\0"           L"*.tga\0"
        L"CUR \x5149\x6807 (*.cur)\0"           L"*.cur\0"
        L"XCursor (*.xcur)\0"                    L"*.xcur\0"
        L"ANI \x52a8\x753b\x5149\x6807 (*.ani)\0" L"*.ani\0"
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
    // 索引: 1=PNG 2=JPEG 3=WebP 4=AVIF 5=WebM 6=FCP 7=BMP 8=TGA 9=CUR 10=XCUR 11=ANI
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
        default: fmt = fmtFromExt(outPath.extension().string()); break;
    }

    // ---- 解码原始图片 ----
    // WebM 输出: 委托 convertImage (动画源多帧/静态源单帧 统一处理)
    if (fmt == Fmt::WebM) {
        std::string srcUtf8 = pathToUtf8(srcFs);
        std::string dstUtf8 = pathToUtf8(outPath);
        if (convertImage(srcUtf8, dstUtf8, g_config.jpegQuality)) {
            std::string msg = "已保存: " + pathToUtf8(outPath.filename());
            v.showToast(msg);
            return true;
        } else {
            v.showToast(_("保存失败"));
            DeleteFileW(outPathW.c_str());
            return false;
        }
    }

    // ANI 输出需要多帧，直接用 convertImage 逻辑
    if (fmt == Fmt::ANI) {
        std::string srcUtf8 = pathToUtf8(srcFs);
        std::string dstUtf8 = pathToUtf8(outPath);
        if (convertImage(srcUtf8, dstUtf8, g_config.jpegQuality)) {
            std::string msg = "已保存: " + pathToUtf8(outPath.filename());
            v.showToast(msg);
            return true;
        } else {
            v.showToast(_("保存失败"));
            DeleteFileW(outPathW.c_str());
            return false;
        }
    }

    // WebP 输出：如果是动画源（GIF/ANI），委托 convertImage 处理 Animated WebP
    if (fmt == Fmt::WebP) {
        std::string srcExt = srcFs.extension().string();
        std::transform(srcExt.begin(), srcExt.end(), srcExt.begin(), ::tolower);
        if (srcExt == ".gif" || srcExt == ".ani") {
            std::string srcUtf8 = pathToUtf8(srcFs);
            std::string dstUtf8 = pathToUtf8(outPath);
            if (convertImage(srcUtf8, dstUtf8, g_config.jpegQuality)) {
                std::string msg = "已保存: " + pathToUtf8(outPath.filename());
                v.showToast(msg);
                return true;
            } else {
                v.showToast(_("保存失败"));
                DeleteFileW(outPathW.c_str());
                return false;
            }
        }
    }

    // AVIF 输出：动画源（GIF/ANI）委托 convertImage 处理 AVIF 序列
    if (fmt == Fmt::AVIF) {
        std::string srcExt = srcFs.extension().string();
        std::transform(srcExt.begin(), srcExt.end(), srcExt.begin(), ::tolower);
        if (srcExt == ".gif" || srcExt == ".ani") {
            std::string srcUtf8 = pathToUtf8(srcFs);
            std::string dstUtf8 = pathToUtf8(outPath);
            if (convertImage(srcUtf8, dstUtf8, g_config.jpegQuality)) {
                std::string msg = "已保存: " + pathToUtf8(outPath.filename());
                v.showToast(msg);
                return true;
            } else {
                v.showToast(_("保存失败"));
                DeleteFileW(outPathW.c_str());
                return false;
            }
        }
    }

    PixelData pd = decodeFile(srcPath);
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
        v.showToast(_("解码失败"));
        return false;
    }

    // ---- 编码 ----
    std::string errMsg;
    if (!doEncode(outPathW, pd.pixels->data(), pd.w, pd.h, fmt, g_config.jpegQuality, errMsg, srcPath)) {
        DeleteFileW(outPathW.c_str());
        v.showToast(std::string(_("保存失败: ")) + errMsg);
        dbgPrint("[另存为] %s: %s\n", errMsg.c_str(), srcPath.c_str());
        return false;
    }

    std::string msg = "已保存: " + pathToUtf8(outPath.filename());
    v.showToast(msg);
    dbgPrint("[另存为] %s → %s (%dx%d)\n", srcPath.c_str(),
             pathToUtf8(outPath).c_str(), pd.w, pd.h);
    return true;

#else
    return false;
#endif
}
