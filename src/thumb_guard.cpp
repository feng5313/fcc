// ============================================================================
// thumb_guard.cpp — (#15378) 加密 .fcc 缩略图保护实现
// 详见 thumb_guard.h。设计要点:
// - fccEncKind: 只认 .fcc; security.bin 会话探测(mtime缓存)零重复IO
// - 占位图: fcc.ico 最大帧(fcc.ico 256帧为PNG, 小帧32bpp DIB) → stb/手工解码
//   → box-filter 缩放 → 左下角矢量黄锁(4x超采样抗锯齿)
// ============================================================================
#include "thumb_guard.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "fcp_crypto.h"   // crypto::loadDocSecurity / DocSecurity
#include "fpk.h"          // fpk::vfsRead(开发树 res 直读)
#include "log.h"          // dbgPrint

// PNG 帧解码(实现位于 image_decoder.cpp 的 STB_IMAGE_IMPLEMENTATION)
#include "stb_image.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace thumbguard {

// ---- 工具: 页键剥离("x.fcc#p12" → "x.fcc") ---------------------------------
static std::string stripPageKey(const std::string& p) {
    size_t hp = p.find_last_of('#');
    if (hp == std::string::npos || hp + 2 > p.size() || p[hp + 1] != 'p') return p;
    for (size_t i = hp + 2; i < p.size(); i++)
        if (p[i] < '0' || p[i] > '9') return p;
    return p.substr(0, hp);
}

static bool isFccExt(const std::string& p) {
    size_t dot = p.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = p.substr(dot + 1);
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    return ext == "fcc";
}

int fccEncKind(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return 0;
    const std::string phys = stripPageKey(pathUtf8);
    if (!isFccExt(phys)) return 0;
    fcp::crypto::DocSecurity sec;
    if (!fcp::crypto::loadDocSecurity(phys, &sec)) return 0;   // 无 security.bin
    // 整档加密 = fullEnc(原生全加密)或已设主密码 → 「加密的fcc文件」占位
    if (sec.fullEnc || sec.hasMaster()) return 1;
    if (!sec.slots.empty()) return 2;                          // 图层加密槽
    return 0;
}

// ============================================================================
// 应用图标解码(ICONDIR → 最大帧: PNG帧走stb / 32bpp DIB手工解析)
// ============================================================================
static bool decodeIcoBytes(const std::vector<uint8_t>& ico,
                           std::vector<uint8_t>& rgba, int& w, int& h) {
    if (ico.size() < 6) return false;
    uint16_t count = (uint16_t)(ico[4] | (ico[5] << 8));
    if (count == 0 || ico.size() < 6u + (size_t)count * 16u) return false;
    // 取面积最大的帧(fcc.ico 最大帧 256x256 为 PNG 压缩)
    long long bestArea = 0;
    size_t bestOff = 0, bestLen = 0;
    bool found = false;
    for (int i = 0; i < count; i++) {
        const uint8_t* e = ico.data() + 6 + (size_t)i * 16;
        int fw = e[0] ? (int)e[0] : 256;
        int fh = e[1] ? (int)e[1] : 256;
        size_t off = (uint32_t)(e[12] | (e[13] << 8) | (e[14] << 16) |
                                ((uint32_t)e[15] << 24));
        size_t len = (uint32_t)(e[8] | (e[9] << 8) | (e[10] << 16) |
                                ((uint32_t)e[11] << 24));
        if (off + len > ico.size() || len < 8) continue;
        long long area = (long long)fw * fh;
        if (area > bestArea) { bestArea = area; bestOff = off; bestLen = len; found = true; }
    }
    if (!found) return false;
    const uint8_t* frame = ico.data() + bestOff;

    // PNG 帧(逐字节签名): stb 直接解码
    if (frame[0] == 0x89 && frame[1] == 'P' && frame[2] == 'N' && frame[3] == 'G') {
        int cw = 0, ch = 0, cc = 0;
        unsigned char* px = stbi_load_from_memory(frame, (int)bestLen, &cw, &ch, &cc, 4);
        if (!px || cw <= 0 || ch <= 0) {
            if (px) stbi_image_free(px);
            return false;
        }
        rgba.assign(px, px + (size_t)cw * ch * 4);
        stbi_image_free(px);
        w = cw;
        h = ch;
        return true;
    }
    // 32bpp DIB 帧(BITMAPINFOHEADER + 自底向上 BGRX + AND掩码忽略): 手工解析
    if (bestLen >= 40) {
        auto rd32 = [&](size_t o) -> int32_t {
            return (int32_t)((uint32_t)frame[o] | ((uint32_t)frame[o + 1] << 8) |
                             ((uint32_t)frame[o + 2] << 16) |
                             ((uint32_t)frame[o + 3] << 24));
        };
        int32_t biW = rd32(4);
        int32_t biH2 = rd32(8);                 // ICO DIB: 双倍图高(XOR+AND)
        uint16_t bitCount = (uint16_t)(frame[14] | (frame[15] << 8));
        int ih = biH2 / 2;
        if (biH2 <= 0) ih = biH2;               // 非标准单倍高容错
        if (biW > 0 && ih > 0 && bitCount == 32 &&
            bestLen >= 40u + (size_t)biW * ih * 4u) {
            rgba.assign((size_t)biW * ih * 4, 0);
            for (int y = 0; y < ih; y++) {
                const uint8_t* src = frame + 40 + (size_t)(ih - 1 - y) * biW * 4;
                uint8_t* dst = rgba.data() + (size_t)y * biW * 4;
                for (int x = 0; x < biW; x++) {
                    dst[x * 4 + 0] = src[x * 4 + 2];   // B → R
                    dst[x * 4 + 1] = src[x * 4 + 1];
                    dst[x * 4 + 2] = src[x * 4 + 0];   // R → B
                    dst[x * 4 + 3] = src[x * 4 + 3];
                }
            }
            w = biW;
            h = ih;
            return true;
        }
    }
    return false;
}

// 图标缓存(进程内一次解码)
struct IconImg {
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    bool ok = false;
};

static bool readAllBytesWide(const std::wstring& path, std::vector<uint8_t>& out) {
#ifdef _WIN32
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return false; }
    out.resize((size_t)sz);
    size_t rd = fread(out.data(), 1, (size_t)sz, f);
    fclose(f);
    return rd == (size_t)sz;
#else
    (void)path;
    (void)out;
    return false;
#endif
}

static const IconImg& appIcon() {
    static IconImg s_icon;
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        std::vector<uint8_t> ico;
        bool got = false;
        // 1. 安装目录: <exeDir>/fcc.ico(安装包根级文件, 不入 res.fpk)
#ifdef _WIN32
        wchar_t exeBuf[1024] = {};
        if (GetModuleFileNameW(nullptr, exeBuf, 1024) > 0) {
            std::wstring exe = exeBuf;
            size_t sl = exe.find_last_of(L"\\/");
            std::wstring dir = (sl != std::wstring::npos) ? exe.substr(0, sl) : exe;
            got = readAllBytesWide(dir + L"\\fcc.ico", ico);
        }
#endif
        // 2. 开发树: fpk vfs res/fcc.ico(dev 直读项目 res/; 安装包内被排除)
        if (!got) got = fpk::vfsRead("res/fcc.ico", ico) && !ico.empty();
        if (got && decodeIcoBytes(ico, s_icon.rgba, s_icon.w, s_icon.h))
            s_icon.ok = true;
        else
            dbgPrint("[thumbguard] 应用图标加载失败, 加密占位图回退常规解码\n");
    });
    return s_icon;
}

// ---- box-filter 缩放(降/等比; 目标≤源时面积平均, 相等直拷) ------------------
static void scaleRGBA(const std::vector<uint8_t>& src, int sw, int sh,
                      std::vector<uint8_t>& dst, int dw, int dh) {
    if (dw <= 0 || dh <= 0) { dw = sw; dh = sh; }
    dst.assign((size_t)dw * dh * 4, 0);
    if (dw == sw && dh == sh) {
        dst = src;
        return;
    }
    for (int y = 0; y < dh; y++) {
        int sy0 = (int)((int64_t)y * sh / dh);
        int sy1 = (int)((int64_t)(y + 1) * sh / dh);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int x = 0; x < dw; x++) {
            int sx0 = (int)((int64_t)x * sw / dw);
            int sx1 = (int)((int64_t)(x + 1) * sw / dw);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            uint32_t r = 0, g = 0, b = 0, a = 0, n = 0;
            for (int yy = sy0; yy < sy1 && yy < sh; yy++)
                for (int xx = sx0; xx < sx1 && xx < sw; xx++) {
                    const uint8_t* p = src.data() + ((size_t)yy * sw + xx) * 4;
                    r += p[0]; g += p[1]; b += p[2]; a += p[3]; n++;
                }
            if (!n) n = 1;
            uint8_t* d = dst.data() + ((size_t)y * dw + x) * 4;
            d[0] = (uint8_t)(r / n);
            d[1] = (uint8_t)(g / n);
            d[2] = (uint8_t)(b / n);
            d[3] = (uint8_t)(a / n);
        }
    }
}

// ============================================================================
// 左下角黄色小锁(4x 超采样抗锯齿): 锁体圆角矩形 + 半环锁梁 + 钥匙孔
//  - 锁梁半环(中心0.5,0.45 外径0.30 内径0.19)下端埋入锁体上沿(0.42)无缝衔接
//  - 覆盖分类: 0=无 1=描边(外沿) 2=锁体(内缩) 3=钥匙孔; 下采样按占比混色
// ============================================================================
static bool lockShapeHit(double x, double y, double dim, double inset) {
    // 锁体: 圆角矩形 [0.14,0.86]×[0.42,1.00], 圆角半径 0.10
    const double r = 0.10 * dim;
    const double bx0 = 0.14 * dim + inset, bx1 = 0.86 * dim - inset;
    const double by0 = 0.42 * dim + inset, by1 = 1.00 * dim - inset;
    if (x >= bx0 && x <= bx1 && y >= by0 && y <= by1) {
        double cx = (x < bx0 + r) ? bx0 + r : ((x > bx1 - r) ? bx1 - r : x);
        double cy = (y < by0 + r) ? by0 + r : ((y > by1 - r) ? by1 - r : y);
        double dx = x - cx, dy = y - cy;
        if (dx * dx + dy * dy <= r * r) return true;
    }
    // 锁梁: 上半圆环, 中心(0.5,0.45), 外径0.30 内径0.19
    double dx = x - 0.50 * dim, dy = y - 0.45 * dim;
    double dist = std::sqrt(dx * dx + dy * dy);
    return dy <= 0 && dist >= 0.19 * dim + inset && dist <= 0.30 * dim - inset;
}

static bool keyholeHit(double x, double y, double dim) {
    double dx = x - 0.50 * dim, dy = y - 0.66 * dim;
    if (dx * dx + dy * dy <= (0.055 * dim) * (0.055 * dim)) return true;
    return x >= 0.455 * dim && x <= 0.545 * dim && y >= 0.66 * dim &&
           y <= 0.80 * dim;
}

static void drawLockBadge(std::vector<uint8_t>& img, int imgW, int imgH) {
    if (imgW < 8 || imgH < 8) return;
    // 锁尺寸: 画布短边 30%(钳16~96), 左下角留边距
    int L = (int)std::lround(std::min(imgW, imgH) * 0.30);
    L = std::clamp(L, 12, 96);
    int margin = std::max(2, L / 10);
    L = std::min(L, std::min(imgW - 2 * margin, imgH - 2 * margin));
    if (L < 8) return;
    const int x0 = margin;
    const int y0 = imgH - margin - L;

    const int SS = 4;                       // 4x 超采样
    const int dim = L * SS;
    std::vector<uint8_t> cls((size_t)dim * dim, 0);
    for (int y = 0; y < dim; y++)
        for (int x = 0; x < dim; x++) {
            double fx = (double)x + 0.5, fy = (double)y + 0.5;
            if (lockShapeHit(fx, fy, dim, (double)SS * 1.2)) cls[(size_t)y * dim + x] = 2;
            else if (lockShapeHit(fx, fy, dim, 0.0)) cls[(size_t)y * dim + x] = 1;
        }
    for (int y = 0; y < dim; y++)
        for (int x = 0; x < dim; x++)
            if (cls[(size_t)y * dim + x] == 2 &&
                keyholeHit((double)x + 0.5, (double)y + 0.5, dim))
                cls[(size_t)y * dim + x] = 3;

    const uint8_t dark[3] = {66, 50, 0};    // 描边/钥匙孔深棕
    const uint8_t gold[3] = {255, 200, 0};  // 锁体金黄
    // 下采样合成(src-over): 覆盖=alpha, 颜色=描边/锁体按子像素占比混合
    for (int oy = 0; oy < L; oy++)
        for (int ox = 0; ox < L; ox++) {
            uint32_t edge = 0, body = 0, hole = 0;
            for (int sy = 0; sy < SS; sy++)
                for (int sx = 0; sx < SS; sx++) {
                    uint8_t c = cls[(size_t)(oy * SS + sy) * dim + (ox * SS + sx)];
                    if (c == 1) edge++;
                    else if (c == 2) body++;
                    else if (c == 3) hole++;
                }
            const uint32_t covN = edge + body + hole;
            if (!covN) continue;
            const uint32_t n = (uint32_t)SS * SS;
            const float a = (float)covN / (float)n;
            const uint32_t darkN = edge + hole;
            uint8_t col[3];
            for (int c = 0; c < 3; c++)
                col[c] = (uint8_t)((gold[c] * body + dark[c] * darkN + covN / 2) / covN);
            int tx = x0 + ox, ty = y0 + oy;
            if (tx < 0 || tx >= imgW || ty < 0 || ty >= imgH) continue;
            uint8_t* d = img.data() + ((size_t)ty * imgW + tx) * 4;
            for (int c = 0; c < 3; c++) {
                float s = col[c] / 255.f, db = d[c] / 255.f;
                d[c] = (uint8_t)std::clamp((s * a + db * (1.f - a)) * 255.f + 0.5f,
                                           0.f, 255.f);
            }
            d[3] = (uint8_t)std::clamp(d[3] + (255 - d[3]) * a, 0.f, 255.f);
        }
}

bool makeLockedPlaceholder(int maxDim, std::vector<uint8_t>& outRGBA,
                           int& outW, int& outH) {
    outRGBA.clear();
    outW = outH = 0;
    if (maxDim <= 0) maxDim = 256;
    const IconImg& icon = appIcon();
    if (!icon.ok || icon.w <= 0 || icon.h <= 0) return false;
    // 目标尺寸: 长边钳制 maxDim, 不放大原图(图标 256 → maxDim≥256 时原尺寸)
    int tw = icon.w, th = icon.h;
    if (std::max(tw, th) > maxDim) {
        float s = (float)maxDim / std::max(tw, th);
        tw = std::max(1, (int)std::lround(tw * s));
        th = std::max(1, (int)std::lround(th * s));
    }
    std::vector<uint8_t> img;
    scaleRGBA(icon.rgba, icon.w, icon.h, img, tw, th);
    drawLockBadge(img, tw, th);
    outRGBA = std::move(img);
    outW = tw;
    outH = th;
    return true;
}

}  // namespace thumbguard
