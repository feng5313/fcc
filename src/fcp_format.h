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
//          fcc_page="N"(#2944 页面归宿 0-based, 缺失=无归属)
//          fcc_anim_frame="1" fcc_anim_src="data/anim.avif" fcc_anim_idx="0"
//          fcc_frame_dur="100" fcc_frame_interp="none"/>
//
// P7 版本兼容：根元素 <image> 恒写 fcc_version="N"（写路径=当前
// kFcpFormatVersion，src/compat.h 单一定义点）；metadata.json 恒含
// format_version。读路径：属性缺失=按 v1 处理（历史文件）；未知更高版本
// → FcpDocument::formatVersion > kFcpFormatVersion，调用方（编辑器）应
// 只读打开（写功能禁用，docs/data-compatibility-refine.md §8）。
// ============================================================================
#include <cstdint>
#include <memory>   // shared_ptr: 图层缓存句柄(#2746, 渲染侧零拷贝读取)
#include <mutex>    // (#3058) fcpWriteMutexFor路径写互斥
#include <string>
#include <vector>

// (#3038) 加密体系类型: buildFcpEntries 加密策略(DocSecurity)与解密会话
#include "fcp_crypto.h"

// (#2820/#13997) 每线框矢量样式与 fcc_curves/fcc_vstyle 纯字符串编解码
// → 已拆至 fcp_str.h（#2859 P5: 实现在 compat.cpp 供单测直测；此处重导出,
//   必须位于 namespace fcp 之外——fcp_str.h 自带 namespace fcp 包裹）
#include "fcp_str.h"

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
// (#3036) 容器内部元数据条目: ".fcc.json"=每图元数据(图片参数/线框/粒子特效
// 等, 原sidecar内容); ".fcc.history.json"=撤销/重做历史({ts,undo,redo})。
// 旧档条目名"metadata.json"读取时回退兼容, 写入时移除。
constexpr const char* kFcpMetaEntry = ".fcc.json";
constexpr const char* kFcpHistoryEntry = ".fcc.history.json";
constexpr const char* kFcpMetaEntryLegacy = "metadata.json";
// 动画帧共享序列条目名 (stack.xml src 指向它 = 序列帧引用;
// 单独编码的动画帧 src 为 data/layerN.webp/avif, 走普通图层解码)
// 默认 WebP 动画序列(出图速度); AVIF序列为回退(跨帧压缩体积更小)
constexpr const char* kAnimSeqEntry = "data/anim.webp";
constexpr const char* kAnimSeqEntryAvif = "data/anim.avif";

// ============================================================================
// FCP 元数据条目: 不限个数不限长度, 支持文本/二进制/音频文件
// type: "text"=UTF-8文本, "binary"=原始二进制, "audio"=音频文件(看图/预览自动播放)
// data: 原始字节 (text类型存UTF-8字节)
// ZIP容器布局: metadata/manifest.json(清单) + metadata/data/N(数据文件, 全部STORED不压缩)
// frame: -1=文件级条目; >=0=动画帧专属条目(播放到该帧时audio播放/text显示为歌词)
// ============================================================================
struct FcpMetadataItem {
    std::string name;                 // 显示名/键名(用户可见)
    std::string type;                 // text | binary | audio
    std::vector<uint8_t> data;        // 内容字节(不限长度)
    int frame = -1;                   // 所属动画帧序号(fcc_anim_idx); -1=文件级
    // A1/A3(#2859): 稳定条目id — data文件名与条目引用的锚(增删/重排不漂移)。
    // 旧档缺失(-1) → 解析时按条目序补0..N-1(与旧data/N命名连续) ; 新增条目
    // 保存时取 max+1。frameLayer=帧级条目归属帧图层的histId(#2749稳定身份,
    // 插帧/重排不漂移; 0=未声明走frame序号, 旧版读者忽略这两个键零兼容)。
    int id = -1;
    int frameLayer = 0;

    bool isText() const { return type == "text"; }
    bool isBinary() const { return type == "binary"; }
    bool isAudio() const { return type == "audio"; }
    bool isFrameLevel() const { return frame >= 0; }

    std::string text() const { return std::string((const char*)data.data(), data.size()); }

    // (#15387) 内嵌启动脚本条目判定: 文件级 text 条目且 name=="startup.lua"
    // (不分大小写)。打开文档(进编辑器)时宿主经 lua 插件执行其内容。
    bool isStartupScript() const;

    // manifest.json 序列化 (name/type/file/size[/frame][/id/frame_layer])
    // — file=data/<id>(自包含引用, 旧版读者按file字段定位不受影响)
    static void serializeManifest(const std::vector<FcpMetadataItem>& items, std::string& outJson);
};

// ============================================================================
// WebP 动画序列解码(anim entry "data/anim.webp" 用)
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
// 图层压缩编码（WebP 优先, AVIF 回退）: RGBA → 图层字节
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
    std::string fccType;      // normal|mask|curve|curve-text|text(#2947)
    std::string curves;       // 序列化锚点（curve图层）
    std::string textboxes;    // (#2947) fcc_textboxes 文本层可编辑项串(与插件 pdf_text_format 同构)
    // (#2820/#13997) 矢量图模式: fcc_vector标记 + fcc_vstyle每线框样式串
    std::string vstyles;
    bool vectorMode = false;
    std::string adjustStr;    // 序列化调色参数（调光调色/滤镜/美颜, 需求#2746: 图层数据持久化）
    uint32_t layerId = 0;     // (#2749) 图层稳定身份(histId) — 调色范围链接锚点
    uint32_t inheritId = 0;   // (#3052) 继承目标histId(stack.xml fcc_inherit; 0=不继承)
    std::string adjustMaskStr;// (#2749) 序列化范围链接 "id,id"（线框/蒙版图层histId）
    std::vector<uint32_t> maskLinks; // (#2749) 解析后的范围链接（读路径填充）
    bool inverted = false;    // (#2749) mask/curve层反相(fcc_mask_invert)
    int page = -1;            // (#2944) 页面归宿(fcc_page, 0-based; 缺失=-1 未标注)
    float opacity = 1.f;
    bool visible = true;
    bool locked = false;
    // (#3038) 图层加密: encSlot=fcc_enc密钥槽id(0=未加密); encLocked=条目FCE
    // 加密且槽密钥缺失(像素未解码, 编辑器显示🔒, 保存透传密文条目)
    int encSlot = 0;
    bool encLocked = false;
    int offX = 0, offY = 0;
    // (#3046) 图层 offset 偏移(stack.xml fcc_offX/fcc_offY, 像素, 默认0/0):
    // 与 offX/offY(x/y 摆放)区分 — 更大画布合成空间附加平移, 多图层拼大图。
    // 编辑器链保留分离(Layer.fccOffX 供UI独立编辑); 看图链(FcpLayerRaw/
    // compositeFcp/帧元数据)在登记/消费时折算为有效摆放。
    float fccOffX = 0.f, fccOffY = 0.f;
    // (#2944图像层) PDF 图像对象独立像素层: 摆放缩放/旋转(fcc_scale_x/y +
    // fcc_rotation) + 自有标记(fcc_img*/fcc_img_edit) — 读写原样透传
    float scaleX = 1.f, scaleY = 1.f, rotation = 0.f;
    bool image = false;             // fcc_img="1"
    bool imgEdited = false;         // fcc_img_edit="1"(像素被改 → 写回重建)
    std::string imgHash;            // fcc_img_h(基线 hash hex)
    std::string imgBbox;            // fcc_img_bbox("offX,offY,scaleX,scaleY" 基线摆放)
    std::string imgMat;             // fcc_img_m("a,b,c,d,e,f" 原页矩阵 pt)
    std::string objIdx;             // (#2952 D3/R4) fcc_objidx("csv" 对象层锚点, 透传)
    std::string objSegs;            // (#2968) fcc_objsegs("objIdx:曲线数|..." 合并curve层分段表, 透传)
    // Krita兼容: 图层尺寸≠画布尺寸时, stack.xml中的x/y是图层在画布上的
    // 放置坐标(像素已经位于图层缓冲区左上角), 不是渲染偏移; 重新编码时
    // 保持x/y与图层尺寸不变即可无损转码
    int canvasW = 0, canvasH = 0; // 图层来源画布尺寸(转码校验用, 0=未知)
    bool isGraySource = false;    // ORA灰度mask兼容标记
    // ---- 动画帧属性 (fcp动画模式) ----
    bool isAnimationFrame = false;  // 动画帧图层标记
    int animFrameIdx = -1;          // (#15159-3) 帧归宿(fcc_anim_idx); -1=公共背景层/
                                    // 未知; >=0=帧组归属(与动画标记独立, 标记=渲染开关)
    double frameDurationSec = 0.1;  // 帧时长(秒)
    int frameInterp = 0;            // 帧插值: 0=离散(原none) 1=linear 2=fade 3=spline 4=paced
    // (#3067 F5 SMIL参数集) 样条keySplines(interp==3, "x1 y1 x2 y2")/循环次数
    // (-1=无限)/叠加(0=replace 1=sum); 旧文件缺省默认值兼容
    float frameSpline[4] = { 0.f, 0.f, 1.f, 1.f };
    int frameRepeat = -1;
    int frameAdditive = 0;
    // 帧专属元数据条目(编辑器动画帧图层携带; 保存时合入manifest frame字段)
    std::vector<FcpMetadataItem> frameMetadata;
    // 解码后填充:
    int w = 0, h = 0;                 // 图层像素尺寸（从图像数据探测）
    std::vector<uint8_t> rgba;        // 图层RGBA（普通层）
    std::vector<uint8_t> eraseMask;   // 擦除mask（mask/curve层）
    // (#2955) 惰性层透传字节: 非空=图层数据未载入编辑器(多页工程非显示页),
    // 保存时直接把源工程条目字节原样写入新工程(不重编码不丢数据); 条目名
    // 按字节头判别扩展名重新分配, stack.xml 属性仍从本结构生成。此时
    // rgba/eraseMask 为空、w/h 可为占位值(不参与该路径判定)。
    std::vector<uint8_t> rawEntry;
};

// ============================================================================
// FCP 文档动画全局设置 (stack.xml <image> 属性)
// ============================================================================
struct FcpAnimSettings {
    bool enabled = false;        // 动画模式
    double fps = 12.0;           // 帧率
    int interpolation = 0;       // 全局帧插值: 0=离散(原none) 1=linear 2=fade 3=spline 4=paced
};

// ============================================================================
// (#2957) 画布旋转/翻转标记 (stack.xml <image> 根属性, 文档级=全部页面统一)
// 渲染/导出时应用: 显示管线 GPU 侧变换(quad MVP 旋转+镜像), 数据本身
// 像素/矢量锚点不旋转不翻转; 保存为不支持标记的格式时烘焙进像素。
// rot 取值 0/90/180/270(顺时针); flipH/V 为画布内容镜像(绕画布中心)。
// ============================================================================
struct FcpCanvasOrient {
    int rot = 0;
    bool flipH = false, flipV = false;
    bool isDefault() const { return rot == 0 && !flipH && !flipV; }
};

// ============================================================================
// FCP 文件加载（主线程或后台线程皆可调用，纯CPU无GPU依赖）
// 返回 false = 不是有效 FCP 文件
// ============================================================================
struct FcpDocument {
    int canvasW = 0, canvasH = 0;
    std::vector<FcpLayerInfo> layers;      // bottom-up 顺序（与fcc保存的ora一致）
    std::string metadataJson;              // ".fcc.json"条目内容(可空; 旧档=metadata.json)
    std::string historyJson;               // ".fcc.history.json"条目内容(可空; 撤销/重做历史)
    std::vector<FcpMetadataItem> metadataItems; // 用户元数据条目(文本/二进制/音频)
    FcpAnimSettings anim;                  // 动画全局设置
    // (#2957) 画布旋转/翻转标记(fcc_canvas_rot/fcc_canvas_flip_h/fcc_canvas_flip_v;
    // 缺失=默认0/无翻转, 旧档零兼容)
    FcpCanvasOrient canvas;
    // P7: stack.xml 根元素 fcc_version（缺失=1 历史文件；> kFcpFormatVersion
    // = 未知更高版本 → 调用方只读打开，写功能禁用）
    int formatVersion = 1;
    bool loaded = false;

    // 是否存在音频元数据条目(看图/预览自动播放判定用)
    bool hasAudioMetadata() const {
        for (const auto& it : metadataItems) if (it.isAudio()) return true;
        return false;
    }
};

// 从内存解析 FCP
// onlyFirstAnimFrame: true = 动画序列只解码首帧(静态合成/缩略图秒开路径;
//   播放器渐进解码路径传 false = 全部帧)。默认 false = 全部帧
// keepImageNative: true = fcc_img(PDF图像对象)层保持原生尺寸+offX/offY 不画布化
//   (#2960 增量页片段并入编辑器, 与 editor.cpp 全量载入同摆放口径)。默认 false
// pageFilter: >=0 = (#3002 看图逐页)只解析归属该页(fcc_page==pageFilter)与公共
//   (无页归属)图层, 其他页连像素都不解压; -1 = 全部层(原行为)。
// keyPath: (#3038) 加密会话索引(通常=文件真实路径; 空=无法解密加密条目,
//   FCE条目按锁定处理)。全加密文件无密钥→整体解析失败(调用方据此弹密码)。
bool parseFcp(const uint8_t* data, size_t size, FcpDocument& outDoc,
              bool onlyFirstAnimFrame = false, bool keepImageNative = false,
              int pageFilter = -1, const std::string& keyPath = std::string(),
              uint64_t gen = 0);  // (#3045④) 解析代数: >0时逐层检查, 落代中止

// 从文件解析 FCP (onlyFirstAnimFrame/keepImageNative/pageFilter 语义同 parseFcp)
// (#3045④) mmap 零拷贝优先(条目按需换页=部分条目I/O), 回退 readFileBytes
bool loadFcp(const std::string& path, FcpDocument& outDoc,
             bool onlyFirstAnimFrame = false, bool keepImageNative = false,
             int pageFilter = -1);

// ============================================================================
// (#3045) 渐进式读取 — 大图/动画/多页面数据渐进读取最大化出图速度
// 首帧链路: 容器缩略图条目定点直读(毫秒级) → 后台全量解码无缝替换;
// 缩略图画面 = compositeFcp 静态口径(首帧组+stack序首个页组+公共层)。
// ============================================================================
// ①大图秒开: 文件级定点读(EOCD+中央目录+条目偏移直读), 零全档读入+零图层
// 解码。pageFilter<0=无页键(单页/动画档=缩略图整幅画面); pageFilter>=0 仅当
// =stack序首个页组页号才命中, 否则 false(回退全量路径, 避免显示错页)。
// ⑤加密档: 条目经 crypto::plainEntryBytes(keyPath) 解密, 无会话密钥→false
// 回退(锁定态显示语义不变, 不绕过保护)。
// ⑥.fcc_cache/{name}.jpg 为 shellext/缩略图盘缓存(viewer显示不读),
// 本接口零交集零冲突。
// outCanvasW/H=stack.xml画布尺寸(看图quick路径设origW/H→触发后台升级替换)
bool loadFcpThumbnailQuick(const std::string& path,
                           std::vector<uint8_t>& outRGBA,
                           int& outW, int& outH,
                           int& outCanvasW, int& outCanvasH,
                           int pageFilter = -1,
                           const std::string& keyPath = std::string());

// ④中断恢复: 视图切换时 bump 解析代数; parseFcp 携带 gen(0=不检查, 默认),
// 逐层解码前检查落代 → 提前中止返回 false(不产生半档), 需要时调用方重启解析
uint64_t fcpParseGenBump();
uint64_t fcpParseGenCurrent();

// ============================================================================
// (#3002风主令) 多页 .fcc 看图导航 — 轻量页结构查询(与插件多页格式同机制)
// 页号来自图层归属属性 fcc_page(#2944)。只读 ZIP 中央目录 + stack.xml,
// 零全档读取/零像素解码 → 目录扫描期逐文件统计必须毫秒级(大档数百MB)。
// outPages=升序去重页号。返回 false/空 = 非FCP、无页结构、动画文档(帧≠页,
// 由FcpAnimPlayer接管, 不做逐页展开)。
// ============================================================================
bool viewerPageList(const std::string& path, std::vector<int>& outPages);

// ============================================================================
// 解析 ORA 或 FCP（图层保留转码用: ora→fcp 不压扁多层结构）
// - mimetype = image/x-fcp → FCP
// - mimetype = image/openraster → ORA（图层可为 PNG, Krita 兼容:
//   图层尺寸≠画布 → top-down 顺序, 自动反转为 bottom-up）
// 返回 false = 不是有效 ORA/FCP 文件
// ============================================================================
bool parseOraOrFcp(const uint8_t* data, size_t size, FcpDocument& outDoc,
                   const std::string& keyPath = std::string());   // (#3038)
bool loadOraOrFcp(const std::string& path, FcpDocument& outDoc);

// ============================================================================
// FCP 合成（看图/缩略图/封面用）：所有可见图层 alpha 合成到画布
// 输出 canvasW*canvasH*4 RGBA（透明初始化）
// applyEffects=false(默认)=像素层只铺原始像素：调光调色/滤镜/美颜(fcc_adjust)
//   作为参数数据由看图侧 GPU 逐层起效(#2746)，CPU 合成不做效果计算，避免叠加
// applyEffects=true=无 GPU 场景(缩略图/内嵌缩略图/内嵌封面)产出最终画面：
//   CPU 效果链(fxcpu::applyEffectChain) + 调色范围链接(fcc_adjust_mask→线框/
//   蒙版并集, #2749)按范围混合，语义与看图侧 GPU 一致(#2790)
// includeVecPix=false(#3085 F11-问题3)=矢量线框层的保存像素不入基图: 看图主画面
//   链的矢量内容由 GPU 矢量叠加层(drawViewerVectorOverlay)唯一渲染, 基图再含
//   baked vecPix = 双画(alpha<1 变深)+动画期间留帧0残影。缩略图/内嵌封面/位图
//   播放器等无 GPU 叠加的场景保持 true。
// ============================================================================
bool compositeFcp(const FcpDocument& doc, std::vector<uint8_t>& outRGBA,
                  bool applyEffects = false, bool includeVecPix = true);

// (#3389) 矢量线框层CPU重光栅化钩子: 旧档保存像素烧录于#3383前渲染语义(开放
// 曲线重叠RGB加法=混色), parse后按当前显示语义重建层像素(editor域注入
// vector_cpu_raster实现, 采样/放置/调制与GPU显示链同一实现零漂移)。
// 返回false=复杂样式层回退烘焙像素。fcp_format零上层依赖故用函数指针注入。
using FcpVectorRebakeFn = bool (*)(const FcpLayerInfo&, int, int, std::vector<uint8_t>&);
void fcpSetVectorRebakeHook(FcpVectorRebakeFn fn);   // 稳态: 进程启动静态注册一次
FcpVectorRebakeFn fcpGetVectorRebakeHook();

// ============================================================================
// 图层调色参数数值 (调光调色/滤镜/美颜; fcc_adjust "k=v,k=v" 解析结果)
// 纯数据载体 — 效果一律由GPU shader实现，本模块不做像素计算
// ============================================================================
struct FcpAdjustVals {
    // 调光调色
    float he=0,hh=0,hs=0,bb=0,bc=0,sh=0,ss=0,sl=0,lb=0,lw=255,lg=1,ct=0,ci=0;
    // 滤镜
    float br=0,sa=0,na=0,va=0,vs=1,fa=0,vk=0,sd=0;
    // 美颜
    float ys=0,yw=0,yr=0,yp=0,ye=0;
    bool any() const {
        return he||hh||hs||bb||bc||sh||ss||sl||lb||lw!=255||lg!=1||ct||ci||
               br||sa||na||va||vs!=1||fa||vk||ys||yw||yr||yp||ye;
    }
};

// fcc_adjust字符串 → 参数数值 (键表与editor::encodeAdjustAttr一致)
FcpAdjustVals parseAdjustStr(const std::string& s);

// ============================================================================
// 解码侧图层缓存 (#2746): 解码线程(无GPU)解析FCP时登记各层原始像素+参数数值,
// 供主线程渲染逐层GPU起效。按路径LRU(限总字节), 无参数时fp=0(调用方直通原纹理)
// ============================================================================
struct FcpLayerRaw {
    int w = 0, h = 0;
    // (#3046) 有效摆放 = x/y + fcc_offX/Y(cacheFcpLayers登记时折算) — 看图渲染统一单偏移
    int offX = 0, offY = 0;
    float opacity = 1.f;
    bool visible = true;
    std::string fccType;        // normal|mask|curve|curve-text
    bool isAnimationFrame = false;
    int animFrameIdx = -1;      // (#2974) 帧归宿(fcc_anim_idx); 静态渲染=当前帧组
    int page = -1;              // (#15235) 页面归宿(fcc_page): 看图静态渲染按当前页组过滤
    std::vector<uint8_t> rgba;  // 原始像素(未应用效果)
    FcpAdjustVals adj;          // 未应用的调色参数数值
    std::vector<uint32_t> maskLinks;   // (#2749) 调色范围链接(线框/蒙版图层histId)
    std::vector<uint8_t> eraseMask;    // (#2749) mask/curve层蒙版(1字节/像素), 供范围GPU合成
    bool inverted = false;             // (#2749) curve层反相(mask取反)
    uint32_t layerId = 0;              // (#2749) 图层身份(histId), 链接解析用
    std::string curves;                // (#2778) fcc_curves锚点串 — 看图侧统一用
                                       // 锚点实时光栅化生成范围(与编辑模式同算法),
                                       // eraseMask位图仅作无锚点时的回退
    // (#2820/#13997) 矢量图模式: fcc_vector标记 + fcc_vstyle每线框样式串
    bool vectorMode = false;
    std::string vstyles;
    // (#3085 F11 统一链) 矢量帧动画看图装载所需帧参数(编辑播放链同源字段):
    // 继承链素材键 + 帧时长/插值/样条/循环/叠加 — 看图侧据此构造轻量 Layer
    // 复用编辑 svgFrameDiffTracks 轨道求值(一份代码, 不再独立 token 体系)
    uint32_t inheritId = 0;
    double frameDurationSec = 0.1;   // 与 FcpLayerInfo 同型(避免窄化警告)
    int frameInterp = 0;
    float frameSpline[4] = {0.f, 0.f, 1.f, 1.f};
    int frameRepeat = -1;
    int frameAdditive = 0;
    // (#3318) 图层摆放变换(旋转/缩放): 看图统一链矢量帧层渲染应用(与编辑同数学)
    float scaleX = 1.f, scaleY = 1.f, rotation = 0.f;
};

// ============================================================================
// (#15235风主令) 看图静态显示「当前组」口径 — 帧图层/页面图层是**组**: 静态渲染
// (看图画面/内嵌缩略图/无GPU合成)= 把当前组(栈序中首个出现的帧组 + 首个出现的
// 页组)视为可见后渲染, 其他帧/页面一律不处理(不参与合成、不占用画面)。
// 公共背景层(组键<0: 动画模式无帧归属层 / 无页归属层)恒参与。
// 子图层 visible = 用户对单层的独立状态, 照常生效(与编辑画布正交语义一致:
// 显示 = 组显示 && 层visible)。模板对 FcpLayerInfo / FcpLayerRaw 通用。
// ============================================================================
struct FcpCurGroups {
    int frame = -1;   // 当前帧组(栈序首个带动画标记层的帧号; -1=无帧组)
    int page = -1;    // 当前页组(栈序首个页归宿页号; -1=无页组)
};

template <typename Layers>
inline FcpCurGroups fcpStaticCurGroups(const Layers& ls) {
    FcpCurGroups g;
    for (const auto& l : ls) {
        if (g.frame < 0 && l.isAnimationFrame && l.animFrameIdx >= 0)
            g.frame = l.animFrameIdx;
        if (g.page < 0 && l.page >= 0) g.page = l.page;
    }
    return g;
}

// 该层归属「非当前」帧组/页组 → 静态显示不处理。
template <typename L>
inline bool fcpStaticOtherGroup(const L& l, const FcpCurGroups& g) {
    if (g.frame >= 0 && l.animFrameIdx >= 0 && l.animFrameIdx != g.frame) return true;
    if (g.page >= 0 && l.page >= 0 && l.page != g.page) return true;
    return false;
}

struct FcpLayerSet {
    int canvasW = 0, canvasH = 0;
    // (#2957) 画布旋转/翻转标记(stack.xml 根属性透传; 看图渲染据此叠加显示几何)
    FcpCanvasOrient canvas;
    uint64_t fp = 0;                        // 参数指纹(0=全默认, 无需GPU起效)
    // (#2834) 图层内容签名: 像素/蒙版/锚点串/样式串/几何属性全量哈希。
    // fp 只含调色参数与mask几何尺寸 — 编辑保存后像素与矢量曲线改变而参数不变时
    // fp 不变, 看图侧会沿用编辑前的GPU合成纹理(画面不更新)。重合成判定必须看 sig。
    uint64_t sig = 0;
    // (#2834) 登记代数(cacheFcpLayersRaw写入序号): 退出编辑器交接据此确认
    // 缓存已是"编辑后重新解码"的数据
    uint64_t gen = 0;
    std::vector<FcpLayerRaw> layers;        // bottom-up 序(同FcpDocument)
};

// (#2834) 当前图层缓存登记代数(每次 cacheFcpLayersRaw 写入递增)
uint64_t fcpCacheGeneration();

// 登记解码结果 (解码线程调用; 图层像素移入缓存, doc此后像素字段不再可用)
void cacheFcpLayers(const std::string& path, FcpDocument& doc);
// 直接登记图层状态 (#2746: "应用"/保存后同步, 使看图起效与当前数据一致不重复叠加)
// orient=(#2957)画布旋转/翻转标记(默认nullptr=默认0/无翻转)
void cacheFcpLayersRaw(const std::string& path, int canvasW, int canvasH,
                       std::vector<FcpLayerRaw> layers,
                       const FcpCanvasOrient* orient = nullptr);
// 丢弃缓存条目 (文件被外部改写等: 下次解码重新登记)
void invalidateFcpLayerCache(const std::string& path);
// 读取缓存 (渲染主线程调用; shared_ptr零拷贝)
bool getCachedFcpLayers(const std::string& path, std::shared_ptr<const FcpLayerSet>& out);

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
//   metadata/manifest.json + metadata/data/N (用户元数据) → Thumbnails/thumbnail.avif
// 动画帧图层(isAnimationFrame=true)打包为单个 data/anim.avif 序列(跨帧压缩)
// webpQuality=全局图层压缩质量; frameQuality=动画帧序列压缩质量(负值=跟随webpQuality)
// orient=(#2957)画布旋转/翻转标记(写<image>根属性; nullptr/默认=不写, 旧档兼容)
bool buildFcpEntries(int canvasW, int canvasH,
                      const std::vector<FcpLayerInfo>& layers,
                      const std::string& metaJson,
                      FcpAppendEntryFn append, void* userData,
                      float webpQuality = kDefaultAvifQuality,
                      void (*progress)(float, void*) = nullptr,
                      void* progressUser = nullptr,
                      const FcpAnimSettings* anim = nullptr,
                      const std::vector<FcpMetadataItem>& metaItems = {},
                      float frameQuality = -1.f,
                      const FcpCanvasOrient* orient = nullptr,
                      const std::string& historyJson = std::string(),
                      // (#3038) 加密: sec=会话安全头(nullptr/无特性=明文v1格式);
                      // keyPath=取槽密钥的会话路径。启用时写security.bin+fcc_version=2,
                      // fullEnc→全部内容条目(slot0), l.encSlot>0→对应图层条目(slot)。
                      const crypto::DocSecurity* sec = nullptr,
                      const std::string& keyPath = std::string());

// 单文件保存（异步保存线程内部使用；写文件由调用方完成也可以用这个便捷版）
// webpQuality=全局图层压缩质量; frameQuality=动画帧序列压缩质量(负值=跟随webpQuality)
// historyJson=(#3036)撤销/重做历史容器条目".fcc.history.json"(空=不写)
bool saveFcpFile(const std::string& path,
                  int canvasW, int canvasH,
                  const std::vector<FcpLayerInfo>& layers,
                  const std::string& metaJson,
                  float webpQuality = kDefaultAvifQuality,
                  const FcpAnimSettings* anim = nullptr,
                  const std::vector<FcpMetadataItem>& metaItems = {},
                  float frameQuality = -1.f,
                  const FcpCanvasOrient* orient = nullptr,
                  const std::string& historyJson = std::string());

// ============================================================================
// (#3036) .fcc 容器内部元数据条目
// 元数据=".fcc.json"条目(图片参数/线框/粒子特效等, 原sidecar内容);
// 撤销/重做历史=".fcc.history.json"条目({ts,undo,redo}紧凑格式)。
// 旧档条目名"metadata.json"读取时回退兼容, 写入时移除。
// ============================================================================
// 路径是否.fcc工程(大小写不敏感扩展名判定)
bool isFccPath(const std::string& path);

// 图片有效元数据JSON文本(元数据统一读入口):
// 普通图片→{dir}/.fcc_cache/{name}.fcc.json sidecar(原readSidecarFccJson语义);
// .fcc文件→容器".fcc.json"条目(#15375 不兼容老数据: 不读遗留sidecar/旧条目)。
// 返回空串 = 无
std::string readEffectiveFccJson(const std::string& imagePath);

// 轻量读FCP容器元数据条目(.fcc.json优先, 旧档回退metadata.json) —
// 只解ZIP条目, 不解码图层像素
// (loadFcp会全量解码28层AVIF秒级; 调色JSON恢复等元数据场景专用)
// 返回空串 = 无metadata或非fcp
std::string loadFcpMetadata(const std::string& path);

// (#3058) 异步更新FCP容器元数据: 只写内存overlay立即返回(µs级, 看图旋转/调色
// 等交互路径零卡顿), 由后台线程去抖落盘 — 落盘优先"原位槽位更新"(零临时文件
// 零整包重写), 不满足时"尾部追加+重建中央目录"(同样无临时文件)。
// 写".fcc.json"条目并移除旧"metadata.json"条目; metaJson为空=删除元数据条目。
// loadFcpMetadata优先读overlay → 进程内所有读路径立即看到最新元数据。
// 返回 false = 参数无效; 磁盘写失败由后台重试(日志), 不影响返回值
bool writeFcpMetadata(const std::string& path, const std::string& metaJson);

// 轻量读FCP容器撤销/重做历史条目(".fcc.history.json")文本; 空串=无
std::string loadFcpHistory(const std::string& path);

// (#3058) 异步更新撤销/重做历史条目(内存overlay+后台落盘, 语义同上)
// historyJson为空=删除条目(无历史)
bool writeFcpHistory(const std::string& path, const std::string& historyJson);

// (#3058) 同步flush内存overlay中待落盘的容器元数据/历史:
// onlyPath空=全部; waitMs最长等待。返回true=全部落盘完成。
// 用于"保存到文件元数据"显式烘焙与退出前兜底(防止进程终止丢内存改动)。
bool flushFcpMetaWrites(int waitMs = 10000,
                        const std::string& onlyPath = std::string());

// (#3058) .fcc路径级写互斥: 编辑器整文件重写(editor.cpp writeZipFile)与
// 后台元数据落盘/条目重写共用同一把锁, 防交错写撕裂文件。
std::shared_ptr<std::mutex> fcpWriteMutexFor(const std::string& path);

// (#3038) 只替换/删除容器安全头条目 security.bin 并重写文件(其余条目原样透传,
// 零像素解码、不做版本判定): 加密设定(只读开关/全加密开关)即时落盘用。
// secBytes 空 = 删除该条目。成功后会话按磁盘对齐(markSaved)。
bool writeFcpSecurityEntry(const std::string& path, const std::vector<uint8_t>& secBytes);

// 轻量读FCP全部用户元数据条目(零像素解码) — 看图/预览音频自动播放判定用
// 只读 metadata/manifest.json + metadata/data/N, 不解码任何图层像素
// 返回 false=非fcp/无manifest; outItems填充文本/二进制/音频条目(含data字节)
bool loadFcpMetadataItems(const std::string& path, std::vector<FcpMetadataItem>& outItems);

// (#2957) 轻量读画布旋转/翻转标记: 纯stack.xml文本解析, 零像素解码(毫秒级)
// 看图显示基线合并用(静态/动画.fcc通用, 不依赖图层缓存就绪)。
// 返回 false=非fcp/读失败(out保持默认)
bool loadFcpCanvasOrient(const std::string& path, FcpCanvasOrient& out);

// (#3383风主令) 轻量画布尺寸查询: 定点读尾窗CD+stack.xml文本, 零全档读/零像素
// 解码(毫秒级) — 快显cap=fit屏幕显示尺寸的探测用(页键#pN自动剥离)。
// 返回 false=非fcp/解析失败(outW/outH=0)
bool probeFcpCanvasSize(const std::string& path, int& outW, int& outH);

// ============================================================================
// 动画帧元数据(纯stack.xml文本解析, 零像素解码) — 渐进播放管线用
// onlyFirstAnimFrame的loadFcp只保留首帧层, 其余帧的dur/interp拿不到;
// 本接口解析全部动画帧层的 src/时长/插值/透明度
// ============================================================================
struct FcpFrameMeta {
    std::string src;       // data/anim.avif 或独立layer文件
    double durSec = 0.1;
    int interp = 0;
    float spline[4] = { 0.f, 0.f, 1.f, 1.f };   // (#3067 F5) 帧层keySplines(interp==3)
    int repeat = -1;                            // (#3067 F5) 循环次数(-1=无限)
    float opacity = 1.f;
    int frameIdx = 0;      // fcc_anim_idx(帧号; 同帧多层=同帧组, 帧画面=组内层合成)
    // (#3046) 有效摆放 = x/y + fcc_offX/Y(loadFcpFrameMetas解析时折算)
    int offX = 0, offY = 0; // (#2974) 帧内多层合成摆放(stack.xml x/y; 独立条目帧层)
};
// 返回false=非fcp/无动画帧; outSeqEntry=序列条目名(空=全独立文件)
bool loadFcpFrameMetas(const std::string& path,
                       std::vector<FcpFrameMeta>& outMetas,
                       std::string& outSeqEntry);

// ZIP CRC32（与 editor.cpp computeCRC32 相同算法，供外部写ZIP复用）
uint32_t fcpCrc32(const uint8_t* data, size_t len);

} // namespace fcp
