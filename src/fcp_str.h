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
// (#2778) 解析fcc_curves锚点串 → 锚点集(归一化坐标)+isRect/inverted标志
// 格式: [R:][I:][O:]x1,y1;x2,y2;...|x3,y3;... (R=矩形线框, I=反相,
// O=非闭合曲线 #2820)
// 编辑器加载与看图侧渲染共用(同一解析口径); outIsOpen 可空(#2820前调用点)
// A2(#2859): outStyleToks 可空 — 每条有效曲线的尾随样式token(无token="",
// 无效曲线被丢弃时其token同步丢弃保持对齐)
void parseFccCurvesAttr(const std::string& curvesStr,
                        std::vector<std::vector<std::pair<float,float>>>& outAnchors,
                        std::vector<char>& outIsRect,
                        std::vector<char>& outIsInverted,
                        std::vector<char>* outIsOpen = nullptr,
                        std::vector<std::string>* outStyleToks = nullptr,
                        std::vector<std::vector<float>>* outPressure = nullptr);

} // namespace fcp
