// ============================================================================
// dx11_ornament.cpp — 挂饰 GPU Pixel Shader 摆动
//
// 挂饰为纯 GPU 后处理(非 CPU PBD 布料):
//   每个挂饰线框单独栅格化 R8 mask → Texture2DArray 独立层 → 单 SRV;
//   每帧截屏(sceneTex) → PS 按悬点+类型位移采样 → 不透明写回 RTV。
//
// 类型自动识别: 按线框包围盒形状/大小 + 控制点拓扑
//   Chain 链条    其余全部(柔性S弯甩尾)
//   Tassel 吊穗   顶2~3控制点+底1 / 倒三角(botW < topW×0.6)
//
// 风源: 与 dx11_sway 同一合成 (微风 + 声浪), 由 main_dx11 传入。
//
// 坐标约定 (与 dx11_sway/dx11_ripples 同一空间): mask = 图片 UV [0,1]²
// ============================================================================
#ifdef FCC_USE_DX11

#include "dx11_ornament.h"
#include "dx11_context.h"
#include "adaptive_quality.h"   // 特效级别=无 → 挂饰摆动全禁
#include "curve.h"              // g_overlay, sampleClosedCurve, pointInPolygon
#include "config.h"             // g_config.ornSway*(挂饰摆动倍率)
#include "softbody.h"           // pointInPolygon (PIP 栅格化)
#include "object_kind.h"
#include "viewer.h"
#include "log.h"
#include "platform_time.h"
#include "shader_manager.h"     // shader 外部化+热重载
#include "main_dispatch.h"      // fcc::mainThreadPost (后台编译完成主线程换装)

#include <atomic>
#include <memory>
#include <string>
#include <thread>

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

// shader 外部化 — 源码见 res/shaders/hlsl/ornament/ps_ornament.hlsl
static const char* kPSOrn() { return shaderMgr::getSource("hlsl/ornament/ps_ornament.hlsl", "ornament"); }

// cbuffer 布局 — 必须与 ps_ornament.hlsl 严格一致 (8×float4 = 128 字节)
struct CBOrn {
    float r0[4];   // xy=imageCenter, zw=imageDisp
    float r1[4];   // xy=cosSin, z=useMask, w=time
    float r2[4];   // xy=screenSize, zw=windDir
    float r3[4];   // x=windAmp, y=turbAmp, z=gustAmp, w=挂饰数
    float r4[4];   // x=chainBend, z=tasselBend, y/w=保留
    float r5[4];
    float r6[4];
    float r7[4];   // x=waveLen(1/UV), y=waveSpd
};
static_assert(sizeof(CBOrn) == 128, "CBOrn must be 128 bytes for DX11 cbuffer");

// ============================================================================
// 挂饰线框数据 (CPU, 一次性 — 线框签名或图片变化时重算)
// ============================================================================
// Tassel 枚举值固定=3, 与 GPU typeAndSeed 编码(type*1024+seed) 及
//   shader 分支保持兼容; 槽位1/2保留不使用.
enum class OrnType : int { Chain = 0, Tassel = 3 };

// 每挂饰参数 (上传 ornBuf0/ornBuf1, 与 HLSL 布局一致)
struct OrnFrame {
    // ornBuf0
    float anchorU = 0.5f, anchorV = 0.0f;  // 悬挂点 (线框顶部中心)
    float lenV = 0.1f;                     // 悬点到线框底部挂长 (v 跨度)
    float typeAndSeed = 0.0f;              // type*1024 + seed
    // ornBuf1
    float bbMinU = 0, bbMinV = 0, bbMaxU = 1, bbMaxV = 1;
    // CPU侧
    OrnType type = OrnType::Chain;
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

// 多段链柔性物理(链条质量均匀, 吊穗上重下轻): 每挂饰 NSEG 段链式摆,
//   段间离散曲率张力耦合(kC) = 柔性来源; 质量分布 m_s = 类型差异.
//   位移=二阶积分产物, 微风/声浪=驱动力, kick=事件帧Δω注入 → 永不跳变.
constexpr int kOrnSeg = 6;                                  // 每挂饰段数
float s_segTh[kMaxOrnaments * kOrnSeg] = {};                // 各段摆角θ
float s_segOm[kMaxOrnaments * kOrnSeg] = {};                // 各段角速度θ'
double s_lastPhysT = -1.0;               // 物理积分上次时刻
float s_lastKickT0 = -100.0f;            // 冲量注入去重(事件帧一次性Δω)

// 层数据 (Texture2DArray 每层一张 R8; 全体统一分辨率 — Array 硬性要求)
std::vector<uint8_t> s_layers;           // 层数据拼接 (CPU)
std::vector<float> s_layerSigmas;        // 各层blur σ(texel) — A_max每层独立
int s_layerRes = 512;                    // 当前层数据分辨率 (128时bb仅3texel宽→mask碎裂; 挂饰线框物理尺寸小必须高精)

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

// 类型识别: 按线框形状/大小, 仅两类:
//   Tassel 吊穗  倒三角(botW < topW×0.6)或顶2~3控制点+底1拓扑
//   Chain 链条   其余全部(柔性S弯甩尾, 水滴等一律按链条柔性摆)
// topW/botW: 顶部/底部1/4高度带内线框顶点u范围宽度
OrnType classifyOrnament(float bbW, float bbH, float topBandW, float botBandW,
                         int nTop, int nBot) {
    // 拓扑规则: 顶2~3控制点+底1 = 吊穗/垂柳枝; 其余拓扑→形状规则.
    if ((nTop == 2 || nTop == 3) && nBot == 1) return OrnType::Tassel;
    float aspect = (bbW > 1e-5f) ? (bbH / bbW) : 1.0f;
    // 细长非倒三角(aspect>1.6) = 链条/绳
    if (aspect > 1.6f) return OrnType::Chain;
    // 倒三角(上宽下窄) = 吊穗
    if (botBandW < topBandW * 0.6f && topBandW > 1e-4f) return OrnType::Tassel;
    // 其余 = 链条
    return OrnType::Chain;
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
    // binary = blur 前的本体快照(PIP 硬边):
    //   (a) blur 后 max(blur,binary) 本体削峰保护 — 核再大
    //       本体内部恒 255, 裙边只向外扩不向内削;
    //   (b) 供 runDetection 跨层互斥(邻居本体处清零, 防后 draw 裙边覆盖
    //       邻居满幅摆动内容 = 相邻挂饰"挖孔")
    binary = out;
    // 盒模糊 blurR=1 ×n1轮 + blurR=2 ×n2轮, 按线框宽自适应
    //   (过渡带按线框大小自动判断, 不超过线框宽度一半):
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
    // 本体削峰保护: 裙边外扩由 blur 承担, 本体内部恒满幅
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = (std::max)(out[i], binary[i]);
}

void runDetection() {
    double t0 = platformGetTime();
    s_detect.frames.clear();
    s_detect.valid = false;
    // 逐层复用缓存: 松手后单次重检测只重算变化的层(拖动1线框
    //   =重算1层~25ms; 全量10轮blur+互斥需166ms, 避免松手顿挫感)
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
    // 线框集变化 → 链段状态归零(新检测从静止起步, 防状态错位跳变)
    memset(s_segTh, 0, sizeof(s_segTh));
    memset(s_segOm, 0, sizeof(s_segOm));
    s_lastPhysT = -1.0;

    const auto& curves = g_overlay.currentCurves();
    s_detect.curveSig = ornamentCurveSignature(curves);
    s_detect.image = g_overlay.currentImage;

    // ── Pass 1: 收集挂饰多边形 + 统一层分辨率 (Array 要求全体一致) ──
    std::vector<std::vector<ImVec2>> polys;
    std::vector<int> nTops, nBots;   // 原始控制点拓扑: 顶/底1/4高度带锚点数
    std::vector<std::vector<uint8_t>> binaries;   // 各层本体binary(互斥用)
    std::vector<size_t> passLayerSigs;   // 逐层poly签名(复用判定+缓存)
    int layerRes = 512;   // 固定512: 挂饰bb常仅宽0.03,128res下仅3texel→采样权重碎裂
    for (const auto& c : curves) {
        if (c.objectKind != ObjectKind::Ornament || c.anchors.size() < 3)
            continue;
        if ((int)polys.size() >= kMaxOrnaments)
            break;   // 容量截断
        // densify 8 (与 fxcurvemask 相同采样密度)
        auto poly = sampleClosedCurve(c.anchors, 8, c.isRect);
        if (poly.size() < 3) continue;
        // 拓扑统计须用**原始c.anchors**(控制点), poly是densify采样点不可用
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
        // 逐层签名复用: 该层poly未变(拖的是别的线框) → 直接拷旧层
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
        // 裙边过渡带按线框大小自适应(不超过线框宽度一半):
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
        // 多挂饰去相关: 近邻悬点挂饰若种子相近,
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

        // 层数据 → 拼接数组 (层索引 = frames.size())
        s_layers.insert(s_layers.end(), px.begin(), px.end());
        binaries.push_back(std::move(bin));

        s_detect.frames.push_back(f);
        dbgPrint("[挂饰#1697] #%zu: type=%s nT=%d nB=%d sig=%.2f anchor=(%.3f,%.3f) len=%.3f "
                 "bb=[%.3f,%.3f~%.3f,%.3f] res=%d topW=%.3f botW=%.3f\n",
                 s_detect.frames.size(),
                 f.type == OrnType::Tassel ? "吊穗" : "链条",
                 nTops[pi], nBots[pi], sigImpl,
                 f.anchorU, f.anchorV, f.lenV,
                 f.bbMinU, f.bbMinV, f.bbMaxU, f.bbMaxV, s_layerRes,
                 topBandW, botBandW);
    }
    // 复用缓存更新: 保存**互斥前**的原始层(邻居线框变化后,
    //   旧的互斥清零结果必须可恢复 → 每次基于最新binaries重跑互斥)
    s_prevLayers = s_layers;
    s_prevBinaries = binaries;
    s_prevLayerSigmas = s_layerSigmas;
    s_prevLayerSigs = passLayerSigs;
    // ── 跨层互斥(防相邻挂饰"挖孔") ──
    //   bb嵌套/逼近时, 后draw的mask裙边blur值在邻居本体处>0.02 →
    //   以"原样图+小位移"覆盖邻居已画的满幅摆动内容 = 邻居图案缺块(挖孔)。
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
                        if (bi[i] > 8) mk[i] = 0;
                }
            }
        }
    }
    s_detect.valid = true;
    s_detect.lastMs = (int64_t)((platformGetTime() - t0) * 1000.0);
    dbgPrint("[挂饰#1697] 线框识别: %zu 个 (res=%d) %lldms\n",
             s_detect.frames.size(), s_layerRes, (long long)s_detect.lastMs);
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
ID3D11Buffer* s_segBuf = nullptr;        // 链段角度 float4[kMax*2]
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
int s_shaderGen = -1;   // 绑定 shaderMgr::version() 热重载代数

// 相位时间 (帧率无关积分; 阵风时加速)
double s_lastTime = 0.0;
float s_phase = 0.0f;

// 风力幅值平滑 (风起渐显/风停淡出)
float s_ampSmooth = 0.0f;
float s_gustSmooth = 0.0f;
// 风向平滑 (角度最短差一阶低通)
float s_dirX = 1.0f, s_dirY = 0.0f;
bool s_dirInit = false;
// 松手冲量事件 — 记录(带符号幅值, 激发时刻s_phase口径)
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

// 每帧多段链积分: 段s动力学
//   m_s·θ_s'' = -m_s·ω0²·sinθ_s + kC·(θ_{s-1}-2θ_s+θ_{s+1}) + F_s - c_s·m_s·θ_s'
//   · kC 离散曲率张力 = 段间柔性 (链中 kC=40; 穗低=大甩尾)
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
        float tOm = (ty == 3) ? 1.50f : 1.0f;
        tOm *= 0.85f + ornHash01(sd * 0.73f, 5.19f) * 0.30f;
        float om0 = sqrtf(gRef / (std::max)(f.lenV, 0.006f)) * tOm;
        // 类型参数: 段间耦合kC / 质量分布 / 阻尼c (×全局倍率 g_config.orn*)
        float kC, mTop, mBot, cDamp;
        if (ty == 3) {          // 穗: 上重下轻 + 高柔性 (底端大甩尾)
            kC = 14.0f; mTop = 2.2f; mBot = 0.30f; cDamp = 0.32f;
        } else {                // 链(含原坠/锤线框): 质量均匀, 中等柔性
            kC = 40.0f; mTop = 1.0f; mBot = 1.0f; cDamp = 0.45f;
        }
        kC *= (std::max)(g_config.ornSwayFlex, 0.05f);
        cDamp *= (std::max)(g_config.ornSwayDamp, 0.05f);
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
            // 力幅标定: F0=10 → 链满风稳态θ≈2.4(共振Q≈2.2, ζ=0.225)
            //   顶到限幅边界; 常规风0.4~0.6→θ≈1.0~1.4 贴近但不饱和
            float F = ampSafe * 10.0f * drive * waveMod *
                      (1.0f + gustAmp * 0.8f);
            F *= (std::max)(g_config.ornSwayAmp, 0.0f);   // 摆动幅度倍率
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

// (#2349) compilePS已随bg Create*违规修复移除(全部编译走blob并行路径)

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
    // #10138 热重载查询化: 主线程不做 D3DCompile。有可用shader→继续渲染
    // (后台重建期间旧版继续出图); 无→派发后台首编, 完成前跳过挂饰pass。
    if (s_vs && s_psOrn && s_inited) return true;
    kickBgCompile();
    return false;
}


// 重建 Texture2DArray (层数/分辨率变化时)
bool rebuildMaskArray() {
    int layers = (int)s_detect.frames.size();
    int res = s_layerRes;
    if (layers <= 0 || res < 8) return false;
    // 层数/分辨率不变时也必须无条件逐层 UpdateSubresource — CPU s_layers
    //   已随拖点松手重算, 跳过上传会使 GPU mask 停留在旧线框位置。
    //   (纹理形状不变时复用纹理对象, 只刷内容)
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
        // 峰值保底归一: 细线框(宽≈13texel)经多轮柔边(带宽23px)削峰后
        //   mK≈0.22, 不对称窗会把整链位移进一步削减 → 层内max<200时
        //   整层×200/max — 细链本体拿回bestW=1满幅, 裙边同步展宽(无害).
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
        // Texture2DArray 选层必须走 Subresource 索引
        //   (=Mip+Layer*MipLevels); BOX 的 front/back 只对 D3D texture3D
        //   有意义, 不可用于选层。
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

    if (g_dx11.sceneTex) {
        // #9656: 离屏 sceneTex 直拷 (MSAA 已移除)
        g_dx11.context->CopyResource(s_sceneTex, g_dx11.sceneTex);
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
    // (#2424) 组内并行: 串行收集任务→并行编译(标签=文件rel/embed合成名)
    struct Item { const char* src; const char* target; const char* label; };
    const Item items[] = {
        {shaderMgr::getSource("hlsl/ripples/vs_top_left.hlsl", "ripples"), "vs_5_0", "hlsl/ripples/vs_top_left.hlsl"},
        {kPSOrn(), "ps_5_0", "embed:ornament/ps_orn"},
    };
    std::vector<Dx11ShTask> tasks;
    tasks.reserve(sizeof(items) / sizeof(items[0]));
    for (const auto& it : items) {
        if (!it.src) continue;
        Dx11ShTask t;
        t.src = it.src;
        t.entry = "main";
        t.target = it.target;
        t.label = it.label;
        tasks.push_back(std::move(t));
    }
    return dx11PrecompileTasksParallel(tasks);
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

// ---- 资源热重载: 后台编译 + 主线程换装 (#10138) ----
static std::atomic<bool> s_bgInflight{false};
static int s_bgTriedGen = -1;

bool tryBeginBgCompile() {
    bool idle = false;
    return s_bgInflight.compare_exchange_strong(idle, true);
}
void endBgCompile() { s_bgInflight.store(false); }

void ShaderBuild::release() {
    if (vs) vs->Release();
    if (ps) ps->Release();
    *this = ShaderBuild{};
}

// 任意线程: 收集源码快照(getSourceCopy 锁内拷贝)后**并行编译**产blob
// (#2349; 零设备Create*调用 — #2217/#2228铁律: Create*Shader与主线程
// Present并发在NVIDIA驱动有崩溃路径, Create*归主线程adoptShaders)。
// 失败保留旧 shader。
bool compileShadersBg(ShaderBuild& b) {
    if (!g_dx11.device) return false;
    std::string vsSrc, psSrc;
    if (!shaderMgr::getSourceCopy("hlsl/ripples/vs_top_left.hlsl", "ripples", vsSrc) ||
        !shaderMgr::getSourceCopy("hlsl/ornament/ps_ornament.hlsl", "ornament", psSrc)) {
        dbgPrint("[orn] 热重载bg: shader 源文件缺失\n");
        return false;
    }
    Dx11ShTask tasks[2];
    tasks[0].src = std::move(vsSrc);
    tasks[0].entry = "main"; tasks[0].target = "vs_5_0";
    tasks[1].src = std::move(psSrc);
    tasks[1].entry = "main"; tasks[1].target = "ps_5_0";
    std::vector<Dx11ShTask> tv(tasks, tasks + 2);
    std::vector<ID3DBlob*> blobs;
    if (!dx11CompileShadersParallel(tv, blobs)) {
        for (auto* p : blobs) if (p) p->Release();
        dbgPrint("[orn] 热重载bg: shader 编译失败, 保留旧shader\n");
        return false;
    }
    b.release();
    b.vs = blobs[0];
    b.ps = blobs[1];
    return true;
}

// 主线程: 换装(blob→Create*Shader+全成功才替换+建 CB/sampler;
// 失败/不完整自清保留旧)。(#2349) Create*收归主线程(#2217/#2228铁律)。
void adoptShaders(ShaderBuild& b) {
    if (!g_dx11.device || !b.vs || !b.ps) {
        dbgPrint("[orn] 热重载: 换装产物不完整, 保留旧shader\n");
        b.release();
        return;
    }
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    bool ok =
        SUCCEEDED(g_dx11.device->CreateVertexShader(
            b.vs->GetBufferPointer(), b.vs->GetBufferSize(), nullptr, &vs)) &&
        vs &&
        SUCCEEDED(g_dx11.device->CreatePixelShader(
            b.ps->GetBufferPointer(), b.ps->GetBufferSize(), nullptr, &ps)) &&
        ps;
    if (!ok) {
        if (vs) vs->Release();
        if (ps) ps->Release();
        b.release();
        dbgPrint("[orn] 热重载: 主线程 Create 失败, 保留旧shader\n");
        return;
    }
    SAFE_RELEASE(s_vs);
    SAFE_RELEASE(s_psOrn);
    s_vs = vs; s_psOrn = ps;
    b.release();   // blob 使命完成(对象已建), 全量释放
    s_shaderGen = (int)shaderMgr::version();

    if (!s_cb) {
        D3D11_BUFFER_DESC cbd = {};
        cbd.ByteWidth = 128; // CBOrn
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&cbd, nullptr, &s_cb);
    }

    // StructuredBuffer (容量固定 kMaxOrnaments; 只在数据变化时重建内容)
    if (!s_ornBuf0) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = kMaxOrnaments * 16;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_ornBuf0))) return;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = kMaxOrnaments;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_ornBuf0, &sd, &s_ornSRV0)))
            return;

        bd.ByteWidth = kMaxOrnaments * 16;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_ornBuf1))) return;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_ornBuf1, &sd, &s_ornSRV1)))
            return;

        // 链段角度buffer: float4[kMax*2] = (th0..th3),(th4,th5,_,_)
        bd.ByteWidth = kMaxOrnaments * 2 * 16;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_segBuf))) return;
        sd.Buffer.NumElements = kMaxOrnaments * 2;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_segBuf, &sd, &s_segSRV)))
            return;
        s_ornCapacity = kMaxOrnaments;
    }

    if (!s_samp) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;   // 零初始化MaxLOD=0会钳死SampleLevel的mip (#2192)
        g_dx11.device->CreateSamplerState(&sd, &s_samp);
    }

    if (!s_sampMask) {
        D3D11_SAMPLER_DESC sdMask = {};
        sdMask.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sdMask.AddressU = sdMask.AddressV = sdMask.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sdMask.MaxLOD = D3D11_FLOAT32_MAX;   // #2192: MaxLOD=0钳死mask mip采样
        g_dx11.device->CreateSamplerState(&sdMask, &s_sampMask);
    }

    if (!s_rs) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        g_dx11.device->CreateRasterizerState(&rd, &s_rs);
    }

    if (!s_dss) {
        D3D11_DEPTH_STENCIL_DESC dd = {};
        dd.DepthEnable = FALSE;
        g_dx11.device->CreateDepthStencilState(&dd, &s_dss);
    }

    if (!s_bsOpaque) {
        D3D11_BLEND_DESC bd = {};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&bd, &s_bsOpaque);
    }
    s_inited = true;
    dbgPrint("[orn] 热重载: shader 重建成功\n");
}

// 首编后台派发: 主线程 ensureShaders 发现无可用 shader 时调用。
void kickBgCompile() {
    unsigned v = shaderMgr::version();
    if (s_bgTriedGen == (int)v) return;
    if (!tryBeginBgCompile()) return;
    s_bgTriedGen = (int)v;
    std::thread([] {
        auto b = std::make_shared<ShaderBuild>();
        bool ok = compileShadersBg(*b);
        fcc::mainThreadPost([b, ok] {
            if (ok) adoptShaders(*b);
            else b->release();
            endBgCompile();
        });
    }).detach();
}

int precompileShaders() {
    return precompileShadersImpl();
}

bool shouldRun() {
    if (aq::effectsDisabled()) return false;
    if (!g_dx11.device) return false;
    return hasOrnamentCurves();
}

void frame(const Params& p) {
    if (!g_dx11.device || !g_dx11.context || !g_dx11.swapChain) return;
    if (!ensureShaders()) return;

    ImageXform xf = makeImageXform();
    if (!xf.ok) return;

    if (!hasOrnamentCurves()) return;

    // ── 线框识别: 签名/图片变化时重算 (一次性, 非每帧) ──
    // 拖动交互期间跳过重检测: 拖点/拖线框/绘制中锚点每帧变化 → sig每帧
    //   不同 → 全量重检测(PIP栅格化512²+10轮blur+互斥, 77~166ms/帧)会卡顿;
    //   交互中沿用旧mask继续摆动; 松手/增删控制点后下一帧立即全量更新.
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

    float tau = (p.windAmp > s_ampSmooth) ? 0.25f : 0.6f;   // 快起慢收
    float alpha = 1.0f - expf(-dt / tau);
    s_ampSmooth += (p.windAmp - s_ampSmooth) * alpha;
    float gTau = (p.gustAmp > s_gustSmooth) ? 0.12f : 0.4f;
    float gAlpha = 1.0f - expf(-dt / gTau);
    s_gustSmooth += (p.gustAmp - s_gustSmooth) * gAlpha;

    // 风向最短差一阶低通 (τ=0.45s)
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
    cb.r2[0] = (float)g_dx11.width;
    cb.r2[1] = (float)g_dx11.height;
    cb.r2[2] = s_dirX;
    cb.r2[3] = s_dirY;
    float ampSafe = s_ampSmooth;
    if (ampSafe < 1e-4f) ampSafe = 0.0f;  // 无风保护: shader 早退
    {
        // 冲量事件: 松手峰值速度记录→chainStep转Δω注入
        //   (位移二阶积分连续 = 无论如何不瞬移)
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
        cb.r5[1] = 0.0f;   // 未使用(kick走冲量路径)
        cb.r5[2] = s_kickT0;
        // 物理积分: 微风/声浪=驱动力(ampSafe为力幅), kick=Δω冲量
        float kickImpulse = 0.0f;
        if (s_kickAmp != 0.0f && s_kickT0 != s_lastKickT0) {
            kickImpulse = s_kickAmp * 7.0f;   // Δω(速度突增, 位移连续)
            s_lastKickT0 = s_kickT0;
        }
        chainStep(ampSafe, s_gustSmooth, kickImpulse);
    }
    // 链段角度上传GPU (float4[kMax*2]: (th0..3),(th4,th5,_,_))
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
    // 裸bend(不预乘ampSafe): 位移=θ·bend, θ已含风强(F∝ampSafe) —
    //   否则θ∝ampSafe再乘windAmp=ampSafe²双衰减, 弱风幅度过小
    cb.r4[0] = p.chainBend;
    cb.r4[2] = p.tasselBend;              // 吊穗
    cb.r7[0] = 0.22f;                     // waveLen: 大范围波浪波长(UV)
    cb.r7[1] = 0.30f;                     // waveSpd: 波浪相速(1/s)


    // ── 绘制: 每挂饰独立 draw call ──
    //   每层: viewport=该线框bb(外扩8px)投影的屏幕小矩形 + cb.r6.y=层号;
    //   shader 只算/只画这一个线框。SV_Position=RT绝对像素坐标,
    //   小viewport与pixelToImageUV全兼容; 线框间空间分离互不覆写。
    ID3D11RenderTargetView* rtv = g_dx11.rtv;
    {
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
            s_segSRV ? s_segSRV : s_sceneSrv,   // t4=链段角度
        };
        g_dx11.context->PSSetShaderResources(0, 5, srvs);
        g_dx11.context->PSSetConstantBuffers(0, 1, &s_cb);

        const int nDraw = (int)((std::min))(s_detect.frames.size(),
                                            (size_t)kMaxOrnaments);
        for (int k = 0; k < nDraw; ++k) {
            const auto& f = s_detect.frames[(size_t)k];
            D3D11_VIEWPORT vpw = {};
            vpw.MaxDepth = 1.0f;
            // viewport 外扩须覆盖最大摆幅: 链满摆+kick≈43px + 柔边V向
            //   23mask-px≈86屏幕px(512res下1texel≈3.75px@1920宽) → 取96px。
            //   外扩不足时摆动前缘被viewport物理裁断且位移被钳制。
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
            g_dx11.context->RSSetViewports(1, &vpw);

            // r6.y=本draw挂饰层号(Map前!)
            cb.r6[1] = (float)k;
            // 挖孔边界幅(UV): 0.9安全系数 × 权重窗有效带宽
            //   (mK0.9→0.02 = 3.33σ跨) — σ为该层自适应值,
            //   位移场软限幅渐近此值 = 摆幅永不超出裙边可平滑吸收量
            float sigK = (k < (int)s_layerSigmas.size())
                             ? s_layerSigmas[(size_t)k] : 3.653f;
            cb.r6[2] = 0.9f * 3.33f * sigK / (float)s_layerRes;
            // 摆角已走 t4 链段buffer (r7.z 废弃保留0)
            D3D11_MAPPED_SUBRESOURCE mapped;
            if (SUCCEEDED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                memcpy(mapped.pData, &cb, sizeof(cb));
                g_dx11.context->Unmap(s_cb, 0);
            }
            g_dx11.context->Draw(4, 0);
        }

        ID3D11ShaderResourceView* nullSrv[5] = {};
        g_dx11.context->PSSetShaderResources(0, 5, nullSrv);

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

