#pragma once
// ============================================================================
// svg_anim.h — SMIL/CSS 动画解析与求值核心 (#3042 #15385 SVG动画S3)
//
// 纯 std 零重依赖(仿 svg_geom 口径), 供解码(image_decoder)/看图(renderer)/
// 编辑(editor)/导出(editorBuildSvgDocument)四链共用。数据模型:
//   Track = 一条 animate/animateTransform/set 轨道 或 一条 CSS animation 绑定
//   (@keyframes 展开为同一张 values/keyTimes 表); 求值按文档时间 t 驱动。
// 时间语义(SMIL 1.0/SMIL Animation, CSS animation 对齐):
//   begin/end/dur/repeatCount(N/-1=indefinite)/repeatDur/fill(freeze)/
//   calcMode(linear/discrete/spline/paced)/keyTimes/keySplines/
//   additive(replace/sum)/accumulate; CSS: direction(normal/alternate/
//   reverse/alternate-reverse)/fill-mode(backwards/both)。
// 目标解析: targetId(href/父id) + targetCurves(解码时按 包含→id→祖先组
// 解析出的曲线索引表, 经 T token "#fccanim" 注释行随 fcc 载体往返)。
// ============================================================================
#include <cstdint>
#include <string>
#include <vector>

namespace svganim {

// 关键帧(归一化 t∈[0,1] + 原文值 + 段插值参数)
struct Key {
    float t = 0.f;                            // keyTime 归一化
    std::string value;                        // 原文值(颜色/数字/transform参数表)
    float spline[4] = {0.f, 0.f, 1.f, 1.f};   // keySplines(本段→下一段的缓动)
    int calcMode = 0;                         // 0=linear 1=discrete 2=spline 3=paced
};

// 动画轨道(与 image_decoder.h Phase A AnimTrack 同构, S3 扩展求值字段)
struct Track {
    std::string targetId;         // href 目标 id(空=内嵌/父级/文档序合成)
    std::string attribute;        // attributeName; animateTransform=类型名
    float dur = 0.f;              // 简单持续秒(0=无效轨道)
    float begin = 0.f;            // 起始偏移秒
    float end = -1.f;             // 结束秒(-1=未设)
    int repeatCount = 1;          // 1=默认 N=次数 -1=indefinite
    float repeatDur = 0.f;        // 重复总时长(0=未设)
    int additive = 0;             // 0=replace 1=sum 2=base
    bool freeze = false;          // fill="freeze"
    bool accumulate = false;      // accumulate="sum"
    bool toAnim = false;          // to-only 动画(相对基础值插值, applyTarget 按 base+进度)
    int cssDir = 0;               // CSS direction: 0=normal 1=alternate 2=reverse 3=alternate-reverse
    bool cssBackwards = false;    // CSS fill-mode backwards/both(t<begin 显示首帧)
    bool isCss = false;           // CSS @keyframes 来源(导出重生成用 CSS 语法)
    bool edited = false;          // (#3042) UI 编辑过(载体/导出重生成SMIL, rawXml 失效)
    std::vector<Key> keys;        // values/from+to(+by) 归一化关键帧表
    std::string rawXml;           // SMIL元素原文 / CSS轨道=合成SMIL串(fcc载体往返)
    std::string cssName;          // CSS @keyframes 名(isCss 轨道; 导出重生成定位)
    std::vector<int> targetCurves;// (#3042) 解码期解析的目标曲线索引(空=未解析/无目标)
    std::string hostElem;         // (#3065) 内嵌轨道的宿主元素原文(精确配对用,
                                   // 同值多轨道子串匹配歧义→全曲线命中→物化倍增)
    // (#3158) transform 物化域修正: nanosvg 把自身+祖先 transform 烘焙进基础锚点
    // (pts=p·selfT·ancestor·S, selfT最内层先应用, S=viewBox 缩放)。SMIL transform
    // 动画作用于宿主局部坐标系: replace=selfT 替换、sum=selfT 后叠加 → 画布域矩阵
    //   M_c = hostL⁻¹·M·hostR,  hostL=(replace?selfT:I)·A, hostR=A, A=ancestor·S
    // (祖先共轭把旋转/缩放搬运到元素中心; 均匀缩放下退化数值平移/旋转中心域搬运)。
    // 多轨复合为逐轨近似(单轨场景精确 — 宿主链错位与 replace 基础 transform 双修正)。
    bool hasDom = false;
    float hostL[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};
    float hostR[6] = {1.f, 0.f, 0.f, 1.f, 0.f, 0.f};
    // (#3158) 几何属性轨道(d/x/y/width/height/rx/ry/cx/cy/r/x1/x2/y1/y2/points)
    // 的关键帧锚点物化: 解码期把每关键帧宿主元素(替换属性值)经微型 SVG 解析为
    // 子路径锚点表(画布 px 域, 与基础锚点同域), 求值期在表间插值替换曲线锚点。
    // geoKeys[关键帧][子路径][2N flat xy]; 空=非几何轨道或物化失败(保基础值)。
    std::vector<std::vector<std::vector<float>>> geoKeys;
    // geoSubOf 与 targetCurves 平行: 该目标曲线对应的子路径号(-1=未标定/不应用)。
    std::vector<int> geoSubOf;
    // (#3332) animateMotion 轨道: path 属性运动路径 + rotate(auto/数值角)。
    // isMotion → applyTarget 走 motion 分支: trackTiming→弧长插值→translate·rotate
    // 矩阵, 与 transform 轨同域修正/累积管线。motionPts/motionCum=解析期构建的
    // 扁平化折线+累计弧长表(求值按弧长分数插值; paced=等速即弧长参数化)。
    bool isMotion = false;
    std::string motionPath;         // path 属性原文(mpath 子引用不支持)
    int motionRotateMode = 0;       // 0=无 1=auto(切线角) 2=数值角(度)
    float motionRotateDeg = 0.f;
    std::vector<float> motionPts;   // 扁平化折线 flat xy(路径局部域)
    std::vector<float> motionCum;   // 各点累计弧长(与 motionPts/2 平行)
    float motionLen = 0.f;          // 总弧长(0=无效路径)
    // (#3363) JS 组级 transform 合成轨: 目标=组后代叶曲线并集(组id非叶id)。
    // perCurve 登记插队首 = 求值序先于叶轨(DOM 层级序: 叶矩阵右乘组矩阵) —
    // 与脚本 setAttribute 顺序无关(属性按 DOM 结构复合, 非到达序)。仅JS合成轨
    // 置位, SMIL 轨恒默认(false)。
    bool jsGroupXf = false;
};

// ── SMIL 解析 ──
// XML 元素属性提取(引号/空白容错, 与 image_decoder svgExtractAttr 同口径)
bool extractAttr(const std::string& body, const char* key, std::string& out);
// 时间值: "1.5s"/"1500ms"/"1.5"/"MM:SS.mmm"; event/sync 基值不支持返回 false
bool parseTimeVal(const std::string& s, float& outSec);
// SMIL 元素原文 → Track(rawXml/targetId/attributeName/dur/begin/end/repeatCount/
// repeatDur/additive/accumulate/fill/values/from+to/keyTimes/keySplines/calcMode)。
// href=#id 或 parentId(父容器/宿主元素 id)取一为 target; set=单值离散轨道。
Track parseSmilTrack(const std::string& raw, const std::string& href,
                     const std::string& parentId);
// 从一段元素原文中提取子级 animate/animateTransform/set 轨道(shape 内嵌动画)。
// parentId 传入宿主元素 id(轨道 targetId 缺省=父)。
void extractEmbeddedTracks(const std::string& elemRaw, const std::string& parentId,
                           std::vector<Track>& out);

// ── CSS animation 子解析器 ──
// SVG 文本内 <style> 体 → @keyframes 规则 + animation 绑定 → Track 表
// (attribute=动画属性名; cssDir/cssBackwards/isCss 置位; rawXml=@keyframes 原文)。
// 选择器支持: .class / tag / 内联 style 属性 animation 简写与长属性。
// targetId=匹配元素 id(无 id 则空, 目标由 targetCurves 解析期补齐)。
void parseCssAnimations(const std::string& svgText, std::vector<Track>& out);

// ── 求值 ──
// 值类型域: 颜色(straight RGBA)/数字/数字表(transform 参数)
struct Value {
    enum Kind { None = 0, Color, Num, NumList } kind = None;
    uint8_t col[4] = {0, 0, 0, 255};
    float num = 0.f;
    std::vector<float> nums;
};
bool parseColor(const std::string& s, uint8_t out[4]);          // #rgb/#rgba/#rrggbb(aa)/rgb()/rgba()/常见命名色
bool parseNums(const std::string& s, std::vector<float>& out); // "1,2,3" / "1 2" 容错
bool lerpValue(const Value& a, const Value& b, float u, Value& out);
// (#3067 F5) cubic-bezier(x1,y1,x2,y2)缓动: 输入时间比u→输出进度比(牛顿+二分
// 兜底); 求值器/FcpAnimPlayer像素插值(样条时间重整)共用同一实现。
float bezierEase(const float sp[4], float u);

// 轨道在文档时间 t 的活动值: false=非活跃(应用基础值)。SMIL 口径:
// t<begin 未激活(cssBackwards 例外) / 循环内 keyTimes+calcMode 插值 /
// paced=等速(段时长∝值距离) / 激活期外 freeze?末值:非活跃 / end 截止。
// outU=循环内进度(方向处理后, to-only 动画由调用方 base→value 插值用);
// outIter=已完成的重复轮数(accumulate 偏移用)。
bool evalTrack(const Track& tr, double t, Value& out, float* outU = nullptr,
               int* outIter = nullptr);

// (#3158) 几何轨道在文档时间 t 对目标曲线 curveIdx 的当前锚点表(画布 px 域,
// flat xy)。keyTimes/calcMode/discrete 语义同 interpAt; 表间结构不一致(子路径数
// 或点数变化)退化为离散帧切换。false=非几何轨道/无该曲线映射/物化缺失。
bool evalTrackGeo(const Track& tr, double t, int curveIdx, std::vector<float>& outPts);

// (#3332) motion 轨道求值: u∈[0,1] 弧长分数 → 路径点(px,py)+切线角(度)。
// false=路径无效/未构建。rotate=auto 用切线角, 数值角用 motionRotateDeg。
bool motionPointAt(const Track& tr, float u, float& px, float& py, float& tangentDeg);

// (#3158) transform 轨道域修正: m'=hostL⁻¹·m·hostR(行向量)。宿主局部域动画
// 矩阵 → 画布锚点域(基础锚点含祖先+自身 transform 烘焙)。恒等时原样返回。
void xformDomAdjust(const float hostL[6], const float hostR[6],
                    const float m[6], float out[6]);

// transform 轨道值→2D仿射(translate/scale/rotate(cx,cy)/skewX/skewY)
// values 每关键帧可为 "tx,ty" 等参数表; additive/accumulate 由调用方按矩阵合成。
bool trackToMatrix(const Track& tr, const Value& v, float out[6]);

// (#3363交互) transform 函数列表串 → 仿射(applyTarget 同解析: translate/scale/
// rotate(a[,cx,cy])/skewX/skewY/matrix 序列左乘; 供宿主命中测试与渲染同矩阵语义)。
bool parseXformMatrix(const std::string& list, float out[6]);

// 单目标(曲线)的动画合成结果: 逐轨道求值→属性分派(后者覆盖/transform累积)
struct Overrides {
    bool fillSet = false;    uint8_t fill[4] = {0, 0, 0, 255};
    bool strokeSet = false;  uint8_t stroke[4] = {255, 255, 255, 255};
    bool fillOpSet = false;  float fillOp = 1.f;
    bool strokeOpSet = false; float strokeOp = 1.f;
    bool opSet = false;      float op = 1.f;
    bool widthSet = false;   float width = 1.f;
    bool dashOffSet = false; float dashOff = 0.f;
    bool xformSet = false;   float xform[6] = {1, 0, 0, 1, 0, 0};  // 仿射累积(additive)
    // (#3065 F4) 渐变填充双轨(帧差异 fill-g1/fill-g2)与端点轨(fill-gpos):
    // 渐变素材( gc1≠gc2)的帧间填充色变化逐端插值, 不经 fill 单值纯色覆盖
    bool fillG1Set = false;  uint8_t fillG1[4] = {0, 0, 0, 255};
    bool fillG2Set = false;  uint8_t fillG2[4] = {0, 0, 0, 255};
    bool fillGposSet = false; float fillGpos[4] = {0, 0, 1, 1};    // gx1,gy1,gx2,gy2
    // (#3358) feTurbulence 噪声频率轨(水面涟漪): attributeName="baseFrequency"
    // 的 animate 轨求值结果 → 毛绒位移噪声频率(与静态提取同口径:
    // 单值×2 / 两分量 a+b, 见 svgScanFilterFur #3208)
    bool furFreqSet = false; float furFreq = 0.f;
    // (#3390) feDisplacementMap 位移强度轨(JS setAttribute('scale',v)): 毛绒
    // 抖动幅度 — furScaleSet=false=无轨(维持静态口径)。
    bool furScaleSet = false; float furScale = 0.f;
    // (#3363) display 显隐轨(JS setAttribute('display',v)): discrete 显/隐开关。
    // 值域=数值串("none"→"0"/其余→"1", svgJsDrive 预转换; SMIL set/animate
    // display 数值同分支)。displaySet=false=无轨(维持基础可见态, 零回归)。
    bool displaySet = false;
    bool display = true;
};
// 基础值(调用方从曲线当前样式+原文属性提取; to-only/additive/accumulate 相对基准)
struct Base {
    uint8_t fill[4] = {0, 0, 0, 0};      // 填充色 RGBA(alpha=fill-opacity×opacity 链)
    uint8_t stroke[4] = {255, 255, 255, 255};   // 边线 RGB(alpha=stroke-opacity)
    float fillOp = 1.f;                  // 原文 fill-opacity(1=未设)
    float strokeOp = 1.f;                // 原文 stroke-opacity(1=未设)
    float op = 1.f;                      // 原文元素 opacity(1=未设)
    float width = 0.f;                   // 当前描边宽(画布px)
    float dashOff = 0.f;                 // 当前 dashoffset
    float xform[6] = {1, 0, 0, 1, 0, 0}; // 当前(基础)仿射
    float furFreq = 0.f;                 // (#3358) 当前毛绒噪声频率(静态提取口径)
    float furScale = 0.f;                // (#3390) feDisplacementMap位移强度(静态提取口径)
};
// 按轨道文档序求值合成(只消费 displayable 属性, transform 逐轨乘入 xform;
// to-only=base→值按进度插值; additive/accumulate transform 矩阵合成)
void applyTarget(const std::vector<const Track*>& tracks, double t,
                 const Base& base, Overrides& ovr);

// ── 显示应用(看图/编辑共用唯一实现) ──
// 曲线显示样式最小面(调用方与自身 VectorStyle 双向映射; alpha 链语义:
// fillA=fill-opacity×shape-opacity, strokeOp=stroke-opacity×shape-opacity)
struct StyleIO {
    uint8_t gc1[4] = {0, 0, 0, 255};      // 填充起色
    uint8_t gc2[4] = {0, 0, 0, 255};      // 填充止色
    uint8_t lineRGB[3] = {255, 255, 255}; // 边线色(dab alpha=opacity)
    float strokeOp = 1.f;                 // 边线不透明度(含 shape opacity)
    float size = 0.f;                     // dab 宽(画布px)
    float dashOff = 0.f;
    uint8_t stopCol[64] = {};             // 填充stop RGBA(≤16, alpha同步乘子应用)
    float stopPos[16] = {};               // (#3065) 填充stop offset(渐变双轨中间插值用)
    int nstops = 0, snstops = 0;
    bool gradFill = false;
    float gpos[4] = {0.f, 0.f, 1.f, 1.f}; // (#3065) 渐变端点 gx1,gy1,gx2,gy2(归一)
    float furFreq = 0.f;                 // (#3358) 毛绒噪声频率(调用方载入静态值,
                                        // furFreqSet 轨覆盖后回读; 单值×2/两分量a+b)
    float furScale = 0.f;               // (#3390) feDisplacementMap位移强度(调用方载入
                                        // 静态值, furScaleSet 轨覆盖后回读)
};
// srcXml 原生 opacity 系基础值(fill-opacity/stroke-opacity/opacity, 未设=1)
void baseFromXml(const std::string& srcXml, Base& b);
// overrides → 样式覆盖(颜色替换/opacity链除权乘算/宽度/dashoffset; transform
// 由调用方按 ovr.xform 处理锚点与线宽缩放)。返回 true=样式有变化。
bool applyOverridesToStyle(const Overrides& ovr, const Base& base, StyleIO& st);

// ── fcc 载体 T token ──
// 轨道 → SMIL 元素串重生成(编辑后 rawXml 失效时的权威载体/导出注入; animateTransform
// 还原 type, additive/accumulate/freeze/end/repeatDur/repeatCount/keyTimes/keySplines/
// calcMode 全字段保真)。CSS 轨道=合成 animate 串。
std::string synthSmilElement(const Track& tr);
// (#3085 F11-问题2) SMIL 中 calcMode="paced" **仅 animateMotion 合法**; 写进
// animate/animateTransform/animateColor(stop-color) = 非法值 → 播放器退化处理
// (animateColor 默认 calcMode=discrete) → 「等速插值变成离散跳变」(风主#15482)。
// 导出/载体串一律预折算: linear + 等速等价 keyTimes(段时长∝相邻值距离, 与求值器
// paced 同口径 valueDistance; 归一化首0末1, 零距离段时长0, 全零=按帧等分)。
std::vector<float> pacedToLinearTimes(const std::vector<Key>& keys);
// 文档级动画载荷(各轨道原文/重生成串逐行 + "#fccanim" 映射注释)编解码。
std::string encodeAnimPayload(const std::vector<Track>& tracks);
// 解析载荷(轨道 raw 逐条 + 映射回填 targetCurves); 返回轨道表
std::vector<Track> decodeAnimPayload(const std::string& payload);
// 从 fcc_curves 串中提取 T token 载荷(parseFccCurvesAttr 对 T 透明)
std::string extractAnimToken(const std::string& curvesStr);
// (#3363) 从 fcc_curves 串中提取 'J' token 载荷(内嵌JS: JSON {"e":元素快照,
// "s":[脚本]}; parseFccCurvesAttr 对 J 透明, 与 T 同口径)。空=无JS。
std::string extractJsToken(const std::string& curvesStr);

// ── (#3390) JS几何工具: path d 串展平 + SVG transform 解析(仿nanosvg口径) ──
// d串→扁平(x,y)折线(M/L/H/V/C/S/Q/T/A/Z全语法, 贝塞尔定步细分16段), 用户单位
// 直出; false=解析失败。供 d-geo 合成轨(腿形变)/动态元素光栅化用。
bool svgFlattenPathD(const std::string& d, std::vector<float>& outPts);
// 仿射单位/复合/解析: 约定同nanosvg(t={a,b,c,d,e,f}, x'=a*x+c*y+e);
// svgXfMul(m,s): m=m∘s — "先m后s"(列向量复合), 与nsvg__xformMultiply逐位同式;
// svgParseXform: matrix/translate/scale/rotate([,cx,cy])/skewX/skewY多算子串。
void svgXfIdentity(float* t);
void svgXfMul(float* t, const float* s);
// (#3390) 2x3仿射求逆(det退化返回false, out=恒等): O_live∘O_static⁻¹锚点
// 空间校正(静态transform已烘焙入锚点, JS变换按DOM语义整体替换静态值)。
bool svgXfInvert(float* out, const float* m);
bool svgParseXform(float* out, const std::string& str);

// 轨道表规范哈希(编辑检测: 与导入快照比对)
uint64_t tracksSignature(const std::vector<Track>& tracks);

// ── 看图侧 SVG 动画文档时钟(渲染线程 set, 主循环推进) ──
double docTime();                    // 当前文档时间(秒)
void advanceClock(double dt);        // 主循环推进(激活时)
void resetClock();                   // 换文档/重播归零
void setActive(uint64_t docKey, bool hasTracks);  // overlay 解析后置位(键=内容签名)
bool active();                       // 当前文档含可显示轨道(键一致才有效)
uint64_t activeKey();
void deactivate();                   // (#3405) 切换文档: 从内存销毁动画上下文(面板判定立即失效)
// (#3085 F11) 矢量帧动画时钟控制(看图控制面板适配器路由): 暂停/倍速作用于
// advanceClock, setDocTime=seek; registerFrameAnim 由统一链装载时登记一轮时长
// (Σ帧时长)与各帧起始时刻, 供 duration/position/stepFrame 使用。换文档时
// setActive 归零时钟并恢复播放。
void setDocTime(double t);
void setPaused(bool x);
bool paused();
void setSpeed(double s);
double speed();
void registerFrameAnim(double duration, const std::vector<double>& frameTimes);
bool hasFrameAnim();
double frameAnimDuration();
const std::vector<double>& frameAnimTimes();
// (#3282) SMIL/CSS 动画一轮时长(看图控制面板进度/seek; 0=无/未登记)
void setSmilDuration(double d);
double smilDuration();

} // namespace svganim
