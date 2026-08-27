// ============================================================================
// dx11_sway.cpp — #1694 树林/草地 随风摆动 v8 (DX11 纯GPU后处理)
//
// v8: 单株实体分割+树种/草种分类(#8053) — 种子泛洪(本槽竖条纹+绿优势局部
// 极小补种) → 亮度-绿度相似度区域生长 → 逐行宽度表 → 冠/干分界crownV +
// 类型判别(松/柳/阔叶/灌木, 长叶/短叶/芦苇/苜蓿) → A/B双StructuredBuffer
// GPU按类型参数弹簧摆动(干稳冠摇, 根部固定, 双实体权重插值=边界柔拉伸).
// 大范围波浪只调制实体摆角(包络), 不直接位移像素. 风源=微风/声浪(#1652).
//
// 坐标约定 (与 dx11_ripples 同一空间): mask = 图片 UV [0,1]²
// ============================================================================
#ifdef FCC_USE_DX11

#include "dx11_sway.h"
#include "dx11_context.h"
#include "adaptive_quality.h"   // #7817 特效级别=无 → 摆动全禁
#include "fx_curve_mask.h"
#include "curve.h"              // hasWindSwayCurves, g_overlay
#include "texture_cache.h"      // g_pixelCache (线条检测读图像亮度)
#include "viewer.h"
#include "config.h"             // v6: windFrequency/windForceMax 图片独立参数(#8034)
#include "log.h"
#include "platform_time.h"
#include "shader_manager.h"     // #1632: shader 外部化+热重载

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#include <d3dcompiler.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

extern ViewerState g_viewer;

namespace dx11sway {
namespace {

// 图片显示矩形 (DX 像素) — 与 fxcurvemask / ripples 同一公式
struct ImageXform {
    float cx = 0, cy = 0, dw = 1, dh = 1, cosR = 1, sinR = 0;
    bool ok = false;
};

ImageXform makeImageXform() {
    ImageXform m;
    if (!g_viewer.dimsLoaded || g_viewer.baseW < 1.0f || g_viewer.baseH < 1.0f)
        return m;
    float sx = (float)g_dx11.width /
               (float)(g_viewer.screenW > 0 ? g_viewer.screenW : 1);
    float sy = (float)g_dx11.height /
               (float)(g_viewer.screenH > 0 ? g_viewer.screenH : 1);
    m.cx = (g_viewer.screenW * 0.5f + g_viewer.offsetX) * sx;
    m.cy = (g_viewer.screenH * 0.5f + g_viewer.offsetY) * sy;
    m.dw = (std::max)(1.0f, g_viewer.baseW * g_viewer.scale * sx);
    m.dh = (std::max)(1.0f, g_viewer.baseH * g_viewer.scale * sy);
    float rad = g_viewer.rotation * 3.14159265f / 180.0f;
    m.cosR = cosf(rad);
    m.sinR = sinf(rad);
    m.ok = true;
    return m;
}

// #1632: shader 外部化 — 源码见 res/shaders/sway/ps_sway.hlsl
static const char* kPSSway() { return shaderMgr::getSource("sway/ps_sway.hlsl", "sway"); }

// cbuffer 布局 — 必须与 ps_sway.hlsl 严格一致 (8×float4 = 128 字节)
struct CBSway {
    float r0[4];   // xy=imageCenter, zw=imageDisp
    float r1[4];   // xy=cosSin, z=useMask, w=time
    float r2[4];   // xy=screenSize, zw=windDir
    float r3[4];   // x=windAmp, y=turbAmp, z=gustAmp, w=实体数
    float r4[4];   // xy=forestBoundsMin, zw=forestBoundsMax
    float r5[4];   // xy=grassBoundsMin, zw=grassBoundsMax
    float r6[4];   // x=forestBend, y=grassBend, z=stemThresh, w=线条数
    float r7[4];   // x=waveLen(1/UV), y=waveSpd, zw=保留
};
static_assert(sizeof(CBSway) == 128, "CBSway must be 128 bytes for DX11 cbuffer");

// ============================================================================
// 线条识别 (CPU, 一次性 — mask签名或图片变化时重算)
// ============================================================================
// 线条: x=中心u, y=根v(mask内该列茎的最低点=最大v), z=顶v(最小v), w=半宽u
// #8036 槽位打包进 halfW 符号: >0=forest, <0=grass (GPU abs解码宽度)
struct SwayLine { float x, yRoot, yTop, halfW; bool isForest; };

// 高度场: 全mask每列 根→顶归一 (根0→顶1), 256×256 RG8 (R=forest G=grass)
// — v3: 整片 mask 都参与 h²杠杆摆动, 不再只有线条附近窄带
constexpr int kHeightRes = 256;
struct HeightField {
    std::vector<uint8_t> data;    // 256*256*2
    bool valid = false;
};
HeightField s_height;

// 线条识别状态 (识别触发条件: 图片/mask签名变化)
struct LineDetectState {
    std::vector<SwayLine> lines;      // 识别出的线条
    std::string image;                // 识别时的图片
    size_t forestSig = 0;             // mask签名
    size_t grassSig = 0;
    int imgW = 0, imgH = 0;           // 参与识别的像素尺寸
    bool valid = false;
    int64_t lastMs = 0;
};
LineDetectState s_detect;

// 高度场生成: 每 mask 列扫描 cpuData → 覆盖范围 [vLo(顶), vHi(根)],
// h=(vHi-v)/span 归一写入 RG8 (线性空间, 采样时 255→1). 列间±2平滑.
static void buildHeightField() {
    s_height.data.assign((size_t)kHeightRes * kHeightRes * 2, 0);
    for (auto slot : { fxcurvemask::Slot::Forest, fxcurvemask::Slot::Grass }) {
        const uint8_t* maskCpu = fxcurvemask::cpuData(slot);
        int mres = fxcurvemask::resolution(slot);
        if (!maskCpu || mres < 8) continue;
        int ch = (slot == fxcurvemask::Slot::Forest) ? 0 : 1;
        for (int x = 0; x < kHeightRes; x++) {
            // 列 mask 覆盖 v 范围
            float vLo = 1e9f, vHi = -1e9f;
            for (int y = 0; y < mres; y++) {
                if (maskCpu[(size_t)y * mres + (x * mres) / kHeightRes] >= 128) {
                    float v = (y + 0.5f) / (float)mres;
                    if (v < vLo) vLo = v;
                    if (v > vHi) vHi = v;
                }
            }
            if (vHi <= vLo) continue;
            float span = (vHi - vLo);
            for (int y = 0; y < kHeightRes; y++) {
                float v = (y + 0.5f) / (float)kHeightRes;
                float h = (vHi - v) / span;         // 根0 → 顶1
                if (h < 0) h = 0;
                if (h > 1) h = 1;
                // 列向轻平滑: 相邻2列平均防茎边缘锯齿 → 在写入时与邻列叠加
                size_t idx = ((size_t)y * kHeightRes + x) * 2 + ch;
                s_height.data[idx] = (uint8_t)(h * 255.0f + 0.5f);
            }
        }
    }
    // 列间横向平滑 (半径1, 单次盒滤波 — 保根顶结构, 去单列尖刺)
    std::vector<uint8_t> tmp = s_height.data;
    for (int y = 0; y < kHeightRes; y++)
        for (int x = 0; x < kHeightRes; x++)
            for (int ch = 0; ch < 2; ch++) {
                int s = 0, n = 0;
                for (int dx = -1; dx <= 1; dx++) {
                    int xx = x + dx;
                    if (xx < 0 || xx >= kHeightRes) continue;
                    s += tmp[((size_t)y * kHeightRes + xx) * 2 + ch];
                    n++;
                }
                s_height.data[((size_t)y * kHeightRes + x) * 2 + ch] =
                    (uint8_t)(s / n);
            }
    s_height.valid = true;
    // 诊断: 非零高度占比+均值 (空场=h全0 → GPU位移全零无效果)
    size_t nzF = 0, nzG = 0;
    float sumF = 0.0f, sumG = 0.0f;
    for (size_t i = 0; i < (size_t)kHeightRes * kHeightRes; i++) {
        float f = s_height.data[i * 2] / 255.0f;
        float g = s_height.data[i * 2 + 1] / 255.0f;
        if (f > 0.02f) { nzF++; sumF += f; }
        if (g > 0.02f) { nzG++; sumG += g; }
    }
    size_t total = (size_t)kHeightRes * kHeightRes;
    dbgPrint("[摆动#1694] 高度场: forest %.1f%% (均值%.2f) grass %.1f%% (均值%.2f)\n",
             100.0 * nzF / total, nzF ? sumF / nzF : 0.0f,
             100.0 * nzG / total, nzG ? sumG / nzG : 0.0f);
}
// 亮度采样 (从 g_pixelCache 的 RGBA, 灰度)
static inline float pxLum(const uint8_t* rgba, int idx) {
    return 0.299f * rgba[idx * 4] + 0.587f * rgba[idx * 4 + 1] +
           0.114f * rgba[idx * 4 + 2];
}

// 单个 mask 槽的线条检测
// 原理 (离线验证于合成图+风主实图 03529_marronbells):
//   茎/干列的判别特征是【水平梯度】高 — 树干/草叶是竖细条纹, 左右边缘在
//   列内产生强水平梯度 |L(x+1)-L(x)|; 竖向梯度反而低(茎身均匀).
//   合成图验证: top20 水平梯度列 20/20 落在树干上.
//   真实照片梯度分布平滑无全局双峰 (合成图树干80 vs 冠层6 的绝对阈值失效)
//   → 用局部 z-score 自适应: score = (col - 邻域均值) / 邻域std,
//   离线验证 zThr=2.0 在风主图给出 forest 23+35 / grass 29 条合理线条.
// 候选列游程合并 → 线条 (x=游程中心, halfW=游程半宽+余量).
// yRoot/yTop = 该游程内 mask 覆盖的 v 范围 (茎的真实长度).
static void detectLinesForSlot(fxcurvemask::Slot slot, bool isForest,
                               const uint8_t* px, int pw, int ph,
                               std::vector<SwayLine>& out) {
    const uint8_t* maskCpu = fxcurvemask::cpuData(slot);
    int mres = fxcurvemask::resolution(slot);
    if (!maskCpu || mres < 8 || !px || pw < 8 || ph < 8) return;

    // 分析分辨率: 列数 NC (u), 行采样 NR (v)
    const int NC = mres * 2;
    const int NR = (std::min)(mres * 2, ph / 4 + 8);
    if (NC < 16 || NR < 4) return;

    std::vector<float> hDensity(NC, 0.0f);   // 逐列水平梯度密度
    std::vector<int> coverRows(NC, 0);
    std::vector<float> vMin(NC, 1e9f), vMax(NC, -1e9f);

    for (int ci = 0; ci < NC; ci++) {
        float u = (ci + 0.5f) / (float)NC;
        int mx = (int)(u * mres);
        if (mx < 0 || mx >= mres) continue;
        float gSum = 0.0f;
        int rows = 0;
        for (int ri = 0; ri < NR; ri++) {
            float v = (ri + 0.5f) / (float)NR;
            int my = (int)(v * mres);
            if (my < 0 || my >= mres) continue;
            if (maskCpu[(size_t)my * mres + mx] < 128) continue;  // mask外
            int ix = (int)(u * pw);
            int iy = (int)(v * ph);
            if (ix < 0 || ix + 1 >= pw || iy < 0 || iy >= ph) continue;
            float L0 = pxLum(px, iy * pw + ix);
            float L1 = pxLum(px, iy * pw + ix + 1);
            gSum += fabsf(L1 - L0);
            rows++;
            if (v < vMin[ci]) vMin[ci] = v;
            if (v > vMax[ci]) vMax[ci] = v;
        }
        coverRows[ci] = rows;
        hDensity[ci] = rows > 3 ? gSum / (float)rows : 0.0f;
    }

    // 局部 z-score: score = (col - 邻域均值) / (邻域std + ε)
    // 自适应真实照片的平滑梯度分布 (无全局双峰)
    std::vector<float> scores(NC, 0.0f);
    const int W = (std::max)(8, NC / 36);   // 邻域半宽 (~mres/18)
    for (int ci = 0; ci < NC; ci++) {
        float s = 0.0f, s2 = 0.0f;
        int n = 0;
        for (int cj = (std::max)(0, ci - W); cj <= (std::min)(NC - 1, ci + W); cj++) {
            if (cj == ci) continue;
            float v = hDensity[cj];
            s += v; s2 += v * v; n++;
        }
        if (n < 4) { scores[ci] = 0.0f; continue; }
        float mu = s / n;
        float var = s2 / n - mu * mu;
        float sd = (var > 0.0f) ? sqrtf(var) : 0.0f;
        scores[ci] = (hDensity[ci] - mu) / (sd + 0.15f);
    }

    // 阈值: z>2.0 (自适应); grass 用更低 (细草叶弱)
    const float zThr = isForest ? 2.0f : 1.7f;

    // 游程合并候选列
    int ci = 0;
    while (ci < NC) {
        if (scores[ci] > zThr && coverRows[ci] > 3) {
            int cj = ci;
            while (cj + 1 < NC && scores[cj + 1] > zThr * 0.6f && coverRows[cj + 1] > 3)
                cj++;
            SwayLine L;
            L.x = ((ci + cj) * 0.5f + 0.5f) / (float)NC;
            L.halfW = ((cj - ci + 1) * 0.5f) / (float)NC + 2.0f / (float)NC;
            L.isForest = isForest;   // #8036 槽位随行 (shader按符号过滤)
            float vLo = 1e9f, vHi = -1e9f;
            for (int ck = ci; ck <= cj; ck++) {
                if (vMin[ck] < vLo) vLo = vMin[ck];
                if (vMax[ck] > vHi) vHi = vMax[ck];
            }
            if (vHi > vLo) {
                L.yRoot = vHi;
                L.yTop = vLo;
                float minLen = isForest ? 0.06f : 0.015f;
                if (vHi - vLo >= minLen)
                    out.push_back(L);
            }
            ci = cj + 1;
        } else {
            ci++;
        }
    }
}

// 线条数上限 (StructuredBuffer 固定容量; 超出按显著性截断)
constexpr int kMaxLines = 512;

// ============================================================================
// v8 植株实体: 【图像内容单株分割 + 树种/草种分类 + 干/冠两级物理】
//   #8036 风主: 树草不绝对垂直, 识别树干/树冠边界形成物理数据
//   #8053 风主: 分树种(松/柳/阔叶/灌木)和草种(长叶/短叶/芦苇/苜蓿)分别识别
//
// 流程 (全部基于原图像素+mask, 无固定网格):
//   1) 种子 = 本槽竖条纹检测位置 + 残区绿优势局部极小补种
//   2) 亮度-颜色空间区域生长 (相似度泛洪) → 单株团块
//   3) 二遍扫描 lab → 每实体逐行[minX,maxX]宽度表:
//        crownV = 自底向上首个宽度≥45%峰宽行的v (冠/干分界):
//          松树冠落地→crownV≈root; 芦苇细茎→crownV远高于root(长茎段)
//   4) classifyPlant 按形态特征分型 (#8053):
//      树: 松树(暗色均匀针叶) 柳树(亮黄绿) 阔叶(大冠纹理杂) 灌木(低矮贴地)
//      草: 芦苇(高瘦茎明显) 苜蓿(致密圆团) 短叶草(贴地薄层) 长叶草(其余)
// 输出: 单株实体+类型 → GPU按类型查物理参数表摆动 (干部稳/冠部摇)
// ============================================================================
// #8053 植株类型 (GPU参数表索引, B.w=16*槽位+type 打包)
enum PlantType {
    PT_Pine = 0,        // 松树: 暗针叶, 窄高, 刚性缓摆
    PT_Willow = 1,      // 柳树: 亮黄绿垂枝, 柔韧大幅
    PT_Broadleaf = 2,   // 阔叶乔木: 圆形大冠, 冠层整体晃
    PT_Shrub = 3,       // 灌木: 低矮团丛, 小幅短颤
    PT_GrassLong = 4,   // 长叶草: 中高叶片, 飘摆
    PT_GrassShort = 5,  // 短叶草: 贴地薄层, 波纹掠过
    PT_Reed = 6,        // 芦苇: 高瘦茎+顶穗, 硬杆弹性回摆
    PT_Clover = 7,      // 苜蓿: 低矮致密团状叶, 轻颤
};
struct SwayEntity {
    float cx, cy;       // 质心 (UV)
    float rootX, rootY; // 根锚点
    float vTop;         // 冠顶
    float crownV;       // 冠底界 (干/冠分界 v: ≥crownV→冠区摇, 干区稳)
    float radius;       // 等效半径 UV
    float areaF;        // 面积(格)
    bool isForest;
    int type;           // PlantType
};
std::vector<SwayEntity> s_entities;
constexpr int kMaxEntities = 512;

static void buildEntitiesForSlot(fxcurvemask::Slot slot, bool isForest,
                                 const uint8_t* px, int pw, int ph) {
    const uint8_t* maskCpu = fxcurvemask::cpuData(slot);
    int mres = fxcurvemask::resolution(slot);
    if (!maskCpu || mres < 8 || !px || pw < 8 || ph < 8) return;

    // ── 工作分辨率: v7b 提升×4 (mres=256 → 1024²) — 单株树冠在5120原图约
    //    60~150px, 归到UV≈0.012~0.03, 需要工作格≤0.005 才能分辨单株间隙 ──
    const int W = mres * 4;
    const int H = mres * 4;
    const int maskScale = W / mres;   // 工作格→mask格缩放(=4)

    // luma 场 + 绿色优势场 + 黄度场 (#8053 柳树判别: 亮黄绿 r≫b)
    std::vector<float> lum((size_t)W * H);
    std::vector<float> green((size_t)W * H);   // green excess: g - max(r,b)
    std::vector<float> yell((size_t)W * H);    // yellowness: r - b
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            float fx = (x + 0.5f) / W * pw;
            float fy = (y + 0.5f) / H * ph;
            int ix = (int)fx, iy = (int)fy;
            if (ix >= pw - 1) ix = pw - 2;
            if (iy >= ph - 1) iy = ph - 2;
            if (ix < 0) ix = 0;
            if (iy < 0) iy = 0;
            float tx = fx - ix, ty = fy - iy;
            size_t i00 = iy * pw + ix;
            // 各通道双线性
            float ch[3] = {0, 0, 0};
            for (int cch = 0; cch < 3; cch++) {
                float a = px[i00 * 4 + cch];
                float b = px[(i00 + 1) * 4 + cch];
                float c = px[(i00 + pw) * 4 + cch];
                float d2 = px[(i00 + pw + 1) * 4 + cch];
                ch[cch] = a * (1 - tx) * (1 - ty) + b * tx * (1 - ty) +
                          c * (1 - tx) * ty + d2 * tx * ty;
            }
            lum[(size_t)y * W + x] =
                0.299f * ch[2] + 0.587f * ch[1] + 0.114f * ch[0]; // BGR内存序
            green[(size_t)y * W + x] =
                ch[1] - 0.5f * (ch[0] + ch[2]);                  // g-(r+b)/2
            yell[(size_t)y * W + x] = ch[2] - ch[0];             // r-b (BGR)
        }
    }

    // 蒙版采样函数 (mask→工作格)
    auto inMask = [&](int x, int y) {
        if (x < 0 || y < 0 || x >= W || y >= H) return false;
        return maskCpu[(size_t)(y / maskScale) * mres + (x / maskScale)] >= 128;
    };

    // ── 种子: 本槽竖条纹 + 残区补种 (v8: lines 已带槽位, 只取本槽的) ──
    std::vector<std::pair<int,int>> seeds;   // (工作格x,y)
    for (const auto& L : s_detect.lines) {
        if (L.isForest != isForest) continue;          // 只吃本槽线条
        int sx = (int)(L.x * W);
        bool mine = false;
        for (int y = 0; y < H && !mine; y++)
            if (inMask(sx, y)) { mine = true; break; }
        if (!mine) continue;
        int sy = (int)(((L.yRoot + L.yTop) * 0.5f) * H);
        seeds.emplace_back(sx, sy);
    }
    // 相邻重叠线条 → 单种子去重 (同一株树多列条纹只留一个)
    {
        std::vector<std::pair<int,int>> ded;
        for (const auto& s : seeds) {
            bool tooNear = false;
            for (const auto& d : ded) {
                int ddx = d.first - s.first, ddy = d.second - s.second;
                if (ddx * ddx + ddy * ddy <
                    (int)(0.008f * W) * (int)(0.008f * W)) { tooNear = true; break; }
            }
            if (!tooNear) ded.push_back(s);
        }
        seeds.swap(ded);
    }

    // ── 自动补种: 残区中【绿优势+偏暗】的局部极小 + 距已种≥dMin (内容驱动, 非网格) ──
    {
        // 单株间距: 树冠直径约 0.012~0.03 UV (v7c复检: 0.022过大致大团合并)
        const int dMin = isForest ? (int)(0.012f * W) : (int)(0.010f * W);
        float mean = 0, gmean = 0; int cnt = 0;
        for (int y = 0; y < H; y += 2)
            for (int x = 0; x < W; x += 2)
                if (inMask(x, y)) {
                    mean += lum[(size_t)y * W + x];
                    gmean += green[(size_t)y * W + x];
                    cnt++;
                }
        if (!cnt) return;
        mean /= cnt; gmean /= cnt;
        struct Cand { float dark; int x, y; };
        std::vector<Cand> cands;
        // 活植被判定: 绿优势绝对阈值 (排除暗岩石/倒影: 它们绿优势≈0或负)
        const float lthr = mean - 4.0f;
        const float gabs = isForest ? 10.0f : 14.0f;   // 绿优势绝对门槛
        for (int y = 1; y < H - 1; y++)
            for (int x = 1; x < W - 1; x++) {
                if (!inMask(x, y)) continue;
                size_t idx = (size_t)y * W + x;
                if (lum[idx] > lthr || green[idx] < gabs) continue;
                float v = lum[idx] + 0.5f * (gabs - green[idx]);  // 绿优势加权排序
                bool isMin = true;
                for (int dy = -2; dy <= 2 && isMin; dy++)
                    for (int dx = -2; dx <= 2; dx++) {
                        if (!dx && !dy) continue;
                        size_t nidx = (size_t)(y + dy) * W + x + dx;
                        if (!inMask(x + dx, y + dy)) continue;
                        // 5×5内更暗的绿植像素 → 不是种子中心
                        if (green[nidx] >= gabs &&
                            lum[nidx] < lum[idx]) { isMin = false; break; }
                    }
                if (isMin) cands.push_back({v, x, y});
            }
        std::sort(cands.begin(), cands.end(),
                  [](const Cand& a, const Cand& b) { return a.dark < b.dark; });
        // 非极大值抑制: 按 dark 排序后贪心选间距≥dMin 的种子(已实现于距离检查)
        for (const Cand& c : cands) {
            bool isFar = true;
            for (const auto& s : seeds) {
                int ddx = s.first - c.x, ddy = s.second - c.y;
                if (ddx * ddx + ddy * ddy < dMin * dMin) { isFar = false; break; }
            }
            if (isFar) seeds.emplace_back(c.x, c.y);
            if (seeds.size() >= kMaxEntities) break;
        }
    }

    if (seeds.empty()) return;

    // ── 区域生长: 多源并发BFS泛洪, 相似度 = |Δluma|与|Δgreen|双门槛 ──
    //   v7c复检修正: tau收紧(大团合并根因); 树冠内部luma差异典型<15
    const float tauL = isForest ? 14.0f : 24.0f;   // 亮度一致性门槛(收紧)
    const float tauG = isForest ? 12.0f : 26.0f;   // 绿优势一致性门槛
    std::vector<int> lab((size_t)W * H, -1);       // -1=未定, 否则实体id
    // #8053 分类特征累计: 亮度均值/方差 + 黄度 + 包围盒 + 顶最亮点(冠顶)
    struct Acc { long long area = 0; long long sx = 0, sy = 0;
                 float minV = 1e9f; int argmin = -1;
                 int maxY = -1; std::vector<int> bottomXs;
                 int minX = 1 << 30, maxX = -1, minY = 1 << 30;
                 double sumL = 0, sumL2 = 0, sumY = 0;
                 int labId = -1; };   // 原lab数组id (巨团分裂用)
    std::vector<Acc> accs;

    struct QI { short x, y; };
    std::vector<QI> bfs;
    size_t head = 0;
    for (size_t si = 0; si < seeds.size() && (int)accs.size() < kMaxEntities; si++) {
        int sx = seeds[si].first, sy = seeds[si].second;
        if (!inMask(sx, sy)) continue;
        if (lab[(size_t)sy * W + sx] >= 0) continue;   // 已被别的实体占
        int eid = (int)accs.size();
        accs.emplace_back();
        accs[eid].labId = eid;   // 巨团分裂反查lab用
        float seedL = lum[(size_t)sy * W + sx];
        float seedG = green[(size_t)sy * W + sx];
        // 种子格自身纳入统计 (v8修复: v7起种子格漏计, 空扩展时bbox反 intuition
        // → rowTabs resize 负长 → vector too long 每帧炸)
        {
            Acc& A0 = accs[eid];
            A0.area = 1; A0.sx = sx; A0.sy = sy;
            A0.sumL = seedL; A0.sumL2 = seedL * seedL;
            A0.sumY = yell[(size_t)sy * W + sx];
            A0.minX = A0.maxX = sx; A0.minY = A0.maxY = sy;
            A0.minV = seedL; A0.argmin = (int)((size_t)sy * W + sx);
            A0.bottomXs.push_back(sx);
        }
        lab[(size_t)sy * W + sx] = eid;
        bfs.push_back({(short)sx, (short)sy});
        while (head < bfs.size()) {
            QI q = bfs[head++];
            auto acc = [&](int nx, int ny) {
                if (nx < 0 || ny < 0 || nx >= W || ny >= H) return;
                size_t idx = (size_t)ny * W + nx;
                if (lab[idx] >= 0 || !inMask(nx, ny)) return;
                float dl = lum[idx] - seedL;
                float dg = green[idx] - seedG;
                if (dl * dl > tauL * tauL) return;         // 亮度相似=边界
                if (dg * dg > tauG * tauG) return;         // 绿度相似=边界
                lab[idx] = eid;
                Acc& A = accs[eid];
                A.area++; A.sx += nx; A.sy += ny;
                float l = lum[idx];
                A.sumL += l; A.sumL2 += l * l; A.sumY += yell[idx];
                if (l < A.minV) { A.minV = l; A.argmin = idx; }
                if (ny > A.maxY) { A.maxY = ny; A.bottomXs.clear(); }
                if (ny == A.maxY) A.bottomXs.push_back(nx);
                if (nx < A.minX) A.minX = nx;
                if (nx > A.maxX) A.maxX = nx;
                if (ny < A.minY) A.minY = ny;
                bfs.push_back({(short)nx, (short)ny});
            };
            acc(q.x + 1, q.y); acc(q.x - 1, q.y);
            acc(q.x, q.y + 1); acc(q.x, q.y - 1);
        }
    }

    // ── 二遍扫描: 每实体逐行宽度表 → crownV(冠/干分界) (#8036/#8053) ──
    // crownV = 自底向上首个 cnt≥45%峰宽 的行: 冠层宽(松冠落地≈root),
    //          茎段窄(芦苇crownV远高于root) — 干/冠物理分层基准
    {
        const int nE = (int)accs.size();
        struct RowSpan { int minX, maxX, cnt; };
        std::vector<std::vector<RowSpan>> rowTabs(nE);
        for (int e = 0; e < nE; e++) {
            if (accs[e].area <= 0 || accs[e].maxY < accs[e].minY) continue;
            rowTabs[e].resize(accs[e].maxY - accs[e].minY + 1,
                              {1 << 30, -(1 << 30), 0});
        }
        for (int y = 0; y < H; y++) {
            const int* lrow = &lab[(size_t)y * W];
            for (int x = 0; x < W; x++) {
                int e = lrow[x];
                if (e < 0) continue;
                RowSpan& R = rowTabs[e][y - accs[e].minY];
                if (x < R.minX) R.minX = x;
                if (x > R.maxX) R.maxX = x;
                R.cnt++;
            }
        }

        // 类型名 (json/log)
        static const char* kTypeName[8] = { "pine", "willow", "broadleaf",
            "shrub", "grass_long", "grass_short", "reed", "clover" };

        // ── 巨型团竖向分裂 (v8.1): 单种子吞下多棵交叠树冠 → 一个巨型连通域
        //    内部几十株同相摆动 = "整体移动"感残留. 按列占用剖面谷点切分成
        //    子株, 各子株重走 统计/分类/NMS. 谷=树冠间暗隙/背景透出带.
        //    返回: 子acc列表(含rowTabs); 无谷可切 → 空
        struct SubUnit { Acc acc; std::vector<RowSpan> rows; };
        auto splitVertical = [&](const Acc& A, int eid)
                -> std::vector<SubUnit> {
            std::vector<SubUnit> out;
            const int x0 = A.minX, x1 = A.maxX;
            if (x1 - x0 < 8) return out;
            // 列占用剖面
            std::vector<int> col((size_t)(x1 - x0 + 1), 0);
            for (int y = A.minY; y <= A.maxY; y++) {
                const int* lr = &lab[(size_t)y * W];
                for (int x = x0; x <= x1; x++)
                    if (lr[x] == eid) col[x - x0]++;
            }
            int peak = 0;
            for (int c : col) peak = (std::max)(peak, c);
            if (peak < 4) return out;
            // 谷检测: occ < 55%×峰 连续段(宽≥2) 中点 = 分割线
            std::vector<int> cuts;
            int vs = -1;
            for (int i = 0; i <= (int)col.size(); i++) {
                bool low = i < (int)col.size() && col[i] < peak * 55 / 100;
                if (low && vs < 0) vs = i;
                if (!low && vs >= 0) {
                    if (i - vs >= 2) cuts.push_back(vs + (i - vs) / 2);
                    vs = -1;
                }
            }
            if (cuts.empty()) return out;
            // 段边界: [start, cut], (cut, nextCut], ... 每段生成子acc
            std::vector<std::pair<int,int>> segs;   // [xa,xb] 工作格x
            int prev = x0;
            for (int c : cuts) {
                int cx0 = c + x0;
                if (cx0 - prev >= 3) { segs.push_back({prev, cx0 - 1}); prev = cx0; }
            }
            if (x1 - prev >= 3) segs.push_back({prev, x1});
            if (segs.size() < 2) return out;
            // 段→子acc+rowTabs (重扫bbox)
            for (auto& sg : segs) {
                SubUnit U;
                U.acc.minX = sg.first; U.acc.maxX = sg.second;
                U.acc.minY = 1 << 30; U.acc.maxY = -1;
                U.acc.area = 0; U.acc.sx = 0; U.acc.sy = 0;
                U.acc.minV = 1e9f; U.acc.argmin = -1;
                U.acc.sumL = U.acc.sumL2 = U.acc.sumY = 0;
                for (int y = A.minY; y <= A.maxY; y++) {
                    const int* lr = &lab[(size_t)y * W];
                    int rminX = 1 << 30, rmaxX = -1, rcnt = 0;
                    for (int x = sg.first; x <= sg.second; x++) {
                        if (lr[x] != eid) continue;
                        int xw = x, yw = y;
                        size_t idx = (size_t)yw * W + xw;
                        float l = lum[idx];
                        U.acc.area++; U.acc.sx += xw; U.acc.sy += yw;
                        U.acc.sumL += l; U.acc.sumL2 += l * l;
                        U.acc.sumY += yell[idx];
                        if (l < U.acc.minV) { U.acc.minV = l; U.acc.argmin = (int)idx; }
                        if (xw < U.acc.minX) U.acc.minX = xw;
                        if (xw > U.acc.maxX) U.acc.maxX = xw;
                        if (yw < U.acc.minY) U.acc.minY = yw;
                        if (yw > U.acc.maxY) U.acc.maxY = yw;
                        if (xw < rminX) rminX = xw;
                        if (xw > rmaxX) rmaxX = xw;
                        rcnt++;
                    }
                    if (rcnt > 0)
                        U.rows.push_back({rminX, rmaxX, rcnt});
                }
                if (U.acc.area >= 1 && U.acc.maxY >= U.acc.minY)
                    out.push_back(std::move(U));
            }
            return out;
        };

        // 过滤 + 输出 (v8: NMS收紧—重叠带剔除; radius=真实半宽, 修v7e全0 bug)
        //   v8.1: worklist — 巨型团先分裂再输出 (深度≤2防碎片化)
        const int minCells = isForest ? 40 : 18;
        struct Keep { float cx, halfW, vMin, vMax; };
        std::vector<Keep> keeps;
        struct WorkItem { Acc acc; std::vector<RowSpan> rows; int depth; };
        std::vector<WorkItem> work;
        {
            std::vector<int> order(nE);
            for (int i = 0; i < nE; i++) order[i] = i;
            std::sort(order.begin(), order.end(), [&](int a, int b) {
                return accs[a].area > accs[b].area; });
            for (int ei : order) {
                if (accs[ei].area < minCells) continue;
                work.push_back({std::move(accs[ei]), std::move(rowTabs[ei]), 0});
            }
        }
        for (size_t wi = 0; wi < work.size() &&
                        (int)s_entities.size() < kMaxEntities; wi++) {
            Acc& A = work[wi].acc;
            std::vector<RowSpan>& RT = work[wi].rows;
            int depth = work[wi].depth;
            if (A.area < minCells) continue;
            // 峰宽 + crownV (自底向上首个≥45%峰宽行)
            int peakW = 0;
            for (const auto& R : RT) peakW = (std::max)(peakW, R.cnt);
            int crownRow = A.minY;   // 默认全冠(无茎段)
            for (int ri = (int)RT.size() - 1; ri >= 0; ri--) {
                if (RT[ri].cnt >= peakW * 45 / 100) {
                    crownRow = A.minY + ri;
                    break;
                }
            }
            float invW = 1.0f / W, invH = 1.0f / H;
            float halfWpx = (float)(A.maxX - A.minX + 1) * 0.5f;
            // 巨型团: 半宽>3%图宽 且 深度<2 → 竖向分裂
            if (halfWpx * invW > 0.030f && depth < 2) {
                int eid = -1;   // 原lab id 已随 move 失效引用 — 用 bbox+area 匹配
                // 注: split 需要 lab==eid; 子项从原acc拆出后原acc不再输出,
                //     但lab仍指向原id. 原id = 泛洪顺序号, Acc被move后无法反查 →
                //     在泛洪Acc里冗余存labId (v8.1: Acc.labId)
                eid = A.labId;
                if (eid >= 0) {
                    auto subs = splitVertical(A, eid);
                    if ((int)subs.size() >= 2) {
                        for (auto& su : subs)
                            work.push_back({std::move(su.acc),
                                            std::move(su.rows), depth + 1});
                        continue;   // 原巨型团不输出
                    }
                }
            }
            SwayEntity E;
            E.cx = (A.sx / (float)A.area + 0.5f) * invW;
            E.cy = (A.sy / (float)A.area + 0.5f) * invH;
            E.rootY = (A.maxY + 0.5f) * invH;
            float bxSum = 0; int bn = 0;
            for (int x : A.bottomXs) { bxSum += x; bn++; }
            E.rootX = ((bn ? bxSum / bn : A.sx / (float)A.area) + 0.5f) * invW;
            E.vTop = (A.minY + 0.5f) * invH;                    // 几何顶(树梢)
            E.crownV = (crownRow + 0.5f) * invH;                // 冠底界
            E.radius = halfWpx * invW;                          // 水平半宽 UV
            E.areaF = (float)A.area;
            E.isForest = isForest;
            // ── #8053 类型分类 (形态特征, 阈值标定于 marronbells 5120x3200) ──
            float hpx = (float)(A.maxY - A.minY + 1);
            float wpx = (float)(A.maxX - A.minX + 1);
            float hU = hpx * invH, wU = wpx * invW;
            float fill = A.area / (hpx * wpx);                  // 紧凑度
            float meanL = (float)(A.sumL / A.area);
            float varL = (float)(A.sumL2 / A.area - (double)meanL * meanL);
            float ymean = (float)(A.sumY / A.area);             // r-b 黄度
            float aspect = hpx / (std::max)(wpx, 1.0f);
            float trunkH = (A.maxY - crownRow) * invH;          // 干段高(UV)
            if (isForest) {
                if (hU < 0.045f && fill > 0.52f && trunkH < hU * 0.4f)
                    E.type = PT_Shrub;                          // 低矮贴地丛
                else if (ymean > 26.0f && meanL > 60.0f)
                    E.type = PT_Willow;                         // 亮黄绿垂枝
                else if (varL < 850.0f && aspect > 0.9f)
                    E.type = PT_Pine;                           // 暗色均匀针叶
                else
                    E.type = PT_Broadleaf;
            } else {
                if (aspect > 2.6f && hU > 0.028f)
                    E.type = PT_Reed;                           // 高瘦茎+穗
                else if (fill > 0.72f && hU < 0.022f)
                    E.type = PT_Clover;                         // 致密圆团
                else if (hU < 0.015f)
                    E.type = PT_GrassShort;                     // 贴地薄层
                else
                    E.type = PT_GrassLong;
            }
            // ── NMS (v8收紧): 水平近 + 垂直重叠>50% → 同株重复团剔除 ──
            bool dup = false;
            for (const Keep& kp : keeps) {
                float dxu = fabsf(kp.cx - E.cx);
                if (dxu > 0.75f * (kp.halfW + E.radius)) continue;
                float ov0 = (std::max)(kp.vMin, E.vTop);
                float ov1 = (std::min)(kp.vMax, E.rootY);
                float ovH = (std::max)(ov1 - ov0, 0.0f);
                float minH = (std::min)(kp.vMax - kp.vMin, E.rootY - E.vTop);
                if (minH > 1e-5f && ovH > 0.5f * minH) { dup = true; break; }
            }
            if (dup) continue;
            keeps.push_back({E.cx, E.radius, E.vTop, E.rootY});
            s_entities.push_back(E);
            dbgPrint("[摆动#1694] 实体%d %-10s uv=(%.3f,%.3f) h=%.3f w=%.3f "
                     "fill=%.2f L=%.0f var=%.0f yell=%.0f trunk=%.3f\n",
                     (int)s_entities.size() - 1, kTypeName[E.type],
                     E.cx, E.cy, hU, wU, fill, meanL, varL, ymean, trunkH);
        }
    }
}

void runLineDetection() {
    double t0 = platformGetTime();
    s_detect.lines.clear();
    s_detect.valid = false;

    // 像素缓存: 当前图 RGBA (可能与解码线程并发 → 加锁拷贝引用)
    // 注意: g_pixelCache 键 = 反斜杠原始路径; g_overlay.currentImage = 正斜杠
    // 规范化路径 → 两种都查
    std::shared_ptr<std::vector<uint8_t>> pxCopy;
    int pw = 0, ph = 0;
    {
        std::lock_guard<std::mutex> lk(g_pixelMutex);
        auto it = g_pixelCache.find(g_overlay.currentImage);
        if (it == g_pixelCache.end()) {
            std::string bs = g_overlay.currentImage;
            for (auto& c : bs)
                if (c == '/') c = '\\';
            it = g_pixelCache.find(bs);
        }
        if (it != g_pixelCache.end() && it->second.pixels &&
            !it->second.pixels->empty()) {
            pxCopy = it->second.pixels;   // shared_ptr 引用计数保护
            pw = it->second.w;
            ph = it->second.h;
        }
    }
    if (!pxCopy || pw < 8 || ph < 8) return;  // 像素未就绪: 保持invalid, 下帧重试

    const bool forestOn = fxcurvemask::active(fxcurvemask::Slot::Forest);
    const bool grassOn = fxcurvemask::active(fxcurvemask::Slot::Grass);
    if (forestOn)
        detectLinesForSlot(fxcurvemask::Slot::Forest, true,
                           pxCopy->data(), pw, ph, s_detect.lines);
    if (grassOn)
        detectLinesForSlot(fxcurvemask::Slot::Grass, false,
                           pxCopy->data(), pw, ph, s_detect.lines);

    // v8: 植株实体 — 图像内容单株分割+类型分类 (两槽各自构建)
    s_entities.clear();
    if (forestOn)
        buildEntitiesForSlot(fxcurvemask::Slot::Forest, true,
                             pxCopy->data(), pw, ph);
    if (grassOn)
        buildEntitiesForSlot(fxcurvemask::Slot::Grass, false,
                             pxCopy->data(), pw, ph);

    buildHeightField();   // 全mask高度场 (根0→顶1) — h²杠杆用

    // 截断到容量 (按长度优先: 长茎/树干更有视觉意义)
    if ((int)s_detect.lines.size() > kMaxLines) {
        std::sort(s_detect.lines.begin(), s_detect.lines.end(),
                  [](const SwayLine& a, const SwayLine& b) {
                      return (a.yRoot - a.yTop) > (b.yRoot - b.yTop);
                  });
        s_detect.lines.resize(kMaxLines);
    }

    s_detect.image = g_overlay.currentImage;
    s_detect.forestSig = fxcurvemask::currentCurveSig(fxcurvemask::Slot::Forest);
    s_detect.grassSig = fxcurvemask::currentCurveSig(fxcurvemask::Slot::Grass);
    s_detect.imgW = pw;
    s_detect.imgH = ph;
    s_detect.valid = true;
    s_detect.lastMs = (int64_t)((platformGetTime() - t0) * 1000.0);
    dbgPrint("[摆动#1694] 线条=%d 实体=%d (forest=%d grass=%d) %dx%d %lldms\n",
             (int)s_detect.lines.size(), (int)s_entities.size(),
             (int)forestOn, (int)grassOn,
             pw, ph, (long long)s_detect.lastMs);

    // #8044 风主要求: 识别物理数据导出 json 供人工检查合理性
    // v8: 带 类型/槽位/crownV (多模态比对验证用)
    {
        static const char* kTN[8] = { "pine", "willow", "broadleaf", "shrub",
                                      "grass_long", "grass_short", "reed",
                                      "clover" };
        FILE* fp = fopen("temp\\sway_entities.json", "wb");   // 临时文件进temp/
        if (fp) {
            fprintf(fp, "{\n  \"image\": \"%s\",\n  \"entityCount\": %d,\n"
                        "  \"lineCount\": %d,\n  \"entities\": [\n",
                    g_overlay.currentImage.c_str(),
                    (int)s_entities.size(), (int)s_detect.lines.size());
            for (size_t i = 0; i < s_entities.size(); i++) {
                const SwayEntity& E = s_entities[i];
                fprintf(fp, "    {\"i\":%d,\"type\":\"%s\",\"slot\":\"%s\","
                            "\"cx\":%.4f,"
                            "\"cy\":%.4f,\"rootX\":%.4f,\"rootY\":%.4f,"
                            "\"crownV\":%.4f,\"vTop\":%.4f,\"radius\":%.4f,"
                            "\"area\":%.0f}%s\n",
                        (int)i, kTN[E.type], E.isForest ? "forest" : "grass",
                        E.cx, E.cy, E.rootX, E.rootY, E.crownV, E.vTop,
                        E.radius, E.areaF,
                        (i + 1 < s_entities.size()) ? "," : "");
            }
            fprintf(fp, "  ],\n  \"lines\": [\n");
            for (size_t i = 0; i < s_detect.lines.size() && i < 64; i++) {
                const auto& L = s_detect.lines[i];
                fprintf(fp, "    {\"x\":%.4f,\"yRoot\":%.4f,\"yTop\":%.4f,"
                            "\"halfW\":%.4f,\"type\":\"%s\"}%s\n",
                        L.x, L.yRoot, L.yTop, L.halfW,
                        L.isForest ? "forest" : "grass",
                        (i + 1 < s_detect.lines.size()) ? "," : "");
            }
            fprintf(fp, "  ]\n}\n");
            fclose(fp);
            dbgPrint("[摆动#1694] 物理数据已导出 sway_entities.json (%d实体)\n",
                     (int)s_entities.size());
        }
    }
}

// ============================================================================
// DX11 资源
// ============================================================================
ID3D11VertexShader* s_vs = nullptr;      // 复用 ripples vs_top_left
ID3D11PixelShader* s_psSway = nullptr;
ID3D11Buffer* s_cb = nullptr;
ID3D11Buffer* s_lineBuf = nullptr;       // StructuredBuffer<float4> 线条表
ID3D11ShaderResourceView* s_lineSRV = nullptr;
int s_lineCapacity = 0;
ID3D11Buffer* s_unitBuf = nullptr;       // StructuredBuffer<float4> 实体A表(v6)
ID3D11ShaderResourceView* s_unitSRV = nullptr;
ID3D11Buffer* s_anchorBuf = nullptr;     // StructuredBuffer<float4> 实体B表(v6: 根锚x/顶/面积)
ID3D11ShaderResourceView* s_anchorSRV = nullptr;
ID3D11SamplerState* s_samp = nullptr;
ID3D11SamplerState* s_sampMask = nullptr;
ID3D11RasterizerState* s_rs = nullptr;
ID3D11DepthStencilState* s_dss = nullptr;      // ← v3编辑误删, 恢复
ID3D11BlendState* s_bsOpaque = nullptr;        // ← v3编辑误删, 恢复

bool s_inited = false;                         // ← v3编辑误删, 恢复
int s_shaderGen = -1;   // #1632: 绑定 shaderMgr::version() 热重载代数

ID3D11Texture2D* s_sceneTex = nullptr;
ID3D11ShaderResourceView* s_sceneSrv = nullptr;
int s_sceneW = 0, s_sceneH = 0;

// v3: 高度场纹理 (R=forest G=grass, 根0→顶1)
ID3D11Texture2D* s_heightTex = nullptr;
ID3D11ShaderResourceView* s_heightSrv = nullptr;
bool s_heightUploaded = false;

// 相位时间 (帧率无关积分; 阵风时加速)
double s_lastTime = 0.0;
float s_phase = 0.0f;

// 风力幅值平滑 (风起渐显/风停淡出)
float s_ampSmooth = 0.0f;
float s_gustSmooth = 0.0f;
// 风向平滑 (角度最短差一阶低通, #7842 同款)
float s_dirX = 1.0f, s_dirY = 0.0f;
bool s_dirInit = false;

bool compilePS(const char* src, ID3D11PixelShader** out) {
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShader(src, "main", "ps_5_0", &blob) || !blob) return false;
    HRESULT hr = g_dx11.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out);
    blob->Release();
    return SUCCEEDED(hr) && *out;
}

void releaseShaders() {
    SAFE_RELEASE(s_psSway);
    SAFE_RELEASE(s_vs);
    SAFE_RELEASE(s_cb);
    SAFE_RELEASE(s_sampMask);
    SAFE_RELEASE(s_samp);
    SAFE_RELEASE(s_rs);
    SAFE_RELEASE(s_dss);
    SAFE_RELEASE(s_bsOpaque);
    s_inited = false;
}

bool ensureShaders() {
    if (s_vs && s_psSway && s_shaderGen == (int)shaderMgr::version())
        return true;
    releaseShaders();
    s_shaderGen = (int)shaderMgr::version();

    const char* vsSrc = shaderMgr::getSource("ripples/vs_top_left.hlsl", "ripples");
    if (!vsSrc) return false;
    ID3DBlob* vsBlob = nullptr;
    if (!dx11CompileShader(vsSrc, "main", "vs_5_0", &vsBlob) || !vsBlob) return false;
    g_dx11.device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &s_vs);
    vsBlob->Release();
    if (!s_vs) return false;
    if (!compilePS(kPSSway(), &s_psSway)) return false;

    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 128; // CBSway
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(g_dx11.device->CreateBuffer(&cbd, nullptr, &s_cb))) return false;

    // 线条 StructuredBuffer (容量固定 kMaxLines; 只在实际有线条时重建内容)
    if (!s_lineBuf) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = kMaxLines * 16;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_lineBuf))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = kMaxLines;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_lineBuf, &sd, &s_lineSRV)))
            return false;
        s_lineCapacity = kMaxLines;
    }

    // v6: 植株实体 StructuredBuffer (A/B双表)
    if (!s_unitBuf) {
        D3D11_BUFFER_DESC ubd = {};
        ubd.ByteWidth = kMaxEntities * 16;
        ubd.Usage = D3D11_USAGE_DEFAULT;
        ubd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ubd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        ubd.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&ubd, nullptr, &s_unitBuf))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC usd = {};
        usd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        usd.Buffer.NumElements = kMaxEntities;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_unitBuf, &usd, &s_unitSRV)))
            return false;
        if (FAILED(g_dx11.device->CreateBuffer(&ubd, nullptr, &s_anchorBuf))) return false;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_anchorBuf, &usd, &s_anchorSRV)))
            return false;
    }

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    g_dx11.device->CreateSamplerState(&sd, &s_samp);

    D3D11_SAMPLER_DESC sdMask = {};
    sdMask.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sdMask.AddressU = sdMask.AddressV = sdMask.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    g_dx11.device->CreateSamplerState(&sdMask, &s_sampMask);

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    g_dx11.device->CreateRasterizerState(&rd, &s_rs);

    D3D11_DEPTH_STENCIL_DESC dd = {};
    dd.DepthEnable = FALSE;
    g_dx11.device->CreateDepthStencilState(&dd, &s_dss);

    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    g_dx11.device->CreateBlendState(&bd, &s_bsOpaque);

    s_inited = true;
    return true;
}

// 线条数据变化 → 上传 StructuredBuffer
void uploadLines() {
    if (!s_lineBuf || !s_detect.valid) return;
    // 填充到容量 (不足补0)
    static std::vector<float> pad;
    pad.assign((size_t)kMaxLines * 4, 0.0f);
    int n = (int)s_detect.lines.size();
    if (n > kMaxLines) n = kMaxLines;
    for (int i = 0; i < n; i++) {
        const auto& L = s_detect.lines[i];
        pad[i * 4 + 0] = L.x;
        pad[i * 4 + 1] = L.yRoot;
        pad[i * 4 + 2] = L.yTop;
        // halfW 符号编码槽位 (#8036): >0=forest, <0=grass (GPU abs 解码)
        pad[i * 4 + 3] = L.isForest ? L.halfW : -L.halfW;
    }
    g_dx11.context->UpdateSubresource(s_lineBuf, 0, nullptr, pad.data(), 0, 0);
}

// v6: 实体表 → GPU 双StructuredBuffer (entityA/entityB)
void uploadUnits() {
    if (!s_unitBuf || !s_anchorBuf || !s_detect.valid) return;
    static std::vector<float> upad, apad;
    upad.assign((size_t)kMaxEntities * 4, 0.0f);
    apad.assign((size_t)kMaxEntities * 4, 0.0f);
    int n = (int)s_entities.size();
    if (n > kMaxEntities) n = kMaxEntities;
    for (int i = 0; i < n; i++) {
        const auto& E = s_entities[i];
        upad[i * 4 + 0] = E.cx;        // A: 质心x
        upad[i * 4 + 1] = E.rootY;     //    根v
        upad[i * 4 + 2] = E.radius;    //    水平半宽UV (v8修复: v7e恒0)
        float seedF = E.cx * 137.013f + E.cy * 61.717f;
        seedF -= floorf(seedF);        // fract
        upad[i * 4 + 3] = seedF;       //    种子
        apad[i * 4 + 0] = E.rootX;     // B: 根锚x
        apad[i * 4 + 1] = E.crownV;    //    冠底界v (干/冠分界, v8替代vTop)
        apad[i * 4 + 2] = std::min(E.areaF / 4000.0f, 1.0f); // 面积归一(惯性权重)
        // #8053 打包: w = 16*槽位 + 类型 (forest槽+16, grass槽+0)
        // shader解码: >=8 → forest槽; type = w - (槽位?16:0)
        apad[i * 4 + 3] = (E.isForest ? 16.0f : 0.0f) + (float)E.type;
    }
    g_dx11.context->UpdateSubresource(s_unitBuf, 0, nullptr, upad.data(), 0, 0);
    g_dx11.context->UpdateSubresource(s_anchorBuf, 0, nullptr, apad.data(), 0, 0);
}

// v3: 高度场 → 纹理 (R=forest G=grass)
void uploadHeightField() {
    if (!s_height.valid) return;
    if (!s_heightTex) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = kHeightRes;
        td.Height = kHeightRes;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_heightTex)))
            return;
        g_dx11.device->CreateShaderResourceView(s_heightTex, nullptr, &s_heightSrv);
        if (!s_heightSrv) {
            SAFE_RELEASE(s_heightTex);
            return;
        }
    }
    g_dx11.context->UpdateSubresource(s_heightTex, 0, nullptr,
                                      s_height.data.data(), kHeightRes * 2, 0);
    s_heightUploaded = true;
}

void destroyScene() {
    SAFE_RELEASE(s_sceneSrv);
    SAFE_RELEASE(s_sceneTex);
    s_sceneW = s_sceneH = 0;
}

bool ensureScene(int w, int h) {
    if (s_sceneTex && s_sceneW == w && s_sceneH == h) return true;
    destroyScene();
    s_sceneW = w;
    s_sceneH = h;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_sceneTex))) return false;
    g_dx11.device->CreateShaderResourceView(s_sceneTex, nullptr, &s_sceneSrv);
    return s_sceneSrv != nullptr;
}

bool captureScene() {
    int w = g_dx11.width, h = g_dx11.height;
    if (w < 1 || h < 1) return false;
    if (!ensureScene(w, h)) return false;

    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);

    if (g_dx11.msaaTex) {
        if (g_dx11.msaaCount > 1)
            g_dx11.context->ResolveSubresource(s_sceneTex, 0, g_dx11.msaaTex, 0, DXGI_FORMAT_B8G8R8A8_UNORM);
        else
            g_dx11.context->CopyResource(s_sceneTex, g_dx11.msaaTex);
    } else {
        ID3D11Texture2D* backBuf = nullptr;
        g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuf);
        if (!backBuf) return false;
        g_dx11.context->CopyResource(s_sceneTex, backBuf);
        backBuf->Release();
    }
    return true;
}

int precompileShadersImpl() {
    struct Item { const char* src; const char* target; };
    const Item items[] = {
        {shaderMgr::getSource("ripples/vs_top_left.hlsl", "ripples"), "vs_5_0"},
        {kPSSway(), "ps_5_0"},
    };
    int ok = 0;
    for (const auto& it : items) {
        ID3DBlob* blob = nullptr;
        if (it.src && dx11CompileShader(it.src, "main", it.target, &blob) && blob) {
            ++ok;
            blob->Release();
        }
    }
    return ok;
}

} // namespace

int precompileShaders() {
    return precompileShadersImpl();
}

bool shouldRun() {
    // #7822: 特效级别=无 — 摆动全禁
    if (aq::effectsDisabled()) return false;
    if (!g_dx11.device) return false;
    return hasWindSwayCurves();
}

void frame(const Params& p) {
    if (!g_dx11.device || !g_dx11.context || !g_dx11.swapChain) return;
    if (!ensureShaders()) return;

    ImageXform xf = makeImageXform();
    if (!xf.ok) return;

    const bool forestOn = fxcurvemask::active(fxcurvemask::Slot::Forest);
    const bool grassOn = fxcurvemask::active(fxcurvemask::Slot::Grass);
    if (!forestOn && !grassOn) return;

    // ── 线条检测: mask签名/图片变化时重算 (一次性, 非每帧) ──
    {
        const std::string& img = g_overlay.currentImage;
        size_t fs = fxcurvemask::currentCurveSig(fxcurvemask::Slot::Forest);
        size_t gs = fxcurvemask::currentCurveSig(fxcurvemask::Slot::Grass);
        if (!s_detect.valid || s_detect.image != img ||
            s_detect.forestSig != fs || s_detect.grassSig != gs) {
            runLineDetection();
            if (s_detect.valid) {
                uploadLines();
                uploadUnits();         // v4
                uploadHeightField();
            }
        }
        if (s_detect.valid && !s_heightUploaded)
            uploadHeightField();       // 设备重建后重传
    }

    // ── 时间/相位/幅值/方向平滑 (帧率无关) ──
    double now = platformGetTime();
    if (s_lastTime <= 0.0) s_lastTime = now;
    float dt = (float)(now - s_lastTime);
    s_lastTime = now;
    if (dt < 0.0f) dt = 0.0f;
    if (dt > 0.25f) dt = 0.25f;
    s_phase += dt * (1.0f + s_gustSmooth * 1.5f);

    float tau = (p.windAmp > s_ampSmooth) ? 0.25f : 0.6f;   // 快起慢收 (#7843)
    float alpha = 1.0f - expf(-dt / tau);
    s_ampSmooth += (p.windAmp - s_ampSmooth) * alpha;
    float gTau = (p.gustAmp > s_gustSmooth) ? 0.12f : 0.4f;
    float gAlpha = 1.0f - expf(-dt / gTau);
    s_gustSmooth += (p.gustAmp - s_gustSmooth) * gAlpha;

    // 风向最短差一阶低通 (#7842: τ=0.45s)
    {
        float ix = p.windDirX, iy = p.windDirY;
        float il = sqrtf(ix * ix + iy * iy);
        if (il > 1e-6f) {
            ix /= il; iy /= il;
            if (!s_dirInit) {
                s_dirX = ix; s_dirY = iy;
                s_dirInit = true;
            } else {
                float cosA = s_dirX * ix + s_dirY * iy;
                float crossZ = s_dirX * iy - s_dirY * ix;
                float ang = atan2f(crossZ, cosA);
                float dAlpha = 1.0f - expf(-dt / 0.45f);
                float rot = ang * dAlpha;
                float c = cosf(rot), s = sinf(rot);
                float nx = s_dirX * c - s_dirY * s;
                float ny = s_dirX * s + s_dirY * c;
                float nl = sqrtf(nx * nx + ny * ny);
                if (nl > 1e-6f) { s_dirX = nx / nl; s_dirY = ny / nl; }
            }
        }
    }

    if (!captureScene()) return;

    // ── 填充 cbuffer (8×float4 行布局, 与 ps_sway.hlsl 一致) ──
    CBSway cb = {};
    cb.r0[0] = xf.cx;
    cb.r0[1] = xf.cy;
    cb.r0[2] = xf.dw;
    cb.r0[3] = xf.dh;
    cb.r1[0] = xf.cosR;
    cb.r1[1] = xf.sinR;
    cb.r1[2] = 1.0f;                      // useMask
    cb.r1[3] = s_phase;                   // time
    cb.r2[0] = (float)g_dx11.width;
    cb.r2[1] = (float)g_dx11.height;
    cb.r2[2] = s_dirX;
    cb.r2[3] = s_dirY;
    float ampSafe = s_ampSmooth;
    if (ampSafe < 1e-4f) ampSafe = 0.0f;  // 无风保护: shader 早退
    cb.r3[0] = ampSafe;                   // windAmp
    cb.r3[1] = p.windTurb;                // turbAmp
    cb.r3[2] = s_gustSmooth;              // gustAmp
    cb.r3[3] = (float)((int)s_entities.size());      // v6: 实体数
    // 弯曲位移幅值 (UV): 满风时顶部最大位移
    // 树1.8%(4K≈70px) 草2.8%(4K≈110px); h²杠杆根部自动归零
    cb.r6[0] = p.forestBend * ampSafe;
    cb.r6[1] = p.grassBend * ampSafe;
    cb.r6[2] = 0.006f;                    // stemThresh: 茎附近判定余量(UV)
    cb.r6[3] = (float)((int)s_detect.lines.size());  // lineCount
    cb.r7[0] = 0.18f;                     // waveLen: 大范围波浪波长(UV)
    // v6: 基频来自 微风图片独立参数 windFrequency (#8034/#8027 风力关联)
    cb.r7[1] = (std::max)(g_config.windFrequency, 0.3f);

    // mask包围盒
    float uMin = 0, vMin = 0, uMax = 1, vMax = 1;
    if (forestOn && fxcurvemask::getBoundsUV(fxcurvemask::Slot::Forest, uMin, vMin, uMax, vMax)) {
        cb.r4[0] = uMin; cb.r4[1] = vMin;
        cb.r4[2] = uMax; cb.r4[3] = vMax;
    } else {
        cb.r4[0] = 0; cb.r4[1] = 0;
        cb.r4[2] = 1; cb.r4[3] = 1;
    }
    if (grassOn && fxcurvemask::getBoundsUV(fxcurvemask::Slot::Grass, uMin, vMin, uMax, vMax)) {
        cb.r5[0] = uMin; cb.r5[1] = vMin;
        cb.r5[2] = uMax; cb.r5[3] = vMax;
    } else {
        cb.r5[0] = 0; cb.r5[1] = 0;
        cb.r5[2] = 1; cb.r5[3] = 1;
    }

    // #1694 诊断探针(--debug, #1669节流模式)
    {
        static double s_lastProbe = -1.0;
        double nowT = platformGetTime();
        if (nowT - s_lastProbe >= 1.0) {
            s_lastProbe = nowT;
            dbgPrint("[摆动#1694] entities=%d lines=%d forest=%d grass=%d amp=%.3f "
                     "dir=(%.2f,%.2f) fBend=%.4f gBend=%.4f gust=%.2f ph=%.1f\n",
                     (int)s_entities.size(), (int)s_detect.lines.size(),
                     (int)forestOn, (int)grassOn,
                     cb.r3[0], cb.r2[2], cb.r2[3],
                     cb.r6[0], cb.r6[1], cb.r3[2], cb.r1[3]);
        }
    }

    // ── 绘制: 全屏quad, 不透明替换写回 ──
    ID3D11RenderTargetView* rtv = g_dx11.msaaRtv ? g_dx11.msaaRtv : g_dx11.rtv;
    {
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)g_dx11.width;
        vp.Height = (float)g_dx11.height;
        vp.MaxDepth = 1.0f;
        g_dx11.context->RSSetViewports(1, &vp);
        g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
        g_dx11.context->OMSetBlendState(s_bsOpaque, nullptr, 0xffffffff);
        g_dx11.context->OMSetDepthStencilState(s_dss, 0);
        g_dx11.context->RSSetState(s_rs);
        g_dx11.context->IASetInputLayout(nullptr);
        g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        g_dx11.context->VSSetShader(s_vs, nullptr, 0);
        g_dx11.context->PSSetShader(s_psSway, nullptr, 0);
        ID3D11SamplerState* samps[2] = { s_samp, s_sampMask ? s_sampMask : s_samp };
        g_dx11.context->PSSetSamplers(0, 2, samps);

        D3D11_MAPPED_SUBRESOURCE mapped;
        if (SUCCEEDED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            memcpy(mapped.pData, &cb, sizeof(cb));
            g_dx11.context->Unmap(s_cb, 0);
        }
        g_dx11.context->PSSetConstantBuffers(0, 1, &s_cb);

        ID3D11ShaderResourceView* srvs[7] = {
            s_sceneSrv,
            forestOn ? fxcurvemask::srv(fxcurvemask::Slot::Forest) : nullptr,
            grassOn ? fxcurvemask::srv(fxcurvemask::Slot::Grass) : nullptr,
            s_unitSRV,          // t3 实体A表 (v6)
            s_lineSRV,          // t4 线条表
            s_heightSrv,        // t5 高度场
            s_anchorSRV,        // t6 实体B表 (v6)
        };
        g_dx11.context->PSSetShaderResources(0, 7, srvs);
        g_dx11.context->Draw(4, 0);

        ID3D11ShaderResourceView* nullSrv[7] = {};
        g_dx11.context->PSSetShaderResources(0, 7, nullSrv);
    }

    // 恢复渲染目标状态
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width;
    vp.Height = (float)g_dx11.height;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
}

void shutdown() {
    releaseShaders();
    destroyScene();
    SAFE_RELEASE(s_lineSRV);
    SAFE_RELEASE(s_lineBuf);
    SAFE_RELEASE(s_unitSRV);
    SAFE_RELEASE(s_unitBuf);
    SAFE_RELEASE(s_anchorSRV);
    SAFE_RELEASE(s_anchorBuf);
    SAFE_RELEASE(s_heightSrv);
    SAFE_RELEASE(s_heightTex);
    s_heightUploaded = false;
    s_height = HeightField{};
    s_entities.clear();
    s_entities.shrink_to_fit();
    s_lineCapacity = 0;
    s_shaderGen = -1;
    s_lastTime = 0.0;
    s_phase = 0.0f;
    s_ampSmooth = 0.0f;
    s_gustSmooth = 0.0f;
    s_dirX = 1.0f;
    s_dirY = 0.0f;
    s_dirInit = false;
    s_detect = LineDetectState{};
}

} // namespace dx11sway

#endif
