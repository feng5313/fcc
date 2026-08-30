#pragma once
// ============================================================================
// sway_recog_gpu.h — #1694 v10 树林/草地物理数据识别 (纯 GPU Compute Shader)
//
// 风主指令: 完全重写识别代码, 用 GPU Compute Shader; 物理数据=曲线
//   (树干1条 / 树冠封闭1条 / 垂柳枝条带宽度 / 草茎叶带宽度), 匹配像素轮廓
//
// 本模块职责: CPU 仅做 IO (图片下采样/mask上传) + CS 调度 + 结果回读 +
//   数值一致性校验 (本环境禁止 vision → 用可审计的数值证据替代多模态比对)
//   + JSON/叠加图导出
//
// 管线见 res/shaders/sway/cs_recog_a.hlsl / cs_recog_b.hlsl 头注释
// ============================================================================
#ifdef FCC_USE_DX11

#include <cstdint>
#include <string>
#include <vector>
#include <d3d11.h>

namespace swayrecog {

constexpr int kWorkRes = 1024;   // 识别工作分辨率 (需 maskMres×4)
constexpr int kMaxEntitiesSlot = 1024;
constexpr int kMaxCurves = 6144;
constexpr int kMaxCurvePts = (1 << 20);

/// 植株类型 (与 ps_sway.hlsl B.w 打包一致: B.w = 16*槽位 + type)
enum PlantType {
    PT_Pine = 0, PT_Willow = 1, PT_Broadleaf = 2, PT_Shrub = 3,
    PT_GrassLong = 4, PT_GrassShort = 5, PT_Reed = 6, PT_Clover = 7,
};
const char* plantTypeName(int t);

/// 植株实体 (兼容 dx11_sway 上传 / ps_sway.hlsl A·B 表语义)
struct Entity {
    float cx = 0, cy = 0;        // 质心 (UV)
    float rootX = 0, rootY = 0;  // 根锚
    float vTop = 0;              // 冠顶 v
    float crownV = 0;            // 冠底界 (干/冠分界)
    float radius = 0;            // 水平半宽 (UV)
    float areaF = 0;             // 面积 (工作格)
    bool isForest = false;
    int type = 0;                // PlantType
    float trunkX = 0, trunkTop = 0;   // 干轴/干顶 (干=根锚柱)
    // 诊断特征 (GPU 分类依据, 校验用)
    float coneT = 1, fill = 0, meanL = 0, meanYell = 0;
};

/// 线条 (ps_sway lineBuf 兼容: halfW 符号编码槽位)
struct SwayLine { float x, yRoot, yTop, halfW; bool isForest; };

/// 曲线种类
enum CurveKind { CK_Trunk = 0, CK_Crown = 1, CK_WillowBranch = 2, CK_Blade = 3 };
const char* curveKindName(int k);

/// 三次贝塞尔段 (#8104: 物理数据 = 贝塞尔曲线): P0 → (C1,C2) → P1
struct BezSeg {
    float x0, y0, cx1, cy1, cx2, cy2, x1, y1;
};

/// 物理数据曲线 (UV 坐标; 平行数组)
struct Curve {
    int kind = 0;                // CurveKind
    int species = 0;             // PlantType
    bool isForest = false;
    bool closed = false;
    std::vector<float> u, v, halfW;
    // 贝塞尔样条 (最终物理数据; 折线经弧长均匀重采样 + Catmull-Rom 转换,
    //   C1 连续; closed 末段 P1 = 首段 P0)
    std::vector<BezSeg> bez;
    // 数值校验结果 (替代 vision 的可审计证据)
    float onMaskRatio = 1.0f;    // 中心线点落在 slot mask 内的比例
    float coverRatio = 0.0f;     // 树冠: 多边形内部 mask 覆盖率
    float areaRatio = 0.0f;      // 树冠: 多边形面积 / 实体mask面积 (记录用)
    float leakRatio = 0.0f;      // 树冠: mask 植被漏包率 (植被点在多边形外)
    float rootSnap = 0.0f;       // 树干: 末端到实体根锚距离 (UV)
    float bezInRatio = 1.0f;     // 贝塞尔采样点在线框内比例 (#8104)
    float bezNearRatio = 1.0f;   // 贝塞尔采样点在线框内±2px 比例 (硬校验)
    bool ok = true;              // 全部硬校验通过
    std::string failReason;
    bool fromCpu = false;        // r27b: CPU 构造 (松树三角冠/干) — 跳过硬
                                 //   校验 (三角形边为几何先验, 不逐点贴mask)
    int rootRun = -1;            // v16: 草叶链头游程ID (同根=同一叶基; 仅
                                 //   CK_Blade 有效) — 同根分组方向聚类用
};

struct Result {
    std::vector<Entity> entities;
    std::vector<SwayLine> lines;         // 树干/草茎线条 (ps_sway 茎微弯用)
    std::vector<Curve> curves;           // 物理数据曲线
    int candCount = 0, seedF = 0, seedG = 0;
    int chainF = 0, chainG = 0;          // 游程链数
    int tipF = 0, tipG = 0;              // r25: 叶尖数 (无子段, GPU 提取)
    float msGpu = 0, msTotal = 0;
    int validationFails = 0;
    std::string failSummary;             // 失败明细 (前若干条)
    std::string statsLine;               // 单行统计 (log 用)
};

/// 全 GPU 识别 (一次性; 阻塞回读). maskF/G: mres² R8, 可为 null (槽关闭).
/// mres 必须 = 256 (工作格 1024 = 4×mask). 失败返回 false (log 已输出).
bool recognize(ID3D11Device* dev, ID3D11DeviceContext* ctx,
               const uint8_t* px, int pw, int ph,
               const uint8_t* maskF, const uint8_t* maskG, int mres,
               Result& out);

/// 物理数据 JSON 导出 (实体+曲线+校验指标)
bool exportJson(const Result& r, const char* imagePath, const char* outPath);

/// 叠加图导出: 曲线画在原图上 (树冠=深绿封笔, 树干=棕, 柳枝/草叶=亮绿)
/// grid=true 时叠加 10% 淡网格 (vision 审计坐标参考)
bool exportOverlay(const Result& r, const uint8_t* px, int pw, int ph,
                   const char* outPath, bool grid = false);

/// 预编译全部 CS 入口到磁盘 shader cache (无需设备)
int precompileShaders();

/// 诊断: JFA 标签域可视化 dump 路径 (null=关闭; selftest 审计用)
void setDiagLabelPath(const char* path);

/// 释放缓存的 GPU 资源 (设备销毁前/后)
void shutdown();

} // namespace swayrecog
#endif // FCC_USE_DX11
