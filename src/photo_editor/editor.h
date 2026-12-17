#pragma once
// ============================================================================
// fcc Photo Editor — Core Header
//
// 设计原则:
// 1. GPU优先: 图层合成完全在GPU上完成 (DX11 render target + alpha blend)
// 2. CPU只做必须逐像素的操作 (画笔/填充/选区/滤镜)
// 3. 统一alpha混合函数, 消除重复代码
// 4. 矢量图标 (ImDrawList几何图元), 不用文字/emoji
// ============================================================================
#include <cstdint>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <string>
#include <vector>
#include <memory>
#include <functional>
#include "../rand_util.h"   // frand (ensureVintageScratchSeed)
#include <set>
#include <map>       // (#14960) insertedAnchors: 插入页 id→锚点
#include <list>      // (#3363) svgAnimVectorDisplayFrame jsLive: JS合成轨道活性同步
#include <atomic>    // (#2944) 惰性页背景: 线程产出标志
#include <thread>    // (#2944) 惰性页背景: 后台渲染线程
#include <mutex>     // (#2955) stratum 结果互斥(弃用在飞 detach 并存期)
#include "../worker_pool.h"   // #3115 命名线程生命周期（插件请求线程→卸载/退出前有界回收）
#include "../render_backend.h"
#include "../fcp_format.h"   // FcpMetadataItem 元数据条目类型(轻量header)
#include "../image_decoder.h" // (#2678F) PixelData: loadFromPixelData接管解码缓冲
#include "editor_text.h"     // (#2947) TextItem 文本图层数据模型(fcc_textboxes 编解码同构)

#include "../log.h"          // 日志输出: dbgPrint/LOGD/LOGI/LOGW(单一声明源, 消手抄漂移)

// 全局前向声明(视频面板/输入控制引用预览播放器; 定义在fcp_anim_player.h)
class FcpAnimPlayer;

namespace editor {

// ============================================================================
// 枚举
// ============================================================================
enum class Tool : int {
    None = 0, Brush, Eraser, Fill, Gradient, Text, Eyedropper,
    SelectRect, SelectLasso, SelectMagic, SelectEllipse,
    Move, Hand, Zoom, Curve,
};

// 4种笔刷形状
enum class BrushShape : int {
    Round = 0,     // 圆形(默认)
    Calligraphy,   // 书法(45度扁)
    Airbrush,      // 喷枪(散点)
    Flat,          // 扁平(水平)
};

enum class InputMode { MouseTouch, Touch };

// (#2878) 粉笔(shape==3)矢量渲染笔画种子: 首锚点归一化坐标哈希 →
// 同一笔画所有dab共用同一颗粒图案(与像素模式per-stroke种子语义一致:
// 重叠不互补=颗粒感, 未覆盖处露填充色#14490); 位置哈希会使每个dab图案
// 独立互补填平颗粒。首锚点=绘画起笔点(拟合保留首点), 归一化域量化
// 1024档: 幂等(重渲/保存重载恒同种子, 序列化精度1e-6<<量化步长)。
// 喷枪不适用(颗粒互补=连续喷涂语义), 保持per-dab位置哈希。
inline float vectorStrokeSeed(float nx, float ny) {
    uint32_t hx = (uint32_t)(nx * 1024.f), hy = (uint32_t)(ny * 1024.f);
    uint32_t h = hx * 73856093u ^ hy * 19349663u;
    h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
    return (float)(h & 0xFFFFFFu) * (1000.f / 16777216.f);
}

enum BlendMode {
    BlendNormal = 0, BlendMultiply, BlendScreen, BlendOverlay,
    BlendDarken, BlendLighten, BlendColorDodge, BlendColorBurn,
    BlendSoftLight, BlendHardLight, BlendDifference, BlendExclusion,
    BlendHue, BlendSaturation, BlendColor, BlendLuminosity,
    BlendCount
};

// ============================================================================
// 选区: 灰度蒙版 (0=未选, 255=全选, 中间=羽化)
// ============================================================================
struct Selection {
    int w = 0, h = 0;
    std::vector<uint8_t> mask;
    bool isEmpty = true;
    uint32_t version = 0; // 变更计数器, 用于GPU纹理缓存失效检测
    // (#2756) 选区来源标记: true=由选中线框图层(curve mask)派生;
    // 取消选中全部线框时只清这类选区, 像素工具(魔术棒/矩形/套索)选区保持
    bool fromCurves = false;

    void reset(int cw, int ch) { w=cw; h=ch; mask.assign((size_t)cw*ch, 0); isEmpty=true; ++version; }
    void clear() { std::fill(mask.begin(), mask.end(), 0); isEmpty = true; fromCurves=false; ++version; }
    void selectAll(int cw, int ch) {
        if ((int)mask.size() != (size_t)cw*ch || w!=cw || h!=ch) reset(cw, ch);
        std::fill(mask.begin(), mask.end(), 255); isEmpty = false; ++version;
    }
    bool hasSelection() const { return !isEmpty; }
    float strengthAt(int x, int y) const {
        if (x<0||x>=w||y<0||y>=h) return 0.f;
        return mask[(size_t)y*w+x] / 255.f;
    }
};

// ============================================================================
// 调光调色 + 滤镜 + 美颜 参数 (需求#2734-6/#2746: 每图层数据)
// 编辑模式: 滑块绑定到选中图层的adjust成员, GPU实时渲染;
// 未应用的参数即图层数据本身(非破坏性): 参数变更=未保存修改(置dirty), 落盘为fcc_adjust,
// 渲染侧(.fcc合成/编辑器GPU)识别并起效; 调光调色/滤镜/美颜各自"应用"才转为像素直接变化
// ============================================================================
struct EditorAdjustData {
    bool hasData = false; // 是否有任何非默认调整

    // HDR
    float hdr_exposure = 0, hdr_highlight = 0, hdr_shadow = 0;
    // 亮度/对比度
    float bc_brightness = 0, bc_contrast = 0;
    // 色相/饱和度/明度
    float hsl_hue = 0, hsl_saturation = 0, hsl_lightness = 0;
    // 色阶
    float levels_black = 0, levels_white = 255;
    float levels_gamma = 1.0f;
    // 色彩平衡
    float cb_temp = 0, cb_tint = 0;
    // 滤镜
    float blur_radius = 0;
    float sharpen_amount = 0;
    float noise_amount = 0;
    float vignette_amount = 0, vignette_size = 1;
    float film_amount = 0;      // 胶片效果强度 (0=off, 0~1)
    float vintage_amount = 0;   // 复古效果强度 (0=off, 0~1)
    float scratch_seed = 0;     // 复古划痕随机种子 (首次应用时生成, 持久化—每图划痕不同且稳定)

    // 修改范围链接(#2749): 效果只作用于这些线框/蒙版图层(mask/curve)的并集内;
    // 空=不限制范围。存 histId(图层稳定身份), 随图层数据持久化(fcc_adjust_mask)
    std::vector<uint32_t> maskLinks;
    bool hasLinks() const { return !maskLinks.empty(); }

    // 美颜
    float beauty_smooth = 0;     // 磨皮强度 (0=off, 0~1)
    float beauty_whiten = 0;     // 美白强度 (0=off, 0~1)
    float beauty_redden = 0;     // 红润强度 (0=off, 0~1)
    float beauty_sharpen = 0;    // 细节锐化 (0=off, 0~1)
    float beauty_eye_brighten = 0; // 亮眼 (0=off, 0~1)

    bool isDefault() const {
        return hdr_exposure==0 && hdr_highlight==0 && hdr_shadow==0 &&
               bc_brightness==0 && bc_contrast==0 &&
               hsl_hue==0 && hsl_saturation==0 && hsl_lightness==0 &&
               levels_black==0 && levels_white==255 && levels_gamma==1.0f &&
               cb_temp==0 && cb_tint==0 &&
               blur_radius==0 && sharpen_amount==0 && noise_amount==0 &&
               vignette_amount==0 &&
               film_amount==0 && vintage_amount==0 &&
               beauty_smooth==0 && beauty_whiten==0 && beauty_redden==0 &&
               beauty_sharpen==0 && beauty_eye_brighten==0;
    }
    void reset() { *this = EditorAdjustData{}; }
};

// ============================================================================
// 图层: CPU像素缓冲 + GPU纹理句柄
// ============================================================================
struct Layer {
    std::string name;
    int w = 0, h = 0;
    std::vector<uint8_t> pixels;   // RGBA8 (蒙版图层: 完整像素, alpha=蒙版强度#2750)
    std::vector<uint8_t> eraseMask; // 擦除mask (255=已擦除, 0=未擦除; 线框图层=覆盖强度)
    uint32_t texHandle = 0;        // render::TexHandle (像素纹理)
    uint32_t maskTexHandle = 0;    // render::TexHandle (eraseMask纹理, 仅线框图层使用)
    bool texDirty = true;
    // (#2749/#2750) 蒙版内容代数: 线框层=uploadMaskTexture递增; 蒙版层=像素纹理
    // 上传/直接涂改时递增 — 关联此层的调色范围(线框/蒙版并集)随之变化,
    // editorPreRenderAdjust 据此实时重渲
    uint32_t maskRev = 0;
    // 每图层调光调色/滤镜/美颜参数 (需求#2734-6, GPU实时+应用烘焙)
    EditorAdjustData adjust;
    bool maskTexDirty = false;
    // 脏矩形: 标记pixels中已修改的区域, 避免全量纹理上传
    bool dirtyRectValid = false;
    int dirtyMinX = 0, dirtyMinY = 0, dirtyMaxX = 0, dirtyMaxY = 0;
    // mask脏矩形: 标记eraseMask中已修改的区域, 避免全量mask纹理上传
    bool maskDirtyRectValid = false;
    int maskDirtyMinX = 0, maskDirtyMinY = 0, maskDirtyMaxX = 0, maskDirtyMaxY = 0;
    // ── Undo/Redo增量快照支持 ──
    // histId: 图层稳定身份标识(跨undo/redo/合并保持), 用于快照间对齐同一逻辑图层。
    // 0=无效(未分配)。restore从快照重建时继承快照中的histId, 合并新层继承首个源层的histId。
    uint32_t histId = 0;
    // changeRect: 自上次pushSnapshot以来的像素+mask变化包围盒(保守上界)。
    // pushSnapshot读取后调用resetChangeRect()清零。false=自上次快照以来无变化。
    // 写入点规则: 所有直接修改pixels/eraseMask的代码必须markChangeRect(保守区域)
    bool changeRectValid = false;
    int changeMinX = 0, changeMinY = 0, changeMaxX = 0, changeMaxY = 0;
    bool visible = true;
    float opacity = 1.0f;
    int blendMode = BlendNormal;
    float offsetX = 0, offsetY = 0;
    // (#3046) offset 偏移: stack.xml fcc_offX/fcc_offY — 图层在更大画布合成空间中的
    // 附加平移(像素, 默认0), 与 offsetX/Y(画布内摆放)区分; 多不同 offset 图层拼大图。
    // 有效位置 = offsetX+fccOffX(渲染/命中/导出全链路统一经 effOff*):
    //   摆放(offsetX/Y) = move工具拖动等画布内定位
    //   offset(fccOff*)  = 合成空间平移(图层标签页输入; 组行选中=整组delta累积)
    float fccOffX = 0.f, fccOffY = 0.f;
    float effOffX() const { return offsetX + fccOffX; }
    float effOffY() const { return offsetY + fccOffY; }
    float rotation = 0;  // 旋转角度(度), 顺时针
    float scaleX = 1.0f, scaleY = 1.0f;  // 图层缩放
    bool isMaskLayer = false;      // (#2750) 蒙版图层: 完整RGBA像素图层+本标记,
                                   // 强度=alpha; 可双向转换("转换为蒙版/图片")、
                                   // 画笔/橡皮直接涂改; 仅限制编辑范围, 不参与像素合成
    bool isCurveLayer = false;     // 贝塞尔曲线图层(线框): eraseMask=覆盖强度, 可见时作为有效mask
    bool isTextMask = false;       // 文字mask图层(也是curve图层): isCurveLayer+isTextMask 标记来源为文字
    bool inverted = false;         // 反选(仅curve/文字mask图层): mask取反(255-mask)
    bool locked = false;           // 锁定(仅普通/mask图层): 不可移动/删除/"合并图层"/橡皮穿透
    float frameDelay = 0.0f;       // 动画帧延迟(秒), >0表示此图层来自动画帧
    bool isAnimationFrame = false; // 动画帧图层: 标记来自动画文件, "合并图层"保持每帧独立
    int frameInterp = 0;           // 帧插值(动画模式, 对齐SMIL calcMode): 0=离散discrete
                                   // (原none) 1=线性linear 2=淡入fade(fcc扩展, 像素路径与
                                   // 线性同为混合) 3=样条spline 4=等速paced (与下一帧)
    // (#3067 F5 SMIL参数集) 样条keySplines控制值(帧i控制帧i→i+1段缓动, 仅
    // frameInterp==3生效); 默认0,0,1,1=线性。UI序{离散,线性,样条,等速,淡入}
    float frameSpline[4] = { 0.f, 0.f, 1.f, 1.f };
    int frameRepeat = -1;          // 循环次数: -1=无限(默认现状) 1..N=次数(SMIL repeatCount)
    int frameAdditive = 0;         // 叠加: 0=替换replace 1=叠加sum(SMIL additive, 值轨)
    // (#2974) 动画帧归宿: 0-based 帧号(时间轴序)。>=0 = 该层属于"帧图层"(帧组):
    // 帧组=frame相同的层集合, 同页面图层机制(可折叠/展开/整帧操作/整组拖动)。
    // isAnimationFrame ⇔ frame>=0 两侧同步维护(帧级属性 delay/interp/frameMetadata
    // 组内同值冗余, 读=组首层, 写=同步整组)。-1 = 无帧归属(动画模式的公共背景层)。
    // 持久化=stack.xml fcc_anim_idx(帧号)。帧组在栈内保持连续段, 段序=帧号序。
    int frame = -1;
    // 导入图层标记 — "打开为图层..."导入的文件图层(图片/fcc/动画帧),
    // "合并图层"(mergeSelectedLayers)豁免: 用户导入的图层结构必须原样保留,
    // 即使被选中也不参与同类合并。手动"向下合并"(RPC路径)不受影响。
    bool isImported = false;
    // (#2944/#14960) 页面归宿: 0-based 页号。多页工程(PDF编辑等)每层归属一页;
    // >=0 时持久化为 stack.xml fcc_page, 写回按此分发到对应页。
    // >= 源文档页数 = 「插入的新页」(写回时在 PDF 中新建该页)。
    // -1 = 无页归属(普通单图文档)。名称前缀 "P{n+1} " 与此同步维护。
    int page = -1;
    // (#2947文本图层) 文本层: items=可编辑文本框集合(坐标系归一化[0,1] y↓,
    // 序列化 fcc_textboxes 与插件 pdf_text_format 逐字节兼容); pixels=烘焙
    // 渲染缓存(bakeTextItem CPU 合成含阴影/加边特效, 编辑后重排+重烘焙)。
    // 不参与像素合成路径外的蒙版/调色语义; PDF 编辑模式文字归宿=本类层(需求⑧)。
    bool isTextLayer = false;
    std::vector<fccedit::TextItem> textItems;
    // (#2944图像层) PDF 页内 IMAGE 对象独立像素层: 像素=原生位图尺寸(不画布化),
    // 摆放走 offsetX/Y + scaleX/Y + rotation; 自有标记序列化(stack.xml fcc_img*)
    // 供插件写回配对(基线 hash/基线摆放/原页矩阵)与重建判定(像素编辑标记)。
    bool pdfImage = false;
    bool pdfImgEdited = false;    // 像素被改(markChangeRect 钩子置位) → 写回重建
    std::string pdfImgHash;       // 基线 hash hex(像素⊕矩阵量化, 提取时记录)
    double pdfImgBaseOffX = 0, pdfImgBaseOffY = 0;      // 基线摆放(画布 px)
    double pdfImgBaseScaleX = 1, pdfImgBaseScaleY = 1;  // 基线缩放(显示/原生)
    double pdfImgBaseRot = 0;                           // (#2951) 基线旋转(提取值)
    std::string pdfImgMat;        // "a,b,c,d,e,f" 原页矩阵(PDF pt 空间)

    // (#2951 同源架构) PDF 对象层"未编辑跳过渲染"基线(瞬态, 不序列化):
    // 工程载入态 = 完整整页 PDFium 背景同源态(与看图 decode 一致); 未偏离
    // 基线的矢量/图像层跳过显示/合成渲染(剥离重建再渲染=与看图 viewdiff),
    // 编辑过(内容/摆放基线偏离)才叠加。判定同 textItemUnedited 思路。
    bool pdfObjLayer = false;             // 载入自工程的 PDF 对象层(矢量/图像)
    uint64_t pdfCurveBaseSig = 0;         // 矢量层载入基线内容签名(layerVectorSignature)
    // (#2952 D3/R4) 对象层锚点(序列化 fcc_objidx, 插件提取侧同源): 该层覆盖的
    // 页内顶层对象序 — 可见性/删除/编辑 → 背景删除集(真图层语义)。
    std::vector<int> pdfObjIdx;
    // (#2968) 合并curve层分段表 fcc_objsegs("objIdx:曲线数|...")原样透传(插件写回段
    // 配对用; 不解析不判定, 丢属性→插件写回降级整层重建损失z完美)
    std::string pdfObjSegs;
    // (#15106/#15112 stratum) PDF 对象层的分层渲染像素(派生, 不序列化):
    // = 该层未偏离基线对象集的插件 #bs 渲染(画布尺寸 RGBA 透明底)。显示/合成
    // 未偏离时直铺本像素(与整页渲染逐像素一致), 偏离对象由数据渲染路径叠加。
    // 生命周期同 pixels 派生资源: 切页释放(layerReleaseDisplayResources),
    // 保存不写(fcp 跳过), 重载/切回由 stratum 管线重新请求。
    std::vector<uint8_t> stratumRgba;
    uint32_t stratumTex = 0;        // stratum GPU 纹理(0=未上传, stratumTexDirty 驱动)
    bool stratumTexDirty = false;
    // (#15112修) stratumRgba 实际承载的 keep 集 sig(收割时置, 释放清0)。
    // 显示/烘焙谓词据它与当前 keep sig 比对: 一致=新鲜(未编辑项由分层像素
    // 承载); 不一致(在途/已释放/失败/编辑偏离)=数据路径兜底(文本=全量烘焙,
    // 图像/矢量=数据渲染) — 消灭"申请过(applied)但像素不在位"的显示空洞。
    uint64_t stratumContentSig = 0;
    // (#2983-R6) 子集容差闪烁根治: stratumKeepLoaded=已载像素实际承载的对象集;
    // keep 收缩(文本编辑偏离)且当前 keep ⊆ 已载集时, 旧 stratum 继续承载未编辑
    // 项(像素与整页渲染逐位一致), 已编辑项旧墨从 pristine 快照挖洞重建(新文本由
    // 烘焙叠加) — 消灭"整层翻回全量宿主烘焙→收割翻回 PDFium 渲染"的全文本闪烁。
    std::vector<uint8_t> stratumPristine;   // 首次挖洞前的原样像素快照(收割/释放清)
    std::vector<int> stratumKeepLoaded;     // 收割时随请求 keep 记录
    uint64_t stratumHoledSig = 0;           // 已按该 keep sig 挖洞重建(0=未挖)
    // (#2983-R11) stratum 像素实际尺寸(渲染档): 0=画布档(默认); @M 档=视图缩放
    // 放大时的矢量重光栅化尺寸(长边=M, 宽按页比例)。纹理按此尺寸创建, 渲染
    // MVP 仍按画布几何(UV 0-1 全图) — 编辑模式无极放大保持清晰(风主#15260)。
    int stratumW = 0;
    int stratumH = 0;
    // (#2952 R4) 文本编辑会话标志已删除(textFullBake): 会话谓词改为按页删除集
    // EditorContext::pageBgRmApplied(背景=原文−被编辑项, 烘焙=被编辑/新建项)

    // (#2944) 惰性页背景层标记(瞬态, 不序列化): 全页工程非入口页的 "PDF 背景"
    // 层由显示时异步渲染创建; 切走清 pixels(fcp 保存路径对空像素层自动跳过,
    // 重存后 .fcc 不含派生背景 → 重载再惰性重建)
    bool pageBgStratum = false;
    // (#2955) 惰性像素源(瞬态, 不序列化): 源工程 ZIP 内条目名。非空且 pixels 空
    // = 图层数据未载入(多页工程非显示页): 展开页面时 lazyLoadPagePixels 按需解压,
    // 保存时 fillFcpLayerInfo 透传原始条目字节(不重编码不丢数据)。载入后清空。
    std::string lazySrc;
    // (#3038) 图层加密(瞬态标记, 随载入/保存联动): cryptoLocked=像素条目FCE
    // 加密且密钥槽未解锁(pixels空, lazySrc=密文条目名, 保存经透传保数据不重编);
    // encSlot=fcc_enc槽id(0=未加密; 解锁成功后保留=保存仍按该槽再加密)。
    bool cryptoLocked = false;
    int encSlot = 0;
    // 动画帧图层独立元数据条目(文本/二进制/音频)
    // 播放到该帧时: audio条目播放、text条目显示为歌词(直到下一帧文本代替)
    std::vector<fcp::FcpMetadataItem> frameMetadata;

    bool hasFrameAudio() const {
        for (auto& m : frameMetadata) if (m.isAudio()) return true;
        return false;
    }

    // ── (#3052) 图层继承(S1-继承核心) ──
    // inheritId: 被继承图层(上游)的 histId, 0=不继承。物化语义=本层持有上游
    // 内容副本; editorInheritSync 每帧对账: 上游变且自身未变→跟随拷贝; 自身变
    // →保留(修改后记录差异); 双方相等→恢复跟随。摆放/外观组同语义独立对账。
    uint32_t inheritId = 0;
    // 同步快照对(差异检测基线, 参考undo/redo差异思想), 0=未初始化:
    // 载入/新建/物化只初始化不拷贝(数据已在层里)。自身变→保留快照不动
    // (差异持续记录); 失联→清inheritId+快照对置0(数据保留=已塌实化)。
    uint64_t inheritSrcSig = 0;       // 上游内容签名
    uint64_t inheritOwnSig = 0;       // 自身内容签名
    // 摆放快照: [offsetX,offsetY,fccOffX,fccOffY,rotation,scaleX,scaleY]
    float inheritSrcXf[7] = {};
    float inheritOwnXf[7] = {};
    // 外观位打包: (visible?1:0)<<16 | (int)(opacity*255)
    uint32_t inheritSrcLook = 0;
    uint32_t inheritOwnLook = 0;

    // curve图层自有锚点(0-1归一化坐标), 不依赖overlay系统
    // (#14519风主令) pressure=控制点压力(0~1): 压感笔笔压/喷枪叠加单元强度,
    // 调制笔迹渲染dab强度(见editor_vector.cpp pressure分桶); 鼠标/触摸=满压1
    struct CurvePt{float x,y;float pressure=1.f;};    // 每个子vector = 一条独立贝塞尔曲线的锚点
    // 同一图层可包含多条曲线, mask为所有曲线的并集
    std::vector<std::vector<CurvePt>> curveAnchors;
    // 每条曲线是否为矩形线框(与curveAnchors一一对应), mask生成时4角直线多边形
    std::vector<bool> curveIsRect;
    // 每条曲线是否为反相线框(与curveAnchors一一对应): 反相=删除mask区域(挖孔)
    // 同一图层内正相/反相曲线可嵌套: 正相OR取并集, 反相做差集挖孔
    std::vector<bool> curveInverted;
    // ── (#2820/#13997) 矢量图模式 ──
    // 每个线框的绘制样式(与curveAnchors一一对应); 图层内曲线顺序=遮盖顺序(后者在上)
    // (#2830) 边线参数结构同画笔参数: 边线渲染完全由画笔模式决定(paintDabs沿曲线打点)
    struct VectorStyle {
        float size = 20.f;                    // 大小(画布像素直径, 0~100)
        float hardness = 0.8f;                // 硬度 0~1
        float opacity = 1.f;                  // 透明度 0~1
        uint8_t color[4] = {255,255,255,255}; // 颜色(支持alpha)
        int shape = 0;                        // 笔刷形状(BrushShape)
        // (#2830) 绑定线框: 该曲线边线绑定当前画笔(会话期标记, 不持久化;
        // 绑定期画笔参数变化实时同步到此, 取消绑定时保留参数)
        bool brushBound = false;
        bool gradFill = false;                // 渐变填充启用(闭合曲线渐变填充)
        uint8_t gc1[4] = {255,255,255,255};   // 渐变起始色(支持alpha)
        uint8_t gc2[4] = {0,0,0,255};         // 渐变终止色(支持alpha)
        float gx1 = 0.f, gy1 = 0.f;           // 渐变控制点1(画布归一化坐标)
        float gx2 = 1.f, gy2 = 1.f;           // 渐变控制点2(画布归一化坐标)
        int gradMode = 0;                     // 渐变模式(#2858): 0=线性 1=径向 2=角度(与ctx.gradient.type一致)
        // (#14524) 压感调制已改为硬度线性插值(渲染端统一, 见bucketEdgeDabs/
        // paintEdgeDabs): prSz/prOp字段**废弃保留**仅为旧档序列化兼容, 渲染不读
        bool prSz = true, prOp = false;

        // ── (#3039 #3037 #15372) SVG 语义旁路: SVG 导入原值透传进编辑层,
        // .fcc 持久化 = FcpVectorStyle A4 段(12-25) + D token(源元素原文,
        // 与看图链 svgCacheViewerLayers 同格式); fcc 自绘曲线 svg=0(旁路无效)。
        // 渲染近似(主模型口径不变), 导出重生成通道无损还原; 锚点编辑置脏
        // (svgBypassDirty 清 srcXml, X13)。字段与 fcp::FcpVectorStyle 逐一对应。 ──
        int   svg = 0;                    // 1=SVG来源(旁路字段有效)
        int   sibling = 0;                // 与前一条同源(shape填充+描边拆分, srcXml在首条)
        int   fillRule = 0;               // 0=nonzero 1=evenodd
        int   cap = 0;                    // stroke-linecap: 0=butt 1=round 2=square
        int   join = 0;                   // stroke-linejoin: 0=miter 1=round 2=bevel
        float miter = 4.f;                // stroke-miterlimit
        int   paintOrder = 0;             // nanosvg 3×2bit编码(0=fill,1=markers,2=stroke)
        int   spread = 0;                 // gradient spreadMethod: 0=pad 1=reflect 2=repeat
        float fx = -1e30f, fy = -1e30f;   // 径向焦点(画布归一化; 哨兵=无=圆心)
        static const int kMaxStops = 16;  // 同 fcp::FcpVectorStyle::kMaxStops
        int   nstops = 0;                 // 填充渐变stop数(首尾=gc1/gc2)
        float stopPos[kMaxStops] = {};
        uint8_t stopCol[4 * kMaxStops] = {};
        int   snstops = 0;                // 描边渐变stop数(0=描边非渐变)
        float sstopPos[kMaxStops] = {};
        uint8_t sstopCol[4 * kMaxStops] = {};
        float sgx[4] = {0.f,0.f,1.f,1.f}; // 描边渐变端点(归一化 x0,y0,x1,y1)
        int   smode = 0;                  // 描边渐变模式: 0=线性 1=径向
        int   dashCount = 0;              // stroke-dasharray段数(0=实线, ≤8)
        float dashOff = 0.f;              // stroke-dashoffset(非负, 负值已周期归一)
        float dash[8] = {};
        std::string srcXml;               // D token源元素原文(空=无/已置脏)
        float glowSigma = 0.f;            // (#3182④) feGaussianBlur辉光σ(画布px; 会话期标记不序列化, 重载重解析)
        float furScale = 0.f;             // (#3182①) 毛绒位移振幅(画布px; 重载重解析)
        float furFreq = 0.f;              // (#3182①) 毛绒噪声频率(周期/px)
        int   furOct = 2;                 // (#3196) feTurbulence numOctaves(频谱层数)
        int   furSeed = 0;                // (#3199) feTurbulence seed(SVG缺省0; 段31)
        // (#3359) 动画帧CPU物化仿射(画布px域; 运行期字段不序列化): furOverPass
        // 噪声锚定用——毛绒噪声场须锚定形状局部空间(同GPU路径furPixelPass的
        // ovr.xform逆映射), 否则CPU兜底帧毛绒随形状移动采样静态噪声场=
        // GPU/CPU帧交替闪烁根因(风主#16279 s6.svg晃动闪烁)。
        float animXf[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};
        bool  animXfSet = false;
        // (#3363) display:none 显隐(JS激活): dispNone=隐藏初态(getViewerVecCache
        // 从J token e快照display属性沿parentOf级联推导), animDispOn=display 合成
        // 轨当前值(svgAnimApplyToVectorData 每帧按 ovr.displaySet 置位)。渲染跳过
        // dispNone&&!animDispOn 曲线 — JS 插件异步加载前隐藏元素不闪现。
        bool dispNone = false;
        bool animDispOn = false;
        // (#3363) line 几何(JS setAttribute x1/y1/x2/y2): lineL=局部端点(用户域,
        // srcXml data-fcc-line 属性), lineMat=均匀近似烘焙矩阵(s+平移; 锚点画布
        // 域/局部域两点解算, 含viewBox缩放; 旋转线退化为近似)。svgJsDrive 据此
        // 重建 geoKeys 锚点表(画布px), 复用 #3158 evalTrackGeo 锚点替换通道。
        bool  isLine = false;
        float lineL[4] = {0.f, 0.f, 0.f, 0.f};            // x1,y1,x2,y2 (局部域)
        float lineMat[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f}; // 局部→画布(均匀s+平移)
        // (#3199) feDropShadow组投影(段30; 祖先容器filter解析; shadowSigma>0=有)
        float shadowSigma = 0.f;          // stdDeviation(画布px; 0=无投影)
        float shadowDx = 0.f, shadowDy = 0.f;   // 阴影偏移(画布px)
        uint8_t shadowCol[4] = {0,0,0,0};       // flood-color×flood-opacity(straight RGBA)
        int   shadowGroup = 0;            // 投影组实例id(0=非成员; 同id曲线集合=组员文档序连续)
    };
    std::vector<VectorStyle> curveStyles;     // 与curveAnchors一一对应
    // (#3039 X13) SVG旁路置脏: 该曲线锚点被编辑 → D token原文失效(清空),
    // .fcc 不再持久化过期原文(重载后原文与锚点不符), 导出重生成走 CR→C;
    // 未编辑曲线保留原文(旁路逐字节还原通道的载体)。幂等(已空无操作)。
    void svgBypassDirty(int ci) {
        if (ci >= 0 && ci < (int)curveStyles.size()) {
            auto& st = curveStyles[ci];
            if (st.svg && !st.srcXml.empty()) st.srcXml.clear();
        }
    }
    // 每条曲线是否非闭合(与curveAnchors一一对应, Alt画线): 只描边不填充,
    // 且不参与限制范围(不进eraseMask) — 风主令#13998
    std::vector<char> curveOpen;
    bool isVectorLayer = false;               // 矢量图标记: 线框以GPU矢量渲染参与显示合成
    // (#2878) 矢量笔迹进行中(增量dab直画vectorTex): 显示/合成链直通现有RT
    // 不按签名重渲(锚点未填, 重渲=清空=笔迹不显示); 收尾editorFinishVectorStroke
    // 填锚点+清标志→签名变化→ensure幂等全量重渲(与增量数学恒等=零跳变)。
    // 与像素模式同架构: RT+增量dab直画显示, 唯一区别=收尾转矢量曲线(锚点)
    bool vectorStrokeLive = false;
    // GPU矢量内容渲染缓存(画布尺寸RGBA8): 签名变化即重建, 编辑器/看图共用
    uint32_t vectorTexHandle = 0;             // render::TexHandle
    int vectorTexW = 0, vectorTexH = 0;
    uint64_t vectorSig = 0;                   // 已渲染内容签名(0=未渲染)
    // (#2846) 显示超采样矢量RT(独立缓存, 保存口径vectorTex*不受影响):
    // 放大到位按显示texel比ss重建 → 矢量分辨率无关清晰
    uint32_t vectorDispTexHandle = 0;         // render::TexHandle
    int vectorDispTexW = 0, vectorDispTexH = 0;
    uint64_t vectorDispSig = 0;               // 内容签名⊕ss(0=未渲染)
    // (#2921) 隐式像素蒙版生成签名: maskTexHandle按矢量渲alpha重建时记录的
    // layerVectorSignature值; 每帧对账不等→置脏走rebuildCurveMasksFromAnchors
    uint64_t maskVecSig = 0;

    Layer() = default;
    Layer(const std::string& n, int width, int height);
    ~Layer();

    uint8_t* rowPtr(int y) { return y>=0&&y<h ? pixels.data()+(size_t)y*w*4 : nullptr; }
    const uint8_t* rowPtr(int y) const { return y>=0&&y<h ? pixels.data()+(size_t)y*w*4 : nullptr; }

    // 初始化/重置eraseMask
    void initEraseMask() { if(w>0&&h>0) eraseMask.assign((size_t)w*h, 0); }
    bool hasEraseMask() const { return !eraseMask.empty(); }

    // 标记脏矩形: 扩展当前脏矩形以包含给定区域
    void markDirtyRect(int x0, int y0, int x1, int y1) {
        x0 = std::max(0, std::min(x0, w-1));
        y0 = std::max(0, std::min(y0, h-1));
        x1 = std::max(0, std::min(x1, w-1));
        y1 = std::max(0, std::min(y1, h-1));
        if (x0 > x1 || y0 > y1) return;
        if (!dirtyRectValid) {
            dirtyMinX = x0; dirtyMinY = y0; dirtyMaxX = x1; dirtyMaxY = y1;
            dirtyRectValid = true;
        } else {
            dirtyMinX = std::min(dirtyMinX, x0);
            dirtyMinY = std::min(dirtyMinY, y0);
            dirtyMaxX = std::max(dirtyMaxX, x1);
            dirtyMaxY = std::max(dirtyMaxY, y1);
        }
    }
    void invalidateDirtyRect() { dirtyRectValid = false; }
    // 标记mask脏矩形: 扩展当前mask脏矩形以包含给定区域
    void markMaskDirtyRect(int x0, int y0, int x1, int y1) {
        x0 = std::max(0, std::min(x0, w-1));
        y0 = std::max(0, std::min(y0, h-1));
        x1 = std::max(0, std::min(x1, w-1));
        y1 = std::max(0, std::min(y1, h-1));
        if (x0 > x1 || y0 > y1) return;
        if (!maskDirtyRectValid) {
            maskDirtyMinX = x0; maskDirtyMinY = y0; maskDirtyMaxX = x1; maskDirtyMaxY = y1;
            maskDirtyRectValid = true;
        } else {
            maskDirtyMinX = std::min(maskDirtyMinX, x0);
            maskDirtyMinY = std::min(maskDirtyMinY, y0);
            maskDirtyMaxX = std::max(maskDirtyMaxX, x1);
            maskDirtyMaxY = std::max(maskDirtyMaxY, y1);
        }
    }
    void invalidateMaskDirtyRect() { maskDirtyRectValid = false; }

    // 标记变化区域(undo增量用): 扩展changeRect以包含给定区域(与画布同坐标系,自动clamp)
    void markChangeRect(int x0, int y0, int x1, int y1) {
        x0 = std::max(0, std::min(x0, w-1));
        y0 = std::max(0, std::min(y0, h-1));
        x1 = std::max(0, std::min(x1, w-1));
        y1 = std::max(0, std::min(y1, h-1));
        if (x0 > x1 || y0 > y1) return;
        // (#2944图像层) 像素被改(所有直接修改pixels的代码都经此) → 写回重建标记
        if (pdfImage) pdfImgEdited = true;
        if (!changeRectValid) {
            changeMinX = x0; changeMinY = y0; changeMaxX = x1; changeMaxY = y1;
            changeRectValid = true;
        } else {
            changeMinX = std::min(changeMinX, x0);
            changeMinY = std::min(changeMinY, y0);
            changeMaxX = std::max(changeMaxX, x1);
            changeMaxY = std::max(changeMaxY, y1);
        }
    }
    // 全层内容变化: 历史矩形取全图 + 强制下次纹理全量上传
    // (上传脏矩形若残留旧区域会跳过全量上传 → CPU编辑结果不上屏)
    void markFullChange() {
        if (w>0&&h>0) {
            markChangeRect(0, 0, w-1, h-1);
            invalidateDirtyRect();
            invalidateMaskDirtyRect();
        }
    }
    void resetChangeRect() { changeRectValid = false; }

    void uploadTexture();
    void uploadMaskTexture();
    void releaseTexture();
    std::unique_ptr<Layer> clone() const;
    // 分配新的histId并重置changeRect (restore/导入后的新身份)
    void assignNewHistId();
};

// Layer↔Snapshot::LayerSnap 镜像字段清单(单源; 新增随快照字段须挂此)
#define EDITOR_LAYER_MIRROR_FIELDS(F) \
    F(name) F(w) F(h) F(histId) F(inheritId) \
    F(visible) F(opacity) F(blendMode) \
    F(offsetX) F(offsetY) F(fccOffX) F(fccOffY) \
    F(rotation) F(scaleX) F(scaleY) \
    F(isMaskLayer) F(isCurveLayer) F(isTextMask) \
    F(locked) F(isImported) F(page) \
    F(isTextLayer) F(textItems) F(adjust) \
    F(isAnimationFrame) F(frameDelay) F(frameInterp) \
    F(frameRepeat) F(frameAdditive) F(frame) \
    F(frameMetadata) \
    F(curveIsRect) F(curveInverted) F(isVectorLayer) \
    F(curveStyles) F(curveOpen) \
    F(pdfImage) F(pdfImgEdited) \
    F(pdfImgBaseOffX) F(pdfImgBaseOffY) \
    F(pdfImgBaseScaleX) F(pdfImgBaseScaleY) \
    F(pdfImgBaseRot) \
    F(pdfObjLayer) F(pdfCurveBaseSig) \
    F(pdfObjIdx) F(pdfObjSegs) \
    F(pageBgStratum) F(lazySrc)

// ============================================================================
// 公共alpha混合 — 所有工具共用
// channelMask: 通道过滤位掩码 (bit0=R bit1=G bit2=B bit3=A)
// 仅勾A: 颜色亮度转A绘制值, RGB保持原值
// A不勾: 笔画强制不透明(写所有通道, dst.a=255)
// ============================================================================
inline void restoreChannels(uint8_t* dst, const uint8_t* orig, int channelMask) {
    if (channelMask & 1) {} else dst[0] = orig[0];
    if (channelMask & 2) {} else dst[1] = orig[1];
    if (channelMask & 4) {} else dst[2] = orig[2];
    if (channelMask & 8) {} else dst[3] = 255; // A不勾: 强制不透明
}
inline void blendOver(uint8_t* dst, const uint8_t* src, float strength, int channelMask = 0xF) {
    float a = (src[3] / 255.f) * strength;
    if (a <= 0.f) return;
    bool forceOpaque = ((channelMask & 0x8) == 0); // A不勾: 强制不透明
    if (forceOpaque) a = 1.f;
    // 仅勾A通道: 颜色亮度(luminance)转换为A通道绘制值, RGB不动
    else if (channelMask == 0x8)
        a *= (0.299f * src[0] + 0.587f * src[1] + 0.114f * src[2]) / 255.f;
    uint8_t orig[4] = {dst[0], dst[1], dst[2], dst[3]}; // 通道过滤: 备份混合前原值
    float invA = 1.f - a;
    float dstA = dst[3] / 255.f;
    float outA = a + dstA * invA;
    if (outA < 1e-6f) { dst[0]=dst[1]=dst[2]=dst[3]=0; restoreChannels(dst, orig, channelMask); return; }
    float invOutA = 1.f / outA;
    for (int c = 0; c < 3; c++)
        dst[c] = (uint8_t)std::clamp((src[c]*a + dst[c]*dstA*invA) * invOutA, 0.f, 255.f);
    dst[3] = (uint8_t)std::clamp(outA * 255.f, 0.f, 255.f);
    restoreChannels(dst, orig, channelMask); // 未勾选RGB通道保持原值; A不勾时强制255
}

// ============================================================================
// 画布坐标 → 图层本地坐标 (与compositeLayers/GPU MVP变换数学一致)
// 变换图层(导入/移动过)直接绘制时必须做此转换; 画布对齐图层(offset=0恒等变换)时=直接平移
// (#3046) 位置一律取有效偏移 effOff* = offsetX+fccOffX(摆放+合成空间offset)
inline void canvasToLayerLocal(const Layer* l, float cx, float cy, float& lx, float& ly) {
    float lcx = l->w * 0.5f, lcy = l->h * 0.5f;
    float dx = cx - l->effOffX() - lcx, dy = cy - l->effOffY() - lcy;
    float sx = l->scaleX, sy = l->scaleY;
    if (std::abs(sx) < 0.001f) sx = sx < 0.f ? -0.001f : 0.001f;
    if (std::abs(sy) < 0.001f) sy = sy < 0.f ? -0.001f : 0.001f;
    if (std::abs(l->rotation) > 0.01f || sx != 1.f || sy != 1.f) {
        float rotRad = l->rotation * 3.14159265358979f / 180.f;
        float cosR = std::cos(rotRad), sinR = std::sin(rotRad);
        float rx2 = dx * cosR + dy * sinR;
        float ry2 = -dx * sinR + dy * cosR;
        lx = rx2 / sx + lcx;
        ly = ry2 / sy + lcy;
    } else {
        lx = dx + lcx;
        ly = dy + lcy;
    }
}

// 图层本地坐标 → 画布坐标 (canvasToLayerLocal的逆变换)
inline void layerLocalToCanvas(const Layer* l, float lx, float ly, float& cx, float& cy) {
    float lcx = l->w * 0.5f, lcy = l->h * 0.5f;
    float sx = l->scaleX, sy = l->scaleY;
    if (std::abs(sx) < 0.001f) sx = sx < 0.f ? -0.001f : 0.001f;
    if (std::abs(sy) < 0.001f) sy = sy < 0.f ? -0.001f : 0.001f;
    float ux = (lx - lcx) * sx, uy = (ly - lcy) * sy;
    if (std::abs(l->rotation) > 0.01f || sx != 1.f || sy != 1.f) {
        float rotRad = l->rotation * 3.14159265358979f / 180.f;
        float cosR = std::cos(rotRad), sinR = std::sin(rotRad);
        cx = ux * cosR - uy * sinR + l->effOffX() + lcx;
        cy = ux * sinR + uy * cosR + l->effOffY() + lcy;
    } else {
        cx = ux + l->effOffX() + lcx;
        cy = uy + l->effOffY() + lcy;
    }
}

// ============================================================================
// 编辑器上下文
// ============================================================================
struct EditorContext {
    bool active = false;
    int canvasW = 0, canvasH = 0;
    std::vector<std::unique_ptr<Layer>> layers;
    int activeLayerIdx = 0;
    // (#2678风主令·进入即时) 底图待补齐全量分辨率: 进入编辑器把已解码的显示档纹理
    // GPU拉伸进画布尺寸的**自有 RT+SRV 纹理**(即时可看、可画)，全量档后台解码 +
    // 有界分块上传补齐进同一纹理；"编辑保存不允许改变分辨率"由保存路径等待补齐保证。
    bool baseFullPending = false;
    // 底图仅有GPU纹理、无CPU像素(补齐在飞期)：CPU工具/回读须先等补齐
    // (#3003风主令 msg#15259) 矢量/线框底图(SVG进入=锚点曲线，无像素语义)天然
    // 就绪: 不参与全量补齐等待，否则保存前 waitForEditorFullBase 空转16s
    bool basePixelsMissing() const {
        if (layers.empty() || !layers[0]) return false;
        if (layers[0]->isCurveLayer || layers[0]->isVectorLayer) return false;
        return layers[0]->pixels.empty();
    }
    // 图层多选 (参考Windows文件浏览器: Ctrl=切换, Shift=范围)
    std::set<int> multiSelectIndices;
    // 获取所有选中图层索引 (多选时返回multiSelectIndices, 单选时返回{activeLayerIdx})
    std::vector<int> getSelectedIndices() const;
    // 结构变更辅助: layers移除removedIdx层后修正多选索引(移除该索引, 上方下移)
    void fixupSelectionAfterRemoval(int removedIdx);
    // (#2745) 结构变更辅助: 在insertIdx处插入count层后, 该索引及其上方的多选索引整体上移count
    void fixupSelectionAfterInsert(int insertIdx, int count);
    // (#2745) 结构变更辅助: 图层重排(from→to)后按旧→新映射重映射多选索引与activeLayerIdx
    void fixupSelectionAfterMove(int from, int to);
    // (#2745) 选中状态自愈: 剔除越界索引; 集合非空且activeLayerIdx不在集合内→以集合为准;
    // 集合为空且activeLayerIdx越界→clamp到合法范围。返回true=发生过修正。
    // 图层面板每帧渲染前/历史快照前/每次结构变更后调用, 保证"UI所见==实际选中"。
    bool sanitizeSelection();
    // (#2745) 文档级图层重建(打开图片/新工程/退出编辑): 图层容器与选中状态一起重置,
    // 杜绝上一文档的多选索引在新文档中命中同号图层("复制之前选过的图层")
    void clearLayersForDocument();
    // 检查图层是否选中
    bool isLayerSelected(int idx) const;
    // 选中图层中是否有锁定的
    bool anySelectedLocked() const;

    // 绘制目标集: 选中且未锁定的像素图层(栈序自底向上), 不自动新建图层 (需求#2734-4/5)
    // (#2756) visible 只是叠加显示语义, 不再是可编辑性门槛(隐藏层一样可编辑)
    std::vector<Layer*> collectPaintTargets();
    // 画笔/橡皮目标集 (#2750/#2756): 无选中未锁定像素图层时回退到蒙版图层(含隐藏)
    // (蒙版层内容=完整RGBA像素, 像编辑像素层一样直接涂改); 调色/滤镜/美颜UI不走此路径
    std::vector<Layer*> collectBrushTargets();
    // 只读目标集: 选中的所有像素图层(含锁定/隐藏, 复制不改像素) (需求#2734-9)
    std::vector<Layer*> collectSelectedPixelLayers();
    // 范围蒙版(#2740 GPU化): 并集RT由editor_paint.cpp buildRangeMaskRT生成
    // (maskUnionPass MAX累积, 变换感知), CPU逐像素union版已删除

    // 视图变换
    float viewScale = 1.f, viewOffsetX = 0, viewOffsetY = 0, viewRotation = 0;

    // ---- (#2957) 画布旋转/翻转标记(文档级, 所有页统一) ----
    // 渲染/导出时应用: 显示管线 quad MVP 旋转+镜像(GPU侧变换), 数据本身
    // 像素/矢量锚点不旋转不翻转; 保存 .fcc 写 stack.xml <image> 根属性
    // (fcc_canvas_rot/fcc_canvas_flip_h/fcc_canvas_flip_v); 保存为不支持
    // 标记的格式(PNG/JPEG等)时烘焙进像素。加载 .fcc 时从标记恢复。
    // 用户操作语义(基于当前显示画面, 共轭化简回标准形):
    //   rotateCW: rot=(rot+90)%360
    //   flipH/V:  rot=(360-rot)%360 且对应 flip 位取反
    int canvasRot = 0;         // 0/90/180/270 顺时针
    bool canvasFlipH = false;  // 画布内容水平镜像(绕画布中心)
    bool canvasFlipV = false;  // 画布内容垂直镜像(绕画布中心)
    bool canvasOrientIsDefault() const {
        return canvasRot == 0 && !canvasFlipH && !canvasFlipV;
    }
    // 编辑器显示链合成几何: D = T·R(viewerRot+canvasRot)·S·F(flip)。
    // 唯一口径: 坐标三函数(screenToCanvas等)与渲染(renderEditorLayers各MVP)
    // 都经此变换 — 画布quad与交互命中恒一致。
    float edViewRotDeg() const { return viewRotation + (float)canvasRot; }
    bool edViewFlipH() const { return canvasFlipH; }
    bool edViewFlipV() const { return canvasFlipV; }
    // 90°/270°旋转时画布显示宽高互换(getCanvasScreenRect/显示几何口径)
    bool edViewRotated90() const {
        int r = ((canvasRot % 360) + 360) % 360;
        return r == 90 || r == 270;
    }

    // 工具与模式
    Tool currentTool = Tool::Brush;
    InputMode inputMode = InputMode::MouseTouch;
    Selection selection;

    // 参数 (画笔/橡皮分离)
    // (#14524风主令) 压感调制=大小与透明度同时控制, 比例由硬度线性插值:
    // 硬度0=最软毛笔(只控大小, 半径×pow(p,0.75)); 硬度1=金刚石笔(只控透明
    // 度, 不透明度×p); 中间值两者线性分配(半径×pow(p,0.75(1-h))+不透明度
    // ×pow(p,h))。无压感笔(鼠标/触摸)=满压1.0不受影响。喷枪(shape==2)完全
    // 不受压感控制(叠加纯由时间决定)。
    struct { float size=20.f, hardness=0.8f, opacity=1.f; uint8_t color[4]={255,128,0,255}; bool smooth=true;   // (#2862) 前景色默认橙
             BrushShape shape=BrushShape::Round;
             bool vectorMode=true;    // (#2830/#14072-7风主令) 矢量图默认勾选: 画笔生成矢量非闭合曲线并向下合并到矢量线框层
             bool bindFrame=false;    // (#2830) 绑定线框: 点击线框锚点绑定边线与画笔(不画不拖锚点)
    } brush;
    // (#2963) 全局光标选项(调色板上方勾选框, 不限工具):
    // crossCursor=全图十字参考线(单像素反色); pixelZoom=取色器同款5x5像素
    // 放大窗口(取色模式自动勾选)
    struct { bool crossCursor=false; bool pixelZoom=false; } cursor;
    struct { float size=20.f, hardness=0.8f, opacity=1.f; BrushShape shape=BrushShape::Round; } eraser;
    struct { uint8_t c1[4]={255,255,255,255}, c2[4]={255,255,255,255}; int type=0; } gradient;   // (#2862) 背景色(c2)默认白
    // (#2947) 文本图层参数: 调节当前输入焦点编辑控件(focusLayer/focusItem 指向
    // textItems 项); 无焦点时作为新建框默认参数。text=编辑中文本缓冲。
    struct { std::string text; float fontSize=32.f; std::string fontFamily;
             int italic=0, bold=0, weight=400;              // 字形/粗细
             // (#3011) 填充色字段已删除: 新建文本用前景色(brush.color)
             float shadowAngleDeg=0.f, shadowDistPx=0.f;    // 阴影(方向度/位移px)
             uint8_t shadowColor[4]={0,0,0,128};
              float outlineWidthPx=0.f;                      // 加边宽度(px, 0=无)
              uint8_t outlineColor[4]={0,0,0,255};
              // (#2983-R5) 排版默认参数(新建文本框继承; 面板可改)
              float letterSpacingPx=0.f;                    // 字距(px, 可负)
              float lineHeightMul=1.25f;                    // 行距倍数
              int wrapMode=0;                                // 0=自动换行 1=不换行
              int textAlign=0;                               // 0=左 1=中 2=右
              int focusLayer=-1, focusItem=-1;               // 焦点控件(-1=无)
    } textParams;
    // (#2947) 当前焦点文本编辑项(越界/失配返回nullptr; 面板与交互共用)
    fccedit::TextItem* focusTextItem() {
        if (textParams.focusLayer < 0 || textParams.focusLayer >= (int)layers.size()) return nullptr;
        Layer* l = layers[textParams.focusLayer].get();
        if (!l || !l->isTextLayer) return nullptr;
        if (textParams.focusItem < 0 || textParams.focusItem >= (int)l->textItems.size()) return nullptr;
        return &l->textItems[textParams.focusItem];
    }

    struct { float tolerance=32.f; bool contiguous=true; } fillParams;
    struct { float tolerance=32.f; bool contiguous=true; float feather=0.f; float precision=2.0f; } magicWand;
    // 线框(Curve)工具参数
    // (#2820/#14009-3) invertMode反相开关已删除(反相只通过右键菜单/快捷键切换);
    // Shift键功能=矢量渐变填充(editor_ui s_vecGrad); vecGradPending按钮流程已删除
    struct { bool rectMode=false;      // 矩形线框开关: 开启则绘制矩形线框
             float precision=2.0f;     // 曲线精度(自动计算默认值, 滑条已删除#14009-4)
    } curve;
    float selectionFeather = 0.f;

    // 颜色通道过滤: 绘制操作(画笔/橡皮/填充/渐变/文字)只影响勾选通道
    bool chR = true, chG = true, chB = true, chA = true; // 默认全勾选
    int channelMask() const { return (chR?1:0) | (chG?2:0) | (chB?4:0) | (chA?8:0); }

    // 调光调色/滤镜参数 (持久化)
    EditorAdjustData adjustData;

    // ---- fcp 动画模式 ----
    bool animMode = false;          // 动画模式: 图层面板开关, 保存时写 fcc_anim
    double animFps = 12.0;          // 动画帧率
    int animGlobalInterp = 0;       // 全局帧插值: 0=离散(原none) 1=线性 2=淡入 3=样条 4=等速
                                     // (#3067 F5) 同Layer.frameInterp枚举(UI序{离散,线性,样条,等速,淡入})
    // 压缩质量(0-100, 默认88): 有损格式(jpg/avif/webm/mp4/fcc图层)保存共用
    // (工具面板"文件保存路径"下方滑条驱动; 动画设置原"全局压缩质量"滑条已并入)
    float globalQuality = 88.f;     // 压缩质量(jpg/avif/webm/mp4/fcc图层)
    float frameQuality = 95.f;      // 动画帧序列压缩质量(anim.avif, 动画设置滑条)
    bool previewMode = false;       // 预览模式: 看图模式渲染fcp动画(保留编辑状态/面板)

    // ---- (#2974) 帧图层(动画帧组)管理 — 与页面图层机制同构 ----
    // 帧组=frame相同的图层集合(栈内连续段, 段序=帧号序)。图层面板帧组行可折叠/
    // 展开, 点击=递归全选+切当前帧; 眼睛/锁定/链接/拖动=整帧操作(同页面图层)。
    // animFrameCur=当前显示帧(编辑画面排他显示该帧组+公共背景层); 播放/导出按
    // 帧号时间轴序。帧级属性(delay/interp/metadata)挂组内每层(同值)。
    int animFrameCur = 0;           // 当前帧号(0-based; 无帧层工程=-1语义忽略)
    // (#15184风主令) 组级显示状态: 帧/页组(面板组行)自身的"可见标记" — 只决定
    // 编辑画布是否渲染该组(渲染过滤=组显示&&层visible)。组的点击/选中/独显/眼睛
    // 只改组级集合, 不再递归改写子层 visible(层visible=用户对单层的独立状态,
    // 不被组操作破坏)。组键空间: 动画模式=帧号, 页工程=页号(同 grpKeyOf 口径,
    // 两模式互斥, 切换时清空)。空集=全部组显示; 含组键=该组隐藏(组眼睛off/
    // 独显非当前组)。帧缩略图/动画合成/导出不受影响(按动画标记过滤)。
    std::set<int> groupHidden;
    // (#15235风主令) 组级显示状态变更唯一入口: 只改 groupHidden(绝不写子层
    // visible), 并失效编辑画布场景纹理与合成缓存 — 组显示是集合态, 图层内容
    // 签名变化才重画的机制检不出(旧版组眼睛"切换毫无效果"根因)。
    void setGroupShown(int key, bool shown);
    bool toggleGroupShown(int key);   // 返回切换后的显示态
    // 当前帧(#2974): 最上层选中图层的 frame → 活动层 frame → animFrameCur
    int currentEditFrame() const;
    // 帧组层集合(帧号frame的全部层索引, 栈序)
    std::vector<int> frameLayerIndices(int frame) const;
    // 总帧数(=不同 frame>=0 值个数, 帧号已连续化时=max+1)
    int animFrameCount() const;
    // (#3053 S2) 各帧时长(秒, 按帧号序): 帧组首层 frameDelay(>0), 缺省 1/animFps
    // — 帧模式播放时钟(tick 累计映射帧号)与动画设置面板时钟 slider 总时长共用
    std::vector<float> animFrameDurations() const;
    // 当前帧切换联动(组级独显#15184): 目标帧组显示、其他帧组隐藏 — 只改
    // groupHidden(组键=帧号), 不写子层 visible; 公共背景层(frame<0)恒显示
    void setDisplayFrameExclusive(int frame);
    // 帧号连续化: 按栈序(帧组段)重编 0..N-1(帧组内层继承同号); 插入/删除/移动
    // 图层后调用(同 renumberPages 帧版, 幂等)
    void renumberFrames();
    // 帧组整段移动(该帧全部层与紧邻上/下方异帧段交换); 返回false=已在边界
    bool moveFrame(int frame, bool up);
    // (#2974风主令#15172) Ctrl+新建图层(动画模式): 新建帧图层组 — addLayerOnNewPage
    // 的帧版(当前帧组上方插入新帧, renumber归一为cur+1, 独显切新帧; 结构改名语义)
    Layer* addLayerOnNewFrame(const std::string& name, int w=0, int h=0);
    // (#3178风主令) 无组工程开启动画模式自动分帧: 以普通图像层为分隔建帧组,
    // 每组新建空帧图层作父图层; 无普通图像层则全体一组(见 editor.cpp 实现)
    void buildFramesFromPixelLayers();

    // ---- 用户元数据条目(文本/二进制/音频) ----
    // 编辑时增删改, 保存fcp时写入metadata/manifest.json+data文件; 打开fcp时导入
    std::vector<fcp::FcpMetadataItem> metadataItems;
    bool metadataDirty = false;   // 元数据有未保存变更(退出编辑检测用)
    // ---- (#2778) 标准文件元数据(jpg EXIF/XMP/COM, png tEXt) ----
    // 打开jpg/png时读取条目进metadataItems(name前缀路由), 保存时写回文件;
    // sourceExif=原APP1 EXI段payload(就地编辑基准); fileMetaLoaded=读取成功
    // (未成功时保存不执行删除语义, 防误删文件原有元数据)
    std::vector<uint8_t> sourceExif;
    bool fileMetaLoaded = false;

    // ---- P7 版本兼容: FCP 只读保护 ----
    // 加载的 .fcc 文件格式版本(stack.xml fcc_version, 缺失=1, 0=非fcc来源)
    // 高于本版 kFcpFormatVersion → fcpReadOnly=true: 所有保存入口拒绝
    // (写功能禁用, docs/data-compatibility-refine.md §8「未知更高版本→只读打开」)
    int fcpFileVersion = 0;
    bool fcpReadOnly = false;
    // (#3038) 只读模式(security.bin bit0, 密码体系): true=禁止一切修改与保存;
    // 勾选/取消需主密码验证(fcp::crypto::unlockPassword slot0)。与版本只读独立。
    bool readOnlyMode = false;

    // ---- (#2944/#14960) 多页归宿(页面归属, fcc 主体通用能力) ----
    // 页归属文档(PDF 编辑工程等): pdfEditPage=进入编辑时的页(0-based, -1=普通文档);
    // pdfSourcePages=源文档页数(「插入新页」id 分配下界, 防与真实页号冲突)。
    // Layer.page=-1 的层在页归属文档中视为归属 pdfEditPage(载入时统一标注)。
    int pdfEditPage = -1;
    int pdfSourcePages = 0;
    // (#3002风主令) 看图逐页条目(source 含 "#pN")进编辑的入口页(0-based, -1=普通
    // 条目)。工程文件本身按物理路径载入, 此页号驱动载入完成后独显/归宿该页。
    int viewerEntryPage = -1;
    // (#15065/#15080) 待切换显示页: 页行点击无层页(PDF源未加载页)时发起惰性
    // 背景渲染请求后记录目标页; 渲染帧检测该页层出现(收割建层)即切换显示页。
    int pendingDisplayPage = -1;
    // (#2960/#15078) 待补选页: 页行点击时该页图层数据尚未增量提取(懒加载),
    // 收割并入后才递归全选该页全部图层。value=点击语义(true=range 连续区间:
    // 锚点→该页顶层, 同 Shift/Ctrl+Shift/长按链条; false=toggle/全选该页)。
    // pendingSelectExclusive=true → 单选该页(非Ctrl点击已先清空选中集)。
    std::map<int, bool> pendingSelectPages;
    bool pendingSelectExclusive = false;
    // 「插入的新页」锚点链: insertedId → 锚点页 id(新页在文档序中位于锚点页**之前**;
    // anchor=-1 = 追加到文档末尾)。锚点可以是另一个插入 id(链式)。持久化到工程
    // metadata 键 fcc_insert_pages("id:anchor,...") — 写回按此确定插入位置(#14960规则4)。
    std::map<int, int> insertedAnchors;
    bool pageMode() const { return pdfEditPage >= 0; }
    // (#15073) 页面结构生效: 页归属文档, 或普通文档已启用页面分层(存在 page>=0 层)。
    // 页面图层 UI/页组规则对两种形态统一; 区别仅 pdfSourcePages(普通=0 无真实页)。
    bool hasPageStructure() const;
    // (#15235) 组键唯一口径(面板 grpKeyOf ↔ 渲染 groupOnDisplay 共用):
    // 动画模式=帧归宿 frame, 否则页归宿(page>=0 → 页号; page<0 → pdfEditPage
    // 派生页)。返回 <0 = 无组归属(公共背景层/普通工程层)不参与分组。
    int groupKeyOf(const Layer& l) const;
    // 当前归宿/显示页(#14960): 最上层(最大下标)选中图层的 page → 活动层 page → pdfEditPage
    int currentEditPage() const;
    // (#15073/#15184) 显示页切换联动(组级独显): 目标页组显示、其他页组隐藏 —
    // 只改 groupHidden(组键=页号), 不写子层 visible(多页同显=用户点亮其他组
    // 眼睛移出 groupHidden, 保持到下一次显示页切换重新独显)
    void setDisplayPageExclusive(int page);
    // 「插入的新页」id 分配: max(pdfSourcePages, 现存最大 layer.page)+1 → 永不与真实页号重叠
    int allocInsertedPageId() const;
    // (#15007-3) 全局页重编号: 移动/新增/删除图层(及 undo/redo 恢复)后按图层
    // 栈序把页组连续化 — 插入页 id 从 pdfSourcePages 起连续重编, 全部图层 page
    // 与名字 P 前缀重映射, insertedAnchors 锚点链按栈序重建(幂等)。
    void renumberPages();
    // (#15080-2) 整页组块移动: 该页全部层(栈内连续段)与紧邻上/下方异页段整体
    // 交换(页组作为块), 活动层/多选索引随段平移, renumberPages 自动重编页id+命名。
    // 返回false=已在边界/相邻无其他页段(调用方toast)。
    bool movePage(int page, bool up);
    // (#2952 D3/R4) 全页 want 轻量对账(结构钩子统一入口, renumberPages 各路径
    // 尾部调用): 每页 editorTextBgSync(页级 want) — want==applied 立即返回(幂等
    // 零开销), 有变化页发起 #bgrm(收割时该页文本层自动 rebake 对齐)。
    void bgSyncAllPages();
    // (#15040/D6) 显示序号命名: 按栈序 ordinal 重写层名 P 前缀(内部 page id
    // 不动 — 写回/惰性背景/锚链引用稳定); 幂等零写。renumberPages 各路径调用。
    void renamePagesByOrdinal();

    // ---- (#2944) 惰性页背景(全页工程非入口页 bg 按需渲染) ----
    // fcc_edit_source 原始 PDF 路径(载入识别段捕获; 空=非 PDF 工程不启用)。
    // 显示页缺 "PDF 背景" 层 → 后台线程 makeEditProjectForPath(src+"#bg"+N) →
    // 插件渲染该页透明底 bg → PNG 路径产出 → 主线程收割解码建层(见 editor.cpp)。
    std::string pdfEditSource;
    int pageBgReqPage = -1;              // 在飞请求页号(-1=无)
    bool pageBgReqTextless = false;      // (#2951/#2952) 在飞请求为去文字版(#bgnt/
                                          // #bgrm): 该页已有背景层时收割须替换其像素
                                          // (旧逻辑"已建层即丢弃"=会话背景永不生效=重影)
    std::vector<int> pageBgReqRm;        // (#2952 R4) 在飞去文字请求的删除集(objIndex,
                                          // 升序去重; 空集+#bgnt 语义见 editorTextBgSync)
    std::thread pageBgThread;            // 后台渲染线程(单飞, 短暂自退)
    std::atomic<bool> pageBgDone{false}; // 线程产出标志(结果先写后置, 收割方 join)
    std::string pageBgResult;            // 线程产出的 PNG 路径(空=渲染失败)
    std::set<int> pageBgFailed;          // 失败页号备忘(防无限重试: 插件缺页/渲染失败)

    // ---- (#2960/#15065) 增量页图层提取(懒加载: 非入口页首次展开/显示才提取) ----
    // 插件首次只提取入口页图层; 其余页无层数据(只有缩略图)。该页需要显示时向插件
    // makeEditProjectForPath(src+"#pg"+N) 请求"该页图层片段 .fcc"(不含 bg), 后台线程
    // 提取 → 主线程收割 parseFcp 建层并插入正确页段位置(见 editorMergePageFragment)。
    int pageFragReqPage = -1;             // 在飞请求页号(-1=无, 单飞)
    std::thread pageFragThread;           // 后台提取线程(join于收割/析构)
    std::atomic<bool> pageFragDone{false};
    std::string pageFragResult;           // 片段 .fcc 路径(空=提取失败)
    std::set<int> pageFragPending;        // 排队待提取页(Ctrl+Shift连选多页; 单飞串行)
    std::set<int> pageFragFailed;         // 失败页备忘(防重试风暴; 换文档清空)
    // (#2960/#15065) 会话内被清空的真实页(用户删除该页全部非派生层): 懒加载不得
    // 再从源 PDF 提取回原始内容。pagesPresentPrev=renumberPages 上次见到的有层页
    // 集, 差分维护(层重新出现即撤销)。
    std::set<int> pageFragEmptied;
    std::set<int> pagesPresentPrev;

    // (#2952 R4 单一显示谓词状态机) page → 该页背景**已生效**删除的顶层 TEXT
    // objIndex(升序去重)。画面恒 = 背景(原文 − 删除集) ∪ 文本层烘焙项(被编辑/
    // 新建项 ∪ 删除集内尚未恢复的过渡项)。rebake 每帧对账: want≠applied → 单飞
    // #bgrm 请求; 收割成功才改 applied(失败不置=下次 rebake 重试, 无空态)。
    std::map<int, std::vector<int>> pageBgRmApplied;
    // (#15106) 该页背景**残底删除集**(缓存): 背景恒=整页−全部已分层对象, 与是否已
    // 收割无关。文本烘焙据此把被剥出背景的项全部自渲染(严格一一对应分层数据)。
    std::map<int, std::vector<int>> pageBgResidual;
    // (#2952 R4) 该页上次失败的删除集签名(同集不再重试, want 变化即清 — 防拖拽
    // 逐帧 rebake 反复起线程)
    std::map<int, uint64_t> pageBgRmFailedSig;
    // (#2952 D3/R4) 页级对象基线全集(载入时建): page → 该页全部可提取顶层对象序
    // (文本项 srcRuns.objIndex ∪ 对象层 pdfObjIdx)。editorPageBgWant = 基线 −
    // {当前存在且可见且未编辑} → 统一 want 源(多层 rebake 不互相 clobber;
    // 对象层可见性/删除/编辑同走背景删除集=真图层语义)。
    std::map<int, std::vector<int>> pageBgObjBaseline;
    // (#2952 D1/R4) 聚焦预取备忘: page → 已预取删除集签名(防重复起线程; 实际
    // 缓存 PNG 落在插件 .fcc_cache, rm 签名命名幂等)
    std::map<int, uint64_t> pageBgPrefetchSig;
    // (#2952 D1) 预取在飞线程(结果丢弃=只为插件缓存 PNG 落盘; 独立于 pageBgThread
    // 单飞, bridge 侧 s_bridgeMutex 串行化互不冲突)
    std::thread pageBgPrefetchThread;
    std::atomic<bool> pageBgPrefetchDone{false};

    // ---- (#15106/#15112 stratum) 对象层分层渲染请求管线 ----
    // 每个 PDF 对象层的像素 = 插件 #bs<page>:<keepCsv> 渲染(该层未偏离基线对象集,
    // 画布尺寸透明底 PNG)。触发=层的未偏离集变化(载入/切页/编辑/undo/结构钩子);
    // 单飞串行队列(同 pageFrag 管线口径), 收割填 Layer.stratumRgba+stratumTexDirty。
    // 请求键=层 histId + keep集签名; 失败备忘按键防重试风暴; 换文档/退出复位。
    std::vector<std::pair<uint32_t, std::vector<int>>> stratumQueue;  // (histId, keep集)
    uint32_t stratumReqHist = 0;       // 在飞请求层 histId(0=无, 单飞)
    std::vector<int> stratumReqKeep;   // 在飞请求 keep 集(记录生效依据)
    int stratumReqM = 0;               // (#2983-R11) 在飞请求的 @M 渲染档(0=画布档)
    int stratumCurM = 0;               // (#2983-R11) 当前视图需求档(每帧sync算, sig依据)
    fcc::threads::EntryPtr stratumEntry;  // #3115 命名后台请求线程("editor/stratum")：收割有界join，在飞移交注册表由卸载/退出屏障回收
    std::atomic<bool> stratumDone{false};
    std::string stratumResult;         // PNG 路径(空=失败)
    std::set<uint64_t> stratumFailed;  // 失败 keepSig 备忘(同集不重试, 集变化重来)
    std::map<uint32_t, uint64_t> stratumApplied;  // histId → 已申请/已生效 keepSig
    // (#2955) 请求代际+结果互斥: 退出/换文档弃用在飞(detach 不等待插件渲染,
    // 旧版 join 等单请求=退出卡死数十秒根因)。worker 完成时锁内比对代际,
    // 已弃用则丢弃结果不置 done; detach 后与新 worker 并存期防双写竞争。
    std::atomic<uint64_t> stratumEpoch{0};
    std::mutex stratumResultMtx;

    // ---- (#2955) 多页工程惰性载入 + 页面缩略图 ----
    // 源工程 ZIP 字节缓存(载入时保留): 非显示页层 pixels 留空+lazySrc, 展开页面
    // (lazyLoadPagePixels)/保存透传(fillFcpLayerInfo)按需解压; 保存成功后由
    // refreshLazySources 重读新工程字节并按 histId 重映射各层 lazySrc。
    std::shared_ptr<const std::vector<uint8_t>> projZip;
    // 页面缩略图(页行整体预览小图): 后台线程逐页 decodeFileDownsampled
    // (pdfEditSource#pN, 256)提取, 主线程收割建纹理。tex=0=未就绪(占位)。
    struct PageThumb {
        uint32_t tex = 0;   // render::TexHandle, 0=未建/失败
        int w = 0, h = 0;
        bool requested = false;   // 已发起提取(防重复起线程)
        bool failed = false;      // 提取失败(占位页号, 不再重试)
    };
    std::map<int, PageThumb> pageThumbs;
    std::thread pageThumbThread;              // 逐页提取线程(串行, 一次队列)
    std::atomic<bool> pageThumbDone{false};   // 队列完成标志(先写结果后置)
    // (#15136) 页缩略图懒提取需求集: UI 面板每帧重建(视口内页行登记),
    // pollPageThumbs 只提取登记页 — 大页数文档全量提取(129页×~200ms=
    // 后台几十秒队列)退出时 join 等完 = 按Q卡死几十秒根因。
    std::set<int> pageThumbWant;
    std::atomic<bool> pageThumbCancel{false}; // 退出/换文档: 线程页间协作取消
    std::vector<std::pair<int, std::shared_ptr<const std::vector<uint8_t>>>>
        pageThumbResults;                     // 提取结果(页号→RGBA) + 各自 w/h
    std::vector<std::tuple<int, int, int>> pageThumbDims;  // (页号,w,h)
    // (#2974) 帧图层缩略图(未展开帧组的画面预览): 后台线程 CPU 合成帧组画面
    // (发起时主线程拷贝层像素快照 → 线程合成 256px), 主线程收割建纹理。
    // 失效=换文档/保存后重渲; 当前帧组直接用组内层tex(实时)。
    struct FrameThumb {
        uint32_t tex = 0;   // render::TexHandle, 0=未建/失败
        int w = 0, h = 0;
        bool requested = false;   // 已发起合成(防重复起线程)
        bool failed = false;      // 合成失败(占位帧号, 不再重试)
    };
    std::map<int, FrameThumb> frameThumbs;
    std::thread frameThumbThread;              // 帧组画面合成线程(串行, 一次队列)
    std::atomic<bool> frameThumbDone{false};   // 队列完成标志(先写结果后置)
    std::set<int> frameThumbWant;              // 视口内帧行需求集(UI每帧重建)
    std::atomic<bool> frameThumbCancel{false}; // 退出/换文档: 帧间协作取消
    std::vector<std::pair<int, std::shared_ptr<const std::vector<uint8_t>>>>
        frameThumbResults;                     // 合成结果(帧号→RGBA 256px)
    std::vector<std::tuple<int, int, int>> frameThumbDims;  // (帧号,w,h)
    // 页图层惰性解压(展开页面时主线程同步): 解压该页 lazySrc 非空且 pixels 空
    // 的全部层; page<0=当前显示页。返回解压层数。
    int lazyLoadPagePixels(int page);


    // 来源/备份
    std::string sourceImagePath;
    bool compositeDirty = true;
    std::string pendingImagePath;
    bool backupDirty = false;
    double lastBackupTime = 0;

    // (#3037 #15372) SVG 源文档旁路 — 打开 SVG 进编辑记录原文+栈签名快照;
    // 保存为 SVG 时若当前栈签名与快照一致(未编辑) → 逐字节原文输出=对等转换。
    std::string svgSourceRaw;
    uint64_t svgSourceSig = 0;

    // (#3042 S3) SMIL/CSS 动画轨道表(svganim::Track: targetId/keys/timing/
    // rawXml, targetCurves 已按编辑层曲线序重映射) + 快照签名(编辑检测) +
    // 播放时钟(编辑器独立于看图 svganim::docTime) + 选中轨道索引(UI)。
    std::vector<svganim::Track> svgAnims;
    uint64_t svgAnimsSig = 0;
    double svgAnimTime = 0;
    bool svgAnimPlaying = false;
    int svgAnimSel = -1;
    // (#3054 S3) SVG 动画已物化为帧图层(导入时转换): svgAnims 轨道已采样进
    // 帧组副本 → SVG 动画轨道面板不再出现(编辑对象=帧层), 播放走 S2 帧模式
    // 时钟(editorSvgAnimTick 帧分支); 换文档随 clearLayersForDocument 复位。
    bool svgAnimFrames = false;
    // (#3063 F2) 播放装载态: 帧级插值(linear/fade)起播时合成帧差异轨道
    // (svgFrameDiffTracks)按宿主层分表装入, 渲染链对宿主层连续求值(颜色/
    // 变换线性插值=帧时刻间平滑过渡); 暂停/退出播放清空→恢复帧组独显
    // (帧层数据=权威, 求值仅显示态不改层)。宿主层=素材首可见帧层指针
    // (unique_ptr 稳定); 素材帧0缺失→宿主层不在帧0组→播放中不可见(近似)。
    std::map<Layer*, std::vector<svganim::Track>> svgAnimPlayTracks;

    // 棋盘格背景底色 (非图层, 画布最底层)
    bool showCheckerBg = true;

    // (#2763) 调光调色/滤镜(含复古效果)参数调节会话期间为true:
    // 画布临时隐藏"选中的蒙版层"叠加显示(非破坏性, 不改layer.visible)
    bool adjustUIHideMask = false;

    // GPU中间合成纹理: 所有编辑器图层渲染到此纹理(透明起始),
    // 再以棋盘格为底alpha合成到backbuffer, 使mask erase只影响图层不影响棋盘格
    uint32_t compositeTexHandle = 0; // render::TexHandle, 0=未创建
    int compositeTexW = 0, compositeTexH = 0;

    // (#2678) ---- 保留模式场景纹理(脏矩形渲染) ----
    // compositeTexHandle升级为持久场景: 棋盘+阴影+图层全合成驻留GPU;
    // 视图/结构变化全量重画, 画笔dab等局部变化仅scissor重画脏矩形,
    // 静止期零重画, 每帧只单次blit上屏 — UHD620上画笔光标跟手的关键。
    // layersRT=图层透明合成暂存(mask擦除语义要求图层先在透明buffer合成,
    // 再叠到棋盘上; 直接画棋盘上会被erase写出半透明底)。
    uint32_t layersRTHandle = 0;      // render::TexHandle, 0=未创建
    int layersRTW = 0, layersRTH = 0;
    bool sceneValid = false;          // 场景纹理内容有效(尺寸匹配且已画过)
    bool sceneDirtyValid = false;     // 有待重画的脏矩形
    int sceneDirtyX0 = 0, sceneDirtyY0 = 0, sceneDirtyX1 = 0, sceneDirtyY1 = 0; // 屏幕坐标(含)
    // 场景键: 任一变化→全量重画
    float sceneKeyScale = -1.f, sceneKeyOffX = 0.f, sceneKeyOffY = 0.f, sceneKeyRot = 0.f;
    int sceneKeyCanvasW = 0, sceneKeyCanvasH = 0;
    int sceneKeyFboW = 0, sceneKeyFboH = 0;
    bool sceneKeyChecker = true;
    float sceneKeyShadow = -1.f;
    uint64_t sceneKeyLayers = 0;      // 图层结构/属性签名
    // (#2957) 画布旋转/翻转标记入场景键: 变化→全量重画
    int sceneKeyCanvasRot = -1;
    bool sceneKeyFlipH = false, sceneKeyFlipV = false;

    // (#2678) GPU画布合成纹理(画布尺寸, 自动备份用: GPU直接合成全画布+异步回读)
    uint32_t gpuCompositeTex = 0;     // render::TexHandle, 0=未创建
    int gpuCompositeW = 0, gpuCompositeH = 0;

    // (#2678) 标记画布区域脏(画布像素坐标, 含边界) — 画笔dab/局部编辑用;
    // 视图/结构变化走markSceneDirtyFull
    void markSceneDirtyCanvasRect(int cx0, int cy0, int cx1, int cy1);
    void markSceneDirtyFull() { sceneDirtyValid = true;
                                sceneDirtyX0 = sceneDirtyY0 = -0x40000000;
                                sceneDirtyX1 = sceneDirtyY1 = 0x40000000; }

    // ---- 方法 ----
    Layer* activeLayer();
    Layer* addLayer(const std::string& name, int w=0, int h=0);
    Layer* addLayerAt(int idx, const std::string& name, int w=0, int h=0);
    // (#14960) Ctrl+新建图层: 在「当前归宿页」上方插入一个新页面 — 新层归属新分配
    // 的插入页 id(>= pdfSourcePages), 栈位置紧邻该页图层组上方。非页归属文档=普通新建。
    Layer* addLayerOnNewPage(const std::string& name, int w=0, int h=0);
    // (#2755/#13499) 图层命名: prefix+编号唯一名(新建/转换用), 重名去重 — 文档内禁止同名图层
    std::string uniqueLayerName(const std::string& prefix) const;
    std::string ensureUniqueName(const std::string& name, int selfIdx) const;
    // 删除图层; false=拒绝(锁定 或 被某层调色范围链接 — 调用方应弹toast提示)
    bool deleteLayer(int idx);
    // (#14072-3) 删除所有选中图层(降序删, 至少保留一个图层); 返回删除数量。
    // 被拒图层按原因收集名称: refusedLocked=锁定, refusedLinked=调色范围链接。
    int deleteSelectedLayers(std::vector<std::string>* refusedLocked = nullptr,
                             std::vector<std::string>* refusedLinked = nullptr);
    // 该图层是否被某图层的未应用调色参数(adjust.maskLinks)链接为修改范围
    bool layerLinkedByAdjust(int idx) const;
    // (#2749) 把当前选中的线框/蒙版图层histId写入 targets 的调色范围链接;
    // 无此类选中 → 清空(不限制范围)。参数全默认的层一律清空。UI与RPC共用。
    void syncAdjustMaskLinks(const std::vector<Layer*>& targets);
    // 解析调色范围链接 → 现存线框/蒙版图层(悬空链接剔除; 空=不限制范围)
    std::vector<Layer*> resolveAdjustMaskLayers(const EditorAdjustData& a) const;
    Layer* findLayerByHistId(uint32_t histId);
    Layer* duplicateLayer(int idx);
    void mergeVisible();
    void mergeDown(int idx);
    void moveLayer(int from, int to, bool crossPage = false);   // crossPage=Ctrl跨页重组(#2944)

    // (#2755/#13496) 合并选中的图层: 按类型(像素/蒙版/线框正选/线框反选)同类各合成一层,
    // 结果位于组内最底部位置; 未选中与豁免层(隐藏/锁定/导入/动画帧)独立保留.
    // false=选中不足2层或无同类可合成(结构不变)
    bool mergeSelectedLayers();

    // backupDirty置真计数(运行时追踪谁在保存后又置脏)
    // markDirty经宏展开→自动携带调用方file:function(实现于editor.cpp)
    unsigned long long dirtyCount = 0;
    // (#3323) 内容变更代数: markDirtyFrom每次自增(任何编辑/结构变化必经统一
    // 入口)。editorInheritSync据此跳过无变化帧(旧实现静止期仍每帧双向全幅
    // FNV哈希~48MB/层); inheritSyncGen=已对账到的代数, inheritSyncLastT=上次
    // 对账时刻(编辑期200ms节流窗, 跟随延迟≤200ms, 摆放/外观组不受节流)。
    unsigned long long contentGen = 0;
    unsigned long long inheritSyncGen = 0;
    double inheritSyncLastT = 0.0;
    void markDirtyFrom(const char* site);
#define markDirty() markDirtyFrom(__FILE__ ":" __FUNCTION__)
    void initCanvas(int w, int h);
    void loadFromRGBA(const uint8_t* rgba, int w, int h, const std::string& path);
    // (#2678F) 解码缓冲所有权接管版: pd.pixels 唯一引用时 move 进图层(零拷贝),
    // 否则退化为 memcpy — 大图(xin 7008x4672=131MB)免二次拷贝卡顿
    void loadFromPixelData(PixelData& pd, const std::string& path);

    // 坐标变换
    void screenToCanvas(float sx, float sy, float& cx, float& cy) const;
    void canvasToScreen(float cx, float cy, float& sx, float& sy) const;
    void getCanvasScreenRect(float& x, float& y, float& w, float& h) const;
};

EditorContext& editorCtx();

// 分配全局唯一图层histId (editor.cpp实现)
uint32_t allocLayerHistId();
// (#2749) 加载恢复持久化histId后抬高分配基线: 后续新层id不与已恢复id冲突
void bumpLayerHistIdBase(uint32_t id);

// (#3052) 设置图层继承: 把上游(histId=targetHistId)内容物化深拷贝进继承层
// (保留自身frame/page/name等归宿字段), 置texDirty/maskTexDirty, 初始化快照对
// =当前双方状态。目标失联/自指返回false。
bool editorLayerSetInherit(EditorContext& ctx, int layerIdx, uint32_t targetHistId);
// (#3052) 继承每帧对账(挂renderEditorPanels poll链): 上游变且自身未变→跟随
// 拷贝; 自身变→保留差异; 双方相等→恢复跟随; 目标失联→清inheritId(数据保留)。
// 链式继承(A→B→C)逐层独立对账; 环防护=沿链向上回到自身或深>64跳过。
// 返回true=本轮发生跟随拷贝/摆放同步(调用方须层=权威重建overlay, 防回写覆盖)。
bool editorInheritSync(EditorContext& ctx);

// (#3318) 矢量图层摆放变换烘焙为矢量自身变换: 层offset/rotation/scale → 锚点+
// 渐变控制点+线宽(几何平均); 烘焙后锚点超出画布范围→保留摆放(数据不丢)。
// 返回true=已烘焙(摆放归位恒等)/false=超界保留。
bool editorVectorBakePlacement(Layer& l, int canvasW, int canvasH);
// (#3318) 烘焙选中矢量层+继承链下游(先对账一次使下游摆放跟随上游变换;
// 各层自身摆放烘焙进自身内容; 超界层保留摆放)。
void editorVectorBakePlacementChain(EditorContext& ctx, int layerIdx);
// (#3318) 烘焙UI链统一入口(editor_ui实现): 烘焙链+层=权威重建overlay —
// 缺后者时每帧overlay→层锚点回写会把烘焙锚点覆盖回overlay旧值。
void editorVectorBakePlacementChainSync(int layerIdx);
// (#3318) 层=权威重建overlay导出(editor_ui实现): 继承物化/跟随同步等改层锚点
// 的外部入口(RPC/调试)收尾用, 同 syncOverlayFromCurveLayers 全语义。
void editorSyncOverlayPublic();
// (#2757/#13502,#13505) 图层可见性批量操作 (editor_ui.cpp 实现, 右键菜单与
// RPC editor.layer.hide_others/show_all 共用): editorHideOtherLayers=隐藏未选中
// 图层(已选中层可见性不动), editorShowAllLayers=所有图层设为可见;
// true=有图层状态改变(已 markDirty + overlay曲线/蒙版/选区重建)
bool editorHideOtherLayers();
bool editorShowAllLayers();

// (#2820/#14000风主令) 矢量图线框层内遮盖次序调整: 鼠标悬停某线框控制点时
// forward=true(Tab)上移一层 / false(Shift+Tab)下移一层 (同图层内与相邻曲线交换,
// 数组后者绘制在上; 不同图层间遮盖由图层栈序决定)。返回true=已移动
bool editorMoveHoveredCurveZ(bool forward);

// ============================================================================
// 生命周期
// ============================================================================
bool enterEditor(const std::string& sourcePath);

// ---- (#2957) 画布旋转/翻转(文档级标记, 全页统一) ----
// 数据本身像素/矢量不动; 渲染显示管线应用变换(GPU quad MVP 旋转+镜像),
// 保存.fcc写标记; 交互坐标(screenToCanvas等)逆变换。操作后场景全量重画
// +markDirty(未保存变更)。实现于 editor.cpp。
void editorCanvasRotateCW();     // R键默认: 顺时针旋转90°
void editorCanvasFlipH();        // 水平翻转(当前显示画面左右镜像)
void editorCanvasFlipV();        // 垂直翻转(当前显示画面上下镜像)
void editorCanvasResetOrient();  // 旋转/翻转复位(0°无镜像)

// ---- (#2957) 编辑器画布旋转/翻转 → overlay/交互几何参数 ----
// curve系几何函数(normalizedToScreen/screenToNormalized/findNearestAnchor/
// drawOverlay)的 rotationDeg/flipH 折算唯一口径:
// · 编辑器激活: 画布显示链 T·R(φ)·F (φ=viewerRot+canvasRot, F=画布翻转);
//   normalizedToScreen的flipH=外层屏幕镜像(MirrorX·T·R(θ)=T·R(-θ)·FH) →
//   无翻转:(φ,false) / 双翻转: F=R(180)→(φ+180,false) / 恰一个: (-φ-180·b,true)
// · 看图模式: v.rotation(含.fcc文档标记的幂等并入)/v.flipHRendered()。
// input_handler/renderer/editor_ui 的 overlay 几何调用点统一经此两函数,
// 保证画布旋转/翻转下锚点显示与命中跟内容逐位贴合。
float editorOverlayRotDeg();
bool editorOverlayFlipH();
bool ensureEditorInitialized();
/// (#2678风主令) 编辑器视口几何同步到 viewer 口径（viewScale=view显示尺寸/画布尺寸，
/// 偏移/旋转同 viewer）；面板定位、命中映射与 GPU 绘制共用同一几何。
void syncEditorViewFromViewer();

/// (#2678风主令·进入即时) 每帧调用：推进底图全量分辨率补齐（后台解码完成→
/// 画布尺寸纹理有界分块上传→底图接管CPU像素与自有纹理）。无补齐在飞时空转。
void pollEditorFullUpgrade();
/// 底图是否已是全量分辨率（保存/合成需要）
bool editorBaseFullyReady();
/// 保存前等待补齐完成（有界阻塞：解码+分块上传推进；用户显式保存可接受）
void waitForEditorFullBase();
void exitEditor();
bool isEditorActive();
/// (#3036) 编辑器载入中(pendingImagePath 非空=ensureEditorInitialized 逐帧
/// 重试链在飞, 加密工程 gate 弹框属载入型)。密码框取消语义区分用:
/// 载入型取消=退出程序, 保存校验型取消=仅放弃本次保存(保工作)。
bool editorLoadPending();

// (#2834风主令) 退出编辑→看图无缝切换交接: exitEditor 把编辑器场景FB(棋盘+阴影+
// 图层最终合成纹理)移交持有, renderer 每帧 1:1 覆盖上屏遮住尚未重渲的看图画面,
// 直到看图侧用编辑后数据完成重新渲染(viewFresh=true)或超时释放。
/// 交接要求不早于此登记代数的 .fcc 图层缓存(退出后重新解码才算新数据);
/// 0 = 无交接 / 非.fcc来源(不做代数校验) — renderer 就绪判定用
uint64_t exitHandoverFcpGen();
// (#2847) 退出编辑交接FB是否仍持有(看图侧未完成编辑后数据重渲) — 主循环
// 画面门禁据此放行, 交接期上屏=编辑器场景FB
bool exitHandoverActive();
/// 在看图渲染之后调用: 有交接则把编辑FB按backbuffer尺寸1:1 alpha覆盖上屏;
/// viewFresh=true(看图已用编辑后数据重渲完成)或超时后释放交接纹理
// (#2847) 返回true=本帧绘制了交接画面(viewFresh且看图侧已真绘制内容时释放)
bool drawExitHandoverFB(int winX, int winY, int fboW, int fboH, bool viewFresh);
bool editorConsumesInput();
void updateEditor();
bool editorFrameBuilt();
bool editorSave(bool saveAs = false);
// 保存到指定路径(不弹对话框)
bool editorSaveToPath(const std::string& path);
// 异步保存(ORA格式): 后台线程压缩+写文件
void editorSaveToPathAsync(const std::string& path,
                           const std::string& pluginTarget = std::string());
// 获取异步保存进度 (0.0~1.0), 1.0=完成
float editorGetSaveProgress();
// 是否正在异步保存
bool editorIsSaving();
// 异步保存是否成功完成 (progress>=1.0且成功)
bool editorSaveSucceeded();
// 最近一次异步保存失败的诊断串(#3001: MP4/WebM 等编码失败原因; 成功=空)
std::string editorLastSaveError();
// 最近一次异步保存的目标路径/是否fcc格式(保存完成后UI判定用)
std::string editorLastSavePath();
bool editorLastSaveWasFcp();
// 成功保存累计次数(退出检测解耦UI通知时序)
unsigned long long editorSaveSuccessCount();

void editorAutoBackup();

// WebP保存模式: 0=自动(多普通层→动画,单层→合并) 1=动画(图层作为帧) 2=合并(图层完全合并)
void editorSetWebpSaveMode(int mode);
int editorGetWebpSaveMode();

// 统一保存入口: 所有保存/另存为(右键菜单/快捷键/面板按钮)都经此
// - 有路径: 填入工具面板保存路径输入框并异步保存(进度动画)
// - 无路径: 打开浏览对话框选择(结果同样填入输入框)
void editorUnifiedSave(const std::string& path);

// 编辑器保存对话框(Vista+ IFileSaveDialog, editor_save_dialog.cpp)
// 默认文件名不带扩展名(按类型自动补); 用户输入扩展名时实时切换文件类型;
// 未知扩展名/无扩展名(All类型) → UnsupportedExt(不支持未知扩展名, 由调用方提示)
// preferredExt: 首选类型扩展名(文档自身格式, 如 PDF 编辑工程传 ".pdf");
//               空或未命中 → 默认 FCC 多层
enum class SaveDialogResult { Ok, Cancelled, UnsupportedExt };
SaveDialogResult editorSaveDialog(const std::string& defaultNameNoExt,
                                  const std::string& initialDir,
                                  std::string& outPath, int& outFilterIndex,
                                  const std::string& preferredExt = std::string());
// 类型索引(1基): 1=FCC多层 2=AVIF 3=ORA 4=WebP动画 5=WebP合并 6=WebM
//               7=PNG 8=JPEG 9=BMP 10=TGA 11=ICO 12=ANI
//               13..(12+n)=插件可写回源格式(PDF 等, PluginHost::editProviderFormats)
//               All = 末尾(索引随插件数变化, 判定一律按扩展名不按索引)

// 最近一次异步保存的插件写回目标(需求#15149: 另存为 PDF 等插件格式时非空;
// 工程 .fcc 仍为 savePath)。空=本次无插件写回。
std::string editorLastPluginWritebackTarget();


// 请求退出编辑器: 有未保存变更时返回false (UI层应弹出保存确认), 无变更直接退出返回true
bool requestExitEditor();
// (#15140) 编辑器"活跃帧"判定: 交互/动画/在飞管线任一为真 → renderFrame 需
// 每帧执行; 全假=静止(主循环跳过编辑器建帧, 降频至空转率, 对齐看图静止语义)。
bool editorFrameNeeded();
// (#15140) 列表手势活跃(按压/惯性滚动中, editor_ui.cpp 状态导出)
bool editorGestureActive();
// 强制退出 (不检查变更)
void forceExitEditor();
// 检查是否有未保存变更
bool editorHasUnsavedChanges();

// 工具面板保存路径访问 (editor_ui.cpp 实现, editor.cpp exitEditor用)
// 返回工具面板当前保存路径; 为空时调用方应回退到sourceImagePath
std::string editorPanelSavePath();
// 退出时检测目标文件是否被外部/本会话修改过 (路径=面板路径,空则原始路径)
// 返回true=目标文件在编辑期间发生变化(mtime/大小/不存在), 应提示保存
bool editorTargetFileChanged();

// 预览模式: 进入(从选中动画帧起播, 多选只播选中帧)
void editorEnterPreviewMode();
// 预览模式: 退出(恢复编辑渲染)
void editorExitPreviewMode();
bool editorIsPreviewMode();
// (#3062 F1问题4) 播放/暂停统一入口(动画设置面板按钮与V键共用):
// 帧动画文档(animMode且有帧组)=编辑画布帧轮转(svgAnimPlaying切换,
// editorSvgAnimTick 消费); 非帧动画文档=看图模式预览兜底(进入/退出)。
void editorTogglePlayback();

// (#3038) 密码只读模式(#15380): 编辑器激活且处于只读 → toast提示并返回true,
// 调用方据此放弃本次修改性交互(画布编辑/线框拖拽/图层操作/元数据写入)。
bool editorReadOnlyBlocked();
// 只读模式标志(不提示; 供UI置灰/禁用判定)
bool editorReadOnlyActive();

// (#3038) 图层加密(#15382)面板动作 — 操作对象=当前选中图层集合。
// 加密选中: 新建密钥槽并标记各选中层(返回新槽id, 失败-1); 动画帧选中→整条序列条目一并加密。
// 解锁选中: 密码校验该槽后解密补像素(数据仍受槽保护); 移除: 清槽标记并回收无用槽。
int editorCryptoEncryptSelected(const std::string& password, std::string& err);
bool editorCryptoUnlockSelected(const std::string& password, std::string& err);
bool editorCryptoRemoveSelected(std::string& err);
// 选中集合加密状态: 0=无选中/全未加密 1=有未加密层 2=有锁定层(🔒) 3=两者都有
int editorCryptoSelectionState();

// 预览动画状态推进(主循环每帧调用; 返回true=帧变化需重绘)
bool editorPreviewUpdate(double dt);

// (#3042 S3) SVG SMIL/CSS 动画播放时钟(编辑器独立时钟, 非看图 svganim::docTime):
// playing 且 ctx.svgAnims 非空 → svgAnimTime 前进返回 true(调用方置 needsUpdate
// 逐帧重渲矢量层)。实现于 editor.cpp, main_dx11 主循环调用。
bool editorSvgAnimTick(double dt);
// 预览模式点击图片(v键/点击退出)
void editorPreviewHandleClick();
// 预览模式当前帧歌词(帧text元数据; 空=无) — renderer渲染用
std::string editorPreviewLyrics();
// 预览模式帧音频消费(帧切换换曲; 主循环调用)
void editorPreviewPollFrameAudio();
// 预览模式播放器访问(视频面板控制动画+内嵌音频; 空预览/未加载=返回nullptr)
FcpAnimPlayer* editorPreviewPlayer();

// 导入图片文件作为图层（插入选中图层上方）
// 支持动画格式（GIF/WebP/ANI），每帧作为独立图层
// ⚠️ 主线程专用 — 工作线程(如导入对话框)必须改用下面的队列接口!
bool editorImportLayers(const std::string& path);

// 线程安全导入队列 — 对话框工作线程只入队路径,
// 主线程每帧限量drain执行真正的editorImportLayers
// (图层vector仅主线程可改, 避免与渲染线程并发访问)。
void editorQueueImportPath(const std::string& path);
// 主线程每帧调用: 最多maxImports个路径出队导入(渐进, 大批量不卡帧)
void editorDrainImportQueue(int maxImports = 4);

// (需求#2734-6) 编辑模式调色参数为图层数据(随图层元数据fcc_adjust持久化),
// 不再有全局adjustData的.fcc.json读写; 看图模式按路径版本保留

// 预设画笔持久化到.fcc.json (全局, 非按图片隔离)
struct BrushPreset { float sz,hd,op; int sh; };
void editorSaveBrushPresets(const std::vector<BrushPreset>& presets);
void editorLoadBrushPresets(std::vector<BrushPreset>& presets);

// 工具参数持久化到 fcc.json "editor_tools" (全局, 非按图片隔离) (#14297/#14298风主令):
// 前景/背景色 + 画笔/橡皮擦/渐变填充参数。读写由 editor_ui.cpp 每帧快照比对防抖驱动,
// exitEditor 调 editorToolPrefsFlush 立即落盘。
struct EditorToolPrefs {
    uint8_t fg[4] = {255,128,0,255};      // (#2862) 前景色默认橙 = EditorContext::brush.color
    uint8_t bg[4] = {255,255,255,255};    // (#2862) 背景色默认白 = EditorContext::gradient.c2
    float brushSize = 20.f, brushHardness = 0.8f, brushOpacity = 1.f;
    int brushShape = 0;                  // 0圆 1斜条 2喷枪 3扁平 (BrushShape)
    bool brushSmooth = true, brushVector = true;
    bool crossCursor = false;             // (#2963) 十字光标勾选(全局)
    bool pixelZoom = false;               // (#2963) 像素放大勾选(全局, 取色模式自动勾选)
    float eraserSize = 20.f, eraserHardness = 0.8f, eraserOpacity = 1.f;
    int eraserShape = 0;
    int gradientType = 0;                // 0线性 1径向 2角度
};
void editorSaveToolPrefs(const EditorToolPrefs& p);
bool editorLoadToolPrefs(EditorToolPrefs& p);   // false=无持久化数据(用默认)
// 工具参数落盘冲刷 (editor_ui.cpp 实现; exitEditor 退出编辑模式时调用)
void editorToolPrefsFlush();
// 看图模式: 从.fcc.json加载adjustData并应用到给定像素(用于renderer)
// 返回调整后的RGBA像素 (如果无调整数据则返回原pixels)
void editorApplyAdjustToPixels(const std::string& imagePath, std::vector<uint8_t>& pixels, int w, int h);
// 看图模式: 从.fcc.json加载指定图片的调色参数 (GPU调色用)
void editorLoadAdjustDataForPath(const std::string& imagePath, EditorAdjustData& out);
// 保存指定图片的adjustData到.fcc.json (editorSaveAdjustData的按路径版,
// 保留同文件内physics等其他字段; 图片参数面板滤镜持久化用)
bool saveAdjustDataForPath(const std::string& imagePath, const EditorAdjustData& d);
// adjust磁盘数据代数: saveAdjustDataForPath成功写盘(含删除字段/文件)时递增;
// renderer检测到代数变化强制重载磁盘缓存(面板"清除本图参数"等即时恢复原图)
uint64_t adjustDiskGeneration();

// 复古划痕随机种子: 首次应用复古效果时生成(每图随机, 持久化后会话间稳定;
// 编辑器editorPreRenderAdjust与图片参数面板共用, 避免各处重复实现)
inline void ensureVintageScratchSeed(EditorAdjustData& a) {
    if (a.vintage_amount > 0.001f && a.scratch_seed <= 0.0f)
        a.scratch_seed = (float)(frand::u32() % 100000 + 1);
}

// 看图模式实时滤镜槽 (图片参数面板↔renderer, 互斥锁保护):
// 面板拖动滑条时每帧写槽 → renderer直接取用(60fps实时反馈, 零磁盘I/O);
// 落盘由面板侧防抖调用saveAdjustDataForPath, 面板关闭/进编辑器时clearLiveAdjust。
void setLiveAdjust(const std::string& imagePath, const EditorAdjustData& d);
void clearLiveAdjust();
// renderer: 槽命中imagePath时拷出数据返回true, 未命中/已清空返回false
bool getLiveAdjust(const std::string& imagePath, EditorAdjustData& out);

// 图层合成 (editor_gpu.cpp 或 editor_paint.cpp 实现)
uint32_t getCompositeTexture();

// (#3021) 画布主色(面积占比最大颜色): 画笔标签页笔迹预览/预设/历史画笔图标
// 底色用。GPU全层下采样合成+异步回读+CPU直方图(editor.cpp实现, 每次编辑操作
// 后自动更新)。false=尚无有效结果(提取中/失败)→调用方回退棋盘格; out=straight RGBA。
bool editorDominantColor(uint8_t out[4]);
// (#3021) 会话重置(enterEditor调用): 换画布旧主色作废, 在飞提取按代数丢弃
void editorDominantColorReset();

// ── (#2820/#13997) 矢量图线框 — 纯GPU渲染 (editor_vector.cpp) ──
// 一组矢量曲线(归一化锚点+样式), 图层内顺序=遮盖顺序(后者在上)
struct VectorCurveData {
    std::vector<std::vector<Layer::CurvePt>> anchors;   // 归一化锚点[0,1]²
    std::vector<char> isRect;                   // 矩形线框(直角化采样)
    std::vector<char> isOpen;                   // 非闭合曲线(只描边不填充)
    std::vector<char> isInverted;               // (#2852) 反相线框(内部挖孔不渲染填充)
    std::vector<Layer::VectorStyle> styles;     // 每曲线样式
};
// (#2847风主令) 矢量显示区域(编辑/看图共用唯一口径): 画布可见子区域(画布px) +
// 光栅系数(RT像素/画布px) + RT实际像素尺寸
struct VectorDisplayRegion {
    float x0 = 0.f, y0 = 0.f, x1 = 0.f, y1 = 0.f;
    float rasterScale = 1.f;
    int W = 0, H = 0;
};
// 图层矢量内容签名: 锚点/样式/非闭合/矢量标记任一变化即不同(→ GPU RT重建)
uint64_t layerVectorSignature(const Layer& l);
// 确保图层GPU矢量内容纹理为最新(画布尺寸RGBA8); INVALID_TEX=不可用/未就绪
uint32_t ensureLayerVectorTexture(Layer& l, int canvasW, int canvasH);
// (#2846/#2847) 确保图层显示矢量RT为最新: 按共用区域口径(画布可见区域×显示像素比,
// 独立缓存, 与保存口径ensureLayerVectorTexture互不干扰); 区域/系数/内容变化即重建
// (#2878) 内部挂进程级共享缓存: Layer字段=弱引用
uint32_t ensureLayerVectorDisplayTexture(Layer& l, int canvasW, int canvasH,
                                         const VectorDisplayRegion& region);
// (#3042 S3) SVG 动画轨道按文档时间 t 求值并覆盖 VectorCurveData(样式覆盖/
// opacity 链除权还原/边线宽缩放/transform 锚点画布px域仿射): 看图侧
// applyViewerSvgAnims 与编辑侧 ensureSvgAnimVectorDisplay 共用唯一实现;
// perCurve(逐曲线轨道指针表)/base(逐曲线基础值)由调用方按其数据源构建。
void svgAnimApplyToVectorData(const std::vector<std::vector<const svganim::Track*>>& perCurve,
                              const std::vector<svganim::Base>& base, double t,
                              VectorCurveData& vd, int canvasW, int canvasH,
                              const std::vector<int>* curveDom = nullptr);
// (#3085 F11 统一链) .fcc 矢量帧动画轨道装载 — 编辑播放(editorSvgAnimLoadPlayTracks)
// 与看图侧**共用唯一实现**: ctx.layers=帧层集(编辑真实层/下面轻量构造),
// 输出宿主层→轨道表(display 已映射 opacity 0/1); 逐帧求值走
// ensureSvgAnimVectorDisplay(同一份代码)。看图侧禁止另写轨道生成/lerp。
std::map<Layer*, std::vector<svganim::Track>> editorFrameAnimTracks(EditorContext& ctx);
// (#3085 F11 统一链) 看图侧轻量矢量帧动画上下文: Fcp 缓存层→临时 Layer 集
// (只填矢量/帧字段, 不分配像素缓冲; 有效=含≥2帧矢量层)。rawOf=Layer→缓存层索引。
bool editorBuildFrameAnimCtx(const fcp::FcpLayerSet& ls, EditorContext& out,
                             std::map<const Layer*, int>& rawOf);
// (#3042 S3) 动画驱动的编辑显示RT: layerVectorData → svgAnimApplyToVectorData
// (t) → 内容签名(动画值逐帧变=sig变=RT重建) → ensureVectorDisplayRTShared →
// Layer 弱引用(与 ensureLayerVectorDisplayTexture 同机制)。tracks=ctx.svgAnims
// (targetCurves 已按编辑层曲线序); 轨道对层无目标=数据不变=缓存命中零重建。
uint32_t ensureSvgAnimVectorDisplay(Layer& l, int canvasW, int canvasH,
                                    const VectorDisplayRegion& region,
                                    const std::vector<svganim::Track>& tracks, double t,
                                    bool allowHand = false);
// (#3092风主令) 动画矢量显示**统一渲染器**(看图/编辑完全共用, 纯GPU):
// contentKey=内容身份键(调用方稳定键: 看图=curves串哈希/编辑=layerVectorSignature,
// 槽按 key^regionMixKey 持久); baseVd=基础数据(锚点+基础样式, 不含动画值,
// 播放期静态); perCurve/base=轨道映射(同 ensureSvgAnimVectorDisplay 口径)。
// 每帧: 轨道求值(CPU µs级)→GPU物化 — 仿射变换经 polygonCoveragePass xform
// 在PS积分前应用(静态edges缓存画布px域, 零CPU重采样), 颜色/渐变/透明度动画
// 经 vectorShadePass 每帧uniform; 持久RT槽(零纹理创建/销毁/LRU churn)。
// 非仿射安全内容(非刚体仿射/stroke-width/dash动画/非SVG曲线)自动退化CPU
// 物化(仍持久RT零churn)。frameSig=逐帧内容戳(动画值变=变, 供调用方脏标记)。
uint32_t svgAnimVectorDisplayFrame(uint64_t contentKey,
                                    const VectorCurveData& baseVd,
                                    const std::vector<std::vector<const svganim::Track*>>& perCurve,
                                    const std::vector<svganim::Base>& base,
                                    double t, int canvasW, int canvasH,
                                    const VectorDisplayRegion& region,
                                    uint64_t* frameSig = nullptr,
                                    const std::vector<int>* curveDom = nullptr,
                                    const std::list<svganim::Track>* jsLive = nullptr,
                                    uint64_t jsGen = 0,
                                    int domSplit = 0);
// (#3426) 分层: domSplit>0时槽内建texB(曲线DOM序>=domSplit组渲染目标), 返回texB句柄
// (键=contentKey^regionMixKey(region), 与主槽同键)。domSplit=0/无texB返INVALID_TEX。
uint32_t svgAnimVecTexBOf(uint64_t contentKey, const VectorDisplayRegion& region);
// (#3363) jsLive/jsGen — SVG内嵌JS合成轨道**活性同步**参数(仅看图JS层传):
// jsLive=宿主侧活轨道表(每帧可变: 值原位更新/新轨追加); jsGen=宿主编号(任一
// 变更递增)。渲染槽深拷贝轨道(ownedTracks)本与宿主表隔离 — JS值非时间函数,
// 槽必须逐帧回流: gen≠槽记录值时槽内 ownedSynth(list节点稳定)与 live 对齐
// (值更新/新轨登记 perCurve+组区间/失效注销), GPU/CPU 求值链即时取到新值。
// 默认 nullptr/0 = 不参与(编辑路径零改动)。
// (#2878风主令·四模式渲染统一) 进程级矢量显示RT**唯一共享缓存**: 编辑/看图/
// WARP/退出交接全部模式共用 — 键=内容签名(区域已混入), 同内容同区域=同一张
// RT → 跨模式命中(进编辑复用看图RT/退出编辑看图复用编辑RT=逐位一致零跳变);
// 纹理所有权归缓存(LRU+文档换代); Layer.vectorDispTex=弱引用。
// vectorDisplayCacheReset: 文档指纹/画布换代全清(幂等, 看图侧驱动)
void vectorDisplayCacheReset(uint64_t docFp, int canvasW, int canvasH);
// (#3492) reuseTex: 笔迹进行中传层现有dispTex, 命中同尺寸缓存槽原地重渲+更新签名
// (零新建RT零LRU驱逐=消除绘画期每帧churn闪烁); 缺省0=正常sig查找/新建路径
uint32_t ensureVectorDisplayRTShared(uint64_t contentSig, int canvasW, int canvasH,
                                     const VectorCurveData& data,
                                     const VectorDisplayRegion& region,
                                     uint32_t reuseTex = 0);
// (#2878) 内容规范签名+区域混入键(编辑/看图/WARP三链同式): 渲染输入
// VectorCurveData的规范哈希 — 跨模式同内容同键(旧两套签名函数键值域不同=
// 统一缺口), 与regionMixKey异或构成共享缓存完整键
uint64_t vectorCurveDataSignature(const VectorCurveData& vd);
uint64_t regionMixKey(const VectorDisplayRegion& region);
// (#3406) JS动态层dyn槽: dynElems(每帧拼mini-SVG→nsvgParse)→VectorCurveData
// (anchors+styles, 与主矢量槽同模型)→GPU矢量管线(animVecBuildSlot分组+
// cov CS光栅+shade PS), 替代#3390遗留CPU nsvgRasterize(8.4ms/帧)。
// dynKey=宿主槽键^dyn专属标记^regionMixKey(区域口径变更自然换槽);
// structSig=**几何域**签名(anchors/isRect/isOpen/sibling, 不含styles —
// JS改渐变stop等纯样式帧: 组零重建+cov缓存命中, 仅样式通道更新+shade重跑)。
// 返回RT句柄(=上屏纹理), INVALID_TEX=GPU失败(不掩盖, LOGE)。
uint32_t svgJsDynDisplayFrame(uint64_t dynKey, const VectorCurveData& vd,
                              uint64_t structSig, int canvasW, int canvasH,
                              const VectorDisplayRegion& region, double t);
// (#3406) dyn槽RT弱引用同步: 渲染点非dirty帧查槽(淘汰→INVALID跳过上屏)。
uint32_t svgJsDynSlotTex(uint64_t dynKey);
// (#2878十轮·风主令"所有模式共用渲染代码") 矢量显示**唯一上屏函数**:
// 所有模式(看图/编辑/WARP/退出交接)的MVP数学+premul采样+RT收敛到此;
// layerRot/layerSX/layerSY=层自身变换(编辑传Layer实际值, 看图fcp层无
// 变换字段传0/1/1 — 同一数据同一数学); warpMvp=WARP/mesh载体主图mvp
// (变形与图内容同一映射, nullptr=平面quad走buildCanvasLayerShowMVP);
// uvRect=(scaleU,scaleV,offU,offV) WARP网格顶点UV仿射→同一张区域RT
// (含阴影pad复合, nullptr=恒等) — 四模式命中同一张RT逐位一致
void drawVectorLayerQuad(render::TexHandle tex, int canvasW, int canvasH,
                          const VectorDisplayRegion& region, bool regionQuad,
                          int fboW, int fboH, float showScale,
                          float viewRot, float viewOffX, float viewOffY,
                          float layerW, float layerH, float layerOffX, float layerOffY,
                          float layerRot, float layerSX, float layerSY,
                          render::MeshHandle mesh, const render::Mat4* warpMvp,
                          const float* uvRect, float opacity,
                          bool flipH = false, bool flipV = false);
// (#2847/#14550) 矢量光栅系数封顶(编辑/看图共用): min(目标ss, 实际显示比)
// 精确值 ≥1 → 静定后RT texel 1:1对齐屏幕(所见即所得, 废除旧1/8量化拉伸)
float vectorDisplayRasterScale(float ss, float showScale);
// (#2847风主令) 矢量显示区域唯一口径: 区域=视口四角按**实际显示比showScale**逆变换
// (与显示quad同一数学)并裁剪到画布 → 恒完整覆盖可见区(露白底根修); rasterScale=
// min(max(rs,show), fboW/区域宽) → 静定时RT=1:1显示texel, RT像素≤视口尺寸;
// gestureActive(手势中)区域向外量化到画布固定网格→区域稳定→零重渲(轻度欠采样)。
// showScale=0沿用rs旧口径; rs≤1时区域=整幅画布。返回false=画布完全移出视口
bool vectorDisplayRegion(int canvasW, int canvasH, float rs,
                         float viewRot, float viewOffX, float viewOffY,
                         int fboW, int fboH, VectorDisplayRegion& out,
                         float showScale = 0.f, bool gestureActive = false);
// 整幅画布光栅内存护栏(非画布对齐矢量层回退): ≤8x/每边≤16384/≤16.7M像素
float clampFullCanvasScale(float want, int canvasW, int canvasH);
// 矢量层是否与画布1:1对齐(可用子区域光栅化); false→调用方回退整幅画布区域
bool vectorLayerCanvasAligned(const Layer& l, int canvasW, int canvasH);
// (#2847风主令) 画布空间图层→屏幕显示MVP唯一实现(图片编辑/看图共用同一数学):
// showScale=显示像素/画布像素, 图层offset为画布像素坐标(左上锚定)
void buildCanvasLayerShowMVP(render::Mat4& mvp, float lW, float lH,
                             float lOffX, float lOffY, float layerRot,
                             float layerSX, float layerSY,
                             int canvasW, int canvasH, int fboW, int fboH,
                             float showScale, float viewRot,
                             float viewOffX, float viewOffY);
// (#2847) 矢量清晰渲染公共口径(图片编辑/看图共用): targetRatio=**目标**显示
// 像素/画布像素(画布尺寸+v.targetScale口径) → 超采样系数; zoomActive(缩放动画
// 中)/目标未静定时保持上次值, 到位后更新一次; (#2878四模式统一)slot参数已
// 废弃: 单槽latch所有模式共用(编辑与看图同一g_viewer几何, 系数连续)
float vectorDisplaySuperSample(float targetRatio, int canvasW, int canvasH,
                               bool zoomActive, int slot = 0);
void releaseLayerVectorTexture(Layer& l);
// 曲线集→目标RT: 编辑器与看图模式共用的唯一GPU矢量光栅化入口。
// (#2847风主令) scale=显示像素/画布像素(可<1), originX/Y=光栅区域画布左上角,
// rtW/rtH=RT实际像素(0=整画布×scale) → RT覆盖画布可见区域按显示分辨率光栅化
// (任意放大都清晰, 内存由视口有界)。scale=1且origin=0与旧口径逐字一致(保存路径)
// (#14591/#14597) fastNearestPress=true=实时渲染快速路径(采样点最近锚点压力
// O(采样+锚点)滑窗推进, 全量扫描=O(采样×锚点)长笔画重渲数百ms卡死UI);
// 缺省false=显示/保存/合成口径全量扫描逐位不变
bool renderVectorCurvesToRT(int canvasW, int canvasH, const VectorCurveData& data,
                            uint32_t dstRT, float scale = 1.f,
                            float originX = 0.f, float originY = 0.f,
                            int rtW = 0, int rtH = 0, bool fastNearestPress = false,
                            render::TexHandle selTex = render::INVALID_TEX,
                            int cmask = 0xF);
// (#2878统一链) 桶批次边线dab(与renderVectorCurvesToRT边线同一条采样/放置/
// 调制链): 像素笔迹收尾变换层兜底烧录用(收尾与实时渲染同图案)
struct EdgeDabBatch { std::vector<float> x, y; float radius = 0.f, opacity = 0.f; };
bool vectorEdgeDabBatches(const std::vector<Layer::CurvePt>& anchors, bool open,
                          const Layer::VectorStyle& st, int canvasW, int canvasH,
                          std::vector<EdgeDabBatch>& out, float& chalkSeedOut);
// (#3389) 矢量光栅化公共链(采样/放置/调制, editor_vector实现)声明见
// editor_vector_chain.h(ImVec2接口须引imgui, 不进本头)。
// (#3389) 矢量线框层CPU重光栅化: 纯dab链样式(非SVG/无辉光/毛绒/阴影)按当前
// 显示语义重渲整层像素(premul→straight RGBA8画布域), 修复旧档保存像素烧录的
// 跨曲线加法混色(#3383前语义); 含复杂样式返回false由调用方回退烘焙像素。
bool rasterizeVectorLayerCPU(const fcp::FcpLayerInfo& l, int canvasW, int canvasH,
                             std::vector<uint8_t>& outRGBA);
// (#3389) fcc层曲线/样式串→VectorCurveData(锚点+样式; 有效性判据与编辑器统一):
// 看图overlay(viewerVectorData)与CPU重光栅化共用的唯一解析实现
bool buildVectorCurveAttrs(const std::string& curvesStr, const std::string& vstylesStr,
                           VectorCurveData& vd);
// 线框图层→VectorCurveData(取闭合曲线; open曲线不进限制范围但参与矢量绘制)
bool layerVectorData(const Layer& l, VectorCurveData& out);
void compositeLayers(const std::vector<std::unique_ptr<Layer>>& layers,
                     int canvasW, int canvasH, uint8_t* outRGBA,
                     const std::vector<Layer*>* subset = nullptr);

// ---- (#2944/#14960) 图层页归宿辅助(通用, 不特化 pdf) ----
// 页 id 前缀串 "P{n+1} "(page<0 → 空串); 与 Layer.page 同步的唯一口径
std::string layerPagePrefix(int page);
// name 是否已带指定页的前缀
bool layerNameHasPage(const std::string& name, int page);
// name 是否带任意 "P<数字> " 前缀(返回该页 id, 无则 -1)
int layerPageFromName(const std::string& name);
// 剥离名称的 "P<数字> " 页前缀(无前缀原样返回) — 标准名判定/编号扫描用
std::string layerNameStripPage(const std::string& name);
// (#15074) 剥全部连续页前缀(历史双前缀残留清底) — 重命名路径用
std::string layerNameStripAllPages(const std::string& name);
// 改归宿页 + 同步名称前缀(剥离旧前缀→加新前缀→文档内去重); page<0=剥离前缀
void setLayerPage(EditorContext& ctx, Layer* l, int page);
// 编辑显示过滤(#14960): 页归属文档只显示当前归宿页的图层; 非页归属文档恒 true。
// visible 不受影响(可见性仍是用户写回语义), 故写回/序列化仍含全部页图层。
bool layerOnDisplayPage(const EditorContext& ctx, const Layer* l);
// (#15184风主令) 组级显示过滤: 该层所属组(帧号/页号, 同 grpKeyOf 口径)被
// groupHidden 隐藏 → 整组不参与编辑画布渲染; 公共背景层(组键<0)与普通工程
// 恒 true。组行点击/选中/独显/眼睛只改组级状态, 不递归改子层 visible。
bool groupOnDisplay(const EditorContext& ctx, const Layer* l);
// (#14960 规则5·惰性资源) 释放图层的显示期资源: 像素/mask/矢量 GPU 纹理 +
// mask CPU副本(eraseMask)。内容数据源不丢(pixels/curveAnchors/curveStyles),
// GPU 纹理由消费方 uploadTexture/uploadMaskTexture/ensureLayer*VectorTexture
// 按需幂等重建 → 全页工程只有当前显示页参与光栅化与上传。
void layerReleaseDisplayResources(Layer* l);

// ---- (#2955) 页面缩略图管线(editor.cpp) ----
// 每帧轻量 poll(renderRightPanel 调用): 收割完成的提取结果建 GPU 纹理;
// 页归属工程存在未提取页且无在飞队列 → 后台单飞发起(串行逐页
// decodeFileDownsampled(pdfEditSource#pN, 256))。换文档/退出时
// cleanupPageThumbs 取消在飞+销毁纹理。
void pollPageThumbs(EditorContext& ctx);
void cleanupPageThumbs(EditorContext& ctx);
// (#2974) 帧图层缩略图轮询/清理(同页缩略图机制)
void pollFrameThumbs(EditorContext& ctx);
void cleanupFrameThumbs(EditorContext& ctx);
// (#2974) 保存后失效全部帧缩略图(画面变化, 下一帧重建)
void invalidateFrameThumbs(EditorContext& ctx);
// 保存成功后(主线程): 重读新工程 ZIP 字节 + 解析 stack.xml 按 fcc_layer_id
// 重映射各惰性层 lazySrc(新工程条目名) — 后续惰性解压/透传继续有效。
void refreshLazySources(EditorContext& ctx, const std::string& savedPath);
// (#2955) 异步保存完成后的惰性源重映射(主线程每帧poll, renderEditorPanels调用)
void editorPollLazySourceRefresh();

// (#15106 严格分层) 恒 false: PDF 对象层一律自渲染 — 背景层=残底(整页−全部已分层
// 对象), 不再承载已分层原文, 层像素=stratum 分层渲染(未编辑)或数据渲染(编辑后)。
// 函数保留供既有调用点, 基线字段仍服务写回未编辑判定。实现在 editor.cpp。
bool pdfObjSkipRender(const Layer* l);

// (#2952 R4/#15106) 背景同步: wantRm=该页残底删除集(全部已分层对象顶层序, 升序去重)。
// 与已生效集(pageBgRmApplied)不一致 → 单飞发起 #bgrm<page>:<csv> 替换该页背景;
// 收割成功才置生效集(失败同集不再重试)。消费方=rebakeTextLayer/bgSyncAllPages。
void editorTextBgSync(int page, const std::vector<int>& wantRm);
// (#15106) 该页残底删除集缓存(=want; 空返回 nullptr) — bakeTextItems 据此把被剥出
// 背景的对象项全部自渲染(背景未收割也照此烘焙, 不留文字空洞)。
const std::vector<int>* editorTextBgApplied(int page);
// (#15112 stratum) 文本层逐层烘焙谓词: 残底 − 该层 stratum keep(未编辑项由分层
// 像素承载不烘焙防双叠); keep 集请求失败退全量自烘焙兜底。
std::vector<int> editorTextBakeApplied(int page, Layer& l);

// (#15106 严格分层) 该页背景删除集 want = 载入基线(文本项 srcRuns.objIndex ∪ 对象层
// pdfObjIdx) ∪ 现层携带对象序 — 与可见性/编辑态无关: 已分层内容一律不在背景里,
// 由各图层自渲染(页面图层与文件内部该页分层数据一一对应)。结果缓存 pageBgResidual。
std::vector<int> editorPageBgWant(int page);
// (#2952 D3/R4) 页级重同步: editorTextBgSync(page, editorPageBgWant(page)) +
// 相关文本层 rebake + 场景失效 — 结构/可见性钩子统一入口(layer.set/remove/
// add/duplicate/merge/undo/redo/眼睛toggle 后调用受影响页)。
void editorPageBgResync(int page);
// (#2952 D1 聚焦预取) 点击文本项聚焦时后台预渲染"该项被编辑后"的 rm PNG 到
// 插件缓存(结果丢弃; 首个键击 editorTextBgSync 发起的 #bgrm 命中缓存 → 收割
// 即时, 瞬态双叠窗口≈0)。预取集=当前 applied ∪ 该项 objIndex。
void editorTextBgPrefetch(int page, const std::vector<int>& addRm);
// (#15065) 主动发起惰性页背景渲染请求(页行点击无层页: "需要显示时才加载")。
// pollPageBackground 只自动请求当前显示页 — 无层页无法成为显示页(鸡生蛋),
// 页行点击时主动请求; 收割建层后由 ctx.pendingDisplayPage 完成显示页切换。
void editorRequestPageBackground(EditorContext& ctx, int page);
// (#2960/#15065) 增量页图层提取: 该页无真实图层数据(插件首次只提取入口页)时请求
// "#pg<page>" 片段并在 pollPageLayers 收割并入层栈。页行展开/显示页切换调用。
void editorRequestPageLayers(EditorContext& ctx, int page);
// 每帧收割增量页图层(显示页缺数据自动补请求 + 单飞队列续跑)。
// 返回 true = 本帧并入新层(调用方须 syncOverlayFromCurveLayers 同步线框overlay)。
bool pollPageLayers(EditorContext& ctx);
// 换文档/退出编辑: 等在飞提取线程收尾并复位管线(旧结果丢弃不并入新文档)。
void cancelPageFragRequest(EditorContext& ctx);

// ---- (#15106/#15112 stratum) 对象层分层渲染(renderEditorLayers 每帧调用) ----
// 每帧轻量对账: 显示页∪多页同显可见页的 PDF 对象层/文本层, keep集(未偏离基线
// 对象)与已申请表不一致 → 入队 #bs<page>:<csv> 请求。
void editorStratumSync();
// 每帧收割单飞队列(填 Layer.stratumRgba + stratumTexDirty)。返回 true=有更新。
bool pollStratumRequests();
// 换文档/退出编辑: 等在飞收尾并复位管线。
void cancelStratumRequests();

// (#2952 R3/R5) 画布文本直编态: Text 工具激活 + 有焦点文本项 + imgui 未持键盘
// (WantTextInput/WantCaptureKeyboard=false)。消费方: input_handler processKeyboard
// (字符类键与 Backspace/Delete 不透传全局 keybind, Esc 归编辑器 R7)、
// platform_win32 IME 门卫(开启输入法上下文+候选窗跟光标)。
bool editorTextEditingActive();

// (#2952 R5) 焦点文本项光标屏幕坐标(imgui 坐标系; 无焦点返回 false)。
bool editorTextCaretScreenPos(float& x, float& y);

// (#2952 验收观测) 画布文本编辑调试态: 光标字节偏移/屏幕位 + IME 开启标志
// (editor.info 断言面: R2 光标定位、R5 IME 激活)
void editorTextDebugState(int& bytePos, float& sx, float& sy, bool& imeOn);

// (#2951) RPC 键鼠注入会话: editor_rpc 'input' 投递时置期(默认1.2s, 每次续期),
// 会话期内 WndProc 丢弃**物理**鼠标消息(imgui事件队列后入者胜 + 后端 focused
// 时 GetCursorPos 兜底 → 机主鼠标一动就覆盖注入序列, 注入点击命中/焦点建立失效,
// 监督终验 T2/T3 FAIL 根因)。注入消息在 lParam bit32 打标记放行,
// GET_X/Y_LPARAM 只用低32位不受影响。实现=editor_rpc.cpp, 消费方=main_dx11 WndProc。
void rpcInputSessionBegin(long long holdMs);
bool rpcInputSessionActive();
bool rpcInputMsgTagged(long long lParam);   // 注入消息标记(lParam bit32)识别

// GPU逐图层渲染: 编辑器模式下在GPU上按序渲染所有可见图层
// winX/winY/fboW/fboH = 当前FBO视口
// 由renderer.cpp调用, 替代CPU合成+单次renderMesh
// 返回true=已渲染; 蒙版/线框图层不参与像素合成(只限编辑范围), 全程GPU
// allowHold=false: 导出/交接帧等必须本帧立即产出合成的路径(跳过一步到位门控)
bool renderEditorLayers(int winX, int winY, int fboW, int fboH, bool allowHold = true);
// (#2983-R6) 重置一步到位呈现门控(enterEditor 会话入口调用)
void editorPresentGateReset();

// GPU调光调色: 在renderEditorLayers之前调用, 确保bg层GPU纹理已应用调色
void editorAutoBackup();
// (#2678) 每帧推进异步操作(备份回读/PNG收尾/笔画回读) — 主循环调用
void editorPollAsyncOps();
void editorPollPendingStrokes();
// (#2678) 阻塞冲刷在飞笔画回读(undo/保存/退出编辑器前调用; ≤1次GPU拷贝时长)
void editorFlushPendingStrokeReadbacks();
// (#2849) 曲线蒙版GPU光栅化的CPU副本(eraseMask/选区)异步回读: 每帧推进/
// modal前置冲刷 — 实现在editor_paint.cpp
void editorPollCurveMaskReadbacks();
void editorFlushCurveMaskReadbacks();
// 参数变化时持久化到fcc.json
void editorPreRenderAdjust();

// GPU调色后bg->pixels与GPU纹理不同步, 调用此函数回读同步 (在save/composite前调用)
void editorSyncGpuPixels();

// ---- GPU高质量重采样 (#2531 画布缩放原图) ----
// Lanczos3可分离重采样+抗振铃钳制, 预乘alpha正确处理; 纯GPU实现
// (上传→水平pass序列→垂直pass序列→readback; 缩小方向渐进减半,单pass比≤2)
// src: 源像素(RGBA8 straight alpha / 单字节mask)
// 返回: 1=成功(out已填充) 0=GPU shader未就绪(已kick后台编译,稍后重试)
//       -1=硬失败(后端缺失/纹理创建失败/参数非法)
int editorGpuResizeRGBA(const uint8_t* src, int sw, int sh,
                        int dw, int dh, std::vector<uint8_t>& out);
// 单通道mask版: 值经R通道重采样(r=g=b=v,a=255, 无预乘), 输出1字节/像素
int editorGpuResizeMask(const uint8_t* src, int sw, int sh,
                        int dw, int dh, std::vector<uint8_t>& out);

// 编辑器专用简单四边形网格 (4顶点6索引, 替代512×512物理变形网格)
// 编辑器渲染的是平面2D图层, 不需要物理变形网格的26万顶点开销
extern render::MeshHandle g_editorMesh;
void initEditorMesh();
void releaseEditorMesh();

// (#2830) 曲线层合并(src曲线并入dst, mergeDown曲线分支同款; editor.cpp)
void editorMergeCurveLayers(Layer* dst, const Layer* src);

// 编辑器曲线模式 (editor_ui.cpp 实现, editor.cpp 调用)
// 进入/退出时切换曲线数据到编辑器独立集
void editorEnterCurveMode();
void editorExitCurveMode();

// GPU反色光标: 在ImGui渲染后调用, 在backbuffer上GPU反色绘制光标
// 光标状态由handleCanvasInteraction设置, 此函数读取并绘制
struct EditorCursorState {
    bool active = false;       // 是否显示光标
    float sx = 0, sy = 0;      // 屏幕坐标
    float radius = 0;          // 屏幕像素半径(最小1px)
    int shape = 0;             // 0=圆形 1=斜条 2=喷枪 3=粉笔
    double drawT = 0;          // 最后一次实际绘制时刻(platformGetTime), env诊断跟随滞后用
    double moveT = 0;          // 最后一次光标坐标被更新时刻(鼠标消息驱动)
    unsigned long long drawCount = 0;  // 累计绘制帧数(env算光标上屏率)
    bool painted = false;      // 上一次绘制是否真正落到上屏目标(未上屏则须让出系统箭头)
    bool canvasHover = false;  // 鼠标位于编辑画布区(无论工具): 无环时必须有可见光标
    // (#14072-5) 强制显示系统箭头: 绑定线框模式画布区无ImGui窗口, ImGui后端
    // 会把OS光标隐藏(None) — 不强制箭头则GPU环(已抑制)与鼠标箭头双双消失
    bool arrowWanted = false;
};
extern EditorCursorState g_cursorState;
void drawEditorCursorGPU();
// (#2678风主令·终版) GPU统一光标: 硬件光标机制已删除(驱动乱码/换代方块/尺寸
// 上限三重不可靠); WM_SETCURSOR按editorGpuCursorHidesArrow隐藏箭头防双光标
bool editorGpuCursorHidesArrow();    // GPU环绘制期应隐藏系统箭头
bool editorArrowForced();            // (#14072-5) 强制显示系统箭头(绑定线框模式)
void editorUpdateBrushCursorFrame(); // GPU统一光标帧钩子(箭头恢复转换)
/// 画布按住操作中(画笔涂描/橡皮/渐变拖动/选区框选) — 主循环解除帧率上限，光标跟手
bool editorCanvasInteracting();
/// 光标显示且近期(250ms内)有鼠标移动 — 主循环据此解除帧率上限，反色光标逐鼠标消息跟手
bool editorCursorFollowing();

} // namespace editor
