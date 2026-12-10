#pragma once
// ============================================================================
// fcp_str.h — FCP 纯字符串编解码（fcc_curves 锚点串 / fcc_vstyle 样式串）
//
// 从 fcp_format.h 拆出（#2859 P5）：纯 std 逻辑零重依赖，实现位于
// compat.cpp（编入 fcc.exe/lua插件/单测——与 image_meta 依赖隔离同理），
// 供 tests/compat 直测；fcp_format.h 经本头向既有消费者重导出。
// ============================================================================
#include <string>
#include <utility>
#include <vector>

namespace fcp {

// (#2820/#13997) 每线框矢量样式(中立结构, 编辑器与看图侧共用; 颜色含alpha通道)
// (#2830) 边线参数结构同画笔参数: size/hardness/opacity/color/shape
struct FcpVectorStyle {
    float size = 20.f;                                  // 边线大小(画布像素直径 0~100)
    float hardness = 0.8f;                              // 硬度0~1
    float opacity = 1.f;                                // 透明度0~1
    int shape = 0;                                      // 笔刷形状(BrushShape枚举)
    int fill = 0;                                       // 1=渐变填充启用
    unsigned char line[4] = {255,255,255,255};          // 边线颜色
    unsigned char c1[4] = {255,255,255,255};            // 渐变起始色
    unsigned char c2[4] = {0,0,0,255};                  // 渐变终止色
    float p[4] = {0.f,0.f,1.f,1.f};                     // 渐变控制点(画布归一化 x1,y1,x2,y2)
    int mode = 0;                                       // 渐变模式(#2858): 0=线性 1=径向 2=角度
    int prSz = 1;                                       // (#14519) 压感调制半径开关(1=开, 缺省兼容旧档)
    int prOp = 0;                                       // (#14519) 压感调制不透明度开关

    // SVG 语义旁路(#3037 #15372): SVG 原生 paint 属性完整保真。
    // fcc 主模型(Catmull-Rom+画笔+双端渐变)为可编辑降级口径; 本组字段保存
    // SVG 导入原值, 渲染近似显示、导出 SVG 时无损还原。svg=0 = 非 SVG 来源
    // (fcc 自绘曲线, 导出沿用 round cap/join 固定口径)。开发阶段无需旧档兼容。
    int   svg = 0;                                      // 1=SVG来源(以下旁路字段有效); A4段12按位编码: bit1=sibling
    int   sibling = 0;                                  // (#3037) 与前一条曲线同源(shape填充+描边拆分, srcXml在首条)
    int   fillRule = 0;                                 // 0=nonzero 1=evenodd(nanosvg NSVGfillRule)
    int   cap = 0;                                      // stroke-linecap: 0=butt 1=round 2=square
    int   join = 0;                                     // stroke-linejoin: 0=miter 1=round 2=bevel
    float miter = 4.f;                                  // stroke-miterlimit(SVG默认4)
    int   paintOrder = 0;                               // nanosvg NSVGpaintOrder 位域(0=fill->stroke)
    int   spread = 0;                                   // gradient spreadMethod: 0=pad 1=reflect 2=repeat
    float fx = -1e30f, fy = -1e30f;                     // 径向渐变焦点(画布归一化坐标; 哨兵=无=圆心)
    static const int kMaxStops = 16;                    // 旁路stop上限(超出等距采样保留首尾)
    int   nstops = 0;                                   // 填充渐变stop数(>2才含c1/c2双端之外的信息)
    float stopPos[kMaxStops] = {};                      // stop offset升序
    unsigned char stopCol[4 * kMaxStops] = {};          // RGBA straight(已含shape opacity), 每stop4字节
    int   snstops = 0;                                  // 描边渐变stop数(>0=描边为渐变,渲染降级均值色)
    float sstopPos[kMaxStops] = {};                     // 描边渐变stop offset升序
    unsigned char sstopCol[4 * kMaxStops] = {};         // 描边渐变RGBA straight
    float sgx[4] = {0.f,0.f,1.f,1.f};                   // 描边渐变端点(归一化 x0,y0,x1,y1)
    int   smode = 0;                                    // 描边渐变模式: 0=线性 1=径向
    int   dashCount = 0;                                // stroke-dasharray段数(0=实线, <=8同nanosvg)
    float dashOff = 0.f;                                // stroke-dashoffset(按周期归一化非负)
    float dash[8] = {};                                 // dash段长(画布px, 已含transform缩放)
    float glowSigma = 0.f;                              // (#3182④) feGaussianBlur辉光σ(画布px; 段26; 0=无辉光)
    float furScale = 0.f;                               // (#3182①) feDisplacementMap scale毛绒振幅(画布px; 段27; 0=无)
    float furFreq = 0.f;                                // (#3182①) feTurbulence baseFrequency(周期/px; 段28)
    int   furOct = 2;                                   // (#3196) feTurbulence numOctaves(段29; 缺省2; fractalNoise频谱层数)
    // (#3199) feDropShadow组投影(段30; 组级filter解析)。shadowSigma>0=有投影;
    // shadowGroup=所属投影组实例id(svgPreScanShapes容器帧槽位, 匿名组也有唯
    // 一id), 同id曲线集合=组员(SVG文档序连续); shadowCol含flood-opacity。
    float shadowSigma = 0.f;                            // feDropShadow stdDeviation(画布px; 0=无)
    float shadowDx = 0.f, shadowDy = 0.f;               // 阴影偏移(画布px; 序列化+8编码负数, ','转义'-'冲突)
    unsigned char shadowCol[4] = {0,0,0,0};             // flood-color×flood-opacity(straight RGBA)
    int   shadowGroup = 0;                              // 投影组实例id(0=非投影组成员)
    int   furSeed = 0;                                  // (#3199) feTurbulence seed(段31; SVG缺省0; 旧硬编码7=fur滤镜值)
};

// 解析fcc_vstyle串 → 每线框样式(与fcc_curves曲线一一对应, 缺项取默认)
// 格式: size;hard;op;shape;fill;r,g,b,a;c1,r,g,b,a;c2,r,g,b,a;x1,y1,x2,y2;mode  |下一条
void parseFccVStyleAttr(const std::string& s, std::vector<FcpVectorStyle>& out);
// 单条样式→串(保存侧)
std::string formatFccVStyle(const FcpVectorStyle& st);
// A2(#2859) 样式token — "S"+formatFccVStyle转义(';'→'_'且','→'-'，串内无
// 负数/下划线故无损)——作为曲线段尾随token内嵌fcc_curves：
//   · 无逗号 → 旧版parseFccCurvesAttr静默跳过该token不产坏点(零兼容破坏)
//   · 双写fcc_vstyle属性保持旧版位置配对正确(旧版重存也不丢样式)
//   · 新读者token优先逐曲线携带(配对依赖消除)，缺token回退位置配对(旧档)
std::string encodeVStyleToken(const FcpVectorStyle& st);
bool decodeVStyleToken(const std::string& tok, FcpVectorStyle& out);

// SVG原始元素旁路token('D'前缀+百分编码) — 曲线段尾随, 存(#3037 #15372)
// <path d>/<rect>/<circle>等元素原文; 未编辑时导出逐字节还原(SVG对等转换)。
// prefix='T' = 文档级载荷(如独立SMIL动画原文串), 解析器按前缀分派捕获。
std::string encodeSvgSrcToken(const std::string& xml, char prefix = 'D');
bool decodeSvgSrcToken(const std::string& tok, std::string& outXml);

// (#2778) 解析fcc_curves锚点串 → 锚点集(归一化坐标)+isRect/inverted标志
// 格式: [R:][I:][O:]x1,y1;x2,y2;...|x3,y3;... (R=矩形线框, I=反相,
// O=非闭合曲线 #2820)
// 编辑器加载与看图侧渲染共用(同一解析口径); outIsOpen 可空(#2820前调用点)
// A2(#2859): outStyleToks 可空 — 每条有效曲线的尾随样式token(无token="",
// 无效曲线被丢弃时其token同步丢弃保持对齐)
// (#3037): outSvgSrc 可空 — 每条曲线的D旁路token(SVG原始元素串, 无token="")
void parseFccCurvesAttr(const std::string& curvesStr,
                        std::vector<std::vector<std::pair<float,float>>>& outAnchors,
                        std::vector<char>& outIsRect,
                        std::vector<char>& outIsInverted,
                        std::vector<char>* outIsOpen = nullptr,
                        std::vector<std::string>* outStyleToks = nullptr,
                        std::vector<std::vector<float>>* outPressure = nullptr,
                        std::vector<std::string>* outSvgSrc = nullptr);

} // namespace fcp
