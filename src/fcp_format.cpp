// ============================================================================
// fcp_format.cpp — FCP 图片格式读写实现
//
// 依赖: libwebp (encode/decode), stb_image (PNG decode, zlib),
//       zip_reader.h (ZIP 解析)
// 图层编码全部使用 WebP：>64x64 有损(q95+alpha+exact), ≤64x64 无损(小图无损更小)
// ============================================================================
#include "fcp_format.h"
#include "zip_reader.h"
#include "stb_image.h"
#include "log.h"

// libwebp
#include "webp/encode.h"
#include "webp/decode.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <filesystem>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace fcp {

// ============================================================================
// CRC32 (与 editor.cpp computeCRC32 一致)
// ============================================================================
uint32_t fcpCrc32(const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static bool init = false;
    static std::once_flag once;
    std::call_once(once, [] {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320 ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    });
    (void)init;
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < len; i++)
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFF;
}

// ============================================================================
// WebP 编码: 有损 + alpha + exact
// ============================================================================
std::vector<uint8_t> encodeWebpRGBA(const uint8_t* rgba, int w, int h, float quality) {
    std::vector<uint8_t> out;
    if (!rgba || w <= 0 || h <= 0) return out;

    WebPConfig config;
    if (!WebPConfigPreset(&config, WEBP_PRESET_PHOTO, quality)) return out;
    config.exact = 1; // 保留完全透明像素的RGB值（fcc mask/擦除语义需要）

    WebPPicture pic;
    if (!WebPPictureInit(&pic)) return out;
    pic.use_argb = 1;
    pic.width = w;
    pic.height = h;
    if (!WebPPictureAlloc(&pic)) return out;
    if (!WebPPictureImportRGBA(&pic, rgba, w * 4)) {
        WebPPictureFree(&pic);
        return out;
    }

    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    pic.writer = WebPMemoryWrite;
    pic.custom_ptr = &writer;

    bool ok = WebPEncode(&config, &pic);
    WebPPictureFree(&pic);
    if (ok && writer.size > 0) {
        out.assign(writer.mem, writer.mem + writer.size);
    }
    WebPMemoryWriterClear(&writer);
    return out;
}

// WebP 无损编码 (≤64x64 小图层: 无损且通常比有损更小)
static std::vector<uint8_t> encodeWebpLosslessRGBA(const uint8_t* rgba, int w, int h) {
    std::vector<uint8_t> out;
    if (!rgba || w <= 0 || h <= 0) return out;
    WebPConfig config;
    if (!WebPConfigPreset(&config, WEBP_PRESET_DEFAULT, 90.f)) return out;
    config.lossless = 1;
    config.exact = 1;

    WebPPicture pic;
    if (!WebPPictureInit(&pic)) return out;
    pic.use_argb = 1;
    pic.width = w;
    pic.height = h;
    if (!WebPPictureAlloc(&pic)) return out;
    if (!WebPPictureImportRGBA(&pic, rgba, w * 4)) {
        WebPPictureFree(&pic);
        return out;
    }
    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    pic.writer = WebPMemoryWrite;
    pic.custom_ptr = &writer;
    bool ok = WebPEncode(&config, &pic);
    WebPPictureFree(&pic);
    if (ok && writer.size > 0)
        out.assign(writer.mem, writer.mem + writer.size);
    WebPMemoryWriterClear(&writer);
    return out;
}

// ============================================================================
// 图层字节解码: WebP → libwebp, PNG → stb_image
// ============================================================================
bool decodeLayerRGBA(const uint8_t* data, size_t size, int& outW, int& outH,
                     std::vector<uint8_t>& outRGBA, int* outSrcChannels) {
    outW = outH = 0;
    outRGBA.clear();
    if (outSrcChannels) *outSrcChannels = 0;
    if (!data || size < 12) return false;

    // WebP: RIFF....WEBP
    bool isWebp = (memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0);
    if (isWebp) {
        int w = 0, h = 0;
        uint8_t* px = WebPDecodeRGBA(data, size, &w, &h);
        if (!px || w <= 0 || h <= 0) { if (px) WebPFree(px); return false; }
        outRGBA.assign(px, px + (size_t)w * h * 4);
        WebPFree(px);
        outW = w; outH = h;
        if (outSrcChannels) *outSrcChannels = 4;
        return true;
    }

    // PNG (或其他 stb 支持格式)
    int w = 0, h = 0, ch = 0;
    unsigned char* px = stbi_load_from_memory(data, (int)size, &w, &h, &ch, 4);
    if (!px || w <= 0 || h <= 0) { if (px) stbi_image_free(px); return false; }
    outRGBA.assign(px, px + (size_t)w * h * 4);
    stbi_image_free(px);
    // 原始通道数（灰度检测用）
    int infoW, infoH, infoComp;
    if (stbi_info_from_memory(data, (int)size, &infoW, &infoH, &infoComp) && outSrcChannels)
        *outSrcChannels = infoComp;
    outW = w; outH = h;
    return true;
}

// ============================================================================
// stack.xml 属性提取（与 editor.cpp ora 解析相同的最小解析器）
// 边界限定: key 前必须是 '<' 或空白, 防止 "y=\"" 误匹配 "opacity=\"...\"" 尾部
// ============================================================================
static std::string extractAttr(const std::string& tag, const char* key) {
    std::string pat = std::string(key) + "=\"";
    size_t pos = 0;
    while ((pos = tag.find(pat, pos)) != std::string::npos) {
        if (pos == 0 || tag[pos-1] == ' ' || tag[pos-1] == '\t' ||
            tag[pos-1] == '\n' || tag[pos-1] == '<')
            break;
        pos += 1; // 前一字符不是边界(如opacity的'y="'), 继续找
    }
    if (pos == std::string::npos) return "";
    auto end = tag.find('"', pos + pat.size());
    if (end == std::string::npos) return "";
    return tag.substr(pos + pat.size(), end - pos - pat.size());
}

static bool hasAttr(const std::string& tag, const char* key) {
    return !extractAttr(tag, key).empty() || tag.find(std::string(" ") + key + "=\"") != std::string::npos;
}

// ============================================================================
// FCP/ORA 加载（公共实现）
// strictFcp=true  : 仅接受 mimetype=image/x-fcp（parseFcp）
// strictFcp=false : 接受 image/x-fcp 或 image/openraster（parseOraOrFcp, 转码用）
// ============================================================================
static bool parseLayeredImpl(const uint8_t* data, size_t size, FcpDocument& outDoc,
                             bool strictFcp) {
    outDoc = FcpDocument{};
    if (!data || size < 22) return false;

    auto entries = zipReadEntries(data, size);
    if (entries.empty()) return false;

    // 校验 mimetype（FCP身份 / ORA兼容身份）
    int mtIdx = zipFindFile(entries, "mimetype");
    if (mtIdx >= 0) {
        auto mt = zipExtractFile(data, size, entries[mtIdx]);
        std::string mtStr(mt.begin(), mt.end());
        if (strictFcp) {
            if (mtStr != kMimetype) return false;
        } else {
            if (mtStr != kMimetype && mtStr != "image/openraster") return false;
        }
    } else {
        return false;
    }

    // stack.xml
    int sIdx = zipFindFile(entries, "stack.xml");
    if (sIdx < 0) return false;
    auto xmlBytes = zipExtractFile(data, size, entries[sIdx]);
    std::string stackXml(xmlBytes.begin(), xmlBytes.end());

    // 画布尺寸（边界限定: 防止 y=" 误匹配 opacity="..." 尾部）
    {
        auto pos = stackXml.find("w=\"");
        if (pos != std::string::npos) outDoc.canvasW = std::atoi(stackXml.c_str() + pos + 3);
        pos = stackXml.find("h=\"");
        if (pos != std::string::npos) outDoc.canvasH = std::atoi(stackXml.c_str() + pos + 3);
    }
    if (outDoc.canvasW <= 0 || outDoc.canvasH <= 0) return false;

    // 第一遍: 收集图层标签 + 探测图像尺寸（不解码像素）
    // 用于Krita兼容检测: 存在图层尺寸≠画布尺寸 → stack.xml是top-down顺序
    // (Krita等第三方工具规范与OpenRaster相反), 需反转图层顺序
    struct RawLayer {
        std::string tag;
        std::string src;
        int lw = 0, lh = 0;
    };
    std::vector<RawLayer> rawLayers;
    bool hasCroppedLayer = false;
    {
        size_t searchPos = 0;
        while (true) {
            auto layerPos = stackXml.find("<layer", searchPos);
            if (layerPos == std::string::npos) break;
            auto layerEnd = stackXml.find("/>", layerPos);
            if (layerEnd == std::string::npos) break;
            std::string tag = stackXml.substr(layerPos, layerEnd - layerPos + 2);
            searchPos = layerEnd + 2;

            RawLayer rl;
            rl.tag = std::move(tag);
            rl.src = extractAttr(rl.tag, "src");
            if (rl.src.empty()) continue;
            int fi = zipFindFile(entries, rl.src);
            if (fi < 0) continue;
            auto imgBytes = zipExtractFile(data, size, entries[fi]);
            if (imgBytes.empty()) continue;
            // 探测尺寸（不解码像素）: WebP→WebPGetInfo, PNG→stbi_info
            int pw = 0, ph = 0;
            if (imgBytes.size() >= 12 && memcmp(imgBytes.data(), "RIFF", 4) == 0 &&
                memcmp(imgBytes.data() + 8, "WEBP", 4) == 0) {
                if (!WebPGetInfo(imgBytes.data(), imgBytes.size(), &pw, &ph)) {
                    pw = ph = 0;
                }
            } else {
                int iw = 0, ih = 0, ic = 0;
                if (stbi_info_from_memory(imgBytes.data(), (int)imgBytes.size(), &iw, &ih, &ic)) {
                    pw = iw; ph = ih;
                }
            }
            rl.lw = pw; rl.lh = ph;
            if (rl.lw > 0 && rl.lh > 0 &&
                (rl.lw != outDoc.canvasW || rl.lh != outDoc.canvasH))
                hasCroppedLayer = true;
            rawLayers.push_back(std::move(rl));
        }
    }

    // Krita兼容: top-down顺序反转 (与 editor.cpp/image_decoder.cpp ora加载一致)
    if (hasCroppedLayer)
        std::reverse(rawLayers.begin(), rawLayers.end());

    // 第二遍: 解码图层像素
    for (auto& rl : rawLayers) {
        const std::string& tag = rl.tag;
        FcpLayerInfo info;
        info.src = rl.src;
        info.name = extractAttr(tag, "name");
        info.fccType = extractAttr(tag, "fcc_type");
        info.curves = extractAttr(tag, "fcc_curves");
        {
            auto op = extractAttr(tag, "opacity");
            if (!op.empty()) info.opacity = (float)std::atof(op.c_str());
        }
        if (tag.find("visibility=\"hidden\"") != std::string::npos) info.visible = false;
        if (hasAttr(tag, "fcc_locked") && extractAttr(tag, "fcc_locked") == "1") info.locked = true;
        {
            auto x = extractAttr(tag, "x");
            auto y = extractAttr(tag, "y");
            if (!x.empty()) info.offX = std::atoi(x.c_str());
            if (!y.empty()) info.offY = std::atoi(y.c_str());
        }
        info.canvasW = outDoc.canvasW;
        info.canvasH = outDoc.canvasH;

        int fi = zipFindFile(entries, info.src);
        if (fi < 0) continue;
        auto imgBytes = zipExtractFile(data, size, entries[fi]);
        if (imgBytes.empty()) continue;

        int lw = 0, lh = 0, srcCh = 0;
        std::vector<uint8_t> rgba;
        if (!decodeLayerRGBA(imgBytes.data(), imgBytes.size(), lw, lh, rgba, &srcCh)) continue;
        info.w = lw; info.h = lh;
        info.isGraySource = (srcCh > 0 && srcCh <= 2);

        bool isMaskOrCurve = (info.fccType == "mask" || info.fccType == "curve" ||
                              info.fccType == "curve-text");
        if (isMaskOrCurve) {
            // eraseMask: RGBA→alpha；旧版灰度→R通道
            info.eraseMask.assign((size_t)lw * lh, 0);
            int chan = info.isGraySource ? 0 : 3;
            for (size_t i = 0; i < (size_t)lw * lh; i++)
                info.eraseMask[i] = rgba[i * 4 + chan];
        } else {
            info.rgba = std::move(rgba);
        }

        // Krita兼容画布化: 图层尺寸≠画布 → 像素铺到全画布缓冲(透明填充),
        // offX/offY归零 (与 editor.cpp 加载Krita ORA 的处理一致)
        // 目的: 重新编码后所有图层尺寸==画布 → 读取方不会误判为Krita
        // top-down顺序而错误反转图层顺序 (bottom-up规范)
        if ((lw != outDoc.canvasW || lh != outDoc.canvasH)) {
            int cw = outDoc.canvasW, ch = outDoc.canvasH;
            if (isMaskOrCurve) {
                std::vector<uint8_t> full((size_t)cw * ch, 0);
                int dX0 = std::max(0, info.offX), dY0 = std::max(0, info.offY);
                int dX1 = std::min(cw, info.offX + lw), dY1 = std::min(ch, info.offY + lh);
                int sX0 = std::max(0, -info.offX), sY0 = std::max(0, -info.offY);
                for (int y = dY0; y < dY1; y++) {
                    const uint8_t* s = info.eraseMask.data() + (size_t)(sY0 + y - dY0) * lw + sX0;
                    uint8_t* d = full.data() + (size_t)y * cw + dX0;
                    memcpy(d, s, (size_t)(dX1 - dX0));
                }
                info.eraseMask = std::move(full);
            } else {
                std::vector<uint8_t> full((size_t)cw * ch * 4, 0);
                int dX0 = std::max(0, info.offX), dY0 = std::max(0, info.offY);
                int dX1 = std::min(cw, info.offX + lw), dY1 = std::min(ch, info.offY + lh);
                int sX0 = std::max(0, -info.offX), sY0 = std::max(0, -info.offY);
                for (int y = dY0; y < dY1; y++) {
                    const uint8_t* s = info.rgba.data() + ((size_t)(sY0 + y - dY0) * lw + sX0) * 4;
                    uint8_t* d = full.data() + ((size_t)y * cw + dX0) * 4;
                    memcpy(d, s, (size_t)(dX1 - dX0) * 4);
                }
                info.rgba = std::move(full);
            }
            info.w = cw; info.h = ch;
            info.offX = 0; info.offY = 0;
        }
        outDoc.layers.push_back(std::move(info));
    }

    // metadata.json（可选）
    int mIdx = zipFindFile(entries, "metadata.json");
    if (mIdx >= 0) {
        auto mb = zipExtractFile(data, size, entries[mIdx]);
        outDoc.metadataJson.assign(mb.begin(), mb.end());
    }

    outDoc.loaded = !outDoc.layers.empty();
    if (!outDoc.loaded) {
        // 无图层条目时尝试 mergedimage.png 作为单层（第三方ORA容错）
        int miIdx = zipFindFile(entries, "mergedimage.png");
        if (miIdx >= 0) {
            auto mb = zipExtractFile(data, size, entries[miIdx]);
            int lw = 0, lh = 0, srcCh = 0;
            std::vector<uint8_t> rgba;
            if (decodeLayerRGBA(mb.data(), mb.size(), lw, lh, rgba, &srcCh) &&
                lw > 0 && lh > 0) {
                FcpLayerInfo info;
                info.name = "mergedimage";
                info.fccType = "normal";
                info.w = lw; info.h = lh;
                info.rgba = std::move(rgba);
                info.canvasW = lw; info.canvasH = lh;
                info.isGraySource = (srcCh > 0 && srcCh <= 2);
                outDoc.layers.push_back(std::move(info));
                if (outDoc.canvasW == lw && outDoc.canvasH == lh) outDoc.loaded = true;
                // mergedimage尺寸=画布时才有效; 否则仍视为失败
            }
        }
    }
    return outDoc.loaded;
}

bool parseFcp(const uint8_t* data, size_t size, FcpDocument& outDoc) {
    return parseLayeredImpl(data, size, outDoc, true);
}

bool parseOraOrFcp(const uint8_t* data, size_t size, FcpDocument& outDoc) {
    return parseLayeredImpl(data, size, outDoc, false);
}

// 公共: 读文件字节 (Windows宽字符路径 + UTF-8路径)
static bool readFileBytesImpl(const std::string& path, std::vector<uint8_t>& bytes) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return false;
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    FILE* f = _wfopen(wpath.c_str(), L"rb");
#else
    FILE* f = fopen(path.c_str(), "rb");
#endif
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return false; }
    bytes.resize((size_t)sz);
    size_t rd = fread(bytes.data(), 1, bytes.size(), f);
    fclose(f);
    return rd == bytes.size();
}

bool loadFcp(const std::string& path, FcpDocument& outDoc) {
    std::vector<uint8_t> bytes;
    if (!readFileBytesImpl(path, bytes)) return false;
    return parseFcp(bytes.data(), bytes.size(), outDoc);
}

bool loadOraOrFcp(const std::string& path, FcpDocument& outDoc) {
    std::vector<uint8_t> bytes;
    if (!readFileBytesImpl(path, bytes)) return false;
    return parseOraOrFcp(bytes.data(), bytes.size(), outDoc);
}

// ============================================================================
// FCP 合成（normal层 alpha over + mask层擦除；curve层跳过）
// 与 image_decoder.cpp ora 合成语义一致
// ============================================================================
bool compositeFcp(const FcpDocument& doc, std::vector<uint8_t>& outRGBA) {
    if (!doc.loaded || doc.canvasW <= 0 || doc.canvasH <= 0) return false;
    outRGBA.assign((size_t)doc.canvasW * doc.canvasH * 4, 0);
    uint8_t* dst = outRGBA.data();
    int cw = doc.canvasW, chh = doc.canvasH;

    for (const auto& layer : doc.layers) {
        if (!layer.visible || layer.opacity <= 0.f) continue;
        if (layer.fccType == "curve" || layer.fccType == "curve-text") continue;
        if (layer.w <= 0 || layer.h <= 0) continue;

        if (layer.fccType == "mask") {
            // 擦除已合成内容 (cx=x+ox 已由 sx/ex 裁剪保证在画布内)
            const uint8_t* mask = layer.eraseMask.data();
            int ox = layer.offX, oy = layer.offY;
            int sx = std::max(0, -ox), ex = std::min(layer.w, cw - ox);
            int sy = std::max(0, -oy), ey = std::min(layer.h, chh - oy);
            for (int y = sy; y < ey; y++) {
                int cy = y + oy;
                const uint8_t* mrow = mask + (size_t)y * layer.w;
                uint8_t* drow = dst + (size_t)cy * cw * 4;
                for (int x = sx; x < ex; x++) {
                    float erase = (mrow[x] / 255.f) * layer.opacity;
                    if (erase > 0.001f) {
                        float factor = 1.f - erase;
                        uint8_t* d = drow + (size_t)(x + ox) * 4;
                        d[0] = (uint8_t)std::clamp(d[0] * factor, 0.f, 255.f);
                        d[1] = (uint8_t)std::clamp(d[1] * factor, 0.f, 255.f);
                        d[2] = (uint8_t)std::clamp(d[2] * factor, 0.f, 255.f);
                        d[3] = (uint8_t)std::clamp(d[3] * factor, 0.f, 255.f);
                    }
                }
            }
            continue;
        }

        // normal: alpha over (非预乘, 与 image_decoder.cpp ora 合成一致)
        const uint8_t* src = layer.rgba.data();
        int ox = layer.offX, oy = layer.offY;
        int sx = std::max(0, -ox), ex = std::min(layer.w, cw - ox);
        int sy = std::max(0, -oy), ey = std::min(layer.h, chh - oy);
        for (int y = sy; y < ey; y++) {
            int cy = y + oy;
            const uint8_t* srow = src + (size_t)y * layer.w * 4;
            uint8_t* drow = dst + (size_t)cy * cw * 4;
            for (int x = sx; x < ex; x++) {
                const uint8_t* s = srow + (size_t)x * 4;
                uint8_t* d = drow + (size_t)(x + ox) * 4;
                float sa = (s[3] / 255.f) * layer.opacity;
                if (sa <= 0.f) continue;
                float da = d[3] / 255.f;
                float outA = sa + da * (1.f - sa);
                if (outA < 1e-6f) continue;
                float invOutA = 1.f / outA;
                for (int c = 0; c < 3; c++) {
                    float sv = s[c] / 255.f;
                    float dv = d[c] / 255.f;
                    d[c] = (uint8_t)std::clamp((sv * sa + dv * da * (1.f - sa)) * invOutA * 255.f, 0.f, 255.f);
                }
                d[3] = (uint8_t)std::clamp(outA * 255.f, 0.f, 255.f);
            }
        }
    }
    return true;
}

// ============================================================================
// FCP 条目构建（保存）
// ============================================================================
bool buildFcpEntries(int canvasW, int canvasH,
                     const std::vector<FcpLayerInfo>& layers,
                     const std::string& metaJson,
                     FcpAppendEntryFn append, void* userData,
                     float webpQuality,
                     void (*progress)(float, void*),
                     void* progressUser) {
    if (canvasW <= 0 || canvasH <= 0 || layers.empty()) return false;

    auto emit = [&](FcpOutEntry e) {
        e.crc32_val = fcpCrc32(e.data.data(), e.data.size());
        append(std::move(e), userData);
    };

    // 1. mimetype（必须第一个）
    {
        FcpOutEntry e;
        e.name = "mimetype";
        e.data.assign(kMimetype, kMimetype + strlen(kMimetype));
        emit(std::move(e));
    }

    // 2. 图层编码 + stack.xml
    std::string stackXml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    stackXml += "<image w=\"" + std::to_string(canvasW) + "\" h=\"" + std::to_string(canvasH) + "\">\n  <stack>\n";

    int total = (int)layers.size() + 2;
    int done = 0;
    for (size_t i = 0; i < layers.size(); i++) {
        const auto& l = layers[i];
        if (l.w <= 0 || l.h <= 0) continue;

        // mask/curve 层数据 = RGBA(0,0,0,eraseMask)
        std::vector<uint8_t> pixBuf;
        const uint8_t* pix = nullptr;
        bool isMaskOrCurve = (l.fccType == "mask" || l.fccType == "curve" || l.fccType == "curve-text");
        if (isMaskOrCurve) {
            pixBuf.resize((size_t)l.w * l.h * 4);
            for (size_t mi = 0; mi < (size_t)l.w * l.h; mi++) {
                pixBuf[mi * 4 + 0] = 0;
                pixBuf[mi * 4 + 1] = 0;
                pixBuf[mi * 4 + 2] = 0;
                uint8_t m = mi < l.eraseMask.size() ? l.eraseMask[mi] : 0;
                pixBuf[mi * 4 + 3] = m;
            }
            pix = pixBuf.data();
        } else {
            pix = l.rgba.data();
            if ((size_t)l.w * l.h * 4 > l.rgba.size()) continue;
        }

        // >64x64 用 WebP有损(q95+alpha+exact), ≤64x64 用 WebP无损; 失败交叉回退
        bool useWebp = (l.w > kWebpMinDim || l.h > kWebpMinDim);
        std::vector<uint8_t> encoded;
        if (useWebp) {
            encoded = encodeWebpRGBA(pix, l.w, l.h, webpQuality);
            if (encoded.empty())
                encoded = encodeWebpLosslessRGBA(pix, l.w, l.h); // 有损失败→无损回退
        } else {
            encoded = encodeWebpLosslessRGBA(pix, l.w, l.h);
            if (encoded.empty())
                encoded = encodeWebpRGBA(pix, l.w, l.h, webpQuality); // 无损失败→有损回退
        }
        if (encoded.empty()) {
            dbgPrint("[fcp] 警告: 图层%zu \"%s\" 编码失败(webp), 已跳过!\n", i, l.name.c_str());
            continue; // 编码失败丢弃该层(不再静默)
        }
        std::string layerFile = "data/layer" + std::to_string(i) + ".webp";
        {
            FcpOutEntry e;
            e.name = layerFile;
            e.data = std::move(encoded);
            emit(std::move(e));
        }

        std::string fccType = l.fccType.empty() ? "normal" : l.fccType;
        stackXml += "    <layer src=\"" + layerFile + "\" name=\"" + l.name + "\"";
        stackXml += " fcc_type=\"" + fccType + "\"";
        if (!l.visible) stackXml += " visibility=\"hidden\"";
        stackXml += std::string(" fcc_locked=\"") + (l.locked ? "1" : "0") + "\"";
        if (!l.curves.empty()) stackXml += " fcc_curves=\"" + l.curves + "\"";
        char buf[128];
        snprintf(buf, sizeof(buf), " opacity=\"%.2f\" x=\"%d\" y=\"%d\"/>\n",
                 l.opacity, l.offX, l.offY);
        stackXml += buf;

        done++;
        if (progress) progress((float)done / total * 0.7f, progressUser);
    }
    stackXml += "  </stack>\n</image>\n";
    {
        FcpOutEntry e;
        e.name = "stack.xml";
        e.data.assign(stackXml.begin(), stackXml.end());
        emit(std::move(e));
    }
    done++;

    // 3. metadata.json（.fcc.json sidecar 内容）
    if (!metaJson.empty()) {
        FcpOutEntry e;
        e.name = "metadata.json";
        e.data.assign(metaJson.begin(), metaJson.end());
        emit(std::move(e));
    }

    // 4. 缩略图：合成所有层 → 256px WebP(无损, 独立于图层编码策略)
    {
        FcpDocument tmp;
        tmp.loaded = true;
        tmp.canvasW = canvasW;
        tmp.canvasH = canvasH;
        tmp.layers = layers;
        std::vector<uint8_t> merged;
        if (compositeFcp(tmp, merged)) {
            int tw = canvasW, th = canvasH;
            if (tw > 256 || th > 256) {
                float s = 256.f / std::max(tw, th);
                tw = (int)(tw * s);
                th = (int)(th * s);
            }
            std::vector<uint8_t> thumb((size_t)tw * th * 4, 0);
            for (int y = 0; y < th; y++) {
                int sy = y * canvasH / th;
                for (int x = 0; x < tw; x++) {
                    int sx = x * canvasW / tw;
                    memcpy(thumb.data() + (size_t)(y * tw + x) * 4,
                           merged.data() + (size_t)(sy * canvasW + sx) * 4, 4);
                }
            }
            auto thumbWebp = encodeWebpLosslessRGBA(thumb.data(), tw, th);
            if (!thumbWebp.empty()) {
                FcpOutEntry e;
                e.name = "Thumbnails/thumbnail.webp";
                e.data = std::move(thumbWebp);
                emit(std::move(e));
            }
        }
        tmp.layers.clear();
    }
    if (progress) progress(0.8f, progressUser);
    return true;
}

// ============================================================================
// 单文件保存（STORED ZIP 写入，与 editor.cpp writeZipFile 同构）
// ============================================================================
static void writeU16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(v & 0xFF);
    out.push_back((v >> 8) & 0xFF);
}
static void writeU32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(v & 0xFF);
    out.push_back((v >> 8) & 0xFF);
    out.push_back((v >> 16) & 0xFF);
    out.push_back((v >> 24) & 0xFF);
}

struct FcpSaveCtx {
    std::vector<std::vector<uint8_t>> blobs; // name\0data 形式不适用于流式，这里直接缓存
    // 简单做法: 收集所有条目再写（与 editor.cpp writeZipFile 相同）
    std::vector<FcpOutEntry> entries;
};

static void fcpCollectEntry(FcpOutEntry entry, void* userData) {
    auto* ctx = (FcpSaveCtx*)userData;
    ctx->entries.push_back(std::move(entry));
}

static bool fcpWriteZipFile(const std::string& path, const std::vector<FcpOutEntry>& entries) {
    FILE* f = nullptr;
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen > 0 ? wlen - 1 : 0, 0);
    if (wlen > 1) MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    f = _wfopen(wpath.c_str(), L"wb");
#else
    f = fopen(path.c_str(), "wb");
#endif
    if (!f) return false;

    struct Cd {
        std::string name;
        uint32_t crc, size, offset;
    };
    std::vector<Cd> centralDir;
    uint32_t offset = 0;

    for (const auto& e : entries) {
        std::vector<uint8_t> hdr;
        writeU32(hdr, 0x04034b50);
        writeU16(hdr, 20);
        writeU16(hdr, 0);
        writeU16(hdr, 0); // STORED
        writeU16(hdr, 0);
        writeU16(hdr, 0);
        writeU32(hdr, e.crc32_val);
        writeU32(hdr, (uint32_t)e.data.size());
        writeU32(hdr, (uint32_t)e.data.size());
        writeU16(hdr, (uint16_t)e.name.size());
        writeU16(hdr, 0);
        fwrite(hdr.data(), 1, hdr.size(), f);
        fwrite(e.name.data(), 1, e.name.size(), f);
        fwrite(e.data.data(), 1, e.data.size(), f);
        centralDir.push_back({e.name, e.crc32_val, (uint32_t)e.data.size(), offset});
        offset += (uint32_t)(hdr.size() + e.name.size() + e.data.size());
    }

    uint32_t cdStart = offset;
    uint32_t cdEnd = cdStart;
    for (const auto& c : centralDir) {
        std::vector<uint8_t> cd;
        writeU32(cd, 0x02014b50);
        writeU16(cd, 20);
        writeU16(cd, 20);
        writeU16(cd, 0);
        writeU16(cd, 0);
        writeU16(cd, 0);
        writeU16(cd, 0);
        writeU32(cd, c.crc);
        writeU32(cd, c.size);
        writeU32(cd, c.size);
        writeU16(cd, (uint16_t)c.name.size());
        writeU16(cd, 0);
        writeU16(cd, 0);
        writeU16(cd, 0);
        writeU16(cd, 0);
        writeU32(cd, 0);
        writeU32(cd, c.offset);
        fwrite(cd.data(), 1, cd.size(), f);
        fwrite(c.name.data(), 1, c.name.size(), f);
        cdEnd += 46 + c.name.size();
    }

    std::vector<uint8_t> eocd;
    writeU32(eocd, 0x06054b50);
    writeU16(eocd, 0);
    writeU16(eocd, 0);
    writeU16(eocd, (uint16_t)centralDir.size());
    writeU16(eocd, (uint16_t)centralDir.size());
    writeU32(eocd, cdEnd - cdStart);
    writeU32(eocd, cdStart);
    writeU16(eocd, 0);
    fwrite(eocd.data(), 1, eocd.size(), f);
    fclose(f);
    return true;
}

bool saveFcpFile(const std::string& path, int canvasW, int canvasH,
                 const std::vector<FcpLayerInfo>& layers, const std::string& metaJson,
                 float webpQuality) {
    FcpSaveCtx ctx;
    if (!buildFcpEntries(canvasW, canvasH, layers, metaJson,
                         fcpCollectEntry, &ctx, webpQuality))
        return false;
    return fcpWriteZipFile(path, ctx.entries);
}

// ============================================================================
// 元数据 sidecar 读取: {dir}/.fcc_cache/{name}.fcc.json
// ============================================================================
std::string readSidecarFccJson(const std::string& imagePath) {
    if (imagePath.empty()) return "";
    size_t pos = imagePath.find_last_of("\\/");
    std::string dir = (pos != std::string::npos) ? imagePath.substr(0, pos) : "";
    std::string fname = (pos != std::string::npos) ? imagePath.substr(pos + 1) : imagePath;
    std::string cachePath = (dir.empty() ? ".fcc_cache" : dir + "/.fcc_cache") + "/" + fname + ".fcc.json";

    std::ifstream jf;
#ifdef _WIN32
    {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, cachePath.c_str(), -1, nullptr, 0);
        if (wlen <= 1) return "";
        std::wstring wpath(wlen - 1, 0);
        MultiByteToWideChar(CP_UTF8, 0, cachePath.c_str(), -1, wpath.data(), wlen);
        jf.open(wpath);
    }
#else
    jf.open(cachePath);
#endif
    if (!jf) return "";
    std::string content((std::istreambuf_iterator<char>(jf)), std::istreambuf_iterator<char>());
    return content;
}

} // namespace fcp
