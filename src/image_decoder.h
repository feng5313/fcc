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

#include "svg_anim.h"   // (#3042 S3) SMIL/CSS 动画轨道(解析/求值共用核心)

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
PixelData decodeSVG(const std::string& path, bool stripAnimated = false);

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
    bool siblingOfPrev = false;                     // 与前一条曲线同源(shape级填充+描边拆分/同组同样式#3430/use展开): srcXml只在首条承载,
                                                    // 导出按原文还原首条时本条跳过(原文已含描边语义)
    bool useSib = false;                            // (#3430) use展开耦合标记(非首副本): 动画同源扩展精确判定用
    int clipRefIdx = -1;                            // (#3041) 元素引用 clipPath 的展开实例序(=SvgVectorDoc.clipRefs 下标; -1=无)
    std::string groups;                             // (#3042) 祖先容器id链(空格分隔, 根→叶; SMIL/CSS组级目标解析)
    int docShapeIdx = -1;                           // (#3042) 预扫描文档序(CSS无id元素 "@shapeN" 目标解析)
    float glowSigma = 0.f;                          // (#3182④) feGaussianBlur stdDeviation(画布px; 0=无辉光; filter引用解析)
    float furScale = 0.f;                           // (#3182①) feDisplacementMap scale(毛绒位移振幅画布px; 0=无毛绒)
    float furFreq = 0.f;                            // (#3182①) feTurbulence baseFrequency(噪声频率 周期/px)
    int   furOct = 2;                               // (#3196) feTurbulence numOctaves(缺省2)
    int   furSeed = 0;                              // (#3199) feTurbulence seed(SVG缺省0)
    // (#3199) feDropShadow组投影: 祖先容器(含匿名组)filter引用解析。
    // shadowGroup=所属投影组实例id(preScan容器帧槽位, 同id曲线集合=组员且
    // SVG文档序连续); shadowCol含flood-opacity; sigma/dx/dy画布px。
    float shadowSigma = 0.f;
    float shadowDx = 0.f, shadowDy = 0.f;
    uint8_t shadowCol[4] = {0,0,0,0};
    int   shadowGroup = 0;                          // 0=非投影组成员
};

// (#3041 S2b) <text>/<tspan> 独立扫描条目 — nanosvg 不解析文本, 由 svgScanTextItems
// 按文档序提取(与 svgPreScanShapes 同源扫描技术)。坐标已含 viewBox 换算与祖先
// transform, y=首行基线; 字号/字距已换算画布px。
struct SvgTextItem {
    std::string id;                     // 元素id(<text>的id属性; JS textContent动态映射用, 空=无id)
    float x = 0.f, y = 0.f;             // 锚点画布px(y=基线; text-anchor 语义: start=左端/middle=中心/end=右端)
    std::string text;                   // UTF-8(XML 实体已解码; 多行以 \n 分隔)
    std::string fontFamily;             // font-family 首候选(空=默认)
    float fontSizePx = 16.f;            // 画布px
    int weight = 400;                   // 100..900("bold"=700)
    int italic = 0;                     // font-style italic/oblique
    int textAlign = 0;                  // text-anchor: 0=start 1=middle 2=end
    std::string decoration;             // text-decoration 原文(underline 等; 旁路, 显示/导出降级)
    float letterSpacingPx = 0.f;        // 画布px
    uint8_t color[4] = {0, 0, 0, 255};  // 填充(含 fill-opacity×opacity 继承累积; 渐变=stop均值近似)
    std::string fillRef;                // fill="url(#id)" 渐变引用(旁路保真; 主模型降级均值色)
    std::string srcXml;                 // 元素原文(<text>整段; 供签名/溯源)
    int docShapeIdx = 0;                // 文档序定位(此前已见的可见shape数; 编辑层据此与曲线层排序)
};

// (#3041 S2b) <image> 引用解码条目 — data URI / 相对路径 → 像素内嵌化
struct SvgImageItem {
    float x = 0.f, y = 0.f, w = 0.f, h = 0.f;   // 目标矩形(画布px; 已含 transform 作用于四角的包围盒)
    std::vector<uint8_t> rgba;                  // 解码像素(straight RGBA; 失败=空)
    int pw = 0, ph = 0;                         // 像素原始尺寸
    float opacity = 1.f;                        // 元素/组继承 opacity
    std::string href;                           // 原始 href(旁路)
    std::string srcXml;                         // 元素原文
    int docShapeIdx = 0;                        // 文档序定位(同 SvgTextItem)
};

// (#3041 S2b) clipPath 引用展开实例 — clip 定义内容按引用元素坐标链实例化后的曲线
struct SvgClipRef {
    std::string clipId;                 // clipPath id
    std::string rawDef;                 // <clipPath> 原文(往返旁路)
    std::vector<SvgVecCurve> curves;    // clip 形状曲线(画布px; 仅几何+填充语义)
};

// (#3041 S2b) clipPath 定义(扫描收集, 展开消费)
struct SvgClipDefLite {
    std::string id, inner, units, xform, raw;   // id/内容原文/clipPathUnits/自身transform/整支原文
};
struct SvgVectorDoc {
    int width = 0, height = 0;                      // 画布 px（与decodeSVG同口径，含4096上限）
    std::vector<SvgVecCurve> curves;                // 文档绘制序（后者在上）
    std::string sourceXml;                          // (#3037) SVG文档原文(未编辑时导出逐字节对等还原)

    // (#3037 #15385风主令) SMIL 动画 — nanosvg 不解析, 独立扫描提取。
    // rawXml 保原文(导出无损还原; shape 内嵌动画已随该曲线 srcXml 携带)。
    // (#3042 S3) 结构迁移至 svg_anim.h(svganim::Track/Key, 求值共用):
    // 新增 end/freeze/accumulate/toAnim/CSS 扩展字段 + targetCurves
    // (解码期按 包含→id→祖先组 解析的目标曲线索引)。
    using AnimKey = svganim::Key;
    using AnimTrack = svganim::Track;
    std::vector<AnimTrack> anims;                       // 文档序(独立动画元素; shape内嵌动画也解析入此表)

    // (#3041 S2b) text/image/clipPath 导入方向扩展(文档序)
    std::vector<SvgTextItem> textItems;                 // <text>/<tspan> 独立扫描(nanosvg 不解析文本)
    std::vector<SvgImageItem> imageItems;               // <image> href 解码→像素内嵌化
    std::vector<SvgClipRef> clipRefs;                   // 被引用的 clipPath 展开实例(曲线级 clipRefIdx 指向此表)
    std::vector<SvgClipDefLite> clipDefs;               // clipPath 定义(扫描收集, svgExtractVectors 展开消费)
    int firstShapeIdx = -1;                             // 首个配对成功的 shape 预扫描序(-1=无曲线; text/image 层排序用)

    // (#3363) 内嵌 JS 脚本 — <script> 内容(文档序, XML 实体已解码, CDATA 已
    // 剥壳; type 非 JS 的与外部 href 引用的跳过) + DOM 元素快照。经看图载体
    // 'J' token 传输, QuickJS 插件(可选, 异步加载)执行; 插件缺失时旁路不执行。
    std::vector<std::string> scripts;                   // 内嵌脚本源码
    std::string elementsJson;                           // JS数组字面量 [{id,tag,attrs:{名:值}}](带 id 元素快照)
    std::vector<std::string> gradDefs;                  // (#3390) 渐变defs原文(linearGradient/radialGradient含<stop>, 动态元素mini-SVG嵌入)
};

/// 解析 SVG 为矢量文档(曲线/text/image/clip)；失败（解析失败/无可见内容）返回 false。
/// (#3041) 有 textItems/imageItems 也算有效文档(纯文本/纯位图 SVG 可进编辑)。
bool decodeSvgVectors(const std::string& path, SvgVectorDoc& out);

/// (#3406) NSVGpath 贝塞尔→固定密度折线(xy对, 画布px域, transform已烘入pts)。
/// JS动态层mini-SVG→GPU矢量管线的anchors同源口径(kSvgGeoFlatPerSeg)。
struct NSVGpath;
void svgFlattenFixedSegs(NSVGpath* pa, int kPerSeg, std::vector<float>& flat);
/// (#3406) NSVG色(u32 ABGR)→straight RGBA×shapeOpacity(与svgExtractVectors同源语义)。
void svgUnpackColor(unsigned int c, float shapeOpacity, uint8_t out[4]);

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
/// includeVecPix: (#3404) 矢量线框层像素是否参与CPU合成 — 看图快显链传 false
/// (底图不含烘焙矢量, 矢量笔迹恒由renderer GPU叠加层AA渲染); 缩略图/封面等
/// 无GPU叠加场景(默认)保持 true(#3085)
PixelData decodeFileDownsampled(const std::string& path, int maxDim, bool fcpEffects = false,
                                uint64_t fcpGen = 0, bool includeVecPix = true);

/// 从内存字节解码图像（线程安全，无 GL 调用）
/// 优先级: FCP 容器 → libwebp → stb_image → WIC(系统编解码器) → RAW(LibRaw)
/// 支持: FCP, WebP, JPEG, PNG, BMP, GIF, PSD, TGA, HDR, PNM, TIFF/HEIF/ICO(系统), RAW相机底片
/// maxDim>0 时对结果做 box-filter 降采样（origW/origH 保留真实原始尺寸）
PixelData decodeMemory(const uint8_t* data, size_t size, int maxDim);

/// (#3383风主令) 头尺寸探测(零像素解码): 读前64KB头, WIC系统编解码器优先,
/// stbi_info回退(png/jpg/gif/bmp/webp等)。返回false=无法探测。
bool probeImageHeaderSize(const std::string& path, int& outW, int& outH);

/// 快速解码为屏幕尺寸缩略图（用于渐进式加载首屏预览）
/// Windows 下 JPEG/PNG/WebP/TIFF/BMP 走 WIC IWICBitmapScaler；
/// 其它格式 (SVG/ICO/PCX/GIF) 回退到 decodeFileDownsampled (box-filter maxDim)
/// origW/origH 始终是真实原始尺寸，w/h 是缩略尺寸，downsampled 标识是否需要后续升级
/// (#3404) standaloneFx保留兼容参数(已无效): .fcc快显恒走全量合成且矢量
/// 不烘焙 — 矢量笔迹由renderer GPU叠加层AA渲染(#3389), 与调色参数fp
/// 解耦; 层缓存与底图同批登记, 首帧即AA无缺笔迹窗口
PixelData decodeFileQuick(const std::string& path, int maxDim,
                          bool standaloneFx = true);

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
