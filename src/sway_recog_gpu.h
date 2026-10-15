#pragma once
// ============================================================================
// sway_recog_gpu.h — 树林/草地物理数据识别 (纯贝塞尔曲线直算)
//
// 直接根据【线框贝塞尔曲线】计算, 完全不分析像素!
//   线框有多少个上部凸起 → 就输出多少个树冠/草丛/草叶 (一一对应, 无过滤)!
//
//   树 (Forest): 每个上部凸起 → 椭圆形树冠 (顶点=峰点; 尖峰/弧峰统一
//     椭圆拟合); 凸起竖直中线 = 树干 (纯黄贝塞尔)
//   草 (Grass): 完全以线框上部凸起为标准 — 物理数据上弧精确跟随凸起弧线
//     (纯绿封闭贝塞尔曲线; 禁止简单三角形/椭圆), 从凸起两端垂直向下补齐
//     到线框底 + 底边闭合。尖部自动精确匹配; 斜凸出 → 斜草丛/叶 (弧线
//     天然跟随凸出方向); 弧线交点=谷分隔 → 相邻物理数据禁重叠
//     (丛/叶同构, 仅物种标签 tuft-tri/tuft-arc/blade 区分)
//
// 输入 = 线框经 Catmull-Rom 采样的多边形 (与渲染采样一致, 归一化 UV);
// 输出 = Entity/Curve(贝塞尔)/SwayLine。无 D3D 依赖, selftest 可 headless。
// ============================================================================
#include <cstdint>
#include <string>
#include <vector>

namespace swayrecog {

/// 二维向量 (避免引入 imgui 依赖)
struct Vec2 { float x = 0, y = 0; };

/// 渲染 mask 槽栅格化分辨率 (ps_sway mask/边缘渐隐用; 识别已不依赖 mask)
constexpr int kMaskRes = 512;
constexpr int kMaxEntitiesSlot = 1024;

/// 植株类型 (与 ps_sway.hlsl B.w 打包一致: B.w = 16*槽位 + type)
///   树: 全部 PT_Broadleaf 椭圆冠 (PT_Pine 仅保留枚举值兼容 GPU 打包,
///     识别不再输出); 草: 三角丛/半椭圆丛/窄条叶
enum PlantType {
    PT_Pine = 0,            // (保留枚举值兼容, 识别不再输出)
    PT_Broadleaf = 2,       // 树 — 椭圆形树冠 (唯一树冠形状)
    PT_GrassTuftTri = 4,    // 草 — 三角形草丛
    PT_GrassTuftArc = 5,    // 草 — 半椭圆草丛
    PT_GrassBlade = 6,      // 草 — 窄条草叶/草茎
};

const char* plantTypeName(int t);
const char* curveKindName(int k);

/// 识别参数 (config.h 可配置 — recog* 字段; selftest 可自定义)
struct RecogParams {
    float minDepth = 0.006f;   // 最小凸起深度 (UV, 相对线框高) — 去锚点抖动
    float bladeMaxW = 0.01f;   // 窄条判定: 宽 (UV) ≤ 此值 → 草叶
    float bladeMinDepth = 0.01f; // 草叶最小凸起深 (UV)
    float ellCrownV = 0.55f;   // 椭圆树冠底 = 中心v + 此值×短半轴 (出界时压到底)
    float rootSkewMax = 1.0f;  // 草根水平偏移上限 (×凸起宽) — 斜丛/叶中轴对齐凸出方向
    float trunkTopRatio = 0.55f; // 树干黄线顶 = peakV + 此值×(rootY−peakV)
    float envRes = 2048.0f;    // 上包络分箱分辨率 (2048: 亚箱峰插值误差≤0.5px@5120)
};

/// 草地线框参数 (#2223): 草高(占线框高比例, 大草→绕根摆动/小草→风浪+波长∝草高)
/// 与 grassPolys 一一对应 (per-线框; 实体从属源曲线继承此参数)
struct GrassPolyParams {
    float height = 0.2f;     // 草高 0~1 (默认0.2)
    float hardness = 0.8f;   // 硬度 0~1 (默认0.8, 大草弯曲小/小草波幅小)
};

/// 植株实体 (兼容 dx11_sway 上传 / ps_sway.hlsl A·B 表语义)
///   GPU 编码: A.x=cx, A.y=rootY, A.z=radius, A.w=vTop
///             B.x=trunkX, B.y=crownV, B.z=面积, B.w=16*槽位+type
///   树: cx=凸起FWHM中心, trunkX=树冠中心x (=椭圆中心=峰点x — 椭圆对称
///       天然对齐树冠中心; 竖直干轴, 摆动支点)
///   草: cx=底边中点 (弧线跟随轮廓向下补齐矩形底 — 摆动支点/归属根),
///       trunkX=顶点 x (=凸起峰点; 横波斜中轴 lerp 目标)
struct Entity {
    float cx = 0, cy = 0;        // 质心/草底锚 (UV; 语义见上)
    float rootX = 0, rootY = 0;  // 根锚 (线框底部; rootX=底部锚x)
    float vTop = 0;              // 冠顶 v (=凸起峰点, 恒精确匹配)
    float crownV = 0;            // 冠底界 (干/冠分界; 椭圆=peakV+2b)
    float radius = 0;            // 水平半宽 (UV; 椭圆=水平半轴 a)
    float areaF = 0;             // 面积 (UV² × 1e4 归一量级)
    bool isForest = false;
    int type = 0;                // PlantType
    float trunkX = 0, trunkTop = 0;   // 顶轴 x (树=干轴/草=丛顶·叶梢 x)
    float baseV = 0;             // 凸起基线 v (三角/椭圆的弦)
    float grassW = 0;            // 草丛全宽 (UV; 草波动波长/波幅基准)
    // 草地属性参数 (#2223, per-源曲线继承; 树林实体不消费保持默认)
    float grassH = 0.2f;         // 草高 (0~1, 默认0.2)
    float hardness = 0.8f;       // 硬度 (0~1, 默认0.8)
};

/// 线条 (ps_sway lineBuf 兼容: halfW 符号编码槽位 >0=forest)
struct SwayLine { float x, yRoot, yTop, halfW; bool isForest; };

/// 曲线种类
enum CurveKind {
    CK_Trunk = 0,          // 树干 (纯黄贝塞尔)
    CK_Crown = 1,          // 树冠 (纯绿闭合: 椭圆形)
    CK_WillowBranch = 2,   // (废弃, 保留枚举值兼容)
    CK_Blade = 3,          // 草叶/草茎 (纯绿贝塞尔)
    CK_Tuft = 4,           // 草丛 (纯绿闭合: 三角形/半椭圆)
};

/// 三次贝塞尔段: P0 → (C1,C2) → P1
struct BezSeg {
    float x0, y0, cx1, cy1, cx2, cy2, x1, y1;
};

/// 物理数据曲线 (UV 坐标)
struct Curve {
    int kind = 0;                // CurveKind
    int species = 0;             // PlantType
    bool isForest = false;
    bool closed = false;
    std::vector<float> u, v;     // 折线中心线 (UV; 草叶含 halfW)
    std::vector<float> halfW;    // 草叶宽度 (UV 半宽; 其余为空)
    std::vector<BezSeg> bez;     // 贝塞尔样条 (最终物理数据)
    float rU = 0, rV = 0;        // 根锚 (草叶显示摆动支点; 底边中点/线框底)
};

struct Result {
    std::vector<Entity> entities;
    std::vector<SwayLine> lines;         // 树干/草茎线条 (ps_sway 茎微弯用)
    std::vector<Curve> curves;           // 物理数据曲线
    int segTotal = 0;                    // 凸起段总数 (= 实体数, 一一对应)
    int nArcF = 0;                       // 树: 椭圆冠数
    int nTriG = 0, nArcG = 0, nBladeG = 0; // 草: 三角丛/半椭圆丛/草叶
    float msTotal = 0;
    std::string statsLine;               // 单行统计 (log 用)
};

/// 纯贝塞尔识别: 每条线框的采样多边形 (UV, Catmull-Rom 闭合采样) →
/// 上包络 → 凸起 (波峰=实体, 一一对应) → 分类+几何补齐 → 物理数据。
/// forestPolys/grassPolys 可为空 (槽关闭)。grassParams 与 grassPolys 一一对应
/// (#2223 草高/硬度; 空=全部默认)。失败返回 false。
bool recognize(const std::vector<std::vector<Vec2>>& forestPolys,
               const std::vector<std::vector<Vec2>>& grassPolys,
               Result& out, const RecogParams& rp = RecogParams{},
               const std::vector<GrassPolyParams>& grassParams = {});

/// 物理数据 JSON 导出 (实体+曲线+统计)
bool exportJson(const Result& r, const char* imagePath, const char* outPath);

/// 叠加图导出: 物理数据画在原图上 (树干=纯黄, 树冠/草丛/草叶=纯绿)
bool exportOverlay(const Result& r, const uint8_t* px, int pw, int ph,
                   const char* outPath);

/// 线框多边形可视化 (诊断: 树=红, 草=蓝)
bool exportPolys(const std::vector<std::vector<Vec2>>& forestPolys,
                 const std::vector<std::vector<Vec2>>& grassPolys,
                 const uint8_t* px, int pw, int ph, const char* outPath);

} // namespace swayrecog
