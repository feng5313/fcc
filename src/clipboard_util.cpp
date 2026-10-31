// ============================================================================
// clipboard_util — 系统剪贴板统一工具 (跨fcc进程复制/粘贴)
// 实现见 clipboard_util.h
// ============================================================================
#include "clipboard_util.h"
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// PNG解码(实现在 image_decoder.cpp, 单一编译单元)
#include "stb_image.h"
// PNG编码到内存(实现在 image_save.cpp, stb_image_write.h未暴露声明)
extern "C" unsigned char *stbi_write_png_to_mem(const unsigned char *pixels,
                                                int stride_bytes, int x, int y,
                                                int n, int *out_len);
#include <nlohmann/json.hpp>
#endif

namespace cliputil {

#ifdef _WIN32

// ---- 本进程写入序列号跟踪 ----
static DWORD s_wroteSeq = 0;
static bool s_wrote = false;
static void noteWritten() {
    s_wrote = true;
    s_wroteSeq = GetClipboardSequenceNumber();
}

// OpenClipboard带重试(其他进程短暂占用剪贴板时等待)
static bool openClipboardRetry() {
    for (int i = 0; i < 10; i++) {
        if (OpenClipboard(nullptr))
            return true;
        Sleep(10);
    }
    return false;
}

// 拷贝数据到HGLOBAL并SetClipboardData(成功后所有权归系统)
static bool setClipboardDataFmt(UINT fmt, const void *data, size_t size) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!h)
        return false;
    void *p = GlobalLock(h);
    if (!p) {
        GlobalFree(h);
        return false;
    }
    memcpy(p, data, size);
    GlobalUnlock(h);
    if (!SetClipboardData(fmt, h)) {
        GlobalFree(h);
        return false;
    }
    return true;
}

static UINT pngFormat() { return RegisterClipboardFormatA("PNG"); }

// ---- 自定义格式 ----

bool writeCustomFormat(const char *name, const void *data, size_t size) {
    if (!name || !data || size == 0)
        return false;
    UINT fmt = RegisterClipboardFormatA(name);
    if (!fmt)
        return false;
    if (!openClipboardRetry())
        return false;
    EmptyClipboard();
    bool ok = setClipboardDataFmt(fmt, data, size);
    CloseClipboard();
    if (ok)
        noteWritten();
    return ok;
}

bool hasCustomFormat(const char *name) {
    if (!name)
        return false;
    UINT fmt = RegisterClipboardFormatA(name);
    return fmt && IsClipboardFormatAvailable(fmt) != 0;
}

bool readCustomFormat(const char *name, std::vector<uint8_t> &out) {
    out.clear();
    if (!name)
        return false;
    UINT fmt = RegisterClipboardFormatA(name);
    if (!fmt || !IsClipboardFormatAvailable(fmt))
        return false;
    if (!openClipboardRetry())
        return false;
    HANDLE h = GetClipboardData(fmt);
    if (!h) {
        CloseClipboard();
        return false;
    }
    bool ok = false;
    const uint8_t *p = (const uint8_t *)GlobalLock(h);
    if (p) {
        SIZE_T sz = GlobalSize(h);
        if (sz > 0) {
            out.assign(p, p + sz);
            ok = true;
        }
        GlobalUnlock(h);
    }
    CloseClipboard();
    return ok;
}

// ---- 图像 ----

// PNG字节流 → RGBA
static bool decodePng(const uint8_t *data, size_t size,
                      std::vector<uint8_t> &rgba, int &w, int &h) {
    int cw = 0, ch = 0, comp = 0;
    stbi_uc *px = stbi_load_from_memory(data, (int)size, &cw, &ch, &comp, 4);
    if (!px || cw <= 0 || ch <= 0) {
        if (px)
            stbi_image_free(px);
        return false;
    }
    rgba.assign(px, px + (size_t)cw * ch * 4);
    stbi_image_free(px);
    w = cw;
    h = ch;
    return true;
}

// BGRA(自上而下行序) → RGBA, 底向上时翻行
static void bgraTopDownToRgba(const uint8_t *src, int w, int h, bool topDown,
                              std::vector<uint8_t> &rgba) {
    rgba.resize((size_t)w * h * 4);
    for (int y = 0; y < h; y++) {
        int srcY = topDown ? y : (h - 1 - y);
        const uint8_t *s = src + (size_t)srcY * w * 4;
        uint8_t *d = rgba.data() + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            d[x * 4 + 0] = s[x * 4 + 2];
            d[x * 4 + 1] = s[x * 4 + 1];
            d[x * 4 + 2] = s[x * 4 + 0];
            d[x * 4 + 3] = s[x * 4 + 3];
        }
    }
}

// CF_DIB(BITMAPINFOHEADER, 24/32bpp) → RGBA
static bool dibToRgba(const uint8_t *pMem, size_t total,
                      std::vector<uint8_t> &rgba, int &w, int &h) {
    if (total < sizeof(BITMAPINFOHEADER))
        return false;
    const BITMAPINFOHEADER *bi = (const BITMAPINFOHEADER *)pMem;
    if (bi->biWidth <= 0 || bi->biHeight == 0)
        return false;
    int iw = bi->biWidth;
    int ih = bi->biHeight < 0 ? -bi->biHeight : bi->biHeight;
    bool topDown = bi->biHeight < 0;
    if (bi->biBitCount == 32) {
        if (total < bi->biSize + (size_t)iw * ih * 4)
            return false;
        bgraTopDownToRgba(pMem + bi->biSize, iw, ih, topDown, rgba);
        w = iw;
        h = ih;
        return true;
    }
    if (bi->biBitCount == 24) {
        int rowBytes = ((iw * 3 + 3) / 4) * 4; // 4字节对齐
        if (total < bi->biSize + (size_t)rowBytes * ih)
            return false;
        const uint8_t *src = pMem + bi->biSize;
        rgba.resize((size_t)iw * ih * 4);
        for (int y = 0; y < ih; y++) {
            int srcY = topDown ? y : (ih - 1 - y);
            const uint8_t *s = src + (size_t)srcY * rowBytes;
            uint8_t *d = rgba.data() + (size_t)y * iw * 4;
            for (int x = 0; x < iw; x++) {
                d[x * 4 + 0] = s[x * 3 + 2];
                d[x * 4 + 1] = s[x * 3 + 1];
                d[x * 4 + 2] = s[x * 3 + 0];
                d[x * 4 + 3] = 255;
            }
        }
        w = iw;
        h = ih;
        return true;
    }
    return false;
}

// CF_DIBV5(BITMAPV5HEADER, 32bpp) → RGBA; 无效alpha掩码时A=255
static bool dibv5ToRgba(const uint8_t *pMem, size_t total,
                        std::vector<uint8_t> &rgba, int &w, int &h) {
    if (total < sizeof(BITMAPV5HEADER))
        return false;
    const BITMAPV5HEADER *v5 = (const BITMAPV5HEADER *)pMem;
    if (v5->bV5Size < sizeof(BITMAPV5HEADER) || v5->bV5Width <= 0 ||
        v5->bV5Height == 0 || v5->bV5BitCount != 32)
        return false;
    int iw = v5->bV5Width;
    int ih = v5->bV5Height < 0 ? -v5->bV5Height : v5->bV5Height;
    bool topDown = v5->bV5Height < 0;
    if (total < v5->bV5Size + (size_t)iw * ih * 4)
        return false;
    bool alphaValid =
        v5->bV5Compression == BI_BITFIELDS && (v5->bV5AlphaMask >> 24) == 0xFF;
    bgraTopDownToRgba(pMem + v5->bV5Size, iw, ih, topDown, rgba);
    if (!alphaValid)
        for (size_t i = 3; i < rgba.size(); i += 4)
            rgba[i] = 255;
    w = iw;
    h = ih;
    return true;
}

bool writeImage(const uint8_t *rgba, int w, int h, int offX, int offY) {
    if (!rgba || w <= 0 || h <= 0)
        return false;
    // RGBA → BGRA(自上而下, DIB用)
    const size_t pxBytes = (size_t)w * h * 4;
    std::vector<uint8_t> bgra(pxBytes);
    for (size_t i = 0; i < pxBytes; i += 4) {
        bgra[i] = rgba[i + 2];
        bgra[i + 1] = rgba[i + 1];
        bgra[i + 2] = rgba[i];
        bgra[i + 3] = rgba[i + 3];
    }
    if (!openClipboardRetry())
        return false;
    EmptyClipboard();
    bool ok = false;
    // 1. PNG(透明无损; 本进程读取与其他支持PNG的应用优先取)
    int pngLen = 0;
    unsigned char *png = stbi_write_png_to_mem(rgba, w * 4, w, h, 4, &pngLen);
    if (png && pngLen > 0) {
        UINT pf = pngFormat();
        if (pf)
            ok |= setClipboardDataFmt(pf, png, (size_t)pngLen);
        free(png);
    }
    // 2. CF_DIBV5(32bpp BI_BITFIELDS+alpha掩码; bottom-up正高度=最大兼容)
    {
        BITMAPV5HEADER v5{};
        v5.bV5Size = sizeof(v5);
        v5.bV5Width = w;
        v5.bV5Height = h; // 正高度=bottom-up行序(GDI标准)
        v5.bV5Planes = 1;
        v5.bV5BitCount = 32;
        v5.bV5Compression = BI_BITFIELDS;
        v5.bV5RedMask = 0x00FF0000;
        v5.bV5GreenMask = 0x0000FF00;
        v5.bV5BlueMask = 0x000000FF;
        v5.bV5AlphaMask = 0xFF000000;
        v5.bV5CSType = LCS_sRGB;
        v5.bV5Intent = LCS_GM_IMAGES;
        v5.bV5SizeImage = (DWORD)pxBytes;
        std::vector<uint8_t> buf(sizeof(v5) + pxBytes);
        memcpy(buf.data(), &v5, sizeof(v5));
        // 行序翻转: rgba顶向下 → DIB底向上
        for (int y = 0; y < h; y++)
            memcpy(buf.data() + sizeof(v5) + (size_t)(h - 1 - y) * w * 4,
                   bgra.data() + (size_t)y * w * 4, (size_t)w * 4);
        ok |= setClipboardDataFmt(CF_DIBV5, buf.data(), buf.size());
    }
    // 3. CF_DIB(老应用兼容: 24bpp白底合成 — 行业标准做法, 参照Chrome/GIMP:
    //    32bpp透明像素(alpha=0,RGB=0)在不认alpha的老应用(Windows画图等)
    //    会显示为黑色; 24bpp白底flatten后透明区显示白色, 无alpha歧义)
    {
        const int rowBytes = ((w * 3 + 3) / 4) * 4; // 4字节对齐
        BITMAPINFOHEADER bi{};
        bi.biSize = sizeof(bi);
        bi.biWidth = w;
        bi.biHeight = h; // 正高度=bottom-up(GDI标准, 兼容不支持负高度的老应用)
        bi.biPlanes = 1;
        bi.biBitCount = 24;
        bi.biCompression = BI_RGB;
        bi.biSizeImage = (DWORD)((size_t)rowBytes * h);
        std::vector<uint8_t> buf(sizeof(bi) + (size_t)rowBytes * h, 0);
        memcpy(buf.data(), &bi, sizeof(bi));
        for (int y = 0; y < h; y++) {
            const uint8_t* s = rgba + (size_t)y * w * 4;
            uint8_t* d = buf.data() + sizeof(bi) + (size_t)(h - 1 - y) * rowBytes;
            for (int x = 0; x < w; x++) {
                float a = s[x * 4 + 3] / 255.f;
                float ia = 1.f - a;
                d[x * 3 + 0] = (uint8_t)(s[x * 4 + 2] * a + 255.f * ia + 0.5f); // B
                d[x * 3 + 1] = (uint8_t)(s[x * 4 + 1] * a + 255.f * ia + 0.5f); // G
                d[x * 3 + 2] = (uint8_t)(s[x * 4 + 0] * a + 255.f * ia + 0.5f); // R
            }
        }
        ok |= setClipboardDataFmt(CF_DIB, buf.data(), buf.size());
    }
    // 4. FCC Image Meta(画布偏移, 跨fcc进程粘贴保留原位置)
    {
        nlohmann::json m = {{"fcc", "image"},
                            {"ver", 1},
                            {"w", w},
                            {"h", h},
                            {"offsetX", offX},
                            {"offsetY", offY}};
        std::string s = m.dump();
        UINT mf = RegisterClipboardFormatA(kFmtImageMeta);
        if (mf)
            setClipboardDataFmt(mf, s.data(), s.size());
    }
    CloseClipboard();
    if (ok)
        noteWritten();
    return ok;
}

bool readImage(std::vector<uint8_t> &rgba, int &w, int &h, int *offX,
               int *offY) {
    rgba.clear();
    w = h = 0;
    if (offX)
        *offX = 0;
    if (offY)
        *offY = 0;
    if (!openClipboardRetry())
        return false;
    bool ok = false;
    // 优先PNG(透明无损) → CF_DIBV5 → CF_DIB
    UINT pf = pngFormat();
    if (pf && IsClipboardFormatAvailable(pf)) {
        HANDLE hp = GetClipboardData(pf);
        if (hp) {
            const uint8_t *p = (const uint8_t *)GlobalLock(hp);
            if (p) {
                ok = decodePng(p, GlobalSize(hp), rgba, w, h);
                GlobalUnlock(hp);
            }
        }
    }
    if (!ok && IsClipboardFormatAvailable(CF_DIBV5)) {
        HANDLE hd = GetClipboardData(CF_DIBV5);
        if (hd) {
            const uint8_t *p = (const uint8_t *)GlobalLock(hd);
            if (p) {
                ok = dibv5ToRgba(p, GlobalSize(hd), rgba, w, h);
                GlobalUnlock(hd);
            }
        }
    }
    if (!ok && IsClipboardFormatAvailable(CF_DIB)) {
        HANDLE hd = GetClipboardData(CF_DIB);
        if (hd) {
            const uint8_t *p = (const uint8_t *)GlobalLock(hd);
            if (p) {
                ok = dibToRgba(p, GlobalSize(hd), rgba, w, h);
                GlobalUnlock(hd);
            }
        }
    }
    CloseClipboard();
    // 画布偏移meta(需关闭剪贴板后读取; 尺寸匹配才采用)
    if (ok && offX && offY) {
        std::vector<uint8_t> meta;
        if (readCustomFormat(kFmtImageMeta, meta)) {
            std::string text(meta.begin(), meta.end());
            nlohmann::json m = nlohmann::json::parse(text, nullptr, false);
            if (!m.is_discarded() && m.is_object() &&
                m.value("w", -1) == w && m.value("h", -1) == h) {
                *offX = m.value("offsetX", 0);
                *offY = m.value("offsetY", 0);
            }
        }
    }
    return ok;
}

bool hasImage() {
    UINT pf = pngFormat();
    return (pf && IsClipboardFormatAvailable(pf) != 0) ||
           IsClipboardFormatAvailable(CF_DIBV5) != 0 ||
           IsClipboardFormatAvailable(CF_DIB) != 0;
}

bool changedSinceOurWrite() {
    if (!s_wrote)
        return true;
    return GetClipboardSequenceNumber() != s_wroteSeq;
}

#else // !_WIN32

// 非Windows空桩: 无系统剪贴板互通, 进程内剪贴板照常工作
bool writeCustomFormat(const char *, const void *, size_t) { return false; }
bool readCustomFormat(const char *, std::vector<uint8_t> &) { return false; }
bool hasCustomFormat(const char *) { return false; }
bool writeImage(const uint8_t *, int, int, int, int) { return false; }
bool readImage(std::vector<uint8_t> &, int &, int &, int *, int *) {
    return false;
}
bool hasImage() { return false; }
bool changedSinceOurWrite() { return false; }

#endif // _WIN32

} // namespace cliputil
