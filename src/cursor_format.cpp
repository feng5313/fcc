// ============================================================================
// cursor_format.cpp — CUR / ANI / XCursor 格式纯 C++ 实现
//
// 参照 win2xcur (Python) 的解析逻辑：
//   - parser/cur.py: ICO/CUR 格式解析
//   - parser/ani.py: ANI (RIFF/ACON) 动画解析
//   - parser/xcursor.py: X11 Xcursor 格式解析
//   - writer/windows.py: CUR/ANI 编码
//   - writer/x11.py: XCursor 编码
//
// CUR/ICO 内部使用 PNG 或 BMP 存储图像数据。
// 解码依赖 stb_image (PNG/BMP from memory)。
// 编码使用 stb_image_write (PNG)。
// ============================================================================
#include "cursor_format.h"
#include "stb_image.h"
#include "stb_image_write.h"

#include <cstring>
#include <cstdlib>
#include <unordered_map>

namespace cursor {

// ---------------------------------------------------------------------------
// 小端读取辅助
// ---------------------------------------------------------------------------
static uint16_t rdU16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}
static uint32_t rdU32(const uint8_t* p) {
    return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24));
}
static void wrU16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}
static void wrU32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static bool readBytes(const uint8_t* data, size_t size, size_t offset,
                      size_t len, const uint8_t*& out) {
    if (offset + len > size) return false;
    out = data + offset;
    return true;
}

// ---------------------------------------------------------------------------
// alpha 辅助
// ---------------------------------------------------------------------------
void premultiplyAlpha(uint8_t* rgba, size_t count) {
    for (size_t i = 0; i < count; i++) {
        uint8_t a = rgba[i * 4 + 3];
        float af = a / 255.0f;
        rgba[i * 4 + 0] = (uint8_t)(rgba[i * 4 + 0] * af);
        rgba[i * 4 + 1] = (uint8_t)(rgba[i * 4 + 1] * af);
        rgba[i * 4 + 2] = (uint8_t)(rgba[i * 4 + 2] * af);
    }
}

void unpremultiplyAlpha(uint8_t* rgba, size_t count) {
    for (size_t i = 0; i < count; i++) {
        uint8_t a = rgba[i * 4 + 3];
        if (a > 0) {
            float af = 255.0f / a;
            rgba[i * 4 + 0] = (uint8_t)(rgba[i * 4 + 0] * af);
            rgba[i * 4 + 1] = (uint8_t)(rgba[i * 4 + 1] * af);
            rgba[i * 4 + 2] = (uint8_t)(rgba[i * 4 + 2] * af);
        }
    }
}

// ---------------------------------------------------------------------------
// 格式检测
// ---------------------------------------------------------------------------
bool isCUR(const uint8_t* data, size_t size) {
    if (size < 6) return false;
    // ICONDIR: reserved(2)=0, type(2)=2(cur), count(2)
    return rdU16(data) == 0 && rdU16(data + 2) == 2;
}

bool isANI(const uint8_t* data, size_t size) {
    if (size < 12) return false;
    // RIFF signature + size + ACON type
    if (std::memcmp(data, "RIFF", 4) != 0) return false;
    if (std::memcmp(data + 8, "ACON", 4) != 0) return false;
    return true;
}

bool isXCursor(const uint8_t* data, size_t size) {
    if (size < 4) return false;
    return std::memcmp(data, "Xcur", 4) == 0;
}

bool isCursorExt(const std::string& ext) {
    return ext == ".cur" || ext == ".ani" || ext == ".xcur";
}

// ---------------------------------------------------------------------------
// 解码 ICO/CUR 内部图像数据（PNG 或 ICO-BMP）→ RGBA
// ICO-BMP 格式: BITMAPINFOHEADER + 可选调色板 + XOR mask + AND mask
// 支持: 1/4/8/24/32 bpp
// ---------------------------------------------------------------------------
static bool decodePNG_BMP(const uint8_t* data, size_t size,
                          std::vector<uint8_t>& rgba, int& w, int& h) {
    // 先检测是否为 PNG (magic: 89 50 4E 47)
    if (size >= 4 && data[0] == 0x89 && data[1] == 0x50 &&
        data[2] == 0x4E && data[3] == 0x47) {
        int ch = 0;
        uint8_t* pixels = stbi_load_from_memory(data, (int)size, &w, &h, &ch, 4);
        if (!pixels) return false;
        rgba.assign(pixels, pixels + (size_t)w * h * 4);
        stbi_image_free(pixels);
        return true;
    }
    // ICO-internal BMP: BITMAPINFOHEADER (biSize=40)
    if (size >= 40 && rdU32(data) == 40) {
        int32_t biWidth   = (int32_t)rdU32(data + 4);
        int32_t biHeight2 = (int32_t)rdU32(data + 8); // doubled (XOR+AND)
        uint16_t biBitCount = rdU16(data + 14);

        if (biWidth <= 0 || biHeight2 <= 0) return false;
        int imgW = biWidth;
        int imgH = biHeight2 / 2; // real height (XOR mask only)

        uint32_t biClrUsed = rdU32(data + 32);
        int paletteEntries = 0;
        if (biBitCount <= 8) {
            paletteEntries = (biClrUsed > 0) ? (int)biClrUsed : (1 << biBitCount);
        }
        size_t pixelOffset = 40 + (size_t)paletteEntries * 4;

        // XOR mask row size (4-byte aligned)
        size_t xorRowBytes;
        switch (biBitCount) {
            case 1:  xorRowBytes = (((size_t)imgW + 31) / 32) * 4; break;
            case 4:  xorRowBytes = (((size_t)imgW + 7) / 8) * 4; break;
            case 8:  xorRowBytes = (((size_t)imgW + 3) / 4) * 4; break;
            case 24: xorRowBytes = (((size_t)imgW * 3 + 3) / 4) * 4; break;
            case 32: xorRowBytes = (size_t)imgW * 4; break;
            default: return false;
        }
        size_t xorMaskSize = xorRowBytes * imgH;
        // AND mask row size (1-bpp, 4-byte aligned)
        size_t andRowBytes = (((size_t)imgW + 31) / 32) * 4;
        size_t andOffset = pixelOffset + xorMaskSize;

        rgba.assign((size_t)imgW * imgH * 4, 0);

        // Decode XOR mask
        for (int y = 0; y < imgH; y++) {
            size_t srcRow = pixelOffset + (size_t)(imgH - 1 - y) * xorRowBytes;
            for (int x = 0; x < imgW; x++) {
                size_t dstOff = ((size_t)y * imgW + x) * 4;
                if (biBitCount == 32) {
                    size_t off = srcRow + (size_t)x * 4;
                    if (off + 3 >= size) return false;
                    rgba[dstOff + 0] = data[off + 2];
                    rgba[dstOff + 1] = data[off + 1];
                    rgba[dstOff + 2] = data[off + 0];
                    rgba[dstOff + 3] = data[off + 3];
                } else if (biBitCount == 24) {
                    size_t off = srcRow + (size_t)x * 3;
                    if (off + 2 >= size) return false;
                    rgba[dstOff + 0] = data[off + 2];
                    rgba[dstOff + 1] = data[off + 1];
                    rgba[dstOff + 2] = data[off + 0];
                    rgba[dstOff + 3] = 255;
                } else if (biBitCount == 8) {
                    if (srcRow + (size_t)x >= size) return false;
                    uint8_t idx = data[srcRow + x];
                    size_t palOff = 40 + (size_t)idx * 4;
                    if (palOff + 3 >= size) return false;
                    rgba[dstOff + 0] = data[palOff + 2];
                    rgba[dstOff + 1] = data[palOff + 1];
                    rgba[dstOff + 2] = data[palOff + 0];
                    rgba[dstOff + 3] = 255;
                } else if (biBitCount == 4) {
                    size_t byteOff = srcRow + (size_t)x / 2;
                    if (byteOff >= size) return false;
                    uint8_t b = data[byteOff];
                    uint8_t idx = (x & 1) ? (b & 0x0F) : ((b >> 4) & 0x0F);
                    size_t palOff = 40 + (size_t)idx * 4;
                    if (palOff + 3 >= size) return false;
                    rgba[dstOff + 0] = data[palOff + 2];
                    rgba[dstOff + 1] = data[palOff + 1];
                    rgba[dstOff + 2] = data[palOff + 0];
                    rgba[dstOff + 3] = 255;
                } else if (biBitCount == 1) {
                    size_t byteOff = srcRow + (size_t)x / 8;
                    if (byteOff >= size) return false;
                    uint8_t bit = (data[byteOff] >> (7 - (x % 8))) & 1;
                    size_t palOff = 40 + (size_t)bit * 4;
                    if (palOff + 3 >= size) return false;
                    rgba[dstOff + 0] = data[palOff + 2];
                    rgba[dstOff + 1] = data[palOff + 1];
                    rgba[dstOff + 2] = data[palOff + 0];
                    rgba[dstOff + 3] = 255;
                }
            }
        }

        // Apply AND mask for transparency (1-bit, applies to all bpp except 32 which uses alpha channel)
        if (biBitCount != 32 || true) {
            // Even 32-bpp may have AND mask in some cursors
            if (andOffset + (size_t)imgH * andRowBytes <= size) {
                for (int y = 0; y < imgH; y++) {
                    size_t srcRow = andOffset + (size_t)(imgH - 1 - y) * andRowBytes;
                    for (int x = 0; x < imgW; x++) {
                        if (srcRow + (size_t)x / 8 >= size) break;
                        uint8_t bit = (data[srcRow + x / 8] >> (7 - (x % 8))) & 1;
                        if (bit) {
                            rgba[((size_t)y * imgW + x) * 4 + 3] = 0;
                        }
                    }
                }
            }
        }

        w = imgW; h = imgH;
        return true;
    }
    // Fallback: try stb_image
    int ch = 0;
    uint8_t* pixels = stbi_load_from_memory(data, (int)size, &w, &h, &ch, 4);
    if (!pixels) return false;
    rgba.assign(pixels, pixels + (size_t)w * h * 4);
    stbi_image_free(pixels);
    return true;
}

// PNG 编码到内存的回调
struct PngMemCtx {
    std::vector<uint8_t> data;
};
static void pngWriteCb(void* ctx, void* data, int size) {
    auto* p = (PngMemCtx*)ctx;
    auto* src = (uint8_t*)data;
    p->data.insert(p->data.end(), src, src + size);
}

// ===========================================================================
// CUR (ICO type=2) 解码
// ===========================================================================
bool decodeCUR(const uint8_t* data, size_t size, std::vector<CursorFrame>& outFrames) {
    if (size < 6) return false;

    // ICONDIR: reserved(2), type(2), count(2)
    uint16_t type = rdU16(data + 2);
    uint16_t count = rdU16(data + 4);
    if (count == 0) return false;

    // 选择面积最大的帧（与 fcc ICO 解码策略一致）
    int bestIdx = -1;
    int bestArea = -1;
    size_t headerEnd = 6 + (size_t)count * 16;
    if (headerEnd > size) return false;

    struct DirEntry {
        uint8_t w, h;
        uint16_t hotX, hotY;
        uint32_t dataSize, dataOffset;
    };
    std::vector<DirEntry> entries(count);

    for (int i = 0; i < count; i++) {
        const uint8_t* e = data + 6 + i * 16;
        uint8_t w = e[0]; if (w == 0) w = 256;
        uint8_t h = e[1]; if (h == 0) h = 256;
        entries[i].w = w;
        entries[i].h = h;
        entries[i].hotX = rdU16(e + 4);
        entries[i].hotY = rdU16(e + 6);
        entries[i].dataSize = rdU32(e + 8);
        entries[i].dataOffset = rdU32(e + 12);
        int area = w * h;
        if (area > bestArea) {
            bestArea = area;
            bestIdx = i;
        }
    }
    if (bestIdx < 0) return false;

    auto& de = entries[bestIdx];
    if (de.dataOffset + de.dataSize > size) return false;

    const uint8_t* imgData = data + de.dataOffset;
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (!decodePNG_BMP(imgData, de.dataSize, rgba, w, h)) return false;

    CursorFrame frame;
    CursorImage img;
    img.rgba = std::move(rgba);
    img.width = w;
    img.height = h;
    img.hotX = de.hotX;
    img.hotY = de.hotY;
    img.nominal = w;
    frame.images.push_back(std::move(img));
    frame.delay = 0.0;
    outFrames.push_back(std::move(frame));
    return true;
}

// ===========================================================================
// ANI (RIFF/ACON) 解码
// ===========================================================================

// 在 ANI 的 RIFF 结构中读取 chunk
struct RiffChunk {
    char id[4];
    uint32_t size;
    size_t dataOffset;
};

// 从 offset 读取一个 chunk header
static bool readChunk(const uint8_t* data, size_t size, size_t offset, RiffChunk& out) {
    if (offset + 8 > size) return false;
    std::memcpy(out.id, data + offset, 4);
    out.size = rdU32(data + offset + 4);
    out.dataOffset = offset + 8;
    return true;
}

bool decodeANI(const uint8_t* data, size_t size, std::vector<CursorFrame>& outFrames) {
    if (!isANI(data, size)) return false;

    // RIFF header: "RIFF" + size(4) + "ACON"(4) = 12 bytes
    size_t offset = 12;

    // 找 anih chunk
    uint32_t frameCount = 0, stepCount = 0;
    uint32_t displayRate = 0, flags = 0;
    bool gotAnih = false;

    // 先扫描找到 anih
    while (offset + 8 <= size) {
        RiffChunk chunk;
        if (!readChunk(data, size, offset, chunk)) break;

        if (std::memcmp(chunk.id, "anih", 4) == 0) {
            // anih header: 9 × uint32 = 36 bytes
            if (chunk.size < 36) return false;
            const uint8_t* d = data + chunk.dataOffset;
            uint32_t hdrSize = rdU32(d);      // should be 36
            frameCount = rdU32(d + 4);
            stepCount = rdU32(d + 8);
            /* width, height, bitcount, planes — unused */
            displayRate = rdU32(d + 28);
            flags = rdU32(d + 32);
            gotAnih = true;
            break; // anih is always first chunk after RIFF header
        }
        // skip
        offset = chunk.dataOffset + chunk.size;
        if (offset & 1) offset++; // word align
    }

    if (!gotAnih) return false;

    // raw BMP not supported (flags & 1 == 0 means raw BMP)
    if (!(flags & 0x1)) return false;

    // 继续扫描：LIST(frami) → icon chunks, seq , rate
    std::vector<CursorFrame> rawFrames; // frameCount frames
    std::vector<uint32_t> order;         // sequence
    std::vector<uint32_t> delays;        // rate (ms)

    // Default order: 0..frameCount-1
    order.resize(stepCount > 0 ? stepCount : frameCount);
    for (uint32_t i = 0; i < order.size(); i++) order[i] = i;

    delays.resize(stepCount > 0 ? stepCount : frameCount);
    for (uint32_t i = 0; i < delays.size(); i++) delays[i] = displayRate;

    while (offset + 8 <= size) {
        RiffChunk chunk;
        if (!readChunk(data, size, offset, chunk)) break;

        if (std::memcmp(chunk.id, "LIST", 4) == 0) {
            // LIST type
            if (chunk.dataOffset + 4 > size) break;
            char listType[4];
            std::memcpy(listType, data + chunk.dataOffset, 4);

            if (std::memcmp(listType, "fram", 4) == 0) {
                // Parse icon sub-chunks
                size_t subOffset = chunk.dataOffset + 4;
                size_t listEnd = chunk.dataOffset + chunk.size;

                for (uint32_t i = 0; i < frameCount && subOffset + 8 <= listEnd; i++) {
                    RiffChunk sub;
                    if (!readChunk(data, size, subOffset, sub)) break;
                    if (std::memcmp(sub.id, "icon", 4) == 0) {
                        // Each icon is a complete .cur file
                        const uint8_t* curData = data + sub.dataOffset;
                        std::vector<CursorFrame> curFrames;
                        if (decodeCUR(curData, sub.size, curFrames) && !curFrames.empty()) {
                            rawFrames.push_back(curFrames[0]);
                        } else {
                            // fallback: try decode as raw image
                            rawFrames.push_back(CursorFrame{});
                        }
                    }
                    subOffset = sub.dataOffset + sub.size;
                    if (subOffset & 1) subOffset++;
                }
            }
        } else if (std::memcmp(chunk.id, "seq ", 4) == 0) {
            order.clear();
            uint32_t n = chunk.size / 4;
            for (uint32_t i = 0; i < n; i++) {
                order.push_back(rdU32(data + chunk.dataOffset + i * 4));
            }
        } else if (std::memcmp(chunk.id, "rate", 4) == 0) {
            delays.clear();
            uint32_t n = chunk.size / 4;
            for (uint32_t i = 0; i < n; i++) {
                delays.push_back(rdU32(data + chunk.dataOffset + i * 4));
            }
        }

        offset = chunk.dataOffset + chunk.size;
        if (offset & 1) offset++;
    }

    if (rawFrames.empty()) return false;

    // 按顺序展开帧
    for (size_t i = 0; i < order.size() && i < delays.size(); i++) {
        uint32_t idx = order[i];
        if (idx >= rawFrames.size()) continue;
        if (rawFrames[idx].images.empty()) continue;
        CursorFrame f = rawFrames[idx].clone();
        f.delay = delays[i] / 60.0; // ANI rate: 1/60 sec units → seconds
        outFrames.push_back(std::move(f));
    }

    return !outFrames.empty();
}

// ===========================================================================
// XCursor (X11) 解码
// ===========================================================================
bool decodeXCursor(const uint8_t* data, size_t size, std::vector<CursorFrame>& outFrames) {
    if (!isXCursor(data, size)) return false;
    if (size < 16) return false;

    // File header: magic(4), header_size(4), version(4), toc_size(4)
    uint32_t headerSize = rdU32(data + 4);
    uint32_t version = rdU32(data + 8);
    uint32_t tocSize = rdU32(data + 12);

    if (version != 0x00010000) return false;

    // TOC: tocSize × (type(4), subtype(4), position(4))
    if (headerSize + tocSize * 12 > size) return false;

    struct TocEntry {
        uint32_t type;
        uint32_t subtype; // nominal size
        uint32_t position;
    };
    std::vector<TocEntry> toc;
    toc.reserve(tocSize);
    for (uint32_t i = 0; i < tocSize; i++) {
        const uint8_t* p = data + headerSize + i * 12;
        toc.push_back({rdU32(p), rdU32(p + 4), rdU32(p + 8)});
    }

    // Group by nominal size: images_by_size[nominal] = [(image, delay), ...]
    std::unordered_map<uint32_t, std::vector<std::pair<CursorImage, double>>> bySize;

    for (auto& e : toc) {
        if (e.type != 0xFFFD0002) continue; // CHUNK_IMAGE

        if (e.position + 36 > size) continue;
        const uint8_t* h = data + e.position;
        uint32_t hdrSize2   = rdU32(h);
        uint32_t chunkType   = rdU32(h + 4);
        uint32_t nominalSize = rdU32(h + 8);
        uint32_t ver         = rdU32(h + 12);
        uint32_t width       = rdU32(h + 16);
        uint32_t height      = rdU32(h + 20);
        uint32_t xOff        = rdU32(h + 24);
        uint32_t yOff        = rdU32(h + 28);
        uint32_t delay       = rdU32(h + 32);

        (void)hdrSize2; (void)ver;

        if (width > 0x7FFF || height > 0x7FFF) continue;

        size_t pixelBytes = (size_t)width * height * 4;
        size_t imgStart = e.position + 36;
        if (imgStart + pixelBytes > size) continue;

        // Copy and unpremultiply alpha
        std::vector<uint8_t> rgba(data + imgStart, data + imgStart + pixelBytes);
        unpremultiplyAlpha(rgba.data(), (size_t)width * height);

        CursorImage img;
        img.rgba = std::move(rgba);
        img.width = (int)width;
        img.height = (int)height;
        img.hotX = (int)xOff;
        img.hotY = (int)yOff;
        img.nominal = (int)nominalSize;

        bySize[nominalSize].push_back({std::move(img), delay / 1000.0});
    }

    if (bySize.empty()) return false;

    // 同步所有尺寸：每个尺寸的帧数必须相同
    // 取第一个尺寸的帧数作为参考
    size_t numFrames = bySize.begin()->second.size();
    for (auto& [_, vec] : bySize) {
        if (vec.size() != numFrames) return false;
    }

    // 组装帧
    for (size_t i = 0; i < numFrames; i++) {
        CursorFrame frame;
        double delay = 0;
        for (auto& [_, vec] : bySize) {
            frame.images.push_back(vec[i].first.clone());
            delay = vec[i].second;
        }
        frame.delay = delay;
        outFrames.push_back(std::move(frame));
    }

    return !outFrames.empty();
}

// ===========================================================================
// CUR 编码
// ===========================================================================
std::vector<uint8_t> encodeCUR(const CursorFrame& frame) {
    // 只用第一个图像（单分辨率）
    if (frame.images.empty()) return {};
    const auto& img = frame.images[0];

    // 编码为 PNG
    PngMemCtx pngCtx;
    stbi_write_png_to_func(pngWriteCb, &pngCtx, img.width, img.height, 4, img.rgba.data(), img.width * 4);

    // ICONDIR(6) + ICONDIRENTRY(16) + PNG data
    std::vector<uint8_t> result(6 + 16 + pngCtx.data.size());

    // ICONDIR: reserved=0, type=2(cur), count=1
    wrU16(result.data(), 0);
    wrU16(result.data() + 2, 2);
    wrU16(result.data() + 4, 1);

    // ICONDIRENTRY
    uint8_t* dir = result.data() + 6;
    uint8_t w = (img.width >= 256) ? 0 : (uint8_t)img.width;
    uint8_t h = (img.height >= 256) ? 0 : (uint8_t)img.height;
    dir[0] = w;     // width (0=256)
    dir[1] = h;     // height (0=256)
    dir[2] = 0;     // color count
    dir[3] = 0;     // reserved
    wrU16(dir + 4, (uint16_t)img.hotX);
    wrU16(dir + 6, (uint16_t)img.hotY);
    wrU32(dir + 8, (uint32_t)pngCtx.data.size());  // size
    wrU32(dir + 12, 6 + 16);                        // offset

    // PNG data
    std::memcpy(result.data() + 22, pngCtx.data.data(), pngCtx.data.size());

    return result;
}

// ===========================================================================
// ICO 编码 (多分辨率, PNG-based, type=1 icon)
// ===========================================================================
std::vector<uint8_t> encodeICO(const CursorFrame& frame) {
    if (frame.images.empty()) return {};

    // 合规尺寸检查
    static const int validSizes[] = {16, 24, 32, 48, 64, 128, 256};
    const int numValidSizes = (int)(sizeof(validSizes) / sizeof(validSizes[0]));

    // 筛选合规的图像
    struct IcoEntry {
        const CursorImage* img;
        std::vector<uint8_t> pngData;
    };
    std::vector<IcoEntry> entries;
    for (const auto& img : frame.images) {
        // 检查是否为合规尺寸 (正方形)
        if (img.width != img.height) continue;
        bool valid = false;
        for (int i = 0; i < numValidSizes; i++) {
            if (img.width == validSizes[i]) { valid = true; break; }
        }
        if (!valid) continue;
        // 编码为 PNG
        PngMemCtx pngCtx;
        stbi_write_png_to_func(pngWriteCb, &pngCtx, img.width, img.height, 4, img.rgba.data(), img.width * 4);
        if (pngCtx.data.empty()) continue;
        entries.push_back({&img, std::move(pngCtx.data)});
    }

    if (entries.empty()) return {};

    uint16_t count = (uint16_t)entries.size();

    // 计算偏移: ICONDIR(6) + count * ICONDIRENTRY(16) = header
    uint32_t headerSize = 6 + (uint32_t)count * 16;

    // 构建结果
    std::vector<uint8_t> result;
    result.reserve(headerSize);
    // ICONDIR: reserved=0, type=1(icon), count
    uint8_t icondir[6] = {0};
    wrU16(icondir + 2, 1);  // type=1 (icon)
    wrU16(icondir + 4, count);
    result.insert(result.end(), icondir, icondir + 6);

    // ICONDIRENTRY + 收集 PNG 数据偏移
    uint32_t dataOffset = headerSize;
    std::vector<std::pair<uint32_t, uint32_t>> entryMeta; // (size, offset)
    for (int i = 0; i < (int)entries.size(); i++) {
        uint8_t dir[16] = {0};
        uint8_t w = (entries[i].img->width >= 256) ? 0 : (uint8_t)entries[i].img->width;
        uint8_t h = (entries[i].img->height >= 256) ? 0 : (uint8_t)entries[i].img->height;
        dir[0] = w;
        dir[1] = h;
        dir[2] = 0; // color count (0 = >=256 colors)
        dir[3] = 0; // reserved
        wrU16(dir + 4, 1);  // planes
        wrU16(dir + 6, 32); // bit count
        wrU32(dir + 8, (uint32_t)entries[i].pngData.size());  // size
        wrU32(dir + 12, dataOffset);  // offset
        result.insert(result.end(), dir, dir + 16);
        entryMeta.push_back({(uint32_t)entries[i].pngData.size(), dataOffset});
        dataOffset += (uint32_t)entries[i].pngData.size();
    }

    // 追加 PNG 数据
    for (auto& e : entries) {
        result.insert(result.end(), e.pngData.begin(), e.pngData.end());
    }

    return result;
}

// ===========================================================================
// ANI 编码
// ===========================================================================
std::vector<uint8_t> encodeANI(const std::vector<CursorFrame>& frames) {
    if (frames.empty()) return {};

    // 构建 anih header (36 bytes)
    uint8_t anih[36];
    wrU32(anih + 0, 36);                       // header size
    wrU32(anih + 4, (uint32_t)frames.size());   // frame count
    wrU32(anih + 8, (uint32_t)frames.size());   // step count
    wrU32(anih + 12, 0);                        // width (unused)
    wrU32(anih + 16, 0);                        // height (unused)
    wrU32(anih + 20, 32);                       // bit count
    wrU32(anih + 24, 1);                        // planes
    wrU32(anih + 28, 1);                        // default display rate (1/60s)
    wrU32(anih + 32, 0x01);                     // flags: ICON_FLAG (cursor data)

    // 构建 LIST "fram" + icon chunks
    std::vector<uint8_t> listBody;
    for (auto& frame : frames) {
        std::vector<uint8_t> curFile = encodeCUR(frame);
        if (curFile.empty()) continue;

        // icon chunk header
        uint8_t iconHdr[8];
        std::memcpy(iconHdr, "icon", 4);
        wrU32(iconHdr + 4, (uint32_t)curFile.size());
        listBody.insert(listBody.end(), iconHdr, iconHdr + 8);
        listBody.insert(listBody.end(), curFile.begin(), curFile.end());
        // word align
        if (curFile.size() & 1) listBody.push_back(0);
    }

    // 构建 rate chunk
    std::vector<uint8_t> rateBody;
    for (auto& frame : frames) {
        uint32_t r = (uint32_t)(frame.delay * 60.0 + 0.5);
        if (r == 0) r = 1;
        uint8_t rb[4];
        wrU32(rb, r);
        rateBody.insert(rateBody.end(), rb, rb + 4);
    }
    uint8_t rateHdr[8];
    std::memcpy(rateHdr, "rate", 4);
    wrU32(rateHdr + 4, (uint32_t)rateBody.size());

    // anih chunk header
    uint8_t anihHdr[8];
    std::memcpy(anihHdr, "anih", 4);
    wrU32(anihHdr + 4, sizeof(anih));

    // LIST header: "LIST" + size + "fram"
    uint32_t listSize = (uint32_t)listBody.size() + 4;
    uint8_t listHdr[12];
    std::memcpy(listHdr, "LIST", 4);
    wrU32(listHdr + 4, listSize);
    std::memcpy(listHdr + 8, "fram", 4);

    // 组装 body
    std::vector<uint8_t> body;
    body.insert(body.end(), anihHdr, anihHdr + 8);
    body.insert(body.end(), anih, anih + sizeof(anih));
    body.insert(body.end(), listHdr, listHdr + 12);
    body.insert(body.end(), listBody.begin(), listBody.end());
    body.insert(body.end(), rateHdr, rateHdr + 8);
    body.insert(body.end(), rateBody.begin(), rateBody.end());

    // RIFF header: "RIFF" + size + "ACON"
    uint32_t riffSize = (uint32_t)body.size() + 4;
    std::vector<uint8_t> result(12);
    std::memcpy(result.data(), "RIFF", 4);
    wrU32(result.data() + 4, riffSize);
    std::memcpy(result.data() + 8, "ACON", 4);
    result.insert(result.end(), body.begin(), body.end());

    return result;
}

// ===========================================================================
// XCursor 编码
// ===========================================================================
std::vector<uint8_t> encodeXCursor(const std::vector<CursorFrame>& frames) {
    // 收集所有 chunks: (type, subtype, data)
    struct Chunk {
        uint32_t type;
        uint32_t subtype;
        std::vector<uint8_t> data;
    };
    std::vector<Chunk> chunks;

    for (auto& frame : frames) {
        for (auto& img : frame.images) {
            // Image header (36 bytes) + pixel data
            std::vector<uint8_t> hdr(36);
            wrU32(hdr.data() + 0, 36);           // header size
            wrU32(hdr.data() + 4, 0xFFFD0002);   // chunk type = IMAGE
            wrU32(hdr.data() + 8, (uint32_t)img.nominal);  // nominal size
            wrU32(hdr.data() + 12, 1);           // version
            wrU32(hdr.data() + 16, (uint32_t)img.width);
            wrU32(hdr.data() + 20, (uint32_t)img.height);
            wrU32(hdr.data() + 24, (uint32_t)img.hotX);
            wrU32(hdr.data() + 28, (uint32_t)img.hotY);
            uint32_t delayMs = (uint32_t)(frame.delay * 1000.0 + 0.5);
            if (delayMs == 0) delayMs = 50;
            wrU32(hdr.data() + 32, delayMs);

            // Premultiply alpha
            std::vector<uint8_t> pixels = img.rgba;
            premultiplyAlpha(pixels.data(), (size_t)img.width * img.height);

            std::vector<uint8_t> chunkData;
            chunkData.insert(chunkData.end(), hdr.begin(), hdr.end());
            chunkData.insert(chunkData.end(), pixels.begin(), pixels.end());

            chunks.push_back({0xFFFD0002, (uint32_t)img.nominal, std::move(chunkData)});
        }
    }

    if (chunks.empty()) return {};

    // File header: magic(4) + header_size(4) + version(4) + toc_count(4) = 16
    uint32_t headerSize = 16;
    uint32_t tocCount = (uint32_t)chunks.size();

    std::vector<uint8_t> result;
    result.resize(headerSize);
    std::memcpy(result.data(), "Xcur", 4);
    wrU32(result.data() + 4, headerSize);
    wrU32(result.data() + 8, 0x00010000);  // version
    wrU32(result.data() + 12, tocCount);

    // TOC: tocCount × 12 bytes
    size_t tocStart = headerSize;
    size_t dataStart = tocStart + tocCount * 12;
    result.resize(dataStart, 0);

    // Write TOC + data
    size_t offset = dataStart;
    for (size_t i = 0; i < chunks.size(); i++) {
        // TOC entry
        uint8_t tocEntry[12];
        wrU32(tocEntry, chunks[i].type);
        wrU32(tocEntry + 4, chunks[i].subtype);
        wrU32(tocEntry + 8, (uint32_t)offset);
        result.insert(result.begin() + tocStart + i * 12,
                      tocEntry, tocEntry + 12);
        // re-calculate since insert shifted
    }

    // Recalculate because we used insert in a bad way — rebuild properly
    result.clear();
    result.resize(dataStart);
    std::memcpy(result.data(), "Xcur", 4);
    wrU32(result.data() + 4, headerSize);
    wrU32(result.data() + 8, 0x00010000);
    wrU32(result.data() + 12, tocCount);

    offset = dataStart;
    for (size_t i = 0; i < chunks.size(); i++) {
        wrU32(result.data() + tocStart + i * 12, chunks[i].type);
        wrU32(result.data() + tocStart + i * 12 + 4, chunks[i].subtype);
        wrU32(result.data() + tocStart + i * 12 + 8, (uint32_t)offset);
        offset += chunks[i].data.size();
    }

    // Append chunk data
    for (auto& c : chunks) {
        result.insert(result.end(), c.data.begin(), c.data.end());
    }

    return result;
}

} // namespace cursor
