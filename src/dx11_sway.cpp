// ============================================================================
// dx11_sway.cpp — 树林/草地 随风摆动 (DX11 纯GPU后处理)
//
// 架构:
//   - 识别 = 纯 CPU 形态学几何 (sway_recog_gpu): 上部凸起 → 椭圆树冠
//     +中线树干; 草: 三角丛/半椭圆丛/窄条叶。
//   - 草的摆动完全复用树的摆动代码 (同一 csSwaySolver 弹簧积分器)。
//   - 树: 幅度上限 CAP_T, 幅度随风力 (微风+声浪叠加), 频率固定;
//     草: 幅度上限 3×CAP_T, 幅度+频率随风力 (0.5~2Hz) + 纵向弯曲 +
//     横向水波伸缩 (ps_sway.hlsl)。
//   - 物理数据【仅数据不显示】: 识别数据管线保留 (摆动实体/茎线/
//     JSON·叠加图审计导出同源)。
//
// 坐标约定 (与 dx11_ripples 同一空间): mask = 图片 UV [0,1]²
// ============================================================================
#ifdef FCC_USE_DX11

#include "dx11_sway.h"
#include "dx11_context.h"
#include "adaptive_quality.h"   // 特效级别=无 → 摆动全禁
#include "fx_curve_mask.h"
#include "curve.h"              // hasWindSwayCurves, g_overlay
#include "texture_cache.h"      // g_pixelCache (叠加图导出读图像像素)
#include "image_save.h"         // cliPrint (识别诊断输出)
#include "viewer.h"
#include "config.h"             // windFrequency 图片独立参数
#include "sway_recog_gpu.h"     // v12: 纯 CPU 形态学识别 (本文件仅消费)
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
#include <cstdint>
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

// shader 外部化 — 源码见 res/shaders/hlsl/sway/ps_sway.hlsl
static const char* kPSSway() { return shaderMgr::getSource("hlsl/sway/ps_sway.hlsl", "sway"); }

// cbuffer 布局 — 必须与 ps_sway.hlsl 严格一致 (12×float4 = 192 字节)
struct CBSway {
    float r0[4];   // xy=imageCenter, zw=imageDisp
    float r1[4];   // xy=cosSin, z=useMask, w=time
    float r2[4];   // xy=screenSize, zw=windDir
    float r3[4];   // x=windAmp, y=turbAmp, z=gustAmp, w=实体数
    float r4[4];   // xy=forestBoundsMin, zw=forestBoundsMax
    float r5[4];   // xy=grassBoundsMin, zw=grassBoundsMax
    float r6[4];   // x=树位移cap, y=草位移cap, z=grassFreq(Hz), w=线条总数
    float r7[4];   // x=waveLen(1/UV), y=树基频(Hz), z=森林段线条数, w=保留
    float r8[4];   // x=草纵弯波长数, y=草纵弯波幅除数, z=草横波波长数, w=保留
    float r9[4];   // x=草驱动增益, y=树位移系数, z=草位移系数, w=茎判定余量
    float r10[4];  // x=草波动风幅门控增益, y=草横波伸缩率幅, z=草横波时间频率倍率, w=草纵弯时间频率倍率
    float r11[4];  // #2223 x=保留, y=声场局部风半径UV(0.13), z=声场基础增益(2.5), w=保留
};
static_assert(sizeof(CBSway) == 192, "CBSway must be 192 bytes (12×float4) for DX11 cbuffer");

// ============================================================================
// 识别 = 纯 CPU 形态学 (sway_recog_gpu) — 本文件只消费结果
//   物理数据: 树=1黄贝塞尔干+1绿冠; 草=绿三角/半椭圆丛/贝塞尔叶
// ============================================================================
// 线条: x=中心u, yRoot=根v, yTop=顶v, halfW=半宽u (符号编码槽位 >0=forest)
using SwayLine = swayrecog::SwayLine;

// 高度场: 全mask每列 根→顶归一 (根0→顶1), 256×256 RGBA8
//   R=forest高度 G=grass高度 (根0→顶1, h²杠杆用)
//   B=forest列底距 A=grass列底距 (根锁边界条件: 近地面位移绝对锁定)
constexpr int kHeightRes = 256;
struct HeightField {
    std::vector<uint8_t> data;    // 256*256*4
    bool valid = false;
};
HeightField s_height;

// 线条识别状态 (识别触发条件: 图片/mask签名变化)
struct LineDetectState {
    std::vector<SwayLine> lines;      // 识别出的线条
    std::vector<swayrecog::Curve> curves;  // 物理数据曲线 (叠加显示)
    std::string image;                // 识别时的图片
    size_t forestSig = 0;             // mask签名
    size_t grassSig = 0;
    int imgW = 0, imgH = 0;           // 识别 mask 分辨率 (512²)
    bool valid = false;
    int64_t lastMs = 0;
};
LineDetectState s_detect;

// 高度场生成: 每 mask 列扫描 cpuData → 覆盖范围 [vLo(顶), vHi(根)],
// h=(vHi-v)/span 归一写入 RG (线性空间, 采样时 255→1);
// bottomDist=(vHi-v) 绝对距离写 BA (根锁边界条件). 列间平滑.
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
}

// 线条数上限 (StructuredBuffer 固定容量; 超出按显著性截断)
constexpr int kMaxLines = 512;

// ============================================================================
// v12 植株实体 = swayrecog::Entity (凸起段 → 树干/树冠/草丛/草叶物理实体)
// ============================================================================
using SwayEntity = swayrecog::Entity;
std::vector<SwayEntity> s_entities;
constexpr int kMaxEntities = 2048;

// ============================================================================
// DX11 资源
// ============================================================================
ID3D11VertexShader* s_vs = nullptr;      // 复用 ripples vs_top_left
ID3D11PixelShader* s_psSway = nullptr;
ID3D11Buffer* s_cb = nullptr;
ID3D11Buffer* s_lineBuf = nullptr;       // StructuredBuffer<float4> 线条表
ID3D11ShaderResourceView* s_lineSRV = nullptr;
int s_lineCapacity = 0;
int s_lineCountF = 0;                    // 森林段线条数 (分槽布局 [0..nF))
ID3D11Buffer* s_unitBuf = nullptr;       // StructuredBuffer<float4> 实体A表
ID3D11ShaderResourceView* s_unitSRV = nullptr;
ID3D11Buffer* s_anchorBuf = nullptr;     // StructuredBuffer<float4> 实体B表
ID3D11ShaderResourceView* s_anchorSRV = nullptr;
// #2223: 草地参数表 — PS t10, float4×2048 (x=草高, y=硬度, zw=保留)
ID3D11Buffer* s_entPBuf = nullptr;
ID3D11ShaderResourceView* s_entPSRV = nullptr;
// #2223: 声场事件 cbuffer — PS b2 (CBSF, 与 HLSL 严格一致)
struct CBSF {
    int count;   int p0; int p1; int p2;
    float sf[8][4];   // xy=imageUV位置(全图), z=当前幅度, w=年龄s
};
static_assert(sizeof(CBSF) == 144, "CBSF must be 144 bytes");
ID3D11Buffer* s_sfCb = nullptr;
// 声场事件环形缓冲 (主线程: airwave转接写入, frame消费)
struct SFRing { float u, v, peak; double birth; };   // birth=platformGetTime()
SFRing s_sfRing[8];
int s_sfRingIdx = 0;
// 声场事件寿命/衰减 (秒) — 快攻0.05s + 指数衰τ=0.6 (参照水波冲击瞬时感)
constexpr double kSFTtl = 2.5;
constexpr float kSFAttack = 0.05f, kSFTau = 0.6f;
// 粗网格空间索引 — shader归属循环只遍历所在格实体(O(5~15))
constexpr int kGridRes = 64;
ID3D11Texture2D* s_entGridTex = nullptr;            // R32G32_UINT (offset,count)
ID3D11ShaderResourceView* s_entGridSRV = nullptr;
ID3D11Buffer* s_entIdxBuf = nullptr;                // StructuredBuffer<uint> CSR
ID3D11ShaderResourceView* s_entIdxSRV = nullptr;
int s_entIdxCapacity = 0;
ID3D11SamplerState* s_samp = nullptr;
ID3D11SamplerState* s_sampMask = nullptr;
ID3D11RasterizerState* s_rs = nullptr;
ID3D11RasterizerState* s_rsScissor = nullptr;   // ScissorEnable=TRUE
ID3D11DepthStencilState* s_dss = nullptr;
ID3D11BlendState* s_bsOpaque = nullptr;

bool s_inited = false;
int s_shaderGen = -1;   // 绑定 shaderMgr::version() 热重载代数

ID3D11Texture2D* s_sceneTex = nullptr;
ID3D11ShaderResourceView* s_sceneSrv = nullptr;
int s_sceneW = 0, s_sceneH = 0;

// 高度场纹理 (R=forest G=grass 高度; B=forest A=grass 列底距)
ID3D11Texture2D* s_heightTex = nullptr;
ID3D11ShaderResourceView* s_heightSrv = nullptr;
bool s_heightUploaded = false;

// 相位时间 (帧率无关积分; 阵风时加速)
double s_lastTime = 0.0;
float s_phase = 0.0f;

// 风力幅值平滑 (风起渐显/风停淡出)
float s_ampSmooth = 0.0f;
float s_gustSmooth = 0.0f;
// 合成风等效风速平滑 (m/s; 草频率档位判据)
float s_windSpdSmooth = 0.0f;
// 风向平滑 (角度最短差一阶低通)
float s_dirX = 1.0f, s_dirY = 0.0f;
bool s_dirInit = false;
// 本pass CPU侧耗时 (探针诊断)
float s_swayMs = 0.0f;

// ============================================================================
// GPU 时序剖析 (FCC_SWAY_GPU_PROBE=1 启用): 环形 query 池测量
//   capture(拷贝) / solver(CS) / ps(绘制) 三段 GPU 时间 — 定位瓶颈用
// ============================================================================
constexpr int kProbeN = 8;
struct GpuProbe {
    ID3D11Query* ts[4] = {};   // t0=capture前 t1=solver前 t2=draw前 t3=draw后
    ID3D11Query* dis = nullptr;
    bool issued = false;
    bool valid = false;
    float msCap = 0, msSolver = 0, msPs = 0;
};
GpuProbe s_probe[kProbeN];
int s_probeIdx = 0;
bool s_probeOn = false;

void probeShutdown() {
    for (auto& P : s_probe) {
        for (auto*& q : P.ts) SAFE_RELEASE(q);
        SAFE_RELEASE(P.dis);
        P.issued = P.valid = false;
    }
}

void probeFrameBegin() {
    if (!s_probeOn) {
        char b[8] = {};
        s_probeOn = GetEnvironmentVariableA("FCC_SWAY_GPU_PROBE", b,
                                            sizeof(b)) && b[0] == '1';
        static bool s_prDiag = false;
        if (s_probeOn && !s_prDiag) {
            s_prDiag = true;
            cliPrint("[sway] GPU probe ON\n");
        }
        if (!s_probeOn && !s_prDiag && b[0]) {
            s_prDiag = true;
            cliPrint("[sway] GPU probe env='%s'\n", b);
        }
    }
    if (!s_probeOn || !g_dx11.device || !g_dx11.context) return;
    GpuProbe& P = s_probe[s_probeIdx];
    if (!P.ts[0]) {
        D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP, 0 };
        for (auto*& q : P.ts)
            g_dx11.device->CreateQuery(&qd, &q);
        D3D11_QUERY_DESC dd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
        g_dx11.device->CreateQuery(&dd, &P.dis);
    }
    // ── 读回本槽位上一轮发出的测量 (kProbeN 帧前, GPU 早已完成, 无 stall) ──
    if (P.issued) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT df = {};
        UINT64 t[4] = {};
        HRESULT hrD = g_dx11.context->GetData(P.dis, &df, sizeof(df), 0);
        static int s_dbgN = 0;
        if (s_dbgN++ < 3)
            cliPrint("[sway] probe rd hr=0x%08lX disj=%d freq=%llu\n",
                     (unsigned long)hrD, (int)df.Disjoint,
                     (unsigned long long)df.Frequency);
        if (hrD == S_OK &&
            df.Disjoint == FALSE && df.Frequency > 0) {
            bool ok = true;
            for (int i = 0; i < 4; i++) {
                HRESULT hrT = P.ts[i]
                    ? g_dx11.context->GetData(P.ts[i], &t[i], sizeof(UINT64),
                                              0)
                    : E_POINTER;
                if (s_dbgN < 6 && hrT != S_OK)
                    cliPrint("[sway] probe ts[%d] hr=0x%08lX ptr=%d\n", i,
                             (unsigned long)hrT, (int)(P.ts[i] != nullptr));
                if (hrT != S_OK) { ok = false; break; }
            }
            if (ok) {
                P.msCap = (float)((t[1] - t[0]) / (double)df.Frequency * 1000.0);
                P.msSolver = (float)((t[2] - t[1]) / (double)df.Frequency * 1000.0);
                P.msPs = (float)((t[3] - t[2]) / (double)df.Frequency * 1000.0);
                P.valid = true;
                static double s_lastPr = -1.0;
                double nowP = platformGetTime();
                if (nowP - s_lastPr >= 1.0) {
                    s_lastPr = nowP;
                    dbgPrint("[摆动GPU] cap=%.3fms solver=%.3fms ps=%.3fms "
                             "sum=%.3fms\n",
                             P.msCap, P.msSolver, P.msPs,
                             P.msCap + P.msSolver + P.msPs);
                }
            }
        }
        P.issued = false;
    }
    // ── 本帧发出 (当前槽位) ──
    if (P.dis && P.ts[0]) {
        g_dx11.context->Begin(P.dis);
        g_dx11.context->End(P.ts[0]);
    }
}

void probeMark(int slot) {
    if (!s_probeOn || !g_dx11.context) return;
    GpuProbe& P = s_probe[s_probeIdx];
    if (P.ts[slot]) g_dx11.context->End(P.ts[slot]);
}

void probeFrameEnd() {
    if (!s_probeOn || !g_dx11.context) return;
    GpuProbe& P = s_probe[s_probeIdx];
    if (P.ts[3]) g_dx11.context->End(P.ts[3]);   // draw后时间戳
    g_dx11.context->End(P.dis);
    P.issued = true;
    s_probeIdx = (s_probeIdx + 1) % kProbeN;
}

// #2223: 声场事件转接 (airwave 主线程每帧推送; 参照水面波纹触发原理 —
// 全图声场坐标 x,y∈[-1,1] → 图片UV; force=归一化能量0~1)
static void sfPush(float x, float y, float force) {
    if (force <= 1e-5f) return;
    SFRing& R = s_sfRing[s_sfRingIdx];
    R.u = (x + 1.0f) * 0.5f;
    R.v = (1.0f - y) * 0.5f;   // 声场y: -1低频/底 → v=1底 (与PS imageUV一致)
    R.peak = force;
    R.birth = platformGetTime();
    s_sfRingIdx = (s_sfRingIdx + 1) % 8;
}

void runLineDetection() {
    double t0 = platformGetTime();
    // 不预清旧数据: 识别失败时保留旧曲线 → 叠加显示不闪烁
    s_entities.clear();

    const bool forestOn = fxcurvemask::active(fxcurvemask::Slot::Forest);
    const bool grassOn = fxcurvemask::active(fxcurvemask::Slot::Grass);
    if (!forestOn && !grassOn) return;

    // ── 纯贝塞尔直算 — 直接从线框曲线采样多边形, 凸起数=实体数
    //    (不分析像素, 完全按线框贝塞尔曲线计算) ──
    swayrecog::RecogParams rp;              // config.h recog* 字段
    rp.minDepth = g_config.recogMinDepth;
    rp.bladeMaxW = g_config.recogBladeMaxW;
    rp.bladeMinDepth = g_config.recogBladeMinDepth;
    rp.ellCrownV = g_config.recogEllCrownV;
    rp.rootSkewMax = g_config.recogRootSkewMax;
    rp.trunkTopRatio = g_config.recogTrunkTopRatio;
    std::vector<std::vector<swayrecog::Vec2>> fPolys, gPolys;
    std::vector<swayrecog::GrassPolyParams> gPolyParams;  // #2223 与gPolys一一对应
    {
        for (const auto& c : g_overlay.currentCurves()) {
            if (c.anchors.size() < 3) continue;
            bool isF = c.objectKind == ObjectKind::Forest;
            bool isG = c.objectKind == ObjectKind::Grass;
            if (!isF && !isG) continue;
            std::vector<ImVec2> pts = sampleClosedCurve(c.anchors, 24, c.isRect);
            std::vector<swayrecog::Vec2> poly;
            poly.reserve(pts.size());
            for (const auto& p : pts) poly.push_back({p.x, p.y});
            if (isG) gPolyParams.push_back({c.grass.height, c.grass.hardness});
            (isF ? fPolys : gPolys).push_back(std::move(poly));
        }
    }
    swayrecog::Result res;
    if (!swayrecog::recognize(fPolys, gPolys, res, rp, gPolyParams)) {
        LOGW("[摆动#1694] 识别失败 (保持旧数据)\n");  // 错误路径归级
        return;
    }
    cliPrint("[sway#1694] v13: F多边形=%d G多边形=%d segs=%d 实体=%d 曲线=%d\n",
             (int)fPolys.size(), (int)gPolys.size(), res.segTotal,
             (int)res.entities.size(), (int)res.curves.size());
    // 树频率按高低诊断 (每次重识别一行, 与 csSwaySolver 同公式)
    {
        char buf[256];
        int n = 0, printed = 0;
        for (const auto& E : res.entities) {
            if (!E.isForest) continue;
            if (n++ >= 8) break;   // 最多8棵防刷屏
            float h = (std::max)(E.rootY - E.vTop, 0.001f);
            float hn = (std::min)(h / (std::max)(g_config.swayTreeFreqHeightRef,
                                                 0.01f), 1.0f);
            float f = g_config.swayTreeFreqShort +
                      (g_config.swayTreeFreqTall - g_config.swayTreeFreqShort) * hn;
            int off = snprintf(buf + printed, sizeof(buf) - printed,
                               printed ? " h%.3f→%.2fHz" : "树频率[h→Hz]: h%.3f→%.2fHz",
                               h, f);
            if (off < 0 || printed + off >= (int)sizeof(buf)) break;
            printed += off;
        }
        if (printed) cliPrint("[sway#1694] %s\n", buf);
    }
    // 诊断: 线框多边形可视化 (树=红/草=蓝; FCC_WIRE_DIAG=1 门控)
    {
        char wd[8] = {};
        if (GetEnvironmentVariableA("FCC_WIRE_DIAG", wd, sizeof(wd)) &&
            wd[0] == '1') {
            std::shared_ptr<std::vector<uint8_t>> wpx;
            int wpw = 0, wph = 0;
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
                    wpx = it->second.pixels;
                    wpw = it->second.w;
                    wph = it->second.h;
                }
            }
            if (wpx)
                swayrecog::exportPolys(fPolys, gPolys, wpx->data(), wpw, wph,
                                       "temp\\fb_polys.png");
        }
    }
    s_detect.lines = std::move(res.lines);
    s_entities = res.entities;              // 拷贝保留 → exportJson 审计

    buildHeightField();   // 全mask高度场 (根0→顶1) — h²杠杆用 (CPU小场)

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
    s_detect.imgW = fxcurvemask::resolution(fxcurvemask::Slot::Forest);
    s_detect.imgH = s_detect.imgW;
    s_detect.valid = true;
    s_detect.lastMs = (int64_t)((platformGetTime() - t0) * 1000.0);
    // 物理数据 (实体+曲线) 导出 json 供人工检查 (在 curves move 前调用)
    swayrecog::exportJson(res, g_overlay.currentImage.c_str(),
                          "temp\\sway_entities.json");
    // FCC_DUMP_FB=1: 叠加图导出 temp/fb.png (审计用; 必须在 curves move 前调用)
    {
        char fb[8] = {};
        if (GetEnvironmentVariableA("FCC_DUMP_FB", fb, sizeof(fb)) &&
            fb[0] == '1') {
            // 像素缓存: 当前图 RGBA (g_pixelCache 键=反斜杠/正斜杠都查)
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
                    pxCopy = it->second.pixels;
                    pw = it->second.w;
                    ph = it->second.h;
                }
            }
            if (pxCopy)
                swayrecog::exportOverlay(res, pxCopy->data(), pw, ph,
                                         "temp\\fb.png");
        }
    }
    // 物理数据曲线留存 → 线框层叠加显示 (显示线框时显示树/草物理数据)
    s_detect.curves = std::move(res.curves);
    dbgPrint("[摆动#1694] v13 识别: 线条=%d 实体=%d 曲线=%d %s\n",
             (int)s_detect.lines.size(), (int)s_entities.size(),
             (int)s_detect.curves.size(), res.statsLine.c_str());
}

// ============================================================================
// DX11 资源创建 (ensureShaders)
// ============================================================================
bool compilePS(const char* src, ID3D11PixelShader** out) {
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShader(src, "main", "ps_5_0", &blob) || !blob) return false;
    HRESULT hr = g_dx11.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out);
    blob->Release();
    return SUCCEEDED(hr) && *out;
}

// ============================================================================
// 弹簧积分器: 状态缓冲 (θ, vel, 0, 0)/实体 + csSwaySolver 每帧 dispatch
//   树+草 = 有状态受迫阻尼谐振子 (草复用树摆动)
// ============================================================================
ID3D11Buffer* s_oscBuf = nullptr;            // StructuredBuffer<float4> 状态
ID3D11ShaderResourceView* s_oscSrv = nullptr;
ID3D11UnorderedAccessView* s_oscUav = nullptr;
ID3D11Buffer* s_oscStaging = nullptr;        // θ回读staging (--debug 探针)
ID3D11ComputeShader* s_solverCS = nullptr;
ID3D11Buffer* s_solverCb = nullptr;
int s_solverGen = -1;                        // shaderMgr 热重载代

void releaseSolver() {
    SAFE_RELEASE(s_oscSrv);
    SAFE_RELEASE(s_oscUav);
    SAFE_RELEASE(s_oscBuf);
    SAFE_RELEASE(s_oscStaging);
    SAFE_RELEASE(s_solverCS);
    SAFE_RELEASE(s_solverCb);
    s_solverGen = -1;
}

bool ensureSolver() {
    // #10138 查询化: solver CS 编译移后台; 缓冲资源(毫秒级)惰性建。
    if (!g_dx11.device || !g_dx11.context) return false;   // 防御: 设备未就绪/已移除
    if (!s_solverCS) {   // CS 缺 → 后台编译(adopt 换装), 完成前摆动跳过
        kickBgCompile();
        return false;
    }
    if (s_oscBuf && s_oscSrv && s_oscUav && s_solverCb) return true;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 2048 * 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    // 必须含 UAV 标志 — 缺失使 CreateUAV 永远失败 → solver 从未运行
    //   (弹簧全零=无摆动), 且残留半初始化状态
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 16;
    if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_oscBuf))) {
        cliPrint("[sway] ensureSolver FAIL: CreateBuffer oscBuf\n");
        releaseSolver();   // 失败整体回滚
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.NumElements = 2048;
    if (FAILED(g_dx11.device->CreateShaderResourceView(s_oscBuf, &sd, &s_oscSrv))) {
        cliPrint("[sway] ensureSolver FAIL: CreateSRV oscSrv\n");
        releaseSolver();   // 失败整体回滚
        return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = 2048;
    if (FAILED(g_dx11.device->CreateUnorderedAccessView(s_oscBuf, &ud, &s_oscUav))) {
        cliPrint("[sway] ensureSolver FAIL: CreateUAV oscUav\n");
        releaseSolver();   // 失败整体回滚
        return false;
    }
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 64;   // SolverCB 4×float4 (树频率按高低)
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(g_dx11.device->CreateBuffer(&cbd, nullptr, &s_solverCb))) {
        cliPrint("[sway] ensureSolver FAIL: CreateBuffer solverCb\n");
        releaseSolver();   // 失败整体回滚
        return false;
    }
    // θ回读 staging (--debug 探针: GPU弹簧角位移统计 → 幅度↔风力关联)
    if (!s_oscStaging) {
        D3D11_BUFFER_DESC sbd = {};
        sbd.ByteWidth = 2048 * 16;
        sbd.Usage = D3D11_USAGE_STAGING;
        sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(g_dx11.device->CreateBuffer(&sbd, nullptr, &s_oscStaging)))
            s_oscStaging = nullptr;   // 仅诊断探针, 失败不阻断
    }
    return true;
}

// 每帧一步弹簧积分 (ps 绘制前调用; ps_sway 读 oscRd 得各实体 θ)
void runSolver(float dt, float windAmp, float gustAmp, float turbAmp,
               float dirX, float dirY, float baseFreq, float waveLen,
               float phase, float grassFreq, float grassDriveGain,
               float treeFreqShort, float treeFreqTall,
               float treeFreqHeightRef, int entCount) {
    if (entCount <= 0) return;
    if (!ensureSolver()) return;
    float cb[16] = { dt, windAmp, gustAmp, turbAmp,
                     dirX, dirY, baseFreq, waveLen,
                     phase, (float)entCount, grassFreq, grassDriveGain,
                     treeFreqShort, treeFreqTall, treeFreqHeightRef, 0.0f };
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
    SAFE_RELEASE(s_rsScissor);
    SAFE_RELEASE(s_dss);
    SAFE_RELEASE(s_bsOpaque);
    s_inited = false;
}

bool ensureShaders() {
    // #10138 热重载查询化: 主线程不做 D3DCompile。有可用shader→继续渲染
    // (后台重建期间旧版继续出图); 无→派发后台首编, 完成前跳过摆动pass。
    if (s_vs && s_psSway && s_inited) return true;
    kickBgCompile();
    return false;
}


// 线条数据变化 → 上传 StructuredBuffer
// 分槽布局: [0..nF)=forest 段(保序), [nF..nF+nG)=grass 段(保序) —
//   PS 茎线循环只遍历本槽段 (同槽内相对顺序不变 → "第一条匹配"语义
//   稳定; mask 内像素线条遍历次数减半)
void uploadLines() {
    if (!s_lineBuf || !s_detect.valid) return;
    // 填充到容量 (不足补0)
    static std::vector<float> pad;
    pad.assign((size_t)kMaxLines * 4, 0.0f);
    int n = (int)s_detect.lines.size();
    if (n > kMaxLines) n = kMaxLines;
    int nF = 0;
    for (int i = 0; i < n; i++)
        if (s_detect.lines[i].isForest) nF++;
    int iF = 0, iG = 0;
    for (int i = 0; i < n; i++) {
        const auto& L = s_detect.lines[i];
        // halfW 符号编码槽位: >0=forest, <0=grass (GPU abs 解码)
        float wSlot = L.isForest ? L.halfW : -L.halfW;
        int dst = L.isForest ? iF++ : nF + iG++;
        pad[dst * 4 + 0] = L.x;
        pad[dst * 4 + 1] = L.yRoot;
        pad[dst * 4 + 2] = L.yTop;
        pad[dst * 4 + 3] = wSlot;
    }
    g_dx11.context->UpdateSubresource(s_lineBuf, 0, nullptr, pad.data(), 0, 0);
    s_lineCountF = nF;   // PS r7.z (森林段长)
}

// 实体表 → GPU 双StructuredBuffer (entityA/entityB) + #2223 草地参数表entP
void uploadUnits() {
    if (!s_unitBuf || !s_detect.valid) return;
    static std::vector<float> upad, apad, padP;
    upad.assign((size_t)kMaxEntities * 4, 0.0f);
    apad.assign((size_t)kMaxEntities * 4, 0.0f);
    padP.assign((size_t)kMaxEntities * 4, 0.0f);
    int n = (int)s_entities.size();
    if (n > kMaxEntities) n = kMaxEntities;
    for (int i = 0; i < n; i++) {
        const auto& E = s_entities[i];
        upad[i * 4 + 0] = E.cx;        // A: 质心x
        upad[i * 4 + 1] = E.rootY;     //    根v
        upad[i * 4 + 2] = E.radius;    //    水平半宽UV (冠底半宽/丛半宽/叶半宽)
        upad[i * 4 + 3] = E.vTop;      //    顶v (凸起峰点)
        apad[i * 4 + 0] = E.trunkX;    // B: 顶轴x (树=干轴/草=丛顶·叶梢; 支点在shader按槽选)
        apad[i * 4 + 1] = E.crownV;    //    冠底界v (干/冠分界)
        apad[i * 4 + 2] = std::min(E.areaF / 4000.0f, 1.0f); // 面积归一
        // w = 16*槽位 + 类型 (GPU同槽过滤+类型物理查表)
        apad[i * 4 + 3] = (E.isForest ? 16.0f : 0.0f) + (float)E.type;
        // #2223 entP: x=草高, y=硬度 (识别从源曲线继承; 树林默认值不消费)
        padP[i * 4 + 0] = E.grassH;
        padP[i * 4 + 1] = E.hardness;
    }
    g_dx11.context->UpdateSubresource(s_unitBuf, 0, nullptr, upad.data(), 0, 0);
    g_dx11.context->UpdateSubresource(s_anchorBuf, 0, nullptr, apad.data(), 0, 0);
    if (s_entPBuf)
        g_dx11.context->UpdateSubresource(s_entPBuf, 0, nullptr, padP.data(), 0, 0);

    // 粗网格空间索引: AABB光栅化→64×64 CSR (offset,count+索引表)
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
        // 只上传实际有效元素 (UpdateSubresource 无 box 时按整个 buffer 读)
        D3D11_BOX ibox = { 0, 0, 0, (UINT)gidx.size() * 4, 1, 1 };
        g_dx11.context->UpdateSubresource(s_entIdxBuf, 0, &ibox, gidx.data(),
                                          0, 0);
    }
}

// 高度场 → 纹理 (R=forest G=grass)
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

bool captureScene(int cpX, int cpY, int cpW, int cpH) {
    int w = g_dx11.width, h = g_dx11.height;
    if (w < 1 || h < 1) return false;
    if (!g_dx11.device || !g_dx11.context || !g_dx11.swapChain) return false;  // 防御: 设备移除/未就绪
    if (!ensureScene(w, h)) return false;

    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);

    if (g_dx11.sceneTex) {
        // #9656: 离屏 sceneTex 拷贝 (MSAA 已移除)。
        // ResolveSubresource 不支持子区域 → 保持全量 (区域拷贝走 backbuffer
        // 回退路径; sceneTex 常态路径全量拷贝开销可接受)
        g_dx11.context->CopyResource(s_sceneTex, g_dx11.sceneTex);
    } else {
        ID3D11Texture2D* backBuf = nullptr;
        g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuf);
        if (!backBuf) return false;
        // 区域拷贝: 只刷新 sway 绘制区(scissor)∪位移采样源(cap 余量) —
        //   PS 对该区域外不写不读(plain/bg 采样均 ⊆ copyRect), 区域外保持
        //   上一帧内容不被消费 → 后处理语义与全屏 CopyResource 等价
        //   FCC_SWAY_FULLCOPY=1: 诊断开关, 强制全量拷贝 (对比区域拷贝开销)
        {
            static bool fullCopy = []() {
                char b[8] = {};
                return GetEnvironmentVariableA("FCC_SWAY_FULLCOPY", b,
                                               sizeof(b)) && b[0] == '1';
            }();
            D3D11_BOX box;
            box.left = (UINT)cpX;
            box.top = (UINT)cpY;
            box.right = (UINT)(cpX + cpW);
            box.bottom = (UINT)(cpY + cpH);
            box.front = 0;
            box.back = 1;
            if (fullCopy || (cpW == w && cpH == h)) {
                g_dx11.context->CopyResource(s_sceneTex, backBuf);
            } else {
                g_dx11.context->CopySubresourceRegion(s_sceneTex, 0, (UINT)cpX,
                                                      (UINT)cpY, 0, backBuf, 0,
                                                      &box);
            }
        }
        backBuf->Release();
    }
    return true;
}

int precompileShadersImpl() {
    struct Item { const char* src; const char* target; const char* entry; };
    const Item items[] = {
        {shaderMgr::getSource("hlsl/ripples/vs_top_left.hlsl", "ripples"), "vs_5_0", "main"},
        {kPSSway(), "ps_5_0", "main"},
        {kPSSway(), "cs_5_0", "csSwaySolver"},   // 弹簧积分器预热
    };
    int ok = 0;
    for (const auto& it : items) {
        ID3DBlob* blob = nullptr;
        if (it.src && dx11CompileShader(it.src, it.entry, it.target, &blob) && blob) {
            ++ok;
            blob->Release();
        }
    }
    return ok;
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
    if (solverCS) solverCS->Release();
    *this = ShaderBuild{};
}

// 任意线程: D3DCompile+设备Create(无线程标志=线程安全); 源码经
// getSourceCopy 锁内拷贝。失败保留旧 shader。
bool compileShadersBg(ShaderBuild& b) {
    if (!g_dx11.device) return false;
    std::string vsSrc, psSrc;
    if (!shaderMgr::getSourceCopy("hlsl/ripples/vs_top_left.hlsl", "ripples", vsSrc) ||
        !shaderMgr::getSourceCopy("hlsl/sway/ps_sway.hlsl", "sway", psSrc)) {
        dbgPrint("[sway] 热重载bg: shader 源文件缺失\n");
        return false;
    }
    ID3DBlob* vsBlob = nullptr;
    if (!dx11CompileShader(vsSrc.c_str(), "main", "vs_5_0", &vsBlob) || !vsBlob)
        return false;
    ID3D11VertexShader* vs = nullptr;
    g_dx11.device->CreateVertexShader(vsBlob->GetBufferPointer(),
                                      vsBlob->GetBufferSize(), nullptr, &vs);
    vsBlob->Release();
    if (!vs) return false;
    b.release();
    b.vs = vs;
    if (!compilePS(psSrc.c_str(), &b.ps)) { b.release(); return false; }
    {
        // 弹簧积分器: 同一 ps_sway.hlsl 的 csSwaySolver 入口
        ID3DBlob* blob = nullptr;
        if (!dx11CompileShader(psSrc.c_str(), "csSwaySolver", "cs_5_0", &blob) ||
            !blob) {
            b.release();
            return false;
        }
        HRESULT hr = g_dx11.device->CreateComputeShader(
            blob->GetBufferPointer(), blob->GetBufferSize(), nullptr,
            &b.solverCS);
        blob->Release();
        if (FAILED(hr) || !b.solverCS) {
            b.release();
            return false;
        }
    }
    return true;
}

// 主线程: 换装(全成功才替换+建CB/sampler; 失败/不完整自清保留旧)
void adoptShaders(ShaderBuild& b) {
    if (!g_dx11.device || !b.vs || !b.ps || !b.solverCS) {
        dbgPrint("[sway] 热重载: 换装产物不完整, 保留旧shader\n");
        b.release();
        return;
    }
    SAFE_RELEASE(s_vs);
    SAFE_RELEASE(s_psSway);
    SAFE_RELEASE(s_solverCS);
    s_vs = b.vs; s_psSway = b.ps; s_solverCS = b.solverCS;
    b = ShaderBuild{};
    s_shaderGen = (int)shaderMgr::version();
    s_solverGen = (int)shaderMgr::version();

    if (!s_cb) {
        D3D11_BUFFER_DESC cbd = {};
        cbd.ByteWidth = sizeof(CBSway);   // 192 (12×float4, #2223 r11)
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&cbd, nullptr, &s_cb);
    }

    // 线条 StructuredBuffer (容量固定 kMaxLines)
    if (!s_lineBuf) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = kMaxLines * 16;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_lineBuf))) return;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = kMaxLines;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_lineBuf, &sd, &s_lineSRV)))
            return;
        s_lineCapacity = kMaxLines;
    }

    // 植株实体 StructuredBuffer (A/B双表 + #2223 P草地参数表)
    if (!s_unitBuf) {
        D3D11_BUFFER_DESC ubd = {};
        ubd.ByteWidth = kMaxEntities * 16;
        ubd.Usage = D3D11_USAGE_DEFAULT;
        ubd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ubd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        ubd.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&ubd, nullptr, &s_unitBuf))) return;
        D3D11_SHADER_RESOURCE_VIEW_DESC usd = {};
        usd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        usd.Buffer.NumElements = kMaxEntities;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_unitBuf, &usd, &s_unitSRV)))
            return;
        if (FAILED(g_dx11.device->CreateBuffer(&ubd, nullptr, &s_anchorBuf))) return;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_anchorBuf, &usd, &s_anchorSRV)))
            return;
        if (FAILED(g_dx11.device->CreateBuffer(&ubd, nullptr, &s_entPBuf))) return;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_entPBuf, &usd, &s_entPSRV)))
            return;
    }

    // #2223 声场事件 cbuffer (PS b2, DYNAMIC 144B)
    if (!s_sfCb) {
        D3D11_BUFFER_DESC scbd = {};
        scbd.ByteWidth = sizeof(CBSF);
        scbd.Usage = D3D11_USAGE_DYNAMIC;
        scbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        scbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_dx11.device->CreateBuffer(&scbd, nullptr, &s_sfCb))) return;
    }

    // 粗网格索引纹理 64×64 R32G32_UINT (offset,count → CSR)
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
            return;
        D3D11_SHADER_RESOURCE_VIEW_DESC gsd = {};
        gsd.Format = DXGI_FORMAT_R32G32_UINT;
        gsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        gsd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_entGridTex, &gsd,
                                                           &s_entGridSRV))) {
            SAFE_RELEASE(s_entGridTex);
            return;
        }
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
        // scissor 光栅化 — sway 只写 mask bounds∪ 覆盖区, 区域外像素
        //   完全不跑 PS (全屏 PS 对 mask 外像素也需做 scene+mask 采样 early-out)
        rd.ScissorEnable = TRUE;
        g_dx11.device->CreateRasterizerState(&rd, &s_rsScissor);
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
    dbgPrint("[sway] 热重载: shader 重建成功\n");
}

// 首编后台派发: 主线程 ensureShaders/ensureSolver 发现缺失时调用。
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

// #2223 声场事件转接 (头文件声明; airwave 主线程推送) → 内部环形缓冲 sfPush
void onSoundFieldImpact(float x, float y, float force) { sfPush(x, y, force); }

bool shouldRun() {
    // 性能A/B诊断: FCC_SWAY_OFF=1 → 完全跳过摆动pass
    //   (同构建同线框下隔离摆动GPU开销的纯净对比开关)
    {
        static int swayOff = -1;
        if (swayOff < 0) {
            char b[8] = {};
            swayOff = (GetEnvironmentVariableA("FCC_SWAY_OFF", b, sizeof(b)) &&
                       b[0] == '1') ? 1 : 0;
        }
        if (swayOff) return false;
    }
    // 特效级别=无 — 摆动全禁
    if (aq::effectsDisabled()) return false;
    // 局部物理(布料开关 sbEnabled)关闭 → 树/草摆动一并关闭
    if (!g_config.sbEnabled) return false;
    if (!g_dx11.device) return false;
    return hasWindSwayCurves();
}

bool recogValid() {
    return s_detect.valid;   // 识别完成且数据有效 (自动测试推进门控)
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
    //  拖拽中跳过重识别; mask栅格跟上前 (rasterUpToDate) 不识别。
    {
        const std::string& img = g_overlay.currentImage;
        size_t fs = fxcurvemask::currentCurveSig(fxcurvemask::Slot::Forest);
        size_t gs = fxcurvemask::currentCurveSig(fxcurvemask::Slot::Grass);
        const bool interacting = g_overlay.isDrawing ||
                                 g_overlay.isDraggingPoint ||
                                 g_overlay.isDraggingCurve;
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
                uploadUnits();
                uploadHeightField();
                if (s_oscUav) {        // 实体表变化 → 弹簧状态清零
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
    // dt 钳 0.06s: 草弹簧 ωn_max≈14.5rad/s 半隐式欧拉稳定域 ωn·dt<1.0
    //   (0.87 稳定) — 防偶发大 dt 帧数值失稳; 0.06 下 15fps 低帧率机
    //   时间流速≈90% (取值过小会使低帧率下摆动明显变慢)
    if (dt > 0.06f) dt = 0.06f;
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
                // 方向旋转低通 τ=2.0s: 随机阵向每 0.35s 跳变, τ 过小跟随过快
                //   → 摆向快速反转 → 位移抵消看不出摆动;
                //   2.0s 单位矢量旋转插值保模长=1 不归零, 方向缓慢漂移自然
                float dAlpha = 1.0f - expf(-dt / 2.0f);
                float rot = ang * dAlpha;
                float c = cosf(rot), s = sinf(rot);
                float nx = s_dirX * c - s_dirY * s;
                float ny = s_dirX * s + s_dirY * c;
                float nl = sqrtf(nx * nx + ny * ny);
                if (nl > 1e-6f) { s_dirX = nx / nl; s_dirY = ny / nl; }
            }
        }
    }

    // ── sway 覆盖区: 每槽各自 bounds → 屏幕 AABB (双 draw scissor) ──
    //   森林/草地矩形分开绘制: PS 像素 = 两矩形并集(通常远小于 bounds∪ 单矩形,
    //   相邻槽不再互相撑大绘制区); 重叠区两次绘制输出相同 (PS 确定性幂等)。
    //   bounds 缓存由 fx_curve_mask sync() 光栅化时预计算, 每帧 O(1) 读取。
    float fB[4] = { 0, 0, 1, 1 }, gB[4] = { 0, 0, 1, 1 };
    const bool fOk = forestOn && fxcurvemask::getBoundsUV(
        fxcurvemask::Slot::Forest, fB[0], fB[1], fB[2], fB[3]);
    const bool gOk = grassOn && fxcurvemask::getBoundsUV(
        fxcurvemask::Slot::Grass, gB[0], gB[1], gB[2], gB[3]);
    // pad: mask盒模糊柔边(~2texel) + 0.25~0.5 渐变带参与混合的像素
    const float pad = 8.0f / 512.0f;
    D3D11_RECT slotRect[2] = {};         // [0]=forest [1]=grass
    bool rectOk[2] = { false, false };
    auto calcSlotRect = [&](const float* b, D3D11_RECT& out) {
        float uMin = (std::max)(0.0f, b[0] - pad);
        float vMin = (std::max)(0.0f, b[1] - pad);
        float uMax = (std::min)(1.0f, b[2] + pad);
        float vMax = (std::min)(1.0f, b[3] + pad);
        // bounds 4角 → 旋转屏幕像素 AABB (与 PS pixelToImageUV 同一 imageXform)
        const float cornerUV[4][2] = {
            {uMin, vMin}, {uMax, vMin}, {uMin, vMax}, {uMax, vMax}};
        float sxMin = 1e9f, syMin = 1e9f, sxMax = -1e9f, syMax = -1e9f;
        for (int i = 0; i < 4; i++) {
            float lx = (cornerUV[i][0] - 0.5f) * xf.dw;
            float ly = (cornerUV[i][1] - 0.5f) * xf.dh;
            float sx = xf.cx + xf.cosR * lx - xf.sinR * ly;
            float sy = xf.cy + xf.sinR * lx + xf.cosR * ly;
            sxMin = (std::min)(sxMin, sx); syMin = (std::min)(syMin, sy);
            sxMax = (std::max)(sxMax, sx); syMax = (std::max)(syMax, sy);
        }
        out.left = (std::max)(0, (int)(sxMin - 1.0f));
        out.top = (std::max)(0, (int)(syMin - 1.0f));
        out.right = (std::min)(g_dx11.width, (int)(sxMax + 2.0f));
        out.bottom = (std::min)(g_dx11.height, (int)(syMax + 2.0f));
        return out.right > out.left && out.bottom > out.top;
    };
    if (fOk) rectOk[0] = calcSlotRect(fB, slotRect[0]);
    if (gOk) rectOk[1] = calcSlotRect(gB, slotRect[1]);
    // 绘制/拷贝总覆盖区 = 两槽矩形并集 (任一槽失败 → 另一槽; 全失败 → 全屏)
    D3D11_RECT scRect;
    if (rectOk[0] && rectOk[1]) {
        scRect.left = (std::min)(slotRect[0].left, slotRect[1].left);
        scRect.top = (std::min)(slotRect[0].top, slotRect[1].top);
        scRect.right = (std::max)(slotRect[0].right, slotRect[1].right);
        scRect.bottom = (std::max)(slotRect[0].bottom, slotRect[1].bottom);
    } else if (rectOk[0]) {
        scRect = slotRect[0];
    } else if (rectOk[1]) {
        scRect = slotRect[1];
    } else {
        scRect.left = scRect.top = 0;
        scRect.right = g_dx11.width;
        scRect.bottom = g_dx11.height;
    }
    probeFrameBegin();
    // ── 场景拷贝: 只刷新 PS 会读取的区域 —
    //    plain 采样 ⊆ 槽矩形; bg 位移采样 ≤ cap → 槽矩形扩 R。
    //    两槽矩形各自扩 R 后独立拷贝 (比 ∪AABB 省两矩形间空隙);
    //    相邻/重叠时合并为一次拷贝 (重复拷贝浪费带宽); 全失败 → 全屏。
    {
        float capMaxUV = (std::max)(g_config.swayCapTree,
                                    g_config.swayCapTree *
                                        g_config.swayGrassAmpMult);
        float diag = sqrtf(xf.dw * xf.dw + xf.dh * xf.dh);
        const int R = (int)ceilf(capMaxUV * diag) + 6;
        auto expandClamp = [&](const D3D11_RECT& in) {
            D3D11_RECT r;
            r.left = (std::max)(0, (int)in.left - R);
            r.top = (std::max)(0, (int)in.top - R);
            r.right = (std::min)(g_dx11.width, (int)in.right + R);
            r.bottom = (std::min)(g_dx11.height, (int)in.bottom + R);
            return r;
        };
        auto doCopy = [&](const D3D11_RECT& r) {
            if (!captureScene(r.left, r.top, r.right - r.left,
                              r.bottom - r.top)) {
                probeFrameEnd();   // 提前返回路径也要闭合 DISJOINT
                return false;
            }
            return true;
        };
        bool ok = true;
        if (rectOk[0] && rectOk[1]) {
            D3D11_RECT r0 = expandClamp(slotRect[0]);
            D3D11_RECT r1 = expandClamp(slotRect[1]);
            if (r0.left <= r1.right && r1.left <= r0.right &&
                r0.top <= r1.bottom && r1.top <= r0.bottom) {
                // 相邻/重叠 → 一次并集拷贝
                D3D11_RECT u;
                u.left = (std::min)(r0.left, r1.left);
                u.top = (std::min)(r0.top, r1.top);
                u.right = (std::max)(r0.right, r1.right);
                u.bottom = (std::max)(r0.bottom, r1.bottom);
                ok = doCopy(u);
            } else {
                ok = doCopy(r0) && doCopy(r1);
            }
        } else if (rectOk[0]) {
            ok = doCopy(expandClamp(slotRect[0]));
        } else if (rectOk[1]) {
            ok = doCopy(expandClamp(slotRect[1]));
        } else {
            ok = doCopy(D3D11_RECT{ 0, 0, g_dx11.width, g_dx11.height });
        }
        if (!ok) return;
    }
    probeMark(1);

    // ── 弹簧积分步 (每帧; ps_sway 读 oscRd 得各实体 θ — 树+草共用) ──
    float ampForSolver = (s_ampSmooth < 1e-4f) ? 0.0f : s_ampSmooth;
    // 草频率: 风速(微风/声浪叠加)<swayGrassFreqWindLo → 固定
    //   swayGrassFreqMin; ≥ → 随风速线性升到 swayGrassFreqMax
    {
        float wsp = (std::max)(p.windSpeed, 0.0f);
        // 频率档位专用强低通 (τ=1.5s 恒定) — 大风力应"逐渐增加摆动频率"
        //   而非抽搐: 快低通会把声浪阵发的高频波动直接传导为 grassFreq
        //   快速往复 → 波动相位速率抖动=抽搐感。
        //   频率必须远慢于幅度包络(幅度τ0.25/0.6 不变, 只慢频率)。
        s_windSpdSmooth += (wsp - s_windSpdSmooth) *
                           (1.0f - expf(-dt / 1.5f));
    }
    float grassFreqHz;
    if (s_windSpdSmooth < g_config.swayGrassFreqWindLo) {
        grassFreqHz = g_config.swayGrassFreqMin;
    } else {
        float t = (s_windSpdSmooth - g_config.swayGrassFreqWindLo) /
                  (std::max)(g_config.swayGrassFreqWindHi -
                             g_config.swayGrassFreqWindLo, 0.1f);
        grassFreqHz = g_config.swayGrassFreqMin +
                      (g_config.swayGrassFreqMax - g_config.swayGrassFreqMin) *
                          (std::min)(t, 1.0f);
    }
    runSolver(dt, ampForSolver, s_gustSmooth, p.windTurb, s_dirX, s_dirY,
              (std::max)(g_config.windFrequency, 0.3f), 0.18f, s_phase,
              grassFreqHz, g_config.swayGrassDriveGain,
              g_config.swayTreeFreqShort, g_config.swayTreeFreqTall,
              g_config.swayTreeFreqHeightRef, (int)s_entities.size());
    probeMark(2);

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
    if (ampSafe < 1e-4f) ampSafe = 0.0f;  // 真实风幅 (θ 场输入)
    cb.r3[0] = ampSafe;                   // windAmp (微风+声浪已并入)
    cb.r3[1] = p.windTurb;                // turbAmp
    cb.r3[2] = s_gustSmooth;              // gustAmp
    cb.r3[3] = (float)((int)s_entities.size());
    cb.r4[0] = 0; cb.r4[1] = 0; cb.r4[2] = 1; cb.r4[3] = 1;
    cb.r5[0] = 0; cb.r5[1] = 0; cb.r5[2] = 1; cb.r5[3] = 1;
    if (fOk) {                            // bounds 已在 scissor 段取过
        cb.r4[0] = fB[0]; cb.r4[1] = fB[1];
        cb.r4[2] = fB[2]; cb.r4[3] = fB[3];
    }
    if (gOk) {
        cb.r5[0] = gB[0]; cb.r5[1] = gB[1];
        cb.r5[2] = gB[2]; cb.r5[3] = gB[3];
    }
    // 位移上限 (树×1.5 / 草=树×swayGrassAmpMult — config可配)
    cb.r6[0] = g_config.swayCapTree;
    cb.r6[1] = g_config.swayCapTree * g_config.swayGrassAmpMult;
    cb.r6[2] = grassFreqHz;               // 草摆动频率 (config 档位)
    cb.r6[3] = (float)((int)s_detect.lines.size());
    cb.r7[0] = 0.18f;                     // waveLen: 包络波长(UV)
    // 树基频来自 微风图片独立参数 windFrequency (固定, 不随风力)
    cb.r7[1] = (std::max)(g_config.windFrequency, 0.3f);
    cb.r7[2] = (float)s_lineCountF;       // 森林段线条数 (分槽布局)
    // 草两向波动 (config): 纵弯波长数/波幅除数, 横波波长数/(伸缩率幅在r10)
    cb.r8[0] = g_config.swayGrassBendVLen;
    cb.r8[1] = g_config.swayGrassBendVAmp;
    cb.r8[2] = g_config.swayGrassWaveHLen;
    cb.r8[3] = 0.0f;                      // 保留 (伸缩率幅→r10.y)
    // 草驱动增益 / 树草位移系数 / 茎判定余量
    cb.r9[0] = g_config.swayGrassDriveGain;
    cb.r9[1] = g_config.swayTreeBendAmp;
    cb.r9[2] = g_config.swayGrassBendAmp;
    cb.r9[3] = 0.006f;                    // stemThresh: 茎附近判定余量(UV)
    // 草两向波动 (config): 风幅门控/伸缩率幅/横波·纵弯时间频率倍率
    cb.r10[0] = g_config.swayGrassWaveWindGain;
    cb.r10[1] = g_config.swayGrassStretchAmp;
    cb.r10[2] = g_config.swayGrassWaveHTimeMul;
    cb.r10[3] = g_config.swayGrassBendVTimeMul;
    // #2223: 声场局部风 — y=小范围半径(imageUV), z=事件基础增益倍率
    cb.r11[0] = 0.0f;
    cb.r11[1] = 0.13f;
    cb.r11[2] = 2.5f;
    cb.r11[3] = 0.0f;

    // ── #2223 声场事件 → CBSF (PS b2) ──
    // 每事件瞬时风: 快攻 kSFAttack + 指数衰 kSFTau, TTL 后静默 (参照水波落点冲击)
    CBSF sfCb = {};
    {
        for (int i = 0; i < 8; i++) {
            const SFRing& R = s_sfRing[i];
            if (R.peak <= 0.0f) continue;
            float age = (float)(now - (double)R.birth);
            if (age < 0.0f) age = 0.0f;
            if (age > (float)kSFTtl) continue;
            float env = (age < kSFAttack) ? (age / kSFAttack)
                                          : expf(-(age - kSFAttack) / kSFTau);
            if (sfCb.count >= 8) break;   // 越界防护 (环形容量=CB容量)
            int dst = sfCb.count;
            sfCb.sf[dst][0] = R.u;
            sfCb.sf[dst][1] = R.v;
            sfCb.sf[dst][2] = R.peak * env;
            sfCb.sf[dst][3] = age;
            sfCb.count++;
        }
    }

    // 诊断探针(--debug, 节流1s)
    {
        static double s_lastProbe = -1.0;
        double nowT = platformGetTime();
        if (nowT - s_lastProbe >= 1.0) {
            s_lastProbe = nowT;
            dbgPrint("[摆动#1694] entities=%d lines=%d forest=%d grass=%d "
                     "amp=%.3f gust=%.2f grassF=%.2fHz swayMs=%.2f\n",
                     (int)s_entities.size(), (int)s_detect.lines.size(),
                     (int)forestOn, (int)grassOn, cb.r3[0], cb.r3[2],
                     grassFreqHz, s_swayMs);
        }
    }
    // θ回读探针(--debug, 节流1s): GPU弹簧角位移统计 — 幅度↔风力关联
    //   理论: mean|θ| ≈ 0.45×0.06×windAmp×env̄(≈0.8)×gGain (树gGain=1/草=grassDriveGain)
    {
        static double s_lastTheta = -1.0;
        double nowT2 = platformGetTime();
        if (logDebugEnabled() && s_oscStaging && s_oscBuf &&
            nowT2 - s_lastTheta >= 1.0) {
            s_lastTheta = nowT2;
            g_dx11.context->CopyResource(s_oscStaging, s_oscBuf);
            D3D11_MAPPED_SUBRESOURCE mt;
            if (SUCCEEDED(g_dx11.context->Map(s_oscStaging, 0,
                                              D3D11_MAP_READ, 0, &mt))) {
                int n = (int)s_entities.size();
                if (n > 2048) n = 2048;
                double sumT = 0, maxT = 0; int cntT = 0;
                double sumG = 0, maxG = 0; int cntG = 0;
                const uint8_t* base = (const uint8_t*)mt.pData;
                for (int i = 0; i < n; i++) {
                    float th;
                    memcpy(&th, base + (size_t)i * 16, 4);
                    double a = th < 0 ? -(double)th : (double)th;
                    if (s_entities[i].isForest) {
                        sumT += a; cntT++;
                        if (a > maxT) maxT = a;
                    } else {
                        sumG += a; cntG++;
                        if (a > maxG) maxG = a;
                    }
                }
                g_dx11.context->Unmap(s_oscStaging, 0);
                if (cntT > 0 || cntG > 0) {
                    double wa = (double)ampSafe;
                    double thTree = 0.45 * 0.06 * wa * 0.8;
                    double thGrass = thTree * (double)g_config.swayGrassDriveGain;
                    dbgPrint("[摆动θ] windAmp=%.2f tree mean=%.5f max=%.5f "
                             "(n=%d, 理论ss≈%.5f) grass mean=%.5f max=%.5f "
                             "(n=%d, 理论ss≈%.5f)\n",
                             wa, cntT ? sumT / cntT : 0.0, maxT, cntT,
                             thTree, cntG ? sumG / cntG : 0.0, maxG, cntG,
                             thGrass);
                }
            }
        }
    }
    double swayT0 = platformGetTime();

    // ── 绘制: 全屏quad, 不透明替换写回 (scissor 限 sway 覆盖区) ──
    ID3D11RenderTargetView* rtv = g_dx11.rtv;
    {
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)g_dx11.width;
        vp.Height = (float)g_dx11.height;
        vp.MaxDepth = 1.0f;
        g_dx11.context->RSSetViewports(1, &vp);
        g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
        g_dx11.context->OMSetBlendState(s_bsOpaque, nullptr, 0xffffffff);
        g_dx11.context->OMSetDepthStencilState(s_dss, 0);
        g_dx11.context->RSSetState(s_rsScissor);
        g_dx11.context->RSSetScissorRects(1, &scRect);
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
        // #2223: 声场 cbuffer b2 (与 b0 同批每帧刷新)
        if (s_sfCb) {
            D3D11_MAPPED_SUBRESOURCE msf;
            if (SUCCEEDED(g_dx11.context->Map(s_sfCb, 0, D3D11_MAP_WRITE_DISCARD,
                                              0, &msf))) {
                memcpy(msf.pData, &sfCb, sizeof(sfCb));
                g_dx11.context->Unmap(s_sfCb, 0);
            }
            g_dx11.context->PSSetConstantBuffers(2, 1, &s_sfCb);
        }

        // v12: t0 scene, t1 forestMask, t2 grassMask, t3 entA, t4 lines,
        //      t5 height, t6 entB, t7 grid, t8 idx, t9 oscRd,
        //      t10 entP (#2223 草高/硬度)
        ID3D11ShaderResourceView* srvs[11] = {
            s_sceneSrv,
            forestOn ? fxcurvemask::srv(fxcurvemask::Slot::Forest) : nullptr,
            grassOn ? fxcurvemask::srv(fxcurvemask::Slot::Grass) : nullptr,
            s_unitSRV,          // t3 实体A表
            s_lineSRV,          // t4 线条表
            s_heightSrv,        // t5 高度场
            s_anchorSRV,        // t6 实体B表
            s_entGridSRV,       // t7 粗网格(offset,count)
            s_entIdxSRV,        // t8 CSR实体索引
            s_oscSrv,           // t9 弹簧状态 (树+草共用)
            s_entPSRV,          // t10 草地参数 (草高/硬度) #2223
        };
        g_dx11.context->PSSetShaderResources(0, 11, srvs);
        // 双矩形绘制: 森林/草地各自 scissor 分别 Draw (PS 像素 = 两矩形
        //   并集, 远小于 bounds∪ 单矩形); 重叠区两次绘制输出相同 (确定性幂等);
        //   诊断: FCC_SWAY_NODRAW=1 跳过Draw (保留拷贝/solver)
        {
            static bool noDraw = []() {
                char nb[8] = {};
                return GetEnvironmentVariableA("FCC_SWAY_NODRAW", nb,
                                               sizeof(nb)) && nb[0] == '1';
            }();
            if (!noDraw) {
                bool anyRect = false;
                for (int i = 0; i < 2; i++) {
                    if (!rectOk[i]) continue;
                    g_dx11.context->RSSetScissorRects(1, &slotRect[i]);
                    g_dx11.context->Draw(4, 0);
                    anyRect = true;
                }
                if (!anyRect) {           // 兜底: bounds 全失败 → 全屏绘制
                    D3D11_RECT full = { 0, 0, g_dx11.width, g_dx11.height };
                    g_dx11.context->RSSetScissorRects(1, &full);
                    g_dx11.context->Draw(4, 0);
                }
            }
        }

        ID3D11ShaderResourceView* nullSrv[11] = {};
        g_dx11.context->PSSetShaderResources(0, 11, nullSrv);
    }
    s_swayMs = (float)((platformGetTime() - swayT0) * 1000.0);
    probeFrameEnd();

    // 恢复渲染目标状态 (含 scissor 重置 — 下游 pass 不受裁剪污染)
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width;
    vp.Height = (float)g_dx11.height;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    D3D11_RECT fullSc = { 0, 0, g_dx11.width, g_dx11.height };
    g_dx11.context->RSSetScissorRects(1, &fullSc);
    g_dx11.context->RSSetState(s_rs);
}

void shutdown() {
    probeShutdown();
    releaseShaders();
    destroyScene();
    releaseSolver();        // 树+草共用弹簧积分器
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
    SAFE_RELEASE(s_entPSRV);   // #2223 草地参数表
    SAFE_RELEASE(s_entPBuf);
    SAFE_RELEASE(s_sfCb);      // #2223 声场 cbuffer
    memset(&s_sfRing, 0, sizeof(s_sfRing));
    s_sfRingIdx = 0;
    SAFE_RELEASE(s_heightSrv);
    SAFE_RELEASE(s_heightTex);
    s_heightUploaded = false;
    s_height = HeightField{};
    s_entities.clear();
    s_entities.shrink_to_fit();
    s_lineCapacity = 0;
    s_lineCountF = 0;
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
