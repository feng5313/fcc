// ============================================================================
// dx11_sky.cpp — 动态天空/体积云 DX11 后处理 pass 实现
//
// 帧结构 (与 ripples 同族的后处理管线):
//   1. scenesnap::srv(): 帧首共享场景快照 (合成 pass 保留非天空像素 + 边缘融合)
//   2. cloud pass (节流 maxHz): 低分辨率 raymarch → cloudRT
//   3. sky pass (每帧): 解析大气+日月+星空+云合成 → mask 内替换写回 RT
// 合成 pass 每帧执行 (廉价), 仅重的云 raymarch 节流 — 无跳帧闪烁问题。
// ============================================================================
#ifdef FCC_USE_DX11

#include "dx11_sky.h"
#include "dx11_context.h"
#include "scene_snapshot.h" // (#2563) 共享场景快照 — 替代私有 s_sceneTex 双缓冲
#include "dx11_worley.h"
#include "adaptive_quality.h"
#include "fx_curve_mask.h"
#include "weather_system.h"
#include "viewer.h"
#include "log.h"
#include "platform_time.h"
#include "shader_manager.h"
#include "gpu_profiler.h"   // (#2316) mark: march/合成段计时细分
#include "softbody_render.h"   // getDeformFieldForPostFX (#2191 布料跟随)
#include "main_dispatch.h"   // fcc::mainThreadPost (后台编译完成主线程换装)
#include "mouse_sampler.h"   // #2663 mousesample (轨迹显示/诊断)
#include "platform_win32.h"  // #2663 g_hwnd (轨迹显示: 客户区→屏幕px)
#include "env.h"             // #2663 weather.cloudTrailDebug 注册
#include <d3dcompiler.h>     // #2663九轮 场回读诊断 PS (调试RPC一次性编译)
// (#2663) 鼠标换算走共享 mouseScreenToDxPx (dx11_context.h, 风主令#12566)

#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include <cmath>
#include <cstring>
#include <cstdlib>
#include <cstdarg>
#include <cstdio>
#include <fstream>   // #2663八轮 场回读 PGM 落盘 (调试 RPC)
#include <vector>
#include <thread>
#include <atomic>
#include <algorithm>
#include <random>
#include <d3dcompiler.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

extern ViewerState g_viewer;

namespace dx11sky {
namespace {

// ── 图片显示矩形 (DX 像素) — 与 fxcurvemask/ripples 同一公式 ──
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

// ── shader 源 (shaderMgr 外部化 + 热重载) ──
const char* kVS() { return shaderMgr::getSource("hlsl/sky/vs_full.hlsl", "sky"); }
const char* kPSClouds() { return shaderMgr::getSource("hlsl/sky/ps_clouds.hlsl", "sky"); }
const char* kPSSky() { return shaderMgr::getSource("hlsl/sky/ps_sky.hlsl", "sky"); }
const char* kPSLight() { return shaderMgr::getSource("hlsl/sky/ps_light.hlsl", "sky"); }   // (#2341) 全屏场景光照
const char* kPSMeanAvg() { return shaderMgr::getSource("hlsl/sky/ps_mean_avg.hlsl", "sky"); }   // (#2316) 零回读GPU归约
const char* kCSBake() { return shaderMgr::getSource("hlsl/sky/cs_bake_cloud_noise.hlsl", "sky"); }
const char* kPSTrail() { return shaderMgr::getSource("hlsl/sky/ps_cloud_trail.hlsl", "sky"); }   // #2663 云轨迹场更新

// ── cbuffer 布局 (与 HLSL 严格一致) ──
struct CBClouds {                 // 192B
    float imageCenter[2], imageDisp[2];          // r0
    float cosSin[2], horizonV, fovV;             // r1
    float aspect, time, cloudBase, cloudThick;   // r2
    float coverage, density, detailAmp, steps;   // r3
    float windX, windZ, lightSteps, noiseScale;  // r4
    float sunDir[3], dayF;                       // r5
    float moonDir[3], moonI;                     // r6
    float sunColor[3], turbidity;                // r7
    float moonColor[3], distFadeKm;              // r8
    float screenSize[2], frameId, farKm;         // r9
    float evolve, flashI, flashX, flashY;        // r10
    float blockX, blockY, domeSize, morphPhase;  // r11 (#2100 dome: 块偏移/尺寸; w=演化相位快照冻结)
    float morphLive, brushOn, brushK, pad12;       // r12 (#2589 detail域实时演化相位:
                                       // #2663 brushK=|滑条| 0-1 (二十二轮:
                                       // march 竖窗厚度与滑条成正比, 3D注入时=1)
                                                  // 不冻结, 逐帧连续; #2663 y=云层
                                                  // 轨迹交互开关: |滑条|>0或排空窗)
};
struct CBSky {   // r0~r20 = 21×float4 = 336B (#9656二轮: +天球旋转/行星; #2191:
                 // +deform; #10323: +live闪电振幅/闪点图片UV — 与 ps_sky.hlsl 严格一致)
    float imageCenter[2], imageDisp[2];          // r0
    float cosSin[2], horizonV, fovV;             // r1
    float aspect, time, exposure, edgeFade;      // r2
    float sunDir[3], sunDiskSize;                // r3
    float moonDir[3], moonI;                     // r4
    float sunColor[3], turbidity;                // r5
    float moonColor[3], moonPhase;               // r6
    float starInt, fogDensity, dayF, cloudOn;    // r7
    float screenSize[2], cloudCoverage, occlBits;      // r8 (#9634/#9641 遮挡位掩码)
    float imgMeanLum, lightInfluence, flash, cloudBlend; // r9 (#9631/#9632/#2100时域混合)
    float rotR0[4];                              // r10 天球旋转矩阵行0 (#9656二轮)
    float rotR1[4];                              // r11
    float rotR2[4];                              // r12
    float planet0[4];                            // r13 xyz=世界方向 w=亮度 (#9656二轮)
    float planet1[4];                            // r14
    float planet2[4];                            // r15
    float planet3[4];                            // r16
    float cloudWind2[2], cloudAltM, pad3;        // r17 (#2100 advection)
    float ageShow, agePrev, pad4, pad5;          // r18 (#2100 快照年龄)
    float deformOn, deformDiv, r19zRes, aqMode;   // r19 (#2191 布料变形场跟随;
                                                  // z=保留(#2335 太阳盘cache撤销);
                                                  // w=#2281 I5 aq档位 0无/1低/2中/3高/4auto)
    float flashCore, flashImgX, flashImgY, hdrOut; // r20 (#10323 live闪核/闪点图片UV;
                                                  // w=#2564 HDR: 1=主RT线性光, ps_sky
                                                  // 跳过tonemap写线性·exposure)
};

ID3D11VertexShader* s_vs = nullptr;
ID3D11PixelShader* s_psClouds = nullptr;
ID3D11PixelShader* s_psSky = nullptr;
ID3D11PixelShader* s_psLight = nullptr;   // (#2341) 全屏场景光照 (sceneLight 迁出 ps_sky)
ID3D11Buffer* s_cbClouds = nullptr;
ID3D11Buffer* s_cbSky = nullptr;
ID3D11SamplerState* s_samp = nullptr;
ID3D11SamplerState* s_sampMask = nullptr;
ID3D11RasterizerState* s_rs = nullptr;
ID3D11DepthStencilState* s_dss = nullptr;
ID3D11BlendState* s_bs = nullptr;
int s_shaderGen = -1;

// #2100 云噪声 3D 纹理 (参考 clayjohn v2 large/small_scale 3D 资产的
// 程序化等价): 启动时 CS 一次性烘焙 128³ Perlin-Worley + worley octaves,
// 全链 mip; R=基础形状 (PW), GBA=侵蚀 fbm octaves — worley 细胞结构
// 产生云团轮廓/花椰菜细节 (ALU perlin 无细胞 = 云团 blob 化的根因)
ID3D11Texture3D* s_noise3D = nullptr;
ID3D11ShaderResourceView* s_noise3DSrv = nullptr;
ID3D11SamplerState* s_samp3D = nullptr;
ID3D11ComputeShader* s_csBake = nullptr;
ID3D11Buffer* s_cbBake = nullptr;

// #2100 云噪声 3D 纹理烘焙 (一次性, 幂等): 128³ RGBA8_UNORM Perlin-Worley。
// 参考 large_scale_noise/small_scale_noise 3D 资产的程序化等价 — CS 单次
// dispatch(32³ 组×4³ 线程) ~几 ms; 8bit 精度 = 参考 tga 资产同级。
// half↔float (RGBA16F CPU 烘焙; 8bit 量化等值线产生棱角隙/闪粉, 实证后升回16F)
static inline unsigned short bakeFToH(float v) {
    unsigned bits;
    memcpy(&bits, &v, 4);
    unsigned sign = (bits >> 16) & 0x8000u;
    int e = (int)((bits >> 23) & 0xffu) - 127 + 15;
    unsigned man = (bits >> 13) & 0x3ffu;
    if (e <= 0) return (unsigned short)sign;
    if (e >= 31) return (unsigned short)(sign | 0x7c00u);
    return (unsigned short)(sign | ((unsigned)e << 10) | man);
}
static inline float bakeHToF(unsigned short h) {
    unsigned sign = (h >> 15) & 1u, exp = (h >> 10) & 0x1fu, man = h & 0x3ffu;
    float v;
    if (exp == 0) v = ldexpf((float)man, -24);
    else if (exp == 31) v = man ? NAN : INFINITY;
    else v = ldexpf((float)(man | 0x400u), (int)exp - 25);
    return sign ? -v : v;
}
static void bakeLog(const char* fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    // 文件仅日志开启时写(%TEMP%\fcc_bake_diag.txt, 同 ripples 诊断模式) —
    // 安装版默认不生成诊断文件; 开启时写系统临时目录, 不写CWD(风主令#11045)。
    if (logDebugEnabled()) {
        char tmpDir[MAX_PATH] = {};
        GetTempPathA(MAX_PATH, tmpDir);
        char logPath[MAX_PATH];
        snprintf(logPath, sizeof(logPath), "%sfcc_bake_diag.txt", tmpDir);
        FILE* f = fopen(logPath, "a");
        if (f) { fprintf(f, "%s\n", buf); fclose(f); }
    }
    dbgPrint("%s", buf);
}
// ── #2100 CPU 烘焙 (与 cs_bake 同源数学): 本机驱动 TEXTURE3D typed UAV
// 全格式 E_INVALIDARG (2D UAV 正常, uav_test.cpp 实证) → GPU CS 烘焙不可
// 行; CPU 生成 128³ RGBA8 (与 clayjohn tga 资产同级) 一次性上传。 ──
static inline float bakeFrac(float x) { return x - floorf(x); }
static inline void bakeHash33(float p0, float p1, float p2, float out[3]) {
    float px = bakeFrac(p0 * 0.1031f), py = bakeFrac(p1 * 0.1030f), pz = bakeFrac(p2 * 0.0973f);
    float d = px * (py + 33.33f) + py * (pz + 33.33f) + pz * (px + 33.33f);
    px += d; py += d; pz += d;
    // frac((p.xxy + p.yxx) * p.zyx) — 与 HLSL hash33 逐分量一致
    out[0] = bakeFrac((px + py) * pz);
    out[1] = bakeFrac((px + px) * py);
    out[2] = bakeFrac((py + px) * px);
}
static inline float bakeWorley(float u, float v, float w, float freq) {
    float pu = u * freq, pv = v * freq, pw = w * freq;
    float iu = floorf(pu), iv = floorf(pv), iw = floorf(pw);
    float fu = pu - iu, fv = pv - iv, fw = pw - iw;
    float minD2 = 8.0f;
    // #2100 参考标定: jit=1.0 深谷 (R 皱褶刻痕来源; jit0.75柔化抹掉R对比=
    // 平白场根因); 周期化 hash(mod freq) = 3D 无缝平铺 (旧非周期: 12.5km缝)
    for (int z = -1; z <= 1; z++)
        for (int y = -1; y <= 1; y++)
            for (int x = -1; x <= 1; x++) {
                float h[3];
                float cu = fmodf(iu + (float)x + freq, freq);
                float cv = fmodf(iv + (float)y + freq, freq);
                float cw = fmodf(iw + (float)z + freq, freq);
                bakeHash33(cu + 7.31f, cv + 7.31f, cw + 7.31f, h);
                float d0 = x + h[0] - fu, d1 = y + h[1] - fv, d2 = z + h[2] - fw;
                float d2s = d0 * d0 + d1 * d1 + d2 * d2;
                if (d2s < minD2) minD2 = d2s;
            }
    if (minD2 > 1.0f) minD2 = 1.0f;
    if (minD2 < 0.0f) minD2 = 0.0f;
    return 1.0f - minD2;
}
// 梯度 perlin (quintic 插值, 8角), 与 cs_bake perlin 同式
static inline float bakePerlin(float u, float v, float w, float freq, float off) {
    float pu = u * freq + off, pv = v * freq + off, pw = w * freq + off;
    float iu = floorf(pu), iv = floorf(pv), iw = floorf(pw);
    float fu = pu - iu, fv = pv - iv, fw = pw - iw;
    float ux = fu * fu * fu * (fu * (fu * 6.0f - 15.0f) + 10.0f);
    float uy = fv * fv * fv * (fv * (fv * 6.0f - 15.0f) + 10.0f);
    float uz = fw * fw * fw * (fw * (fw * 6.0f - 15.0f) + 10.0f);
    float n = 0.0f;
    for (int c = 0; c < 8; c++) {
        float ox = (float)(c & 1), oy = (float)((c >> 1) & 1), oz = (float)((c >> 2) & 1);
        float g[3];
        // 周期化 (同 worley): 3D 无缝平铺
        float cu = fmodf(iu + ox + freq, freq);
        float cv = fmodf(iv + oy + freq, freq);
        float cw = fmodf(iw + oz + freq, freq);
        bakeHash33(cu + 7.31f, cv + 7.31f, cw + 7.31f, g);
        // normalize(g*2-1) — 标定用单位球随机方向 (CPU 稳定, 与 GPU 归一化同义)
        float gx = g[0] * 2.0f - 1.0f, gy = g[1] * 2.0f - 1.0f, gz = g[2] * 2.0f - 1.0f;
        float len = sqrtf(gx * gx + gy * gy + gz * gz);
        if (len < 1e-5f) len = 1e-5f;
        gx /= len; gy /= len; gz /= len;
        float d = gx * (fu - ox) + gy * (fv - oy) + gz * (fw - oz);
        float wx = (c & 1) ? ux : 1.0f - ux;
        float wy = ((c >> 1) & 1) ? uy : 1.0f - uy;
        float wz = ((c >> 2) & 1) ? uz : 1.0f - uz;
        n += d * wx * wy * wz;
    }
    float r = n * 0.7071f + 0.5f;
    if (r < 0.0f) r = 0.0f;
    if (r > 1.0f) r = 1.0f;
    return r;
}
struct BakeStats {
    std::atomic<int> next{ 0 };
    unsigned short* data;
};
static void bakeWorker(BakeStats* s, int N) {
    for (;;) {
        int z = s->next.fetch_add(1);
        if (z >= N) return;
        float w = ((float)z + 0.5f) / (float)N;
        unsigned short* row = s->data + (size_t)z * N * N * 4;
        for (int y = 0; y < N; y++) {
            float v = ((float)y + 0.5f) / (float)N;
            unsigned short* px = row + (size_t)y * N * 4;
            for (int x = 0; x < N; x++) {
                float u = ((float)x + 0.5f) / (float)N;
                // #2100 频率标定 (参考tga气泡计数实测: G≈13px/B≈9px/A≈6.5px
                // = freq 10/14/20, 比 1:1.4:2): 取 12/17/24 (直方图验证 μ0.723
                // vs 参考 0.708); 旧 4/8/16 细胞大 2.5 倍 = 云团粗大光秃根因
                float pf = bakePerlin(u, v, w, 4.0f, 0.0f) * 0.625f
                         + bakePerlin(u, v, w, 8.0f, 17.3f) * 0.25f
                         + bakePerlin(u, v, w, 16.0f, 31.7f) * 0.125f;
                float wv = bakeWorley(u, v, w, 12.0f) * 0.625f
                         + bakeWorley(u, v, w, 17.0f) * 0.25f
                         + bakeWorley(u, v, w, 24.0f) * 0.125f;
                // Perlin-Worley (Horizon 式): R = remap(pf,0,1,wv,1) = wv+pf·(1-wv)
                // — worley 高地板(μ0.71)托底, perlin 在其上调制 → μ≈0.855, min≈0.4
                // 永不穿零 = 软边大团块 (参考 perlworlnoise 实测 μ0.854/min0.39)。
                // 旧式 remap(pf,1-wv,1) 被蚀穿成 [0,1] 全幅奶酪 μ0.634 → 覆盖阈值
                // 1-wc 下只剩稀疏峰值小胞 = 扁平薄层根因
                float pwv = wv + pf * (1.0f - wv);
                if (pwv < 0.0f) pwv = 0.0f;
                if (pwv > 1.0f) pwv = 1.0f;
                // RGBA16F: 8bit 量化等值线 = 棱角隙/边缘闪粉 (实证), 16F 消除
                px[0] = bakeFToH(pwv);
                px[1] = bakeFToH(bakeWorley(u, v, w, 12.0f));
                px[2] = bakeFToH(bakeWorley(u, v, w, 17.0f));
                px[3] = bakeFToH(bakeWorley(u, v, w, 24.0f));
                px += 4;
            }
        }
    }
}
// 主线程上传段前置声明(#2217: 设备Create*归主线程; 定义在bakeCloudNoise后)
void bakeCloudNoiseUpload(
    std::vector<std::vector<unsigned short>>&& mips);
void bakeCloudNoise() {
    static bool s_bakeDone = false;         // 失败也只试一次 (防每帧重试刷屏)
    if (s_bakeDone || s_noise3DSrv || !g_dx11.device || !g_dx11.context) return;
    s_bakeDone = true;
    bakeLog("[sky] bake 开始");
    const UINT N = 128;
    // ── CPU 生成噪声 (多线程, 与 cs_bake 同源数学) ──
    std::vector<unsigned short> vox((size_t)N * N * N * 4);
    {
        BakeStats st;
        st.data = vox.data();
        int nth = (int)std::thread::hardware_concurrency();
        if (nth < 1) nth = 1;
        if (nth > 16) nth = 16;
        std::vector<std::thread> ths;
        for (int i = 0; i < nth; i++) ths.emplace_back(bakeWorker, &st, (int)N);
        for (auto& t : ths) t.join();
    }
    // ── mip 链 (层纹根修): march 步距 44~264m(dtCap=0.12·thick) vs 纹理
    // texel 97.7m(基础)/26m(detail) 欠采样 → 步进×纹理周期结构(worley 格线
    // 1042m + detail 高频)拍频 = 层纹 (#风主 S4 对照实验实锤: dtCap 固定
    // 88m 有改善)。预滤波 mip 链 + 按步距 LOD 采样 = 任意步距等效过采样
    // (覆盖/步距不变→云厚度感不变, 性能零变化)。CPU box 2×2×2 下采样。
    static const int kMips = 8;   // 128,64,32,16,8,4,2,1
    std::vector<std::vector<unsigned short>> mips(kMips);
    mips[0] = std::move(vox);
    for (int m = 1; m < kMips; m++) {
        const int ns = N >> m, nb = N >> (m - 1);
        mips[m].resize((size_t)ns * ns * ns * 4);
        const unsigned short* src = mips[m - 1].data();
        unsigned short* dst = mips[m].data();
        const size_t xy = (size_t)nb * 4;        // y+1 行
        const size_t zp = (size_t)nb * nb * 4;   // z+1 切片
        for (int z = 0; z < ns; z++)
            for (int y = 0; y < ns; y++)
                for (int x = 0; x < ns; x++) {
                    const unsigned short* p = src
                        + ((size_t)(z * 2) * nb * nb + (size_t)(y * 2) * nb
                           + (size_t)(x * 2)) * 4;
                    for (int c = 0; c < 4; c++) {
                        float v = bakeHToF(p[c]) + bakeHToF(p[c + 4])
                                + bakeHToF(p[c + xy]) + bakeHToF(p[c + 4 + xy])
                                + bakeHToF(p[c + zp]) + bakeHToF(p[c + 4 + zp])
                                + bakeHToF(p[c + xy + zp])
                                + bakeHToF(p[c + 4 + xy + zp]);
                        *dst++ = bakeFToH(v * 0.125f);
                    }
                }
    }
    // ── 读回验证 (一次性): 统计各通道 min/max/mean — 平场/空纹理直接暴露
    //    (#2100 0.108 平场事故的根因定位器) ──
    {
        double sum[4] = { 0, 0, 0, 0 };
        float mn[4] = { 1e9f, 1e9f, 1e9f, 1e9f }, mx[4] = { -1e9f, -1e9f, -1e9f, -1e9f };
        int cnt = 0;
        for (int z = 0; z < (int)N; z += 17)
            for (int y = 0; y < (int)N; y += 13)
                for (int x = 0; x < (int)N; x += 11) {
                    const unsigned short* hp = mips[0].data()
                        + ((size_t)z * N + y) * N * 4 + (size_t)x * 4;
                    for (int c = 0; c < 4; c++) {
                        float v = bakeHToF(hp[c]);
                        sum[c] += v;
                        if (v < mn[c]) mn[c] = v;
                        if (v > mx[c]) mx[c] = v;
                    }
                    cnt++;
                }
        if (cnt > 0)
            bakeLog("[sky] bake 验证 n=%d R[%.3f,%.3f]μ%.3f G[%.3f,%.3f]μ%.3f "
                    "B[%.3f,%.3f]μ%.3f A[%.3f,%.3f]μ%.3f",
                    cnt,
                    mn[0], mx[0], sum[0] / cnt,
                    mn[1], mx[1], sum[1] / cnt,
                    mn[2], mx[2], sum[2] / cnt,
                    mn[3], mx[3], sum[3] / cnt);
    }
    // ── 上传投递主线程 (#2217/#2228铁律: 设备Create*与主线程Present并发
    //    在NVIDIA驱动有崩溃路径 — 本函数在后台warmUp/kickBake线程执行,
    //    CreateTexture3D/SRV/Sampler移主线程; 数据经shared_ptr move,
    //    主循环mainThreadPump泵到即上传, frame()消费s_noise3DSrv语义
    //    不变(上传前null早退=渐进出现)) ──
    auto mipsPtr =
        std::make_shared<std::vector<std::vector<unsigned short>>>(
            std::move(mips));
    fcc::mainThreadPost([mipsPtr] {
        bakeCloudNoiseUpload(std::move(*mipsPtr));
    });
}

// 主线程: 烘焙数据→GPU纹理 (bakeCloudNoise后台数据段投递; #2217设备
// Create*归主线程)。mips 所有权消费(一次性)。
void bakeCloudNoiseUpload(
    std::vector<std::vector<unsigned short>>&& mips) {
    const UINT N = 128;
    const int kMips = (int)mips.size();   // 8: 128,64,...,1
    if (kMips < 1 || !g_dx11.device) return;
    // ── 纹理创建 (初始数据上传; TEXTURE3D UAV 本机不可用 → 无需 UAV) ──
    D3D11_TEXTURE3D_DESC td = {};
    td.Width = N; td.Height = N; td.Depth = N;
    td.MipLevels = kMips;                 // 全链 (march 按步距 LOD 抗混叠)
    // #2100 根因: 本机驱动 TEXTURE3D typed UAV 全格式 E_INVALIDARG
    // (uav_test.cpp 实证: RGBA8/RGBA16F/R32* 均 0x80070057, 2D UAV 正常)
    // → GPU CS 烘焙从未写入, t7 一直采样空纹理 → 云密度均匀 = 无云
    // CPU 烘焙后无 UAV 需求 → 直接 16F (8bit 量化等值线 = 棱角隙/闪粉)
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init[8] = {};
    for (int m = 0; m < kMips && m < 8; m++) {
        const UINT ns = (UINT)N >> m;
        init[m].pSysMem = mips[m].data();
        init[m].SysMemPitch = ns * 8;
        init[m].SysMemSlicePitch = ns * ns * 8;
    }
    HRESULT hrt = g_dx11.device->CreateTexture3D(&td, init, &s_noise3D);
    if (FAILED(hrt) || !s_noise3D) {
        bakeLog("[sky] 噪声 3D 纹理创建失败 hr=0x%08lx", (unsigned long)hrt);
        return;
    }
    bakeLog("[sky] bake CPU烘焙完成并上传 (RGBA16F 128^3 + %d级mip链)", kMips);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
    sd.Texture3D.MostDetailedMip = 0;
    sd.Texture3D.MipLevels = kMips;
    g_dx11.device->CreateShaderResourceView(s_noise3D, &sd, &s_noise3DSrv);
    D3D11_SAMPLER_DESC spd = {};
    spd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    spd.AddressU = spd.AddressV = spd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    spd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    spd.MinLOD = 0;
    spd.MaxLOD = D3D11_FLOAT32_MAX;
    g_dx11.device->CreateSamplerState(&spd, &s_samp3D);
    bakeLog("[sky] 云噪声 3D 纹理烘焙完成 srv=%d", s_noise3DSrv ? 1 : 0);
    g_viewer.needsUpdate = true;   // 上传完成唤醒渲染帧(数据段唤醒时SRV未必就绪)
}

// (#2563) 场景快照私有双缓冲已删 — 共享 scenesnap 服务承载
// (帧首 srv()=原样基底供 ps_light/均值统计; 光照 pass 写主 RT 后
//  dirty(图片bbox) 增量同步, ps_sky 的 t0 复用同一快照零拷贝)。

// ── #2100 体积云 dome: 768² 八面体半球全景 ×3 快照轮换 ──
// (参考 cloud_sky.gd 分块更新 + 3A amortized-update 时域混合):
//   write: 本周期分块 march 写入 (合成不可见)
//   show : 最新完整快照;  prev: 上一个完整快照 (crossfade 源)
// 周期内冻结 time/太阳/风状态 → 64 块内容像素级一致 = 分块边界零台阶
// (旧版逐帧漂移的 sunDir/time 使相邻块差 ~1s → "移动撕裂"根因);
// 合成端 lerp(prev, show, α) α=周期进度 → 云演化平滑无跳变
struct DomeRT {
    ID3D11Texture2D* tex;
    ID3D11RenderTargetView* rtv;
    ID3D11ShaderResourceView* srv;
};
static DomeRT s_dome[3] = {{nullptr, nullptr, nullptr}};
static int s_domeWrite = 0, s_domeShow = -1, s_domePrev = -1;
static bool s_domeReady = false;      // 首个完整快照完成前不合成
static int s_cloudW = 0, s_cloudH = 0;

// 周期冻结快照状态 (march CB 的全部时变量)
struct DomeSnap {
    double t;                              // st.timeSec
    double morph;                          // #2100 演化相位 (CPU积分, 快照冻结)
    float sunDir[3], moonDir[3], dayF, moonI;
    float sunColor[3], moonColor[3], flash, flashX, flashY;
    float turbidity, horizonV;
};
static DomeSnap s_snap = {};
// #2100 演化相位 CPU 积分: 滑条变更只改速率不改相位 (旧 time·0.05·evolve
// 直接乘 = uptime 小时级相位×Δevolve 瞬移 = 演化跳变根因; 参考 cloud_sky.gd
// 位置积分同构)
static double s_morphPhase = 0.0;
static double s_morphLastT = -1.0;
static double s_swapT = -1.0, s_cycleDur = 0.53;
static double s_showT = -1.0, s_prevT = -1.0;   // 快照capture时刻 (#2100 advection)
static double s_cycleStartT = -1.0;   // #2589 稳态周期开始时刻 (时间驱动块进度)

// ── 真实星空: 亮星星表 StructuredBuffer t6 + 桶索引 t10 (#风主十一轮) ──
// 全量 Yale BSC 9069 颗 — 9110 循环/像素不可行, equirect 512x256 桶 CSR
// 索引 (均 0.07 星/桶, shader 3x3 邻桶查找 ≈0.62 星/像素)
// 布局 stride=32B: [0]=float4 dir_eq(xyz赤道系单位向量, w=星等),
//                  [1]=float4 rgb(显示空间光谱色卡), w=保留
// starCell[j]=uint2(start, count) — 桶内星连续存放 (桶序)
static ID3D11Buffer* s_starBuf = nullptr;
static ID3D11ShaderResourceView* s_starSrv = nullptr;
static ID3D11Buffer* s_starCellBuf = nullptr;
static ID3D11ShaderResourceView* s_starCellSrv = nullptr;
// #2100 桶加密 256x128→512x256 (均0.07星/桶): 每像素 3x3 邻桶候选
// 2.5→0.62 星 (-75% 循环+SB加载; 与微星桶加密 24dc2991 同法)。
// 安全余量: 桶 0.703°(equirect az/el), 星晕 rMax=2.1σ≤1.64px, 窗高
// ≥200px 时 rMax≤0.51° < 0.703° (小窗更小 pxPerRad 是最坏情形);
// 高仰角 az 桶真角缩 cos(el), el≤62° (地平线在画面内的几何上限) 时
// 桶真角≥0.33° 仍 >4x 余量
static const int kStarGX = 512, kStarGY = 256;

struct StarDef { float raH, dec, mag, r, g, b; };   // 真实星表 (Yale BSC)
// #风主十一轮: 全量 9069 颗 (数据源 open-sky/stars.js, Yale BSC;
// 旧版仅 902 颗裁剪=星海稀疏根源); 生成: temp/gen_star_full.py
static const StarDef kStars[] = {
#include "sky_star_table.inc"
};

// ── #2100 全天微星星表: 白噪声球面均匀 (格子纹根治) ──
// 格子hash各变体 (jitter/cellular/warp) 的"每格一星"拓扑 = 格子纹根源;
// 柏林噪声双交集密度受分布集中限制。白噪声点场 = 位置完全去相关,
// 数学上无格子结构。启动时 CPU 生成 32768 颗 (mt19937), equirect
// 256x128 桶 CSR 索引 (星表按桶序排列, 无独立 idx buffer)。
// 布局: microBuf[i*2]=float4(dir_eq.xyz, rank亮度0..1),
//       microBuf[i*2+1]=float4(tint色温, tw闪烁相位, 0, 0)
// microCell[j]=uint2(start, count) — 桶内星连续存放
static ID3D11Buffer* s_microBuf = nullptr;
static ID3D11ShaderResourceView* s_microSrv = nullptr;
static ID3D11Buffer* s_microCellBuf = nullptr;
static ID3D11ShaderResourceView* s_microCellSrv = nullptr;
static const int kMicroN = 1310720;  // #风主十二轮: 密度x10 (128K→1.31M)
// #9656 桶 2048x1024 (均0.625星/桶): 每像素 3x3 邻桶候选 22.5→5.6 星
// (GPU Prof: sky 为渲染最大头, 微星桶查找是深夜主要剩余成本);
// 3x3 覆盖 ±0.176° >> 星点半径 0.5px(≈0.009°@4K) 跨界安全不变
static const int kMicroGX = 2048, kMicroGY = 1024;

static void ensureMicroBuf() {
    if (s_microSrv || !g_dx11.device) return;
    struct MS { float d[3]; float rank, tint, tw; int cell; };
    std::vector<MS> stars(kMicroN);
    {
        std::mt19937 rng(20261007u);
        std::uniform_real_distribution<float> U(0.f, 1.f);
        for (auto& s : stars) {
            float z = 2.f * U(rng) - 1.f;
            float a = 2.f * 3.14159265f * U(rng);
            float r = sqrtf(std::max(0.f, 1.f - z * z));
            s.d[0] = r * cosf(a); s.d[1] = z; s.d[2] = r * sinf(a);
            s.rank = U(rng);
            s.tint = U(rng);
            s.tw = U(rng);
            float az = atan2f(s.d[0], s.d[2]);
            float el = asinf(std::max(-1.f, std::min(1.f, s.d[1])));
            int cx = (int)((az / 6.2831853f + 0.5f) * kMicroGX) & (kMicroGX - 1);
            int cy = (int)((el / 3.14159265f + 0.5f) * kMicroGY);
            cy = std::max(0, std::min(kMicroGY - 1, cy));
            s.cell = cy * kMicroGX + cx;
        }
        std::sort(stars.begin(), stars.end(),
                  [](const MS& a, const MS& b) { return a.cell < b.cell; });
    }
    std::vector<float> data;
    data.reserve((size_t)kMicroN * 8);
    std::vector<uint32_t> cellData(kMicroGX * kMicroGY + 1, 0);
    for (auto& s : stars) {
        data.push_back(s.d[0]); data.push_back(s.d[1]);
        data.push_back(s.d[2]); data.push_back(s.rank);
        data.push_back(s.tint); data.push_back(s.tw);
        data.push_back(0.f);    data.push_back(0.f);
        cellData[s.cell + 1]++;
    }
    for (int i = 0; i < kMicroGX * kMicroGY; i++)
        cellData[i + 1] += cellData[i];      // 前缀和 → start
    // uint2 buffer: (start, count)
    std::vector<uint32_t> cell2(cellData.size() * 2);
    for (size_t i = 0; i < kMicroGX * kMicroGY; i++) {
        cell2[i * 2] = cellData[i];
        cell2[i * 2 + 1] = cellData[i + 1] - cellData[i];
    }
    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    bd.ByteWidth = (UINT)(data.size() * sizeof(float));
    D3D11_SUBRESOURCE_DATA srd = { data.data(), 0, 0 };
    if (FAILED(g_dx11.device->CreateBuffer(&bd, &srd, &s_microBuf))) return;
    sv.Buffer.NumElements = (UINT)(data.size() / 4);
    g_dx11.device->CreateShaderResourceView(s_microBuf, &sv, &s_microSrv);
    bd.ByteWidth = (UINT)(cell2.size() * sizeof(uint32_t));
    srd = { cell2.data(), 0, 0 };
    if (FAILED(g_dx11.device->CreateBuffer(&bd, &srd, &s_microCellBuf))) return;
    sv.Format = DXGI_FORMAT_R32G32_UINT;
    sv.Buffer.NumElements = (UINT)(cell2.size() / 2);
    g_dx11.device->CreateShaderResourceView(s_microCellBuf, &sv, &s_microCellSrv);
}

// 行星定义: 黄道经度初值/公转周期(游戏天, 夸张可感知)/亮度/色温idx
// /轨道倾角β幅度(rad)/升交点(rad) — #2100六轮 (#风主: 4行星过于集中):
// 旧 4 颗全贴黄道面 (β=0) 沿一条弧排队 (启动实测 px=(813,99)(622,67)
// (427,46)(154,38) 一条斜线); 各自独立轨道倾角使运动轨迹散开成
// 黄道带 ±inc 的 4 条弧, 运行中行星散布不同高度不再排队。
// 周期保持 8/20/60/120 不变 (#风主紧急指正: 只报了方向和集中, 周期/
// 大小/亮度节奏是已认可的既有观感, 不得擅改 — 曾改互质 7.3/19.7 使
// 金星快速出画, 常驻画面变成暗小行星 = 观感"大小亮度被改")
struct PlanetDef { float lon0, periodDays, amp, betaInc, betaNode; int colorIdx; };
static const PlanetDef kPlanets[] = {
    { 52.0f,   8.0f,  3.2f,  0.0f,          0.0f,  2},  // 金星 (贴黄道, 晨星)
    { 68.0f,  20.0f,  1.1f, -5.0f * 3.14159265f / 180.0f,
                                  -1.0f,  3},                 // 火星 (弧下 ~5°)
    { 84.0f,  60.0f,  2.2f, -9.0f * 3.14159265f / 180.0f,
                                  -1.0f,  1},                 // 木星 (弧下 ~9°)
    {106.0f, 120.0f,  1.0f, -13.0f * 3.14159265f / 180.0f,
                                  -1.0f,  2},                 // 土星 (弧下 ~13°)
};

// 行星黄道锚定 T_p (#风主十四轮 "4大近地恒星没有正确显示运行轨迹"):
// 黄道在锚定系位于猎户北 ~20° = 画面上方外 (几何复算全黄经 0/180 入画)。
// T_p 把黄道 λ=78° 点转到画面 (yaw0°, pitch10°), 黄道 44°-114° 弧入画,
// 行星沿弧移动 = 可感知运行轨迹 (推导 temp/planet_anchor.py)
static const float kPlanetAlign[3][3] = {
    { 0.991153f, -0.109164f,  0.075492f },
    { 0.075492f,  0.931497f,  0.355828f },
    { -0.109164f, -0.346981f, 0.931497f },
};

// 星表/行星风格化锚定变换 (#2100 风主: "预定义星座完全不显示"):
// 画面天空区仅覆盖南天低空仰角带 (mask 底边0.27×fovV62°≈16.7°), 真实
// 星座过中天仰角 35°~55° 全在画面外 (几何复算 tod=23.5 全部45颗0可见,
// 实测连通域仅1簇=微星)。刚体旋转 T_eq 把猎户冬季群 (RA5.6h/dec0°)
// 锚到画面中央 (yaw0°/pitch8°): 星座形状不变, 随天球转动; 银河 mwN 数值
// 解锚定不动。T_eq = M0⁻¹·Tw·M0 共轭到赤道系 (推导 temp/star_anchor.py)
static const float kStarAlign[3][3] = {
    { 0.993717f, -0.104444f, 0.040219f },
    { 0.050916f,  0.741887f, 0.668589f },
    { -0.099668f, -0.662341f, 0.742544f },
};

static void ensureStarBuf() {
    if (s_starSrv || !g_dx11.device) return;
    const int n = sizeof(kStars) / sizeof(kStars[0]);
    struct SS { float d[3]; float mag, r, g, b; int cell; };
    std::vector<SS> stars(n);
    for (int i = 0; i < n; i++) {
        const StarDef& s = kStars[i];
        float ra = s.raH * 3.14159265f / 12.0f;
        float dec = s.dec * 3.14159265f / 180.0f;
        float cd = cosf(dec);
        // 赤道系: x=cos(dec)cos(ra), y=cos(dec)sin(ra), z=sin(dec)
        float ex = cd * cosf(ra), ey = cd * sinf(ra), ez = sinf(dec);
        // 风格化锚定: T_eq 把猎户群送入画面可见带
        stars[i].d[0] = kStarAlign[0][0] * ex + kStarAlign[0][1] * ey + kStarAlign[0][2] * ez;
        stars[i].d[1] = kStarAlign[1][0] * ex + kStarAlign[1][1] * ey + kStarAlign[1][2] * ez;
        stars[i].d[2] = kStarAlign[2][0] * ex + kStarAlign[2][1] * ey + kStarAlign[2][2] * ez;
        stars[i].mag = s.mag;
        stars[i].r = s.r; stars[i].g = s.g; stars[i].b = s.b;
        float az = atan2f(stars[i].d[0], stars[i].d[2]);
        float el = asinf(std::max(-1.f, std::min(1.f, stars[i].d[1])));
        int cx = (int)((az / 6.2831853f + 0.5f) * kStarGX) & (kStarGX - 1);
        int cy = (int)((el / 3.14159265f + 0.5f) * kStarGY);
        cy = std::max(0, std::min(kStarGY - 1, cy));
        stars[i].cell = cy * kStarGX + cx;
    }
    std::sort(stars.begin(), stars.end(),
              [](const SS& a, const SS& b) { return a.cell < b.cell; });
    std::vector<float> data;
    data.reserve((size_t)n * 8);
    std::vector<uint32_t> cellData(kStarGX * kStarGY + 1, 0);
    for (auto& s : stars) {
        data.push_back(s.d[0]); data.push_back(s.d[1]);
        data.push_back(s.d[2]); data.push_back(s.mag);
        data.push_back(s.r);    data.push_back(s.g);
        data.push_back(s.b);    data.push_back(0.0f);
        cellData[s.cell + 1]++;
    }
    for (int i = 0; i < kStarGX * kStarGY; i++)
        cellData[i + 1] += cellData[i];   // 前缀和 → start
    std::vector<uint32_t> cell2(cellData.size() * 2);
    for (int i = 0; i < kStarGX * kStarGY; i++) {
        cell2[i * 2] = cellData[i];
        cell2[i * 2 + 1] = cellData[i + 1] - cellData[i];
    }
    // uint2 桶索引 (start, count) — t10
    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;      // stride 与 shader 声明一致
    sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    bd.ByteWidth = (UINT)(cell2.size() * sizeof(uint32_t));
    D3D11_SUBRESOURCE_DATA srd = { cell2.data(), 0, 0 };
    if (FAILED(g_dx11.device->CreateBuffer(&bd, &srd, &s_starCellBuf))) return;
    sv.Format = DXGI_FORMAT_R32G32_UINT;
    sv.Buffer.NumElements = (UINT)(cell2.size() / 2);
    g_dx11.device->CreateShaderResourceView(s_starCellBuf, &sv, &s_starCellSrv);
    // 星表本体 (桶序) — t6
    bd.ByteWidth = (UINT)(data.size() * sizeof(float));
    srd = { data.data(), 0, 0 };
    if (FAILED(g_dx11.device->CreateBuffer(&bd, &srd, &s_starBuf))) return;
    sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    sv.Buffer.NumElements = (UINT)(data.size() / 4);
    g_dx11.device->CreateShaderResourceView(s_starBuf, &sv, &s_starSrv);
}

bool ensureShaders() {
    // #10138 热重载查询化: 主线程不做 D3DCompile(ps_clouds 冷编译实测
    // 可达5s=UI卡死根因; 报错时每帧重试失败编译更糟)。有可用shader→直接
    // 渲染(后台重建期间旧版继续出图); 无→派发后台首编, 完成前跳过天空pass。
    if (s_vs && s_psClouds && s_psSky) return true;
    kickBgCompile();
    return false;
}

// ── (#2727帧率) dome 空块剔除 ──
// 每轮快照完成时 GenerateMips(show) → staging 拷 mip7 (9×9) → 下帧
// 非阻塞 Map 解析每块 max alpha (mip 链块边界渗混 = 误"非空"方向,
// 保守安全); 连续空块跳过 march (该方向无云, 输出本就全透明 = 数学
// 等价); 每 4 代强制重扫一轮 (云 advection 漂入空块的检出滞后 ≤1.8s,
// 边缘块因渗混提前非空)。w3 实测注入云带局部 → 空块占多数 → march
// 吞吐 (64 块/0.45s 恒定) 的实际块数随统计收敛。
static bool s_blkEmpty[64];            // true=该 dome 块无云 (跳过 march)
static int s_blkScanGen = -1;          // 上次全块重扫的快照代
static ID3D11Texture2D* s_blkStage = nullptr;   // 9×9 R32F staging
static int s_blkStageGen = -1;         // staging 内容对应快照代 (有效)
static int s_blkCopiedGen = -1;        // 已发起拷贝的代 (防重复)
static int s_blkEmptyCnt[64];          // 滞回: 连续 2 代空才置 empty (防
                                       // 阈值边缘统计抖动 → 块闪现/缺失)
static ID3D11Texture2D* s_blkMaxTex = nullptr;  // 9×9 R32F max 归约结果
static ID3D11RenderTargetView* s_blkMaxRtv = nullptr;
static ID3D11PixelShader* s_psBlkMax = nullptr;

// (#2727帧率) 块 max 归约 PS: dome mip3 (144², average) → 9×9 R32F,
// 每输出 texel = 对应块 18×18 texel 的 alpha max — GenerateMips 是
// average 滤波, 直接取 mip7 会把细云带稀释 128² 倍误判空块 (方块
// 缺失+闪烁事故), 必须显式 max 归约
static const char* kPSBlkMax() {
    return "Texture2D srcT : register(t0); SamplerState samp : register(s0);\n"
           "struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
           "float main(PS_IN i) : SV_Target {\n"
           "    int2 base = int2(i.pos.xy) * 18;\n"
           "    float m = 0.0;\n"
           "    [loop] for (int y = 0; y < 18; y++)\n"
           "        [loop] for (int x = 0; x < 18; x++)\n"
           "            m = max(m, srcT.Load(int3(base.x + x, base.y + y, 3)).a);\n"
           "    return m; }";
}

void destroyCloudRT() {
    for (int i = 0; i < 3; i++) {
        SAFE_RELEASE(s_dome[i].srv);
        SAFE_RELEASE(s_dome[i].rtv);
        SAFE_RELEASE(s_dome[i].tex);
    }
    s_cloudW = s_cloudH = 0;
    s_domeWrite = 0; s_domeShow = -1; s_domePrev = -1; s_domeReady = false;
    // (#2727帧率) 空块统计复位
    memset(s_blkEmpty, 0, sizeof(s_blkEmpty));
    s_blkScanGen = -1;
}

// 非阻塞解析 staging (轮换处发起拷贝, 相隔 0.45s — GPU 必已完成;
// DO_NOT_WAIT 保险, 未就绪沿用旧统计)。max alpha 阈值 0.004 (极淡云
// 也能检出); 滞回: 连续 2 代空才置 empty, 任一代非空立即恢复 (防阈值
// 边缘统计抖动 → 块闪现/缺失)
static void blkStatParse() {
    if (!s_blkStage || s_blkStageGen == s_blkCopiedGen) return;
    D3D11_MAPPED_SUBRESOURCE mr = {};
    if (FAILED(g_dx11.context->Map(s_blkStage, 0, D3D11_MAP_READ,
                                   D3D11_MAP_FLAG_DO_NOT_WAIT, &mr)))
        return;
    const float* px = (const float*)mr.pData;   // 9×9 R32F (max alpha)
    for (int blk = 0; blk < 64; blk++) {
        const float* t = (const float*)((const char*)px +
                          (blk / 8) * mr.RowPitch) + (blk % 8);
        if (*t < 0.004f) {
            if (s_blkEmptyCnt[blk] < 2) s_blkEmptyCnt[blk]++;
            s_blkEmpty[blk] = s_blkEmptyCnt[blk] >= 2;
        } else {
            s_blkEmptyCnt[blk] = 0;
            s_blkEmpty[blk] = false;
        }
    }
    g_dx11.context->Unmap(s_blkStage, 0);
    s_blkStageGen = s_blkCopiedGen;
    s_blkScanGen = s_blkCopiedGen;   // 统计更新 = 该代已扫描
}

bool ensureCloudRT(int w, int h, int scalePct) {
    // #2100 dome 架构 (参考 cloud_sky.gd): 固定八面体半球全景纹理 ×3,
    // 不随窗口/scalePct 变化 (屏幕合成只读 = 零 march)
    // #2100 768→1152: 掠射带 (风主线框可见天区=仰角3~17°) 占半球立体角
    // 仅 ~4.4%, 768² 下可见带 ~130 纹理行 → 每texel≈15屏幕px = 云形块状
    // 量化 (实测 cloud_v9); 1152² → ×2.25 texel, march 预算仍摊在分块
    // 快照内 (8块/帧)
    (void)w; (void)h; (void)scalePct;
    // (#2281 I7) 低档 dome 降分辨率; (#2316 风主令1) 中档同步降 + 低档再降:
    //   High 1152 (画质不动) / Mid 768 (march 像素+显存 ×0.44, 原与 High
    //   同 1152 = 中档云精细度/成本与高档无差异的根因) / Low 512 (×0.44)。
    //   dome texel 角分辨率直接决定云形精细度 — 风主"中低档云仍太精细"
    //   的对症项; 合成端上采样采样质量联动见 ps_sky (中低档双线性)。
    const int m = (int)aq::effectiveMode();
    const int kDome = (m == (int)aq::Mode::Low) ? 512
                    : (m == (int)aq::Mode::Mid) ? 768 : 1152;
    if (s_dome[0].tex && s_cloudW == kDome && s_cloudH == kDome)
        return true;
    destroyCloudRT();
    s_cloudW = kDome;
    s_cloudH = kDome;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)s_cloudW;
    td.Height = (UINT)s_cloudH;
    // (#2727帧率) mip 链: 轮换后 GenerateMips 得 average mip3 (144²) 作
    // max-reduce 统计输入 (GenerateMips=average 滤波 — 直接用 mip7 会把
    // 细云带稀释 128² 倍误判空块 = 方块缺失+边缘闪烁实测事故, 必须用
    // max 语义归约); 渲染端 (march RTV=mip0 / ps_sky 自动 mip 放大下恒
    // mip0) 行为不变
    td.MipLevels = 8;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    for (int i = 0; i < 3; i++) {
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_dome[i].tex)))
            return false;
        g_dx11.device->CreateRenderTargetView(s_dome[i].tex, nullptr, &s_dome[i].rtv);
        g_dx11.device->CreateShaderResourceView(s_dome[i].tex, nullptr, &s_dome[i].srv);
        if (!s_dome[i].rtv || !s_dome[i].srv) return false;
        // 创建即清零 — 默认池纹理=显存垃圾, 快照未完成期合成采样会读到
        if (s_dome[i].rtv) {
            g_dx11.context->OMSetRenderTargets(1, &s_dome[i].rtv, nullptr);
            const float zero[4] = {0, 0, 0, 0};
            g_dx11.context->ClearRenderTargetView(s_dome[i].rtv, zero);
        }
    }
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    return true;
}


// ── #9631 场景光照评分: 图片平均亮度 (#2316 风主令#10899: GPU直通零回读) ──
// 16×16 降采样 (ps_mean 内联) → 1×1 (ps_mean_avg GPU 归约 sum/cnt), 4s 懒
// 刷新 — 自动适配换图; 仅统计图片区域内 texel (旋转忽略, 统计用途),
// sRGB→线性亮度与 ps_sky 消费端一致 (旧 staging Map 同步排空已消除)
static ID3D11Texture2D* s_meanTex = nullptr;
static ID3D11RenderTargetView* s_meanRtv = nullptr;
static ID3D11ShaderResourceView* s_meanSrv = nullptr;    // (#2316) ps_mean_avg 输入
static ID3D11Texture2D* s_meanRG = nullptr;     // (#2316) 1×1 R16G16F (sum,cnt)
static ID3D11RenderTargetView* s_meanRGRtv = nullptr;
static ID3D11ShaderResourceView* s_meanRGSrv = nullptr;
static ID3D11PixelShader* s_psMean = nullptr;
static ID3D11PixelShader* s_psMeanAvg = nullptr;   // (#2316) 热重载链编译
static double s_lastMeanT = -1e9;
static float s_imgMeanLum = 0.35f;   // CB fallback 默认 (GPU归约未就绪时)

static const char* kPSMean() {
    // (#2564) CB 扩为 2×float4: r1.x = hdrOut (1=主RT线性光)。HDR 模式
    // 采样值为线性 → pow(1/2.2) 编码后写入 8bit 均值RT, 均值RT保持
    // 显示域语义 — ps_mean_avg 的 pow(2.2) 解码两端自洽零改动。
    return "Texture2D tex : register(t0); SamplerState samp : register(s0);\n"
           "cbuffer CB : register(b0) { float4 r0; float4 r1; }\n"
           "struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
           "float4 main(PS_IN i) : SV_Target {\n"
           "  float2 d = i.pos.xy - r0.xy;\n"
           "  float2 iuv = d / max(r0.zw, 1e-3) + 0.5;\n"
           "  if (any(iuv < 0.0) || any(iuv > 1.0)) return float4(0,0,0,0);\n"
           "  float3 c = tex.Sample(samp, i.uv).rgb;\n"
           "  if (r1.x > 0.5) c = pow(max(c, 0.0), 1.0 / 2.2);\n"
           "  return float4(c, 1.0); }";
}

static void destroyMeanRT() {
    SAFE_RELEASE(s_meanRtv);
    SAFE_RELEASE(s_meanTex);
    SAFE_RELEASE(s_meanSrv);      // (#2316) GPU直通: ps_mean_avg 输入SRV
    SAFE_RELEASE(s_meanRGRtv);    // (#2316) 1×1归约 RT
    SAFE_RELEASE(s_meanRG);       // (#2316) 1×1归约纹理
    SAFE_RELEASE(s_meanRGSrv);    // (#2316) 1×1归约 SRV (ps_sky t13)
    SAFE_RELEASE(s_psMean);
    SAFE_RELEASE(s_psMeanAvg);    // (#2316) 与psMean对称: 销毁点统一释放
}

// ── (#2316令1方案①) 中低档天空合成降分辨率 RT + 上采样 blit ──
// M档 skcomp≈18.5ms 的主成本=ps_sky 4K 全分辨率逐像素(解析大气+星空
// fbm 固定成本, 与云采样档位无关)。天空低频内容 2K 渲染+双线性上采样
// 画质损失可忽略 → 合成像素 ×0.25, 预期 skcomp 18.5→~5ms。High 档
// 保持全分辨率路径 (画质不动)。
static ID3D11Texture2D* s_skyLoTex = nullptr;
static ID3D11RenderTargetView* s_skyLoRtv = nullptr;
static ID3D11ShaderResourceView* s_skyLoSrv = nullptr;
static ID3D11PixelShader* s_psSkyUp = nullptr;   // 内联 blit (热重载链)
static ID3D11PixelShader* s_psSkyBlend = nullptr; // (#2727) 双代缓存 blit
static int s_skyLoW = 0, s_skyLoH = 0;

static const char* kPSSkyUp() {
    return "Texture2D tex : register(t0); SamplerState samp : register(s0);\n"
           "struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
           "float4 main(PS_IN i) : SV_Target { return tex.Sample(samp, i.uv); }";
}

// (#2727) 双代缓存 blit: lerp(prev 代合成, cur 代合成, cloudBlend) —
// ps_sky 主合成链 (dome 上采样+992 线性合成) 对 dome 双快照 lerp 线性
// → 每帧 lerp 两份整代缓存 = 117Hz 全精度 crossfade, ps_sky 仅在
// 快照轮换 (2.2Hz) 时以 blend=1 单代重算。blend 取 s_cbSky 的 r9.w。
static const char* kPSSkyBlend() {
    return "Texture2D texA : register(t0); Texture2D texB : register(t1);\n"
           "SamplerState samp : register(s0);\n"
           "cbuffer cb : register(b0) { float4 r[23]; }\n"
           "struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
           "float4 main(PS_IN i) : SV_Target {\n"
           "    float4 a = texA.Sample(samp, i.uv);\n"
           "    float4 b = texB.Sample(samp, i.uv);\n"
           "    return lerp(a, b, r[9].w); }";
}

static void destroySkyLoRT() {
    SAFE_RELEASE(s_skyLoRtv);
    SAFE_RELEASE(s_skyLoTex);
    SAFE_RELEASE(s_skyLoSrv);
    s_skyLoW = s_skyLoH = 0;
}

// ── (#2727帧率) 天空合成双代缓存 (全分辨率档) ──
// ps_sky 全屏合成稳态 ~0.5ms@4K; 其对 dome 双快照的主合成链线性
// (989 lerp + 992 线性合成) → 缓存"纯 prev 代"与"纯 show 代"两份整代
// 合成 (ps_sky blend=1 单代重算, 仅快照轮换 2.2Hz 时一次), 每帧 blit
// lerp(prev, show, cloudBlend) = 117Hz 全精度 crossfade (数学等价:
// 日月盘 occ 遮罩 pow@997 的 lerp 偏差仅日月边缘不可辨)。
// force (闪电/布料/遮挡位/bbox 扩张/首帧/resize): 两代同帧全重算。
static ID3D11Texture2D* s_skyCacheTex[2] = {nullptr, nullptr};
static ID3D11RenderTargetView* s_skyCacheRtv[2] = {nullptr, nullptr};
static ID3D11ShaderResourceView* s_skyCacheSrv[2] = {nullptr, nullptr};
static int s_skyCacheW = 0, s_skyCacheH = 0;
static int s_skyCacheGen[2] = {-1, -1};   // 槽 i 缓存的快照代 (-1=无效)
static int s_skyCacheCur = 0;             // cur(show) 代所在槽
static bool s_skyCacheValid = false;      // 两代都有效
static int s_skyCacheSc[4] = {-1, -1, -1, -1};   // 有效区域 (两代共享;
                                                 // 重算 scissor 用它)
static float s_skyCacheBits = -1.0f;      // 缓存时的遮挡位掩码
static bool s_skyCacheHadFlash = false;   // 缓存内容含 flash (结束沿须重算)
static bool s_skyCacheHadDeform = false;  // 缓存内容含布料变形 (同上)
static int s_skySnapGen = -1;   // 快照代镜像 (dome 轮换→缓存失效; 块作用域
                                // s_snapIdx 不可达, 轮换处同步)

static void destroySkyCacheRT() {
    for (int i = 0; i < 2; i++) {
        SAFE_RELEASE(s_skyCacheRtv[i]);
        SAFE_RELEASE(s_skyCacheTex[i]);
        SAFE_RELEASE(s_skyCacheSrv[i]);
        s_skyCacheGen[i] = -1;
    }
    s_skyCacheW = s_skyCacheH = 0;
    s_skyCacheValid = false;
}

static bool ensureSkyCacheRT(int w, int h) {
    if (s_skyCacheTex[0] && s_skyCacheW == w && s_skyCacheH == h) return true;
    destroySkyCacheRT();
    if (!g_dx11.device || w < 8 || h < 8) return false;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w; td.Height = (UINT)h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;   // 与 skyLo 同款 (持有
                                                  // LDR tonemap 后值无损)
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (int i = 0; i < 2; i++) {
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr,
                                                  &s_skyCacheTex[i])))
            { destroySkyCacheRT(); return false; }
        g_dx11.device->CreateRenderTargetView(s_skyCacheTex[i], nullptr,
                                              &s_skyCacheRtv[i]);
        g_dx11.device->CreateShaderResourceView(s_skyCacheTex[i], nullptr,
                                                &s_skyCacheSrv[i]);
        if (!s_skyCacheRtv[i] || !s_skyCacheSrv[i]) {
            destroySkyCacheRT();
            return false;
        }
    }
    s_skyCacheW = w; s_skyCacheH = h;
    s_skyCacheValid = false;
    return true;
}

// (#2316 M档回退二分) 临时诊断开关 (定案后移除):
// FCC_SKYLO=0 — 禁用中低档半分合成 RT (走原全分辨率路径)
static bool skyLoEnabled() {
    static int v = -1;
    if (v < 0) {
        v = 1;
        if (const char* e = getenv("FCC_SKYLO")) if (*e) v = atoi(e) ? 1 : 0;
    }
    return v != 0;
}

// 主线程 (frame 内懒建/档切换重建): 中低档建半分 RT, High 销毁
static void ensureSkyLoRT(int w, int h) {
    const int m = (int)aq::effectiveMode();
    const bool wantLo = (m == (int)aq::Mode::Low || m == (int)aq::Mode::Mid)
                        && skyLoEnabled();
    if (!wantLo) {
        if (s_skyLoTex) destroySkyLoRT();
        return;
    }
    const int lw = w / 2, lh = h / 2;
    if (s_skyLoTex && s_skyLoW == lw && s_skyLoH == lh) return;
    destroySkyLoRT();
    if (lw < 8 || lh < 8) return;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)lw;
    td.Height = (UINT)lh;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;   // 与 sceneTex 同格式 (HDR)
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_skyLoTex))) return;
    g_dx11.device->CreateRenderTargetView(s_skyLoTex, nullptr, &s_skyLoRtv);
    g_dx11.device->CreateShaderResourceView(s_skyLoTex, nullptr, &s_skyLoSrv);
    if (!s_skyLoRtv || !s_skyLoSrv) destroySkyLoRT();
    else { s_skyLoW = lw; s_skyLoH = lh; }
    // 创建即清零 — 首帧 blit 前合成未完成区不读显存垃圾
    if (s_skyLoRtv) {
        g_dx11.context->OMSetRenderTargets(1, &s_skyLoRtv, nullptr);
        const float zero[4] = {0, 0, 0, 0};
        g_dx11.context->ClearRenderTargetView(s_skyLoRtv, zero);
        ID3D11RenderTargetView* nullRtv = nullptr;
        g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    }
}

// drawQuad 定义在本块之后 (前置声明; scissor默认-1=全屏)
void drawQuad(ID3D11RenderTargetView* rtv, int vpW, int vpH, ID3D11PixelShader* ps,
              ID3D11ShaderResourceView* const* srvs, int nSrv,
              ID3D11Buffer* cb, const void* cbData, size_t cbSize,
              int scX = -1, int scY = -1, int scW = -1, int scH = -1);
void drawQuadSub(ID3D11RenderTargetView* rtv, int vpX, int vpY, int vpW, int vpH,
                 ID3D11PixelShader* ps,
                 ID3D11ShaderResourceView* const* srvs, int nSrv,
                 ID3D11Buffer* cb, const void* cbData, size_t cbSize,
                 int scX = -1, int scY = -1, int scW = -1, int scH = -1);

static void computeSceneMean(double now) {
    if (!g_dx11.device || !g_dx11.context) return;
    if (s_lastMeanT > 0.0 && now - s_lastMeanT < 4.0) return;
    s_lastMeanT = now;
    if (!s_meanTex) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = 16; td.Height = 16; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;  // (#2316)
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_meanTex))) return;
        g_dx11.device->CreateRenderTargetView(s_meanTex, nullptr, &s_meanRtv);
        g_dx11.device->CreateShaderResourceView(s_meanTex, nullptr, &s_meanSrv);
        // (#2316) 1×1 R16G16F 归约输出 (sum,cnt) — 消费端 ps_sky.hlsl t13 Load
        D3D11_TEXTURE2D_DESC rg = td;
        rg.Width = 1; rg.Height = 1;
        rg.Format = DXGI_FORMAT_R16G16_FLOAT;
        if (FAILED(g_dx11.device->CreateTexture2D(&rg, nullptr, &s_meanRG))) return;
        g_dx11.device->CreateRenderTargetView(s_meanRG, nullptr, &s_meanRGRtv);
        g_dx11.device->CreateShaderResourceView(s_meanRG, nullptr, &s_meanRGSrv);
    }
    if (!s_psMean) {
        // #2228 主线程零编译: 缺PS→kick后台(并入sky bg编译链), 本次跳过
        // (均值4s一次, 下一轮重算时已就绪; 消费端回退CB fallback默认)
        kickBgCompile();
        return;
    }
    if (!s_meanRtv || !s_meanSrv) return;
    // 复用 s_cbSky (16B: 图片中心/宽高 — 此刻 pass B 尚未填充)
    ImageXform xf = makeImageXform();
    if (xf.ok) {
        float cb[8] = { xf.cx, xf.cy, xf.dw, xf.dh,
                        dx11HdrOut() ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f };
        // (#2563) 共享场景快照 (调用点在光照 pass 前 = 图片基底, 语义同旧版 src)
        ID3D11ShaderResourceView* snap = scenesnap::srv();
        if (snap) {
            ID3D11ShaderResourceView* srvs[1] = { snap };
            drawQuad(s_meanRtv, 16, 16, s_psMean, srvs, 1, s_cbSky, cb,
                     sizeof(cb));
        }
    }
    // (#2316) pass2: 16×16 → 1×1 (sum,cnt) GPU归约 — 零回读 (旧 staging Map
    // 同步排空已删)。xf 失败时输入=旧 16×16 内容 → 归约=旧均值, 行为一致
    if (s_psMeanAvg && s_meanRGRtv) {
        ID3D11ShaderResourceView* srvs2[1] = { s_meanSrv };
        drawQuad(s_meanRGRtv, 1, 1, s_psMeanAvg, srvs2, 1, nullptr, nullptr, 0);
    }
}

// 全屏 quad 绘制 (ripples drawQuadTo 同族; 本模块自持状态对象)
void drawQuad(ID3D11RenderTargetView* rtv, int vpW, int vpH,
              ID3D11PixelShader* ps,
              ID3D11ShaderResourceView* const* srvs, int nSrv,
              ID3D11Buffer* cb, const void* cbData, size_t cbSize,
              int scX, int scY, int scW, int scH) {
    drawQuadSub(rtv, 0, 0, vpW, vpH, ps, srvs, nSrv, cb, cbData, cbSize,
                scX, scY, scW, scH);
}

// #2100 dome 分块绘制: viewport 带偏移 (VS 全屏 quad 在 viewport 内)
// (#2316) scX<0=无 scissor(全屏); 否则 RSSetScissorRects 限制执行域
// (天空合成 bbox — mask 外像素纯丢弃, 4K 下天空通常仅占 30-60%)
void drawQuadSub(ID3D11RenderTargetView* rtv, int vpX, int vpY, int vpW, int vpH,
                 ID3D11PixelShader* ps,
                 ID3D11ShaderResourceView* const* srvs, int nSrv,
                 ID3D11Buffer* cb, const void* cbData, size_t cbSize,
                 int scX, int scY, int scW, int scH) {
    D3D11_VIEWPORT vp = {};
    vp.TopLeftX = (float)vpX;
    vp.TopLeftY = (float)vpY;
    vp.Width = (float)vpW;
    vp.Height = (float)vpH;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    if (scX >= 0 && scW > 0 && scH > 0) {
        D3D11_RECT rc = { scX, scY, scX + scW, scY + scH };
        g_dx11.context->RSSetScissorRects(1, &rc);
    } else {
        // 无 scissor = viewport 全域 (ScissorEnable 常开, 必须显式给矩形)
        D3D11_RECT rc = { vpX, vpY, vpX + vpW, vpY + vpH };
        g_dx11.context->RSSetScissorRects(1, &rc);
    }
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    g_dx11.context->OMSetBlendState(s_bs, nullptr, 0xffffffff);
    g_dx11.context->OMSetDepthStencilState(s_dss, 0);
    g_dx11.context->RSSetState(s_rs);
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_dx11.context->VSSetShader(s_vs, nullptr, 0);
    g_dx11.context->PSSetShader(ps, nullptr, 0);
    ID3D11SamplerState* samps[2] = { s_samp, s_sampMask ? s_sampMask : s_samp };
    g_dx11.context->PSSetSamplers(0, 2, samps);
    if (cbData && cbSize > 0 && cb) {
        D3D11_MAPPED_SUBRESOURCE mapped;
        if (SUCCEEDED(g_dx11.context->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            memcpy(mapped.pData, cbData, cbSize);
            g_dx11.context->Unmap(cb, 0);
        }
    }
    if (cb) g_dx11.context->PSSetConstantBuffers(0, 1, &cb);
    // t6-t10 进入时保存 — #9656十六轮驱动崩溃修复: pass 末尾清 SRV 若清到
    // 主管线依赖的绑定会黑屏/驱动异常; t6=starBuf/t7=cloudPrev/t8,t9=微星表
    // t10=starCell 桶索引 (#风主十一轮)
    ID3D11ShaderResourceView* sv6_10[5] = {};
    g_dx11.context->PSGetShaderResources(6, 5, sv6_10);
    ID3D11ShaderResourceView* srv[15] = {};   // (#2316) t13=均值归约直通, t14=太阳盘cache(令2)
    for (int i = 0; i < nSrv && i < 15; i++) srv[i] = srvs[i];
    g_dx11.context->PSSetShaderResources(0, 15, srv);
    g_dx11.context->Draw(4, 0);
    ID3D11ShaderResourceView* nullSrv[15] = {};
    g_dx11.context->PSSetShaderResources(0, 15, nullSrv);
    g_dx11.context->PSSetShaderResources(6, 5, sv6_10);   // 恢复主管线绑定
    for (int i = 0; i < 5; i++) if (sv6_10[i]) sv6_10[i]->Release();
}

// 质量档: 云RT分辨率% / 主步数 / 向光步数 — 跟随全局特效级别 (aq)
// (#2100 反馈#3: 不再单独设置; 高=最高设置→全分辨率+最多步数 #9642-3)
// (#9656九轮: High 100→50 — 雷火/地平线标准: 高配也1/2分辨率march
// (云低频体积半分无损, 双线性上采样); 全屏4K下100%分辨率72步march
// =小窗口测试fps虚高/真机卡顿的根因, 半分=天空pass成本×0.25)
void qualityFor(int /*quality*/, int& scalePct, float& steps, float& lightSteps) {
    // (#2316) effectiveMode: 自动模式按AQ降级级别映射等效档 — Auto降级
    // 时云RT/步数跟随降档(原default分支75%RT+56步=比High还贵, 自动模式
    // 帧率低也不降天空成本 = 特效自动帧率<20根因之一)
    switch (aq::effectiveMode()) {
        // (#2281 I7) 低档 raymarch 减半 (24→12 步, 向光 3→2): 弱 iGPU
        // (UHD620)上 dome 快照 march 是 sky pass 44ms 主体, 减半后云形
        // 粗化在低档 25% 合成 RT 下不可辨
        case (int)aq::Mode::Low:  scalePct = 25; steps = 12; lightSteps = 2; break;
        // #2281 I4 (风主#10737): 中档天空1/4分辨率 (原50% → 25%)
        // (#2316 风主令1) 中档步数复核: 40→24; (#2354) 24→12 (ps_clouds 内
        // ×3: 72→36 实际 march 步 = 低档值): xin Intel@4K 实测 cloud 全关
        // +4.4fps (weather差分12项唯一有效项) = dome 快照 march 是 sky 中档
        // 成本主体; 25% 合成 RT 下 36 步云形粗化不可辨 (#2281 I7 低档同判据),
        // 高档 216 步不动 (#10813 风主令)
        case (int)aq::Mode::Mid:  scalePct = 25; steps = 12; lightSteps = 3; break;
        case (int)aq::Mode::High: scalePct = 58; steps = 72; lightSteps = 6; break;
        // #2100 颗粒感 (风主01:24仍报): 50%RT 双线性上采样 2× = 2x2 texel
        // 块噪声主源 (B-spline 软化后渣感仍存); 75% 上采样 1.33× 颗粒物理
        // 减半 — 3d 预算 0.55ms/帧 (900fps=1.1ms/帧) 内
        default:                  scalePct = 75; steps = 56; lightSteps = 5; break;
    }
}

unsigned s_frameId = 0;        // 帧计数 (raymarch 起始抖动去相关)
double s_lastCloudT = -1.0;

// ── #2663 云层轨迹交互场 (鼠标轨迹 → 云层驱散/生成) ──
// 2D 世界 XZ 累积场 (R16G16F 1024²×2 ping-pong, 域±40.96km=farKm 上限):
//   R=生成累积(云带) / G=驱散累积(条带空洞), 均 [0,cap]。
// #2663八轮/九轮语义 (风主令#12583: 从无限细种子渐渐生成/消散, |v|必须有明显
// 区别, 严禁瞬间拍最大值):
//   · 种子 = 鼠标轨迹线上 60m 细线点 (≈1.5 texel); 沉积按"喷涂 per 距离"计
//     (峰值 ∝ stamp间距/2·种子半径) → 幅度与鼠标速度/帧率无关, 一条划过得到
//     ~0.5·|v| 细线, 重复划线渐渐累积到上限 |v| (场端钳制), 0.01≈不见。
//   · 渐宽 = shader 形态学膨胀以 (带半径/τgen) texel/秒 向外推进 + 每帧τ衰减
//     → 剖面 amp(d)=A·exp(-d/L), L=|v|×图宽/2 换算到指向处云距的世界米
//     (屏幕语义半径, 与 cloudXZToScreen srPx 互逆) → 细线向外连续变宽 (秒级)。
//   · 旧扩散模型 (rate=12 + alpha=D·dt>1 过冲) = 瞬间饱和 + 逐帧振荡跳变,
//     已整体替换; 1024²场近场≈9px/texel=块状量化根因, 已升 2048²。
// march 侧调制在 ps_clouds cloudShape (wc 覆盖率) — 视/光 march 同一函数
// → 孔洞光照穿透一致; 海洋云影同步 (dx11_ocean t13 + r21.z)。
// 滑条归零后排空窗 (~3τ) 内继续衰减更新 = 云渐回原状而非跳变。
static DomeRT s_trail[2] = {{nullptr, nullptr, nullptr}};
static DomeRT s_trailSnap = {};                   // #2663二轮 周期冻结快照 (march 消费)
static bool s_trailSnapInit = false;           // 已在激活态完成过一次冻结
static int s_trailCur = 0;
static ID3D11PixelShader* s_psTrail = nullptr;   // 热重载链
static ID3D11Buffer* s_cbTrail = nullptr;
static double s_trailLastActiveT = -1e9;   // 最近有效滑条时刻 (排空窗基准)
static double s_trailLastT = -1.0;         // 上次更新 pass 时刻 (decay dt)
static bool s_trailOn = false;             // march 端生效标志 (含排空窗)
static float s_trailBrushK = 1.0f;         // #2663二十二轮 |滑条| 0-1 (march 竖窗缩放)
// 鼠标轨迹段状态 (图片 UV 域; 段稠密化沿轨迹插值 stamp)
static bool s_mTrailValid = false;
static float s_mTrailU = 0.0f, s_mTrailV = 0.0f;
static double s_mTrailLastT = -1.0;
// (#2727帧率) 最近真实 stamp(划动/3D注入)时刻 — trailFast 快周期的活动
// 门控: 滑条停非零值但鼠标不动时不应永久全速march(实测480块/秒风暴=
// w3预设"帧率稳定下降"根因); 悬停静止stamp幅度≈0不算活动。
static double s_trailStampT = -1e9;

// #2663 3D轨迹注入 ring (任意线程生产 → 主线程 updateCloudTrail 排水):
// 与鼠标轨迹同一原理; 无消费者时不产生任何开销 (ring 恒空)。
// 公开实现见下方 namespace dx11sky 直属段 (匿名 namespace 内部链接不可导出)。
struct TrailInj { float x, z, r, s; };
static SRWLOCK s_trailInjLock = SRWLOCK_INIT;
static TrailInj s_trailInj[16];
static int s_trailInjN = 0;

// ── #2663六轮 轨迹显示 (风主令#12567×3): 消费侧种子线 stamps 屏幕轨迹环
// 与当前帧 stamp 圆 — 与生成的云带同源同屏验证 (weather.cloudTrailDebug) ──
static bool s_trailDisp = false;
struct TrailDispPt { float x, y, r; double t; };
static TrailDispPt s_trailDispRing[128];
static int s_trailDispN = 0;   // 环形缓冲写满 128 后滚动覆盖


static constexpr int kTrailRes = 2048;        // 2048² texel (域±40.96km → 40m/texel)
// #2663八轮/九轮: 1024² (80m/texel) 在近场 (t3≈8km, ≈9px/texel) 把带体量化成
// 大块 = "一大块一大块打补丁"观感根因之一; 2048² → 近场≈2.2px/texel 连续。
// #2663十五轮 (风主令#12604): **去除种子→目标带生长过程** — stamp 直接按
// 目标比例加粗 (splats.z = 带半径目标 = |滑条|×图宽/2 该处世界米); 场演化
// 只剩 风平流→τ衰减(disQ 放慢)→湍流侵蚀→R 硬归零固定 30s (完全消散)。
// 场纹理 RGBA16F: B=生成幅年龄 / A=驱散幅年龄 (stamp 处清零逐帧累加,
// 供湍流门控=活跃描绘处不受蚀 + 生命周期终点)。
static constexpr double kTrailTauDiss = 6.0;  // 驱散条带空洞愈合 τ (秒)
static constexpr double kTrailDrainS = 800.0; // 排空窗 ≥ R 包络 750s (十九轮
                                              // 消散×0.2; 场需持续风平流+包络
                                              // 演化, 窗后场冻结=带钉在天空)
static constexpr float kTrailSeedR = 20.0f;   // 种子半径下限 (0.5 texel;
                                               // #2663二十二轮 60→20: 细滑条
                                               // 近场带径 120m→40m=线级)
static constexpr float kTrailTexM = 81920.0f / 2048.0f;  // 世界米/texel (40m)
// #2663八轮 (风主令#12583): 带半径目标 L = |滑条|×图宽/2 (屏幕语义) — 本帧
// 指向处按 t3 换算成世界米缓存 (无 stamp 帧沿用上一值); overlay 黄圈同源。
static float s_trailGrowL = 0.0f;    // 带半径目标 (世界 m)
static float s_trailGrowPx = 0.0f;   // 同一目标的屏幕 px 半径 (overlay 黄圈)
static unsigned s_trailUpdId = 0;    // (保留: 诊断/未来用途)

struct CBTrailT {                     // 与 ps_cloud_trail.hlsl 严格一致
    float r0[4];                      // x=decayR(生成τ), y=decayG(驱散τ),
                                      // z=spread(本帧膨胀 texel), w=ampCap(幅上限)
    float r1[4];                      // x=stamp数, y=R消散速度(十三轮0.33), zw=pad
    float r2[4];                      // xy=风平流uv偏移(本帧), z=湍流时间(s,wrap512),
                                      // w=帧dt (十一轮消散湍流)
    float splats[32][4];              // 种子线: xy=worldXZ, z=radius_m, w=strength带符号
};

static bool ensureTrailRT() {
    if (s_trail[0].tex) return true;
    if (!g_dx11.device || !g_dx11.context) return false;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = kTrailRes; td.Height = kTrailRes;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;   // 十二轮: BA=年龄通道
                                                    // (16F 防衰减尾部量化卡死)
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    for (int i = 0; i < 2; i++) {
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_trail[i].tex)))
            return false;
        g_dx11.device->CreateRenderTargetView(s_trail[i].tex, nullptr, &s_trail[i].rtv);
        g_dx11.device->CreateShaderResourceView(s_trail[i].tex, nullptr, &s_trail[i].srv);
        if (!s_trail[i].rtv || !s_trail[i].srv) return false;
        g_dx11.context->OMSetRenderTargets(1, &s_trail[i].rtv, nullptr);
        const float zero[4] = {0, 0, 0, 0};
        g_dx11.context->ClearRenderTargetView(s_trail[i].rtv, zero);
    }
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    // #2663二轮 周期冻结快照纹理 (march 消费; 与活场同格式, CopyResource)
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_trailSnap.tex)))
        return false;
    g_dx11.device->CreateShaderResourceView(s_trailSnap.tex, nullptr,
                                            &s_trailSnap.srv);
    if (!s_trailSnap.srv) return false;
    g_dx11.device->CreateRenderTargetView(s_trailSnap.tex, nullptr,
                                          &s_trailSnap.rtv);
    if (s_trailSnap.rtv) {
        g_dx11.context->OMSetRenderTargets(1, &s_trailSnap.rtv, nullptr);
        const float zero[4] = {0, 0, 0, 0};
        g_dx11.context->ClearRenderTargetView(s_trailSnap.rtv, zero);
        g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    }
    s_trailSnapInit = false;
    // 轨迹更新 CB
    D3D11_BUFFER_DESC cd = {};
    cd.Usage = D3D11_USAGE_DYNAMIC;
    cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    cd.ByteWidth = sizeof(CBTrailT);
    g_dx11.device->CreateBuffer(&cd, nullptr, &s_cbTrail);
    if (!s_cbTrail) return false;
    return true;
}
static void destroyTrailRT() {
    for (int i = 0; i < 2; i++) {
        SAFE_RELEASE(s_trail[i].srv);
        SAFE_RELEASE(s_trail[i].rtv);
        SAFE_RELEASE(s_trail[i].tex);
    }
    SAFE_RELEASE(s_trailSnap.srv);
    SAFE_RELEASE(s_trailSnap.rtv);
    SAFE_RELEASE(s_trailSnap.tex);
    s_trailSnapInit = false;
    SAFE_RELEASE(s_cbTrail);
    s_trailCur = 0;
    s_trailOn = false;
    s_trailLastT = -1.0;
    s_mTrailValid = false;
}

// 图片 UV → 云层中面世界 XZ (与闪点 CPU 换算/ps_clouds 采样链同源)。
// 返回 false = 地平线及以下 (射线到不了云层)。t3Out=交点距离 m。
static bool imageUVToCloudXZ(float iu, float iv, const weather::Params& p,
                             const weather::State& st, const ImageXform& xf,
                             float& ox, float& oz, float& t3Out) {
    float fv = p.fovVRad();
    float asp = xf.dw / (std::max)(xf.dh, 1e-4f);
    float fovH = 2.0f * atanf(tanf(fv * 0.5f) * (std::max)(asp, 1e-4f));
    float yaw = (iu - 0.5f) * fovH;
    float pitch = (st.horizonV - iv) * fv;
    if (pitch <= 0.005f) return false;   // 地平线及以下
    float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch);
    // #2663十轮: 种子面=层上部 0.62 (与 shader vBand 中心同步) — 层底注入
    // amb=地面反弹+向光自遮挡 = 暗灰块根因; 层上部受光=白色航迹
    float altMid = p.cloudAltitude + p.cloudThickness * 0.62f;
    float t3 = altMid / sp;
    if (t3 > 41000.0f) return false;     // 域外 (超远低仰角)
    ox = sy * cp * t3;
    oz = cy * cp * t3;
    if (fabsf(ox) > 40960.0f || fabsf(oz) > 40960.0f) return false;
    t3Out = t3;
    return true;
}

// 屏幕 DX px → 图片 UV (与 ripples screenToImageUV 同式)
static bool screenToImageUVLocal(const ImageXform& m, float px, float py,
                                 float& u, float& v) {
    float dx = px - m.cx, dy = py - m.cy;
    float lx = m.cosR * dx + m.sinR * dy;
    float ly = -m.sinR * dx + m.cosR * dy;
    u = lx / m.dw + 0.5f;
    v = ly / m.dh + 0.5f;
    return u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f;
}

// 云层中面世界 XZ → 屏幕 px (imageUVToCloudXZ 逆变换; #2663六轮轨迹显示)
static bool cloudXZToScreen(float x, float z, float radiusM,
                            const weather::Params& p,
                            const weather::State& st,
                            const ImageXform& xf,
                            float& sx, float& sy, float& srPx) {
    // #2663十轮: 0.62 与 imageUVToCloudXZ/ps_clouds vBand 中心同步
    float altMid = p.cloudAltitude + p.cloudThickness * 0.62f;
    float horiz = sqrtf(x * x + z * z);
    if (horiz < 1.0f) return false;
    float pitch = atanf(altMid / horiz);
    float yaw = atan2f(x, z);
    float fv = p.fovVRad();
    float asp = xf.dw / (std::max)(xf.dh, 1e-4f);
    float fovH = 2.0f * atanf(tanf(fv * 0.5f) * (std::max)(asp, 1e-4f));
    float u = 0.5f + yaw / fovH;
    float v = st.horizonV - pitch / fv;
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return false;
    float lx = (u - 0.5f) * xf.dw, ly = (v - 0.5f) * xf.dh;
    float px = xf.cx + xf.cosR * lx - xf.sinR * ly;
    float py = xf.cy + xf.sinR * lx + xf.cosR * ly;
    POINT pt{(LONG)px, (LONG)py};   // 客户区 → 屏幕 (sweepDebug 青线同域)
    if (g_hwnd && ClientToScreen(g_hwnd, &pt)) {
        px = (float)pt.x;
        py = (float)pt.y;
    }
    sx = px;
    sy = py;
    float t3 = sqrtf(horiz * horiz + altMid * altMid);
    srPx = radiusM * (std::max)(xf.dh, 1.0f) / (fv * t3);
    return true;
}

// 每帧 trail 场更新: 风平流+波前输运+双τ衰减 + 鼠标段 stamps (CPU)
// (#2663二轮 风主令#12560: 对齐喷气飞机航迹 — 生成=航迹云带 / 驱散=条带
// 空洞; 场随风漂移粘滞云介质, 十二轮起成形1s后停止扩散、纯消散)
static void updateCloudTrail(const ImageXform& xf, const weather::Params& p,
                             const weather::State& st, double now) {
    float brush = p.cloudMouseBrush;
    // #2663二十三轮 (风主令): Shift 按下 = 云交互值 ×(-2.0) (默认 0.1 →
    // -0.2 临时切换驱散并加倍), 松开恢复 — 只改生效值, 滑条/UI 显示不动;
    // brush=0 时 Shift 仍为 0 (关闭语义不被修饰键翻转)
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) brush *= -2.0f;
    // #2663七轮 (风主令: coverage=0 也要能测/生效): 晴空 contrail 语义 —
    // 覆盖率门控撤除, 滑条|v|>0 且天空开即激活 (带体地板注入不依赖自然云)
    const bool brushWant = std::fabs(brush) > 0.001f && p.skyEnabled;
    // 3D轨迹注入 pending (只探测不消耗): 独立于滑条激活 — 3D粒子航迹
    // 不应要求用户开着鼠标笔刷才生效
    bool injPending = false;
    AcquireSRWLockExclusive(&s_trailInjLock);
    injPending = s_trailInjN > 0;
    ReleaseSRWLockExclusive(&s_trailInjLock);
    const bool want = brushWant || injPending;
    if (want) s_trailLastActiveT = now;
    const bool draining = now - s_trailLastActiveT < kTrailDrainS;
    s_trailOn = want || (draining && s_trail[0].tex != nullptr);
    if (!s_trailOn || !s_psTrail || !ensureTrailRT()) return;
    // (#2727回退) t8 场隔帧演化撤销 — 鼠标 stamps 段稠密化在跳帧时段长
    // ×2 超出 32 stamp/帧上限 → 快速划动带断裂; 3D 注入 pending 积压语义
    // 未验证 → 交互云带间歇跳变 (风主实测)。场演化恢复每帧 dt 原步长。
    double dt = (s_trailLastT > 0.0) ? now - s_trailLastT : 0.016;
    if (dt <= 0.0 || dt > 0.25) dt = 0.016;
    s_trailLastT = now;

    // ── 种子线 stamps (鼠标轨迹段稠密化; 沉积按划过距离计 → 速度/帧率无关) ──
    CBTrailT cbT = {};
    int nMouse = 0;
    float frameL = 0.0f;   // 本帧带半径目标 (世界 m)
    float mx, my;
    const float fv = p.fovVRad();
    const float dhPx = std::max(xf.dh, 1e-4f);
    // 幅上限 = |滑条| (滑条关而3D注入激活时不钳制); 沉积量 ∝ 上限 →
    // brush=0.01 几乎不见 / 1.0浓带 (风主令#12583②)
    const float ampCap = brushWant ? std::max(std::fabs(brush), 0.001f) : 1.0f;
    const float sgn = brush > 0.0f ? 1.0f : -1.0f;
    // 二十二轮: march 竖窗厚度系数 (滑条激活=|v|; 关闭/排空期沿用旧值防
    // 竖窗突跳; 初始 1.0 = 3D 注入全幅竖窗)
    if (brushWant) s_trailBrushK = std::min(std::fabs(brush), 1.0f);
    if (brushWant) {
        if (mouseScreenToDxPx(mx, my)) {
            float iu, iv;
            bool onImg = screenToImageUVLocal(xf, mx, my, iu, iv);
            // 地平线以上才作用 (射线须到达云层)
            float xz[2], t3;
            bool projOk = onImg && iv < st.horizonV &&
                          imageUVToCloudXZ(iu, iv, p, st, xf, xz[0], xz[1], t3);
            s_mTrailLastT = now;
            // #2663十五轮 (风主令#12604): 种子**直接按目标比例加粗** — stamp
            // 半径 = 该处带半径目标 = |滑条|×图宽/2 px → 世界米 (与
            // cloudXZToScreen srPx 公式互逆), 无逐帧生长过程;
            // 沉积按"喷涂 per 距离"语义: 峰值 ∝ stamp间距/2r → 划过的幅度与
            // 鼠标速度/帧率无关 (快划=一层, 慢划/重复划=累加到上限)
            auto addStamp = [&](float uu, float vv, float spacingM) {
                float x, z, tt;
                if (nMouse >= 32 || !imageUVToCloudXZ(uu, vv, p, st, xf, x, z, tt))
                    return;
                float lM = ampCap * 0.125f * xf.dw * fv * tt / dhPx;
                float r = std::max(lM, kTrailSeedR);   // 细滑条下限=种子细线
                cbT.splats[nMouse][0] = x;
                cbT.splats[nMouse][1] = z;
                cbT.splats[nMouse][2] = r;
                // 驱散全额强度 (×2 单划核内饱和 = 完全穿透云层, |v|只控半径);
                // 生成幅=恒1 (二十一轮: 场幅与|滑条|解耦 — 细带同幅同寿命,
                // |v| 只控粗细; 旧 ∝|v| 使细带低幅先跌破可见阈值=细带快消根因)
                float amp = (sgn > 0.0f) ? 1.0f : 2.0f;
                cbT.splats[nMouse][3] = sgn * amp *
                    std::min(1.0f, spacingM / (2.0f * r));
                nMouse++;
                if (lM > frameL) frameL = lM;
                if (spacingM > 1e-4f) s_trailStampT = now;   // (#2727) 真实划动
            };
            // 带半径目标 (本帧指向处, |滑条|×图宽/2) — 十五轮: stamp 直接按
            // 此加粗; 稠密化间距 = 半径·0.5 (宽核大间距, 细滑条下限=种子细线)
            float rNow = ampCap * 0.125f * xf.dw * fv * (t3 > 0.0f ? t3 : 1.0f) / dhPx;
            // #2663十八轮: 间距=r·0.2 (4×冗余重叠) — 竖直划动时每帧轨迹段
            // 沿投影弧长的 stamp 并集恒搭接 (旧 0.5r 间距在快速竖直划动/远距
            // 投影下段间留缝 = 等距横条串珠 w2_23-20-40.png)
            // #2663二十二轮: 0.2·实际 stamp 半径 (含 seedR 下限) — 旧下限 30m
            // 在细滑条 (stamp r=20m 下限起效) 时 30m>0.8r=16m 平台宽 = 段缝
            float spcT = std::max(rNow, kTrailSeedR) * 0.2f;
            if (!projOk) {
                s_mTrailValid = false;   // 离开图片/地平线下: 段断开
            } else if (!s_mTrailValid) {
                addStamp(iu, iv, spcT);   // 首点起手 (半核量)
                s_mTrailValid = true;
            } else {
                float du = iu - s_mTrailU, dv = iv - s_mTrailV;
                float segPx = sqrtf((du * xf.dw) * (du * xf.dw) +
                                    (dv * xf.dh) * (dv * xf.dh));
                if (segPx > 0.45f * xf.dw) {
                    addStamp(iu, iv, 2.0f * spcT);  // 跨屏瞬移: 单点满量
                } else {
                    // 稠密化: 间距≈spcT → 轨迹连续无缝, 相邻核轻度重叠
                    float mp = (t3 > 0.0f) ? fv * t3 / dhPx : 1.0f;
                    float segM = segPx * mp;
                    int n = (int)(segM / spcT + 0.5f);
                    if (n < 1) n = 1;
                    if (n > 32) n = 32;
                    float spacingM = segM / (float)n;
                    for (int k = 1; k <= n; k++)
                        addStamp(s_mTrailU + du * (float)k / n,
                                 s_mTrailV + dv * (float)k / n, spacingM);
                }
            }
            if (projOk) { s_mTrailU = iu; s_mTrailV = iv; }
            // #2663九轮: 沉积按划过距离计 (per 距离), 幅度随重复划线渐渐累积
            // 到上限 |v| (场端 ampCap 钳制); 带体宽度仍由膨胀随 τgen 渐渐渐宽
        } else {
            s_mTrailValid = false;   // 无有效鼠标采样 (光标未入图区/无采样)
        }
    } else {
        s_mTrailValid = false;   // 滑条关: 段断开
    }

    // ── 3D轨迹注入排水 (主线程; 鼠标 stamps 之后追加) ──
    // ring 满溢丢弃的已在注入端处理; 活跃性由上方 injPending 探测覆盖。
    AcquireSRWLockExclusive(&s_trailInjLock);
    for (int k = 0; k < s_trailInjN && nMouse < 32; k++) {
        cbT.splats[nMouse][0] = s_trailInj[k].x;
        cbT.splats[nMouse][1] = s_trailInj[k].z;
        cbT.splats[nMouse][2] = s_trailInj[k].r;
        cbT.splats[nMouse][3] = s_trailInj[k].s;
        nMouse++;
        s_trailStampT = now;   // (#2727) 3D注入=真实活动
        if (s_trailInj[k].r > frameL) frameL = s_trailInj[k].r;   // 调用方半径=带半径目标
    }
    s_trailInjN = 0;
    ReleaseSRWLockExclusive(&s_trailInjLock);

    // 带半径目标缓存: 无 stamp 帧沿用上一值 (排空窗内同宽渐渐消退)
    float growL = frameL > 0.0f ? frameL : s_trailGrowL;
    if (frameL > 0.0f) {
        s_trailGrowL = frameL;
        s_trailGrowPx = ampCap * 0.125f * xf.dw;   // 屏幕语义半径 (鼠标路径)
    }

    // #2663六轮/八轮 轨迹显示捕获: 种子线轨迹 (青) + 带半径目标圆 (黄) —
    // 云带应从无限细线渐渐渐宽到黄圈处 (#12567/#12583 同屏验证语义)
    if (s_trailDisp && nMouse > 0) {
        for (int k = 0; k < nMouse; k++) {
            float sx, sy, sr;
            if (!cloudXZToScreen(cbT.splats[k][0], cbT.splats[k][1],
                                 growL > 0.0f ? growL : kTrailSeedR,
                                 p, st, xf, sx, sy, sr))
                continue;
            s_trailDispRing[s_trailDispN % 128] = {sx, sy, sr, now};
            s_trailDispN++;
        }
    }

    // ── 更新 pass: src ping → dst pong (风平流+包络/愈合+湍流纹理+stamps) ──
    // 十六轮: R 无 exp 衰减 (shader 年龄包络 0-22s 平台→30s 归零), r0[0] 弃用
    cbT.r0[0] = 0.0f;
    cbT.r0[1] = expf(-(float)dt / (float)kTrailTauDiss);   // G: 条带空洞愈合 τ
    cbT.r0[2] = 0.0f;   // 十五轮: 波前输运已删 (stamp 直接加粗到目标半径)
    cbT.r0[3] = ampCap;                   // R 幅上限 = |滑条| (G 上限=1 在 shader)
    cbT.r1[0] = (float)nMouse;
    cbT.r1[1] = 0.0f;   // 十六轮弃用 (旧 R 消散速度)
    // 风平流 uv 偏移: 与 ps_clouds 噪声域同值 (windVec = cloudWind×0.6,
    // 见下方 cb.windX) → 航迹与云层同速漂移 (十七轮实录: trail 风平流本
    // = 云 march 同值 ×0.6; #2676 曾误改 1.0× = 带漂移快于云介质 67%)
    cbT.r2[0] = st.cloudWindX * 0.6f * (float)dt / 81920.0f;
    cbT.r2[1] = st.cloudWindZ * 0.6f * (float)dt / 81920.0f;
    // 消散湍流: 图案时间 (wrap 512s 防大数值 hash 精度劣化) + 帧步长
    cbT.r2[2] = (float)std::fmod(now, 512.0);
    cbT.r2[3] = (float)dt;
    int src = s_trailCur, dst = 1 - s_trailCur;
    ID3D11ShaderResourceView* srvs[1] = { s_trail[src].srv };
    drawQuad(s_trail[dst].rtv, kTrailRes, kTrailRes, s_psTrail, srvs, 1,
             s_cbTrail, &cbT, sizeof(cbT));
    s_trailCur = dst;
}

} // namespace

// #2663 3D轨迹注入公开实现 (dx11sky 直属; ring 静态量在上方匿名段内,
// 同 TU 可见)。任意线程安全; ring(16) 满丢弃。
void trailSplatInject(float wx, float wz, float radiusM, float strength) {
    if (radiusM <= 0.0f || strength == 0.0f) return;
    AcquireSRWLockExclusive(&s_trailInjLock);
    if (s_trailInjN < 16) s_trailInj[s_trailInjN++] = {wx, wz, radiusM, strength};
    ReleaseSRWLockExclusive(&s_trailInjLock);
}

// ── #2663六轮/八轮 云轨迹显示 (风主令#12567×3): 消费侧种子线轨迹 + 带半径
// 目标圆, ImGui 前景层 — 与生成的云带同源同屏验证。env:
//   weather.cloudTrailDebug (bool) 青=种子线轨迹(2s渐隐) 白点=本帧stamps
//   黄圈=带半径目标 L=|滑条|×图宽/2 (云带应从无限细线渐渐渐宽到黄圈处) ──
#include "imgui.h"
void drawTrailDebugOverlay() {
    // env 惰性注册 (首次调用注册一次)
    static bool s_envDone = false;
    if (!s_envDone) {
        s_envDone = true;
        Env::instance().registerBool(
            "weather.cloudTrailDebug",
            [] { return s_trailDisp; },
            [](bool v) { s_trailDisp = v; },
            "#2663 云轨迹交互显示: 青=鼠标种子线轨迹(2s渐隐) 白点=本帧种子点 "
            "黄圈=带半径目标(|滑条|×图宽/2, 云带从此细线渐渐渐宽到该圈)");
    }
    if (!s_trailDisp || s_trailDispN <= 0) return;
    const double now = platformGetTime();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    // 青色轨迹 (2s 渐隐; 环形缓冲按时间序)
    ImVec2 prev{};
    bool has = false;
    int start = (std::max)(0, s_trailDispN - 128);
    for (int i = start; i < s_trailDispN; i++) {
        const TrailDispPt& q = s_trailDispRing[i % 128];
        float age = (float)(now - q.t);
        if (age > 2.0f) { has = false; continue; }
        ImVec2 cur(q.x, q.y);
        int a = (int)(230 * (1.0f - age / 2.0f));
        if (has)
            dl->AddLine(prev, cur, IM_COL32(0, 235, 235, a), 2.5f);
        dl->AddCircleFilled(cur, 2.0f, IM_COL32(235, 235, 235, a));
        prev = cur;
        has = true;
    }
    // 最新 stamp 半径圆 (黄)
    if (s_trailDispN > 0) {
        const TrailDispPt& q = s_trailDispRing[(s_trailDispN - 1) % 128];
        if (now - q.t < 0.5f && q.r > 1.0f)
            dl->AddCircle(ImVec2(q.x, q.y), q.r,
                          IM_COL32(255, 215, 0, 200), 40, 2.0f);
    }
}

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
    if (psClouds) psClouds->Release();
    if (psSky) psSky->Release();
    if (psLight) psLight->Release();      // (#2341) 全屏场景光照 PS
    if (psMean) psMean->Release();
    if (psMeanAvg) psMeanAvg->Release();   // (#2316) 均值GPU归约PS
    if (psSkyUp) psSkyUp->Release();       // (#2316令1方案①) skyLo blit
    if (psSkyBlend) psSkyBlend->Release(); // (#2727帧率) 双代缓存 blit
    if (psBlkMax) psBlkMax->Release();     // (#2727帧率) 块max归约
    if (psTrail) psTrail->Release();       // #2663 云轨迹场更新PS
    *this = ShaderBuild{};
}

// 任意线程: 收集全族源码快照(getSourceCopy 锁内拷贝)后**并行编译**产
// blob(#2349; 零设备Create*调用 — #2217/#2228铁律: Create*Shader与主线程
// Present并发在NVIDIA驱动有崩溃路径, Create*归主线程adoptShaders)。
// 主三件套(vs/ps_clouds/ps_sky)失败返回false保留旧; 可选族失败留空各自
// 回退(光照停用/均值跳过/中低档全分辨率路径)。
bool compileShadersBg(ShaderBuild& b) {
    if (!g_dx11.device) return false;
    std::vector<Dx11ShTask> tasks;
    std::vector<ID3DBlob**> dst;
    std::vector<const char*> names;
    tasks.reserve(7); dst.reserve(7); names.reserve(7);
    auto add = [&](const char* src, const char* target, ID3DBlob** out,
                   const char* name) {
        Dx11ShTask t;
        t.src = src; t.entry = "main"; t.target = target; t.flags = 0;
        dst.push_back(out); names.push_back(name);
        tasks.push_back(std::move(t));
    };
    std::string vsSrc, psCloudsSrc, psSkySrc;
    if (!shaderMgr::getSourceCopy("hlsl/sky/vs_full.hlsl", "sky", vsSrc) ||
        !shaderMgr::getSourceCopy("hlsl/sky/ps_clouds.hlsl", "sky", psCloudsSrc) ||
        !shaderMgr::getSourceCopy("hlsl/sky/ps_sky.hlsl", "sky", psSkySrc)) {
        dbgPrint("[sky] 热重载bg: shader 源文件缺失\n");
        return false;
    }
    add(vsSrc.c_str(), "vs_5_0", &b.vs, "vs_full");
    add(psCloudsSrc.c_str(), "ps_5_0", &b.psClouds, "ps_clouds");
    add(psSkySrc.c_str(), "ps_5_0", &b.psSky, "ps_sky");
    // 可选族: 文件源(ps_light #2341/ps_mean_avg #2316)+内联源(ps_mean
    // #2228/ps_sky_up #2316令1) — 源缺失/编译失败留空各自回退
    std::string psLightSrc, psMeanAvgSrc;
    if (shaderMgr::getSourceCopy("hlsl/sky/ps_light.hlsl", "sky", psLightSrc))
        add(psLightSrc.c_str(), "ps_5_0", &b.psLight, "ps_light");
    else
        dbgPrint("[sky] 场景光照 PS 源缺失 (保留旧/停用)\n");
    if (shaderMgr::getSourceCopy("hlsl/sky/ps_mean_avg.hlsl", "sky", psMeanAvgSrc))
        add(psMeanAvgSrc.c_str(), "ps_5_0", &b.psMeanAvg, "ps_mean_avg");
    add(kPSMean(), "ps_5_0", &b.psMean, "ps_mean(inline)");
    add(kPSSkyUp(), "ps_5_0", &b.psSkyUp, "ps_skyup(inline)");
    add(kPSSkyBlend(), "ps_5_0", &b.psSkyBlend, "ps_skyblend(inline)");
    add(kPSBlkMax(), "ps_5_0", &b.psBlkMax, "ps_blkmax(inline)");
    // #2663 云轨迹交互族 (文件源, 可选: 失败保留旧=交互停用)
    {
        std::string psTrailSrc;
        if (shaderMgr::getSourceCopy("hlsl/sky/ps_cloud_trail.hlsl", "sky",
                                     psTrailSrc))
            add(psTrailSrc.c_str(), "ps_5_0", &b.psTrail, "ps_cloud_trail");
    }
    std::vector<ID3DBlob*> blobs;
    dx11CompileShadersParallel(tasks, blobs);
    if (!blobs[0] || !blobs[1] || !blobs[2]) {
        dbgPrint("[sky] 热重载bg: 主 shader 编译失败, 保留旧shader\n");
        for (auto* p : blobs) if (p) p->Release();
        return false;
    }
    b.release();
    for (size_t i = 0; i < tasks.size(); i++) {
        if (blobs[i])
            *dst[i] = blobs[i];
        else
            dbgPrint("[sky] %s bg 编译失败 (保留旧/回退)\n", names[i]);
    }
    return true;
}

// 主线程: 换装 (blob→Create*Shader+全成功才替换+建 CB/sampler; 失败/
// 不完整自清保留旧)。(#2349) Create* 全部收归主线程(#2217/#2228铁律,
// 旧bg Create*与Present并发=NVIDIA驱动崩溃路径), 驱动JIT在此收取。
void adoptShaders(ShaderBuild& b) {
    if (!g_dx11.device || !b.vs || !b.psClouds || !b.psSky) {
        dbgPrint("[sky] 热重载: 换装产物不完整, 保留旧shader\n");
        b.release();
        return;
    }
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* psClouds = nullptr;
    ID3D11PixelShader* psSky = nullptr;
    bool ok =
        SUCCEEDED(g_dx11.device->CreateVertexShader(
            b.vs->GetBufferPointer(), b.vs->GetBufferSize(), nullptr, &vs)) &&
        vs &&
        SUCCEEDED(g_dx11.device->CreatePixelShader(
            b.psClouds->GetBufferPointer(), b.psClouds->GetBufferSize(),
            nullptr, &psClouds)) &&
        psClouds &&
        SUCCEEDED(g_dx11.device->CreatePixelShader(
            b.psSky->GetBufferPointer(), b.psSky->GetBufferSize(), nullptr,
            &psSky)) &&
        psSky;
    if (!ok) {
        if (vs) vs->Release();
        if (psClouds) psClouds->Release();
        if (psSky) psSky->Release();
        b.release();
        dbgPrint("[sky] 热重载: 主 shader Create 失败, 保留旧shader\n");
        return;
    }
    SAFE_RELEASE(s_vs); SAFE_RELEASE(s_psClouds); SAFE_RELEASE(s_psSky);
    s_vs = vs; s_psClouds = psClouds; s_psSky = psSky;
    // 可选族: blob在则Create换装, Create失败/无blob保留旧(与旧语义一致)
    auto adoptOpt = [&](ID3DBlob* bl, ID3D11PixelShader*& slot) {
        if (!bl) return;
        ID3D11PixelShader* p = nullptr;
        if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                bl->GetBufferPointer(), bl->GetBufferSize(), nullptr, &p)) &&
            p) {
            SAFE_RELEASE(slot);
            slot = p;
        }
    };
    adoptOpt(b.psLight, s_psLight);       // (#2341) 全屏场景光照 PS
    adoptOpt(b.psMean, s_psMean);         // #2228 场景均值 PS
    adoptOpt(b.psMeanAvg, s_psMeanAvg);   // (#2316) 均值GPU归约 PS
    adoptOpt(b.psSkyUp, s_psSkyUp);       // (#2316令1方案①) skyLo blit PS
    adoptOpt(b.psSkyBlend, s_psSkyBlend); // (#2727帧率) 双代缓存 blit PS
    adoptOpt(b.psBlkMax, s_psBlkMax);     // (#2727帧率) 块max归约 PS
    adoptOpt(b.psTrail, s_psTrail);       // #2663 云轨迹场更新 PS
    b.release();   // blob 使命完成(对象已建), 全量释放
    s_shaderGen = (int)shaderMgr::version();

    if (!s_cbClouds) {
        D3D11_BUFFER_DESC d = {};
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        d.ByteWidth = sizeof(CBClouds);
        g_dx11.device->CreateBuffer(&d, nullptr, &s_cbClouds);
    }
    if (!s_cbSky) {
        D3D11_BUFFER_DESC d = {};
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        d.ByteWidth = sizeof(CBSky);
        g_dx11.device->CreateBuffer(&d, nullptr, &s_cbSky);
    }
    if (!s_samp) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;   // 零初始化MaxLOD=0会钳死SampleLevel的mip (#2192)
        g_dx11.device->CreateSamplerState(&sd, &s_samp);
    }
    if (!s_sampMask) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;   // #2192: 旧MaxLOD=0把skMaskBlur的
                                         // mip级全钳回mip0=天空线框边缘融合无效果根因
        g_dx11.device->CreateSamplerState(&sd, &s_sampMask);
    }
    if (!s_rs) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.ScissorEnable = TRUE;   // (#2316) 天空合成 bbox 裁剪 (drawQuadSub 显式设矩形)
        g_dx11.device->CreateRasterizerState(&rd, &s_rs);
    }
    if (!s_dss) {
        D3D11_DEPTH_STENCIL_DESC dd = {};
        dd.DepthEnable = FALSE;
        g_dx11.device->CreateDepthStencilState(&dd, &s_dss);
    }
    if (!s_bs) {
        D3D11_BLEND_DESC bd = {};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&bd, &s_bs);
    }
    dbgPrint("[sky] 热重载: shader 重建成功\n");
}

// 首编后台派发: 主线程 ensureShaders/warmUp 发现无可用 shader 时调用。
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
    // (#2424) 组内并行: 串行收集任务→并行编译。文件源经 getSourceCopy 锁内
    // 拷贝(getSource 裸指针跨调用可被并发热重载悬挂); kPSMean 为真内嵌
    // 字面量(静态存储)可直接用。标签=rel 路径。
    struct Item { const char* rel; const char* target; };
    static const Item items[] = {
        {"hlsl/sky/vs_full.hlsl", "vs_5_0"},
        {"hlsl/sky/ps_clouds.hlsl", "ps_5_0"},
        {"hlsl/sky/ps_sky.hlsl", "ps_5_0"},
        {"hlsl/sky/ps_light.hlsl", "ps_5_0"},   // (#2341) 全屏场景光照
        {"hlsl/sky/ps_mean_avg.hlsl", "ps_5_0"},   // (#2316) 均值GPU归约 16×16→1×1(零回读)
        {"hlsl/sky/ps_cloud_trail.hlsl", "ps_5_0"},   // #2663 云轨迹场更新
    };
    std::vector<Dx11ShTask> tasks;
    tasks.reserve(6);
    for (const auto& it : items) {
        Dx11ShTask t;
        if (!shaderMgr::getSourceCopy(it.rel, "sky", t.src)) continue;
        t.entry = "main";
        t.target = it.target;
        t.label = it.rel;
        tasks.push_back(std::move(t));
    }
    {   // ps_mean 为内嵌字面量(静态存储, 无悬垂风险)
        Dx11ShTask t;
        t.src = kPSMean();   // 场景均值下采样(#2126: 运行期懒编译→安装期预编)
        t.entry = "main";
        t.target = "ps_5_0";
        t.label = "embed:sky/ps_mean";
        tasks.push_back(std::move(t));
    }
    return dx11PrecompileTasksParallel(tasks);
}

// 后台预热进行中标志 (#2131): bake CPU烘焙+RT创建实测~1.2s, 由启动线程
// 后台执行; 进行中 frame() 首部早退(天空/场景光照晚~1s渐进出现, 图片立即
// 出图)。#10138: shader 编译改 kickBgCompile 后台派发(主线程/warmUp线程
// 都不做秒级 D3DCompile)。store(release)/load(acquire) 保证后台写的
// s_vs/s_noise3DSrv 等对 gate 放行后的主线程可见 (happens-before)。
static std::atomic<bool> s_warmPending{false};

// 云噪声烘焙后台闸 (#10138): bake ~1.2s CPU 烘焙绝不上主线程
// (warmUp 未跑过的场景 frame() 兜底触发时)。
static std::atomic<bool> s_bakeInflight{false};
static void kickBakeNoise() {
    if (s_noise3DSrv) return;   // 已烘焙
    bool idle = false;
    if (!s_bakeInflight.compare_exchange_strong(idle, true)) return;
    std::thread([] {
        bakeCloudNoise();
        s_bakeInflight.store(false);
        g_viewer.needsUpdate = true;   // 烘焙完成唤醒渲染帧
    }).detach();
}

void warmUpForFirstFrame() {
    if (!g_dx11.device || !g_dx11.context) return;
    s_warmPending.store(true, std::memory_order_release);
    double t0 = platformGetTime();
    kickBgCompile();   // #10138 首编后台派发(主线程/本线程都不做秒级编译)
    bakeCloudNoise();   // #2100 云噪声 3D 烘焙 (首次; 本函数在后台线程)
    // (#2335) sunCache盘烘焙撤销 — 中低档太阳盘改shader逐像素解析评估
    // #2271: ensureScene/ensureCloudRT 含设备 Create* 与 immediate context
    // 清RT调用 — 本函数在后台线程, 与主线程渲染/Present 并发=NVIDIA驱动
    // 崩溃路径(#2217/#2228铁律; crash 20261019_101218: 驱动挂起→
    // TerminateProcess 僵尸→79s后驱动线程AV)。RT创建投递主线程执行,
    // s_warmPending 改由创建完成帧放行(主循环 pump 先于渲染, gate
    // 期间天空pass早退, 预热语义不变 — 放行帧幂等快路径命中)。
    fcc::mainThreadPost([t0] {
        if (g_dx11.width > 0 && g_dx11.height > 0) {
            scenesnap::srv();   // (#2563) 预热共享场景快照纹理 (幂等)
            int sp; float st, ls;
            qualityFor(0, sp, st, ls);
            ensureCloudRT(g_dx11.width, g_dx11.height, sp);
        }
        dbgPrint("[sky] warmUp: %.1fms (后台CPU+主线程RT)\n",
                 (platformGetTime() - t0) * 1000.0);
        s_warmPending.store(false, std::memory_order_release);
    });
}

bool shouldRun() {
    if (aq::effectsDisabled()) return false;
    // 海洋开启时也运行: 场景光照评分(#9631)需作用全图(无天空线框时
    // 天空 pass 对全画面输出 sceneG, 天空分支自然跳过 m=0)
    const weather::Params& wp = weather::params();
    if (!wp.skyEnabled && !wp.oceanEnabled) return false;
    // (#2281) oceanEnabled 单独不再放行: 海洋自身渲染需水面 Ripple mask
    // (dx11ocean::shouldRun 同条件), 无水面时海洋不画 → 天空 pass 纯空转
    // (弱iGPU实测~39ms/执行帧, 无任何可见输出; 其内部 #9631 亮度评分
    // s_imgMeanLum 仅被天空 shader 自身消费, sky 不跑时无消费者=零影响;
    // 且 pass 本就隔帧跳过, 跳帧帧渲染一致=视觉无差异)。仅当海洋真会
    // 渲染(oceanEnabled+有水面)时才为它运行。
    return fxcurvemask::active(fxcurvemask::Slot::Sky) ||
           (wp.oceanEnabled && fxcurvemask::active(fxcurvemask::Slot::Ripple));
}

float morphPhase() { return (float)s_morphPhase; }

// ── #2663 云层轨迹交互: 外部访问 ──
ID3D11ShaderResourceView* cloudTrailSrv() {
    return s_trail[0].tex ? s_trail[s_trailCur].srv : nullptr;
}
float cloudTrailOn() {
    return (s_trailOn && s_trail[0].tex) ? 1.0f : 0.0f;   // SRV 未就绪=0 (null 安全)
}
float cloudTrailBrushK() {
    return s_trailBrushK;   // #2663二十二轮 |滑条| 0-1 (海洋云影 CB r21.w 同步)
}

// ── #2669 烟雾3D体积云: 云噪声3D资产共享 ──
ID3D11ShaderResourceView* noise3DSrvLazy() {
    if (!s_noise3DSrv) kickBakeNoise();   // CAS幂等闸; 后台烘焙+主线程上传渐次就绪
    return s_noise3DSrv;
}
ID3D11SamplerState* noise3DSampler() {
    return s_samp3D;
}

// ── (#2727帧率) dome 可见块剔除 ────────────────────────────────────────────
// dome=八面体全景半球(64块), 屏幕天空环带对应立体角仅占半球约15-30%:
// 不可见块每周期重march是纯浪费(4K稳态实测~1ms/帧)。每周期轮换时重建
// 可见掩码, march/crossfade全链只覆盖可见块:
// · 采样域 = 屏幕iuv包围盒网格(步长0.2, 剔除图像核心区[−0.03,1.03]²)
//   = 天空mask全部可能方向 + 太阳±0.95rad锥(sunGlow路径积分域) +
//   3×3块膨胀(advection回查偏移≈0.15°≪块角尺寸, 余量充足);
// · 视角/图像变换变化 ≤1周期(0.15s)后生效 = 与快照陈旧度语义一致(块内容
//   本就是≤1周期旧); 3缓冲环保证隐藏块内容≤3周期旧, 重现可见时被当期
//   march刷新+crossfade平滑衔接; 首追赶期(s_domeFull)全量64块无远古内容;
// · 光照漂移/参数突变追赶同样只刷可见块 — 隐藏块光照陈旧不可见。
static uint64_t s_visMask = ~0ull;          // 全64块(初始追赶期)
static unsigned char s_visList[64];
static int s_visN = -1;                     // -1=未构建(首帧即建)

static void skyAddVisDir(uint64_t& m, float dx, float dy, float dz) {
    if (dy <= 0.0f) return;                  // dome=上半球
    const float k = 0.70710678f;             // sky_common.hlsl skOctEncode 同式
    float rx = dx * k - dz * k, ry = dy, rz = dx * k + dz * k;
    float s = fabsf(rx) + fabsf(ry) + fabsf(rz) + 1e-12f;
    float X = rx / s, Z = rz / s;
    float u = (X + Z + 1.0f) * 0.5f;
    float v = (Z + 1.0f - X) * 0.5f;
    int bx = (int)(u * 8.0f), by = (int)(v * 8.0f);
    if (bx < 0) bx = 0; else if (bx > 7) bx = 7;
    if (by < 0) by = 0; else if (by > 7) by = 7;
    for (int yy = by - 1; yy <= by + 1; yy++)
        for (int xx = bx - 1; xx <= bx + 1; xx++) {
            if (xx < 0 || xx > 7 || yy < 0 || yy > 7) continue;
            m |= 1ull << (yy * 8 + xx);
        }
}

// skyActive=天空线框激活(composite采样dome的唯一条件); 天空全屏被图遮蔽
// 或线框关闭 → s_visN=0 = 零march零GPU。
static void rebuildVisMask(const ImageXform& xf, const weather::State& st,
                           const weather::Params& p, bool skyActive) {
    s_visN = 0;
    if (!skyActive || !xf.ok) return;
    s_visMask = 0;
    const float aspect = xf.dw / (xf.dh > 1e-4f ? xf.dh : 1e-4f);
    const float fovV = p.fovVRad();
    float fovH = 2.0f * atanf(tanf(fovV * 0.5f) *
                              (aspect > 1e-4f ? aspect : 1e-4f));
    // iuv → 世界射线 (sky_common.hlsl skImageUVToRay 同式)
    auto iuvRay = [&](float u, float v) {
        float yaw = (u - 0.5f) * fovH;
        float pitch = (st.horizonV - v) * fovV;
        float cp = cosf(pitch);
        skyAddVisDir(s_visMask, sinf(yaw) * cp, sinf(pitch), cosf(yaw) * cp);
    };
    // 屏幕像素 → iuv (ps_sky pixelToImageUV 同式); 屏幕四角 → iuv 包围盒
    auto pxIuv = [&](float px, float py, float& u, float& v) {
        float ddx = px - xf.cx, ddy = py - xf.cy;
        float lx = xf.cosR * ddx + xf.sinR * ddy;
        float ly = -xf.sinR * ddx + xf.cosR * ddy;
        u = lx / (xf.dw > 1e-3f ? xf.dw : 1e-3f) + 0.5f;
        v = ly / (xf.dh > 1e-3f ? xf.dh : 1e-3f) + 0.5f;
    };
    float uc[4], vc[4];
    pxIuv(0.0f, 0.0f, uc[0], vc[0]);
    pxIuv((float)g_dx11.width, 0.0f, uc[1], vc[1]);
    pxIuv((float)g_dx11.width, (float)g_dx11.height, uc[2], vc[2]);
    pxIuv(0.0f, (float)g_dx11.height, uc[3], vc[3]);
    float iu0 = uc[0], iu1 = uc[0], iv0 = vc[0], iv1 = vc[0];
    for (int i = 1; i < 4; i++) {
        iu0 = (std::min)(iu0, uc[i]); iu1 = (std::max)(iu1, uc[i]);
        iv0 = (std::min)(iv0, vc[i]); iv1 = (std::max)(iv1, vc[i]);
    }
    // 天空环带方向网格: iuv包围盒(步长0.2) 剔除图像核心(天空mask只在此环带)
    for (float v = iv0; v <= iv1 + 1e-4f; v += 0.2f)
        for (float u = iu0; u <= iu1 + 1e-4f; u += 0.2f)
            if (u < -0.03f || u > 1.03f || v < -0.03f || v > 1.03f)
                iuvRay(u, v);
    // 太阳圣光路径积分锥 (sunGlow: lerp(sd, rd, t), t≤0.95 → sd±0.95rad)
    {
        float sdx = s_snap.sunDir[0], sdy = s_snap.sunDir[1],
              sdz = s_snap.sunDir[2];
        skyAddVisDir(s_visMask, sdx, sdy, sdz);
        float ux = 0.0f, uy = 0.0f, uz = 0.0f;   // 正交基 (sd×up)
        if (fabsf(sdy) < 0.98f) {
            ux = sdz; uy = 0.0f; uz = -sdx;      // cross(sd, (0,1,0))
        } else {
            ux = 0.0f; uy = sdz; uz = -sdy;      // cross(sd, (1,0,0))
        }
        float ul = sqrtf(ux * ux + uy * uy + uz * uz) + 1e-12f;
        ux /= ul; uy /= ul; uz /= ul;
        float wx = sdy * uz - sdz * uy, wy = sdz * ux - sdx * uz,
              wz = sdx * uy - sdy * ux;           // w = cross(sd, u)
        for (int ri = 0; ri < 2; ri++) {
            float r = ri == 0 ? 0.5f : 0.95f;
            float cr = cosf(r), sr = sinf(r);
            for (int a = 0; a < 8; a++) {
                float ang = a * 0.78539816f;
                float ca = cosf(ang) * sr, sa = sinf(ang) * sr;
                skyAddVisDir(s_visMask, cr * sdx + ca * ux + sa * wx,
                                     cr * sdy + ca * uy + sa * wy,
                                     cr * sdz + ca * uz + sa * wz);
            }
        }
    }
    s_visN = 0;
    for (int i = 0; i < 64; i++)
        if (s_visMask & (1ull << i)) s_visList[s_visN++] = (unsigned char)i;
}

void frame() {
    if (!g_dx11.device || !g_dx11.context || !g_dx11.swapChain) return;
    if (s_warmPending.load(std::memory_order_acquire))
        return;   // #2131 后台预热进行中: 天空pass跳过(资源构建竞态防护)
    if (!ensureShaders()) return;
    // #2100/#10138 幂等首帧烘焙兜底改后台派发(warmUp 未跑过的场景;
    // CPU烘焙~1.2s绝不上主线程 — 完成前 t7 空绑定云渐现, 图片不受影响)
    kickBakeNoise();
    ImageXform xf = makeImageXform();
    if (!xf.ok) return;
    // (#2563) 帧首取共享场景快照 (原样基底; STALE 时全屏拷一次, 全帧共享)
    if (!scenesnap::srv()) return;

    const weather::Params& p = weather::params();
    const weather::State& st = weather::state();
    s_frameId++;
    // #2100 演化相位积分 (每帧, dt>1s 视为休眠恢复不累积)
    if (s_morphLastT >= 0.0) {
        double dtp = st.timeSec - s_morphLastT;
        if (dtp > 0.0 && dtp < 1.0)
            s_morphPhase += dtp * 0.15 * (double)p.cloudEvolve;   // #2589 风主令#12268: 速率×6 (0.025→0.15, e=1时约6.7s一轮)
    }
    s_morphLastT = st.timeSec;
    // #2589 wrap [0,1): cos/sin循环周期1; 防大相位float精度崩(长跑cos失真)
    s_morphPhase -= floor(s_morphPhase);
    // ── pass A: 体积云 raymarch (节流: 云演化慢, 30~60Hz 足够) ──
    float cloudMaxHz = 60.0f;
    {
        static float s_envHz = -1.0f;
        if (s_envHz < 0.0f) {
            s_envHz = 60.0f;
            const char* e = getenv("FCC_SKY_CLOUD_HZ");
            if (e && e[0]) s_envHz = (float)atof(e);
        }
        cloudMaxHz = s_envHz;
    }
    // #2663七轮 (风主令: coverage=0 也要能测/生效): 笔刷激活(含排空窗)时
    // 云 pass 恒跑 — contrail 独立于自然覆盖 (晴空航迹); s_trailOn 为上一
    // 帧状态(updateCloudTrail 在下方调用, 一帧滞后无感)
    const bool cloudsOn = (p.cloudCoverage > 0.003f || s_trailOn) &&
                          cloudMaxHz > 0.0f;
    double now = platformGetTime();
    bool runClouds = false;
    if (cloudsOn) {
        if (s_lastCloudT < 0.0 ||
            (now - s_lastCloudT) >= 1.0 / (double)cloudMaxHz) {
            s_lastCloudT = now;
            runClouds = true;
        }
    }

    // #2663 云层轨迹交互场更新 (decay + 鼠标段 stamps; march 时刻消费)
    updateCloudTrail(xf, p, st, now);
    // #2663二轮 首次激活: 立即冻结一版快照 (不等首个周期 wrap — 航迹即时
    // 可见; 后续每周期 wrap 自动重冻结)
    if (s_trailOn && !s_trailSnapInit && s_trail[0].tex &&
        ensureTrailRT() && s_trailSnap.tex) {
        g_dx11.context->CopyResource(s_trailSnap.tex, s_trail[s_trailCur].tex);
        s_trailSnapInit = true;
    }

    if (runClouds) {
        int sp; float steps, ls;
        qualityFor(0, sp, steps, ls);
        if (!ensureCloudRT(g_dx11.width, g_dx11.height, sp)) {
            // RT 建失败 → 云禁用, 合成走无云
        } else {
            // #2100 dome 分块快照更新 (参考 cloud_sky.gd: 64 块轮换):
            // 768²/8×8=96²块; 参数变化 → 全刷 (8 块/帧 ~0.13s 追赶);
            // 平时 2 块/帧 = 全图 32 帧 (0.53s@60Hz) 一快照周期。
            // 周期内冻结 s_snap (time/太阳/风) → 64 块内容像素级一致
            // = 分块边界零台阶 (旧逐帧漂移 sunDir/time → 边界撕裂根因)
            static int s_domeBlock = 0;
            static bool s_domeFull = true;
            static bool s_domeEverDone = false;   // (#2727) 首次全量填充完成标志
            static float s_blockBudget = 0.0f;   // (#2281 P4) 稳态块预算跨帧累积
            static bool s_snapInit = false;
            static int s_snapIdx = 0;   // 快照序号 (抖动相位交错/crossfade去颗粒)
            static float s_lastCov = -9e9f, s_lastDen = -9e9f, s_lastDet = -9e9f;
            static float s_lastAlt = -9e9f, s_lastThk = -9e9f;
            static float s_lastWind[2] = {-9e9f, -9e9f};
            if (!s_snapInit) {
                // 首块前初始化快照 (进程启动后的第一周期)
                s_snapInit = true;
                s_snap.t = st.timeSec; s_snap.morph = s_morphPhase;
                memcpy(s_snap.sunDir, st.sunDir, sizeof(s_snap.sunDir));
                memcpy(s_snap.moonDir, st.moonDir, sizeof(s_snap.moonDir));
                s_snap.dayF = st.dayF; s_snap.moonI = st.moonI;
                memcpy(s_snap.sunColor, st.sunColor, sizeof(s_snap.sunColor));
                memcpy(s_snap.moonColor, st.moonColor, sizeof(s_snap.moonColor));
                s_snap.flash = st.flash; s_snap.flashX = st.flashX;
                s_snap.flashY = st.flashY;
                s_snap.turbidity = p.turbidity;
                s_snap.horizonV = st.horizonV;
            }
            // #2100 tod 不在参数触发列表: autoCycle 连续推进 tod, 任何阈值都会
            // 周期性触发全刷 → 周期中途重冻结 s_snap (同周期前后块不同太阳 =
            // 块接缝跳变) / 精确比较则永不轮换 (拉丝+不随昼夜)。太阳变化一律
            // 由周期轮换原子更新 (整周期单一冻结, crossfade 平滑); 手动拖 tod
            // 云最迟 0.27s 内跟上
            if (p.cloudCoverage != s_lastCov || p.cloudDensity != s_lastDen ||
                p.cloudDetail != s_lastDet || p.cloudAltitude != s_lastAlt ||
                p.cloudThickness != s_lastThk ||
                st.cloudWindX != s_lastWind[0] || st.cloudWindZ != s_lastWind[1]) {
                // (#2727帧率根修) 加 !s_domeFull 守卫(与下方 lightDrift 同款):
                // 天气预设持续动画参数(coverage/density 缓变, 每帧都≠last)时
                // 旧代码每帧 s_domeBlock=0 → 块4+ 永不刷新(dome大面积冻结)+
                // el 无轮换重置→want涨满4×guard→bpf恒钳8=480块/秒march风暴
                // (实测稳定期 skcomp 0.4→1.0ms 随覆盖爬升 = "帧率稳定下降"
                // 的负载乘数本体)。守卫后: 追赶在飞行中不重启, 完成(可见块
                // 4块/帧≈0.3s)后参数仍变→立即开下一轮 = 滚动全量刷新,
                // 块全部新鲜且吞吐减半; 快照重冻结只在追赶开局(块间一致性)。
                if (!s_domeFull) {
                    s_domeFull = true; s_domeBlock = 0;
                    // 参数突变: 重冻结快照 (云形/光照立即反映新参数)
                    s_snap.t = st.timeSec; s_snap.morph = s_morphPhase;
                    memcpy(s_snap.sunDir, st.sunDir, sizeof(s_snap.sunDir));
                    memcpy(s_snap.moonDir, st.moonDir, sizeof(s_snap.moonDir));
                    s_snap.dayF = st.dayF; s_snap.moonI = st.moonI;
                    memcpy(s_snap.sunColor, st.sunColor, sizeof(s_snap.sunColor));
                    memcpy(s_snap.moonColor, st.moonColor, sizeof(s_snap.moonColor));
                    s_snap.flash = st.flash;
                    s_snap.turbidity = p.turbidity;
                    s_snap.horizonV = st.horizonV;
                }
                s_lastCov = p.cloudCoverage; s_lastDen = p.cloudDensity;
                s_lastDet = p.cloudDetail; s_lastAlt = p.cloudAltitude;
                s_lastThk = p.cloudThickness;
                s_lastWind[0] = st.cloudWindX; s_lastWind[1] = st.cloudWindZ;
            }
            // (#2281 #10813) 光照漂移检测: 光照输入(sun/moon/dayF/turbidity/
            // flash)只在快照周期轮换时进入dome, P4预算周期0.4s(低档0.8s)+
            // 整周期crossfade → 手动拖tod/快速昼夜云光照最坏0.8~1.6s才跟上
            // (风主实测"非常迟钝")。漂移超阈(基准=s_snap, 任何重冻结自动对齐)
            // → 整周期原子重开全速追赶(show/prev不动, 块0重写write, 与参数
            // 突变同路径, 完成轮换无接缝; 轮换走短fade=光照快跟, 云形advection
            // 已对齐残差≈0)。稳态慢速漂移(autoCycle太阳~0.4°/s)约1s一次追赶
            // =64块摊销与预算制同量级, 性能中性。
            {
                auto dot3 = [](const float* a, const float* b) {
                    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
                };
                auto colDrift = [](const float* a, const float* b) {
                    float d0 = std::fabs(a[0] - b[0]);
                    float d1 = std::fabs(a[1] - b[1]);
                    float d2 = std::fabs(a[2] - b[2]);
                    return std::max(d0, std::max(d1, d2));
                };
                bool lightDrift =
                    dot3(s_snap.sunDir, st.sunDir) < 0.99998f ||   // 太阳/月角>~0.36°
                    dot3(s_snap.moonDir, st.moonDir) < 0.99998f ||
                    colDrift(s_snap.sunColor, st.sunColor) > 0.02f ||
                    colDrift(s_snap.moonColor, st.moonColor) > 0.02f ||
                    std::fabs(s_snap.dayF - st.dayF) > 0.02f ||
                    std::fabs(s_snap.moonI - st.moonI) > 0.02f ||
                    std::fabs(s_snap.turbidity - p.turbidity) > 0.05f ||
                    std::fabs(s_snap.horizonV - st.horizonV) > 0.02f ||
                    st.flash > s_snap.flash + 1e-3f;    // 闪电只升沿(衰减期不重开)
                // (#10813二轮) 追赶进行中(!s_domeFull为假)不重开: 快速
                // autoCycle(太阳~15°/s)下每帧漂移超阈→若追赶中重开则dome
                // 永不完成轮换=云光照冻结与天空脱节(风主实锤)。追赶完成
                // 轮换时重冻结最新光照, 仍漂移则自然触发下一轮(滞后=一轮
                // 追赶~0.13s, 等效旧I7 autoCycle稳态8块/帧语义)。
                if (lightDrift && s_snapInit && !s_domeFull) {
                    s_domeFull = true;
                    s_domeBlock = 0;
                    s_snap.t = st.timeSec; s_snap.morph = s_morphPhase;
                    memcpy(s_snap.sunDir, st.sunDir, sizeof(s_snap.sunDir));
                    memcpy(s_snap.moonDir, st.moonDir, sizeof(s_snap.moonDir));
                    s_snap.dayF = st.dayF; s_snap.moonI = st.moonI;
                    memcpy(s_snap.sunColor, st.sunColor, sizeof(s_snap.sunColor));
                    memcpy(s_snap.moonColor, st.moonColor, sizeof(s_snap.moonColor));
                    s_snap.flash = st.flash; s_snap.flashX = st.flashX;
                    s_snap.flashY = st.flashY;
                    s_snap.turbidity = p.turbidity;
                    s_snap.horizonV = st.horizonV;
                }
            }
            // #2100 autoCycle 稳态 8 块/帧: 周期 8 帧 0.13s, 太阳滞后 ≤2°;
            // 非循环稳态 4 块/帧不变 (默认观感/性能零变化)
            // (#2281 I7) 低档减半 (追赶 4/稳态 2): 快照周期 0.27→0.53s,
            // 云演化速度减半 — 低档语义内可接受, crossfade 平滑掩盖
            // (#2281 P1) autoCycle 稳态也降 4 块: epyc 4K 全特效实测 sky
            // pass 4.6→1.5ms (march 块数减半主导)。周期=64块/(4块×渲染率),
            // 高帧率下 <0.1s, 太阳滞后仍无感; 参数突变追赶(s_domeFull=8块)
            // 保留 — 突变后云形/光照立即跟上语义不变
            // (#2281 P4) 稳态改快照周期目标驱动的块预算制: 高/中档周期
            // 0.4s, 低档 0.8s — 块/帧 = 64/(周期×fps) 跨帧累积, 高帧率下
            // 每帧 ≤1 块 (march 摊销成本较固定4块降 4~8 倍)。固定 4 块在
            // 260fps=每秒 16 个完整快照周期, 云演化是分钟级现象 = 结构性
            // 过度更新; 0.4s 周期太阳滞后=cycleSpeed×0.4s (w3 实测 0.6°),
            // crossfade 掩盖无感。突变追赶(8块全速)与低档减半语义保留。
            // (#2727) s_visN<=0(未构建/天空不可见)时周期可能永不轮换 →
            // 掩码每帧重建(~200 flop), 状态变化当帧生效
            if (s_visN <= 0)
                rebuildVisMask(xf, st, p,
                               fxcurvemask::srv(fxcurvemask::Slot::Sky) !=
                                   nullptr);
            int blocksPerFrame;
            if (s_domeFull) {
                // (#2727) 追赶期同样可见剔除(光照/参数只影响可见像素; 隐藏块
                // 重现可见时被当期march刷新+crossfade衔接): 仅首次填充
                // (!s_domeEverDone)全量64块(防止揭示远古初始内容)。
                // s_visN==0(天空不可见)=零march。
                // (#2727) 追赶突发 8→4 块/帧: autoCycle 光照漂移 ~1s 一次
                // 追赶, 8块(满覆盖~3ms)在350fps(2.86ms预算)下是可见卡顿;
                // 4块仍<0.3周期完成可见集(300fps≈40ms)。
                blocksPerFrame = (s_visN > 0 || !s_domeEverDone) ? 4 : 0;
                s_blockBudget = 0.0f;   // 追赶结束后从满预算重启稳态
                s_cycleStartT = -1.0;   // #2589 稳态周期基准重置(下窗重建)
            } else {
                // #2589 快轮换分块模式(默认0.15s周期=7.1块/帧≈3.1ms GPU,
                // 4K高性能预算内): 全图实测skcomp=28ms超预算(风主实测帧率
                // 暴跌)→回退分块; 但0.15s轮换+新低速(evolve≤1,系数0.025)
                // 下步进=0.24px/周期不可见, 15Hz步进在视觉暂落下=连续;
                // FCC_SKY_CLOUD_CYCLE=0.002可切全图实时(低分辨率/强GPU);
                // Low档0.8s分块(march预算减半)
                // (#2727帧率) 0.15→0.45s: march是时间驱动恒定负载(每秒
                // 64/cycTgt块×块成本), 周期×3=march GPU负载÷3(实测4K
                // 满覆盖稳态-0.3ms/帧)。云形态步进0.24→0.72px/周期仍亚像素
                // (morph是0.15Hz慢现象, 2.2Hz采样仍15倍过采样),
                // crossfade跨整周期线性混合=演化观感速率不变; 交互/参数变化
                // 由追赶路径(4块/帧, ~0.3s全量)即时响应不受影响。
                static double s_envCycle = -1.0;
                if (s_envCycle < 0.0) {
                    const char* e = getenv("FCC_SKY_CLOUD_CYCLE");
                    s_envCycle = (e && e[0]) ? atof(e) : -2.0;
                }
                const double cycleBase =
                    (aq::effectiveMode() == (int)aq::Mode::Low)
                        ? 0.8
                        : (s_envCycle > 0.0 ? s_envCycle : 0.45);
                // #2663 云轨迹交互激活时快照周期收紧 (0.15→0.09s): 航迹效果
                // 传播到 dome 的延迟减半 (march块率≈×1.7, 仅交互激活期间;
                // 风主令#12560 响应不平滑/太慢对症)
                // (#2727帧率根修) 活动门控: 仅"最近1.2s内有真实stamp(鼠标划
                // 动/3D注入)"才收紧 — 滑条停非零值+鼠标静止时旧条件永久
                // trailFast → march吞吐钳满(60Hz×8块=480块/秒) → w3实测
                // skcomp 0.4→1.0ms随覆盖爬升 = "帧率稳定缓慢下降"根因。
                const bool trailFast =
                    s_trailOn &&
                    std::fabs(p.cloudMouseBrush) > 0.001f &&
                    now - s_trailStampT < 1.2;
                const double cycleTarget = trailFast
                    ? (std::min)(cycleBase, 0.09) : cycleBase;
                const double cycTgt = cycleTarget;
                // #2589 时间驱动块进度 (替代 #2281P4 预算累加制): 应写块 =
                // ⌈elapsed/target×64⌉ — 周期精确=target 且帧率无关/无预算
                // 量化累积抖动 → 轮换节奏严格恒定 → crossfade blend 与轮换
                // 精确同步 = 全周期单一匀速渐变。
                // (预算制缺陷: 增量按渲染fps摊但只在60Hz节流窗口积累 — 高帧
                // 率机器增量稀释4.3倍→周期拉爆1.7s; 且量化抖动+EMA分母滞后
                // → blend提前饱和"冻结段"+轮换残差"快进段"交替 = 风主实锤
                // "两阶段演化速度观感差别太大=阶梯状跳变"根因)
                if (s_cycleStartT < 0.0 || now - s_cycleStartT > cycTgt * 4.0) {
                    s_cycleStartT = now;   // 周期基准(重)建立; 异常自愈
                }
                double el = now - s_cycleStartT;
                if (el < 0.0) el = 0.0;
                // (#2727) 可见块数驱动: 不可见块零march(掩码每周期重建,
                // 见 rebuildVisMask); s_visN=0(天空不可见)时 want 恒 0
                int want = (int)ceil(el / cycTgt * (double)(s_visN > 0 ? s_visN : 1));
                if (want > s_domeBlock && s_visN == 0) want = 0;   // 0可见=不跑
                blocksPerFrame = std::clamp(want - s_domeBlock, 0,
                                            (cycTgt < 0.05) ? 64 : 8);
            }
            const int kBlk = s_cloudW / 8;   // dome/8 (低档768→96, #2281 I7)
            // (#2727) 周期块数: 首次填充=全64; 其后(追赶/稳态)=可见块数
            const bool fullScan = s_domeFull && !s_domeEverDone;
            const int nCycleBlk = fullScan ? 64 : (s_visN > 0 ? s_visN : 1);
            // (#2727诊断) march调度状态 500ms
            {
                static double s_dbgT = 0.0;
                if (now - s_dbgT > 0.5) {
                    s_dbgT = now;
                    double sdot = s_snap.sunDir[0] * st.sunDir[0] +
                                  s_snap.sunDir[1] * st.sunDir[1] +
                                  s_snap.sunDir[2] * st.sunDir[2];
                    dbgPrint("[skydbg] full=%d visN=%d bpf=%d blk=%d/%d "
                             "cov=%.3f sunDot=%.6f cycDur=%.3f\n",
                             (int)s_domeFull, s_visN, blocksPerFrame,
                             s_domeBlock, nCycleBlk, p.cloudCoverage, sdot,
                             s_cycleDur);
                }
            }
            for (int b = 0; b < blocksPerFrame; b++) {
                if (s_domeBlock >= nCycleBlk) {
                    // 快照周期完成: 轮换 write→show→prev, 记录周期时长
                    s_domeBlock = 0;
                    s_domeFull = false;
                    s_domeEverDone = true;   // (#2727) 首次全量填充完成
                    if (s_domeShow >= 0) {
                        int freed = s_domePrev >= 0 ? s_domePrev : -1;
                        s_domePrev = s_domeShow;
                        s_domeShow = s_domeWrite;
                        // 退役 prev 作新 write (3 纹理环)
                        s_domeWrite = (freed >= 0) ? freed
                                                   : 3 - s_domeShow - s_domePrev;
                    } else {
                        s_domeShow = s_domeWrite;
                        s_domeWrite = (s_domeWrite + 1) % 3;
                        s_domePrev = -1;
                    }
                    s_domeReady = true;
                    s_snapIdx++;
                    s_skySnapGen = s_snapIdx;   // (#2727) 快照代镜像(合成缓存失效)
                    // (#2727帧率) 空块统计: 新 show 快照 GenerateMips →
                    // staging 拷 mip7 (9×9 RGBA16F); 下帧 Map 解析 (非阻塞,
                    // 未就绪沿用旧统计)。mip 链块边界渗混 → 误"非空"=保守。
                    if (s_dome[s_domeShow].srv) {
                        // 源纹理不能是绑定的 RT (刚 march 完) — 先解绑,
                        // 后续 drawQuad 自行重绑
                        ID3D11RenderTargetView* nv = nullptr;
                        g_dx11.context->OMSetRenderTargets(1, &nv, nullptr);
                        g_dx11.context->GenerateMips(s_dome[s_domeShow].srv);
                        // max 归约: mip3 (144² average) → 9×9 R32F max
                        // (mip3 平均稀释 ≤8×, 细云带仍远高于 0.004 阈值;
                        // 直接用 average mip7 = 128² 稀释误判空块事故)
                        if (s_psBlkMax && s_dome[s_domeShow].srv) {
                            if (!s_blkMaxRtv && g_dx11.device) {
                                D3D11_TEXTURE2D_DESC md = {};
                                md.Width = 9; md.Height = 9;
                                md.MipLevels = 1; md.ArraySize = 1;
                                md.Format = DXGI_FORMAT_R32_FLOAT;
                                md.SampleDesc.Count = 1;
                                md.Usage = D3D11_USAGE_DEFAULT;
                                md.BindFlags = D3D11_BIND_RENDER_TARGET;
                                if (SUCCEEDED(g_dx11.device->CreateTexture2D(
                                        &md, nullptr, &s_blkMaxTex)))
                                    g_dx11.device->CreateRenderTargetView(
                                        s_blkMaxTex, nullptr, &s_blkMaxRtv);
                            }
                            if (!s_blkStage && g_dx11.device) {
                                D3D11_TEXTURE2D_DESC sd = {};
                                sd.Width = 9; sd.Height = 9;
                                sd.MipLevels = 1; sd.ArraySize = 1;
                                sd.Format = DXGI_FORMAT_R32_FLOAT;
                                sd.SampleDesc.Count = 1;
                                sd.Usage = D3D11_USAGE_STAGING;
                                sd.BindFlags = 0;
                                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                                g_dx11.device->CreateTexture2D(&sd, nullptr,
                                                               &s_blkStage);
                            }
                            if (s_blkMaxRtv && s_blkStage) {
                                ID3D11ShaderResourceView* srcSrv =
                                    s_dome[s_domeShow].srv;
                                drawQuad(s_blkMaxRtv, 9, 9, s_psBlkMax,
                                         &srcSrv, 1, nullptr, nullptr, 0,
                                         -1, -1, -1, -1);
                                g_dx11.context->OMSetRenderTargets(1, &nv,
                                                                   nullptr);
                                blkStatParse();   // 解析上一次拷贝
                                g_dx11.context->CopyResource(s_blkStage,
                                                             s_blkMaxTex);
                                s_blkCopiedGen = s_snapIdx;
                            }
                        }
                    }
                    // 快照capture时刻轮换 (advection 输入; 先记旧值再更新)
                    s_prevT = s_showT;
                    s_showT = s_snap.t;
                    double nowSwp = platformGetTime();
                    // #2589 分母=上一轮实测周期 (时间驱动后周期恒定=分母精确,
                    // blend恰好在轮换时刻到达1 → 零冻结段零残差; 原EMA 0.5混合
                    // 滞后于周期抖动 → 提前饱和冻结段+轮换跳段交替=阶梯根源)
                    if (s_swapT > 0.0 && nowSwp - s_swapT > 1e-3)
                        s_cycleDur = nowSwp - s_swapT;
                    s_swapT = nowSwp;
                    s_cycleStartT = nowSwp;   // 新周期时间基准
                    // 新周期快照: 冻结当前 time/太阳/风 (内容跨块一致性的根)
                    s_snap.t = st.timeSec; s_snap.morph = s_morphPhase;
                    memcpy(s_snap.sunDir, st.sunDir, sizeof(s_snap.sunDir));
                    memcpy(s_snap.moonDir, st.moonDir, sizeof(s_snap.moonDir));
                    s_snap.dayF = st.dayF; s_snap.moonI = st.moonI;
                    memcpy(s_snap.sunColor, st.sunColor, sizeof(s_snap.sunColor));
                    memcpy(s_snap.moonColor, st.moonColor, sizeof(s_snap.moonColor));
                    s_snap.flash = st.flash; s_snap.flashX = st.flashX;
                    s_snap.flashY = st.flashY;
                    s_snap.turbidity = p.turbidity;
                    s_snap.horizonV = st.horizonV;
                    // #2663二轮 (风主实锤"分界线/分段跳变"): 周期冻结轨迹场
                    // 快照 — 周期内 64 块读同一快照 (旧: 逐帧活场+按序分块刷新
                    // = 相邻块内容漂移 → 块边界直线接缝/带体分段跳变); 周期间
                    // 由既有 crossfade 平滑衔接 (与 s_snap 冻结同哲学)
                    if (s_trailOn && s_trailSnap.tex) {
                        g_dx11.context->CopyResource(
                            s_trailSnap.tex, s_trail[s_trailCur].tex);
                        s_trailSnapInit = true;
                    }
                    // (#2727) 新周期起点重建可见掩码(≤1周期陈旧=与快照
                    // 语义一致; 视角/图像变换变化经此生效)
                    rebuildVisMask(xf, st, p,
                                   fxcurvemask::srv(fxcurvemask::Slot::Sky) !=
                                       nullptr);
                }
                // (#2727) 块索引: 首次全量扫0..63; 其后按可见列表
                const int blk = fullScan ? s_domeBlock
                    : (s_domeBlock < s_visN ? s_visList[s_domeBlock] : 0);
                int bx = (blk % 8) * kBlk;
                int by = (blk / 8) * kBlk;
                s_domeBlock++;
                // (#2727回退) 空块剔除撤销 — 统计滞后窗口 (滞回2代+4代
                // 重扫) 内云带扩散进新块的显示迟到 1.35-1.8s = 间歇跳变
                // (风主实测); 且自然云 cov>0 相位多数块非空无收益。
                // 保留 mip 链/max 归约资源与解析 (不生效, 后续若重启需
                // 边缘块即时检出机制)
                CBClouds cb = {};
                // dome 方向空间 — 屏幕/图片映射字段不适用 (保留兼容占位)
                cb.horizonV = s_snap.horizonV;
                cb.fovV = p.fovVRad();   // #2412 相机视角滑条(全链同源)
                cb.aspect = 1.5f;
                cb.time = (float)s_snap.t;
                cb.cloudBase = p.cloudAltitude;
                cb.cloudThick = p.cloudThickness;
                cb.coverage = p.cloudCoverage;
                cb.density = p.cloudDensity;
                // (#2316 风主令1) 中低档 detail 侵蚀幅度折减 — 风主反馈
                // "中低档云仍太精细": detailAmp 直控 detail 采样侵蚀强度
                // (ps_clouds remap 第二因子), 中档 ×0.75 / 低档 ×0.5 =
                // 边缘消蚀更弱 → 云团更整块更平滑 (与 dome 降分辨率双管
                // 齐下; High 档不折减 = 用户滑条语义原样)
                {
                    const int em = (int)aq::effectiveMode();
                    cb.detailAmp = p.cloudDetail *
                        ((em == (int)aq::Mode::Low) ? 0.5f
                        : (em == (int)aq::Mode::Mid) ? 0.75f : 1.0f);
                }
                cb.steps = steps;
                cb.windX = st.cloudWindX * 0.6f;   // #2100 ×10→×0.6 (#9656两轮: ×10=260m/s
                cb.windZ = st.cloudWindZ * 0.6f;   // "演化"太快 → ×2=52 仍太快 → ×0.3
                                                 // 相对当前 = 15.6m/s (风主令 06:50);
                                                 // wind=0 隔离实测: 边缘演化主源=风平移,
                                                 // 地板≈0.67/255 (噪声级)
                cb.lightSteps = ls;
                cb.noiseScale = 1.0f / 900.0f;
                cb.evolve = p.cloudEvolve;
                cb.flashI = s_snap.flash;
                // 闪点: 快照时的图片UV → dome oct uv (CPU 换算)
                {
                    float iu = s_snap.flashX, iv = s_snap.flashY;
                    float fv = p.fovVRad();   // #2412 相机视角(同CB)
                    float asp = xf.dw / (std::max)(xf.dh, 1e-4f);
                    float fovH = 2.0f * atanf(tanf(fv * 0.5f) * (std::max)(asp, 1e-4f));
                    float yaw = (iu - 0.5f) * fovH;
                    float pitch = (s_snap.horizonV - iv) * fv;
                    float cy = cosf(yaw), sy = sinf(yaw);
                    float cp = cosf(pitch), sp = sinf(pitch);
                    float dx = sy * cp, dy = sp, dz = cy * cp;
                    // #2100 45°Y预旋 (同 sky_common skOctEncode): wrap 角点
                    // 移至 yaw±45 (视野外), 旧映射正前方=wrap点=屏幕中心竖缝
                    const float kR = 0.70710678f;
                    float rx = dx * kR - dz * kR, rz = dx * kR + dz * kR;
                    float s1 = fabsf(rx) + fabsf(dy) + fabsf(rz);
                    float X = rx / s1, Z = rz / s1;
                    cb.flashX = (X + Z + 1.0f) * 0.5f;
                    cb.flashY = (Z + 1.0f - X) * 0.5f;
                }
                memcpy(cb.sunDir, s_snap.sunDir, sizeof(cb.sunDir));
                cb.dayF = s_snap.dayF;
                memcpy(cb.moonDir, s_snap.moonDir, sizeof(cb.moonDir));
                cb.moonI = s_snap.moonI;
                memcpy(cb.sunColor, s_snap.sunColor, sizeof(cb.sunColor));
                cb.turbidity = s_snap.turbidity;
                memcpy(cb.moonColor, s_snap.moonColor, sizeof(cb.moonColor));
                // #2100 26→36: 可见地平带云在5-30km, 旧26使10-20km云雾化
                // 42-46%=奶白感; 36让主体带保留对比, ≤3.5°仍全程雾化掩
                // 盖 farKm=40 裁剪孔 (40km处 fade≈1.11 饱和同旧端点)
                cb.distFadeKm = 36.0f;
                cb.screenSize[0] = (float)g_dx11.width;
                cb.screenSize[1] = (float)g_dx11.height;
                cb.frameId = (float)(s_frameId % 1024);
                cb.farKm = 40.0f;
                cb.blockX = (float)(s_snapIdx % 64) * 1.7f;  // r11.x=快照种子(抖动相位交错)
                cb.blockY = (float)by;
                cb.domeSize = (float)s_cloudW;   // #2100 dome (ps_clouds duv=dome像素/domeSize; I7低档768)
                cb.morphPhase = (float)s_snap.morph;
                cb.morphLive = (float)s_morphPhase;   // #2589 实时连续(detail域): 不随快照冻结
                // t8=轨迹交互场 (#2663二轮: march 读周期冻结快照 — 周期内
                // 64 块一致; 活场仅供快照/海洋云影); SRV 未就绪时 brushOn=0
                // (shader 不采样=null 安全)
                ID3D11ShaderResourceView* trailSrv =
                    (s_trailOn && s_trailSnap.srv) ? s_trailSnap.srv
                                                   : nullptr;
                cb.brushOn = trailSrv ? 1.0f : 0.0f;  // #2663 云轨迹交互 (含排空窗)
                cb.brushK = s_trailBrushK;  // 二十二轮: 竖窗厚度∝|滑条| (r12.z)
                ID3D11ShaderResourceView* wsrv = dx11worley::srvCloud();
                ID3D11ShaderResourceView* srvs[9] = { nullptr, wsrv, nullptr, nullptr,
                                                      nullptr, nullptr, nullptr,
                                                      s_noise3DSrv, trailSrv };   // t7=噪声3D t8=trail (#2100/#2663)
                if (ID3D11SamplerState* ws = dx11worley::wrapSamp())
                    g_dx11.context->PSSetSamplers(2, 1, &ws);
                if (s_samp3D)
                    g_dx11.context->PSSetSamplers(3, 1, &s_samp3D);   // s3=3D trilinear (#2100)
                drawQuadSub(s_dome[s_domeWrite].rtv, bx, by, kBlk, kBlk, s_psClouds,
                            srvs, s_noise3DSrv ? 9 : (wsrv ? 2 : 0),
                            s_cbClouds, &cb, sizeof(cb));
            }
        }
    }

    // (#2316) GPU计时细分: 此前=march快照(dome块), 此后=合成pass
    gpuprof::mark("skcomp");
    gpuDbgRegister(kGpuDbgSkyMicro, "sky_micro");
    GPU_DBG_SCOPE(kGpuDbgSkyMicro);   // (#2354) 天空合成段: 光照pass+ps_sky微星+低RT上采样
    // ── pass B: 天空合成 (每帧, 廉价) ──
    computeSceneMean(now);   // #9631 场景光照评分输入 (4s 懒刷新, 读原样 src)
    CBSky cb = {};
    cb.imageCenter[0] = xf.cx; cb.imageCenter[1] = xf.cy;
    cb.imageDisp[0] = xf.dw; cb.imageDisp[1] = xf.dh;
    cb.cosSin[0] = xf.cosR; cb.cosSin[1] = xf.sinR;
    cb.horizonV = st.horizonV;
    cb.fovV = p.fovVRad();   // #2412 相机视角滑条(全链同源, 旧62°硬编码)
    cb.aspect = xf.dw / (std::max)(xf.dh, 1e-4f);
    cb.time = st.timeSec;
    cb.exposure = p.exposure;
    cb.edgeFade = p.edgeFadeSky;          // 天空线框自己的边缘融合
    memcpy(cb.sunDir, st.sunDir, sizeof(cb.sunDir));
    cb.sunDiskSize = 1.35f;   // (#2335) 烘焙联动已撤销 — shader逐像素解析, 天然支持变尺寸
    memcpy(cb.moonDir, st.moonDir, sizeof(cb.moonDir));
    cb.moonI = st.moonI;
    memcpy(cb.sunColor, st.sunColor, sizeof(cb.sunColor));
    cb.turbidity = p.turbidity;
    memcpy(cb.moonColor, st.moonColor, sizeof(cb.moonColor));
    cb.moonPhase = p.moonPhase;
    cb.starInt = p.starIntensity;
    cb.fogDensity = p.fogDensity;
    cb.dayF = st.dayF;
    cb.cloudOn = (s_domeReady && s_domeShow >= 0 && s_dome[s_domeShow].srv &&
                  (p.cloudCoverage > 0.003f || s_trailOn)) ? 1.0f : 0.0f;
    cb.screenSize[0] = (float)g_dx11.width;
    cb.screenSize[1] = (float)g_dx11.height;
    cb.cloudCoverage = p.cloudCoverage;   // 风暴整幕压暗因子输入
    cb.imgMeanLum = s_imgMeanLum;         // #9631 亮度自适应 CB fallback (#2316: GPU归约值优先)
    cb.lightInfluence = g_fastRenderMode ? 0.0f : p.lightInfluence;
    cb.flash = st.flashScene;             // #9632/#9656 全图打光=云外bolt分量
                                          // (云内闪仅0.15, 主打云层内部)
    // #10323 闪电同步: live 闪核振幅 + 闪点图片UV (不经 s_snap 快照冻结;
    // ps_clouds 用的是 dome oct UV, 合成端 ps_sky 直接用图片UV)
    cb.flashCore = st.flash;
    cb.flashImgX = st.flashX;
    cb.flashImgY = st.flashY;
    // (#2564) r20.w pad8 → hdrOut: 1=主RT为线性光 — ps_sky 跳过
    // skTonemap/dither 写线性·exposure; ps_light(共用CB) 切线性wrap分支。
    // 默认0=显示空间, 与旧 8bit 逐 pass 量化行为完全一致。
    cb.hdrOut = dx11HdrOut() ? 1.0f : 0.0f;
    // ── 天球旋转 + 行星: 恒星时使天球绕北天极旋转 —
    //    链: dir_world = A · M0 · dir_eq
    //    M0: 赤道系→世界系基变换 (北天极z→世界(0,sL,-cL), RA6h→东+X);
    //        北极星(0,0,1)→M0→天轴方向 (常显不落 ✓)
    //    A : 绕世界天轴 w 转 -θ_sid (恒星东升西落)
    //    #2100 天球跟随昼夜循环实时旋转 (#风主: "天空球没有跟随自动昼夜
    //    循环实时旋转而是跳变; 手动切换时间天空球正常旋转"): 旧两版缺陷 —
    //    ①真实恒星日速率(86164s/周): autoCycle 120s/天下天球几乎静止
    //    (太阳疾转星空不动, 不一致); ②"tod增量>0.05h/帧重定位"兜底在帧率
    //    波动帧(autoCycle高速时单帧tod增量超限)触发 = 天球瞬跳30°+级跳变。
    //    现: θ=tod 的连续函数 (autoCycle/手动拨杆均连续, 120s/天=3°/s 平滑
    //    旋转, 无重定位路径 = 跳变不可能)
    {
        const float lat = 35.0f * 3.14159265f / 180.0f;
        const float sL = sinf(lat), cL = cosf(lat);
        const float M0[3][3] = { { 1, 0, 0 },
                                 { 0, cL, sL },
                                 { 0, sL, -cL } };
        const float wx = 0.0f, wy = sL, wz = -cL;      // 世界天轴(北天极)
        // #9656十四轮b: 天球整体RA相位偏移 — 赤道系银河(随天球转=正确)在
        // 北向相机(35°N)夜间基本不入画(几何复算: 带只在凌晨3-5.5时边缘擦过
        // = 风主"银河明暗层次"无从judge的可见性根因)。虚拟天球本为虚构
        // (纬度35°风格化), 星表+银河+行星整体偏移Δ — 相对关系(星座/银河/
        // 银心) 不变, 仅初始朝向不同。
        // 不变, 仅初始朝向不同。Δ=0.5h: 实测标定 (调试相位迭代6.5h+基线18h
        // ≡0.5h) — tod=24 银河带落在天空 mask 区中左, 银心亮核入画
        // #2100风主五轮: 天球角速度×0.3 + 每日重置 — θ = tod 的 24h 周期
        // 连续函数 (wrapDiff = ±12h 最短差): 每天同时刻天球同朝向, 24 点
        // 银河位置恒定不变 (累积器方案每天偏移 108° 不满足); 夜间随 tod
        // 慢转 ×0.3, 正午(星空不可见) wrapDiff ±12h 边界跳变 108° = 等效
        // "白天重置回锚定", 观感零影响。手动拨杆: 连续函数无重定位瞬跳。
        // (#2367) 取 State::timeOfDay 生效时刻: autoCycle 推进的是运行钟而非
        // params().timeOfDay(用户手设), 此处须与太阳/月亮派生同源同钟
        float dtod = st.timeOfDay - 23.5f;
        if (dtod > 12.0f) dtod -= 24.0f;
        if (dtod < -12.0f) dtod += 24.0f;
        const float theta = -2.0f * 3.14159265f
                          - 0.3f * 2.0f * 3.14159265f / 24.0f * dtod;
        const float c = cosf(theta), s = sinf(theta), t = 1.0f - c;
        const float A[3][3] = {
            { c + wx * wx * t,      wx * wy * t - wz * s, wx * wz * t + wy * s },
            { wy * wx * t + wz * s, c + wy * wy * t,      wy * wz * t - wx * s },
            { wz * wx * t - wy * s, wz * wy * t + wx * s, c + wz * wz * t      },
        };
        float R[3][3];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                R[i][j] = A[i][0] * M0[0][j] + A[i][1] * M0[1][j] + A[i][2] * M0[2][j];
        memcpy(cb.rotR0, R[0], sizeof(float) * 3);
        memcpy(cb.rotR1, R[1], sizeof(float) * 3);
        memcpy(cb.rotR2, R[2], sizeof(float) * 3);
        // 4行星: 黄道简化圆轨道 — #2100 (#风主: "4大近地行星运行方向反了"):
        // 屏幕复算 (temp/iter4_planet_dir.py): λ+方向投影=屏幕左上, 而太阳/
        // 月亮 (weather独立公式) tod 增加均向右 → 行星沿 λ+ 走 = 与日月反向。
        // 现 λ 随游戏天递减: 行星沿弧向右下 = 与日月西移同向 (观感一致优先
        // — 本黄道本为锚定入画的虚构弧, 非真实天文黄道)
        const float epsE = 23.44f * 3.14159265f / 180.0f;
        float gDays;
        if (p.cycleSpeed > 0.01f)
            gDays = (float)(st.timeSec * p.cycleSpeed / 1440.0);
        else
            gDays = (float)(st.timeSec / 86400.0);   // 实时: 1天=86400秒
        float* dst[4] = { cb.planet0, cb.planet1, cb.planet2, cb.planet3 };
        for (int i = 0; i < 4; i++) {
            float lam = (kPlanets[i].lon0 - 360.0f * gDays / kPlanets[i].periodDays)
                        * 3.14159265f / 180.0f;
            // #2100六轮 轨道倾角: β=sin(λ-node)·inc → 黄道坐标(λ,β)直角化
            // 后转赤道系 (绕x轴 -ε), 行星轨迹散开成黄道带 4 条弧
            float beta = sinf(lam - kPlanets[i].betaNode) * kPlanets[i].betaInc;
            float cb = cosf(beta), sb = sinf(beta);
            float cl = cosf(lam), sl = sinf(lam);
            float ex0 = cb * cl;
            float ey0 = cb * sl * cosf(epsE) - sb * sinf(epsE);
            float ez0 = cb * sl * sinf(epsE) + sb * cosf(epsE);
            // 锚定链 T_p·(T_eq·e): 黄道弧入画面可见带 (T_eq 星座锚定后
            // 黄道在猎户北20°=画面外, T_p 把黄道带转入可见弧 44°-114°)
            float tx = kStarAlign[0][0] * ex0 + kStarAlign[0][1] * ey0 + kStarAlign[0][2] * ez0;
            float ty = kStarAlign[1][0] * ex0 + kStarAlign[1][1] * ey0 + kStarAlign[1][2] * ez0;
            float tz = kStarAlign[2][0] * ex0 + kStarAlign[2][1] * ey0 + kStarAlign[2][2] * ez0;
            float ex = kPlanetAlign[0][0] * tx + kPlanetAlign[0][1] * ty + kPlanetAlign[0][2] * tz;
            float ey = kPlanetAlign[1][0] * tx + kPlanetAlign[1][1] * ty + kPlanetAlign[1][2] * tz;
            float ez = kPlanetAlign[2][0] * tx + kPlanetAlign[2][1] * ty + kPlanetAlign[2][2] * tz;
            // #9656七轮 (#风主: 只报行星方向反, 天球方向是对的): 行星脱离
            // 天球旋转 (不乘 A) — 旧行星随天球向左 -38px/h 而太阳/月亮
            // (独立公式) 向右 +178px/h = 同屏反向 "倒行"; 现行星=独立运动
            // 体系 (同日月), 沿黄道弧纯公转向右 (λ 递减), 与日月流向一致。
            // ⚠️ 必须保留 M0 基变换 (旧链 R=A·M0, tod=23.5 时 A=I 但 M0≠I;
            // 初版漏 M0 → 行星方向错出画外 = "行星完全不显示" 根因)
            dst[i][0] = M0[0][0] * ex + M0[0][1] * ey + M0[0][2] * ez;
            dst[i][1] = M0[1][0] * ex + M0[1][1] * ey + M0[1][2] * ez;
            dst[i][2] = M0[2][0] * ex + M0[2][1] * ey + M0[2][2] * ez;
            dst[i][3] = kPlanets[i].amp;
        }
    }
    // #9634/#9641 前景遮挡位掩码: bit0障碍|bit1树林|bit2草地|bit3水面
    // (#10112: 天空mask优先级最低 — 水面线框遮蔽天空, 按需采样,
    // 未激活层绑天空 mask 占位避免未绑定采样 UB)
    const bool obstActive = fxcurvemask::active(fxcurvemask::Slot::Obstacle);
    const bool forestActive = fxcurvemask::active(fxcurvemask::Slot::Forest);
    const bool grassActive = fxcurvemask::active(fxcurvemask::Slot::Grass);
    const bool waterActive = fxcurvemask::active(fxcurvemask::Slot::Ripple);
    cb.occlBits = (float)((obstActive ? 1 : 0) | (forestActive ? 2 : 0) |
                          (grassActive ? 4 : 0) | (waterActive ? 8 : 0));

    ID3D11ShaderResourceView* skySrv = fxcurvemask::srv(fxcurvemask::Slot::Sky);
    ensureStarBuf();   // #9656二轮: 亮星星表 t6 (一次)
    ensureMicroBuf();  // #2100 白噪声微星表 t8/t9 (一次)
    // #2100 时域混合+advection: t1=当前快照, t7=上一快照; 两端按各自
    // capture时刻在合成端逐帧回查 (连续漂移); blend=周期进度 (advection
    // 对齐后残差仅形态演化, 全周期线性混合 = 无脉动)
    ID3D11ShaderResourceView* cloudShow = (s_domeShow >= 0) ? s_dome[s_domeShow].srv
                                                            : s_dome[s_domeWrite].srv;
    ID3D11ShaderResourceView* cloudPrev = (s_domePrev >= 0) ? s_dome[s_domePrev].srv
                                                            : nullptr;
    // fade=周期进度(设计原意,行444): 连续追赶循环下EMA收敛到轮换间隔
    // (~0.13s)=快照链连续混合, 云演化/光照平滑无跳变; 手动tod单跳后EMA
    // ≈0.28s光照快速过渡; 稳态=快照周期(云形演化全周期线性混合)。
    cb.cloudBlend = (cloudPrev && s_swapT > 0.0 && s_cycleDur > 1e-3)
        ? (float)std::min(1.0, (now - s_swapT) / s_cycleDur) : 1.0f;
    cb.cloudWind2[0] = st.cloudWindX * 0.6f;   // 与 march 同值 (advection 补偿标度
    cb.cloudWind2[1] = st.cloudWindZ * 0.6f;   // 必须一致, 否则快照错位重影)
    // advection 基准面 = 板中 (alt+0.35·thick): 云体可视质量集中处,
    // 上下半板视差误差对称相消 (旧用板底 → 上板特征角误差~1°=近景回缩)
    cb.cloudAltM = p.cloudAltitude + p.cloudThickness * 0.35f;
    cb.ageShow = (float)std::max(0.0, st.timeSec - (s_showT > 0 ? s_showT : st.timeSec));
    cb.agePrev = (float)std::max(0.0, st.timeSec - (s_prevT > 0 ? s_prevT : st.timeSec));
    // #2191 布料变形场: 全图布料激活帧启用天空 UV 校正 (跟随晃动);
    // 未激活帧 deformOn=0 — shader 不访问 t12, null 绑定安全
    int deformDiv = 0;
    ID3D11ShaderResourceView* deformSrv =
        (ID3D11ShaderResourceView*)getDeformFieldForPostFX(deformDiv);
    cb.deformOn = (deformSrv && deformDiv >= 2) ? 1.0f : 0.0f;
    cb.deformDiv = (float)deformDiv;
    cb.aqMode = (float)aq::effectiveMode();   // #2281 I5: 低档云采样降级分支 (#2316: 等效档)
    cb.r19zRes = 0.0f;   // (#2335) 保留位 — 太阳盘cache撤销, shader逐像素解析评估
    ID3D11ShaderResourceView* srvs[14] = { scenesnap::srv(), cloudShow, skySrv,
                                           obstActive ? fxcurvemask::srv(fxcurvemask::Slot::Obstacle) : skySrv,
                                           forestActive ? fxcurvemask::srv(fxcurvemask::Slot::Forest) : skySrv,
                                           grassActive ? fxcurvemask::srv(fxcurvemask::Slot::Grass) : skySrv,
                                           s_starSrv, cloudPrev, s_microSrv, s_microCellSrv,
                                           s_starCellSrv,
                                           waterActive ? fxcurvemask::srv(fxcurvemask::Slot::Ripple)
                                                       : skySrv,   // t11 水面mask(#10112 天空优先级最低)
                                             deformSrv,
                                             s_meanRGSrv };   // t12布料变形场(#2191) | t13均值GPU归约sum,cnt(#2316)
    ID3D11RenderTargetView* rtv = g_dx11.rtv;
    // (#2341) 场景光照: sceneLight (#9631) 自 ps_sky 迁出为独立 pass —
    // 旧实现光照在 ps_sky 内 + 天空合成 bbox scissor (95b4ae218) = 光照在
    // scissor 边缘不连续 (夜间天际线以下暗带 + bbox 底边水平台阶 = 风主令
    // #10974 "星空暗部溢出线框" 根因)。光照 pass 输出写主 RT 全屏 (承担旧版
    // 全屏 ps_sky 的全图光照重写职责, 含天空 bbox 外), 读原样 src (不同纹理
    // 合法); 随后主 RT → s_sceneTex 拷贝供 ps_sky bbox 内直通/混合。昼间
    // (lightInfl≈0 恒等) 直接拷 src, 与旧版昼间行为等价。
    // (#2364) 光照域收窄图片内 (shader 内 pixelToImageUV∈[0,1] 门控, 与
    // ps_sky 天空合成同源) — 图片外阴影边距带/桌面背景不再被昼夜光照改变
    // 亮度 (风主令: 天空光照应只影响图片内部)。
    // (#2563) 私有双缓冲(s_sceneTex/s_sceneSrcTex)删除: 基底=共享快照帧首
    // srv() 一次; 光照 pass 写主 RT 后按图片 bbox dirty 增量同步同一快照
    // (替代"主 RT→s_sceneTex 全屏拷"), ps_sky 的 t0 即该快照 (夜间=光照后,
    // 昼间=基底直通, 与旧版语义逐分支等价且昼间免拷贝)。
    {
        const bool wantLight = cb.lightInfluence > 0.001f && s_psLight != nullptr;
        if (wantLight) {
            ID3D11ShaderResourceView* lsrv[14] = {};
            lsrv[0] = scenesnap::srv();    // t0: 图片渲染原样 (共享快照)
            lsrv[13] = s_meanRGSrv;        // t13: 均值GPU归约 (亮度自适应)
            // (#2563) 光照域=图片内(#2364 门控) → 光栅化加图片屏幕 bbox
            // scissor: 图片外像素不写 (shader 本就输出原样, 不写=等价),
            // 写域收敛到 bbox, 下游 dirty 同步量等比缩小
            int lscX = -1, lscY = -1, lscW = -1, lscH = -1;
            {
                auto uvPx = [&](float u, float v, float& ox, float& oy) {
                    float x = (u - 0.5f) * xf.dw, y = (v - 0.5f) * xf.dh;
                    ox = xf.cx + x * xf.cosR - y * xf.sinR;
                    oy = xf.cy + x * xf.sinR + y * xf.cosR;
                };
                float px[4], py[4];
                uvPx(0.f, 0.f, px[0], py[0]);
                uvPx(1.f, 0.f, px[1], py[1]);
                uvPx(0.f, 1.f, px[2], py[2]);
                uvPx(1.f, 1.f, px[3], py[3]);
                float minX = px[0], maxX = px[0], minY = py[0], maxY = py[0];
                for (int i = 1; i < 4; i++) {
                    minX = (std::min)(minX, px[i]); maxX = (std::max)(maxX, px[i]);
                    minY = (std::min)(minY, py[i]); maxY = (std::max)(maxY, py[i]);
                }
                int cx0 = (std::max)(0, (int)floorf(minX));
                int cy0 = (std::max)(0, (int)floorf(minY));
                int cx1 = (std::min)(g_dx11.width, (int)ceilf(maxX));
                int cy1 = (std::min)(g_dx11.height, (int)ceilf(maxY));
                if (cx1 > cx0 && cy1 > cy0) {
                    lscX = cx0; lscY = cy0; lscW = cx1 - cx0; lscH = cy1 - cy0;
                }
            }
            drawQuad(rtv, g_dx11.width, g_dx11.height, s_psLight, lsrv, 14,
                     s_cbSky, &cb, sizeof(cb), lscX, lscY, lscW, lscH);
            // 光照后主 RT → 共享快照: 图片 bbox 增量同步 (bbox 外主 RT 未被
            // 写, 快照仍=主 RT 值, SYNCED 保持); 先解绑 OM 同旧版拷贝路径
            ID3D11RenderTargetView* nullRtv = nullptr;
            g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
            if (lscX >= 0) {
                const int lbox[4] = { lscX, lscY, lscX + lscW, lscY + lscH };
                scenesnap::dirty(lbox);
            } else {
                scenesnap::dirtyAll();   // 图片 bbox 失效兜底 → 全屏同步
            }
        }
        // 昼间 (lightInfl≈0 恒等): 快照仍=帧首基底未被写, ps_sky 的 t0
        // 直接复用 (零拷贝, 等价旧版昼间 src 直拷)。
    }
    // (#2316 风主: 中低特效云层仍贵) 天空合成 bbox scissor — 天空线框
    // mask 外像素纯直通, ps_sky 在那里不产生差异输出, 跳过执行
    // (4K 下天空通常占 30-60% 面积 → 合成 pass 成本等比降)。bbox 变换
    // 与 ocean 同源 (fxcurvemask::getBoundsUV + ImageXform 逆变换),
    // 外扩 8px 覆盖 edgeFade 渐变带与 mask 线性采样余量。
    int skyScX = -1, skyScY = -1, skyScW = -1, skyScH = -1;
    {
        float uMin, vMin, uMax, vMax;
        if (fxcurvemask::getBoundsUV(fxcurvemask::Slot::Sky, uMin, vMin,
                                     uMax, vMax)) {
            auto uvPx = [&](float u, float v, float& ox, float& oy) {
                float x = (u - 0.5f) * xf.dw, y = (v - 0.5f) * xf.dh;
                ox = xf.cx + x * xf.cosR - y * xf.sinR;
                oy = xf.cy + x * xf.sinR + y * xf.cosR;
            };
            float px[4], py[4];
            uvPx(uMin, vMin, px[0], py[0]);
            uvPx(uMax, vMin, px[1], py[1]);
            uvPx(uMin, vMax, px[2], py[2]);
            uvPx(uMax, vMax, px[3], py[3]);
            float minX = px[0], maxX = px[0], minY = py[0], maxY = py[0];
            for (int i = 1; i < 4; i++) {
                minX = (std::min)(minX, px[i]); maxX = (std::max)(maxX, px[i]);
                minY = (std::min)(minY, py[i]); maxY = (std::max)(maxY, py[i]);
            }
            minX -= 8.0f; minY -= 8.0f; maxX += 8.0f; maxY += 8.0f;
            // (#2727) bbox 量化到 64px tile (原 ±8px 外扩保留, tile 化再
            // 保守扩): 云动画使 bbox 逐帧漂移 → 合成时间缓存逐帧 force
            // 失效 (实测 sky 段 0.25→0.50ms 爬升); 量化后 force 仅发生在
            // 跨 tile 时刻, scissor 仍完整覆盖云投影区 (只扩不缩)
            int cx0 = (std::max)(0, ((int)floorf(minX) >> 6) << 6);
            int cy0 = (std::max)(0, ((int)floorf(minY) >> 6) << 6);
            int cx1 = (std::min)(g_dx11.width, (((int)ceilf(maxX) + 63) >> 6) << 6);
            int cy1 = (std::min)(g_dx11.height, (((int)ceilf(maxY) + 63) >> 6) << 6);
            if (cx1 > cx0 && cy1 > cy0) {
                skyScX = cx0; skyScY = cy0;
                skyScW = cx1 - cx0; skyScH = cy1 - cy0;
            }
        }
    }
    // (#2316令1方案①) 中低档合成降分辨率: ps_sky→半分RT→blit上采样
    // 回主RT (High 档 s_skyLoRtv=nullptr 走原全分辨率路径, 画质不动)
    ensureSkyLoRT(g_dx11.width, g_dx11.height);
    const bool skyLo = (s_skyLoRtv && s_psSkyUp);
    // (#2727) 时间缓存: 全分辨率档每3帧重算1次写缓存RT, 其余帧blit
    // (输入变化慢: dome快照0.45s轮换+crossfade/太阳0.4°/s/静态星表;
    // 117Hz更新远超感知; 闪电/布料/快照轮换/bbox·遮挡位变化强制重算)
    const bool skyCache =
        !skyLo && s_psSkyBlend && ensureSkyCacheRT(g_dx11.width, g_dx11.height);
    // (#2727修正) 交互期旁路缓存: 云带注入/生长中两代缓存内容形状不同,
    // blit lerp(prev代,cur代) 屏幕空间无风平流对齐 = 重影模糊(云带"异常
    // 模糊"根因); 直连 ps_sky — dome 内 crossfade 逐快照风平流对齐(#2100)
    // = 零重影(与#2663/#2730百轮调校基线同路径)。活动窗=最近1.2s真实stamp
    // (与 trailFast 同源同窗; 悬停静止幅度≈0不算活动); 静止后首帧 force
    // 重建两代缓存恢复稳态省电。代价: 活动期 ps_sky 全合成直连(本就含
    // skBSpline4 4×降采样成本, 且 scissor 限云投影 bbox)。
    const bool trailActive =
        s_trailStampT > -1e8 && (now - s_trailStampT) < 1.2;
    if (skyCache && trailActive)
        s_skyCacheValid = false;   // 缓存内容滞后 → 静止首帧 force 重建
    const bool skyCacheUse = skyCache && !trailActive;
    bool skyRecompute = true;         // 本帧跑 ps_sky 写 cur 槽
    bool recomputePrevSlot = false;   // force: prev 槽也重算
    if (skyCacheUse) {
        // (#2727) 双代缓存调度: ps_sky 主合成链对 dome 双快照 lerp 线性
        // (ps_sky.hlsl 989/992) → 缓存"纯 prev 代/纯 show 代"两份整代合成,
        // 每帧 blit lerp(prev, cur, cloudBlend) = 117Hz 全精度 crossfade;
        // ps_sky 仅在快照轮换 (2.2Hz) 时单代重算。force (输入变化):
        // 两代同帧重算 (闪/布料/遮挡位/bbox 扩张/首帧/闪·布料结束沿 —
        // 结束沿必须重算否则缓存烘焙着闪/布料残影)
        int nx0 = skyScX >= 0 ? skyScX : 0;
        int ny0 = skyScY >= 0 ? skyScY : 0;
        int nx1 = skyScX >= 0 ? skyScX + skyScW : g_dx11.width;
        int ny1 = skyScY >= 0 ? skyScY + skyScH : g_dx11.height;
        bool flashNow = cb.flashCore > 1e-3f || cb.flash > 1e-3f;
        bool deformNow = cb.deformOn > 0.5f;
        bool force = !s_skyCacheValid ||
                     flashNow || deformNow ||
                     flashNow != s_skyCacheHadFlash ||
                     deformNow != s_skyCacheHadDeform ||
                     cb.occlBits != s_skyCacheBits ||
                     nx0 < s_skyCacheSc[0] || ny0 < s_skyCacheSc[1] ||
                     nx1 > s_skyCacheSc[0] + s_skyCacheSc[2] ||
                     ny1 > s_skyCacheSc[1] + s_skyCacheSc[3];
        bool rotated = !force &&
                       s_skyCacheGen[s_skyCacheCur] != s_skySnapGen;
        if (force) {
            recomputePrevSlot = true;
            // 重算 scissor = 有效区域 = 当前规范化 bbox (Sc 只在 force 时
            // 重置; rotated 沿用 — bbox 扩张会转 force, Sc 恒 ≥ 当前 bbox)
            s_skyCacheSc[0] = nx0; s_skyCacheSc[1] = ny0;
            s_skyCacheSc[2] = nx1 - nx0; s_skyCacheSc[3] = ny1 - ny0;
            s_skyCacheGen[s_skyCacheCur] = s_skySnapGen;
            // prev 槽 = 上一代 (-1 = 无 prev, 此时 blend 恒 1, 槽内容
            // 不被 lerp 消费)
            s_skyCacheGen[1 - s_skyCacheCur] = s_skySnapGen - 1;
            s_skyCacheHadFlash = flashNow;
            s_skyCacheHadDeform = deformNow;
            s_skyCacheBits = cb.occlBits;
            s_skyCacheValid = true;
        } else if (rotated) {
            // 轮换: 新代写另一槽 (覆盖退役 prev), 旧 cur 槽保留 = 新 prev
            s_skyCacheCur = 1 - s_skyCacheCur;
            s_skyCacheGen[s_skyCacheCur] = s_skySnapGen;
        } else {
            skyRecompute = false;   // 稳态: 零 ps_sky, 仅 blit
        }
    }
    const float loK = skyLo ? 0.5f : 1.0f;
    if (skyLo) {
        // 像素单位 CB 字段换算到低 RT 坐标域 (SV_Position=RT 像素):
        // imageCenter/imageDisp (pixelToImageUV 的旋转/缩放基准) 与
        // screenSize (星点 σ 的 pxPerRad 域) 同步减半 — 星在 RT 像素域
        // 渲染 σ0.55px, 上采样后 ≈1.1 屏幕px 微糊 (中低档语义内可接受)
        cb.imageCenter[0] *= loK; cb.imageCenter[1] *= loK;
        cb.imageDisp[0] *= loK; cb.imageDisp[1] *= loK;
        cb.screenSize[0] *= loK; cb.screenSize[1] *= loK;
    }
    // scissor: bbox 是主 RT 像素 — 低 RT 绘制时除以缩放比 (上取整保覆盖)
    int scX = skyScX, scY = skyScY, scW = skyScW, scH = skyScH;
    if (skyLo && scX >= 0) {
        scX = (int)floorf(skyScX * loK);
        scY = (int)floorf(skyScY * loK);
        scW = (int)ceilf(skyScW * loK) + 1;
        scH = (int)ceilf(skyScH * loK) + 1;
    }
    // (#2727) 双代缓存路径: 重算帧 ps_sky(blend=1 纯单代) 写缓存槽
    // (scissor=有效区域 Sc ≥ 当前 bbox — 只画当前 bbox 会留 stale 环);
    // 每帧 blit lerp(prev 槽, cur 槽, cloudBlend) → 主 RT (bbox 外不写,
    // 保持图片区)。blit 的 cb=s_cbSky (r9.w=cloudBlend 供 ps_sky_blend)
    ID3D11RenderTargetView* skyTarget = skyLo ? s_skyLoRtv : rtv;
    if (skyCacheUse) {   // skyCacheUse ⇒ !skyLo (定义处互斥); 交互期走下方直连
        const int nSrvs =
            (s_starSrv || waterActive || deformSrv || s_meanRGSrv) ? 14 : 8;
        if (skyRecompute) {
            // cur 槽: 纯 show 代 (blend=1 → ps_sky 只采 cloudTex 单快照)
            float blendSave = cb.cloudBlend;
            cb.cloudBlend = 1.0f;
            drawQuad(s_skyCacheRtv[s_skyCacheCur], g_dx11.width,
                     g_dx11.height, s_psSky, srvs, nSrvs, s_cbSky, &cb,
                     sizeof(cb),
                     s_skyCacheSc[0], s_skyCacheSc[1],
                     s_skyCacheSc[2], s_skyCacheSc[3]);
            if (recomputePrevSlot) {
                // prev 槽: cloudTex(t1=srvs[1])↔cloudPrevTex(t7=srvs[7])
                // 交换 + ageShow→agePrev (796/968 风回查方向跟随快照)
                // → ps_sky 输出"纯 prev 代" (无 prev 快照时 blend 恒 1,
                // 此槽内容不被 lerp 消费)
                ID3D11ShaderResourceView* sv = srvs[1];
                srvs[1] = srvs[7]; srvs[7] = sv;
                float ageSave = cb.ageShow;
                cb.ageShow = cb.agePrev;
                drawQuad(s_skyCacheRtv[1 - s_skyCacheCur], g_dx11.width,
                         g_dx11.height, s_psSky, srvs, nSrvs, s_cbSky, &cb,
                         sizeof(cb),
                         s_skyCacheSc[0], s_skyCacheSc[1],
                         s_skyCacheSc[2], s_skyCacheSc[3]);
                cb.ageShow = ageSave;
                srvs[1] = srvs[7]; srvs[7] = sv;
            }
            cb.cloudBlend = blendSave;
        }
        ID3D11ShaderResourceView* blendSrvs[2] = {
            s_skyCacheSrv[1 - s_skyCacheCur], s_skyCacheSrv[s_skyCacheCur] };
        drawQuad(rtv, g_dx11.width, g_dx11.height, s_psSkyBlend, blendSrvs, 2,
                 s_cbSky, &cb, sizeof(cb), skyScX, skyScY, skyScW, skyScH);
    } else {
        drawQuad(skyTarget,
                 (int)(g_dx11.width * loK),
                 (int)(g_dx11.height * loK),
                 s_psSky, srvs,
                 (s_starSrv || waterActive || deformSrv || s_meanRGSrv) ? 14 : 8,
                 s_cbSky, &cb,
                 sizeof(cb), scX, scY, scW, scH);
        if (skyLo) {
            // 上采样 blit: skyLo → 主 RT (bbox 区域双线性; 全屏 quad + 原
            // scissor — bbox 外不写, 保持图片区)
            ID3D11ShaderResourceView* upSrvs[1] = { s_skyLoSrv };
            drawQuad(rtv, g_dx11.width, g_dx11.height, s_psSkyUp, upSrvs, 1,
                     nullptr, nullptr, 0, skyScX, skyScY, skyScW, skyScH);
        }
    }

    // (#2563) ps_sky 合成写主 RT (skySc bbox scissor 内; skyLo 路径=上采样
    // blit 同域) → 共享快照增量同步, 后续消费者(rip/ocean/resolveLight)零拷贝
    {
        ID3D11RenderTargetView* nullRtv = nullptr;
        g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
        if (skyScX >= 0) {
            const int sbox[4] = { skyScX, skyScY, skyScX + skyScW,
                                  skyScY + skyScH };
            scenesnap::dirty(sbox);
        } else {
            scenesnap::dirtyAll();   // bbox 无效 = 无 scissor 全屏写
        }
    }

    // 恢复主 RT 绑定 (后续 stage 依赖)
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width;
    vp.Height = (float)g_dx11.height;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
}

void shutdown() {
    destroyCloudRT();
    SAFE_RELEASE(s_blkStage);  // (#2727帧率) 空块统计 staging
    SAFE_RELEASE(s_blkMaxRtv); // 块 max 归约 RT
    SAFE_RELEASE(s_blkMaxTex);
    SAFE_RELEASE(s_psBlkMax);  // 块 max 归约 PS
    destroyMeanRT();
    destroySkyLoRT();          // (#2316令1方案①) 低分合成 RT
    destroySkyCacheRT();       // (#2727) 天空合成时间缓存 RT
    SAFE_RELEASE(s_psSkyUp);   // blit PS (热重载链)
    SAFE_RELEASE(s_psSkyBlend); // (#2727) 双代缓存 blit PS
    destroyTrailRT();          // #2663 云轨迹交互场
    SAFE_RELEASE(s_psTrail);   // 热重载链 (与 RT 分离: 闭场时 shader 可存活)
    dx11worley::shutdown();   // #9656二轮: worley图集共享方之一 (sky先释放)
    SAFE_RELEASE(s_starBuf);   // #9656二轮 亮星星表
    SAFE_RELEASE(s_starSrv);
    SAFE_RELEASE(s_starCellBuf);   // #风主十一轮 桶索引
    SAFE_RELEASE(s_starCellSrv);
    SAFE_RELEASE(s_microBuf);      // #2100 微星星表
    SAFE_RELEASE(s_microSrv);
    SAFE_RELEASE(s_microCellBuf);
    SAFE_RELEASE(s_microCellSrv);
    SAFE_RELEASE(s_vs);
    SAFE_RELEASE(s_psClouds);
    SAFE_RELEASE(s_psSky);
    SAFE_RELEASE(s_psLight);   // (#2341) 全屏场景光照 PS (热重载链)
    SAFE_RELEASE(s_cbClouds);
    SAFE_RELEASE(s_cbSky);
    SAFE_RELEASE(s_samp);
    SAFE_RELEASE(s_sampMask);
    SAFE_RELEASE(s_rs);
    SAFE_RELEASE(s_dss);
    SAFE_RELEASE(s_bs);
    s_shaderGen = -1;
    s_frameId = 0;
    s_lastCloudT = -1.0;
}

} // namespace dx11sky

#endif
