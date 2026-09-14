#pragma once
// ============================================================================
// fcp_format.h — FCP 图片格式 (fcc Container Picture) 读写核心
//
// FCP = fcc 自研多层图片格式，参照 OpenRaster(.ora) 容器结构（ZIP），
// 区别：图层像素全部用 WebP 压缩（>64x64: 有损 quality=95 带 alpha exact；
// ≤64x64: 无损）。动画模式下所有动画帧图层打包进单个 WebP 动画序列条目
// (data/anim.webp; WebP编码失败回退 AVIF 序列 data/anim.avif 跨帧压缩)。
// 兼容读取旧 AVIF/PNG 图层。支持元数据（metadata.json，可存储 .fcc.json 内容）。
//
// ZIP 容器布局（STORED 模式，与 ora 写入器一致）:
//   mimetype                 "image/x-fcp" (必须第一个)
//   stack.xml                画布尺寸 + 图层清单（与 ora 同构，src 指向 avif/webp）
//   data/layerN.avif         普通图层像素（>64x64: 有损 q95+alpha; ≤64x64: 无损）
//   data/anim.avif           动画帧图层序列（AVIF sequence, 跨帧压缩, 可选）
//   metadata.json            .fcc.json 元数据（可选）
//   Thumbnails/thumbnail.avif  256px 合成缩略图（无损AVIF）
//
// stack.xml 图层属性（与 ora 完全兼容，fcc 扩展属性原样保留）:
//   <layer src="data/layer0.avif" name="..." fcc_type="normal|mask|curve|curve-text"
//          visibility="hidden" fcc_locked="1" fcc_curves="..." opacity="1.0" x="0" y="0"
//          fcc_anim_frame="1" fcc_anim_src="data/anim.avif" fcc_anim_idx="0"
//          fcc_frame_dur="100" fcc_frame_interp="none"/>
//
// P7 版本兼容：根元素 <image> 恒写 fcc_version="N"（写路径=当前
// kFcpFormatVersion，src/compat.h 单一定义点）；metadata.json 恒含
// format_version。读路径：属性缺失=按 v1 处理（历史文件）；未知更高版本
// → FcpDocument::formatVersion > kFcpFormatVersion，调用方（编辑器）应
// 只读打开（写功能禁用，docs/pay.md §4.7）。
// ============================================================================
#include <cstdint>
#include <string>
#include <vector>

namespace fcp {

// 默认 AVIF 压缩质量（有损带 alpha）
constexpr float kDefaultWebpQuality = 95.f;
// 兼容旧名（调用方仍传该参数, 语义映射到 AVIF quality）
constexpr float kDefaultAvifQuality = 95.f;
// 超过此分辨率(宽或高)的图层用有损 AVIF(q95)，否则用无损 AVIF
constexpr int kWebpMinDim = 64;
constexpr int kAvifMinDim = 64;
// FCP mimetype
constexpr const char* kMimetype = "image/x-fcp";
// 动画帧共享序列条目名 (stack.xml src 指向它 = 序列帧引用;
// 单独编码的动画帧 src 为 data/layerN.webp/avif, 走普通图层解码)
// #1624: 默认 WebP 动画序列(出图速度); AVIF序列为回退(跨帧压缩体积更小)
constexpr const char* kAnimSeqEntry = "data/anim.webp";
constexpr const char* kAnimSeqEntryAvif = "data/anim.avif";

// ============================================================================
// FCP 元数据条目 (#7407): 不限个数不限长度, 支持文本/二进制/音频文件
// type: "text"=UTF-8文本, "binary"=原始二进制, "audio"=音频文件(看图/预览自动播放)
// data: 原始字节 (text类型存UTF-8字节)
// ZIP容器布局: metadata/manifest.json(清单) + metadata/data/N(数据文件, 全部STORED不压缩)
// frame: -1=文件级条目; >=0=动画帧专属条目(#7412, 播放到该帧时audio播放/text显示为歌词)
// ============================================================================
struct FcpMetadataItem {
    std::string name;                 // 显示名/键名(用户可见)
    std::string type;                 // text | binary | audio
    std::vector<uint8_t> data;        // 内容字节(不限长度)
    int frame = -1;                   // #7412: 所属动画帧序号(fcc_anim_idx); -1=文件级

    bool isText() const { return type == "text"; }
    bool isBinary() const { return type == "binary"; }
    bool isAudio() const { return type == "audio"; }
    bool isFrameLevel() const { return frame >= 0; }

    std::string text() const { return std::string((const char*)data.data(), data.size()); }

    // manifest.json 序列化 (name/type/file/size[/frame]) — file由调用方分配序号后填入
    static void serializeManifest(const std::vector<FcpMetadataItem>& items, std::string& outJson);
};

// ============================================================================
// #1624: WebP 动画序列解码(anim entry "data/anim.webp" 用)
// WebPAnimDecoder → 每帧画布合成快照; 与 avifc::AnimFrame 兼容布局
// ============================================================================
struct WebpAnimFrameLocal {
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    double durationSec = 0.1;
};
bool decodeWebpAnimSequenceLocal(const uint8_t* data, size_t size,
                                 std::vector<WebpAnimFrameLocal>& outFrames,
                                 int maxFrames = 0);

// ============================================================================
// 图层压缩编码（#1624: WebP 优先, AVIF 回退）: RGBA → 图层字节
// >64x64: WebP 有损(q95); ≤64x64: WebP 无损; 失败回退AVIF
// ============================================================================
std::vector<uint8_t> encodeLayerRGBA(const uint8_t* rgba, int w, int h,
                                     float quality = kDefaultAvifQuality);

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
    std::string src;          // data/layerN.avif|webp|png 或动画帧内部引用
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
    // ---- 动画帧属性 (fcp动画模式) ----
    bool isAnimationFrame = false;  // 动画帧图层标记
    int animFrameIdx = 0;           // 在动画序列中的帧序(0基)
    double frameDurationSec = 0.1;  // 帧时长(秒)
    int frameInterp = 0;            // 帧插值: 0=none 1=linear 2=fade
    // #7412: 帧专属元数据条目(编辑器动画帧图层携带; 保存时合入manifest frame字段)
    std::vector<FcpMetadataItem> frameMetadata;
    // 解码后填充:
    int w = 0, h = 0;                 // 图层像素尺寸（从图像数据探测）
    std::vector<uint8_t> rgba;        // 图层RGBA（普通层）
    std::vector<uint8_t> eraseMask;   // 擦除mask（mask/curve层）
};

// ============================================================================
// FCP 文档动画全局设置 (stack.xml <image> 属性)
// ============================================================================
struct FcpAnimSettings {
    bool enabled = false;        // 动画模式
    double fps = 12.0;           // 帧率
    int interpolation = 0;       // 全局帧插值: 0=none 1=linear 2=fade
};

// ============================================================================
// FCP 文件加载（主线程或后台线程皆可调用，纯CPU无GPU依赖）
// 返回 false = 不是有效 FCP 文件
// ============================================================================
struct FcpDocument {
    int canvasW = 0, canvasH = 0;
    std::vector<FcpLayerInfo> layers;      // bottom-up 顺序（与fcc保存的ora一致）
    std::string metadataJson;              // metadata.json 内容（可空, .fcc.json sidecar）
    std::vector<FcpMetadataItem> metadataItems; // #7407: 用户元数据条目(文本/二进制/音频)
    FcpAnimSettings anim;                  // 动画全局设置
    // P7: stack.xml 根元素 fcc_version（缺失=1 历史文件；> kFcpFormatVersion
    // = 未知更高版本 → 调用方只读打开，写功能禁用）
    int formatVersion = 1;
    bool loaded = false;

    // #7407: 是否存在音频元数据条目(看图/预览自动播放判定用)
    bool hasAudioMetadata() const {
        for (const auto& it : metadataItems) if (it.isAudio()) return true;
        return false;
    }
};

// 从内存解析 FCP
// onlyFirstAnimFrame: true = 动画序列只解码首帧(静态合成/缩略图秒开路径;
//   播放器渐进解码路径传 false 全解)。默认 false = 全部帧
bool parseFcp(const uint8_t* data, size_t size, FcpDocument& outDoc,
              bool onlyFirstAnimFrame = false);

// 从文件解析 FCP (onlyFirstAnimFrame 语义同 parseFcp)
bool loadFcp(const std::string& path, FcpDocument& outDoc,
             bool onlyFirstAnimFrame = false);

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
// mimeType → data/*(avif/webp/anim.avif) → stack.xml → metadata.json →
//   metadata/manifest.json + metadata/data/N (#7407用户元数据) → Thumbnails/thumbnail.avif
// 动画帧图层(isAnimationFrame=true)打包为单个 data/anim.avif 序列(跨帧压缩)
// webpQuality=全局图层压缩质量; frameQuality=动画帧序列压缩质量(负值=跟随webpQuality)
bool buildFcpEntries(int canvasW, int canvasH,
                      const std::vector<FcpLayerInfo>& layers,
                      const std::string& metaJson,
                      FcpAppendEntryFn append, void* userData,
                      float webpQuality = kDefaultAvifQuality,
                      void (*progress)(float, void*) = nullptr,
                      void* progressUser = nullptr,
                      const FcpAnimSettings* anim = nullptr,
                      const std::vector<FcpMetadataItem>& metaItems = {},
                      float frameQuality = -1.f);

// 单文件保存（异步保存线程内部使用；写文件由调用方完成也可以用这个便捷版）
// webpQuality=全局图层压缩质量; frameQuality=动画帧序列压缩质量(负值=跟随webpQuality)
bool saveFcpFile(const std::string& path,
                  int canvasW, int canvasH,
                  const std::vector<FcpLayerInfo>& layers,
                  const std::string& metaJson,
                  float webpQuality = kDefaultAvifQuality,
                  const FcpAnimSettings* anim = nullptr,
                  const std::vector<FcpMetadataItem>& metaItems = {},
                  float frameQuality = -1.f);

// ============================================================================
// 元数据: {dir}/.fcc_cache/{name}.fcc.json 内容读取（内嵌到 metadata.json 用）
// 返回空串 = 无
// ============================================================================
std::string readSidecarFccJson(const std::string& imagePath);

// #7310: 轻量读FCP内嵌metadata.json — 只解ZIP条目, 不解码图层像素
// (loadFcp会全量解码28层AVIF秒级; 调色JSON恢复等元数据场景专用)
// 返回空串 = 无metadata或非fcp
std::string loadFcpMetadata(const std::string& path);

// #7407: 替换FCP内嵌metadata.json并重写文件(零像素解码, 其余条目原样保留)
// 用于看图模式"保存到文件元数据"(曲线/物理参数烘焙进fcp)
// 返回 false = 非fcp/读失败/写失败
bool writeFcpMetadata(const std::string& path, const std::string& metaJson);

// #7407: 轻量读FCP全部用户元数据条目(零像素解码) — 看图/预览音频自动播放判定用
// 只读 metadata/manifest.json + metadata/data/N, 不解码任何图层像素
// 返回 false=非fcp/无manifest; outItems填充文本/二进制/音频条目(含data字节)
bool loadFcpMetadataItems(const std::string& path, std::vector<FcpMetadataItem>& outItems);

// ============================================================================
// #7314: 动画帧元数据(纯stack.xml文本解析, 零像素解码) — 渐进播放管线用
// onlyFirstAnimFrame的loadFcp只保留首帧层, 其余帧的dur/interp拿不到;
// 本接口解析全部动画帧层的 src/时长/插值/透明度
// ============================================================================
struct FcpFrameMeta {
    std::string src;       // data/anim.avif 或独立layer文件
    double durSec = 0.1;
    int interp = 0;
    float opacity = 1.f;
    int frameIdx = 0;      // fcc_anim_idx(序列内序号)
};
// 返回false=非fcp/无动画帧; outSeqEntry=序列条目名(空=全独立文件)
bool loadFcpFrameMetas(const std::string& path,
                       std::vector<FcpFrameMeta>& outMetas,
                       std::string& outSeqEntry);

// ZIP CRC32（与 editor.cpp computeCRC32 相同算法，供外部写ZIP复用）
uint32_t fcpCrc32(const uint8_t* data, size_t len);

} // namespace fcp
