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
#include "texture_cache.h"      // g_pixelCache (识别读图像像素)
#include "viewer.h"
#include "config.h"             // v6: windFrequency/windForceMax 图片独立参数(#8034)
#include "sway_recog_gpu.h"     // v10: GPU Compute Shader 识别 (本文件仅消费)
#include "log.h"
#include "platform_time.h"
#include "shader_manager.h"     // #1632: shader 外部化+热重载
#include "clipper2/clipper.h"   // #1694: 密林冠轮廓成片化 (Clipper2 union)

#include <algorithm>
#include <cmath>
#include <cstdint>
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
// v10 识别 = 纯 GPU Compute Shader (sway_recog_gpu / cs_recog_a|b.hlsl)
//   CPU 完全退出识别算法 — 本文件只消费结果 (实体表/线条/高度场)
//   物理数据: 树干1曲线+树冠封闭1曲线+垂柳枝条带宽+草叶带宽 (#8086)
// ============================================================================
// 线条: x=中心u, yRoot=根v, yTop=顶v, halfW=半宽u (符号编码槽位 >0=forest)
using SwayLine = swayrecog::SwayLine;

// 高度场: 全mask每列 根→顶归一 (根0→顶1), 256×256 RGBA8
//   R=forest高度 G=grass高度 (根0→顶1, h²杠杆用)
//   B=forest列底距 A=grass列底距 (r29e: 像素到该列mask底缘的绝对UV距离 —
//   rootLock 边界条件: 地面附近位移绝对锁定, 根治跨叶劫持导致的草根乱动)
// — v3: 整片 mask 都参与 h²杠杆摆动, 不再只有线条附近窄带
constexpr int kHeightRes = 256;
struct HeightField {
    std::vector<uint8_t> data;    // 256*256*4
    bool valid = false;
};
HeightField s_height;


// 线条识别状态 (识别触发条件: 图片/mask签名变化)
struct LineDetectState {
    std::vector<SwayLine> lines;      // 识别出的线条
    std::vector<swayrecog::Curve> curves;  // 物理数据曲线 (叠加显示 #1694)
    std::string image;                // 识别时的图片
    size_t forestSig = 0;             // mask签名
    size_t grassSig = 0;
    int imgW = 0, imgH = 0;           // 参与识别的像素尺寸
    bool valid = false;
    int64_t lastMs = 0;
};
LineDetectState s_detect;

// 高度场生成: 每 mask 列扫描 cpuData → 覆盖范围 [vLo(顶), vHi(根)],
// h=(vHi-v)/span 归一写入 RG (线性空间, 采样时 255→1);
// bottomDist=(vHi-v) 绝对距离写 BA (r29e 根锁边界条件). 列间平滑.
static void buildHeightField() {
    s_height.data.assign((size_t)kHeightRes * kHeightRes * 4, 0);
    for (auto slot : { fxcurvemask::Slot::Forest, fxcurvemask::Slot::Grass }) {
        const uint8_t* maskCpu = fxcurvemask::cpuData(slot);
        int mres = fxcurvemask::resolution(slot);
        if (!maskCpu || mres < 8) continue;
        int chH = (slot == fxcurvemask::Slot::Forest) ? 0 : 1;   // R/G 高度
        int chD = (slot == fxcurvemask::Slot::Forest) ? 2 : 3;   // B/A 底距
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
                float bDist = vHi - v;              // 到列底缘绝对距离 (UV)
                if (h < 0) h = 0;
                if (h > 1) h = 1;
                if (bDist < 0) bDist = 0;
                if (bDist > 1) bDist = 1;
                size_t idx = ((size_t)y * kHeightRes + x) * 4;
                s_height.data[idx + chH] = (uint8_t)(h * 255.0f + 0.5f);
                s_height.data[idx + chD] = (uint8_t)(bDist * 255.0f + 0.5f);
            }
        }
    }
    // 列间横向平滑 (半径1, 单次盒滤波 — 保根顶结构, 去单列尖刺; 4通道全平滑)
    {
        std::vector<uint8_t> tmp = s_height.data;
        for (int y = 0; y < kHeightRes; y++)
            for (int x = 0; x < kHeightRes; x++)
                for (int ch = 0; ch < 4; ch++) {
                    int s = 0, n = 0;
                    for (int dx = -1; dx <= 1; dx++) {
                        int xx = x + dx;
                        if (xx < 0 || xx >= kHeightRes) continue;
                        s += tmp[((size_t)y * kHeightRes + xx) * 4 + ch];
                        n++;
                    }
                    s_height.data[((size_t)y * kHeightRes + x) * 4 + ch] =
                        (uint8_t)(s / n);
                }
    }
    s_height.valid = true;
    // 诊断: 非零高度占比+均值 (空场=h全0 → GPU位移全零无效果)
    size_t nzF = 0, nzG = 0;
    float sumF = 0.0f, sumG = 0.0f;
    for (size_t i = 0; i < (size_t)kHeightRes * kHeightRes; i++) {
        float f = s_height.data[i * 4] / 255.0f;
        float g = s_height.data[i * 4 + 1] / 255.0f;
        if (f > 0.02f) { nzF++; sumF += f; }
        if (g > 0.02f) { nzG++; sumG += g; }
    }
    size_t total = (size_t)kHeightRes * kHeightRes;
    dbgPrint("[摆动#1694] 高度场: forest %.1f%% (均值%.2f) grass %.1f%% (均值%.2f)\n",
             100.0 * nzF / total, nzF ? sumF / nzF : 0.0f,
             100.0 * nzG / total, nzG ? sumG / nzG : 0.0f);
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
// ============================================================================
// v10 植株实体 = swayrecog::Entity (GPU CS 分型: 松/柳/阔叶/灌木 +
//   长叶/短叶/芦苇/苜蓿; 树干/树冠/柳枝/草叶物理数据曲线见 sway_recog_gpu)
// ============================================================================
using SwayEntity = swayrecog::Entity;
std::vector<SwayEntity> s_entities;
constexpr int kMaxEntities = 2048;   // 1024/槽 ×2 (#1694 一棵一棵: 种子粒度
                                     //   提升后实体上限同步扩容)

// ============================================================================
// r27d: 草叶物理曲线 GPU 表 — 摆动位移直接消费曲线数据 (风主: 摆动和显示的
//   黄色线条必须同源!)。CPU 侧仅把识别结果 (CK_Blade 曲线, 已过校验) 打包:
//     点表 (u, v, halfW, t): t=根→梢弧长参数 0..1
//     头表A (ptOff, nPt, species, areaN) / 头表B (rootU, rootV, 0, 0)
//     128² CSR 网格 (cell→曲线索引) — ps_sway 每像素 3×3 邻域查最近曲线段
// ============================================================================
constexpr int kCurveGridRes = 128;
constexpr int kMaxCurvePtGpu = 65536;
constexpr int kMaxCurveCntGpu = 4096;
constexpr int kMaxCurveIdxGpu = 1 << 18;
struct CurveGpuBufs {
    ID3D11Buffer* pts = nullptr;
    ID3D11ShaderResourceView* ptsSrv = nullptr;
    ID3D11Buffer* hdrA = nullptr;
    ID3D11ShaderResourceView* hdrASrv = nullptr;
    ID3D11Buffer* hdrB = nullptr;
    ID3D11ShaderResourceView* hdrBSrv = nullptr;
    ID3D11Texture2D* grid = nullptr;
    ID3D11ShaderResourceView* gridSrv = nullptr;
    ID3D11Buffer* idx = nullptr;
    ID3D11ShaderResourceView* idxSrv = nullptr;
    int count = 0;                // 已上传曲线数 (0=表空, shader 跳过)
};
CurveGpuBufs s_cg;

// r29g4: 最近链场烘焙 (512² RGBA32F) + CPU 每帧链θ表 — PS O(1) 采样
// v11: +次近链场 (top-2) — PS 双链 1/(d²+ε) 连续混合 (链间无硬切换=无撕裂)
constexpr UINT kNearRes = 512;
ID3D11Texture2D* s_nearTex = nullptr;        // UAV(CS写) + SRV(PS读)
ID3D11UnorderedAccessView* s_nearUav = nullptr;
ID3D11ShaderResourceView* s_nearSrv = nullptr;
ID3D11Texture2D* s_nearTexB = nullptr;       // v11: 次近链场
ID3D11UnorderedAccessView* s_nearUavB = nullptr;
ID3D11ShaderResourceView* s_nearSrvB = nullptr;
ID3D11ComputeShader* s_bakeCS = nullptr;     // csBakeNearest
ID3D11Buffer* s_bakeCb = nullptr;            // BakeCB (b1)
int s_bakeGen = -1;                          // shaderMgr 热重载代
ID3D11Buffer* s_thetaBuf = nullptr;          // 每链 θ (动态)
ID3D11ShaderResourceView* s_thetaSrv = nullptr;
int s_thetaCapacity = 0;
// r29g4 风场快照 + 链根数组 (buildCurveGpuTable 填, uploadThetaTable 用)
static std::vector<float> s_chainRootUV;     // 2×chainN (根 u,v)
static float s_baseFreqCur = 0.8f;
static float p_windTurb = 0.0f;

void releaseNearField() {
    SAFE_RELEASE(s_nearSrv);
    SAFE_RELEASE(s_nearUav);
    SAFE_RELEASE(s_nearTex);
    SAFE_RELEASE(s_nearSrvB);
    SAFE_RELEASE(s_nearUavB);
    SAFE_RELEASE(s_nearTexB);
    SAFE_RELEASE(s_bakeCS);
    SAFE_RELEASE(s_bakeCb);
    SAFE_RELEASE(s_thetaSrv);
    SAFE_RELEASE(s_thetaBuf);
    s_thetaCapacity = 0;
    s_bakeGen = -1;
}

void releaseCurveGpu() {
    SAFE_RELEASE(s_cg.ptsSrv);  SAFE_RELEASE(s_cg.pts);
    SAFE_RELEASE(s_cg.hdrASrv); SAFE_RELEASE(s_cg.hdrA);
    SAFE_RELEASE(s_cg.hdrBSrv); SAFE_RELEASE(s_cg.hdrB);
    SAFE_RELEASE(s_cg.gridSrv); SAFE_RELEASE(s_cg.grid);
    SAFE_RELEASE(s_cg.idxSrv);  SAFE_RELEASE(s_cg.idx);
    s_cg.count = 0;
}

void buildCurveGpuTable() {
    // ── 收集草叶曲线 (显示的黄色曲线 = 同一数据源) ──
    static std::vector<float> pts, hdrA, hdrB;
    pts.clear(); hdrA.clear(); hdrB.clear();
    pts.reserve((size_t)kMaxCurvePtGpu * 4);
    hdrA.reserve((size_t)kMaxCurveCntGpu * 4);
    hdrB.reserve((size_t)kMaxCurveCntGpu * 4);
    struct BBox { float u0 = 1, v0 = 1, u1 = 0, v1 = 0; };
    static std::vector<BBox> boxes;
    boxes.clear();
    int cnt = 0;
    for (const auto& C : s_detect.curves) {
        if (cnt >= kMaxCurveCntGpu) break;
        if (C.kind != swayrecog::CK_Blade || C.isForest) continue;
        if (!C.ok || C.bez.empty()) continue;          // 只上传合格曲线
        const size_t n = C.u.size();
        if (n < 2) continue;
        int off = (int)(pts.size() / 4);
        if (off + (int)n > kMaxCurvePtGpu) break;      // 点容量满
        BBox bx;
        float hwSum = 0;
        // r28: halfW 归一为 UV (旧行: 工作px 1-6 直接当 UV → shader 衰减
        //   半径 bestHW*2 = 3~12 UV 全屏级 → wCurve 恒=1, 草被查到的任意
        //   曲线整片劫持割裂; bbox 外扩 4~12 UV 撑爆网格 idx=133181)
        const float invW = 1.0f / (float)swayrecog::kWorkRes;
        // r29g3: 根梢定向已在识别源头统一完成 (orientBladeRoots 重排,
        //   pts[0]=根=粗端/地面端) — 此处直接消费, 不再重复判定
        for (size_t k = 0; k < n; k++) {
            float t = (float)k / (float)(n - 1);        // t: 根0 → 梢1
            float hwUv = (C.halfW.empty() ? 0.0f : C.halfW[k]) * invW;
            pts.push_back(C.u[k]);
            pts.push_back(C.v[k]);
            pts.push_back(hwUv);
            pts.push_back(t);
            bx.u0 = (std::min)(bx.u0, C.u[k]);
            bx.v0 = (std::min)(bx.v0, C.v[k]);
            bx.u1 = (std::max)(bx.u1, C.u[k]);
            bx.v1 = (std::max)(bx.v1, C.v[k]);
            if (!C.halfW.empty()) hwSum += C.halfW[k];
        }
        float hwPx = C.halfW.empty() ? 0.0f : hwSum / (float)n;   // 像素均值
        float hwAvg = hwPx * invW;                                // UV 均值
        hdrA.push_back((float)off);
        hdrA.push_back((float)n);
        hdrA.push_back((float)C.species);
        hdrA.push_back((std::min)((std::max)(hwPx / 6.0f, 0.2f), 1.0f));
        hdrB.push_back(C.u.front());                   // 根=pts[0] (源头定向)
        hdrB.push_back(C.v.front());
        // r29c: 曲线全长 (UV 弧长) — 弯曲位移的杠杆 = t × 全长 (弧长位置),
        //   根t≈0 位移0, 梢t≈1 位移全长×θ — 草根物理固定
        float blen = 0;
        for (size_t k = 1; k < n; k++)
            blen += hypotf(C.u[k] - C.u[k - 1], C.v[k] - C.v[k - 1]);
        hdrB.push_back(blen);
        hdrB.push_back(0.0f);
        // 网格覆盖: bbox 外扩 半宽×2(UV)+衰减容差0.006 — 邻域查询必命中
        //   且不撑爆网格 (0.012~0.02 UV ≈ 每曲线 9~36 cell)
        float m = hwAvg * 2.0f + 0.006f;
        bx.u0 = (std::max)(0.0f, bx.u0 - m);
        bx.v0 = (std::max)(0.0f, bx.v0 - m);
        bx.u1 = (std::min)(1.0f, bx.u1 + m);
        bx.v1 = (std::min)(1.0f, bx.v1 + m);
        boxes.push_back(bx);
        cnt++;
    }
    s_cg.count = cnt;
    // r29g4: 链根数组 (uploadThetaTable 每帧用)
    s_chainRootUV.clear();
    s_chainRootUV.reserve((size_t)cnt * 2);
    for (int c = 0; c < cnt; c++) {
        s_chainRootUV.push_back(hdrB[(size_t)c * 4 + 0]);
        s_chainRootUV.push_back(hdrB[(size_t)c * 4 + 1]);
    }
    if (cnt <= 0) return;

    // ── CSR 网格 ──
    constexpr int kG = kCurveGridRes;
    static std::vector<uint32_t> goff, gidx;
    goff.assign((size_t)kG * kG + 1, 0);
    size_t idxTotal = 0;
    for (int i = 0; i < cnt; i++) {
        const BBox& b = boxes[i];
        int x0 = (std::max)(0, (std::min)(kG - 1, (int)(b.u0 * kG)));
        int x1 = (std::max)(0, (std::min)(kG - 1, (int)(b.u1 * kG)));
        int y0 = (std::max)(0, (std::min)(kG - 1, (int)(b.v0 * kG)));
        int y1 = (std::max)(0, (std::min)(kG - 1, (int)(b.v1 * kG)));
        for (int gy = y0; gy <= y1; gy++)
            for (int gx = x0; gx <= x1; gx++) goff[(size_t)gy * kG + gx + 1]++;
    }
    for (size_t c = 1; c < goff.size(); c++) goff[c] += goff[c - 1];
    idxTotal = goff.back();
    if (idxTotal > (size_t)kMaxCurveIdxGpu) idxTotal = kMaxCurveIdxGpu;
    gidx.assign(idxTotal, 0);
    {
        static std::vector<uint32_t> cur;
        cur.assign(goff.begin(), goff.end() - 1);
        for (int i = 0; i < cnt; i++) {
            const BBox& b = boxes[i];
            int x0 = (std::max)(0, (std::min)(kG - 1, (int)(b.u0 * kG)));
            int x1 = (std::max)(0, (std::min)(kG - 1, (int)(b.u1 * kG)));
            int y0 = (std::max)(0, (std::min)(kG - 1, (int)(b.v0 * kG)));
            int y1 = (std::max)(0, (std::min)(kG - 1, (int)(b.v1 * kG)));
            for (int gy = y0; gy <= y1; gy++)
                for (int gx = x0; gx <= x1; gx++) {
                    size_t cell = (size_t)gy * kG + gx;
                    uint32_t at = cur[cell]++;
                    if (at < kMaxCurveIdxGpu) gidx[at] = (uint32_t)i;
                }
        }
    }
    static std::vector<uint32_t> gdata;
    gdata.assign((size_t)kG * kG * 2, 0);
    for (int c = 0; c < kG * kG; c++) {
        gdata[(size_t)c * 2 + 0] = goff[c];
        gdata[(size_t)c * 2 + 1] = goff[c + 1] - goff[c];
    }

    // ── 资源创建 (一次性, 固定容量) / 内容上传 ──
    auto mkBuf = [&](ID3D11Buffer** buf, ID3D11ShaderResourceView** srv,
                     UINT elems, UINT stride) {
        if (*buf) return true;
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = elems * stride;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = stride;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, buf))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = elems;
        if (FAILED(g_dx11.device->CreateShaderResourceView(*buf, &sd, srv))) {
            SAFE_RELEASE(*buf);
            return false;
        }
        return true;
    };
    if (!mkBuf(&s_cg.pts, &s_cg.ptsSrv, kMaxCurvePtGpu, 16) ||
        !mkBuf(&s_cg.hdrA, &s_cg.hdrASrv, kMaxCurveCntGpu, 16) ||
        !mkBuf(&s_cg.hdrB, &s_cg.hdrBSrv, kMaxCurveCntGpu, 16) ||
        !mkBuf(&s_cg.idx, &s_cg.idxSrv, kMaxCurveIdxGpu, 4))
        { releaseCurveGpu(); return; }
    if (!s_cg.grid) {
        D3D11_TEXTURE2D_DESC gd = {};
        gd.Width = kG;
        gd.Height = kG;
        gd.MipLevels = 1;
        gd.ArraySize = 1;
        gd.Format = DXGI_FORMAT_R32G32_UINT;
        gd.SampleDesc.Count = 1;
        gd.Usage = D3D11_USAGE_DEFAULT;
        gd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dx11.device->CreateTexture2D(&gd, nullptr, &s_cg.grid)))
            { releaseCurveGpu(); return; }
        D3D11_SHADER_RESOURCE_VIEW_DESC gsd = {};
        gsd.Format = DXGI_FORMAT_R32G32_UINT;
        gsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        gsd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_cg.grid, &gsd,
                                                           &s_cg.gridSrv)))
            { SAFE_RELEASE(s_cg.grid); releaseCurveGpu(); return; }
    }
    auto up = [&](ID3D11Buffer* buf, const void* data, size_t bytes) {
        D3D11_BOX box = { 0, 0, 0, (UINT)bytes, 1, 1 };
        g_dx11.context->UpdateSubresource(buf, 0, &box, data, 0, 0);
    };
    up(s_cg.pts, pts.data(), pts.size() * 4);
    up(s_cg.hdrA, hdrA.data(), hdrA.size() * 4);
    up(s_cg.hdrB, hdrB.data(), hdrB.size() * 4);
    up(s_cg.idx, gidx.data(), gidx.size() * 4);
    g_dx11.context->UpdateSubresource(s_cg.grid, 0, nullptr, gdata.data(),
                                      kG * 8, 0);
    dbgPrint("[摆动#1694] r27d 草叶曲线表: 曲线=%d 点=%d idx=%zu\n", cnt,
             (int)pts.size() / 4, idxTotal);

    // ── r29g4: 最近链场烘焙 (草 bbox 内 512² texel, 一次性; 线框外零算力
    //   — bbox 外 ClearUavFloat 预置 d=999, PS Load 早退) ──
    {
        float bu0 = 1, bv0 = 1, bu1 = 0, bv1 = 0;
        for (const auto& b : boxes) {
            bu0 = (std::min)(bu0, b.u0);
            bv0 = (std::min)(bv0, b.v0);
            bu1 = (std::max)(bu1, b.u1);
            bv1 = (std::max)(bv1, b.v1);
        }
        // 烘焙 CS 资源
        if (!s_nearTex || !s_nearTexB) {
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = td.Height = kNearRes;
            td.MipLevels = td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE |
                           D3D11_BIND_UNORDERED_ACCESS;
            if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr,
                                                      &s_nearTex)))
                return;
            if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr,
                                                      &s_nearTexB))) {
                SAFE_RELEASE(s_nearTex);
                return;
            }
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
            ud.Format = td.Format;
            ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            if (FAILED(g_dx11.device->CreateUnorderedAccessView(
                    s_nearTex, &ud, &s_nearUav)) ||
                FAILED(g_dx11.device->CreateUnorderedAccessView(
                    s_nearTexB, &ud, &s_nearUavB))) {
                SAFE_RELEASE(s_nearTex);
                SAFE_RELEASE(s_nearTexB);
                return;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = td.Format;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            if (FAILED(g_dx11.device->CreateShaderResourceView(
                    s_nearTex, &sd, &s_nearSrv)) ||
                FAILED(g_dx11.device->CreateShaderResourceView(
                    s_nearTexB, &sd, &s_nearSrvB))) {
                SAFE_RELEASE(s_nearTex);
                SAFE_RELEASE(s_nearTexB);
                return;
            }
        }
        if (!s_bakeCS || s_bakeGen != (int)shaderMgr::version()) {
            SAFE_RELEASE(s_bakeCS);
            SAFE_RELEASE(s_bakeCb);
            s_bakeGen = (int)shaderMgr::version();
            const char* bs = kPSSway();
            ID3DBlob* blob = nullptr;
            if (bs && dx11CompileShader(bs, "csBakeNearest", "cs_5_0",
                                        &blob) && blob) {
                g_dx11.device->CreateComputeShader(
                    blob->GetBufferPointer(), blob->GetBufferSize(),
                    nullptr, &s_bakeCS);
                blob->Release();
            }
            D3D11_BUFFER_DESC cbd = {};
            cbd.ByteWidth = 32;
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &s_bakeCb);
            if (!s_bakeCS || !s_bakeCb) return;
        }
        // bbox 预置 d=999 (bbox 外零算力) — clear 全图再只烘 bbox
        float clearV[4] = { 0, 0, 0, 999.0f };
        g_dx11.context->ClearUnorderedAccessViewFloat(s_nearUav, clearV);
        g_dx11.context->ClearUnorderedAccessViewFloat(s_nearUavB, clearV);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(g_dx11.context->Map(s_bakeCb, 0,
                                          D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            float cb[8] = { floorf(bu0 * kNearRes), floorf(bv0 * kNearRes),
                            ceilf(bu1 * kNearRes), ceilf(bv1 * kNearRes),
                            (float)kG, (float)cnt, 0, 0 };
            memcpy(m.pData, cb, sizeof(cb));
            g_dx11.context->Unmap(s_bakeCb, 0);
        }
        ID3D11Buffer* cbs[1] = { s_bakeCb };
        // 槽位对齐 hlsl csBakeNearest: t9 bladePts / t10 bladeHdrA /
        // t12 bladeGrid / t13 bladeIdx / u1 uNearest + u2 uNearestB (v11)
        // (r29g4 修复: 原绑 t0-t3+u0 全错位 → CS 读 null → 场全 999 →
        //  θ 摆动失效)
        ID3D11ShaderResourceView* srvsA[2] = { s_cg.ptsSrv, s_cg.hdrASrv };
        ID3D11ShaderResourceView* srvsB[2] = { s_cg.gridSrv, s_cg.idxSrv };
        g_dx11.context->CSSetShader(s_bakeCS, nullptr, 0);
        g_dx11.context->CSSetConstantBuffers(2, 1, cbs);
        g_dx11.context->CSSetShaderResources(9, 2, srvsA);
        g_dx11.context->CSSetShaderResources(12, 2, srvsB);
        UINT initCounts = 0;
        ID3D11UnorderedAccessView* uavsBake[2] = { s_nearUav, s_nearUavB };
        g_dx11.context->CSSetUnorderedAccessViews(1, 2, uavsBake,
                                                  &initCounts);
        UINT gx = (UINT)((ceilf(bu1 * kNearRes) - floorf(bu0 * kNearRes) +
                          15) / 16);
        UINT gy = (UINT)((ceilf(bv1 * kNearRes) - floorf(bv0 * kNearRes) +
                          15) / 16);
        g_dx11.context->Dispatch((std::max)(1u, gx), (std::max)(1u, gy), 1);
        ID3D11ShaderResourceView* nullSrv[2] = {};
        g_dx11.context->CSSetShaderResources(9, 2, nullSrv);
        g_dx11.context->CSSetShaderResources(12, 2, nullSrv);
        ID3D11UnorderedAccessView* nullUav[2] = {};
        g_dx11.context->CSSetUnorderedAccessViews(1, 2, nullUav,
                                                  &initCounts);
        ID3D11Buffer* nullCb[1] = {};
        g_dx11.context->CSSetConstantBuffers(2, 1, nullCb);
        g_dx11.context->CSSetShader(nullptr, nullptr, 0);
        dbgPrint("[摆动#1694] r29g4 最近链场烘焙: %ux%u texel bbox\n", gx * 16,
                 gy * 16);
        // r29i 诊断: 近链场readback — d<0.2 覆盖率 (像素warp死活判据;
        //   全空=PS跳过曲线位移 → 只剩实体场微动 = "黄线摆像素不动")
        {
            D3D11_TEXTURE2D_DESC sd2 = {};
            s_nearTex->GetDesc(&sd2);
            sd2.Usage = D3D11_USAGE_STAGING;
            sd2.BindFlags = 0;
            sd2.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Texture2D* stg = nullptr;
            if (SUCCEEDED(g_dx11.device->CreateTexture2D(&sd2, nullptr,
                                                         &stg))) {
                g_dx11.context->CopyResource(stg, s_nearTex);
                D3D11_MAPPED_SUBRESOURCE ms;
                if (SUCCEEDED(g_dx11.context->Map(stg, 0, D3D11_MAP_READ, 0,
                                                  &ms))) {
                    int cov = 0, tot = 0;
                    for (UINT y = 0; y < kNearRes; y++) {
                        const float* row = (const float*)(
                            (const uint8_t*)ms.pData + (size_t)y * ms.RowPitch);
                        for (UINT x = 0; x < kNearRes; x++, tot++)
                            if (row[x * 4 + 3] < 0.2f) cov++;
                    }
                    dbgPrint("[摆动诊断] 近链场 d<0.2: %d/%d (%.1f%%)\n", cov,
                             tot, 100.0 * cov / (tot ? tot : 1));
                    g_dx11.context->Unmap(stg, 0);
                }
                stg->Release();
            }
        }
    }
}

void runLineDetection() {
    double t0 = platformGetTime();
    // 不预清旧数据: 识别失败(显存压力/设备忙)时保留旧曲线 → 叠加显示不闪烁
    // (成功后整体替换). s_entities 由上传函数整体替换.
    s_entities.clear();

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

    // ── v10: 纯 GPU Compute Shader 识别 (sway_recog_gpu) ──
    //  输出: 实体表 + ps_sway线条 + 物理数据曲线 (树干/树冠封闭/柳枝/草叶)
    swayrecog::Result res;
    if (!swayrecog::recognize(
            g_dx11.device, g_dx11.context, pxCopy->data(), pw, ph,
            forestOn ? fxcurvemask::cpuData(fxcurvemask::Slot::Forest) : nullptr,
            grassOn ? fxcurvemask::cpuData(fxcurvemask::Slot::Grass) : nullptr,
            fxcurvemask::resolution(fxcurvemask::Slot::Forest), res)) {
        dbgPrint("[摆动#1694] GPU识别失败 (保持旧数据)\n");
        return;
    }
    s_detect.lines = std::move(res.lines);
    s_entities = res.entities;              // r27d: 拷贝保留 → exportJson 审计
                                            //   (旧 std::move 后 json 实体=0)

    buildHeightField();   // 全mask高度场 (根0→顶1) — h²杠杆用 (CPU小场, 非识别)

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
    dbgPrint("[摆动#1694] v10 GPU识别: 线条=%d 实体=%d 曲线=%d %dx%d %lldms\n",
             (int)s_detect.lines.size(), (int)s_entities.size(),
             (int)res.curves.size(), pw, ph, (long long)s_detect.lastMs);

    // #1694 r17: 移除旧"冠合并成片化"块 — r13 起树冠来自行span轮廓 (每棵
    //   实体独立 B_Contour), 不再是 Voronoi 拼贴, 合并理由过时; 且 254干配
    //   39冠直接违反验收"每棵树=1黄干+1绿冠闭合"。曲线原样进显示/导出。

    // #8044/#8086: 物理数据 (实体+曲线+校验指标) 导出 json 供人工检查
    {
        swayrecog::exportJson(res, g_overlay.currentImage.c_str(),
                              "temp\\sway_entities.json");
        dbgPrint("[摆动#1694] 物理数据已导出 sway_entities.json (%d实体 %d曲线, "
                 "校验fail=%d)\n",
                 (int)res.entities.size(), (int)res.curves.size(),
                 res.validationFails);
    }
    // FCC_DUMP_FB=1: 叠加图导出 temp/fb.png (多模态审计用; stbi按内容写png)
    {
        char fb[8] = {};
        if (GetEnvironmentVariableA("FCC_DUMP_FB", fb, sizeof(fb)) && fb[0] == '1')
            swayrecog::exportOverlay(res, pxCopy->data(), pw, ph,
                                     "temp\\fb.png");
    }
    // 物理数据曲线留存在检测状态 → 线框层叠加显示 (风主指示)
    s_detect.curves = std::move(res.curves);
    // r27d: 草叶曲线 → GPU 摆动物理表 (显示的黄色曲线 = 摆动数据源, 同源)
    buildCurveGpuTable();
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
// v9.1: 粗网格空间索引 — shader归属循环只遍历所在格实体(O(5~15)), 与实体总数解耦
constexpr int kGridRes = 64;
ID3D11Texture2D* s_entGridTex = nullptr;            // R32G32_UINT (offset,count)
ID3D11ShaderResourceView* s_entGridSRV = nullptr;
ID3D11Buffer* s_entIdxBuf = nullptr;                // StructuredBuffer<uint> CSR索引
ID3D11ShaderResourceView* s_entIdxSRV = nullptr;
int s_entIdxCapacity = 0;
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

// v3: 高度场纹理 (R=forest G=grass 高度; B=forest A=grass 列底距, r29e)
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
// 本pass CPU侧耗时 (探针诊断)
float s_swayMs = 0.0f;

// r29f: 显示层曲线弯曲所需的风场快照 (frame() 每帧更新, ImGui 覆盖层读)
float s_grassBendCur = 0.0056f;

bool compilePS(const char* src, ID3D11PixelShader** out) {
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShader(src, "main", "ps_5_0", &blob) || !blob) return false;
    HRESULT hr = g_dx11.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out);
    blob->Release();
    return SUCCEEDED(hr) && *out;
}

// ============================================================================
// r29c 树弹簧积分器: 状态缓冲 (θ, vel, 0, 0)/实体 + csSwaySolver 每帧 dispatch
//   树 = 有状态受迫阻尼谐振子 — 固有节奏(树种×大小)不随风力变化, 风停后
//   欠阻尼自由振荡慢慢停 (风主)
// ============================================================================
ID3D11Buffer* s_oscBuf = nullptr;            // StructuredBuffer<float4> 状态
ID3D11ShaderResourceView* s_oscSrv = nullptr;
ID3D11UnorderedAccessView* s_oscUav = nullptr;
ID3D11ComputeShader* s_solverCS = nullptr;
ID3D11Buffer* s_solverCb = nullptr;
int s_solverGen = -1;                        // shaderMgr 热重载代

void releaseSolver() {
    SAFE_RELEASE(s_oscSrv);
    SAFE_RELEASE(s_oscUav);
    SAFE_RELEASE(s_oscBuf);
    SAFE_RELEASE(s_solverCS);
    SAFE_RELEASE(s_solverCb);
    s_solverGen = -1;
}

bool ensureSolver() {
    if (s_solverCS && s_solverGen == (int)shaderMgr::version()) return true;
    releaseSolver();
    s_solverGen = (int)shaderMgr::version();
    const char* psSrc = kPSSway();
    if (!psSrc) return false;
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShader(psSrc, "csSwaySolver", "cs_5_0", &blob) || !blob)
        return false;
    HRESULT hr = g_dx11.device->CreateComputeShader(
        blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &s_solverCS);
    blob->Release();
    if (FAILED(hr) || !s_solverCS) return false;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = kMaxEntities * 16;        // float4/实体
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 16;
    if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_oscBuf))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.NumElements = kMaxEntities;
    if (FAILED(g_dx11.device->CreateShaderResourceView(s_oscBuf, &sd, &s_oscSrv)))
        return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = kMaxEntities;
    if (FAILED(g_dx11.device->CreateUnorderedAccessView(s_oscBuf, &ud, &s_oscUav)))
        return false;
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 48;                      // 3×float4 SolverCB
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(g_dx11.device->CreateBuffer(&cbd, nullptr, &s_solverCb)))
        return false;
    UINT zeros[4] = {};
    g_dx11.context->ClearUnorderedAccessViewUint(s_oscUav, zeros);
    return true;
}

// r29g4: 每帧 CPU 计算各链 θ (与显示层弯曲同公式同相位 → 摆动与黄线
//   显示完全同步; 旧 shader hash 项以连续 sin 场近似) — 807 链 × 几十
//   flop 每帧 ≈ 0.03ms, 动态 buffer 3.2KB/帧
static void uploadThetaTable() {
    int n = s_cg.count;
    size_t roots = s_chainRootUV.size() / 2;
    if (n <= 0 || (int)roots < n) return;
    if (s_thetaCapacity < n) {
        SAFE_RELEASE(s_thetaSrv);
        SAFE_RELEASE(s_thetaBuf);
        s_thetaCapacity = n + 64;
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = s_thetaCapacity * 4;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 4;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_thetaBuf)))
            return;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        // structured buffer SRV: Format 必须 UNKNOWN (typed R32_FLOAT 绑
        // structured 声明 = 驱动资源损坏 → Map rename 内核 AV #1694 r29g4)
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = s_thetaCapacity;
        if (FAILED(g_dx11.device->CreateShaderResourceView(
                s_thetaBuf, &sd, &s_thetaSrv))) {
            SAFE_RELEASE(s_thetaBuf);
            return;
        }
    }
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_dx11.context->Map(s_thetaBuf, 0, D3D11_MAP_WRITE_DISCARD,
                                   0, &m)))
        return;
    float* th = (float*)m.pData;
    float baseFreq = s_baseFreqCur;
    for (int c = 0; c < n; c++) {
        float ru = s_chainRootUV[c * 2], rv = s_chainRootUV[c * 2 + 1];
        float hSeed = fmodf(sinf(ru * 97.31f + rv * 57.17f) * 43758.55f,
                            1.0f);
        float cohPhase = sinf(ru * 21.0f + 7.3f) * cosf(rv * 17.0f) *
                         6.2832f;
        float proj = ru * s_dirX + rv * s_dirY;
        float env = 0.62f + 0.38f * sinf(proj * 6.2832f / 0.18f -
                                          s_phase * baseFreq * 1.8f * 0.8f);
        float breath = 0.015f * sinf(s_phase * baseFreq * 1.3f + cohPhase) *
                       (0.6f + 0.4f * hSeed);
        float wn = baseFreq * 1.8f * (0.75f + 0.5f * hSeed);
        float A1 = 0.20f * (0.75f + 0.35f * p_windTurb) * s_ampSmooth *
                   cosf(wn * s_phase + cohPhase);
        th[c] = env * s_ampSmooth * 0.30f + breath + A1;
    }
    // r29i 诊断: θ 驱动统计 (像素warp死活判据输入; --debug 可见)
    {
        float thMin = 1e9f, thMax = -1e9f, thSum = 0.0f;
        for (int c = 0; c < n; c++) {
            thMin = (std::min)(thMin, th[c]);
            thMax = (std::max)(thMax, th[c]);
            thSum += th[c];
        }
        static int s_diagN = 0;
        if (s_diagN++ % 60 == 0)
            dbgPrint("[摆动诊断] thetaTable n=%d min=%.4f max=%.4f "
                     "mean=%.4f amp=%.3f\n",
                     n, thMin, thMax, thSum / n, s_ampSmooth);
    }
    g_dx11.context->Unmap(s_thetaBuf, 0);
}
// 每帧一步弹簧积分 (ps 绘制前调用; ps_sway 读 oscRd 得各树 θ)
void runSolver(float dt, float windAmp, float gustAmp, float turbAmp,
               float dirX, float dirY, float baseFreq, float waveLen,
               float phase, int entCount) {
    if (entCount <= 0) return;
    if (!ensureSolver()) return;
    float cb[12] = { dt, windAmp, gustAmp, turbAmp,
                     dirX, dirY, baseFreq, waveLen,
                     phase, (float)entCount, 0.0f, 0.0f };
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_dx11.context->Map(s_solverCb, 0, D3D11_MAP_WRITE_DISCARD,
                                      0, &m))) {
        memcpy(m.pData, cb, sizeof(cb));
        g_dx11.context->Unmap(s_solverCb, 0);
    }
    ID3D11ShaderResourceView* srvs[7] = {};
    srvs[3] = s_unitSRV;                     // t3 entA
    srvs[6] = s_anchorSRV;                   // t6 entB
    UINT initCounts = 0;
    g_dx11.context->CSSetShader(s_solverCS, nullptr, 0);
    g_dx11.context->CSSetConstantBuffers(1, 1, &s_solverCb);
    g_dx11.context->CSSetShaderResources(0, 7, srvs);
    g_dx11.context->CSSetUnorderedAccessViews(0, 1, &s_oscUav, &initCounts);
    g_dx11.context->Dispatch((UINT)((entCount + 63) / 64), 1, 1);
    ID3D11ShaderResourceView* nullSrv[7] = {};
    g_dx11.context->CSSetShaderResources(0, 7, nullSrv);
    ID3D11UnorderedAccessView* nullUav[1] = {};
    g_dx11.context->CSSetUnorderedAccessViews(0, 1, nullUav, &initCounts);
    g_dx11.context->CSSetShader(nullptr, nullptr, 0);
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

    // v9.1: 粗网格索引纹理 64×64 R32G32_UINT (offset,count → CSR)
    if (!s_entGridTex) {
        D3D11_TEXTURE2D_DESC gd = {};
        gd.Width = kGridRes;
        gd.Height = kGridRes;
        gd.MipLevels = 1;
        gd.ArraySize = 1;
        gd.Format = DXGI_FORMAT_R32G32_UINT;
        gd.SampleDesc.Count = 1;
        gd.Usage = D3D11_USAGE_DEFAULT;
        gd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dx11.device->CreateTexture2D(&gd, nullptr, &s_entGridTex)))
            return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC gsd = {};
        gsd.Format = DXGI_FORMAT_R32G32_UINT;
        gsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        gsd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_entGridTex, &gsd,
                                                           &s_entGridSRV))) {
            SAFE_RELEASE(s_entGridTex);
            return false;
        }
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
        upad[i * 4 + 2] = E.radius;    //    水平半宽UV (锥底半宽)
        upad[i * 4 + 3] = E.vTop;      //    冠顶v (v9 锥形域/锥形梯度)
        apad[i * 4 + 0] = E.trunkX;    // B: 干轴x (锥轴/干柱中轴, 摆动支点)
        apad[i * 4 + 1] = E.crownV;    //    冠底界v (干/冠分界)
        apad[i * 4 + 2] = std::min(E.areaF / 4000.0f, 1.0f); // 面积归一(惯性权重)
        // w = 16*槽位 + 类型 (#8053/#8057 GPU同槽过滤+类型物理查表)
        apad[i * 4 + 3] = (E.isForest ? 16.0f : 0.0f) + (float)E.type;
    }
    g_dx11.context->UpdateSubresource(s_unitBuf, 0, nullptr, upad.data(), 0, 0);
    g_dx11.context->UpdateSubresource(s_anchorBuf, 0, nullptr, apad.data(), 0, 0);

    // ── v9.1 粗网格空间索引: AABB光栅化→64×64 CSR (offset,count+索引表) ──
    //   归属判定 dd<9 覆盖域: |dx|<3×(1.4r)=4.2r, 纵向根/顶外扩0.08 → AABB裕度
    if (!s_entGridTex || !s_entGridSRV) return;
    constexpr int kG = kGridRes;
    static std::vector<uint32_t> goff, gidx;
    static std::vector<int> boxX0, boxX1, boxY0, boxY1;
    goff.assign((size_t)kG * kG + 1, 0);
    boxX0.clear(); boxX1.clear(); boxY0.clear(); boxY1.clear();
    for (int i = 0; i < n; i++) {
        const auto& E = s_entities[i];
        float hw = E.radius * 4.5f + 0.01f;
        int x0 = (int)((E.cx - hw) * kG), x1 = (int)((E.cx + hw) * kG);
        int y0 = (int)((E.vTop - 0.08f) * kG), y1 = (int)((E.rootY + 0.08f) * kG);
        x0 = (std::max)(0, (std::min)(kG - 1, x0));
        x1 = (std::max)(0, (std::min)(kG - 1, x1));
        y0 = (std::max)(0, (std::min)(kG - 1, y0));
        y1 = (std::max)(0, (std::min)(kG - 1, y1));
        boxX0.push_back(x0); boxX1.push_back(x1);
        boxY0.push_back(y0); boxY1.push_back(y1);
        for (int gy = y0; gy <= y1; gy++)
            for (int gx = x0; gx <= x1; gx++)
                goff[(size_t)gy * kG + gx + 1]++;
    }
    for (size_t c = 1; c < goff.size(); c++) goff[c] += goff[c - 1];
    gidx.assign(goff.back(), 0);
    {
        static std::vector<uint32_t> cur;
        cur.assign(goff.begin(), goff.end() - 1);
        for (int i = 0; i < n; i++)
            for (int gy = boxY0[i]; gy <= boxY1[i]; gy++)
                for (int gx = boxX0[i]; gx <= boxX1[i]; gx++)
                    gidx[cur[(size_t)gy * kG + gx]++] = (uint32_t)i;
    }
    {
        std::vector<uint32_t> gdata((size_t)kG * kG * 2, 0);
        for (int c = 0; c < kG * kG; c++) {
            gdata[(size_t)c * 2 + 0] = goff[c];
            gdata[(size_t)c * 2 + 1] = goff[c + 1] - goff[c];
        }
        g_dx11.context->UpdateSubresource(s_entGridTex, 0, nullptr, gdata.data(),
                                          kG * 8, 0);
    }
    if ((int)gidx.size() > s_entIdxCapacity) {
        SAFE_RELEASE(s_entIdxSRV);
        SAFE_RELEASE(s_entIdxBuf);
        s_entIdxCapacity = (int)gidx.size() + 256;
        D3D11_BUFFER_DESC ibd = {};
        ibd.ByteWidth = s_entIdxCapacity * 4;
        ibd.Usage = D3D11_USAGE_DEFAULT;
        ibd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ibd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        ibd.StructureByteStride = 4;
        if (FAILED(g_dx11.device->CreateBuffer(&ibd, nullptr, &s_entIdxBuf))) {
            s_entIdxCapacity = 0;
            return;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC isd = {};
        isd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        isd.Buffer.NumElements = s_entIdxCapacity;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_entIdxBuf, &isd,
                                                           &s_entIdxSRV))) {
            SAFE_RELEASE(s_entIdxBuf);
            s_entIdxCapacity = 0;
            return;
        }
    }
    if (!gidx.empty() && s_entIdxBuf) {
        // 只上传实际有效元素 (box 限制) — UpdateSubresource 无 box 时按整个
        // buffer 大小读 pData, capacity>size 时 CPU 越界读 + 垃圾入 GPU 尾部
        D3D11_BOX ibox = { 0, 0, 0, (UINT)gidx.size() * 4, 1, 1 };
        g_dx11.context->UpdateSubresource(s_entIdxBuf, 0, &ibox, gidx.data(),
                                          0, 0);
    }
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
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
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
                                      s_height.data.data(), kHeightRes * 4, 0);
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
    ok += swayrecog::precompileShaders();   // v10: CS 识别管线 21 入口预热
    return ok;
}

} // namespace

int precompileShaders() {
    return precompileShadersImpl();
}

// ============================================================================
// #1694 物理数据叠加显示 (风主: 显示线框时同时显示识别出的物理数据)
//   风主验收色标: 树干/草叶/草茎 = 纯黄贝塞尔, 树冠闭合 = 纯绿贝塞尔
//   r26 (#1694): 数据驱动线宽 — 半宽物理数据直接映射线粗 (干/叶粗=真实宽,
//   冠闭合无半宽用基础线宽), 取消双轮廓宽度画法 (273干×3条线耗尽顶点预算
//   → 草叶全没画, fb审计黄色缺失根因)。点数分档抽稀保证 全量曲线 < 65535
//   单 DrawCmd 顶点上限 (#1706 命令分裂丢图元)。
// ============================================================================
void drawPhysicsCurvesOverlay(ImDrawList* dl, float centerX, float centerY,
                              float dispW, float dispH, float rotationDeg) {
    if (!dl || !s_detect.valid || s_detect.curves.empty()) return;
    const float rad = rotationDeg * 3.14159265f / 180.0f;
    const float rc = cosf(rad), rs = sinf(rad);
    auto toScreen = [&](float u, float v) {
        float lx = (u - 0.5f) * dispW, ly = (v - 0.5f) * dispH;
        return ImVec2(centerX + rc * lx - rs * ly, centerY + rs * lx + rc * ly);
    };
    const float lw = (std::max)(1.5f, dispW / 1600.0f);
    // 顶点预算: ImGui 单 DrawCmd 65535 顶点, 越界触发命令分裂→图元丢失
    //   (#1706 已证). r26 分档抽稀 (干12/冠48/叶10点) → 273干+273冠+1406叶
    //   ≈ 61K 顶点, 全量显示且不越界。
    constexpr int kMaxCurvesDraw = 4096;
    constexpr int kVertexBudget = 62000;
    int vertexUsed = 0;
    static std::vector<ImVec2> s_pts;             // 复用缓冲 (单渲染线程)
    int drawn = 0;
    for (const auto& C : s_detect.curves) {
        if (drawn >= kMaxCurvesDraw || vertexUsed >= kVertexBudget) break;
        const size_t nRaw = C.u.size();
        if (nRaw < 2) continue;
        // 分档抽稀: 树干10点, 树冠28点 (闭合保形), 草叶8点 — 全量曲线
        //   顶点 <62K 单 DrawCmd 预算 (320冠×56 + 2072叶×16 ≈ 51K)
        int kMaxPts = C.kind == swayrecog::CK_Crown ? 28
                    : (C.kind == swayrecog::CK_Trunk ? 10 : 6);
        int step = (int)((nRaw + kMaxPts - 1) / kMaxPts);
        s_pts.clear();
        // ── r29f: 草叶显示曲线跟随摆动弯曲 ──
        //   物理数据与摆动同源 (摆动=本曲线表驱动), 但显示线静止会显得
        //   "线是线的、草是草的"。对每个显示点复算 shader 位移主项
        //   (windAmp/waveLen/相位与 GPU 同输入 → 节奏幅度同步; hash 微观
        //   项以连续 sin 场近似, 只影响叶间微差不影响同步观感)。
        const bool blade = (C.kind == swayrecog::CK_Blade && !C.isForest);
        float thC = 0.0f, rootU = 0.0f, rootV = 0.0f;
        if (blade && s_height.valid) {
            // r29g3: pts[0]=根 (识别源头 orientBladeRoots 已定向)
            rootU = C.u.front();
            rootV = C.v.front();
            float hSeed = fmodf(sinf(rootU * 97.31f + rootV * 57.17f) *
                                43758.55f, 1.0f);
            float cohPhase = sinf(rootU * 21.0f + 7.3f) *
                             cosf(rootV * 17.0f) * 6.2832f;
            float proj = rootU * s_dirX + rootV * s_dirY;
            float env = 0.62f + 0.38f * sinf(proj * 6.2832f /
                                             0.18f - s_phase *
                                             s_baseFreqCur * 1.8f * 0.8f);
            float breath = 0.015f * sinf(s_phase * s_baseFreqCur * 1.3f +
                                         cohPhase) * (0.6f + 0.4f * hSeed);
            float wn = s_baseFreqCur * 1.8f * (0.75f + 0.5f * hSeed);
            float A1 = 0.20f * (0.75f + 0.35f * p_windTurb) *
                       s_ampSmooth * cosf(wn * s_phase + cohPhase);
            thC = env * s_ampSmooth * 0.30f + breath + A1;
        }
        for (size_t k = 0; k < nRaw; k += step) {
            float u = C.u[k], v = C.v[k];
            if (blade && thC != 0.0f) {
                // r29g3: 链序已源头定向 — k/(n-1) 直接 = 根0 → 梢1
                float t = (float)k / (float)(nRaw - 1);
                // 闸门与 shader 同构: 高度场 RGBA8 (G=hN A=列底距)
                int hx = (int)(u * kHeightRes);
                int hy = (int)(v * kHeightRes);
                hx = (std::max)(0, (std::min)(kHeightRes - 1, hx));
                hy = (std::max)(0, (std::min)(kHeightRes - 1, hy));
                const uint8_t* hc =
                    &s_height.data[((size_t)hy * kHeightRes + hx) * 4];
                float hN = hc[1] / 255.0f;
                float bDist = hc[3] / 255.0f;
                auto sstep = [](float a, float b, float x) {
                    float q = (std::max)(0.0f, (std::min)(1.0f, (x - a) /
                                                          (b - a)));
                    return q * q * (3.0f - 2.0f * q);
                };
                float gate = sstep(0.008f, 0.035f, bDist) *   // rootLock
                             sstep(0.015f, 0.09f, hN) *       // hGate
                             sstep(0.10f, 0.25f, t);          // tGate
                float dx = u - rootU, dy = v - rootV;
                float rLen = (std::max)(sqrtf(dx * dx + dy * dy), 1e-5f);
                float shape = t * t * (3.0f - 2.0f * t);
                float mag = thC * shape * rLen * s_grassBendCur * 180.0f *
                            gate;
                u += (-dy / rLen) * mag;
                v += (dx / rLen) * mag;
            }
            s_pts.push_back(toScreen(u, v));
        }
        if (s_pts.size() < 2) continue;
        ImU32 col;
        float clw = lw;
        // 半宽物理数据 → 线粗 (宽度数据可视化; 中部半宽均值)
        //   r27b: 干粗是黄条喧宾夺主的根因 (lw*4 ≈ 冠线4倍粗) — 收紧
        //   lw*2.2; 草叶 lw*1.25 + α70 (1902条叠加不再涂黄整丛)
        float hwMid = C.halfW.empty() ? 0.0f : C.halfW[nRaw / 2];
        if (!C.closed && hwMid > 0.0005f) {
            float wpx = hwMid * 2.0f * dispW;     // 全宽像素
            float kMax = C.kind == swayrecog::CK_Trunk ? 2.2f : 1.25f;
            clw = (std::min)((std::max)(wpx, lw * 0.7f), lw * kMax);
        }
        switch (C.kind) {
        case swayrecog::CK_Crown:
            col = IM_COL32(0, 255, 0, 230); break;           // 纯绿 树冠
        case swayrecog::CK_Trunk:
            col = IM_COL32(255, 255, 0, 235); break;         // 纯黄 树干
        case swayrecog::CK_WillowBranch:
            col = IM_COL32(255, 255, 0, 210); break;         // 纯黄(弃用)
        default:
            // r29f: alpha 110→220 — 半透明黄叠过曝亮草丛对比度≈0 (风主:
            //   "草地线框内应被黄线铺满" — 数据已铺满但显示不可见)
            col = IM_COL32(255, 255, 0, 220);                // 纯黄 草叶/茎
            break;
        }
        // r29f: 草叶双色描边 — 过曝亮草上纯黄线对比度≈0; 先暗底再黄面,
        //   任何底色上可见 (顶点预算: 叶6点×1817×2遍×2=43.6K + 冠干 ≈51K)
        bool bladeLine = C.kind != swayrecog::CK_Crown &&
                         C.kind != swayrecog::CK_Trunk;
        if (bladeLine)
            dl->AddPolyline(s_pts.data(), (int)s_pts.size(),
                            IM_COL32(40, 34, 0, 170), 0, clw + 1.4f);
        dl->AddPolyline(s_pts.data(), (int)s_pts.size(), col,
                        C.closed ? ImDrawFlags_Closed : 0, clw);
        vertexUsed += (int)s_pts.size() * 2 * (bladeLine ? 2 : 1);
        drawn++;
    }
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
    //  r26 (#1694 拖动卡死根治): 识别 ~270ms/次 (JFA 10遍+游程链+4次回读),
    //  拖动控制点每帧改 sig → 每帧同步识别 → UI 冻死。拖拽中
    //  (isDrawing/isDraggingPoint/isDraggingCurve) 跳过重识别, 沿用旧物理
    //  数据显示; 鼠标抬起后 sig 仍 ≠ 检测值 → 下一帧识别一次即时更新。
    //  r29d (#1694 线框编辑后物理显示不更新根治): mask 每帧限1个heavy槽
    //  分帧栅格化+切图后3帧静默 (main_dx11 mask sync 块) — sway 识别若在
    //  栅格跟上前跑, 会用旧mask识别却存新sig → 永不重跑 (残留旧线框曲线)。
    //  现等 rasterUpToDate(该槽已含当前sig栅格) 才识别 → 栅格完成后下一帧
    //  即出曲线 ("立刻更新"; 延迟≈1-2帧/60ms 无感知)。
    {
        const std::string& img = g_overlay.currentImage;
        size_t fs = fxcurvemask::currentCurveSig(fxcurvemask::Slot::Forest);
        size_t gs = fxcurvemask::currentCurveSig(fxcurvemask::Slot::Grass);
        const bool interacting = g_overlay.isDrawing ||
                                 g_overlay.isDraggingPoint ||
                                 g_overlay.isDraggingCurve;
        // mask 栅格版本一致性 (heavy 分帧/quiet 期 → 数帧 false, 自动等待)
        bool maskReady = true;
        if (forestOn &&
            !fxcurvemask::rasterUpToDate(fxcurvemask::Slot::Forest, fs))
            maskReady = false;
        if (grassOn &&
            !fxcurvemask::rasterUpToDate(fxcurvemask::Slot::Grass, gs))
            maskReady = false;
        if (!interacting && maskReady &&
            (!s_detect.valid || s_detect.image != img ||
             s_detect.forestSig != fs || s_detect.grassSig != gs)) {
            runLineDetection();
            if (s_detect.valid) {
                uploadLines();
                uploadUnits();         // v4
                uploadHeightField();
                if (s_oscUav) {        // r29c: 实体表变化 → 弹簧状态清零
                    UINT zeros[4] = {};
                    g_dx11.context->ClearUnorderedAccessViewUint(s_oscUav,
                                                                 zeros);
                }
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
    // v14 fb-test 诊断: 幅度链路 (每120帧一拍)
    static int s_ampDbg = 0;
    if (p.windAmp > 0.01f && ++s_ampDbg % 120 == 0) {
        printf("v14 sway dbg: windAmp=%.2f ampSmooth=%.3f phase=%.1f\n",
               p.windAmp, s_ampSmooth, s_phase);
        fflush(stdout);
    }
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

    // ── r29g4 树弹簧积分步 (每帧; ps_sway 读 oscRd 得各树 θ) ──
    float ampForSolver = (s_ampSmooth < 1e-4f) ? 0.0f : s_ampSmooth;
    runSolver(dt, ampForSolver, s_gustSmooth, p.windTurb, s_dirX, s_dirY,
              (std::max)(g_config.windFrequency, 0.3f), 0.18f, s_phase,
              (int)s_entities.size());
    uploadThetaTable();   // r29g4: 草叶链 θ 表 (CPU, 显示层同源)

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
    if (ampSafe < 1e-4f) ampSafe = 0.0f;  // 真实风幅 (r29d: 仅作 θ 场输入)
    cb.r3[0] = ampSafe;                   // windAmp
    cb.r3[1] = p.windTurb;                // turbAmp
    cb.r3[2] = s_gustSmooth;              // gustAmp
    cb.r3[3] = (float)((int)s_entities.size());      // v6: 实体数
    // 弯曲位移幅值 (UV): 满风时顶部最大位移
    // 树1.8%(4K≈70px) 草2.8%(4K≈110px); h²杠杆根部自动归零
    // r29d #8159: 位移增益为常数, 不再乘 ampSafe —
    //   树摆幅=弹簧 θ 固有输出(风响应已由 solver F(t) 积分进 θ; 旧乘法使
    //   声浪风幅 ~4Hz 波动直接重调制摆幅=抽搐, 风停 ampSafe→0 把惯性振荡
    //   一并归零=无法慢慢停止); 草幅度在 bladeTheta 场内含风响应+呼吸底噪。
    cb.r6[0] = p.forestBend;
    cb.r6[1] = p.grassBend;
    cb.r6[2] = 0.006f;                    // stemThresh: 茎附近判定余量(UV)
    cb.r6[3] = (float)((int)s_detect.lines.size());  // lineCount
    cb.r7[0] = 0.18f;                     // waveLen: 大范围波浪波长(UV)
    // v6: 基频来自 微风图片独立参数 windFrequency (#8034/#8027 风力关联)
    cb.r7[1] = (std::max)(g_config.windFrequency, 0.3f);
    // r29f: 显示层曲线弯曲风场快照
    s_grassBendCur = p.grassBend;
    s_baseFreqCur = cb.r7[1];
    p_windTurb = p.windTurb;
    cb.r7[2] = (float)s_cg.count;         // r27d: 草叶曲线数 (0=表空跳过)
    cb.r7[3] = (float)kCurveGridRes;      // r27d: 曲线网格分辨率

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

    // #1694 诊断探针(--debug, #1669节流模式; swayMs=上一帧本pass CPU耗时)
    {
        static double s_lastProbe = -1.0;
        double nowT = platformGetTime();
        if (nowT - s_lastProbe >= 1.0) {
            s_lastProbe = nowT;
            dbgPrint("[摆动#1694] entities=%d lines=%d forest=%d grass=%d amp=%.3f "
                     "dir=(%.2f,%.2f) fBend=%.4f gBend=%.4f gust=%.2f ph=%.1f "
                     "swayMs=%.2f\n",
                     (int)s_entities.size(), (int)s_detect.lines.size(),
                     (int)forestOn, (int)grassOn,
                     cb.r3[0], cb.r2[2], cb.r2[3],
                     cb.r6[0], cb.r6[1], cb.r3[2], cb.r1[3], s_swayMs);
        }
    }
    double swayT0 = platformGetTime();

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

        ID3D11ShaderResourceView* srvs[18] = {
            s_sceneSrv,
            forestOn ? fxcurvemask::srv(fxcurvemask::Slot::Forest) : nullptr,
            grassOn ? fxcurvemask::srv(fxcurvemask::Slot::Grass) : nullptr,
            s_unitSRV,          // t3 实体A表 (v6)
            s_lineSRV,          // t4 线条表
            s_heightSrv,        // t5 高度场
            s_anchorSRV,        // t6 实体B表 (v6)
            s_entGridSRV,       // t7 粗网格(offset,count) (v9.1)
            s_entIdxSRV,        // t8 CSR实体索引 (v9.1)
            s_cg.ptsSrv,        // t9 草叶曲线点表 (r27d)
            s_cg.hdrASrv,       // t10 曲线头A (r27d)
            s_cg.hdrBSrv,       // t11 曲线头B (r27d)
            s_cg.gridSrv,       // t12 曲线CSR网格 (r27d)
            s_cg.idxSrv,        // t13 曲线索引 (r27d)
            s_oscSrv,           // t14 树弹簧状态 (r29c)
            s_nearSrv,          // t15 最近链场 (r29g4)
            s_thetaSrv,         // t16 链θ表 (r29g4)
            s_nearSrvB,         // t17 次近链场 (v11 双链连续混合)
        };
        g_dx11.context->PSSetShaderResources(0, 18, srvs);
        g_dx11.context->Draw(4, 0);

        ID3D11ShaderResourceView* nullSrv[18] = {};
        g_dx11.context->PSSetShaderResources(0, 18, nullSrv);
    }
    s_swayMs = (float)((platformGetTime() - swayT0) * 1000.0);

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
    releaseNearField();     // r29g4: 最近链场+θ表
    releaseCurveGpu();      // r27d: 草叶曲线物理表
    releaseSolver();        // r29c: 树弹簧积分器
    SAFE_RELEASE(s_lineSRV);
    SAFE_RELEASE(s_lineBuf);
    SAFE_RELEASE(s_unitSRV);
    SAFE_RELEASE(s_unitBuf);
    SAFE_RELEASE(s_anchorSRV);
    SAFE_RELEASE(s_anchorBuf);
    SAFE_RELEASE(s_entGridSRV);
    SAFE_RELEASE(s_entGridTex);
    SAFE_RELEASE(s_entIdxSRV);
    SAFE_RELEASE(s_entIdxBuf);
    s_entIdxCapacity = 0;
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
    swayrecog::shutdown();   // v10: GPU 识别资源释放
}

} // namespace dx11sway

#endif
