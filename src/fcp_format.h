#pragma once
// ============================================================================
// fcp_format.h — FCP 图片格式 (fcc Container Picture) 读写核心
//
// FCP = fcc 自研多层图片格式，参照 OpenRaster(.ora) 容器结构（ZIP），
// 区别：图层像素全部用 libwebp 压缩（>64x64: 有损 quality=95 带alpha，exact=1
// 保留完全透明像素的RGB；≤64x64: 无损）。支持元数据（metadata.json，
// 可存储 .fcc.json 内容）。
//
// ZIP 容器布局（STORED 模式，与 ora 写入器一致）:
//   mimetype                 "image/x-fcp" (必须第一个)
//   stack.xml                画布尺寸 + 图层清单（与 ora 同构，src 指向 webp）
//   data/layerN.webp         图层像素（>64x64: 有损 q95+alpha+exact; ≤64x64: 无损）
//   metadata.json            .fcc.json 元数据（可选）
//   Thumbnails/thumbnail.webp  256px 合成缩略图（无损webp）
//
// stack.xml 图层属性（与 ora 完全兼容，fcc 扩展属性原样保留）:
//   <layer src="data/layer0.webp" name="..." fcc_type="normal|mask|curve|curve-text"
//          visibility="hidden" fcc_locked="1" fcc_curves="..." opacity="1.0" x="0" y="0"/>
// ============================================================================
#include <cstdint>
#include <string>
#include <vector>

namespace fcp {

// 默认 WebP 压缩质量（有损带 alpha）
constexpr float kDefaultWebpQuality = 95.f;
// 超过此分辨率(宽或高)的图层用有损 WebP(q95)，否则用无损 WebP
constexpr int kWebpMinDim = 64;
// FCP mimetype
constexpr const char* kMimetype = "image/x-fcp";

// ============================================================================
// WebP 编码（有损 + alpha，exact=1）
// rgba: RGBA8 像素（stride = w*4）
// 返回空 vector 表示失败
// ============================================================================
std::vector<uint8_t> encodeWebpRGBA(const uint8_t* rgba, int w, int h,
                                    float quality = kDefaultWebpQuality);

// ============================================================================
// 通用图层字节解码：根据字节头自动识别 WebP/PNG（返回 RGBA）
// stbi 无法解 WebP，libwebp 无法解 PNG → 本函数统一分派
// ============================================================================
bool decodeLayerRGBA(const uint8_t* data, size_t size, int& outW, int& outH,
                     std::vector<uint8_t>& outRGBA,
                     int* outSrcChannels = nullptr);

// ============================================================================
// 图层数据（解码中间结构，编辑器加载用）
// ============================================================================
struct FcpLayerInfo {
    std::string src;          // data/layerN.webp|png
    std::string name;
    std::string fccType;      // normal|mask|curve|curve-text
    std::string curves;       // 序列化锚点（curve图层）
    float opacity = 1.f;
    bool visible = true;
    bool locked = false;
    int offX = 0, offY = 0;
    // Krita兼容: 图层尺寸≠画布尺寸时, stack.xml中的x/y是图层在画布上的
    // 放置坐标(像素已经位于图层缓冲区左上角), 不是渲染偏移; 重新编码时
    // 保持x/y与图层尺寸不变即可无损转码
    int canvasW = 0, canvasH = 0; // 图层来源画布尺寸(转码校验用, 0=未知)
    bool isGraySource = false;    // 旧版ORA灰度mask兼容标记
    // 解码后填充:
    int w = 0, h = 0;                 // 图层像素尺寸（从图像数据探测）
    std::vector<uint8_t> rgba;        // 图层RGBA（普通层）
    std::vector<uint8_t> eraseMask;   // 擦除mask（mask/curve层）
};

// ============================================================================
// FCP 文件加载（主线程或后台线程皆可调用，纯CPU无GPU依赖）
// 返回 false = 不是有效 FCP 文件
// ============================================================================
struct FcpDocument {
    int canvasW = 0, canvasH = 0;
    std::vector<FcpLayerInfo> layers;      // bottom-up 顺序（与fcc保存的ora一致）
    std::string metadataJson;              // metadata.json 内容（可空）
    bool loaded = false;
};

// 从内存解析 FCP
bool parseFcp(const uint8_t* data, size_t size, FcpDocument& outDoc);

// 从文件解析 FCP
bool loadFcp(const std::string& path, FcpDocument& outDoc);

// ============================================================================
// 解析 ORA 或 FCP（图层保留转码用: ora→fcp 不压扁多层结构）
// - mimetype = image/x-fcp → FCP
// - mimetype = image/openraster → ORA（图层可为 PNG, Krita 兼容:
//   图层尺寸≠画布 → top-down 顺序, 自动反转为 bottom-up）
// 返回 false = 不是有效 ORA/FCP 文件
// ============================================================================
bool parseOraOrFcp(const uint8_t* data, size_t size, FcpDocument& outDoc);
bool loadOraOrFcp(const std::string& path, FcpDocument& outDoc);

// ============================================================================
// FCP 合成（看图/缩略图/封面用）：所有可见图层 alpha 合成到画布
// 输出 canvasW*canvasH*4 RGBA（透明初始化）
// ============================================================================
bool compositeFcp(const FcpDocument& doc, std::vector<uint8_t>& outRGBA);

// ============================================================================
// FCP 保存
// ZipEntry 由调用方提供（复用 editor.cpp 的 STORED ZIP 写入器），
// 避免本模块重复实现 ZIP 本地头/中央目录写入。
// metaJson 可为空 = 不写 metadata.json
// 返回 false = 失败（编码失败自动交叉回退 无损↔有损）
// ============================================================================
struct FcpOutEntry {
    std::string name;
    std::vector<uint8_t> data;
    uint32_t crc32_val = 0;
};
using FcpAppendEntryFn = void(*)(FcpOutEntry entry, void* userData);

// 生成所有 FCP ZIP 条目（不含写入磁盘），通过 append 回调按序输出
// mimeType → data/*(webp) → stack.xml → metadata.json → Thumbnails/thumbnail.webp
bool buildFcpEntries(int canvasW, int canvasH,
                     const std::vector<FcpLayerInfo>& layers,
                     const std::string& metaJson,
                     FcpAppendEntryFn append, void* userData,
                     float webpQuality = kDefaultWebpQuality,
                     void (*progress)(float, void*) = nullptr,
                     void* progressUser = nullptr);

// 单文件保存（异步保存线程内部使用；写文件由调用方完成也可以用这个便捷版）
bool saveFcpFile(const std::string& path,
                 int canvasW, int canvasH,
                 const std::vector<FcpLayerInfo>& layers,
                 const std::string& metaJson,
                 float webpQuality = kDefaultWebpQuality);

// ============================================================================
// 元数据: {dir}/.fcc_cache/{name}.fcc.json 内容读取（内嵌到 metadata.json 用）
// 返回空串 = 无
// ============================================================================
std::string readSidecarFccJson(const std::string& imagePath);

// ZIP CRC32（与 editor.cpp computeCRC32 相同算法，供外部写ZIP复用）
uint32_t fcpCrc32(const uint8_t* data, size_t len);

} // namespace fcp
