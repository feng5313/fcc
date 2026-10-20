// ============================================================================
// raw_codec.cpp — RAW 数码底片解码封装实现 (LibRaw)
// LibRaw 以官方源集静态链接(见 CMakeLists.txt), 本文件不修改其任何代码;
// 仅设置 imgdata.params(公开 API)获得查看器取向的渲染结果。
// ============================================================================
#include "raw_codec.h"
#include "image_list.h"  // utf8ToPath
#include "log.h"

#include "libraw/libraw.h"

#include <algorithm>
#include <filesystem>
#include <memory>

namespace fs = std::filesystem;

// RAW 扩展名表 — 与 image_list.cpp imageExtensions / file_association.cpp
// kImageExts / shellext fcc_thumb_ext.cpp kThumbExts 手工同步
static const char* kRawExts[] = {
    ".crw", ".cr2", ".cr3",  // Canon
    ".nef", ".nrw",          // Nikon
    ".arw", ".srf", ".sr2",  // Sony
    ".dng",                  // Adobe DNG
    ".raf",                  // Fuji
    ".orf",                  // Olympus
    ".rw2", ".raw",          // Panasonic
    ".pef", ".ptx",          // Pentax
    ".kdc", ".dcr",          // Kodak
    ".mrw",                  // Minolta
    ".srw",                  // Samsung
    ".x3f",                  // Sigma Foveon
    ".erf",                  // Epson
    ".3fr", ".fff",          // Hasselblad
    ".iiq",                  // Phase One
    ".rwl",                  // Leica
    ".mos",                  // Leaf
};
static constexpr int kNumRawExts = sizeof(kRawExts) / sizeof(kRawExts[0]);

bool isRawExt(const std::string& extWithDot) {
    for (int i = 0; i < kNumRawExts; i++)
        if (extWithDot == kRawExts[i]) return true;
    return false;
}

// dcraw_make_mem_image 产物(RGB8/灰度8) → RGBA PixelData
static PixelData bitmapToPixelData(LibRaw& raw, int upscaleX2) {
    PixelData result;
    int errc = 0;
    libraw_processed_image_t* img = raw.dcraw_make_mem_image(&errc);
    if (!img) return result;
    auto clear = [img] { LibRaw::dcraw_clear_mem(img); };
    if (img->type != LIBRAW_IMAGE_BITMAP || img->bits != 8 ||
        img->width <= 0 || img->height <= 0 ||
        (img->colors != 1 && img->colors != 3)) {
        clear();
        return result;
    }
    const int w = img->width, h = img->height, colors = img->colors;
    if ((size_t)img->data_size < (size_t)w * h * colors) {
        clear();
        return result;
    }
    auto px = std::make_shared<std::vector<uint8_t>>((size_t)w * h * 4);
    const uint8_t* s = img->data;
    for (size_t i = 0; i < (size_t)w * h; i++) {
        uint8_t* d = px->data() + i * 4;
        if (colors == 3) {
            d[0] = s[i * 3]; d[1] = s[i * 3 + 1]; d[2] = s[i * 3 + 2];
        } else {
            d[0] = d[1] = d[2] = s[i];
        }
        d[3] = 255;
    }
    clear();
    result.pixels = px;
    result.w = w;
    result.h = h;
    // half_size 解码时还原真实原片尺寸(±1 取整误差, applyMaxDim 兼容)
    result.origW = upscaleX2 ? w * 2 : w;
    result.origH = upscaleX2 ? h * 2 : h;
    return result;
}

// 通用解码: openFn 打开数据源(成功返回 true), 之后统一 unpack+process
template <typename OpenFn>
static PixelData decodeRawCommon(const char* tag, const char* pathForLog,
                                 int maxDim, OpenFn openFn) {
    PixelData result;
    // LibRaw 实例较大(imgdata 数百KB), 堆分配避免撑爆工作线程栈
    auto raw = std::make_unique<LibRaw>();

    // 查看器取向: 相机白平衡(无存储值时 LibRaw 内部回退 pre_mul);
    // 其余取 LibRaw 默认(user_flip=-1 按 EXIF 自动旋转, output_color=1
    // sRGB, output_bps=8, use_camera_matrix=1)
    raw->imgdata.params.use_camera_wb = 1;

    if (!openFn(*raw)) return result;
    const int origW = raw->imgdata.sizes.width;
    const int origH = raw->imgdata.sizes.height;

    // 缩略图/首屏加速: 原片缩半后仍不小于 maxDim 时启用 half_size
    // (去马赛克前 2x2 像素合并, 质量对 ≤maxDim 目标无损, 解码快 ~4x)
    int upscaleX2 = 0;
    if (maxDim > 0 && std::max(origW, origH) / 2 >= maxDim) {
        raw->imgdata.params.half_size = 1;
        upscaleX2 = 1;
    }

    int rc = raw->unpack();
    if (rc != LIBRAW_SUCCESS) {
        dbgPrint("[解码] RAW unpack失败(%d): %s\n", rc, pathForLog ? pathForLog : tag);
        return result;
    }
    rc = raw->dcraw_process();
    if (rc != LIBRAW_SUCCESS) {
        dbgPrint("[解码] RAW process失败(%d): %s\n", rc, pathForLog ? pathForLog : tag);
        return result;
    }
    result = bitmapToPixelData(*raw, upscaleX2);
    return result;
}

PixelData decodeRawFile(const std::string& path, int maxDim) {
    fs::path fp = utf8ToPath(path);
    return decodeRawCommon("file", path.c_str(), maxDim, [&fp, &path](LibRaw& raw) {
        int rc = raw.open_file(fp.c_str());  // Windows: wchar_t* 宽路径重载
        if (rc != LIBRAW_SUCCESS) {
            dbgPrint("[解码] RAW open失败(%d): %s\n", rc, path.c_str());
            return false;
        }
        return true;
    });
}

PixelData decodeRawFromMemory(const uint8_t* data, size_t size, int maxDim) {
    if (!data || size == 0) return {};
    return decodeRawCommon("memory", nullptr, maxDim, [data, size](LibRaw& raw) {
        // open_buffer 不复制数据, data 在本调用期间有效
        int rc = raw.open_buffer(data, size);
        return rc == LIBRAW_SUCCESS;
    });
}
