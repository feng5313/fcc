// ============================================================================
// dx11_sway.cpp — #1694 树林/草地 随风摆动 v2 (DX11 纯GPU后处理)
//
// v2 核心: 先识别 树干/草叶 线条 (CPU列扫描, mask+图像像素),
// 线条表上传 StructuredBuffer → GPU 按线条弯曲摆动 (根部固定, 非正弦).
// 大范围波浪只调制线条摆角(正弦仅作包络, 不直接位移像素).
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
    float r3[4];   // x=windAmp, y=turbAmp, z=gustAmp, w=线条数
    float r4[4];   // xy=forestBoundsMin, zw=forestBoundsMax
    float r5[4];   // xy=grassBoundsMin, zw=grassBoundsMax
    float r6[4];   // x=forestBend, y=grassBend, z=stemThresh, w=保留
    float r7[4];   // x=waveLen(1/UV), y=waveSpd, zw=保留
};
static_assert(sizeof(CBSway) == 128, "CBSway must be 128 bytes for DX11 cbuffer");

// ============================================================================
// 线条识别 (CPU, 一次性 — mask签名或图片变化时重算)
// ============================================================================
// 线条: x=中心u, y=根v(mask内该列茎的最低点=最大v), z=顶v(最小v), w=半宽u
struct SwayLine { float x, yRoot, yTop, halfW; };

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
// v4 植株单元表: mask 按列带划分 — 每单元一列植株(树/草丛)
// 单元 = (x中心, yRoot, yTop, halfW); 覆盖全部 mask 列 → 整片都有独立摆动
// ============================================================================
std::vector<SwayLine> s_units;   // 复用 SwayLine 布局

static void buildUnitsForSlot(fxcurvemask::Slot slot, bool isForest,
                              std::vector<SwayLine>& out) {
    const uint8_t* maskCpu = fxcurvemask::cpuData(slot);
    int mres = fxcurvemask::resolution(slot);
    if (!maskCpu || mres < 8) return;

    // 列带宽度(UV): 树0.040 草0.032 — 单元=一列植株的横向归属范围
    const float bandW = isForest ? 0.040f : 0.032f;
    const int NC = (int)(1.0f / bandW);            // 单元列数(约25/31)

    for (int ci = 0; ci < NC; ci++) {
        float u0 = ci * bandW, u1 = u0 + bandW;
        // 该列带内 mask 覆盖的 v 范围(逐 mask 列扫描)
        float vLo = 1e9f, vHi = -1e9f;
        int mx0 = (int)(u0 * mres), mx1 = (int)(u1 * mres);
        if (mx1 <= mx0) mx1 = mx0 + 1;
        for (int my = 0; my < mres; my++)
            for (int mx = mx0; mx < mx1 && mx < mres; mx++)
                if (maskCpu[(size_t)my * mres + mx] >= 128) {
                    float v = (my + 0.5f) / (float)mres;
                    if (v < vLo) vLo = v;
                    if (v > vHi) vHi = v;
                }
        if (vHi <= vLo) continue;                  // 该列带无mask
        // 高度过小的窄带跳过(噪声)
        if (vHi - vLo < (isForest ? 0.03f : 0.012f)) continue;
        SwayLine U;
        U.x = (u0 + u1) * 0.5f;
        U.yRoot = vHi;
        U.yTop = vLo;
        U.halfW = bandW * 0.5f;
        out.push_back(U);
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

    // v4: 植株单元表 — 覆盖全部mask的独立摆动单元
    s_units.clear();
    if (forestOn)
        buildUnitsForSlot(fxcurvemask::Slot::Forest, true, s_units);
    if (grassOn)
        buildUnitsForSlot(fxcurvemask::Slot::Grass, false, s_units);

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
    dbgPrint("[摆动#1694] 线条=%d 植株单元=%d (forest=%d grass=%d) %dx%d %lldms\n",
             (int)s_detect.lines.size(), (int)s_units.size(),
             (int)forestOn, (int)grassOn,
             pw, ph, (long long)s_detect.lastMs);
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
ID3D11Buffer* s_unitBuf = nullptr;       // StructuredBuffer<float4> 植株单元表(v4)
ID3D11ShaderResourceView* s_unitSRV = nullptr;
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

    // v4: 植株单元 StructuredBuffer
    if (!s_unitBuf) {
        D3D11_BUFFER_DESC ubd = {};
        ubd.ByteWidth = kMaxLines * 16;
        ubd.Usage = D3D11_USAGE_DEFAULT;
        ubd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ubd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        ubd.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&ubd, nullptr, &s_unitBuf))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC usd = {};
        usd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        usd.Buffer.NumElements = kMaxLines;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_unitBuf, &usd, &s_unitSRV)))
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
        pad[i * 4 + 3] = L.halfW;
    }
    g_dx11.context->UpdateSubresource(s_lineBuf, 0, nullptr, pad.data(), 0, 0);
}

// v4: 植株单元表 → 上传
void uploadUnits() {
    if (!s_unitBuf || !s_detect.valid) return;
    static std::vector<float> upad;
    upad.assign((size_t)kMaxLines * 4, 0.0f);
    int n = (int)s_units.size();
    if (n > kMaxLines) n = kMaxLines;
    for (int i = 0; i < n; i++) {
        const auto& U = s_units[i];
        upad[i * 4 + 0] = U.x;
        upad[i * 4 + 1] = U.yRoot;
        upad[i * 4 + 2] = U.yTop;
        upad[i * 4 + 3] = U.halfW;
    }
    g_dx11.context->UpdateSubresource(s_unitBuf, 0, nullptr, upad.data(), 0, 0);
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
    cb.r3[3] = (float)((int)s_units.size());         // v4: unitCount
    // 弯曲位移幅值 (UV): 满风时顶部最大位移
    // 树1.8%(4K≈70px) 草2.8%(4K≈110px); h²杠杆根部自动归零
    cb.r6[0] = p.forestBend * ampSafe;
    cb.r6[1] = p.grassBend * ampSafe;
    cb.r6[2] = 0.006f;                    // stemThresh: 茎附近判定余量(UV)
    cb.r6[3] = (float)((int)s_detect.lines.size());  // lineCount
    cb.r7[0] = 0.18f;                     // waveLen: 大范围波浪波长(UV)
    cb.r7[1] = 0.28f;                     // waveSpd: 波浪频率(Hz)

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
            dbgPrint("[摆动#1694] units=%d lines=%d forest=%d grass=%d amp=%.3f "
                     "dir=(%.2f,%.2f) fBend=%.4f gBend=%.4f gust=%.2f ph=%.1f\n",
                     (int)s_units.size(), (int)s_detect.lines.size(),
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

        ID3D11ShaderResourceView* srvs[6] = {
            s_sceneSrv,
            forestOn ? fxcurvemask::srv(fxcurvemask::Slot::Forest) : nullptr,
            grassOn ? fxcurvemask::srv(fxcurvemask::Slot::Grass) : nullptr,
            s_unitSRV,          // t3 植株单元表 (v4)
            s_lineSRV,          // t4 线条表
            s_heightSrv,        // t5 高度场
        };
        g_dx11.context->PSSetShaderResources(0, 6, srvs);
        g_dx11.context->Draw(4, 0);

        ID3D11ShaderResourceView* nullSrv[6] = {};
        g_dx11.context->PSSetShaderResources(0, 6, nullSrv);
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
    SAFE_RELEASE(s_heightSrv);
    SAFE_RELEASE(s_heightTex);
    s_heightUploaded = false;
    s_height = HeightField{};
    s_units.clear();
    s_units.shrink_to_fit();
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
