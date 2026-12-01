// editor_text.h — (#2947) 文本图层宿主侧数据模型 + 编解码 + 排版 + 像素烘焙
// 与插件 D:\work\fcc-plugin-pdf\src\pdf_text_format.h **逐字节兼容**(fcc_textboxes
// 属性串同构) — 提取(插件)→编辑(宿主)→写回(插件)无损闭环。
// 无 imgui/font_registry 依赖(可独立编译测试); 字体路径解析在 UI 接线处做。
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace fccedit {

// 原 PDF 文本对象溯源(插件提取基线): objIndex=顶层z序, hash=run量化签名
struct TextRunSrc {
    int objIndex = -1;
    uint64_t hash = 0;
};

// 排版结果一行(画布像素; x=行首左端, y=首字符基线)
struct TextLine {
    float x = 0, y = 0;
    std::string text;   // UTF-8 单行
};

// 文本框(图层内一个可编辑项)
struct TextItem {
    float x = 0, y = 0, w = 0, h = 0;   // 归一化 [0,1](y 向下, 画布坐标系)
    std::string text;                   // UTF-8(可含 \n 强制换行)
    std::string fontPath;               // 字体文件路径(纯 .ttf 优先; 空=默认)
    std::string fontFamily;             // 家族名(显示/选择用)
    float fontSizePx = 20.f;            // 字号(画布像素)
    int italic = 0, bold = 0;           // 字形(斜体)/粗细开关
    int weight = 400;                   // 100..900
    uint8_t color[4] = {0, 0, 0, 255};

    // 文字特效
    float shadowAngleDeg = 0.f;         // 阴影方向(度, 画布顺时针)
    float shadowDistPx = 0.f;           // 阴影位移(像素)
    uint8_t shadowColor[4] = {0, 0, 0, 128};
    float outlineWidthPx = 0.f;         // 加边宽度(像素, 0=无)
    uint8_t outlineColor[4] = {0, 0, 0, 255};

    // 3D 化预留: 行主序 4x4 变换 + 材质槽(当前渲染忽略)
    float transform[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    int materialSlot = -1;

    std::vector<TextRunSrc> srcRuns;    // 空 = 用户新建
    std::vector<TextLine> lines;        // 排版结果(写回重建/渲染用)
    uint64_t originHash = 0;            // 提取时刻内容签名(未编辑判定)
    std::string baseText;               // (#2952 R1) 提取基线文本: text==baseText
                                        // 且无 \n ⇒ 单行不重排(GDI 量宽不得截断
                                        // PDF 原文行=消灭莫名换行); 序列化 BT,
                                        // 不参与量化签名/插件写回判定
};

// ---- fcc_textboxes 属性串编解码(与插件 pdf_text_format 兼容) ----
std::string encodeTextItemsAttr(const std::vector<TextItem>& items);
bool parseTextItemsAttr(const std::string& attr, std::vector<TextItem>& out);

// ---- 量化签名(坐标×1e4 取整; 与插件同构) ----
uint64_t textItemQuantHash(const TextItem& it);
uint64_t textItemsQuantHash(const std::vector<TextItem>& items);
// 未编辑判定: 提取基线签名未变且无排版产物
bool textItemUnedited(const TextItem& it);

// ---- 排版: 按框宽自动换行(\n 强制), 填 it.lines(画布像素坐标)
// (#2952 R1) 提取项(srcRuns 非空)且 text==baseText 且无 \n → 单行不重排
// (GDI 量宽不得截断 PDF 原文行); 编辑后按原框宽 w + 原字号重排
// canvasW/H=画布像素尺寸; 返回行数
int layoutTextItem(TextItem& it, int canvasW, int canvasH);

// (#2952 R1) 首行基线(画布像素): 提取项按 PDF ink bbox(y=墨顶, h=墨高)×
// 字体 ascent/(ascent+descent) 比例还原; 新建项 y + 0.8em(与排版同源)
float textItemBaselinePx(const TextItem& it, int canvasH);

// ---- (#2951) 行内前缀测宽: 同款 GDI 字体(makeItemFont)量 UTF-8 前缀宽
// (光标定位用, 与排版/烘焙字形链路一致); it.fontSizePx=字号
float textItemMeasureWidth(const TextItem& it, const std::string& utf8Prefix);

// ---- 像素烘焙: 一个 item → RGBA8 直插画布(CPU 合成, 含阴影/加边特效)
// rgba=画布缓冲(W*H*4, straight alpha); 复用 renderTextToLayer 的 GDI 字形思路
// 但 CPU 合成以支持特效(阴影/描边无法单pass GPU 文字直写)。
void bakeTextItem(uint8_t* rgba, int W, int H, const TextItem& it);

// ---- 整层文本: 缓冲清零后逐项排版+烘焙(W*H*4 RGBA8 straight alpha)
// (#2952 R4 单一显示谓词状态机) 烘焙项 = 用户新建项(srcRuns 空) ∪ 已编辑提取项
// (签名偏离基线) ∪ "背景已删但项回到未编辑态"的过渡项(bgApplied 含其 objIndex,
// undo 期防文字消失)。未编辑提取项不烘焙: 原文由背景层 PDFium 同源渲染
// (与看图逐像素一致, 不许重排)。写回不受影响(boxes 全量序列化)。
void bakeTextItems(std::vector<TextItem>& items, uint8_t* rgba, int W, int H,
                   const std::vector<int>* bgApplied = nullptr);

// base64(编码兼容件)
std::string b64Encode(const void* data, size_t len);
bool b64Decode(const std::string& s, std::string& out);

} // namespace fccedit
