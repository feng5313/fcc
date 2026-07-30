// ============================================================================
// fcc MPV Plugin — 音乐封面图片提取与浏览 实现
// ============================================================================
#include "music_cover.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <filesystem>

// stb_image for decoding embedded picture data — plugin-local implementation
// No STBI_ONLY_* defines: let stb handle all its supported formats (JPEG, PNG, BMP, GIF, PSD, HDR, TGA, PIC, PNM)
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#include "stb_image.h"

namespace fs = std::filesystem;

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

static std::string pathToUtf8(const fs::path& p) {
    std::wstring ws = p.wstring();
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return p.string();
    std::string s(len - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, s.data(), len, nullptr, nullptr);
    return s;
}
#else
static std::string pathToUtf8(const fs::path& p) { return p.string(); }
#endif

// ============================================================================
// 辅助：文件读取
// ============================================================================
static std::vector<uint8_t> readFileAll(const std::string& path) {
#ifdef _WIN32
    std::wstring wpath;
    {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        wpath.resize(wlen - 1);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    }
    std::ifstream f(wpath, std::ios::binary);
#else
    std::ifstream f(path, std::ios::binary);
#endif
    if (!f) return {};
    f.seekg(0, std::ios::end);
    size_t sz = (size_t)f.tellg();
    if (sz == 0 || sz > 100*1024*1024) return {};
    f.seekg(0);
    std::vector<uint8_t> data(sz);
    f.read((char*)data.data(), sz);
    return data;
}

// ============================================================================
// WIC (Windows Imaging Component) 解码 — 从内存字节解码
// 支持: TIFF, WebP (需系统编解码器), JPEG, PNG, BMP, GIF, ICO, HEIF 等
// 这是 stb_image 不支持格式 (WebP/TIFF) 的主要回退方案
// ============================================================================
#ifdef _WIN32
#include <wincodec.h>
#include <objbase.h>

// COM 初始化辅助（线程安全，仅首次调用时初始化）
static bool ensureCOM() {
    static bool s_comInitialized = []() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        return (hr == S_OK || hr == S_FALSE);
    }();
    return s_comInitialized;
}

// WIC 工厂单例：避免每次解码都创建 COM factory
static IWICImagingFactory* getWICFactory() {
    static IWICImagingFactory* s_factory = []() -> IWICImagingFactory* {
        if (!ensureCOM()) return nullptr;
        IWICImagingFactory* factory = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                      CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        return SUCCEEDED(hr) ? factory : nullptr;
    }();
    return s_factory;
}

static bool decodeViaWIC(const uint8_t* data, size_t size,
                         std::vector<uint8_t>& outRGBA, int& outW, int& outH) {
    if (!ensureCOM()) return false;
    IWICImagingFactory* factory = getWICFactory();
    if (!factory) return false;

    IWICStream* stream = nullptr;
    HRESULT hr = factory->CreateStream(&stream);
    if (FAILED(hr) || !stream) return false;

    hr = stream->InitializeFromMemory(const_cast<BYTE*>(data), (DWORD)size);
    if (FAILED(hr)) { stream->Release(); return false; }

    IWICBitmapDecoder* pDecoder = nullptr;
    hr = factory->CreateDecoderFromStream(stream, nullptr,
          WICDecodeMetadataCacheOnDemand, &pDecoder);
    if (FAILED(hr) || !pDecoder) { stream->Release(); return false; }

    IWICBitmapFrameDecode* pFrame = nullptr;
    hr = pDecoder->GetFrame(0, &pFrame);
    if (FAILED(hr) || !pFrame) {
        pDecoder->Release(); stream->Release();
        return false;
    }

    UINT w = 0, h = 0;
    pFrame->GetSize(&w, &h);
    if (w == 0 || h == 0 || w > 65535 || h > 65535) {
        pFrame->Release(); pDecoder->Release();
        stream->Release();
        return false;
    }

    IWICFormatConverter* pConv = nullptr;
    hr = factory->CreateFormatConverter(&pConv);
    if (FAILED(hr) || !pConv) {
        pFrame->Release(); pDecoder->Release();
        stream->Release();
        return false;
    }

    hr = pConv->Initialize(pFrame, GUID_WICPixelFormat32bppRGBA,
                           WICBitmapDitherTypeNone, nullptr, 0.0,
                           WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        pConv->Release(); pFrame->Release(); pDecoder->Release();
        stream->Release();
        return false;
    }

    outRGBA.resize((size_t)w * h * 4);
    hr = pConv->CopyPixels(nullptr, w * 4, (UINT)outRGBA.size(), outRGBA.data());

    pConv->Release(); pFrame->Release(); pDecoder->Release();
    stream->Release();

    if (FAILED(hr)) { outRGBA.clear(); return false; }

    outW = (int)w;
    outH = (int)h;
    pluginLog("[MusicCover] WIC 解码成功: %dx%d\n", outW, outH);
    return true;
}
#endif // _WIN32

// ============================================================================
// ffmpeg 管道解码 — 终极回退方案
// 支持所有 ffmpeg 支持的格式: WebP, TIFF, PCX, HEIF, AVIF 等
// ============================================================================
#ifdef _WIN32
static bool decodeViaFfmpegFile(const std::string& path,
                                std::vector<uint8_t>& outRGBA, int& outW, int& outH) {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);

    SECURITY_ATTRIBUTES sa = {}; sa.nLength = sizeof(sa); sa.bInheritHandle = TRUE;

    // 1. ffprobe 获取尺寸
    std::wstring cmdProbe = L"ffprobe.exe -v error -select_streams v:0 "
                            L"-show_entries stream=width,height -of csv=p=0 \"";
    cmdProbe += wpath + L"\"";

    HANDLE hRd, hWr;
    CreatePipe(&hRd, &hWr, &sa, 0);
    SetHandleInformation(hRd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = {}; si.cb = sizeof(si);
    si.hStdOutput = hWr; si.dwFlags = STARTF_USESTDHANDLES;
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(nullptr, cmdProbe.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(hWr);
    if (!ok) { CloseHandle(hRd); return false; }

    char probeOut[4096] = {};
    DWORD rd;
    ReadFile(hRd, probeOut, sizeof(probeOut) - 1, &rd, nullptr);
    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread); CloseHandle(hRd);

    int w = 0, h = 0;
    if (sscanf(probeOut, "%d,%d", &w, &h) < 2 || w <= 0 || h <= 0) return false;

    // 2. ffmpeg 解码为 RGBA raw
    std::wstring cmdFF = L"ffmpeg.exe -i \"" + wpath +
                         L"\" -vframes 1 -f rawvideo -pix_fmt rgba -loglevel error -";
    CreatePipe(&hRd, &hWr, &sa, 0);
    SetHandleInformation(hRd, HANDLE_FLAG_INHERIT, 0);
    si = {}; si.cb = sizeof(si);
    si.hStdOutput = hWr; si.dwFlags = STARTF_USESTDHANDLES;
    pi = {};
    ok = CreateProcessW(nullptr, cmdFF.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(hWr);
    if (!ok) { CloseHandle(hRd); return false; }

    size_t need = (size_t)w * h * 4;
    outRGBA.resize(need);
    size_t got = 0;
    while (got < need) {
        DWORD chunkRd;
        if (!ReadFile(hRd, outRGBA.data() + got, (DWORD)(need - got), &chunkRd, nullptr)
            || chunkRd == 0) break;
        got += chunkRd;
    }
    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread); CloseHandle(hRd);

    if (got != need) { outRGBA.clear(); return false; }

    outW = w; outH = h;
    pluginLog("[MusicCover] ffmpeg 解码成功: %dx%d (%s)\n", w, h, path.c_str());
    return true;
}
#endif // _WIN32

// ============================================================================
// 统一图像字节解码器: stb_image → WIC → ffmpeg(tempfile)
// data/size: 原始图像字节 (JPEG, PNG, WebP, TIFF, BMP, GIF 等)
// filePath: 可选，DIRECTORY_FILE 时用于 ffmpeg 直接读取文件 (避免 temp)
// ============================================================================
static bool decodeImageData(const uint8_t* data, size_t size,
                            const std::string& filePath,
                            std::vector<uint8_t>& outRGBA, int& outW, int& outH) {
    // 1. stb_image (JPEG, PNG, BMP, GIF, PSD, TGA, HDR, PNM, PIC)
    {
        int w, h, ch;
        unsigned char* px = stbi_load_from_memory(data, (int)size, &w, &h, &ch, 4);
        if (px) {
            outRGBA.assign(px, px + (size_t)w * h * 4);
            outW = w; outH = h;
            stbi_image_free(px);
            return true;
        }
    }

    // 2. WIC (TIFF, WebP, HEIF, ICO — 依赖系统编解码器)
#ifdef _WIN32
    if (decodeViaWIC(data, size, outRGBA, outW, outH))
        return true;
#endif

    // 3. ffmpeg (终极回退 — 支持一切)
#ifdef _WIN32
    if (!filePath.empty()) {
        // DIRECTORY_FILE: ffmpeg 直接读文件
        if (decodeViaFfmpegFile(filePath, outRGBA, outW, outH))
            return true;
    } else {
        // EMBEDDED: 写临时文件后用 ffmpeg 解码
        wchar_t tmpDir[MAX_PATH];
        GetTempPathW(MAX_PATH, tmpDir);
        wchar_t tmpFile[MAX_PATH];
        GetTempFileNameW(tmpDir, L"cover", 0, tmpFile);
        FILE* tf = nullptr;
        std::wstring wtmp(tmpFile);
        tf = _wfopen(wtmp.c_str(), L"wb");
        if (tf) {
            fwrite(data, 1, size, tf);
            fclose(tf);
            int ulen = WideCharToMultiByte(CP_UTF8, 0, tmpFile, -1, nullptr, 0, nullptr, nullptr);
            std::string utf8Path(ulen - 1, 0);
            WideCharToMultiByte(CP_UTF8, 0, tmpFile, -1, utf8Path.data(), ulen, nullptr, nullptr);
            bool ok = decodeViaFfmpegFile(utf8Path, outRGBA, outW, outH);
            _wremove(wtmp.c_str());
            if (ok) return true;
        }
    }
#endif

    return false;
}

// ============================================================================
// 字节序辅助
// ============================================================================
static uint32_t readSyncsafe(const uint8_t* p) {
    return ((uint32_t)(p[0] & 0x7F) << 21) |
           ((uint32_t)(p[1] & 0x7F) << 14) |
           ((uint32_t)(p[2] & 0x7F) << 7) |
           ((uint32_t)(p[3] & 0x7F));
}
static uint32_t readBE32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint32_t readLE32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ============================================================================
// ID3v2 APIC 提取
// ============================================================================
static std::vector<std::vector<uint8_t>> extractID3v2APIC(const std::vector<uint8_t>& data) {
    std::vector<std::vector<uint8_t>> results;
    if (data.size() < 10) return results;
    if (data[0] != 'I' || data[1] != 'D' || data[2] != '3') return results;

    uint8_t majorVer = data[3];
    uint32_t tagSize = readSyncsafe(&data[6]);
    if (tagSize == 0 || tagSize > data.size() - 10) return results;

    size_t pos = 10;
    size_t end = 10 + tagSize;

    // 扩展头跳过
    if (data[5] & 0x40) {
        if (majorVer == 3) { if (pos + 4 > end) return results; pos += readBE32(&data[pos]); }
        else if (majorVer == 4) { if (pos + 4 > end) return results; pos += readSyncsafe(&data[pos]); }
    }

    while (pos + 10 <= end) {
        char frameId[5] = {};
        uint32_t frameSize = 0;

        if (majorVer == 2) {
            memcpy(frameId, &data[pos], 3);
            frameSize = ((uint32_t)data[pos+3]<<16) | ((uint32_t)data[pos+4]<<8) | data[pos+5];
            pos += 6;
            if (memcmp(frameId, "PIC", 3) != 0) { pos += frameSize; continue; }
            // PIC: encoding(1) + format(3) + pictype(1) + desc(nul) + data
            if (pos + 5 > end) break;
            pos += 5;
            while (pos < end && data[pos] != 0) pos++;
            if (pos < end) pos++;
            if (pos + frameSize > end) break;
            results.emplace_back(data.begin() + pos, data.begin() + pos + frameSize);
            pos += frameSize;
        } else {
            memcpy(frameId, &data[pos], 4);
            if (frameId[0] == 0) break;
            frameSize = (majorVer == 4) ? readSyncsafe(&data[pos+4]) : readBE32(&data[pos+4]);
            pos += 10;
            if (frameSize == 0 || pos + frameSize > end) break;
            if (memcmp(frameId, "APIC", 4) == 0) {
                size_t fp = pos;
                if (fp >= end) break;
                fp++; // encoding
                while (fp < end && data[fp] != 0) fp++; // MIME
                if (fp < end) fp++;
                if (fp >= end) break;
                fp++; // picture type
                uint8_t enc = data[pos];
                if (enc == 1 || enc == 2) {
                    while (fp+1 < end && !(data[fp]==0 && data[fp+1]==0)) fp += 2;
                    if (fp+1 < end) fp += 2;
                } else {
                    while (fp < end && data[fp] != 0) fp++;
                    if (fp < end) fp++;
                }
                if (fp < pos + frameSize)
                    results.emplace_back(data.begin()+fp, data.begin()+pos+frameSize);
            }
            pos += frameSize;
        }
    }
    return results;
}

// ============================================================================
// FLAC PICTURE 块提取
// ============================================================================
static std::vector<std::vector<uint8_t>> extractFLACPictures(const std::vector<uint8_t>& data) {
    std::vector<std::vector<uint8_t>> results;
    if (data.size() < 4) return results;
    if (data[0]!='f'||data[1]!='L'||data[2]!='a'||data[3]!='C') return results;

    size_t pos = 4;
    bool lastBlock = false;
    while (!lastBlock && pos + 4 <= data.size()) {
        uint8_t blockType = data[pos] & 0x7F;
        lastBlock = (data[pos] & 0x80) != 0;
        uint32_t blockLen = ((uint32_t)data[pos+1]<<16)|((uint32_t)data[pos+2]<<8)|data[pos+3];
        pos += 4;
        if (pos + blockLen > data.size()) break;

        if (blockType == 6) { // PICTURE
            if (blockLen < 32) { pos += blockLen; continue; }
            size_t fp = pos + 4; // skip picture type
            uint32_t mimeLen = readBE32(&data[fp]); fp += 4;
            if (fp + mimeLen > pos + blockLen) { pos += blockLen; continue; }
            fp += mimeLen;
            if (fp + 4 > pos + blockLen) { pos += blockLen; continue; }
            uint32_t descLen = readBE32(&data[fp]); fp += 4;
            if (fp + descLen > pos + blockLen) { pos += blockLen; continue; }
            fp += descLen + 16; // skip desc,w,h,depth,colors
            if (fp + 4 > pos + blockLen) { pos += blockLen; continue; }
            uint32_t picLen = readBE32(&data[fp]); fp += 4;
            if (fp + picLen > pos + blockLen) { pos += blockLen; continue; }
            results.emplace_back(data.begin()+fp, data.begin()+fp+picLen);
        }
        pos += blockLen;
    }
    return results;
}

// ============================================================================
// Vorbis COMMENT METADATA_BLOCK_PICTURE 提取
// ============================================================================
static const int8_t b64tab[256] = {
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63, 52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
    -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14, 15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
    -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40, 41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
};

static std::vector<uint8_t> b64decode(const std::string& s) {
    std::vector<uint8_t> out;
    out.reserve(s.size() * 3 / 4);
    int val = 0, bits = 0;
    for (char c : s) {
        int8_t d = b64tab[(uint8_t)c];
        if (d < 0) continue;
        val = (val << 6) | d;
        bits += 6;
        if (bits >= 8) { bits -= 8; out.push_back((uint8_t)((val >> bits) & 0xFF)); }
    }
    return out;
}

static std::vector<std::vector<uint8_t>> extractVorbisPictures(const std::vector<uint8_t>& data) {
    std::vector<std::vector<uint8_t>> results;
    if (data.size() < 7) return results;

    size_t pos = 0;
    // Detect format
    if (data.size() >= 7 && data[0]==1 && data[1]=='v'&&data[2]=='o') pos = 7;       // OGG Vorbis
    else if (data.size() >= 8 && memcmp(data.data(),"OpusTags",8)==0) pos = 8;         // Opus
    // else: assume raw Vorbis comment block

    if (pos + 4 > data.size()) return results;
    uint32_t vendorLen = readLE32(&data[pos]); pos += 4;
    if (pos + vendorLen > data.size()) return results;
    pos += vendorLen;
    if (pos + 4 > data.size()) return results;
    uint32_t commentCount = readLE32(&data[pos]); pos += 4;

    for (uint32_t i = 0; i < commentCount && pos < data.size(); i++) {
        if (pos + 4 > data.size()) break;
        uint32_t cLen = readLE32(&data[pos]); pos += 4;
        if (pos + cLen > data.size()) break;
        std::string comment((const char*)&data[pos], cLen);
        pos += cLen;

        const char* prefix = "METADATA_BLOCK_PICTURE=";
        size_t plen = strlen(prefix);
        if (comment.size() > plen && comment.compare(0, plen, prefix) == 0) {
            auto decoded = b64decode(comment.substr(plen));
            // decoded is a FLAC PICTURE block (without block header)
            if (decoded.size() >= 32) {
                size_t fp = 4; // skip type
                uint32_t mimeLen = readBE32(&decoded[fp]); fp += 4;
                if (fp + mimeLen > decoded.size()) continue;
                fp += mimeLen;
                if (fp + 4 > decoded.size()) continue;
                uint32_t descLen = readBE32(&decoded[fp]); fp += 4;
                if (fp + descLen > decoded.size()) continue;
                fp += descLen + 16;
                if (fp + 4 > decoded.size()) continue;
                uint32_t picLen = readBE32(&decoded[fp]); fp += 4;
                if (fp + picLen > decoded.size()) continue;
                results.emplace_back(decoded.begin()+fp, decoded.begin()+fp+picLen);
            }
        }
    }
    return results;
}

// ============================================================================
// MP4/M4A covr atom 提取
// ============================================================================
static std::vector<std::vector<uint8_t>> extractMP4Pictures(const std::vector<uint8_t>& data) {
    std::vector<std::vector<uint8_t>> results;
    if (data.size() < 8) return results;

    // Recursive atom traversal
    struct Range { size_t s, e; };
    std::vector<Range> stack;
    stack.push_back({0, data.size()});

    while (!stack.empty()) {
        auto [s, e] = stack.back();
        stack.pop_back();
        size_t pos = s;
        while (pos + 8 <= e) {
            uint32_t atomSize = readBE32(&data[pos]);
            char type[5] = {};
            memcpy(type, &data[pos+4], 4);
            size_t atomEnd;
            size_t hdr = 8;
            if (atomSize == 1) {
                if (pos + 16 > e) break;
                uint64_t ext = 0;
                for (int i = 0; i < 8; i++) ext = (ext<<8) | data[pos+8+i];
                atomEnd = pos + ext;
                hdr = 16;
            } else if (atomSize == 0) {
                atomEnd = e;
            } else {
                atomEnd = pos + atomSize;
            }
            if (atomEnd > e) atomEnd = e;

            if (memcmp(type, "covr", 4) == 0) {
                size_t dp = pos + hdr;
                while (dp + 8 <= atomEnd) {
                    uint32_t dSize = readBE32(&data[dp]);
                    if (memcmp(&data[dp+4], "data", 4) == 0 && dSize >= 16) {
                        uint32_t payLen = dSize - 16;
                        if (dp + 16 + payLen <= atomEnd)
                            results.emplace_back(data.begin()+dp+16, data.begin()+dp+16+payLen);
                    }
                    if (dSize < 8) break;
                    dp += dSize;
                }
            } else if (memcmp(type,"moov",4)==0||memcmp(type,"udta",4)==0||
                       memcmp(type,"meta",4)==0||memcmp(type,"ilst",4)==0||
                       memcmp(type,"mdia",4)==0||memcmp(type,"trak",4)==0||
                       memcmp(type,"minf",4)==0||memcmp(type,"stbl",4)==0) {
                size_t cs = pos + hdr;
                if (memcmp(type,"meta",4)==0) cs += 4;
                if (cs < atomEnd) stack.push_back({cs, atomEnd});
            }
            pos = atomEnd;
            if (pos <= s) break;
        }
    }
    return results;
}

// ============================================================================
// APE tag 封面提取
// ============================================================================
static std::vector<std::vector<uint8_t>> extractAPEPictures(const std::vector<uint8_t>& data) {
    std::vector<std::vector<uint8_t>> results;
    if (data.size() < 32) return results;

    size_t apePos = std::string::npos;
    for (size_t i = data.size() - 32; i > 0; i--) {
        if (data.size()-i >= 8 && memcmp(&data[i], "APETAGEX", 8) == 0) {
            apePos = i; break;
        }
    }
    if (apePos == std::string::npos || apePos + 32 > data.size()) return results;

    uint32_t tagSize = readBE32(&data[apePos+12]);
    uint32_t itemCount = readBE32(&data[apePos+16]);
    if (tagSize < 32 || apePos + tagSize > data.size()) return results;

    size_t pos = apePos + 32;
    size_t end = apePos + tagSize;

    for (uint32_t i = 0; i < itemCount && pos + 8 < end; i++) {
        uint32_t itemSize = readBE32(&data[pos]); pos += 4;
        pos += 4; // flags
        size_t keyStart = pos;
        while (pos < end && data[pos] != 0) pos++;
        if (pos >= end) break;
        std::string key((const char*)&data[keyStart], pos - keyStart);
        pos++;
        if (pos + itemSize > end) break;
        if (key.find("Cover Art") != std::string::npos && itemSize > 0) {
            size_t ds = pos;
            while (ds < pos + itemSize && data[ds] != 0) ds++;
            if (ds < pos + itemSize) ds++;
            if (ds < pos + itemSize)
                results.emplace_back(data.begin()+ds, data.begin()+pos+itemSize);
        }
        pos += itemSize;
    }
    return results;
}

// ============================================================================
// MusicCover 实现
// ============================================================================

void MusicCover::updateFingerprint() {
    if (m_idx < 0 || m_idx >= (int)m_items.size()) {
        m_fingerprint.clear();
        return;
    }
    const auto& item = m_items[m_idx];
    if (item.source == Source::DIRECTORY_FILE) {
        // 外部图片：同路径=同图片
        m_fingerprint = "F:" + item.filePath;
    } else if (item.source == Source::EMBEDDED && item.itemLabel == "fcc.jpg") {
        // 程序内嵌 fcc.jpg：固定标识
        m_fingerprint = "fcc.jpg";
    } else if (item.source == Source::EMBEDDED) {
        // 音乐内嵌封面：尺寸+采样校验和，切歌同图可跳过重传 / 避免假 version++
        uint32_t sum = (uint32_t)item.rawData.size();
        const size_t n = item.rawData.size();
        const size_t step = std::max<size_t>(1, n / 64);
        for (size_t i = 0; i < n; i += step)
            sum = sum * 16777619u ^ item.rawData[i];
        char buf[64];
        if (item.decW > 0 && item.decH > 0)
            snprintf(buf, sizeof(buf), "E:%ux%u:%08x", (unsigned)item.decW,
                     (unsigned)item.decH, sum);
        else
            snprintf(buf, sizeof(buf), "E:%zu:%08x", n, sum);
        m_fingerprint = buf;
    } else {
        m_fingerprint.clear();
    }
}

const std::string& MusicCover::fingerprint() const {
    return m_fingerprint;
}

void MusicCover::buildEmbedded(const std::string& musicPath) {
    auto data = readFileAll(musicPath);
    if (data.empty()) return;

    // Extract extension safely (avoid fs::path locale issues with UTF-8 Chinese paths)
    size_t dotPos = musicPath.rfind('.');
    std::string ext;
    if (dotPos != std::string::npos) {
        ext = musicPath.substr(dotPos);
        for (auto& c : ext) c = (char)tolower(c);
    }

    std::vector<std::vector<uint8_t>> pics;

    if (ext == ".mp3" || ext == ".aac" || ext == ".aiff" || ext == ".aif") {
        pics = extractID3v2APIC(data);
    } else if (ext == ".flac") {
        pics = extractFLACPictures(data);
        // Some FLAC files have ID3v2 tags prepended (no fLaC signature at start)
        if (pics.empty()) pics = extractID3v2APIC(data);
    } else if (ext == ".ogg" || ext == ".oga" || ext == ".opus") {
        pics = extractVorbisPictures(data);
    } else if (ext == ".m4a" || ext == ".mp4" || ext == ".alac") {
        pics = extractMP4Pictures(data);
        if (pics.empty()) pics = extractID3v2APIC(data);
    } else if (ext == ".wma") {
        // WMA/ASF — try ID3v2 as fallback
        pics = extractID3v2APIC(data);
    } else if (ext == ".ape") {
        pics = extractAPEPictures(data);
    } else {
        pics = extractID3v2APIC(data);
        if (pics.empty()) pics = extractAPEPictures(data);
    }

    int validCount = 0;
    for (size_t i = 0; i < pics.size(); i++) {
        size_t rawSize = pics[i].size();
        Item item;
        item.source = Source::EMBEDDED;
        item.rawData = std::move(pics[i]);
        item.itemLabel = "Cover " + std::to_string(validCount + 1);
        // 立即验证可解码性：跳过损坏/不支持格式的内嵌图片
        // 避免后续 getPixels 失败导致 display override 永远不更新
        if (ensureDecoded(item)) {
            m_items.push_back(std::move(item));
            validCount++;
        } else {
            pluginLog("[音乐封面] 跳过无法解码的内嵌图片 (%zu bytes, %s)\n",
                      rawSize, ext.c_str());
        }
    }
    pluginLog("[音乐封面] 提取到 %zu 张内嵌图片 (%s)，有效 %d 张\n",
              pics.size(), ext.c_str(), validCount);
}

void MusicCover::buildDirectory(const std::string& musicPath) {
    // On Windows, construct fs::path from wide string to handle UTF-8 paths correctly
#ifdef _WIN32
    std::wstring wpath;
    {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, musicPath.c_str(), -1, nullptr, 0);
        if (wlen > 0) {
            wpath.resize(wlen - 1);
            MultiByteToWideChar(CP_UTF8, 0, musicPath.c_str(), -1, wpath.data(), wlen);
        }
    }
    fs::path musicFile = fs::path(wpath);
#else
    fs::path musicFile = fs::path(musicPath);
#endif
    fs::path dir = musicFile.parent_path();
    if (!fs::is_directory(dir)) return;

    static const char* imgExts[] = {
        ".jpg", ".jpeg", ".png", ".gif", ".webp", ".bmp", ".tif", ".tiff"
    };

    std::vector<fs::path> dirImages;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        std::string ext = entry.path().extension().string();
        for (auto& c : ext) c = (char)tolower(c);
        for (auto ie : imgExts) {
            if (ext == ie) { dirImages.push_back(entry.path()); break; }
        }
    }
    std::sort(dirImages.begin(), dirImages.end());

    int validCount = 0;
    for (const auto& imgPath : dirImages) {
        Item item;
        item.source = Source::DIRECTORY_FILE;
        item.filePath = pathToUtf8(imgPath);
        item.itemLabel = imgPath.filename().string();
        // 立即预解码验证：避免后续 navigate/select 时在主线程惰性解码，
        // 防止 WIC COM 创建/ffmpeg 管道子进程阻塞主线程导致卡住十几秒。
        if (ensureDecoded(item)) {
            m_items.push_back(std::move(item));
            validCount++;
        } else {
            pluginLog("[音乐封面] 跳过无法解码的目录图片: %s\n", item.filePath.c_str());
        }
    }
    pluginLog("[音乐封面] 目录图片: %zu 张，有效 %d 张\n", dirImages.size(), validCount);
}

int MusicCover::build(const std::string& musicPath) {
    pluginLog("[封面] build 调用: musicPath='%s' lastPath='%s' items=%zu\n",
              musicPath.c_str(), m_lastPath.c_str(), m_items.size());
    if (musicPath == m_lastPath && !m_items.empty()) return (int)m_items.size();

    reset();
    m_lastPath = musicPath;
    m_buildGen++;

    // 1. Music's embedded images (提取后直接作为可显示封面，不依赖mpv渲染)
    buildEmbedded(musicPath);

    // 2. Program's embedded fcc.jpg
    {
        const uint8_t* jpgData = nullptr;
        int jpgSize = 0;
        if (getEmbeddedFccPng(&jpgData, &jpgSize) && jpgData && jpgSize > 0) {
            Item item;
            item.source = Source::EMBEDDED;
            item.rawData.assign(jpgData, jpgData + jpgSize);
            item.itemLabel = "fcc.jpg";
            // 立即预解码：避免首次导航到 fcc.jpg 时触发惰性解码阻塞主线程
            if (ensureDecoded(item)) {
                m_items.push_back(std::move(item));
            }
        }
    }

    // 3. Directory images
    buildDirectory(musicPath);

    // 无任何封面时添加fcc.jpg作为兜底
    if (m_items.empty()) {
        const uint8_t* jpgData = nullptr;
        int jpgSize = 0;
        if (getEmbeddedFccPng(&jpgData, &jpgSize) && jpgData && jpgSize > 0) {
            Item item;
            item.source = Source::EMBEDDED;
            item.rawData.assign(jpgData, jpgData + jpgSize);
            item.itemLabel = "fcc.jpg";
            if (ensureDecoded(item)) {
                m_items.push_back(std::move(item));
            }
        }
    }

    pluginLog("[音乐封面] 封面列表构建完成: %zu 项\n", m_items.size());

    // 默认选中 fcc.jpg (程序内嵌封面), 而非第一张音乐内嵌封面
    m_idx = 0;
    for (int i = 0; i < (int)m_items.size(); i++) {
        if (m_items[i].itemLabel == "fcc.jpg") {
            m_idx = i;
            break;
        }
    }

    updateFingerprint();
    return (int)m_items.size();
}

int MusicCover::navigate(int direction) {
    if (m_items.size() <= 1) return m_idx;
    int n = (int)m_items.size();
    m_idx = ((m_idx + direction) % n + n) % n;
    updateFingerprint();
    return m_idx;
}

bool MusicCover::navigateToLabel(const std::string& label) {
    if (label.empty()) return false;
    for (int i = 0; i < (int)m_items.size(); i++) {
        if (m_items[i].itemLabel == label) {
            m_idx = i;
            updateFingerprint();
            return true;
        }
    }
    // Backward compat: fcc.png → fcc.jpg rename
    if (label == "fcc.png") {
        for (int i = 0; i < (int)m_items.size(); i++) {
            if (m_items[i].itemLabel == "fcc.jpg") {
                m_idx = i;
                updateFingerprint();
                pluginLog("[封面] 兼容恢复: fcc.png → fcc.jpg\n");
                return true;
            }
        }
    }
    pluginLog("[封面] navigateToLabel('%s') 未找到匹配 (count=%zu idx0='%s')\n",
              label.c_str(), m_items.size(),
              m_items.empty() ? "" : m_items[0].itemLabel.c_str());
    return false;
}

bool MusicCover::navigateToFirstMusicEmbedded() {
    for (int i = 0; i < (int)m_items.size(); i++) {
        // 跳过程序内嵌 fcc.jpg，只找音乐文件自身的内嵌封面
        if (m_items[i].source == Source::EMBEDDED && m_items[i].itemLabel != "fcc.jpg") {
            m_idx = i;
            updateFingerprint();
            pluginLog("[封面] 选中第一张音乐内嵌封面: idx=%d label='%s'\n", i, m_items[i].itemLabel.c_str());
            return true;
        }
    }
    return false;
}

bool MusicCover::select(int idx) {
    if (idx < 0 || idx >= (int)m_items.size()) return false;
    m_idx = idx;
    updateFingerprint();
    return true;
}

int MusicCover::itemSourceAt(int idx) const {
    if (idx < 0 || idx >= (int)m_items.size()) return 0;
    return (int)m_items[idx].source;
}

const std::string& MusicCover::itemLabelAt(int idx) const {
    if (idx < 0 || idx >= (int)m_items.size()) return m_emptyLabel;
    return m_items[idx].itemLabel;
}

bool MusicCover::loadExternalFile(const std::string& path) {
    if (path.empty()) return false;
    Item item;
    item.source = Source::DIRECTORY_FILE;
    item.filePath = path;
    size_t lastSlash = path.find_last_of("/\\");
    item.itemLabel = (lastSlash != std::string::npos) ? path.substr(lastSlash + 1) : path;
    if (!ensureDecoded(item)) {
        pluginLog("[音乐封面] 加载外部文件解码失败: %s\n", path.c_str());
        return false;
    }
    m_items.push_back(std::move(item));
    m_idx = (int)m_items.size() - 1;
    updateFingerprint();
    pluginLog("[音乐封面] 加载外部文件: %s (idx=%d)\n", path.c_str(), m_idx);
    return true;
}

void MusicCover::reset() {
    m_items.clear();
    m_idx = 0;
    m_lastPath.clear();
    m_fingerprint.clear();
}

const std::string& MusicCover::label() const {
    if (m_idx < 0 || m_idx >= (int)m_items.size()) return m_emptyLabel;
    return m_items[m_idx].itemLabel;
}

bool MusicCover::isDirectoryFile() const {
    if (m_idx < 0 || m_idx >= (int)m_items.size()) return false;
    return m_items[m_idx].source == Source::DIRECTORY_FILE;
}

const std::string& MusicCover::sourcePath() const {
    static const std::string empty;
    if (m_idx < 0 || m_idx >= (int)m_items.size()) return empty;
    if (m_items[m_idx].source != Source::DIRECTORY_FILE) return empty;
    return m_items[m_idx].filePath;
}

bool MusicCover::ensureDecoded(Item& item) {
    if (item.decoded) return item.decW > 0;

    if (item.source == Source::DIRECTORY_FILE) {
        auto fileData = readFileAll(item.filePath);
        if (fileData.empty()) return false;
        if (!decodeImageData(fileData.data(), fileData.size(), item.filePath,
                             item.decodedRGBA, item.decW, item.decH)) {
            pluginLog("[MusicCover] 解码失败(所有方式): %s\n", item.filePath.c_str());
            return false;
        }
        item.decoded = true;
    } else if (item.source == Source::EMBEDDED) {
        if (!decodeImageData(item.rawData.data(), item.rawData.size(), "",
                             item.decodedRGBA, item.decW, item.decH)) {
            pluginLog("[MusicCover] decode FAILED: %s (%zu bytes)\n",
                      item.itemLabel.c_str(), item.rawData.size());
            return false;
        }
        item.decoded = true;
    }
    return item.decW > 0;
}

bool MusicCover::getPixels(const uint8_t** outPx, int* outW, int* outH) {
    if (m_idx < 0 || m_idx >= (int)m_items.size()) return false;
    if (m_items[m_idx].source == Source::DEFAULT) return false;

    auto& item = m_items[m_idx];
    if (!ensureDecoded(item)) return false;

    // 返回原始解码像素，letterbox通过3D shader UV映射处理
    *outPx = item.decodedRGBA.data();
    *outW = item.decW;
    *outH = item.decH;
    return true;
}

bool MusicCover::getRawData(const uint8_t** outData, int* outSize) const {
    if (!outData || !outSize) return false;
    if (m_idx < 0 || m_idx >= (int)m_items.size()) return false;
    const auto& item = m_items[m_idx];
    if (item.source != Source::EMBEDDED) return false;
    if (item.rawData.empty()) return false;
    *outData = item.rawData.data();
    *outSize = (int)item.rawData.size();
    return true;
}

MusicCover::ThumbResult MusicCover::resolveThumbnail(const std::string& musicPath,
                                                     const std::string& savedLabel,
                                                     int maxDim) {
    ThumbResult out;
    if (musicPath.empty()) return out;
    if (maxDim <= 0) maxDim = 128;

    MusicCover local;
    if (local.build(musicPath) <= 0) return out;

    int firstEmbedded = -1; // 音乐文件内嵌（排除 fcc.jpg）
    int fccIdx = -1;
    int savedIdx = -1;

    for (int i = 0; i < local.count(); i++) {
        const std::string& lab = local.itemLabelAt(i);
        int src = local.itemSourceAt(i);
        bool isFcc = (lab == "fcc.jpg" || lab == "fcc.png");
        if (isFcc) {
            if (fccIdx < 0) fccIdx = i;
            continue;
        }
        // Source::EMBEDDED == 1
        if (src == (int)Source::EMBEDDED && firstEmbedded < 0)
            firstEmbedded = i;
        if (!savedLabel.empty() && lab == savedLabel)
            savedIdx = i;
    }

    // 优先级: 内嵌 cover → .fcc.json 标签 → fcc.jpg
    int pick = -1;
    if (firstEmbedded >= 0) {
        // 内嵌存在时，若 .fcc.json 指定了某一张内嵌封面则用它，否则用第一张内嵌
        if (savedIdx >= 0 && local.itemSourceAt(savedIdx) == (int)Source::EMBEDDED)
            pick = savedIdx;
        else
            pick = firstEmbedded;
    } else if (savedIdx >= 0) {
        pick = savedIdx; // 目录图片等
    } else if (fccIdx >= 0) {
        pick = fccIdx;
    } else if (local.count() > 0) {
        pick = 0;
    }
    if (pick < 0 || !local.select(pick)) return out;

    const uint8_t* px = nullptr;
    int w = 0, h = 0;
    if (!local.getPixels(&px, &w, &h) || !px || w <= 0 || h <= 0) return out;

    out.origW = w;
    out.origH = h;

    if (w > maxDim || h > maxDim) {
        double scale = std::min((double)maxDim / w, (double)maxDim / h);
        int tw = (int)(w * scale);
        int th = (int)(h * scale);
        if (tw < 1) tw = 1;
        if (th < 1) th = 1;
        out.rgba.resize((size_t)tw * th * 4);
        for (int dy = 0; dy < th; dy++) {
            int srcY0 = (int)((double)dy / scale);
            int srcY1 = (int)((double)(dy + 1) / scale);
            if (srcY1 > h) srcY1 = h;
            if (srcY0 >= h) srcY0 = h - 1;
            for (int dx = 0; dx < tw; dx++) {
                int srcX0 = (int)((double)dx / scale);
                int srcX1 = (int)((double)(dx + 1) / scale);
                if (srcX1 > w) srcX1 = w;
                if (srcX0 >= w) srcX0 = w - 1;
                long long r = 0, g = 0, b = 0, a = 0;
                int cnt = 0;
                for (int sy = srcY0; sy < srcY1; sy++) {
                    for (int sx = srcX0; sx < srcX1; sx++) {
                        const uint8_t* p = px + ((size_t)sy * w + sx) * 4;
                        r += p[0]; g += p[1]; b += p[2]; a += p[3];
                        cnt++;
                    }
                }
                if (cnt == 0) cnt = 1;
                uint8_t* q = out.rgba.data() + ((size_t)dy * tw + dx) * 4;
                q[0] = (uint8_t)(r / cnt);
                q[1] = (uint8_t)(g / cnt);
                q[2] = (uint8_t)(b / cnt);
                q[3] = (uint8_t)(a / cnt);
            }
        }
        out.w = tw;
        out.h = th;
    } else {
        out.rgba.assign(px, px + (size_t)w * h * 4);
        out.w = w;
        out.h = h;
    }
    out.ok = !out.rgba.empty();
    return out;
}
