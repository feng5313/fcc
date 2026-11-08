// PSD/PSB 解码器 — 基于 3rd/psd_sdk (MolecularMatters, BSD-2-Clause)
// 色彩模式: RGB/灰度/CMYK; 位深: 8/16/32; 图层: 透明度/可见性/像素蒙版/图层偏移
#include "psd_codec.h"

#include "fcp_format.h"

#include "Psd.h"
#include "PsdChannel.h"
#include "PsdChannelType.h"
#include "PsdColorMode.h"
#include "PsdDocument.h"
#include "PsdImageDataSection.h"
#include "PsdLayer.h"
#include "PsdLayerMask.h"
#include "PsdLayerMaskSection.h"
#include "PsdLayerType.h"
#include "PsdMallocAllocator.h"
#include "PsdMemoryFile.h"
#include "PsdParseDocument.h"
#include "PsdParseImageDataSection.h"
#include "PsdParseLayerMaskSection.h"
#include "PsdPlanarImage.h"

namespace psdc {
namespace {

// ---------------------------------------------------------------
// 平面通道采样器: 8/16/32位样本 → 统一0..255
// (16位PSD存储0..32768; 32位float通常0..1线性)
// ---------------------------------------------------------------
struct PlanarSampler {
    const uint8_t* p8 = nullptr;
    const uint16_t* p16 = nullptr;
    const float* p32 = nullptr;

    PlanarSampler() = default;
    PlanarSampler(const void* data, unsigned bpc) {
        if (!data) return;
        if (bpc == 16)
            p16 = static_cast<const uint16_t*>(data);
        else if (bpc == 32)
            p32 = static_cast<const float*>(data);
        else
            p8 = static_cast<const uint8_t*>(data);
    }

    bool valid() const { return p8 != nullptr || p16 != nullptr || p32 != nullptr; }

    inline uint8_t at(size_t i) const {
        if (p32) {
            float v = p32[i];
            if (!(v > 0.0f)) return 0;
            if (v >= 1.0f) return 255;
            return static_cast<uint8_t>(v * 255.0f + 0.5f);
        }
        if (p16) {
            uint32_t v = p16[i];
            return static_cast<uint8_t>((v * 255u) / 32768u);
        }
        return p8[i];
    }
};

// ---------------------------------------------------------------
// UTF-16(含代理对) → UTF-8
// ---------------------------------------------------------------
std::string utf16ToUtf8(const uint16_t* s) {
    std::string out;
    if (!s) return out;
    for (size_t i = 0; s[i] != 0; ++i) {
        uint32_t cp = s[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && s[i + 1] != 0) {
            uint32_t lo = s[i + 1];
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                ++i;
            }
        } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
            continue;  // 孤立低代理丢弃
        }
        if (cp < 0x80u) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800u) {
            out += static_cast<char>(0xC0u | (cp >> 6));
            out += static_cast<char>(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
            out += static_cast<char>(0xE0u | (cp >> 12));
            out += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
            out += static_cast<char>(0x80u | (cp & 0x3Fu));
        } else {
            out += static_cast<char>(0xF0u | (cp >> 18));
            out += static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
            out += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
            out += static_cast<char>(0x80u | (cp & 0x3Fu));
        }
    }
    return out;
}

// 图层名: luni(UTF-16)优先, 否则Pascal ASCII名
std::string layerNameUtf8(const psd::Layer* layer) {
    if (layer->utf16Name) {
        std::string n = utf16ToUtf8(layer->utf16Name);
        if (!n.empty()) return n;
    }
    return layer->name.c_str();
}

// 有效可见性: 自身与全部祖先组均可见
bool effectiveVisible(const psd::Layer* layer) {
    for (const psd::Layer* p = layer; p; p = p->parent)
        if (!p->isVisible) return false;
    return true;
}

// 文档级色彩模式是否支持图层/合成解析
bool supportedColorMode(unsigned int mode) {
    return mode == psd::colorMode::RGB || mode == psd::colorMode::GRAYSCALE ||
           mode == psd::colorMode::CMYK;
}

const psd::Channel* findChannel(const psd::Layer* layer, int16_t type) {
    for (unsigned int i = 0; i < layer->channelCount; ++i) {
        const psd::Channel* c = &layer->channels[i];
        if (c->data && c->type == type) return c;
    }
    return nullptr;
}

// CMYK存储值(255=无墨) → RGB分量: R = c*k/255
inline uint8_t cmykToChannel(uint8_t ink, uint8_t k) {
    return static_cast<uint8_t>((static_cast<unsigned>(ink) * k) / 255u);
}

// ---------------------------------------------------------------
// 图层平面通道 → 交织RGBA8 (透明通道 + 像素蒙版已应用)
// 蒙版(-3)尺寸按layerMask矩形, 与图层像素坐标对齐采样, 矩形外取defaultColor
// ---------------------------------------------------------------
bool extractLayerRGBA(const psd::Document* doc, const psd::Layer* layer, int w, int h,
                      std::vector<uint8_t>& out) {
    const unsigned bpc = doc->bitsPerChannel;
    const psd::Channel* c0 = findChannel(layer, 0);
    const psd::Channel* c1 = findChannel(layer, 1);
    const psd::Channel* c2 = findChannel(layer, 2);
    const psd::Channel* c3 = findChannel(layer, 3);
    if (!c0 || !c0->data) return false;

    const psd::Channel* alphaCh = findChannel(layer, psd::channelType::TRANSPARENCY_MASK);
    const psd::Channel* maskCh = findChannel(layer, psd::channelType::LAYER_MASK);

    const PlanarSampler s0(c0->data, bpc);
    const PlanarSampler s1(c1 ? c1->data : nullptr, bpc);
    const PlanarSampler s2(c2 ? c2->data : nullptr, bpc);
    const PlanarSampler s3(c3 ? c3->data : nullptr, bpc);
    const PlanarSampler sa(alphaCh ? alphaCh->data : nullptr, bpc);

    int maskL = 0, maskT = 0, maskW = 0, maskH = 0;
    uint8_t maskDefault = 255;
    if (maskCh && layer->layerMask) {
        const psd::LayerMask* m = layer->layerMask;
        maskL = m->left;
        maskT = m->top;
        maskW = m->right - m->left;
        maskH = m->bottom - m->top;
        maskDefault = m->defaultColor;
    }
    const PlanarSampler sm((maskCh && layer->layerMask) ? maskCh->data : nullptr, bpc);
    const bool hasMask = sm.valid();

    const bool gray = (doc->colorMode == psd::colorMode::GRAYSCALE);
    const bool cmyk = (doc->colorMode == psd::colorMode::CMYK);
    const bool hasAlpha = sa.valid();

    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    out.assign(n * 4, 0);
    uint8_t* dst = out.data();
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            uint8_t r, g, b, a = 255;
            if (gray) {
                const uint8_t v = s0.at(i);
                r = g = b = v;
            } else if (cmyk) {
                const uint8_t cc = s0.at(i);
                const uint8_t mm = s1.valid() ? s1.at(i) : 0;
                const uint8_t yy = s2.valid() ? s2.at(i) : 0;
                const uint8_t k = s3.valid() ? s3.at(i) : 255;
                r = cmykToChannel(cc, k);
                g = cmykToChannel(mm, k);
                b = cmykToChannel(yy, k);
            } else {  // RGB
                r = s0.at(i);
                g = s1.valid() ? s1.at(i) : r;
                b = s2.valid() ? s2.at(i) : r;
            }
            if (hasAlpha) a = sa.at(i);
            if (hasMask) {
                const int mx = x + layer->left - maskL;
                const int my = y + layer->top - maskT;
                uint8_t mv;
                if (mx >= 0 && my >= 0 && mx < maskW && my < maskH)
                    mv = sm.at(static_cast<size_t>(my) * maskW + mx);
                else
                    mv = maskDefault;
                a = static_cast<uint8_t>((static_cast<unsigned>(a) * mv) / 255u);
            }
            dst[i * 4 + 0] = r;
            dst[i * 4 + 1] = g;
            dst[i * 4 + 2] = b;
            dst[i * 4 + 3] = a;
        }
    }
    return true;
}

// ---------------------------------------------------------------
// 内嵌合成图(平面, 画布尺寸) → RGBA8
// 通道语义按色彩模式: RGB=[R,G,B,(A)] 灰度=[G,(A)] CMYK=[C,M,Y,K,(A)]
// ---------------------------------------------------------------
bool mergedToRGBA(const psd::Document* doc, const psd::ImageDataSection* sec,
                  int W, int H, std::vector<uint8_t>& out) {
    if (!sec || sec->imageCount == 0 || !sec->images[0].data) return false;
    const unsigned bpc = doc->bitsPerChannel;
    const PlanarSampler s0(sec->images[0].data, bpc);
    if (!s0.valid()) return false;
    const PlanarSampler s1(sec->imageCount > 1 ? sec->images[1].data : nullptr, bpc);
    const PlanarSampler s2(sec->imageCount > 2 ? sec->images[2].data : nullptr, bpc);
    const PlanarSampler s3(sec->imageCount > 3 ? sec->images[3].data : nullptr, bpc);
    const PlanarSampler s4(sec->imageCount > 4 ? sec->images[4].data : nullptr, bpc);

    const bool gray = (doc->colorMode == psd::colorMode::GRAYSCALE);
    const bool cmyk = (doc->colorMode == psd::colorMode::CMYK);
    const bool hasAlpha = gray ? s1.valid() : (cmyk ? s4.valid() : s3.valid());

    const size_t np = static_cast<size_t>(W) * H;
    out.assign(np * 4, 0);
    uint8_t* dst = out.data();
    for (size_t i = 0; i < np; ++i) {
        uint8_t r, g, b, a = 255;
        if (gray) {
            const uint8_t v = s0.at(i);
            r = g = b = v;
            if (hasAlpha) a = s1.at(i);
        } else if (cmyk) {
            const uint8_t cc = s0.at(i);
            const uint8_t mm = s1.valid() ? s1.at(i) : 0;
            const uint8_t yy = s2.valid() ? s2.at(i) : 0;
            const uint8_t k = s3.valid() ? s3.at(i) : 255;
            r = cmykToChannel(cc, k);
            g = cmykToChannel(mm, k);
            b = cmykToChannel(yy, k);
            if (hasAlpha) a = s4.at(i);
        } else {  // RGB
            r = s0.at(i);
            g = s1.valid() ? s1.at(i) : r;
            b = s2.valid() ? s2.at(i) : r;
            if (hasAlpha) a = s3.at(i);
        }
        dst[i * 4 + 0] = r;
        dst[i * 4 + 1] = g;
        dst[i * 4 + 2] = b;
        dst[i * 4 + 3] = a;
    }
    return true;
}

}  // namespace

// ---------------------------------------------------------------
// 顶层结构校验(psd_sdk对截断/损坏文件会越界读+assert刷屏, 设计仅面向
// 良构输入): 在交给psd_sdk前完成长度域检查, 不合法则视为不可解码
// 布局: header(26)+len1(4)+len2(4)+len3(v1:4/v2:8)+image data(≥2字节)
// ---------------------------------------------------------------
bool structureOk(const uint8_t* data, size_t size) {
    if (!isPsdData(data, size)) return false;
    // PSD头部: sig(4)+version(2)+reserved(6)+... version在偏移4!
    const unsigned version = (static_cast<unsigned>(data[4]) << 8) | data[5];
    if (version != 1 && version != 2) return false;
    size_t p = 26;
    const int lens[] = {4, 4, version == 2 ? 8 : 4};
    for (int i = 0; i < 3; ++i) {
        if (p + static_cast<size_t>(lens[i]) > size) return false;
        uint64_t len = 0;
        for (int k = 0; k < lens[i]; ++k) len = (len << 8) | data[p + static_cast<size_t>(k)];
        p += static_cast<size_t>(lens[i]) + len;  // data start + declared length
        if (p > size) return false;
    }
    return p + 2 <= size;  // image data section: compression字段可读
}

// ---------------------------------------------------------------
// 公开API
// ---------------------------------------------------------------
bool isPsdData(const uint8_t* data, size_t size) {
    return size > 26 && data[0] == '8' && data[1] == 'B' && data[2] == 'P' && data[3] == 'S';
}

static bool loadPsdLayersImpl(const uint8_t* data, size_t size, PsdLayerDocument& outDoc,
                              std::string* err) {
    if (!isPsdData(data, size)) {
        if (err) *err = "psd: not a PSD/PSB file";
        return false;
    }
    // 截断/长度域越界 → psd_sdk会越界读+assert刷屏, 防御层直接拒绝
    if (!structureOk(data, size)) {
        if (err) *err = "psd: structure validation failed (truncated/corrupt?)";
        return false;
    }

    psd::MallocAllocator allocator;
    psd::MemoryFile file(&allocator);
    file.Open(data, static_cast<uint64_t>(size));

    psd::Document* doc = psd::CreateDocument(&file, &allocator);
    if (!doc) {
        if (err) *err = "psd_sdk: invalid document header";
        return false;
    }
    if (!supportedColorMode(doc->colorMode) || doc->bitsPerChannel < 8) {
        // 位图/索引/LAB等模式图层语义无法可靠映射, 交给stb兜底
        if (err) *err = "psd: unsupported color mode for layers";
        psd::DestroyDocument(doc, &allocator);
        return false;
    }

    outDoc.canvasW = static_cast<int>(doc->width);
    outDoc.canvasH = static_cast<int>(doc->height);

    psd::LayerMaskSection* lms = psd::ParseLayerMaskSection(doc, &file, &allocator);
    if (lms) {
        for (unsigned int i = 0; i < lms->layerCount; ++i) {
            psd::Layer* layer = &lms->layers[i];
            if (layer->type != psd::layerType::ANY) continue;  // 组边界/分隔层无像素
            const int w = layer->right - layer->left;
            const int h = layer->bottom - layer->top;
            if (layer->channelCount == 0 || w <= 0 || h <= 0) continue;

            psd::ExtractLayer(doc, &file, &allocator, layer);

            PsdLayerData ld;
            ld.name = layerNameUtf8(layer);
            ld.opacity = layer->opacity / 255.0f;
            ld.visible = effectiveVisible(layer);
            ld.offX = layer->left;
            ld.offY = layer->top;
            ld.w = w;
            ld.h = h;
            if (extractLayerRGBA(doc, layer, w, h, ld.rgba))
                outDoc.layers.push_back(std::move(ld));
        }
        psd::DestroyLayerMaskSection(lms, &allocator);
    }

    psd::DestroyDocument(doc, &allocator);
    return true;
}

static bool psdToFcpDocumentImpl(const PsdLayerDocument& psd, fcp::FcpDocument& outDoc) {
    outDoc = fcp::FcpDocument{};
    if (psd.canvasW <= 0 || psd.canvasH <= 0 || psd.layers.empty()) return false;
    outDoc.canvasW = psd.canvasW;
    outDoc.canvasH = psd.canvasH;
    outDoc.layers.reserve(psd.layers.size());
    for (const PsdLayerData& src : psd.layers) {
        fcp::FcpLayerInfo li;
        li.name = src.name.empty() ? "图层" : src.name;
        li.fccType = "normal";
        li.opacity = src.opacity;
        li.visible = src.visible;
        li.offX = src.offX;
        li.offY = src.offY;
        li.canvasW = psd.canvasW;
        li.canvasH = psd.canvasH;
        li.w = src.w;
        li.h = src.h;
        li.rgba = src.rgba;
        outDoc.layers.push_back(std::move(li));
    }
    outDoc.loaded = true;
    return true;
}

static bool decodePsdRGBAImpl(const uint8_t* data, size_t size, std::vector<uint8_t>& outRGBA,
                              int& outW, int& outH, std::string* err) {
    if (!isPsdData(data, size)) {
        if (err) *err = "psd: not a PSD/PSB file";
        return false;
    }
    // 截断/长度域越界 → psd_sdk会越界读+assert刷屏, 防御层直接拒绝(交stb兜底)
    if (!structureOk(data, size)) {
        if (err) *err = "psd: structure validation failed (truncated/corrupt?)";
        return false;
    }

    psd::MallocAllocator allocator;
    psd::MemoryFile file(&allocator);
    file.Open(data, static_cast<uint64_t>(size));

    psd::Document* doc = psd::CreateDocument(&file, &allocator);
    if (!doc) {
        if (err) *err = "psd_sdk: invalid document header";
        return false;
    }

    // 1) 内嵌合成图(PS渲染结果, 含混合模式; 最高保真)
    if (supportedColorMode(doc->colorMode) && doc->bitsPerChannel >= 8) {
        psd::ImageDataSection* merged = psd::ParseImageDataSection(doc, &file, &allocator);
        if (merged) {
            std::vector<uint8_t> rgba;
            const bool ok = mergedToRGBA(doc, merged, static_cast<int>(doc->width),
                                         static_cast<int>(doc->height), rgba);
            psd::DestroyImageDataSection(merged, &allocator);
            if (ok) {
                outW = static_cast<int>(doc->width);
                outH = static_cast<int>(doc->height);
                outRGBA = std::move(rgba);
                psd::DestroyDocument(doc, &allocator);
                return true;
            }
        }
    }
    psd::DestroyDocument(doc, &allocator);

    // 2) 无有效合成图 → 图层正常合成兜底
    PsdLayerDocument ld;
    if (loadPsdLayersImpl(data, size, ld, nullptr) && !ld.layers.empty()) {
        fcp::FcpDocument fd;
        if (psdToFcpDocumentImpl(ld, fd) && fcp::compositeFcp(fd, outRGBA)) {
            outW = ld.canvasW;
            outH = ld.canvasH;
            return true;
        }
    }

    if (err) *err = "psd: no decodable composite image or layers";
    return false;
}

// ---------------------------------------------------------------
// 公开包装: psd_sdk对损坏文件的assert后续跑可能空指针解引用(SEH),
// fcc全局/EHa+_set_se_translator保证catch(...)可捕获 → 防御性兜底
// ---------------------------------------------------------------
bool loadPsdLayers(const uint8_t* data, size_t size, PsdLayerDocument& outDoc,
                   std::string* err) {
    try {
        return loadPsdLayersImpl(data, size, outDoc, err);
    } catch (...) {
        outDoc = PsdLayerDocument{};
        if (err) *err = "psd_sdk: exception (corrupt file?)";
        return false;
    }
}

bool psdToFcpDocument(const PsdLayerDocument& psd, fcp::FcpDocument& outDoc) {
    try {
        return psdToFcpDocumentImpl(psd, outDoc);
    } catch (...) {
        outDoc = fcp::FcpDocument{};
        return false;
    }
}

bool decodePsdRGBA(const uint8_t* data, size_t size, std::vector<uint8_t>& outRGBA,
                   int& outW, int& outH, std::string* err) {
    try {
        return decodePsdRGBAImpl(data, size, outRGBA, outW, outH, err);
    } catch (...) {
        outRGBA.clear();
        outW = outH = 0;
        if (err) *err = "psd_sdk: exception (corrupt file?)";
        return false;
    }
}

}  // namespace psdc
