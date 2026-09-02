// ============================================================================
// dx11_ornament.cpp — #1697 挂饰 GPU Pixel Shader 摆动
//
// 挂饰不再作为特殊布料(CPU PBD 挂坠), 改为纯 GPU 后处理:
//   每个挂饰线框单独栅格化 R8 mask → Texture2DArray 独立层 → 单 SRV;
//   每帧截屏(sceneTex) → PS 按悬点+类型位移采样 → 不透明写回 RTV。
//
// 类型自动识别 (#8025): 按线框包围盒形状/大小 + ★#8082/#8264 控制点拓扑
//   Chain 链条    顶2控制点+底2 / aspect(bbH/bbW)>1.6非水滴 /
//                 ★#8264 上平下平(顶/底1/4带均近全宽, 珠帘横帘)
//   Pendant 吊坠  上尖(顶1控制点)且矮(bbH≤0.15) / 水滴细长 / 其余小型
//   Pendulum 摆锤 ★#8264 仅上尖(顶1控制点)且 bbH>0.15 — 惯量主导慢摆
//   Tassel 吊穗   顶2~3控制点+底1 / 倒三角(botW < topW×0.6)
//
// 风源: 与 #1694 dx11_sway 同一合成 (微风 + 声浪), 由 main_dx11 传入。
//
// 坐标约定 (与 dx11_sway/dx11_ripples 同一空间): mask = 图片 UV [0,1]²
// ============================================================================
#ifdef FCC_USE_DX11

#include "dx11_ornament.h"
#include "dx11_context.h"
#include "adaptive_quality.h"   // #7817 特效级别=无 → 挂饰摆动全禁
#include "curve.h"              // g_overlay, sampleClosedCurve, pointInPolygon
#include "softbody.h"           // pointInPolygon (PIP 栅格化)
#include "object_kind.h"
#include "viewer.h"
#include "log.h"
#include "platform_time.h"
#include "shader_manager.h"     // #1632: shader 外部化+热重载
#include "stb_image_write.h"    // ★#8088 FCC_ORN_DUMP=2 全分辨率PNG取证(实现见image_save.cpp)

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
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

namespace dx11orn {
namespace {

// 图片显示矩形 (DX 像素) — 与 fxcurvemask / sway / ripples 同一公式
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

// #1632: shader 外部化 — 源码见 res/shaders/ornament/ps_ornament.hlsl
static const char* kPSOrn() { return shaderMgr::getSource("ornament/ps_ornament.hlsl", "ornament"); }

// cbuffer 布局 — 必须与 ps_ornament.hlsl 严格一致 (8×float4 = 128 字节)
struct CBOrn {
    float r0[4];   // xy=imageCenter, zw=imageDisp
    float r1[4];   // xy=cosSin, z=useMask, w=time
    float r2[4];   // xy=screenSize, zw=windDir
    float r3[4];   // x=windAmp, y=turbAmp, z=gustAmp, w=挂饰数
    float r4[4];   // x=chainBend, y=pendantBend, z=pendulumBend, w=保留
    float r5[4];
    float r6[4];
    float r7[4];   // x=waveLen(1/UV), y=waveSpd
};
static_assert(sizeof(CBOrn) == 128, "CBOrn must be 128 bytes for DX11 cbuffer");

// ============================================================================
// 挂饰线框数据 (CPU, 一次性 — 线框签名或图片变化时重算)
// ============================================================================
enum class OrnType : int { Chain = 0, Pendant = 1, Pendulum = 2, Tassel = 3 };

// 每挂饰参数 (上传 ornBuf0/ornBuf1, 与 HLSL 布局一致)
struct OrnFrame {
    // ornBuf0
    float anchorU = 0.5f, anchorV = 0.0f;  // 悬挂点 (线框顶部中心)
    float lenV = 0.1f;                     // 悬点到线框底部挂长 (v 跨度)
    float typeAndSeed = 0.0f;              // type*1024 + seed
    // ornBuf1
    float bbMinU = 0, bbMinV = 0, bbMaxU = 1, bbMaxV = 1;
    // CPU侧
    OrnType type = OrnType::Pendant;
};

struct OrnDetectState {
    std::vector<OrnFrame> frames;   // 每挂饰参数
    std::string image;              // 识别时的图片
    size_t curveSig = 0;            // 挂饰曲线集合签名
    bool valid = false;
    int64_t lastMs = 0;
};
OrnDetectState s_detect;

// 挂饰线框数上限 (StructuredBuffer / TextureArray 固定容量)
constexpr int kMaxOrnaments = 64;

// ★#8099 单摆物理状态 → ★#8102 多段链柔性(风主: 链条/吊穗摆动应有弯曲!
//   链条质量均匀, 吊穗上重下轻): 每挂饰 NSEG 段链式摆, 段间离散曲率张力
//   耦合(kC) = 柔性来源; 质量分布 m_s = 类型差异 (链均匀/穗上重下轻).
//   位移=二阶积分产物, 微风/声浪=驱动力, kick=事件帧Δω注入 → 永不跳变.
constexpr int kOrnSeg = 6;                                  // 每挂饰段数
float s_segTh[kMaxOrnaments * kOrnSeg] = {};                // 各段摆角θ
float s_segOm[kMaxOrnaments * kOrnSeg] = {};                // 各段角速度θ'
double s_lastPhysT = -1.0;               // 物理积分上次时刻
float s_lastKickT0 = -100.0f;            // 冲量注入去重(事件帧一次性Δω)

// 层数据 (Texture2DArray 每层一张 R8; 全体统一分辨率 — Array 硬性要求)
std::vector<uint8_t> s_layers;           // 层数据拼接 (CPU)
std::vector<float> s_layerSigmas;        // ★#8091 各层blur σ(texel) — A_max每层独立
int s_layerRes = 512;                    // 当前层数据分辨率 (#8069: 128时bb仅3texel宽→mask碎裂! 线框物理尺寸小必须高精)

// 挂饰曲线集合签名 (仅 Ornament 线框; 锚点+矩形标志+独立物理参数)
size_t ornamentCurveSignature(const std::vector<BezierCurve>& curves) {
    size_t h = 0x0FF5AAu;
    for (const auto& c : curves) {
        if (c.objectKind != ObjectKind::Ornament || c.anchors.size() < 3)
            continue;
        h = h * 1315423911u + c.anchors.size() + 0x9e3779b9u;
        h ^= (size_t)c.isRect * 0x5f3759dfu;
        for (const auto& p : c.anchors) {
            uint32_t ux, uy;
            memcpy(&ux, &p.x, 4);
            memcpy(&uy, &p.y, 4);
            h = h * 1315423911u + ux + uy * 0x85ebca6b;
        }
    }
    return h;
}

// 类型识别 (#8025): 按线框形状/大小
//   ★v9.9(#8098三轮反馈终版): 细长档(aspect>1.6)按形状二分 —
//     上下均匀宽(botW≈topW) = 链条(S弯甩尾); 上窄下宽(botW>topW·1.15,
//     水滴颈肚特征) = 吊坠(刚体整体摆). v9.7纯aspect 1.6~4全判坠
//     =风主"链条也不会弯了"(#1 botW/topW=1.08链, #2 2.44水滴细坠);
//     v9.4之前纯1.6全判链 = 水滴细坠被S弯(#8074-1).
//   Pendulum 摆锤 aspect≤1.6 且 bbH>0.15 — 大型
//   Tassel 吊穗   倒三角: botW < topW×0.6
//   Pendant 吊坠  其余(含水滴细长/矮胖水滴)
// ★#8264(风主二轮指令, p260605.png实测僵硬钟摆):
//   (a) 上平下平(顶/底1/4带均接近全宽)线框 = 珠链/横帘 → 一律按链条
//       处理(S弯柔性甩尾), 严禁落入摆锤(钟摆式刚性摆动太僵硬);
//   (b) 摆锤仅限"上尖"线框(顶部只有1个控制点) — 锥形悬挂惯量主导
//       才成立; 多控制点平顶线框不得判摆锤.
// topW/botW: 顶部/底部1/4高度带内线框顶点u范围宽度
OrnType classifyOrnament(float bbW, float bbH, float topBandW, float botBandW,
                         int nTop, int nBot) {
    // ★#8082 控制点拓扑规则(风主明示, 优先于形状启发):
    //   顶2控制点+底2 = 链条/绳; 顶1+底2~3 = 吊坠/摆锤(bbH>0.15为摆锤);
    //   顶2~3+底1 = 吊穗/垂柳枝. 不匹配任何拓扑 → fallback 形状规则.
    if (nTop == 2 && nBot == 2) return OrnType::Chain;
    if (nTop == 1 && (nBot == 2 || nBot == 3))
        return (bbH > 0.15f) ? OrnType::Pendulum : OrnType::Pendant;
    if ((nTop == 2 || nTop == 3) && nBot == 1) return OrnType::Tassel;
    float aspect = (bbW > 1e-5f) ? (bbH / bbW) : 1.0f;
    // ★#8264(a) 上平下平: 顶/底 1/4 高度带内多边形横向跨度均接近全宽
    //   (顶带宽≥0.70·bbW 且 底带宽≥0.55·bbW) → 珠链/横帘, 按链条处理.
    //   阈值留裕量: 平顶线框侧壁在上带内展开, 0.70 已可区分"尖顶"
    //   (尖顶上带跨度通常 <0.4·bbW).
    if (bbW > 1e-5f && topBandW >= bbW * 0.70f && botBandW >= bbW * 0.55f)
        return OrnType::Chain;
    if (aspect > 1.6f) {
        bool dropShape = (topBandW > 1e-4f) && (botBandW > topBandW * 1.15f);
        return dropShape ? OrnType::Pendant : OrnType::Chain;
    }
    if (botBandW < topBandW * 0.6f && topBandW > 1e-4f) return OrnType::Tassel;
    // ★#8264(b) 摆锤收紧: 仅"上尖"(顶1控制点)线框可判摆锤;
    //   其余矮胖/平顶一律吊坠(刚性小摆幅, 不似钟摆).
    if (nTop == 1 && bbH > 0.15f) return OrnType::Pendulum;
    return OrnType::Pendant;
}

// 单线框栅格化 → R8 (res×res, 0~255)。poly 已 densify。
// 悬挂点: 线框顶部(v最小)的中心u — 用 densePath 顶部 10% 点的 u 均值,
// 抗噪(手绘线框顶部可能不平)。
void rasterizeOrnamentLayer(const std::vector<ImVec2>& poly, int res,
                            std::vector<uint8_t>& out,
                            std::vector<uint8_t>& binary,
                            float sigmaTex, float& sigmaOut,
                            float& anchorU, float& anchorV, float& lenV,
                            float& bbMinU, float& bbMinV, float& bbMaxU,
                            float& bbMaxV) {
    // 包围盒
    bbMinU = bbMaxU = poly[0].x;
    bbMinV = bbMaxV = poly[0].y;
    for (const auto& q : poly) {
        if (q.x < bbMinU) bbMinU = q.x;
        if (q.x > bbMaxU) bbMaxU = q.x;
        if (q.y < bbMinV) bbMinV = q.y;
        if (q.y > bbMaxV) bbMaxV = q.y;
    }
    // 悬挂点: 顶部 10% 高度带内所有顶点的 u 均值, v=bbMinV
    float bandTop = bbMinV, bandBot = bbMinV + (bbMaxV - bbMinV) * 0.10f;
    float uSum = 0;
    int uN = 0;
    for (const auto& q : poly) {
        if (q.y <= bandBot) {
            uSum += q.x;
            uN++;
        }
    }
    anchorU = (uN > 0) ? (uSum / (float)uN) : (bbMinU + bbMaxU) * 0.5f;
    anchorV = bbMinV;
    lenV = (std::max)(bbMaxV - anchorV, 1e-4f);

    // PIP 栅格化 + 窄柔边(blur1, 同 fxcurvemask: 避免硬锯齿)
    out.assign((size_t)res * (size_t)res, 0);
    const int blurR = 1;
    const float pad = ((float)blurR + 1.0f) / (float)res;
    for (int y = 0; y < res; y++) {
        float v = ((float)y + 0.5f) / (float)res;
        for (int x = 0; x < res; x++) {
            float u = ((float)x + 0.5f) / (float)res;
            if (u < bbMinU - pad || u > bbMaxU + pad ||
                v < bbMinV - pad || v > bbMaxV + pad)
                continue;
            if (pointInPolygon(u, v, poly))
                out[(size_t)y * (size_t)res + (size_t)x] = 255;
        }
    }
    // ★#8088 binary = blur 前的本体快照(PIP 硬边):
    //   (a) blur 后 max(blur,binary) 本体削峰保护(#8086 挖孔终解 — 核再大
    //       本体内部恒 255, 裙边只向外扩不向内削);
    //   (b) 供 runDetection 跨层互斥(邻居本体处清零, 防后 draw 裙边覆盖
    //       邻居满幅摆动内容 = 风主"中间吊坠挖孔"根因)
    binary = out;
    // 盒模糊 blurR=1 ×n1轮 + blurR=2 ×n2轮, 按线框宽自适应 (#8088 平滑
    //   拉伸终解 + ★#8091 风主指令: 过渡带按线框大小自动判断, 不超过
    //   线框宽度一半!):
    //   σ²=n1·(3²-1)/12+n2·(5²-1)/12; 大线框用满 σ=3.65tex(带≈26px,
    //   位移40px线性衰减其上→应变≈1 = 连续透视缩放); 小线框降σ保
    //   裙边≤bbW/2 (否则裙边吃掉整个挂饰本体 = 图案边缘滞后弯曲).
    auto boxBlur = [&](int R) {
        std::vector<uint8_t> tmp(out);
        // 横向
        for (int y = 0; y < res; y++) {
            const uint8_t* row = out.data() + (size_t)y * (size_t)res;
            uint8_t* o = tmp.data() + (size_t)y * (size_t)res;
            for (int x = 0; x < res; x++) {
                int x0 = (std::max)(0, x - R), x1 = (std::min)(res - 1, x + R);
                int sum = 0;
                for (int xx = x0; xx <= x1; xx++) sum += row[xx];
                o[x] = (uint8_t)(sum / (x1 - x0 + 1));
            }
        }
        // 纵向 (in-place on out)
        std::vector<int> col(res);
        for (int x = 0; x < res; x++) {
            for (int y = 0; y < res; y++)
                col[y] = tmp[(size_t)y * (size_t)res + (size_t)x];
            for (int y = 0; y < res; y++) {
                int y0 = (std::max)(0, y - R), y1 = (std::min)(res - 1, y + R);
                int sum = 0;
                for (int yy = y0; yy <= y1; yy++) sum += col[yy];
                out[(size_t)y * (size_t)res + (size_t)x] =
                    (uint8_t)(sum / (y1 - y0 + 1));
            }
        }
    };
    // σ 组合表 (n1,n2,σ): 从大到小取第一个 σ≤sigmaTex 的组合;
    // 全超限时保底 (1,0) σ=0.82 (最小抗锯齿柔边)
    static const float kSigTab[][3] = {
        {5, 5, 3.653f}, {5, 4, 3.367f}, {5, 3, 3.055f}, {5, 2, 2.708f},
        {5, 1, 2.309f}, {5, 0, 1.826f}, {4, 0, 1.633f}, {3, 0, 1.414f},
        {2, 0, 1.155f}, {1, 0, 0.816f}};
    int n1 = 1, n2 = 0;
    float sig = 0.816f;
    for (const auto& e : kSigTab) {
        if (e[2] <= sigmaTex) {
            n1 = (int)e[0]; n2 = (int)e[1]; sig = e[2];
            break;
        }
    }
    sigmaOut = sig;
    for (int pass = 0; pass < n1; ++pass) boxBlur(blurR);
    for (int pass = 0; pass < n2; ++pass) boxBlur(2);
    // ★#8088 本体削峰保护: 裙边外扩由 blur 承担, 本体内部恒满幅
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = (std::max)(out[i], binary[i]);
}

void runDetection() {
    double t0 = platformGetTime();
    s_detect.frames.clear();
    s_detect.valid = false;
    // ★#8103 逐层复用缓存: 松手后单次重检测只重算变化的层(拖动1线框
    //   =重算1层~25ms; 全量10轮blur+互斥曾166ms=松手顿挫感)
    static std::vector<uint8_t> s_prevLayers;              // 旧拼接mask
    static std::vector<std::vector<uint8_t>> s_prevBinaries;
    static std::vector<size_t> s_prevLayerSigs;            // 旧逐层签名
    static std::vector<float> s_prevLayerSigmas;
    const size_t layerSz = (size_t)s_layerRes * (size_t)s_layerRes;
    bool canReuse = s_prevLayerSigs.size() == s_prevLayers.size() / layerSz &&
                    s_layerRes == 512;   // res变化/未初始化 → 全量
    std::vector<uint8_t> oldLayers;
    std::vector<std::vector<uint8_t>> oldBinaries;
    if (canReuse) {
        oldLayers = std::move(s_prevLayers);
        oldBinaries = std::move(s_prevBinaries);
    }
    s_layers.clear();
    s_layerSigmas.clear();
    // ★#8102 线框集变化 → 链段状态归零(新检测从静止起步, 防状态错位跳变)
    memset(s_segTh, 0, sizeof(s_segTh));
    memset(s_segOm, 0, sizeof(s_segOm));
    s_lastPhysT = -1.0;

    const auto& curves = g_overlay.currentCurves();
    s_detect.curveSig = ornamentCurveSignature(curves);
    s_detect.image = g_overlay.currentImage;

    // ── Pass 1: 收集挂饰多边形 + 统一层分辨率 (Array 要求全体一致) ──
    std::vector<std::vector<ImVec2>> polys;
    std::vector<int> nTops, nBots;   // #8082 原始控制点拓扑: 顶/底1/4高度带锚点数
    std::vector<std::vector<uint8_t>> binaries;   // ★#8088 各层本体binary(互斥用)
    std::vector<size_t> passLayerSigs;   // ★#8103 逐层poly签名(复用判定+缓存)
    int layerRes = 512;   // ★#8069 固定512: 挂饰bb常仅宽0.03,128res下仅3texel→采样权重碎裂("只有一个在动"根因)
    for (const auto& c : curves) {
        if (c.objectKind != ObjectKind::Ornament || c.anchors.size() < 3)
            continue;
        if ((int)polys.size() >= kMaxOrnaments)
            break;   // 容量截断
        // densify 8 (与 fxcurvemask 相同采样密度)
        auto poly = sampleClosedCurve(c.anchors, 8, c.isRect);
        if (poly.size() < 3) continue;
        // ★#8082 拓扑统计须用**原始c.anchors**(控制点), poly是densify采样点不可用
        float aMiV = 1e9f, aMaV = -1e9f;
        for (const auto& p : c.anchors) {
            aMiV = (std::min)(aMiV, p.y); aMaV = (std::max)(aMaV, p.y);
        }
        int nT = 0, nB = 0;
        float bandT = aMiV + (aMaV - aMiV) * 0.25f;
        float bandB = aMaV - (aMaV - aMiV) * 0.25f;
        for (const auto& p : c.anchors) {
            if (p.y <= bandT) nT++;
            else if (p.y >= bandB) nB++;
        }
        polys.push_back(std::move(poly));
        nTops.push_back(nT);
        nBots.push_back(nB);
    }
    s_layerRes = layerRes;

    // ── Pass 2: 每挂饰 栅格化 + 参数提取 + 类型识别 ──
    for (size_t pi = 0; pi < polys.size(); ++pi) {
        const auto& poly = polys[pi];
        // 顶部/底部 1/4 高度带的 u 宽度 (吊穗倒三角识别)
        float bbW = 0, bbH = 0, miV = 1e9f, maV = -1e9f;
        {
            float miU = 1e9f, maU = -1e9f;
            for (const auto& q : poly) {
                miU = (std::min)(miU, q.x); maU = (std::max)(maU, q.x);
                miV = (std::min)(miV, q.y); maV = (std::max)(maV, q.y);
            }
            bbW = maU - miU;
            bbH = maV - miV;
        }
        float bandH4 = bbH * 0.25f;
        float topMinU = 1e9f, topMaxU = -1e9f, botMinU = 1e9f, botMaxU = -1e9f;
        for (const auto& q : poly) {
            if (q.y <= miV + bandH4) {
                topMinU = (std::min)(topMinU, q.x);
                topMaxU = (std::max)(topMaxU, q.x);
            }
            if (q.y >= maV - bandH4) {
                botMinU = (std::min)(botMinU, q.x);
                botMaxU = (std::max)(botMaxU, q.x);
            }
        }
        float topBandW = (std::max)(0.0f, topMaxU - topMinU);
        float botBandW = (std::max)(0.0f, botMaxU - botMinU);

        OrnFrame f;
        std::vector<uint8_t> px, bin;
        float aU, aV, lV, bU0, bV0, bU1, bV1;
        float sigImpl = 0.816f;
        // ★#8103 逐层签名复用: 该层poly未变(拖的是别的线框) → 直接拷旧层
        //   mask+binary(跳过PIP栅格化+10轮blur, ~25ms/层→~0.1ms)
        size_t lsig = 0x9e3779b9u;
        for (const auto& q : poly) {
            uint32_t qx, qy;
            memcpy(&qx, &q.x, 4);
            memcpy(&qy, &q.y, 4);
            lsig = lsig * 1315423911u + qx + qy * 0x85ebca6bu;
        }
        passLayerSigs.push_back(lsig);
        bool reuseL = canReuse && pi < s_prevLayerSigs.size() &&
                      s_prevLayerSigs[pi] == lsig &&
                      oldLayers.size() >= (pi + 1) * layerSz &&
                      pi < oldBinaries.size();
        if (reuseL) {
            px.assign(oldLayers.begin() + (ptrdiff_t)(pi * layerSz),
                      oldLayers.begin() + (ptrdiff_t)((pi + 1) * layerSz));
            bin = oldBinaries[pi];
            // 几何参数仍需提取(bbox/anchor/type 从poly重算, 便宜)
            float miU = 1e9f, maU = -1e9f, miV2 = 1e9f, maV2 = -1e9f;
            for (const auto& q : poly) {
                miU = (std::min)(miU, q.x); maU = (std::max)(maU, q.x);
                miV2 = (std::min)(miV2, q.y); maV2 = (std::max)(maV2, q.y);
            }
            aU = 0; aV = miV2; lV = (std::max)(maV2 - miV2, 1e-4f);
            bU0 = miU; bV0 = miV2; bU1 = maU; bV1 = maV2;
            // 顶端10%带u均值(悬挂点, 与rasterize同口径)
            {
                float bandTop = miV2, bandBot = miV2 + (maV2 - miV2) * 0.10f;
                float uSum = 0; int uN = 0;
                for (const auto& q : poly)
                    if (q.y <= bandBot) { uSum += q.x; ++uN; }
                aU = (uN > 0) ? (uSum / (float)uN)
                              : (miU + maU) * 0.5f;
            }
            sigImpl = s_prevLayerSigmas[pi];
        } else {
        // ★#8091 裙边过渡带按线框大小自适应(风主指令: 不超过线框宽度一半):
        //   UV域比例恒定(屏幕任何缩放下"带≤bbW/2"均成立). 理想带0.024UV
        //   (≈26px@1080宽); 超限则压到bbW/2 → σ_target=band·res/3.33.
        //   (bbW 在本循环已由 poly bbox 算出, 勿用 rasterize 输出
        //    bU1-bU0 — 那是调用后才赋值的未初始化变量!)
        float halfWuv = 0.5f * bbW;
        float bandUv = (std::min)(0.024f, halfWuv);
        float sigTarget = bandUv * (float)s_layerRes / 3.33f;
        rasterizeOrnamentLayer(poly, s_layerRes, px, bin, sigTarget, sigImpl,
                               aU, aV, lV, bU0, bV0, bU1, bV1);
        }
        s_layerSigmas.push_back(sigImpl);
        f.anchorU = aU;
        f.anchorV = aV;
        f.lenV = lV;
        f.bbMinU = bU0;
        f.bbMinV = bV0;
        f.bbMaxU = bU1;
        f.bbMaxV = bV1;
        f.type = classifyOrnament(bU1 - bU0, bV1 - bV0, topBandW, botBandW,
                                  nTops[pi], nBots[pi]);
        // 种子: 悬点坐标 hash (稳定, 拖动线框时连续变化平滑)
        // #8040 多挂饰去相关 (#1697v5): 近邻悬点挂饰若种子相近,
        // 摆动相位/频率近似同步 → 观感"只有一个在摆". 叠加:
        //   (a) 层索引扰动 i*37.7 — 相位差 ≈ T(rad)·Δseed 强制异相;
        //   (b) 打散低位3bit 进孤例桶 [0,8),[16,24)... — 避免同层两挂饰
        //       悬点坐标只差末几位比特时 hash 后种子仍近邻相似
        //       (保持高位随机性, 去相关而对拖动平滑影响极小);
        //   (c) 类型校正 — 同桶强制退到相邻类型中不属于已占类型的桶;
        // 取模 1009(质数<1024) 防 typeAndSeed 高位类型冲突.
        uint32_t su, sv;
        memcpy(&su, &f.anchorU, 4);
        memcpy(&sv, &f.anchorV, 4);
        float seed = (float)((su * 2654435761u ^ sv * 40503u) & 1023u) / 1024.0f * 63.0f
                     + (float)s_detect.frames.size() * 37.7f;
        seed = std::fmod(seed, 1009.0f);
        {
            float b = std::floor(seed / 16.0f);
            seed = b * 16.0f + std::fmod(std::floor(seed) * 5.0f + 3.0f, 8.0f);
            bool clash = false;
            for (const auto& pf : s_detect.frames)
                if ((int)(pf.typeAndSeed / 1024.0f) == (int)f.type &&
                    std::fabs(pf.typeAndSeed - std::floor(pf.typeAndSeed / 1024.0f) * 1024.0f
                              - seed) < 1.0f) { clash = true; break; }
            if (clash) seed += 8.0f;
        }
        f.typeAndSeed = (float)(int)f.type * 1024.0f + seed;
        f.typeAndSeed = (float)(int)f.type * 1024.0f + seed;

        // 层数据 → 拼接数组 (层索引 = frames.size())
        s_layers.insert(s_layers.end(), px.begin(), px.end());
        binaries.push_back(std::move(bin));

        s_detect.frames.push_back(f);
        dbgPrint("[挂饰#1697] #%zu: type=%s nT=%d nB=%d sig=%.2f anchor=(%.3f,%.3f) len=%.3f "
                 "bb=[%.3f,%.3f~%.3f,%.3f] res=%d topW=%.3f botW=%.3f\n",
                 s_detect.frames.size(),
                 f.type == OrnType::Chain ? "链条" :
                 (f.type == OrnType::Pendulum ? "摆锤" :
                  (f.type == OrnType::Tassel ? "吊穗" : "吊坠")),
                 nTops[pi], nBots[pi], sigImpl,
                 f.anchorU, f.anchorV, f.lenV,
                 f.bbMinU, f.bbMinV, f.bbMaxU, f.bbMaxV, s_layerRes,
                 topBandW, botBandW);
    }
    // ★#8103 复用缓存更新: 保存**互斥前**的原始层(邻居线框变化后,
    //   旧的互斥清零结果必须可恢复 → 每次基于最新binaries重跑互斥)
    s_prevLayers = s_layers;
    s_prevBinaries = binaries;
    s_prevLayerSigmas = s_layerSigmas;
    s_prevLayerSigs = passLayerSigs;
    // ── ★#8088 跨层互斥(风主"中间吊坠挖孔"根治) ──
    //   bb嵌套/逼近时(#5烟测坠bb[0.389~0.491]含#2手绘坠[0.422~0.445]),
    //   后draw的mask裙边blur值在邻居本体处>0.02 → 以"原样图+小位移"
    //   覆盖邻居已画的满幅摆动内容 = 邻居图案缺块(挖孔)。
    //   规则(前层优先):
    //     · 层k的mask 在层0..k-1 本体binary(含blur R1 一轮羽化环≈轮廓外
    //       2texel) 处强制清零 → 后draw在邻居本体/羽化环内 discard,
    //       邻居本体满幅摆动内容完整保留;
    //     · 羽化环外层k裙边接管: 层j自己的裙边已衰减到~0.05·A(≈2px),
    //       层k场在该处≈0.1·A(≈4px), 差2~4px < 视觉阈值, 平滑衔接。
    {
        const size_t nL = s_detect.frames.size();
        if (nL > 1) {
            const size_t layerSz = (size_t)s_layerRes * (size_t)s_layerRes;
            for (size_t k = 1; k < nL; ++k) {
                uint8_t* mk = s_layers.data() + k * layerSz;
                size_t cleared = 0;   // ★#8088 互斥清零统计(取证)
                for (size_t j = 0; j < k; ++j) {
                    // binary_j 一次3x3盒模糊 → 羽化环(本体+轮廓外~1texel)
                    std::vector<uint8_t> bi(binaries[j]);
                    {
                        const std::vector<uint8_t> src = bi;
                        for (int y = 0; y < s_layerRes; y++)
                            for (int x = 0; x < s_layerRes; x++) {
                                int s = 0, c = 0;
                                for (int dy = -1; dy <= 1; dy++)
                                    for (int dx = -1; dx <= 1; dx++) {
                                        int yy = y + dy, xx = x + dx;
                                        if (yy < 0 || yy >= s_layerRes ||
                                            xx < 0 || xx >= s_layerRes)
                                            continue;
                                        s += src[(size_t)yy * s_layerRes + xx];
                                        c++;
                                    }
                                bi[(size_t)y * s_layerRes + x] =
                                    (uint8_t)(s / c);
                            }
                    }
                    for (size_t i = 0; i < layerSz; ++i)
                        if (bi[i] > 8) { mk[i] = 0; cleared++; }
                }
                if (cleared)
                    dbgPrint("[挂饰#1697] 互斥: 层%zu mask被前层本体/羽化环清零 %zu texel\n",
                             k, cleared);
            }
        }
    }
    s_detect.valid = true;
    s_detect.lastMs = (int64_t)((platformGetTime() - t0) * 1000.0);
    dbgPrint("[挂饰#1697] 线框识别: %zu 个 (res=%d) %lldms\n",
             s_detect.frames.size(), s_layerRes, (long long)s_detect.lastMs);
    // ★#8040 掩膜实证: 各层非零纹素占比 (>0 证明每层mask真实有内容;
    //   全部正常但视觉仍单摆 → 问题锁定 GPU 索引/归属侧)
    for (size_t i = 0; i < s_detect.frames.size(); ++i) {
        const uint8_t* ly = s_layers.data() + i * (size_t)s_layerRes * (size_t)s_layerRes;
        int nz = 0, total = s_layerRes * s_layerRes;
        for (int p = 0; p < total; ++p) nz += (ly[p] > 0);
        dbgPrint("[挂饰#1697] mask层#%zu: 非零 %d/%d (%.1f%%)\n",
                 i, nz, total, 100.0 * nz / (double)total);
        // ★#8069 TEMP: 层形状 ASCII dump (64x64 下采样, '#'≥128 '+'>0)
        {
            const int step = s_layerRes / 64;
            for (int yy = 0; yy < 64; yy += 2) {
                char row[67];
                for (int xx = 0; xx < 64; ++xx) {
                    uint8_t mxv = 0;
                    for (int dy = 0; dy < step; ++dy)
                        for (int dx = 0; dx < step; ++dx) {
                            int sx = xx * step + dx, sy = yy * step + dy;
                            if (sx < s_layerRes && sy < s_layerRes) {
                                uint8_t v = ly[(size_t)sy * s_layerRes + sx];
                                if (v > mxv) mxv = v;
                            }
                        }
                    row[xx] = mxv >= 128 ? '#' : (mxv > 0 ? '+' : '.');
                }
                row[64] = '\n';
                row[65] = 0;
                dbgPrint("[挂饰#1697] L%zu|%02d %s", i, yy, row);
            }
        }
    }
}

// ============================================================================
// DX11 资源
// ============================================================================
ID3D11VertexShader* s_vs = nullptr;      // 复用 ripples vs_top_left
ID3D11PixelShader* s_psOrn = nullptr;
ID3D11Buffer* s_cb = nullptr;
ID3D11Buffer* s_ornBuf0 = nullptr;       // StructuredBuffer<float4>
ID3D11ShaderResourceView* s_ornSRV0 = nullptr;
ID3D11Buffer* s_ornBuf1 = nullptr;
ID3D11ShaderResourceView* s_ornSRV1 = nullptr;
ID3D11Buffer* s_segBuf = nullptr;        // ★#8102 链段角度 float4[kMax*2]
ID3D11ShaderResourceView* s_segSRV = nullptr;
int s_ornCapacity = 0;

ID3D11Texture2D* s_maskArr = nullptr;    // Texture2DArray R8 (每挂饰一层)
ID3D11ShaderResourceView* s_maskArrSRV = nullptr;
int s_maskArrLayers = 0;                 // 已上传层数/分辨率 (重建判定)
int s_maskArrRes = 0;

ID3D11SamplerState* s_samp = nullptr;
ID3D11SamplerState* s_sampMask = nullptr;
ID3D11RasterizerState* s_rs = nullptr;
ID3D11DepthStencilState* s_dss = nullptr;
ID3D11BlendState* s_bsOpaque = nullptr;

ID3D11Texture2D* s_sceneTex = nullptr;
ID3D11ShaderResourceView* s_sceneSrv = nullptr;
int s_sceneW = 0, s_sceneH = 0;


bool s_inited = false;
int s_shaderGen = -1;   // #1632: 绑定 shaderMgr::version() 热重载代数

// 相位时间 (帧率无关积分; 阵风时加速)
double s_lastTime = 0.0;
float s_phase = 0.0f;

// 风力幅值平滑 (风起渐显/风停淡出)
float s_ampSmooth = 0.0f;
float s_gustSmooth = 0.0f;
// 风向平滑 (角度最短差一阶低通, #7842 同款)
float s_dirX = 1.0f, s_dirY = 0.0f;
bool s_dirInit = false;
// ★#8097(被#8099替代): 松手冲量事件 — 记录(带符号幅值, 激发时刻s_phase口径)
float s_kickAmp = 0.0f;
float s_kickT0 = -100.0f;
// 冲量事件状态机
float s_vPeak = 0.0f;
int s_kickState = 0;   // 0=待机 1=拖拽蓄力

// 文件级 hash01 (原探针lambda提升; 与shader oHash同构)
static inline float ornHash01(float a, float b) {
    float v = sinf(a * 127.1f + b * 311.7f) * 43758.5453f;
    return v - floorf(v);
}

// ★#8102 每帧多段链积分: 段s动力学
//   m_s·θ_s'' = -m_s·ω0²·sinθ_s + kC·(θ_{s-1}-2θ_s+θ_{s+1}) + F_s - c_s·m_s·θ_s'
//   · kC 离散曲率张力 = 段间柔性 (坠/锤 kC 大≈刚体; 链中; 穗低=大甩尾)
//   · m_s 质量分布: 链均匀1.0; 穗上重下轻 lerp(2.2,0.30)
//   · F_s 微风/声浪驱动力 (沿段行波相位滞后 0.55rad/段)
//   · kick = 事件帧 Δω 注入顶端段 (经耦合传播到底端 = 鞭甩)
static void chainStep(float ampSafe, float gustAmp, float kickImpulse) {
    const float gRef = 3.2f;
    double nowT = platformGetTime();
    if (s_lastPhysT < 0.0) s_lastPhysT = nowT;
    float dt = (float)((std::min)(nowT - s_lastPhysT, 0.05));
    s_lastPhysT = nowT;
    if (dt <= 0.0f) return;
    int n = (int)s_detect.frames.size();
    if (n > kMaxOrnaments) n = kMaxOrnaments;
    for (int i = 0; i < n; ++i) {
        const auto& f = s_detect.frames[(size_t)i];
        float sd = f.typeAndSeed - (int)f.type * 1024.0f;
        int ty = (int)f.type;
        float tOm = (ty == 2) ? 0.60f : (ty == 3) ? 1.50f
                  : (ty == 1) ? 1.18f : 1.0f;
        tOm *= 0.85f + ornHash01(sd * 0.73f, 5.19f) * 0.30f;
        float om0 = sqrtf(gRef / (std::max)(f.lenV, 0.006f)) * tOm;
        // 类型参数: 段间耦合kC / 质量分布 / 阻尼c
        float kC, mTop, mBot, cDamp;
        if (ty == 0) {         // 链: 质量均匀, 中等柔性 (可见S形行波弯曲)
            kC = 40.0f; mTop = 1.0f; mBot = 1.0f; cDamp = 0.45f;
        } else if (ty == 1) {  // 坠: 刚体整体摆 (强耦合, 单摆)
            kC = 400.0f; mTop = 1.0f; mBot = 1.0f; cDamp = 0.35f;
        } else if (ty == 2) {  // 锤: 刚体
            kC = 400.0f; mTop = 1.0f; mBot = 0.85f; cDamp = 0.40f;
        } else {               // 穗: 上重下轻 + 高柔性 (底端大甩尾)
            kC = 14.0f; mTop = 2.2f; mBot = 0.30f; cDamp = 0.32f;
        }
        float waveMod = 0.72f + 0.28f *
            sinf(f.anchorU * 6.2831853f / 0.22f - (float)s_phase * 0.30f);
        float thPrev = 0.0f;   // 悬点固定 θ_{-1}=0
        int base = i * kOrnSeg;
        for (int s = 0; s < kOrnSeg; ++s) {
            float hs = (float)s / (float)(kOrnSeg - 1);
            float mS = mTop + (mBot - mTop) * hs;   // 上重下轻质量插值
            // 驱动力: 偏共振主波 + 沿段行波滞后(0.55rad/段) + 双频似噪
            float drive =
                sinf((float)s_phase * om0 * 0.85f + sd * 17.0f - hs * 2.75f) +
                0.28f * sinf((float)s_phase * 0.7f + sd * 3.1f + hs * 1.9f) +
                0.27f * sinf((float)s_phase * 1.31f + sd * 7.7f);
            // ★#8102 力幅标定: F0=10 → 链满风稳态θ≈2.4(共振Q≈2.2, ζ=0.225)
            //   顶到限幅边界; 常规风0.4~0.6→θ≈1.0~1.4 贴近但不饱和
            float F = ampSafe * 10.0f * drive * waveMod *
                      (1.0f + gustAmp * 0.8f);
            // 段间离散曲率张力 (邻段角度差 = 弯曲回复力)
            float thNext = (s + 1 < kOrnSeg) ? s_segTh[base + s + 1] : thPrev;
            float couple = kC * (thPrev - 2.0f * s_segTh[base + s] + thNext);
            // 质量归一加速度 (重段响应慢 = 上重下轻的物理来源)
            float acc = (F + couple) / mS
                        - om0 * om0 * sinf(s_segTh[base + s])
                        - cDamp * om0 * s_segOm[base + s];
            if (kickImpulse != 0.0f && s == 0)
                s_segOm[base] += kickImpulse;   // 冲量注顶端, 耦合传播=鞭甩
            s_segOm[base + s] += acc * dt;
            s_segTh[base + s] += s_segOm[base + s] * dt;
            // 硬限幅(数值稳定; 位移侧ornAmax软限幅是视觉边界)
            float lim = 1.8f + hs * 0.6f;       // 越往下允许越大甩角
            if (s_segTh[base + s] > lim) {
                s_segTh[base + s] = lim;
                if (s_segOm[base + s] > 0.0f) s_segOm[base + s] *= 0.4f;
            } else if (s_segTh[base + s] < -lim) {
                s_segTh[base + s] = -lim;
                if (s_segOm[base + s] < 0.0f) s_segOm[base + s] *= 0.4f;
            }
            thPrev = s_segTh[base + s];
        }
    }
}

bool compilePS(const char* src, ID3D11PixelShader** out) {
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShader(src, "main", "ps_5_0", &blob) || !blob) return false;
    HRESULT hr = g_dx11.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out);
    blob->Release();
    return SUCCEEDED(hr) && *out;
}

void releaseShaders() {
    SAFE_RELEASE(s_psOrn);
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
    if (s_vs && s_psOrn && s_shaderGen == (int)shaderMgr::version())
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
    if (!compilePS(kPSOrn(), &s_psOrn)) return false;

    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 128; // CBOrn
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(g_dx11.device->CreateBuffer(&cbd, nullptr, &s_cb))) return false;

    // StructuredBuffer (容量固定 kMaxOrnaments; 只在数据变化时重建内容)
    if (!s_ornBuf0) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = kMaxOrnaments * 16;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_ornBuf0))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = kMaxOrnaments;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_ornBuf0, &sd, &s_ornSRV0)))
            return false;

        bd.ByteWidth = kMaxOrnaments * 16;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_ornBuf1))) return false;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_ornBuf1, &sd, &s_ornSRV1)))
            return false;

        // ★#8102 链段角度buffer: float4[kMax*2] = (th0..th3),(th4,th5,_,_)
        bd.ByteWidth = kMaxOrnaments * 2 * 16;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_segBuf))) return false;
        sd.Buffer.NumElements = kMaxOrnaments * 2;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_segBuf, &sd, &s_segSRV)))
            return false;
        s_ornCapacity = kMaxOrnaments;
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

// 重建 Texture2DArray (层数/分辨率变化时)
bool rebuildMaskArray() {
    int layers = (int)s_detect.frames.size();
    int res = s_layerRes;
    if (layers <= 0 || res < 8) return false;
    // ★#8104(风主"拖动控制点后没有立刻更新mask"根因): 旧代码在层数/分辨率
    //   不变时直接 return true 跳过上传 — CPU s_layers 已重算(拖点松手后),
    //   但 GPU mask 纹理永是旧内容 = 摆动区域仍按旧线框位置!
    //   现无条件逐层 UpdateSubresource(纹理形状不变时复用纹理对象, 只刷内容)
    bool sameShape = s_maskArr && s_maskArrLayers == layers && s_maskArrRes == res;
    if (!sameShape) {
        SAFE_RELEASE(s_maskArrSRV);
        SAFE_RELEASE(s_maskArr);
        s_maskArrLayers = 0;

        D3D11_TEXTURE2D_DESC td = {};
        td.Width = td.Height = (UINT)res;
        td.MipLevels = 1;
        td.ArraySize = (UINT)layers;
        td.Format = DXGI_FORMAT_R8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_maskArr))) return false;
    }

    // 逐层上传
    for (int L = 0; L < layers; L++) {
        const uint8_t* p = s_layers.data() + (size_t)L * (size_t)res * (size_t)res;
        // ★v9.9(#8098"长链只有顶部小部分摆动"真凶): 细线框(U向宽≈13texel)
        //   被5轮柔边(带宽23px)削峰至mK≈0.22 → 不对称窗bestW=quintic(0.44)
        //   ≈0.31 → 整链位移被削69%只剩~6px! 峰值保底归一: 层内max<200
        //   时整层×200/max — 细链本体拿回bestW=1满幅, 裙边同步展宽(无害).
        {
            int mx = 0;
            const size_t n = (size_t)res * (size_t)res;
            for (size_t j = 0; j < n; ++j) mx = (std::max)(mx, (int)p[j]);
            if (mx >= 8 && mx < 200) {   // ≥8防全空层噪声放大
                std::vector<uint8_t> norm(n);
                float s = 200.0f / (float)mx;
                for (size_t j = 0; j < n; ++j) {
                    int v = (int)(p[j] * s + 0.5f);
                    norm[j] = (uint8_t)(std::min)(255, v);
                }
                UINT subN = D3D11CalcSubresource(0, (UINT)L, 1);
                g_dx11.context->UpdateSubresource(
                    s_maskArr, subN, nullptr, norm.data(), (UINT)res, 0);
                continue;
            }
        }
        // ★★#8080 天案终审: 旧代码 DstSubresource 恒传0 且企图用 BOX 的
        //   front/back 选层 — 但 Texture2DArray 选层必须走 Subresource 索引
        //   (=Mip+Layer*MipLevels), box.z 只对 D3D texture3D 有意义!
        //   结果三层内容全部砸进物理层0互相覆盖 → GPU里只有层0有数据,
        //   另两层恒空 → "只有一个挂饰摆动"(逐层绿探针L1=96/L2=1/L3=6铁证)
        UINT sub = D3D11CalcSubresource(0, (UINT)L, 1);   // mip0, arraySlice=L
        g_dx11.context->UpdateSubresource(s_maskArr, sub, nullptr, p,
                                          (UINT)res, 0);
    }

    // SRV 仅在纹理对象新建时创建(sameShape 复用旧 SRV)
    if (!sameShape) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DXGI_FORMAT_R8_UNORM;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        sd.Texture2DArray.ArraySize = (UINT)layers;
        sd.Texture2DArray.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_maskArr, &sd,
                                                           &s_maskArrSRV)))
            return false;
        s_maskArrLayers = layers;
        s_maskArrRes = res;
    }
    return true;
}

// 上传 StructuredBuffer
void uploadOrnaments() {
    if (!s_ornBuf0 || !s_detect.valid) return;
    static std::vector<float> pad0, pad1;
    pad0.assign((size_t)kMaxOrnaments * 4, 0.0f);
    pad1.assign((size_t)kMaxOrnaments * 4, 0.0f);
    int n = (int)s_detect.frames.size();
    if (n > kMaxOrnaments) n = kMaxOrnaments;
    for (int i = 0; i < n; i++) {
        const auto& f = s_detect.frames[i];
        pad0[i * 4 + 0] = f.anchorU;
        pad0[i * 4 + 1] = f.anchorV;
        pad0[i * 4 + 2] = f.lenV;
        pad0[i * 4 + 3] = f.typeAndSeed;
        pad1[i * 4 + 0] = f.bbMinU;
        pad1[i * 4 + 1] = f.bbMinV;
        pad1[i * 4 + 2] = f.bbMaxU;
        pad1[i * 4 + 3] = f.bbMaxV;
    }
    g_dx11.context->UpdateSubresource(s_ornBuf0, 0, nullptr, pad0.data(), 0, 0);
    g_dx11.context->UpdateSubresource(s_ornBuf1, 0, nullptr, pad1.data(), 0, 0);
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
        {kPSOrn(), "ps_5_0"},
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

bool hasOrnamentCurves() {
    const auto& curves = g_overlay.currentCurves();
    for (const auto& c : curves) {
        if (c.objectKind == ObjectKind::Ornament && c.anchors.size() >= 3)
            return true;
    }
    return false;
}

} // namespace

int precompileShaders() {
    return precompileShadersImpl();
}

bool shouldRun() {
    // ★#8101 TEMP诊断(节流3次): 各gate条件值 — 定位p260605挂饰无效果断点
    static int s_dbgGate = 0;
    if (s_dbgGate++ < 3) {
        bool dis = aq::effectsDisabled();
        bool noDev = !g_dx11.device;
        const auto &cv = g_overlay.currentCurves();
        std::string kinds;
        for (const auto &c : cv)
            kinds += std::to_string((int)c.objectKind) + "/" +
                     std::to_string(c.anchors.size()) + " ";
        dbgPrint("[挂饰#1697] shouldRun: fxDis=%d noDev=%d currentCurves=%zu "
                 "[kind/anchors]=%s img='%s'\n",
                 (int)dis, (int)noDev, cv.size(), kinds.c_str(),
                 g_overlay.currentImage.c_str());
    }
    // #7822: 特效级别=无 — 挂饰摆动全禁
    if (aq::effectsDisabled()) return false;
    if (!g_dx11.device) return false;
    return hasOrnamentCurves();
}

void frame(const Params& p) {
    if (!g_dx11.device || !g_dx11.context || !g_dx11.swapChain) return;
    if (!ensureShaders()) return;

    ImageXform xf = makeImageXform();
    if (!xf.ok) return;

    if (!hasOrnamentCurves()) {
        // ★#8101 TEMP诊断: 风主报告挂饰线框"毫无效果" — 打印当前曲线集
        //   数量与objectKind分布, 定位加载/归属断点 (节流3次)
        static int s_dbgNoOrn = 0;
        if (s_dbgNoOrn++ < 3) {
            const auto &cv = g_overlay.currentCurves();
            std::string kinds;
            for (const auto &c : cv)
                kinds += std::to_string((int)c.objectKind) + "/" +
                         std::to_string(c.anchors.size()) + " ";
            dbgPrint("[挂饰#1697] 无挂饰线框gate: currentCurves=%zu "
                     "[kind/anchors]=%s img='%s'\n",
                     cv.size(), kinds.c_str(),
                     g_overlay.currentImage.c_str());
        }
        return;
    }

    // ── 线框识别: 签名/图片变化时重算 (一次性, 非每帧) ──
    // ★#8103 拖动交互期间跳过重检测(风主指令): 拖点/拖线框/绘制中锚点
    //   每帧变化 → sig每帧不同 → 全量重检测(PIP栅格化512²+10轮blur+互斥,
    //   实测77~166ms/帧) = 拖动卡顿根源! 交互中沿用旧mask继续摆动;
    //   松手/增删控制点(interacting=false)后下一帧 sig变化 → 立即全量更新.
    {
        bool interacting = g_overlay.isDraggingPoint ||
                           g_overlay.isDraggingCurve || g_overlay.isDrawing;
        size_t sig = ornamentCurveSignature(g_overlay.currentCurves());
        if (!interacting &&
            (!s_detect.valid || s_detect.image != g_overlay.currentImage ||
             s_detect.curveSig != sig)) {
            s_layers.clear();
            runDetection();
            uploadOrnaments();
            // 层数组重建 (层数或分辨率变化)
            if (!rebuildMaskArray()) {
                // 重建失败: 保持 invalid, 下帧重试
                s_detect.valid = false;
                return;
            }
        }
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

    // ── 填充 cbuffer (8×float4 行布局, 与 ps_ornament.hlsl 一致) ──
    CBOrn cb = {};
    cb.r0[0] = xf.cx;
    cb.r0[1] = xf.cy;
    cb.r0[2] = xf.dw;
    cb.r0[3] = xf.dh;
    cb.r1[0] = xf.cosR;
    cb.r1[1] = xf.sinR;
    cb.r1[2] = 1.0f;                      // useMask
    cb.r1[3] = s_phase;                   // time
    // ★#8096取证: 坐标基准打印(一次性) — 验证cb坐标系与实际显示矩形
    {
        static bool s_coordOnce = false;
        if (!s_coordOnce && s_detect.frames.size() > 0) {
            s_coordOnce = true;
            dbgPrint("[挂饰#1697] 取证: screen=%dx%d imageCenter=(%.0f,%.0f) "
                     "imageDisp=(%.0f,%.0f) nOrn=%zu\n",
                     g_dx11.width, g_dx11.height, xf.cx, xf.cy, xf.dw, xf.dh,
                     s_detect.frames.size());
        }
    }
    cb.r2[0] = (float)g_dx11.width;
    cb.r2[1] = (float)g_dx11.height;
    cb.r2[2] = s_dirX;
    cb.r2[3] = s_dirY;
    float ampSafe = s_ampSmooth;
    // ★#8096 取证开关: FCC_ORN_MAXAMP=1 强制满风+满阵风+水平风向(摆幅最大
    //   情况渲染分析; 不影响正常路径 — 环境变量仅取证用)
    if (getenv("FCC_ORN_MAXAMP")) {
        ampSafe = 1.0f;
        cb.r2[2] = -1.0f; cb.r2[3] = 0.0f;   // 风向直接写cb(覆盖已填值)
        cb.r3[2] = 1.0f;                     // gust
    }
    if (ampSafe < 1e-4f) ampSafe = 0.0f;  // 无风保护: shader 早退
    {
        // ★#8097→#8099 冲量事件: 松手峰值速度记录→pendulumStep转Δω注入
        //   (位移二阶积分连续 = 无论如何不瞬移; 不再走windAmp包络阶跃)
        float vNow = p.impulseX;              // [-1,1] 已含反向归一速度
        if (fabsf(vNow) > 0.30f) {
            if (s_kickState == 0 || fabsf(vNow) > fabsf(s_vPeak))
                s_vPeak = vNow;
            s_kickState = 1;
        } else if (s_kickState == 1 &&
                   fabsf(vNow) < fmaxf(fabsf(s_vPeak) * 0.35f, 0.10f)) {
            s_kickAmp = fmaxf(-1.0f, fminf(1.0f, s_vPeak * 1.15f));
            s_kickT0 = (float)s_phase;
            s_kickState = 0;
            s_vPeak = 0.0f;
        }
        cb.r5[1] = 0.0f;   // shader独立kick已废(#8097)
        cb.r5[2] = s_kickT0;
        // ★#8099 物理积分: 微风/声浪=驱动力(ampSafe为力幅), kick=Δω冲量
        float kickImpulse = 0.0f;
        if (s_kickAmp != 0.0f && s_kickT0 != s_lastKickT0) {
            kickImpulse = s_kickAmp * 7.0f;   // Δω(速度突增, 位移连续)
            s_lastKickT0 = s_kickT0;
        }
        chainStep(ampSafe, s_gustSmooth, kickImpulse);
    }
    // ★#8102 链段角度上传GPU (float4[kMax*2]: (th0..3),(th4,th5,_,_))
    if (s_segBuf) {
        float pack[kMaxOrnaments * 2 * 4] = {};
        for (int i = 0; i < (int)s_detect.frames.size() && i < kMaxOrnaments; ++i) {
            int base = i * kOrnSeg;
            float* row0 = pack + (size_t)i * 8;
            float* row1 = row0 + 4;
            for (int s = 0; s < kOrnSeg; ++s)
                (s < 4 ? row0[s] : row1[s - 4]) = s_segTh[base + s];
        }
        g_dx11.context->UpdateSubresource(s_segBuf, 0, nullptr, pack, 0, 0);
    }
    cb.r3[0] = ampSafe;                   // windAmp(纯微风, kick已走冲量)
    cb.r3[1] = p.windTurb;                // turbAmp
    cb.r3[2] = s_gustSmooth;              // gustAmp
    cb.r3[3] = (float)((int)s_detect.frames.size());  // ornCount
    // ★#8100 裸bend(不预乘ampSafe): 位移=θ·bend, θ已含风强(F∝ampSafe) —
    //   否则θ∝ampSafe再乘windAmp=ampSafe²双衰减(v9.5旧疾物理版复现,
    //   弱风幅度只剩36% = "摆动微弱几乎看不出来"主因之一)
    cb.r4[0] = p.chainBend;
    cb.r4[1] = p.pendantBend;
    cb.r4[2] = p.pendulumBend;
    cb.r5[0] = p.tasselBend;              // 吊穗 (#8025)
    cb.r7[0] = 0.22f;                     // waveLen: 大范围波浪波长(UV)
    cb.r7[1] = 0.30f;                     // waveSpd: 波浪相速(1/s)

    // #1697 诊断探针(--debug, #1669节流模式)
    {
        static double s_lastProbe = -1.0;
        double nowT = platformGetTime();
        // #8061: kick 振荡活跃期(激发后10s内)探针加密到0.25s —
        // 否则 1Hz 采样看不见 T<1s 的来回摆曲线
        double probeGap =
            (s_kickAmp != 0.0f && (float)s_phase - s_kickT0 < 10.0f) ? 0.25 : 1.0;
        if (nowT - s_lastProbe >= probeGap) {
            s_lastProbe = nowT;
            int nChain = 0, nPend = 0, nPendu = 0, nTassel = 0;
            for (const auto& f : s_detect.frames) {
                if (f.type == OrnType::Chain) nChain++;
                else if (f.type == OrnType::Pendulum) nPendu++;
                else if (f.type == OrnType::Tassel) nTassel++;
                else nPend++;
            }
            dbgPrint("[挂饰#1697] orns=%d (链%d坠%d锤%d穗%d) amp=%.3f "
                     "dir=(%.2f,%.2f) bends=%.4f/%.4f/%.4f/%.4f gust=%.2f ph=%.1f "
                     "px=(%.0f,%.0f)\n",
                     (int)s_detect.frames.size(), nChain, nPend, nPendu, nTassel,
                     cb.r3[0], cb.r2[2], cb.r2[3],
                     cb.r4[0], cb.r4[1], cb.r4[2], cb.r5[0], cb.r3[2], cb.r1[3],
                     cb.r4[0] * (float)xf.dw,        // 链满摆像素(v9.5: 图片显示宽口径, 旧全屏3840虚高3.5x)
                     cb.r4[2] * (float)xf.dh);
            // ★#8040 逐挂饰末端位移仿真 (与 ps_ornament.hlsl 公式严格同源):
            // 每秒打印各挂饰 tip 的有符号水平位移(屏幕像素) — 若三者数值都
            // 在几十px量级且正负交替 → 数学层证明"三个都在摆", 问题只能出在
            // 渲染呈现层; 若某挂饰恒≈0 则公式退化直接暴露。
            auto oHashL = [](float a, float b) -> float {
                float v = sinf(a * 127.1f + b * 311.7f) * 43758.5453123f;
                return v - floorf(v);
            };
            const float gRefC = 3.2f;
            for (size_t i = 0; i < s_detect.frames.size(); ++i) {
                const auto& f = s_detect.frames[i];
                int ty = (int)f.type;
                float sd = f.typeAndSeed - (float)ty * 1024.0f;
                float tOm = (ty == 2) ? 0.60f : (ty == 3) ? 1.50f
                          : (ty == 1) ? 1.18f : 1.0f;
                tOm *= 0.85f + oHashL(sd * 0.73f, 5.19f) * 0.30f;
                float om = sqrtf(gRefC / (std::max)(f.lenV, 0.006f)) * tOm;
                float bendArr[4] = { p.chainBend, p.pendantBend,
                                     p.pendulumBend, p.tasselBend };
                // ★#8102 探针直读底段摆角(与shader θ(h=1)同源)
                int ci = (int)i;
                float combP = (ci < kMaxOrnaments)
                                  ? s_segTh[ci * kOrnSeg + (kOrnSeg - 1)]
                                  : 0.0f;
                float axX = (cb.r2[2] >= 0.0f) ? 1.0f : -1.0f;
                // shader底端位移=θ·bendAmp(裸bend, θ已含风强 #8100)
                float duvTip = axX * combP * bendArr[ty];
                // ★#8090 镜像shader软限幅(挖孔边界): y=x/(1+|x|/L),
                //   L=0.9·3.33σ_layer/res — 探针与PS位移同口径
                {
                    float sigK = (i < s_layerSigmas.size())
                                     ? s_layerSigmas[i] : 3.653f;
                    float amax = 0.9f * 3.33f * sigK / (float)s_layerRes;
                    duvTip = duvTip / (1.0f + fabsf(duvTip) / amax);
                }
                // tip 屏幕像素用图片显示宽 xf.dw 校准(旧版误用全屏宽虚高~3.5x!)
                dbgPrint("[挂饰#1697] #%zu %s seed=%.1f w=%.2frad T=%.2fs "
                         "drv=%+.2f tip=%+.4fUV(%+.0fpx@dispW%.0f)\n",
                         i + 1,
                         ty == 0 ? "链" : ty == 1 ? "坠" : ty == 2 ? "锤" : "穗",
                         sd, om, 6.2831853f / (std::max)(om, 0.01f),
                         combP, duvTip, duvTip * xf.dw, xf.dw);
            }
        }
    }

    // ── 绘制: ★#8069 每挂饰独立 draw call (风主: 不许混在一起!) ──
    //   每层: viewport=该线框bb(外扩8px)投影的屏幕小矩形 + cb.r6.y=层号;
    //   shader 只算/只画这一个线框。SV_Position=RT绝对像素坐标,
    //   小viewport与pixelToImageUV全兼容; 线框间空间分离互不覆写。
    ID3D11RenderTargetView* rtv = g_dx11.msaaRtv ? g_dx11.msaaRtv : g_dx11.rtv;
    {
        static int s_dbgEnv = -1;
        if (s_dbgEnv < 0) {
            char buf[8] = {};
            size_t sz = 0;
            getenv_s(&sz, buf, sizeof(buf), "FCC_ORN_DEBUG");
            // '0'=关 '1'/'2'/'3'=debug视图并只画对应层(取证模式)
            s_dbgEnv = (sz > 0 && buf[0] >= '1' && buf[0] <= '3')
                           ? buf[0] - '0'
                           : 0;
        }
        const float cx = cb.r0[0], cyT = cb.r0[1];   // imageCenter(屏幕px)
        const float dxI = cb.r0[2], dyI = cb.r0[3];  // imageDisp
        const float csR = cb.r1[0], snR = cb.r1[1];  // cos/sin(旋转)
        auto uvToPx = [&](float u, float v, float& sx, float& sy) {
            float lx = (u - 0.5f) * dxI, ly = (v - 0.5f) * dyI;
            sx = cx + csR * lx - snR * ly;
            sy = cyT + snR * lx + csR * ly;
        };
        g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
        g_dx11.context->OMSetBlendState(s_bsOpaque, nullptr, 0xffffffff);
        g_dx11.context->OMSetDepthStencilState(s_dss, 0);
        g_dx11.context->RSSetState(s_rs);
        g_dx11.context->IASetInputLayout(nullptr);
        g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        g_dx11.context->VSSetShader(s_vs, nullptr, 0);
        g_dx11.context->PSSetShader(s_psOrn, nullptr, 0);
        ID3D11SamplerState* samps[2] = { s_samp, s_sampMask ? s_sampMask : s_samp };
        g_dx11.context->PSSetSamplers(0, 2, samps);

        ID3D11ShaderResourceView* srvs[5] = {
            s_sceneSrv,
            s_maskArrSRV ? s_maskArrSRV : s_sceneSrv,
            s_ornSRV0 ? s_ornSRV0 : s_sceneSrv,
            s_ornSRV1 ? s_ornSRV1 : s_sceneSrv,
            s_segSRV ? s_segSRV : s_sceneSrv,   // ★#8102 t4=链段角度
        };
        g_dx11.context->PSSetShaderResources(0, 5, srvs);
        g_dx11.context->PSSetConstantBuffers(0, 1, &s_cb);

        const int nDraw = (int)((std::min))(s_detect.frames.size(),
                                            (size_t)kMaxOrnaments);
        {
            static bool s_once = false;
            if (!s_once && nDraw > 0) {
                s_once = true;
                dbgPrint("[挂饰#1697] ★draw调试: nDraw=%d dbgEnv=%d "
                         "vpW=%.0fx%.0f\n",
                         nDraw, s_dbgEnv, (float)g_dx11.width,
                         (float)g_dx11.height);
            }
        }
        for (int k = 0; k < nDraw; ++k) {
            // 取证模式(1/2/3): 只画指定层
            if (s_dbgEnv >= 1 && k != s_dbgEnv - 1) continue;
            D3D11_VIEWPORT vpw = {};
            vpw.MaxDepth = 1.0f;
            if (s_dbgEnv >= 1) {   // debug视图铺全屏看mask形状
                vpw.Width = (float)g_dx11.width;
                vpw.Height = (float)g_dx11.height;
            } else {
                const auto& f = s_detect.frames[(size_t)k];
                // ★v9.7(#8074裁切感终根因): 旧外扩10/14px << 摆幅(链24~50px
                //   +裙边23px) → 摆动前缘被viewport物理裁断 = "像素裁切感"
                //   +满风实测位移只剩5px(v9.3~v9.5修复全部被卡死无效)!
                //   v9.8复核: 链满摆+kick≈43px + 柔边V向23mask-px≈86屏幕px
                //   (512res下V向1texel=1920/512=3.75px) → 64px临界不足, 96px.
                const float mU = 96.0f / (std::max)(dxI, 96.0f);
                const float mV = 96.0f / (std::max)(dyI, 96.0f);
                float px_[4], py_[4];
                uvToPx(f.bbMinU - mU, f.bbMinV - mV, px_[0], py_[0]);
                uvToPx(f.bbMaxU + mU, f.bbMinV - mV, px_[1], py_[1]);
                uvToPx(f.bbMaxU + mU, f.bbMaxV + mV, px_[2], py_[2]);
                uvToPx(f.bbMinU - mU, f.bbMaxV + mV, px_[3], py_[3]);
                float mnX = px_[0], mxX = px_[0], mnY = py_[0], mxY = py_[0];
                for (int j = 1; j < 4; ++j) {
                    mnX = (std::min)(mnX, px_[j]); mxX = (std::max)(mxX, px_[j]);
                    mnY = (std::min)(mnY, py_[j]); mxY = (std::max)(mxY, py_[j]);
                }
                // 四角外扩2px 容纳mask柔边光栅半像素误差
                vpw.TopLeftX = floorf(mnX) - 2.0f;
                vpw.TopLeftY = floorf(mnY) - 2.0f;
                vpw.Width = ceilf(mxX - mnX) + 6.0f;
                vpw.Height = ceilf(mxY - mnY) + 6.0f;
            }
            g_dx11.context->RSSetViewports(1, &vpw);

            // ★#8067/#8069: r6.x=debug开关 r6.y=本draw挂饰层号(Map前!)
            cb.r6[0] = (s_dbgEnv >= 1) ? 1.0f : 0.0f;
            cb.r6[1] = (float)k;
            // ★#8090 挖孔边界幅(UV): 0.9安全系数 × 权重窗有效带宽
            //   (mK0.9→0.02 = 3.33σ跨) — σ为该层自适应值(#8091),
            //   位移场软限幅渐近此值 = 摆幅永不超出裙边可平滑吸收量
            float sigK = (k < (int)s_layerSigmas.size())
                             ? s_layerSigmas[(size_t)k] : 3.653f;
            cb.r6[2] = 0.9f * 3.33f * sigK / (float)s_layerRes;
            // ★#8102 摆角已走 t4 链段buffer (r7.z 废弃保留0)
            D3D11_MAPPED_SUBRESOURCE mapped;
            if (SUCCEEDED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                memcpy(mapped.pData, &cb, sizeof(cb));
                g_dx11.context->Unmap(s_cb, 0);
            }
            g_dx11.context->Draw(4, 0);
        }

        ID3D11ShaderResourceView* nullSrv[5] = {};
        g_dx11.context->PSSetShaderResources(0, 5, nullSrv);

        // ★#8076 TEMP程序内取证: FCC_ORN_DUMP=1 → 4/7/10s时把呈现面内容
        //   resolve+staging 回读, 灰度降采样 PGM 落盘 D:/work/fcc/temp/
        //   fcc_dump_N.pgm (绕开桌面截屏不可靠: 最小化/DWM/植被色混淆)
        {
            static int s_dumpOn = -1;
            static int s_dumpMode = 1;   // ★#8088 1=旧480x270灰PGM 2=全分辨率PNG
            static int s_saved = 0;
            static double s_t0 = -1.0;
            static double s_nextAt = 4.0;
            static ID3D11Texture2D* s_stg = nullptr;
            static UINT s_stgW = 0, s_stgH = 0;
            if (s_dumpOn < 0) {
                char b[16] = {};
                size_t sz2 = 0;
                getenv_s(&sz2, b, sizeof(b), "FCC_ORN_DUMP");
                if (sz2 > 0 && b[0] == '1' && sz2 == 2) {
                    s_dumpOn = 1;          // 兼容旧档: '1'=4/7/10s PGM
                    s_nextAt = 4.0;
                } else if (sz2 > 0 && b[0] == '2' && sz2 == 2) {
                    // ★#8088 '2'=4/7/10s 全分辨率PNG (风主"多模态"指示:
                    //   裙边40px带宽在1/8降采样PGM下仅5px, 无法目检平滑度)
                    s_dumpOn = 1;
                    s_dumpMode = 2;
                    s_nextAt = 4.0;
                } else if (sz2 > 0) {
                    s_dumpOn = 1;          // 'N'=从第N秒起每3s一张(稳态取证)
                    s_nextAt = (double)atoi(b);
                }
            }
            if (s_dumpOn && s_saved < 3) {
                double nowT = platformGetTime();
                if (s_t0 < 0.0) s_t0 = nowT;
                if (nowT - s_t0 >= s_nextAt && g_dx11.width > 1) {
                    if (!s_stg || s_stgW != (UINT)g_dx11.width ||
                        s_stgH != (UINT)g_dx11.height) {
                        if (s_stg) {
                            s_stg->Release();
                            s_stg = nullptr;
                        }
                        D3D11_TEXTURE2D_DESC sd2 = {};
                        sd2.Width = (UINT)g_dx11.width;
                        sd2.Height = (UINT)g_dx11.height;
                        sd2.MipLevels = 1;
                        sd2.ArraySize = 1;
                        sd2.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                        sd2.SampleDesc.Count = 1;
                        sd2.Usage = D3D11_USAGE_STAGING;
                        sd2.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        if (SUCCEEDED(g_dx11.device->CreateTexture2D(
                                &sd2, nullptr, &s_stg))) {
                            s_stgW = sd2.Width;
                            s_stgH = sd2.Height;
                        }
                    }
                    bool okdump = false;
                    if (s_stg) {
                        if (g_dx11.msaaTex && g_dx11.msaaCount > 1) {
                            g_dx11.context->ResolveSubresource(
                                s_stg, 0, g_dx11.msaaTex, 0,
                                DXGI_FORMAT_B8G8R8A8_UNORM);
                            okdump = true;
                        } else {
                            ID3D11Texture2D* bb = nullptr;
                            if (SUCCEEDED(g_dx11.swapChain->GetBuffer(
                                    0, __uuidof(ID3D11Texture2D),
                                    (void**)&bb)) && bb) {
                                g_dx11.context->CopyResource(s_stg, bb);
                                okdump = true;
                                bb->Release();
                            }
                        }
                    }
                    if (okdump) {
                        D3D11_MAPPED_SUBRESOURCE mp2 = {};
                        if (SUCCEEDED(g_dx11.context->Map(
                                s_stg, 0, D3D11_MAP_READ, 0, &mp2))) {
                            // ★#8088 mode=2: 全分辨率 BGRA→RGBA PNG 落盘
                            if (s_dumpMode == 2) {
                                std::vector<uint8_t> rgba(
                                    (size_t)s_stgW * s_stgH * 4);
                                for (UINT y = 0; y < s_stgH; ++y) {
                                    const uint8_t* row =
                                        (const uint8_t*)mp2.pData +
                                        (size_t)y * mp2.RowPitch;
                                    uint8_t* o = rgba.data() +
                                                 (size_t)y * s_stgW * 4;
                                    for (UINT x = 0; x < s_stgW; ++x) {
                                        o[x * 4 + 0] = row[x * 4 + 2];
                                        o[x * 4 + 1] = row[x * 4 + 1];
                                        o[x * 4 + 2] = row[x * 4 + 0];
                                        o[x * 4 + 3] = row[x * 4 + 3];
                                    }
                                }
                                char pth[MAX_PATH] = {};
                                sprintf_s(pth, sizeof(pth),
                                          "D:/work/fcc/temp/fcc_dump_%d.png",
                                          s_saved);
                                if (stbi_write_png(pth, (int)s_stgW,
                                                   (int)s_stgH, 4,
                                                   rgba.data(),
                                                   (int)s_stgW * 4))
                                    dbgPrint("[挂饰#1697] dump#%d t=%.1fs -> %s (%ux%u PNG)\n",
                                             s_saved, nowT - s_t0, pth,
                                             s_stgW, s_stgH);
                            } else {
                            const int ow = 480, oh = 270;
                            std::vector<uint8_t> gray((size_t)ow * oh);
                            for (int oy = 0; oy < oh; ++oy) {
                                const uint8_t* row =
                                    (const uint8_t*)mp2.pData +
                                    (size_t)(oy * 8) * mp2.RowPitch;
                                for (int ox = 0; ox < ow; ++ox) {
                                    const uint8_t* px =
                                        row + (size_t)(ox * 8) * 4;
                                    gray[(size_t)oy * ow + ox] =
                                        (uint8_t)(((int)px[0] + px[1] +
                                                   px[2]) / 3);
                                }
                            }
                            char pth[MAX_PATH] = {};
                            sprintf_s(pth, sizeof(pth),
                                      "D:/work/fcc/temp/fcc_dump_%d.pgm",
                                      s_saved);
                            FILE* fp = nullptr;
                            if (!fopen_s(&fp, pth, "wb") && fp) {
                                fprintf(fp, "P5\n%d %d\n255\n", ow, oh);
                                fwrite(gray.data(), 1, gray.size(), fp);
                                fclose(fp);
                                dbgPrint("[挂饰#1697] dump#%d t=%.1fs -> %s\n",
                                         s_saved, nowT - s_t0, pth);
                            }
                            }
                            g_dx11.context->Unmap(s_stg, 0);
                            ++s_saved;
                        }
                    }
                    s_nextAt += 3.0;
                }
            }
        }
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
    SAFE_RELEASE(s_maskArrSRV);
    SAFE_RELEASE(s_maskArr);
    s_maskArrLayers = 0;
    s_maskArrRes = 0;
    SAFE_RELEASE(s_ornSRV0);
    SAFE_RELEASE(s_ornBuf0);
    SAFE_RELEASE(s_ornSRV1);
    SAFE_RELEASE(s_ornBuf1);
    SAFE_RELEASE(s_segSRV);
    SAFE_RELEASE(s_segBuf);
    s_ornCapacity = 0;
    s_shaderGen = -1;
    s_lastTime = 0.0;
    s_phase = 0.0f;
    s_ampSmooth = 0.0f;
    s_gustSmooth = 0.0f;
    s_kickAmp = 0.0f;
    s_kickT0 = -100.0f;
    s_vPeak = 0.0f;
    s_kickState = 0;
    s_dirX = 1.0f;
    s_dirY = 0.0f;
    s_dirInit = false;
    s_detect = OrnDetectState{};
    s_layers.clear();
    s_layerRes = 512;
}

} // namespace dx11orn

#endif

