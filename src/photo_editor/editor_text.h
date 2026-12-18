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
    std::string fontPath;               // 字体文件路径(.ttf/.ttc; 空=解析兜底)
    int fontFace = 0;                   // (#2983) TTC 内字面序号(fontPath 的伴生,
                                        // 纯 .ttf 恒 0)。fontPath/fontFace 均为
                                        // fontFamily 的派生解析产物, 不参与量化签名
    std::string fontFamily;             // 家族名(显示/选择用)
    float fontSizePx = 20.f;            // 字号(画布像素)
    int italic = 0, bold = 0;           // 字形(斜体)/粗细开关
    int weight = 400;                   // 100..900
    // (#2983-R5) 排版参数(面板可调; 参与量化签名=参数改动即"已编辑")
    float letterSpacingPx = 0.f;        // 字距: 每字符推进追加(px, 可负)
    float lineHeightMul = 1.25f;        // 行距: 自动换行行高=字号×此值
    int wrapMode = 0;                   // 换行: 0=按框宽自动换行 1=不换行(溢出延伸)
    bool noWrapNext = false;            // (#16190) 瞬态: 尾部键入/粘贴一次排版不换行(框自动加长)
    int textAlign = 0;                  // 对齐: 0=左 1=居中 2=右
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
    // (#2983) 提取项首字符 origin 锚(PDF 文本矩阵原点: x=起笔, y=首行基线):
    // **相对提取框左上的偏移**(归一化): originDX=起笔x−框左, originDY=首行
    // 基线−框顶。排版按 (x+dx)*W / (y+dy)*H 定位: 未拖动时与 PDFium 原文逐
    // 像素对位(消灭 ascent 比例推算漂移), 拖动文本框时文字随框同步移动
    // (绝对锚会把文字钉死在 PDF 原点=拖动无变化)。序列化 ";OG:" 仍写绝对值
    // (x+dx, y+dy), 与插件 pdf_text_format 口径一致。负值=无(旧工程/新建项)
    // →回退推算。不参与量化签名(同 BT 模式)。
    float originDX = -1.f, originDY = -1.f;
    // (#2983-R6) 提取基线框(解析时快照 X/Y/W/H): 原文墨迹在 stratum 像素中的
    // 位置, 已编辑项挖洞定位用(拖动后 x/y 已变而旧墨在原框)。不序列化不参与签名
    float srcX0 = 0.f, srcY0 = 0.f, srcW0 = 0.f, srcH0 = 0.f;
};

// ---- fcc_textboxes 属性串编解码(与插件 pdf_text_format 兼容) ----
std::string encodeTextItemsAttr(const std::vector<TextItem>& items);
bool parseTextItemsAttr(const std::string& attr, std::vector<TextItem>& out);

// ---- 量化签名(坐标×1e4 取整; 与插件同构) ----
uint64_t textItemQuantHash(const TextItem& it);

// (#2983-R8) 渲染墨迹未变(渲染侧专用, 写回/序列化仍用 textItemUnedited):
// 未编辑, 或与基线文本仅"尾部空白"差异(尾部空格/制表/换行不产生墨迹 — 风主
// #15251 验收口径: 文本框尾部加空格渲染必须完全不变)。layerStratumKeep/
// bakeTextItems/挖洞三处共用, 保证 keep 集不变→stratum不重请求→像素逐位不动。
bool textItemInkUnedited(const TextItem& b);
uint64_t textItemsQuantHash(const std::vector<TextItem>& items);
// 未编辑判定: 提取基线签名未变且无排版产物
bool textItemUnedited(const TextItem& it);

// ---- 排版: 按框宽自动换行(\n 强制), 填 it.lines(画布像素坐标)
// (#2952 R1) 提取项(srcRuns 非空)且 text==baseText 且无 \n → 单行不重排
// (GDI 量宽不得截断 PDF 原文行); 编辑后按原框宽 w + 原字号重排
// canvasW/H=画布像素尺寸; 返回行数
int layoutTextItem(TextItem& it, int canvasW, int canvasH);

// (#3287) 框尺寸贴合排版结果: w=最长行宽, h=行数×行距(bakeTextItems 排版后调用)
void fitTextItemBox(TextItem& it, int canvasW, int canvasH);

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
// clear=false: 保留 rgba 已有像素(text 叠加其上 — SVG 动态 shapes+text 共缓冲)。
void bakeTextItems(std::vector<TextItem>& items, uint8_t* rgba, int W, int H,
                   const std::vector<int>* bgApplied = nullptr, bool clear = true);

// (#2983) FT 权威字面解析结果: (字体文件路径, TTC 字面序号; 纯 ttf 恒 0)
struct FontFaceRef { std::string path; int index = 0; };

// (#2983) 家族名 → 字体文件+字面(FT 权威校验): 数据源=字体注册表(HKLM/HKCU
// Fonts 键, 文件路径权威, 不经 GDI 家族匹配), 候选名=基名(剥 PDF 子集前缀/样式
// 词)+中英别名+粗/斜变体名; 每个候选 (文件, face) 用 FreeType 校验: family_name
// 匹配 + 字面粗体位(style_name/BOLD 旗标)与请求一致 — msyh 与 msyhbd 的
// family_name 同为 "Microsoft YaHei", 只能靠字面粗体位区分。
// 根因背景: 本机 GDI CreateFontW("Microsoft YaHei", FW_NORMAL) 实际配到
// msyhbd.ttc 的 Bold 字面且 GetFontData 返回剥 TTC 头的错位数据(FT 加载必败)
// → 旧 resolveBakedFontFile 落盘毒数据 → 烘焙静默回退 GDI 光栅 Bold 字形
// = "编辑后非粗体变粗体"。一切 GDI 选面路径因此废除。
// 失败返回 path 为空(调用方走 gsInit 兜底链)。结果缓存。
FontFaceRef ftResolveFontFace(const std::string& family, int wantWeight, bool italic);

// 字体文件是否含内嵌位图 strike(如 SimSun 12/14/16px): UI 字体加载据此决定是否启用
// imgui_freetype 的 Bitmap 标志(该标志同时把定尺寸改为 NOMINAL, 对无 strike 字体会使
// ascent+descent 大于字号 → 文字整体下坠出框)。
bool ftHasBitmapStrikes(const std::string& path, int index);

// (#2983) fontPath 可用性校验(FT 可加载 + family 匹配 + 粗体位一致): 清洗
// 历史工程属性串里携带的 GDI 毒数据(剥头错位/字面错配), 不可用由调用方重解析。
bool fontPathUsable(const std::string& path, int faceIndex,
                    const std::string& family, int wantWeight, bool italic);

} // namespace fccedit
