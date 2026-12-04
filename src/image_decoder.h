#pragma once
// ============================================================================
// fcc — 图像解码管线
// 线程安全解码：后台线程解码为 RGBA 像素，主线程上传至 GL 纹理。
// 支持：stb_image (含 GIF 首帧), SVG (nanosvg), ICO (Win32),
//       WIC (WebP/TIFF), 内置 PCX。不依赖 ffmpeg/ffprobe。
// ============================================================================

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

/// 解码后的像素数据（通过 shared_ptr 实现线程安全的驱逐）
struct PixelData {
    std::shared_ptr<std::vector<uint8_t>> pixels;
    int w = 0, h = 0;               // 实际像素尺寸（可能因 GPU 限制被降采样）
    int origW = 0, origH = 0;        // 原始图像尺寸（降采样前）
    bool downsampled = false;        // 是否被降采样
};

/// 检查文件扩展名是否为动画 GIF
bool isAnimatedGif(const std::string& path);

/// 通过 nanosvg 解码 SVG
PixelData decodeSVG(const std::string& path);

/// SVG 矢量几何导出（#3003风主令 msg#15259）：nanosvg 解析结果转为可编辑矢量曲线，
/// 编辑模式据此建矢量图层，而不是编辑 nsvgRasterize 后的像素。
struct SvgVecPt { float x = 0.f, y = 0.f; };        // SVG px 坐标（与decodeSVG同口径 @96dpi）
struct SvgStop { float off = 0.f; uint8_t col[4] = {0,0,0,255}; };  // 渐变stop(offset + straight RGBA含opacity)
struct SvgVecCurve {
    std::vector<SvgVecPt> pts;                      // 锚点：纯折线=原顶点；含曲线=贝塞尔自适应细分
    bool closed = true;                             // false=开放（仅描边）
    bool polyline = false;                          // 全直线段 → 直角采样（isRect口径，尖角零偏差）
    bool hole = false;                              // 同 shape 后续子路径且被前序包住 → 反相挖孔
    bool hasFill = false;                           // 填充（gradFill口径；纯色=col0==col1）
    int fillMode = 0;                               // 0=线性 1=径向（纯色时模式无差别）
    uint8_t fillCol0[4] = {0,0,0,255};              // straight RGBA（已含 fill-opacity×shape opacity）
    uint8_t fillCol1[4] = {0,0,0,255};
    float gx0 = 0.f, gy0 = 0.f, gx1 = 1.f, gy1 = 1.f;   // 渐变控制点（px；径向=g0心/g1半径端）
    bool hasStroke = false;
    // 描边三要素默认=「无描边」(#15276/#15301 根修): 仅填充形状沿用此默认,
    // 任何消费方(看图矢量档登记/编辑矢量层)据此得到 size/opacity=0 → 不画边线。
    // 旧默认 strokeWidth=1/strokeOpacity=1 使每个填充轮廓被描 1px 黑边 = 黑色线框。
    float strokeWidth = 0.f;                        // px（已含 transform 缩放）
    uint8_t strokeCol[4] = {0,0,0,255};             // rgb（描边 alpha 并入 strokeOpacity）
    float strokeOpacity = 0.f;                      // stroke-opacity×shape opacity

    // ── SVG 原生语义旁路(#3037 #15372): nanosvg 解析保留但主模型未表达的属性 ──
    // 主模型字段为渲染降级口径, 本组字段供 fcc 持久化 + 导出无损还原。
    int fillRule = 0;                               // 0=nonzero 1=evenodd(nanosvg NSVGfillRule)
    int cap = 0;                                    // stroke-linecap: 0=butt 1=round 2=square
    int join = 0;                                   // stroke-linejoin: 0=miter 1=round 2=bevel
    float miter = 4.f;                              // stroke-miterlimit
    int paintOrder = 0;                             // nanosvg NSVGpaintOrder 位域(0=fill→stroke)
    int spread = 0;                                 // gradient spreadMethod: 0=pad 1=reflect 2=repeat
    float fx = -1e30f, fy = -1e30f;                 // 径向渐变焦点(px; 哨兵=无=圆心)
    std::vector<SvgStop> fillStops;                 // 填充渐变全stop表(>2才含双端之外信息)
    std::vector<SvgStop> strokeStops;               // 描边渐变全stop表(非空=描边为渐变)
    float sgx[4] = {0.f,0.f,1.f,1.f};               // 描边渐变端点(px; 径向=g0心/g1半径端)
    int smode = 0;                                  // 描边渐变模式: 0=线性 1=径向
    std::vector<float> dash;                        // stroke-dasharray(≤8段, px已含transform缩放)
    float dashOff = 0.f;                            // stroke-dashoffset(按周期归一化非负)
    std::string srcXml;                             // 源元素原文(<path d="..."/>/<rect ...>等; 空=预扫描未匹配)
    bool siblingOfPrev = false;                     // 与前一条曲线同源(shape级填充+描边拆分): srcXml只在首条承载,
                                                    // 导出按原文还原首条时本条跳过(原文已含描边语义)
};
struct SvgVectorDoc {
    int width = 0, height = 0;                      // 画布 px（与decodeSVG同口径，含4096上限）
    std::vector<SvgVecCurve> curves;                // 文档绘制序（后者在上）
    std::string sourceXml;                          // (#3037) SVG文档原文(未编辑时导出逐字节对等还原)

    // (#3037 #15385风主令) SMIL 动画 — nanosvg 不解析, 独立扫描提取。
    // rawXml 保原文(导出无损还原; shape 内嵌动画已随该曲线 srcXml 携带),
    // 结构化字段供显示侧时间求值与后续编辑UI。
    struct AnimKey {
        float t = 0.f;                              // keyTimes 归一化位置[0,1](无keyTimes=等距)
        std::string value;                          // 该关键帧属性值原文(色/d数值串/transform参数)
        float spline[4] = {0.f, 0.f, 1.f, 1.f};     // calcMode=spline 的 keySplines 控制点
        int calcMode = 0;                           // 0=linear 1=discrete 2=spline 3=paced
    };
    struct AnimTrack {
        std::string targetId;                       // 目标元素id(href优先, 缺省=父元素id)
        std::string attribute;                      // attributeName; animateTransform=类型(translate/scale/rotate/skewX/skewY)
        float dur = 0.f;                            // 秒(<=0=未声明/fill冻结语义由显示侧处理)
        float begin = 0.f;                          // 开始时间(秒, 支持偏移; event值(begin="x.click")不支持=0)
        int repeatCount = 1;                        // -1=indefinite
        float repeatDur = -1.f;                     // 秒(-1=未用)
        int additive = 0;                           // 0=replace 1=sum 2=base(叠加基础值)
        std::vector<AnimKey> keys;                  // values/from+to/by 归一化关键帧表
        std::string rawXml;                         // <animate>/<animateTransform>/<set>元素原文
    };
    std::vector<AnimTrack> anims;                   // 文档序(独立动画元素; shape内嵌动画也解析入此表)
};

/// 解析 SVG 为矢量曲线集；失败（解析失败/无可见形状）返回 false
bool decodeSvgVectors(const std::string& path, SvgVectorDoc& out);

/// 通过 Win32 解码 ICO（仅 Windows）
#ifdef _WIN32
PixelData decodeICO(const std::string& path);

/// WIC 解码（WebP / TIFF 等系统编解码器支持的格式）
PixelData decodeViaWIC(const std::string& path);

/// WIC 缩略图：用 IWICBitmapScaler 直接得到屏幕尺寸的 RGBA
/// 无需先解码到全分辨率（JPEG DCT 级下采样；PNG/WebP/TIFF 解码中缩放）
/// 仅适用于 WIC 支持的格式（jpg/png/webp/tiff/bmp），其它格式返回空
PixelData decodeViaWICQuick(const std::string& path, int maxDim);
#endif

/// 内置 PCX 解码（不支持编码）
PixelData decodePCX(const std::string& path);

/// 解码光标文件 (.cur / .xcur) → RGBA（首帧；ANI 由 CursorPlayer 处理）
PixelData decodeCursor(const std::string& path);

/// 解码文件为 RGBA 像素（线程安全，无 GL 调用）
PixelData decodeFile(const std::string& path);

/// 带可选最大尺寸限制的解码（对大图进行降采样）
/// fcpEffects: .fcc/.ora 图层调光调色/滤镜/美颜(fcc_adjust)是否在CPU合成时起效 —
/// 看图侧走 GPU 逐层起效(#2746)故传 false；缩略图/封面等无GPU产出最终画面传 true(#2790)
/// fcpGen: (#3045④) >0时fcp解析逐层检查代数, 落代即中止(调用方丢弃结果)
PixelData decodeFileDownsampled(const std::string& path, int maxDim, bool fcpEffects = false,
                                uint64_t fcpGen = 0);

/// 从内存字节解码图像（线程安全，无 GL 调用）
/// 优先级: FCP 容器 → libwebp → stb_image → WIC(系统编解码器) → RAW(LibRaw)
/// 支持: FCP, WebP, JPEG, PNG, BMP, GIF, PSD, TGA, HDR, PNM, TIFF/HEIF/ICO(系统), RAW相机底片
/// maxDim>0 时对结果做 box-filter 降采样（origW/origH 保留真实原始尺寸）
PixelData decodeMemory(const uint8_t* data, size_t size, int maxDim);

/// 快速解码为屏幕尺寸缩略图（用于渐进式加载首屏预览）
/// Windows 下 JPEG/PNG/WebP/TIFF/BMP 走 WIC IWICBitmapScaler；
/// 其它格式 (SVG/ICO/PCX/GIF) 回退到 decodeFileDownsampled (box-filter maxDim)
/// origW/origH 始终是真实原始尺寸，w/h 是缩略尺寸，downsampled 标识是否需要后续升级
PixelData decodeFileQuick(const std::string& path, int maxDim);

/// 读取文件为字节数组（Windows 下 Unicode 安全）
std::vector<unsigned char> readFileBytes(const std::string& path);

// ============================================================================
// 动画帧解码 — 用于编辑模式将所有帧展开为图层
// 支持格式: GIF, WebP(动画), ANI, ICO(多分辨率), FCP(动画)
// ============================================================================
struct AnimFrameData {
    std::vector<uint8_t> rgba;   // RGBA像素
    int w = 0, h = 0;
    double delay = 0.0;          // 帧延迟(秒)
};

/// 解码动画文件为所有帧
/// 成功时返回true, outFrames按帧序填充
/// 对于ICO(非动画), 返回所有分辨率帧
bool decodeAnimatedFrames(const std::string& path, std::vector<AnimFrameData>& outFrames);
